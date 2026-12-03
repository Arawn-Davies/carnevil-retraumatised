# Getting started

From your own disk image and romset you can extract the game's files, run the analysis tools, translate the game's code to C, build it, and play it in a window on macOS with sound and a light gun on the mouse or a game controller. Levels 1 and 2 play through; the [roadmap](roadmap.md) has the status and the known problems.

## What you need

- Python 3.12 or newer. The tools use the standard library only: nothing to install.
- For the recompiled code (steps 5 to 7): a C compiler as `cc` (Apple clang on macOS and GCC on Linux are both tested) and GNU `make`. The tests that compile C skip, naming `cc`, when there is none.
- `chdman` (it ships with MAME) to unpack the CHD.
- Your own `carnevil.chd`, and for sound the DCS boot EPROM `sound102.u95` from your MAME `carnevil` romset.
- About 8 GB of free disk space: the raw image (4.3 GB), the 17 partitions (3.2 GB) and the extracted files (0.07 GB). After splitting, only `work/parts/part0` is needed, so the raw image and the other 16 partitions can be deleted.

## 1. Unpack your CHD

```
mkdir work
chdman extractraw -i carnevil.chd -o work/carnevil.raw
```

This gives a raw hard disk image of 4,310,046,720 bytes.

## 2. Split it into partitions, check partition 0 and extract its files

```
python3 -m carnevil_tools split work/carnevil.raw -o work/parts
python3 -m carnevil_tools verify work/parts/part0
python3 -m carnevil_tools extract work/parts/part0 -o work/part0_files
```

`verify` reads every file of partition 0 in memory and checks it against the game's own table `FILESYS.CHK`. On a good image it prints `1504 of 1504 listed files match`, `0 listed files are not on the partition` and `19 files on the partition are not listed (not checked)`, and no mismatch. `GAME.EXE` and `DIAG.EXE` are among the 19: they are checked instead by the EXE gate (SHA-256 and header checksum, below) when `census` or `functions` first loads them.

The disk has 17 partitions. Partition 0 holds the 1,523 files the game runs from, including `GAME.EXE` (the game), `DIAG.EXE` (the operator diagnostics), textures (`.WMS`), models (`.ZM`), animations (`.ZA`) and sound banks (`.BNK`).

**If you extracted your files before 20 November 2026**, your folder lacks 167 of them: the earlier `extract` stopped reading the directory at a deleted entry ([analysis/disk-format.md](analysis/disk-format.md)). The partition files from `split` are not affected, only the extracted folder. To bring the folder up to date, run the `extract` line above again into the same folder with the current tools. It writes every file again, so the ones you have are rewritten with the same bytes and the 167 are added; `GAME.EXE` and `DIAG.EXE` do not change, so a translation made from the old folder stays valid. Nothing else needs redoing.

## 3. Tell the tools where the folder is

```
export CARNEVIL_WORK=/path/to/work
```

The built-in default is the author's own path, so set this; the tools, the tests and the `Makefile` all read it. Use a path without spaces: `make` cannot handle one, and stops with a one-line error if `CARNEVIL_WORK`, `GENERATED` or `BUILD` contains a space. The boot ROM is not on the disk; it is `boot.u32` in MAME's `carnevil` set. The tests that read it run only when you name it:

```
export CARNEVIL_BOOT_ROM=/path/to/boot.u32
```

`hwcensus --loader` takes the path on its command line.

## 4. Run the analysis tools

```
python3 -m carnevil_tools census work/part0_files/GAME.EXE
python3 -m carnevil_tools functions work/part0_files/GAME.EXE -o my.functions.toml
```

The first counts the MIPS instructions in the game. The second finds its functions and jump tables. With an output name like `my.functions.toml` it reads no manual input; `--manual config/game.manual.toml` (or `-o config/game.functions.toml`, which picks that file up by name) reproduces the committed `config/game.functions.toml` exactly. See the [tools reference](tools.md).

## 5. Translate the game to C

From the repository's top folder:

```
make recomp
```

This reads `$CARNEVIL_WORK/part0_files/GAME.EXE` and the committed `config/game.functions.toml`, and writes the C for all 2,093 functions to `$CARNEVIL_WORK/generated`: 33 files of functions, a header, a lookup table and `manifest.toml`, about 8 MB in all, in about a second. It refuses a `GAME.EXE` that is not the supported revision. The generated C is a translation of the game's code, so it stays in your work folder and is never committed. `python3 -m carnevil_tools recompile <GAME.EXE> -o <folder>` does the same into any folder ([tools reference](tools.md)).

## 6. Compile and link it

```
make linkcheck
```

This compiles the generated C and the runtime's core in parallel and links them with a stub runtime into `$CARNEVIL_WORK/build/<system>-<machine>/game_stub`. It succeeds only if every function links with no undefined symbol. It takes a few seconds on a recent Mac and under half a minute on a 4-core Linux machine. `game_stub` does nothing useful: the link is the check. `BUILD=…` puts the objects elsewhere.

## 7. Build and run the game, headless

```
make carnevil
```

This builds the program `carnevil` from the generated C (step 5 first) and the whole runtime into `$CARNEVIL_WORK/build/<system>-<machine>/carnevil`. It writes the start-up state header `boot_state.h` into the generated folder first. Then run it on your raw image (the file from step 1):

```
mkdir -p work/run
$CARNEVIL_WORK/build/$(uname -s)-$(uname -m)/carnevil --disk work/carnevil.raw \
    --overlay work/run/carnevil.overlay --nvram work/run/carnevil.nvram --seconds 20
```

The options:

- `--disk FILE` (required): your raw image. It is only ever opened for reading; the program checks its size and that its `GAME.EXE` is the supported revision before it creates any other file.
- `--overlay FILE`: where the game's writes to its disk go (audits, adjustments, high scores). Created on the first run, reused afterwards, and refused if it was made for another image.
- `--nvram FILE`: the game's settings memory (CMOS), 32 KB. Created blank on the first run. It is saved when the run ends, whether it reached its limit, stopped, or was interrupted (below); a run killed with `SIGKILL` (or by a crash of the machine) cannot save it.
- `--sound-rom FILE`: the DCS sound board's boot EPROM, `sound102.u95` (32 KB), which you supply from the CarnEvil romset. With it the real sound board runs: its ADSP-2115 boots the EPROM, the game downloads its sound program and banks to it, and it plays (in a window through your speakers, or into `--wav`). The game's start-up then prints `Loading banks... done` and its self-test screen shows `DCS2: 0223`. Without it the board is a silent stand-in that answers the game's start-up as MAME's attract run did. A path that does not exist or is the wrong size is refused in one line, before any file is created.
- `--wav FILE`: record what the sound board plays, as 16-bit stereo PCM at the board's rate (31,250 Hz), in game time. Needs `--sound-rom`.
- `--seconds N` or `--frames N`: stop after N seconds of game time (at most 18,000,000, about 208 days, the most the Voodoo model's picosecond clock can hold), or at the N-th frame (VBLANK interrupt; at most 974,226,804, the same 18,000,000 seconds of the game's 54 Hz frames). Without either, the game runs until something stops it.
- `--trace FILE`: write a log of what the game did, one line per event (see [analysis/runtime.md](analysis/runtime.md), "Reading a trace").
- `--dump-frames DIR [--dump-every N]`: write the picture to `DIR` as MAME's capture did ([analysis/frame-capture.md](analysis/frame-capture.md), "The frames"): `frames.txt`, one line per frame (its number, its time in ns since power-on, the visible width and height, and the SHA-256 of the pixels as 24-bit RGB rows), and the pixels of every N-th frame (default every frame) as `NNNNN.rgb`. `DIR` must already exist and be writable, or the run is refused before any file is made. Attract mode and gameplay are drawn in full, textures and movies included. Fed the Voodoo writes MAME recorded from attract mode, the port's Voodoo reproduces MAME's frames byte for byte, all but six frames of the closing fade out of about 8,000 (`tests/test_frames.py`).
- `--quiet`: keep the game's console output out of the terminal.
- `--window [--scale N] [--fullscreen] [--unpaced]`: show the picture in a window and run at the board's speed (see "Watching it in a window" below). Needs a program built with `make carnevil WINDOW=1`.

Without `--overlay` and `--nvram`, the two files are created next to the raw image as `carnevil.overlay` and `carnevil.nvram`. The image itself is never written either way, but if you keep it on a shared or read-only drive, give both options. `make run DISK=work/carnevil.raw SECONDS=20 OVERLAY=… NVRAM=… TRACE=…` builds and runs in one step; set `OVERLAY` and `NVRAM` there too, for the same reason (the folder they go in must exist). Without `DISK`, `make run` uses `$CARNEVIL_WORK/carnevil.raw`, and without `SECONDS`, 150.

What a run prints: the game's own console lines, from the `Mother GOOSE - R5000` banner through `Setting 400x256 54Hz screen resolution`, `Starting process dispatcher`, the CMOS and high-score messages a blank NVRAM gives, to two blocks of `main_init_sound` lines, all within the first few seconds of game time. After that the game sits in its attract mode, printing nothing, until the time runs out; then one line on stderr, `carnevil: ran N ns of guest time; RAM SHA-256 …`, and exit status 0. On a Mac, 20 seconds of game time take a few seconds. A second run on the same NVRAM no longer prints `reseting high scores`, because the settings are no longer blank.

Game time is not real time: run headless (without `--window`) the program runs as fast as it can, so its wall-clock time has nothing to do with the game's ([analysis/runtime.md](analysis/runtime.md), "The clock"). With `--window` it is paced to the board's speed (below).

Exit status 2 means a problem with your files, named in one line on stderr. Exit status 3, with a line starting `carnevil: stop:`, means the game asked for something the port does not model yet, such as a hardware access or a loader service attract mode never uses; the message names it. The port never guesses an answer, so a stop is possible whenever the game goes somewhere that has not been checked yet. Attract mode and levels 1 and 2 have been; later levels may meet one.

How long attract mode runs: with a blank NVRAM and no input, 1,800 seconds of game time (half an hour, about two minutes on a Mac) run without a stop, which is as far as it has been measured (2026-11-20; `tests/test_boot.py` checks it). So a run without `--seconds` or `--frames` stays in attract mode at least that long, and then until you interrupt it (below) or until it meets something the port does not model, which stops it with its message. What it does past 1,800 seconds has not been tried. The sound board's exchange is modelled as MAME showed it over 600 seconds of attract mode, in which the sequence of sound commands repeats from about 132 seconds on; the port's 1,800 seconds sent no command outside it.

Ending a run early: Ctrl-C (`SIGINT`), `kill` (`SIGTERM`) or closing the terminal (`SIGHUP`) ends the run cleanly at the next point where the game is between instructions, which comes within a fraction of a second: the NVRAM is saved, the overlay's writes are pushed to the disk, and the trace gets an `end interrupted SIGINT` line (or `SIGTERM`, `SIGHUP`) and its totals before it is closed. The program then prints `carnevil: interrupted by SIGINT at N ns of guest time` (not with `--quiet`) and exits with status 130, which is distinct from 0 (the limit was reached), 2 (a file or usage error) and 3 (a stop). The next run on the same files starts normally.

`SIGKILL` (`kill -9`) cannot be caught, so a run killed that way, or one that dies with the machine, saves nothing at its end. What it leaves: the overlay holds every sector write the game finished before the kill, and the next run reads it as it is; the NVRAM file is the one the previous run saved (or the blank one this run created), so every CMOS write of the killed run is lost; the trace ends wherever its last buffered megabyte was written out, without its totals. When a first run was killed this way in the milestone's review, the next run on its files behaved as a first boot again (it reset the high scores once more) and ran normally; other combinations have not been tried.

### Playing it in a window

To see the game on screen and play it, build with a window and run with `--window`.

The window uses SDL2, built project-local (nothing is installed on your machine): `make sdl` downloads one pinned SDL2 release from libsdl.org, checks its SHA-256, and builds it as a static library under `$CARNEVIL_WORK/build/<system>-<machine>/sdl` (the source unpacks into `third_party/`, which git ignores). Then `make carnevil WINDOW=1` links it in:

```
make sdl
make carnevil WINDOW=1
$CARNEVIL_WORK/build/$(uname -s)-$(uname -m)/carnevil --disk work/carnevil.raw \
    --sound-rom work/sound102.u95 \
    --overlay work/run/carnevil.overlay --nvram work/run/carnevil.nvram --window --scale 3
```

The game runs in the window at the arcade board's speed, with the sound board's output through SDL audio. The picture is drawn into the largest 4:3 rectangle that fits the window, centred on black, as an arcade monitor shows it; how it is stretched (sharp, smooth or CRT) is set in the options menu below. The options:

- `--window`: open the window. A program built without `WINDOW=1` refuses this in one line, naming the build that gives a window.
- `--scale N`: the window is N times a 4:3 box (the default is 2). The picture inside fills the largest 4:3 rectangle that fits, so a window of another shape shows black bars.
- `--fullscreen`: a full-screen window.
- `--unpaced`: run as fast as the machine can, as a headless run does, but still show the picture (for seeing the attract loop quickly, not at the board's speed).

**Controls.** The cabinet takes two coins per credit, so one press of 5 (or Share) puts in both: a whole credit. Presses made while coins are still going in are queued, not lost.

| | Mouse / keyboard | DualShock 4 / game controller |
|---|---|---|
| Aim | mouse (the window takes the pointer) | either stick |
| Fire (hold for auto-fire) | left button | R2 or Cross |
| Reload (shoot off-screen) | right button | L2 or Circle |
| Insert a credit (two coins) | 5 | Share |
| Start / continue | Enter or 1 | Options |
| Options menu | Esc | PS |

A controller is optional and picked up when it is plugged in; the mouse keeps working alongside it. The crosshair is drawn over the picture and turns red-orange while you fire.

**The options menu** (Esc or PS) pauses the game: the machine stops, the pointer is released and the cursor shown. Up/Down (or the D-pad) move, Left/Right change a value, Enter, Space or Cross selects, and Esc, PS or Circle closes it and resumes. It holds:

- *Free play*: keeps credits topped up so Start always works (it inserts coins for you, so the game's coin count climbs; the game logic is untouched).
- *Auto-fire* and *fire rate* (about 4 to 10 shots a second; the default, 6, is a fast trigger finger).
- *Crosshair*: white, green, red or off.
- *Pad aim speed*.
- *Cheats*, a page of its own: *max health* (the health bar stays full), *infinite ammo* (the clip never empties) and *auto-reload* (an empty clip refills at once, without shooting off-screen). They act on both players, only while a player is in play.
- *Dither filter* (on): smooths away the fine dot pattern of the card's 16-bit dither, which an arcade monitor blurred but a sharp screen shows as grain; edges and text stay sharp.
- *Scaling*: *sharp* (nearest neighbour, the default), *smooth* (bilinear) or *CRT* (bilinear with dark scanlines between the card's rows).
- *Texture filter* (the enhanced and GPU renderers only): *smooth* (the default) or *authentic*. The game samples some textures point by point, the HUD's ammo, health bar and scrollwork among them, so at 2X and 4X each texel shows as a hard block with a staircase edge. *Smooth* samples those bilinearly in the renderer's own copy of the draw (the card, the game and the accurate picture never see it), and keeps their cut-out edges clean: a texel the chroma key or the alpha test would throw away gives no colour, and the edge follows the filtered shape instead of the texel grid. Textures the game already filters, and the pre-rendered backgrounds (drawn straight into the frame buffer, not as textures), look the same either way. *Authentic* samples every texture as the card does.
- *Texture upscale* (the enhanced and GPU renderers only): *off* (the default), *2X* or *4X*. The game's textures are small (mostly 64 to 256 texels a side), so at a high render scale a close-up stretches each texel over many screen pixels and its edges go soft or blocky. With *2X* or *4X* every texture is magnified once, when the renderer first caches it, by an edge-directed upscaler written for this project (modelled on the xBR family of pixel-art scalers: it finds the edges through each texel's corners and redraws them as straight, anti-aliased lines, and mixes gradients smoothly under them), and the renderer samples that instead wherever the texture is magnified on screen. Cut-out edges stay clean: a texel the chroma key, the alpha mask or the alpha test throws away is never mixed into the others. *4X* gives the sharper edges at *GPU NATIVE* on a large or high-resolution screen. It costs render-thread time once for each new texture, when it is first drawn (about 8 ms on average at *4X* and 3 ms at *2X*, up to about 70 ms and 25 ms for the largest, 256 by 256; 56 textures in the first 68 s of play, mostly as a level starts, where a large one can show as a brief hitch), and GPU memory (34 MB at *4X* in that run, never more than 384 MB).
- *Backdrop upscale* (the GPU renderers only): *off* (the default), *sharp* or *smooth*. Much of each level's scenery is a pre-rendered picture the game writes straight into the frame buffer at the card's 400 by 256, not a texture, so neither the texture filter nor the texture upscale reaches it and it shows as large square pixels. *Sharp* draws those pixels (and the attract-mode movies, which arrive the same way) through the same edge rules at the window's resolution, every frame. The backdrop art is itself 16-bit, and its rounding leaves neighbouring pixels one colour step apart (about a quarter of them), which shows as grain once magnified; *smooth* first evens those steps out by the dither filter's rule (only steps within its threshold, so real edges stay) and draws only the stronger steps as edges, so the stone texture is no longer turned into small hard shapes. That is GPU work on every sample of the backdrop each frame: at *GPU NATIVE* in a hidden window at 7 times the card's size, an unpaced run took 33 s against 22 s without it (about 3 ms more a frame), still well inside the board's 18.5 ms frame, so a paced run showed no more slow frames than without it. *Smooth* adds a small pass at the card's own resolution before it: 35 s against *sharp*'s 34 s in the same unpaced run (about 0.3 ms a frame more), and the same frame times as *sharp* when paced. The CPU *2X* and *4X* renderers show them as they are.

[Display modes](display-modes.md) shows every renderer and each of these options on the same frame.
- *Renderer*: what the window shows. The game itself always runs on the accurate picture, so its behaviour, the frame dumps and the traces are the same with every renderer.
  - *Accurate* (the default): the card's own 400 by 256, 16-bit picture.
  - *2X* and *4X*, the enhanced renderer, on the CPU: every triangle is drawn again at 2 or 4 samples a pixel each way, in 24-bit colour with no dither and textures sampled a mipmap level finer, for smooth edges and no grain.
  - *GPU 2X*, *GPU 4X* and *GPU NATIVE*: the same pictures drawn by the graphics card through OpenGL (3.3 core, or 4.1 core on macOS) instead of the CPU. *GPU NATIVE* draws at the largest whole scale, up to 8, whose frame fits the window's own pixels, and follows the window as it is resized or made full screen. The GPU picture is not bit-exact with the CPU's: over 60 seconds of attract mode at 2X, every frame compared scored at least 51.3 dB PSNR against the CPU renderer's, with under 0.2% of its pixels more than 8 apart in any channel (the edges of blended text; the attract movie's picture is identical). If OpenGL cannot be started, or fails later, one line says so (`carnevil: GPU renderer unavailable: <reason>; using the accurate picture`), the game carries on with the accurate picture, the menu shows *accurate*, and from then on it offers only the CPU renderers.

  What they cost, measured on an Apple M1 Pro over 75 seconds of attract mode run as fast as possible (`--unpaced`, `CARNEVIL_FRAME_STATS=1`): the machine's time per frame, without pacing, against the board's frame of 18.5 ms. A frame over 18.5 ms is one a paced run has to catch up on, which shows as a stutter.

  | Renderer | 99th percentile | Frames over 18.5 ms (of about 4,000) |
  |---|---|---|
  | *Accurate* | 6.5 ms | 3 |
  | *2X* | 7.3 to 7.5 ms | 3 |
  | *4X* | 30 to 37 ms | 179 to 195 |
  | *GPU 2X* | 7.3 to 8.0 ms | 3 |
  | *GPU 4X* | 7.0 ms (17 ms, 28 over at an earlier commit) | 3 |
  | *GPU NATIVE* | 7.0 ms | 3 |

  Each figure is from one to three runs on the branch that added the GPU renderer (the CPU renderers' partly under SDL's dummy video driver, the GPU renderers' with a real window, hidden). The unpaced *4X* figure is the CPU renderer's own limit (about 6 ms of CPU a frame on its thread, which the machine waits for when it runs ahead); at the board's speed, as you play, *4X* measured 7.4 ms at the 99th percentile with 3 frames over. *GPU NATIVE*'s cost depends on the window's size and was measured only at a hidden window's. The full set of figures, the method and the machine thread's share are in [the GPU renderer's measured costs](analysis/gpu-renderer.md).
- *Full screen* and *quit*.

Settings last for the session. Environment variables set their starting values: `CARNEVIL_FREEPLAY` (set: free play on), `CARNEVIL_AUTOFIRE=0` (auto-fire off), `CARNEVIL_PAD_SENS` (the stick's aim speed as a fraction of the picture per 4 ms tick, default 0.011), `CARNEVIL_CHEATS` (any of `health`, `ammo`, `reload`, comma-separated: those cheats on), `CARNEVIL_DITHER_FILTER=0` (filter off), `CARNEVIL_SCALING=sharp|smooth|crt`, `CARNEVIL_TEXTURE_FILTER=authentic|smooth`, `CARNEVIL_TEXTURE_UPSCALE=off|2x|4x`, `CARNEVIL_BACKDROP_UPSCALE=off|sharp|smooth` (`on` is `sharp`), `CARNEVIL_RENDER=accurate|2x|4x|gpu2x|gpu4x|gpunative`. `CARNEVIL_SNAP_DIR=DIR` saves every 270th frame the window shows, as `DIR/NNNNN.ppm`. `CARNEVIL_FRAME_STATS=1` prints the frame-time summary above on stderr at the end of a run, and under the GPU renderers with the texture upscale on, how many textures were upscaled and how long that took. `CARNEVIL_WINDOW_HIDDEN=1` (for tests) makes the window hidden, and on macOS keeps the program out of the Dock.

The boot screen shows the port's build where the board's serial number and manufacture date were: `CARNEVIL V1.1.1`, `COMMIT` and the short commit hash, and `BUILD DATE`. `make carnevil CARNEVIL_VERSION=…` sets the version shown.

Pacing maps the game's clock onto real time: when the machine gets more than 100 ms behind — a slow stretch, or the host busy elsewhere — it re-anchors on the present and goes on at the board's speed rather than racing to catch up. The machine runs on a thread of its own; this first thread shows the window, reads the input and plays the sound.

Closing the window, or *quit* in the menu, ends the run the same clean way a signal does — the NVRAM is saved, the overlay flushed, the trace closed — but with exit status 0 (an interactive window's quit is not an error). In `--window` mode `Ctrl-C` (and `SIGTERM`, `SIGHUP`) also end it with status 0, for the same reason; headless they still exit 130.

**Known problems.** Under WSL2 (WSLg) it can crackle: WSLg's audio goes to Windows over remote desktop, which is jittery. The program keeps about 100 ms of sound queued before it plays (`CARNEVIL_AUDIO_LATENCY_MS` changes it), which helps but does not cure it. (The music stopping before Evil Marie in Rickety Town has not been seen in recent runs.)

**Diagnostics.** These print to stderr and change nothing in the game:

- `CARNEVIL_SOUND_LOG=1`: one line per second of game time with the sound stream's traffic, plus every sound-board reset, file open and disk wait. Redirect stderr to a file and play.
- `CARNEVIL_DCS_TRACE=1`: every command and reply between the game and the sound board (verbose).
- `CARNEVIL_INPUT_RECORD=FILE` and `CARNEVIL_INPUT_REPLAY=FILE`: record everything you do in a window run (gun, coin and Start, cheats), frame by frame, then replay it headless and get exactly the same game, down to the trace and the NVRAM. Input reaches the game once per frame, at the retrace, which is what makes this exact. A replay must start from the same disk image, NVRAM and overlay as the recording did, so copy those two files before you record. This is how a bug far into a game becomes a run that anyone can repeat (add `--sound-rom`, `--trace` or `CARNEVIL_SOUND_LOG` to the replay as needed).
- `CARNEVIL_INPUT_SCRIPT="coin@11,coin@11.6,start@13"`: press coin, Start or `fire` at fixed game times, each held a quarter of a second, in a headless `--wav` run, so a run reaches a game reproducibly.

## 8. Run the tests

```
python3 -m unittest discover -s tests -v
```

The unit tests build their own small fixtures and need no game files. The tests that check your game files skip when the files are not there, so the suite passes on a clean checkout. `python3 -m unittest` and `python3 -m unittest tests.test_disk` (one module) work as well, and `make test` runs the suite with warnings turned into errors. With `cc` present, the suite compiles C into a temporary folder; nothing is written to the repository.

With your files in place, some tests still skip, and their skips are expected:

- `test_contiguous_extraction_reported_as_mis_extracted` reads `part0_files_contiguous_wrong/GAME.EXE`, a copy extracted the wrong way (contiguously) on purpose, which only the developer keeps.
- The boot tests (`tests/test_boot.py`) need your raw image at `$CARNEVIL_WORK/carnevil.raw` and the M2 captures under `$CARNEVIL_WORK/mame/m2-facts/`; they build `carnevil`, run it for 150 seconds of game time into a temporary folder (overlay, NVRAM and trace included) and compare its console output, file opens, tasks and first loader calls with MAME's.
- The tests that compare with MAME read captures made in MAME, under `$CARNEVIL_WORK/mame/`: `test_game_exe_matches_loader` and the smoke test read `mame/dumps/ram-at-game-entry.bin` (`tools/mame/handoff.lua`), the first-loader-call test reads `mame/dumps/ram-at-first-loader-call.bin` (`tools/mame/firstcall.lua`), and the replay test reads the function captures in `mame/replay/` (`tools/mame/funcreplay.lua`). Each skip message names the missing file. To make the captures, run those scripts in MAME 0.276 with the `carnevil` set and your CHD; [tools/mame/README.md](../tools/mame/README.md) has the command lines and where each output goes. The captures hold game RAM, so they stay in your work folder.

- The level-load test (`tests/test_level_load.py`) replays a recorded game from its saves, with your sound EPROM, to the second level's load; it reads `replays/level-load-hang/input.txt`, `start.nvram` and `start.overlay` under `$CARNEVIL_WORK` (the recording and the saves it started from) and runs for a few minutes.

The boot-ROM tests skip unless `CARNEVIL_BOOT_ROM` is set (step 3).

## Supported revision

One revision of the game is supported for now, identified by the SHA-256 of `GAME.EXE`:

```
f9455ce801d2e5c26a7b6e00eff88efa573deb7ab15fa29f9c90100623bfd3a6
```

Loading a different `GAME.EXE` stops with one of two messages: an intact file of another revision gets "unknown EXE revision" with the expected hash and yours; a damaged or mis-extracted file (its header checksum fails, for example after extracting with a tool that reads files as contiguous blocks) gets a checksum error that names the expected hash and yours. Other revisions can be added later; each needs its own analysis output.

## Keeping game files out of git

The `.gitignore` excludes disk images, EXEs, ROMs and the usual work folders. If you contribute, please keep it that way: no game files, no extracted assets, no disassembly listings, no generated C and no MAME captures. Addresses, sizes, counts and format descriptions are fine.
