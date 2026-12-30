// deviced's part of a system shutdown (services/deviced/core/shutdown.c): the
// caller check, the state of the shutdown, the order the drivers stop in, the
// time limits, the errors, and that no driver starts once it has begun.
// Also the exit of a driver process (core/drivers.c, DmHandleDriverExit) and
// the cleanup of its devices (core/devices.c, DmDeviceDriverLost).
// The registry, the driver list and the request handler are the production
// sources. The IPC client, the clock, the controller list, the job queue and
// the kernel's DMA events are doubles.

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

// Vali's log takes "%ms" for a path (mstring_t). In this test a path is a
// plain C string, and the host's printf reads "%m" differently, so the log
// double of the platform suite gets "%s" in its place.
static int
__TestVsnprintf(char* buffer, size_t size, const char* format, va_list arguments)
{
    char         converted[256];
    size_t       length = 0;
    const char*  next = format;

    while (*next != '\0' && length + 1 < sizeof(converted)) {
        if (next[0] == '%' && next[1] == 'm' && next[2] == 's') {
            converted[length++] = '%';
            next += 2;
            continue;
        }
        converted[length++] = *next++;
    }
    converted[length] = '\0';
    return vsnprintf(buffer, size, converted, arguments);
}
#define vsnprintf __TestVsnprintf

// Every deviced source reads the clock of the test. The first one to include
// include/time-point.h is devices.c, whose DmTimeFromNow every later source
// shares, so the clock is replaced before the platform suite is included.
#include <time.h>
static int __TestTimespecGet(struct timespec* time, int base);
#define timespec_get __TestTimespecGet

// Reuse the registry, discovery, transport stubs and lock checks from the platform suite.
#define main __PlatformTestMain
#include "platform_device_test.c"
#undef main

#include <dependency/controller/controller.h>
#include <dependency/owners.h>

// The clock of the test. Every wait sleeps until a time point, and the sleep
// moves the clock there.
static struct timespec g_now;
static unsigned int    g_sleeps;

static int
__TestTimespecGet(struct timespec* time, int base)
{
    CHECK(base == TIME_MONOTONIC);
    *time = g_now;
    return TIME_MONOTONIC;
}

static uint64_t
__NowMs(void)
{
    return (uint64_t)g_now.tv_sec * 1000U + (uint64_t)(g_now.tv_nsec / 1000000L);
}

#define timespec_get __TestTimespecGet
#ifndef REQUEST_WAIT_SOURCE
#define REQUEST_WAIT_SOURCE "../../librt/libddk/system/ipc/request-wait.c"
#endif
#include REQUEST_WAIT_SOURCE
// shutdown.c prepares a power-off through the namespace code in builds with
// ACPI. Only shutdown.c is built that way here: the guard of
// firmware/acpi/namespace.h is taken, so the ACPICA headers stay out, and the
// double below stands in for the AML thread.
#define __FIRMWARE_ACPI_NAMESPACE_H__
oserr_t AcpiNamespacePowerOffPrepare(void);
#define __OSCONFIG_ACPI_SUPPORT
#ifndef SHUTDOWN_SOURCE
#define SHUTDOWN_SOURCE "../../services/deviced/core/shutdown.c"
#endif
#include SHUTDOWN_SOURCE
#undef __OSCONFIG_ACPI_SUPPORT
#undef timespec_get

static oserr_t g_shutdownReply = OS_EUNKNOWN;
static unsigned int g_shutdownReplies;
static int __TestShutdownReply(struct gracht_message* message, oserr_t result);
#define sys_device_shutdown_response __TestShutdownReply
#ifndef REQUESTS_SOURCE
#define REQUESTS_SOURCE "../../services/deviced/core/requests.c"
#endif
#include REQUESTS_SOURCE
#undef sys_device_shutdown_response

// requests.c holds the table of the driver events, so its handler keeps the
// protocol broadcast of DmHandleRegisterProtocol linked. This test never
// reaches it.
gracht_server_t* __crt_get_service_server(void) { return NULL; }
int sys_device_event_protocol_device_all(gracht_server_t* server, const uuid_t deviceId,
                                         const uuid_t driverId, const uint16_t protocolId)
{ (void)server; (void)deviceId; (void)driverId; (void)protocolId; abort(); }

// The device_update events that deviced broadcasts, in order. A test can run a
// hook in each, and can make one fail.
static uuid_t       g_goneDevices[8];
static unsigned int g_goneCount;
static int          g_failGone;
static void         (*g_goneHook)(uuid_t deviceId);

int
sys_device_event_device_update_all(gracht_server_t* server, const uuid_t deviceId, const uint8_t connected)
{
    (void)server;
    // The event is sent like protocol_device: under the registry lock alone.
    CHECK(g_depth == 1 && g_locks[0] == &g_dmDevicesLock);
    CHECK(connected == 0);
    CHECK(g_goneCount < sizeof(g_goneDevices) / sizeof(g_goneDevices[0]));
    g_goneDevices[g_goneCount++] = deviceId;
    if (g_goneHook != NULL) {
        g_goneHook(deviceId);
    }
    if (g_failGone) {
        g_failGone = 0;
        return -1;
    }
    return 0;
}

// The driver_ended events that deviced sends to one client, in order. A test can
// make one fail, and can make the registration of a client fail.
struct __EndedEvent {
    gracht_conn_t Client;
    uuid_t        DeviceId;
};

static struct __EndedEvent g_endedEvents[8];
static unsigned int        g_endedCount;
static int                 g_failEnded;
static gracht_conn_t       g_registeredClients[8];
static unsigned int        g_registeredClientCount;
static int                 g_failRegisterClient;

int
sys_device_event_driver_ended_single(gracht_server_t* server, const gracht_conn_t client, const uuid_t deviceId)
{
    unsigned int i = 0;

    (void)server;
    // The job of the driver's exit sends it with no lock held.
    CHECK(g_depth == 0);
    // gracht only sends an event to a client that was registered.
    while (i < g_registeredClientCount && g_registeredClients[i] != client) {
        i++;
    }
    CHECK(i < g_registeredClientCount);
    CHECK(g_endedCount < sizeof(g_endedEvents) / sizeof(g_endedEvents[0]));
    g_endedEvents[g_endedCount++] = (struct __EndedEvent) { client, deviceId };
    if (g_failEnded) {
        g_failEnded = 0;
        return -1;
    }
    return 0;
}

int
gracht_server_register_client(const struct gracht_message* message)
{
    if (g_failRegisterClient) {
        g_failRegisterClient = 0;
        errno = ENOMEM;
        return -1;
    }
    for (unsigned int i = 0; i < g_registeredClientCount; i++) {
        if (g_registeredClients[i] == message->client) {
            return 0;
        }
    }
    CHECK(g_registeredClientCount < sizeof(g_registeredClients) / sizeof(g_registeredClients[0]));
    g_registeredClients[g_registeredClientCount++] = message->client;
    return 0;
}

static int
__TestShutdownReply(struct gracht_message* message, oserr_t result)
{
    (void)message;
    g_shutdownReply = result;
    g_shutdownReplies++;
    return 0;
}

// The cleanup after a driver's exit sleeps between its looks at the device.
// A test can run a hook in each sleep, and can set the most sleeps it allows
// (0 is no limit), so a wait without a bound fails a check instead of
// running for ever.
static void         (*g_sleepHook)(void);
static unsigned int g_sleepLimit;

int
usched_job_sleep(const struct timespec* until)
{
    // A wait sleeps only while its deadline is ahead, so every sleep moves
    // the clock forward. A sleep to the present would never end the wait.
    CHECK(DmTimeBefore(&g_now, until));
    CHECK(g_sleepLimit == 0 || g_sleeps < g_sleepLimit);
    g_now = *until;
    g_sleeps++;
    if (g_sleepHook != NULL) {
        g_sleepHook();
    }
    return 0;
}

// The controller list. The shutdown must ask it under the dependency lock.
static uuid_t       g_controllerHandles[4];
static unsigned int g_controllerCount;
static int          g_dependencyLocked;

void DmDependencyLock(void) { CHECK(!g_dependencyLocked && g_depth == 0); g_dependencyLocked = 1; }
void DmDependencyUnlock(void) { CHECK(g_dependencyLocked); g_dependencyLocked = 0; }

int
DmControllerServedBy(uuid_t driverHandle)
{
    CHECK(g_dependencyLocked);
    for (unsigned int i = 0; i < g_controllerCount; i++) {
        if (g_controllerHandles[i] == driverHandle) {
            return 1;
        }
    }
    return 0;
}

// How a test driver answers its stop request.
enum __TestAnswer {
    __TestAnswerNow = 0,  // answers Result at once
    __TestAnswerLater,    // answers Result after DelayMs
    __TestAnswerNever,    // never answers
    __TestAnswerSendFails,
    __TestAnswerTransportFails,
    __TestAnswerUndecodable
};

struct __TestDriver {
    struct __DmDriver* Driver;
    enum __TestAnswer  Answer;
    oserr_t            Result;
    uint64_t           DelayMs;
    uint64_t           AskedAtMs;
    uint64_t           FinishedAtMs;
    unsigned int       Asked;
};

static struct __TestDriver g_testDrivers[8];
static unsigned int        g_testDriverCount;
static uuid_t              g_stopOrder[16];
static unsigned int        g_stopCount;

// The power-off preparation: how often it ran, how many drivers had stopped
// when it ran, and what it answers.
static unsigned int        g_prepareCount;
static unsigned int        g_prepareStops;
static oserr_t             g_prepareResult;
static struct __TestDriver* g_current;
static unsigned int        g_abandoned;
static void              (*g_stopHook)(void);

static struct __TestDriver*
__FindTestDriver(uuid_t handle)
{
    for (unsigned int i = 0; i < g_testDriverCount; i++) {
        if (g_testDrivers[i].Driver->Handle == handle) {
            return &g_testDrivers[i];
        }
    }
    return NULL;
}

int
ctt_driver_stop(gracht_client_t* client, struct gracht_message_context* context)
{
    struct vali_link_message* message = (struct vali_link_message*)context;
    struct __TestDriver*      driver;

    (void)client;
    // No lock is held while a driver is asked, so deviced keeps serving the
    // requests the driver makes while it stops.
    CHECK(g_depth == 0 && !g_dependencyLocked);
    driver = __FindTestDriver(message->address.Data.GlobalHandleID);
    CHECK(driver != NULL);
    CHECK(g_stopCount < sizeof(g_stopOrder) / sizeof(g_stopOrder[0]));
    g_stopOrder[g_stopCount++] = driver->Driver->Handle;
    driver->Asked++;
    driver->AskedAtMs = __NowMs();
    if (g_current != NULL) {
        g_current->FinishedAtMs = driver->AskedAtMs;
    }
    g_current = driver;
    if (g_stopHook != NULL) {
        void (*hook)(void) = g_stopHook;
        g_stopHook = NULL;
        hook();
    }
    return driver->Answer == __TestAnswerSendFails ? -1 : 0;
}

int
gracht_client_get_status(gracht_client_t* client, struct gracht_message_context* context)
{
    (void)client;
    (void)context;
    CHECK(g_current != NULL);
    switch (g_current->Answer) {
        case __TestAnswerNow:
        case __TestAnswerUndecodable:
            return GRACHT_MESSAGE_COMPLETED;
        case __TestAnswerLater:
            return __NowMs() >= g_current->AskedAtMs + g_current->DelayMs ?
                GRACHT_MESSAGE_COMPLETED : GRACHT_MESSAGE_INPROGRESS;
        case __TestAnswerTransportFails:
            return GRACHT_MESSAGE_ERROR;
        default:
            return GRACHT_MESSAGE_INPROGRESS;
    }
}

int
gracht_client_abandon(gracht_client_t* client, struct gracht_message_context* context)
{
    (void)client;
    (void)context;
    g_abandoned++;
    return 0;
}

int
ctt_driver_stop_result(gracht_client_t* client, struct gracht_message_context* context, oserr_t* result)
{
    (void)client;
    (void)context;
    CHECK(g_current != NULL);
    if (g_current->Answer == __TestAnswerUndecodable) {
        return -1;
    }
    *result = g_current->Result;
    return 0;
}

static const struct gracht_security_context g_powerCaller = {
    GRACHT_SECURITY_KERNEL, 0x55, CAPABILITY_POWER_CONTROL
};
static const struct gracht_security_context g_otherCaller = {
    GRACHT_SECURITY_KERNEL, 0x56, CAPABILITY_SYSLOG_READ
};

static void
__ResetFixture(void)
{
    DmDevicesInitialize();
    usched_mtx_init(&g_driversLock, USCHED_MUTEX_PLAIN);
    usched_mtx_init(&g_startedDriversLock, USCHED_MUTEX_PLAIN);
    g_shutdownState = DmShutdownNone;
    g_refusedStarts = 0;
    g_now.tv_sec = 1000;
    g_now.tv_nsec = 0;
    g_sleeps = 0;
    g_controllerCount = 0;
    g_testDriverCount = 0;
    g_stopCount = 0;
    g_prepareCount = 0;
    g_prepareStops = 0;
    g_prepareResult = OS_EOK;
    g_current = NULL;
    g_abandoned = 0;
    g_stopHook = NULL;
    g_diagnosticCount = 0;
    g_recordNotices = 0;
    g_queuedJobCount = 0;
    g_endedCount = 0;
    g_failEnded = 0;
    g_registeredClientCount = 0;
    g_failRegisterClient = 0;
    g_sleepHook = NULL;
    g_sleepLimit = 0;
    g_dmaDrainHook = NULL;
    g_spawnHook = NULL;
    g_spawnProcess = 99;
    g_spawnPrincipal = 0x123456780000002aULL;
}

// A device in the registry, with the driver it is assigned to (or none).
static uuid_t
__Device(uuid_t parent, struct __TestDriver* driver)
{
    Device_t* device = calloc(1, sizeof(*device));
    uuid_t    id;

    CHECK(device != NULL);
    device->Length = sizeof(*device);
    device->ParentId = parent;
    device->Identification.Description = strdup("shutdown test device");
    CHECK(DmDeviceCreate(device, 0, 0, &id) == OS_EOK);
    if (driver != NULL) {
        DmDeviceFindLocked(id)->DriverId = driver->Driver->Handle;
    }
    return id;
}

// A driver that has reported its endpoint. The drivers report in the order
// they are made, which is their start order.
static struct __TestDriver*
__StartedDriver(const char* path, uuid_t handle)
{
    struct __TestDriver* test;
    struct __DmDriver*   driver;

    CHECK(g_testDriverCount < sizeof(g_testDrivers) / sizeof(g_testDrivers[0]));
    driver = __Driver("driver:\n  compatibles: [\"test,shutdown\"]\n", path, 0);
    driver->State = DmDriverState_LOADING;
    driver->Process = 90 + driver->Id;
    driver->Principal = 0x1234567800000100ULL + driver->Id;
    DmHandleNotify(driver->Principal, driver->Id, handle);
    CHECK(driver->State == DmDriverState_AVAILABLE && driver->Handle == handle);

    test = &g_testDrivers[g_testDriverCount++];
    memset(test, 0, sizeof(*test));
    test->Driver = driver;
    test->Answer = __TestAnswerNow;
    test->Result = OS_EOK;
    return test;
}

static void
__Controller(struct __TestDriver* driver)
{
    g_controllerHandles[g_controllerCount++] = driver->Driver->Handle;
}

static void
__CheckOrder(const struct __TestDriver* const* expected, unsigned int count)
{
    CHECK(g_stopCount == count);
    for (unsigned int i = 0; i < count; i++) {
        if (g_stopOrder[i] != expected[i]->Driver->Handle) {
            printf("stop %u went to driver %u, expected %u\n", i, g_stopOrder[i], expected[i]->Driver->Handle);
            CHECK(0);
        }
    }
}

// Whether deviced logged that a driver did not stop, with the error.
static int
__HasStopFailure(const char* path, oserr_t error)
{
    char text[128];

    snprintf(text, sizeof(text), "(%s) did not stop: %u", path, error);
    return __HasDiagnostic(OSSYSLOGLEVEL_WARNING, text);
}

static int
__HasShutdownResult(oserr_t result)
{
    char text[128];

    snprintf(text, sizeof(text), "DmShutdown: every started driver was asked to stop: %u", result);
    return __HasDiagnostic(OSSYSLOGLEVEL_WARNING, text);
}

// Takes every device and driver of a case away again.
static void
__ClearFixture(void)
{
    // The DMA records of the exit tests belong to the test, and removal must
    // not ask the kernel about them.
    g_dmDmaState.Devices = NULL;
    while (g_devices.head != NULL) {
        DmDevice_t* device = g_devices.tail->value;
        CHECK(DmDeviceDestroy(device->Device->Id) == OS_EOK);
    }
    while (g_startedDrivers.head != NULL) {
        list_remove(&g_startedDrivers, g_startedDrivers.head);
    }
    while (g_drivers.head != NULL) {
        struct __DmDriver* driver = g_drivers.head->value;
        list_remove(&g_drivers, &driver->ListHeader);
        __DestroyTestDriver(driver);
    }
    CHECK(g_depth == 0 && !g_dependencyLocked);
}

// Drivers of devices below other devices stop first, the GPIO and clock
// controllers last, and drivers with no order between them in reverse start
// order.
static void
__TestOrder(void)
{
    struct __TestDriver* firmware;
    struct __TestDriver* host;
    struct __TestDriver* sd;
    struct __TestDriver* storage;
    struct __TestDriver* input;
    struct __TestDriver* gpio;
    uuid_t               top;
    uuid_t               hostDevice;

    __ResetFixture();
    // The SD host starts first, so only the controller rule puts it before
    // the controllers. The expander starts before the USB host, so a loop
    // between the two would let the USB host go first.
    sd = __StartedDriver("sdhci", 801);
    firmware = __StartedDriver("rpi-firmware", 802);
    gpio = __StartedDriver("gpio-below-usb", 803);
    host = __StartedDriver("xhci", 804);
    storage = __StartedDriver("msd", 805);
    input = __StartedDriver("hid", 806);

    // The firmware and the GPIO expander work as controllers. The expander's
    // device is below the USB host's device, so it must stop before the USB
    // host, even though the USB host is an ordinary driver.
    top = __Device(UUID_INVALID, NULL);
    (void)__Device(top, firmware);
    hostDevice = __Device(top, host);
    (void)__Device(top, sd);
    (void)__Device(hostDevice, storage);
    (void)__Device(hostDevice, input);
    (void)__Device(hostDevice, gpio);
    __Controller(firmware);
    __Controller(gpio);

    CHECK(DmShutdown(&g_powerCaller, OSSYSTEMPOWER_REBOOT) == OS_EOK);
    {
        const struct __TestDriver* expected[] = { input, storage, sd, gpio, host, firmware };
        __CheckOrder(expected, 6);
    }
    CHECK(g_shutdownState == DmShutdownDone);
    CHECK(!__HasDiagnostic(OSSYSLOGLEVEL_WARNING, "wait for each other in a loop"));
    CHECK(__HasShutdownResult(OS_EOK));
    __ClearFixture();
    puts("Shutdown order: children before parents, controllers last, the rest in reverse start order passed");
}

// A device that deviced serves itself, such as a PCI bridge, sits between two
// drivers. The lower driver still stops first.
static void
__TestOrderThroughDeviceWithoutDriver(void)
{
    struct __TestDriver* lower;
    struct __TestDriver* upper;
    uuid_t               upperDevice;
    uuid_t               bridge;

    __ResetFixture();
    lower = __StartedDriver("nvme", 811);
    upper = __StartedDriver("host", 812);
    upperDevice = __Device(UUID_INVALID, upper);
    bridge = __Device(upperDevice, NULL);
    (void)__Device(bridge, lower);

    CHECK(DmShutdown(&g_powerCaller, OSSYSTEMPOWER_REBOOT) == OS_EOK);
    {
        const struct __TestDriver* expected[] = { lower, upper };
        __CheckOrder(expected, 2);
    }
    __ClearFixture();
    puts("Shutdown order: a device without a driver between two drivers passed");
}

struct __TestLinks {
    uuid_t       Pairs[8][2];
    unsigned int Count;
};

static void
__CollectLink(void* context, uuid_t driverHandle, uuid_t parentDriverHandle)
{
    struct __TestLinks* links = context;

    CHECK(g_depth == 1 && g_locks[0] == &g_dmDevicesLock);
    CHECK(links->Count < 8);
    links->Pairs[links->Count][0] = driverHandle;
    links->Pairs[links->Count][1] = parentDriverHandle;
    links->Count++;
}

// A driver that serves a device and a device below it, such as a USB hub
// driver with a hub behind a hub, gives no link to itself. Every driver
// further up is reported, also past a device without a driver.
static void
__TestLinks(void)
{
    struct __TestLinks   links = { { { 0 } }, 0 };
    struct __TestDriver* hub;
    struct __TestDriver* host;
    uuid_t               hostDevice;
    uuid_t               bridge;
    uuid_t               outer;

    __ResetFixture();
    host = __StartedDriver("host", 851);
    hub = __StartedDriver("hub", 852);
    hostDevice = __Device(UUID_INVALID, host);
    bridge = __Device(hostDevice, NULL);
    outer = __Device(bridge, hub);
    (void)__Device(outer, hub);

    DmDevicesDriverLinks(__CollectLink, &links);
    CHECK(links.Count == 2);
    for (unsigned int i = 0; i < links.Count; i++) {
        CHECK(links.Pairs[i][0] == 852 && links.Pairs[i][1] == 851);
    }
    __ClearFixture();
    puts("Shutdown links: no link of a driver to itself, links past a device without a driver passed");
}

static void
__CheckFinishedAt(const struct __TestDriver* driver, uint64_t startMs, uint64_t afterMs)
{
    if (driver->FinishedAtMs != startMs + afterMs) {
        printf("driver %u finished after %llu ms, expected %llu ms\n", driver->Driver->Handle,
               (unsigned long long)(driver->FinishedAtMs - startMs), (unsigned long long)afterMs);
        CHECK(0);
    }
}

// A driver that does not answer gets 30 seconds, and the next one is asked.
// All drivers together get 120 seconds, and a driver reached after that is not
// asked. The answer is the first error.
static void
__TestTimeLimits(void)
{
    struct __TestDriver* drivers[6];
    uint64_t             startMs;

    __ResetFixture();
    // Started last stops first, so drivers[5] is asked first.
    for (unsigned int i = 0; i < 6; i++) {
        char path[16];

        snprintf(path, sizeof(path), "slow-%u", i);
        drivers[i] = __StartedDriver(path, 821 + i);
        drivers[i]->Answer = __TestAnswerNever;
    }
    drivers[5]->Answer = __TestAnswerLater;
    drivers[5]->DelayMs = 25000;
    startMs = __NowMs();

    CHECK(DmShutdown(&g_powerCaller, OSSYSTEMPOWER_REBOOT) == OS_ETIMEOUT);
    {
        const struct __TestDriver* expected[] = { drivers[5], drivers[4], drivers[3], drivers[2], drivers[1] };
        __CheckOrder(expected, 5);
    }
    // 25 s for the slow answer, then 30 s for each of three drivers that do
    // not answer, then the last 5 s of the 120 s. The first driver is not asked.
    __CheckFinishedAt(drivers[5], startMs, 25000);
    __CheckFinishedAt(drivers[4], startMs, 55000);
    __CheckFinishedAt(drivers[3], startMs, 85000);
    __CheckFinishedAt(drivers[2], startMs, 115000);
    CHECK(__NowMs() == startMs + 120000);
    CHECK(drivers[0]->Asked == 0);
    // Each request that ran out of time is forgotten by the IPC client.
    CHECK(g_abandoned == 4);
    CHECK(__HasDiagnostic(OSSYSLOGLEVEL_WARNING, "is not asked, the 120000 ms for all drivers have passed"));
    CHECK(__HasStopFailure("slow-4", OS_ETIMEOUT));
    CHECK(__HasShutdownResult(OS_ETIMEOUT));
    __ClearFixture();
    puts("Shutdown time limits: 30 s per driver, 120 s for all passed");
}

// A driver that answers an error, one that cannot be reached and one whose
// answer does not decode do not keep the others from being asked. The answer
// is the first of the errors.
static void
__TestErrors(void)
{
    struct __TestDriver* failing;
    struct __TestDriver* unreachable;
    struct __TestDriver* broken;
    struct __TestDriver* lost;
    struct __TestDriver* fine;

    __ResetFixture();
    fine = __StartedDriver("fine", 831);
    lost = __StartedDriver("lost", 832);
    broken = __StartedDriver("broken", 833);
    unreachable = __StartedDriver("unreachable", 834);
    failing = __StartedDriver("failing", 835);
    failing->Result = OS_EDEVFAULT;
    unreachable->Answer = __TestAnswerSendFails;
    broken->Answer = __TestAnswerUndecodable;
    lost->Answer = __TestAnswerTransportFails;

    CHECK(DmShutdown(&g_powerCaller, OSSYSTEMPOWER_REBOOT) == OS_EDEVFAULT);
    {
        const struct __TestDriver* expected[] = { failing, unreachable, broken, lost, fine };
        __CheckOrder(expected, 5);
    }
    CHECK(__HasStopFailure("failing", OS_EDEVFAULT));
    CHECK(__HasStopFailure("unreachable", OS_ECONNABORTED));
    CHECK(__HasStopFailure("broken", OS_EPROTOCOL));
    CHECK(__HasStopFailure("lost", OS_ECONNABORTED));
    CHECK(!__HasDiagnostic(OSSYSLOGLEVEL_WARNING, "(fine) did not stop"));
    CHECK(__HasShutdownResult(OS_EDEVFAULT));
    // Only the request that failed in the transport is forgotten.
    CHECK(g_abandoned == 1 && g_sleeps == 0);
    __ClearFixture();
    puts("Shutdown errors: the first error is answered and every driver is asked passed");
}

static void
__RequestDuringShutdown(void)
{
    CHECK(DmShutdown(&g_powerCaller, OSSYSTEMPOWER_REBOOT) == OS_EBUSY);
}

// A caller without POWER_CONTROL is refused and changes nothing. A request
// while the shutdown runs gets OS_EBUSY, one after it gets OS_EOK, and neither
// asks a driver again.
static void
__TestState(void)
{
    struct gracht_message message = { 0 };
    struct __TestDriver*  first;
    struct __TestDriver*  second;

    __ResetFixture();
    first = __StartedDriver("first", 841);
    second = __StartedDriver("second", 842);

    CHECK(DmShutdown(&g_otherCaller, OSSYSTEMPOWER_REBOOT) == OS_EPERMISSIONS);
    CHECK(DmShutdown(NULL, OSSYSTEMPOWER_REBOOT) == OS_EPERMISSIONS);
    CHECK(g_stopCount == 0 && g_shutdownState == DmShutdownNone);
    CHECK(__HasDiagnostic(OSSYSLOGLEVEL_WARNING, "DmShutdown: refused a caller without the power-control capability"));

    // The request handler answers with the result of the shutdown.
    message.security = g_otherCaller;
    sys_device_shutdown_invocation(&message, OSSYSTEMPOWER_REBOOT);
    CHECK(g_shutdownReplies == 1 && g_shutdownReply == OS_EPERMISSIONS);

    g_stopHook = __RequestDuringShutdown;
    message.security = g_powerCaller;
    sys_device_shutdown_invocation(&message, OSSYSTEMPOWER_REBOOT);
    CHECK(g_shutdownReplies == 2 && g_shutdownReply == OS_EOK);
    {
        const struct __TestDriver* expected[] = { second, first };
        __CheckOrder(expected, 2);
    }

    CHECK(DmShutdown(&g_powerCaller, OSSYSTEMPOWER_REBOOT) == OS_EOK);
    sys_device_shutdown_invocation(&message, OSSYSTEMPOWER_REBOOT);
    CHECK(g_shutdownReplies == 3 && g_shutdownReply == OS_EOK);
    CHECK(g_stopCount == 2);
    __ClearFixture();
    puts("Shutdown state: refused caller, busy while running, done after passed");
}

// Once the shutdown has begun, a device whose driver does not run yet gets no
// driver. The first refusal is a warning, later ones are not.
static void
__TestNoStartAfterShutdown(void)
{
    struct DmPublicationGroup group = { 0 };
    struct __DmDriver*        driver;
    uuid_t                    deviceId = UUID_INVALID;
    unsigned int              spawns;
    unsigned int              warnings = 0;

    __ResetFixture();
    CHECK(DmShutdown(&g_powerCaller, OSSYSTEMPOWER_REBOOT) == OS_EOK);
    CHECK(g_shutdownState == DmShutdownDone);

    __RegisterMatchingBus(&group, 0x5678, &deviceId);
    CHECK(DmPublicationFinish(&group) == OS_EOK);
    CHECK(DmPublicationPrepareDma(&group) == OS_EOK);
    driver = __Driver("driver:\n  vendors:\n  - 0x1234:\n    - 0x5678\n", "late-driver", 0);
    spawns = g_spawns;
    g_diagnosticCount = 0;
    CHECK(DmPublicationEnableBinding(&group) == OS_EOK);
    DmDeviceRefreshDrivers();
    DmDeviceRefreshDrivers();
    CHECK(g_spawns == spawns && driver->State == DmDriverState_NOTLOADED);
    CHECK(driver->Devices.count == 0);
    for (unsigned int i = 0; i < g_diagnosticCount; i++) {
        if (strstr(g_diagnostics[i].Text, "is not started, the system is shutting down") != NULL) {
            warnings++;
        }
    }
    CHECK(warnings == 1 && g_refusedStarts >= 2);

    CHECK(DmPublicationRemove(&group) == OS_EOK);
    __ClearFixture();
    puts("Shutdown: no driver starts once the shutdown has begun passed");
}

oserr_t
AcpiNamespacePowerOffPrepare(void)
{
    // The drivers are asked under the shutdown state, and the preparation
    // runs after the last one, before the state is done.
    CHECK(g_shutdownState == DmShutdownRunning);
    g_prepareCount++;
    g_prepareStops = g_stopCount;
    return g_prepareResult;
}

// The kind of the shutdown: an unknown kind is refused before anything
// happens, a power-off prepares the firmware once after every driver, and a
// reboot prepares nothing.
static void
__TestPowerKind(void)
{
    struct gracht_message message = { 0 };

    __ResetFixture();
    (void)__StartedDriver("first", 851);
    (void)__StartedDriver("second", 852);

    CHECK(DmShutdown(&g_powerCaller, 0) == OS_EINVALPARAMS);
    CHECK(DmShutdown(&g_powerCaller, 3) == OS_EINVALPARAMS);
    CHECK(DmShutdown(&g_otherCaller, 3) == OS_EPERMISSIONS);
    CHECK(g_stopCount == 0 && g_prepareCount == 0 && g_shutdownState == DmShutdownNone);
    CHECK(__HasDiagnostic(OSSYSLOGLEVEL_WARNING, "DmShutdown: refused a shutdown of unknown kind 3"));

    message.security = g_powerCaller;
    sys_device_shutdown_invocation(&message, OSSYSTEMPOWER_OFF);
    CHECK(g_shutdownReply == OS_EOK);
    CHECK(g_stopCount == 2 && g_prepareCount == 1 && g_prepareStops == 2);

    // A request after the shutdown does nothing, whatever its kind.
    CHECK(DmShutdown(&g_powerCaller, OSSYSTEMPOWER_OFF) == OS_EOK);
    CHECK(g_stopCount == 2 && g_prepareCount == 1);
    __ClearFixture();

    __ResetFixture();
    (void)__StartedDriver("first", 853);
    CHECK(DmShutdown(&g_powerCaller, OSSYSTEMPOWER_REBOOT) == OS_EOK);
    CHECK(g_stopCount == 1 && g_prepareCount == 0);
    __ClearFixture();

    // A failed preparation is the answer when every driver stopped.
    __ResetFixture();
    (void)__StartedDriver("first", 854);
    g_prepareResult = OS_EUNKNOWN;
    CHECK(DmShutdown(&g_powerCaller, OSSYSTEMPOWER_OFF) == OS_EUNKNOWN);
    CHECK(g_prepareCount == 1 && g_shutdownState == DmShutdownDone);
    CHECK(__HasDiagnostic(OSSYSLOGLEVEL_ERROR, "DmShutdown: preparing the ACPI power-off failed: "));
    __ClearFixture();
    puts("Shutdown kind: unknown kind refused, power-off prepared after the drivers, reboot not passed");
}

// The exit of a driver process: DmHandleDriverExit in core/drivers.c, and
// DmDeviceDriverLost in core/devices.c for each device of the driver. The
// devices are bus devices whose bus double records DriverLost. A device that
// its driver got also has a DMA record of the test, whose lease the double of
// the kernel's events releases after a number of reads.

// A lease that no event read releases.
#define __EXIT_LEASE_NEVER UINT_MAX

struct __ExitDevice {
    uuid_t            Id;
    uint64_t          Principal;
    DmDmaAttachment_t Dma;
    // Event reads until the idle event releases the lease, or
    // __EXIT_LEASE_NEVER. 0 when no lease is held.
    unsigned int      ReadsLeft;
    unsigned int      Reads;
    unsigned int      Lost;
    // What DriverLost expects: the requests that still run besides the
    // cleanup's own, and whether the lease is still held. Both are only
    // nonzero when a wait ran into its bound.
    unsigned int      Running;
    int               LeaseHeld;
};

static struct DmDmaLease   g_exitLease;
static struct __ExitDevice g_exitDevices[4];
static unsigned int        g_exitDeviceCount;
static uuid_t              g_lostOrder[8];
static unsigned int        g_lostCount;

static const uint64_t g_exitPrincipal = 0x2222222200000031ULL;
static const uint64_t g_otherPrincipal = 0x3333333300000032ULL;

static oserr_t __ExitBusAddReference(void* context) { (void)context; return OS_EOK; }
static void __ExitBusRelease(void* context) { (void)context; }

// Step 4 of DmDeviceDriverLost. Checks that steps 1 to 3 are done for this
// device, that steps 5 and 6 are not, and that no other device is in its cleanup.
static void
__ExitBusDriverLost(void* context)
{
    struct __ExitDevice* exitDevice = context;
    DmDevice_t*          device = DmDeviceFindLocked(exitDevice->Id);

    // No lock of deviced is held: not the registry lock, not the DMA lock
    // and not the lock of the driver list.
    CHECK(g_depth == 0);
    CHECK(device != NULL && device->State == DmDeviceDriverEnded);
    // Step 2: only the cleanup's own request count is left.
    CHECK(device->ActiveRequests == 1 + exitDevice->Running);
    // Step 3: the lease is released and the binding is forgotten. A lease
    // that ran into the bound keeps both.
    if (exitDevice->LeaseHeld) {
        CHECK(exitDevice->Dma.Binding.Lease != NULL);
        CHECK(exitDevice->Dma.Binding.Principal == exitDevice->Principal);
    } else {
        CHECK(exitDevice->Dma.Binding.Lease == NULL && exitDevice->Dma.Binding.Principal == 0);
        CHECK(exitDevice->Dma.Binding.RequestId == 0 && exitDevice->Dma.Binding.Result.Generation == 0);
    }
    // Step 6 has not run: the device keeps its driver and its protocol.
    CHECK(device->DriverId != UUID_INVALID && device->DriverPrincipal == exitDevice->Principal);
    CHECK(device->Protocols.count == 1);

    // The devices are cleaned up one after the other. A device cleaned up
    // before this one is unbound, and the next one has not started.
    for (unsigned int i = 0; i < g_exitDeviceCount; i++) {
        struct __ExitDevice* other = &g_exitDevices[i];
        DmDevice_t*          otherDevice = DmDeviceFindLocked(other->Id);

        if (other == exitDevice || otherDevice == NULL) {
            continue;
        }
        CHECK(otherDevice->State != DmDeviceDriverEnded);
        if (other->Lost != 0) {
            CHECK(otherDevice->DriverId == UUID_INVALID);
        }
    }
    CHECK(g_lostCount < sizeof(g_lostOrder) / sizeof(g_lostOrder[0]));
    g_lostOrder[g_lostCount++] = exitDevice->Id;
    exitDevice->Lost++;
}

static const DmDeviceBusOperations_t g_exitBus = {
    .AddReference = __ExitBusAddReference,
    .Release = __ExitBusRelease,
    .DriverLost = __ExitBusDriverLost
};

// A bus that has nothing to undo.
static const DmDeviceBusOperations_t g_exitQuietBus = {
    .AddReference = __ExitBusAddReference,
    .Release = __ExitBusRelease
};

// The kernel's events of the test's DMA records. Only the device in its
// cleanup has its idle event read. That read releases the lease once
// ReadsLeft reaches zero, as __ReleaseIdleLeases does.
static oserr_t
__ExitDrainEvents(void)
{
    // DmDmaForgetDriver reads the events under the DMA lock alone.
    CHECK(g_depth == 1 && g_locks[0] == &g_dmDmaLock);
    for (unsigned int i = 0; i < g_exitDeviceCount; i++) {
        struct __ExitDevice* exitDevice = &g_exitDevices[i];
        DmDevice_t*          device = DmDeviceFindLocked(exitDevice->Id);

        if (device == NULL || device->State != DmDeviceDriverEnded || exitDevice->Dma.Binding.Lease == NULL) {
            continue;
        }
        // Step 3 starts once step 2 is done.
        CHECK(device->ActiveRequests == 1 + exitDevice->Running);
        exitDevice->Reads++;
        if (exitDevice->ReadsLeft != __EXIT_LEASE_NEVER && --exitDevice->ReadsLeft == 0) {
            exitDevice->Dma.Binding.Lease = NULL;
        }
    }
    return OS_EOK;
}

static uint64_t
__ExitPrincipal(unsigned int index)
{
    return g_exitPrincipal + ((uint64_t)index << 8);
}

// A bus device that the driver with the product ID matches.
static struct __ExitDevice*
__ExitBusDevice(unsigned int product, uint64_t principal)
{
    struct DmDeviceRegistration registration = { .Kind = DmDeviceDescriptionBus };
    struct __ExitDevice*        exitDevice;
    BusDevice_t*                description = calloc(1, sizeof(*description));

    CHECK(description != NULL);
    CHECK(g_exitDeviceCount < sizeof(g_exitDevices) / sizeof(g_exitDevices[0]));
    exitDevice = &g_exitDevices[g_exitDeviceCount++];
    memset(exitDevice, 0, sizeof(*exitDevice));
    exitDevice->Principal = principal;
    description->Base.Kind = DeviceDescriptionBus;
    description->Base.Length = sizeof(*description);
    description->Base.VendorId = 0x1234;
    description->Base.ProductId = product;
    description->Base.Identification.Description = strdup("exit test device");
    registration.Description = &description->Base;
    registration.Bus.Operations = &g_exitBus;
    registration.Bus.Context = exitDevice;
    CHECK(DmDeviceCreateWithBus(&registration, DEVICE_REGISTER_FLAG_LOADDRIVER, &exitDevice->Id) == OS_EOK);
    return exitDevice;
}

// Starts a driver through the production lookup for count new bus devices.
// processd answers the spawn with process and principal. With a handle the
// driver reports its endpoint, gets its devices, announces a protocol on each
// and binds DMA for each, which leaves a DMA record with its principal.
static struct __DmDriver*
__ExitDriver(const char* path, unsigned int product, uuid_t process, uint64_t principal,
             unsigned int count, uuid_t handle)
{
    struct __ExitDevice* devices[4];
    struct __DmDriver*   driver;
    char                 yaml[96];
    unsigned int         spawns = g_spawns;

    CHECK(count <= 4);
    snprintf(yaml, sizeof(yaml), "driver:\n  vendors:\n  - 0x1234:\n    - 0x%x\n", product);
    driver = __Driver(yaml, path, 0);
    g_spawnProcess = process;
    g_spawnPrincipal = principal;
    for (unsigned int i = 0; i < count; i++) {
        devices[i] = __ExitBusDevice(product, principal);
    }
    CHECK(g_spawns == spawns + 1 && driver->State == DmDriverState_LOADING);
    CHECK(driver->Process == process && driver->Principal == principal && driver->Devices.count == count);

    if (handle != UUID_INVALID) {
        DmHandleNotify(principal, driver->Id, handle);
        CHECK(driver->State == DmDriverState_AVAILABLE && driver->Handle == handle);
        for (unsigned int i = 0; i < count; i++) {
            DmDevice_t* device = DmDeviceFindLocked(devices[i]->Id);

            CHECK(device->DriverId == handle && device->DriverPrincipal == principal);
            CHECK(__AddProtocolToDevice("exit-test", 0x4321, device) == OS_EOK);
            devices[i]->Dma.Device = devices[i]->Id;
            devices[i]->Dma.Binding.Principal = principal;
            devices[i]->Dma.Binding.RequestId = 7;
            devices[i]->Dma.Binding.Result.Generation = 3;
            devices[i]->Dma.Next = g_dmDmaState.Devices;
            g_dmDmaState.Devices = &devices[i]->Dma;
        }
    }
    g_spawnProcess = 99;
    g_spawnPrincipal = 0x123456780000002aULL;
    return driver;
}

// The driver holds a DMA lease of the device. The cleanup's event reads
// release it on read number reads, or never with __EXIT_LEASE_NEVER.
static void
__ExitLease(struct __ExitDevice* exitDevice, unsigned int reads)
{
    exitDevice->ReadsLeft = reads;
    exitDevice->Dma.Binding.Lease = &g_exitLease;
}

// Clients are told about a device once: after its lease was released and the
// bus undid what the driver set up, and while no other driver can take it.
static void
__ExitCheckGone(uuid_t deviceId)
{
    DmDevice_t* device = DmDeviceFindLocked(deviceId);

    CHECK(device != NULL && device->State == DmDeviceDriverEnded);
    CHECK(device->Protocols.count == 1);
    for (unsigned int i = 0; i < g_exitDeviceCount; i++) {
        if (g_exitDevices[i].Id == deviceId) {
            CHECK(g_exitDevices[i].Dma.Binding.Lease == NULL && !g_exitDevices[i].LeaseHeld);
            CHECK(g_exitDevices[i].Lost == 1);
            return;
        }
    }
    CHECK(0);
}

static void
__ExitFixture(void)
{
    __ResetFixture();
    g_recordNotices = 1;
    g_dmaDrainHook = __ExitDrainEvents;
    g_exitDeviceCount = 0;
    g_lostCount = 0;
    g_goneCount = 0;
    g_failGone = 0;
    g_goneHook = __ExitCheckGone;
}

// The event as processd sends it. The client pump only queues the job, and
// takes no lock for it.
static void
__DeliverExit(uuid_t process, uint64_t principal, int exitCode, uint8_t crashed)
{
    unsigned int depth = g_depth;
    unsigned int queued = g_queuedJobCount;

    g_dmProcessEvents.child_exited(NULL, NULL, process, principal, exitCode, crashed);
    CHECK(g_depth == depth && g_queuedJobCount == queued + 1);
}

// How often deviced logged exactly this line at this level.
static unsigned int
__CountLine(enum OSSysLogLevel level, const char* text)
{
    unsigned int count = 0;

    for (unsigned int i = 0; i < g_diagnosticCount; i++) {
        if (g_diagnostics[i].Level == level && strcmp(g_diagnostics[i].Text, text) == 0) {
            count++;
        }
    }
    return count;
}

static unsigned int
__CountLevel(enum OSSysLogLevel level)
{
    unsigned int count = 0;

    for (unsigned int i = 0; i < g_diagnosticCount; i++) {
        if (g_diagnostics[i].Level == level) {
            count++;
        }
    }
    return count;
}

static void
__CheckLine(enum OSSysLogLevel level, const char* text)
{
    if (__CountLine(level, text) != 1) {
        printf("expected the line once: %s\n", text);
        for (unsigned int i = 0; i < g_diagnosticCount; i++) {
            printf("  logged %i: %s\n", g_diagnostics[i].Level, g_diagnostics[i].Text);
        }
        CHECK(0);
    }
}

// The notice of DmDeviceDriverLost for a bus device.
static void
__CheckUnboundLine(uuid_t id, const char* requests, const char* lease)
{
    char text[256];

    snprintf(text, sizeof(text), "DmDeviceDriverLost: device %u (bus) is unbound: requests %s, DMA lease %s, "
             "bus state released", id, requests, lease);
    __CheckLine(OSSYSLOGLEVEL_TRACE, text);
}

static void
__CheckExitLine(enum OSSysLogLevel level, struct __DmDriver* driver, const char* path, uuid_t process,
                const char* code, unsigned int devices)
{
    char text[256];

    snprintf(text, sizeof(text), "__DriverExitJob: driver %u (%s) process %u ended with exit code %s, %u devices",
             driver->Id, path, process, code, devices);
    __CheckLine(level, text);
}

// A device after its cleanup: no driver, no protocol, no request of the
// cleanup, and a binding that another driver may take.
static void
__CheckUnbound(struct __ExitDevice* exitDevice)
{
    DmDevice_t* device = DmDeviceFindLocked(exitDevice->Id);

    CHECK(device != NULL && device->State == DmDeviceNoDriver);
    CHECK(device->DriverId == UUID_INVALID && device->DriverPrincipal == 0);
    CHECK(device->Protocols.count == 0 && device->ActiveRequests == exitDevice->Running);
    CHECK(exitDevice->Lost == 1);
    CHECK(DmDeviceCheckDriver(exitDevice->Id, exitDevice->Principal) == OS_EPERMISSIONS);
}

// (a) A ready driver with two devices ends with exit code 0. Each device goes
// through the five steps in turn and ends up without a driver. A second event
// for the process changes nothing, the driver is never started again and the
// lookups by endpoint leave it out. Another driver may then take a device.
static void
__TestExitOfReadyDriver(void)
{
    struct DriverControllerManifest manifest;
    struct DriverRegisterWindows    windows;
    struct DmStartedDriver*         started;
    struct __DmDriver*              driver;
    struct __ExitDevice*            first;
    struct __ExitDevice*            second;
    uint32_t                        startedCount;
    unsigned int                    spawns;
    unsigned int                    lines;
    char                            text[256];

    __ExitFixture();
    driver = __ExitDriver("exit-ready", 0x7001, 501, __ExitPrincipal(1), 2, 901);
    first = &g_exitDevices[0];
    second = &g_exitDevices[1];
    // The idle event of the first lease is read on the second look.
    __ExitLease(first, 2);
    __ExitLease(second, 1);
    CHECK(DmDriverControllerManifest(901, &manifest) == OS_EOK);
    CHECK(DmDriverRegisterWindows(901, &windows) == OS_EOK);
    CHECK(DmDriversListStarted(&started, &startedCount) == OS_EOK && startedCount == 1);
    free(started);
    // Another driver is refused while the binding of the first is saved.
    g_spawnPrincipal = g_otherPrincipal;
    CHECK(DmDevicesRegister(g_otherPrincipal, 902, first->Id) == OS_EPERMISSIONS);
    g_spawnPrincipal = 0x123456780000002aULL;
    g_diagnosticCount = 0;

    __DeliverExit(501, __ExitPrincipal(1), 0, 0);
    CHECK(driver->State == DmDriverState_AVAILABLE && g_lostCount == 0);
    __RunQueuedJobs();
    CHECK(driver->State == DmDriverState_EXITED && driver->Devices.count == 0);
    CHECK(g_lostCount == 2 && g_lostOrder[0] == first->Id && g_lostOrder[1] == second->Id);
    CHECK(first->Reads == 2 && second->Reads == 1 && g_sleeps == 1);
    __CheckUnbound(first);
    __CheckUnbound(second);
    __CheckExitLine(OSSYSLOGLEVEL_TRACE, driver, "exit-ready", 501, "0", 2);
    __CheckUnboundLine(first->Id, "returned", "released");
    __CheckUnboundLine(second->Id, "returned", "released");
    CHECK(g_goneCount == 2 && g_goneDevices[0] == first->Id && g_goneDevices[1] == second->Id);
    CHECK(__CountLevel(OSSYSLOGLEVEL_WARNING) == 0 && __CountLevel(OSSYSLOGLEVEL_ERROR) == 0);

    // (f) A second event for the same process changes nothing.
    lines = g_diagnosticCount;
    __DeliverExit(501, __ExitPrincipal(1), 0, 0);
    __RunQueuedJobs();
    CHECK(g_diagnosticCount == lines && g_lostCount == 2 && driver->State == DmDriverState_EXITED);
    CHECK(g_goneCount == 2);
    CHECK(DmDeviceFindLocked(first->Id)->State == DmDeviceNoDriver);

    // (g) The driver is not started again and its devices stay without one.
    spawns = g_spawns;
    DmDeviceRefreshDrivers();
    CHECK(g_spawns == spawns && driver->Devices.count == 0);
    CHECK(DmDeviceFindLocked(first->Id)->State == DmDeviceNoDriver);
    CHECK(DmDeviceFindLocked(second->Id)->State == DmDeviceNoDriver);
    snprintf(text, sizeof(text), "DmDriverFind: driver %u for device %u has ended and is not started again",
             driver->Id, first->Id);
    __CheckLine(OSSYSLOGLEVEL_WARNING, text);
    CHECK(DmDriverControllerManifest(901, &manifest) == OS_ENOENT);
    CHECK(DmDriverRegisterWindows(901, &windows) == OS_ENOENT);
    CHECK(DmDriversListStarted(&started, &startedCount) == OS_EOK && startedCount == 0 && started == NULL);

    // Another driver may take a device once the cleanup is done.
    g_spawnPrincipal = g_otherPrincipal;
    CHECK(DmDevicesRegister(g_otherPrincipal, 902, first->Id) == OS_EOK);
    g_spawnPrincipal = 0x123456780000002aULL;
    CHECK(DmDeviceFindLocked(first->Id)->DriverId == 902);
    CHECK(DmDeviceCheckDriver(first->Id, g_otherPrincipal) == OS_EOK);
    __ClearFixture();
    puts("Driver exit: a ready driver's devices are unbound step by step, once, and it is never started again passed");
}

// (b) A request of the driver that is still running holds the cleanup back
// until it returns. Requests that come after step 1 are turned away.
static struct __ExitDevice* g_busyDevice;
static DmDevice_t*          g_busyRequest;
static unsigned int         g_busySleeps;

static void
__ExitSleepWithRequest(void)
{
    DmDevice_t* device = DmDeviceFindLocked(g_busyDevice->Id);
    DmDevice_t* acquired = NULL;

    CHECK(g_depth == 0);
    CHECK(device->State == DmDeviceDriverEnded);
    CHECK(DmDeviceCheckDriver(g_busyDevice->Id, g_busyDevice->Principal) == OS_EBUSY);
    CHECK(DmDeviceRequestAcquire(g_busyDevice->Id, &acquired) == OS_EBUSY && acquired == NULL);
    if (g_busyRequest != NULL) {
        // The DMA step and DriverLost wait for the request.
        CHECK(g_busyDevice->Reads == 0 && g_busyDevice->Lost == 0);
        if (g_sleeps == g_busySleeps) {
            DmDeviceRequestRelease(g_busyRequest);
            g_busyRequest = NULL;
        }
    }
}

static void
__TestExitWaitsForRequests(void)
{
    struct __DmDriver*   driver;
    struct __ExitDevice* device;

    __ExitFixture();
    driver = __ExitDriver("exit-busy", 0x7002, 502, __ExitPrincipal(2), 1, 903);
    device = &g_exitDevices[0];
    __ExitLease(device, 1);
    CHECK(DmDeviceRequestAcquire(device->Id, &g_busyRequest) == OS_EOK);
    g_busyDevice = device;
    g_busySleeps = 3;
    g_sleepHook = __ExitSleepWithRequest;

    __DeliverExit(502, __ExitPrincipal(2), 0, 0);
    __RunQueuedJobs();
    CHECK(g_busyRequest == NULL && g_sleeps == 3 && device->Reads == 1);
    CHECK(driver->State == DmDriverState_EXITED);
    __CheckUnbound(device);
    __CheckUnboundLine(device->Id, "returned", "released");
    __ClearFixture();
    puts("Driver exit: a running request delays the cleanup and new requests are refused passed");
}

// (c) processd can send the event before deviced has the answer to the spawn
// request. The client pump queues the job while discovery still holds the
// driver list, and the job finds the driver once the answer is stored. The
// test runs the job after the spawn, as a job that waits for the lock would.
static struct __DmDriver* g_earlyDriver;

static void
__ExitInSpawn(void)
{
    CHECK(g_depth == 1 && g_locks[0] == &g_driversLock);
    CHECK(g_earlyDriver->Process == UUID_INVALID);
    __DeliverExit(503, __ExitPrincipal(3), 1, 0);
}

static void
__TestExitBeforeSpawnAnswer(void)
{
    struct __ExitDevice* device;
    char                 text[256];

    __ExitFixture();
    g_earlyDriver = __Driver("driver:\n  vendors:\n  - 0x1234:\n    - 0x7003\n", "exit-early", 0);
    g_spawnProcess = 503;
    g_spawnPrincipal = __ExitPrincipal(3);
    g_spawnHook = __ExitInSpawn;
    device = __ExitBusDevice(0x7003, __ExitPrincipal(3));
    CHECK(g_spawnHook == NULL && g_queuedJobCount == 1);
    CHECK(g_earlyDriver->State == DmDriverState_LOADING && g_earlyDriver->Process == 503);
    CHECK(DmDeviceFindLocked(device->Id)->State == DmDeviceDriverRequested);

    __RunQueuedJobs();
    CHECK(g_earlyDriver->State == DmDriverState_EXITED && g_earlyDriver->Devices.count == 0);
    CHECK(DmDeviceFindLocked(device->Id)->State == DmDeviceNoDriver && device->Lost == 0);
    CHECK(!__HasDiagnostic(OSSYSLOGLEVEL_WARNING, "deviced started no driver with it"));
    __CheckExitLine(OSSYSLOGLEVEL_ERROR, g_earlyDriver, "exit-early", 503, "1", 1);
    snprintf(text, sizeof(text), "DmDeviceDriverLost: device %u was only queued for the driver and may get another one",
             device->Id);
    __CheckLine(OSSYSLOGLEVEL_TRACE, text);

    // A ready message that the process sent before it ended is refused.
    DmHandleNotify(__ExitPrincipal(3), g_earlyDriver->Id, 904);
    CHECK(g_earlyDriver->State == DmDriverState_EXITED && g_earlyDriver->Handle == UUID_INVALID);
    __ClearFixture();
    puts("Driver exit: an event that comes before the spawn answer is handled once the process is known passed");
}

// (d) A driver that ends before it reported its endpoint had its devices only
// queued. They go back to having no driver and leave its list, and there is
// nothing for the bus to undo.
static void
__TestExitWhileLoading(void)
{
    struct __DmDriver* driver;

    __ExitFixture();
    driver = __ExitDriver("exit-loading", 0x7004, 504, __ExitPrincipal(4), 2, UUID_INVALID);
    CHECK(DmDeviceFindLocked(g_exitDevices[0].Id)->State == DmDeviceDriverRequested);
    __DeliverExit(504, __ExitPrincipal(4), 3, 1);
    __RunQueuedJobs();
    CHECK(driver->State == DmDriverState_EXITED && driver->Devices.count == 0 && g_lostCount == 0);
    for (unsigned int i = 0; i < 2; i++) {
        DmDevice_t* device = DmDeviceFindLocked(g_exitDevices[i].Id);

        CHECK(device->State == DmDeviceNoDriver && device->DriverId == UUID_INVALID);
        CHECK(device->ActiveRequests == 0);
    }
    __CheckExitLine(OSSYSLOGLEVEL_ERROR, driver, "exit-loading", 504, "3 after a crash", 2);
    CHECK(g_goneCount == 0);
    CHECK(g_sleeps == 0);
    __ClearFixture();
    puts("Driver exit: a driver that ends while loading gives its queued devices back passed");
}

// (e) An event for a process that deviced did not start, or with another
// principal than the spawn gave, is logged once and changes nothing. The
// cleanup of a device refuses a principal that is not its driver's.
static void
__TestExitOfUnknownProcess(void)
{
    struct __DmDriver*   driver;
    struct __ExitDevice* device;
    DmDevice_t*          registered;
    char                 text[256];

    __ExitFixture();
    driver = __ExitDriver("exit-other", 0x7005, 505, __ExitPrincipal(5), 1, 905);
    device = &g_exitDevices[0];
    g_diagnosticCount = 0;

    __DeliverExit(4242, __ExitPrincipal(5), 0, 0);
    __RunQueuedJobs();
    CHECK(g_diagnosticCount == 1);
    __CheckLine(OSSYSLOGLEVEL_WARNING, "__DriverExitJob: process 4242 ended, but deviced started no driver with it");

    __DeliverExit(505, __ExitPrincipal(5) + 1, 0, 0);
    __RunQueuedJobs();
    CHECK(g_diagnosticCount == 2);
    snprintf(text, sizeof(text),
             "__DriverExitJob: process 505 of driver %u ended with another principal than its spawn gave", driver->Id);
    __CheckLine(OSSYSLOGLEVEL_WARNING, text);

    CHECK(DmDeviceDriverLost(device->Id, __ExitPrincipal(5) + 1) == OS_EPERMISSIONS);
    snprintf(text, sizeof(text), "DmDeviceDriverLost: device %u is served by another driver", device->Id);
    __CheckLine(OSSYSLOGLEVEL_WARNING, text);

    registered = DmDeviceFindLocked(device->Id);
    CHECK(driver->State == DmDriverState_AVAILABLE && driver->Devices.count == 1);
    CHECK(registered->State == DmDeviceDriverRequested && registered->DriverId == 905);
    CHECK(registered->ActiveRequests == 0 && device->Lost == 0);
    CHECK(device->Dma.Binding.Principal == __ExitPrincipal(5));
    CHECK(DmDeviceCheckDriver(device->Id, __ExitPrincipal(5)) == OS_EOK);
    __ClearFixture();
    puts("Driver exit: an unknown process or principal changes nothing passed");
}

// (h) A driver that ended before the shutdown is not asked to stop. A driver
// that ends during the shutdown is marked as ended, and its devices are left
// as they are.
static struct __TestDriver* g_endingDriver;

static void
__ExitDuringShutdown(void)
{
    CHECK(g_shutdownState == DmShutdownRunning);
    __DeliverExit(g_endingDriver->Driver->Process, g_endingDriver->Driver->Principal, 0, 0);
    __RunQueuedJobs();
}

static struct __TestDriver*
__ExitTestDriver(struct __DmDriver* driver)
{
    struct __TestDriver* test = &g_testDrivers[g_testDriverCount++];

    memset(test, 0, sizeof(*test));
    test->Driver = driver;
    test->Answer = __TestAnswerNow;
    test->Result = OS_EOK;
    return test;
}

static void
__TestExitAndShutdown(void)
{
    struct __TestDriver* ended;
    struct __TestDriver* stopping;
    DmDevice_t*          device;
    char                 text[256];

    __ExitFixture();
    ended = __ExitTestDriver(__ExitDriver("exit-before", 0x7006, 506, __ExitPrincipal(6), 1, 906));
    stopping = __ExitTestDriver(__ExitDriver("exit-during", 0x7007, 507, __ExitPrincipal(7), 1, 907));
    __DeliverExit(506, __ExitPrincipal(6), 0, 0);
    __RunQueuedJobs();
    CHECK(g_exitDevices[0].Lost == 1 && g_goneCount == 1);

    g_endingDriver = stopping;
    g_stopHook = __ExitDuringShutdown;
    CHECK(DmShutdown(&g_powerCaller, OSSYSTEMPOWER_REBOOT) == OS_EOK);
    {
        const struct __TestDriver* expected[] = { stopping };
        __CheckOrder(expected, 1);
    }
    CHECK(ended->Asked == 0 && stopping->Asked == 1);
    CHECK(stopping->Driver->State == DmDriverState_EXITED);
    device = DmDeviceFindLocked(g_exitDevices[1].Id);
    CHECK(g_exitDevices[1].Lost == 0 && g_lostCount == 1 && g_exitDevices[1].Reads == 0);
    CHECK(g_goneCount == 1);
    CHECK(device->State == DmDeviceDriverRequested && device->DriverId == 907);
    CHECK(device->Protocols.count == 1 && device->ActiveRequests == 0);
    CHECK(g_exitDevices[1].Dma.Binding.Principal == __ExitPrincipal(7));
    __CheckExitLine(OSSYSLOGLEVEL_TRACE, stopping->Driver, "exit-during", 507, "0", 1);
    snprintf(text, sizeof(text),
             "__DriverExitJob: driver %u ended during the system shutdown, its devices are left as they are",
             stopping->Driver->Id);
    __CheckLine(OSSYSLOGLEVEL_TRACE, text);
    __ClearFixture();
    puts("Driver exit: an ended driver is not asked to stop, an exit during the shutdown is not cleaned up passed");
}

// (i) A request that never returns holds step 2 for 30 s. Its bus callback
// may still run, so the cleanup stops there: one error, no DriverLost, and
// the device keeps its driver, its protocol and its DMA record in the driver
// ended state. Its own request count is given back. Later requests, binds and
// driver lookups are refused, and only removal ends the state.
static void
__TestExitRequestNeverReturns(void)
{
    struct __DmDriver*   driver;
    struct __ExitDevice* device;
    DmDevice_t*          request;
    DmDevice_t*          entry;
    uint64_t             startMs;
    char                 text[256];

    __ExitFixture();
    driver = __ExitDriver("exit-stuck", 0x7008, 508, __ExitPrincipal(8), 1, 908);
    device = &g_exitDevices[0];
    __ExitLease(device, 1);
    CHECK(DmDeviceRequestAcquire(device->Id, &request) == OS_EOK);
    startMs = __NowMs();
    // 600 sleeps of 50 ms. One more fails a check.
    g_sleepLimit = 600;

    __DeliverExit(508, __ExitPrincipal(8), 0, 1);
    __RunQueuedJobs();
    CHECK(g_sleeps == 600 && __NowMs() == startMs + 30000);
    CHECK(device->Lost == 0 && device->Reads == 0 && g_goneCount == 0);
    entry = DmDeviceFindLocked(device->Id);
    CHECK(entry != NULL && entry->State == DmDeviceDriverEnded);
    CHECK(entry->DriverPrincipal == __ExitPrincipal(8) && entry->DriverId != UUID_INVALID);
    CHECK(entry->Protocols.count == 1 && entry->ActiveRequests == 1);
    CHECK(device->Dma.Binding.Lease != NULL && device->Dma.Binding.Principal == __ExitPrincipal(8));
    __CheckExitLine(OSSYSLOGLEVEL_ERROR, driver, "exit-stuck", 508, "0 after a crash", 1);
    snprintf(text, sizeof(text), "DmDeviceDriverLost: device %u still runs 1 requests of its driver after 30000 ms, "
             "it stays bound to the ended driver until it is removed", device->Id);
    __CheckLine(OSSYSLOGLEVEL_ERROR, text);
    CHECK(__CountLevel(OSSYSLOGLEVEL_ERROR) == 2);

    // The device keeps turning everything away, also after the request ends.
    DmDeviceRequestRelease(request);
    CHECK(DmDeviceCheckDriver(device->Id, __ExitPrincipal(8)) == OS_EBUSY);
    CHECK(DmDeviceRequestAcquire(device->Id, &request) == OS_EBUSY);
    CHECK(!DmDeviceIsBindable(device->Id));
    g_spawnPrincipal = g_otherPrincipal;
    CHECK(DmDevicesRegister(g_otherPrincipal, 909, device->Id) == OS_EPERMISSIONS);
    g_spawnPrincipal = 0x123456780000002aULL;
    __ClearFixture();
    puts("Driver exit: a request that never returns keeps the device bound to the ended driver passed");
}

// (i) A lease that is never released holds step 3 for 30 s and gives one
// error. The device is unbound anyway, and the saved binding keeps another
// driver away while the lease stays.
static void
__TestExitBounds(void)
{
    struct __DmDriver*   driver;
    struct __ExitDevice* device;
    uint64_t             startMs;
    char                 text[256];

    __ExitFixture();
    driver = __ExitDriver("exit-stuck", 0x7008, 508, __ExitPrincipal(8), 1, 908);
    device = &g_exitDevices[0];
    __ExitLease(device, __EXIT_LEASE_NEVER);
    device->LeaseHeld = 1;
    startMs = __NowMs();
    // 600 sleeps of 50 ms. One more fails a check.
    g_sleepLimit = 600;

    __DeliverExit(508, __ExitPrincipal(8), 0, 1);
    __RunQueuedJobs();
    CHECK(g_sleeps == 600 && __NowMs() == startMs + 30000);
    // The lease still guards the DMA of the device, so no client is told.
    CHECK(device->Reads == 601 && g_goneCount == 0);
    __CheckUnbound(device);
    CHECK(device->Dma.Binding.Lease != NULL && device->Dma.Binding.Principal == __ExitPrincipal(8));
    __CheckExitLine(OSSYSLOGLEVEL_ERROR, driver, "exit-stuck", 508, "0 after a crash", 1);
    snprintf(text, sizeof(text),
             "DmDeviceDriverLost: device %u still holds the DMA lease of its driver after 30000 ms: %u",
             device->Id, OS_EBUSY);
    __CheckLine(OSSYSLOGLEVEL_ERROR, text);
    CHECK(__CountLevel(OSSYSLOGLEVEL_ERROR) == 2);
    __CheckUnboundLine(device->Id, "returned", "still held");

    // The saved binding keeps another driver away while the lease stays.
    g_spawnPrincipal = g_otherPrincipal;
    CHECK(DmDevicesRegister(g_otherPrincipal, 909, device->Id) == OS_EPERMISSIONS);
    g_spawnPrincipal = 0x123456780000002aULL;
    __ClearFixture();
    puts("Driver exit: a lease that is never released is logged once and the device is unbound passed");
}

// (j) The device of the ended driver sits behind a DMA host that cannot stop
// its hardware: a platform or ACPI bus, or the RP1 function for its children.
// DMA recovery keeps the lease of such a host for good, so step 3 does not
// wait for it. It gives one warning, the device is unbound with its lease
// kept, and the saved binding keeps another driver away.
static void
__TestExitHostCannotStop(void)
{
    struct __DmDriver*   driver;
    struct __ExitDevice* device;
    DmDmaHost_t          host = { .Device = 77, .State = DmDmaHostStopUnsupported, .Devices = 1 };
    char                 text[256];

    __ExitFixture();
    driver = __ExitDriver("exit-kept", 0x7009, 509, __ExitPrincipal(9), 1, 909);
    device = &g_exitDevices[0];
    device->Dma.Host = &host;
    __ExitLease(device, __EXIT_LEASE_NEVER);
    device->LeaseHeld = 1;

    __DeliverExit(509, __ExitPrincipal(9), 0, 1);
    __RunQueuedJobs();
    CHECK(g_sleeps == 0 && device->Reads == 1 && g_goneCount == 0);
    __CheckUnbound(device);
    CHECK(device->Dma.Binding.Lease != NULL && device->Dma.Binding.Principal == __ExitPrincipal(9));
    __CheckExitLine(OSSYSLOGLEVEL_ERROR, driver, "exit-kept", 509, "0 after a crash", 1);
    snprintf(text, sizeof(text),
             "DmDeviceDriverLost: device %u keeps the DMA lease of its driver, its host cannot stop DMA", device->Id);
    __CheckLine(OSSYSLOGLEVEL_WARNING, text);
    CHECK(__CountLevel(OSSYSLOGLEVEL_ERROR) == 1);
    __CheckUnboundLine(device->Id, "returned", "kept");

    // The saved binding keeps another driver away while the lease stays.
    g_spawnPrincipal = g_otherPrincipal;
    CHECK(DmDevicesRegister(g_otherPrincipal, 910, device->Id) == OS_EPERMISSIONS);
    g_spawnPrincipal = 0x123456780000002aULL;
    device->Dma.Host = NULL;
    __ClearFixture();
    puts("Driver exit: a host that cannot stop keeps the lease with one warning and the device is unbound passed");
}

// (k) No client knows a device whose driver announced no protocol, so nothing
// is sent for it. A failed send is logged with the device and changes nothing.
static void
__TestExitTellsOnlyKnownDevices(void)
{
    struct __ExitDevice* silent;
    struct __ExitDevice* known;
    DmDevice_t*          device;
    char                 text[256];

    __ExitFixture();
    (void)__ExitDriver("exit-silent", 0x700a, 510, __ExitPrincipal(10), 2, 911);
    silent = &g_exitDevices[0];
    known = &g_exitDevices[1];
    device = DmDeviceFindLocked(silent->Id);
    {
        struct __DmDeviceProtocol* protocol = device->Protocols.head->value;

        list_remove(&device->Protocols, &protocol->Header);
        free(protocol->Name);
        free(protocol);
    }
    // The bus double expects the protocol of an announced device.
    device->Bus.Operations = &g_exitQuietBus;
    g_failGone = 1;

    __DeliverExit(510, __ExitPrincipal(10), 0, 0);
    __RunQueuedJobs();
    CHECK(device->State == DmDeviceNoDriver && device->DriverId == UUID_INVALID);
    CHECK(g_goneCount == 1 && g_goneDevices[0] == known->Id);
    snprintf(text, sizeof(text), "DmDeviceDriverLost: telling the clients that device %u is gone failed: -1", known->Id);
    __CheckLine(OSSYSLOGLEVEL_WARNING, text);
    __CheckUnbound(known);
    __ClearFixture();
    puts("Driver exit: clients are told only about a device with a protocol, a failed send is logged passed");
}

// (l) A USB device holds no DMA lease, but its USB controller may still write
// into the buffers of the ended driver. The device is unbound and no client is
// told (G17).
static void
__TestExitOfUsbDriver(void)
{
    UsbDevice_t* description = calloc(1, sizeof(*description));
    DmDevice_t*  device;
    uuid_t       id;

    // usbd registers its devices with the USB description, which gives them
    // their kind.
    __ExitFixture();
    CHECK(description != NULL);
    description->Base.Kind = DeviceDescriptionUsb;
    description->Base.Length = sizeof(*description);
    description->Base.Identification.Description = strdup("usb test device");
    CHECK(DmDeviceCreate(&description->Base, 0, 0, &id) == OS_EOK);
    CHECK(DmDeviceFindLocked(id)->Kind == DmDeviceDescriptionUsb);

    // The driver double takes bus devices, so one gets the kind afterwards.
    (void)__ExitDriver("exit-usb", 0x700b, 511, __ExitPrincipal(11), 1, 912);
    device = DmDeviceFindLocked(g_exitDevices[0].Id);
    device->Kind = DmDeviceDescriptionUsb;

    __DeliverExit(511, __ExitPrincipal(11), 0, 1);
    __RunQueuedJobs();
    __CheckUnbound(&g_exitDevices[0]);
    CHECK(g_goneCount == 0);
    __ClearFixture();
    puts("Driver exit: no client is told about a USB device passed");
}

// (m) A published device whose removal was tried while it was in use stays in
// DmDeviceRemoving. When its driver ends, the exit job still cleans it up, so the
// next try finds it unused. A device that its registering process removes is left
// to that removal (deviced_removal_test.c).
static void
__TestExitOfDeviceInRemoval(void)
{
    struct __ExitDevice* published;
    struct __ExitDevice* registered;
    DmDevice_t*          device;
    DmDevice_t*          other;
    char                 text[256];

    __ExitFixture();
    (void)__ExitDriver("exit-removing", 0x700c, 512, __ExitPrincipal(12), 2, 913);
    published = &g_exitDevices[0];
    registered = &g_exitDevices[1];
    device = DmDeviceFindLocked(published->Id);
    other = DmDeviceFindLocked(registered->Id);
    // The bus double and the event double expect the driver ended state.
    device->Bus.Operations = other->Bus.Operations = &g_exitQuietBus;
    device->Kind = other->Kind = DmDeviceDescriptionUsb;
    device->State = other->State = DmDeviceRemoving;
    other->RegistrantPrincipal = g_otherPrincipal;

    __DeliverExit(512, __ExitPrincipal(12), 0, 0);
    __RunQueuedJobs();
    CHECK(device->State == DmDeviceRemoving && device->DriverId == UUID_INVALID && device->ActiveRequests == 0);
    CHECK(other->State == DmDeviceRemoving && other->DriverId == 913 && other->ActiveRequests == 0);
    CHECK(other->Protocols.count == 1);
    snprintf(text, sizeof(text), "DmDeviceDriverLost: device %u is being removed, its removal cleans up after the driver",
             registered->Id);
    __CheckLine(OSSYSLOGLEVEL_TRACE, text);
    CHECK(__CountLevel(OSSYSLOGLEVEL_WARNING) == 0 && __CountLevel(OSSYSLOGLEVEL_ERROR) == 0);
    __ClearFixture();
    puts("Driver exit: a published device in removal is cleaned up, one that its process removes is not passed");
}

// deviced_removal_test.c includes this file for its doubles and has cases of its
// own.
#ifndef DEVICED_REMOVAL_TEST
int
main(void)
{
    __TestOrder();
    __TestOrderThroughDeviceWithoutDriver();
    __TestLinks();
    __TestTimeLimits();
    __TestErrors();
    __TestState();
    __TestPowerKind();
    __TestNoStartAfterShutdown();
    __TestExitOfReadyDriver();
    __TestExitWaitsForRequests();
    __TestExitBeforeSpawnAnswer();
    __TestExitWhileLoading();
    __TestExitOfUnknownProcess();
    __TestExitAndShutdown();
    __TestExitRequestNeverReturns();
    __TestExitBounds();
    __TestExitHostCannotStop();
    __TestExitTellsOnlyKnownDevices();
    __TestExitOfUsbDriver();
    __TestExitOfDeviceInRemoval();
    return 0;
}
#endif
