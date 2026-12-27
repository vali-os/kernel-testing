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
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 *
 * A stand-in for GLES 2 for the board program gleswindow. See gl_standin.h.
 */

#include <assert.h>
#include <GLES2/gl2.h>
#include <math.h>
#include <stdbool.h>
#include <string.h>

#include "dri_frontend.h"
#include "gl_standin.h"

// The locations of the two uniforms.
#define __PLACEMENT 3
#define __COLOR     4

enum GlFault g_glFault;
const char*  g_glRenderer = "stand-in";

static struct {
    GLenum  Error;
    GLuint  NextName;
    GLfloat Clear[4];
    GLfloat Placement[4];
    GLfloat FirstPlacement[4];
    GLfloat Color[4];
    GLfloat Vertices[6];
    GLint   Scissor[4];
    bool    ScissorEnabled;
} g_gl;

void
GlStandinReset(void)
{
    memset(&g_gl, 0, sizeof(g_gl));
    g_gl.NextName = 1;
}

static uint32_t
__Word(
    const GLfloat color[4])
{
    uint32_t red = (uint32_t)lroundf(color[0] * 255.0f);
    uint32_t green = (uint32_t)lroundf(color[1] * 255.0f);
    uint32_t blue = (uint32_t)lroundf(color[2] * 255.0f);

    return g_glFault == GlFaultSwapped ? (blue << 16) | (green << 8) | red : (red << 16) | (green << 8) | blue;
}

/** Writes a pixel. y counts from the bottom, as OpenGL does. */
static void
__Put(
    struct DriFrontendTarget* target,
    uint32_t                  x,
    uint32_t                  y,
    uint32_t                  word)
{
    uint32_t row = g_glFault == GlFaultUpsideDown ? y : target->Height - 1U - y;

    if (g_glFault == GlFaultLastRows && row >= target->Height - 8U) {
        return;
    }
    target->Pixels[(size_t)row * target->Width + x] = word;
}

void
glClear(
    GLbitfield mask)
{
    struct DriFrontendTarget* target = DriFrontendDraw();
    uint32_t                  word = __Word(g_gl.Clear);
    uint32_t                  left = 0, bottom = 0, right, top;
    uint32_t                  x, y;

    assert(mask == GL_COLOR_BUFFER_BIT && target != NULL);
    right = target->Width;
    top = target->Height;
    if (g_gl.ScissorEnabled) {
        left = (uint32_t)g_gl.Scissor[0];
        bottom = (uint32_t)g_gl.Scissor[1];
        right = left + (uint32_t)g_gl.Scissor[2];
        top = bottom + (uint32_t)g_gl.Scissor[3];
        assert(right <= target->Width && top <= target->Height);
    }
    for (y = bottom; y < top; y++) {
        for (x = left; x < right; x++) {
            __Put(target, x, y, word);
        }
    }
}

static float
__Side(
    const float a[2],
    const float b[2],
    float       x,
    float       y)
{
    return (b[0] - a[0]) * (y - a[1]) - (b[1] - a[1]) * (x - a[0]);
}

void
glDrawArrays(
    GLenum  mode,
    GLint   first,
    GLsizei count)
{
    struct DriFrontendTarget* target = DriFrontendDraw();
    const GLfloat*            placement = g_glFault == GlFaultStill ? g_gl.FirstPlacement : g_gl.Placement;
    float                     corner[3][2];
    float                     low[2] = { 1e9f, 1e9f }, high[2] = { -1e9f, -1e9f };
    uint32_t                  x, y;
    int                       i;

    assert(mode == GL_TRIANGLES && first == 0 && count == 3 && target != NULL);
    if (g_glFault == GlFaultDraw) {
        g_gl.Error = GL_INVALID_OPERATION;
        return;
    }
    for (i = 0; i < 3; i++) {
        corner[i][0] = (placement[0] + g_gl.Vertices[i * 2] * placement[2] + 1.0f) / 2.0f * (float)target->Width;
        corner[i][1] = (placement[1] + g_gl.Vertices[i * 2 + 1] * placement[3] + 1.0f) / 2.0f * (float)target->Height;
        low[0] = fminf(low[0], corner[i][0]);
        low[1] = fminf(low[1], corner[i][1]);
        high[0] = fmaxf(high[0], corner[i][0]);
        high[1] = fmaxf(high[1], corner[i][1]);
    }
    for (y = (uint32_t)fmaxf(low[1], 0.0f); y < target->Height && (float)y < high[1]; y++) {
        for (x = (uint32_t)fmaxf(low[0], 0.0f); x < target->Width && (float)x < high[0]; x++) {
            float centerX = (float)x + 0.5f, centerY = (float)y + 0.5f;
            float a = __Side(corner[0], corner[1], centerX, centerY);
            float b = __Side(corner[1], corner[2], centerX, centerY);
            float c = __Side(corner[2], corner[0], centerX, centerY);

            if ((a >= 0 && b >= 0 && c >= 0) || (a <= 0 && b <= 0 && c <= 0)) {
                __Put(target, x, y, __Word(g_gl.Color));
            }
        }
    }
}

void
glReadPixels(
    GLint   x,
    GLint   y,
    GLsizei width,
    GLsizei height,
    GLenum  format,
    GLenum  type,
    void*   pixels)
{
    struct DriFrontendTarget* target = DriFrontendRead();
    uint8_t*                  bytes = pixels;
    uint32_t                  word;

    assert(target != NULL && width == 1 && height == 1 && format == GL_RGBA && type == GL_UNSIGNED_BYTE);
    assert(x >= 0 && (uint32_t)x < target->Width && y >= 0 && (uint32_t)y < target->Height);
    if (g_glFault == GlFaultReadNothing) {
        return;
    }
    word = target->Pixels[(size_t)(target->Height - 1U - (uint32_t)y) * target->Width + (uint32_t)x];
    bytes[0] = (uint8_t)(word >> 16);
    bytes[1] = (uint8_t)(word >> 8);
    bytes[2] = (uint8_t)word;
    bytes[3] = 0xFF;
}

/////////////////////////////////////////////////////////////////////////////
// The state.

GLenum
glGetError(void)
{
    GLenum error = g_gl.Error;

    g_gl.Error = GL_NO_ERROR;
    return error;
}

void
glClearColor(
    GLfloat red,
    GLfloat green,
    GLfloat blue,
    GLfloat alpha)
{
    memcpy(g_gl.Clear, (const GLfloat[]) { red, green, blue, alpha }, sizeof(g_gl.Clear));
}

void
glScissor(
    GLint   x,
    GLint   y,
    GLsizei width,
    GLsizei height)
{
    memcpy(g_gl.Scissor, (const GLint[]) { x, y, width, height }, sizeof(g_gl.Scissor));
}

void
glEnable(
    GLenum capability)
{
    assert(capability == GL_SCISSOR_TEST);
    g_gl.ScissorEnabled = true;
}

void
glDisable(
    GLenum capability)
{
    assert(capability == GL_SCISSOR_TEST);
    g_gl.ScissorEnabled = false;
}

void
glUniform4f(
    GLint   location,
    GLfloat x,
    GLfloat y,
    GLfloat z,
    GLfloat w)
{
    const GLfloat values[4] = { x, y, z, w };

    assert(location == __PLACEMENT || location == __COLOR);
    if (location == __COLOR) {
        memcpy(g_gl.Color, values, sizeof(values));
        return;
    }
    if (g_gl.FirstPlacement[2] == 0.0f) {
        memcpy(g_gl.FirstPlacement, values, sizeof(values));
    }
    memcpy(g_gl.Placement, values, sizeof(values));
}

void
glBufferData(
    GLenum      target,
    GLsizeiptr  size,
    const void* data,
    GLenum      usage)
{
    assert(target == GL_ARRAY_BUFFER && size == (GLsizeiptr)sizeof(g_gl.Vertices) && usage == GL_STATIC_DRAW);
    memcpy(g_gl.Vertices, data, sizeof(g_gl.Vertices));
}

const GLubyte*
glGetString(
    GLenum name)
{
    return (const GLubyte*)(name == GL_RENDERER ? g_glRenderer : "OpenGL ES 2.0 stand-in");
}

void
glViewport(
    GLint   x,
    GLint   y,
    GLsizei width,
    GLsizei height)
{
    // The stand-in draws into the whole picture only.
    assert(x == 0 && y == 0 && width > 0 && height > 0);
}

/////////////////////////////////////////////////////////////////////////////
// Objects. Only the failures of the shaders matter.

GLuint
glCreateShader(
    GLenum type)
{
    (void)type;
    return g_gl.NextName++;
}

GLuint
glCreateProgram(void)
{
    return g_gl.NextName++;
}

void
glGetShaderiv(
    GLuint shader,
    GLenum name,
    GLint* value)
{
    (void)shader;
    (void)name;
    *value = g_glFault == GlFaultCompile ? GL_FALSE : GL_TRUE;
}

void
glGetProgramiv(
    GLuint program,
    GLenum name,
    GLint* value)
{
    (void)program;
    (void)name;
    *value = GL_TRUE;
}

void
glGetShaderInfoLog(
    GLuint   shader,
    GLsizei  size,
    GLsizei* length,
    GLchar*  log)
{
    (void)shader;
    (void)length;
    strncpy(log, "0:1: a made up error", (size_t)size - 1U);
}

void
glGetProgramInfoLog(
    GLuint   program,
    GLsizei  size,
    GLsizei* length,
    GLchar*  log)
{
    glGetShaderInfoLog(program, size, length, log);
}

GLint
glGetUniformLocation(
    GLuint        program,
    const GLchar* name)
{
    (void)program;
    return strcmp(name, "placement") == 0 ? __PLACEMENT : strcmp(name, "color") == 0 ? __COLOR : -1;
}

void
glGenBuffers(
    GLsizei count,
    GLuint* buffers)
{
    assert(count == 1);
    buffers[0] = g_gl.NextName++;
}

void glShaderSource(GLuint shader, GLsizei count, const GLchar* const* source, const GLint* length)
{
    (void)shader; (void)count; (void)source; (void)length;
}

void glCompileShader(GLuint shader) { (void)shader; }
void glAttachShader(GLuint program, GLuint shader) { (void)program; (void)shader; }
void glBindAttribLocation(GLuint program, GLuint index, const GLchar* name)
{
    (void)program; (void)index; (void)name;
}
void glLinkProgram(GLuint program) { (void)program; }
void glUseProgram(GLuint program) { (void)program; }
void glBindBuffer(GLenum target, GLuint buffer) { (void)target; (void)buffer; }
void glEnableVertexAttribArray(GLuint index) { (void)index; }
void glVertexAttribPointer(GLuint index, GLint size, GLenum type, GLboolean normalized, GLsizei stride,
    const void* pointer)
{
    (void)index; (void)size; (void)type; (void)normalized; (void)stride; (void)pointer;
}
