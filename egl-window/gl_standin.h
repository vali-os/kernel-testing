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
 * A stand-in for GLES 2 for the board program gleswindow
 * (testing/target/gleswindow) in the EGL platform tests. It has the functions
 * the program calls and draws into the back buffer of the window, through the
 * stand-in of the DRI frontend (dri_frontend.h):
 * - glClear fills the scissor rectangle or the whole picture.
 * - glDrawArrays draws one triangle from the program's own vertices and its
 *   "placement" and "color" uniforms, as its shaders do.
 * - glReadPixels reads one pixel after the GPU has drawn it.
 * OpenGL counts rows from the bottom, and the pixels of a display image begin
 * with the top row. The stand-in turns them as Mesa does for a window.
 */

#ifndef __EGL_WINDOW_GL_STANDIN_H__
#define __EGL_WINDOW_GL_STANDIN_H__

/** What the stand-in does wrong. */
enum GlFault {
    GlFaultNone,
    /** The picture is upside down. */
    GlFaultUpsideDown,
    /** Red and blue are exchanged. */
    GlFaultSwapped,
    /** The last 8 rows of the picture are never drawn. */
    GlFaultLastRows,
    /** The triangle does not move. */
    GlFaultStill,
    /** glReadPixels writes nothing. */
    GlFaultReadNothing,
    /** A shader does not compile. */
    GlFaultCompile,
    /** glDrawArrays leaves an error. */
    GlFaultDraw
};

extern enum GlFault g_glFault;

/** What glGetString answers for GL_RENDERER. */
extern const char* g_glRenderer;

/** Forgets the state of the context before. */
void
GlStandinReset(void);

#endif //!__EGL_WINDOW_GL_STANDIN_H__
