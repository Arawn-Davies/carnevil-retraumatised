# GPU Renderer Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Draw what the Voodoo 1 draws on the GPU, through OpenGL, at 2x, 4x or the window's own resolution, while the game keeps running on the exact software Voodoo.

**Architecture:** The software Voodoo stays the machine's only frame buffer: the game reads it back, the frame dumps and traces come from it, and it is what is compared with MAME. At the draw hooks the CPU ENHANCED renderer already uses (commit 49be213: `vfb_triangle`, `vfb_fastfill`, the LFB writes, the swap and the clut latch), the model emits **draw events** carrying each draw's fully decoded state. The events go to the UI thread a frame at a time. There a GPU backend replays them into OpenGL frame buffers, one per Voodoo colour buffer plus one for the aux buffer, using an uber-shader that implements the card's pixel pipeline. The CPU ENHANCED renderer becomes the first consumer of the same events, so it is the per-sample oracle for the GPU output.

**Tech Stack:** C11. OpenGL 3.3 core, or 4.1 core on macOS where 3.3 is not offered, through SDL2's GL context (`SDL_GL_*`). GL entry points are loaded with `SDL_GL_GetProcAddress` into a hand-written table: no loader library. GLSL 330 (`#version 330 core`; 410 on macOS). Python `unittest` for the tests, as the rest of the repository.

**Spec:** `docs/superpowers/specs/2026-11-19-carnevil-recomp-design.md` ("Two phases": phase 2, native GPU graphics). The design decisions below were made with the user on 2026-11-29 (session record: the profile, the CPU ENHANCED renderer, the rulings in "Design decisions").

## Design decisions (binding)

1. **Display only.** Nothing the GPU path does may change what the machine does. The machine thread never waits on a GL call. A windowed run with the GPU renderer on writes the same `--trace` bytes as one with it off, and as a headless run (`tests/test_window.py`'s comparisons, with `CARNEVIL_GUN_NOCALIB=1`).
2. **The seam is semantic, not the bus.** Events are emitted after the software model has decoded the draw (vertices, gradients, iterated starts, mode registers, TMU state), never as raw register writes. The software model stays the only interpreter of the card's registers.
3. **One event layer, two consumers.** `voodoo_hd.c` (CPU 2x/4x) is refactored to consume the events. Its output must stay byte-identical to commit 49be213's (Task 1's golden test). The GPU backend is the second consumer.
4. **Phase A shows the GPU frame by read-back.** The GPU renders off-screen in its own GL context on the UI thread. The finished frame is read back (`glReadPixels` into a PBO) and handed to the existing `ui_frame` → SDL texture path, so the menu, crosshair, dither filter and scaling code in `window.c` are untouched. Zero-copy presentation is out of scope.
5. **No dropped draws.** The GPU frame buffers persist across frames like the card's memory, so every event must be replayed in order. When the UI thread is more than `VDRAW_QUEUE_FRAMES` (8) frames behind, the machine thread waits for it. That changes wall time only, never virtual time, and the window's pacing absorbs it.
6. **Fallback, not failure.** No GL 3.3 or 4.1 context, a shader that will not compile, or an FBO that is incomplete: the renderer reports one line (`carnevil: GPU renderer unavailable: <reason>; using the accurate picture`), and the run carries on with the software picture.

## Global Constraints

- Nothing is installed on the host. SDL2 stays project-local (`make sdl`). OpenGL comes from the OS (macOS `OpenGL.framework`, Linux `libGL` through SDL). No new third-party code.
- No game data in git: no textures, frames or captures. Tests that need game data skip with the file named, as the existing tests do.
- `-std=c11 -Wall -Wextra -Werror` for all C. GL code lives only under `runtime/ui/gpu/`. `tests/test_window.py::test_no_sdl_outside_ui` extends to "no GL header outside `runtime/ui/`".
- The machine's determinism tests stay green: `test_window_same_trace`, `test_input_replay_same_trace`, and the new GPU-on variants in Task 2.
- Every Esc-menu option keeps an environment variable for its starting value, as the existing ones do (`CARNEVIL_RENDER` gains `gpu2x`, `gpu4x`, `gpunative`).
- Commits: one per task, no attribution lines, on a feature branch, opened as a PR into `main`.

## Review Focus

1. **Texture memory rewritten between frames, or between triangles of one frame** (level loads, the attract movie's texture uploads). The GPU must sample the new texels, never a stale cache entry. Pinned by Task 4's `test_texture_rewrite_invalidates`.
2. **No usable GL.** This covers a VM, an old Mesa under WSL2, or a remote session. Selecting a GPU renderer must fall back with the one line and keep running. Pinned by Task 3's `test_gpu_unavailable_falls_back` (`CARNEVIL_GPU_FORCE_FAIL=1`).
3. **Window resize, full-screen toggle and `gpunative` scale changes mid-run.** The off-screen targets are rebuilt from the software frame buffer's current content (as `vhd_apply` does), not left blank. Pinned by Task 7's `test_rescale_reseeds_targets`.
4. **The UI thread falling behind under host load,** as on 2026-11-29 with a load average of 10. No event may be lost, and the queue may not grow without bound. Pinned by Task 2's `test_queue_blocks_not_drops`.
5. **Pause and the options menu.** While paused, the last GPU frame stays on screen under the menu, and resuming shows no torn or blank frame. Pinned by Task 8's `test_pause_keeps_last_frame` (dummy video driver with `CARNEVIL_KB_TEST`'s Esc pair).

---

## File Structure

| File | Responsibility |
|---|---|
| `runtime/hw/vdraw.h`, `runtime/hw/vdraw.c` | The draw-event types, emission from the model's hooks, and the per-frame batches handed to consumers. No GL, no SDL. |
| `runtime/hw/voodoo_fb.c`, `voodoo_pix.c`, `voodoo_tmu.c`, `voodoo_screen.c` | Emit events at the existing hooks. TMU: export texture decode for a given state snapshot. |
| `runtime/hw/voodoo_hd.c` | The CPU 2x/4x consumer, refactored onto events, with output unchanged. |
| `runtime/ui/gpu/gl.h`, `gl.c` | The GL function table loaded through `SDL_GL_GetProcAddress`, context creation, version and extension checks. |
| `runtime/ui/gpu/gpu.h`, `gpu.c` | The backend: render targets, event replay, frame read-back, rescale, fallback. |
| `runtime/ui/gpu/texcache.c` | The texture cache: decode to RGBA8 through `tmu_decode_level`, keyed by TMU state, invalidated by texture-memory writes. |
| `runtime/ui/gpu/shaders.c` | The uber-shader source (vertex and fragment) as C strings, and the uniform layout. |
| `runtime/ui/window.c`, `runtime/main/carnevil.c` | The RENDERER menu entries, the batch handoff, and showing the GPU frame through `ui_frame`. |
| `tests/test_vdraw.py`, `tests/test_gpu.py`, `tests/harness/gpu_driver.c` | Event-layer tests, plus GPU-against-CPU equivalence on synthetic draws and on recorded frames. |
| `tools/gpu_compare.py` | Frame-level GPU-against-CPU comparison (PSNR, worst pixel) over snapshot folders. |

---

### Task 1: The draw-event layer, with the CPU ENHANCED renderer moved onto it

**Files:**
- Create: `runtime/hw/vdraw.h`, `runtime/hw/vdraw.c`
- Modify: `runtime/hw/voodoo_fb.c` (hooks), `runtime/hw/voodoo_hd.c` (consumer), `runtime/hw/voodoo_tmu.c` (`tmu_snapshot`), `runtime/hw/voodoo_screen.c` (clut/swap/frame events), `Makefile`, `tests/test_loader.py` (source lists)
- Test: `tests/test_vdraw.py`

**Interfaces:**
- Produces:
  - `enum vdraw_kind { VD_TRIANGLE, VD_FASTFILL, VD_LFB_PIXEL, VD_TEX_WRITE, VD_SWAP, VD_CLUT, VD_FRAME };`
  - `struct vdraw_tri`: `float v[3][2]` (sorted as `vfb_triangle` sorts them), `int32_t ax, ay`; the iterated starts and gradients exactly as `hd_triangle` receives them (`sr,sg,sb,sa,sz` and their `d*dx`/`d*dy`, `int64_t sw,dwdx,dwdy`); `uint32_t fbz, cp, alpha, fog, zacolor, color0, color1, chromakey, stipple, cliplr, cliptb, yorigin`; `uint32_t rgb_base, aux_base, rowpixels`; `int textured`; `struct tmu_snapshot tmu` (TMU0's registers, its sub-pixel offsets, NCC and palette tables, and `uint32_t tex_gen`, the texture-memory generation the draw saw); `uint8_t fogtable[64][2]`.
  - `struct vdraw_fill`: `int32_t left, right, top, bottom; uint32_t fbz, rgb_base, aux_base, rowpixels, yorigin; uint8_t rgb[3]; uint16_t za;`
  - `struct vdraw_lfb`: `uint32_t p` (the pixel index), `uint8_t rgb[3]`, `uint16_t depth`, `uint8_t has_color, has_depth`, plus, for a pipeline write, the `struct pix_in` and the mode words of `vdraw_tri`.
  - `void vdraw_set_sink(void (*fn)(const struct vdraw_event *e, void *arg), void *arg);` (machine thread; `NULL` turns emission off at no cost)
  - `uint32_t tmu_tex_generation(void);` (bumped by every texture-memory write) and `int tmu_decode_level(const struct tmu_snapshot *s, int lod, uint8_t *rgba, int *w, int *h);`
- Consumes: the hooks and helpers added in 49be213 (`hd_triangle`'s arguments, `vhd_put_rgb`, `vhd_put_raw`, `pix_draw_hd`).

- [ ] **Step 1: Write the failing tests.**
  - `test_hd_output_unchanged_by_events`: with game data, run `CARNEVIL_RENDER=4x CARNEVIL_SNAP_DIR=… --window --unpaced` (dummy video, 75 s) on this task's build and on commit 49be213's build. Every `NNNNN.ppm` must be byte-identical.
  - `test_events_do_not_change_the_machine`: with a counting sink installed through `CARNEVIL_VDRAW_COUNT=1`, a headless 20 s trace is byte-identical to one without it, and the count line on stderr reports `> 0` triangles, fastfills and LFB pixels.
  - `test_tri_event_fields`: through `tests/harness/hw_driver.c`, draw one Gouraud triangle and one textured triangle. The captured event's vertices, starts, gradients and `fbz`/`cp` equal the register values written.
- [ ] **Step 2: Run them and confirm they fail** (`python3 -m unittest tests.test_vdraw -v`: `vdraw.h` is not found).
- [ ] **Step 3: Implement the event layer.** Emit from the exact places 49be213 calls `vhd_*`/`hd_triangle`/`pix_draw_hd`. `voodoo_hd.c` becomes a sink that does what those calls did: the triangle pass moves from `voodoo_fb.c` into `voodoo_hd.c`, reading only the event. `VD_FRAME` is emitted in `vscr_vblank` before the frame hook. `VD_SWAP` carries the new front, back and shown indices.
- [ ] **Step 4: Run the tests and the existing suites** (`tests.test_vdraw`, `tests.test_voodoo_pix`, `tests.test_voodoo_tex`, `tests.test_hw`, `tests.test_window`). All pass.
- [ ] **Step 5: Commit:** `voodoo: draw events at the model's hooks; the CPU enhanced renderer consumes them`.

### Task 2: The per-frame handoff to the UI thread

**Files:**
- Modify: `runtime/hw/vdraw.c` (batching), `runtime/main/carnevil.c` (sink selection, handoff), `runtime/ui/ui.h`, `runtime/ui/window.c`
- Test: `tests/test_vdraw.py`, `tests/test_window.py`

**Interfaces:**
- Produces:
  - `struct vdraw_batch { uint32_t frame; size_t n; struct vdraw_event *ev; };`
  - `void vdraw_queue_push(struct vdraw_batch *b);` (machine thread; waits while `VDRAW_QUEUE_FRAMES` = 8 batches are pending)
  - `struct vdraw_batch *vdraw_queue_pop(void);` (UI thread; `NULL` when empty)
  - `void vdraw_batch_free(struct vdraw_batch *b);`
  - `void ui_draw_batches(void);` (UI thread, called from `present()` before the upload; hands each batch to the GPU backend in order)

- [ ] **Step 1: Write the failing tests.**
  - `test_queue_blocks_not_drops`: through the `vdraw` harness, push 100 batches with a consumer that sleeps 5 ms per pop. The consumer receives frames 0 to 99 in order, and the producer never had more than 8 pending.
  - `test_gpu_queue_same_trace`: a 20 s window run with `CARNEVIL_RENDER=gpu2x` (falls back if no GL; the queue is still exercised by a null backend under `CARNEVIL_GPU_NULL=1`) writes the same trace as a headless run.
- [ ] **Step 2: Run them and confirm they fail.**
- [ ] **Step 3: Implement** a mutex-and-condition-variable queue of batches. The machine thread fills the current batch through the sink and pushes it at `VD_FRAME`.
- [ ] **Step 4: Run the tests.** They pass, and `test_window_same_trace` and `test_input_replay_same_trace` still pass.
- [ ] **Step 5: Commit:** `vdraw: hand the draw events to the UI thread a frame at a time, never dropping one`.

### Task 3: The GL context, the function table and the render targets

**Files:**
- Create: `runtime/ui/gpu/gl.h`, `runtime/ui/gpu/gl.c`, `runtime/ui/gpu/gpu.h`, `runtime/ui/gpu/gpu.c`
- Modify: `Makefile` (`UI_SRCS` with `WINDOW=1`; `-framework OpenGL` on Darwin), `runtime/ui/window.c`
- Test: `tests/test_gpu.py`, `tests/harness/gpu_driver.c`

**Interfaces:**
- Produces:
  - `int gpu_open(int scale, char *err, size_t errlen);` creates a hidden SDL window plus GL context (3.3 core, else 4.1 core on Darwin), loads the table, and builds the targets: three RGBA8 colour textures and one aux target, each `rowpixels*scale` by `rows*scale`, rebuilt on a layout change. Returns 0, or -1 with `err` set.
  - `void gpu_replay(const struct vdraw_batch *b);`
  - `int gpu_frame(uint32_t *xrgb, int cap, int *w, int *h);` the shown buffer, through the clut LUT, read back as `0x00RRGGBB`.
  - `void gpu_close(void);`
- Consumes: `struct vdraw_batch` (Task 2).

- [ ] **Step 1: Write the failing tests.**
  - `test_gpu_unavailable_falls_back`: `CARNEVIL_GPU_FORCE_FAIL=1 CARNEVIL_RENDER=gpu2x` in a dummy-video window run exits 0, prints exactly one line matching `^carnevil: GPU renderer unavailable: .+; using the accurate picture$`, and writes the same trace as `CARNEVIL_RENDER=accurate`.
  - `test_gpu_clear_and_readback` (skips without a GL context): `gpu_driver` replays one fastfill of colour `0x336699` over the whole buffer. Every read-back pixel equals the CPU path's pen for that colour.
- [ ] **Step 2: Run them and confirm they fail.**
- [ ] **Step 3: Implement.** Fastfill becomes a scissored `glClear`. The aux target holds 16-bit depth/alpha as `GL_R32F`, so the shader can read the destination's depth and alpha for blending. Read back through a PBO, one frame behind, so `glReadPixels` never stalls the UI thread.
- [ ] **Step 4: Run the tests.** They pass, or skip with "no GL context" on a GL-less CI runner.
- [ ] **Step 5: Commit:** `gpu: a GL context, the function table, the Voodoo buffers as render targets, fallback`.

### Task 4: The texture cache

**Files:**
- Create: `runtime/ui/gpu/texcache.c`
- Modify: `runtime/ui/gpu/gpu.c`, `runtime/hw/voodoo_tmu.c` (`tmu_decode_level` from Task 1, used here)
- Test: `tests/test_gpu.py`

**Interfaces:**
- Produces: `GLuint texcache_get(const struct tmu_snapshot *s, uint32_t tex_gen);` returns a mip-complete `GL_RGBA8` texture for the snapshot's base address, LOD range, format and palette or NCC tables. The key includes the hash of the tables. An entry whose texture-memory range was written after it was built (`VD_TEX_WRITE` ranges against its `[start, end)`) is rebuilt.

- [ ] **Step 1: Write the failing tests.**
  - `test_texture_decode_matches_tmu`: for each texture format the census found in attract mode (`tmu_census`), the cache's level-0 texels equal `tmu_texel` point samples at the texel centres.
  - `test_texture_rewrite_invalidates`: draw a textured triangle, write new texels into its range (`VD_TEX_WRITE`), draw again. The second draw's pixels match the CPU renderer's second draw, not its first.
- [ ] **Step 2: Run them and confirm they fail.**
- [ ] **Step 3: Implement** an LRU of at most 512 entries, with the range-overlap invalidation above.
- [ ] **Step 4: Run the tests.**
- [ ] **Step 5: Commit:** `gpu: a texture cache built from the TMU's own decode, invalidated by texture writes`.

### Task 5: The uber-shader, iteration, texturing and the colour pipeline

**Files:**
- Create: `runtime/ui/gpu/shaders.c`
- Modify: `runtime/ui/gpu/gpu.c`
- Test: `tests/test_gpu.py`, `tests/harness/gpu_driver.c`

**Interfaces:**
- Consumes: `struct vdraw_tri` (Task 1), `texcache_get` (Task 4).
- Produces: `void gpu_draw_triangle(const struct vdraw_tri *t);`

The vertex values are the iterated values evaluated at each vertex, `start + (vx - ax/16) * d/dx + (vy - ay/16) * d/dy`: the card's iteration is linear in screen space, so every varying is `noperspective`. S, T and W are passed the same way, and the fragment shader divides as `texel_setup` does. The fragment shader implements `voodoo_pix.c`'s `draw` in order:
1. stipple (pattern form);
2. depth value (`compute_wfloat`, `compute_depthval`) written to `gl_FragDepth = depthval / 65535.0`;
3. `combine_color` (all `fbzColorPath` and `alphaMode` combine fields, chroma key, alpha mask);
4. alpha test;
5. fog (the 64-entry table as a 64x1 `GL_RG8` texture, the iterated and Z/W modes).

Branching is by uniforms set from the event's mode words, one shader for all modes. Texture LOD uses `lodbase` and `log2(w)` as `texel_setup` does, minus `log2(scale)`, with the bias and clamps from the snapshot. Per-pixel LOD dither is not applied (display only).

- [ ] **Step 1: Write the failing test:** `test_gpu_matches_cpu_synthetic`. `gpu_driver` and `hw_driver` draw the same 64 synthetic triangles, covering:
  - every `fbzColorPath` combine form the census found in attract mode;
  - Gouraud and flat shading;
  - textured with bilinear and with point sampling;
  - fog on and off;
  - Z and W depth.

  Both render at scale 2. Interiors (samples more than 1 sample from an edge) differ by at most 2 per channel. Coverage (which samples are drawn) is identical for edges not on a sample boundary.
- [ ] **Step 2: Run it and confirm it fails.**
- [ ] **Step 3: Implement.**
- [ ] **Step 4: Run it.** Passes, or skips with no GL.
- [ ] **Step 5: Commit:** `gpu: the Voodoo pixel pipeline as one shader: iteration, texturing, combine, alpha test, fog`.

### Task 6: Depth, blending, clipping and the LFB and fill paths

**Files:**
- Modify: `runtime/ui/gpu/gpu.c`, `runtime/ui/gpu/shaders.c`
- Test: `tests/test_gpu.py`

The depth test maps `fbzMode`'s depth function onto `glDepthFunc` (the depth value is monotonic in `gl_FragDepth`), with the depth-bias and `zaColor` source forms in the shader. Blending uses `glBlendFuncSeparate` for the factor codes that have a GL equivalent. Destination colour-before-fog (15) and source saturate (15) read the destination in the shader through `GL_EXT_shader_framebuffer_fetch` where offered, else through a copy of the target bound as a texture, one copy per draw needing it. Clipping (`fbzMode` bit 0) is `glScissor` in target samples. Raw LFB pixels accumulate in a per-buffer staging image at 1x with a dirty rectangle, which is drawn as a nearest-sampled quad before the next non-LFB event or the frame's end. Pipeline LFB pixels go through the shader as one-sample-per-pixel points at scale.

- [ ] **Step 1: Write the failing tests:** `test_gpu_blend_modes_match_cpu` (every `alphaMode` factor pair in the census, synthetic, the same tolerance as Task 5) and `test_gpu_lfb_movie_frame` (with game data: the 30 s attract frame, during the movie, read back at 2x, equals the CPU renderer's at 2x exactly, since raw LFB pixels involve no arithmetic).
- [ ] **Step 2: Run them and confirm they fail.**
- [ ] **Step 3: Implement.**
- [ ] **Step 4: Run them.**
- [ ] **Step 5: Commit:** `gpu: depth, blending, clipping, fastfill and LFB writes`.

### Task 7: The output, swaps, rescale and whole-frame validation

**Files:**
- Modify: `runtime/ui/gpu/gpu.c`, `runtime/main/carnevil.c`
- Create: `tools/gpu_compare.py`
- Test: `tests/test_gpu.py`

`VD_SWAP` and the shown latch select which target `gpu_frame` reads. `VD_CLUT` updates a 256x1 LUT texture by the 8-bit interpolation `voodoo_screen_hd` uses. A scale change, or `gpunative` following the window size (scale = the largest integer that keeps the target within the window's pixels, from 1 to 8), rebuilds the targets. They are reseeded from the software frame buffer (565 expanded) and the aux values, as `vhd_apply` does.

- [ ] **Step 1: Write the failing tests:**
  - `test_rescale_reseeds_targets`: switch 2x → 4x mid-run (`CARNEVIL_RENDER_SCRIPT=gpu2x@0,gpu4x@20`). The first frame after the switch has no pixel that is pure black where the CPU 4x frame is not.
  - `test_attract_frames_match_cpu` (game data): 60 s of attract at 2x, GPU against CPU snapshots (`tools/gpu_compare.py`). Every frame scores PSNR ≥ 40 dB, and fewer than 0.5% of pixels differ by more than 8 in any channel.
- [ ] **Step 2: Run them and confirm they fail.**
- [ ] **Step 3: Implement.**
- [ ] **Step 4: Run them.**
- [ ] **Step 5: Commit:** `gpu: the shown buffer through the clut, swaps, rescaling, and the frame comparison tool`.

### Task 8: The menu, documentation and CI

**Files:**
- Modify: `runtime/ui/window.c` (RENDERER adds `GPU 2X`, `GPU 4X`, `GPU NATIVE`), `docs/getting-started.md`, `docs/how-it-works.md` ("Two phases"), `docs/roadmap.md`, `docs/source-tree.md`, `.github/workflows/tests.yml`
- Test: `tests/test_window.py`

- [ ] **Step 1: Write the failing test:** `test_pause_keeps_last_frame`. Under the dummy video driver with `CARNEVIL_RENDER=gpu2x CARNEVIL_KB_TEST=1`, the snapshot taken while paused (`CARNEVIL_SNAP_DIR`, forced at pause) equals the last snapshot before the pause, and the first one after the resume is not blank.
- [ ] **Step 2: Run it and confirm it fails.**
- [ ] **Step 3: Implement** the menu entries and their environment values. Document the renderer options and their measured costs. On CI, install `mesa-utils` and `libgl1-mesa-dri` on the Linux runner only, under `xvfb-run`, so the GPU tests run on llvmpipe there. macOS runners skip them if no context can be made.
- [ ] **Step 4: Run the whole suite locally** (`make test`) and with game data.
- [ ] **Step 5: Commit:** `window: GPU renderers in the menu; docs and CI for the GPU path`.

### Task 9: Performance and the PS4 note

**Files:**
- Modify: `docs/roadmap.md`, `docs/analysis/` (a new `gpu-renderer.md` with the measurements)

- [ ] **Step 1: Measure.** On this Mac, the wall time for 75 s of game at ACCURATE, CPU 2X, CPU 4X, GPU 2X, GPU 4X and GPU NATIVE (unpaced, dummy video, as on 2026-11-29: 19, 25 and 43 s for the first three). Also the machine thread's share with the GPU on (`sample`), which must be within 5% of ACCURATE's.
- [ ] **Step 2: Record** the numbers and what they mean for the PS4: the GPU path leaves the Jaguar CPU only the software Voodoo, as at ACCURATE.
- [ ] **Step 3: Commit:** `docs: the GPU renderer's measured costs`.
