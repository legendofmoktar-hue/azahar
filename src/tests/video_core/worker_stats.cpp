// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <chrono>
#include <catch2/catch_test_macros.hpp>
#include "video_core/renderer_vulkan/vk_worker_config.h"
#include "video_core/renderer_vulkan/vk_worker_stats.h"

using Vulkan::WorkerPoolStats;
using namespace std::chrono_literals;

TEST_CASE("WorkerPoolStats counters", "[video_core]") {
    WorkerPoolStats stats;

    stats.OnSubmit();
    stats.OnSubmit();
    stats.OnSubmit();
    auto s = stats.Get();
    REQUIRE(s.submitted == 3);
    REQUIRE(s.Pending() == 3);
    REQUIRE(s.max_pending == 3);

    stats.OnStart(4ms);
    REQUIRE(stats.Get().Pending() == 2);
    REQUIRE(stats.OnFinish(2ms) == 1);
    stats.OnStart(10ms);
    REQUIRE(stats.OnFinish(6ms) == 2);

    s = stats.Get();
    REQUIRE(s.completed == 2);
    REQUIRE(s.Pending() == 1);
    REQUIRE(s.max_pending == 3);
    REQUIRE(s.total_exec_ns == 8'000'000);
    REQUIRE(s.max_exec_ns == 6'000'000);
    REQUIRE(s.total_queue_ns == 14'000'000);
    REQUIRE(s.max_queue_ns == 10'000'000);

    REQUIRE(stats.OnWait(1ms) == 1);
    REQUIRE(stats.OnWait(3ms) == 2);
    stats.OnShaderWait(5ms);
    s = stats.Get();
    REQUIRE(s.waits == 2);
    REQUIRE(s.total_wait_ns == 4'000'000);
    REQUIRE(s.max_wait_ns == 3'000'000);
    REQUIRE(s.shader_waits == 1);
    REQUIRE(s.max_shader_wait_ns == 5'000'000);
}

TEST_CASE("MeasuredThreadWorker counts every task while recording", "[video_core]") {
    constexpr int TASKS = 200;
    std::atomic<int> ran{};
    REQUIRE(PerfDiag::Start({}));
    {
        Vulkan::MeasuredThreadWorker worker{2, "Test workers"};
        u64 last_id = 0;
        for (int i = 0; i < TASKS; ++i) {
            const u64 id = worker.QueueWork([&ran] { ++ran; });
            REQUIRE(id > last_id);
            last_id = id;
        }
        worker.WaitForRequests();
        REQUIRE(ran == TASKS);
        const auto s = worker.GetStats();
        REQUIRE(s.submitted == TASKS);
        REQUIRE(s.completed == TASKS);
        REQUIRE(s.Pending() == 0);
        REQUIRE(s.max_queue_ns >= s.total_queue_ns / TASKS);
    }
    PerfDiag::Capture c;
    REQUIRE(PerfDiag::Stop(c));
    int task_events = 0;
    for (const auto& e : c.events) {
        task_events += e.type == static_cast<u16>(PerfDiag::EventType::Task);
    }
    REQUIRE(task_events == TASKS);
}

TEST_CASE("MeasuredThreadWorker takes the plain path when not recording", "[video_core]") {
    REQUIRE_FALSE(PerfDiag::Recording());
    std::atomic<int> ran{};
    Vulkan::MeasuredThreadWorker worker{2, "Test workers"};
    for (int i = 0; i < 50; ++i) {
        REQUIRE(worker.QueueWork([&ran] { ++ran; }) == 0);
    }
    worker.WaitForRequests();
    REQUIRE(ran == 50);
    const auto s = worker.GetStats();
    REQUIRE(s.submitted == 0);
    REQUIRE(s.completed == 0);
    // The base worker's own counters still report the work.
    const auto counters = worker.GetPoolCounters();
    REQUIRE(counters.scheduled == 50);
    REQUIRE(counters.done == 50);
}

TEST_CASE("Worker pools have independent requested and actual counts", "[video_core]") {
    Vulkan::MeasuredThreadWorker pipeline{3, "Pipeline workers", PerfDiag::Pool::Pipeline};
    Vulkan::MeasuredThreadWorker shader{7, "Shader workers", PerfDiag::Pool::Shader};
    const auto p = pipeline.GetPoolCounters();
    const auto sh = shader.GetPoolCounters();
    REQUIRE(p.requested == 3);
    REQUIRE(p.actual == 3);
    REQUIRE(sh.requested == 7);
    REQUIRE(sh.actual == 7);
    REQUIRE(pipeline.NumWorkers() == 3);
    REQUIRE(shader.NumWorkers() == 7);
}

TEST_CASE("WorkerConfig validates the 1..10 range", "[video_core]") {
    using namespace Vulkan::WorkerConfig;
    REQUIRE(Set(2, 2));
    REQUIRE(Set(1, 10));
    REQUIRE(Pipeline() == 1);
    REQUIRE(Shader() == 10);
    // Invalid input is rejected and leaves both values unchanged.
    REQUIRE_FALSE(Set(0, 5));
    REQUIRE_FALSE(Set(5, 11));
    REQUIRE_FALSE(Set(11, 11));
    REQUIRE(Pipeline() == 1);
    REQUIRE(Shader() == 10);
    REQUIRE(Set(DEFAULT_WORKERS, DEFAULT_WORKERS));
    REQUIRE(Pipeline() == 2);
    REQUIRE(Shader() == 2);
}
