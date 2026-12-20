# Installing the PS Vita version

This is a native PS Vita port of *Need for Speed: Hot Pursuit 2* (the PS2 version). The package holds
the port's program only. The game itself comes from your own PS2 disc, as a disc image.

## What you need

- A PS Vita or PS TV that runs homebrew (HENkaku or Enso) with VitaShell.
- A disc image (`.iso`) of your own *Need for Speed: Hot Pursuit 2* PS2 disc. Every release works:
  USA (SLUS-20362), Europe v1.00 or v2.00 (SLES-50731), Asia (SLPM-65181) or Korea (SLPM-67527).
  A compressed image (`.chd`) must be converted to `.iso` first (for example
  `chdman extractcd -i game.chd -o game.cue -ob game.iso`).
- About 3.2 GB free on `ux0:` for the image.
- `NFSHP2-v1.0-Vita.vpk` from a release.

## Install

1. Copy the `.vpk` to the Vita (USB or FTP in VitaShell) and install it from VitaShell. The game
   appears as **Need for Speed: Hot Pursuit 2** (title ID `NFHP20001`).
2. Copy the disc image to `ux0:data/nfshp2/nfshp2.iso` (create the `nfshp2` folder if needed).
3. Start the game. Without a disc image it says where to put it.

The image is read in place and never changed.

## Controls

The Vita has no L2, R2, L3 or R3 buttons, but the game's controller layouts use them (gear shifts,
the horn and Hot Pursuit actions). The rear touchpad stands in for them: its upper left and right
quarters are L2 and R2, its lower left and right quarters L3 and R3. The Vita has no analog
triggers, so the layouts that accelerate with an analog trigger are not offered.

## Files

Saves and the log (`nfshp2.log`, useful for bug reports) are kept in `ux0:data/nfshp2/`.

## Uninstall

Delete the bubble from the LiveArea. Delete `ux0:data/nfshp2/` too to remove the disc image and saves.
