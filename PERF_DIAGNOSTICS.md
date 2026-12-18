# On-device performance diagnostics

Branch: `perf-diagnostics-system` (based on `redmi12-final-stutter-fix`). Instrumentation only: no
performance fix, no change to scheduling, synchronization, rendering or worker counts.

## How to record on the phone

1. Start the game. Open the in-game menu (drawer) and choose **Performance diagnostics**.
2. Tap **Start recording**. Play normally (the interesting part: the freezes).
3. Open the same menu entry and tap **Stop and export**. The report is created on a background
   thread (a few seconds), then copied to the **Downloads** folder as
   `Azahar_Performance_Report.txt`, `Azahar_Performance_Events.csv`, `Azahar_Performance_Summary.json`.
   If a file with the same name exists Android adds a number to the new name.
4. Worker configuration: the same dialog has **Worker threads** with two independent pickers,
   pipeline workers and shader workers, 1 to 10 each (default 2 + 2). The values are saved, validated
   in Kotlin and again natively (invalid values are rejected and leave the current ones unchanged),
   and are read when the next game/PipelineCache is created. Running pools are never resized.
   The report shows `requested` and `actual` (the real thread count, `NumWorkers()`) for each pool.
   Record one session per configuration with the same scene and compare the "WORKER POOLS" sections.

Diagnostics are OFF unless a recording is active: when not recording, worker tasks and waits take
the original code path (one relaxed atomic load, no clock reads, counters, events, logging or
allocation), frame ids are not advanced, and the event/frame buffers are not allocated (they are
allocated at Start and freed after Stop). Counters, including cache-load/startup counters, only
cover work that happens while recording; loading that finished before the recording started is
reported as unavailable. Tasks queued before the recording began have unknown originating frame
(category `sched_worker_wait_pipeline_queued_before_recording`).

## What is measured

Frame id: incremented once per presented frame (`RendererVulkan::SwapBuffers`). A frame record holds
start/end time and the emulation-thread self time of each category. Categories nest correctly
(self time = duration minus timed scopes inside it), so a frame's categories never double count.

| Measurement | How |
|---|---|
| Frame time stats (avg, median, p90/95/99, max, stddev, >33.3/50/100/500 ms, longest consecutive run) | frame records |
| Emu thread wait for scheduler worker (`WaitWorker`, in `TickFrame` and the non-threaded present path) | `ScopedMetric` |
| Emu thread wait for previous frame's GPU tick | `LimitFramesAheadOfGpu` |
| Stream buffer waits for GPU, `Scheduler::Finish` in downloads, present frame/fence wait | `ScopedMetric` |
| Pipeline created synchronously on the emu thread (driver-cache probe) | `ScopedMetric` in `TryBuild` |
| Worker tasks (both pools): task id, originating frame, completion frame, submit/start/end, queue wait, execution, shader-dependency wait, pipeline creation time, startup vs gameplay, success/failure, kind (VS/FS/GS/pipeline) | captured at queue time on the submitting thread |
| Scheduler worker waiting for a pipeline, split: task not started (queue backlog) / task running / startup cache-load task | `WaitPipelineDone` |
| Queue depth, running tasks, worker busy/idle time, utilization, tasks completed in a later frame | derived from task events |
| Pipeline cache state: disk-cache entries discovered, queued, not queued (shaders pending), done at loader end, startup tasks queued/done, drain time after load, load duration, lookup fast/hit/miss, duplicate requests, sync probe success, failures | counters (startup counters are always on) |
| JIT: `Run()` calls, self time of Run (guest code + compilation + HLE/SVC, see limits), `InvalidateCacheRange` / `ClearCache` count and time, guest instructions passing the A32 translator, translation bursts (heuristic) | `ArmDynarmic` hooks |
| Textures: decode time/count/bytes, staging acquisition, upload record/commit time, count, bytes, host image allocation time/count, downloads | hooks in rasterizer cache / texture runtime |
| Effective settings (value, global vs per-game source, code default), ADPF status and target, frame limit, resolution, worker counts, shader cache file sizes, GPU name/API/timestamp support | read from `Settings::values` and the renderer at start |
| Process CPU, per-thread CPU (names), RSS, swap, native heap, MemAvailable, PSI (if readable), core frequencies and online state (if readable), thermal zones (if readable), Android thermal status and battery temperature | 1 Hz sampler thread + app push |
| Stalls (>=100 ms): timeline, dominant contributor, evidence level | analysis |

Evidence levels: *confirmed* (the measured interval covers at least half of the frame and the wait
chain is fully explained), *strongly suspected* (25-50% or the share of all stall time >= 50%),
*possible* (10-25% or 20%+ of stall time), *insufficient evidence*.

## Not implemented / cannot be measured here

* **JIT block compile time, block count, block-cache hits/misses, compile failures**: Dynarmic is an
  external submodule without hooks for them and was not modified. Only translator-call counts and
  `Run()` self time are reported. `Run()` includes HLE/SVC handlers; do not read it as JIT time.
* **GPU execution time**: no timestamp queries are issued (needs command-buffer changes and
  host-query-reset support; deliberately not added). The report lists the device's timestamp support
  and measures only CPU waits for the GPU.
* **Worker queue-mutex contention**: `common/thread_worker.h` is not instrumented.
* **Texture format conversion** is part of decode; **resource-cache hit/miss** counts are not
  instrumented.
* CPU frequency, thermal zones and PSI are often blocked for apps by Android; they appear as
  unavailable.
* Max queue depth is derived from tasks that finished during the recording.

## Overhead

Disabled: every hook is one relaxed atomic load (worker tasks and a few counters are always on
Android, as before). Recording: two clock reads plus one atomic add per timed interval, a 64-byte write
per event of at least 1 ms or per worker task, one clock read per translated instruction. Events are
stored in a bounded lock-free buffer (131072 events, 65536 frames); overflow is counted and reported, never
blocks. Reports are generated and written on a separate thread after recording stops. The report
section 14 estimates the cost from call counts times unit costs measured on the device; it was not
measured against an uninstrumented run and has not been measured on a Redmi 12.

## Sample report format (SYNTHETIC data produced by the unit test, not a real measurement)

```
3. SESSION
----------
  recording duration: 10.0 s
  frames recorded: 100 (first frame id 1)
  events recorded: 3 (dropped: 0), frames dropped: 0

4. FRAME TIMES
--------------
  frames: 100
  average: 35.70 ms (28.0 FPS)
  median: 30.00 ms
  p90: 30.00 ms
  p95: 30.00 ms
  p99: 35.70 ms
  max: 600.00 ms
  std deviation: 56.71 ms
  frames > 33.3 ms: 1
  frames > 50 ms: 1
  frames > 100 ms: 1
  frames > 500 ms: 1
  longest run of consecutive frames > 33.3 ms: 1 frames (starting at frame 50, 600 ms total)
  time above the 33.3 ms budget: 567 ms

   A frame is the interval between two consecutive presented frames (SwapBuffers).

5. FINDINGS (evidence levels: confirmed / strongly suspected / possible / insufficient)
--------------------------------------------------------------------------------------
  [CONFIRMED BOTTLENECK] 1. Stalls dominated by: pipeline wait chain (pipeline compilation): emu thread waited 550 ms for the scheduler worker, which waited 540 ms for pipeline tasks (queued 0, building 540, cache-load 0)
      1 of 1 stall frames (>= 100 ms), 600 ms of 600 ms stall time (100%). Attribution uses time measured on the emulation thread above a typical frame.

6. LONG STALLS (frames >= 100 ms): 1 total, 1 shown
---------------------------------------------------------

  Frame 50 at 1.5s, 600.0 ms
  Dominant contributor: pipeline wait chain (pipeline compilation): emu thread waited 550 ms for the scheduler worker, which waited 540 ms for pipeline tasks (queued 0, building 540, cache-load 0)
  Evidence level: CONFIRMED BOTTLENECK (550.0 ms measured above a typical frame, 38.0 ms of the frame not measured)
    +1.470s frame 50 started, duration 600.0 ms
      emulation-thread self time: wait_worker=550.0 ms (x0, typical 0.0); jit_run=12.0 ms (x0, typical 12.0); unmeasured=38.0 ms
      +1.490s [Pipeline workers(12)] task #77 pipeline pipeline (gameplay): queued 10.0 ms, ran 560.0 ms (shader-wait 400.0, create 120.0), origin frame 50, finished in frame 50
      +1.510s [EmuThread(11)] sched_worker_wait_pipeline_building 540.0 ms (frame 50) task #77
```

## Tests

`src/tests/common/perf_diag.cpp`: disabled mode, frame-id propagation across frames, startup/gameplay
tagging, 8-thread producers (80000 events, no loss/corruption), full-buffer drop, start/stop under
concurrent producers, nesting self time, statistics, stall attribution, text/CSV/JSON validity.
Run locally with TSan and ASan/UBSan.

AI disclosure: written with Claude (Claude Code) per AI-POLICY.md.
