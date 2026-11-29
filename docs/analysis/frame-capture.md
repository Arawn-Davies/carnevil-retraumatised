# Frame capture: MAME's Voodoo stream, frames and timings (M3)

M3 checks the card model by replaying in it every write that reached MAME's Voodoo and
comparing the screen at every frame with MAME's. This document defines what was captured for
that, and how: the write stream, the frames, and the timings Task 4's clock needs (cycles per
instruction, the loader slots' and the interrupt dispatch's costs, the pace of the boot). It
also gives the census of the drawing features attract mode needs, taken from the port.

Every statement is marked measured (MAME), read (disassembly or MAME's source), from MAME's
model, or inferred. Each number names the file it comes from and the command that recomputes
it. The files are on the share under `$CARNEVIL_WORK/mame/m3-facts/`; they hold game data and
stay out of git. `tools/mame/README.md`, "M3 facts", has the command lines as run.

## The runs

MAME 0.276, `carnevil`, in the Linux container, one MAME at a time, each from a blank NVRAM
(`tools/mame/README.md`, "M3 facts", has the command lines):
- **main2**, the run every file below comes from except `cycles.txt`'s DRC half:
  `-nodrc -debug -debugger none -debuglog -video none`, `m3facts.lua` with the stream, the
  frames, the events and the cycle stretches, 150 s after GAME.EXE's entry (5.003570 s after
  power-on) to 155.0176 s; 2,948 s of wall time (5.4% speed). MAME crashed with a
  segmentation fault after the script had finished and closed its files (`M3FACTS done` and
  the end record are written; the same happened in main), so its exit status is 139.
- **main**, the same capture with version 1 of the stream (no type 8 records), 2,848 s; it is
  kept in `raw/main/` and gave the same counts and frames.
- **cyc-drc2**, the cycle stretches alone with the DRC (`-debug -debugger none -debuglog
  -video none`, no `-nodrc`, `CARNEVIL_M3_STREAM=0 CARNEVIL_M3_EVENTS=0`), 1,014 s (15.2%).
  Its entry was at 5.003798 s, not 5.003570 s: the DRC's timing differs. An earlier
  identical run, cyc-drc (995 s), counted the stretches without the loop check and gave the
  same counts.

The port's `feature-census.txt` comes from the port's 150 s run (below).

## How the stream is taken

The capture is `tools/mame/voodoostream.lua`, loaded by `tools/mame/m3facts.lua`. Nothing in
it stops the CPU: everything runs in MAME's memory taps and its frame notifier, so it cannot
move the emulation's timing. The only debugger stop of the run is the breakpoint at
GAME.EXE's entry (0x800C4000), where the taps are installed; the debugger's other breakpoints
(the events below) all end in `go` and log with `printf`.

- CPU stores (read, MAME's `gt64xxx.cpp`): a write tap on the CPU's program space over
  physical 0x08000000 to 0x08FFFFFF sees every store the CPU makes to the card, at the CPU's
  own time. Under `-nodrc` that time is the instruction's: MAME's local time inside the
  interpreter counts the instruction's cycles (measured: the tap's times of the first writes
  equal `voodoo-ramp.txt`'s, which came from the debugger's cycle counter, to the
  nanosecond).
- The card's side (read, `gt64xxx.cpp`): the GT64010 passes both the CPU's stores
  (`master_mem0_w`) and its DMA's words (`perform_dma`) to its PCI memory space, so a write
  tap there sees every write the card receives, in the order MAME delivers them. A CPU store
  arrives there inside the store itself; a store the GT64010 holds back while the card stalls
  the bus arrives when MAME re-issues it, and is then recorded again as a LATE record. Every
  other write at the card's tap is the DMA's.
- DMA chains (read, `gt64xxx.cpp`): a write tap on the GT64010's registers sees the game's
  DMA set-up (through the loader's `pci:` ioctl). At each write of the channel 0 control
  register 0x840 with the enable bit 0x1000, the chain is walked from the last value written
  to 0x830 and written whole, with every record's data, read from RAM at that moment. MAME's
  DMA reads its source at the time of each 32-word burst instead, so as a check every word
  the card's tap attributes to the DMA is compared with the chain's recorded data and
  destination, in order; the comparison counts the words that differ.
- PCI configuration writes: a write tap on the GT64010's configuration space over the card's
  function, offsets 0x40000 to 0x400FF (measured: BAR0, offset 0x10, is written with
  0x08000000 there).
- Frames: MAME's frame notifier runs at the primary screen's VBLANK start, after MAME has
  finished the frame's screen update (read, `screen.cpp`: `vblank_begin` calls the video
  manager's `frame_update`, which completes the partial updates and then the notifiers). The
  notifier reads the visible area with `screen:pixels()`.

Two properties of MAME's taps decided details of the script (measured, in the probes kept in
`scripts/probe*.lua`): a tap on the GT64010's PCI memory space is lost when the card's BAR or
command register is written, which remaps that space, and some of the earlier taps survive
such a remap; and removing a tap that a remap has discarded corrupts MAME's heap. So the
card's tap is installed again after each such configuration write, never removed, and only
the newest installation's calls count. The game writes those registers only at start-up,
before its first write to the card. The program and configuration spaces were not remapped
after the entry (their change notifiers counted 0 changes each), the PCI memory space's
counted 45, and the card's tap was installed 5 times. No write to the card was lost: the
stream's counts equal M0's and M2's independent counts exactly (below), and the capture saw
no DMA word it could not place in a chain and no CPU store that did not reach the card.

## The stream file: `voodoo-stream.bin`

All integers are little-endian and unsigned. A time is picoseconds since MAME's power-on,
the floor of MAME's attotime; virtual time 0 of the runtime, GAME.EXE's entry, is the header's
entry time.

The header, 32 bytes:
- bytes 0 to 7: the magic `CVSTREAM` (ASCII);
- bytes 8 to 11: the version, 2;
- bytes 12 to 15: the header's length, 32;
- bytes 16 to 23: the entry time (measured: 5,003,569,666,166 ps);
- bytes 24 to 31: reserved, 0.

Then records, back to back to the end of the file, in the order the capture saw them (which
is MAME's execution order). Each record starts with 16 bytes:
- u32 type, u32 the record's length in bytes (these 16 included), u64 time.

A reader skips a record of a type it does not know by its length. The types:

- **1, CPU store** (32 bytes): u32 address (physical, 0x08000000 to 0x08FFFFFF, a multiple of
  4), u32 byte mask (0xFFFFFFFF for a word; a halfword or byte store sets only its lanes,
  little-endian), u32 value (the store's lanes in place, as the mask shows), u32 the pc (MAME's
  next pc under `-nodrc`). Time: the store's.
- **2, PCI configuration write** (32 bytes): u32 the register's byte offset in the card's
  configuration space (0 to 0xFF), u32 byte mask, u32 value, u32 0.
- **3, DMA chain** (variable): u32 head (the physical address of the first record), u32 the
  number of records N, u32 flags (bit 0: the walk was cut, at 100,000 records or a record
  outside RAM; never set in the capture), u32 0; then N records in chain order, each u32
  byte count, u32 source, u32 destination, u32 next (the record's four words as the GT64010
  reads them), followed by the byte count's data rounded up to a whole word (zero padding),
  as little-endian words. Time: the enable write's. A destination outside 0x08000000 to
  0x08FFFFFF is not the card (every chain of the game ends with a one-word record into RAM,
  measured); the card never sees those words.
- **4, chain delivered** (40 bytes): u32 head, u32 the words the card received from the chain,
  u32 how many of them differ from the record data or destination, u32 0, u64 the time of
  the chain's first word at the card. Time: the last word's at the card.
- **5, a held CPU store reaching the card** (32 bytes): u32 address, u32 mask, u32 value, u32 0,
  for a CPU store (type 1, earlier) that reached the card later than it was made. Time: its
  arrival.
- **6, frame** (32 bytes): u32 MAME's screen frame number, u32 visible width, u32 visible
  height, u32 0. Time: the frame's (the primary screen's VBLANK start). The same frame has its
  line in `frames.txt`.
- **7, end** (32 bytes): u32 chains started, u32 chains delivered, u32 1 if a chain was still
  being delivered at the end, u32 0. The last record.
- **8, chain words as received** (32 + 16 × N bytes): u32 head, u32 N, u32 0, u32 0; then N
  entries of u32 index (the word's position among the chain's words that reach the card, from
  0, in chain order), u32 the address the card received it at, u32 the value received, u32
  the byte mask. Written just before a chain's type 4 record, and only when N, the words
  that differ from the chain's recorded data, is not 0. A replay applies these values in
  place of the recorded ones: they are what the card received.

Version 1 of the format had no type 8. It was replaced by version 2 after the first capture
showed that MAME's DMA does not always deliver what RAM held at the enable (below).

`tools/mame/voodoostream.py` reads the file (`records(path)`), stdlib only; the tests use it.

What the capture holds (measured, run main2): 875,339 CPU stores, 21 PCI configuration
writes, 3,580 DMA chains (all delivered, none cut; 3,116 of them carry movie frames to the
frame buffer, 464 only registers), 1,305 held CPU stores reaching the card later, and 8,123
frames. The DMA delivered 321,655,926 words to the card: 319,078,400 to the frame buffer and
2,577,526 to the registers. The first CPU store is at 5.192809 s after power-on, the entry
being at 5.003570 s. Two runs of the same capture (main and main2, the second with the type 8
records added) gave the same counts and the same frames byte for byte.

Completeness, against the earlier independent counts (measured; `tests/test_frames.py`,
`test_stream_complete`, and `m3_derive.py counts`):
- Per raw card offset, the stream's CPU stores up to 90 s after power-on equal M0's CPU tap
  (`mame/voodoo-tap/voodoo-tap.txt`, 90 s from power-on, inside and outside GAME.EXE together)
  exactly, for all 132 register offsets M0 saw written and the frame buffer and texture
  memory: 859,092 writes.
- Per raw card offset, the DMA words over the stream's 150 s equal `dma0.txt`'s records
  (M2's facts-A2 run, the same span) exactly: 321,655,926 words.
- Texture memory: 836,287 writes, all by the CPU, the same number at 90 s and at 150 s; it is
  the port's 150 s count of M2 and M0's inside plus outside count.
- No CPU store of the stream has a pc outside GAME.EXE (0x800C4000 to 0x801A4223). M0's
  "outside GAME.EXE" writes are therefore the game's (`hardware-usage.md`).

The DMA does not always deliver what RAM held at the enable (measured). The capture compares
every word the card receives from a chain with the data it read at the enable. Up to 146.87 s
after power-on every chain arrived as recorded. From then to the end, 147 of the movie
chains, alternately from the descriptor chains at 0x2375C0 and 0x3175C0, arrived with between
43,281 and 92,223 of their 102,884 words different, 8,805,173 words in all. In each case the
received words are exactly what the next chain from the same source buffer recorded at its
enable, 110.9 ms later (145 of the 147; the last two have no later chain in the span). So
the game writes the next movie frame into the buffer while MAME's DMA, which reads its
source a burst at a time as it goes (read, `gt64xxx.cpp`), is still reading it (inferred).
The type 8 records hold the received values, so a replay that applies them gives the card
exactly what MAME's card got.

## The frames: `frames.txt` and `frames/`

`frames.txt` is text: a first line starting with `#` that names the fields, then one line per
frame MAME produced from GAME.EXE's entry to 150 s after it: `frame time_ns width height
sha256`. `frame` is MAME's screen frame number (decimal), `time_ns` the frame's time in ns
since power-on (the floor of its picoseconds), `width` and `height` the visible area, and
`sha256` the SHA-256 (lower-case hex) of the visible pixels as 24-bit RGB rows: R, G, B bytes
per pixel, rows top to bottom, no padding. MAME's pixels are its 32-bit 0xAARRGGBB words, so
these are the screen's colours after the card's output stage, as a person sees them.

`frames/NNNNN.rgb` (NNNNN the frame number, five digits) holds the same bytes the hash covers,
width × height × 3 of them, for every frame whose number is a multiple of 30 and every frame
whose set of draw modes differs from the last one in use. A frame with no draws changes no
mode, so the set in use stays that of the last frame with draws (4,540 of the 8,123 frames
have none, because the game draws once per scheduler pass). A frame's set of draw modes is computed
from the stream by `m3_derive.py frames`: replaying the stream's register writes in order (the
CPU's at their time, a DMA chain's at its start), each triangleCMD, ftriangleCMD or
fastfillCMD write and each LFB write adds the tuple (kind, fbzColorPath, fogMode, alphaMode,
fbzMode, lfbMode, textureMode, tLOD, tDetail) as they then stand to the set of the next frame
record. The selection's files are copied from `raw/main/frames-all/`, which holds every
distinct frame once, as `<sha256>.rgb`.

Why `-video none` gives the pixels (read, `screen.cpp`): the screen's bitmap is drawn by the
partial updates whatever the video output, and only `update_quads`, which runs for a live
render target only, swaps it for the next frame. With `-video none` there is no render
target, so at the frame notifier `pixels()` reads the bitmap just completed. Measured: under
`-video none` the frames are drawn and change. The capture holds 2,970 distinct pictures
among its 8,123 frames, the frames looked at show attract mode's screens (frame 2,000 the
"Local Legend" text over the moon, frame 7,000 the CarnEvil logo, both with "INSERT 2 COINS"),
and nothing had to be installed for it. So `-video none` was used, as for M2's snapshots.

Note for Task 5 (read, `voodoo.cpp` and `screen.cpp`): MAME's frame is the composite of its
partial updates. The card updates the screen up to the current scanline before each swap, so
a frame in which a swap lands mid-scan shows the old buffer above that line and the new one
below. A replay that renders the displayed buffer once per frame matches only frames whose
swaps all land in the vertical blank.

What the frames show (measured, run main2): 8,123 frames, numbered 285 to 8,407 without a
gap. Frames 285 to 373 (to 6.561 s after power-on) are 640 × 480 and step by 17,543,859 or
17,543,860 ns, MAME's default screen at 57 Hz; from frame 374 (6.580 s), after the game has
programmed the video timing at 6.567 s, every frame is 399 × 256 and they step by 18,476,190
or 18,476,191 ns, 291 rows at 15,750 Hz (`tests/test_frames.py`, `test_frames_listed`). The
8,123 frames hold 2,970 distinct pictures. `frames/` holds 309 of them: the 271 numbered by
30 and 38 more where the set of draw modes changed (41 changes, 3 of them on a multiple of
30); the draw modes take 19 distinct sets over the run.

## Timings: `cycles.txt`, `slot-costs.txt`, `pace.txt`

All cycle counts are MAME's `totalcycles` of the main CPU, 150 MHz (one cycle is 20/3 ns;
`m3_derive.py` converts with that, as `m2-facts` does).

**One MAME cycle in instructions** (measured; `cycles.txt`, `m3_derive.py cycles`). The run
traces ten stretches of the CPU, at 10, 25, 40 and so on to 145 s after the entry, each from
one of the script's periodic callbacks to the first one at least 20 ms later, which in
practice is two frames, 36.95 ms, 5,542,854 to 5,542,861 cycles. Under `-nodrc` the
stretches executed 5,537,416 to 5,537,668 instructions, of them 2,732,790 (the first, at
10 s, with half its instructions outside GAME.EXE) to 5,531,410 in GAME.EXE; one cycle is 0.999062
instructions, that is 1.000939 cycles per instruction in eight stretches, 1.000937 in the one
at 130 s and 1.000983 in the one at 10 s. With the DRC the stretches executed 5,506,661 to
5,540,765 instructions, 1.000987 cycles per instruction in six stretches and from 1.000377 to
1.006574 in the others (the 10 s one, with 3,382,410 in GAME.EXE, the highest). So in MAME a
cycle is an instruction to within 0.1% in GAME.EXE's steady attract-mode code under either
core, the about 5,200 extra cycles per 5.54 million being instructions that MAME charges more
than one cycle for (inferred; not broken down here). The trace's noloop option folded no
instructions (0 in every stretch), so every instruction executed is a line of the trace.

**Loader slots** (measured; `slot-costs.txt`, summarised by `m3_derive.py summary` into
`raw/main2/slot-summary.txt`). The run logged 5,939,284 slot calls in 150 s; 5,939,265 of them
returned within the run, and 5,938,668 took no exception between the call and the return,
which are the ones the medians below use (cycles include everything the loader does,
the stub's jump and the return included). The ioctl slot 0x0C8 is nearly all of them and
nearly constant per request code: 61 or 62 cycles for the 0x69xx requests (0x6908 1,230,909
calls, 0x6909 1,679,792), 80 for 0x7401 (1,230,858), 74 for 0x7405 (448,838) and 0x7406, 70
for 0x7409 (1,230,937), 60 for the DMA register write 0x7301 (14,320), 85 for 0x7403 and 69
for 0x740B (7,160 each); every one of its 29 request codes but 0x690A (62 to 126) has min =
max or within one cycle. The others, as median (min to max, calls):
- close 0x018 on a file, 889 (33 to 889, 168);
- find-first 0x038, 598,835 (2,542 to 769,684, 113): it reads the disk, and its cost follows
  the directory search, not an argument;
- open 0x088, 3,391 (394 to 50,497, 188), by the same disk work;
- read 0x090: from the CMOS (fd 3, 4 bytes) 466 every time (2,503); from a file (fd 7)
  10,209 (830 to 37,383, 508), which depends on the byte count n and on whether the loader's
  disk cache holds the data (8,192-byte reads take 830 to 14,491);
- write 0x0C0: to the console (fd 1 and 2) exactly 443 + 35 × n cycles for n bytes, the fit
  of all 24 calls with an error of 0; to the CMOS (fd 3) 472 every time (1,074); to a file (fd
  7) 4,520 (1,112 to 117,101, 39), disk work again;
- 0x0E8 3,084 (3,580, every one), 0x158 (the raw disk transfer of the movie) 3,416 (3,401 to
  3,416, 3,116), 0x1D8 19 (3,123), 0x128 4 (3,122), 0x110 305 or 329 (16), 0x0F0 and 0x108
  59, 0x1E0 31, 0x220 24 to 34, 0x200 66 and 88, 0x1E8 17 and 27, 0x0E0 38, 0x118 15, 0x1A8,
  0x1F0 and 0x1F8 4.
For the disk-reading slots (0x038, 0x088, read and write on fd 7) no line in one argument
fits: the best, against n, leaves an RMS error of 1,989 cycles for reads against a spread of
3,111, so their cost is set by the disk and the cache, not by an argument (inferred).

**Interrupts** (measured; the `irq` lines of `slot-costs.txt`). From the exception vector to
the game handler's first instruction, and from the handler's return to the loader's eret:
the VBLANK handler 0x800C6030 (7,887 times) 301 cycles to it (min 301, max 1,128) and 178
from it (178 to 181); the GT64010 handler 0x8014FDF0 (3,580 times, one per DMA chain) 400 and
660 every time; 0x8013F678 once, 280 and 145.

**Pace** (measured; `pace.txt`, from the same run as the stream). The 25 console writes, the
7 task creations and 2 exits, 7,887 retrace interrupts and 3,580 scheduler VBLANK waits. The
task events and spin waits are M2's `tasks.txt` and `spin.txt` to the nanosecond (within the
1 ns of rounding), and the console writes have M2's `console.txt` text byte for byte, at
times within 5.7 µs of it (M2's came from another run, at microsecond resolution). The first
retrace interrupt is at 9.296769 s after power-on, when the game has enabled it, and they
then step by 18,476,187 to 18,476,194 ns.

## The feature census (from the port)

`feature-census.txt` is the port's, not MAME's: the 150 s run of M2's trace (`carnevil --disk
carnevil.raw --seconds 150` with a fresh overlay and NVRAM) with the environment variable
`CARNEVIL_CENSUS` naming the file (`runtime/main/trace.c`, "the feature census", gives the
format). For every triangle, fastfill and LFB write the card model receives, the census
records every feature the draw's modes ask for that the model does not implement, not only
the first one, which is all M2's drop counts could say. It only counts: the run with it gives
the same trace, overlay, NVRAM, console and standard error, byte for byte, as the run without
it (measured; trace SHA-256 88707378f3b0..., the M2 baseline). Its own consistency check (for
each triangle, the first feature of the census's set in pipeline order is the one
`vfb_capability` stops at) counted 0 errors (run).

All counts below are the port's 150 s (run). They are the features Tasks 6 to 8 must
implement, in the order of MAME's pixel pipeline, which is the order `vfb_capability` checks
them in.

Triangles: 127,242, of which 258 are drawable today. Those 258 are the CPU's start-up checks
(fbzColorPath 0x00000002 and 0x08000001, fbzMode 0x300 and 0x200). The other 126,984 are the
float triangles the DMA delivers through the alternate map, and none of them is drawable.
They need:
1. sub-pixel correction (fbzColorPath bit 26): 126,984;
2. a colour combine other than the pass-through (fbzColorPath 0x0C002435): 126,484; the other
   500 have fbzColorPath 0x0C000035, which needs only the texture path;
3. the depth test (fbzMode bit 4): 126,984;
4. the alpha test (alphaMode bit 0): 126,984;
5. alpha blending (alphaMode bit 4): 126,984;
6. the depth or alpha buffer write (fbzMode bit 10): 30,396;
7. perspective-corrected texturing (textureMode bit 0): 126,984;
8. more than one LOD, that is mipmapping (tLOD's lod_min other than lod_max): 126,484;
9. bilinear filtering: 126,984;
10. a texture format other than RGB 565: 126,484, all of them format 13 (textureMode
    0x0C261D0F); the other 500 are RGB 565 (0x0C261A0F);
11. a texture combine other than the TMU's own texel: 126,984.

Not needed by any draw of the run: Gouraud-only colour, the chroma key, stippling, the alpha
mask, fog (fogMode is 0 for every triangle), the TMUs disabled, a TMU off, trilinear
filtering and the draw buffers 2 and 3. The 126,984 triangles fall into three combinations
of these features: 96,588 need all except the buffer write (fbzMode 0x000342F9 96,372 times
and 0x000B43F9 216), 29,896 need all eleven (fbzMode 0x000B4779), and 500 need all except the colour combine,
mipmapping and the texture format (fbzMode 0x00034679).

Fastfills: 4,074, all drawable today (fbzMode 0x00034629 3,273 times, 0x00034639 520,
0x000B4739 277, and the start-up checks' 4).

LFB writes: 335,155,212 words, of which the 12 of the start-up checks are drawable. The other
335,155,200 are the movie frames (3,273 chains of 102,400 words), all with lfbMode 0x0000201D,
and need one feature only: an LFB write format other than RGB 565 or depth, here format 13
(lfbMode bits 0 to 3). None of them asks for the pixel pipeline, another lane order or a swap.

Per frame (the port's VBLANKs, 8,072 of them): 4,399 frames need nothing the model lacks
(4,071 frames have draws at all); 3,273 are movie frames, which need the LFB format and the
triangle features other than the buffer write; 381 need all eleven triangle features; 19
need the triangle features other than the buffer write and no LFB format. The first frame
needing a missing feature is the port's 27th (1.345 s after GAME.EXE's entry), the first
movie frame its 445th (9.068 s). The port's frames
are not MAME's: the port's 150 s cover a different share of attract mode (M2-report.md, "The
Voodoo's write counts"), so these per-frame sets are not keyed by MAME's frame numbers.

## clutData: 4,356 against 33

Resolved: the two counts cover different spans, and MAME's card receives 4,356 clutData
writes in the port's span too (measured, the stream). The stream holds 4,356 CPU stores to
clutData (offset 0x228) in the 150 s after GAME.EXE's entry and no DMA word to it. The first
33 are written at 9.289 s after power-on, 32 of them a grey ramp (entry n gets n << 24 |
0x080808 × n) with the records' pc field 0x80162924 and one with 0x80162938, and they are
all M0's 90 s tap saw. The other 4,323 come from pc 0x8014FC18
between 127 s and 148 s after power-on, after M0's run had ended. So the port's 4,356 in its
150 s equal MAME's, and nothing about clutData is unexplained.

The same holds for fogColor, M2's other open count (3 in the port against 2 in M0's tap): the
stream holds 2 CPU stores (6.553 s and 6.567 s, pc 0x80157BE4) and 1 DMA word, 3 in all,
which `dma0.txt`'s one DMA word already showed (measured).

## Recomputing

From the share's `mame/m3-facts/`, with `D=tools/mame/m3_derive.py` (the scripts as run are
in `scripts/run2/`):
- `python3 $D slots raw/main2/debug.log.gz > slot-costs.txt`, then `python3 $D summary
  slot-costs.txt` for the medians and fits;
- `python3 $D pace raw/main2/debug.log.gz raw/main2/console-bytes.txt ../m2-facts/tasks.txt >
  pace.txt`;
- `python3 $D cycles raw/main2/debug.log.gz nodrc raw/cyc-drc2/debug.log drc > cycles.txt`;
- `python3 $D frames voodoo-stream.bin frames.txt raw/main2/frames-all frames` (frames.txt
  itself is written by `frames_helper.py` during the run);
- `python3 $D counts voodoo-stream.bin ../voodoo-tap/voodoo-tap.txt ../m2-facts/dma0.txt` for
  the completeness counts;
- the census: `CARNEVIL_CENSUS=feature-census.txt carnevil --disk carnevil.raw --seconds 150
  --overlay O --nvram N --trace T` with a fresh overlay and NVRAM.
