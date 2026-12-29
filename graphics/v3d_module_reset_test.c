/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * The rule that lets the V3D module run graphics requests while its worker
 * waits inside the hardware library: the worker waits there in one place
 * only, the power cycle, when it calls deviced. On Vali the module's request
 * jobs run then. This test runs them at that moment: the stand-in of deviced
 * calls back at DeviceReset, and the callback sends requests through the
 * real protocol layer and the real core, the way request jobs do.
 *
 * During those requests no GPU register may be read or written, and the
 * power cycle must not be entered again. After the reset everything they did
 * must have taken effect: the new mapping is in the page table and flushed,
 * the released mapping is unbound, and the job submitted during the wait
 * runs. Some checks read the library's private record (private.h).
 */
#include "v3d_module_fixture.h"
#include "../../modules/graphics/v3d/hardware/private.h"
#include <ddk/graphics/wait.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>

// 500 ms, the period of the hang check, in worker steps.
#define TEST_HANG_PERIOD_STEPS 50U
// Worker steps a bring-up may take before the test gives up.
#define TEST_SETTLE_STEPS      128U
// Bytes of the buffers the requests create.
#define TEST_BUFFER_BYTES      4096U

/**
 * What the requests during the power cycle did and saw.
 * Fixture, Peer: The device and the client that sends requests over the
 *                transport.
 * Scene: The second scene of client 0, mapped before the reset. Its job is
 *        submitted during the wait.
 * Released: The mapping of the peer that is released during the wait.
 * Calls: How often the callback ran its requests.
 * Mapping, Address: The mapping made during the wait and its GPU address.
 * HungJob: The job that hangs and makes the library reset the GPU.
 * Completion, WaitIndex: The job submitted during the wait, and the wait on it.
 * FlushTicket: The flush requests the library had after the requests.
 * LiveMappings: The library's mapping records in use after the requests.
 */
struct __Nested {
    struct V3dModuleFixture*     Fixture;
    struct V3dModulePeer         Peer;
    struct GraphicsV3dScene      Scene;
    struct ctt_graphicsobjectref Released;
    uint32_t                     Calls;
    struct ctt_graphicsobjectref Mapping;
    uint64_t                     Address;
    struct GraphicsObjectRef     HungJob;
    struct GraphicsObjectRef     Completion;
    uint32_t                     WaitIndex;
    uint64_t                     FlushTicket;
    uint32_t                     LiveMappings;
};

/** Create a buffer and map it over the transport. */
static void
__CreateMapping(
    _InOut_ struct __Nested*               nested,
    _In_    uint64_t                       creationId,
    _Out_   struct ctt_graphicsobjectref*  mappingOut,
    _Out_   uint64_t*                      addressOut)
{
    struct V3dModulePeer*          peer = &nested->Peer;
    struct gracht_message_context  call = { 0 };
    struct ctt_graphicsobjectref   buffer;
    struct ctt_graphicsmappinginfo info;
    oserr_t                        status;

    assert(ctt_graphics_create_buffer(peer->Client, &call, &peer->Session, creationId, TEST_BUFFER_BYTES) == 0);
    V3dModuleExchange(nested->Fixture, peer, &call);
    assert(ctt_graphics_create_buffer_result(peer->Client, &call, &status, &buffer) == 0);
    assert(status == OS_EOK);

    memset(&call, 0, sizeof(call));
    assert(ctt_graphics_create_mapping(peer->Client, &call, &peer->Session, creationId, &buffer) == 0);
    V3dModuleExchange(nested->Fixture, peer, &call);
    assert(ctt_graphics_create_mapping_result(peer->Client, &call, &status, mappingOut, &info) == 0);
    assert(status == OS_EOK && info.Address != 0);
    *addressOut = info.Address;
}

/**
 * The requests that run while the worker waits for deviced in DeviceReset.
 * The transport runs the real request handlers of graphics-common. The V3D
 * job, its poll and its wait go to the core functions those handlers call,
 * because the harness has no wire encoder for a full command list.
 */
static void
__WhilePowerCycling(
    _In_    enum V3dHostCall hostCall,
    _In_    enum DeviceStage stage,
    _In_    void*            context)
{
    struct __Nested*              nested = context;
    struct V3dModuleFixture*      fixture = nested->Fixture;
    struct GraphicsTestClient*    owner = &fixture->Clients[0];
    struct GraphicsV3dTestJob     job;
    struct GraphicsV3dBackend*    backend = fixture->Device.Backend;
    struct GraphicsV3dJob*        tail;
    struct gracht_message_context call = { 0 };
    uint32_t                      registerAccesses;
    uint32_t                      deviceCalls;
    oserr_t                       result;
    oserr_t                       status;

    (void)stage;
    if (hostCall != V3dHostDeviceReset) {
        return;
    }
    nested->Calls++;
    assert(GraphicsV3dBackendState(backend) == GraphicsV3dDeviceResetting);
    assert(backend->Reset.Step == GraphicsV3dResetPowerCycle);
    registerAccesses = fixture->Model.Accesses[V3dModelHub] + fixture->Model.Accesses[V3dModelCore] +
        fixture->Model.Accesses[V3dModelSms];
    deviceCalls = g_v3dModuleHost.Calls[V3dHostSetStage] + g_v3dModuleHost.Calls[V3dHostDeviceReset];

    // A new buffer and its mapping: Bind writes the page table and asks for
    // a flush, which waits for the reset.
    __CreateMapping(nested, 2, &nested->Mapping, &nested->Address);

    // An earlier mapping is released: its Unbind answers busy until a flush
    // has run, so the core keeps it bound for now.
    assert(ctt_graphics_release_mapping(nested->Peer.Client, &call, &nested->Peer.Session,
        &nested->Released) == 0);
    V3dModuleExchange(fixture, &nested->Peer, &call);
    assert(ctt_graphics_release_mapping_result(nested->Peer.Client, &call, &status) == 0);
    assert(status == OS_EOK);

    // A list job is accepted. Nothing in the core blocks it, so the submit
    // hands it to the library's Start. The device is resetting, so the
    // library only puts it at the end of its queue (private).
    GraphicsV3dTestSceneJob(&nested->Scene, 2, &owner->Contexts[1], &job);
    tail = backend->QueueTail;
    assert(GraphicsV3dTestSubmit(fixture->Device.Graphics, fixture->Device.Extension, owner, &job,
        &nested->Completion) == OS_EOK);
    assert(backend->QueueTail != tail && backend->QueueTail->Step == GraphicsV3dJobQueued);

    // Polls answer from the core alone, and a wait is registered.
    assert(GraphicsCompletionPoll(fixture->Device.Graphics, &owner->Caller, &owner->Session,
        &nested->HungJob, &result) == OS_EINPROGRESS);
    assert(GraphicsCompletionPoll(fixture->Device.Graphics, &owner->Caller, &owner->Session,
        &nested->Completion, &result) == OS_EINPROGRESS);
    assert(GraphicsCompletionWait(fixture->Device.Graphics, &owner->Caller, &owner->Session,
        &nested->Completion, GRAPHICS_WAIT_NO_DEADLINE, &nested->WaitIndex, &result) == OS_EINPROGRESS);

    // Nothing reached the GPU, the power cycle did not run again, and the
    // library is still at the same step.
    assert(fixture->Model.Accesses[V3dModelHub] + fixture->Model.Accesses[V3dModelCore] +
        fixture->Model.Accesses[V3dModelSms] == registerAccesses);
    assert(g_v3dModuleHost.Calls[V3dHostSetStage] + g_v3dModuleHost.Calls[V3dHostDeviceReset] == deviceCalls);
    assert(backend->Reset.Step == GraphicsV3dResetPowerCycle);
    assert(backend->Flush.Requested > backend->Flush.Done);
    nested->FlushTicket = backend->Flush.Requested;
    nested->LiveMappings = backend->LiveMappings;
}

/** Run steps until a completion of client 0 has ended. @return Its result. */
static oserr_t
__Wait(
    _InOut_ struct V3dModuleFixture*        fixture,
    _In_    const struct GraphicsObjectRef* completion,
    _In_    uint32_t                        limit)
{
    const struct GraphicsTestClient* owner = &fixture->Clients[0];
    oserr_t                          result;
    uint32_t                         i;

    for (i = 0; i < limit; i++) {
        if (GraphicsCompletionPoll(fixture->Device.Graphics, &owner->Caller, &owner->Session, completion,
                &result) == OS_EOK) {
            return result;
        }
        V3dModuleStep(fixture);
    }
    assert(0 && "the job did not end");
    return OS_EUNKNOWN;
}

static void
__RequestsDuringPowerCycle(
    _In_    enum V3dModelGpu gpu)
{
    struct V3dModuleFixture   fixture;
    struct __Nested           nested;
    struct GraphicsV3dScene   hungScene;
    struct GraphicsV3dTestJob job;
    struct GraphicsWaitAnswer answer;
    struct V3dModelScript     hang = {
        .BinningTicks = 2,
        .RenderTicks = 2,
        .BinningEnd = V3dModelHangs,
        .RenderEnd = V3dModelEndsNormally
    };
    uint64_t                  releasedAddress;
    uint32_t                  i;

    memset(&nested, 0, sizeof(nested));
    nested.Fixture = &fixture;
    V3dModulePrepare(&fixture, gpu);
    assert(V3dModuleRegister(&fixture) == OS_EOK);
    V3dModuleStepsUntilSettled(&fixture, TEST_SETTLE_STEPS);
    assert(fixture.Device.Stage == V3dDeviceServing);

    V3dModuleOpenClients(&fixture);
    V3dModuleConnect(&fixture, &nested.Peer);
    __CreateMapping(&nested, 1, &nested.Released, &releasedAddress);
    GraphicsV3dTestCreateScene(fixture.Device.Graphics, &fixture.Clients[0], 1, &hungScene);
    GraphicsV3dTestCreateScene(fixture.Device.Graphics, &fixture.Clients[0], 10, &nested.Scene);

    // A job that hangs makes the library reset the GPU from the timer step.
    V3dModelAddScript(&fixture.Model, &hang);
    GraphicsV3dTestSceneJob(&hungScene, 1, &fixture.Clients[0].Contexts[0], &job);
    assert(GraphicsV3dTestSubmit(fixture.Device.Graphics, fixture.Device.Extension, &fixture.Clients[0], &job,
        &nested.HungJob) == OS_EOK);
    g_v3dModuleHost.StageHook = __WhilePowerCycling;
    g_v3dModuleHost.StageHookContext = &nested;
    for (i = 0; i < 4 * TEST_HANG_PERIOD_STEPS && nested.Calls == 0; i++) {
        V3dModuleStep(&fixture);
    }
    g_v3dModuleHost.StageHook = NULL;
    assert(nested.Calls == 1 && fixture.Model.PowerCycles == 1 && g_v3dModuleHost.Resets == 1);

    // After the reset: the hung job failed, the job submitted during the
    // wait ran, and its wait was answered.
    assert(__Wait(&fixture, &nested.HungJob, 16) == OS_ETIMEOUT);
    assert(__Wait(&fixture, &nested.Completion, 32) == OS_EOK);
    assert(GraphicsWaitTake(fixture.Device.Graphics, nested.WaitIndex, &answer) == OS_EOK);
    assert(answer.Status == OS_EOK && answer.Result == OS_EOK);

    // The mapping made during the wait is in the page table, and a flush that
    // covers it has finished. The released mapping is unbound and its
    // entries are cleared.
    assert(GraphicsV3dBackendState(fixture.Device.Backend) == GraphicsV3dDeviceRunning);
    assert(fixture.Device.Backend->Flush.Done >= nested.FlushTicket);
    assert((V3dModelEntry(&fixture.Model, (uint32_t)nested.Address) & MODEL_PTE_VALID) != 0);
    assert(V3dModelEntry(&fixture.Model, (uint32_t)releasedAddress) == 0);
    assert(fixture.Device.Backend->LiveMappings == nested.LiveMappings - 1);

    gracht_client_shutdown(nested.Peer.Client);
    V3dModuleFinish(&fixture);
}

int
main(void)
{
    __RequestsDuringPowerCycle(V3dModelV42);
    __RequestsDuringPowerCycle(V3dModelV71);
    puts("graphics v3d module reset: requests while the worker waits in the power cycle on V3D 4.2 and 7.1 "
         "touch no register, do not enter the power cycle, and take effect after the reset passed");
    return 0;
}
