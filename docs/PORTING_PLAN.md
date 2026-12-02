# PS3 and PS Vita porting plan

Base: `Romalu86/NFSHP2_NativePS2Port` at `808f638` (GPL-3.0), tracked as the `upstream` remote.
This port is therefore GPL-3.0 and is built only with the open SDKs (VitaSDK, PSL1GHT).
Game data is never committed; `_references/` is excluded locally.

## Targets

| | PS Vita | PS3 |
|---|---|---|
| Output resolution | 960x544 native | 1280x720 native |
| GPU path | GXM (SGX543MP4+), hardware shaders | RSX (GCM), hardware vertex/fragment programs |
| CPU | ARM Cortex-A9, little-endian | Cell PPU, big-endian, 2 hardware threads |
| Memory to design for | about 256 MB main, 128 MB video | about 200 MB main, 256 MB video |
| SDK | VitaSDK (GCC, CMake) | PSL1GHT / ps3toolchain (GCC) |
| Emulator for iteration | Vita3K | RPCS3 |
| Package | VPK | PKG |

Memory figures are working budgets to be confirmed on the SDKs, not measured limits.

## Baseline facts (measured on 28 Nov 2026)

- Upstream builds unmodified with MSBuild (v143), 0 warnings, 0 errors.
- It runs the USA disc (SLUS-20362) straight from the ISO into the frontend.
- Private memory in the frontend at 1280x720 on PC: 278 MB. This is above both console budgets.
- The renderer has one seam already: the game fills an `EcstasyFrame`, and
  `EcstasyVulkanDevice::Render(EcstasyFrame&)` draws it. All Vulkan code sits inside
  `#ifdef HP2_ENABLE_VULKAN` (`src/ecstasy/ecstasye.cpp` lines 3717-12825).
- The host has one seam already: abstract `NativeApplicationHost`, implemented by
  `WindowsApplicationHost` in `src/platform.cpp`.
- Upstream CMake already supports GCC and Clang with `-Werror`, and a build with the Vulkan backend off.

## Progress log

- **Phase 0** done.
- **Phase 1.1** done: CMake + Ninja + MSVC builds and runs the game (`build/win-msvc`).
- **Phase 1.2** done for Vita, blocked for PS3.
  - A first pass with MSYS2's bare-metal newlib GCC found 8 files with real errors (POSIX-only
    calls and flags, two missing includes, a Linux-only header); all fixed.
  - **Vita:** using the VitaSDK from the NFSSE project in place
    (`C:\Projects\NFSSE-Dev\build\toolchain\vitasdk`, GCC 15.2, posix threads). After three
    warning fixes, `NFSHP2Core` and `NFSHP2Engine` compile completely with `-Werror`
    (`build/vita`). Beyond the C and C++ runtime the two libraries need only file I/O and
    pthreads; everything else a host supplies goes through `NativeApplicationHost`
    (`indep/inc/Flags.hpp`), the audio driver and the render device.
  - **PS3:** the toolchain NFSSE used (PSDK3v2, `ppu-gcc` 4.5.2, single thread model) cannot
    build this code: it has no `-std=c++11`, and 187 of 194 C++ files fail. A newer PS3 GCC is
    required before Phase 3. Community source builds report GCC 9.5, 13.2 and 15.2 for
    ps3toolchain, none prebuilt for Windows; see "Standing risks".

- **Phase 2, stage 1 (Vita headless boot)** done in Vita3K, 28 Nov 2026.
  `src/host/vita/vita_main.cpp` + CMake target `NFSHP2Vita` (title ID `NFHP20001`,
  `build/vita/NFSHP2Vita.vpk`). No picture or sound yet: frames are retired and paced to
  vblank, sound takes the game's own no-device path. Run with `tools/vita/run_vita3k.ps1`;
  the disc image goes to `ux0:data/nfshp2/nfshp2.iso`, the log to `ux0:data/nfshp2/nfshp2.log`.
  Result over 5 minutes unattended: intro movies, frontend, two full attract-mode races
  (14 cars) and back to the title screen, no errors.
  Fixes it took: native 64-bit file reads on Vita (newlib offsets are 32-bit), device-aware
  absolute paths (`ux0:`), whole-archive pthread link for `std::thread`, executable path on
  Vita, presenter frame retirement, and a jukebox stop that failed whenever sound is off
  (an upstream bug that also affects PCs without an audio device).
  Heap (newlib, 224 MB reserved): about 95 MB in use in the frontend, about 135 MB in a
  race, 201 MB peak reserved (fragmentation). Textures must go to video memory.
  Known cosmetic issue: Vita's printf has no `%zu` (logs show "zu").
- **PS3 toolchain:** WSL 2 + Ubuntu 24.04 installed; `tools/ps3/build_toolchain_wsl.sh`
  builds ps3dev/ps3toolchain at a pinned commit (GCC 13.2 PPU, SPU compiler, PSL1GHT) into
  `/usr/local/ps3dev` inside WSL. PPU `powerpc64-ps3-elf-g++` 13.2.0 is built (28 Nov 2026).
  Compile probe (`tools/ps3/probe_ps3.sh`): 166 of 195 engine files fail, from two causes:
  `std::mutex` (95 files) because GCC's thread model is "single", and `std::fenv_t`
  (70 files) because newlib 1.20 has no `fenv.h` for PowerPC; plus one `std::vsnprintf`.
  newlib ships a `pthread.h` header but no implementation.
- **PS3 threads solved (28 Nov 2026).** `tools/ps3/build_threads_wsl.sh` enables
  `_POSIX_THREADS` for `__PPU__` in newlib's headers, installs `libpthread.a`
  (`tools/ps3/pthread/ps3_pthread.c`: threads, mutexes, conditions, keys, once and
  `clock_gettime` over lv2) and rebuilds GCC 13.2 with `--enable-threads=posix`
  (thread model now "posix", `_GLIBCXX_HAS_GTHREADS` = 1). Link it whole-archive.
  PS3 compile flags: `-std=gnu++17 -D_GLIBCXX_USE_C99_STDIO=1 -D_GLIBCXX_USE_C99_STDLIB=1
  -include src/host/ps3/cxx_compat.hpp` (C99 math into `std::`); `Ecstasy.hpp` saves the
  FPSCR directly instead of `<cfenv>`. Probe result: **all 195 engine files compile**.
- **C++17 runtime proven on the real PS3** (`tools/ps3/threadtest`, title `NFHP00099`,
  built by `tools/ps3/build_threadtest_wsl.sh`): threads + mutex, condition variable with
  timeout, async/future with an exception across threads, `thread_local`, atomics +
  recursive mutex, `std::filesystem` - 6 of 6 passed, 4.7 s. Two findings for the PS3 host:
  `std::thread::hardware_concurrency()` returns 0 (the host must report 2), and
  `std::filesystem::remove_all` deletes files but not directories (newlib `rmdir`).
- **Renderer split, step 1:** `src/render/common/draw_list.{hpp,cpp}` (built on every
  platform) turns an `EcstasyFrame` into vertices, indices and state batches with the
  Vulkan Gather rules; model strips are lit on the CPU. The Vulkan device itself is not
  refactored, to keep the PC picture unchanged.
- **Vita GXM renderer, first version:** `src/render/gxm/gxm_device.{hpp,cpp}`. Display
  target only: no mirror, environment map or post passes yet; RGBA8 textures (level 0) in
  a 72 MB CDRAM pool with LRU eviction. Shaders are Cg compiled on the console by
  `libshacccg.suprx` and cached in `ux0:data/nfshp2/shaders`; copies placed in
  `src/render/gxm/shaders/` are bundled into the VPK. Without either, the host runs
  headless (verified in Vita3K). Not yet run on hardware.

- **PS3 first hardware look at races (29-30 Nov 2026).** The owner's "grey, untextured, no
  tyres" run had bring-up switches left in `USRDIR/rsx_debug.txt` (`u1`: untextured, solid
  strips only); `tools/ps3/console.py cleanup` now removes it. Without them: menus and movies
  are correct; races were near-black with no sky because the fog pass was dropped.
  - **Fog pass done on RSX:** the draw list emits depth-palette batches (`DrawBatch::depthPalette`);
    `hp2_fog_f.fcg` reads the Z24S8 buffer as A8R8G8B8 and indexes the 256-entry palette with the
    Vulkan rule. Sky and distance haze now appear. GXM skips these batches for now.
  - **Black cars explained (30 Nov):** the `rsx.dark_texture` audit and a read-only parse of
    `CARS/TEXTURES.BIN` on the disc agree byte for byte: the car body sheets are authored almost
    black (PSMT4, mean RGB 3-17). The paint is the environment reflection pass (strip flag
    0x100, `SolidReflectionStrip`), which samples render target 14, the image built from the six
    cube faces (targets 8..13). The PS3 host had turned env mapping off and the faces off, so the
    pass was never emitted. Fix: RSX now draws offscreen targets 7..14 (own colour + Z24S8
    surfaces, passes in order faces, env image, mirror, screen; target 14 keeps its colour
    between frames) and binds them for sampled batches. `hp2::nativeEnvironmentFaceBudget`
    (new, PS3 = 1) renders at most one due face per frame, the rest stay pending.
    Awaiting a hardware check.
  - **Tyres (30 Nov):** the wheel draws reach the GPU and land where the wheels are. A
    one-off trace (since removed) drew only one car's wheel batches and showed the wheel
    shapes. They are near-black, as on PC, so on the dark attract tracks they blend into
    the car. Needs a daylight look by the owner.
  - **Out-of-memory exits (30 Nov):** three causes, all fixed in code:
    1. The screenshot tool read the 1280x720 frame from RSX memory byte by byte (~35 s, an
       uncached read), so the renderer stalled while the game kept going. Now one bulk copy.
    2. The draw list merged its two worker halves into a third array, an extra copy of every
       race frame's vertices. On PS3 the halves now stay separate and are copied straight
       into RSX memory (`DrawListBuilder::KeepPartsSeparate`). Storage that grew for a race
       is released once frames are four times smaller (after the race).
    3. A race step can take longer than 1/60 s on the PPU. The main loop then only ran catch-up
       steps without presenting: 14 s, ~900 steps, +20 MB, then `std::bad_alloc`. Hosts can now
       cap the debt (`NativeApplicationHost::MaximumSimulationLag`, PS3 66.7 ms = 4 steps). Past
       it the game slows down instead of starving presentation.
    4. Every particle group's quad array kept the size of its biggest smoke burst: 600 render
       scratch slots plus the frame's copies, ~14 MB by mid-race, never returned. Both now
       give back storage four times larger than the frame used. Found with the PS3 heap
       tracer (`HP2_HEAP_TRACE 1` in `ps3_large_alloc.c`: a 16-byte header per block, and
       the log lists `heap.callers`, live KB/blocks per pair of return addresses, every
       600 frames).
    Result (30 Nov, 04:32 Istanbul): three attract races and two menu reloads in 12 min with
    no failure. Heap stays at ~44 MB in a race, and ~20 MB of user memory stays free.
    A failed decode now logs lv2's error, free user memory and every live large block with its
    caller (`resource.decode.large`, sizes in KB `@` return address; map with
    `tools/ps3/addr2line_wsl.sh`).
  - **Speed (owner's own race, 150 ms/frame):** stage profile in `nfshp2_watchdog.txt`:
    SubmitFrame (RSX renderer) 44%, scenery capture (stage 408) 21%, simulation 12%. The draw
    list build alone is 55 ms (CPU lighting of model strips). Title-screen wait before the
    attract demo is the game's own idle timer, not a slowdown.
    The watchdog now also writes a `render` line while stage 50 is active: builder phases
    1100 per-command state, 1101 lighting, 1102 lit vertex write, 1103 reflection vertices,
    1104 world strips, 1107 waiting for the worker half, 1108 merge; 2xxxxx texture
    resolve, 3xxxxx batch submit.
  - **Speed profile (30 Nov):** `NativeProfile.hpp` times named sections with the PPU
    timebase (exclusive time; `HP2_PROFILE` / `HP2_PROFILE_SWITCH`, no-ops off PS3). The PS3
    host logs `profile.ms` (ms per frame per section) every 300 frames. Attract races, ms/frame:
    | section | run 16 | run 17 |
    |---|---|---|
    | draw list (main part + wait for worker) | 32-50 | 38-63 |
    | car models (capture) | 8-12 | 12-22 |
    | solid + alpha attach | 4-10 | 9-16 |
    | particles (capture) | 2-10 | 2-14 |
    | collision | 3-8 | 3-10 |
    | RSX submit (upload 5-6, textures 2.5-4, commands 2-3) | 8-26 | 11-14 |
    | total | 85-148 | 97-164 |
    Run 17 added: table lookups instead of int/float conversions in vertex lighting (PPU
    load-hit-store stalls), and a draw-list split that follows the measured time of each half
    (the worker wait fell from 9-19 ms to ~1 ms). Run 17's scenes were heavier (car models
    and attach about 1.5x), so the two runs cannot be compared directly. The PPU is still
    6-10 fps in races. The remaining cost is structural: every vertex is lit and transformed
    on the CPU (`EvaluateNativeVertexColor`, `localToClip` in `DrawListBuilder`) and then
    copied to RSX memory. Next step: move the transform and the three-light vertex lighting
    into an RSX vertex program (or SPU jobs), keeping the CPU path as the reference.
  - **PC "dark vertical stripes" (fixed 30 Nov):** six light bands over the movie on the
    Profiles page, one per unused row. The PC options pages are cloned from the PAL template
    with all seven rows. Each row has its own highlight bitmap (attached to the row's parent)
    and a separator bar (0xaa5d7d3f), which stayed visible when the row had no text.
    `ShowRowBars` in `options.cpp` hides the bitmaps of rows beyond `RowCount()` and restores
    the authored visibility of rows in use.
  - **Owner's PS3 report (30 Nov), all fixed and checked on the console:**
    1. *Movies stuck on their first frame, no sound, then skipped after ~20 s.* The movie
       player times itself by `graphicsVBlankCount()`, and only the Windows host published
       the two video-blank counters; on PS3/Vita they stayed 0. Hosts can now let the
       runtime publish them each tick (`RuntimePublishesVideoBlanks`, PS3 and Vita on;
       headless with `HP2_VIDEO_BLANKS=1`). The intro now streams and plays with sound.
    2. *Game ended 71 s into the intro ("session.terminate Invalid argument").* Every
       async read ran through `std::async`: a thread plus a future whose mutex PSL1GHT never
       releases (its `pthread_mutex_t` is an lv2 object created on first lock; libstdc++'s
       `~mutex` does nothing). After ~2000 reads lv2 ran out and a lock threw EINVAL.
       `FileIoRuntime` now has one reader thread with a queue. Rule for this port: no
       `std::async`, and no `std::mutex` created per operation.
    3. *Quick Race did nothing.* It (and the event tree) only accepts port 0, and the PS3
       host mapped port 0 to pad slot 0, which webMAN's virtual pad (used by
       `console.py press`) can occupy. Port 0 is now the first pad pressed, kept until it
       disconnects (`input.pads` in the log).
    4. *Thin black vertical lines on menu items.* Glyph quads' UVs reach one texel past the
       glyph; at 1280x720 bilinear filtering sampled the next atlas cell. The PC shader clamps
       to `glyphSamplingBounds`; the console draw list now clamps the glyph corners to it.
    The PS3 terminate handler also logs the return-address chain
    (`session.terminate.stack`). `console.py pad BUTTON` presses in a session the test
    launched; the headless host takes `HP2_INPUT_SCRIPT="600=Start,900=Cross"`.
  - **Races and the menu demo washed out in fog / black (30 Nov evening), fixed and checked
    on the console:** PSL1GHT's `cgcomp` sets the NV40 "disable perspective correction" bit on
    every MUL, DIV, DP and NRM instruction (`IsPCDisablingInstruction` in `fpparser.cpp`). A
    fragment input read by one of those arrives as `value / w`. Colours, alpha, the mode
    values and even texture coordinates (`RCP z` was corrected, `MUL xy` was not) came out
    divided by clip w (30..1000+ in a race), so 3D geometry was near-black, alpha-tested
    away, and textures were sampled at the wrong scale; the fog pass then filled the empty
    frame. Menus (w = 1) were unaffected. Rule for RSX fragment programs: read each input
    once with an ADD (`input + vExtra.zzzz`, a constant 0 from the vertex program) and
    compute on that copy. Check with `cgc -profile fp40 file.fcg`: every
    `fragment.texcoord[n]` read must be a MOV or ADD. Bring-up switches added:
    `rsx_debug` `T` (decal, textures only), `C` (colour varying), `W` (w of three varyings).
    The x64 vs qemu-ppc64 `HP2_DRAWLIST_AUDIT` comparison of the attract demo matched,
    which ruled out byte order in the shared code first.
  - **"Cannot write the native profile ... File exists" (30 Nov):** lv2's `rename` does not
    replace an existing file (EEXIST). On PS3 `cMC::MCWrite` now moves the old save to
    `.<name>.previous`, renames the new one in, then deletes the old; a failure restores it,
    and the next lookup restores it after an interruption. Awaiting a console check (save
    after leaving Options).
  - **Launches that never start:** pressing Cross while the XMB still shows the game as a
    plain folder icon (it re-reads the entry for a few seconds after `upload`) returns to
    the XMB without running the EBOOT. Check the `select` screenshot shows the game icon.
  - **GPU transform, step 1: resident solid strips (30 Nov).** `DrawListOptions::
    residentSolidStrips` (on for RSX; debug flag `R` turns it off) emits static solid strips
    with no specular or reflection term as `DrawBatch::resident` batches. The RSX device keeps
    each strip's vertices and indices in a 32 MB RSX-memory cache (keyed by strip and
    `nativeVertexRevision`), and `hp2_v.vcg` transforms and diffuse-lights them with the CPU
    path's truncation. `HP2_RESIDENT_CHECK=1` (headless) replays that arithmetic against the
    CPU path: 0 colour mismatches, positions within 3e-5 of w. On the console the race renders
    identically with and without `R`. Speed was not better: the draw list stayed about 48 ms
    per frame. The watchdog's stage samples showed why: the cost was the specular lighting
    (1101/1102) and environment-map passes (1103) of car bodies, which step 1 left on the CPU.
  - **Step 2: specular and environment-map passes on the GPU (30 Nov).** `EcstasyGpuLighting`
    now carries the specular products and curves, the local eye and the signed environment
    rows. `hp2_v.vcg` evaluates `amplitude * pow(max(r.L, minimum), exponent)` where the CPU
    interpolates a 1025-sample table of the same curve, and builds the sphere-map UV and the
    `trunc(c7 + c11*z) & 255` alpha for `SolidReflectionStrip`. Headless check over 1,153
    frames (20.4 M vertices, 12.3 M specular): 344 vertices differ by one 1/128 step, none
    more; reflection UVs within 1.6e-5. The base and reflection passes now share the vertex
    program, so their depths are equal. Headless draw-list build: 0.4-0.8 ms with residents
    against 3-9 ms on the CPU path. PS3 Quick Race (1 Dec): the frame matches the `R` (CPU)
    capture; `drawlist` 47.8 -> 10.3 ms, `upload` 8.6 -> 1.2 ms, CPU-lit vertices about
    2,200 (from about 40k), and frames about 93 ms (from 124-182). Next costs: `collide` about
    21 ms, `scenery`/`cars`/`solid` capture about 12-13 ms each, `commands` 12.7 ms (about
    2,850 batches), `textures` 7.4 ms (texture resolve per batch, every frame).
  - **Step 3: command and upload costs (1 Dec).** (a) Texture uploads and fog palettes are
    built in cached memory and copied with one `memcpy` (byte stores into uncached RSX
    memory were the `textures` cost). (b) The texture cache is keyed by texture *and*, for
    read-only pack storage, by its pixel/palette buffers: one texture alternated between two
    buffers every frame and was decoded and uploaded each time (`rsx.reupload` logs the
    reason for the first re-uploads of each period). (c) The pass loop emits blend, depth,
    viewport, scissor, texture binding and the mode constant only when they change (936 to
    about 300 KB of commands a frame). (d) The batch label (`kBatchLabel`) is written every 32
    batches (every batch with debug flag `L`): one after every draw made the RSX the
    bottleneck (`gpu_wait_ms` 6.4 -> 0.01). PS3 race on a dense track (about 2,300 batches):
    frames about 62 ms; `upload` 3.0, `textures` 0.8, `commands` 8.5, `drawlist` 8.3,
    `scenery` 9.2, `collide` 5.7, `capture` 5.2, `solid` 4.9, `cars` 4.6 ms.
  - **Original LOD on PS3 (1 Dec).** `NativeRenderSettings::originalLod` (config key
    `original_lod`, default on for `__PPU__` only) drops the PC detail boosts: scenery x3 and
    vehicle x2.5 LOD distances, and the finest mesh for buildings within 125 units. Headless
    demos: about 15 % fewer triangles and batches. PS3 forest track: about 4 % fewer (most
    of that scene is near), frames about 60 ms (from 62). The frame is serial on the game
    thread: simulation (stage 10) ~15 %, capture (4xx) ~35 %, `SubmitFrame` (50) ~32 %. The
    watchdog now also writes `scenery samples` (stage 408, markers 4100-4104 in
    `SceneryResources::Render`). Coastal track: strip capture (4104) ~59 %, tree walk and
    LOD (4101) ~21 %.
  - **Render thread (1 Dec).** `RsxDevice::Render` hands the frame to an `hp2_render` thread
    (priority 1001, 4 MB stack). The game thread waits only until the frame is retired
    (`frame.Complete()`: draw list built, geometry, residents and textures in RSX memory).
    Command emission and the flip then overlap the next update and capture. After
    retirement the device reads only its own and the builder's data (frame pointers are
    compared, never dereferenced). `RequestScreenshot` waits for the thread to go idle.
    Debug flag `S` in `rsx_debug.txt` keeps the serial path. Coastal track (scenario 36),
    same batch count: 57 ms before, 42 ms after (17.5 → 24 fps). `gpu_wait` is now 2-3 ms.
    With the thread, `profile.ms` adds both threads (so `total` is more than the frame), and
    `submit` on the game thread includes waiting for retirement. Render samples (stage 50)
    mix both threads' markers.
  - **Shorter hand-over (1 Dec).** Two waits moved from before to after retirement, so the
    game thread no longer sits through them. The geometry copy into RSX memory: fog
    palettes, which live in the frame, are converted first. The wait for the GPU to finish
    the previous frame: `EnsureGpuIdle` is called before retirement only where RSX memory
    is rewritten (texture `Upload`, new resident strips, screenshots). In a race neither
    happens. `rsx_debug.txt` is now re-read every 300 frames (`console.py flags X`), so a
    test can switch orders mid-race. Flags `W` (wait early) and `C` (copy early) restore
    the old order. Scenario 44, same race, ~2730 batches: 54-55 ms new, 59-61 ms old.
    `gpu_wait` is now 4-24 ms on that track: the RSX is close to being the limit. One run
    on scenario 13 (up to ~4100 batches) took 100-160 ms of GPU time per frame; not
    understood yet.
  - **GPU timing (1 Dec).** Every 150 frames one frame writes a report after each draw and
    around each pass (up to 2000). The next frame logs `rsx.gputime` (total and per pass)
    and `rsx.gpucost` (top categories: pass, draw kind, `+b` blended, fog, clear, setup,
    passend). PSL1GHT's `rsxSetTimeStamp` is broken: it stores the value at word 2 and
    leaves word 1 as stale memory, which the RSX runs as a command (fault 0x106, hang).
    The device uses `rsxSetReport(GCM_ZPASS_PIXEL_CNT, i)` instead; every report record
    carries the timer. Each report drains the pipeline, so timed draws run one at a time:
    costs are inflated and only relative. Scenario 13, after a console restart: frames
    74-80 ms with `gpu_wait` ~0, so the RSX is not the limit there. The timed screen pass
    is ~41 ms serialized, 37 of it the ~1250 opaque solid strips. The earlier 100-160 ms of
    GPU time did not come back; that run followed many test runs without a restart.
    The game thread's own sections add up to ~63 ms on that track: scenery 12.9, solid
    6.8, collide 6.2, capture 5.8, cars 5.1, sound 4.0, scene_extra 3.8, fx 6.5, envmap
    3.3. `upload_ms` in `rsx.stats` is now taken at retirement (it was taken after the
    post-retirement copy and GPU wait, so it overstated the game thread's wait).
  - **Tried and reverted: cache-friendly `AttachSolidPolys` (1 Dec).** Headless gprof
    (x64, `-pg`, one CPU): `AttachSolidPolys` 18-20 % of CPU time,
    `ecstasyClassifyBounds` 8 % (90 M calls), `CaptureStrip` 6 %,
    `TexturePackRegistry::LookupDescriptor` 3.5 % (57 M calls). `EcstasyDrawCommand` is
    408 bytes; ~2700-4600 per frame do not fit the PPU's 512 KB L2. Moving each solid
    command once (alpha ones out first) and gathering the order with prefetching
    (verified identical on 11.5 M commands) did not change the PS3 `solid` section:
    scenario 64, same race, 10.4-11.7 ms either way. Watchdog: the permutation (stage
    445) is ~5 % of the frame, chain building (447) ~2 %. The remaining lever is moving
    smaller things: sorting indices, or keeping matrices out of the command.
  - **Scenario 64** is the heaviest track seen: ~4600 batches, ~100 ms frames. There the
    render thread is busy too (`drawlist` 20.5, `commands` 25 ms per frame).
  - **Draw order by index (2 Dec).** The frame keeps its commands where they were captured;
    `AttachSolidPolys`/`AttachAlphaPolys` order 32-bit indices (`EcstasyFrame::DrawOrder`).
    Hosts whose renderer is the shared draw list (PS3, Vita: `ConsumesDrawOrder`) read
    the commands through that order, with a prefetch two commands ahead; for every other
    consumer `Seal` moves the commands into draw order once (one move per command, where
    the old code moved each solid command about twice and each alpha one four times).
    Verified on x64 headless against a copy of the old ordering, every sealed frame: 123 M
    commands in both modes, no difference. PS3 run 53 (scenario 24, ~2600 commands, same
    race, `rsx_debug.txt` `M` = move at Seal): frames 54-58 ms with the index order,
    69-80 ms with `M`. `M` costs `seal` 4.7 ms, and the slower frames run more fixed-rate
    simulation steps (collide, sound, ... all rise); the index order costs the draw list
    nothing measurable (8.3 ms both). `AttachSolidPolys` is now ~2 ms (`sol_*` sections:
    scan 0.6, chains 1.0, order 0.2, rest 0.3). Same build: texture lookups resolved once
    per binding and `RenderModel` call (x64: 0.62 instead of 1.19 lookups per strip) and
    the early exit in the scalar `ecstasyClassifyBounds` (PPU path). Scenery on scenario 24:
    9 ms, of which tree walk/LOD (4101) ~29 %, strip capture (4104) ~35 %.
    Gotcha: the PPU maps RSX local memory uncached, and a misaligned 8-byte store there
    (GCC inlines small `memcpy`s at the 44-byte vertex stride as `std`) kills the thread.
    Write RSX memory only through libc `memcpy` from a cached staging buffer.
  - **Render critical path (2 Dec).** Run 53's watchdog samples, taken while the game thread
    waits in `SubmitFrame`: per-command batch state (1100) 27 %, `PrepareResidents` (1004)
    17 %, CPU-lit strips (1101/1102) ~20 %. Changes:
    (a) Resident strips share their transform (same target and matrix) and lighting (same
    light context, material and flags): `ResidentStrip` holds indices into
    `DrawListBuilder::ResidentTransforms`/`ResidentLightings` instead of ~350 bytes of its
    own. Headless demo: about 96 transforms and 25 lightings for 756 residents a frame.
    `HP2_RESIDENT_CHECK` now also builds each frame without sharing
    (`DrawListOptions::unsharedResidentState`, PS3 flag `H`): 1,192 frames, identical bytes.
    (b) Where a strip's resident copy is lives in the strip (`Strip::residency`: generation,
    revision, index range); a copy of a strip starts without one. The builder reports the
    strips already resident, so `PrepareResidents` touches only the new ones (it did two
    hash lookups per resident batch). Appending a strip no longer waits for the GPU; only a
    cache reset does (the frame still on the RSX never reads unused memory).
    (c) The specular pass (`SolidSpecularStrip`, the base strip again with a falloff texture)
    is resident too; it was most of the CPU-lit strips. Headless check: 22.1 M vertices
    (13.1 M specular), 314 differ by one 1/128 step, none more (as before).
    (d) `ecstasyClassifyBounds` has a VMX path on the PPU (PS3 flags: `V` scalar, `v` both,
    counting disagreements in `rsx.stats`). Same lanes, order and rounding as the SSE path:
    `vec_madd` with a -0.0 addend as the multiply. qemu-ppc64 test against the scalar code
    (extracted from the source): 3 M random boxes, unaligned data, 0 differences.
    PS3 run 54 (the menus picked scenario 16 this time, so compare phases, not runs):
    CPU-lit vertices 0 (from 2,200-3,600); `PrepareResidents` 3-4 % of the render samples
    (from 17 %); `v` ran 6.4 M bounds tests on the console with 0 disagreements; `scenery`
    9.2-10.0 ms with VMX against 11.8 ms with `V`; `drawlist` build 6.5-6.7 ms shared against
    7.8 ms with `H` (653 transforms and 52 lightings a frame, against 2,634 and 797). About 660
    of the ~2,640 resident draws directly follow a draw of the next indices with no command in
    between (`resident_mergeable`). Frames stayed 59-64 ms because this track is GPU-bound:
    the render thread waits 23-37 ms a frame for the RSX (`gpu_wait_ms`), and pass 0's solid
    draws take 36.8 ms for 1,243 draws (14.4 ms for 1,345 on scenario 24, similar triangle
    counts). RSX textures are level 0 only, in linear (pitch) layout; the PC path uploads the
    authored mip chain (`DecodeTextureUpload`).
  - **Texture mip levels on the RSX (2 Dec, run 55).** Textures are
    uploaded with their authored mip chain (descriptor 0x6E), swizzled (the RSX samples mips
    only from swizzled textures), and the fragment program picks the level with the GS rule
    the PC shader uses, `LOD = (log2(1/|Q|) << L) + K`, through `tex2Dlod` (TXL): the vertex
    program passes the draw's coefficients (`uLod`, from `DrawBatch::lodScale/lodK/
    textureQScale`, `DrawListOptions::textureLod`) and the pixel's clip w. GS MMIN maps to
    the GCM filters of the same names. rsx_debug `P` keeps the old upload (level 0, linear;
    switching drops every texture), `W` is now a level-of-detail view (red magnified, cyan
    up to level 6). The fragment program has 9 registers (10 before) and 4 more instruction
    slots. Swizzle tables checked against the masked-increment walk for all 144
    power-of-two sizes. Headless audit (`HP2_LOD_CHECK=1`, demo race): only solid strips
    reach levels above 0 (about half their vertices, LOD 1-3), and 2-29 % of their vertices
    use textures that have mips; world strips (K 0), reflection, specular and particles
    always magnify, as on the PS2. So most of any GPU saving has to come from the swizzled
    layout. PS3 run 55 (scenario 64 again, the car held on the start line; phases `-`, `P`,
    `-`, `w`, `-` of three 300-frame windows): every phase's screenshot matches `P`, `W`
    shows the road and cars magnified and distant trees and sky at levels 1-6, and no
    texture failed (`rsx.mip_failed`). GPU time of the first 2,000 draws of a timed frame
    (the stamp limit; pass 0's solid draws), mean of 7 frames: 28.3 ms swizzled with mips in
    all three `-` phases, 29.7 ms with `P`, 27.8 ms with `w` (white textures). Texture
    fetches now cost about 0.5 ms of it, against 1.9 ms in linear layout. The same ~154
    textures take 18.9 MB (63 with mips) against 16.1 MB linear (+18 %); re-uploading all of
    them took as long in both layouts. Frame time did not move: 80.4 ms against 80.7 ms.
  - **Where scenario 64's frame goes (run 55).** Between windows `gpu_wait_ms` ranged from
    0.2 to 41 ms a frame while frames stayed at 70-88 ms (apart from re-uploads and
    screenshots), with no relation between the two (70.4 ms at 40.9 ms of wait, 87.3 ms at
    0.3 ms): the render thread waits for the RSX mostly after it has handed the frame back,
    during the game thread's next frame, so that wait alone does not make a frame GPU-bound
    (run 54's reading). The PPU sets the frame time. Game thread (watchdog stages, race
    only): world views (408) 26 %, waiting in `SubmitFrame` (50) 24 %, simulation (10) 15 %,
    cars and the environment map 8 % (listed as 446: `AttachSolidPolys` leaves that marker
    for the code after it), sound (23) 4 %. While it waits, the render thread is in
    per-command state (1100) 25 %, `PrepareResidents` (1004) 15 %, the scans before the
    draw-list build (1001: offscreen targets, and `CommandCost`, which follows every
    command's strip pointer) 13 %, texture lookups (2000xx) 10 %, resident transforms (1111)
    10 %, the previous frame's commands (3000xx) 8 %. `collide` grows from 4.8 to 9.8 ms a
    frame during the run while the player's car stands still (run 54: 4.3 to 6.5 ms).
  - Tools: `tools/ps3/console.py` (upload/select/press/shot/log/cleanup); `shot OUT FLAGS`
    renders one audited frame with rsx_debug-style flags (`u` untextured, `d` no depth test,
    `w` white textures, `f` no fog).

## Order of work

Vita first, PS3 second. The Vita is little-endian and its SDK has a current GCC, so it isolates
the platform and renderer work. The PS3 then adds the two hard problems on top of a working
console build: big-endian data handling and the tighter main-memory budget.

## Phase 0 - Baseline (done)

- Repository on upstream history, upstream remote kept for merging fixes.
- Unmodified Windows build and smoke run against the USA ISO.

## Phase 1 - Portable core (on Windows, every step verifiable against the PC build)

1. **CMake as the single build.** Ninja + MSVC/Clang on Windows; the same lists drive the console
   toolchains. Add `HP2_TARGET` = `windows` | `vita` | `ps3`.
2. **Compile probe with the console compilers.** Build `NFSHP2Core` and `NFSHP2Engine` with
   VitaSDK GCC (no host, no renderer) and record every failure. This produces the real
   porting-surface list instead of an estimate.
3. **Host layer split.** Move Win32-only code out of shared files into `src/host/windows/`:
   session log and crash reporter, monitor enumeration, launcher, XAudio2/XAPO driver,
   SDL2 input, memory-card file store, Win32 calls in `Config.cpp`, `bDebug.cpp`,
   `replayscreen.cpp`. Shared code talks to small interfaces: files, clock, threads, audio
   output, pad input, save storage, fatal error.
4. **Renderer split.** Cut `ecstasye.cpp` into engine-side frame building (shared) and
   `src/render/vulkan/`. Extract the API-neutral parts of the Vulkan device (geometry and
   index caches, draw batching, texture decode, fog and depth planning) into `src/render/common/`
   behind an abstract `EcstasyDevice` so the console backends reuse them.
5. **Console-class reference renderer on PC.** A second desktop backend restricted to what both
   consoles can do: one vertex format, a handful of shader permutations, no MSAA resolve tricks,
   no descriptor indexing, no multi-draw-indirect, 16-bit indices, fixed texture formats.
   Its job is to prove picture parity with the Vulkan backend under console limits before any
   console hardware is involved.
6. **Memory diet.** Instrument allocations by owner, then cut to budget: decode textures to
   native compressed/paletted GPU formats instead of RGBA8, stream the jukebox and movies,
   bound the resident geometry caches, remove PC-only caches and the async log buffers.
   Exit criterion: frontend and the heaviest track within 160 MB main at 960x544.
7. **Regression harness.** Use the game's own demo replays for deterministic runs, with
   `ReadColorTarget` frame captures compared between backends.

## Phase 2 - PS Vita

1. Toolchain: VitaSDK, Vita3K for iteration, real hardware for sign-off.
2. Host: `src/host/vita/` - SceCtrl (front touch for menus optional), SceAudioOut mixer thread,
   file I/O from `ux0:data/nfshp2/`, saves, power and suspend handling, 3 usable cores for
   game / render-prepare / audio.
3. Renderer: `src/render/gxm/` - native GXM backend, 960x544, shaders written in Cg for the
   Vita shader compiler, textures in paletted and DXT/PVRT formats, depth 24/stencil 8.
4. Data: installer tool that takes the user's ISO on PC and writes the reduced data set
   (movies and unused languages optional) for copying to the memory card.
5. Performance target: locked 30 fps in race at native resolution, 60 fps in menus.
6. Package as VPK with LiveArea assets made for this port (no EA artwork).

## Phase 3 - PS3

1. Toolchain: ps3toolchain + PSL1GHT, RPCS3 for iteration, real hardware for sign-off.
2. **Big-endian audit.** Every `reinterpret_cast`, `memcpy` into typed structs, union, bitfield
   and file-backed struct in shared code is reviewed; all disc data goes through explicit
   little-endian readers. Audio samples, movie codec, save files and texture pixel words are
   the known hot spots. Saves stay little-endian on disk so they are portable between ports.
3. Host: `src/host/ps3/` - pad, audio port, HDD game-data directory, XMB callbacks
   (quit, system menu), save utility, SPU not required for first playable.
4. Renderer: `src/render/rsx/` - GCM command buffer backend, 1280x720, vertex and fragment
   programs, DXT textures in video memory, swizzled where it pays.
5. Memory: main budget is the tightest here; push textures and geometry into RSX memory.
6. Performance target: locked 30 fps in race at 720p, stretch 60 fps.
7. Package as PKG with data on the internal HDD.

## Phase 4 - Finish

- PC-only features removed from console builds (launcher, keyboard binding screens, PC
  graphics options); the original PS2 option screens return.
- Split-screen, replays, memory-card flows, all languages and both disc regions verified.
- Soak tests, load-time work, final packaging and install documentation.

## Standing risks

- **Upstream fidelity.** The base is two weeks old and unproven; gameplay bugs found on the way
  are fixed here and offered upstream.
- **PS3 compiler (confirmed blocker for Phase 3).** The engine is C++17 with exceptions in
  about 100 files and `std::filesystem` in 16; the available `ppu-gcc` 4.5.2 cannot compile it,
  and rewriting 160k lines down to C++98 is not realistic. Phase 3 therefore starts with
  building a modern `powerpc64-ps3-elf` GCC (with C++, exceptions and threads over PSL1GHT's
  patched newlib) and proving it with a C++17 test program on the console. That build needs a
  Linux environment (WSL) or a native MSYS2 build. If no modern compiler can be made to work,
  the PS3 port of this code base is not feasible and the PS3 decision is reopened.
- **Vita CPU.** One Cortex-A9 core must carry the simulation. Profiling starts as soon as
  the Vita build boots.
- **Shared menu code.** Upstream's PC menu additions partly come from another project with a
  restrictive license. Console builds do not use those screens.
- **`Extras/Restored`.** Game-derived asset files shipped by upstream; not part of console packages.
