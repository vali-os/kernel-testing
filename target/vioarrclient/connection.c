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
 * Window client test (see README.md): the connection to the window manager, its events, and the waits.
 */

#include <errno.h>
#include <os/convert/grants.h>
#include <os/handle.h>
#include <os/syslog.h>
#include <os/time.h>
#include <os/usched/job.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include <wm_buffer_service_client.h>
#include <wm_keyboard_service_client.h>
#include <wm_pointer_service_client.h>
#include <wm_screen_service_client.h>

#include "client.h"

#define __SERVER_PATH "/service/vioarr"

// The server has its path before it can answer. Until it has a screen it drops an open without an answer,
// so each try has a limit of its own. gracht logs two lines in the server for an open that is dropped, so
// the pause between two tries is long.
#define __OPEN_TRIES     72U
#define __OPEN_LIMIT_MS  1000U
#define __OPEN_PAUSE_MS  1000U

// The time between two looks for events, in a wait and while a picture stays, and the longest wait for one.
// A slow machine needs seconds for a frame of the whole screen, so the limit only ends a test that hangs.
#define __POLL_MS        1U
#define __HOLD_POLL_MS   200U
#define __WAIT_LIMIT_US  (60ULL * 1000000ULL)

enum __OpenResult {
    __OPEN_ANSWERED,
    __OPEN_NO_ANSWER,
    __OPEN_BROKEN
};

int
ClientFail(
    _In_ struct Client* client,
    _In_ const char*    format,
    ...)
{
    va_list arguments;

    if (client->Reason[0] == '\0') {
        va_start(arguments, format);
        (void)vsnprintf(&client->Reason[0], sizeof(client->Reason), format, arguments);
        va_end(arguments);
    }
    return -1;
}

/////////////////////////////////////////////////////////////////////////////
// Events

static void
__OnSync(
    _In_ gracht_client_t* connection,
    _In_ void*            context,
    _In_ const uint32_t   serial)
{
    struct Client* client = context;
    _CRT_UNUSED(connection);

    // one request is open at a time
    if (serial != client->SyncAsked || serial == client->SyncAnswered) {
        client->Strange++;
        return;
    }
    client->SyncAnswered = serial;
}

static void
__OnError(
    _In_ gracht_client_t* connection,
    _In_ void*            context,
    _In_ const uint32_t   id,
    _In_ const int        errorCode,
    _In_ const char*      description)
{
    struct Client* client = context;
    _CRT_UNUSED(connection);
    _CRT_UNUSED(description);

    if (client->Errors == 0) {
        client->Error = (struct ClientError) { id, errorCode };
    }
    client->Errors++;
}

static void
__OnObject(
    _In_ gracht_client_t*          connection,
    _In_ void*                     context,
    _In_ const uint32_t            id,
    _In_ const enum wm_object_type type)
{
    struct Client* client = context;
    _CRT_UNUSED(connection);

    if (type == WM_OBJECT_TYPE_SCREEN) {
        client->Screen = id;
    } else if (type == WM_OBJECT_TYPE_MEMORY_POOL || type == WM_OBJECT_TYPE_BUFFER || type == WM_OBJECT_TYPE_SURFACE) {
        client->Objects++;
    }
}

static void
__OnMode(
    _In_ gracht_client_t*              connection,
    _In_ void*                         context,
    _In_ const uint32_t                id,
    _In_ const enum wm_mode_attributes attributes,
    _In_ const int                     width,
    _In_ const int                     height,
    _In_ const int                     refreshRate)
{
    struct Client* client = context;
    _CRT_UNUSED(connection);
    _CRT_UNUSED(refreshRate);

    if (id == client->Screen && (attributes & WM_MODE_ATTRIBUTES_CURRENT)) {
        client->ScreenWidth = width;
        client->ScreenHeight = height;
    }
}

static void
__OnRelease(
    _In_ gracht_client_t* connection,
    _In_ void*            context,
    _In_ const uint32_t   id)
{
    struct Client*       client = context;
    struct ClientWindow* window = client->Window;
    _CRT_UNUSED(connection);

    for (int i = 0; window != NULL && i < window->BufferCount; i++) {
        if (window->Buffers[i].Id == id) {
            window->Buffers[i].Releases++;
            return;
        }
    }
    client->Strange++;
}

static void
__OnFrame(
    _In_ gracht_client_t* connection,
    _In_ void*            context,
    _In_ const uint32_t   id)
{
    struct Client* client = context;
    _CRT_UNUSED(connection);

    if (client->Window == NULL || client->Window->Id != id) {
        client->Strange++;
        return;
    }
    client->Window->Frames++;
}

static void
__OnFocus(
    _In_ gracht_client_t* connection,
    _In_ void*            context,
    _In_ const uint32_t   id,
    _In_ const uint8_t    focus)
{
    struct Client* client = context;
    _CRT_UNUSED(connection);

    // the window can be gone when its event arrives
    if (client->Window == NULL || client->Window->Id != id) {
        return;
    }
    client->Window->Focus = focus ? CLIENT_FOCUS_HELD : CLIENT_FOCUS_NONE;
    client->Window->FocusLosses += focus ? 0 : 1;
}

// An event without a handler is dropped. Without its table gracht logs a line for each one, and a mouse
// would then fill the log.
static const struct wm_core_client_events g_coreEvents = {
    .sync = __OnSync,
    .error = __OnError,
    .object = __OnObject
};
static const struct wm_screen_client_events   g_screenEvents = { .mode = __OnMode };
static const struct wm_buffer_client_events   g_bufferEvents = { .release = __OnRelease };
static const struct wm_surface_client_events  g_surfaceEvents = { .frame = __OnFrame, .focus = __OnFocus };
static const struct wm_pointer_client_events  g_pointerEvents = { 0 };
static const struct wm_keyboard_client_events g_keyboardEvents = { 0 };

/**
 * Handles the events that have arrived, and does not wait for more.
 */
static int
__HandleEvents(
    _In_ struct Client* client)
{
    for (;;) {
        if (gracht_client_wait_message(client->Client, NULL, 0) == 0) {
            continue;
        }

        if (errno == ENODATA) {
            return 0;
        }

        // ENOENT is the late answer to an open that was given up
        if (errno != ENOENT) {
            return ClientFail(client, "reading an event failed with %i", errno);
        }
    }
}

/////////////////////////////////////////////////////////////////////////////
// Waits

uint64_t
ClientNow(void)
{
    OSTimestamp_t now = { 0 };

    if (OSGetTime(OSTimeSource_MONOTONIC, &now) != OS_EOK) {
        return 0;
    }
    return (uint64_t)now.Seconds * 1000000U + (uint64_t)now.Nanoseconds / 1000U;
}

static int
__Sleep(
    _In_ struct Client* client,
    _In_ uint32_t       milliseconds)
{
    if (usched_job_sleep_us((uint64_t)milliseconds * 1000U) != 0) {
        return ClientFail(client, "a sleep failed with %i", errno);
    }
    return 0;
}

static int
__CheckEvents(
    _In_ struct Client* client,
    _In_ const char*    what)
{
    if (client->Errors != 0) {
        return ClientFail(client, "error %i for object %u while waiting for %s", client->Error.Code,
                          client->Error.Id, what);
    }
    if (client->Strange != 0) {
        return ClientFail(client, "%u unexpected events while waiting for %s", client->Strange, what);
    }
    return 0;
}

int
ClientWait(
    _In_ struct Client*    client,
    _In_ ClientCondition_t condition,
    _In_ const char*       what)
{
    uint64_t start = ClientNow();

    for (;;) {
        if (__HandleEvents(client) != 0 || __CheckEvents(client, what) != 0) {
            return -1;
        }
        if (condition(client)) {
            return 0;
        }
        if (ClientNow() - start >= __WAIT_LIMIT_US) {
            return ClientFail(client, "there is no %s", what);
        }
        if (__Sleep(client, __POLL_MS) != 0) {
            return -1;
        }
    }
}

int
ClientHold(
    _In_ struct Client* client,
    _In_ uint32_t       milliseconds)
{
    uint64_t start = ClientNow();

    while (ClientNow() - start < (uint64_t)milliseconds * 1000U) {
        if (__HandleEvents(client) != 0 || __CheckEvents(client, "the end of the picture") != 0 ||
            __Sleep(client, __HOLD_POLL_MS) != 0) {
            return -1;
        }
    }
    return 0;
}

static int
__IsSynced(
    _In_ struct Client* client)
{
    return client->SyncAnswered == client->SyncAsked;
}

int
ClientSync(
    _In_ struct Client* client)
{
    struct vali_link_message message = ClientMessage(client);

    client->SyncAsked++;
    if (ClientSent(client, wm_core_sync(client->Client, &message.base, client->SyncAsked), "sync") != 0) {
        return -1;
    }
    return ClientWait(client, __IsSynced, "answer to sync");
}

int
ClientExpectError(
    _In_ struct Client* client,
    _In_ uint32_t       id,
    _In_ int            code,
    _In_ const char*    what)
{
    uint64_t           start = ClientNow();
    struct ClientError error;

    // ClientWait would take the error for one that nobody expected
    while (__HandleEvents(client) == 0 && client->Errors == 0) {
        if (ClientNow() - start >= __WAIT_LIMIT_US) {
            return ClientFail(client, "%s gave no error", what);
        }
        if (__Sleep(client, __POLL_MS) != 0) {
            return -1;
        }
    }
    if (client->Reason[0] != '\0') {
        return -1;
    }

    error = client->Error;
    if (client->Errors != 1 || error.Id != id || error.Code != code) {
        return ClientFail(client, "%s gave %u errors, the first is %i for object %u", what, client->Errors,
                          error.Code, error.Id);
    }
    client->Errors = 0;
    return 0;
}

/////////////////////////////////////////////////////////////////////////////
// The start and the end

struct vali_link_message
ClientMessage(
    _In_ const struct Client* client)
{
    return (struct vali_link_message)VALI_MSG_INIT_HANDLE(client->Server);
}

int
ClientSent(
    _In_ struct Client* client,
    _In_ int            status,
    _In_ const char*    what)
{
    if (status != 0) {
        return ClientFail(client, "%s could not be sent: %i", what, errno);
    }
    return 0;
}

static int
__CreateConnection(
    _In_ struct Client* client)
{
    gracht_client_configuration_t config;
    struct gracht_link_vali*      link;

    if (gracht_link_vali_create(&link) != 0) {
        return ClientFail(client, "creating a link failed with %i", errno);
    }

    gracht_client_configuration_init(&config);
    gracht_client_configuration_set_link(&config, (struct gracht_link*)link);
    gracht_client_configuration_set_context(&config, client);
    if (gracht_client_create(&config, &client->Client) != 0) {
        client->Client = NULL;
        return ClientFail(client, "creating a gracht client failed with %i", errno);
    }

    if (gracht_client_connect(client->Client) != 0) {
        return ClientFail(client, "connecting the gracht client failed with %i", errno);
    }

    if (wm_core_client_register(client->Client, &g_coreEvents) != 0 ||
        wm_screen_client_register(client->Client, &g_screenEvents) != 0 ||
        wm_buffer_client_register(client->Client, &g_bufferEvents) != 0 ||
        wm_surface_client_register(client->Client, &g_surfaceEvents) != 0 ||
        wm_pointer_client_register(client->Client, &g_pointerEvents) != 0 ||
        wm_keyboard_client_register(client->Client, &g_keyboardEvents) != 0) {
        return ClientFail(client, "registering the events failed with %i", errno);
    }
    return 0;
}

/**
 * Sends one open and waits for its answer. Before the server is ready there is no path, or nobody who
 * answers. An open that is given up can still have made the session. The next one then gets its answer.
 */
static enum __OpenResult
__TryOpen(
    _In_  struct Client*          client,
    _Out_ oserr_t*                statusOut,
    _Out_ struct sys_grant_token* tokenOut)
{
    struct vali_link_message message = {
        .address = { .Type = IPC_ADDRESS_PATH, .Data.Path = __SERVER_PATH }
    };
    int error;

    if (wm_core_open(client->Client, &message.base) != 0) {
        return __OPEN_NO_ANSWER;
    }

    if (gracht_client_await_timeout(client->Client, &message.base, 0, __OPEN_LIMIT_MS) != 0) {
        error = errno;
        if (gracht_client_abandon(client->Client, &message.base) != 0) {
            (void)ClientFail(client, "an open could not be given up: %i", errno);
            return __OPEN_BROKEN;
        }
        if (error != ETIMEDOUT) {
            (void)ClientFail(client, "waiting for the answer to open failed with %i", error);
            return __OPEN_BROKEN;
        }
        return __OPEN_NO_ANSWER;
    }

    // The server does not know the contract yet, or could not answer.
    if (gracht_client_get_status(client->Client, &message.base) != GRACHT_MESSAGE_COMPLETED) {
        (void)gracht_client_abandon(client->Client, &message.base);
        return __OPEN_NO_ANSWER;
    }

    if (wm_core_open_result(client->Client, &message.base, statusOut, &client->Server, tokenOut) != 0) {
        (void)ClientFail(client, "the answer to open can not be read: %i", errno);
        return __OPEN_BROKEN;
    }
    return __OPEN_ANSWERED;
}

static int
__Open(
    _In_  struct Client*          client,
    _Out_ struct sys_grant_token* tokenOut)
{
    enum __OpenResult result = __OPEN_NO_ANSWER;
    uint32_t          tries = 0;
    oserr_t           status = OS_EUNKNOWN;

    while (result == __OPEN_NO_ANSWER) {
        if (tries == __OPEN_TRIES) {
            return ClientFail(client, "the server did not answer %u times", tries);
        }
        if (tries != 0 && __Sleep(client, __OPEN_PAUSE_MS) != 0) {
            return -1;
        }
        result = __TryOpen(client, &status, tokenOut);
        tries++;
    }
    if (result == __OPEN_BROKEN) {
        return -1;
    }

    DEBUG("%s: the server answered open on try %u with %u", client->Name, tries, status);
    if (status == OS_EBUSY) {
        return ClientFail(client, "the server has no room for one more client");
    }
    if (status != OS_EOK) {
        return ClientFail(client, "the server refused the session with %u", status);
    }
    return 0;
}

/**
 * Takes the handle of the session. This comes before every other call, as the server may end a session
 * whose handle nobody has.
 */
static int
__TakeSession(
    _In_ struct Client*                client,
    _In_ const struct sys_grant_token* wireToken)
{
    GrantToken_t token;
    oserr_t      status;

    status = __FromSysGrantToken(wireToken, &token);
    if (status != OS_EOK) {
        return ClientFail(client, "the token of the session is not valid: %u", status);
    }

    status = OSHandleImport(&token, &client->Session);
    if (status != OS_EOK) {
        client->Session.ID = UUID_INVALID;
        return ClientFail(client, "the handle of the session could not be taken: %u", status);
    }
    return 0;
}

static int
__HasScreen(
    _In_ struct Client* client)
{
    return client->Screen != 0;
}

static int
__HasMode(
    _In_ struct Client* client)
{
    return client->ScreenWidth != 0;
}

static int
__FindScreen(
    _In_ struct Client* client)
{
    struct vali_link_message message = ClientMessage(client);

    if (ClientSent(client, wm_core_get_objects(client->Client, &message.base), "get_objects") != 0 ||
        ClientWait(client, __HasScreen, "screen") != 0) {
        return -1;
    }

    message = ClientMessage(client);
    if (ClientSent(client, wm_screen_get_modes(client->Client, &message.base, client->Screen), "get_modes") != 0 ||
        ClientWait(client, __HasMode, "mode of the screen") != 0) {
        return -1;
    }

    DEBUG("%s: the screen is %i x %i", client->Name, client->ScreenWidth, client->ScreenHeight);
    if (client->ScreenWidth < CLIENT_LEAST_WIDTH || client->ScreenHeight < CLIENT_LEAST_HEIGHT) {
        return ClientFail(client, "the screen is smaller than %i x %i", CLIENT_LEAST_WIDTH, CLIENT_LEAST_HEIGHT);
    }
    return 0;
}

int
ClientConnect(
    _In_ struct Client* client)
{
    struct sys_grant_token token;

    if (__CreateConnection(client) != 0 || __Open(client, &token) != 0 || __TakeSession(client, &token) != 0) {
        return -1;
    }
    return __FindScreen(client);
}

void
ClientDisconnect(
    _In_ struct Client* client)
{
    oserr_t status;

    if (client->Session.ID != UUID_INVALID) {
        status = OSHandleRelease(&client->Session);
        if (status != OS_EOK) {
            (void)ClientFail(client, "the handle of the session could not be closed: %u", status);
        }
    }
    if (client->Client != NULL) {
        gracht_client_shutdown(client->Client);
        client->Client = NULL;
    }
}
