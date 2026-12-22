/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef __GRAPHICS_V3D_VALI_DEVICED_H__
#define __GRAPHICS_V3D_VALI_DEVICED_H__

/**
 * A stand-in for the device manager (deviced) for the driver search of Mesa
 * for Vali (librt/mesa/src/vali/vali_driver_search.c), which the V3D device
 * layer and the display client share.
 *
 * It serves the real sys_device contract (protocols/device.gr) through the
 * generated server bindings, on a Linux abstract socket of the host
 * transport. Of that contract it serves what the search uses:
 * - Subscribe and unsubscribe. Gracht's server handles both itself. A stream
 *   connection starts subscribed to every protocol.
 * - get_devices_by_protocol. It answers the way deviced does
 *   (services/deviced/core/devices.c, DmHandleGetDevicesByProtocol): one
 *   protocol_device event to the asking client for each known device of the
 *   protocol, and nothing else. There is no "end of list" event.
 * Every other call of the contract aborts the test.
 *
 * A test can also make it broadcast protocol_device events to its
 * subscribers, as deviced does when a driver announces a protocol: before
 * the answer to a question, or while the search waits.
 *
 * Everything runs on the test's thread. The stand-in handles its messages
 * only while the search receives (see V3DTestDevicedOps) or the test pumps it.
 */
#include <os/osdefs.h>
#include <gracht/client.h>
#include <gracht/server.h>
#include <vali_driver_search.h>

// Events the stand-in can hold in each of its lists.
#define V3D_TEST_DEVICED_MAX_EVENTS 4U

/** One protocol_device event: a device, the IPC handle of its driver and a protocol. */
struct V3DTestDevicedEvent {
    uuid_t   Device;
    uuid_t   Driver;
    uint16_t Protocol;
};

/** Where the client of the stand-in stands. */
enum V3DTestDevicedClientState {
    V3DTestDevicedClientNone,
    V3DTestDevicedClientConnected,
    V3DTestDevicedClientDisconnected
};

/**
 * The stand-in and its controls.
 * Server, Listener, Name: Its server, the listening descriptor and the socket name.
 * Client, ClientState: The server side of the one client connection.
 * Devices: What it knows. A question for a protocol is answered with these,
 *          in order, for the devices of that protocol.
 * EarlyBroadcasts: Broadcast to subscribers when a question arrives, before
 *          the answer.
 * LateBroadcasts, LateAfterMs: Broadcast while the search receives, once
 *          LateAfterMs milliseconds have passed since the last question. Sent once.
 * QuestionTime: Host monotonic time of the last question, in nanoseconds.
 * Questions, LastProtocol: get_devices_by_protocol calls and the last protocol asked for.
 * Prepares: Messages the search prepared. FailPrepares: Fail the next
 *          FailPrepares prepares with ECONNRESET.
 * Receives, ReceiveSteps: Receive calls of the search, and the steps they
 *          waited in. FailReceives: Fail the next FailReceives receives with
 *          ECONNRESET.
 */
struct V3DTestDeviced {
    gracht_server_t*                 Server;
    int                              Listener;
    char                             Name[80];
    gracht_conn_t                    Client;
    enum V3DTestDevicedClientState   ClientState;
    struct V3DTestDevicedEvent       Devices[V3D_TEST_DEVICED_MAX_EVENTS];
    uint32_t                         DeviceCount;
    struct V3DTestDevicedEvent       EarlyBroadcasts[V3D_TEST_DEVICED_MAX_EVENTS];
    uint32_t                         EarlyBroadcastCount;
    struct V3DTestDevicedEvent       LateBroadcasts[V3D_TEST_DEVICED_MAX_EVENTS];
    uint32_t                         LateBroadcastCount;
    uint32_t                         LateAfterMs;
    uint32_t                         Questions;
    uint16_t                         LastProtocol;
    uint64_t                         QuestionTime;
    uint32_t                         Prepares;
    uint32_t                         FailPrepares;
    uint32_t                         Receives;
    uint32_t                         ReceiveSteps;
    uint32_t                         FailReceives;
};

extern struct V3DTestDeviced g_v3dTestDeviced;

/**
 * The search functions for the host: prepare counts the message and can
 * fail it, receive runs the stand-in's server and handles what arrived on
 * the client, until a message was handled or the deadline passed.
 */
extern const struct vali_driver_search_ops V3DTestDevicedOps;

/**
 * @brief Listen on a new socket name. Failures abort the test.
 * @param name Part of the socket name, unique per test program.
 */
void
V3DTestDevicedStart(
    _In_ const char* name);

/** @brief Close the server and clear the stand-in. */
void
V3DTestDevicedStop(void);

/**
 * @brief Connect a client whose event handlers get context, and wait until
 *        the stand-in has accepted it. Failures abort the test.
 */
gracht_client_t*
V3DTestDevicedConnect(
    _In_ void* context);

/** @brief Shut a client down and wait until the stand-in has seen it go. */
void
V3DTestDevicedDisconnect(
    _In_ gracht_client_t* client);

/** @brief Add a device the stand-in knows. Failures abort the test. */
void
V3DTestDevicedAddDevice(
    _In_ uuid_t   device,
    _In_ uuid_t   driver,
    _In_ uint16_t protocol);

/** @brief Add an event to broadcast before the answer to a question. */
void
V3DTestDevicedAddEarlyBroadcast(
    _In_ uuid_t   device,
    _In_ uuid_t   driver,
    _In_ uint16_t protocol);

/**
 * @brief Add an event to broadcast while the search waits, afterMs
 *        milliseconds after the question. All late events share one time.
 */
void
V3DTestDevicedAddLateBroadcast(
    _In_ uuid_t   device,
    _In_ uuid_t   driver,
    _In_ uint16_t protocol,
    _In_ uint32_t afterMs);

/** @brief Broadcast one event to every subscriber now. */
void
V3DTestDevicedBroadcast(
    _In_ uuid_t   device,
    _In_ uuid_t   driver,
    _In_ uint16_t protocol);

/** @brief Send one event to the client now, whatever it subscribed to. */
void
V3DTestDevicedSendToClient(
    _In_ uuid_t   device,
    _In_ uuid_t   driver,
    _In_ uint16_t protocol);

/**
 * @brief Let the stand-in handle what arrived, then let the client handle
 *        what arrived, for about timeoutMs.
 * @return The number of messages the client handled.
 */
uint32_t
V3DTestDevicedPump(
    _In_ gracht_client_t* client,
    _In_ int              timeoutMs);

#endif
