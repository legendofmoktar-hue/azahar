# Redmi 12 4G Phase 2 Investigation and Implementation Report

## AI disclosure

This branch preparation was assisted by a GitHub Copilot AI coding agent. Any contribution should include this disclosure in human review in accordance with `AI-POLICY.md`.

## Scope

This work is based on branch `adpf-work-time` in `legendofmoktar-hue/azahar`. It does not create or publish a pull request and does not change the base branch.

The implementation does not claim that the Redmi 12 stalls are fixed. The user-device issue remains to be confirmed with the target device.

## Repository diagnosis

The code contains several plausible first-use stall sources:

- `vk_graphics_pipeline.cpp` checks shaders, optionally performs a synchronous `Build(true)` cache-control probe, and then queues a pipeline build. `TryBuild(wait_built=false)` skips a draw while shaders or a pipeline are pending. `TryBuild(wait_built=true)` can block on pipeline completion.
- Pipeline work waits on shader work from an independent worker pool in `vk_graphics_pipeline.cpp` through `WaitShaderDone()`.
- Shader compilation is performed on Android shader workers in `vk_shader_disk_cache.cpp` and `vk_shader_util.cpp`; disk-cached SPIR-V still passes through Vulkan shader-module creation.
- `vk_rasterizer_cache.h` decodes guest texture regions synchronously before recording a Vulkan upload.
- `vk_texture_runtime.cpp` allocates Vulkan images and staging-backed texture uploads on the emulation/render path. This includes image/view allocation and host staging decode/commit work.
- `vk_stream_buffer.cpp` can wait for an earlier GPU tick when an upload or stream buffer wraps.
- `vk_scheduler.cpp` blocks for presentation ticks and GPU ticks. `RendererVulkan::LimitFramesAheadOfGpu()` waits for the previous game frame, and presentation waits occur in `vk_present_window.cpp`.
- `vk_render_manager.cpp` has Mali/Arm submissions at major render-pass boundaries. The threshold and behavior are preserved.

The existing disk cache and pipeline cache can avoid work, but they do not prove that they are always warm or valid. Cache loading is synchronous at resource-switch time, and pipeline misses still build from shaders and the driver.

## Implemented measurements

The Android-only `VulkanFirstUseStats` now aggregates:

- GLSL/SPIR-V shader compilation time.
- Vulkan shader-module creation time.
- Pipeline creation time.
- Synchronous cache-control pipeline probe time.
- Pipeline cache lookup hits and misses.
- First-use pipeline build requests.
- Texture decode time.
- Texture image allocation time.
- Texture upload time.
- Scheduler GPU waits.
- Scheduler Vulkan worker waits.

Long system frame intervals of at least 100 ms produce at most one aggregated warning every five seconds. The warning includes wall frame time, CPU work estimate, GPU/display blocked estimate, changed metric counts, aggregate time, and maximum time. Worker pool summaries are also emitted for those stall intervals.

The scheduler has an Android-only wait callback that adds blocking GPU wait duration to `PerfStats::AddBlockedTime()`, so the ADPF CPU work estimate excludes Vulkan GPU waits.

## ADPF

`EmuWindow_Android::ReportFrameWork()` is called by `PollEvents()` at `RendererBase::EndFrame()` boundaries. The session is created on that emulation-thread boundary with `gettid()`.

The target duration is now the real system-frame cadence, calculated from the display refresh rate and frame-limit ratio. This is still a 60 Hz LCD-system-frame target at normal 100% frame limit, not a guest 30 FPS target.

The session reports `PerfStats::GetLastSystemFrameWorkTime()`, which is the system-frame wall time minus display/GPU blocked time. API update/report failures close the session and the next report does not retry by force.

## Worker scheduling

The existing Android pool configuration remains unchanged:

- 2 pipeline workers.
- 2 shader workers.

This was retained because source tracing shows independent pools and worker waits, but there is not enough target-device evidence to justify changing counts. Worker and queue timings are now aggregated and correlated with stalls.

## Mali-G52 review

No Mali render-pass threshold was changed. Existing Arm proprietary-driver flushing remains in `RenderManager::EndRendering()` after more than 20 draws in a render pass.

The 3x resolution setting and graphics-quality paths are unchanged. No resolution fallback or synthetic frame behavior was added.

## Files changed

- `src/video_core/renderer_vulkan/vk_worker_stats.h`
- `src/video_core/renderer_vulkan/vk_shader_util.cpp`
- `src/video_core/renderer_vulkan/vk_graphics_pipeline.cpp`
- `src/video_core/renderer_vulkan/vk_shader_disk_cache.cpp`
- `src/video_core/renderer_vulkan/vk_texture_runtime.cpp`
- `src/video_core/renderer_vulkan/vk_texture_runtime.h`
- `src/video_core/rasterizer_cache/rasterizer_cache.h`
- `src/video_core/renderer_vulkan/vk_scheduler.cpp`
- `src/video_core/renderer_vulkan/vk_scheduler.h`
- `src/video_core/renderer_vulkan/renderer_vulkan.cpp`
- `src/video_core/renderer_vulkan/renderer_vulkan.h`
- `src/video_core/renderer_vulkan/vk_pipeline_cache.h`
- `src/video_core/renderer_vulkan/vk_rasterizer.cpp`
- `src/video_core/renderer_vulkan/vk_rasterizer.h`
- `src/android/app/src/main/jni/emu_window/emu_window.cpp`
- `src/android/app/src/main/jni/performance_hint.cpp`
- `src/tests/video_core/worker_stats.cpp`

## Appropriate optimizations for this device

No speculative worker-count or resolution change was made. The implemented changes improve diagnosis while avoiding unsafe lifetimes and cache growth:

- Lock-free counters avoid mutexes and per-frame hot-path logging.
- Aggregate logs only appear for unusually long frame intervals or existing worker summary intervals.
- GPU waits are subtracted from the CPU work estimate instead of being reported as CPU execution.
- Existing pipeline miss behavior remains unchanged: it skips or waits according to the established `wait_built` contract, preserving correctness.
- Texture and shader paths retain their existing allocation and cache lifetimes.

## Validation

Completed:

- `clang-format-18` applied to changed C++ and test files.
- `git diff --check` passed.
- Repository submodules initialized.
- CMake configured successfully for a non-Android test build after submodules were restored.
- The focused `worker_stats.cpp` unit-test object compiled successfully for the non-Android test build.
- The full `tests` executable build was stopped after the focused object passed because compiling all 2,094 dependencies was too expensive for this session.
- The unit-test executable was therefore not linked or run.

Not available or not yet completed:

- Android SDK/NDK environment variables were not present, so an Android native build was not started.
- Android Gradle build was not run.
- No real Redmi 12 test run was performed.
- The root cause of user-observed multi-second stalls is not yet confirmed because the implementation only adds correlation data.

## Remaining risks and limitations

- A pipeline miss does not yet distinguish driver pipeline compilation from cache-loading overhead in the frame log.
- Texture decode and upload timings are recorded independently, but staging-buffer map/wrap waits are not separated from pixel decode.
- A stall may include host CPU, Mali command submission, GPU execution, display presentation, or a combination. `PerfStats` separates wall time and blocked GPU/display time but still cannot identify the GPU queue stage.
- The ADPF actual duration is an estimate and is not a guest-game frame duration.
- Android API status may not be visible until a real device run.
- Lock-free counters use monotonic totals and occasional snapshot differences; snapshots can observe updates between independently loaded counters.

## Deliberately not implemented

- No worker count changes.
- No shader or pipeline precompilation sweep.
- No cache growth or larger staging-buffer allocation.
- No resolution or graphics-quality reduction.
- No synthetic frame generation or frame skipping.
- No CPU affinity or frequency control.
- No unsafe Vulkan synchronization removal.
- No Mali flush-threshold experiment or change.
- No rendering work suppression intended to hide stalls.
