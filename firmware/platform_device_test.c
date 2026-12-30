#ifndef DEVICES_SOURCE
#define DEVICES_SOURCE "../../services/deviced/core/devices.c"
#endif
#include DEVICES_SOURCE
#include "../../services/deviced/core/dma-device.c"
#include "../../services/deviced/core/dma.c"
// Kernel registration is exercised by dma_service_test. This fixture keeps
// publication/registry failure injection independent of the manager transport.
static oserr_t __TestPublicationDma(uuid_t device) { (void)device; return OS_EOK; }
#define DmDmaRegisterDevice __TestPublicationDma
#include "../../services/deviced/core/publication.c"
#undef DmDmaRegisterDevice
#ifndef DISCOVER_SOURCE
#define DISCOVER_SOURCE "../../services/deviced/core/drivers.c"
#endif
#include DISCOVER_SOURCE
#ifndef CONFIGPARSER_SOURCE
#define CONFIGPARSER_SOURCE "../../services/deviced/core/configparser.c"
#endif
#include CONFIGPARSER_SOURCE
#include "../../services/deviced/core/match.c"
#include "../../librt/libds/list.c"
#include <stdio.h>

#define CHECK(value) do { if (!(value)) { printf("line %d: %s\n", __LINE__, #value); exit(1); } } while (0)

static struct usched_mtx* g_locks[8];
static unsigned int g_depth;
static unsigned int g_deliveries;
static unsigned int g_spawns;
static unsigned int g_subscriptions;
static void (*g_discoveryUnlockHook)(void);
static int g_failSpawn;
static int g_failSend;
// A device whose removal starts while its driver is being started.
static uuid_t g_removeDuringSpawn = UUID_INVALID;
static uuid_t g_lastDevice;
// The identity that OSProcessSpawn hands out, and the principal that the
// driver send double expects. A test that starts more drivers changes both
// and puts them back.
static uuid_t g_spawnProcess = 99;
static uint64_t g_spawnPrincipal = 0x123456780000002aULL;
// Runs inside OSProcessSpawn, while discovery holds g_driversLock.
static void (*g_spawnHook)(void);

// The process API keeps options opaque; this fixture records only fields it uses.
struct OSProcessOptions {
    const char* Arguments;
    Capabilities_t Capabilities;
    bool ExitEvent;
};

OSProcessOptions_t*
OSProcessOptionsNew(void)
{
    return calloc(1, sizeof(OSProcessOptions_t));
}

void
OSProcessOptionsDelete(
    _In_ OSProcessOptions_t* options)
{
    free(options);
}

void
OSProcessOptionsSetArguments(
    _In_ OSProcessOptions_t* options,
    _In_ const char* arguments)
{
    options->Arguments = arguments;
}

void
OSProcessOptionsSetCapabilities(
    _In_ OSProcessOptions_t* options,
    _In_ Capabilities_t capabilities)
{
    options->Capabilities = capabilities;
}

void
OSProcessOptionsSetExitEvent(
    _In_ OSProcessOptions_t* options,
    _In_ bool enabled)
{
    options->ExitEvent = enabled;
}

// Jobs that deviced queues (the job of a driver exit). They are only recorded,
// and a test runs them with __RunQueuedJobs at the point it wants them to run.
static struct {
    usched_task_fn Entry;
    void* Argument;
} g_queuedJobs[8];
static unsigned int g_queuedJobCount;

uuid_t
usched_job_queue(
    _In_ usched_task_fn entry,
    _In_ void* argument)
{
    CHECK(g_queuedJobCount < sizeof(g_queuedJobs) / sizeof(g_queuedJobs[0]));
    g_queuedJobs[g_queuedJobCount].Entry = entry;
    g_queuedJobs[g_queuedJobCount].Argument = argument;
    g_queuedJobCount++;
    return g_queuedJobCount;
}

// Runs the queued jobs in the order they were queued, and empties the queue.
static void
__RunQueuedJobs(void)
{
    unsigned int count = g_queuedJobCount;

    g_queuedJobCount = 0;
    for (unsigned int i = 0; i < count; i++) {
        g_queuedJobs[i].Entry(g_queuedJobs[i].Argument, NULL);
    }
}
// Keep failure diagnostics alongside the existing delivery and ownership checks.
static struct {
    enum OSSysLogLevel Level;
    char Text[256];
} g_diagnostics[32];
static unsigned int g_diagnosticCount;
// NOTICE lines (OSSYSLOGLEVEL_TRACE without __TRACE) and DEBUG lines are only
// kept for a test that sets this. The other tests count warnings and errors alone.
static int g_recordNotices;

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char* format,
    ...)
{
    va_list arguments;

    if (level != OSSYSLOGLEVEL_WARNING && level != OSSYSLOGLEVEL_ERROR &&
        !(g_recordNotices && (level == OSSYSLOGLEVEL_TRACE || level == OSSYSLOGLEVEL_DEBUG))) {
        return;
    }
    CHECK(g_diagnosticCount < sizeof(g_diagnostics) / sizeof(g_diagnostics[0]));
    g_diagnostics[g_diagnosticCount].Level = level;
    va_start(arguments, format);
    vsnprintf(g_diagnostics[g_diagnosticCount].Text,
        sizeof(g_diagnostics[g_diagnosticCount].Text), format, arguments);
    va_end(arguments);
    g_diagnosticCount++;
}

static int
__HasDiagnostic(
    _In_ enum OSSysLogLevel level,
    _In_ const char* text)
{
    unsigned int index;

    for (index = 0; index < g_diagnosticCount; index++) {
        if (g_diagnostics[index].Level == level &&
            strstr(g_diagnostics[index].Text, text) != NULL) {
            return 1;
        }
    }
    return 0;
}

void usched_mtx_init(struct usched_mtx* mutex, int type) { (void)type; memset(mutex, 0, sizeof(*mutex)); }
void usched_mtx_lock(struct usched_mtx* mutex)
{
    CHECK(g_depth < 8);
    for (unsigned int i = 0; i < g_depth; i++) { CHECK(g_locks[i] != mutex); }
    g_locks[g_depth++] = mutex;
}
void
usched_mtx_unlock(struct usched_mtx* mutex)
{
    CHECK(g_depth && g_locks[g_depth - 1] == mutex);
    g_depth--;
    if (mutex == &g_driversLock && g_discoveryUnlockHook != NULL) {
        g_discoveryUnlockHook();
    }
}
void spinlock_init(spinlock_t* lock) { memset(lock, 0, sizeof(*lock)); }
void spinlock_acquire(spinlock_t* lock) { (void)lock; }
void spinlock_release(spinlock_t* lock) { (void)lock; }
int* __errno(void) { static int error; return &error; }
gracht_client_t* GetGrachtClient(void) { return NULL; }
mstring_t* mstr_clone(mstring_t* text) { return (mstring_t*)strdup((char*)text); }
char* mstr_u8(mstring_t* text) { return strdup((char*)text); }
void mstr_delete(mstring_t* text) { free(text); }
int mstr_cmp(mstring_t* a, mstring_t* b) { return strcmp((char*)a, (char*)b); }
oserr_t
OSProcessSpawn(
    _In_     const char*          path,
    _In_Opt_ OSProcessOptions_t*  options,
    _Out_    OSProcessIdentity_t* identityOut)
{
    // Discovery must exclude readiness until it has stored the spawn result.
    CHECK(g_depth == 1 && g_locks[0] == &g_driversLock);
    CHECK(options != NULL && options->Capabilities == 0);
    CHECK(path && options->Arguments);
    // processd sends the exit event only to a spawner that asked for it.
    CHECK(options->ExitEvent);
    g_spawns++;
    if (g_spawnHook != NULL) {
        void (*hook)(void) = g_spawnHook;
        g_spawnHook = NULL;
        hook();
    }
    if (g_removeDuringSpawn != UUID_INVALID) {
        // The lookup runs without the registry lock, so a removal can start
        // here. A request that is still running keeps the record in place.
        CHECK(DmDeviceDestroy(g_removeDuringSpawn) == OS_EBUSY);
        g_removeDuringSpawn = UUID_INVALID;
    }
    if (g_failSpawn) {
        g_failSpawn = 0;
        return OS_EUNKNOWN;
    }

    *identityOut = (OSProcessIdentity_t) {
        .Process = g_spawnProcess,
        .Principal = g_spawnPrincipal
    };
    return OS_EOK;
}

// Only the real xHCI manifest of __TestXhciManifest lists capabilities.
static int g_allowCapabilities;

Capabilities_t
CapabilityParse(
    _In_ const char* name)
{
    // The other matching fixtures do not request process capabilities.
    CHECK(g_allowCapabilities);
    if (!strcmp(name, "deviceio-access")) {
        return CAPABILITY_DEVICEIO_ACCESS;
    }
    CHECK(!strcmp(name, "interrupt-control"));
    return CAPABILITY_INTERRUPT_CONTROL;
}

oserr_t OSDeviceIOCtl2(uuid_t device, uuid_t driver, enum OSIOCtlRequest request, void* buffer, size_t length)
{ (void)device; (void)driver; (void)request; (void)buffer; (void)length; return OS_ENOTSUPPORTED; }
int ctt_driver_subscribe(gracht_client_t* client, struct gracht_message_context* context)
{ (void)client; (void)context; g_subscriptions++; return 0; }
int ctt_driver_get_device_protocols(gracht_client_t* client, struct gracht_message_context* context, uuid_t device)
{ (void)client; (void)context; (void)device; return 0; }

static void
__FreeDescription(Device_t* device)
{
    free(device->Identification.Description);
    free(device->Identification.Manufacturer);
    free(device->Identification.Product);
    free(device->Identification.Revision);
    free(device->Identification.Serial);
    free(device);
}

int
ctt_driver_register_device(gracht_client_t* client, struct gracht_message_context* context,
    const struct sys_device* description)
{
    char bytes[8192];
    gracht_buffer_t buffer = { .data = bytes, .limit = sizeof(bytes) };
    struct sys_device decoded;
    PlatformDevice_t* device;
    DmDevice_t* assigned;
    uuid_t deviceId;

    (void)client; (void)context;
    if (description->content_type == SYS_DEVICE_CONTENT_BUS) {
        deviceId = description->content.bus.id;
    } else if (description->content_type == SYS_DEVICE_CONTENT_ACPI) {
        deviceId = description->content.acpi.id;
    } else {
        CHECK(description->content_type == SYS_DEVICE_CONTENT_PLATFORM);
        deviceId = description->content.platform.id;
    }
    // A driver can use the device as soon as this send completes. Its verified
    // assignment must already be visible, even when the send later fails.
    assigned = DmDeviceFindLocked(deviceId);
    CHECK(assigned != NULL && assigned->DriverId != UUID_INVALID);
    CHECK(assigned->DriverPrincipal == g_spawnPrincipal);
    if (g_failSend) { g_failSend = 0; return -1; }
    // Numeric matching tests use real bus descriptions; platform tests below
    // continue to exercise the full platform message round trip.
    if (description->content_type == SYS_DEVICE_CONTENT_BUS) {
        g_lastDevice = description->content.bus.id;
        g_deliveries++;
        return 0;
    }
    // An ACPI description goes through the generated wire code and back.
    if (description->content_type == SYS_DEVICE_CONTENT_ACPI) {
        AcpiDevice_t* acpi;

        serialize_sys_device(&buffer, description);
        CHECK(!buffer.error);
        buffer.limit = buffer.index;
        buffer.index = 0;
        sys_device_init(&decoded);
        deserialize_sys_device(&buffer, &decoded);
        CHECK(!buffer.error && buffer.index == buffer.limit && decoded.content_type == SYS_DEVICE_CONTENT_ACPI);
        acpi = (AcpiDevice_t*)from_sys_device(&decoded);
        // The devices that the xHCI and the TLMM manifests bind.
        CHECK(acpi && AcpiDeviceValidate(acpi) &&
              (!strcmp(acpi->Path, "\\_SB_.USB3") || !strcmp(acpi->Path, "\\_SB_.GIO0")));
        CHECK(acpi->Base.Id == deviceId && acpi->Flags == 0 &&
              !strcmp(acpi->Ids + 9, !strcmp(acpi->Path, "\\_SB_.USB3") ? "PNP0D15" : "QCOMFFEB"));
        __FreeDescription(&acpi->Base);
        sys_device_destroy(&decoded);
        g_lastDevice = deviceId;
        g_deliveries++;
        return 0;
    }
    CHECK(description->content_type == SYS_DEVICE_CONTENT_PLATFORM);
    serialize_sys_device(&buffer, description);
    CHECK(!buffer.error);
    buffer.limit = buffer.index;
    buffer.index = 0;
    sys_device_init(&decoded);
    deserialize_sys_device(&buffer, &decoded);
    CHECK(!buffer.error && buffer.index == buffer.limit);
    device = (PlatformDevice_t*)from_sys_device(&decoded);
    CHECK(device && PlatformDeviceValidate(device));
    CHECK(device->Pending == (PLATFORM_DEVICE_PENDING_INTERRUPTS | PLATFORM_DEVICE_PENDING_DMA));
    CHECK(device->Base.ParentId != UUID_INVALID);
    CHECK(device->Registers[0].Base == 0x1f00200000ULL);
    CHECK(device->Interrupts[0].Number == 31 && device->Interrupts[0].Controller == 42);
    g_lastDevice = device->Base.Id;
    g_deliveries++;
    __FreeDescription(&device->Base);
    sys_device_destroy(&decoded);
    return 0;
}

static struct __DmDriver*
__Driver(const char* yaml, const char* path, int ready)
{
    struct DriverConfiguration* configuration = calloc(1, sizeof(*configuration));
    struct __DmDriver* driver;

    CHECK(configuration != NULL);
    CHECK(DmDriverConfigParseYaml((const uint8_t*)yaml, strlen(yaml), configuration) == OS_EOK);
    CHECK(DmDriverAdd((mstring_t*)path, configuration) == OS_EOK);
    driver = g_drivers.tail->value;
    if (ready) {
        driver->State = DmDriverState_AVAILABLE;
        driver->Handle = 77 + driver->Id;
        driver->Process = 99;
        driver->Principal = 0x123456780000002aULL;
    }
    return driver;
}

// Frees a driver that __Driver added. Discovery never frees its drivers, so
// the tests do it themselves after taking the driver off g_drivers.
static void
__DestroyTestDriver(struct __DmDriver* driver)
{
    DmDriverConfigDestroy(driver->Configuration);
    mstr_delete(driver->Path);
    free(driver);
}

static PlatformDevice_t*
__Platform(uuid_t parent, const char* compatibles, unsigned int length)
{
    PlatformDevice_t* device = calloc(1, sizeof(*device));

    CHECK(device != NULL);
    device->Base.Kind = DeviceDescriptionPlatform;
    device->Base.Length = sizeof(*device);
    device->Base.ParentId = parent;
    device->Base.Identification.Description = strdup("firmware child");
    device->Version = 1;
    device->Pending = 3;
    device->FirmwareNode = 0x1234;
    memcpy(device->Compatibles, compatibles, length);
    device->CompatibleLength = length;
    device->RegisterCount = 1;
    device->Registers[0] = (struct PlatformRegister) { 0x1f00200000ULL, 0x100000 };
    device->InterruptCount = 1;
    device->Interrupts[0] = (struct PlatformInterrupt) { 42, 31, 1 };
    return device;
}

static void
__WireValidation(uuid_t parent)
{
    PlatformDevice_t* native = __Platform(parent, "snps,dwc3", sizeof("snps,dwc3"));
    struct sys_device wire;
    Device_t* copy;
    unsigned int count;

    CHECK(to_sys_device(&native->Base, &wire) == OS_EOK);
    copy = from_sys_device(&wire);
    CHECK(copy && ((PlatformDevice_t*)copy)->FirmwareNode == 0x1234);
    __FreeDescription(copy);
    count = wire.content.platform.compatibles_count;
    wire.content.platform.compatibles_count = PLATFORM_DEVICE_MAX_COMPATIBLES + 1;
    CHECK(from_sys_device(&wire) == NULL);
    wire.content.platform.compatibles_count = count - 1;
    CHECK(from_sys_device(&wire) == NULL);
    wire.content.platform.compatibles_count = count;
    wire.content.platform.registers_count = PLATFORM_DEVICE_MAX_REGISTERS + 1;
    CHECK(from_sys_device(&wire) == NULL);
    wire.content.platform.registers_count = 1;
    wire.content.platform.interrupts_count = PLATFORM_DEVICE_MAX_INTERRUPTS + 1;
    CHECK(from_sys_device(&wire) == NULL);
    wire.content.platform.interrupts_count = 1;
    wire.content.platform.registers[0].base = UINT64_MAX;
    CHECK(from_sys_device(&wire) == NULL);
    wire.content.platform.registers[0].base = 0x1f00200000ULL;
    wire.content.platform.version = 2;
    CHECK(from_sys_device(&wire) == NULL);
    sys_device_destroy(&wire);
    __FreeDescription(&native->Base);
}

static AcpiDevice_t*
__Acpi(uuid_t parent, uint32_t flags)
{
    static const char ids[] = "QCOM0FEE\0PNP0D15";
    AcpiDevice_t*     device = calloc(1, sizeof(*device));

    CHECK(device != NULL);
    device->Base.Kind = DeviceDescriptionAcpi;
    device->Base.Length = sizeof(*device);
    device->Base.ParentId = parent;
    device->Base.Identification.Description = strdup("\\_SB_.USB3");
    device->Version = ACPI_DEVICE_VERSION;
    device->Status = 0x0F;
    device->Flags = flags;
    memcpy(device->Ids, ids, sizeof(ids));
    device->IdLength = sizeof(ids);
    strcpy(device->Uid, "3");
    strcpy(device->Path, "\\_SB_.USB3");
    return device;
}

// The ACPI kind travels as its own variant, picked by the kind the registry
// keeps and not by the size. A receiver refuses a description that breaks
// the limits of AcpiDevice_t.
static void
__AcpiWireValidation(uuid_t parent)
{
    AcpiDevice_t*     native = __Acpi(parent, ACPI_DEVICE_KERNEL_MANAGED);
    AcpiDevice_t*     copy;
    struct sys_device wire;
    char              path[ACPI_DEVICE_MAX_PATH + 1];

    CHECK(to_sys_device_kind(&native->Base, DeviceDescriptionAcpi, &wire) == OS_EOK);
    CHECK(wire.content_type == SYS_DEVICE_CONTENT_ACPI);
    copy = (AcpiDevice_t*)from_sys_device(&wire);
    CHECK(copy != NULL && copy->Base.Length == sizeof(AcpiDevice_t));
    CHECK(copy->IdLength == native->IdLength && !memcmp(copy->Ids, native->Ids, native->IdLength));
    CHECK(!strcmp(copy->Uid, "3") && !strcmp(copy->Path, "\\_SB_.USB3"));
    CHECK(copy->Status == 0x0F && copy->Flags == ACPI_DEVICE_KERNEL_MANAGED && copy->Base.ParentId == parent);
    __FreeDescription(&copy->Base);

    // An ID list that does not end in a NUL byte, an empty ID, a path that
    // does not start at the root and a path that does not fit are refused.
    wire.content.acpi.ids[wire.content.acpi.ids_count - 1] = 'X';
    CHECK(from_sys_device(&wire) == NULL);
    wire.content.acpi.ids[wire.content.acpi.ids_count - 1] = '\0';
    wire.content.acpi.ids[8] = '\0';
    wire.content.acpi.ids[9] = '\0';
    CHECK(from_sys_device(&wire) == NULL);
    wire.content.acpi.ids[9] = 'P';
    wire.content.acpi.ids_count = ACPI_DEVICE_MAX_IDS + 1;
    CHECK(from_sys_device(&wire) == NULL);
    wire.content.acpi.ids_count = sizeof("QCOM0FEE\0PNP0D15");
    wire.content.acpi.path[0] = '_';
    CHECK(from_sys_device(&wire) == NULL);
    wire.content.acpi.path[0] = '\\';
    memset(path, 'A', sizeof(path) - 1);
    path[0] = '\\';
    path[sizeof(path) - 1] = '\0';
    free(wire.content.acpi.path);
    wire.content.acpi.path = strdup(path);
    CHECK(from_sys_device(&wire) == NULL);
    wire.content.acpi.flags = 0x80;
    sys_device_destroy(&wire);

    // A kind that does not match the description is refused, both ways.
    CHECK(to_sys_device_kind(&native->Base, DeviceDescriptionPlatform, &wire) == OS_EINVALPARAMS);
    native->Flags = 0x80;
    CHECK(to_sys_device_kind(&native->Base, DeviceDescriptionAcpi, &wire) == OS_EINVALPARAMS);
    native->Flags = 0;
    // A driver holds its own description and only knows its size.
    CHECK(to_sys_device(&native->Base, &wire) == OS_EOK && wire.content_type == SYS_DEVICE_CONTENT_ACPI);
    sys_device_destroy(&wire);
    __FreeDescription(&native->Base);
}

// A kernel-managed ACPI device is never given to a driver, even with binding
// enabled and a driver whose "acpi-ids" lists its _HID. An ordinary ACPI
// device is given to that driver, and never to a driver that only matches
// its class.
static void
__AcpiKernelManaged(uuid_t parent, struct __DmDriver* numeric)
{
    struct __DmDriver*          driver = __Driver("driver:\n  acpi-ids: [QCOM0FEE]\n", "acpi-usb", 1);
    struct DmDeviceRegistration registration = { .Kind = DmDeviceDescriptionAcpi };
    AcpiDevice_t*               managed = __Acpi(parent, ACPI_DEVICE_KERNEL_MANAGED);
    AcpiDevice_t*               ordinary = __Acpi(parent, 0);
    unsigned int                deliveries = g_deliveries;
    uuid_t                      lastDevice = g_lastDevice;
    uuid_t                      managedId;
    uuid_t                      ordinaryId;

    managed->Base.Class = ordinary->Base.Class = 0xC0003;
    managed->Base.Subclass = ordinary->Base.Subclass = 0x300000;
    registration.Description = &managed->Base;
    CHECK(DmDeviceCreateWithBus(&registration, 0, &managedId) == OS_EOK);
    registration.Description = &ordinary->Base;
    CHECK(DmDeviceCreateWithBus(&registration, 0, &ordinaryId) == OS_EOK);

    CHECK(DmDeviceEnableDriverBinding(managedId) == OS_EOK);
    DmDeviceRefreshDrivers();
    CHECK(g_deliveries == deliveries && DmDeviceFindLocked(managedId)->DriverId == UUID_INVALID);
    CHECK(DmDeviceFindLocked(managedId)->State == DmDeviceNoDriver);
    CHECK(DmDeviceEnableDriverBinding(ordinaryId) == OS_EOK);
    CHECK(g_deliveries == deliveries + 1 && g_lastDevice == ordinaryId);
    CHECK(DmDeviceFindLocked(ordinaryId)->DriverId == driver->Handle);

    CHECK(DmDeviceFindLocked(ordinaryId)->DriverId != numeric->Handle);

    CHECK(DmDeviceDestroy(ordinaryId) == OS_EOK && !driver->Devices.count);
    CHECK(DmDeviceDestroy(managedId) == OS_EOK);
    list_remove(&g_drivers, &driver->ListHeader);
    __DestroyTestDriver(driver);
    // The checks after this one count deliveries without these devices.
    g_deliveries = deliveries;
    g_lastDevice = lastDevice;
    puts("ACPI devices: wire form and kernel-managed devices passed");
}

static void
__RegisterMatchingBus(
    _InOut_ struct DmPublicationGroup* group,
    _In_    uint32_t                   productId,
    _InOut_ uuid_t*                    id)
{
    BusDevice_t* device = calloc(1, sizeof(*device));
    struct DmDeviceRegistration registration = { .Kind = DmDeviceDescriptionBus };

    CHECK(device != NULL);
    device->Base.Kind = DeviceDescriptionBus;
    device->Base.Length = sizeof(*device);
    device->Base.VendorId = 0x1234;
    device->Base.ProductId = productId;
    device->Base.Class = 0x120003;
    device->Base.Subclass = 0x340000;
    registration.Description = &device->Base;
    CHECK(DmPublicationAdd(group, &registration, 1, id) == OS_EOK);
}

static void
__ExactMatchPrecedence(void)
{
    struct DmPublicationGroup group = { 0 };
    struct __DmDriver* general;
    struct __DmDriver* exact;
    uuid_t exactId = UUID_INVALID;
    uuid_t fallbackId = UUID_INVALID;
    unsigned int deliveries = g_deliveries;
    unsigned int order;

    general = __Driver("driver:\n  type:\n    - class: 0x120003\n    - subclass: 0x340000\n", "general", 1);
    exact = __Driver("driver:\n  vendors:\n  - 0x1234:\n    - 0x5678\n", "exact", 1);
    for (order = 0; order < 2; order++) {
        __RegisterMatchingBus(&group, 0x5678, &exactId);
        __RegisterMatchingBus(&group, 0x9999, &fallbackId);
        DmDeviceRefreshDrivers();
        CHECK(g_deliveries == deliveries);
        CHECK(DmDeviceFindLocked(exactId)->State == DmDeviceNoDriver);
        CHECK(DmDeviceFindLocked(fallbackId)->State == DmDeviceNoDriver);
        CHECK(DmPublicationEnableBinding(&group) == OS_EBUSY);
        CHECK(DmPublicationFinish(&group) == OS_EOK);
    CHECK(DmPublicationPrepareDma(&group) == OS_EOK);
        CHECK(DmPublicationEnableBinding(&group) == OS_EOK);
        CHECK(DmDeviceFindLocked(exactId)->DriverId == exact->Handle);
        CHECK(DmDeviceFindLocked(fallbackId)->DriverId == general->Handle);
        CHECK(g_deliveries == deliveries + 2);
        CHECK(DmPublicationRemove(&group) == OS_EOK);
        CHECK(exactId == UUID_INVALID && fallbackId == UUID_INVALID);
        CHECK(!exact->Devices.count && !general->Devices.count);
        CHECK(group.State == DmPublicationCollecting);
        deliveries = g_deliveries;

        // Repeat with the exact driver listed first to rule out list-order luck.
        list_remove(&g_drivers, &general->ListHeader);
        list_append(&g_drivers, &general->ListHeader);
    }
    CHECK(g_devices.count == 0);
    puts("Driver matching: exact identity wins in either order; no binding before finish passed");
}

// The manifest key "acpi-ids" (D17 of docs/acpi-device-bus-design.md):
// every refused form with its log line, the order of an accepted list, and
// matching. The score is the position in the device's list, so a _HID match
// always beats a _CID match, whatever the driver order. ACPI devices only
// match "acpi-ids", and Device Tree devices only "compatibles".
static void
__TestAcpiIds(uuid_t parent)
{
    static const char hidAndCid[] = "QCOM0FEE\0PNP0D15";
    static const char cidOnly[] = "QCOM0FEF\0PNP0D15";
    const struct {
        const char* Yaml;
        const char* Diagnostic;
    } bad[] = {
        { "driver:\n  acpi-ids: []\n", "acpi-ids list is empty" },
        { "driver:\n  acpi-ids: PNP0303\n", "acpi-ids must be a sequence" },
        { "driver:\n  acpi-ids: [[PNP0303]]\n", "an ACPI ID must be a string" },
        { "driver:\n  acpi-ids: [PNP0303]\n  acpi-ids: [PNP0F13]\n", "duplicate acpi-ids list" },
        { "driver:\n  acpi-ids: [PNP0303, PNP0303]\n", "is listed twice" },
        { "driver:\n  acpi-ids: [\"\"]\n", "has length 0" },
        { "driver:\n  acpi-ids: [\"PNP 0303\"]\n", "only visible ASCII" },
        { "driver:\n  acpi-ids: [\"PNP\\t0303\"]\n", "only visible ASCII" },
        { "driver:\n  acpi-ids: [\"a\\0b\"]\n", "only visible ASCII" },
        { "driver:\n  acpi-ids: [\"\xc3\xa9\"]\n", "only visible ASCII" },
        { "driver:\n  acpi-ids: "
              "[aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa]\n", "has length 64" },
    };
    struct DriverIdentification identification = { .Kind = DriverIdentityAcpi };
    struct DmDeviceRegistration registration = { .Kind = DmDeviceDescriptionAcpi };
    AcpiDevice_t*               device = __Acpi(parent, 0);
    unsigned int                deliveries = g_deliveries;
    uuid_t                      lastDevice = g_lastDevice;
    uuid_t                      deviceId;
    struct DriverConfiguration  invalid;
    struct DriverCompatible*    entry;
    struct __DmDriver*          cid;
    struct __DmDriver*          hid;
    struct __DmDriver*          tree;

    for (unsigned int i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        g_diagnosticCount = 0;
        if (DmDriverConfigParseYaml((const uint8_t*)bad[i].Yaml, strlen(bad[i].Yaml), &invalid) == OS_EOK) {
            printf("invalid acpi-ids accepted at case %u\n", i);
            CHECK(0);
        }
        if (!__HasDiagnostic(OSSYSLOGLEVEL_ERROR, bad[i].Diagnostic)) {
            printf("acpi-ids case %u has no line with \"%s\"\n", i, bad[i].Diagnostic);
            CHECK(0);
        }
    }
    g_diagnosticCount = 0;

    // The longest ID that fits AcpiDevice_t is accepted, and the list keeps
    // the manifest's order. The _CID driver comes first in the driver list.
    cid = __Driver("driver:\n  acpi-ids: [PNP0D15, "
                   "\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\"]\n", "acpi-cid", 1);
    hid = __Driver("driver:\n  acpi-ids: [QCOM0FEE]\n", "acpi-hid", 1);
    tree = __Driver("driver:\n  compatibles: [QCOM0FEE, PNP0D15]\n", "tree", 1);
    CHECK(cid->Configuration->AcpiIds.count == 2 && hid->Configuration->AcpiIds.count == 1);
    entry = cid->Configuration->AcpiIds.head->value;
    CHECK(!strcmp(entry->Name, "PNP0D15"));
    entry = cid->Configuration->AcpiIds.head->next->value;
    CHECK(strlen(entry->Name) == ACPI_DEVICE_MAX_ID - 1);

    // _HID (position 1) against _CID (position 2).
    identification.FirmwareIds = hidAndCid;
    identification.FirmwareIdLength = sizeof(hidAndCid);
    CHECK(DmDriverMatchScore(hid->Configuration, &identification) == 1);
    CHECK(DmDriverMatchScore(cid->Configuration, &identification) == 2);
    // A Device Tree list is never used for an ACPI device.
    CHECK(DmDriverMatchScore(tree->Configuration, &identification) == 0);
    // A device with only the _CID known goes to the _CID driver.
    identification.FirmwareIds = cidOnly;
    identification.FirmwareIdLength = sizeof(cidOnly);
    CHECK(DmDriverMatchScore(hid->Configuration, &identification) == 0);
    CHECK(DmDriverMatchScore(cid->Configuration, &identification) == 2);
    // A list that does not end in a NUL byte is malformed, and an earlier
    // match does not count then.
    identification.FirmwareIds = hidAndCid;
    identification.FirmwareIdLength = sizeof(hidAndCid) - 1;
    CHECK(DmDriverMatchScore(hid->Configuration, &identification) == 0);
    // Case is kept.
    identification.FirmwareIds = "qcom0fee";
    identification.FirmwareIdLength = sizeof("qcom0fee");
    CHECK(DmDriverMatchScore(hid->Configuration, &identification) == 0);
    // A Device Tree device never matches "acpi-ids".
    identification.Kind = DriverIdentityPlatform;
    identification.FirmwareIds = hidAndCid;
    identification.FirmwareIdLength = sizeof(hidAndCid);
    CHECK(DmDriverMatchScore(hid->Configuration, &identification) == 0);
    CHECK(DmDriverMatchScore(tree->Configuration, &identification) == 1);
    // An unknown kind matches nothing.
    identification.Kind = (enum DriverIdentityKind)7;
    CHECK(DmDriverMatchScore(tree->Configuration, &identification) == 0);

    // Binding: the _CID driver comes first in the driver list, and the
    // registry still gives the device to the _HID driver.
    registration.Description = &device->Base;
    CHECK(DmDeviceCreateWithBus(&registration, 0, &deviceId) == OS_EOK);
    CHECK(DmDeviceEnableDriverBinding(deviceId) == OS_EOK);
    CHECK(g_deliveries == deliveries + 1 && g_lastDevice == deviceId);
    CHECK(DmDeviceFindLocked(deviceId)->DriverId == hid->Handle);
    CHECK(DmDeviceDestroy(deviceId) == OS_EOK && !hid->Devices.count);
    g_deliveries = deliveries;
    g_lastDevice = lastDevice;

    list_remove(&g_drivers, &tree->ListHeader);
    list_remove(&g_drivers, &hid->ListHeader);
    list_remove(&g_drivers, &cid->ListHeader);
    __DestroyTestDriver(tree);
    __DestroyTestDriver(hid);
    __DestroyTestDriver(cid);
    g_diagnosticCount = 0;
    puts("Driver matching: acpi-ids parsing, _HID over _CID and kind separation passed");
}

#ifndef XHCI_MANIFEST
#error XHCI_MANIFEST must name modules/serial/usb/xhci/xhci.yaml
#endif

// The xHCI driver's real manifest (stage B4 of
// docs/acpi-device-bus-design.md). It lists the generic ACPI IDs PNP0D10 and
// PNP0D15 next to its PCI class and compatibles. The laptop's USB3 (_HID
// QCOM0FEE, _CID PNP0D15) goes to it, a role switch host (PNP0CA1) goes to
// no driver.
static void
__TestXhciManifest(uuid_t parent)
{
    static const char           usb3Ids[] = "QCOM0FEE\0PNP0D15";
    static const char           roleSwitchIds[] = "QCOM0F8B\0PNP0CA1\0QCOMFFE1";
    struct DriverIdentification identification = { .Kind = DriverIdentityAcpi };
    struct DmDeviceRegistration registration = { .Kind = DmDeviceDescriptionAcpi };
    AcpiDevice_t*               usb3 = __Acpi(parent, 0);
    AcpiDevice_t*               roleSwitch = __Acpi(parent, 0);
    unsigned int                deliveries = g_deliveries;
    uuid_t                      lastDevice = g_lastDevice;
    struct DriverCompatible*    entry;
    struct __DmDriver*          xhci;
    uuid_t                      usb3Id;
    uuid_t                      roleSwitchId;
    char                        yaml[4096];
    FILE*                       file;
    size_t                      length;

    file = fopen(XHCI_MANIFEST, "rb");
    CHECK(file != NULL);
    length = fread(yaml, 1, sizeof(yaml) - 1, file);
    CHECK(length > 0 && length < sizeof(yaml) - 1 && !ferror(file));
    fclose(file);
    yaml[length] = '\0';
    g_allowCapabilities = 1;
    xhci = __Driver(yaml, "xhci", 1);
    g_allowCapabilities = 0;

    // The manifest keeps its other identities.
    CHECK(xhci->Configuration->Class == 0xC0003 && xhci->Configuration->Subclass == 0x300000);
    CHECK(xhci->Configuration->Compatibles.count == 2 && xhci->Configuration->AcpiIds.count == 2);
    entry = xhci->Configuration->AcpiIds.head->value;
    CHECK(!strcmp(entry->Name, "PNP0D10"));
    entry = xhci->Configuration->AcpiIds.head->next->value;
    CHECK(!strcmp(entry->Name, "PNP0D15"));
    identification.FirmwareIds = usb3Ids;
    identification.FirmwareIdLength = sizeof(usb3Ids);
    CHECK(DmDriverMatchScore(xhci->Configuration, &identification) == 2);
    identification.FirmwareIds = "PNP0D10";
    identification.FirmwareIdLength = sizeof("PNP0D10");
    CHECK(DmDriverMatchScore(xhci->Configuration, &identification) == 1);
    identification.FirmwareIds = roleSwitchIds;
    identification.FirmwareIdLength = sizeof(roleSwitchIds);
    CHECK(DmDriverMatchScore(xhci->Configuration, &identification) == 0);

    // Binding through the registry.
    memcpy(roleSwitch->Ids, roleSwitchIds, sizeof(roleSwitchIds));
    roleSwitch->IdLength = sizeof(roleSwitchIds);
    strcpy(roleSwitch->Path, "\\_SB_.URS0");
    CHECK(AcpiDeviceValidate(usb3) && AcpiDeviceValidate(roleSwitch));
    registration.Description = &usb3->Base;
    CHECK(DmDeviceCreateWithBus(&registration, 0, &usb3Id) == OS_EOK);
    registration.Description = &roleSwitch->Base;
    CHECK(DmDeviceCreateWithBus(&registration, 0, &roleSwitchId) == OS_EOK);
    CHECK(DmDeviceEnableDriverBinding(roleSwitchId) == OS_EOK);
    CHECK(g_deliveries == deliveries && DmDeviceFindLocked(roleSwitchId)->State == DmDeviceNoDriver);
    CHECK(DmDeviceEnableDriverBinding(usb3Id) == OS_EOK);
    CHECK(g_deliveries == deliveries + 1 && g_lastDevice == usb3Id);
    CHECK(DmDeviceFindLocked(usb3Id)->DriverId == xhci->Handle);

    CHECK(DmDeviceDestroy(usb3Id) == OS_EOK && !xhci->Devices.count);
    CHECK(DmDeviceDestroy(roleSwitchId) == OS_EOK);
    list_remove(&g_drivers, &xhci->ListHeader);
    __DestroyTestDriver(xhci);
    g_deliveries = deliveries;
    g_lastDevice = lastDevice;
    g_diagnosticCount = 0;
    puts("Driver matching: the xHCI manifest binds QCOM0FEE through PNP0D15, PNP0CA1 binds nothing");
}

#ifndef TLMM_MANIFEST
#error TLMM_MANIFEST must name modules/platform/qcom-tlmm/qcom-tlmm.yaml
#endif

// The TLMM driver's real manifest (stage N4 of docs/acpi-input-design.md,
// I13). It lists only the _HID QCOM0F0C of the laptop's GIO0: GIO0 goes to
// it, the keyboard (QTEC0001, PNP0C50) and an I2C controller (QCOM0F10) go
// to no driver.
static void
__TestTlmmManifest(uuid_t parent)
{
    static const char           gio0Ids[] = "QCOM0F0C\0QCOMFFEB";
    static const char           eckbIds[] = "QTEC0001\0PNP0C50";
    static const char           ic20Ids[] = "QCOM0F10\0QCOMFFEA";
    struct DriverIdentification identification = { .Kind = DriverIdentityAcpi };
    struct DmDeviceRegistration registration = { .Kind = DmDeviceDescriptionAcpi };
    AcpiDevice_t*               gio0 = __Acpi(parent, 0);
    AcpiDevice_t*               eckb = __Acpi(parent, 0);
    unsigned int                deliveries = g_deliveries;
    uuid_t                      lastDevice = g_lastDevice;
    struct DriverCompatible*    entry;
    struct __DmDriver*          tlmm;
    uuid_t                      gio0Id;
    uuid_t                      eckbId;
    char                        yaml[4096];
    FILE*                       file;
    size_t                      length;

    file = fopen(TLMM_MANIFEST, "rb");
    CHECK(file != NULL);
    length = fread(yaml, 1, sizeof(yaml) - 1, file);
    CHECK(length > 0 && length < sizeof(yaml) - 1 && !ferror(file));
    fclose(file);
    yaml[length] = '\0';
    g_allowCapabilities = 1;
    tlmm = __Driver(yaml, "qcom-tlmm", 1);
    g_allowCapabilities = 0;

    CHECK(tlmm->Configuration->Compatibles.count == 0 && tlmm->Configuration->AcpiIds.count == 1);
    // The PDC, which deviced registers for the driver.
    CHECK(tlmm->Configuration->RegisterWindows.Count == 1);
    CHECK(tlmm->Configuration->RegisterWindows.Windows[0].Address == 0xB220000);
    CHECK(tlmm->Configuration->RegisterWindows.Windows[0].Length == 0x2000);
    entry = tlmm->Configuration->AcpiIds.head->value;
    CHECK(!strcmp(entry->Name, "QCOM0F0C"));
    identification.FirmwareIds = gio0Ids;
    identification.FirmwareIdLength = sizeof(gio0Ids);
    CHECK(DmDriverMatchScore(tlmm->Configuration, &identification) == 1);
    identification.FirmwareIds = ic20Ids;
    identification.FirmwareIdLength = sizeof(ic20Ids);
    CHECK(DmDriverMatchScore(tlmm->Configuration, &identification) == 0);

    memcpy(gio0->Ids, gio0Ids, sizeof(gio0Ids));
    gio0->IdLength = sizeof(gio0Ids);
    strcpy(gio0->Path, "\\_SB_.GIO0");
    memcpy(eckb->Ids, eckbIds, sizeof(eckbIds));
    eckb->IdLength = sizeof(eckbIds);
    strcpy(eckb->Path, "\\_SB_.ECKB");
    CHECK(AcpiDeviceValidate(gio0) && AcpiDeviceValidate(eckb));
    registration.Description = &gio0->Base;
    CHECK(DmDeviceCreateWithBus(&registration, 0, &gio0Id) == OS_EOK);
    registration.Description = &eckb->Base;
    CHECK(DmDeviceCreateWithBus(&registration, 0, &eckbId) == OS_EOK);
    CHECK(DmDeviceEnableDriverBinding(eckbId) == OS_EOK);
    CHECK(g_deliveries == deliveries && DmDeviceFindLocked(eckbId)->State == DmDeviceNoDriver);
    CHECK(DmDeviceEnableDriverBinding(gio0Id) == OS_EOK);
    CHECK(g_deliveries == deliveries + 1 && g_lastDevice == gio0Id);
    CHECK(DmDeviceFindLocked(gio0Id)->DriverId == tlmm->Handle);

    CHECK(DmDeviceDestroy(gio0Id) == OS_EOK && !tlmm->Devices.count);
    CHECK(DmDeviceDestroy(eckbId) == OS_EOK);
    list_remove(&g_drivers, &tlmm->ListHeader);
    __DestroyTestDriver(tlmm);
    g_deliveries = deliveries;
    g_lastDevice = lastDevice;
    g_diagnosticCount = 0;
    puts("Driver matching: the TLMM manifest binds QCOM0F0C, PNP0C50 and QCOM0F10 bind nothing");
}

// The manifest keys "controller-compatibles" and "clock-routes": every
// accepted and refused form, and the lookup by driver endpoint that deviced
// uses when a driver enables its controller. Only a driver that reported its
// endpoint is found.
static void
__TestControllerManifest(void)
{
    static const char manifest[] =
        "driver:\n"
        "  compatibles: [\"brcm,bcm2835-mbox\"]\n"
        "  controller-compatibles:\n"
        "    - raspberrypi,firmware-gpio\n"
        "    - raspberrypi,firmware-clocks\n"
        "  clock-routes:\n"
        "    - compatible: brcm,bcm2711-cprman\n"
        "      clock: 51\n"
        "      controller-clock: 12\n"
        "    - compatible: test,other\n"
        "      clock: 0x10\n"
        "      controller-clock: 0\n";
    const char* bad[] = {
        // A key missing, repeated or unknown.
        "driver:\n  clock-routes:\n    - compatible: a\n      clock: 1\n",
        "driver:\n  clock-routes:\n    - compatible: a\n      clock: 1\n      clock: 2\n      controller-clock: 3\n",
        "driver:\n  clock-routes:\n    - compatible: a\n      clock: 1\n      controller-clock: 3\n      rate: 4\n",
        // Numbers that do not parse in full, are negative or do not fit.
        "driver:\n  clock-routes:\n    - compatible: a\n      clock: 5x\n      controller-clock: 3\n",
        "driver:\n  clock-routes:\n    - compatible: a\n      clock: -1\n      controller-clock: 3\n",
        "driver:\n  clock-routes:\n    - compatible: a\n      clock: 1\n      controller-clock: 0x100000000\n",
        "driver:\n  clock-routes:\n    - compatible: a\n      clock: \"\"\n      controller-clock: 3\n",
        // Empty, embedded NUL or too long compatible.
        "driver:\n  clock-routes:\n    - compatible: \"\"\n      clock: 1\n      controller-clock: 3\n",
        "driver:\n  clock-routes:\n    - compatible: \"a\\0b\"\n      clock: 1\n      controller-clock: 3\n",
        "driver:\n  clock-routes:\n    - compatible: "
            "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\n"
            "      clock: 1\n      controller-clock: 3\n",
        // Wrong shapes, a second list, and more routes than allowed.
        "driver:\n  clock-routes:\n    - compatible: [a]\n      clock: 1\n      controller-clock: 3\n",
        "driver:\n  clock-routes: a\n",
        "driver:\n  clock-routes: []\n  clock-routes: []\n",
        "driver:\n  clock-routes:\n"
            "    - {compatible: a, clock: 1, controller-clock: 1}\n"
            "    - {compatible: a, clock: 2, controller-clock: 2}\n"
            "    - {compatible: a, clock: 3, controller-clock: 3}\n"
            "    - {compatible: a, clock: 4, controller-clock: 4}\n"
            "    - {compatible: a, clock: 5, controller-clock: 5}\n",
        // Controller compatibles: empty list, wrong shapes, a second list,
        // a bad string and more entries than allowed.
        "driver:\n  controller-compatibles: []\n",
        "driver:\n  controller-compatibles: a\n",
        "driver:\n  controller-compatibles: [[a]]\n",
        "driver:\n  controller-compatibles: [a]\n  controller-compatibles: [b]\n",
        "driver:\n  controller-compatibles: [\"\"]\n",
        "driver:\n  controller-compatibles: [a, b, c, d, e]\n",
    };
    struct DriverConfiguration      invalid;
    struct DriverControllerManifest copy;
    struct DriverControllerManifest saved;
    struct __DmDriver*              driver;
    struct __DmDriver*              plain;

    // Each refused manifest logs. Only the lines of the last cases matter.
    for (unsigned int i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        g_diagnosticCount = 0;
        if (DmDriverConfigParseYaml((const uint8_t*)bad[i], strlen(bad[i]), &invalid) == OS_EOK) {
            printf("invalid clock route accepted at case %u\n", i);
            CHECK(0);
        }
    }
    g_diagnosticCount = 0;

    driver = __Driver(manifest, "routes", 0);
    CHECK(driver->Configuration->Controller.CompatibleCount == 2);
    CHECK(!strcmp(driver->Configuration->Controller.Compatibles[0], "raspberrypi,firmware-gpio"));
    CHECK(!strcmp(driver->Configuration->Controller.Compatibles[1], "raspberrypi,firmware-clocks"));
    CHECK(driver->Configuration->Controller.ClockRouteCount == 2);
    CHECK(!strcmp(driver->Configuration->Controller.ClockRoutes[0].Compatible, "brcm,bcm2711-cprman"));
    CHECK(driver->Configuration->Controller.ClockRoutes[0].Clock == 51);
    CHECK(driver->Configuration->Controller.ClockRoutes[0].ControllerClock == 12);
    CHECK(!strcmp(driver->Configuration->Controller.ClockRoutes[1].Compatible, "test,other"));
    CHECK(driver->Configuration->Controller.ClockRoutes[1].Clock == 16);
    CHECK(driver->Configuration->Controller.ClockRoutes[1].ControllerClock == 0);

    // Before the driver reported its endpoint, nothing is found, and the
    // output stays unchanged.
    memset(&copy, 0xa5, sizeof(copy));
    saved = copy;
    CHECK(DmDriverControllerManifest(700, &copy) == OS_ENOENT);
    CHECK(DmDriverControllerManifest(UUID_INVALID, &copy) == OS_ENOENT);
    CHECK(DmDriverControllerManifest(700, NULL) == OS_EINVALPARAMS);
    CHECK(!memcmp(&copy, &saved, sizeof(copy)));

    // Readiness makes the manifest reachable by the endpoint.
    driver->State = DmDriverState_LOADING;
    driver->Process = 98;
    driver->Principal = 0x1234567800000077ULL;
    DmHandleNotify(driver->Principal, driver->Id, 700);
    CHECK(driver->State == DmDriverState_AVAILABLE);
    CHECK(DmDriverControllerManifest(700, &copy) == OS_EOK);
    CHECK(!memcmp(&copy, &driver->Configuration->Controller, sizeof(copy)));
    CHECK(DmDriverControllerManifest(701, &copy) == OS_ENOENT);

    // A driver without the key has no routes.
    plain = __Driver("driver:\n  compatibles: [\"test,plain\"]\n", "plain", 0);
    plain->State = DmDriverState_LOADING;
    plain->Process = 97;
    plain->Principal = 0x1234567800000078ULL;
    DmHandleNotify(plain->Principal, plain->Id, 702);
    CHECK(DmDriverControllerManifest(702, &copy) == OS_EOK);
    CHECK(copy.CompatibleCount == 0 && copy.ClockRouteCount == 0);
    CHECK(!g_depth);
}

// The manifest key "register-windows" (stage N4 of docs/acpi-input-design.md,
// decision 2 of 2026-12-14): fixed register windows that deviced registers
// for the driver's device. Every accepted and refused form, and the lookup
// by driver endpoint.
static void
__TestRegisterWindowsManifest(void)
{
    static const char manifest[] =
        "driver:\n"
        "  acpi-ids: [VALI0F0C]\n"
        "  register-windows:\n"
        "    - address: 0xB220000\n"
        "      length: 0x2000\n"
        "    - length: 4096\n"
        "      address: 0x10000000000\n";
    const char* bad[] = {
        // Only the ACPI device bus hands windows over, so the key needs
        // acpi-ids. A platform-bus driver with it is refused.
        "driver:\n  compatibles: [vali,windows]\n  register-windows:\n    - address: 0x1000\n      length: 0x1000\n",
        "driver:\n  register-windows:\n    - address: 0x1000\n      length: 0x1000\n",
        // A key missing, repeated or unknown.
        "driver:\n  acpi-ids: [VALI0F0C]\n  register-windows:\n    - address: 0x1000\n",
        "driver:\n  acpi-ids: [VALI0F0C]\n  register-windows:\n    - length: 0x1000\n",
        "driver:\n  acpi-ids: [VALI0F0C]\n  register-windows:\n    - address: 1\n      address: 2\n      length: 3\n",
        "driver:\n  acpi-ids: [VALI0F0C]\n  register-windows:\n    - address: 1\n      length: 3\n      size: 4\n",
        // Numbers that do not parse in full or are negative, an empty window
        // and one that wraps past the end of the address space.
        "driver:\n  acpi-ids: [VALI0F0C]\n  register-windows:\n    - address: 0x10x\n      length: 3\n",
        "driver:\n  acpi-ids: [VALI0F0C]\n  register-windows:\n    - address: -1\n      length: 3\n",
        "driver:\n  acpi-ids: [VALI0F0C]\n  register-windows:\n    - address: 0x1000\n      length: 0\n",
        "driver:\n  acpi-ids: [VALI0F0C]\n  register-windows:\n    - address: 0xFFFFFFFFFFFFF000\n      length: 0x2000\n",
        "driver:\n  acpi-ids: [VALI0F0C]\n  register-windows:\n    - address: 0x100000000000000000\n      length: 1\n",
        // Wrong shapes, an empty list, a second list and more windows than
        // allowed.
        "driver:\n  acpi-ids: [VALI0F0C]\n  register-windows: a\n",
        "driver:\n  acpi-ids: [VALI0F0C]\n  register-windows: []\n",
        "driver:\n  acpi-ids: [VALI0F0C]\n  register-windows:\n    - address: [1]\n      length: 3\n",
        "driver:\n  acpi-ids: [VALI0F0C]\n  register-windows:\n    - {address: 1, length: 1}\n  register-windows:\n    - {address: 2, length: 1}\n",
        "driver:\n  acpi-ids: [VALI0F0C]\n  register-windows:\n"
            "    - {address: 0x1000, length: 1}\n"
            "    - {address: 0x2000, length: 1}\n"
            "    - {address: 0x3000, length: 1}\n",
    };
    struct DriverConfiguration   invalid;
    struct DriverRegisterWindows copy;
    struct __DmDriver*           driver;

    for (unsigned int i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        g_diagnosticCount = 0;
        if (DmDriverConfigParseYaml((const uint8_t*)bad[i], strlen(bad[i]), &invalid) == OS_EOK) {
            printf("invalid register window accepted at case %u\n", i);
            CHECK(0);
        }
    }
    g_diagnosticCount = 0;

    driver = __Driver(manifest, "windows", 0);
    CHECK(driver->Configuration->RegisterWindows.Count == 2);
    CHECK(driver->Configuration->RegisterWindows.Windows[0].Address == 0xB220000);
    CHECK(driver->Configuration->RegisterWindows.Windows[0].Length == 0x2000);
    CHECK(driver->Configuration->RegisterWindows.Windows[1].Address == 0x10000000000ULL);
    CHECK(driver->Configuration->RegisterWindows.Windows[1].Length == 4096);

    // The lookup finds the windows by the endpoint once the driver is ready.
    CHECK(DmDriverRegisterWindows(704, &copy) == OS_ENOENT);
    CHECK(DmDriverRegisterWindows(704, NULL) == OS_EINVALPARAMS);
    driver->State = DmDriverState_LOADING;
    driver->Process = 96;
    driver->Principal = 0x1234567800000079ULL;
    DmHandleNotify(driver->Principal, driver->Id, 704);
    CHECK(DmDriverRegisterWindows(704, &copy) == OS_EOK);
    CHECK(!memcmp(&copy, &driver->Configuration->RegisterWindows, sizeof(copy)));
    puts("Driver manifests: register-windows parsing, every refused form and the lookup passed");
}

static void
__TestDriverDiagnostics(void)
{
    struct DmPublicationGroup group = { 0 };
    struct __DmDriver* driver;
    uuid_t deviceId = UUID_INVALID;
    char diagnostic[256];

    DmDevicesInitialize();
    usched_mtx_init(&g_driversLock, USCHED_MUTEX_PLAIN);
    usched_mtx_init(&g_startedDriversLock, USCHED_MUTEX_PLAIN);
    __RegisterMatchingBus(&group, 0x5678, &deviceId);
    CHECK(DmPublicationFinish(&group) == OS_EOK);
    CHECK(DmPublicationPrepareDma(&group) == OS_EOK);
    g_diagnosticCount = 0;
    CHECK(DmPublicationEnableBinding(&group) == OS_EOK);
    CHECK(DmDeviceFindLocked(deviceId)->State == DmDeviceNoDriver && g_diagnosticCount == 0);
    driver = __Driver("driver:\n  vendors:\n  - 0x1234:\n    - 0x5678\n", "retry-driver", 0);

    g_failSpawn = 1;
    DmDeviceRefreshDrivers();
    CHECK(g_spawns == 1 && !driver->Devices.count && DmDeviceFindLocked(deviceId)->State == DmDeviceNoDriver);
    CHECK(driver->State == DmDriverState_FAILED && driver->Principal == 0);
    snprintf(diagnostic, sizeof(diagnostic),
        "DmDriverFind: starting driver %u for device %u failed: %u",
        driver->Id, deviceId, OS_EUNKNOWN);
    CHECK(__HasDiagnostic(OSSYSLOGLEVEL_WARNING, diagnostic));
    g_diagnosticCount = 0;
    DmDeviceRefreshDrivers();
    CHECK(g_spawns == 1 && driver->Devices.count == 0 && driver->State == DmDriverState_FAILED);
    CHECK(DmDeviceFindLocked(deviceId)->State == DmDeviceNoDriver);
    snprintf(diagnostic, sizeof(diagnostic),
        "DmDriverFind: driver %u for device %u could not be started earlier", driver->Id, deviceId);
    CHECK(__HasDiagnostic(OSSYSLOGLEVEL_WARNING, diagnostic));
    CHECK(driver->Process == UUID_INVALID && driver->Principal == 0);
    DmHandleNotify(0x123456780000002aULL, driver->Id, 500);
    CHECK(driver->Handle == UUID_INVALID && g_deliveries == 0);

    // The fixture explicitly removes the failed attempt before testing send retry.
    // Production discovery must never turn a lost spawn reply into another spawn.
    __ForgetDriverDevice(driver, deviceId);
    list_remove(&g_drivers, &driver->ListHeader);
    __DestroyTestDriver(driver);
    DmDeviceFindLocked(deviceId)->State = DmDeviceNoDriver;
    driver = __Driver("driver:\n  vendors:\n  - 0x1234:\n    - 0x5678\n", "send-retry-driver", 0);
    g_diagnosticCount = 0;
    DmDeviceRefreshDrivers();
    CHECK(g_spawns == 2 && driver->Principal == 0x123456780000002aULL);
    CHECK(g_diagnosticCount == 0);

    g_failSend = 1;
    DmHandleNotify(driver->Principal, driver->Id, 500);
    CHECK(g_deliveries == 0 && DmDeviceFindLocked(deviceId)->State == DmDeviceDriverRequested);
    CHECK(DmDeviceFindLocked(deviceId)->DriverId == driver->Handle);
    CHECK(DmDeviceFindLocked(deviceId)->DriverPrincipal == driver->Principal);
    CHECK(driver->Devices.count == 1 && driver->State == DmDriverState_AVAILABLE);
    snprintf(diagnostic, sizeof(diagnostic),
        "DmDevicesRegister: sending device %u to driver %u failed: -1", deviceId, driver->Handle);
    CHECK(__HasDiagnostic(OSSYSLOGLEVEL_WARNING, diagnostic));
    g_diagnosticCount = 0;
    DmDeviceRefreshDrivers();
    CHECK(g_deliveries == 0 && driver->Devices.count == 1);
    CHECK(DmDeviceFindLocked(deviceId)->DriverId == driver->Handle && g_diagnosticCount == 0);
    DmDeviceRefreshDrivers();
    CHECK(g_deliveries == 0);

    CHECK(DmPublicationRemove(&group) == OS_EOK && deviceId == UUID_INVALID);
    CHECK(g_devices.count == 0 && driver->Devices.count == 0 && g_depth == 0);
    list_remove(&g_drivers, &driver->ListHeader);
    __DestroyTestDriver(driver);
    puts("Driver diagnostics: normal misses, failed spawn/send context and retry state passed");
}

static void
__TestRemovalDuringLookup(void)
{
    struct DmPublicationGroup group = { 0 };
    struct __DmDriver*        driver;
    uuid_t                    deviceId = UUID_INVALID;
    unsigned int              spawns;

    DmDevicesInitialize();
    usched_mtx_init(&g_driversLock, USCHED_MUTEX_PLAIN);
    usched_mtx_init(&g_startedDriversLock, USCHED_MUTEX_PLAIN);
    __RegisterMatchingBus(&group, 0x5678, &deviceId);
    CHECK(DmPublicationFinish(&group) == OS_EOK);
    CHECK(DmPublicationPrepareDma(&group) == OS_EOK);
    CHECK(DmPublicationEnableBinding(&group) == OS_EOK);
    CHECK(DmDeviceFindLocked(deviceId)->State == DmDeviceNoDriver);
    driver = __Driver("driver:\n  vendors:\n  - 0x1234:\n    - 0x5678\n", "removal-driver", 0);

    // The driver fails to start, and the removal of its device begins before
    // the lookup hears of the failure. The failed lookup must leave the
    // removal standing. Otherwise the next refresh hands a device that is
    // going away to a driver.
    DmDeviceFindLocked(deviceId)->ActiveRequests = 1;
    spawns = g_spawns;
    g_failSpawn = 1;
    g_removeDuringSpawn = deviceId;
    DmDeviceRefreshDrivers();
    CHECK(g_spawns == spawns + 1 && g_removeDuringSpawn == UUID_INVALID);
    CHECK(DmDeviceFindLocked(deviceId)->State == DmDeviceRemoving);
    DmDeviceRefreshDrivers();
    CHECK(g_spawns == spawns + 1 && DmDeviceFindLocked(deviceId)->State == DmDeviceRemoving);

    __ForgetDriverDevice(driver, deviceId);
    DmDeviceFindLocked(deviceId)->ActiveRequests = 0;
    CHECK(DmPublicationRemove(&group) == OS_EOK && deviceId == UUID_INVALID);
    CHECK(g_devices.count == 0 && g_depth == 0);
    list_remove(&g_drivers, &driver->ListHeader);
    __DestroyTestDriver(driver);
    // The tests after this one count driver starts from zero.
    g_spawns = spawns;
    puts("Driver lookup: a removal that starts during a failed lookup stays in place passed");
}

int
main(
    _In_ int argc,
    _In_ char** argv)
{
    const char ethernet[] = "raspberrypi,rp1-gem\0cdns,macb";
    const char* bad[] = {
        "driver:\n  compatibles: snps,dwc3\n", "driver:\n  compatibles: []\n",
        "driver:\n  compatibles: [\"\"]\n", "driver:\n  compatibles: [ok]\n  compatibles: [again]\n",
        "driver:\n  compatibles: [\"bad\\0tail\"]\n", "driver:\n  compatibles: [broken\n",
        // A vendor that is still being built when parsing stops.
        "driver:\n  vendors:\n    - 0x1af4: {}\n"
    };
    // A vendor mapping without a key, with a second key or with a scalar
    // value, and a product sequence that comes before the vendor key.
    const struct {
        const char* Yaml;
        const char* Diagnostic;
    } badVendors[] = {
        { "driver:\n  vendors: [{}]\n", "ends without a vendor ID" },
        { "driver:\n  vendors:\n    - {0x1af4: [0x1001], 0x10de: [0x2]}\n", "vendor 0x1af4 has a second key" },
        { "driver:\n  vendors:\n    - 0x1af4: 0x1001\n", "vendor 0x1af4 has a second key" },
        { "driver:\n  vendors:\n    - ? [0x1001]\n      : x\n", "comes before its vendor ID" }
    };
    struct DriverConfiguration invalid;
    struct DriverIdentification identification = { 0 };
    struct __DmDriver* numeric;
    struct __DmDriver* fallback;
    struct __DmDriver* specific;
    struct __DmDriver* usb;
    struct __DmDriver* queued;
    PlatformDevice_t* platform;
    Device_t* parent;
    uuid_t parentId, ethId, usbId, lateId, cancelledId;
    unsigned int deliveries;
    size_t value = 0;
    struct OSIOCtlBusControl control = { 0 };

    if (argc == 2 && strcmp(argv[1], "--diagnostics-only") == 0) {
        __TestDriverDiagnostics();
        return 0;
    }
    __TestRemovalDuringLookup();

    DmDevicesInitialize();
    usched_mtx_init(&g_driversLock, USCHED_MUTEX_PLAIN);
    usched_mtx_init(&g_startedDriversLock, USCHED_MUTEX_PLAIN);
    parent = calloc(1, sizeof(*parent));
    parent->Length = sizeof(*parent);
    parent->VendorId = 0x1de4;
    parent->Identification.Description = strdup("RP1 parent");
    CHECK(DmDeviceCreate(parent, 0, 0, &parentId) == OS_EOK);
    __WireValidation(parentId);
    __AcpiWireValidation(parentId);
    // Each refused manifest logs, so the diagnostics start empty for every case.
    for (unsigned int i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        g_diagnosticCount = 0;
        if (DmDriverConfigParseYaml((const uint8_t*)bad[i], strlen(bad[i]), &invalid) == OS_EOK) {
            printf("invalid YAML accepted at case %u\n", i);
            CHECK(0);
        }
    }

    // A malformed vendor mapping is refused with a line that says what is wrong.
    for (unsigned int i = 0; i < sizeof(badVendors) / sizeof(badVendors[0]); i++) {
        g_diagnosticCount = 0;
        CHECK(DmDriverConfigParseYaml((const uint8_t*)badVendors[i].Yaml, strlen(badVendors[i].Yaml),
            &invalid) != OS_EOK);
        CHECK(__HasDiagnostic(OSSYSLOGLEVEL_ERROR, badVendors[i].Diagnostic));
    }
    g_diagnosticCount = 0;
    numeric = __Driver("driver:\n  type:\n    - class: 0xC0003\n    - subclass: 0x300000\n", "pci-usb", 1);
    fallback = __Driver("driver:\n  compatibles: [\"cdns,macb\"]\n", "fallback", 1);
    specific = __Driver("driver:\n  compatibles: [\"raspberrypi,rp1-gem\"]\n", "specific", 1);
    identification.Class = 0xC0003; identification.Subclass = 0x300000;
    // One implementation can bind the same controller through either provider.
    {
        struct DriverCompatible compatible = { .Name = "generic-xhci" };
        ELEMENT_INIT(&compatible.ListHeader, 0, &compatible);
        list_append(&numeric->Configuration->Compatibles, &compatible.ListHeader);
        CHECK(DmDriverMatchScore(numeric->Configuration, &identification) == 2);
        identification.Kind = DriverIdentityPlatform;
        identification.FirmwareIds = "generic-xhci";
        identification.FirmwareIdLength = sizeof("generic-xhci");
        CHECK(DmDriverMatchScore(numeric->Configuration, &identification) == 1);
        identification.Kind = DriverIdentityBus;
        list_remove(&numeric->Configuration->Compatibles, &compatible.ListHeader);
    }
    CHECK(DmDriverMatchScore(numeric->Configuration, &identification) == 2);
    identification.Kind = DriverIdentityPlatform; identification.FirmwareIds = ethernet;
    identification.FirmwareIdLength = sizeof(ethernet);
    CHECK(DmDriverMatchScore(numeric->Configuration, &identification) == 0);
    CHECK(DmDriverMatchScore(fallback->Configuration, &identification) == 2);
    CHECK(DmDriverMatchScore(specific->Configuration, &identification) == 1);
    identification.FirmwareIdLength--;
    CHECK(DmDriverMatchScore(specific->Configuration, &identification) == 0);

    platform = __Platform(parentId, ethernet, sizeof(ethernet));
    CHECK(DmDeviceCreate(&platform->Base, 0, 0, &ethId) == OS_EOK);
    DmDeviceRefreshDrivers();
    CHECK(!g_deliveries && !DmDeviceIsBindable(parentId));
    CHECK(DmHandleIoctl(700, ethId, OSIOCTLREQUEST_BUS_CONTROL, &control, sizeof(control)) == OS_EPERMISSIONS);
    CHECK(DmHandleIoctl2(700, ethId, 1, 4, 0, 4, &value) == OS_EPERMISSIONS);
    CHECK(DmDeviceEnableDriverBinding(ethId) == OS_EOK);
    CHECK(g_deliveries == 1 && g_lastDevice == ethId);
    CHECK(DmDeviceFindLocked(ethId)->DriverId == specific->Handle);
    CHECK(!fallback->Devices.count && specific->Devices.count == 1);
    DmDeviceRefreshDrivers();
    CHECK(g_deliveries == 1);

    platform = __Platform(parentId, "snps,dwc3", sizeof("snps,dwc3"));
    CHECK(DmDeviceCreate(&platform->Base, DEVICE_REGISTER_FLAG_LOADDRIVER, 0, &usbId) == OS_EOK);
    CHECK(DmDeviceFindLocked(usbId)->State == DmDeviceNoDriver);
    usb = __Driver("driver:\n  compatibles: [\"snps,dwc3\"]\n", "dwc3", 0);
    DmDeviceRefreshDrivers();
    CHECK(g_spawns == 1 && usb->Devices.count == 1 && usb->State == DmDriverState_LOADING);
    DmHandleNotify(usb->Principal, usb->Id, 500);
    CHECK(g_deliveries == 2 && g_lastDevice == usbId && usb->State == DmDriverState_AVAILABLE);
    __AcpiKernelManaged(parentId, numeric);
    __TestAcpiIds(parentId);
    __TestXhciManifest(parentId);
    __TestTlmmManifest(parentId);
    platform = __Platform(parentId, "snps,dwc3", sizeof("snps,dwc3"));
    g_failSend = 1;
    CHECK(DmDeviceCreate(&platform->Base, DEVICE_REGISTER_FLAG_LOADDRIVER, 0, &lateId) == OS_EOK);
    CHECK(DmDeviceFindLocked(lateId)->State == DmDeviceDriverRequested && usb->Devices.count == 1);
    DmDeviceRefreshDrivers();
    CHECK(g_deliveries == 2 && g_lastDevice == usbId && usb->Devices.count == 1);
    DmDeviceRefreshDrivers();
    CHECK(g_deliveries == 2);

    queued = __Driver("driver:\n  compatibles: [\"test,pending\"]\n", "pending", 0);
    platform = __Platform(parentId, "test,pending", sizeof("test,pending"));
    CHECK(DmDeviceCreate(&platform->Base, DEVICE_REGISTER_FLAG_LOADDRIVER, 0, &cancelledId) == OS_EOK);
    CHECK(queued->Devices.count == 1);
    CHECK(DmDeviceDestroy(cancelledId) == OS_EOK && !queued->Devices.count);
    deliveries = g_deliveries;
    DmHandleNotify(queued->Principal, queued->Id, 600);
    CHECK(g_deliveries == deliveries);
    CHECK(DmDeviceDestroy(parentId) == OS_EBUSY);
    CHECK(DmDeviceDestroy(ethId) == OS_EOK && !specific->Devices.count);
    CHECK(DmDeviceDestroy(usbId) == OS_EOK);
    CHECK(DmDeviceDestroy(lateId) == OS_EOK && !usb->Devices.count);
    CHECK(DmDeviceDestroy(parentId) == OS_EOK && !g_devices.count);
    CHECK(!DmDeviceIsBindable(ethId) && DmDevicesRegister(42, 500, ethId) == OS_ENOENT);
    __ExactMatchPrecedence();
    __TestControllerManifest();
    __TestRegisterWindowsManifest();
    CHECK(!g_depth);
    while (g_drivers.head) {
        struct __DmDriver* driver = g_drivers.head->value;
        CHECK(!driver->Devices.count);
        list_remove(&g_drivers, &driver->ListHeader);
        __DestroyTestDriver(driver);
    }
    puts("Platform devices: real registry/discovery, YAML matching, codec, gates, late binding and removal passed");
    return 0;
}

// These older fixtures create no manager attachments. Catch unexpected kernel
// registration instead of pretending a real attachment was installed.
oserr_t DMAAttachmentRegister(uuid_t manager, const OSDmaAttachmentParameters_t* parameters, OSDmaAttachmentId_t* output)
{ (void)manager; (void)parameters; (void)output; CHECK(0); return OS_EUNKNOWN; }
oserr_t DMAAttachmentRemove(uuid_t manager, const OSDmaAttachmentId_t* id)
{ (void)manager; (void)id; CHECK(0); return OS_EUNKNOWN; }
oserr_t DMADomainCreate(uuid_t manager, const OSDmaDomainParameters_t* parameters, OSDmaDomainId_t* domainOut)
{ (void)manager; (void)parameters; (void)domainOut; CHECK(0); return OS_EUNKNOWN; }
oserr_t DMADomainDestroy(uuid_t manager, const OSDmaDomainId_t* domain)
{ (void)manager; (void)domain; CHECK(0); return OS_EUNKNOWN; }
oserr_t DMAAttachmentRegisterTranslated(uuid_t manager, const OSDmaTranslatedAttachmentParameters_t* parameters,
                                        OSDmaAttachmentId_t* attachmentOut)
{ (void)manager; (void)parameters; (void)attachmentOut; CHECK(0); return OS_EUNKNOWN; }

// A test that places its own DMA record sets this hook, which stands in for
// the kernel's events of that record. Every other fixture has no record.
static oserr_t (*g_dmaDrainHook)(void);

oserr_t DmDmaDrainEventsLocked(void)
{
    if (g_dmaDrainHook != NULL) {
        return g_dmaDrainHook();
    }
    CHECK(g_dmDmaState.Devices == NULL);
    return OS_EOK;
}

oserr_t DMAAttachmentBind(uuid_t manager, const OSDmaBindParameters_t* request, OSDmaBindingResult_t* result)
{ (void)manager; (void)request; (void)result; CHECK(0); return OS_ENOTSUPPORTED; }
