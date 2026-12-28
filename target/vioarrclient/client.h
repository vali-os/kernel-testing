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
 * Window client test (see README.md): what its files share. A client has one connection to the window
 * manager and at most one window at a time. Nothing here is static, so each client has its own state.
 *
 * A function that can fail returns 0 or -1. The first failure is kept as a text for the last line of the
 * program (ClientFail), and every later one is ignored.
 */

#ifndef __VIOARR_CLIENT_H__
#define __VIOARR_CLIENT_H__

#include <gracht/client.h>
#include <gracht/link/vali.h>
#include <os/osdefs.h>
#include <os/types/handle.h>
#include <stddef.h>
#include <stdint.h>

#include <wm_core_service_client.h>
#include <wm_memory_pool_service_client.h>
#include <wm_surface_service_client.h>

// The two programs of the test. The first one shows the scenes and ends without cleaning up. The second
// one shows a window during all that time, and checks that it works afterwards.
enum ClientRole {
    CLIENT_FIRST,
    CLIENT_SECOND
};

// The smallest screen on which the window of the second client is never below one of the first, apart
// from the scene that fills the screen.
#define CLIENT_LEAST_WIDTH  1024
#define CLIENT_LEAST_HEIGHT 720

// The first ID that each client gives to an object. The window has the first one of its objects, so the
// first client knows the ID of the window of the second one, and may not reach it.
#define CLIENT_FIRST_IDS  1U
#define CLIENT_SECOND_IDS 0x1000U

#define CLIENT_BYTES_PER_PIXEL 4
#define CLIENT_BUFFERS         3
#define CLIENT_REASON_LENGTH   160

struct ClientRect {
    int X;
    int Y;
    int Width;
    int Height;
};

/** Commits: How often the buffer was committed. Releases: How often the server gave it back. */
struct ClientBuffer {
    uint32_t Id;
    uint32_t Commits;
    uint32_t Releases;
};

enum ClientFocus {
    CLIENT_FOCUS_NONE, // the window does not have it
    CLIENT_FOCUS_HELD
};

/**
 * A window with its pool and its buffers.
 * Offset: Where the first buffer starts in the pool. The others follow, each with Stride * Height bytes.
 * Memory: The pool as the client sees it. ID is UUID_INVALID if there is none.
 * Token: The token that the server has used for the pool.
 * FramesAsked, Frames: The frame events that were asked for, and those that came.
 * FocusLosses: How often the window lost the focus, as the window of another client was shown.
 */
struct ClientWindow {
    uint32_t               Id;
    uint32_t               Pool;
    int                    Width;
    int                    Height;
    int                    Stride;
    size_t                 Offset;
    OSHandle_t             Memory;
    struct sys_grant_token Token;
    struct ClientBuffer    Buffers[CLIENT_BUFFERS];
    int                    BufferCount;
    uint32_t               FramesAsked;
    uint32_t               Frames;
    enum ClientFocus       Focus;
    uint32_t               FocusLosses;
};

/** An error event that a request must give. */
struct ClientError {
    uint32_t Id;
    int      Code;
};

/**
 * Name: The start of every log line, and the name of the program.
 * Client: NULL without a connection.
 * Session: The handle of the session. ID is UUID_INVALID if there is none.
 * NextId: The ID of the next object.
 * ObjectsAsked, Objects: The objects that were asked for, and those that the server has made.
 * SyncAsked, SyncAnswered: The serials of the last sync request and of its last answer.
 * Errors, Error: How many errors came that no scene has asked for yet, and the first of them.
 * Strange: How many events came that fit nothing of this client.
 * Window: The window that is there, or NULL.
 * Scene: What the client does now, for the last line.
 * Reason: Why the test failed, or an empty text.
 */
struct Client {
    const char*          Name;
    gracht_client_t*     Client;
    uuid_t               Server;
    OSHandle_t           Session;
    uint32_t             Screen;
    int                  ScreenWidth;
    int                  ScreenHeight;
    uint32_t             NextId;
    uint32_t             ObjectsAsked;
    uint32_t             Objects;
    uint32_t             SyncAsked;
    uint32_t             SyncAnswered;
    uint32_t             Errors;
    struct ClientError   Error;
    uint32_t             Strange;
    struct ClientWindow* Window;
    const char*          Scene;
    char                 Reason[CLIENT_REASON_LENGTH];
};

typedef int (*ClientCondition_t)(struct Client*);

/////////////////////////////////////////////////////////////////////////////
// client.c

/** @brief The job of a program. argument is its role. It ends the process. */
void
ClientJob(
    _In_ void* argument,
    _In_ void* cancellationToken);

/////////////////////////////////////////////////////////////////////////////
// connection.c

/** @brief Keeps the first reason of a failure. Always returns -1. */
int
ClientFail(
    _In_ struct Client* client,
    _In_ const char*    format,
    ...);

/**
 * @brief Connects to the window manager, opens the session, takes its handle and asks for the screen.
 * The server may still be starting, so the first steps are tried again for a while.
 */
int
ClientConnect(
    _In_ struct Client* client);

/** @brief Closes the session and the connection. Works after a failure of ClientConnect as well. */
void
ClientDisconnect(
    _In_ struct Client* client);

/** @brief The message of a request to the server. */
struct vali_link_message
ClientMessage(
    _In_ const struct Client* client);

/** @brief Checks the result of a request that was sent. what names it in the reason. */
int
ClientSent(
    _In_ struct Client* client,
    _In_ int            status,
    _In_ const char*    what);

/**
 * @brief Handles events until the condition is true. what names it in the reason. Fails after an error
 * or an event that nobody expected, and when nothing helps for a long time.
 */
int
ClientWait(
    _In_ struct Client*    client,
    _In_ ClientCondition_t condition,
    _In_ const char*       what);

/** @brief Handles events for this time, and lets the picture stay on the screen. */
int
ClientHold(
    _In_ struct Client* client,
    _In_ uint32_t       milliseconds);

/** @brief Waits until the server has done everything that was asked before. */
int
ClientSync(
    _In_ struct Client* client);

/** @brief Waits for an error event, which must have this ID and this code. */
int
ClientExpectError(
    _In_ struct Client* client,
    _In_ uint32_t       id,
    _In_ int            code,
    _In_ const char*    what);

/** @brief The time since the boot in microseconds. */
uint64_t
ClientNow(void);

/////////////////////////////////////////////////////////////////////////////
// window.c

/**
 * @brief Makes a window that is not shown yet, with its memory and its buffers. The caller sets the
 * size, the stride, the offset and the number of buffers. On a failure ClientWindowDestroy frees what
 * was made.
 */
int
ClientWindowCreate(
    _In_    struct Client*       client,
    _InOut_ struct ClientWindow* window,
    _In_    int                  x,
    _In_    int                  y,
    _In_    enum wm_pixel_format format);

/**
 * @brief Destroys the window at the server and frees the memory. If the test has failed already, only
 * the memory is freed.
 */
int
ClientWindowDestroy(
    _In_ struct Client*       client,
    _In_ struct ClientWindow* window);

/** @brief The first pixel of a buffer. */
uint32_t*
ClientWindowPixels(
    _In_ const struct ClientWindow* window,
    _In_ int                        buffer);

/** @brief Paints a part of a buffer. */
void
ClientWindowFill(
    _In_ const struct ClientWindow* window,
    _In_ int                        buffer,
    _In_ struct ClientRect          area,
    _In_ uint32_t                   color);

/**
 * @brief Sets a buffer and commits it. Without damage the whole buffer is new. Asks for a frame event.
 * The buffer must not be written until it is released.
 */
int
ClientWindowCommit(
    _In_ struct Client*           client,
    _In_ struct ClientWindow*     window,
    _In_ int                      buffer,
    _In_ const struct ClientRect* damage,
    _In_ int                      damageCount);

/** @brief Hides the window until the next commit with a buffer. */
int
ClientWindowHide(
    _In_ struct Client*       client,
    _In_ struct ClientWindow* window);

/** @brief Waits until the last commit is on the screen and every buffer was released. */
int
ClientWindowWaitShown(
    _In_ struct Client* client);

/**
 * @brief Checks that each commit gave one release and each request one frame event, and no more. The
 * server has done everything when this returns.
 */
int
ClientWindowCheckEvents(
    _In_ struct Client*       client,
    _In_ struct ClientWindow* window);

/////////////////////////////////////////////////////////////////////////////
// scenes.c and steady.c

/**
 * @brief Shows the scenes of the first client. Only returns after a failure, as the last scene ends the
 * process.
 */
int
ClientRunScenes(
    _In_ struct Client* client);

/** @brief Shows the window of the second client until the first one is gone, and checks it then. */
int
ClientRunSteady(
    _In_ struct Client* client);

#endif //!__VIOARR_CLIENT_H__
