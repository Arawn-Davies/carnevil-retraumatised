# Display modes

Every way the port can show the game, all on the same frame: Sleigh Ride (frame 3790 of a run from a blank NVRAM, coin and start pressed at fixed times), with the HUD, a zombie and the SLAY RIDE backdrop.

**None of this changes the game.** It always runs on the exact software Voodoo 1. The renderers and filters below only redraw what the card was told to draw. The tests hold the port to this: a windowed run with any of them writes the same `--trace` bytes as a headless run.

Each option is in the options menu (Esc) and has an environment variable that sets its starting value; [getting started](getting-started.md#playing-it-in-a-window) lists them. The window's scaling (sharp, smooth, CRT) is not shown here. It is applied when the frame is drawn into the window, after the point these captures were taken from, so it cannot be captured faithfully this way.

## The card's own picture

The original arcade picture is 400 by 256 in 16-bit colour, with the Voodoo's 4x4 ordered dither. (The game shows 399 columns.)

| Original (dither filter off) | Dither filter on (the default) |
|---|---|
| ![ACCURATE, dither filter off](images/display-modes/01_accurate_original.png) | ![ACCURATE, dither filter on](images/display-modes/02_accurate_dither_filter.png) |

The dither filter smooths the dither's checkerboard and keeps hard edges. The right-hand image is the left one passed through the window's own filter (`runtime/ui/dither_filter.c`); the window applies the filter after the frame is captured, so it could not be captured directly.

## The enhanced renderers

The enhanced renderers draw every triangle again at more samples per pixel, in 24-bit colour, with no dither. The CPU renderer is the reference; the GPU renderer (OpenGL) is checked against it.

| CPU 2X (798x512) | GPU 2X (798x512) |
|---|---|
| ![CPU 2X](images/display-modes/03_cpu_2x.png) | ![GPU 2X](images/display-modes/05_gpu_2x.png) |

| CPU 4X (1596x1024) | GPU 4X (1596x1024) |
|---|---|
| ![CPU 4X](images/display-modes/04_cpu_4x.png) | ![GPU 4X](images/display-modes/06_gpu_4x.png) |

**GPU NATIVE** draws at the largest whole multiple of the card's picture that fits the window: here x7, 2793x1792, on a Retina display. It is shown below reduced to half size.

![GPU NATIVE x7, reduced](images/display-modes/07_gpu_native_x7.jpg)

## Options at GPU NATIVE

Each image changes one option from the defaults: texture filter smooth, texture upscale off and backdrop upscale off. Full frames are reduced to half size. The crops further down are 1:1, as rendered.

| Texture filter authentic | Texture filter smooth (the default) |
|---|---|
| ![TEXTURE FILTER authentic](images/display-modes/08_native_texfilter_authentic.jpg) | ![TEXTURE FILTER smooth](images/display-modes/07_gpu_native_x7.jpg) |

- **Texture filter:** the game samples some textures, in practice the HUD's (ammo icons, health bar, digits), without filtering, so they turn into hard blocks at high resolution. `smooth` samples them bilinearly. Keyed or transparent texels are left out of the blend, so edges get no fringe.

| Texture upscale 2x | Texture upscale 4x |
|---|---|
| ![TEXTURE UPSCALE 2x](images/display-modes/11_native_texupscale_2x.jpg) | ![TEXTURE UPSCALE 4x](images/display-modes/12_native_texupscale_4x.jpg) |

- **Texture upscale** (off, 2x, 4x): each texture is upscaled once, when it enters the texture cache, by an edge-directed pixel-art upscaler. It is this project's own code, modelled on xBR level 2's corner rules, with a colour-aware bilinear base so gradients stay smooth. Keyed and transparent texels never mix with the rest. Both enhanced renderers use the same function.

| Backdrop upscale sharp | Backdrop upscale smooth |
|---|---|
| ![BACKDROP UPSCALE sharp](images/display-modes/14_native_backdrop_on.jpg) | ![BACKDROP UPSCALE smooth](images/display-modes/16_native_backdrop_smooth.jpg) |

- **Backdrop upscale** (off, sharp, smooth): the level's backdrop is not textured at all. The game writes it into the frame buffer as about 205,000 raw pixels a frame, at the card's 400 by 256, so the texture options cannot reach it. The GPU renderer upscales that layer in a shader with the same kind of edge-directed filter. It is GPU only.
  - *Sharp* is that filter alone. The backdrop art is itself 16-bit: about a quarter of neighbouring pixels sit one colour step apart, and *sharp* enlarges that rounding faithfully, so the stone reads as grain.
  - *Smooth* first evens out those one-step differences by the dither filter's rule (only steps within its threshold, so real edges stay), then takes only stronger steps as edges. In this frame that cuts the corners drawn as edges from 9,270 to 3,261 and keeps 95% of the strong ones.

![Everything on: texture filter smooth, texture upscale 4x, backdrop upscale smooth](images/display-modes/15_native_everything.jpg)

- **Everything on:** texture filter smooth, texture upscale 4x and backdrop upscale smooth (the less grainy of the two backdrop settings).

### 1:1 crops

| | Off (defaults) | Texture upscale 4x | Backdrop upscale sharp | Everything on |
|---|---|---|---|---|
| Model | ![](images/display-modes/crop_off_model.png) | ![](images/display-modes/crop_tex4_model.png) | ![](images/display-modes/crop_bd_model.png) | ![](images/display-modes/crop_both_model.png) |
| Backdrop | ![](images/display-modes/crop_off_backdrop.png) | ![](images/display-modes/crop_tex4_backdrop.png) | ![](images/display-modes/crop_bd_backdrop.png) | ![](images/display-modes/crop_both_backdrop.png) |
| HUD | ![](images/display-modes/crop_off_hud.png) | ![](images/display-modes/crop_tex4_hud.png) | ![](images/display-modes/crop_bd_hud.png) | ![](images/display-modes/crop_both_hud.png) |

The backdrop under *smooth*, 1:1, against *sharp* above:

![Backdrop upscale smooth, backdrop crop](images/display-modes/crop_bdsmooth_backdrop.png)

Both upscalers give a slightly painted look, so they are off by default.

## What they cost

Measured over 68 s at GPU NATIVE x7 on an Apple M1 Pro:
- **Paced play:** no option changes the frame times (p99 about 21 ms with each).
- **Texture upscale 4x:** 56 textures upscaled, 424 ms in all. The largest single texture took about 70 ms on the render thread, the first time it was used, so a level's start can hitch once.
- **Backdrop upscale:** about 3 ms a frame on the render thread at x7, and about 0.2 ms at GPU 4X. *Smooth* costs about 0.3 ms a frame more than *sharp* at x7 (an unpaced run took 35 s against 34 s), with the same paced frame times.

For every renderer's own frame and wall times, see [the GPU renderer's measured costs](analysis/gpu-renderer.md).
