// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <chrono>
#include <catch2/catch_test_macros.hpp>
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

TEST_CASE("MeasuredThreadWorker counts every task", "[video_core]") {
    constexpr int TASKS = 200;
    std::atomic<int> ran{};
    {
        Vulkan::MeasuredThreadWorker worker{2, "Test workers"};
        for (int i = 0; i < TASKS; ++i) {
            worker.QueueWork([&ran] { ++ran; });
        }
        worker.WaitForRequests();
        REQUIRE(ran == TASKS);
        if constexpr (Vulkan::WORKER_DIAGNOSTICS_ENABLED) {
            const auto s = worker.GetStats();
            REQUIRE(s.submitted == TASKS);
            REQUIRE(s.completed == TASKS);
            REQUIRE(s.Pending() == 0);
            REQUIRE(s.max_queue_ns >= s.total_queue_ns / TASKS);
        }
    }
}
