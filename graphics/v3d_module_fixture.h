/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef __GRAPHICS_V3D_MODULE_FIXTURE_H__
#define __GRAPHICS_V3D_MODULE_FIXTURE_H__

/**
 * Fixture of the host tests of the V3D module (modules/graphics/v3d/module).
 * The module's platform.c, interrupt.c and service.c are built unchanged.
 * Below them run the real hardware library on the register model, the host
 * DMA model, the host SHM model and the stand-ins of v3d_module_host.h.
 * Above them run the real graphics core, the real V3D extension and the
 * real protocol layer, attached to a host Gracht server. The fixture plays
 * main.c: it fills the device record, runs the start, fires the interrupt
 * lines whose line the model raises, and calls the worker step with a clock
 * that moves 10 ms each time. It holds the module lock where main.c holds
 * it. It also plays the scheduler for the cleanup job of the session handles:
 * after each worker step it runs the job while its queue has a wakeup.
 */
#include "dma_host.h"
#include "handle_host_os.h"
#include "job_fixture.h"
#include "v3d_fixture.h"
#include "v3d_model.h"
#include "v3d_module_host.h"
#include <ctt_graphics_service_client.h>
#include <sys_process_service.h>
// The module's own header, from V3D_MODULE_DIR (see CMakeLists.txt).
#include <device.h>

// The clock of the fixture starts at 1 s.
#define V3D_MODULE_START_NS UINT64_C(1000000000)
// The deviced ID of the device, which the module also gives its graphics
// core. GraphicsTestOpenClient opens sessions on device 1. And the event
// descriptor the fixture gives.
#define V3D_MODULE_DEVICE_ID 1U
#define V3D_MODULE_EVENT     5

/** Whether the cleanup job of the session handles still runs. */
enum V3dModuleJobState {
    V3dModuleJobRunning,
    V3dModuleJobEnded
};

/**
 * The fixture.
 * Model: The register model.
 * Platform: The device as deviced would describe it.
 * Device: The module's device record.
 * Server, Listener, Name: The host Gracht server the service attaches to.
 * Lock: The module lock, g_lock of main.c.
 * Cleanup: Whether the cleanup job of the session handles has ended. Only
 *          meaningful while Device.CleanupJob names one.
 * Now: The clock, in nanoseconds.
 * Clients: Two clients of the core, opened by V3dModuleOpenClients.
 */
struct V3dModuleFixture {
    struct V3dModel           Model;
    PlatformDevice_t          Platform;
    struct V3dDevice          Device;
    gracht_server_t*          Server;
    int                       Listener;
    char                      Name[64];
    struct usched_mtx         Lock;
    enum V3dModuleJobState    Cleanup;
    uint64_t                  Now;
    struct GraphicsTestClient Clients[2];
};

/**
 * @brief Set up the model, the stand-ins and a device record with the
 *        compatible of the GPU, without starting anything. Starts a host
 *        Gracht server.
 * @param gpu The GPU the model is.
 */
void
V3dModulePrepare(
    _Out_   struct V3dModuleFixture* fixture,
    _In_    enum V3dModelGpu         gpu);

/**
 * A client of the module's graphics protocol over the host transport.
 * Client: The Gracht client. Endpoint: Its accepted connection on the server.
 * Session, Token: The session it opened, and the token of its handle, which
 *                 the test may import.
 */
struct V3dModulePeer {
    gracht_client_t*              Client;
    gracht_conn_t                 Endpoint;
    struct ctt_graphicssessionref Session;
    struct sys_grant_token        Token;
};

/** @brief Make a compatible list of one entry. */
void
V3dModuleSetCompatible(
    _InOut_ PlatformDevice_t* platform,
    _In_    const char*       compatible);

/**
 * @brief Do what main.c does when deviced hands over the device: choose the
 *        variant, run the start steps, and on success mark the device as
 *        bringing up.
 * @return The result of V3dPlatformStart, or OS_ENOTSUPPORTED when no variant
 *         was found.
 */
oserr_t
V3dModuleRegister(
    _InOut_ struct V3dModuleFixture* fixture);

/**
 * @brief One worker step: the model moves one tick, every line whose line the
 *        model raises is fired, the clock moves 10 ms, and V3dDeviceStep runs.
 */
void
V3dModuleStep(
    _InOut_ struct V3dModuleFixture* fixture);

/**
 * @brief Run the cleanup job of the session handles while its queue has a
 * wakeup, as the service's security group.
 */
void
V3dModuleRunCleanup(
    _InOut_ struct V3dModuleFixture* fixture);

/**
 * @brief Do what OnUnload does first: stop the handle service with the module
 * lock held, let the cleanup job end, and close the handle service. Does
 * nothing when no cleanup job was started.
 */
void
V3dModuleStopHandles(
    _InOut_ struct V3dModuleFixture* fixture);

/** @brief Run steps. */
void
V3dModuleSteps(
    _InOut_ struct V3dModuleFixture* fixture,
    _In_    uint32_t                 steps);

/** @brief Run steps until the device is Serving or Stopped, at most limit. */
void
V3dModuleStepsUntilSettled(
    _InOut_ struct V3dModuleFixture* fixture,
    _In_    uint32_t                 limit);

/** @brief Open two clients on the module's graphics core. */
void
V3dModuleOpenClients(
    _InOut_ struct V3dModuleFixture* fixture);

/**
 * @brief Connect a client to the attached service and open a session.
 *        Failures abort the test.
 */
void
V3dModuleConnect(
    _InOut_ struct V3dModuleFixture* fixture,
    _Out_   struct V3dModulePeer*    peer);

/**
 * @brief Let the server run one request of a peer, as a request job would,
 *        and wait for the reply. The request handler runs inside this call.
 */
void
V3dModuleExchange(
    _InOut_ struct V3dModuleFixture*       fixture,
    _In_    struct V3dModulePeer*          peer,
    _InOut_ struct gracht_message_context* call);

/**
 * @brief Do what OnUnload does: end the cleanup job of the session handles
 *        (V3dModuleStopHandles), stop the service, with worker steps between
 *        the tries, then undo the start steps. Then check that nothing is
 *        left: no block mapped, no line held, no DMA context, the device
 *        stopped in deviced, and no SHM storage. Stops the server.
 */
void
V3dModuleFinish(
    _InOut_ struct V3dModuleFixture* fixture);

#endif
