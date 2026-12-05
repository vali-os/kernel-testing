/**
 * Run the real Virtio PCI transport (modules/virtio/common/pci.c) against a
 * model of one PCI function. The model records bus control requests, device
 * status writes and DMA context calls in order.
 *
 * The tests check when bus mastering (the device's ability to read and write
 * memory) is turned on, and that VIRTIO_F_ACCESS_PLATFORM is offered, and
 * required when the DMA context is translated by an IOMMU. A device that the
 * driver refuses must never get bus mastering.
 */
#define __need_minmax
#define PRIuIN "zu"
#define PRIxIN "zx"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef VIRTIO_PCI_SOURCE
#define VIRTIO_PCI_SOURCE "../modules/virtio/common/pci.c"
#endif
#include VIRTIO_PCI_SOURCE

// A failed check prints "line N: ..." and exits with 1. The mutation runner
// only counts that exit as a rejected mutation.
#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
#define FIELD(name) offsetof(VirtioPciCommonConfiguration_t, name)

// BAR 0 layout of the modelled device. Common registers start at 0, the
// notification region at 0x100 and the ISR status at 0x200.
#define TEST_BAR_LENGTH        0x1000
#define TEST_NOTIFY_OFFSET     0x100
#define TEST_ISR_OFFSET        0x200
#define TEST_OPERATION_LIMIT   64
#define TEST_DEVICE_ID         7
#define TEST_REFUSAL_TEXT      "ACCESS_PLATFORM"
// Features a driver asks for besides the ones the transport adds.
#define TEST_DRIVER_FEATURES   VIRTIO_F_RING_EVENT_IDX

enum TestOperationType {
    TEST_OPERATION_BUS_CONTROL,
    TEST_OPERATION_STATUS_WRITE,
    TEST_OPERATION_DMA_OPEN,
    TEST_OPERATION_DMA_FLAGS,
    TEST_OPERATION_DMA_CLOSE
};

/**
 * @brief One recorded call into the model. Value holds the bus control flags
 * for TEST_OPERATION_BUS_CONTROL and the written status for
 * TEST_OPERATION_STATUS_WRITE.
 */
struct TestOperation {
    enum TestOperationType Type;
    unsigned int           Value;
};

static uint8_t              g_config[256];
static uint8_t              g_registers[TEST_BAR_LENGTH];
static BusDevice_t          g_busDevice;
static uint64_t             g_deviceFeatures;
static uint64_t             g_driverFeatures;
static uint32_t             g_dmaFlags;
static oserr_t              g_dmaFlagsResult;
static oserr_t              g_busMasterResult;
static unsigned int         g_busControlFlags;
static unsigned int         g_busMasterRequests;
static unsigned int         g_refusalLogs;
static struct TestOperation g_operations[TEST_OPERATION_LIMIT];
static unsigned int         g_operationCount;
static char                 g_dmaContext;

static void
__Record(
    _In_ enum TestOperationType type,
    _In_ unsigned int           value)
{
    CHECK(g_operationCount < TEST_OPERATION_LIMIT);
    g_operations[g_operationCount].Type  = type;
    g_operations[g_operationCount].Value = value;
    g_operationCount++;
}

// Returns the index of the first recorded operation at or after @p first that
// matches, or -1.
static int
__FindOperation(
    _In_ unsigned int           first,
    _In_ enum TestOperationType type,
    _In_ unsigned int           valueMask)
{
    for (unsigned int i = first; i < g_operationCount; i++) {
        if (g_operations[i].Type == type && (g_operations[i].Value & valueMask) == valueMask) {
            return (int)i;
        }
    }
    return -1;
}

static void
__WriteConfig8(
    _In_ unsigned int offset,
    _In_ uint8_t      value)
{
    g_config[offset] = value;
}

static void
__WriteConfig32(
    _In_ unsigned int offset,
    _In_ uint32_t     value)
{
    memcpy(&g_config[offset], &value, sizeof(value));
}

// Writes one Virtio vendor capability that points into BAR 0.
static void
__WriteCapability(
    _In_ unsigned int offset,
    _In_ uint8_t      next,
    _In_ uint8_t      length,
    _In_ uint8_t      type,
    _In_ uint32_t     regionOffset,
    _In_ uint32_t     regionLength)
{
    __WriteConfig8(offset + offsetof(VirtioPciCapability32_t, Vendor), VIRTIO_PCI_CAP_VENDOR_SPECIFIC);
    __WriteConfig8(offset + offsetof(VirtioPciCapability32_t, CapabilityNext), next);
    __WriteConfig8(offset + offsetof(VirtioPciCapability32_t, CapabilityLength), length);
    __WriteConfig8(offset + offsetof(VirtioPciCapability32_t, ConfigurationType), type);
    __WriteConfig8(offset + offsetof(VirtioPciCapability32_t, Bar), 0);
    __WriteConfig32(offset + offsetof(VirtioPciCapability32_t, Offset), regionOffset);
    __WriteConfig32(offset + offsetof(VirtioPciCapability32_t, Length), regionLength);
}

/**
 * @brief Resets the model to a device that offers @p deviceFeatures and a DMA
 * context that reports @p dmaFlags. The device has a capability list with
 * common, notification and ISR regions in one memory BAR.
 */
static void
__Setup(
    _In_ uint32_t dmaFlags,
    _In_ uint64_t deviceFeatures)
{
    memset(g_config, 0, sizeof(g_config));
    memset(g_registers, 0, sizeof(g_registers));
    memset(&g_busDevice, 0, sizeof(g_busDevice));
    memset(g_operations, 0, sizeof(g_operations));
    g_busDevice.Base.Id = TEST_DEVICE_ID;
    g_busDevice.IoSpaces[0].Type = DeviceIoMemoryBased;
    g_busDevice.IoSpaces[0].Access.Memory.Length = TEST_BAR_LENGTH;
    g_deviceFeatures    = deviceFeatures;
    g_driverFeatures    = 0;
    g_dmaFlags          = dmaFlags;
    g_dmaFlagsResult    = OS_EOK;
    g_busMasterResult   = OS_EOK;
    g_busControlFlags   = 0;
    g_busMasterRequests = 0;
    g_refusalLogs       = 0;
    g_operationCount    = 0;

    __WriteConfig8(PCI_STATUS_OFFSET, PCI_STATUS_CAPABILITIES_LIST);
    __WriteConfig8(PCI_CAPABILITIES_POINTER, 0x40);
    __WriteCapability(0x40, 0x50, sizeof(VirtioPciCapability32_t), VIRTIO_PCI_CAP_COMMON_CFG,
                      0, VIRTIO_PCI_COMMON_CFG_LENGTH);
    __WriteCapability(0x50, 0x68, sizeof(VirtioPciCapability32_t) + sizeof(VirtioPciNotifyCapability_t),
                      VIRTIO_PCI_CAP_NOTIFY_CFG, TEST_NOTIFY_OFFSET, 4);
    __WriteConfig32(0x50 + sizeof(VirtioPciCapability32_t), 4);
    __WriteCapability(0x68, 0, sizeof(VirtioPciCapability32_t), VIRTIO_PCI_CAP_ISR_CFG,
                      TEST_ISR_OFFSET, 1);
}

static uint8_t
__DeviceStatus(void)
{
    return g_registers[FIELD(DeviceStatus)];
}

oserr_t
DeviceIoctlEx(
    _In_ uuid_t       id,
    _In_ int          direction,
    _In_ unsigned int offset,
    _In_ size_t*      value,
    _In_ size_t       width)
{
    CHECK(id == TEST_DEVICE_ID);
    CHECK(direction == DEVICEMANAGER_IOCTL_EXT_READ);
    CHECK(offset + width <= sizeof(g_config));
    *value = 0;
    memcpy(value, &g_config[offset], width);
    return OS_EOK;
}

size_t
DeviceIoRead(
    _In_ DeviceIo_t* ioSpace,
    _In_ size_t      offset,
    _In_ size_t      length)
{
    uint32_t select;
    size_t   value = 0;

    CHECK(ioSpace == &g_busDevice.IoSpaces[0]);
    CHECK(offset + length <= sizeof(g_registers));
    if (offset == FIELD(DeviceFeature)) {
        memcpy(&select, &g_registers[FIELD(DeviceFeatureSelect)], sizeof(select));
        CHECK(select < 2);
        return (uint32_t)(g_deviceFeatures >> (select * 32));
    }
    memcpy(&value, &g_registers[offset], length);
    return value;
}

oserr_t
DeviceIoWrite(
    _In_ DeviceIo_t* ioSpace,
    _In_ size_t      offset,
    _In_ size_t      value,
    _In_ size_t      length)
{
    uint32_t select;

    CHECK(ioSpace == &g_busDevice.IoSpaces[0]);
    CHECK(offset + length <= sizeof(g_registers));
    if (offset == FIELD(DriverFeature)) {
        memcpy(&select, &g_registers[FIELD(DriverFeatureSelect)], sizeof(select));
        CHECK(select < 2);
        g_driverFeatures &= ~(0xFFFFFFFFULL << (select * 32));
        g_driverFeatures |= (uint64_t)(uint32_t)value << (select * 32);
        return OS_EOK;
    }
    if (offset == FIELD(DeviceStatus)) {
        __Record(TEST_OPERATION_STATUS_WRITE, (unsigned int)value);
        if (value == 0) {
            g_driverFeatures = 0;
        }
    }
    memcpy(&g_registers[offset], &value, length);
    return OS_EOK;
}

oserr_t
DeviceIoAcquire(
    _InOut_ DeviceIo_t* ioSpace)
{
    CHECK(ioSpace == &g_busDevice.IoSpaces[0]);
    return OS_EOK;
}

oserr_t
DeviceIoRelease(
    _InOut_ DeviceIo_t* ioSpace)
{
    CHECK(ioSpace == &g_busDevice.IoSpaces[0]);
    return OS_EOK;
}

// Models the device service's bus control request. Each request replaces the
// previous command register settings. Only applied requests are recorded.
oserr_t
OSDeviceIOCtl(
    _In_ uuid_t              id,
    _In_ enum OSIOCtlRequest request,
    _In_ void*               buffer,
    _In_ size_t              length)
{
    unsigned int flags;

    CHECK(id == TEST_DEVICE_ID);
    CHECK(request == OSIOCTLREQUEST_BUS_CONTROL);
    CHECK(length == sizeof(struct OSIOCtlBusControl));
    flags = ((struct OSIOCtlBusControl*)buffer)->Flags;
    if (flags & DEVICEMANAGER_IOCTL_BUSMASTER_ENABLE) {
        if (g_busMasterResult != OS_EOK) {
            return g_busMasterResult;
        }
        g_busMasterRequests++;
    }
    __Record(TEST_OPERATION_BUS_CONTROL, flags);
    g_busControlFlags = flags;
    return OS_EOK;
}

oserr_t
DMAOpen(
    _In_    uuid_t              device,
    _In_    uint64_t            addressLimit,
    _InOut_ struct DMAContext** contextOut)
{
    CHECK(device == TEST_DEVICE_ID && addressLimit == UINT64_MAX);
    __Record(TEST_OPERATION_DMA_OPEN, 0);
    *contextOut = (struct DMAContext*)&g_dmaContext;
    return OS_EOK;
}

oserr_t
DMAContextGetFlags(
    _In_  struct DMAContext* context,
    _Out_ uint32_t*          flagsOut)
{
    CHECK(context == (struct DMAContext*)&g_dmaContext);
    __Record(TEST_OPERATION_DMA_FLAGS, 0);
    if (g_dmaFlagsResult != OS_EOK) {
        return g_dmaFlagsResult;
    }
    *flagsOut = g_dmaFlags;
    return OS_EOK;
}

oserr_t
DMAClose(
    _InOut_ struct DMAContext** context)
{
    __Record(TEST_OPERATION_DMA_CLOSE, 0);
    *context = NULL;
    return OS_EOK;
}

void
spinlock_init(
    _InOut_ spinlock_t* lock)
{
    (void)lock;
}

// Counts the error line that explains why a translated device is refused.
void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format,
    ...)
{
    char    message[512];
    va_list arguments;

    va_start(arguments, format);
    vsnprintf(message, sizeof(message), format, arguments);
    va_end(arguments);
    if (level == OSSYSLOGLEVEL_ERROR && strstr(message, TEST_REFUSAL_TEXT) != NULL) {
        g_refusalLogs++;
    }
}

// Checks that bus mastering is off in the model and was never requested.
static void
__CheckNoBusMastering(void)
{
    CHECK(!(g_busControlFlags & DEVICEMANAGER_IOCTL_BUSMASTER_ENABLE));
    CHECK(g_busMasterRequests == 0);
    CHECK(__FindOperation(0, TEST_OPERATION_BUS_CONTROL, DEVICEMANAGER_IOCTL_BUSMASTER_ENABLE) < 0);
}

// Checks that finishing turned on bus mastering with the register decoding
// still on, and did so before DRIVER_OK was written. Only operations at or
// after @p first are looked at.
static void
__CheckFinished(
    _In_ unsigned int first)
{
    int busMaster = __FindOperation(first, TEST_OPERATION_BUS_CONTROL, DEVICEMANAGER_IOCTL_BUSMASTER_ENABLE);
    int driverOk  = __FindOperation(first, TEST_OPERATION_STATUS_WRITE, VIRTIO_STATUS_DRIVER_OK);

    CHECK(busMaster >= 0 && driverOk >= 0 && busMaster < driverOk);
    CHECK(g_busControlFlags == (DEVICEMANAGER_IOCTL_MMIO_ENABLE | DEVICEMANAGER_IOCTL_ENABLE |
                                DEVICEMANAGER_IOCTL_BUSMASTER_ENABLE));
    CHECK(__DeviceStatus() & VIRTIO_STATUS_DRIVER_OK);
}

static void
__Initialize(
    _Out_ VirtioPciTransport_t* transport)
{
    CHECK(VirtioPciTransportInitialize(&g_busDevice, transport) == OS_EOK);
    CHECK(transport->DmaContextFlags == g_dmaFlags);
    // Register decoding and interrupts are on, bus mastering is not.
    CHECK(g_busControlFlags == (DEVICEMANAGER_IOCTL_MMIO_ENABLE | DEVICEMANAGER_IOCTL_ENABLE));
    __CheckNoBusMastering();
}

static void
__Destroy(
    _InOut_ VirtioPciTransport_t* transport)
{
    CHECK(VirtioPciTransportDestroy(transport) == OS_EOK);
    CHECK(transport->Device == NULL);
}

/**
 * @brief Runs the normal driver order for a device that the driver accepts:
 * initialize, negotiate, finish. Returns the negotiated features.
 */
static uint64_t
__RunAcceptedDevice(
    _In_ uint32_t dmaFlags,
    _In_ uint64_t deviceFeatures)
{
    VirtioPciTransport_t transport;
    uint64_t             negotiated = 0;

    __Setup(dmaFlags, deviceFeatures);
    __Initialize(&transport);

    CHECK(VirtioPciNegotiateFeatures(&transport, TEST_DRIVER_FEATURES, 0, &negotiated) == OS_EOK);
    CHECK(negotiated == g_driverFeatures);
    CHECK(__DeviceStatus() & VIRTIO_STATUS_FEATURES_OK);
    // Queues are set up between negotiation and finish. The device must not
    // be able to reach memory yet.
    __CheckNoBusMastering();

    CHECK(VirtioPciFinishInitialization(&transport) == OS_EOK);
    __CheckFinished(0);
    CHECK(g_busMasterRequests == 1);
    CHECK(g_refusalLogs == 0);
    __Destroy(&transport);
    return negotiated;
}

static void
__TestDirectWithAccessPlatform(void)
{
    uint64_t negotiated = __RunAcceptedDevice(
        0,
        VIRTIO_F_VERSION_1 | VIRTIO_F_ACCESS_PLATFORM | TEST_DRIVER_FEATURES
    );
    CHECK(negotiated == (VIRTIO_F_VERSION_1 | VIRTIO_F_ACCESS_PLATFORM | TEST_DRIVER_FEATURES));
}

static void
__TestDirectWithoutAccessPlatform(void)
{
    uint64_t negotiated = __RunAcceptedDevice(0, VIRTIO_F_VERSION_1 | TEST_DRIVER_FEATURES);
    CHECK(negotiated == (VIRTIO_F_VERSION_1 | TEST_DRIVER_FEATURES));
}

static void
__TestTranslatedWithAccessPlatform(void)
{
    uint64_t negotiated = __RunAcceptedDevice(
        DMA_CONTEXT_TRANSLATED,
        VIRTIO_F_VERSION_1 | VIRTIO_F_ACCESS_PLATFORM
    );
    CHECK(negotiated == (VIRTIO_F_VERSION_1 | VIRTIO_F_ACCESS_PLATFORM));
}

// A translated device without ACCESS_PLATFORM is refused before FEATURES_OK,
// marked FAILED, and never gets bus mastering.
static void
__TestTranslatedWithoutAccessPlatform(void)
{
    VirtioPciTransport_t transport;
    uint64_t             negotiated = 0;

    __Setup(DMA_CONTEXT_TRANSLATED, VIRTIO_F_VERSION_1 | TEST_DRIVER_FEATURES);
    __Initialize(&transport);

    CHECK(VirtioPciNegotiateFeatures(&transport, TEST_DRIVER_FEATURES, 0, &negotiated) == OS_ENOTSUPPORTED);
    CHECK(negotiated == 0);
    CHECK(__FindOperation(0, TEST_OPERATION_STATUS_WRITE, VIRTIO_STATUS_FEATURES_OK) < 0);
    CHECK(__DeviceStatus() & VIRTIO_STATUS_FAILED);
    CHECK(g_refusalLogs == 1);
    __CheckNoBusMastering();

    // The drivers destroy the transport after a refusal.
    __Destroy(&transport);
    __CheckNoBusMastering();
}

// Initialization fails when the DMA context flags cannot be read. The context
// is closed again and bus mastering is never requested.
static void
__TestContextFlagsFailure(void)
{
    VirtioPciTransport_t transport;
    int                  flags;
    int                  close;

    __Setup(0, VIRTIO_F_VERSION_1);
    g_dmaFlagsResult = OS_EINVALPARAMS;
    CHECK(VirtioPciTransportInitialize(&g_busDevice, &transport) == OS_EINVALPARAMS);
    flags = __FindOperation(0, TEST_OPERATION_DMA_FLAGS, 0);
    close = __FindOperation(0, TEST_OPERATION_DMA_CLOSE, 0);
    CHECK(flags >= 0 && close > flags);
    CHECK(transport.Device == NULL);
    __CheckNoBusMastering();

    // The failed transport was cleared. Finishing it is refused before any
    // bus control request is made.
    CHECK(VirtioPciFinishInitialization(&transport) == OS_EINVALPARAMS);
    __CheckNoBusMastering();
}

// When bus mastering cannot be turned on, finishing fails before DRIVER_OK.
static void
__TestBusMasterFailure(void)
{
    VirtioPciTransport_t transport;
    uint64_t             negotiated;

    __Setup(0, VIRTIO_F_VERSION_1 | VIRTIO_F_ACCESS_PLATFORM);
    __Initialize(&transport);
    CHECK(VirtioPciNegotiateFeatures(&transport, 0, 0, &negotiated) == OS_EOK);

    g_busMasterResult = OS_EPERMISSIONS;
    CHECK(VirtioPciFinishInitialization(&transport) == OS_EPERMISSIONS);
    CHECK(__FindOperation(0, TEST_OPERATION_STATUS_WRITE, VIRTIO_STATUS_DRIVER_OK) < 0);
    CHECK(!(__DeviceStatus() & VIRTIO_STATUS_DRIVER_OK));
    __CheckNoBusMastering();
    __Destroy(&transport);
}

// Recovery resets the device, negotiates again and finishes again. Bus
// mastering is already on then, and the second request keeps the same flags.
static void
__TestFinishTwice(void)
{
    VirtioPciTransport_t transport;
    uint64_t             negotiated;
    unsigned int         recoveryStart;

    __Setup(DMA_CONTEXT_TRANSLATED, VIRTIO_F_VERSION_1 | VIRTIO_F_ACCESS_PLATFORM);
    __Initialize(&transport);
    CHECK(VirtioPciNegotiateFeatures(&transport, 0, 0, &negotiated) == OS_EOK);
    CHECK(VirtioPciFinishInitialization(&transport) == OS_EOK);
    __CheckFinished(0);

    recoveryStart = g_operationCount;
    CHECK(VirtioPciNegotiateFeatures(&transport, 0, 0, &negotiated) == OS_EOK);
    CHECK(negotiated == (VIRTIO_F_VERSION_1 | VIRTIO_F_ACCESS_PLATFORM));
    CHECK(!(__DeviceStatus() & VIRTIO_STATUS_DRIVER_OK));
    CHECK(VirtioPciFinishInitialization(&transport) == OS_EOK);
    CHECK(g_busMasterRequests == 2);
    __CheckFinished(recoveryStart);
    __Destroy(&transport);
}

int
main(void)
{
    __TestDirectWithAccessPlatform();
    __TestDirectWithoutAccessPlatform();
    __TestTranslatedWithAccessPlatform();
    __TestTranslatedWithoutAccessPlatform();
    __TestContextFlagsFailure();
    __TestBusMasterFailure();
    __TestFinishTwice();
    puts("Virtio PCI transport: ACCESS_PLATFORM negotiation and bus mastering order passed");
    return 0;
}
