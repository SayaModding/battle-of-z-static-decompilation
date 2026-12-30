# Battle of Z Static Decompilation

A static decompilation of **Dragon Ball Z: Battle of Z** (PlayStation 3, USA release, BLUS31314) that runs natively
on Windows. It is the game's own code translated to x86-64 and compiled for Windows, with a new renderer
(Direct3D 12), sound and input layer underneath; it is not an emulator.

This repository contains **no game data**. You need your own copy of that release: the setup reads the game's
data from your game folder, and it stays on your computer.

> **Official source.** This project lives only at
> [github.com/SayaModding/battle-of-z-static-decompilation](https://github.com/SayaModding/battle-of-z-static-decompilation), and it never ships the game's
> data: you need your own copy. Our releases are free and have no ads, accounts or payments.

> **This copy has no online play.** Battle Mode and Co-op work offline only (against the computer); there is no
> online mode, no server connection and nothing is sent over the internet.
>
> **You may modify it freely.** Mods, edits to the launchers, setup and tools, and your own changed versions of
> this release are all allowed and welcome, including sharing them, **as long as you credit SayaModding**.
> See [Modifying](#modifying).

## What works

- The whole game loop: boot, opening movie, menus, saving, story missions and battles, Battle Mode against the
  computer.
- A Direct3D 12 renderer for the game's RSX graphics, with the game's own shaders translated to HLSL. New
  shaders are prepared in the background (several threads) and kept on disk with the graphics card's
  ready-made pipelines (`game\shadercache`, `pipelines.bin`), so the first battles stutter
  a little and later ones don't. While a character's shaders are being prepared it is left out for a moment
  rather than drawn as a black shape.
- The game's frame lock: battles run at the console's 30 frames a second and the speed of the original.
- A display settings menu on **F9** (from 0.1.2): Windowed, Borderless or Full screen, the resolution, and
  the frame rate (30, the original, up to 240: the game keeps its own speed and in-between frames are added;
  a few effects still move at 30). Works with the keyboard or a controller; Alt+Enter switches between
  Windowed and Borderless. Saved in `game\display.ini`.
- Aspect ratio options in the same menu (from 0.1.3): 16:9 (the original, with black bars on other screen
  shapes), Stretch to fill, Zoom to fill (fills the screen without stretching and cuts the edges), or 4:3,
  16:10, 21:9 and 32:9 (the picture stretched to that shape). The game itself still draws a 16:9 picture.
- Picture quality options in the same menu (from 0.1.4): **Render resolution** 1x (720p, the original),
  1.5x, 2x, 3x or 4x (the game really draws at 1080p, 1440p, 4K...; changes right away on Apply; needs a
  stronger graphics card, and falls back to 1x if the card runs out of memory), **FXAA** anti-aliasing,
  **anisotropic texture filtering** up to 16x, and **sharpening** (Catmull-Rom scaling with
  contrast-limited sharpening). Lines stay 1 pixel wide at higher render resolutions.
- The menu has tabs (Display, Picture quality, Save data), works with the **mouse**, and opens on a
  controller with **Start + Select** together (from 0.1.4). The Save data tab installs the 100% save
  (your current save is backed up first) and restarts the game. **Frame rate mode** (from 0.1.8): Fixed
  (the default) always keeps the chosen frame rate; Adaptive steps down evenly (120, 90, 60) when the PC can't
  keep up, so the game keeps its normal speed. Effects made
  of many identical pieces (auras, particles) no longer flicker in the in-between frames.
- Music, voices, sound effects and the opening movie.
- Keyboard and controllers: Xbox controllers, and PS5 (DualSense), PS4 (DualShock 4) and Switch Pro controllers
  natively by USB or Bluetooth (from 0.1.1), with rumble. PlayStation buttons map one to one (Cross is Cross).
  Controllers can be connected while the game runs; the first one is player 1.
- DLC: point the setup at your `keys_0x.edat` files (or your RPCS3 folder) and the DLC characters are there.
- Mods: folders or `.zip` files in the `mods` folder, started with `Play BoZ with Mods.bat`. They are applied
  while the game reads its files, so your game folder is never changed. Several mods are combined into one when
  the game starts: mods that change the same game archive work together, and two mods changing the same table
  (`.gop`) are merged row by row. Modded play keeps its own save (`game\gamedata_mods`), started from a copy of
  your normal save, so a mod cannot break your normal save. See `mods\README.txt` in the release.
- An optional 100% save (everything unlocked) in `Optional - 100% Save`; installing it moves any save you
  already have to a backup folder first.
- `Report a Problem.bat`: checks the PC, starts the game once and writes `problem_report.txt` (nothing is sent
  anywhere) to attach to an issue.
- A **Free camera** tab in the F9 menu (from 0.1.8): fly the camera during a battle, freeze the fight, hide the HUD.
- A **Mods** tab in the F9 menu (from 0.1.8) with two switches:
  - **Skip intro** (on by default): no logos or opening movie, the game starts at "PRESS START".
  - **Japanese soundtrack** (off by default): the Japanese release's music. US copies only have an empty
    placeholder for it, so it needs your own Japanese copy (BLJS10234): run `Add Japanese Music.bat` once and
    pick its folder, then turn the switch on.

Not in this copy: online play. The game's online menus have nothing to connect to, and the program makes no
internet connections.

## Requirements

- Windows 10 / 11, 64-bit.
- A graphics card with Direct3D 12 support.
- A processor with AVX2 (Intel Haswell / AMD Excavator, 2013, or newer). Most of the work is on the processor;
  a recent mid-range CPU is recommended.
- Your own copy of the game: the unmodified **USA disc release (BLUS31314)**, either as a folder with `PS3_GAME`
  inside it (a disc dump) or, from 0.1.6, as a decrypted disc image (`.iso`). DLC is optional.

## Installing a release

Unpack `battle-of-z-static-decompilation-windows-x64.zip` from the [Releases](https://github.com/SayaModding/battle-of-z-static-decompilation/releases)
page into a folder you can write to (not Program Files), and start **`Play BoZ.bat`**. The first time, the setup
window asks for your game folder or disc image and, optionally, your DLC; it checks that the game is the
unmodified USA release, links to your game folder (nothing is copied; a disc image is copied out into the
install folder instead, so it needs about the game's size in free space) and starts the game. After that `Play BoZ.bat` goes
straight in. `Change Game Folder.bat` opens the setup again, for another game folder or after moving the
folder.

Windows may warn that the program comes from an unknown publisher (the files are not signed): More info, Run
anyway. If your antivirus removed `game\BoZRecomp.exe`, restore it and allow it.

Controls on the keyboard: Enter = START, Tab = SELECT, arrows = d-pad, Z = Cross, X = Circle, A = Square,
S = Triangle, Q = L1, W = R1, 1 = L2, 2 = R2. F9 = display settings.

## Layout of a release

| Path | Contents |
|---|---|
| `Play BoZ.bat` | The game, without mods, with your normal save |
| `Play BoZ with Mods.bat` | The game with the mods in `mods`, with its own save |
| `Add Japanese Music.bat` | Copies the Japanese music from your own Japanese copy (for the Japanese soundtrack switch) |
| `game\` | The program and `SDL2.dll` (controllers); your saves (`gamedata`, `gamedata_mods`) and the shader cache are written here |
| `setup\` | The setup window and the problem report |
| `mods\`, `mods_disabled\` | Mods in use, and mods kept but not loaded |
| `tools\` | The mod combiner and the small private Python it runs on |
| `Optional - 100% Save\` | The everything-unlocked save and its installer |

This project was made with the help of AI.

## Source code

[`source`](source) builds the whole original game, without mods. The game's own code is not stored there: a tool
generates it on your PC from your own legally obtained copy, and refuses anything else. See
[`source/README.md`](source/README.md).

## Modifying

This release is fully allowed to be modified. You may:

- make and share mods for it (the `mods` folder, see `mods\README.txt`);
- change the launchers (`.bat`), the setup, the problem report and the mod combiner in `tools\mod_merge`;
- share your own changed versions of the release.

**Credit is required.** If you use this static decompilation, or any part of it, in something you share, credit
**SayaModding** and link to [this page](https://github.com/SayaModding/battle-of-z-static-decompilation).

You don't need to ask first. Your changes are yours. You still need your own copy of the game, and so does
everyone you share with: do not include the game's data.

## Licence

Everything this project made (the launchers, setup, tools and the new Windows side of the program) may be used,
modified and shared by anyone, for any purpose, without asking, as long as SayaModding is credited (see
[Modifying](#modifying)). The mod combiner runs on a private copy of
Python, under the Python Software Foundation License (`tools\python\LICENSE.txt`). PlayStation and Switch
controllers are read through [SDL2](https://www.libsdl.org) (`game\SDL2.dll`, zlib licence,
`game\SDL2-LICENSE.txt`). The game's code inside the
program comes from the game and is not ours to license: it belongs to the game's rights holders.

## Legal

This project is not affiliated with or endorsed by Bandai Namco Entertainment, Shueisha, Toei Animation or the
game's developers. It exists for preservation, study and interoperability, and distributes none of the game's
assets. All rights to the game belong to their owners. You need your own legally obtained copy of the game to
use it.
