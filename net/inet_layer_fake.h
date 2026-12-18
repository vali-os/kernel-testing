/**
 * Copyright, Philip Meulengracht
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
 *
 * A fake Internet socket layer for the host tests of the socket manager.
 *
 * It implements stack/inet/inet.h without a stack, so a test decides when a
 * bind or connect ends, when datagrams arrive and when the stack releases a
 * socket. The hooks of the real Internet domain run on the thread of the
 * test. stack/inet tests the layer itself in testing/net/inet_test.c.
 */

#ifndef __NET_TEST_INET_LAYER_FAKE_H__
#define __NET_TEST_INET_LAYER_FAKE_H__

#include "../../services/netd/stack/api/inet/inet.h"

#define FAKE_INET_SOCKETS 8

// What the stack knows of one socket.
enum FakeInetSocketState {
    FAKE_INET_FREE = 0,
    FAKE_INET_OPEN,
    FAKE_INET_CLOSED
};

typedef struct FakeInetSocket {
    enum FakeInetSocketState State;
    enum NetInetSocketKind   Kind;
    uint64_t                 Generation;
    uint64_t                 Client;
    uint64_t                 Key;
    NetInetPipe_t            Send;
    NetInetPipe_t            Receive;
    // The bind or connect the stack holds, and whether its result is ready.
    int                      Waiting;
    int                      ResultReady;
    uint64_t                 RequestId;
    oserr_t                  ResultStatus;
    struct sockaddr          LastAddress;
    oserr_t                  LastError;
    struct sockaddr          Local;
    struct sockaddr          Peer;
    int                      HasPeer;
    unsigned int             SendReadyCalls;
    unsigned int             CloseCalls;
    // The broadcast option, and how often it was set.
    enum NetInetBroadcast    Broadcast;
    unsigned int             BroadcastCalls;
} FakeInetSocket_t;

struct NetInet {
    NetInetHooks_t   Hooks;
    int              HooksSet;
    FakeInetSocket_t Sockets[FAKE_INET_SOCKETS];
    // The status of the next call, OS_EOK to run it normally.
    oserr_t          OpenStatus;
    oserr_t          SubmitStatus;
    oserr_t          CloseStatus;
};

/**
 * @brief Clears the fake. The hooks are cleared as well.
 */
void
FakeInetReset(
    _In_ NetInet_t* inet);

/**
 * @brief Finds the open or closed socket that was opened with key.
 * @return The socket, or NULL.
 */
FakeInetSocket_t*
FakeInetFind(
    _In_ NetInet_t* inet,
    _In_ uint64_t   key);

/**
 * @brief Ends the waiting bind or connect of the socket with status, as the
 * Deliver hook of the layer does, and calls Notify with NET_INET_EVENT_RESULT.
 */
void
FakeInetFinish(
    _In_ NetInet_t*        inet,
    _In_ FakeInetSocket_t* socket,
    _In_ oserr_t           status);

/**
 * @brief Calls Notify with NET_INET_EVENT_RECEIVED for the socket.
 */
void
FakeInetReceive(
    _In_ NetInet_t*        inet,
    _In_ FakeInetSocket_t* socket);

/**
 * @brief Frees the socket and calls Released, as the layer does when it is
 * done with a closed socket or when the stack stops.
 */
void
FakeInetRelease(
    _In_ NetInet_t*        inet,
    _In_ FakeInetSocket_t* socket);

#endif //!__NET_TEST_INET_LAYER_FAKE_H__
