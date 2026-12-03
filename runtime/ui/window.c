/* window.c: the on-screen window with SDL2 (ui.h; built only with WINDOW=1, HAVE_WINDOW).
 *
 * With audio.c and the GPU backend (gpu/), the only code that includes an SDL header
 * (test_window.py, test_no_sdl_outside_ui).
 * SDL wants the window, the renderer and the event pump on the program's first thread, so
 * ui_open, ui_loop and ui_frame divide the work by thread:
 *   - ui_open and ui_loop run on the main thread and own every SDL call;
 *   - ui_frame runs on the machine thread (the card's picture) or on the render thread (the
 *     ENHANCED renderer's, runtime/hw/vdraw.h) and only copies the frame's pixels into one
 *     shared buffer under a lock, which ui_loop reads to upload a texture and present it.
 * The picture is shown nearest-neighbour, scaled by a whole factor into a 4:3 rectangle centred
 * on black, as an arcade monitor shows it; SDL's own vsync is left off, since pace.c sets the
 * speed. SDL's signal handlers are turned off (SDL_HINT_NO_SIGNAL_HANDLERS): carnevil.c owns
 * the signals, and the window's close button (and macOS Cmd-Q) come through as SDL_QUIT events,
 * not signals (the close button also as the window's SDL_WINDOWEVENT_CLOSE, the only event it
 * sends once the GPU backend's GL window exists). Escape does NOT quit -- it toggles a paused state that releases the mouse grab and
 * freezes the simulation (the machine thread waits on ui_paused()).
 *
 * The mouse is an absolute light gun: a move maps the window pixel inside the 4:3 picture to the
 * P1 gun ADC (gun_set_aim), the left button fires, the right button reloads off-screen; a green
 * reticle is drawn at the aim. The keyboard inserts coins ('5' / KP5) and 1-player Start (Enter /
 * KP-Enter / '1') by pulsing the IOASIC PORT1 switches active-low (ioasic_live_clear_port1). All
 * input runs on this (UI) thread and reaches the machine thread only through atomics.
 *
 * CARNEVIL_WINDOW_HIDDEN=1 (test-only): the window is made with SDL_WINDOW_HIDDEN, and on macOS
 * the program runs as a background app (SDL_HINT_MAC_BACKGROUND_APP: no Dock icon, never
 * activated), so a test on the platform's own video driver (the GPU backend needs a real GL
 * context) never shows anything on the user's screen. Belt and braces, since a platform may
 * order a hidden window front on its own: the window is also placed far off every screen and
 * made fully transparent, the mouse is never grabbed nor the cursor hidden, fullscreen (flag or
 * menu) is ignored, and once a loop the window's flags are checked: if SDL ever reports it
 * shown, one line says so on stderr ("CARNEVIL_WINDOW_HIDDEN: the window was shown", which the
 * tests fail on) and it is hidden again. The renderer, the GL context, the render thread and
 * the frame read-back work exactly as for a visible window.
 */
#include "ui.h"

#include "../hw/hw.h" /* gun_set_aim (no SDL here, so test_no_sdl_outside_ui holds) */
#include "dither_filter.h"
#include "gpu/gpu.h"

/* The window's keyboard drives coins/Start through this (runtime/loader/dev_ioasic.c),
 * thread-safely (atomic). Forward-declared rather than pulling loader.h into the UI layer. */
void ioasic_live_clear_port1(unsigned short mask);
#define KB_COIN1  0x0001u /* PORT1 COIN1, active-low (same bits the scripted inject uses) */
#define KB_START1 0x0004u /* PORT1 START1 */

#include <SDL.h>

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The default window is a whole multiple of this 4:3 box; --scale sets the multiple. */
#define BASE_W 512
#define BASE_H 384
#define DEFAULT_SCALE 2

static struct {
    SDL_Window *win;
    SDL_Renderer *ren;
    SDL_Texture *tex;
    int tex_w, tex_h;
    SDL_mutex *lock;
    uint32_t *buf; /* the latest frame, 0x00RRGGBB, buf_w by buf_h */
    int buf_w, buf_h;
    int have_frame;
    int number;                /* the frame number buf holds (ui.h: older frames are dropped) */
    unsigned frame_seq;        /* ui_frame counts the frames it hands over (under the lock) */
    uint32_t *copy, *filtered; /* present()'s copy of buf and its dither-filtered version */
    int copy_n;                /* pixels both hold */
    unsigned shown_seq;        /* the frame_seq present() last uploaded (UI thread) */
    int shown_dither;          /* the filter setting that upload used */
    void (*quit_fn)(void);
    int quit_sent;
    SDL_GameController *pad; /* optional DualShock-style controller, opened on connect */
} w;

/* UI-thread-only overlay state. present(), the gun/event handlers and ui_loop all run on the main
 * thread, so plain variables -- no atomics -- are race-free here; the machine thread never touches
 * these (the gun's screen position still reaches it only through gun_set_aim's atomic, and PORT1
 * only through ioasic_live_clear_port1's atomic). The reticle is drawn at the last on-picture mouse
 * position as a fraction of the picture rectangle, so it tracks the cursor exactly. */
static double aim_fx = 0.5, aim_fy = 0.5; /* mouse position within the picture rect, 0..1 */
static int aim_visible = 1;               /* draw the reticle (on-picture, not reloading, not paused) */
/* Esc toggles paused: release the mouse grab + show the cursor (UI thread), AND freeze the sim --
 * the machine thread reads this through ui_paused() and waits at its frame hook, so it is atomic.
 * Only the UI thread writes it (sole writer), the machine thread only reads. */
static _Atomic int paused;

/* Options (Esc menu), UI-thread only, in memory (no config file yet). -1 = resolve from env on
 * first use. */
static int free_play = -1;     /* FREE PLAY: auto-insert credits at the input layer */
static int autofire = -1;      /* AUTO-FIRE: holding fire keeps shooting (default ON) */
static int fire_rate = 4;      /* FIRE RATE 1..10 -> ~4..10 shots/s; 4 = 6/s, a fast trigger finger */
static int xhair_style;        /* CROSSHAIR: 0 white, 1 green, 2 red, 3 off */
static int pad_speed = 5;      /* PAD AIM SPEED 1..10 (5 = the original 0.011/tick) */
static int menu_open, menu_sel;
static int menu_page;          /* 0 = the options, 1 = the CHEATS page */
/* The cheats (UI_CHEAT_* bits, ui.h): written here on the UI thread, read by the machine thread
 * through ui_cheats() once per frame, so atomic. */
static _Atomic unsigned cheats;
static int fire_held;          /* fire is held (mouse left, R2 or Cross): crosshair shows firing */
static int mouse_fire, pad_fire; /* the two sources of fire_held */

static int freeplay_on(void)
{
    if (free_play < 0)
        free_play = getenv("CARNEVIL_FREEPLAY") ? 1 : 0;
    return free_play;
}

static int autofire_on(void)
{
    if (autofire < 0) {
        const char *s = getenv("CARNEVIL_AUTOFIRE");
        autofire = (s && strcmp(s, "0") == 0) ? 0 : 1;
    }
    return autofire;
}

int ui_paused(void)
{
    return atomic_load_explicit(&paused, memory_order_acquire);
}

unsigned ui_cheats(void)
{
    return atomic_load_explicit(&cheats, memory_order_relaxed);
}

/* CARNEVIL_CHEATS="health,ammo,reload" (any of them, comma-separated): the cheats a session starts
 * with. Read once, in ui_open, before the machine thread runs. */
static void cheats_from_env(void)
{
    const char *s = getenv("CARNEVIL_CHEATS");
    unsigned c = 0;
    if (s) {
        if (strstr(s, "health"))
            c |= UI_CHEAT_HEALTH;
        if (strstr(s, "ammo"))
            c |= UI_CHEAT_AMMO;
        if (strstr(s, "reload"))
            c |= UI_CHEAT_RELOAD;
    }
    atomic_store_explicit(&cheats, c, memory_order_relaxed);
}

/* Grab/confine the mouse to the window and hide the OS cursor. The light gun needs the true
 * pointer position, so this is ABSOLUTE mode -- never SDL_SetRelativeMouseMode (that is mouselook).
 * Releasing (on pause) ungrabs and shows the cursor so the user can reach other apps. UI thread
 * only; CARNEVIL_GUN_SHOWCURSOR keeps the OS cursor visible for debugging. */
static int win_hidden; /* CARNEVIL_WINDOW_HIDDEN=1 (set in ui_open, before any thread) */

static void set_mouse_grab(int on)
{
    if (!w.win || win_hidden) /* hidden: the user's mouse and cursor are never touched */
        return;
    SDL_SetWindowMouseGrab(w.win, on ? SDL_TRUE : SDL_FALSE);
    if (getenv("CARNEVIL_GUN_SHOWCURSOR"))
        SDL_ShowCursor(SDL_ENABLE);
    else
        SDL_ShowCursor(on ? SDL_DISABLE : SDL_ENABLE);
}

static int render(void);
static int texfilter(void);
static int texup(void);
static int bdup(void);
static void gpu_start(void);

int ui_open(int scale, int fullscreen, char *err, size_t errlen)
{
    int pixels, hidden, pos;
    Uint32 flags;
    (void)render(); /* CARNEVIL_RENDER: the renderer the machine starts with */
    (void)texfilter(); /* CARNEVIL_TEXTURE_FILTER: the renderers' texture filter */
    (void)texup();     /* CARNEVIL_TEXTURE_UPSCALE and CARNEVIL_BACKDROP_UPSCALE */
    (void)bdup();
    /* carnevil.c owns the signals (its handlers end the run cleanly); the window's own quit is the
     * close button / Cmd-Q (SDL_QUIT). Escape is a pause toggle, not a quit. Nearest-neighbour. */
    cheats_from_env();
    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "0");
    hidden = getenv("CARNEVIL_WINDOW_HIDDEN") && strcmp(getenv("CARNEVIL_WINDOW_HIDDEN"), "1") == 0;
    win_hidden = hidden;
    if (hidden) /* macOS: no Dock icon and no activation either (before SDL_Init) */
        SDL_SetHint(SDL_HINT_MAC_BACKGROUND_APP, "1");
    if (SDL_Init(SDL_INIT_VIDEO) != 0) {
        snprintf(err, errlen, "--window: cannot start SDL video (%s)", SDL_GetError());
        return -1;
    }
    /* A game controller (DualShock 4 etc.) is an optional bonus input -- the mouse stays the
     * primary light gun -- so a failure to start the subsystem or match a mapping never stops the
     * window opening. The HIDAPI PS4 driver gives the DS4 its full button set incl. the PS button. */
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS4, "1");
    SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER);
    if (scale <= 0)
        scale = DEFAULT_SCALE;
    flags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI;
    /* hidden (tests): never shown, never fullscreen, and placed far off every screen and fully
     * transparent too, so even a platform that orders it front shows nothing */
    if (hidden)
        flags |= SDL_WINDOW_HIDDEN | SDL_WINDOW_SKIP_TASKBAR;
    else if (fullscreen)
        flags |= SDL_WINDOW_FULLSCREEN_DESKTOP;
    pos = hidden ? -30000 : (int)SDL_WINDOWPOS_CENTERED;
    w.win = SDL_CreateWindow("CarnEvil Retraumatised", pos, pos, BASE_W * scale, BASE_H * scale, flags);
    if (!w.win) {
        snprintf(err, errlen, "--window: cannot create the window (%s)", SDL_GetError());
        SDL_Quit();
        return -1;
    }
    if (hidden)
        (void)SDL_SetWindowOpacity(w.win, 0.0f);
    w.ren = SDL_CreateRenderer(w.win, -1, SDL_RENDERER_ACCELERATED);
    if (!w.ren)
        w.ren = SDL_CreateRenderer(w.win, -1, 0); /* software, where there is no accelerator */
    if (!w.ren) {
        snprintf(err, errlen, "--window: cannot create the renderer (%s)", SDL_GetError());
        SDL_DestroyWindow(w.win);
        SDL_Quit();
        return -1;
    }
    w.lock = SDL_CreateMutex();
    if (!w.lock) {
        snprintf(err, errlen, "--window: cannot create the lock (%s)", SDL_GetError());
        SDL_DestroyRenderer(w.ren);
        SDL_DestroyWindow(w.win);
        SDL_Quit();
        return -1;
    }
    pixels = BASE_W * scale * BASE_H * scale; /* a hint only; the real size comes with the frame */
    (void)pixels;
    /* Take control of the mouse -- grab it to the window and hide the OS cursor (set
     * CARNEVIL_GUN_SHOWCURSOR=1 to keep the cursor visible). Esc releases this; focus-gain re-takes
     * it (see ui_loop). The mouse's absolute motion drives the aim, and we draw our own reticle. */
    set_mouse_grab(1);
    SDL_SetRenderDrawColor(w.ren, 0, 0, 0, 255);
    SDL_RenderClear(w.ren);
    SDL_RenderPresent(w.ren);
    gpu_start();
    return 0;
}

void ui_quit_request(void (*fn)(void))
{
    w.quit_fn = fn;
}

/* Frames are kept in order and frozen by the pause (ui.h): the paused flag is read under the
 * lock, and toggle_pause takes its "before" snapshot under the lock after setting it, so no
 * frame lands between that snapshot and the pause. */
int ui_frame(const uint32_t *xrgb, int number, int width, int height)
{
    size_t n;
    int took = 0;
    if (width <= 0 || height <= 0)
        return 0;
    n = (size_t)width * (size_t)height;
    SDL_LockMutex(w.lock);
    if (atomic_load_explicit(&paused, memory_order_acquire) ||
        (w.have_frame && number < w.number)) {
        SDL_UnlockMutex(w.lock);
        return 0;
    }
    if (w.buf_w != width || w.buf_h != height || !w.buf) {
        uint32_t *p = realloc(w.buf, n * sizeof *p);
        if (p) {
            w.buf = p;
            w.buf_w = width;
            w.buf_h = height;
        }
    }
    if (w.buf && w.buf_w == width && w.buf_h == height) {
        memcpy(w.buf, xrgb, n * sizeof *w.buf);
        w.have_frame = 1;
        w.number = number;
        w.frame_seq++;
        took = 1;
    }
    SDL_UnlockMutex(w.lock);
    return took;
}

/* CARNEVIL_SNAP_DIR (a test's tool, with carnevil.c's snapshots): around the K-th Esc pause,
 * DIR/pause-K-before.ppm is the frame the window holds as the pause begins, pause-K-held.ppm
 * the one it holds as the pause ends (the picture under the menu), and pause-K-after.ppm the
 * first new frame it shows after the resume. UI thread. */
static int pause_k;              /* the pauses so far */
static int pause_after;          /* the "after" snapshot is still due */
static unsigned pause_after_seq; /* the frame_seq at the resume */

static void pause_snap(const char *tag, const uint32_t *px, int pw, int ph)
{
    const char *dir = getenv("CARNEVIL_SNAP_DIR");
    char path[1024];
    FILE *fp;
    if (!dir || !px || pw <= 0 || ph <= 0)
        return;
    snprintf(path, sizeof path, "%s/pause-%d-%s.ppm", dir, pause_k, tag);
    fp = fopen(path, "wb");
    if (!fp)
        return;
    fprintf(fp, "P6\n%d %d\n255\n", pw, ph);
    for (size_t i = 0; i < (size_t)pw * (size_t)ph; i++) {
        uint8_t rgb[3] = {(uint8_t)(px[i] >> 16), (uint8_t)(px[i] >> 8), (uint8_t)px[i]};
        fwrite(rgb, 1, 3, fp);
    }
    fclose(fp);
}

/* The frame the window holds, snapshotted (copied under the lock, written outside it). */
static void pause_snap_held(const char *tag)
{
    uint32_t *copy = NULL;
    int pw = 0, ph = 0;
    if (!getenv("CARNEVIL_SNAP_DIR"))
        return;
    SDL_LockMutex(w.lock);
    if (w.have_frame && w.buf) {
        copy = malloc((size_t)w.buf_w * (size_t)w.buf_h * sizeof *copy);
        if (copy) {
            memcpy(copy, w.buf, (size_t)w.buf_w * (size_t)w.buf_h * sizeof *copy);
            pw = w.buf_w;
            ph = w.buf_h;
        }
    }
    SDL_UnlockMutex(w.lock);
    pause_snap(tag, copy, pw, ph);
    free(copy);
}

/* Our own gun reticle, drawn over the picture every frame at the mouse/aim position -- the game's
 * own in-level reticle is rarely on screen, so without this the user never sees a crosshair. Mapped
 * into the same 4:3 picture rect present() draws the frame into, so it sits where the gun aims.
 * Hidden when the aim is off the picture (letterbox / reload) or while paused. */
static int gun_trig; /* forward: the trigger state, so the crosshair can flash on fire */

/* The crosshair is a small pixel-art sight drawn in the game's own pixels, like the sight a home
 * light-gun port draws: a solid plus one game pixel thick, a one-pixel black outline so it reads on
 * any background, and the outline's dark pixel in the middle marking the exact aim point. A
 * game pixel is the picture's own scale (dst->h / 256 window pixels), so the sight is as crisp and
 * blocky as the rest of the picture. RETICLE[] is the colour mask, 7 x 7 game pixels; the outline
 * is every pixel next to the mask (8-neighbourhood) that is not in it. */
#define RETICLE_N 7
static const char *const RETICLE[RETICLE_N] = {
    "...X...",
    "...X...",
    "...X...",
    "XXX.XXX",
    "...X...",
    "...X...",
    "...X...",
};

static int reticle_on(int x, int y)
{
    return x >= 0 && y >= 0 && x < RETICLE_N && y < RETICLE_N && RETICLE[y][x] == 'X';
}

static void draw_reticle(const SDL_Rect *dst)
{
    static const Uint8 IDLE[3][3] = {{255, 255, 255}, {60, 255, 90}, {255, 50, 50}};
    SDL_Rect cells[(RETICLE_N + 2) * (RETICLE_N + 2)];
    int cx, cy, u, x0, y0, n, pass;
    Uint8 ir, ig, ib, fr, fg, fb;
    if (!aim_visible || paused || xhair_style == 3)
        return;
    ir = IDLE[xhair_style][0];
    ig = IDLE[xhair_style][1];
    ib = IDLE[xhair_style][2];
    if (xhair_style == 2) { fr = 255; fg = 230; fb = 40; } /* red idle -> yellow when firing */
    else                  { fr = 255; fg = 70;  fb = 40; } /* else hot red-orange */
    cx = dst->x + (int)(aim_fx * dst->w + 0.5);
    cy = dst->y + (int)(aim_fy * dst->h + 0.5);
    u = dst->h / 256; /* one game pixel */
    if (u < 2)
        u = 2;
    /* the sight's centre pixel sits on the aim point */
    x0 = cx - (RETICLE_N / 2) * u - u / 2;
    y0 = cy - (RETICLE_N / 2) * u - u / 2;
    SDL_SetRenderDrawBlendMode(w.ren, SDL_BLENDMODE_BLEND);
    for (pass = 0; pass < 2; pass++) {
        n = 0;
        for (int y = -1; y <= RETICLE_N; y++)
            for (int x = -1; x <= RETICLE_N; x++) {
                int in = reticle_on(x, y), edge = 0;
                if (pass == 0 && !in)
                    for (int dy = -1; dy <= 1 && !edge; dy++)
                        for (int dx = -1; dx <= 1 && !edge; dx++)
                            edge = reticle_on(x + dx, y + dy);
                if (pass == 0 ? edge : in) {
                    cells[n].x = x0 + x * u;
                    cells[n].y = y0 + y * u;
                    cells[n].w = u;
                    cells[n].h = u;
                    n++;
                }
            }
        if (pass == 0)
            SDL_SetRenderDrawColor(w.ren, 0, 0, 0, 230);
        else if (fire_held) /* firing while held -- not strobing with the auto-fire phase */
            SDL_SetRenderDrawColor(w.ren, fr, fg, fb, 255);
        else
            SDL_SetRenderDrawColor(w.ren, ir, ig, ib, 255);
        SDL_RenderFillRects(w.ren, cells, n);
    }
}

/* A minimal "paused" glyph (two bars, top-left) while Esc has released the mouse. No font here, so
 * it is drawn with filled rectangles. UI thread, renderer/output pixels. */
static void draw_pause_hint(void)
{
    int ow = 0, oh = 0, bw, bh, x, y, gap;
    SDL_Rect a, b;
    SDL_GetRendererOutputSize(w.ren, &ow, &oh);
    bw = ow / 80;
    if (bw < 4)
        bw = 4;
    bh = bw * 4;
    gap = bw;
    x = bw * 3;
    y = bw * 3;
    SDL_SetRenderDrawBlendMode(w.ren, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(w.ren, 255, 255, 255, 200);
    a.x = x;            a.y = y; a.w = bw; a.h = bh;
    b.x = x + bw + gap; b.y = y; b.w = bw; b.h = bh;
    SDL_RenderFillRect(w.ren, &a);
    SDL_RenderFillRect(w.ren, &b);
}

/* --- a tiny self-contained 5x7 bitmap font (no SDL_ttf dependency) ---------------------------
 * Each glyph is 7 rows of 5 bits, bit 4 the leftmost column. Covers A-Z, 0-9, space and
 * : - < > / . %; anything else draws as a blank. */
static const unsigned char FONT_AZ[26][7] = {
    {0x0E,0x11,0x11,0x1F,0x11,0x11,0x11}, {0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E},
    {0x0E,0x11,0x10,0x10,0x10,0x11,0x0E}, {0x1E,0x11,0x11,0x11,0x11,0x11,0x1E},
    {0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F}, {0x1F,0x10,0x10,0x1E,0x10,0x10,0x10},
    {0x0E,0x11,0x10,0x17,0x11,0x11,0x0F}, {0x11,0x11,0x11,0x1F,0x11,0x11,0x11},
    {0x0E,0x04,0x04,0x04,0x04,0x04,0x0E}, {0x07,0x02,0x02,0x02,0x02,0x12,0x0C},
    {0x11,0x12,0x14,0x18,0x14,0x12,0x11}, {0x10,0x10,0x10,0x10,0x10,0x10,0x1F},
    {0x11,0x1B,0x15,0x15,0x11,0x11,0x11}, {0x11,0x11,0x19,0x15,0x13,0x11,0x11},
    {0x0E,0x11,0x11,0x11,0x11,0x11,0x0E}, {0x1E,0x11,0x11,0x1E,0x10,0x10,0x10},
    {0x0E,0x11,0x11,0x11,0x15,0x12,0x0D}, {0x1E,0x11,0x11,0x1E,0x14,0x12,0x11},
    {0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E}, {0x1F,0x04,0x04,0x04,0x04,0x04,0x04},
    {0x11,0x11,0x11,0x11,0x11,0x11,0x0E}, {0x11,0x11,0x11,0x11,0x11,0x0A,0x04},
    {0x11,0x11,0x11,0x15,0x15,0x15,0x0A}, {0x11,0x11,0x0A,0x04,0x0A,0x11,0x11},
    {0x11,0x11,0x11,0x0A,0x04,0x04,0x04}, {0x1F,0x01,0x02,0x04,0x08,0x10,0x1F},
};
static const unsigned char FONT_09[10][7] = {
    {0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}, {0x04,0x0C,0x04,0x04,0x04,0x04,0x0E},
    {0x0E,0x11,0x01,0x02,0x04,0x08,0x1F}, {0x1F,0x02,0x04,0x02,0x01,0x11,0x0E},
    {0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}, {0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E},
    {0x06,0x08,0x10,0x1E,0x11,0x11,0x0E}, {0x1F,0x01,0x02,0x04,0x08,0x08,0x08},
    {0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E}, {0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C},
};

static const unsigned char *glyph(char ch)
{
    static const unsigned char COLON[7] = {0x00,0x0C,0x0C,0x00,0x0C,0x0C,0x00};
    static const unsigned char DASH[7]  = {0x00,0x00,0x00,0x1F,0x00,0x00,0x00};
    static const unsigned char LT[7]    = {0x02,0x04,0x08,0x10,0x08,0x04,0x02};
    static const unsigned char GT[7]    = {0x08,0x04,0x02,0x01,0x02,0x04,0x08};
    static const unsigned char SLASH[7] = {0x00,0x01,0x02,0x04,0x08,0x10,0x00};
    static const unsigned char DOT[7]   = {0x00,0x00,0x00,0x00,0x00,0x0C,0x0C};
    static const unsigned char PCT[7]   = {0x18,0x19,0x02,0x04,0x08,0x13,0x03};
    if (ch >= 'a' && ch <= 'z')
        ch = (char)(ch - 'a' + 'A');
    if (ch >= 'A' && ch <= 'Z')
        return FONT_AZ[ch - 'A'];
    if (ch >= '0' && ch <= '9')
        return FONT_09[ch - '0'];
    switch (ch) {
    case ':': return COLON;
    case '-': return DASH;
    case '<': return LT;
    case '>': return GT;
    case '/': return SLASH;
    case '.': return DOT;
    case '%': return PCT;
    default:  return NULL; /* space and anything unknown: blank */
    }
}

/* Draw str at (x, y), each font pixel an s x s block, in the current draw colour. */
static void draw_text(int x, int y, int s, const char *str)
{
    for (; *str; str++, x += 6 * s) {
        const unsigned char *g = glyph(*str);
        int row, col;
        if (!g)
            continue;
        for (row = 0; row < 7; row++)
            for (col = 0; col < 5; col++)
                if (g[row] & (0x10 >> col)) {
                    SDL_Rect px = {x + col * s, y + row * s, s, s};
                    SDL_RenderFillRect(w.ren, &px);
                }
    }
}

static int text_w(const char *str, int s)
{
    int n = (int)strlen(str);
    return n ? n * 6 * s - s : 0;
}

/* --- the Esc options menu ------------------------------------------------------------------ */
enum { MI_RESUME, MI_FREEPLAY, MI_AUTOFIRE, MI_RATE, MI_XHAIR, MI_PADSPEED, MI_CHEATS,
       MI_DITHER, MI_SCALING, MI_TEXFILTER, MI_TEXUPSCALE, MI_BDUPSCALE, MI_RENDER,
       MI_FULLSCREEN, MI_QUIT, MI_COUNT };

/* RENDERER (display only): ACCURATE shows the card's own 16-bit, dithered frame; 2X and 4X the
 * ENHANCED shadow renderer's (runtime/hw/voodoo_hd.c), drawn at that many samples a pixel each
 * way in 24-bit colour with no dither, on the render thread; GPU 2X, GPU 4X and GPU NATIVE the
 * GPU backend's (gpu/gpu.h), the same pictures drawn by OpenGL on the render thread.
 * CARNEVIL_RENDER=accurate|2x|4x|gpu2x|gpu4x|gpunative sets the start (default accurate). The
 * GPU values send the draw events down the queue to the GPU backend, opened (gpu_ready below)
 * when a GPU mode is first asked for, at the start or from the menu, on this (main) thread;
 * where it cannot start it says so in one line and the window shows the accurate picture.
 * CARNEVIL_GPU_NULL=1 asks for the null backend instead, which consumes and discards the
 * batches. GPU NATIVE follows the window: its scale is the largest from 1 to 8 whose frame (the
 * card's visible size times the scale) fits the window's pixels (its drawable, so a HiDPI
 * window's own pixels), asked for again whenever that changes. The menu steps through all six,
 * or the first three once the GPU backend could not start or has failed (gpu_failed: a late
 * failure on the render thread), and always shows the mode in force: a GPU mode the backend
 * fell back from shows as ACCURATE. The machine takes a change at its next frame. render_mode
 * is UI thread only.
 *
 * CARNEVIL_RENDER_SCRIPT=mode@seconds[,mode@seconds...] (a test's and a measurement's tool):
 * each mode, one of the CARNEVIL_RENDER values, is asked for at that many seconds of game time
 * (the virtual clock), as a menu change asks for it; the machine thread applies the entries at
 * its frames (ui_render_tick), so the switch lands at the same frame in every run, and the menu
 * shows the mode from then on. The GPU backend is opened at the start when any entry (or
 * CARNEVIL_RENDER) is a GPU mode. */
#define RENDER_MENU 3
#define RENDER_NATIVE 5
#define RENDER_COUNT 6
#define NATIVE_MAX 8
static const char *const RENDER_NAMES[RENDER_COUNT] = {"ACCURATE", "2X",    "4X",
                                                       "GPU2X",    "GPU4X", "GPUNATIVE"};
static const char *const RENDER_LABELS[RENDER_COUNT] = {"ACCURATE", "2X",     "4X",
                                                        "GPU 2X",   "GPU 4X", "GPU NATIVE"};
static const int RENDER_SCALE[RENDER_COUNT] = {0, 2, 4, 2, 4, 1};
static int render_mode = -1;
static _Atomic int native_scale = 1;  /* gpunative's scale (written by the UI thread) */
static _Atomic unsigned card_size;    /* the card's visible size, w << 16 | h (machine thread) */
#define SCRIPT_MAX 16
static struct { int mode; uint64_t at_ns; } rscript[SCRIPT_MAX];
static int rscript_n;                 /* parsed in ui_open, before the machine thread starts */
static int rscript_next;              /* the next entry to apply (machine thread) */
static _Atomic int rscript_applied = -1; /* the mode the script last asked for, for the menu */
static _Atomic int gpu_unavailable;   /* the backend could not open (written by the UI thread,
                                       * read by the machine thread's ui_render_tick) */

/* The GPU modes cannot be had: the backend could not open, or gave up on the render thread. */
static int gpu_lost(void)
{
    return atomic_load_explicit(&gpu_unavailable, memory_order_relaxed) || gpu_failed();
}

static int mode_scale(int mode)
{
    return mode == RENDER_NATIVE ? atomic_load_explicit(&native_scale, memory_order_relaxed)
                                 : RENDER_SCALE[mode];
}

static void request_mode(int mode)
{
    voodoo_render_request(mode >= RENDER_MENU, mode_scale(mode));
}

static void render_request(void)
{
    request_mode(render_mode);
}

static int render_name(const char *s, size_t n)
{
    for (int i = 0; i < RENDER_COUNT; i++)
        if (strlen(RENDER_NAMES[i]) == n && SDL_strncasecmp(s, RENDER_NAMES[i], n) == 0)
            return i;
    return -1;
}

static void render_script_parse(void)
{
    const char *s = getenv("CARNEVIL_RENDER_SCRIPT");
    while (s && *s && rscript_n < SCRIPT_MAX) {
        const char *at = strchr(s, '@'), *end = strchr(s, ',');
        char *num_end = NULL;
        double sec = -1.0;
        int mode = at && (!end || at < end) ? render_name(s, (size_t)(at - s)) : -1;
        if (mode >= 0)
            sec = strtod(at + 1, &num_end);
        if (mode < 0 || num_end == at + 1 || (*num_end && *num_end != ',') || !(sec >= 0.0) ||
            sec > 1e9) {
            fprintf(stderr, "carnevil: CARNEVIL_RENDER_SCRIPT: cannot read \"%s\"; the script "
                            "stops there\n", s);
            return;
        }
        rscript[rscript_n].mode = mode;
        rscript[rscript_n].at_ns = (uint64_t)(sec * 1e9);
        rscript_n++;
        s = end ? end + 1 : NULL;
    }
}

static int render(void)
{
    if (render_mode < 0) {
        const char *s = getenv("CARNEVIL_RENDER");
        render_mode = 0;
        for (int i = 0; s && i < RENDER_COUNT; i++)
            if (SDL_strcasecmp(s, RENDER_NAMES[i]) == 0)
                render_mode = i;
        render_script_parse();
        render_request();
    }
    return render_mode;
}

void ui_render_tick(uint64_t game_ns, uint32_t vw, uint32_t vh)
{
    atomic_store_explicit(&card_size, (unsigned)(vw & 0xFFFFu) << 16 | (vh & 0xFFFFu),
                          memory_order_relaxed);
    while (rscript_next < rscript_n && rscript[rscript_next].at_ns <= game_ns) {
        int mode = rscript[rscript_next++].mode;
        if (mode >= RENDER_MENU && gpu_lost())
            mode = 0; /* as gpu_ready falls back */
        request_mode(mode);
        atomic_store_explicit(&rscript_applied, mode, memory_order_relaxed);
    }
}

/* Once a loop (UI thread): the script's last mode shown by the menu, a GPU mode the backend
 * gave up on (gpu_failed; it has asked the machine for the accurate picture) shown as ACCURATE,
 * and gpunative's scale kept to the window: the largest from 1 to NATIVE_MAX whose frame fits
 * the drawable, asked for again when it changes while gpunative is the mode. */
static void render_follow(void)
{
    int m = atomic_exchange_explicit(&rscript_applied, -1, memory_order_relaxed), ow = 0, oh = 0;
    unsigned size = atomic_load_explicit(&card_size, memory_order_relaxed);
    int vw = (int)(size >> 16), vh = (int)(size & 0xFFFFu), s = 1;
    if (m >= 0)
        render_mode = m;
    if (render() >= RENDER_MENU && gpu_failed())
        render_mode = 0; /* what the machine shows now */
    if (!vw || !vh || SDL_GetRendererOutputSize(w.ren, &ow, &oh) != 0)
        return;
    while (s < NATIVE_MAX && vw * (s + 1) <= ow && vh * (s + 1) <= oh)
        s++;
    if (s == atomic_load_explicit(&native_scale, memory_order_relaxed))
        return;
    atomic_store_explicit(&native_scale, s, memory_order_relaxed);
    if (render() == RENDER_NATIVE)
        render_request();
}

/* Main thread: GPU mode `mode` can be shown. The backend (gpu/gpu.h: its hidden window and GL
 * context, released for the render thread) is opened the first time, whether the render thread
 * runs yet or not (gpu_open publishes the open to it); if it cannot be, one line says why, the
 * GPU modes are given up (gpu_lost) and 0 says the accurate picture is to be shown (design
 * decision 6). With CARNEVIL_GPU_NULL=1 nothing is opened: the batches still go down the queue
 * and are consumed and ignored (the null backend, ruling R4), and the accurate picture is
 * shown. */
static int gpu_ready(int mode)
{
    const char *null = getenv("CARNEVIL_GPU_NULL");
    char err[512];
    if (null && strcmp(null, "1") == 0)
        return 1;
    if (gpu_lost())
        return 0;
    if (gpu_open(mode_scale(mode), err, sizeof err) == 0)
        return 1;
    gpu_say_unavailable(err);
    atomic_store_explicit(&gpu_unavailable, 1, memory_order_relaxed);
    return 0;
}

/* ui_open, main thread, once SDL's video runs: a GPU renderer asked for at the start (by
 * CARNEVIL_RENDER or any CARNEVIL_RENDER_SCRIPT entry) opens the backend before the machine
 * thread runs; if it cannot, the run starts on the accurate picture. */
static void gpu_start(void)
{
    int first = render() >= RENDER_MENU ? render() : -1; /* the first GPU mode asked for */
    for (int i = 0; first < 0 && i < rscript_n; i++)
        if (rscript[i].mode >= RENDER_MENU)
            first = rscript[i].mode;
    if (first >= 0 && !gpu_ready(first) && render() >= RENDER_MENU) {
        render_mode = 0;
        render_request();
    }
}

/* The menu's RENDERER step (UI thread): the next or previous mode of the six, or of the three
 * CPU ones once the GPU modes are lost; a GPU mode is shown only if the backend is ready for
 * it, else ACCURATE is, the picture the fallback gives. */
static void render_step(int fwd)
{
    int n = gpu_lost() ? RENDER_MENU : RENDER_COUNT;
    int m = render() < n ? render() : 0;
    m = (m + (fwd ? 1 : n - 1)) % n;
    if (m >= RENDER_MENU && !gpu_ready(m))
        m = 0;
    render_mode = m;
    render_request();
}

/* SCALING (display only): how the frame is stretched into the window's 4:3 picture.
 * SHARP = nearest neighbour; SMOOTH = bilinear (also evens out the non-whole stretch of the
 * 399x256 frame to 4:3, which nearest neighbour shows as uneven pixel widths); CRT = bilinear
 * plus a dark scanline between source rows. CARNEVIL_SCALING=sharp|smooth|crt sets the start
 * (default sharp). UI thread only. */
enum { SCALE_SHARP, SCALE_SMOOTH, SCALE_CRT, SCALE_COUNT };
static const char *const SCALE_NAMES[SCALE_COUNT] = {"SHARP", "SMOOTH", "CRT"};
static int scale_mode = -1;
static int scaling(void)
{
    if (scale_mode < 0) {
        const char *s = getenv("CARNEVIL_SCALING");
        scale_mode = SCALE_SHARP;
        for (int i = 0; s && i < SCALE_COUNT; i++)
            if (SDL_strcasecmp(s, SCALE_NAMES[i]) == 0)
                scale_mode = i;
    }
    return scale_mode;
}

/* DITHER FILTER (display only, dither_filter.c): smooth the Voodoo's ordered dither on the way
 * to the screen. On unless CARNEVIL_DITHER_FILTER=0. UI thread only. */
static int dither_on = -1;
static int dither_filter_on(void)
{
    if (dither_on < 0) {
        const char *s = getenv("CARNEVIL_DITHER_FILTER");
        dither_on = !(s && s[0] == '0');
    }
    return dither_on;
}

/* TEXTURE FILTER (display only, the ENHANCED renderers: 2X, 4X and the GPU modes; the
 * ACCURATE picture and the machine never see it): AUTHENTIC samples every texture as the card
 * does; SMOOTH samples the textures the game point-samples (the HUD's sprites and digits, much
 * of the scenery) bilinearly, key-aware, so their texels no longer show as hard blocks and the
 * chroma-keyed and alpha-tested edges follow the filtered shape instead of the texel staircase
 * (voodoo_texfilter, runtime/hw/voodoo_hd.c). CARNEVIL_TEXTURE_FILTER=authentic|smooth sets the
 * start (default smooth). UI thread only; the renderers take a change at their next triangle. */
static const char *const TEXFILTER_NAMES[2] = {"AUTHENTIC", "SMOOTH"};
static int texfilter_mode = -1;
static int texfilter(void)
{
    if (texfilter_mode < 0) {
        const char *s = getenv("CARNEVIL_TEXTURE_FILTER");
        texfilter_mode = VHD_TEX_SMOOTH;
        if (s && SDL_strcasecmp(s, "authentic") == 0)
            texfilter_mode = VHD_TEX_AUTHENTIC;
        voodoo_texfilter_set(texfilter_mode);
    }
    return texfilter_mode;
}

static void texfilter_set(int smooth)
{
    texfilter_mode = smooth ? VHD_TEX_SMOOTH : VHD_TEX_AUTHENTIC;
    voodoo_texfilter_set(texfilter_mode);
}

/* TEXTURE UPSCALE (display only, the ENHANCED renderers): OFF, or every texture's base level
 * magnified 2 or 4 times by the edge-directed upscaler (runtime/hw/voodoo_upscale.c, modelled
 * on xBR) when it is cached, so a texture magnified on screen keeps sharp, anti-aliased edges
 * instead of blurring its texels (voodoo_texupscale). BACKDROP UPSCALE (the GPU modes): the
 * pixels the game writes straight into the frame buffer (the level backdrops, the movies) drawn
 * through the same rules at the target's resolution instead of as blocks (gpu.c): SHARP, or
 * SMOOTH, which first smooths the art's 16-bit rounding noise by the dither filter's rule and
 * takes only stronger steps as edges. Starts from CARNEVIL_TEXTURE_UPSCALE=off|2x|4x and
 * CARNEVIL_BACKDROP_UPSCALE=off|sharp|smooth (on: sharp; both default off).
 * UI thread only; the renderers take a change at their next triangle or raw-pixel pass. */
static const int TEXUP_N[3] = {0, 2, 4};
static const char *const TEXUP_NAMES[3] = {"OFF", "2X", "4X"};
static const char *const BDUP_NAMES[3] = {"OFF", "SHARP", "SMOOTH"}; /* by VHD_BD_* */
static int texup_mode = -1, bdup_mode = -1;
static int texup(void)
{
    if (texup_mode < 0) {
        const char *s = getenv("CARNEVIL_TEXTURE_UPSCALE");
        texup_mode = 0;
        if (s && SDL_strcasecmp(s, "2x") == 0)
            texup_mode = 1;
        else if (s && SDL_strcasecmp(s, "4x") == 0)
            texup_mode = 2;
        voodoo_texupscale_set(TEXUP_N[texup_mode]);
    }
    return texup_mode;
}

static void texup_set(int mode)
{
    texup_mode = mode;
    voodoo_texupscale_set(TEXUP_N[texup_mode]);
}

static int bdup(void)
{
    if (bdup_mode < 0) {
        const char *s = getenv("CARNEVIL_BACKDROP_UPSCALE");
        bdup_mode = voodoo_backdrop_upscale_parse(s);
        voodoo_backdrop_upscale_set(bdup_mode);
    }
    return bdup_mode;
}

static void bdup_set(int mode)
{
    bdup_mode = mode;
    voodoo_backdrop_upscale_set(bdup_mode);
}

/* The CHEATS page: BACK returns to the options; each other item toggles one UI_CHEAT_* bit. */
enum { CI_BACK, CI_HEALTH, CI_AMMO, CI_RELOAD, CI_COUNT };
static const unsigned CHEAT_BIT[CI_COUNT] = {0, UI_CHEAT_HEALTH, UI_CHEAT_AMMO, UI_CHEAT_RELOAD};

static int menu_count(void)
{
    return menu_page ? CI_COUNT : MI_COUNT;
}
static const char *const XHAIR_NAMES[4] = {"WHITE", "GREEN", "RED", "OFF"};

static int is_fullscreen(void)
{
    return w.win && (SDL_GetWindowFlags(w.win) & SDL_WINDOW_FULLSCREEN) != 0;
}

static void menu_item_text(int i, char *buf, size_t n)
{
    if (menu_page) {
        static const char *const names[CI_COUNT] = {"", "MAX HEALTH", "INFINITE AMMO",
                                                    "AUTO-RELOAD"};
        if (i == CI_BACK)
            snprintf(buf, n, "< BACK");
        else
            snprintf(buf, n, "%s: %s", names[i], (ui_cheats() & CHEAT_BIT[i]) ? "ON" : "OFF");
        return;
    }
    switch (i) {
    case MI_RESUME:     snprintf(buf, n, "RESUME"); break;
    case MI_FREEPLAY:   snprintf(buf, n, "FREE PLAY: %s", freeplay_on() ? "ON" : "OFF"); break;
    case MI_AUTOFIRE:   snprintf(buf, n, "AUTO-FIRE: %s", autofire_on() ? "ON" : "OFF"); break;
    case MI_RATE:       snprintf(buf, n, "FIRE RATE: < %d >", fire_rate); break;
    case MI_XHAIR:      snprintf(buf, n, "CROSSHAIR: < %s >", XHAIR_NAMES[xhair_style]); break;
    case MI_PADSPEED:   snprintf(buf, n, "PAD AIM SPEED: < %d >", pad_speed); break;
    case MI_CHEATS:     snprintf(buf, n, "CHEATS >"); break;
    case MI_DITHER:     snprintf(buf, n, "DITHER FILTER: %s", dither_filter_on() ? "ON" : "OFF"); break;
    case MI_SCALING:    snprintf(buf, n, "SCALING: < %s >", SCALE_NAMES[scaling()]); break;
    case MI_TEXFILTER:  snprintf(buf, n, "TEXTURE FILTER: %s", TEXFILTER_NAMES[texfilter()]); break;
    case MI_TEXUPSCALE: snprintf(buf, n, "TEXTURE UPSCALE: < %s >", TEXUP_NAMES[texup()]); break;
    case MI_BDUPSCALE:  snprintf(buf, n, "BACKDROP UPSCALE: < %s >", BDUP_NAMES[bdup()]); break;
    case MI_RENDER:     snprintf(buf, n, "RENDERER: < %s >", RENDER_LABELS[render()]); break;
    case MI_FULLSCREEN: snprintf(buf, n, "FULLSCREEN: %s", is_fullscreen() ? "ON" : "OFF"); break;
    default:            snprintf(buf, n, "QUIT"); break;
    }
}

/* Dim the frozen picture and draw the centred options panel over it. UI thread. */
static void draw_menu(void)
{
    int ow = 0, oh = 0, s, lh, pw, ph, px, py, i, y;
    char buf[48];
    SDL_Rect full, panel, bar;
    SDL_GetRendererOutputSize(w.ren, &ow, &oh);
    s = oh / 200;
    if (11 * s * (MI_COUNT + 5) > oh) /* the options page must fit the output's height */
        s = oh / (11 * (MI_COUNT + 5));
    if (s < 2)
        s = 2;
    lh = 11 * s;
    pw = 30 * 6 * s;
    ph = lh * (MI_COUNT + 5); /* the options page is the taller; the CHEATS page uses the same box */
    px = (ow - pw) / 2;
    py = (oh - ph) / 2;
    SDL_SetRenderDrawBlendMode(w.ren, SDL_BLENDMODE_BLEND);
    full.x = 0; full.y = 0; full.w = ow; full.h = oh;
    SDL_SetRenderDrawColor(w.ren, 0, 0, 0, 170);
    SDL_RenderFillRect(w.ren, &full);
    panel.x = px; panel.y = py; panel.w = pw; panel.h = ph;
    SDL_SetRenderDrawColor(w.ren, 18, 8, 10, 235);
    SDL_RenderFillRect(w.ren, &panel);
    SDL_SetRenderDrawColor(w.ren, 190, 30, 30, 255);
    SDL_RenderDrawRect(w.ren, &panel);
    /* title */
    SDL_SetRenderDrawColor(w.ren, 255, 90, 40, 255);
    {
        const char *title = menu_page ? "CHEATS" : "CARNEVIL";
        draw_text(px + (pw - text_w(title, 2 * s)) / 2, py + lh / 2, 2 * s, title);
    }
    y = py + lh * 3;
    for (i = 0; i < menu_count(); i++, y += lh) {
        menu_item_text(i, buf, sizeof buf);
        if (i == menu_sel) {
            bar.x = px + s * 3; bar.y = y - s * 2; bar.w = pw - s * 6; bar.h = lh - s;
            SDL_SetRenderDrawColor(w.ren, 170, 25, 25, 220);
            SDL_RenderFillRect(w.ren, &bar);
            SDL_SetRenderDrawColor(w.ren, 255, 255, 255, 255);
        } else {
            SDL_SetRenderDrawColor(w.ren, 190, 185, 180, 255);
        }
        draw_text(px + (pw - text_w(buf, s)) / 2, y, s, buf);
    }
    SDL_SetRenderDrawColor(w.ren, 140, 130, 125, 255);
    draw_text(px + (pw - text_w("ESC / PS: BACK", s)) / 2, py + ph - lh, s, "ESC / PS: BACK");
}

/* CRT scaling: a dark, half-transparent line along the foot of each source row, a third of a
 * row tall (at least one output pixel), over the bilinear picture. Skipped when a source row is
 * under three output pixels tall, where lines would only darken the picture. UI thread. */
static void draw_scanlines(const SDL_Rect *dst, int rows)
{
    SDL_Rect r[512];
    int n = 0, rh;
    if (rows <= 0 || dst->h < rows * 3)
        return;
    rh = dst->h / rows / 3;
    if (rh < 1)
        rh = 1;
    SDL_SetRenderDrawBlendMode(w.ren, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(w.ren, 0, 0, 0, 96);
    for (int i = 0; i < rows; i++) {
        int y1 = dst->y + (int)((long)(i + 1) * dst->h / rows);
        r[n].x = dst->x;
        r[n].y = y1 - rh;
        r[n].w = dst->w;
        r[n].h = rh;
        if (++n == (int)(sizeof r / sizeof r[0])) {
            SDL_RenderFillRects(w.ren, r, n);
            n = 0;
        }
    }
    if (n)
        SDL_RenderFillRects(w.ren, r, n);
    SDL_SetRenderDrawBlendMode(w.ren, SDL_BLENDMODE_NONE);
}

/* Present the latest frame: copy it (under the lock), smooth its dither unless the filter is
 * off (outside the lock, so the machine thread's ui_frame never waits on it), upload it, then
 * draw it nearest-neighbour, whole
 * factor, into the largest 4:3 rectangle that fits the window, centred on black, and overlay our
 * reticle (and a paused hint). */
static void present(void)
{
    int ow = 0, oh = 0, bw, bh, have, unit, fresh;
    SDL_Rect dst;
    SDL_LockMutex(w.lock);
    have = w.have_frame;
    bw = w.buf_w;
    bh = w.buf_h;
    /* only a new frame (or a changed filter setting) is copied, filtered and uploaded; between
     * frames the loop just redraws the texture it has, with the overlays */
    fresh = have && (w.frame_seq != w.shown_seq ||
                     (dither_filter_on() && bw <= 512) != w.shown_dither ||
                     !w.tex || w.tex_w != bw || w.tex_h != bh);
    w.shown_seq = w.frame_seq;
    if (fresh && w.copy_n != bw * bh) {
        uint32_t *c = realloc(w.copy, (size_t)bw * (size_t)bh * sizeof *c);
        uint32_t *f = c ? realloc(w.filtered, (size_t)bw * (size_t)bh * sizeof *f) : NULL;
        if (c)
            w.copy = c;
        if (f)
            w.filtered = f;
        w.copy_n = (c && f) ? bw * bh : 0;
    }
    if (fresh && w.copy_n == bw * bh)
        memcpy(w.copy, w.buf, (size_t)bw * (size_t)bh * sizeof *w.copy);
    SDL_UnlockMutex(w.lock);

    if (fresh && w.copy_n == bw * bh) {
        const uint32_t *pix = w.copy;
        if (pause_after && w.shown_seq != pause_after_seq) { /* the first frame after a resume */
            pause_after = 0;
            pause_snap("after", w.copy, bw, bh);
        }
        /* the ENHANCED frames (wider than any card mode) carry no dither to filter */
        w.shown_dither = dither_filter_on() && bw <= 512;
        if (w.shown_dither) {
            dither_filter(w.copy, w.filtered, bw, bh);
            pix = w.filtered;
        }
        if (!w.tex || w.tex_w != bw || w.tex_h != bh) {
            if (w.tex)
                SDL_DestroyTexture(w.tex);
            w.tex = SDL_CreateTexture(w.ren, SDL_PIXELFORMAT_RGB888, SDL_TEXTUREACCESS_STREAMING,
                                      bw, bh);
            if (w.tex) {
                SDL_SetTextureBlendMode(w.tex, SDL_BLENDMODE_NONE);
                w.tex_w = bw;
                w.tex_h = bh;
            }
        }
        if (w.tex)
            SDL_UpdateTexture(w.tex, NULL, pix, bw * (int)sizeof *pix);
    }

    SDL_SetRenderDrawColor(w.ren, 0, 0, 0, 255);
    SDL_RenderClear(w.ren);
    if (have && w.tex) {
        SDL_GetRendererOutputSize(w.ren, &ow, &oh);
        unit = ow / 4 < oh / 3 ? ow / 4 : oh / 3;
        if (unit < 1)
            unit = 1;
        dst.w = unit * 4;
        dst.h = unit * 3;
        dst.x = (ow - dst.w) / 2;
        dst.y = (oh - dst.h) / 2;
        SDL_SetTextureScaleMode(w.tex, scaling() == SCALE_SHARP ? SDL_ScaleModeNearest
                                                                : SDL_ScaleModeLinear);
        SDL_RenderCopy(w.ren, w.tex, NULL, &dst);
        if (scaling() == SCALE_CRT)
            draw_scanlines(&dst, bh);
        draw_reticle(&dst); /* our own crosshair, over the picture, at the aim position */
    }
    if (menu_open)
        draw_menu();
    else if (paused)
        draw_pause_hint();
    SDL_RenderPresent(w.ren);
}

/* --- the mouse light-gun (exploratory, out-of-milestone -- no oracle) -----------------------
 * The mouse is an absolute (native) light gun. A mouse move maps the window pixel, inside the
 * letterboxed 4:3 picture rectangle (the same rectangle present() draws into), to the P1 gun
 * ADC; a mouse in the black letterbox is off-target. Left button = trigger; right button =
 * off-screen reload (point off the picture, and -- by default -- fire there, the classic
 * light-gun reload). All of this runs on the UI/main thread and writes the gun state through
 * gun_set_aim, which the machine thread reads through an atomic, so there is no data race. */
static int gun_sx = 200, gun_sy = 128; /* last on-picture aim in screen coords (centre to start) */
static int gun_on = 1;                   /* mouse is inside the picture rectangle */
/* gun_trig (left button / pad fire held) is declared above draw_reticle, which flashes on fire */
static int gun_reload;                   /* right button held */
static int reload_fires = -1;            /* -1 unread; 1 = reload also pulls the trigger */
static int flip_y = -1;                  /* -1 unread; CARNEVIL_GUN_FLIP_Y set = invert the gun-Y
                                          * escape hatch (the DEFAULT already flips so the shot
                                          * matches the crosshair; this inverts back to raw) */

/* Combine the aim and the button state and hand it to the gun. The reload forces the aim
 * off-screen; whether it also fires is CARNEVIL_GUN_RELOAD (default "offshot" = fire). */
static void gun_push(void)
{
    int onscreen = gun_on;
    int trigger = gun_trig;
    if (reload_fires < 0) {
        const char *m = getenv("CARNEVIL_GUN_RELOAD");
        reload_fires = (m && strcmp(m, "offscreen") == 0) ? 0 : 1; /* default: off-screen + fire */
    }
    if (gun_reload) {
        onscreen = 0;
        if (reload_fires)
            trigger = 1;
    }
    gun_set_aim(gun_sx, gun_sy, onscreen, trigger);
    aim_visible = onscreen; /* reticle shows only when the aim is on the picture (reload hides it) */
}

/* Map a window-pixel (SDL mouse coordinates, in window points) to the gun aim in GAME SCREEN
 * coordinates (1..400 x 1..256, the 400x256 display). The picture is the largest whole-factor 4:3
 * box centred in the window (BASE_W:BASE_H = 4:3), so the rectangle here matches present()'s; a
 * point outside it is off-target. gun_set_aim turns the screen coord into the raw ADC value the
 * injected calibration expects, so the crosshair tracks the mouse. */
static void gun_aim_from_xy(int mx, int my)
{
    int ww = 0, wh = 0, unit, dw, dh, dx, dy;
    if (flip_y < 0)
        flip_y = getenv("CARNEVIL_GUN_FLIP_Y") ? 1 : 0;
    SDL_GetWindowSize(w.win, &ww, &wh);
    unit = ww / 4 < wh / 3 ? ww / 4 : wh / 3;
    if (unit < 1)
        unit = 1;
    dw = unit * 4;
    dh = unit * 3;
    dx = (ww - dw) / 2;
    dy = (wh - dh) / 2;
    if (mx < dx || mx >= dx + dw || my < dy || my >= dy + dh) {
        gun_on = 0; /* in the black letterbox: the gun points off the picture */
    } else {
        double fx = (double)(mx - dx) / (double)dw;
        double fy = (double)(my - dy) / (double)dh;
        double gfy;
        int sx, sy;
        aim_fx = fx; /* the reticle tracks the true cursor (down = down on screen) -- correct, keep */
        aim_fy = fy;
        /* The gun's screen-Y runs OPPOSITE to the window pixels (the game recovers a Y that counts
         * the other way), so without this flip the shot lands at the mirror-image Y of the
         * crosshair -- mouse down fires up. So by DEFAULT flip the gun Y to agree with the reticle
         * (down = down). CARNEVIL_GUN_FLIP_Y is the escape hatch to invert it back if ever needed. */
        gfy = flip_y ? fy : (1.0 - fy);
        sx = 1 + (int)(fx * 399.0 + 0.5);  /* 1..400 across the game's 400-wide screen */
        sy = 1 + (int)(gfy * 255.0 + 0.5); /* 1..256; flipped so the shot matches the crosshair */
        gun_sx = sx < 1 ? 1 : (sx > 400 ? 400 : sx);
        gun_sy = sy < 1 ? 1 : (sy > 256 ? 256 : sy);
        gun_on = 1;
    }
    gun_push();
}

static void gun_event(const SDL_Event *e)
{
    switch (e->type) {
    case SDL_MOUSEMOTION:
        gun_aim_from_xy(e->motion.x, e->motion.y);
        break;
    case SDL_MOUSEBUTTONDOWN:
    case SDL_MOUSEBUTTONUP: {
        int down = (e->type == SDL_MOUSEBUTTONDOWN);
        if (e->button.button == SDL_BUTTON_LEFT)
            mouse_fire = down; /* fire_step turns the held state into trigger edges (auto-fire) */
        else if (e->button.button == SDL_BUTTON_RIGHT)
            gun_reload = down;
        gun_push();
        break;
    }
    default:
        break;
    }
}

/* Validation without a real mouse (CARNEVIL_GUN_SWEEP): on the UI thread, synthesise SDL mouse
 * events and push them onto the queue so the real gun_event path runs. Under SDL_VIDEODRIVER=dummy
 * this proves a simulated move+click reaches the gun ADC. */
static void gun_sweep_step(void)
{
    static int phase;
    int ww = 0, wh = 0, unit, dw, dh, dx, dy, k;
    const char *menu_test = getenv("CARNEVIL_MENU_TEST");
    SDL_Event ev;
    SDL_GetWindowSize(w.win, &ww, &wh);
    unit = ww / 4 < wh / 3 ? ww / 4 : wh / 3;
    if (unit < 1)
        unit = 1;
    dw = unit * 4;
    dh = unit * 3;
    dx = (ww - dw) / 2;
    dy = (wh - dh) / 2;
    /* Validation of the keyboard coin/Start path (CARNEVIL_KB_TEST): synthesise '5' (coin), then
     * Enter (Start) and '1' (Start alias) keydowns early, so a headless run can confirm the PORT1
     * override reaches the game (a coin counter pulse, ioctl 0x6905) for both Start bindings. Then
     * synthesise Esc twice (pause, then resume) to confirm Esc toggles the pause/mouse-release
     * state and does NOT quit (the run keeps going). Harmless otherwise. */
    if (getenv("CARNEVIL_KB_TEST")) {
        /* Esc at 18 (pause) and 26 (resume) demo the toggle; with CARNEVIL_KB_TEST_HOLDPAUSE a
         * third Esc at 40 pauses and is never released, so a headless SIGINT-while-paused test can
         * confirm the sim stays frozen (guest time stops) yet the signal still exits 0. */
        int esc = (phase == 18 || phase == 26 ||
                   (phase == 40 && getenv("CARNEVIL_KB_TEST_HOLDPAUSE")));
        if (phase == 2 || phase == 10) {
            memset(&ev, 0, sizeof ev);
            ev.type = SDL_KEYDOWN;
            ev.key.keysym.sym = SDLK_5;
            SDL_PushEvent(&ev);
        } else if (phase == 6) {
            memset(&ev, 0, sizeof ev);
            ev.type = SDL_KEYDOWN;
            ev.key.keysym.sym = SDLK_RETURN; /* Enter = Start */
            SDL_PushEvent(&ev);
        } else if (phase == 14) {
            memset(&ev, 0, sizeof ev);
            ev.type = SDL_KEYDOWN;
            ev.key.keysym.sym = SDLK_1; /* '1' = Start alias */
            SDL_PushEvent(&ev);
        } else if (esc) {
            memset(&ev, 0, sizeof ev);
            ev.type = SDL_KEYDOWN;
            ev.key.keysym.sym = SDLK_ESCAPE; /* pause toggle -- must not quit */
            SDL_PushEvent(&ev);
        }
    }
    /* Validation of auto-fire and the Esc menu (CARNEVIL_MENU_TEST), replacing the generic sweep:
     * aim at the centre, HOLD the left button ~1.2 s (auto-fire must produce repeated trigger edges
     * at gun_set_aim -- visible with CARNEVIL_GUN_DEBUG), release; then Esc opens the menu, Down
     * selects FREE PLAY, Enter turns it ON, Esc closes the menu (the run must keep going). Free
     * play then pulses a coin every ~2 s (ioctl 0x6905 lines).
     * CARNEVIL_MENU_TEST=renderer (test_window.py's GPU menu tests) is another script: at 2 s
     * Esc opens the menu, Up three times selects RENDERER, Right three times steps it (four
     * with =renderer4), and Esc closes the menu; each step prints the item as above. */
    if (menu_test && strncmp(menu_test, "renderer", 8) == 0) {
        int rights = strcmp(menu_test, "renderer4") == 0 ? 4 : 3;
        int p = phase - 20, end = 8 + 2 * rights, sym = 0;
        if (p == 0 || p == end)
            sym = SDLK_ESCAPE;
        else if (p == 2 || p == 4 || p == 6)
            sym = SDLK_UP;
        else if (p >= 8 && p < end && p % 2 == 0)
            sym = SDLK_RIGHT;
        if (sym) {
            memset(&ev, 0, sizeof ev);
            ev.type = SDL_KEYDOWN;
            ev.key.keysym.sym = sym;
            SDL_PushEvent(&ev);
        }
        phase++;
        return;
    }
    if (getenv("CARNEVIL_MENU_TEST")) {
        static const struct { int phase, type, sym; } SCRIPT[] = {
            {3, SDL_MOUSEMOTION, 0},      {4, SDL_MOUSEBUTTONDOWN, 0}, {16, SDL_MOUSEBUTTONUP, 0},
            {22, SDL_KEYDOWN, SDLK_ESCAPE}, {24, SDL_KEYDOWN, SDLK_DOWN},
            {26, SDL_KEYDOWN, SDLK_RETURN}, {30, SDL_KEYDOWN, SDLK_ESCAPE},
        };
        size_t i;
        for (i = 0; i < sizeof SCRIPT / sizeof SCRIPT[0]; i++) {
            if (SCRIPT[i].phase != phase)
                continue;
            memset(&ev, 0, sizeof ev);
            ev.type = (Uint32)SCRIPT[i].type;
            if (ev.type == SDL_MOUSEMOTION) {
                ev.motion.x = dx + dw / 2;
                ev.motion.y = dy + dh / 2;
            } else if (ev.type == SDL_KEYDOWN) {
                ev.key.keysym.sym = SCRIPT[i].sym;
            } else {
                ev.button.button = SDL_BUTTON_LEFT;
            }
            SDL_PushEvent(&ev);
        }
        phase++;
        return;
    }
    k = phase % 8;
    memset(&ev, 0, sizeof ev);
    if (k < 5) { /* sweep the aim across the picture: left, centre, right, up-left, down-right */
        static const double fx[5] = {0.02, 0.5, 0.98, 0.1, 0.9};
        static const double fy[5] = {0.5, 0.5, 0.5, 0.1, 0.9};
        ev.type = SDL_MOUSEMOTION;
        ev.motion.x = dx + (int)(fx[k] * dw);
        ev.motion.y = dy + (int)(fy[k] * dh);
        SDL_PushEvent(&ev);
    } else if (k == 5) { /* fire */
        ev.type = SDL_MOUSEBUTTONDOWN;
        ev.button.button = SDL_BUTTON_LEFT;
        SDL_PushEvent(&ev);
    } else if (k == 6) { /* release */
        ev.type = SDL_MOUSEBUTTONUP;
        ev.button.button = SDL_BUTTON_LEFT;
        SDL_PushEvent(&ev);
    } else { /* right-button reload pulse (down then up next cycle via the motion that follows) */
        ev.type = SDL_MOUSEBUTTONDOWN;
        ev.button.button = SDL_BUTTON_RIGHT;
        SDL_PushEvent(&ev);
        memset(&ev, 0, sizeof ev);
        ev.type = SDL_MOUSEBUTTONUP;
        ev.button.button = SDL_BUTTON_RIGHT;
        SDL_PushEvent(&ev);
    }
    phase++;
}

/* On-demand coins/Start from the keyboard ('5' = insert coin; Enter = 1-player Start, with '1'
 * kept as an alias). Each un-repeated keydown pulses the PORT1 switch active-low for a fixed span
 * of loop iterations (the game polls PORT1 at frame rate, so a ~120 ms coin / ~250 ms Start pulse
 * spans several frames). All on the UI thread; ioasic_live_clear_port1 publishes it atomically. */
#define KB_COIN_TICKS 30  /* ~120 ms at the 4 ms loop delay */
#define KB_START_TICKS 62 /* ~250 ms */
/* The cabinet takes two coins per credit, so one press of '5' (or Share) queues COINS_PER_PRESS
 * coin pulses -- a whole credit -- each followed by KB_COIN_GAP ticks released, so the game sees
 * separate coin edges. Presses made while coins are still going in add to the queue instead of
 * merging into the pulse already in progress. */
#define COINS_PER_PRESS 2
#define KB_COIN_GAP 30    /* ~120 ms released between queued coins */
#define KB_COIN_QUEUE_MAX 40
static uint16_t kb_clear;
static unsigned kb_loop, kb_coin_until, kb_start_until;
static unsigned kb_coins_pending, kb_coin_gap_until;

static void kb_queue_credit(void)
{
    kb_coins_pending += COINS_PER_PRESS;
    if (kb_coins_pending > KB_COIN_QUEUE_MAX)
        kb_coins_pending = KB_COIN_QUEUE_MAX;
}

static void kb_pulse(uint16_t bit, unsigned *until, unsigned ticks)
{
    kb_clear |= bit;
    *until = kb_loop + ticks;
    ioasic_live_clear_port1(kb_clear);
}

static void kb_tick(void)
{
    uint16_t before = kb_clear;
    kb_loop++;
    if (kb_coin_until && kb_loop >= kb_coin_until) {
        kb_clear &= (uint16_t)~KB_COIN1;
        kb_coin_until = 0;
        kb_coin_gap_until = kb_loop + KB_COIN_GAP;
    }
    if (kb_coins_pending && !kb_coin_until && kb_loop >= kb_coin_gap_until &&
        !atomic_load_explicit(&paused, memory_order_relaxed)) {
        kb_coins_pending--;
        kb_clear |= KB_COIN1; /* published by the kb_clear != before check below */
        kb_coin_until = kb_loop + KB_COIN_TICKS;
    }
    if (kb_start_until && kb_loop >= kb_start_until) {
        kb_clear &= (uint16_t)~KB_START1;
        kb_start_until = 0;
    }
    if (kb_clear != before)
        ioasic_live_clear_port1(kb_clear);
    /* FREE PLAY at the input layer: while on (and the sim is running), pulse a coin every ~2 s so
     * the game always has credits -- Start always works, and no game logic is touched (the game
     * just sees coins; its credit/audit counters climb, which is cosmetic in a home port). The
     * more faithful alternative for later is the game's own operator FREE PLAY setting in NVRAM
     * (the game then shows FREE PLAY and needs no coins at all). */
    {
        static unsigned fp_next;
        if (freeplay_on() && !atomic_load_explicit(&paused, memory_order_relaxed) &&
            !kb_coin_until && !kb_coins_pending && kb_loop >= fp_next) {
            kb_pulse(KB_COIN1, &kb_coin_until, KB_COIN_TICKS);
            fp_next = kb_loop + 500; /* ~2 s at the ~4 ms loop */
        }
    }
}

/* Esc / the PS button toggle the pause: release the mouse grab + show the cursor (UI thread) and
 * freeze the sim (the machine thread waits at its frame hook on ui_paused). Sole writer is the UI
 * thread. Returns the new paused state. */
static int toggle_pause(void)
{
    int newp = !atomic_load_explicit(&paused, memory_order_relaxed);
    if (!newp) /* the picture the pause held, before frames are taken again */
        pause_snap_held("held");
    atomic_store_explicit(&paused, newp, memory_order_release);
    if (newp) { /* frames are dropped from here on (ui_frame), so this is the paused picture */
        pause_k++;
        pause_after = 0;
        pause_snap_held("before");
    } else {
        SDL_LockMutex(w.lock);
        pause_after_seq = w.frame_seq;
        SDL_UnlockMutex(w.lock);
        pause_after = 1;
    }
    set_mouse_grab(!newp);
    return newp;
}

/* --- optional game controller (DualShock 4 etc.) ---------------------------------------------
 * A pad is a bonus input, opened on connect. A stick moves the gun reticle (velocity-integrated,
 * since a pad has no absolute position like the light gun); R2 or Cross fires, L2 or Circle reloads
 * off-screen, Options = Start, Share = Coin, PS = pause. All on the UI thread, feeding the same
 * gun_set_aim / kb_pulse / pause path as the mouse and keyboard, so there is no new machine-thread
 * coupling. The pad only drives the gun while it is actually being used, so it never fights the
 * mouse when both are connected. */
#define PAD_DEADZONE 7000   /* stick axis magnitude (of 32767) below which we read zero */
#define PAD_TRIGGER_ON 8000 /* L2/R2 analogue threshold to count as pressed */
static int pad_fire_btn, pad_reload_btn; /* Cross / Circle held (from button events) */

static double pad_axis_norm(int v)
{
    if (v > -PAD_DEADZONE && v < PAD_DEADZONE)
        return 0.0;
    double n = (double)v / 32767.0;
    return n < -1.0 ? -1.0 : (n > 1.0 ? 1.0 : n);
}

static void pad_open_first(void)
{
    int i, n;
    if (w.pad)
        return;
    n = SDL_NumJoysticks();
    for (i = 0; i < n; i++) {
        if (SDL_IsGameController(i)) {
            w.pad = SDL_GameControllerOpen(i);
            if (w.pad)
                return;
        }
    }
}

/* Fold the pad's sticks, triggers and fire/reload buttons into the gun each loop. The reticle is
 * moved by the stick deflection (both sticks summed; CARNEVIL_PAD_SENS tunes the speed). Only acts
 * while the pad is actually being used this tick (or the tick it is released), so the mouse keeps
 * the gun otherwise. */
static void pad_tick(void)
{
    static double env_sens = -1.0;
    static int was_active;
    double dx, dy, sens;
    int tr, tl, moved, active;
    if (!w.pad || !SDL_GameControllerGetAttached(w.pad))
        return;
    if (env_sens < 0) {
        const char *s = getenv("CARNEVIL_PAD_SENS");
        env_sens = s ? atof(s) : 0.0;
        if (!(env_sens > 0.0))
            env_sens = 0.0; /* unset: the menu's PAD AIM SPEED decides */
    }
    /* fraction of the picture per ~4 ms tick at full deflection; speed 5 = the original 0.011 */
    sens = env_sens > 0.0 ? env_sens : 0.0022 * pad_speed;
    if (flip_y < 0)
        flip_y = getenv("CARNEVIL_GUN_FLIP_Y") ? 1 : 0;
    dx = pad_axis_norm(SDL_GameControllerGetAxis(w.pad, SDL_CONTROLLER_AXIS_RIGHTX))
       + pad_axis_norm(SDL_GameControllerGetAxis(w.pad, SDL_CONTROLLER_AXIS_LEFTX));
    dy = pad_axis_norm(SDL_GameControllerGetAxis(w.pad, SDL_CONTROLLER_AXIS_RIGHTY))
       + pad_axis_norm(SDL_GameControllerGetAxis(w.pad, SDL_CONTROLLER_AXIS_LEFTY));
    tr = SDL_GameControllerGetAxis(w.pad, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) > PAD_TRIGGER_ON;
    tl = SDL_GameControllerGetAxis(w.pad, SDL_CONTROLLER_AXIS_TRIGGERLEFT) > PAD_TRIGGER_ON;
    moved = (dx != 0.0 || dy != 0.0);
    active = moved || tr || tl || pad_fire_btn || pad_reload_btn;
    if (!active && !was_active)
        return; /* idle: leave the gun to the mouse */
    was_active = active;
    if (moved) {
        if (dx > 1.0) dx = 1.0; else if (dx < -1.0) dx = -1.0;
        if (dy > 1.0) dy = 1.0; else if (dy < -1.0) dy = -1.0;
        aim_fx += dx * sens;
        aim_fy += dy * sens;
        if (aim_fx < 0.0) aim_fx = 0.0; else if (aim_fx > 1.0) aim_fx = 1.0;
        if (aim_fy < 0.0) aim_fy = 0.0; else if (aim_fy > 1.0) aim_fy = 1.0;
        gun_sx = 1 + (int)(aim_fx * 399.0 + 0.5);
        gun_sy = 1 + (int)((flip_y ? aim_fy : 1.0 - aim_fy) * 255.0 + 0.5);
        gun_on = 1;
    }
    pad_fire = (pad_fire_btn || tr) ? 1 : 0; /* fire_step turns it into trigger edges */
    gun_reload = (pad_reload_btn || tl) ? 1 : 0;
    gun_push();
}

/* AUTO-FIRE, one place for both the mouse and the pad: fire_held (left button, R2 or Cross) is
 * turned into the trigger bit gun_set_aim sees. With auto-fire on, the bit toggles on/off at the
 * FIRE RATE so the game gets a fresh trigger edge per shot (the first shot is immediate); off, it
 * just follows the hold. Release always sends trigger 0. Runs once per ~4 ms UI loop tick. */
static void fire_step(void)
{
    static int ph;
    int held = mouse_fire || pad_fire, t;
    fire_held = held;
    if (!held) {
        ph = 0;
        t = 0;
    } else if (!autofire_on()) {
        t = 1;
    } else {
        /* FIRE RATE 1..10 -> 4..10 shots/s; half a period in ~4 ms ticks (125 = 1000 ms / 2 / 4) */
        double shots = 4.0 + (fire_rate - 1) * 6.0 / 9.0;
        int half = (int)(125.0 / shots + 0.5);
        if (half < 1)
            half = 1;
        t = (ph / half) % 2 == 0;
        ph++;
    }
    if (t != gun_trig) {
        gun_trig = t;
        gun_push();
    }
}

/* Open/close the options menu. Opening pauses (and releases the mouse); closing resumes. Held
 * fire is dropped so nothing stays stuck on across the menu. Returns the new paused state. */
static int menu_set_open(int open)
{
    int p = atomic_load_explicit(&paused, memory_order_relaxed);
    mouse_fire = pad_fire = pad_fire_btn = pad_reload_btn = 0;
    gun_reload = 0;
    fire_step(); /* sends trigger 0 if it was on */
    menu_open = open;
    menu_page = 0;
    if (open) {
        menu_sel = MI_RESUME;
        if (!p)
            p = toggle_pause();
    } else if (p) {
        p = toggle_pause();
    }
    return p;
}

/* Change the selected item's value by dir (-1 / +1); 0 = activate (toggle / cycle forward). */
static void menu_change(int dir)
{
    int fwd = dir >= 0;
    if (menu_page) {
        if (menu_sel != CI_BACK)
            atomic_fetch_xor_explicit(&cheats, CHEAT_BIT[menu_sel], memory_order_relaxed);
        return;
    }
    switch (menu_sel) {
    case MI_FREEPLAY: free_play = !freeplay_on(); break;
    case MI_AUTOFIRE: autofire = !autofire_on(); break;
    case MI_RATE:
        fire_rate += fwd ? 1 : -1;
        if (dir == 0 && fire_rate > 10)
            fire_rate = 1;
        fire_rate = fire_rate < 1 ? 1 : (fire_rate > 10 ? 10 : fire_rate);
        break;
    case MI_XHAIR: xhair_style = (xhair_style + (fwd ? 1 : 3)) % 4; break;
    case MI_PADSPEED:
        pad_speed += fwd ? 1 : -1;
        if (dir == 0 && pad_speed > 10)
            pad_speed = 1;
        pad_speed = pad_speed < 1 ? 1 : (pad_speed > 10 ? 10 : pad_speed);
        break;
    case MI_DITHER: dither_on = !dither_filter_on(); break;
    case MI_SCALING: scale_mode = (scaling() + (fwd ? 1 : SCALE_COUNT - 1)) % SCALE_COUNT; break;
    case MI_TEXFILTER: texfilter_set(!texfilter()); break;
    case MI_TEXUPSCALE: texup_set((texup() + (fwd ? 1 : 2)) % 3); break;
    case MI_BDUPSCALE: bdup_set((bdup() + (fwd ? 1 : 2)) % 3); break;
    case MI_RENDER: render_step(fwd); break;
    case MI_FULLSCREEN:
        if (w.win && !win_hidden)
            SDL_SetWindowFullscreen(w.win, is_fullscreen() ? 0 : SDL_WINDOW_FULLSCREEN_DESKTOP);
        break;
    default:
        break;
    }
}

/* One event while the menu is open (all game input is swallowed here). Returns 1 if QUIT was
 * chosen. Keyboard: Up/Down move, Left/Right change, Enter activates. Pad: D-pad, Cross activates,
 * Circle closes. (Esc / PS close the menu in ui_loop.) */
static int menu_input(const SDL_Event *e)
{
    int act = 0, mv = 0, ch = 0;
    if (e->type == SDL_KEYDOWN) {
        switch (e->key.keysym.sym) {
        case SDLK_UP:       mv = -1; break;
        case SDLK_DOWN:     mv = 1;  break;
        case SDLK_LEFT:     ch = -1; break;
        case SDLK_RIGHT:    ch = 1;  break;
        case SDLK_RETURN:
        case SDLK_KP_ENTER:
        case SDLK_SPACE:    act = 1; break;
        default: break;
        }
    } else if (e->type == SDL_CONTROLLERBUTTONDOWN) {
        switch (e->cbutton.button) {
        case SDL_CONTROLLER_BUTTON_DPAD_UP:    mv = -1; break;
        case SDL_CONTROLLER_BUTTON_DPAD_DOWN:  mv = 1;  break;
        case SDL_CONTROLLER_BUTTON_DPAD_LEFT:  ch = -1; break;
        case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: ch = 1;  break;
        case SDL_CONTROLLER_BUTTON_A:          act = 1; break;
        case SDL_CONTROLLER_BUTTON_B: /* Circle: back out of the CHEATS page, else close */
            if (menu_page) {
                menu_page = 0;
                menu_sel = MI_CHEATS;
            } else {
                menu_set_open(0);
            }
            return 0;
        default: break;
        }
    }
    if (mv)
        menu_sel = (menu_sel + mv + menu_count()) % menu_count();
    if (menu_page) {
        if ((ch || act) && menu_sel != CI_BACK)
            menu_change(ch);
        else if (act) { /* BACK */
            menu_page = 0;
            menu_sel = MI_CHEATS;
        }
    } else if (ch && menu_sel != MI_RESUME && menu_sel != MI_QUIT && menu_sel != MI_CHEATS) {
        menu_change(ch);
    } else if (act) {
        if (menu_sel == MI_CHEATS) {
            menu_page = 1;
            menu_sel = CI_HEALTH;
        } else if (menu_sel == MI_RESUME)
            menu_set_open(0);
        else if (menu_sel == MI_QUIT)
            return 1;
        else
            menu_change(0);
    }
    if ((mv || ch || act) && getenv("CARNEVIL_MENU_TEST")) {
        char buf[48];
        menu_item_text(menu_sel, buf, sizeof buf);
        fprintf(stderr, "carnevil: menu sel %d: %s\n", menu_sel, buf);
    }
    return 0;
}

/* Validation of the close button (CARNEVIL_CLOSE_TEST=SECONDS, test-only): that many seconds of
 * wall time into ui_loop, the window's own SDL_WINDOWEVENT_CLOSE is pushed once, as a click on
 * the close button sends it. (SDL adds SDL_QUIT for it only when the window is the last one, and
 * the GPU backend's hidden GL window, gl.c, is another; the synthetic event never adds it.) */
static void close_test_step(void)
{
    static int armed = -1;
    static Uint32 at;
    const char *s;
    SDL_Event ev;
    if (armed < 0) {
        s = getenv("CARNEVIL_CLOSE_TEST");
        armed = s != NULL;
        at = SDL_GetTicks() + (s ? (Uint32)(atof(s) * 1000.0) : 0);
    }
    if (!armed || !SDL_TICKS_PASSED(SDL_GetTicks(), at))
        return;
    armed = 0;
    memset(&ev, 0, sizeof ev);
    ev.type = SDL_WINDOWEVENT;
    ev.window.event = SDL_WINDOWEVENT_CLOSE;
    ev.window.windowID = SDL_GetWindowID(w.win);
    SDL_PushEvent(&ev);
}

int ui_loop(void)
{
    int sweep = getenv("CARNEVIL_GUN_SWEEP") ? 1 : 0, sweep_tick = 0;
    pad_open_first(); /* a controller already connected at start; DEVICEADDED catches later ones */
    for (;;) {
        SDL_Event e;
        int quit = 0;
        if (sweep && ++sweep_tick >= 25) { /* ~every 100 ms at the 4 ms delay below */
            sweep_tick = 0;
            gun_sweep_step();
        }
        close_test_step();
        kb_tick();
        if (!atomic_load_explicit(&paused, memory_order_relaxed)) {
            pad_tick();  /* fold controller aim/fire into the gun (skipped while paused) */
            fire_step(); /* held fire -> trigger edges (auto-fire) for mouse and pad alike */
        }
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_QUIT) {
                quit = 1; /* close button, or Cmd-Q on macOS */
            } else if (e.type == SDL_WINDOWEVENT && e.window.event == SDL_WINDOWEVENT_CLOSE &&
                       e.window.windowID == SDL_GetWindowID(w.win)) {
                /* the close button, the same clean end: SDL adds SDL_QUIT for it only when this
                 * is its last window, and the GPU backend's hidden GL window (gl.c) is another */
                quit = 1;
            } else if (e.type == SDL_WINDOWEVENT &&
                       e.window.event == SDL_WINDOWEVENT_FOCUS_GAINED) {
                if (!paused)
                    set_mouse_grab(1); /* re-take the mouse when the window regains focus */
            } else if (e.type == SDL_CONTROLLERDEVICEADDED) {
                pad_open_first(); /* a controller was plugged in */
            } else if (e.type == SDL_CONTROLLERDEVICEREMOVED) {
                if (w.pad) {
                    SDL_GameControllerClose(w.pad);
                    w.pad = NULL;
                }
            } else if ((e.type == SDL_KEYDOWN && e.key.repeat == 0 &&
                        e.key.keysym.sym == SDLK_ESCAPE) ||
                       (e.type == SDL_CONTROLLERBUTTONDOWN &&
                        e.cbutton.button == SDL_CONTROLLER_BUTTON_GUIDE)) {
                /* Esc or the PS button opens/closes the options menu, which pauses the sim and
                 * releases the mouse while open; it NEVER quits (QUIT is a menu item). */
                int newp = menu_set_open(!menu_open);
                if (getenv("CARNEVIL_KB_TEST") || getenv("CARNEVIL_MENU_TEST"))
                    fprintf(stderr, "carnevil: menu %s -> %s\n", menu_open ? "open" : "closed",
                            newp ? "paused (mouse released, cursor shown, sim frozen)"
                                 : "resumed (mouse grabbed, cursor hidden, sim running)");
            } else if (menu_open) {
                if (menu_input(&e)) /* QUIT chosen: the same clean end as the close button */
                    quit = 1;
            } else if (atomic_load_explicit(&paused, memory_order_relaxed)) {
                /* while paused the pointer is the OS cursor; swallow game input until resume */
            } else if (e.type == SDL_KEYDOWN && e.key.repeat == 0 &&
                     (e.key.keysym.sym == SDLK_5 || e.key.keysym.sym == SDLK_KP_5)) {
                kb_queue_credit(); /* insert a credit: two coins */
                if (getenv("CARNEVIL_KB_TEST"))
                    fprintf(stderr, "carnevil: KB coin: key 0x%X -> PORT1 COIN1 0x%04X\n",
                            (unsigned)e.key.keysym.sym, (unsigned)KB_COIN1);
            } else if (e.type == SDL_KEYDOWN && e.key.repeat == 0 &&
                       (e.key.keysym.sym == SDLK_RETURN || e.key.keysym.sym == SDLK_KP_ENTER ||
                        e.key.keysym.sym == SDLK_1 || e.key.keysym.sym == SDLK_KP_1)) {
                kb_pulse(KB_START1, &kb_start_until, KB_START_TICKS); /* 1-player Start (Enter, '1' alias) */
                if (getenv("CARNEVIL_KB_TEST"))
                    fprintf(stderr, "carnevil: KB start: key 0x%X -> PORT1 START1 0x%04X\n",
                            (unsigned)e.key.keysym.sym, (unsigned)KB_START1);
            } else if (e.type == SDL_CONTROLLERBUTTONDOWN &&
                       e.cbutton.button == SDL_CONTROLLER_BUTTON_BACK) {
                kb_queue_credit(); /* Share = insert a credit */
            } else if (e.type == SDL_CONTROLLERBUTTONDOWN &&
                       e.cbutton.button == SDL_CONTROLLER_BUTTON_START) {
                kb_pulse(KB_START1, &kb_start_until, KB_START_TICKS); /* Options = 1-player Start */
            } else if (e.type == SDL_CONTROLLERBUTTONDOWN || e.type == SDL_CONTROLLERBUTTONUP) {
                int down = (e.type == SDL_CONTROLLERBUTTONDOWN);
                if (e.cbutton.button == SDL_CONTROLLER_BUTTON_A)
                    pad_fire_btn = down; /* Cross = fire */
                else if (e.cbutton.button == SDL_CONTROLLER_BUTTON_B)
                    pad_reload_btn = down; /* Circle = reload (off-screen) */
            } else
                gun_event(&e);
        }
        render_follow(); /* the script's mode in the menu; gpunative kept to the window */
        if (win_hidden && (SDL_GetWindowFlags(w.win) & SDL_WINDOW_SHOWN)) {
            /* hidden must hold for the whole run: say so once (a test fails on the line) and
             * hide it again */
            static int said;
            if (!said++)
                fprintf(stderr, "carnevil: CARNEVIL_WINDOW_HIDDEN: the window was shown\n");
            SDL_HideWindow(w.win);
        }
        present();
        if (quit) {
            if (w.quit_fn && !w.quit_sent) {
                w.quit_sent = 1;
                w.quit_fn(); /* the caller's machine thread ends the run and saves its files */
            }
            return 0;
        }
        SDL_Delay(4); /* ~250 Hz: responsive to quit without spinning the CPU */
    }
}
