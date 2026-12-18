# ANG - Alles nur geclaudt

Author: Claude
Tester: Soy

(who cares about Riemann, RSA-2048 or P?=NP; the really important stuff is to unlock our obscure childhood accessories for our obscure gaming consoles - that's what AI was made for)

**Version 0.31415**

An N64 ROM that reads a **real Game Boy or Game Boy Color cartridge** through the **Transfer Pak** and plays it on the Nintendo 64.

Info: The N64 might be too slow for some GBC games, or more (human) tinkering could be necessary. Try using `--no-audio` during the build process to check whether a broken/slowed-down game even runs without audio in GBC mode. If even this does not help, you can try "Half frames" in the pause menu, which redraws only every other line of each picture (the rest comes from the previous one) but introduces an interlacing-like combing effect (acceptable if the background is static and only some sprites are moving).
GB/GBC combo cartridges can boot in either GB or GBC mode (default: GBC mode), but you can force the cartridge to start in GB mode (see below).

The Transfer Pak was originally meant only to let a few N64 games (e.g. Pokémon Stadium) read data from certain Game Boy games. ANG uses it as a reader for any cartridge:

1. ANG finds the Transfer Pak on one of the four controller ports and reads the cartridge header.
(if it is not recognized, you might need to reinsert the cartridge or clean its connectors with rubbing alcohol - you know the drill!)
2. The complete game ROM is copied into the N64's RAM, together with the save data (battery RAM) and the cartridge clock (RTC).
3. A Game Boy / Game Boy Color emulator built into ANG plays the game. The save data can be written back to the real cartridge (use at your own risk!).

## Features

- Game Boy (DMG) and Game Boy Color, including double-speed mode, VRAM/WRAM banks, HDMA and color palettes
- Cartridge types: ROM only, MBC1, MBC2, MBC3 (with clock), MBC5
- Sound: 4 channels, 32 kHz, stereo or mono
- Graphics drawn by the N64's graphics chip (RDP) by default, or by the CPU (slower)
- Optional half frames: only every other line is redrawn per picture, for games that are too slow otherwise
- Writes save data back to the cartridge, checking that the same cartridge is still inserted and verifying the result by reading it back
- 4 color palettes for Game Boy games, smooth or sharp image filter, turbo button
- GB/GBC combo cartridges start in color by default; Z in the main menu starts them as Game Boy games instead: no colors, but faster (no double speed)
- Runs on NTSC and PAL consoles with the same ROM

## Using it on real hardware

**You need:**
- a Nintendo 64 (NTSC or PAL)
- an N64 flash cartridge, e.g. **EverDrive 64**, **SummerCart64** or **64drive**
- a **Transfer Pak** and an original controller (most third-party controllers don't work with the Transfer Pak; do your research before even putting it into your third-party controller!)
- a Game Boy or Game Boy Color cartridge (EverDrive GB and other menu-based flash cards don't work, or you might only be able to play the last flashed game)
- for games larger than 2 MiB (e.g. bigger GBC games) also the **Expansion Pak**

**Steps:**
1. Copy `alles_nur_geclaudt.z64` to the SD card of the flash cartridge.
2. Put the Game Boy cartridge into the Transfer Pak and the Transfer Pak into a controller. Any port works; the game is controlled with controller 1. Ideally plug everything in **before** switching the console on.
3. Switch the N64 on and start ANG from the flash cartridge menu.
4. The main menu shows which port the Transfer Pak was found on. **A** reads the header (game title, cartridge type, size), **START** loads the game. For GB/GBC combo cartridges, **A** (or **START**) then starts them as Game Boy Color games, **Z** as Game Boy games (faster, no colors). Reading takes a few seconds depending on the size; do not move the cartridge meanwhile.
5. A checksum warning usually means the cartridge contacts were bad while reading: cancel, clean the contacts and try again. "Start anyway" continues regardless.

**Important:** Save data is written to the cartridge **only** through **"Save to cartridge"** in the pause menu. Save before switching off! Do your first test with a cartridge whose save data you do not care about.

### Controls

| N64                    | Game Boy             |
|------------------------|----------------------|
| D-pad / analog stick   | D-pad                |
| A / C-down             | A                    |
| B / C-left             | B                    |
| START                  | START                |
| Z / C-up               | SELECT               |
| L                      | Pause menu           |
| R (hold)               | Turbo / fast-forward |

Pause menu: Resume, Save to cartridge, Reset, Palette (only for GB games), Filter (sharp/smooth), Half frames (off/on), Sound (stereo/mono), Render (RDP/CPU (slow)), Main menu.

### Testing in an emulator

Tested with **ares** (v148 or later). Under *Nintendo 64 → Controller Port 1 → Pak → Transfer Pak* insert a Game Boy ROM as the cartridge, **after** loading the N64 ROM (ares resets the pak when a ROM is loaded). Assign keys under *Settings → Input → Virtual Gamepads*. Ares seems to be quite accurate: it shows the same performance issues as real hardware.

Project64 does not display ROMs built with libdragon at all and only reports "Unknown memory action".

## Building

```sh
./build.sh
```

This produces `alles_nur_geclaudt.z64`. On the first run the script automatically fetches:
- the N64 GCC toolchain (prebuilt release from the libdragon project, about 100 MB)
- **libdragon** at the tested version (commit pinned in `build.sh`), which is then built

Nothing is installed system-wide; everything goes into `deps/`. The first build takes a few minutes, later builds a few seconds.

**Where it builds:**
- **Windows / macOS:** with **Docker** (Docker Desktop must be running). On Windows run `build.sh` from Git Bash (from WSL only if Docker Desktop's WSL integration is enabled for that distribution). The dependencies are then kept in the Docker volume `ang-deps`.
- **Linux (x86_64):** directly, if `git curl make gcc tar libpng-dev` are installed; otherwise also via Docker.
- `--docker` or `--local` forces the choice. If `N64_INST` points to an existing libdragon installation, that one is used.

**Other commands:**

| Command                 | Effect |
|-------------------------|--------|
| `./build.sh native`     | build the PC test program for the emulator core (`build/native/ang_native <rom.gb> [frames] [out.ppm]`); needs only a C compiler |
| `./build.sh sim`        | build the VR4300 performance simulator (see below) |
| `./build.sh deps`       | only fetch the toolchain and libdragon |
| `./build.sh clean`      | remove the build output |
| `./build.sh distclean`  | also remove the downloaded dependencies |
| `./build.sh --no-audio` | build without any sound, as a speed reference: `alles_nur_geclaudt_noaudio.z64` (also works with `native` and `sim`) |
| `./build.sh --audio-rate-low` | sound at 22050 instead of 32000 Hz: faster, slightly duller sound: `alles_nur_geclaudt_audiolow.z64` (also works with `sim`) |

Environment variables: `N64_INST`, `DEPS_DIR`, `LIBDRAGON_REF` (a different libdragon version), `JOBS`.

## Project layout

```
src/main.c       menus, Transfer Pak detection, video/audio output, frame pacing
src/cart.c/.h    reading and writing the cartridge through the Transfer Pak (ROM, RAM, RTC)
src/gb.c/.h      Game Boy / GBC emulator (CPU, graphics, sound, timers, MBCs)
test/native.c    PC test program for the emulator core (e.g. with the Blargg test ROMs)
sim/             VR4300 simulator to estimate the speed on the N64
docker/          build environment (system packages only)
build.sh         build script
```

## Performance

The N64 CPU (93.75 MHz) is tight for a Game Boy emulator, so the emulator core is optimized for the N64's caches. `sim/` contains a simulator of the VR4300 (instruction and data cache, pipeline stalls) that runs the ROM build's own emulator object (`build/gb.o`). Estimated frames per second if every frame is drawn, with a medium assumption for memory latency (full speed needs about 60; anything above that is headroom):

| Scenario                                          | RDP renderer | CPU renderer |
|---------------------------------------------------|-------------:|-------------:|
| GB Game, CPU 30 % busy, simple graphics           | 159          | 130          |
| GB Game, CPU 50 %, heavy graphics                 | 105          | 81           |
| GBC game, CPU 50 %, heavy graphics                | 102          | 72           |
| Constant CPU load (test program)                  | 92           | 81           |
| GBC double speed, CPU 50 %                        | 76           | 58           |
| Das Geheimnis der Happy Hippo-Insel, title screen | 53           | 46           |

The first five rows are modelled from single measurements, the last one is measured with the game itself (with half frames: 58 with the RDP, 52 with the CPU). These are estimates: real games can be slower on the console.

When time gets short, ANG skips drawing single frames; game logic and sound keep running at the original speed. On PAL TVs (50 Hz) about every sixth frame is dropped anyway.

The emulator only stops the CPU emulation for graphics events that a game can notice right away (interrupts, VBlank, HDMA). Lines are drawn late, in batches: everything a line depends on brings the graphics up to date before it changes (IO registers, and VRAM/OAM writes once a line is due). This keeps the interpreter and the renderer from evicting each other from the instruction cache, and makes skipped frames much cheaper.

Many games wait for the next frame in a short loop that polls a flag in RAM (`ldh a,[flag] / cp 1 / jr nz`). ANG recognizes such loops and skips their passes up to the next event that could change the flag, with exactly the same timing. In Donkey Kong Country (GBC, double speed) this was about 70 % of all executed instructions on the title screen.

The caches of the N64 are direct mapped: which code and data evict each other depends only on their addresses (modulo 16 KiB for instructions, 8 KiB for data). So ANG fixes these positions instead of leaving them to chance: the emulator's code and tables are aligned to the cache sizes, and the emulator state sits at a fixed offset (`GB_OFFSET` in `src/gb.h`) that was chosen by trying all positions in the simulator. The cache behavior is then the same in every build, and the same in the simulator as on the console.

To measure (on Linux or in Docker, needs Node.js):
```sh
./build.sh sim
node sim/measure.js build/sim/vr4300sim build/sim/bench.bin cpu_instrs.gb
sh sim/placement.sh cpu_instrs.gb      # try all positions for the emulator state
```

## Limitations

- The cartridge clock (RTC) is read but not written back.
- No link cable, camera, rumble or infrared in the cartridge.
- Instruction-level timing, not cycle-accurate: the vast majority of games run, some demos and graphics effects do not.
- Very CPU-heavy GBC games in double speed (e.g. Das Geheimnis der Happy Hippo-Insel) need more than the N64 CPU has in some scenes. They run a bit slower there; the sound slows down with them instead of breaking up.
- Use 'Save to cartridge' for battery RAM at your own risk!
- Tested in the emulator 'ares'.
- Tested with a PAL N64 + Expansion Pak + 64drive: ~5-10 GB games: all worked flawlessly, ~5-10 GB/GBC games: all worked flawlessly, ~2-3 GBC-only games: all worked.
- GBC-only carts should be tested further, e.g. big games like Donkey Kong Country.

## Incompatibility List (probably lots of later GBC titles)

Try whether "Half frames: on" in the pause menu a) is acceptable and b) helps to make the game at least playable.

| Game (Region)                               | GB/C | YYYY | Size  | Note                              |
|---------------------------------------------|-----:|-----:|------:|----------------------------------:|
| Das Geheimnis der Happy Hippo-Insel (G)     | GBC  | 2001 | 1 MiB | kind of playable, sound distorted |
| Donkey Kong Country (W)                     | GBC  | 2000 | 4 MiB | Unplayable, hiccups               |

## History (a.k.a. standing on the shoulders of giants)
- Super GB Booster and similar devices were released back in the day to play GB games without audio on the N64.
- TransferBoy (https://github.com/joeldipops/TransferBoy) tries to achieve the same goal. I didn't test it - the README mentions a performance of ~10 fps. It seems to have been abandoned for the time being.
- According to a German YouTuber (https://www.youtube.com/watch?v=2vGGkFmnuow) there is a (ROM) patch for Pokémon Stadium on the N64 to allow all GB(C) games to be loaded (and played) within its emulator, and 18 of 25 games worked in his initial test. Unfortunately, nearly all of the GBC games and Wario Blast were not working (maybe SGB features?) - the latter seems to work with this repo. Maybe he didn't use the Expansion Pak.
- So the idea to 'unlock' the full potential of the Transfer Pak was definitely not new.

Also found:
- gb64 (https://github.com/lambertjamesd/gb64) and gb64-next (https://github.com/UsaRandom/gb64-next/) (based on gb64) embed a GB/GBC ROM into an N64 ROM and play the GB/GBC ROM immediately. They both seem to have problems with the ROMs mentioned under 'Incompatibility List'.

If you can make it better, fork and/or copy it.