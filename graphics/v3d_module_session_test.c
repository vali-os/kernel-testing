/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * The session handles of the V3D module (session_handle.c, service.c and
 * modules/graphics/session-handle, all built unchanged): the handle service
 * starts before the graphics service and undoes a failed start, a client
 * that is gone loses its session through the cleanup job, also while its job
 * runs, and the unload ends the job before the service. The kernel is the
 * model of handle_host.h. The fixture runs the cleanup job after each worker
 * step and does the steps of OnUnload (v3d_module_fixture.h). main.c itself
 * is not built here. testing/graphics/bcm-display/session_handle_test.c holds
 * the rules of the cleanup job in detail.
 */
#include "v3d_module_fixture.h"
#include "shm_host.h"
#include "transport.h"
#include <os/convert/grants.h>
#include <os/handle.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

// Worker steps a bring-up may take, and a slow job may run.
#define TEST_SETTLE_STEPS 128U
#define TEST_JOB_STEPS    64U

static void
__Serve(
    _Out_   struct V3dModuleFixture* fixture)
{
    V3dModulePrepare(fixture, V3dModelV42);
    assert(V3dModuleRegister(fixture) == OS_EOK);
    V3dModuleStepsUntilSettled(fixture, TEST_SETTLE_STEPS);
    assert(fixture->Device.Stage == V3dDeviceServing);
}

/** Whether the service still knows the session of a peer. */
static oserr_t
__Query(
    _InOut_ struct V3dModuleFixture* fixture,
    _In_    struct V3dModulePeer*    peer)
{
    struct gracht_message_context  call = { 0 };
    struct ctt_graphicssessioninfo info;
    oserr_t                        status;

    assert(ctt_graphics_query_session(peer->Client, &call, &peer->Session) == 0);
    V3dModuleExchange(fixture, peer, &call);
    assert(ctt_graphics_query_session_result(peer->Client, &call, &status, &info) == 0);
    return status;
}

/** Imports a peer's session handle as the client's process. */
static OSHandle_t
__Import(
    _In_    const struct V3dModulePeer* peer)
{
    GrantToken_t token;
    OSHandle_t   handle;
    uuid_t       previous;

    assert(__FromSysGrantToken(&peer->Token, &token) == OS_EOK);
    previous = GraphicsShmHostSwitchGroup((uuid_t)getpid());
    assert(OSHandleImport(&token, &handle) == OS_EOK);
    GraphicsShmHostSwitchGroup(previous);
    return handle;
}

/** The kernel closes the handles of a client whose process ended. */
static void
__EndClient(
    _InOut_ OSHandle_t* handle)
{
    uuid_t previous = GraphicsShmHostSwitchGroup((uuid_t)getpid());

    assert(OSHandleRelease(handle) == OS_EOK);
    GraphicsShmHostSwitchGroup(previous);
}

/**
 * The handle service runs once the device serves, with the module's lock. A
 * bring-up that fails never starts it.
 */
static void
__Start(void)
{
    struct V3dModuleFixture fixture;

    V3dModulePrepare(&fixture, V3dModelV42);
    assert(V3dModuleRegister(&fixture) == OS_EOK);
    assert(fixture.Device.SessionHandles.State == SessionHandleServiceNone);
    assert(g_graphicsHandleHostOs.Queue == GraphicsHandleHostObjectNone);
    V3dModuleStepsUntilSettled(&fixture, TEST_SETTLE_STEPS);
    assert(fixture.Device.Stage == V3dDeviceServing);
    assert(fixture.Device.SessionHandles.State == SessionHandleServiceRunning);
    assert(fixture.Device.SessionHandles.Config.Lock == &fixture.Lock);
    assert(g_graphicsHandleHostOs.Queue == GraphicsHandleHostObjectLive);
    assert(g_graphicsHandleHostOs.Registration == GraphicsHandleHostObjectLive);
    assert(g_graphicsHandleHostOs.Jobs == 1 && fixture.Device.CleanupJob != UUID_INVALID);
    V3dModuleFinish(&fixture);

    V3dModulePrepare(&fixture, V3dModelV42);
    fixture.Model.MmuStuck = true;
    assert(V3dModuleRegister(&fixture) == OS_EOK);
    V3dModuleStepsUntilSettled(&fixture, TEST_SETTLE_STEPS);
    assert(fixture.Device.Stage == V3dDeviceStopped);
    assert(fixture.Device.SessionHandles.State == SessionHandleServiceNone);
    assert(g_graphicsHandleHostOs.Queue == GraphicsHandleHostObjectNone);
    assert(fixture.Device.CleanupJob == UUID_INVALID);
    V3dModuleFinish(&fixture);
}

/** The steps of the handle service whose failure the test asks for. */
enum __StartFault {
    __FaultQueue,
    __FaultRegister,
    __FaultJob,
    __FaultCount
};

/**
 * A handle service that cannot start stops the device, as every open would
 * fail. No graphics core is made, and nothing of either is left.
 */
static void
__StartFails(void)
{
    struct V3dModuleFixture fixture;
    uint32_t                fault;

    for (fault = 0; fault < __FaultCount; fault++) {
        V3dModulePrepare(&fixture, V3dModelV42);
        assert(V3dModuleRegister(&fixture) == OS_EOK);
        if (fault == __FaultQueue) {
            g_graphicsHandleHostOs.FailQueue = OS_EOOM;
        } else if (fault == __FaultRegister) {
            g_graphicsHandleHostOs.FailRegister = OS_EPERMISSIONS;
        } else {
            g_graphicsHandleHostOs.FailJob = true;
        }
        V3dModuleStepsUntilSettled(&fixture, TEST_SETTLE_STEPS);
        assert(fixture.Device.Stage == V3dDeviceStopped);
        assert(fixture.Device.ServiceStep == V3dServiceNone && fixture.Device.Graphics == NULL);
        assert(fixture.Device.StartStep == V3dStartNone);
        assert(fixture.Device.SessionHandles.State == SessionHandleServiceNone);
        assert(fixture.Device.CleanupJob == UUID_INVALID);
        assert(g_graphicsHandleHostOs.Queue != GraphicsHandleHostObjectLive);
        assert(g_graphicsHandleHostOs.Registration != GraphicsHandleHostObjectLive);
        V3dModuleFinish(&fixture);
    }
}

/**
 * The graphics service fails to start after the handle service did: the
 * cleanup job is told to end, and the unload joins it and closes the handle
 * service.
 */
static void
__ServiceStartFails(void)
{
    struct V3dModuleFixture  fixture;
    struct GraphicsService*  other;
    struct GraphicsV3dDouble device = { .Gpu = GraphicsV3dDoubleV42 };

    V3dModulePrepare(&fixture, V3dModelV42);
    GraphicsV3dDoubleCreateService(&device, 99, &other);
    assert(GraphicsProtocolAttach(fixture.Server, other, GraphicsHostAuthenticate) == OS_EOK);
    assert(V3dModuleRegister(&fixture) == OS_EOK);
    V3dModuleStepsUntilSettled(&fixture, TEST_SETTLE_STEPS);
    assert(fixture.Device.Stage == V3dDeviceStopped && fixture.Device.Graphics == NULL);
    assert(fixture.Device.SessionHandles.State == SessionHandleServiceStopping);
    assert(fixture.Device.CleanupJob != UUID_INVALID);
    assert(GraphicsProtocolDetach(fixture.Server) == OS_EOK);
    GraphicsV3dDoubleDestroy(other, NULL, &device);

    V3dModuleStopHandles(&fixture);
    assert(fixture.Device.SessionHandles.State == SessionHandleServiceClosed);
    assert(g_graphicsHandleHostOs.Queue == GraphicsHandleHostObjectClosed);
    assert(g_graphicsHandleHostOs.Registration == GraphicsHandleHostObjectClosed);
    V3dModuleFinish(&fixture);
}

/**
 * Two clients. One ends without close: its session goes, the other one
 * stays. A client that closes its session first leaves an ID that names
 * none.
 */
static void
__ClientEnds(void)
{
    struct V3dModuleFixture       fixture;
    struct V3dModulePeer          dead;
    struct V3dModulePeer          other;
    struct gracht_message_context call = { 0 };
    OSHandle_t                    deadHandle;
    OSHandle_t                    otherHandle;
    oserr_t                       status;

    __Serve(&fixture);
    V3dModuleConnect(&fixture, &dead);
    V3dModuleConnect(&fixture, &other);
    deadHandle = __Import(&dead);
    otherHandle = __Import(&other);
    V3dModuleSteps(&fixture, 2);
    assert(__Query(&fixture, &dead) == OS_EOK && __Query(&fixture, &other) == OS_EOK);

    __EndClient(&deadHandle);
    assert(GraphicsHandleHostPosted());
    V3dModuleRunCleanup(&fixture);
    assert(!GraphicsHandleHostPosted() && GraphicsHandleHostPending() == 0);
    assert(__Query(&fixture, &dead) == OS_ENOENT && __Query(&fixture, &other) == OS_EOK);

    assert(ctt_graphics_close(other.Client, &call, &other.Session) == 0);
    V3dModuleExchange(&fixture, &other, &call);
    assert(ctt_graphics_close_result(other.Client, &call, &status) == 0 && status == OS_EOK);
    __EndClient(&otherHandle);
    V3dModuleRunCleanup(&fixture);
    assert(fixture.Device.SessionHandles.State == SessionHandleServiceRunning);

    gracht_client_shutdown(dead.Client);
    gracht_client_shutdown(other.Client);
    V3dModuleFinish(&fixture);
}

/**
 * A client ends while its job runs on the GPU. The session closes, and the
 * worker's progress frees it once the job has ended, without the client.
 */
static void
__ClientEndsWithJob(void)
{
    struct V3dModuleFixture            fixture;
    struct V3dModelScript              slow = {
        .BinningTicks = 5, .RenderTicks = 5, .BinningEnd = V3dModelEndsNormally, .RenderEnd = V3dModelEndsNormally
    };
    struct GraphicsV3dScene            scene;
    struct GraphicsV3dTestJob          job;
    struct GraphicsObjectRef           completion;
    struct GraphicsSessionInfo         info;
    struct GraphicsTestClient*         client;
    struct GraphicsHandleHostResource* resource;
    uuid_t                             reference;
    uint32_t                           i;

    // The clients of the core are their own security groups, 1 and 2.
    __Serve(&fixture);
    V3dModuleOpenClients(&fixture);
    client = &fixture.Clients[1];
    resource = GraphicsHandleHostLast();
    assert(resource->Value.Options.TargetGlobalHandleID == client->Caller.Principal);
    assert(GraphicsHandleHostImport((uuid_t)client->Caller.Principal, &resource->Value, &reference) == OS_EOK);

    V3dModelAddScript(&fixture.Model, &slow);
    GraphicsV3dTestCreateScene(fixture.Device.Graphics, client, 1, &scene);
    GraphicsV3dTestSceneJob(&scene, 1, &client->Contexts[0], &job);
    assert(GraphicsV3dTestSubmit(fixture.Device.Graphics, fixture.Device.Extension, client, &job,
        &completion) == OS_EOK);
    V3dModuleStep(&fixture);

    assert(GraphicsHandleHostClose((uuid_t)client->Caller.Principal, reference) == OS_EOK);
    V3dModuleRunCleanup(&fixture);
    assert(GraphicsSessionQuery(fixture.Device.Graphics, &client->Caller, &client->Session, &info) == OS_EOK);
    assert(info.Closing && resource->RevokeCalls == 0);
    for (i = 0; i < TEST_JOB_STEPS && resource->RevokeCalls == 0; i++) {
        V3dModuleStep(&fixture);
    }
    assert(resource->RevokeCalls == 1);
    assert(GraphicsSessionQuery(fixture.Device.Graphics, &client->Caller, &client->Session, &info) == OS_ENOENT);

    // The other client's session is still there.
    client = &fixture.Clients[0];
    assert(GraphicsSessionQuery(fixture.Device.Graphics, &client->Caller, &client->Session, &info) == OS_EOK);
    assert(!info.Closing);
    V3dModuleFinish(&fixture);
}

/**
 * The unload with one session open and one whose client just ended. After
 * the stop no open gets a handle, no ID reaches the core any more, and the
 * job ends. The service stop then ends both sessions and revokes their
 * tokens without the registration.
 */
static void
__Unload(void)
{
    struct V3dModuleFixture            fixture;
    struct V3dModulePeer               open;
    struct V3dModulePeer               dead;
    struct V3dModulePeer               late;
    struct gracht_message_context      call = { 0 };
    struct GraphicsHandleHostResource* openResource;
    struct GraphicsHandleHostResource* deadResource;
    OSHandle_t                         openHandle;
    OSHandle_t                         deadHandle;
    oserr_t                            status;

    __Serve(&fixture);
    V3dModuleConnect(&fixture, &late);
    assert(ctt_graphics_close(late.Client, &call, &late.Session) == 0);
    V3dModuleExchange(&fixture, &late, &call);
    assert(ctt_graphics_close_result(late.Client, &call, &status) == 0 && status == OS_EOK);
    V3dModuleRunCleanup(&fixture);

    V3dModuleConnect(&fixture, &open);
    openResource = GraphicsHandleHostLast();
    openHandle = __Import(&open);
    V3dModuleConnect(&fixture, &dead);
    deadResource = GraphicsHandleHostLast();
    deadHandle = __Import(&dead);
    __EndClient(&deadHandle);

    V3dModuleStopHandles(&fixture);
    assert(fixture.Device.SessionHandles.State == SessionHandleServiceClosed);
    assert(deadResource->State == GraphicsHandleHostResourceFreed);
    assert(__Query(&fixture, &open) == OS_EOK && __Query(&fixture, &dead) == OS_EOK);
    assert(ctt_graphics_open(late.Client, &call, V3D_MODULE_DEVICE_ID, GRAPHICS_COMMON_VERSION, 0) == 0);
    V3dModuleExchange(&fixture, &late, &call);
    assert(ctt_graphics_open_result(late.Client, &call, &status, &late.Session, &late.Token) == 0);
    assert(status == OS_EBUSY);

    assert(V3dServiceStop(&fixture.Device) == OS_EOK);
    assert(openResource->RevokeCalls == 1 && deadResource->RevokeCalls == 1);

    // The client's handle names nothing any more. Its end is no event.
    __EndClient(&openHandle);
    assert(openResource->State == GraphicsHandleHostResourceFreed);
    gracht_client_shutdown(open.Client);
    gracht_client_shutdown(dead.Client);
    gracht_client_shutdown(late.Client);
    V3dModuleFinish(&fixture);
}

int
main(void)
{
    __Start();
    __StartFails();
    __ServiceStartFails();
    __ClientEnds();
    __ClientEndsWithJob();
    __Unload();
    puts("graphics v3d module session handles: start, failed starts, clients that ended with and without a job, "
         "and unload passed");
    return 0;
}
