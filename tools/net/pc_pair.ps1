# LAN test PC-PC (docs/PORTING_PLAN.md Phase 5, item 5): Linux headless host in WSL (scripted menus,
# seed 20261202) and the Windows build joining it over UDP. Opens a 960x540 game window for ~3 min.
# Then: tools/simcheck_compare.py on build/net/pcpair/host.log and win.norm.log (Windows log, prefix removed).
$ErrorActionPreference = 'Continue'
$out = 'C:\Projects\nfshp2\build\net\pcpair'
Remove-Item -Recurse -Force $out -ErrorAction SilentlyContinue; New-Item -ItemType Directory -Force "$out\win" | Out-Null
Copy-Item 'C:\Projects\nfshp2\build\net\profile.json' "$out\win\profile.json" -ErrorAction SilentlyContinue  # optional seed profile
$wslIp = (wsl.exe -d Ubuntu-24.04 -u root -- hostname -I).Trim().Split(' ')[0]
$hostJob = Start-Job { wsl.exe -d Ubuntu-24.04 -u root -- bash /mnt/c/Projects/nfshp2/tools/net/wsl_host.sh }
Start-Sleep 3
$env:HP2_NET = "join:$wslIp"; $env:HP2_SKIP_PROFILE_MENU = "1"
$iso = 'C:\Projects\nfshp2\_references\ps2\Need for Speed - Hot Pursuit 2 (USA).iso'
$p = Start-Process -FilePath 'C:\Projects\nfshp2\vs2022\bin\x64\Release\NFSHP2.exe' -PassThru -WorkingDirectory "$out\win" `
     -ArgumentList @('--data', "`"$iso`"", '--no-configurator', '--profile', "`"$out\win`"", '--windowed', '--width', '960', '--height', '540', '--skip-movies')
Remove-Item Env:HP2_NET, Env:HP2_SKIP_PROFILE_MENU
"windows pid $($p.Id), joining $wslIp"
Wait-Job $hostJob -Timeout 600 | Out-Null; Receive-Job $hostJob
Start-Sleep 12   # the Windows side sees the host leave (net.lost after 10 s)
if (-not $p.HasExited) { Stop-Process -Id $p.Id -Force; 'closed the Windows game' }
wsl.exe -d Ubuntu-24.04 -u root -- cp /root/build/pcpair/headless.log /mnt/c/Projects/nfshp2/build/net/pcpair/host.log
(Get-Content "$out\win\NFSHP2_log.txt") -replace '^seq=\d+ \S+ pid=\d+ tid=\d+ session_ms=', ' ' | Set-Content -Encoding utf8 "$out\win.norm.log"
python -I C:\Projects\nfshp2\tools\simcheck_compare.py "$out\host.log" "$out\win.norm.log"
