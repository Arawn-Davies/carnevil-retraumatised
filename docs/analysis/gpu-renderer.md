# The GPU renderer: measured cost

What the enhanced renderers cost the machine thread, measured on 2026-11-30 on the build at `6b65fde` (the GPU renderer merged into `main`), and what that means for the PlayStation 4 build. The renderers themselves are described in [how it works](../how-it-works.md#two-phases) and the options menu in [getting started](../getting-started.md#playing-it-in-a-window).

## Machine and method

- Machine: Apple M1 Pro, 10 cores, macOS 27.2.1, the game and the disk image on the same machine, nothing else heavy running.
- Build: `make carnevil WINDOW=1`, the generated C from the same commit.
- Every run was the same 75 seconds of game time in attract mode (4,047 frames), unpaced, with the window hidden (`CARNEVIL_WINDOW_HIDDEN=1`: nothing on screen, no Dock icon). The six runs were made one after another, nothing else running alongside:

```
CARNEVIL_WINDOW_HIDDEN=1 CARNEVIL_FRAME_STATS=1 CARNEVIL_RENDER=<mode> \
  carnevil --disk carnevil.raw --sound-rom sound102.u95 --seconds 75 --quiet --window --unpaced
```

  `<mode>` is `accurate`, `2x`, `4x`, `gpu2x`, `gpu4x` or `gpunative`. The wall time is the program's start to its exit, from the shell.
- `CARNEVIL_FRAME_STATS=1` prints, at exit, the host time between consecutive frame ticks on the machine thread: the time the machine needs for a frame when nothing paces it. The board's frame is 18.5 ms; a frame over that is one a paced run has to catch up on, which shows as a stutter. The max (about 124 ms in every run) is the boot, not the renderer.

Earlier measurements of the CPU renderers used SDL's dummy video driver, not a hidden window. The 4X renderer was run both ways to check that the hidden window does not change the timing: p99 29.80 ms and 179 frames over with the hidden window, p99 29.35 ms and 179 over with `SDL_VIDEODRIVER=dummy`.

## Frame time and wall time

| Renderer | p50 (ms) | p90 (ms) | p99 (ms) | max (ms) | frames over 18.5 ms | wall time (s) |
|---|---|---|---|---|---|---|
| Accurate | 2.99 | 5.74 | 8.51 | 240.17 | 14 | 18.1 |
| 2X (CPU) | 2.84 | 6.69 | 6.98 | 125.35 | 3 | 18.4 |
| 4X (CPU) | 2.83 | 6.83 | 29.80 | 126.33 | 179 | 22.8 |
| GPU 2X | 2.85 | 6.72 | 6.99 | 124.10 | 3 | 18.5 |
| GPU 4X | 2.84 | 6.75 | 6.97 | 123.53 | 3 | 19.0 |
| GPU NATIVE | 2.86 | 6.77 | 7.02 | 124.07 | 3 | 18.6 |

The first *Accurate* run was the first run after a build and is an outlier: two repeats of it gave p99 5.96 ms and 5.91 ms and 3 frames over, and the repeats of GPU 2X (made in between) gave p99 6.97 ms and 7.00 ms and 3 over. The accurate figures to compare against are therefore p99 5.9 ms and 3 over; against that, every renderer except CPU 4X has a p99 about 1 ms higher, which is the cost of emitting the draw events (below).

What the table says:

- Wall time is 18 to 19 seconds for 75 seconds of game time (about 4 times faster than the board) for every renderer except CPU 4X. The pre-GPU build took 19, 25 and 43 seconds for accurate, 2X and 4X on 2026-11-29, 4X being the one that stuttered.
- The three GPU renderers cost the machine thread what CPU 2X does: p99 about 7 ms and 3 frames over. Single-run wall times are 18.5, 19.0 and 18.6 s against accurate's 18.1 s; no run-to-run spread was measured for wall time.
- CPU 4X is the one that does not keep up: its render thread needs about 6 ms of CPU a frame, and the machine, running unpaced, waits for it through the bounded queue of finished frames (no drawn triangle is dropped). Paced, as the game is played, it measured p99 7.4 ms with 3 frames over (task 2's run), so it does not stutter in play; unpaced it shows as 179 frames over.
- GPU 4X was p99 17.0 ms with 28 frames over (p50 4.43 ms) at Task 6's commit (`7ddaa7c`, on the branch while it was being built). This run, at `6b65fde`, gives p99 7.0 ms, 3 over, p50 2.84 ms. The cause of the change was not investigated. Likely, unverified: at Task 6's commit the render thread ran a per-pixel colour-table loop over the whole frame on the CPU (largest at 4X), which Task 7 (`f8b6c53`) replaced with a GPU pass; the machine thread waits on the 8-frame queue, so a slower render thread showed up as over-budget frames on the machine thread. The figure to rely on is the one recorded with the command above. GPU NATIVE's cost depends on the window's size, which a hidden window does not vary: this is its cost at the hidden window's size only, not at full screen.

## The machine thread's share

The question: does turning the GPU on take more of the machine thread's time than the accurate picture? The tool was macOS `sample`, run on each of two unpaced 75-second runs (`CARNEVIL_RENDER=accurate` and `gpu2x`, same command as above), started 4 seconds into the run and taken for 10 seconds at 1 ms intervals:

```
sample <pid> 10 1 -file sample_<mode>.txt
```

The machine thread is the thread whose stack contains `machine_thread`. For it, a sample counts as idle when its leaf function is a wait (`__psynch_cvwait`, `__semwait`, `mach_msg`, `nanosleep` and the like), and busy otherwise; the share is busy samples over all samples of that thread. The leaf counts come from the call graph in the `sample` file (a node's own count is its count minus its children's).

| Run | machine thread samples | busy | share |
|---|---|---|---|
| Accurate | 4,647 | 3,943 | 84.9% |
| GPU 2X | 3,969 | 3,433 | 86.5% |

The share with the GPU on is 1.6 points above accurate's, inside the 5% the plan asked for. The largest functions on the machine thread are the same in both (`adsp2115_run`, the sound DSP; `vfb_lfb_write`; `execute_step`, the interpreter), and the one extra entry with the GPU on is `vdraw_batch_sink`, the packing of draw events into a batch: 169 samples, 4.3% of the thread. Taking the sample slows the program (p50 frame time about 5 ms during these runs), so the frame statistics of the sampled runs are not used; only the shares are.

For the GPU 2X run, the render thread (the thread that makes the OpenGL calls) was busy 41% of its samples, by the same rule (leaf not a wait function).

## What it means for the PlayStation 4

The PS4 build runs on eight 1.6 GHz Jaguar cores and a Radeon GPU with Mesa's OpenGL ([roadmap](../roadmap.md)). What the measurements show about it:

- The game's recompiled code (and the interpreter for what is not recompiled), the DSP and the software Voodoo are the same at every renderer: they run on the machine thread, whose share changed by 1.6 points with the GPU on. - The GPU renderer does not take the enhanced picture off the CPU entirely. The machine thread's extra is small (+1.6 points; `vdraw_batch_sink` 4.3% of the thread), but the render thread still uses CPU for GL submission and the read-back: 41% busy here. That CPU time counts on the Jaguar, which has eight cores shared with the machine thread, the DSP's audio and the system.
- So the machine thread's work on the Jaguar is what it is at the accurate picture: the software Voodoo, the DSP and the recompiled game, plus emitting the draw events. How fast that is on the Jaguar has not been measured; this M1 Pro run takes 18 s of wall time for 75 s of game, about 4 times faster than the board, from a core much faster than a Jaguar's.
- The CPU 4X renderer is not a candidate for the PS4: it needs about 6 ms of CPU a frame on its own thread on an M1 Pro, on top of the machine's. The GPU renderers move that work to the Radeon.
- Not measured, and open: the GPU renderers on Mesa's Radeon driver; the read-back of the shown picture (the render thread is not the machine thread, but a read-back stalls it); the machine thread's frame time on the Jaguar.
