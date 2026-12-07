/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * GPU memory of the V3D hardware library on the register model: page table
 * entries after Bind and after Unbind, read back through the bus address the
 * library programmed; Unbind answering busy until its flush has finished;
 * the order of flushes and a flush asked for while one runs; the edges of
 * the address allocator and of the page table entries; and Bind and Unbind
 * failures. Some cases call private functions of the library directly
 * (private.h) and say so.
 */
#include "v3d_hardware_fixture.h"
#include "shm_host.h"
#include "../../modules/graphics/v3d/hardware/private.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

/** Create and map a buffer of a client, filled with a pattern. */
static struct GraphicsObjectRef
__MapPattern(
    _InOut_ struct V3dHwFixture*      fixture,
    _In_    uint64_t                  id,
    _In_    uint64_t                  size,
    _Out_   struct GraphicsObjectRef* bufferOut)
{
    const struct GraphicsTestClient* client = &fixture->Clients[0];
    uint8_t                          bytes[V3D_HW_MAX_BUFFER_BYTES];
    uint64_t                         i;

    assert(size <= sizeof(bytes));
    for (i = 0; i < size; i++) {
        bytes[i] = (uint8_t)(i / 4096 * 16 + i % 7 + 1);
    }
    assert(GraphicsBufferCreate(fixture->Service, &client->Caller, &client->Session, id, size,
        bufferOut) == OS_EOK);
    assert(GraphicsBufferWrite(fixture->Service, &client->Caller, &client->Session, bufferOut, 0, bytes,
        (size_t)size) == OS_EOK);
    return GraphicsTestMapBuffer(fixture->Service, client, id, bufferOut);
}

/** Check that every page of a mapping leads to the buffer's bytes. */
static void
__ExpectMapped(
    _In_    const struct V3dHwFixture* fixture,
    _In_    uint32_t                   address,
    _In_    uint64_t                   size)
{
    uint64_t pages = (size + 4095) / 4096;
    uint64_t i;

    for (i = 0; i < pages; i++) {
        uint32_t entry = V3dModelEntry(&fixture->Model, address + (uint32_t)i * 4096U);
        uint8_t* byte = V3dModelTranslate(&fixture->Model, address + (uint32_t)i * 4096U + 3);

        // Valid and writable, with the page number of a bus address above
        // 4 GiB, which a 32-bit truncation would lose.
        assert((entry & ~MODEL_PTE_FRAME_MASK) == (MODEL_PTE_VALID | MODEL_PTE_WRITEABLE));
        assert((entry & MODEL_PTE_FRAME_MASK) >= 0x200000U);
        assert(byte != NULL && *byte == (uint8_t)(i * 16 + (i * 4096 + 3) % 7 + 1));
    }
    // The page after the buffer is not mapped.
    assert(V3dModelEntry(&fixture->Model, address + (uint32_t)pages * 4096U) == 0);
}

/** Entries after Bind, the flush that follows, and entries after Unbind. */
static void
__BindAndUnbind(void)
{
    struct V3dHwFixture      fixture;
    struct GraphicsObjectRef buffer;
    struct GraphicsObjectRef mapping;
    struct V3dModelWrite     expected[2];
    uint32_t                 writes;
    uint32_t                 address;
    uint32_t                 again;

    V3dHwStart(&fixture, V3dModelV42);
    writes = fixture.Model.WriteCount;
    // Four pages and a bit, over two segments of the DMA model and more.
    mapping = __MapPattern(&fixture, 1, 4 * 4096 + 100, &buffer);
    address = V3dHwAddress(&fixture, 0, &mapping);
    assert(address != 0 && address % 0x20000U == 0);
    __ExpectMapped(&fixture, address, 4 * 4096 + 100);
    // Bind asked for a flush, and it ran at once.
    V3dHwFlushWrites(expected);
    V3dModelExpectWrites(&fixture.Model, writes, expected, 2);
    assert(!GraphicsV3dFlushPending(fixture.Backend));

    writes = fixture.Model.WriteCount;
    assert(GraphicsMappingRelease(fixture.Service, &fixture.Clients[0].Caller, &fixture.Clients[0].Session,
        &mapping) == OS_EOK);
    assert(V3dModelEntry(&fixture.Model, address) == 0);
    assert(V3dModelEntry(&fixture.Model, address + 4 * 4096) == 0);
    V3dModelExpectWrites(&fixture.Model, writes, expected, 2);
    assert(g_graphicsDmaHost.LiveMappings == 1);

    // The addresses are free again: the next mapping gets the same ones.
    mapping = GraphicsTestMapBuffer(fixture.Service, &fixture.Clients[0], 2, &buffer);
    again = V3dHwAddress(&fixture, 0, &mapping);
    assert(again == address);
    V3dHwStop(&fixture);
}

/**
 * Unbind answers busy until the flush that removes its entries has finished.
 * The pages stay mapped for the device until then.
 */
static void
__UnbindWaitsForFlush(void)
{
    struct V3dHwFixture      fixture;
    struct GraphicsObjectRef buffer;
    struct GraphicsObjectRef mapping;
    uint32_t                 address;
    uint32_t                 clears;
    uint32_t                 steps;
    oserr_t                  status;

    V3dHwStart(&fixture, V3dModelV42);
    mapping = __MapPattern(&fixture, 1, 4096, &buffer);
    address = V3dHwAddress(&fixture, 0, &mapping);
    // More busy reads than the immediate polls, so the flush needs later calls.
    fixture.Model.FlushBusyReads = GRAPHICS_V3D_IMMEDIATE_POLLS + 4;
    clears = fixture.Model.TlbClears;
    assert(GraphicsMappingRelease(fixture.Service, &fixture.Clients[0].Caller, &fixture.Clients[0].Session,
        &mapping) == OS_EOK);
    assert(V3dModelEntry(&fixture.Model, address) == 0);
    assert(g_graphicsDmaHost.LiveMappings == 2);
    assert(fixture.Backend->LiveMappings == 1);

    for (steps = 0; g_graphicsDmaHost.LiveMappings == 2; steps++) {
        // While the mapping lives, the flush has not finished.
        assert(fixture.Model.TlbClears == clears || fixture.Model.TlbBusy != 0 || fixture.Model.MmuStuck);
        assert(GraphicsV3dFlushPending(fixture.Backend));
        // Collection reports the busy Unbind it tries again.
        status = V3dHwStep(&fixture);
        assert(status == OS_EOK || status == OS_EBUSY);
        assert(steps < 8);
    }
    assert(steps > 0);
    assert(fixture.Model.TlbClears == clears + 1 && fixture.Model.TlbBusy == 0);
    assert(!GraphicsV3dFlushPending(fixture.Backend));
    assert(fixture.Backend->LiveMappings == 0);
    assert(GraphicsV3dBackendState(fixture.Backend) == GraphicsV3dDeviceRunning);
    V3dHwStop(&fixture);
}

/**
 * Flushes run one after the other. A flush asked for while one runs starts
 * when that one ends, and a job waits until no flush is pending.
 */
static void
__FlushOrder(void)
{
    struct V3dHwFixture       fixture;
    struct GraphicsObjectRef  first;
    struct GraphicsObjectRef  second;
    struct GraphicsObjectRef  completion;
    struct GraphicsV3dScene   scene;
    struct GraphicsV3dTestJob job;
    struct V3dModelWrite      expected[4];
    uint32_t                  writes;
    uint32_t                  cacheWrite;
    uint32_t                  i;

    V3dHwStart(&fixture, V3dModelV42);
    GraphicsV3dTestCreateScene(fixture.Service, &fixture.Clients[0], 1, &scene);
    fixture.Model.FlushBusyReads = GRAPHICS_V3D_IMMEDIATE_POLLS + 4;
    writes = fixture.Model.WriteCount;
    first = GraphicsTestCreateBuffer(fixture.Service, &fixture.Clients[0], 5, 4096, 1);
    (void)GraphicsTestMapBuffer(fixture.Service, &fixture.Clients[0], 5, &first);
    assert(fixture.Backend->Flush.Step == GraphicsV3dFlushCache);
    assert(fixture.Backend->Flush.Requested == fixture.Backend->Flush.Started);
    second = GraphicsTestCreateBuffer(fixture.Service, &fixture.Clients[0], 6, 4096, 2);
    (void)GraphicsTestMapBuffer(fixture.Service, &fixture.Clients[0], 6, &second);
    // The second request waits for the running flush: no new write yet.
    assert(fixture.Backend->Flush.Requested == fixture.Backend->Flush.Started + 1);
    assert(fixture.Model.WriteCount == writes + 1);

    // A job submitted now does not start while a flush is pending. Nothing
    // blocks it in the core, so the submit hands it to the library, which
    // only queues it (private queue). It starts in a later step.
    GraphicsV3dTestSceneJob(&scene, 1, &fixture.Clients[0].Contexts[0], &job);
    assert(V3dHwSubmit(&fixture, 0, &job, &completion) == OS_EOK);
    assert(V3dHwQueued(&fixture) == 1 && fixture.Backend->QueueHead->Step == GraphicsV3dJobQueued);
    assert(fixture.Model.Binning.Starts == 0);
    for (i = 0; GraphicsV3dFlushPending(fixture.Backend); i++) {
        assert(V3dModelFindWrite(&fixture.Model, writes, V3dModelCore, MODEL_CLE_BINNING_END) ==
            fixture.Model.WriteCount);
        assert(V3dHwStep(&fixture) == OS_EOK);
        assert(i < 16);
    }

    // Two whole flushes, one after the other.
    V3dHwFlushWrites(expected);
    V3dHwFlushWrites(&expected[2]);
    cacheWrite = V3dModelFindWrite(&fixture.Model, writes, V3dModelHub, MODEL_MMU_CACHE_CONTROL);
    assert(cacheWrite == writes);
    for (i = 0; i < 4; i++) {
        uint32_t at = V3dModelFindWrite(&fixture.Model, cacheWrite, expected[i].Block, expected[i].Offset);

        assert(at < fixture.Model.WriteCount && fixture.Model.Writes[at].Value == expected[i].Value);
        cacheWrite = at + 1;
    }
    assert(V3dModelFindWrite(&fixture.Model, cacheWrite, V3dModelHub, MODEL_MMU_CACHE_CONTROL) ==
        fixture.Model.WriteCount);
    // The job started only after the second flush had finished.
    assert(V3dHwWait(&fixture, 0, &completion, 32) == OS_EOK);
    assert(V3dModelFindWrite(&fixture.Model, writes, V3dModelCore, MODEL_CLE_BINNING_END) >= cacheWrite);
    assert(V3dModelFindWrite(&fixture.Model, writes, V3dModelCore, MODEL_CLE_BINNING_END) < fixture.Model.WriteCount);
    V3dHwStop(&fixture);
}

/**
 * The address allocator, called directly (private): granule 0 is never
 * handed out, first fit, the last granule, a full space and sizes past it.
 */
static void
__AddressEdges(void)
{
    static struct GraphicsV3dAddressSpace space;
    uint32_t                              first;

    memset(&space, 0, sizeof(space));
    assert(GraphicsV3dAddressTake(&space, 0, &first) == OS_EOOM);
    assert(GraphicsV3dAddressTake(&space, GRAPHICS_V3D_GRANULES, &first) == OS_EOOM);
    assert(GraphicsV3dAddressTake(&space, 1, &first) == OS_EOK && first == 1);
    GraphicsV3dAddressFree(&space, 1, 1);

    // Everything but granule 0 in one run.
    assert(GraphicsV3dAddressTake(&space, GRAPHICS_V3D_GRANULES - 1, &first) == OS_EOK && first == 1);
    assert(GraphicsV3dAddressTake(&space, 1, &first) == OS_EOOM);
    GraphicsV3dAddressFree(&space, 1, GRAPHICS_V3D_GRANULES - 1);

    // A run that ends at the last granule, and nothing after it.
    assert(GraphicsV3dAddressTake(&space, GRAPHICS_V3D_GRANULES - 2, &first) == OS_EOK && first == 1);
    assert(GraphicsV3dAddressTake(&space, 1, &first) == OS_EOK && first == GRAPHICS_V3D_GRANULES - 1);
    assert(GraphicsV3dAddressTake(&space, 1, &first) == OS_EOOM);

    // First fit: a hole of two takes a run of two, not of three.
    GraphicsV3dAddressFree(&space, 100, 2);
    GraphicsV3dAddressFree(&space, 200, 3);
    assert(GraphicsV3dAddressTake(&space, 3, &first) == OS_EOK && first == 200);
    assert(GraphicsV3dAddressTake(&space, 2, &first) == OS_EOK && first == 100);
    assert(GraphicsV3dAddressTake(&space, 1, &first) == OS_EOOM);
    // A run of two over a hole of one and a hole of one does not fit.
    GraphicsV3dAddressFree(&space, 300, 1);
    GraphicsV3dAddressFree(&space, 302, 1);
    assert(GraphicsV3dAddressTake(&space, 2, &first) == OS_EOOM);
    GraphicsV3dAddressFree(&space, 301, 1);
    assert(GraphicsV3dAddressTake(&space, 3, &first) == OS_EOK && first == 300);
}

/**
 * Page table entries, written directly (private): the last bus address an
 * entry can hold, one past it, pages that are not whole, and segments that
 * do not cover the bytes. A refused list leaves no entry behind.
 */
static void
__EntryEdges(void)
{
    struct V3dHwFixture fixture;
    struct DMASegment   segments[2];
    uint32_t            granule = 1000;
    uint32_t*           entries;

    V3dHwStart(&fixture, V3dModelV42);
    entries = &fixture.Backend->Entries[granule * GRAPHICS_V3D_PAGES_PER_GRANULE];

    segments[0] = (struct DMASegment) { .Address = 0x1000, .Length = 0x1000 };
    segments[1] = (struct DMASegment) { .Address = (UINT64_C(1) << 36) - 0x1000, .Length = 0x1000 };
    assert(GraphicsV3dMmuEnter(fixture.Backend, granule, segments, 2, 0x2000) == OS_EOK);
    assert(entries[0] == (0x1U | MODEL_PTE_VALID | MODEL_PTE_WRITEABLE));
    assert(entries[1] == (0xFFFFFFU | MODEL_PTE_VALID | MODEL_PTE_WRITEABLE));
    assert(entries[2] == 0);
    GraphicsV3dMmuClear(fixture.Backend, granule, 2);
    assert(entries[0] == 0 && entries[1] == 0);

    // One page past what an entry holds.
    segments[1].Address = UINT64_C(1) << 36;
    assert(GraphicsV3dMmuEnter(fixture.Backend, granule, segments, 2, 0x2000) == OS_EINVALPARAMS);
    assert(entries[0] == 0 && entries[1] == 0);
    // Pages further up, where a subtraction from the limit would wrap.
    segments[1].Address = (UINT64_C(1) << 36) + 0x1000;
    assert(GraphicsV3dMmuEnter(fixture.Backend, granule, segments, 2, 0x2000) == OS_EINVALPARAMS);
    segments[1].Address = UINT64_C(1) << 40;
    assert(GraphicsV3dMmuEnter(fixture.Backend, granule, segments, 2, 0x2000) == OS_EINVALPARAMS);
    assert(entries[0] == 0 && entries[1] == 0);
    // A segment that runs past it.
    segments[1].Address = (UINT64_C(1) << 36) - 0x1000;
    segments[1].Length = 0x2000;
    assert(GraphicsV3dMmuEnter(fixture.Backend, granule, segments, 2, 0x3000) == OS_EINVALPARAMS);
    assert(entries[0] == 0 && entries[1] == 0);
    // Not whole pages.
    segments[1] = (struct DMASegment) { .Address = 0x3800, .Length = 0x1000 };
    assert(GraphicsV3dMmuEnter(fixture.Backend, granule, segments, 2, 0x2000) == OS_EINVALPARAMS);
    segments[1] = (struct DMASegment) { .Address = 0x3000, .Length = 0x800 };
    assert(GraphicsV3dMmuEnter(fixture.Backend, granule, segments, 2, 0x2000) == OS_EINVALPARAMS);
    // More and fewer bytes than asked for.
    segments[1] = (struct DMASegment) { .Address = 0x3000, .Length = 0x1000 };
    assert(GraphicsV3dMmuEnter(fixture.Backend, granule, segments, 2, 0x1000) == OS_EINVALPARAMS);
    assert(GraphicsV3dMmuEnter(fixture.Backend, granule, segments, 2, 0x3000) == OS_EINVALPARAMS);
    assert(entries[0] == 0 && entries[1] == 0 && entries[2] == 0);
    assert(GraphicsV3dMmuEnter(fixture.Backend, granule, segments, 2, 0x2000) == OS_EOK);
    assert(entries[1] == (0x3U | MODEL_PTE_VALID | MODEL_PTE_WRITEABLE));
    GraphicsV3dMmuClear(fixture.Backend, granule, 2);
    V3dHwStop(&fixture);
}

/** Bind and Unbind failures leave nothing behind and are tried again. */
static void
__Failures(void)
{
    const struct GraphicsTestClient* client;
    struct V3dHwFixture              fixture;
    struct GraphicsObjectRef         buffer;
    struct GraphicsObjectRef         mapping;
    struct GraphicsMappingInfo       info;
    uint32_t                         address;

    V3dHwStart(&fixture, V3dModelV42);
    client = &fixture.Clients[0];
    buffer = GraphicsTestCreateBuffer(fixture.Service, client, 1, 4096, 1);
    g_graphicsDmaHost.FailMap = true;
    assert(GraphicsMappingCreate(fixture.Service, &client->Caller, &client->Session, 1, &buffer, &mapping,
        &info) == OS_EOOM);
    g_graphicsDmaHost.FailMap = false;
    assert(g_graphicsDmaHost.LiveMappings == 1 && fixture.Backend->LiveMappings == 0);

    mapping = GraphicsTestMapBuffer(fixture.Service, client, 1, &buffer);
    address = V3dHwAddress(&fixture, 0, &mapping);
    g_graphicsDmaHost.FailUnmaps = 1;
    assert(GraphicsMappingRelease(fixture.Service, &client->Caller, &client->Session, &mapping) == OS_EOK);
    // The unmap failed after the flush: the mapping and its addresses stay.
    assert(g_graphicsDmaHost.LiveMappings == 2 && fixture.Backend->LiveMappings == 1);
    assert(V3dModelEntry(&fixture.Model, address) == 0);
    assert(GraphicsServiceCollect(fixture.Service) == OS_EOK);
    assert(g_graphicsDmaHost.LiveMappings == 1 && fixture.Backend->LiveMappings == 0);
    V3dHwStop(&fixture);
}

/**
 * A DMA layer that returns segments for more pages than were asked for:
 * Bind refuses the list before it writes past its own entries, so the
 * entries of the next mapping stay, and nothing of the refused buffer stays
 * mapped.
 */
static void
__LongSegmentList(void)
{
    const struct GraphicsTestClient* client;
    struct V3dHwFixture              fixture;
    struct GraphicsObjectRef         buffers[3];
    struct GraphicsObjectRef         mappings[3];
    struct GraphicsMappingInfo       info;
    uint32_t                         first;
    uint32_t                         neighbour;
    uint32_t                         entries[2];
    uint32_t                         dmaMappings;

    V3dHwStart(&fixture, V3dModelV42);
    client = &fixture.Clients[0];
    buffers[0] = GraphicsTestCreateBuffer(fixture.Service, client, 1, 4096, 1);
    buffers[1] = GraphicsTestCreateBuffer(fixture.Service, client, 2, 4096, 2);
    buffers[2] = GraphicsTestCreateBuffer(fixture.Service, client, 3, 4096, 3);
    mappings[0] = GraphicsTestMapBuffer(fixture.Service, client, 1, &buffers[0]);
    mappings[1] = GraphicsTestMapBuffer(fixture.Service, client, 2, &buffers[1]);
    first = V3dHwAddress(&fixture, 0, &mappings[0]);
    neighbour = V3dHwAddress(&fixture, 0, &mappings[1]);
    // The neighbour's granule follows the first one directly.
    assert(neighbour == first + 0x20000U);
    entries[0] = V3dModelEntry(&fixture.Model, neighbour);
    entries[1] = V3dModelEntry(&fixture.Model, neighbour + 4096);
    assert(GraphicsMappingRelease(fixture.Service, &client->Caller, &client->Session, &mappings[0]) == OS_EOK);
    dmaMappings = g_graphicsDmaHost.LiveMappings;

    // One page asked for, segments for 40 more: past the granule of 32 pages.
    g_graphicsDmaHost.ExtraPages = 40;
    assert(GraphicsMappingCreate(fixture.Service, &client->Caller, &client->Session, 3, &buffers[2],
        &mappings[2], &info) != OS_EOK);
    assert(V3dModelEntry(&fixture.Model, neighbour) == entries[0]);
    assert(V3dModelEntry(&fixture.Model, neighbour + 4096) == entries[1]);
    assert(V3dModelEntry(&fixture.Model, first) == 0);
    assert(g_graphicsDmaHost.LiveMappings == dmaMappings && fixture.Backend->LiveMappings == 1);

    // The same buffer maps at the freed addresses once the list is right.
    mappings[2] = GraphicsTestMapBuffer(fixture.Service, client, 4, &buffers[2]);
    assert(V3dHwAddress(&fixture, 0, &mappings[2]) == first);
    V3dHwStop(&fixture);
}

int
main(void)
{
    __BindAndUnbind();
    __UnbindWaitsForFlush();
    __FlushOrder();
    __AddressEdges();
    __EntryEdges();
    __Failures();
    __LongSegmentList();
    puts("graphics v3d hardware memory: page table entries, unbind after its flush, flush order, "
         "address and entry edges, failures and a segment list longer than the buffer passed");
    return 0;
}
