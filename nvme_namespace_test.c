// Checks the NVMe namespace scan (modules/storage/nvme/namespace.c): the
// format checks, the namespaces that are skipped and why, the serial names
// (<SN>-n<NSID>), the module-wide device IDs, and the registration with
// filed and its undoing.
//
// namespace.c is compiled into this file. Doubles replace the admin
// commands (NvmeAdminIdentify fills the Identify buffer from the test's
// namespace table), the Identify buffer, the filed client and the log.
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef NVME_NAMESPACE_SOURCE
#define NVME_NAMESPACE_SOURCE "../modules/storage/nvme/namespace.c"
#endif
#include NVME_NAMESPACE_SOURCE

#define TEST_DEVICE_ID     17U
#define TEST_DRIVER_HANDLE 0x4242U
#define TEST_FILE_SERVICE  0x77U
#define TEST_NAMESPACES    8U
#define TEST_MAX_CALLS     64U

/////////////////////////////////////////////////////////////////////////////
// Log.

static char g_log[65536];
static int  g_errors;
static int  g_warnings;

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format,
    ...)
{
    char    line[512];
    va_list arguments;
    size_t  used = strlen(g_log);

    va_start(arguments, format);
    vsnprintf(line, sizeof(line), format, arguments);
    va_end(arguments);
    if (getenv("NVME_TEST_VERBOSE") != NULL) {
        fprintf(stderr, "log %u: %s\n", (unsigned int)level, line);
    }
    if (level == OSSYSLOGLEVEL_ERROR) {
        g_errors++;
    }
    if (level == OSSYSLOGLEVEL_WARNING) {
        g_warnings++;
    }
    snprintf(g_log + used, sizeof(g_log) - used, "%s\n", line);
}

static bool
__Logged(
    _In_ const char* text)
{
    return strstr(g_log, text) != NULL;
}

// The test is single threaded, so the list locks only need to exist.
void spinlock_init(spinlock_t* lock) { (void)lock; }
void spinlock_acquire(spinlock_t* lock) { (void)lock; }
void spinlock_release(spinlock_t* lock) { (void)lock; }

/////////////////////////////////////////////////////////////////////////////
// The Identify buffer and the admin double.

struct DMABuffer {
    int Unused;
};
static struct DMABuffer g_identifyBuffer;
static _Alignas(4096) uint8_t g_identifyPage[4096];

void*
DMABufferData(
    _In_ const struct DMABuffer* buffer)
{
    assert(buffer == &g_identifyBuffer);
    return g_identifyPage;
}

// The namespaces of the model, by NSID, and the active list it reports.
static NvmeIdentifyNamespace_t g_namespaces[TEST_NAMESPACES + 1];
static uint32_t                g_activeList[NVME_ACTIVE_NAMESPACE_LIST_LENGTH];
static int                     g_identifyCalls;
// The Identify call (counted from 1) that fails, 0 for none.
static int                     g_failIdentifyAt;

oserr_t
NvmeAdminIdentify(
    _In_ NvmeController_t* controller,
    _In_ uint32_t          cns,
    _In_ uint32_t          namespaceId)
{
    assert(controller->IdentifyMemory == &g_identifyBuffer);
    g_identifyCalls++;
    memset(g_identifyPage, 0xEE, sizeof(g_identifyPage));
    if (g_identifyCalls == g_failIdentifyAt) {
        return OS_EDEVFAULT;
    }
    if (cns == NVME_IDENTIFY_CNS_ACTIVE_NAMESPACES) {
        assert(namespaceId == 0);
        memcpy(g_identifyPage, g_activeList, sizeof(g_activeList));
        return OS_EOK;
    }
    assert(cns == NVME_IDENTIFY_CNS_NAMESPACE);
    assert(namespaceId != 0 && namespaceId <= TEST_NAMESPACES);
    memcpy(g_identifyPage, &g_namespaces[namespaceId], sizeof(NvmeIdentifyNamespace_t));
    return OS_EOK;
}

/////////////////////////////////////////////////////////////////////////////
// The filed client.

// Flags are the storage flags of a register request, and the reason
// (enum sys_storage_unregister_reason) of an unregister request.
struct __StorageCall {
    bool   Register;
    uuid_t Driver;
    uuid_t Device;
    unsigned int Flags;
};
static struct __StorageCall g_calls[TEST_MAX_CALLS];
static int                  g_callCount;
static int                  g_abandons;
// The device ID whose registration fails to send, UUID_INVALID for none.
static uuid_t               g_failRegisterDevice;
static int                  g_clientStorage;

gracht_client_t* GetGrachtClient(void) { return (gracht_client_t*)&g_clientStorage; }
uuid_t OSServiceGetFile(void) { return TEST_FILE_SERVICE; }
int __crt_get_server_iod(void) { return 9; }
uuid_t GetNativeHandle(int iod) { assert(iod == 9); return TEST_DRIVER_HANDLE; }

int
sys_storage_register(
    gracht_client_t*               client,
    struct gracht_message_context* context,
    const uuid_t                   driverId,
    const uuid_t                   deviceId,
    const enum sys_storage_flags   flags)
{
    struct vali_link_message* message = (struct vali_link_message*)context;

    assert(client == GetGrachtClient() && g_callCount < (int)TEST_MAX_CALLS);
    assert(message->address.Data.GlobalHandleID == TEST_FILE_SERVICE);
    if (deviceId == g_failRegisterDevice) {
        return -1;
    }
    g_calls[g_callCount++] = (struct __StorageCall) { true, driverId, deviceId, (unsigned int)flags };
    return 0;
}

int
sys_storage_unregister(
    gracht_client_t*                         client,
    struct gracht_message_context*           context,
    const uuid_t                             driverId,
    const uuid_t                             deviceId,
    const enum sys_storage_unregister_reason reason)
{
    struct vali_link_message* message = (struct vali_link_message*)context;

    assert(client == GetGrachtClient() && g_callCount < (int)TEST_MAX_CALLS);
    assert(message->address.Data.GlobalHandleID == TEST_FILE_SERVICE);
    g_calls[g_callCount++] = (struct __StorageCall) { false, driverId, deviceId, (unsigned int)reason };
    return 0;
}

int
gracht_client_abandon(
    gracht_client_t*               client,
    struct gracht_message_context* context)
{
    (void)context;
    assert(client == GetGrachtClient());
    g_abandons++;
    return 0;
}

// The namespace a request in flight uses, NULL for none.
static NvmeNamespace_t* g_namespaceInUse;

bool
NvmeRequestUsesNamespace(
    _In_ NvmeController_t* controller,
    _In_ NvmeNamespace_t*  ns)
{
    (void)controller;
    return ns == g_namespaceInUse;
}

/////////////////////////////////////////////////////////////////////////////
// Setup.

static NvmeController_t g_controller;
static BusDevice_t      g_device;

// A namespace of sectorCount sectors with one LBA format of 2 ^ shift bytes.
static void
__SetNamespace(
    _In_ uint32_t namespaceId,
    _In_ uint64_t sectorCount,
    _In_ uint8_t  shift)
{
    NvmeIdentifyNamespace_t* data = &g_namespaces[namespaceId];

    memset(data, 0, sizeof(*data));
    data->Size = sectorCount;
    data->Capacity = sectorCount;
    data->FormatCount = 0;
    data->FormattedSize = 0;
    data->Formats[0].DataShift = shift;
}

static void
__ResetController(
    _In_ const char* serial)
{
    memset(&g_controller, 0, sizeof(g_controller));
    memset(&g_device, 0, sizeof(g_device));
    g_device.Base.Id = TEST_DEVICE_ID;
    g_controller.Device = &g_device;
    g_controller.IdentifyMemory = &g_identifyBuffer;
    list_construct(&g_controller.Namespaces);
    snprintf(g_controller.Identity.Serial, sizeof(g_controller.Identity.Serial), "%s", serial);
    snprintf(g_controller.Identity.Model, sizeof(g_controller.Identity.Model), "QEMU NVMe Ctrl");
}

static void
__Reset(void)
{
    memset(g_namespaces, 0, sizeof(g_namespaces));
    memset(g_activeList, 0, sizeof(g_activeList));
    memset(g_calls, 0, sizeof(g_calls));
    g_callCount = 0;
    g_abandons = 0;
    g_identifyCalls = 0;
    g_failIdentifyAt = 0;
    g_failRegisterDevice = UUID_INVALID;
    g_namespaceInUse = NULL;
    g_log[0] = '\0';
    g_errors = 0;
    g_warnings = 0;
    __ResetController("vali-nvme-0001");
}

static NvmeNamespace_t*
__NamespaceAt(
    _In_ int index)
{
    element_t* element = g_controller.Namespaces.head;

    for (int i = 0; i < index && element != NULL; i++) {
        element = element->next;
    }
    assert(element != NULL);
    return element->value;
}

/////////////////////////////////////////////////////////////////////////////
// Cases.

static void
__TestFormats(void)
{
    NvmeIdentifyNamespace_t data;
    uint32_t                sectorSize;

    // 512 and 4096 bytes are supported.
    memset(&data, 0, sizeof(data));
    data.Size = 100;
    data.Formats[0].DataShift = 9;
    sectorSize = 0;
    assert(NvmeNamespaceCheckFormat(&data, &sectorSize) == NULL && sectorSize == 512);
    data.Formats[0].DataShift = 12;
    assert(NvmeNamespaceCheckFormat(&data, &sectorSize) == NULL && sectorSize == 4096);

    // Other sector sizes are not.
    data.Formats[0].DataShift = 10;
    assert(strstr(NvmeNamespaceCheckFormat(&data, &sectorSize), "512 or 4096") != NULL);
    data.Formats[0].DataShift = 13;
    assert(strstr(NvmeNamespaceCheckFormat(&data, &sectorSize), "512 or 4096") != NULL);
    data.Formats[0].DataShift = 12;

    // Size 0, metadata, end-to-end protection.
    data.Size = 0;
    assert(strstr(NvmeNamespaceCheckFormat(&data, &sectorSize), "NSZE") != NULL);
    data.Size = 100;
    data.Formats[0].MetadataSize = 8;
    assert(strstr(NvmeNamespaceCheckFormat(&data, &sectorSize), "metadata") != NULL);
    data.Formats[0].MetadataSize = 0;
    data.Protection = 1;
    assert(strstr(NvmeNamespaceCheckFormat(&data, &sectorSize), "DPS") != NULL);
    data.Protection = 0;

    // FLBAS names the format in use: index 1 of two formats.
    data.FormatCount = 1;
    data.FormattedSize = 1;
    data.Formats[0].DataShift = 12;
    data.Formats[1].DataShift = 9;
    assert(NvmeNamespaceCheckFormat(&data, &sectorSize) == NULL && sectorSize == 512);

    // An index above NLBAF names no format.
    data.FormatCount = 0;
    assert(strstr(NvmeNamespaceCheckFormat(&data, &sectorSize), "FLBAS") != NULL);

    // More than 16 formats: bits 6:5 of FLBAS are the high bits of the
    // index. Index 17 is 0x01 with 0x20 set. Format 1 has metadata, so a
    // check that drops the high bits reports it.
    memset(&data, 0, sizeof(data));
    data.Size = 100;
    data.FormatCount = 17;
    data.FormattedSize = 0x21;
    data.Formats[1].DataShift = 12;
    data.Formats[1].MetadataSize = 8;
    data.Formats[17].DataShift = 9;
    assert(NvmeNamespaceCheckFormat(&data, &sectorSize) == NULL && sectorSize == 512);
    puts("NVMe namespace: 512 and 4096 bytes, other sizes, NSZE 0, metadata, DPS and the FLBAS index passed");
}

static void
__TestScan(void)
{
    NvmeNamespace_t* first;
    NvmeNamespace_t* second;
    uuid_t           firstId;

    // Namespaces 1 (512), 2 (metadata), 3 (4096), 5 (size 0). Namespace 4
    // is not active.
    __Reset();
    __SetNamespace(1, 131072, 9);
    __SetNamespace(2, 1000, 12);
    g_namespaces[2].Formats[0].MetadataSize = 16;
    __SetNamespace(3, 16384, 12);
    __SetNamespace(5, 0, 9);
    g_activeList[0] = 1;
    g_activeList[1] = 2;
    g_activeList[2] = 3;
    g_activeList[3] = 5;
    assert(NvmeNamespaceScan(&g_controller) == OS_EOK);
    assert(g_identifyCalls == 5 && list_count(&g_controller.Namespaces) == 2);
    assert(g_errors == 0 && g_warnings == 2);
    assert(__Logged("NVMe 17: namespace 2 is skipped, as its LBA format has metadata (MS is not 0)"));
    assert(__Logged("NVMe 17: namespace 5 is skipped, as its size (NSZE) is 0"));

    first = __NamespaceAt(0);
    second = __NamespaceAt(1);
    assert(first->Id == 1 && second->Id == 3);
    assert(first->Registration == NvmeNamespaceNotRegistered);
    assert(strcmp(first->Descriptor.Serial, "vali-nvme-0001-n1") == 0);
    assert(strcmp(second->Descriptor.Serial, "vali-nvme-0001-n3") == 0);
    assert(strcmp(first->Descriptor.Model, "QEMU NVMe Ctrl") == 0);
    assert(first->Descriptor.SectorSize == 512 && first->Descriptor.SectorCount == 131072);
    assert(second->Descriptor.SectorSize == 4096 && second->Descriptor.SectorCount == 16384);
    assert(first->Descriptor.DriverID == TEST_DRIVER_HANDLE && first->Descriptor.LUNCount == 1);
    assert(first->Descriptor.Flags == STORAGE_STATIC);
    assert(second->Descriptor.DeviceID == first->Descriptor.DeviceID + 1);
    assert(__Logged("namespace 1 is disk") && !__Logged("write protected"));
    assert(NvmeNamespaceFind(&g_controller, second->Descriptor.DeviceID) == second);
    assert(NvmeNamespaceFind(&g_controller, second->Descriptor.DeviceID + 100) == NULL);
    firstId = first->Descriptor.DeviceID;
    NvmeNamespaceFreeAll(&g_controller);
    assert(g_callCount == 0);

    // A write protected namespace (NSATTR bit 0) is a read-only disk.
    __ResetController("vali-nvme-0003");
    g_identifyCalls = 0;
    g_namespaces[3].Attributes = NVME_NSATTR_WRITE_PROTECTED;
    assert(NvmeNamespaceScan(&g_controller) == OS_EOK);
    assert(__NamespaceAt(0)->Descriptor.Flags == STORAGE_STATIC);
    assert(__NamespaceAt(1)->Descriptor.Flags == (STORAGE_STATIC | STORAGE_READONLY));
    assert(__Logged("\"vali-nvme-0003-n3\", 16384 sectors of 4096 bytes, write protected"));
    NvmeNamespaceFreeAll(&g_controller);
    g_namespaces[3].Attributes = 0;
    firstId += 2;

    // A second controller with the same namespace IDs gets new device IDs,
    // so filed never sees one ID twice.
    __ResetController("vali-nvme-0002");
    g_identifyCalls = 0;
    assert(NvmeNamespaceScan(&g_controller) == OS_EOK);
    assert(list_count(&g_controller.Namespaces) == 2);
    assert(__NamespaceAt(0)->Descriptor.DeviceID == firstId + 2);
    assert(strcmp(__NamespaceAt(0)->Descriptor.Serial, "vali-nvme-0002-n1") == 0);
    NvmeNamespaceFreeAll(&g_controller);

    // No active namespace: nothing is added, and that is no error.
    __Reset();
    assert(NvmeNamespaceScan(&g_controller) == OS_EOK);
    assert(list_count(&g_controller.Namespaces) == 0 && g_errors == 0);
    assert(__Logged("the controller has no active namespaces"));

    // A full list ends at its 1024th entry.
    __Reset();
    for (uint32_t i = 0; i < NVME_ACTIVE_NAMESPACE_LIST_LENGTH; i++) {
        g_activeList[i] = (i % TEST_NAMESPACES) + 1U;
    }
    assert(NvmeNamespaceScan(&g_controller) == OS_EOK);
    assert(g_identifyCalls == 1 + (int)NVME_ACTIVE_NAMESPACE_LIST_LENGTH);
    assert(list_count(&g_controller.Namespaces) == 0);
    puts("NVMe namespace: scan, skipped namespaces, serial names, write protection, device IDs, no and 1024 "
         "namespaces passed");
}

static void
__TestFailures(void)
{
    // The list fails: nothing is added.
    __Reset();
    __SetNamespace(1, 100, 9);
    g_activeList[0] = 1;
    g_failIdentifyAt = 1;
    assert(NvmeNamespaceScan(&g_controller) == OS_EDEVFAULT);
    assert(list_count(&g_controller.Namespaces) == 0 && __Logged("reading the active namespace list failed"));

    // The second namespace fails: the scan leaves the namespaces as they
    // were before it, so the first one is freed again.
    __Reset();
    __SetNamespace(1, 100, 9);
    __SetNamespace(2, 100, 9);
    g_activeList[0] = 1;
    g_activeList[1] = 2;
    g_failIdentifyAt = 3;
    assert(NvmeNamespaceScan(&g_controller) == OS_EDEVFAULT);
    assert(list_count(&g_controller.Namespaces) == 0 && __Logged("Identify Namespace for namespace 2 failed"));
    puts("NVMe namespace: a failed list and a failed Identify Namespace passed");
}

static void
__TestRescan(void)
{
    uuid_t first;
    uuid_t second;

    // A scan after a reset: unchanged namespaces keep their disks and device
    // IDs, and nothing is registered or unregistered for them.
    __Reset();
    __SetNamespace(1, 100, 9);
    __SetNamespace(2, 200, 12);
    g_activeList[0] = 1;
    g_activeList[1] = 2;
    assert(NvmeNamespaceScan(&g_controller) == OS_EOK);
    NvmeNamespaceRegisterAll(&g_controller);
    first = __NamespaceAt(0)->Descriptor.DeviceID;
    second = __NamespaceAt(1)->Descriptor.DeviceID;
    assert(NvmeNamespaceScan(&g_controller) == OS_EOK);
    NvmeNamespaceRegisterAll(&g_controller);
    assert(list_count(&g_controller.Namespaces) == 2 && g_callCount == 2);
    assert(__NamespaceAt(0)->Descriptor.DeviceID == first && __NamespaceAt(1)->Descriptor.DeviceID == second);
    assert(__NamespaceAt(0)->Registration == NvmeNamespaceRegistered);

    // A rescan that fails half way keeps the old disks as they were.
    g_identifyCalls = 0;
    g_failIdentifyAt = 3;
    assert(NvmeNamespaceScan(&g_controller) == OS_EDEVFAULT);
    assert(list_count(&g_controller.Namespaces) == 2 && g_callCount == 2);
    assert(__NamespaceAt(0)->Descriptor.DeviceID == first && __NamespaceAt(1)->Descriptor.DeviceID == second);
    g_failIdentifyAt = 0;

    // Namespace 2 becomes write protected and namespace 1 goes away: both
    // old disks are unregistered, and namespace 2 gets a new read-only disk.
    g_namespaces[2].Attributes = NVME_NSATTR_WRITE_PROTECTED;
    g_activeList[0] = 2;
    g_activeList[1] = 0;
    assert(NvmeNamespaceScan(&g_controller) == OS_EOK);
    NvmeNamespaceRegisterAll(&g_controller);
    assert(list_count(&g_controller.Namespaces) == 1);
    assert(g_callCount == 5 && !g_calls[2].Register && !g_calls[3].Register && g_calls[4].Register);
    assert(g_calls[2].Device == first && g_calls[3].Device == second);
    assert(g_calls[2].Flags == SYS_STORAGE_UNREGISTER_REASON_DISK_GONE);
    assert(g_calls[3].Flags == SYS_STORAGE_UNREGISTER_REASON_DISK_GONE);
    assert(__NamespaceAt(0)->Descriptor.DeviceID > second);
    assert(__NamespaceAt(0)->Descriptor.Flags == (STORAGE_STATIC | STORAGE_READONLY));
    assert(__Logged("namespace 1 changed or is gone, disk"));
    NvmeNamespaceFreeAll(&g_controller);
    puts("NVMe namespace: a rescan keeps unchanged disks, keeps the old ones when it fails, and replaces changed "
         "ones passed");
}

static void
__TestRemovedInUse(void)
{
    NvmeNamespace_t* second;
    uuid_t           secondId;

    // Namespace 2 goes while a request uses it: its disk is unregistered at
    // once, but the namespace stays, removed, until the request is answered.
    // It is never found, matched or registered again.
    __Reset();
    __SetNamespace(1, 100, 9);
    __SetNamespace(2, 200, 12);
    g_activeList[0] = 1;
    g_activeList[1] = 2;
    assert(NvmeNamespaceScan(&g_controller) == OS_EOK);
    NvmeNamespaceRegisterAll(&g_controller);
    second = __NamespaceAt(1);
    secondId = second->Descriptor.DeviceID;
    g_namespaceInUse = second;
    g_activeList[1] = 0;
    assert(NvmeNamespaceScan(&g_controller) == OS_EOK);
    assert(list_count(&g_controller.Namespaces) == 2 && second->Registration == NvmeNamespaceRemoved);
    assert(g_callCount == 3 && !g_calls[2].Register && g_calls[2].Device == secondId);
    assert(g_calls[2].Flags == SYS_STORAGE_UNREGISTER_REASON_DISK_GONE);
    assert(NvmeNamespaceFind(&g_controller, secondId) == NULL);

    // The same namespace comes back: it gets a new disk, the removed one is
    // left alone, and nothing is registered for it again.
    g_activeList[1] = 2;
    assert(NvmeNamespaceScan(&g_controller) == OS_EOK);
    NvmeNamespaceRegisterAll(&g_controller);
    assert(list_count(&g_controller.Namespaces) == 3 && g_callCount == 4 && g_calls[3].Device != secondId);
    NvmeNamespaceUnregisterAll(&g_controller, SYS_STORAGE_UNREGISTER_REASON_DRIVER_STOPPING);
    assert(g_callCount == 6);

    // Still in use: nothing happens. Once the request is answered it goes.
    NvmeNamespaceRelease(&g_controller, second);
    assert(list_count(&g_controller.Namespaces) == 3);
    g_namespaceInUse = NULL;
    NvmeNamespaceRelease(&g_controller, __NamespaceAt(0));
    assert(list_count(&g_controller.Namespaces) == 3);
    NvmeNamespaceRelease(&g_controller, second);
    assert(list_count(&g_controller.Namespaces) == 2);
    NvmeNamespaceFreeAll(&g_controller);
    puts("NVMe namespace: a namespace that goes while a request uses it passed");
}

static void
__TestRegistration(void)
{
    NvmeNamespace_t* first;
    NvmeNamespace_t* second;
    uuid_t           secondId;

    __Reset();
    __SetNamespace(1, 100, 9);
    __SetNamespace(2, 200, 12);
    g_activeList[0] = 1;
    g_activeList[1] = 2;
    assert(NvmeNamespaceScan(&g_controller) == OS_EOK);
    first = __NamespaceAt(0);
    second = __NamespaceAt(1);

    // Each disk is registered once, with the driver handle and the flags,
    // and the answers are not awaited.
    NvmeNamespaceRegisterAll(&g_controller);
    assert(g_callCount == 2 && g_abandons == 2);
    assert(g_calls[0].Register && g_calls[0].Driver == TEST_DRIVER_HANDLE);
    assert(g_calls[0].Device == first->Descriptor.DeviceID && g_calls[1].Device == second->Descriptor.DeviceID);
    assert(g_calls[0].Flags == STORAGE_STATIC);
    assert(first->Registration == NvmeNamespaceRegistered && second->Registration == NvmeNamespaceRegistered);

    // A second registration sends nothing for disks filed knows already.
    NvmeNamespaceRegisterAll(&g_controller);
    assert(g_callCount == 2);

    // The removal unregisters each one once, with the reason it is given,
    // and a second call sends nothing.
    NvmeNamespaceUnregisterAll(&g_controller, SYS_STORAGE_UNREGISTER_REASON_DRIVER_STOPPING);
    assert(g_callCount == 4 && !g_calls[2].Register && !g_calls[3].Register);
    assert(g_calls[2].Device == first->Descriptor.DeviceID && g_calls[3].Device == second->Descriptor.DeviceID);
    assert(g_calls[2].Flags == SYS_STORAGE_UNREGISTER_REASON_DRIVER_STOPPING);
    assert(g_calls[3].Flags == SYS_STORAGE_UNREGISTER_REASON_DRIVER_STOPPING);
    assert(first->Registration == NvmeNamespaceNotRegistered);
    NvmeNamespaceUnregisterAll(&g_controller, SYS_STORAGE_UNREGISTER_REASON_DISK_GONE);
    assert(g_callCount == 4);
    NvmeNamespaceFreeAll(&g_controller);
    assert(g_callCount == 4);

    // A registration that could not be sent is logged, the disk stays
    // unregistered, and nothing is unregistered for it later.
    __Reset();
    __SetNamespace(1, 100, 9);
    __SetNamespace(2, 200, 12);
    g_activeList[0] = 1;
    g_activeList[1] = 2;
    assert(NvmeNamespaceScan(&g_controller) == OS_EOK);
    first = __NamespaceAt(0);
    second = __NamespaceAt(1);
    g_failRegisterDevice = first->Descriptor.DeviceID;
    NvmeNamespaceRegisterAll(&g_controller);
    assert(g_callCount == 1 && g_calls[0].Device == second->Descriptor.DeviceID && g_errors == 1);
    assert(first->Registration == NvmeNamespaceNotRegistered && second->Registration == NvmeNamespaceRegistered);

    // Freeing the disks unregisters a disk filed still knows. The
    // controller is stopped by then, so the disk is gone.
    secondId = second->Descriptor.DeviceID;
    NvmeNamespaceFreeAll(&g_controller);
    assert(g_callCount == 2 && !g_calls[1].Register && g_calls[1].Device == secondId);
    assert(g_calls[1].Flags == SYS_STORAGE_UNREGISTER_REASON_DISK_GONE);
    assert(list_count(&g_controller.Namespaces) == 0);
    puts("NVMe namespace: registration, unregistration, a failed send and the free passed");
}

int
main(void)
{
    __TestFormats();
    __TestScan();
    __TestFailures();
    __TestRegistration();
    __TestRescan();
    __TestRemovedInUse();
    return 0;
}
