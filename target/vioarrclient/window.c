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
 * Window client test (see README.md): a window with its shared memory and its buffers.
 */

#include <os/convert/grants.h>
#include <os/grants.h>
#include <os/memory.h>
#include <os/shm.h>
#include <string.h>

#include <wm_buffer_service_client.h>
#include <wm_memory_service_client.h>
#include <wm_screen_service_client.h>

#include "client.h"

static size_t
__GetBufferSize(
    _In_ const struct ClientWindow* window)
{
    return (size_t)window->Stride * (size_t)window->Height;
}

/**
 * Makes the memory and a token of it. The server uses the token up, so it is of no use to anyone who sees
 * it later.
 */
static int
__CreateMemory(
    _In_  struct Client*       client,
    _In_  struct ClientWindow* window)
{
    size_t pageSize = MemoryPageSize();
    size_t size = window->Offset + (size_t)window->BufferCount * __GetBufferSize(window);
    SHM_t  shm = {
        .Flags = SHM_COMMIT | SHM_CLEAN,
        .Access = SHM_ACCESS_READ | SHM_ACCESS_WRITE,
        // a token covers whole pages
        .Size = (size + pageSize - 1) / pageSize * pageSize
    };
    GrantTokenOptions_t options = {
        .ResourceType = GrantTokenResourceTypeSHM,
        .TargetType = GrantTokenTargetTypeAny,
        .TargetGlobalHandleID = UUID_INVALID,
        .Scope = GrantTokenScopeRead,
        .Data.SHM.Length = (uint32_t)shm.Size,
        .Flags = GrantTokenFlagsSingleUse
    };
    GrantToken_t token;
    oserr_t      status;

    status = SHMCreate(&shm, &window->Memory);
    if (status != OS_EOK) {
        window->Memory.ID = UUID_INVALID;
        return ClientFail(client, "shared memory could not be made: %u", status);
    }

    status = OSGrantTokenCreate(window->Memory.ID, &options, &token);
    if (status != OS_EOK) {
        return ClientFail(client, "the token of the memory could not be made: %u", status);
    }

    status = __ToSysGrantToken(&token, &window->Token);
    if (status != OS_EOK) {
        return ClientFail(client, "the token of the memory could not be converted: %u", status);
    }
    return 0;
}

/**
 * Asks the server for the pool and the buffers. It answers with an event for each one.
 */
static int
__CreateBuffers(
    _In_ struct Client*       client,
    _In_ struct ClientWindow* window,
    _In_ enum wm_pixel_format format)
{
    struct vali_link_message message = ClientMessage(client);

    window->Pool = client->NextId++;
    client->ObjectsAsked++;
    if (ClientSent(client, wm_memory_create_pool(client->Client, &message.base, window->Pool, &window->Token),
                   "create_pool") != 0) {
        return -1;
    }

    for (int i = 0; i < window->BufferCount; i++) {
        struct ClientBuffer* buffer = &window->Buffers[i];
        size_t               offset = window->Offset + (size_t)i * __GetBufferSize(window);

        *buffer = (struct ClientBuffer) { .Id = client->NextId++ };
        message = ClientMessage(client);
        client->ObjectsAsked++;
        if (ClientSent(client, wm_memory_pool_create_buffer(client->Client, &message.base, window->Pool, buffer->Id,
                                                            (int)offset, window->Width, window->Height,
                                                            window->Stride, format, 0), "create_buffer") != 0) {
            return -1;
        }
    }
    return 0;
}

int
ClientWindowCreate(
    _In_    struct Client*       client,
    _InOut_ struct ClientWindow* window,
    _In_    int                  x,
    _In_    int                  y,
    _In_    enum wm_pixel_format format)
{
    struct vali_link_message message = ClientMessage(client);

    window->Id = client->NextId++;
    window->Memory.ID = UUID_INVALID;
    window->FramesAsked = 0;
    window->Frames = 0;
    window->Focus = CLIENT_FOCUS_NONE;
    window->FocusLosses = 0;
    client->Window = window;
    if (__CreateMemory(client, window) != 0 || __CreateBuffers(client, window, format) != 0) {
        return -1;
    }

    client->ObjectsAsked++;
    if (ClientSent(client, wm_screen_create_surface(client->Client, &message.base, client->Screen, window->Id, x, y,
                                                    window->Width, window->Height), "create_surface") != 0 ||
        ClientSync(client) != 0) {
        return -1;
    }
    if (client->Objects != client->ObjectsAsked) {
        return ClientFail(client, "the server has made %u objects of %u", client->Objects, client->ObjectsAsked);
    }
    return 0;
}

static int
__DestroyObjects(
    _In_ struct Client*       client,
    _In_ struct ClientWindow* window)
{
    struct vali_link_message message = ClientMessage(client);

    if (ClientSent(client, wm_surface_destroy(client->Client, &message.base, window->Id), "destroy") != 0) {
        return -1;
    }
    for (int i = 0; i < window->BufferCount; i++) {
        message = ClientMessage(client);
        if (ClientSent(client, wm_buffer_destroy(client->Client, &message.base, window->Buffers[i].Id),
                       "destroy") != 0) {
            return -1;
        }
    }

    message = ClientMessage(client);
    if (ClientSent(client, wm_memory_pool_destroy(client->Client, &message.base, window->Pool), "destroy") != 0) {
        return -1;
    }
    return ClientSync(client);
}

int
ClientWindowDestroy(
    _In_ struct Client*       client,
    _In_ struct ClientWindow* window)
{
    int     status = -1;
    oserr_t error;

    if (client->Reason[0] == '\0') {
        status = __DestroyObjects(client, window);
    }
    client->Window = NULL;

    // the used token still has a record in the kernel
    if (window->Token.export_id != 0) {
        error = OSGrantTokenRevoke(window->Token.export_id);
        if (error != OS_EOK) {
            status = ClientFail(client, "the token of the memory could not be revoked: %u", error);
        }
    }
    if (window->Memory.ID != UUID_INVALID) {
        error = SHMRelease(&window->Memory);
        if (error != OS_EOK) {
            status = ClientFail(client, "the shared memory could not be released: %u", error);
        }
    }
    return status;
}

uint32_t*
ClientWindowPixels(
    _In_ const struct ClientWindow* window,
    _In_ int                        buffer)
{
    OSHandle_t memory = window->Memory;
    uint8_t*   bytes = SHMBuffer(&memory);

    return (uint32_t*)(bytes + window->Offset + (size_t)buffer * __GetBufferSize(window));
}

void
ClientWindowFill(
    _In_ const struct ClientWindow* window,
    _In_ int                        buffer,
    _In_ struct ClientRect          area,
    _In_ uint32_t                   color)
{
    uint32_t* pixels = ClientWindowPixels(window, buffer);
    size_t    stride = (size_t)window->Stride / CLIENT_BYTES_PER_PIXEL;

    for (int y = area.Y; y < area.Y + area.Height; y++) {
        for (int x = area.X; x < area.X + area.Width; x++) {
            pixels[(size_t)y * stride + (size_t)x] = color;
        }
    }
}

int
ClientWindowCommit(
    _In_ struct Client*           client,
    _In_ struct ClientWindow*     window,
    _In_ int                      buffer,
    _In_ const struct ClientRect* damage,
    _In_ int                      damageCount)
{
    struct vali_link_message message = ClientMessage(client);

    if (ClientSent(client, wm_surface_set_buffer(client->Client, &message.base, window->Id,
                                                 window->Buffers[buffer].Id), "set_buffer") != 0) {
        return -1;
    }
    for (int i = 0; i < damageCount; i++) {
        message = ClientMessage(client);
        if (ClientSent(client, wm_surface_invalidate(client->Client, &message.base, window->Id, damage[i].X,
                                                     damage[i].Y, damage[i].Width, damage[i].Height),
                       "invalidate") != 0) {
            return -1;
        }
    }

    message = ClientMessage(client);
    if (ClientSent(client, wm_surface_request_frame(client->Client, &message.base, window->Id),
                   "request_frame") != 0) {
        return -1;
    }
    window->FramesAsked++;

    message = ClientMessage(client);
    if (ClientSent(client, wm_surface_commit(client->Client, &message.base, window->Id), "commit") != 0) {
        return -1;
    }
    window->Buffers[buffer].Commits++;
    return 0;
}

int
ClientWindowHide(
    _In_ struct Client*       client,
    _In_ struct ClientWindow* window)
{
    struct vali_link_message message = ClientMessage(client);

    // the ID 0 stands for no buffer
    if (ClientSent(client, wm_surface_set_buffer(client->Client, &message.base, window->Id, 0), "set_buffer") != 0) {
        return -1;
    }
    message = ClientMessage(client);
    return ClientSent(client, wm_surface_commit(client->Client, &message.base, window->Id), "commit");
}

static int
__IsReleased(
    _In_ struct Client* client)
{
    const struct ClientWindow* window = client->Window;

    for (int i = 0; i < window->BufferCount; i++) {
        if (window->Buffers[i].Releases < window->Buffers[i].Commits) {
            return 0;
        }
    }
    return 1;
}

static int
__IsShown(
    _In_ struct Client* client)
{
    return client->Window->Frames >= client->Window->FramesAsked;
}

int
ClientWindowWaitShown(
    _In_ struct Client* client)
{
    if (ClientWait(client, __IsReleased, "release of a buffer") != 0) {
        return -1;
    }
    return ClientWait(client, __IsShown, "frame event");
}

int
ClientWindowCheckEvents(
    _In_ struct Client*       client,
    _In_ struct ClientWindow* window)
{
    if (ClientWindowWaitShown(client) != 0 || ClientSync(client) != 0) {
        return -1;
    }
    for (int i = 0; i < window->BufferCount; i++) {
        if (window->Buffers[i].Releases != window->Buffers[i].Commits) {
            return ClientFail(client, "buffer %i was committed %u times and released %u times", i,
                              window->Buffers[i].Commits, window->Buffers[i].Releases);
        }
    }
    if (window->Frames != window->FramesAsked) {
        return ClientFail(client, "%u frame events were asked for and %u came", window->FramesAsked, window->Frames);
    }
    return 0;
}
