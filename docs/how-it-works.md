# How it works

## The problem

CarnEvil runs on Midway's Seattle arcade board: a 150 MHz MIPS R5000, a 3dfx Voodoo 1 and a DCS sound board. MAME emulates all of it faithfully, but faithfully is expensive. It interprets or JIT-compiles every MIPS instruction as the game runs, and it draws every Voodoo pixel on the CPU. On a slow processor such as the PlayStation 4's 1.6 GHz Jaguar, that is not enough for full speed.

This project takes a different route. The aim is a native program that plays CarnEvil at full speed on modest hardware. The PS4 running Linux is the machine it is aimed at; the first builds are for macOS and then Linux.

## Static recompilation

An emulator translates the game's machine code while the game is running. A static recompiler does the translation once, ahead of time:

1. Read the game's executable (`GAME.EXE`, MIPS machine code).
2. Find every function in it.
3. Write each MIPS function out as an equivalent C function.
4. Compile that C with an ordinary optimising compiler for the machine you want to run on.

The result is the game's own logic, running as native code with no interpreter in the way. The same technique is behind the recent native ports of Nintendo 64 games. The shape of this project's output is the one [N64Recomp](https://github.com/N64Recomp/N64Recomp) uses: one C function per MIPS function, working on a structure that holds the processor's registers, with jumps inside a function as `goto` and a lookup table for calls through pointers. The recompiler itself is new, written in Python on top of this project's own analysis tools, because N64Recomp does not handle the MIPS IV instructions this game uses and assumes a big-endian machine, where the arcade board is little-endian.

The translated C is not a decompilation. It is not meant to be read: every line still talks about MIPS registers. It is a faster way of executing the original program. [The recompiler notes](analysis/recompiler.md) describe it in detail.

## What the translated code needs around it

The game's code expects an arcade board. It writes to hardware registers to draw triangles and talks to a sound board. For files, the disk, settings and most devices it calls a loader that the boot ROM leaves in memory, and that loader also handles the interrupts. A **runtime** stands in for all of that:

- **Memory:** 8 MB of RAM laid out the way the game expects.
- **Graphics:** the game's writes to the Voodoo 1's registers go to a software model of the card: its rasteriser, texture unit and frame buffer, built to draw what MAME's Voodoo draws, byte for byte. That model is the machine's only frame buffer: the game reads it back, and the traces and frame dumps come from it. The finished frame goes to the window. For a sharper picture, the model also hands every draw it has decoded (a triangle with its gradients and modes, a fill, a frame-buffer write, a texture write) to a second renderer on a thread of its own, which draws the frame again at 2 or 4 samples a pixel, on the CPU or on the GPU through OpenGL, for the window only. Phase 2, below, takes the drawing further.
- **The loader's services:** files, the disk, settings and device control. The port replaces each of the 29 services the game calls with native code, rather than running the loader on top of an emulated disk controller and system controller; the [M0 report](analysis/M0-report.md) sets out why. Every call into the loader reaches the runtime as one function call naming the service.
- **Inputs:** the light guns, coin and start buttons, fed from a mouse or a game controller.
- **Sound:** the DCS board has its own processor (an ADSP-2115) running its own program, which the game downloads from the disk. That processor is emulated: an interpreter adapted from MAME's runs the board's boot EPROM and the downloaded program, interleaved with the game on the same virtual clock. It is cheap next to the main CPU. Without the EPROM, a small stand-in answers the game's messages the way the board answered them in MAME, so the game takes the same path, but nothing is played.
- **Everything else on the board:** interrupts, the battery-backed settings (which the game reads directly), and three values from the security chip, which the game asks the loader for instead of checking the chip itself.

Every memory access the translated code makes checks whether the address is RAM; anything else goes to the runtime, which is where the graphics chip, the guns, the sound port and the settings memory are modelled.

A small MIPS interpreter is kept as a safety net for any code that was not translated ahead of time. Whatever it has to run is logged, so it can be added to the translated set. In attract mode nothing runs in it.

The game switches between its own tasks by swapping stacks, which ordinary translated C cannot follow, because the C keeps each call chain on the host's stack. The port gives each of the game's tasks a host thread of its own, and only one of them runs at a time: the three places where the game's hand-written switch jumps between a task and its scheduler are translated as calls into the runtime, which hands over from one thread to the other. Everything else about the switch stays the game's own translated code.

The runtime runs the game headless, or in a window with sound and input (milestones M3 to M5). Time inside it is a virtual clock that the translated code advances as it runs, so a headless run is the same every time and does not depend on the computer's speed; in a window it is paced to real time. [The runtime notes](analysis/runtime.md) describe it in detail.

## How this differs from emulation

MAME is an emulator. It runs the arcade board's chips as they ran in 1998. The main processor's MIPS instructions are decoded and executed one at a time (or recompiled on the fly by its dynamic recompiler), while the game runs, and every other chip on the board is modelled beside it. MAME knows nothing about CarnEvil in particular. Give it a different game's disk and the same code runs that game.

This port runs the game's own code as native code that was compiled before the game started:

```mermaid
flowchart LR
    subgraph EMU["Emulation (MAME)"]
        direction TB
        E1["GAME.EXE bytes in emulated RAM"] --> E2["fetch, decode, execute<br/>each instruction, at run time"]
        E2 --> E3["emulated board:<br/>CPU, Voodoo, IOASIC, IDE,<br/>GT64010, boot ROM loader, DCS"]
    end
    subgraph SR["Static recompilation (this port)"]
        direction TB
        S1["GAME.EXE"] -->|"once, ahead of time"| S2["C source, one function<br/>per MIPS function"]
        S2 -->|"cc -O2"| S3["native code for your CPU"]
        S3 --> S4["runtime: the board's devices<br/>and the loader's services"]
    end
```

| | MAME (emulation) | This port (static recompilation) |
|---|---|---|
| The game's MIPS code | interpreted or JIT-compiled while it runs | translated to C once; compiled by `cc` with full optimisation |
| Code it can run | any code, including code written at run time | the code found when `GAME.EXE` was analysed; an interpreter covers the rest, and logs it |
| Which games | any game on the board | this one `GAME.EXE` revision (checked by SHA-256) |
| The boot ROM and its loader | runs them on an emulated disk controller and system controller | skips them: the 29 loader services the game calls are native C |
| Task switching | follows the emulated stack pointer | each game task on its own host thread, one running at a time |
| Graphics | software Voodoo | software Voodoo for the game; the window's picture can be drawn again from its decoded draws, at 2x, 4x or the window's resolution, on the CPU or through OpenGL; phase 2's next step replaces the game's Glide routines with native GPU code |
| Sound | the DSP emulated | the same: the DSP is still emulated, with code adapted from MAME |
| Timing | cycle-accounted for every chip | a virtual clock charged by the generated code; measured against MAME where the game depends on it (disk reads, video timing, the sound board) |

So the port is not purely one technique. The main CPU, where nearly all the work is, runs as recompiled native code, and so does the loader's work, which becomes plain C. The chips the game drives itself (the Voodoo, the DCS board, the gun registers) are modelled at register level, which is emulation in all but name, because the game's code talks to them register by register. The second phase moves graphics up a level as well, from the Voodoo's registers to the Glide library calls above them.

MAME still matters here: it is the reference. Every model in the runtime was built from measurements of MAME running the same disk, and the tests compare the port against them. MAME's BSD-licensed DSP and DCS code was adapted directly ([third-party code](third-party.md)).

## Two phases

**Phase 1: replace the hardware at register level.** The runtime behaves like the chips. This needs no understanding of the game's own code, so it is the shortest path to a working port.

**Phase 2: native GPU graphics.** Its first part is done, and is display only: the GPU renderer. The software Voodoo still draws every frame the game sees, and at the points where it has decoded a draw it emits a draw event carrying the draw's whole state. A frame's events go, as one batch, to a render thread, which replays them into OpenGL render targets (one for each of the card's colour buffers, one for its depth or alpha buffer) at 2x, 4x or the window's own resolution, with one shader that implements the card's pixel pipeline, and reads the shown buffer back for the window. The CPU enhanced renderer takes the same events and is the reference the GPU's output is checked against. Nothing on this path writes back to the machine: a run with it on writes the same trace as a run without it. Where no OpenGL 3.3 (or, on macOS, 4.1) context can be made, the window says so in one line and shows the accurate picture.

Its second part replaces the graphics library at function level. `GAME.EXE` contains a copy of 3dfx's Glide library. Those Glide routines can be swapped for native OpenGL versions one at a time, which takes the software Voodoo's drawing off the CPU as well. That is faster again and makes widescreen possible.

## Checking the work

MAME is the reference. The same disk image runs in MAME, and the port is compared against it: processor state at agreed checkpoints, the order of the game's debug messages, and rendered frames. The recompiler is checked in three ways: short instruction programs run on MAME's processor emulation, whose results both the translated C and the interpreter must reproduce exactly; the translated C against the interpreter on random inputs; and real game functions captured in MAME during attract mode and replayed through the translated C, which must leave every register and all 8 MB of RAM as MAME did. The runtime is checked by running the whole game for 150 seconds of attract mode and comparing what it did with MAME's run in order: its console lines, the files it opened, the tasks it started and ended, and its first loader calls with their arguments and results. Each device model is also replayed against what MAME recorded of it, such as the Voodoo's 274,967 start-up reads and the sound board's exchange ([M2 report](analysis/M2-report.md)).

## What is in this repository, and what is not

In: the tools that extract and analyse the game's files, the notes on what was found, the recompiler, the reference interpreter, the test runtimes and the runtime itself.

Not in: the game. No code, assets, ROMs or disk images are here, and the C generated from the game is never committed either, because it is a translation of the game's code. You bring your own CHD and everything game-specific is produced on your machine. See [Getting started](getting-started.md).
