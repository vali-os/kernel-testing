/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#include "v3d_module_fixture.h"
#include "shm_host.h"
#include "transport.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

// One timer period of the module.
#define __STEP_NS V3D_TIMER_PERIOD_NS
// Steps unload waits for jobs, as main.c does (__UNLOAD_STEPS).
#define __UNLOAD_STEPS 500U

static uint32_t      g_servers;
static gracht_conn_t g_accepted;

static void
__Connected(
    _In_    gracht_conn_t endpoint)
{
    g_accepted = endpoint;
}

static void
__Disconnected(
    _In_    gracht_conn_t endpoint)
{
    // The module sets no callback, and the Vali link gives no notice of a
    // client that is gone. Only a session handle may end its session.
    (void)endpoint;
}

void
V3dModuleSetCompatible(
    _InOut_ PlatformDevice_t* platform,
    _In_    const char*       compatible)
{
    size_t length = strlen(compatible) + 1;

    memset(platform->Compatibles, 0, sizeof(platform->Compatibles));
    memcpy(platform->Compatibles, compatible, length);
    platform->CompatibleLength = (uint32_t)length;
}

void
V3dModulePrepare(
    _Out_   struct V3dModuleFixture* fixture,
    _In_    enum V3dModelGpu         gpu)
{
    memset(fixture, 0, sizeof(*fixture));
    GraphicsShmHostReset();
    fixture->Model.Gpu = gpu;
    V3dModelInit(&fixture->Model);
    V3dModuleHostReset(&fixture->Model);
    fixture->Now = V3D_MODULE_START_NS;

    // The platform device as deviced publishes the V3D node of each board.
    fixture->Platform.Base.Id = V3D_MODULE_DEVICE_ID;
    fixture->Platform.Base.Kind = DeviceDescriptionPlatform;
    fixture->Platform.Base.Length = sizeof(PlatformDevice_t);
    fixture->Platform.Version = PLATFORM_DEVICE_VERSION;
    V3dModuleSetCompatible(&fixture->Platform, gpu == V3dModelV71 ? "brcm,2712-v3d" : "brcm,2711-v3d");
    fixture->Platform.RegisterCount = gpu == V3dModelV71 ? 3 : 2;
    fixture->Platform.InterruptCount = gpu == V3dModelV71 ? 2 : 1;

    snprintf(fixture->Name, sizeof(fixture->Name), "vali-graphics-v3d-module-%ld-%u", (long)getpid(),
        g_servers++);
    fixture->Server = GraphicsHostListen(fixture->Name, __Connected, __Disconnected, &fixture->Listener);

    fixture->Device.Platform = &fixture->Platform;
    fixture->Device.EventDescriptor = V3D_MODULE_EVENT;
    fixture->Device.Server = fixture->Server;
    fixture->Device.Authenticate = GraphicsHostAuthenticate;
    usched_mtx_init(&fixture->Lock, USCHED_MUTEX_PLAIN);
    fixture->Device.ModuleLock = &fixture->Lock;
}

oserr_t
V3dModuleRegister(
    _InOut_ struct V3dModuleFixture* fixture)
{
    oserr_t status;

    fixture->Device.Variant = V3dPlatformFindVariant(&fixture->Platform);
    if (fixture->Device.Variant == NULL) {
        return OS_ENOTSUPPORTED;
    }
    fixture->Device.Stage = V3dDeviceStopped;
    status = V3dPlatformStart(&fixture->Device, fixture->Now);
    if (status == OS_EOK) {
        fixture->Device.Stage = V3dDeviceBringingUp;
    }
    return status;
}

void
V3dModuleStep(
    _InOut_ struct V3dModuleFixture* fixture)
{
    uint32_t line;

    // The kernel runs the handler of a line while the line is raised. Both
    // lines of V3D 7.1 have the same handler, so the first one takes what
    // is raised.
    V3dModelTick(&fixture->Model);
    for (line = 0; line < V3D_HOST_LINES; line++) {
        if (g_v3dModuleHost.Lines[line].State == V3dHostLineEnabled && V3dModelLineRaised(&fixture->Model)) {
            assert(V3dModuleHostFire(line) == IRQSTATUS_HANDLED);
        }
    }
    fixture->Now += __STEP_NS;
    usched_mtx_lock(&fixture->Lock);
    V3dDeviceStep(&fixture->Device, fixture->Now);
    usched_mtx_unlock(&fixture->Lock);
    V3dModuleRunCleanup(fixture);
}

void
V3dModuleRunCleanup(
    _InOut_ struct V3dModuleFixture* fixture)
{
    uuid_t previous;

    if (fixture->Device.CleanupJob == UUID_INVALID || fixture->Cleanup == V3dModuleJobEnded) {
        return;
    }
    previous = GraphicsShmHostSwitchGroup(GRAPHICS_SHM_HOST_SERVICE_GROUP);
    GraphicsHandleHostEnterJob();
    while (GraphicsHandleHostPosted() && fixture->Cleanup == V3dModuleJobRunning) {
        if (!SessionHandleServiceNext(&fixture->Device.SessionHandles)) {
            fixture->Cleanup = V3dModuleJobEnded;
        }
    }
    GraphicsHandleHostLeaveJob();
    GraphicsShmHostSwitchGroup(previous);
}

void
V3dModuleStopHandles(
    _InOut_ struct V3dModuleFixture* fixture)
{
    struct SessionHandleService* handles = &fixture->Device.SessionHandles;

    if (fixture->Device.CleanupJob != UUID_INVALID) {
        usched_mtx_lock(&fixture->Lock);
        SessionHandleServiceStop(handles);
        usched_mtx_unlock(&fixture->Lock);

        // The join of main.c returns once the job has ended. It may have
        // ended before, when the start of the graphics service failed.
        if (fixture->Cleanup == V3dModuleJobRunning) {
            GraphicsHandleHostEnterJob();
            SessionHandleCleanupJob(handles, NULL);
            GraphicsHandleHostLeaveJob();
            fixture->Cleanup = V3dModuleJobEnded;
        }
        fixture->Device.CleanupJob = UUID_INVALID;
    }
    SessionHandleServiceClose(handles);
}

void
V3dModuleSteps(
    _InOut_ struct V3dModuleFixture* fixture,
    _In_    uint32_t                 steps)
{
    uint32_t i;

    for (i = 0; i < steps; i++) {
        V3dModuleStep(fixture);
    }
}

void
V3dModuleStepsUntilSettled(
    _InOut_ struct V3dModuleFixture* fixture,
    _In_    uint32_t                 limit)
{
    uint32_t i;

    for (i = 0; i < limit && fixture->Device.Stage == V3dDeviceBringingUp; i++) {
        V3dModuleStep(fixture);
    }
    assert(fixture->Device.Stage == V3dDeviceServing || fixture->Device.Stage == V3dDeviceStopped);
}

void
V3dModuleOpenClients(
    _InOut_ struct V3dModuleFixture* fixture)
{
    assert(fixture->Device.Stage == V3dDeviceServing);
    GraphicsTestOpenClient(fixture->Device.Graphics, 1, &fixture->Clients[0]);
    GraphicsTestOpenClient(fixture->Device.Graphics, 2, &fixture->Clients[1]);
}

void
V3dModuleConnect(
    _InOut_ struct V3dModuleFixture* fixture,
    _Out_   struct V3dModulePeer*    peer)
{
    struct gracht_message_context call = { 0 };
    oserr_t                       status;

    peer->Client = GraphicsHostConnect(fixture->Name);
    assert(gracht_server_handle_event(fixture->Server, fixture->Listener, 0) == 0);
    peer->Endpoint = g_accepted;
    assert(ctt_graphics_open(peer->Client, &call, V3D_MODULE_DEVICE_ID, GRAPHICS_COMMON_VERSION, 0) == 0);
    V3dModuleExchange(fixture, peer, &call);
    assert(ctt_graphics_open_result(peer->Client, &call, &status, &peer->Session, &peer->Token) == 0);
    assert(status == OS_EOK);
}

void
V3dModuleExchange(
    _InOut_ struct V3dModuleFixture*       fixture,
    _In_    struct V3dModulePeer*          peer,
    _InOut_ struct gracht_message_context* call)
{
    assert(gracht_server_handle_event(fixture->Server, peer->Endpoint, 0) == 0);
    assert(gracht_client_await(peer->Client, call, GRACHT_AWAIT_ALL) == 0);
}

void
V3dModuleFinish(
    _InOut_ struct V3dModuleFixture* fixture)
{
    struct V3dDevice* device = &fixture->Device;
    oserr_t           status;
    uint32_t          i;

    V3dModuleStopHandles(fixture);
    for (i = 0; (status = V3dServiceStop(device)) == OS_EBUSY; i++) {
        assert(i < __UNLOAD_STEPS);
        V3dModuleStep(fixture);
    }
    assert(status == OS_EOK);
    assert(device->ServiceStep == V3dServiceNone && device->Graphics == NULL && device->Extension == NULL);
    assert(V3dPlatformStop(device) == OS_EOK);
    assert(device->StartStep == V3dStartNone && device->Backend == NULL && device->Dma == NULL);

    // Nothing is left in the stand-ins of deviced and the kernel.
    for (i = 0; i < V3dModelBlockCount; i++) {
        assert(!g_v3dModuleHost.Mapped[i]);
    }
    for (i = 0; i < V3D_HOST_LINES; i++) {
        assert(!V3dModuleHostLineHeld(i));
    }
    assert(g_v3dModuleHost.Dma == NULL && g_v3dModuleHost.Stage == V3dHostStopped);
    assert(g_graphicsShmHost.LiveBuffers == 0 && g_graphicsShmHost.LiveStorage == 0);

    gracht_server_request_shutdown(fixture->Server);
    (void)gracht_server_handle_event(fixture->Server, fixture->Listener, 0);
    GraphicsShmHostReset();
}
