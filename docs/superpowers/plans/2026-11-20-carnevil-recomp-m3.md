# CarnEvil M3: The Picture Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** `carnevil --window` shows the game's attract mode on the Mac at the board's speed, and every frame the card model produces from MAME's own stream of Voodoo writes is, pixel for pixel, the frame MAME showed.

**Architecture:** M2's software model of the Voodoo (`runtime/hw/voodoo_fb.c`, `voodoo_tmu.c`) is completed until nothing attract mode draws is dropped: the whole pixel pipeline, the texture unit, the frame-buffer write modes of the movie frames, and the card's output stage (the DAC's colour table). It is checked by replaying a MAME capture of every write that reached the card and comparing the screen at every frame. The virtual clock is re-based on instructions executed, so that it follows the board's pace, and a window (SDL2) shows the displayed buffer from the main thread while the machine runs on its own threads, paced against the host's clock. OpenGL is not part of this plan: it is M3b, planned after this one and tested against this renderer.

**Tech Stack:** C11 with POSIX threads, the host's `cc` and `make`; SDL2 built from source for the window only; Python 3.12+ stdlib for tools and tests (`unittest`); MAME 0.276 in the Linux container as the oracle.

**Spec:** `docs/superpowers/specs/2026-11-19-carnevil-recomp-design.md` (section 4 "Runtime", section 5 "Verification", and every "Corrections" section, including "Corrections from M3 planning"). Findings this plan builds on: `docs/analysis/M2-report.md` ("The clock", "The Voodoo's write counts", "What M3 (the picture) needs from here", "Open items"), `docs/analysis/hardware-usage.md` ("The Voodoo model", "Known gaps in the card model"), `docs/analysis/runtime.md`.

## Decisions this plan takes

Each is recorded in the spec's "Corrections from M3 planning". The first is the user's (2026-11-20); the others can be overruled before the task that carries them starts.

- **Software first, OpenGL next (user's decision).** M3 completes the software renderer and puts it on screen. The OpenGL renderer of the design becomes M3b, its own plan, with this renderer as its in-process reference. The master plan's M3 exit ("attract mode matches MAME visually on the Mac") is met here, more strongly than by eye: exact frames.
- **The oracle is a replay, not a side-by-side run.** The port and MAME do not reach the same frame at the same time (the DCS responder is faster than the board; the clock's pace was not the board's). So MAME's frames are compared with the frames the card model produces from MAME's own write stream, replayed at MAME's times. The full run is checked separately, by how many of its frames occur among MAME's.
- **Frames are compared at the screen, after the DAC's colour table**, as 24-bit RGB of the visible area, because that is what MAME can dump and what a person sees. The comparison is exact: no tolerance.
- **Each pipeline unit is implemented whole, from MAME's model**, not only the modes attract mode uses. Modes that no capture exercises are listed in `hardware-usage.md` as "from MAME's model, not exercised". The capability rule stays: a draw that needs something still unimplemented is counted and dropped, never drawn wrong.
- **Time is instructions executed.** The emitter charges each basic block its instruction count; the clock converts at the CPU's rate, with MAME's cycles per instruction as measured in Task 3. Native stand-ins charge the time the loader's code took in MAME, per slot, measured. Headless runs stay deterministic.
- **The window never touches guest state.** The main thread owns the window and the host's event loop; the machine (the scheduler's context and the task contexts) runs on other threads. A finished frame is copied across under one lock. Pacing sleeps the machine at each retrace and reads the host clock only to decide how long. A windowed run and a headless run of the same length write the same trace.
- **SDL2 is fetched and built from source, outside git.** A pinned release tarball (version and SHA-256 in the script) is downloaded into `third_party/` (git-ignored) and built as a static library into the build folder. Nothing is installed on the host. `make carnevil` without it builds the headless program exactly as now.
- **Input stays out.** The window handles close, Esc and resize only. Gun, coin and start are M4.

## Global Constraints

- No game data, extracted files, ROMs, RAM dumps, MAME captures, frames or generated C in the git repo, ever. Generated C goes to `$CARNEVIL_WORK/generated`, objects and binaries to `$CARNEVIL_WORK/build/<uname -s>-<uname -m>` or a temp dir, MAME outputs to `$CARNEVIL_WORK/mame/m3-facts/`. `CARNEVIL_WORK` defaults to `/Volumes/archive/reincarnevilation/work` (the Linux container: `/mnt/reincarnevilation/work`). Notes and config may hold addresses, counts and short strings, not code listings.
- BYOCHD: the program takes the user's own `carnevil.raw` and opens it read-only. Implementers never `git push`, never amend a commit, and add no Claude attribution.
- Nothing is installed on the Mac or in the Linux container. Python is stdlib only. Runtime C uses the C library and pthreads only, except `runtime/ui/`, which may use SDL2. No file outside `runtime/ui/` includes an SDL header. MAME runs only in the Linux container (`tools/mame/README.md` says how).
- Never run `head` or `tail` in any form. Never print secrets. `rm -rf` and `curl` are blocked; delete nothing you did not create; downloads use Python's `urllib`.
- One supported revision: `GAME.EXE` SHA-256 `f9455ce801d2e5c26a7b6e00eff88efa573deb7ab15fa29f9c90100623bfd3a6`.
- Tests that need game data use `tests/gamedata.py` and skip when the file is missing. Tests that need a C compiler, or SDL2 built, skip, naming what is missing. The suite must pass with `python3 -W error -m unittest`, with the share mounted and with `CARNEVIL_WORK=/nonexistent`, and with SDL2 not built.
- C flags for every C file: `-std=c11 -O2 -ffp-contract=off -frounding-math -fno-strict-aliasing -fwrapv`, never `-ffast-math`. Runtime C also builds with `-Wall -Wextra -Werror`. Test binaries are also built with `-fsanitize=undefined -fno-sanitize-recover=undefined`.
- Three-way parity from M1 holds: whatever the emitter does at an address, the interpreter does too. From Task 4 that includes time: at every check point, bus access, loader call and host switch, both modes have charged the same count.
- The runtime never answers a request it does not model by guessing. An unmodelled slot, ioctl, bus address, register or command stops the program, naming it. A draw the card model cannot render is counted and dropped, and a read-back of a buffer holding dropped drawing stops. The Voodoo's rules come from MAME 0.276's BSD-3-Clause model, read as reference into a scratch folder, never copied into the repo; the code is written fresh.
- Guest-visible state never depends on the host: not on the host's clock, the window, the display's refresh rate or the thread timing. Only `runtime/main/pace.c` and `runtime/ui/` read the host's clock.
- Every statement in a doc is marked measured (MAME), read (disassembly), from MAME's model, or inferred. Docs are human-readable, in complete sentences, with no markdown tables and no internal host names or IP addresses under `docs/analysis` and `docs/*.md`.

## Review Focus

1. **The window goes away while the machine is busy or asleep** (close button, Esc, Ctrl-C, during a pacing sleep or a long card hold): the run ends within a second, the NVRAM is saved, the overlay synced and the trace closed, as for SIGINT; no thread is left blocked. Tests in Task 9.
2. **No window can be opened** (an ssh session, no display, a program built without SDL2 given `--window`): one clear message and exit 2 before the overlay or NVRAM is created. Tests in Task 9.
3. **The host stalls or is slow** (laptop sleep, a debugger, the window dragged, a host slower than the board): pacing resynchronises without a burst of catch-up frames and without a stop, and guest-visible state is unchanged. Tests in Task 9.
4. **A draw the model still cannot render** (a mode only play uses): counted and dropped, the picture carries on, the reason is in the end-of-run totals, and only a read-back of that buffer stops. Tests in Tasks 6 to 8.
5. **`--dump-frames` into a folder that is missing, not writable, or fills up:** refused before the run when it can be known, and otherwise a stop naming the file, like the other host I/O errors. Tests in Task 5.

---

## File structure

- `runtime/include/le.h` (new): the little-endian and hex helpers now copied in four files.
- `runtime/hw/voodoo.c` (from `voodoo_null.c`): registers, status, FIFOs, the hold, dispatch. `voodoo_video.c` (new, split out): video timing, retrace, swaps. `voodoo_pci.c` (new, split out): PCI configuration.
- `runtime/hw/voodoo_fb.c`: frame-buffer memory, layout, LFB, fastfill, triangle set-up and scan conversion. `voodoo_pix.c` (new): the per-pixel pipeline shared by triangles and LFB writes. `voodoo_tmu.c`: the texture unit. `voodoo_screen.c` (new): the DAC's colour table and the screen read-out.
- `runtime/main/frames.c` (new): `--dump-frames`. `runtime/main/pace.c` (new): virtual to host time.
- `runtime/ui/ui.h`, `window.c` (new, SDL2), `window_none.c` (new, the build without SDL2).
- `carnevil_tools/emit.py`, `recomp.py`, `functions.py`: block costs. `runtime/core/clock.c`, `runtime/interp/interp.c`: the cycle clock.
- `tools/mame/m3facts.lua`, `tools/mame/voodoostream.lua`, `tools/fetch_sdl.py` (new).
- `tests/test_frames.py`, `test_voodoo_pix.py`, `test_voodoo_tex.py`, `test_pace.py`, `test_window.py` (new); `tests/harness/frames_driver.c` (new).
- `docs/analysis/M3-report.md`, `frame-capture.md` (new); `hardware-usage.md`, `runtime.md`, `recompiler.md`, `docs/getting-started.md`, `how-it-works.md`, `roadmap.md` (modify).

---

### Task 1: What M2's re-check left open

Behaviour fixes only; no file is moved. The list is in `docs/analysis/M2-report.md`, "Left open by the re-check of the fix wave".

**Files:**
- Modify: `carnevil_tools/recomp.py`, `carnevil_tools/cli.py`, `runtime/interp/interp.c`, `runtime/core/irq.c`, `runtime/core/exc.c`, `runtime/hw/dcs_stub.c`, `runtime/disk/image.c`, `runtime/main/carnevil.c`, `runtime/stub/replay.c`, `Makefile`
- Test: `tests/test_interp.py`, `test_recomp.py`, `test_clock_irq.py`, `test_dcs.py`, `test_disk_c.py`, `test_boot.py`, `test_functions.py`

**Interfaces:**
- Produces: `uint32_t exc_raise(uint8_t *ram, cpu_t *c, int code, uint32_t epc, int in_delay_slot);` (the new last argument; with it set, `epc` is the branch's address and Cause bit 31 is set, and the returned resume pc is judged against the branch). `rt_fp_trap` and `rt_break` gain the same flag from the emitter and the interpreter.

- [ ] **Step 1: Failing tests.**
  - `slot-one-by-zero` in `tests/test_interp.py` (lines 266 and 277 pin the wrong value): an FP divide by zero in a delay slot records EPC = the branch's address and Cause bit 31 set, in both modes. Add the same for `break` in a delay slot, and a case not in a slot with bit 31 clear.
  - `test_cli_reports_output_path`: the functions command's last line names the file it wrote.
  - `test_stop_in_stop_hook_keeps_trace_line`: a stop inside the stop hook during an at-stop function does not suppress a later stop's trace line.
  - `test_frames_bounded`: `--frames` above the Voodoo clock's range is refused like `--seconds` (exit 2).
  - `test_soundin_read_while_unseen_stops`: a SOUNDIN read while one of the five later commands is unseen stops, naming it.
  - `test_two_runs_one_overlay`: a second program opening an overlay another holds is refused with one line, exit 2 (an advisory lock on the overlay file; M2 review M12).
  - `test_stale_generated_detected`: `make carnevil` against a `generated/` folder whose manifest names another recompiler format or another functions-file hash fails with a message saying to run `make recomp` (M2 review M8).
  - `test_interrupted_boot` no longer depends on wall-clock time: it signals on a line the program prints, not after a delay. The reset step of the unseen-commands test asserts the state after the reset.
- [ ] **Step 2:** Run; expect assertion failures.
- [ ] **Step 3:** Implement. Rewrap `runtime/stub/replay.c:14` to 100 columns.
- [ ] **Step 4:** `make recomp linkcheck smoke replay carnevil`, the suite both ways. The 150 s trace must be byte-identical to M2's (SHA-256 beginning `88707378`), since attract mode reaches none of this.
- [ ] **Step 5:** Commit, one per item: `recomp, interp: a trap in a delay slot records the branch and BD`, and so on.

### Task 2: Structure, with no change in behaviour

M2 review M5, M6 and M7. The proof is that nothing observable moves.

**Files:**
- Create: `runtime/include/le.h`, `runtime/hw/voodoo_video.c`, `runtime/hw/voodoo_pci.c`
- Rename: `runtime/hw/voodoo_null.c` to `runtime/hw/voodoo.c` (`git mv`)
- Modify: every file that defines its own `get32`, `put32` or `hex`; `runtime/hw/hw.h`, `runtime/include/machine.h`, `runtime/loader/loader.h`, `Makefile`, `docs/analysis/runtime.md`, `hardware-usage.md`

**Interfaces:**
- Produces: `le.h` with `static inline uint32_t le32(const uint8_t *p)`, `le16`, `put_le32`, `put_le16`, and `void hex_of(const uint8_t *d, size_t n, char *out)`; one `rt_stopf(const char *fmt, ...)` in `recomp.h` replacing the four private stop wrappers.
- Produces the layering rule, written at the top of `machine.h` and checked by a test: `core` includes nothing from `hw` or `loader`; `hw` includes `core` and not `loader`; `loader` may include both. Where a device now reaches into the loader's call context or globals, the loader passes what the device needs through a function in `hw.h`.

- [ ] **Step 1: Failing test.** `test_layering` in `tests/test_whole_image.py`: parses the `#include` lines under `runtime/` and fails on any that breaks the rule above, and on any definition of `get32`, `put32` or a private stop wrapper outside `le.h` and `recomp.h`.
- [ ] **Step 2:** Run; expect it to list today's violations.
- [ ] **Step 3:** Move the code. No statement's meaning changes; `voodoo.c` keeps registers, status, FIFOs, the hold and dispatch.
- [ ] **Step 4:** Zero warnings; the suite both ways; the 150 s trace, overlay, NVRAM and console output byte-identical to Task 1's.
- [ ] **Step 5:** Commit: `runtime: le.h, one stop wrapper, the layering rule; the Voodoo's video timing and PCI in their own files`.

### Task 3: The facts M3 needs, from MAME and from the port

Measurement only; no runtime behaviour changes. MAME runs in the Linux container; build on `tools/mame/m2facts.lua` (its `dma0` method reads each DMA chain from RAM at its start) and `voodooramp.lua`.

**Files:**
- Create: `tools/mame/voodoostream.lua`, `tools/mame/m3facts.lua`, `docs/analysis/frame-capture.md`
- Modify: `tools/mame/README.md`, `runtime/hw/voodoo_fb.c` and `runtime/main/trace.c` (the census only), `docs/analysis/hardware-usage.md`

**Produces, on the share under `mame/m3-facts/`:**
- `voodoo-stream.bin`: every write that reached the card from GAME.EXE's entry to 150 s after it, in the order MAME executed them, each with its time: CPU stores (address, size, value), PCI configuration writes, and each DMA chain with its start time, its records and its completion time. The format is defined in `frame-capture.md` and versioned in the file's first bytes.
- `frames.txt`: for every screen frame MAME produced in that span, its number, its time, the visible width and height, and the SHA-256 of its pixels as 24-bit RGB rows. `frames/NNNNN.rgb`: the pixels of every 30th frame and of every frame at which the set of register modes in use changed.
- `cycles.txt`: MAME's total cycles against instructions executed over ten stretches of GAME.EXE code of at least a million instructions each, with the DRC and with `-nodrc`.
- `slot-costs.txt`: for every loader slot call in 150 s of attract mode, the slot, its arguments, and the cycles from the call to its return; and for every interrupt, the cycles from the exception to the game's handler's first instruction and from its return to the resumed code.
- `pace.txt`: the times of the 25 console lines, the 9 task events and each retrace, as `console.txt` and `tasks.txt` of M2 give them, from the same run as the stream.

**Produces, from the port (150 s run):** `feature-census.txt`, every reason each triangle, fastfill and LFB write would be dropped today, not only the first, with counts per reason and per combination, and per capture frame the set of features its draws need. `vfb_triangle` gains a census mode that goes on past the first missing feature.

- [ ] **Step 1:** Write the scripts; run MAME (the screen must be rendered, so not `-video none` if that skips screen updates; say in the README which option was used and why).
- [ ] **Step 2: Checks, in `tests/test_frames.py` (game data):** `test_stream_complete`: the stream's per-register write counts equal `dma0.txt`'s and M0's CPU counts for the same span; texture writes total 836,287 at the time M2 measured them. `test_frames_listed`: frame times step by 18,476,190 ns ± 5 after the timing is programmed.
- [ ] **Step 3:** `frame-capture.md`: the format, how it was captured, what one MAME cycle is in instructions (measured), the slot costs as medians with their spread and, for slots whose cost depends on an argument, the fit and its error; the census as the list of features Tasks 6 to 8 must implement, in pipeline order, with counts. Resolve from the stream the open item "clutData 4,356 against 33".
- [ ] **Step 4:** Commit: `tools/mame: the Voodoo write stream, frames, cycle and slot-cost measurements for M3`.

### Task 4: The clock follows the work

**Files:**
- Modify: `carnevil_tools/emit.py`, `recomp.py`, `functions.py`, `runtime/include/recomp.h`, `machine.h`, `runtime/core/clock.c`, `runtime/interp/interp.c`, `runtime/loader/slots.c`, `runtime/core/irq.c`, `runtime/stub/*`, `config/boot_state.toml` if a constant moves, `docs/analysis/runtime.md`, `recompiler.md`
- Test: `tests/test_emit.py`, `test_recomp.py`, `test_clock_irq.py`, `test_interp.py`, `test_boot.py`, `tests/test_pace.py` (new)

**Interfaces:**
- Consumes: `cycles.txt`, `slot-costs.txt`, `pace.txt` (Task 3).
- Produces: `#define RT_COST(c, n) ((c)->slice -= (n))`, emitted as the first statement of every basic block after its `RT_CHECK`, `n` being the block's instruction count (delay slot included). The slice counts CPU cycles. `VCLOCK_NS_PER_CHECK` goes; `#define VCLOCK_CPU_HZ 150000000` and the measured cycles per instruction replace it. `uint64_t vclock_now(void)` still returns nanoseconds, floor(cycles × 20 / 3). `void vclock_charge(cpu_t *c, uint32_t cycles);` for stand-ins.
- The interpreter charges the same blocks at the same addresses, from a block table the recompiler writes into the generated folder (`const rt_block_t rt_blocks[]`, address and count); code outside any function charges one instruction at a time.
- Each loader stand-in charges its slot's measured cost (median, or the fit) and the interrupt dispatch its measured entry and exit cost, each constant quoted in `loader-services.md` as measured.

- [ ] **Step 1: Failing tests.**
  - `test_block_cost_emitted`: a function with two blocks of 3 and 5 instructions emits `RT_COST(c, 3)` and `RT_COST(c, 5)`; a block's count includes its delay slot once.
  - `test_time_is_instructions`: running a 1,000-iteration loop of 4 instructions advances `vclock_now` by 4,000 instructions' time ± one block, in emitted C and in the interpreter, equal to each other exactly.
  - `test_parity_at_bus_access`: at a bus read inside a loop, both modes report the same `vclock_now`.
  - `test_pace_like_mame` (game data): in a 20 s run the virtual times of console lines 13 to 25 and of the task events are within 2% of `pace.txt`; the scheduler's VBLANK-wait spin count has a median within 5% of MAME's 215,767.
  - `test_boot.py`'s existing comparisons (console, opens, task events, loader calls) still hold; the 150 s VBLANK count, 8,072 under the old clock, is measured again and pinned at its new value.
- [ ] **Step 2:** Run; expect failures.
- [ ] **Step 3:** Implement; `make recomp linkcheck smoke replay carnevil`; all M1 checks hold.
- [ ] **Step 4:** If the 2% or 5% bound cannot be met with per-slot costs, do not tune a free constant: record every residual and the largest unexplained interval in `runtime.md`, pin the bound achieved, and report DONE_WITH_CONCERNS.
- [ ] **Step 5:** The suite both ways; the new 150 s trace hash, identical on the Mac and in the Linux container, recorded in `runtime.md`. Commit: `recomp, runtime: virtual time counts instructions; stand-ins charge the loader's measured time`.

### Task 5: The screen, frame dumps and the replay harness

Everything that turns the frame buffer into a frame, and the test that all later tasks drive to exact.

**Files:**
- Create: `runtime/hw/voodoo_screen.c`, `runtime/main/frames.c`, `tests/harness/frames_driver.c`
- Modify: `runtime/hw/hw.h`, `voodoo.c`, `voodoo_video.c`, `runtime/main/carnevil.c`, `Makefile`, `docs/analysis/hardware-usage.md`, `docs/getting-started.md`
- Test: `tests/test_frames.py`, `tests/test_hw.py`

**Interfaces:**
- Produces: `int voodoo_screen(uint32_t *xrgb, int cap, int *w, int *h);` fills the visible area of the displayed buffer as 0x00RRGGBB through the DAC's colour table as MAME's model builds its pens, and returns the frame's number, or -1 before the video timing is programmed. `void voodoo_set_frame_hook(void (*fn)(void *), void *arg);` called once per frame at the moment MAME's screen updates. `int voodoo_frame_dropped(void);` whether the displayed buffer holds dropped drawing.
- `carnevil --dump-frames DIR [--dump-every N]`: writes `NNNNN.rgb` (24-bit rows) and `frames.txt` in the format of Task 3's.
- `frames_driver`: replays `voodoo-stream.bin` into the card model at the stream's times (DMA chains through the model's own delivery and hold) and prints, per frame, number, time, SHA-256 and whether it held dropped drawing.

- [ ] **Step 1: Failing tests.**
  - `test_clut_pens` (no game data): after the DAC writes of a linear table, pixel 0x8410 reads as the pen MAME's interpolation gives (the expected value computed in the test from the rule in `hardware-usage.md`); after a table of all zeros every pixel is black.
  - `test_screen_before_timing`: -1.
  - `test_dump_frames_refused` (Review Focus 5): a missing or unwritable folder gives one line and exit 2 before the overlay is created; a write failure during the run stops, naming the file.
  - `test_replay_frames` (game data): for every frame of `frames.txt`, either the replay's SHA-256 equals MAME's or the frame held dropped drawing; no frame that held none differs. It also reports how many frames are exact; the test pins that count as a floor that later tasks raise.
  - `test_replay_startup`: the frames before the first textured draw are all exact.
- [ ] **Step 2:** Run; expect failures.
- [ ] **Step 3:** Implement.
- [ ] **Step 4:** The start-up read replay (274,967 reads) still passes. Suite both ways. Commit: `runtime: the Voodoo's screen output, frame dumps, and the replay of MAME's write stream`.

### Task 6: The pixel pipeline

**Files:**
- Create: `runtime/hw/voodoo_pix.c`, `tests/test_voodoo_pix.py`
- Modify: `runtime/hw/voodoo_fb.c`, `hw.h`, `tests/harness/hw_driver.c`, `tests/test_voodoo_fb.py`, `docs/analysis/hardware-usage.md`

**Interfaces:**
- Consumes: the register state (`voodoo_reg`), `tmu_texel` as it is, the census (Task 3).
- Produces, internal to `runtime/hw/`: `struct pix_in { int x, y; int32_t r, g, b, a; int32_t z; int64_t w; uint8_t texel[4]; int has_texel; };` and `int pix_draw(const struct pix_in *in);` (1 drawn, 0 discarded by a test) implementing, in the card's order: stipple, the depth value (Z or W, with the W float format and the depth bias), the depth test, chroma key, alpha mask, alpha test, the colour and alpha combine units of fbzColorPath in full, fog (table, the iterated and W modes, fogColor), alpha blending with every source and destination factor, dither, and the RGB, depth and alpha writes with their masks. Triangle set-up gains sub-pixel adjustment and the iterated colour, alpha, Z and W gradients from the fixed-point and the float registers.
- The capability rule's list shrinks to what remains unimplemented; `vfb_capability` and the drop reasons change to match.

- [ ] **Step 1: Failing tests.** In `tests/test_voodoo_pix.py`, each with expected values computed in the test by a plain Python restatement of the rule in `hardware-usage.md` (not by calling the C code):
  - `test_subpixel_adjust`: a float triangle whose vertex A is at x.5, y.25 starts its iterated colour at the adjusted value.
  - `test_gouraud`, `test_depth_compare` (each of the 8 functions), `test_w_buffer`, `test_depth_bias`.
  - `test_colour_combine`: a table of fbzColorPath values (each select, zero-other, sub-local, each multiply factor, reverse, add, invert) against the restated equation.
  - `test_alpha_test` (8 functions), `test_alpha_blend` (each factor pair the census names, plus saturate), `test_fog_table`, `test_chroma_key`, `test_stipple`.
  - `test_write_masks`: RGB mask off writes depth only; aux mask off writes colour only.
  - `test_drop_reasons`: the reasons that no longer exist are gone; a mode still unimplemented is counted under its name and flags its buffers.
  - `test_replay_frames`: the exact-frame floor rises to every frame whose census features are all implemented after this task (the number is computed from `feature-census.txt` by the test, not typed in).
- [ ] **Step 2:** Run; expect failures.
- [ ] **Step 3:** Implement. Where MAME's model and the capture disagree, the capture wins and the difference is reported.
- [ ] **Step 4:** The start-up replay still passes; suite both ways. Commit: `runtime: the Voodoo's pixel pipeline`.

### Task 7: The texture unit

**Files:**
- Modify: `runtime/hw/voodoo_tmu.c`, `voodoo_fb.c`, `hw.h`, `tests/harness/hw_driver.c`, `docs/analysis/hardware-usage.md`
- Create: `tests/test_voodoo_tex.py`

**Interfaces:**
- Produces: `int tmu_texel(const struct tmu_iter *it, uint8_t rgba[4]);` (four channels now) for every texture format of the card (the 8-bit ones through the NCC tables and the palette, the 16-bit ones), perspective correction by W, the LOD from the gradients with the bias and the clamps of tLOD, mip-map levels and their layout in texture memory, point and bilinear filtering for minification and magnification, clamp and wrap per axis, the texture combine unit in full, and tDetail. Trilinear and the second TMU's path are implemented only if the census names them; otherwise they stay a drop reason.

- [ ] **Step 1: Failing tests,** expected values restated in Python as in Task 6:
  - `test_formats`: one texel of each format decodes to the expected 8-bit channels; an NCC texel through a written table; a palette texel.
  - `test_perspective`: S/W and T/W at three pixels of a triangle with W varying 1 to 4.
  - `test_lod_select`: gradients of 1, 2 and 4 texels per pixel choose levels 0, 1 and 2; the bias and the min/max clamps move it.
  - `test_bilinear`: a 2 × 2 texture sampled at a quarter offset gives the weighted mean with the card's 8-bit weights.
  - `test_clamp_wrap`, `test_texture_combine`, `test_mip_layout` (a write to level 2 lands where the layout rule says).
  - `test_unwritten_texel_stops` still holds for a read-back.
  - `test_replay_frames`: the floor rises as in Task 6.
- [ ] **Step 2:** Run; expect failures.
- [ ] **Step 3:** Implement.
- [ ] **Step 4:** The TMU check's 36 reads and the start-up replay still pass; suite both ways. Commit: `runtime: the Voodoo's texture unit`.

### Task 8: Frame-buffer writes, the movie, and every frame exact

**Files:**
- Modify: `runtime/hw/voodoo_fb.c`, `voodoo_pix.c`, `voodoo.c`, `hw.h`, `runtime/main/trace.c`, `tests/test_voodoo_fb.py`, `tests/test_frames.py`, `tests/test_boot.py`, `docs/analysis/hardware-usage.md`

**Interfaces:**
- Produces: `vfb_lfb_write` for every lfbMode write format, with the RGBA lanes, the word and byte swaps, and, under lfbMode bit 8, the pixel pipeline (`pix_draw`) with the constant Z and alpha of zaColor. The 335,155,200 movie words of 150 s are drawn.
- Whatever else the census still lists (for example a fastfill mode) is implemented here, or, if it cannot be from MAME's model, stays a named drop reason with its count in the report.

- [ ] **Step 1: Failing tests.**
  - `test_lfb_formats`: one write in each format lands as the expected pixel; a write through the pipeline with alpha blending blends.
  - `test_replay_frames_exact` (game data): every frame of `frames.txt` equals MAME's; no frame holds dropped drawing. This replaces the floor.
  - `test_no_drops_in_attract` (game data): the 150 s run's trace totals count zero dropped triangles, fastfills and LFB words.
  - `test_run_frames_occur_in_mame` (game data): of the frames a 150 s `--dump-frames` run writes after 10 s, the fraction whose SHA-256 occurs among MAME's is reported and pinned as a floor at the value measured.
- [ ] **Step 2:** Run; expect failures.
- [ ] **Step 3:** Implement. A frame that cannot be made exact is not waved through: report its number, the first differing pixel, the draw that wrote it and the cause as far as found, and report DONE_WITH_CONCERNS.
- [ ] **Step 4:** Record in `hardware-usage.md` the host time per frame of the replay on the Mac and in the Linux container (mean, 99th percentile). Suite both ways. Commit: `runtime: the Voodoo's frame-buffer write modes; attract mode's frames are MAME's`.

### Task 9: The window and real time

**Files:**
- Create: `tools/fetch_sdl.py`, `runtime/ui/ui.h`, `runtime/ui/window.c`, `runtime/ui/window_none.c`, `runtime/main/pace.c`, `tests/test_window.py`
- Modify: `runtime/main/carnevil.c`, `Makefile`, `.gitignore` (`/third_party/`), `tests/test_pace.py`, `docs/getting-started.md`, `README.md`

**Interfaces:**
- `tools/fetch_sdl.py`: downloads one pinned SDL2 release tarball from libsdl.org, checks its SHA-256 against the constant in the script, unpacks into `third_party/SDL2-<version>/`. `make sdl` builds it as a static library into `$BUILD/sdl/` with its own `configure` and `make`. `make carnevil WINDOW=1` links it and defines `HAVE_WINDOW`; without `WINDOW=1` the program links `window_none.c` and has no SDL symbol.
- `ui.h`: `int ui_open(int scale, int fullscreen, char *err, size_t errlen);` (0 or -1, before any run file is created), `void ui_frame(const uint32_t *xrgb, int w, int h);` (any thread; copies under the lock), `int ui_loop(void);` (the main thread; returns when the machine ends or the user quits), `void ui_quit_request(void (*fn)(void));`.
- `pace.c`: `void pace_start(void); void pace_frame(uint64_t virtual_ns);` sleeps until the host time that virtual time maps to; when the machine is more than 100 ms behind, it resets the mapping and counts a resync; `uint64_t pace_resyncs(void)`. `pace_set_clock(uint64_t (*now_ns)(void), void (*sleep_ns)(uint64_t))` for tests.
- `carnevil --window [--scale N] [--fullscreen] [--unpaced]`. With `--window` the machine runs on a thread of its own, which becomes the scheduler's context, and `main` runs `ui_loop`. The picture is scaled by whole factors, 4:3, nearest neighbour, centred on black. Close and Esc end the run through the same path as SIGINT, with exit status 0.

- [ ] **Step 1: Failing tests.**
  - `test_pace_maps_time` (no SDL): with a fake clock, 54 frames of 18,476,190 ns sleep 0.9976 s in total; a fake stall of 2 s gives one resync and no sleep shorter than zero or longer than a frame afterwards (Review Focus 3).
  - `test_window_missing` (Review Focus 2): a program built without `WINDOW=1` given `--window` prints one line naming `make carnevil WINDOW=1` and exits 2, and no overlay or NVRAM exists afterwards.
  - With SDL2 built, under `SDL_VIDEODRIVER=dummy` (game data): `test_window_same_trace`: a 20 s `--window --unpaced` run writes the same trace bytes as the headless 20 s run. `test_window_quit` (Review Focus 1): a quit event injected during a pacing sleep ends the program within 1 s, exit 0, with the NVRAM saved and the trace closed. `test_window_no_display`: with `SDL_VIDEODRIVER` naming a driver that cannot start, one line and exit 2 before any run file.
  - `test_no_sdl_outside_ui`: no file outside `runtime/ui/` includes an SDL header.
- [ ] **Step 2:** Run; expect failures.
- [ ] **Step 3:** Implement. The thread sanitizer run of `test_tasks` gains a windowed case where the sanitizer is available.
- [ ] **Step 4:** On the Mac, run `make carnevil WINDOW=1 && carnevil --disk … --window --seconds 60` and record in the report: frames presented, resyncs, the machine thread's CPU share. Suite both ways and with SDL2 not built. Commit: `carnevil: a window, and the board's speed`.

### Task 10: The M3 report and the documents

**Files:**
- Create: `docs/analysis/M3-report.md`
- Modify: `docs/getting-started.md`, `how-it-works.md`, `hardware.md`, `roadmap.md`, `tools.md`, `README.md`, `docs/analysis/runtime.md`, `hardware-usage.md`, the master plan's M3 entry, the spec ("Corrections from M3")

- [ ] **Step 1:** `M3-report.md`, in M2's report's form: the numbers (frames exact of frames compared; the run's frames that occur in MAME's; pace against MAME; host time per frame on both hosts), what was compared with MAME and how strong each comparison is, what was not checked or not built, every ruling and departure from this plan, what M3b (OpenGL) and M4 (input) need from here (M4 inherits M2 review M11, the task host stacks' size measured in play), and the open items by area.
- [ ] **Step 2:** The user-facing pages: how to build with the window, what the options do, what is and is not there yet (no sound, no input).
- [ ] **Step 3:** Every number in the report recomputed from its source by the task's reviewer. Commit: `docs: the M3 report`.

## Exit check

- `make carnevil WINDOW=1` on the Mac, then `carnevil --disk carnevil.raw --window`: the attract mode plays in a window at the board's speed until closed, and closing it leaves the NVRAM saved.
- `test_replay_frames_exact`: every frame of MAME's 150 s equals the model's, or the report lists each one that does not, with its cause.
- The 150 s headless run drops no draw, interprets nothing, and its trace is the same on the Mac and in the Linux container.
- The suite passes with the game data, without it, and without SDL2.
