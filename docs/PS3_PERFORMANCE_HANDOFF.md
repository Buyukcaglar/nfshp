# Prompt: continue the NFSHP2 PS3 performance investigation

> **Status 4 Dec 2026:** superseded in part. Hardware captures were authorized and taken (runs
> 110-131); results, including the 1080p switch, the slow-state classification (RSX fill),
> recorder cost, audio-pump stalls and the live P/N wait fix, are in `docs/PORTING_PLAN.md`
> under the PS3 section. Read that first; the text below is the original handoff.

You are continuing an existing investigation in C:\Projects\nfshp2. Read this entire prompt, then verify the checkout and referenced sources before acting. Continue from the completed audit and instrumentation described here. Do not restart the project or implement optimizations.

## 1. User intent, authorization and immediate task

The original commission was a thorough, strictly read-only performance analysis and prioritized optimization proposal for faithful, stable 1280×720 racing at 30 fps (33.33 ms), with 60 fps (16.67 ms) as a stretch target. It required separate assessment of simulation speed, presentation cadence, stalls, memory headroom and audio continuity. That audit was completed in chat, with independent capture/SPU, RSX and simulation/audio investigations. Its substantive findings are reproduced below.

The user subsequently said:

> Start with the synchronized baseline and slow-scene investigation. Add only the instrumentation needed to identify the bottlenecks; don't implement optimizations yet.

They then requested a prompt containing the whole analysis and continuation state, followed by a request to commit. This document accompanies that instrumentation commit. Identify the resulting commit from Git rather than assuming that the pre-instrumentation revision below is still HEAD.

Authorized work includes the local instrumentation, its focused tests and cross compilation, this handoff, and committing those changes. No optimization is authorized. The original prohibition on packaging, deployment, console control, game launch, console-setting changes, uploaded triggers and restarting anything has not been lifted. A question asking permission for controlled PS3 captures was left unanswered. A handoff or commit request does not authorize those hardware actions. Do useful local investigation first; obtain explicit authorization before the first prohibited hardware action. Do not push merely because the user requested a commit.

The immediate next substantive objective is a synchronized normal-race baseline and reproduction of the unexplained slow regime. The recorder and offline analyzer are already implemented. Actual PS3 captures, recorder-overhead measurement and causal bottleneck classification remain undone. Add further instrumentation only when a concrete unanswered question requires it.

Preserve simulation/replay timing, RNG consumption, particle and linked-list order, draw/alpha order, blend/depth behavior, texture alpha/CLUT/mips, lighting quantization, resource lifetimes and fallbacks. Preserve deliberate floating-point rounding and exceptional-input handling. Do not introduce fast-math or lower precision. Preserve -mminimal-toc and the PPU exclusion of -fmodulo-sched; the SPU intentionally uses -fmodulo-sched.

Do not treat reduced resolution, omitted effects, frozen mirrors/reflections, lower simulation frequency, dropped simulation debt or omitted rendering as faithful speedups. Existing missing effects remain feature gaps.

## 2. Baseline and evidence provenance

The audit started on branch ps3-port at:

    9e90dbbb14148b7fe2807ef120484a38df5edfe3

At that point the only pre-existing untracked file was tools/ps3/__pycache__/console.cpython-314.pyc. During the audit, an external edit changed three lines in docs/PORTING_PLAN.md: the owner's future target became native 1920×1080, with display-supported 720p/480p fallback. That edit explicitly acknowledges that the current build remains 1280×720. Preserve it; it is outside this instrumentation commit. The audit and all historical 720p figures must not be re-labelled as 1080p results. Do not silently implement a resolution change.

No original raw PS3 profiling captures were found locally for the documented historical runs. The original audit inspected source, history, configuration, scripts and artifacts without running builds or console-control scripts. Local tests and a separate instrumented cross build occurred only after the instrumentation authorization. All new raw captures produced so far are synthetic host-test data.

Keep five evidence classes distinct:

1. Implementation verified in source.
2. Historical measurements reported in documentation, without original raw samples.
3. Source-based hypotheses that need discrimination.
4. Synthetic host validation and cross-compilation results.
5. Actual PS3 runtime measurements, which are still absent for this instrumentation.

Do not invent current FPS, frame-time percentiles, confidence intervals, hardware correctness or target achievement from history, compilation or host tests. Old plan assumptions about GCC 4.5 are obsolete: the verified cross compiler is GCC 13.2.0. Design budgets are not measured free memory.

### Local artifacts

The original artifacts in build/ps3/game were preserved. Recorded SHA-256 identities:

| Artifact | Bytes | SHA-256 |
|---|---:|---|
| NFSHP2PS3.elf | 138050056 | EBCFCA9E00E4036BDFAD54CB174B9061C48B98FF898B64306CC8C7B108E0CCA4 |
| Stripped ELF | 5990512 | D384A055E85AB87ACEF28D9C9B52AD73135184CD3E29F72A9C72BD284F06C30F |
| EBOOT.BIN | 2689840 | D67813D0941464E44826FB5216272484713AE1D011AC85544290E262C462515A |
| Package | 2750688 | 1016069A34525DDE4CFF156852FD73B24125F276C0595669DA39B98FBB296BB5 |

There were also 55 EBOOT backups dated December 1–3. They are historical artifacts, not independent current performance evidence.

The instrumented ELF was exported to:

    C:\Projects\nfshp2\build\ps3\perf-trace\NFSHP2PS3.elf
    C:\Projects\nfshp2\build\ps3\perf-trace\build-manifest.json

Its size is 138120344 bytes and SHA-256 is:

    1298ed97fbc24fe258dc0d017ae3f433e996ce0850ce1bec7c536a9decec2ce5

The manifest records the dirty pre-commit source snapshot and per-file hashes. It is historical build-time evidence; do not rewrite it to imply a post-commit build. A final CMake provenance correction changed the dirty check from unstaged-only to comparison against HEAD, so staged changes are detected too. The guide and this handoff also received documentation updates after that manifest. Compare actual hashes before claiming that the exported ELF was built from a later checkout. The configured revision string is informational and can become stale if source changes without reconfiguration; an ELF hash and complete source/configuration provenance are still required.

### Validation already completed

- PS3 NFSHP2PS3 compiled and linked in a separate WSL build directory. Final pre-commit incremental build completed successfully and a subsequent Ninja dry run had no work.
- 25 synthetic offline-analyzer tests passed.
- The portable collector test passed with AddressSanitizer and UndefinedBehaviorSanitizer. It covers bounded overwrite, disabled recording, frozen-only export, existing-file preservation, four producing lanes and 25 stop/start cycles.
- A synthetic exported collector trace parsed successfully through the offline analyzer.
- Whitespace checks passed. The original game ELF hash remained unchanged.
- No packaging, deployment, trigger upload, console run or hardware capture occurred.

Build environment:

    WSL distribution: Ubuntu-24.04
    WSL user: root
    PS3DEV and PSL1GHT: /usr/local/ps3dev
    Compiler: powerpc64-ps3-elf-g++ 13.2.0
    Build directory: /root/build/nfshp2-ps3-perf-trace
    Configuration: RelWithDebInfo
    HP2_PS3_LTO: OFF
    HP2_PS3_FUNCTION_TRACE: OFF
    Vulkan: OFF

The previous /root/build/nfshp2-ps3 cache had the same relevant options. A direct build command, without packaging/deployment scripts, is:

    wsl -d Ubuntu-24.04 -u root --exec env PS3DEV=/usr/local/ps3dev PSL1GHT=/usr/local/ps3dev cmake --build /root/build/nfshp2-ps3-perf-trace --target NFSHP2PS3 -j 4

PSL1GHT must be set even at link time. The sanitized collector executable is /root/build/nfshp2-perf-tests/collector_test_sanitized; the latest synthetic output directory at handoff was /root/build/nfshp2-perf-tests/sanitized-capture-2. Revalidate paths instead of assuming artifacts survive on another machine.

## 3. Current implementation and continuation map

Changes belonging to the instrumentation/handoff work:

- CMakeLists.txt: collector compilation and informational revision stamp.
- indep/inc/NativePerfTrace.hpp: event definitions, small recording helpers and non-PPU no-op implementation.
- indep/src/main.cpp: Tick, step/schedule, capture/seal, resource/flow, lifecycle and workload observations.
- src/platform.cpp: records actual discarded lag before the unchanged cap operation.
- src/host/ps3/ps3_main.cpp: explicit recorder controls, host/audio/diagnostic events, memory snapshots and submission-ticket advancement.
- src/host/ps3/ps3_perf_trace.hpp and .cpp: bounded collector and frozen export.
- src/render/rsx/rsx_device.cpp: render stages, existing waits, resource counts, sampled GPU results, existing command-flush observations, flip callbacks and release scopes.
- tools/ps3/analyze_perf_trace.py: read-only local analyzer, stdout/stderr only.
- tools/ps3/test_perf_trace.py and perf_trace_test.cpp: synthetic analyzer and portable collector checks.
- docs/PS3_PERFORMANCE_TRACE.md: authoritative operation/format/metric guide.
- docs/PS3_PERFORMANCE_HANDOFF.md: this self-contained continuation prompt.

No optimization, resolution change, new GPU wait/report/flush, scheduling change, resource-lifetime change or simulation-frequency change was implemented.

### Recorder design and limitations

The recorder is disabled until explicitly started. It lazily allocates exactly 2 MiB of 32-byte records, reused across captures. Its four intended single-producer lanes are game=32768 slots, render=24576, display=4096 and audio=4096. Each record is ticks:uint64, frame:uint64, event/a/b/c:uint32.

Each lane overwrites its oldest rows when full and reports the count. Lane state is cache-line separated. A try-lock prevents a reentrant callback from blocking an interrupted producer; contention drops are separately counted. Start/stop coordinate all lane gates. Stop disables recording, quiesces admitted writers and freezes the cutoff. Recording has no per-event allocation or capture-file I/O. Existing logging and diagnostic work still occur. Dump is game-thread, frozen-only and refuses to overwrite a capture. The 2 MiB remains allocated after stopping.

The host checks USRDIR/perf_trace.trigger every 30 submissions. Its content is exactly start, stop or dump. Start resets retained history. Dump writes USRDIR/nfshp2_perf_<start_ticks>.jsonl. There is no boot autostart or automatic dump. These are future console instructions, not permission to upload a trigger.

The version-1 JSONL contains a header, lane-ordered raw events and a frozen footer with retained counts, capacities, overwrites and contention drops. Header provenance includes clock frequency, start/end ticks, configured revision and compile date/time. The actual recording frequency must be used.

Submission tickets start at one. A ticket can contain multiple simulation steps/captures and deferred Tick calls. The renderer captures the ticket before waiting for the previous render. Post-submit resource work retains the originating Tick's ticket after the global ticket advances. Tick outcome remains incomplete on an exception. Audio/display rows use frame zero. Flip-request and callback ordinals do not establish which source ticket was physically displayed.

Simulation reconstruction uses scheduled quanta (1/3600 s) and real/world elapsed fields within completed step spans. The raw game timers use 1/4000 s and deferred advancement; their per-step differences are not the authoritative duration. The lag event records the actual discarded nanoseconds. Context separates pause, replay, demo, lifecycle and native timing. Scene position is the raw world.carTable[0] position at geometry capture, not necessarily the player or camera. Seed/autopilot snapshots are requested settings, not proof of application or deterministic trajectories.

Render events expose build, retirement, post-retirement copy, encoding/flip and late release. Existing EnsureGpuIdle intervals are labelled before/after retirement; they remain CPU waits. Sparse GET/PUT observations, maximum gaps between existing flushes and observed get==put states are command-supply proxies, not measured GPU idle. Existing sampled GPU reports retain their originating ticket despite later readback, and mark truncation or zero/backward timestamps. No new timing reports or synchronization were added.

Audio records measure whole existing mix-call duration, ring distance and detected underruns, independently of render tickets. Voice-diagnostic and host-diagnostic intervals are explicit. Memory snapshots retain the existing sparse cadence; they do not establish peak headroom.

The analyzer validates format/version, numeric domains, lanes, timestamps and footer counts. It rejects incomplete dumps. It reports raw-sample nearest-rank quantiles with sample counts, never confidence intervals or an automatic 30/60-fps claim. It does not sum overlapping/nested stages into a frame time. Prefix overwrite permits complete retained spans; interior contention loss suppresses unsafe game/render pairings and game simulation reconstruction. Missing/repeated render IDs invalidate intervening gaps. No callback evidence means unknown display cadence, not zero FPS. GPU origin tickets are preserved. Slow-ticket ranking is a shortlist, not a root-cause diagnosis.

Current gaps: exact displayed ticket identity, continuous GPU occupancy, complete allocation lifetimes, SPU lock/DMA phase timing and full physics/AI substage detail. Expand only where the first synchronized evidence points.

For the complete event/payload dictionary, use docs/PS3_PERFORMANCE_TRACE.md and the enum in indep/inc/NativePerfTrace.hpp. Local commands:

    python -B tools/ps3/test_perf_trace.py
    python -B tools/ps3/analyze_perf_trace.py C:\path\downloaded_trace.jsonl
    python -B tools/ps3/analyze_perf_trace.py C:\path\downloaded_trace.jsonl --json --limit 30

The analyzer has no networking, console-control or output-file-writing capability. -B avoids creating bytecode caches. Compile the standalone collector test as C++17 with HP2_PERF_TRACE_TEST, -pthread, repository include root and src/host/ps3/ps3_perf_trace.cpp; pass an existing empty temporary directory.

## 4. Overall performance assessment

This is already a substantially optimized native pipeline. Several documented race averages are below 33.33 ms, while heavier windows exceed it and occasional severe slow states remain unexplained. Neither faithful stable 720p30 nor 720p60 is established by the available evidence. Sixty FPS is especially unsupported. A lower render-start interval can coexist with discarded simulation debt, poor display cadence, memory pressure or audio interruption.

The next useful result is causal discrimination of the slow regime on a common timeline. Further generic RSX/SPU tuning would risk spending effort on work that is already overlapped, already optimized, or not on the presentation-critical path.

The citations in sections 5–10 refer to the audit baseline 9e90dbbb14148b7fe2807ef120484a38df5edfe3 unless explicitly labelled current. Instrumentation moved some line numbers. Use Git to inspect that revision, or locate the named function in current source. Section 12 provides a current post-instrumentation index. PORTING_PLAN historical line references stayed stable because its external change only replaced three lines.

## 5. Complete frame dependency and ownership analysis

    Game wall clock and lag cap
      -> logical simulation step, normally 60 Hz; replay follows recorded timing
      -> state-preserving superseded capture, or final geometry capture
      -> repeat catch-up as required
      -> seal indexed ordering
      -> Submit waits for previous Render to finish
             |
             v
    Render: two PPU builder halves + SPU digests
      -> resolve borrowed textures, resident data and palettes
      -> frame.Complete / SignalRetired
             |                           |
             | game resumes next         v
             | simulation/capture     wait for previous GPU where required
             |                       -> copy ordinary transient geometry
             |                       -> encode commands, flush every 64 draws
             |                             | GPU executes supplied commands
             |                       -> fence / wait prior flip / queue flip
             |                       -> release retired storage / return
             +--------------------------> next Submit can begin

The game and render threads are competing hardware contexts on one PPU, not independent CPU cores. Both run at priority 1001; audio runs at 100, watchdog at 500, with scene/draw workers also competing. Up to six SPU workers share a serialized job mechanism. Startup retries from six down to one and can leave offload unavailable, using PPU fallback; verify the logged worker count. Parallelism can reduce latency but also increase memory traffic and delay audio or another owner.

### Simulation and catch-up

ApplicationRuntime::Tick and NativeSimulationClock retain at most 66667 μs of lag. The cap sets the next deadline to now minus the cap and resets the remainder. Before this instrumentation, the discarded amount was not recorded. The inclusive deadline condition means this is not a strict four-update cap; five may be eligible. Tick additionally limits itself to eight updates and can defer presentation if still behind. Loading and lifecycle changes can reset debt separately. See indep/src/main.cpp:1101–1453 and src/platform.cpp:290 at the baseline; current locations are in section 12.

Superseded captures omit geometry but must retain state changes: visibility/near-LOD history, zones, animation, scenery state and DamageAbove ordering. The cost is reduced, not zero. Do not remove them indiscriminately or equate steps/captures per second with correct simulation/wall-time progression.

### Capture and ordering

Model capture retains owner-thread mutations for live rigid/vertex animation and texture replacement before parallel work. Immutable lighting context is shared within a model call. Commands are approximately 408 bytes and still carry repeated matrices and ownership-bearing references. VMX bounds, prefetch and selective parallel capture already exist.

Sealing orders 32-bit indices rather than moving large commands. Alpha ordering has priority anchors, flush boundaries and nontrivial equal-depth/sign tie behavior; generic material sorting is not equivalent. Relevant source: src/ecstasy/ecstasye.cpp:1275, 2142, 2352, 2873, 3271, 3331, 3861.

### Build, retirement, copy and release

Two builder halves produce their own vertex/index storage. Their metadata still needs appending/rebasing. Borrowed texture data, resident uploads and palettes must be resolved before retirement permits the game to reuse captured state. Normal geometry upload happens after retirement. An old comment suggesting retirement waits for all geometry upload is stale.

One transient geometry/resident/texture/command owner limits further overlap. Appending into unused resident storage need not synchronize; replacement/reset of referenced storage does. A proposal to remove waits needs explicit resource versions and lifetimes, not a generic extra buffer.

Deferred RetiredStorage release occurs after flip submission and late in Render, not after proof of physical display. It can expose another frame's storage to the main-memory high-water mark. See src/render/rsx/rsx_device.cpp:1764, 2008, 2104–2201, 2163, 3082 and src/render/common/draw_list.cpp:1701, 1794 at the baseline.

### RSX and presentation

Passes execute environment faces 8–13, environment 14, mirror 7, then main screen 0. Target dependencies, depth/fog and FXAA sampling constrain reordering. FXAA runs before HUD. Three color buffers are the default; GCM_FLIP_VSYNC is used, waiting for the previous flip immediately before queuing the next, with no corresponding post-queue wait. D selects the old two-buffer discipline.

Render-start spacing is not displayed cadence and the design alone does not guarantee a stable every-second-vblank 30-fps cadence. GPU execution overlaps command encoding, so long GPU timestamp spans can include starvation. Relevant source: rsx_device.cpp:714, 1362, 2429, 2493.

## 6. Metric dictionary and experimental traps

| Existing metric | Actual meaning and limits |
|---|---|
| profile.ms / profile.ms_b | Scopes subtract nested elapsed time within the same thread, then accumulate globally across threads. They include scheduling/stalls and are neither total wall time nor on-core utilization. Denominators are the window or included variant frames. Values below the printing threshold can remain in totals. |
| profile.ms_s | Superseded capture/seal bucket divided by all window frames, not by the number of superseded captures. |
| X A/B behavior | Eight-frame blocks; first two frames of each block are excluded from printed A/B buckets. The transition bucket remains separate. frame_ms is game handoff spacing, not display cadence. |
| profile.counts | Window means plus maxima between consecutive host SampleCounts calls. Maxima can be concurrent/mixed-variant and need not occur together. Some fields encode ticks or diagnostic outcomes. No p95/p99 can be reconstructed. |
| present | Game-side Submit time, including previous-render and current-retirement waits. It is not simply vsync. |
| render.timing_window | Uses actual window_ms and CPU update/capture/seal averages with step/capture totals. The PS3 ReadRenderStatistics implementation fills submission/presentation flags only; Vulkan-shaped GPU/gather/fence fields are not RSX measurements. |
| rsx.stats frames | Cumulative frame count, not period sample count. |
| avg_frame_ms | Render-start spacing; the first window has an edge/count issue because no initial preceding spacing exists. Not displayed-frame latency. |
| build_ms | Render start through built draw list, including setup/scans. |
| upload_ms | Built through retirement: texture/resident/palette preparation, release/bookkeeping and any applicable pre-retirement wait. It excludes ordinary post-retirement geometry copying. |
| submit_ms | Retirement through Flip return, including GPU wait, copying, encoding and flip behavior. It is not pure command emission. Late logging/destruction/release occur outside that sum. |
| gpu_wait_ms | CPU blocking in EnsureGpuIdle. Not pure GPU execution and not all waits: direct target resize, flip-mode drains and FIFO wrap/rewind waits have other paths. |
| rsx.stats averages | Timing, resident draws/triangles, compatible/mergeable resident draws, fragment_draws and particle_draws have per-frame average semantics. |
| rsx.stats period totals | Uploads, evictions, resident uploads/resets, skipped_samples, skipped_blends, missing_textures, overflow, bounds checks/mismatches, zcull/FXAA and command-wrap counts have period-total semantics. |
| rsx.stats last-frame values | Builder commands/batches/triangles, skipped_passes, skipped_targets, lit/reflection vertices, transforms and lights describe the last built frame. Texture counts/bytes, resident bytes and command position are snapshots. general_modes is sampled one frame in sixteen and prints a top-four summary. |
| shown / vblanks | Period deltas. Divide by the actual matching interval, or compare within the same vblank interval. Do not substitute render-start timing or unrelated windows. No individual display-time distribution follows from totals. |
| rsx.loop | Loop milliseconds/frame, draws/frame and emission nanoseconds/draw. Diagnostic h excludes gaps over 20 μs from phase averages, which changes interpretation. |
| watchdog | Approximately 1-ms renderer sampling conditional on gameStage==50. It is not an unbiased CPU-utilization sample. |
| GPU reports | Normally one sample per 150 frames, or 15 with g; at most 2000 report slots with an end slot reserved. Grouped category runs reduce the earlier per-draw report overhead. Truncation and residual tail matter. |
| GPU total/categories | First stamp precedes clear after initial state; end is before fence/flip. CPU preparation and display are excluded. Readback occurs on a later render. Timestamp spans can include command-supply starvation. Top-16 printed categories omit detail. |
| Particle coverage | Quad triangle-area estimate scaled by the fraction of its bounding box retained by the scissor. It is a coverage proxy, not exact fragments, visible area or measured blending overdraw. |
| audio_pump | Game-thread command/decode/refill work, not the output-thread mix. |
| mix_ms_per_s | Elapsed whole MixSoftwareDevice call, including lifetime/device-lock waits, divided by elapsed wall seconds. Documentation implying output seconds is imprecise. |
| Audio counters | output_s and underruns are cumulative; peak/max voices reset; fast/general check statistics reset on approximately ten-second intervals not synchronized with other profilers. |

Sources: indep/inc/NativeProfile.hpp:193, 272, 312, 342; baseline ps3_main.cpp:427, 655, 698, 817, 846; rsx_device.cpp timing/statistics/report paths; bsound/src/bSoftwareAudio.cpp:947–991. Current source index below gives shifted host locations.

The audio ring has 16 blocks of 256 stereo frames at 48 kHz. Eight-block lookahead is nominally about 42.7 ms. Detected ring underruns do not cover every audible glitch or streamed-resource starvation.

### Switch lifecycle and correctness modes

- F executes SPU and PPU projection comparison and uses the reference result.
- Lowercase l saves optimized output for comparison, rebuilds with the reference implementation and retains that reference build. It also enables detailed timers and is a correctness mode.
- Lowercase s compares particle steps with no PPU assistance and retains PPU state. It also has a legacy RSX meaning that skips a subsequent batch after an unsupported main-target sample. Audit both uses.
- Uppercase S selects PPU stepping, but if present during initialization also disables render threading. An isolated future XS comparison must start without S, confirm actual threaded state, then apply runtime flags.
- I bundles digest disabling with the older general-vertex path. It is not a pure SPU-DMA experiment.
- X applies to the registered Z/Y/U/Q/K/B/J/F/I/l/S/s tests. Global audio m/o/A and catch-up y are not block-gated.
- Historical meanings changed: m was once cached audio output and now adds a kernel audio lock; I was low-SMT priority and now controls digest/reference building; B was builder zeroing and now early release; J covered earlier pool/particle experiments and now PPU projection; F was reused across checks. Always bind flags to a revision and initialization history.
- Fixed seeds select inputs such as track/car/event but do not prove identical trajectories. Prior comparisons diverged around world loop 600.

There is a source-based hot-reload hazard around live P/N changes: gpuIdle can remain true after EnsureGpuIdle even though the previous Render subsequently queued GPU work; hot reload can DropTextures/SetTiles before the flag is cleared at the next render setup. A required wait may consequently be skipped before freeing/rebinding storage. This is a conditional static finding, not a demonstrated cause of slow runs, and it was not fixed under instrumentation-only scope. Use fixed startup configurations for future measurements; resolve the lifecycle issue separately if live toggling is needed. Evidence: baseline rsx_device.cpp reload path and gpuIdle reset around line 2033.

### Observer overhead

Ps3Log serializes a mutex, formats and immediately fflush-es. Watchdog collection creates map/sort/write work. Existing heap/profile/caller diagnostics have their own cadences; trigger checks occur every 30 submissions; voice diagnostics roughly every ten seconds. Screenshots synchronize, copy and write files. Function tracing is OFF in the verified build.

DescribeSoftwareVoices holds the lifetime and device locks while inspecting up to 4096 PCM samples for each active voice and formatting/allocating output. It is a credible periodic audio/render disturbance hypothesis, not a measured bottleneck. Evidence: ps3_main.cpp:122 and bsound/src/bSoftwareAudio.cpp:965–991 at baseline. Measure the observer effect with enabled/disabled recorder runs and label all reference checks/screenshots separately.

## 7. Implemented optimization inventory

### Capture and PPU construction

VMX bounds preserve the established operation/rounding order, including the deliberate vec_madd negative-zero detail. Visibility prefetch is four strips ahead and capture prefetch two. Capture dcbz touches only unused complete cache lines, bounded by capacity and at most 4 KiB ahead. Lighting context/model texture binding is shared/cached. Large model calls above 512 strips can use 64-strip chunks and an ordered owner merge. Indexed sealing avoids moving 408-byte commands.

The two draw builders split by command count plus previous cost feedback, bounded to 20–80%; the split scan itself was historically around 1–2 ms. Resident lighting has 64 slots and transforms 32. General vertex construction already uses register math with the same operations and no FMA. Each half retains separate vertex/index buffers; metadata, palettes and batch references are still merged/rebased. Adjacent compatible nonresident draws are already merged; resident consolidation is not generally implemented. Evidence: ecstasye.cpp locations in section 5; draw_list.cpp:1167, 1701, 1794.

### SPU digests

The digest record is 144 bytes, transferred in chunks of 32 with matrix state. State 1 covers resident data and state 2 packed general geometry. Existing limits include 4096-byte payloads per command, 40960-byte per-chunk command storage and 768 KiB extra payload per frame, with fallbacks. Unsupported cases include large strips over 48 vertices, zero revision and particular lighting/wireframe/topology cases. Chunks from both builder halves interleave through the shared facility, and publication follows DMA completion.

Historical 85% digest coverage predates packed-general support and is not a current coverage result. The sequential vector-header/strip-list DMA ordering bug was already fixed. Relevant source: src/host/ps3/ps3_spu_particles.cpp, src/host/ps3/spu/particle_job.h, src/host/ps3/spu/spu_shared.h, src/render/common/draw_digest.h and draw_list.cpp; historical runs 88–104 below.

### Particle projection and stepping

Up to six SPU threads use a common job lock; verify the actual startup count and availability (ps3_spu_particles.cpp:501–509, Ps3SpuParticlesStart). Projection takes it blocking; digest ownership spans Begin/End; stepping tries it and can fall back. Step gathering can happen before discovering lock contention, so a failed offload may still pay staging cost. Existing counts conflate some fallback reasons. Projection threshold is 64 particles and stepping threshold 256; below-threshold PPU work is not a failed SPU job.

Projection gathers linked-list order into flat 20-byte records, chunks 32 particles, preserves ordered depth summation/group attachment, and already double-buffers output DMA. Callback spans are temporary; AttachParticleGroup still copies into frame-owned vectors. Borrowing global SPU output buffers would violate lifetime without retained/versioned arenas.

Stepping uses chunks of 64 32-byte records and 48-byte group constants. PPU helpers claim work and directly step particles, marking them to skip SPU copy-back. The reported spu_stepped includes PPU-assisted work. Walk/run/back are host intervals; run includes waiting, assistance and fallback, not just SPU arithmetic.

The step DMA sequence remains get records/wait, get groups/wait, compute, put/wait. Two-slot pipelining is a plausible hypothesis needing roughly another 5 KiB of SPU local storage plus tags and an actual link-map/stack budget. Two-lane double arithmetic is another hypothesis. Preserve double-operation-to-single rounding, exact constants, denormal/nonfinite fallback and correctly rounded square-root neighbor selection. Do not substitute routine fast-math.

### RSX and resources

Already present: 32 MiB resident geometry split 26+6 MiB; cached staging and memcpy to RSX instead of poor misaligned 8-byte uncached stores; shared-state inline commands; byte-to-float lookup; cached blend/depth/viewport/scissor/texture/program/constants; specialized modulated/particle fragment programs; tiled color/depth and zcull; authored mips/GS filters; a 512-entry per-frame texture lookup with immutable-aware reuse and mutable hashing; pass indices/prefetch; periodic 64-draw flushes; three color buffers; deferred copying/release. Do not propose these as unimplemented gains.

### Simulation and audio

Precise scalar game-math operations are already inlined. Mixer paths already use cached lookups/cursors, register work and a lightweight mutex, with fast 16-frame spans and 32.32 source positions. The later fast path is not covered by an earlier bit-identical mixer result. Retiring movie resources use a pending flag to avoid scanning the whole pool every frame. Sources: bware/inc/bMath.hpp, bsound/include/NativeMixKernel.hpp, bsound/src/bSoftwareAudio.cpp and indep/src/sound.cpp:1311–1335, 1688.

## 8. Historical measurements and rejected attempts

All numbers in this section are reported history in docs/PORTING_PLAN.md, not newly measured results or transferable confidence intervals. Workloads, binaries and switch meanings changed.

| Runs / plan lines | Reported result and interpretation |
|---|---|
| 67, 618–628 | Quiet scenes about 50–55 fps, busy scenes about 9 fps; CPU 92–110 ms with update 34–41 and capture 53–70, RSX 14–30. Earlier code, not a current benchmark. |
| 68–69, 629–653 | Up to five catch-up updates and full captures later discarded. Geometry suppression was introduced while preserving state/DamageAbove behavior. A random-track run was not a matched comparison. |
| 70, 654–678 | FXAA about 2.7–2.8 ms at 720p; sampled GPU average 16/max 27.6 ms versus CPU 31.5, often overlapped. Catch-up experiment reported 31.7 versus 12.5 fps and 60.2 versus 49.2 steps/s. The 1881-line state check supported the implementation, not deterministic future trajectories. |
| 71, 679–695 | Cached audio-output copying brought no useful gain and was reverted. Seeded trajectories diverged near world loop 600. |
| 72–74, 696–779 | Inline command/state and mixer work were already implemented. Historical savings are spent gains. |
| 75–79, 780–848 | Cache-zeroing results mixed; earlier per-frame A/B falsely suggested a release-cost sign, corrected by block A/B. Heavy windows 42–56 ms. Mirrors-disabled Q changes quality. Smoke GPU roughly 13–17 ms normally and 27–48 heavy; particles about 16 ms with 33 million estimated coverage pixels. Superseded capture around 2–7.5 ms. |
| Feedback model, same period | T=F/(1-C/16.7), with C around 6 ms, illustrated catch-up amplification. It is not a universal law: quantization, caps and overlap violate the simple model. |
| 80, 849–863 | Retiring-audio pool scan about 1.88→0.14 ms/frame; documented frame benefit 2.21±0.51 ms. Low-SMT priority about -0.01±0.24 ms, removed. Environment-disabled K saved about 2.52 ms as a quality tradeoff. |
| 81, 864–882 | Precise inline scalar mover work about 71/78→55 μs; particle constants improved. Earlier J/F experiments were later removed/reused. Reported AA -0.04±0.08 across 13 windows is historical, not a new statistical result. |
| 82, 883–897 | LTO about 1–2%, within noise, left off. Builder around 4.9–5.5 ms and release 1.2–1.3 ms exposed remaining work. |
| 83, 898–913 | Deferred release: present 5.43 versus 6.07 ms, frame 25.79 versus 26.13. Extra retention reduced reported minimum free memory to 19.1 MiB versus 23.3/28.8 in other runs; variation around 5 MiB and large allocations peaking 123.2 MiB. Historical absence of failure is not a lifetime proof. |
| 84–85, 914–934 | Exact floor/truncation/byte conversion and PPU projection changes already applied. Facing rewrite was exact but unhelpful on few-cone workloads and reverted. |
| 86–87, 935–967 | Six-SPU projection evolved from groups to chunks; output about 0.45 MB versus 1.3 MB. Frame 24.95 versus 25.68 ms and particle stage 0.65 versus 1.13. Already implemented. |
| 88–92, 968–992 | Digest coverage around 85% reflected the older path. First wait about 0.04 ms. Packed-general and later builder changes supersede those coverage assumptions. |
| 93–101, 993–1003 | The packed-command concurrent-list DMA ordering defect was fixed by waiting for the strip-list transfer before fetching vector headers. Current digest_spu.c:274–281 waits for tag B, then fetches the headers on tag A; the historical same-tag problem should not be mistaken for the current fix. |
| 102–104, 1004–1014 | Register-built general vertices passed the l comparison for a whole documented race; draw list 2.97 versus 4.08 ms and frame 28.11 versus 29.86. Already implemented. |
| 100/102, 1015–1019 | Reported gpu_wait around 43 ms and frame around 59 ms in both digest variants. Not reproduced in 101/103/104; burnout 105 without smoke did not explain it. Correct draw lists do not identify the cause. |
| Visibility, 1020–1026 | Around 200–550 calls at roughly 5 μs, versus an earlier approximately 40-μs dispatch cost. Immediate consumption makes tiny synchronous jobs unattractive; offload needs batching and immutable-state ownership. |
| 106–109, 1027–1044 | CPU-heavy windows around 36–54 ms, two/three logical steps, about 9600 particle steps and fx_sim sometimes 1.4 ms. Step walk/run/back about 140/170/50 ns per particle versus about 620 previously; no PPU help raised run to about 235. Run 109 fx_sim 0.45 versus 0.69 ms and frame 36.65 versus 37.01. |

Earlier plan lines 385–399 already show GPU waits about 0.2–41 ms without a corresponding monotonic relation to 70–88 ms frame times because game work overlaps. Apply that lesson to runs 100/102: a large gpu_wait alone does not prove a purely GPU-bound frame. Still earlier dust cases at lines 529–540 reported GPU times of 135–200 ms; retain their different revision/workload provenance.

The particle staging bound matters: halving the entire historical 170-ns run interval would change 140+170+50=360 ns to 275 ns, about a 24% stage reduction. Actual arithmetic is only part of run, so that is an optimistic stage bound, not a frame prediction. Eliminating the whole run interval would cap that model at roughly 47%. Neither figure justifies ignoring gathering/copy-back/lock contention.

Known replay/end-race restore failures were reported near 330 seconds in plan lines 755–758 and 828–829. Ending every test before the failure hides a validation gap.

Revisit LTO, cached output copying, priority changes, cache zeroing or facing rewrites only with new evidence: changed compiler/codegen, a measured affected workload or a newly dominant cost. Do not repeat them as generic recommendations. Preserve the lesson that cross-frame ownership can reverse apparent A/B results.

## 9. Memory, fidelity and contract gaps

The plan's 200-MiB main-memory/256-MiB video-memory budget is a design assumption, not observed headroom. The host maps 8 MiB for RSX, including a 4-MiB command area at offset 2 MiB. Local general geometry is 24 MiB, resident geometry 32 MiB and the texture-cache target 128 MiB. That texture target is not a strict cap when active textures are protected or eviction is insufficient.

At 720p, three color buffers plus FXAA and depth storage, including alignment, total approximately 18.25 MiB. Adding those listed local allocations gives approximately 202.25 MiB before offscreen targets, shaders, allocation padding and fragmentation. An offscreen target can add two pitch×height surfaces. This subtotal is not free-VRAM evidence.

Main memory also holds captured commands, the additionally retained frame, both builders, decoded textures, staging/tables and thread stacks (including roughly 8-MiB game, 4-MiB render and 64-KiB audio stacks). Particle-step host arrays total about 208 KiB: 4096×32-byte records, 1024×48-byte group constants and 4096×8-byte references. Projection's host arrays total about 652 KiB excluding frame copies/control/allocator overhead; the historical 0.45-MB claim described output only.

Digest host capacity C costs approximately 176.5×C+4096 bytes, plus the 768-KiB extra payload area, with growth rounded to 32 after adding 1024. SPU digest arrays occupy roughly 150 KiB before step data, double-buffered projection outputs, code, stack and alignment. Any extra approximately 5-KiB step slot requires checking the actual SPU link map and stack behavior, not merely subtracting from nominal local storage.

Large allocations switch to dedicated LV2 handling at 128 KiB, despite an older 1-MB comment. They use 64-KiB pages with a 1-MiB fallback. The 512-MiB virtual reservation is not committed memory. The heap reserves 256 MiB, maps 1-MiB pages and can trim the top back to the system; an older never-returns comment is stale. Historical failures with approximately 110 MiB in holes plus only 8 MiB system free demonstrate why totals are insufficient. Evidence: src/host/ps3/ps3_large_alloc.c, ps3_sbrk.c, ps3_main.cpp initialization/stacks, rsx_device.cpp allocation/cache paths and particle host/SPU structures.

Additional buffering needs a budget and lifetime design for geometry, textures, resident ranges, render targets and command storage together. A fence cannot simply disappear because the color-buffer count increases.

Documentation/implementation differences:

- RENDERER_CONTRACT's u16-index description is stale; actual RSX construction uses u32 indices.
- FXAA is implemented and runs before HUD, despite the older contract description.
- Palette textures are expanded to ARGB32 with swizzled mip handling; the older palette description is inaccurate.
- DXT support in planning is an aspiration, not implemented behavior.
- B&W/destination filtering/focus-mask/DoF paths are skipped in draw_list.cpp around baseline line 855.
- Unsupported render-target samples, same-target feedback and uninitialized targets are skipped in rsx_device.cpp around baseline line 2549.
- Resident GPU specular pow differs from the CPU's 1025-entry table; existing tolerances need preservation, not a blanket bit-identical claim.
- One reflection face per frame is existing behavior. It cannot be counted again as a new optimization.

Sources: docs/RENDERER_CONTRACT.md, draw_list.cpp, rsx_device.cpp, shaders including hp2_v and the CPU lighting paths. These fidelity gaps need explicit validation before calling the port faithful, even if a performance target is met.

## 10. Ranked opportunity proposal

This table is a proposal inventory, not permission to implement. P0 observation is the authorized current phase. Source anchors are baseline locations unless the current index says otherwise. No remaining frame gain is established.

| Priority | Exact source/function evidence | Current mitigation | Suspected mechanism / evidence strength | Proposed change concept, only after measurement and approval | Bounded potential benefit | Memory / synchronization cost | Fidelity risk | Measurement to confirm or reject |
|---|---|---|---|---|---|---|---|---|
| P0 | ApplicationRuntime::Tick, main.cpp:1101–1453; rsx_device.cpp:2008–2201, Submit/WaitIdle:3082; PORTING_PLAN:1015–1019, 1027–1044 | Existing aggregate profiler, sampled GPU reports, block A/B; new bounded common-clock recorder | Slow states could be CPU catch-up, fill, delayed resource ownership, command starvation or presentation. Severe historical states are documented; attribution is unproven. | Collect matched normal/slow timelines with debt, steps, captures, retirement, GPU reports, queue/flip, resource counts and audio. Instrumentation already supplies the first layer. | No optimization gain claimed. Its value is avoiding a false bottleneck and establishing the critical path. | 2 MiB recorder, bounded atomic coordination, frozen-only file I/O; measure overhead and retained overlap. | Low semantic risk, but observer effect and incomplete lanes can bias inference. | Reproduce the slow regime; align work and waits by ticket/time; reject an explanation if its proposed owner does not delay the relevant dependency or the same signal occurs in fast frames. |
| P1 | ecstasye.cpp RenderModel:3271, capture:2873, parallel path:3331, indexed Seal:3861; ownership/order:2142, 2352 | Shared per-model lighting, cached bindings, VMX bounds, prefetch, dcbz, large-model jobs, indexed ordering | Large commands and reference/lifetime traffic may remain material. Source evidence strong; current cost share not isolated. | Census command bytes, repeated matrices/light contexts, reference operations and release work; then consider compact immutable indexed tables for repeated state. | Bounded by measured removable capture/ownership/release cost, not the whole RenderModel interval or historical capture time. | New tables/indices, digest-layout changes, retained-frame lifetime and ordered merge design. | Medium/high: animation owner state, light quantization, alpha order and lifetimes. | Matched command census and stage durations; correctness compares ordered output/state and lighting. Reject if cost is elsewhere, indirection offsets gains or memory high-water rises excessively. |
| P2 | src/host/ps3/ps3_spu_particles.cpp Step:372, DigestBegin/End:414/476; src/acidfxe.cpp worldParticlesAdvance:617–766; src/host/ps3/spu/particle_spu.c StepRun:238–275; digest_spu.c:274–281; PORTING_PLAN:1027–1044 | Up to six workers with logged startup count and PPU fallback, thresholds, PPU assistance, exact FP, chunked projection and existing projection output double buffering | Step staging and shared-lock contention may dominate; serial step DMA may be hideable. Source confirms structure; current exposed share unknown. | First separate threshold, lock-busy, capacity and exceptional-input fallback reasons plus assistance. Then evaluate step DMA pipelining or two-lane double arithmetic individually. | Historical halving of all run time gives at most about 24% of the modeled particle stage; actual arithmetic saving is smaller. No frame gain estimate. | Approximately another 5 KiB SPU slot plus DMA tags/map/stack validation; schedule may delay digests/projection. | High if FP/exception/list order or PPU-assisted copy-back semantics change. | Common-clock lock/gather/run/copy-back data, actual help counts and correctness comparisons. Reject if staging/critical-path exposure dominates or another owner's tails worsen. |
| P2 | draw_list.cpp Build:1701, general vertices:1167, merge:1794; rsx_device.cpp draw submission; PORTING_PLAN:1004–1014 | Parallel halves, packed digests, register-built general vertices, separate geometry buffers, shared resident state, adjacent nonresident merges | Remaining fallback/general construction, metadata append/rebase and compatible resident calls may cost time. Existence verified; size unknown. | Census digest states 0/1/2, rejection reasons/capacity, metadata merges and compatible resident adjacency. Consider only contiguous compatible resident index ranges with unchanged ordering. | Bound by measured residual path/call cost. Historical 660 of 2640 compatible calls×86 ns is only about 0.057 ms of draw-API work, not a multi-ms claim. | More metadata/state bookkeeping; index/range lifetime constraints and no cross-pass/alpha reordering. | Medium/high: topology, matrix/light state, tie order and render-target dependencies. | Current per-path counts plus build/encode timings; l is a separate correctness run, not production timing. Reject if residual calls are insignificant or proposed merge changes output/order. |
| P2 | bSoftwareAudio.cpp DescribeSoftwareVoices:965–991; ps3_main.cpp PumpAudio diagnostics (current:947–949) | Fast mixer spans, lightweight locking, fixed pool-retirement scan; new diagnostic scope markers | Periodic PCM scan/formatting under lifetime/device locks may stall output. Source-based hypothesis only. | Correlate diagnostics first; if confirmed, consider bounded immutable peak metadata/snapshot work and formatting outside the critical section with correct ownership. | Bounded by measured diagnostic lock hold and exposed delay. It may have no meaningful race-frame benefit. | Small metadata plus lifetime tokens/snapshot synchronization; avoid extra realtime allocations. | Audio continuity and safe voice lifetime; do not silently change mixing or lose necessary diagnostics. | Align hold intervals, ring lead, mix duration and glitches; compare identical workloads. Reject if no temporal/exposure relation or if audio behavior degrades. |
| P3 conditional | rsx_device.cpp resident/texture/EnsureGpuIdle/flush paths:714, 1764, 2008–2201, 2429; PORTING_PLAN:385–399, 1015–1019 | Texture lookup/revision hashing, resident arenas, cached staging, state caches, specialized shaders, flush every 64 draws | Resource reset/upload waits or command-supply gaps may matter in some scenes; high wait alone is insufficient evidence. | Only after confirmation, consider decode/staging before required write waits, bounded segmented residency or altered supply cadence. | At most the exposed gap/resource stall; warm steady racing may gain zero. Fill-heavy work needs category/coverage evidence first. | Versioned texture/resident/target/command lifetimes; extra staging/VRAM and fragmentation budget. | High: texture alpha/CLUT/mips, mutable revisions, target feedback, blending and fences. | Queue observations plus sampled categories, upload/reset bytes, ownership timing and actual display. Reject if GPU is continuously busy with valid work, the wait is hidden or memory/tails worsen. |

Physics/collision/AI are a measurement-led follow-up, not a generic parallelization proposal. worldDoTimestep (indep/src/world.cpp:302–431) includes mover/AI/physics work; collisionSystemStep (:645–720) maintains, finds, queues, resolves and expires contacts, including repeated affected-pair search (:676–706). Response work is capped at 20 but ordering/RNG/contact semantics matter. Use per-step ownership and workload counts before changing algorithms. Separate steady racing from loading/resource/transition spikes.

## 11. Validation matrix and proposed experiments

Every scenario below is UNTESTED on current instrumented PS3 hardware. Historical summaries and host tests do not change that status.

| Scenario | Workload/correctness gate | Performance and resource evidence needed |
|---|---|---|
| Normal racing | Fixed documented track/car/event, verified flags, input/replay provenance, actual route/camera/workload cues; compare simulation/RNG/replay behavior | World/real scheduled time versus wall time, discarded debt, step/capture counts, render and displayed cadence, stalls, audio and memory |
| Heavy traffic / pursuit | Vehicle/AI state, collision-pair/contact order, pursuit/effect state; reproduce CPU-heavy run type | Per-step workload and ownership, catch-up amplification, tail intervals, render counts, resource spikes and audio |
| Particles | Few large groups, many small groups, bursts, exceptional inputs; exact particle fields, ordered list/group attachment and fallback behavior | Gather/lock/run/copy-back/assistance separately when needed; GPU categories and coverage proxy; memory and tails |
| Mirrors / reflections | All intended views enabled; dependencies, cadence, lighting, overlay and alpha checks | Per-pass cost, target lifetimes, simultaneous memory, baseline comparison without counting omitted views as faithful gains |
| Split-screen | Independent views and inputs, correct combined ordering and resource ownership | Combined capture/build/fill workload, memory peaks, displayed cadence and audio |
| Replays / end of race | Entry, playback, exit, restore and recorded timing/RNG; include known late restore-failure window | Transition stalls, debt reset interpretation, memory/lifetime behavior; do not stop every test before the failure |
| Loading / scene transitions / movies | Texture/CLUT revisions, pending audio/movie resources, save/flow correctness and retirement | Label separately from racing; allocation/fragmentation, upload/reset bursts, diagnostic and stream starvation |
| Sustained play | Repeat menus/races/replays/transitions with consistent state restoration | Stable memory high-water/working sets, allocator failures, cumulative underrun deltas, callback cadence and long-tail stalls |

For a faithful 30-fps claim, require correct active-racing simulation progression without unexplained dropped debt and displayed cadence near two refreshes at the measured video refresh. Report all missed intervals, not just a favorable mean or p95. A 60-fps claim requires the one-refresh case. Callback timestamps are a useful but imperfect display proxy. Audio needs continuity evidence beyond absence of ring-underrun markers. Sparse memory snapshots alone cannot certify peak headroom. Existing rendering feature gaps remain separate acceptance gates.

### Experiment 1: synchronized baseline and observer calibration

After hardware authorization, preserve exact binary/source/configuration identities and the original artifacts. Verify runtime render threading, switches and video mode. Use a documented normal-race segment, startup-fixed configuration, input/replay provenance and actual scene/workload cues. Measure recorder disabled versus enabled under matched conditions; X alone can provide a separate A/A diagnostic check but does not make adjacent trajectories identical.

Capture the common timeline without optimization. Separate loading, pause, replay and diagnostic/screenshot intervals. Correctness gate: state/replay/RNG behavior and unchanged intended rendering/audio. Acceptance: usable overlapping lane coverage, explainable simulation/time relationships, bounded observer overhead and reproducible baseline distributions with raw sample counts. Reject a baseline with mismatched routes/configurations, reference-check flags, interior losses that invalidate the needed pairing or unexplained debt. No target claim follows from a short clean capture.

### Experiment 2: reproduce and classify slow scenes

Reproduce the run-100/102 style long-wait state independently from the later CPU-heavy/catch-up state. Match location, camera, cars, particles and resource activity as far as the workload permits; seed alone is insufficient. Start early enough to retain onset, then stop promptly so the ring retains the transition.

Align complete Tick/step/capture spans, previous-render/retirement waits, resource uploads/resets, post-retirement waits, existing sampled GPU categories, command-supply observations, flip callbacks and audio. Collect screenshots only outside the measured interval. If GPU reports are too sparse, propose a separately controlled sampling experiment and quantify its observer effect.

Correctness gate: unchanged simulation and fidelity, no unsafe live P/N toggles. Accept a causal explanation only when the owner delays the relevant dependency, the scene/workload relation repeats and competing explanations are contradicted. Reject “GPU-bound” based solely on gpu_wait, “CPU-bound” based on summed concurrent scopes, or a gain purchased by more discarded debt. If necessary, add one focused probe for the unresolved owner.

### Experiment 3: capture/draw ownership census

If common-clock evidence exposes this path, count command bytes, repeated light/matrix state, counted references/releases, per-half metadata work, digest state/rejection reasons and compatible resident ranges. Use production settings for timing; l and other dual-reference paths are separate correctness checks. I is a combined digest/general-path comparison, not pure DMA.

Correctness gate: ordered captured/draw output, state mutation order, textures, alpha and lighting. Acceptance for any later approved prototype: repeatable exposed-stage and frame-tail reduction under matched scenes, with an explicit memory/lifetime budget. Reject a census-based “saving” that merely multiplies a historical micro-cost or removes already hidden work.

### Experiment 4: SPU scheduling and staging, only if indicated

Initialize without S and verify render threading before any runtime XS stepping comparison. Audit lowercase s's renderer side effect before using its correctness mode. Add only missing reason-specific lock/threshold/capacity/exception, assistance and DMA/compute timing needed to answer the measured question.

First determine whether the shared facility is available and whether staging dominates. Only a later separately approved optimization should change one of DMA scheduling or arithmetic at a time. Correctness gate: exact fields, FP exceptional behavior, ordered lists/group sums, RNG and PPU-help copy-back. Accept only reproducible critical-path improvement with no worse digest/projection/audio tails and a verified SPU map/stack budget. Reject arithmetic speed claims that ignore host walk/back or count PPU-assisted work as pure SPU execution.

### Experiment 5: periodic audio/diagnostic interference

Correlate the already traced voice-diagnostic interval with mix duration, ring lead, underruns and audible behavior. Account for the fact that audio m/o/A are not X-block-gated. Only if confirmed should a later approved change cache bounded metadata or move formatting outside a lock.

Correctness gate: unchanged mixing, safe voice/resource ownership and retained useful diagnostics. Acceptance: repeated reduction of the exposed hold/stall with no continuity regression. Reject if the interval is hidden, unrelated or the observer itself creates the symptom.

### Three most valuable next investigations

1. Synchronized normal/slow-state capture: it distinguishes catch-up amplification, fill, resource ownership, command supply and presentation, and prevents optimizing the wrong stage.
2. Capture/draw ownership census on the exposed path: substantial prior wins are already implemented; remaining 408-byte commands, references and metadata need current counts before redesign.
3. SPU contention and staging before arithmetic: the shared lock, PPU assistance and host gather/copy-back can bound or erase arithmetic gains.

## 12. Current source index after instrumentation

These anchors were verified during final review. Recheck if the checkout has advanced.

| Area | Location |
|---|---|
| Main Tick and tracing | indep/src/main.cpp:1078, ApplicationRuntime::Tick |
| Lag cap / completed step / geometry suppression | main.cpp:1125; :1412–1434; :1455 |
| Scene position/workload | main.cpp:1463–1477, world table slot zero |
| Eight-update limit / deferred presentation / submit | main.cpp:1495; :1508–1524; :1526–1531 |
| Post-submit resources / success outcome | main.cpp:1595; :1609 |
| Resource service / flow / lifecycle | main.cpp:768–780; :798 and :1179–1199; :1200–1212 |
| Quantized scheduling and exact lag discard | src/platform.cpp:281, CompleteStep; :291–302, LimitLag |
| Native timer units and rounding | indep/src/timer.cpp:218–267 |
| Simulation / participants / collision | indep/src/world.cpp:302–431; :53–81; :645–720 |
| Profiling switches / counters / buckets / scopes | indep/inc/NativeProfile.hpp:58–70; :185–247; :272–335; :342–379 |
| Logger and explicit controls | src/host/ps3/ps3_main.cpp:114–170; :201–234, PollPerfTrace; polled at :785 |
| Watchdog / audio output / lag limit | ps3_main.cpp:243–330; :406–500; :542–546 |
| Profile denominators and counts | ps3_main.cpp:699–763, LogProfile; :768–778, SampleCounts |
| Submission/counters/memory/ticket | ps3_main.cpp:782–799; :834–840; :877 |
| Render statistics limitations | ps3_main.cpp:882–889, ReadRenderStatistics |
| Audio pump/diagnostic scopes | ps3_main.cpp:911–951; :947–949 |
| Audio lock/mix/observations/pump | bsound/src/bSoftwareAudio.cpp:78–130; :205–220 and :288–438; :605–643; :872–913 |
| Lifetime lock/statistics/voice scan | bSoftwareAudio.cpp:947–951; :954–961; :965–991 |
| Existing movie pool fix | indep/src/sound.cpp:1311–1335; pending flag :1688 |
| Precise math / existing mixer kernel | bware/inc/bMath.hpp:20–23, :42; bsound/include/NativeMixKernel.hpp:11–18, :106 |
| PPU safeguard / precise game flags / SPU scheduling | CMakeLists.txt:16; :319; :463; cmake/ps3.toolchain.cmake:24–28 |
| Block switches / startup S / runtime refresh / lowercase s reuse | src/render/rsx/rsx_device.cpp:486–503; :813–820; :2091–2094; :2708 |
| Recorder budget / state / bounded write | src/host/ps3/ps3_perf_trace.cpp:22–24; :47–58; :60–86 |
| Recorder start / stop / frozen dump | ps3_perf_trace.cpp:88–114; :117–129; :131–170 |

## 13. Required continuation behavior and deliverable

Begin by verifying branch/HEAD/status and reading the trace guide plus event enum. Preserve unrelated modifications and artifacts. Check whether the user has since authorized hardware work; this handoff records that no such authorization had arrived. Do not ask again for local work already authorized. Do not execute console/build-and-deploy scripts merely to inspect them.

If hardware remains unauthorized, complete useful local reviews or analyze supplied/downloaded traces, then present the concrete ready-to-run capture plan and request only the missing hardware authorization. If authorized, run the controlled baseline/slow-scene investigation, calibrate observer overhead, preserve raw captures and provenance, and analyze all five dimensions separately. Do not implement optimizations as a side effect.

Report current verified state, evidence provenance, raw coverage/loss and limitations, actual workload/configuration, synchronization interpretation, and the strongest supported causal findings. Preserve this report's metric dictionary, opportunity-table fields and validation scope when updating the analysis. Mark untested scenarios and unresolved causes explicitly.

Every substantive new finding should cite the actual source function/location or identified capture/artifact. Keep old historical figures labelled as history. End with the next narrowly justified measurement or an optimization proposal for separate authorization, not an unsupported FPS promise.
