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
 * Window client test (see README.md): the scenes of the first client. The host test has the picture that
 * each scene must leave on the screen (testing/vioarr/client_test.c). A change here needs one there.
 */

#include <errno.h>
#include <os/grants.h>
#include <os/syslog.h>
#include <stdlib.h>

#include <wm_memory_pool_service_client.h>
#include <wm_memory_service_client.h>

#include "client.h"

// Every window has its corner here, away from the window of the second client.
#define __PLACE_X 40
#define __PLACE_Y 40

// How long the last picture of a scene stays, so that a person or a boot test can look at it.
#define __PICTURE_MS 3000U

#define __HELLO_WIDTH  160
#define __HELLO_HEIGHT 100
#define __HELLO_COLOR  0xFF808080U

#define __SMALL_WIDTH      600
#define __SMALL_HEIGHT     400
#define __SMALL_FRAMES     60
#define __SMALL_BAR_WIDTH  64
#define __SMALL_BAR_STEP   8
#define __SMALL_COLOR      0xFF203040U
#define __SMALL_BAR_COLOR  0xFFE0A000U

#define __STRIDE_WIDTH     300
#define __STRIDE_HEIGHT    200
#define __STRIDE_PADDING   37
#define __STRIDE_OFFSET    (4096 + 64)
#define __STRIDE_COLOR     0xFF106020U
#define __STRIDE_MARK      { 130, 85, 40, 30 }
#define __STRIDE_MARK_COLOR 0xFFF0F0F0U
#define __OUTSIDE_COLOR    0xFFFF00FFU // it must never be on the screen

#define __REPLACE_WIDTH  240
#define __REPLACE_HEIGHT 160
#define __REPLACE_COLORS { 0xFFC00000U, 0xFF00C000U, 0xFF0000C0U }

#define __FULL_FRAMES 30
#define __FULL_COLOR  0xFF303030U
#define __FULL_STEP   0x00040201U // what each frame adds to the colour

#define __REFUSED_WIDTH  200
#define __REFUSED_HEIGHT 150
#define __REFUSED_COLOR  0xFF602060U

#define __LEAVE_WIDTH  300
#define __LEAVE_HEIGHT 200
#define __LEAVE_COLOR  0xFF006060U

/**
 * Show: Shows the scene in its window. The size of the window is set, and the rest of it is empty.
 */
struct __Scene {
    const char* Name;
    int (*Show)(struct Client*, struct ClientWindow*);
};

static struct ClientRect
__WholeWindow(
    _In_ const struct ClientWindow* window)
{
    return (struct ClientRect) { 0, 0, window->Width, window->Height };
}

/** Makes a window of this size, in which every buffer has one colour. */
static int
__CreateWindow(
    _In_ struct Client*       client,
    _In_ struct ClientWindow* window,
    _In_ int                  width,
    _In_ int                  height,
    _In_ int                  buffers,
    _In_ uint32_t             color)
{
    window->Width = width;
    window->Height = height;
    window->Stride = width * CLIENT_BYTES_PER_PIXEL;
    window->BufferCount = buffers;
    if (ClientWindowCreate(client, window, __PLACE_X, __PLACE_Y, WM_PIXEL_FORMAT_A8R8G8B8) != 0) {
        return -1;
    }
    for (int i = 0; i < buffers; i++) {
        ClientWindowFill(window, i, __WholeWindow(window), color);
    }
    return 0;
}

static int
__LostFocus(
    _In_ struct Client* client)
{
    return client->Window->FocusLosses != 0;
}

/**
 * Meets the second client. Its window takes the focus away from this one, whichever of them is there
 * first (steady.c). From then on it is on the screen in every scene.
 */
static int
__ShowHello(
    _In_ struct Client*       client,
    _In_ struct ClientWindow* window)
{
    if (__CreateWindow(client, window, __HELLO_WIDTH, __HELLO_HEIGHT, 1, __HELLO_COLOR) != 0 ||
        ClientWindowCommit(client, window, 0, NULL, 0) != 0 ||
        ClientWait(client, __LostFocus, "second client") != 0 ||
        ClientWindowCheckEvents(client, window) != 0) {
        return -1;
    }
    DEBUG("%s: hello: ok, the second client is there", client->Name);
    return 0;
}

static struct ClientRect
__GetBar(
    _In_ int frame)
{
    return (struct ClientRect) { frame * __SMALL_BAR_STEP, 0, __SMALL_BAR_WIDTH, __SMALL_HEIGHT };
}

/**
 * Moves a bar with two buffers and names only what changed. The server keeps one picture of the window, so
 * the damage is the bar of the frame before and the new one. The buffer has the bar of two frames before.
 */
static int
__ShowSmall(
    _In_ struct Client*       client,
    _In_ struct ClientWindow* window)
{
    if (__CreateWindow(client, window, __SMALL_WIDTH, __SMALL_HEIGHT, 2, __SMALL_COLOR) != 0) {
        return -1;
    }

    for (int frame = 0; frame < __SMALL_FRAMES; frame++) {
        struct ClientRect damage[2] = { __GetBar(frame), __GetBar(frame - 1) };
        int               buffer = frame % 2;

        if (frame >= 2) {
            ClientWindowFill(window, buffer, __GetBar(frame - 2), __SMALL_COLOR);
        }
        ClientWindowFill(window, buffer, __GetBar(frame), __SMALL_BAR_COLOR);

        // the first picture is new everywhere
        if (ClientWindowCommit(client, window, buffer, damage, frame == 0 ? 0 : 2) != 0 ||
            ClientWindowWaitShown(client) != 0) {
            return -1;
        }
    }
    if (ClientWindowCheckEvents(client, window) != 0) {
        return -1;
    }
    DEBUG("%s: small: ok, %i frames", client->Name, __SMALL_FRAMES);
    return 0;
}

/**
 * Shows a picture that has other pixels before it, after it and between its rows. A server that reads one
 * of these shows a colour that is nowhere in the picture.
 */
static int
__ShowStride(
    _In_ struct Client*       client,
    _In_ struct ClientWindow* window)
{
    const struct ClientRect mark = __STRIDE_MARK;
    uint32_t*               memory;
    size_t                  count;

    window->Width = __STRIDE_WIDTH;
    window->Height = __STRIDE_HEIGHT;
    window->Stride = (__STRIDE_WIDTH + __STRIDE_PADDING) * CLIENT_BYTES_PER_PIXEL;
    window->Offset = __STRIDE_OFFSET;
    window->BufferCount = 1;
    if (ClientWindowCreate(client, window, __PLACE_X, __PLACE_Y, WM_PIXEL_FORMAT_A8R8G8B8) != 0) {
        return -1;
    }

    memory = ClientWindowPixels(window, 0) - __STRIDE_OFFSET / CLIENT_BYTES_PER_PIXEL;
    count = (__STRIDE_OFFSET + (size_t)window->Stride * __STRIDE_HEIGHT) / CLIENT_BYTES_PER_PIXEL;
    for (size_t i = 0; i < count; i++) {
        memory[i] = __OUTSIDE_COLOR;
    }
    ClientWindowFill(window, 0, __WholeWindow(window), __STRIDE_COLOR);
    if (ClientWindowCommit(client, window, 0, NULL, 0) != 0 || ClientWindowWaitShown(client) != 0) {
        return -1;
    }

    // a part of the picture has the same stride
    ClientWindowFill(window, 0, mark, __STRIDE_MARK_COLOR);
    if (ClientWindowCommit(client, window, 0, &mark, 1) != 0 || ClientWindowCheckEvents(client, window) != 0) {
        return -1;
    }
    DEBUG("%s: stride: ok, 2 frames with %i bytes per row", client->Name, window->Stride);
    return 0;
}

/** Commits three buffers without a wait. Each one comes back once, and the last one is on the screen. */
static int
__ShowReplace(
    _In_ struct Client*       client,
    _In_ struct ClientWindow* window)
{
    static const uint32_t colors[] = __REPLACE_COLORS;

    if (__CreateWindow(client, window, __REPLACE_WIDTH, __REPLACE_HEIGHT, CLIENT_BUFFERS, 0) != 0) {
        return -1;
    }
    for (int i = 0; i < CLIENT_BUFFERS; i++) {
        ClientWindowFill(window, i, __WholeWindow(window), colors[i]);
    }
    for (int i = 0; i < CLIENT_BUFFERS; i++) {
        if (ClientWindowCommit(client, window, i, NULL, 0) != 0) {
            return -1;
        }
    }
    if (ClientWindowCheckEvents(client, window) != 0) {
        return -1;
    }
    DEBUG("%s: replace: ok, %i releases", client->Name, CLIENT_BUFFERS);
    return 0;
}

/** Changes every pixel of the screen in each frame. The times are only for the log. */
static int
__ShowFull(
    _In_ struct Client*       client,
    _In_ struct ClientWindow* window)
{
    uint64_t total = 0;
    uint64_t longest = 0;

    window->Width = client->ScreenWidth;
    window->Height = client->ScreenHeight;
    window->Stride = window->Width * CLIENT_BYTES_PER_PIXEL;
    window->BufferCount = 2;
    if (ClientWindowCreate(client, window, 0, 0, WM_PIXEL_FORMAT_X8R8G8B8) != 0) {
        return -1;
    }

    for (int frame = 0; frame < __FULL_FRAMES; frame++) {
        uint64_t start;
        uint64_t time;

        ClientWindowFill(window, frame % 2, __WholeWindow(window), __FULL_COLOR + (uint32_t)frame * __FULL_STEP);
        start = ClientNow();
        if (ClientWindowCommit(client, window, frame % 2, NULL, 0) != 0 || ClientWindowWaitShown(client) != 0) {
            return -1;
        }
        time = ClientNow() - start;
        total += time;
        longest = time > longest ? time : longest;
    }
    if (ClientWindowCheckEvents(client, window) != 0) {
        return -1;
    }
    DEBUG("%s: full: ok, %i frames of %i x %i, average %u us, longest %u us from the commit to the frame event",
          client->Name, __FULL_FRAMES, window->Width, window->Height, (unsigned int)(total / __FULL_FRAMES),
          (unsigned int)longest);
    return 0;
}

/** Each of these requests must give one error. The window works as before after them. */
static int
__ShowRefused(
    _In_ struct Client*       client,
    _In_ struct ClientWindow* window)
{
    struct vali_link_message message;
    uint32_t                 id;

    if (__CreateWindow(client, window, __REFUSED_WIDTH, __REFUSED_HEIGHT, 1, __REFUSED_COLOR) != 0 ||
        ClientWindowCommit(client, window, 0, NULL, 0) != 0 || ClientWindowWaitShown(client) != 0) {
        return -1;
    }

    // far more rows than the pool has
    id = client->NextId++;
    message = ClientMessage(client);
    if (ClientSent(client, wm_memory_pool_create_buffer(client->Client, &message.base, window->Pool, id,
                                                        window->Stride, __REFUSED_WIDTH, 4096, window->Stride,
                                                        WM_PIXEL_FORMAT_A8R8G8B8, 0), "create_buffer") != 0 ||
        ClientExpectError(client, id, EINVAL, "a buffer outside of its pool") != 0) {
        return -1;
    }

    // the window of the second client exists, but not for this one
    message = ClientMessage(client);
    if (ClientSent(client, wm_surface_commit(client->Client, &message.base, CLIENT_SECOND_IDS), "commit") != 0 ||
        ClientExpectError(client, CLIENT_SECOND_IDS, ENOENT, "the window of another client") != 0) {
        return -1;
    }

    // the token of this window made its pool
    id = client->NextId++;
    message = ClientMessage(client);
    if (ClientSent(client, wm_memory_create_pool(client->Client, &message.base, id, &window->Token),
                   "create_pool") != 0 ||
        ClientExpectError(client, id, ECANCELED, "a used token") != 0) {
        return -1;
    }

    if (ClientWindowCommit(client, window, 0, NULL, 0) != 0 || ClientWindowCheckEvents(client, window) != 0) {
        return -1;
    }
    DEBUG("%s: refused: ok, 3 errors", client->Name);
    return 0;
}

/**
 * Ends the process while the server still has work for it: a buffer that it must read, one that waits for a
 * commit, a frame event and a sync. Nothing is destroyed or closed. The server must do that when the kernel
 * closes the handle of the session.
 */
static int
__Leave(
    _In_ struct Client*       client,
    _In_ struct ClientWindow* window)
{
    struct vali_link_message message;

    if (__CreateWindow(client, window, __LEAVE_WIDTH, __LEAVE_HEIGHT, 2, __LEAVE_COLOR) != 0 ||
        ClientWindowCommit(client, window, 0, NULL, 0) != 0) {
        return -1;
    }

    message = ClientMessage(client);
    if (ClientSent(client, wm_surface_set_buffer(client->Client, &message.base, window->Id,
                                                 window->Buffers[1].Id), "set_buffer") != 0) {
        return -1;
    }
    message = ClientMessage(client);
    if (ClientSent(client, wm_core_sync(client->Client, &message.base, client->SyncAsked + 1), "sync") != 0) {
        return -1;
    }
    DEBUG("%s: PASS hello small stride replace full refused, and leave ends the process with abort now",
          client->Name);
    abort();
}

static const struct __Scene g_scenes[] = {
    { "hello", __ShowHello },
    { "small", __ShowSmall },
    { "stride", __ShowStride },
    { "replace", __ShowReplace },
    { "full", __ShowFull },
    { "refused", __ShowRefused },
    { "leave", __Leave } // this one does not return
};

int
ClientRunScenes(
    _In_ struct Client* client)
{
    for (size_t i = 0; i < sizeof(g_scenes) / sizeof(g_scenes[0]); i++) {
        struct ClientWindow window = { 0 };
        int                 status;

        client->Scene = g_scenes[i].Name;
        status = g_scenes[i].Show(client, &window);
        if (status == 0) {
            status = ClientHold(client, __PICTURE_MS);
        }
        if (ClientWindowDestroy(client, &window) != 0 || status != 0) {
            return -1;
        }
    }
    return ClientFail(client, "the process did not end");
}
