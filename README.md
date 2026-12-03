# CarnEvil Retraumatised

An unofficial fan project, not affiliated with or endorsed by Midway Games or Warner Bros.
Interactive Entertainment. CarnEvil is their trademark. This repository contains no game code
or data: you bring your own copy of the game.

A native port of CarnEvil (Midway, 1998, Seattle arcade hardware) by static recompilation:
the game's own MIPS code is translated to C ahead of time and linked against a runtime that
stands in for the arcade board. Builds come in this order: macOS, then Linux (including WSL2),
then PlayStation 4 Linux, the machine the project exists for, where emulation is too slow for
full speed.

Status: **playable on macOS, with sound.** Milestones M0 (extraction and analysis), M1 (the
recompiler: all of `GAME.EXE` translated to C, checked against MAME) and M2 (the runtime: the
game runs headless into its attract mode) are done; see the
[M0 report](docs/analysis/M0-report.md), the [M1 report](docs/analysis/M1-report.md) and the
[M2 report](docs/analysis/M2-report.md). Since then:

- **The picture (M3):** the Voodoo 1 is modelled (rasteriser, texture unit, frame buffer) and
  shown in an SDL2 window paced at the arcade board's speed. Attract mode and gameplay render;
  fed the Voodoo writes MAME recorded from attract mode, the port's Voodoo draws MAME's frames
  byte for byte, all but six frames of the closing fade out of about 8,000.
- **Input (M4):** coin and Start, the light gun on the mouse, or a DualShock 4 / other game
  controller, with auto-fire, free play and an options menu.
- **Sound (M5):** the DCS2 sound board itself (its ADSP-2115 DSP and SDRC, adapted from MAME)
  runs the cabinet's own sound EPROM and the game's sound program: the game's sound self-test
  passes (`DCS2: 0223`), and music, speech and effects play.
- **Timing faithful where the game depends on it:** disk reads cost what the board's IDE drive
  and the loader's cache cost, and a loading task sleeps while the rest of the game runs, as on
  the board, so loading screens and their speech run their full length.
- **Enhanced and GPU renderers (display only):** besides the card's own 400 by 256, 16-bit
  picture, the game can be shown with a dither filter, smooth or CRT scaling, or redrawn at 2x
  or 4x in 24-bit colour, by the CPU or by the GPU through OpenGL. The game itself always runs
  on the exact software Voodoo, so none of this changes what it does; the GPU's frames are
  checked against the CPU renderer's. [Display modes](docs/display-modes.md) shows every mode
  on the same frame; [getting started](docs/getting-started.md#playing-it-in-a-window) has the
  options.
- **Input record and replay:** a window run's input can be recorded and replayed headless,
  frame for frame, so a bug far into a game can be reproduced without playing to it again.

Levels 1 and 2 play through, and the hang at a level's load (its sound played but its picture
never came up) is fixed; levels after the second have not been played through yet. See
`docs/superpowers/specs/` for the design and `docs/superpowers/plans/` for the plans.

M2 put a runtime under the translated code: native stand-ins for the boot ROM's loader
services, the hardware the game drives itself, interrupts, and the game's own cooperative
tasks. The program `carnevil` runs your `GAME.EXE` from your disk image, which it only reads.

## BYOCHD: bring your own CHD

This repository contains tools, notes, the recompiler and the runtime. It contains no
game code, assets, ROMs or disk images, and none will be added. Everything game-specific is
produced on your machine from your own `carnevil.chd`:

```
chdman extractraw -i carnevil.chd -o work/carnevil.raw
python3 -m carnevil_tools split work/carnevil.raw -o work/parts
python3 -m carnevil_tools verify work/parts/part0
python3 -m carnevil_tools extract work/parts/part0 -o work/part0_files
```

`verify` checks every file the game's own table `FILESYS.CHK` lists against its recorded size
and checksum, and says how many files on the partition the table does not list. `GAME.EXE` and
`DIAG.EXE` are among those; they are checked instead by the EXE gate when `census` or
`functions` first loads them.

Point the tools and tests at that folder with `CARNEVIL_WORK=/path/to/work`, and the boot-ROM
tests at your `boot.u32` (from the MAME `carnevil` set) with `CARNEVIL_BOOT_ROM=/path/to/boot.u32`. One revision is
supported for now: the `GAME.EXE` whose SHA-256 is
`f9455ce801d2e5c26a7b6e00eff88efa573deb7ab15fa29f9c90100623bfd3a6`. Any other file is refused
with a message showing both hashes: an intact file of another revision as an unknown
revision, a damaged or mis-extracted one as a checksum error.

## Translating the game to C

With a C compiler (`cc`) and GNU `make`, and `CARNEVIL_WORK` set:

```
make recomp       # GAME.EXE to C, in $CARNEVIL_WORK/generated
make linkcheck    # compile and link it all against a stub runtime
```

The generated C is made from your own `GAME.EXE` and stays in your work folder; it is never
committed. See [getting started](docs/getting-started.md#5-translate-the-game-to-c).

## Running the game, headless

```
make carnevil     # the game and the runtime, in $CARNEVIL_WORK/build/<system>-<machine>
mkdir -p work/run
make run DISK=work/carnevil.raw SECONDS=20 OVERLAY=work/run/carnevil.overlay NVRAM=work/run/carnevil.nvram
```

It prints the game's console output and stops after 20 seconds of game time. Add
`--sound-rom sound102.u95` (the DCS boot EPROM from your MAME `carnevil` set) to run the real
sound board, and `--wav out.wav` to record what it plays. See
[getting started](docs/getting-started.md#7-build-and-run-the-game-headless).

## Playing it in a window

```
make sdl               # build SDL2 as a static library, project-local (nothing is installed)
make carnevil WINDOW=1 # the game and the runtime, linked against it
$CARNEVIL_WORK/build/$(uname -s)-$(uname -m)/carnevil --disk work/carnevil.raw \
    --sound-rom work/sound102.u95 \
    --overlay work/run/carnevil.overlay --nvram work/run/carnevil.nvram --window --scale 3
```

The game runs in a window at the arcade board's speed, with sound. The picture fills the
largest 4:3 rectangle that fits, centred on black; how it is drawn is set in the options menu.

| | Mouse / keyboard | DualShock 4 / game controller |
|---|---|---|
| Aim | mouse | either stick |
| Fire (hold for auto-fire) | left button | R2 or Cross |
| Reload (shoot off-screen) | right button | L2 or Circle |
| Insert coin (2 per credit) | 5 | Share |
| Start | Enter or 1 | Options |
| Options menu / pause | Esc | PS |

The options menu pauses the game. It holds free play, auto-fire and its rate, the crosshair,
pad aim speed, cheats (max health, infinite ammo, auto-reload), the dither filter, scaling
(sharp, smooth, CRT), the enhanced renderers' texture filter (smooth or authentic), texture
upscale (off, 2x, 4x) and backdrop upscale (off, sharp, smooth), the renderer (accurate; 2x or 4x on the
CPU; 2x, 4x or the window's own resolution on the GPU), full screen and quit
([what each looks like](docs/display-modes.md)). `--scale N`, `--fullscreen` and `--unpaced` adjust the window. `make sdl`
downloads one pinned SDL2 release from libsdl.org and checks its SHA-256; without `WINDOW=1` the
program has no SDL dependency and `--window` is one clean error. See
[getting started](docs/getting-started.md#playing-it-in-a-window).

## Running the tests

Python 3, standard library only; the tests that compile C need `cc`.

```
python3 -m unittest discover -s tests -v
```

Tests that need game files skip when they are not there, so the suite passes on a clean checkout.
The tests that compare with MAME also skip until you make their captures with the scripts in
`tools/mame/`, and one always skips because it reads a file only the developer keeps; see
[getting started](docs/getting-started.md#8-run-the-tests).

## Documentation

Start at [`docs/README.md`](docs/README.md): how it works (and how static recompilation differs from emulating the board as MAME does), the source tree, getting started, the tools, the arcade hardware, and the roadmap.

## Layout

The [source tree guide](docs/source-tree.md) has the detail and diagrams.


- `carnevil_tools/`: disk image, EXE, MIPS IV decoding and analysis tools, and the recompiler
- `runtime/`: the contract header the generated C uses, the reference interpreter, the stub
  runtimes, and the runtime and program `carnevil`: the loader's services, the Voodoo, the DCS
  sound board, the disk, and the SDL window, input and audio
  ([analysis/runtime.md](docs/analysis/runtime.md))
- `config/`: the function list and boot state the recompiler and the runtime read
- `tools/mame/`: the MAME scripts behind the checks; `tools/fetch_sdl.py` for `make sdl`
- `tests/`: unit tests on synthetic fixtures, plus checks against your own game files
- `docs/analysis/`: what has been learned about the formats and the binary (addresses, counts,
  layouts; no code listings)
- `docs/`: guides for people, plus `docs/superpowers/`, the design and plan written to drive AI coding agents

## Credits

- The disk format was learned from [xclusivor/CarnEvil-Research](https://github.com/xclusivor/CarnEvil-Research),
  itself based on daemon1's tools from the XenTaX forums. See `docs/analysis/disk-format.md`.
- MAME's `seattle` driver is the hardware reference. The runtime's Voodoo model follows the
  rules of MAME's BSD-licensed Voodoo and GT64010 sources, with the code written fresh (see
  `docs/analysis/hardware-usage.md`, "The Voodoo model").
- The DCS sound board's ADSP-2115 core, SDRC and host interface are adapted from MAME's
  BSD-3-licensed `adsp2100` and `dcs` sources (copyright Aaron Giles), and the sound FIFO
  follows its `midwayic` I/O ASIC; the adapted files keep MAME's licence and attribution.
- The shape of the recompiler's output follows [N64Recomp](https://github.com/N64Recomp/N64Recomp).

## Licence

MIT, see `LICENSE`. It covers the code and notes in this repository, not the game.
