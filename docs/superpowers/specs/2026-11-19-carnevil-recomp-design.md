# CarnEvil native port via static recompilation: design

Date: 2026-11-19. Status: draft for approval.

## Intent

Play Midway's CarnEvil (1998) at full speed on the jailbroken PS4 (CachyOS Linux, 8x Jaguar 1.6 GHz, Liverpool GCN 1.1, OpenGL via radeonsi) as a **native program**, not inside MAME. MAME's `seattle` driver runs it below full speed on the PS4: the MIPS core and the software-rendered Voodoo 1 both need more than a 1.6 GHz Jaguar core can give.

The way there: translate the game's own MIPS code (`GAME.EXE`) to C once, ahead of time ("static recompilation"), compile it for x86-64, and link it against a runtime that stands in for the arcade hardware. Rendering goes to the PS4's GPU.

## Goals

- `GAME.EXE` from the user's `carnevil.chd` runs natively on PS4 Linux at full speed (60 fps where the original was 60) with correct graphics, DCS audio and light-gun-style aiming.
- Playable with a DS4 (and a mouse), launched from RetroArch-free plain Linux (a desktop entry / XMB playlist item is fine later).
- Reproducible build from the user's own disk image: the repo holds tools and runtime only.

## Non-goals

- DIAG.EXE (operator diagnostics) and the boot ROM's own menus: the port boots straight into `GAME.EXE`.
- Other Midway Seattle/Vegas games (the runtime may happen to fit them; not a goal).
- Multi-cabinet linking, coin/ticket hardware, operator audits beyond what the game needs to run.
- Windows/macOS releases. (The runtime stays portable C/C++ so it can be developed and tested off the PS4.)

## Anti-goals (failure even if it "works")

- Any game data or recompiled game code committed to the repo or published anywhere. Game files and the generated C (which is a translation of copyrighted code) live only on the user's share.
- Slower than MAME on the PS4.
- A port that only works with hand-patched game binaries instead of the user's original dump.

## Facts established (recon 2026-11-19)

- Source data: `Consoles/ROMs/mame/carnevil/` on a network share: `carnevil.chd` (4,310,046,720-byte disk, data SHA1 `ba32b7ef…`), `carnevi1.chd` (other revision), `boot.u32` / `carnevil1_9.u32` (boot ROM), `sound102.u95` (DCS ADSP-2115 boot ROM), `486_carnevil.u96`.
- Extraction follows the layout of the xclusivor/CarnEvil-Research scripts: CHD -> raw -> 17 partitions -> part0 has 1,356 files (the scripts read each file's blocks as contiguous, which is wrong for the 3 files whose blocks are not adjacent, `GAME.EXE` among them; our extractor follows the block chain, see `docs/analysis/disk-format.md`), including `GAME.EXE` (918,060 bytes) and `DIAG.EXE` (468,436 bytes), DCS `.BIN`/`.BNK`, `WMS` textures, `ZM`/`ZA` models. Work tree: `reincarnevilation/work/` on the share (in the Linux container: `/mnt/reincarnevilation/work/`).
- `GAME.EXE` is a flat little-endian MIPS IV binary (no ELF/COFF header at offset 0). ~2,322 `jr ra`, ~1,862 `addiu sp,sp,-n` prologues, 1,317 distinct `jal` targets: on the order of 2,000 functions. Data references cluster at 0x8017xxxx–0x8023xxxx (KSEG0).
- Built with GCC; statically links the 3dfx Glide library ("Portions Copyright (c) 1996 by 3DFx Interactive"), IDT MIPS runtime and DJ Delorie's libc. Debug strings exist (`graphics_init()`, `main_init_sound`, `grab_save_screen()`).
- Boot chain (confirmed in MAME in M0; the research repo's boot ROM -> DIAG.EXE -> boot ROM -> GAME.EXE was wrong): boot ROM reset stub -> POST program -> the ROM's loader (copied to RAM, stays resident) -> GAME.EXE. DIAG.EXE runs only with the Test switch on. See `docs/analysis/boot-handoff.md`.
- Hardware (MAME `seattle.cpp`): IDT R5000 @150 MHz little-endian, 8 MB RAM, Galileo GT64010 (PCI, DMA, timers, interrupt controller), 3dfx Voodoo 1 (2 MB FB, 1 TMU 4 MB), Midway IOASIC (inputs, DCS comms, UART), IDE disk, DCS2 audio on an ADSP-2115.

## Approaches considered

- **A. Static recompile + register-level hardware runtime (chosen).** Recompile `GAME.EXE` to C; the runtime implements the hardware at its register interface (Voodoo 1 registers translated to OpenGL draws, GT64010, IOASIC, IDE, DCS via an ADSP-2115 interpreter). Boots without first understanding the game's code; removes both MAME bottlenecks.
- **B. Same, with Glide replaced at the function level (Glide HLE).** Find the statically linked Glide routines in `GAME.EXE` and replace them with native OpenGL implementations. Faster and enables widescreen/high resolution, but needs those routines identified before anything shows. **Planned as phase 2 on top of A**, function by function.
- **C. Speed up MAME's driver (GPU Voodoo, DRC tuning).** Not a native port; MAME's architecture makes GPU Voodoo very hard. Dropped, except that MAME is used as the reference oracle.

The user chose A followed by B.

## Design

### 1. Data pipeline (tools/extract)

- Python tools (adapted from CarnEvil-Research, MIT-compatible re-implementation, credited): CHD (via `chdman extractraw`) -> partitions -> files, plus the raw disk image kept for the runtime's IDE emulation.
- Records SHA-256 of `GAME.EXE`; the recompiler refuses unknown hashes (one supported revision first: `carnevil.chd`).

### 2. Binary analysis (tools/analyze)

- Determine the load address and entry point of `GAME.EXE` by disassembling the boot ROM's loader (and confirm with a MAME debugger trace: PC at the jump into GAME.EXE, plus the CPU state the boot ROM leaves: Status/Config, stack pointer, gp).
- Function discovery: `jal` targets, prologue scan, code addresses found in data (function pointers, vtables, interrupt handlers), and jump tables (`lw` from table + `jr`). Output a function list/TOML the recompiler consumes, with manual overrides.
- Symbol hints: string cross-references (debug messages name their functions), Glide signature matching for phase 2.

### 3. Recompiler (recomp/)

- Base on N64Recomp (MIPS III to C, MIT licence), extended for this target:
  - **little-endian** memory access (N64 is big-endian), so loads/stores map straight to host memory;
  - **MIPS IV** additions used by R5000 GCC code: `movn`/`movz`, `movf`/`movt`, FP condition codes 0–7, `lwxc1`/`ldxc1`/`swxc1`/`sdxc1`, `madd.s`/`msub.s` and friends, `prefetch`/`pref` (no-op);
  - FPU register mode (FR bit) as the boot state sets it.
- **Code outside `GAME.EXE`** (boot ROM routines the game calls, anything copied into RAM at runtime): a small MIPS IV interpreter in the runtime runs any address with no recompiled function, sharing the same register context and memory map. The recompiled path is the fast path; the interpreter is the safety net, and every address it executes is logged so it can be moved to the recompiled list. *(Builder's call, from the review.)*
- Each MIPS function becomes a C function over a register context; `jal`/`jalr` become direct/indirect calls (indirect through a lookup table of recompiled functions); jump tables become `switch`.
- Uncached/cached aliases (KSEG0/KSEG1) and MMIO: memory accesses go through a fast path for RAM and a slow path for MMIO address ranges, decided at recompile time where the address is known and at runtime otherwise.
- Interrupt delivery: the runtime checks a pending-interrupt flag at safe points the recompiler inserts (function entries and loop back-edges) and runs the recompiled exception handler (vector at 0x80000180) with COP0 Status/Cause/EPC emulated.
- Idle-loop detection (wait-for-vblank polls) so the host thread sleeps instead of spinning.

### 4. Runtime (runtime/)

C/C++17, SDL2 for window/input/audio, OpenGL 3.3 core for rendering (radeonsi on Liverpool; also runs on desktop Linux for development).

- **Memory map:** 8 MB RAM, KSEG0/KSEG1 aliases, boot ROM image mapped for any calls the game makes into it.
- **GT64010:** PCI config space, DMA channels used to move data to Voodoo/IDE, timers, interrupt cause/mask.
- **Voodoo 1 (register level):** a command processor based on the register semantics in MAME's `voodoo` implementation; triangle setup registers (`triangleCMD`/`ftriangleCMD`, gradients, `fbzMode`, `alphaMode`, `textureMode`, fog table) are turned into OpenGL draws with a shader that reproduces the Voodoo 1 color/alpha combine units; texture memory uploads become GL textures (with a cache keyed on TMU address/format); LFB reads/writes are supported for the cases the game uses (e.g. `grab_save_screen`). Output rendered at the original 512x384 (seattle mode) first, scaled to the screen.
- **IOASIC:** inputs, the DCS command/data latches, UART (game debug prints go to the host console, very useful for bring-up).
- **IDE:** register-level ATA controller backed by the raw disk image (read-only, writes to an overlay file so audits/settings persist), keeping the game's own file system code untouched.
- **CMOS/NVRAM** (battery-backed settings, audits, gun calibration): its own persistent file. Seeded from a MAME `nvram` file for carnevil if one exists; otherwise left blank and the game initialises its defaults, accepting a one-off setup/calibration screen. *(Builder's call.)*
- **Security PIC (`486_carnevil.u96`):** M0 establishes whether `GAME.EXE` checks it; if so the runtime implements it the way MAME's driver does. *(Builder's call.)*
- **DCS audio:** ADSP-2115 interpreter (ported from MAME's BSD-licensed adsp2100/dcs code) running `sound102.u95` and the `.BIN` OS the game uploads, on its own host thread; output to SDL audio.
- **Input:** light-gun aiming from the DS4 right stick (and mouse on desktop), trigger = R2, reload = L2 (off-screen shot), start/coin mapped; the IOASIC/gun registers report the aim position the way the cabinet's gun hardware does.

### 5. Verification

- **MAME as the oracle:** run the same disk in MAME headless in a Linux container (no GPU needed: MAME's Voodoo is a software renderer) with its debugger/trace; compare register/RAM state at agreed checkpoints (boot hand-off, after graphics_init, first attract frame), and compare rendered frames (dumped from MAME vs the port) with a perceptual diff.
- Unit tests for the recompiler: per-instruction semantics tests (especially MIPS IV and FP), run on the host against a small MIPS reference interpreter.
- The game's own console prints (via the UART) as bring-up breadcrumbs.

### 6. Milestones

- **M0** Extraction + analysis: load address, entry, boot state, function list; boot ROM and DIAG.EXE hand-off analysis (hardware state and RAM contents GAME.EXE expects); security PIC check; MAME baseline fps on the PS4 recorded when the PS4 is next up, so "not slower than MAME" has a number.
- **M1** Recompiler emits C for all of `GAME.EXE` that compiles and links (stub runtime).
- **M2** Boots and reaches the attract loop in the log (UART output, no graphics).
- **M3** Voodoo-to-GL: attract mode renders correctly versus MAME.
- **M4** Input and gun: a game can be played.
- **M5** DCS audio. End of M5 = the first playable build, on macOS (M1–M5 are developed and tested on the Mac).
- **M6** Linux x86-64 build, native and under WSL2 on a Windows PC. *(User's decision 2026-11-19: Mac build first, then Linux/WSL, then PS4.)*
- **M7** PS4 build: performance pass, full speed, launcher entry. Full speed is the pass line; if register-level Voodoo can't reach it on Jaguar, the Glide HLE work is pulled forward into M7. *(Builder's call.)*
- **Phase 2** Glide HLE function by function; then widescreen/high-resolution options. Planned separately after M7; the first plan ends at M7. *(Builder's call.)*

## Constraints

- **Development hosts, in order (user's decision):** (1) the Mac natively first: Apple clang (already present), SDL2 built from source inside the project tree, OpenGL 3.3/4.1 core; the generated C and runtime stay portable, so arm64 macOS is a first-class dev target; (2) then a desktop PC for Linux x86-64 testing (natively and under WSL2); (3) the PS4 last. PS4 sessions are costly: they need that PC running for its HDMI capture card, plus a USB HDMI capture device after it (two capture cards), on top of the jailbreak and Linux boot, so PS4 time is kept to M7.
- Builds: PS4 builds natively on the Linux container (Debian 13, GCC 14; binaries need glibc <= 2.38 to run on the PS4's 2.44, as with the tuned emulator cores) with `-O2 -march=btver2`.
- No host installs on the user's Mac; toolchains live in containers/CTs.
- Game data and generated C stay on a network share (`reincarnevilation/`); the git repo contains only tools, runtime, recompiler and tests.
- PS4 time is expensive (see development hosts): PS4 is only needed from M7, apart from one MAME baseline measurement; earlier milestones are tested on the Mac, then the Linux PC.
- The extracted game files, raw disk image and generated C live on the network share under `reincarnevilation/`; the Mac reaches them over the existing SMB mount (`/Volumes/archive`), or works on local copies kept outside the repo.

## Left to the builder

- Exact fork strategy for N64Recomp (vendored fork vs patches).
- Internal structure of the runtime, shader design for the Voodoo combine units, texture cache policy.
- Test harness layout.

## Corrections from M0 (2026-11-19)

The design above is kept as written; these are the assumptions M0 showed wrong or incomplete. Each is explained, with its evidence, in `docs/analysis/M0-report.md` ("What M0 changed in the design").

- Boot chain: reset stub, POST, loader, GAME.EXE; DIAG.EXE only with the Test switch (fixed in place above).
- Disk access: GAME.EXE does none itself; it calls 29 services of the boot ROM's RAM-resident loader.
- "The game's own file system code" (section 4, IDE): there is none in GAME.EXE; how the port supplies the loader's services is an open decision for M2.
- Extraction: files are block-chained; the first pinned GAME.EXE hash was of a mis-extracted file (re-pinned as `f9455ce8…d3a6`).
- Function count: 2,093 entries, 29 of them loader slots (`stub`), so 2,064 game functions, 3 of them manual starts MAME showed; plus 16 unresolved indirect jumps and 7 probable callbacks.
- MIPS IV list (section 3): reached code uses no indexed FP loads/stores and no `pref`, and FP condition codes 0 to 2 only; FR = 0.
- CMOS: the game reads it directly at 0xB6100000; writes go through the loader.
- Security PIC: not checked by the game; three loader-held words suffice.
- Exception vectors and interrupt delivery (section 3): the vectors and dispatcher are the loader's; GAME.EXE only registers handlers.
- Code outside GAME.EXE: the game calls the RAM copy of the loader, not the ROM (except the reset vector).
- MAME baseline fps on the PS4 (M0): still to be recorded.

## Corrections from M1 planning (2026-11-19)

Decisions taken when M1 was planned. The M1 plan (`docs/superpowers/plans/2026-11-19-carnevil-recomp-m1.md`, "Decisions this plan takes") gives the reasons.

- Recompiler (section 3): not a fork of N64Recomp. It is a Python emitter built on M0's decoder and function analysis. N64Recomp (commit `598ce20`) rejects the MIPS IV instructions the game uses, hard-codes big-endian, keeps a single function-local FP condition bit, takes no jump tables from outside and has no interrupt check points. Its output shape (one C function per MIPS function over a register context) is kept and credited.
- Loader services: native stand-ins (M0 report, decision 1, option a), with the interpreter as the fallback for individual slots.
- Hardware traffic: caught at memory-access level (M0 report, decision 2, option b).
- General registers are 32 bits wide in the port: reached code has no 64-bit integer instruction.
- Interrupts (section 3): delivered by the runtime calling the handlers the game registered, at the check points the recompiler inserts. No recompiled exception vector and no COP0 emulation for reached code.
- Unit tests (section 5): instruction semantics are checked against vectors recorded from MAME's R5000 core, as well as against the reference interpreter.

## Corrections from M1 (2026-11-19)

The design above is kept as written; these are the assumptions M1 showed wrong or incomplete. Each is explained, with its evidence, in `docs/analysis/M1-report.md`.

- Memory map (sections 3 and 4): RAM is not only KSEG0/KSEG1. The loader's TLB maps kuseg 0x00040000-0x007FFFFF onto the same RAM, and 31 game functions store through such addresses; the M0 notes had no TLB mapping at all.
- Control flow (section 3): "each MIPS function becomes a C function" does not hold for the game's cooperative task switch. 0x80151AC0 (the yield, 70 call sites) and 0x80151B50 (task exit) swap the stack under the caller and resume tasks with `jr ra` from the scheduler 0x80151BC0, which `main` calls once. M1 leaves both to the interpreter so the image links; running tasks needs host-side stack switching or an equivalent in the M2 runtime. The M0 notes saw the save/restore code only as two jumps between functions.
- Boot state (M0 notes): the first loader call is slot 0x038, made before `main` starts, from code `_start` calls; and the loader's leftover registers at entry are not dead (a3 reaches that call), so `config/boot_state.toml` now records all of them.
- Verification (section 5): purity of a function cannot be decided statically, because hardware is reached through pointers held in memory (25 of 152 captured functions); the replay check classifies them at run time.
- All 16 indirect jumps M0 left unresolved are resolved by manual tables; no `jr` is left to the interpreter.

## Corrections from M2 planning

Taken in `docs/superpowers/plans/2026-11-19-carnevil-recomp-m2.md` on 2026-11-19, from the MAME measurements in `docs/analysis/task-switch.md` and `docs/analysis/loader-calls.md` and the reading in `docs/analysis/loader-services.md`.

- **The game's cooperative task switch.** The yield, the exit and the scheduler stay recompiled. The three guest transfers between them (0x80151B48, 0x80151B78, 0x80151E88) become switches between host contexts. A host context is a POSIX thread, and only one runs at a time. MAME measured at most 6 tasks and about 100 switches a second, so the hand-over cost does not matter. Fibers can replace the threads behind the same interface if M3's OpenGL use or M7's performance asks for it.
- **Time.** The runtime keeps a deterministic virtual clock advanced by the generated code's check points (100 ns each). VBLANK, the timers and DMA completion are events on it. Real-time pacing starts in M3.
- **Hardware list for M2.** Section "runtime" lists GT64010, IDE, IOASIC with UART, and the security PIC as devices. With the loader replaced by native stand-ins (M0 decision 1) the game reaches none of their registers; they are not emulated. The GT64010 is a register file plus DMA channel 0 behind the `pci:` ioctls. Disk transfers complete inside the call; writes go to an overlay file and the user's image is opened read-only.
- **Stops.** A jump to the reset vector, `_exit`, `exec` and the assert break end the program. An FP divide by zero reaches the game's catch-all handler, which jumps to the reset vector, as on the board.
- **Sound in M2.** A responder returns the replies the DCS gave in MAME's attract mode, so the game takes the board's path with nothing played. The DCS itself is M5.
- **Voodoo in M2 (added 2026-11-20, from M2 Task 7).** "Voodoo accepts and discards writes" is not enough to reach attract mode. Glide's start-up reads back pixels the card rendered: a frame-buffer memory test that depends on how linear-frame-buffer addresses alias, and a dither detection that draws 258 flat-coloured dithered triangles and reads back 4 × 4 pixel blocks (MAME capture `voodoo-ramp.txt`). M2 therefore gains a software frame buffer with the card's LFB addressing and flat dithered triangle fill, and nothing else is drawn. The card's rules are taken from MAME's BSD-3-Clause Voodoo model as reference, with the code written fresh. Replaying recorded pixels and replacing Glide's detection routines with native code were both rejected: the first answers by rote, the second leaves the memory-access level the design chose for hardware. M3 extends this frame buffer.

## Corrections from M2 (2026-11-20)

The design above is kept as written; these are the assumptions M2 showed wrong or incomplete, beyond those already taken in "Corrections from M2 planning". Each is explained, with its evidence, in `docs/analysis/M2-report.md`.

- **Voodoo (section 4).** Beyond the start-up frame buffer of the planning correction: Glide's start-up has a third read-back check, of the texture unit, so M2 also models texture memory and point-sampled texturing. What the model draws is decided by a capability rule (a triangle is drawn only if every feature its mode registers enable is implemented, otherwise counted and dropped). The card's FIFOs and its holding of the writer (the CPU, or the GT64010's DMA channel) at the FIFOs' water marks are modelled from MAME's model, because the game fills the card's memory FIFO during start-up and the run cannot go on without the hold.
- **VBLANK (sections 3 and 4).** The board's VBLANK interrupt is the Voodoo's vertical retrace: there is none until the game programs the card's video timing, and the frame is the card's (18,476,190 ns), not a fixed 54.15 Hz. The card model owns the clock that raises it.
- **GT64010 DMA (section 4).** The game feeds almost all of attract mode's drawing to the Voodoo by DMA channel 0, including every textured triangle (as float triangles through the card's alternate register map) and the movie frames (as linear-frame-buffer writes). The DMA completion time is a fit to MAME's measured times; MAME's own burst model of the GT64010 does not reproduce them.
- **Disk (section 1 and M0).** The file system's directory has a free-entry marker that M0's reader took for the end: partition 1 holds 1,523 files, not 1,356, and every file the game's checksum table lists is present. Extracted folders made before 2026-11-20 lack 167 files.
- **Sound in M2.** The responder cannot reproduce the board's timing (identical resets are answered 2 to 11 ms apart); it is functional and never slower than the board, and the game polls the board fewer times than in MAME. Exact replies, checksums and FIFO state are reproduced.
- **Time (the planning correction).** 100 ns per check point does not give the board's pace: the guest runs up to 5 times ahead of MAME's virtual time in parts of start-up. An instruction-weighted slice in the emitter is needed with M3's real-time pacing.
- **Tasks (the planning correction).** Host threads hold: at most 6 tasks, task exits through `pthread_exit` from deep inside generated code work on macOS and on glibc, and 1 MB host stacks suffice under the undefined-behaviour sanitizer. The question for M3 is which thread owns the OpenGL context.
- **Stand-ins and stops (section 4).** The rule that an unmodelled request stops, where the loader would have returned an error code, holds through the whole attract run with no exception listed. Play is expected to stop early until input, the sound processor and more of the Voodoo are modelled.

## Corrections from M3 planning

Taken in `docs/superpowers/plans/2026-11-20-carnevil-recomp-m3.md` on 2026-11-20, from `docs/analysis/M2-report.md` and `docs/analysis/hardware-usage.md`.

- **Software renderer first (user's decision, 2026-11-20).** Section 4 turns Voodoo triangles into OpenGL draws. M2 had to build a software model of the card that answers Glide's read-back checks exactly as MAME does. M3 completes that model (the pixel pipeline, the texture unit, the frame-buffer write modes, the DAC's colour table) and displays it. The OpenGL renderer follows as M3b, checked against the software one in the same process, and the software one stays as the answer to read-backs.
- **Verification (section 5).** Frames are not compared between two free-running programs with a perceptual difference. MAME's stream of writes to the card is captured with MAME's frames, the stream is replayed into the model, and the frames must be equal pixel for pixel at the screen. The port's own run is checked by how many of its frames occur among MAME's.
- **Time.** The virtual clock counts instructions executed, charged per basic block by the generated code and identically by the interpreter, at the CPU's rate as MAME accounts it (measured). The native stand-ins charge the time the loader's code took in MAME (measured per slot). This replaces 100 ns per check point.
- **The window and threads.** The main thread owns the window; the machine runs on its own threads and hands finished frames across under one lock. Pacing sleeps the machine at each retrace. Nothing the game can observe depends on the host. This settles M2's question of which thread owns the graphics context for the software renderer; M3b answers it again for OpenGL.
- **SDL2.** Fetched as a pinned source release into a git-ignored folder and built as a static library into the build folder; used only by the window code. The headless program has no dependency on it.
- **Input** stays in M4: the window handles only close, Esc and resize.
