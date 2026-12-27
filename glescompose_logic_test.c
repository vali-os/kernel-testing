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
 * Checks the scenes and the numbers of the GLES compose test
 * (testing/target/glescompose/scene.c and measure.c), which are built unchanged. There is no
 * GL and no clock here. testing/glescompose_test.py builds and runs it.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "measure.h"
#include "scene.h"

// More frames than a scene has on a board: 4 to warm up, 300 measured and 60 for uploads.
#define __FRAMES 400U

#define __HD_WIDTH  1920
#define __HD_HEIGHT 1080

#define CHECK(condition) __Check((condition), #condition, __LINE__)

static const int g_screens[][2] = {
    { GLES_COMPOSE_MIN_WIDTH, GLES_COMPOSE_MIN_HEIGHT }, { 1280, 720 }, { __HD_WIDTH, __HD_HEIGHT }, { 3840, 2160 }
};

static void
__Check(
    _In_ bool        condition,
    _In_ const char* text,
    _In_ int         line)
{
    if (!condition) {
        printf("FAIL line %i: %s\n", line, text);
        exit(EXIT_FAILURE);
    }
}

static const struct GlesComposeScene*
__Scene(
    _In_ const char* name)
{
    uint32_t i;

    for (i = 0; i < GLES_COMPOSE_SCENES; i++) {
        if (strcmp(g_glesComposeScenes[i].Name, name) == 0) {
            return &g_glesComposeScenes[i];
        }
    }
    printf("FAIL there is no scene %s\n", name);
    exit(EXIT_FAILURE);
}

/////////////////////////////////////////////////////////////////////////////
// The scenes

static void
__TestSceneTable(void)
{
    static const char* names[GLES_COMPOSE_SCENES] = {
        "idle", "desktop", "terminal", "part", "full", "moving", "many"
    };
    static const uint32_t items[GLES_COMPOSE_SCENES] = { 1U, 8U, 8U, 8U, 8U, 8U, 25U };
    struct GlesComposeItem   list[GLES_COMPOSE_SURFACES];
    struct GlesComposeUpload upload;
    uint32_t                 i;

    for (i = 0; i < GLES_COMPOSE_SCENES; i++) {
        CHECK(strcmp(g_glesComposeScenes[i].Name, names[i]) == 0);
        CHECK(GlesComposeItems(&g_glesComposeScenes[i], __HD_WIDTH, __HD_HEIGHT, 0, list) == items[i]);
        CHECK(GlesComposeUploadOf(&g_glesComposeScenes[i], __HD_WIDTH, __HD_HEIGHT, 0, &upload) ==
              (i >= 2U && i <= 4U));
    }
}

static bool
__Overlap(
    _In_ const struct GlesComposeItem* first,
    _In_ const struct GlesComposeItem* second)
{
    return first->X < second->X + second->Width && second->X < first->X + first->Width &&
           first->Y < second->Y + second->Height && second->Y < first->Y + first->Height;
}

// The background is at the bottom and covers the screen. The windows overlap and lie inside
// of the screen, and the cursor is on top.
static void
__CheckDesktop(
    _In_ const struct GlesComposeItem* items,
    _In_ int                           width,
    _In_ int                           height)
{
    uint32_t i;

    CHECK(items[0].Surface == GLES_COMPOSE_BACKGROUND && !items[0].HasShadow);
    CHECK(items[0].X == 0 && items[0].Y == 0 && items[0].Width == width && items[0].Height == height);
    for (i = 1; i <= GLES_COMPOSE_DESKTOP_WINDOWS; i++) {
        CHECK(items[i].Surface == GLES_COMPOSE_WINDOW + i - 1U && items[i].HasShadow);
        CHECK(items[i].Width == 600 && items[i].Height == 400);
        CHECK(items[i].X >= 0 && items[i].X + items[i].Width <= width);
        CHECK(items[i].Y >= 0 && items[i].Y + items[i].Height <= height);
    }
    CHECK(items[i].Surface == GLES_COMPOSE_CURSOR && !items[i].HasShadow);
    CHECK(items[i].Width == 32 && items[i].Height == 32);
    CHECK(items[i].X >= 0 && items[i].X + 32 <= width && items[i].Y >= 0 && items[i].Y + 32 <= height);
}

static void
__TestDesktop(void)
{
    struct GlesComposeItem items[GLES_COMPOSE_SURFACES];
    struct GlesComposeItem later[GLES_COMPOSE_SURFACES];
    uint32_t               neighbours;
    uint32_t               screen;
    uint32_t               i;
    uint32_t               j;

    for (screen = 0; screen < sizeof(g_screens) / sizeof(g_screens[0]); screen++) {
        memset(items, 0, sizeof(items));
        memset(later, 0, sizeof(later));
        GlesComposeItems(__Scene("desktop"), g_screens[screen][0], g_screens[screen][1], 0, items);
        GlesComposeItems(__Scene("desktop"), g_screens[screen][0], g_screens[screen][1], 7U, later);
        __CheckDesktop(items, g_screens[screen][0], g_screens[screen][1]);
        CHECK(memcmp(items, later, sizeof(items)) == 0);
        for (i = 1; i <= GLES_COMPOSE_DESKTOP_WINDOWS; i++) {
            neighbours = 0;
            for (j = 1; j <= GLES_COMPOSE_DESKTOP_WINDOWS; j++) {
                neighbours += i != j && __Overlap(&items[i], &items[j]);
                CHECK(i == j || items[i].X != items[j].X || items[i].Y != items[j].Y);
            }
            CHECK(neighbours != 0);
        }
    }
}

// The window on top and the cursor move in every frame and stay on the screen. Nothing else
// moves.
static void
__TestMoving(void)
{
    const uint32_t         top = GLES_COMPOSE_DESKTOP_WINDOWS;
    struct GlesComposeItem before[GLES_COMPOSE_SURFACES];
    struct GlesComposeItem items[GLES_COMPOSE_SURFACES];
    uint32_t               movesX;
    uint32_t               movesY;
    uint32_t               screen;
    uint32_t               frame;

    for (screen = 0; screen < sizeof(g_screens) / sizeof(g_screens[0]); screen++) {
        movesX = 0;
        movesY = 0;
        memset(before, 0, sizeof(before));
        memset(items, 0, sizeof(items));
        GlesComposeItems(__Scene("moving"), g_screens[screen][0], g_screens[screen][1], 0, before);
        CHECK(before[top].Surface == GLES_COMPOSE_TOP);
        for (frame = 1; frame < __FRAMES; frame++) {
            GlesComposeItems(__Scene("moving"), g_screens[screen][0], g_screens[screen][1], frame, items);
            __CheckDesktop(items, g_screens[screen][0], g_screens[screen][1]);
            CHECK(items[top].X != before[top].X || items[top].Y != before[top].Y);
            CHECK(items[top + 1U].X != before[top + 1U].X || items[top + 1U].Y != before[top + 1U].Y);
            CHECK(memcmp(items, before, sizeof(items[0]) * top) == 0);
            movesX += items[top].X != before[top].X;
            movesY += items[top].Y != before[top].Y;
            memcpy(before, items, sizeof(items));
        }
        CHECK(movesX > __FRAMES / 2U && movesY > __FRAMES / 2U);
    }
}

// 24 windows, 6 in a row. Each one is half a window from the next, and the grid is centred.
static void
__TestGrid(void)
{
    struct GlesComposeItem items[GLES_COMPOSE_SURFACES];
    const uint32_t         last = GLES_COMPOSE_GRID_WINDOWS;
    uint32_t               i;

    GlesComposeItems(__Scene("many"), __HD_WIDTH, __HD_HEIGHT, 0, items);
    CHECK(items[0].Surface == GLES_COMPOSE_BACKGROUND);
    for (i = 1; i <= last; i++) {
        CHECK(items[i].Surface == GLES_COMPOSE_WINDOW + i - 1U && items[i].HasShadow);
        CHECK(i % 6U == 0 || (items[i + 1U].X - items[i].X == 300 && items[i + 1U].Y == items[i].Y));
        CHECK(i + 6U > last || (items[i + 6U].Y - items[i].Y == 200 && items[i + 6U].X == items[i].X));
    }
    CHECK(items[1].X == __HD_WIDTH - (items[last].X + items[last].Width));
    CHECK(items[1].Y == __HD_HEIGHT - (items[last].Y + items[last].Height));
}

static void
__TestShapes(void)
{
    struct GlesComposeSurfaceShape shape;
    uint32_t                       translucent = 0;
    uint32_t                       i;
    int                            x;
    int                            y;

    shape = GlesComposeShape(GLES_COMPOSE_BACKGROUND, __HD_WIDTH, __HD_HEIGHT);
    CHECK(shape.Width == __HD_WIDTH && shape.Height == __HD_HEIGHT && shape.Pictures == 2U && !shape.HasAlpha);
    shape = GlesComposeShape(GLES_COMPOSE_CURSOR, __HD_WIDTH, __HD_HEIGHT);
    CHECK(shape.Width == 32 && shape.Height == 32 && shape.HasAlpha);
    CHECK(GlesComposePixel(GLES_COMPOSE_CURSOR, 0, 4, 4) >> 24 == 0xFFU);
    CHECK(GlesComposePixel(GLES_COMPOSE_CURSOR, 0, 31, 31) >> 24 == 0);
    for (i = GLES_COMPOSE_WINDOW; i < GLES_COMPOSE_CURSOR; i++) {
        shape = GlesComposeShape(i, __HD_WIDTH, __HD_HEIGHT);
        CHECK(shape.Width == 600 && shape.Height == 400);
        CHECK(shape.Pictures == (i == GLES_COMPOSE_TOP ? 2U : 1U));
        // One window of the desktop is translucent, all over. The others are opaque.
        if (i < GLES_COMPOSE_WINDOW + GLES_COMPOSE_DESKTOP_WINDOWS) {
            translucent += shape.HasAlpha;
        }
        for (y = 0; y < shape.Height; y++) {
            for (x = 0; x < shape.Width; x++) {
                CHECK((GlesComposePixel(i, 0, x, y) >> 24 != 0xFFU) == shape.HasAlpha);
            }
        }
    }
    CHECK(translucent == 1U);
}

/////////////////////////////////////////////////////////////////////////////
// The uploads

// Every upload lies inside of its surface and brings another colour for each pixel it writes.
// One picture number for each row is enough, as an upload is always as wide as its surface.
static void
__CheckUploads(
    _In_ const char* name,
    _In_ uint32_t    surface,
    _In_ int         height,
    _In_ bool        coversAll)
{
    const struct GlesComposeScene* scene = __Scene(name);
    struct GlesComposeSurfaceShape shape = GlesComposeShape(surface, __HD_WIDTH, __HD_HEIGHT);
    struct GlesComposeUpload       upload;
    uint32_t                       shown[__HD_HEIGHT] = { 0 };
    uint32_t                       written[__HD_HEIGHT] = { 0 };
    uint32_t                       frame;
    int                            y;

    for (frame = 0; frame < __FRAMES; frame++) {
        CHECK(GlesComposeUploadOf(scene, __HD_WIDTH, __HD_HEIGHT, frame, &upload));
        CHECK(upload.Surface == surface && upload.Picture < shape.Pictures);
        CHECK(upload.X == 0 && upload.Width == shape.Width && upload.Height == height);
        CHECK(upload.Y >= 0 && upload.Y + upload.Height <= shape.Height);
        for (y = upload.Y; y < upload.Y + upload.Height; y++) {
            CHECK(shown[y] != upload.Picture);
            shown[y] = upload.Picture;
            written[y]++;
        }
        CHECK(!coversAll || (upload.Y == 0 && upload.Height == shape.Height));
    }
    for (y = 0; y < shape.Height; y++) {
        CHECK(written[y] != 0);
    }
}

static void
__TestUploads(void)
{
    int x;
    int y;

    __CheckUploads("terminal", GLES_COMPOSE_TOP, 400, true);
    __CheckUploads("part", GLES_COMPOSE_TOP, 20, false);
    __CheckUploads("full", GLES_COMPOSE_BACKGROUND, __HD_HEIGHT, true);

    // The two pictures differ in every pixel.
    for (y = 0; y < 400; y++) {
        for (x = 0; x < 600; x++) {
            CHECK(GlesComposePixel(GLES_COMPOSE_TOP, 0, x, y) != GlesComposePixel(GLES_COMPOSE_TOP, 1U, x, y));
            CHECK(GlesComposePixel(GLES_COMPOSE_BACKGROUND, 0, x, y) !=
                  GlesComposePixel(GLES_COMPOSE_BACKGROUND, 1U, x, y));
        }
    }
}

/////////////////////////////////////////////////////////////////////////////
// The numbers

static void
__TestTimes(void)
{
    struct GlesComposeTimes times = { 0 };

    CHECK(GlesComposeTimesAverage(&times) == 0);
    GlesComposeTimesAdd(&times, 10U);
    GlesComposeTimesAdd(&times, 31U);
    GlesComposeTimesAdd(&times, 11U);
    CHECK(times.Count == 3U && times.Longest == 31U);
    // 52 / 3 is 17.33. A fourth time makes it 17.75, which is nearer to 18.
    CHECK(GlesComposeTimesAverage(&times) == 17U);
    GlesComposeTimesAdd(&times, 19U);
    CHECK(GlesComposeTimesAverage(&times) == 18U);
}

static void
__TestFrames(void)
{
    struct GlesComposeFrames frames;

    // At 60 Hz a frame is late after 25000 us.
    GlesComposeFramesStart(&frames, 60000U, 1000000U);
    GlesComposeFramesAdd(&frames, 1016667U);
    CHECK(frames.Times.Longest == 16667U && frames.Late == 0);
    GlesComposeFramesAdd(&frames, 1041667U);
    CHECK(frames.Times.Longest == 25000U && frames.Late == 0);
    GlesComposeFramesAdd(&frames, 1066668U);
    CHECK(frames.Times.Longest == 25001U && frames.Late == 1U);
    GlesComposeFramesAdd(&frames, 1083335U);
    CHECK(frames.Late == 1U && frames.Times.Count == 4U && frames.Times.Total == 83335U);

    // At 30 Hz the same frame is in time. A new start forgets the frames before it.
    GlesComposeFramesStart(&frames, 30000U, 0);
    CHECK(frames.Times.Count == 0 && frames.Late == 0);
    GlesComposeFramesAdd(&frames, 50000U);
    CHECK(frames.Late == 0);
    GlesComposeFramesAdd(&frames, 100001U);
    CHECK(frames.Late == 1U);
}

static void
__TestGap(void)
{
    struct GlesComposeGap gap = { 0 };
    uint64_t              longest = 77U;

    // Nothing is measured before the start, and a wake-up then is not counted.
    GlesComposeGapWake(&gap, 5000U);
    CHECK(gap.Longest == 0);
    CHECK(GlesComposeGapEnd(&gap, 6000U, &longest) == OS_ENOENT && longest == 77U);

    GlesComposeGapStart(&gap, 10000U);
    GlesComposeGapWake(&gap, 11000U);
    GlesComposeGapWake(&gap, 15000U);
    GlesComposeGapWake(&gap, 16000U);
    CHECK(GlesComposeGapEnd(&gap, 16500U, &longest) == OS_EOK && longest == 4000U);

    // The number is only given once, and the next scene starts at zero.
    CHECK(GlesComposeGapEnd(&gap, 17000U, &longest) == OS_ENOENT);
    GlesComposeGapStart(&gap, 20000U);
    GlesComposeGapWake(&gap, 21000U);
    CHECK(GlesComposeGapEnd(&gap, 21500U, &longest) == OS_EOK && longest == 1000U);

    // The job did not run at all, or not since a while.
    GlesComposeGapStart(&gap, 30000U);
    CHECK(GlesComposeGapEnd(&gap, 47000U, &longest) == OS_EOK && longest == 17000U);
    GlesComposeGapStart(&gap, 50000U);
    GlesComposeGapWake(&gap, 51000U);
    CHECK(GlesComposeGapEnd(&gap, 60000U, &longest) == OS_EOK && longest == 9000U);

    // The job has ended early. Its silence is no long wait.
    GlesComposeGapStart(&gap, 70000U);
    GlesComposeGapBreak(&gap);
    CHECK(GlesComposeGapEnd(&gap, 90000U, &longest) == OS_ENOENT);
    GlesComposeGapStart(&gap, 91000U);
    CHECK(GlesComposeGapEnd(&gap, 99000U, &longest) == OS_ENOENT);
}

int
main(void)
{
    __TestSceneTable();
    __TestDesktop();
    __TestMoving();
    __TestGrid();
    __TestShapes();
    __TestUploads();
    __TestTimes();
    __TestFrames();
    __TestGap();
    printf("glescompose logic: ok\n");
    return EXIT_SUCCESS;
}
