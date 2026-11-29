# CarnEvil M5: The DCS audio board Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Each task is an independently testable deliverable with a fresh-reviewer gate. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** `carnevil --disk carnevil.raw --window` boots the game's real Midway DCS sound board (an ADSP-2115 running the game's own uploaded sound program), so the game produces its own, correct sound through the host audio device, *and* the game stops hanging on DCS waits — it reaches and plays through the levels (the Rickety Town second-level load) that froze under the stub, with the right music and effects at the right moments.

**Architecture:** M3's synthesised DCS responder (`runtime/hw/dcs_stub.c`), which answers an attract-measured handshake and discards every sound byte, is replaced by a faithful **DCS2 RAM-based stereo (Seattle)** board: an adapted MAME ADSP-2115 CPU core (`runtime/hw/adsp2115.c`, fixed-point ALU/MAC/shifter, four DAGs with modulo addressing, the 24-bit PM / 16-bit DM Harvard spaces, the SPORT1 autobuffer and the internal timer, decoded from the real `sound102.u95` boot EPROM) wired through the DCS2 glue (`runtime/hw/dcs.c`: the SDRC ASIC's bank/RAM mapping over 2 MB of DRAM, the host data-latch interface behind the existing register map, the boot, and the SPORT1 → ring-buffer → `audio_push` output path). The board advances deterministically from the virtual clock on the machine thread (one clock domain, as every other device), so its reply/status/IP3 timing — which feeds the virtual clock through IP3 — is reproducible Mac==container. A clean SDL audio output stage (`runtime/ui/audio.c`) drains the PCM. The pixel-exact replay path is gated away from the board and stays exact; the live 150 s trace is re-baselined to a new Mac==container hash because a real board booting `sound102.u95` adds the real boot wait the attract-tuned stub skipped.

**Tech Stack:** C11 with POSIX threads, the host's `cc` and `make`; the board's CPU core and glue are plain C (C library + pthreads only, no SDL), living under `runtime/hw/`; the audio output stage is SDL2 (built from source by `make sdl`, as M3 Task 9), the only new SDL file, under `runtime/ui/`. Python 3.12+ stdlib for tools and tests (`unittest`). MAME 0.276 in the Linux container as the informal audio oracle (`-wavwrite`).

**Spec:** `docs/superpowers/specs/2026-11-28-carnevil-dcs-audio-design.md` (the intent, the done bar, the approach, the Constraints, and the five "controller's call" resolutions). This plan honours all five. Findings it builds on: `docs/analysis/dcs-handshake.md` (the measured host↔board exchange and the register map), `docs/analysis/hardware-usage.md` ("By GAME.EXE's own code", the sound FIFO), `docs/analysis/runtime.md` ("The clock"), the M3 plan `docs/superpowers/plans/2026-11-20-carnevil-recomp-m3.md` (Task 4 the instruction clock, Task 9 the window and the machine-thread model). The MAME source adapted: `src/devices/cpu/adsp2100/adsp2100.cpp`, `adsp2100.h`, `2100ops.hxx` (the ADSP-21xx core) and `src/mame/shared/dcs.cpp`, `dcs.h` (the DCS glue), all `// license:BSD-3-Clause // copyright-holders:Aaron Giles`.

## Decisions this plan takes

The first five are the design's "controller's call" resolutions, binding on the task that carries them. The rest are decisions the design left to the builder; they can be overruled before the task that carries them starts, and each is called out where it lands.

- **The live trace is re-baselined, Task-4 style (controller's call).** A real ADSP booting `sound102.u95` adds the ~4 s DCS boot wait and real reply timing the stub skipped. M5 re-baselines the live 150 s trace to a new documented hash and keeps the **Mac==container** invariant at that new hash (Task 9). "No M3 regression" means the replay stays pixel-exact and the live trace stays Mac==container, not that its bytes are frozen. The pixel-exact replay path is gated away from the board (Task 9) and is genuinely unaffected.
- **Replace the responder, keep the register map (controller's call).** Most of `dcs_stub.c`'s internals — the `COMMANDS` table, the synthesised `soundstat`/`intstat`/`irq_update`, the 2-deep reply queue, the non-draining `SNDFIFO` — are **rewritten**, not re-routed. Only the host-facing register map / latch addresses (the `ioasic:` ioctls 0x6906–0x690A, 0x6911, INTSTAT, INTCTL, IP3; what the game reads and writes, already correct in `dev_ioasic.c`) are kept. Replies, SOUNDSTAT/IP3/FIFO status and draining all come from the real DSP + SDRC (Task 7).
- **A minimal test-only input-injection harness (controller's call).** M5 promotes the M4 gameplay spike's coin/Start/gun injection to a test-only harness (Task 10) purely to drive the game to the DCS-gated points for verification. It is NOT the home-port controller feature (a later milestone); it is gated so it never perturbs a default headless run.
- **Early real-time budget measurement, with a named fallback (controller's call).** Before the output path or the trace re-baseline is built, Task 4 measures interpreted-ADSP instructions/second on the machine thread and proves 16 MHz real-time holds, or triggers the named fallback: a **separate ADSP thread with a resampling bridge**, which makes reply timing non-deterministic and so **relaxes the live-trace Mac==container invariant for M5** (the trace becomes "same events, timing within tolerance"). We commit to the machine-thread design and treat the thread split as the documented escape hatch, decided on the measurement.
- **The MAME `-wavwrite` oracle is an informal sanity aid, not a gate (controller's call).** Per-scene RMS-envelope / coarse-spectral correlation (Task 11) catches gross wrongness (silence, wrong bank, white noise). It has no hard pass threshold; **by-ear and gameplay progression are the gate.**
- **The ADSP core is adapted as C, not transliterated C++ (builder's decision, Task 2/3).** MAME's `adsp21xx_device` methods become plain functions over an `adsp2115_t` struct; `2100ops.hxx`'s macros become `adsp2115_ops.h`, included by `adsp2115.c` exactly as MAME includes the `.hxx`. Only the ADSP-2115 configuration is built (MMAP=0 auto-boot, 1 KB booted internal PM, 512-word internal DM); the 2101/2104/2105/2181 variants, the BDMA/IDMA paths, and MAME's debugger/disassembler/save-state/hotspot machinery are dropped (YAGNI).
- **The board's memory and host latch live in `dcs.c`; the SDRC is a section of it (builder's decision, Tasks 5–7).** The SDRC is small enough not to warrant its own translation unit; its functions (`sdrc_w`, `sdrc_r`, `sdrc_remap_memory`, `sdrc_update_bank_pointers`) are developed in Task 5 inside `dcs.c`.
- **MAME's `dcs_polling_r/w` speedup hotspot is NOT ported (builder's decision, YAGNI).** It is a host-performance hack that short-circuits the DSP's idle poll loop; the port runs the poll loop for real. If Task 4's budget needs it, it is reconsidered there, not assumed now.
- **`sound102.u95` is supplied BYO, like the disk (builder's decision, Task 6).** The board loads the 32 KB boot EPROM from a path (`--sound-rom PATH`, default: `sound102.u95` beside `--disk`); absent, the board cannot boot and the run refuses in one clean line before any run file (the game would otherwise hang). Tests load it via `tests/gamedata.py` and skip when it is missing. No ROM enters the repo.
- **The audio output seam keeps the spike's `audio_open`/`audio_push`/`audio_close` in `ui.h`; the WAV stand-in (`audio_play_wav`) is dropped (builder's decision, Task 1).** `window_none.c` carries the no-op audio stubs for the no-SDL build, as the spike's structure already had.

## Global Constraints

- **Hardware, verbatim (from MAME `dcs.cpp`, confirmed):** CarnEvil is **DCS2 RAM-based stereo (Seattle)** — **ADSP-2115 @ 16 MHz** (`ADSP2115(config, "dcs2", XTAL(16'000'000))`), dual-channel (stereo) output, **SDRC ASIC** for RAM/ROM access, **2 MB** RAM (`set_dram_in_mb(2)`). Native output **~31250 Hz stereo S16** (SPORT1 autobuffer; `recompute_sample_rate` uses the external 31.25 kHz sample clock unless S1_CONTROL bit 0x4000 selects the internal clock). The ADSP runs **1 cycle per instruction** (`execute_min_cycles` = `execute_max_cycles` = 1).
- **BSD-3 adaptation WITH attribution.** Every C file adapted from MAME carries MAME's `// license:BSD-3-Clause` and `// copyright-holders:Aaron Giles` header plus a one-line "adapted for carnevil-recomp from <file>" note. The attribution and the other adapted-file headers (`adsp2100.h`, `2100ops.hxx`, `dcs.h`) are re-confirmed BSD-3 **before any code is copied** (Task 0). This project's own licence file lists the adaptation.
- **No Claude attribution on commits.** No `Co-Authored-By` trailer, no "Generated with Claude" line, on any commit or artifact. This overrides the harness's commit-message template. (The MAME BSD-3 attribution above is a *source-licence* requirement and is unrelated.)
- **The live-trace re-baseline keeps Mac==container.** The new 150 s headless trace hash is identical on the Mac and in the Linux container, recorded in `runtime.md` (Task 9). The clock getting *more* correct (modelling the boot wait) is progress, not a regression.
- **The pixel-exact replay path stays unaffected.** `test_replay_frames_exact` and the recorded-stream replay never route through the board; the ADSP is gated out of the replay path (Task 9). Those frames stay exact, no tolerance.
- **The build stays clean and the suite stays green both ways.** Runtime C builds with `-std=c11 -O2 -ffp-contract=off -frounding-math -fno-strict-aliasing -fwrapv -Wall -Wextra -Werror`, never `-ffast-math`; test binaries add `-fsanitize=undefined -fno-sanitize-recover=undefined`. The suite passes with `python3 -W error -m unittest`, with the game data and without it, with the share mounted and with `CARNEVIL_WORK=/nonexistent`, and with SDL2 not built. Tests needing the board ROM or the disk use `tests/gamedata.py` and skip when absent.
- **No game data, ROMs, RAM dumps, MAME captures or generated C in the repo, ever.** `sound102.u95`, `OSYS.BIN`, the `.BNK` banks and every MAME capture live under `$CARNEVIL_WORK` or are supplied BYO. Notes and config may hold addresses, counts and short strings, not code listings.
- **Fixed-point determinism, no host float in the board.** The ADSP core and the SPORT→PCM path are integer-only (the ADSP is a fixed-point DSP). No `float`/`double` appears in `adsp2115.c` or in `dcs.c`'s sample path, so the board's state and PCM are bit-identical Mac==container. Any host-side resampling for the audio device is downstream of the trace, inside `runtime/ui/audio.c` only.
- **The runtime never guesses.** An unmodelled ADSP opcode, an SDRC register value or a host command the board was never built to answer stops the program, naming it (`rt_stop`/`hw_stop`), rather than being faked — the same rule the rest of the runtime holds to.
- **Only `runtime/main/pace.c` and `runtime/ui/` read the host clock.** The board reads virtual time only. Guest-visible and board-visible state never depend on host timing.
- **Docs are human-readable prose,** marked measured (MAME), read (disassembly/source), adapted (from MAME's model) or inferred; no markdown tables, no internal host names or IPs under `docs/`.

## Review Focus

Five failure modes the spec implies that no single task's happy-path tests cover. Each names the task that owns its pinning test.

1. **ADSP fixed-point non-determinism (Mac≠container).** The core's ALU/MAC/shifter, the DAG modulo wraps, or a signed-shift / overflow path behaves differently on the two hosts (UB, host-width assumptions, or an accidental float), so the board's state diverges and the trace is no longer reproducible. Pinned in Task 2 (a determinism test hashing DM + the register file after a fixed-point-heavy sequence, required equal across a reference vector and across `-fsanitize=undefined`) and again at the whole-board level in Task 9 (the Mac==container trace hash).
2. **The boot wait changes the live trace wrongly.** The design *requires* the boot wait to appear; the risk is it appears with a host-dependent or run-dependent length (so Mac≠container, or two runs differ), or it does not appear at all (the board boots instantly, hiding the regression the re-baseline is meant to capture). Pinned in Task 9: the new trace hash is identical Mac==container, two headless runs are byte-identical, and the boot-wait is asserted present (the console sound-init events move to their post-boot virtual times).
3. **The handshake/ack is subtly wrong and desyncs the game.** The real board must give the acks the game expects; a wrong reply word, a missed IP3, or a mis-timed bank-load "ready" drifts game state (the permissive stub's exact failure) even when audio sounds fine. Pinned in Task 7 (the real board reproduces the measured attract handshake words/timing from `dcs-handshake.md`, byte-for-byte where the stub did, within the board's own timing where it now differs) and confirmed end-to-end in Task 10 (gameplay progresses past the old hang rather than desyncing).
4. **Real-time budget overrun.** ~16 M interpreted ADSP instructions/second now share the machine thread with the recompiled MIPS; if the host cannot hold it, the picture and sound starve. Pinned in Task 4 (the measured instruction rate on the machine thread must clear the real-time floor with headroom, or the fallback is taken and recorded).
5. **Audio ring-buffer under/overrun vs pacing.** The SPORT producer (machine thread, paced to the board's speed) and SDL's drain (the device's real rate) must balance; a too-small ring overruns (dropped samples, clicks) or underruns (gaps), and the producer must never block the machine thread on an audio lock. Pinned in Task 8 (a producer/consumer test at mismatched rates asserts no overrun past capacity, no underrun under nominal pacing, and a non-blocking push; the ring's fill high-water-mark is reported).

---

## File structure

- `runtime/hw/adsp2115.h` (new): the ADSP-2115 CPU core's public interface — the opaque `adsp2115_t`, reset, run, the PM/DM bus vtable, the IRQ input, the SPORT-tx and timer callbacks, boot-data load, and register peeks for tests.
- `runtime/hw/adsp2115.c` (new, adapted from `adsp2100.cpp`): reset, the run loop and opcode decode, the four DAGs with modulo addressing, the PM(24-bit)/DM(16-bit) accessors over the bus vtable, the condition table, IRQ latch/check/dispatch, the internal timer, the SPORT1 autobuffer transmit, and `load_boot_data`.
- `runtime/hw/adsp2115_ops.h` (new, adapted from `2100ops.hxx`): the ALU/MAC/shifter op bodies and the ASTAT/MSTAT/SSTAT flag macros, included by `adsp2115.c`.
- `runtime/hw/dcs.c` (from `dcs_stub.c` via `git mv`, then largely rewritten): the DCS2-Seattle glue — the SDRC ASIC (`sdrc_*`), the 2 MB DRAM + SRAM + bootrom memory and the PM/DM maps, the host data-latch interface behind the kept register map, the boot, the SPORT1 → ring-buffer → `audio_push` path, and the virtual-clock advance. Keeps the `dcs_*` names `hw.h` declares.
- `runtime/hw/hw.h` (modify): add the board's new internal decls (`dcs_run_to`, the ring drain, the SDRC/board resets); keep the existing `dcs_ioctl`/`dcs_fifo_write`/`dcs_intstat`/`dcs_irq_update`/`dcs_reset` surface.
- `runtime/ui/ui.h` (modify): declare `audio_open`/`audio_push`/`audio_close` (drop `audio_play_wav`).
- `runtime/ui/audio.c` (new, clean, from the spike without the WAV path): the SDL2 output stage.
- `runtime/ui/window_none.c` (modify): the no-op `audio_*` stubs for the no-SDL build.
- `runtime/main/carnevil.c` (modify): `--sound-rom`; drive the ring → `audio_push` and the board's clock in the run; retire the `CARNEVIL_SPIKE_DCS` / `CARNEVIL_AUDIO_WAV` env hacks (they never existed on this base; ensure nothing reintroduces them).
- `Makefile` (modify): compile the three new `runtime/hw` units and `runtime/ui/audio.c` (under the SDL cflags); keep the no-SDL build linking `window_none.c`'s stubs.
- `tools/mame/dcswav.lua`, `tools/dcs_correlate.py` (new): the per-scene `-wavwrite` capture and the rough-correlation check.
- `tests/harness/adsp_driver.c` (new): drives `adsp2115.c` in isolation (loads PM/DM, runs N cycles, dumps registers/memory). `tests/harness/dcs_driver.c` (new, or extend `hw_driver.c`): drives the whole board (`dcsreplay` at recorded times, the ring drain, the boot).
- `tests/test_adsp.py`, `tests/test_adsp_budget.py`, `tests/test_sdrc.py`, `tests/test_dcs_board.py`, `tests/test_dcs_audio.py`, `tests/test_dcs_input.py` (new); `tests/test_dcs.py` (modify: the synthetic responder tests give way to real-board tests, the trace replay re-pinned).
- `docs/analysis/dcs-board.md` (new): the board's decomposition, the SDRC map, the boot, the clock integration, the new trace hash. `docs/analysis/M5-report.md` (new). Modify `dcs-handshake.md`, `hardware-usage.md`, `runtime.md`, `how-it-works.md`, `hardware.md`, `roadmap.md`, `README.md`, `getting-started.md`, the master plan's M5 entry, the spec ("Corrections from M5").
- `LICENSE` / `docs/third-party.md` (modify): record the BSD-3 adaptation and the attribution.

---

### Task 0: Confirm the remaining MAME licence headers, and the attribution

A gate. Nothing is adapted until the four load-bearing files are confirmed BSD-3 and the attribution placement is decided. The two core files (`adsp2100.cpp`, `dcs.cpp`) are already cleared; this re-confirms `adsp2100.h`, `2100ops.hxx`, `dcs.h` before any of their code is copied (the one thing that, if GPL, would force a clean re-derivation and balloon the milestone).

**Files:**
- Create: `docs/third-party.md` (or the section of `LICENSE` that records third-party adaptations).
- Modify: `docs/analysis/dcs-board.md` (start it: the licence finding).
- Test: `tests/test_whole_image.py` (extend `test_layering` / add `test_adapted_files_attributed`).

**Interfaces:**
- Produces: a recorded, dated finding that `adsp2100.cpp`, `adsp2100.h`, `2100ops.hxx`, `dcs.cpp`, `dcs.h` each carry `// license:BSD-3-Clause // copyright-holders:Aaron Giles` at the top of the upstream file, and the rule that every C file adapted from them carries that header plus an "adapted for carnevil-recomp from <upstream path>" line.

- [ ] **Step 1: Failing test.** `test_adapted_files_attributed` in `tests/test_whole_image.py`: every file in a named set of adapted files (initially empty, grown by later tasks) must begin with the BSD-3 and copyright-holders lines and an "adapted from" line; the set is read from a manifest the task writes. With the set empty the test passes trivially — add one known-missing placeholder entry so it fails now, then remove it in Step 3 (or assert the manifest file exists and is non-empty once Task 2 lands; for Task 0 the test asserts the manifest and the licence note exist).
- [ ] **Step 2:** Run; expect failure (no manifest, no note).
- [ ] **Step 3:** Fetch the three header/`.hxx` files' first lines from the pinned MAME source (ctx, raw.githubusercontent.com); confirm BSD-3 verbatim. Record the finding and the attribution rule in `docs/third-party.md` and open `docs/analysis/dcs-board.md`. Write the adapted-files manifest (empty list, the rule documented).
- [ ] **Step 4:** Suite both ways.
- [ ] **Step 5:** Commit: `docs: confirm the ADSP-2100 and DCS MAME files are BSD-3; record the adaptation and attribution`.

### Task 1: The clean audio output stage on the milestone base

Bring the spike's SDL output stage onto the base without its throwaway WAV stand-in. This is the seam the board's SPORT output will drive; it must exist and be tested before the board can be heard.

**Files:**
- Create: `runtime/ui/audio.c` (from `spike-sound`'s, minus `audio_play_wav`).
- Modify: `runtime/ui/ui.h` (declare `audio_open`/`audio_push`/`audio_close`, no `audio_play_wav`), `runtime/ui/window_none.c` (no-op `audio_*` stubs), `Makefile` (add `audio.c` to `UI_SRCS`, under `SDL_CFLAGS`).
- Test: `tests/test_window.py` (extend) or new `tests/test_dcs_audio.py` (the no-SDL half); `tests/harness` as needed.

**Interfaces:**
- Produces: `int audio_open(int rate, int channels, char *err, size_t errlen);` (0, or -1 with the reason; audio is optional — the caller runs silent on -1). `void audio_push(const int16_t *interleaved, size_t frames);` (queue `frames * channels` S16 samples; a straight `SDL_QueueAudio` memcpy, safe from any thread, never blocks). `void audio_close(void);`. In `window_none.c` the three are no-ops (`audio_open` returns -1 with "built without a window").
- Consumes: SDL2 (built by `make sdl`), exactly as M3 Task 9's window.

- [ ] **Step 1: Failing tests.**
  - `test_no_sdl_outside_ui` (already present): still passes — `audio.c` is inside `runtime/ui/`, and no file outside it includes an SDL header.
  - `test_audio_optional_without_sdl`: a build without `WINDOW=1` links `window_none.c`'s `audio_open`, which returns -1 and leaves the run going (soft-fail), and `audio_push`/`audio_close` are safe no-ops.
  - With SDL built, under `SDL_VIDEODRIVER=dummy` and `SDL_AUDIODRIVER=dummy`: `test_audio_open_push_close`: `audio_open(31250, 2, …)` returns 0, `audio_push` of 1024 interleaved stereo frames returns without error, `audio_close` tears down; a bad rate/channels gives -1.
- [ ] **Step 2:** Run; expect failures (no `audio.c` on the base, no decls).
- [ ] **Step 3:** Add `audio.c` (no WAV path), the `ui.h` decls, the `window_none.c` stubs, the Makefile lines.
- [ ] **Step 4:** Suite both ways and with SDL2 not built; the 150 s trace unchanged (no board yet). Zero warnings.
- [ ] **Step 5:** Commit: `ui: the DCS audio output stage (SDL), without the WAV stand-in`.

### Task 2: The ADSP-2115 CPU core — datapath, memory and decode

The large task. Adapt MAME's ADSP-21xx core to the 2115 configuration as plain C: the fixed-point ALU/MAC/shifter, the four DAGs with modulo addressing, the 24-bit PM / 16-bit DM Harvard spaces over a host bus vtable, and the opcode decode and loop/PC stacks. No interrupts, timer, SPORT or boot yet (Task 3). Proven by running hand-assembled instruction sequences and matching the register file and memory, plus a determinism gate.

**Files:**
- Create: `runtime/hw/adsp2115.h`, `runtime/hw/adsp2115.c` (adapted from `adsp2100.cpp`), `runtime/hw/adsp2115_ops.h` (adapted from `2100ops.hxx`), `tests/harness/adsp_driver.c`, `tests/test_adsp.py`.
- Modify: `Makefile`, `tests/test_whole_image.py` (add the three files to the adapted-files manifest), `docs/analysis/dcs-board.md`.

**Interfaces:**
- Produces, in `adsp2115.h`:
  - `typedef struct adsp2115 adsp2115_t;`
  - `struct adsp_bus { uint32_t (*pm_read)(void *ctx, uint16_t addr); void (*pm_write)(void *ctx, uint16_t addr, uint32_t data24); uint16_t (*dm_read)(void *ctx, uint16_t addr); void (*dm_write)(void *ctx, uint16_t addr, uint16_t data16); void *ctx; };` — the Harvard spaces the board supplies (PM 24-bit, DM 16-bit). The internal control-register DM region (0x3800–0x3fff) is handled inside the core; the bus sees only external/SDRC-mapped addresses.
  - `void adsp2115_reset(adsp2115_t *a, const struct adsp_bus *bus);`
  - `uint32_t adsp2115_run(adsp2115_t *a, uint32_t cycles);` — execute up to `cycles` instructions (1 cycle each), returning cycles consumed (short of `cycles` only when idle). Deterministic: a pure function of state, memory and `cycles`.
  - `uint32_t adsp2115_reg(const adsp2115_t *a, int which);` — read one register by an enum (`ADSP_AX0`, `ADSP_AR`, `ADSP_MR0…`, `ADSP_I0…I7`, `ADSP_L0…`, `ADSP_M0…`, `ADSP_PC`, `ADSP_ASTAT`, `ADSP_MSTAT`, …) for tests and for the SPORT autobuffer's I-register peek.
  - `void adsp2115_set_reg(adsp2115_t *a, int which, uint32_t value);` — for test setup only.
- Consumes: the bus vtable (Task 5 backs it with the SDRC; the driver backs it with flat arrays).

- [ ] **Step 1: Failing tests,** in `tests/test_adsp.py`, each expected value computed in the test by a plain Python restatement of the ADSP-2115 rule (from the adapted source, not by calling the C):
  - `test_alu_add_flags`: `AR = AX0 + AY0` for a table of operands sets AR and the ASTAT AZ/AN/AV/AC flags to the restated values; subtract sets AC by the ADSP's borrow convention.
  - `test_mac_fractional`: `MR = MX0 * MY0 (SS, frac)` places the 40-bit result across MR2:MR1:MR0 with the fractional left-shift; the integer mode (MSTAT bit) places it un-shifted.
  - `test_shifter`: a normalize / `ASHIFT` / `LSHIFT` by a table of exponents gives the restated SR and SS.
  - `test_dag_modulo`: with `I2`, `L2`, `M2` set so the index wraps the circular buffer, a sequence of `DM(I2,M2)` post-modifies wraps exactly at the modulo boundary (the `(address + M) mod length` rule); length 0 is linear.
  - `test_pm_dm_widths`: a PM write/read round-trips 24 bits; a DM write/read round-trips 16; a PM read of an un-backed address goes through the bus vtable (the driver records it).
  - `test_decode_table`: a hand-assembled program (loaded through the driver) of ~20 instructions covering each decoded class (ALU-to-AR, MAC-to-MR with data move, conditional jump/call, `DO UNTIL` loop, register-to-register, immediate loads, DM/PM reads and writes) leaves the register file and a DM scratch region at the restated final state.
  - `test_determinism`: running `test_decode_table`'s program twice, and once again under the `-fsanitize=undefined` test build, yields an identical SHA-256 of {register file ‖ internal DM ‖ driver-captured bus writes}; no float appears in the two source files (a grep assertion).
- [ ] **Step 2:** Run; expect failures (no core).
- [ ] **Step 3:** Adapt the core. Keep MAME's register-pointer tables (`alu_xregs`, `mac_xregs`, `shift_xregs`), the `constants[]` table, the ASTAT/MSTAT macros, the condition table, the DAG `modify_address`, and the big switch in `execute_run`'s single-step body — as C functions over `adsp2115_t`. Drop the 2101/04/05/2181 branches, BDMA/IDMA, the debugger/disassembler/save-state/hotspot code, and MAME's memory-space objects (replace with the bus vtable + an internal control-reg/DM array). Carry the BSD-3 + "adapted from" headers.
- [ ] **Step 4:** Zero warnings; the suite both ways; the 150 s trace unchanged (the core is not wired into the run yet).
- [ ] **Step 5:** Commit: `hw: the ADSP-2115 CPU core — ALU/MAC/shifter, the DAGs, the Harvard spaces and the decode`.

### Task 3: The ADSP-2115 control — interrupts, the timer, SPORT1 transmit, boot-data load

Complete the core: the IRQ latch/check/dispatch (IRQ0–2, SPORT0/1, TIMER at the 2115's vectors), the internal timer (TSCALE/TCOUNT/TPERIOD decrement and the TIMER IRQ), the SPORT1 autobuffer transmit (the circular-buffer read that produces each output word and the wrap IRQ), and `load_boot_data` (unpack a 0x1000-byte page into internal PM 0x000–0x3ff). Proven by a program that enables the timer and SPORTs and by a boot round-trip.

**Files:**
- Modify: `runtime/hw/adsp2115.c`, `runtime/hw/adsp2115.h`, `runtime/hw/adsp2115_ops.h` (if a flag path is shared), `tests/harness/adsp_driver.c`, `tests/test_adsp.py`, `docs/analysis/dcs-board.md`.

**Interfaces:**
- Produces, in `adsp2115.h`:
  - `void adsp2115_set_irq(adsp2115_t *a, int line, int state);` — assert/clear an external IRQ line (the host latch raises `ADSP2115_IRQ2` for an input word; `IRQ1`/`IRQ0` are SPORT1 tx/rx).
  - `void adsp2115_set_sport_tx(adsp2115_t *a, void (*tx)(void *ctx, int port, uint32_t data), void *ctx);` — the callback the core invokes for each SPORT transmit word (the board turns it into PCM). Autobuffer transmit uses the control-register's I-register (`ireg = bits 9..11`, `mreg = (ireg&4)|bits 7..8`), reads DM at that index, post-modifies, and raises the SPORT1 TX IRQ only on wrap (the `L && I != unwrapped` rule).
  - `void adsp2115_set_timer_fired(adsp2115_t *a, void (*fn)(void *ctx), void *ctx);` — the internal-timer callback (the board uses it to drive its register timer).
  - `void adsp2115_load_boot_data(adsp2115_t *a, const uint8_t page[0x1000]);` — unpack 1024 packed 24-bit instructions (3 bytes each, the byte order MAME's `load_boot_data` uses) into internal PM 0x000–0x3ff and set PC to 0 (the 2115 MMAP=0 auto-boot entry).
- Consumes: the register peek from Task 2 (`adsp2115_reg(a, ADSP_I0+ireg)`), MSTAT bit `TIMER` for timer enable.

- [ ] **Step 1: Failing tests:**
  - `test_irq_dispatch`: with IMASK enabling IRQ2, asserting the line vectors the PC to the 2115's IRQ2 vector, pushes the status stack, and RTI restores it; a masked line does not vector; `ICNTL` edge/level sensitivity matches the restated rule.
  - `test_internal_timer`: `TPERIOD`/`TSCALE`/`TCOUNT` loaded and the timer enabled (MSTAT), running the restated number of cycles fires the TIMER callback exactly once and reloads TCOUNT; disabled, it never fires.
  - `test_sport_autobuffer`: with SPORT1 enabled and an autobuffer over a short DM circular buffer, each transmit event calls the tx callback with the next buffer word and post-modifies the I-register; the TX IRQ is raised only when the buffer wraps.
  - `test_boot_load`: a 0x1000-byte page of known packed words loads into PM 0x000–0x3ff (read back 24-bit through the core) and PC is 0; running then executes the booted program.
- [ ] **Step 2:** Run; expect failures.
- [ ] **Step 3:** Implement, adapting MAME's `check_irqs`/`generate_irq`, the 2115 timer, `sport_autobuffer_tx`, and `load_boot_data`.
- [ ] **Step 4:** Zero warnings; suite both ways; the 150 s trace unchanged.
- [ ] **Step 5:** Commit: `hw: the ADSP-2115 control — IRQs, the internal timer, SPORT1 transmit, boot-data load`.

### Task 4 (EARLY): The real-time instruction budget, and the fallback decision

Before the output path or the trace are built, prove the interpreted ADSP holds 16 MHz real-time on the machine thread, or take the named fallback. This gates the primary clocking design (Review Focus 4).

**Files:**
- Create: `tests/test_adsp_budget.py`, a measurement entry in `tests/harness/adsp_driver.c` (`bench N` — run N instructions of a representative loop and print wall-clock ns).
- Modify: `docs/analysis/dcs-board.md` (the budget finding and the decision).

**Interfaces:**
- Produces: a measured **interpreted-ADSP instruction rate** (instructions/second) on the Mac and in the container, for a representative mix (an idle poll loop, a MAC-heavy decode loop), and the derived headroom against **16,000,000 instr/s** plus the measured MIPS share from M3 Task 9 (~23% of a core at ~52 fps). The decision, recorded: **machine-thread (primary)** if the ADSP clears 16 M instr/s with margin on the slower host alongside the MIPS, else **separate ADSP thread + resampling bridge (fallback)** — and the fallback's consequence written down (reply timing becomes non-deterministic → the live-trace Mac==container invariant is relaxed to "same events, timing within tolerance" for M5).
- Consumes: the Task 2/3 core.

- [ ] **Step 1: Failing test.** `test_adsp_budget`: `adsp_driver bench` reports an instruction rate; the test asserts it clears a floor (`>= 16e6` instr/s with a stated margin, e.g. ≥3×, so the shared thread holds). The floor and margin are named constants in the test. (On a host too slow, the test fails loudly — that *is* the fallback trigger, handled in Step 4.)
- [ ] **Step 2:** Run; expect either pass (primary confirmed) or fail (fallback).
- [ ] **Step 3:** If the floor is cleared: record the numbers and confirm the machine-thread design; no fallback code is written (YAGNI). If not: implement the separate-thread + resampling bridge in `dcs.c`'s clocking seam (named, scoped) and relax the trace invariant where Task 9 will land it; re-pin the budget test to the fallback's own floor.
- [ ] **Step 4:** Record the decision and both hosts' numbers in `dcs-board.md`. Suite both ways.
- [ ] **Step 5:** Commit: `hw: measure the ADSP real-time budget; confirm the machine-thread clock (or take the thread-split fallback)`.

### Task 5: The SDRC ASIC and the DCS2 bank/RAM mapping

The board's memory system: the SDRC's four registers, the ROM/DRAM/SRAM mapping and bank pointers, the 2 MB DRAM, and the PM/DM maps that back the core's bus vtable. No host latch or boot yet (Tasks 6–7).

**Files:**
- Rename: `runtime/hw/dcs_stub.c` → `runtime/hw/dcs.c` (`git mv`; its body is reworked across Tasks 5–9).
- Modify: `runtime/hw/dcs.c`, `runtime/hw/hw.h`, `Makefile`, `tests/harness/dcs_driver.c` (new or from `hw_driver.c`), `tests/test_sdrc.py` (new), `docs/analysis/dcs-board.md`.

**Interfaces:**
- Produces, internal to `runtime/hw/` (declared in `hw.h`):
  - the board's backing store: a 2 MB DRAM array (`uint16_t`), the SRAM, and a pointer to the loaded bootrom; the SDRC state `struct { uint16_t reg[4]; uint8_t seed; }`.
  - `void sdrc_reset(void);` — zero the registers and remap.
  - `uint16_t sdrc_r(uint32_t offset);` / `void sdrc_w(uint32_t offset, uint16_t data);` — the SDRC control registers (offset 0 ROM mapping: a change in bits 0x1833 remaps memory, 0x0380 updates bank pointers; registers 1–3 per the `dcs.cpp` bit layout — mute/LED/DM_ST, DM_PG/EPM_PG).
  - the bus vtable implementation: `pm_read/pm_write/dm_read/dm_write` that honour the current SDRC map (internal PM, the paged DRAM/ROM banks, SRAM, the DM page).
- Consumes: the Task 2/3 core's `struct adsp_bus`; `set_dram_in_mb(2)` fixed at 2 MB.

- [ ] **Step 1: Failing tests,** in `tests/test_sdrc.py`, expected values restated from `dcs.cpp`:
  - `test_sdrc_rom_map`: writing SDRC reg 0 with a given ROM page/start/size maps the bootrom page at the restated address range; a DM read there returns the bootrom word.
  - `test_sdrc_dram_page`: setting the DRAM page (reg 2) and the DM start maps 1 KB of DRAM at the restated base; writes land in the right 2 MB offset and read back.
  - `test_sdrc_bank_pointers`: a bank-pointer change (reg 0 bits 0x0380) repoints the data bank; reads follow the new page.
  - `test_dram_size`: the DRAM is exactly 2 MB; an address beyond it wraps/stops per the restated rule.
- [ ] **Step 2:** Run; expect failures.
- [ ] **Step 3:** Implement `sdrc_*` and the mapped bus vtable, adapting `sdrc_remap_memory`, `sdrc_update_bank_pointers`, `sdrc_w`/`sdrc_r`. Leave the old stub's `dcs_ioctl`/`dcs_fifo_write`/`dcs_intstat`/etc. compiling for now (they are rewritten in Task 7).
- [ ] **Step 4:** Zero warnings; suite both ways; the 150 s trace unchanged (the board is still not clocked into the run).
- [ ] **Step 5:** Commit: `hw: the SDRC ASIC, the DCS2 bank/RAM mapping and the 2 MB DRAM`.

### Task 6: Boot the real `sound102.u95`

Wire the board's power-on: the SDRC selects the bootrom page, the ADSP boots it via `load_boot_data`, and the DSP runs to its command-wait loop. Load the EPROM BYO. The game then streams `OSYS.BIN` and the banks over the host interface (Task 7) — only the EPROM is a file.

**Files:**
- Modify: `runtime/hw/dcs.c`, `runtime/hw/hw.h`, `runtime/main/carnevil.c` (the `--sound-rom` option and the BYO path), `tests/harness/dcs_driver.c`, `tests/test_dcs_board.py` (new), `tests/gamedata.py` (a `sound102.u95` helper), `docs/analysis/dcs-board.md`, `docs/getting-started.md`.

**Interfaces:**
- Produces:
  - `int dcs_load_bootrom(const uint8_t *data, size_t len, char *err, size_t errlen);` — accept the 32 KB `sound102.u95` (validated length; the design's measured size); -1 with a reason otherwise.
  - the boot in `dcs_reset`/`reset_w`: on the board's reset-release the SDRC maps the bootrom page, `adsp2115_load_boot_data` loads internal PM, and the DSP starts; the boot takes real DSP time (the ~4 s wait the stub skipped emerges from running the EPROM's loader, not from a constant).
  - `carnevil --sound-rom PATH` (default `sound102.u95` beside `--disk`); absent, the run refuses in one line before any run file is created.
- Consumes: Tasks 3 (`load_boot_data`) and 5 (the SDRC map).

- [ ] **Step 1: Failing tests** (board-ROM data, skip without it):
  - `test_bootrom_rejects_bad_size`: a wrong-length buffer is refused, named.
  - `test_board_boots_to_waitloop`: after `dcs_load_bootrom` and reset, running the DSP forward reaches its host-command poll loop (identified by a PC range / a DM status the EPROM sets) within a bounded, *deterministic* instruction count; the count is identical on two runs.
  - `test_sound_rom_missing_refuses` (no data): `carnevil --window --sound-rom /nonexistent` prints one line and exits before any overlay/NVRAM (like the disk-missing path).
- [ ] **Step 2:** Run; expect failures.
- [ ] **Step 3:** Implement the boot path and the option. Adapt `dcs.cpp`'s REV_DCS2 boot (read the bootrom page, 16→8-bit convert, `load_boot_data`).
- [ ] **Step 4:** Zero warnings; suite both ways and without the board ROM; the 150 s trace still unchanged (the board is loaded and booted in the harness tests, but not yet clocked into the live run — that is Task 9).
- [ ] **Step 5:** Commit: `hw: boot the DCS board from the real sound102.u95 EPROM`.

### Task 7: Replace the responder — DSP+SDRC-driven replies, status, IP3 and FIFO on the kept register map

The heart. Rewrite `dcs.c`'s host interface so SOUNDOUT data goes into the DSP's input latch (raising its IRQ2), and replies, SOUNDSTAT/IP3/FIFO status and draining all come from the real board — behind the **kept** host register map. The synthesised `COMMANDS` table, reply queue, `soundstat`/`intstat` state machine and non-draining FIFO are deleted (Review Focus 3). The board must reproduce the measured attract handshake so gameplay is un-gated.

**Files:**
- Modify: `runtime/hw/dcs.c` (delete the synthesised responder; add the real host latch), `runtime/hw/hw.h`, `runtime/loader/dev_ioasic.c` (unchanged surface — it still calls `dcs_ioctl`; confirm nothing assumes the old internals), `tests/harness/dcs_driver.c`, `tests/test_dcs.py` (rework), `tests/test_dcs_board.py`, `docs/analysis/dcs-handshake.md` (mark the responder replaced; keep the measured exchange as the oracle), `docs/analysis/dcs-board.md`.

**Interfaces:**
- Produces (kept names, new bodies):
  - `int dcs_ioctl(cpu_t *c, uint32_t cmd, uint32_t arg, uint32_t *out, const char **why);` — 0x6906/07 SOUNDCTL (reset_w / control read), 0x6908 SOUNDOUT (`data_w`: input latch + DSP IRQ2), 0x6909 SOUNDSTAT (derived from the DSP's output-full / input-empty and the FIFO), 0x690A SOUNDIN (`data_r`: the output latch), 0x6911 ack (`ack_w`). The host-facing bit meanings (0x80 can-take, 0x40 word-waiting, 0x8000 program-running, the FIFO bits) are the kept register map from `dcs-handshake.md`, now *derived from the real latches* rather than synthesised.
  - `uint32_t dcs_intstat(cpu_t *c);`, `void dcs_irq_update(cpu_t *c);`, `void dcs_fifo_write(cpu_t *c);` — IP3 and the sound FIFO status now come from the board's real output-full/empty signals; the FIFO drains as the board consumes it.
  - `void dcs_run_to(cpu_t *c, uint64_t now_ns);` — advance the DSP to virtual time (used by Task 9; here it is called from the ioctl handlers so a read sees the board brought up to `vclock_now`).
- Consumes: Tasks 2–6 (the running, booted board); the measured exchange in `dcs-handshake.md` as the correctness oracle.

- [ ] **Step 1: Failing tests** (board-ROM data where the real board is exercised; the rest synthetic):
  - `test_board_handshake_matches_measured`: driving the board through the measured attract sequence (reset → boot blocks → 0x002A → the download/0x55Dx commands) yields, at the host, the **same reply words** the game read in MAME (`dcs-handshake.md`: 0x000A after reset/boot blocks, 0x000C after 0x002A, 0x0223 after 0x55D4, the block sums), and the IP3 is raised where MAME took it. Where the stub pinned a *constant* delay, the real board's delay is asserted to lie within the measured window (the `dcs-handshake.md` bounds), not at a fixed ns.
  - `test_soundstat_derivation`: SOUNDSTAT's 0x80/0x40/0x8000/FIFO bits track the real latch and FIFO state across a scripted exchange (0x08 empty before the DSP consumes, cleared as it drains).
  - `test_fifo_drains`: unlike the stub, writing the sound FIFO and running the DSP drains it — a full FIFO does **not** stop; the fill falls as the board consumes words.
  - `test_unknown_host_command_stops`: a SOUNDCTL/INTCTL value the board's model cannot answer still stops, named (the no-guess rule survives the rewrite).
  - The old synthetic responder tests in `test_dcs.py` that pinned the *stub's* `COMMANDS`-table behaviour are removed or rewritten against the real board; the `DcsReplayTest` is re-pointed (see Task 9 for the trace itself).
- [ ] **Step 2:** Run; expect failures.
- [ ] **Step 3:** Delete the synthesised responder; implement the real host latch, adapting `dcs.cpp`'s `data_w`/`input_latch_ack_w`/`data_r`/`control_r`/`latch_delayed_w` and the input/output-full/empty callbacks. The FIFO now reflects the board.
- [ ] **Step 4:** Zero warnings; suite both ways and without the board ROM; the 150 s trace still unchanged here (the board is wired to the host ioctls in the harness, but the live run only starts clocking it in Task 9 — keep Tasks 5–8 trace-neutral so Task 9 is the single, documented re-baseline).
- [ ] **Step 5:** Commit: `hw: replace the DCS responder with the real DSP+SDRC board behind the kept register map`.

### Task 8: SPORT1 autobuffer → ring buffer → `audio_push`

The output path: the DSP's SPORT1 transmit callback writes stereo S16 into a ring buffer; the window's frame tick drains the ring to `audio_push`. The ring must balance the paced producer against SDL's drain without blocking the machine thread (Review Focus 5).

**Files:**
- Modify: `runtime/hw/dcs.c` (the SPORT-tx handler and the ring), `runtime/hw/hw.h`, `runtime/main/carnevil.c` (drain the ring in the window frame tick; open the audio device at ~31250 Hz stereo when `--window`), `tests/harness/dcs_driver.c`, `tests/test_dcs_audio.py`, `docs/analysis/dcs-board.md`.

**Interfaces:**
- Produces:
  - the board's SPORT-tx callback (set via `adsp2115_set_sport_tx`): converts each transmit word per `sound_tx_callback`/`dcs_irq`'s autobuffer logic (`count = m_size / (2*max(1,incs))`, the per-channel interleave, the external 31.25 kHz rate) into interleaved S16 frames pushed into the ring.
  - `size_t dcs_pcm_drain(int16_t *out, size_t max_frames);` — pop up to `max_frames` interleaved stereo frames from the ring for `audio_push`; lock-free / single-producer-single-consumer, never blocking.
  - `void dcs_pcm_stats(uint64_t *produced, uint64_t *dropped, uint32_t *high_water);` — for the report and the ring test.
- Consumes: Task 3's SPORT callback; Task 1's `audio_push`; the window frame tick (M3 Task 9).

- [ ] **Step 1: Failing tests:**
  - `test_ring_no_overrun`: pushing more frames than capacity without draining caps at capacity and counts the drop (no out-of-bounds, no corruption); draining then recovers.
  - `test_ring_roundtrip`: a known ramp pushed by the SPORT handler is drained back in order, interleaved stereo intact.
  - `test_ring_nonblocking`: `audio_push`/`dcs_pcm_drain` from one "thread" while the producer fills from another (driver-simulated) never blocks and never loses ordering within capacity; the high-water mark is reported.
  - `test_sport_produces_stereo` (board-ROM data): a short run of a DSP program that outputs a known tone yields stereo S16 in the ring at ~31250 Hz (frame count over virtual time within tolerance).
- [ ] **Step 2:** Run; expect failures.
- [ ] **Step 3:** Implement the SPORT-tx → ring handler and the drain; wire `carnevil.c` to open audio and drain in the frame tick.
- [ ] **Step 4:** Zero warnings; suite both ways and without SDL; the 150 s trace still unchanged (ring produces, but headless the audio device is not opened and the ring is drained-and-discarded deterministically — assert the trace neutrality here explicitly).
- [ ] **Step 5:** Commit: `hw: the SPORT1 autobuffer → ring buffer → audio_push output path`.

### Task 9: Clock the board on the virtual clock; re-baseline the live trace

Make the board advance deterministically from the virtual clock on the machine thread, clock it into the live run, gate it out of the replay path, and re-baseline the live 150 s trace to a new Mac==container hash (Task-4 style). This is the single, documented trace change (Review Focus 1, 2).

**Files:**
- Modify: `runtime/hw/dcs.c` (the `vclock`-driven advance), `runtime/main/carnevil.c` (clock the board in the run; ensure the replay/headless-without-sound paths are board-neutral), `runtime/stub/replay.c` / `tests/harness/frames_driver.c` (confirm the ADSP is gated out), `tests/test_dcs.py` (`DcsReplayTest` re-pinned), `tests/test_boot.py` (the new VBLANK/console timings), `tests/test_frames.py` (replay stays exact), `docs/analysis/runtime.md` (the new hash), `docs/analysis/dcs-board.md`, `docs/analysis/dcs-handshake.md`.

**Interfaces:**
- Produces:
  - the board's clock integration: a `vclock` event (or on-demand catch-up at each host sound access) runs the DSP forward to `instr = floor(now_ns * DCS_ADSP_HZ / 1_000_000_000)` with `DCS_ADSP_HZ = 16000000`, a pure deterministic function of virtual time, so the board's reply/IP3 timing is reproducible. The DSP's internal timer and SPORT events schedule the board's own `vclock` deadlines.
  - the replay gate: in replay mode the board is neither reset nor clocked; `test_replay_frames_exact` never touches it.
  - the new live-trace hash, recorded in `runtime.md`, identical Mac==container.
- Consumes: `vclock_at`/`vclock_now`/`vclock_reload` (clock.c); Tasks 6–8.

- [ ] **Step 1: Failing tests:**
  - `test_replay_frames_exact` (game data): still every frame equals MAME's, no tolerance — the board is gated out, so the pixel path is untouched.
  - `test_board_clock_deterministic`: two headless runs to a fixed virtual time produce byte-identical board state and the same host-visible reply timeline; a determinism grep confirms no host-clock read in `dcs.c`.
  - `test_trace_rebaselined` (game data): the new 150 s headless trace hash is recorded and asserted equal to its pinned value; a Mac-vs-container assertion (run in both, compared) holds. The boot-wait is asserted present — the sound-init console events (`main_init_sound(): Loading banks... done`) now occur at their post-boot virtual times, later than under the stub, by a bounded amount.
  - `DcsReplayTest`: re-pinned to the real board's replies/timing against the measured trace (the bits the board now drives), replacing the stub's exact-word expectations.
  - `test_boot.py`: the VBLANK count and console/task-event virtual times re-measured and pinned at their new, board-driven values.
- [ ] **Step 2:** Run; expect failures.
- [ ] **Step 3:** Implement the clock advance and the replay gate. If Task 4 took the fallback, this is where the relaxed "same events, timing within tolerance" invariant replaces the fixed hash — pin the tolerance, not the bytes, and say so.
- [ ] **Step 4:** Zero warnings; suite both ways; the new trace hash recorded in `runtime.md`, identical on the Mac and in the Linux container. If any frame of the replay is no longer exact, that is a stop-the-line defect, not this task's intent — report it.
- [ ] **Step 5:** Commit: `hw, runtime: clock the DCS board on the virtual clock; re-baseline the live trace`.

### Task 10: The minimal test-only input-injection harness

Promote the M4 gameplay spike's coin/Start/gun injection to a test-only harness, purely to drive the game to the DCS-gated level loads for verification — the only way to check the headline "plays through the levels that hung" from outside attract. Gated so it never perturbs a default run (Review Focus 3, end-to-end).

**Files:**
- Modify: `runtime/main/carnevil.c` (a gated `--input-script PATH` that feeds timed inputs), `runtime/loader/dev_ioasic.c` (inputs through the existing `ioasic_set_inputs`), `runtime/hw/gun.c` (scripted aim/trigger through the existing `gun_write` path), `tests/test_dcs_input.py` (new), `docs/analysis/dcs-board.md`, `docs/getting-started.md`.

**Interfaces:**
- Produces: `carnevil --input-script PATH` — a test-only timed script (`at <ns> coin`, `press start`, `aim X Y`, `trigger`) applied via `ioasic_set_inputs` (coin/Start/service bits in PORT0/PORT1, active-low from the measured idles 0xBDFE/0xFFFF) and the gun registers. Absent, nothing changes; present, it is deterministic (virtual-time scheduled), so a headless scripted run is still Mac==container.
- Consumes: `ioasic_set_inputs`, `gun_write`, the booted board (Task 9).

- [ ] **Step 1: Failing tests** (game data + board ROM; skip without):
  - `test_script_is_deterministic`: a scripted headless run to a fixed virtual time is byte-identical on two runs (no host-timing leak).
  - `test_reaches_gated_level_load`: a script that coins up, starts, and plays reaches the point that previously hung on a DCS wait (the Rickety Town / second-level load) — asserted by a console/progress marker the game prints past that load, which never appeared under the stub.
  - `test_no_desync`: through the gated load the board's acks match what the game waited on (no stop, no `rt_stop` on an unexpected host command), confirming the handshake did not desync game logic.
- [ ] **Step 2:** Run; expect failures.
- [ ] **Step 3:** Implement the gated script path.
- [ ] **Step 4:** Zero warnings; suite both ways and without game data; a default (no `--input-script`) run's trace unchanged from Task 9's.
- [ ] **Step 5:** Commit: `main: a test-only input-injection harness to reach the DCS-gated level loads`.

### Task 11: The informal `-wavwrite` oracle and the by-ear / progression verification

Build the per-scene MAME `-wavwrite` capture and the rough RMS-envelope / coarse-spectral correlation check — a sanity aid, not a gate — and record the by-ear and progression verification. This makes the done bar's "the same thing is playing" concrete without claiming sample-exact parity.

**Files:**
- Create: `tools/mame/dcswav.lua` (per-scene `-wavwrite` capture in the container), `tools/dcs_correlate.py` (RMS-envelope + coarse-spectral correlation with a per-scene cross-correlation lag search), `tests/test_dcs_audio.py` (extend: the correlation tool's own math on synthetic signals), `docs/analysis/dcs-board.md` (the verification record), `docs/getting-started.md`.

**Interfaces:**
- Produces: per-scene MAME WAV captures (attract theme, a level's music, a few effects) under `$CARNEVIL_WORK`; `tools/dcs_correlate.py` that takes a port capture and a MAME capture, aligns per scene by a cross-correlation lag search (the instruction-clock timing and the new boot wait shift scene starts, so windows are aligned, not assumed), and reports the RMS-envelope and coarse-spectral correlation per scene — with **no hard pass threshold**. The record states by-ear is the gate and lists what was heard.
- Consumes: the port's audio output (Tasks 8–10); MAME in the container.

- [ ] **Step 1: Failing tests:**
  - `test_correlate_math` (no game data): `dcs_correlate.py` on two synthetic signals (a known lag, a known RMS envelope) reports the correct lag and a high correlation; on white-noise-vs-tone it reports a low one. This tests the *tool*, not the audio.
  - `test_wav_capture_present` (game data): `dcswav.lua`'s output exists and parses (skips without the container/data).
- [ ] **Step 2:** Run; expect failures.
- [ ] **Step 3:** Implement the capture and the correlation tool; run a port capture and MAME captures; record the correlations and the by-ear findings (attract theme, level music, gun/enemy effects at the right moments) and the gameplay progression evidence.
- [ ] **Step 4:** Suite both ways. The correlation numbers are reported, not asserted as a pass/fail gate (per the design).
- [ ] **Step 5:** Commit: `tools, docs: the per-scene DCS audio oracle (informal) and the by-ear/progression verification`.

### Task 12: The M5 report and the documents

**Files:**
- Create: `docs/analysis/M5-report.md`.
- Modify: `docs/getting-started.md`, `how-it-works.md`, `hardware.md`, `roadmap.md`, `README.md`, `docs/analysis/runtime.md`, `dcs-handshake.md`, `dcs-board.md`, the master plan's M5 entry, the spec ("Corrections from M5").

- [ ] **Step 1:** `M5-report.md`, in the M3 report's form: what the board is and how faithful (the ADSP-2115 core adapted from MAME, the SDRC, the boot, the clock integration); the verification and how strong each part is (progression past the old hangs = the primary oracle-free signal; by-ear; the informal correlation numbers); the real-time budget result and whether the fallback was taken; the new live-trace hash (Mac==container) and that the replay stays pixel-exact; every ruling and departure from this plan; what later milestones (the home-port controller, any DCS variant work) inherit; open items by area.
- [ ] **Step 2:** The user-facing pages: how to supply `sound102.u95`, what `--sound-rom` does, that sound now plays and the game progresses past the old DCS hangs, what is and is not there (no sample-exact parity; the input harness is test-only, not the controller feature).
- [ ] **Step 3:** Every number in the report recomputed from its source by the task's reviewer. Commit: `docs: the M5 report`.

## Exit check

- `make sdl && make carnevil WINDOW=1` on the Mac, then `carnevil --disk carnevil.raw --sound-rom sound102.u95 --window`: the attract mode plays with its own, correct sound, and the game boots the real board (the boot wait is visible/audible, not skipped).
- With the test-only input script, the game coins up, starts, and **plays through the Rickety Town second-level load that hung under the stub**, with the right music and effects — the primary done-bar signal.
- `test_replay_frames_exact`: every frame of MAME's 150 s still equals the model's, no tolerance — the board is gated out of the replay path.
- The live 150 s headless trace is byte-identical on the Mac and in the Linux container at its new, recorded hash; the boot wait is present by design.
- The real-time budget was measured; the machine-thread clock holds (or the thread-split fallback is taken and its consequences recorded).
- The suite passes with the game data and the board ROM, without them, and without SDL2. The build is clean (`-Wall -Wextra -Werror`), fixed-point-deterministic, and carries the BSD-3 attribution on every adapted file and no Claude attribution on any commit.
