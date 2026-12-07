#include <os/types/interrupt_group.h>
#include <os/types/interrupt_controller.h>
#include <ddk/interrupts/bus.h>
// Exercise real component lookup, syscall copies, descriptor allocation and groups.
static void
__TestMixedControllerComponents(void)
{
    SystemInterruptController_t* first;
    SystemInterruptController_t* last;
    SystemInterruptController_t* message;

    CHECK(GetNextInterruptController(NULL)->Type == SystemInterruptControllerMessage);
    CHECK(GetInterruptControllerByLine(0) == NULL);
    CHECK(CreateInterruptController(0, -1, 1, 0) == OS_EINVALPARAMS);
    CHECK(CreateInterruptController(0, 0, 0, 0) == OS_EINVALPARAMS);
    CHECK(CreateInterruptController(0, INT_MAX, 2, 0) == OS_EINVALPARAMS);
    g_failAllocation = 1;
    CHECK(CreateInterruptController(0, 32, 16, 0) == OS_EOOM);
    g_failAllocation = 0;
    CHECK(CreateInterruptController(g_testMessageDomain, 32, 16, 0x1000) == OS_EOK);
    CHECK(CreateInterruptController(12, INT_MAX, 1, 0x2000) == OS_EOK);
    g_registryAllocations += 2;
    first = GetInterruptControllerByLine(32);
    last = GetNextInterruptController(first);
    CHECK(first->Id == g_testMessageDomain && last->Id == 12);
    CHECK(GetNextInterruptController(last) == NULL);
    CHECK(GetInterruptControllerByLine(32) == first && GetInterruptControllerByLine(47) == first);
    CHECK(GetInterruptControllerByLine(48) == NULL && GetInterruptControllerByLine(INT_MAX) == last);
    CHECK(GetPinOffsetByLine(47) == 15 && GetPinOffsetByLine(INTERRUPT_NONE) == INTERRUPT_NONE);
    CHECK(InterruptMessageControllerLookup(g_testMessageDomain, 0, &message) == OS_EOK);
    CHECK(message != first && message->Type == SystemInterruptControllerMessage);
    __CheckEmpty();
    puts("Mixed controllers: line iteration and lookup remain separate from message domain IDs passed");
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
    g_denyInterruptControl = 1;
    CHECK(DeviceInterruptMessageControllerResolve(&query, &domain) == OS_EPERMISSIONS);
    CHECK(domain == 0xdead);
    g_denyInterruptControl = 0;
    g_failCopy = 1;
    CHECK(DeviceInterruptMessageControllerResolve(&query, &domain) == OS_EINVALPARAMS);
    g_failCopy = 0;
    g_failCopyOut = 1;
    CHECK(DeviceInterruptMessageControllerResolve(&query, &domain) == OS_EINVALPARAMS);
    g_failCopyOut = 0;
    CHECK(domain == 0xdead && g_allocationCalls == calls);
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
    CHECK(InterruptGroupRelease(first.Handle) == OS_EOK);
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
    return InterruptConfigure(resource, enable);
}

static oserr_t
__TestControllerRelease(
    _In_ void*                                context,
    _In_ const InterruptControllerResource_t* resource,
    _In_ int                                  retire)
{
    struct __TestMessageController* controller = context;

    CHECK(resource->Token != 0 && controller->Resources != 0);
    if (controller->FailRelease) {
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
    CHECK(InterruptReserveMessage(self->Domain, 0, INTERRUPT_KERNEL, &rejected, &message) == OS_EBUSY);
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
    CHECK(CreateInterruptMessageController(&query, &backend, &sentinel) == OS_EINVALPARAMS);
    CHECK(sentinel == 0xdead);
    query.Version = 1;
    g_failAllocation = 1;
    CHECK(CreateInterruptMessageController(&query, &backend, &sentinel) == OS_EOOM);
    g_failAllocation = 0;
    CHECK(sentinel == 0xdead);
    CHECK(CreateInterruptMessageController(&query, &backend, &leftDomain) == OS_EOK);
    CHECK(CreateInterruptMessageController(&query, &backend, &sentinel) == OS_EEXISTS);
    CHECK(sentinel == 0xdead);
    CHECK(DeviceInterruptMessageControllerResolve(&query, &sentinel) == OS_EOK && sentinel == leftDomain);
    query.FirmwareNode++;
    backend.Context = &right;
    generation = g_messageControllerIdGen;
    g_messageControllerIdGen = UINT32_MAX;
    CHECK(CreateInterruptMessageController(&query, &backend, &sentinel) == OS_EOVERFLOW);
    g_messageControllerIdGen = generation;
    CHECK(CreateInterruptMessageController(&query, &backend, &rightDomain) == OS_EOK);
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
    CHECK(InterruptReserveMessage(leftDomain, 0, INTERRUPT_KERNEL, &reservation, &coreMessage) == OS_EOK);
    releases = left.Releases;
    CHECK(InterruptReserveMessage(leftDomain, 0, INTERRUPT_KERNEL, &rejected, &coreMessage) == OS_EBUSY);
    CHECK(rejected == UUID_INVALID && left.Resources == 1 && left.Releases == releases + 1);
    CHECK(InterruptBind(reservation, &resources) == OS_EOK);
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
    CHECK(entry != NULL && entry->ControllerReleased);
    CHECK(entry->GroupEnabled == &g_retiredGroupEnabled);
    InterruptPut(entry);
    CHECK(InterruptBind(reservation, &resources) == OS_EBUSY);
    CHECK(InterruptSetEnabled(reservation, 1) == OS_EINVALPARAMS);
    CHECK(InterruptReserveMessage(leftDomain, 0, INTERRUPT_KERNEL, &rejected, &coreMessage) == OS_EBUSY);
    releases = left.Releases;
    // Harness shutdown removes the tombstone without releasing the backend twice.
    CHECK(InterruptUnregister(reservation) == OS_EOK);
    CHECK(left.Releases == releases && left.Resources == 0);

    CHECK(InterruptReserveMessage(leftDomain, 0, INTERRUPT_KERNEL, &self.Id, &coreMessage) == OS_EOK);
    self.Domain = leftDomain;
    entry = InterruptGet(self.Id);
    entry->Context = &self;
    InterruptPut(entry);
    resources.Handler = __SelfReleaseMessageHandler;
    CHECK(InterruptBind(self.Id, &resources) == OS_EOK);
    CHECK(InterruptSetEnabled(self.Id, 1) == OS_EOK);
    InterruptHandle(NULL, LOWORD(self.Id));
    CHECK(left.ActiveReleases == 2 && left.Resources == 0);
    CHECK(InterruptReserveMessage(leftDomain, 0, INTERRUPT_KERNEL, &reservation, &coreMessage) == OS_EOK);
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
        CHECK(InterruptGroupBind(result.Handle, i, &resources) == OS_EOK);
    }
    if (enable) {
        CHECK(InterruptGroupSetEnabled(result.Handle, 1) == OS_EOK);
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
// was ever enabled keeps its table slots after release and after reap, and
// the backend's Release sees retire 1. On a LateWritesDropped controller the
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
    CHECK(CreateInterruptMessageController(&identity, &backend, &sentinel) == OS_EINVALPARAMS);
    backend.LateWrites = (InterruptMessageLateWrites_t)0x7fffffff;
    CHECK(CreateInterruptMessageController(&identity, &backend, &sentinel) == OS_EINVALPARAMS);
    CHECK(sentinel == 0xdead && InterruptMessageControllerResolve(&identity, &sentinel) == OS_ENOTSUPPORTED);

    backend.LateWrites = InterruptMessageLateWritesDropped;
    CHECK(CreateInterruptMessageController(&identity, &backend, &droppedId) == OS_EOK);
    identity.FirmwareNode = 501;
    backend.Context = &arrive;
    backend.LateWrites = InterruptMessageLateWritesArrive;
    CHECK(CreateInterruptMessageController(&identity, &backend, &arriveId) == OS_EOK);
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

    // Arrive: the same after the driver died and its group was reaped.
    retirements = arrive.Retirements;
    handle = __CreateLateWritesGroup(arriveId, 0, 1, indices);
    g_deadSpace = 2;
    CHECK(InterruptGroupReap(handle) == OS_EOK);
    g_deadSpace = 0;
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

    // Dropped: the same after the driver died and its group was reaped.
    g_deadSpace = 2;
    CHECK(InterruptGroupReap(handle) == OS_EOK);
    g_deadSpace = 0;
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
    CHECK(InterruptGroupRelease(handle) == OS_EOK);
    __CheckLateWritesFree(indices);
    handle = __CreateLateWritesGroup(droppedId, 1, 1, indices);
    CHECK(InterruptGroupRelease(handle) == OS_EOK);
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

    return CreateInterruptMessageController(&identity, &backend, idOut);
}

/** @brief How the model of the architecture hook answers. */
enum __TestPciHookAnswer {
    // Answer g_pciHookStatus and create nothing, as x86 does with
    // OS_ENOTSUPPORTED.
    TestPciHookFail,
    // Create the controller and answer its ID, as generic AArch64 does.
    TestPciHookCreate,
    // Create the controller as another caller would, then answer OS_EEXISTS,
    // as the hook does for the caller that comes second.
    TestPciHookRace
};

static enum __TestPciHookAnswer        g_pciHookAnswer = TestPciHookFail;
static oserr_t                         g_pciHookStatus = OS_ENOTSUPPORTED;
static unsigned int                    g_pciHookCalls;
static uint32_t                        g_pciHookSegment;
static uint16_t                        g_pciHookRequesterId;
static uuid_t                          g_pciHookOtherId;
static struct __TestMessageController  g_pciHookBackend = { .Base = 250 };

// Model of ArchInterruptCreatePciMessageController. The production versions
// live in kernel/arch. The hook allocates and takes a mutex, so the interrupt
// core must call it without its controller lock. A held lock would also
// deadlock the registration below.
oserr_t
ArchInterruptCreatePciMessageController(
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

        CHECK(CreateInterruptMessageController(&query, &backend, &sentinel) == OS_EINVALPARAMS);
        query.Kind = InterruptMessageControllerKindPlatform;
        query.FirmwareNode = 0;
        CHECK(CreateInterruptMessageController(&query, &backend, &sentinel) == OS_EINVALPARAMS);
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

// The resolve path asks the architecture hook only for a PciFunction identity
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
    CHECK(InterruptGroupGetMessage(group.Handle, 0, &message) == OS_EOK);
    CHECK(message.Address == descriptor.MsiAddress && message.Data == 225);
    CHECK(InterruptReserve(&automatic, INTERRUPT_KERNEL | INTERRUPT_MSI, &rejected) == OS_EBUSY);
    CHECK(InterruptGroupRelease(group.Handle) == OS_EOK);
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

    CHECK(GetMachine()->InterruptController == NULL);
    CHECK(InterruptReserve(&descriptor, INTERRUPT_KERNEL | INTERRUPT_SOFT, &id) == OS_EOK);
    entry = InterruptGet(id);
    CHECK(entry->Routing.Controller->Type == SystemInterruptControllerLocal);
    InterruptPut(entry);
    CHECK(InterruptUnregister(id) == OS_EOK);
    __CheckEmpty();
    puts("CPU-local reservation before controller discovery passed");
}
