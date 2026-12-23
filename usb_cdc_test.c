// Host test for the USB CDC Ethernet driver (modules/eth/usb-cdc).
//
// The driver's own files are built as they are. Around them stand a fake USB
// host controller driver (the libusb calls the driver makes, replaced with
// --wrap) and a fake of the shared Ethernet code (netadapter.h). The parts
// that only read bytes (descriptors, ECM rules, notifications) are tested on
// their own first. The rest of the file runs adapters through their life:
// creation, a run with frames in both directions, errors on an endpoint, a
// stop that fails, a pulled device and the unload of the module.
//
// Three rules are checked on every call, by the fakes themselves:
//   - The job that runs the event loop never takes the adapter lock.
//   - No request goes to the controller driver while the events lock is held.
//   - A slot is never sent to the controller while its last transfer has no
//     result yet.
//
// The cases are in usb_cdc_cases.inc. usb_cdc_removal_test.c includes this file
// and runs the driver as several jobs.
#include <ctt_driver_service_server.h>
#include <ctt_usbhost_service_client.h>
#include <ddk/bufferpool.h>
#include <ddk/convert.h>
#include <ddk/utils.h>
#include <ds/mstring.h>
#include <os/usched/cond.h>
#include <os/usched/job.h>
#include <os/usched/mutex.h>
#include <os/usched/usched.h>
#include <ioset.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../modules/eth/usb-cdc/usb-cdc.h"

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); fflush(stdout); abort(); } } while (0)

// The pools of the fake session, laid out as netd lays out its own: slots of
// 2048 bytes, frames at the start of a slot.
#define TEST_SLOT_SIZE 2048U
#define TEST_RX_SLOTS  128U
#define TEST_TX_SLOTS  32U
#define TEST_RX_HANDLE 41
#define TEST_TX_HANDLE 42
#define TEST_DEVICE_ID 18
#define TEST_WORKER    7
#define TEST_TRANSFER  77

// Module entry points from main.c. The module runtime declares them.
oserr_t OnLoad(void);
void    OnUnload(void);
oserr_t OnEvent(struct ioset_event* event);
oserr_t OnDeviceRemove(uuid_t deviceId, enum DeviceRemoveReason reason);

gracht_protocol_t ctt_driver_server_protocol;

// ---------------------------------------------------------------------------
// Logging. Lines are kept so a case can look for one, and counted by level.
// ---------------------------------------------------------------------------
static char g_lastLog[512];
static char g_logText[16384];
static int  g_warnings;
static int  g_errors;

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format, ...)
{
    va_list arguments;
    size_t  used = strlen(g_logText);

    va_start(arguments, format);
    vsnprintf(g_lastLog, sizeof(g_lastLog), format, arguments);
    va_end(arguments);
    if (used + strlen(g_lastLog) + 2 < sizeof(g_logText)) {
        strcat(g_logText, g_lastLog);
        strcat(g_logText, "\n");
    }
    if (level == OSSYSLOGLEVEL_WARNING) {
        g_warnings++;
    } else if (level == OSSYSLOGLEVEL_ERROR) {
        g_errors++;
    }
}

static bool
__Logged(
    _In_ const char* text)
{
    return strstr(g_logText, text) != NULL;
}

// ---------------------------------------------------------------------------
// The scheduler. The driver has one mutex of its own, the events lock, and
// one worker job. A wait of the worker returns at once.
// ---------------------------------------------------------------------------
static usched_task_fn g_worker;
static int            g_eventsLockDepth;
static bool           g_onEventLoop;
static int            g_workerWakes;
static int            g_workerWaits;
static unsigned       g_workerPasses;
static int            g_jobSleeps;
static bool           g_failDeadline;
static int            g_poolCleanups;
// The monotonic clock, how often the driver read it, and a clock that fails.
static uint64_t       g_nowUs;
static int            g_clockReads;
static bool           g_failClock;

// Set by the test with jobs. A request that waits for its answer lets another
// job run, a job that finds the adapter lock taken waits for it, and the lock is
// handed to the next job that waits. g_onUnlock returns whether there was one.
static void (*g_onHostWait)(void);
static void (*g_onLockBusy)(void);
static bool (*g_onUnlock)(void);

void usched_mtx_init(struct usched_mtx* mutex, int type) { (void)mutex; (void)type; }
void usched_cnd_init(struct usched_cnd* condition) { (void)condition; }

void
usched_mtx_lock(
    struct usched_mtx* mutex)
{
    (void)mutex;
    CHECK(g_eventsLockDepth == 0);
    g_eventsLockDepth++;
}

void
usched_mtx_unlock(
    struct usched_mtx* mutex)
{
    (void)mutex;
    CHECK(g_eventsLockDepth == 1);
    g_eventsLockDepth--;
}

void
usched_cnd_notify_one(
    struct usched_cnd* condition)
{
    (void)condition;
    CHECK(g_eventsLockDepth == 1);
    g_workerWakes++;
}

int
usched_cnd_timedwait(
    struct usched_cnd*     condition,
    struct usched_mtx*     mutex,
    const struct timespec* until)
{
    (void)condition;
    (void)mutex;
    CHECK(g_eventsLockDepth == 1 && until != NULL && !g_onEventLoop);
    g_workerWaits++;
    return 0;
}

void
usched_cnd_wait(
    struct usched_cnd* condition,
    struct usched_mtx* mutex)
{
    (void)condition;
    (void)mutex;
    CHECK(g_eventsLockDepth == 1 && !g_onEventLoop);
    g_workerWaits++;
}

int
usched_deadline_after_us(
    uint64_t         microseconds,
    struct timespec* until)
{
    // The regular pass of the worker, and the fault of a pulled adapter.
    CHECK(microseconds == 1000000 || microseconds == 5000000);
    if (g_failDeadline) {
        return -1;
    }
    microseconds += g_nowUs;
    until->tv_sec = (time_t)(microseconds / 1000000);
    until->tv_nsec = (long)(microseconds % 1000000) * 1000;
    return 0;
}

int
timespec_get(
    struct timespec* time,
    int              base)
{
    CHECK(base == TIME_MONOTONIC);
    g_clockReads++;
    if (g_failClock) {
        return 0;
    }
    time->tv_sec = (time_t)(g_nowUs / 1000000);
    time->tv_nsec = (long)(g_nowUs % 1000000) * 1000;
    return base;
}

uuid_t
usched_job_queue(
    usched_task_fn entry,
    void*          argument)
{
    (void)argument;
    g_worker = entry;
    return TEST_WORKER;
}

int usched_job_cancel(uuid_t jobID) { CHECK(jobID == TEST_WORKER); return 0; }

int
usched_job_join(
    uuid_t jobID,
    int*   exitCode)
{
    CHECK(jobID == TEST_WORKER);
    *exitCode = 0;
    return 0;
}

bool
usched_is_cancelled(
    const void* cancellationToken)
{
    (void)cancellationToken;
    if (g_workerPasses == 0) {
        return true;
    }
    g_workerPasses--;
    return false;
}

int
usched_job_sleep_us(
    uint64_t microseconds)
{
    CHECK(microseconds == 1000000 && g_eventsLockDepth == 0);
    g_jobSleeps++;
    return 0;
}

int* __errno(void) { static int value; return &value; }
void spinlock_acquire(spinlock_t* lock) { (void)lock; }
void spinlock_release(spinlock_t* lock) { (void)lock; }

// ---------------------------------------------------------------------------
// gracht. The test keeps the event table the driver registers and plays the
// event loop job when it calls a handler from it.
// ---------------------------------------------------------------------------
static const struct ctt_usbhost_client_events* g_usbhostEvents;
static int                                     g_subscriptions;
static bool                                    g_failSubscribe;
static int                                     g_protocolEvents;
static oserr_t                                 g_ioctlStatus;

gracht_client_t* GetGrachtClient(void) { return (gracht_client_t*)0xC1; }

int
gracht_server_register_protocol(
    gracht_server_t*   server,
    gracht_protocol_t* protocol)
{
    CHECK(server == (gracht_server_t*)0x5E && protocol == &ctt_driver_server_protocol);
    return 0;
}

int
ctt_usbhost_client_register(
    gracht_client_t*                        client,
    const struct ctt_usbhost_client_events* events)
{
    CHECK(client == GetGrachtClient());
    g_usbhostEvents = events;
    return 0;
}

int
ctt_usbhost_subscribe(
    gracht_client_t*               client,
    struct gracht_message_context* context)
{
    (void)context;
    CHECK(client == GetGrachtClient() && g_eventsLockDepth == 0);
    if (g_failSubscribe) {
        return -1;
    }
    g_subscriptions++;
    return 0;
}

int
ctt_driver_event_device_protocol_single(
    gracht_server_t*    server,
    const gracht_conn_t client,
    const uuid_t        deviceId,
    const char*         protocolName,
    const uint16_t      protocolId)
{
    CHECK(server == (gracht_server_t*)0x5E && client == 9 && deviceId == TEST_DEVICE_ID);
    CHECK(strcmp(protocolName, "netadapter") == 0 && protocolId == SERVICE_CTT_NETADAPTER_ID);
    g_protocolEvents++;
    return 0;
}

int
ctt_driver_ioctl_response(
    struct gracht_message* message,
    uint8_t*               in,
    uint32_t               in_count,
    oserr_t                result)
{
    (void)message;
    CHECK(in == NULL && in_count == 0);
    g_ioctlStatus = result;
    return 0;
}

// ---------------------------------------------------------------------------
// The shared Ethernet code. One adapter can be registered at a time. The
// test plays the client and calls the driver's operations itself.
// ---------------------------------------------------------------------------
struct EthernetSlot {
    bool     Receive;
    uint32_t Index;
    uint32_t Offset;
    uint32_t Length;
    // What the driver reported for the slot.
    int      Completions;
    oserr_t  Status;
    uint32_t CompletedLength;
};

struct EthernetAdapterState {
    uuid_t DeviceId;
};

static struct {
    int                               LockDepth;
    EthernetDevice_t*                 Device;
    struct EthernetAdapterState       State;
    struct EthernetRegistrationConfig Config;
    uint8_t                           Mac[6];
    oserr_t                           RegisterStatus;
    // The error of the next cleanup when a pool cannot be released.
    oserr_t                           ReleaseStatus;
    // Whether the session has queues, which is when EthernetPoll polls.
    bool                              QueuesPrepared;
    bool                              NoReceivePool;
    int                               Faults;
    oserr_t                           FaultStatus;
    int                               LinkReports;
    struct PhyLink                    Link;
    int                               ReceiveDrops;
    int                               Completions;
    // Completions in the order they came, as slot index plus 1000 for receive.
    uint32_t                          Order[512];
} g_ethernet;

static struct EthernetSlot g_rxSlots[TEST_RX_SLOTS];
static struct EthernetSlot g_txSlots[TEST_TX_SLOTS];
static uint8_t             g_rxMemory[TEST_RX_SLOTS * TEST_SLOT_SIZE];
static uint8_t             g_txMemory[TEST_TX_SLOTS * TEST_SLOT_SIZE];

void
EthernetLock(void)
{
    // The lock rule: answers of the controller driver arrive on the event
    // loop job, so that job must never wait for the adapter lock.
    CHECK(!g_onEventLoop);
    CHECK(g_eventsLockDepth == 0);
    if (g_ethernet.LockDepth != 0 && g_onLockBusy != NULL) {
        g_onLockBusy();
        CHECK(g_ethernet.LockDepth == 1);
        return;
    }
    CHECK(g_ethernet.LockDepth == 0);
    g_ethernet.LockDepth++;
}

void
EthernetUnlock(void)
{
    CHECK(g_ethernet.LockDepth == 1);
    if (g_onUnlock != NULL && g_onUnlock()) {
        return;
    }
    g_ethernet.LockDepth--;
}

gracht_server_t* EthernetServer(void) { return (gracht_server_t*)0x5E; }

EthernetDevice_t*
EthernetFindDevice(
    _In_ uuid_t deviceId)
{
    CHECK(g_ethernet.LockDepth == 1);
    return g_ethernet.Device != NULL && g_ethernet.State.DeviceId == deviceId ? g_ethernet.Device : NULL;
}

oserr_t EthernetServiceInitialize(void) { return OS_EOK; }

oserr_t
EthernetRegister(
    _InOut_ EthernetDevice_t*                        device,
    _In_    uuid_t                                   deviceId,
    _In_    const uint8_t*                           mac,
    _In_    const struct EthernetRegistrationConfig* config)
{
    CHECK(g_ethernet.LockDepth == 1 && g_ethernet.Device == NULL && device->Common == NULL);
    CHECK(device->Operations != NULL && device->Controller != NULL && device->Dma == NULL);
    if (g_ethernet.RegisterStatus != OS_EOK) {
        return g_ethernet.RegisterStatus;
    }
    g_ethernet.Device = device;
    g_ethernet.State.DeviceId = deviceId;
    g_ethernet.Config = *config;
    memcpy(g_ethernet.Mac, mac, 6);
    device->Common = &g_ethernet.State;
    return OS_EOK;
}

void EthernetUnregister(_In_ EthernetDevice_t* device) { (void)device; }

oserr_t
EthernetCleanup(
    _InOut_ EthernetDevice_t* device)
{
    oserr_t status;

    CHECK(g_ethernet.LockDepth == 1);
    if (device->Common == NULL) {
        return OS_EOK;
    }
    if (g_ethernet.QueuesPrepared) {
        status = device->Operations->Stop(device);
        if (status != OS_EOK) {
            return status;
        }
        g_ethernet.QueuesPrepared = false;
    }
    if (g_ethernet.ReleaseStatus != OS_EOK) {
        status = g_ethernet.ReleaseStatus;
        g_ethernet.ReleaseStatus = OS_EOK;
        return status;
    }
    device->Common = NULL;
    g_ethernet.Device = NULL;
    return OS_EOK;
}

oserr_t
EthernetReadConfiguration(
    _InOut_ EthernetDevice_t* device)
{
    CHECK(g_ethernet.LockDepth == 1);
    CHECK(device->Operations->ReadLink(device, &g_ethernet.Link) == OS_EOK);
    g_ethernet.LinkReports++;
    return OS_EOK;
}

void
EthernetPoll(
    _In_ EthernetDevice_t* device)
{
    CHECK(g_ethernet.LockDepth == 1);
    if (!g_ethernet.QueuesPrepared || g_ethernet.Faults != 0) {
        return;
    }
    device->Operations->Poll(device);
}

void
EthernetFault(
    _InOut_ EthernetDevice_t* device,
    _In_    oserr_t           status)
{
    (void)device;
    CHECK(g_ethernet.LockDepth == 1);
    if (g_ethernet.Faults == 0) {
        g_ethernet.FaultStatus = status;
    }
    g_ethernet.Faults++;
}

void*
EthernetPacketBytes(
    _In_ EthernetSlot_t* slot)
{
    return (slot->Receive ? g_rxMemory : g_txMemory) + (size_t)slot->Index * TEST_SLOT_SIZE + slot->Offset;
}

uint32_t EthernetPacketSpace(_In_ const EthernetSlot_t* slot) { return TEST_SLOT_SIZE - slot->Offset; }
uint32_t EthernetPacketLength(_In_ const EthernetSlot_t* slot) { return slot->Length; }
bool     EthernetPacketIsReceive(_In_ const EthernetSlot_t* slot) { return slot->Receive; }

void
EthernetPacketPosition(
    _In_  const EthernetSlot_t* slot,
    _Out_ uint32_t*             slotIndexOut,
    _Out_ uint32_t*             offsetOut)
{
    *slotIndexOut = slot->Index;
    *offsetOut = slot->Offset;
}

oserr_t
EthernetPoolMemory(
    _In_  const EthernetDevice_t*    device,
    _In_  bool                       receive,
    _Out_ struct EthernetPoolMemory* memoryOut)
{
    (void)device;
    *memoryOut = (struct EthernetPoolMemory) { 0 };
    if (receive && g_ethernet.NoReceivePool) {
        return OS_ENOENT;
    }
    *memoryOut = (struct EthernetPoolMemory) {
        .Handle = receive ? TEST_RX_HANDLE : TEST_TX_HANDLE,
        .Offset = 0,
        .SlotSize = TEST_SLOT_SIZE,
        .SlotCount = receive ? TEST_RX_SLOTS : TEST_TX_SLOTS
    };
    return OS_EOK;
}

void
EthernetReportReceiveDrop(
    _InOut_ EthernetDevice_t*        device,
    _In_    enum EthernetReceiveDrop reason)
{
    (void)device;
    CHECK(reason == EthernetReceiveError);
    g_ethernet.ReceiveDrops++;
}

void
EthernetComplete(
    _InOut_ EthernetDevice_t* device,
    _InOut_ EthernetSlot_t*   slot,
    _In_    oserr_t           status,
    _In_    uint32_t          length)
{
    (void)device;
    // Results only reach the client from a poll or a stop, both of which
    // run with the adapter lock held.
    CHECK(g_ethernet.LockDepth == 1 && slot != NULL);
    CHECK(g_ethernet.Completions < (int)(sizeof(g_ethernet.Order) / sizeof(g_ethernet.Order[0])));
    g_ethernet.Order[g_ethernet.Completions++] = slot->Index + (slot->Receive ? 1000 : 0);
    slot->Completions++;
    slot->Status = status;
    slot->CompletedLength = length;
}

// ---------------------------------------------------------------------------
// The USB host controller driver, as the libusb calls the driver makes.
// ---------------------------------------------------------------------------
#define HOST_LOG_MAX 64

// The requests to the device and the controller, in the order they came.
enum HostCall {
    HOST_SET_INTERFACE,
    HOST_PACKET_FILTER,
    HOST_OPEN_IN,
    HOST_OPEN_OUT,
    HOST_FLUSH_IN,
    HOST_FLUSH_OUT,
    HOST_CLOSE_IN,
    HOST_CLOSE_OUT,
    HOST_CLEAR_HALT,
    HOST_ENDPOINT_RESET,
    HOST_QUEUE_PERIODIC,
    HOST_RESET_PERIODIC,
    HOST_DEQUEUE_PERIODIC
};

struct HostPipe {
    bool                        Open;
    uint32_t                    Id;
    uint32_t                    Round;
    uint32_t                    SlotLimit;
    UsbPipeDescription_t        Description;
    usb_device_context_t        Context;
    // Slots with the controller, oldest first, and the request of each.
    bool                        Queued[TEST_RX_SLOTS];
    struct ctt_usb_pipe_request Requests[TEST_RX_SLOTS];
    uint32_t                    Fifo[TEST_RX_SLOTS];
    uint32_t                    FifoCount;
    int                         Messages;
    int                         RequestCount;
    uint32_t                    LastMessage;
    // Answers of the next calls. A status is used once and then cleared.
    oserr_t                     OpenStatus;
    oserr_t                     FlushStatus;
    oserr_t                     CloseStatus;
    oserr_t                     SubmitStatus;
    int                         Opens, Flushes, Closes;
    // A slot whose result arrives while the next flush is under way. The
    // value is the slot index plus one, and 0 for none.
    uint32_t                    ResultDuringFlush;
};

// An event of the periodic transfer. The report, or NULL for none, goes to the
// start of the buffer.
struct HostEvent {
    enum ctt_usb_transfer_status Status;
    const uint8_t*               Report;
    size_t                       ReportLength;
};

static struct {
    struct HostPipe      In;
    struct HostPipe      Out;
    uint32_t             NextPipeId;
    enum HostCall        Calls[HOST_LOG_MAX];
    int                  CallCount;

    // The device: its configuration descriptor and its MAC string.
    const uint8_t*       Configuration;
    uint16_t             ConfigurationLength;
    uint8_t              ConfigurationIndex;
    enum USBTransferCode ConfigurationCode;
    const char*          MacText;
    uint8_t              MacIndex;
    enum USBTransferCode MacCode;

    int                  SetInterfaces;
    uint8_t              Interface;
    uint8_t              Setting;
    enum USBTransferCode SetInterfaceCode;
    int                  PacketFilters;
    uint16_t             FilterValue;
    uint16_t             FilterIndex;
    enum USBTransferCode FilterCode;
    int                  ClearHalts;
    uint16_t             HaltEndpoint;
    enum USBTransferCode ClearHaltCode;
    int                  EndpointResets;
    uint8_t              ResetEndpoint;
    oserr_t              EndpointResetStatus;

    // The periodic transfer of the interrupt endpoint and its buffer.
    int                  PeriodicQueues, PeriodicResets, PeriodicDequeues;
    USBTransfer_t        Periodic;
    oserr_t              PeriodicStatus;
    oserr_t              PeriodicResetStatus;
    oserr_t              DequeueStatus;
    // A report the adapter sends before the answer to the queue request.
    const uint8_t*       EarlyReport;
    size_t               EarlyReportLength;
    // Events that arrive before the answer to the next endpoint reset and to
    // the next restart of the periodic transfer. NULL for none.
    const struct HostEvent* DuringEndpointReset;
    const struct HostEvent* DuringPeriodicReset;
    uint8_t*             Buffer;
    size_t               BufferLength;
    int                  BufferFrees;
    bool                 FailBuffer;
} g_host;

// Checks that hold for every request to the controller driver.
static void
__HostRequest(
    _In_ enum HostCall call,
    _In_ bool          waits)
{
    CHECK(g_eventsLockDepth == 0);
    // A request that waits for its answer cannot be made on the event loop
    // job, which is the job that delivers the answer.
    CHECK(!waits || !g_onEventLoop);
    CHECK(g_host.CallCount < HOST_LOG_MAX);
    g_host.Calls[g_host.CallCount++] = call;
    if (waits && g_onHostWait != NULL) {
        g_onHostWait();
    }
}

// Uses a status that was set for the next call, and clears it.
static oserr_t
__TakeStatus(
    _In_ oserr_t* status)
{
    oserr_t value = *status;

    *status = OS_EOK;
    return value;
}

// Delivers an event that was set for the next call, and clears it.
static void
__TakeEvent(
    _In_ const struct HostEvent** event)
{
    const struct HostEvent* value = *event;

    *event = NULL;
    if (value == NULL) {
        return;
    }
    if (value->Report != NULL) {
        memcpy(g_host.Buffer, value->Report, value->ReportLength);
    }
    g_onEventLoop = true;
    g_usbhostEvents->transfer_status(GetGrachtClient(), NULL, TEST_TRANSFER, value->Status, 0);
    g_onEventLoop = false;
}

oserr_t __wrap_UsbInitialize(void) { return OS_EOK; }
void __wrap_UsbCleanup(void) { g_poolCleanups++; }
BufferPool_t* __wrap_UsbRetrievePool(void) { return (BufferPool_t*)0xB0; }

oserr_t
BufferPoolAllocate(
    _In_  BufferPool_t* pool,
    _In_  size_t        length,
    _Out_ void**        addressOut)
{
    CHECK(pool == (BufferPool_t*)0xB0 && g_host.Buffer == NULL);
    if (g_host.FailBuffer) {
        return OS_EOOM;
    }
    g_host.Buffer = malloc(length);
    CHECK(g_host.Buffer != NULL);
    memset(g_host.Buffer, 0xEE, length);
    g_host.BufferLength = length;
    *addressOut = g_host.Buffer;
    return OS_EOK;
}

oserr_t
BufferPoolFree(
    _In_ BufferPool_t* pool,
    _In_ void*         address)
{
    CHECK(pool == (BufferPool_t*)0xB0 && address == g_host.Buffer && address != NULL);
    free(g_host.Buffer);
    g_host.Buffer = NULL;
    g_host.BufferFrees++;
    return OS_EOK;
}

uuid_t BufferPoolHandle(_In_ BufferPool_t* pool) { (void)pool; return 55; }
size_t BufferPoolOffset(_In_ BufferPool_t* pool, _In_ void* address) { (void)pool; (void)address; return 256; }

oserr_t
__wrap_UsbTransferQueuePeriodic(
    _In_  usb_device_context_t* deviceContext,
    _In_  USBTransfer_t*        transfer,
    _Out_ uuid_t*               transferIdOut)
{
    oserr_t status;
    (void)deviceContext;

    __HostRequest(HOST_QUEUE_PERIODIC, true);
    // The driver must have subscribed before, or no report could reach it.
    CHECK(g_subscriptions != 0);
    *transferIdOut = UUID_INVALID;
    status = __TakeStatus(&g_host.PeriodicStatus);
    if (status != OS_EOK) {
        return status;
    }

    g_host.PeriodicQueues++;
    g_host.Periodic = *transfer;
    if (g_host.EarlyReport != NULL) {
        // The adapter answered the first poll before this call returns. Its
        // event names a transfer the driver does not know yet.
        memcpy(g_host.Buffer, g_host.EarlyReport, g_host.EarlyReportLength);
        g_onEventLoop = true;
        g_usbhostEvents->transfer_status(GetGrachtClient(), NULL, TEST_TRANSFER, CTT_USB_TRANSFER_STATUS_SUCCESS, 0);
        g_onEventLoop = false;
    }
    *transferIdOut = TEST_TRANSFER;
    return OS_EOK;
}

oserr_t
__wrap_UsbTransferResetPeriodic(
    _In_ usb_device_context_t* deviceContext,
    _In_ uuid_t                transferId)
{
    (void)deviceContext;
    __HostRequest(HOST_RESET_PERIODIC, true);
    CHECK(transferId == TEST_TRANSFER);
    g_host.PeriodicResets++;
    __TakeEvent(&g_host.DuringPeriodicReset);
    return __TakeStatus(&g_host.PeriodicResetStatus);
}

oserr_t
__wrap_UsbTransferDequeuePeriodic(
    _In_ usb_device_context_t* deviceContext,
    _In_ uuid_t                transferId)
{
    (void)deviceContext;
    __HostRequest(HOST_DEQUEUE_PERIODIC, true);
    CHECK(transferId == TEST_TRANSFER);
    g_host.PeriodicDequeues++;
    return __TakeStatus(&g_host.DequeueStatus);
}

static struct HostPipe*
__HostPipe(
    _In_ const UsbPipe_t* pipe)
{
    if (g_host.In.Open && g_host.In.Id == pipe->ID) {
        return &g_host.In;
    }
    if (g_host.Out.Open && g_host.Out.Id == pipe->ID) {
        return &g_host.Out;
    }
    return NULL;
}

oserr_t
__wrap_UsbPipeOpen(
    _In_  usb_device_context_t*       deviceContext,
    _In_  const UsbPipeDescription_t* description,
    _Out_ UsbPipe_t*                  pipeOut)
{
    bool             isIn = (description->EndpointAddress & USB_ENDPOINT_ADDRESS_IN) != 0;
    struct HostPipe* pipe = isIn ? &g_host.In : &g_host.Out;
    oserr_t          status;

    __HostRequest(isIn ? HOST_OPEN_IN : HOST_OPEN_OUT, true);
    *pipeOut = (UsbPipe_t) { 0 };
    CHECK(!pipe->Open);
    pipe->Opens++;
    status = __TakeStatus(&pipe->OpenStatus);
    if (status != OS_EOK) {
        return status;
    }

    pipe->Open = true;
    pipe->Id = g_host.NextPipeId++;
    pipe->Round = 0;
    pipe->Description = *description;
    pipe->Context = *deviceContext;
    pipe->FifoCount = 0;
    memset(pipe->Queued, 0, sizeof(pipe->Queued));
    *pipeOut = (UsbPipe_t) {
        .ControllerDriverId = deviceContext->controller_driver_id,
        .ControllerDeviceId = deviceContext->controller_device_id,
        .ID = pipe->Id,
        .SlotLimit = pipe->SlotLimit
    };
    return OS_EOK;
}

oserr_t
__wrap_UsbPipeSubmit(
    _In_ const UsbPipe_t*                   pipe,
    _In_ const struct ctt_usb_pipe_request* requests,
    _In_ uint32_t                           count)
{
    struct HostPipe* host = __HostPipe(pipe);
    oserr_t          status;

    // The message has no answer, so it may come from any job.
    CHECK(g_eventsLockDepth == 0);
    CHECK(host != NULL && count >= 1 && count <= USB_PIPE_REQUESTS_MAX);
    status = __TakeStatus(&host->SubmitStatus);
    if (status != OS_EOK) {
        return status;
    }

    host->Messages++;
    host->LastMessage = count;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t slot = requests[i].slot;

        CHECK(slot < host->Description.SlotCount);
        // A slot must not be named again before its result has arrived.
        CHECK(!host->Queued[slot]);
        CHECK(requests[i].length != 0 && requests[i].offset + requests[i].length <= TEST_SLOT_SIZE);
        host->Queued[slot] = true;
        host->Requests[slot] = requests[i];
        host->Fifo[host->FifoCount++] = slot;
        host->RequestCount++;
    }
    CHECK(host->FifoCount <= host->SlotLimit);
    return OS_EOK;
}

oserr_t
__wrap_UsbPipeFlush(
    _In_  const UsbPipe_t* pipe,
    _Out_ uint32_t*        roundOut)
{
    struct HostPipe* host = __HostPipe(pipe);
    oserr_t          status;

    *roundOut = 0;
    if (host == NULL) {
        // The call was made for a pipe the controller driver no longer has.
        __HostRequest(pipe->ID == g_host.In.Id ? HOST_FLUSH_IN : HOST_FLUSH_OUT, true);
        return OS_ENOENT;
    }
    __HostRequest(host == &g_host.In ? HOST_FLUSH_IN : HOST_FLUSH_OUT, true);
    host->Flushes++;
    status = __TakeStatus(&host->FlushStatus);
    if (status != OS_EOK) {
        return status;
    }

    if (host->ResultDuringFlush != 0) {
        // The transfer of this slot ended just before the controller was
        // stopped. Its result carries the round the flush is about to end,
        // and reaches the driver before the answer to the flush does.
        const struct ctt_usb_pipe_result result = {
            .slot = host->ResultDuringFlush - 1, .status = OS_EOK, .length = 100
        };

        host->ResultDuringFlush = 0;
        g_onEventLoop = true;
        g_usbhostEvents->pipe_results(GetGrachtClient(), NULL, host->Id, host->Round, &result, 1);
        g_onEventLoop = false;
    }

    // Every slot comes back without a result, and the next round starts.
    memset(host->Queued, 0, sizeof(host->Queued));
    host->FifoCount = 0;
    host->Round++;
    *roundOut = host->Round;
    return OS_EOK;
}

oserr_t
__wrap_UsbPipeClose(
    _In_ const UsbPipe_t* pipe)
{
    struct HostPipe* host = __HostPipe(pipe);
    oserr_t          status;

    if (host == NULL) {
        __HostRequest(pipe->ID == g_host.In.Id ? HOST_CLOSE_IN : HOST_CLOSE_OUT, true);
        return OS_ENOENT;
    }
    __HostRequest(host == &g_host.In ? HOST_CLOSE_IN : HOST_CLOSE_OUT, true);
    host->Closes++;
    status = __TakeStatus(&host->CloseStatus);
    if (status != OS_EOK) {
        return status;
    }
    // A close while a slot is queued is refused by the controller driver.
    CHECK(host->FifoCount == 0);
    host->Open = false;
    return OS_EOK;
}

oserr_t
__wrap_UsbEndpointReset(
    _In_ usb_device_context_t* deviceContext,
    _In_ uint8_t               endpointAddress)
{
    (void)deviceContext;
    __HostRequest(HOST_ENDPOINT_RESET, true);
    g_host.EndpointResets++;
    g_host.ResetEndpoint = endpointAddress;
    __TakeEvent(&g_host.DuringEndpointReset);
    return __TakeStatus(&g_host.EndpointResetStatus);
}

// Uses a transfer code that was set for the next call. The value 0
// (USBTRANSFERCODE_INVALID) stands for "not set" and gives success.
static enum USBTransferCode
__TakeCode(
    _In_ enum USBTransferCode* code)
{
    enum USBTransferCode value = *code == USBTRANSFERCODE_INVALID ? USBTRANSFERCODE_SUCCESS : *code;

    *code = USBTRANSFERCODE_INVALID;
    return value;
}

enum USBTransferCode
__wrap_UsbExecutePacket(
    _In_ usb_device_context_t* deviceContext,
    _In_ uint8_t               direction,
    _In_ uint8_t               type,
    _In_ uint8_t               valueLow,
    _In_ uint8_t               valueHigh,
    _In_ uint16_t              index,
    _In_ uint16_t              length,
    _In_ void*                 buffer)
{
    (void)deviceContext;
    __HostRequest(HOST_PACKET_FILTER, true);
    // The only request the driver builds itself is the packet filter: to
    // the interface, of the class, host to device, without data.
    CHECK(direction == 0x21 && type == 0x43 && length == 0 && buffer == NULL);
    g_host.PacketFilters++;
    g_host.FilterValue = (uint16_t)(valueLow | ((uint16_t)valueHigh << 8));
    g_host.FilterIndex = index;
    return __TakeCode(&g_host.FilterCode);
}

enum USBTransferCode
__wrap_UsbGetConfigDescriptorBytes(
    _In_  usb_device_context_t* deviceContext,
    _In_  uint8_t               configurationIndex,
    _Out_ uint8_t**             bytesOut,
    _Out_ uint16_t*             lengthOut)
{
    enum USBTransferCode code;
    (void)deviceContext;

    CHECK(g_eventsLockDepth == 0 && !g_onEventLoop);
    if (g_onHostWait != NULL) {
        g_onHostWait();
    }
    code = __TakeCode(&g_host.ConfigurationCode);
    *bytesOut = NULL;
    *lengthOut = 0;
    g_host.ConfigurationIndex = configurationIndex;
    if (code != USBTRANSFERCODE_SUCCESS) {
        return code;
    }
    *bytesOut = malloc(g_host.ConfigurationLength);
    CHECK(*bytesOut != NULL);
    memcpy(*bytesOut, g_host.Configuration, g_host.ConfigurationLength);
    *lengthOut = g_host.ConfigurationLength;
    return USBTRANSFERCODE_SUCCESS;
}

enum USBTransferCode
__wrap_UsbSetInterface(
    _In_ usb_device_context_t* deviceContext,
    _In_ uint8_t               interfaceNumber,
    _In_ uint8_t               alternateSetting)
{
    (void)deviceContext;
    __HostRequest(HOST_SET_INTERFACE, true);
    g_host.SetInterfaces++;
    g_host.Interface = interfaceNumber;
    g_host.Setting = alternateSetting;
    return __TakeCode(&g_host.SetInterfaceCode);
}

// A string of the device is handed out as plain text. The driver only turns
// it into UTF-8 and frees it.
enum USBTransferCode
__wrap_UsbGetStringDescriptor(
    _In_  usb_device_context_t* deviceContext,
    _In_  size_t                languageId,
    _In_  size_t                stringIndex,
    _Out_ mstring_t**           stringOut)
{
    enum USBTransferCode code;
    (void)deviceContext;

    CHECK(g_eventsLockDepth == 0 && !g_onEventLoop && languageId == USB_LANGUAGE_ENGLISH);
    if (g_onHostWait != NULL) {
        g_onHostWait();
    }
    code = __TakeCode(&g_host.MacCode);
    *stringOut = NULL;
    g_host.MacIndex = (uint8_t)stringIndex;
    if (code != USBTRANSFERCODE_SUCCESS) {
        return code;
    }
    *stringOut = (mstring_t*)strdup(g_host.MacText);
    CHECK(*stringOut != NULL);
    return USBTRANSFERCODE_SUCCESS;
}

char* mstr_u8(mstring_t* string) { return strdup((const char*)string); }
void  mstr_delete(mstring_t* string) { free(string); }

enum USBTransferCode
__wrap_UsbClearFeature(
    _In_ usb_device_context_t* deviceContext,
    _In_ uint8_t               Target,
    _In_ uint16_t              Index,
    _In_ uint16_t              Feature)
{
    (void)deviceContext;
    __HostRequest(HOST_CLEAR_HALT, true);
    CHECK(Target == USBPACKET_DIRECTION_ENDPOINT && Feature == USB_FEATURE_HALT);
    g_host.ClearHalts++;
    g_host.HaltEndpoint = Index;
    return __TakeCode(&g_host.ClearHaltCode);
}

#include "usb_cdc_cases.inc"

#ifndef USB_CDC_REMOVAL_TEST
int
main(void)
{
    __TestDescriptors();
    __TestMacAddress();
    __TestEcmRules();
    __TestNotifications();
    __TestCreate();
    __TestRun();
    __TestResults();
    __TestEndpointErrors();
    __TestStop();
    __TestPulled();
    __TestPullFoundByRequest();
    __TestGoneFault();
    __TestRemoved();
    __TestLink();
    __TestModule();
    puts("USB CDC tests passed");
    return 0;
}
#endif
