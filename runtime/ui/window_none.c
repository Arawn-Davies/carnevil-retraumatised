/* window_none.c: the window when the program was built without SDL (no WINDOW=1; ui.h).
 *
 * ui_open refuses, naming the build that gives a window, so a --window run of a no-window
 * program is one clean line and exit 2 (carnevil.c refuses on it) before any run file is
 * created. The other calls are never reached (the caller refuses on ui_open) but are defined so
 * the program links. This file includes no SDL header: a build without WINDOW=1 has no SDL
 * symbol at all.
 */
#include "ui.h"

#include <stdio.h>

int ui_open(int scale, int fullscreen, char *err, size_t errlen)
{
    (void)scale;
    (void)fullscreen;
    snprintf(err, errlen, "--window: this program was built without a window; build it with "
                          "`make carnevil WINDOW=1` (which builds SDL2 into third_party/)");
    return -1;
}

void ui_frame(const uint32_t *xrgb, int w, int h)
{
    (void)xrgb;
    (void)w;
    (void)h;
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
