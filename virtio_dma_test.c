/** Exercise real split rings and block requests with translated, bounced DMA. */
#define __need_minmax
#define PRIuIN "zu"
#define PRIxIN "zx"
// The full barrier of the queue code is where the model of the device looks at
// the available ring, so it is replaced before the queue code is compiled.
#include <os/barrier.h>
#undef dma_mb
#define dma_mb() __TestFullBarrier()
static void __TestFullBarrier(void);
#ifndef VIRTIO_QUEUE_SOURCE
#define VIRTIO_QUEUE_SOURCE "../modules/virtio/common/queue.c"
#endif
#include VIRTIO_QUEUE_SOURCE
#ifndef VIRTIO_BLK_REQUEST_SOURCE
#define VIRTIO_BLK_REQUEST_SOURCE "../modules/virtio/blk/request.c"
#endif
#include VIRTIO_BLK_REQUEST_SOURCE
int read(int descriptor, void* data, unsigned int length);
struct ioset_event {
    unsigned int events;
    union {
        void* context;
    } data;
};
#define IOSETIN 0x1
#define IOSETCTL 0x4
#define IOSETSYN 0x8
#define IOSETLVT 0x1000
#ifndef VIRTIO_BLK_MAIN_SOURCE
#define VIRTIO_BLK_MAIN_SOURCE "../modules/virtio/blk/main.c"
#endif
#include VIRTIO_BLK_MAIN_SOURCE
// device.c is compiled in for its feature negotiation in recovery. The three
// functions this test replaces with doubles below are renamed while it is
// included.
#ifndef VIRTIO_BLK_DEVICE_SOURCE
#define VIRTIO_BLK_DEVICE_SOURCE "../modules/virtio/blk/device.c"
#endif
#define VirtioBlkRecoverDevice                   __DeviceRecoverDevice
#define VirtioBlkDeviceDestroy                   __DeviceDestroy
#define VirtioBlkDeviceHandleConfigurationChange __DeviceHandleConfigurationChange
// The headers were included before the rename, so the renamed functions
// are declared here.
oserr_t __DeviceRecoverDevice(VirtioBlkDevice_t* device);
oserr_t __DeviceDestroy(VirtioBlkDevice_t* device);
oserr_t __DeviceHandleConfigurationChange(VirtioBlkDevice_t* device);
#include VIRTIO_BLK_DEVICE_SOURCE
#undef VirtioBlkRecoverDevice
#undef VirtioBlkDeviceDestroy
#undef VirtioBlkDeviceHandleConfigurationChange
#include "../librt/libds/list.c"
#include "virtio_dma_model.h"
#include <stdio.h>
#include <stdarg.h>
#define CHECK(x) DMA_CHECK(x)

static BusDevice_t g_bus = {.Base.Id = 7};
static unsigned g_replies;
static oserr_t g_result;
static size_t g_completed;
static unsigned g_flushReplies;
static oserr_t g_flushResult;
static bool g_resetFailure;
static bool g_notifyFailure;
static bool g_cancelMonitor;
static unsigned g_monitorSleeps;
static uint16_t g_queueEnabled;
// The device status register (VIRTIO_STATUS_*).
static uint8_t g_deviceStatus;
static uint64_t g_descriptorAddress;
static uint64_t g_usedAddress;
static uint64_t g_availableAddress;
static unsigned g_lockDepth;
// Writes to the notification register of the device.
static unsigned g_notifications;
// Chains in the available ring that the device is sure to see. The driver's
// writes can still be in the store buffer of its CPU until a full barrier.
static uint16_t g_visibleIndex;
// What the device does when it looks at the ring for the last time before it
// sleeps, at the moment of the driver's next full barrier.
enum TestDeviceStep {
    TEST_DEVICE_KEEPS,
    // Asks for notifications again, by clearing the "no notification" flag.
    TEST_DEVICE_CLEARS_FLAG,
    // Asks for a notification for the next chain, by its event index.
    TEST_DEVICE_SETS_EVENT
};
static enum TestDeviceStep g_deviceStep;
static uint16_t g_deviceEvent;
static VirtioBlkDevice_t* g_destroyOnLock;
static unsigned g_eventReads;
static int g_eventRaised = 1;
static int g_eventQueries;
// Features the modelled device offers during negotiation.
static uint64_t g_offeredFeatures;

int
read(
    _In_ int descriptor,
    _Out_ void* data,
    _In_ unsigned int length)
{
    CHECK(descriptor == 42);
    memset(data, 0, length);
    g_eventReads++;
    return length;
}

// The event handler only asks for the interrupt event counter.
int
ioctl(
    _In_ int           descriptor,
    _In_ unsigned long request,
    ...)
{
    va_list arguments;
    int*    value;

    CHECK(descriptor == 42 && request == FIONREAD);
    va_start(arguments, request);
    value = va_arg(arguments, int*);
    va_end(arguments);
    *value = g_eventRaised;
    g_eventQueries++;
    return 0;
}

oserr_t
VirtioBlkDeviceHandleConfigurationChange(
    _InOut_ VirtioBlkDevice_t* device)
{
    CHECK(0);
    return OS_EUNKNOWN;
}

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char* format,
    ...)
{
    (void)level;
    (void)format;
}
void
spinlock_init(
    _InOut_ spinlock_t* lock)
{
    (void)lock;
}
void
spinlock_acquire(
    _InOut_ spinlock_t* lock)
{
    (void)lock;
}
void
spinlock_release(
    _InOut_ spinlock_t* lock)
{
    (void)lock;
}
void
ReadVolatileMemory(
    _In_ const volatile void* source,
    _Out_ volatile void* target,
    _In_ size_t length)
{
    memcpy((void*)target, (const void*)source, length);
}
void
WriteVolatileMemory(
    _Out_ volatile void* target,
    _InOut_ void* source,
    _In_ size_t length)
{
    memcpy((void*)target, source, length);
}
oserr_t
VirtioPciRegionRead(
    _In_ const VirtioPciRegion_t* region,
    _In_ uint32_t offset,
    _In_ size_t width,
    _InOut_ uint64_t* value)
{
    (void)region;
    (void)width;
    *value = 0;
    if (offset == offsetof(VirtioPciCommonConfiguration_t, NumQueues)) {
        *value = 1;
    }
    if (offset == offsetof(VirtioPciCommonConfiguration_t, QueueSize)) {
        *value = 8;
    }
    if (offset == offsetof(VirtioPciCommonConfiguration_t, QueueEnable)) {
        *value = g_queueEnabled;
    }
    if (offset == offsetof(VirtioPciCommonConfiguration_t, DeviceStatus)) {
        *value = g_deviceStatus;
    }
    return OS_EOK;
}
oserr_t
VirtioPciRegionWrite(
    _In_ const VirtioPciRegion_t* region,
    _In_ uint32_t offset,
    _In_ uint64_t value,
    _In_ size_t width)
{
    (void)width;
    if (region->Length == 32) {
        // The device looks at the ring now. It must find every chain.
        g_notifications++;
        CHECK(((VirtioSplitAvailableRing_t*)__TestDmaPointer(g_availableAddress))->RingIndex == g_visibleIndex);
        return g_notifyFailure ? OS_EUNKNOWN : OS_EOK;
    }
    if (offset == offsetof(VirtioPciCommonConfiguration_t, QueueEnable)) {
        g_queueEnabled = value;
    }
    if (offset == offsetof(VirtioPciCommonConfiguration_t, QueueDesc)) {
        g_descriptorAddress = value;
    }
    if (offset == offsetof(VirtioPciCommonConfiguration_t, QueueDriver)) {
        g_availableAddress = value;
    }
    if (offset == offsetof(VirtioPciCommonConfiguration_t, QueueDevice)) {
        g_usedAddress = value;
    }
    return OS_EOK;
}
static void
__TestFullBarrier(void)
{
    VirtioSplitAvailableRing_t* available = __TestDmaPointer(g_availableAddress);
    VirtioSplitUsedRing_t*      used = __TestDmaPointer(g_usedAddress);

    g_visibleIndex = available->RingIndex;
    if (g_deviceStep == TEST_DEVICE_CLEARS_FLAG) {
        used->Flags &= ~VIRTIO_SPLIT_USED_F_NO_NOTIFY;
    } else if (g_deviceStep == TEST_DEVICE_SETS_EVENT) {
        // The event index lies behind the eight entries of the used ring.
        memcpy(&used->Ring[8], &g_deviceEvent, sizeof(g_deviceEvent));
    }
    g_deviceStep = TEST_DEVICE_KEEPS;
}
oserr_t
VirtioPciReset(
    _InOut_ VirtioPciTransport_t* transport)
{
    if (g_resetFailure) {
        return OS_ETIMEOUT;
    }
    transport->ResetGeneration++;
    g_queueEnabled = 0;
    return OS_EOK;
}
oserr_t
VirtioBlkRecoverDevice(
    _InOut_ VirtioBlkDevice_t* device)
{
    return VirtioBlkResetRequestQueue(device);
}
oserr_t
VirtioBlkDeviceDestroy(
    _InOut_ VirtioBlkDevice_t* device)
{
    (void)device;
    CHECK(0);
    return OS_EUNKNOWN;
}
void
gracht_server_defer_message(
    _InOut_ struct gracht_message* message,
    _Out_ struct gracht_message* out)
{
    memcpy(out, message, GRACHT_MESSAGE_DEFERRABLE_SIZE(message));
}
int
ctt_storage_transfer_response(
    _InOut_ struct gracht_message* message,
    _In_ const oserr_t status,
    _In_ const size_t sectors)
{
    (void)message;
    g_replies++;
    g_result = status;
    g_completed = sectors;
    return 0;
}
int
ctt_storage_flush_response(
    _InOut_ struct gracht_message* message,
    _In_ const oserr_t status)
{
    (void)message;
    g_flushReplies++;
    g_flushResult = status;
    return 0;
}
void
usched_mtx_lock(
    _InOut_ struct usched_mtx* lock)
{
    (void)lock;
    CHECK(g_lockDepth++ == 0);
    // Complete yielding teardown before a waiting event obtains the lock.
    if (g_destroyOnLock != NULL) {
        list_remove(&g_devices, &g_destroyOnLock->Header);
        free(g_destroyOnLock);
        g_destroyOnLock = NULL;
    }
}
void
usched_mtx_unlock(
    _InOut_ struct usched_mtx* lock)
{
    (void)lock;
    CHECK(--g_lockDepth == 0);
}
bool
usched_is_cancelled(
    _In_ const void* token)
{
    (void)token;
    return g_cancelMonitor;
}
int
usched_job_sleep_us(
    _In_ uint64_t microseconds)
{
    (void)microseconds;
    // A one-shot kernel failure clears while no new client request or device
    // interrupt occurs. The real monitor must still deliver the pending reply.
    g_dmaFailEnd = 0;
    g_cancelMonitor = true;
    g_monitorSleeps++;
    return 0;
}

static void
__Setup(
    _InOut_ VirtioBlkDevice_t* device)
{
    memset(device, 0, sizeof(*device));
    device->Transport.Device = &g_bus;
    device->Transport.DriverFeatures = VIRTIO_F_VERSION_1;
    device->Transport.Regions[VIRTIO_PCI_CAP_COMMON_CFG - 1].Length = 64;
    device->Transport.Regions[VIRTIO_PCI_CAP_NOTIFY_CFG - 1].Length = 32;
    device->Descriptor.SectorSize = 512;
    device->Descriptor.SectorCount = 1000;
    device->SegmentMax = 2;
    device->SizeMax = 512;
    g_queueEnabled = 0;
    CHECK(DMAOpen(7, UINT64_MAX, &device->Transport.DmaContext) == OS_EOK);
    CHECK(VirtioSplitQueueCreate(&device->Transport, 0, 8, &device->RequestQueue) == OS_EOK);
    CHECK(g_descriptorAddress > UINT32_MAX && g_usedAddress > UINT32_MAX &&
          g_availableAddress > UINT32_MAX);
}

static void
__Teardown(
    _InOut_ VirtioBlkDevice_t* device)
{
    CHECK(VirtioBlkResetRequestQueue(device) == OS_EOK);
    CHECK(!device->RequestQueue && !device->CleanupRequests);
    CHECK(device->Transport.ActiveQueues == 0);
    CHECK(DMAClose(&device->Transport.DmaContext) == OS_EOK);
    CHECK(g_dmaLiveBuffers == 0 && g_dmaLiveMappings == 0);
}

static void
__Complete(
    _InOut_ VirtioBlkDevice_t* device,
    _In_ uint8_t status)
{
    VirtioSplitQueue_t* queue = device->RequestQueue;
    uint16_t head = queue->Available->Ring[queue->UsedIndex % queue->QueueSize];
    VirtioBlkRequest_t* request = queue->Contexts[head];
    uint16_t descriptor = queue->Descriptors[head].Next;
    uint32_t written = 1;
    VirtioSplitDescriptor_t* entry;

    // A flush has no data mapping, so the device never owns memory for it.
    CHECK(request && (request->Kind == VirtioBlkRequestFlush || request->DeviceOwned));
    while (queue->Descriptors[descriptor].Flags & VIRTIO_SPLIT_DESC_F_NEXT) {
        entry = &queue->Descriptors[descriptor];
        if (entry->Flags & VIRTIO_SPLIT_DESC_F_WRITE) {
            memset(__TestDmaPointer(entry->Address), 0x5a, entry->Length);
            written += entry->Length;
        } else {
            CHECK(*(uint8_t*)__TestDmaPointer(entry->Address) == 0x3c);
            CHECK(*((uint8_t*)__TestDmaPointer(entry->Address) + entry->Length - 1) == 0x3c);
        }
        descriptor = entry->Next;
    }
    *(uint8_t*)__TestDmaPointer(queue->Descriptors[descriptor].Address) = status;
    queue->Used->Ring[queue->UsedIndex % queue->QueueSize] =
        (VirtioSplitUsedElement_t){head, written};
    queue->Used->RingIndex++;
}

static void
__TestBlockHandoff(
    void)
{
    VirtioBlkDevice_t device;
    OSHandle_t memory = {0};
    struct gracht_message message = {0};
    unsigned begins = g_dmaBegins;
    unsigned ends = g_dmaEnds;
    unsigned replies = g_replies;
    unsigned maps = g_dmaMaps;
    unsigned notifications = g_notifications;
    unsigned i;

    __Setup(&device);
    CHECK(SHMCreate(&(SHM_t){.Flags = SHM_COMMIT | SHM_CLEAN, .Size = 8192, .Access = 3},
                    &memory) == OS_EOK);
    CHECK(VirtioBlkDeviceTransfer(
              &device, &message, STORAGE_OPERATION_READ, 0, memory.ID, 17, 8) == OS_EOK);
    for (i = 0; i < 4; i++) {
        // Each of the four chains has a notification of its own.
        CHECK(g_notifications == notifications + i + 1);
        __Complete(&device, VIRTIO_BLK_S_OK);
        CHECK(VirtioBlkDeviceHandleInterrupt(&device) == OS_EOK);
        if (i < 3) {
            CHECK(((uint8_t*)SHMBuffer(&memory))[17] == 0);
        }
    }
    CHECK(g_replies == replies + 1 && g_result == OS_EOK && g_completed == 8);
    CHECK(g_dmaBegins == begins + 1 && g_dmaEnds == ends + 1 && g_dmaMaps == maps + 1);
    CHECK(((uint8_t*)SHMBuffer(&memory))[16] == 0 && ((uint8_t*)SHMBuffer(&memory))[17] == 0x5a);
    CHECK(((uint8_t*)SHMBuffer(&memory))[17 + 4096] == 0);

    // Writes must be visible in the separate device view before publication,
    // with the same single handoff across all four descriptor chains.
    memset(SHMBuffer(&memory), 0x3c, 8192);
    CHECK(VirtioBlkDeviceTransfer(
              &device, &message, STORAGE_OPERATION_WRITE, 0, memory.ID, 17, 8) == OS_EOK);
    for (i = 0; i < 4; i++) {
        __Complete(&device, VIRTIO_BLK_S_OK);
        CHECK(VirtioBlkDeviceHandleInterrupt(&device) == OS_EOK);
    }
    CHECK(g_replies == replies + 2 && g_result == OS_EOK && g_completed == 8);
    CHECK(g_dmaBegins == begins + 2 && g_dmaEnds == ends + 2 && g_dmaMaps == maps + 2);
    CHECK(g_notifications == notifications + 8);

    // A later device error copies back only earlier successful read chunks.
    memset(SHMBuffer(&memory), 0, 8192);
    CHECK(VirtioBlkDeviceTransfer(
              &device, &message, STORAGE_OPERATION_READ, 0, memory.ID, 17, 8) == OS_EOK);
    __Complete(&device, VIRTIO_BLK_S_OK);
    CHECK(VirtioBlkDeviceHandleInterrupt(&device) == OS_EOK);
    __Complete(&device, VIRTIO_BLK_S_IOERR);
    CHECK(VirtioBlkDeviceHandleInterrupt(&device) == OS_EOK);
    CHECK(g_replies == replies + 3 && g_result != OS_EOK && g_completed == 2);
    CHECK(((uint8_t*)SHMBuffer(&memory))[17 + 1023] == 0x5a);
    CHECK(((uint8_t*)SHMBuffer(&memory))[17 + 1024] == 0);
    CHECK(SHMRelease(&memory) == OS_EOK);
    __Teardown(&device);
}

static void
__TestCompletionRetry(
    void)
{
    VirtioBlkDevice_t device;
    OSHandle_t memory = {0};
    struct gracht_message message = {0};
    unsigned replies = g_replies;

    __Setup(&device);
    CHECK(SHMCreate(&(SHM_t){.Flags = SHM_COMMIT | SHM_CLEAN, .Size = 4096, .Access = 3},
                    &memory) == OS_EOK);
    CHECK(VirtioBlkDeviceTransfer(
              &device, &message, STORAGE_OPERATION_READ, 0, memory.ID, 0, 1) == OS_EOK);
    __Complete(&device, VIRTIO_BLK_S_OK);
    g_dmaFailEnd = 1;
    CHECK(VirtioBlkDeviceHandleInterrupt(&device) == OS_EOK);
    CHECK(device.CleanupRequests && g_replies == replies && g_dmaLiveMappings == 1);
    CHECK(((uint8_t*)SHMBuffer(&memory))[0] == 0);
    ELEMENT_INIT(&device.Header, 0, &device);
    list_append(&g_devices, &device.Header);
    g_cancelMonitor = false;
    __CleanupMonitor(NULL, NULL);
    list_remove(&g_devices, &device.Header);
    CHECK(g_monitorSleeps == 1 && g_replies == replies + 1);
    CHECK(!device.CleanupRequests && ((uint8_t*)SHMBuffer(&memory))[0] == 0x5a);
    __Teardown(&device);
    CHECK(SHMRelease(&memory) == OS_EOK);
}

static void
__TestCleanupFailures(
    void)
{
    VirtioBlkDevice_t device;
    OSHandle_t memory = {0};
    struct gracht_message message = {0};
    unsigned replies;
    unsigned stage;

    for (stage = 0; stage < 4; stage++) {
        __Setup(&device);
        CHECK(SHMCreate(&(SHM_t){.Flags = SHM_COMMIT | SHM_CLEAN, .Size = 4096, .Access = 3},
                        &memory) == OS_EOK);
        replies = g_replies;
        CHECK(VirtioBlkDeviceTransfer(
                  &device, &message, STORAGE_OPERATION_READ, 0, memory.ID, 0, 1) == OS_EOK);
        g_resetFailure = true;
        CHECK(VirtioBlkResetRequestQueue(&device) == OS_ETIMEOUT);
        CHECK(g_dmaLiveMappings == 1 && g_replies == replies);
        g_resetFailure = false;
        g_dmaFailEnd = stage == 0;
        g_dmaFailUnmap = stage == 1;
        g_dmaFailFree = stage == 2;
        g_dmaFailClose = stage == 3;
        if (stage < 3) {
            CHECK(VirtioBlkResetRequestQueue(&device) != OS_EOK);
            CHECK(device.CleanupRequests && g_replies == replies);
        } else {
            CHECK(VirtioBlkResetRequestQueue(&device) == OS_EOK);
            CHECK(DMAClose(&device.Transport.DmaContext) != OS_EOK);
            CHECK(device.Transport.DmaContext);
        }
        g_dmaFailEnd = g_dmaFailUnmap = g_dmaFailFree = g_dmaFailClose = 0;
        __Teardown(&device);
        CHECK(g_replies == replies + 1 && g_result == OS_ECANCELLED);
        CHECK(((uint8_t*)SHMBuffer(&memory))[0] == 0);
        CHECK(SHMRelease(&memory) == OS_EOK);
    }
}

static void
__TestSetupRollback(
    void)
{
    VirtioBlkDevice_t device;
    OSHandle_t memory = {0};
    struct gracht_message message = {0};
    unsigned replies = g_replies;

    __Setup(&device);
    CHECK(SHMCreate(&(SHM_t){.Flags = SHM_COMMIT | SHM_CLEAN, .Size = 4096, .Access = 3},
                    &memory) == OS_EOK);
    g_dmaFailMap = 1;
    g_dmaFailFree = 1;
    CHECK(VirtioBlkDeviceTransfer(
              &device, &message, STORAGE_OPERATION_READ, 0, memory.ID, 0, 1) == OS_EOOM);
    CHECK(device.CleanupRequests && !device.CleanupRequests->Deferred);
    CHECK(g_replies == replies && g_dmaLiveMappings == 0);
    g_dmaFailFree = 0;
    CHECK(VirtioBlkRetryRequests(&device) == OS_EOK);
    CHECK(!device.CleanupRequests && g_replies == replies);
    __Teardown(&device);
    CHECK(SHMRelease(&memory) == OS_EOK);
}

static void
__TestQueueRollback(
    void)
{
    VirtioBlkDevice_t device;
    VirtioSplitQueue_t* queue = NULL;

    __Setup(&device);
    CHECK(VirtioBlkResetRequestQueue(&device) == OS_EOK);
    g_dmaFailAllocate = 2;
    g_dmaFailFree = 1;
    CHECK(VirtioSplitQueueCreate(&device.Transport, 0, 8, &queue) == OS_EOOM);
    CHECK(queue && device.Transport.ActiveQueues == 1 && g_dmaLiveBuffers == 1);
    CHECK(VirtioSplitQueueDestroy(queue) != OS_EOK);
    CHECK(device.Transport.ActiveQueues == 1);
    g_dmaFailFree = 0;
    CHECK(VirtioSplitQueueDestroy(queue) == OS_EOK);
    CHECK(!device.Transport.ActiveQueues && !g_dmaLiveBuffers);
    __Teardown(&device);
}

// Publish one chain whose buffer is never looked at.
static oserr_t
__Publish(
    _In_ VirtioSplitQueue_t* queue)
{
    return VirtioSplitQueuePublish(queue, &(VirtioQueueBuffer_t){.Address = 0x1000, .Length = 1}, 1, NULL, NULL);
}

// Take every chain out of the queue after a reset, and create the queue again.
// firstIndex is the number of chains that the new queue has seen already.
static VirtioSplitQueue_t*
__RenewQueue(
    _InOut_ VirtioBlkDevice_t* device,
    _In_    uint16_t           firstIndex)
{
    VirtioQueueCompletion_t completion;
    VirtioSplitQueue_t*     queue;

    CHECK(VirtioPciReset(&device->Transport) == OS_EOK);
    while (VirtioSplitQueueAbort(device->RequestQueue, &completion) == OS_EOK) { }
    CHECK(VirtioSplitQueueDestroy(device->RequestQueue) == OS_EOK);
    device->RequestQueue = NULL;
    CHECK(VirtioSplitQueueCreate(&device->Transport, 0, 8, &device->RequestQueue) == OS_EOK);
    queue = device->RequestQueue;
    queue->AvailableIndex = queue->NotifiedIndex = queue->UsedIndex = firstIndex;
    queue->Available->RingIndex = queue->Used->RingIndex = firstIndex;
    g_visibleIndex = firstIndex;
    return queue;
}

// Publishing leaves the device alone, and one notification covers all chains
// that were published since the last one.
static void
__TestPublishAndNotify(
    void)
{
    VirtioBlkDevice_t   device;
    VirtioSplitQueue_t* queue;
    VirtioQueueBuffer_t buffer = {.Address = 0x1000, .Length = 1};
    VirtioQueueBuffer_t invalid = {.Address = 0x1000};
    uint16_t            head = 0xffff;
    unsigned            notifications = g_notifications;
    unsigned            i;

    __Setup(&device);
    queue = __RenewQueue(&device, 0);
    CHECK(VirtioSplitQueueNotify(NULL) == OS_EINVALPARAMS);
    CHECK(VirtioSplitQueuePublish(NULL, &buffer, 1, NULL, NULL) == OS_EINVALPARAMS);
    CHECK(VirtioSplitQueuePublish(queue, &invalid, 1, NULL, NULL) == OS_EINVALPARAMS);
    CHECK(VirtioSplitQueuePublish(queue, &buffer, 9, NULL, NULL) == OS_EINVALPARAMS);
    CHECK(VirtioSplitQueueNotify(queue) == OS_EOK && g_notifications == notifications);

    CHECK(VirtioSplitQueuePublish(queue, &buffer, 1, &device, &head) == OS_EOK);
    CHECK(queue->Contexts[head] == &device && queue->Available->Ring[0] == head);
    CHECK(queue->Descriptors[head].Address == 0x1000);
    for (i = 0; i < 2; i++) {
        CHECK(__Publish(queue) == OS_EOK);
    }
    CHECK(queue->Available->RingIndex == 3 && queue->InFlight == 3 && g_notifications == notifications);
    CHECK(VirtioSplitQueueNotify(queue) == OS_EOK && g_notifications == notifications + 1);
    CHECK(VirtioSplitQueueNotify(queue) == OS_EOK && g_notifications == notifications + 1);

    // A submit covers a chain that was published before it.
    CHECK(__Publish(queue) == OS_EOK);
    CHECK(VirtioSplitQueueSubmit(queue, &buffer, 1, NULL, NULL) == OS_EOK);
    CHECK(g_notifications == notifications + 2);
    CHECK(VirtioSplitQueueNotify(queue) == OS_EOK && g_notifications == notifications + 2);

    // A full queue changes nothing.
    for (i = 0; i < 3; i++) {
        CHECK(__Publish(queue) == OS_EOK);
    }
    CHECK(__Publish(queue) == OS_EBUSY && queue->Available->RingIndex == 8);

    // A device that works through the ring wants no notification.
    queue->Used->Flags = VIRTIO_SPLIT_USED_F_NO_NOTIFY;
    CHECK(VirtioSplitQueueNotify(queue) == OS_EOK && g_notifications == notifications + 2);

    // It may fall asleep just before it could see the new chain. The flag that
    // was read before the barrier is stale then.
    queue = __RenewQueue(&device, 0);
    queue->Used->Flags = VIRTIO_SPLIT_USED_F_NO_NOTIFY;
    CHECK(__Publish(queue) == OS_EOK);
    g_deviceStep = TEST_DEVICE_CLEARS_FLAG;
    CHECK(VirtioSplitQueueNotify(queue) == OS_EOK && g_notifications == notifications + 3);
    (void)__RenewQueue(&device, 0);
    __Teardown(&device);
}

// With EVENT_IDX the device names the chain that it wants to be notified about.
// It can be any chain of a batch, and the indices wrap at 16 bits.
static void
__TestNotifyEventIndex(
    void)
{
    const uint16_t      starts[] = {0, 65534};
    VirtioBlkDevice_t   device;
    VirtioSplitQueue_t* queue;
    unsigned            notifications = g_notifications;
    unsigned            i;
    uint16_t            event;

    __Setup(&device);
    device.Transport.DriverFeatures |= VIRTIO_F_RING_EVENT_IDX;
    for (i = 0; i < 2; i++) {
        // Chains 0 to 2 are new. Chain 3 is not there yet, and the last one
        // before the batch has been dealt with.
        for (event = 0; event < 5; event++) {
            queue = __RenewQueue(&device, starts[i]);
            *queue->AvailableEvent = (uint16_t)(starts[i] + event - 1);
            CHECK(__Publish(queue) == OS_EOK && __Publish(queue) == OS_EOK && __Publish(queue) == OS_EOK);
            CHECK(g_notifications == notifications);
            CHECK(VirtioSplitQueueNotify(queue) == OS_EOK);
            notifications += event >= 1 && event <= 3;
            CHECK(g_notifications == notifications);
        }
    }

    // The device moves its event to the new chain just before it could see it.
    queue = __RenewQueue(&device, 0);
    *queue->AvailableEvent = 5;
    CHECK(__Publish(queue) == OS_EOK);
    g_deviceEvent = 0;
    g_deviceStep = TEST_DEVICE_SETS_EVENT;
    CHECK(VirtioSplitQueueNotify(queue) == OS_EOK && g_notifications == notifications + 1);
    (void)__RenewQueue(&device, 0);
    __Teardown(&device);
}

// After a failed notification the chains stay in the queue, which takes no new
// ones until it is reset. The failure is reported once.
static void
__TestNotifyFailure(
    void)
{
    VirtioBlkDevice_t   device;
    VirtioSplitQueue_t* queue;
    VirtioQueueBuffer_t buffer = {.Address = 0x1000, .Length = 1};
    unsigned            notifications = g_notifications;

    __Setup(&device);
    queue = __RenewQueue(&device, 0);
    CHECK(__Publish(queue) == OS_EOK && __Publish(queue) == OS_EOK);
    g_notifyFailure = true;
    CHECK(VirtioSplitQueueNotify(queue) == OS_EUNKNOWN && g_notifications == notifications + 1);
    CHECK(queue->InFlight == 2 && queue->Available->RingIndex == 2);
    CHECK(__Publish(queue) == OS_EDEVFAULT);
    CHECK(VirtioSplitQueueSubmit(queue, &buffer, 1, NULL, NULL) == OS_EDEVFAULT);
    CHECK(VirtioSplitQueueNotify(queue) == OS_EOK && g_notifications == notifications + 1);

    // The chain of a submit is in the queue too.
    queue = __RenewQueue(&device, 0);
    CHECK(VirtioSplitQueueSubmit(queue, &buffer, 1, NULL, NULL) == OS_EINPROGRESS && queue->InFlight == 1);
    CHECK(g_notifications == notifications + 2);
    g_notifyFailure = false;

    // The device forgets the queue in a reset, so it is not notified after one.
    queue = __RenewQueue(&device, 0);
    CHECK(__Publish(queue) == OS_EOK);
    CHECK(VirtioPciReset(&device.Transport) == OS_EOK);
    CHECK(VirtioSplitQueueNotify(queue) == OS_EDEVFAULT && g_notifications == notifications + 2);
    (void)__RenewQueue(&device, 0);
    __Teardown(&device);
}

static void
__TestIpcEventWhileDeviceLocked(void)
{
    struct ioset_event  event = { 0 };
    const unsigned int flags[] = { 0, IOSETIN, IOSETCTL, IOSETIN | IOSETCTL | IOSETLVT };
    size_t             i;

    // Registration holds the device lock while waiting for PCI configuration
    // replies. The event loop must still dispatch IPC during that wait.
    usched_mtx_lock(&g_lock);
    for (i = 0; i < sizeof(flags) / sizeof(flags[0]); i++) {
        event.events = flags[i];
        CHECK(OnEvent(&event) == OS_ENOENT);
        CHECK(g_lockDepth == 1 && g_eventReads == 0);
    }
    CHECK(OnEvent(NULL) == OS_ENOENT);
    usched_mtx_unlock(&g_lock);
}

// The header of the next chain the device takes from the queue.
static VirtioBlkRequestHeader_t*
__NextHeader(
    _In_ VirtioBlkDevice_t* device)
{
    VirtioSplitQueue_t* queue = device->RequestQueue;
    uint16_t head = queue->Available->Ring[queue->UsedIndex % queue->QueueSize];

    return __TestDmaPointer(queue->Descriptors[head].Address);
}

static void
__TestFlush(
    void)
{
    VirtioBlkDevice_t device;
    VirtioSplitQueue_t* queue;
    VirtioBlkRequestHeader_t* header;
    struct gracht_message message = {0};
    unsigned replies = g_replies;
    unsigned flushes = g_flushReplies;
    unsigned maps = g_dmaMaps;
    unsigned begins = g_dmaBegins;
    uint16_t head;
    unsigned i;

    __Setup(&device);

    // A device without VIRTIO_BLK_F_FLUSH writes through and is never sent
    // a flush request.
    CHECK(VirtioBlkDeviceFlush(&device, &message) == OS_EINVALPARAMS);
    CHECK(device.RequestQueue->FreeDescriptors == 8 && g_flushReplies == flushes);

    // One chain: a device-readable header with VIRTIO_BLK_T_FLUSH and sector
    // zero, then the device-writable status byte. No data, no DMA mapping.
    device.Features |= VIRTIO_BLK_F_FLUSH;
    CHECK(VirtioBlkDeviceFlush(&device, &message) == OS_EOK);
    queue = device.RequestQueue;
    head = queue->Available->Ring[queue->UsedIndex % queue->QueueSize];
    CHECK(queue->FreeDescriptors == 6);
    CHECK(!(queue->Descriptors[head].Flags & VIRTIO_SPLIT_DESC_F_WRITE));
    CHECK(queue->Descriptors[head].Length == sizeof(VirtioBlkRequestHeader_t));
    CHECK(queue->Descriptors[queue->Descriptors[head].Next].Flags == VIRTIO_SPLIT_DESC_F_WRITE);
    CHECK(queue->Descriptors[queue->Descriptors[head].Next].Length == 1);
    header = __NextHeader(&device);
    CHECK(header->Type == VIRTIO_BLK_T_FLUSH && header->Sector == 0 && header->Reserved == 0);
    CHECK(g_dmaMaps == maps && g_dmaBegins == begins && g_flushReplies == flushes);
    __Complete(&device, VIRTIO_BLK_S_OK);
    CHECK(VirtioBlkDeviceHandleInterrupt(&device) == OS_EOK);
    CHECK(g_flushReplies == flushes + 1 && g_flushResult == OS_EOK && g_replies == replies);
    CHECK(queue->FreeDescriptors == 8);

    // A device error fails the flush.
    CHECK(VirtioBlkDeviceFlush(&device, &message) == OS_EOK);
    __Complete(&device, VIRTIO_BLK_S_IOERR);
    CHECK(VirtioBlkDeviceHandleInterrupt(&device) == OS_EOK);
    CHECK(g_flushReplies == flushes + 2 && g_flushResult == OS_EDEVFAULT);

    // A full queue answers OS_EBUSY. Four flushes fill the eight descriptors.
    for (i = 0; i < 4; i++) {
        CHECK(VirtioBlkDeviceFlush(&device, &message) == OS_EOK);
    }
    CHECK(g_flushReplies == flushes + 2 && queue->FreeDescriptors == 0);
    CHECK(VirtioBlkDeviceFlush(&device, &message) == OS_EOK);
    CHECK(g_flushReplies == flushes + 3 && g_flushResult == OS_EBUSY);

    // A reset cancels every queued flush through the flush answer.
    CHECK(VirtioBlkResetRequestQueue(&device) == OS_EOK);
    CHECK(g_flushReplies == flushes + 7 && g_flushResult == OS_ECANCELLED && g_replies == replies);
    CHECK(VirtioSplitQueueCreate(&device.Transport, 0, 8, &device.RequestQueue) == OS_EOK);

    // A flush whose metadata cannot be freed at reset waits on the cleanup
    // list, and is answered once cleanup succeeds.
    CHECK(VirtioBlkDeviceFlush(&device, &message) == OS_EOK);
    g_dmaFailFree = 1;
    CHECK(VirtioBlkResetRequestQueue(&device) != OS_EOK);
    CHECK(device.CleanupRequests && g_flushReplies == flushes + 7);
    g_dmaFailFree = 0;
    CHECK(VirtioBlkRetryRequests(&device) == OS_EOK);
    CHECK(!device.CleanupRequests && g_flushReplies == flushes + 8 && g_flushResult == OS_ECANCELLED);

    // A failed notification recovers the device, which cancels the flush.
    CHECK(VirtioBlkResetRequestQueue(&device) == OS_EOK);
    CHECK(VirtioSplitQueueCreate(&device.Transport, 0, 8, &device.RequestQueue) == OS_EOK);
    g_notifyFailure = true;
    CHECK(VirtioBlkDeviceFlush(&device, &message) == OS_EOK);
    g_notifyFailure = false;
    CHECK(g_flushReplies == flushes + 9 && g_flushResult == OS_ECANCELLED);
    CHECK(!device.RequestQueue && !device.CleanupRequests);
    CHECK(VirtioSplitQueueCreate(&device.Transport, 0, 8, &device.RequestQueue) == OS_EOK);

    // Teardown with a flush in the queue answers it once.
    CHECK(VirtioBlkDeviceFlush(&device, &message) == OS_EOK);
    __Teardown(&device);
    CHECK(g_flushReplies == flushes + 10 && g_flushResult == OS_ECANCELLED);
    CHECK(g_replies == replies && g_dmaMaps == maps && g_dmaBegins == begins);
}

// The IPC handler: an unknown disk, a disk that writes through and a disk
// with a write-back cache.
static void
__TestFlushInvocation(
    void)
{
    VirtioBlkDevice_t device;
    struct gracht_message message = {0};
    unsigned flushes = g_flushReplies;

    __Setup(&device);
    device.Descriptor.DeviceID = 23;
    ELEMENT_INIT(&device.Header, (void*)(uintptr_t)9, &device);
    list_append(&g_devices, &device.Header);

    ctt_storage_flush_invocation(&message, 24);
    CHECK(g_flushReplies == flushes + 1 && g_flushResult == OS_ENOENT && g_lockDepth == 0);
    ctt_storage_flush_invocation(&message, 23);
    CHECK(g_flushReplies == flushes + 2 && g_flushResult == OS_EOK);
    CHECK(device.RequestQueue->FreeDescriptors == 8);

    device.Features |= VIRTIO_BLK_F_FLUSH;
    ctt_storage_flush_invocation(&message, 23);
    CHECK(g_flushReplies == flushes + 2 && device.RequestQueue->FreeDescriptors == 6);
    __Complete(&device, VIRTIO_BLK_S_OK);
    CHECK(VirtioBlkDeviceHandleInterrupt(&device) == OS_EOK);
    CHECK(g_flushReplies == flushes + 3 && g_flushResult == OS_EOK);

    list_remove(&g_devices, &device.Header);
    __Teardown(&device);
}

// Transport and configuration doubles for recovery in device.c. The device
// accepts the features it offers that the driver supports.
// g_negotiateStatus makes the feature negotiation fail, as a device that
// stopped working would.
static oserr_t g_negotiateStatus = OS_EOK;

oserr_t
VirtioPciNegotiateFeatures(
    _InOut_ VirtioPciTransport_t* transport,
    _In_    uint64_t              supportedFeatures,
    _In_    uint64_t              requiredFeatures,
    _Out_   uint64_t*             negotiatedFeatures)
{
    (void)transport;
    if (g_negotiateStatus != OS_EOK) {
        return g_negotiateStatus;
    }
    CHECK((g_offeredFeatures & requiredFeatures) == requiredFeatures);
    *negotiatedFeatures = g_offeredFeatures & supportedFeatures;
    return OS_EOK;
}
oserr_t
VirtioBlkReadConfiguration(
    _InOut_ VirtioBlkDevice_t* device)
{
    (void)device;
    return OS_EOK;
}
oserr_t
VirtioPciFinishInitialization(
    _InOut_ VirtioPciTransport_t* transport)
{
    (void)transport;
    return OS_EOK;
}
// Only the unregister reason tests let a device fail.
static unsigned g_setFailed;
static bool     g_failureExpected;

void
VirtioPciSetFailed(
    _InOut_ VirtioPciTransport_t* transport)
{
    (void)transport;
    CHECK(g_failureExpected);
    g_setFailed++;
}

// The interrupt and transport teardown of VirtioBlkDeviceDestroy. Only the
// unregister reason test runs it, on a device from __Setup.
oserr_t
VirtioBlkUnregisterInterrupt(
    _In_ VirtioBlkDevice_t* device)
{
    (void)device;
    return OS_EOK;
}
oserr_t
VirtioPciTransportDestroy(
    _InOut_ VirtioPciTransport_t* transport)
{
    return DMAClose(&transport->DmaContext);
}

// Recovery and a failed device unregister the disk, and so does the
// teardown. Only the unregister reason tests expect it.
uuid_t
OSServiceGetFile(void)
{
    return 10;
}
gracht_client_t*
GetGrachtClient(void)
{
    return NULL;
}
int
__crt_get_server_iod(void)
{
    return 11;
}
uuid_t
GetNativeHandle(
    _In_ int descriptor)
{
    (void)descriptor;
    return 12;
}
static unsigned                           g_unregisters;
static enum sys_storage_unregister_reason g_unregisterReason;

int
sys_storage_unregister(
    _In_ gracht_client_t*                         client,
    _In_ struct gracht_message_context*           context,
    _In_ const uuid_t                             driverId,
    _In_ const uuid_t                             deviceId,
    _In_ const enum sys_storage_unregister_reason reason)
{
    (void)client;
    (void)context;
    CHECK(driverId == 12 && deviceId == 27);
    g_unregisters++;
    g_unregisterReason = reason;
    return 0;
}
int
gracht_client_abandon(
    _In_ gracht_client_t*               client,
    _In_ struct gracht_message_context* context)
{
    (void)client;
    (void)context;
    CHECK(g_unregisters != 0);
    return 0;
}

// Recovery negotiates VIRTIO_BLK_F_FLUSH when the device offers it, and the
// flush handler then sends the flush to the device. A device that does not
// offer it ends up without it, and flushes are answered at once.
static void
__TestFlushNegotiation(
    void)
{
    VirtioBlkDevice_t device;
    struct gracht_message message = {0};
    unsigned flushes = g_flushReplies;

    __Setup(&device);
    device.Descriptor.DeviceID = 25;
    ELEMENT_INIT(&device.Header, (void*)(uintptr_t)11, &device);
    list_append(&g_devices, &device.Header);

    g_offeredFeatures = VIRTIO_F_VERSION_1 | VIRTIO_BLK_F_FLUSH;
    CHECK(__DeviceRecoverDevice(&device) == OS_EOK);
    CHECK((device.Features & VIRTIO_BLK_F_FLUSH) && device.RequestQueue != NULL);
    ctt_storage_flush_invocation(&message, 25);
    CHECK(g_flushReplies == flushes && device.RequestQueue->FreeDescriptors == 6);
    __Complete(&device, VIRTIO_BLK_S_OK);
    CHECK(VirtioBlkDeviceHandleInterrupt(&device) == OS_EOK);
    CHECK(g_flushReplies == flushes + 1 && g_flushResult == OS_EOK);

    g_offeredFeatures = VIRTIO_F_VERSION_1;
    CHECK(__DeviceRecoverDevice(&device) == OS_EOK);
    CHECK(!(device.Features & VIRTIO_BLK_F_FLUSH));
    ctt_storage_flush_invocation(&message, 25);
    CHECK(g_flushReplies == flushes + 2 && g_flushResult == OS_EOK);
    CHECK(device.RequestQueue->FreeDescriptors == 8);

    list_remove(&g_devices, &device.Header);
    __Teardown(&device);
}

// A request waiting on the cleanup list is cleaned up and answered before a
// flush is queued. When that cleanup fails again, the flush is answered with
// its error and nothing is queued.
static void
__TestFlushAfterCleanupRetry(
    void)
{
    VirtioBlkDevice_t device;
    OSHandle_t memory = {0};
    struct gracht_message message = {0};
    unsigned replies = g_replies;
    unsigned flushes = g_flushReplies;

    __Setup(&device);
    device.Features |= VIRTIO_BLK_F_FLUSH;
    device.Descriptor.DeviceID = 26;
    ELEMENT_INIT(&device.Header, (void*)(uintptr_t)12, &device);
    list_append(&g_devices, &device.Header);
    CHECK(SHMCreate(&(SHM_t){.Flags = SHM_COMMIT | SHM_CLEAN, .Size = 4096, .Access = 3},
                    &memory) == OS_EOK);

    // The transfer completes, but its DMA cleanup fails and it waits.
    CHECK(VirtioBlkDeviceTransfer(
              &device, &message, STORAGE_OPERATION_READ, 0, memory.ID, 0, 1) == OS_EOK);
    __Complete(&device, VIRTIO_BLK_S_OK);
    g_dmaFailEnd = 1;
    CHECK(VirtioBlkDeviceHandleInterrupt(&device) == OS_EOK);
    CHECK(device.CleanupRequests && g_replies == replies);

    // The cleanup still fails: the flush gets that error and is not queued.
    ctt_storage_flush_invocation(&message, 26);
    CHECK(g_flushReplies == flushes + 1 && g_flushResult == OS_EUNKNOWN);
    CHECK(device.CleanupRequests && g_replies == replies);
    CHECK(device.RequestQueue->FreeDescriptors == 8);

    // The cleanup succeeds: the waiting transfer is answered first, then the
    // flush is queued.
    g_dmaFailEnd = 0;
    ctt_storage_flush_invocation(&message, 26);
    CHECK(!device.CleanupRequests && g_replies == replies + 1 && g_result == OS_EOK);
    CHECK(g_flushReplies == flushes + 1 && device.RequestQueue->FreeDescriptors == 6);
    __Complete(&device, VIRTIO_BLK_S_OK);
    CHECK(VirtioBlkDeviceHandleInterrupt(&device) == OS_EOK);
    CHECK(g_flushReplies == flushes + 2 && g_flushResult == OS_EOK);

    list_remove(&g_devices, &device.Header);
    __Teardown(&device);
    CHECK(SHMRelease(&memory) == OS_EOK);
}

// A device that fails, in recovery or by setting FAILED in its status, is
// gone for filed. The teardown unregisters a working device, which filed may
// still flush. A device is unregistered once.
static void
__TestUnregisterReasons(
    void)
{
    VirtioBlkDevice_t  device;
    VirtioBlkDevice_t* destroyed;
    unsigned           unregisters = g_unregisters;

    // Recovery fails: the device is marked failed and its disk is gone.
    __Setup(&device);
    device.Descriptor.DeviceID = 27;
    device.Registered = 1;
    g_failureExpected = true;
    g_negotiateStatus = OS_EDEVFAULT;
    CHECK(__DeviceRecoverDevice(&device) == OS_EDEVFAULT);
    CHECK(g_setFailed == 1 && g_unregisters == unregisters + 1 && !device.Registered);
    CHECK(g_unregisterReason == SYS_STORAGE_UNREGISTER_REASON_DISK_GONE);
    g_negotiateStatus = OS_EOK;
    g_failureExpected = false;
    __Teardown(&device);

    // The device reports FAILED in its status.
    __Setup(&device);
    device.Descriptor.DeviceID = 27;
    device.Registered = 1;
    g_deviceStatus = VIRTIO_STATUS_FAILED;
    CHECK(__DeviceHandleConfigurationChange(&device) == OS_EDEVFAULT);
    CHECK(g_unregisters == unregisters + 2 && !device.Registered);
    CHECK(g_unregisterReason == SYS_STORAGE_UNREGISTER_REASON_DISK_GONE);
    g_deviceStatus = 0;
    __Teardown(&device);

    // The teardown of a working device, and of one already unregistered.
    destroyed = malloc(sizeof(*destroyed));
    CHECK(destroyed != NULL);
    __Setup(destroyed);
    destroyed->BusDevice = malloc(sizeof(BusDevice_t));
    CHECK(destroyed->BusDevice != NULL);
    destroyed->Descriptor.DeviceID = 27;
    destroyed->Registered = 1;
    CHECK(__DeviceDestroy(destroyed) == OS_EOK);
    CHECK(g_unregisters == unregisters + 3);
    CHECK(g_unregisterReason == SYS_STORAGE_UNREGISTER_REASON_DRIVER_STOPPING);
    CHECK(g_dmaLiveBuffers == 0 && g_dmaLiveMappings == 0);
    destroyed = malloc(sizeof(*destroyed));
    CHECK(destroyed != NULL);
    __Setup(destroyed);
    destroyed->BusDevice = malloc(sizeof(BusDevice_t));
    CHECK(destroyed->BusDevice != NULL);
    CHECK(__DeviceDestroy(destroyed) == OS_EOK && g_unregisters == unregisters + 3);
}

int
main(
    void)
{
    VirtioBlkDevice_t* device = calloc(1, sizeof(*device));
    struct ioset_event event = {.events = IOSETSYN, .data.context = (void*)(uintptr_t)17};

    CHECK(device != NULL);
    __TestIpcEventWhileDeviceLocked();
    device->BusDevice = &g_bus;
    device->Descriptor.DeviceID = 17;
    device->EventDescriptor = 42;
    ELEMENT_INIT(&device->Header, 0, device);
    list_append(&g_devices, &device->Header);
    CHECK(OnEvent(&event) == OS_EOK && g_eventReads == 1);

    // A second interrupt that lands after the loop took the first event shares
    // the raised counter, so its own event finds the counter at 0. That event
    // is still ours. It must not read, and must not reach the IPC server.
    g_eventRaised = 0;
    CHECK(OnEvent(&event) == OS_EOK && g_eventReads == 1 && g_eventQueries == 2);
    g_eventRaised = 1;
    g_destroyOnLock = device;
    CHECK(OnEvent(&event) == OS_ENOENT && g_eventReads == 1);
    __TestBlockHandoff();
    __TestCompletionRetry();
    __TestCleanupFailures();
    __TestQueueRollback();
    __TestPublishAndNotify();
    __TestNotifyEventIndex();
    __TestNotifyFailure();
    __TestSetupRollback();
    __TestFlush();
    __TestFlushInvocation();
    __TestFlushNegotiation();
    __TestUnregisterReasons();
    __TestFlushAfterCleanupRetry();
    puts("Virtio queue: publish without a notification, one for a batch, event index, device that falls "
         "asleep, failed notification and reset passed");
    puts("Virtio flush: write-through answer, flush chain, device error, full queue, reset, cleanup "
         "retry, failed notification, teardown, feature negotiation and cleanup before a flush passed");
    puts("Virtio DMA: IPC dispatch during setup, translated rings, ordinary SHM, one handoff "
         "across chunks, lone-response retry, rollback and teardown passed");
    return 0;
}
