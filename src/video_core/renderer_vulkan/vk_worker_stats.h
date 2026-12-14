// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <string_view>
#include <utility>

#include "common/common_types.h"
#include "common/logging/log.h"
#include "common/thread_worker.h"

namespace Vulkan {

/// Diagnostics are only collected on Android. Elsewhere the wrappers below forward directly.
#ifdef __ANDROID__
inline constexpr bool WORKER_DIAGNOSTICS_ENABLED = true;
#else
inline constexpr bool WORKER_DIAGNOSTICS_ENABLED = false;
#endif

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

/// Aggregated timings of first-use work. The first group runs on the emulation thread, the
/// second one on background worker threads (and therefore does not block the emulation thread by
/// itself). Names state what is measured:
///  - CPU time of a call is never reported as GPU time.
///  - Driver probe: vkCreateGraphicsPipelines with FAIL_ON_PIPELINE_COMPILE_REQUIRED, which only
///    succeeds when the driver pipeline cache already holds the pipeline.
enum class FirstUseMetric : std::size_t {
    // Emulation thread.
    PipelineNew,         ///< A pipeline object was created in the in-memory cache (count only).
    DriverProbeHit,      ///< Synchronous driver-cache probe returned a pipeline.
    DriverProbeMiss,     ///< Synchronous driver-cache probe reported "compile required".
    TextureStaging,      ///< Staging buffer Map (may include a stream-buffer wrap wait).
    TextureDecode,       ///< CPU decode of guest texture data into the staging buffer.
    TextureImageCreate,  ///< Host image allocation and view creation.
    TextureUploadRecord, ///< CPU time recording the upload command. Not GPU transfer time.
    SchedulerFlush,      ///< CPU time submitting the current command buffer.
    SchedulerGpuWait,    ///< Blocked on the GPU timeline semaphore only.
    SchedulerWorkerWait, ///< Blocked until the scheduler worker drained its queue.
    // Background threads.
    BgShaderGlsl,      ///< GLSL -> SPIR-V compilation (shader workers).
    BgShaderModule,    ///< vkCreateShaderModule (shader workers).
    BgPipelineCompile, ///< Blocking vkCreateGraphicsPipelines without fail-on-compile.
    Count,
};

/// Lock-free aggregate timings. The class itself is always functional (so it can be tested on
/// every platform); the instrumentation call sites are Android-only.
class VulkanFirstUseStats {
public:
    static constexpr std::size_t MetricCount = static_cast<std::size_t>(FirstUseMetric::Count);
    static constexpr std::size_t FirstBackgroundMetric =
        static_cast<std::size_t>(FirstUseMetric::BgShaderGlsl);

    struct MetricSnapshot {
        u64 count{};
        u64 total_ns{};
        u64 max_ns{};
    };

    struct Snapshot {
        std::array<MetricSnapshot, MetricCount> metrics{};
    };

    void Record(FirstUseMetric metric, std::chrono::steady_clock::duration duration = {}) noexcept {
        const auto index = static_cast<std::size_t>(metric);
        const auto count_ns =
            std::chrono::duration_cast<std::chrono::nanoseconds>(duration).count();
        const u64 ns = count_ns > 0 ? static_cast<u64>(count_ns) : 0;
        counters[index].count.fetch_add(1, std::memory_order_relaxed);
        counters[index].total_ns.fetch_add(ns, std::memory_order_relaxed);
        UpdateMax(counters[index].max_ns, ns);
    }

    /// Reads all counters. With `reset_max` the maxima are atomically read and cleared, so they
    /// describe only the period since the previous reset instead of the whole session.
    Snapshot Get(bool reset_max = false) noexcept {
        Snapshot snapshot{};
        for (std::size_t i = 0; i < MetricCount; ++i) {
            snapshot.metrics[i] = {
                .count = counters[i].count.load(std::memory_order_relaxed),
                .total_ns = counters[i].total_ns.load(std::memory_order_relaxed),
                .max_ns = reset_max ? counters[i].max_ns.exchange(0, std::memory_order_relaxed)
                                    : counters[i].max_ns.load(std::memory_order_relaxed),
            };
        }
        return snapshot;
    }

    static constexpr std::array<std::string_view, MetricCount> MetricNames{
        "pipeline_new",       "driver_probe_hit",  "driver_probe_miss",  "texture_staging",
        "texture_decode",     "texture_image",     "texture_upload_cpu", "sched_flush_cpu",
        "sched_gpu_wait",     "sched_worker_wait", "bg_shader_glsl",     "bg_shader_module",
        "bg_pipeline_compile"};

private:
    struct Counters {
        std::atomic<u64> count{};
        std::atomic<u64> total_ns{};
        std::atomic<u64> max_ns{};
    };

    static void UpdateMax(std::atomic<u64>& target, u64 value) noexcept {
        u64 current = target.load(std::memory_order_relaxed);
        while (current < value &&
               !target.compare_exchange_weak(current, value, std::memory_order_relaxed)) {
        }
    }

    std::array<Counters, MetricCount> counters{};
};

inline VulkanFirstUseStats& GetVulkanFirstUseStats() {
    static VulkanFirstUseStats stats;
    return stats;
}

/// Records the lifetime of the object under `metric`. Android only.
class FirstUseTimer {
public:
    explicit FirstUseTimer(FirstUseMetric metric) noexcept : metric{metric} {
        if constexpr (WORKER_DIAGNOSTICS_ENABLED) {
            start = std::chrono::steady_clock::now();
        }
    }

    ~FirstUseTimer() {
        if constexpr (WORKER_DIAGNOSTICS_ENABLED) {
            GetVulkanFirstUseStats().Record(metric, std::chrono::steady_clock::now() - start);
        }
    }

    FirstUseTimer(const FirstUseTimer&) = delete;
    FirstUseTimer& operator=(const FirstUseTimer&) = delete;

private:
    FirstUseMetric metric;
    std::chrono::steady_clock::time_point start{};
};

/// Declared as the first base of MeasuredThreadWorker so that it is destroyed after the worker
/// threads have been joined: running tasks touch these counters until then.
struct WorkerStatsHolder {
    explicit WorkerStatsHolder(std::string_view label_) : label{label_} {}

    WorkerPoolStats stats;
    std::string_view label;
};

/// Common::ThreadWorker that also records WorkerPoolStats. Only QueueWork() is wrapped; the
/// queueing, wake-up and shutdown behaviour is the unchanged base implementation.
class MeasuredThreadWorker : private WorkerStatsHolder, public Common::ThreadWorker {
public:
    /// A summary is logged every this many completed tasks / waits (never per task).
    static constexpr u64 LOG_INTERVAL = 128;
    static constexpr u64 WAIT_LOG_INTERVAL = 64;

    MeasuredThreadWorker(std::size_t num_workers, std::string_view name)
        : WorkerStatsHolder{name}, Common::ThreadWorker{num_workers, name} {}

    template <class F>
    void QueueWork(F&& work) {
        if constexpr (!WORKER_DIAGNOSTICS_ENABLED) {
            Common::ThreadWorker::QueueWork(std::forward<F>(work));
        } else {
            stats.OnSubmit();
            Common::ThreadWorker::QueueWork(
                [this, submit_time = WorkerPoolStats::Clock::now(),
                 task = std::decay_t<F>(std::forward<F>(work))]() mutable {
                    const auto begin = WorkerPoolStats::Clock::now();
                    stats.OnStart(begin - submit_time);
                    task();
                    const u64 done = stats.OnFinish(WorkerPoolStats::Clock::now() - begin);
                    if (done % LOG_INTERVAL == 0) {
                        LogSummary();
                    }
                });
        }
    }

    /// Waits for a pipeline built by this pool, recording the time only if it had to block.
    template <class Handle>
    void WaitPipelineDone(Handle& handle) {
        if (handle.IsDone()) {
            return;
        }
        if constexpr (!WORKER_DIAGNOSTICS_ENABLED) {
            handle.WaitDone();
        } else {
            const auto begin = WorkerPoolStats::Clock::now();
            handle.WaitDone();
            if (stats.OnWait(WorkerPoolStats::Clock::now() - begin) % WAIT_LOG_INTERVAL == 0) {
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
            stats.OnShaderWait(WorkerPoolStats::Clock::now() - begin);
        }
    }

    WorkerPoolStats::Snapshot GetStats() const noexcept {
        return stats.Get();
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
};

} // namespace Vulkan
