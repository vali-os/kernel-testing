// Checks the order in which the USB mass storage driver lists a new disk and
// registers it with filed (modules/storage/msd/main.c and msd.c).
//
// filed answers the register request and then sends a stat query back to the
// driver at once. The driver handles that query in its own job, and the job
// can run before the registration job has read filed's answer. The doubles
// below run the stat handler while the registration job waits for filed's
// answer, which is the earliest point the query can be handled.
//
// The production sources are compiled into this file. Doubles replace the
// transport functions from functions.c, the USB library, the DMA pool and
// the IPC calls.
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

#ifndef MSD_MAIN_SOURCE
#define MSD_MAIN_SOURCE "../modules/storage/msd/main.c"
#endif
#ifndef MSD_DEVICE_SOURCE
#define MSD_DEVICE_SOURCE "../modules/storage/msd/msd.c"
#endif
#include MSD_MAIN_SOURCE
#include MSD_DEVICE_SOURCE
#include "../librt/libds/list.c"

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

#define TEST_DEVICE_ID      7
#define TEST_FILE_SERVICE   10
#define TEST_SERVER_IOD     11
#define TEST_DRIVER_HANDLE  12
#define TEST_SECTOR_COUNT   4096

// Number of WARNING and ERROR lines printed by the driver, and the last one.
static int  g_logCount;
static char g_lastLog[256];

// The answer to the register request: 0 when filed answers in time, or the
// errno of a failed wait (ETIMEDOUT when filed does not answer in time).
static int      g_registerWaitError;
static uint32_t g_registerWaitLimit;

// The transfer code of the configuration descriptor read.
static enum USBTransferCode g_configurationResult = USBTRANSFERCODE_SUCCESS;

// The register request sent to filed.
static int    g_registerCount;
static uuid_t g_registeredDriver;
static uuid_t g_registeredDevice;
static int    g_registeredFlags;

// The stat answer the driver sent while it waited for filed.
static int                        g_statCount;
static oserr_t                    g_statResult;
static struct sys_disk_descriptor g_statDescriptor;

static int                                g_unregisterCount;
static enum sys_storage_unregister_reason g_unregisterReason;
static int                                g_abandonCount;
static int                                g_usbCleanups;

// USB configuration with one SCSI bulk-only interface and two bulk endpoints.
static usb_endpoint_descriptor_t      g_endpoints[2];
static usb_device_interface_setting_t g_setting;
static usb_device_interface_t         g_interface;

// Vali's errno.h reads errno through __errno(). __GrachtAwaitCompleted reads
// it when a request cannot be abandoned.
int*
__errno(void)
{
    static int error;
    return &error;
}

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

// Every case runs in one job, so nothing waits for the lock or for a change.
void usched_mtx_init(struct usched_mtx* mutex, int type) { (void)mutex; (void)type; }
void usched_mtx_lock(struct usched_mtx* mutex) { CHECK(mutex == &g_lock); }
void usched_mtx_unlock(struct usched_mtx* mutex) { CHECK(mutex == &g_lock); }
void usched_cnd_init(struct usched_cnd* condition) { (void)condition; }
void usched_cnd_notify_all(struct usched_cnd* condition) { CHECK(condition == &g_changed); }
void usched_cnd_wait(struct usched_cnd* condition, struct usched_mtx* mutex) { CHECK(!"a wait that nobody ends"); }

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char* format,
    ...)
{
    va_list arguments;

    va_start(arguments, format);
    if (level == OSSYSLOGLEVEL_WARNING || level == OSSYSLOGLEVEL_ERROR) {
        va_list copy;

        va_copy(copy, arguments);
        vsnprintf(g_lastLog, sizeof(g_lastLog), format, copy);
        va_end(copy);
        g_logCount++;
    }
    vprintf(format, arguments);
    va_end(arguments);
    putchar('\n');
}

BufferPool_t*
UsbRetrievePool(void)
{
    return (BufferPool_t*)1;
}

oserr_t
BufferPoolAllocate(
    _In_  BufferPool_t* pool,
    _In_  size_t        length,
    _Out_ void**        addressOut)
{
    CHECK(pool == (BufferPool_t*)1);
    *addressOut = calloc(1, length);
    return *addressOut != NULL ? OS_EOK : OS_EOOM;
}

oserr_t
BufferPoolFree(
    _In_ BufferPool_t* pool,
    _In_ void*         address)
{
    CHECK(pool == (BufferPool_t*)1);
    free(address);
    return OS_EOK;
}

enum USBTransferCode
UsbGetActiveConfigDescriptor(
    _In_ usb_device_context_t*       deviceContext,
    _In_ usb_device_configuration_t* configuration)
{
    (void)deviceContext;
    if (g_configurationResult != USBTRANSFERCODE_SUCCESS) {
        return g_configurationResult;
    }
    memset(&g_endpoints, 0, sizeof(g_endpoints));
    g_endpoints[0].Address = USB_ENDPOINT_ADDRESS_IN | 1;
    g_endpoints[0].Attributes = USB_ENDPOINT_BULK;
    g_endpoints[1].Address = 2;
    g_endpoints[1].Attributes = USB_ENDPOINT_BULK;

    memset(&g_setting, 0, sizeof(g_setting));
    g_setting.base.Class = USB_CLASS_MSD;
    g_setting.base.Subclass = MSD_SUBCLASS_SCSI;
    g_setting.base.Protocol = MSD_PROTOCOL_BULK_ONLY;
    g_setting.base.NumEndpoints = 2;
    g_setting.endpoints = &g_endpoints[0];
    g_interface.settings = &g_setting;
    g_interface.settings_count = 1;

    memset(configuration, 0, sizeof(*configuration));
    configuration->base.NumInterfaces = 1;
    configuration->interfaces = &g_interface;
    return USBTRANSFERCODE_SUCCESS;
}

void
UsbFreeConfigDescriptor(
    _In_ usb_device_configuration_t* configuration)
{
    (void)configuration;
}

// Replaces the transport setup in functions.c.
oserr_t
MSDDeviceInitialize(
    _In_ MSDDevice_t* device)
{
    CHECK(device->Protocol == ProtocolBulk);
    CHECK(device->In != NULL && device->Out != NULL);
    return OS_EOK;
}

// The result of the next disk start. The real start logs its own failures
// and logs a drive without a medium (OS_ENOENT) only at debug level, so this
// double logs nothing.
static oserr_t g_startResult = OS_EOK;

// Replaces the disk start in functions.c. The sector size keeps the default
// that __GetDeviceProtocol sets.
oserr_t
MSDDeviceStart(
    _In_ MSDDevice_t* device)
{
    if (g_startResult != OS_EOK) {
        return g_startResult;
    }
    device->Descriptor.SectorCount = TEST_SECTOR_COUNT;
    device->IsReady = 1;
    return OS_EOK;
}

oserr_t
OSServiceWaitForFile(
    _In_ size_t timeout)
{
    (void)timeout;
    return OS_EOK;
}

uuid_t
OSServiceGetFile(void)
{
    return TEST_FILE_SERVICE;
}

gracht_client_t*
GetGrachtClient(void)
{
    return NULL;
}

int
__crt_get_server_iod(void)
{
    return TEST_SERVER_IOD;
}

uuid_t
GetNativeHandle(
    _In_ int descriptor)
{
    CHECK(descriptor == TEST_SERVER_IOD);
    return TEST_DRIVER_HANDLE;
}

int
sys_storage_register(
    _In_ gracht_client_t*               client,
    _In_ struct gracht_message_context* context,
    _In_ const uuid_t                   driverId,
    _In_ const uuid_t                   deviceId,
    _In_ const enum sys_storage_flags   flags)
{
    (void)client;
    (void)context;
    g_registerCount++;
    g_registeredDriver = driverId;
    g_registeredDevice = deviceId;
    g_registeredFlags = (int)flags;
    return 0;
}

// The register request waits with a time limit. When filed answers, it has
// also sent its stat query, which is handled here, before the registration
// job reads the answer.
int
gracht_client_await_timeout(
    _In_ gracht_client_t*               client,
    _In_ struct gracht_message_context* context,
    _In_ unsigned int                   flags,
    _In_ uint32_t                       timeoutMs)
{
    (void)client;
    (void)context;
    (void)flags;
    CHECK(g_registerCount != 0 && timeoutMs != 0);
    g_registerWaitLimit = timeoutMs;
    if (g_registerWaitError != 0) {
        errno = g_registerWaitError;
        return -1;
    }
    ctt_storage_stat_invocation(NULL, g_registeredDevice);
    return 0;
}

// No wait of the driver is without a time limit.
int
gracht_client_await(
    _In_ gracht_client_t*               client,
    _In_ struct gracht_message_context* context,
    _In_ unsigned int                   flags)
{
    (void)client;
    (void)context;
    (void)flags;
    CHECK(!"a wait without a time limit");
    return -1;
}

int
gracht_client_get_status(
    _In_ gracht_client_t*               client,
    _In_ struct gracht_message_context* context)
{
    (void)client;
    (void)context;
    return GRACHT_MESSAGE_COMPLETED;
}

int
sys_storage_register_result(
    _In_  gracht_client_t*               client,
    _In_  struct gracht_message_context* context,
    _Out_ oserr_t*                       resultOut)
{
    (void)client;
    (void)context;
    *resultOut = OS_EOK;
    return 0;
}

int
sys_storage_unregister(
    _In_ gracht_client_t*               client,
    _In_ struct gracht_message_context* context,
    _In_ const uuid_t                   driverId,
    _In_ const uuid_t                       deviceId,
    _In_ const enum sys_storage_unregister_reason reason)
{
    (void)client;
    (void)context;
    CHECK(driverId == TEST_DRIVER_HANDLE && deviceId == TEST_DEVICE_ID);
    g_unregisterCount++;
    g_unregisterReason = reason;
    return 0;
}

// OnUnload releases the USB library last.
void
UsbCleanup(void)
{
    g_usbCleanups++;
}

int
gracht_client_abandon(
    _In_ gracht_client_t*               client,
    _In_ struct gracht_message_context* context)
{
    (void)client;
    (void)context;
    g_abandonCount++;
    return 0;
}

int
ctt_storage_stat_response(
    _In_ struct gracht_message*      message,
    _In_ oserr_t                     result,
    _In_ struct sys_disk_descriptor* descriptor)
{
    (void)message;
    g_statCount++;
    g_statResult = result;
    g_statDescriptor = *descriptor;
    return 0;
}

// Registers the test disk the way deviced hands a new USB device over.
static MSDDevice_t*
__AddDisk(void)
{
    struct sys_device sysDevice;
    MSDDevice_t*      msdDevice;

    memset(&sysDevice, 0, sizeof(sysDevice));
    sysDevice.content_type = SYS_DEVICE_CONTENT_USB;
    sysDevice.content.usb.id = TEST_DEVICE_ID;
    ctt_driver_register_device_invocation(NULL, &sysDevice);
    msdDevice = __FindDevice(TEST_DEVICE_ID);
    CHECK(msdDevice != NULL);

    return msdDevice;
}

// A new disk must be listed before filed is asked to register it, so the stat
// query that filed sends right after its answer finds the disk. A removed
// device is gone for filed. testing/msd_removal_test.c has the other removals.
static void
__TestStatDuringRegister(void)
{
    MSDDevice_t* msdDevice;

    msdDevice = __AddDisk();
    CHECK(g_registerCount == 1);
    CHECK(g_registeredDriver == TEST_DRIVER_HANDLE && g_registeredDevice == TEST_DEVICE_ID);
    CHECK(g_registeredFlags == SYS_STORAGE_FLAGS_REMOVABLE);
    CHECK(g_statCount == 1 && g_statResult == OS_EOK);
    CHECK(g_statDescriptor.device_id == TEST_DEVICE_ID);
    CHECK(g_statDescriptor.driver_id == TEST_DRIVER_HANDLE);
    CHECK(g_statDescriptor.geometry.sectors_total == TEST_SECTOR_COUNT);
    CHECK(g_statDescriptor.geometry.sector_size == 512);
    CHECK(g_logCount == 0);

    CHECK(__FindDevice(TEST_DEVICE_ID) == msdDevice && g_unregisterCount == 0);
    CHECK(OnDeviceRemove(TEST_DEVICE_ID, DeviceRemoveGone) == OS_EOK);
    CHECK(g_unregisterCount == 1 && g_abandonCount == 1);
    CHECK(g_unregisterReason == SYS_STORAGE_UNREGISTER_REASON_DISK_GONE);
    CHECK(__FindDevice(TEST_DEVICE_ID) == NULL);
}

// The driver unloads with the device still attached: filed may still flush
// the disk.
static void
__TestUnload(void)
{
    int unregisterCount = g_unregisterCount;

    (void)__AddDisk();
    OnUnload();
    CHECK(g_unregisterCount == unregisterCount + 1);
    CHECK(g_unregisterReason == SYS_STORAGE_UNREGISTER_REASON_DRIVER_STOPPING);
    CHECK(__FindDevice(TEST_DEVICE_ID) == NULL && g_usbCleanups == 1);
}

// A device description that cannot be read is rejected and logged, and
// nothing is created or registered for it.
static void
__TestUnreadableDevice(void)
{
    struct sys_device sysDevice;
    int               registerCount = g_registerCount;
    int               logCount = g_logCount;

    // A platform description without compatible strings is invalid.
    memset(&sysDevice, 0, sizeof(sysDevice));
    sysDevice.content_type = SYS_DEVICE_CONTENT_PLATFORM;
    sysDevice.content.platform.id = TEST_DEVICE_ID;
    ctt_driver_register_device_invocation(NULL, &sysDevice);

    CHECK(g_registerCount == registerCount);
    CHECK(g_logCount == logCount + 1);
    CHECK(__FindDevice(TEST_DEVICE_ID) == NULL);
}

// A disk that does not start, or a drive without a medium, is freed without
// a word to filed: it was never registered, and filed would warn about an
// unknown disk. The driver adds no log line to the one the start printed.
static void
__TestStartFailed(void)
{
    struct sys_device sysDevice;
    oserr_t           results[] = { OS_ENOENT, OS_EDEVFAULT, OS_ETIMEOUT };
    size_t            i;

    for (i = 0; i < sizeof(results) / sizeof(results[0]); i++) {
        int registerCount = g_registerCount;
        int unregisterCount = g_unregisterCount;
        int logCount = g_logCount;

        g_startResult = results[i];
        memset(&sysDevice, 0, sizeof(sysDevice));
        sysDevice.content_type = SYS_DEVICE_CONTENT_USB;
        sysDevice.content.usb.id = TEST_DEVICE_ID;
        ctt_driver_register_device_invocation(NULL, &sysDevice);

        CHECK(__FindDevice(TEST_DEVICE_ID) == NULL);
        CHECK(g_registerCount == registerCount && g_unregisterCount == unregisterCount);
        CHECK(g_logCount == logCount);
    }
    g_startResult = OS_EOK;
}

// filed does not answer the register request in time. The request is
// abandoned, one error line names the device and the time limit, and the
// disk stays listed.
static void
__TestRegisterTimeout(void)
{
    int logCount = g_logCount;
    int abandonCount = g_abandonCount;

    g_registerWaitError = ETIMEDOUT;
    (void)__AddDisk();
    g_registerWaitError = 0;
    CHECK(g_registerWaitLimit == 10000);
    CHECK(g_logCount == logCount + 1 && g_abandonCount == abandonCount + 1);
    CHECK(strstr(g_lastLog, "filed did not answer the register request of device 7 within 10 seconds") != NULL);

    // filed may list the disk later, so it is unregistered as well.
    CHECK(OnDeviceRemove(TEST_DEVICE_ID, DeviceRemoveGone) == OS_EOK);
    CHECK(g_abandonCount == abandonCount + 2);
}

// A configuration descriptor that cannot be read ends the creation with one
// error line that names the device.
static void
__TestConfigurationFailed(void)
{
    struct sys_device sysDevice;
    int               registerCount = g_registerCount;
    int               logCount = g_logCount;

    g_configurationResult = USBTRANSFERCODE_STALL;
    memset(&sysDevice, 0, sizeof(sysDevice));
    sysDevice.content_type = SYS_DEVICE_CONTENT_USB;
    sysDevice.content.usb.id = TEST_DEVICE_ID;
    ctt_driver_register_device_invocation(NULL, &sysDevice);
    g_configurationResult = USBTRANSFERCODE_SUCCESS;

    CHECK(__FindDevice(TEST_DEVICE_ID) == NULL && g_registerCount == registerCount);
    CHECK(g_logCount == logCount + 1);
    CHECK(strstr(g_lastLog, "MSD device 7: failed to read the configuration descriptor") != NULL);
}

int
main(void)
{
    __TestStatDuringRegister();
    __TestUnreadableDevice();
    __TestStartFailed();
    __TestRegisterTimeout();
    __TestConfigurationFailed();
    __TestUnload();
    puts("MSD registration: disk is listed before filed's stat query, unreadable device rejected, a disk that "
         "does not start freed quietly, unregister reasons for a removed device and an unload");
    return 0;
}
