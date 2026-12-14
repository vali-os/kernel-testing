// deviced's part of a system shutdown (services/deviced/core/shutdown.c): the
// caller check, the state of the shutdown, the order the drivers stop in, the
// time limits, the errors, and that no driver starts once it has begun.
// The registry, the driver list and the request handler are the production
// sources. The IPC client, the clock and the controller list are doubles.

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
#define REQUEST_WAIT_SOURCE "../../librt/libddk/ipc/request-wait.c"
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
gracht_server_t* __crt_get_service_server(void) { abort(); }
int sys_device_event_protocol_device_all(gracht_server_t* server, const uuid_t deviceId,
                                         const uuid_t driverId, const uint8_t protocolId)
{ (void)server; (void)deviceId; (void)driverId; (void)protocolId; abort(); }

static int
__TestShutdownReply(struct gracht_message* message, oserr_t result)
{
    (void)message;
    g_shutdownReply = result;
    g_shutdownReplies++;
    return 0;
}

int
usched_job_sleep(const struct timespec* until)
{
    // A wait sleeps only while its deadline is ahead, so every sleep moves
    // the clock forward. A sleep to the present would never end the wait.
    CHECK(DmTimeBefore(&g_now, until));
    g_now = *until;
    g_sleeps++;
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
    CHECK(DmDeviceCreate(device, 0, &id) == OS_EOK);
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
    return 0;
}
