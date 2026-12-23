/*
 * Devices that work as GPIO and clock controllers: firmware decoding, the
 * enable and disable rules, the clock owner, forwarding to a fake controller
 * driver, the internal GPIO line interface, and holding devices back until
 * their dependencies have owners.
 */

#include <ddk/devices/controller.h>

static struct PlatformEntry* __FindCompatible(struct PlatformBus* bus, const char* compatible);
static unsigned int g_lockCount;

// Controller keys of the manifest of every driver in this test, as the fake
// DmDriverControllerManifest in platform_bus_test.c returns them. A case
// sets them before it enables a controller. g_manifestStatus fails the lookup.
static struct DriverControllerManifest g_manifest;
static oserr_t                         g_manifestStatus;
static unsigned int                    g_manifestLookups;

enum __FakeControllerMode {
    FakeControllerAnswers,
    // The answer comes once the fake clock has reached AnswerAt.
    FakeControllerAnswersLate,
    FakeControllerSilent,
    FakeControllerSendFails,
    FakeControllerTransportError
};

// One fake controller driver. Each request is answered at once unless Mode
// says otherwise. Result is the driver's answer for every request. A minimum
// rate request raises Rate to the asked rate when Rate is lower, as the
// contract says, and answers Rate.
static struct {
    enum __FakeControllerMode Mode;
    oserr_t                   Result;
    int                       Clocks[32];
    uint64_t                  Rate;
    uint32_t                  Lines[64];
    uint32_t                  Directions[64];
    unsigned int              Requests;
    unsigned int              GpioRequests;
    unsigned int              SetEnabled;
    unsigned int              MinRateRequests;
    uint64_t                  LastMinimum;
    unsigned int              Abandoned;
    uint32_t                  LastClock;
    uuid_t                    LastDevice;
    int                       PendingEnabled;
    uint32_t                  PendingValue;
    uint32_t                  RouteKind;
    uint32_t                  RouteIndex;
    uint32_t                  LastPin;
    uint32_t                  LastFlags;
    uint32_t                  LastLine;
    unsigned int              Connects;
    unsigned int              Disconnects;
    // The reset requests: the last line, and the asserts and deasserts sent.
    uint32_t                  LastResetLine;
    unsigned int              ResetAsserts;
    unsigned int              ResetDeasserts;
    // The power domain requests: the last domain and the requests sent.
    uint32_t                  LastPowerDomain;
    unsigned int              PowerDomainRequests;
    // Time of the answer in FakeControllerAnswersLate.
    struct timespec           AnswerAt;
} g_fakeController;

static struct timespec g_fakeNow = { .tv_sec = 1000 };
static unsigned int    g_fakeSleeps;
// Lets a test fail one read of the clock: the nth read from now, where 1 is
// the next read. Zero fails none.
static unsigned int    g_fakeClockFailIn;

static struct {
    usched_task_fn Entry;
    void*          Argument;
} g_controllerJobs[16];
static unsigned int g_controllerJobCount;
// Lets a test make usched_job_queue fail, as it does without memory.
static int          g_controllerJobsFail;

static uint64_t     g_ioctlPrincipal = 1;
static unsigned int g_ioctls;
static void         (*g_ioctlAnswer)(enum OSIOCtlRequest request, void* buffer, size_t length);

gracht_client_t*
GetGrachtClient(void)
{
    return (gracht_client_t*)&g_fakeController;
}

int
gracht_client_get_status(gracht_client_t* client, struct gracht_message_context* context)
{
    (void)client;
    (void)context;
    if (g_fakeController.Mode == FakeControllerSilent) {
        return GRACHT_MESSAGE_INPROGRESS;
    }
    if (g_fakeController.Mode == FakeControllerAnswersLate &&
        (g_fakeNow.tv_sec < g_fakeController.AnswerAt.tv_sec ||
         (g_fakeNow.tv_sec == g_fakeController.AnswerAt.tv_sec &&
          g_fakeNow.tv_nsec < g_fakeController.AnswerAt.tv_nsec))) {
        return GRACHT_MESSAGE_INPROGRESS;
    }
    if (g_fakeController.Mode == FakeControllerTransportError) {
        return GRACHT_MESSAGE_ERROR;
    }
    return GRACHT_MESSAGE_COMPLETED;
}

int
gracht_client_abandon(gracht_client_t* client, struct gracht_message_context* context)
{
    (void)client;
    (void)context;
    g_fakeController.Abandoned++;
    return 0;
}

int
__TestTimespecGet(struct timespec* time, int base)
{
    CHECK(base == TIME_MONOTONIC);
    if (g_fakeClockFailIn != 0 && --g_fakeClockFailIn == 0) {
        return 0;
    }
    *time = g_fakeNow;
    return TIME_MONOTONIC;
}

// When set, a sleep must be a delay of a regulator: the lock of that regulator
// is held, and no operation lock of a controller.
static struct usched_mtx* g_regulatorSleepLock;
static unsigned int       g_regulatorSleeps;

int
__TestJobSleep(const struct timespec* until)
{
    // No sleep happens with the dependency lock or a bus lock held.
    CHECK(!__DependencyLockHeld() && !__BusLockHeld());
    if (g_regulatorSleepLock != NULL) {
        CHECK(__TestLockHeld(g_regulatorSleepLock));
        for (unsigned int i = 0; i < g_lockCount; i++) {
            CHECK(!__IsOperationLock(g_locks[i]));
        }
        g_regulatorSleeps++;
    }

    // A wait without a deadline would sleep forever. Fail instead of hanging.
    CHECK(++g_fakeSleeps < 10000);
    CHECK(until->tv_sec > g_fakeNow.tv_sec ||
          (until->tv_sec == g_fakeNow.tv_sec && until->tv_nsec > g_fakeNow.tv_nsec));
    g_fakeNow = *until;
    return 0;
}

static uint64_t
__FakeElapsedMs(const struct timespec* start)
{
    return (uint64_t)(g_fakeNow.tv_sec - start->tv_sec) * 1000 +
           (uint64_t)((g_fakeNow.tv_nsec - start->tv_nsec) / 1000000);
}

// Runs once inside the next request to the fake driver, after it has gone
// out and before its answer comes back, as another job would run while the
// request waits.
static void (*g_duringDriverCall)(void);

static int
__FakeSend(uuid_t deviceId)
{
    struct DmController* controller = __ControllerOfDevice(deviceId);
    void               (*duringCall)(void) = g_duringDriverCall;

    // A request goes to a driver with the controller's operation lock held,
    // and without the dependency lock and any bus lock. A device request
    // sends it with its device busy. Two records may send to one device (a
    // tree record and a path record), so the record whose lock is held is
    // looked for.
    CHECK(controller != NULL);
    while (controller != NULL && !__TestLockHeld(&controller->OperationLock)) {
        controller = DmControllerNext(controller);
        while (controller != NULL && controller->Target.DeviceId != deviceId) {
            controller = DmControllerNext(controller);
        }
    }
    CHECK(controller != NULL);
    __CheckOwnerCallLocks(&controller->OperationLock);
    if (g_regulatorSleepLock != NULL) {
        CHECK(__TestLockHeld(g_regulatorSleepLock));
    }
    if (duringCall != NULL && g_fakeController.Mode != FakeControllerSendFails) {
        g_duringDriverCall = NULL;
        __RunAsOtherJob(duringCall);
    }
    g_fakeController.Requests++;
    g_fakeController.LastDevice = deviceId;
    return g_fakeController.Mode == FakeControllerSendFails ? -1 : 0;
}

static int
__FakeApplies(void)
{
    return g_fakeController.Mode == FakeControllerAnswers && g_fakeController.Result == OS_EOK;
}

int
ctt_clock_get_enabled(gracht_client_t* client, struct gracht_message_context* context,
    const uuid_t deviceId, const uint32_t clock)
{
    (void)client;
    (void)context;
    CHECK(clock < 32);
    g_fakeController.LastClock = clock;
    g_fakeController.PendingEnabled = g_fakeController.Clocks[clock];
    return __FakeSend(deviceId);
}

int
ctt_clock_get_enabled_result(gracht_client_t* client, struct gracht_message_context* context,
    oserr_t* result, uint8_t* enabled)
{
    (void)client;
    (void)context;
    *result = g_fakeController.Result;
    *enabled = (uint8_t)g_fakeController.PendingEnabled;
    return 0;
}

int
ctt_clock_set_enabled(gracht_client_t* client, struct gracht_message_context* context,
    const uuid_t deviceId, const uint32_t clock, const uint8_t enabled)
{
    (void)client;
    (void)context;
    CHECK(clock < 32 && enabled <= 1);
    g_fakeController.LastClock = clock;
    g_fakeController.SetEnabled++;
    if (__FakeSend(deviceId) != 0) {
        return -1;
    }
    if (__FakeApplies()) {
        g_fakeController.Clocks[clock] = enabled;
    }
    return 0;
}

int
ctt_clock_set_enabled_result(gracht_client_t* client, struct gracht_message_context* context, oserr_t* result)
{
    (void)client;
    (void)context;
    *result = g_fakeController.Result;
    return 0;
}

int
ctt_clock_get_rate(gracht_client_t* client, struct gracht_message_context* context,
    const uuid_t deviceId, const uint32_t clock)
{
    (void)client;
    (void)context;
    g_fakeController.LastClock = clock;
    return __FakeSend(deviceId);
}

int
ctt_clock_get_rate_result(gracht_client_t* client, struct gracht_message_context* context,
    oserr_t* result, uint64_t* rate)
{
    (void)client;
    (void)context;
    *result = g_fakeController.Result;
    *rate = g_fakeController.Rate;
    return 0;
}

int
ctt_pins_apply(gracht_client_t* client, struct gracht_message_context* context,
    const uuid_t deviceId, const char* pin, const char* function, const enum ctt_pin_bias bias)
{
    (void)client;
    (void)context;
    (void)pin;
    (void)function;
    (void)bias;
    return __FakeSend(deviceId);
}

int
ctt_pins_apply_result(gracht_client_t* client, struct gracht_message_context* context, oserr_t* result)
{
    (void)client;
    (void)context;
    *result = g_fakeController.Result;
    return 0;
}

int
ctt_pins_restore(gracht_client_t* client, struct gracht_message_context* context,
    const uuid_t deviceId, const char* pin)
{
    (void)client;
    (void)context;
    (void)pin;
    return __FakeSend(deviceId);
}

int
ctt_pins_restore_result(gracht_client_t* client, struct gracht_message_context* context, oserr_t* result)
{
    (void)client;
    (void)context;
    *result = g_fakeController.Result;
    return 0;
}

int
ctt_reset_assert(gracht_client_t* client, struct gracht_message_context* context,
    const uuid_t deviceId, const uint32_t line)
{
    (void)client;
    (void)context;
    g_fakeController.LastResetLine = line;
    g_fakeController.ResetAsserts++;
    return __FakeSend(deviceId);
}

int
ctt_reset_assert_result(gracht_client_t* client, struct gracht_message_context* context, oserr_t* result)
{
    (void)client;
    (void)context;
    *result = g_fakeController.Result;
    return 0;
}

int
ctt_reset_deassert(gracht_client_t* client, struct gracht_message_context* context,
    const uuid_t deviceId, const uint32_t line)
{
    (void)client;
    (void)context;
    g_fakeController.LastResetLine = line;
    g_fakeController.ResetDeasserts++;
    return __FakeSend(deviceId);
}

int
ctt_reset_deassert_result(gracht_client_t* client, struct gracht_message_context* context, oserr_t* result)
{
    (void)client;
    (void)context;
    *result = g_fakeController.Result;
    return 0;
}

int
ctt_power_domain_set_enabled(gracht_client_t* client, struct gracht_message_context* context,
    const uuid_t deviceId, const uint32_t domain, const uint8_t enabled)
{
    (void)client;
    (void)context;
    (void)enabled;
    g_fakeController.LastPowerDomain = domain;
    g_fakeController.PowerDomainRequests++;
    return __FakeSend(deviceId);
}

int
ctt_power_domain_set_enabled_result(gracht_client_t* client, struct gracht_message_context* context, oserr_t* result)
{
    (void)client;
    (void)context;
    *result = g_fakeController.Result;
    return 0;
}

int
ctt_clock_set_min_rate(gracht_client_t* client, struct gracht_message_context* context,
    const uuid_t deviceId, const uint32_t clock, const uint64_t rate)
{
    (void)client;
    (void)context;
    g_fakeController.LastClock = clock;
    g_fakeController.LastMinimum = rate;
    g_fakeController.MinRateRequests++;
    if (__FakeSend(deviceId) != 0) {
        return -1;
    }
    if (__FakeApplies() && g_fakeController.Rate < rate) {
        g_fakeController.Rate = rate;
    }
    return 0;
}

int
ctt_clock_set_min_rate_result(gracht_client_t* client, struct gracht_message_context* context,
    oserr_t* result, uint64_t* rate)
{
    (void)client;
    (void)context;
    *result = g_fakeController.Result;
    *rate = g_fakeController.Rate;
    return 0;
}

int
ctt_gpio_set_direction(gracht_client_t* client, struct gracht_message_context* context,
    const uuid_t deviceId, const uint32_t line, const enum ctt_gpio_direction direction, const uint32_t value)
{
    (void)client;
    (void)context;
    CHECK(line < 64);
    g_fakeController.GpioRequests++;
    if (__FakeSend(deviceId) != 0) {
        return -1;
    }
    if (__FakeApplies()) {
        g_fakeController.Directions[line] = direction;
        if (direction == CTT_GPIO_DIRECTION_OUTPUT) {
            g_fakeController.Lines[line] = value;
        }
    }
    return 0;
}

int
ctt_gpio_set_direction_result(gracht_client_t* client, struct gracht_message_context* context, oserr_t* result)
{
    (void)client;
    (void)context;
    *result = g_fakeController.Result;
    return 0;
}

int
ctt_gpio_set_value(gracht_client_t* client, struct gracht_message_context* context,
    const uuid_t deviceId, const uint32_t line, const uint32_t value)
{
    (void)client;
    (void)context;
    CHECK(line < 64);
    g_fakeController.GpioRequests++;
    if (__FakeSend(deviceId) != 0) {
        return -1;
    }
    if (__FakeApplies()) {
        g_fakeController.Lines[line] = value;
    }
    return 0;
}

int
ctt_gpio_set_value_result(gracht_client_t* client, struct gracht_message_context* context, oserr_t* result)
{
    (void)client;
    (void)context;
    *result = g_fakeController.Result;
    return 0;
}

int
ctt_gpio_get_value(gracht_client_t* client, struct gracht_message_context* context,
    const uuid_t deviceId, const uint32_t line)
{
    (void)client;
    (void)context;
    CHECK(line < 64);
    g_fakeController.GpioRequests++;
    g_fakeController.PendingValue = g_fakeController.Lines[line];
    return __FakeSend(deviceId);
}

int
ctt_gpio_get_value_result(gracht_client_t* client, struct gracht_message_context* context,
    oserr_t* result, uint32_t* value)
{
    (void)client;
    (void)context;
    *result = g_fakeController.Result;
    *value = g_fakeController.PendingValue;
    return 0;
}

// The interrupt routes of the ACPI device bus (stage N3). The route request
// answers RouteKind and RouteIndex, connect and disconnect are counted.
int
ctt_gpio_interrupt_route(gracht_client_t* client, struct gracht_message_context* context,
    const uuid_t deviceId, const uint32_t pin, const uint32_t flags)
{
    (void)client;
    (void)context;
    g_fakeController.GpioRequests++;
    g_fakeController.LastPin = pin;
    g_fakeController.LastFlags = flags;
    return __FakeSend(deviceId);
}

int
ctt_gpio_interrupt_route_result(gracht_client_t* client, struct gracht_message_context* context,
    oserr_t* result, enum ctt_gpio_route* kind, uint32_t* resourceIndex)
{
    (void)client;
    (void)context;
    *result = g_fakeController.Result;
    *kind = (enum ctt_gpio_route)g_fakeController.RouteKind;
    *resourceIndex = g_fakeController.RouteIndex;
    return 0;
}

int
ctt_gpio_interrupt_connect(gracht_client_t* client, struct gracht_message_context* context,
    const uuid_t deviceId, const uint32_t pin, const uint32_t flags, const uint32_t line)
{
    (void)client;
    (void)context;
    g_fakeController.GpioRequests++;
    g_fakeController.LastPin = pin;
    g_fakeController.LastFlags = flags;
    g_fakeController.LastLine = line;
    if (__FakeApplies()) {
        g_fakeController.Connects++;
    }
    return __FakeSend(deviceId);
}

int
ctt_gpio_interrupt_connect_result(gracht_client_t* client, struct gracht_message_context* context, oserr_t* result)
{
    (void)client;
    (void)context;
    *result = g_fakeController.Result;
    return 0;
}

int
ctt_gpio_interrupt_disconnect(gracht_client_t* client, struct gracht_message_context* context,
    const uuid_t deviceId, const uint32_t pin)
{
    (void)client;
    (void)context;
    g_fakeController.GpioRequests++;
    g_fakeController.LastPin = pin;
    if (__FakeApplies()) {
        g_fakeController.Disconnects++;
    }
    return __FakeSend(deviceId);
}

int
ctt_gpio_interrupt_disconnect_result(gracht_client_t* client, struct gracht_message_context* context,
    oserr_t* result)
{
    (void)client;
    (void)context;
    *result = g_fakeController.Result;
    return 0;
}

uuid_t
usched_job_queue(usched_task_fn entry, void* argument)
{
    if (g_controllerJobsFail) {
        return UUID_INVALID;
    }
    CHECK(g_controllerJobCount < 16);
    g_controllerJobs[g_controllerJobCount].Entry = entry;
    g_controllerJobs[g_controllerJobCount].Argument = argument;
    g_controllerJobCount++;
    return g_controllerJobCount;
}

static void
__ControllerJobsReset(void)
{
    g_controllerJobCount = 0;
}

static void
__ControllerJobsRun(void)
{
    unsigned int count = g_controllerJobCount;

    // Jobs run later on their own, never under the bus or DMA lock.
    CHECK(g_lockCount == 0);
    g_controllerJobCount = 0;
    for (unsigned int i = 0; i < count; i++) {
        g_controllerJobs[i].Entry(g_controllerJobs[i].Argument, NULL);
    }
}

// The libddk wrappers reach deviced through this call. Route it straight into
// the registry, so the wrappers are tested against the real request path.
oserr_t
OSDeviceIOCtl(uuid_t device, enum OSIOCtlRequest request, void* buffer, size_t length)
{
    oserr_t status;

    g_ioctls++;
    status = DmHandleIoctl(g_ioctlPrincipal, device, request, buffer, length);

    // Lets a test damage an answer on its way back to a libddk wrapper.
    if (status == OS_EOK && g_ioctlAnswer != NULL) {
        g_ioctlAnswer(request, buffer, length);
    }
    return status;
}

struct __NamedNode {
    const char* Name;
    uint32_t    Node;
};

static void
__FindNamed(const struct FdtResources* nodes, int depth, void* context)
{
    struct __NamedNode* search = context;

    if (!strcmp(nodes[depth].Name, search->Name)) {
        CHECK(search->Node == UINT32_MAX);
        search->Node = nodes[depth].NodeOffset;
    }
}

static uint32_t
__NodeNamed(struct PlatformBus* bus, const char* name)
{
    struct __NamedNode search = { .Name = name, .Node = UINT32_MAX };

    CHECK(FdtWalkResources(bus->Tree, __FindNamed, &search) == OS_EOK);
    CHECK(search.Node != UINT32_MAX);
    return search.Node;
}

static struct PlatformEntry*
__EntryNamed(struct PlatformBus* bus, const char* name)
{
    struct PlatformEntry* entry;

    for (entry = bus->Entries; entry != NULL; entry = entry->Next) {
        if (!strcmp(entry->Firmware.Base.Identification.Description, name)) {
            return entry;
        }
    }
    CHECK(0);
    return NULL;
}

static uint32_t
__Phandle(struct PlatformBus* bus, uint32_t phandle)
{
    struct FdtResources resources;

    CHECK(FdtFindResources(bus->Tree, phandle, &resources) == OS_EOK);
    return resources.NodeOffset;
}

static oserr_t
__Stage(struct PlatformEntry* entry, enum DeviceStage stage)
{
    return DmHandleIoctl(1, entry->DeviceId, OSIOCTLREQUEST_DEVICE_SET_STAGE, &stage, sizeof(stage));
}

static oserr_t
__ControllerRequest(struct PlatformEntry* entry, enum OSIOCtlRequest request, uint32_t kinds)
{
    struct DeviceControllerRequest body = { .Kinds = kinds };

    return DmHandleIoctl(1, entry->DeviceId, request, &body, sizeof(body));
}

static oserr_t
__SupplyAcquire(void* context, const struct FdtPlatformDependency* dependency, void** token)
{
    (void)context;
    CHECK(dependency->Kind == FdtPlatformSupply);
    *token = (void*)(uintptr_t)(dependency->NodeOffset + 1);
    return OS_EOK;
}

static oserr_t
__SupplyRelease(void* context, void* token)
{
    (void)context;
    CHECK(token != NULL);
    return OS_EOK;
}

static const struct DmDependencyOperations g_testSupplyOperations = {
    .Acquire = __SupplyAcquire, .Release = __SupplyRelease
};

// Tells whether the plan of a device names a GPIO line, whose controller the
// device then waits for.
static int
__NamesGpioLine(const struct PlatformEntry* entry)
{
    for (uint32_t i = 0; i < entry->Consumer.PlanCount; i++) {
        if (entry->Consumer.Plan[i].Kind == FdtPlatformGpio) {
            return 1;
        }
    }
    return 0;
}

// Every platform device that a driver matches today must reach its driver as
// before. GENET is the only one on the Pi 4. The Pi 5 xHCI and Ethernet
// controllers are RP1 children and are not on this bus. A tree that gives
// GENET's PHY a reset line (pi4-genet-reset) makes it wait for the line's
// controller instead.
static void
__ControllerMatchedDevices(struct PlatformBus* bus)
{
    static const char* const matched[] = { "brcm,bcm2711-genet-v5", "generic-xhci", "snps,dwc3" };
    struct PlatformEntry*    entry;

    for (entry = bus->Entries; entry != NULL; entry = entry->Next) {
        for (unsigned int i = 0; i < sizeof(matched) / sizeof(matched[0]); i++) {
            if (!FdtStringListContains((const uint8_t*)entry->Firmware.Compatibles,
                entry->Firmware.CompatibleLength, matched[i])) {
                continue;
            }
            if (__NamesGpioLine(entry)) {
                CHECK(entry->Consumer.Binding == DmConsumerBindingWaiting && !DmDeviceIsBindable(entry->DeviceId));
            } else {
                CHECK(entry->Consumer.Binding == DmConsumerBindingAllowed && DmDeviceIsBindable(entry->DeviceId));
            }
        }
    }
}

static void
__ControllerDecoding(struct PlatformBus* bus)
{
    struct FdtControllerNodes nodes;
    struct FdtControllerNodes saved;
    struct FdtGpioLine        line;
    struct FdtGpioLine        savedLine;
    uint32_t                  mailbox = __EntryNamed(bus, "mailbox@2000")->Firmware.FirmwareNode;
    uint32_t                  other = __EntryNamed(bus, "mailbox@2100")->Firmware.FirmwareNode;
    uint32_t                  shared = __EntryNamed(bus, "mailbox@2200")->Firmware.FirmwareNode;
    uint32_t                  own = __Phandle(bus, 206);
    uint32_t                  ownClock = __Phandle(bus, 212);
    uint32_t                  lines = __NodeNamed(bus, "lines");

    // The expander and clocks behind the mailbox the client node names. No
    // vendor compatible is involved.
    CHECK(FdtFindControllerNodes(bus->Tree, mailbox, DEVICE_CONTROLLER_GPIO | DEVICE_CONTROLLER_CLOCK,
        NULL, &nodes) == OS_EOK);
    CHECK(nodes.GpioNode == __Phandle(bus, 203) && nodes.ClockNode == __Phandle(bus, 204));
    CHECK(nodes.RouteCount == 0);
    CHECK(FdtFindControllerNodes(bus->Tree, mailbox, DEVICE_CONTROLLER_CLOCK, NULL, &nodes) == OS_EOK);
    CHECK(nodes.GpioNode == FDT_CONTROLLER_NONE && nodes.ClockNode == __Phandle(bus, 204));

    // The other client node names another mailbox. Its expander is disabled
    // and it has no clocks, so neither kind is found. Outputs stay unchanged.
    memset(&nodes, 0xa5, sizeof(nodes));
    saved = nodes;
    CHECK(FdtFindControllerNodes(bus->Tree, other, DEVICE_CONTROLLER_GPIO, NULL, &nodes) == OS_ENOENT);
    CHECK(FdtFindControllerNodes(bus->Tree, other, DEVICE_CONTROLLER_CLOCK, NULL, &nodes) == OS_ENOENT);
    CHECK(!memcmp(&nodes, &saved, sizeof(nodes)));

    // Two client nodes of one mailbox with a clock child each, and two GPIO
    // controllers below the first one: both kinds are ambiguous.
    CHECK(FdtFindControllerNodes(bus->Tree, shared, DEVICE_CONTROLLER_CLOCK, NULL, &nodes) == OS_ENOTSUPPORTED);
    CHECK(FdtFindControllerNodes(bus->Tree, shared, DEVICE_CONTROLLER_GPIO, NULL, &nodes) == OS_ENOTSUPPORTED);
    CHECK(!memcmp(&nodes, &saved, sizeof(nodes)));

    // A GPIO controller that is the device itself.
    CHECK(FdtFindControllerNodes(bus->Tree, own, DEVICE_CONTROLLER_GPIO, NULL, &nodes) == OS_EOK);
    CHECK(nodes.GpioNode == own && nodes.ClockNode == FDT_CONTROLLER_NONE);
    CHECK(FdtFindControllerNodes(bus->Tree, own, DEVICE_CONTROLLER_CLOCK, NULL, &nodes) == OS_ENOENT);

    // A clock controller that is the device itself.
    CHECK(FdtFindControllerNodes(bus->Tree, ownClock, DEVICE_CONTROLLER_CLOCK, NULL, &nodes) == OS_EOK);
    CHECK(nodes.ClockNode == ownClock && nodes.GpioNode == FDT_CONTROLLER_NONE && nodes.RouteCount == 0);
    CHECK(FdtFindControllerNodes(bus->Tree, ownClock, DEVICE_CONTROLLER_GPIO, NULL, &nodes) == OS_ENOENT);

    // Malformed and unsupported #gpio-cells, and bad kind masks.
    saved = nodes;
    CHECK(FdtFindControllerNodes(bus->Tree, __Phandle(bus, 207), DEVICE_CONTROLLER_GPIO, NULL, &nodes) == OS_EINVALPARAMS);
    CHECK(FdtFindControllerNodes(bus->Tree, __Phandle(bus, 208), DEVICE_CONTROLLER_GPIO, NULL, &nodes) == OS_ENOTSUPPORTED);
    CHECK(FdtFindControllerNodes(bus->Tree, mailbox, 0, NULL, &nodes) == OS_EINVALPARAMS);
    CHECK(FdtFindControllerNodes(bus->Tree, mailbox, 0x80000000U, NULL, &nodes) == OS_EINVALPARAMS);
    CHECK(!memcmp(&nodes, &saved, sizeof(nodes)));

    // Line references: phandle, line, flags. Entries can name different controllers.
    CHECK(FdtGpioReference(bus->Tree, lines, "enable-gpios", 0, &line) == OS_EOK);
    CHECK(line.Controller == __Phandle(bus, 203) && line.Line == 4 && line.Flags == FDT_GPIO_ACTIVE_LOW);
    CHECK(FdtGpioReference(bus->Tree, lines, "gpios", 0, &line) == OS_EOK);
    CHECK(line.Controller == own && line.Line == 1 && line.Flags == 0);
    CHECK(FdtGpioReference(bus->Tree, lines, "gpios", 1, &line) == OS_EOK);
    CHECK(line.Controller == __Phandle(bus, 203) && line.Line == 6 && line.Flags == 0);
    savedLine = line;
    CHECK(FdtGpioReference(bus->Tree, lines, "gpios", 2, &line) == OS_ENOENT);
    CHECK(FdtGpioReference(bus->Tree, lines, "bad-gpios", 0, &line) == OS_EINVALPARAMS);
    CHECK(FdtGpioReference(bus->Tree, lines, "three-gpios", 0, &line) == OS_ENOTSUPPORTED);
    CHECK(FdtGpioReference(bus->Tree, lines, "reset-gpios", 0, &line) == OS_ENOENT);
    CHECK(FdtGpioReference(bus->Tree, lines, "clocks", 0, &line) == OS_EINVALPARAMS);
    CHECK(!memcmp(&line, &savedLine, sizeof(line)));
}

// Controller rules from a driver manifest. Controller compatibles pick the
// children of client nodes that the driver serves. A clock route applies to
// the one enabled node with its compatible and a single clock cell. A route
// without such a node is skipped, two such nodes are ambiguous, and both
// lists are bounded.
static void
__ControllerRuleDecoding(struct PlatformBus* bus)
{
    const char*               gpioOnly[] = { "test,gpio-expander" };
    const char*               served[] = { "test,gpio-expander", "test,clocks-a" };
    const char*               tooMany[FDT_CONTROLLER_MAX_COMPATIBLES + 1];
    struct FdtClockRouteRule  routes[FDT_CONTROLLER_MAX_ROUTES + 1];
    struct FdtControllerRules rules = { 0 };
    struct FdtControllerNodes nodes;
    struct FdtControllerNodes saved;
    uint32_t                  mailbox = __EntryNamed(bus, "mailbox@2000")->Firmware.FirmwareNode;
    uint32_t                  other = __EntryNamed(bus, "mailbox@2100")->Firmware.FirmwareNode;
    uint32_t                  shared = __EntryNamed(bus, "mailbox@2200")->Firmware.FirmwareNode;
    uint32_t                  target = __NodeNamed(bus, "route-a");

    // Compatibles pick one GPIO controller among two, and one clock child
    // among the children of two client nodes.
    rules.Compatibles = gpioOnly;
    rules.CompatibleCount = 1;
    CHECK(FdtFindControllerNodes(bus->Tree, shared, DEVICE_CONTROLLER_GPIO, &rules, &nodes) == OS_EOK);
    CHECK(nodes.GpioNode == __NodeNamed(bus, "gpio-a"));
    CHECK(FdtFindControllerNodes(bus->Tree, shared, DEVICE_CONTROLLER_CLOCK, &rules, &nodes) == OS_ENOENT);
    rules.Compatibles = served;
    rules.CompatibleCount = 2;
    CHECK(FdtFindControllerNodes(bus->Tree, shared, DEVICE_CONTROLLER_GPIO | DEVICE_CONTROLLER_CLOCK,
        &rules, &nodes) == OS_EOK);
    CHECK(nodes.GpioNode == __NodeNamed(bus, "gpio-a"));
    CHECK(!strcmp(FdtTreeNode(bus->Tree, nodes.ClockNode)->Name, "clocks") &&
          FdtCompatible(&FdtTreeNode(bus->Tree, nodes.ClockNode)->View, "test,clocks-a"));

    // The device's own node does not need to be named.
    CHECK(FdtFindControllerNodes(bus->Tree, __Phandle(bus, 206), DEVICE_CONTROLLER_GPIO, &rules, &nodes) == OS_EOK);
    CHECK(nodes.GpioNode == __Phandle(bus, 206));

    rules = (struct FdtControllerRules) { .Routes = routes, .RouteCount = 4 };
    routes[0] = (struct FdtClockRouteRule) { "test,route-target", 51, 12 };
    routes[1] = (struct FdtClockRouteRule) { "test,route-missing", 1, 2 };
    routes[2] = (struct FdtClockRouteRule) { "test,route-wide", 3, 4 };
    routes[3] = (struct FdtClockRouteRule) { "test,route-disabled", 5, 6 };
    CHECK(FdtFindControllerNodes(bus->Tree, mailbox, DEVICE_CONTROLLER_CLOCK, &rules, &nodes) == OS_EOK);
    CHECK(nodes.ClockNode == __Phandle(bus, 204) && nodes.RouteCount == 1);
    CHECK(nodes.Routes[0].Node == target && nodes.Routes[0].SourceClock == 51);
    CHECK(nodes.Routes[0].ControllerClock == 12);

    // GPIO alone resolves no routes.
    CHECK(FdtFindControllerNodes(bus->Tree, mailbox, DEVICE_CONTROLLER_GPIO, &rules, &nodes) == OS_EOK);
    CHECK(nodes.RouteCount == 0);

    // A device whose only clocks are routes is still a clock controller.
    rules.RouteCount = 1;
    CHECK(FdtFindControllerNodes(bus->Tree, other, DEVICE_CONTROLLER_CLOCK, &rules, &nodes) == OS_EOK);
    CHECK(nodes.ClockNode == FDT_CONTROLLER_NONE && nodes.RouteCount == 1 && nodes.Routes[0].Node == target);
    rules.Routes = &routes[1];
    rules.RouteCount = 3;
    CHECK(FdtFindControllerNodes(bus->Tree, other, DEVICE_CONTROLLER_CLOCK, &rules, &nodes) == OS_ENOENT);

    // Ambiguous routes, oversized lists and missing lists change nothing.
    saved = nodes;
    routes[1] = (struct FdtClockRouteRule) { "test,route-double", 1, 2 };
    rules = (struct FdtControllerRules) { .Routes = routes, .RouteCount = 2 };
    CHECK(FdtFindControllerNodes(bus->Tree, mailbox, DEVICE_CONTROLLER_CLOCK, &rules, &nodes) == OS_ENOTSUPPORTED);
    for (uint32_t i = 0; i < FDT_CONTROLLER_MAX_ROUTES + 1; i++) {
        routes[i] = (struct FdtClockRouteRule) { "test,route-target", i, i };
    }
    rules.RouteCount = FDT_CONTROLLER_MAX_ROUTES + 1;
    CHECK(FdtFindControllerNodes(bus->Tree, mailbox, DEVICE_CONTROLLER_CLOCK, &rules, &nodes) == OS_ENOTSUPPORTED);
    for (uint32_t i = 0; i < FDT_CONTROLLER_MAX_COMPATIBLES + 1; i++) {
        tooMany[i] = "test,clocks";
    }
    rules = (struct FdtControllerRules) { .Compatibles = tooMany, .CompatibleCount = FDT_CONTROLLER_MAX_COMPATIBLES + 1 };
    CHECK(FdtFindControllerNodes(bus->Tree, mailbox, DEVICE_CONTROLLER_CLOCK, &rules, &nodes) == OS_ENOTSUPPORTED);
    rules = (struct FdtControllerRules) { .CompatibleCount = 1 };
    CHECK(FdtFindControllerNodes(bus->Tree, mailbox, DEVICE_CONTROLLER_CLOCK, &rules, &nodes) == OS_EINVALPARAMS);
    rules = (struct FdtControllerRules) { .RouteCount = 1 };
    CHECK(FdtFindControllerNodes(bus->Tree, mailbox, DEVICE_CONTROLLER_CLOCK, &rules, &nodes) == OS_EINVALPARAMS);
    CHECK(!memcmp(&nodes, &saved, sizeof(nodes)));
}

static void
__ControllerRules(struct PlatformBus* bus, struct PlatformEntry* mailbox,
    struct PlatformEntry* held, struct PlatformEntry* never)
{
    struct DeviceControllerRequest body = { .Kinds = DEVICE_CONTROLLER_GPIO };
    unsigned int                   ioctls = g_ioctls;
    unsigned int                   lookups;

    // Devices wait for their missing owners. Devices without any stay bindable.
    CHECK(held->Consumer.Binding == DmConsumerBindingWaiting && !DmDeviceIsBindable(held->DeviceId));
    CHECK(never->Consumer.Binding == DmConsumerBindingWaiting && !DmDeviceIsBindable(never->DeviceId));
    CHECK(mailbox->Consumer.Binding == DmConsumerBindingAllowed &&
        __FindCompatible(bus, "test,device")->Consumer.Binding == DmConsumerBindingAllowed);

    // The wrappers reject bad masks without a request.
    CHECK(DeviceControllerEnable(mailbox->DeviceId, 0) == OS_EINVALPARAMS);
    CHECK(DeviceControllerEnable(mailbox->DeviceId, 0x80000000U) == OS_EINVALPARAMS);
    CHECK(DeviceControllerDisable(mailbox->DeviceId, 0) == OS_EINVALPARAMS);
    CHECK(g_ioctls == ioctls);

    // Only the assigned driver, only after DevicePrepare, only valid requests.
    g_ioctlPrincipal = 2;
    CHECK(DeviceControllerEnable(mailbox->DeviceId, DEVICE_CONTROLLER_GPIO) == OS_EPERMISSIONS);
    g_ioctlPrincipal = 1;
    CHECK(DeviceControllerEnable(mailbox->DeviceId, DEVICE_CONTROLLER_GPIO) == OS_EBUSY);
    CHECK(DmHandleIoctl(1, mailbox->DeviceId, OSIOCTLREQUEST_CONTROLLER_ENABLE, &body, 8) == OS_EINVALPARAMS);
    body.Kinds = 0x80000000U;
    CHECK(DmHandleIoctl(1, mailbox->DeviceId, OSIOCTLREQUEST_CONTROLLER_ENABLE, &body, sizeof(body)) == OS_EINVALPARAMS);
    CHECK(__Stage(mailbox, DevicePrepare) == OS_EOK);
    CHECK(DeviceControllerDisable(mailbox->DeviceId, DEVICE_CONTROLLER_GPIO) == OS_ENOENT);
    CHECK(mailbox->Consumer.Controller == NULL);

    // The controller rules come from the manifest of the driver the device
    // record names. A failed lookup fails the enable before anything changes.
    memset(&g_manifest, 0, sizeof(g_manifest));
    g_manifestStatus = OS_ENOENT;
    lookups = g_manifestLookups;
    CHECK(DeviceControllerEnable(mailbox->DeviceId, DEVICE_CONTROLLER_CLOCK) == OS_ENOENT);
    CHECK(DeviceControllerEnable(mailbox->DeviceId, DEVICE_CONTROLLER_GPIO) == OS_ENOENT);
    CHECK(mailbox->Consumer.Controller == NULL && g_manifestLookups == lookups + 2);
    g_manifestStatus = OS_EOK;

    // Only the binding job binds a waiting device. When the job cannot be
    // queued, the device keeps waiting, so the next release tries again.
    __ControllerJobsReset();
    g_controllerJobsFail = 1;
    CHECK(DeviceControllerEnable(mailbox->DeviceId, DEVICE_CONTROLLER_GPIO | DEVICE_CONTROLLER_CLOCK) == OS_EOK);
    CHECK(held->Consumer.Binding == DmConsumerBindingWaiting && g_controllerJobCount == 0 &&
        !DmDeviceIsBindable(held->DeviceId));
    g_controllerJobsFail = 0;
    CHECK(DeviceControllerDisable(mailbox->DeviceId, DEVICE_CONTROLLER_GPIO | DEVICE_CONTROLLER_CLOCK) == OS_EOK);

    // Enabling hands the waiting device to its driver from a job. The device
    // whose reset controller never gets an owner keeps waiting.
    __ControllerJobsReset();
    CHECK(DeviceControllerEnable(mailbox->DeviceId, DEVICE_CONTROLLER_GPIO | DEVICE_CONTROLLER_CLOCK) == OS_EOK);
    CHECK(held->Consumer.Binding == DmConsumerBindingAllowed && g_controllerJobCount == 1 &&
        !DmDeviceIsBindable(held->DeviceId));
    __ControllerJobsRun();
    CHECK(DmDeviceIsBindable(held->DeviceId));
    CHECK(never->Consumer.Binding == DmConsumerBindingWaiting && !DmDeviceIsBindable(never->DeviceId));

    // Enabling twice fails. The controller's device cannot stop while enabled.
    CHECK(DeviceControllerEnable(mailbox->DeviceId, DEVICE_CONTROLLER_CLOCK) == OS_EEXISTS);
    CHECK(__Stage(mailbox, DeviceStop) == OS_EBUSY);
}

static void
__ControllerClocks(struct PlatformBus* bus, struct PlatformEntry* mailbox, struct PlatformEntry* held)
{
    struct timespec start;
    uint64_t        rate = 0;

    // Clock found off: deviced starts it and stops it again on release.
    g_fakeController.Clocks[7] = 0;
    g_fakeController.SetEnabled = 0;
    CHECK(__Stage(held, DevicePrepare) == OS_EOK);
    CHECK(g_fakeController.SetEnabled == 1 && g_fakeController.Clocks[7] == 1);
    CHECK(g_fakeController.LastDevice == mailbox->DeviceId && g_fakeController.LastClock == 7);
    g_fakeController.Rate = 54000000;
    // The owner operations run without the dependency lock and without a
    // bus lock, and take the controller's operation lock themselves.
    CHECK(DmConsumerPreparedClockRate(&held->Consumer, 1, 0, &rate) == OS_EOK && rate == 54000000);

    // A minimum rate request goes to the controller driver with the clock and
    // the asked rate, and passes on the rate it answers. A clock that is fast
    // enough keeps its rate. Only the device's driver may ask, and only for a
    // clock entry.
    g_fakeController.MinRateRequests = 0;
    CHECK(DmConsumerPreparedClockSetMinRate(&held->Consumer, 1, 0, 27000000, &rate) == OS_EOK && rate == 54000000);
    CHECK(g_fakeController.LastMinimum == 27000000 && g_fakeController.LastClock == 7);
    CHECK(g_fakeController.LastDevice == mailbox->DeviceId);
    CHECK(DmConsumerPreparedClockSetMinRate(&held->Consumer, 1, 0, 108000000, &rate) == OS_EOK && rate == 108000000);
    CHECK(g_fakeController.LastMinimum == 108000000 && g_fakeController.Rate == 108000000);
    CHECK(g_fakeController.MinRateRequests == 2);
    CHECK(DmConsumerPreparedClockSetMinRate(&held->Consumer, 2, 0, 1000, &rate) == OS_EPERMISSIONS);
    CHECK(DmConsumerPreparedClockSetMinRate(&held->Consumer, 1, 99, 1000, &rate) == OS_EINVALPARAMS);
    CHECK(g_fakeController.MinRateRequests == 2);

    // The driver's error is passed on, and its OS_ENOTSUPPORTED is a failed
    // request, as for the rate read. The rate output is left alone.
    rate = 1;
    g_fakeController.Result = OS_EDEVFAULT;
    CHECK(DmConsumerPreparedClockSetMinRate(&held->Consumer, 1, 0, 216000000, &rate) == OS_EDEVFAULT && rate == 1);
    g_fakeController.Result = OS_ENOTSUPPORTED;
    CHECK(DmConsumerPreparedClockSetMinRate(&held->Consumer, 1, 0, 216000000, &rate) == OS_EDEVFAULT && rate == 1);
    g_fakeController.Result = OS_EOK;
    CHECK(g_fakeController.Rate == 108000000);

    // A driver that never answers fails the request at the deadline. The
    // request is abandoned and the controller stays enabled.
    g_fakeController.Mode = FakeControllerSilent;
    g_fakeController.Abandoned = 0;
    start = g_fakeNow;
    CHECK(DmConsumerPreparedClockSetMinRate(&held->Consumer, 1, 0, 216000000, &rate) == OS_ETIMEOUT && rate == 1);
    CHECK(__FakeElapsedMs(&start) == DM_CONTROLLER_CALL_DEADLINE_MS);
    CHECK(g_fakeController.Abandoned == 1 && mailbox->Consumer.Controller->State == DmControllerWorking);
    g_fakeController.Mode = FakeControllerAnswers;
    g_fakeController.Rate = 54000000;

    // Disabling fails while the clock is in use, and leaves GPIO enabled too.
    CHECK(DeviceControllerDisable(mailbox->DeviceId, DEVICE_CONTROLLER_CLOCK) == OS_EBUSY);
    CHECK(DeviceControllerDisable(mailbox->DeviceId, DEVICE_CONTROLLER_GPIO | DEVICE_CONTROLLER_CLOCK) == OS_EBUSY);
    CHECK(DmGpioIsReady(__Phandle(bus, 203)));
    CHECK(__Stage(held, DeviceStop) == OS_EOK);
    CHECK(g_fakeController.SetEnabled == 2 && g_fakeController.Clocks[7] == 0);

    // Clock found on: deviced neither starts nor stops it.
    g_fakeController.Clocks[7] = 1;
    g_fakeController.SetEnabled = 0;
    CHECK(__Stage(held, DevicePrepare) == OS_EOK);
    CHECK(__Stage(held, DeviceStop) == OS_EOK);
    CHECK(g_fakeController.SetEnabled == 0 && g_fakeController.Clocks[7] == 1);

    // The driver's error reaches the device that is being prepared.
    g_fakeController.Clocks[7] = 0;
    g_fakeController.Result = OS_EDEVFAULT;
    CHECK(__Stage(held, DevicePrepare) == OS_EDEVFAULT && held->Consumer.Preparation == NULL);
    g_fakeController.Result = OS_EOK;

    // A driver that never answers fails the request at the deadline. The
    // request is abandoned and the controller stays enabled.
    g_fakeController.Mode = FakeControllerSilent;
    g_fakeController.Abandoned = 0;
    start = g_fakeNow;
    CHECK(__Stage(held, DevicePrepare) == OS_ETIMEOUT && held->Consumer.Preparation == NULL);
    CHECK(__FakeElapsedMs(&start) == DM_CONTROLLER_CALL_DEADLINE_MS);
    CHECK(g_fakeController.Abandoned == 1 && mailbox->Consumer.Controller != NULL);
    g_fakeController.Mode = FakeControllerAnswers;

    // The reset requests take the same path through calls.c as the clock
    // requests: the line and the device go to the driver, its answer comes
    // back unchanged, and a driver that never answers fails the request at
    // the deadline while the controller stays enabled. A request to the
    // driver is made with the controller's operation lock held.
    usched_mtx_lock(&mailbox->Consumer.Controller->OperationLock);
    CHECK(DmControllerResetDeassert(mailbox->Consumer.Controller, 5) == OS_EOK);
    CHECK(g_fakeController.ResetDeasserts == 1 && g_fakeController.LastResetLine == 5);
    CHECK(g_fakeController.LastDevice == mailbox->DeviceId);
    g_fakeController.Result = OS_EDEVFAULT;
    CHECK(DmControllerResetAssert(mailbox->Consumer.Controller, 6) == OS_EDEVFAULT);
    CHECK(g_fakeController.ResetAsserts == 1 && g_fakeController.LastResetLine == 6);
    g_fakeController.Result = OS_EOK;
    g_fakeController.Mode = FakeControllerSilent;
    g_fakeController.Abandoned = 0;
    start = g_fakeNow;
    CHECK(DmControllerResetAssert(mailbox->Consumer.Controller, 6) == OS_ETIMEOUT);
    CHECK(__FakeElapsedMs(&start) == DM_CONTROLLER_CALL_DEADLINE_MS && g_fakeController.Abandoned == 1);
    CHECK(mailbox->Consumer.Controller->State == DmControllerWorking);
    g_fakeController.Mode = FakeControllerAnswers;

    // The power domain request takes the same path.
    CHECK(DmControllerPowerDomainSetEnabled(mailbox->Consumer.Controller, 1, 1) == OS_EOK);
    CHECK(g_fakeController.PowerDomainRequests == 1 && g_fakeController.LastPowerDomain == 1);
    CHECK(g_fakeController.LastDevice == mailbox->DeviceId);
    g_fakeController.Result = OS_EDEVFAULT;
    CHECK(DmControllerPowerDomainSetEnabled(mailbox->Consumer.Controller, 2, 0) == OS_EDEVFAULT);
    CHECK(g_fakeController.PowerDomainRequests == 2 && g_fakeController.LastPowerDomain == 2);
    g_fakeController.Result = OS_EOK;
    usched_mtx_unlock(&mailbox->Consumer.Controller->OperationLock);
}

static void
__ControllerKeptRecord(struct PlatformBus* bus, struct PlatformEntry* mailbox, struct PlatformEntry* held)
{
    struct DmController* controller;
    uint32_t                   clockNodes;
    unsigned int               requests;
    uint64_t                   rate;

    // The registration of a clock node points into the controller record.
    // While a device holds a clock, the registration and the record both
    // stay, whatever asks for them to go.
    g_fakeController.Clocks[7] = 0;
    CHECK(__Stage(held, DevicePrepare) == OS_EOK);
    controller = mailbox->Consumer.Controller;
    clockNodes = controller->ClockNodeCount;
    CHECK(clockNodes != 0);
    __TestLock(bus);
    CHECK(DmControllerClocksUnregister(controller) == OS_EBUSY);
    CHECK(controller->ClockNodeCount == clockNodes);
    for (uint32_t i = 0; i < clockNodes; i++) {
        CHECK(__FindOwner(controller->ClockNodes[i].Node, FdtPlatformClock) != NULL);
    }
    CHECK(__ControllerFree(controller) == OS_EBUSY);
    CHECK(mailbox->Consumer.Controller == controller && controller->State == DmControllerEnded);
    CHECK(controller->ClockNodeCount == clockNodes);
    __TestUnlock(bus);

    // An ended controller gets no more requests, also no minimum rate.
    requests = g_fakeController.Requests;
    CHECK(DmConsumerPreparedClockSetMinRate(&held->Consumer, 1, 0, 1000, &rate) == OS_ENOTCONNECTED);
    CHECK(g_fakeController.Requests == requests);

    // The release reaches the record through the registration. Had the record
    // been freed, the address sanitizer would stop the test here. With the
    // last user gone, the ended record is freed.
    CHECK(__Stage(held, DeviceStop) == OS_EOK);
    CHECK(mailbox->Consumer.Controller == NULL);
    CHECK(DeviceControllerEnable(mailbox->DeviceId, DEVICE_CONTROLLER_GPIO) == OS_EOK);

    // With a clock route the controller has two clock nodes. A clock held on
    // the first node refuses the call before the second node is unregistered.
    strcpy(g_manifest.ClockRoutes[0].Compatible, "test,route-target");
    g_manifest.ClockRoutes[0].Clock = 51;
    g_manifest.ClockRoutes[0].ControllerClock = 12;
    g_manifest.ClockRouteCount = 1;
    CHECK(DeviceControllerEnable(mailbox->DeviceId, DEVICE_CONTROLLER_CLOCK) == OS_EOK);
    controller = mailbox->Consumer.Controller;
    CHECK(controller->ClockNodeCount == 2);
    CHECK(__Stage(held, DevicePrepare) == OS_EOK);
    __TestLock(bus);
    CHECK(DmDependencyUsers(controller->ClockNodes[0].Node, FdtPlatformClock) == 1);
    CHECK(DmDependencyUsers(controller->ClockNodes[1].Node, FdtPlatformClock) == 0);
    CHECK(DmControllerClocksUnregister(controller) == OS_EBUSY);
    CHECK(controller->ClockNodeCount == 2);
    CHECK(__FindOwner(controller->ClockNodes[1].Node, FdtPlatformClock) != NULL);
    __TestUnlock(bus);
    CHECK(DeviceControllerDisable(mailbox->DeviceId, DEVICE_CONTROLLER_CLOCK) == OS_EBUSY);
    CHECK(__Stage(held, DeviceStop) == OS_EOK);

    // Back to the one clock node the tests after this one expect.
    CHECK(DeviceControllerDisable(mailbox->DeviceId, DEVICE_CONTROLLER_CLOCK) == OS_EOK);
    memset(&g_manifest, 0, sizeof(g_manifest));
    CHECK(DeviceControllerEnable(mailbox->DeviceId, DEVICE_CONTROLLER_CLOCK) == OS_EOK);
    CHECK(mailbox->Consumer.Controller->ClockNodeCount == 1);
}

static void
__ControllerGpio(struct PlatformBus* bus, struct PlatformEntry* mailbox)
{
    uint32_t expander = __Phandle(bus, 203);
    uint32_t value = 7;

    // The line requests take the locks they need themselves.
    CHECK(DmGpioSetDirection(expander, 4, DM_GPIO_OUTPUT, 1) == OS_EOK);
    CHECK(g_fakeController.Directions[4] == DM_GPIO_OUTPUT && g_fakeController.Lines[4] == 1);
    CHECK(DmGpioSetValue(expander, 4, 0) == OS_EOK && g_fakeController.Lines[4] == 0);
    CHECK(DmGpioGetValue(expander, 4, &value) == OS_EOK && value == 0);
    CHECK(DmGpioSetValue(expander, 4, 2) == OS_EINVALPARAMS);
    CHECK(DmGpioSetDirection(expander, 4, DM_GPIO_INPUT, 1) == OS_EINVALPARAMS);
    CHECK(DmGpioSetDirection(expander, 4, 3, 0) == OS_EINVALPARAMS);
    CHECK(DmGpioSetValue(__Phandle(bus, 206), 1, 1) == OS_ENOENT);
    g_fakeController.Result = OS_EDEVFAULT;
    CHECK(DmGpioGetValue(expander, 4, &value) == OS_EDEVFAULT);
    g_fakeController.Result = OS_EOK;
    __TestLock(bus);
    CHECK(DmGpioAddUser(expander) == OS_EOK);
    __TestUnlock(bus);

    // A GPIO user blocks disabling GPIO until it is gone.
    CHECK(DeviceControllerDisable(mailbox->DeviceId, DEVICE_CONTROLLER_GPIO) == OS_EBUSY);
    __TestLock(bus);
    DmGpioRemoveUser(expander);
    __TestUnlock(bus);
    CHECK(DeviceControllerDisable(mailbox->DeviceId, DEVICE_CONTROLLER_GPIO) == OS_EOK);
    CHECK(DmGpioSetValue(expander, 4, 1) == OS_ENOENT);
    CHECK(DeviceControllerEnable(mailbox->DeviceId, DEVICE_CONTROLLER_GPIO) == OS_EOK);
}

// Controllers of the ACPI device bus (stage N3 of docs/acpi-input-design.md):
// records keyed by a namespace path, the waits for them, and the GPIO
// interrupt routes. The mailbox device stands in for the ACPI device of the
// controller, as only its registry entry and driver are used.
static void
__ControllerAcpi(struct PlatformBus* bus, struct PlatformEntry* mailbox)
{
    const char*                    path = "\\_SB_.GIO0";
    struct DmDependencyConsumer    acpi = { .Name = path };
    struct DeviceControllerRequest request;
    uint32_t                       resource = 0;
    uuid_t                         deviceId = UUID_INVALID;
    uuid_t                         driver = UUID_INVALID;
    unsigned int                   requests;

    // The record of a path is read and changed under the dependency lock.
    // The interrupt requests take the locks they need themselves.
    // Nothing enabled the path yet, and an empty path never gets a controller.
    DmDependencyLock();
    CHECK(DmWaitingForController(path, DEVICE_CONTROLLER_GPIO));
    DmDependencyUnlock();
    DmDependencyLock();
    CHECK(DmWaitingForController("", DEVICE_CONTROLLER_I2C));
    DmDependencyUnlock();
    DmDependencyLock();
    CHECK(DmControllerAcpiTarget(path, DEVICE_CONTROLLER_GPIO, &deviceId, &driver) == OS_ENOENT);
    DmDependencyUnlock();

    // Clocks, reset lines, power domains and the firmware have no ACPI
    // description, and unknown bits are refused before anything is recorded.
    request.Kinds = DEVICE_CONTROLLER_CLOCK;
    DmDependencyLock();
    CHECK(DmControllerControlAcpi(&acpi, path, mailbox->DeviceId, g_ioctlPrincipal, OSIOCTLREQUEST_CONTROLLER_ENABLE,
                                  &request, sizeof(request)) == OS_ENOTSUPPORTED);
    DmDependencyUnlock();
    request.Kinds = DEVICE_CONTROLLER_RESET;
    DmDependencyLock();
    CHECK(DmControllerControlAcpi(&acpi, path, mailbox->DeviceId, g_ioctlPrincipal, OSIOCTLREQUEST_CONTROLLER_ENABLE,
                                  &request, sizeof(request)) == OS_ENOTSUPPORTED);
    DmDependencyUnlock();
    request.Kinds = DEVICE_CONTROLLER_POWER_DOMAIN;
    DmDependencyLock();
    CHECK(DmControllerControlAcpi(&acpi, path, mailbox->DeviceId, g_ioctlPrincipal, OSIOCTLREQUEST_CONTROLLER_ENABLE,
                                  &request, sizeof(request)) == OS_ENOTSUPPORTED);
    DmDependencyUnlock();
    request.Kinds = 0x80;
    DmDependencyLock();
    CHECK(DmControllerControlAcpi(&acpi, path, mailbox->DeviceId, g_ioctlPrincipal, OSIOCTLREQUEST_CONTROLLER_ENABLE,
                                  &request, sizeof(request)) == OS_EINVALPARAMS);
    DmDependencyUnlock();
    CHECK(acpi.Controller == NULL);

    // GPIO first: the path stops waiting for GPIO, not for I2C.
    request.Kinds = DEVICE_CONTROLLER_GPIO;
    DmDependencyLock();
    CHECK(DmControllerControlAcpi(&acpi, path, mailbox->DeviceId, g_ioctlPrincipal, OSIOCTLREQUEST_CONTROLLER_ENABLE,
                                  &request, sizeof(request)) == OS_EOK);
    DmDependencyUnlock();
    CHECK(acpi.Controller != NULL && acpi.Controller->AcpiPath == path);
    DmDependencyLock();
    CHECK(!DmWaitingForController(path, DEVICE_CONTROLLER_GPIO));
    DmDependencyUnlock();
    DmDependencyLock();
    CHECK(DmWaitingForController(path, DEVICE_CONTROLLER_I2C));
    DmDependencyUnlock();
    DmDependencyLock();
    CHECK(DmWaitingForController("\\_SB_.IC20", DEVICE_CONTROLLER_GPIO));
    DmDependencyUnlock();
    DmDependencyLock();
    CHECK(DmControllerAcpiTarget(path, DEVICE_CONTROLLER_GPIO, &deviceId, &driver) == OS_EOK);
    DmDependencyUnlock();
    CHECK(deviceId == mailbox->DeviceId && driver != UUID_INVALID);
    DmDependencyLock();
    CHECK(DmControllerAcpiTarget(path, DEVICE_CONTROLLER_I2C, &deviceId, &driver) == OS_ENOENT);
    DmDependencyUnlock();
    DmDependencyLock();
    CHECK(DmControllerControlAcpi(&acpi, path, mailbox->DeviceId, g_ioctlPrincipal, OSIOCTLREQUEST_CONTROLLER_ENABLE,
                                  &request, sizeof(request)) == OS_EEXISTS);
    DmDependencyUnlock();
    request.Kinds = DEVICE_CONTROLLER_I2C;
    DmDependencyLock();
    CHECK(DmControllerControlAcpi(&acpi, path, mailbox->DeviceId, g_ioctlPrincipal, OSIOCTLREQUEST_CONTROLLER_ENABLE,
                                  &request, sizeof(request)) == OS_EOK);
    DmDependencyUnlock();
    DmDependencyLock();
    CHECK(!DmWaitingForController(path, DEVICE_CONTROLLER_I2C));
    DmDependencyUnlock();
    // A Device Tree GPIO lookup never finds the ACPI record.
    DmDependencyLock();
    CHECK(DmGpioFindController(__Phandle(bus, 206)) == NULL);
    DmDependencyUnlock();

    // The route of a pin: kind 1 (direct) is passed on with its resource,
    // any other kind and the driver's refusal are no route.
    g_fakeController.Result = OS_EOK;
    g_fakeController.RouteKind = 1;
    g_fakeController.RouteIndex = 11;
    CHECK(DmGpioInterruptRouteAcpi(path, 0x2C0, 0x13, &resource) == OS_EOK && resource == 11);
    CHECK(g_fakeController.LastPin == 0x2C0 && g_fakeController.LastFlags == 0x13);
    g_fakeController.RouteKind = 2;
    resource = 0;
    CHECK(DmGpioInterruptRouteAcpi(path, 0x2C0, 0x13, &resource) == OS_ENOTSUPPORTED && resource == 0);
    g_fakeController.RouteKind = 1;
    g_fakeController.Result = OS_ENOTSUPPORTED;
    CHECK(DmGpioInterruptRouteAcpi(path, 0x33, 0x3, &resource) == OS_ENOTSUPPORTED && resource == 0);
    g_fakeController.Result = OS_EOK;
    requests = g_fakeController.Requests;
    CHECK(DmGpioInterruptRouteAcpi("\\_SB_.IC20", 0x2C0, 0x3, &resource) == OS_ENOENT);
    CHECK(g_fakeController.Requests == requests);

    // A connected pin is a user of the controller until it is disconnected.
    CHECK(DmGpioInterruptConnectAcpi(path, 0x2C0, 0x3, 751) == OS_EOK);
    CHECK(g_fakeController.LastLine == 751 && g_fakeController.Connects == 1);
    request.Kinds = DEVICE_CONTROLLER_GPIO;
    DmDependencyLock();
    CHECK(DmControllerControlAcpi(&acpi, path, mailbox->DeviceId, g_ioctlPrincipal, OSIOCTLREQUEST_CONTROLLER_DISABLE,
                                  &request, sizeof(request)) == OS_EBUSY);
    DmDependencyUnlock();
    CHECK(DmGpioInterruptDisconnectAcpi(path, 0x2C0) == OS_EOK && g_fakeController.Disconnects == 1);
    CHECK(DmGpioInterruptDisconnectAcpi(path, 0x2C0) == OS_ENOENT && g_fakeController.Disconnects == 1);
    // A failed connect adds no user.
    g_fakeController.Result = OS_ENOTSUPPORTED;
    CHECK(DmGpioInterruptConnectAcpi(path, 0x380, 0x3, 658) == OS_ENOTSUPPORTED);
    g_fakeController.Result = OS_EOK;

    // Two consumers of one controller: each connected pin is one user, and
    // the controller stays busy until the last one is disconnected.
    CHECK(DmGpioInterruptConnectAcpi(path, 0x2C0, 0x3, 751) == OS_EOK);
    CHECK(DmGpioInterruptConnectAcpi(path, 0x380, 0x3, 658) == OS_EOK);
    CHECK(acpi.Controller->GpioUsers == 2);
    // A disconnect without an answer keeps the user. The retry finds the pin
    // idle in the driver (OS_ENOENT), which counts as disconnected.
    g_fakeController.Result = OS_ETIMEOUT;
    CHECK(DmGpioInterruptDisconnectAcpi(path, 0x2C0) == OS_ETIMEOUT && acpi.Controller->GpioUsers == 2);
    g_fakeController.Result = OS_ENOENT;
    CHECK(DmGpioInterruptDisconnectAcpi(path, 0x2C0) == OS_ENOTCONNECTED && acpi.Controller->GpioUsers == 1);
    g_fakeController.Result = OS_EOK;
    request.Kinds = DEVICE_CONTROLLER_GPIO;
    DmDependencyLock();
    CHECK(DmControllerControlAcpi(&acpi, path, mailbox->DeviceId, g_ioctlPrincipal, OSIOCTLREQUEST_CONTROLLER_DISABLE,
                                  &request, sizeof(request)) == OS_EBUSY);
    DmDependencyUnlock();

    // The controller ends with a user: a request that can't reach the driver
    // ends it. Its pin then counts down without a request, as nothing can be
    // undone, and the path waits again.
    g_fakeController.Result = OS_ECONNABORTED;
    CHECK(DmGpioInterruptConnectAcpi(path, 0x400, 0x3, 4147) == OS_ECONNABORTED);
    CHECK(acpi.Controller->State == DmControllerEnded && acpi.Controller->GpioUsers == 1);
    DmDependencyLock();
    CHECK(DmWaitingForController(path, DEVICE_CONTROLLER_GPIO));
    DmDependencyUnlock();
    g_fakeController.Result = OS_EOK;
    requests = g_fakeController.Requests;
    CHECK(DmGpioInterruptDisconnectAcpi(path, 0x380) == OS_ENOTCONNECTED && acpi.Controller->GpioUsers == 0);
    CHECK(g_fakeController.Requests == requests);
    // A new run of the driver enables the path again.
    request.Kinds = DEVICE_CONTROLLER_GPIO | DEVICE_CONTROLLER_I2C;
    DmDependencyLock();
    CHECK(DmControllerControlAcpi(&acpi, path, mailbox->DeviceId, g_ioctlPrincipal, OSIOCTLREQUEST_CONTROLLER_ENABLE,
                                  &request, sizeof(request)) == OS_EOK);
    DmDependencyUnlock();
    CHECK(acpi.Controller != NULL && acpi.Controller->State == DmControllerWorking);
    DmDependencyLock();
    CHECK(!DmWaitingForController(path, DEVICE_CONTROLLER_GPIO));
    DmDependencyUnlock();

    request.Kinds = DEVICE_CONTROLLER_GPIO | DEVICE_CONTROLLER_I2C;
    DmDependencyLock();
    CHECK(DmControllerControlAcpi(&acpi, path, mailbox->DeviceId, g_ioctlPrincipal, OSIOCTLREQUEST_CONTROLLER_DISABLE,
                                  &request, sizeof(request)) == OS_EOK);
    DmDependencyUnlock();
    DmDependencyLock();
    CHECK(acpi.Controller == NULL && DmWaitingForController(path, DEVICE_CONTROLLER_GPIO));
    DmDependencyUnlock();
}

// The record whose driver calls the cases below watch, and what the job
// that runs during a call saw.
static struct DmDependencyConsumer* g_flightConsumer;
static struct DmController*         g_flightRecord;
static unsigned int                 g_flightJobs;

// Checks that the call that is out is counted, while another job runs.
static void
__FlightCounted(void)
{
    DmDependencyLock();
    CHECK(g_flightRecord->CallsInFlight == 1);
    DmDependencyUnlock();
    g_flightJobs++;
}

// The record's device goes away while the call is out. Collect keeps the
// record, because the call is counted.
static void
__FlightEnded(void)
{
    DmDependencyLock();
    CHECK(g_flightRecord->CallsInFlight == 1);
    DmControllerEnd(g_flightConsumer);
    DmControllerCollect();
    CHECK(g_flightConsumer->Controller == g_flightRecord && g_flightRecord->State == DmControllerEnded);
    DmDependencyUnlock();
    g_flightJobs++;
}

// Starts watching the next call to the record of consumer.
static void
__FlightWatch(struct DmDependencyConsumer* consumer, void (*job)(void))
{
    g_flightConsumer = consumer;
    g_flightRecord = consumer->Controller;
    g_flightJobs = 0;
    g_duringDriverCall = job;
}

// Checks that the watched call ran the job and left the count at zero.
static void
__FlightDone(void)
{
    CHECK(g_flightJobs == 1 && g_duringDriverCall == NULL);
    DmDependencyLock();
    CHECK(g_flightRecord->CallsInFlight == 0);
    DmDependencyUnlock();
}

// Frees what can be freed, and checks that the watched record is gone.
static void
__FlightCollected(void)
{
    DmDependencyLock();
    DmControllerCollect();
    DmDependencyUnlock();
    CHECK(g_flightConsumer->Controller == NULL);
    g_flightRecord = NULL;
}

// The calls to drivers that no user of the record covers: the display stop,
// and the interrupt route and connect of the ACPI bus. Each counts itself as
// a call in flight on every path, and the record stays while it is out.
static void
__ControllerCallsInFlight(struct PlatformBus* bus, struct PlatformEntry* mailbox)
{
    const char*                    path = "\\_SB_.GIO1";
    struct DmDependencyConsumer    acpi = { .Name = path };
    struct DeviceControllerRequest request = { .Kinds = DEVICE_CONTROLLER_GPIO };
    uint32_t                       resource;

    (void)bus;

    // The display stop: an answer, a driver error, a timeout and a gone
    // driver.
    CHECK(DeviceControllerEnable(mailbox->DeviceId, DEVICE_CONTROLLER_FIRMWARE) == OS_EOK);
    __FlightWatch(&mailbox->Consumer, __FlightCounted);
    CHECK(DmFirmwareStopDisplay() == OS_EOK);
    __FlightDone();
    __FlightWatch(&mailbox->Consumer, __FlightCounted);
    g_fakeController.Result = OS_EDEVFAULT;
    CHECK(DmFirmwareStopDisplay() == OS_EDEVFAULT);
    g_fakeController.Result = OS_EOK;
    __FlightDone();
    __FlightWatch(&mailbox->Consumer, __FlightCounted);
    g_fakeController.Mode = FakeControllerSilent;
    CHECK(DmFirmwareStopDisplay() == OS_ETIMEOUT);
    g_fakeController.Mode = FakeControllerAnswers;
    __FlightDone();
    // The device goes away while the stop is out. The stop finishes, and the
    // record is freed by the next collect.
    __FlightWatch(&mailbox->Consumer, __FlightEnded);
    CHECK(DmFirmwareStopDisplay() == OS_EOK);
    __FlightDone();
    __FlightCollected();
    // A gone driver ends the controller on the request that finds it gone.
    CHECK(__Stage(mailbox, DeviceStop) == OS_EOK);
    CHECK(__Stage(mailbox, DevicePrepare) == OS_EOK);
    CHECK(DeviceControllerEnable(mailbox->DeviceId, DEVICE_CONTROLLER_FIRMWARE) == OS_EOK);
    __FlightWatch(&mailbox->Consumer, NULL);
    g_fakeController.Mode = FakeControllerSendFails;
    CHECK(DmFirmwareStopDisplay() == OS_ECONNABORTED);
    g_fakeController.Mode = FakeControllerAnswers;
    CHECK(g_flightRecord->State == DmControllerEnded && g_flightRecord->CallsInFlight == 0);
    __FlightCollected();
    printf("display stop counted as a call in flight: passed\n");

    // The interrupt route of a pin: a route, no route from the driver, a
    // route kind deviced does not know, and a gone driver.
    DmDependencyLock();
    CHECK(DmControllerControlAcpi(&acpi, path, mailbox->DeviceId, g_ioctlPrincipal, OSIOCTLREQUEST_CONTROLLER_ENABLE,
                                  &request, sizeof(request)) == OS_EOK);
    DmDependencyUnlock();
    g_fakeController.RouteKind = 1;
    g_fakeController.RouteIndex = 0;
    __FlightWatch(&acpi, __FlightCounted);
    CHECK(DmGpioInterruptRouteAcpi(path, 0x10, 0x3, &resource) == OS_EOK);
    __FlightDone();
    __FlightWatch(&acpi, __FlightCounted);
    g_fakeController.Result = OS_ENOTSUPPORTED;
    CHECK(DmGpioInterruptRouteAcpi(path, 0x10, 0x3, &resource) == OS_ENOTSUPPORTED);
    g_fakeController.Result = OS_EOK;
    __FlightDone();
    __FlightWatch(&acpi, __FlightCounted);
    g_fakeController.RouteKind = 2;
    CHECK(DmGpioInterruptRouteAcpi(path, 0x10, 0x3, &resource) == OS_ENOTSUPPORTED);
    g_fakeController.RouteKind = 1;
    __FlightDone();
    // The device goes away while the route request is out.
    __FlightWatch(&acpi, __FlightEnded);
    CHECK(DmGpioInterruptRouteAcpi(path, 0x10, 0x3, &resource) == OS_EOK);
    __FlightDone();
    __FlightCollected();
    printf("interrupt route counted as a call in flight: passed\n");

    // The connect of a pin: a connect, a refusal, and the device going away
    // while the connect is out. A connected pin counts as a GPIO user once
    // the call returns, so the record stays until its disconnect.
    DmDependencyLock();
    CHECK(DmControllerControlAcpi(&acpi, path, mailbox->DeviceId, g_ioctlPrincipal, OSIOCTLREQUEST_CONTROLLER_ENABLE,
                                  &request, sizeof(request)) == OS_EOK);
    DmDependencyUnlock();
    __FlightWatch(&acpi, __FlightCounted);
    CHECK(DmGpioInterruptConnectAcpi(path, 0x10, 0x3, 700) == OS_EOK);
    __FlightDone();
    CHECK(acpi.Controller->GpioUsers == 1);
    CHECK(DmGpioInterruptDisconnectAcpi(path, 0x10) == OS_EOK && acpi.Controller->GpioUsers == 0);
    __FlightWatch(&acpi, __FlightCounted);
    g_fakeController.Result = OS_ENOTSUPPORTED;
    CHECK(DmGpioInterruptConnectAcpi(path, 0x10, 0x3, 700) == OS_ENOTSUPPORTED);
    g_fakeController.Result = OS_EOK;
    __FlightDone();
    CHECK(acpi.Controller->GpioUsers == 0);
    __FlightWatch(&acpi, __FlightEnded);
    CHECK(DmGpioInterruptConnectAcpi(path, 0x10, 0x3, 700) == OS_EOK);
    __FlightDone();
    CHECK(acpi.Controller == g_flightRecord && g_flightRecord->GpioUsers == 1);
    DmDependencyLock();
    DmControllerCollect();
    DmDependencyUnlock();
    CHECK(acpi.Controller == g_flightRecord);
    CHECK(DmGpioInterruptDisconnectAcpi(path, 0x10) == OS_ENOTCONNECTED);
    __FlightCollected();
    printf("interrupt connect counted as a call in flight: passed\n");

    // The cases after this one expect the mailbox as a GPIO and clock
    // controller.
    CHECK(DeviceControllerEnable(mailbox->DeviceId, DEVICE_CONTROLLER_GPIO | DEVICE_CONTROLLER_CLOCK) == OS_EOK);
}

static void
__ControllerGone(struct PlatformBus* bus, struct PlatformEntry* mailbox, struct PlatformEntry* held)
{
    uint32_t     expander = __Phandle(bus, 203);
    uint32_t     value;
    unsigned int requests;

    // A request that cannot be sent means the driver is gone. The controller
    // ends, and later requests fail inside deviced without being sent.
    g_fakeController.Mode = FakeControllerSendFails;
    CHECK(DmGpioGetValue(expander, 4, &value) == OS_ECONNABORTED);
    __TestLock(bus);
    CHECK(!DmGpioIsReady(expander));
    __TestUnlock(bus);
    requests = g_fakeController.Requests;
    CHECK(DmGpioSetValue(expander, 4, 1) == OS_ENOTCONNECTED);
    __TestLock(bus);
    CHECK(DmGpioAddUser(expander) == OS_ENOTCONNECTED);
    __TestUnlock(bus);
    CHECK(g_fakeController.Requests == requests);

    // The ended clock owner no longer counts, and the record is freed by the
    // next request because nothing uses it.
    CHECK(__Stage(held, DevicePrepare) == OS_ENOTSUPPORTED);
    CHECK(mailbox->Consumer.Controller == NULL);
    g_fakeController.Mode = FakeControllerTransportError;
    CHECK(DeviceControllerEnable(mailbox->DeviceId, DEVICE_CONTROLLER_CLOCK) == OS_EOK);
    CHECK(__Stage(held, DevicePrepare) == OS_ECONNABORTED && mailbox->Consumer.Controller == NULL);

    // Enabling again replaces the ended record.
    g_fakeController.Mode = FakeControllerAnswers;
    CHECK(DeviceControllerEnable(mailbox->DeviceId, DEVICE_CONTROLLER_GPIO | DEVICE_CONTROLLER_CLOCK) == OS_EOK);

    // The device going away ends its controller. While a consumer still holds
    // a clock, the record stays, blocks a new enable, and is freed on release
    // without another request to the gone driver.
    g_fakeController.Clocks[7] = 0;
    CHECK(__Stage(held, DevicePrepare) == OS_EOK && g_fakeController.Clocks[7] == 1);
    __TestLock(bus);
    DmControllerEnd(&mailbox->Consumer);
    __TestUnlock(bus);
    CHECK(mailbox->Consumer.Controller != NULL);
    CHECK(DeviceControllerEnable(mailbox->DeviceId, DEVICE_CONTROLLER_GPIO) == OS_EBUSY);
    requests = g_fakeController.Requests;
    CHECK(__Stage(held, DeviceStop) == OS_EOK);
    CHECK(g_fakeController.Requests == requests && mailbox->Consumer.Controller == NULL);

    // The freed record has left the list of controllers too. No other device
    // is a controller here, so the list is empty.
    CHECK(DmControllerNext(NULL) == NULL);
    __TestLock(bus);
    DmControllerEnd(&mailbox->Consumer);
    __TestUnlock(bus);
    CHECK(__Stage(mailbox, DeviceStop) == OS_EOK);
}

// The process of a controller's driver ended (__PlatformDriverLost). The
// controller ends at once, so no request goes to the ended driver, and the
// dependencies of its device are released. A consumer that still holds a
// clock keeps the ended record, until it gives the clock back.
static void
__ControllerDriverLost(struct PlatformEntry* mailbox, struct PlatformEntry* held)
{
    struct DmController* controller;

    CHECK(__Stage(mailbox, DevicePrepare) == OS_EOK);
    CHECK(DeviceControllerEnable(mailbox->DeviceId, DEVICE_CONTROLLER_GPIO | DEVICE_CONTROLLER_CLOCK) == OS_EOK);
    g_fakeController.Clocks[7] = 0;
    CHECK(__Stage(held, DevicePrepare) == OS_EOK && g_fakeController.Clocks[7] == 1);
    controller = mailbox->Consumer.Controller;
    CHECK(controller != NULL && controller->State == DmControllerWorking);

    CHECK(g_platformDeviceOperations.DriverLost != NULL && g_lockCount == 0);
    g_lostConsumer = &mailbox->Consumer;
    g_platformDeviceOperations.DriverLost(mailbox);
    g_lostConsumer = NULL;
    CHECK(g_lockCount == 0 && !DmConsumerIsBusy(&mailbox->Consumer));
    CHECK(mailbox->Consumer.Controller == controller && controller->State == DmControllerEnded);
    CHECK(mailbox->Consumer.Preparation == NULL);

    // The last user frees the ended record.
    CHECK(__Stage(held, DeviceStop) == OS_EOK);
    CHECK(mailbox->Consumer.Controller == NULL && DmControllerNext(NULL) == NULL);
}

static void
__ControllerSynthetic(struct PlatformBus* bus)
{
    struct PlatformEntry* mailbox = __EntryNamed(bus, "mailbox@2000");
    struct PlatformEntry* held = __FindCompatible(bus, "test,held");
    struct PlatformEntry* never = __FindCompatible(bus, "test,never");

    memset(&g_fakeController, 0, sizeof(g_fakeController));
    __ControllerDecoding(bus);
    __ControllerRuleDecoding(bus);
    __ControllerRules(bus, mailbox, held, never);
    __ControllerClocks(bus, mailbox, held);
    __ControllerKeptRecord(bus, mailbox, held);
    __ControllerGpio(bus, mailbox);
    __ControllerAcpi(bus, mailbox);
    __ControllerCallsInFlight(bus, mailbox);
    __ControllerGone(bus, mailbox, held);
    __ControllerDriverLost(mailbox, held);
    CHECK(mailbox->Consumer.Controller == NULL && held->Consumer.Preparation == NULL && mailbox->Consumer.Preparation == NULL);
}
