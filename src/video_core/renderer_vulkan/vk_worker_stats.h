// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <limits>
#include <string_view>
#include <utility>

#include "common/common_types.h"
#include "common/logging/log.h"
#include "common/perf_diag.h"
#include "common/thread_worker.h"

namespace Vulkan {

/// Diagnostics are only collected on Android. Elsewhere the wrappers below forward directly.
#ifdef __ANDROID__
inline constexpr bool WORKER_DIAGNOSTICS_ENABLED = true;
#else
inline constexpr bool WORKER_DIAGNOSTICS_ENABLED = false;
#endif

/// Logs one line when a single blocking wait took 500 ms or more, naming where it happened.
/// At most one line per 2 s is written, the number of waits skipped meanwhile is reported in the
/// next line. Costs two clock reads per call site and nothing else for short waits. Android only.
inline void ReportLongWait(std::string_view where, std::chrono::steady_clock::duration waited) {
    if constexpr (WORKER_DIAGNOSTICS_ENABLED) {
        using namespace std::chrono_literals;
        if (waited < 500ms) {
            return;
        }
        static std::atomic<s64> last_log_ns{std::numeric_limits<s64>::min()};
        static std::atomic<u32> suppressed{0};
        const s64 now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                               std::chrono::steady_clock::now().time_since_epoch())
                               .count();
        s64 last = last_log_ns.load(std::memory_order_relaxed);
        const bool within_window =
            last != std::numeric_limits<s64>::min() && now_ns - last < 2'000'000'000;
        if (within_window ||
            !last_log_ns.compare_exchange_strong(last, now_ns, std::memory_order_relaxed)) {
            suppressed.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        LOG_WARNING(Render_Vulkan, "LONG_WAIT {}: {} ms ({} other long waits not logged)", where,
                    std::chrono::duration_cast<std::chrono::milliseconds>(waited).count(),
                    suppressed.exchange(0, std::memory_order_relaxed));
    }
}

/// Lock-free counters for one worker pool. All counters are monotonic unsigned 64-bit values
/// (nanosecond totals would take centuries to wrap), updated with relaxed atomics only.
class WorkerPoolStats {
public:
    using Clock = std::chrono::steady_clock;

    struct Snapshot {
        u64 submitted;
        u64 started;
        u64 completed;
        u64 max_pending;
        u64 total_exec_ns;
        u64 max_exec_ns;
        u64 total_queue_ns;
        u64 max_queue_ns;
        u64 waits;
        u64 total_wait_ns;
        u64 max_wait_ns;
        u64 shader_waits;
        u64 total_shader_wait_ns;
        u64 max_shader_wait_ns;

        /// Tasks queued but not yet picked up by a worker (approximate, see OnSubmit).
        u64 Pending() const {
            return submitted > started ? submitted - started : 0;
        }
    };

    /// Called by the submitting thread before the task is queued.
    /// "Pending" is submitted - started. The two counters are read separately, so a value taken
    /// at the same instant as another thread's update can be off by a task; the maximum is a
    /// close estimate, not an exact figure.
    void OnSubmit() noexcept {
        submitted.fetch_add(1, std::memory_order_relaxed);
        const u64 started_now = started.load(std::memory_order_relaxed);
        const u64 submitted_now = submitted.load(std::memory_order_relaxed);
        UpdateMax(max_pending, submitted_now > started_now ? submitted_now - started_now : 0);
    }

    /// Called by a worker thread right before it runs a task.
    /// `queued_for` is the time the task spent between submission and this moment.
    void OnStart(Clock::duration queued_for) noexcept {
        const u64 ns = ToNs(queued_for);
        total_queue_ns.fetch_add(ns, std::memory_order_relaxed);
        UpdateMax(max_queue_ns, ns);
        started.fetch_add(1, std::memory_order_relaxed);
    }

    /// Called by a worker thread after a task ran. Returns the completed task count.
    u64 OnFinish(Clock::duration duration) noexcept {
        const u64 ns = ToNs(duration);
        total_exec_ns.fetch_add(ns, std::memory_order_relaxed);
        UpdateMax(max_exec_ns, ns);
        return completed.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    /// A consumer actually blocked until a pipeline of this pool was built. Returns the count.
    u64 OnWait(Clock::duration duration) noexcept {
        const u64 ns = ToNs(duration);
        total_wait_ns.fetch_add(ns, std::memory_order_relaxed);
        UpdateMax(max_wait_ns, ns);
        return waits.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    /// A task of this pool blocked until a shader (another pool) was compiled.
    void OnShaderWait(Clock::duration duration) noexcept {
        const u64 ns = ToNs(duration);
        total_shader_wait_ns.fetch_add(ns, std::memory_order_relaxed);
        UpdateMax(max_shader_wait_ns, ns);
        shader_waits.fetch_add(1, std::memory_order_relaxed);
    }

    Snapshot Get() const noexcept {
        // started is read before submitted so that submitted >= started in the snapshot.
        Snapshot s{};
        s.started = started.load(std::memory_order_relaxed);
        s.submitted = submitted.load(std::memory_order_relaxed);
        s.completed = completed.load(std::memory_order_relaxed);
        s.max_pending = max_pending.load(std::memory_order_relaxed);
        s.total_exec_ns = total_exec_ns.load(std::memory_order_relaxed);
        s.max_exec_ns = max_exec_ns.load(std::memory_order_relaxed);
        s.total_queue_ns = total_queue_ns.load(std::memory_order_relaxed);
        s.max_queue_ns = max_queue_ns.load(std::memory_order_relaxed);
        s.waits = waits.load(std::memory_order_relaxed);
        s.total_wait_ns = total_wait_ns.load(std::memory_order_relaxed);
        s.max_wait_ns = max_wait_ns.load(std::memory_order_relaxed);
        s.shader_waits = shader_waits.load(std::memory_order_relaxed);
        s.total_shader_wait_ns = total_shader_wait_ns.load(std::memory_order_relaxed);
        s.max_shader_wait_ns = max_shader_wait_ns.load(std::memory_order_relaxed);
        return s;
    }

private:
    static u64 ToNs(Clock::duration d) noexcept {
        const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(d).count();
        return ns > 0 ? static_cast<u64>(ns) : 0;
    }

    static void UpdateMax(std::atomic<u64>& target, u64 value) noexcept {
        u64 current = target.load(std::memory_order_relaxed);
        while (current < value &&
               !target.compare_exchange_weak(current, value, std::memory_order_relaxed)) {
        }
    }

    std::atomic<u64> submitted{};
    std::atomic<u64> started{};
    std::atomic<u64> completed{};
    std::atomic<u64> max_pending{};
    std::atomic<u64> total_exec_ns{};
    std::atomic<u64> max_exec_ns{};
    std::atomic<u64> total_queue_ns{};
    std::atomic<u64> max_queue_ns{};
    std::atomic<u64> waits{};
    std::atomic<u64> total_wait_ns{};
    std::atomic<u64> max_wait_ns{};
    std::atomic<u64> shader_waits{};
    std::atomic<u64> total_shader_wait_ns{};
    std::atomic<u64> max_shader_wait_ns{};
};

namespace detail {
/// Declared as the first base of MeasuredThreadWorker so that it is destroyed after the worker
/// threads have been joined: running tasks touch these counters until then.
struct WorkerStatsHolder {
    explicit WorkerStatsHolder(std::string_view label_) : label{label_} {}

    WorkerPoolStats stats;
    std::string_view label;
};
} // namespace detail

/// Common::ThreadWorker that also records WorkerPoolStats. Only QueueWork() is wrapped; the
/// queueing, wake-up and shutdown behaviour is the unchanged base implementation.
class MeasuredThreadWorker : private detail::WorkerStatsHolder, public Common::ThreadWorker {
public:
    /// A summary is logged every this many completed tasks / waits (never per task).
    static constexpr u64 LOG_INTERVAL = 128;
    static constexpr u64 WAIT_LOG_INTERVAL = 64;

    MeasuredThreadWorker(std::size_t num_workers, std::string_view name,
                         PerfDiag::Pool pool_ = PerfDiag::Pool::Pipeline)
        : detail::WorkerStatsHolder{name}, Common::ThreadWorker{num_workers, name}, pool{pool_},
          worker_count{num_workers} {}

    /// Queues a task. Returns the diagnostic task id (0 when diagnostics are compiled out) so that
    /// the owner of the work can later tell which task a waiter is waiting for.
    template <class F>
    u64 QueueWork(F&& work) {
        if constexpr (!WORKER_DIAGNOSTICS_ENABLED) {
            Common::ThreadWorker::QueueWork(std::forward<F>(work));
            return 0;
        } else {
            // The originating frame and phase are captured here, on the submitting thread, and
            // travel with the task so that its completion is never attributed to whichever frame
            // happens to be running when it finishes.
            const PerfDiag::TaskOrigin origin = PerfDiag::BeginSubmit(pool);
            stats.OnSubmit();
            Common::ThreadWorker::QueueWork(
                [this, origin, submit_time = WorkerPoolStats::Clock::now(),
                 task = std::decay_t<F>(std::forward<F>(work))]() mutable {
                    const auto begin = WorkerPoolStats::Clock::now();
                    const u64 begin_ns = PerfDiag::NowNs();
                    stats.OnStart(begin - submit_time);
                    PerfDiag::TaskStarted(origin, begin_ns);
                    task();
                    const u64 end_ns = PerfDiag::NowNs();
                    const u64 done = stats.OnFinish(WorkerPoolStats::Clock::now() - begin);
                    PerfDiag::TaskFinished(origin, begin_ns, end_ns);
                    if (done % LOG_INTERVAL == 0) {
                        LogSummary();
                    }
                });
            return origin.task_id;
        }
    }

    /// Waits for a pipeline built by this pool, recording the time only if it had to block.
    /// `frame` is the frame that originated the draw (captured on the emulation thread).
    template <class Handle>
    void WaitPipelineDone(Handle& handle, u64 frame = 0) {
        if (handle.IsDone()) {
            return;
        }
        if constexpr (!WORKER_DIAGNOSTICS_ENABLED) {
            handle.WaitDone();
        } else {
            // State is sampled before blocking: "queued" means no worker had picked the task up.
            const bool running = handle.DiagBuildRunning();
            const bool startup = handle.DiagBuildStartup();
            const u64 task = handle.DiagBuildTask();
            const auto begin = WorkerPoolStats::Clock::now();
            handle.WaitDone();
            const auto waited = WorkerPoolStats::Clock::now() - begin;
            ReportLongWait("pipeline_build (scheduler worker waiting for a pipeline)", waited);
            PerfDiag::RecordWait(
                startup ? PerfDiag::WaitCategory::PipelineCacheLoad
                        : (running ? PerfDiag::WaitCategory::PipelineBuilding
                                   : PerfDiag::WaitCategory::PipelineQueued),
                frame, task,
                static_cast<u64>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(waited).count()));
            if (stats.OnWait(waited) % WAIT_LOG_INTERVAL == 0) {
                LogSummary();
            }
        }
    }

    /// Waits (from a task of this pool) for a shader compiled by another pool.
    template <class Handle>
    void WaitShaderDone(Handle& handle) {
        if constexpr (!WORKER_DIAGNOSTICS_ENABLED) {
            handle.WaitDone();
        } else {
            if (handle.IsDone()) {
                return;
            }
            const auto begin = WorkerPoolStats::Clock::now();
            handle.WaitDone();
            const auto waited = WorkerPoolStats::Clock::now() - begin;
            stats.OnShaderWait(waited);
            PerfDiag::TaskAddShaderWait(static_cast<u64>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(waited).count()));
        }
    }

    std::size_t WorkerCount() const noexcept {
        return worker_count;
    }

    WorkerPoolStats::Snapshot GetStats() const noexcept {
        return stats.Get();
    }

    PerfDiag::PoolCounters GetPoolCounters() const {
        const auto s = stats.Get();
        return {std::string{label}, static_cast<u32>(worker_count), s.submitted, s.started,
                s.completed};
    }

    /// Logs a compact one-line summary. Must not be called with any queue lock held.
    void LogSummary() const {
        if constexpr (WORKER_DIAGNOSTICS_ENABLED) {
            const auto s = stats.Get();
            const u64 avg_us = s.completed ? s.total_exec_ns / s.completed / 1000 : 0;
            const u64 queue_avg_us = s.started ? s.total_queue_ns / s.started / 1000 : 0;
            LOG_INFO(Render_Vulkan,
                     "WORKER_DIAG {}: submitted={} completed={} pending={} max_pending={} "
                     "queue_avg={}us queue_max={}us exec_avg={}us exec_max={}us waits={} "
                     "wait_total={}us wait_max={}us "
                     "shader_waits={} shader_wait_total={}us",
                     label, s.submitted, s.completed, s.Pending(), s.max_pending, queue_avg_us,
                     s.max_queue_ns / 1000, avg_us, s.max_exec_ns / 1000, s.waits,
                     s.total_wait_ns / 1000, s.max_wait_ns / 1000, s.shader_waits,
                     s.total_shader_wait_ns / 1000);
        }
    }

private:
    PerfDiag::Pool pool;
    std::size_t worker_count;
};

} // namespace Vulkan
