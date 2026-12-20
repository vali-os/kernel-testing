/**
 * Copyright 2026, Philip Meulengracht
 *
 * Host tests compiling modules/graphics/bcm-display/module/storage.c unchanged
 * against mock DDK and OS stubs. Covers both scattered IOMMU backing and
 * contiguous device-pool backing, grant tokens, rollback and retryable free.
 */

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <ddk/dma.h>
#include <os/grants.h>
#include <os/shm.h>
#include "device.h"

struct DMAContext {
    uint32_t Flags;
};

struct DMABuffer {
    size_t            Size;
    struct DMASegment Segment;
    uuid_t            StorageId;
};

struct DMAMapping {
    size_t            Size;
    struct DMASegment Segment;
    uint32_t          ActiveUses;
};

struct MockState {
    oserr_t GetFlagsStatus;
    oserr_t CreateStorageStatus;
    oserr_t MapPersistentStatus;
    oserr_t AllocateStatus;
    oserr_t GrantCreateStatus;
    oserr_t GrantRevokeStatus;
    oserr_t UnmapStatus;
    oserr_t ShmReleaseStatus;
    oserr_t DmaFreeStatus;
    oserr_t BeginUseStatus;
    oserr_t EndUseStatus;

    uint32_t           MapSegmentCount;
    uint32_t           BufferSegmentCount;
    GrantTokenOptions_t LastGrantOptions;
    uuid_t             LastGrantHandle;

    uint32_t CreateStorageCalls;
    uint32_t MapPersistentCalls;
    uint32_t UnmapCalls;
    uint32_t ShmReleaseCalls;
    uint32_t AllocateCalls;
    uint32_t DmaFreeCalls;
    uint32_t GrantCreateCalls;
    uint32_t GrantRevokeCalls;
    uint32_t BeginUseCalls;
    uint32_t EndUseCalls;
};

static struct MockState g_mock;

void
OSSysLogWrite(int level, const char* message)
{
    (void)level;
    (void)message;
}

oserr_t
DMAContextGetFlags(struct DMAContext* context, uint32_t* flagsOut)
{
    if (g_mock.GetFlagsStatus != OS_EOK) {
        return g_mock.GetFlagsStatus;
    }
    *flagsOut = context->Flags;
    return OS_EOK;
}

oserr_t
DMACreateStorage(struct DMAContext* context, size_t size, OSHandle_t* handleOut)
{
    (void)context;
    g_mock.CreateStorageCalls++;
    if (g_mock.CreateStorageStatus != OS_EOK) {
        return g_mock.CreateStorageStatus;
    }
    memset(handleOut, 0, sizeof(*handleOut));
    handleOut->ID = 101U;
    handleOut->Type = OSHANDLE_SHM;
    return OS_EOK;
}

oserr_t
DMAMapSHMPersistent(
    struct DMAContext*               context,
    const OSHandle_t*                buffer,
    size_t                           offset,
    size_t                           length,
    enum DMADirection                direction,
    const struct DMAMapRequirements* requirements,
    struct DMAMapping**              mappingOut)
{
    struct DMAMapping* mapping;

    (void)context;
    (void)buffer;
    assert(offset == 0U);
    assert(direction == DMAToDevice);
    assert(requirements != NULL);
    assert(requirements->AddressAlignment == BCM_DISPLAY_PAGE_SIZE);
    assert(requirements->LengthAlignment == BCM_DISPLAY_PAGE_SIZE);
    g_mock.MapPersistentCalls++;
    if (g_mock.MapPersistentStatus != OS_EOK) {
        return g_mock.MapPersistentStatus;
    }
    mapping = calloc(1, sizeof(*mapping));
    assert(mapping != NULL);
    mapping->Size = length;
    mapping->Segment.Address = 0x100000000ULL;
    mapping->Segment.Length = length;
    *mappingOut = mapping;
    return OS_EOK;
}

const struct DMASegment*
DMAMappingSegments(const struct DMAMapping* mapping, uint32_t* countOut)
{
    *countOut = g_mock.MapSegmentCount;
    return &mapping->Segment;
}

oserr_t
DMAUnmap(struct DMAMapping** mapping)
{
    g_mock.UnmapCalls++;
    if (g_mock.UnmapStatus != OS_EOK) {
        return g_mock.UnmapStatus;
    }
    free(*mapping);
    *mapping = NULL;
    return OS_EOK;
}

oserr_t
SHMRelease(OSHandle_t* handle)
{
    g_mock.ShmReleaseCalls++;
    if (g_mock.ShmReleaseStatus != OS_EOK) {
        return g_mock.ShmReleaseStatus;
    }
    handle->ID = UUID_INVALID;
    return OS_EOK;
}

oserr_t
DMAAllocate(
    struct DMAContext*            context,
    const struct DMARequirements* requirements,
    struct DMABuffer**            bufferOut)
{
    struct DMABuffer* buffer;

    (void)context;
    assert(requirements != NULL);
    assert(requirements->Contiguous);
    assert(requirements->Alignment == BCM_DISPLAY_PAGE_SIZE);
    g_mock.AllocateCalls++;
    if (g_mock.AllocateStatus != OS_EOK) {
        return g_mock.AllocateStatus;
    }
    buffer = calloc(1, sizeof(*buffer));
    assert(buffer != NULL);
    buffer->Size = requirements->Length;
    buffer->Segment.Address = 0x3E400000ULL;
    buffer->Segment.Length = requirements->Length;
    buffer->StorageId = 202U;
    *bufferOut = buffer;
    return OS_EOK;
}

const struct DMASegment*
DMABufferSegments(const struct DMABuffer* buffer, uint32_t* countOut)
{
    *countOut = g_mock.BufferSegmentCount;
    return &buffer->Segment;
}

size_t
DMABufferSize(const struct DMABuffer* buffer)
{
    return buffer->Size;
}

uuid_t
DMABufferStorageId(const struct DMABuffer* buffer)
{
    return buffer->StorageId;
}

oserr_t
DMAFree(struct DMABuffer** buffer)
{
    g_mock.DmaFreeCalls++;
    if (g_mock.DmaFreeStatus != OS_EOK) {
        return g_mock.DmaFreeStatus;
    }
    free(*buffer);
    *buffer = NULL;
    return OS_EOK;
}

oserr_t
OSGrantTokenCreate(uuid_t handleID, const GrantTokenOptions_t* options, GrantToken_t* tokenOut)
{
    g_mock.GrantCreateCalls++;
    g_mock.LastGrantHandle = handleID;
    g_mock.LastGrantOptions = *options;
    if (g_mock.GrantCreateStatus != OS_EOK) {
        // Deliberately dirty tokenOut to confirm storage.c discards partial output.
        memset(tokenOut, 0xAA, sizeof(*tokenOut));
        return g_mock.GrantCreateStatus;
    }
    memset(tokenOut, 0, sizeof(*tokenOut));
    tokenOut->ControlHandleID = 303U;
    tokenOut->Version = GRANT_TOKEN_VERSION;
    tokenOut->Options = *options;
    return OS_EOK;
}

oserr_t
OSGrantTokenRevoke(uuid_t controlHandleID)
{
    assert(controlHandleID == 303U);
    g_mock.GrantRevokeCalls++;
    return g_mock.GrantRevokeStatus;
}

oserr_t
DMABeginUse(
    struct DMAMapping*   mapping,
    struct DMAUse*       use,
    enum SHMWaitMode     mode,
    const OSTimestamp_t* deadline)
{
    (void)mode;
    (void)deadline;
    g_mock.BeginUseCalls++;
    if (g_mock.BeginUseStatus != OS_EOK) {
        return g_mock.BeginUseStatus;
    }
    use->Mapping = mapping;
    mapping->ActiveUses++;
    return OS_EOK;
}

oserr_t
DMAEndUse(struct DMAUse* use)
{
    g_mock.EndUseCalls++;
    if (g_mock.EndUseStatus != OS_EOK) {
        return g_mock.EndUseStatus;
    }
    use->Mapping->ActiveUses--;
    use->Mapping = NULL;
    return OS_EOK;
}

static void
__ResetMock(void)
{
    memset(&g_mock, 0, sizeof(g_mock));
    g_mock.MapSegmentCount = 1U;
    g_mock.BufferSegmentCount = 1U;
}

static void
__TestSelectBacking(void)
{
    struct DMAContext           dma = { 0 };
    enum BcmDisplayImageBacking backing = 0;

    __ResetMock();
    dma.Flags = DMA_CONTEXT_TRANSLATED;
    assert(BcmDisplayStorageSelectBacking(&dma, &backing) == OS_EOK);
    assert(backing == BcmDisplayBackingScattered);

    dma.Flags = 0U;
    assert(BcmDisplayStorageSelectBacking(&dma, &backing) == OS_EOK);
    assert(backing == BcmDisplayBackingContiguous);

    g_mock.GetFlagsStatus = OS_EUNKNOWN;
    assert(BcmDisplayStorageSelectBacking(&dma, &backing) == OS_EUNKNOWN);
}

static void
__TestScatteredLifecycleAndRetry(void)
{
    struct DMAContext          dma = { .Flags = DMA_CONTEXT_TRANSLATED };
    struct DisplayImageStorage storage = { 0 };
    struct BcmDisplayImage*    img;
    struct DMAUse              use = { 0 };

    __ResetMock();
    assert(BcmDisplayStorageCreate(&dma, BcmDisplayBackingScattered, 1920ULL * 1080ULL * 4ULL,
                                   42U, &storage) == OS_EOK);
    assert(g_mock.CreateStorageCalls == 1U);
    assert(g_mock.MapPersistentCalls == 1U);
    assert(g_mock.AllocateCalls == 0U);
    assert(g_mock.LastGrantHandle == 101U);
    assert(g_mock.LastGrantOptions.TargetType == GrantTokenTargetTypeSpecific);
    assert(g_mock.LastGrantOptions.TargetGlobalHandleID == 42U);
    assert(g_mock.LastGrantOptions.Scope == (GrantTokenScopeRead | GrantTokenScopeWrite));
    assert(storage.Size == ((1920ULL * 1080ULL * 4ULL + 4095ULL) & ~4095ULL));

    img = storage.Storage;
    assert(img->DeviceAddress == 0x100000000ULL);
    assert(BcmDisplayStorageBeginUse(img, &use) == OS_EOK);
    assert(g_mock.BeginUseCalls == 1U);
    assert(BcmDisplayStorageEndUse(&use) == OS_EOK);
    assert(g_mock.EndUseCalls == 1U);

    // Retryable destroy: revoke fails, then unmap fails, then succeeds without
    // repeating finished steps.
    g_mock.GrantRevokeStatus = OS_EBUSY;
    assert(BcmDisplayStorageDestroy(img) == OS_EBUSY);
    assert(g_mock.GrantRevokeCalls == 1U);
    assert(g_mock.UnmapCalls == 0U);

    g_mock.GrantRevokeStatus = OS_EOK;
    g_mock.UnmapStatus = OS_EBUSY;
    assert(BcmDisplayStorageDestroy(img) == OS_EBUSY);
    assert(g_mock.GrantRevokeCalls == 2U);
    assert(g_mock.UnmapCalls == 1U);
    assert(g_mock.ShmReleaseCalls == 0U);

    g_mock.UnmapStatus = OS_EOK;
    assert(BcmDisplayStorageDestroy(img) == OS_EOK);
    assert(g_mock.GrantRevokeCalls == 2U);
    assert(g_mock.UnmapCalls == 2U);
    assert(g_mock.ShmReleaseCalls == 1U);
}

static void
__TestContiguousLifecycleAndRollback(void)
{
    struct DMAContext          dma = { .Flags = 0U };
    struct DisplayImageStorage storage = { 0 };
    struct BcmDisplayImage*    img;
    struct DMAUse              use = { 0 };

    __ResetMock();
    assert(BcmDisplayStorageCreate(&dma, BcmDisplayBackingContiguous, 4097U, 77U, &storage) == OS_EOK);
    assert(g_mock.AllocateCalls == 1U);
    assert(g_mock.CreateStorageCalls == 0U);
    assert(storage.Size == 8192U);
    assert(g_mock.LastGrantHandle == 202U);

    img = storage.Storage;
    assert(BcmDisplayStorageBeginUse(img, &use) == OS_EOK);
    assert(g_mock.BeginUseCalls == 0U);
    assert(BcmDisplayStorageEndUse(&use) == OS_EOK);
    assert(g_mock.EndUseCalls == 0U);
    assert(BcmDisplayStorageDestroy(img) == OS_EOK);
    assert(g_mock.DmaFreeCalls == 1U);

    // Token failure rolls back contiguous buffer cleanly.
    __ResetMock();
    g_mock.GrantCreateStatus = OS_EOOM;
    assert(BcmDisplayStorageCreate(&dma, BcmDisplayBackingContiguous, 4096U, 77U, &storage) == OS_EOOM);
    assert(g_mock.DmaFreeCalls == 1U);

    // Token failure rolls back scattered mapping and SHM handle.
    __ResetMock();
    g_mock.GrantCreateStatus = OS_EOOM;
    assert(BcmDisplayStorageCreate(&dma, BcmDisplayBackingScattered, 4096U, 77U, &storage) == OS_EOOM);
    assert(g_mock.UnmapCalls == 1U);
    assert(g_mock.ShmReleaseCalls == 1U);

    // Map failure releases SHM handle without calling unmap.
    __ResetMock();
    g_mock.MapPersistentStatus = OS_ENOTSUPPORTED;
    assert(BcmDisplayStorageCreate(&dma, BcmDisplayBackingScattered, 4096U, 77U, &storage) == OS_ENOTSUPPORTED);
    assert(g_mock.UnmapCalls == 0U);
    assert(g_mock.ShmReleaseCalls == 1U);

    // Reject multi-segment IOMMU mapping.
    __ResetMock();
    g_mock.MapSegmentCount = 2U;
    assert(BcmDisplayStorageCreate(&dma, BcmDisplayBackingScattered, 4096U, 77U, &storage) == OS_ENOTSUPPORTED);
    assert(g_mock.UnmapCalls == 1U);
    assert(g_mock.ShmReleaseCalls == 1U);

    // Reject invalid receivers and oversized images.
    __ResetMock();
    assert(BcmDisplayStorageCreate(&dma, BcmDisplayBackingScattered, 4096U, 0U, &storage) == OS_EPERMISSIONS);
    assert(BcmDisplayStorageCreate(&dma, BcmDisplayBackingScattered, 4096U, UUID_INVALID, &storage) == OS_EPERMISSIONS);
    assert(BcmDisplayStorageCreate(&dma, BcmDisplayBackingScattered, BCM_DISPLAY_MAX_IMAGE_BYTES + 1ULL, 77U, &storage) == OS_EINVALPARAMS);
}

int
main(void)
{
    __TestSelectBacking();
    __TestScatteredLifecycleAndRetry();
    __TestContiguousLifecycleAndRollback();
    printf("storage_test: PASSED\n");
    return 0;
}
