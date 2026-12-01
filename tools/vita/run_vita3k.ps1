# Install build/vita/NFSHP2Vita.vpk into Vita3K, run it for a while and print the game log.
# The disc image must already be at %APPDATA%\Vita3K\Vita3K\ux0\data\nfshp2\nfshp2.iso.
# Vita3K comes from the NFSSE project's tools (read-only use).
param(
    [int]$Seconds = 90,
    [string]$Vita3K = 'C:\Projects\NFSSE-Dev\build\vita3k\app\Vita3K.exe',
    [string]$EmulatorLog = "$env:TEMP\nfshp2_vita3k.log"
)
$ErrorActionPreference = 'Stop'
$titleId = 'NFHP20001'
$ux0 = "$env:APPDATA\Vita3K\Vita3K\ux0"
$app = "$ux0\app\$titleId"
$data = "$ux0\data\nfshp2"

Add-Type -AssemblyName System.IO.Compression.FileSystem
if (Test-Path $app) { Remove-Item -Recurse -Force $app }
[IO.Compression.ZipFile]::ExtractToDirectory((Resolve-Path "$PSScriptRoot\..\..\build\vita\NFSHP2Vita.vpk"), $app)
Remove-Item "$data\nfshp2.log", "$data\nfshp2_error.txt" -ErrorAction SilentlyContinue

$p = Start-Process -FilePath $Vita3K -ArgumentList '--frontend', 'sdl', '-r', $titleId `
    -WorkingDirectory (Split-Path $Vita3K) -RedirectStandardOutput $EmulatorLog -PassThru
$deadline = (Get-Date).AddSeconds($Seconds)
while ((Get-Date) -lt $deadline -and -not $p.HasExited) { Start-Sleep -Milliseconds 500 }
$alive = -not $p.HasExited
if ($alive) { Stop-Process -Id $p.Id -Force; Start-Sleep 2 }
"still running after ${Seconds}s: $alive"
"=== game log ($data\nfshp2.log)"
if (Test-Path "$data\nfshp2.log") { Get-Content "$data\nfshp2.log" }
if (Test-Path "$data\nfshp2_error.txt") { "=== error file"; Get-Content "$data\nfshp2_error.txt" }
