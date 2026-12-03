// Exercise the persistent DMA identification buffer through the real manager.
#include <stdio.h>
#include <stdlib.h>
#include "../modules/storage/ahci/manager.c"
#include "../librt/libds/list.c"

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

static ATAIdentify_t g_identify;
static uuid_t g_registeredDevice;

void
spinlock_init(
    _In_ spinlock_t* lock)
{
    (void)lock;
}

void
spinlock_acquire(
    _In_ spinlock_t* lock)
{
    (void)lock;
}

void
spinlock_release(
    _In_ spinlock_t* lock)
{
    (void)lock;
}

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char* format,
    ...)
{
    (void)level;
    (void)format;
    abort();
}

size_t
MemoryPageSize(void)
{
    return 4096;
}

oserr_t
AhciTransactionControlCreate(
    _In_ AhciDevice_t* device,
    _In_ AtaCommand_t command,
    _In_ size_t length,
    _In_ int direction)
{
    (void)device;
    (void)command;
    (void)length;
    (void)direction;
    abort();
}

// The last unregister request, and how many were sent.
static int                                g_unregisterCount;
static uuid_t                             g_unregisteredDevice;
static enum sys_storage_unregister_reason g_unregisterReason;

int
sys_storage_unregister(
    _In_ gracht_client_t* client,
    _In_ struct gracht_message_context* context,
    _In_ const uuid_t driver,
    _In_ const uuid_t device,
    _In_ const enum sys_storage_unregister_reason reason)
{
    (void)client;
    (void)context;
    CHECK(driver == 12);
    g_unregisterCount++;
    g_unregisteredDevice = device;
    g_unregisterReason = reason;
    return 0;
}

// The register result is not awaited. The request is abandoned once sent.
static int g_abandonedRequests;

int
gracht_client_abandon(
    _In_ gracht_client_t* client,
    _In_ struct gracht_message_context* context)
{
    (void)client;
    (void)context;
    g_abandonedRequests++;
    return 0;
}

int
ctt_storage_stat_response(
    _In_ struct gracht_message* message,
    _In_ const oserr_t status,
    _In_ struct sys_disk_descriptor* descriptor)
{
    (void)message;
    (void)status;
    (void)descriptor;
    abort();
}

void*
DMABufferData(
    _In_ const struct DMABuffer* buffer)
{
    CHECK(buffer == (void*)1);
    return &g_identify;
}

gracht_client_t*
GetGrachtClient(void)
{
    return NULL;
}

uuid_t
OSServiceGetFile(void)
{
    return 10;
}

uuid_t
GetNativeHandle(
    _In_ int descriptor)
{
    CHECK(descriptor == 11);
    return 12;
}

int
__crt_get_server_iod(void)
{
    return 11;
}

int
sys_storage_register(
    _In_ gracht_client_t* client,
    _In_ struct gracht_message_context* context,
    _In_ const uuid_t driver,
    _In_ const uuid_t device,
    _In_ const enum sys_storage_flags flags)
{
    (void)client;
    (void)context;
    (void)flags;
    CHECK(driver == 12);
    g_registeredDevice = device;
    return 0;
}

static void
__Identify(
    _In_ uint16_t geometry,
    _In_ uint32_t words,
    _In_ size_t expected)
{
    AhciDevice_t device = { 0 };
    AhciPort_t port = { 0 };
    int abandonedBefore = g_abandonedRequests;

    memset(&g_identify, 0, sizeof(g_identify));
    g_identify.Capabilities0 = 3;
    g_identify.CommandSetSupport1 = 1 << 10;
    g_identify.SectorCountLBA48 = UINT64_C(0x12345678);
    g_identify.SectorSize = geometry;
    g_identify.WordsPerLogicalSector = words;
    ELEMENT_INIT(&device.header, (void*)(uintptr_t)7, &device);
    device.Port = &port;
    port.Dma.InternalBuffer = (void*)1;
    HandleIdentifyCommand(&device);
    CHECK(device.SectorSize == expected && device.Descriptor.SectorSize == expected);
    CHECK(device.SectorCount == g_identify.SectorCountLBA48);
    CHECK(device.HasDMAEngine && device.AddressingMode == AHCI_DEVICE_MODE_LBA48);
    CHECK(device.Descriptor.DeviceID == 7 && g_registeredDevice == 7);
    CHECK(g_abandonedRequests == abandonedBefore + 1);
}

// The structure fields used for the write cache must sit at their IDENTIFY
// DEVICE word offsets.
_Static_assert(offsetof(ATAIdentify_t, CommandSetSupport0) == 82 * 2, "word 82");
_Static_assert(offsetof(ATAIdentify_t, CommandSetSupport1) == 83 * 2, "word 83");
_Static_assert(offsetof(ATAIdentify_t, CommandSetEnabled0) == 85 * 2, "word 85");
_Static_assert(offsetof(ATAIdentify_t, CommandSetEnabled2) == 87 * 2, "word 87");

// Runs IDENTIFY DEVICE with the given command set words and returns the
// write cache the driver chose.
static AhciWriteCache_t
__IdentifyCache(
    _In_ uint16_t word82,
    _In_ uint16_t word83,
    _In_ uint16_t word85,
    _In_ uint16_t word87)
{
    AhciDevice_t device = { 0 };
    AhciPort_t port = { 0 };

    memset(&g_identify, 0, sizeof(g_identify));
    g_identify.Capabilities0 = 3;
    g_identify.CommandSetSupport0 = word82;
    g_identify.CommandSetSupport1 = word83;
    g_identify.CommandSetEnabled0 = word85;
    g_identify.CommandSetEnabled2 = word87;
    g_identify.SectorCountLBA28 = 0x1000;
    ELEMENT_INIT(&device.header, (void*)(uintptr_t)7, &device);
    device.Port = &port;
    port.Dma.InternalBuffer = (void*)1;
    HandleIdentifyCommand(&device);
    return device.WriteCache;
}

static void
__TestWriteCache(void)
{
    const uint16_t valid = 0x4000;
    const uint16_t cache = 1 << 5;
    const uint16_t lba48 = 1 << 10;
    const uint16_t flushExt = 1 << 13;

    // Cache supported and on: FLUSH CACHE EXT only with 48-bit addressing.
    CHECK(__IdentifyCache(cache, valid | lba48 | flushExt, cache, valid) == AhciWriteCacheFlushExt);
    CHECK(__IdentifyCache(cache, valid | lba48, cache, valid) == AhciWriteCacheFlush);
    CHECK(__IdentifyCache(cache, valid | flushExt, cache, valid) == AhciWriteCacheFlush);

    // Cache off, or not present: nothing to flush.
    CHECK(__IdentifyCache(cache, valid | lba48 | flushExt, 0, valid) == AhciWriteCacheNone);
    CHECK(__IdentifyCache(0, valid | lba48 | flushExt, cache, valid) == AhciWriteCacheNone);

    // Words that are not marked valid are not trusted.
    CHECK(__IdentifyCache(cache, lba48 | flushExt, cache, valid) == AhciWriteCacheNone);
    CHECK(__IdentifyCache(cache, valid | lba48 | flushExt, cache, 0) == AhciWriteCacheNone);
    CHECK(__IdentifyCache(cache, 0xC000 | lba48 | flushExt, cache, valid) == AhciWriteCacheNone);
    CHECK(__IdentifyCache(cache, valid | lba48 | flushExt, cache, 0xFFFF & ~0x4000) == AhciWriteCacheNone);
}

// AhciManagerUnregisterDevice sends the reason its caller gives, for the
// device on that port only, and forgets the device.
static void
__TestUnregister(
    _In_ enum sys_storage_unregister_reason reason)
{
    AhciPort_t    port = { 0 };
    AhciPort_t    otherPort = { 0 };
    AhciDevice_t* device = calloc(1, sizeof(AhciDevice_t));
    int           abandonedBefore = g_abandonedRequests;
    int           countBefore = g_unregisterCount;

    CHECK(device != NULL);
    device->Port = &port;
    device->Descriptor.DeviceID = 9;
    ELEMENT_INIT(&device->header, (void*)(uintptr_t)9, device);
    list_append(&devices, &device->header);
    AhciManagerUnregisterDevice(NULL, &otherPort, reason);
    CHECK(g_unregisterCount == countBefore && devices.count == 1);
    AhciManagerUnregisterDevice(NULL, &port, reason);
    CHECK(g_unregisterCount == countBefore + 1 && g_unregisteredDevice == 9 && g_unregisterReason == reason);
    CHECK(g_abandonedRequests == abandonedBefore + 1 && devices.count == 0);
}

int
main(void)
{
    // Physical-sector ratios do not alter the units used by ATA commands.
    __Identify(0x6000, 0, 512);
    __Identify(0x6003, 0, 512);
    __Identify(0x5000, 2048, 4096);
    __Identify(0x7003, 2048, 4096);
    __Identify(0, 0, 512);
    __Identify(0xD000, 2048, 512);
    __Identify(0x5000, 0, 512);
    __Identify(0x5000, 256, 512);
    __Identify(0x5000, UINT32_MAX, 512);
    __TestWriteCache();
    __TestUnregister(SYS_STORAGE_UNREGISTER_REASON_DISK_GONE);
    __TestUnregister(SYS_STORAGE_UNREGISTER_REASON_DRIVER_STOPPING);
    puts("AHCI identification: logical sectors, physical ratios, device identity, write cache and unregister "
         "reasons passed");
    return 0;
}
