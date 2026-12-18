// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#pragma once

// Performance diagnostics: frame-correlated measurements collected while a user-started recording
// is active. This is instrumentation only. It never changes scheduling, synchronization or
// rendering, and when no recording is active every hook costs one relaxed atomic load.
//
// Threading model
//   * Counters / per-frame accumulators: relaxed atomics, any thread.
//   * Events: bounded lock-free MPSC buffer (fixed capacity, drop-and-count when full).
//   * Frame records: written by the thread that calls OnFrameBoundary (the emulation thread).
//   * Analysis/export runs on a separate thread after recording stopped.

#include <array>
#include <atomic>
#include <chrono>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "common/common_types.h"

namespace PerfDiag {

using Clock = std::chrono::steady_clock;

inline u64 NowNs() noexcept {
    return static_cast<u64>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch())
            .count());
}

/// Whether a task was initiated while loading disk caches at game start, or during gameplay.
enum class Phase : u8 { Gameplay = 0, Startup = 1 };

/// Timed intervals accumulated per emulated frame. The "Wait" entries are time a thread was
/// blocked, the others are CPU processing time.
enum class Metric : u8 {
    WaitWorker,          ///< emulation thread in Scheduler::WaitWorker (TickFrame)
    WaitGpuPrevFrame,    ///< emulation thread waiting for the previous frame's GPU tick
    WaitStreamBuffer,    ///< waiting for the GPU to release stream-buffer space
    WaitSchedulerFinish, ///< emulation thread in Scheduler::Finish (e.g. texture downloads)
    WaitPresent,         ///< presentation: swapchain acquire / frame fence
    SyncPipelineProbe,   ///< pipeline created synchronously on the emulation thread
    TexDecode,           ///< guest texture decode/untile on the CPU
    TexStaging,          ///< staging buffer acquisition for uploads
    TexUploadRecord,     ///< recording/committing an upload (CPU side only)
    TexAlloc,            ///< host image allocation
    JitRun,              ///< time inside the Dynarmic Run() call (includes compilation)
    JitInvalidate,       ///< Dynarmic InvalidateCacheRange / ClearCache
    Count,
};
constexpr std::size_t METRIC_COUNT = static_cast<std::size_t>(Metric::Count);
const char* MetricName(Metric m) noexcept;
bool IsWaitMetric(Metric m) noexcept;

/// Plain event counters (number of occurrences).
enum class Counter : u8 {
    PipelineLookupFast,   ///< same state as the previous draw (no hash lookup)
    PipelineLookupHit,    ///< existing pipeline found in the cache
    PipelineLookupMiss,   ///< new pipeline object created
    PipelineDuplicateReq, ///< draw needed a pipeline that was already being built
    PipelineNotQueued,    ///< non-blocking request skipped: shaders still compiling
    PipelineSyncProbeOk,  ///< driver returned the pipeline without compiling
    PipelineBuildFailed,  ///< pipeline creation failed
    ShaderBuildFailed,    ///< shader compilation failed
    TexUploads,           ///< surface uploads
    TexUploadBytes,       ///< bytes of staged upload data
    TexDecodes,           ///< decode calls
    TexDecodeBytes,       ///< source bytes decoded
    TexAllocs,            ///< host images allocated
    TexDownloads,         ///< surface downloads (GPU -> CPU)
    JitRunCalls,          ///< Run() calls
    JitTranslatedInsns,   ///< guest instructions passed through the A32 translator
    JitTranslationBursts, ///< groups of translator calls separated by a gap (≈ blocks)
    JitTranslationSpanNs, ///< summed first-to-last translator call time of those groups
    JitInvalidations,     ///< InvalidateCacheRange calls
    JitClears,            ///< ClearCache calls
    Count,
};
constexpr std::size_t COUNTER_COUNT = static_cast<std::size_t>(Counter::Count);
const char* CounterName(Counter c) noexcept;

/// Counters that are maintained even when no recording is active, because they describe the state
/// of the caches when gameplay starts (which happens before the user can press "start").
enum class StartupCounter : u8 {
    DiskCachePipelinesDiscovered, ///< pipeline entries read from the disk cache
    DiskCachePipelinesQueued,     ///< of those, builds queued on the pipeline pool
    DiskCachePipelinesNotQueued,  ///< of those, skipped because shaders were still compiling
    DiskCachePipelinesDone,       ///< of those, already built when the loader finished queuing
    StartupPipelineTasksQueued,   ///< pipeline-pool tasks submitted in the Startup phase
    StartupPipelineTasksDone,     ///< of those, finished
    StartupShaderTasksQueued,     ///< shader-pool tasks submitted in the Startup phase
    StartupShaderTasksDone,       ///< of those, finished
    GameplayPipelineTasksQueued,  ///< pipeline-pool tasks submitted in the Gameplay phase
    GameplayPipelineTasksDone,
    GameplayShaderTasksQueued,
    GameplayShaderTasksDone,
    Count,
};
constexpr std::size_t STARTUP_COUNTER_COUNT = static_cast<std::size_t>(StartupCounter::Count);
const char* StartupCounterName(StartupCounter c) noexcept;

enum class EventType : u16 {
    Task = 1,   ///< worker task finished
    Wait = 2,   ///< a blocking wait of at least WAIT_EVENT_THRESHOLD_NS
    Marker = 3, ///< recording markers (start / stop / user)
    Jit = 4,    ///< long JIT related interval
};

enum class WaitCategory : u16 {
    WaitWorker = 0,
    GpuPrevFrame,
    StreamBuffer,
    SchedulerFinish,
    Present,
    SyncPipelineProbe,
    PipelineQueued,    ///< scheduler worker waited; the pipeline task had not started yet
    PipelineBuilding,  ///< scheduler worker waited; the pipeline task was running
    PipelineCacheLoad, ///< like the two above but the task came from startup cache loading
    PipelineUnknown,   ///< waited for a pipeline queued before the recording began
    Count,
};
const char* WaitCategoryName(WaitCategory c) noexcept;

/// Wait/Busy event codes: values below METRIC_CODE_BASE are WaitCategory, the others are
/// METRIC_CODE_BASE + Metric (an interval of CPU work or a wait measured by a ScopedMetric).
constexpr u64 METRIC_CODE_BASE = 100;
std::string EventCodeName(u64 code);

enum class TaskKind : u8 { Other = 0, VertexShader, FragmentShader, GeometryShader, Pipeline };
const char* TaskKindName(TaskKind k) noexcept;

enum class Pool : u8 { Pipeline = 0, Shader = 1 };

/// Fixed-size event record (64 bytes). Field meaning depends on `type`:
///   Task:   t_ns=end, frame=origin frame, task=id, a=start_ns, b=submit_ns,
///           c=shader_wait_ns (low 32 bits: µs) | create_ns<<32 (µs), d=completion frame
///           flags: bit0 pool(1=shader) bit1 startup bit2 failed bits3-5 kind
///   Wait:   t_ns=end, frame, task=awaited task (or 0), a=duration_ns, b=WaitCategory, c=aux
///   Marker: a=code, b=value
///   Jit:    a=duration_ns, b=kind code
struct Event {
    u64 t_ns;
    u64 frame;
    u64 task;
    u64 a;
    u64 b;
    u64 c;
    u64 d;
    u32 thread;
    u16 type;
    u16 flags;
};
static_assert(sizeof(Event) == 64);

constexpr u16 TASK_FLAG_SHADER_POOL = 1u << 0;
constexpr u16 TASK_FLAG_STARTUP = 1u << 1;
constexpr u16 TASK_FLAG_FAILED = 1u << 2;
constexpr u16 TaskFlagsKind(TaskKind k) {
    return static_cast<u16>(static_cast<u16>(k) << 3);
}
constexpr TaskKind TaskFlagsGetKind(u16 flags) {
    return static_cast<TaskKind>((flags >> 3) & 7);
}

/// One emulated frame: the interval between two consecutive presented frames.
struct FrameRecord {
    u64 id;
    u64 start_ns;
    u64 end_ns;
    std::array<u32, METRIC_COUNT> metric_us;
    std::array<u32, METRIC_COUNT> metric_count;
    u32 jit_insns;
    u32 tex_uploads;
};

struct ThreadCpuSample {
    u32 tid;
    u32 delta_ticks; ///< utime+stime clock ticks since the previous sample
};

/// Periodic whole-process/system sample. Every optional value is -1 when unavailable.
struct SystemSample {
    u64 t_ns;
    s64 proc_cpu_ticks; ///< process utime+stime in clock ticks (cumulative)
    s64 rss_kb;
    s64 swap_kb;
    s64 native_heap_kb; ///< mallinfo (arena + hblkhd)
    s64 mem_available_kb;
    s64 mem_total_kb;
    s64 psi_memory_some_avg10_x100; ///< /proc/pressure/memory, if readable
    s64 thermal_status;      ///< Android PowerManager thermal status (0..6), pushed by the app
    s64 battery_temp_c10;    ///< battery temperature in 0.1 °C, pushed by the app
    s64 thermal_zone_max_mc; ///< hottest readable /sys/class/thermal zone, milli-°C
    std::array<s32, 8> cpu_freq_khz; ///< scaling_cur_freq per core (-1 unavailable)
    std::array<s8, 8> cpu_online;    ///< 1/0, -1 unavailable
    std::vector<ThreadCpuSample> threads;
};

struct PoolCounters {
    std::string name;
    u32 requested{}; ///< worker count asked for at construction
    u32 actual{};    ///< threads really running (NumWorkers())
    u64 scheduled{}; ///< tasks ever queued (since the pool was created)
    u64 done{};      ///< tasks ever finished; pending = scheduled - done
};

using KeyValue = std::pair<std::string, std::string>;

/// Information the application provides when a recording starts.
struct SessionInfo {
    std::vector<KeyValue> device;   ///< device / OS / build information
    std::vector<KeyValue> settings; ///< effective settings (value + source)
};

/// Everything captured by one recording. Produced by StopRecording().
struct Capture {
    SessionInfo info;
    u64 start_ns{};
    u64 stop_ns{};
    u64 wall_start_epoch_s{}; ///< wall clock at Start(); with start_ns it forms the session id
    u64 first_frame_id{};
    std::vector<FrameRecord> frames;
    std::vector<Event> events; ///< sorted by t_ns
    std::vector<SystemSample> samples;
    std::vector<std::pair<u32, std::string>> thread_names;
    std::array<u64, COUNTER_COUNT> counters{};
    std::array<u64, STARTUP_COUNTER_COUNT> startup{};
    u64 load_begin_ns{};
    u64 load_end_ns{};
    u64 startup_drained_ns{}; ///< when the startup pipeline backlog reached zero (0 = never seen)
    std::vector<PoolCounters> pools_at_start;
    std::vector<PoolCounters> pools_at_stop;
    u64 dropped_events{};
    u64 dropped_frames{};
    u64 overhead_estimate_ns{}; ///< estimated total cost of the instrumentation
    u64 hook_calls{};
    std::array<u64, 3> calibration_ns{}; ///< measured cost: NowNs(), metric add, event emit
};

// ---------------------------------------------------------------------------------------------
// Hot path API. All of it is safe to call from any thread unless stated otherwise.
// ---------------------------------------------------------------------------------------------

namespace detail {
extern std::atomic<bool> g_recording;
extern std::atomic<u64> g_frame_id;
void AddMetricSlow(Metric m, u64 ns) noexcept;
void CountSlow(Counter c, u64 n) noexcept;
} // namespace detail

inline bool Recording() noexcept {
    return detail::g_recording.load(std::memory_order_relaxed);
}

/// The id of the frame currently being emulated. Always maintained, also while not recording.
inline u64 CurrentFrame() noexcept {
    return detail::g_frame_id.load(std::memory_order_relaxed);
}

u64 NextTaskId() noexcept;

inline void Count(Counter c, u64 n = 1) noexcept {
    if (Recording()) {
        detail::CountSlow(c, n);
    }
}

void CountStartupSlow(StartupCounter c, u64 n) noexcept;
/// Loader/worker level counters; like every other counter they only exist while recording.
inline void CountStartup(StartupCounter c, u64 n = 1) noexcept {
    if (Recording()) {
        CountStartupSlow(c, n);
    }
}

/// Adds an interval to the current frame's totals and, for waits of at least
/// WAIT_EVENT_THRESHOLD_NS, emits a Wait event. `frame` attributes the interval to the frame
/// that originated the work (pass CurrentFrame() for the calling thread's own waits).
void RecordWait(WaitCategory category, u64 frame, u64 task, u64 duration_ns, u64 aux = 0) noexcept;
constexpr u64 WAIT_EVENT_THRESHOLD_NS = 1'000'000; // 1 ms

/// RAII timer for a frame metric. Costs one relaxed load when not recording. Scopes nest: the frame
/// totals receive the *self* time (duration minus the time of timed scopes nested inside), so the
/// metrics of one thread never double-count. Wait events carry the full (inclusive) duration.
class ScopedMetric {
public:
    explicit ScopedMetric(Metric m) noexcept : metric{m}, begin{Recording() ? NowNs() : 0} {
        if (begin != 0) {
            Link();
        }
    }
    ~ScopedMetric() {
        if (begin != 0) {
            End();
        }
    }
    ScopedMetric(const ScopedMetric&) = delete;
    ScopedMetric& operator=(const ScopedMetric&) = delete;

private:
    void Link() noexcept;
    void End() noexcept;
    Metric metric;
    u64 begin;
    ScopedMetric* parent{};
    u64 child_ns{};
};

// --- worker task correlation -----------------------------------------------------------------

Phase CurrentPhase() noexcept;
class ScopedPhase {
public:
    explicit ScopedPhase(Phase p) noexcept;
    ~ScopedPhase();
    ScopedPhase(const ScopedPhase&) = delete;
    ScopedPhase& operator=(const ScopedPhase&) = delete;

private:
    Phase previous;
};

/// Captured when a task is queued so that the originating frame survives the thread hop.
struct TaskOrigin {
    u64 task_id;
    u64 frame;
    u64 submit_ns;
    Phase phase;
    Pool pool;
};
TaskOrigin BeginSubmit(Pool pool) noexcept;
/// Called on the worker thread around the task body.
void TaskStarted(const TaskOrigin& origin, u64 start_ns) noexcept;
void TaskFinished(const TaskOrigin& origin, u64 start_ns, u64 end_ns) noexcept;
/// The task id of the task currently running on this thread (0 outside of tasks).
u64 CurrentTaskId() noexcept;
/// Annotations from inside a running task body.
void TaskSetKind(TaskKind kind) noexcept;
void TaskAddShaderWait(u64 ns) noexcept;
void TaskAddCreate(u64 ns) noexcept;
void TaskMarkFailed() noexcept;

// --- JIT translator burst tracking (single caller thread per core, see implementation) --------
void JitTranslatorCalledSlow() noexcept;
/// Inline guard: one relaxed load when not recording.
inline void JitTranslatorCalled() noexcept {
    if (Recording()) {
        JitTranslatorCalledSlow();
    }
}

// --- frames ----------------------------------------------------------------------------------
/// Marks the end of the current emulated frame and the start of the next. Emulation thread only.
void OnFrameBoundary() noexcept;

// --- cache loading ---------------------------------------------------------------------------
void OnCacheLoadBegin() noexcept;
void OnCacheLoadEnd() noexcept;

// ---------------------------------------------------------------------------------------------
// Control API (UI / JNI thread)
// ---------------------------------------------------------------------------------------------

enum class State { Idle, Recording, Analyzing };

State GetState() noexcept;

/// Provider returning the current worker pool counters. Registered by the renderer.
using PoolProvider = std::function<std::vector<PoolCounters>()>;
void SetPoolProvider(PoolProvider provider);
void ClearPoolProvider();

/// Provider of extra key/values (renderer name, GPU limits, ...) added to the session settings when
/// a recording starts. Registered by the renderer, cleared when it is destroyed.
using InfoProvider = std::function<std::vector<KeyValue>()>;
void SetInfoProvider(InfoProvider provider);
void ClearInfoProvider();

/// Pushed from the application (not readable by native code): thermal status and battery temp.
void ReportThermal(int thermal_status, int battery_temp_c10) noexcept;

/// Starts a recording. Returns false if one is already running or the previous one is still being
/// analyzed.
bool Start(SessionInfo info);
/// Stops the recording and returns the capture. Returns false if no recording is active.
bool Stop(Capture& out);

// ---------------------------------------------------------------------------------------------
// Report generation (pure functions, no globals)
// ---------------------------------------------------------------------------------------------

struct Finding {
    enum class Level { Confirmed, StronglySuspected, Possible, InsufficientEvidence };
    Level level;
    std::string title;
    std::string evidence;
};
const char* LevelName(Finding::Level l) noexcept;

struct FrameStats {
    u64 count{};
    double avg_ms{}, median_ms{}, p90_ms{}, p95_ms{}, p99_ms{}, max_ms{}, stddev_ms{};
    u64 over_33{}, over_50{}, over_100{}, over_500{};
    u64 longest_run_over_33{}; ///< longest sequence of consecutive frames above 33.3 ms
    u64 longest_run_start_frame{};
    double longest_run_total_ms{};
    double total_over_33_ms{}; ///< sum of the time above 33.3 ms (excess)
};

struct PoolReport {
    std::string name;
    u32 workers{};   ///< actual threads (NumWorkers())
    u32 requested{}; ///< requested at construction
    u64 tasks_seen{};
    u64 failed{};
    u64 startup_tasks{};
    u64 gameplay_tasks{};
    u64 max_queue_depth{};
    u64 max_running{};
    double queue_avg_ms{}, queue_p95_ms{}, queue_max_ms{};
    double exec_avg_ms{}, exec_p95_ms{}, exec_max_ms{};
    double shader_wait_total_ms{};
    double create_total_ms{};
    double busy_ms{};        ///< summed execution time inside the recording window
    double utilization{};    ///< busy / (duration * workers)
    double idle_ms{};        ///< duration * workers - busy
    u64 cross_frame_tasks{}; ///< completed in a different frame than the originating one
};

struct StallReport {
    u64 frame{};
    double duration_ms{};
    double start_s{}; ///< seconds from the start of the recording
    std::vector<std::string> timeline;
    Finding::Level level{Finding::Level::InsufficientEvidence};
    std::string dominant;
    double dominant_ms{};
    double unaccounted_ms{};
};

struct Analysis {
    FrameStats frames;
    std::array<PoolReport, 2> pools;
    std::vector<StallReport> stalls; ///< longest first, capped
    u64 stall_count{};               ///< frames at or above the stall threshold
    std::vector<Finding> findings;
    std::array<double, METRIC_COUNT> metric_total_ms{};
    std::array<u64, METRIC_COUNT> metric_total_count{};
    double duration_s{};
    // Wait-event totals by category (from events, which only exist for waits >= threshold).
    std::array<double, static_cast<std::size_t>(WaitCategory::Count)> wait_total_ms{};
    std::array<u64, static_cast<std::size_t>(WaitCategory::Count)> wait_events{};
    // System
    double proc_cpu_avg_percent{-1};
    double proc_cpu_max_percent{-1};
    s64 rss_max_kb{-1};
    s64 rss_start_kb{-1};
    s64 native_heap_max_kb{-1};
    s64 mem_available_min_kb{-1};
    s64 thermal_status_max{-1};
    s64 battery_temp_max_c10{-1};
    s64 thermal_zone_max_mc{-1};
    s64 cpu_freq_min_khz{-1};
    s64 cpu_freq_max_khz{-1};
    bool freq_available{false};
    bool psi_available{false};
    s64 psi_max_x100{-1};
    std::vector<std::pair<std::string, double>> top_threads; ///< name, average CPU %
};

constexpr double STALL_THRESHOLD_MS = 100.0;
constexpr std::size_t MAX_STALL_REPORTS = 25;

Analysis Analyze(const Capture& capture);

std::string RenderTextReport(const Capture& capture, const Analysis& analysis);
std::string RenderEventsCsv(const Capture& capture);
std::string RenderSummaryJson(const Capture& capture, const Analysis& analysis);

// Exposed for tests.
double Percentile(std::vector<double> sorted_values, double p);

} // namespace PerfDiag
