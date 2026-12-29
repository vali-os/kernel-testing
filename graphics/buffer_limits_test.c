/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * The buffer limits at their upper bounds. A service may have 4096 buffers in
 * a session, each of at most 256 MiB, and one past either bound is refused. A
 * session fills its buffer and mapping tables, and creation retries and slot
 * reuse work at the highest slots. One buffer larger than 16 MiB, the old
 * bound, is mapped, viewed by the client and written by a job. The test GPU
 * allocator that the full tables need is checked for separate ranges too.
 *
 * The numbers are written out here instead of using the constants of
 * types.h, so that a changed bound fails this test.
 */
#include "job_fixture.h"
#include "view_client.h"
#include <ddk/graphics/client_view.h>
#include <ddk/graphics/shm_storage.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>

#define TEST_MAX_BUFFERS      4096U
#define TEST_MAX_BUFFER_BYTES UINT64_C(268435456)
// Bytes of each buffer while the tables are filled. A mapping covers whole
// pages, so each one takes one page of the test GPU address space.
#define TEST_SMALL_BYTES      64U
// A 4K render target with four bytes for each pixel: 3840 x 2160 x 4 bytes,
// 7.9 times the old bound of 16 MiB. The host model keeps SHM storage in a
// memfd that has no pages until they are written, so the size costs nothing.
#define TEST_TARGET_BYTES     UINT64_C(33177600)
// The job writes the last page of the render target.
#define TEST_PAGE_BYTES       4096U
#define TEST_FILL_VALUE       0x5AU

/** The test core limits used to fill the tables. Bytes never limit here. */
static struct GraphicsResourceLimits
__TableLimits(void)
{
    struct GraphicsResourceLimits limits = {
        .MaxBuffers = TEST_MAX_BUFFERS,
        .MaxJobs = 8,
        .MaxBufferBytes = TEST_PAGE_BYTES,
        .MaxSessionBytes = (uint64_t)TEST_MAX_BUFFERS * TEST_PAGE_BYTES,
        .MaxJobAccesses = 4,
        .MaxJobDependencies = 2
    };

    return limits;
}

static oserr_t
__TryCreate(
    _In_    const struct GraphicsResourceLimits* limits)
{
    struct GraphicsTestBackend backend = { 0 };
    struct GraphicsService*    service;
    struct GraphicsDeviceInfo  info;
    oserr_t                    status;

    status = GraphicsTestCreateWithLimits(&backend, 1, 1, limits, &service);
    if (status != OS_EOK) {
        return status;
    }
    GraphicsServiceDescribe(service, &info);
    assert(info.Resources.MaxBuffers == limits->MaxBuffers);
    assert(info.Resources.MaxBufferBytes == limits->MaxBufferBytes);
    assert(info.Resources.MaxSessionBytes == limits->MaxSessionBytes);
    GraphicsTestDestroy(service, &backend);
    return OS_EOK;
}

/**
 * The upper bounds are accepted together, also with the largest session byte
 * limit they allow. That limit is 2^40 bytes, so it is only right when the
 * product is computed in 64 bits. One past each bound is refused.
 */
static void
__Bounds(void)
{
    struct GraphicsResourceLimits limits = {
        .MaxBuffers = TEST_MAX_BUFFERS,
        .MaxJobs = 8,
        .MaxBufferBytes = TEST_MAX_BUFFER_BYTES,
        .MaxSessionBytes = TEST_MAX_BUFFER_BYTES * TEST_MAX_BUFFERS,
        .MaxJobAccesses = 4,
        .MaxJobDependencies = 2
    };

    assert(__TryCreate(&limits) == OS_EOK);

    limits.MaxSessionBytes++;
    assert(__TryCreate(&limits) == OS_EINVALPARAMS);
    limits.MaxSessionBytes = TEST_MAX_BUFFER_BYTES;

    limits.MaxBuffers = TEST_MAX_BUFFERS + 1;
    assert(__TryCreate(&limits) == OS_EINVALPARAMS);
    limits.MaxBuffers = TEST_MAX_BUFFERS;

    limits.MaxBufferBytes = TEST_MAX_BUFFER_BYTES + 1;
    limits.MaxSessionBytes = TEST_MAX_BUFFER_BYTES + 1;
    assert(__TryCreate(&limits) == OS_EINVALPARAMS);
}

/** A session that holds TEST_MAX_BUFFERS buffers, each with its mapping. */
struct __FullSession {
    struct GraphicsTestBackend Backend;
    struct GraphicsService*    Service;
    struct GraphicsTestClient  Client;
    struct GraphicsObjectRef   Buffers[TEST_MAX_BUFFERS];
    struct GraphicsObjectRef   Mappings[TEST_MAX_BUFFERS];
    struct GraphicsMappingInfo Infos[TEST_MAX_BUFFERS];
};

// Too large for the stack of a test under the address sanitizer.
static struct __FullSession g_full;

static oserr_t
__CreateBuffer(
    _In_    uint64_t                  creationId,
    _In_    uint64_t                  size,
    _Out_   struct GraphicsObjectRef* bufferOut)
{
    return GraphicsBufferCreate(g_full.Service, &g_full.Client.Caller, &g_full.Client.Session,
        creationId, size, bufferOut);
}

static oserr_t
__CreateMapping(
    _In_    uint64_t                        creationId,
    _In_    const struct GraphicsObjectRef* buffer,
    _Out_   struct GraphicsObjectRef*       mappingOut,
    _Out_   struct GraphicsMappingInfo*     infoOut)
{
    return GraphicsMappingCreate(g_full.Service, &g_full.Client.Caller, &g_full.Client.Session,
        creationId, buffer, mappingOut, infoOut);
}

/** Release a mapping and then its buffer. No job uses them, so both go at once. */
static void
__Release(
    _In_    uint32_t index)
{
    assert(GraphicsMappingRelease(g_full.Service, &g_full.Client.Caller, &g_full.Client.Session,
        &g_full.Mappings[index]) == OS_EOK);
    assert(GraphicsBufferRelease(g_full.Service, &g_full.Client.Caller, &g_full.Client.Session,
        &g_full.Buffers[index]) == OS_EOK);
}

/**
 * Buffer i has creation ID i + 1, and so has its mapping. Each one takes the
 * lowest free slot, so it gets slot i + 1. The test allocator hands out the
 * lowest free page range, so the mapping addresses rise and never overlap.
 */
static void
__FillTables(void)
{
    struct GraphicsResourceLimits limits = __TableLimits();
    uint32_t                      i;

    memset(&g_full, 0, sizeof(g_full));
    assert(GraphicsTestCreateWithLimits(&g_full.Backend, 2, 1, &limits, &g_full.Service) == OS_EOK);
    GraphicsTestOpenClient(g_full.Service, 7, &g_full.Client);
    for (i = 0; i < TEST_MAX_BUFFERS; i++) {
        assert(__CreateBuffer(i + 1, TEST_SMALL_BYTES, &g_full.Buffers[i]) == OS_EOK);
        assert(g_full.Buffers[i].Slot == i + 1);
    }
    for (i = 0; i < TEST_MAX_BUFFERS; i++) {
        assert(__CreateMapping(i + 1, &g_full.Buffers[i], &g_full.Mappings[i], &g_full.Infos[i]) == OS_EOK);
        assert(g_full.Mappings[i].Slot == i + 1);
        assert(g_full.Infos[i].Address != 0 && g_full.Infos[i].Length == TEST_SMALL_BYTES);
        if (i != 0) {
            assert(g_full.Infos[i].Address >= g_full.Infos[i - 1].Address + TEST_PAGE_BYTES);
        }
    }
    assert(g_full.Backend.Memory.LiveBuffers == TEST_MAX_BUFFERS);
    assert(g_full.Backend.Gpu.LiveMappings == TEST_MAX_BUFFERS);
}

/**
 * With every slot in use, a new buffer is refused with OS_EBUSY before any
 * storage is made, and it uses no creation ID. A new mapping cannot find the
 * mapping table full, because every mapping holds a buffer of its own. With
 * every buffer mapped, the next mapping is refused with OS_EBUSY by the rule
 * of one mapping per buffer, before Bind is called.
 */
static void
__FullTablesRefuse(void)
{
    struct GraphicsObjectRef   reference;
    struct GraphicsMappingInfo info;
    uint32_t                   creates = g_full.Backend.Memory.CreateCalls;
    uint32_t                   binds = g_full.Backend.Gpu.BindCalls;

    assert(__CreateBuffer(TEST_MAX_BUFFERS + 1, TEST_SMALL_BYTES, &reference) == OS_EBUSY);
    assert(__CreateMapping(TEST_MAX_BUFFERS + 1, &g_full.Buffers[TEST_MAX_BUFFERS - 1], &reference,
        &info) == OS_EBUSY);
    assert(g_full.Backend.Memory.CreateCalls == creates);
    assert(g_full.Backend.Gpu.BindCalls == binds);
    assert(g_full.Backend.Memory.LiveBuffers == TEST_MAX_BUFFERS);
    assert(g_full.Backend.Gpu.LiveMappings == TEST_MAX_BUFFERS);
}

/**
 * Retries of the last buffer and the last mapping, in the highest slot. A
 * retry must find its slot even when it is the last one searched, and also
 * while the tables are full.
 */
static void
__RetriesAtHighSlots(void)
{
    uint32_t                   last = TEST_MAX_BUFFERS - 1;
    struct GraphicsObjectRef   reference;
    struct GraphicsMappingInfo info;

    assert(__CreateBuffer(TEST_MAX_BUFFERS, TEST_SMALL_BYTES, &reference) == OS_EOK);
    assert(GraphicsObjectRefEqual(&reference, &g_full.Buffers[last]));
    assert(__CreateBuffer(TEST_MAX_BUFFERS, TEST_SMALL_BYTES * 2, &reference) == OS_EPROTOCOL);
    assert(__CreateMapping(TEST_MAX_BUFFERS, &g_full.Buffers[last], &reference, &info) == OS_EOK);
    assert(GraphicsObjectRefEqual(&reference, &g_full.Mappings[last]));
    assert(info.Address == g_full.Infos[last].Address);
    assert(__CreateMapping(TEST_MAX_BUFFERS, &g_full.Buffers[0], &reference, &info) == OS_EPROTOCOL);
    assert(g_full.Backend.Memory.LiveBuffers == TEST_MAX_BUFFERS);
    assert(g_full.Backend.Gpu.LiveMappings == TEST_MAX_BUFFERS);
}

/**
 * Release the buffer and mapping in slot 4001 and in the last slot. New ones
 * take those slots with new generations, and the old IDs are refused. The ID
 * that the full table refused was never used, so it is the next one.
 */
static void
__ReuseSlots(void)
{
    uint32_t                   indexes[2] = { 4000, TEST_MAX_BUFFERS - 1 };
    struct GraphicsObjectRef   buffer;
    struct GraphicsObjectRef   mapping;
    struct GraphicsObjectRef   reference;
    struct GraphicsMappingInfo info;
    uint64_t                   creationId;
    uint32_t                   index;
    uint32_t                   i;

    for (i = 0; i < 2; i++) {
        index = indexes[i];
        creationId = TEST_MAX_BUFFERS + 1 + i;
        __Release(index);
        assert(g_full.Backend.Memory.LiveBuffers == TEST_MAX_BUFFERS - 1);
        assert(g_full.Backend.Gpu.LiveMappings == TEST_MAX_BUFFERS - 1);
        assert(__CreateBuffer(index + 1, TEST_SMALL_BYTES, &reference) == OS_ENOENT);
        assert(__CreateMapping(index + 1, &g_full.Buffers[0], &reference, &info) == OS_ENOENT);

        assert(__CreateBuffer(creationId, TEST_SMALL_BYTES, &buffer) == OS_EOK);
        assert(buffer.Slot == index + 1 && buffer.Generation != g_full.Buffers[index].Generation);
        assert(__CreateMapping(creationId, &buffer, &mapping, &info) == OS_EOK);
        assert(mapping.Slot == index + 1 && mapping.Generation != g_full.Mappings[index].Generation);
        assert(info.Address == g_full.Infos[index].Address);

        // The new IDs are now the last ones. Their retries search to the slot.
        assert(__CreateBuffer(creationId, TEST_SMALL_BYTES, &reference) == OS_EOK);
        assert(GraphicsObjectRefEqual(&reference, &buffer));
        assert(__CreateMapping(creationId, &buffer, &reference, &info) == OS_EOK);
        assert(GraphicsObjectRefEqual(&reference, &mapping));
        g_full.Buffers[index] = buffer;
        g_full.Mappings[index] = mapping;
    }
    assert(g_full.Backend.Memory.LiveBuffers == TEST_MAX_BUFFERS);
    assert(g_full.Backend.Gpu.LiveMappings == TEST_MAX_BUFFERS);
}

/** A job names the mappings in the first, a middle and the last slot. */
static void
__JobAtHighSlots(void)
{
    struct GraphicsTestJob   job;
    struct GraphicsObjectRef completion;

    GraphicsTestJobInit(&job, 1, &g_full.Client.Contexts[0]);
    GraphicsTestJobAccess(&job, &g_full.Mappings[0], GraphicsAccessRead);
    GraphicsTestJobAccess(&job, &g_full.Mappings[4000], GraphicsAccessWrite);
    GraphicsTestJobAccess(&job, &g_full.Mappings[TEST_MAX_BUFFERS - 1], GraphicsAccessWrite);
    assert(GraphicsTestSubmitOrderJob(g_full.Service, &g_full.Client, &job, 1, &completion) == OS_EOK);
    assert(GraphicsTestMappingJobs(g_full.Service, &g_full.Client, &g_full.Mappings[TEST_MAX_BUFFERS - 1]) == 1);
    assert(GraphicsTestAdvance(&g_full.Backend, g_full.Service, 3) == OS_EOK);
    GraphicsTestExpectCompletion(g_full.Service, &g_full.Client, &completion, OS_EOK, OS_EOK);
    assert(g_full.Backend.Execution.PreparedCount == 3);
    assert(g_full.Backend.Execution.Prepared[2].GpuAddress == g_full.Infos[TEST_MAX_BUFFERS - 1].Address);
    assert(GraphicsTestMappingJobs(g_full.Service, &g_full.Client, &g_full.Mappings[TEST_MAX_BUFFERS - 1]) == 0);
}

static void
__FullSession(void)
{
    __FillTables();
    __FullTablesRefuse();
    __RetriesAtHighSlots();
    __ReuseSlots();
    __JobAtHighSlots();
    GraphicsTestDestroy(g_full.Service, &g_full.Backend);
}

/**
 * A 4K render target in native SHM storage: created, mapped, exported as a
 * client view, and written by a job through its mapping. The job writes the
 * last page, past the old bound of 16 MiB, and the client reads it there.
 * A buffer of exactly 256 MiB is accepted too, and one byte more is refused.
 */
static void
__LargeBuffer(void)
{
    struct GraphicsResourceLimits limits = {
        .MaxBuffers = 4,
        .MaxJobs = 8,
        .MaxBufferBytes = TEST_MAX_BUFFER_BYTES,
        .MaxSessionBytes = TEST_MAX_BUFFER_BYTES * 2,
        .MaxJobAccesses = 4,
        .MaxJobDependencies = 2
    };
    struct GraphicsTestBackend backend = { 0 };
    struct GraphicsService*    service;
    struct GraphicsTestClient  client;
    struct GraphicsObjectRef   largest;
    struct GraphicsObjectRef   target;
    struct GraphicsObjectRef   mapping;
    struct GraphicsObjectRef   completion;
    struct GraphicsMappingInfo info;
    struct GraphicsBufferInfo  bufferInfo;
    struct GraphicsClientView  clientView;
    struct GraphicsTestView    view;
    struct GraphicsTestJob     job;
    struct GraphicsTestFill    fill = { 0 };
    uint64_t                   offset = TEST_TARGET_BYTES - TEST_PAGE_BYTES;
    uint32_t                   i;

    GraphicsShmHostReset();
    backend.Storage = GraphicsShmStorageOperations();
    assert(GraphicsTestCreateWithLimits(&backend, 3, 1, &limits, &service) == OS_EOK);
    GraphicsTestOpenClient(service, 42, &client);

    assert(GraphicsBufferCreate(service, &client.Caller, &client.Session, 1, TEST_MAX_BUFFER_BYTES,
        &largest) == OS_EOK);
    assert(GraphicsBufferCreate(service, &client.Caller, &client.Session, 2, TEST_MAX_BUFFER_BYTES + 1,
        &target) == OS_EINVALPARAMS);
    assert(GraphicsBufferRelease(service, &client.Caller, &client.Session, &largest) == OS_EOK);
    assert(g_graphicsShmHost.LiveStorage == 0);

    assert(GraphicsBufferCreate(service, &client.Caller, &client.Session, 2, TEST_TARGET_BYTES,
        &target) == OS_EOK);
    assert(GraphicsBufferQuery(service, &client.Caller, &client.Session, &target, &bufferInfo) == OS_EOK);
    assert(bufferInfo.Size == TEST_TARGET_BYTES);
    assert(GraphicsMappingCreate(service, &client.Caller, &client.Session, 1, &target, &mapping,
        &info) == OS_EOK);
    assert(info.Address != 0 && info.Length == TEST_TARGET_BYTES);
    assert(info.Address + info.Length <= GRAPHICS_TEST_GPU_LIMIT);
    assert(GraphicsBufferExportClientView(service, &client.Caller, &client.Session, &target,
        GraphicsClientViewReadWrite, &clientView) == OS_EOK);
    assert(clientView.Size == TEST_TARGET_BYTES);
    assert(clientView.Token.Options.Data.SHM.Length >= TEST_TARGET_BYTES);
    GraphicsTestViewSetup(&view, (uuid_t)client.Caller.Principal, &clientView.Token,
        SHM_ACCESS_READ | SHM_ACCESS_WRITE);

    GraphicsTestJobInit(&job, 1, &client.Contexts[0]);
    GraphicsTestJobAccess(&job, &mapping, GraphicsAccessWrite);
    fill.Value = TEST_FILL_VALUE;
    fill.Offset = offset;
    fill.Length = TEST_PAGE_BYTES;
    assert(GraphicsTestSubmit(service, &client.Caller, &client.Session, &job.Request, &fill,
        &completion) == OS_EOK);
    assert(backend.Execution.Prepared[0].Size == TEST_TARGET_BYTES);
    assert(backend.Execution.Prepared[0].GpuAddress == info.Address);
    assert(GraphicsTestAdvance(&backend, service, 3) == OS_EOK);
    GraphicsTestExpectCompletion(service, &client, &completion, OS_EOK, OS_EOK);

    assert(GraphicsTestViewBegin(&view, SHMCpuAccessRead) == OS_EOK);
    for (i = 0; i < TEST_PAGE_BYTES; i++) {
        assert(view.Bytes[offset + i] == TEST_FILL_VALUE);
    }
    assert(view.Bytes[offset - 1] == 0);
    GraphicsTestViewEnd(&view);
    GraphicsTestViewRelease(&view);
    GraphicsTestDestroy(service, &backend);
    assert(g_graphicsShmHost.LiveBuffers == 0 && g_graphicsShmHost.LiveExports == 0);
    assert(g_graphicsShmHost.LiveSessions == 0 && g_graphicsShmHost.LiveStorage == 0);
}

/**
 * The test GPU allocator must give separate ranges also when its records are
 * no longer in address order, as after the reuse below. The full tables above
 * depend on it. Each step names the lowest free record and the lowest free
 * page range, with P the address of the first mapping and a page as unit:
 * 1. Three one-page mappings at P, P + 1 and P + 2, then the first two go.
 * 2. Three pages do not fit at P, so they go to P + 3 in the first record.
 * 3. One page goes to P in the second record.
 * 4. Two pages do not fit at P + 1. The candidate moves past the second and
 *    the third record to P + 3, which the first record holds, so the search
 *    must look at the first record again. They go to P + 6.
 */
static void
__SeparateAddressesAfterReuse(void)
{
    struct GraphicsResourceLimits limits = {
        .MaxBuffers = 8,
        .MaxJobs = 8,
        .MaxBufferBytes = 3 * TEST_PAGE_BYTES,
        .MaxSessionBytes = 8 * 3 * TEST_PAGE_BYTES,
        .MaxJobAccesses = 4,
        .MaxJobDependencies = 2
    };
    uint64_t                   sizes[6] = { 1, 1, 1, 3, 1, 2 };
    struct GraphicsTestBackend backend = { 0 };
    struct GraphicsService*    service;
    struct GraphicsTestClient  client;
    struct GraphicsObjectRef   buffers[6];
    struct GraphicsObjectRef   mappings[6];
    struct GraphicsMappingInfo infos[6];
    uint64_t                   first;
    uint32_t                   i;

    assert(GraphicsTestCreateWithLimits(&backend, 4, 1, &limits, &service) == OS_EOK);
    GraphicsTestOpenClient(service, 9, &client);
    for (i = 0; i < 6; i++) {
        assert(GraphicsBufferCreate(service, &client.Caller, &client.Session, i + 1,
            sizes[i] * TEST_PAGE_BYTES, &buffers[i]) == OS_EOK);
        assert(GraphicsMappingCreate(service, &client.Caller, &client.Session, i + 1, &buffers[i],
            &mappings[i], &infos[i]) == OS_EOK);
        if (i == 2) {
            assert(GraphicsMappingRelease(service, &client.Caller, &client.Session, &mappings[0]) == OS_EOK);
            assert(GraphicsMappingRelease(service, &client.Caller, &client.Session, &mappings[1]) == OS_EOK);
        }
    }
    first = infos[0].Address;
    assert(infos[2].Address == first + 2 * TEST_PAGE_BYTES);
    assert(infos[3].Address == first + 3 * TEST_PAGE_BYTES);
    assert(infos[4].Address == first);
    assert(infos[5].Address == first + 6 * TEST_PAGE_BYTES);
    GraphicsTestDestroy(service, &backend);
}

int
main(void)
{
    __Bounds();
    __SeparateAddressesAfterReuse();
    __FullSession();
    __LargeBuffer();
    puts("buffer limits: the upper bounds, full buffer and mapping tables, retries and reuse at "
         "high slots, separate test GPU ranges after reuse, and a buffer larger than 16 MiB passed");
    return 0;
}
