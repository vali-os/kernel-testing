// The life of a disk in the USB mass storage driver: production main.c, msd.c, functions.c
// and protocols/bulk.c against a modelled bulk-only disk, a modelled filed and a modelled
// USB controller driver. Each request runs as a job. A job gives the processor away when
// the driver waits for the USB controller, for filed or for another job, as on the one
// execution unit of a driver.
//
// The main cases stop a job in each of its waits, ask for the removal of the disk there,
// and let everything finish. ASan finds a job that uses a disk that was freed.
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <ucontext.h>

#ifndef MSD_MAIN_SOURCE
#define MSD_MAIN_SOURCE "../modules/storage/msd/main.c"
#endif
#ifndef MSD_DEVICE_SOURCE
#define MSD_DEVICE_SOURCE "../modules/storage/msd/msd.c"
#endif
#ifndef MSD_FUNCTIONS_SOURCE
#define MSD_FUNCTIONS_SOURCE "../modules/storage/msd/functions.c"
#endif
#ifndef MSD_BULK_SOURCE
#define MSD_BULK_SOURCE "../modules/storage/msd/protocols/bulk.c"
#endif
#include MSD_FUNCTIONS_SOURCE
#include MSD_BULK_SOURCE
#include MSD_DEVICE_SOURCE
#include MSD_MAIN_SOURCE
#include "../librt/libds/list.c"

// From the address sanitizer: the bytes that are allocated now.
size_t __sanitizer_get_current_allocated_bytes(void);

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

#define TEST_DEVICE        7
#define TEST_POOL_HANDLE   33
#define TEST_SHARED_HANDLE 34
#define TEST_FILE_SERVICE  10
#define TEST_SERVER_IOD    11
#define TEST_DRIVER_HANDLE 12
#define TEST_SECTOR_COUNT  4096
#define TEST_SECTOR_SIZE   512
#define TEST_SECTORS       4
#define TEST_LONG_SECTORS  2048 // 1 MiB
#define TEST_STACK_SIZE    (256 * 1024)
#define TEST_JOBS          6
#define TEST_BUFFERS       8

enum JobState {
    JOB_UNUSED,
    JOB_READY,
    JOB_FOR_ANSWER, // waits for the USB controller, for filed or for a time
    JOB_FOR_CHANGE, // waits for g_changed
    JOB_FOR_LOCK,   // waits for the command lock of the disk
    JOB_ENDED
};

enum JobKind {
    JOB_REGISTER,
    JOB_REMOVE,
    JOB_UNLOAD,
    JOB_READ,
    JOB_WRITE,
    JOB_FLUSH,
    JOB_STAT
};

// How filed answers the register request.
enum FiledAnswer {
    FILED_ACCEPTS,
    FILED_REFUSES,
    FILED_SILENT,     // no answer in time
    FILED_SEND_FAILS, // the request cannot be sent
    FILED_ABSENT      // the service does not appear
};

// How the disk takes the next read or write.
enum DiskFault {
    DISK_WORKS,
    DISK_STALLS_DATA,    // the data stage stalls, then the command fails with sense data
    DISK_STALLS_COMMAND, // the command block stalls, which needs the full recovery
    DISK_FAILS_DATA,     // a transfer error in the data stage, which needs it too
    DISK_SILENT,         // the data stage runs into its limit, and the recovery works
    DISK_DEAD,           // the data stage runs into its limit, and the recovery fails
    DISK_STUCK           // the command block runs into its limit, and the cancel is not confirmed
};

struct Job {
    ucontext_t              Context;
    void*                   Stack;
    enum JobState           State;
    enum JobKind            Kind;
    uuid_t                  DeviceId;
    enum DeviceRemoveReason Reason;
    oserr_t                 Result;
    bool                    Answered;
    size_t                  Sectors;
};

static ucontext_t  g_scheduler;
static struct Job  g_jobs[TEST_JOBS];
static struct Job* g_current;
static bool        g_locked;

static unsigned int     g_waits;
static bool             g_sendsYield;
static bool             g_oneRequest; // No other request uses the disk.
static enum FiledAnswer g_filed;
static bool             g_noMedium;
static enum DiskFault   g_fault;
static bool             g_controlsFail; // The disk answers no control request any more.

// The hardware is gone. Requests under way end with CANCELLED, and with g_proof false
// (the bus was not stopped) with a transfer error. A new request is a fault.
static bool g_gone;
static bool g_proof;

// The state of the disk between two transfers.
static uint8_t      g_command;
static bool         g_dataPending;
static bool         g_statusPending;
static bool         g_commandFailed;
static unsigned int g_notReady; // How often TEST UNIT READY still fails.

static unsigned int                       g_registers;
static unsigned int                       g_unregisters;
static enum sys_storage_unregister_reason g_unregisterReason;
static unsigned int                       g_cleanups;
static unsigned int                       g_stats;
static oserr_t                            g_statResult;
static char                               g_statSerial[32];

static void*        g_buffers[TEST_BUFFERS];
static unsigned int g_bufferCount;
static uint8_t      g_shared[TEST_LONG_SECTORS * TEST_SECTOR_SIZE];
static size_t       g_sectors; // The sectors of each read and write.

// The time limits of the transfers, in the order they were queued.
static uint32_t     g_limits[8];
static unsigned int g_limitCount;

static char         g_lines[32][256];
static int          g_levels[32];
static unsigned int g_lineCount;

int* __errno(void) { static int error; return &error; }

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format, ...)
{
    va_list arguments;

    // TRACE lines are not part of a normal log.
    if (level == OSSYSLOGLEVEL_TRACE) {
        return;
    }
    CHECK(g_lineCount < 32);
    va_start(arguments, format);
    vsnprintf(g_lines[g_lineCount], sizeof(g_lines[0]), format, arguments);
    va_end(arguments);
    g_levels[g_lineCount++] = (int)level;
}

// The number of warnings and errors in the log.
static unsigned int
__Problems(void)
{
    unsigned int count = 0;

    for (unsigned int i = 0; i < g_lineCount; i++) {
        count += g_levels[i] == OSSYSLOGLEVEL_WARNING || g_levels[i] == OSSYSLOGLEVEL_ERROR;
    }
    return count;
}

static unsigned int
__CountLine(const char* text)
{
    unsigned int count = 0;

    for (unsigned int i = 0; i < g_lineCount; i++) {
        count += strstr(g_lines[i], text) != NULL;
    }
    return count;
}

void spinlock_init(spinlock_t* lock) { (void)lock; }
void spinlock_acquire(spinlock_t* lock) { (void)lock; }
void spinlock_release(spinlock_t* lock) { (void)lock; }

void usched_mtx_init(struct usched_mtx* mutex, int type) { (void)mutex; (void)type; }
void usched_cnd_init(struct usched_cnd* condition) { (void)condition; }

static void __SwitchJob(enum JobState state);

// g_lock is never held over a wait. Every other mutex is the command lock of a disk, which
// is. Its owner field holds the job of this test.
void
usched_mtx_lock(struct usched_mtx* mutex)
{
    if (mutex != &g_lock) {
        CHECK(!g_locked && mutex->owner != (struct usched_job*)g_current);
        while (mutex->owner != NULL) {
            __SwitchJob(JOB_FOR_LOCK);
        }
        mutex->owner = (struct usched_job*)g_current;
        return;
    }
    CHECK(!g_locked);
    g_locked = true;
}

void
usched_mtx_unlock(struct usched_mtx* mutex)
{
    if (mutex != &g_lock) {
        CHECK(!g_locked && mutex->owner == (struct usched_job*)g_current);
        mutex->owner = NULL;
        for (int i = 0; i < TEST_JOBS; i++) {
            if (g_jobs[i].State == JOB_FOR_LOCK) {
                g_jobs[i].State = JOB_READY;
            }
        }
        return;
    }
    CHECK(g_locked);
    g_locked = false;
}

static void
__SwitchJob(enum JobState state)
{
    // No job may keep the lock while it waits.
    CHECK(g_current != NULL && !g_locked);
    g_current->State = state;
    CHECK(swapcontext(&g_current->Context, &g_scheduler) == 0);
}

void
usched_cnd_wait(struct usched_cnd* condition, struct usched_mtx* mutex)
{
    CHECK(condition == &g_changed);
    usched_mtx_unlock(mutex);
    __SwitchJob(JOB_FOR_CHANGE);
    usched_mtx_lock(mutex);
}

void
usched_cnd_notify_all(struct usched_cnd* condition)
{
    CHECK(condition == &g_changed && g_locked);
    for (int i = 0; i < TEST_JOBS; i++) {
        if (g_jobs[i].State == JOB_FOR_CHANGE) {
            g_jobs[i].State = JOB_READY;
        }
    }
}

// A wait for an answer.
static void
__Wait(void)
{
    g_waits++;
    __SwitchJob(JOB_FOR_ANSWER);
}

// A send. Other jobs can run meanwhile when g_sendsYield is set.
static void
__Send(void)
{
    CHECK(!g_locked);
    if (g_sendsYield) {
        __SwitchJob(JOB_READY);
    }
}

// The start of a request to the USB controller. None may go out for a disk that is gone.
static void
__BeginRequest(void)
{
    CHECK(!g_gone);
    __Wait();
}

int timespec_get(struct timespec* ts, int base) { *ts = (struct timespec) { 1, 0 }; return base; }

void
timespec_add(const struct timespec* a, const struct timespec* b, struct timespec* result)
{
    *result = (struct timespec) { a->tv_sec + b->tv_sec, a->tv_nsec + b->tv_nsec };
}

int usched_job_sleep(const struct timespec* until) { (void)until; __Wait(); return 0; }

oserr_t UsbInitialize(void) { return OS_EOK; }
BufferPool_t* UsbRetrievePool(void) { return (BufferPool_t*)1; }
uuid_t BufferPoolHandle(BufferPool_t* pool) { (void)pool; return TEST_POOL_HANDLE; }

void
UsbCleanup(void)
{
    // The pool is freed here, so no disk may be left.
    CHECK(g_devices.head == NULL && g_bufferCount == 0);
    g_cleanups++;
}

oserr_t
BufferPoolAllocate(BufferPool_t* pool, size_t length, void** addressOut)
{
    (void)pool;
    CHECK(g_bufferCount < TEST_BUFFERS);
    *addressOut = malloc(length);
    CHECK(*addressOut != NULL);
    memset(*addressOut, 0xA5, length);
    g_buffers[g_bufferCount++] = *addressOut;
    return OS_EOK;
}

oserr_t
BufferPoolFree(BufferPool_t* pool, void* address)
{
    (void)pool;
    for (unsigned int i = 0; i < g_bufferCount; i++) {
        if (g_buffers[i] == address) {
            g_buffers[i] = g_buffers[--g_bufferCount];
            free(address);
            return OS_EOK;
        }
    }
    CHECK(!"freed a buffer that is not allocated");
    return OS_EINVALPARAMS;
}

// An offset names the number of the buffer, as a transfer has no room for a host address.
// The buffers of a transfer are not freed before it ends, so the numbers stay valid.
size_t
BufferPoolOffset(BufferPool_t* pool, void* address)
{
    (void)pool;
    for (unsigned int i = 0; i < g_bufferCount; i++) {
        if (g_buffers[i] == address) {
            return i;
        }
    }
    CHECK(!"a transfer with a buffer that is not allocated");
    return 0;
}

// The code a control request ends with.
static enum USBTransferCode
__ControlResult(void)
{
    if (g_gone) {
        return g_proof ? USBTRANSFERCODE_CANCELLED : USBTRANSFERCODE_NORESPONSE;
    }
    if (g_controlsFail) {
        return USBTRANSFERCODE_TIMEOUT;
    }
    return USBTRANSFERCODE_SUCCESS;
}

enum USBTransferCode
UsbGetActiveConfigDescriptor(
    _In_ usb_device_context_t*       deviceContext,
    _In_ usb_device_configuration_t* configuration)
{
    static usb_endpoint_descriptor_t      endpoints[2];
    static usb_device_interface_setting_t setting;
    static usb_device_interface_t         interface;

    (void)deviceContext;
    __BeginRequest();
    if (__ControlResult() != USBTRANSFERCODE_SUCCESS) {
        return __ControlResult();
    }

    endpoints[0].Address = USB_ENDPOINT_ADDRESS_IN | 1;
    endpoints[0].Attributes = USB_ENDPOINT_BULK;
    endpoints[1].Address = 2;
    endpoints[1].Attributes = USB_ENDPOINT_BULK;
    setting.base.Class = USB_CLASS_MSD;
    setting.base.Subclass = MSD_SUBCLASS_SCSI;
    setting.base.Protocol = MSD_PROTOCOL_BULK_ONLY;
    setting.base.NumEndpoints = 2;
    setting.endpoints = &endpoints[0];
    interface.settings = &setting;
    interface.settings_count = 1;
    memset(configuration, 0, sizeof(*configuration));
    configuration->base.NumInterfaces = 1;
    configuration->interfaces = &interface;
    return USBTRANSFERCODE_SUCCESS;
}

void UsbFreeConfigDescriptor(usb_device_configuration_t* configuration) { (void)configuration; }

enum USBTransferCode
UsbExecutePacket(usb_device_context_t* context, uint8_t direction, uint8_t type, uint8_t valueLow,
                 uint8_t valueHigh, uint16_t index, uint16_t length, void* buffer)
{
    __BeginRequest();
    if (__ControlResult() == USBTRANSFERCODE_SUCCESS) {
        // The bulk-only reset ends the command of the disk.
        CHECK(type == MSD_REQUEST_RESET);
        g_dataPending = false;
        g_statusPending = false;
    }
    return __ControlResult();
}

enum USBTransferCode
UsbClearFeature(usb_device_context_t* context, uint8_t target, uint16_t index, uint16_t feature)
{
    __BeginRequest();
    return __ControlResult();
}

oserr_t
UsbEndpointReset(usb_device_context_t* context, uint8_t endpoint)
{
    __BeginRequest();
    if (g_gone) {
        return g_proof ? OS_ENOENT : OS_ETIMEOUT;
    }
    return OS_EOK;
}

void
UsbTransferInitialize(
    _In_ USBTransfer_t*             transfer,
    _In_ usb_device_context_t*      device,
    _In_ usb_endpoint_descriptor_t* endpoint,
    _In_ enum USBTransferType       type,
    _In_ enum USBTransferDirection  direction,
    _In_ unsigned int               flags,
    _In_ uuid_t                     handle,
    _In_ size_t                     offset,
    _In_ size_t                     length)
{
    CHECK(device != NULL && endpoint != NULL && type == USBTRANSFER_TYPE_BULK && flags == 0);
    memset(transfer, 0, sizeof(*transfer));
    transfer->Direction = direction;
    transfer->BufferHandle = handle;
    transfer->BufferOffset = offset;
    transfer->Length = length;
}

// Takes a command block.
static enum USBTransferCode
__TakeCommand(
    _In_ const MsdCommandBlock_t* block)
{
    // The disk takes one command at a time.
    CHECK(block->Signature == MSD_CBW_SIGNATURE && !g_statusPending);
    if (g_fault == DISK_STALLS_COMMAND) {
        g_fault = DISK_WORKS;
        return USBTRANSFERCODE_STALL;
    }
    g_command = block->CommandBytes[0];
    g_dataPending = block->DataLength != 0;
    g_statusPending = true;
    g_commandFailed = false;
    if (g_command == SCSI_TEST_UNIT_READY && (g_notReady != 0 || g_noMedium)) {
        g_notReady -= g_notReady != 0 ? 1 : 0;
        g_commandFailed = true;
    }
    return USBTRANSFERCODE_SUCCESS;
}

// Moves the data of the last command.
static enum USBTransferCode
__MoveData(
    _In_ uint8_t* data,
    _In_ size_t   length)
{
    g_dataPending = false;
    if (g_fault == DISK_STALLS_DATA && (g_command == SCSI_READ || g_command == SCSI_WRITE)) {
        g_fault = DISK_WORKS;
        g_commandFailed = true;
        return USBTRANSFERCODE_STALL;
    }
    if (g_fault == DISK_FAILS_DATA) {
        g_fault = DISK_WORKS;
        g_statusPending = false; // The recovery resets the disk.
        return USBTRANSFERCODE_NORESPONSE;
    }
    if (g_command == SCSI_WRITE) {
        return USBTRANSFERCODE_SUCCESS;
    }

    memset(data, 0, length);
    if (g_command == SCSI_READ_CAPACITY) {
        ((uint32_t*)data)[0] = rev32(TEST_SECTOR_COUNT - 1);
        ((uint32_t*)data)[1] = rev32(TEST_SECTOR_SIZE);
    } else if (g_command == SCSI_REQUEST_SENSE) {
        ScsiSense_t* sense = (ScsiSense_t*)data;

        // Becoming ready, or no medium.
        sense->ResponseStatus = 0x70;
        sense->Flags = 0x2;
        sense->AdditionalSenseCode = g_noMedium ? 0x3A : 0x04;
        sense->AdditionalSenseQualifier = 0x01;
    }
    return USBTRANSFERCODE_SUCCESS;
}

oserr_t
UsbTransferQueue(
    _In_  usb_device_context_t* deviceContext,
    _In_  USBTransfer_t*        transfer,
    _In_  uint32_t              timeoutMs,
    _Out_ enum USBTransferCode* transferResultOut,
    _Out_ size_t*               bytesTransferredOut)
{
    uint8_t* data = transfer->BufferHandle == TEST_POOL_HANDLE ?
        g_buffers[transfer->BufferOffset] : &g_shared[transfer->BufferOffset];

    (void)deviceContext;
    if (g_limitCount < sizeof(g_limits) / sizeof(g_limits[0])) {
        g_limits[g_limitCount++] = timeoutMs;
    }
    __BeginRequest();
    *transferResultOut = __ControlResult();
    *bytesTransferredOut = 0;
    if (g_gone) {
        return OS_EOK;
    }

    if ((g_fault == DISK_STUCK && transfer->Length == sizeof(MsdCommandBlock_t)) ||
        ((g_fault == DISK_SILENT || g_fault == DISK_DEAD) && g_dataPending)) {
        oserr_t oserr = g_fault == DISK_STUCK ? OS_EINPROGRESS : OS_ETIMEOUT;

        g_controlsFail = g_fault == DISK_DEAD;
        g_fault = DISK_WORKS;
        *transferResultOut = USBTRANSFERCODE_TIMEOUT;
        return oserr;
    }

    *bytesTransferredOut = transfer->Length;
    if (g_dataPending) {
        *transferResultOut = __MoveData(data, transfer->Length);
    } else if (transfer->Direction == USBTRANSFER_DIRECTION_OUT) {
        *transferResultOut = __TakeCommand((const MsdCommandBlock_t*)data);
    } else {
        MsdCommandStatus_t* status = (MsdCommandStatus_t*)data;

        CHECK(transfer->Length == sizeof(MsdCommandStatus_t) && g_statusPending);
        g_statusPending = false;
        status->Signature = MSD_CSW_OK_SIGNATURE;
        status->Tag = MSD_TAG_SIGNATURE | g_command;
        status->DataResidue = 0;
        status->Status = g_commandFailed ? MSD_CSW_FAIL : MSD_CSW_OK;
    }
    return OS_EOK;
}

// No case uses a drive with this transport.
MSDOperations_t UfiOperations = { NULL, NULL, NULL, NULL, NULL, NULL };

gracht_client_t* GetGrachtClient(void) { return NULL; }
gracht_server_t* __crt_get_module_server(void) { return NULL; }
gracht_protocol_t ctt_driver_server_protocol;
gracht_protocol_t ctt_storage_server_protocol;
int gracht_server_register_protocol(gracht_server_t* server, gracht_protocol_t* protocol) { return 0; }
int __crt_get_server_iod(void) { return TEST_SERVER_IOD; }
uuid_t GetNativeHandle(int descriptor) { CHECK(descriptor == TEST_SERVER_IOD); return TEST_DRIVER_HANDLE; }
uuid_t OSServiceGetFile(void) { return TEST_FILE_SERVICE; }

oserr_t
OSServiceWaitForFile(size_t timeout)
{
    CHECK(timeout != 0);
    __Wait();
    return g_filed == FILED_ABSENT ? OS_ETIMEOUT : OS_EOK;
}

int
sys_storage_register(gracht_client_t* client, struct gracht_message_context* context, const uuid_t driverId,
                     const uuid_t deviceId, const enum sys_storage_flags flags)
{
    CHECK(driverId == TEST_DRIVER_HANDLE && flags == SYS_STORAGE_FLAGS_REMOVABLE);
    CHECK(!g_gone && g_unregisters == 0);
    __Send();
    if (g_filed == FILED_SEND_FAILS) {
        return -1;
    }
    g_registers++;
    return 0;
}

// The wait for the answer to the register request. filed sends its stat query right
// after the answer, and the query can be handled before the setup goes on. No other
// request to filed is waited for.
int
gracht_client_await_timeout(gracht_client_t* client, struct gracht_message_context* context, unsigned int flags,
                            uint32_t timeoutMs)
{
    CHECK(g_registers == 1 && g_unregisters == 0 && timeoutMs == 10000);
    __Wait();
    if (g_filed == FILED_SILENT) {
        errno = ETIMEDOUT;
        return -1;
    }
    if (g_filed == FILED_ACCEPTS && !g_gone) {
        ctt_storage_stat_invocation(NULL, g_current->DeviceId);
    }
    return 0;
}

int
gracht_client_await(gracht_client_t* client, struct gracht_message_context* context, unsigned int flags)
{
    CHECK(!"a wait without a time limit");
    return -1;
}

int
gracht_client_get_status(gracht_client_t* client, struct gracht_message_context* context)
{
    return GRACHT_MESSAGE_COMPLETED;
}

int gracht_client_abandon(gracht_client_t* client, struct gracht_message_context* context) { return 0; }

int
sys_storage_register_result(gracht_client_t* client, struct gracht_message_context* context, oserr_t* resultOut)
{
    *resultOut = g_filed == FILED_REFUSES ? OS_EBUSY : OS_EOK;
    return 0;
}

int
sys_storage_unregister(gracht_client_t* client, struct gracht_message_context* context, const uuid_t driverId,
                       const uuid_t deviceId, const enum sys_storage_unregister_reason reason)
{
    CHECK(driverId == TEST_DRIVER_HANDLE);
    g_unregisters++;
    g_unregisterReason = reason;
    __Send();
    return 0;
}

// The caller frees the memory of a disk only when no answer needs it.
int
ctt_storage_stat_response(struct gracht_message* message, oserr_t result, struct sys_disk_descriptor* descriptor)
{
    __Send();
    g_stats++;
    g_statResult = result;
    g_statSerial[0] = '\0';
    if (result == OS_EOK) {
        snprintf(g_statSerial, sizeof(g_statSerial), "%s", descriptor->serial);
        CHECK(descriptor->geometry.sectors_total == TEST_SECTOR_COUNT);
    }
    return 0;
}

int
ctt_storage_transfer_response(struct gracht_message* message, oserr_t result, size_t sectorsTransferred)
{
    CHECK(!g_current->Answered);
    // A removal must not wait for the send of an answer.
    CHECK(!g_oneRequest || __FindDevice(g_current->DeviceId)->Users == 0);
    __Send();
    g_current->Answered = true;
    g_current->Result = result;
    g_current->Sectors = sectorsTransferred;
    return 0;
}

int
ctt_storage_flush_response(struct gracht_message* message, oserr_t result)
{
    return ctt_storage_transfer_response(message, result, 0);
}

int
ctt_driver_ioctl_response(struct gracht_message* message, uint8_t* in, uint32_t length, oserr_t result)
{
    return 0;
}

oserr_t
SHMAttachToken(const GrantToken_t* token, OSHandle_t* handle)
{
    *handle = (OSHandle_t) { .ID = TEST_SHARED_HANDLE };
    return OS_EOK;
}

void OSHandleDestroy(OSHandle_t* handle) { CHECK(handle->ID == TEST_SHARED_HANDLE); }

static void
__Transfer(
    _In_ enum sys_transfer_direction direction)
{
    struct sys_shm_transfer buffer;
    SHMTransfer_t           transfer = { 0 };

    transfer.Token.Version = GRANT_TOKEN_VERSION;
    transfer.Token.ControlHandleID = TEST_SHARED_HANDLE;
    transfer.Token.ExportGlobalHandleID = TEST_SHARED_HANDLE;
    transfer.Token.Options.TargetType = GrantTokenTargetTypeAny;
    transfer.Token.Options.TargetGlobalHandleID = UUID_INVALID;
    transfer.Token.Options.ResourceType = GrantTokenResourceTypeSHM;
    transfer.Token.Options.Scope = GrantTokenScopeRead | GrantTokenScopeWrite;
    transfer.Token.Options.Data.SHM.Length = (uint32_t)(g_sectors * TEST_SECTOR_SIZE);
    CHECK(__ToSysSHMTransfer(&transfer, &buffer) == OS_EOK);
    ctt_storage_transfer_invocation(NULL, g_current->DeviceId, direction, 0, 0, &buffer, g_sectors);
}

static void
__JobMain(void)
{
    struct sys_device device;

    switch (g_current->Kind) {
        case JOB_REGISTER:
            memset(&device, 0, sizeof(device));
            device.content_type = SYS_DEVICE_CONTENT_USB;
            device.content.usb.id = g_current->DeviceId;
            device.content.usb.identification.product = "test disk";
            device.content.usb.identification.serial = "serial-1";
            ctt_driver_register_device_invocation(NULL, &device);
            break;
        case JOB_REMOVE:
            g_current->Result = OnDeviceRemove(g_current->DeviceId, g_current->Reason);
            break;
        case JOB_UNLOAD:
            OnUnload();
            break;
        case JOB_READ:
            __Transfer(SYS_TRANSFER_DIRECTION_READ);
            break;
        case JOB_WRITE:
            __Transfer(SYS_TRANSFER_DIRECTION_WRITE);
            break;
        case JOB_FLUSH:
            ctt_storage_flush_invocation(NULL, g_current->DeviceId);
            break;
        case JOB_STAT:
            ctt_storage_stat_invocation(NULL, g_current->DeviceId);
            break;
    }
    __SwitchJob(JOB_ENDED);
}

// Lets a job run until it waits or ends.
static void
__Resume(struct Job* job)
{
    g_current = job;
    CHECK(swapcontext(&g_scheduler, &job->Context) == 0);
    g_current = NULL;
}

// Starts a job and lets it run until it waits or ends.
static struct Job*
__StartJob(enum JobKind kind, uuid_t deviceId, enum DeviceRemoveReason reason)
{
    struct Job* job = NULL;

    for (int i = 0; i < TEST_JOBS && job == NULL; i++) {
        if (g_jobs[i].State == JOB_UNUSED) {
            job = &g_jobs[i];
        }
    }
    CHECK(job != NULL);
    memset(job, 0, sizeof(*job));
    job->State = JOB_READY;
    job->Kind = kind;
    job->DeviceId = deviceId;
    job->Reason = reason;
    job->Result = OS_EUNKNOWN;
    job->Stack = malloc(TEST_STACK_SIZE);
    CHECK(job->Stack != NULL && getcontext(&job->Context) == 0);
    job->Context.uc_stack.ss_sp = job->Stack;
    job->Context.uc_stack.ss_size = TEST_STACK_SIZE;
    makecontext(&job->Context, __JobMain, 0);
    __Resume(job);
    return job;
}

// Answers every wait until all jobs have ended.
static void
__FinishJobs(void)
{
    unsigned int turns = 0;
    bool         left = true;

    while (left) {
        left = false;
        CHECK(turns++ < 300);
        for (int i = 0; i < TEST_JOBS; i++) {
            if (g_jobs[i].State == JOB_READY || g_jobs[i].State == JOB_FOR_ANSWER) {
                __Resume(&g_jobs[i]);
            }
            left |= g_jobs[i].State != JOB_ENDED && g_jobs[i].State != JOB_UNUSED;
        }
    }
    for (int i = 0; i < TEST_JOBS; i++) {
        free(g_jobs[i].Stack);
        g_jobs[i].Stack = NULL;
        g_jobs[i].State = JOB_UNUSED;
    }
}

static void
__ResetTest(void)
{
    CHECK(g_devices.head == NULL && g_bufferCount == 0);
    g_waits = 0;
    g_sectors = TEST_SECTORS;
    g_sendsYield = false;
    g_oneRequest = false;
    g_filed = FILED_ACCEPTS;
    g_noMedium = false;
    g_fault = DISK_WORKS;
    g_controlsFail = false;
    g_gone = false;
    g_dataPending = false;
    g_statusPending = false;
    g_notReady = 1;
    g_registers = 0;
    g_unregisters = 0;
    g_cleanups = 0;
    g_stats = 0;
    g_lineCount = 0;
}

// Sets a disk up. The setup includes a try that the disk answers with "becoming ready",
// so it has the waits of REQUEST SENSE and the sleep.
static void
__AddReadyDisk(void)
{
    (void)__StartJob(JOB_REGISTER, TEST_DEVICE, DeviceRemoveGone);
    __FinishJobs();
    CHECK(__FindDevice(TEST_DEVICE) != NULL && __FindDevice(TEST_DEVICE)->State == MSD_DEVICE_READY);
    CHECK(__FindDevice(TEST_DEVICE)->Users == 0 && g_bufferCount == 2);
}

// Asks for the end of the disk: a removal, or an unload when kind says so. The hardware
// is gone before the driver hears of a removal, as usbd detaches the device first.
static struct Job*
__EndDisk(enum JobKind kind, enum DeviceRemoveReason reason)
{
    g_gone = kind == JOB_REMOVE && reason != DeviceRemoveLeaving;
    g_proof = reason == DeviceRemoveGone;
    return __StartJob(kind, TEST_DEVICE, reason);
}

static void
__CheckGone(enum JobKind kind, enum DeviceRemoveReason reason, unsigned int unregisters)
{
    CHECK(g_devices.head == NULL && g_bufferCount == 0);
    CHECK(g_unregisters == unregisters && g_cleanups == (kind == JOB_UNLOAD ? 1U : 0U));
    // A disk that is still there and answers is not left in the middle of a command.
    CHECK(reason != DeviceRemoveLeaving || g_controlsFail || (!g_dataPending && !g_statusPending));
    if (unregisters != 0) {
        CHECK(g_unregisterReason == (reason == DeviceRemoveLeaving ?
            SYS_STORAGE_UNREGISTER_REASON_DRIVER_STOPPING : SYS_STORAGE_UNREGISTER_REASON_DISK_GONE));
    }
}

// The ways a disk ends.
static const struct {
    enum JobKind            Kind;
    enum DeviceRemoveReason Reason;
} g_ends[] = {
    { JOB_REMOVE, DeviceRemoveGone },
    { JOB_REMOVE, DeviceRemoveGoneBusNotStopped },
    { JOB_REMOVE, DeviceRemoveLeaving },
    { JOB_UNLOAD, DeviceRemoveLeaving }
};
#define TEST_ENDS (sizeof(g_ends) / sizeof(g_ends[0]))

// An idle disk, for each reason. filed is told once, and nothing is left.
static void
__TestReasons(void)
{
    struct Job* job;

    for (size_t end = 0; end < TEST_ENDS; end++) {
        size_t allocated = __sanitizer_get_current_allocated_bytes();

        __ResetTest();
        __AddReadyDisk();
        CHECK(g_registers == 1 && g_stats == 1 && g_statResult == OS_EOK && !strcmp(g_statSerial, "serial-1"));
        g_lineCount = 0;
        job = __EndDisk(g_ends[end].Kind, g_ends[end].Reason);
        CHECK(job->State == JOB_ENDED && (g_ends[end].Kind == JOB_UNLOAD || job->Result == OS_EOK));
        __FinishJobs();
        __CheckGone(g_ends[end].Kind, g_ends[end].Reason, 1);
        CHECK(__Problems() == 0);
        if (g_ends[end].Kind == JOB_REMOVE) {
            CHECK(g_lineCount == 1 && g_levels[0] == OSSYSLOGLEVEL_DEBUG);
            CHECK(!strcmp(g_lines[0], "MSD device 7: the device is gone, the driver let it go"));
        }

        // Nobody finds the disk any more.
        job = __StartJob(JOB_REMOVE, TEST_DEVICE, DeviceRemoveGone);
        CHECK(job->State == JOB_ENDED && job->Result == OS_ENOENT);
        job = __StartJob(JOB_READ, TEST_DEVICE, DeviceRemoveGone);
        CHECK(job->Answered && job->Result == OS_ENOENT);
        job = __StartJob(JOB_FLUSH, TEST_DEVICE, DeviceRemoveGone);
        CHECK(job->Answered && job->Result == OS_ENOENT);
        (void)__StartJob(JOB_STAT, TEST_DEVICE, DeviceRemoveGone);
        CHECK(g_statResult == OS_ENOENT && g_unregisters == 1);
        __FinishJobs();
        CHECK(__sanitizer_get_current_allocated_bytes() == allocated);
    }
    puts("MSD removal: an idle disk for each reason, an unknown disk passed");
}

// The end of the disk in each wait of the setup. The setup sends nothing more to a device
// that is gone, and tears the disk down itself until it is ready. From the registration
// on, filed is told, but only after it has answered.
static void
__TestEndDuringSetup(void)
{
    unsigned int waits;

    __ResetTest();
    __AddReadyDisk();
    waits = g_waits;
    (void)__EndDisk(JOB_REMOVE, DeviceRemoveGone);
    __FinishJobs();

    for (size_t end = 0; end < TEST_ENDS; end++) {
        for (unsigned int stop = 1; stop <= waits; stop++) {
            size_t       allocated = __sanitizer_get_current_allocated_bytes();
            struct Job*  setup;
            struct Job*  removal;
            struct Job*  read;
            unsigned int registers;

            __ResetTest();
            setup = __StartJob(JOB_REGISTER, TEST_DEVICE, DeviceRemoveGone);
            while (g_waits < stop) {
                __Resume(setup);
            }
            CHECK(setup->State == JOB_FOR_ANSWER && __FindDevice(TEST_DEVICE) != NULL);
            // The last two waits are the ones for filed.
            CHECK((__FindDevice(TEST_DEVICE)->State == MSD_DEVICE_READY) == (stop > waits - 2));

            removal = __EndDisk(g_ends[end].Kind, g_ends[end].Reason);
            CHECK(removal->State == JOB_FOR_CHANGE && g_unregisters == 0);
            read = __StartJob(JOB_READ, TEST_DEVICE, DeviceRemoveGone);
            CHECK(read->Answered && read->Result == OS_ENOENT);
            while (setup->State != JOB_ENDED) {
                CHECK(removal->State != JOB_ENDED);
                __Resume(setup);
            }

            // The first four waits are the descriptors and the three resets. No request
            // follows a removal in one of them, also when only the driver stops.
            CHECK(stop > 4 || g_waits == stop);

            // Only a request that was sent before is registered.
            registers = stop == waits ? 1 : 0;
            __FinishJobs();
            CHECK(g_registers == registers && (g_ends[end].Kind == JOB_UNLOAD || removal->Result == OS_EOK));
            __CheckGone(g_ends[end].Kind, g_ends[end].Reason, registers);
            CHECK(__Problems() == 0 && __CountLine("no medium") == 0);
            CHECK(__sanitizer_get_current_allocated_bytes() == allocated);
        }
    }
    printf("MSD removal: the end of the disk in each of %u waits of the setup passed\n", waits);
}

// The end of the disk in each wait of a request of filed. filed is told at once, while the
// request still runs. The disk is freed after the request. A request of a disk that is gone
// is answered with OS_ENOENT and 0 sectors. When only the driver stops, it is finished.
static void
__TestEndDuringRequest(enum JobKind kind, enum DiskFault fault, const char* name)
{
    oserr_t      expected = OS_EOK;
    unsigned int waits;
    struct Job*  request;

    __ResetTest();
    __AddReadyDisk();
    g_waits = 0;
    g_fault = fault;
    request = __StartJob(kind, TEST_DEVICE, DeviceRemoveGone);
    __FinishJobs();
    waits = g_waits;
    if (fault != DISK_WORKS) {
        expected = OS_EDEVFAULT;
    }
    CHECK(waits >= 2 && request->Result == expected);
    CHECK(request->Sectors == (expected == OS_EOK && kind != JOB_FLUSH ? TEST_SECTORS : 0));
    (void)__EndDisk(JOB_REMOVE, DeviceRemoveGone);
    __FinishJobs();

    for (size_t end = 0; end < TEST_ENDS; end++) {
        for (unsigned int stop = 1; stop <= waits; stop++) {
            for (int yields = 0; yields < 2; yields++) {
                size_t      allocated = __sanitizer_get_current_allocated_bytes();
                struct Job* removal;
                bool        stays = g_ends[end].Reason == DeviceRemoveLeaving;

                __ResetTest();
                __AddReadyDisk();
                g_waits = 0;
                g_fault = fault;
                request = __StartJob(kind, TEST_DEVICE, DeviceRemoveGone);
                while (g_waits < stop) {
                    __Resume(request);
                }
                CHECK(request->State == JOB_FOR_ANSWER && __FindDevice(TEST_DEVICE)->Users == 1);
                g_lineCount = 0;
                g_sendsYield = yields != 0;
                g_oneRequest = true;

                removal = __EndDisk(g_ends[end].Kind, g_ends[end].Reason);
                CHECK(g_unregisters == 1);
                CHECK(removal->State == (yields ? JOB_READY : JOB_FOR_CHANGE));
                CHECK(__FindDevice(TEST_DEVICE) != NULL);
                __FinishJobs();

                CHECK(request->Answered && request->Result == (stays ? expected : OS_ENOENT));
                CHECK(request->Sectors == (stays && expected == OS_EOK && kind != JOB_FLUSH ? TEST_SECTORS : 0));
                CHECK(g_ends[end].Kind == JOB_UNLOAD || removal->Result == OS_EOK);
                __CheckGone(g_ends[end].Kind, g_ends[end].Reason, 1);
                CHECK(stays || __Problems() == 0);
                CHECK(__sanitizer_get_current_allocated_bytes() == allocated);
            }
        }
    }
    printf("MSD removal: the end of the disk in each of %u waits of %s passed\n", waits, name);
}

// Two requests under way and a second removal. The second request waits for the command of
// the first one. Each gets its answer, the disk is freed after both, and both removals answer
// that it is gone. The second request sends nothing.
static void
__TestTwoRequests(void)
{
    size_t      allocated = __sanitizer_get_current_allocated_bytes();
    struct Job* requests[2];
    struct Job* removals[2];

    __ResetTest();
    __AddReadyDisk();
    requests[0] = __StartJob(JOB_READ, TEST_DEVICE, DeviceRemoveGone);
    requests[1] = __StartJob(JOB_FLUSH, TEST_DEVICE, DeviceRemoveGone);
    CHECK(__FindDevice(TEST_DEVICE)->Users == 2 && requests[1]->State == JOB_FOR_LOCK);

    removals[0] = __EndDisk(JOB_REMOVE, DeviceRemoveGone);
    removals[1] = __StartJob(JOB_REMOVE, TEST_DEVICE, DeviceRemoveGone);
    __Resume(requests[0]);
    CHECK(requests[0]->Answered && requests[0]->Result == OS_ENOENT);
    CHECK(__FindDevice(TEST_DEVICE) != NULL && __FindDevice(TEST_DEVICE)->Users == 1);
    CHECK(removals[0]->State == JOB_FOR_CHANGE && removals[1]->State == JOB_FOR_CHANGE);
    __FinishJobs();
    CHECK(requests[1]->Answered && requests[1]->Result == OS_ENOENT);
    CHECK(removals[0]->Result == OS_EOK && removals[1]->Result == OS_EOK);
    __CheckGone(JOB_REMOVE, DeviceRemoveGone, 1);
    CHECK(__Problems() == 0 && __sanitizer_get_current_allocated_bytes() == allocated);
    puts("MSD removal: two requests under way and a second removal passed");
}

// Requests of filed at the same time. Each one runs from its command block to the end of its
// recovery before the next one starts, which the model of the disk checks.
static void
__TestOneCommandAtATime(void)
{
    static const enum DiskFault faults[] = {
        DISK_WORKS, DISK_STALLS_DATA, DISK_STALLS_COMMAND, DISK_FAILS_DATA, DISK_SILENT
    };

    for (size_t i = 0; i < sizeof(faults) / sizeof(faults[0]); i++) {
        struct Job* requests[4];

        __ResetTest();
        __AddReadyDisk();
        g_fault = faults[i];
        requests[0] = __StartJob(JOB_READ, TEST_DEVICE, DeviceRemoveGone);
        requests[1] = __StartJob(JOB_FLUSH, TEST_DEVICE, DeviceRemoveGone);
        requests[2] = __StartJob(JOB_WRITE, TEST_DEVICE, DeviceRemoveGone);
        requests[3] = __StartJob(JOB_READ, TEST_DEVICE, DeviceRemoveGone);
        CHECK(__FindDevice(TEST_DEVICE)->Users == 4);
        __FinishJobs();
        CHECK(requests[0]->Result == (faults[i] == DISK_WORKS ? OS_EOK : OS_EDEVFAULT));
        for (int r = 1; r < 4; r++) {
            CHECK(requests[r]->Answered && requests[r]->Result == OS_EOK);
        }
        (void)__EndDisk(JOB_REMOVE, DeviceRemoveGone);
        __FinishJobs();
        __CheckGone(JOB_REMOVE, DeviceRemoveGone, 1);
    }
    puts("MSD removal: one command at a time passed");
}

// The time limits after a flush. Every transfer of a flush gets 60 seconds. The reads and
// writes that follow get 30 again, and the data stage one more for each 512 KiB.
static void
__TestLimitsAfterFlush(void)
{
    static const struct { enum JobKind Kind; size_t Sectors; uint32_t Limits[3]; } cases[] = {
        { JOB_FLUSH, TEST_SECTORS, { 60000, 60000 } },
        { JOB_READ, TEST_SECTORS, { 30000, 30000, 30000 } },
        { JOB_WRITE, TEST_LONG_SECTORS, { 30000, 32000, 30000 } },
        { JOB_FLUSH, TEST_SECTORS, { 60000, 60000 } },
        { JOB_READ, TEST_LONG_SECTORS, { 30000, 32000, 30000 } },
        { JOB_WRITE, TEST_SECTORS, { 30000, 30000, 30000 } }
    };

    __ResetTest();
    __AddReadyDisk();
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        unsigned int transfers = cases[i].Kind == JOB_FLUSH ? 2 : 3;
        struct Job*  job;

        g_sectors = cases[i].Sectors;
        g_limitCount = 0;
        job = __StartJob(cases[i].Kind, TEST_DEVICE, DeviceRemoveGone);
        __FinishJobs();
        CHECK(job->Result == OS_EOK && g_limitCount == transfers);
        for (unsigned int transfer = 0; transfer < transfers; transfer++) {
            CHECK(g_limits[transfer] == cases[i].Limits[transfer]);
        }
    }
    (void)__EndDisk(JOB_REMOVE, DeviceRemoveGone);
    __FinishJobs();
    __CheckGone(JOB_REMOVE, DeviceRemoveGone, 1);
    puts("MSD removal: time limits of reads and writes after a flush passed");
}

// A disk that is given up. filed is told once that it is gone. The request that found it, one
// that waited for its turn and all later ones fail with OS_EDEVFAULT, and nothing more goes to
// the disk. The driver keeps the disk until it is removed or unloaded.
static void
__TestGivenUp(void)
{
    static const enum DiskFault faults[] = { DISK_DEAD, DISK_STUCK };

    for (size_t i = 0; i < 2; i++) {
        for (size_t end = 0; end < TEST_ENDS; end++) {
            size_t       allocated = __sanitizer_get_current_allocated_bytes();
            struct Job*  requests[2];
            struct Job*  job;
            unsigned int waits;

            __ResetTest();
            __AddReadyDisk();
            g_fault = faults[i];
            requests[0] = __StartJob(JOB_READ, TEST_DEVICE, DeviceRemoveGone);
            requests[1] = __StartJob(JOB_WRITE, TEST_DEVICE, DeviceRemoveGone);
            __FinishJobs();
            CHECK(requests[0]->Result == OS_EDEVFAULT && requests[1]->Result == OS_EDEVFAULT);
            CHECK(g_unregisters == 1 && g_unregisterReason == SYS_STORAGE_UNREGISTER_REASON_DISK_GONE);
            CHECK(__CountLine("the disk is given up") == 1 && __Problems() == 2);

            waits = g_waits;
            job = __StartJob(JOB_READ, TEST_DEVICE, DeviceRemoveGone);
            CHECK(job->Answered && job->Result == OS_EDEVFAULT);
            job = __StartJob(JOB_FLUSH, TEST_DEVICE, DeviceRemoveGone);
            CHECK(job->Answered && job->Result == OS_EDEVFAULT);
            (void)__StartJob(JOB_STAT, TEST_DEVICE, DeviceRemoveGone);
            CHECK(g_statResult == OS_EDEVFAULT && g_waits == waits);
            __FinishJobs();

            // The command block that the controller did not give back stays in the pool.
            CHECK(g_bufferCount == 2);
            if (faults[i] == DISK_STUCK) {
                CHECK(__FindDevice(TEST_DEVICE)->CommandBlock == NULL);
                CHECK(BufferPoolFree(UsbRetrievePool(), g_buffers[0]) == OS_EOK);
            }
            job = __EndDisk(g_ends[end].Kind, g_ends[end].Reason);
            CHECK(job->State == JOB_ENDED && (g_ends[end].Kind == JOB_UNLOAD || job->Result == OS_EOK));
            __FinishJobs();
            CHECK(g_devices.head == NULL && g_bufferCount == 0 && g_unregisters == 1);
            CHECK(__sanitizer_get_current_allocated_bytes() == allocated);
        }
    }

    // The driver stops while a request finds that the disk is dead. The disk still belongs to
    // that removal, so a request that waited gets the answer of a disk that leaves.
    for (int second = 0; second < 2; second++) {
        struct Job* requests[2];
        struct Job* removals[2] = { NULL, NULL };

        __ResetTest();
        __AddReadyDisk();
        g_fault = DISK_DEAD;
        requests[0] = __StartJob(JOB_READ, TEST_DEVICE, DeviceRemoveGone);
        requests[1] = __StartJob(JOB_WRITE, TEST_DEVICE, DeviceRemoveGone);
        removals[0] = __EndDisk(JOB_REMOVE, DeviceRemoveLeaving);
        while (!requests[0]->Answered) {
            __Resume(requests[0]);
        }
        CHECK(__FindDevice(TEST_DEVICE)->State == MSD_DEVICE_LEAVING);
        if (second) {
            removals[1] = __StartJob(JOB_REMOVE, TEST_DEVICE, DeviceRemoveLeaving);
        }
        __FinishJobs();
        CHECK(requests[0]->Result == OS_EDEVFAULT && requests[1]->Result == OS_ENOENT);
        CHECK(removals[0]->Result == OS_EOK && (!second || removals[1]->Result == OS_EOK));
        __CheckGone(JOB_REMOVE, DeviceRemoveLeaving, 1);
    }
    puts("MSD removal: a disk that is given up passed");
}

// The disk is given up while the driver still waits for filed's answer to the registration.
// The job of the registration tells filed after that answer, once.
static void
__TestGivenUpDuringRegistration(void)
{
    struct Job* setup;
    struct Job* read;

    __ResetTest();
    setup = __StartJob(JOB_REGISTER, TEST_DEVICE, DeviceRemoveGone);
    while (g_registers == 0) {
        __Resume(setup);
    }
    g_fault = DISK_DEAD;
    read = __StartJob(JOB_READ, TEST_DEVICE, DeviceRemoveGone);
    while (!read->Answered) {
        __Resume(read);
    }
    CHECK(read->Result == OS_EDEVFAULT && g_unregisters == 0);
    CHECK(__FindDevice(TEST_DEVICE)->State == MSD_DEVICE_FAILED);
    __FinishJobs();
    CHECK(g_unregisters == 1 && g_unregisterReason == SYS_STORAGE_UNREGISTER_REASON_DISK_GONE);
    (void)__EndDisk(JOB_REMOVE, DeviceRemoveGone);
    __FinishJobs();
    __CheckGone(JOB_REMOVE, DeviceRemoveGone, 1);
    puts("MSD removal: a disk given up during its registration passed");
}

// filed reads from the disk before the driver has read its answer to the registration. A
// removal tells filed as soon as the registration has ended, while the read still runs.
static void
__TestRegistrationEndsFirst(void)
{
    struct Job* setup;
    struct Job* read;
    struct Job* removal;

    __ResetTest();
    setup = __StartJob(JOB_REGISTER, TEST_DEVICE, DeviceRemoveGone);
    while (g_registers == 0) {
        __Resume(setup);
    }
    read = __StartJob(JOB_READ, TEST_DEVICE, DeviceRemoveGone);
    CHECK(read->State == JOB_FOR_ANSWER && __FindDevice(TEST_DEVICE)->Users == 2);

    removal = __EndDisk(JOB_REMOVE, DeviceRemoveGone);
    CHECK(removal->State == JOB_FOR_CHANGE && g_unregisters == 0);
    while (setup->State != JOB_ENDED) {
        __Resume(setup);
    }
    CHECK(removal->State == JOB_READY);
    __Resume(removal);
    CHECK(removal->State == JOB_FOR_CHANGE && g_unregisters == 1 && !read->Answered);
    __FinishJobs();
    CHECK(read->Result == OS_ENOENT && removal->Result == OS_EOK);
    __CheckGone(JOB_REMOVE, DeviceRemoveGone, 1);
    puts("MSD removal: filed told at the end of the registration, before a read that runs passed");
}

// The answer to a stat query points at the disk's texts. The disk may be freed while the
// answer is sent.
static void
__TestStatDuringRemoval(void)
{
    __ResetTest();
    __AddReadyDisk();
    g_sendsYield = true;
    (void)__StartJob(JOB_STAT, TEST_DEVICE, DeviceRemoveGone);
    CHECK(g_stats == 1);
    (void)__EndDisk(JOB_REMOVE, DeviceRemoveGone);
    g_sendsYield = false;
    __Resume(&g_jobs[1]);
    CHECK(g_devices.head == NULL && g_stats == 1);
    __FinishJobs();
    CHECK(g_stats == 2 && g_statResult == OS_EOK && !strcmp(g_statSerial, "serial-1"));
    __CheckGone(JOB_REMOVE, DeviceRemoveGone, 1);
    puts("MSD removal: a stat answer outlives the disk passed");
}

// The ways filed takes the register request. A disk that filed may list is unregistered,
// also when its answer did not come in time. One that filed does not have is not. The disk
// stays with the driver in every case, so its removal finds it.
static void
__TestFiledAnswers(void)
{
    static const struct { enum FiledAnswer Answer; unsigned int Unregisters; } cases[] = {
        { FILED_ACCEPTS, 1 }, { FILED_REFUSES, 0 }, { FILED_SILENT, 1 }, { FILED_SEND_FAILS, 0 }, { FILED_ABSENT, 0 }
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        struct Job* removal;

        __ResetTest();
        g_filed = cases[i].Answer;
        __AddReadyDisk();
        CHECK(__Problems() == (cases[i].Answer == FILED_ACCEPTS ? 0U : 1U));
        removal = __EndDisk(JOB_REMOVE, DeviceRemoveGone);
        __FinishJobs();
        CHECK(removal->Result == OS_EOK);
        __CheckGone(JOB_REMOVE, DeviceRemoveGone, cases[i].Unregisters);
    }
    puts("MSD removal: filed is told only about a disk it may list passed");
}

// A drive without a medium is dropped after its setup. A removal then finds nothing. A
// device that the driver has already is refused, and the first one stays.
static void
__TestNoDisk(void)
{
    size_t      allocated = __sanitizer_get_current_allocated_bytes();
    struct Job* job;

    __ResetTest();
    g_noMedium = true;
    (void)__StartJob(JOB_REGISTER, TEST_DEVICE, DeviceRemoveGone);
    __FinishJobs();
    CHECK(g_devices.head == NULL && g_bufferCount == 0 && g_registers == 0 && g_unregisters == 0);
    CHECK(__Problems() == 0 && __CountLine("no medium") == 1);
    job = __StartJob(JOB_REMOVE, TEST_DEVICE, DeviceRemoveGone);
    CHECK(job->Result == OS_ENOENT);
    __FinishJobs();

    __ResetTest();
    __AddReadyDisk();
    (void)__StartJob(JOB_REGISTER, TEST_DEVICE, DeviceRemoveGone);
    __FinishJobs();
    CHECK(__CountLine("the driver has this device already") == 1 && g_registers == 1 && g_bufferCount == 2);
    (void)__EndDisk(JOB_REMOVE, DeviceRemoveGone);
    __FinishJobs();
    __CheckGone(JOB_REMOVE, DeviceRemoveGone, 1);
    CHECK(__sanitizer_get_current_allocated_bytes() == allocated);
    puts("MSD removal: a drive without a medium and a device that comes twice passed");
}

// Twelve pulls and plugs. Each new disk has a new device ID, and nothing stays of the old
// ones.
static void
__TestReplug(void)
{
    size_t allocated = __sanitizer_get_current_allocated_bytes();

    for (uuid_t id = TEST_DEVICE; id < TEST_DEVICE + 12; id++) {
        struct Job* job;

        __ResetTest();
        (void)__StartJob(JOB_REGISTER, id, DeviceRemoveGone);
        __FinishJobs();
        job = __StartJob(JOB_READ, id, DeviceRemoveGone);
        __FinishJobs();
        CHECK(job->Result == OS_EOK && job->Sectors == TEST_SECTORS);
        CHECK(__FindDevice(id - 1) == NULL);
        g_gone = g_proof = true;
        job = __StartJob(JOB_REMOVE, id, DeviceRemoveGone);
        __FinishJobs();
        CHECK(job->Result == OS_EOK);
        __CheckGone(JOB_REMOVE, DeviceRemoveGone, 1);
    }
    CHECK(__sanitizer_get_current_allocated_bytes() == allocated);
    puts("MSD removal: twelve pulls and plugs passed");
}

int
main(void)
{
    CHECK(OnLoad() == OS_EOK);
    __TestReasons();
    __TestEndDuringSetup();
    __TestEndDuringRequest(JOB_READ, DISK_WORKS, "a read");
    __TestEndDuringRequest(JOB_WRITE, DISK_WORKS, "a write");
    __TestEndDuringRequest(JOB_FLUSH, DISK_WORKS, "a flush");
    __TestEndDuringRequest(JOB_READ, DISK_STALLS_DATA, "a read that fails with sense data");
    __TestEndDuringRequest(JOB_WRITE, DISK_STALLS_DATA, "a write that fails with sense data");
    __TestEndDuringRequest(JOB_READ, DISK_STALLS_COMMAND, "a read with a recovery of the command stage");
    __TestEndDuringRequest(JOB_READ, DISK_FAILS_DATA, "a read with a recovery of the data stage");
    __TestEndDuringRequest(JOB_READ, DISK_SILENT, "a read with a recovery after its time limit");
    __TestEndDuringRequest(JOB_WRITE, DISK_DEAD, "a write after which the disk is given up");
    __TestTwoRequests();
    __TestOneCommandAtATime();
    __TestLimitsAfterFlush();
    __TestGivenUp();
    __TestGivenUpDuringRegistration();
    __TestRegistrationEndsFirst();
    __TestStatDuringRemoval();
    __TestFiledAnswers();
    __TestNoDisk();
    __TestReplug();
    return 0;
}
