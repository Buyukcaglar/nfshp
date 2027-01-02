cmake_minimum_required(VERSION 3.24)
project(NFSHP2 LANGUAGES C CXX)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(PS3)
    # newlib hides C99/POSIX functions (snprintf, trunc, hypot...) under strict ANSI.
    set(CMAKE_CXX_EXTENSIONS ON)
    # One TOC for the whole program. With full TOCs the GOT (>64 KB) is split into
    # several TOC groups, and libgcc's unwinder for this target (unlike Linux's) cannot
    # restore r2 when a throw crosses groups: the catch block runs with the wrong TOC and
    # the thread hangs or dies. -mminimal-toc gives each object one TOC slot pointing at
    # its own address table, so the shared TOC stays well under 64 KB. (This target has
    # no -mcmodel.)
    add_compile_options(-mminimal-toc)
    # Link-time optimization: small functions inline across source files (vector, matrix and
    # curve helpers, Require). Measured in run 82: per-unit costs within 1-2% of run 81's (strip
    # capture and visibility, draw list, batch loop, mover step), so it is off by default.
    option(HP2_PS3_LTO "PS3: link-time optimization (inlining across source files)" OFF)
    if(HP2_PS3_LTO)
        # No FP contraction anywhere then, not only in the game libraries: a game function
        # inlined into the host's code must keep its separately rounded operations.
        add_compile_options(-ffp-contract=off)
    endif()
    # Diagnostic build: record the game thread's call chain (src/host/ps3/ps3_trace.cpp)
    # so a fault, which the retail kernel reports only as a vanished thread, can be located.
    option(HP2_PS3_FUNCTION_TRACE "Instrument function entry/exit on PS3" OFF)
    if(HP2_PS3_FUNCTION_TRACE)
        add_compile_options(-finstrument-functions
            "-finstrument-functions-exclude-file-list=/usr/local/ps3dev,src/host/ps3/ps3_trace")
        add_compile_definitions(HP2_PS3_FUNCTION_TRACE=1)
    endif()
else()
    set(CMAKE_CXX_EXTENSIONS OFF)
endif()
if(VITA)
    # Code scheduled for the Vita's Cortex-A9 (VitaSDK's default tuning is generic ARMv7-A).
    # Instruction choice and results are unchanged: VFPv3 has no fused multiply-add.
    add_compile_options(-mtune=cortex-a9)
    # Link-time optimization: small helpers inline across source files. No FP contraction
    # anywhere then (as on the PS3), so inlined game code keeps separately rounded operations.
    option(HP2_VITA_LTO "PS Vita: link-time optimization" OFF)
    if(HP2_VITA_LTO)
        add_compile_options(-ffp-contract=off)
    endif()
    # Profile-guided optimization (tools/vita/build_vita.ps1 -Pgo): "generate" builds counters
    # that the game writes to ux0:data/nfshp2/pgo.bin (src/host/vita/vita_pgo.cpp), "use"
    # builds with them. Code layout, inlining and branch order only: FP stays as above.
    set(HP2_VITA_PGO "" CACHE STRING "PS Vita PGO: empty, generate or use")
    if(HP2_VITA_PGO STREQUAL "generate")
        # The counters stay in the program (section gcov_info): no libgcov file I/O on the Vita.
        # VitaSDK's libgcov has no value or time profilers: edge counts only. Plain counter
        # updates: atomic 64-bit ones ran the game at 1 fps; a few lost counts between threads
        # do not change a profile.
        add_compile_options(-fprofile-generate -fprofile-update=single -fprofile-info-section=gcov_info
            -fno-profile-values -fno-profile-reorder-functions)
        add_link_options(-fprofile-generate)
    elseif(HP2_VITA_PGO STREQUAL "use")
        # Code no training run reached is optimized as without a profile; -fprofile-correction
        # smooths the counts the training threads raced on (plain counter updates). Hot code is
        # what ran at least sum_max / hot-bb-count-fraction times; sum_max is the audio mixer's
        # sample loop, which runs in real time while the instrumented game made 1-2 frames a
        # second: with the default fraction (10000) almost all game code was "cold" (optimized
        # for size, nothing inlined). Hot here: anything run 100 times or so. (The build judged 5
        # times slower on 8 Dec also lacked any -O flag, so the default was never measured fairly.)
        set(HP2_VITA_PGO_USE -fprofile-use -fprofile-correction -fprofile-partial-training -fno-profile-values
            -fno-profile-reorder-functions --param=hot-bb-count-fraction=10000000)
        add_compile_options(${HP2_VITA_PGO_USE} -Wno-missing-profile -Wno-error=coverage-mismatch)
        add_link_options(${HP2_VITA_PGO_USE})
    endif()
endif()

if(MSVC)
    # C++ implementations behind the retained C ABI propagate exceptions.
    # Remove CMake's default /EHc promise before target-specific flags apply.
    string(REPLACE "/EHsc" "/EHs" CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
endif()

# Platform services and resource archive support.
add_library(NFSHP2Core STATIC
    bware/src/bFile.cpp bware/src/bFileE.cpp
    indep/src/lzcompress.cpp

    bware/src/bMemory.cpp
    src/platform.cpp)
target_sources(NFSHP2Core PRIVATE
    bware/src/Strings.cpp
    bware/src/bDebug.cpp
    indep/src/brepeat.cpp
    src/ecstasy/ecstasye.cpp
    src/ecstasy/eenvmape.cpp
)

target_include_directories(NFSHP2Core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src" "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/indep/inc")

# Game logic and native runtime services.
add_library(NFSHP2Engine STATIC
    bware/src/bList.cpp

    indep/src/racecoordinator.cpp
    indep/src/trackedcontroller.cpp

    indep/src/carsounds.cpp
    indep/src/carsoundengine.cpp
    indep/src/carsoundtires.cpp
    indep/src/choppersound.cpp
    indep/src/soundscape.cpp
    indep/src/weatherman.cpp

    indep/src/trackpath.cpp
    indep/src/physicscar.cpp


    indep/src/timer.cpp

    indep/src/terraintype.cpp

)
# Runtime modules and their typed dependencies.
target_sources(NFSHP2Engine PRIVATE
    indep/src/cameramover.cpp
    indep/src/zonecameras.cpp
    indep/src/rumble.cpp
    indep/src/trackrouteeditor.cpp
    indep/src/copdriver.cpp
    indep/src/copmgr.cpp


    indep/src/joystick.cpp
    indep/src/eastereggs.cpp
    indep/src/stomper.cpp
    indep/src/roadblock.cpp
    indep/src/spacefiller.cpp
    indep/src/ghostcar.cpp
    
    indep/src/realcontroller.cpp
)

# Network races (indep/inc/NetPlay.hpp).
target_sources(NFSHP2Engine PRIVATE indep/src/net/socket.cpp indep/src/net/netplay.cpp indep/src/net/netrace.cpp)
# Online play through the nfs3.xyz lobby (indep/src/net/Online.hpp): WebSocket over TLS, mbedTLS
# (third_party/mbedtls, a TLS 1.2 client configured by indep/src/net/tls_config.h).
target_sources(NFSHP2Engine PRIVATE indep/src/net/online.cpp indep/src/net/tls.cpp indep/src/net/tcp.cpp)
file(GLOB HP2_MBEDTLS_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/mbedtls/library/*.c")
add_library(NFSHP2Tls STATIC ${HP2_MBEDTLS_SOURCES})
target_include_directories(NFSHP2Tls PUBLIC third_party/mbedtls/include indep/src/net)
target_compile_definitions(NFSHP2Tls PUBLIC MBEDTLS_USER_CONFIG_FILE="tls_config.h")
if(WIN32)
    target_link_libraries(NFSHP2Tls PUBLIC ws2_32 bcrypt)
endif()
target_link_libraries(NFSHP2Engine PUBLIC NFSHP2Tls)

target_sources(NFSHP2Engine PRIVATE
    bware/src/bMath.cpp
    bware/src/bMatrix.cpp
    bware/src/bQuaternion.cpp
    bware/src/bVector.cpp
    indep/src/aerodynamics.cpp
    indep/src/animateddriver.cpp
    indep/src/aicarcontroller.cpp
    indep/src/aiplan.cpp
    indep/src/aiutil.cpp
    indep/src/bodydamage.cpp
    indep/src/cardamage.cpp
    indep/src/car.cpp
    indep/src/rewardsystem.cpp
    indep/src/carinfo.cpp
    indep/src/carloader.cpp
    indep/src/trackgraph.cpp
    indep/src/scenery.cpp
    indep/src/worldobject.cpp
    indep/src/fernflattener.cpp
    indep/src/terraineffects.cpp
    indep/src/texture.cpp
    indep/src/resourceloader.cpp
    src/ecstasy/elighte.cpp
    src/sune.cpp
    src/skye.cpp
    indep/src/munitions.cpp
    indep/src/speech/speechfn.cpp
    indep/src/ecstasy.cpp
    indep/src/hudanim.cpp
    indep/src/language.cpp
    indep/src/gameflow.cpp
    indep/src/joylog.cpp
    indep/src/Config.cpp
    indep/src/main.cpp
    bsound/src/bRegion.cpp
    src/demodisc.cpp
    bsound/src/bDriver.cpp
    bsound/src/bSound.cpp
    bsound/src/bJukebox.cpp
    bsound/src/bSample.cpp
    indep/src/MoviePlayer/cyclicbuffer.cpp
    indep/src/MoviePlayer/huffman2.cpp
    indep/src/MoviePlayer/dcttable.cpp
    indep/src/MoviePlayer/codec.cpp
    indep/src/MoviePlayer/dctimage.cpp
    indep/src/MoviePlayer/ringbuffer.cpp
    indep/src/MoviePlayer/dctblock.cpp
    indep/src/MoviePlayer/mv3codec.cpp
    indep/src/MoviePlayer/mv3codecdecomp.cpp
    indep/src/MoviePlayer/movieplayer.cpp
    src/ecstasy/eenveffectse.cpp
    indep/src/frontendscreens/mainmenu.cpp indep/src/frontendscreens/networkscreens.cpp
    cmn/SPCHlog.c
    cmn/SPCHrule.c
    cmn/SPCHsamp.c
    bsound/src/bSegment.cpp
    indep/src/queuedfile.cpp
    indep/src/frontendscreens/options.cpp
    indep/src/frontendscreens/nameentry.cpp
    indep/src/frontendscreens/racesetup.cpp
    indep/src/frontendscreens/joystickconfiguration.cpp
    indep/src/frontendscreens/frontendeffects.cpp
    indep/src/frontendscreens/frontend.cpp
    indep/src/barricade.cpp
    indep/src/speech/conversions.cpp
    indep/src/sound.cpp
    indep/src/sound3d.cpp
    indep/src/smokeable.cpp
    indep/src/eventtree.cpp
    indep/src/speechnoise.cpp
    indep/src/speech/mgr.cpp
    indep/src/speech/fsm.cpp
    indep/src/speech/state.cpp
    indep/src/speech/transition.cpp
    indep/src/speech/action.cpp
    indep/src/speech/nfsfsm.cpp
    indep/src/frontendscreens/campaigntrees.cpp
    indep/src/frontendscreens/rewardview.cpp
    indep/src/frontendscreens/feanim.cpp
    indep/src/frontendscreens/helpmenu.cpp
    indep/src/frontendscreens/selectcar.cpp
    indep/src/frontendscreens/replayscreen.cpp
    indep/src/frontendscreens/selecttrack.cpp
    indep/src/speech/sedwedge.cpp
    cmn/SPCHrslv.c
    cmn/SPCHbank.c
    cmn/SPCHrand.c
    cmn/SPCHinit.c
    cmn/spchevnt.c
    cmn/spchpick.c
    src/acidfxe.cpp
    indep/src/nis.cpp
    indep/src/player.cpp
    src/care.cpp
    indep/src/trafficteleporter.cpp
    indep/src/soundcollision.cpp
    indep/src/sound3dsample.cpp
    indep/src/characterinfo.cpp
    indep/src/eanimations.cpp
    indep/src/eanimationsolid.cpp
    indep/src/cameracoordinator.cpp
    indep/src/carcollisiondetect.cpp
    indep/src/carstate.cpp
    indep/src/chopper.cpp
    indep/src/collision.cpp
    indep/src/collisionbody.cpp
    indep/src/componentphysics.cpp
    indep/src/contact.cpp
    indep/src/integrable.cpp
    indep/src/cop.cpp
    indep/src/coputil.cpp
    indep/src/drivetarget.cpp
    indep/src/drivingchoice.cpp
    indep/src/drivinglocation.cpp
    indep/src/engine.cpp
    indep/src/eventmanager.cpp
    indep/src/fred.cpp
    indep/src/replay.cpp
    indep/src/demomodereplay.cpp
    indep/src/flailerdb.cpp
    indep/src/fmenus.cpp
    indep/src/helisheet.cpp
    indep/src/mellowmover.cpp
    indep/src/point.cpp
    indep/src/polyhedra.cpp
    indep/src/psychodriver.cpp
    indep/src/pursuit.cpp
    indep/src/quickspline.cpp
    indep/src/race.cpp
    indep/src/raceparameters.cpp
    indep/src/realdriver.cpp
    indep/src/rigidbody.cpp
    indep/src/skids.cpp
    indep/src/spikestrip.cpp
    indep/src/spline.cpp
    indep/src/suspension.cpp
    indep/src/table.cpp
    indep/src/track.cpp
    indep/src/trackroute.cpp
    indep/src/trafficdriver.cpp
    indep/src/volumetree.cpp
    indep/src/voronoiclip.cpp
    indep/src/wheel.cpp
    indep/src/world.cpp
    src/ecstasy/emathe.cpp
    src/joysticke.cpp
)





target_sources(NFSHP2Engine PRIVATE
    bsound/src/bEffect.cpp
    bsound/src/bVoice.cpp
    cmn/spabort.c
    cmn/spdprint.c
    cmn/sptick.c
    cmn/sputil.c
    indep/src/aidriver.cpp
    indep/src/beltmover.cpp
    indep/src/carcontroller.cpp
    indep/src/deliverymover.cpp
    indep/src/frontendscreens/endgamescreens.cpp
    indep/inc/EndGameScreens.hpp
    indep/src/frontendscreens/pausemenu.cpp
    indep/src/frontendscreens/startracescreens.cpp
    indep/src/speech/speechcontext.cpp
    indep/src/trafficcar.cpp
)


target_sources(NFSHP2Engine PRIVATE
    bsound/src/bDriverLowPS2.cpp
    bsound/src/bDriverPS2.cpp
    bsound/src/bSoftwareAudio.cpp
    src/logitechwheel.cpp
)


target_sources(NFSHP2Engine PRIVATE
    indep/src/clans.cpp
    src/texturee.cpp
)

# API-neutral draw list shared by the console renderers (GXM, RSX). Built on every
# platform so the PC build keeps it compiling against the engine's frame contract.
target_sources(NFSHP2Engine PRIVATE src/render/common/draw_list.cpp)


# Individually proven native save/database owners.
target_sources(NFSHP2Engine PRIVATE src/memorycard.cpp src/dbfiles.cpp indep/src/frontendscreens/memcardscreens.cpp)
target_sources(NFSHP2Engine PRIVATE indep/src/camera.cpp)

target_sources(NFSHP2Engine PRIVATE
    indep/src/trackmap.cpp
)

target_include_directories(NFSHP2Engine PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src" "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/indep/inc")
target_link_libraries(NFSHP2Engine PUBLIC NFSHP2Core)
if(WIN32)
    target_compile_definitions(NFSHP2Core PUBLIC UNICODE _UNICODE)
    if(MINGW)
        target_link_libraries(NFSHP2Engine PUBLIC xaudio2_8 ole32 uuid)
    else()
        target_link_libraries(NFSHP2Engine PUBLIC xaudio2 ole32)
    endif()
endif()
# Native PC float32 arithmetic: retain explicit expression ordering without
# strict software-conforming FP state-machine overhead or unsafe fast-math.
foreach(target IN ITEMS NFSHP2Core NFSHP2Engine)
    if(MSVC)
        target_compile_options(${target} PRIVATE /fp:precise)
    else()
        target_compile_options(${target} PRIVATE -ffp-contract=off -fno-fast-math)
    endif()
endforeach()

foreach(target IN ITEMS NFSHP2Core NFSHP2Engine)
    if(MSVC)
        target_compile_definitions(${target} PRIVATE _CRT_SECURE_NO_WARNINGS)
        # C-linkage engine entry points implemented in C++ can propagate exceptions.
        target_compile_options(${target} PRIVATE /W4 /WX /EHsc- /utf-8)
        set_property(TARGET ${target} PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -Werror)
        if(MINGW AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
            # Keep layout/observer members and virtual slots. Clang 23
            # diagnoses these more broadly than the required GCC/MSVC gates.
            # All other diagnostics remain errors in this auxiliary cross-build.
            target_compile_options(${target} PRIVATE -Wno-unused-const-variable
                -Wno-unnecessary-virtual-specifier -Wno-unused-private-field
                -Wno-unused-but-set-global)
        endif()
    endif()
endforeach()

option(HP2_ENABLE_VULKAN "Build the physical Vulkan graphics backend" ${WIN32})
if(HP2_ENABLE_VULKAN)
    include(cmake/Vulkan.cmake)
    target_compile_definitions(NFSHP2Core PUBLIC HP2_ENABLE_VULKAN=1)
    target_link_libraries(NFSHP2Core PUBLIC Vulkan::Vulkan)
endif()
if(WIN32 AND HP2_ENABLE_VULKAN)
    target_link_libraries(NFSHP2Core PUBLIC shell32 user32 gdi32 comctl32 uuid)
    enable_language(RC)
    add_executable(NFSHP2 WIN32 src/platform.cpp src/resources/NFSHP2.rc)
    target_include_directories(NFSHP2 PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src/resources")
    target_compile_definitions(NFSHP2 PRIVATE HP2_APPLICATION_ENTRY=1)
    if(MSVC)
        target_link_libraries(NFSHP2 PRIVATE NFSHP2Engine NFSHP2Core)
    else()
        target_link_libraries(NFSHP2 PRIVATE "$<LINK_GROUP:RESCAN,NFSHP2Engine,NFSHP2Core>")
    endif()
    if(MSVC)
        target_compile_options(NFSHP2 PRIVATE /W4 /WX /EHsc- /utf-8)
        set_property(TARGET NFSHP2 PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    else()
        target_link_options(NFSHP2 PRIVATE -municode)
    endif()
    add_custom_command(TARGET NFSHP2 POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/third_party/SDL2/lib/x64/SDL2.dll" "$<TARGET_FILE_DIR:NFSHP2>/SDL2.dll"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/third_party/SDL2/LICENSE.txt" "$<TARGET_FILE_DIR:NFSHP2>/SDL2-LICENSE.txt"
        COMMENT "Copying the native SDL2 controller runtime")
endif()

# Standalone resource utility: no renderer, audio runtime or Python dependency.
# A desktop tool only; console builds do not include it.
if(NOT VITA AND NOT PS3)
    add_subdirectory(tools/archive)
endif()

# Verification is available only in a development checkout.
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/Development.cmake")
    option(HP2_BUILD_TESTS "Build development verification tools" OFF)
    if(HP2_BUILD_TESTS)
        include(tests/Development.cmake)
    endif()
endif()

# PS Vita application (VitaSDK). Configure with the SDK's vita.toolchain.cmake.
if(VITA)
    include("$ENV{VITASDK}/share/vita.cmake" REQUIRED)
    set(HP2_VITA_TITLE_ID "NFHP20001")
    set(HP2_VITA_VERSION "01.00")
    add_executable(NFSHP2Vita src/host/vita/vita_main.cpp src/render/gxm/gxm_device.cpp src/host/newlib_printf.c
        src/host/vita/vita_threads.c src/host/vita/vita_pgo.cpp)
    if(HP2_VITA_PGO STREQUAL "generate")
        target_compile_definitions(NFSHP2Vita PRIVATE HP2_VITA_PGO_GENERATE=1)
    endif()
    target_compile_options(NFSHP2Vita PRIVATE -Wall -Wextra -Werror)
    target_link_libraries(NFSHP2Vita PRIVATE
        -Wl,--start-group NFSHP2Engine NFSHP2Core -Wl,--end-group
        SceGxm_stub SceShaccCg_stub_weak SceAudio_stub SceCtrl_stub SceTouch_stub SceDisplay_stub ScePower_stub SceAppMgr_stub SceLibKernel_stub SceSysmem_stub
        SceNet_stub SceNetCtl_stub SceSysmodule_stub
        # libstdc++ decides whether threads exist from weak pthread symbols;
        # a static link must pull the whole library in for std::thread to work.
        -Wl,--whole-archive pthread -Wl,--no-whole-archive m)
    # VitaSDK's newlib lacks C99 %zu/%td/%jd too (src/host/newlib_printf.c).
    target_link_options(NFSHP2Vita PRIVATE
        -Wl,--wrap=printf,--wrap=fprintf,--wrap=sprintf,--wrap=snprintf
        -Wl,--wrap=vprintf,--wrap=vfprintf,--wrap=vsprintf,--wrap=vsnprintf
        # Threads created without attributes get a 1 MB stack (src/host/vita/vita_threads.c).
        -Wl,--wrap=pthread_create
        # Room for vita-elf-create's tables after the code segment (see the script).
        "-Wl,-T,${CMAKE_CURRENT_SOURCE_DIR}/src/host/vita/sce_data_room.ld")
    set_property(TARGET NFSHP2Vita APPEND PROPERTY LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/host/vita/sce_data_room.ld")
    if(HP2_VITA_LTO)
        set_property(TARGET NFSHP2Core NFSHP2Engine NFSHP2Vita PROPERTY INTERPROCEDURAL_OPTIMIZATION ON)
        # The --wrap implementations stay ordinary objects.
        set_source_files_properties(src/host/newlib_printf.c src/host/vita/vita_threads.c
            PROPERTIES COMPILE_OPTIONS -fno-lto)
        # CMake's -flto=auto counts one processor on Windows and links for 25 minutes; the last
        # -flto wins. The jobs run through make (tools/vita/build_vita.ps1 finds one).
        cmake_host_system_information(RESULT HP2_LTO_JOBS QUERY NUMBER_OF_LOGICAL_CORES)
        target_link_options(NFSHP2Vita PRIVATE -flto=${HP2_LTO_JOBS} -ffp-contract=off -mtune=cortex-a9)
    endif()
    vita_create_self(eboot.bin NFSHP2Vita UNSAFE)
    # GXM shaders compiled on a real Vita (ux0:data/nfshp2/shaders) and copied into
    # the repository ship in the package, so the renderer also runs where the console's
    # shader compiler is absent (Vita3K, consoles without libshacccg.suprx).
    file(GLOB HP2_VITA_SHADERS CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/render/gxm/shaders/*.gxp")
    set(HP2_VITA_SHADER_FILES)
    foreach(shader IN LISTS HP2_VITA_SHADERS)
        get_filename_component(shader_name "${shader}" NAME)
        list(APPEND HP2_VITA_SHADER_FILES FILE "${shader}" "shaders/${shader_name}")
    endforeach()
    vita_create_vpk(NFSHP2Vita.vpk ${HP2_VITA_TITLE_ID} eboot.bin
        VERSION ${HP2_VITA_VERSION}
        NAME "Need for Speed: Hot Pursuit 2"
        # Home-screen bubble; generated from src/resources/AppIcon.png (128x128, 8-bit palette).
        FILE "${CMAKE_CURRENT_SOURCE_DIR}/src/resources/vita/icon0.png" sce_sys/icon0.png
        ${HP2_VITA_SHADER_FILES})
endif()

# Headless host for regression runs on non-Windows desktops, chiefly big-endian PowerPC
# Linux under QEMU (cmake/ppc64-linux.toolchain.cmake, tools/ppc64/run_headless.sh).
if(UNIX AND NOT VITA AND NOT PS3)
    add_executable(NFSHP2Headless src/host/headless/headless_main.cpp)
    target_compile_options(NFSHP2Headless PRIVATE -Wall -Wextra -Werror)
    find_package(Threads REQUIRED)
    target_link_libraries(NFSHP2Headless PRIVATE
        -Wl,--start-group NFSHP2Engine NFSHP2Core -Wl,--end-group Threads::Threads)
endif()

# PS3 application (ps3toolchain + PSL1GHT inside WSL). Configure with cmake/ps3.toolchain.cmake;
# tools/ps3/build_ps3_wsl.sh builds it and packages build/ps3/game/NFHP30001.pkg.
if(PS3)
    # RSX shader programs: compiled at build time by PSL1GHT's cgcomp (needs the NVIDIA
    # Cg runtime, Ubuntu package nvidia-cg-toolkit) and embedded as C arrays.
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    set(HP2_RSX_SHADER_DIR ${CMAKE_CURRENT_BINARY_DIR}/rsx_shaders)
    set(HP2_RSX_SHADER_HEADERS)
    foreach(shader hp2_v.vcg hp2_f.fcg hp2_fog_f.fcg hp2_lean_f.fcg hp2_mod0_f.fcg hp2_mod1_f.fcg hp2_mod2_f.fcg
            hp2_fast0_f.fcg hp2_fast1_f.fcg hp2_fast2_f.fcg
            hp2_part0_f.fcg hp2_part1_f.fcg hp2_part2_f.fcg hp2_fxaa_f.fcg hp2_copy_f.fcg hp2_depth_f.fcg)
        get_filename_component(stem ${shader} NAME_WE)
        get_filename_component(extension ${shader} EXT)
        if(extension STREQUAL ".vcg")
            set(kind -v)
            set(blob ${HP2_RSX_SHADER_DIR}/${stem}.vpo)
        else()
            set(kind -f)
            set(blob ${HP2_RSX_SHADER_DIR}/${stem}.fpo)
        endif()
        add_custom_command(OUTPUT ${HP2_RSX_SHADER_DIR}/${stem}_program.h
            COMMAND ${CMAKE_COMMAND} -E make_directory ${HP2_RSX_SHADER_DIR}
            COMMAND $ENV{PS3DEV}/bin/cgcomp ${kind} ${CMAKE_CURRENT_SOURCE_DIR}/src/render/rsx/shaders/${shader} ${blob}
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/ps3/bin2header.py
                ${blob} ${HP2_RSX_SHADER_DIR}/${stem}_program.h ${stem}_program
            DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/src/render/rsx/shaders/${shader}
                ${CMAKE_CURRENT_SOURCE_DIR}/src/render/rsx/shaders/hp2_mod_f.cgh
                ${CMAKE_CURRENT_SOURCE_DIR}/src/render/rsx/shaders/hp2_fast_f.cgh
                ${CMAKE_CURRENT_SOURCE_DIR}/src/render/rsx/shaders/hp2_part_f.cgh tools/ps3/bin2header.py
            VERBATIM)
        list(APPEND HP2_RSX_SHADER_HEADERS ${HP2_RSX_SHADER_DIR}/${stem}_program.h)
    endforeach()
    # SPU program (run 86): particle projection, built with the ps3toolchain's spu-gcc and
    # embedded like the shaders. -ffp-contract=off: no fused operations (see particle_job.h).
    set(HP2_SPU_PARTICLE_ELF ${HP2_RSX_SHADER_DIR}/particle_spu.elf)
    add_custom_command(OUTPUT ${HP2_RSX_SHADER_DIR}/particle_spu_program.h
        COMMAND ${CMAKE_COMMAND} -E make_directory ${HP2_RSX_SHADER_DIR}
        COMMAND $ENV{PS3DEV}/spu/bin/spu-gcc -O2 -Wall -Wextra -Werror -ffp-contract=off -mdual-nops -fmodulo-sched
            -I$ENV{PS3DEV}/spu/include -o ${HP2_SPU_PARTICLE_ELF}
            ${CMAKE_CURRENT_SOURCE_DIR}/src/host/ps3/spu/particle_spu.c
            ${CMAKE_CURRENT_SOURCE_DIR}/src/host/ps3/spu/digest_spu.c -L$ENV{PS3DEV}/spu/lib -lsputhread
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/ps3/bin2header.py
            ${HP2_SPU_PARTICLE_ELF} ${HP2_RSX_SHADER_DIR}/particle_spu_program.h hp2_particle_spu_program
        DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/src/host/ps3/spu/particle_spu.c
            ${CMAKE_CURRENT_SOURCE_DIR}/src/host/ps3/spu/digest_spu.c
            ${CMAKE_CURRENT_SOURCE_DIR}/src/host/ps3/spu/spu_shared.h
            ${CMAKE_CURRENT_SOURCE_DIR}/src/render/common/draw_digest.h
            ${CMAKE_CURRENT_SOURCE_DIR}/src/host/ps3/spu/particle_job.h tools/ps3/bin2header.py
        VERBATIM)
    add_executable(NFSHP2PS3 src/host/ps3/ps3_main.cpp src/host/ps3/ps3_sbrk.c src/host/ps3/ps3_large_alloc.c src/host/ps3/ps3_math.c
        src/host/newlib_printf.c src/host/ps3/ps3_trace.cpp src/host/ps3/ps3_spu_particles.cpp
        src/host/ps3/ps3_perf_trace.cpp
        src/render/rsx/rsx_device.cpp ${HP2_RSX_SHADER_HEADERS} ${HP2_RSX_SHADER_DIR}/particle_spu_program.h)
    # Capture provenance is informational; a dirty tree is not a reproducible
    # source identity. Record the built ELF hash alongside any hardware capture.
    execute_process(COMMAND git rev-parse --short=12 HEAD WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
        OUTPUT_VARIABLE HP2_PERF_REV OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    execute_process(COMMAND git diff --quiet --no-ext-diff HEAD -- WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
        RESULT_VARIABLE HP2_PERF_DIRTY ERROR_QUIET)
    if(NOT HP2_PERF_REV)
        set(HP2_PERF_REV unknown)
    elseif(NOT HP2_PERF_DIRTY EQUAL 0)
        string(APPEND HP2_PERF_REV "-dirty")
    endif()
    set_source_files_properties(src/host/ps3/ps3_perf_trace.cpp PROPERTIES
        COMPILE_DEFINITIONS "HP2_PERF_SOURCE_REV=\"${HP2_PERF_REV}\"")
    target_include_directories(NFSHP2PS3 PRIVATE ${HP2_RSX_SHADER_DIR})
    # newlib lacks C99 %zu/%td/%jd; src/host/newlib_printf.c rewrites them for every caller.
    target_link_options(NFSHP2PS3 PRIVATE
        -Wl,--wrap=printf,--wrap=fprintf,--wrap=sprintf,--wrap=snprintf
        -Wl,--wrap=vprintf,--wrap=vfprintf,--wrap=vsprintf,--wrap=vsnprintf
        # Blocks of 128 KB and more get their own lv2 pages (src/host/ps3/ps3_large_alloc.c).
        -Wl,--wrap=malloc,--wrap=free,--wrap=realloc,--wrap=calloc,--wrap=memalign)
    set_target_properties(NFSHP2PS3 PROPERTIES SUFFIX ".elf")
    target_compile_options(NFSHP2PS3 PRIVATE -Wall -Wextra -Werror)
    if(HP2_PS3_LTO)
        set_property(TARGET NFSHP2Core NFSHP2Engine NFSHP2PS3 PROPERTY INTERPROCEDURAL_OPTIMIZATION ON)
        # The --wrap implementations (malloc and printf families) and sbrk stay ordinary objects.
        set_source_files_properties(src/host/ps3/ps3_large_alloc.c src/host/newlib_printf.c
            src/host/ps3/ps3_sbrk.c PROPERTIES COMPILE_OPTIONS -fno-lto)
        # Code is generated at the link: the per-object TOC (see -mminimal-toc above) and the
        # contraction rule must hold there too.
        target_link_options(NFSHP2PS3 PRIVATE -mminimal-toc -ffp-contract=off)
    endif()
    target_link_libraries(NFSHP2PS3 PRIVATE
        -Wl,--start-group NFSHP2Engine NFSHP2Core -Wl,--end-group
        # libstdc++ decides whether threads exist from weak pthread symbols;
        # a static link must pull the whole library in for std::thread to work.
        -Wl,--whole-archive pthread -Wl,--no-whole-archive
        rsx gcm_sys io sysutil audio net sysmodule rt lv2 m)
endif()
