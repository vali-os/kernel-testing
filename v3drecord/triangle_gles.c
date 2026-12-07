/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * The GLES program the recorder runs (see README.md next to this file). It
 * draws one triangle into a 64 by 64 RGBA8 texture through Mesa's V3D
 * driver, and sends exactly one job: the clear and the draw go out together
 * when glFinish flushes them. No read back follows, so no second job (a blit
 * or a texture formatting job) is made.
 *
 * It runs on the host. EGL is surfaceless, and Mesa talks to the recorder,
 * which stands in for the kernel driver (recorder.c). The texture keeps
 * Mesa's default layout, the one Mesa also picks on Vali.
 *
 * The program prints one line with what it drew, which record.py copies into
 * the tables:
 *   triangle: clear 0x00ffff00 triangle 0xff0000ff corners 16,16 48,16 32,48
 * A colour is the 32 bit little-endian word of one pixel in memory: red in
 * bits 0 to 7, green in 8 to 15, blue in 16 to 23, alpha in 24 to 31. A
 * corner is x,y in pixels of the target, with y counting the rows of the
 * texture from its first row in memory (GL's window y, the bottom row first).
 * It returns 0 when everything was sent, and 1 with a message on stderr when
 * a step failed.
 */
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <stdint.h>
#include <stdio.h>

// The size of the render target in pixels.
#define TRIANGLE_SIZE 64

// The colours, one byte for each channel in the order red, green, blue,
// alpha. Every channel is 0 or 255, so the conversion from a float to an
// 8 bit value is exact whatever the rounding. Every channel differs between
// the two, and red differs from blue in both, so a red and blue swap shows.
static const uint8_t g_clearColor[4]    = { 0x00, 0xFF, 0xFF, 0x00 };
static const uint8_t g_triangleColor[4] = { 0xFF, 0x00, 0x00, 0xFF };

// The corners in pixels. Each lies on a multiple of 16, so its position in
// normalized device coordinates (pixel / 32 - 1) is exact.
static const int g_corners[3][2] = { { 16, 16 }, { 48, 16 }, { 32, 48 } };

static const char* g_vertexShader =
    "attribute vec2 position;\n"
    "void main() { gl_Position = vec4(position, 0.0, 1.0); }\n";

static const char* g_fragmentShader =
    "precision mediump float;\n"
    "uniform vec4 color;\n"
    "void main() { gl_FragColor = color; }\n";

/** Converts one colour channel of 0 to 255 to the float GL takes. */
static float
__Channel(uint8_t value)
{
    return (float)value / 255.0f;
}

/** The pixel word of a colour, as the line on stdout shows it. */
static uint32_t
__Word(const uint8_t color[4])
{
    return (uint32_t)color[0] | ((uint32_t)color[1] << 8) | ((uint32_t)color[2] << 16) | ((uint32_t)color[3] << 24);
}

/** Reports a failed step and the GL error at that moment. Returns 1. */
static int
__GlFailed(const char* step)
{
    fprintf(stderr, "triangle: %s failed, GL error 0x%x\n", step, glGetError());
    return 1;
}

/** Reports a failed EGL step and the EGL error. Returns 1. */
static int
__EglFailed(const char* step)
{
    fprintf(stderr, "triangle: %s failed, EGL error 0x%x\n", step, eglGetError());
    return 1;
}

/**
 * Compiles one shader. Returns its name, or 0 after it printed the
 * compiler's log.
 */
static GLuint
__CompileShader(GLenum type, const char* source)
{
    GLuint shader;
    GLint  compiled = GL_FALSE;
    char   log[512];

    shader = glCreateShader(type);
    if (shader == 0) {
        __GlFailed("glCreateShader");
        return 0;
    }
    glShaderSource(shader, 1, &source, NULL);
    glCompileShader(shader);
    glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
    if (compiled != GL_TRUE) {
        glGetShaderInfoLog(shader, sizeof(log), NULL, log);
        fprintf(stderr, "triangle: the shader did not compile: %s\n", log);
        return 0;
    }
    return shader;
}

/**
 * Builds the program of both shaders, with the vertex position at attribute
 * 0. Returns its name, or 0 after it printed why.
 */
static GLuint
__BuildProgram(void)
{
    GLuint vertex;
    GLuint fragment;
    GLuint program;
    GLint  linked = GL_FALSE;

    vertex = __CompileShader(GL_VERTEX_SHADER, g_vertexShader);
    if (vertex == 0) {
        return 0;
    }
    fragment = __CompileShader(GL_FRAGMENT_SHADER, g_fragmentShader);
    if (fragment == 0) {
        return 0;
    }
    program = glCreateProgram();
    if (program == 0) {
        __GlFailed("glCreateProgram");
        return 0;
    }
    glAttachShader(program, vertex);
    glAttachShader(program, fragment);
    glBindAttribLocation(program, 0, "position");
    glLinkProgram(program);
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    if (linked != GL_TRUE) {
        fprintf(stderr, "triangle: the program did not link\n");
        return 0;
    }
    return program;
}

/** Opens a surfaceless display and makes a GLES 2 context current. Returns 0, or 1 on failure. */
static int
__StartContext(void)
{
    static const EGLint configAttributes[] = {
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_NONE
    };
    static const EGLint contextAttributes[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
    EGLDisplay display;
    EGLConfig  config;
    EGLContext context;
    EGLint     count = 0;

    display = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
    if (display == EGL_NO_DISPLAY) {
        return __EglFailed("eglGetPlatformDisplay");
    }
    if (!eglInitialize(display, NULL, NULL)) {
        return __EglFailed("eglInitialize");
    }
    if (!eglBindAPI(EGL_OPENGL_ES_API)) {
        return __EglFailed("eglBindAPI");
    }
    if (!eglChooseConfig(display, configAttributes, &config, 1, &count) || count == 0) {
        return __EglFailed("eglChooseConfig");
    }
    context = eglCreateContext(display, config, EGL_NO_CONTEXT, contextAttributes);
    if (context == EGL_NO_CONTEXT) {
        return __EglFailed("eglCreateContext");
    }
    if (!eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, context)) {
        return __EglFailed("eglMakeCurrent");
    }
    return 0;
}

/**
 * Creates the 64 by 64 RGBA8 texture and a framebuffer that renders into it.
 * The texture gets no data and no parameters, so Mesa lays it out as it
 * does by default. Returns 0, or 1 on failure.
 */
static int
__CreateTarget(void)
{
    GLuint texture;
    GLuint framebuffer;

    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, TRIANGLE_SIZE, TRIANGLE_SIZE, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    if (glGetError() != GL_NO_ERROR) {
        return __GlFailed("glTexImage2D");
    }
    glGenFramebuffers(1, &framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        return __GlFailed("glCheckFramebufferStatus");
    }
    return 0;
}

/**
 * Puts the three corners into a vertex buffer, in normalized device
 * coordinates, and points attribute 0 at it. A vertex buffer keeps the
 * vertices in a buffer of their own size. Vertices from client memory would
 * go through Mesa's upload buffer of 1 MiB. Returns 0, or 1 on failure.
 */
static int
__CreateVertices(void)
{
    GLfloat vertices[6];
    GLuint  buffer;
    int     i;

    for (i = 0; i < 3; i++) {
        vertices[i * 2] = (GLfloat)g_corners[i][0] / (TRIANGLE_SIZE / 2) - 1.0f;
        vertices[i * 2 + 1] = (GLfloat)g_corners[i][1] / (TRIANGLE_SIZE / 2) - 1.0f;
    }
    glGenBuffers(1, &buffer);
    glBindBuffer(GL_ARRAY_BUFFER, buffer);
    glBufferData(GL_ARRAY_BUFFER, sizeof(vertices), vertices, GL_STATIC_DRAW);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, NULL);
    glEnableVertexAttribArray(0);
    if (glGetError() != GL_NO_ERROR) {
        return __GlFailed("the vertex buffer");
    }
    return 0;
}

/**
 * Clears the target, draws the triangle and sends the job. glFinish
 * flushes the one job and waits for it.
 */
static int
__Draw(GLuint program)
{
    GLint color;

    glUseProgram(program);
    color = glGetUniformLocation(program, "color");
    if (color < 0) {
        return __GlFailed("glGetUniformLocation");
    }
    glUniform4f(color, __Channel(g_triangleColor[0]), __Channel(g_triangleColor[1]),
                __Channel(g_triangleColor[2]), __Channel(g_triangleColor[3]));
    glViewport(0, 0, TRIANGLE_SIZE, TRIANGLE_SIZE);
    glClearColor(__Channel(g_clearColor[0]), __Channel(g_clearColor[1]), __Channel(g_clearColor[2]),
                 __Channel(g_clearColor[3]));
    glClear(GL_COLOR_BUFFER_BIT);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glFinish();
    if (glGetError() != GL_NO_ERROR) {
        return __GlFailed("the draw");
    }
    return 0;
}

int
main(void)
{
    GLuint program;

    if (__StartContext() != 0) {
        return 1;
    }
    fprintf(stderr, "triangle: renderer %s\n", (const char*)glGetString(GL_RENDERER));
    if (__CreateTarget() != 0 || __CreateVertices() != 0) {
        return 1;
    }
    program = __BuildProgram();
    if (program == 0) {
        return 1;
    }
    if (__Draw(program) != 0) {
        return 1;
    }

    printf("triangle: clear 0x%08x triangle 0x%08x corners %d,%d %d,%d %d,%d\n", __Word(g_clearColor),
           __Word(g_triangleColor), g_corners[0][0], g_corners[0][1], g_corners[1][0], g_corners[1][1],
           g_corners[2][0], g_corners[2][1]);
    return 0;
}
