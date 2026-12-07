# Configure (first time) and build the PS Vita target: build/vita/cmake/eboot.bin, NFSHP2Vita (the
# unstripped ELF for tools/vita/coredump.py) and NFSHP2Vita.vpk (also copied to build/vita/).
# -Release builds the version to hand out instead: Release (O3) with link-time optimization in
# build/vita/cmake-fast, copied to build/vita/NFSHP2Vita-release.vpk. About 15% faster in a race
# (7 Dec: 8.4 against 7.3 fps, identical sim.check hashes), but its link takes about 25 minutes,
# so day-to-day builds stay on the default.
# Needs VitaSDK (default: the NFSSE project's copy, read-only use) and MSYS2's cmake and ninja.
param(
    [string]$VitaSdk = 'C:/projects/NFSSE-Dev/build/toolchain/vitasdk',
    [string]$Msys = 'C:\msys64\ucrt64\bin',
    [string]$BuildType = 'RelWithDebInfo',
    [switch]$Release
)
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path "$PSScriptRoot\..\..").Path
if ($Release) {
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
if (-not (Test-Path (Join-Path $build 'CMakeCache.txt'))) {
    & cmake -S $root -B $build -G Ninja "-DCMAKE_TOOLCHAIN_FILE=$VitaSdk/share/vita.toolchain.cmake" `
        @options -DHP2_ENABLE_VULKAN=OFF
    if ($LASTEXITCODE) { throw "cmake configure failed ($LASTEXITCODE)" }
}
& ninja -C $build
if ($LASTEXITCODE) { throw "build failed ($LASTEXITCODE)" }
Copy-Item (Join-Path $build 'NFSHP2Vita.vpk') $vpk -Force
Get-Item (Join-Path $build 'eboot.bin'), $vpk | Select-Object Name, Length, LastWriteTime
