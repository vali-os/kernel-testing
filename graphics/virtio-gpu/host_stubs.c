/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation ? , either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 *
 * VirtIO-GPU host test doubles
 * - Simulated VirtIO-GPU PCI device, split queues, DMA allocations, persistent
 *   mappings, grant tokens and display-common hooks.
 */

#include <assert.h>
#include <os/syslog.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "host_stubs.h"

struct DMABuffer {
    void*             Data;
    size_t            Size;
    struct DMASegment Segment;
};

struct DMAMapping {
    uint8_t*          Base;
    size_t            Size;
    struct DMASegment Segments[4];
    uint32_t          SegmentCount;
    int               InUse;
};

struct VirtioSplitQueue {
    uint16_t            Index;
    uint16_t            Size;
    int                 HasCompletion;
    uint32_t            LastLength;
    void*               LastContext;
    struct DMABuffer*   LastExtra;
    VirtioQueueBuffer_t LastBuffers[3];
    uint16_t            LastBufferCount;
};

struct TestSimState g_sim;
static uint8_t      g_fakeIoSpace[64];
static uint32_t     g_nextShmId = 100U;
static uint32_t     g_nextTokenId = 500U;
static uint32_t     g_fakeServiceSentinel = 1U;
static uint8_t*     g_shmTable[64];
static uint64_t     g_shmSizes[64];

static struct TestResource*
__FindResource(uint32_t id)
{
    uint32_t i;

    for (i = 0; i < TEST_MAX_RESOURCES; i++) {
        if (g_sim.Resources[i].Live && g_sim.Resources[i].Id == id) {
            return &g_sim.Resources[i];
        }
    }
    return NULL;
}

static struct TestResource*
__AllocResource(uint32_t id)
{
    uint32_t i;

    for (i = 0; i < TEST_MAX_RESOURCES; i++) {
        if (!g_sim.Resources[i].Live) {
            memset(&g_sim.Resources[i], 0, sizeof(g_sim.Resources[i]));
            g_sim.Resources[i].Live = 1;
            g_sim.Resources[i].Id = id;
            return &g_sim.Resources[i];
        }
    }
    return NULL;
}

static uint8_t*
__LookupAddr(uint64_t addr, uint32_t length)
{
    uint32_t i;

    for (i = 0; i < 64U; i++) {
        if (g_shmTable[i] != NULL) {
            uint64_t base = 0x100000ULL + (uint64_t)i * 0x04000000ULL;
            if (addr >= base && addr + length <= base + g_shmSizes[i]) {
                return g_shmTable[i] + (addr - base);
            }
        }
    }
    return NULL;
}

void
TestSimReset(void)
{
    uint32_t i;

    for (i = 0; i < TEST_MAX_RESOURCES; i++) {
        free(g_sim.Resources[i].HostPixels);
    }
    memset(&g_sim, 0, sizeof(g_sim));
    memset(g_shmTable, 0, sizeof(g_shmTable));
    memset(g_shmSizes, 0, sizeof(g_shmSizes));
    g_nextShmId = 100U;
    g_nextTokenId = 500U;
    g_sim.ClockNs = 1000000000ULL;
    g_sim.OfferedFeatures = VIRTIO_F_VERSION_1 | VIRTIO_GPU_F_EDID |
                            VIRTIO_F_RING_EVENT_IDX | VIRTIO_F_RING_RESET;
    g_sim.NumScanouts = 1U;
    g_sim.Pmodes[0].Enabled = 1U;
    g_sim.Pmodes[0].Rect.Width = 1024U;
    g_sim.Pmodes[0].Rect.Height = 768U;
    g_sim.SimulateSegments = 1U;
}

void
OSSysLogWrite(enum OSSysLogLevel level, const char* format, ...)
{
    va_list args;
    (void)format;
    va_start(args, format);
    if (level == OSSYSLOGLEVEL_ERROR) {
        g_sim.ErrorLogs++;
    } else if (level == OSSYSLOGLEVEL_TRACE) {
        g_sim.NoticeLogs++;
    }
    va_end(args);
}

size_t
MemoryPageSize(void)
{
    return 4096U;
}

oserr_t
OSGetTime(enum OSTimeSource source, OSTimestamp_t* timeOut)
{
    (void)source;
    g_sim.ClockNs += 1000000ULL;
    timeOut->Seconds = g_sim.ClockNs / NSEC_PER_SEC;
    timeOut->Nanoseconds = g_sim.ClockNs % NSEC_PER_SEC;
    return OS_EOK;
}

oserr_t
DMACreateStorage(DMAContext_t* context, size_t size, OSHandle_t* handleOut)
{
    uint32_t i;

    (void)context;
    for (i = 0; i < 64U; i++) {
        if (g_shmTable[i] == NULL) {
            g_shmTable[i] = calloc(1, size);
            assert(g_shmTable[i] != NULL);
            g_shmSizes[i] = size;
            memset(handleOut, 0, sizeof(*handleOut));
            handleOut->ID = g_nextShmId++;
            handleOut->Payload = g_shmTable[i];
            g_sim.ActiveShms++;
            return OS_EOK;
        }
    }
    return OS_EOOM;
}

oserr_t
SHMRelease(OSHandle_t* handle)
{
    uint32_t i;

    if (handle == NULL || handle->ID == UUID_INVALID) {
        return OS_EOK;
    }
    for (i = 0; i < 64U; i++) {
        if (g_shmTable[i] == handle->Payload) {
            free(g_shmTable[i]);
            g_shmTable[i] = NULL;
            g_shmSizes[i] = 0;
            g_sim.ActiveShms--;
            handle->ID = UUID_INVALID;
            handle->Payload = NULL;
            return OS_EOK;
        }
    }
    return OS_ENOENT;
}

oserr_t
DMAAllocate(DMAContext_t* context, const struct DMARequirements* req, DMABuffer_t** out)
{
    DMABuffer_t* buf;

    (void)context;
    buf = calloc(1, sizeof(*buf));
    assert(buf != NULL);
    buf->Size = req->Length;
    buf->Data = calloc(1, req->Length);
    assert(buf->Data != NULL);
    buf->Segment.Address = (uintptr_t)buf->Data;
    buf->Segment.Length = req->Length;
    *out = buf;
    g_sim.ActiveBuffers++;
    return OS_EOK;
}

void*
DMABufferData(const DMABuffer_t* buffer)
{
    return buffer->Data;
}

const struct DMASegment*
DMABufferSegments(const DMABuffer_t* buffer, uint32_t* countOut)
{
    *countOut = 1U;
    return &buffer->Segment;
}

oserr_t
DMAFree(DMABuffer_t** slot)
{
    if (slot == NULL || *slot == NULL) {
        return OS_EOK;
    }
    free((*slot)->Data);
    free(*slot);
    *slot = NULL;
    g_sim.ActiveBuffers--;
    return OS_EOK;
}

oserr_t
DMAMapSHMPersistent(
    DMAContext_t*                    context,
    const OSHandle_t*                buffer,
    size_t                           offset,
    size_t                           length,
    enum DMADirection                direction,
    const struct DMAMapRequirements* requirements,
    DMAMapping_t**                   mappingOut)
{
    DMAMapping_t* map;
    uint32_t      i;
    uint32_t      segCount;
    size_t        chunk;
    size_t        remain;
    size_t        pos;
    uint64_t      base = 0;

    (void)context;
    (void)offset;
    (void)direction;
    (void)requirements;
    for (i = 0; i < 64U; i++) {
        if (g_shmTable[i] == buffer->Payload) {
            base = 0x100000ULL + (uint64_t)i * 0x04000000ULL;
            break;
        }
    }
    assert(base != 0);

    map = calloc(1, sizeof(*map));
    assert(map != NULL);
    map->Base = buffer->Payload;
    map->Size = length;

    segCount = g_sim.SimulateSegments;
    if (segCount == 0U || segCount > 4U || length < 4096U * segCount) {
        segCount = 1U;
    }
    chunk = (length / segCount) & ~4095U;
    remain = length;
    pos = 0;
    for (i = 0; i < segCount; i++) {
        size_t len = (i + 1U == segCount) ? remain : chunk;
        map->Segments[i].Address = base + pos;
        map->Segments[i].Length = len;
        pos += len;
        remain -= len;
    }
    map->SegmentCount = segCount;
    *mappingOut = map;
    g_sim.ActiveMappings++;
    return OS_EOK;
}

const struct DMASegment*
DMAMappingSegments(const DMAMapping_t* mapping, uint32_t* countOut)
{
    *countOut = mapping->SegmentCount;
    return mapping->Segments;
}

oserr_t
DMABeginUse(DMAMapping_t* mapping, DMAUse_t* use, enum SHMWaitMode mode, const OSTimestamp_t* deadline)
{
    (void)mode;
    (void)deadline;
    assert(mapping->InUse == 0);
    mapping->InUse = 1;
    use->Mapping = mapping;
    g_sim.BeginUseCount++;
    return OS_EOK;
}

oserr_t
DMAEndUse(DMAUse_t* use)
{
    assert(use->Mapping != NULL && use->Mapping->InUse == 1);
    use->Mapping->InUse = 0;
    use->Mapping = NULL;
    g_sim.EndUseCount++;
    return OS_EOK;
}

oserr_t
DMAUnmap(DMAMapping_t** slot)
{
    if (slot == NULL || *slot == NULL) {
        return OS_EOK;
    }
    assert((*slot)->InUse == 0);
    free(*slot);
    *slot = NULL;
    g_sim.ActiveMappings--;
    return OS_EOK;
}

oserr_t
OSGrantTokenCreate(uuid_t handleId, const GrantTokenOptions_t* options, GrantToken_t* tokenOut)
{
    (void)handleId;
    (void)options;
    if (g_sim.FailNextToken != 0U) {
        g_sim.FailNextToken = 0U;
        return OS_EOOM;
    }
    memset(tokenOut, 0, sizeof(*tokenOut));
    tokenOut->ControlHandleID = g_nextTokenId++;
    tokenOut->ExportGlobalHandleID = tokenOut->ControlHandleID;
    g_sim.ActiveTokens++;
    return OS_EOK;
}

oserr_t
OSGrantTokenRevoke(uuid_t controlHandleId)
{
    (void)controlHandleId;
    if (g_sim.FailNextRevoke != 0U) {
        g_sim.FailNextRevoke = 0U;
        return OS_EBUSY;
    }
    assert(g_sim.ActiveTokens > 0U);
    g_sim.ActiveTokens--;
    return OS_EOK;
}

oserr_t
VirtioPciTransportInitialize(BusDevice_t* device, VirtioPciTransport_t* transport)
{
    memset(transport, 0, sizeof(*transport));
    transport->Device = device;
    transport->Regions[VIRTIO_PCI_CAP_COMMON_CFG - 1].IoSpace = (DeviceIo_t*)g_fakeIoSpace;
    transport->Regions[VIRTIO_PCI_CAP_COMMON_CFG - 1].Length = sizeof(VirtioPciCommonConfiguration_t);
    transport->Regions[VIRTIO_PCI_CAP_DEVICE_CFG - 1].IoSpace = (DeviceIo_t*)g_fakeIoSpace;
    transport->Regions[VIRTIO_PCI_CAP_DEVICE_CFG - 1].Length = sizeof(VirtioGpuConfig_t);
    return OS_EOK;
}

oserr_t
VirtioPciTransportDestroy(VirtioPciTransport_t* transport)
{
    memset(transport, 0, sizeof(*transport));
    return OS_EOK;
}

oserr_t
VirtioPciTransportDisable(VirtioPciTransport_t* transport)
{
    transport->Closing = true;
    return OS_EOK;
}

oserr_t
VirtioPciNegotiateFeatures(
    VirtioPciTransport_t* transport,
    uint64_t              supported,
    uint64_t              required,
    uint64_t*             negotiatedOut)
{
    if ((g_sim.OfferedFeatures & required) != required) {
        return OS_ENOTSUPPORTED;
    }
    transport->DeviceFeatures = g_sim.OfferedFeatures;
    g_sim.NegotiatedFeatures = g_sim.OfferedFeatures & (supported | required);
    *negotiatedOut = g_sim.NegotiatedFeatures;
    return OS_EOK;
}

oserr_t
VirtioPciFinishInitialization(VirtioPciTransport_t* transport)
{
    (void)transport;
    return OS_EOK;
}

oserr_t
VirtioPciReset(VirtioPciTransport_t* transport)
{
    (void)transport;
    g_sim.ResetCalls++;
    return OS_EOK;
}

oserr_t
VirtioPciRegionRead(const VirtioPciRegion_t* region, uint32_t offset, size_t width, uint64_t* valueOut)
{
    (void)width;
    assert(region != NULL);
    if (offset == offsetof(VirtioPciCommonConfiguration_t, DeviceStatus)) {
        *valueOut = g_sim.DeviceStatus;
        return OS_EOK;
    }
    if (offset == offsetof(VirtioGpuConfig_t, EventsRead)) {
        *valueOut = g_sim.EventsRead;
        return OS_EOK;
    }
    if (offset == offsetof(VirtioGpuConfig_t, NumScanouts)) {
        *valueOut = g_sim.NumScanouts;
        return OS_EOK;
    }
    if (offset == offsetof(VirtioGpuConfig_t, NumCapsets)) {
        *valueOut = g_sim.NumCapsets;
        return OS_EOK;
    }
    *valueOut = 0;
    return OS_EOK;
}

oserr_t
VirtioPciRegionWrite(const VirtioPciRegion_t* region, uint32_t offset, uint64_t value, size_t width)
{
    (void)width;
    assert(region != NULL);
    if (offset == offsetof(VirtioGpuConfig_t, EventsClear)) {
        g_sim.EventsClearLog |= (uint32_t)value;
        g_sim.EventsRead &= ~(uint32_t)value;
    }
    return OS_EOK;
}

oserr_t
VirtioSplitQueueCreate(
    VirtioPciTransport_t* transport,
    uint16_t              queueIndex,
    uint16_t              requestedSize,
    VirtioSplitQueue_t**  queueOut)
{
    VirtioSplitQueue_t* queue;

    (void)transport;
    queue = calloc(1, sizeof(*queue));
    assert(queue != NULL);
    queue->Index = queueIndex;
    queue->Size = requestedSize;
    *queueOut = queue;
    return OS_EOK;
}

oserr_t
VirtioSplitQueueDestroy(VirtioSplitQueue_t* queue)
{
    free(queue);
    return OS_EOK;
}

oserr_t
VirtioSplitQueueAbort(VirtioSplitQueue_t* queue, VirtioQueueCompletion_t* completionOut)
{
    (void)queue;
    (void)completionOut;
    return OS_ENOENT;
}

static void
__ProcessControl(const VirtioQueueBuffer_t* buffers, uint16_t bufferCount)
{
    const VirtioGpuCtrlHeader_t* req = (const VirtioGpuCtrlHeader_t*)(uintptr_t)buffers[0].Address;
    VirtioGpuCtrlHeader_t*       resp = (VirtioGpuCtrlHeader_t*)(uintptr_t)buffers[bufferCount - 1U].Address;

    if (g_sim.FailNextCommand != 0U) {
        resp->Type = g_sim.FailNextCommand;
        g_sim.FailNextCommand = 0U;
        return;
    }

    switch (req->Type) {
        case VIRTIO_GPU_CMD_GET_DISPLAY_INFO: {
            VirtioGpuRespDisplayInfo_t* info = (VirtioGpuRespDisplayInfo_t*)resp;
            g_sim.DisplayInfoCalls++;
            if (g_sim.EventsRead == 0U && g_sim.EventsClearLog != 0U) {
                g_sim.EventClearedBeforeInfo = 1U;
            }
            info->Header.Type = VIRTIO_GPU_RESP_OK_DISPLAY_INFO;
            memcpy(info->Pmodes, g_sim.Pmodes, sizeof(g_sim.Pmodes));
            break;
        }
        case VIRTIO_GPU_CMD_GET_EDID: {
            VirtioGpuRespEdid_t* edid = (VirtioGpuRespEdid_t*)resp;
            g_sim.EdidCalls++;
            edid->Header.Type = VIRTIO_GPU_RESP_OK_EDID;
            if (g_sim.EdidData != NULL && g_sim.EdidSize <= sizeof(edid->Edid)) {
                edid->Size = g_sim.EdidSize;
                memcpy(edid->Edid, g_sim.EdidData, g_sim.EdidSize);
            }
            break;
        }
        case VIRTIO_GPU_CMD_RESOURCE_CREATE_2D: {
            const VirtioGpuResourceCreate2d_t* cmd = (const VirtioGpuResourceCreate2d_t*)req;
            struct TestResource*               res = __AllocResource(cmd->ResourceId);
            assert(res != NULL);
            res->Format = cmd->Format;
            res->Width = cmd->Width;
            res->Height = cmd->Height;
            res->HostPixels = calloc((size_t)cmd->Width * cmd->Height, 4U);
            assert(res->HostPixels != NULL);
            resp->Type = VIRTIO_GPU_RESP_OK_NODATA;
            break;
        }
        case VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING: {
            const VirtioGpuResourceAttachBacking_t* cmd = (const VirtioGpuResourceAttachBacking_t*)req;
            const VirtioGpuMemEntry_t*              entries = (const VirtioGpuMemEntry_t*)(uintptr_t)buffers[1].Address;
            struct TestResource*                    res = __FindResource(cmd->ResourceId);
            assert(res != NULL && bufferCount == 3U && cmd->EntryCount >= 1U);
            res->Attached = 1;
            res->SegmentCount = cmd->EntryCount;
            res->Backing = __LookupAddr(entries[0].Address, entries[0].Length);
            assert(res->Backing != NULL);
            res->BackingSize = 0;
            for (uint32_t i = 0; i < cmd->EntryCount; i++) {
                res->BackingSize += entries[i].Length;
            }
            resp->Type = VIRTIO_GPU_RESP_OK_NODATA;
            break;
        }
        case VIRTIO_GPU_CMD_RESOURCE_DETACH_BACKING: {
            const VirtioGpuResourceDetachBacking_t* cmd = (const VirtioGpuResourceDetachBacking_t*)req;
            struct TestResource*                    res = __FindResource(cmd->ResourceId);
            assert(res != NULL && res->Attached);
            res->Attached = 0;
            resp->Type = VIRTIO_GPU_RESP_OK_NODATA;
            break;
        }
        case VIRTIO_GPU_CMD_RESOURCE_UNREF: {
            const VirtioGpuResourceUnref_t* cmd = (const VirtioGpuResourceUnref_t*)req;
            struct TestResource*            res = __FindResource(cmd->ResourceId);
            assert(res != NULL && !res->Attached);
            free(res->HostPixels);
            res->HostPixels = NULL;
            res->Live = 0;
            resp->Type = VIRTIO_GPU_RESP_OK_NODATA;
            break;
        }
        case VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D: {
            const VirtioGpuTransferToHost2d_t* cmd = (const VirtioGpuTransferToHost2d_t*)req;
            struct TestResource*               res = __FindResource(cmd->ResourceId);
            assert(res != NULL && res->Attached);
            res->TransferCount++;
            res->LastTransferOffset = cmd->Offset;
            res->LastTransferX = cmd->Rect.X;
            res->LastTransferY = cmd->Rect.Y;
            res->LastTransferW = cmd->Rect.Width;
            res->LastTransferH = cmd->Rect.Height;
            for (uint32_t row = 0; row < cmd->Rect.Height; row++) {
                uint64_t srcOff = cmd->Offset + (uint64_t)row * res->Width * 4U;
                size_t   dstOff = ((size_t)(cmd->Rect.Y + row) * res->Width + cmd->Rect.X) * 4U;
                size_t   copyBytes = (size_t)cmd->Rect.Width * 4U;
                assert(srcOff + copyBytes <= res->BackingSize);
                memcpy(res->HostPixels + dstOff, res->Backing + srcOff, copyBytes);
            }
            resp->Type = VIRTIO_GPU_RESP_OK_NODATA;
            break;
        }
        case VIRTIO_GPU_CMD_SET_SCANOUT: {
            const VirtioGpuSetScanout_t* cmd = (const VirtioGpuSetScanout_t*)req;
            assert(cmd->ScanoutId < DISPLAY_MAX_OUTPUTS);
            g_sim.Scanouts[cmd->ScanoutId].SetCalls++;
            g_sim.Scanouts[cmd->ScanoutId].ResourceId = cmd->ResourceId;
            g_sim.Scanouts[cmd->ScanoutId].Width = cmd->Rect.Width;
            g_sim.Scanouts[cmd->ScanoutId].Height = cmd->Rect.Height;
            resp->Type = VIRTIO_GPU_RESP_OK_NODATA;
            break;
        }
        case VIRTIO_GPU_CMD_RESOURCE_FLUSH: {
            const VirtioGpuResourceFlush_t* cmd = (const VirtioGpuResourceFlush_t*)req;
            struct TestResource*            res = __FindResource(cmd->ResourceId);
            assert(res != NULL);
            res->FlushCount++;
            res->LastFlushY = cmd->Rect.Y;
            res->LastFlushH = cmd->Rect.Height;
            resp->Type = VIRTIO_GPU_RESP_OK_NODATA;
            break;
        }
        default:
            resp->Type = VIRTIO_GPU_RESP_ERR_UNSPEC;
            break;
    }
}

static void
__ProcessCursor(const VirtioQueueBuffer_t* buffers, uint16_t bufferCount)
{
    const VirtioGpuUpdateCursor_t* cmd = (const VirtioGpuUpdateCursor_t*)(uintptr_t)buffers[0].Address;
    struct TestCursorState*        cursor;

    assert(bufferCount == 1U && buffers[0].Flags == 0U && buffers[0].Length == sizeof(*cmd));
    assert(cmd->Position.ScanoutId < DISPLAY_MAX_OUTPUTS);
    cursor = &g_sim.Cursors[cmd->Position.ScanoutId];
    if (cmd->Header.Type == VIRTIO_GPU_CMD_UPDATE_CURSOR) {
        cursor->UpdateCalls++;
        cursor->ResourceId = cmd->ResourceId;
        cursor->HotX = cmd->HotX;
        cursor->HotY = cmd->HotY;
    } else {
        assert(cmd->Header.Type == VIRTIO_GPU_CMD_MOVE_CURSOR);
        cursor->MoveCalls++;
    }
    cursor->X = cmd->Position.X;
    cursor->Y = cmd->Position.Y;
}

oserr_t
VirtioSplitQueueSubmit(
    VirtioSplitQueue_t*        queue,
    const VirtioQueueBuffer_t* buffers,
    uint16_t                   bufferCount,
    void*                      context,
    uint16_t*                  headOut)
{
    (void)headOut;
    if (queue->Index == VIRTIO_GPU_CONTROL_QUEUE) {
        __ProcessControl(buffers, bufferCount);
    } else {
        __ProcessCursor(buffers, bufferCount);
    }
    queue->HasCompletion = 1;
    queue->LastContext = context;
    return OS_EOK;
}

oserr_t
VirtioSplitQueuePoll(VirtioSplitQueue_t* queue, VirtioQueueCompletion_t* completionOut)
{
    if (!queue->HasCompletion) {
        return OS_ENOENT;
    }
    queue->HasCompletion = 0;
    completionOut->Context = queue->LastContext;
    completionOut->Length = queue->LastLength;
    return OS_EOK;
}

oserr_t
VirtioGpuRegisterInterrupt(struct VirtioGpuDevice* device)
{
    device->InterruptState = VirtioGpuInterruptRegistered;
    return OS_EOK;
}

oserr_t
VirtioGpuUnregisterInterrupt(struct VirtioGpuDevice* device)
{
    device->InterruptState = VirtioGpuInterruptNone;
    return OS_EOK;
}

struct DisplaySessionHandleOps
VirtioGpuSessionHandleCalls(struct VirtioGpuDevice* device)
{
    struct DisplaySessionHandleOps ops = { 0 };
    (void)device;
    return ops;
}

const struct DisplayControlCheck*
DisplayCapabilityControlCheck(void)
{
    static const struct DisplayControlCheck check = { 0 };
    return &check;
}

const struct DisplayEventOps*
DisplayProtocolEvents(void)
{
    static const struct DisplayEventOps events = { 0 };
    return &events;
}

oserr_t
DisplayServiceCreate(
    const struct DisplayDeviceInfo*       info,
    const struct DisplayBackend*          backend,
    const struct DisplayControlCheck*     control,
    const struct DisplaySessionHandleOps* handles,
    const struct DisplayEventOps*         events,
    struct DisplayService**               serviceOut)
{
    (void)control;
    (void)handles;
    (void)events;
    g_sim.RegisteredInfo = *info;
    g_sim.RegisteredBackend = *backend;
    g_sim.HasRegisteredBackend = 1;
    *serviceOut = (struct DisplayService*)&g_fakeServiceSentinel;
    return OS_EOK;
}

oserr_t
DisplayServiceDestroy(struct DisplayService* service)
{
    (void)service;
    memset(&g_sim.RegisteredBackend, 0, sizeof(g_sim.RegisteredBackend));
    g_sim.HasRegisteredBackend = 0;
    return OS_EOK;
}

oserr_t
DisplayProtocolAttach(
    gracht_server_t*       server,
    struct DisplayService* service,
    DisplayAuthenticateFn  authenticate,
    struct usched_mtx*     lock)
{
    (void)server;
    (void)service;
    (void)authenticate;
    (void)lock;
    return OS_EOK;
}

oserr_t
DisplayProtocolDetach(gracht_server_t* server)
{
    (void)server;
    return OS_EOK;
}

oserr_t
DisplayServiceListTaken(
    struct DisplayService* service,
    uint32_t               output,
    uint64_t               sequence,
    uint64_t               time)
{
    (void)service;
    assert(g_sim.ReportCount < TEST_MAX_REPORTS);
    g_sim.Reports[g_sim.ReportCount++] = (struct TestTakenReport) {
        .Output = output,
        .Sequence = sequence,
        .Time = time
    };
    return OS_EOK;
}

oserr_t
DisplayServiceOutputChanged(
    struct DisplayService*  service,
    uint32_t                output,
    enum DisplayOutputState state)
{
    (void)service;
    assert(g_sim.ChangeCount < TEST_MAX_CHANGES);
    g_sim.Changes[g_sim.ChangeCount++] = (struct TestOutputChange) {
        .Output = output,
        .State = state
    };
    return OS_EOK;
}

oserr_t
DisplayServiceCollect(struct DisplayService* service)
{
    (void)service;
    return OS_EOK;
}
