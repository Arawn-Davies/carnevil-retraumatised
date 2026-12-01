/* window_none.c: the window when the program was built without SDL (no WINDOW=1; ui.h).
 *
 * ui_open refuses, naming the build that gives a window, so a --window run of a no-window
 * program is one clean line and exit 2 (carnevil.c refuses on it) before any run file is
 * created. The other calls are never reached (the caller refuses on ui_open) but are defined so
 * the program links. This file includes no SDL header: a build without WINDOW=1 has no SDL
 * symbol at all, and it stands in for the GPU backend (gpu/gpu.h) the same way.
 */
#include "ui.h"
#include "gpu/gpu.h"

#include <stdio.h>

int ui_open(int scale, int fullscreen, char *err, size_t errlen)
{
    (void)scale;
    (void)fullscreen;
    snprintf(err, errlen, "--window: this program was built without a window; build it with "
                          "`make carnevil WINDOW=1` (which builds SDL2 into third_party/)");
    return -1;
}

int ui_frame(const uint32_t *xrgb, int number, int w, int h)
{
    (void)xrgb;
    (void)number;
    (void)w;
    (void)h;
    return 0;
}

int ui_loop(void)
{
    return 0;
}

void ui_quit_request(void (*fn)(void))
{
    (void)fn;
}

int ui_paused(void)
{
    return 0; /* no window, so never paused */
}

void ui_render_tick(uint64_t game_ns, uint32_t vw, uint32_t vh)
{
    (void)game_ns;
    (void)vw;
    (void)vh;
}

unsigned ui_cheats(void)
{
    return 0; /* no window, so no options menu and no cheats */
}

/* audio is optional: without SDL there is no device, so the caller runs silent */
int audio_open(int rate, int channels, char *err, size_t errlen)
{
    (void)rate;
    (void)channels;
    snprintf(err, errlen, "audio: this program was built without a window (no SDL); build it "
                          "with `make carnevil WINDOW=1`");
    return -1;
}

void audio_push(const int16_t *interleaved, size_t frames)
{
    (void)interleaved;
    (void)frames;
}

void audio_close(void)
{
}

/* the GPU backend (gpu/gpu.h) needs GL through SDL: never available here, and never reached,
 * since the render thread runs only in --window mode */
int gpu_open(int scale, char *err, size_t errlen)
{
    (void)scale;
    snprintf(err, errlen, "this program was built without a window (no SDL, no GL)");
    return -1;
}

void gpu_replay(const struct vdraw_batch *b)
{
    (void)b;
}

int gpu_frame(uint32_t *xrgb, int cap, int *w, int *h)
{
    (void)xrgb;
    (void)cap;
    (void)w;
    (void)h;
    return -1;
}

int gpu_drawing(void)
{
    return 0;
}

int gpu_failed(void)
{
    return 0;
}

void gpu_upscale_stats(unsigned long out[5])
{
    for (int i = 0; i < 5; i++)
        out[i] = 0;
}

void gpu_close(void)
{
}
