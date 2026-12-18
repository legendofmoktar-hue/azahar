// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>

#if defined(__linux__)
#include <dirent.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif
#if defined(__ANDROID__)
#include <malloc.h>
#endif

#include "common/perf_diag.h"

namespace PerfDiag {

namespace detail {
std::atomic<bool> g_recording{false};
std::atomic<u64> g_frame_id{1};
} // namespace detail

namespace {

constexpr std::size_t EVENT_CAPACITY = std::size_t{1} << 17; // 8 MiB
constexpr std::size_t FRAME_CAPACITY = std::size_t{1} << 16; // ~36 min at 30 FPS
constexpr u64 TRANSLATION_BURST_GAP_NS = 20'000;

struct FrameAccum {
    std::array<std::atomic<u64>, METRIC_COUNT> ns{};
    std::array<std::atomic<u32>, METRIC_COUNT> count{};
    std::atomic<u32> jit_insns{};
    std::atomic<u32> tex_uploads{};
};

FrameAccum g_accum;
std::array<std::atomic<u64>, COUNTER_COUNT> g_counters{};
std::array<std::atomic<u64>, STARTUP_COUNTER_COUNT> g_startup{};
std::atomic<u64> g_task_id{0};
std::atomic<u64> g_load_begin_ns{0};
std::atomic<u64> g_load_end_ns{0};
std::atomic<u64> g_drained_ns{0};

// Event buffer
std::unique_ptr<Event[]> g_events;
std::unique_ptr<std::atomic<u8>[]> g_ready;
std::atomic<u64> g_head{0};
std::atomic<u64> g_dropped{0};
std::atomic<int> g_inflight{0};
std::atomic<u64> g_hook_calls{0};

// Frame buffer (written by the emulation thread only)
std::unique_ptr<FrameRecord[]> g_frames;
std::atomic<u64> g_frame_count{0};
std::atomic<u64> g_frames_dropped{0};
std::atomic<u64> g_frame_start_ns{0};
std::atomic<u64> g_first_frame_id{0};

std::atomic<State> g_state{State::Idle};
std::mutex g_control_mutex;
SessionInfo g_info;
u64 g_start_ns = 0;
u64 g_wall_start_s = 0;
std::vector<PoolCounters> g_pools_at_start;

std::mutex g_provider_mutex;
PoolProvider g_provider;
InfoProvider g_info_provider;

std::atomic<int> g_thermal_status{-1};
std::atomic<int> g_battery_temp{-1};

struct InflightGuard {
    InflightGuard() noexcept {
        g_inflight.fetch_add(1, std::memory_order_seq_cst);
    }
    ~InflightGuard() {
        g_inflight.fetch_sub(1, std::memory_order_release);
    }
};

u32 ThreadId() noexcept {
#if defined(__linux__)
    static thread_local const u32 tid = static_cast<u32>(::syscall(SYS_gettid));
    return tid;
#else
    static thread_local const u32 tid =
        static_cast<u32>(std::hash<std::thread::id>{}(std::this_thread::get_id()));
    return tid;
#endif
}

void EmitEvent(const Event& e) noexcept {
    InflightGuard guard;
    if (!detail::g_recording.load(std::memory_order_seq_cst)) {
        return;
    }
    g_hook_calls.fetch_add(1, std::memory_order_relaxed);
    const u64 idx = g_head.fetch_add(1, std::memory_order_relaxed);
    if (idx >= EVENT_CAPACITY) {
        g_dropped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    g_events[idx] = e;
    g_ready[idx].store(1, std::memory_order_release);
}

struct TaskTls {
    u64 task_id{};
    u64 shader_wait_ns{};
    u64 create_ns{};
    bool failed{};
    TaskKind kind{TaskKind::Other};
};
thread_local TaskTls t_task;
thread_local Phase t_phase = Phase::Gameplay;

u32 ClampUs(u64 ns) noexcept {
    const u64 us = ns / 1000;
    return us > 0xFFFFFFFFull ? 0xFFFFFFFFu : static_cast<u32>(us);
}

WaitCategory MetricToWaitCategory(Metric m) noexcept {
    switch (m) {
    case Metric::WaitWorker:
        return WaitCategory::WaitWorker;
    case Metric::WaitGpuPrevFrame:
        return WaitCategory::GpuPrevFrame;
    case Metric::WaitStreamBuffer:
        return WaitCategory::StreamBuffer;
    case Metric::WaitSchedulerFinish:
        return WaitCategory::SchedulerFinish;
    case Metric::WaitPresent:
        return WaitCategory::Present;
    case Metric::SyncPipelineProbe:
        return WaitCategory::SyncPipelineProbe;
    default:
        return WaitCategory::Count;
    }
}

// ---- system sampler (Linux / Android) --------------------------------------------------------

[[maybe_unused]] bool ReadFile(const char* path, std::string& out, std::size_t max = 1 << 16) {
    std::FILE* f = std::fopen(path, "re");
    if (!f) {
        return false;
    }
    out.clear();
    char buf[4096];
    std::size_t n;
    while (out.size() < max && (n = std::fread(buf, 1, sizeof(buf), f)) > 0) {
        out.append(buf, n);
    }
    std::fclose(f);
    return true;
}

[[maybe_unused]] s64 ParseKeyKb(const std::string& text, const char* key) {
    const std::size_t pos = text.find(key);
    if (pos == std::string::npos) {
        return -1;
    }
    return std::strtoll(text.c_str() + pos + std::strlen(key), nullptr, 10);
}

/// Parses "pid (comm) S ..." and returns utime+stime ticks, and the thread name.
[[maybe_unused]] bool ParseStat(const std::string& stat, s64& ticks, std::string* name) {
    const std::size_t open = stat.find('(');
    const std::size_t close = stat.rfind(')');
    if (open == std::string::npos || close == std::string::npos || close < open) {
        return false;
    }
    if (name) {
        *name = stat.substr(open + 1, close - open - 1);
    }
    // Fields after ")" start at field 3; utime is field 14, stime field 15.
    const char* p = stat.c_str() + close + 1;
    int field = 2;
    s64 utime = -1, stime = -1;
    while (*p) {
        while (*p == ' ') {
            ++p;
        }
        if (!*p) {
            break;
        }
        ++field;
        char* end = nullptr;
        const s64 value = std::strtoll(p, &end, 10);
        if (field == 14) {
            utime = value;
        } else if (field == 15) {
            stime = value;
            break;
        }
        while (*p && *p != ' ') {
            ++p;
        }
    }
    if (utime < 0 || stime < 0) {
        return false;
    }
    ticks = utime + stime;
    return true;
}

class Sampler {
public:
    void Start() {
        stop = false;
        samples.clear();
        samples.reserve(4096);
        names.clear();
        prev_threads.clear();
        sample_index = 0;
        worker = std::thread([this] { Loop(); });
    }

    void Stop() {
        {
            std::lock_guard lock{mutex};
            stop = true;
        }
        cv.notify_all();
        if (worker.joinable()) {
            worker.join();
        }
    }

    std::vector<SystemSample> samples;
    std::map<u32, std::string> names;

private:
    void Loop() {
        std::unique_lock lock{mutex};
        while (!stop) {
            lock.unlock();
            TakeSample();
            lock.lock();
            cv.wait_for(lock, std::chrono::seconds(1), [this] { return stop; });
        }
    }

    void TakeSample() {
        SystemSample s{};
        s.t_ns = NowNs();
        s.proc_cpu_ticks = -1;
        s.rss_kb = s.swap_kb = s.native_heap_kb = s.mem_available_kb = s.mem_total_kb = -1;
        s.psi_memory_some_avg10_x100 = -1;
        s.thermal_zone_max_mc = -1;
        s.cpu_freq_khz.fill(-1);
        s.cpu_online.fill(-1);
        s.thermal_status = g_thermal_status.load(std::memory_order_relaxed);
        s.battery_temp_c10 = g_battery_temp.load(std::memory_order_relaxed);
#if defined(__linux__)
        std::string text;
        if (ReadFile("/proc/self/stat", text)) {
            s64 ticks;
            if (ParseStat(text, ticks, nullptr)) {
                s.proc_cpu_ticks = ticks;
            }
        }
        if (ReadFile("/proc/self/status", text)) {
            s.rss_kb = ParseKeyKb(text, "VmRSS:");
            s.swap_kb = ParseKeyKb(text, "VmSwap:");
        }
        if (ReadFile("/proc/meminfo", text)) {
            s.mem_total_kb = ParseKeyKb(text, "MemTotal:");
            s.mem_available_kb = ParseKeyKb(text, "MemAvailable:");
        }
        if (ReadFile("/proc/pressure/memory", text)) {
            const std::size_t pos = text.find("avg10=");
            if (pos != std::string::npos) {
                s.psi_memory_some_avg10_x100 =
                    static_cast<s64>(std::strtod(text.c_str() + pos + 6, nullptr) * 100.0);
            }
        }
#if defined(__ANDROID__)
        {
            const struct mallinfo mi = ::mallinfo();
            s.native_heap_kb = (static_cast<s64>(mi.uordblks) + static_cast<s64>(mi.hblkhd)) / 1024;
        }
#endif
        for (int cpu = 0; cpu < 8; ++cpu) {
            char path[96];
            std::snprintf(path, sizeof(path),
                          "/sys/devices/system/cpu/cpu%d/cpufreq/scaling_cur_freq", cpu);
            if (ReadFile(path, text, 64)) {
                s.cpu_freq_khz[cpu] = static_cast<s32>(std::strtol(text.c_str(), nullptr, 10));
            }
            std::snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/online", cpu);
            if (ReadFile(path, text, 16)) {
                s.cpu_online[cpu] = static_cast<s8>(std::strtol(text.c_str(), nullptr, 10));
            }
        }
        for (int zone = 0; zone < 24; ++zone) {
            char path[96];
            std::snprintf(path, sizeof(path), "/sys/class/thermal/thermal_zone%d/temp", zone);
            if (ReadFile(path, text, 32)) {
                const s64 mc = std::strtoll(text.c_str(), nullptr, 10);
                s.thermal_zone_max_mc = std::max(s.thermal_zone_max_mc, mc);
            }
        }
        if ((sample_index++ % 2) == 0) {
            SampleThreads(s);
        }
#endif
        samples.push_back(std::move(s));
    }

#if defined(__linux__)
    void SampleThreads(SystemSample& s) {
        DIR* dir = ::opendir("/proc/self/task");
        if (!dir) {
            return;
        }
        std::unordered_map<u32, s64> current;
        std::string text;
        while (const dirent* entry = ::readdir(dir)) {
            if (entry->d_name[0] < '0' || entry->d_name[0] > '9') {
                continue;
            }
            const u32 tid = static_cast<u32>(std::strtoul(entry->d_name, nullptr, 10));
            char path[64];
            std::snprintf(path, sizeof(path), "/proc/self/task/%u/stat", tid);
            std::string name;
            s64 ticks;
            if (ReadFile(path, text, 1024) && ParseStat(text, ticks, &name)) {
                current[tid] = ticks;
                names[tid] = name;
                const auto it = prev_threads.find(tid);
                const s64 delta = ticks - (it != prev_threads.end() ? it->second : 0);
                if (it != prev_threads.end() && delta > 0) {
                    s.threads.push_back({tid, static_cast<u32>(delta)});
                }
            }
        }
        ::closedir(dir);
        prev_threads = std::move(current);
    }
#endif

    std::thread worker;
    std::mutex mutex;
    std::condition_variable cv;
    bool stop = false;
    std::unordered_map<u32, s64> prev_threads;
    u32 sample_index = 0;
};

Sampler g_sampler;

void ResetAll() {
    for (auto& v : g_accum.ns) {
        v.store(0, std::memory_order_relaxed);
    }
    for (auto& v : g_accum.count) {
        v.store(0, std::memory_order_relaxed);
    }
    g_accum.jit_insns.store(0, std::memory_order_relaxed);
    g_accum.tex_uploads.store(0, std::memory_order_relaxed);
    for (auto& c : g_counters) {
        c.store(0, std::memory_order_relaxed);
    }
    g_head.store(0, std::memory_order_relaxed);
    g_dropped.store(0, std::memory_order_relaxed);
    g_hook_calls.store(0, std::memory_order_relaxed);
    g_frame_count.store(0, std::memory_order_relaxed);
    g_frames_dropped.store(0, std::memory_order_relaxed);
    g_frame_start_ns.store(0, std::memory_order_relaxed);
    for (auto& s : g_startup) {
        s.store(0, std::memory_order_relaxed);
    }
    g_load_begin_ns.store(0, std::memory_order_relaxed);
    g_load_end_ns.store(0, std::memory_order_relaxed);
    g_drained_ns.store(0, std::memory_order_relaxed);
    for (std::size_t i = 0; i < EVENT_CAPACITY; ++i) {
        g_ready[i].store(0, std::memory_order_relaxed);
    }
}

std::vector<PoolCounters> QueryPools() {
    std::lock_guard lock{g_provider_mutex};
    return g_provider ? g_provider() : std::vector<PoolCounters>{};
}

} // namespace

// ---------------------------------------------------------------------------------------------
// Names
// ---------------------------------------------------------------------------------------------

const char* MetricName(Metric m) noexcept {
    switch (m) {
    case Metric::WaitWorker:
        return "wait_worker";
    case Metric::WaitGpuPrevFrame:
        return "wait_gpu_prev_frame";
    case Metric::WaitStreamBuffer:
        return "wait_stream_buffer";
    case Metric::WaitSchedulerFinish:
        return "wait_scheduler_finish";
    case Metric::WaitPresent:
        return "wait_present";
    case Metric::SyncPipelineProbe:
        return "sync_pipeline_probe";
    case Metric::TexDecode:
        return "tex_decode";
    case Metric::TexStaging:
        return "tex_staging";
    case Metric::TexUploadRecord:
        return "tex_upload_record";
    case Metric::TexAlloc:
        return "tex_alloc";
    case Metric::JitRun:
        return "jit_run";
    case Metric::JitInvalidate:
        return "jit_invalidate";
    default:
        return "?";
    }
}

bool IsWaitMetric(Metric m) noexcept {
    switch (m) {
    case Metric::WaitWorker:
    case Metric::WaitGpuPrevFrame:
    case Metric::WaitStreamBuffer:
    case Metric::WaitSchedulerFinish:
    case Metric::WaitPresent:
    case Metric::SyncPipelineProbe:
        return true;
    default:
        return false;
    }
}

const char* CounterName(Counter c) noexcept {
    switch (c) {
    case Counter::PipelineLookupFast:
        return "pipeline_lookup_fast_same_state";
    case Counter::PipelineLookupHit:
        return "pipeline_lookup_hit";
    case Counter::PipelineLookupMiss:
        return "pipeline_lookup_miss_new_pipeline";
    case Counter::PipelineDuplicateReq:
        return "pipeline_duplicate_request_while_building";
    case Counter::PipelineNotQueued:
        return "pipeline_request_skipped_shaders_pending";
    case Counter::PipelineSyncProbeOk:
        return "pipeline_sync_probe_ok";
    case Counter::PipelineBuildFailed:
        return "pipeline_build_failed";
    case Counter::ShaderBuildFailed:
        return "shader_build_failed";
    case Counter::TexUploads:
        return "texture_uploads";
    case Counter::TexUploadBytes:
        return "texture_upload_bytes";
    case Counter::TexDecodes:
        return "texture_decodes";
    case Counter::TexDecodeBytes:
        return "texture_decode_source_bytes";
    case Counter::TexAllocs:
        return "texture_allocs";
    case Counter::TexDownloads:
        return "texture_downloads";
    case Counter::JitRunCalls:
        return "jit_run_calls";
    case Counter::JitTranslatedInsns:
        return "jit_translated_instructions";
    case Counter::JitTranslationBursts:
        return "jit_translation_bursts";
    case Counter::JitTranslationSpanNs:
        return "jit_translation_span_ns";
    case Counter::JitInvalidations:
        return "jit_invalidate_calls";
    case Counter::JitClears:
        return "jit_clear_calls";
    default:
        return "?";
    }
}

const char* StartupCounterName(StartupCounter c) noexcept {
    switch (c) {
    case StartupCounter::DiskCachePipelinesDiscovered:
        return "disk_cache_pipelines_discovered";
    case StartupCounter::DiskCachePipelinesQueued:
        return "disk_cache_pipelines_queued_for_build";
    case StartupCounter::DiskCachePipelinesNotQueued:
        return "disk_cache_pipelines_not_queued_shaders_pending";
    case StartupCounter::DiskCachePipelinesDone:
        return "disk_cache_pipelines_done_when_loader_finished";
    case StartupCounter::StartupPipelineTasksQueued:
        return "startup_pipeline_tasks_queued";
    case StartupCounter::StartupPipelineTasksDone:
        return "startup_pipeline_tasks_done";
    case StartupCounter::StartupShaderTasksQueued:
        return "startup_shader_tasks_queued";
    case StartupCounter::StartupShaderTasksDone:
        return "startup_shader_tasks_done";
    case StartupCounter::GameplayPipelineTasksQueued:
        return "gameplay_pipeline_tasks_queued";
    case StartupCounter::GameplayPipelineTasksDone:
        return "gameplay_pipeline_tasks_done";
    case StartupCounter::GameplayShaderTasksQueued:
        return "gameplay_shader_tasks_queued";
    case StartupCounter::GameplayShaderTasksDone:
        return "gameplay_shader_tasks_done";
    default:
        return "?";
    }
}

const char* WaitCategoryName(WaitCategory c) noexcept {
    switch (c) {
    case WaitCategory::WaitWorker:
        return "emu_thread_wait_worker_drain";
    case WaitCategory::GpuPrevFrame:
        return "emu_thread_wait_gpu_prev_frame";
    case WaitCategory::StreamBuffer:
        return "wait_stream_buffer_gpu";
    case WaitCategory::SchedulerFinish:
        return "emu_thread_scheduler_finish";
    case WaitCategory::Present:
        return "present_wait";
    case WaitCategory::SyncPipelineProbe:
        return "sync_pipeline_probe_on_emu_thread";
    case WaitCategory::PipelineQueued:
        return "sched_worker_wait_pipeline_not_started";
    case WaitCategory::PipelineBuilding:
        return "sched_worker_wait_pipeline_building";
    case WaitCategory::PipelineCacheLoad:
        return "sched_worker_wait_cache_load_pipeline";
    case WaitCategory::PipelineUnknown:
        return "sched_worker_wait_pipeline_queued_before_recording";
    default:
        return "?";
    }
}

std::string EventCodeName(u64 code) {
    if (code >= METRIC_CODE_BASE) {
        const u64 m = code - METRIC_CODE_BASE;
        return m < METRIC_COUNT ? MetricName(static_cast<Metric>(m)) : "?";
    }
    return WaitCategoryName(static_cast<WaitCategory>(code));
}

const char* TaskKindName(TaskKind k) noexcept {
    switch (k) {
    case TaskKind::VertexShader:
        return "vertex_shader";
    case TaskKind::FragmentShader:
        return "fragment_shader";
    case TaskKind::GeometryShader:
        return "geometry_shader";
    case TaskKind::Pipeline:
        return "pipeline";
    default:
        return "other";
    }
}

// ---------------------------------------------------------------------------------------------
// Hot path
// ---------------------------------------------------------------------------------------------

namespace detail {
void AddMetricSlow(Metric m, u64 ns) noexcept {
    const auto i = static_cast<std::size_t>(m);
    g_accum.ns[i].fetch_add(ns, std::memory_order_relaxed);
    g_accum.count[i].fetch_add(1, std::memory_order_relaxed);
}

void CountSlow(Counter c, u64 n) noexcept {
    g_counters[static_cast<std::size_t>(c)].fetch_add(n, std::memory_order_relaxed);
    if (c == Counter::JitTranslatedInsns) {
        g_accum.jit_insns.fetch_add(static_cast<u32>(n), std::memory_order_relaxed);
    } else if (c == Counter::TexUploads) {
        g_accum.tex_uploads.fetch_add(static_cast<u32>(n), std::memory_order_relaxed);
    }
}
} // namespace detail

u64 NextTaskId() noexcept {
    return g_task_id.fetch_add(1, std::memory_order_relaxed) + 1;
}

void CountStartupSlow(StartupCounter c, u64 n) noexcept {
    g_startup[static_cast<std::size_t>(c)].fetch_add(n, std::memory_order_relaxed);
}

void RecordWait(WaitCategory category, u64 frame, u64 task, u64 duration_ns, u64 aux) noexcept {
    if (!Recording() || duration_ns < WAIT_EVENT_THRESHOLD_NS) {
        return;
    }
    Event e{};
    e.t_ns = NowNs();
    e.frame = frame;
    e.task = task;
    e.a = duration_ns;
    e.b = static_cast<u64>(category);
    e.c = aux;
    e.thread = ThreadId();
    e.type = static_cast<u16>(EventType::Wait);
    EmitEvent(e);
}

namespace {
thread_local ScopedMetric* t_scope = nullptr;
}

void ScopedMetric::Link() noexcept {
    parent = t_scope;
    t_scope = this;
}

void ScopedMetric::End() noexcept {
    const u64 end = NowNs();
    const u64 dur = end > begin ? end - begin : 0;
    t_scope = parent;
    if (parent) {
        parent->child_ns += dur;
    }
    detail::AddMetricSlow(metric, dur > child_ns ? dur - child_ns : 0);
    if (dur >= WAIT_EVENT_THRESHOLD_NS) {
        const WaitCategory cat = MetricToWaitCategory(metric);
        Event e{};
        e.t_ns = end;
        e.frame = CurrentFrame();
        e.a = dur;
        e.b = cat != WaitCategory::Count ? static_cast<u64>(cat)
                                         : METRIC_CODE_BASE + static_cast<u64>(metric);
        e.thread = ThreadId();
        e.type = static_cast<u16>(EventType::Wait);
        EmitEvent(e);
    }
}

Phase CurrentPhase() noexcept {
    return t_phase;
}

ScopedPhase::ScopedPhase(Phase p) noexcept : previous{t_phase} {
    t_phase = p;
}

ScopedPhase::~ScopedPhase() {
    t_phase = previous;
}

TaskOrigin BeginSubmit(Pool pool) noexcept {
    TaskOrigin o{};
    o.task_id = NextTaskId();
    o.frame = CurrentFrame();
    o.submit_ns = NowNs();
    o.phase = CurrentPhase();
    o.pool = pool;
    const bool startup = o.phase == Phase::Startup;
    if (pool == Pool::Pipeline) {
        CountStartup(startup ? StartupCounter::StartupPipelineTasksQueued
                             : StartupCounter::GameplayPipelineTasksQueued);
    } else {
        CountStartup(startup ? StartupCounter::StartupShaderTasksQueued
                             : StartupCounter::GameplayShaderTasksQueued);
    }
    return o;
}

void TaskStarted(const TaskOrigin& origin, u64) noexcept {
    t_task = TaskTls{};
    t_task.task_id = origin.task_id;
}

void TaskFinished(const TaskOrigin& origin, u64 start_ns, u64 end_ns) noexcept {
    const bool startup = origin.phase == Phase::Startup;
    const TaskTls tls = t_task;
    t_task = TaskTls{};
    if (origin.pool == Pool::Pipeline) {
        CountStartup(startup ? StartupCounter::StartupPipelineTasksDone
                             : StartupCounter::GameplayPipelineTasksDone);
        if (startup && g_load_end_ns.load(std::memory_order_relaxed) != 0 &&
            g_startup[static_cast<std::size_t>(StartupCounter::StartupPipelineTasksDone)].load(
                std::memory_order_relaxed) >=
                g_startup[static_cast<std::size_t>(StartupCounter::StartupPipelineTasksQueued)]
                    .load(std::memory_order_relaxed)) {
            u64 expected = 0;
            g_drained_ns.compare_exchange_strong(expected, end_ns, std::memory_order_relaxed);
        }
    } else {
        CountStartup(startup ? StartupCounter::StartupShaderTasksDone
                             : StartupCounter::GameplayShaderTasksDone);
    }
    if (!Recording()) {
        return;
    }
    Event e{};
    e.t_ns = end_ns;
    e.frame = origin.frame;
    e.task = origin.task_id;
    e.a = start_ns;
    e.b = origin.submit_ns;
    e.c = static_cast<u64>(ClampUs(tls.shader_wait_ns)) |
          (static_cast<u64>(ClampUs(tls.create_ns)) << 32);
    e.d = CurrentFrame();
    e.thread = ThreadId();
    e.type = static_cast<u16>(EventType::Task);
    e.flags = static_cast<u16>((origin.pool == Pool::Shader ? TASK_FLAG_SHADER_POOL : 0) |
                               (startup ? TASK_FLAG_STARTUP : 0) |
                               (tls.failed ? TASK_FLAG_FAILED : 0) | TaskFlagsKind(tls.kind));
    EmitEvent(e);
}

u64 CurrentTaskId() noexcept {
    return t_task.task_id;
}

void TaskSetKind(TaskKind kind) noexcept {
    if (!Recording()) {
        return;
    }
    t_task.kind = kind;
}

void TaskAddShaderWait(u64 ns) noexcept {
    if (!Recording()) {
        return;
    }
    t_task.shader_wait_ns += ns;
}

void TaskAddCreate(u64 ns) noexcept {
    if (!Recording()) {
        return;
    }
    t_task.create_ns += ns;
}

void TaskMarkFailed() noexcept {
    if (!Recording()) {
        return;
    }
    t_task.failed = true;
}

void JitTranslatorCalledSlow() noexcept {
    thread_local u64 burst_start = 0;
    thread_local u64 last_call = 0;
    const u64 now = NowNs();
    if (last_call != 0 && now - last_call > TRANSLATION_BURST_GAP_NS) {
        detail::CountSlow(Counter::JitTranslationBursts, 1);
        detail::CountSlow(Counter::JitTranslationSpanNs, last_call - burst_start);
        burst_start = now;
    } else if (last_call == 0) {
        burst_start = now;
    }
    last_call = now;
    detail::CountSlow(Counter::JitTranslatedInsns, 1);
}

void OnFrameBoundary() noexcept {
    if (!Recording()) {
        return; // diagnostics off: no frame bookkeeping at all
    }
    const u64 id = detail::g_frame_id.load(std::memory_order_relaxed);
    const u64 now = NowNs();
    const u64 start = g_frame_start_ns.load(std::memory_order_relaxed);
    if (start != 0) {
        InflightGuard guard;
        if (detail::g_recording.load(std::memory_order_seq_cst)) {
            FrameRecord r{};
            r.id = id;
            r.start_ns = start;
            r.end_ns = now;
            for (std::size_t i = 0; i < METRIC_COUNT; ++i) {
                r.metric_us[i] = ClampUs(g_accum.ns[i].exchange(0, std::memory_order_relaxed));
                r.metric_count[i] = g_accum.count[i].exchange(0, std::memory_order_relaxed);
            }
            r.jit_insns = g_accum.jit_insns.exchange(0, std::memory_order_relaxed);
            r.tex_uploads = g_accum.tex_uploads.exchange(0, std::memory_order_relaxed);
            const u64 index = g_frame_count.load(std::memory_order_relaxed);
            if (index < FRAME_CAPACITY) {
                g_frames[index] = r;
                g_frame_count.store(index + 1, std::memory_order_release);
            } else {
                g_frames_dropped.fetch_add(1, std::memory_order_relaxed);
            }
        }
    } else {
        // First boundary of the recording: the partial frame before it is not measured.
        g_first_frame_id.store(id + 1, std::memory_order_relaxed);
        for (std::size_t i = 0; i < METRIC_COUNT; ++i) {
            g_accum.ns[i].store(0, std::memory_order_relaxed);
            g_accum.count[i].store(0, std::memory_order_relaxed);
        }
        g_accum.jit_insns.store(0, std::memory_order_relaxed);
        g_accum.tex_uploads.store(0, std::memory_order_relaxed);
    }
    g_frame_start_ns.store(now, std::memory_order_relaxed);
    detail::g_frame_id.store(id + 1, std::memory_order_relaxed);
}

void OnCacheLoadBegin() noexcept {
    if (!Recording()) {
        return;
    }
    g_load_begin_ns.store(NowNs(), std::memory_order_relaxed);
    g_load_end_ns.store(0, std::memory_order_relaxed);
    g_drained_ns.store(0, std::memory_order_relaxed);
}

void OnCacheLoadEnd() noexcept {
    if (!Recording()) {
        return;
    }
    const u64 now = NowNs();
    g_load_end_ns.store(now, std::memory_order_relaxed);
    const auto done =
        g_startup[static_cast<std::size_t>(StartupCounter::StartupPipelineTasksDone)].load(
            std::memory_order_relaxed);
    const auto queued =
        g_startup[static_cast<std::size_t>(StartupCounter::StartupPipelineTasksQueued)].load(
            std::memory_order_relaxed);
    if (done >= queued) {
        u64 expected = 0;
        g_drained_ns.compare_exchange_strong(expected, now, std::memory_order_relaxed);
    }
}

// ---------------------------------------------------------------------------------------------
// Control
// ---------------------------------------------------------------------------------------------

State GetState() noexcept {
    return g_state.load(std::memory_order_acquire);
}

void SetPoolProvider(PoolProvider provider) {
    std::lock_guard lock{g_provider_mutex};
    g_provider = std::move(provider);
}

void ClearPoolProvider() {
    std::lock_guard lock{g_provider_mutex};
    g_provider = nullptr;
}

void SetInfoProvider(InfoProvider provider) {
    std::lock_guard lock{g_provider_mutex};
    g_info_provider = std::move(provider);
}

void ClearInfoProvider() {
    std::lock_guard lock{g_provider_mutex};
    g_info_provider = nullptr;
}

void ReportThermal(int thermal_status, int battery_temp_c10) noexcept {
    g_thermal_status.store(thermal_status, std::memory_order_relaxed);
    g_battery_temp.store(battery_temp_c10, std::memory_order_relaxed);
}

bool Start(SessionInfo info) {
    std::lock_guard lock{g_control_mutex};
    if (g_state.load() != State::Idle) {
        return false;
    }
    if (!g_events) {
        g_events = std::make_unique<Event[]>(EVENT_CAPACITY);
        g_ready = std::make_unique<std::atomic<u8>[]>(EVENT_CAPACITY);
        g_frames = std::make_unique<FrameRecord[]>(FRAME_CAPACITY);
    }
    ResetAll();
    g_info = std::move(info);
    {
        std::lock_guard provider_lock{g_provider_mutex};
        if (g_info_provider) {
            for (auto& kv : g_info_provider()) {
                g_info.settings.push_back(std::move(kv));
            }
        }
    }
    g_pools_at_start = QueryPools();
    g_start_ns = NowNs();
    g_wall_start_s = static_cast<u64>(std::chrono::duration_cast<std::chrono::seconds>(
                                          std::chrono::system_clock::now().time_since_epoch())
                                          .count());
    detail::g_frame_id.store(1, std::memory_order_relaxed);
    g_first_frame_id.store(1, std::memory_order_relaxed);
    g_sampler.Start();
    g_state.store(State::Recording, std::memory_order_release);
    detail::g_recording.store(true, std::memory_order_seq_cst);
    return true;
}

namespace {
void Calibrate(Capture& c) {
    constexpr int N = 20000;
    u64 sink = 0;
    const u64 t0 = NowNs();
    for (int i = 0; i < N; ++i) {
        sink += NowNs();
    }
    const u64 t1 = NowNs();
    std::atomic<u64> a{0};
    for (int i = 0; i < N; ++i) {
        a.fetch_add(static_cast<u64>(i), std::memory_order_relaxed);
        sink += a.load(std::memory_order_relaxed);
    }
    const u64 t2 = NowNs();
    // Event emission cost is measured against a private scratch buffer so the capture is intact.
    std::vector<Event> scratch(1024);
    std::atomic<int> inflight{0};
    for (int i = 0; i < N; ++i) {
        inflight.fetch_add(1, std::memory_order_seq_cst);
        scratch[static_cast<std::size_t>(i) & 1023] = Event{};
        sink += scratch[static_cast<std::size_t>(i) & 1023].t_ns;
        inflight.fetch_sub(1, std::memory_order_release);
    }
    const u64 t3 = NowNs();
    c.calibration_ns = {(t1 - t0) / N, (t2 - t1) / N, (t3 - t2) / N};
    if (sink == 42) {
        c.calibration_ns[0] += 0; // keep the loops observable
    }
}
} // namespace

bool Stop(Capture& out) {
    {
        std::lock_guard lock{g_control_mutex};
        if (g_state.load() != State::Recording) {
            return false;
        }
        g_state.store(State::Analyzing, std::memory_order_release);
    }
    // Stop producers: after the flag is cleared, wait for in-flight emitters to finish so that the
    // buffers can be read without racing with writers.
    detail::g_recording.store(false, std::memory_order_seq_cst);
    while (g_inflight.load(std::memory_order_acquire) > 0) {
        std::this_thread::yield();
    }
    g_sampler.Stop();

    out = Capture{};
    out.info = std::move(g_info);
    out.start_ns = g_start_ns;
    out.wall_start_epoch_s = g_wall_start_s;
    out.stop_ns = NowNs();
    out.first_frame_id = g_first_frame_id.load(std::memory_order_relaxed);
    const u64 frame_count = g_frame_count.load(std::memory_order_acquire);
    out.frames.assign(g_frames.get(), g_frames.get() + frame_count);
    const u64 head = std::min<u64>(g_head.load(std::memory_order_relaxed), EVENT_CAPACITY);
    out.events.reserve(head);
    for (u64 i = 0; i < head; ++i) {
        if (g_ready[i].load(std::memory_order_acquire) != 0) {
            out.events.push_back(g_events[i]);
        }
    }
    std::stable_sort(out.events.begin(), out.events.end(),
                     [](const Event& a, const Event& b) { return a.t_ns < b.t_ns; });
    out.samples = std::move(g_sampler.samples);
    for (const auto& [tid, name] : g_sampler.names) {
        out.thread_names.emplace_back(tid, name);
    }
    for (std::size_t i = 0; i < COUNTER_COUNT; ++i) {
        out.counters[i] = g_counters[i].load(std::memory_order_relaxed);
    }
    for (std::size_t i = 0; i < STARTUP_COUNTER_COUNT; ++i) {
        out.startup[i] = g_startup[i].load(std::memory_order_relaxed);
    }
    out.load_begin_ns = g_load_begin_ns.load(std::memory_order_relaxed);
    out.load_end_ns = g_load_end_ns.load(std::memory_order_relaxed);
    out.startup_drained_ns = g_drained_ns.load(std::memory_order_relaxed);
    out.pools_at_start = std::move(g_pools_at_start);
    out.pools_at_stop = QueryPools();
    out.dropped_events = g_dropped.load(std::memory_order_relaxed);
    out.dropped_frames = g_frames_dropped.load(std::memory_order_relaxed);
    out.hook_calls = g_hook_calls.load(std::memory_order_relaxed);
    Calibrate(out);
    {
        // Estimated cost: two clock reads and one atomic add per timed interval, one event write
        // per emitted event, one clock read per translated-instruction call.
        u64 intervals = 0;
        for (const auto& f : out.frames) {
            for (const u32 n : f.metric_count) {
                intervals += n;
            }
        }
        const u64 jit_calls = out.counters[static_cast<std::size_t>(Counter::JitTranslatedInsns)];
        out.overhead_estimate_ns =
            intervals * (2 * out.calibration_ns[0] + out.calibration_ns[1]) +
            out.events.size() * (out.calibration_ns[0] + out.calibration_ns[2]) +
            jit_calls * (out.calibration_ns[0] + out.calibration_ns[1]);
    }
    {
        // Release the (large) bounded buffers: nothing is allocated or kept while not recording.
        // Safe: producers are quiesced (flag cleared, in-flight count zero) and every emitter
        // re-checks the flag under the in-flight guard before touching them.
        std::lock_guard lock{g_control_mutex};
        g_events.reset();
        g_ready.reset();
        g_frames.reset();
        g_state.store(State::Idle, std::memory_order_release);
    }
    return true;
}

} // namespace PerfDiag
