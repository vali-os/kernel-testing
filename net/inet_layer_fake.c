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
 * The fake Internet socket layer, see inet_layer_fake.h. It follows the rules
 * of stack/inet/inet.h for the calls the Internet domain makes: stale
 * references, one bind or connect at a time, and results that wait until
 * they are taken.
 */

#include "inet_layer_fake.h"
#include <string.h>

void
FakeInetReset(
    _In_ NetInet_t* inet)
{
    memset(inet, 0, sizeof(*inet));
}

FakeInetSocket_t*
FakeInetFind(
    _In_ NetInet_t* inet,
    _In_ uint64_t   key)
{
    int i;

    for (i = 0; i < FAKE_INET_SOCKETS; i++) {
        if (inet->Sockets[i].State != FAKE_INET_FREE && inet->Sockets[i].Key == key) {
            return &inet->Sockets[i];
        }
    }
    return NULL;
}

// Turns a reference into its socket, if the socket is open or closed and the
// generation matches.
static FakeInetSocket_t*
__Resolve(
    _In_ NetInet_t*                inet,
    _In_ const NetInetSocketRef_t* ref)
{
    FakeInetSocket_t* socket;

    if (inet == NULL || ref == NULL || ref->Slot >= FAKE_INET_SOCKETS) {
        return NULL;
    }
    socket = &inet->Sockets[ref->Slot];
    if (socket->State == FAKE_INET_FREE || socket->Generation != ref->Generation) {
        return NULL;
    }
    return socket;
}

oserr_t
NetInetSetHooks(
    _In_ NetInet_t*            inet,
    _In_ const NetInetHooks_t* hooks)
{
    if (inet == NULL || hooks == NULL || hooks->Released == NULL) {
        return OS_EINVALPARAMS;
    }
    inet->Hooks = *hooks;
    inet->HooksSet = 1;
    return OS_EOK;
}

oserr_t
NetInetSocketOpen(
    _In_  NetInet_t*             inet,
    _In_  enum NetInetSocketKind kind,
    _In_  uint64_t               client,
    _In_  uint64_t               key,
    _In_  const NetInetPipe_t*   send,
    _In_  const NetInetPipe_t*   receive,
    _Out_ NetInetSocketRef_t*    refOut)
{
    FakeInetSocket_t* socket;
    uint64_t          generation;
    uint32_t          slot;

    if (inet == NULL || kind != NET_INET_SOCKET_DATAGRAM || send == NULL || receive == NULL || refOut == NULL) {
        return OS_EINVALPARAMS;
    }
    if (inet->OpenStatus != OS_EOK) {
        return inet->OpenStatus;
    }
    for (slot = 0; slot < FAKE_INET_SOCKETS; slot++) {
        if (inet->Sockets[slot].State == FAKE_INET_FREE) {
            break;
        }
    }
    if (slot == FAKE_INET_SOCKETS) {
        return OS_EBUSY;
    }

    socket = &inet->Sockets[slot];
    generation = socket->Generation;
    memset(socket, 0, sizeof(*socket));
    socket->Generation = generation + 1;
    socket->State = FAKE_INET_OPEN;
    socket->Kind = kind;
    socket->Client = client;
    socket->Key = key;
    socket->Send = *send;
    socket->Receive = *receive;
    socket->Local.sa_len = sizeof(struct sockaddr);
    socket->Local.sa_family = AF_INET;
    refOut->Slot = slot;
    refOut->Generation = socket->Generation;
    return OS_EOK;
}

oserr_t
NetInetSocketClose(
    _In_ NetInet_t*                inet,
    _In_ const NetInetSocketRef_t* ref)
{
    FakeInetSocket_t* socket = __Resolve(inet, ref);

    if (socket == NULL || socket->State != FAKE_INET_OPEN) {
        return OS_ENOENT;
    }
    socket->CloseCalls++;
    if (inet->CloseStatus != OS_EOK) {
        return inet->CloseStatus;
    }

    // A close drops the waiting request and its result.
    socket->State = FAKE_INET_CLOSED;
    socket->Waiting = 0;
    socket->ResultReady = 0;
    return OS_EOK;
}

static oserr_t
__Submit(
    _In_ NetInet_t*                inet,
    _In_ const NetInetSocketRef_t* ref,
    _In_ uint64_t                  requestId,
    _In_ const struct sockaddr*    address,
    _In_ socklen_t                 length)
{
    FakeInetSocket_t* socket = __Resolve(inet, ref);

    if (address == NULL) {
        return OS_EINVALPARAMS;
    }
    if (socket == NULL) {
        return OS_ENOENT;
    }
    if (socket->State != FAKE_INET_OPEN) {
        return OS_ENOTCONNECTED;
    }
    if (inet->SubmitStatus != OS_EOK) {
        return inet->SubmitStatus;
    }
    if (socket->Waiting || socket->ResultReady) {
        return OS_EBUSY;
    }
    socket->Waiting = 1;
    socket->RequestId = requestId;
    memcpy(&socket->LastAddress, address, length < sizeof(struct sockaddr) ? length : sizeof(struct sockaddr));
    return OS_EOK;
}

oserr_t
NetInetSocketBind(
    _In_ NetInet_t*                inet,
    _In_ const NetInetSocketRef_t* ref,
    _In_ uint64_t                  requestId,
    _In_ const struct sockaddr*    address,
    _In_ socklen_t                 length)
{
    return __Submit(inet, ref, requestId, address, length);
}

oserr_t
NetInetSocketConnect(
    _In_ NetInet_t*                inet,
    _In_ const NetInetSocketRef_t* ref,
    _In_ uint64_t                  requestId,
    _In_ const struct sockaddr*    address,
    _In_ socklen_t                 length)
{
    return __Submit(inet, ref, requestId, address, length);
}

oserr_t
NetInetSocketTakeResult(
    _In_  NetInet_t*                inet,
    _In_  const NetInetSocketRef_t* ref,
    _Out_ uint64_t*                 requestIdOut,
    _Out_ oserr_t*                  statusOut)
{
    FakeInetSocket_t* socket = __Resolve(inet, ref);

    if (requestIdOut == NULL || statusOut == NULL) {
        return OS_EINVALPARAMS;
    }
    if (socket == NULL || !socket->ResultReady) {
        return OS_ENOENT;
    }
    *requestIdOut = socket->RequestId;
    *statusOut = socket->ResultStatus;
    socket->ResultReady = 0;
    return OS_EOK;
}

oserr_t
NetInetSocketSendReady(
    _In_ NetInet_t*                inet,
    _In_ const NetInetSocketRef_t* ref)
{
    FakeInetSocket_t* socket = __Resolve(inet, ref);

    if (socket == NULL) {
        return OS_ENOENT;
    }
    socket->SendReadyCalls++;
    return OS_EOK;
}

oserr_t
NetInetSocketGetAddress(
    _In_  NetInet_t*                inet,
    _In_  const NetInetSocketRef_t* ref,
    _In_  enum NetInetAddressKind   kind,
    _Out_ struct sockaddr*          addressOut)
{
    FakeInetSocket_t* socket = __Resolve(inet, ref);

    if (addressOut == NULL) {
        return OS_EINVALPARAMS;
    }
    if (socket == NULL) {
        return OS_ENOENT;
    }
    if (kind == NET_INET_ADDRESS_PEER) {
        if (!socket->HasPeer) {
            return OS_ENOTCONNECTED;
        }
        *addressOut = socket->Peer;
        return OS_EOK;
    }
    *addressOut = socket->Local;
    return OS_EOK;
}

oserr_t
NetInetSocketTakeError(
    _In_  NetInet_t*                inet,
    _In_  const NetInetSocketRef_t* ref,
    _Out_ oserr_t*                  errorOut)
{
    FakeInetSocket_t* socket = __Resolve(inet, ref);

    if (errorOut == NULL) {
        return OS_EINVALPARAMS;
    }
    if (socket == NULL) {
        return OS_ENOENT;
    }
    *errorOut = socket->LastError;
    socket->LastError = OS_EOK;
    return OS_EOK;
}

oserr_t
NetInetSocketSetBroadcast(
    _In_ NetInet_t*                inet,
    _In_ const NetInetSocketRef_t* ref,
    _In_ enum NetInetBroadcast     broadcast)
{
    FakeInetSocket_t* socket = __Resolve(inet, ref);

    if (broadcast != NET_INET_BROADCAST_DENIED && broadcast != NET_INET_BROADCAST_ALLOWED) {
        return OS_EINVALPARAMS;
    }
    if (socket == NULL) {
        return OS_ENOENT;
    }
    socket->Broadcast = broadcast;
    socket->BroadcastCalls++;
    return OS_EOK;
}

oserr_t
NetInetSocketGetBroadcast(
    _In_  NetInet_t*                inet,
    _In_  const NetInetSocketRef_t* ref,
    _Out_ enum NetInetBroadcast*    broadcastOut)
{
    FakeInetSocket_t* socket = __Resolve(inet, ref);

    if (broadcastOut == NULL) {
        return OS_EINVALPARAMS;
    }
    if (socket == NULL) {
        return OS_ENOENT;
    }
    *broadcastOut = socket->Broadcast;
    return OS_EOK;
}

void
FakeInetFinish(
    _In_ NetInet_t*        inet,
    _In_ FakeInetSocket_t* socket,
    _In_ oserr_t           status)
{
    socket->Waiting = 0;
    socket->ResultReady = 1;
    socket->ResultStatus = status;
    inet->Hooks.Notify(inet->Hooks.Context, socket->Key, NET_INET_EVENT_RESULT);
}

void
FakeInetReceive(
    _In_ NetInet_t*        inet,
    _In_ FakeInetSocket_t* socket)
{
    inet->Hooks.Notify(inet->Hooks.Context, socket->Key, NET_INET_EVENT_RECEIVED);
}

void
FakeInetRelease(
    _In_ NetInet_t*        inet,
    _In_ FakeInetSocket_t* socket)
{
    uint64_t key = socket->Key;
    uint64_t generation = socket->Generation;

    memset(socket, 0, sizeof(*socket));
    socket->Generation = generation;
    inet->Hooks.Released(inet->Hooks.Context, key);
}
