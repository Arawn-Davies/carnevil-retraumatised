# M5 — The DCS audio board (ADSP-2115), design

**Status:** design, awaiting approval → plan (superpowers:writing-plans)
**Date:** 2026-11-28
**Branch:** `m5-dcs` (off `m3-picture` @2a16cd7)

## Intent and why

The port currently has no real sound. The attract "audio" shown in the M4
play-demos is a MAME-rendered WAV played through an SDL output stage as a
stand-in, and the actual sound board is a stub (`runtime/hw/dcs_stub.c`)
that answers the boot handshake and **discards** every sound command and
every byte of sound data the game streams to it.

This milestone replaces that stub with a **faithful Midway DCS audio board**
so the game produces its own, correct sound. Crucially, this is not only an
audio feature:

- **It unblocks gameplay.** The game constantly waits on the DCS board for
  acknowledgements (bank-load "ready", FIFO status, reply words). The stub
  can't give the right ones, so the M4 gameplay spikes hit silent hangs —
  most recently the game froze while loading the second level (Rickety
  Town) waiting for a sound-bank ack. A real board gives those acks as a
  side effect of actually being the board, ending that whole class of hang.
  DCS is really "make the game run", with audio as the visible/audible proof.
- It removes the throwaway hacks (the permissive `CARNEVIL_SPIKE_DCS` stub,
  the MAME-WAV `CARNEVIL_AUDIO_WAV` stand-in) in favour of the real thing.

## The done bar (decided with the user)

**The game plays through with the right sounds at the right moments**, judged
by ear and by rough correlation to MAME's own audio capture. Explicitly
**not** sample-exact / bit-exact parity with MAME's PCM — host floating-point,
resampling and timing jitter make that a tar pit, and it isn't what a faithful
"it sounds right and the game works" port needs. Verification is: (a) the game
reaches and plays through levels that previously hung on DCS waits; (b) the
right music/effects play at the right moments; (c) a rough RMS/spectral
correlation to a per-scene MAME `-wavwrite` capture, not a byte compare.

## Goals

- A working ADSP-2115 / DCS2 (Seattle) board in the runtime that boots the
  game's real sound program and decodes the game's own banks, producing
  stereo PCM at the board's native rate into the existing audio output.
- Correct host↔board handshake so **gameplay progresses** past the DCS-gated
  points (level loads, scene changes) that currently hang.
- Audible, correct-by-ear attract + gameplay sound, verified against
  per-scene MAME captures by rough correlation.
- A clean audio output stage (proper, not the throwaway spike's), fed by the
  board's SPORT output.

## Non-goals

- Sample-exact / bit-exact audio parity with MAME.
- Any DCS variant other than DCS2 Seattle (ADSP-2115) — no Denver/2181,
  no ROM-based mono, etc.
- Keeping the M4 spike hacks (`CARNEVIL_SPIKE_DCS` permissive stub, the
  `CARNEVIL_AUDIO_WAV` MAME-WAV stand-in); they are replaced/removed.
- Re-deriving the DCS sample decoder by hand (it lives inside the DSP program
  `OSYS.BIN`; the DSP runs it).

## Anti-goals (would make this a failure even if it "works")

- **Desyncing game logic.** The permissive stub's risk was giving wrong
  acks that drift game state; the real board must give the acks the game
  actually expects.
- **Regressing verified M3** — with the trace distinction below honoured.
  The build must stay clean and the existing suite green.
  - The **replay tests** (recorded MAME Voodoo stream → model → pixels; the
    pixel-exact attract frames and `test_replay_frames_exact`) never route
    through DCS and are **genuinely unaffected** — they stay exact.
  - The **live 150 s trace** (the port's own run, hash `77ba5a4a…`,
    Mac==container) *does* change by design: a real ADSP booting
    `sound102.u95` adds the ~4 s DCS boot wait and real reply timing that the
    attract-tuned stub skips (the Task 4 ledger finding — the stub doesn't
    model the boot wait, which is why attract console events currently run
    early). This is the **same situation as Task 4**, which deliberately
    re-baselined the trace (88707378 → 3860c794 → 77ba5a4a). **Resolution
    (controller's call, Task-4 precedent):** M5 re-baselines the live trace to
    a new documented hash and keeps the **Mac==container** invariant at that
    new hash; "no M3 regression" means the replay stays exact and the live
    trace stays Mac==container, not that its bytes are frozen. The clock
    getting *more* correct (modelling the boot wait) is progress, not a
    regression.

## Constraints

- **Hardware (confirmed from MAME `dcs.cpp`):** CarnEvil uses **DCS2
  RAM-based stereo (Seattle)** — ADSP-2115 @ 16 MHz, dual-channel (stereo)
  output, **SDRC ASIC** for RAM/ROM access, 2 MB RAM. Native output ~31250 Hz
  stereo S16 (SPORT1 timer; MAME resamples to 48 kHz for its own output).
- **Licensing (confirmed 2026-11-28):** MAME's `src/devices/cpu/adsp2100/
  adsp2100.cpp` and `src/mame/shared/dcs.cpp` are both
  `// license:BSD-3-Clause` (copyright Aaron Giles). **Adaptation into this
  BSD-licensed project is permitted with attribution.** (The plan's first
  task re-confirms the remaining headers — `adsp2100.h`, `2100ops.hxx`,
  `dcs.h` — carry the same BSD-3 header before any code is copied. This is
  the one thing that, if it turned out GPL, would force a clean re-derivation
  and balloon the milestone; the two load-bearing files are already cleared.)
- **Assets already on hand (sound spike, on `/Volumes/archive/.../part0_files`
  and the romset):** `sound102.u95` (32 KB, the ADSP-2115 **boot EPROM**);
  `OSYS.BIN` (3 KB, the DCS "operating system" the game uploads), plus
  `COMP.BIN`/`DM_EXT.BIN`/`DM_INT.BIN`; `ATTRACT.BNK` (~380 KB) and ~60 more
  `.BNK` sound banks (INTRO, MIDWAY, per-character/level, …). The actual
  sound program + samples are **streamed from the game over SOUNDOUT**, not
  in the romset — and we already receive every byte.
- **Protocol already correct:** `runtime/hw/dcs_stub.c` already implements
  the host↔board data-latch interface (SOUNDOUT/SOUNDIN/SOUNDSTAT,
  INPUT_EMPTY/OUTPUT_EMPTY) and the boot handshake; the game boots through
  "main_init_sound(): Loading banks... done" today. The stub feeds the data
  to `/dev/null`; the real board feeds it to the DSP's RAM.
- **Output seam exists:** the sound spike built `runtime/ui/audio.c`
  (`audio_open`/`audio_push`/`audio_close`, SDL). `audio_push(pcm, frames)`
  is the exact seam the board's SPORT output drives. (That module currently
  lives on the throwaway `spike-sound` branch; M5 brings a clean version onto
  the milestone base.)

## Approaches considered

**A — Adapt MAME's ADSP-2100 core + `dcs.cpp` glue (CHOSEN).**
Port/adapt MAME's BSD-3 `adsp2100` CPU core (the full fixed-point ALU/MAC/
shifter, the 4 DAGs with modulo addressing, Harvard PM(24-bit)/DM(16-bit)
spaces, SPORT autobuffer, internal timer) and the DCS2-Seattle glue from
`dcs.cpp` (SDRC bank/RAM mapping, the data-latch host interface, boot from
`sound102.u95`, SPORT1 autobuffer → PCM). Run the game's real `OSYS.BIN` and
banks; the DSP decodes its own samples. Most faithful, proven-correct DSP,
and — now that the license is confirmed BSD-3 — the cheapest correct path
because the hard part (the decoder) is the DSP program we already have.

**B — Hand-written minimal ADSP interpreter (REJECTED).**
Implement only the opcodes `OSYS` uses. Rejected: the DSP code is
self-modifying and bank-switched (downloaded at runtime), so you can't bound
the opcode set ahead of time; you end up reimplementing essentially the whole
core, less correctly than the proven one, for no saving.

**C — Reimplement the sample decode directly, no DSP (REJECTED).**
Decode the DCS banks in C from the protocol. Rejected: the decoder is the
`OSYS` program running *on* the DSP; "decode directly" means re-deriving that
DSP algorithm by hand — strictly more work than porting the CPU that runs it,
and far more error-prone against the "sounds right" bar.

## The how, as decided

- **Engine:** adapt MAME's `adsp2100` core (ADSP-2115 configuration) into the
  runtime as C, with BSD-3 attribution. Adapt the DCS2-Seattle portions of
  `dcs.cpp` for the SDRC and host interface.
- **Boot:** boot the **real `sound102.u95` EPROM** through the ADSP's native
  bootstrap (faithful; we have the ROM) rather than synthesising the download.
- **Clocking (primary):** the ADSP interpreter **advances from the virtual
  clock on the machine thread** (one clock domain, consistent with every
  other device and the instruction-based clock from M3's Task 4). Its SPORT1
  autobuffer produces stereo PCM into a ring buffer that `audio_push()` drains
  to SDL; pacing (M3 Task 9) keeps virtual≈wall so the buffer balances SDL's
  drain. This determinism is *required* because the board's reply/status
  timing feeds the virtual clock (see the live-trace note), so the board must
  be reproducible Mac==container.
  - **Real-time risk + fallback (controller's call):** ~16 MHz of interpreted
    DSP now runs in the same thread as the recompiled MIPS (which already uses
    ~23% of a core at ~52 fps in attract), with PS4 as the eventual target.
    The plan's **early tasks measure the instruction budget** and prove it
    holds real-time before the rest is built. If it cannot, the named fallback
    is a **separate ADSP thread with a resampling bridge** — which makes the
    board's reply timing non-deterministic, so taking that fallback also means
    **relaxing the live-trace Mac==container invariant for M5** (the trace
    becomes "same events, timing within tolerance" rather than a fixed hash).
    We commit to the machine-thread design and treat the thread split as the
    documented escape hatch, decided on the measurement, not guessed now.
- **Host interface — REPLACE the responder, keep the register map
  (controller's call).** `dcs_stub.c` today *synthesises* board→host status,
  the IP3 interrupt, the 2-deep reply queue (the attract-measured `COMMANDS`
  table), `soundstat`/`intstat`/`irq_update`, and a `SNDFIFO` it never drains.
  M5 **replaces** that synthesised responder with behaviour **derived from the
  live DSP + SDRC**: SOUNDOUT data is routed into the DSP's RAM, and replies,
  SOUNDSTAT/IP3/FIFO status and draining all come from the real board. Only
  the **host-facing register map / latch addresses** (what the game reads and
  writes, already correct) are kept. Scope note: this means **most of
  `dcs_stub.c`'s internals are rewritten**, not merely re-routed — the "keep
  the protocol" framing meant the wiring, not the synthesised state machine.
  Retaining the measured responder would leave gameplay gated (the stub pinned
  to attract's command/value set is exactly the gameplay-spike blocker), so it
  must go.
- **Replaces:** the permissive-stub (`CARNEVIL_SPIKE_DCS`) and MAME-WAV
  (`CARNEVIL_AUDIO_WAV`) hacks are retired.

- **Reaching gameplay to verify (controller's call).** The done bar ("plays
  through the levels that hung on DCS waits") can't be checked from attract
  alone — attract is a pre-rendered movie and never exercises the gameplay
  DCS waits. So M5 includes a **minimal, test-only input-injection harness**
  (promoted from the M4 gameplay spike's coin/Start/gun injection) purely to
  drive the game to the DCS-gated points (level loads, the Rickety Town
  second-level load) for verification. This is NOT the M4/home-port controller
  feature (that's a separate milestone) — just enough scripted input to make
  the headline goal testable inside M5.

## What's left to the builder (the plan will break this down)

- Confirm the remaining MAME file license headers (gate), then the exact
  subset of the adsp2100 core needed for the 2115 and how to structure the
  adaptation as C with attribution.
- SDRC register/bank-mapping specifics for the Seattle variant; wiring the
  data-latch interface into the existing `dcs_stub.c` host path.
- The boot path from `sound102.u95`; loading `OSYS.BIN` + banks as the game
  streams them.
- The SPORT1 autobuffer → ring buffer → `audio_push` path and the clean
  audio output module on the milestone base.
- The verification harness: per-scene MAME `-wavwrite` captures (attract,
  each level load, representative gameplay) and the rough-correlation check;
  the "does gameplay now progress past the old DCS hangs" checks.
- Virtual-clock integration so the ADSP advances deterministically on the
  machine thread; keep the pixel-exact replay path unaffected, and re-baseline
  the live trace to a new Mac==container hash (Task-4 style).
- **An early real-time budget measurement** of the interpreted ADSP on the
  machine thread, with the separate-thread + resampling-bridge fallback ready
  if it can't hold (and the live-trace invariant relaxation that implies).
- **A minimal test-only input-injection harness** (from the M4 gameplay spike)
  to drive the game to the DCS-gated gameplay points for verification.
- Attribution placement for the adapted BSD-3 code.

## Verification strategy (the done bar, made concrete)

- **Progression:** the game reaches and plays through the points that hung
  under the stub (the Rickety Town / second-level load; scene/level
  transitions). This is the primary, oracle-free signal.
- **By ear:** the right music/effects at the right moments (attract theme,
  level music, gun/enemy effects).
- **Rough oracle (informal, NOT an automated gate — controller's call):**
  per-scene MAME `-wavwrite` capture compared to the port's output by RMS
  envelope / coarse spectral shape over hand-marked scenes (attract theme, a
  level's music, a few effects), time-aligned by a cross-correlation lag
  search per scene (the port's instruction-clock timing and the new DCS boot
  wait shift scene starts, so windows must be aligned, not assumed). This is a
  **sanity aid** — "the same thing is playing" — with no hard pass threshold;
  **by-ear is the gate.** It exists to catch gross wrongness (silence, the
  wrong bank, white noise), not to be an automatable correctness bar (which
  the done bar explicitly isn't).
- **No regression:** M3 suite stays green; the pixel-exact attract replay and
  the byte-identical 150 s trace are unaffected (audio/ADSP gated out of the
  replay path).
