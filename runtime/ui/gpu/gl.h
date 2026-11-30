/* gl.h: the GPU backend's OpenGL: a hand-written table of the entry points it calls, loaded with
 * SDL_GL_GetProcAddress (no loader library), and the context it runs in (gl.c).
 *
 * The types and constants come from SDL's own copy of the GL headers (SDL_opengl.h, with
 * SDL_opengl_glext.h); no GL function is called by its name, only through `gl`, so the program
 * links against no GL library symbol and a host whose driver lacks an entry point is told so
 * by gl_load, not by the dynamic linker. The shader entry points serve shaders.c's program. This header, like every SDL and GL header, is included
 * only under runtime/ui/ (tests/test_window.py, test_no_sdl_outside_ui).
 *
 * The context (gl_create, main thread): a hidden SDL window with an OpenGL context, GL 3.3
 * core, else (macOS) 4.1 core, forward-compatible; the table loaded with it current, then the
 * context released on that thread (SDL_GL_MakeCurrent(win, NULL)), so the render thread can
 * take it (gl_bind). glsl is the shading language's #version line for the context (330 or 410).
 * The texture barrier is looked for among the context's extensions (gl_ctx.barrier).
 */
#ifndef CARNEVIL_GPU_GL_H
#define CARNEVIL_GPU_GL_H

#include <stddef.h>

#include <SDL.h>
#include <SDL_opengl.h>

/* The entry points: X(return type, name without the gl prefix, parameter list). */
#define GL_FUNCS(X)                                                                           \
    X(GLenum, GetError, (void))                                                               \
    X(const GLubyte *, GetString, (GLenum name))                                              \
    X(void, GetIntegerv, (GLenum pname, GLint *data))                                         \
    X(void, Enable, (GLenum cap))                                                             \
    X(void, Disable, (GLenum cap))                                                            \
    X(void, Scissor, (GLint x, GLint y, GLsizei width, GLsizei height))                       \
    X(void, Viewport, (GLint x, GLint y, GLsizei width, GLsizei height))                      \
    X(void, ColorMask, (GLboolean r, GLboolean g, GLboolean b, GLboolean a))                  \
    X(void, ClearBufferfv, (GLenum buffer, GLint drawbuffer, const GLfloat *value))           \
    X(void, PixelStorei, (GLenum pname, GLint param))                                         \
    X(void, ReadBuffer, (GLenum src))                                                         \
    X(void, ReadPixels, (GLint x, GLint y, GLsizei width, GLsizei height, GLenum format,      \
                         GLenum type, void *pixels))                                          \
    X(void, Flush, (void))                                                                    \
    X(void, Finish, (void))                                                                   \
    X(void, GenTextures, (GLsizei n, GLuint *textures))                                       \
    X(void, DeleteTextures, (GLsizei n, const GLuint *textures))                              \
    X(void, BindTexture, (GLenum target, GLuint texture))                                     \
    X(void, TexParameteri, (GLenum target, GLenum pname, GLint param))                        \
    X(void, TexImage2D, (GLenum target, GLint level, GLint internalformat, GLsizei width,     \
                         GLsizei height, GLint border, GLenum format, GLenum type,            \
                         const void *pixels))                                                 \
    X(void, TexSubImage2D, (GLenum target, GLint level, GLint xoffset, GLint yoffset,         \
                            GLsizei width, GLsizei height, GLenum format, GLenum type,        \
                            const void *pixels))                                              \
    X(void, GetTexImage, (GLenum target, GLint level, GLenum format, GLenum type,             \
                          void *pixels))                                                      \
    X(void, GetTexLevelParameteriv, (GLenum target, GLint level, GLenum pname, GLint *params)) \
    X(void, GetTexParameteriv, (GLenum target, GLenum pname, GLint *params))                 \
    X(void, GenFramebuffers, (GLsizei n, GLuint *framebuffers))                               \
    X(void, DeleteFramebuffers, (GLsizei n, const GLuint *framebuffers))                      \
    X(void, BindFramebuffer, (GLenum target, GLuint framebuffer))                             \
    X(void, FramebufferTexture2D, (GLenum target, GLenum attachment, GLenum textarget,        \
                                   GLuint texture, GLint level))                              \
    X(GLenum, CheckFramebufferStatus, (GLenum target))                                        \
    X(void, DrawBuffers, (GLsizei n, const GLenum *bufs))                                     \
    X(void, GenBuffers, (GLsizei n, GLuint *buffers))                                         \
    X(void, DeleteBuffers, (GLsizei n, const GLuint *buffers))                                \
    X(void, BindBuffer, (GLenum target, GLuint buffer))                                       \
    X(void, BufferData, (GLenum target, GLsizeiptr size, const void *data, GLenum usage))     \
    X(void *, MapBufferRange, (GLenum target, GLintptr offset, GLsizeiptr length,             \
                               GLbitfield access))                                            \
    X(GLboolean, UnmapBuffer, (GLenum target))                                                \
    X(void, BufferSubData, (GLenum target, GLintptr offset, GLsizeiptr size, const void *data)) \
    X(GLuint, CreateShader, (GLenum type))                                                    \
    X(void, ShaderSource, (GLuint shader, GLsizei count, const GLchar *const *string,         \
                           const GLint *length))                                              \
    X(void, CompileShader, (GLuint shader))                                                   \
    X(void, GetShaderiv, (GLuint shader, GLenum pname, GLint *params))                        \
    X(void, GetShaderInfoLog, (GLuint shader, GLsizei size, GLsizei *length, GLchar *log))    \
    X(void, DeleteShader, (GLuint shader))                                                    \
    X(GLuint, CreateProgram, (void))                                                          \
    X(void, AttachShader, (GLuint program, GLuint shader))                                    \
    X(void, LinkProgram, (GLuint program))                                                    \
    X(void, GetProgramiv, (GLuint program, GLenum pname, GLint *params))                      \
    X(void, GetProgramInfoLog, (GLuint program, GLsizei size, GLsizei *length, GLchar *log))  \
    X(void, DeleteProgram, (GLuint program))                                                  \
    X(void, UseProgram, (GLuint program))                                                     \
    X(GLint, GetUniformLocation, (GLuint program, const GLchar *name))                        \
    X(void, Uniform1i, (GLint location, GLint v0))                                            \
    X(void, Uniform1ui, (GLint location, GLuint v0))                                          \
    X(void, Uniform2f, (GLint location, GLfloat v0, GLfloat v1))                              \
    X(void, GenVertexArrays, (GLsizei n, GLuint *arrays))                                     \
    X(void, BindVertexArray, (GLuint array))                                                  \
    X(void, DeleteVertexArrays, (GLsizei n, const GLuint *arrays))                            \
    X(void, VertexAttribPointer, (GLuint index, GLint size, GLenum type, GLboolean normalized, \
                                  GLsizei stride, const void *pointer))                       \
    X(void, EnableVertexAttribArray, (GLuint index))                                          \
    X(void, DrawArrays, (GLenum mode, GLint first, GLsizei count))                            \
    X(void, ActiveTexture, (GLenum texture))                                                  \
    X(void, ColorMaski, (GLuint buf, GLboolean r, GLboolean g, GLboolean b, GLboolean a))     \
    X(void, CopyTexSubImage2D, (GLenum target, GLint level, GLint xoffset, GLint yoffset,     \
                                GLint x, GLint y, GLsizei width, GLsizei height))             \
    X(const GLubyte *, GetStringi, (GLenum name, GLuint index))                               \
    X(void, BlendFuncSeparate, (GLenum srgb, GLenum drgb, GLenum sa, GLenum da))              \
    X(void, Enablei, (GLenum cap, GLuint index))                                              \
    X(void, Disablei, (GLenum cap, GLuint index))                                             \
    X(void, DepthFunc, (GLenum func))                                                         \
    X(void, DepthMask, (GLboolean flag))                                                      \
    X(void, Uniform4fv, (GLint location, GLsizei count, const GLfloat *value))               \
    X(void, Uniform4f, (GLint location, GLfloat v0, GLfloat v1, GLfloat v2, GLfloat v3))

#define GL_MEMBER(ret, name, args) ret(APIENTRY *name) args;
struct gl_table {
    GL_FUNCS(GL_MEMBER)
};
#undef GL_MEMBER

extern struct gl_table gl;

struct gl_ctx {
    SDL_Window *win;
    SDL_GLContext ctx;
    int major, minor;  /* the version the context reports */
    const char *glsl;  /* "#version 330 core" or "#version 410 core" */
    int video;         /* gl_create started SDL's video (SDL counts the starts) */
    char renderer[128]; /* GL_RENDERER as the context reports it ("?" if it reports none) */
    char version[128];  /* GL_VERSION, likewise */
    /* the texture barrier (GL_NV_texture_barrier's glTextureBarrierNV, or GL 4.5 /
     * GL_ARB_texture_barrier's glTextureBarrier), NULL when the driver offers neither: the one
     * optional entry point, so a shader may read the very target texel it writes (gpu.c) */
    void(APIENTRY *barrier)(void);
};

/* gl_create (main thread, SDL video started or startable): the hidden window, the context and
 * the table, then the context released. 0, or -1 with the reason in err (nothing left made). */
int gl_create(struct gl_ctx *c, char *err, size_t errlen);
/* gl_bind (the thread that will draw): the context made current there. 0, or -1 with the
 * reason. */
int gl_bind(struct gl_ctx *c, char *err, size_t errlen);
/* gl_release: the context no longer current on the calling thread. */
void gl_release(struct gl_ctx *c);
/* gl_destroy: the context and the window released (the context current on no other thread). */
void gl_destroy(struct gl_ctx *c);

#endif
