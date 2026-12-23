/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * A stand-in for the device manager for the driver search of Mesa for Vali.
 * See v3d_vali_deviced.h.
 */
#include "v3d_vali_deviced.h"
#include "transport.h"
#include <sys_device_service_server.h>
#include <aio.h>
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

// Largest message on the stand-in's connection, in bytes. Its events and
// requests are a few bytes each.
#define __MESSAGE_BYTES 4096

// Longest single wait of the search's receive, in milliseconds. The receive
// returns after a message, so this only bounds how late it sees one.
#define __RECEIVE_STEP_MS 5

// Pump steps the stand-in takes to see a connect or a disconnect, 10 ms each.
#define __CONNECTION_STEPS 1000

#define __NSEC_PER_MSEC UINT64_C(1000000)

struct V3DTestDeviced g_v3dTestDeviced;

/** The host's monotonic clock, which Mesa's timespec_get reads on Linux. */
static uint64_t
__Now(void)
{
    struct timespec now;

    assert(clock_gettime(CLOCK_MONOTONIC, &now) == 0);
    return (uint64_t)now.tv_sec * UINT64_C(1000000000) + (uint64_t)now.tv_nsec;
}

static void
__Connected(
    _In_ gracht_conn_t endpoint)
{
    g_v3dTestDeviced.Client = endpoint;
    g_v3dTestDeviced.ClientState = V3DTestDevicedClientConnected;
}

static void
__Disconnected(
    _In_ gracht_conn_t endpoint)
{
    assert(endpoint == g_v3dTestDeviced.Client);
    g_v3dTestDeviced.ClientState = V3DTestDevicedClientDisconnected;
}

/** Add an event to one of the stand-in's lists. Aborts when the list is full. */
static void
__AddEvent(
    _InOut_ struct V3DTestDevicedEvent* list,
    _InOut_ uint32_t*                   count,
    _In_    uuid_t                      device,
    _In_    uuid_t                      driver,
    _In_    uint16_t                    protocol)
{
    assert(*count < V3D_TEST_DEVICED_MAX_EVENTS);
    list[*count].Device = device;
    list[*count].Driver = driver;
    list[*count].Protocol = protocol;
    (*count)++;
}

void
V3DTestDevicedStart(
    _In_ const char* name)
{
    // Each start listens on a new name. A stopped server keeps its old one.
    static uint32_t starts;

    memset(&g_v3dTestDeviced, 0, sizeof(g_v3dTestDeviced));
    starts++;
    snprintf(g_v3dTestDeviced.Name, sizeof(g_v3dTestDeviced.Name), "vali-deviced-%s-%ld-%u",
        name, (long)getpid(), starts);
    g_v3dTestDeviced.Server = GraphicsHostListen(g_v3dTestDeviced.Name, __Connected, __Disconnected,
        &g_v3dTestDeviced.Listener);
    assert(gracht_server_register_protocol(g_v3dTestDeviced.Server, &sys_device_server_protocol) == 0);
}

void
V3DTestDevicedStop(void)
{
    gracht_server_request_shutdown(g_v3dTestDeviced.Server);
    (void)gracht_server_handle_event(g_v3dTestDeviced.Server, g_v3dTestDeviced.Listener, 0);
    memset(&g_v3dTestDeviced, 0, sizeof(g_v3dTestDeviced));
}

uint32_t
V3DTestDevicedPump(
    _In_ gracht_client_t* client,
    _In_ int              timeoutMs)
{
    gracht_aio_event_t events[8];
    uint32_t           handled = 0;
    int                count;
    int                i;

    count = epoll_wait(gracht_server_get_aio_handle(g_v3dTestDeviced.Server), events, 8, timeoutMs);
    assert(count >= 0 || errno == EINTR);
    for (i = 0; i < count; i++) {
        assert(gracht_server_handle_event(g_v3dTestDeviced.Server, events[i].data.fd, events[i].events) == 0);
    }

    // Without GRACHT_MESSAGE_BLOCK this returns -1 once nothing is left, and
    // also for an event the client dropped. The next pump reads on.
    if (client != NULL) {
        while (gracht_client_wait_message(client, NULL, 0) == 0) {
            handled++;
        }
    }
    return handled;
}

gracht_client_t*
V3DTestDevicedConnect(
    _In_ void* context)
{
    gracht_client_t* client;
    uint32_t         i;

    g_v3dTestDeviced.ClientState = V3DTestDevicedClientNone;
    client = GraphicsHostConnectContext(g_v3dTestDeviced.Name, __MESSAGE_BYTES, context);
    for (i = 0; i < __CONNECTION_STEPS && g_v3dTestDeviced.ClientState != V3DTestDevicedClientConnected; i++) {
        (void)V3DTestDevicedPump(NULL, 10);
    }
    assert(g_v3dTestDeviced.ClientState == V3DTestDevicedClientConnected);
    return client;
}

void
V3DTestDevicedDisconnect(
    _In_ gracht_client_t* client)
{
    uint32_t i;

    gracht_client_shutdown(client);
    for (i = 0; i < __CONNECTION_STEPS && g_v3dTestDeviced.ClientState != V3DTestDevicedClientDisconnected; i++) {
        (void)V3DTestDevicedPump(NULL, 10);
    }
    assert(g_v3dTestDeviced.ClientState == V3DTestDevicedClientDisconnected);
}

void
V3DTestDevicedAddDevice(
    _In_ uuid_t   device,
    _In_ uuid_t   driver,
    _In_ uint16_t protocol)
{
    __AddEvent(g_v3dTestDeviced.Devices, &g_v3dTestDeviced.DeviceCount, device, driver, protocol);
}

void
V3DTestDevicedAddEarlyBroadcast(
    _In_ uuid_t   device,
    _In_ uuid_t   driver,
    _In_ uint16_t protocol)
{
    __AddEvent(g_v3dTestDeviced.EarlyBroadcasts, &g_v3dTestDeviced.EarlyBroadcastCount, device, driver, protocol);
}

void
V3DTestDevicedAddLateBroadcast(
    _In_ uuid_t   device,
    _In_ uuid_t   driver,
    _In_ uint16_t protocol,
    _In_ uint32_t afterMs)
{
    __AddEvent(g_v3dTestDeviced.LateBroadcasts, &g_v3dTestDeviced.LateBroadcastCount, device, driver, protocol);
    g_v3dTestDeviced.LateAfterMs = afterMs;
}

void
V3DTestDevicedBroadcast(
    _In_ uuid_t   device,
    _In_ uuid_t   driver,
    _In_ uint16_t protocol)
{
    assert(sys_device_event_protocol_device_all(g_v3dTestDeviced.Server, device, driver, protocol) == 0);
}

void
V3DTestDevicedSendToClient(
    _In_ uuid_t   device,
    _In_ uuid_t   driver,
    _In_ uint16_t protocol)
{
    assert(g_v3dTestDeviced.ClientState == V3DTestDevicedClientConnected);
    assert(sys_device_event_protocol_device_single(g_v3dTestDeviced.Server, g_v3dTestDeviced.Client,
        device, driver, protocol) == 0);
}

/** Broadcast every event of a list, in order. */
static void
__BroadcastList(
    _In_ const struct V3DTestDevicedEvent* list,
    _In_ uint32_t                          count)
{
    uint32_t i;

    for (i = 0; i < count; i++) {
        V3DTestDevicedBroadcast(list[i].Device, list[i].Driver, list[i].Protocol);
    }
}

/////////////////////////////////////////////////////////////////////////////
// The search functions for the host.

static int
__Prepare(
    _In_    void*               data,
    _InOut_ union vali_message* message)
{
    struct V3DTestDeviced* deviced = data;

    // The socket link needs no address: the client has one connection.
    (void)message;
    deviced->Prepares++;
    if (deviced->FailPrepares > 0) {
        deviced->FailPrepares--;
        errno = ECONNRESET;
        return -1;
    }
    return 0;
}

static int
__Receive(
    _In_ void*            data,
    _In_ gracht_client_t* client,
    _In_ uint64_t         deadline)
{
    struct V3DTestDeviced* deviced = data;
    uint64_t               now;
    uint64_t               remainingMs;
    int                    waitMs;

    deviced->Receives++;
    if (deviced->FailReceives > 0) {
        deviced->FailReceives--;
        errno = ECONNRESET;
        return -1;
    }

    for (;;) {
        deviced->ReceiveSteps++;
        if (deviced->LateBroadcastCount > 0 && deviced->Questions > 0 &&
            __Now() >= deviced->QuestionTime + (uint64_t)deviced->LateAfterMs * __NSEC_PER_MSEC) {
            __BroadcastList(deviced->LateBroadcasts, deviced->LateBroadcastCount);
            deviced->LateBroadcastCount = 0;
        }

        now = __Now();
        waitMs = 0;
        if (now < deadline) {
            // Round up, so the wait does not end before the deadline.
            remainingMs = (deadline - now + __NSEC_PER_MSEC - 1) / __NSEC_PER_MSEC;
            waitMs = remainingMs < __RECEIVE_STEP_MS ? (int)remainingMs : __RECEIVE_STEP_MS;
        }
        if (V3DTestDevicedPump(client, waitMs) > 0 || __Now() >= deadline) {
            return 0;
        }
    }
}

const struct vali_driver_search_ops V3DTestDevicedOps = {
    .prepare = __Prepare,
    .receive = __Receive
};

/////////////////////////////////////////////////////////////////////////////
// The sys_device contract. Gracht's server handles subscribe and
// unsubscribe. Of the rest, the search only calls get_devices_by_protocol.

/** A call the search never makes. */
static void
__Unexpected(
    _In_ const char* name)
{
    fprintf(stderr, "deviced stand-in: unexpected call %s\n", name);
    abort();
}

void
sys_device_get_devices_by_protocol_invocation(
    _In_ struct gracht_message* message,
    _In_ const uint16_t         protocolId)
{
    uint32_t i;

    g_v3dTestDeviced.Questions++;
    g_v3dTestDeviced.LastProtocol = protocolId;
    g_v3dTestDeviced.QuestionTime = __Now();
    __BroadcastList(g_v3dTestDeviced.EarlyBroadcasts, g_v3dTestDeviced.EarlyBroadcastCount);

    // As deviced: one event to the asking client for each known device of
    // the protocol, in order.
    for (i = 0; i < g_v3dTestDeviced.DeviceCount; i++) {
        const struct V3DTestDevicedEvent* device = &g_v3dTestDeviced.Devices[i];

        if (device->Protocol != protocolId) {
            continue;
        }
        assert(sys_device_event_protocol_device_single(g_v3dTestDeviced.Server, message->client,
            device->Device, device->Driver, device->Protocol) == 0);
    }
}

void
sys_device_notify_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           driverId,
    _In_ const uuid_t           driverHandle)
{
    (void)message;
    (void)driverId;
    (void)driverHandle;
    __Unexpected("notify");
}

void
sys_device_register_invocation(
    _In_ struct gracht_message*   message,
    _In_ const struct sys_device* device,
    _In_ const unsigned int       flags)
{
    (void)message;
    (void)device;
    (void)flags;
    __Unexpected("register");
}

void
sys_device_unregister_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const unsigned int     flags)
{
    (void)message;
    (void)deviceId;
    (void)flags;
    __Unexpected("unregister");
}

void
sys_device_ioctl_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const unsigned int     request,
    _In_ const uint8_t*         out,
    _In_ const uint32_t         out_count)
{
    (void)message;
    (void)deviceId;
    (void)request;
    (void)out;
    (void)out_count;
    __Unexpected("ioctl");
}

void
sys_device_ioctlex_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const int              direction,
    _In_ const unsigned int     command,
    _In_ const size_t           value,
    _In_ const unsigned int     width)
{
    (void)message;
    (void)deviceId;
    (void)direction;
    (void)command;
    (void)value;
    (void)width;
    __Unexpected("ioctlex");
}

void
sys_device_dma_bind_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const uint64_t         requestId)
{
    (void)message;
    (void)deviceId;
    (void)requestId;
    __Unexpected("dma_bind");
}

void
sys_device_shutdown_invocation(
    _In_ struct gracht_message* message,
    _In_ const unsigned int     kind)
{
    (void)message;
    (void)kind;
    __Unexpected("shutdown");
}
