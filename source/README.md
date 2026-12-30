# Source code

The source of **Battle of Z Static Decompilation**. If you use any of it, credit **SayaModding** and link to
[the project page](https://github.com/SayaModding/battle-of-z-static-decompilation).

This builds the **whole, original game**, without mods. The game's own code is not stored here: a tool generates all of
it on your PC, and only from **your own legally obtained copy** (USA disc, BLUS31314, version 01.00). Any other file is
refused.

| Folder | Contents |
|---|---|
| `generate/` | Checks your copy, then generates the game's code from it |
| `port/` | Start-up code, game-specific fixes and the build files |
| `runtime/` | Files changed or added on top of [ps3recomp](https://github.com/sp00nznet/ps3recomp) at commit `749182e` (v0.16.0). MIT licence, see `runtime/LICENSE` |
| `setup/BoZSetup/` | The setup window (C#, .NET 10). It makes `EBOOT.elf` from your disc folder or disc image |

## Building

> **Not fully tested yet.** The check of your copy and the first generation steps are tested. Generating the main code,
> building the full game and running it from this source are not. The released versions are built separately.

You need Windows 10 or 11, Visual Studio 2022 Build Tools, LLVM (clang-cl), CMake, Ninja, Python 3.11 or newer and
plenty of free disk space.

1. Get ps3recomp at commit `749182e` and copy the contents of `runtime/` over it. Install its Python packages:
   `pip install -r requirements.txt`.
2. Make `EBOOT.elf` from your own copy with the setup program.
3. Generate the game's code:
   `python generate/generate_game_code.py --game path\to\EBOOT.elf --sdk path\to\ps3recomp`
4. Build: `port\build.bat path\to\EBOOT.elf path\to\ps3recomp`

**Do not share** `port/recompiled`, `port/spu`, `port/generated_tables` or `EBOOT.elf`: they come from the game.

## Not included

- **Game data and game code.** They belong to the game's rights holders.
- **PlayStation keys.** Built from this source, the setup reads them from an `app_keys.txt` you provide.
- **Mods**, and the online tunnel (`runtime/libs/network/np_cloud.c` is a stand-in that always stays offline).

Released versions also contain optional extras that are not part of this source.
