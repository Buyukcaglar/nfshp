# PS3 synchronized performance trace

This is an opt-in observation tool for the existing renderer and simulation. It does not change simulation frequency, rendering quality, resource lifetimes, job scheduling, or the established floating-point contract. It is disabled until explicitly started. No console run or hardware performance result is implied by its source, host tests, or compilation.

The recorder keeps a bounded recent history in main memory: 32-byte events, with 32,768 game, 24,576 render, 4,096 display and 4,096 audio slots (2 MiB in total, allocated on first start and reused). A full lane overwrites its oldest events and reports the loss. Each lane has one intended producer. A reentrant producer drops an event instead of waiting on the interrupted producer; those losses are reported separately. Recording performs no file writes. Stopping quiesces admitted writers and freezes the recording. The explicit dump operation is allowed only while frozen, on the game thread; its file I/O is outside the captured interval.

## Future capture procedure

These are instructions for a separately authorized console session, not an automatic test or deployment.

1. Record the source revision, local modifications, exact ELF/EBOOT hashes, compiler/configuration, console/video mode, seed, input/replay provenance, track/car/traffic/pursuit state, and existing diagnostics. The trace's configured Git revision and compile date/time are useful labels, not proof of binary identity or a complete dirty-tree manifest. Preserve the actual binary and source manifest with the trace.
2. Write one command to `USRDIR/perf_trace.trigger`: `start`, `stop`, or `dump`. The host checks and consumes it every 30 submissions. This is independent of `rsx_debug.txt`; polling delay is measured in submissions, not fixed seconds. `start` resets the retained history; `stop` freezes it; `dump` writes `nfshp2_perf_<start_ticks>.jsonl` and refuses to overwrite an existing file. No recording starts at boot, and no dump occurs automatically.
3. Start before the chosen measured segment. For a rare slow scene, stop promptly once it is observed; this is a recent-history recorder, not unbounded sustained logging. The lanes cover different time spans because event rates differ. Use their retained first/last timestamps and loss counts to identify the usable overlap. Do not infer a fixed number of seconds from slot capacity.
4. Dump only after recording has stopped. Download the file through the owner's approved workflow. The offline analyzer has no network or console-control capability. Keep normal racing, loading/transitions, paused/replay periods and diagnostic comparisons distinguishable in the workload record.
5. Analyze an already downloaded file locally:

   ```powershell
   python -B tools/ps3/analyze_perf_trace.py C:\path\nfshp2_perf_123.jsonl
   python -B tools/ps3/analyze_perf_trace.py C:\path\nfshp2_perf_123.jsonl --json --limit 30
   python -B tools/ps3/test_perf_trace.py
   ```

The analyzer reads its input and writes only to stdout/stderr. It does not create a report file, modify the recording, upload triggers, contact a console, or launch the game. `-B` avoids Python bytecode cache creation. Tests use synthetic in-memory traces; their results are not PS3 runtime validation.

The collector also has a standalone host test, `tools/ps3/perf_trace_test.cpp`.
From the repository root on a Linux host, compile it together with
`src/host/ps3/ps3_perf_trace.cpp`, using C++17, `-DHP2_PERF_TRACE_TEST`,
`-pthread`, and `-I.`. Pass an existing, empty temporary directory as its sole
argument. It checks bounded overwrite, disabled recording, frozen export,
refusal to overwrite captures, and concurrent production from all four lanes
across repeated stop/start cycles. Address/undefined-behavior sanitizers can be
enabled for this host test; its clock and event traffic are synthetic.

## Record format, version 1

The file is newline-delimited JSON: one header, event rows grouped by lane in chronological lane order, then one frozen end record. The parser validates version, field integer domains, producer lane, timestamp order/range, footer counts and capacities. It rejects incomplete dumps. It globally orders events for analysis without rounding the 64-bit timestamps through floating point.

```json
{"type":"header","format":"hp2.ps3.perf_trace","version":1,"ticks_per_second":79800000,"start_ticks":1000000,"end_ticks":9000000,"source_revision":"example-dirty","build_date":"...","build_time":"...","storage_bytes":2097152}
{"type":"event","lane":0,"ticks":1000001,"frame":42,"event":1,"a":0,"b":0,"c":0}
{"type":"end","frozen":true,"lanes":[{"lane":0,"count":1,"dropped":0,"capacity":32768,"contention_dropped":0},{"lane":1,"count":0,"dropped":0,"capacity":24576,"contention_dropped":0},{"lane":2,"count":0,"dropped":0,"capacity":4096,"contention_dropped":0},{"lane":3,"count":0,"dropped":0,"capacity":4096,"contention_dropped":0}]}
```

The example frequency is illustrative; always use the recording's `ticks_per_second`. `ticks` and `frame` are unsigned 64-bit integers; `event/a/b/c` are unsigned 32-bit integers. Float payloads are IEEE binary32 bit patterns, not numerically converted floats. Low/high word pairs reconstruct `a | (b << 32)`. A lane's `count` is the retained row count; `dropped` counts overwritten old rows. `contention_dropped` denotes interior losses and weakens completeness claims.

The canonical event enum is `indep/inc/NativePerfTrace.hpp`. Lanes are game=0, render=1, display=2, audio=3. Frame IDs are submission tickets shared by the game and renderer. Multiple logical steps, captures or unsuccessful/deferred Tick calls can share one ticket. They are not simulation-step indices, replay-frame IDs, displayed-frame IDs, or a guarantee of successful submission. GPU readback events retain the ticket of the sampled frame, even though their CPU timestamp belongs to a later render invocation. Display/audio use frame zero.

## Event and payload dictionary

| IDs | Events | Payload meaning (`a`, `b`, `c`) |
|---|---|---|
| 1/2 | TickBegin / TickEnd | Begin: world-loop counter, real timer, world timer. End: updates, captures, outcome (0 incomplete/unwind, 1 exit, 2 idle wait, 3 deferred debt, 4 deferred presentation, 5 prepared reuse, 6 submitted). |
| 3/4 | SimulationStepBegin / End | Raw world-loop counter, real timer, world timer. Timer units are 1/4000 s; clock advancement is deferred, so these counter deltas are not the authoritative duration of this update. |
| 5 | SimulationStepSchedule | Quanta (1/3600 s), real elapsed seconds as float bits, world elapsed seconds as float bits. Count only schedules within completed begin/end spans; paused world time can be zero. |
| 6 | SimulationLagDiscard | Discarded nanoseconds low/high, retained lag cap in microseconds. Records the existing debt discard, not an instrumentation-induced adjustment. |
| 7 | SceneContext | Scenario, raw signed session state (UINT32_MAX means -1), flags: in-game=1, world paused=2, restoring replay=4, recording=8, replay-paused-this-frame=16, source joylog=32, native timing=64, demo=128. Snapshot is at step completion. |
| 8/9 | SceneLifecycle / SimulationClockReset | Lifecycle: instrumentation epoch, flow state, in-game boolean. Reset: reason (0 initial, 1 resume, 2 lifecycle, 3 late resume), epoch, zero. Epochs identify observed existing transitions, not every distinct session allocation. |
| 10/11, 12/13 | CaptureBegin/End, SealBegin/End | Updates within Tick, capture ordinal within Tick, flags: emit geometry=1, catching up=2. Catch-up does not automatically mean geometry omitted when diagnostic `y` is active. |
| 14/15, 16/17 | ResourcesBegin/End, HostSubmitBegin/End | No payload. Resource work retains the originating Tick's ticket even after submission advances the global ticket. |
| 18/19, 20/21 | WaitPriorRenderBegin/End, WaitRetirementBegin/End | No payload. These are game-thread blocking intervals, not GPU execution. |
| 22/23 | GameCounters / GameCountersMore | Cumulative low-32-bit snapshots: particles advanced, particles drawn, models; then strips, logical steps, captures. Deltas are between successive snapshots, not synchronized exclusive stage measurements. |
| 24 | MemorySnapshot | Free user memory KiB (UINT32_MAX if query failed), mapped heap KiB, large allocations KiB. Existing diagnostic cadence; not per-frame peak or total RSX free memory. |
| 25/26, 27/28, 29/30 | AudioPump, VoiceDiagnostics, HostDiagnostics begin/end | Inclusive game-thread intervals, no payload. They expose existing diagnostic work; they do not disable it. |
| 31 | ScreenshotRequested | Marker of the existing screenshot request path. Treat affected frames as diagnostics. |
| 32/33 | FlowServiceBegin/End | Flow state, in-game boolean, existing call ordinal (1 or 2). Separates loading/transition service from the remainder of a logical update. |
| 34 | ScenePosition | Float32 bit patterns of x/y/z for the observed `world.carTable[0]`, emitted at geometry-capture time only when the slot exists. This is a location cue; slot zero is not guaranteed to be the player or camera. |
| 35 | SceneWorkload | Observed total cars (zero without a world), currently requested race seed, currently requested autopilot boolean. These settings are snapshots, not proof that a seed was applied or that trajectories match. |
| 100 | RenderBegin | Captured commands, width, height. |
| 101/102 | RenderConfig / RenderConfigHigh | Low/high 32-bit words of debug-mask bits 0–63 / 64–127. Config `c` is actual render-threaded state; ConfigHigh `c` is screenshot stage (0 normal, 1 requested render, 2 awaiting image write/restoration). Pairs may repeat as temporary screenshot flags change. |
| 103 | RenderBuilt | Batches, transient vertices, transient indices. |
| 104 | RenderRetired | This render's texture uploads, resident uploads, resident resets. The game may proceed after retirement; GPU completion and flip are separate. |
| 105/117 | RenderResourceBytes / RenderEvictionBytes | Texture uploaded bytes, texture eviction count, live texture bytes; then evicted texture bytes, uploaded resident bytes, zero. |
| 106/107 | RenderGpuWaitBegin/End | Phase (0 before retirement, 1 after), backend label, zero. CPU blocking inside `EnsureGpuIdle`; does not cover every direct label wait, FIFO wrap/rewind or flip-mode drain. |
| 108 | RenderCopyDone | Transient vertex bytes, transient index bytes, early-copy (`C`) boolean. Completion also follows fog/FXAA copying, but byte fields exclude those extras. |
| 109/110 | RenderEncodeEnd / RenderEnd | EncodeEnd, after `Flip`: emitted draw count, traced flush count, command-wrap count. End: exception/unwind boolean, zero, zero; after late release and local destruction. |
| 111 | RenderSupply | Maximum gap between traced flush points in PPU ticks (UINT32_MAX saturated), flush count, `get==put` observations before flush. Covers existing periodic-64-draw/final-flip flushes, not every FIFO event. Empty observations and supply gaps are proxies, not measured GPU idle durations. |
| 112 | RenderGpuPointers | GET, PUT, phase (0 begin, 1 end). Sparse snapshots, not a continuous GPU utilization trace. |
| 113 | RenderGpuSample | Sample total milliseconds as float bits, report count, flags: truncated=1, any zero/backward timestamp=2. Originating sampled ticket retained; read time is later. |
| 114 | RenderGpuCategory | Category, milliseconds as float bits, draw count or stamp count. Category=`pass*128+sub`; sub 0–16 is draw kind, plus32 for blending; fog=100, FXAA=101, clear=110, setup=111, pass end=112, rest=113. Draw counts apply to sub<64 and fog/FXAA; other counts are stamps. |
| 115 | RenderParticleCoverage | Sampled quads, estimated coverage kilopixels as float bits, off-centre quads. The estimate is quad triangle area scaled by the scissor-retained fraction of its bounding box; it is not exact fragments or overdraw. |
| 116 | RenderGeometry | Builder triangles, emitted resident triangles, zero. |
| 118/119 | FlipQueued / FlipQueueVblank | Queue-request ordinal, buffer, vblank low word; then full vblank count low/high, zero. A request is not proof of successful display. |
| 120/121 | RenderReleaseBegin/End | `a=0`: `frame.Complete`/retirement bookkeeping; `a=1`: deferred `RetiredStorage::Release`; other fields zero. Completion can retain storage for later release. |
| 200 | FlipShown | Actual flip-callback ordinal, zero, zero. Timestamp measures callback delivery; there is no reliable ticket-to-display mapping here. |
| 300 | AudioMix | Duration in PPU ticks (UINT32_MAX saturated), ring distance before mixing, output frames (256). Event timestamp is the beginning of the completed mix. |
| 301 | AudioUnderrun | Cumulative underrun low32, observed ring distance, current read index. Absence from a partial recording does not prove continuity. |

## Interpreting the analysis

- Stage intervals are **inclusive**. Nested intervals overlap even within one thread; independent lanes also overlap. Their sum is not frame time or CPU utilization. The analyzer pairs same-lane, same-ticket begins/ends and reports unmatched boundaries. Repeated intervals on a ticket are summed only in that ticket's candidate row and explicitly remain inclusive. Prefix overwrite still permits complete retained spans. Interior contention drops can erase an end and the next begin, creating a false long span; therefore paired-stage timings are suppressed for affected game/render lanes, and game-lane interior loss suppresses simulation speed reconstruction.
- `render_begin_to_built_ms` includes initial setup and building. `built_to_retired_ms` includes resource preparation, uploads and any relevant wait through retirement; it is not pure upload work. `retired_to_encode_end_ms` includes post-retirement waits and flip submission. `gpu_cpu_wait_ms` is CPU blocking. None is interchangeable with sampled GPU execution.
- GPU reports reuse the renderer's existing sampling and capacity limit. Invalid/truncated totals are excluded from GPU distributions but remain visible on the ticket. Valid totals still include command-supply gaps and describe sampled frames only; their p95/p99 cannot establish all-frame GPU tails.
- Display intervals use consecutive callback ordinals and exact callback timestamps. Missing ordinals invalidate the intervening interval. Callback rate uses `(N-1)/(last-first)`. Separately, vblank rate uses the first/last queue-vblank snapshots and their actual interval. When display-lane coverage is complete and callbacks exist, the analyzer also counts callbacks inside that same vblank-snapshot interval. With no callback evidence it reports unknown display cadence, not zero fps. Never divide counts from unrelated windows or equate render-start spacing with displayed cadence. Missing/repeated render tickets exclude their intervening render-start gap. Callback scheduling latency remains a limitation versus direct scanout measurement.
- Simulation speed uses scheduled quanta and elapsed fields from **completed** steps, over the reported complete-Tick wall interval, alongside steps, captures and discarded debt. Raw clock counters are deferred and unsuitable as per-step advancement deltas. Pause, replay, lifecycle changes and dropped game events qualify any ratio. Lower frame time achieved by discarding more simulation debt is not a faithful speed gain.
- p50/p95/p99 use nearest-rank order statistics from retained raw samples and show their sample count. They are descriptive, not confidence intervals; with small samples high percentiles may simply equal the maximum. Ring overwrite changes the observation window, and contention losses can bias it. No target-achievement claim is generated.
- The slow-ticket ranking takes the maximum of render-start spacing to the next ticket, inclusive render duration and accumulated Tick duration for that ticket. It is an investigation shortlist, not a root-cause classifier. Per-ticket uploads, resets, geometry, particle coverage, GPU categories and waits help distinguish CPU amplification, GPU-heavy scenes, resource churn and command-supply gaps. GPU readback's later timestamp must not shift its evidence to the newer frame. Counters measured between snapshots remain explicitly labelled that way.
- Scene cues record car-table slot zero's position, total cars, and requested seed/autopilot settings alongside geometry capture (normally the final capture; diagnostic `y` can also emit catch-up geometry). They help identify different scene paths but cannot prove equivalence. Identical positions and seeds do not establish identical traffic, RNG consumption, camera state or complete simulation trajectories.
- Existing memory snapshots do not establish sustained peak headroom, RSX free space, SPU local-storage headroom, allocation lifetimes or texture working-set stability. Audio mix samples and underrun markers are independent evidence. Logging, diagnostic scopes and screenshots still consume time.

## Baseline and correctness gates

Record the actual runtime configuration. `X` uses eight-frame blocks and excludes the first two frames of each block in the existing aggregate profiler; this raw trace does not silently remove those frames or claim they have identical trajectories. Fixed seeds alone do not prove identical scene paths.

`F`, lowercase `l`, lowercase `s` and mixer check `A` run reference work and are unsuitable as production timings. `I` compares the combined digest/general-vertex implementation, not pure SPU DMA. `J` selects PPU projection. Uppercase `S` selects PPU particle stepping and, if present at initialization, disables render threading. A future isolated `XS` experiment must initialize without `S`, confirm actual threaded state, then apply the runtime flags. Lowercase `s` also has a legacy sampled-image batch-skip meaning in the renderer; audit that path in correctness runs. Screenshot-specific configuration changes are recorded but invalidate ordinary baseline comparisons. Historical switch meanings must always be tied to their source revision.

Before optimization, collect matched normal racing and the unexplained heavy-scene segment, then expand to traffic/pursuit, particle bursts, mirrors/environment views, split-screen, replays, transitions and sustained play. Mark each untested scenario explicitly. Compare simulation/world time, displayed cadence, stalls, memory and audio separately. Validate recorder overhead using controlled enabled/disabled runs; those console experiments require separate execution and have not been performed by the synthetic analyzer tests.

Current gaps include exact displayed ticket identity, continuous GPU occupancy, complete allocation lifetimes, SPU job-lock/DMA phase timing and full physics/AI substage detail in the raw trace. Existing aggregate profiles can supply context, but must not be treated as synchronized per-frame samples. This instrumentation is intended to distinguish the next investigation, not to claim that 1280×720 at 30 or 60 fps is achieved.
