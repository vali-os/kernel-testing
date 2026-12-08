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
 * GLES read-back test: the scene, the record of a failed step and the
 * check of the read pixels. See readback_check.h and glesreadback.h.
 */

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "readback_check.h"

// One line of the picture: one character for each 4 pixels of a row, and
// the terminating zero.
#define __PICTURE_LINE_BYTES (GLES_READBACK_SIZE / V3D_TRIANGLE_PICTURE_STEP + 1U)

const struct V3dTriangleJob g_glesReadbackScene = {
    .Target = {
        .Buffer        = 0,
        .Offset        = 0,
        .Tiling        = V3dTriangleTilingRaster,
        .Width         = GLES_READBACK_SIZE,
        .Height        = GLES_READBACK_SIZE,
        .BytesPerPixel = GLES_READBACK_PIXEL_BYTES,
        .PaddedHeight  = 0
    },
    .ClearColor    = 0x00FFFF00U,
    .TriangleColor = 0xFF0000FFU,
    .Corners       = { { 16, 16 }, { 48, 16 }, { 32, 48 } }
};

void
GlesReadbackFail(
    _InOut_ struct GlesReadbackResult* result,
    _In_    const char*                step,
    _In_    const char*                format,
    ...)
{
    char    reason[GLES_READBACK_REASON_BYTES];
    va_list arguments;

    va_start(arguments, format);
    vsnprintf(reason, sizeof(reason), format, arguments);
    va_end(arguments);

    // Every failure is logged. Only the first one is kept for the summary.
    GlesReadbackLog(GlesReadbackError, "%s: %s: %s", GLES_READBACK_PREFIX, step, reason);
    if (result->Verdict == GlesReadbackFailed) {
        return;
    }
    result->Verdict = GlesReadbackFailed;
    result->Step = step;
    memcpy(result->Reason, reason, sizeof(reason));
}

/** The colour with its red and blue bytes exchanged. */
static uint32_t
__Swapped(
    _In_ uint32_t color)
{
    return (color & 0xFF00FF00U) | ((color & 0xFFU) << 16) | ((color >> 16) & 0xFFU);
}

bool
GlesReadbackCheck(
    _In_    const uint8_t*             pixels,
    _InOut_ struct GlesReadbackResult* result)
{
    const struct V3dTriangleJob* scene = &g_glesReadbackScene;
    struct V3dTriangleOutcome    outcome;
    char                         text[__PICTURE_LINE_BYTES];
    uint32_t                     line;

    GlesReadbackLog(GlesReadbackNotice,
                    "%s: compare: the pixels, '#' triangle 0x%08x, '.' clear 0x%08x, '?' other, top line first",
                    GLES_READBACK_PREFIX, scene->TriangleColor, scene->ClearColor);
    for (line = 0; line < scene->Target.Height / V3D_TRIANGLE_PICTURE_STEP; line++) {
        V3dTrianglePictureLine(scene, pixels, line, text, sizeof(text));
        GlesReadbackLog(GlesReadbackNotice, "%s: picture: %s", GLES_READBACK_PREFIX, text);
    }

    V3dTriangleCompare(scene, pixels, &outcome);
    if (outcome.Mismatches != 0) {
        GlesReadbackFail(result, "compare", "%u of %u pixels differ, the first at (%u,%u) holds 0x%08x, expected 0x%08x%s",
                         outcome.Mismatches, outcome.Inside + outcome.Outside, outcome.FirstX, outcome.FirstY,
                         outcome.FirstValue, outcome.FirstExpected,
                         outcome.FirstValue == __Swapped(outcome.FirstExpected) ? " (red and blue swapped)" : "");
        return false;
    }
    GlesReadbackLog(GlesReadbackNotice, "%s: compare: ok, %u pixels inside hold 0x%08x, %u outside hold 0x%08x",
                    GLES_READBACK_PREFIX, outcome.Inside, scene->TriangleColor, outcome.Outside, scene->ClearColor);
    return true;
}
