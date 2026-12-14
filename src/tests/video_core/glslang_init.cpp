// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <atomic>
#include <thread>
#include <vector>
#include <catch2/catch_test_macros.hpp>
#include "video_core/renderer_vulkan/vk_shader_util.h"

TEST_CASE("CompileGLSL concurrent first use", "[video_core]") {
    // Several threads race on the lazy glslang initialization. Every call must succeed and
    // produce the same SPIR-V. Run under ThreadSanitizer this also reports unsynchronized
    // initialization, without depending on timing.
    constexpr std::string_view source = "void main() { gl_Position = vec4(0.0); }";
    constexpr int NUM_THREADS = 8;

    std::vector<std::vector<u32>> results(NUM_THREADS);
    std::atomic<bool> go{false};
    std::vector<std::thread> threads;
    for (int i = 0; i < NUM_THREADS; ++i) {
        threads.emplace_back([&, i] {
            while (!go.load()) {
                std::this_thread::yield();
            }
            results[i] = Vulkan::CompileGLSL(source, vk::ShaderStageFlagBits::eVertex);
        });
    }
    go = true;
    for (auto& thread : threads) {
        thread.join();
    }

    REQUIRE(!results[0].empty());
    for (int i = 1; i < NUM_THREADS; ++i) {
        REQUIRE(results[i] == results[0]);
    }
}
