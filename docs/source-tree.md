# The source tree

What each folder holds, how the pieces connect, and where to start reading. Every source file opens with a comment saying what it is and which note in `docs/analysis/` explains it, so once you know which file to open, its first lines take over from here.

## From your CHD to a running game

Nothing game-specific is in this repository. The game's code and data come from your own disk image, and everything made from them stays in your work folder (`$CARNEVIL_WORK`).

```mermaid
flowchart LR
    CHD["carnevil.chd<br/>(yours)"] -->|chdman extractraw| RAW["carnevil.raw"]
    RAW -->|carnevil_tools split / extract| EXE["part0_files/GAME.EXE"]
    EXE -->|carnevil_tools functions| FN["config/game.functions.toml<br/>(committed: addresses only)"]
    EXE -->|make recomp| GEN["$CARNEVIL_WORK/generated<br/>2,093 C functions"]
    FN --> GEN
    GEN -->|cc| BIN["carnevil"]
    RT["runtime/<br/>(this repository)"] -->|cc| BIN
    SDL["SDL2, make sdl<br/>(WINDOW=1 only)"] -.-> BIN
    BIN -->|"--disk, read-only"| RAW
    ROM["sound102.u95<br/>(yours)"] -->|--sound-rom| BIN
```

`make recomp` runs the recompiler (`carnevil_tools/recomp.py` and `emit.py`) over `GAME.EXE`, using the function list in `config/`. `make carnevil` compiles that output together with `runtime/` into one native program. At run time the program reads the same raw image for the game's files and sends the game's disk writes to an overlay file, so the image is never modified.

## The folders

| Folder | What it is |
|---|---|
| `carnevil_tools/` | Python, standard library only. The disk and EXE readers (`disk.py`, `exe.py`), the MIPS IV decoder (`mips.py`), function discovery (`functions.py`), the hardware census (`hwcensus.py`), and the recompiler (`recomp.py` for each function's control flow, `emit.py` for each instruction). `python3 -m carnevil_tools <command>` runs them ([tools reference](tools.md)). |
| `config/` | What the recompiler and the runtime read: the discovered functions, the hand-added ones (each with its reason), the machine state at `GAME.EXE`'s entry as MAME showed it, and what a run is expected to do outside the models. |
| `runtime/include/` | The contract. `recomp.h` is what the generated C, the reference interpreter and every runtime agree on: the `cpu_t` register file, memory access, calls by address, and the hooks back into the runtime. `machine.h` describes the board around the CPU. |
| `runtime/core/` | The machine. The virtual clock and its event queue (`clock.c`), interrupts and exceptions (`irq.c`, `exc.c`), the FPU's environment (`fpu.c`), calls to an address with the interpreter as fallback (`call.c`), and the game's cooperative tasks on host threads (`tasks.c`). |
| `runtime/interp/` | The reference interpreter: the safety net for code that was not translated, and the check the recompiler is measured against. |
| `runtime/loader/` | Native stand-ins for the boot ROM's resident loader: the 29 service slots `GAME.EXE` calls (`slots.c`, `fd.c`, `diskslots.c`) and the devices behind its descriptors (`dev_*.c`: console, CMOS, IOASIC, timers, PCI and DMA, PIC, files). |
| `runtime/disk/` | The read-only disk image with its write overlay (`image.c`), the game's file system on it (`fs.c`, including the loader's sector-cache timing), and SHA-256 for the revision check. |
| `runtime/hw/` | The hardware the game touches directly: the bus that routes each address (`bus.c`), the Voodoo 1 (`voodoo*.c`: registers, frame buffer, pixel pipeline, texture unit, video timing, screen output), the gun registers, the sound FIFO (`misc.c`), and the DCS2 sound board (`dcs.c`, `adsp2115*.{c,h}`, adapted from MAME). Two files serve the window's enhanced picture and change nothing the machine does: `vdraw.{c,h}`, the draw events the Voodoo model emits once it has decoded a draw, batched a frame at a time and handed to the render thread; and `voodoo_hd.c`, the CPU enhanced renderer (2X, 4X), which redraws the frame from those events. |
| `runtime/ui/` | The window, input, the options menu and audio with SDL2 (`window.c`, `audio.c`) and the dither filter (`dither_filter.c`), built only with `WINDOW=1`; `window_none.c` stands in without SDL. |
| `runtime/ui/gpu/` | The GPU renderer, the only code with OpenGL in it: the GL context and function table (`gl.{c,h}`, loaded through SDL, no loader library), the backend that replays the draw events into render targets and reads the frame back (`gpu.{c,h}`), the texture cache (`texcache.{c,h}`) and the shader that implements the card's pixel pipeline (`shaders.{c,h}`). |
| `runtime/main/` | The program `carnevil` (`carnevil.c`): options, start-up, the run loop. Also the trace (`trace.c`), frame dumps (`frames.c`) and real-time pacing (`pace.c`). |
| `runtime/stub/` | Small test programs: a stub runtime for the link check, the smoke run to the first loader call, and the replay of functions MAME captured. |
| `tools/mame/` | Lua scripts run inside MAME 0.276, and their Python readers, that record the facts the tests compare against ([tools/mame/README.md](../tools/mame/README.md)). |
| `tools/fetch_sdl.py` | Downloads the one pinned SDL2 release for `make sdl` and checks its SHA-256. |
| `tools/gpu_compare.py` | Compares two folders of frame snapshots (`CARNEVIL_SNAP_DIR`), such as the GPU renderer's against the CPU enhanced renderer's: PSNR, the share of pixels more than 8 apart, the largest difference. |
| `tests/` | `unittest`, standard library only. Synthetic fixtures need no game files; the checks against your own files and against MAME's captures skip when those files are missing. |
| `docs/` | Guides (this page, [how it works](how-it-works.md), [getting started](getting-started.md)), the analysis notes in `docs/analysis/`, and the design and plans in `docs/superpowers/`. |

## The running program

The generated C is the game's own logic. Everything it reaches that is not RAM goes into the runtime.

```mermaid
flowchart TB
    subgraph GAME["Recompiled GAME.EXE (generated C)"]
        F["fn_800C4000 ... one C function per MIPS function"]
    end
    subgraph CORE["runtime/core"]
        CLK["virtual clock + events"]
        IRQ["interrupts, exceptions"]
        TSK["tasks on host threads<br/>(one runs at a time)"]
        CALL["call by address<br/>(interpreter fallback)"]
    end
    subgraph LDR["runtime/loader"]
        SLOT["29 loader service<br/>slots, native C"]
        DEV["devices: con, cmos, ioasic,<br/>timer, pci/DMA, pic, files"]
    end
    subgraph HW["runtime/hw"]
        BUS["bus: address to<br/>device model"]
        VOO["Voodoo 1"]
        DCS["DCS2 board<br/>ADSP-2115 + SDRC"]
        GUN["guns, FIFO"]
    end
    DISK["runtime/disk<br/>image + overlay, file system"]
    UI["runtime/ui: SDL2 window,<br/>input, audio"]
    subgraph RND["render thread (--window, enhanced picture only)"]
        VD["hw/vdraw: draw events,<br/>a batch a frame"]
        HD["hw/voodoo_hd:<br/>CPU 2X / 4X"]
        GPU["ui/gpu: OpenGL<br/>GPU 2X / 4X / NATIVE"]
    end

    F -->|"loads/stores outside RAM"| BUS
    BUS --> VOO & GUN & DCS
    F -->|"jal to a loader stub"| SLOT
    SLOT --> DEV --> DISK
    F -->|"jr/jalr through a pointer"| CALL
    F -->|"task switch points"| TSK
    CLK --> IRQ --> F
    VOO -->|"retrace = VBLANK"| CLK
    VOO -->|frames| UI
    VOO -->|"decoded draws"| VD
    VD --> HD & GPU
    HD & GPU -->|"enhanced frames"| UI
    DCS -->|PCM| UI
    UI -->|"mouse, pad, keys"| GUN & DEV
```

Three seams carry almost everything:

1. **Memory.** Each load and store the generated C makes checks whether the address is RAM. Anything else goes to `bus_read`/`bus_write` (`runtime/hw/bus.c`), which folds the address to a physical one and hands it to the device model behind it.
2. **The loader.** The game calls the boot ROM's loader through a block of stubs. Each stub is translated as one call to `rt_loader` with the slot number, and `runtime/loader/slots.c` dispatches it to native code. No loader code runs.
3. **Time.** The machine never reads the host clock. The generated code charges the cycles it runs to the virtual clock, and the clock fires device events at their due times: Voodoo retrace, timers, IDE completions, DCS sample ticks. So a headless run is the same every time. With `--window`, `pace.c` holds the machine back to real time a frame at a time. It is the one place the host clock is read, and the machine itself runs the same either way.

## One sound command, end to end

An example of how the parts work together: the game asks for a sound, and the board plays it.

```mermaid
sequenceDiagram
    participant G as GAME.EXE (generated C)
    participant L as loader stand-in (dev_ioasic.c)
    participant H as DCS host port (dcs.c)
    participant D as ADSP-2115 (adsp2115.c)
    participant A as SDL audio (audio.c)
    G->>L: ioctl(fd 4, SOUNDOUT 0x6908, command)
    L->>H: host latch write
    H->>D: IRQ2, the board's own program reads the latch
    D->>D: OSYS runs the command, mixes samples
    D-->>H: reply word, SOUNDSTAT bit set
    G->>L: ioctl(fd 4, SOUNDSTAT 0x6909)
    L-->>G: reply ready
    D->>A: PCM through the DSP's autobuffered serial port, 31,250 Hz stereo
```

Music takes a second path: a game task streams it as words into the sound FIFO at physical `0x13000000` (`runtime/hw/misc.c`), and the DSP drains the FIFO as it plays.

## Where to start reading

- The generated code: run `make recomp`, then open any file in `$CARNEVIL_WORK/generated` next to [analysis/recompiler.md](analysis/recompiler.md).
- The contract: `runtime/include/recomp.h`.
- The run loop: `runtime/main/carnevil.c`, then [analysis/runtime.md](analysis/runtime.md).
- A device: its file in `runtime/hw/` or `runtime/loader/`. The note named in its opening comment gives the measurements it was built from.
