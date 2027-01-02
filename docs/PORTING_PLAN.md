# PS3 and PS Vita porting plan

Base: `Romalu86/NFSHP2_NativePS2Port` at `808f638` (GPL-3.0), tracked as the `upstream` remote.
This port is therefore GPL-3.0 and is built only with the open SDKs (VitaSDK, PSL1GHT).
Game data is never committed; `_references/` is excluded locally.

## Targets

| | PS Vita | PS3 |
|---|---|---|
| Output resolution | 960x544 native | 1920x1080 native, falling back to 720p and then 480p only where the display does not offer the mode (owner decisions, 3 and 6 Dec 2026). Every PS3 test and benchmark runs at 1080p; nothing forces a lower mode. Frame rate is traded through Options > Display > Graphics (Quality / Performance), never through the resolution |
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
    (Those render-thread shares are unreliable: see run 57's marker fix below.)
  - **Faster draw-list build (2 Dec, run 56).** The builder splits the commands between its
    two threads by count (the per-command cost estimate followed every strip pointer),
    prefetches the next command's strip and texture, keeps each range's raster set-up while
    the target stays the same, converts bytes to floats through tables, and collects the fog
    palettes while it builds; the RSX side looks each texture up once a frame and checks the
    fragment ucode every 300 frames. `rsx_debug` `O` keeps the previous paths; the headless
    check (`HP2_BUILD_CHECK=1`) found no difference between the two in 1,155 frames. Run 56
    (scenario 44, `-`/`O`): `build_ms` 6.5 → 4.5, `upload_ms` 2.1 → 1.8, the game thread's
    `SubmitFrame` share 36 → 32 %, frames 53.4 → 52.0 ms.
  - **Encoder (2 Dec, run 57).** Each pass draws from its own list of batch indices (every
    pass scanned all ~2,700 batches), the next batches are prefetched, the debug-flag test
    is a size check when no flags are set, and the command buffer is flushed every 64
    draws so the RSX starts on the frame while the rest is encoded (the geometry, residents
    and textures are all written before the first command). `rsx_debug` `E` keeps the
    previous encoder. Run 57 (scenario 13, `-`/`E`): the render thread waits 2.1 ms less
    for the RSX (`gpu_wait_ms` 45.1 → 43.0) and encodes 1.5 ms faster; the frames stay at
    66.7 ms in both, and the time saved goes to waiting for the flip.
  - **Frames are whole vertical blanks (runs 56-57).** Flips are `GCM_FLIP_VSYNC` with two
    colour buffers: the RSX waits for each flip (`gcmSetWaitFlip`) and `Flip` waits on the
    PPU for the previous one. A frame therefore takes a whole number of 16.7 ms periods:
    50 ms on scenario 44, 66.7 ms on scenario 13 (both A/B phases of run 57), 66.7-83.3 ms
    on scenario 64. A saving shows in the frame time only when it brings the frame under the
    next multiple; measure the parts. On scenario 13 the game thread needs about 58 ms (51 ms
    of its own work, 6.5 ms waiting for the draw-list build and upload) and the RSX about 50 ms
    (45 ms in the first ~2,000 of ~2,700 draws, 39 ms of it the screen's solid draws), so
    both have to drop under 50 ms for 20 fps.
  - **Three colour buffers, no wait for the blank (runs 62-63).** `Flip` now has the RSX
    wait for the previous flip just before it queues this one (`gcmSetWaitFlip`, then
    `gcmSetFlip`) and nothing waits after it: with three colour buffers the next frame
    draws into the one that is neither shown nor waiting, so at most one flip waits and a
    frame is shown at the first blank after it is finished instead of holding up the frame
    after it. Frame times are no longer whole blanks. `rsx_debug` `D` brings back the
    previous discipline for A/B tests (a change of discipline first lets every queued flip
    complete). `rsx.stats` counts the flips carried out (`shown=`, from the GCM flip
    handler) and the vertical blanks (`vblanks=`) of each period. Run 63 (scenario 64, race
    paused, so every frame draws the same scene, the RSX 18.1 ms a frame either way): 19.4
    ms a frame (258 frames shown in 300 blanks) against 33.4 ms with `D`, exactly two
    blanks a frame; the render thread waited 6.5 ms a frame for the RSX against 12.4 ms,
    and spent 13.3 ms in `SubmitFrame` against 28.3 ms. Run 62 (scenario 13, autopilot):
    the render thread's samples in the flip (1006) fell from 7 % to under 1 %.
    This stands in for overlapping the game thread with the draw-list build. The build
    borrows the game's objects (views, polygons, models, strips, textures, targets) until
    the frame retires, so the game thread cannot start the next tick during the build
    without copying them first, and the build already keeps both PPU hardware threads busy.
    The build before retirement is about 5 ms a frame; the blank the old discipline added
    to every frame was up to 16.7 ms.
  - **Render-thread marker (run 57).** The render thread had shared the watchdog's stage
    detail with the game thread, whose own details (`AttachSolidPolys`, flailer layers)
    overwrote it whenever the render thread waited without marking: run 56 showed a "7" for
    25 % of the wait. It now has its own (`HP2_RENDER_DETAIL`). With it, run 57's
    `SubmitFrame` wait is the previous frame's flip (1006) 35 %, its commands (3000xx) 18 %,
    per-command state (1100) 12 %, resident transforms (1111) 8 %, texture lookups (2000xx)
    5 %, the frame's release (1010) 5 %, the RSX wait (1011) 3 %.
  - **Why `collide` grows (runs 57-58).** Not the knocked objects (up to 11, asleep, 0.1 ms
    a frame) and not contacts. Run 58 (scenario 13, player on the start line) counted the
    cars per movement mode: the player's physics car costs a flat 1.4 ms a frame (about
    0.35 ms a step), while traffic cars (mode 2) turn into mellow movers (4) when they avoid,
    yield to or hit another car: traffic movers 6 → 0, mellow movers 3 → 9, and the other
    cars' movers grow from 2.0 to 3.6 ms a frame (roughly 30 µs a step for a traffic mover,
    80 µs for a mellow one).
    Only the traffic scheduler turns them back, when it teleports a car the players cannot
    see (`trafficSchedulerTryTeleportCar`), which it cannot do around a car that never
    leaves the start line. The growth comes from the test set-up, not from a port fault;
    the per-car cost on the PPU is real.
  - **Where the RSX's time goes (runs 59-60, scenario 34).** The RSX takes 28.8 ms a frame,
    22.6 ms of it in the screen's solid draws. Without textures (`u`), with white textures
    (`w`), without fog (`f`) or without blending (`b`) it stays at 28-29 ms; with no draws at
    all (`x`) it takes 6.3 ms. With every draw's scissor cut to 8x8 pixels (`k`: the vertex
    work and the state changes stay) it takes 7.1 ms, and with a fragment program that only
    multiplies the texture by the colour (`q`, `hp2_lean_f.fcg`, 8 instructions) 12.3 ms.
    The vertex program, the state changes and the texture reads are cheap. About 16 ms a
    frame is the arithmetic of `hp2_f.fcg` (71 instructions, 7 registers), which computes
    every texture function, both alpha tests, the Select Car premultiply and both bring-up
    views for every pixel and keeps one of them by lerps. With `q` the frames drop from about
    40 ms to 23.8 ms.
  - **Fragment program per draw (run 61).** Draws with texture function 0 (modulate),
    textured, without the premultiply or a bring-up view use `hp2_mod0/1/2_f.fcg` (by alpha
    test; one source, `hp2_mod_f.cgh`): 16, 19 and 23 instructions, 3 registers, the same
    level of detail and the same result, since for these modes every selection in
    `hp2_f.fcg` keeps its first operand. The others keep `hp2_f.fcg`. The encoder loads a
    program only when it changes; `rsx_debug` `G` draws everything with `hp2_f.fcg`.
    `rsx.stats` counts the draws per program (`fragment_draws=mod0/mod1/mod2/general`) and
    the commonest modes left to `hp2_f.fcg` (`general_modes=`, texture function * 1000 +
    alpha test * 100 + untextured * 10 + premultiply/view). On scenario 64 every draw
    qualifies: about 1,200 with no alpha test, 1,300-2,800 with alpha test 2, one or two with
    alpha test 1 and none left to `hp2_f.fcg`. Run 61 (scenario 64, autopilot; phases `-`,
    `G`, `-`, `G`, `-`): the timed part of a frame (the first 2,000 stamps) took the RSX
    12.6-16.3 ms against 25.0-31.8 ms with `G`, the screen's solid draws 8.2-11.1 ms against
    19.5-22.6 ms; the render thread waited 0.4-12.9 ms a frame for the RSX against 15-35 ms,
    and frames took 46-59 ms against 65-93 ms (different stretches of the track in each
    phase). Screenshots in both modes look alike (alpha-tested foliage, sky, signs, HUD).
  - **Whole-frame GPU time (run 62).** The last timing slot is kept for the frame's end, so
    `rsx.gputime` `total_ms` covers the whole frame even when it has more stamps than the
    2,000 slots; what follows the last stamp that fitted is charged to `rest`. Scenario 13
    while driving: 20-34 ms a frame (run 57, car on the start line, old programs: about
    50 ms).
  - **Z-cull (run 63).** The RSX skips shading hidden pixels only through Z-cull, which had
    never been set up. Region 0 now covers the screen's depth buffer (`gcmBindZcull`, less
    than, allocated on 4 KB and whole 64-row blocks) and the screen's pass (pass 0) uses it:
    from a depth clear at the pass start, since the offscreen passes drawn before it may
    leave other Z-cull data, and switched off for the rest of the pass at the first draw that
    writes depth without testing it (`rsx.stats` `zcull=frames/breaks`; no such draw in run
    63). Run 63 had it behind `rsx_debug` `Z` with the race paused on scenario 64: frames
    with and without it are pixel-identical; the RSX took 16.2 ms a frame against 18.1 ms
    (the saving is in the draws after the first 2,000 stamps, `rest` 7.1 against 9.0 ms;
    the first 2,000 took 9.2 ms either way); the render thread waited 1.0 ms a frame for it
    against 6.5 ms; frames took 18.1 against 19.4 ms. It is now on by default; `rsx_debug`
    `z` switches it off. Run 64 (scenario 11, autopilot, on by default): Z-cull stayed on through every
    frame of the screen pass in the `-` phases (no break), and screenshots taken with it on
    after 40 s and after six minutes of racing show every surface. While driving, the RSX
    time follows the scenery more than Z-cull (16.6, 19.1 and 32.4 ms a frame in the
    stretches with it, 20.5 and 36.4 ms in those between without it), and the game thread
    set the pace there (frames 54-99 ms, the render thread hardly waiting for the RSX).
  - **Autopilot for measurements.** With the player's car on the start line a test sees a
    still camera and traffic that turns into mellow movers (runs 57-58). The test switch
    `hp2::testAutopilot` (`NativeProfile.hpp`) gives the player's car to the AI at the
    green light, the same `carDriverChange` takeover the game makes at the finish line
    (`raceFrameFinishParticipant`); a car whose AI driver cannot be built keeps its human
    driver. The hosts set it: `HP2_AUTOPILOT` (PC), `USRDIR/autopilot.txt` (PS3, checked
    every 30 frames; `console.py cleanup` removes it). `gameplay.status` logs car 0's
    driver kind (`driver=`: 1 human, 2 AI, 3 traffic). `finish SECONDS` in that file (PC:
    `HP2_FINISH_AFTER`) also finishes player one that long after the green light, to test
    leaving a race many times over. Runs 61-62: the AI took over at the
    green light and drove the whole test (about one and a half laps of scenario 64 in six
    minutes, 30-68 on the speedometer, the race still running at the end). A moving camera
    makes A/B phases see different stretches of track: the load can double from one
    stretch to the next (smoke `fx_draw` up to 19 ms a frame, collisions, cars), so for a
    change of a few milliseconds the car on the start line, or a paused race, gives the
    steadier comparison. The tests' menu path (Start, Start, Cross, Cross from the title,
    then Cross until the race runs) always lands in a Cops On race, on a track the game
    picks at random (13, 14, 16, 24, 33, 34 and 64 so far); the AI finishes scenario 13's two
    laps in about 5.5 minutes. Start pauses the race and resumes it, so A/B phases and
    screenshots can see one still scene. The AI can also stall the player's car for good
    (run 63 on scenario 64: stopped at one spot for the last six minutes, wheels turning,
    the RSX at 58 ms a frame; headless scenario 16 too), and such a race never ends. Run 64
    (scenario 11) stalled at lap 2 of 2, in first place, under a bridge in the dust of its
    own wheels, still creeping at 0.1-0.4 m/s with a police car alongside. The RSX then
    took 135-200 ms a frame, nearly all of it after the 2,000 timed stamps, where the
    blended particles are drawn (in the mirror, one to three particle draws cost 1.6-3.3
    ms), and at 4-7 frames a second the game missed the Start press meant to pause it.
    Next for long tests: a stall recovery for the autopilot (the AI's own one does not free
    the player's car), and `race.py` checking that a press took effect. Blended particles
    filling the screen are also the next RSX cost to look at.
  - **Open: post-race highlights of a Cops On race stopped the game (run 62).** At the
    finish of scenario 13 the first highlight's snapshot restore failed: `session.fatal
    Replay participant restore failed: CopManager snapshot cannot reconstruct its original
    pursuit pool cursor=1013 section=RaceCoordinator/World/tCopManager`, and the game quit
    to the XMB. `BeginRaceHighlights` restores that snapshot at once, inside the message
    that sets the race state to post-race (7); the CopManager section deletes every pursuit
    and rebuilds the saved ones with no target (their own sections restore the targets).
    In state 7 a rebuilt pursuit starts in phase 0 (phase 3, which calls the supervisor,
    only in the AI demo, state 8), so the rebuild can fail only through the pool or the
    owners: an id out of range or still in use, no free slot (a delete whose release or
    barricade disposal fails returns before it frees the slot), a missing binding, or the
    barricade allocation. The error now names the pursuit id and the result
    (`pursuitManagerAllocateGroup`). Five headless x64 races (virtual clock, autopilot;
    scenarios 33 three times, 24 and 34) restored their highlights again and again without
    an error, so either the PS3 differs or scenario 13 does; the tests' menu path has not
    drawn scenario 13 on x64 yet.
  - **Owner's test after run 64.** Pad and save-popup fixes confirmed; one single race was
    playable but well under 30 frames a second, 3D models had jagged edges, tyre smoke took
    the frame rate below single digits, and the HUD's FPS read `--`.
  - **FPS HUD (run 65).** The HUD shows the presented-frame rate from the host's render
    statistics; the PS3 host never reported presented frames, so it showed `--`. It now
    reports each queued flip (`ReadRenderStatistics`: submitted frame, presentation target,
    flip accepted). Run 65's screenshots show "FPS: 51" paused (`render.timing_window
    hud_fps=50.6`), run 66's "FPS: 43" racing and "FPS: 60" paused.
  - **GPU timing by runs (run 65).** A timed frame (every 150th; `rsx_debug` `g`: every
    15th, for effects that last a few seconds) now stamps once per run of draws of one
    category (pass, draw kind, blended or not) instead of once per draw, so no frame runs
    out of the 2,000 slots: a paused frame takes about 600 stamps, a race frame 670-900.
    `rsx.gpucost` lists `category=ms/draws`; `rsx.gputime` adds `particle_quads`,
    `particle_kpixels` (the area the particle quads cover on screen, clipped to the
    scissor) and `particle_offcentre=quads/kpixels` (quads whose centre is off screen).
    Paused races draw no particles, so smoke is measured while racing. `race.py` holds pad
    buttons through `USRDIR/test_hold.txt` (`^r2_circle`; `console.py cleanup` removes it),
    pauses (`!!pause`), restarts the race from the pause menu (`!!restart`), and sets flags
    and waits until the game applied them (`=FLAGS`).
  - **Particle fragment programs (runs 65-66).** The draw list builds every particle quad
    in clip space with w = 1 and q = 1, so its level of detail is the draw's K and its
    inputs need no perspective correction. `hp2_part0/1/2_f.fcg` (one source,
    `hp2_part_f.cgh`) draw particle batches in 6/9/9 instructions and one register instead
    of the 16/19/19 of `hp2_mod*_f.fcg`, which now also test alpha 2 as `a < 49/128`
    (exactly `floor(a*128) <= 48`, four instructions fewer). `rsx.stats` counts
    `particle_draws`; `rsx_debug` `p` draws particles with the `hp2_mod*` programs. Run 66
    (race-start smoke, tiled targets): 0.37-0.48 ns per covered pixel against 0.84 with `p`;
    with the 71-instruction `hp2_f.fcg` 4.2 ns.
  - **Particle centre cull (run 65).** PAL drops a particle whose centre is off screen; the
    native views kept such a quad while any of it overlapped the screen, which can put
    huge quads of nearby dust across the whole screen. The PS3 now culls on the centre as
    PAL does (`nativeParticleCenterCull`); `rsx_debug` `c` keeps them (the PC behaviour).
    Run 65 with `c`, stalled in its own dust: one frame drew 807 quads over 70 million
    pixels (76 screens) in 126 ms. Run 66's race-start smoke had no off-centre quads.
  - **Tiled render targets (run 66).** The colour and depth buffers were linear; they are
    now tile regions (PSL1GHT's `rsxtest_tile` recipe: `gcmSetTileInfo`/`gcmBindTile`,
    pitch from `gcmGetTiledPitchSize`, 64 KB boundaries and sizes, 32-row heights; colour
    in bank 0, depth in bank 2, both uncompressed because the fog program reads the depth
    bytes as a texture). The RSX's blocks of pixels then fall in fewer DRAM pages; every
    reader (display, fog, screenshots) still sees a linear buffer. On scenario 31 at the
    start line, run 65 (linear) against run 66 (tiled): GPU time per frame 18.2 against
    12.2 ms racing and 19.3 against 12.4 ms paused (the paused race now shows every vertical
    blank, 60 frames a second); the screen's solid draws 10.6 against 7.5 ms, the fog pass
    2.1 against 1.1 ms, specular 1.3 against 0.7 ms, and blended particles 1.2-1.8 against
    0.37-0.48 ns per covered pixel. Screenshots show no corruption. `rsx_debug` `N` unbinds
    the tiles, also while the game runs (the GPU idle first; the frame shown then may be
    scrambled once). (Run 66 used `T` for this, which already meant decal texturing: its
    `T` phases drew every draw with `hp2_f.fcg` and measure nothing about tiles.)
  - **Audio mixing cost (run 66).** `profile.ms` `audio_pump` is the game thread's audio
    pump (stream decode and request queue), `audio.mix` `mix_ms_per_s` the output thread's
    mixing time per second of output: 87-293 ms racing, 9-29% of one PPU thread, about
    400 ns per voice and output frame. Its hot loop converted between integers and floats
    for every sample and position (on the PPU each conversion goes through memory: a
    load-hit-store stall) and divided once per frame. Now: 16-bit samples become floats
    through two 256-entry tables (exact), the source position's integer part is tracked
    by comparisons, the gain ramp multiplies by the exact 1/16, each buffer's layout is
    read once, and the per-frame fetch is inlined so its values stay in registers (checked
    in the PPU assembly). A harness that compiles the old and the new mixer side by side
    (x64, with and without fused multiply-add) found them bit-identical over 3,000 random
    voices and 11 million frames, including every 16-bit value, loops, odd block sizes,
    silent and held voices and pitch steps up to 1024.
  - **A whole race, AI driving (run 67).** Scenario 33, 14 drivers, `--autopilot` from the
    green light: 300-frame windows ran at 50-55 frames a second in quiet stretches and 9
    in the busiest (dust and tyre smoke among several cars), where the game thread took
    92-110 ms a frame (`render.timing_window cpu_update_only_ms` 34-41, `cpu_capture_ms`
    53-70) and the RSX 14-30 ms. The busiest window's `profile.ms` (milliseconds per frame,
    every thread): particle projection (`fx_draw`) 26.6, cars 16.1, render commands 12.6,
    `audio_pump` 9.0, the render thread's rest of the frame (`submit`) 8.3, particle
    simulation (`fx_sim`) 7.3, capture 6.3, scenery 5.3, draw list 5.2, surface effects
    3.5. So the frame rate the owner saw is the CPU's, not the fill rate's. Mixer
    (rewritten): `mix_ms_per_s` 114-206 with 16-33 voices. Paused: 60 frames a second;
    GPU 10.8 ms tiled against 12.8 ms with `N`.
  - **Catch-up captures (run 68).** In the tyre-smoke collapse the game ran up to five
    logical steps a presented frame (`profile.counts` `steps` and `captures`, new), and each
    step was followed by a whole scene capture that the main loop then cancelled
    (`InvalidatePreparedScene`) because another step was due: particle projection, every
    car's model and the scenery, up to four times a frame for nothing. Run 68 (scenario 11):
    in its slowest 5-second windows (32-53 frames, 6-11 a second) `cpu_capture_ms` was
    57-87 a frame against `cpu_update_only_ms` 28-46. A capture that will be superseded
    now keeps only what changes state: the scenery was already skipped
    (`emitSceneryGeometry`, renamed `emitGeometry`), and now particle projection and the
    cars' appearance pass are too; `DamageAbove` still runs for every car the views would
    draw, in the same order. Paused, run 68 was GPU-bound: 32 ms a frame (solid draws 18.3,
    blended particles 5.5 over 13.7 million pixels); racing, 13.9 ms on average.
  - **Run 69.** Scenario 41 (the quick race picks a random track, so runs 68 and 69 are
    not the same race): the slowest 300-frame window ran at 16 frames a second (2,831
    particles, four steps a frame). `rsx_debug` `j` (the scene jobs on the calling thread)
    made no clear difference.
  - **Test switches.** The quick race draws its track and car from the shared random state,
    which is seeded from the clock at start-up, so every test raced something else.
    `HP2_RACE_SEED` (PC) or `USRDIR/race_seed.txt` (PS3; `race.py --seed=N`) reseeds it
    when the quick race starts; seed 20261202 picks scenario 11 with car 37 on both.
    `HP2_TEST_NO_GEOMETRY` (headless) makes
    every capture in a race session take the superseded path: with seed 20261202 a normal
    run and such a run wrote the same 1,881 state lines (the whole race), so the skip
    changes no game state. `rsx_debug` `y` gives superseded captures their full work back
    (the behaviour before run 69), for A/B runs.
  - **FXAA (PS3).** The 3D image had no anti-aliasing (the owner: jagged edges). The PC
    renderer's FXAA (`filterFxaa`) is now an RSX fragment program, `hp2_fxaa_f.fcg`,
    written without branches or comparisons (cgcomp's limits): the luma of the pixel and
    its four diagonal neighbours; pixels whose spread is below max(1/32, an eighth of the
    brightest) stay as they are, the others take two or four samples along the edge. The
    display marks where its 3D image ends and the HUD begins
    (`EcstasyFrame::MarkOverlayStart`, after `DisplayBlendPrevious`; `Seal` flags the
    later commands `overlay`, which the draw list keeps as batch state). On such frames the
    screen pass draws into a scene image laid out like a display buffer (its own tile
    region); at the first overlay batch, or at the end of the pass, one screen triangle
    filters it into the display buffer, and the mirror, HUD and menus draw on that, sharp.
    `rsx_debug` `e` turns it off; `rsx.stats fxaa=` counts the filtered frames and
    `rsx.gpucost` has its own `fxaa` line. Run 70: every frame filtered, 2.7-2.8 ms of GPU
    time at 1280x720; racing, the GPU took 16.0 ms a frame on average (27.6 at most) while
    the CPU took 31.5, so the filter costs no frame rate there. Paused screenshots with and
    without `e` show the stair steps on 3D edges smoothed and the menu text unchanged.
  - **A/B on one race (run 70).** Seed 20261202, AI driving, 140 s from the green light,
    then Restart Race and 140 s with `y`. Without `y`: 31.7 frames a second, the slowest
    5-second window 19.6, none below 15, and 60.2 logical steps a second (real time). With
    `y`: 12.5 frames a second, the slowest window 6.8, 23 of 28 windows below 15, and 49.2
    steps a second (the game in slow motion). The FPS counter showed 17 at the end of the
    first race. Without `y` the game thread's sections took 25.8 ms a frame and the render
    thread's 14.3 (`profile.ms`, race means); the game thread also waits in `SubmitFrame`
    while the render thread builds the draw list and uploads (`rsx.stats` `build_ms` 4.5
    and `upload_ms` 1.6 a frame).
  - **Audio output buffer (run 71), no gain, reverted.** `audio.mix` in run 70:
    `mix_ms_per_s` 92-215 racing, and 10 with no voice at all (paused), about 53 us for a
    256-frame block that only clears and clamps. The idea was that the port's own buffer
    made each access slow. Run 71 mixed in cached memory and copied each finished block to
    the port with 16-byte stores, with `rsx_debug` `m` for the old mix, on seed 20261202.
    The copy cost 0.45 ms a second, but the mix did not get cheaper: 80-172 ms a second
    racing (4.0-7.5 per voice) against 103-169 (3.7-7.5 per voice) with `m` in the same run
    and 93-215 (4.9-8.0) in run 70. The cost is in the voices' own work, about 6 ms a
    second per voice (on the order of 400 cycles per voice and output frame, on a shared
    core), so the change and `m` are gone again. The mixer already avoids conversions
    through memory (sample lookup tables, the cursor in registers); what remains is a
    serial chain of dependent floating-point steps per frame on an in-order core.
    - Run 71's race differed from run 70's from the start (the AI cars' first difference
      at world loop 600, on the grid): a seeded PS3 race is the same event, not the same
      race. Comparisons therefore stay inside one run, or use costs per unit of work: the
      render thread's batch loop cost 3.3 us a drawn batch in both runs (2,790 batches a
      frame, 9.1 ms a frame).
  - **Batch loop, flag checks and the audio lock (run 72).** Changes: the audio device lock
    is a firmware lightweight mutex (`sys_lwmutex`; a `std::mutex` is an lv2 kernel mutex
    here, a system call to lock and another to unlock); the 168-byte record of each drawn
    batch (the stall report's) is kept only with `rsx_debug` `L` or `n`; the texture LOD's
    log2 of the view's Q scale is computed once per scale instead of once per batch. New
    measurements: `rsx.bench` at start-up and `rsx.loop` (the batch loop's time per drawn
    batch, every 5 seconds; with `h`, five phases of each batch). `rsx.bench`: a vertex
    constant 82 ns (`rsxSetVertexProgramParameter`), a texture bind 176, a draw 86, a
    `std::log` 226, an int-to-float conversion 25, a dependent L2 miss 145, command-buffer
    stores 528 ns a KB, a kernel mutex lock and unlock 1,865 ns against 215 for the
    lightweight one.
    - Seed 20261202, one race, flag sets alternating: no flags file 2.2-2.4 us a drawn
      batch (15 windows, three separate phases); `m` 3.0-3.1, `h` 3.1-3.2, `n` 3.2-3.4,
      `hn` 3.3-3.6. `m` does nothing on the render thread: the difference was `Debug()`,
      which searched the flag string, about 15 times a batch, whenever `rsx_debug.txt`
      existed. Every flagged measurement of the batch loop so far carried about 0.7 us a
      batch that the game does not have (run 71's 3.3 us above included); the game itself
      costs 2.2-2.4. Run 73 makes `Debug()` a bit mask. Between flagged sets: the batch
      records cost about 0.23 us a batch (`n` against `m`; with `h`, the draw phase grew by
      0.25), the phase timing about 0.1.
    - `h` phases, search included (ns a batch): checks 300, state 510, texture 1,010,
      resident 610, draw 330; about five batches a frame took over 20 us (0.8 ms a frame).
      The resident phase has no flag checks: its 0.6 us is vertex constants, about seven a
      batch on average at 82 ns or more each.
    - Without flags the race ran at 36.4 ms a frame (27.4 frames a second). Profiled work
      was 38 ms a frame across the threads (batch loop 7.0, game thread waiting in
      `SubmitFrame` 6.1, `RenderModel` 5.3, draw list 3.6, capture and scenery 2.9,
      collisions about 2), and the mixer thread used 115-175 ms a second (20-33 voices):
      the PPU's two hardware threads are close to full, so time saved on any thread counts.
    - The audio lock's gain did not show against the scene's own variation (the pump took
      0.77-1.11 ms a logical step across the sets); by `rsx.bench` it saves about 1.65 us
      an acquisition, at 50-130 acquisitions a frame.
  - **Mixer fast path and vertex constants in the command buffer (run 73).** Changes: the
    software mixer (`bsound/include/NativeMixKernel.hpp`) mixes a voice's 16-frame span in
    32.32 fixed point, with samples and fractions made floats through tables and four
    independent frames a step, wherever no frame of the span reaches the buffer's end or its
    loop end; the general path keeps everything else (`rsx_debug` `o`: the general path
    only, `A`: every fast span mixed both ways and compared). Vertex program constants are
    written straight into the command buffer (the six words of
    `rsxSetVertexProgramParameter` for a float4; `i`: PSL1GHT's calls), after a start-up
    check that compares both for every constant (`rsx.inline_constants`). `Debug()` is a bit
    mask, so flagged A/B sets cost what the game costs.
    - `rsx.bench`: a constant 98 ns through PSL1GHT, 19 ns inline; the check found the same
      words for all 27 constants.
    - Mixer, seed 20261202 (scenario 11), 10-second windows while racing: 45.6 ms of mixing
      a second with the fast path (11 windows, 21 voices on average) against 135.4 with `o`
      (5 windows, 26 voices); 99.8% of spans took the fast path. `A`: the largest difference
      of one output sample's contribution 8.3e-6 (a 16-bit sample's step is 3.1e-5), the
      largest position drift 3.0e-8 of a source frame, over 874,000 checked spans.
    - Batch loop: 2,005 ns a drawn batch without flags (23 windows) against 2,328 with `i`
      (20): inline constants save about 320 ns a batch (14%). `h` phases (ns a batch): checks
      242, state 372, texture 618, resident 423, draw 215; the texture phase (bind 175 ns,
      program loads, the general modes' tally) is next.
    - Without flags: 28.0 ms a frame on average (35.8 frames a second), from 16.9 ms (light
      windows, 1,300-1,900 batches) to 45 ms (4,000-4,800 batches). In the heavy windows the
      render thread used 13 ms a frame (build 4.5, upload 2.2, batch loop and flip 6.5) and
      hardly waited for the RSX: the game thread is the limit there, with its own capture
      (`RenderModel` 7.7 ms, scenery 4.4, capture 3.1) and the extra logical steps a slow
      frame brings (3 a frame against 1-2).
    - The race ended before the flag plan did, then the game hit the
      known post-race restore failure (`Replay DriveTarget count exceeds its actual source
      capacity`, run 62); the driver had stopped earlier on an FTP timeout while setting
      flags (it now retries).
  - **Texture binds, program loads and vertex arrays in the command buffer (run 74).**
    Changes: the batch loop writes texture binds (the 15 words of PSL1GHT's four texture
    calls), fragment program loads and vertex array switches itself, after a start-up check
    against PSL1GHT's words (`rsx.inline_commands`; `i` now covers these too); the batch
    mode's small integers become floats through a table; the general-mode tally runs on one
    frame in 16. New measurements: `rsx.loop` counts commands per drawn batch; `RenderModel`
    is split into strip visibility (`model_vis`) and capture (`model_cap`); the game
    thread's frame hand-off has its own section (`present`; `submit` is now the render
    thread's own work).
    - `rsx.bench`: a texture bind 218 ns through PSL1GHT, 72 inline. The check found
      PSL1GHT's words for all 96 texture cases, 20 program loads and 15 vertex arrays.
    - Seed 20261202, one race: 1,841 ns a drawn batch without flags (19 windows) against
      2,210 with `i` (11): about 370 ns a batch for everything inline. A drawn batch sends
      2.85 vertex constants, 0.42 texture binds, 0.11 program loads and almost no vertex
      array switches. `h` phases (ns a batch): checks 248, state 388, texture 465, resident
      427, draw 209 (with `i`: 262, 370, 608, 673, 212).
    - Profile without flags, ms a frame: the game thread waits 6.9 in `present` (mostly the
      draw list build and upload, which it cannot overlap), draw list 4.4, strip capture
      3.8 (2,000-2,700 strips a frame, about 1.5 us a strip), strip visibility 1.9, the rest
      of `RenderModel` 0.8, scenery 3.6, capture 2.0; the render thread's batch loop 7.9 and
      its own set-up and flip 0.3.
  - **New lines without reads, prefetches, and what the game thread waits for (runs 75-76).**
    Changes: the vectors that the capture and the draw list build append to (draw commands,
    batches, resident strips, vertices, indices) have each cache line they are about to fill
    allocated zeroed (`dcbz`, `NativeAppend.hpp`: lines past the end and inside the capacity,
    at most 4 KB ahead) instead of read from memory first (A/B: `Z`). Prefetches: the strip
    after next in the model capture (all of its 256 bytes), the strip four ahead in the strip
    visibility test, the batch four ahead in the renderer's texture pass. New measurements:
    scenery on the screen views is split into its walk (`scn_walk`), strip visibility and
    light contexts (`scn_prep`) and capture (`scn_cap`); the renderer's release of the frame
    before retirement has its own section (`release`).
    - Separate windows of the two flag sets are not comparable: the scenes differ (run 75's
      `Z` windows drew 14% fewer batches), and neighbouring windows of one set differ by
      +-15%. Per drawn batch, the capture was 10-15% cheaper with `dcbz` in neighbouring
      windows of both runs, the draw list build unchanged.
    - Run 76, ms a frame (seed 20261202): the release 0.74 (1.0 in the heaviest scenes), which
      the game thread waits for; the texture pass 0.35 (0.6-0.8 before its prefetch); scenery
      walk 0.7-2.2, prepare 0.2-1.0, capture 0.1-3.0. The heaviest window (58 ms frames, 454
      models and 3,762 strips a frame, 2,400 particles simulated): the game thread waits 7.6
      in `present`, captures for about 18 (strips 4.8, scenery 6.1, the rest of the capture
      2.5, strip visibility 2.0) and simulates for about 11.
  - **A/B inside one window, and what the mirror and the environment map cost (runs 77-78).**
    rsx_debug `X` alternates the frames between variant 0 and variant 1 (`AdvanceAbFrame`, after
    each hand-off); the test switches given with it (`Z` `Y` `U` `Q` `K`) act in variant-1 frames
    only (`TestActive`). Each section is filed under its frame's variant (the renderer holds the
    variant of the frame it works on, also after the hand-off): `profile.ms` is variant 0,
    `profile.ms_b` variant 1, each with its frames' mean time (`frame_ms`, game thread, from one
    hand-off to the next). Both variants see the same scenes, so differences of 1% show.
    - Run 77, B-A in ms a frame (31-33 ms frames, standard error after +-): without line
      zeroing (`Z`) the frame +0.05+-0.10 (the capture +0.33, `present` -0.32: the build is
      slower with it); without the new prefetches (`Y`) +0.28+-0.15 (the texture pass +0.32,
      strip capture +0.28). The prefetches stay.
    - Run 78: without the release pre-pass (`U`) the frame -0.19+-0.06 (an artefact of the
      per-frame alternation: run 79's blocks give +0.14+-0.06, so the pre-pass stays);
      without the mirror's view (`Q`) -2.29+-0.19 (22 ms frames; strip visibility -0.65, the
      build -0.57, strip capture -0.37); without the environment map's six views (`K`)
      -1.20+-0.20 (42 ms frames; its views 0.62, strip visibility -0.76). Visual choices, not
      made here.
    - A frame also waits for the work of the two before it (the renderer's batch loop of the one
      before when it is still running, and through that loop's wait for the GPU, the GPU's work of
      the one before that). Alternating every frame files those effects under the other variant
      (one frame back) or the same (two back): `U` moves work between the renderer's release and
      the next frame's game thread, so its run-78 number is partly that. From run 79 the variants
      alternate in blocks of 8 frames, and a block's first two frames count for neither.
    - GPU time (`rsx.gputime`, one frame in 150): 13-17 ms in most scenes, 27-48 ms with heavy
      smoke (particles 16 ms for 33 million blended pixels, near the RSX's fill rate). The
      renderer waited for the GPU (`gpu_wait_ms`) in 3 of about 40 five-second windows: the
      frame rate is the CPU's in all other scenes. The heaviest scenes (500 models, 4,100 strips,
      3 logical steps a frame) take 42-56 ms.
    - The seeded race ends after about 330 s; with the autopilot the game then stops with the
      post-race replay restore error (run 62). Test phases end before that.
  - **Blocks of frames, catch-up captures, and why heavy scenes cost more than their work (run 79).**
    `X` now alternates blocks of 8 frames, and each block's first two frames count for neither
    variant (profile bucket 3). Superseded captures (catching up, no geometry) are filed in a
    bucket of their own and logged as `profile.ms_s`, per frame of the window.
    - Line zeroing in the draw list build (`B`): the build 0.11 ms faster without it, the frame
      unchanged (+0.07+-0.22): removed from the build (and the `B` switch with it), kept in the
      capture.
    - The release pre-pass (`U`): without it the frame is 0.14+-0.06 ms slower; run 78's
      opposite sign was the per-frame alternation's (its work moves into the next frame). Kept.
    - The mirror's view (`Q`): -9.2+-2.3 ms a frame; in the late, heavy windows 42-67 ms frames
      became 32-47 ms (24-33%), with the renderer not waiting for the GPU (CPU-bound).
    - Superseded captures: 2-7.5 ms a frame in heavy windows (about 2 ms each; the rest of the
      capture with the HUD 0.6, the scenery walk 0.5, scene extras 0.2, environment views 0.2).
      The walk stays (near-LOD history, current zone, animated models per logical step).
    - Why: logic runs at 60 Hz, so a frame of T ms carries T/16.7 logical steps, each with its
      simulation (about 4 ms in heavy scenes) and, after the first, a superseded capture (about
      2 ms). T = F + (T/16.7) x C solves to T = F / (1 - C/16.7): with C about 6 ms each ms of
      per-frame work F costs about 1.6 ms of frame time, and each ms of per-step work C about
      3-4 ms. Per-step costs are worth the most.
  - **The audio pump's pool search (run 80).** Every acknowledged audio request (30-60 a frame
    in a race) searched the whole sample pool (255 slots or more) for movie voices left retiring
    for want of a command slot (`retiring` 2), nearly always finding none: on the PS3 most of the
    audio pump, as each slot visit missed the cache. The search now runs only while such a voice
    may exist (`movieStopsPending`, set where `worldAudioRetireVoice` leaves one, cleared when a
    search gives every one its STOP).
    - A/B (`J`, the search on every acknowledgement): the audio pump 1.88 against 0.14 ms a
      frame, the frame 2.21+-0.51 ms slower (32.6 ms frames, 6.8%). Kept; `J` removed.
    - The batch loop at low SMT priority (`I`, `or 1,1,1` until the flip): no change
      (-0.01+-0.24 ms). Removed.
    - The environment map's six views (`K`) by blocks: 2.52+-0.29 ms a frame (30.9 ms frames,
      8.2%; strip visibility 0.53, and the logical steps' sections from fewer steps). A visual
      choice, not made here.
    - The same seed does not give the same scenes at the same race time from run to run (the
      heavy stretches move), so only the variants within one run compare.
  - **Inline scalar operations and the particle step's group constants (run 81).**
    - `bScalarAdd`/`Multiply`/`Divide`/`SquareRoot`/`FiniteRatio` (`bMath.hpp`) are inline:
      out of line, each of their 1,300 call sites (car physics, movers, rigid bodies, engines)
      was a call, and the PPU kept spilling its float registers around them. The game libraries
      build with `-ffp-contract=off` and without fast-math, so each stays one rounded float
      operation. Not switchable, so measured per unit across runs (`perunit.py`, medians over
      the racing windows): a mover's step (`col_movers` over the mover steps) 78 and 71 us in
      runs 79-80, 55 us in run 81; driver think 228-230 to 200 us a logical step, `drive` 100
      to 90, `prestep` 130-145 to 120.
    - The particle step works out its group's constants once per group (animation period and
      cell mask, drag, gravity, the followed car's motion) and takes the byte and 16-bit
      fields' floats from tables (the PPU makes a float of an integer by storing and loading
      it back: a load-hit-store stall each). The same operations in the same order: `F`
      (both ways on every particle, compared field by field, floats bit for bit) found no
      difference in about 3 million particle steps. A/B (`J`, the old step): `fx_sim` 1.05
      against 0.86 ms a frame (-18%, +-0.04); the frame within its noise (+0.24+-0.31).
    - An A/A check (`X` alone, 13 windows): frame -0.04+-0.08 ms, every section within 1-2%:
      the block method has no bias of its own.
    - The old step and its switches (`J`, `F`) are gone (run 83).
  - **Link-time optimization (run 82).** `HP2_PS3_LTO` builds the game libraries and the
    executable with `-flto` (the `--wrap` implementations and `sbrk` stay ordinary objects;
    `-mminimal-toc` and `-ffp-contract=off` also at the link, since code is generated there).
    The game boots, races and draws as before. Per unit against run 81 (medians over the racing
    windows): mover step 54.8 to 53.9 us, particle step 618 to 624 ns, think 200 to 200 us a
    step, strip capture 1.18 to 1.17 us, strip visibility 0.83 to 0.86 us, draw list 1,358 to
    1,334 ns a command, release 285 to 287 ns a command, batch loop 1,839 to 1,815 ns a batch:
    all within 1-2%. The hot loops' helpers were already in their own source files, or inline
    since run 81. Off by default.
    - The watchdog's render samples while the game thread waits for retirement (late race):
      the draw list's per-command state 25-35%, resident transforms and residency 13-21%, the
      frame's release 9-15%, texture lookups 4-8%.
    - Heaviest quarter of the racing windows (frame 38-41 ms): the game thread waits 8.4 ms a
      frame in `present`, which is the frame's draw list build (4.9-5.5), release (1.2-1.3),
      textures and upload; the batch loop (`commands`, 9.7-11.5) runs beside the next update.
  - **The frame's release after the flip (run 83).** The render thread destroyed the frame's
    draw commands (their light contexts' shared references), posed strips and world polygons
    before it retired the frame, so the game thread waited for that in `present`.
    `EcstasyFrame::Complete` now hands them to an `EcstasyFrame::RetiredStorage` that the RSX
    device keeps, and the render thread destroys them after the flip, beside the next update
    (`release_late`). `CaptureStrip` also moves its specular and reflection strips into its
    output instead of copying them.
    - A/B (`B`, the release before retirement as before): `present` 5.43 against 6.07 ms a
      frame (-0.64+-0.07), the frame 25.79 against 26.13 ms (-0.34+-0.12). The release itself
      takes 1.02 ms after the flip against 0.71 before retirement, as it now shares the PPU
      with the game thread.
    - Memory: one more frame's commands and posed strips are alive until the flip. The lowest
      free user memory in the race: 19.1 MB, against 23.3 and 28.8 MB in runs 81-82 (runs vary
      by about 5 MB on their own); large blocks 123.2 against 119.1-119.9 MB at their peak, no
      allocation failures.
    - LTO stays off by default (run 82).
  - **The particle projection without library floor/trunc or integer-float moves (run 84).**
    The PPU has no floor or trunc instruction (no `frim`/`friz`): newlib's `floorf` goes
    through `modff` and moves the value through memory both ways, and the projection
    (`RenderWorldParticles`) took up to ten floors or truncations a drawn particle, besides
    about ten integer-float conversions (age, atlas cell, colour lanes, rotation, depth key).
    Now `floorExact`/`truncExact` (adding and subtracting 2^23 in float arithmetic, then a step
    down), the byte tables of the particle step, and the four colour lanes summed in a double
    with one conversion. Each helper gives exactly the float it replaces for every input (all
    2^32 floats and all 16-bit integers checked on the PC).
    - `F` (both projections on every group, quads and depth keys compared bit for bit): no
      difference in 852,900 drawn particles (3,000 frames).
    - A/B (`J`, the old projection): `fx_jobs` 0.73 against 0.86 ms a frame (-16%, +-0.04),
      `fx_draw` 0.27 against 0.30, the frame -0.17+-0.10 ms. The old projection and `J`/`F`
      are gone.
  - **Tried and reverted: the strips' facing test without integer-float moves (run 85).**
    `stripFacingVisible` (the cone test of angular models' strips) makes eight moves between
    the float and integer registers, three of them in `vectorArcSineAngle`. A version with one
    (table floats for the strip's integers, the arcsine and its 16-bit wraps in float
    arithmetic) was exact: equal over all 2^32 dot products and 2^16 cone angles on the PC, and
    `F` found no different result on the PS3. A/B (`I`): `model_vis` 1.80 against 1.79 ms, no
    difference (+-0.01), as few race strips take the cone test. Reverted.
  - **Particle projection on the SPUs (run 86), the first SPU work.** One SPU thread group of
    six threads for the session (`src/host/ps3/ps3_spu_particles.cpp`, program
    `src/host/ps3/spu/particle_spu.c`, built by spu-gcc and embedded like the shaders). The
    threads sleep on a 128-byte control line (lock-line reservation lost event: no system call
    to wake them), take groups from its counter, follow each group's particle list by DMA (the
    next particle fetched while one is projected), and write the quads to a region of their own
    (3,072 quads each, 1.3 MB in all). The engine hands over the view's and the groups'
    constants (`indep/inc/NativeParticleOffload.hpp`) and attaches the results in group order;
    a group with an error or a non-finite value gives the whole view back to the PPU.
    - Exact: every float operation runs in double precision and is rounded to single (round to
      nearest), which for + - * / is the IEEE single result; float constants are written as
      bits (spu-gcc rounds decimal float constants towards zero). Check (`F`: both ways, every
      group compared bit for bit): no difference in 13 windows of 1,500-2,750 particles and
      260-600 groups a frame. No view was given back.
    - A/B (`J`, the PPU's projection, by blocks, 19 windows): particle time 1.05 against 1.26
      ms a frame, the frame -0.21+-0.13 ms. With many small groups the SPUs win up to 1.2 ms
      a frame (2.82 to 1.66); with a few large groups (the last windows: six groups, 700
      particles) they lose 0.1 ms, as each group's list is walked by one SPU, particle after
      particle (double-precision operations stall the SPU for 6 cycles each).
    - The larger SPU candidates are the draw list build (4.3 ms a frame here) and strip
      visibility and capture.
  - **Particle chunks across the SPUs (run 87).** The PPU copies the view's particles, group
    after group in list order, into one flat array (20 bytes each) and cuts each group into
    chunks of up to 32; the SPUs take chunks from the control line's counter (no list walk by
    DMA any more), and write each chunk's quads and depth terms at the chunk's own slots. The
    PPU sums each group's depth terms in list order (projectGroup's sum) and attaches the
    group's quads in pieces (`EcstasyParticleSpan`), without a copy of its own. The output
    buffers are 0.45 MB (run 86: 1.3 MB).
    - Check (`F`): no difference in 10 windows of up to 3,270 particles and 831 groups a frame;
      no view given back.
    - A/B (`J`, 24 windows): the particle stage (`fx_jobs` + `fx_attach` + `fx_draw`) 0.65
      against 1.13 ms a frame, the frame 24.95 against 25.68 ms (-0.73+-0.13, 2.9%; more than
      the stage's own time: the PPU's second hardware thread no longer projects).
  - **Draw-command digests from the SPUs (run 88).** The draw list builder spent its time
    reading each command's objects (the 408-byte command, its 256-byte strip, the texture and
    its authored record). The SPUs now gather that beside the builder's two threads
    (`src/render/common/draw_digest.h`, `src/host/ps3/spu/digest_spu.c`, the second job of the
    one SPU program): for every 32 commands in draw order they fetch the commands, strips and
    new textures with list transfers, and write one 144-byte record a command plus the chunk's
    distinct local-to-clip matrices. They copy and compare bits only; the builder builds a
    resident strip's batch from the record with the code of the general path (`buildFromDigest`
    in `draw_list.cpp`), and every other command, and any strip the general path would refuse
    or light on the CPU, from the command as before. The game's object layout reaches the SPUs
    as offsets filled in by the host (`FillDigestLayout`); PPU pointers are 8 bytes holding
    32-bit addresses. The matrices are shared by the builder's own rule, so the transforms
    come out the same as without digests.
    - Check (`l`, the list built both ways and compared field by field, 13 windows): no
      difference; 85% of the commands are built from digests; the builder waits for the SPUs
      once a thread (its first chunk).
    - A/B (`I`, 24 windows): `drawlist` 3.45 against 4.32 ms, the frame 25.48 against 26.70 ms
      (-1.22+-0.17, 4.8%).
  - **Digest follow-ups (runs 89-92).** The builder prefetches the records the SPUs wrote
    (four commands ahead) and the batch and resident slots it fills next, and the raster and
    depth-range lookups compare their keys in place (stored-then-loaded keys stalled the
    PPU). `drawlist` 2.81 against 3.73 ms, the frame -1.14+-0.23 ms (run 91, `I`). Timed by
    part (check mode only, `dg_*`/`dgk_*` counts): the wait for the SPUs is about 0.04 ms;
    the commands that are not solid strips (particle groups, world strips, polygons) took
    about half of the stage's thread time.
  - **Packed commands (runs 93-101).** The SPUs also gather every polygon, particle group and
    world strip command (digest state 2): a block in the job's extras holds a copy of the
    command, bytes 0x4e..0x79 of its texture's authored record with the texture's two flags,
    and the polygon, quads or vertices it draws, with the copy's pointer redirected to them
    (the two vector kinds: to a begin/end/capacity triple in the block). The builder's general
    path then reads one prefetched run of memory. Blocks over 4096 payload bytes, or past
    40960 bytes a chunk or 768 KB a frame, are left to the builder. The check also compares
    every block with its command (`dgp_*`), and on a difference names where the two lists
    first differ (`digest_where`, `digest_fields`, `dgm_*`). Runs 93-99 found the vector
    headers arriving empty when their transfer list was issued beside the strips' list on the
    same tag; they are now fetched after it, by the list path the rest uses.
  - **Vertices in registers (runs 102-104).** Timing the general path's parts (`dgg_*`) showed
    two thirds of it in writing vertices: each one was built in memory, tested there and
    copied, and every load of a value just stored stalls the PPU. Builds with digests now
    work each particle quad, world strip, world polygon and UI polygon vertex out in
    registers (the same operations in the same order; no contraction: `-ffp-contract=off`),
    test it there and write it once, in place; the builds without digests keep the old code,
    so the check compares the two.
    - Check (`l`): no difference in any window, including one whole race (run 103).
      A particle group costs about half of what it did (about 150 against 320 ticks).
    - A/B (`I`, run 104, 24 windows): `drawlist` 2.97 against 4.08 ms (-1.11+-0.07), the
      frame 28.11 against 29.86 ms (-1.75+-0.26).
    - Runs 100 and 102 ended in a scene where the GPU was the limit (`gpu_wait_ms` 43, the
      frame 59 ms, with and without digests alike); runs 101, 103 and 104 did not reach it.
      Not explained yet (the two lists are identical in every checked frame, so the builder
      is not the cause; a handbrake burnout, run 105, made no smoke and no such state): runs
      now take a screenshot at their end to catch the scene.
  - **Strip visibility and capture on the SPUs: not done.** `model_vis` (1.5-2.6 ms) is
    200-550 calls a frame of about 5 microseconds each, every one needed at once by the
    capture that follows it, and waking the SPUs for a job costs about 40 (the builder's
    wait for its first chunk); only one job for all models would pay, which means splitting
    the engine's render calls into a collecting and a capturing pass around state they read
    as they go. `model_cap` writes 408-byte commands holding a counted light context on the
    PPU. Both already use what gave gains there (VMX bounds, prefetch, `dcbz`, scene jobs).
  - Particle step on the SPUs (runs 106-109): run 106 showed no GPU-limited state but a CPU-bound
    heavy stretch (frames 36-54 ms, 2-3 logic steps a frame, up to 9,600 particle steps a frame,
    `fx_sim` up to 1.4 ms). `worldParticlesAdvance` now only walks the lists (retiring dead
    particles and empty groups in order) and gathers the live particles and their groups'
    constants into flat records (`NativeParticleOffload.hpp`, `nativeParticleStepper`); the SPU
    program's job 2 (`particle_spu.c`, `StepRecord`) does `advanceParticleGrouped` operation for
    operation in double precision rounded to single, with a correctly rounded `Sqrt` (estimate,
    then the neighbouring float whose rounding interval holds the root); it gives the step back
    on any denormal or non-finite value. The game thread takes chunks from the same counter
    while the SPUs run (it steps those particles directly), then copies the SPUs' records back.
    A step when the renderer holds the SPUs for a draw list, or with fewer than 256 particles,
    stays on the PPU. Switches: `S` = the old PPU step, `s` = both, compared bit for bit (the
    PPU's kept). Results: check over runs 107 and 109, 0 mismatches, 0 give-backs. A particle
    costs about 140 ns of walk + 170 ns of run + 50 ns of copy back against 620 ns before
    (run 108 without the helping game thread: 235 ns of run). Run 109 A/B (`XS`): `fx_sim` 0.45
    vs 0.69 ms (-0.24 +- 0.06), frame 36.65 vs 37.01 ms (-0.36 +- 0.15). What is left is mostly
    the linked-list walk; the SPU's arithmetic is slow because it is done in doubles (two lanes
    of a vector at a time would about halve it; not done).
  - **1080p and the first synchronized traces (runs 110-111, 3 Dec).** `ConfigureVideo` asks for
    1080p, then 720p, then 480p (`rsx.video_mode` logs what the display offers); the frame
    buffers' tiled pitch (8192 bytes at 1920 wide) is also the scan-out's pitch (run 110 passed
    `width * 4` and showed a skewed picture; run 111's is fixed, awaiting the owner's look).
    `USRDIR/video_mode.txt` (`720`/`480`, `console.py mode`) starts a launch lower, for
    comparisons with the 720p runs. `race.py` is now in `tools/ps3` with trace phases
    (`%start`, `%stop`, `%dump`); raw traces and logs are in `build/ps3/runs/runNNN`.
    Scenario 11, car 37, seed 20261202, autopilot, recorder from `docs/PS3_PERFORMANCE_TRACE.md`:
    - Normal stretch (run 110 first capture, run 111): flip callbacks 30.1-30.4 a second
      (intervals p50 33.4, p95 50.1, max 67-83 ms), 60.0 logical steps a second, no lag
      discarded, the render thread waiting 6-8 ms a frame for the RSX (p95 22-24).
      Sampled GPU frames 24-33 ms: opaque solid strips 11-12 ms (1,500-1,660 draws), FXAA
      6.1 (2.7-2.8 at 720p), fog 2.45, clear 0.87.
    - Slow stretch (run 110 second capture): callbacks 18.0 a second (p50 50, p95 100, max
      150 ms), still 60.0 steps a second and 1.6 ms of lag discarded once: the simulation
      keeps its speed, the picture does not. The render thread waits 43 ms a frame for the RSX
      (p95 95, max 125) and the game thread 13 ms for the render thread. Sampled GPU frames
      28-126 ms: blended particles 7-70 ms (16-125 million estimated pixels, i.e. up to 60
      screens of smoke and dust), opaque solid strips 12-34 ms (800-2,900 draws). At 1080p
      this slow state is the RSX's fill, not the CPU.
    - Lowest free user memory in the sparse samples: 14.6 MB (17.8 in the first capture);
      texture memory 44 MB; no audio underrun in the retained windows.
    - The recorder's lanes hold about 25 s (game), 37-62 s (render) and 29 s (audio) of a race.
    Not measured yet: the same seed at 720p with this build, and the recorder's own cost.
  - **Half-size particles and no FXAA at 1080p (run 112, 3 Dec; owner's decision).** FXAA is
    off at 1080p (`rsx_debug` `2`: on). Runs of blended particle batches of the screen pass are
    drawn into a 960x540 layer (`ParticleLayer` in `rsx_device.cpp`, `rsx_debug` `3`: off)
    against a half-size depth copy (a scaled RSX transfer, nearest), then `hp2_copy_f.fcg`
    blends it over the screen (screen * layer.a + layer.rgb). Each draw keeps its colour blend
    and multiplies the layer's alpha by its destination factor, so for add-type blends the
    composite equals the full-size draws; batches that subtract, read destination alpha,
    write depth or sample a target stay full size and end the run, so the draw order is kept.
    Known differences: softer smoke edges, about a pixel of bleed at depth edges, and the
    screen's alpha no longer takes the particles' alpha. `rsx.gpucost` shows `pdepth`
    (depth copy and clear) and `pcomp` (composite); `rsx.stats` `half_particles=runs/batches/
    full` and `half_reject=` (blend, not add, destination alpha, depth write, target, other).
    - Same seed and track as runs 110-111: flip callbacks 43-45 a second (intervals p50 16.7,
      p95 33.4, max 50 ms), against 30 a second in run 111; sampled GPU frames 15-24 ms,
      against 24-33 (FXAA's 6.1 ms is gone). The screenshots show smoke and dust occluded
      correctly behind the car.
    - The layer saved less than its quarter of the pixels suggests: 0.34-0.36 ms of GPU time
      per million estimated particle pixels (draws + `pdepth` + `pcomp`, two heavy frames)
      against 0.38-0.56 at full size (runs 110-111), and up to half the screen pass's
      particle batches stayed full size. The A/B phases (`3` against none) were on different
      stretches of the moving race, so they do not compare. Next: `half_reject` and the
      separate `player` timing category say which batches stay full size and what a layer
      draw costs.
    - Runs 113-114 (paused-race A/B, three pauses, `3` against none, same frozen picture):
      every particle batch left at full size writes depth (`half_reject` 0/0/0/N/0/0); such
      batches also split smoke into separate runs (up to 11 a frame). Run 113's layer was a
      linear surface and cost 0.37-0.51 ms of GPU time a million estimated pixels with its
      fixed work, about what full-size draws cost (0.38-0.56); blending into a linear surface
      costs 3-4 times as much a pixel (run 66). Run 114 makes the layer's colour and depth
      tile regions (pitch 4096, banks 3 and 2): layer draws 0.14-0.17 ms a million pixels,
      0.17-0.27 with the depth copy and composite (0.2-0.6 ms a run). Pauses with little smoke
      gain nothing (51.2 frames a second either way) or lose a little (21.7 against 21.9),
      so a run now uses the layer only when its triangles cover at least a screen's worth of
      pixels (`half_small=` counts the runs left at full size).
    - Runs 115-116 (with that cutoff): at most one layer run a frame in the windows checked;
      0.19-0.32 ms a million pixels with the fixed work. Paused A/B in the same frozen
      picture (run 116): smoky pause 21.6 frames a second at full size against 30.2 with the
      layer (particles 8.5 ms against 2.4 + 0.6 + 0.7); dense smoky pause 18.75 against 20.46;
      a pause with little smoke 47.9 either way. Screenshots of the same frame with and
      without the layer show no visible difference (mean difference under one level; the
      pause menu's pulsing highlight differs between captures).
    - Runs 117-118 (measurements, committed build e6fb996, scenario 11, car 37, seed
      20261202, autopilot; 117 at 1920x1080, 118 at 1280x720 through `video_mode.txt`; the
      same phases: recorder segments while driving, one paused on/off check, traces in each
      run's folder). Recorder cost: paused, 34.87-35.01 frames a second without it against
      34.90-34.94 with it (1080p); not measurable there. Simulation: 60.0 steps a second,
      no discarded debt, no lag discards in any trace. The same frozen pause: 34.9 frames a
      second at 1080p (RSX 27.6 ms a frame, the render thread waiting ~20 ms of it for the
      RSX) against 60 at 720p. Pass 0's opaque `solid` draws, sampled while driving: frames
      with 2,400+ of them 27.3 ms (9.2 us a draw, n=10) at 1080p against 11.6 ms (4.2 us,
      n=7) at 720p; 1,200-2,400 draws 14.5 against 7.2 ms. The ratio (2.2-2.4) follows the
      pixel count (2.25), so dense scenery is fill-bound, not draw-call-bound: the heavy
      stretch's 38-55 ms RSX frames at 1080p are opaque shading, then `screen+b` (3-4.7 ms)
      and fog (2.44 ms at any scene). Z-cull stays on through the screen pass (no breaks).
    - Overdraw and the opaque draws (runs 119-126, owner-approved investigation, 4 Dec).
      Timed frames now also count the samples that pass the depth test per category
      (`rsx.zpass`: the pixel-count report every timing stamp already writes, enabled and
      cleared at the frame's first stamp). Pass 0's opaque `solid` draws pass 4.7-8.6
      million samples a frame in a race at 1080p (2.3-4.1 screens). A depth pre-pass
      (`rsx_debug` `4`, off by default: the pass's opaque draws first with colour writes off and
      `hp2_depth_f.fcg`, stopping at fog, the HUD or a depth write without a test) leaves the
      picture unchanged (screenshots of the same frozen frame differ only in the frame-rate
      counter and the pause menu's animated text) but reached only 200-500 draws a frame:
      about 1,800-2,000 of a race's ~2,500 screen draws are alpha-tested, and every one of them
      uses test 2 (discard below 49/128, run 125). With them in the pre-pass (`45`, their own
      program and texture) the shaded samples fell from 8.3 to 3.2 million, but the opaque
      draws still took 31 against 34 ms and the pre-pass itself 24-30 ms: 12.8 against 19.7
      frames a second. A discard together with a depth write makes the RSX shade every covered
      pixel before its depth test, so hidden pixels of those draws cost as much as visible ones.
    - No-op alpha tests (on by default since run 127; `rsx_debug` `6` keeps every test).
      Textures record their smallest alpha at upload (`Texture::minAlpha`, every level); a
      resident solid strip's vertex alpha is alphaScale, times its lit alpha's floor when the
      lighting replaces alpha. When the product clears the test's limit (with a margin), the
      draw uses the program without the discard. 341 of 562 resident textures have no alpha-0
      texel; about 60 % of the alpha-tested screen draws qualify (`alpha_noop=`, reasons for the
      rest in `alpha_keep=`). Run 126, the same frozen frames: 35.4/45.2/39.3 frames a second
      without it, 36.9/46.9/40.8 with it, 36.4/48.7/41.0 with the pre-pass as well; the opaque
      draws 14.9/12.1/13.2 against 13.8/11.1/12.3 ms. Same picture: at most one level of
      difference outside the pause menu's animated text, and the two variants identical to
      each other. The pre-pass adds 1.5-2 ms of its own and saves about as much: it stays off.
      What remains of the opaque draws is the shading of the visible pixels themselves
      (8.8-12 ms a paused frame after the pre-pass, for at most a screen of them).
    - Run 127 (the default build, skip on, against `6`): 46.9 against 44.7 frames a second
      paused in light scenery, 20.8 against 20.3 in the densest; screenshots at most two levels
      apart outside the menu's animated text. Driving in dense scenery still drops to 20-30
      frames a second at 1080p: the visible pixels' shading (texture reads of uncompressed
      A8R8G8B8, fog 2.44 ms, `screen+b` 3-4.7 ms) is the limit, which only a picture-changing
      step (compressed or 16-bit textures, fog folded into the draws, a lower resolution)
      would move. `tools/ps3/race.py` presses each menu button up to 10 times now: webMAN's
      virtual pad ignored Start for a minute after two launches (runs 120 and 123).
    - Menu movies (runs 128-129, owner report of menus dipping to about 4 frames a second, 4 Dec).
      The menu backgrounds are the authored movies (MV3 AVIs, 512x256 intros, 256x384 menu loops),
      not real-time scenes. Run 128 (build 71108a2 plus timers): 9-15 frames a second in the
      intro and 5-25 in the main menu, single frames up to 3.2 s. The decode took about 25 ms a
      movie frame on the game thread (`mv_decode`/`mv_huff`/`mv_blocks` in profile.ms), so a
      30 frames-a-second movie needed two decodes a displayed frame and fell further behind
      (`mv_frames` up to 40 in one frame); the frame's RGBA copy then went through the general
      texture decoder (a division per texel) and waited for the RSX before each upload (7 ms).
      Changes, all with the same pixels: the clamp lookups test one unsigned index instead of
      64-bit address bounds, the RGBA conversion checks the table's extent once per frame, the
      transform's wrap/shift helpers are plain GCC operations (modular conversion, arithmetic
      shift; static_assert), plain one-level 32-bit textures are converted straight into the
      upload layout (`rsx_debug` `7`: the general path), the content hash takes eight bytes a
      step, and a texture whose content changes gets a second block so a new picture goes to the
      block the RSX is not reading (`rsx_debug` `8`: wait instead; `alternate_uploads=`).
      Checks: a PC harness decoding every frame of the three movies (the intro, the logo, the main
      menu loop; 3,505 frames) gives the same Y/U/V planes and RGBA bytes before and after
      (hashes d5c8baaf.../7099e621.../f9dc966f...), 1.3-2.1 to 0.6-1.2 ms a frame on the PC; on
      the console the first eight plain uploads are compared texel by texel with the general
      path (`rsx.plain_check differing_texels=0`). Run 129: intro 59-60, main menu 60 (RSX frame
      16.7 ms, `alternate_uploads=150` per 300 frames), Hot Pursuit, World Racing and Options
      54-60, the starting grid 55-60, the help overlay 54-56 (the RSX's 29 blended UI draws, 16.9
      ms at 1080p). A movie's loop restart takes 30-35 ms (`movie.open`: mostly the ring's first
      504 KB read), one late frame. The game's FPS counter drops for a few seconds after each
      test screenshot (the BMP write stalls the game about 1.5 s): not a game stall.
    - Big-endian audit of shared code (run 130, 4 Dec). Four reviews covered every file in
      `indep`, `bware`, `bsound`, `cmn`, `inc`, `src/*.cpp`, `src/ecstasy` and `src/render/common`
      (reinterpret casts, typed `memcpy`, unions, bitfields, byte indexing, checksums, file
      formats). Disc and file data already go through the little-endian readers and writers
      (`ReadU16/ReadU32`, the save and ghost writers, the AVI/RIFF and ISO parsers, VAG headers
      read big-endian as authored); no unions or bitfields carry data. Fixed:
      - Replay snapshots (`indep/src/replay.cpp`): the stream is little-endian on every host.
        Multi-byte values were copied in host order, so on the PS3 a Demo recording or PC replay
        would restore byte-reversed, a PS3 recording would not load elsewhere, and recorded
        checksums would never match. Transfers are now stored least significant byte first: the
        whole value up to 4 bytes, 4-byte lanes for longer ones (every such call site holds
        float or int32 elements; checked), narrow integers as their low bytes. Byte arrays go
        through the new `replaySnapshotMoveBytes` (cinematic flags, body damage sectors, joystick
        types). Checksums hash the stream bytes. On a little-endian host every mapping is the
        identity: same bytes as before.
      - 38 PAL transfers of one byte of a 4-byte field (`bytes=1, maximumBytes=-1`: action
        codes, gears, modes, race options) moved its most significant byte on the PS3, so a
        restore (instant replay, lap restart) left the field unrestored. They now pass
        `replaySnapshotLowByte(&field,sizeof(field))`.
      - `indep/src/zonecameras.cpp`: the preview comet colour was a `memcpy` of four RGBA bytes
        into a packed word; it is built from the channels now.
      - Movie YUV palettes (five-pass movie path only; the PS3 menus use the CPU RGBA path) are
        stored as R,G,B,A bytes, as the texture decoder reads them.
      Verified: a harness linking the real `replay.cpp` records the same stream on x86-64 and on
      ppc64 (qemu), restores the x86-64 stream on ppc64 to the same values and verifies its
      checksums there. Run 130 on the PS3: boot, menus and the attract race as before
      (`desynchronized=0`, 42-60 frames a second). This disc has no Demo recordings
      (`REPLAY\*` is never opened), so the attract mode drives live AI on every port.
    - Audio pump stalls (run 131, 4 Dec; found in run 117's traces). While driving, the game
      thread's `PumpAudio` sometimes takes 5-20 ms against a mean of 0.1-0.2 ms (ticket 4063 of
      run 117: a 16.8 ms pump in a 66 ms frame with no RSX wait). Run 131 (same scenario 11,
      car 37, seed 20261202, autopilot; three recorder captures) adds trace events 36/37
      (`AudioDecodeBegin/End`: source 0 music refill, 1 music open, 2 sound stream open; encoded
      bytes; request kind) around the pump's decodes. Every pump over 13 ms (9 of them, 13-20.5
      ms) is speech chains (`OPEN_CHAIN`/`APPEND_CHAIN`, kinds 26/27) read whole from the disc
      and decoded on the game thread by `DecodeSoundStreamRange`: 2-3 clips of 7-43 KB at
      1.5-9 ms each, so mostly disc access. 13 of 69 pumps over 2 ms are explained that way; the
      other 56, 2-9.4 ms, hold no decode and are not attributed yet. A fix would decode the
      speech off the game thread (as the PC does for music), starting each clip up to a frame
      later. Done 2026-12-05 (owner approved): `SpeechDecoder` in bSoftwareAudio.cpp, one worker
      thread for the device's life (no thread or future per clip: PSL1GHT leaks their kernel
      objects); the pump captures the clip's file range, returns Blocked (only that voice's
      requests wait) and applies the PCM on a later pump. Run 157 (same scenario, three traces):
      no game-thread speech decode left; worst pump 8.8-10.0 ms against 14.4-20.5 ms in run 131;
      speech plays, no underruns. The remaining 2-10 ms pumps: run 159 traced resident cue
      decodes (source 3) and every pump over 2 ms held one (up to 8.7 ms): NativeSoundBankCache keeps
      a decoded cue only while a voice plays it, so short sounds played again were decoded again.
      `RecentCues` keeps the most recent decoded cues within 2 MB (dropped with their bank). Run 160:
      pumps over 2 ms 25/22/7 -> 2/4/3 per trace (first decodes only); ~1.8 MB more memory in use.
    - Live `P`/`N` switches (run 131): `gpuIdle` stayed true from the previous frame's wait
      while that frame's commands were still queued, so a live `P` (drop textures) or `N`
      (rebind tiles) could skip its wait for the RSX. It is now cleared at the top of `Render`
      (normal frames unchanged: nothing else before the old reset reads it). Run 131 toggled
      both mid-race: textures reloaded, tiles unbound and rebound (`result=0`), correct
      screenshots, no errors.
    - Bilinear texels for every texture (runs 132-134, 4 Dec; owner's decision). The sky showed
      hard texel blocks 6-10 pixels wide at 1080p. Its texture is sampled nearest, as on the
      PS2, and the GS level of detail (from depth) puts the far sky above level 0, so the
      minification filter applies even where a texel covers several pixels: bilinear
      magnification alone left it unchanged (run 133: identical frames with and without). Now
      `BindTexture` filters texels linearly for minification and magnification, keeping each
      texture's mip mode (nearest -> linear, nearest-mip-nearest -> linear-mip-nearest,
      nearest-mip-linear -> linear-mip-linear), like the PC's bilinear/trilinear filters;
      `rsx_debug` `9` keeps the authored GS MMIN/MMAG. Run 134, paused at the race start: the
      sky's cloud edges are smooth, road and scenery textures (already authored linear) look
      the same; 41.2 against 41.3 frames a second, opaque draws 12.9 against 12.8 ms. Run 132
      (magnification only, dense pause): 19.7 frames a second either way.
    - Pause 2 of runs 113-114 (dense scenery, little smoke): the RSX takes 44-46 ms a frame,
      29 ms of it the screen pass's ~2,900 opaque solid strips. At 1080p that, not smoke, is
      the limit in the heaviest scenery.
    - Graphics: Quality / Performance (runs 161-165, 6 Dec; owner's decisions: 1080p is the target and
      every test and benchmark runs at it, so `video_mode.txt` and `console.py mode` are gone; frame
      rate is the player's choice instead). Options > Display gets a tenth row, Graphics (a copy of
      the Zone Cams row one step below Calibrate Display Offset, in the screen's menu and scrolling
      list: `NativeDisplayValueRow`, options.cpp), on hosts with `HasGraphicsMode` (the PS3). The
      choice lives in `USRDIR/save/graphics.txt`, not in the PS2 save layout, applies at once
      (`hp2::nativeGraphicsPerformance`) and is logged (`graphics.mode`). The scroll arrows allow a
      quarter row of slack (the copied value text sits a little below its label: run 161 showed a
      stray down arrow on the last row). Performance draws the modulate draws with
      `hp2_fast{0,1,2}_f.fcg`: as `hp2_mod*` but tex2D, so the RSX picks the mip level from the
      screen derivatives instead of the GS rule (9-12 instructions and 2 registers against 16-19 and
      3). `rsx_debug` `0` (with `X`: alternate blocks) turns it on for A/B runs. Run 164 (scenario 11,
      car 37, seed 20261202, 1080p): paused in the dense forest the RSX takes 26.1 against 38.2 ms a
      frame, 36.7 against 25.4 frames a second; driving, 16 alternated windows 22.8 against 25.7 ms a
      frame, most in the heaviest (48.5 -> 31.4, 39.4 -> 27.3, 36.6 -> 23.8). Picture: the same frozen
      frame differs by 0.7 levels on average, distant foliage a little softer; nothing else moves.
      Rejected: the mirror's view every other frame. Run 165 (`XQ`: no mirror view at all) gives 22.5
      against 25.5 ms, so half-rate would save about 1.5 ms for a visibly stepped mirror; players can
      switch the mirror off (Display > Rearview Mirror). Runs 162-163 are void: `R`, the first letter
      used, already selects the CPU resident-strip path (`debugFlags.find('R')`); every letter and
      digit 1-9 is taken, so `0` was used.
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

Owner, 2026-12-07: finish the Vita port without stopping, fidelity first. The same rules as the
PS3 apply: nothing the player sees, hears or plays may be reduced. A player-selectable Graphics
option, like the PS3's, may trade a little picture quality for speed at native resolution.
elmnt22/vita-nfshp2 (another Vita port) may be used for its techniques, never for its compromises.

### Vita status (7 Dec)

- First boot on hardware (vwagent on the shared Vita, `tools/vita/console.py`). Two fixes so far:
  - VitaSDK's newlib lacks C99 printf formats, so `%zu` crashed. Fixed by
    `src/host/newlib_printf.c`, now shared with the PS3.
  - SceIo's rename cannot replace a file, so saving failed with EACCES. Fixed by taking the PS3's
    save path in `src/memorycard.cpp`.
- After the first fix the frontend runs on hardware at about 30 ms a frame. Twice the game has
  stopped producing frames without a crash dump: once at the "cannot be saved" dialog, once on
  a black screen about 5 s in. The host now has a stall watchdog. With `stall_dump.txt`
  present, a stall forces a core dump, read with `tools/vita/coredump.py`.
- Vita3K (owner's install, `tools/vita/v3k_race.py`) runs boot, intro movies, menus and a 60 s
  autopilot quick race with no errors. The heap peaks at 134 MB of 224 MB. Emulator timings are
  not hardware timings.
- vwagent caveat: its state and screenshots can show the home screen with a stale image while
  the game is in front. Judge a stuck state with a fresh screenshot plus the log, and ask the
  owner if they disagree.

### Vita hardware session g9-g11 (7 Dec, 23:47-00:11Z)

Build: the new GXM renderer (a114ca5), 1 MB thread stacks, rear-touch controls (0de13a6).
- The three Cg programs compile on the console (`ur0:data/libshacccg.suprx`) and are cached
  in `ux0:data/nfshp2/shaders`. GXM is ready in 1.4 s.
- The freeze in the intro is not a hang. The watchdog, which now reports the runtime's
  `HP2_STAGE` (enabled for the Vita) and each profile section's time while frames stop, shows
  the menu tick running, the intro movie decoding about 27 frames a second, and no frame
  presented. The MV3 decode costs about 33 ms a movie frame (blocks 21-22 ms, Huffman 6-7 ms,
  the rest 6-7 ms). The intro (512x256, about 30 fps) therefore takes the whole main thread.
  Every step is late, and the runtime does not present while the simulation is behind
  (main.cpp, `simulationBehind`), so the screen keeps the frame from 15 s. The earlier
  "black screen" and save-dialog stops were most likely the same spiral.
- First speed-up: the full 8x8 transform and its residual form (`IDCT`, `IDCTAdd`) have a
  NEON path. It uses the same wrapping 32-bit products, sums and arithmetic shifts, four lanes
  at a time, and clamps by saturation when the block is inside the clamp table's range (the
  scalar path, which throws, otherwise). Checked bit for bit: 400,000 random blocks through
  both paths (x86 scalar against ARM NEON under qemu-arm) give the same bytes and the same
  148,675 exceptions. On the console the block stage went from 21.8 to 16.8 ms a movie frame,
  not enough: the intro still spirals.
- With the intro skipped (Start presses through `test_hold.txt`), the menus run at 42-44 ms
  a frame (`present` 15-16 ms of it: texture uploads 5-7 ms, submit 8-11 ms). A quick race
  loads (all offscreen targets: the environment faces, the 256x256 environment image, the
  256x64 mirror), renders correctly (world, sky, cars, HUD, mirror; screenshot g11), and runs
  at about 2-3 fps. Its simulation steps (sim, collision, effects, audio) take more than their
  16.7 ms, so it also spirals for seconds at a time and then recovers.
- The race session ended on its own about 117 s after launch. The log stops mid-line (it is
  flushed every 250 ms), with no terminate line, no error file and no core dump. The screen
  stayed black while AppMgr listed no app (VitaWorks, vwagent 6b3802b). This looks like the
  system ending the process from outside (a GPU fault?). Open: next time run `vwa.py fbdiag`
  at once, and log GXM's state before each frame's submit to find the last good one.
- Next: performance is now the work. The menu/movie path needs the decode well under real time:
  the block stage on worker cores, NEON for the small transforms and the RGBA conversion. The
  race needs the three-core pipeline and the simulation's hot spots. Both need the Vita's other
  two cores, and the step costs measured per section on hardware.

### Vita movies at full speed (7 Dec, about 10:50-11:05Z, runs m1-m3)

- Movie decode on the spare cores (`SetMovieDecodeThreads`, dctimage.cpp). The game thread
  still reads each macroblock row's Huffman coefficients and DC predictions in order (one bit
  stream, running predictors) into its own row buffer. Two worker threads, and the game thread
  once the bit stream is read, run the transforms and motion copies of every row whose
  coefficients are ready; rows write disjoint pixels and read only the previous frame. The
  RGBA conversion is split into 16-line bands the same way. Errors are rethrown in the serial
  order (a transform error in an earlier row before a Huffman error in a later one). The
  full-block transforms keep their de-zigzag scratch on the stack instead of in the image.
  Mode 0 (shared range statistics) and conversions that can throw stay on one thread. The Vita
  host uses 2 workers (`kMovieDecodeThreads`; test switch `movie_threads.txt`); the other
  platforms keep 0, the unchanged serial path.
- Checked bit for bit: a PC/ARM harness decodes every frame of five movies (the intro, the EA
  logo, the main menu, Hot Pursuit and Options loops; 5,305 frames from the PAL v1.00 disc). It
  gives the same Y/U/V and RGBA hashes as the previous code with 0, 1, 2 and 3 workers, on x86
  and on ARM with NEON under qemu-arm (e.g. intro planes 3292a0fec1c28158, rgba
  cbbfe88bff3f7075). Under qemu, 2 workers take 10.5 to 6.4 ms a frame.
- The GXM renderer takes the PS3's two texture fixes from run 128. The content hash reads eight
  bytes a step in four lanes. Plain one-level 32-bit textures (the movie frames) are copied
  straight into the texture instead of going through the general decoder. The first eight plain
  uploads are compared with the general path: `gxm.plain_check differing_rows=0`.
- On the console (run m2): the intro used to stall (71-113 ms a frame, `present` 31-51 ms).
  It now plays at 17-19 ms a frame, keeping pace with the movie (`mv_frames` 1, no catch-up).
  The decode costs about 6-7 ms a movie frame on the game thread, most of it Huffman.
  Screenshots during movies show bands: `capture` reports `mixed` (about 20 flips while 32
  strips are read), so the bands come from the capture, not from tearing.
- The dumpless end happened again (run m3), this time idle on the title screen at about 94 s,
  with no input. The process stays (ret 0) but is frozen (its framebuffer vblank and the log
  stop, and the watchdog thread too), and AppMgr lists no app. fbdiag and state went to
  VitaWorks (`build/vita/runs/m3_fbdiag.json`).
- The cause was most likely the system's auto-suspend: the game never called
  `sceKernelPowerTick`, and presses through `test_hold.txt` are not input to the system. The
  watchdog now ticks DISABLE_AUTO_SUSPEND once a second (as NFSSE does), and two sessions ran
  past 228 s. A frozen process keeps `eboot.bin` open (uploads fail, 550); relaunching the title
  replaces it.
- Race profile (`tools/vita/race.py`: autopilot, seed 20261202). The Vita host now also logs
  `profile.ms_s`, the superseded captures' bucket; the two add up to the wall time. The
  simulation keeps real time (about 60 steps a second), so a frame shown every 0.4-2 s carries
  25-120 steps, each with its own capture. Per second of race, roughly:
  - superseded captures 40% (capture 64-136, envmap 48-128, scn_walk 27-83, model_vis 23-52 ms
    a presented frame);
  - the draw list 70-140 ms and `present` 40-80 ms a presented frame;
  - the steps themselves (collision movers, effects, surfaces, AI, sound and audio).
- Next: find which parts of a superseded capture later pictures or the simulation depend on (the
  PS2 advanced all of it every frame), and make the rest cheap without changing either; then the
  draw list and `present` on other cores, and the step's hot spots.

### Vita race from 0.4-2 s a frame to 7.4 fps (7 Dec, about 11:40-13:20Z, races B-S)

All on hardware, race.py (autopilot, seed 20261202), the picture checked on screenshots.
Commits 60a4875, f3e430d, 197c703. Per presented frame:

| step | wall ms | fps |
|---|---|---|
| before (RelWithDebInfo) | 580-1270 | 0.8-1.7 |
| scene jobs on 3 cores, lag limit | 330 | 3.0 |
| resident solid strips (GXM) | 191 | 5.2 |
| per-draw state reuse, texture keys, decode | 156 | 6.4 |
| render thread | 135 | 7.4 |

- **Scene jobs.** VitaSDK reports no core count, so the scene jobs ran serially. They now
  use the 3 application cores (`serial_jobs.txt` for an A/B).
- **Lost wakeups.** With the jobs on, the race hung within seconds: the game thread was
  waiting on the pool's completion with both workers asleep, which is a lost wakeup in
  VitaSDK's pthread condition variable. On the Vita, the pool, draw-list, movie and render
  waits now wake every 2 ms (`hp2::NativeSceneWait`).
- **Lag limit.** As on the PS3, at most 4 steps of simulation debt are kept
  (`MaximumSimulationLag`). Without it, the race showed no frame for 5 s and more.
- **Resident strips.** The GXM resident path is the PS3's vertex program unchanged (`hp2_rv`:
  same lighting, same truncation; the CPU path stays behind `cpu_strips.txt`). It brought the
  draw list from 151 to 14 ms.
- **Per-draw state.** Each draw reuses the fragment program, texture and default uniform
  blocks when they are unchanged; a reservation serves the draws after it. No artefacts.
- **Texture keys.** Textures are keyed by (texture, pixels, palette) for read-only storage, as
  on the PS3. A 12-buffer frame-swap animation had decoded a frame every frame (5-10 ms).
- **Texture decode.** `DecodeTextureMipRgba` divided the pixel index per texel, and the
  Cortex-A9 has no divide. It now counts rows and columns: loads 2x faster, with 0 differences
  in 3257 decodes (every level of every texture) of the old and new decoder in one headless
  run. 4-bit textures still cost about 80 cycles a texel through the preconverted-layout
  maths: up to 150 ms for 512x1024 at a screen change.
- **Render thread.** As on the PS3: the GXM commands are built after the frame is retired,
  overlapping the next frame (`serial_render.txt` for an A/B).
- **Power.** The tick is SCE_KERNEL_POWER_TICK_DEFAULT. With DISABLE_AUTO_SUSPEND alone, the
  screen turned off during a race without input: screenshots went black and the foreground
  read home.
- **Now, per presented frame:**
  - On the game thread: `present` 27 ms (waiting for the render thread's build and
    retirement), model_vis 13, model_cap 11, superseded captures 30 (capture 8, envmap 7,
    scn_walk 5), steps about 15.
  - On the render thread: build 15-19, submit 26-36 ms (about 4000 draws).
- **Release build.** `build_vita.ps1 -Release` builds O3 + LTO (`build/vita/cmake-fast`,
  `NFSHP2Vita-release.vpk`).
  - Race: 8.4 against 7.3 fps for the default build (119 against 136 ms a frame).
  - sim.check hashes agree through loop 2640.
  - Its link takes about 25 minutes, so day-to-day builds stay on the default.
- **Texture decode, second step.** Preconverted texel addresses are tabled per row (b935a26).
  - Against the original decoder: 3271 decodes (625 preconverted levels), 0 differences.
  - Load time on the Vita: a 512x512 4-bit texture 124 -> 45 ms, 512x1024 246 -> 91 ms.
- **Clock cost on the Vita** (startup probe, 7 Dec): `sceKernelGetProcessTimeWide` 0.7 µs a
  read, `std::chrono::steady_clock::now` 6.4 µs. The profile scopes use the former; the
  frame timing and a few dozen per-frame measurements use the latter (well under 1 ms a frame,
  so not yet worth a clock of our own).
- **Bounds test on NEON** (`ClassifyBoundsNeon`, 7 Dec). About 7500 strip bounds tests a frame
  took 15 ms: 1.7 µs each with the data in cache (about 760 cycles). The cause was not the
  arithmetic: each of the 48 compare flags the scalar test moved from the FPU to the core
  (`vmrs`) waited for the decoupled VFP/NEON pipeline.
  - The arithmetic stays on the VFP (exact IEEE); the outside tests are NEON integer compares on
    the floats' bit patterns, exact for zeros, subnormals, infinities and NaNs; one result moves
    to the core. 1.05 µs a test.
  - Agreement: 1,000,000 random cases (subnormals, zeros, infinities, NaNs mixed in) and a whole
    race with both tests run (`bounds_check` switch, 3.4 million tests), 0 disagreements.
  - Race: strip loops 15 -> 10.6 ms a frame, model_vis 14 -> 10 ms, 131 -> 126 ms a frame.
  - Tried and dropped: the same compares on the core (bit patterns through memory, 1.9 µs);
    NEON float arithmetic with checks that keep it exact around subnormals (2.6 µs: this core
    issues a 128-bit NEON operation every two cycles).
  - A headless x64 callgrind run did not help: the headless demo race draws no world.
- **Strip loop in NEON float** (000aea8): exact when every nonzero input is at least 2^-40 in
  magnitude (no subnormal can then arise); other inputs take the test above. Self-test
  (`bounds_check`): 1,000,000 random cases, 0 disagreements; a checked race, 3.5 million tests,
  0. model_vis 10 -> 9 ms: what is left is memory traffic over the strips.
- **Sampling profiler** (`sample` switch): the game thread's stage marker and the render
  thread's phase marker, about every millisecond, as histograms every 10 s. Race, 7 Dec
  (about 124 ms a frame):
  - game thread: simulation 15-18%, waiting in present 15-24%, world views 408 about 35% (of it
    strip visibility 4111 8-10%, scenery walk 4101 5-7%, strip capture 4113 3%), race cars 428
    8%, sky 406 5%, sound 23 5-6%;
  - render thread: idle 40-63%, GXM draws 21-43%, draw list about 12%.
- **GXM**: the frame's storage is released after the flip (retire 2 -> 0.1 ms); rings four
  times the defaults (the vertex ring filled once a frame and the draw calls waited: submission
  50 -> 28 ms in busy periods). Neither moved the frame time: the game thread is the limit.
- **Music decode off the game thread** (2be9211, all platforms): the speech decoder's worker
  reads and decodes the next jukebox chunk; one chunk in flight per voice while three are
  queued. Vita race: audio_decode 3.03 -> 0.09 ms a frame, `music_dry` 0 over 60 s.
- **Present (stage 50) is the render thread's work before retirement:** build 15 + residents 3
  + copy + texture resolve 2.5 ms, about 21 ms of each frame on the game thread. The build
  already uses a worker (two cores); overlapping it with the next tick would need copies of
  the borrowed objects (see the PS3 note, 1 Dec).
- **Particle step on the job threads: tried, reverted (7 Dec).** A Vita stepper handed ranges of
  the gathered particles to the engine's own step (`help`) on the scene job threads. Same
  seed with and without: all 94 sim.check points (loops 0-2580) agree, but fx_sim and the
  frame rate did not improve (7.90 against 7.97 fps); the gather and hand-off cost what the
  second core saves at about 1,700 particles.
- **Section timing off by default on the Vita** (544fb1f): the profile scopes read a 0.7 us
  clock and cost about 7 ms of a race frame (seeded race, first 30 s: 112.9 ms compiled out,
  120.3 ms on, 115.6 ms with the new flag off). `profile.txt` turns them on; race.py sets it
  unless `--no-profile`. Compare frame times with `--no-profile` (gxm.stats avg_frame_ms).
- **vita-elf-create crash (7 Dec, a7c7485):** the SDK's tool (and the newest official
  Windows snapshot, 2026-12-07) crashed with 0xC0000374 on a build whose code segment ended
  2,636 bytes before the data segment: the tool appends its SCE tables (2,948 bytes) there.
  vita-toolchain built from source with AddressSanitizer in WSL reports "segment 1
  overlaps". `src/host/vita/sce_data_room.ld` skips 8 KB of addresses after the code.
- **Section sampling** (f53d968, `sample`): the game thread's profile section by name, no
  clock read. Race (7 Dec, profiling off): present 15-24 %, model_cap ~10 %, capture
  (EcstasyDisplayFrame's own time) 9-11 %, model_vis 8-10 %, envmap 6-7 %, collision ~9 %
  in all (col_movers 3-4 %, col_capture 2 %, col_find 1.4-2 %), fx_sim 1-4 %.
- **Headless callgrind again (7 Dec):** the attract cycle spends its window in menus (flailer
  text), never long in a race, so it cannot rank simulation costs either.
- **Capture by stage and the HUD (8 Dec, races at 23:29-00:20Z):** the sampler counts the
  capture section's samples by stage (9000000+stage) and splits the UI frame start, the HUD
  layers and the track map (details 42xx at stages 404/417/450/451/453; the track map is now
  stage 453, it ran under 452 before). Race: UI frame start 1.5-1.8 % of the game thread (text
  0.8-1.0), HUD layers 1.2-1.4, track map 1.3 (its markers 1.0). The UI is about 4 % in all,
  with no single hot spot.
- **Scenery capture thresholds (8 Dec, no gain, reverted):** same-solid runs of scenery
  draws go to the job workers from 64 draws and 1024 strips. Lowered to 16/256 and 8/128
  (32 to 4-8 draws a worker): 120.2 and 119.2 ms against 120.6 ms a frame, the same sim.check
  hashes. Runs that short do not pay for the hand-off.
- **Scene job pool waits (8 Dec, `sample.pool` with `sample`):** about 28 pool runs a race
  frame (1,200-2,900 per 10 s); the caller waits 145-300 ms per 10 s for the workers after
  its own share, about 90 us a run and 2-3 ms a frame. One wait in 40 s needed a 2 ms slice:
  lost wakeups are rare. The pool's hand-off is not where the frame goes.
- **Callgrind of the seeded race (8 Dec, 140bf5b):** the headless host walks the menus by
  application state (`HP2_MENU_STEPS="Start,Start,Cross,Cross,Cross*"`, as race.py) into the
  same quick race as the Vita (same sim.check hashes). 15 min of instrumented race (x64,
  virtual clock, one step a frame), instructions inclusive: EcstasyDisplayFrame 68 %, scenery
  33 %, strip visibility 20 % (bounds tests 19 %, nearly all per-strip tests of models across
  the view's edge), cars 11 %, CaptureStrip 11 %, worldDoTimestep 12 %, particle drawing 7 %
  (RenderWorldParticles 5 % exclusive), Seal and AttachSolidPolys 7-9 %, collision 3 %.
  No single hot spot; the frame is spread over visibility, capture and ordering.
- **Strip blocks (8 Dec, measured, dropped):** blocks of 8 adjacent strips tested once by
  their union box, decided only beyond a float-error margin (all corners in front, inside or
  past one plane), would skip the per-strip tests exactly (0 disagreements in 25 million
  blocks). But only 8 % of the blocks decide (1.7 % inside, 6.7 % outside): adjacent strips
  are not close enough in space to pay for the extra test.
- **Superseded captures, other views' scenery (8 Dec):** a catch-up step's capture (no
  geometry, canceled before submission) walked every view's scenery. Only the main view's
  near-detail history and the replacement texture tables of shared solids outlive it, so the
  other views (mirror, environment map) now skip sections without a replacement model; zone
  selection still runs. A/B on hardware (`test` switch `full_superseded` restores the old walk;
  Vita `test.txt` names test switches): 116.1-116.4 against 119.6-119.9 ms a frame, two races
  each, all 95 shared sim.check points equal.
- **NEON matrix transform (8 Dec):** the Vita's VFP runs with flush-to-zero and default NaN
  (FPSCR 0x03000000, logged at start as `session.fpscr`), the only mode NEON arithmetic has, so
  `vectorMatrixTransform` (every matrix product and point transform in the engine) runs its four
  rows in NEON lanes with the scalar code's separate multiplies and adds in the same order: the
  same bits. Seeded race 106.2-106.7 against 109.5-110.1 ms a frame; all 99 sim.check points
  equal to the x64 headless run. Sampler marks 43xx now split the step's particles (walk 5.3 %
  of the game thread, emitter rotations 4.4 %, triggers 2.1 %).
- **Superseded captures, every model (8 Dec):** `EcstasyFrame::SetSuperseded` makes every
  `RenderModel` call of a superseded capture keep only the model state changes (vertex and rigid
  animation, replacement texture tables) and capture no strips: world objects, NIS actors and
  frontend models captured theirs in full before. The replacement-table models ask only whether
  any strip is visible (`ecstasyDetermineVisibleStrips` anyOnly: the classification stops at the
  first visible strip, the same decision). With the scenery skip: 109.5-110.1 against
  116.7-117.0 ms a frame (`full_superseded`), sim.check equal.
- **Overlap: the next step runs while the render thread reads the frame (8 Dec, Vita default).**
  `GxmDevice::SetDeferredRetirement`: SubmitFrame returns at the hand-off; the runtime calls
  `Host::SettleSubmittedFrame` before it touches the frame, captures again, services pending
  loads, changes the game flow's state or retires any resource (`FrameRetireBarrier.hpp`, called
  by `ResourceLoader::RetireResourceFile` and the texture pack unloads). Two things the frame
  borrows changed during a step and are now kept on the game thread:
  - the texture animation step (`UpdateAnimations`) is held back to the settle point, with the
    clock values of the step that scheduled it (nothing in the step reads those views);
  - `EcstasyFrame::Complete` no longer hands the retained Flailer strips back to their pools on
    the render thread (`DeferStripCompletion`): the HUD changes the same pools in the step. That
    race corrupted the heap: a full race crashed in the chase camera's terrain test at loop
    13740; with the fix the same seed ran past loop 19260 with the same sim.check hashes.
  - Check (`test` switch `overlap_check`): every object the frame's commands borrow (polygons,
    particle groups, world strips, strips, textures with sampled pixels, palettes, light
    materials, targets, fog and focus settings) digested at the hand-off and again at retirement.
    Menus, loading and a race: 0 changes in over 1,000 frames once the animations were held back.
  - `no_overlap` restores the wait. Seeded races: 112.6-112.7 against 116.1-116.7 ms a frame,
    all sim.check points equal. The present wait fell from 15 % of the game thread to under 5 %;
    the rest went to contention, as the step now shares the cores with the render thread's build.
- **Next:**
  - a function-level profile of a race (callgrind on the x64 headless demo race; PC sampling
    on the Vita asked of VitaWorks);
  - then the model visibility and capture hot spots, superseded captures, and fewer GXM
    calls per draw.

### Vita race from 8-10 fps to 24 fps average over a full race (17 Dec)

- **Why the owner found the 8 Dec install unplayable, menus and movies included:** it was the
  profile-guided build, compiled without any `-O` flag. A mistyped option left
  `CMAKE_BUILD_TYPE` empty. `build_vita.ps1` now refuses such a build. In a sound build the
  movies and menus hold 60 fps.
- **Pacing.** The PS2 takes one step per picture, 1/60 to 3/60 s long. The port's 60 Hz catch-up
  took up to five steps a picture. The Vita now paces like the PS2 (`MaximumStepIntervals`);
  restored replays, Joylogs and network races keep 1/60 s steps.
- **Benchmark.** `race.py --bench` (switch `even_step`) makes every step 2/60 s, so a seeded race
  draws the same frames in each run; `bench.py` compares two logs and their sim.check hashes. Two
  runs of one build agree within 1%. Without it a race reaches other scenes as its speed
  changes, and runs of one build differ by 5 ms: the first five figures below carry that noise.
- **What made the difference** (ms a frame, seeded race):

  | Change | Before | After |
  |---|---|---|
  | PS2 pacing (fixed 60 Hz steps before) | 104.6 | 78.1 |
  | One specialised fragment program per draw state (GPU bound before) | 78.1 | 52.4 |
  | Commands share matrices and light context; job pool on kernel semaphores | 52.4 | 47.6 |
  | Batches listed per pass; smaller views on the job pool | 47.6 | 39.1 |
  | Prefetch by 32-byte lines (the PPU's 128 before) | 39.1 | 36.4 |
  | Draw list in chunks, read in place (benchmark) | 37.6 | 33.9 |
  | O3 and link-time optimization (benchmark) | 33.9 | 33.1 |
  | Profile-guided, trained on another track (seed 66, benchmark) | 33.1 | 32.4 |

- **Costs measured on the console** (`bench` switch): `steady_clock::now` 6.3 us, process time
  0.4-0.7 us, malloc and free 1 us, a thread-local 0.4 us, a cache miss 0.14 us. A job dispatch
  cost 162-233 us through pthread condition variables, 9-18 us now. `SceKernelThreadInfo::runClocks`
  only advances when a thread is switched out: it does not measure a span.
- **Tried, no gain:** prefetching the lines an append is about to write (1.5% slower).
- **Tried, no gain (18 Dec):** scenery capture handed to the workers in smaller runs (6 draws,
  64 strips, 4 a worker: 1.9% slower) or larger ones (24/256/10 and 48/512/16: 0.5% faster, within
  the benchmark's noise). The thresholds stay at 12/128/6. A sampled race of the profile-guided
  build: the game thread waits for the render thread 2% of the time; scenery capture 9.7%, model
  capture 9.6%, model visibility 8.1% (5400 bounds tests a frame), environment map 6.6% (the
  original face schedule), shadow chains 5.8%.
- **Shaders.** All 204 fragment program variants ship in the package
  (`src/render/gxm/shaders`; `compile_shaders` switch, then `console.py shaders`). They carry their
  source's hash: make them again after a shader change.
- **Release link 5 minutes instead of 25:** GCC's `-flto=auto` ran one job on Windows.
- **Checked:** a 330 s race on the release build: 24.4 fps on average, 10 s windows from 16.6 to
  36.2, 0.97 of real-time speed, memory flat, no fault. The first 75 s alone average 27.5 fps.
  On x64 the simulation equals 15883e2's in five seeded races (sim.check and per-car lines).
- **Replays with the new pacing (18 Dec, x64):** `HP2_FRAME_MS="20,45,33,60,17,38,52"` with
  `HP2_VIRTUAL_CLOCK` paces the headless host as the Vita. Six seeded autopilot races all finished;
  their highlights replayed 3115 sim.check lines, all equal to the recorded ones (fixed steps: 748,
  all equal). With seed 20261202 the autopilot's car wedged itself at (283, -1183, -103) and never
  finished; one fixed-step race of the six (seed 33) was also nearly at a stop when its run ended.
- **PS3 (18 Dec):** builds and races; 39.5 fps average over 215 s of the seeded race.
- **Open: streaks in the PS3 mirror.** In the seeded race (20261202, lap 2, 0:41-0:51) the hills
  across the water show only as bands with sky between them. The 8 Dec build shows the same, so it
  is not from this work. To compare with the PS2 and the Vita.
- Not checked yet: a network race with the new pacing.
- **Left:** the busiest scenes, later in the race, take 50-60 ms. The game thread's time is spread over some 30
  sections of 1-9%.
- **Profile-guided build (18 Dec), the one now installed:** the instrumented O3 build ran a
  330 s training race at 16-20 fps (seed 66; the 8 Dec attempt, without -O, made 1-2). Built
  with that profile: 32.38 ms against 33.08 in the benchmark (-2%), the same simulation hashes,
  menus and movies at 60 fps. `NFSHP2Vita-pgo-use.vpk`. Retrain after code changes.
- **Pause (18 Dec):** pausing in a race keeps the scene behind the menu (39 fps); resuming works.
- **The autopilot's car can wedge itself for good (cause found, 18 Dec; original AI logic).**
  Seed 20261202 wedged once on the Vita and once in eight x64 runs with `HP2_FRAME_MS`; with 1/60 s
  steps that race finished on x64 and the PS3. A trace of the wedged run (pacing 17,50 ms): the car
  stood at a police road block in AIActionAvoidRoadBlock (kind 8, priority 600) from loop 6152 on.
  That action ends only 15 m past the block or when the block empties
  (`driverAIActionRoadBlockComplete`), and the recovery action (priority 500) is only considered
  under a current action of priority 500 or less (`aiDriverCreateAction`), so a car pinned
  against the block never reverses. In the other runs the recovery action reversed the car out of
  trouble as it should (e.g. loops 4670 and 8315). The steps of up to 3/60 s make the contact more
  likely, and the PS2 takes such steps too. Left as the original behaves; a player reverses by hand.
- **Network race with the new pacing (x64 pair, HP2_FRAME_MS=33):** 207 sim.check lines agree.

### Vita sound: harsh treble and crackle (18 Dec)

- **Report.** On the Vita, music and the intro movies (the EA logo most of all) sounded as if too
  much treble were applied, with cracks; the same on headphones; other games and the PS3 fine.
- **Cause: one output buffer.** The audio thread mixed every 256-frame grain into a single PCM
  buffer and gave it to `sceAudioOutOutput` each time. The call returns once the port has taken
  the buffer, while the hardware is still reading it, so the next grain overwrote samples still
  playing. Now two buffers alternate (as SDL's Vita backend does), and the float to 16-bit
  conversion clamps (`src/host/vita/vita_main.cpp`, 4adb20d). The `audio_dump` switch copies
  the samples before the hand-off, which is why the dumps sounded right. Confirmed fixed by the owner (20 Dec).
- **Ruled out on the way:**
  - Movie audio layout: the AVI `01wb` chunks hold 0x8000 bytes a channel; left and right
    correlate at 0.99, other layouts about 0.
  - Movie rate: 43622 Hz (0xAA66) as in both the US and PAL ELFs (stored at 0x2381b0); every AVI
    on the disc has the audio data that rate needs (the 485 s intro: 369 chunks needed, 373 there;
    48 kHz would need 406).
  - The Vita's mix itself: its dumps are bit-identical to the x64 headless host's for the EA logo
    movie and the menu music.
  - Output level: the `audio_gain` switch (dB, -40 to 0) lowers the output for listening tests.
- **Resampler: the SPU2's 4-tap Gaussian interpolation** in place of linear (4b1b7d7), with
  DuckStation's 512-entry table (every phase's weights sum to 0x7F7F-0x7F81). Against linear:
  12-16 kHz -38.9 to -42.1 dB, 16-24 kHz -41.4 to -46.2 dB, the rest unchanged. Voices carry their
  last three frames across buffer and loop boundaries. Vita cost: the worst grain 3.1 ms of
  5.3 (2.8 linear), after converting PCM to float directly instead of through tables (fa707ea;
  the tables stay on the PPU). PS3 (19 Dec, seed 20261202, 150 s): 58-90 ms of mixing a second at
  13-24 voices against about 55 with linear (run 190), no underruns, 24.7 ms a frame (40.5 fps).
- **Race clipping is the PS2's too:** the race mix reaches full scale (100-1300 clipped samples per
  5 s). A voice volume of 0x3FFF is a gain of 1.0 here (`nativeCoefficients`), as on the SPU2
  (the register doubled, then a 15-bit shift), and the SPU2 sums voices with 16-bit saturation, so
  the PS2 clips the same mix. Left as is.
- **Profile-guided build retrained (19 Dec)** with the sound changes: training race seed 66,
  330 s; benchmark 32.57 ms a frame against 34.56 for the O2 build of the same code (-6%), the
  same simulation hashes, movies at 60 fps. Installed.
- **Where the profile-guided build's time goes (20 Dec, sampled race, seed 20261202, 200 s):** the
  render thread is idle 36-44% of the time (GXM commands 36-45%, draw list 7-10%, textures 7-9%),
  so the game thread sets the frame rate. Game thread: simulation 16-23%, scenery strip capture
  (4104) 7-15%, light contexts (4103) 4-9%, race cars 6-11%, scenery tree walk (4101) 5-7%,
  stage 447 4-7%, scenery 4113 4-7%, 4111 2-7%, sound 3-5%; the rest under 3% each.
- **Name:** every build shows "Need for Speed: Hot Pursuit 2" (Vita LiveArea, PS3 XMB, Windows
  window and setup dialog; 77f6fc7).

### What vita-nfshp2 does, and what we take (analysis, 7 Dec)

It renders through vitaGL plus its own direct GXM path. Three threads (game, gather,
GXM submit + audio) run on the three cores, with LTO and optional PGO and strict FP. Its own
notes still record dips below 30 fps in pursuits.

Reusable, picture unchanged (in expected-gain order):
1. Submit pipeline on three cores: game capture, draw-list gather, GXM submit, with packets
   double-buffered (late flips 40 to 7).
2. Lean GXM draw loop: state set only on change, a fragment program cached per
   (shader, blend), instanced draws, a ring of three vertex/index streams.
3. No `sceGxmFinish` or readback inside a frame (intervals over 42 ms: 354 to 35).
4. LTO with strict FP (`-ffp-contract=off -fno-fast-math`), PGO later, and inlining of the
   engine's small maths helpers (physics substep -30%).
5. Exact parallelism: AI and traffic mover steps, collision capture and particle preparation
   on helper threads, committed in the original order and checked with state hashes.
6. Exact GPU work cuts:
   - drop the alpha test where every sampled texel passes;
   - affine UVs only where every vertex has q == 1;
   - a 32 MB parameter buffer, so no partial renders;
   - skip the scissor for full-target rectangles.
7. Memory:
   - kernel memory blocks for allocations of 1 MB or more (fragmentation);
   - `ATTRIBUTE2=12` (extended user memory);
   - one shared copy of each decoded resource;
   - reuse of per-frame scratch buffers.
8. Texture and geometry prewarm behind the loading screen; music decoding on a worker whose
   priority is raised while it holds shared locks; a cheap clock.

Rejected (they change what the player sees or plays):
- half- or quarter-resolution smoke and dust;
- particle near-fade;
- no particles in the rear-view mirror;
- the dynamic scenery LOD cut;
- reduced AI car detail (no LOD0, no driver, no road shadow);
- the speed-trap "settle" change to the parked cop's behaviour.

To check, not to adopt blindly:
- their specular pow fallback (instead of the PS2 table);
- uploading mip level 0 only;
- the output peak limiter.

Their printf workaround is a per-format `HP2_ZU` macro; ours (`newlib_printf.c`) is more general.
Their shaders compile at run time (players need `libshacccg.suprx`). Our precompiled `.gxp`
files avoid that.

## Phase 3 - PS3

1. Toolchain: ps3toolchain + PSL1GHT, RPCS3 for iteration, real hardware for sign-off.
2. **Big-endian audit.** Every `reinterpret_cast`, `memcpy` into typed structs, union, bitfield
   and file-backed struct in shared code is reviewed; all disc data goes through explicit
   little-endian readers. Audio samples, movie codec, save files and texture pixel words are
   the known hot spots. Saves stay little-endian on disk so they are portable between ports.
3. Host: `src/host/ps3/` - pad, audio port, HDD game-data directory, XMB callbacks
   (quit, system menu), save utility, SPU not required for first playable.
4. Renderer: `src/render/rsx/` - GCM command buffer backend, 1920x1080, vertex and fragment
   programs, DXT textures in video memory, swizzled where it pays.
5. Memory: main budget is the tightest here; push textures and geometry into RSX memory.
6. Performance target: locked 30 fps in race at 1080p, stretch 60 fps. Dense scenery is still below it
   in Quality; Options > Display > Graphics: Performance lifts the heaviest scenes by up to 44 %
   (run 164, progress log).
7. Package as PKG with data on the internal HDD. Done (6 Dec): `tools/ps3/build_ps3_wsl.sh [Release]`
   writes `build/ps3/game/NFHP30001.pkg` with the port's own PARAM.SFO (`src/resources/ps3/sfo.xml`:
   1080p among the resolutions, version 01.00); the game reads the player's disc image from
   `USRDIR/nfshp2.iso` or `/dev_hdd0/PS2ISO/` and shows a system message when there is none.
   Player documentation: `docs/PS3_INSTALL.md`. `ICON0.PNG` stays (AI-made derivative art; the owner's
   decision, 6 Dec).

### Issue 1: stutter in films, menus and races on another console (31 Dec)

A CECH-4204A with the PAL disc (SLES 50731) stuttered everywhere, at 720p and in Performance too.
The owner's console plays the same disc (v1.00) with v1.0.1 at 58.5 fps in the film, 53.7 in the
menus (loading included) and 44.0 in the seeded race (20261202, autopilot), at 1080p.

Up to v1.0.1 the game, render and reader threads wrote and flushed nfshp2.log themselves under one
lock (`io.read.begin/end` alone up to 60 writes a second in films and in the menus, whose background
is a film), and the game thread tried to open test files that do not exist about 24 times a second.
That is free on the owner's disk. A test-only build with 20 ms added to every write of the log
reproduced the report; the fix (lines go to memory, the watchdog thread writes them and looks for the
test files; no `io.read` lines) removed it. PAL v1.00, 1080p, average fps / worst 5 s / long frames:

| Build, added delay | Film | Menus | Race |
|---|---|---|---|
| v1.0.1, 0 ms | 58.5 / 48.1 / 21-50 ms | 53.7 / 35.8 / 25-50 ms | 44.0 / 35.4 / 24-45 ms |
| v1.0.1, 20 ms | 51.9 / 37.5 / 162-203 ms | 43.4 / 20.1 / 154-306 ms | 31.1 / 10.4 / 216-512 ms |
| fixed, 20 ms | 58.7 / 49.9 / 24-40 ms | 54.8 / 36.9 / 22-90 ms | 46.6 / 40.8 / 22-54 ms |

(Long frames: without the first 5 s of each part and the two loading windows of the menus.)
Not proven: that the reporter's storage is that slow. The reporter's nfshp2.log of v1.0.1 would show it (the
time between lines during a film, `write_stage` in nfshp2_watchdog.txt).

### Issues 2 to 4: split screen, player names, language (1 Jan)

Reported on v1.0.2 with the PAL disc. Checked with PAL v1.00, on the PS3 at 1080p and headless.

- **2, player two stuck after player one finishes.** The hosts got one menu flag for both ports, taken
  from player one; when he finished, player two's driving input was dropped. Player two could then
  never finish, and a finished player's Start works only once all players have finished (original rule).
  Player two's own Start did pause in the old build. Now each port follows its own player. The same
  fault existed in network races for the client, whose pad was read through player one's registrations.
- **3, player two's name and gender.** They accept only port 1, as in the original (PAL 24D5C0, 24D660),
  which the PS3 host never fed in the menus. Screens that separate the players
  (`FlailerScreenConfig::separatePlayers`) now keep two pads on two ports there, and port 1 goes to the
  pad that is pressed. On Windows the ports were already fixed; the Vita has one player.
- **4, language.** The save's language replaced the one chosen on the startup screen. The original keeps
  the chosen one (PAL 245DB0). Discs without that screen still use the save's.

Tests: the word `pad` in `test_hold.txt` / `test_hold2.txt` makes them simulated controllers in slots 5
and 6; headless reads the same files from `HP2_HOLD_DIR`. The autopilot drives player one only.

## Phase 4 - Finish

- PC-only features removed from console builds (launcher, keyboard binding screens, PC
  graphics options); the original PS2 option screens return.
- Split-screen, replays, memory-card flows, all languages and both disc regions verified.
- Soak tests, load-time work, final packaging and install documentation.

**PS3 status (6 Dec, runs 166-190, all at 1080p, USA disc):**
- PC settings pages: left out of console builds (`HP2_PC_OPTION_PAGES`, options.cpp); Options shows
  the PS2 screens. The PS3 package is 84 KB smaller. PS3, Vita and Linux builds pass.
- Missing-disc message: shown and confirmed on hardware (run 168). At first Cross did nothing: the
  wait loop flipped about 1,000 times a second and the system dialog never took the press; it now
  waits 1/60 s per frame. `test_nodata.txt` (console.py `nodata on`) simulates a missing image.
- Saves: Save, Load and a first start without a save work (runs 169-170). A damaged save used to
  show a cut-off developer message and block saving for the session, with no way out on a
  console. Console builds now move it aside as `*.damaged` (kept), load the backup or start a new
  save, and say so in a short notice in six languages (runs 173-174); console error boxes get
  text that fits.
- Languages: all six language files are on the USA disc; French, German, Italian, Spanish and
  Swedish menus checked by setting the profile's language (run 175). The USA release hides the
  language menu, as on the PS2.
- Replays: the race ends, its highlights play behind the results for minutes, and View Replay plays
  the whole race with its controls (runs 176-180). The run-62 restore failure is gone (fixed by the
  byte-order work of run 130).
- Split screen: two players through `test_hold2.txt` (second pad; console.py `hold2`). Fixed: in
  two-player Select Car both previews used the whole 4:3 menu area, so player one's car covered
  player two's and the top half stayed empty (upstream code, also on PC); each now takes its half
  (run 189). Racing works with both views and HUDs; 29-30 fps standing, 24-34 fps driving.
- Load times: the first screen 2.6 s after launch; a race loads in 2.3 s.
- Soak (run 190): two full races with results, highlights and a restart, 26 minutes; 40.4 and
  40.5 fps averages, memory flat after the first race (heap 48 MB, 10.6 MB free), no errors.
- European disc (20 Dec): PAL v1.00 copied to `USRDIR/nfshp2.iso` (it takes priority over
  `PS2ISO`), with the 18 Dec package installed through webMAN (the XMB shows the new name). The game reads `PAL.TAG` and the
  six language files from it, opens on the PAL language screen (60 fps), plays the intro, and runs
  the seeded autopilot race (20261202, 150 s) without an error: 25.98 ms a frame against 24.72 for
  the USA disc's race, audio without underruns. The image was removed afterwards (the console plays
  the USA image from `PS2ISO` again). The rearview mirror in nine of its screenshots shows no
  streaks; the 18 Dec observation (lap 2) stays open until seen again. The
  Save/Load box is titled "Memory Card (PS2)", as the disc's text has it.

### PS2 releases (7 Dec)

The owner supplied every retail release (`_references/ps2`, as CHD; converted to ISO with
`chdman extractcd`). Each was compared with PAL v1.00 record by record (ZDIR hash ID, payload
SHA-1) and run in the headless x64 host: boot, frontend, then 150 s of attract races with
`HP2_RACE_SEED=20261202` and the virtual clock, comparing `sim.check` lines
(`tools/simcheck_compare.py`).

| Release | Serial | Boot ELF | Data vs PAL v1.00 | Headless result |
| --- | --- | --- | --- | --- |
| USA | SLUS-20362 | same as PAL v1.00 | identical, no `PAL.TAG` | reference NTSC run |
| Europe v1.00 | SLES-50731 | 7335b8ed... | reference | reference PAL run |
| Europe v2.00 | SLES-50731 | different build | 147 of 403 records rebuilt: every car model, language files, `CHARACTERSA.BIN`, the B halves of the frontend, global, in-game and track bundles; adds `HotChunk.Tag` | all 43 races agree with v1.00; same files load, no errors |
| Asia | SLPM-65181 | different | 46 records rebuilt (the B bundles and the build stamp), no `PAL.TAG`, two developer save files absent | all 28 races agree with USA |
| Korea | SLPM-67527 | different | identical to Asia | all 28 races agree with USA |

All five are supported: the engine takes its region from `PAL.TAG`, and none needs code of its
own. The two records only on USA and PAL v1.00 (`009f3bb9`, `eb6b5dbe`) are a developer's saved
profiles ("WILLIAM") and are never loaded. Asia and Korea ship the English text and are NTSC.
The PS3 host also finds a `PS2ISO` image by the Asia and Korea serials. A `.chd` must be
converted to `.iso` first (the README says how). PAL v2.00's program changes are not in the
engine (it follows the v1.00 executable, shared with USA); its data runs the same.

The European image is now available, so the PS3 region check above can be done.

## Phase 5 - Owner's queue of 4 Dec 2026 (menus, cross-play)

Owner, 2026-12-04: cross-play (PC, PS3, Vita when done), local like NFSSE/NFS3 and over the internet
through nfs3.xyz. Order of work:

1. In-race menus (pause, pause options, pre-race, end-of-race) on the centred 4:3 canvas; full-screen
   layers still cover 16:9 (`EcstasyUiPlacement::MenuCanvas`, `flailerdb.cpp raceMenuScreen`).
   PS3 run 135: the pause menu sits inside x 120..840 of 960 (the 4:3 canvas) over the 16:9 race.
2. PS3 check of the original PS2 Options screens (consoles already take the PS2 path: `PcPage`
   screens exist only with `services.pcHost`, which only Windows provides).
   Done, run 151 (`build/ps3/runs/run151/o*.png`): Options, Audio (+ Help panel), Controller,
   Configuration (layout E), Display, Player Options, Save/Load ("Memory Card (PS2)" box),
   Player Names with the name keyboard, Credits: all PS2 screens, drawn correctly at 1080p.
   Open question for a PS2 comparison: the Memory Card box shows over black, Credits over the
   dimmed Options screen.
3. Cross-platform determinism, no network. `sim.check` lines (main.cpp; with `HP2_RACE_SEED` /
   `race_seed.txt`): once a second of world time, both generators and a hash of every car's
   position bits; `HP2_SIM_CHECK_CARS` adds a line per car. `tools/simcheck_wsl.sh` runs the
   attract demo headless, `tools/simcheck_compare.py` finds the first difference.
   - Same x86-64 binary twice: the demo's grid differed. `SetupCarsForRace` reseeds from
     `eventRandomSeed`, which the demo took from the shared generator at a time-dependent
     moment; the test seed now sets it too. After that, 3 races x 2 minutes agree.
   - The race world reseeds the shared generator from the test seed at creation (world.cpp).
   - Cameras, speech, pursuit speech filler, driver animation and menu animation draw from
     `vectorPresentationRandomState` (bMath): they run at a different cadence on each machine.
     So do the speech conditions/actions, a car renderer's `randomPhase`, a marker model's
     animation start and every draw in `pursuit.cpp` plus the speech gap in `copmgr.cpp` (radio
     lines; the gap starts when a line finishes playing, and one draw depends on mph/km/h).
   - x86-64 vs big-endian PowerPC (headless under QEMU, glibc): 2 full races of 7200 loops agree
     bit for bit, every car.
   - PS3 vs x86-64 (runs 135-144, quick race, autopilot, `race_seed.txt` 20261202): a seeded race
     now gets the same input everywhere: port 0 is neutral until world loop 1200, with Cross
     at loops 600-602 (joystick.cpp), so the pre-race cameras run undisturbed to the green light
     at loop 962 on both (`camera.prerace` lines). Seeded runs also log every car every 10 loops
     over loops 600-1200 (`sim.car`, `tools/simcar_compare.py`) and each shared-generator draw
     over loops 3000-5200 with its caller (`rng.draw`, `vectorDefaultRandomObserver`), which found
     the pursuit-speech draws. Per-step state hashes then showed a one-ULP velocity difference
     from identical inputs (loop 3314): PSL1GHT's newlib `sqrtf`/`sqrt` are its "mathfp" Newton
     versions, not correctly rounded. `src/host/ps3/ps3_math.c` replaces them with the PPE's
     `fsqrts`/`fsqrt` (IEEE exact; GCC does not emit them for -mcpu=cell). `fp.env` logs a check
     at start-up. `std::hypot` in the simulation became `vectorHypot` (sqrt(a*a+b*b) in double;
     C libraries differ in hypot's last bit).
   - Result (run 150): PS3 and x86-64 agree bit for bit on the whole race, 11307 sim.check lines
     to loop 20520 and 10346 per-car lines. Done. (Vita: GCC emits ARM's vsqrt inline; check
     when its port runs.)
4. Network layer: input lockstep for 2 players (one per machine). The step's event list (the
   19-bit `port<<16|code` values joylog and replays already record) is exchanged and fed through
   `AddLoggedEvent` in seat order on both machines. UDP, broadcast discovery, input delay from
   ping, `sim.check` exchanged as the desync check.
   Done (2026-12-04): `indep/src/net/` socket (Winsock/BSD/PSL1GHT/SceNet), lobby + lockstep
   (`netplay.cpp`), race setup transfer (`netrace.cpp`: the host's quick race or single-race
   challenge becomes a 2-player race, seat 1 = the client's single-challenge car and settings).
   Start: `HP2_NET=host` / `join` / `join:IP`. Each machine draws its own seat full screen
   (layouts 5/6 in `ecstasyViewsApplyMode`), the other seat's HUD is hidden and its own HUD band
   spread over the screen (`flailerdb.cpp`); unplugged-pad pauses are off in a network race.
   `tools/net/headless_pair.sh`: two headless hosts, broadcast discovery, both steering
   differently: 6960 steps at 60/s, no stalls, 15 ms round trip, all 117 sim.check lines agree.
   PS3 start switch: `USRDIR/net.txt` (line 1 as HP2_NET, line 2 as HP2_NET_PEERS; removed by
   `console.py cleanup`). PC tests: `HP2_SKIP_PROFILE_MENU` loads the default profile without
   the PC profile chooser.
   Menus (2026-12-05, option A of the owner's choice): a native "Network" row on the Main Menu
   between World Racing and Options (`NativeMainMenuRow`, mainmenu.cpp; Options moves one row
   down; the Exit text names XMB / LiveArea / Windows per platform). It opens two pages cloned
   from the Options layout on every platform (networkscreens.cpp): Network (Host Game, Join Game,
   Host Online, Join Online, Leave Session; the value column shows Waiting... / NAME joined) and
   Network Games (games found, LAN or Online; then "Waiting for the host"). The Main Menu blurb
   shows the session state. PS3 run 154: host from the menu, WSL client joins, Quick Race, pause
   and Resume, 191 checks agree. Fixed there: a network race started with the other seat's pad
   unplugged (type 255) on each machine, which refused Resume; both ports now start as the same
   connected pad (main.cpp at BeginRace). PS3 run 155: Join Game finds a WSL host (beacons sent
   to the PS3 with HP2_NET_PEERS, since WSL sits behind NAT), joins, waits, and the host's race
   starts by itself; 97 checks agree.
   HUD (run 158): each machine stretches its seat's half-screen HUD over the whole screen; the
   move was decided per polygon, so the race position (digit, suffix, "/N" across the band's
   middle) split between top and bottom. Now `ApplySeatBand` (flailerdb.cpp) moves objects of one
   group whose heights overlap together, by the element's top edge: "7th /8" and "5th /5" at the
   top left on both seats, as in single player; 98 checks agree.
5. LAN tests PC-PC, then PC-PS3.
   PC-PC done (2026-12-04, `tools/net/pc_pair.ps1`): Linux headless host in WSL (GCC) and the
   Windows build (MSVC) joining it over UDP (WSL NAT, 17 ms round trip): 8879 steps, all 148
   common sim.check lines agree. It found three bugs, fixed: (a) the client's ready message,
   the only carrier of its car, sat on the shared send clock, which pings and pongs kept
   resetting, so the host raced alone (lobby messages have their own clock now; the host logs
   `net.solo` with the reason when it must race alone); (b) a due step waiting for the other
   machine counted as catch-up, so the tick's capture loop spun without returning to Poll: both
   machines froze as soon as one started the race before the other (`net::StepKnown`); (c) the
   PC profile chooser held an unattended client before the menus (switch above).
   PC-PS3 done (run 152): the PS3 hosts (`net.txt` = `host:NFSHP2`, menus driven by pad:
   Hot Pursuit, Quick Race, 2-player grid OnurB/Player1), the WSL headless client joins it by
   address through WSL's NAT (`tools/net/wsl_join.sh 192.168.1.200`); PS3 holds R2, the client
   steers. 21377 steps, 30-46 ms round trip, no stalls at 27-40 fps on the PS3, all 357 common
   sim.check lines agree (to loop 21360). Items 3-5 together: PS3, x86-64 Linux and Windows
   race the same race.
6. Internet play through nfs3.xyz (NFS3's `src/online/online.c` design: WebSocket lobby, binary
   relay, build tag).
   Built (2026-12-04), not yet tested end to end: `indep/src/net/online.cpp` (lobby client ported
   from NFS3: rooms list, auto room "NFSHP2 PS3/Vita/PC port" or a room code, resume after a
   drop), `tls.cpp` (mbedTLS 3.6.8 in `third_party/mbedtls`, TLS 1.2 client, Let's Encrypt roots),
   `tcp.cpp` (non-blocking TCP: Winsock, BSD, PSL1GHT). While online, `SocketSend`/`SocketReceive`
   use the relay instead of UDP: a member's 6-byte room id is its `Address`, a broadcast goes to
   every member, so the lobby, setup and lockstep run unchanged. Lobby build tag
   `nfshp2-port-1:nfshp2-lockstep-1`. Start: `HP2_ONLINE=auto` (or a room code) with `HP2_NET`;
   `HP2_ONLINE_NAME`, `_PASSWORD`, `_SERVER`; PS3 `net.txt` line 3. Builds on Windows, Linux
   and the PS3. The TLS handshake and HTTP exchange with nfs3.xyz work, but its lobby (`/net`)
   answered 503 to every client that evening, NFS3's own included (confirmed by the NFS3 session:
   down at the server). Test when it is back: `HP2_ONLINE=auto bash tools/net/headless_pair.sh`,
   then PC-PS3.
7. Vita, when its port is done.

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
