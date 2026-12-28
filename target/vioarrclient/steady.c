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
 * Window client test (see README.md): the second client. It keeps a small window on the screen while the
 * first client shows its scenes, and checks after the end of that one that its own window still works.
 *
 * No client can see another one. But the focus goes to each window that is shown, and comes back when that
 * window is gone. So this client knows from its focus events when a window of the first one is there.
 */

#include <os/syslog.h>

#include "client.h"

// The window is at the bottom right, this far from the edges.
#define __WIDTH    320
#define __HEIGHT   200
#define __DISTANCE 40

#define __COLOR       0xFF2050A0U
#define __EDGE        8
#define __EDGE_COLOR  0xFFFFFFFFU
#define __BLOCK       { 144, 84, 32, 32 }
#define __BLOCK_COLOR 0xFFFFD000U
#define __BLOCK_OTHER 0xFF804000U

// The time between two changes of the block.
#define __PULSE_MS 250U

// The first client is gone when the focus has stayed here this long. Its scenes follow each other faster.
#define __QUIET_US (15ULL * 1000000ULL)

// These only end a test in which the first client does not come or does not end.
#define __COME_LIMIT_US (180ULL * 1000000ULL)
#define __GONE_LIMIT_US (900ULL * 1000000ULL)

#define __LAST_COMMITS 10
#define __PICTURE_MS   3000U

/**
 * Commits: How many pictures were shown. The next one goes into the other buffer.
 * SeenLosses: How many losses of the focus the client has dealt with. One can come at any time, so only the
 *             number tells whether there is a new one.
 */
struct __Steady {
    struct ClientWindow Window;
    int                 Commits;
    uint32_t            SeenLosses;
};

static void
__Paint(
    _In_ const struct ClientWindow* window,
    _In_ int                        buffer)
{
    ClientWindowFill(window, buffer, (struct ClientRect) { 0, 0, __WIDTH, __HEIGHT }, __EDGE_COLOR);
    ClientWindowFill(window, buffer, (struct ClientRect) { __EDGE, __EDGE, __WIDTH - 2 * __EDGE,
                                                           __HEIGHT - 2 * __EDGE }, __COLOR);
}

/** Changes the colour of the block and waits until it is on the screen. */
static int
__Pulse(
    _In_ struct Client*   client,
    _In_ struct __Steady* steady,
    _In_ int              damageCount)
{
    const struct ClientRect block = __BLOCK;
    int                     buffer = steady->Commits % 2;

    ClientWindowFill(&steady->Window, buffer, block, buffer == 0 ? __BLOCK_COLOR : __BLOCK_OTHER);
    steady->Commits++;
    if (ClientWindowCommit(client, &steady->Window, buffer, &block, damageCount) != 0) {
        return -1;
    }
    return ClientWindowWaitShown(client);
}

/** Goes on until a window of the first client has taken the focus. */
static int
__WaitForOther(
    _In_ struct Client*   client,
    _In_ struct __Steady* steady)
{
    uint64_t start = ClientNow();

    while (steady->Window.FocusLosses == steady->SeenLosses) {
        if (ClientNow() - start >= __COME_LIMIT_US) {
            return ClientFail(client, "the first client did not come");
        }
        if (__Pulse(client, steady, 1) != 0 || ClientHold(client, __PULSE_MS) != 0) {
            return -1;
        }
    }
    return 0;
}

/** Hides the window. The next picture shows it as if it was new, which gives it the focus. */
static int
__HideOnce(
    _In_ struct Client*   client,
    _In_ struct __Steady* steady)
{
    if (ClientWindowHide(client, &steady->Window) != 0 || ClientSync(client) != 0) {
        return -1;
    }

    // hiding the window can take the focus as well, and that is no sign of the first client
    steady->SeenLosses = steady->Window.FocusLosses;
    return 0;
}

/** Goes on until no other window has had the focus for a while. */
static int
__WaitForQuiet(
    _In_ struct Client*   client,
    _In_ struct __Steady* steady)
{
    uint64_t start = ClientNow();
    uint64_t quiet = start;

    while (ClientNow() - quiet < __QUIET_US) {
        uint32_t losses = steady->Window.FocusLosses;

        if (ClientNow() - start >= __GONE_LIMIT_US) {
            return ClientFail(client, "the first client did not end");
        }
        if (__Pulse(client, steady, 1) != 0 || ClientHold(client, __PULSE_MS) != 0) {
            return -1;
        }
        if (steady->Window.Focus != CLIENT_FOCUS_HELD || steady->Window.FocusLosses != losses) {
            quiet = ClientNow();
        }
    }
    return 0;
}

static int
__Run(
    _In_ struct Client*   client,
    _In_ struct __Steady* steady)
{
    int x = client->ScreenWidth - __WIDTH - __DISTANCE;
    int y = client->ScreenHeight - __HEIGHT - __DISTANCE;

    client->Scene = "window";
    if (ClientWindowCreate(client, &steady->Window, x, y, WM_PIXEL_FORMAT_A8R8G8B8) != 0) {
        return -1;
    }
    __Paint(&steady->Window, 0);
    __Paint(&steady->Window, 1);
    if (__Pulse(client, steady, 0) != 0 || __Pulse(client, steady, 0) != 0) {
        return -1;
    }
    DEBUG("%s: window: ok, %i x %i at %i, %i", client->Name, __WIDTH, __HEIGHT, x, y);

    // If the first client came later, it has not seen this window come. It is shown once more for it.
    client->Scene = "steady";
    if (__WaitForOther(client, steady) != 0 || __HideOnce(client, steady) != 0 ||
        __WaitForOther(client, steady) != 0 || __WaitForQuiet(client, steady) != 0 ||
        ClientWindowCheckEvents(client, &steady->Window) != 0) {
        return -1;
    }
    DEBUG("%s: steady: ok, %i commits until the first client was gone", client->Name, steady->Commits);

    client->Scene = "after";
    for (int i = 0; i < __LAST_COMMITS; i++) {
        if (__Pulse(client, steady, 0) != 0) {
            return -1;
        }
    }

    // the last picture always has the same colour
    if (steady->Commits % 2 == 0 && __Pulse(client, steady, 0) != 0) {
        return -1;
    }
    if (ClientWindowCheckEvents(client, &steady->Window) != 0) {
        return -1;
    }
    DEBUG("%s: after: ok, the window still works", client->Name);
    return ClientHold(client, __PICTURE_MS);
}

int
ClientRunSteady(
    _In_ struct Client* client)
{
    struct __Steady steady = {
        .Window = { .Width = __WIDTH, .Height = __HEIGHT, .Stride = __WIDTH * CLIENT_BYTES_PER_PIXEL, .BufferCount = 2 }
    };
    int status = __Run(client, &steady);

    if (ClientWindowDestroy(client, &steady.Window) != 0) {
        return -1;
    }
    return status;
}
