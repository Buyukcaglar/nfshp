# Installing the PS3 version

This is a native PS3 port of *Need for Speed: Hot Pursuit 2* (the PS2 version). The package holds
the port's program only. The game itself comes from your own PS2 disc, as a disc image.

## What you need

- A PS3 that can install homebrew packages (custom firmware or HEN).
- A disc image (`.iso`) of your own *Need for Speed: Hot Pursuit 2* PS2 disc. Every release works:
  USA (SLUS-20362), Europe v1.00 or v2.00 (SLES-50731), Asia (SLPM-65181) or Korea (SLPM-67527).
  A compressed image (`.chd`) must be converted to `.iso` first (for example
  `chdman extractcd -i game.chd -o game.cue -ob game.iso`).
- `NFHP30001.pkg` from a release, or built yourself (see below).

## Install

1. Copy `NFHP30001.pkg` to a USB stick, or to `/dev_hdd0/packages/` over FTP.
2. On the XMB, open **Game > Package Manager > Install Package Files** and install it. It appears
   as **Need for Speed: Hot Pursuit 2** under Game.
3. Put the disc image where the game looks for it. Either:
   - copy it to `/dev_hdd0/game/NFHP30001/USRDIR/nfshp2.iso`, or
   - leave it in `/dev_hdd0/PS2ISO/` (where webMAN keeps PS2 images), named with
     `Hot Pursuit 2` or its serial (`SLUS-20362`, `SLES-50731`, `SLPM-65181`, `SLPM-67527`).
4. Start the game. Without a disc image it shows a message saying where to put it.

The image is read in place and never changed.

## Display and settings

- The game renders at **1080p**. Only if your display does not offer 1080p does it use 720p, then
  480 lines, then 576 (a PAL TV on the standard-definition output).
- **Options > Display > Graphics** chooses between:
  - **Quality**: the full picture.
  - **Performance**: a steadier frame rate. Scenery textures use simpler shading, in which the RSX
    picks their detail levels itself, so distant foliage can look slightly softer. It helps most in
    dense scenery, by up to about 45%. The resolution stays the same.

  If the frame rate still drops in heavy scenes, switching off **Rearview Mirror** on the same page
  saves about another 10%.

  The choice applies at once and is kept for the next start.
- **Options > Display > Screen** is the shape of your TV, **16:9** (the default) or **4:3**. With 4:3
  the race, the menus and the films keep their proportions on a 4:3 TV: at 480 or 576 lines the
  picture fills the screen; in the 1080p and 720p modes, whose signal is always 16:9, it is the
  middle of it, with black borders at the sides.
- Saves and the Graphics and Screen settings are kept in `/dev_hdd0/game/NFHP30001/USRDIR/save/`. Each save
  also keeps the previous one as a backup. If the save is damaged, the game keeps it as
  `profile.json.damaged`, loads the backup (or starts a new save if there is none) and says so.

## Reporting a problem

Add `nfshp2.log` and `nfshp2_watchdog.txt` from `/dev_hdd0/game/NFHP30001/USRDIR/` to the report
(over FTP, or copied to a USB stick with a file manager), taken right after the session that showed
the problem: the next start replaces them.

## Network play

**Main Menu > Network** hosts or joins a two-player race on the local network, or online through
nfs3.xyz. Other PS3s and PCs running this port can join.

## Uninstall

Delete **Need for Speed: Hot Pursuit 2** from the XMB (Triangle > Delete). This also removes saves and any disc
image copied into `USRDIR`. An image in `/dev_hdd0/PS2ISO/` stays where it is.

## Building the package

The build runs in WSL 2 (Ubuntu) as root, from the repository at `/mnt/c/projects/nfshp2`:

1. Build dependencies:
   `apt-get install autoconf automake bison flex texinfo libncurses-dev libgmp-dev libmpfr-dev
   libmpc-dev libelf-dev libssl-dev ninja-build libtool libtool-bin python-is-python3 python3-dev
   cmake gcc-14 g++-14 nvidia-cg-toolkit`
2. The toolchain, once (about two hours). On Ubuntu releases whose GCC is 15 or newer, build it with
   GCC 14:
   `CC=gcc-14 CXX=g++-14 bash tools/ps3/build_toolchain_wsl.sh`
   then `CC=gcc-14 CXX=g++-14 bash tools/ps3/build_threads_wsl.sh`
3. The game and package: `bash tools/ps3/build_ps3_wsl.sh Release`. The package is written to
   `build/ps3/game/NFHP30001.pkg`.
