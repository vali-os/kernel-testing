/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * Session jobs on the V3D hardware library, with the real core and the real
 * V3D extension on the register model and the host DMA model.
 *
 * A session job names no buffers, so no device use does cache work for most
 * of what it reaches. The library offers session jobs because it creates
 * every buffer through the GPU's DMA context, which the DMA model makes
 * uncached as on the Raspberry Pi. GraphicsV3dStorageSetUp sets the storage
 * and the job forms together. These cases check both halves of that tie and
 * what the library does with a session job.
 *
 * Cases:
 * - The backend reports both job forms, describe_gpu sets feature bit 9, and
 *   every buffer comes from DMACreateStorage with the backend's own context,
 *   uncached. Plain SHM storage would break this case.
 * - A session scene job on V3D 4.2 and 7.1: the same register writes as the
 *   list job, one device use on each of the three mappings its lists and
 *   tile ranges name (the command buffer, the tile allocation and the tile
 *   state, in that order), none on the target, and no cache work. A client
 *   can read the target through its view while the job runs, because the
 *   library holds no use of it.
 * - Why the forms are tied to the storage. With cached storage on a GPU that
 *   does not see the CPU cache, a session job does cache work only on its
 *   three named mappings and never on the target. A list job does it on all
 *   four.
 * - A session with more mapped buffers than a list job may name: the list
 *   job that names them all is refused, and the session job runs with uses
 *   on its three named mappings only.
 * - A mapping released while a session job is pending stays bound and in the
 *   page table until the job has ended, and is then unbound. A mapping made
 *   after the job was accepted is not used by it and is unbound at once.
 * - A session job that hangs: the hang check resets the GPU, the job ends
 *   with OS_ETIMEOUT and its uses end. The mappings survive, and the next
 *   session job on them runs.
 *
 * Some checks read private state of the library (private.h): the job
 * record's uses and the page table entries.
 */
#include "v3d_hardware_fixture.h"
#include "shm_host.h"
#include "view_client.h"
#include "../../modules/graphics/v3d/hardware/private.h"
#include <ddk/graphics/client_view.h>
#include <ddk/graphics/shm_storage.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>

// Mappings a session scene job names: the command buffer, which holds both
// lists, the tile allocation and the tile state. The target is not named.
#define TEST_NAMED_MAPPINGS 3U

// Steps the hang check needs: two looks 500 ms apart, at 10 ms a step, and
// some room for the reset.
#define TEST_HANG_STEPS 160U

// The access limit of the case with more mapped buffers than a list job may
// name: the least the V3D extension takes (six named places of a session job).
#define TEST_FEW_ACCESSES 6U

/** Build the scene job of a scene as a session job: the flag, no accesses. */
static void
__SessionSceneJob(
    _In_    const struct GraphicsV3dScene*  scene,
    _In_    uint64_t                        requestId,
    _In_    const struct GraphicsObjectRef* context,
    _Out_   struct GraphicsV3dTestJob*      job)
{
    GraphicsV3dTestSceneJob(scene, requestId, context, job);
    job->Submission.AccessCount = 0;
    job->Submission.Commands.Flags = GRAPHICS_V3D_FLAG_SESSION_JOB;
}

/** The register values of the scene job of client 0. */
static struct GraphicsV3dHardwareJob
__SceneAddresses(
    _In_    struct V3dHwFixture*           fixture,
    _In_    const struct GraphicsV3dScene* scene)
{
    struct GraphicsV3dHardwareJob job;
    uint32_t                      commands = V3dHwAddress(fixture, 0, &scene->Commands);

    memset(&job, 0, sizeof(job));
    job.Binning.Start = commands;
    job.Binning.End = commands + GRAPHICS_V3D_SCENE_LIST_BYTES;
    job.Rendering.Start = commands + GRAPHICS_V3D_SCENE_RENDERING;
    job.Rendering.End = commands + GRAPHICS_V3D_SCENE_RENDERING + GRAPHICS_V3D_SCENE_LIST_BYTES;
    job.TileAllocation.Address = V3dHwAddress(fixture, 0, &scene->TileAllocation);
    job.TileAllocation.Length = GRAPHICS_V3D_SCENE_BYTES;
    job.TileState.Address = V3dHwAddress(fixture, 0, &scene->TileState);
    job.TileState.Length = GRAPHICS_V3D_SCENE_BYTES;
    return job;
}

/** The GPU address of a mapping record of the library (private.h). */
static uint32_t
__RecordAddress(
    _In_    const struct GraphicsV3dMapping* mapping)
{
    return (uint32_t)((uint64_t)mapping->FirstGranule * GRAPHICS_V3D_GRANULE_BYTES);
}

/**
 * The job at the head of the queue runs and holds an active use on exactly
 * the three named mappings of the scene, in the order of the named places,
 * and on nothing else of the program. Reads the job record (private.h).
 */
static void
__ExpectNamedUses(
    _In_    struct V3dHwFixture*           fixture,
    _In_    const struct GraphicsV3dScene* scene)
{
    const struct GraphicsV3dJob* job = GraphicsV3dQueueRunning(fixture->Backend);
    uint32_t                     i;

    assert(job != NULL);
    assert(job->UseCount == TEST_NAMED_MAPPINGS);
    assert(__RecordAddress(job->Uses[0].Mapping) == V3dHwAddress(fixture, 0, &scene->Commands));
    assert(__RecordAddress(job->Uses[1].Mapping) == V3dHwAddress(fixture, 0, &scene->TileAllocation));
    assert(__RecordAddress(job->Uses[2].Mapping) == V3dHwAddress(fixture, 0, &scene->TileState));
    for (i = 0; i < TEST_NAMED_MAPPINGS; i++) {
        assert(job->Uses[i].Use.Mapping != NULL);
    }
    // The overflow memory keeps one use for the life of the backend.
    assert(g_graphicsDmaHost.ActiveUses == 1 + TEST_NAMED_MAPPINGS);
}

/** Whether the page table entry of a GPU address is valid (private.h). */
static bool
__EntryValid(
    _In_    const struct V3dHwFixture* fixture,
    _In_    uint32_t                   address)
{
    return (fixture->Backend->Entries[address / V3D_PAGE_SIZE] & MODEL_PTE_VALID) != 0;
}

/**
 * The tie of the job forms to the storage: a backend that reports session
 * jobs creates every buffer through its own DMA context, as uncached
 * storage, and describe_gpu announces session jobs with feature bit 9.
 */
static void
__FormsFollowStorage(void)
{
    struct V3dHwFixture              fixture;
    struct GraphicsV3dHardware       hardware;
    struct GraphicsBackend           callbacks;
    struct GraphicsV3dInfo           info;
    struct GraphicsV3dScene          scene;
    const struct GraphicsTestClient* client;
    uint32_t                         shmCreates;

    V3dHwStart(&fixture, V3dModelV42);
    client = &fixture.Clients[0];
    hardware = GraphicsV3dBackendHardware(fixture.Backend);
    assert(hardware.Forms == GraphicsV3dListAndSessionJobs);
    callbacks = GraphicsV3dBackendCallbacks(fixture.Backend);
    assert(callbacks.Storage->Create != GraphicsShmStorageOperations()->Create);

    assert(GraphicsV3dDescribe(fixture.Service, fixture.Extension, &client->Caller, &client->Session,
        &info) == OS_EOK);
    assert(info.Features == (GRAPHICS_V3D_FEATURE_COMMAND_LISTS | GRAPHICS_V3D_FEATURE_SESSION_JOBS));

    // Bring-up made the overflow memory with SHMCreate. Every buffer after
    // that comes from DMACreateStorage of the backend's context.
    shmCreates = g_graphicsShmHost.CreateCalls;
    GraphicsV3dTestCreateScene(fixture.Service, client, 1, &scene);
    assert(g_graphicsDmaHost.CreateStorageCalls == 4);
    assert(g_graphicsShmHost.CreateCalls == shmCreates);
    assert(GraphicsDmaHostStorageCreator(g_graphicsDmaHost.LastStorage) == fixture.Dma);
    assert(GraphicsDmaHostStorageCache(g_graphicsDmaHost.LastStorage) == GraphicsShmHostCpuCacheUncached);
    V3dHwStop(&fixture);
}

/**
 * A session scene job runs through the library like the list job: the same
 * register writes, binning before rendering. Its device uses cover only the
 * mappings it names, so a client view of the target can begin CPU access
 * while the job runs. On uncached storage nothing does cache work.
 */
static void
__SessionSceneJobRuns(
    _In_    enum V3dModelGpu gpu)
{
    struct V3dHwFixture              fixture;
    struct GraphicsV3dScene          scene;
    struct GraphicsV3dTestJob        job;
    struct GraphicsV3dHardwareJob    addresses;
    struct GraphicsObjectRef         completion;
    struct GraphicsClientView        info;
    struct GraphicsTestView          view;
    struct V3dModelWrite             expected[16];
    struct V3dModelScript            script = { .BinningTicks = 4, .RenderTicks = 4 };
    const struct GraphicsTestClient* client;
    uint32_t                         begins;
    uint32_t                         ends;
    uint32_t                         work;
    uint32_t                         mark;
    uint32_t                         count;

    V3dHwStart(&fixture, gpu);
    client = &fixture.Clients[0];
    GraphicsV3dTestCreateScene(fixture.Service, client, 1, &scene);
    addresses = __SceneAddresses(&fixture, &scene);
    assert(GraphicsBufferExportClientView(fixture.Service, &client->Caller, &client->Session, &scene.Buffers[3],
        GraphicsClientViewRead, &info) == OS_EOK);
    GraphicsTestViewSetup(&view, (uuid_t)client->Caller.Principal, &info.Token, SHM_ACCESS_READ);

    V3dModelAddScript(&fixture.Model, &script);
    __SessionSceneJob(&scene, 1, &client->Contexts[0], &job);
    begins = g_graphicsDmaHost.BeginCalls;
    ends = g_graphicsDmaHost.EndCalls;
    work = g_graphicsDmaHost.CacheWork;
    mark = fixture.Model.WriteCount;

    // Nothing blocks the job, so it starts during the submit.
    assert(V3dHwSubmit(&fixture, 0, &job, &completion) == OS_EOK);
    count = V3dHwBinningWrites(&addresses, expected);
    V3dModelExpectWrites(&fixture.Model, mark, expected, count);
    __ExpectNamedUses(&fixture, &scene);

    // No use covers the target, so the kernel lets the client in. Keeping
    // away from a buffer the job writes is the client's part (graphics_v3d.gr).
    assert(GraphicsTestViewBegin(&view, SHMCpuAccessRead) == OS_EOK);
    GraphicsTestViewEnd(&view);

    assert(V3dHwWait(&fixture, 0, &completion, 32) == OS_EOK);
    count += V3dHwRenderWrites(&addresses, &expected[count]);
    V3dModelExpectWrites(&fixture.Model, mark, expected, count);
    assert(fixture.Model.Binning.Starts == 1 && fixture.Model.Render.Starts == 1);
    assert(g_graphicsDmaHost.BeginCalls == begins + TEST_NAMED_MAPPINGS);
    assert(g_graphicsDmaHost.EndCalls == ends + TEST_NAMED_MAPPINGS);
    assert(g_graphicsDmaHost.ActiveUses == 1);
    // The overflow memory did its cache work at bring-up. The job did none.
    assert(g_graphicsDmaHost.CacheWork == work);
    GraphicsTestViewRelease(&view);
    V3dHwStop(&fixture);
}

/** Run the scene job of one form on storage with the given policy. @return The cache work it did. */
static uint32_t
__CacheWorkOf(
    _In_    enum GraphicsShmHostCpuCache cache,
    _In_    enum GraphicsJobForm         form)
{
    struct V3dHwFixture       fixture;
    struct GraphicsV3dScene   scene;
    struct GraphicsV3dTestJob job;
    struct GraphicsObjectRef  completion;
    uint32_t                  work;

    V3dHwStart(&fixture, V3dModelV71);
    g_graphicsDmaHost.DeviceCache = cache;
    GraphicsV3dTestCreateScene(fixture.Service, &fixture.Clients[0], 1, &scene);
    if (form == GraphicsJobFormSession) {
        __SessionSceneJob(&scene, 1, &fixture.Clients[0].Contexts[0], &job);
    } else {
        GraphicsV3dTestSceneJob(&scene, 1, &fixture.Clients[0].Contexts[0], &job);
    }
    work = g_graphicsDmaHost.CacheWork;
    assert(V3dHwSubmit(&fixture, 0, &job, &completion) == OS_EOK);
    assert(V3dHwWait(&fixture, 0, &completion, 32) == OS_EOK);
    work = g_graphicsDmaHost.CacheWork - work;
    V3dHwStop(&fixture);
    return work;
}

/**
 * Why the forms are tied to the storage: on cached storage the cache work
 * of a session job covers only the mappings it names, one begin and one end
 * each, and never the target the GPU writes. A list job covers all four.
 * On uncached storage neither does any.
 */
static void
__CacheWorkOnlyForNamedMappings(void)
{
    assert(__CacheWorkOf(GraphicsShmHostCpuCacheCached, GraphicsJobFormSession) == 2 * TEST_NAMED_MAPPINGS);
    assert(__CacheWorkOf(GraphicsShmHostCpuCacheCached, GraphicsJobFormList) == 2 * 4);
    assert(__CacheWorkOf(GraphicsShmHostCpuCacheUncached, GraphicsJobFormSession) == 0);
}

/**
 * A session with eight mapped buffers, more than the six accesses a list job
 * may name here. A list job that names all eight is refused before anything
 * is taken. The session job runs, with uses on its three named mappings.
 */
static void
__MoreBuffersThanAListMayName(void)
{
    struct V3dHwFixture       fixture;
    struct GraphicsV3dScene   scenes[2];
    struct GraphicsV3dTestJob job;
    struct GraphicsObjectRef  completion;

    V3dHwPrepare(&fixture, V3dModelV42);
    fixture.Setup.Limits.MaxJobAccesses = TEST_FEW_ACCESSES;
    V3dHwStartPrepared(&fixture);
    GraphicsV3dTestCreateScene(fixture.Service, &fixture.Clients[0], 1, &scenes[0]);
    GraphicsV3dTestCreateScene(fixture.Service, &fixture.Clients[0], 5, &scenes[1]);
    assert(fixture.Backend->LiveMappings == 2 * 4);

    // The list job of the second scene, with the four mappings of the first
    // scene added: eight accesses.
    GraphicsV3dTestSceneJob(&scenes[1], 1, &fixture.Clients[0].Contexts[0], &job);
    GraphicsV3dTestJobAccess(&job, &scenes[0].Commands, GraphicsAccessRead);
    GraphicsV3dTestJobAccess(&job, &scenes[0].TileAllocation, GraphicsAccessRead);
    GraphicsV3dTestJobAccess(&job, &scenes[0].TileState, GraphicsAccessRead);
    GraphicsV3dTestJobAccess(&job, &scenes[0].Target, GraphicsAccessRead);
    assert(job.Submission.AccessCount == 2 * 4 && job.Submission.AccessCount > TEST_FEW_ACCESSES);
    assert(V3dHwSubmit(&fixture, 0, &job, &completion) == OS_EINVALPARAMS);
    assert(V3dHwLiveJobs(&fixture) == 0);

    __SessionSceneJob(&scenes[1], 1, &fixture.Clients[0].Contexts[0], &job);
    assert(V3dHwSubmit(&fixture, 0, &job, &completion) == OS_EOK);
    __ExpectNamedUses(&fixture, &scenes[1]);
    assert(V3dHwWait(&fixture, 0, &completion, 32) == OS_EOK);
    assert(g_graphicsDmaHost.ActiveUses == 1);
    V3dHwStop(&fixture);
}

/**
 * A pending session job keeps every mapping that was live when it was
 * accepted, also one it does not name. A released one stays bound and in
 * the page table until the job has ended, and is unbound after it. A
 * mapping made after the job was accepted is not used by it, and its
 * release unbinds it while the job still runs.
 */
static void
__ReleaseWhilePending(void)
{
    struct V3dHwFixture              fixture;
    struct GraphicsV3dScene          scene;
    struct GraphicsV3dTestJob        job;
    struct GraphicsObjectRef         completion;
    struct GraphicsObjectRef         later;
    struct GraphicsObjectRef         laterMapping;
    struct V3dModelScript            script = { .BinningTicks = 2, .RenderTicks = 40 };
    const struct GraphicsTestClient* client;
    uint32_t                         target;
    uint32_t                         mappings;

    V3dHwStart(&fixture, V3dModelV42);
    client = &fixture.Clients[0];
    GraphicsV3dTestCreateScene(fixture.Service, client, 1, &scene);
    target = V3dHwAddress(&fixture, 0, &scene.Target);
    V3dModelAddScript(&fixture.Model, &script);
    __SessionSceneJob(&scene, 1, &client->Contexts[0], &job);
    assert(V3dHwSubmit(&fixture, 0, &job, &completion) == OS_EOK);
    mappings = g_graphicsDmaHost.LiveMappings;

    // The target is not named, but the job may write it.
    assert(GraphicsMappingRelease(fixture.Service, &client->Caller, &client->Session, &scene.Target) == OS_EOK);
    V3dHwSteps(&fixture, 4);
    assert(g_graphicsDmaHost.LiveMappings == mappings && __EntryValid(&fixture, target));
    assert(fixture.Model.Render.State == V3dModelThreadRunning);

    // A mapping made now is no part of the job.
    later = GraphicsTestCreateBuffer(fixture.Service, client, 5, 4096, 0x5A);
    laterMapping = GraphicsTestMapBuffer(fixture.Service, client, 5, &later);
    assert(g_graphicsDmaHost.LiveMappings == mappings + 1);
    assert(GraphicsMappingRelease(fixture.Service, &client->Caller, &client->Session, &laterMapping) == OS_EOK);
    V3dHwSteps(&fixture, 2);
    assert(g_graphicsDmaHost.LiveMappings == mappings);
    assert(fixture.Model.Render.State == V3dModelThreadRunning);

    assert(V3dHwWait(&fixture, 0, &completion, 64) == OS_EOK);
    V3dHwSteps(&fixture, 2);
    assert(g_graphicsDmaHost.LiveMappings == mappings - 1 && !__EntryValid(&fixture, target));
    V3dHwStop(&fixture);
}

/**
 * A session job whose render executor hangs: the hang check resets the GPU,
 * the job ends with OS_ETIMEOUT and its uses end. Its mappings survive the
 * reset, and the next session job on them runs.
 */
static void
__HangAndReset(void)
{
    struct V3dHwFixture              fixture;
    struct GraphicsV3dScene          scene;
    struct GraphicsV3dTestJob        job;
    struct GraphicsObjectRef         hung;
    struct GraphicsObjectRef         next;
    struct V3dModelScript            script = { .BinningTicks = 2, .RenderTicks = 2, .RenderEnd = V3dModelHangs };
    const struct GraphicsTestClient* client;

    V3dHwStart(&fixture, V3dModelV71);
    client = &fixture.Clients[0];
    GraphicsV3dTestCreateScene(fixture.Service, client, 1, &scene);
    V3dModelAddScript(&fixture.Model, &script);
    __SessionSceneJob(&scene, 1, &client->Contexts[0], &job);
    assert(V3dHwSubmit(&fixture, 0, &job, &hung) == OS_EOK);
    __ExpectNamedUses(&fixture, &scene);

    assert(V3dHwWait(&fixture, 0, &hung, TEST_HANG_STEPS) == OS_ETIMEOUT);
    assert(fixture.Model.PowerCycles == 1);
    assert(g_graphicsDmaHost.ActiveUses == 1);
    assert(__EntryValid(&fixture, V3dHwAddress(&fixture, 0, &scene.Target)));

    __SessionSceneJob(&scene, 2, &client->Contexts[0], &job);
    assert(V3dHwSubmit(&fixture, 0, &job, &next) == OS_EOK);
    assert(V3dHwWait(&fixture, 0, &next, 32) == OS_EOK);
    assert(fixture.Model.PowerCycles == 1 && fixture.Model.Render.Starts == 2);
    assert(g_graphicsDmaHost.ActiveUses == 1);
    V3dHwStop(&fixture);
}

int
main(void)
{
    __FormsFollowStorage();
    __SessionSceneJobRuns(V3dModelV42);
    __SessionSceneJobRuns(V3dModelV71);
    __CacheWorkOnlyForNamedMappings();
    __MoreBuffersThanAListMayName();
    __ReleaseWhilePending();
    __HangAndReset();
    puts("graphics v3d hardware session: both job forms on device storage, session jobs with uses on their "
         "named mappings only, cache work only there, more buffers than a list job may name, release while "
         "pending and a hang with a reset passed");
    return 0;
}
