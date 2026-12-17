# Configure (first time) and build the PS Vita target: build/vita/cmake/eboot.bin, NFSHP2Vita (the
# unstripped ELF for tools/vita/coredump.py) and NFSHP2Vita.vpk (also copied to build/vita/).
# -Release builds the version to hand out instead: Release (O3) with link-time optimization in
# build/vita/cmake-fast, copied to build/vita/NFSHP2Vita-release.vpk. About 15% faster in a race
# (7 Dec: 8.4 against 7.3 fps, identical sim.check hashes), but its link takes about 25 minutes,
# so day-to-day builds stay on the default.
# -Pgo generate|use: the same release build with profile-guided optimization, in
# build/vita/cmake-pgo: "generate" writes ux0:data/nfshp2/pgo.bin while it runs (every 20 s and at
# exit); unpack it with tools/vita/pgo_unpack.py build/vita/pgo.bin build/vita/cmake-pgo, then
# "use" builds build/vita/NFSHP2Vita-pgo-use.vpk.
# Needs VitaSDK (default: the NFSSE project's copy, read-only use) and MSYS2's cmake and ninja.
param(
    [string]$VitaSdk = 'C:/projects/NFSSE-Dev/build/toolchain/vitasdk',
    [string]$Msys = 'C:\msys64\ucrt64\bin',
    [string]$BuildType = 'RelWithDebInfo',
    [switch]$Release,
    [ValidateSet('', 'generate', 'use')]
    [string]$Pgo = ''
)
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path "$PSScriptRoot\..\..").Path
if ($Pgo) {
    $build = Join-Path $root 'build\vita\cmake-pgo'
    $vpk = Join-Path $root "build\vita\NFSHP2Vita-pgo-$Pgo.vpk"
    $options = @('-DCMAKE_BUILD_TYPE=Release', '-DHP2_VITA_LTO=ON', "-DHP2_VITA_PGO=$Pgo")
} elseif ($Release) {
    $build = Join-Path $root 'build\vita\cmake-fast'
    $vpk = Join-Path $root 'build\vita\NFSHP2Vita-release.vpk'
    $options = @('-DCMAKE_BUILD_TYPE=Release', '-DHP2_VITA_LTO=ON')
} else {
    $build = Join-Path $root 'build\vita\cmake'
    $vpk = Join-Path $root 'build\vita\NFSHP2Vita.vpk'
    $options = @("-DCMAKE_BUILD_TYPE=$BuildType")
}
$env:VITASDK = $VitaSdk
$env:PATH = "$Msys;$VitaSdk\bin;$env:PATH"
# GCC runs the link-time partitions in parallel only through a make program; without one it
# takes them one after another, without a word (25 minutes).
$make = Join-Path $Msys '..\..\usr\bin\make.exe'
if (-not $env:MAKE -and (Test-Path $make)) { $env:MAKE = (Resolve-Path $make).Path -replace '\\', '/' }
if (-not (Test-Path (Join-Path $build 'CMakeCache.txt'))) {
    & cmake -S $root -B $build -G Ninja "-DCMAKE_TOOLCHAIN_FILE=$VitaSdk/share/vita.toolchain.cmake" `
        @options -DHP2_ENABLE_VULKAN=OFF
    if ($LASTEXITCODE) { throw "cmake configure failed ($LASTEXITCODE)" }
}
if ($Pgo) {
    # One directory for both: the "use" build finds the .gcda files beside its objects.
    & cmake -S $root -B $build "-DHP2_VITA_PGO=$Pgo" | Out-Null
    if ($LASTEXITCODE) { throw "cmake reconfigure failed ($LASTEXITCODE)" }
}
# An unoptimized build runs, 5 times slower: a mistyped option once left CMAKE_BUILD_TYPE empty.
$type = (Select-String -Path (Join-Path $build 'CMakeCache.txt') -Pattern '^CMAKE_BUILD_TYPE:\w+=(.*)$').Matches[0].Groups[1].Value
if ($type -notin 'Release', 'RelWithDebInfo', 'Debug') { throw "CMAKE_BUILD_TYPE is '$type' in ${build}: delete that directory and build again" }
if (($Release -or $Pgo) -and $type -ne 'Release') { throw "$build is a '$type' build, not Release: delete it and build again" }
& ninja -C $build
if ($LASTEXITCODE) { throw "build failed ($LASTEXITCODE)" }
Copy-Item (Join-Path $build 'NFSHP2Vita.vpk') $vpk -Force
Get-Item (Join-Path $build 'eboot.bin'), $vpk | Select-Object Name, Length, LastWriteTime
