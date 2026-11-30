/* gl.c: the GPU backend's OpenGL context and function table (gl.h).
 *
 * The context is asked for as GL 3.3 core first; on macOS, whose core contexts are 3.2 or 4.1
 * and forward-compatible only, a 4.1 core, forward-compatible one after that. Whatever SDL
 * hands back is then checked by the version the context itself reports (at least 3.3), so a
 * driver that quietly gives an older context is refused here, with the reason, and the
 * backend falls back (design decision 6). The attributes are SDL's global state: they are put
 * back to SDL's defaults once the context exists, so nothing else SDL makes later sees them.
 */
#include "gl.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct gl_table gl;

static const struct {
    const char *name;
    size_t offset;
} ENTRIES[] = {
#define GL_ENTRY(ret, name, args) {"gl" #name, offsetof(struct gl_table, name)},
    GL_FUNCS(GL_ENTRY)
#undef GL_ENTRY
};

/* Every entry point of the table, with the context current: 0, or -1 naming the first one the
 * driver does not give. */
static int load(char *err, size_t errlen)
{
    for (size_t i = 0; i < sizeof ENTRIES / sizeof ENTRIES[0]; i++) {
        void *p = SDL_GL_GetProcAddress(ENTRIES[i].name);
        if (!p) {
            snprintf(err, errlen, "the GL driver has no %s", ENTRIES[i].name);
            return -1;
        }
        /* a data pointer stored as the function pointer it is (POSIX dlsym's convention) */
        memcpy((char *)&gl + ENTRIES[i].offset, &p, sizeof p);
    }
    return 0;
}

/* The texture barrier, if the context offers one (GL 4.5 core, GL_ARB_texture_barrier or
 * GL_NV_texture_barrier, which the macOS 4.1 context lists): an extension named in the
 * context's list and an entry point the driver gives. */
static void find_barrier(struct gl_ctx *c)
{
    GLint n = 0;
    int arb = c->major > 4 || (c->major == 4 && c->minor >= 5), nv = 0;
    void *p = NULL;
    gl.GetIntegerv(GL_NUM_EXTENSIONS, &n);
    for (GLint i = 0; i < n; i++) {
        const char *e = (const char *)gl.GetStringi(GL_EXTENSIONS, (GLuint)i);
        if (!e)
            continue;
        arb |= strcmp(e, "GL_ARB_texture_barrier") == 0;
        nv |= strcmp(e, "GL_NV_texture_barrier") == 0;
    }
    if (arb)
        p = SDL_GL_GetProcAddress("glTextureBarrier");
    if (!p && nv)
        p = SDL_GL_GetProcAddress("glTextureBarrierNV");
    (void)gl.GetError();
    memcpy(&c->barrier, &p, sizeof p);
}

static void set_attributes(int major, int minor, int forward)
{
    SDL_GL_ResetAttributes();
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, major);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, minor);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, forward ? SDL_GL_CONTEXT_FORWARD_COMPATIBLE_FLAG : 0);
    /* the backend draws into its own framebuffer objects, never the window's */
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 0);
    SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 0);
}

int gl_create(struct gl_ctx *c, char *err, size_t errlen)
{
    static const struct {
        int major, minor, forward;
    } ASK[] = {
        {3, 3, 0},
#ifdef __APPLE__
        {4, 1, 1},
#endif
    };
    char why[256] = "";
    memset(c, 0, sizeof *c);
    {
        /* CARNEVIL_WINDOW_HIDDEN=1 (tests, window.c): on macOS a background app, no Dock icon
         * and no activation, where this is the first to start SDL's video (gpu_driver); the
         * hint must precede the video init, and the window below is hidden anyway */
        const char *hid = getenv("CARNEVIL_WINDOW_HIDDEN");
        if (hid && strcmp(hid, "1") == 0)
            SDL_SetHint(SDL_HINT_MAC_BACKGROUND_APP, "1");
    }
    if (SDL_InitSubSystem(SDL_INIT_VIDEO) != 0) {
        snprintf(err, errlen, "cannot start SDL video (%s)", SDL_GetError());
        return -1;
    }
    c->video = 1;
    for (size_t i = 0; i < sizeof ASK / sizeof ASK[0] && !c->ctx; i++) {
        set_attributes(ASK[i].major, ASK[i].minor, ASK[i].forward);
        if (!c->win)
            c->win = SDL_CreateWindow("CarnEvil GPU", SDL_WINDOWPOS_UNDEFINED,
                                      SDL_WINDOWPOS_UNDEFINED, 16, 16,
                                      SDL_WINDOW_OPENGL | SDL_WINDOW_HIDDEN);
        if (!c->win) {
            snprintf(why, sizeof why, "no OpenGL window (%s)", SDL_GetError());
            break;
        }
        c->ctx = SDL_GL_CreateContext(c->win);
        if (!c->ctx)
            snprintf(why, sizeof why, "no GL %d.%d core context (%s)", ASK[i].major,
                     ASK[i].minor, SDL_GetError());
    }
    SDL_GL_ResetAttributes();
    if (!c->ctx) {
        snprintf(err, errlen, "%s", why);
        gl_destroy(c);
        return -1;
    }
    if (SDL_GL_MakeCurrent(c->win, c->ctx) != 0) {
        snprintf(err, errlen, "cannot make the GL context current (%s)", SDL_GetError());
        gl_destroy(c);
        return -1;
    }
    if (load(err, errlen) != 0) {
        gl_destroy(c);
        return -1;
    }
    gl.GetIntegerv(GL_MAJOR_VERSION, &c->major);
    gl.GetIntegerv(GL_MINOR_VERSION, &c->minor);
    if (gl.GetError() != GL_NO_ERROR || c->major < 3 || (c->major == 3 && c->minor < 3)) {
        const GLubyte *v = gl.GetString(GL_VERSION);
        snprintf(err, errlen, "GL %d.%d (%s) is older than 3.3", c->major, c->minor,
                 v ? (const char *)v : "?");
        gl_destroy(c);
        return -1;
    }
    c->glsl = c->major > 4 || (c->major == 4 && c->minor >= 1) ? "#version 410 core"
                                                                : "#version 330 core";
    {
        const GLubyte *r = gl.GetString(GL_RENDERER);
        const GLubyte *v = gl.GetString(GL_VERSION);
        snprintf(c->renderer, sizeof c->renderer, "%s", r ? (const char *)r : "?");
        snprintf(c->version, sizeof c->version, "%s", v ? (const char *)v : "?");
    }
    find_barrier(c);
    /* released here, on the main thread, for the render thread to take (ruling R2) */
    if (SDL_GL_MakeCurrent(c->win, NULL) != 0) {
        snprintf(err, errlen, "cannot release the GL context (%s)", SDL_GetError());
        gl_destroy(c);
        return -1;
    }
    return 0;
}

int gl_bind(struct gl_ctx *c, char *err, size_t errlen)
{
    if (!c->ctx || SDL_GL_MakeCurrent(c->win, c->ctx) != 0) {
        snprintf(err, errlen, "cannot make the GL context current on the render thread (%s)",
                 c->ctx ? SDL_GetError() : "no context");
        return -1;
    }
    return 0;
}

void gl_release(struct gl_ctx *c)
{
    if (c->win)
        SDL_GL_MakeCurrent(c->win, NULL);
}

void gl_destroy(struct gl_ctx *c)
{
    if (c->ctx) {
        SDL_GL_MakeCurrent(c->win, NULL);
        SDL_GL_DeleteContext(c->ctx);
    }
    if (c->win)
        SDL_DestroyWindow(c->win);
    if (c->video)
        SDL_QuitSubSystem(SDL_INIT_VIDEO); /* gl_create's start of it, counted by SDL */
    memset(c, 0, sizeof *c);
}
