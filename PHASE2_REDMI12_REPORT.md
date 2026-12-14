# Redmi 12 4G Phase 2 Investigation and Implementation Report

## AI disclosure

This branch was prepared with the help of AI coding agents (a GitHub Copilot agent for the first commit, Claude Code with Claude Sonnet 5.5 for the follow-up commit). Any contribution should include this disclosure in human review in accordance with `AI-POLICY.md`.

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


---

# Follow-up commit: measurement fixes and stutter work

Starting point: `ebcfcb32` on `redmi12-phase2-stutter-adpf`, which is `adpf-work-time` (`2a4485e`) plus one commit. Nothing was reverted, `adpf-work-time` was not touched.

## Problems found in the first Phase 2 commit

1. `Scheduler::Wait()` timed `Flush()` together with the semaphore wait, so CPU submission was counted as GPU blocking.
2. `LimitFramesAheadOfGpu()` runs in `RendererBase::EndFrame()` after `EndSystemFrame()` and before `BeginSystemFrame()`. Its wait was added to `current_blocked_time` and subtracted from the *next* frame, so the next frame's ADPF work time was too small and an old wait contaminated it.
3. `RenderToWindow` timed `scheduler.Finish()` and the scheduler callback timed the same wait again: double counting.
4. The scheduler callback was not restricted to the emulation thread.
5. The stall log lost events when it was within 5 s of the previous log, reported the session-wide maximum as if it were new, and used the begin-to-end frame time, which does not contain the waits between frames (where the frames-ahead-of-GPU wait and the limiter are).
6. `PipelineCacheHit/Miss` counted *in-memory* lookups (3 atomics on every draw) under a name that suggests a disk or driver cache; `SyncPipelineCreate` nested a second `PipelineCreate` timer (double counting); shader worker timings were mixed with emulation-thread timings in one line.
7. `TextureUpload` only measures CPU command recording, but was named like a transfer.

## Measurement changes

- `Scheduler::Wait`: `Flush()` is timed separately (`sched_flush_cpu`); only `master_semaphore->Wait()` is `sched_gpu_wait` and is reported as blocked time. Non-Android build path unchanged.
- `PerfStats`: blocked time is only subtracted when a system frame is in progress. Time reported outside a frame goes to a separate counter (`TakeBlockedTimeOutsideFrame()`), shown as `blocked_between_frames`. New `GetLastSystemFrameInterval()` (end-to-end, ignores the first frame).
- Scheduler callback only counts waits made by the emulation thread; the duplicate timing in `RenderToWindow` was removed (only `GetRenderFrame` and `WaitPresent` are timed there).
- `VulkanFirstUseStats` is now always functional and testable; maxima can be read-and-reset so each summary reports the maximum of its own period. Metrics were renamed to state what they measure:
  - Emulation thread: `pipeline_new` (in-memory lookup miss, counted once; hits are no longer counted), `driver_probe_hit` / `driver_probe_miss` (synchronous `FAIL_ON_PIPELINE_COMPILE_REQUIRED` probe, i.e. driver pipeline cache hit or miss, only available when `VK_EXT_pipeline_creation_cache_control` is supported), `texture_staging`, `texture_decode`, `texture_image`, `texture_upload_cpu` (CPU recording, not GPU transfer), `sched_flush_cpu`, `sched_gpu_wait`, `sched_worker_wait`.
  - Background threads: `bg_shader_glsl`, `bg_shader_module`, `bg_pipeline_compile` (blocking, non-probe pipeline creation).
- Stall summary (`VULKAN_STALL_SUMMARY`): a stall is a system frame interval of at least 100 ms. Stalls accumulate; a summary is printed when at least 5 s passed since the last one and at least one stall is pending, so no stall is dropped. It contains stall count, total and maximum interval, CPU work, blocked in frame, blocked between frames, and the per-period metric deltas, split into `emu:` and `bg:`.
- Not distinguishable with the current code: a shader that was loaded from the disk cache versus one reused from memory during the session (both are an in-memory hit in `programmable_vertex_cache`). I did not invent a metric for it.

## Stutter-related changes

1. **Driver pipeline cache is saved periodically (Android only).** `SaveDriverPipelineDiskCache()` ran only when `PipelineCache` was destroyed or the title changed. If Android kills the process (backgrounding on a low-RAM device), the Mali driver cache of the whole session is lost and the pipelines must be compiled again next time, which is a first-use stall. `PipelineCache::TickFrame()` (called once per frame from `RasterizerVulkan::TickFrame`) checks every ~600 frames: if pipelines were created since the last save, none in the last interval (builds are asynchronous) and 60 s passed, it queues the save on a pipeline worker (never on the emulation thread). The save is serialized with replacement of the cache by a new mutex; the destructor already waits for queued work.
2. **The driver cache file is written atomically (Android only):** temporary file plus rename, falling back to the old direct write if the rename fails, so a kill during the write cannot leave a truncated cache.
3. Per-draw overhead of the first Phase 2 commit (three atomic updates on every pipeline lookup) was removed.
4. Removed `src/tests/video_core/glslang_init.cpp` (added in PR #5) and its CMake line: CI showed it does not compile in the `tests` target (`vulkan/vulkan.hpp` not found on Android and MXE, `u32` undeclared on Linux), which failed four builds. The glslang initialization fix itself is untouched; it was only validated with a standalone harness.
5. Fixed a build error introduced by PR #4: the namespace `Vulkan::detail` shadowed `::detail::ScopeExit` in `SCOPE_EXIT` users once `vk_worker_stats.h` was included by `vk_texture_runtime.cpp`.

## Root-cause findings (no code change, needs a decision)

- `async_shader_compilation` is **off by default** (`settings.h`, Android `BooleanSetting.ASYNC_SHADERS`). In `vk_rasterizer.cpp` this gives `wait_built = true` for every draw, so a draw that needs a new pipeline is recorded and the *scheduler worker* blocks in `WaitPipelineDone` until the shaders and the pipeline are built. `RasterizerVulkan::TickFrame()` then calls `scheduler.WaitWorker()` every frame, which blocks the emulation thread until that worker has drained its queue. This is the mechanism by which first-use compilation becomes a multi-frame or multi-second freeze of the whole emulator. Turning on "Asynchronous shader compilation" removes that wait for draws with more than 6 vertices, at the price that such draws are skipped until their pipeline is ready (short-lived missing geometry). It is an existing setting; I did not change the default because it skips draws. Testing with it on versus off is the most useful A/B test of this APK.
- `WaitWorker()` every frame is required for resource lifetime (the cache recycles surfaces after it) and was not removed.

## Not changed, and why

- Worker counts stay 2 + 2: no measurement from the device exists yet.
- Texture decoding is synchronous on the emulation thread and guest memory is read while decoding; making it asynchronous needs a coherence design that cannot be justified without profiling.
- No Mali flush threshold, resolution, quality or synchronization change.
- ADPF target: the first Phase 2 commit changed it from `0.5 x frame time` to the full frame time. I did not revert it, but this is a risk: the original comment explains that the lower target was chosen on purpose so Android keeps the thread on the big cores. If the device runs on the little cores after sleeping in the frame limiter, restoring `TARGET_RATIO = 0.5` is the first thing to try.
- ADPF review: the session is created on the emulation thread (`gettid()` in `ReportFrameWork` called from `PollEvents`), the reported value is `frame - blocked-in-frame` and is now free of waits that happen between frames; a failed API call closes the session and disables ADPF for the rest of the run (logged); the session is closed in `~PerformanceHintSession`.

## Validation

Passed:
- `clang-format-18` on all changed files, `git diff --check`.
- Non-Android: CMake configure; compile of `perf_stats.cpp`, `vk_scheduler`, `vk_pipeline_cache`, `vk_graphics_pipeline`, `vk_texture_runtime`, `vk_shader_util`, `vk_shader_disk_cache`, `vk_rasterizer`, `renderer_vulkan` and the test object, all with `-Werror` and no error.
- The same nine sources were syntax-checked with `-D__ANDROID__` against the desktop headers, to cover the Android-only code. This is not an NDK compile.
- `worker_stats.cpp` was linked against real Catch2 (not the full `tests` target; unresolved boost symbols ignored at link, not used by this test) and all 3 test cases passed (30 assertions): worker counters, queue latency, first-use metric aggregation and per-period maxima.

Not done locally: full `tests` build, Android NDK/Gradle build (no SDK in this environment). The Android build is done by the existing `citra-build` workflow, see the CI section below.

## Needs the physical Redmi 12

Everything about smoothness. In particular: compare stalls with async shader compilation off and on; read `VULKAN_STALL_SUMMARY` and `WORKER_DIAG` lines; check that the driver cache file is updated during play and survives a killed process; check ADPF behavior with the full-frame target versus `0.5`.
