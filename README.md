# Need for Speed: Hot Pursuit 2 — Native Port (PC, PS3, PS Vita)

Native ports of the PlayStation 2 game engine (SLES_507.31 \ SLUS_203.62) to Windows x64, the
PlayStation 3 and the PS Vita, based on [NFSHP2_NativePS2Port](https://github.com/Romalu86/NFSHP2_NativePS2Port).
**Original game data is required and is not included:** every platform runs from a disc image (or
the extracted data) of your own PS2 disc.

Every PS2 release is supported: USA (SLUS-20362), Europe v1.00 and v2.00 (SLES-50731), Asia
(SLPM-65181) and Korea (SLPM-67527). Convert a `.chd` image to `.iso` first
(`chdman extractcd -i game.chd -o game.cue -ob game.iso`).

| Platform | Download (Releases) | Guide |
| --- | --- | --- |
| Windows x64 | `NFSHP2-v1.0.1-Windows-x64.zip` | below |
| PlayStation 3 (homebrew) | `NFSHP2-v1.0.1-PS3.pkg` | [docs/PS3_INSTALL.md](docs/PS3_INSTALL.md) |
| PS Vita (homebrew) | `NFSHP2-v1.0.1-Vita.vpk` | [docs/VITA_INSTALL.md](docs/VITA_INSTALL.md) |

## Windows

### Requirements

- Windows x64 and a GPU with Vulkan 1.1+ drivers.
- Your PS2 game data: an ISO, a matching `ZDIR.BIN` / `ZZDATA.BIN` pair, or fully extracted resources.

### Run

Unpack the release next to your game data, or anywhere. The game detects adjacent archives or
extracted resources automatically. With no data detected, select the archive pair, extracted folder
or ISO in the startup dialog, then use the launcher. You can also select the source from the
command line:

```powershell
.\NFSHP2.exe --data "D:\Games\NFSHP2\@ZZDATA"
.\NFSHP2.exe --zzdata "D:\Games\NFSHP2\ZZDATA.BIN"
.\NFSHP2.exe --data "D:\Games\NFSHP2.iso"
```

Keep `SDL2.dll` beside `NFSHP2.exe`. For extracted resources, preserve the full directory, including
`__Unknown`, `__archive` and `NFSHP2_EXTRACTION_MANIFEST.json`. See
[the extraction guide](tools/archive/README.md) for `NFSHP2Unpack` usage.

### Play through RecompLauncher

The release zip carries `recomplauncher.json`: [RecompLauncher](https://recomplauncher.com) installs the
Windows version, asks for your disc image (`.iso`, checked by its serial) and starts the game with it.

### Settings and controls

The launcher provides monitor and video adapter selection, resolution, display mode, texture
filtering, MSAA or SMAA, draw distance, and advanced gameplay options. Use `--configure` to open the
launcher directly or `--no-configurator` to use saved settings.

The launcher, the game-data window and the window title bars and menus follow the Windows light or dark
app mode, and switch when it changes. **About** (in the launcher, or in the game window's system menu)
shows the version, the project link and the licences.

Use **Options → Graphics** for the frame limit, VSync and the FPS display (off by default). Use
**Options → Controls** to configure keyboard, gamepad and steering wheel controls for each player.
The trigger-based gamepad layouts use proportional acceleration, braking and reverse. When a
DualSense is detected, the gamepad menu shows optional adaptive triggers and police radio settings.
Police radio on the controller speaker requires a USB connection and an enabled native Windows audio
endpoint.

Default keyboard controls are **W/S** for accelerate/brake, **A/D** for steering, **Space** for the
handbrake, **C** for camera, **Esc** for pause, **Enter** for confirm and **Backspace** for back.

### Saves and troubleshooting

Profiles, settings and logs are stored in `Saves/` beside the executable. Keep this folder when
updating. For bug reports, include `NFSHP2_log.txt`, any `NFSHP2_error.txt` or crash dump, and the
steps to reproduce the issue. Wine/Proton has not been tested with this build.

### Build

1. Open `vs2022/NFSHP2.sln` in Visual Studio 2022 or later with **Desktop development with C++**.
2. Select **Release | x64** and **Build Solution**.
3. Find `NFSHP2.exe`, `NFSHP2Unpack.exe` and `SDL2.dll` in `vs2022/bin/x64/Release`.

A separate Vulkan SDK, Clang, Python or shader compiler is not required for the Visual Studio build.

## PS3 and PS Vita

See [docs/PS3_INSTALL.md](docs/PS3_INSTALL.md) and [docs/VITA_INSTALL.md](docs/VITA_INSTALL.md)
for installing, controls and building. Both need a console that runs homebrew.

## Network play

**Main Menu > Network** hosts or joins a two-player race on the local network. PCs and PS3s running
this port can race each other.

## Credits

By Onur BUYUKCAGLAR, with Anthropic Claude AI assistance, on the work of Romalu86 and the contributors of
[NFSHP2_NativePS2Port](https://github.com/Romalu86/NFSHP2_NativePS2Port).

<a href="https://recomplauncher.com"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com/assets/press/launcher/badge-light.svg"><img alt="Play with RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="40"></picture></a>

## License

GPL-3.0 (see [LICENSE](LICENSE)). Third-party notices: [SDL2](third_party/SDL2/LICENSE.txt) ·
[Vulkan headers](third_party/vulkan/LICENSE.md) · [Vulkan loader](third_party/vulkan/LICENSE-Loader.txt) ·
[SMAA](third_party/smaa/LICENSE.txt) · [mbed TLS](third_party/mbedtls/LICENSE).
