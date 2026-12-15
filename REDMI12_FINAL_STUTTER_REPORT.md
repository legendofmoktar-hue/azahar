# Redmi 12 final Vulkan stutter investigation

Branch: `redmi12-final-stutter-fix`, based on `820c3ccf0f16354cdab4197d927ed45a00778d61` (PR #4 merge: 2+2 workers, WORKER_DIAG).
Phase 2 commits `ebcfcb3`, `cc81aca`, `16038d6` are NOT included.

## Findings (from source reading; no device profiling was possible)

**Structural cause of the first-use freezes.** `async_shader_compilation` defaults to false, so every draw
that needs a new pipeline waits for it (`wait_built = true`). `GraphicsPipeline::TryBuild` queues the build on the
pipeline pool; the scheduler worker then blocks in `WaitPipelineDone` while holding `execution_mutex`.
`RasterizerVulkan::TickFrame()` calls `scheduler.WaitWorker()` every frame, which waits for the queue to drain and for
`execution_mutex`. The emulation thread therefore stalls until all new pipelines are compiled. On Mali-G52 with A55
cores, first-use compile time becomes whole-emulator freezes, and it fades once the driver cache is warm.

- A (pipeline/shader compile): cause above. Not removable without skipping draws (async mode) or pre-compiling.
- B (`WaitWorker`/`TickFrame`): left unchanged. It is the only backpressure for the unbounded `work_queue`;
  `LimitFramesAheadOfGpu` allows ~1 frame, so decoupling could hide at most ~1 frame, not multi-second compiles.
- C (texture first use): reviewed; no provable multi-second cause; no change.
- D (sync/presentation): reviewed; synchronization untouched.
- E (ADPF): target ratio is already 0.5 at this base (Phase 2 had changed it to 1.0); nothing to restore.
- F (periodic driver-cache save): NOT ported. The driver VkPipelineCache is saved only at destruction/title switch,
  so a process kill while backgrounded loses the session's cache. Replaced by one save when emulation is paused.

## Changes
1. Android: driver pipeline cache saved on pause (emulation thread, while paused), atomically (tmp file + rename),
   skipped when the cache size is unchanged. Data is fetched before any file is opened. Non-Android unchanged.
2. Android diagnostics: rate-limited (1 per 2 s) `LONG_WAIT` warnings for waits >= 500 ms at: scheduler worker waiting
   for a pipeline, emulation thread waiting for worker drain, emulation thread waiting for the previous frame's GPU tick.

Not changed: 3x resolution, worker counts (2+2), async shader default, ADPF, Vulkan synchronization.

## Validation
- clang-format-18 and `git diff --check`: clean.
- Desktop compile of vk_pipeline_cache, vk_rasterizer, renderer_vulkan: OK. Same files syntax-checked with `-D__ANDROID__`: OK.
- `native.cpp` can only be compiled by the Android CI build.
- Not tested on a device. The fix is not claimed to remove the freezes.

## Device test checklist
- Collect logcat lines containing `LONG_WAIT` and `WORKER_DIAG` during a freeze.
- A/B: enable async shader compilation (skips draws while compiling); try 4+4 workers vs 2+2.

AI disclosure: this change and report were produced with Claude (Claude Code), per AI-POLICY.md.
