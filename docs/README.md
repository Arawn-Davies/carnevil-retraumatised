# Documentation

Start here.

## For people

- [How it works](how-it-works.md): what static recompilation is, how it differs from emulation (MAME), and how this port is put together.
- [The source tree](source-tree.md): what each folder holds and how the parts connect, with diagrams of the build, the running program and one sound command end to end.
- [Getting started](getting-started.md): going from your own CHD to a working folder, the game translated to C and built, playing it in a window (controls, options menu), and running the tools and tests.
- [Display modes](display-modes.md): every renderer and display option on the same frame, from the card's own picture to GPU NATIVE with the texture and backdrop upscalers, with 1:1 crops and what each costs.
- [Tools reference](tools.md): every command in `carnevil_tools`, what it reads and what it writes.
- [The arcade hardware](hardware.md): what is on the Seattle board and how the port deals with each part.
- [Roadmap and status](roadmap.md): the milestones, what is done, and what has been learned so far.
- [Third-party code](third-party.md): the code adapted from MAME, its licence, and the attribution each adapted file keeps.

## Analysis notes

Findings about the game's files and binary, written as the work goes. They hold layouts, addresses and counts, never code listings.

- [M0 report](analysis/M0-report.md): the summary of milestone M0, what it changed in the design, and the decisions it leaves for M1 and M2. Read this first.
- [M1 report](analysis/M1-report.md): the summary of milestone M1, the recompiler: its numbers, what was checked against MAME and what was not, and the risks and decisions for M2, the game's task switch first.
- [M2 report](analysis/M2-report.md): the summary of milestone M2, the runtime: what runs, every comparison with MAME and how strong it is, the decisions taken, the corrections to earlier notes, what M3 needs, and the open items.
- [Runtime](analysis/runtime.md): how the runtime under the generated C is put together (the clock, interrupts, the game's tasks, the loader's stand-ins, the devices) and how to read a trace.
- [Recompiler](analysis/recompiler.md): what the generated C looks like, the contract it shares with the interpreter and the runtime, the manual entries, and the results that are MAME's rather than the hardware's.
- [Disk image format](analysis/disk-format.md): the partition table and the file system inside each partition.
- [EXE format](analysis/exe-format.md): the 8-byte header and the flat image behind it.
- [Opcode census](analysis/opcode-census.md): which MIPS instructions appear in `GAME.EXE`.
- [Function discovery](analysis/functions.md): the functions, jump tables and the code/data boundary.
- [Boot hand-off](analysis/boot-handoff.md): what runs before `GAME.EXE`, the state it starts in, and the boot ROM loader services it calls.
- [Hardware usage](analysis/hardware-usage.md): which hardware the game and the loader touch, measured statically and in MAME.
- [DCS sound board](analysis/dcs-board.md): the Midway DCS board (ADSP-2115) and its emulation adapted from MAME, each finding marked read, measured, adapted or inferred.
- [DCS handshake](analysis/dcs-handshake.md): what the game says to the sound board and what it expects back, measured in MAME.
- [The GPU renderer's measured costs](analysis/gpu-renderer.md): frame time and wall time of every renderer over 75 seconds of attract mode, the machine thread's share with the GPU on, and what it means for the PS4.

## Working documents

These were written to drive the implementation with AI coding agents. They are precise and useful, but they are task instructions rather than explanations.

- [Design](superpowers/specs/2026-11-19-carnevil-recomp-design.md): goals, constraints, the approaches considered and the chosen design.
- [Plan](superpowers/plans/2026-11-19-carnevil-recomp.md): the task-by-task plan for milestone M0 and outlines for M1 to M7.
- [M1 plan](superpowers/plans/2026-11-19-carnevil-recomp-m1.md): the task-by-task plan for milestone M1, the recompiler.
- [M2 plan](superpowers/plans/2026-11-19-carnevil-recomp-m2.md): milestone M2, the runtime.
- [M3 plan](superpowers/plans/2026-11-20-carnevil-recomp-m3.md): milestone M3, the picture.
- [M5 plan](superpowers/plans/2026-11-28-carnevil-dcs-audio.md): milestone M5, the DCS sound board.
- [GPU renderer plan](superpowers/plans/2026-11-29-carnevil-gpu-renderer.md): the draw events, the render thread and the GPU renderer.
