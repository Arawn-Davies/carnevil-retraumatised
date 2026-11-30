/* ui.h: the on-screen window (runtime/ui/window.c, with SDL2, or window_none.c without it).
 *
 * With --window the program shows the Voodoo's picture in a host window and runs the machine
 * at the board's speed (runtime/main/pace.c). SDL wants its window and its event loop on the
 * program's first thread, so in --window mode `main` keeps that thread for ui_loop and the
 * machine runs on a thread of its own (runtime/main/carnevil.c); the two share only the one
 * frame buffer below, under a lock.
 *
 * Built without SDL (no WINDOW=1), window_none.c stands in: ui_open refuses, naming the build
 * that would give a window, so a program with no window still links and a --window run of it is
 * one clean error. No file outside this folder includes an SDL header (test_window.py,
 * test_no_sdl_outside_ui): the rest of the program knows the window only through here.
 */
#ifndef CARNEVIL_UI_H
#define CARNEVIL_UI_H

#include <stddef.h>
#include <stdint.h>

/* ui_open: create the window (scale = whole-factor size, 0 for the default; fullscreen != 0 for
 * a full-screen window), before any run file is created. 0, or -1 with the reason in err (at
 * most errlen bytes): the caller then refuses in that one line. */
int ui_open(int scale, int fullscreen, char *err, size_t errlen);

/* ui_frame: hand the window frame `number` (the card's frame count, vvid_frame_number), w by h
 * pixels of 0x00RRGGBB (as voodoo_screen fills them). Called from the machine thread (the
 * card's picture) or the render thread (an ENHANCED or GPU frame); it copies the pixels under
 * the lock and returns, so the caller's buffer may change again at once. The window keeps its
 * frames in order: a frame older than the one it holds is dropped (a renderer switch, when the
 * machine's picture and the render thread's queued frames overlap), and so is every frame
 * handed while Esc-paused, so the picture under the menu is the one shown when the pause
 * began. 1 when the frame was taken, 0 when dropped (the caller snapshots only what is shown). */
int ui_frame(const uint32_t *xrgb, int number, int w, int h);

/* ui_loop: on the main thread, pump the window's events and present its latest frame until the
 * machine ends the run or the user asks to quit (the window's close button, or Escape), when it
 * calls the quit function and returns. Returns 0. */
int ui_loop(void);

/* ui_quit_request: fn is called (on the main thread, from ui_loop) when the user asks to quit;
 * the caller ends the run the way a signal does. NULL forgets it. */
void ui_quit_request(void (*fn)(void));

/* ui_paused: non-zero while the window is in the Esc-paused state (the UI thread has released the
 * mouse). The machine thread reads it through an atomic to freeze virtual time at a frame
 * boundary (a real pause: enemies stop). 0 in a no-window build. */
int ui_paused(void);

/* ui_render_tick: once a frame on the machine thread, with the game time (virtual ns) and the
 * card's visible size: the CARNEVIL_RENDER_SCRIPT entries due by then asked for (window.c), and
 * the size gpunative's scale is fitted to. Nothing in a no-window build. */
void ui_render_tick(uint64_t game_ns, uint32_t vw, uint32_t vh);

/* ui_cheats: the cheats switched on in the options menu's CHEATS page, as UI_CHEAT_* bits. The
 * UI thread is the only writer (an atomic); the machine thread reads it once per frame and applies
 * them to guest RAM (carnevil.c, apply_cheats). CARNEVIL_CHEATS="health,ammo,reload" sets the
 * starting value. 0 in a no-window build. */
#define UI_CHEAT_HEALTH 0x1u /* health held at its maximum */
#define UI_CHEAT_AMMO   0x2u /* the clip held full */
#define UI_CHEAT_RELOAD 0x4u /* an empty clip refills at once */
unsigned ui_cheats(void);

/* The DCS sound board's output stage (audio.c with SDL2; window_none.c's no-ops without). Audio is
 * optional: every call fails soft, so a caller that cannot open a device runs silent.
 *
 * audio_open: open an S16 output of `channels` interleaved channels at `rate` Hz. 0, or -1 with
 * the reason in err (at most errlen bytes). Without a window build, -1 "built without a window". */
int audio_open(int rate, int channels, char *err, size_t errlen);

/* audio_push: queue `frames` interleaved S16 frames (frames * channels samples). A straight copy
 * into SDL's queue: safe from any thread, never blocks. A no-op when no device is open. */
void audio_push(const int16_t *interleaved, size_t frames);

/* audio_close: close the device and stop the audio subsystem; safe if never opened. */
void audio_close(void);

#endif
