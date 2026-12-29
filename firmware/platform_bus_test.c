#include "../../services/deviced/core/io.c"
/** Exercise real DT decoding, registry publication, matching and provider lifetime. */
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>
#include <firmware/tree/tree.h>

static unsigned int g_structureParses;
static oserr_t __CountedParseStructure(const void* structure, uint32_t structureLength,
    const char* strings, uint32_t stringsLength, struct FdtParser* parser);

static void* __TestMalloc(size_t size);
static void* __TestRealloc(void* allocation, size_t size);
static void* __TestCalloc(size_t count, size_t size);
static char* __TestStrdup(const char* text);
static void __TestFree(void* allocation);
#define realloc __TestRealloc
#define malloc __TestMalloc
#define calloc __TestCalloc
#define strdup __TestStrdup
#define free __TestFree
// devices.c is the first source to include include/time-point.h, so the
// DmTimeFromNow of every later source, the controller calls too, reads the
// clock that devices.c sees. That is the fake clock of the test.
#include <time.h>
int __TestTimespecGet(struct timespec* time, int base);
#define timespec_get __TestTimespecGet
#include "../../services/deviced/core/devices.c"
#undef timespec_get
#include "../../services/deviced/core/dma-device.c"
// Kernel registration is exercised by dma_service_test. This fixture keeps
// publication/registry failure injection independent of the manager transport.
// With g_registrationReadsRoutes set, registration asks the device for its
// route and passes a failure on, as DmDmaRegisterDevice does.
static int          g_registrationReadsRoutes;
static unsigned int g_registrationCalls;
static oserr_t __TestPublicationDma(uuid_t device)
{
    DmDmaDescription_t description;
    oserr_t            status;

    g_registrationCalls++;
    if (!g_registrationReadsRoutes) {
        return OS_EOK;
    }
    status = DmDeviceDescribeDma(device, &description);
    return status == OS_ENOTSUPPORTED ? OS_EOK : status;
}
#define DmDmaRegisterDevice __TestPublicationDma
#include "../../services/deviced/core/publication.c"
#undef DmDmaRegisterDevice
#include "../../services/deviced/core/match.c"
#define FdtParseStructure __CountedParseStructure
#include "../../services/deviced/firmware/tree/decode-log.c"
#include "../../services/deviced/firmware/tree/reader.c"
#include "../../services/deviced/firmware/tree/tree.c"
#undef FdtParseStructure
#include "../../services/deviced/firmware/tree/shared-tree.c"
#ifndef TREE_RESOURCES_SOURCE
#define TREE_RESOURCES_SOURCE "../../services/deviced/firmware/tree/resources.c"
#endif
#include TREE_RESOURCES_SOURCE
#include "../../services/deviced/firmware/bindings/gic.c"
#ifndef PLATFORM_BINDING_SOURCE
#define PLATFORM_BINDING_SOURCE "../../services/deviced/firmware/bindings/platform.c"
#endif
#include PLATFORM_BINDING_SOURCE
#ifndef FDT_DMA_SOURCE
#define FDT_DMA_SOURCE "../../librt/libfdt/dma.c"
#endif
#include FDT_DMA_SOURCE
#ifndef FDT_BCM2712_SOURCE
#define FDT_BCM2712_SOURCE "../../librt/libfdt/bcm2712.c"
#endif
#include "../../librt/libfdt/board.c"
#include FDT_BCM2712_SOURCE
#include "../../services/deviced/firmware/bindings/dma.c"
#ifndef BOARD_DMA_SOURCE
#define BOARD_DMA_SOURCE "../../services/deviced/firmware/bindings/board-dma.c"
#endif
#include BOARD_DMA_SOURCE
#ifndef DEPENDENCIES_SOURCE
#define DEPENDENCIES_SOURCE "../../services/deviced/firmware/bindings/dependencies.c"
#endif
#include DEPENDENCIES_SOURCE
#ifndef DEPENDENCY_OWNERS_SOURCE
#define DEPENDENCY_OWNERS_SOURCE "../../services/deviced/dependency/owners.c"
#endif
#include DEPENDENCY_OWNERS_SOURCE
#include "../../services/deviced/firmware/boards/bcm2712-pins.c"
#ifndef PINS_SOURCE
#define PINS_SOURCE "../../services/deviced/bus/platform/owners/pins.c"
#endif
#include PINS_SOURCE
#ifndef PLAN_SOURCE
#define PLAN_SOURCE "../../services/deviced/dependency/consumer/plan.c"
#endif
#include PLAN_SOURCE
#ifndef CONSUMER_PREPARE_SOURCE
#define CONSUMER_PREPARE_SOURCE "../../services/deviced/dependency/consumer/prepare.c"
#endif
#include CONSUMER_PREPARE_SOURCE
#ifndef PLATFORM_PREPARE_SOURCE
#define PLATFORM_PREPARE_SOURCE "../../services/deviced/bus/platform/requests/prepare.c"
#endif
#include PLATFORM_PREPARE_SOURCE
#ifndef PLATFORM_DISPLAY_SOURCE
#define PLATFORM_DISPLAY_SOURCE "../../services/deviced/bus/platform/requests/display.c"
#endif
#include PLATFORM_DISPLAY_SOURCE
#ifndef PLATFORM_DMA_SOURCE
#define PLATFORM_DMA_SOURCE "../../services/deviced/bus/platform/requests/dma.c"
#endif
#include PLATFORM_DMA_SOURCE
#ifndef INTERRUPT_LEASES_SOURCE
#define INTERRUPT_LEASES_SOURCE "../../services/deviced/core/interrupt-leases.c"
#endif
#include INTERRUPT_LEASES_SOURCE
#ifndef INTERRUPTS_SOURCE
#define INTERRUPTS_SOURCE "../../services/deviced/bus/platform/requests/interrupts.c"
#endif
#include INTERRUPTS_SOURCE
#ifndef MANAGED_NODES_SOURCE
#define MANAGED_NODES_SOURCE "../../services/deviced/bus/platform/lifecycle/managed-nodes.c"
#endif
#include MANAGED_NODES_SOURCE
#ifndef COLLECT_SOURCE
#define COLLECT_SOURCE "../../services/deviced/bus/platform/lifecycle/collect.c"
#endif
#include COLLECT_SOURCE
#ifndef DEVICE_SOURCE
#define DEVICE_SOURCE "../../services/deviced/bus/platform/requests/device.c"
#endif
// The request gate of the bus is watched by the test (__TestRequestBegin),
// so a fake driver can tell that a request runs.
struct DmDependencyConsumer;
static oserr_t __TestRequestBegin(struct DmDependencyConsumer*, struct usched_mtx*, struct usched_cnd*,
                                  DmConsumerBusCheckFn, void*);
static void __TestRequestEnd(struct DmDependencyConsumer*, struct usched_mtx*, struct usched_cnd*);
#define DmConsumerRequestBegin __TestRequestBegin
#define DmConsumerRequestEnd __TestRequestEnd
#include DEVICE_SOURCE
#undef DmConsumerRequestBegin
#undef DmConsumerRequestEnd
#ifndef BUS_SOURCE
#define BUS_SOURCE "../../services/deviced/bus/platform/lifecycle/bus.c"
#endif
// The test sees every device on its way to the registry
// (__TestPublicationAddCopy).
static oserr_t __TestPublicationAddCopy(struct DmPublicationGroup*, const DmDeviceRegistration_t*, const char*,
                                        int, uuid_t*);
#define DmPublicationAddCopy __TestPublicationAddCopy
#include BUS_SOURCE
#undef DmPublicationAddCopy
#include "../../services/deviced/bus/platform/lifecycle/startup.c"
#ifndef CONTROLLERS_SOURCE
#define CONTROLLERS_SOURCE "../../services/deviced/firmware/bindings/controllers.c"
#endif
#include CONTROLLERS_SOURCE
#include "../../services/deviced/firmware/bindings/gpio.c"
#include "../../services/deviced/firmware/bindings/pins.c"
#ifndef NODE_SOURCE
#define NODE_SOURCE "../../services/deviced/firmware/tree/node.c"
#endif
#include NODE_SOURCE
#ifndef REGULATORS_SOURCE
#define REGULATORS_SOURCE "../../services/deviced/firmware/bindings/regulators.c"
#endif
#include REGULATORS_SOURCE
#ifndef SUPPLY_SOURCE
#define SUPPLY_SOURCE "../../services/deviced/dependency/consumer/supply.c"
#endif
#include SUPPLY_SOURCE
#ifndef CONSUMER_REQUESTS_SOURCE
#define CONSUMER_REQUESTS_SOURCE "../../services/deviced/dependency/consumer/requests.c"
#endif
#include CONSUMER_REQUESTS_SOURCE
#ifndef CONSUMER_CLOCK_SOURCE
#define CONSUMER_CLOCK_SOURCE "../../services/deviced/dependency/consumer/clock.c"
#endif
#include CONSUMER_CLOCK_SOURCE
#ifndef CONSUMER_CONNECTIONS_SOURCE
#define CONSUMER_CONNECTIONS_SOURCE "../../services/deviced/dependency/consumer/connections.c"
#endif
// The lookup of the controller needs the dependency lock, so the test checks
// that it is held (__TestI2cTarget).
static oserr_t __TestI2cTarget(uint32_t node, uuid_t* deviceId, uuid_t* driverHandle);
#define DmControllerI2cTarget __TestI2cTarget
#include CONSUMER_CONNECTIONS_SOURCE
#undef DmControllerI2cTarget
#ifndef CONSUMER_WAITING_SOURCE
#define CONSUMER_WAITING_SOURCE "../../services/deviced/dependency/consumer/waiting.c"
#endif
#include CONSUMER_WAITING_SOURCE
#ifndef WAITING_SOURCE
#define WAITING_SOURCE "../../services/deviced/bus/platform/lifecycle/waiting.c"
#endif
#include WAITING_SOURCE
#ifndef CONTROLLER_SOURCE
#define CONTROLLER_SOURCE "../../services/deviced/dependency/controller/controller.c"
#endif
#include CONTROLLER_SOURCE
#ifndef CONTROLLER_CLOCK_SOURCE
#define CONTROLLER_CLOCK_SOURCE "../../services/deviced/dependency/controller/clock-owner.c"
#endif
#include CONTROLLER_CLOCK_SOURCE
#include "../../services/deviced/dependency/controller/pins-owner.c"
#include "../../services/deviced/dependency/controller/switch-owner.c"
#include "../../services/deviced/dependency/controller/reset-owner.c"
#include "../../services/deviced/dependency/controller/power-domain-owner.c"
#include "../../services/deviced/dependency/controller/i2c-owner.c"
#ifndef GPIO_SOURCE
#define GPIO_SOURCE "../../services/deviced/dependency/controller/gpio.c"
#endif
#include GPIO_SOURCE
// The request code reads the clock and sleeps through these two names. The
// test replaces both with a fake clock, so deadlines run without waiting.
int __TestTimespecGet(struct timespec* time, int base);
int __TestJobSleep(const struct timespec* until);
#define timespec_get __TestTimespecGet
#define usched_job_sleep __TestJobSleep
#ifndef REQUEST_WAIT_SOURCE
#define REQUEST_WAIT_SOURCE "../../librt/libddk/system/ipc/request-wait.c"
#endif
#include REQUEST_WAIT_SOURCE
#ifndef CONTROLLER_CALLS_SOURCE
#define CONTROLLER_CALLS_SOURCE "../../services/deviced/dependency/controller/calls.c"
#endif
#include CONTROLLER_CALLS_SOURCE
#ifndef CONTROLLER_FIRMWARE_SOURCE
#define CONTROLLER_FIRMWARE_SOURCE "../../services/deviced/dependency/controller/firmware.c"
#endif
#include CONTROLLER_FIRMWARE_SOURCE
#ifndef REGULATOR_SOURCE
#define REGULATOR_SOURCE "../../services/deviced/dependency/owners/regulator.c"
#endif
#include REGULATOR_SOURCE
#ifndef CONSUMER_GPIO_LINE_SOURCE
#define CONSUMER_GPIO_LINE_SOURCE "../../services/deviced/dependency/consumer/gpio-line.c"
#endif
#include CONSUMER_GPIO_LINE_SOURCE
#undef timespec_get
#undef usched_job_sleep
#include "../../librt/libddk/system/devices/controller.c"
#include "../../librt/libddk/system/devices/supply.c"
#ifndef DDK_CLOCK_SOURCE
#define DDK_CLOCK_SOURCE "../../librt/libddk/system/devices/clock.c"
#endif
#include DDK_CLOCK_SOURCE
#ifndef DDK_RESOURCES_SOURCE
#define DDK_RESOURCES_SOURCE "../../librt/libddk/system/devices/resources.c"
#endif
#include DDK_RESOURCES_SOURCE
#ifndef DDK_DISPLAY_SOURCE
#define DDK_DISPLAY_SOURCE "../../librt/libddk/system/devices/display.c"
#endif
#include DDK_DISPLAY_SOURCE
#ifndef DDK_FIRMWARE_NODE_SOURCE
#define DDK_FIRMWARE_NODE_SOURCE "../../librt/libddk/system/devices/firmware-node.c"
#endif
#include DDK_FIRMWARE_NODE_SOURCE
#ifndef DDK_GPIO_LINE_SOURCE
#define DDK_GPIO_LINE_SOURCE "../../librt/libddk/system/devices/gpio-line.c"
#endif
#include DDK_GPIO_LINE_SOURCE
#ifndef DDK_CONNECTIONS_SOURCE
#define DDK_CONNECTIONS_SOURCE "../../librt/libddk/system/devices/connections.c"
#endif
#include DDK_CONNECTIONS_SOURCE
#include "../../librt/libddk/sd/firmware.c"
#include "../../librt/libds/list.c"
#undef realloc
#undef malloc
#undef calloc
#undef strdup
#undef free

// The line is flushed before exit, because the leak check can end the
// process at exit before stdio buffers are written.
#define CHECK(value) do { if (!(value)) { printf("line %d: %s\n", __LINE__, #value); fflush(NULL); exit(1); } } while (0)

#include "platform_resources_test.inc"
// Defined below, next to the lock stubs.
static void __TestLock(struct PlatformBus* bus);
static void __TestUnlock(struct PlatformBus* bus);
static int __DependencyLockHeld(void);
static void __CheckOwnerCallLocks(const struct usched_mtx* operationLock);
static int __TestLockHeld(const struct usched_mtx* mutex);
static int __IsOperationLock(const struct usched_mtx* mutex);
static int __IsRegulatorLock(const struct usched_mtx* mutex);
static int __BusLockHeld(void);
static struct DmController* __ControllerOfDevice(uuid_t deviceId);
static void __RunAsOtherJob(void (*work)(void));
static int __SetAsideLockHeld(const struct usched_mtx* mutex);
static struct usched_mtx* g_locks[8];
static unsigned int g_idleWaits;
static void (*g_onIdleWait)(void);
// The device whose driver is being cleaned up (DmConsumerDriverLost), or NULL.
// The dependency layer marks it busy itself, unseen by __TestRequestBegin.
static struct DmDependencyConsumer* g_lostConsumer;
#include "platform_controller_test.inc"
#include "platform_display_test.inc"
#include "platform_supply_test.inc"
#include "firmware_node_test.inc"
#include "platform_runtime_test.inc"
#include "platform_gpio_line_test.inc"
static struct PlatformEntry* __FindCompatible(struct PlatformBus* bus, const char* compatible);
#include "platform_reset_test.inc"
#include "bcm2712_dma_test.inc"

static oserr_t
__CountedParseStructure(const void* structure, uint32_t structureLength,
    const char* strings, uint32_t stringsLength, struct FdtParser* parser)
{
    g_structureParses++;
    return FdtParseStructure(structure, structureLength, strings, stringsLength, parser);
}

struct __TreeCheck {
    struct FdtTree* Tree;
    unsigned int   Count;
    uint32_t       Previous;
    uint32_t       Subtree;
    int            SubtreeDepth;
};

static void
__CheckCachedNode(const struct FdtResources* nodes, int depth, void* context)
{
    struct __TreeCheck* check = context;
    const struct FdtResources* cached = FdtTreeNode(check->Tree, nodes[depth].NodeOffset);
    int i;

    CHECK(cached != NULL && !memcmp(cached, &nodes[depth], sizeof(*cached)));
    if (check->Count) {
        CHECK(check->Previous < cached->NodeOffset);
    }
    for (i = 0; i < depth; i++) {
        CHECK(nodes[i].NodeOffset < nodes[i + 1].NodeOffset);
    }
    if (check->Subtree != UINT32_MAX) {
        CHECK(depth >= check->SubtreeDepth);
        CHECK(nodes[check->SubtreeDepth].NodeOffset == check->Subtree);
    }
    check->Previous = cached->NodeOffset;
    check->Count++;
}

static void
__CheckCachedTree(struct FdtTree* tree, int synthetic)
{
    struct __TreeCheck check = { .Tree = tree, .Subtree = UINT32_MAX };
    struct FdtResources provider;
    unsigned int parses = g_structureParses;
    unsigned int interruptChecks;
    unsigned int i;

    CHECK(FdtWalkResources(tree, __CheckCachedNode, &check) == OS_EOK);
    CHECK(check.Count > 64 && FdtTreeNode(tree, UINT32_MAX) == NULL);
    if (synthetic) {
        CHECK(FdtWalkResources(tree, __CheckPlatformDecoder, tree) == OS_EOK);
        interruptChecks = 0;
        CHECK(FdtWalkResources(tree, __CheckInterruptParents, &interruptChecks) == OS_EOK);
        CHECK(interruptChecks == 5);
        for (i = 10; i < 80; i++) {
            CHECK(FdtFindResources(tree, i, &provider) == OS_EOK);
            CHECK(provider.Phandle == i);
            CHECK(FdtTreeNode(tree, provider.NodeOffset)->Phandle == i);
            check.Subtree = provider.NodeOffset;
            check.SubtreeDepth = 2;
            check.Count = 0;
            CHECK(FdtVisitSubtree(tree, provider.NodeOffset, __CheckCachedNode, &check) == OS_EOK);
            CHECK(check.Count == 1);
        }
        CHECK(FdtTreeConsole(tree) != NULL);
        CHECK(!strcmp(FdtTreeConsole(tree)->Name, "serial@1000"));
    }
    CHECK(FdtVisitSubtree(tree, UINT32_MAX, __CheckCachedNode, &check) == OS_ENOENT);
    CHECK(g_structureParses == parses);
}

static int g_allocations;
static int g_failAt;
static int g_liveAllocations;
static int g_treeAllocations;
static unsigned int g_bindings;
static unsigned int g_expectedDevices;
static unsigned int g_matches;
static unsigned int g_ioCreated;
static unsigned int g_ioDestroyed;
static unsigned int g_failIo;
static int g_failDestroy;
static struct usched_mtx* g_locks[8];
static unsigned int g_lockCount;
// The locks of the job that __RunAsOtherJob set aside. Another job that took
// one of them would wait for the first job, which never runs again here.
static struct usched_mtx* g_setAsideLocks[8];
static unsigned int g_setAsideLockCount;
static const void* g_blob;
static size_t g_blobLength;
static unsigned int g_maps;
static unsigned int g_unmaps;
static oserr_t g_failUnmap;

static void*
__TestMalloc(size_t size)
{
    void* allocation;

    if (++g_allocations == g_failAt) {
        return NULL;
    }
    allocation = malloc(size);
    if (allocation != NULL) {
        g_liveAllocations++;
    }
    return allocation;
}

static void*
__TestRealloc(void* allocation, size_t size)
{
    void* result;

    if (++g_allocations == g_failAt) {
        return NULL;
    }
    result = realloc(allocation, size);
    if (result != NULL && allocation == NULL) {
        g_liveAllocations++;
    }
    return result;
}

static void*
__TestCalloc(size_t count, size_t size)
{
    void* allocation = __TestMalloc(count * size);

    if (allocation != NULL) {
        memset(allocation, 0, count * size);
    }
    return allocation;
}

static char*
__TestStrdup(const char* text)
{
    size_t length = strlen(text) + 1;
    char*  copy = __TestMalloc(length);

    if (copy != NULL) {
        memcpy(copy, text, length);
    }
    return copy;
}

static void
__TestFree(void* allocation)
{
    if (allocation != NULL) {
        CHECK(g_liveAllocations > 0);
        g_liveAllocations--;
        free(allocation);
    }
}

// Log lines per level, and the last line, so tests can check log levels and
// quiet decoding. Set g_logEcho to print every line while debugging a test.
// g_waitsLines counts the lines that say what a device waits for,
// g_malformedLines those that say a malformed device is left out, and
// g_noDmaLines the errors that say a device gets no DMA.
static unsigned int g_logCounts[8];
static unsigned int g_waitsLines;
static unsigned int g_malformedLines;
static unsigned int g_noDmaLines;
static char         g_logLast[256];
static int          g_logEcho;

void
OSSysLogWrite(enum OSSysLogLevel level, const char* format, ...)
{
    va_list arguments;

    va_start(arguments, format);
    vsnprintf(g_logLast, sizeof(g_logLast), format, arguments);
    va_end(arguments);
    if ((unsigned int)level < 8) {
        g_logCounts[level]++;
    }
    if (strstr(format, "waits for") != NULL) {
        g_waitsLines++;
    }
    if (strstr(format, "skipping malformed description") != NULL) {
        g_malformedLines++;
    }
    if (level == OSSYSLOGLEVEL_ERROR && strstr(format, "gets no DMA") != NULL) {
        g_noDmaLines++;
    }
    if (g_logEcho) {
        printf("log %u: %s\n", (unsigned int)level, g_logLast);
    }
}

static unsigned int
__LogProblems(void)
{
    return g_logCounts[OSSYSLOGLEVEL_ERROR] + g_logCounts[OSSYSLOGLEVEL_WARNING];
}

void
usched_mtx_init(struct usched_mtx* mutex, int type)
{
    memset(mutex, 0, sizeof(*mutex));
    mutex->type = type;
}

void
usched_mtx_lock(struct usched_mtx* mutex)
{
    unsigned int i;

    for (i = 0; i < g_lockCount; i++) {
        CHECK(g_locks[i] != mutex);
    }
    CHECK(g_lockCount < 8);
    for (i = 0; i < g_setAsideLockCount; i++) {
        CHECK(g_setAsideLocks[i] != mutex);
    }

    // The registry lock comes last. Nothing is taken while it is held, so a bus
    // may ask the registry about a device with its own lock held.
    CHECK(!__TestLockHeld(&g_dmDevicesLock));

    // A bus lock is never taken while the dependency lock is held. Only the
    // registry lock is, for the driver lookup of a controller enable.
    CHECK(!__DependencyLockHeld() || mutex == &g_dmDevicesLock);

    // The order of dependency/owners.h: the lock of a regulator before the
    // operation lock of a controller, and neither while a bus lock is held.
    if (__IsOperationLock(mutex) || __IsRegulatorLock(mutex)) {
        CHECK(!__BusLockHeld());
    }
    if (__IsRegulatorLock(mutex)) {
        for (i = 0; i < g_lockCount; i++) {
            CHECK(!__IsOperationLock(g_locks[i]));
        }
    }
    g_locks[g_lockCount++] = mutex;
}

void
usched_mtx_unlock(struct usched_mtx* mutex)
{
    CHECK(g_lockCount && g_locks[--g_lockCount] == mutex);
}

// Runs work as another job of the scheduler would: with no lock held, while
// the locks of the current job stay held and may not be taken. The test runs
// on one thread, so this is how it lets a second request run while the first
// one waits for a driver.
static void
__RunAsOtherJob(void (*work)(void))
{
    struct usched_mtx* held[8];
    unsigned int       heldCount = g_lockCount;

    CHECK(g_setAsideLockCount == 0);
    memcpy(held, g_locks, sizeof(held));
    memcpy(g_setAsideLocks, g_locks, sizeof(held));
    g_setAsideLockCount = heldCount;
    g_lockCount = 0;
    work();
    CHECK(g_lockCount == 0);
    g_setAsideLockCount = 0;
    memcpy(g_locks, held, sizeof(held));
    g_lockCount = heldCount;
}

// Tells whether the job that __RunAsOtherJob set aside holds a lock.
static int
__SetAsideLockHeld(const struct usched_mtx* mutex)
{
    for (unsigned int i = 0; i < g_setAsideLockCount; i++) {
        if (g_setAsideLocks[i] == mutex) {
            return 1;
        }
    }
    return 0;
}

// The bus condition of the request gate, for a test that runs on one thread.
// A request that finds its device busy would sleep until the request that
// runs marks the device idle. Here usched_cnd_wait runs that other request's
// end in place of the scheduler: the test sets g_onIdleWait to a function
// that ends it (and may change the bus), and the wait checks that the other
// request woke it. A wait that nothing would ever end fails the test.
static unsigned int g_idleWaits;
static unsigned int g_idleWakeups;
static void       (*g_onIdleWait)(void);

void
usched_cnd_init(struct usched_cnd* condition)
{
    memset(condition, 0, sizeof(*condition));
}

void
usched_cnd_wait(struct usched_cnd* condition, struct usched_mtx* mutex)
{
    void       (*otherRequest)(void) = g_onIdleWait;
    unsigned int wakeups = g_idleWakeups;

    (void)condition;
    CHECK(g_lockCount != 0 && g_locks[g_lockCount - 1] == mutex);
    CHECK(otherRequest != NULL);
    g_idleWaits++;
    g_onIdleWait = NULL;
    usched_mtx_unlock(mutex);
    __RunAsOtherJob(otherRequest);
    usched_mtx_lock(mutex);
    CHECK(g_idleWakeups != wakeups);
}

void
usched_cnd_notify_all(struct usched_cnd* condition)
{
    (void)condition;
    CHECK(g_lockCount != 0);
    g_idleWakeups++;
}

// The bus locks the test has seen last: the buses whose lock a request gate
// or __TestLock took. A call to an owner or a driver must hold none of them.
// The cases create and free many buses, so only the latest ones are kept.
#define BUS_LOCKS_SEEN 8
static struct usched_mtx* g_busLocksSeen[BUS_LOCKS_SEEN];
static unsigned int       g_busLocksSeenCount;
static unsigned int       g_busLocksSeenNext;

static void
__SeeBusLock(struct usched_mtx* lock)
{
    for (unsigned int i = 0; i < g_busLocksSeenCount; i++) {
        if (g_busLocksSeen[i] == lock) {
            return;
        }
    }
    g_busLocksSeen[g_busLocksSeenNext] = lock;
    g_busLocksSeenNext = (g_busLocksSeenNext + 1) % BUS_LOCKS_SEEN;
    if (g_busLocksSeenCount < BUS_LOCKS_SEEN) {
        g_busLocksSeenCount++;
    }
}

// Tells whether a lock is the operation lock of a controller record.
static int
__IsOperationLock(const struct usched_mtx* mutex)
{
    for (struct DmController* controller = DmControllerNext(NULL); controller != NULL;
         controller = DmControllerNext(controller)) {
        if (&controller->OperationLock == mutex) {
            return 1;
        }
    }
    return 0;
}

// Tells whether a lock is the operation lock of a registered regulator.
static int
__IsRegulatorLock(const struct usched_mtx* mutex)
{
    for (struct DmRegulatorList* list = g_regulatorLists; list != NULL; list = list->Next) {
        for (struct DmRegulator* regulator = list->Head; regulator != NULL; regulator = regulator->Next) {
            if (&regulator->OperationLock == mutex) {
                return 1;
            }
        }
    }
    return 0;
}

// Tells whether the job that runs holds the lock of a bus the test has seen.
static int
__BusLockHeld(void)
{
    for (unsigned int i = 0; i < g_lockCount; i++) {
        for (unsigned int j = 0; j < g_busLocksSeenCount; j++) {
            if (g_locks[i] == g_busLocksSeen[j]) {
                return 1;
            }
        }
    }
    return 0;
}

// The lock of the bus and the dependency lock, in the order deviced takes
// them. The tests hold both where they read or change the dependency layer
// directly. Nothing that calls an owner or a driver runs under them.
static void
__TestLock(struct PlatformBus* bus)
{
    __SeeBusLock(&bus->Lock);
    usched_mtx_lock(&bus->Lock);
    DmDependencyLock();
}

static void
__TestUnlock(struct PlatformBus* bus)
{
    DmDependencyUnlock();
    usched_mtx_unlock(&bus->Lock);
}

// Tells whether the job that runs holds a lock.
static int
__TestLockHeld(const struct usched_mtx* mutex)
{
    for (unsigned int i = 0; i < g_lockCount; i++) {
        if (g_locks[i] == mutex) {
            return 1;
        }
    }
    return 0;
}

// Owners and controller drivers are reached without the dependency lock.
// The fake owners and the fake driver check it with this.
static int
__DependencyLockHeld(void)
{
    return __TestLockHeld(&g_dependencyLock);
}

// The requests of devices that run now, innermost last. A request of another
// device may run inside the controller call of the first one.
static struct DmDependencyConsumer* g_runningRequests[4];
static unsigned int                 g_runningRequestCount;

static oserr_t
__TestRequestBegin(
    struct DmDependencyConsumer* consumer,
    struct usched_mtx*           busLock,
    struct usched_cnd*           busIdle,
    DmConsumerBusCheckFn         checkBus,
    void*                        context)
{
    oserr_t status;

    __SeeBusLock(busLock);
    status = DmConsumerRequestBegin(consumer, busLock, busIdle, checkBus, context);
    if (status == OS_EOK) {
        CHECK(g_runningRequestCount < 4 && DmConsumerIsBusy(consumer));
        g_runningRequests[g_runningRequestCount++] = consumer;
    }
    return status;
}

static void
__TestRequestEnd(
    struct DmDependencyConsumer* consumer,
    struct usched_mtx*           busLock,
    struct usched_cnd*           busIdle)
{
    CHECK(g_runningRequestCount != 0 && g_runningRequests[g_runningRequestCount - 1] == consumer);
    g_runningRequestCount--;
    DmConsumerRequestEnd(consumer, busLock, busIdle);
    CHECK(!DmConsumerIsBusy(consumer));
}

// A call to an owner or a controller driver runs without the dependency lock
// and without any bus lock. Only the DMA lock of a request that turns DMA on
// and operation locks (of a controller or a regulator) may be held.
// operationLock, when not NULL, is the operation lock that must be held: the
// one of the controller whose driver is called. A call from a device request
// runs with that device busy.
static void
__CheckOwnerCallLocks(const struct usched_mtx* operationLock)
{
    int held = operationLock == NULL;

    CHECK(!__DependencyLockHeld());
    for (unsigned int i = 0; i < g_lockCount; i++) {
        CHECK(g_locks[i] != &g_dmDevicesLock);
        for (unsigned int j = 0; j < g_busLocksSeenCount; j++) {
            CHECK(g_locks[i] != g_busLocksSeen[j]);
        }
        if (g_locks[i] == operationLock) {
            held = 1;
        }
    }
    CHECK(held);
    if (g_runningRequestCount != 0) {
        CHECK(DmConsumerIsBusy(g_runningRequests[g_runningRequestCount - 1]));
    }
    if (g_lostConsumer != NULL) {
        CHECK(DmConsumerIsBusy(g_lostConsumer));
    }
}

// The controller whose driver gets requests for a device ID. The test runs
// on one thread, so it walks the list without the dependency lock.
static struct DmController*
__ControllerOfDevice(uuid_t deviceId)
{
    for (struct DmController* controller = DmControllerNext(NULL); controller != NULL;
         controller = DmControllerNext(controller)) {
        if (controller->Target.DeviceId == deviceId) {
            return controller;
        }
    }
    return NULL;
}

struct usched_mtx g_dmDmaLock;
void DmDriverForgetDevice(uuid_t id) { CHECK(DmDeviceFindLocked(id) == NULL); }

void spinlock_init(spinlock_t* lock) { lock->next = 0; lock->current = 0; }
void spinlock_acquire(spinlock_t* lock) { CHECK(lock->next == lock->current); lock->next++; }
void spinlock_release(spinlock_t* lock) { CHECK(lock->next == lock->current + 1); lock->current++; }

oserr_t
OSDeviceIOCtl2(
    _In_    uuid_t              device,
    _In_    uuid_t              driver,
    _In_    enum OSIOCtlRequest request,
    _InOut_ void*               buffer,
    _In_    size_t              length)
{
    (void)device;
    (void)driver;
    (void)request;
    (void)buffer;
    (void)length;
    CHECK(0);
    return OS_ENOTSUPPORTED;
}

// This suite isolates platform callbacks. The native service suite exercises
// kernel binding checks. Keep assignment validation at the control boundary:
// a request that turns DMA on gets the driver check of devices.c only, and
// must hold the DMA lock for it.
oserr_t DmDmaCheckControlLocked(uuid_t id, uint64_t principal)
{
    CHECK(g_lockCount == 1 && g_locks[0] == &g_dmDmaLock);
    return DmDeviceCheckDriver(id, principal);
}
oserr_t DmDmaCheckAssignmentLocked(uuid_t id, uint64_t principal)
{ (void)id; (void)principal; return OS_EOK; }
oserr_t DmDmaDrainEventsLocked(void) { return OS_EOK; }

oserr_t
DmDriverFind(uuid_t id, struct DriverIdentification* identification)
{
    struct DriverConfiguration configuration = { 0 };
    struct DriverCompatible    compatible = { .Name = "test,generic" };

    CHECK(g_lockCount == 0 && DmDeviceIsBindable(id));
    CHECK(g_devices.count == g_expectedDevices);
    CHECK(identification->Kind == DriverIdentityPlatform);
    list_construct(&configuration.Compatibles);
    ELEMENT_INIT(&compatible.ListHeader, 0, &compatible);
    list_append(&configuration.Compatibles, &compatible.ListHeader);
    if (DmDriverMatchScore(&configuration, identification) == 2) {
        g_matches++;
    }
    g_bindings++;
    return OS_ENOENT;
}

// Answers from the manifest of platform_controller_test.inc.
oserr_t
DmDriverControllerManifest(uuid_t driverHandle, struct DriverControllerManifest* manifest)
{
    // deviced takes this lookup during a controller enable, with the device
    // busy and only the dependency lock held: not the bus lock, and not the
    // DMA lock, as the enable does not turn DMA on. The lookup must not need
    // any other lock, and it is only asked about a known driver.
    CHECK(g_lockCount == 1 && g_locks[0] == &g_dependencyLock);
    CHECK(driverHandle != UUID_INVALID && manifest != NULL);
    g_manifestLookups++;
    if (g_manifestStatus != OS_EOK) {
        return g_manifestStatus;
    }
    *manifest = g_manifest;
    return OS_EOK;
}

// Driver configurations the waiting report checks against. Only the
// compatible named here has a "known" driver.
static const char* g_knownDriver = "test,stuck";

int
DmDriverAnyMatches(const struct DriverIdentification* identification)
{
    CHECK(g_lockCount == 0 && identification->Kind == DriverIdentityPlatform);
    return FdtStringListContains((const uint8_t*)identification->FirmwareIds,
        identification->FirmwareIdLength, g_knownDriver);
}

oserr_t
DeviceIoCreateMemory(DeviceIo_t* io, uintptr_t physical, size_t length)
{
    // The resources request maps the registers with its device busy and no
    // lock held: not the bus lock, and not the DMA lock, as it does not turn
    // DMA on.
    CHECK(g_lockCount == 0);
    if (++g_ioCreated == g_failIo) {
        return OS_EOOM;
    }
    io->Id = g_ioCreated;
    io->Type = DeviceIoMemoryBased;
    io->Access.Memory.PhysicalBase = physical;
    io->Access.Memory.Length = length;
    return OS_EOK;
}

oserr_t
DeviceIoDestroy(DeviceIo_t* io)
{
    CHECK(io->Id != UUID_INVALID);
    if (g_failDestroy) {
        g_failDestroy = 0;
        return OS_EBUSY;
    }
    g_ioDestroyed++;
    return OS_EOK;
}

oserr_t
DeviceIoRelease(
    _In_ DeviceIo_t* io)
{
    (void)io;
    CHECK(0);
    return OS_ENOTSUPPORTED;
}

// Only the pm owner maps and touches registers, and no case here acquires
// the V3D reset.
oserr_t
DeviceIoAcquire(
    _InOut_ DeviceIo_t* io)
{
    (void)io;
    CHECK(0);
    return OS_ENOTSUPPORTED;
}

size_t
DeviceIoRead(
    _In_ DeviceIo_t* io,
    _In_ size_t      offset,
    _In_ size_t      length)
{
    (void)io;
    (void)offset;
    (void)length;
    CHECK(0);
    return 0;
}

oserr_t
DeviceIoWrite(
    _In_ DeviceIo_t* io,
    _In_ size_t      offset,
    _In_ size_t      value,
    _In_ size_t      length)
{
    (void)io;
    (void)offset;
    (void)value;
    (void)length;
    CHECK(0);
    return OS_ENOTSUPPORTED;
}

oserr_t
FirmwareTableMap(const OSFirmwareTableKey_t* key, const void** blob, size_t* length)
{
    CHECK(key->Source == OSFIRMWARE_DEVICETREE);
    *blob = g_blob;
    *length = g_blobLength;
    g_maps++;
    return OS_EOK;
}

oserr_t
FirmwareTableUnmap(const void* blob, size_t length)
{
    oserr_t status;

    CHECK(blob == g_blob && length == g_blobLength);
    if (g_failUnmap != OS_EOK) {
        status = g_failUnmap;
        g_failUnmap = OS_EOK;
        return status;
    }
    g_unmaps++;
    return OS_EOK;
}

static struct PlatformEntry*
__FindCompatible(struct PlatformBus* bus, const char* compatible)
{
    struct PlatformEntry* entry;

    for (entry = bus->Entries; entry != NULL; entry = entry->Next) {
        if (FdtStringListContains((const uint8_t*)entry->Firmware.Compatibles,
            entry->Firmware.CompatibleLength, compatible)) {
            return entry;
        }
    }
    return NULL;
}

// The V3D of a Pi 4 sits on /v3dbus, whose one-cell dma-ranges window is
// 16 GiB long. On a board with 8 GiB, its DMA description must pass every
// RAM range of the memory node through unchanged, the two above 4 GiB too.
static void
__V3DDma(struct PlatformEntry* entry)
{
    static const FdtDmaRange_t expected[] = {
        { .DeviceBase = 0x0, .PhysicalBase = 0x0, .Length = 0x3b400000 },
        { .DeviceBase = 0x40000000, .PhysicalBase = 0x40000000, .Length = 0xbc000000 },
        { .DeviceBase = 0x100000000ULL, .PhysicalBase = 0x100000000ULL, .Length = 0x80000000 },
        { .DeviceBase = 0x180000000ULL, .PhysicalBase = 0x180000000ULL, .Length = 0x80000000 }
    };
    DmDmaDescription_t description;

    CHECK(entry->DeviceId != UUID_INVALID);
    CHECK(PlatformDescribeDma(entry, &description) == OS_EOK);
    CHECK(description.Map.Count == sizeof(expected) / sizeof(expected[0]));
    for (uint32_t i = 0; i < description.Map.Count; i++) {
        CHECK(description.Map.Ranges[i].DeviceBase == expected[i].DeviceBase);
        CHECK(description.Map.Ranges[i].PhysicalBase == expected[i].PhysicalBase);
        CHECK(description.Map.Ranges[i].Length == expected[i].Length);
    }
}

// The V3D of a Pi 5 or a Compute Module 5 sits on /axi, which has two
// address cells and passes the first 64 GiB through unchanged. Its DMA
// description must therefore be the RAM of the memory node, at its own
// addresses. The bundled tree names 640 MiB of RAM from address 0. The
// module's DMAOpen needs this description, and deviced refuses DeviceStart
// without the DMA context that DMAOpen gives.
static void
__V3DDmaBcm2712(struct PlatformEntry* entry)
{
    DmDmaDescription_t description;

    CHECK(entry->DeviceId != UUID_INVALID);
    CHECK(PlatformDescribeDma(entry, &description) == OS_EOK);
    CHECK(description.Map.Count == 1);
    CHECK(description.Map.Ranges[0].DeviceBase == 0x0);
    CHECK(description.Map.Ranges[0].PhysicalBase == 0x0);
    CHECK(description.Map.Ranges[0].Length == 0x28000000);
}

static struct PlatformEntry*
__FindByName(struct PlatformBus* bus, const char* name)
{
    struct PlatformEntry* entry;

    for (entry = bus->Entries; entry != NULL; entry = entry->Next) {
        if (entry->Firmware.Base.Identification.Description != NULL &&
            !strcmp(entry->Firmware.Base.Identification.Description, name)) {
            return entry;
        }
    }
    return NULL;
}

// Counts the entries of one kind in the stored plan of a device.
static uint32_t
__PlanKindCount(struct PlatformEntry* entry, enum FdtPlatformDependencyKind kind)
{
    uint32_t count = 0;

    CHECK(entry->Consumer.PlanStatus == OS_EOK);
    for (uint32_t i = 0; i < entry->Consumer.PlanCount; i++) {
        if (entry->Consumer.Plan[i].Kind == kind) {
            count++;
        }
    }
    return count;
}

// The clock rule of the board code (firmware/boards/bcm.c) on a Pi 4 tree
// whose pm node also names a reset, and whose second node names the same
// four clocks. Only the pm node loses its clocks. Its reset is planned.
static void
__PmClockRuleChecks(struct PlatformBus* bus)
{
    struct PlatformEntry* pm = __FindCompatible(bus, "brcm,bcm2711-pm");
    struct PlatformEntry* twin = __FindCompatible(bus, "test,pm-twin");
    const struct FdtNode* pmNode;

    CHECK(pm != NULL && twin != NULL);
    CHECK(__PlanKindCount(pm, FdtPlatformClock) == 0);
    CHECK(__PlanKindCount(pm, FdtPlatformReset) == 1);
    CHECK(__PlanKindCount(twin, FdtPlatformClock) == 4);
    pmNode = &FdtTreeNode(bus->Tree, pm->Firmware.FirmwareNode)->View;
    CHECK(!g_fdtPlatformBoardHooks.ClocksAreDependencies(pmNode));
    CHECK(g_fdtPlatformBoardHooks.ClocksAreDependencies(&FdtTreeNode(bus->Tree, twin->Firmware.FirmwareNode)->View));
}

// The register ranges of the BCM2711 pm node: "pm", "asb" and "rpivid_asb".
// The board code (firmware/boards/bcm.c) grows "rpivid_asb" to 0x24 bytes,
// so the identity register of the V3D bus bridge at 0x20 is published. The
// other ranges keep the tree's length. bridgeLength is the length the
// fixture must publish for "rpivid_asb".
static void
__BoardRangeChecks(struct PlatformBus* bus, uint64_t bridgeLength)
{
    struct PlatformEntry* pm = __FindCompatible(bus, "brcm,bcm2711-pm");
    struct PlatformEntry* emmc = __FindCompatible(bus, "brcm,bcm2711-emmc2");
    const struct FdtNode* pmNode;
    const struct FdtNode* emmcNode;

    CHECK(pm != NULL && emmc != NULL);
    CHECK(pm->Firmware.RegisterCount == 3);
    CHECK(pm->Firmware.Registers[0].Length == 0x114);
    CHECK(pm->Firmware.Registers[1].Length == 0x24);
    CHECK(pm->Firmware.Registers[2].Length == bridgeLength);
    CHECK((pm->Firmware.Registers[2].Base & 0xfffU) == 0 || (pm->Firmware.Registers[2].Base & 0xfffU) == 0xfe0U);

    // The pm node names four clocks, which are the clocks of its power
    // domains. The board code leaves them out of its plan, so nothing holds
    // the node back from its driver (__PmControllerBoard sees it handed over).
    CHECK(__PlanKindCount(pm, FdtPlatformClock) == 0);
    CHECK(!DmConsumerWaitingCheck(&pm->Consumer, DmWaitingLogNone));

    // The board code knows only that one range of that one node.
    pmNode = &FdtTreeNode(bus->Tree, pm->Firmware.FirmwareNode)->View;
    emmcNode = &FdtTreeNode(bus->Tree, emmc->Firmware.FirmwareNode)->View;
    CHECK(g_fdtPlatformBoardHooks.MinimumRangeLength(pmNode, "rpivid_asb") == 0x24);
    CHECK(g_fdtPlatformBoardHooks.MinimumRangeLength(pmNode, "asb") == 0);
    CHECK(g_fdtPlatformBoardHooks.MinimumRangeLength(pmNode, "pm") == 0);
    CHECK(g_fdtPlatformBoardHooks.MinimumRangeLength(emmcNode, "rpivid_asb") == 0);
}

// Verify that BCM2712's main GPIO bank (gpio@7d508500, behind the
// brcm,bcm7271-l2-intc controller) and gio_aon (gpio@7d517c00) are both
// published, bindable, can be enabled as GPIO controllers, and refuse direct
// interrupt query/reservation on gpio@7d508500 cleanly.
static void
__CheckBcm2712Gpio(struct PlatformBus* bus)
{
    struct PlatformEntry*               gio = __FindByName(bus, "gpio@7d508500");
    struct PlatformEntry*               gioAon = __FindByName(bus, "gpio@7d517c00");
    struct DeviceInterruptSourceQuery   query;
    struct DeviceInterruptSourceRequest request;
    enum DeviceStage                    stage;
    unsigned int                        resolves;

    CHECK(gio != NULL && gioAon != NULL);
    CHECK(FdtStringListContains((const uint8_t*)gio->Firmware.Compatibles,
        gio->Firmware.CompatibleLength, "brcm,brcmstb-gpio"));
    CHECK(gio->Firmware.RegisterCount == 1);
    CHECK(gio->Firmware.Registers[0].Base == 0x107d508500ULL);
    CHECK(gio->Firmware.Registers[0].Length == 0x40);
    CHECK(gio->Firmware.InterruptCount == 1);
    CHECK(gio->Firmware.Interrupts[0].Controller != 0);
    CHECK(gio->Firmware.Interrupts[0].Number == 0);
    CHECK(gio->Firmware.Interrupts[0].Type == 4);
    CHECK(gio->Firmware.Pending == (PLATFORM_DEVICE_PENDING_ACTIVATION |
        PLATFORM_DEVICE_PENDING_DMA | PLATFORM_DEVICE_PENDING_INTERRUPTS));
    CHECK(gio->Consumer.Binding == DmConsumerBindingAllowed && DmDeviceIsBindable(gio->DeviceId));
    CHECK(gioAon->Consumer.Binding == DmConsumerBindingAllowed && DmDeviceIsBindable(gioAon->DeviceId));

    stage = DevicePrepare;
    CHECK(DmHandleIoctl(1, gio->DeviceId, OSIOCTLREQUEST_DEVICE_SET_STAGE,
        &stage, sizeof(stage)) == OS_EOK);

    memset(&query, 0, sizeof(query));
    resolves = g_nativeLineResolves;
    CHECK(DmHandleIoctl(1, gio->DeviceId, OSIOCTLREQUEST_INTERRUPT_QUERY,
        &query, sizeof(query)) == OS_ENOTSUPPORTED);
    CHECK(g_nativeLineResolves == resolves + 1);

    request = (struct DeviceInterruptSourceRequest) {
        .Operation = DeviceInterruptSourceReserve,
        .Allocation = 801,
        .Index = 0
    };
    resolves = g_nativeLineResolves;
    CHECK(DmHandleIoctl(1, gio->DeviceId, OSIOCTLREQUEST_INTERRUPT_CONTROL,
        &request, sizeof(request)) == OS_ENOTSUPPORTED);
    CHECK(g_nativeLineResolves == resolves + 1);
    CHECK(gio->Interrupts[0].State == DmInterruptLeaseFree);

    memset(&g_manifest, 0, sizeof(g_manifest));
    CHECK(__ControllerRequest(gio, OSIOCTLREQUEST_CONTROLLER_ENABLE,
        DEVICE_CONTROLLER_GPIO) == OS_EOK);
    CHECK(gio->Consumer.Controller != NULL &&
          gio->Consumer.Controller->GpioNode == gio->Firmware.FirmwareNode);
    CHECK(__ControllerRequest(gio, OSIOCTLREQUEST_CONTROLLER_DISABLE,
        DEVICE_CONTROLLER_GPIO) == OS_EOK);

    stage = DeviceStop;
    CHECK(DmHandleIoctl(1, gio->DeviceId, OSIOCTLREQUEST_DEVICE_SET_STAGE,
        &stage, sizeof(stage)) == OS_EOK);
}

static unsigned int
__InventoryCount(struct PlatformBus* bus)
{
    struct PlatformEntry* entry;
    unsigned int         count = 1;

    for (entry = bus->Entries; entry != NULL; entry = entry->Next) {
        count++;
    }
    return count;
}

// The number of entries that bad-devices.dtb must give (platform_fixtures.py).
// alias.dtb gives 46, and device@120 is missing here. The two nodes that only
// bad-devices.dtb has are left out as well.
#define BAD_DEVICES_ENTRIES 45U

// Finds an entry by the name of its device tree node. The name is copied from
// the node, not from the decoded description.
static struct PlatformEntry*
__FindNodeName(struct PlatformBus* bus, const char* name)
{
    struct PlatformEntry* entry;

    for (entry = bus->Entries; entry != NULL; entry = entry->Next) {
        if (!strcmp(entry->Consumer.Name, name)) {
            return entry;
        }
    }
    return NULL;
}

static void
__CheckEmpty(void)
{
    CHECK(g_devices.count == 0 && g_liveAllocations == g_treeAllocations && g_lockCount == 0);
}

static void
__Exercise(struct PlatformBus* bus, int synthetic)
{
    struct PlatformEntry* entry;
    DmDevice_t*      registered;
    struct DmDmaLease*    lease = NULL;
    struct DeviceResources resources;
    struct DeviceResources before;
    unsigned int          bindings;
    unsigned int          created;
    enum DeviceStage activation = DevicePrepare;

    g_expectedDevices = __InventoryCount(bus);
    CHECK(PlatformBusPublish(bus) == OS_EOK);
    bindings = g_bindings;
    CHECK(PlatformBusPublish(bus) == OS_EOK && g_bindings == bindings);
    for (entry = bus->Entries; entry != NULL; entry = entry->Next) {
        registered = DmDeviceFindLocked(entry->DeviceId);
        CHECK(registered != NULL);
        registered->DriverId = 99;
        registered->DriverPrincipal = 1;
        CHECK(DmDeviceFindLocked(registered->Device->ParentId) != NULL);
        // Devices waiting for a dependency owner are published, not bindable.
        CHECK(DmDeviceIsBindable(entry->DeviceId) ==
            (!entry->IsBus && entry->Consumer.Binding == DmConsumerBindingAllowed));
    }
    __ControllerMatchedDevices(bus);
    entry = __FindCompatible(bus, "brcm,bcm2711-genet-v5");
    if (entry != NULL && entry->Consumer.Binding == DmConsumerBindingWaiting) {
        // Only the variant with a reset line on the PHY makes GENET wait.
        __GenetResetLine(bus, entry);
    } else if (entry != NULL) {
        // GENET has no plan, so it prepares and stops without asking an
        // owner. Its driver reads its PHY from its own firmware node.
        CHECK(DmHandleIoctl(1, entry->DeviceId, OSIOCTLREQUEST_DEVICE_SET_STAGE,
            &activation, sizeof(activation)) == OS_EOK);
        activation = DeviceStop;
        CHECK(DmHandleIoctl(1, entry->DeviceId, OSIOCTLREQUEST_DEVICE_SET_STAGE,
            &activation, sizeof(activation)) == OS_EOK);
        activation = DevicePrepare;
    }
    entry = __FindCompatible(bus, "brcm,bcm2712-sdhci");
    if (entry != NULL) {
        __Pi5Dma(bus, entry);
        __CheckBcm2712Gpio(bus);
    }
    if (__FindCompatible(bus, "brcm,bcm2711-emmc2") != NULL) {
        __SupplyPi4(bus);
    }
    entry = __FindCompatible(bus, "brcm,2711-v3d");
    if (entry != NULL) {
        __V3DDma(entry);
        __PmControllerBoard(bus, "brcm,2711-v3d", "brcm,bcm2711-pm");
    }
    entry = __FindCompatible(bus, "brcm,2712-v3d");
    if (entry != NULL) {
        __V3DDmaBcm2712(entry);
        __PmControllerBoard(bus, "brcm,2712-v3d", "brcm,bcm2712-pm");
    }
    // The firmware display stop request, for the scaler of each SoC.
    if (__FindCompatible(bus, "brcm,bcm2711-hvs") != NULL) {
        __DisplayStopBoard(bus, "brcm,bcm2711-hvs");
    }
    if (__FindCompatible(bus, "brcm,bcm2712-hvs") != NULL) {
        __DisplayStopBoard(bus, "brcm,bcm2712-hvs");
    }
    // The HDMI nodes wait for a controller on the dvp node, and each for its
    // own I2C controller.
    if (__FindCompatible(bus, "brcm,bcm2711-hdmi0") != NULL) {
        __DvpControllerBoard(bus, "brcm,bcm2711-hdmi0", "brcm,bcm2711-hdmi1");
        __DdcControllerBoard(bus, "brcm,bcm2711-hdmi0", "i2c@7ef04500", "brcm,bcm2711-hdmi1", "i2c@7ef09500");
    }
    if (__FindCompatible(bus, "brcm,bcm2712-hdmi0") != NULL) {
        __DvpControllerBoard(bus, "brcm,bcm2712-hdmi0", "brcm,bcm2712-hdmi1");
        __DdcControllerBoard(bus, "brcm,bcm2712-hdmi0", "i2c@7d508200", "brcm,bcm2712-hdmi1", "i2c@7d508280");
    }
    if (synthetic) {
        entry = __FindCompatible(bus, "test,device");
        CHECK(entry != NULL && g_matches == 1);
        CHECK(entry->Firmware.RegisterCount == 2);
        CHECK(entry->Firmware.Registers[0].Base == 0x100000120ULL);
        CHECK(entry->Firmware.InterruptCount == 2);
        CHECK(entry->Firmware.Interrupts[0].Number == 72);
        CHECK(entry->Firmware.Interrupts[1].Number == 73);
        CHECK(entry->Firmware.Pending == (PLATFORM_DEVICE_PENDING_ACTIVATION |
            PLATFORM_DEVICE_PENDING_DMA | PLATFORM_DEVICE_PENDING_INTERRUPTS));
        CHECK(__FindCompatible(bus, "test,excluded") == NULL);
        CHECK(__FindCompatible(bus, "arm,pl011") == NULL);
        CHECK(__FindCompatible(bus, "arm,gic-400") == NULL);
        CHECK(__FindCompatible(bus, "brcm,bcm2712-pcie") == NULL);

        memset(&resources, 0xa5, sizeof(resources));
        before = resources;
        g_failIo = g_ioCreated + 2;
        CHECK(DmHandleIoctl(1, entry->DeviceId, OSIOCTLREQUEST_DEVICE_RESOURCES,
            &resources, sizeof(resources)) == OS_EOOM);
        CHECK(memcmp(&resources, &before, sizeof(resources)) == 0);
        CHECK(DmHandleIoctl(1, entry->DeviceId, OSIOCTLREQUEST_DEVICE_RESOURCES,
            &resources, sizeof(resources)) == OS_EOK);
        CHECK(resources.Count == 2 && resources.Registers[0].Access.Memory.PhysicalBase == 0x100000120ULL);
        created = g_ioCreated;
        CHECK(DmHandleIoctl(1, entry->DeviceId, OSIOCTLREQUEST_DEVICE_RESOURCES,
            &resources, sizeof(resources)) == OS_EOK && g_ioCreated == created);
        __NativeRuntime(bus, entry);
        __NativeUnsupportedInterrupts(
            __FindCompatible(bus, "test,l2-device"),
            __FindCompatible(bus, "test,mixed-irq")
        );
        __NativeCascadeInterrupts(
            __FindCompatible(bus, "test,l2-device"),
            __FindCompatible(bus, "test,mixed-irq")
        );
        __NativeDependencies(bus, __FindCompatible(bus, "test,dependent"),
            __FindCompatible(bus, "test,dependency-owner")->Firmware.FirmwareNode);
        __ResetRequests(bus);
        __ControllerSynthetic(bus);
        __DisplayStopSynthetic(bus);
        __SupplySynthetic(bus);
        __FirmwareNodeSynthetic(bus);
        __GpioLineSynthetic(bus);
        __NativeRequestGate(bus, __FindCompatible(bus, "test,dependent"), entry,
            __FindCompatible(bus, "test,dependency-owner")->Firmware.FirmwareNode);
        __NativeDriverLost(bus, entry, __FindCompatible(bus, "test,dependent"),
            __FindCompatible(bus, "test,dependency-owner")->Firmware.FirmwareNode);
        __NativeDmaLeaseStop(bus, entry);
        registered = DmDeviceFindLocked(entry->DeviceId);
        registered->ActiveRequests++;
        CHECK(PlatformBusDestroy(bus) == OS_EBUSY);
        CHECK(PlatformBusPublish(bus) == OS_EBUSY);
        registered->ActiveRequests--;
        g_failDestroy = 1;
        CHECK(PlatformBusDestroy(bus) == OS_EBUSY);
    }
    CHECK(PlatformBusDestroy(bus) == OS_EOK);
    __CheckEmpty();
}

static void
__AllocationFailures(struct FdtTree* tree)
{
    struct PlatformBus* bus;
    oserr_t             status;
    int                 limit;
    int                 index;

    g_allocations = 0;
    CHECK(PlatformBusCreate(tree, &bus) == OS_EOK);
    limit = g_allocations;
    CHECK(PlatformBusDestroy(bus) == OS_EOK);
    for (index = 1; index <= limit; index++) {
        g_allocations = 0;
        g_failAt = index;
        bus = NULL;
        status = PlatformBusCreate(tree, &bus);
        CHECK(status == OS_EOOM && bus == NULL);
        __CheckEmpty();
    }
    g_failAt = 0;
    CHECK(PlatformBusCreate(tree, &bus) == OS_EOK);
    g_allocations = 0;
    g_expectedDevices = __InventoryCount(bus);
    CHECK(PlatformBusPublish(bus) == OS_EOK);
    limit = g_allocations;
    CHECK(PlatformBusDestroy(bus) == OS_EOK);
    for (index = 1; index <= limit; index++) {
        CHECK(PlatformBusCreate(tree, &bus) == OS_EOK);
        g_allocations = 0;
        g_bindings = 0;
        g_failAt = index;
        CHECK(PlatformBusPublish(bus) == OS_EOOM);
        CHECK(g_devices.count == 0 && g_bindings == 0);
        g_failAt = 0;
        CHECK(PlatformBusPublish(bus) == OS_EOK);
        CHECK(PlatformBusDestroy(bus) == OS_EOK);
        __CheckEmpty();
    }
}

// The device that __TestPublicationAddCopy registers an owner for, before the
// device has an ID, with the node of the owner.
static struct PlatformEntry* g_lateDevice;
static uint32_t              g_lateOwner;

static oserr_t
__TestPublicationAddCopy(struct DmPublicationGroup* group, const DmDeviceRegistration_t* registration,
    const char* name, int allowBinding, uuid_t* deviceId)
{
    // Publication takes the registry lock, so no bus lock may be held.
    CHECK(!__BusLockHeld() && !__DependencyLockHeld());
    if (g_lateDevice != NULL && registration->Bus.Context == g_lateDevice) {
        CHECK(g_lateDevice->Consumer.Binding == DmConsumerBindingWaiting && !allowBinding);
        CHECK(__TestRegisterOwner(g_lateDevice->Bus, g_lateOwner) == OS_EOK);
        CHECK(g_lateDevice->Consumer.Binding == DmConsumerBindingAllowed && g_controllerJobCount == 0);
    }
    return DmPublicationAddCopy(group, registration, name, allowBinding, deviceId);
}

// The waiting state of a device while the bus publishes it and while the bus
// is removed. The other cases release devices of a published bus.
static void
__WaitingStates(struct FdtTree* tree)
{
    struct PlatformBus*   bus;
    struct PlatformEntry* device;
    unsigned int          notices;

    // The owner registers after the device got its mark and before it has an
    // ID. No job can bind it, so the bus binds it with the other devices.
    CHECK(PlatformBusCreate(tree, &bus) == OS_EOK);
    device = __FindCompatible(bus, "test,dependent");
    g_expectedDevices = __InventoryCount(bus);
    g_lateDevice = device;
    g_lateOwner = __FindCompatible(bus, "test,dependency-owner")->Firmware.FirmwareNode;
    __ControllerJobsReset();
    CHECK(PlatformBusPublish(bus) == OS_EOK);
    g_lateDevice = NULL;
    CHECK(device->Consumer.Binding == DmConsumerBindingAllowed && DmDeviceIsBindable(device->DeviceId));
    CHECK(g_controllerJobCount == 0);
    CHECK(__TestUnregisterOwner(bus, g_lateOwner) == OS_EOK);
    CHECK(PlatformBusDestroy(bus) == OS_EOK);
    __CheckEmpty();

    // Without the owner the device waits. Publishing it logs no NOTICE line
    // about that, as most waiting devices have no driver.
    CHECK(PlatformBusCreate(tree, &bus) == OS_EOK);
    device = __FindCompatible(bus, "test,dependent");
    notices = g_waitsLines;
    CHECK(PlatformBusPublish(bus) == OS_EOK && g_waitsLines == notices);
    CHECK(device->Consumer.Binding == DmConsumerBindingWaiting && !DmDeviceIsBindable(device->DeviceId));
    __TestLock(bus);
    CHECK(__TestRegisterKinds(g_lateOwner, &g_testDependencyOperations) == OS_EOK);
    __TestUnlock(bus);

    // A bus that is being removed releases nothing.
    bus->State = PlatformBusRemoving;
    PlatformWaitingReleaseCallback(bus);
    CHECK(device->Consumer.Binding == DmConsumerBindingWaiting && g_controllerJobCount == 0);
    bus->State = PlatformBusActive;
    PlatformWaitingReleaseCallback(bus);
    CHECK(device->Consumer.Binding == DmConsumerBindingAllowed && g_controllerJobCount == 1);
    CHECK(!strncmp(g_logLast, "Platform: ", 10) && strstr(g_logLast, " has every dependency owner") != NULL);
    __ControllerJobsRun();
    CHECK(DmDeviceIsBindable(device->DeviceId));

    // A device that was released is not released again.
    PlatformWaitingReleaseCallback(bus);
    CHECK(g_controllerJobCount == 0);
    CHECK(__TestUnregisterOwner(bus, g_lateOwner) == OS_EOK);
    CHECK(PlatformBusDestroy(bus) == OS_EOK);
    __CheckEmpty();
    printf("DT platform waiting states: publication and removal passed\n");
}

// The DMA path of one device is malformed in the tree. The device is published
// and may bind without DMA, and every other device of the bus binds as well.
static void
__BadDmaPath(struct FdtTree* tree)
{
    struct PlatformBus*   bus;
    struct PlatformEntry* device;
    struct PlatformEntry* entry;
    struct FdtResources*  node;
    unsigned int          calls;

    CHECK(PlatformBusCreate(tree, &bus) == OS_EOK);
    device = __FindCompatible(bus, "test,device");
    node = (void*)FdtTreeNode(tree, device->Firmware.FirmwareNode);
    node->ParentMalformed = 1;
    g_expectedDevices = __InventoryCount(bus);
    g_registrationReadsRoutes = 1;
    g_noDmaLines = 0;
    CHECK(PlatformBusPublish(bus) == OS_EOK);
    CHECK(g_noDmaLines == 1);
    for (entry = bus->Entries; entry != NULL; entry = entry->Next) {
        CHECK(DmDeviceIsBindable(entry->DeviceId) ==
            (!entry->IsBus && entry->Consumer.Binding == DmConsumerBindingAllowed));
    }
    CHECK(DmDeviceIsBindable(device->DeviceId));

    // The device is not asked again when the bus is published again.
    calls = g_registrationCalls;
    CHECK(PlatformBusPublish(bus) == OS_EOK);
    CHECK(g_registrationCalls == calls && g_noDmaLines == 1);

    g_registrationReadsRoutes = 0;
    node->ParentMalformed = 0;
    CHECK(PlatformBusDestroy(bus) == OS_EOK);
    __CheckEmpty();
    printf("DT platform malformed DMA path: one device without DMA passed\n");
}

int
main(int argc, char** argv)
{
    struct PlatformBus* bus = NULL;
    struct FdtTree* tree = NULL;
    struct FdtTree* failed = NULL;
    struct DmStartupResult result;
    int allocationCount;
    int index;
    FILE*               file;
    long                length;
    void*               blob;
    oserr_t             status;
    int                 expected;
    int                 synthetic;

    CHECK(argc == 4);
    file = fopen(argv[1], "rb");
    CHECK(file != NULL && fseek(file, 0, SEEK_END) == 0);
    length = ftell(file);
    CHECK(length > 0 && fseek(file, 0, SEEK_SET) == 0);
    blob = malloc((size_t)length);
    CHECK(blob != NULL && fread(blob, 1, (size_t)length, file) == (size_t)length);
    fclose(file);
    DmDevicesInitialize();
    expected = !strcmp(argv[2], "invalid") ? OS_EINVALPARAMS : atoi(argv[2]);
    synthetic = !strcmp(argv[3], "synthetic");
    g_allocations = 0;
    status = FdtTreeCreate(blob, (size_t)length, &tree);
    allocationCount = g_allocations;
    if (status == OS_EOK) {
        CHECK(g_structureParses == 1);
        __CheckCachedTree(tree, synthetic);
        if (!strcmp(argv[3], "missing-alias")) {
            CHECK(FdtTreeConsole(tree) == NULL);
        }
        g_treeAllocations = g_liveAllocations;
        status = PlatformBusCreate(tree, &bus);
    }
    CHECK(status == expected);
    if (status == OS_EOK && !strcmp(argv[3], "bad-devices")) {
        // Two devices are malformed: one register range is empty, and one
        // interrupt names a controller the tree does not have. Each is left out
        // with one line that names it, and the device below the first is left
        // out with it. Every other device of the bus is there.
        // An entry made from a malformed description may hold any compatible,
        // so the entries are counted and looked up by the name of their node.
        CHECK(__FindNodeName(bus, "device@120") == NULL);
        CHECK(__FindNodeName(bus, "below-bad") == NULL);
        CHECK(__FindNodeName(bus, "lost-irq@400") == NULL);
        CHECK(__InventoryCount(bus) == 1 + BAD_DEVICES_ENTRIES);
        CHECK(g_malformedLines == 2);
        CHECK(__FindCompatible(bus, "test,l2-device") != NULL);
        CHECK(__FindCompatible(bus, "test,reset-sibling") != NULL);
        CHECK(PlatformBusDestroy(bus) == OS_EOK);
        bus = NULL;
    } else if (status == OS_EOK) {
        if (synthetic) {
            // A device whose interrupt controller is disabled is left out.
            // The bus and the device next to it are still there.
            CHECK(__FindCompatible(bus, "test,irq-off") == NULL);
            CHECK(__FindCompatible(bus, "test,irq-below-off") == NULL);
            CHECK(__FindCompatible(bus, "test,l2-device") != NULL);
        } else if (!strcmp(argv[3], "pi4")) {
            CHECK(__FindCompatible(bus, "brcm,bcm2711-genet-v5") != NULL);
            CHECK(__FindCompatible(bus, "brcm,bcm2711-emmc2") != NULL);
            CHECK(__FindCompatible(bus, "brcm,2711-v3d") == NULL);
            CHECK(__FindCompatible(bus, "brcm,bcm2711-hvs") == NULL);
            // The stock Pi 4 tree keeps the dvp node disabled.
            CHECK(__FindCompatible(bus, "brcm,brcm2711-dvp") == NULL);
            __BoardRangeChecks(bus, 0x24);
        } else if (!strcmp(argv[3], "pi4-asb-long")) {
            // A bridge range the tree gives longer than 0x24 bytes is left so.
            __BoardRangeChecks(bus, 0x30);
        } else if (!strcmp(argv[3], "pi4-pm-other")) {
            __PmClockRuleChecks(bus);
        } else if (!strcmp(argv[3], "pi4-asb-page") || !strcmp(argv[3], "pi4-asb-renamed")) {
            // A bridge range that would grow into the next page, or a range
            // that is not named "rpivid_asb", keeps the tree's length.
            __BoardRangeChecks(bus, 0x20);
        } else if (!strcmp(argv[3], "pi4-v3d")) {
            // The overlay enables the V3D. __Exercise checks its DMA.
            CHECK(__FindCompatible(bus, "brcm,bcm2711-emmc2") != NULL);
            CHECK(__FindCompatible(bus, "brcm,2711-v3d") != NULL);
        } else if (!strcmp(argv[3], "cm5")) {
            // The Compute Module 5 tree names another board on the same SoC.
            // Its SDIO1 host gets the SoC's DMA route (checked in
            // bcm2712_dma_test.inc), and its eMMC needs the pin controller.
            CHECK(__FindCompatible(bus, "brcm,bcm2712-sdhci") != NULL);
            CHECK(__FindCompatible(bus, "brcm,bcm2712c0-pinctrl") != NULL);
            CHECK(__FindCompatible(bus, "brcm,2712-v3d") == NULL);
            CHECK(__FindCompatible(bus, "brcm,bcm2712-hvs") == NULL);
        } else if (!strcmp(argv[3], "cm5-v3d")) {
            // The overlay enables the V3D. __Exercise checks its DMA.
            CHECK(__FindCompatible(bus, "brcm,bcm2712-sdhci") != NULL);
            CHECK(__FindCompatible(bus, "brcm,2712-v3d") != NULL);
        } else if (!strcmp(argv[3], "pi4-display")) {
            // The full display overlay enables the scaler, pixel valves, dvp,
            // aon_intr, HDMI ports and DDC controllers. aon_intr belongs to
            // the kernel and is not published. dvp is published for the
            // brcm-soc driver.
            CHECK(__FindCompatible(bus, "brcm,bcm2711-emmc2") != NULL);
            CHECK(__FindCompatible(bus, "brcm,bcm2711-hvs") != NULL);
            CHECK(__FindCompatible(bus, "brcm,bcm2711-pixelvalve2") != NULL);
            CHECK(__FindCompatible(bus, "brcm,bcm2711-pixelvalve4") != NULL);
            CHECK(__FindCompatible(bus, "brcm,bcm2711-hdmi0") != NULL);
            CHECK(__FindCompatible(bus, "brcm,bcm2711-hdmi1") != NULL);
            CHECK(__FindCompatible(bus, "brcm,bcm2711-hdmi-i2c") != NULL);
            CHECK(__FindCompatible(bus, "brcm,brcm2711-dvp") != NULL);
            CHECK(__FindCompatible(bus, "brcm,bcm2711-l2-intc") == NULL);
        } else if (!strcmp(argv[3], "cm5-display")) {
            // The same on the Compute Module 5. The scaler's interrupts go
            // through disp_intr, which the overlay enables too. With that
            // controller disabled the scaler is left out ("cm5-scaler-only").
            CHECK(__FindCompatible(bus, "brcm,bcm2712-sdhci") != NULL);
            CHECK(__FindCompatible(bus, "brcm,bcm2712-hvs") != NULL);
            CHECK(__FindCompatible(bus, "brcm,bcm2712-pixelvalve0") != NULL);
            CHECK(__FindCompatible(bus, "brcm,bcm2712-pixelvalve1") != NULL);
            CHECK(__FindCompatible(bus, "brcm,bcm2712-hdmi0") != NULL);
            CHECK(__FindCompatible(bus, "brcm,bcm2712-hdmi1") != NULL);
            CHECK(__FindCompatible(bus, "brcm,brcmstb-i2c") != NULL);
            CHECK(__FindCompatible(bus, "brcm,brcm2711-dvp") != NULL);
            CHECK(__FindCompatible(bus, "brcm,bcm2711-l2-intc") == NULL);
        } else if (!strcmp(argv[3], "cm5-scaler-only")) {
            // The scaler is enabled and its interrupt controller is not, as
            // in the first display overlay. Only the scaler is left out.
            CHECK(__FindCompatible(bus, "brcm,bcm2712-sdhci") != NULL);
            CHECK(__FindCompatible(bus, "brcm,bcm2712c0-pinctrl") != NULL);
            CHECK(__FindCompatible(bus, "brcm,bcm2712-hvs") == NULL);
        } else if (!strcmp(argv[3], "pi5")) {
            CHECK(__FindCompatible(bus, "brcm,bcm2712-sdhci") != NULL);
            // The stock Pi 5 tree enables the dvp node, so it is published.
            CHECK(__FindCompatible(bus, "brcm,brcm2711-dvp") != NULL);
            // The pm node of the BCM2712 is published with the one range the
            // tree gives it, unchanged.
            CHECK(__FindCompatible(bus, "brcm,bcm2712-pm") != NULL);
            CHECK(__FindCompatible(bus, "brcm,bcm2712-pm")->Firmware.RegisterCount == 1);
            CHECK(__FindCompatible(bus, "brcm,bcm2712-pm")->Firmware.Registers[0].Length == 0x308);
            CHECK(__FindCompatible(bus, "brcm,bcm2712c0-pinctrl") != NULL);
            CHECK(__FindCompatible(bus, "snps,dwc3") == NULL);
            CHECK(__FindCompatible(bus, "raspberrypi,rp1-gem") == NULL);
            CHECK(__FindCompatible(bus, "brcm,bcm2712-iommu") == NULL);
            CHECK(__FindCompatible(bus, "brcm,bcm2712-iommuc") == NULL);
        }
        __StoredPlans(bus);
        __Exercise(bus, synthetic);
        CHECK(g_structureParses == 1);
        if (synthetic) {
            __AllocationFailures(tree);
            __WaitingStates(tree);
            __BadDmaPath(tree);
            FdtTreeRelease(tree);
            tree = NULL;
            g_treeAllocations = 0;
            __CheckEmpty();
            // Every construction allocation must unwind without publishing a tree.
            for (index = 1; index <= allocationCount; index++) {
                g_allocations = 0;
                g_failAt = index;
                CHECK(FdtTreeCreate(blob, (size_t)length, &failed) == OS_EOOM);
                CHECK(failed == NULL);
                __CheckEmpty();
            }
            g_failAt = 0;
            g_blob = blob;
            g_blobLength = (size_t)length;
            FirmwareInitialize(&result);
            CHECK(result.Status == OS_EOK);
            FirmwareInitialize(&result);
            CHECK(result.Status == OS_EOK && g_maps == 1);
            // The waiting device report is queued once, after the first
            // publication, so it runs when the bus and its devices exist.
            __ControllerJobsReset();
            PlatformEnumerate(&result);
            CHECK(result.Status == OS_EOK);
            CHECK(g_controllerJobCount == 1 && g_controllerJobs[0].Entry == __ReportWaitingDevices);
            PlatformEnumerate(&result);
            CHECK(result.Status == OS_EOK && g_maps == 1 && g_unmaps == 0);
            CHECK(g_controllerJobCount == 1);
            __ControllerJobsRun();
            CHECK(g_controllerJobCount == 0);
            CHECK(g_platformBus->Tree == FirmwareGetTree());
            CHECK(FirmwareShutdown() == OS_EBUSY);
            CHECK(PlatformBusDestroy(g_platformBus) == OS_EOK);
            g_platformBus = NULL;
            g_platformStartup = __PlatformStartupNoBus;
            g_failUnmap = OS_EUNKNOWN;
            CHECK(FirmwareShutdown() == OS_EUNKNOWN && FirmwareGetTree() != NULL);
            CHECK(FirmwareShutdown() == OS_EOK && FirmwareGetTree() == NULL);
            CHECK(g_unmaps == 1);
            // A bad tail must never publish a partial tree. Failed cleanup is retried.
            g_blobLength--;
            g_failUnmap = OS_ENOTSUPPORTED;
            FirmwareInitialize(&result);
            CHECK(result.Outcome == DmStartupRetry && FirmwareGetTree() == NULL);
            FirmwareGetStartupResult(&result);
            CHECK(result.Outcome == DmStartupRetry);
            CHECK(g_maps == 2 && g_unmaps == 1);
            FirmwareInitialize(&result);
            CHECK(result.Outcome == DmStartupFailed);
            CHECK(g_maps == 2 && g_unmaps == 2);
            allocationCount = g_structureParses;
            FirmwareInitialize(&result);
            CHECK(result.Outcome == DmStartupFailed);
            CHECK(g_structureParses == allocationCount && g_maps == 2);
            PlatformEnumerate(&result);
            CHECK(result.Outcome == DmStartupFailed);
            CHECK(FirmwareShutdown() == OS_EOK && g_unmaps == 2);
            g_blobLength++;
            FirmwareInitialize(&result);
            CHECK(result.Status == OS_EOK && g_maps == 3);
            CHECK(FirmwareShutdown() == OS_EOK && g_unmaps == 3);
        }
    } else {
        CHECK(bus == NULL);
        if (tree != NULL) {
            // A malformed platform inventory fails once, without reparsing on retries.
            g_blob = blob;
            g_blobLength = (size_t)length;
            FirmwareInitialize(&result);
            CHECK(result.Outcome == DmStartupComplete);
            PlatformEnumerate(&result);
            CHECK(result.Outcome == DmStartupFailed);
            allocationCount = g_allocations;
            PlatformEnumerate(&result);
            CHECK(result.Outcome == DmStartupFailed);
            CHECK(g_allocations == allocationCount && g_platformBus == NULL);
            CHECK(FirmwareShutdown() == OS_EOK);
        }
    }
    FdtTreeRelease(tree);
    g_treeAllocations = 0;
    free(blob);
    __CheckEmpty();
    printf("DT platform: %s passed\n", argv[3]);
    return 0;
}

oserr_t DmDmaRemoveDevice(uuid_t device) { (void)device; return OS_EOK; }
