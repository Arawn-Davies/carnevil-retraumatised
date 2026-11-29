/* audio_driver.c: drive runtime/ui's audio_* (ui.h) for tests/test_dcs_audio.py. It links either
 * window_none.c (no SDL) or audio.c (SDL2, under the dummy audio driver); the commands on argv:
 *
 *   open RATE CH   audio_open; prints "open 0" or "open -1 <reason>"
 *   push FRAMES    audio_push of FRAMES interleaved stereo frames (a ramp); prints "pushed"
 *   pushnull       audio_push(NULL, 16): must be a safe no-op; prints "pushed"
 *   close          audio_close; prints "closed"
 *
 * Commands run in order, so "push" before an open (or after a failed one) checks the soft-fail.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ui.h"

int main(int argc, char **argv)
{
    char err[256];
    int i;

    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "open") && i + 2 < argc) {
            int rate = atoi(argv[i + 1]), ch = atoi(argv[i + 2]);
            int rc;
            i += 2;
            err[0] = 0;
            rc = audio_open(rate, ch, err, sizeof err);
            if (rc == 0)
                printf("open 0\n");
            else
                printf("open %d %s\n", rc, err);
        } else if (!strcmp(argv[i], "push") && i + 1 < argc) {
            size_t frames = (size_t)atoi(argv[++i]), k;
            int16_t *buf = calloc(frames * 2 + 2, sizeof *buf);
            if (!buf)
                return 1;
            for (k = 0; k < frames * 2; k++)
                buf[k] = (int16_t)(k * 7);
            audio_push(buf, frames);
            free(buf);
            printf("pushed\n");
        } else if (!strcmp(argv[i], "pushnull")) {
            audio_push(NULL, 16);
            printf("pushed\n");
        } else if (!strcmp(argv[i], "close")) {
            audio_close();
            printf("closed\n");
        } else {
            fprintf(stderr, "bad command %s\n", argv[i]);
            return 2;
        }
    }
    return 0;
}
