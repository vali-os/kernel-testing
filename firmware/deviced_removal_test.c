// The removal of a device that another process has registered (sys_device
// unregister): core/removal.c, with the registry (core/devices.c), the driver
// list (core/drivers.c), the request handlers (core/requests.c) and the exit of a
// driver process. The IPC client, the clock, the job queue and the kernel's DMA
// events are the doubles of deviced_shutdown_test.c.

#define DEVICED_REMOVAL_TEST
#include "deviced_shutdown_test.c"
#include <ucontext.h>

#ifndef REMOVAL_SOURCE
#define REMOVAL_SOURCE "../../services/deviced/core/removal.c"
#endif
#include REMOVAL_SOURCE

// The process that registers the devices (usbd), and another one.
#define __REGISTRANT 0x4444444400000041ULL
#define __STRANGER   0x5555555500000041ULL

// The connection of the registering process to deviced.
#define __REGISTRANT_CLIENT 77

#define __DRIVER_HANDLE 850U

static const struct DmDeviceRegistrant g_registrant = { __REGISTRANT, __REGISTRANT_CLIENT };

// What the driver was asked, and what deviced answered the last request with.
static unsigned int g_asked;
static uuid_t       g_askedDevice;
static unsigned int g_askedReason;
static void       (*g_askedHook)(void);
static oserr_t      g_answer;
static unsigned int g_answers;
static uuid_t       g_registeredId;

int
ctt_driver_remove_device(gracht_client_t* client, struct gracht_message_context* context,
                         const uuid_t deviceId, const unsigned int reason)
{
    struct vali_link_message* message = (struct vali_link_message*)context;
    DmDevice_t*               device = DmDeviceFindLocked(deviceId);

    (void)client;
    // The driver is asked with no lock held, and once the device turns new
    // requests away.
    CHECK(g_depth == 0);
    CHECK(device != NULL && device->State == DmDeviceRemoving && device->DriverId != UUID_INVALID);
    g_current = __FindTestDriver(message->address.Data.GlobalHandleID);
    CHECK(g_current != NULL);
    g_current->AskedAtMs = __NowMs();
    g_asked++;
    g_askedDevice = deviceId;
    g_askedReason = reason;
    if (g_askedHook != NULL) {
        void (*hook)(void) = g_askedHook;

        g_askedHook = NULL;
        hook();
    }
    return g_current->Answer == __TestAnswerSendFails ? -1 : 0;
}

int
ctt_driver_remove_device_result(gracht_client_t* client, struct gracht_message_context* context, oserr_t* result)
{
    (void)client;
    (void)context;
    if (g_current->Answer == __TestAnswerUndecodable) {
        return -1;
    }
    *result = g_current->Result;
    return 0;
}

int
sys_device_unregister_response(struct gracht_message* message, oserr_t result)
{
    (void)message;
    CHECK(g_depth == 0);
    g_answer = result;
    g_answers++;
    return 0;
}

int
sys_device_register_response(struct gracht_message* message, oserr_t result, const uuid_t id)
{
    (void)message;
    CHECK(result == OS_EOK && id != UUID_INVALID);
    g_registeredId = id;
    return 0;
}

// A message of a process, or of a sender without credentials (0).
static struct gracht_message
__Message(uint64_t principal)
{
    struct gracht_message message;

    memset(&message, 0, sizeof(message));
    message.client = __REGISTRANT_CLIENT;
    if (principal != 0) {
        message.security.source = GRACHT_SECURITY_KERNEL;
        message.security.principal = principal;
    }
    return message;
}

// A request to remove a device, as a process sends it.
static oserr_t
__Unregister(uuid_t deviceId, uint64_t principal, unsigned int flags)
{
    struct gracht_message message = __Message(principal);
    unsigned int          answers = g_answers;

    sys_device_unregister_invocation(&message, deviceId, flags);
    // A request that a hook sends meanwhile is answered first.
    CHECK(g_answers > answers);
    return g_answer;
}

// Registers a USB device, as usbd does.
static uuid_t
__UsbDevice(uint64_t principal, uuid_t parent)
{
    struct gracht_message message = __Message(principal);
    struct sys_device     device;

    memset(&device, 0, sizeof(device));
    device.content_type = SYS_DEVICE_CONTENT_USB;
    device.content.usb.parent_id = parent;
    device.content.usb.identification.product = "removal test device";
    sys_device_register_invocation(&message, &device, 0);
    CHECK(DmDeviceFindLocked(g_registeredId)->RegistrantPrincipal == principal);
    CHECK(DmDeviceFindLocked(g_registeredId)->Kind == DmDeviceDescriptionUsb);
    return g_registeredId;
}

// Binds a started driver to a device, with a protocol that clients know.
static void
__Bind(uuid_t deviceId, struct __TestDriver* driver)
{
    DmDevice_t* device = DmDeviceFindLocked(deviceId);

    device->DriverId = driver->Driver->Handle;
    device->DriverPrincipal = driver->Driver->Principal;
    device->State = DmDeviceDriverRequested;
    CHECK(__AddProtocolToDevice("removal-test", 0x4321, device) == OS_EOK);
    CHECK(__RegisterDeviceForDriver(driver->Driver, deviceId) == OS_EOK);
}

static struct __TestDriver*
__RemovalFixture(void)
{
    __ResetFixture();
    g_recordNotices = 1;
    g_goneCount = 0;
    g_goneHook = NULL;
    g_asked = 0;
    g_askedHook = NULL;
    // No wait of these cases is longer than 30 s of 50 ms, or 10 s of 10 ms.
    g_sleepLimit = 1700;
    return __StartedDriver("hid", __DRIVER_HANDLE);
}

// The line of a removal, which boot tests read.
static void
__CheckRemovedLine(uuid_t id, uuid_t driver, oserr_t answer, const char* bus, unsigned int left)
{
    char text[256];

    snprintf(text, sizeof(text), "DmDeviceUnregister: device %u is removed: driver %u answered %u, bus %s, "
             "%u devices left", id, driver, answer, bus, left);
    __CheckLine(OSSYSLOGLEVEL_DEBUG, text);
}

static void
__CheckQuiet(void)
{
    CHECK(__CountLevel(OSSYSLOGLEVEL_WARNING) == 0 && __CountLevel(OSSYSLOGLEVEL_ERROR) == 0);
}

// The clients were told once, about this device alone.
static void
__CheckClientsTold(uuid_t id)
{
    CHECK(g_goneCount == 1 && g_goneDevices[0] == id);
}

// The driver lets the device go. It hears why and keeps its other device. The
// clients hear of the removal only with the proof of the bus.
static void
__TestRemoval(void)
{
    struct __TestDriver* driver = __RemovalFixture();
    uuid_t               first = __UsbDevice(__REGISTRANT, UUID_INVALID);
    uuid_t               second = __UsbDevice(__REGISTRANT, UUID_INVALID);
    DmDevice_t*          other;

    __Bind(first, driver);
    __Bind(second, driver);
    CHECK(__Unregister(first, __REGISTRANT, DEVICE_UNREGISTER_FLAG_DMA_ENDED) == OS_EOK);
    CHECK(g_asked == 1 && g_askedDevice == first && g_askedReason == DeviceRemoveGone);
    CHECK(DmDeviceFindLocked(first) == NULL && g_devices.count == 1);
    CHECK(driver->Driver->Devices.count == 1 && driver->Driver->State == DmDriverState_AVAILABLE);
    other = DmDeviceFindLocked(second);
    CHECK(other->DriverId == __DRIVER_HANDLE && other->Protocols.count == 1 && other->State == DmDeviceDriverRequested);
    __CheckRemovedLine(first, __DRIVER_HANDLE, OS_EOK, "stopped", 1);
    __CheckQuiet();
    __CheckClientsTold(first);

    // The device is gone for a second request.
    CHECK(__Unregister(first, __REGISTRANT, DEVICE_UNREGISTER_FLAG_DMA_ENDED) == OS_ENOENT && g_asked == 1);

    // Without the proof of the bus the driver must keep its buffers.
    g_diagnosticCount = 0;
    CHECK(__Unregister(second, __REGISTRANT, 0) == OS_EOK);
    CHECK(g_asked == 2 && g_askedDevice == second && g_askedReason == DeviceRemoveGoneBusNotStopped);
    CHECK(g_devices.count == 0 && driver->Driver->Devices.count == 0 && g_goneCount == 1);
    __CheckRemovedLine(second, __DRIVER_HANDLE, OS_EOK, "not stopped", 0);
    __CheckQuiet();

    // IDs are not given out again.
    CHECK(__UsbDevice(__REGISTRANT, UUID_INVALID) > second);
    __ClearFixture();
    puts("Removal: the driver hears the device and the reason, keeps its other device, "
         "clients are told with the proof of the bus passed");
}

// Every refusal leaves the device as it was, and never reaches the driver.
static void
__TestRefusals(void)
{
    struct __TestDriver* driver = __RemovalFixture();
    uuid_t               id = __UsbDevice(__REGISTRANT, UUID_INVALID);
    uuid_t               anonymous = __UsbDevice(0, UUID_INVALID);
    uuid_t               published = __Device(UUID_INVALID, NULL);
    uuid_t               child;
    DmDevice_t*          device = DmDeviceFindLocked(id);
    DmDevice_t*          request;

    __Bind(id, driver);
    CHECK(__Unregister(id, __STRANGER, 0) == OS_EPERMISSIONS);
    // The low 32 bits of the two principals are the same.
    CHECK((uint32_t)__STRANGER == (uint32_t)__REGISTRANT);
    CHECK(__Unregister(id, driver->Driver->Principal, 0) == OS_EPERMISSIONS);
    CHECK(__Unregister(id, 0, 0) == OS_EPERMISSIONS);
    CHECK(__Unregister(anonymous, 0, 0) == OS_EPERMISSIONS);
    CHECK(__Unregister(published, __REGISTRANT, 0) == OS_EPERMISSIONS);
    CHECK(__Unregister(published, 0, 0) == OS_EPERMISSIONS);
    CHECK(__Unregister(id, __REGISTRANT, 2) == OS_EINVALPARAMS);
    CHECK(__Unregister(9999, __REGISTRANT, 0) == OS_ENOENT);

    child = __UsbDevice(__REGISTRANT, id);
    CHECK(__Unregister(id, __REGISTRANT, 0) == OS_EBUSY);
    CHECK(device->State == DmDeviceDriverRequested && device->DriverId == __DRIVER_HANDLE && g_asked == 0);
    // The driver of the device can still use it.
    CHECK(DmDeviceRequestAcquire(id, &request) == OS_EOK);
    DmDeviceRequestRelease(request);

    // Without the child it can be removed.
    CHECK(__Unregister(child, __REGISTRANT, 0) == OS_EOK && g_asked == 0);
    CHECK(__Unregister(id, __REGISTRANT, 0) == OS_EOK && g_asked == 1);
    __ClearFixture();
    puts("Removal: another process, no credentials, a published device, unknown flags and a child are refused passed");
}

static uuid_t g_hookDevice;

static void
__SecondRemoval(void)
{
    DmDevice_t* request = NULL;
    Device_t*   child = calloc(1, sizeof(*child));
    uuid_t      id;

    CHECK(__Unregister(g_hookDevice, __REGISTRANT, 0) == OS_EBUSY && g_asked == 1);
    CHECK(DmDeviceRequestAcquire(g_hookDevice, &request) == OS_EBUSY && request == NULL);

    // No child can appear under a device that is being removed.
    CHECK(child != NULL);
    child->Length = sizeof(*child);
    child->ParentId = g_hookDevice;
    CHECK(DmDeviceCreate(child, 0, &g_registrant, &id) == OS_ENOENT);
    free(child);
}

static void
__TestSecondRemoval(void)
{
    struct __TestDriver* driver = __RemovalFixture();

    g_hookDevice = __UsbDevice(__REGISTRANT, UUID_INVALID);
    __Bind(g_hookDevice, driver);
    g_askedHook = __SecondRemoval;
    CHECK(__Unregister(g_hookDevice, __REGISTRANT, 0) == OS_EOK && g_asked == 1 && g_devices.count == 0);
    __ClearFixture();
    puts("Removal: a second removal, a request and a child are refused while the driver is asked passed");
}

// The registering process was told once, about this device alone.
static void
__CheckRegistrantTold(uuid_t id)
{
    char text[256];

    CHECK(g_endedCount == 1 && g_endedEvents[0].DeviceId == id && g_endedEvents[0].Client == __REGISTRANT_CLIENT);
    snprintf(text, sizeof(text), "DmDeviceDriverLost: device %u: process %llu is told that the driver has ended",
             id, (unsigned long long)__REGISTRANT);
    __CheckLine(OSSYSLOGLEVEL_TRACE, text);
}

struct __AnswerCase {
    enum __TestAnswer Answer;
    oserr_t           Result;
    uint64_t          DelayMs;
    oserr_t           Expected;
    uint64_t          WaitedMs;
    unsigned int      Errors;
};

// The record goes whatever the driver answers. The answer goes to the caller. The
// proof comes from the bus, so the clients are told after every answer.
static void
__TestAnswers(void)
{
    static const struct __AnswerCase cases[] = {
        { __TestAnswerLater,          OS_EOK,           9990, OS_EOK,           9990, 0 },
        { __TestAnswerLater,          OS_EOK,          10500, OS_ETIMEOUT,     10000, 1 },
        { __TestAnswerNever,          OS_EOK,              0, OS_ETIMEOUT,     10000, 1 },
        { __TestAnswerNow,            OS_EDEVFAULT,        0, OS_EDEVFAULT,        0, 1 },
        // The driver never finished setting the device up.
        { __TestAnswerNow,            OS_ENOENT,           0, OS_EOK,              0, 0 },
        // The driver cannot let go of a device yet. That is no fault.
        { __TestAnswerNow,            OS_ENOTSUPPORTED,    0, OS_ENOTSUPPORTED,    0, 0 },
        { __TestAnswerSendFails,      OS_EOK,              0, OS_ECONNABORTED,     0, 1 },
        { __TestAnswerTransportFails, OS_EOK,              0, OS_ECONNABORTED,     0, 1 },
        { __TestAnswerUndecodable,    OS_EOK,              0, OS_EPROTOCOL,        0, 2 }
    };

    for (unsigned int i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const struct __AnswerCase* test = &cases[i];
        struct __TestDriver*       driver = __RemovalFixture();
        uuid_t                     id = __UsbDevice(__REGISTRANT, UUID_INVALID);
        uint64_t                   start = __NowMs();

        __Bind(id, driver);
        driver->Answer = test->Answer;
        driver->Result = test->Result;
        driver->DelayMs = test->DelayMs;
        if (__Unregister(id, __REGISTRANT, DEVICE_UNREGISTER_FLAG_DMA_ENDED) != test->Expected ||
            __NowMs() != start + test->WaitedMs || __CountLevel(OSSYSLOGLEVEL_ERROR) != test->Errors) {
            printf("answer %u: got %u after %llu ms with %u errors\n", i, g_answer,
                   (unsigned long long)(__NowMs() - start), __CountLevel(OSSYSLOGLEVEL_ERROR));
            CHECK(0);
        }
        CHECK(g_asked == 1 && g_devices.count == 0 && driver->Driver->Devices.count == 0);
        __CheckClientsTold(id);
        __CheckRemovedLine(id, __DRIVER_HANDLE, test->Expected, "stopped", 0);
        if (test->Errors == 0) {
            __CheckQuiet();
        }
        // A request that ran out of time or failed is given up.
        CHECK(g_abandoned == (test->Expected == OS_ETIMEOUT || test->Answer == __TestAnswerTransportFails ? 1U : 0U));
        __ClearFixture();
    }
    puts("Removal: late, missing, failed and refused answers, the device is gone after each passed");
}

// Nobody is asked about a device without a driver, or about one that waits for a
// driver that still starts. The driver is never told about that device later.
static void
__TestWithoutDriver(void)
{
    struct __DmDriver* loading;
    uuid_t             id;

    (void)__RemovalFixture();
    id = __UsbDevice(__REGISTRANT, UUID_INVALID);
    CHECK(__Unregister(id, __REGISTRANT, DEVICE_UNREGISTER_FLAG_DMA_ENDED) == OS_EOK && g_asked == 0);
    CHECK(g_goneCount == 0);
    __CheckRemovedLine(id, UUID_INVALID, OS_EOK, "stopped", 0);

    loading = __Driver("driver:\n  compatibles: [\"test,loading\"]\n", "loading", 0);
    loading->State = DmDriverState_LOADING;
    loading->Process = 77;
    loading->Principal = __ExitPrincipal(20);
    id = __UsbDevice(__REGISTRANT, UUID_INVALID);
    DmDeviceFindLocked(id)->State = DmDeviceDriverRequested;
    CHECK(__RegisterDeviceForDriver(loading, id) == OS_EOK);
    CHECK(__Unregister(id, __REGISTRANT, 0) == OS_EOK && g_asked == 0);
    CHECK(loading->Devices.count == 0 && g_devices.count == 0);
    DmHandleNotify(loading->Principal, loading->Id, 860);
    CHECK(loading->State == DmDriverState_AVAILABLE);
    __CheckQuiet();
    __ClearFixture();
    puts("Removal: a device without a driver, and one whose driver still starts passed");
}

// A request of a driver that runs in deviced while a test goes on.
static DmDevice_t* g_openRequest;

static struct __TestDriver* g_exitingDriver;
static unsigned int         g_exitAtSleep;

static void
__EndDriver(void)
{
    __DeliverExit(g_exitingDriver->Driver->Process, g_exitingDriver->Driver->Principal, -1, 1);
    __RunQueuedJobs();
    CHECK(g_exitingDriver->Driver->State == DmDriverState_EXITED);
}

static void
__EndDriverInSleep(void)
{
    if (g_sleeps == g_exitAtSleep) {
        __EndDriver();
    }
}

// The process of the driver ends while it is asked. The exit job cleans up its
// other device and leaves this one to the removal, which takes the end of the
// process as the driver's answer.
static void
__TestDriverEndsWhileAsked(void)
{
    static const enum __TestAnswer answers[] = {
        __TestAnswerNever, __TestAnswerTransportFails, __TestAnswerSendFails
    };

    for (unsigned int i = 0; i < 3; i++) {
        struct __TestDriver* driver = __RemovalFixture();
        uuid_t               id = __UsbDevice(__REGISTRANT, UUID_INVALID);
        uuid_t               second = __UsbDevice(__REGISTRANT, UUID_INVALID);
        char                 text[256];

        __Bind(id, driver);
        __Bind(second, driver);
        g_exitingDriver = driver;
        driver->Answer = answers[i];
        if (answers[i] == __TestAnswerNever) {
            g_exitAtSleep = 5;
            g_sleepHook = __EndDriverInSleep;
        } else {
            g_askedHook = __EndDriver;
        }
        CHECK(__Unregister(id, __REGISTRANT, DEVICE_UNREGISTER_FLAG_DMA_ENDED) == OS_EOK);
        CHECK(g_asked == 1 && g_devices.count == 1);
        // The other USB device has lost its driver too, but nothing proves that
        // its controller has stopped. The registering process hears of that one, and
        // not of the device it is removing.
        CHECK(DmDeviceFindLocked(second)->State == DmDeviceNoDriver);
        CHECK(DmDeviceFindLocked(second)->ClientNotice == DmClientNoticeDue);
        __CheckRegistrantTold(second);
        __CheckClientsTold(id);
        snprintf(text, sizeof(text), "DmDeviceDriverLost: device %u is being removed, its removal cleans up after "
                 "the driver", id);
        __CheckLine(OSSYSLOGLEVEL_TRACE, text);
        __CheckRemovedLine(id, __DRIVER_HANDLE, OS_EOK, "stopped", 1);
        // The one error is the line of the exit job about the crash.
        CHECK(__CountLevel(OSSYSLOGLEVEL_ERROR) == 1);
        __ClearFixture();
    }
    puts("Removal: a driver that ends while it is asked counts as an answer passed");
}

// Two jobs of deviced that both work on one device. Each gives the processor away
// when it sleeps.
#define __OVERLAP_STACK (256 * 1024)

enum __OverlapState {
    __OverlapRunning,
    __OverlapEnded
};

struct __OverlapJob {
    ucontext_t          Context;
    enum __OverlapState State;
    void              (*Entry)(void);
};

static ucontext_t           g_overlapMain;
static struct __OverlapJob  g_overlapJobs[2];
static struct __OverlapJob* g_overlapCurrent;
static uuid_t               g_overlapDevice;

static void
__OverlapSleep(void)
{
    CHECK(g_depth == 0);
    CHECK(swapcontext(&g_overlapCurrent->Context, &g_overlapMain) == 0);
}

static void
__OverlapMain(void)
{
    g_overlapCurrent->Entry();
    g_overlapCurrent->State = __OverlapEnded;
    CHECK(swapcontext(&g_overlapCurrent->Context, &g_overlapMain) == 0);
}

static void
__OverlapRemoval(void)
{
    (void)__Unregister(g_overlapDevice, __REGISTRANT, DEVICE_UNREGISTER_FLAG_DMA_ENDED);
}

// The driver has ended, and the exit job waits for a request of it that still
// runs in deviced. Then the removal starts. It must not hold a request count
// while it waits, or the two would wait for each other for 30 seconds.
static void
__TestRemovalDuringExitJob(void)
{
    struct __TestDriver* driver = __RemovalFixture();
    void               (*entries[2])(void) = { __RunQueuedJobs, __OverlapRemoval };
    void*                stacks[2];
    DmDevice_t*          request;
    unsigned int         rounds = 0;

    g_overlapDevice = __UsbDevice(__REGISTRANT, UUID_INVALID);
    __Bind(g_overlapDevice, driver);
    CHECK(DmDeviceRequestAcquire(g_overlapDevice, &request) == OS_EOK);
    __DeliverExit(driver->Driver->Process, driver->Driver->Principal, 0, 0);
    g_sleepHook = __OverlapSleep;

    for (unsigned int i = 0; i < 2; i++) {
        stacks[i] = malloc(__OVERLAP_STACK);
        CHECK(stacks[i] != NULL);
        memset(&g_overlapJobs[i], 0, sizeof(g_overlapJobs[i]));
        g_overlapJobs[i].Entry = entries[i];
        CHECK(getcontext(&g_overlapJobs[i].Context) == 0);
        g_overlapJobs[i].Context.uc_stack.ss_sp = stacks[i];
        g_overlapJobs[i].Context.uc_stack.ss_size = __OVERLAP_STACK;
        makecontext(&g_overlapJobs[i].Context, __OverlapMain, 0);
    }

    while (g_overlapJobs[0].State == __OverlapRunning || g_overlapJobs[1].State == __OverlapRunning) {
        for (unsigned int i = 0; i < 2; i++) {
            if (g_overlapJobs[i].State == __OverlapRunning) {
                g_overlapCurrent = &g_overlapJobs[i];
                CHECK(swapcontext(&g_overlapMain, &g_overlapJobs[i].Context) == 0);
            }
        }
        rounds++;
        if (rounds == 3) {
            CHECK(DmDeviceFindLocked(g_overlapDevice) != NULL);
            DmDeviceRequestRelease(request);
        }
    }
    g_sleepHook = NULL;
    free(stacks[0]);
    free(stacks[1]);
    printf("overlapping cleanups: %u rounds, removal answered %u, %u errors\n",
           rounds, g_answer, __CountLevel(OSSYSLOGLEVEL_ERROR));
    CHECK(rounds < 10 && g_answer == OS_EOK && g_asked == 0);
    // The exit job had no proof and told no client. The removal has it.
    __CheckClientsTold(g_overlapDevice);
    CHECK(DmDeviceFindLocked(g_overlapDevice) == NULL);
    __CheckQuiet();
    __ClearFixture();
    puts("Removal: a removal and the exit job do not wait for each other passed");
}

// The exit job gave up on a request that did not return. The request returns
// later, and the removal then does what the exit job left.
static void
__TestRemovalAfterExitJobGaveUp(void)
{
    struct __TestDriver* driver = __RemovalFixture();
    uuid_t               id = __UsbDevice(__REGISTRANT, UUID_INVALID);
    DmDevice_t*          request;

    __Bind(id, driver);
    CHECK(DmDeviceRequestAcquire(id, &request) == OS_EOK);
    __DeliverExit(driver->Driver->Process, driver->Driver->Principal, 0, 0);
    __RunQueuedJobs();
    CHECK(request->State == DmDeviceDriverEnded && request->DriverId == __DRIVER_HANDLE);
    DmDeviceRequestRelease(request);
    // The bus must end the transfers of the driver all the same.
    __CheckRegistrantTold(id);
    CHECK(g_goneCount == 0);
    CHECK(__Unregister(id, __REGISTRANT, DEVICE_UNREGISTER_FLAG_DMA_ENDED) == OS_EOK);
    CHECK(g_asked == 0 && g_devices.count == 0);
    __CheckClientsTold(id);
    __ClearFixture();
    puts("Removal: a device that the exit job gave up on passed");
}

// Lets the process of a driver end, and runs the job of its exit.
static void
__EndProcess(struct __TestDriver* driver)
{
    __DeliverExit(driver->Driver->Process, driver->Driver->Principal, 0, 0);
    __RunQueuedJobs();
}

// The driver of a device ends. The process that registered the device is told, once
// the driver is cleared. It removes the device, and the clients hear of it then, when
// the bus has given the proof.
static void
__TestDriverEndedFirst(void)
{
    static const unsigned int flags[] = { DEVICE_UNREGISTER_FLAG_DMA_ENDED, 0 };

    for (unsigned int i = 0; i < 2; i++) {
        struct __TestDriver* driver = __RemovalFixture();
        uuid_t               id = __UsbDevice(__REGISTRANT, UUID_INVALID);
        DmDevice_t*          device = DmDeviceFindLocked(id);

        __Bind(id, driver);
        __EndProcess(driver);
        __CheckRegistrantTold(id);
        CHECK(device->State == DmDeviceNoDriver && device->DriverId == UUID_INVALID && device->Protocols.count == 0);
        CHECK(g_goneCount == 0 && device->ClientNotice == DmClientNoticeDue);

        // A second event of processd changes nothing.
        __EndProcess(driver);
        CHECK(g_endedCount == 1);

        CHECK(__Unregister(id, __REGISTRANT, flags[i]) == OS_EOK && g_asked == 0 && g_devices.count == 0);
        if (flags[i] != 0) {
            __CheckClientsTold(id);
            __CheckRemovedLine(id, UUID_INVALID, OS_EOK, "stopped", 0);
        } else {
            CHECK(g_goneCount == 0);
        }
        CHECK(g_endedCount == 1);
        __CheckQuiet();
        __ClearFixture();
    }
    puts("Driver ended: the registering process is told, and the clients when it removes the device passed");
}

// Clients that do not know the device, or were told already, get nothing.
static void
__TestNoNotice(void)
{
    struct __TestDriver* driver = __RemovalFixture();
    uuid_t               id = __UsbDevice(__REGISTRANT, UUID_INVALID);
    Device_t*            description = calloc(1, sizeof(*description));

    // The driver announced no protocol.
    DmDeviceFindLocked(id)->DriverId = driver->Driver->Handle;
    DmDeviceFindLocked(id)->DriverPrincipal = driver->Driver->Principal;
    CHECK(__RegisterDeviceForDriver(driver->Driver, id) == OS_EOK);
    __EndProcess(driver);
    __CheckRegistrantTold(id);
    CHECK(__Unregister(id, __REGISTRANT, DEVICE_UNREGISTER_FLAG_DMA_ENDED) == OS_EOK && g_goneCount == 0);
    __ClearFixture();

    // The DMA of another kind of device ends with its driver. The clients are told
    // at once, and not again.
    driver = __RemovalFixture();
    CHECK(description != NULL);
    description->Length = sizeof(*description);
    __UsbDevice(__REGISTRANT, UUID_INVALID);
    CHECK(DmDeviceCreate(description, 0, &g_registrant, &id) == OS_EOK);
    __Bind(id, driver);
    __EndProcess(driver);
    __CheckRegistrantTold(id);
    __CheckClientsTold(id);
    CHECK(__Unregister(id, __REGISTRANT, DEVICE_UNREGISTER_FLAG_DMA_ENDED) == OS_EOK && g_goneCount == 1);
    __ClearFixture();

    // A lease that is still held means that DMA may run, whatever the bus says.
    driver = __RemovalFixture();
    id = __UsbDevice(__REGISTRANT, UUID_INVALID);
    __Bind(id, driver);
    __EndProcess(driver);
    CHECK(DmDeviceFindLocked(id)->ClientNotice == DmClientNoticeDue);
    DmDeviceFindLocked(id)->DmaLeases = 1;
    CHECK(DmDeviceReleaseDriver(id, DmDmaProofBus) == OS_EOK && g_goneCount == 0);
    DmDeviceFindLocked(id)->DmaLeases = 0;
    CHECK(DmDeviceReleaseDriver(id, DmDmaProofBus) == OS_EOK && g_goneCount == 1);
    // The clients are told once.
    CHECK(DmDeviceReleaseDriver(id, DmDmaProofBus) == OS_EOK && g_goneCount == 1);
    __ClearFixture();
    puts("Driver ended: no second device_update, none without a protocol and none with a lease passed");
}

// Who is not told that a driver has ended.
static void
__TestRegistrantNotTold(void)
{
    struct __TestDriver* driver = __RemovalFixture();
    uuid_t               published = __Device(UUID_INVALID, NULL);
    uuid_t               anonymous = __UsbDevice(0, UUID_INVALID);
    uuid_t               queued = __UsbDevice(__REGISTRANT, UUID_INVALID);
    uuid_t               own = __UsbDevice(driver->Driver->Principal, UUID_INVALID);

    // A device of deviced itself, one of a sender without credentials, one that the
    // driver never got, and one that the driver registered itself.
    __Bind(published, driver);
    __Bind(anonymous, driver);
    __Bind(own, driver);
    DmDeviceFindLocked(queued)->State = DmDeviceDriverRequested;
    CHECK(__RegisterDeviceForDriver(driver->Driver, queued) == OS_EOK);
    __EndProcess(driver);
    CHECK(driver->Driver->State == DmDriverState_EXITED && g_endedCount == 0);
    CHECK(DmDeviceFindLocked(own)->State == DmDeviceNoDriver);
    CHECK(DmDeviceFindLocked(queued)->State == DmDeviceNoDriver);
    __CheckQuiet();
    __ClearFixture();

    // During a system shutdown the devices are left as they are.
    driver = __RemovalFixture();
    __Bind(__UsbDevice(__REGISTRANT, UUID_INVALID), driver);
    CHECK(DmDriversShutdownBegin() == DmShutdownNone);
    __EndProcess(driver);
    CHECK(driver->Driver->State == DmDriverState_EXITED && g_endedCount == 0);
    __ClearFixture();
    puts("Driver ended: a published device, a queued one, one of the driver itself and a shutdown passed");
}

// The registration of the client and the send can fail. Each gives one warning.
static void
__TestRegistrantUnreachable(void)
{
    struct __TestDriver* driver = __RemovalFixture();
    uuid_t               id;

    // The device works without the event.
    g_failRegisterClient = 1;
    id = __UsbDevice(__REGISTRANT, UUID_INVALID);
    CHECK(__CountLevel(OSSYSLOGLEVEL_WARNING) == 1 && DmDeviceFindLocked(id)->RegistrantClient == GRACHT_CONN_INVALID);
    __Bind(id, driver);
    __EndProcess(driver);
    CHECK(g_endedCount == 0 && __CountLevel(OSSYSLOGLEVEL_WARNING) == 2);
    CHECK(__Unregister(id, __REGISTRANT, 0) == OS_EOK);
    __ClearFixture();

    driver = __RemovalFixture();
    id = __UsbDevice(__REGISTRANT, UUID_INVALID);
    __Bind(id, driver);
    g_failEnded = 1;
    __EndProcess(driver);
    CHECK(g_endedCount == 1 && __CountLevel(OSSYSLOGLEVEL_WARNING) == 1);
    CHECK(DmDeviceFindLocked(id)->State == DmDeviceNoDriver);
    __ClearFixture();
    puts("Driver ended: a client that cannot be registered and a failed send passed");
}

static uuid_t g_innerDevice;

// The registering process removes the second device of the ended driver, before the
// exit job has reached it. A hub with another hub behind it is such a case.
static void
__RemoveInnerInSleep(void)
{
    if (g_innerDevice != UUID_INVALID) {
        uuid_t id = g_innerDevice;

        g_innerDevice = UUID_INVALID;
        CHECK(DmDeviceFindLocked(id)->State == DmDeviceDriverRequested);
        CHECK(__Unregister(id, __REGISTRANT, DEVICE_UNREGISTER_FLAG_DMA_ENDED) == OS_EOK);
        CHECK(DmDeviceFindLocked(id) == NULL);
    }
    if (g_openRequest != NULL) {
        DmDeviceRequestRelease(g_openRequest);
        g_openRequest = NULL;
    }
}

static void
__TestRemovalBeforeExitJob(void)
{
    struct __TestDriver* driver = __RemovalFixture();
    uuid_t               outer = __UsbDevice(__REGISTRANT, UUID_INVALID);
    uuid_t               inner = __UsbDevice(__REGISTRANT, UUID_INVALID);

    __Bind(outer, driver);
    __Bind(inner, driver);
    // The request holds the exit job up at the first device.
    CHECK(DmDeviceRequestAcquire(outer, &g_openRequest) == OS_EOK);
    g_innerDevice = inner;
    g_sleepHook = __RemoveInnerInSleep;
    __EndProcess(driver);
    // The ended driver was not asked, and nobody handled the device a second time.
    CHECK(g_asked == 0 && DmDeviceFindLocked(outer)->State == DmDeviceNoDriver);
    __CheckClientsTold(inner);
    __CheckRegistrantTold(outer);
    __CheckQuiet();
    g_sleepHook = NULL;
    __ClearFixture();
    puts("Driver ended: a device that is removed before the exit job reaches it passed");
}

// Any process can register a device of another kind than USB. The DMA of such a
// device counts as ended without a proof of its bus, but a removal still tells no
// client.
static void
__TestToldForEveryKind(void)
{
    struct __TestDriver* driver = __RemovalFixture();
    Device_t*            description = calloc(1, sizeof(*description));
    uuid_t               id;

    CHECK(description != NULL);
    description->Length = sizeof(*description);
    CHECK(DmDeviceCreate(description, 0, &g_registrant, &id) == OS_EOK);
    CHECK(DmDeviceFindLocked(id)->Kind == DmDeviceDescriptionGeneric);
    __Bind(id, driver);
    // The same device gets the event when its driver ends (__DmaHasEnded).
    CHECK(__DmaHasEnded(DmDeviceDescriptionGeneric, OS_EOK, DmDmaProofLease));
    CHECK(__Unregister(id, __REGISTRANT, DEVICE_UNREGISTER_FLAG_DMA_ENDED) == OS_EOK);
    CHECK(g_asked == 1 && g_devices.count == 0);
    __CheckClientsTold(id);

    // Without the proof of the bus nobody is told, also when the driver has no
    // DMA lease.
    description = calloc(1, sizeof(*description));
    CHECK(description != NULL);
    description->Length = sizeof(*description);
    CHECK(DmDeviceCreate(description, 0, &g_registrant, &id) == OS_EOK);
    __Bind(id, driver);
    CHECK(__Unregister(id, __REGISTRANT, 0) == OS_EOK && g_asked == 2 && g_goneCount == 1);

    // No client knows a device whose driver announced no protocol.
    id = __UsbDevice(__REGISTRANT, UUID_INVALID);
    DmDeviceFindLocked(id)->DriverId = driver->Driver->Handle;
    DmDeviceFindLocked(id)->DriverPrincipal = driver->Driver->Principal;
    CHECK(__RegisterDeviceForDriver(driver->Driver, id) == OS_EOK);
    CHECK(__Unregister(id, __REGISTRANT, DEVICE_UNREGISTER_FLAG_DMA_ENDED) == OS_EOK && g_asked == 3);
    CHECK(g_goneCount == 1 && g_devices.count == 0);
    __CheckQuiet();
    __ClearFixture();
    puts("Removal: clients are told about every kind of device, never without the proof or a protocol passed");
}

static uuid_t g_toldDevice;

// The event leaves while the device is still registered, after the answer of the
// driver.
static void
__CheckTold(uuid_t deviceId)
{
    CHECK(deviceId == g_toldDevice && g_asked == 1 && __NowMs() == g_current->AskedAtMs + 200);
    CHECK(DmDeviceFindLocked(deviceId) != NULL && DmDeviceFindLocked(deviceId)->State == DmDeviceRemoving);
}

// The order of the event, an event that cannot be sent, and a DMA lease that is
// still held when the registering process says that the DMA has ended.
static void
__TestClientsTold(void)
{
    struct __TestDriver* driver = __RemovalFixture();
    struct __ExitDevice* exitDevice;

    g_toldDevice = __UsbDevice(__REGISTRANT, UUID_INVALID);
    __Bind(g_toldDevice, driver);
    driver->Answer = __TestAnswerLater;
    driver->Result = OS_EOK;
    driver->DelayMs = 200;
    g_goneHook = __CheckTold;
    CHECK(__Unregister(g_toldDevice, __REGISTRANT, DEVICE_UNREGISTER_FLAG_DMA_ENDED) == OS_EOK);
    __CheckClientsTold(g_toldDevice);
    __CheckQuiet();
    g_goneHook = NULL;
    __ClearFixture();

    driver = __RemovalFixture();
    g_toldDevice = __UsbDevice(__REGISTRANT, UUID_INVALID);
    __Bind(g_toldDevice, driver);
    g_failGone = 1;
    CHECK(__Unregister(g_toldDevice, __REGISTRANT, DEVICE_UNREGISTER_FLAG_DMA_ENDED) == OS_EOK);
    CHECK(g_devices.count == 0 && __CountLevel(OSSYSLOGLEVEL_WARNING) == 1);
    __ClearFixture();

    __ExitFixture();
    (void)__ExitDriver("exit-held", 0x7011, 517, __ExitPrincipal(17), 1, 918);
    exitDevice = &g_exitDevices[0];
    __ExitLease(exitDevice, __EXIT_LEASE_NEVER);
    exitDevice->LeaseHeld = 1;
    // The fake of the DMA events expects the state of a driver that has ended.
    DmDeviceFindLocked(exitDevice->Id)->State = DmDeviceDriverEnded;
    CHECK(DmDeviceReleaseDriver(exitDevice->Id, DmDmaProofBus) == OS_EOK);
    CHECK(g_goneCount == 0 && exitDevice->Lost == 1);
    __ClearFixture();
    puts("Removal: clients are told after the driver answered and before the record goes, "
         "not with a lease held passed");
}

// The last device ID is given out once, and no ID after it.
static void
__TestLastDeviceId(void)
{
    uuid_t    next;
    uuid_t    id;
    Device_t* device;

    (void)__RemovalFixture();
    next = g_nextDeviceId;
    g_nextDeviceId = UINT32_MAX;
    CHECK(__UsbDevice(__REGISTRANT, UUID_INVALID) == UINT32_MAX);

    device = calloc(1, sizeof(*device));
    CHECK(device != NULL);
    device->Length = sizeof(*device);
    for (unsigned int i = 0; i < 2; i++) {
        CHECK(DmDeviceCreate(device, 0, &g_registrant, &id) == OS_EOVERFLOW && id == UUID_INVALID);
    }
    free(device);
    CHECK(g_devices.count == 1 && __CountLevel(OSSYSLOGLEVEL_ERROR) == 2);
    CHECK(__Unregister(UINT32_MAX, __REGISTRANT, 0) == OS_EOK);
    __ClearFixture();
    g_nextDeviceId = next;
    puts("Removal: the last device ID is given out once, then devices are refused passed");
}

// The exit job has cleaned the device up before the removal starts. The removal
// runs none of its steps again: the bus undoes the driver's state once. No device
// of another process has bus operations today, so the test gives a bus device a
// registering process.
static void
__TestRemovalAfterExitJob(void)
{
    struct __ExitDevice* exitDevice;

    __ExitFixture();
    g_asked = 0;
    (void)__ExitDriver("exit-first", 0x7010, 516, __ExitPrincipal(16), 1, 917);
    exitDevice = &g_exitDevices[0];
    DmDeviceFindLocked(exitDevice->Id)->RegistrantPrincipal = __REGISTRANT;
    DmDeviceFindLocked(exitDevice->Id)->RegistrantClient = __REGISTRANT_CLIENT;
    (void)__UsbDevice(__REGISTRANT, UUID_INVALID);
    __DeliverExit(516, __ExitPrincipal(16), 0, 0);
    __RunQueuedJobs();
    CHECK(exitDevice->Lost == 1 && g_goneCount == 1);

    // The DMA record belongs to the test, so the removal must not free it.
    g_dmDmaState.Devices = NULL;
    CHECK(__Unregister(exitDevice->Id, __REGISTRANT, 0) == OS_EOK);
    CHECK(g_asked == 0 && exitDevice->Lost == 1 && g_goneCount == 1 && g_devices.count == 1);
    __CheckQuiet();
    __ClearFixture();
    puts("Removal: the steps of the exit job do not run a second time passed");
}

static unsigned int g_returnAtSleep;

static void
__ReturnRequestInSleep(void)
{
    if (g_sleeps == g_returnAtSleep) {
        DmDeviceRequestRelease(g_openRequest);
        g_openRequest = NULL;
    }
}

// A request of the driver that still runs in deviced holds the removal up. One
// that never returns keeps the record, as it still uses it.
static void
__TestOpenRequest(void)
{
    struct __TestDriver* driver = __RemovalFixture();
    uuid_t               id = __UsbDevice(__REGISTRANT, UUID_INVALID);
    uint64_t             start;
    char                 text[256];

    __Bind(id, driver);
    CHECK(DmDeviceRequestAcquire(id, &g_openRequest) == OS_EOK);
    g_returnAtSleep = 4;
    g_sleepHook = __ReturnRequestInSleep;
    CHECK(__Unregister(id, __REGISTRANT, 0) == OS_EOK && g_openRequest == NULL && g_sleeps == 4);
    CHECK(g_devices.count == 0);
    __CheckQuiet();
    g_sleepHook = NULL;

    id = __UsbDevice(__REGISTRANT, UUID_INVALID);
    __Bind(id, driver);
    CHECK(DmDeviceRequestAcquire(id, &g_openRequest) == OS_EOK);
    start = __NowMs();
    CHECK(__Unregister(id, __REGISTRANT, 0) == OS_ETIMEOUT && __NowMs() == start + 30000);
    CHECK(DmDeviceFindLocked(id) == g_openRequest && g_openRequest->State == DmDeviceRemoving);
    snprintf(text, sizeof(text), "DmDeviceReleaseDriver: device %u still runs 1 requests after 30000 ms, "
             "it cannot be freed", id);
    __CheckLine(OSSYSLOGLEVEL_ERROR, text);
    CHECK(__CountLevel(OSSYSLOGLEVEL_ERROR) == 1);
    CHECK(__Unregister(id, __REGISTRANT, 0) == OS_EBUSY);
    DmDeviceRequestRelease(g_openRequest);
    __ClearFixture();
    puts("Removal: an open request is waited for, one that never returns keeps the record passed");
}

// During a system shutdown nothing is removed.
static void
__TestShutdown(void)
{
    struct __TestDriver* driver = __RemovalFixture();
    uuid_t               id = __UsbDevice(__REGISTRANT, UUID_INVALID);

    __Bind(id, driver);
    CHECK(DmDriversShutdownBegin() == DmShutdownNone);
    CHECK(__Unregister(id, __REGISTRANT, 0) == OS_EBUSY && g_asked == 0);
    DmDriversShutdownDone();
    CHECK(__Unregister(id, __REGISTRANT, 0) == OS_EBUSY && g_asked == 0);
    CHECK(DmDeviceFindLocked(id)->State == DmDeviceDriverRequested);
    __CheckQuiet();
    __ClearFixture();
    puts("Removal: refused during and after a system shutdown passed");
}

int
main(void)
{
    __TestRemoval();
    __TestRefusals();
    __TestSecondRemoval();
    __TestAnswers();
    __TestWithoutDriver();
    __TestDriverEndsWhileAsked();
    __TestRemovalDuringExitJob();
    __TestRemovalAfterExitJobGaveUp();
    __TestRemovalAfterExitJob();
    __TestDriverEndedFirst();
    __TestNoNotice();
    __TestRegistrantNotTold();
    __TestRegistrantUnreachable();
    __TestRemovalBeforeExitJob();
    __TestToldForEveryKind();
    __TestClientsTold();
    __TestLastDeviceId();
    __TestOpenRequest();
    __TestShutdown();
    return 0;
}
