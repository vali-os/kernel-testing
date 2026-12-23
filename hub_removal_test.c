// The life of a hub in the USB hub driver: production main.c, hub.c, functions.c,
// events.c and port-status.c against a model of a hub. Each request of deviced runs
// as a job. A job gives the processor away when the driver waits for the USB
// controller, for usbd, for a sleep or for another job, as on the one execution
// unit of a driver.
//
// From the moment a hub is marked as leaving, the model checks that no request for
// it is started. A request that runs already fails, as the detach has ended it, or
// still succeeds, as its answer can be under way. The test asks for the removal in
// each wait of the setup and of the port work.
#define __need_minmax
#include <threads.h>
static int __TestSleep(const struct timespec*, struct timespec*);
#define thrd_sleep __TestSleep
#include "../modules/serial/usb/hub/port-status.c"
#include "../modules/serial/usb/hub/functions.c"
#include "../modules/serial/usb/hub/hub.c"
#include "../modules/serial/usb/hub/events.c"
#include "../modules/serial/usb/hub/main.c"
#undef thrd_sleep
#include <stdarg.h>
#include <stdio.h>
#include <ucontext.h>

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

// From the address sanitizer: the bytes that are allocated now.
size_t __sanitizer_get_current_allocated_bytes(void);

#define TEST_HUB        70
#define TEST_DRIVER     73
#define TEST_PORTS      4
#define TEST_TRANSFER   500 // The transfer of hub N has the ID 500 + N.
#define TEST_STACK_SIZE (256 * 1024)
#define TEST_JOBS       6

enum JobState {
    JOB_UNUSED,
    JOB_READY,
    JOB_FOR_ANSWER, // waits for the USB controller, or sleeps
    JOB_FOR_USBD,   // waits for the answer to register_hub
    JOB_FOR_SEND,   // waits until a message fits into the queue of its receiver
    JOB_FOR_LOCK,   // waits for g_lock
    JOB_FOR_CHANGE, // waits for g_changed
    JOB_FOR_JOB,    // waits for the end of another job
    JOB_ENDED
};

enum JobKind {
    JOB_REGISTER,
    JOB_REMOVE,
    JOB_UNLOAD,
    JOB_PORT_CALL, // a port call of usbd
    JOB_QUEUED // a job that the driver queued
};

enum PortCall {
    PORT_CALL_QUERY,
    PORT_CALL_RESET,
    PORT_CALL_DISABLE,
    PORT_CALL_COUNT
};

struct Job {
    ucontext_t              Context;
    void*                   Stack;
    enum JobState           State;
    enum JobKind            Kind;
    uuid_t                  DeviceId;
    enum DeviceRemoveReason Reason;
    enum PortCall           Call;
    usched_task_fn          Entry;
    void*                   Argument;
    struct Job*             Joins;
    oserr_t                 Result;
};

static ucontext_t   g_scheduler;
static struct Job   g_jobs[TEST_JOBS];
static struct Job*  g_current;
static int          g_locked;
static struct Job*  g_lockHolder;

// The model of the hub. Every port reads the same.
static enum USBSpeed        g_speed;
static uint16_t             g_portStatus;
static uint16_t             g_portChange;
static uint16_t             g_hubStatus;
static uint16_t             g_hubChange;
static uint16_t             g_characteristics;
static uint16_t             g_resetStatus; // Status of a port after a reset.
static bool                 g_linkComesBack; // The link is up again when the port error is reported.
static oserr_t              g_registerResult;
static oserr_t              g_queueResult;
static oserr_t              g_dequeueResult;
static bool                 g_sendsYield;
static bool                 g_lateAnswersGood; // A request that runs when the hub leaves succeeds.

static unsigned int g_waits;
static unsigned int g_requests;
static unsigned int g_registers;
static unsigned int g_unregisters;
static unsigned int g_subscribes;
static unsigned int g_unsubscribes;
static unsigned int g_dequeues;
static unsigned int g_cleanups;
static unsigned int g_events;
static unsigned int g_portErrors;
static bool         g_transferStarted;

// The answers of the port calls.
static unsigned int g_answers;
static oserr_t      g_answerStatus;

static uint8_t      g_buffers[4][0x100];
static bool         g_bufferUsed[4];
static bool         g_poolFreed;

static char         g_lines[64][256];
static int          g_levels[64];
static unsigned int g_lineCount;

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
    CHECK(g_lineCount < 64);
    va_start(arguments, format);
    vsnprintf(g_lines[g_lineCount], sizeof(g_lines[0]), format, arguments);
    va_end(arguments);
    g_levels[g_lineCount++] = (int)level;
}

static unsigned int
__CountLine(
    _In_ const char* text)
{
    unsigned int count = 0;

    for (unsigned int i = 0; i < g_lineCount; i++) {
        count += strstr(g_lines[i], text) != NULL ? 1 : 0;
    }
    return count;
}

static unsigned int
__CountProblems(void)
{
    unsigned int count = 0;

    for (unsigned int i = 0; i < g_lineCount; i++) {
        count += g_levels[i] == OSSYSLOGLEVEL_WARNING || g_levels[i] == OSSYSLOGLEVEL_ERROR ? 1 : 0;
    }
    return count;
}

// ---------------------------------------------------------------------------
// The jobs.
// ---------------------------------------------------------------------------
void spinlock_acquire(spinlock_t* lock) { (void)lock; }
void spinlock_release(spinlock_t* lock) { (void)lock; }
void usched_mtx_init(struct usched_mtx* mutex, int type) { (void)mutex; (void)type; }
void usched_cnd_init(struct usched_cnd* condition) { (void)condition; }

static void
__SwitchJob(
    _In_ enum JobState state)
{
    CHECK(g_current != NULL);
    g_current->State = state;
    CHECK(swapcontext(&g_current->Context, &g_scheduler) == 0);
}

static void
__Wake(
    _In_ enum JobState state)
{
    for (int i = 0; i < TEST_JOBS; i++) {
        if (g_jobs[i].State == state) {
            g_jobs[i].State = JOB_READY;
        }
    }
}

// The job that runs the event loop has no context here (g_current is NULL). It must
// never take the lock.
void
usched_mtx_lock(struct usched_mtx* mutex)
{
    CHECK(mutex == &g_lock && g_current != NULL);
    while (g_locked) {
        __SwitchJob(JOB_FOR_LOCK);
    }
    g_locked = 1;
    g_lockHolder = g_current;
}

void
usched_mtx_unlock(struct usched_mtx* mutex)
{
    CHECK(mutex == &g_lock && g_locked && g_lockHolder == g_current);
    g_locked = 0;
    g_lockHolder = NULL;
    __Wake(JOB_FOR_LOCK);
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
    __Wake(JOB_FOR_CHANGE);
}

static struct Job*
__NewJob(
    _In_ enum JobKind            kind,
    _In_ uuid_t                  deviceId,
    _In_ enum DeviceRemoveReason reason);

uuid_t
usched_job_queue(usched_task_fn entry, void* argument)
{
    struct Job* job = __NewJob(JOB_QUEUED, UUID_INVALID, DeviceRemoveGone);

    job->Entry = entry;
    job->Argument = argument;
    return (uuid_t)(job - &g_jobs[0]) + 1;
}

int
usched_job_join(uuid_t jobId, int* exitCode)
{
    struct Job* job = &g_jobs[jobId - 1];

    CHECK(jobId >= 1 && jobId <= TEST_JOBS && job != g_current && !g_locked);
    while (job->State != JOB_ENDED) {
        g_current->Joins = job;
        __SwitchJob(JOB_FOR_JOB);
    }
    *exitCode = 0;
    return 0;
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
            device.content.usb.identification.product = "test hub";
            device.content.usb.identification.manufacturer = "test";
            device.content.usb.controller_driver_id = TEST_DRIVER;
            device.content.usb.speed = (uint8_t)g_speed;
            ctt_driver_register_device_invocation(NULL, &device);
            break;
        case JOB_REMOVE:
            g_current->Result = OnDeviceRemove(g_current->DeviceId, g_current->Reason);
            break;
        case JOB_UNLOAD:
            OnUnload();
            break;
        case JOB_PORT_CALL:
            if (g_current->Call == PORT_CALL_QUERY) {
                ctt_usbhub_query_port_invocation(NULL, g_current->DeviceId, 1);
            } else if (g_current->Call == PORT_CALL_RESET) {
                ctt_usbhub_reset_port_invocation(NULL, g_current->DeviceId, 1);
            } else {
                ctt_usbhub_disable_port_invocation(NULL, g_current->DeviceId, 1);
            }
            break;
        case JOB_QUEUED:
            g_current->Entry(g_current->Argument, NULL);
            break;
    }
    CHECK(g_lockHolder != g_current);
    __SwitchJob(JOB_ENDED);
}

// Lets a job run until it waits or ends.
static void
__Resume(
    _In_ struct Job* job)
{
    g_current = job;
    CHECK(swapcontext(&g_scheduler, &job->Context) == 0);
    g_current = NULL;
}

static struct Job*
__NewJob(
    _In_ enum JobKind            kind,
    _In_ uuid_t                  deviceId,
    _In_ enum DeviceRemoveReason reason)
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
    return job;
}

// Lets every job that is ready run, until none is. The jobs run in turn.
static void
__RunReadyJobs(void)
{
    bool ran = true;

    while (ran) {
        ran = false;
        for (int i = 0; i < TEST_JOBS; i++) {
            struct Job* job = &g_jobs[i];

            if (job->State == JOB_FOR_JOB && job->Joins->State == JOB_ENDED) {
                job->State = JOB_READY;
            }
            if (job->State == JOB_READY) {
                __Resume(job);
                ran = true;
            }
        }
    }
}

static struct Job*
__StartJob(
    _In_ enum JobKind            kind,
    _In_ uuid_t                  deviceId,
    _In_ enum DeviceRemoveReason reason)
{
    struct Job* job = __NewJob(kind, deviceId, reason);

    __RunReadyJobs();
    return job;
}

static bool
__IsWaiting(
    _In_ enum JobState state)
{
    for (int i = 0; i < TEST_JOBS; i++) {
        if (g_jobs[i].State == state) {
            return true;
        }
    }
    return false;
}

// Answers the waits for the controller and the sends. The answer of usbd to
// register_hub only comes with answerUsbd.
static void
__AnswerJobs(
    _In_ bool answerUsbd)
{
    unsigned int turns = 0;

    __RunReadyJobs();
    while (__IsWaiting(JOB_FOR_ANSWER) || __IsWaiting(JOB_FOR_SEND) ||
           (answerUsbd && __IsWaiting(JOB_FOR_USBD))) {
        CHECK(turns++ < 200);
        __Wake(JOB_FOR_ANSWER);
        __Wake(JOB_FOR_SEND);
        if (answerUsbd) {
            __Wake(JOB_FOR_USBD);
        }
        __RunReadyJobs();
    }
}

// Runs every job to its end and frees it.
static void
__FinishJobs(void)
{
    __AnswerJobs(true);
    for (int i = 0; i < TEST_JOBS; i++) {
        CHECK(g_jobs[i].State == JOB_ENDED || g_jobs[i].State == JOB_UNUSED);
        free(g_jobs[i].Stack);
        memset(&g_jobs[i], 0, sizeof(g_jobs[i]));
    }
}

// ---------------------------------------------------------------------------
// The model of the USB controller, of usbd and of libusb.
// ---------------------------------------------------------------------------

// The hub that a request names.
static HubDevice_t*
__HubOf(
    _In_ usb_device_context_t* context)
{
    foreach(element, &g_devices) {
        HubDevice_t* hub = element->value;
        if (&hub->Base->DeviceContext == context) {
            return hub;
        }
    }
    CHECK(!"a request names a hub that is not on the list");
    return NULL;
}

// A request to a hub. None may start once the hub is leaving. Returns whether it
// succeeded.
static bool
__Request(
    _In_ usb_device_context_t* context)
{
    HubDevice_t* hub = __HubOf(context);

    CHECK(hub->RunState != HUB_DEVICE_LEAVING && !g_locked);
    g_requests++;
    g_waits++;
    __SwitchJob(JOB_FOR_ANSWER);
    return g_lateAnswersGood || __HubOf(context)->RunState != HUB_DEVICE_LEAVING;
}

static void
__Send(void)
{
    if (g_sendsYield && g_current != NULL) {
        g_waits++;
        __SwitchJob(JOB_FOR_SEND);
    }
}

static int
__TestSleep(
    _In_  const struct timespec* duration,
    _Out_ struct timespec*       remaining)
{
    (void)duration; (void)remaining;
    CHECK(!g_locked);
    g_waits++;
    __SwitchJob(JOB_FOR_ANSWER);
    return 0;
}

enum USBTransferCode
UsbGetActiveConfigDescriptor(
    _In_ usb_device_context_t*       deviceContext,
    _In_ usb_device_configuration_t* configuration)
{
    static usb_endpoint_descriptor_t endpoint = { .Address = 0x81, .Attributes = USB_ENDPOINT_INTERRUPT };
    static usb_device_interface_setting_t setting;
    static usb_device_interface_t         interface;

    if (!__Request(deviceContext)) {
        return USBTRANSFERCODE_INVALID;
    }
    memset(configuration, 0, sizeof(*configuration));
    setting.base.Class = USB_CLASS_HUB;
    setting.base.NumEndpoints = 1;
    setting.endpoints = &endpoint;
    interface.settings = &setting;
    interface.settings_count = 1;
    configuration->base.NumInterfaces = 1;
    configuration->interfaces = &interface;
    return USBTRANSFERCODE_SUCCESS;
}

void UsbFreeConfigDescriptor(usb_device_configuration_t* configuration) { (void)configuration; }

enum USBTransferCode
UsbExecutePacket(
    _In_ usb_device_context_t* context,
    _In_ uint8_t               direction,
    _In_ uint8_t               type,
    _In_ uint8_t               valueLow,
    _In_ uint8_t               valueHigh,
    _In_ uint16_t              index,
    _In_ uint16_t              length,
    _In_ void*                 buffer)
{
    bool isPort = (direction & USBPACKET_DIRECTION_OTHER) == USBPACKET_DIRECTION_OTHER;

    (void)valueHigh; (void)index;
    if (!__Request(context)) {
        return USBTRANSFERCODE_INVALID;
    }

    if (type == USBPACKET_TYPE_GET_DESC) {
        // Bytes 3 and 4 are the characteristics in both layouts.
        memset(buffer, 0, length);
        ((uint8_t*)buffer)[2] = TEST_PORTS;
        ((uint8_t*)buffer)[3] = (uint8_t)g_characteristics;
    } else if (type == USBPACKET_TYPE_GET_STATUS) {
        uint16_t* words = buffer;
        words[0] = isPort ? g_portStatus : g_hubStatus;
        words[1] = isPort ? g_portChange : g_hubChange;
    } else {
        CHECK(type == USBPACKET_TYPE_CLR_FEATURE);
        (void)valueLow;
    }
    return USBTRANSFERCODE_SUCCESS;
}

enum USBTransferCode
UsbSetFeature(
    _In_ usb_device_context_t* context,
    _In_ uint8_t               target,
    _In_ uint16_t              index,
    _In_ uint16_t              feature)
{
    (void)target; (void)index;
    if (!__Request(context)) {
        return USBTRANSFERCODE_INVALID;
    }
    if (feature == HUB_FEATURE_PORT_RESET || feature == HUB_FEATURE_BH_PORT_RESET) {
        g_portStatus = g_resetStatus;
    }
    return USBTRANSFERCODE_SUCCESS;
}

enum USBTransferCode
UsbClearFeature(
    _In_ usb_device_context_t* context,
    _In_ uint8_t               target,
    _In_ uint16_t              index,
    _In_ uint16_t              feature)
{
    (void)target; (void)index; (void)feature;
    return __Request(context) ? USBTRANSFERCODE_SUCCESS : USBTRANSFERCODE_INVALID;
}

oserr_t
UsbEndpointReset(
    _In_ usb_device_context_t* context,
    _In_ uint8_t               endpoint)
{
    CHECK(endpoint == 1);
    return __Request(context) ? OS_EOK : OS_ENOENT;
}

void
UsbTransferInitialize(
    USBTransfer_t* transfer, usb_device_context_t* device, usb_endpoint_descriptor_t* endpoint,
    enum USBTransferType type, enum USBTransferDirection direction, unsigned int flags,
    uuid_t dataBufferHandle, size_t dataBufferOffset, size_t dataLength)
{
    CHECK(endpoint != NULL && type == USBTRANSFER_TYPE_INTERRUPT && dataLength == 0x100);
}

oserr_t
UsbTransferQueuePeriodic(
    _In_  usb_device_context_t* context,
    _In_  USBTransfer_t*        transfer,
    _Out_ uuid_t*               transferId)
{
    HubDevice_t* hub = __HubOf(context);
    bool         answered;

    // The results come as events, so the driver must have subscribed.
    (void)transfer;
    CHECK(hub->Subscription == TEST_DRIVER && hub->Buffer != NULL);
    answered = __Request(context);
    if (g_queueResult == OS_EOK && answered) {
        *transferId = TEST_TRANSFER + hub->Base->Base.Id;
        g_transferStarted = true;
    }
    return answered ? g_queueResult : OS_ENOENT;
}

oserr_t
UsbTransferResetPeriodic(
    _In_ usb_device_context_t* context,
    _In_ uuid_t                transferId)
{
    (void)transferId;
    return __Request(context) ? OS_EOK : OS_ENOENT;
}

// The only request that a hub that leaves gets, and only when it is still there.
oserr_t
UsbTransferDequeuePeriodic(
    _In_ usb_device_context_t* context,
    _In_ uuid_t                transferId)
{
    HubDevice_t* hub = __HubOf(context);

    CHECK(hub->RunState == HUB_DEVICE_LEAVING && transferId == TEST_TRANSFER + hub->Base->Base.Id);
    CHECK(hub->Buffer != NULL && !g_locked);
    g_dequeues++;
    __SwitchJob(JOB_FOR_ANSWER);
    return g_dequeueResult;
}

oserr_t
UsbHubRegister(
    _In_ UsbDevice_t* usbDevice,
    _In_ int          portCount,
    _In_ uint16_t     characteristics)
{
    HubDevice_t* hub = __HubOf(&usbDevice->DeviceContext);

    (void)characteristics;
    // A removal does not wait for this step, so the hub may hold nothing yet.
    CHECK(hub->RunState == HUB_DEVICE_REGISTERING && hub->Buffer == NULL && hub->Subscription == UUID_INVALID);
    CHECK(portCount == TEST_PORTS && !g_locked);
    g_registers++;
    __SwitchJob(JOB_FOR_USBD);
    return g_registerResult;
}

oserr_t
UsbHubUnregister(
    _In_ uuid_t deviceId)
{
    CHECK(deviceId >= TEST_HUB && !g_locked);
    g_unregisters++;
    __Send();
    return OS_EOK;
}

oserr_t
UsbEventPort(
    _In_ uuid_t  deviceId,
    _In_ uint8_t portAddress)
{
    CHECK(__FindDevice(deviceId)->RunState == HUB_DEVICE_READY && portAddress >= 1 && portAddress <= TEST_PORTS);
    g_events++;
    __Send();
    return OS_EOK;
}

oserr_t
UsbPortError(
    _In_ uuid_t  deviceId,
    _In_ uint8_t portAddress)
{
    CHECK(__FindDevice(deviceId)->RunState == HUB_DEVICE_READY && portAddress >= 1 && portAddress <= TEST_PORTS);
    g_portErrors++;
    if (g_linkComesBack) {
        g_portStatus = g_resetStatus;
    }
    __Send();
    return !g_lateAnswersGood && __FindDevice(deviceId)->RunState == HUB_DEVICE_LEAVING ? OS_EUNKNOWN : OS_EOK;
}

// An answer of a port call. The call must have given its count back, as the hub can
// be freed while the answer is sent.
static int
__AnswerPortCall(
    _In_ oserr_t status)
{
    HubDevice_t* hub = __FindDevice(g_current->DeviceId);
    unsigned int others = 0;

    for (int i = 0; i < TEST_JOBS; i++) {
        others += &g_jobs[i] != g_current && g_jobs[i].Kind == JOB_PORT_CALL &&
            g_jobs[i].State != JOB_UNUSED && g_jobs[i].State != JOB_ENDED ? 1 : 0;
    }
    CHECK(g_lockHolder != g_current && (hub == NULL || hub->PortCalls <= others));
    g_answers++;
    g_answerStatus = status;
    __Send();
    return 0;
}

int
ctt_usbhub_query_port_response(struct gracht_message* message, oserr_t status, uint8_t* descriptor, uint32_t count)
{
    (void)message; (void)descriptor; (void)count;
    return __AnswerPortCall(status);
}

int
ctt_usbhub_reset_port_response(struct gracht_message* message, oserr_t status, uint8_t* descriptor, uint32_t count)
{
    (void)message; (void)descriptor; (void)count;
    return __AnswerPortCall(status);
}

int
ctt_usbhub_disable_port_response(struct gracht_message* message, oserr_t status)
{
    (void)message;
    return __AnswerPortCall(status);
}

gracht_client_t* GetGrachtClient(void) { return NULL; }

int
ctt_usbhost_subscribe(gracht_client_t* client, struct gracht_message_context* context)
{
    (void)client; (void)context;
    CHECK(g_locked);
    g_subscribes++;
    __Send();
    return 0;
}

int
ctt_usbhost_unsubscribe(gracht_client_t* client, struct gracht_message_context* context)
{
    (void)client; (void)context;
    CHECK(g_locked);
    g_unsubscribes++;
    __Send();
    return 0;
}

BufferPool_t* UsbRetrievePool(void) { return (BufferPool_t*)&g_buffers[0]; }
uuid_t BufferPoolHandle(BufferPool_t* pool) { return 9; }
size_t BufferPoolOffset(BufferPool_t* pool, void* address) { return 0; }

oserr_t
BufferPoolAllocate(
    _In_  BufferPool_t* pool,
    _In_  size_t        size,
    _Out_ void**        address)
{
    CHECK(!g_poolFreed && size == 0x100);
    for (int i = 0; i < 4; i++) {
        if (!g_bufferUsed[i]) {
            g_bufferUsed[i] = true;
            *address = &g_buffers[i][0];
            return OS_EOK;
        }
    }
    return OS_EOOM;
}

oserr_t
BufferPoolFree(
    _In_ BufferPool_t* pool,
    _In_ void*         address)
{
    size_t index = ((size_t)address - (size_t)&g_buffers[0]) / 0x100;

    CHECK(!g_poolFreed && index < 4 && g_bufferUsed[index]);
    g_bufferUsed[index] = false;
    return OS_EOK;
}

void
UsbCleanup(void)
{
    // The pool is freed here, so no hub may be left.
    CHECK(g_devices.head == NULL);
    g_poolFreed = true;
    g_cleanups++;
}

static unsigned int
__UsedBuffers(void)
{
    unsigned int count = 0;

    for (int i = 0; i < 4; i++) {
        count += g_bufferUsed[i] ? 1 : 0;
    }
    return count;
}

// ---------------------------------------------------------------------------
// The tests.
// ---------------------------------------------------------------------------
static void
__ResetTest(void)
{
    CHECK(g_devices.head == NULL);
    g_speed = USBSPEED_HIGH;
    g_portStatus = 0x0103;
    g_portChange = HUB_PORT_CHANGE_CONNECTED;
    g_resetStatus = HUB_PORT_STATUS_CONNECTED | HUB_PORT_STATUS_ENABLED | HUB_SS_PORT_STATUS_POWER;
    g_hubStatus = g_hubChange = g_characteristics = 0;
    g_registerResult = g_queueResult = g_dequeueResult = OS_EOK;
    g_linkComesBack = false;
    g_sendsYield = g_lateAnswersGood = g_transferStarted = false;
    g_waits = g_requests = g_registers = g_unregisters = g_subscribes = g_unsubscribes = 0;
    g_dequeues = g_cleanups = g_events = g_portErrors = 0;
    memset(g_bufferUsed, 0, sizeof(g_bufferUsed));
    memset(g_buffers, 0, sizeof(g_buffers));
    g_poolFreed = false;
    g_answers = 0;
    g_lineCount = 0;
}

static void
__AddReadyHub(
    _In_ uuid_t deviceId)
{
    (void)__StartJob(JOB_REGISTER, deviceId, DeviceRemoveGone);
    __FinishJobs();
    CHECK(HubDeviceGet(deviceId) != NULL && HubDeviceGet(deviceId)->Events.Job == UUID_INVALID);
}

// The result of a status transfer of the hub, as the event loop hands it over.
static void
__Report(
    _In_ uuid_t                       deviceId,
    _In_ enum ctt_usb_transfer_status status)
{
    g_usbhostEvents.transfer_status(NULL, NULL, TEST_TRANSFER + deviceId, status, 0);
}

// Checks what a removal with each reason leaves behind.
static void
__CheckGone(
    _In_ enum DeviceRemoveReason reason,
    _In_ bool                    started)
{
    CHECK(g_devices.head == NULL && HubDeviceGet(TEST_HUB) == NULL);
    CHECK(g_subscribes == g_unsubscribes);
    // usbd is only told about a hub that it was asked to register.
    CHECK(g_unregisters == (reason == DeviceRemoveLeaving && g_registers != 0 ? 1 : 0));
    CHECK(g_dequeues == (started && reason == DeviceRemoveLeaving ? 1 : 0));
    CHECK(__UsedBuffers() == (started && reason == DeviceRemoveGoneBusNotStopped ? 1 : 0));
    CHECK(__CountProblems() == 0);
    CHECK(__CountLine("USB hub 70: the device is gone, the driver let it go") == 1);
    CHECK(__CountLine("USB hub 70: the status buffer is kept") == __UsedBuffers());
}

static void
__TestReasons(void)
{
    static const enum DeviceRemoveReason reasons[] = {
        DeviceRemoveGone, DeviceRemoveGoneBusNotStopped, DeviceRemoveLeaving
    };
    static const oserr_t errors[] = { OS_EBUSY, OS_EUNKNOWN, OS_EPROTOCOL, OS_ENOENT };
    struct Job*          job;
    size_t               before;

    for (int i = 0; i < 3; i++) {
        __ResetTest();
        before = __sanitizer_get_current_allocated_bytes();
        __AddReadyHub(TEST_HUB);
        CHECK(g_subscribes == 1 && g_registers == 1 && __UsedBuffers() == 1 && __CountProblems() == 0);
        g_lineCount = 0;
        job = __StartJob(JOB_REMOVE, TEST_HUB, reasons[i]);
        __AnswerJobs(true);
        CHECK(job->Result == OS_EOK);
        __FinishJobs();
        __CheckGone(reasons[i], true);
        // The record, the description with its strings and the endpoint are freed.
        CHECK(__sanitizer_get_current_allocated_bytes() == before);

        // The driver does not know the hub any more.
        job = __StartJob(JOB_REMOVE, TEST_HUB, reasons[i]);
        CHECK(job->Result == OS_ENOENT);
        __FinishJobs();
    }

    // A hub that is still there, and a controller that did not end the transfer.
    for (size_t i = 0; i < sizeof(errors) / sizeof(errors[0]); i++) {
        __ResetTest();
        __AddReadyHub(TEST_HUB);
        g_dequeueResult = errors[i];
        (void)__StartJob(JOB_REMOVE, TEST_HUB, DeviceRemoveLeaving);
        __FinishJobs();
        CHECK(__UsedBuffers() == 1 && __CountProblems() == 1);
        CHECK(__CountLine("USB hub 70: ending the status transfer failed") == 1);
    }
    puts("USB hub removal: the transfer, its buffer, usbd and the memory for each reason passed");
}

// The work a removal can meet. Each case starts from what it needs and lets the
// driver run until it waits for the first time.
enum Work {
    WORK_SETUP,
    WORK_SCAN,
    WORK_CONNECTION,
    WORK_CHANGES,
    WORK_HUB_OVERCURRENT,
    WORK_HUB_OVERCURRENT_ENDS,
    WORK_PORT_OVERCURRENT,
    WORK_PORT_OVERCURRENT_ENDS,
    WORK_LINK,
    WORK_LINK_COLD,
    WORK_LINK_SLOW,
    WORK_LINK_HOT,
    WORK_STALL,
    WORK_COUNT
};

static void
__StartWork(
    _In_ enum Work work)
{
    HubDevice_t* hub;

    if (work >= WORK_LINK && work <= WORK_LINK_HOT) {
        g_speed = USBSPEED_SUPER;
    }
    if (work == WORK_PORT_OVERCURRENT || work == WORK_PORT_OVERCURRENT_ENDS) {
        g_characteristics = HUB_CHARACTERISTICS_OCMODE_INDIVIDUAL << 3;
    }
    if (work == WORK_SETUP) {
        (void)__StartJob(JOB_REGISTER, TEST_HUB, DeviceRemoveGone);
        return;
    }

    __AddReadyHub(TEST_HUB);
    hub = HubDeviceGet(TEST_HUB);
    g_waits = 0;
    ((uint8_t*)hub->Buffer)[0] = 0x0A; // Ports 1 and 3.
    switch (work) {
        case WORK_SCAN:
            HubEventsStart(hub);
            break;
        case WORK_CHANGES:
            g_portChange = HUB_PORT_CHANGE_DISABLE | HUB_PORT_CHANGE_SUSPEND | HUB_PORT_CHANGE_RESET;
            break;
        case WORK_HUB_OVERCURRENT:
        case WORK_HUB_OVERCURRENT_ENDS:
            // The ports have changes of their own in the same report. The status is
            // the one after the ports have power again.
            g_hubChange = HUB_CHANGE_OVERCURRENT | HUB_CHANGE_LOCAL_POWER;
            g_hubStatus = work == WORK_HUB_OVERCURRENT ? HUB_STATUS_OVERCURRENT_ACTIVE : 0;
            ((uint8_t*)hub->Buffer)[0] = 0x0B;
            break;
        case WORK_PORT_OVERCURRENT:
        case WORK_PORT_OVERCURRENT_ENDS:
            g_portChange = HUB_PORT_CHANGE_OVERCURRENT | HUB_PORT_CHANGE_CONNECTED | HUB_PORT_CHANGE_DISABLE;
            g_portStatus = work == WORK_PORT_OVERCURRENT ? 0x010B : 0x0103;
            break;
        case WORK_LINK:
        case WORK_LINK_COLD:
        case WORK_LINK_SLOW:
        case WORK_LINK_HOT:
            // The reset can leave the port unusable, or never end. A hot reset comes
            // first when the link is up again, and a warm one after it.
            g_linkComesBack = work == WORK_LINK_HOT;
            if (work != WORK_LINK) {
                g_resetStatus = HUB_PORT_STATUS_CONNECTED | HUB_SS_PORT_STATUS_POWER;
            }
            if (work == WORK_LINK_SLOW) {
                g_resetStatus |= HUB_PORT_STATUS_RESET;
            }
            g_portChange = HUB_PORT_CHANGE_RESET | HUB_SS_PORT_CHANGE_LINK_STATE;
            g_portStatus = HUB_PORT_STATUS_CONNECTED | HUB_SS_PORT_STATUS_POWER | (HUB_LINK_SS_INACTIVE << 5);
            break;
        default:
            break;
    }
    if (work != WORK_SCAN) {
        __Report(TEST_HUB, CTT_USB_TRANSFER_STATUS_SUCCESS);
    }
    // The endpoint stalls after a report that is not handled yet.
    if (work == WORK_STALL) {
        __Report(TEST_HUB, CTT_USB_TRANSFER_STATUS_STALL);
    }
    __RunReadyJobs();
}

// Lets the driver go on until its next wait. Returns false when it has ended.
static bool
__NextWait(void)
{
    if (!__IsWaiting(JOB_FOR_ANSWER) && !__IsWaiting(JOB_FOR_SEND) && !__IsWaiting(JOB_FOR_USBD)) {
        return false;
    }
    __Wake(JOB_FOR_ANSWER);
    __Wake(JOB_FOR_SEND);
    __Wake(JOB_FOR_USBD);
    __RunReadyJobs();
    return __IsWaiting(JOB_FOR_ANSWER) || __IsWaiting(JOB_FOR_SEND) || __IsWaiting(JOB_FOR_USBD);
}

// Removes the hub in its wait with the given number. Returns false when the work
// has fewer waits. With unload the driver is unloaded in place of the removal.
static bool
__RemoveDuring(
    _In_ enum Work               work,
    _In_ unsigned int            wait,
    _In_ enum DeviceRemoveReason reason,
    _In_ bool                    unload,
    _In_ bool                    lateAnswersGood)
{
    struct Job* job;
    bool        registering;
    size_t      before;

    __ResetTest();
    before = __sanitizer_get_current_allocated_bytes();
    g_sendsYield = true;
    __StartWork(work);
    for (unsigned int i = 0; i < wait; i++) {
        if (!__NextWait()) {
            __FinishJobs();
            (void)__StartJob(JOB_REMOVE, TEST_HUB, DeviceRemoveGone);
            __FinishJobs();
            return false;
        }
    }

    g_lineCount = 0;
    registering = __IsWaiting(JOB_FOR_USBD);
    g_lateAnswersGood = lateAnswersGood;
    job = __StartJob(unload ? JOB_UNLOAD : JOB_REMOVE, TEST_HUB, reason);
    if (registering) {
        // usbd may wait for this removal itself, so the removal ends without the
        // answer of usbd. The setup frees the hub later.
        __AnswerJobs(false);
        CHECK(job->State == JOB_ENDED && __IsWaiting(JOB_FOR_USBD) && g_devices.head == NULL);
    } else {
        // The removal must not end before the driver is done with the hub.
        CHECK(job->State != JOB_ENDED);
    }
    __AnswerJobs(true);
    CHECK(job->State == JOB_ENDED);
    if (!unload) {
        CHECK(job->Result == OS_EOK);
    } else {
        CHECK(g_cleanups == 1);
        // OnUnload logs nothing. The checks below expect the line of a removal.
        DEBUG("USB hub 70: the device is gone, the driver let it go");
    }
    __FinishJobs();
    __CheckGone(reason, g_transferStarted);
    CHECK(__sanitizer_get_current_allocated_bytes() == before);
    return true;
}

static void
__TestDuringWork(void)
{
    static const enum DeviceRemoveReason reasons[] = {
        DeviceRemoveGone, DeviceRemoveGoneBusNotStopped, DeviceRemoveLeaving
    };
    unsigned int total = 0;

    for (int work = 0; work < WORK_COUNT; work++) {
        unsigned int waits = 0;

        for (int i = 0; i < 8; i++) {
            enum DeviceRemoveReason reason = i % 4 < 3 ? reasons[i % 4] : DeviceRemoveLeaving;
            unsigned int            wait = 0;

            while (wait < 200 && __RemoveDuring((enum Work)work, wait, reason, i % 4 == 3, i >= 4)) {
                wait++;
            }
            CHECK(wait > 2 && wait < 200 && (waits == 0 || waits == wait));
            waits = wait;
        }
        total += waits;
    }
    printf("USB hub removal: a removal and an unload in each of %u waits of the setup and the port work passed\n",
           total);
}

// The setup that comes back from usbd after the removal sends nothing more. The
// other answers of usbd make no difference.
static void
__TestLateRegistration(void)
{
    static const oserr_t answers[] = { OS_EOK, OS_ENOENT, OS_ECANCELLED, OS_ETIMEOUT };
    struct Job*          job;

    for (int i = 0; i < 4; i++) {
        __ResetTest();
        g_registerResult = answers[i];
        (void)__StartJob(JOB_REGISTER, TEST_HUB, DeviceRemoveGone);
        __AnswerJobs(false);
        CHECK(__IsWaiting(JOB_FOR_USBD) && HubDeviceGet(TEST_HUB) == NULL);
        g_requests = 0;
        job = __StartJob(JOB_REMOVE, TEST_HUB, DeviceRemoveGone);
        CHECK(job->State == JOB_ENDED && job->Result == OS_EOK);

        // The driver can take the next hub meanwhile.
        __FinishJobs();
        CHECK(g_requests == 0 && g_subscribes == 0 && g_unregisters == 0 && __CountProblems() == 0);

        // Without a removal the answer counts. A refused hub is torn down.
        __ResetTest();
        g_registerResult = answers[i];
        (void)__StartJob(JOB_REGISTER, TEST_HUB, DeviceRemoveGone);
        __FinishJobs();
        CHECK((HubDeviceGet(TEST_HUB) != NULL) == (answers[i] == OS_EOK));
        CHECK(__CountProblems() == (answers[i] == OS_EOK ? 0 : 2));
        // UsbHubRegister has taken a failed registration back itself.
        CHECK(g_unregisters == 0);
        if (answers[i] == OS_EOK) {
            (void)__StartJob(JOB_REMOVE, TEST_HUB, DeviceRemoveGone);
            __FinishJobs();
        }
        CHECK(g_devices.head == NULL);
    }

    // The hub is off the list while it waits. The hubs beside it can go before its
    // answer comes, and it must not touch them.
    __ResetTest();
    __AddReadyHub(TEST_HUB + 1);
    (void)__StartJob(JOB_REGISTER, TEST_HUB, DeviceRemoveGone);
    __AnswerJobs(false);
    job = __StartJob(JOB_REGISTER, TEST_HUB + 2, DeviceRemoveGone);
    (void)__StartJob(JOB_REMOVE, TEST_HUB, DeviceRemoveGone);
    (void)__StartJob(JOB_REMOVE, TEST_HUB + 1, DeviceRemoveGone);
    __AnswerJobs(false);
    CHECK(job->State == JOB_FOR_USBD && HubDeviceGet(TEST_HUB + 1) == NULL);
    __FinishJobs();
    CHECK(HubDeviceGet(TEST_HUB + 2) != NULL && list_count(&g_devices) == 1);
    (void)__StartJob(JOB_REMOVE, TEST_HUB + 2, DeviceRemoveGone);
    __FinishJobs();

    // A step after the registration fails. The registration is taken back once.
    __ResetTest();
    g_queueResult = OS_EUNKNOWN;
    (void)__StartJob(JOB_REGISTER, TEST_HUB, DeviceRemoveGone);
    __FinishJobs();
    CHECK(g_devices.head == NULL && g_registers == 1 && g_unregisters == 1);
    puts("USB hub removal: a late answer of usbd to a removed hub, and a refused hub passed");
}

static void
__TestSubscriptions(void)
{
    struct Job* first;

    // Two hubs on one controller driver share one subscription. It ends with the
    // second one, whatever goes first.
    __ResetTest();
    __AddReadyHub(TEST_HUB);
    __AddReadyHub(TEST_HUB + 1);
    CHECK(g_subscribes == 1);
    (void)__StartJob(JOB_REMOVE, TEST_HUB, DeviceRemoveGone);
    __FinishJobs();
    CHECK(g_unsubscribes == 0 && HubDeviceGet(TEST_HUB + 1) != NULL);

    // The hub that is left still handles its reports.
    ((uint8_t*)HubDeviceGet(TEST_HUB + 1)->Buffer)[0] = 0x02;
    g_events = 0;
    __Report(TEST_HUB + 1, CTT_USB_TRANSFER_STATUS_SUCCESS);
    __FinishJobs();
    CHECK(g_events == 1);

    // A hub whose setup fails before it subscribed takes no count away, and one
    // that fails afterwards gives its own back.
    g_registerResult = OS_ENOTSUPPORTED;
    (void)__StartJob(JOB_REGISTER, TEST_HUB + 2, DeviceRemoveGone);
    __FinishJobs();
    g_registerResult = OS_EOK;
    g_queueResult = OS_EUNKNOWN;
    (void)__StartJob(JOB_REGISTER, TEST_HUB + 3, DeviceRemoveGone);
    __FinishJobs();
    g_queueResult = OS_EOK;
    CHECK(g_subscribes == 1 && g_unsubscribes == 0 && __UsedBuffers() == 1);
    (void)__StartJob(JOB_REMOVE, TEST_HUB + 1, DeviceRemoveGone);
    __FinishJobs();
    CHECK(g_unsubscribes == 1 && g_devices.head == NULL);

    // Two hubs are set up at once, and a send waits. There is still one
    // subscription.
    __ResetTest();
    g_sendsYield = true;
    (void)__StartJob(JOB_REGISTER, TEST_HUB, DeviceRemoveGone);
    (void)__StartJob(JOB_REGISTER, TEST_HUB + 1, DeviceRemoveGone);
    __FinishJobs();
    CHECK(g_subscribes == 1 && HubDeviceGet(TEST_HUB) != NULL && HubDeviceGet(TEST_HUB + 1) != NULL);

    // Both leave at once.
    first = __StartJob(JOB_REMOVE, TEST_HUB, DeviceRemoveGone);
    (void)__StartJob(JOB_REMOVE, TEST_HUB + 1, DeviceRemoveGone);
    __AnswerJobs(true);
    CHECK(first->Result == OS_EOK);
    __FinishJobs();
    CHECK(g_unsubscribes == 1 && g_devices.head == NULL);

    // The table holds 16 controller drivers. One more is refused and changes
    // nothing.
    __ResetTest();
    for (int i = 0; i < 16; i++) {
        g_Subscriptions[i].driverId = 100 + i;
        g_Subscriptions[i].references = 1;
    }
    (void)__StartJob(JOB_REGISTER, TEST_HUB, DeviceRemoveGone);
    __FinishJobs();
    CHECK(HubDeviceGet(TEST_HUB) == NULL && g_subscribes == 0 && g_unsubscribes == 0 && __UsedBuffers() == 0);
    CHECK(__CountLine("the driver serves too many USB controller drivers") == 1);
    for (int i = 0; i < 16; i++) {
        CHECK(g_Subscriptions[i].driverId == (uuid_t)(100 + i) && g_Subscriptions[i].references == 1);
        g_Subscriptions[i].driverId = 0;
        g_Subscriptions[i].references = 0;
    }
    puts("USB hub removal: one subscription for the hubs of a controller driver passed");
}

static void
__TestTwoRemovals(void)
{
    struct Job* first;
    struct Job* second;

    // The second one waits until the hub is gone and does not free it again.
    __ResetTest();
    __AddReadyHub(TEST_HUB);
    HubEventsStart(HubDeviceGet(TEST_HUB));
    __RunReadyJobs();
    first = __StartJob(JOB_REMOVE, TEST_HUB, DeviceRemoveGone);
    second = __StartJob(JOB_REMOVE, TEST_HUB, DeviceRemoveGone);
    CHECK(first->State != JOB_ENDED && second->State != JOB_ENDED);
    __AnswerJobs(true);
    CHECK(first->Result == OS_EOK && second->Result == OS_EOK);
    __FinishJobs();
    CHECK(g_devices.head == NULL && __UsedBuffers() == 0);

    // The unload takes every hub and then frees the pool.
    __ResetTest();
    __AddReadyHub(TEST_HUB);
    __AddReadyHub(TEST_HUB + 1);
    (void)__StartJob(JOB_UNLOAD, UUID_INVALID, DeviceRemoveGone);
    __FinishJobs();
    CHECK(g_cleanups == 1 && g_dequeues == 2 && g_unregisters == 2 && g_unsubscribes == 1);
    CHECK(__CountProblems() == 0);
    puts("USB hub removal: a second removal and the unload with two hubs passed");
}

// usbd gives a port call up after a time, and can then remove the hub while the job
// of the call still runs. The removal waits for the call, in each of its waits. The
// call gets no further request and answers that the hub is gone.
static void
__TestPortCalls(void)
{
    static const enum DeviceRemoveReason reasons[] = {
        DeviceRemoveGone, DeviceRemoveGoneBusNotStopped, DeviceRemoveLeaving
    };
    unsigned int total = 0;

    for (int i = 0; i < PORT_CALL_COUNT * 3 * 2; i++) {
        enum PortCall           call = (enum PortCall)(i % PORT_CALL_COUNT);
        enum DeviceRemoveReason reason = reasons[(i / PORT_CALL_COUNT) % 3];
        struct Job*             port;
        struct Job*             second;
        struct Job*             removal;
        size_t                  before;

        for (unsigned int wait = 0; ; wait++) {
            __ResetTest();
            before = __sanitizer_get_current_allocated_bytes();
            __AddReadyHub(TEST_HUB);
            // The reset ends at once and leaves a change to clear.
            g_portChange = HUB_PORT_CHANGE_RESET;
            port = __NewJob(JOB_PORT_CALL, TEST_HUB, DeviceRemoveGone);
            port->Call = call;
            __RunReadyJobs();
            for (unsigned int j = 0; j < wait && port->State != JOB_ENDED; j++) {
                (void)__NextWait();
            }
            if (port->State == JOB_ENDED) {
                CHECK(g_answers == 1 && HubDeviceGet(TEST_HUB)->PortCalls == 0);
                __FinishJobs();
                (void)__StartJob(JOB_REMOVE, TEST_HUB, DeviceRemoveGone);
                __FinishJobs();
                CHECK(wait > 0);
                break;
            }

            // A second call runs beside the first one. Both are waited for.
            second = __NewJob(JOB_PORT_CALL, TEST_HUB, DeviceRemoveGone);
            second->Call = PORT_CALL_QUERY;
            __RunReadyJobs();
            CHECK(HubDeviceGet(TEST_HUB)->PortCalls == 2);

            g_lineCount = 0;
            g_lateAnswersGood = i >= PORT_CALL_COUNT * 3;
            removal = __StartJob(JOB_REMOVE, TEST_HUB, reason);
            CHECK(removal->State != JOB_ENDED && g_dequeues == 0 && __UsedBuffers() == 1);
            port->State = JOB_READY;
            __RunReadyJobs();
            CHECK(port->State == JOB_ENDED && g_answers == 1 && g_answerStatus == OS_ENOENT);
            CHECK(removal->State != JOB_ENDED && __FindDevice(TEST_HUB) != NULL);

            // A call that comes now does not find the hub.
            (void)__NewJob(JOB_PORT_CALL, TEST_HUB, DeviceRemoveGone);
            __RunReadyJobs();
            CHECK(g_answers == 2 && g_answerStatus == OS_ENOENT);
            __AnswerJobs(true);
            CHECK(removal->State == JOB_ENDED && removal->Result == OS_EOK && g_answers == 3);
            CHECK(g_answerStatus == OS_ENOENT);
            __FinishJobs();
            __CheckGone(reason, true);
            CHECK(__sanitizer_get_current_allocated_bytes() == before);
            total++;
        }
    }

    // The answer is sent when the hub is already gone.
    __ResetTest();
    __AddReadyHub(TEST_HUB);
    g_sendsYield = true;
    (void)__StartJob(JOB_PORT_CALL, TEST_HUB, DeviceRemoveGone);
    while (g_answers == 0) {
        CHECK(__NextWait());
    }
    (void)__StartJob(JOB_REMOVE, TEST_HUB, DeviceRemoveGone);
    __FinishJobs();
    CHECK(g_devices.head == NULL && g_answers == 1);
    printf("USB hub removal: a removal in each of %u waits of the port calls passed\n", total);
}

// A pulled hub gets a cancelled status transfer before its removal. The buffer
// holds nothing new then.
static void
__TestCancelledTransfer(void)
{
    __ResetTest();
    __AddReadyHub(TEST_HUB);
    memset(HubDeviceGet(TEST_HUB)->Buffer, 0x55, 0x100);
    g_requests = 0;
    g_lineCount = 0;
    __Report(TEST_HUB, CTT_USB_TRANSFER_STATUS_CANCELLED);
    __Report(TEST_HUB, CTT_USB_TRANSFER_STATUS_NORESPONSE);
    __RunReadyJobs();
    CHECK(g_requests == 0 && g_lineCount == 0 && HubDeviceGet(TEST_HUB)->Events.Job == UUID_INVALID);
    (void)__StartJob(JOB_REMOVE, TEST_HUB, DeviceRemoveGone);
    __FinishJobs();
    __CheckGone(DeviceRemoveGone, true);

    // A report that comes before the hub is ready is left to the first scan.
    __ResetTest();
    (void)__StartJob(JOB_REGISTER, TEST_HUB, DeviceRemoveGone);
    while (__FindDevice(TEST_HUB)->Buffer == NULL) {
        CHECK(__NextWait());
    }
    __FindDevice(TEST_HUB)->TransferId = TEST_TRANSFER + TEST_HUB;
    __Report(TEST_HUB, CTT_USB_TRANSFER_STATUS_SUCCESS);
    CHECK(__FindDevice(TEST_HUB)->RunState == HUB_DEVICE_STARTING);
    CHECK(__FindDevice(TEST_HUB)->Events.Job == UUID_INVALID);
    __FinishJobs();
    CHECK(HubDeviceGet(TEST_HUB) != NULL);
    (void)__StartJob(JOB_REMOVE, TEST_HUB, DeviceRemoveGone);
    __FinishJobs();
    puts("USB hub removal: a transfer without a report asks for nothing passed");
}

int
main(void)
{
    __TestReasons();
    __TestDuringWork();
    __TestLateRegistration();
    __TestSubscriptions();
    __TestTwoRemovals();
    __TestPortCalls();
    __TestCancelledTransfer();
    puts("USB hub removal tests passed");
    return 0;
}
