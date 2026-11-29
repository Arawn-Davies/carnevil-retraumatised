/* audio.c: the DCS sound board's output stage, with SDL2 (ui.h; built only with WINDOW=1).
 *
 * This is one of the files in runtime/ui/ that include an SDL header (test_window.py,
 * test_no_sdl_outside_ui); it is the OUTPUT half of the DCS audio only. A producer supplies the
 * PCM: audio_push() is the seam the DCS board's SPORT output drives, on the machine thread.
 *
 * SDL's own audio thread drains the queue at the device's real-time rate; the producer fills it.
 * Under --window the machine is paced to the board's speed (pace.c), so virtual time tracks wall
 * time and the two rates stay balanced. We use SDL_QueueAudio (no callback): the producer's push
 * is a straight memcpy into SDL's internal queue, which is safe from any thread, so the machine
 * thread never blocks on an audio lock. Audio is optional: every entry point fails soft, so a
 * device that will not open leaves the window running silently rather than ending the run.
 *
 * JITTER BUFFER. The producer pushes once per card frame (~18.5 ms of PCM in one burst), while
 * SDL's audio thread pulls a device buffer at a time; with nothing in reserve, any frame that
 * arrives a little late leaves SDL's queue empty and it plays silence for the rest of that buffer
 * -- an audible crackle (seen on WSLg, whose RDP audio sink is jittery). So the device starts
 * paused and is unpaused only once CARNEVIL_AUDIO_LATENCY_MS (default 100) of PCM is queued; a
 * push that finds the queue empty (an underrun) pauses it again to rebuild that reserve; and a
 * queue past three times the target (the producer ran ahead, e.g. after pacing re-anchored) is
 * cleared back to empty, so the latency cannot creep up.
 */
#include "ui.h"

#include <SDL.h>

#include <stdio.h>
#include <stdlib.h>

#define DEFAULT_LATENCY_MS 100
#define MAX_LATENCY_MS     1000

static struct {
    SDL_AudioDeviceID dev;
    int rate;
    int channels;
    int inited;      /* the audio subsystem was started by us */
    Uint32 target;   /* bytes queued before the device plays (the jitter reserve) */
    int playing;     /* the device is unpaused (machine thread only, after audio_open) */
} a;

static int latency_ms(void)
{
    const char *s = getenv("CARNEVIL_AUDIO_LATENCY_MS");
    int ms = s ? atoi(s) : DEFAULT_LATENCY_MS;
    if (ms < 1)
        ms = 1;
    if (ms > MAX_LATENCY_MS)
        ms = MAX_LATENCY_MS;
    return ms;
}

static int ensure_subsystem(char *err, size_t errlen)
{
    if (a.inited)
        return 0;
    /* the window started SDL_INIT_VIDEO; audio is a separate subsystem */
    if (SDL_InitSubSystem(SDL_INIT_AUDIO) != 0) {
        snprintf(err, errlen, "audio: cannot start SDL audio (%s)", SDL_GetError());
        return -1;
    }
    a.inited = 1;
    return 0;
}

int audio_open(int rate, int channels, char *err, size_t errlen)
{
    SDL_AudioSpec want, got;
    SDL_AudioDeviceID dev;

    if (rate <= 0 || channels <= 0) {
        snprintf(err, errlen, "audio: bad rate %d or channels %d", rate, channels);
        return -1;
    }
    if (ensure_subsystem(err, errlen) != 0)
        return -1;
    if (a.dev) {
        SDL_CloseAudioDevice(a.dev);
        a.dev = 0;
    }
    SDL_zero(want);
    want.freq = rate;
    want.format = AUDIO_S16SYS;
    want.channels = (Uint8)channels;
    want.samples = 1024; /* device buffer; SDL may round it */
    want.callback = NULL; /* queue mode: the producer pushes with SDL_QueueAudio */
    /* Honour the producer's rate: the DCS board produces at ~31250 Hz with no resampling in the
     * ring, so the device frequency MUST stay `rate`. We allow the buffer SIZE to change but NOT
     * the frequency -- with SDL_AUDIO_ALLOW_FREQUENCY_CHANGE SDL would hand back the hardware rate
     * and expect data at it, so our 31250 Hz frames would play at the wrong pitch. Without the
     * frequency-change flag SDL sets up its own conversion to the hardware rate internally, so the
     * producer keeps feeding S16 at `rate` and the pitch is right (carried Task-1 note). */
    dev = SDL_OpenAudioDevice(NULL, 0, &want, &got, SDL_AUDIO_ALLOW_SAMPLES_CHANGE);
    if (dev == 0) {
        snprintf(err, errlen, "audio: cannot open the audio device (%s)", SDL_GetError());
        return -1;
    }
    a.dev = dev;
    a.rate = got.freq;
    a.channels = got.channels;
    /* the reserve, in whole frames; never less than two device buffers */
    a.target = (Uint32)((uint64_t)a.rate * (uint64_t)latency_ms() / 1000u);
    if (a.target < 2u * got.samples)
        a.target = 2u * got.samples;
    a.target *= (Uint32)(a.channels * (int)sizeof(int16_t));
    a.playing = 0;
    /* the device stays paused until audio_push has queued the reserve */
    return 0;
}

void audio_push(const int16_t *interleaved, size_t frames)
{
    Uint32 queued;
    if (!a.dev || !interleaved || frames == 0)
        return;
    queued = SDL_GetQueuedAudioSize(a.dev);
    if (a.playing && queued == 0) { /* SDL ran dry: rebuild the reserve before playing again */
        SDL_PauseAudioDevice(a.dev, 1);
        a.playing = 0;
    } else if (queued > 3u * a.target) { /* ran far ahead: drop the backlog, keep latency bounded */
        SDL_ClearQueuedAudio(a.dev);
    }
    /* interleaved S16: frames * channels samples, two bytes each */
    SDL_QueueAudio(a.dev, interleaved, (Uint32)(frames * (size_t)a.channels * sizeof(int16_t)));
    if (!a.playing && SDL_GetQueuedAudioSize(a.dev) >= a.target) {
        SDL_PauseAudioDevice(a.dev, 0); /* start draining the queue */
        a.playing = 1;
    }
}

void audio_close(void)
{
    if (a.dev) {
        SDL_CloseAudioDevice(a.dev);
        a.dev = 0;
    }
    if (a.inited) {
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
        a.inited = 0;
    }
}
