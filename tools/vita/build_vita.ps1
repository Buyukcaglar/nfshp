# Configure (first time) and build the PS Vita target: build/vita/cmake/eboot.bin, NFSHP2Vita (the
# unstripped ELF for tools/vita/coredump.py) and NFSHP2Vita.vpk (also copied to build/vita/).
# Needs VitaSDK (default: the NFSSE project's copy, read-only use) and MSYS2's cmake and ninja.
param(
    [string]$VitaSdk = 'C:/projects/NFSSE-Dev/build/toolchain/vitasdk',
    [string]$Msys = 'C:\msys64\ucrt64\bin',
    [string]$BuildType = 'RelWithDebInfo'
)
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path "$PSScriptRoot\..\..").Path
$build = Join-Path $root 'build\vita\cmake'
$env:VITASDK = $VitaSdk
$env:PATH = "$Msys;$VitaSdk\bin;$env:PATH"
if (-not (Test-Path (Join-Path $build 'CMakeCache.txt'))) {
    & cmake -S $root -B $build -G Ninja "-DCMAKE_TOOLCHAIN_FILE=$VitaSdk/share/vita.toolchain.cmake" `
        "-DCMAKE_BUILD_TYPE=$BuildType" -DHP2_ENABLE_VULKAN=OFF
    if ($LASTEXITCODE) { throw "cmake configure failed ($LASTEXITCODE)" }
}
& ninja -C $build
if ($LASTEXITCODE) { throw "build failed ($LASTEXITCODE)" }
Copy-Item (Join-Path $build 'NFSHP2Vita.vpk') (Join-Path $root 'build\vita\NFSHP2Vita.vpk') -Force
Get-Item (Join-Path $build 'eboot.bin'), (Join-Path $root 'build\vita\NFSHP2Vita.vpk') | Select-Object Name, Length, LastWriteTime
