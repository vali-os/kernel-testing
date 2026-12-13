/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * Host model of the DDK DMA calls, on top of the host SHM model. See
 * dma_host.h for what it models.
 */
#define _GNU_SOURCE
#include "dma_host.h"
#include "shm_host_private.h"
#include <os/handle.h>
#include <os/memory.h>
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#define __PAGE UINT64_C(0x1000)
// Device addresses of allocations and of persistent mappings. Both lie
// above 4 GiB and below 2^36, the most a V3D page table entry can hold.
#define __BUFFER_BASE  UINT64_C(0x300000000)
#define __MAPPING_BASE UINT64_C(0x200000000)
// A segment of a persistent mapping covers two pages and is followed by a
// gap of one page.
#define __SEGMENT_PAGES 2U
#define __SEGMENT_STRIDE (3U * __PAGE)
// Live allocations and mappings the model keeps track of at once.
#define __CAPACITY 2048U
// Contexts that take turns, see GraphicsDmaHostOpen.
#define __CONTEXTS 2U

struct DMAContext {
    uint32_t Open;
};

struct DMABuffer {
    void*             Data;
    size_t            Size;
    struct DMASegment Segment;
};

/**
 * One persistent mapping.
 * Storage: The storage, with one reference held by the mapping.
 * Cpu: The model's own CPU mapping of the mapped bytes, for translation.
 * Base: Device address of the first segment.
 * Uses: Active device uses.
 */
struct DMAMapping {
    struct GraphicsShmHostStorage* Storage;
    size_t                         Offset;
    size_t                         Length;
    enum DMADirection              Direction;
    void*                          Cpu;
    uint64_t                       Base;
    struct DMASegment*             Segments;
    uint32_t                       SegmentCount;
    uint32_t                       Uses;
};

struct GraphicsDmaHostState g_graphicsDmaHost;

static struct DMAContext  g_contexts[__CONTEXTS];
static uint32_t           g_nextContext;
static struct DMABuffer*  g_buffers[__CAPACITY];
static struct DMAMapping* g_mappings[__CAPACITY];
static uint64_t           g_nextBuffer;
static uint64_t           g_nextMapping;

/** @brief Check that a context is the one open context of the model. */
static void
__ExpectOpen(
    _In_    const struct DMAContext* context)
{
    assert(context != NULL && context >= &g_contexts[0] && context < &g_contexts[__CONTEXTS]);
    assert(context->Open == 1);
}

struct DMAContext*
GraphicsDmaHostOpen(void)
{
    struct DMAContext* context = &g_contexts[g_nextContext];
    uint32_t           i;

    for (i = 0; i < __CONTEXTS; i++) {
        assert(g_contexts[i].Open == 0);
    }
    assert(g_graphicsDmaHost.LiveBuffers == 0 && g_graphicsDmaHost.LiveMappings == 0);
    memset(&g_graphicsDmaHost, 0, sizeof(g_graphicsDmaHost));
    // The GPU of the Raspberry Pi does not see the CPU cache.
    g_graphicsDmaHost.DeviceCache = GraphicsShmHostCpuCacheUncached;
    g_nextBuffer = __BUFFER_BASE;
    g_nextMapping = __MAPPING_BASE;
    g_nextContext = (g_nextContext + 1U) % __CONTEXTS;
    context->Open = 1;
    return context;
}

void
GraphicsDmaHostClose(
    _In_    struct DMAContext* context)
{
    __ExpectOpen(context);
    assert(g_graphicsDmaHost.LiveBuffers == 0 && g_graphicsDmaHost.LiveMappings == 0);
    assert(g_graphicsDmaHost.ActiveUses == 0);
    context->Open = 0;
}

static void
__Track(
    _InOut_ void**  table,
    _In_    void*   entry)
{
    uint32_t i;

    for (i = 0; i < __CAPACITY; i++) {
        if (table[i] == NULL) {
            table[i] = entry;
            return;
        }
    }
    assert(0 && "the DMA model is out of entries");
}

static void
__Untrack(
    _InOut_ void**  table,
    _In_    void*   entry)
{
    uint32_t i;

    for (i = 0; i < __CAPACITY; i++) {
        if (table[i] == entry) {
            table[i] = NULL;
            return;
        }
    }
    assert(0 && "unknown DMA model entry");
}

oserr_t
DMAAllocate(
    _In_    struct DMAContext*            context,
    _In_    const struct DMARequirements* requirements,
    _InOut_ struct DMABuffer**            bufferOut)
{
    struct DMABuffer* buffer;
    size_t            size;

    __ExpectOpen(context);
    assert(*bufferOut == NULL && requirements->Length != 0);
    assert(requirements->Alignment <= __PAGE);
    if (g_graphicsDmaHost.FailAllocate) {
        return OS_EOOM;
    }
    size = (requirements->Length + __PAGE - 1) & ~(size_t)(__PAGE - 1);
    buffer = calloc(1, sizeof(*buffer));
    assert(buffer != NULL);
    buffer->Data = aligned_alloc(__PAGE, size);
    assert(buffer->Data != NULL);
    memset(buffer->Data, 0, size);
    buffer->Size = size;
    buffer->Segment.Address = g_nextBuffer;
    buffer->Segment.Length = size;
    // A page of gap after each allocation.
    g_nextBuffer += size + __PAGE;
    __Track((void**)g_buffers, buffer);
    g_graphicsDmaHost.LiveBuffers++;
    *bufferOut = buffer;
    return OS_EOK;
}

void*
DMABufferData(
    _In_ const struct DMABuffer* buffer)
{
    return buffer->Data;
}

size_t
DMABufferSize(
    _In_ const struct DMABuffer* buffer)
{
    return buffer->Size;
}

const struct DMASegment*
DMABufferSegments(
    _In_  const struct DMABuffer* buffer,
    _Out_ uint32_t*               countOut)
{
    *countOut = 1;
    return &buffer->Segment;
}

oserr_t
DMAFree(
    _InOut_ struct DMABuffer** buffer)
{
    if (buffer == NULL || *buffer == NULL) {
        return OS_EOK;
    }
    if (g_graphicsDmaHost.FailFrees > 0) {
        g_graphicsDmaHost.FailFrees--;
        return OS_EDEVFAULT;
    }
    __Untrack((void**)g_buffers, *buffer);
    free((*buffer)->Data);
    free(*buffer);
    *buffer = NULL;
    g_graphicsDmaHost.LiveBuffers--;
    return OS_EOK;
}

/** @brief Fill lines of new storage with the stale byte, see StaleLines. */
static void
__WriteStaleLines(
    _InOut_ SHMHandle_t* storage)
{
    uint8_t* bytes = storage->Buffer;
    size_t   offset;
    uint32_t i;

    for (i = 0; i < g_graphicsDmaHost.StaleLines; i++) {
        offset = ((size_t)i * GRAPHICS_DMA_HOST_STALE_STRIDE) % storage->Length;
        offset -= offset % GRAPHICS_DMA_HOST_LINE_BYTES;
        memset(bytes + offset, GRAPHICS_DMA_HOST_STALE_BYTE, GRAPHICS_DMA_HOST_LINE_BYTES);
    }
    g_graphicsDmaHost.StaleLines = 0;
}

oserr_t
DMACreateStorage(
    _In_  struct DMAContext* context,
    _In_  size_t             size,
    _Out_ OSHandle_t*        handleOut)
{
    SHMHandle_t* storage;
    size_t       pageSize = MemoryPageSize();

    g_graphicsDmaHost.CreateStorageCalls++;
    // The same argument checks as the DDK. The service passes a whole number
    // of pages itself.
    if (context == NULL || handleOut == NULL || size == 0) {
        return OS_EINVALPARAMS;
    }
    __ExpectOpen(context);
    assert(size % pageSize == 0);
    if (g_graphicsDmaHost.FailCreateStorage) {
        return OS_EOOM;
    }
    storage = calloc(1, sizeof(*storage));
    assert(storage != NULL);
    GraphicsShmHostCreate(size, g_graphicsDmaHost.DeviceCache, context, storage);
    __WriteStaleLines(storage);
    g_graphicsDmaHost.LastStorage = storage->ID;
    // Wrapped as the DDK does, so SHMRelease detaches the attachment and frees
    // the payload.
    assert(OSHandleWrap(storage->ID, OSHANDLE_SHM, storage, true, handleOut) == OS_EOK);
    return OS_EOK;
}

const struct DMAContext*
GraphicsDmaHostStorageCreator(
    _In_    uuid_t handleId)
{
    struct GraphicsShmHostAttachment* attachment;

    assert(GraphicsShmHostFindAttachment(handleId, &attachment) == OS_EOK);
    return attachment->Storage->Creator;
}

enum GraphicsShmHostCpuCache
GraphicsDmaHostStorageCache(
    _In_    uuid_t handleId)
{
    struct GraphicsShmHostAttachment* attachment;

    assert(GraphicsShmHostFindAttachment(handleId, &attachment) == OS_EOK);
    return attachment->Storage->CpuCache;
}

oserr_t
DMAMapSHMPersistent(
    _In_    struct DMAContext*               context,
    _In_    const OSHandle_t*                buffer,
    _In_    size_t                           offset,
    _In_    size_t                           length,
    _In_    enum DMADirection                direction,
    _In_    const struct DMAMapRequirements* requirements,
    _InOut_ struct DMAMapping**              mappingOut)
{
    struct GraphicsShmHostAttachment* attachment;
    struct DMAMapping*                mapping;
    uint32_t                          pages;
    uint32_t                          i;
    oserr_t                           status;

    __ExpectOpen(context);
    assert(*mappingOut == NULL);
    if (length == 0 || (offset % __PAGE) != 0 || (length % __PAGE) != 0) {
        return OS_EINVALPARAMS;
    }
    // The model's segments are page aligned, which meets every requirement
    // up to a page.
    assert(requirements == NULL || (requirements->AddressAlignment <= __PAGE &&
        requirements->LengthAlignment <= __PAGE));
    status = GraphicsShmHostFindAttachment(buffer->ID, &attachment);
    if (status != OS_EOK) {
        return status;
    }
    if (!GraphicsShmHostRangeInside(attachment->Length, offset, length)) {
        return OS_EINVALPARAMS;
    }
    if (g_graphicsDmaHost.FailMap) {
        return OS_EOOM;
    }

    pages = (uint32_t)(length / __PAGE) + g_graphicsDmaHost.ExtraPages;
    g_graphicsDmaHost.ExtraPages = 0;
    mapping = calloc(1, sizeof(*mapping));
    assert(mapping != NULL);
    mapping->SegmentCount = (pages + __SEGMENT_PAGES - 1) / __SEGMENT_PAGES;
    mapping->Segments = calloc(mapping->SegmentCount, sizeof(*mapping->Segments));
    assert(mapping->Segments != NULL);
    mapping->Storage = attachment->Storage;
    mapping->Offset = attachment->Offset + offset;
    mapping->Length = length;
    mapping->Direction = direction;
    mapping->Cpu = GraphicsShmHostMapStorage(attachment->Storage, mapping->Offset, length, true);
    mapping->Base = g_nextMapping;
    for (i = 0; i < mapping->SegmentCount; i++) {
        uint32_t first = i * __SEGMENT_PAGES;
        uint32_t count = pages - first < __SEGMENT_PAGES ? pages - first : __SEGMENT_PAGES;

        mapping->Segments[i].Address = mapping->Base + (uint64_t)i * __SEGMENT_STRIDE;
        mapping->Segments[i].Length = (uint64_t)count * __PAGE;
    }
    g_nextMapping += (uint64_t)mapping->SegmentCount * __SEGMENT_STRIDE + __PAGE;
    // The kernel keeps the storage alive for the mapping.
    attachment->Storage->References++;
    attachment->Storage->DeviceMappings++;
    __Track((void**)g_mappings, mapping);
    g_graphicsDmaHost.LiveMappings++;
    *mappingOut = mapping;
    return OS_EOK;
}

const struct DMASegment*
DMAMappingSegments(
    _In_  const struct DMAMapping* mapping,
    _Out_ uint32_t*                countOut)
{
    *countOut = mapping->SegmentCount;
    return mapping->Segments;
}

oserr_t
DMAUnmap(
    _InOut_ struct DMAMapping** mapping)
{
    struct DMAMapping* record;

    if (mapping == NULL || *mapping == NULL) {
        return OS_EOK;
    }
    record = *mapping;
    if (record->Uses != 0) {
        return OS_EBUSY;
    }
    if (g_graphicsDmaHost.FailUnmaps > 0) {
        g_graphicsDmaHost.FailUnmaps--;
        return OS_EDEVFAULT;
    }
    __Untrack((void**)g_mappings, record);
    assert(munmap(record->Cpu, record->Length) == 0);
    record->Storage->DeviceMappings--;
    GraphicsShmHostDropStorage(record->Storage);
    free(record->Segments);
    free(record);
    *mapping = NULL;
    g_graphicsDmaHost.LiveMappings--;
    return OS_EOK;
}

oserr_t
DMABeginUse(
    _In_    struct DMAMapping*   mapping,
    _InOut_ struct DMAUse*       use,
    _In_    enum SHMWaitMode     mode,
    _In_    const OSTimestamp_t* deadline)
{
    bool writes = mapping->Direction != DMAToDevice;

    (void)deadline;
    // A waiting begin would block the single-threaded executor.
    assert(mode == SHMWaitNonBlocking);
    g_graphicsDmaHost.BeginCalls++;
    if (use->Mapping != NULL) {
        return OS_EBUSY;
    }
    if (g_graphicsDmaHost.FailBegins > 0) {
        g_graphicsDmaHost.FailBegins--;
        return OS_EDEVFAULT;
    }
    if (GraphicsShmHostCpuConflicts(mapping->Storage, writes)) {
        g_graphicsDmaHost.BusyBegins++;
        return OS_EBUSY;
    }
    mapping->Uses++;
    if (mapping->Storage->CpuCache == GraphicsShmHostCpuCacheCached) {
        g_graphicsDmaHost.CacheWork++;
    }
    if (writes) {
        mapping->Storage->DeviceWriteUses++;
    } else {
        mapping->Storage->DeviceReadUses++;
    }
    use->Mapping = mapping;
    g_graphicsDmaHost.ActiveUses++;
    return OS_EOK;
}

oserr_t
DMAEndUse(
    _InOut_ struct DMAUse* use)
{
    struct DMAMapping* mapping = use->Mapping;

    assert(mapping != NULL && mapping->Uses != 0);
    g_graphicsDmaHost.EndCalls++;
    if (g_graphicsDmaHost.FailEnds > 0) {
        g_graphicsDmaHost.FailEnds--;
        return OS_EDEVFAULT;
    }
    mapping->Uses--;
    if (mapping->Storage->CpuCache == GraphicsShmHostCpuCacheCached) {
        g_graphicsDmaHost.CacheWork++;
    }
    if (mapping->Direction != DMAToDevice) {
        mapping->Storage->DeviceWriteUses--;
    } else {
        mapping->Storage->DeviceReadUses--;
    }
    use->Mapping = NULL;
    g_graphicsDmaHost.ActiveUses--;
    return OS_EOK;
}

void*
GraphicsDmaHostTranslate(
    _In_    uint64_t address,
    _In_    size_t   length)
{
    uint32_t i;

    if ((address % __PAGE) + length > __PAGE) {
        return NULL;
    }
    for (i = 0; i < __CAPACITY; i++) {
        const struct DMABuffer* buffer = g_buffers[i];

        if (buffer != NULL && address >= buffer->Segment.Address &&
            address - buffer->Segment.Address < buffer->Size) {
            return (uint8_t*)buffer->Data + (address - buffer->Segment.Address);
        }
    }
    for (i = 0; i < __CAPACITY; i++) {
        const struct DMAMapping* mapping = g_mappings[i];
        uint64_t                 relative;
        uint64_t                 segment;
        uint64_t                 inside;

        if (mapping == NULL || address < mapping->Base) {
            continue;
        }
        relative = address - mapping->Base;
        segment = relative / __SEGMENT_STRIDE;
        inside = relative % __SEGMENT_STRIDE;
        if (segment >= mapping->SegmentCount || inside >= mapping->Segments[segment].Length) {
            continue;
        }
        // Segments past the mapped bytes (ExtraPages) lead nowhere.
        if (segment * __SEGMENT_PAGES * __PAGE + inside >= mapping->Length) {
            return NULL;
        }
        return (uint8_t*)mapping->Cpu + segment * __SEGMENT_PAGES * __PAGE + inside;
    }
    return NULL;
}

uint64_t
GraphicsDmaHostDeviceAddress(
    _In_    uuid_t handleId,
    _In_    size_t offset)
{
    struct GraphicsShmHostAttachment* attachment;
    uint64_t                          relative;
    uint32_t                          i;

    if (GraphicsShmHostFindAttachment(handleId, &attachment) != OS_EOK) {
        return 0;
    }
    for (i = 0; i < __CAPACITY; i++) {
        const struct DMAMapping* mapping = g_mappings[i];

        if (mapping == NULL || mapping->Storage != attachment->Storage || offset < mapping->Offset ||
            offset - mapping->Offset >= mapping->Length) {
            continue;
        }
        relative = offset - mapping->Offset;
        return mapping->Base + (relative / (__SEGMENT_PAGES * __PAGE)) * __SEGMENT_STRIDE +
            relative % (__SEGMENT_PAGES * __PAGE);
    }
    return 0;
}
