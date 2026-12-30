/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation ? , either version 3 of the License, or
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
 * syslogd host test
 * - Built twice by syslogd_test.py.
 * - Without SYSLOGD_TEST_READER it links text.c, fb.c, font.c, console.c and
 *   main.c, plus mstr_unicode.c from libds for UTF-8 decoding. It checks the
 *   text grid, the framebuffer drawing and the console on a framebuffer in
 *   memory, a change of what the console draws on, the answer to inhibit and the
 *   check of its caller. The usched mutex is replaced by a pthread mutex that can
 *   hold a draw, so a test can send an inhibit while a draw runs.
 * - With SYSLOGD_TEST_READER it links reader.c, and replaces the console and
 *   OSKernelLogRead with stubs that record what the reader does.
 * - The console with a display driver is checked by testing/syslogd.
 */

#include <os/osdefs.h>
#include <os/types/syslog.h>
#include <os/types/video.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "console.h"
#include "fb.h"
#include "reader.h"
#include "text.h"
#include <os/usched/job.h>

#ifndef SYSLOGD_TEST_READER
#include <ddk/service/service.h>
#include <os/types/capabilities.h>
#include <os/usched/job.h>
#include <os/usched/mutex.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <time.h>
#include "screen.h"
#include "serial.h"
#include <internal/_utils.h>
#include <ctt_display_service_client.h>
#include <ctt_serial_service_client.h>
#include <sys_device_service_client.h>
#include <sys_log_service_server.h>

// Defined by main.c. The service runtime declares it the same way.
extern void ServiceInitialize(struct ServiceStartupOptions*);
#endif

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #condition); \
        abort(); \
    } \
} while (0)

static int  g_errorCount;
static char g_lastLog[512];

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format, ...)
{
    va_list arguments;

    va_start(arguments, format);
    vsnprintf(&g_lastLog[0], sizeof(g_lastLog), format, arguments);
    va_end(arguments);
    if (level == OSSYSLOGLEVEL_ERROR) {
        g_errorCount++;
    }
}

#ifndef SYSLOGD_TEST_READER

extern const uint32_t g_fontHeight;
extern const uint32_t g_fontWidth;
extern const uint32_t g_fontCharCount;
extern const uint8_t  g_font[];
extern const uint16_t g_fontIndices[];

// Pixel layout used by most UEFI modes: blue in the low byte, then green,
// red and alpha.
#define BGRX_BLACK 0xFF000000U

static OSBootVideoDescriptor_t g_video;
static oserr_t                 g_videoStatus;
static void*                   g_mapping;
static int                     g_mapCount;

oserr_t
BootVideoQuery(
    _In_ OSBootVideoDescriptor_t* descriptor)
{
    if (g_videoStatus != OS_EOK) {
        return g_videoStatus;
    }
    *descriptor = g_video;
    return OS_EOK;
}

void*
BootVideoMapFramebuffer(void)
{
    g_mapCount++;
    return g_mapping;
}

static OSBootVideoDescriptor_t
__MakeMode(
    _In_ size_t width,
    _In_ size_t height,
    _In_ size_t padding)
{
    OSBootVideoDescriptor_t video = { 0 };

    video.Type             = OSBOOTVIDEO_FRAMEBUFFER;
    video.Width            = width;
    video.Height           = height;
    video.BytesPerScanline = width * 4 + padding;
    video.DepthBits        = 32;
    video.Blue             = (VideoColorComponent_t) { 0, 0xFF };
    video.Green            = (VideoColorComponent_t) { 8, 0xFF };
    video.Red              = (VideoColorComponent_t) { 16, 0xFF };
    video.Alpha            = (VideoColorComponent_t) { 24, 0xFF };
    return video;
}

// A 16 bit RGB565 mode, the format of the Raspberry Pi 5 firmware framebuffer.
static OSBootVideoDescriptor_t
__MakeMode16(
    _In_ size_t width,
    _In_ size_t height,
    _In_ size_t padding)
{
    OSBootVideoDescriptor_t video = __MakeMode(width, height, 0);

    video.BytesPerScanline = width * 2 + padding;
    video.DepthBits        = 16;
    video.Blue             = (VideoColorComponent_t) { 0, 0x1F };
    video.Green            = (VideoColorComponent_t) { 5, 0x3F };
    video.Red              = (VideoColorComponent_t) { 11, 0x1F };
    video.Alpha            = (VideoColorComponent_t) { 0, 0 };
    return video;
}

static uint16_t*
__Pixel16(
    _In_ void*                          pixels,
    _In_ const OSBootVideoDescriptor_t* video,
    _In_ uint32_t                       x,
    _In_ uint32_t                       y)
{
    return (uint16_t*)((uint8_t*)pixels + (size_t)y * video->BytesPerScanline) + x;
}

static uint32_t*
__Pixel(
    _In_ void*                          pixels,
    _In_ const OSBootVideoDescriptor_t* video,
    _In_ uint32_t                       x,
    _In_ uint32_t                       y)
{
    return (uint32_t*)((uint8_t*)pixels + (size_t)y * video->BytesPerScanline) + x;
}

static void
__FillPixels(
    _In_ void*                          pixels,
    _In_ const OSBootVideoDescriptor_t* video,
    _In_ uint8_t                        value)
{
    memset(pixels, value, video->BytesPerScanline * video->Height);
}

/**
 * @brief Tells whether the cell at column, row shows character in rgb on a
 * black background, by comparing every pixel with the glyph in the font.
 */
static bool
__CellShows(
    _In_ void*                          pixels,
    _In_ const OSBootVideoDescriptor_t* video,
    _In_ uint32_t                       column,
    _In_ uint32_t                       row,
    _In_ uint32_t                       character,
    _In_ uint32_t                       rgb)
{
    uint32_t glyph = 0;
    uint32_t left  = FRAMEBUFFER_MARGIN + column * (g_fontWidth + 1);
    uint32_t top   = FRAMEBUFFER_MARGIN + row * g_fontHeight;

    for (uint32_t i = 0; i < g_fontCharCount; i++) {
        if (g_fontIndices[i] == character) {
            glyph = i;
            break;
        }
    }

    for (uint32_t y = 0; y < g_fontHeight; y++) {
        for (uint32_t x = 0; x < g_fontWidth + 1; x++) {
            bool     set    = (g_font[glyph * g_fontHeight + y] & (0x80 >> x)) != 0;
            uint32_t wanted = set ? (0xFF000000U | rgb) : BGRX_BLACK;
            if (*__Pixel(pixels, video, left + x, top + y) != wanted) {
                return false;
            }
        }
    }
    return true;
}

static bool
__RowShows(
    _In_ void*                          pixels,
    _In_ const OSBootVideoDescriptor_t* video,
    _In_ uint32_t                       row,
    _In_ const char*                    text,
    _In_ uint32_t                       rgb)
{
    for (uint32_t i = 0; text[i]; i++) {
        if (!__CellShows(pixels, video, i, row, (unsigned char)text[i], rgb)) {
            return false;
        }
    }
    return true;
}

static bool
__GridRowIs(
    _In_ const TextGrid_t* grid,
    _In_ uint32_t          row,
    _In_ const char*       text)
{
    const TextCell_t* cells  = TextGridRow(grid, row);
    size_t            length = strlen(text);

    for (uint32_t i = 0; i < grid->Columns; i++) {
        uint32_t wanted = i < length ? (unsigned char)text[i] : ' ';
        if (cells[i].Character != wanted) {
            return false;
        }
    }
    return true;
}

static void
__TestTextWrapAndScroll(void)
{
    TextGrid_t grid;

    CHECK(TextGridCreate(&grid, 0, 3) == OS_EINVALPARAMS);
    CHECK(TextGridCreate(&grid, 4, 3) == OS_EOK);
    CHECK(grid.DirtyFirst == 0 && grid.DirtyLast == 2);

    // Text that reaches the right edge continues on the next row.
    TextGridWrite(&grid, 0x123456, "abcdef");
    CHECK(__GridRowIs(&grid, 0, "abcd"));
    CHECK(__GridRowIs(&grid, 1, "ef"));
    CHECK(grid.CursorRow == 1 && grid.CursorColumn == 2);
    CHECK(TextGridRow(&grid, 0)[0].Color == 0x123456);

    // A line that fills the row exactly does not leave an empty row behind.
    TextGridWrite(&grid, 0, "\nwxyz\n");
    CHECK(grid.FirstRow == 1);
    CHECK(grid.CursorRow == 2 && grid.CursorColumn == 0);
    CHECK(__GridRowIs(&grid, 0, "ef"));
    CHECK(__GridRowIs(&grid, 1, "wxyz"));
    CHECK(__GridRowIs(&grid, 2, ""));

    // Scrolling moves every row, so all of them must be drawn again.
    TextGridClearDirty(&grid);
    TextGridWrite(&grid, 0, "q\n");
    CHECK(grid.FirstRow == 2);
    CHECK(__GridRowIs(&grid, 0, "wxyz"));
    CHECK(__GridRowIs(&grid, 1, "q"));
    CHECK(__GridRowIs(&grid, 2, ""));
    CHECK(grid.DirtyFirst == 0 && grid.DirtyLast == 2);

    // Without scrolling, only the rows that were written are marked.
    TextGridClearDirty(&grid);
    CHECK(grid.DirtyFirst > grid.DirtyLast);
    TextGridWrite(&grid, 0, "r");
    CHECK(grid.DirtyFirst == 2 && grid.DirtyLast == 2);
    TextGridDestroy(&grid);
    CHECK(grid.Cells == NULL);
}

static void
__TestTextControls(void)
{
    TextGrid_t grid;

    CHECK(TextGridCreate(&grid, 20, 2) == OS_EOK);

    // Tab moves to the next multiple of 8, carriage return to the start of
    // the row, and other control characters are skipped.
    TextGridWrite(&grid, 0, "ab\tc");
    CHECK(__GridRowIs(&grid, 0, "ab      c"));
    TextGridWrite(&grid, 0, "\rX\x01\x1b");
    CHECK(__GridRowIs(&grid, 0, "Xb      c"));
    CHECK(grid.CursorColumn == 1);

    // A tab near the right edge stops at the edge.
    TextGridWrite(&grid, 0, "\r1234567890123456789\t");
    CHECK(grid.CursorRow == 0 && grid.CursorColumn == 20);
    TextGridDestroy(&grid);
}

static void
__TestTextUtf8(void)
{
    TextGrid_t        grid;
    const TextCell_t* cells;

    CHECK(TextGridCreate(&grid, 16, 1) == OS_EOK);

    // Two, three and four byte characters.
    TextGridWrite(&grid, 0, "\xC3\xA9\xE2\x82\xAC\xF0\x9F\x98\x80");
    cells = TextGridRow(&grid, 0);
    CHECK(cells[0].Character == 0xE9);
    CHECK(cells[1].Character == 0x20AC);
    CHECK(cells[2].Character == 0x1F600);
    CHECK(grid.CursorColumn == 3);

    // A stray continuation byte, an overlong form and a value above U+10FFFF
    // each become U+FFFD. Only the first byte is skipped, so the bytes after
    // it are decoded on their own.
    TextGridWrite(&grid, 0, "\r\x80" "a" "\xC0\x80" "\xF4\x90\x80\x80");
    cells = TextGridRow(&grid, 0);
    CHECK(cells[0].Character == 0xFFFD);
    CHECK(cells[1].Character == 'a');
    CHECK(cells[2].Character == 0xFFFD);
    CHECK(cells[3].Character == 0xFFFD);
    CHECK(cells[4].Character == 0xFFFD);
    CHECK(cells[5].Character == 0xFFFD);
    CHECK(cells[6].Character == 0xFFFD);
    CHECK(cells[7].Character == 0xFFFD);
    CHECK(grid.CursorColumn == 8);
    TextGridDestroy(&grid);

    // A sequence cut off by the end of the text, and a lead byte followed by
    // many continuation bytes. Nothing past the zero byte is read. The text
    // is copied to the heap so the sanitizer sees a read past its end.
    {
        static const char cutOff[] = "z\xE2\x82";
        char*             copy     = malloc(sizeof(cutOff));

        CHECK(copy != NULL);
        memcpy(copy, cutOff, sizeof(cutOff));
        CHECK(TextGridCreate(&grid, 16, 1) == OS_EOK);
        TextGridWrite(&grid, 0, copy);
        cells = TextGridRow(&grid, 0);
        CHECK(cells[0].Character == 'z');
        CHECK(cells[1].Character == 0xFFFD);
        CHECK(cells[2].Character == 0xFFFD);
        CHECK(grid.CursorColumn == 3);
        free(copy);

        TextGridWrite(&grid, 0, "\r\xC0\x80\x80\x80\x80\x80\x80\x80\x80\x80");
        CHECK(grid.CursorColumn == 10);
        for (uint32_t i = 0; i < 10; i++) {
            CHECK(TextGridRow(&grid, 0)[i].Character == 0xFFFD);
        }
        TextGridDestroy(&grid);
    }
}

static void
__TestFramebufferCheckMode(void)
{
    OSBootVideoDescriptor_t video = __MakeMode(64, 40, 0);

    CHECK(FramebufferCheckMode(NULL) == OS_EINVALPARAMS);
    CHECK(FramebufferCheckMode(&video) == OS_EOK);

    video.Type = OSBOOTVIDEO_TTY;
    CHECK(FramebufferCheckMode(&video) == OS_ENOTSUPPORTED);

    video = __MakeMode(64, 40, 0);
    video.DepthBits = 24;
    CHECK(FramebufferCheckMode(&video) == OS_ENOTSUPPORTED);

    video = __MakeMode(64, 40, 0);
    video.BytesPerScanline = 64 * 4 - 1;
    CHECK(FramebufferCheckMode(&video) == OS_ENOTSUPPORTED);

    // A 16 bit mode needs two bytes per pixel in a scanline. Two bytes per
    // pixel are too few for a 32 bit mode.
    video = __MakeMode16(64, 40, 0);
    CHECK(FramebufferCheckMode(&video) == OS_EOK);
    video.BytesPerScanline = 64 * 2 - 1;
    CHECK(FramebufferCheckMode(&video) == OS_ENOTSUPPORTED);
    video = __MakeMode(64, 40, 0);
    video.BytesPerScanline = 64 * 2;
    CHECK(FramebufferCheckMode(&video) == OS_ENOTSUPPORTED);
    video = __MakeMode16(64, 40, 0);
    video.DepthBits = 8;
    CHECK(FramebufferCheckMode(&video) == OS_ENOTSUPPORTED);

    // One cell plus the margin on both sides is the smallest usable mode.
    video = __MakeMode(2 * FRAMEBUFFER_MARGIN + g_fontWidth, 40, 0);
    CHECK(FramebufferCheckMode(&video) == OS_ENOTSUPPORTED);
    video = __MakeMode(2 * FRAMEBUFFER_MARGIN + g_fontWidth + 1, 40, 0);
    CHECK(FramebufferCheckMode(&video) == OS_EOK);
    video = __MakeMode(64, 2 * FRAMEBUFFER_MARGIN + g_fontHeight - 1, 0);
    CHECK(FramebufferCheckMode(&video) == OS_ENOTSUPPORTED);
}

static void
__TestFramebufferColor(void)
{
    OSBootVideoDescriptor_t video = __MakeMode(64, 40, 0);
    Framebuffer_t           framebuffer;
    uint32_t                pixels[64 * 40];

    CHECK(FramebufferCreate(&framebuffer, &video, &pixels[0]) == OS_EOK);
    CHECK(FramebufferColor(&framebuffer, 0x123456) == 0xFF123456U);

    // Red in the low byte, and no alpha component.
    framebuffer.Red   = (VideoColorComponent_t) { 0, 0xFF };
    framebuffer.Blue  = (VideoColorComponent_t) { 16, 0xFF };
    framebuffer.Alpha = (VideoColorComponent_t) { 0, 0 };
    CHECK(FramebufferColor(&framebuffer, 0x123456) == 0x00563412U);

    // A 5 bit red component scales 0 to 255 down to 0 to 31.
    framebuffer.Red = (VideoColorComponent_t) { 11, 0x1F };
    CHECK(FramebufferColor(&framebuffer, 0xFF0000) == (0x1FU << 11));
    CHECK(FramebufferColor(&framebuffer, 0x000000) == 0);
    FramebufferDestroy(&framebuffer);
    CHECK(framebuffer.Scratch == NULL);
}

static void
__TestFramebufferDraw(void)
{
    // 4 padding bytes at the end of each scanline, and a height that is not
    // a multiple of the font height.
    OSBootVideoDescriptor_t video = __MakeMode(64, 40, 4);
    Framebuffer_t           framebuffer;
    TextGrid_t              grid;
    void*                   pixels = malloc(video.BytesPerScanline * video.Height);

    CHECK(pixels != NULL);
    __FillPixels(pixels, &video, 0xAA);
    CHECK(FramebufferCreate(&framebuffer, &video, pixels) == OS_EOK);
    CHECK(framebuffer.Columns == (64 - 2 * FRAMEBUFFER_MARGIN) / (g_fontWidth + 1));
    CHECK(framebuffer.Rows == (40 - 2 * FRAMEBUFFER_MARGIN) / g_fontHeight);

    // Clear reaches every visible pixel, including the rows below the last
    // full text row.
    FramebufferClear(&framebuffer);
    for (uint32_t y = 0; y < video.Height; y++) {
        for (uint32_t x = 0; x < video.Width; x++) {
            CHECK(*__Pixel(pixels, &video, x, y) == BGRX_BLACK);
        }
    }

    // A known glyph, and a code point without one, which shows glyph 0.
    CHECK(TextGridCreate(&grid, framebuffer.Columns, framebuffer.Rows) == OS_EOK);
    TextGridWrite(&grid, 0xFF0000, "!A\xF4\x8F\xBF\xBF");
    FramebufferDrawGrid(&framebuffer, &grid);
    CHECK(__CellShows(pixels, &video, 0, 0, '!', 0xFF0000));
    CHECK(__CellShows(pixels, &video, 1, 0, 'A', 0xFF0000));
    CHECK(__CellShows(pixels, &video, 2, 0, 0, 0xFF0000));
    CHECK(__CellShows(pixels, &video, 0, 1, ' ', 0));
    CHECK(grid.DirtyFirst > grid.DirtyLast);

    // The margin stays black.
    for (uint32_t x = 0; x < video.Width; x++) {
        for (uint32_t y = 0; y < FRAMEBUFFER_MARGIN; y++) {
            CHECK(*__Pixel(pixels, &video, x, y) == BGRX_BLACK);
        }
    }

    // Only changed rows are drawn. A mark on row 1 survives a change on row 0.
    *__Pixel(pixels, &video, FRAMEBUFFER_MARGIN, FRAMEBUFFER_MARGIN + g_fontHeight) = 0x01020304;
    TextGridWrite(&grid, 0x00FF00, "\rB");
    FramebufferDrawGrid(&framebuffer, &grid);
    CHECK(__CellShows(pixels, &video, 0, 0, 'B', 0x00FF00));
    CHECK(*__Pixel(pixels, &video, FRAMEBUFFER_MARGIN, FRAMEBUFFER_MARGIN + g_fontHeight) == 0x01020304);

    TextGridDestroy(&grid);
    FramebufferDestroy(&framebuffer);
    free(pixels);
}

// The Raspberry Pi 5 firmware framebuffer: RGB565, 2 bytes per pixel. Each
// pixel is written as 16 bits, so the next pixel and the scanline padding are
// left alone.
static void
__TestFramebufferDraw16(void)
{
    OSBootVideoDescriptor_t video = __MakeMode16(64, 40, 6);
    Framebuffer_t           framebuffer;
    TextGrid_t              grid;
    uint8_t*                pixels = malloc(video.BytesPerScanline * video.Height);
    uint32_t                left = FRAMEBUFFER_MARGIN;
    uint32_t                top = FRAMEBUFFER_MARGIN;
    uint32_t                glyph = 0;

    CHECK(pixels != NULL);
    __FillPixels(pixels, &video, 0xAA);
    CHECK(FramebufferCreate(&framebuffer, &video, pixels) == OS_EOK);
    CHECK(framebuffer.BytesPerPixel == 2);
    CHECK(FramebufferColor(&framebuffer, 0xFF0000) == 0xF800);
    CHECK(FramebufferColor(&framebuffer, 0x00FF00) == 0x07E0);

    FramebufferClear(&framebuffer);
    for (uint32_t y = 0; y < video.Height; y++) {
        for (uint32_t x = 0; x < video.Width; x++) {
            CHECK(*__Pixel16(pixels, &video, x, y) == 0);
        }
    }

    for (uint32_t i = 0; i < g_fontCharCount; i++) {
        if (g_fontIndices[i] == 'A') {
            glyph = i;
            break;
        }
    }

    CHECK(TextGridCreate(&grid, framebuffer.Columns, framebuffer.Rows) == OS_EOK);
    TextGridWrite(&grid, 0xFF0000, "A");
    FramebufferDrawGrid(&framebuffer, &grid);
    for (uint32_t y = 0; y < g_fontHeight; y++) {
        for (uint32_t x = 0; x < g_fontWidth + 1; x++) {
            bool set = (g_font[glyph * g_fontHeight + y] & (0x80 >> x)) != 0;
            CHECK(*__Pixel16(pixels, &video, left + x, top + y) == (set ? 0xF800 : 0));
        }
    }

    // The whole line, padding included, comes from Scratch, which starts out
    // zeroed. Nothing is written past the end of the line.
    CHECK(*__Pixel16(pixels, &video, video.Width - 1, top) == 0);
    CHECK(pixels[video.BytesPerScanline * video.Height - 1] == 0);

    TextGridDestroy(&grid);
    FramebufferDestroy(&framebuffer);
    free(pixels);
}

static void
__TestConsoleSetupFailures(void)
{
    static uint32_t pixels[16];

    // Nothing is mapped for a mode that cannot be drawn on.
    g_video    = __MakeMode(64, 40, 0);
    g_video.Type = OSBOOTVIDEO_TTY;
    g_mapping  = &pixels[0];
    g_mapCount = 0;
    CHECK(ConsoleInitialize() == OS_ENOTSUPPORTED);
    CHECK(g_mapCount == 0);

    g_videoStatus = OS_ENOTSUPPORTED;
    g_errorCount  = 0;
    CHECK(ConsoleInitialize() == OS_ENOTSUPPORTED);
    CHECK(g_mapCount == 0);
    CHECK(g_errorCount == 1);
    g_videoStatus = OS_EOK;

    g_video   = __MakeMode(64, 40, 0);
    g_mapping = NULL;
    CHECK(ConsoleInitialize() != OS_EOK);
    CHECK(g_mapCount == 1);
    CHECK(g_errorCount == 2);
}

// How long a test waits for another thread to reach a point, in seconds.
#define WAIT_SECONDS 10

/**
 * The stand-in for the usched mutex of the console. One pthread mutex serves
 * the one usched mutex that ConsoleStartup initializes. A lock or unlock of
 * any other mutex, or before ConsoleStartup, stops the test.
 *
 * Draw hold: while HoldDraw is set, the thread in DrawThread stops right
 * after it took the lock, until the test sets DrawGateOpen. Its unlock
 * records 'D' in Order and checks that row DrawnRow shows DrawnText by
 * then. The inhibit answer records 'A'.
 */
static struct {
    pthread_mutex_t    Mutex;
    pthread_mutex_t    StateMutex;
    pthread_cond_t     Gate;
    struct usched_mtx* Object;
    atomic_int         Waiters;
    atomic_int         HoldDraw;
    atomic_int         DrawHolding;
    int                DrawGateOpen;
    pthread_t          DrawThread;
    atomic_int         InhibitDone;
    char               Order[8];
    int                OrderLength;
    void*              DrawnPixels;
    uint32_t           DrawnRow;
    const char*        DrawnText;
    int                DrawnAtUnlock;
    int                Answers;
} g_lock = {
    .Mutex      = PTHREAD_MUTEX_INITIALIZER,
    .StateMutex = PTHREAD_MUTEX_INITIALIZER,
    .Gate       = PTHREAD_COND_INITIALIZER
};

static void
__RecordOrder(
    _In_ char event)
{
    pthread_mutex_lock(&g_lock.StateMutex);
    CHECK(g_lock.OrderLength < (int)sizeof(g_lock.Order) - 1);
    g_lock.Order[g_lock.OrderLength++] = event;
    g_lock.Order[g_lock.OrderLength]   = '\0';
    pthread_mutex_unlock(&g_lock.StateMutex);
}

static bool
__IsDrawThread(void)
{
    return atomic_load(&g_lock.HoldDraw) && pthread_equal(pthread_self(), g_lock.DrawThread);
}

void
usched_mtx_init(
    _In_ struct usched_mtx* mutex,
    _In_ int                type)
{
    CHECK(type == USCHED_MUTEX_PLAIN);
    g_lock.Object = mutex;
}

void
usched_mtx_lock(
    _In_ struct usched_mtx* mutex)
{
    CHECK(mutex != NULL && mutex == g_lock.Object);
    atomic_fetch_add(&g_lock.Waiters, 1);
    pthread_mutex_lock(&g_lock.Mutex);
    atomic_fetch_sub(&g_lock.Waiters, 1);
    if (!__IsDrawThread()) {
        return;
    }

    atomic_store(&g_lock.DrawHolding, 1);
    pthread_mutex_lock(&g_lock.StateMutex);
    while (!g_lock.DrawGateOpen) {
        pthread_cond_wait(&g_lock.Gate, &g_lock.StateMutex);
    }
    pthread_mutex_unlock(&g_lock.StateMutex);
}

void
usched_mtx_unlock(
    _In_ struct usched_mtx* mutex)
{
    CHECK(mutex != NULL && mutex == g_lock.Object);
    if (__IsDrawThread()) {
        g_lock.DrawnAtUnlock = __RowShows(
            g_lock.DrawnPixels, &g_video, g_lock.DrawnRow, g_lock.DrawnText, 0x2ECC71
        );
        __RecordOrder('D');
    }
    pthread_mutex_unlock(&g_lock.Mutex);
}

/**
 * @brief Waits until condition is true, or stops the test after
 * WAIT_SECONDS.
 */
#define WAIT_UNTIL(condition) do { \
    time_t __start = time(NULL); \
    while (!(condition)) { \
        CHECK(time(NULL) - __start < WAIT_SECONDS); \
        sched_yield(); \
    } \
} while (0)

static void*
__DrawThread(
    _In_ void* argument)
{
    (void)argument;
    g_lock.DrawThread = pthread_self();
    ConsoleDraw();
    return NULL;
}

static void*
__InhibitThread(
    _In_ void* argument)
{
    sys_log_inhibit_invocation(argument);
    atomic_store(&g_lock.InhibitDone, 1);
    return NULL;
}

// Who calls inhibit and uninhibit. The display module is the default.
static struct gracht_security_context        g_displayModule = {
    .source = GRACHT_SECURITY_KERNEL, .principal = 9, .capabilities = CAPABILITY_CONSOLE_INHIBIT
};
static const struct gracht_security_context* g_caller = &g_displayModule;
static oserr_t                               g_expectedAnswer = OS_EOK;

const struct gracht_security_context*
gracht_server_get_security_context(
    _In_ const struct gracht_message* message)
{
    CHECK(message != NULL);
    return g_caller;
}

int
sys_log_inhibit_response(
    _In_ struct gracht_message* message,
    _In_ oserr_t                result)
{
    (void)message;
    CHECK(result == g_expectedAnswer);
    g_lock.Answers++;
    __RecordOrder('A');
    return 0;
}

/**
 * @brief An inhibit that arrives while a draw runs is answered only after
 * the draw has ended, and no draw starts after the answer until uninhibit.
 * The answer goes through sys_log_inhibit_invocation of main.c, so the order
 * of the inhibit and the answer there is checked too.
 */
static void
__TestInhibitDuringDraw(
    _In_ void*  pixels,
    _In_ void*  snapshot,
    _In_ size_t size)
{
    OSKernelLogRecord_t   record = { .Level = OSSYSLOGLEVEL_DEBUG, .CoreID = 1, .ThreadID = 7 };
    struct gracht_message message = { 0 };
    pthread_t             drawThread;
    pthread_t             inhibitThread;

    // The three lines of __TestConsole are on rows 0 to 2, so this line goes
    // to row 3. The inhibit and uninhibit make the next draw draw every row.
    __FillPixels(pixels, &g_video, 0x55);
    ConsoleInhibit();
    ConsoleUninhibit();
    ConsoleShowRecord(&record, "drawn during the inhibit");

    g_lock.DrawnPixels   = pixels;
    g_lock.DrawnRow      = 3;
    g_lock.DrawnText     = "000000000 [debug-1-7] drawn during the inhibit";
    g_lock.OrderLength   = 0;
    g_lock.Order[0]      = '\0';
    g_lock.DrawGateOpen  = 0;
    g_lock.Answers       = 0;
    atomic_store(&g_lock.DrawHolding, 0);
    atomic_store(&g_lock.InhibitDone, 0);
    atomic_store(&g_lock.HoldDraw, 1);

    // The draw takes the lock and stops. The inhibit must wait for it.
    CHECK(pthread_create(&drawThread, NULL, __DrawThread, NULL) == 0);
    WAIT_UNTIL(atomic_load(&g_lock.DrawHolding));
    CHECK(pthread_create(&inhibitThread, NULL, __InhibitThread, &message) == 0);
    WAIT_UNTIL(atomic_load(&g_lock.Waiters) == 1 || atomic_load(&g_lock.InhibitDone));
    CHECK(!atomic_load(&g_lock.InhibitDone));
    CHECK(g_lock.OrderLength == 0);

    pthread_mutex_lock(&g_lock.StateMutex);
    g_lock.DrawGateOpen = 1;
    pthread_cond_broadcast(&g_lock.Gate);
    pthread_mutex_unlock(&g_lock.StateMutex);
    CHECK(pthread_join(drawThread, NULL) == 0);
    CHECK(pthread_join(inhibitThread, NULL) == 0);
    atomic_store(&g_lock.HoldDraw, 0);

    // The draw ended, with its line on the screen, before the answer.
    CHECK(g_lock.DrawnAtUnlock);
    CHECK(strcmp(&g_lock.Order[0], "DA") == 0);
    CHECK(g_lock.Answers == 1);

    // No draw after the answer, also with new messages.
    ConsoleShowRecord(&record, "after the answer");
    memcpy(snapshot, pixels, size);
    ConsoleDraw();
    CHECK(memcmp(snapshot, pixels, size) == 0);

    // Uninhibit clears the screen and draws again, as before. The newline
    // of the fifth line scrolled the grid, so the last line is on row 3.
    __FillPixels(pixels, &g_video, 0x55);
    ConsoleUninhibit();
    ConsoleDraw();
    CHECK(*__Pixel(pixels, &g_video, 0, 0) == BGRX_BLACK);
    CHECK(__RowShows(pixels, &g_video, 2, "000000000 [debug-1-7] drawn during the inhibit", 0x2ECC71));
    CHECK(__RowShows(pixels, &g_video, 3, "000000000 [debug-1-7] after the answer", 0x2ECC71));
}

/**
 * @brief A caller that may not stop the console gets a refusal and changes
 * nothing, in both directions. The console of __TestConsole is showing.
 */
static void
__CheckRefusedCaller(
    _In_ const struct gracht_security_context* caller,
    _In_ void*                                 pixels)
{
    OSKernelLogRecord_t   record = { .Level = OSSYSLOGLEVEL_DEBUG };
    struct gracht_message message = { 0 };
    int                   answers = g_lock.Answers;

    // The refused inhibit does not stop the next draw.
    g_lock.OrderLength = 0;
    g_caller           = caller;
    g_expectedAnswer   = OS_EPERMISSIONS;
    sys_log_inhibit_invocation(&message);
    CHECK(g_lock.Answers == answers + 1);
    CHECK(strstr(&g_lastLog[0], "is refused inhibit") != NULL);
    ConsoleShowRecord(&record, "still drawn");
    __FillPixels(pixels, &g_video, 0x55);
    ConsoleDraw();
    CHECK(__RowShows(pixels, &g_video, 3, "000000000 [debug-0-0] still drawn", 0x2ECC71));

    // The refused uninhibit does not start it again.
    g_caller         = &g_displayModule;
    g_expectedAnswer = OS_EOK;
    sys_log_inhibit_invocation(&message);
    g_caller = caller;
    sys_log_uninhibit_invocation(&message);
    CHECK(strstr(&g_lastLog[0], "is refused uninhibit") != NULL);
    __FillPixels(pixels, &g_video, 0x55);
    ConsoleDraw();
    CHECK(*__Pixel(pixels, &g_video, 0, 0) == 0x55555555U);

    // The module that may do it can.
    g_caller = &g_displayModule;
    sys_log_uninhibit_invocation(&message);
    ConsoleDraw();
    CHECK(*__Pixel(pixels, &g_video, 0, 0) == BGRX_BLACK);
}

/**
 * @brief inhibit and uninhibit need console-inhibit. Every other capability does
 * not help, and neither does an identity that the kernel did not give.
 */
static void
__TestInhibitCaller(
    _In_ void* pixels)
{
    const struct gracht_security_context without = {
        .source = GRACHT_SECURITY_KERNEL, .principal = 9,
        .capabilities = CAPABILITY_ALL & ~(uint32_t)CAPABILITY_CONSOLE_INHIBIT
    };
    const struct gracht_security_context unknownSource = {
        .source = GRACHT_SECURITY_NONE, .principal = 9, .capabilities = CAPABILITY_ALL
    };

    __CheckRefusedCaller(&without, pixels);
    __CheckRefusedCaller(&unknownSource, pixels);
    __CheckRefusedCaller(NULL, pixels);
}

static bool
__IsFilledWith(
    _In_ const void*                    pixels,
    _In_ const OSBootVideoDescriptor_t* video,
    _In_ uint8_t                        value)
{
    const uint8_t* bytes = pixels;

    for (size_t i = 0; i < video->BytesPerScanline * video->Height; i++) {
        if (bytes[i] != value) {
            return false;
        }
    }
    return true;
}

// Draws, and tells whether the draw reported exactly these rows of the pixels.
static bool
__DrawReports(
    _In_ const void* pixels,
    _In_ uint32_t    firstRow,
    _In_ uint32_t    rowCount)
{
    ConsoleChange_t change = ConsoleDraw();

    return change.Pixels == pixels && change.Rows.First == firstRow && change.Rows.Count == rowCount;
}

/**
 * @brief Moves the console from the boot framebuffer to other pixels and back off
 * the screen. The boot framebuffer is the one of __TestConsole.
 */
static void
__TestConsoleTargets(
    _In_ void* bootPixels)
{
    OSKernelLogRecord_t     record = { .Level = OSSYSLOGLEVEL_DEBUG };
    OSBootVideoDescriptor_t same = g_video;
    OSBootVideoDescriptor_t larger = __MakeMode(600, 7 * g_fontHeight + 2 * FRAMEBUFFER_MARGIN, 64);
    void*                   first = malloc(same.BytesPerScanline * same.Height);
    void*                   second = malloc(larger.BytesPerScanline * larger.Height);

    CHECK(first != NULL && second != NULL);
    ConsoleShowRecord(&record, "before the change");
    ConsoleDraw();

    // A target of the same size keeps the text. An inhibit from before the target
    // ends with it, as the display driver that sent it shows the target now. The
    // boot framebuffer is not touched again.
    ConsoleInhibit();
    __FillPixels(bootPixels, &g_video, 0x11);
    __FillPixels(first, &same, 0x55);
    ConsoleSetTarget(&same, first);
    ConsoleDraw();
    CHECK(__IsFilledWith(first, &same, 0x55));
    CHECK(ConsoleUpdateTarget() == CONSOLE_TEXT_KEPT);
    CHECK(ConsoleUpdateTarget() == CONSOLE_TEXT_KEPT);
    ConsoleDraw();
    CHECK(*__Pixel(first, &same, 0, 0) == BGRX_BLACK);
    CHECK(__RowShows(first, &same, 3, "000000000 [debug-0-0] before the change", 0x2ECC71));

    // inhibit and uninhibit work on the new target as they did on the old one.
    ConsoleInhibit();
    __FillPixels(first, &same, 0x55);
    ConsoleShowRecord(&record, "held back");
    ConsoleDraw();
    CHECK(__IsFilledWith(first, &same, 0x55));
    ConsoleUninhibit();
    ConsoleDraw();
    CHECK(__RowShows(first, &same, 3, "000000000 [debug-0-0] held back", 0x2ECC71));

    // A target of another size has an empty grid.
    __FillPixels(first, &same, 0x55);
    ConsoleSetTarget(&larger, second);
    CHECK(ConsoleUpdateTarget() == CONSOLE_TEXT_EMPTY);
    ConsoleShowRecord(&record, "on the larger one");
    ConsoleDraw();
    CHECK(__RowShows(second, &larger, 0, "000000000 [debug-0-0] on the larger one", 0x2ECC71));
    CHECK(__RowShows(second, &larger, 1, "    ", 0));
    CHECK(__IsFilledWith(first, &same, 0x55));

    // Dropping pixels that are not the target changes nothing. Dropping the target
    // ends every draw, and an uninhibit does not bring one back. The text is kept.
    ConsoleDropTarget(first);
    ConsoleShowRecord(&record, "goes on");
    CHECK(__DrawReports(second, FRAMEBUFFER_MARGIN + g_fontHeight, g_fontHeight));
    CHECK(__RowShows(second, &larger, 1, "000000000 [debug-0-0] goes on", 0x2ECC71));
    ConsoleDropTarget(second);
    __FillPixels(second, &larger, 0x55);
    ConsoleShowRecord(&record, "without a target");
    ConsoleInhibit();
    ConsoleUninhibit();
    CHECK(__DrawReports(NULL, 0, 0));
    CHECK(__IsFilledWith(second, &larger, 0x55));
    ConsoleSetTarget(&larger, second);
    CHECK(ConsoleUpdateTarget() == CONSOLE_TEXT_KEPT);
    ConsoleDraw();
    CHECK(__RowShows(second, &larger, 2, "000000000 [debug-0-0] without a target", 0x2ECC71));

    // A target that is dropped before the reader took it into use is never used.
    ConsoleSetTarget(&same, first);
    ConsoleDropTarget(first);
    CHECK(ConsoleUpdateTarget() == CONSOLE_TEXT_KEPT);
    ConsoleDraw();
    CHECK(__IsFilledWith(first, &same, 0x55));

    // A target that cannot be set up costs the drawing and not the text.
    larger.DepthBits = 24;
    g_errorCount     = 0;
    __FillPixels(second, &larger, 0x55);
    ConsoleSetTarget(&larger, second);
    CHECK(ConsoleUpdateTarget() == CONSOLE_TEXT_KEPT);
    CHECK(g_errorCount == 2);
    ConsoleShowRecord(&record, "still kept");
    ConsoleDraw();
    CHECK(__IsFilledWith(second, &larger, 0x55));
    CHECK(__IsFilledWith(bootPixels, &g_video, 0x11));

    free(second);
    free(first);
}

static void
__TestConsole(void)
{
    OSBootVideoDescriptor_t* video = &g_video;
    OSKernelLogRecord_t      record = { 0 };
    void*                    pixels;
    void*                    snapshot;
    size_t                   size;

    // 500 pixels fit 70 cells, so none of the lines below wraps.
    g_video   = __MakeMode(500, 5 * g_fontHeight + 2 * FRAMEBUFFER_MARGIN, 0);
    size      = g_video.BytesPerScanline * g_video.Height;
    pixels    = malloc(size);
    snapshot  = malloc(size);
    CHECK(pixels != NULL && snapshot != NULL);
    __FillPixels(pixels, video, 0xAA);
    g_mapping  = pixels;
    g_mapCount = 0;

    // An inhibit that comes before the console is set up is kept: the
    // screen stays as it is until the uninhibit, which clears it.
    ConsoleInhibit();
    CHECK(ConsoleInitialize() == OS_EOK);
    CHECK(g_mapCount == 1);
    CHECK(*__Pixel(pixels, video, 0, 0) == 0xAAAAAAAAU);
    CHECK(__DrawReports(NULL, 0, 0));
    CHECK(*__Pixel(pixels, video, 0, 0) == 0xAAAAAAAAU);
    ConsoleUninhibit();
    CHECK(__DrawReports(pixels, 0, (uint32_t)video->Height));
    CHECK(*__Pixel(pixels, video, 0, 0) == BGRX_BLACK);
    CHECK(__DrawReports(NULL, 0, 0));

    // Lines use the kernel format and level color. Trace is not shown.
    record.Level     = OSSYSLOGLEVEL_ERROR;
    record.CoreID    = 1;
    record.ThreadID  = 7;
    record.Timestamp = 5 * NSEC_PER_MSEC;
    ConsoleShowRecord(&record, "hi");
    record.Level = OSSYSLOGLEVEL_TRACE;
    ConsoleShowRecord(&record, "hidden");
    record.Level = 9;
    ConsoleShowRecord(&record, "bad level");
    ConsoleShowDropped(3);
    CHECK(__DrawReports(pixels, FRAMEBUFFER_MARGIN, 2 * g_fontHeight));
    CHECK(__RowShows(pixels, video, 0, "000000005 [error-1-7] hi", 0xFF392B));
    CHECK(__RowShows(pixels, video, 1, "[syslogd] 3 messages were dropped", 0x9B59B6));
    CHECK(__RowShows(pixels, video, 2, "    ", 0));

    // While inhibited nothing is drawn, but messages are kept.
    ConsoleInhibit();
    record.Level = OSSYSLOGLEVEL_DEBUG;
    ConsoleShowRecord(&record, "while inhibited");
    memcpy(snapshot, pixels, size);
    ConsoleDraw();
    CHECK(memcmp(snapshot, pixels, size) == 0);

    // A second uninhibit, or one without an inhibit, changes nothing.
    // After an uninhibit, the screen is cleared and drawn again.
    __FillPixels(pixels, video, 0x55);
    ConsoleUninhibit();
    ConsoleUninhibit();
    ConsoleDraw();
    CHECK(*__Pixel(pixels, video, 0, 0) == BGRX_BLACK);
    CHECK(__RowShows(pixels, video, 0, "000000005 [error-1-7] hi", 0xFF392B));
    CHECK(__RowShows(pixels, video, 2, "000000005 [debug-1-7] while inhibited", 0x2ECC71));

    memcpy(snapshot, pixels, size);
    ConsoleUninhibit();
    ConsoleDraw();
    CHECK(memcmp(snapshot, pixels, size) == 0);

    __TestInhibitDuringDraw(pixels, snapshot, size);
    __TestInhibitCaller(pixels);
    __TestConsoleTargets(pixels);

    free(snapshot);
    free(pixels);
}

// What ServiceInitialize of main.c calls besides the console. Nothing is
// started: only the order of the steps is checked. The protocol table is
// never used by the fakes, so it stays empty.
static int g_protocolsRegistered;
static int g_screenInitialized;
static int g_screenJobs;
static int g_readerStarts;

gracht_protocol_t sys_log_server_protocol;

int
gracht_server_register_protocol(
    _In_ gracht_server_t*   server,
    _In_ gracht_protocol_t* protocol)
{
    (void)server;
    (void)protocol;

    // The console's lock must be ready before an inhibit can arrive. The same
    // holds for the screen output and the events.
    CHECK(g_lock.Object != NULL);
    CHECK(g_screenInitialized == 1);
    g_protocolsRegistered++;
    return 0;
}

gracht_client_t*
GetGrachtClient(void)
{
    return NULL;
}

int
sys_device_client_register(
    _In_ gracht_client_t*                      client,
    _In_ const struct sys_device_client_events* events)
{
    (void)client;
    (void)events;
    return 0;
}

int
ctt_serial_client_register(
    _In_ gracht_client_t*                      client,
    _In_ const struct ctt_serial_client_events* events)
{
    (void)client;
    (void)events;
    return 0;
}

int
ctt_display_client_register(
    _In_ gracht_client_t*                       client,
    _In_ const struct ctt_display_client_events* events)
{
    (void)client;
    CHECK(events->presented != NULL && events->released != NULL && events->output_changed != NULL);
    return 0;
}

void
ScreenOutputInitialize(void)
{
    g_screenInitialized++;
}

void
ScreenOutputJob(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    (void)argument;
    (void)cancellationToken;
}

void
ScreenOutputDriverFound(
    _In_ uuid_t   deviceId,
    _In_ uuid_t   driverId,
    _In_ uint16_t protocolId)
{
    (void)deviceId;
    (void)driverId;
    (void)protocolId;
}

void
ScreenOutputDeviceRemoved(
    _In_ uuid_t deviceId)
{
    (void)deviceId;
}

void
ScreenOutputPresented(
    _In_ uint32_t                           output,
    _In_ const struct ctt_displayobjectref* image)
{
    (void)output;
    (void)image;
}

void
ScreenOutputReleased(
    _In_ const struct ctt_displayobjectref* image)
{
    (void)image;
}

void
ScreenOutputChanged(
    _In_ uint32_t output)
{
    (void)output;
}

oserr_t
SerialOutputInitialize(void)
{
    return OS_EOK;
}

void
SerialOutputJob(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    (void)argument;
    (void)cancellationToken;
}

void
SerialOutputPortFound(
    _In_ uuid_t   deviceId,
    _In_ uuid_t   driverId,
    _In_ uint16_t protocolId)
{
    (void)deviceId;
    (void)driverId;
    (void)protocolId;
}

void
SerialOutputPortRemoved(
    _In_ uuid_t deviceId)
{
    (void)deviceId;
}

void
SerialOutputTransmitReady(
    _In_ uuid_t deviceId)
{
    (void)deviceId;
}

oserr_t
LogReaderStart(void)
{
    g_readerStarts++;
    return OS_EOK;
}

uuid_t
usched_job_queue(
    _In_ usched_task_fn entry,
    _In_ void*          argument)
{
    (void)argument;
    g_screenJobs += entry == ScreenOutputJob;
    return 1;
}

/**
 * ServiceInitialize prepares the console's lock before it registers the
 * syslog protocol. The boot video query fails here, so no console is set up
 * and the console of the tests above stays as it is. The reader is not started
 * then, but the screen output is, as a display driver can come later.
 */
static void
__TestServiceStartup(void)
{
    struct ServiceStartupOptions options = { 0 };

    g_lock.Object         = NULL;
    g_protocolsRegistered = 0;
    g_videoStatus         = OS_ENOTSUPPORTED;
    ServiceInitialize(&options);
    g_videoStatus = OS_EOK;
    CHECK(g_protocolsRegistered == 1);
    CHECK(g_lock.Object != NULL);
    CHECK(g_screenJobs == 1);
    CHECK(g_readerStarts == 0);
}

int
main(void)
{
    __TestTextWrapAndScroll();
    __TestTextControls();
    __TestTextUtf8();
    __TestFramebufferCheckMode();
    __TestFramebufferColor();
    __TestFramebufferDraw();
    __TestFramebufferDraw16();
    ConsoleStartup();
    __TestConsoleSetupFailures();
    __TestConsole();
    __TestServiceStartup();
    printf("syslogd console tests passed\n");
    return 0;
}

#else // SYSLOGD_TEST_READER

#include "syslogd/mapping_host.h"

#define MAX_SHOWN 16
#define MAX_READS 8

struct __ReadReply {
    oserr_t  Status;
    uint64_t NextSequence;
    uint64_t Dropped;
    uint8_t  Data[512];
    uint32_t Length;
};

static struct __ReadReply g_replies[MAX_READS];
static int                g_replyCount;
static int                g_readCount;
static uint64_t           g_readSequences[MAX_READS];

static char     g_shown[MAX_SHOWN][OSKERNELLOG_MESSAGE_MAX + 1];
static int      g_shownCount;
static uint64_t g_droppedShown;
static int      g_shownAtDropped;
static int      g_drawCount;
static int      g_rowsCount;

static int g_targetAtRead;     // the console gets a target of another size before this read
static int g_updateCount;

static int g_cancelAfter;
static int g_cancelChecks;
static int g_yieldCount;
static int g_sleepCount;
static int g_sleepResult;

oserr_t
OSKernelLogRead(
    _In_  uint64_t                 sequence,
    _In_  void*                    buffer,
    _In_  size_t                   bufferSize,
    _Out_ OSKernelLogReadResult_t* result)
{
    struct __ReadReply* reply;

    CHECK(bufferSize == LOG_READER_BUFFER_SIZE);
    CHECK(__IsOneMapping(buffer, bufferSize));
    CHECK(g_readCount < g_replyCount);
    g_readSequences[g_readCount] = sequence;
    reply = &g_replies[g_readCount++];
    if (reply->Status != OS_EOK) {
        return reply->Status;
    }

    memcpy(buffer, &reply->Data[0], reply->Length);
    result->NextSequence = reply->NextSequence;
    result->Dropped      = reply->Dropped;
    result->BytesRead    = reply->Length;
    return OS_EOK;
}

void
ConsoleShowRecord(
    _In_ const OSKernelLogRecord_t* record,
    _In_ const char*                text)
{
    CHECK(g_shownCount < MAX_SHOWN);
    CHECK(strlen(text) == record->Length);
    strcpy(&g_shown[g_shownCount++][0], text);
}

void
ConsoleShowDropped(
    _In_ uint64_t count)
{
    // Dropped messages are reported before the messages after them.
    g_shownAtDropped = g_shownCount;
    g_droppedShown  += count;
}

// The reader takes a new target into use before it reads, never between the read
// and the draw.
enum ConsoleText
ConsoleUpdateTarget(void)
{
    CHECK(g_updateCount == g_readCount);
    g_updateCount++;
    return g_updateCount == g_targetAtRead ? CONSOLE_TEXT_EMPTY : CONSOLE_TEXT_KEPT;
}

// The rows of a draw tell which one it was.
ConsoleChange_t
ConsoleDraw(void)
{
    ConsoleChange_t change = { .Pixels = &g_drawCount };

    g_drawCount++;
    change.Rows.First = (uint32_t)g_drawCount;
    return change;
}

// Every draw is passed on once, right after it.
void
ScreenOutputRowsDrawn(
    _In_ const ConsoleChange_t* change)
{
    g_rowsCount++;
    CHECK(change->Pixels == &g_drawCount && change->Rows.First == (uint32_t)g_drawCount);
    CHECK(g_rowsCount == g_drawCount);
}

static usched_task_fn g_queuedEntry;
static void*          g_queuedArgument;
static int            g_queueCount;
static uuid_t         g_queueResult;

uuid_t
usched_job_queue(
    _In_ usched_task_fn entry,
    _In_ void*          argument)
{
    g_queuedEntry    = entry;
    g_queuedArgument = argument;
    g_queueCount++;
    return g_queueResult;
}

bool
usched_is_cancelled(
    _In_ const void* cancellationToken)
{
    return ++g_cancelChecks > g_cancelAfter;
}

void
usched_job_yield(void)
{
    g_yieldCount++;
}

int
usched_job_sleep_us(
    _In_ uint64_t microseconds)
{
    CHECK(microseconds > 0);
    g_sleepCount++;
    return g_sleepResult;
}

static void
__ResetReader(void)
{
    memset(&g_replies[0], 0, sizeof(g_replies));
    g_replyCount   = 0;
    g_readCount    = 0;
    g_shownCount   = 0;
    g_droppedShown = 0;
    g_drawCount    = 0;
    g_rowsCount    = 0;
    g_targetAtRead = 0;
    g_updateCount  = 0;
    g_cancelAfter  = 1000;
    g_cancelChecks = 0;
    g_yieldCount   = 0;
    g_sleepCount   = 0;
    g_sleepResult  = 0;
    g_errorCount   = 0;
}

/**
 * @brief Adds a record to a reply the way the kernel lays it out. The padding
 * after the text is filled with 'X', so a reader that expects a zero byte
 * after the text shows the padding as well.
 */
static OSKernelLogRecord_t*
__AddRecord(
    _In_ struct __ReadReply* reply,
    _In_ uint64_t            sequence,
    _In_ const char*         text)
{
    OSKernelLogRecord_t* record = (OSKernelLogRecord_t*)&reply->Data[reply->Length];
    uint32_t             length = (uint32_t)strlen(text);
    uint32_t             size   = (uint32_t)((sizeof(OSKernelLogRecord_t) + length + 7) & ~7U);

    CHECK(reply->Length + size + 8 <= sizeof(reply->Data));
    memset(record, 'X', size);
    memset(record, 0, sizeof(OSKernelLogRecord_t));
    record->Size     = size;
    record->Length   = (uint16_t)length;
    record->Level    = OSSYSLOGLEVEL_DEBUG;
    record->Sequence = sequence;
    memcpy((uint8_t*)record + sizeof(OSKernelLogRecord_t), text, length);
    reply->Length      += size;
    reply->NextSequence = sequence + 1;
    return record;
}

static void
__TestShowNext(void)
{
    LogReader_t reader;
    uint32_t    count;

    __ResetReader();
    CHECK(LogReaderCreate(NULL) == OS_EINVALPARAMS);
    CHECK(LogReaderCreate(&reader) == OS_EOK);
    CHECK(reader.NextSequence == 0);

    // Messages 3 and 4 after 3 that were dropped, then nothing new. The
    // longer message comes first, so a text copy without its zero byte shows
    // the end of the previous message.
    g_replies[0].Dropped = 3;
    __AddRecord(&g_replies[0], 3, "a longer first message");
    __AddRecord(&g_replies[0], 4, "second");
    g_replies[1].NextSequence = 5;
    g_replyCount = 2;

    CHECK(LogReaderShowNext(&reader, &count) == OS_EOK);
    CHECK(count == 2);
    CHECK(g_droppedShown == 3 && g_shownAtDropped == 0);
    CHECK(strcmp(&g_shown[0][0], "a longer first message") == 0);
    CHECK(strcmp(&g_shown[1][0], "second") == 0);
    CHECK(reader.NextSequence == 5);

    CHECK(LogReaderShowNext(&reader, &count) == OS_EOK);
    CHECK(count == 0);
    CHECK(g_readSequences[0] == 0 && g_readSequences[1] == 5);
    LogReaderDestroy(&reader);
    CHECK(reader.Buffer == NULL);

    // A reader without a buffer can be destroyed, as serial.c does when its job ends.
    g_mappingStatus = OS_EOOM;
    CHECK(LogReaderCreate(&reader) == OS_EOOM && reader.Buffer == NULL);
    g_mappingStatus = OS_EOK;
    LogReaderDestroy(&reader);
}

static void
__TestReadFailure(void)
{
    LogReader_t reader;
    uint32_t    count = 99;

    __ResetReader();
    CHECK(LogReaderCreate(&reader) == OS_EOK);
    reader.NextSequence = 12;
    g_replies[0].Status = OS_EPERMISSIONS;
    g_replyCount = 1;
    CHECK(LogReaderShowNext(&reader, &count) == OS_EPERMISSIONS);
    CHECK(count == 0);
    CHECK(reader.NextSequence == 12);
    LogReaderDestroy(&reader);
}

/**
 * @brief Reads one reply whose second record was damaged by damage(). The
 * first record must still be shown, and the reader must move past the batch.
 */
static void
__CheckMalformed(
    _In_ void (*damage)(struct __ReadReply*, OSKernelLogRecord_t*))
{
    LogReader_t          reader;
    OSKernelLogRecord_t* second;
    uint32_t             count;

    __ResetReader();
    CHECK(LogReaderCreate(&reader) == OS_EOK);
    __AddRecord(&g_replies[0], 0, "good");
    second = __AddRecord(&g_replies[0], 1, "damaged");
    damage(&g_replies[0], second);
    g_replyCount = 1;

    CHECK(LogReaderShowNext(&reader, &count) == OS_EPROTOCOL);
    CHECK(g_shownCount == 1 && strcmp(&g_shown[0][0], "good") == 0);
    CHECK(count == 1);
    CHECK(reader.NextSequence == 2);
    LogReaderDestroy(&reader);
}

static void
__SizeTooSmall(struct __ReadReply* reply, OSKernelLogRecord_t* record)
{
    record->Size = sizeof(OSKernelLogRecord_t) + record->Length - 1;
}

static void
__SizePastEnd(struct __ReadReply* reply, OSKernelLogRecord_t* record)
{
    record->Size += 8;
}

static void
__LengthTooLarge(struct __ReadReply* reply, OSKernelLogRecord_t* record)
{
    record->Length = OSKERNELLOG_MESSAGE_MAX + 1;
    record->Size   = OSKERNELLOG_RECORD_MAX + 8;
    reply->Length  = (uint32_t)(((uint8_t*)record - &reply->Data[0]) + record->Size);
    CHECK(reply->Length <= sizeof(reply->Data));
}

static void
__HeaderCutOff(struct __ReadReply* reply, OSKernelLogRecord_t* record)
{
    reply->Length = (uint32_t)(((uint8_t*)record - &reply->Data[0]) + 8);
}

static void
__TestMalformed(void)
{
    __CheckMalformed(__SizeTooSmall);
    __CheckMalformed(__SizePastEnd);
    __CheckMalformed(__LengthTooLarge);
    __CheckMalformed(__HeaderCutOff);
}

static LogReader_t*
__NewReader(void)
{
    LogReader_t* reader = malloc(sizeof(LogReader_t));

    CHECK(reader != NULL);
    CHECK(LogReaderCreate(reader) == OS_EOK);
    return reader;
}

static void
__TestJob(void)
{
    // A backlog is read again right away, and the job only sleeps once there
    // is nothing new. A failed read ends the job with an error, and the job
    // frees the reader (the leak checker fails the test otherwise).
    __ResetReader();
    __AddRecord(&g_replies[0], 0, "backlog");
    g_replies[1].NextSequence = 1;
    g_replies[2].Status = OS_EINVALPARAMS;
    g_replyCount = 3;
    LogReaderJob(__NewReader(), NULL);
    CHECK(g_readCount == 3);
    CHECK(g_yieldCount == 1);
    CHECK(g_sleepCount == 1);
    CHECK(g_drawCount == 2 && g_rowsCount == 2);
    CHECK(g_errorCount == 1);
    CHECK(strstr(&g_lastLog[0], "message 1") != NULL);

    // A cancelled job ends without reading.
    __ResetReader();
    g_cancelAfter = 0;
    LogReaderJob(__NewReader(), NULL);
    CHECK(g_readCount == 0);
    CHECK(g_errorCount == 0);

    // A failed sleep ends the job instead of spinning.
    __ResetReader();
    g_replyCount  = 1;
    g_sleepResult = -1;
    LogReaderJob(__NewReader(), NULL);
    CHECK(g_readCount == 1);
    CHECK(g_sleepCount == 1);
    CHECK(g_errorCount == 1);
}

/**
 * @brief The console gets a target of another size after two reads. The log is read
 * again from its start, and goes on from there.
 */
static void
__TestNewTarget(void)
{
    __ResetReader();
    __AddRecord(&g_replies[0], 0, "one");
    __AddRecord(&g_replies[1], 1, "two");
    __AddRecord(&g_replies[2], 0, "one");
    __AddRecord(&g_replies[2], 1, "two");
    g_replies[3].Status = OS_EINVALPARAMS;
    g_replyCount   = 4;
    g_targetAtRead = 3;
    LogReaderJob(__NewReader(), NULL);
    CHECK(g_readSequences[1] == 1);
    CHECK(g_readSequences[2] == 0);
    CHECK(g_readSequences[3] == 2);
    CHECK(g_shownCount == 4 && strcmp(&g_shown[2][0], "one") == 0);
}

/**
 * @brief The kernel dropped messages before the log is read again. That gap is not
 * reported, as some of them were shown. A gap after that is, and so is one in front of
 * the first read of all.
 */
static void
__TestNewTargetAfterDrops(void)
{
    __ResetReader();
    __AddRecord(&g_replies[0], 5, "five");
    g_replies[1].Dropped = 5;
    __AddRecord(&g_replies[1], 5, "five");
    g_replies[2].Dropped = 2;
    __AddRecord(&g_replies[2], 8, "eight");
    g_replies[3].Status = OS_EINVALPARAMS;
    g_replyCount   = 4;
    g_targetAtRead = 2;
    LogReaderJob(__NewReader(), NULL);
    CHECK(g_readSequences[1] == 0 && g_readSequences[2] == 6);
    CHECK(g_droppedShown == 2 && g_shownAtDropped == 2);

    // The first target of a console that starts late. Nothing was read before it.
    __ResetReader();
    g_replies[0].Dropped = 4;
    __AddRecord(&g_replies[0], 4, "four");
    g_replies[1].Status = OS_EINVALPARAMS;
    g_replyCount   = 2;
    g_targetAtRead = 1;
    LogReaderJob(__NewReader(), NULL);
    CHECK(g_droppedShown == 4 && g_shownAtDropped == 0);
}

/**
 * @brief The job is queued once, also when it is started for each target. A start
 * that failed can be tried again.
 */
static void
__TestStart(void)
{
    g_queueResult = UUID_INVALID;
    CHECK(LogReaderStart() == OS_EOOM);
    CHECK(g_queueCount == 1);
    g_queueResult = 5;
    CHECK(LogReaderStart() == OS_EOK);
    CHECK(LogReaderStart() == OS_EOK);
    CHECK(g_queueCount == 2);
    CHECK(g_queuedEntry == LogReaderJob);

    __ResetReader();
    g_cancelAfter = 0;
    g_queuedEntry(g_queuedArgument, NULL);
}

int
main(void)
{
    __TestStart();
    __TestNewTarget();
    __TestNewTargetAfterDrops();
    __TestShowNext();
    __TestReadFailure();
    __TestMalformed();
    __TestJob();
    CHECK(__CountMappings() == 0 && g_refusedFrees == 0);
    printf("syslogd reader tests passed\n");
    return 0;
}

#endif // SYSLOGD_TEST_READER
