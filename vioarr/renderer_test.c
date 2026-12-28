/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 *
 *
 * Draws fixed scenes with the canvas of the Vioarr server and compares the pixels.
 *
 * The program makes a GL context without a window through EGL and draws into a framebuffer
 * object. renderer_test.py builds it twice, once for OpenGL 3.3 core and once for OpenGL ES 3.0.
 * All cases run in both programs.
 *
 * The runner links the program with --wrap for the GL calls that make and free objects, so the
 * test can count them and can let a shader fail. It also renames calloc and free in the canvas.
 *
 * Places in this file have their origin at the top left, as in the canvas.
 */
#define _GNU_SOURCE
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <math.h>
#include <sanitizer/common_interface_defs.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "vioarr_canvas.h"
#include "vioarr_gl.h"

#define SCREEN_WIDTH  128
#define SCREEN_HEIGHT 96
#define LARGEST_SIDE  256

// Allowed difference of a colour channel for a value that the driver computes and rounds.
// A place that nothing is drawn to is compared without a tolerance.
#define ROUNDING 2
#define EXACT    0

#define DRIVER_MESSAGE "message of the driver"

#define COLOR(r, g, b) ((Color_t) { (r), (g), (b) })
#define BLACK          COLOR(0, 0, 0)
#define WHITE          COLOR(255, 255, 255)
#define RED            COLOR(255, 0, 0)
#define GREEN          COLOR(0, 255, 0)
#define BLUE           COLOR(0, 0, 255)

#define RECT(x, y, width, height) (&(vioarr_rect_t) { (x), (y), (width), (height) })
#define CHECK(condition)          __Check((condition), #condition, __LINE__)
#define CHECK_PIXEL(x, y, color, tolerance) __CheckPixel((x), (y), (color), (tolerance), __LINE__)

typedef struct Color {
    int Red;
    int Green;
    int Blue;
} Color_t;

enum ShaderFault {
    SHADER_FAULT_NONE,
    SHADER_FAULT_COMPILE,
    SHADER_FAULT_LINK,
    SHADER_FAULT_UNIFORM,
    SHADER_FAULT_LARGEST_TEXTURE // no shader, but found when the canvas is made as well
};

static const char*      g_caseName = "canvas-create";
static int              g_caseFailures;
static int              g_framebufferHeight;
static uint8_t          g_pixels[LARGEST_SIDE * LARGEST_SIDE * 4];
static int              g_objectCount;
static int              g_textureCount;
static int              g_allocationCount;
static int              g_allocationFails;
static enum ShaderFault g_shaderFault;
static int              g_shaderFaultIndex;

static void
__Check(int condition, const char* text, int line)
{
    if (!condition) {
        printf("FAIL %s: line %i: %s\n", g_caseName, line, text);
        g_caseFailures++;
    }
}

// ---------------------------------------------------------------------------------------------
// Stand-ins between the canvas and GL or the heap

void*
canvas_calloc(size_t count, size_t size)
{
    if (g_allocationFails) {
        return NULL;
    }
    g_allocationCount++;
    return calloc(count, size);
}

void
canvas_free(void* memory)
{
    if (memory != NULL) {
        g_allocationCount--;
    }
    free(memory);
}

#define WRAP_NAMES(call, change)                                    \
    void __real_##call(GLsizei count, NAMES_CONST_##change GLuint* names); \
    void __wrap_##call(GLsizei count, NAMES_CONST_##change GLuint* names)

#define NAMES_CONST_ADD
#define NAMES_CONST_REMOVE const

static int
__CountNames(GLsizei count, const GLuint* names)
{
    int found = 0;
    for (GLsizei i = 0; i < count; i++) {
        // GL ignores the name 0
        found += names[i] != 0;
    }
    return found;
}

WRAP_NAMES(glGenTextures, ADD)
{
    __real_glGenTextures(count, names);
    g_textureCount += __CountNames(count, names);
}

WRAP_NAMES(glDeleteTextures, REMOVE)
{
    g_textureCount -= __CountNames(count, names);
    __real_glDeleteTextures(count, names);
}

WRAP_NAMES(glGenBuffers, ADD)
{
    __real_glGenBuffers(count, names);
    g_objectCount += __CountNames(count, names);
}

WRAP_NAMES(glDeleteBuffers, REMOVE)
{
    g_objectCount -= __CountNames(count, names);
    __real_glDeleteBuffers(count, names);
}

WRAP_NAMES(glGenVertexArrays, ADD)
{
    __real_glGenVertexArrays(count, names);
    g_objectCount += __CountNames(count, names);
}

WRAP_NAMES(glDeleteVertexArrays, REMOVE)
{
    g_objectCount -= __CountNames(count, names);
    __real_glDeleteVertexArrays(count, names);
}

GLuint __real_glCreateShader(GLenum type);
GLuint __real_glCreateProgram(void);
void   __real_glDeleteShader(GLuint shader);
void   __real_glDeleteProgram(GLuint program);
void   __real_glShaderSource(GLuint shader, GLsizei count, const GLchar* const* text, const GLint* length);
void   __real_glGetProgramiv(GLuint program, GLenum name, GLint* value);
void   __real_glGetIntegerv(GLenum name, GLint* value);
void   __real_glGetShaderInfoLog(GLuint shader, GLsizei size, GLsizei* length, GLchar* text);
void   __real_glGetProgramInfoLog(GLuint program, GLsizei size, GLsizei* length, GLchar* text);
GLint  __real_glGetUniformLocation(GLuint program, const GLchar* name);

GLuint
__wrap_glCreateShader(GLenum type)
{
    GLuint shader = __real_glCreateShader(type);
    g_objectCount += shader != 0;
    return shader;
}

GLuint
__wrap_glCreateProgram(void)
{
    GLuint program = __real_glCreateProgram();
    g_objectCount += program != 0;
    return program;
}

void
__wrap_glDeleteShader(GLuint shader)
{
    g_objectCount -= shader != 0;
    __real_glDeleteShader(shader);
}

void
__wrap_glDeleteProgram(GLuint program)
{
    g_objectCount -= program != 0;
    __real_glDeleteProgram(program);
}

/**
 * Counts down to the call that shall fail. Returns 1 for that call only.
 */
static int
__IsFaultDue(enum ShaderFault fault)
{
    return g_shaderFault == fault && g_shaderFaultIndex-- == 0;
}

void
__wrap_glShaderSource(GLuint shader, GLsizei count, const GLchar* const* text, const GLint* length)
{
    static const GLchar* const broken = "this is no shader";

    if (__IsFaultDue(SHADER_FAULT_COMPILE)) {
        __real_glShaderSource(shader, 1, &broken, NULL);
        return;
    }
    __real_glShaderSource(shader, count, text, length);
}

void
__wrap_glGetProgramiv(GLuint program, GLenum name, GLint* value)
{
    __real_glGetProgramiv(program, name, value);
    if (name == GL_LINK_STATUS && __IsFaultDue(SHADER_FAULT_LINK)) {
        *value = GL_FALSE;
    }
}

void
__wrap_glGetIntegerv(GLenum name, GLint* value)
{
    __real_glGetIntegerv(name, value);
    if (name == GL_MAX_TEXTURE_SIZE && __IsFaultDue(SHADER_FAULT_LARGEST_TEXTURE)) {
        *value = 0;
    }
}

GLint
__wrap_glGetUniformLocation(GLuint program, const GLchar* name)
{
    if (__IsFaultDue(SHADER_FAULT_UNIFORM)) {
        return -1;
    }
    return __real_glGetUniformLocation(program, name);
}

// The text of a real driver is not known here, so both logs return a fixed one
void
__wrap_glGetShaderInfoLog(GLuint shader, GLsizei size, GLsizei* length, GLchar* text)
{
    __real_glGetShaderInfoLog(shader, size, length, text);
    snprintf(text, (size_t)size, "%s", DRIVER_MESSAGE);
}

void
__wrap_glGetProgramInfoLog(GLuint program, GLsizei size, GLsizei* length, GLchar* text)
{
    __real_glGetProgramInfoLog(program, size, length, text);
    snprintf(text, (size_t)size, "%s", DRIVER_MESSAGE);
}

// ---------------------------------------------------------------------------------------------
// Capture of the log. The canvas logs to stderr on this host.

static int g_savedStderr = -1;
static int g_captureFile = -1;

static void
__RequireHost(int condition, const char* what)
{
    if (!condition) {
        printf("FAIL host: %s\n", what);
        exit(EXIT_FAILURE);
    }
}

static void
__BeginLogCapture(void)
{
    fflush(stderr);
    g_captureFile = memfd_create("canvas-log", 0);
    __RequireHost(g_captureFile >= 0, "memfd_create");
    g_savedStderr = dup(STDERR_FILENO);
    __RequireHost(g_savedStderr >= 0, "dup");
    __RequireHost(dup2(g_captureFile, STDERR_FILENO) >= 0, "dup2");
}

/**
 * Ends the capture. Returns 1 if the log holds the text.
 */
static int
__EndLogCapture(const char* text)
{
    char    log[8192] = { 0 };
    ssize_t length;

    fflush(stderr);
    __RequireHost(dup2(g_savedStderr, STDERR_FILENO) >= 0, "dup2");
    length = pread(g_captureFile, &log[0], sizeof(log) - 1, 0);
    __RequireHost(length >= 0, "pread");
    __RequireHost(close(g_captureFile) == 0 && close(g_savedStderr) == 0, "close");
    g_captureFile = -1;
    return strstr(&log[0], text) != NULL;
}

/**
 * Names the case when a sanitizer ends the program. The report of the sanitizer can be in the
 * captured log, so that is printed as well.
 */
static void
__OnSanitizerEnd(void)
{
    char    log[8192];
    ssize_t length;

    printf("FAIL %s: a sanitizer ended the test\n", g_caseName);
    fflush(stdout);
    if (g_captureFile < 0) {
        return;
    }
    length = pread(g_captureFile, &log[0], sizeof(log), 0);
    if (length > 0 && write(g_savedStderr, &log[0], (size_t)length) != length) {
        printf("the captured log could not be printed\n");
    }
}

// ---------------------------------------------------------------------------------------------
// The framebuffer and its pixels

/**
 * Gives the bound framebuffer an image of the given size.
 */
static void
__SetFramebufferSize(int width, int height)
{
    glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, width, height);
    __RequireHost(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE, "framebuffer");
    g_framebufferHeight = height;
}

static void
__ReadPixel(int x, int y, uint8_t pixel[4])
{
    glReadPixels(x, g_framebufferHeight - 1 - y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
}

/**
 * Compares one pixel. The screen starts opaque and every blend keeps it opaque, so the alpha
 * is always checked as well.
 */
static void
__CheckPixel(int x, int y, Color_t color, int tolerance, int line)
{
    uint8_t pixel[4] = { 0 };

    __ReadPixel(x, y, pixel);
    if (abs(pixel[0] - color.Red) > tolerance || abs(pixel[1] - color.Green) > tolerance ||
        abs(pixel[2] - color.Blue) > tolerance || abs(pixel[3] - 255) > tolerance) {
        printf("FAIL %s: line %i: pixel %i, %i is %i %i %i %i and not %i %i %i 255\n",
            g_caseName, line, x, y, pixel[0], pixel[1], pixel[2], pixel[3],
            color.Red, color.Green, color.Blue);
        g_caseFailures++;
    }
}

static void
__BeginFrame(vioarr_canvas_t* canvas)
{
    vioarr_canvas_begin_frame(canvas, SCREEN_WIDTH, SCREEN_HEIGHT, SCREEN_WIDTH, SCREEN_HEIGHT);
}

/**
 * Writes a pixel of the shared picture in the format A8B8G8R8.
 */
static void
__SetPicturePixel(int strideInPixels, int x, int y, Color_t color, int alpha)
{
    uint8_t* pixel = &g_pixels[(y * strideInPixels + x) * 4];

    pixel[0] = (uint8_t)color.Red;
    pixel[1] = (uint8_t)color.Green;
    pixel[2] = (uint8_t)color.Blue;
    pixel[3] = (uint8_t)alpha;
}

static void
__FillPicture(int strideInPixels, int height, Color_t color, int alpha)
{
    for (int y = 0; y < height; y++) {
        for (int x = 0; x < strideInPixels; x++) {
            __SetPicturePixel(strideInPixels, x, y, color, alpha);
        }
    }
}

/**
 * Every pixel of this picture has another colour, so a wrong place can not go unnoticed.
 */
static Color_t
__PlaceColor(int x, int y)
{
    return COLOR(40 + x * 25, 30 + y * 35, 200 - x * 10);
}

static void
__FillPictureByPlace(int width, int height)
{
    for (int y = 0; y < height; y++) {
        for (int x = 0; x < width; x++) {
            __SetPicturePixel(width, x, y, __PlaceColor(x, y), 255);
        }
    }
}

/**
 * Creates a texture with the shared picture, whose rows have no gap.
 */
static vioarr_texture_t*
__CreatePictureTexture(vioarr_canvas_t* canvas, int width, int height, unsigned int flags)
{
    vioarr_texture_t* texture = vioarr_texture_create(canvas, width, height,
        WM_PIXEL_FORMAT_A8B8G8R8, flags);

    __RequireHost(texture != NULL, "a texture for a case could not be created");
    CHECK(vioarr_texture_update(texture, RECT(0, 0, width, height), &g_pixels[0], width * 4) == 0);
    return texture;
}

static vioarr_texture_t*
__CreateColorTexture(vioarr_canvas_t* canvas, Color_t color, int alpha)
{
    __FillPicture(4, 4, color, alpha);
    return __CreatePictureTexture(canvas, 4, 4, 0);
}

// ---------------------------------------------------------------------------------------------
// The cases

static void
__TestTexturePlace(vioarr_canvas_t* canvas)
{
    vioarr_texture_t* texture;

    __FillPictureByPlace(8, 6);
    texture = __CreatePictureTexture(canvas, 8, 6, 0);

    __BeginFrame(canvas);
    vioarr_canvas_draw_texture(canvas, texture, RECT(20, 10, 8, 6), 1.0f);
    CHECK(vioarr_canvas_end_frame(canvas) == 0);

    CHECK_PIXEL(20, 10, __PlaceColor(0, 0), ROUNDING);
    CHECK_PIXEL(27, 10, __PlaceColor(7, 0), ROUNDING);
    CHECK_PIXEL(20, 15, __PlaceColor(0, 5), ROUNDING);
    CHECK_PIXEL(27, 15, __PlaceColor(7, 5), ROUNDING);
    CHECK_PIXEL(24, 13, __PlaceColor(4, 3), ROUNDING);

    CHECK_PIXEL(19, 13, BLACK, EXACT);
    CHECK_PIXEL(28, 13, BLACK, EXACT);
    CHECK_PIXEL(24, 9, BLACK, EXACT);
    CHECK_PIXEL(24, 16, BLACK, EXACT);
    vioarr_texture_destroy(canvas, texture);
}

static void
__TestTextureScaled(vioarr_canvas_t* canvas)
{
    vioarr_texture_t* texture;

    // The outer half of an edge texel has the colour of that texel, as there is no texel
    // beyond it that could be mixed in. The middle lies between both and is an even mix.
    __SetPicturePixel(2, 0, 0, RED, 255);
    __SetPicturePixel(2, 1, 0, BLUE, 255);
    texture = __CreatePictureTexture(canvas, 2, 1, 0);

    __BeginFrame(canvas);
    vioarr_canvas_draw_texture(canvas, texture, RECT(30, 40, 41, 20), 1.0f);
    CHECK(vioarr_canvas_end_frame(canvas) == 0);

    CHECK_PIXEL(30, 40, RED, ROUNDING);
    CHECK_PIXEL(38, 59, RED, ROUNDING);
    CHECK_PIXEL(62, 40, BLUE, ROUNDING);
    CHECK_PIXEL(70, 59, BLUE, ROUNDING);
    CHECK_PIXEL(50, 50, COLOR(128, 0, 128), ROUNDING);
    CHECK_PIXEL(29, 50, BLACK, EXACT);
    CHECK_PIXEL(71, 50, BLACK, EXACT);
    CHECK_PIXEL(50, 60, BLACK, EXACT);
    vioarr_texture_destroy(canvas, texture);

    // the same from top to bottom
    __SetPicturePixel(1, 0, 0, RED, 255);
    __SetPicturePixel(1, 0, 1, BLUE, 255);
    texture = __CreatePictureTexture(canvas, 1, 2, 0);

    __BeginFrame(canvas);
    vioarr_canvas_draw_texture(canvas, texture, RECT(40, 30, 20, 41), 1.0f);
    CHECK(vioarr_canvas_end_frame(canvas) == 0);

    CHECK_PIXEL(40, 30, RED, ROUNDING);
    CHECK_PIXEL(59, 70, BLUE, ROUNDING);
    CHECK_PIXEL(50, 50, COLOR(128, 0, 128), ROUNDING);
    vioarr_texture_destroy(canvas, texture);
}

/**
 * Draws one pixel value in the given format over a red background.
 */
static void
__DrawFormat(vioarr_canvas_t* canvas, enum wm_pixel_format format, uint32_t value)
{
    vioarr_texture_t* background = __CreateColorTexture(canvas, RED, 255);
    vioarr_texture_t* texture    = vioarr_texture_create(canvas, 1, 1, format, 0);
    // the formats name the bytes of a little endian value from the highest to the lowest
    uint8_t           pixel[4]   = {
        (uint8_t)value, (uint8_t)(value >> 8), (uint8_t)(value >> 16), (uint8_t)(value >> 24)
    };

    CHECK(texture != NULL);
    if (texture == NULL) {
        vioarr_texture_destroy(canvas, background);
        return;
    }
    CHECK(vioarr_texture_update(texture, RECT(0, 0, 1, 1), &pixel[0], 4) == 0);

    __BeginFrame(canvas);
    vioarr_canvas_draw_texture(canvas, background, RECT(0, 0, SCREEN_WIDTH, SCREEN_HEIGHT), 1.0f);
    vioarr_canvas_draw_texture(canvas, texture, RECT(10, 10, 4, 4), 1.0f);
    CHECK(vioarr_canvas_end_frame(canvas) == 0);
    vioarr_texture_destroy(canvas, texture);
    vioarr_texture_destroy(canvas, background);
}

static void
__TestFormats(vioarr_canvas_t* canvas)
{
    static const struct {
        enum wm_pixel_format Format;
        uint32_t             Opaque;
        uint32_t             Half;
    } formats[] = {
        // the colour is red 0x40, green 0x80 and blue 0xC0, and half has the alpha 0x80
        { WM_PIXEL_FORMAT_A8R8G8B8, 0xFF4080C0, 0x804080C0 },
        { WM_PIXEL_FORMAT_A8B8G8R8, 0xFFC08040, 0x80C08040 },
        { WM_PIXEL_FORMAT_R8G8B8A8, 0x4080C0FF, 0x4080C080 },
        { WM_PIXEL_FORMAT_B8G8R8A8, 0xC08040FF, 0xC0804080 }
    };

    for (size_t i = 0; i < sizeof(formats) / sizeof(formats[0]); i++) {
        __DrawFormat(canvas, formats[i].Format, formats[i].Opaque);
        CHECK_PIXEL(12, 12, COLOR(0x40, 0x80, 0xC0), ROUNDING);

        // half of the colour, and the other half of the red background
        __DrawFormat(canvas, formats[i].Format, formats[i].Half);
        CHECK_PIXEL(12, 12, COLOR(0x20 + 127, 0x40, 0x60), ROUNDING);
    }
}

/**
 * The unused byte is zero here. The background must not show through.
 */
static void
__TestFormatsWithoutAlpha(vioarr_canvas_t* canvas)
{
    __DrawFormat(canvas, WM_PIXEL_FORMAT_X8R8G8B8, 0x004080C0);
    CHECK_PIXEL(12, 12, COLOR(0x40, 0x80, 0xC0), ROUNDING);
    __DrawFormat(canvas, WM_PIXEL_FORMAT_X8B8G8R8, 0x00C08040);
    CHECK_PIXEL(12, 12, COLOR(0x40, 0x80, 0xC0), ROUNDING);
}

static void
__TestUnknownFormat(vioarr_canvas_t* canvas)
{
    int textures    = g_textureCount;
    int allocations = g_allocationCount;

    __BeginLogCapture();
    CHECK(vioarr_texture_create(canvas, 4, 4, (enum wm_pixel_format)6, 0) == NULL);
    CHECK(__EndLogCapture("unknown pixel format 6"));

    __BeginLogCapture();
    CHECK(vioarr_texture_create(canvas, 4, 4, (enum wm_pixel_format)-1, 0) == NULL);
    CHECK(__EndLogCapture("unknown pixel format -1"));
    CHECK(g_textureCount == textures);
    CHECK(g_allocationCount == allocations);
}

/**
 * The canvas itself must refuse the size. GL refuses a negative one and takes zero without an
 * error, so both the result and the message are checked.
 */
static void
__CheckSizeRefused(vioarr_canvas_t* canvas, int width, int height)
{
    vioarr_texture_t* texture;

    __BeginLogCapture();
    texture = vioarr_texture_create(canvas, width, height, WM_PIXEL_FORMAT_A8B8G8R8, 0);
    CHECK(__EndLogCapture("invalid size"));
    CHECK(texture == NULL);
    vioarr_texture_destroy(canvas, texture);
}

static void
__TestTextureSizeRefused(vioarr_canvas_t* canvas)
{
    int   textures = g_textureCount;
    GLint largest  = 0;

    // one side at a time, so that each side needs its own check
    __CheckSizeRefused(canvas, 0, 4);
    __CheckSizeRefused(canvas, -1, 4);
    __CheckSizeRefused(canvas, 4, 0);
    __CheckSizeRefused(canvas, 4, -1);

    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &largest);
    __BeginLogCapture();
    CHECK(largest > 0 && vioarr_canvas_largest_texture(canvas) == largest);
    CHECK(vioarr_texture_create(canvas, largest + 1, 1, WM_PIXEL_FORMAT_A8B8G8R8, 0) == NULL);
    CHECK(__EndLogCapture("creating a texture"));

    __BeginLogCapture();
    g_allocationFails = 1;
    CHECK(vioarr_texture_create(canvas, 4, 4, WM_PIXEL_FORMAT_A8B8G8R8, 0) == NULL);
    g_allocationFails = 0;
    CHECK(__EndLogCapture("out of memory"));
    CHECK(g_textureCount == textures);
}

static void
__TestBlending(vioarr_canvas_t* canvas)
{
    vioarr_texture_t* green = __CreateColorTexture(canvas, GREEN, 128);
    vioarr_texture_t* red   = __CreateColorTexture(canvas, RED, 128);

    __BeginFrame(canvas);
    vioarr_canvas_draw_texture(canvas, green, RECT(10, 10, 20, 20), 1.0f);
    vioarr_canvas_draw_texture(canvas, red, RECT(20, 10, 20, 20), 1.0f);
    CHECK(vioarr_canvas_end_frame(canvas) == 0);

    CHECK_PIXEL(15, 20, COLOR(0, 128, 0), ROUNDING);
    CHECK_PIXEL(35, 20, COLOR(128, 0, 0), ROUNDING);
    // the upper layer hides half of the lower one
    CHECK_PIXEL(25, 20, COLOR(128, 64, 0), ROUNDING);
    vioarr_texture_destroy(canvas, green);
    vioarr_texture_destroy(canvas, red);
}

static void
__TestDrawAlpha(vioarr_canvas_t* canvas)
{
    vioarr_texture_t* white = __CreateColorTexture(canvas, WHITE, 255);
    vioarr_texture_t* blue  = __CreateColorTexture(canvas, BLUE, 255);

    __BeginFrame(canvas);
    vioarr_canvas_draw_texture(canvas, white, RECT(0, 0, 60, 60), 1.0f);
    vioarr_canvas_draw_texture(canvas, blue, RECT(10, 10, 10, 10), 0.25f);
    vioarr_canvas_draw_texture(canvas, blue, RECT(30, 10, 10, 10), 0.0f);
    vioarr_canvas_draw_texture(canvas, blue, RECT(70, 10, 10, 10), 0.25f);
    CHECK(vioarr_canvas_end_frame(canvas) == 0);

    CHECK_PIXEL(15, 15, COLOR(191, 191, 255), ROUNDING);
    CHECK_PIXEL(35, 15, WHITE, ROUNDING);
    // over black, as the white background hides a blue that is too strong
    CHECK_PIXEL(75, 15, COLOR(0, 0, 64), ROUNDING);
    vioarr_texture_destroy(canvas, white);
    vioarr_texture_destroy(canvas, blue);
}

static void
__TestFlip(vioarr_canvas_t* canvas)
{
    vioarr_texture_t* texture;

    __FillPictureByPlace(3, 4);
    texture = __CreatePictureTexture(canvas, 3, 4, VIOARR_TEXTURE_FLIP_Y);

    __BeginFrame(canvas);
    vioarr_canvas_draw_texture(canvas, texture, RECT(50, 50, 3, 4), 1.0f);
    CHECK(vioarr_canvas_end_frame(canvas) == 0);

    for (int y = 0; y < 4; y++) {
        for (int x = 0; x < 3; x++) {
            CHECK_PIXEL(50 + x, 50 + y, __PlaceColor(x, 3 - y), ROUNDING);
        }
    }
    vioarr_texture_destroy(canvas, texture);
}

/**
 * Uploads a part of a picture whose rows are longer than the texture. The end of each row is
 * white, which must never show. The rest of the texture must keep its colour.
 */
static void
__TestPartialUpdate(vioarr_canvas_t* canvas)
{
    vioarr_texture_t* texture;
    const int         stride = 11;

    __FillPicture(6, 5, RED, 255);
    texture = __CreatePictureTexture(canvas, 6, 5, 0);

    __FillPicture(stride, 5, WHITE, 255);
    for (int y = 0; y < 5; y++) {
        for (int x = 0; x < 6; x++) {
            __SetPicturePixel(stride, x, y, __PlaceColor(x, y), 255);
        }
    }
    CHECK(vioarr_texture_update(texture, RECT(2, 1, 3, 2), &g_pixels[0], stride * 4) == 0);

    __BeginFrame(canvas);
    vioarr_canvas_draw_texture(canvas, texture, RECT(0, 0, 6, 5), 1.0f);
    CHECK(vioarr_canvas_end_frame(canvas) == 0);

    for (int y = 0; y < 5; y++) {
        for (int x = 0; x < 6; x++) {
            int isUpdated = x >= 2 && x < 5 && y >= 1 && y < 3;
            CHECK_PIXEL(x, y, isUpdated ? __PlaceColor(x, y) : RED, ROUNDING);
        }
    }
    vioarr_texture_destroy(canvas, texture);
}

/**
 * An upload without a gap that follows one with a gap must not use the old stride.
 */
static void
__TestStrideChange(vioarr_canvas_t* canvas)
{
    vioarr_texture_t* texture = vioarr_texture_create(canvas, 5, 4, WM_PIXEL_FORMAT_A8B8G8R8, 0);

    __RequireHost(texture != NULL, "a texture for a case could not be created");
    __FillPicture(9, 4, WHITE, 255);
    CHECK(vioarr_texture_update(texture, RECT(0, 0, 5, 4), &g_pixels[0], 9 * 4) == 0);
    __FillPictureByPlace(5, 4);
    CHECK(vioarr_texture_update(texture, RECT(0, 0, 5, 4), &g_pixels[0], 5 * 4) == 0);

    __BeginFrame(canvas);
    vioarr_canvas_draw_texture(canvas, texture, RECT(0, 0, 5, 4), 1.0f);
    CHECK(vioarr_canvas_end_frame(canvas) == 0);
    for (int y = 0; y < 4; y++) {
        CHECK_PIXEL(0, y, __PlaceColor(0, y), ROUNDING);
        CHECK_PIXEL(4, y, __PlaceColor(4, y), ROUNDING);
    }
    vioarr_texture_destroy(canvas, texture);
}

/**
 * The canvas itself must refuse the update. GL would refuse some of them as well, but only
 * after the canvas has computed an address outside of the picture, so the message is checked.
 */
static void
__CheckUpdateRefused(vioarr_texture_t* texture, const vioarr_rect_t* rectangle, int stride,
    const char* message)
{
    __BeginLogCapture();
    CHECK(vioarr_texture_update(texture, rectangle, &g_pixels[0], stride) == -1);
    CHECK(__EndLogCapture(message));
}

static void
__TestUpdateRefused(vioarr_canvas_t* canvas)
{
    const char*       outside = "is not inside the texture";
    const char*       stride  = "invalid stride";
    vioarr_texture_t* texture = __CreateColorTexture(canvas, GREEN, 255);

    __FillPicture(16, 16, RED, 255);
    __CheckUpdateRefused(texture, RECT(-1, 0, 2, 2), 16, outside);
    __CheckUpdateRefused(texture, RECT(0, -1, 2, 2), 16, outside);
    __CheckUpdateRefused(texture, RECT(3, 0, 2, 2), 16, outside);
    __CheckUpdateRefused(texture, RECT(0, 3, 2, 2), 16, outside);
    __CheckUpdateRefused(texture, RECT(0, 0, 0, 2), 16, outside);
    __CheckUpdateRefused(texture, RECT(0, 0, 2, 0), 16, outside);
    __CheckUpdateRefused(texture, RECT(1, 1, INT32_MAX, 1), 16, outside);

    __CheckUpdateRefused(texture, RECT(0, 0, 2, 2), 12, stride);
    __CheckUpdateRefused(texture, RECT(0, 0, 2, 2), 18, stride);
    __CheckUpdateRefused(texture, RECT(0, 0, 2, 2), -16, stride);

    __BeginFrame(canvas);
    vioarr_canvas_draw_texture(canvas, texture, RECT(0, 0, 4, 4), 1.0f);
    CHECK(vioarr_canvas_end_frame(canvas) == 0);
    CHECK_PIXEL(0, 0, GREEN, ROUNDING);
    CHECK_PIXEL(3, 3, GREEN, ROUNDING);
    vioarr_texture_destroy(canvas, texture);
}

/**
 * Returns what is left of a white background at the centre of a pixel.
 *
 * The shadow is a black box of the size of the window, two units lower, with an opacity of
 * 128 of 255. Its edge fades over ten units, five on each side of the outline.
 */
static Color_t
__ShadowColor(const vioarr_rect_t* window, float radius, int x, int y)
{
    // the box without its rounded border. All of its outline has the same distance to it.
    float left     = (float)window->x + radius;
    float right    = (float)(window->x + window->width) - radius;
    float top      = (float)window->y + 2.0f + radius;
    float bottom   = (float)(window->y + window->height) + 2.0f - radius;
    float pointX   = (float)x + 0.5f;
    float pointY   = (float)y + 0.5f;
    float outsideX = fmaxf(fmaxf(left - pointX, pointX - right), 0.0f);
    float outsideY = fmaxf(fmaxf(top - pointY, pointY - bottom), 0.0f);
    float distance = hypotf(outsideX, outsideY) - radius;
    float opacity;
    int   level;

    if (outsideX == 0.0f && outsideY == 0.0f) {
        distance -= fminf(fminf(pointX - left, right - pointX), fminf(pointY - top, bottom - pointY));
    }
    opacity = (5.0f - distance) / 10.0f;
    opacity = fminf(fmaxf(opacity, 0.0f), 1.0f) * 128.0f / 255.0f;
    level   = (int)lroundf(255.0f * (1.0f - opacity));
    return COLOR(level, level, level);
}

static int
__IsInside(const vioarr_rect_t* rectangle, int x, int y)
{
    return x >= rectangle->x && x < rectangle->x + rectangle->width &&
        y >= rectangle->y && y < rectangle->y + rectangle->height;
}

static void
__DrawShadow(vioarr_canvas_t* canvas, const vioarr_rect_t* window, const vioarr_rect_t* area, float radius)
{
    vioarr_texture_t* white = __CreateColorTexture(canvas, WHITE, 255);

    __BeginFrame(canvas);
    vioarr_canvas_draw_texture(canvas, white, RECT(0, 0, SCREEN_WIDTH, SCREEN_HEIGHT), 1.0f);
    vioarr_canvas_draw_shadow(canvas, window, area, radius);
    CHECK(vioarr_canvas_end_frame(canvas) == 0);
    vioarr_texture_destroy(canvas, white);
}

/**
 * Compares every pixel of the screen with the shadow that is expected there.
 */
static void
__CheckShadow(const vioarr_rect_t* window, const vioarr_rect_t* area, float radius)
{
    int failures = g_caseFailures;

    // one wrong pixel is enough for the log
    for (int y = 0; y < SCREEN_HEIGHT && g_caseFailures == failures; y++) {
        for (int x = 0; x < SCREEN_WIDTH && g_caseFailures == failures; x++) {
            int isShadow = __IsInside(area, x, y) && !__IsInside(window, x, y);
            CHECK_PIXEL(x, y, isShadow ? __ShadowColor(window, radius, x, y) : WHITE, ROUNDING);
        }
    }
}

static void
__TestShadow(vioarr_canvas_t* canvas)
{
    // the area is the one that the terminal and the launcher ask for
    const vioarr_rect_t* window = RECT(40, 30, 41, 24);
    const vioarr_rect_t* area   = RECT(30, 20, 61, 54);
    uint8_t              left[4];
    uint8_t              right[4];
    int                  last   = 0;

    __DrawShadow(canvas, window, area, 0.0f);

    // It is darkest at the window and gets lighter to the left, until nothing is left. The
    // same distance on the other side has the same value.
    for (int distance = 1; distance <= 10; distance++) {
        __ReadPixel(40 - distance, 44, left);
        __ReadPixel(80 + distance, 44, right);
        CHECK(distance > 5 || left[0] > last);
        CHECK(abs(left[0] - right[0]) <= ROUNDING);
        last = left[0];
    }
    CHECK_PIXEL(34, 44, WHITE, EXACT);
    CHECK_PIXEL(86, 44, WHITE, EXACT);
    CHECK_PIXEL(30, 20, WHITE, EXACT);

    // the shadow is lower than the window, so there is more of it below than above
    __ReadPixel(60, 29, left);
    __ReadPixel(60, 54, right);
    CHECK(right[0] + 20 < left[0]);

    // nothing inside the window
    CHECK_PIXEL(40, 30, WHITE, EXACT);
    CHECK_PIXEL(80, 30, WHITE, EXACT);
    CHECK_PIXEL(40, 53, WHITE, EXACT);
    CHECK_PIXEL(80, 53, WHITE, EXACT);
    CHECK_PIXEL(60, 42, WHITE, EXACT);
    __CheckShadow(window, area, 0.0f);
}

static void
__TestShadowRounded(vioarr_canvas_t* canvas)
{
    const vioarr_rect_t* window = RECT(30, 20, 60, 40);
    const vioarr_rect_t* area   = RECT(20, 10, 80, 70);

    __DrawShadow(canvas, window, area, 12.0f);
    __CheckShadow(window, area, 12.0f);
}

/**
 * A small area cuts the shadow off.
 */
static void
__TestShadowArea(vioarr_canvas_t* canvas)
{
    const vioarr_rect_t* window = RECT(40, 30, 40, 24);
    const vioarr_rect_t* area   = RECT(38, 40, 10, 16);

    __DrawShadow(canvas, window, area, 0.0f);
    __CheckShadow(window, area, 0.0f);
}

static void
__TestTextureDestroy(vioarr_canvas_t* canvas)
{
    vioarr_texture_t* red         = __CreateColorTexture(canvas, RED, 255);
    vioarr_texture_t* green       = __CreateColorTexture(canvas, GREEN, 255);
    vioarr_texture_t* blue        = __CreateColorTexture(canvas, BLUE, 255);
    int               textures    = g_textureCount;
    int               allocations = g_allocationCount;

    // the green one is in the middle of the list
    vioarr_texture_destroy(canvas, green);
    vioarr_texture_destroy(canvas, NULL);
    CHECK(g_textureCount == textures - 1);
    CHECK(g_allocationCount == allocations - 1);

    __BeginFrame(canvas);
    vioarr_canvas_draw_texture(canvas, red, RECT(0, 0, 10, 10), 1.0f);
    vioarr_canvas_draw_texture(canvas, blue, RECT(20, 0, 10, 10), 1.0f);
    CHECK(vioarr_canvas_end_frame(canvas) == 0);
    CHECK_PIXEL(5, 5, RED, ROUNDING);
    CHECK_PIXEL(25, 5, BLUE, ROUNDING);

    vioarr_texture_destroy(canvas, red);
    vioarr_texture_destroy(canvas, blue);
    CHECK(g_textureCount == textures - 3);
}

/**
 * Nothing of the frame before may be left, and the empty screen is black.
 */
static void
__TestFrameClear(vioarr_canvas_t* canvas)
{
    vioarr_texture_t* white = __CreateColorTexture(canvas, WHITE, 255);

    __BeginFrame(canvas);
    vioarr_canvas_draw_texture(canvas, white, RECT(0, 0, SCREEN_WIDTH, SCREEN_HEIGHT), 1.0f);
    CHECK(vioarr_canvas_end_frame(canvas) == 0);
    CHECK_PIXEL(64, 48, WHITE, ROUNDING);

    __BeginFrame(canvas);
    CHECK(vioarr_canvas_end_frame(canvas) == 0);
    CHECK_PIXEL(0, 0, BLACK, EXACT);
    CHECK_PIXEL(64, 48, BLACK, EXACT);
    CHECK_PIXEL(SCREEN_WIDTH - 1, SCREEN_HEIGHT - 1, BLACK, EXACT);
    vioarr_texture_destroy(canvas, white);
}

static void
__TestSizeChange(vioarr_canvas_t* canvas)
{
    vioarr_texture_t* texture = __CreateColorTexture(canvas, GREEN, 255);

    __BeginFrame(canvas);
    CHECK(vioarr_canvas_end_frame(canvas) == 0);

    // a larger screen, with a rectangle in its last corner
    __SetFramebufferSize(200, 150);
    vioarr_canvas_begin_frame(canvas, 200, 150, 200, 150);
    vioarr_canvas_draw_texture(canvas, texture, RECT(190, 145, 10, 5), 1.0f);
    CHECK(vioarr_canvas_end_frame(canvas) == 0);
    CHECK_PIXEL(190, 145, GREEN, ROUNDING);
    CHECK_PIXEL(199, 149, GREEN, ROUNDING);
    CHECK_PIXEL(189, 147, BLACK, EXACT);
    CHECK_PIXEL(195, 144, BLACK, EXACT);

    // two pixels for one unit of the screen
    vioarr_canvas_begin_frame(canvas, 200, 150, 100, 75);
    vioarr_canvas_draw_texture(canvas, texture, RECT(10, 20, 5, 10), 1.0f);
    CHECK(vioarr_canvas_end_frame(canvas) == 0);
    CHECK_PIXEL(20, 40, GREEN, ROUNDING);
    CHECK_PIXEL(29, 59, GREEN, ROUNDING);
    CHECK_PIXEL(19, 50, BLACK, EXACT);
    CHECK_PIXEL(30, 50, BLACK, EXACT);
    CHECK_PIXEL(25, 60, BLACK, EXACT);

    __SetFramebufferSize(SCREEN_WIDTH, SCREEN_HEIGHT);
    vioarr_texture_destroy(canvas, texture);
}

static void
__TestFrameError(vioarr_canvas_t* canvas)
{
    __BeginFrame(canvas);
    glEnable(0xFFFF);
    __BeginLogCapture();
    CHECK(vioarr_canvas_end_frame(canvas) == -1);
    CHECK(__EndLogCapture("gl error 0x500 from drawing a frame"));

    __BeginFrame(canvas);
    CHECK(vioarr_canvas_end_frame(canvas) == 0);
}

/**
 * The canvas must free everything it made, and the textures that are still there with it.
 */
static void
__TestCanvasDestroy(vioarr_canvas_t* unused)
{
    int              objects     = g_objectCount;
    int              textures    = g_textureCount;
    int              allocations = g_allocationCount;
    vioarr_canvas_t* canvas      = vioarr_canvas_create();

    (void)unused;
    __RequireHost(canvas != NULL, "a second canvas could not be created");
    (void)__CreateColorTexture(canvas, RED, 255);
    (void)__CreateColorTexture(canvas, GREEN, 255);
    CHECK(g_objectCount > objects);
    CHECK(g_textureCount == textures + 2);

    vioarr_canvas_destroy(canvas);
    vioarr_canvas_destroy(NULL);
    CHECK(g_objectCount == objects);
    CHECK(g_textureCount == textures);
    CHECK(g_allocationCount == allocations);
}

/**
 * Lets the call with the given index fail while a canvas is created.
 */
static void
__CheckShaderFault(enum ShaderFault fault, int index, const char* message)
{
    int objects     = g_objectCount;
    int allocations = g_allocationCount;

    g_shaderFault      = fault;
    g_shaderFaultIndex = index;
    __BeginLogCapture();
    CHECK(vioarr_canvas_create() == NULL);
    CHECK(__EndLogCapture(message));
    g_shaderFault = SHADER_FAULT_NONE;

    CHECK(g_objectCount == objects);
    CHECK(g_allocationCount == allocations);
}

static void
__TestShaderCompile(vioarr_canvas_t* unused)
{
    (void)unused;
    // two programs with two shaders each
    for (int i = 0; i < 4; i++) {
        __CheckShaderFault(SHADER_FAULT_COMPILE, i, "did not compile: " DRIVER_MESSAGE);
    }
}

static void
__TestShaderLink(vioarr_canvas_t* unused)
{
    (void)unused;
    for (int i = 0; i < 2; i++) {
        __CheckShaderFault(SHADER_FAULT_LINK, i, "did not link: " DRIVER_MESSAGE);
    }
}

static void
__TestShaderUniform(vioarr_canvas_t* unused)
{
    (void)unused;
    // four uniforms of the texture program and eight of the shadow program
    for (int i = 0; i < 12; i++) {
        __CheckShaderFault(SHADER_FAULT_UNIFORM, i, "a shader has no uniform");
    }
}

/** Without this size no buffer of a client could be checked. */
static void
__TestNoLargestTexture(vioarr_canvas_t* unused)
{
    (void)unused;
    __CheckShaderFault(SHADER_FAULT_LARGEST_TEXTURE, 0, "the largest texture has the size 0");
}

/**
 * An error that the setup of a screen left behind must not stop the canvas.
 */
static void
__TestEarlierError(vioarr_canvas_t* unused)
{
    vioarr_canvas_t* canvas;

    (void)unused;
    glEnable(0xFFFF);
    __BeginLogCapture();
    canvas = vioarr_canvas_create();
    CHECK(__EndLogCapture("the setup of the screen"));
    CHECK(canvas != NULL);
    vioarr_canvas_destroy(canvas);

    __BeginLogCapture();
    g_allocationFails = 1;
    CHECK(vioarr_canvas_create() == NULL);
    g_allocationFails = 0;
    CHECK(__EndLogCapture("out of memory"));
}

static const struct {
    const char* Name;
    void      (*Function)(vioarr_canvas_t*);
} g_cases[] = {
    { "texture-place", __TestTexturePlace },
    { "texture-scaled", __TestTextureScaled },
    { "formats", __TestFormats },
    { "formats-without-alpha", __TestFormatsWithoutAlpha },
    { "unknown-format", __TestUnknownFormat },
    { "texture-size-refused", __TestTextureSizeRefused },
    { "blending", __TestBlending },
    { "draw-alpha", __TestDrawAlpha },
    { "flip", __TestFlip },
    { "partial-update", __TestPartialUpdate },
    { "stride-change", __TestStrideChange },
    { "update-refused", __TestUpdateRefused },
    { "shadow", __TestShadow },
    { "shadow-rounded", __TestShadowRounded },
    { "shadow-area", __TestShadowArea },
    { "texture-destroy", __TestTextureDestroy },
    { "frame-clear", __TestFrameClear },
    { "size-change", __TestSizeChange },
    { "frame-error", __TestFrameError },
    { "canvas-destroy", __TestCanvasDestroy },
    { "shader-compile", __TestShaderCompile },
    { "shader-link", __TestShaderLink },
    { "shader-uniform", __TestShaderUniform },
    { "no-largest-texture", __TestNoLargestTexture },
    { "earlier-error", __TestEarlierError }
};

/**
 * Makes a GL context current that has no window. The surfaceless platform is asked for by
 * name, so the desktop session of the host has no influence.
 */
static EGLDisplay
__CreateContext(EGLContext* contextOut)
{
#if defined(VIOARR_GL_ES)
    const EGLenum api                 = EGL_OPENGL_ES_API;
    const EGLint  renderable          = EGL_OPENGL_ES3_BIT;
    const EGLint  contextAttributes[] = {
        EGL_CONTEXT_MAJOR_VERSION, 3,
        EGL_CONTEXT_MINOR_VERSION, 0,
        EGL_NONE
    };
#else
    const EGLenum api                 = EGL_OPENGL_API;
    const EGLint  renderable          = EGL_OPENGL_BIT;
    const EGLint  contextAttributes[] = {
        EGL_CONTEXT_MAJOR_VERSION, 3,
        EGL_CONTEXT_MINOR_VERSION, 3,
        EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT,
        EGL_NONE
    };
#endif
    const EGLint configAttributes[] = {
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
        EGL_RENDERABLE_TYPE, renderable,
        EGL_NONE
    };
    EGLDisplay display;
    EGLConfig  config;
    EGLint     configCount = 0;

    display = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
    __RequireHost(display != EGL_NO_DISPLAY, "EGL has no surfaceless platform");
    __RequireHost(eglInitialize(display, NULL, NULL), "eglInitialize");
    __RequireHost(eglBindAPI(api), "eglBindAPI");
    __RequireHost(eglChooseConfig(display, configAttributes, &config, 1, &configCount) &&
        configCount == 1, "eglChooseConfig");
    *contextOut = eglCreateContext(display, config, EGL_NO_CONTEXT, contextAttributes);
    __RequireHost(*contextOut != EGL_NO_CONTEXT, "eglCreateContext");
    __RequireHost(eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, *contextOut),
        "eglMakeCurrent without a surface");
    return display;
}

int
main(void)
{
    EGLContext       context;
    EGLDisplay       display;
    GLuint           framebuffer;
    GLuint           renderbuffer;
    vioarr_canvas_t* canvas;
    size_t           caseCount = sizeof(g_cases) / sizeof(g_cases[0]);
    size_t           failed    = 0;

    __sanitizer_set_death_callback(__OnSanitizerEnd);
    display = __CreateContext(&context);
    printf("surfaceless EGL: %s, %s\n", glGetString(GL_VERSION), glGetString(GL_RENDERER));

    glGenFramebuffers(1, &framebuffer);
    glGenRenderbuffers(1, &renderbuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glBindRenderbuffer(GL_RENDERBUFFER, renderbuffer);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, renderbuffer);
    __SetFramebufferSize(SCREEN_WIDTH, SCREEN_HEIGHT);

    canvas = vioarr_canvas_create();
    if (canvas == NULL) {
        printf("FAIL canvas-create: the canvas could not be created\n");
        return EXIT_FAILURE;
    }

    for (size_t i = 0; i < caseCount; i++) {
        g_caseName     = g_cases[i].Name;
        g_caseFailures = 0;
        g_cases[i].Function(canvas);
        failed += g_caseFailures != 0;
    }
    vioarr_canvas_destroy(canvas);

    glDeleteRenderbuffers(1, &renderbuffer);
    glDeleteFramebuffers(1, &framebuffer);
    __RequireHost(eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT), "eglMakeCurrent");
    __RequireHost(eglDestroyContext(display, context), "eglDestroyContext");
    __RequireHost(eglTerminate(display), "eglTerminate");

    printf("%zu of %zu cases passed\n", caseCount - failed, caseCount);
    return failed == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
