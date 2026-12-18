// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the LICENSE.txt file included.

#pragma once

#include <atomic>
#include <cstddef>
#include <thread>

#include "common/common_types.h"

namespace Vulkan::WorkerConfig {

/// Valid range and default of the number of threads of each background pool.
inline constexpr u32 MIN_WORKERS = 1;
inline constexpr u32 MAX_WORKERS = 10;
inline constexpr u32 DEFAULT_WORKERS = 2;

namespace Storage {
inline std::atomic<u32> pipeline{DEFAULT_WORKERS};
inline std::atomic<u32> shader{DEFAULT_WORKERS};
} // namespace Storage

[[nodiscard]] constexpr bool IsValid(u32 count) noexcept {
    return count >= MIN_WORKERS && count <= MAX_WORKERS;
}

/// Sets the requested worker counts of the pipeline and the shader pool. Both values are
/// validated first; if either is out of range nothing changes and false is returned. Pools are
/// never resized while running: the values are read when a PipelineCache is constructed, so they
/// take effect at the next game start.
inline bool Set(u32 pipeline_workers, u32 shader_workers) noexcept {
    if (!IsValid(pipeline_workers) || !IsValid(shader_workers)) {
        return false;
    }
    Storage::pipeline.store(pipeline_workers, std::memory_order_relaxed);
    Storage::shader.store(shader_workers, std::memory_order_relaxed);
    return true;
}

[[nodiscard]] inline std::size_t Pipeline() noexcept {
    return Storage::pipeline.load(std::memory_order_relaxed);
}

[[nodiscard]] inline std::size_t Shader() noexcept {
    return Storage::shader.load(std::memory_order_relaxed);
}

} // namespace Vulkan::WorkerConfig
