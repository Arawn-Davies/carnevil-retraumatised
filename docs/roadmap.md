# Roadmap and status

Last updated: 30 November 2026.

## Where things stand

M0 (extraction and analysis), M1 (the recompiler) and M2 (the runtime) are complete and summarised in the [M0](analysis/M0-report.md), [M1](analysis/M1-report.md) and [M2](analysis/M2-report.md) reports. Since then the picture (M3), input (M4) and the sound board (M5) have landed, and the game is **playable on macOS with sound**: attract mode, coin and Start, and levels 1 and 2, which play through. Display options (the dither filter, scaling, the enhanced and GPU renderers), cheats and input record and replay have been added since. M3 to M5 have no milestone reports yet; their plans are in `docs/superpowers/plans/`, and the sound board's notes in [analysis/dcs-board.md](analysis/dcs-board.md) and [analysis/dcs-handshake.md](analysis/dcs-handshake.md).

Known open problems, in the order they will be taken:

- The third level's load hangs: its sound plays but its picture never comes up. It looks like a game task left waiting; `CARNEVIL_SOUND_LOG` and `CARNEVIL_INPUT_RECORD` ([getting started](getting-started.md#playing-it-in-a-window)) record what is needed to find it and to reproduce it without playing to it again.
- The audio is quieter than MAME's.
- The in-level music stopping before Evil Marie (the grave pit) has not been seen in recent runs.
- Levels after the second have not been played through, so a level may still meet something the port does not model (a `carnevil: stop:` line).

## Milestones

**M0: extraction and analysis** (analysis done)

- Disk tools: done. The raw disk image splits into its 17 partitions and the files extract by following each file's chain of blocks.
- EXE loader: done. Both executables load; a damaged or mis-extracted file and an unknown revision are refused with different errors.
- MIPS IV decoder and opcode census: done.
- Function discovery: done.
- Boot hand-off analysis: done, confirmed with MAME traces.
- Extractor fix: done. An extra task, added when the boot hand-off analysis showed that the first extractor read three files wrongly, `GAME.EXE` among them.
- Hardware usage census: done, checked against MAME memory taps.
- M0 report: done. Still open: the MAME frame rate on the PS4, to be recorded the next time the PS4 is up.

**M1: the recompiler** (done)

- Recompiler: done. A Python emitter, built on M0's decoder and function analysis, turns all 2,093 functions of `GAME.EXE` into C. Its output has the shape N64Recomp's has; N64Recomp itself does not handle this game's instructions or byte order.
- Reference interpreter and the contract header the generated C, the interpreter and the runtime share: done.
- Instruction checks against MAME: done. Both the generated C and the interpreter reproduce all 1,352 instruction programs recorded from MAME's processor emulation.
- Whole image: done. `make recomp` writes the C and `make linkcheck` links it against a stub runtime with no undefined symbol, on macOS (Apple clang) and Linux (GCC).
- Real game code against MAME: done. From the entry, the recompiled code reaches the game's first loader call with MAME's registers and RAM, and 127 game functions captured in MAME's attract mode replay with MAME's results.
- M1 report: done.

**M2: boots without graphics** (done)

- Runtime: done. Native stand-ins for the 29 loader services, the hardware the game drives itself (the Voodoo, the guns, the sound port, the settings memory), interrupt delivery to the handlers the game registers, and the game's cooperative tasks, each on a host thread of its own with only one running at a time. [analysis/runtime.md](analysis/runtime.md) describes it.
- The disk, read-only: the game reads its files from your raw image; its writes go to an overlay file and its settings to an NVRAM file.
- The Voodoo: more than the plan expected. Glide's start-up reads back pixels the card drew, so the port has a software frame buffer and draws the start-up checks' triangles; everything attract mode draws afterwards is counted and dropped until M3.
- The sound board: a responder that gives the replies MAME's sound board gave in attract mode. Nothing is played.
- The program `carnevil`: done. It runs 150 seconds of game time into attract mode on macOS, and on Linux as its implementation task reported (with the same trace as the Mac's; not repeated independently), and its console output, the files it opens, its tasks and its first loader calls match MAME's.
- M2 report: done.

**M3: graphics** (done; report to come)

- The Voodoo 1 in software: the rasteriser, the texture unit and the frame-buffer write modes, built on M2's frame buffer, following MAME's BSD-licensed Voodoo rules. Fed the writes MAME recorded from attract mode, it draws MAME's frames byte for byte, all but a pinned set of six frames of the closing fade.
- An SDL2 window (SDL built project-local by `make sdl`), paced to the board's speed, with the picture in the largest 4:3 rectangle that fits, and the dither filter and sharp, smooth or CRT scaling as display options.

**M4: input** (done)

- Coin and Start, and the light gun on the mouse or a game controller (DualShock 4 tested): aim, fire, off-screen reload. Auto-fire, free play, cheats (max health, infinite ammo, auto-reload) and an options menu on Esc; a drawn crosshair. Input record and replay (`CARNEVIL_INPUT_RECORD`, `CARNEVIL_INPUT_REPLAY`): a window run's input replays headless, frame for frame.

**M5: sound** (done, with known problems above)

- The DCS2 sound board itself: its ADSP-2115 DSP and SDRC, adapted from MAME's BSD-3 sources, run the cabinet's sound EPROM and the sound program the game downloads. The start-up exchange passes (`DCS2: 0223`), the game's banks download, and the music the game streams through the sound FIFO plays, through SDL audio or into a `--wav` file.
- Disk timing measured against MAME: file reads cost the IDE drive's time through the loader's sector cache, and a reading task sleeps in the game's scheduler while the rest runs, so the Umlaut loading screen keeps animating and runs its full length (about 12 seconds, as in MAME).

**The GPU renderer** (done, display only; the first part of phase 2 in [how it works](how-it-works.md#two-phases))

- Draw events: the software Voodoo emits each draw it has decoded, and a frame's events go as one batch to a render thread, so the enhanced picture is no longer drawn on the machine's thread. That removed the stutter at 2X: the machine's 99th-percentile frame time at 2X went from 16.7 ms to 7.3 ms, against 6.5 ms with the accurate picture (75 s of unpaced attract on an Apple M1 Pro).
- The CPU enhanced renderer (2X, 4X) moved onto those events with its output unchanged, byte for byte.
- The GPU backend (`runtime/ui/gpu/`): the card's buffers as OpenGL render targets, a texture cache, the pixel pipeline as one shader, GL's own blending and depth test where they give the card's result to within 2 a channel, and the shown buffer read back through the card's colour table. GPU 2X, GPU 4X and GPU NATIVE (the window's own resolution) in the options menu; a one-line fallback to the accurate picture where OpenGL cannot start. Measured costs and the picture's agreement with the CPU renderer are in [getting started](getting-started.md#playing-it-in-a-window).
- Measured costs (Apple M1 Pro, 75 s of unpaced attract mode, hidden window): the machine's 99th-percentile frame time is about 7 ms with 3 frames over the 18.5 ms budget at GPU 2X, GPU 4X and GPU NATIVE, against 5.9 ms and 3 at ACCURATE, and CPU 4X's 29.8 ms and 179. The machine thread's busy share with the GPU on was 86.5% against ACCURATE's 84.9%. The machine thread's work with the GPU on is ACCURATE's plus the draw events; the render thread still uses CPU for GL submission and read-back (41% busy here), which counts on the Jaguar. See [the GPU renderer's measured costs](analysis/gpu-renderer.md).
- Open: the picture is shown by reading it back from the GPU, not drawn straight to the window; nothing has been measured on a Jaguar or on Mesa's Radeon driver; GPU NATIVE has not been measured at full screen. In CI the GPU tests run on Linux under Mesa's software renderer (llvmpipe) and on macOS under Apple's software renderer.

**M6: Linux.** The same code built and tested on Linux x86-64, both native and under WSL2 on a Windows PC.

**M7: PlayStation 4.** The PS4 Linux build and a performance pass on its slow processor. Full speed is the pass mark.

**After M7:** replace the game's built-in Glide graphics library with native OpenGL routines (phase 2's second part), then widescreen.

## What has been learned so far

The [M0 report](analysis/M0-report.md), the [M1 report](analysis/M1-report.md) and the [M2 report](analysis/M2-report.md) have the full summaries, with the evidence for each point.

About the disk:

- The hard disk image has 17 partitions. Partition 0 holds the 1,523 files the game runs from.
- Each file is a chain of 4 KB blocks. Most files' blocks are adjacent, but three are not, `GAME.EXE` among them, so reading files as one contiguous run (as the public research scripts do) gets those three wrong.
- The format details are in [analysis/disk-format.md](analysis/disk-format.md).

About the executables:

- `GAME.EXE` is 918,060 bytes: an 8-byte header and a flat little-endian MIPS image that loads at `0x800C4000` and ends at `0x801A4224`. Its first instruction sets the stack to the top of the 8 MB of RAM.
- `DIAG.EXE` has the same layout and loads at `0x80100000`.
- The first header word is a checksum (the POSIX `cksum` CRC) of the rest of the file; the boot ROM refuses to start a file that fails it.
- It was built with GCC and contains 3dfx's Glide library, an IDT MIPS runtime and DJ Delorie's C library.

About the boot:

- A normal boot runs the boot ROM's start-up code, its power-on tests, then its loader, which starts `GAME.EXE`. The diagnostics program `DIAG.EXE` runs only when the Test switch is on.
- The loader stays in memory while the game runs. The game uses it for files, the disk, settings writes, PCI set-up, interrupts and exceptions.
- The loader also maps low addresses onto RAM through the processor's TLB, and the game uses them.

About the code:

- The code runs from `0x800C4000` to `0x8016DC4C`, about 695 KB, with data after it.
- There are 2,093 functions and 91 jump tables (16 of them read from the code by hand in M1). 29 of the 2,093 are entries of the block described below, which leaves 2,064 functions of the game's own (3 of them added by hand because MAME showed them running or registered).
- The game runs its own cooperative tasks: a scheduler called once from `main` resumes each task in turn, and a task gives up the processor by calling a hand-written routine that swaps stacks. That routine is called from 70 places.
- Every instruction reached as code decodes cleanly. The MIPS IV features in use are conditional moves and fused multiply-add, plus two extra floating point condition codes in one function; the indexed floating point loads and stores do not occur in reached code.
- A small block near the start of the image is empty in the file and is filled at start-up with a copy of the loader's jump table: 72 slots, each a jump into the loader. The game calls 29 of them, so those 29 services have to be supplied by the port.
- The game's own code contains no exception entry code. The loader's exception vectors and dispatcher run, and call the handlers the game registers with the loader.

About the hardware:

- The game itself drives the Voodoo 1 (registers, frame buffer and texture memory), the light guns and the sound data port, and reads the settings memory directly. Everything else (disk, system controller, the rest of the I/O chip, writes to the settings memory) goes through the loader.
- The game does not talk to the security chip. It asks the loader for three values the loader read from the chip at start-up.
- Most of attract mode's drawing reaches the Voodoo not from the processor but by DMA: on every pass of its scheduler the game hands the system controller a chain of records that copies register writes and movie frames to the card.
- At start-up, Glide tests the card by drawing and reading back pixels: a frame-buffer memory test, a dither calibration from 256 small triangles, and a texture-unit check from 2 more.
- The board's VBLANK interrupt is the Voodoo's vertical retrace, which starts only once the game programs the card's video timing.
- The sound board is talked to through a small protocol: the game resets it, uploads its program and sample banks in checksummed blocks, and asks for its version.

About the tasks:

- The game runs 6 or fewer tasks at once in attract mode, switching about a hundred times a second, and its scheduler is paced by the VBLANK interrupt.

## Target hardware

The builds come in this order: macOS first (the development machine, and the first playable build), then Linux x86-64 including WSL2, then PlayStation 4 Linux. The PS4 is the machine the project exists for: eight 1.6 GHz Jaguar cores and a Radeon GPU with OpenGL through Mesa, too slow to emulate the game at full speed. It comes last because it is the slowest to test on. The code is kept portable throughout.
