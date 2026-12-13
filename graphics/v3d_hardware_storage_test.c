/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * Buffer storage of the V3D hardware library: the backend creates the
 * storage of every buffer through its own DMA context
 * (GraphicsShmDeviceStorageCreate), so the storage gets the CPU cache policy
 * of the GPU. On the host DMA model (dma_host.h) the storage is uncached
 * unless a case asks for the cached storage a coherent device gets.
 *
 * Cases:
 * - The storage of a buffer comes from DMACreateStorage with the backend's
 *   own context, also in a second fixture, whose context is the other one
 *   of the model. The overflow memory stays plain SHM.
 * - A job, the service's own copies and a client view give the same bytes
 *   and the same uses with uncached and with cached storage. Only the cache
 *   work differs: none for uncached storage, one begin and one end for each
 *   mapping the job names for cached storage. With both, the service reports
 *   feature bit 3 of the device description: client views need no CPU
 *   access calls.
 * - A client view of the storage is a mapping with the policy of the storage,
 *   as the memory query reports it.
 * - A failed DMACreateStorage fails the buffer creation, leaves nothing
 *   behind, and the next creation works.
 * - The storage is released only after the device mapping is gone: a buffer
 *   released while mapped keeps its storage until the mapping is released.
 * - The plain SHM table of graphics-shm still creates storage with SHMCreate
 *   and never calls the DMA layer. GraphicsShmDeviceStorageCreate refuses a
 *   size of zero before it calls DMACreateStorage, and passes on the error
 *   of a missing context.
 */
#include "v3d_hardware_fixture.h"
#include "shm_host.h"
#include "view_client.h"
#include <graphics/client_view.h>
#include <graphics/shm_storage.h>
#include <os/memory.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>

// Size of the buffers of the cases: four pages.
#define TEST_BUFFER_BYTES (4U * 4096U)

/** Create a buffer of the first client and return the storage the DMA model made for it. */
static uuid_t
__CreateBuffer(
    _InOut_ struct V3dHwFixture*      fixture,
    _In_    uint64_t                  id,
    _Out_   struct GraphicsObjectRef* bufferOut)
{
    const struct GraphicsTestClient* client = &fixture->Clients[0];
    uint32_t                         calls = g_graphicsDmaHost.CreateStorageCalls;

    assert(GraphicsBufferCreate(fixture->Service, &client->Caller, &client->Session, id, TEST_BUFFER_BYTES,
        bufferOut) == OS_EOK);
    assert(g_graphicsDmaHost.CreateStorageCalls == calls + 1);
    return g_graphicsDmaHost.LastStorage;
}

/**
 * The storage of a buffer comes from the backend's context. Run in two
 * fixtures in a row, whose contexts differ, so a library that kept the
 * context of an earlier backend is seen.
 */
static void
__StorageFromOwnContext(void)
{
    struct V3dHwFixture      fixture;
    struct GraphicsObjectRef buffer;
    uuid_t                   storage;
    struct DMAContext*       first = NULL;
    uint32_t                 run;

    for (run = 0; run < 2; run++) {
        V3dHwStart(&fixture, V3dModelV42);
        // Bring-up made the overflow memory with SHMCreate, and no device
        // storage.
        assert(g_graphicsShmHost.CreateCalls == 1 && g_graphicsDmaHost.CreateStorageCalls == 0);
        storage = __CreateBuffer(&fixture, 1, &buffer);
        assert(GraphicsDmaHostStorageCreator(storage) == fixture.Dma);
        assert(GraphicsDmaHostStorageCache(storage) == GraphicsShmHostCpuCacheUncached);
        assert(g_graphicsShmHost.CreateCalls == 1);
        if (run == 0) {
            first = fixture.Dma;
        } else {
            assert(fixture.Dma != first);
        }
        V3dHwStop(&fixture);
    }
}

/**
 * Run the scene job with storage of one policy: the service writes the
 * command buffer, the job runs, and a client reads the target through its
 * view. The result, the uses and the bytes must not depend on the policy.
 * @return The cache work the job's uses did.
 */
static uint32_t
__RunSceneWith(
    _In_    enum GraphicsShmHostCpuCache cache)
{
    struct V3dHwFixture              fixture;
    struct GraphicsV3dScene          scene;
    struct GraphicsV3dTestJob        job;
    struct GraphicsObjectRef         completion;
    struct GraphicsClientView        info;
    struct GraphicsTestView          view;
    const struct GraphicsTestClient* client;
    uint8_t                          bytes[GRAPHICS_V3D_SCENE_BYTES];
    uint8_t                          back[GRAPHICS_V3D_SCENE_BYTES];
    uint32_t                         work;
    uint32_t                         begins;

    V3dHwStart(&fixture, V3dModelV42);
    client = &fixture.Clients[0];
    g_graphicsDmaHost.DeviceCache = cache;
    GraphicsV3dTestCreateScene(fixture.Service, client, 1, &scene);
    assert(GraphicsDmaHostStorageCache(g_graphicsDmaHost.LastStorage) == cache);

    // Feature bit 3 with both policies: uncached views need no cache work,
    // and cached ones belong to a GPU that sees the CPU cache.
    assert((GraphicsServiceFeatures(fixture.Service) & GRAPHICS_FEATURE_CLIENT_VIEWS_ANY_TIME) != 0);

    // The service's own copies go through its mapping of the storage.
    memset(bytes, 0x3C, sizeof(bytes));
    assert(GraphicsBufferWrite(fixture.Service, &client->Caller, &client->Session, &scene.Buffers[0], 0, bytes,
        sizeof(bytes)) == OS_EOK);
    assert(GraphicsBufferRead(fixture.Service, &client->Caller, &client->Session, &scene.Buffers[0], 0, back,
        sizeof(back)) == OS_EOK);
    assert(memcmp(bytes, back, sizeof(bytes)) == 0);

    work = g_graphicsDmaHost.CacheWork;
    begins = g_graphicsDmaHost.BeginCalls;
    GraphicsV3dTestSceneJob(&scene, 1, &client->Contexts[0], &job);
    assert(V3dHwSubmit(&fixture, 0, &job, &completion) == OS_EOK);
    assert(V3dHwWait(&fixture, 0, &completion, 32) == OS_EOK);
    // One use for each of the four mappings, begun and ended once.
    assert(g_graphicsDmaHost.BeginCalls == begins + 4);
    assert(g_graphicsDmaHost.ActiveUses == 1);
    work = g_graphicsDmaHost.CacheWork - work;

    // The client sees the bytes the service wrote, through a view with the
    // policy of the storage.
    assert(GraphicsBufferExportClientView(fixture.Service, &client->Caller, &client->Session, &scene.Buffers[0],
        GraphicsClientViewRead, &info) == OS_EOK);
    GraphicsTestViewSetup(&view, (uuid_t)client->Caller.Principal, &info.Token, SHM_ACCESS_READ);
    assert(GraphicsTestViewBegin(&view, SHMCpuAccessRead) == OS_EOK);
    GraphicsTestViewExpect(&view, sizeof(bytes), 0x3C);
    GraphicsTestViewEnd(&view);
    GraphicsTestViewRelease(&view);
    V3dHwStop(&fixture);
    return work;
}

/** The same job with uncached and with cached storage. */
static void
__SameBehaviourForBothPolicies(void)
{
    assert(__RunSceneWith(GraphicsShmHostCpuCacheUncached) == 0);
    assert(__RunSceneWith(GraphicsShmHostCpuCacheCached) == 2 * 4);
}

/** Check that every page of a mapping reports the given policy. */
static void
__ExpectPolicy(
    _In_    const uint8_t*               bytes,
    _In_    size_t                       length,
    _In_    enum GraphicsShmHostCpuCache cache)
{
    unsigned int attributes[TEST_BUFFER_BYTES / 4096U];
    size_t       pages = length / 4096U;
    size_t       i;

    assert(pages <= sizeof(attributes) / sizeof(attributes[0]));
    assert(MemoryQueryAttributes((void*)bytes, length, attributes) == OS_EOK);
    for (i = 0; i < pages; i++) {
        bool uncached = (attributes[i] & MEMORY_UNCHACHEABLE) != 0;

        assert(uncached == (cache == GraphicsShmHostCpuCacheUncached));
    }
}

/**
 * A client view token of device storage works as for plain SHM: the client
 * writes through a read and write view, the service reads the bytes. The
 * view has the policy of the storage.
 */
static void
__ClientViewOfDeviceStorage(void)
{
    struct V3dHwFixture              fixture;
    struct GraphicsObjectRef         buffer;
    struct GraphicsClientView        info;
    struct GraphicsTestView          view;
    const struct GraphicsTestClient* client;
    uint8_t                          back[TEST_BUFFER_BYTES];
    enum GraphicsShmHostCpuCache     cache;
    uint32_t                         i;

    for (i = 0; i < 2; i++) {
        cache = i == 0 ? GraphicsShmHostCpuCacheUncached : GraphicsShmHostCpuCacheCached;
        V3dHwStart(&fixture, V3dModelV71);
        client = &fixture.Clients[0];
        g_graphicsDmaHost.DeviceCache = cache;
        (void)__CreateBuffer(&fixture, 1, &buffer);
        assert(GraphicsBufferExportClientView(fixture.Service, &client->Caller, &client->Session, &buffer,
            GraphicsClientViewReadWrite, &info) == OS_EOK);
        GraphicsTestViewSetup(&view, (uuid_t)client->Caller.Principal, &info.Token,
            SHM_ACCESS_READ | SHM_ACCESS_WRITE);
        assert(view.Length == TEST_BUFFER_BYTES);
        __ExpectPolicy(view.Bytes, view.Length, cache);
        assert(GraphicsTestViewBegin(&view, SHMCpuAccessWrite) == OS_EOK);
        memset(view.Bytes, 0x71, view.Length);
        GraphicsTestViewEnd(&view);
        assert(GraphicsBufferRead(fixture.Service, &client->Caller, &client->Session, &buffer, 0, back,
            sizeof(back)) == OS_EOK);
        assert(back[0] == 0x71 && back[sizeof(back) - 1] == 0x71);
        GraphicsTestViewRelease(&view);
        V3dHwStop(&fixture);
    }
}

/** A failed DMACreateStorage fails the creation and leaves nothing behind. */
static void
__CreateFails(void)
{
    struct V3dHwFixture              fixture;
    struct GraphicsObjectRef         buffer;
    const struct GraphicsTestClient* client;
    uint32_t                         live;
    uint32_t                         storage;

    V3dHwStart(&fixture, V3dModelV42);
    client = &fixture.Clients[0];
    live = g_graphicsShmHost.LiveBuffers;
    storage = g_graphicsShmHost.LiveStorage;
    g_graphicsDmaHost.FailCreateStorage = true;
    assert(GraphicsBufferCreate(fixture.Service, &client->Caller, &client->Session, 1, TEST_BUFFER_BYTES,
        &buffer) == OS_EOOM);
    g_graphicsDmaHost.FailCreateStorage = false;
    assert(g_graphicsDmaHost.CreateStorageCalls == 1);
    assert(g_graphicsShmHost.LiveBuffers == live && g_graphicsShmHost.LiveStorage == storage);
    // The creation ID was not taken, so it works now.
    (void)__CreateBuffer(&fixture, 1, &buffer);
    assert(g_graphicsShmHost.LiveStorage == storage + 1);
    V3dHwStop(&fixture);
}

/**
 * The device mapping goes before the storage. A buffer released while its
 * mapping lives keeps its storage. The storage goes once the mapping is
 * released and Unbind has unmapped it, and it is never released while a DMA
 * mapping of it lives (ReleasesWhileMapped).
 */
static void
__DestroyAfterUnmap(void)
{
    struct V3dHwFixture              fixture;
    struct GraphicsObjectRef         buffer;
    struct GraphicsObjectRef         mapping;
    const struct GraphicsTestClient* client;
    uint32_t                         mappings;
    uint32_t                         storage;
    uint32_t                         releases;

    V3dHwStart(&fixture, V3dModelV42);
    client = &fixture.Clients[0];
    mappings = g_graphicsDmaHost.LiveMappings;
    storage = g_graphicsShmHost.LiveStorage;
    (void)__CreateBuffer(&fixture, 1, &buffer);
    mapping = GraphicsTestMapBuffer(fixture.Service, client, 1, &buffer);
    assert(g_graphicsDmaHost.LiveMappings == mappings + 1);

    releases = g_graphicsShmHost.ReleaseCalls;
    assert(GraphicsBufferRelease(fixture.Service, &client->Caller, &client->Session, &buffer) == OS_EOK);
    assert(g_graphicsShmHost.ReleaseCalls == releases);
    assert(g_graphicsShmHost.LiveStorage == storage + 1);

    assert(GraphicsMappingRelease(fixture.Service, &client->Caller, &client->Session, &mapping) == OS_EOK);
    V3dHwSteps(&fixture, 2);
    assert(g_graphicsDmaHost.LiveMappings == mappings);
    assert(g_graphicsShmHost.ReleaseCalls == releases + 1);
    assert(g_graphicsShmHost.LiveStorage == storage);
    assert(g_graphicsShmHost.ReleasesWhileMapped == 0);
    V3dHwStop(&fixture);
}

/**
 * The plain table never reaches the DMA layer, and the device creation
 * checks its arguments.
 */
static void
__PlainStorageAndArguments(void)
{
    const struct GraphicsStorageOps* plain = GraphicsShmStorageOperations();
    struct DMAContext*               context;
    void*                            storage = NULL;
    uint32_t                         calls;

    GraphicsShmHostReset();
    context = GraphicsDmaHostOpen();
    assert(plain->Create(NULL, TEST_BUFFER_BYTES, &storage) == OS_EOK);
    assert(g_graphicsShmHost.CreateCalls == 1 && g_graphicsDmaHost.CreateStorageCalls == 0);
    assert(GraphicsDmaHostStorageCreator(GraphicsShmStorageHandle(storage)->ID) == NULL);
    assert(GraphicsDmaHostStorageCache(GraphicsShmStorageHandle(storage)->ID) == GraphicsShmHostCpuCacheCached);
    assert(plain->Destroy(NULL, storage) == OS_EOK);

    // A size of zero is refused before the DMA layer is called. A missing
    // context gets the DMA layer's own answer. Nothing is created.
    storage = NULL;
    calls = g_graphicsDmaHost.CreateStorageCalls;
    assert(GraphicsShmDeviceStorageCreate(context, 0, &storage) == OS_EINVALPARAMS);
    assert(g_graphicsDmaHost.CreateStorageCalls == calls);
    assert(GraphicsShmDeviceStorageCreate(NULL, TEST_BUFFER_BYTES, &storage) == OS_EINVALPARAMS);
    assert(g_graphicsDmaHost.CreateStorageCalls == calls + 1);
    assert(storage == NULL && g_graphicsShmHost.LiveStorage == 0);

    // A device storage object works with the callbacks of the plain table.
    assert(GraphicsShmDeviceStorageCreate(context, TEST_BUFFER_BYTES + 1, &storage) == OS_EOK);
    assert(GraphicsDmaHostStorageCreator(GraphicsShmStorageHandle(storage)->ID) == context);
    assert(plain->Destroy(NULL, storage) == OS_EOK);
    assert(g_graphicsShmHost.LiveStorage == 0 && g_graphicsShmHost.LiveBuffers == 0);
    GraphicsDmaHostClose(context);
    GraphicsShmHostReset();
}

int
main(void)
{
    __StorageFromOwnContext();
    __SameBehaviourForBothPolicies();
    __ClientViewOfDeviceStorage();
    __CreateFails();
    __DestroyAfterUnmap();
    __PlainStorageAndArguments();
    puts("graphics v3d hardware storage: storage from the backend's own context, the same job and views with "
         "uncached and cached storage, a failed creation, release after unmap and the plain SHM table passed");
    return 0;
}
