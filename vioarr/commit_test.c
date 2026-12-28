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
 * Checks what a commit does in the Vioarr server on a Linux host, for commit_test.py: which pixels are
 * read and when, and the events release, frame and sync. The requests are those of a client.
 * requests_host.h says what is real and what is not.
 *
 * In every case the memory becomes unreadable for the server when the client gets its buffer back, until
 * the client sets a buffer again. A server that reads later ends the case.
 *
 * Each case is a run of its own. The name of the case is the only argument.
 */
#include "requests_host.h"

// The buffers of the cases. A picture has 16 x 8 pixels and a gap of 4 pixels after each row.
#define WIDTH        16
#define HEIGHT       8
#define STRIDE       ((WIDTH + 4) * 4)
#define SECOND       12
#define THIRD        13
#define OTHER_WINDOW 14

// Where each buffer starts in the memory.
#define FIRST_OFFSET  64
#define SECOND_OFFSET 1024
#define THIRD_OFFSET  2048

static int
OffsetOf(uint32_t buffer)
{
    return buffer == BUFFER ? FIRST_OFFSET : buffer == SECOND ? SECOND_OFFSET : THIRD_OFFSET;
}

/** Paints a buffer as the client does. Each pixel has its place in it, and the gaps are painted too. */
static void
Paint(uint32_t buffer, uint32_t seed)
{
    uint32_t* pixels = (uint32_t*)&g_memory[OffsetOf(buffer)];

    for (int i = 0; i < STRIDE / 4 * HEIGHT; i++) {
        pixels[i] = seed + (uint32_t)i;
    }
}

/** What the pixel of a buffer is that was painted with the seed. */
static uint32_t
Painted(uint32_t seed, int x, int y)
{
    return seed + (uint32_t)(y * (STRIDE / 4) + x);
}

static void
MakeBuffer(uint32_t id)
{
    REQUEST(ALICE, wm_memory_pool_create_buffer_invocation, POOL, id, OffsetOf(id), WIDTH, HEIGHT, STRIDE,
        WM_PIXEL_FORMAT_A8R8G8B8, 0);
    EXPECT_OBJECT(ALICE, id, WM_OBJECT_TYPE_BUFFER);
}

/** One client with a window and three buffers. */
static void
Start(void)
{
    StartServer();
    OpenSession(ALICE);
    CreatePool(ALICE, POOL);
    MakeBuffer(BUFFER);
    MakeBuffer(SECOND);
    MakeBuffer(THIRD);
    CreateSurface(ALICE, WINDOW);
    g_protectReleased = 1;
}

static void
Stop(void)
{
    EndSession(ALICE);
    StopServer();
}

static void
Set(uint32_t surface, uint32_t buffer)
{
    AllowReads(1);
    REQUEST(ALICE, wm_surface_set_buffer_invocation, surface, buffer);
    EXPECT_NO_ERROR();
}

static void
Damage(int x, int y, int width, int height)
{
    REQUEST(ALICE, wm_surface_invalidate_invocation, WINDOW, x, y, width, height);
    EXPECT_NO_ERROR();
}

static void
Commit(uint32_t surface)
{
    REQUEST(ALICE, wm_surface_commit_invocation, surface);
    EXPECT_NO_ERROR();
}

/** The events since the last request or frame must hold this many releases, all for one buffer. */
#define EXPECT_RELEASES(buffer, count) ExpectReleases(__LINE__, buffer, count)

static void
ExpectReleases(int line, uint32_t buffer, int count)
{
    int found = 0;

    for (int i = 0; i < g_eventCount; i++) {
        if (g_events[i].Kind == EVENT_RELEASE) {
            if (g_events[i].ID != buffer || g_events[i].Client != ALICE) {
                Fail("line %i: buffer %u of client %i was released", line, g_events[i].ID, g_events[i].Client);
            }
            found++;
        }
    }
    if (found != count) {
        Fail("line %i: buffer %u was released %i times, expected %i", line, buffer, found, count);
    }
}

/** No frame may bring another release, or read anything. */
#define EXPECT_QUIET() ExpectQuiet(__LINE__)

static void
ExpectQuiet(int line)
{
    for (int i = 0; i < 2; i++) {
        DrawFrame();
        if (CountEvents(EVENT_RELEASE) != 0 || g_uploads != 0) {
            Fail("line %i: a later frame has %i releases and %i uploads", line, CountEvents(EVENT_RELEASE), g_uploads);
        }
    }
}

/**
 * The texture must have the pixels of the new picture inside the rectangle, and those of the one before
 * around it.
 */
static void
ExpectPicture(int line, uint32_t seed, vioarr_rect_t part, uint32_t before)
{
    if (g_drawn == NULL || g_drawn->Width != WIDTH || g_drawn->Height != HEIGHT) {
        Fail("line %i: the window was not drawn with a picture of its size", line);
    }
    for (int y = 0; y < HEIGHT; y++) {
        for (int x = 0; x < WIDTH; x++) {
            int      inside = x >= part.x && x < part.x + part.width && y >= part.y && y < part.y + part.height;
            uint32_t expected = Painted(inside ? seed : before, x, y);
            uint32_t pixel = g_drawn->Pixels[y * WIDTH + x];

            if (pixel != expected) {
                Fail("line %i: the pixel %i, %i is 0x%x, expected 0x%x", line, x, y, pixel, expected);
            }
        }
    }
}
#define EXPECT_PICTURE(seed) ExpectPicture(__LINE__, seed, (vioarr_rect_t) { 0, 0, WIDTH, HEIGHT }, 0)

// ---------------------------------------------------------------------------------------------
// One release for every buffer

static void
TestSetAndCommit(void)
{
    Start();
    Paint(BUFFER, 0x1000);
    Set(WINDOW, BUFFER);

    // nothing happens before the commit
    DrawFrame();
    CHECK(g_draws == 0 && g_uploads == 0);
    EXPECT_RELEASES(BUFFER, 0);

    Commit(WINDOW);
    EXPECT_RELEASES(BUFFER, 0);
    DrawFrame();
    CHECK(g_draws == 1 && g_uploads == 1);
    EXPECT_PICTURE(0x1000);
    EXPECT_RELEASES(BUFFER, 1);
    EXPECT_QUIET();
    CHECK(g_draws == 1);

    // the client has it back, and nobody sees what it does with it before the next commit
    Paint(BUFFER, 0x2000);
    DrawFrame();
    EXPECT_PICTURE(0x1000);
    Stop();
}

static void
TestSetTwice(void)
{
    Start();
    Paint(BUFFER, 0x1000);
    Paint(SECOND, 0x2000);
    Set(WINDOW, BUFFER);
    g_protectReleased = 0;
    Set(WINDOW, SECOND);

    // the first one comes back at once, and nobody has read it
    EXPECT_RELEASES(BUFFER, 1);
    g_protectReleased = 1;
    Commit(WINDOW);
    EXPECT_RELEASES(SECOND, 0);
    DrawFrame();
    CHECK(g_uploads == 1);
    EXPECT_PICTURE(0x2000);
    EXPECT_RELEASES(SECOND, 1);
    EXPECT_QUIET();
    Stop();
}

static void
TestCommitTwice(void)
{
    Start();
    Paint(SECOND, 0x2000);
    Set(WINDOW, BUFFER);
    Commit(WINDOW);
    g_protectReleased = 0;
    Set(WINDOW, SECOND);
    EXPECT_RELEASES(BUFFER, 0);
    Commit(WINDOW);
    EXPECT_RELEASES(BUFFER, 1);
    g_protectReleased = 1;
    DrawFrame();
    CHECK(g_uploads == 1);
    EXPECT_PICTURE(0x2000);
    EXPECT_RELEASES(SECOND, 1);
    EXPECT_QUIET();
    Stop();
}

static void
TestSameBufferAgain(void)
{
    Start();
    Paint(BUFFER, 0x1000);

    // set twice, and once more after a commit. It is one buffer, and it comes back once
    Set(WINDOW, BUFFER);
    Set(WINDOW, BUFFER);
    EXPECT_RELEASES(BUFFER, 0);
    Commit(WINDOW);
    Set(WINDOW, BUFFER);
    EXPECT_RELEASES(BUFFER, 0);
    Commit(WINDOW);
    EXPECT_RELEASES(BUFFER, 0);
    DrawFrame();
    EXPECT_RELEASES(BUFFER, 1);
    EXPECT_QUIET();

    // the next time it comes back again
    Paint(BUFFER, 0x3000);
    Set(WINDOW, BUFFER);
    Commit(WINDOW);
    DrawFrame();
    EXPECT_PICTURE(0x3000);
    EXPECT_RELEASES(BUFFER, 1);
    EXPECT_QUIET();
    Stop();
}

static void
TestSurfaceDestroyed(void)
{
    Start();
    Set(WINDOW, BUFFER);
    REQUEST(ALICE, wm_surface_destroy_invocation, WINDOW);
    EXPECT_RELEASES(BUFFER, 1);
    EXPECT_QUIET();

    // one is committed and one is set
    CreateSurface(ALICE, WINDOW);
    Set(WINDOW, BUFFER);
    Commit(WINDOW);
    Set(WINDOW, SECOND);
    REQUEST(ALICE, wm_surface_destroy_invocation, WINDOW);
    CHECK(CountEvents(EVENT_RELEASE) == 2 && g_events[0].ID != g_events[1].ID);
    EXPECT_QUIET();
    Stop();
}

/** The window goes after the frame has taken its picture, while the picture is read. */
static void
DestroyWindow(void)
{
    struct gracht_message message = { .client = ALICE };

    wm_surface_destroy_invocation(&message, WINDOW);
    CHECK(CountEvents(EVENT_RELEASE) == 0);
}

static void
TestSurfaceDestroyedInUpload(void)
{
    Start();
    Set(WINDOW, BUFFER);
    REQUEST(ALICE, wm_surface_request_frame_invocation, WINDOW);
    Commit(WINDOW);
    g_onUpload = DestroyWindow;
    DrawFrame();
    CHECK(g_uploads == 1 && CountEvents(EVENT_FRAME) == 0);

    // the client still has the buffer and does not know what the server reads, so it is told
    EXPECT_RELEASES(BUFFER, 1);
    EXPECT_QUIET();
    Stop();
}

static void
TestSessionEndedBeforeCommit(void)
{
    Start();
    Set(WINDOW, BUFFER);
    g_eventCount = 0;
    EndSession(ALICE);
    EXPECT_RELEASES(BUFFER, 1);
    CHECK(g_attachments == 0);
    EXPECT_QUIET();
    StopServer();
}

static void
TestSessionEnded(void)
{
    Start();
    Set(WINDOW, BUFFER);
    Commit(WINDOW);
    Set(WINDOW, SECOND);
    g_eventCount = 0;
    EndSession(ALICE);

    // both are given back, each once, and nothing of the client is left
    CHECK(CountEvents(EVENT_RELEASE) == 2 && g_events[0].ID != g_events[1].ID);
    CHECK(g_attachments == 0);
    EXPECT_QUIET();
    StopServer();
}

static void
EndInUpload(void)
{
    EndSession(ALICE);
    CHECK(g_attachments == 1);
}

static void
TestSessionEndedInUpload(void)
{
    Start();
    Set(WINDOW, BUFFER);
    REQUEST(ALICE, wm_surface_request_frame_invocation, WINDOW);
    Commit(WINDOW);
    REQUEST(ALICE, wm_core_sync_invocation, 5);
    g_onUpload = EndInUpload;

    // nobody is there any more, and the memory goes with the upload
    DrawFrame();
    CHECK(g_uploads == 1 && g_eventCount == 0 && g_attachmentsAtDraw == 0);
    EXPECT_QUIET();
    StopServer();
}

static void
TestTwoSurfaces(void)
{
    Start();
    Paint(BUFFER, 0x1000);
    CreateSurface(ALICE, OTHER_WINDOW);
    Set(WINDOW, BUFFER);
    Set(OTHER_WINDOW, BUFFER);

    // the first window is done with it after this frame, and the other one is not
    Commit(WINDOW);
    DrawFrame();
    CHECK(g_uploads == 1);
    EXPECT_RELEASES(BUFFER, 0);
    Commit(OTHER_WINDOW);
    DrawFrame();
    CHECK(g_uploads == 1 && g_draws == 2);
    EXPECT_PICTURE(0x1000);
    EXPECT_RELEASES(BUFFER, 1);
    EXPECT_QUIET();

    // both in one frame
    Set(WINDOW, BUFFER);
    Set(OTHER_WINDOW, BUFFER);
    Commit(WINDOW);
    Commit(OTHER_WINDOW);
    DrawFrame();
    CHECK(g_uploads == 2);
    EXPECT_RELEASES(BUFFER, 1);
    EXPECT_QUIET();
    Stop();
}

static void
TestHidden(void)
{
    Start();
    Set(WINDOW, BUFFER);
    Commit(WINDOW);
    DrawFrame();
    CHECK(g_textures == 1);

    // a picture that is taken away before a frame has seen it
    Set(WINDOW, SECOND);
    Commit(WINDOW);
    Set(WINDOW, 0);
    Commit(WINDOW);
    EXPECT_RELEASES(SECOND, 1);
    DrawFrame();
    CHECK(g_draws == 0 && g_textures == 0 && g_uploads == 0);
    EXPECT_QUIET();
    Stop();
}

/** Pictures that nobody sees are read as well, so that the client gets its buffers. */
static void
TestNotOnScreen(void)
{
    Start();
    Paint(BUFFER, 0x1000);
    REQUEST(ALICE, wm_surface_move_subsurface_invocation, WINDOW, SCREEN_WIDTH + 5, 0);
    Set(WINDOW, BUFFER);
    REQUEST(ALICE, wm_surface_request_frame_invocation, WINDOW);
    Commit(WINDOW);
    REQUEST(ALICE, wm_core_sync_invocation, 5);
    DrawFrame();
    CHECK(g_draws == 0 && CountEvents(EVENT_SYNC) == 1 && CountEvents(EVENT_FRAME) == 0);
    EXPECT_RELEASES(BUFFER, 1);

    // a surface that waits for the commit of its parent
    CreateSurface(ALICE, CHILD);
    REQUEST(ALICE, wm_surface_add_subsurface_invocation, WINDOW, CHILD, 0, 0);
    Set(CHILD, SECOND);
    Commit(CHILD);
    DrawFrame();
    EXPECT_RELEASES(SECOND, 1);

    // the picture is there when the window comes
    REQUEST(ALICE, wm_surface_move_subsurface_invocation, WINDOW, 5, 0);
    DrawFrame();
    CHECK(g_draws == 1 && g_uploads == 0 && CountEvents(EVENT_FRAME) == 1);
    EXPECT_PICTURE(0x1000);
    Stop();
}

// ---------------------------------------------------------------------------------------------
// The memory

/** The client gives everything up while the picture is read. */
static void
GiveUpMemory(void)
{
    struct gracht_message message = { .client = ALICE };

    wm_memory_pool_destroy_invocation(&message, POOL);
    wm_buffer_destroy_invocation(&message, BUFFER);
    wm_buffer_destroy_invocation(&message, SECOND);
    wm_buffer_destroy_invocation(&message, THIRD);
    CHECK(CountEvents(EVENT_ERROR) == 0 && g_attachments == 1);
}

static void
TestMemoryIsHeldForUpload(void)
{
    Start();
    Paint(BUFFER, 0x1000);
    Set(WINDOW, BUFFER);
    Commit(WINDOW);
    g_onUpload = GiveUpMemory;
    DrawFrame();

    // the memory was there for the upload and is gone when the first surface is drawn
    CHECK(g_uploads == 1 && g_attachmentsAtDraw == 0 && g_attachments == 0);
    EXPECT_PICTURE(0x1000);

    // a client hears nothing of a buffer that it has destroyed
    CHECK(CountEvents(EVENT_RELEASE) == 0);
    DrawFrame();
    EXPECT_PICTURE(0x1000);
    Stop();
}

static void
TestMemoryIsHeldBeforeCommit(void)
{
    Start();
    Paint(BUFFER, 0x1000);
    Set(WINDOW, BUFFER);
    GiveUpMemory();
    DrawFrame();
    CHECK(g_uploads == 0 && g_attachments == 1);
    Commit(WINDOW);
    DrawFrame();
    EXPECT_PICTURE(0x1000);
    CHECK(g_attachments == 0 && CountEvents(EVENT_RELEASE) == 0);
    Stop();
}

// ---------------------------------------------------------------------------------------------
// The damage

struct DamageCase {
    const char*   Text;
    vioarr_rect_t First;
    vioarr_rect_t Second; // without a size there is only one
    vioarr_rect_t Expected;
};

static const struct DamageCase g_damages[] = {
    { "inside", { 3, 2, 5, 4 }, { 0, 0, 0, 0 }, { 3, 2, 5, 4 } },
    { "the left border", { 0, 2, 1, 3 }, { 0, 0, 0, 0 }, { 0, 2, 1, 3 } },
    { "the right border", { 15, 2, 1, 3 }, { 0, 0, 0, 0 }, { 15, 2, 1, 3 } },
    { "the upper border", { 4, 0, 3, 1 }, { 0, 0, 0, 0 }, { 4, 0, 3, 1 } },
    { "the lower border", { 4, 7, 3, 1 }, { 0, 0, 0, 0 }, { 4, 7, 3, 1 } },
    { "the last pixel", { 15, 7, 1, 1 }, { 0, 0, 0, 0 }, { 15, 7, 1, 1 } },
    { "past the left border", { -3, 1, 5, 2 }, { 0, 0, 0, 0 }, { 0, 1, 2, 2 } },
    { "past the right border", { 14, 1, 9, 2 }, { 0, 0, 0, 0 }, { 14, 1, 2, 2 } },
    { "past the upper border", { 1, -2, 3, 5 }, { 0, 0, 0, 0 }, { 1, 0, 3, 3 } },
    { "past the lower border", { 1, 6, 3, 50 }, { 0, 0, 0, 0 }, { 1, 6, 3, 2 } },
    { "past every border", { -5, -5, 100, 100 }, { 0, 0, 0, 0 }, { 0, 0, 16, 8 } },
    { "the largest size", { -5, -5, INT_MAX, INT_MAX }, { 0, 0, 0, 0 }, { 0, 0, 16, 8 } },
    { "far away in both directions", { INT_MIN, INT_MIN, 5, 5 }, { INT_MAX - 1, INT_MAX - 1, INT_MAX, INT_MAX },
      { 0, 0, 0, 0 } },
    { "far away and inside", { INT_MIN, INT_MIN, INT_MAX, INT_MAX }, { 5, 4, 1, 2 }, { 5, 4, 1, 2 } },
    { "a negative size", { 5, 4, -1, 2 }, { 5, 4, 1, 2 }, { 5, 4, 1, 2 } },
    { "two parts", { 2, 1, 2, 2 }, { 8, 5, 3, 1 }, { 2, 1, 9, 5 } },
    { "one part of two is outside", { 2, 1, 2, 2 }, { 20, 1, 3, 1 }, { 2, 1, 14, 2 } },
    { "left of the buffer", { -9, 0, 9, 8 }, { 0, 0, 0, 0 }, { 0, 0, 0, 0 } },
    { "right of the buffer", { 16, 0, 9, 8 }, { 0, 0, 0, 0 }, { 0, 0, 0, 0 } },
    { "above the buffer", { 0, -8, 16, 8 }, { 0, 0, 0, 0 }, { 0, 0, 0, 0 } },
    { "below the buffer", { 0, 8, 16, 8 }, { 0, 0, 0, 0 }, { 0, 0, 0, 0 } }
};

static void
TestDamage(void)
{
    uint32_t seed = 0x10000;

    Start();
    for (size_t i = 0; i < COUNT_OF(g_damages); i++) {
        const struct DamageCase* test = &g_damages[i];
        vioarr_rect_t            part = test->Expected;

        Paint(BUFFER, seed);
        Set(WINDOW, BUFFER);
        Commit(WINDOW);
        DrawFrame();
        EXPECT_PICTURE(seed);

        // the second buffer differs everywhere, so a pixel that is copied too much is seen
        Paint(SECOND, 2 * seed);
        Set(WINDOW, SECOND);
        Damage(test->First.x, test->First.y, test->First.width, test->First.height);
        if (test->Second.width != 0) {
            Damage(test->Second.x, test->Second.y, test->Second.width, test->Second.height);
        }
        Commit(WINDOW);
        DrawFrame();
        if (g_uploads != (part.width != 0)) {
            Fail("%s: there are %i uploads", test->Text, g_uploads);
        }
        if (g_uploads != 0 && memcmp(&g_lastUpload, &part, sizeof(part)) != 0) {
            Fail("%s: %i, %i, %i x %i was copied, expected %i, %i, %i x %i", test->Text, g_lastUpload.x, g_lastUpload.y,
                g_lastUpload.width, g_lastUpload.height, part.x, part.y, part.width, part.height);
        }
        ExpectPicture(__LINE__, 2 * seed, part, seed);

        // the buffer comes back also if nothing of it was read
        EXPECT_RELEASES(SECOND, 1);
        CHECK(g_texturesMade == (int)i + 1);
        EXPECT_QUIET();
        REQUEST(ALICE, wm_surface_destroy_invocation, WINDOW);
        CreateSurface(ALICE, WINDOW);
    }
    Stop();
}

/** The texture must get the changes of a picture that no frame has seen. */
static void
TestDamageOfSkippedCommit(void)
{
    Start();
    Paint(BUFFER, 0x10000);
    Set(WINDOW, BUFFER);
    Commit(WINDOW);
    DrawFrame();

    g_protectReleased = 0;
    Paint(SECOND, 0x20000);
    Set(WINDOW, SECOND);
    Damage(1, 1, 2, 2);
    Commit(WINDOW);
    Paint(THIRD, 0x20000);
    Set(WINDOW, THIRD);
    Damage(6, 4, 2, 2);
    Commit(WINDOW);
    DrawFrame();
    ExpectPicture(__LINE__, 0x20000, (vioarr_rect_t) { 1, 1, 7, 5 }, 0x10000);

    // the damage does not stay for the picture after that
    Paint(BUFFER, 0x30000);
    Set(WINDOW, BUFFER);
    Damage(15, 7, 1, 1);
    Commit(WINDOW);
    DrawFrame();
    CHECK(g_lastUpload.x == 15 && g_lastUpload.y == 7 && g_lastUpload.width == 1 && g_lastUpload.height == 1);
    Stop();
}

static void
TestWholeBuffer(void)
{
    static const vioarr_rect_t whole = { 0, 0, WIDTH, HEIGHT };

    Start();
    Paint(BUFFER, 0x1000);
    Paint(SECOND, 0x2000);

    // the first picture is copied completely, whatever the client says
    Set(WINDOW, BUFFER);
    Damage(1, 1, 1, 1);
    Commit(WINDOW);
    DrawFrame();
    EXPECT_PICTURE(0x1000);

    // a buffer without damage is a new picture, in the same texture
    Set(WINDOW, SECOND);
    Commit(WINDOW);
    DrawFrame();
    EXPECT_PICTURE(0x2000);
    CHECK(memcmp(&g_lastUpload, &whole, sizeof(whole)) == 0 && g_texturesMade == 1);

    // damage without a buffer does nothing, and is not kept for the next one
    Damage(1, 1, 1, 1);
    Commit(WINDOW);
    DrawFrame();
    CHECK(g_uploads == 0);
    Set(WINDOW, BUFFER);
    Commit(WINDOW);
    DrawFrame();
    EXPECT_PICTURE(0x1000);

    // hidden and shown between two frames, so the texture is still the one of before
    Set(WINDOW, 0);
    Commit(WINDOW);
    Set(WINDOW, SECOND);
    Damage(1, 1, 1, 1);
    Commit(WINDOW);
    DrawFrame();
    EXPECT_PICTURE(0x2000);

    // whole, and then a part before a frame came
    Paint(BUFFER, 0x3000);
    Paint(THIRD, 0x4000);
    g_protectReleased = 0;
    Set(WINDOW, BUFFER);
    Commit(WINDOW);
    Set(WINDOW, THIRD);
    Damage(1, 1, 1, 1);
    Commit(WINDOW);
    DrawFrame();
    EXPECT_PICTURE(0x4000);
    Stop();
}

static void
TestOtherTexture(void)
{
    static const struct { int Width; int Height; int Format; unsigned int Flags; } kinds[] = {
        { WIDTH, HEIGHT, WM_PIXEL_FORMAT_A8R8G8B8, 0 },
        { WIDTH - 1, HEIGHT, WM_PIXEL_FORMAT_A8R8G8B8, 0 },
        { WIDTH - 1, HEIGHT - 1, WM_PIXEL_FORMAT_A8R8G8B8, 0 },
        { WIDTH - 1, HEIGHT - 1, WM_PIXEL_FORMAT_X8R8G8B8, 0 },
        { WIDTH - 1, HEIGHT - 1, WM_PIXEL_FORMAT_X8R8G8B8, 1 }
    };

    Start();
    Paint(BUFFER, 0x1000);
    for (size_t i = 0; i < COUNT_OF(kinds); i++) {
        uint32_t id = 40 + (uint32_t)i;

        REQUEST(ALICE, wm_memory_pool_create_buffer_invocation, POOL, id, FIRST_OFFSET, kinds[i].Width, kinds[i].Height,
            STRIDE, (enum wm_pixel_format)kinds[i].Format, kinds[i].Flags);
        EXPECT_OBJECT(ALICE, id, WM_OBJECT_TYPE_BUFFER);
        Set(WINDOW, id);
        Damage(1, 1, 1, 1);
        Commit(WINDOW);
        DrawFrame();

        // each kind needs a texture of its own, which gets the whole picture
        CHECK(g_texturesMade == (int)i + 1 && g_textures == 1);
        CHECK(g_drawn->Width == kinds[i].Width && g_drawn->Height == kinds[i].Height);
        CHECK((int)g_drawn->Format == kinds[i].Format && g_drawn->Flags == kinds[i].Flags);
        CHECK(g_drawn->Pixels[0] == Painted(0x1000, 0, 0));
        CHECK(g_drawn->Pixels[kinds[i].Width * kinds[i].Height - 1] ==
            Painted(0x1000, kinds[i].Width - 1, kinds[i].Height - 1));
        EXPECT_RELEASES(id, 1);
    }
    Stop();
}

static void
TestFailedUpload(void)
{
    Start();
    Paint(BUFFER, 0x1000);
    Paint(SECOND, 0x2000);

    // without a texture nothing is drawn, and the buffer comes back
    g_textureFails = 1;
    Set(WINDOW, BUFFER);
    Commit(WINDOW);
    DrawFrame();
    CHECK(g_draws == 0 && g_uploads == 0);
    EXPECT_RELEASES(BUFFER, 1);
    g_textureFails = 0;
    Set(WINDOW, BUFFER);
    Damage(1, 1, 1, 1);
    Commit(WINDOW);
    DrawFrame();
    EXPECT_PICTURE(0x1000);

    // nobody knows what a failed copy leaves in the texture, so the next one copies everything
    g_uploadFails = 1;
    Set(WINDOW, SECOND);
    Damage(1, 1, 1, 1);
    Commit(WINDOW);
    DrawFrame();
    EXPECT_RELEASES(SECOND, 1);
    g_uploadFails = 0;
    Set(WINDOW, SECOND);
    Damage(2, 2, 1, 1);
    Commit(WINDOW);
    DrawFrame();
    EXPECT_PICTURE(0x2000);
    Stop();
}

// ---------------------------------------------------------------------------------------------
// The events frame and sync

static void
AskForFrame(void)
{
    REQUEST(ALICE, wm_surface_request_frame_invocation, WINDOW);
    EXPECT_NO_ERROR();
}

static void
TestFrameEvent(void)
{
    Start();
    Set(WINDOW, BUFFER);
    AskForFrame();
    AskForFrame();
    DrawFrame();
    CHECK(CountEvents(EVENT_FRAME) == 0);

    // the buffer comes back when it was read, and the frame event when the frame was shown
    Commit(WINDOW);
    g_eventCount = 0;
    vioarr_renderer_render(g_renderer);
    EXPECT_RELEASES(BUFFER, 1);
    CHECK(CountEvents(EVENT_FRAME) == 0);
    vioarr_renderer_end_frame(g_renderer, VIOARR_SHOW_OK);
    CHECK(CountEvents(EVENT_FRAME) == 1);
    DrawFrame();
    CHECK(CountEvents(EVENT_FRAME) == 0);

    // a frame that was not shown is drawn again
    AskForFrame();
    Commit(WINDOW);
    DrawFrameWith(VIOARR_SHOW_FAILED);
    CHECK(CountEvents(EVENT_FRAME) == 0);
    DrawFrameWith(VIOARR_SHOW_FAILED);
    CHECK(CountEvents(EVENT_FRAME) == 0);
    DrawFrame();
    CHECK(CountEvents(EVENT_FRAME) == 1);

    // two commits that both asked
    AskForFrame();
    Commit(WINDOW);
    AskForFrame();
    Commit(WINDOW);
    DrawFrame();
    CHECK(CountEvents(EVENT_FRAME) == 2);

    // a request after the frame was drawn belongs to the next frame
    g_eventCount = 0;
    vioarr_renderer_render(g_renderer);
    AskForFrame();
    Commit(WINDOW);
    vioarr_renderer_end_frame(g_renderer, VIOARR_SHOW_OK);
    CHECK(CountEvents(EVENT_FRAME) == 0);
    DrawFrame();
    CHECK(CountEvents(EVENT_FRAME) == 1);
    Stop();
}

static void
TestFrameOfHiddenSurface(void)
{
    Start();
    AskForFrame();
    Commit(WINDOW);
    DrawFrame();
    DrawFrame();
    CHECK(CountEvents(EVENT_FRAME) == 0);
    Set(WINDOW, BUFFER);
    Commit(WINDOW);
    DrawFrame();
    CHECK(CountEvents(EVENT_FRAME) == 1);
    Stop();
}

static void
Sync(uint32_t serial)
{
    REQUEST(ALICE, wm_core_sync_invocation, serial);
    EXPECT_NO_ERROR();
}

/** A sync while the pictures of a frame are read. */
static void
SyncInUpload(void)
{
    struct gracht_message message = { .client = ALICE };

    wm_core_sync_invocation(&message, 9);
    CHECK(CountEvents(EVENT_SYNC) == 0);
}

static void
TestSync(void)
{
    int redraws;

    // nothing is committed, so the answer comes at once
    Start();
    Sync(1);
    ExpectOne(__LINE__, EVENT_SYNC, ALICE, 1, 0);
    Set(WINDOW, BUFFER);
    Sync(2);
    ExpectOne(__LINE__, EVENT_SYNC, ALICE, 2, 0);

    // the answer comes after the release
    Commit(WINDOW);
    Sync(3);
    CHECK(g_eventCount == 0);
    Sync(4);
    CHECK(g_eventCount == 0);
    DrawFrame();
    CHECK(CountEvents(EVENT_RELEASE) == 1 && CountEvents(EVENT_SYNC) == 2);
    for (int i = 0; i < g_eventCount; i++) {
        if (g_events[i].Kind == EVENT_RELEASE) {
            CHECK(g_events[i + 1].Kind == EVENT_SYNC && g_events[i + 1].ID == 3 && g_events[i + 2].ID == 4);
        }
    }
    DrawFrame();
    CHECK(g_eventCount == 0);

    // one that comes during the upload can not know what the frame has taken, and asks for another one
    Set(WINDOW, BUFFER);
    Commit(WINDOW);
    redraws = g_redraws;
    g_onUpload = SyncInUpload;
    DrawFrame();
    CHECK(CountEvents(EVENT_RELEASE) == 1 && CountEvents(EVENT_SYNC) == 0 && g_redraws == redraws + 1);
    DrawFrame();
    ExpectOne(__LINE__, EVENT_SYNC, ALICE, 9, 0);
    Stop();
}

static void
TestSyncOfOthers(void)
{
    Start();
    OpenSession(BOB);
    Set(WINDOW, BUFFER);
    Commit(WINDOW);
    REQUEST(BOB, wm_core_sync_invocation, 7);
    REQUEST(ALICE, wm_core_sync_invocation, 8);
    DrawFrame();
    CHECK(CountEvents(EVENT_SYNC) == 2);
    for (int i = 0; i < g_eventCount; i++) {
        if (g_events[i].Kind == EVENT_SYNC) {
            CHECK(g_events[i].Client == (g_events[i].ID == 7 ? BOB : ALICE));
        }
    }

    // a client that ends with a request open gets no answer
    Set(WINDOW, BUFFER);
    Commit(WINDOW);
    REQUEST(BOB, wm_core_sync_invocation, 7);
    EndSession(BOB);
    DrawFrame();
    CHECK(CountEvents(EVENT_SYNC) == 0);
    Stop();
}

static void
TestNoMemory(void)
{
    int redraws;

    // the lists of a frame start empty, so the first upload needs memory
    Start();
    Paint(BUFFER, 0x1000);
    Set(WINDOW, BUFFER);
    Commit(WINDOW);
    Sync(3);
    g_allocations = 0;
    REQUEST(ALICE, wm_core_sync_invocation, 4);
    EXPECT_ERROR(ALICE, 4, ENOMEM);
    redraws = g_redraws;
    DrawFrame();
    g_allocations = -1;

    // the work stays for the next frame, and so does the answer
    CHECK(g_uploads == 0 && g_eventCount == 0 && g_redraws == redraws + 1);
    DrawFrame();
    EXPECT_PICTURE(0x1000);
    EXPECT_RELEASES(BUFFER, 1);
    CHECK(CountEvents(EVENT_SYNC) == 1);
    Stop();
}

/** More windows than the first memory of a frame has room for. */
static void
TestManyWindows(void)
{
    enum { WINDOWS = 40 };

    Start();
    Paint(BUFFER, 0x1000);
    for (uint32_t i = 0; i < WINDOWS; i++) {
        CreateSurface(ALICE, 100 + i);
        Set(100 + i, BUFFER);
        REQUEST(ALICE, wm_surface_commit_invocation, 100 + i);
    }
    DrawFrame();
    CHECK(g_uploads == WINDOWS && g_draws == WINDOWS);
    EXPECT_PICTURE(0x1000);
    EXPECT_RELEASES(BUFFER, 1);
    EXPECT_QUIET();
    Stop();
}

static const struct {
    const char* Name;
    void      (*Run)(void);
} g_cases[] = {
    { "set-and-commit", TestSetAndCommit },
    { "set-twice", TestSetTwice },
    { "commit-twice", TestCommitTwice },
    { "same-buffer-again", TestSameBufferAgain },
    { "surface-destroyed", TestSurfaceDestroyed },
    { "surface-destroyed-in-upload", TestSurfaceDestroyedInUpload },
    { "session-ended-before-commit", TestSessionEndedBeforeCommit },
    { "session-ended", TestSessionEnded },
    { "session-ended-in-upload", TestSessionEndedInUpload },
    { "two-surfaces", TestTwoSurfaces },
    { "hidden", TestHidden },
    { "not-on-screen", TestNotOnScreen },
    { "memory-held-for-upload", TestMemoryIsHeldForUpload },
    { "memory-held-before-commit", TestMemoryIsHeldBeforeCommit },
    { "damage", TestDamage },
    { "damage-of-skipped-commit", TestDamageOfSkippedCommit },
    { "whole-buffer", TestWholeBuffer },
    { "other-texture", TestOtherTexture },
    { "failed-upload", TestFailedUpload },
    { "frame-event", TestFrameEvent },
    { "frame-of-hidden-surface", TestFrameOfHiddenSurface },
    { "sync", TestSync },
    { "sync-of-others", TestSyncOfOthers },
    { "no-memory", TestNoMemory },
    { "many-windows", TestManyWindows }
};

int
main(int argc, char** argv)
{
    for (size_t i = 0; i < COUNT_OF(g_cases); i++) {
        if (argc < 2) {
            printf("%s\n", g_cases[i].Name);
        }
        else if (strcmp(argv[1], g_cases[i].Name) == 0) {
            g_cases[i].Run();
            return EXIT_SUCCESS;
        }
    }
    if (argc < 2) {
        return EXIT_SUCCESS;
    }
    Fail("there is no case %s", argv[1]);
}
