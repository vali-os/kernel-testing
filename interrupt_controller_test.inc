#include <os/types/interrupt_group.h>
#include <os/types/interrupt_controller.h>
#include <ddk/interrupts/bus.h>
// A line controller needs SetEnabled, and it can't leave out one of its one-shot
// operations alone. The caller's table is copied. A line that no controller has is refused when it is reserved, also when the
// architecture moved it there. A software interrupt has no controller, its
// enable, disable and release touch no hardware, and it can't be one-shot.
static void
__TestLineControllers(void)
{
    struct InterruptLineOperations operations;
    InterruptDescriptor_t          descriptor = { .Line = 120, .Pin = INTERRUPT_NONE };
    InterruptControllerResource_t  resource;
    SystemInterrupt_t*             entry;
    char                           expected[128];
    uuid_t                         id = 0xdead;
    unsigned int                   enables = g_enableCalls;
    unsigned int                   disables = g_disableCalls;

    CHECK(InterruptControllerCreate(13, 120, 2, NULL, NULL) == OS_EINVALPARAMS);
    for (int missing = 0; missing < 4; missing++) {
        operations = g_testLineOperations;
        switch (missing) {
            case 0: operations.SetEnabled = NULL; break;
            case 1: operations.CheckOneShot = NULL; break;
            case 2: operations.Mask = NULL; break;
            default: operations.Unmask = NULL; break;
        }
        CHECK(InterruptControllerCreate(13, 120, 2, &operations, &g_testLineContext) == OS_EINVALPARAMS);
        CHECK(InterruptControllerLookupByLine(120) == NULL);
    }

    // No controller has line 120. The message names the line.
    snprintf(expected, sizeof(expected), "no interrupt controller has line 120 (flags 0x%x)", INTERRUPT_KERNEL);
    __CaptureDiagnostics(expected, OSSYSLOGLEVEL_ERROR);
    CHECK(InterruptReserve(&descriptor, INTERRUPT_KERNEL, &id) == OS_ENOTSUPPORTED);
    CHECK(id == UUID_INVALID && g_matchingDiagnostics == 1);
    g_captureDiagnostics = 0;

    operations = g_testLineOperations;
    CHECK(InterruptControllerCreate(13, 120, 2, &operations, &g_testLineContext) == OS_EOK);
    memset(&operations, 0, sizeof(operations));
    g_registryAllocations++;

    // The architecture moves line 121 to line 122, which no controller has, and
    // line 119 to line 120, which has one.
    g_resolvedLine = 122;
    descriptor.Line = 121;
    CHECK(InterruptReserve(&descriptor, INTERRUPT_KERNEL, &id) == OS_ENOTSUPPORTED && id == UUID_INVALID);
    CHECK(descriptor.Line == 121);
    g_resolvedLine = 120;
    descriptor.Line = 119;
    CHECK(InterruptReserve(&descriptor, INTERRUPT_KERNEL, &id) == OS_EOK && descriptor.Line == 120);
    entry = InterruptGet(id);
    CHECK(entry->Routing.Controller == InterruptControllerLookupByLine(120) && entry->Routing.Line == 120);
    InterruptPut(entry);
    CHECK(InterruptUnregister(id) == OS_EOK);
    g_resolvedLine = INTERRUPT_NONE;

    // Line 120 has a controller, but a software interrupt never uses it. The number
    // is its table index.
    descriptor.Line = 120;
    descriptor.ResourceTable.Handler = __CountHandler;
    id = InterruptRegister(&descriptor, INTERRUPT_KERNEL | INTERRUPT_SOFT);
    CHECK(id != UUID_INVALID);
    entry = InterruptGet(id);
    resource = entry->Routing;
    InterruptPut(entry);
    CHECK(resource.Controller == NULL && resource.TableIndex == 120);
    CHECK(InterruptControllerCheckOneShot(&resource) == OS_ENOTSUPPORTED);
    CHECK(InterruptSetEnabled(id, 0) == OS_EOK && InterruptSetEnabled(id, 1) == OS_EOK);
    CHECK(InterruptUnregister(id) == OS_EOK);
    CHECK(InterruptControllerRelease(&resource, 0) == OS_EOK);
    CHECK(g_enableCalls == enables && g_disableCalls == disables);
    __CheckEmpty();
    puts("Line controllers: missing operations refused, lines without a controller refused, software interrupts "
         "without one passed");
}

// Exercise real component lookup, syscall copies, descriptor allocation and groups.
static void
__TestMixedControllerComponents(void)
{
    SystemInterruptController_t* first;
    SystemInterruptController_t* last;
    SystemInterruptController_t* message;

    CHECK(g_interruptControllers->Type == SystemInterruptControllerMessage);
    CHECK(InterruptControllerLookupByLine(0) == NULL);
    CHECK(__CreateLineController(0, -1, 1) == OS_EINVALPARAMS);
    CHECK(__CreateLineController(0, 0, 0) == OS_EINVALPARAMS);
    CHECK(__CreateLineController(0, INT_MAX, 2) == OS_EINVALPARAMS);
    g_failAllocation = 1;
    CHECK(__CreateLineController(0, 32, 16) == OS_EOOM);
    g_failAllocation = 0;
    CHECK(__CreateLineController(g_testMessageDomain, 32, 16) == OS_EOK);
    CHECK(__CreateLineController(12, INT_MAX, 1) == OS_EOK);
    g_registryAllocations += 2;
    first = InterruptControllerLookupByLine(32);
    last = first->Link;
    // The list keeps the order in which the controllers were created.
    CHECK(g_interruptControllers->Link == first);
    CHECK(first->Id == g_testMessageDomain && last->Id == 12);
    CHECK(last->Link == NULL);
    CHECK(InterruptControllerLookupByLine(32) == first && InterruptControllerLookupByLine(47) == first);
    CHECK(InterruptControllerLookupByLine(48) == NULL && InterruptControllerLookupByLine(INT_MAX) == last);
    CHECK(InterruptControllerLookupByLine(INTERRUPT_NONE) == NULL);
    CHECK(InterruptMessageControllerLookup(g_testMessageDomain, 0, &message) == OS_EOK);
    CHECK(message != first && message->Type == SystemInterruptControllerMessage);
    __CheckEmpty();
    puts("Mixed controllers: creation order and line lookup remain separate from message domain IDs passed");
}

static void
__TestControllerBoundary(void)
{
    InterruptMessageControllerIdentity_t query = {
        .Version = 1, .Kind = InterruptMessageControllerKindPlatform
    };
    InterruptGroupRequest_t request = {
        .ControllerID = g_testMessageDomain, .Minimum = 1, .Optimal = 1, .Kind = InterruptSourceMessage
    };
    InterruptGroupResult_t first;
    DeviceInterruptMessage_t firstMessage, secondMessage;
    InterruptGroupResult_t second;
    uuid_t domain = 0xdead;
    unsigned int calls = g_allocationCalls;

    g_messageVectors = 2;
    g_callerCapabilities = __TEST_DRIVER_CAPABILITIES;
    CHECK(DeviceInterruptMessageControllerResolve(&query, &domain) == OS_EPERMISSIONS);
    CHECK(domain == 0xdead);
    g_callerCapabilities = CAPABILITY_ALL;
    g_failCopy = 1;
    CHECK(DeviceInterruptMessageControllerResolve(&query, &domain) == OS_EINVALPARAMS);
    g_failCopy = 0;
    g_failCopyOut = 1;
    CHECK(DeviceInterruptMessageControllerResolve(&query, &domain) == OS_EINVALPARAMS);
    g_failCopyOut = 0;
    // The failed copy can leave a part of the ID behind, which says nothing.
    domain = 0xdead;
    CHECK(g_allocationCalls == calls);
    CHECK(DeviceInterruptMessageControllerResolve(NULL, &domain) == OS_EINVALPARAMS);
    CHECK(DeviceInterruptMessageControllerResolve(&query, NULL) == OS_EINVALPARAMS);
    query.Version = 2;
    CHECK(DeviceInterruptMessageControllerResolve(&query, &domain) == OS_EINVALPARAMS);
    query.Version = 1;
    query.RequesterId = 1;
    CHECK(DeviceInterruptMessageControllerResolve(&query, &domain) == OS_EINVALPARAMS);
    query.RequesterId = 0;
    query.Kind = 3; // Former DeviceTreeLine value must not be a message identity.
    CHECK(DeviceInterruptMessageControllerResolve(&query, &domain) == OS_EINVALPARAMS);
    query.Kind = 5; // The value after PciFunction is not a kind either.
    CHECK(DeviceInterruptMessageControllerResolve(&query, &domain) == OS_EINVALPARAMS);
    query.Kind = 99;
    CHECK(DeviceInterruptMessageControllerResolve(&query, &domain) == OS_EINVALPARAMS);
    query.Kind = InterruptMessageControllerKindPlatform;
    query.FirmwareNode = 123;
    CHECK(DeviceInterruptMessageControllerResolve(&query, &domain) == OS_EINVALPARAMS);
    query.Kind = InterruptMessageControllerKindDeviceTree;
    CHECK(DeviceInterruptMessageControllerResolve(&query, &domain) == OS_ENOTSUPPORTED);
    CHECK(domain == 0xdead && g_allocationCalls == calls);
    query.Kind = InterruptMessageControllerKindPlatform;
    query.FirmwareNode = 0;
    CHECK(DeviceInterruptMessageControllerResolve(&query, &domain) == OS_EOK && domain == g_testMessageDomain);
    CHECK(DeviceInterruptMessageControllerResolve(&query, &domain) == OS_EOK);
    CHECK(g_allocationCalls == calls);

    // Domains exist independently of service publication and caller identity.
    // Allocated groups still enforce ownership by the requesting memory space.
    CHECK(ScInterruptAllocate(&request, &first) == OS_EOK);
    CHECK(ScInterruptGetMessage(first.Handle, 0, &firstMessage) == OS_EOK);
    g_currentSpace = 3;
    CHECK(DeviceInterruptMessageControllerResolve(&query, &domain) == OS_EOK && domain == g_testMessageDomain);
    CHECK(ScInterruptRelease(first.Handle) == OS_EPERMISSIONS);
    CHECK(ScInterruptAllocate(&request, &second) == OS_EOK);
    CHECK(ScInterruptGetMessage(second.Handle, 0, &secondMessage) == OS_EOK);
    CHECK(firstMessage.AddressLow == 0xfee02000 && secondMessage.AddressLow == firstMessage.AddressLow);
    CHECK(firstMessage.Data != secondMessage.Data);
    CHECK(ScInterruptRelease(second.Handle) == OS_EOK);
    g_currentSpace = 2;
    CHECK(ScInterruptRelease(first.Handle) == OS_EOK);
    request.ControllerID = 0;
    CHECK(ScInterruptAllocate(&request, &first) == OS_ENOTSUPPORTED);
    request.ControllerID = UINT32_MAX;
    CHECK(ScInterruptAllocate(&request, &first) == OS_ENOENT);
    request.ControllerID = 12;
    CHECK(ScInterruptAllocate(&request, &first) == OS_ENOENT);
    request.ControllerID = 0;
    CHECK(InterruptGroupCreate(&request, 1, &first) == OS_EOK);
    CHECK(InterruptGroupRelease(InterruptGroupCallerKernel, first.Handle) == OS_EOK);
    g_messageVectors = 0;
    __CheckEmpty();
    puts("Message domains: privilege, copy faults, read-only resolution, caller-independent IDs and shared x86 pool passed");
}

/** @brief Independent kernel backend with a distinct range and retryable cleanup. */
struct __TestMessageController {
    unsigned int Base;
    unsigned int Calls;
    unsigned int Resources;
    unsigned int Releases;
    unsigned int Retirements;
    unsigned int ActiveReleases;
    int FailRelease;
    // The token of one message whose release fails, or 0.
    uintptr_t FailReleaseOf;
};

static uint32_t
__TestControllerCapacity(void* context)
{
    (void)context;
    return 2;
}

static oserr_t
__TestControllerReserve(
    _In_    void*                          context,
    _In_    uint32_t                       ordinal,
    _InOut_ InterruptControllerResource_t* resource)
{
    struct __TestMessageController* controller = context;
    InterruptMessageControllerIdentity_t query = { .Version = 1, .Kind = InterruptMessageControllerKindPlatform };
    uuid_t domain;

    // Reentrant lookup proves callbacks execute outside the registry lock.
    CHECK(InterruptMessageControllerResolve(&query, &domain) == OS_EOK);
    controller->Calls++;
    controller->Resources++;
    resource->Token = controller->Calls;
    resource->TableIndex = controller->Base + ordinal;
    resource->Line = (int)resource->TableIndex;
    resource->Message.Address = 0x100000000ULL + controller->Base * 4096;
    resource->Message.Data = ordinal;
    return OS_EOK;
}

static oserr_t
__TestControllerEnable(
    _In_ void*                                context,
    _In_ const InterruptControllerResource_t* resource,
    _In_ int                                  enable)
{
    (void)context;
    return __TestConfigure(resource, enable);
}

static oserr_t
__TestControllerRelease(
    _In_ void*                                context,
    _In_ const InterruptControllerResource_t* resource,
    _In_ int                                  retire)
{
    struct __TestMessageController* controller = context;

    CHECK(resource->Token != 0 && controller->Resources != 0);
    if (controller->FailRelease || resource->Token == controller->FailReleaseOf) {
        return OS_EUNKNOWN;
    }
    controller->Resources--;
    controller->Releases++;
    controller->Retirements += !!retire;
    controller->ActiveReleases += !!InterruptGetActiveStatus();
    return OS_EOK;
}

/** @brief State kept alive while a kernel message handler unregisters itself. */
struct __SelfReleaseMessage {
    uuid_t Domain;
    uuid_t Id;
};

static irqstatus_t
__SelfReleaseMessageHandler(
    _In_ InterruptFunctionTable_t* table,
    _In_ void*                     context)
{
    struct __SelfReleaseMessage* self = context;
    InterruptMessage_t message;
    uuid_t rejected;

    (void)table;
    CHECK(InterruptGetActiveStatus());
    CHECK(InterruptUnregister(self->Id) == OS_EOK);
    CHECK(__ReserveTestMessage(self->Domain, 0, INTERRUPT_KERNEL, &rejected, &message) == OS_EBUSY);
    return IRQSTATUS_HANDLED;
}

static void
__TestControllerBackends(void)
{
    static struct __TestMessageController left = { .Base = 200 };
    static struct __TestMessageController right = { .Base = 210 };
    struct InterruptMessageBackend backend = {
        .Operations = { __TestControllerCapacity, __TestControllerReserve,
                        __TestControllerEnable, __TestControllerRelease },
        .Context = &left
    };
    InterruptMessageControllerIdentity_t query = {
        .Version = 1, .Kind = InterruptMessageControllerKindDeviceTree, .FirmwareNode = 123
    };
    InterruptGroupRequest_t request = {
        .Minimum = 2, .Optimal = 2, .Kind = InterruptSourceMessage
    };
    InterruptGroupResult_t first;
    DeviceInterruptMessage_t firstMessage, secondMessage;
    InterruptGroupResult_t second;
    DeviceInterruptMessage_t message;
    InterruptMessage_t coreMessage;
    InterruptResourceTable_t resources = { .Handler = __CountHandler };
    SystemInterrupt_t* entry;
    uuid_t reservation;
    uuid_t rejected;
    uuid_t leftDomain;
    uuid_t rightDomain;
    uuid_t sentinel = 0xdead;
    uuid_t generation;
    unsigned int failure;
    unsigned int releases;
    struct __SelfReleaseMessage self;

    query.Version = 2;
    CHECK(InterruptMessageControllerCreate(&query, &backend, &sentinel) == OS_EINVALPARAMS);
    CHECK(sentinel == 0xdead);
    query.Version = 1;
    g_failAllocation = 1;
    CHECK(InterruptMessageControllerCreate(&query, &backend, &sentinel) == OS_EOOM);
    g_failAllocation = 0;
    CHECK(sentinel == 0xdead);
    CHECK(InterruptMessageControllerCreate(&query, &backend, &leftDomain) == OS_EOK);
    CHECK(InterruptMessageControllerCreate(&query, &backend, &sentinel) == OS_EEXISTS);
    CHECK(sentinel == 0xdead);
    CHECK(DeviceInterruptMessageControllerResolve(&query, &sentinel) == OS_EOK && sentinel == leftDomain);
    query.FirmwareNode++;
    backend.Context = &right;
    generation = g_messageControllerIdGen;
    g_messageControllerIdGen = UINT32_MAX;
    CHECK(InterruptMessageControllerCreate(&query, &backend, &sentinel) == OS_EOVERFLOW);
    g_messageControllerIdGen = generation;
    CHECK(InterruptMessageControllerCreate(&query, &backend, &rightDomain) == OS_EOK);
    CHECK(leftDomain != rightDomain && leftDomain != g_testMessageDomain);
    g_registryAllocations += 2;
    memset(&backend, 0, sizeof(backend));
    request.ControllerID = leftDomain;
    for (failure = 1; failure <= 3; failure++) {
        g_allocationCalls = 0;
        g_failAllocationCall = failure;
        CHECK(ScInterruptAllocate(&request, &first) == OS_EOOM);
        CHECK(g_liveDescriptors == g_registryAllocations && g_groups == NULL);
        CHECK(left.Resources == 0);
    }
    g_failAllocationCall = 0;
    CHECK(ScInterruptAllocate(&request, &first) == OS_EOK);
    CHECK(ScInterruptGetMessage(first.Handle, 0, &firstMessage) == OS_EOK);
    CHECK(firstMessage.AddressHigh == 1 && firstMessage.AddressLow == left.Base * 4096 && firstMessage.Data == 0);
    CHECK(ScInterruptGetMessage(first.Handle, 1, &message) == OS_EOK && message.Data == 1);
    request.ControllerID = rightDomain;
    CHECK(ScInterruptAllocate(&request, &second) == OS_EOK);
    CHECK(ScInterruptGetMessage(second.Handle, 0, &secondMessage) == OS_EOK);
    CHECK(secondMessage.AddressLow == right.Base * 4096 && secondMessage.Data == 0);
    CHECK(left.Calls != 0 && right.Calls == 2);
    left.FailRelease = 1;
    CHECK(ScInterruptRelease(first.Handle) == OS_EUNKNOWN);
    CHECK(left.Resources == 2);
    left.FailRelease = 0;
    CHECK(ScInterruptRelease(first.Handle) == OS_EOK);
    CHECK(ScInterruptRelease(second.Handle) == OS_EOK);
    CHECK(left.Resources == 0 && right.Resources == 0);

    // An occupied core slot rolls back only the new backend allocation.
    CHECK(__ReserveTestMessage(leftDomain, 0, INTERRUPT_KERNEL, &reservation, &coreMessage) == OS_EOK);
    releases = left.Releases;
    CHECK(__ReserveTestMessage(leftDomain, 0, INTERRUPT_KERNEL, &rejected, &coreMessage) == OS_EBUSY);
    CHECK(rejected == UUID_INVALID && left.Resources == 1 && left.Releases == releases + 1);
    CHECK(InterruptBind(reservation, &resources, NULL) == OS_EOK);
    CHECK(InterruptSetEnabled(reservation, 1) == OS_EOK);
    CHECK(InterruptRelease(reservation, 1) == OS_EINVALPARAMS);
    CHECK(InterruptSetEnabled(reservation, 0) == OS_EOK);
    CHECK(InterruptUnbind(reservation) == OS_EOK);

    // Backend retirement failure keeps the core handle and resources retryable.
    left.FailRelease = 1;
    CHECK(InterruptRelease(reservation, 1) == OS_EUNKNOWN);
    CHECK(left.Resources == 1);
    left.FailRelease = 0;
    CHECK(InterruptRelease(reservation, 1) == OS_EOK);
    CHECK(left.Resources == 0 && left.Retirements == 1);
    entry = InterruptGet(reservation);
    CHECK(entry != NULL && entry->SlotState == InterruptControllerSlotReleased);
    CHECK(entry->GroupEnabled == &g_retiredGroupEnabled);
    InterruptPut(entry);
    CHECK(InterruptBind(reservation, &resources, NULL) == OS_EBUSY);
    CHECK(InterruptSetEnabled(reservation, 1) == OS_EINVALPARAMS);
    CHECK(__ReserveTestMessage(leftDomain, 0, INTERRUPT_KERNEL, &rejected, &coreMessage) == OS_EBUSY);
    releases = left.Releases;
    // Harness shutdown removes the tombstone without releasing the backend twice.
    CHECK(InterruptUnregister(reservation) == OS_EOK);
    CHECK(left.Releases == releases && left.Resources == 0);

    CHECK(__ReserveTestMessage(leftDomain, 0, INTERRUPT_KERNEL, &self.Id, &coreMessage) == OS_EOK);
    self.Domain = leftDomain;
    entry = InterruptGet(self.Id);
    entry->Context = &self;
    InterruptPut(entry);
    resources.Handler = __SelfReleaseMessageHandler;
    CHECK(InterruptBind(self.Id, &resources, NULL) == OS_EOK);
    CHECK(InterruptSetEnabled(self.Id, 1) == OS_EOK);
    InterruptHandle(NULL, LOWORD(self.Id));
    CHECK(left.ActiveReleases == 2 && left.Resources == 0);
    CHECK(__ReserveTestMessage(leftDomain, 0, INTERRUPT_KERNEL, &reservation, &coreMessage) == OS_EOK);
    CHECK(InterruptUnregister(reservation) == OS_EOK);
    CHECK(DeviceInterruptMessageControllerResolve(&query, &sentinel) == OS_EOK && sentinel == rightDomain);
    __CheckEmpty();
    puts("Message backends: distinct firmware identities, copied callbacks, allocation rollback, cleanup retry and permanent domains passed");
}

// The table indices of the two LateWrites test controllers. Each has two
// message slots, at Base and Base + 1.
#define LATE_WRITES_ARRIVE_BASE  160U
#define LATE_WRITES_DROPPED_BASE 170U

// Create a group of both vectors of a test controller, bind __CountHandler to
// each and, when enable is set, enable the group and check that a raised
// vector reaches its handler. Writes the table indices of the vectors to
// indices and returns the group handle.
static uuid_t
__CreateLateWritesGroup(
    _In_  uuid_t controllerId,
    _In_  int    kernelHandlers,
    _In_  int    enable,
    _Out_ uuid_t indices[2])
{
    InterruptGroupRequest_t request = {
        .ControllerID = controllerId, .Minimum = 2, .Optimal = 2, .Kind = InterruptSourceMessage
    };
    InterruptResourceTable_t resources = { .Handler = __CountHandler };
    InterruptGroupResult_t result;
    unsigned int calls;
    uint32_t i;

    CHECK(InterruptGroupCreate(&request, kernelHandlers, &result) == OS_EOK && result.Count == 2);
    for (i = 0; i < 2; i++) {
        indices[i] = LOWORD(g_groups->Vectors[i].Id);
        CHECK(InterruptGroupBind(InterruptGroupCallerKernel, result.Handle, i, &resources) == OS_EOK);
    }
    if (enable) {
        CHECK(InterruptGroupSetEnabled(InterruptGroupCallerKernel, result.Handle, 1) == OS_EOK);
        calls = g_handlerCalls;
        for (i = 0; i < 2; i++) {
            InterruptHandle(NULL, indices[i]);
        }
        CHECK(g_handlerCalls == calls + 2);
    }
    return result.Handle;
}

// Check that both table slots of a released group were kept (retired), and
// remove what the harness keeps, as reboot would.
static void
__CheckLateWritesKept(
    _In_ const uuid_t indices[2])
{
    SystemInterrupt_t* tombstone;
    unsigned int       calls = g_handlerCalls;
    uint32_t           i;

    for (i = 0; i < 2; i++) {
        tombstone = atomic_load(&__TableEntry(indices[i])->Descriptor);
        CHECK(tombstone != NULL && tombstone->GroupEnabled == &g_retiredGroupEnabled);
        CHECK(__TableEntry(indices[i])->Penalty == 1);
        InterruptHandle(NULL, indices[i]);
        CHECK(g_handlerCalls == calls);
        CHECK(InterruptUnregister(tombstone->Id) == OS_EOK);
    }
}

// Check that both table slots of a released group are free.
static void
__CheckLateWritesFree(
    _In_ const uuid_t indices[2])
{
    uint32_t i;

    for (i = 0; i < 2; i++) {
        CHECK(atomic_load(&__TableEntry(indices[i])->Descriptor) == NULL);
        CHECK(__TableEntry(indices[i])->Penalty == 0);
    }
}

// A message backend says what its hardware does with a device write that
// arrives after Release. On a LateWritesArrive controller a user group that
// was ever enabled keeps its table slots after release and after its process
// ended, and the backend's Release sees retire 1. On a LateWritesDropped controller the
// same group frees them with retire 0, and a second group gets the same slots
// and its handlers run. Kernel handler groups and groups that were never
// enabled are released plainly on both. An unknown value is refused when the
// controller is created.
static void
__TestLateWrites(void)
{
    static struct __TestMessageController arrive = { .Base = LATE_WRITES_ARRIVE_BASE };
    static struct __TestMessageController dropped = { .Base = LATE_WRITES_DROPPED_BASE };
    struct InterruptMessageBackend backend = {
        .Operations = { __TestControllerCapacity, __TestControllerReserve,
                        __TestControllerEnable, __TestControllerRelease },
        .Context = &dropped
    };
    InterruptMessageControllerIdentity_t identity = {
        .Version = 1, .Kind = InterruptMessageControllerKindDeviceTree, .FirmwareNode = 500
    };
    InterruptGroupRequest_t request = {
        .Minimum = 1, .Optimal = 1, .Kind = InterruptSourceMessage
    };
    InterruptGroupResult_t rejected;
    SystemInterruptController_t* controller;
    uuid_t arriveId;
    uuid_t droppedId;
    uuid_t sentinel = 0xdead;
    uuid_t handle;
    uuid_t indices[2];
    uuid_t again[2];
    unsigned int retirements;
    unsigned int releases;

    // User handlers run from the address the clone of their page returns.
    g_identityClone = 1;

    // An unknown value is refused, and nothing is registered.
    backend.LateWrites = (InterruptMessageLateWrites_t)(InterruptMessageLateWritesDropped + 1);
    CHECK(InterruptMessageControllerCreate(&identity, &backend, &sentinel) == OS_EINVALPARAMS);
    backend.LateWrites = (InterruptMessageLateWrites_t)0x7fffffff;
    CHECK(InterruptMessageControllerCreate(&identity, &backend, &sentinel) == OS_EINVALPARAMS);
    CHECK(sentinel == 0xdead && InterruptMessageControllerResolve(&identity, &sentinel) == OS_ENOTSUPPORTED);

    backend.LateWrites = InterruptMessageLateWritesDropped;
    CHECK(InterruptMessageControllerCreate(&identity, &backend, &droppedId) == OS_EOK);
    identity.FirmwareNode = 501;
    backend.Context = &arrive;
    backend.LateWrites = InterruptMessageLateWritesArrive;
    CHECK(InterruptMessageControllerCreate(&identity, &backend, &arriveId) == OS_EOK);
    g_registryAllocations += 2;

    // The query answers the value of each controller. A backend that does
    // not set the field, as the platform one, answers Arrive.
    CHECK(InterruptMessageControllerLookup(droppedId, 0, &controller) == OS_EOK);
    CHECK(InterruptMessageControllerLateWrites(controller) == InterruptMessageLateWritesDropped);
    CHECK(InterruptMessageControllerLookup(arriveId, 0, &controller) == OS_EOK);
    CHECK(InterruptMessageControllerLateWrites(controller) == InterruptMessageLateWritesArrive);
    CHECK(InterruptMessageControllerLookup(g_testMessageDomain, 0, &controller) == OS_EOK);
    CHECK(InterruptMessageControllerLateWrites(controller) == InterruptMessageLateWritesArrive);

    // Arrive: an enabled user group keeps its slots after release, and the
    // next group finds both slots taken.
    retirements = arrive.Retirements;
    releases = arrive.Releases;
    handle = __CreateLateWritesGroup(arriveId, 0, 1, indices);
    CHECK(indices[0] == LATE_WRITES_ARRIVE_BASE && indices[1] == LATE_WRITES_ARRIVE_BASE + 1);
    CHECK(ScInterruptRelease(handle) == OS_EOK);
    CHECK(arrive.Retirements == retirements + 2 && arrive.Releases == releases + 2);
    request.ControllerID = arriveId;
    CHECK(InterruptGroupCreate(&request, 0, &rejected) == OS_EBUSY);
    __CheckLateWritesKept(indices);

    // Arrive: the same after the driver process ended and the kernel
    // released its group.
    retirements = arrive.Retirements;
    (void)__CreateLateWritesGroup(arriveId, 0, 1, indices);
    InterruptReleaseProcess(2);
    CHECK(arrive.Retirements == retirements + 2 && g_groups == NULL);
    __CheckLateWritesKept(indices);

    // Dropped: an enabled user group frees its slots on release, with
    // retire 0. A second group gets the same slots and its handlers run.
    retirements = dropped.Retirements;
    releases = dropped.Releases;
    handle = __CreateLateWritesGroup(droppedId, 0, 1, indices);
    CHECK(indices[0] == LATE_WRITES_DROPPED_BASE && indices[1] == LATE_WRITES_DROPPED_BASE + 1);
    CHECK(ScInterruptRelease(handle) == OS_EOK);
    CHECK(dropped.Retirements == retirements && dropped.Releases == releases + 2);
    __CheckLateWritesFree(indices);
    handle = __CreateLateWritesGroup(droppedId, 0, 1, again);
    CHECK(again[0] == indices[0] && again[1] == indices[1]);

    // Dropped: the same after the driver process ended.
    InterruptReleaseProcess(2);
    CHECK(dropped.Retirements == retirements && g_groups == NULL);
    __CheckLateWritesFree(indices);
    handle = __CreateLateWritesGroup(droppedId, 0, 1, again);
    CHECK(again[0] == indices[0] && again[1] == indices[1]);
    CHECK(ScInterruptRelease(handle) == OS_EOK);
    __CheckLateWritesFree(indices);

    // Kernel handler groups and groups that were never enabled are released
    // plainly on both controllers.
    retirements = arrive.Retirements + dropped.Retirements;
    handle = __CreateLateWritesGroup(arriveId, 1, 1, indices);
    CHECK(InterruptGroupRelease(InterruptGroupCallerKernel, handle) == OS_EOK);
    __CheckLateWritesFree(indices);
    handle = __CreateLateWritesGroup(droppedId, 1, 1, indices);
    CHECK(InterruptGroupRelease(InterruptGroupCallerKernel, handle) == OS_EOK);
    __CheckLateWritesFree(indices);
    handle = __CreateLateWritesGroup(arriveId, 0, 0, indices);
    CHECK(ScInterruptRelease(handle) == OS_EOK);
    __CheckLateWritesFree(indices);
    handle = __CreateLateWritesGroup(droppedId, 0, 0, indices);
    CHECK(ScInterruptRelease(handle) == OS_EOK);
    __CheckLateWritesFree(indices);
    CHECK(arrive.Retirements + dropped.Retirements == retirements);
    CHECK(arrive.Resources == 0 && dropped.Resources == 0);
    g_identityClone = 0;
    __CheckEmpty();
    puts("Late writes: Arrive keeps enabled user slots, Dropped gives them out again, unknown values refused passed");
}

// A group that can't be created gives its reservations back. When the controller
// refuses one of them, the log names the reservation, which stays, and the other
// one is still released. The group is freed, so the one that stays must not point
// at its enable flag.
static void
__TestDiscardFailure(void)
{
    static struct __TestMessageController function = { .Base = 236, .FailReleaseOf = 1 };
    const InterruptMessageControllerIdentity_t identity = {
        .Version = 1, .Kind = InterruptMessageControllerKindDeviceTree, .FirmwareNode = 1236
    };
    const struct InterruptMessageBackend backend = {
        .Operations = { __TestControllerCapacity, __TestControllerReserve,
                        __TestControllerEnable, __TestControllerRelease },
        .Context = &function
    };
    InterruptGroupRequest_t request = { .Minimum = 2, .Optimal = 2, .Kind = InterruptSourceMessage };
    InterruptGroupResult_t  result = { 0 };
    SystemInterrupt_t*      kept;
    char                    expected[128];
    uint32_t                generation = g_groupGeneration;
    uuid_t                  id;

    CHECK(InterruptMessageControllerCreate(&identity, &backend, &request.ControllerID) == OS_EOK);
    g_registryAllocations++;

    // Both messages are reserved, and then no group handle is left.
    g_groupGeneration = UINT32_MAX >> 16U;
    __CaptureDiagnostics("__DiscardReservedGroup: InterruptRelease id", OSSYSLOGLEVEL_ERROR);
    CHECK(InterruptGroupCreate(&request, 1, &result) == OS_EOOM);
    g_captureDiagnostics = 0;
    g_groupGeneration = generation;
    CHECK(g_matchingDiagnostics == 1 && function.Releases == 1 && function.Resources == 1);

    kept = atomic_load(&__TableEntry(236)->Descriptor);
    CHECK(kept != NULL && !atomic_load(&kept->Enabled));
    CHECK(kept->GroupEnabled == NULL);
    CHECK(atomic_load(&__TableEntry(237)->Descriptor) == NULL);
    id = kept->Id;
    snprintf(expected, sizeof(expected), "__DiscardReservedGroup: InterruptRelease id %u failed, it stays reserved: %u",
             id, OS_EUNKNOWN);
    CHECK(strstr(g_lastMatch, expected) != NULL);

    // Only the test can release it now.
    function.FailReleaseOf = 0;
    CHECK(InterruptRelease(id, 0) == OS_EOK && function.Resources == 0);
    __CheckEmpty();
    puts("Discarded group: a failed release is logged, stays reserved and does not stop the others passed");
}

// Create a PciFunction controller for segment and requesterId on the test
// backend.
static oserr_t
__RegisterPciFunctionController(
    _In_  uint32_t                        segment,
    _In_  uint32_t                        requesterId,
    _In_  struct __TestMessageController* context,
    _Out_ uuid_t*                         idOut)
{
    const InterruptMessageControllerIdentity_t identity = {
        .Version = 1, .Kind = InterruptMessageControllerKindPciFunction,
        .FirmwareNode = segment, .RequesterId = requesterId
    };
    const struct InterruptMessageBackend backend = {
        .Operations = { __TestControllerCapacity, __TestControllerReserve,
                        __TestControllerEnable, __TestControllerRelease },
        .Context = context
    };

    return InterruptMessageControllerCreate(&identity, &backend, idOut);
}

/** @brief How the model of a registered CreateController answers. */
enum __TestPciHookAnswer {
    // Answer g_pciHookStatus and create nothing, as generic AArch64 does with
    // OS_ENOTSUPPORTED for a function without an ITS.
    TestPciHookFail,
    // Create the controller and answer its ID, as generic AArch64 does.
    TestPciHookCreate,
    // Create the controller as another caller would, then answer OS_EEXISTS,
    // as the platform does for the caller that comes second.
    TestPciHookRace
};

static enum __TestPciHookAnswer        g_pciHookAnswer = TestPciHookFail;
static oserr_t                         g_pciHookStatus = OS_ENOTSUPPORTED;
static unsigned int                    g_pciHookCalls;
static uint32_t                        g_pciHookSegment;
static uint16_t                        g_pciHookRequesterId;
static uuid_t                          g_pciHookOtherId;
static struct __TestMessageController  g_pciHookBackend = { .Base = 250 };

// Model of CreateController in InterruptPciMessageOperations. The production
// version is in kernel/arch/aarch64/interrupts/gic/its/pci.c. It allocates and
// takes a mutex, so the interrupt core must call it without its controller
// lock. A held lock would also deadlock the registration below.
static oserr_t
__TestPciHookCreateController(
    _In_  uint32_t segment,
    _In_  uint16_t requesterId,
    _Out_ uuid_t*  idOut)
{
    oserr_t status;

    CHECK(g_spinlocksHeld == 0);
    g_pciHookCalls++;
    g_pciHookSegment = segment;
    g_pciHookRequesterId = requesterId;
    switch (g_pciHookAnswer) {
        case TestPciHookCreate:
            return __RegisterPciFunctionController(segment, requesterId, &g_pciHookBackend, idOut);
        case TestPciHookRace:
            status = __RegisterPciFunctionController(segment, requesterId, &g_pciHookBackend, &g_pciHookOtherId);
            CHECK(status == OS_EOK);
            return OS_EEXISTS;
        default:
            return g_pciHookStatus;
    }
}

// Model of GetDoorbellPage in InterruptPciMessageOperations. The page names the
// function, so a call for another function shows.
static oserr_t
__TestPciHookGetDoorbellPage(
    _In_  uint32_t  segment,
    _In_  uint16_t  requesterId,
    _Out_ uint64_t* doorbellPageOut)
{
    CHECK(g_spinlocksHeld == 0);
    if (g_pciHookStatus != OS_EOK) {
        return g_pciHookStatus;
    }
    *doorbellPageOut = ((uint64_t)segment << 32) | ((uint64_t)requesterId << 12);
    return OS_EOK;
}

// The calls that a second registration tries to bring in. They must never run.
static oserr_t
__TestPciOtherCreateController(
    _In_  uint32_t segment,
    _In_  uint16_t requesterId,
    _Out_ uuid_t*  idOut)
{
    CHECK(0);
    return OS_EUNKNOWN;
}

static oserr_t
__TestPciOtherGetDoorbellPage(
    _In_  uint32_t  segment,
    _In_  uint16_t  requesterId,
    _Out_ uint64_t* doorbellPageOut)
{
    CHECK(0);
    return OS_EUNKNOWN;
}

// A platform registers its calls for PCI functions once. Until then no function
// has a controller or a doorbell of its own, as on x86 and the Raspberry Pi. A
// table with a missing call is refused and registers nothing, and a second
// table is refused and changes nothing. Leaves the model registered for
// __TestPciFunctionHook.
static void
__TestPciFunctionRegistration(void)
{
    const InterruptMessageControllerIdentity_t query = {
        .Version = 1, .Kind = InterruptMessageControllerKindPciFunction, .FirmwareNode = 4, .RequesterId = 0x0310
    };
    const struct InterruptPciMessageOperations noCreate = { .GetDoorbellPage = __TestPciHookGetDoorbellPage };
    const struct InterruptPciMessageOperations noDoorbell = { .CreateController = __TestPciHookCreateController };
    const struct InterruptPciMessageOperations other = {
        .CreateController = __TestPciOtherCreateController, .GetDoorbellPage = __TestPciOtherGetDoorbellPage
    };
    struct InterruptPciMessageOperations operations = {
        .CreateController = __TestPciHookCreateController, .GetDoorbellPage = __TestPciHookGetDoorbellPage
    };
    uint64_t     page = 0xdead;
    uuid_t       id = 0xdead;
    unsigned int calls = g_pciHookCalls;

    // Nothing is registered, also after each refused table.
    CHECK(InterruptMessageControllerResolve(&query, &id) == OS_ENOTSUPPORTED);
    CHECK(InterruptPciMessageGetDoorbellPage(4, 0x0310, &page) == OS_ENOTSUPPORTED);
    CHECK(InterruptPciMessageRegisterOperations(NULL) == OS_EINVALPARAMS);
    CHECK(InterruptPciMessageRegisterOperations(&noCreate) == OS_EINVALPARAMS);
    CHECK(InterruptPciMessageRegisterOperations(&noDoorbell) == OS_EINVALPARAMS);
    CHECK(InterruptMessageControllerResolve(&query, &id) == OS_ENOTSUPPORTED);
    CHECK(InterruptPciMessageGetDoorbellPage(4, 0x0310, &page) == OS_ENOTSUPPORTED);
    CHECK(id == 0xdead && page == 0xdead && g_pciHookCalls == calls);

    // The table is copied, so the caller's one may go away.
    CHECK(InterruptPciMessageRegisterOperations(&operations) == OS_EOK);
    memset(&operations, 0, sizeof(operations));

    // The answers of the platform are passed on.
    g_pciHookAnswer = TestPciHookFail;
    g_pciHookStatus = OS_EDEVFAULT;
    CHECK(InterruptMessageControllerResolve(&query, &id) == OS_EDEVFAULT);
    CHECK(InterruptPciMessageGetDoorbellPage(4, 0x0310, &page) == OS_EDEVFAULT);
    CHECK(id == 0xdead && page == 0xdead && g_pciHookCalls == ++calls);
    g_pciHookStatus = OS_EOK;
    CHECK(InterruptPciMessageGetDoorbellPage(4, 0x0310, &page) == OS_EOK && page == 0x400310000ULL);

    // The first table stays in use.
    CHECK(InterruptPciMessageRegisterOperations(&other) == OS_EEXISTS);
    CHECK(InterruptPciMessageGetDoorbellPage(4, 0x0311, &page) == OS_EOK && page == 0x400311000ULL);
    g_pciHookStatus = OS_ENOTSUPPORTED;
    CHECK(InterruptMessageControllerResolve(&query, &id) == OS_ENOTSUPPORTED);
    CHECK(id == 0xdead && g_pciHookCalls == ++calls);
    __CheckEmpty();
    puts("PciFunction registration: none answers not supported, incomplete and second tables refused passed");
}

// The PciFunction kind names one PCI function by segment (FirmwareNode) and
// requester ID. Both are 16 bits. The other kinds must keep RequesterId zero.
static void
__TestPciFunctionIdentity(void)
{
    static struct __TestMessageController function = { .Base = 220 };
    static struct __TestMessageController sibling = { .Base = 230 };
    static struct __TestMessageController last = { .Base = 240 };
    InterruptMessageControllerIdentity_t query = {
        .Version = 1, .Kind = InterruptMessageControllerKindPciFunction,
        .FirmwareNode = 0, .RequesterId = 0x0108
    };
    InterruptGroupRequest_t request = {
        .Minimum = 1, .Optimal = 1, .Kind = InterruptSourceMessage
    };
    InterruptGroupResult_t group;
    DeviceInterruptMessage_t message;
    uuid_t functionDomain;
    uuid_t siblingDomain;
    uuid_t otherSegmentDomain;
    uuid_t lastDomain;
    uuid_t sentinel = 0xdead;

    // No controller was created for the function, and the architecture hook
    // creates none (its model answers OS_ENOTSUPPORTED, as x86 does).
    CHECK(DeviceInterruptMessageControllerResolve(&query, &sentinel) == OS_ENOTSUPPORTED);
    CHECK(InterruptMessageControllerResolve(&query, &sentinel) == OS_ENOTSUPPORTED);
    CHECK(sentinel == 0xdead);

    // Segment and requester ID are 16 bits each.
    query.FirmwareNode = 0x10000;
    CHECK(DeviceInterruptMessageControllerResolve(&query, &sentinel) == OS_EINVALPARAMS);
    query.FirmwareNode = 0;
    query.RequesterId = 0x10000;
    CHECK(DeviceInterruptMessageControllerResolve(&query, &sentinel) == OS_EINVALPARAMS);
    query.RequesterId = 0x0108;
    CHECK(__RegisterPciFunctionController(0x10000, 0x0108, &function, &sentinel) == OS_EINVALPARAMS);
    CHECK(__RegisterPciFunctionController(0, 0x10000, &function, &sentinel) == OS_EINVALPARAMS);
    CHECK(__RegisterPciFunctionController(0, UINT32_MAX, &function, &sentinel) == OS_EINVALPARAMS);
    CHECK(sentinel == 0xdead);

    // Two functions that differ only in requester ID (function 0 and 1 of
    // device 1 on bus 1) are two controllers. The same requester ID in
    // another segment is a third. A duplicate is refused.
    CHECK(__RegisterPciFunctionController(0, 0x0108, &function, &functionDomain) == OS_EOK);
    CHECK(__RegisterPciFunctionController(0, 0x0109, &sibling, &siblingDomain) == OS_EOK);
    CHECK(__RegisterPciFunctionController(1, 0x0108, &sibling, &otherSegmentDomain) == OS_EOK);
    CHECK(__RegisterPciFunctionController(0, 0x0108, &sibling, &sentinel) == OS_EEXISTS);
    CHECK(sentinel == 0xdead);
    CHECK(__RegisterPciFunctionController(0xFFFF, 0xFFFF, &last, &lastDomain) == OS_EOK);
    g_registryAllocations += 4;
    CHECK(functionDomain != siblingDomain && functionDomain != otherSegmentDomain);
    CHECK(siblingDomain != otherSegmentDomain && lastDomain != functionDomain);

    CHECK(DeviceInterruptMessageControllerResolve(&query, &sentinel) == OS_EOK && sentinel == functionDomain);
    query.RequesterId = 0x0109;
    CHECK(DeviceInterruptMessageControllerResolve(&query, &sentinel) == OS_EOK && sentinel == siblingDomain);
    query.FirmwareNode = 1;
    query.RequesterId = 0x0108;
    CHECK(DeviceInterruptMessageControllerResolve(&query, &sentinel) == OS_EOK && sentinel == otherSegmentDomain);
    query.FirmwareNode = 0xFFFF;
    query.RequesterId = 0xFFFF;
    CHECK(DeviceInterruptMessageControllerResolve(&query, &sentinel) == OS_EOK && sentinel == lastDomain);
    query.FirmwareNode = 0;
    query.RequesterId = 0x010A;
    CHECK(DeviceInterruptMessageControllerResolve(&query, &sentinel) == OS_ENOTSUPPORTED);
    CHECK(sentinel == lastDomain);

    // A DeviceTree query with the segment as its node does not find the
    // function's controller.
    query.Kind = InterruptMessageControllerKindDeviceTree;
    query.FirmwareNode = 1;
    query.RequesterId = 0;
    sentinel = 0xdead;
    CHECK(DeviceInterruptMessageControllerResolve(&query, &sentinel) == OS_ENOTSUPPORTED);
    CHECK(sentinel == 0xdead);

    // The older kinds still refuse a requester ID, on lookup and on create.
    query.RequesterId = 0x0108;
    CHECK(DeviceInterruptMessageControllerResolve(&query, &sentinel) == OS_EINVALPARAMS);
    {
        const struct InterruptMessageBackend backend = {
            .Operations = { __TestControllerCapacity, __TestControllerReserve,
                            __TestControllerEnable, __TestControllerRelease },
            .Context = &sibling
        };

        CHECK(InterruptMessageControllerCreate(&query, &backend, &sentinel) == OS_EINVALPARAMS);
        query.Kind = InterruptMessageControllerKindPlatform;
        query.FirmwareNode = 0;
        CHECK(InterruptMessageControllerCreate(&query, &backend, &sentinel) == OS_EINVALPARAMS);
        CHECK(DeviceInterruptMessageControllerResolve(&query, &sentinel) == OS_EINVALPARAMS);
    }
    CHECK(sentinel == 0xdead);

    // Each function's controller hands out its own backend's messages.
    request.ControllerID = siblingDomain;
    CHECK(ScInterruptAllocate(&request, &group) == OS_EOK);
    CHECK(ScInterruptGetMessage(group.Handle, 0, &message) == OS_EOK);
    CHECK(message.AddressLow == sibling.Base * 4096 && message.Data == 0);
    CHECK(sibling.Resources == 1 && function.Resources == 0);
    CHECK(ScInterruptRelease(group.Handle) == OS_EOK);
    CHECK(sibling.Resources == 0);
    __CheckEmpty();
    puts("PciFunction identity: 16-bit segment and requester ID, one controller per function, duplicates refused passed");
}

// The resolve path asks the platform (the hook) only for a PciFunction identity
// that has no controller, passes its answers on, and closes the race between
// two callers for one function.
static void
__TestPciFunctionHook(void)
{
    InterruptMessageControllerIdentity_t query = {
        .Version = 1, .Kind = InterruptMessageControllerKindDeviceTree, .FirmwareNode = 77
    };
    InterruptGroupRequest_t request = {
        .Minimum = 1, .Optimal = 1, .Kind = InterruptSourceMessage
    };
    static const oserr_t failures[] = { OS_EOOM, OS_EDEVFAULT, OS_ETIMEOUT };
    InterruptGroupResult_t group;
    DeviceInterruptMessage_t message;
    uuid_t created;
    uuid_t sentinel = 0xdead;
    unsigned int calls = g_pciHookCalls;
    unsigned int i;

    // Every other kind keeps its answers and never reaches the hook.
    g_pciHookAnswer = TestPciHookCreate;
    CHECK(DeviceInterruptMessageControllerResolve(&query, &sentinel) == OS_ENOTSUPPORTED);
    query.Kind = InterruptMessageControllerKindPlatform;
    query.FirmwareNode = 0;
    CHECK(DeviceInterruptMessageControllerResolve(&query, &sentinel) == OS_EOK && sentinel == g_testMessageDomain);
    CHECK(g_pciHookCalls == calls);

    // A function without a controller is passed to the hook with its segment
    // and requester ID. Its answer is passed on, and nothing is copied out.
    query.Kind = InterruptMessageControllerKindPciFunction;
    query.FirmwareNode = 2;
    query.RequesterId = 0x0210;
    sentinel = 0xdead;
    g_pciHookAnswer = TestPciHookFail;
    g_pciHookStatus = OS_ENOTSUPPORTED;
    CHECK(DeviceInterruptMessageControllerResolve(&query, &sentinel) == OS_ENOTSUPPORTED);
    CHECK(g_pciHookCalls == ++calls && g_pciHookSegment == 2 && g_pciHookRequesterId == 0x0210);
    for (i = 0; i < sizeof(failures) / sizeof(failures[0]); i++) {
        g_pciHookStatus = failures[i];
        CHECK(DeviceInterruptMessageControllerResolve(&query, &sentinel) == failures[i]);
        CHECK(InterruptMessageControllerResolve(&query, &sentinel) == failures[i]);
        calls += 2;
        CHECK(g_pciHookCalls == calls);
    }
    CHECK(sentinel == 0xdead);

    // The hook creates the controller. A second resolve finds it and does not
    // ask the hook again.
    g_pciHookAnswer = TestPciHookCreate;
    CHECK(DeviceInterruptMessageControllerResolve(&query, &created) == OS_EOK);
    CHECK(g_pciHookCalls == ++calls && created != UUID_INVALID && created != g_testMessageDomain);
    CHECK(DeviceInterruptMessageControllerResolve(&query, &sentinel) == OS_EOK && sentinel == created);
    CHECK(InterruptMessageControllerResolve(&query, &sentinel) == OS_EOK && sentinel == created);
    CHECK(g_pciHookCalls == calls);

    // Another caller created the controller between the lookup and the hook,
    // so the hook answers OS_EEXISTS. The caller gets the other one's ID.
    query.FirmwareNode = 3;
    query.RequesterId = 0xFFFE;
    sentinel = 0xdead;
    g_pciHookAnswer = TestPciHookRace;
    CHECK(InterruptMessageControllerResolve(&query, &sentinel) == OS_EOK);
    CHECK(g_pciHookCalls == ++calls && g_pciHookSegment == 3 && g_pciHookRequesterId == 0xFFFE);
    CHECK(sentinel == g_pciHookOtherId && sentinel != created);
    g_pciHookAnswer = TestPciHookCreate;
    CHECK(InterruptMessageControllerResolve(&query, &sentinel) == OS_EOK && sentinel == g_pciHookOtherId);
    CHECK(g_pciHookCalls == calls);

    // OS_EEXISTS while no controller has the identity: the function's
    // messages carry the hardware ID of another function. It gets none.
    query.FirmwareNode = 2;
    query.RequesterId = 0x0211;
    sentinel = 0xdead;
    g_pciHookAnswer = TestPciHookFail;
    g_pciHookStatus = OS_EEXISTS;
    CHECK(DeviceInterruptMessageControllerResolve(&query, &sentinel) == OS_ENOTSUPPORTED);
    CHECK(g_pciHookCalls == ++calls && sentinel == 0xdead);

    // The created controller hands out the messages of its backend.
    request.ControllerID = created;
    CHECK(ScInterruptAllocate(&request, &group) == OS_EOK);
    CHECK(ScInterruptGetMessage(group.Handle, 0, &message) == OS_EOK);
    CHECK(message.AddressHigh == 1 && message.AddressLow == g_pciHookBackend.Base * 4096 && message.Data == 0);
    CHECK(ScInterruptRelease(group.Handle) == OS_EOK);
    CHECK(g_pciHookBackend.Resources == 0);

    g_pciHookAnswer = TestPciHookFail;
    g_pciHookStatus = OS_ENOTSUPPORTED;
    g_registryAllocations += 2;
    __CheckEmpty();
    puts("PciFunction hook: asked once per function, answers passed on, race and shared hardware IDs resolved passed");
}

static void
__TestCommonMessageReservations(void)
{
    InterruptDescriptor_t descriptor = { .Line = 224, .Pin = INTERRUPT_NONE };
    InterruptDescriptor_t automatic = { .Line = INTERRUPT_NONE, .Pin = INTERRUPT_NONE };
    InterruptGroupRequest_t request = {
        .Minimum = 2, .Optimal = 2, .Kind = InterruptSourceMessage
    };
    InterruptGroupResult_t group;
    InterruptMessage_t message;
    SystemInterrupt_t* entry;
    uuid_t standalone;
    uuid_t second;
    uuid_t rejected;
    unsigned int calls;

    g_messageVectors = 3;
    descriptor.ResourceTable.Handler = __CountHandler;
    standalone = InterruptRegister(&descriptor, INTERRUPT_KERNEL | INTERRUPT_MSI);
    CHECK(standalone != UUID_INVALID && LOWORD(standalone) == 224);
    CHECK(descriptor.MsiAddress == 0xfee02000 && descriptor.MsiValue == 224);
    entry = InterruptGet(standalone);
    CHECK(entry->Routing.Controller->Type == SystemInterruptControllerMessage);
    CHECK(entry->Flags & INTERRUPT_EXCLUSIVE);
    InterruptPut(entry);
    calls = g_handlerCalls;
    InterruptHandle(NULL, 224);
    CHECK(g_handlerCalls == calls + 1);

    CHECK(InterruptGroupCreate(&request, 1, &group) == OS_EOK);
    CHECK(InterruptGroupGetMessage(InterruptGroupCallerKernel, group.Handle, 0, &message) == OS_EOK);
    CHECK(message.Address == descriptor.MsiAddress && message.Data == 225);
    CHECK(InterruptReserve(&automatic, INTERRUPT_KERNEL | INTERRUPT_MSI, &rejected) == OS_EBUSY);
    CHECK(InterruptGroupRelease(InterruptGroupCallerKernel, group.Handle) == OS_EOK);
    CHECK(InterruptReserve(&automatic, INTERRUPT_KERNEL | INTERRUPT_MSI, &second) == OS_EOK);
    CHECK(automatic.Line == 225 && automatic.MsiValue == 225);
    CHECK(InterruptUnregister(second) == OS_EOK);

    // Candidate-list requests use the same message encoder and exclusive pool.
    automatic.Line = INTERRUPT_NONE;
    automatic.Vectors[0] = 226;
    automatic.Vectors[1] = INTERRUPT_NONE;
    CHECK(InterruptReserve(&automatic, INTERRUPT_KERNEL | INTERRUPT_MSI | INTERRUPT_VECTOR, &second) == OS_EOK);
    CHECK(LOWORD(second) == 226 && automatic.MsiValue == 226);
    CHECK(InterruptUnregister(second) == OS_EOK);
    CHECK(InterruptUnregister(standalone) == OS_EOK);
    g_messageVectors = 0;
    CHECK(InterruptReserve(&automatic, INTERRUPT_KERNEL | INTERRUPT_MSI, &rejected) == OS_ENOTSUPPORTED);
    __CheckEmpty();
    puts("Common reservations: standalone MSI, group contention, encoding, fixed/candidate vectors and reuse passed");
}

static void
__TestLocalReservationBeforeDiscovery(void)
{
    InterruptDescriptor_t descriptor = { .Line = 64, .Pin = INTERRUPT_NONE };
    SystemInterrupt_t* entry;
    uuid_t id;

    CHECK(g_interruptControllers == NULL);
    CHECK(InterruptReserve(&descriptor, INTERRUPT_KERNEL | INTERRUPT_SOFT, &id) == OS_EOK);
    entry = InterruptGet(id);
    CHECK(entry->Routing.Controller == NULL);
    InterruptPut(entry);
    CHECK(InterruptUnregister(id) == OS_EOK);
    __CheckEmpty();
    puts("CPU-local reservation before controller discovery passed");
}
