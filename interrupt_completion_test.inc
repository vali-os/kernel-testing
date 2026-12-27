#include <os/types/interrupt_group.h>
// Production completion, group and syscall paths; only hardware and VM are mocked.
static int g_completionChildHandled;
static unsigned int g_otherCompletionCalls;

static irqstatus_t
__OtherCompletionCallback(
    _In_ InterruptFunctionTable_t* functions,
    _In_ void*                     context)
{
    (void)functions;
    (void)context;
    CHECK(g_handlerCalls == g_completionHandlerBefore + 1);
    CHECK(g_ackCalls == g_completionParentBefore);
    g_otherCompletionCalls++;
    return IRQSTATUS_HANDLED;
}

static irqstatus_t
__CompletionChild(
    _In_ InterruptFunctionTable_t* functions,
    _In_ void*                     context)
{
    __CountHandler(functions, context);
    return g_completionChildHandled ? IRQSTATUS_HANDLED : IRQSTATUS_NOT_HANDLED;
}

static irqstatus_t
__CompletionCallback(
    _In_ InterruptFunctionTable_t* functions,
    _In_ void*                     context)
{
    InterruptResourceTable_t* resources = context;

    // Arbitrary test registers prove that the core invokes provider code;
    // no register layout or trigger encoding belongs in the generic kernel.
    functions->WriteIoSpace(resources->IoResources[0], 24, 0x5a, 4);
    functions->ReadIoSpace(resources->IoResources[0], 28, 4);
    return IRQSTATUS_HANDLED;
}

static void
__TestCompletionBindings(void)
{
    InterruptGroupRequest_t allocation = {
        .Minimum = 1, .Optimal = 1, .Kind = InterruptSourceMessage
    };
    InterruptGroupResult_t first;
    DeviceInterruptMessage_t firstMessage, secondMessage;
    InterruptGroupResult_t second;
    InterruptBindRequest_t bind = { .Resources.Handler = __CompletionChild };
    InterruptResourceTable_t resources = { .Handler = __CompletionCallback };
    struct InterruptBusVector vectors[2] = { 0 };
    struct InterruptBusAttachRequest provider = {
        .Principal = 2, .Device = 42, .Count = 1, .Vectors = vectors
    };
    uuid_t closeHandle;
    uuid_t completion;
    uuid_t failed;
    uuid_t id;
    unsigned int handled;

    g_identityClone = 1;
    g_messageVectors = 2;
    allocation.ControllerID = g_testMessageDomain;
    provider.ControllerID = g_testMessageDomain;
    g_completionIo = (DeviceIo_t) {
        .Id = 900, .Type = DeviceIoMemoryBased,
        .Access.Memory.Length = 64, .Access.Memory.VirtualBase = 0x1000
    };
    resources.IoResources[0] = &g_completionIo;
    g_currentSpace = 3;
    // __TestInterruptHostCapability covers each bus call. Here a driver's
    // capabilities are refused before anything is changed.
    g_callerCapabilities = __TEST_DRIVER_CAPABILITIES;
    CHECK(DeviceInterruptBusHandlerCreate(&failed) == OS_EPERMISSIONS);
    CHECK(DeviceInterruptBusAttach(&provider) == OS_EPERMISSIONS);
    CHECK(DeviceInterruptBusStatus(0, 2, 42) == OS_EPERMISSIONS);
    CHECK(DeviceInterruptBusClose(0, 2, 42) == OS_EPERMISSIONS);
    g_callerCapabilities = CAPABILITY_ALL;
    CHECK(DeviceInterruptBusAttach(NULL) == OS_EINVALPARAMS);
    CHECK(DeviceInterruptBusStatus(0, 2, 42) == OS_EINVALPARAMS);
    CHECK(DeviceInterruptBusClose(0, 2, 42) == OS_EINVALPARAMS);
    g_failCopyOut = 1;
    CHECK(DeviceInterruptBusHandlerCreate(&failed) != OS_EOK);
    CHECK(g_busHandlers == NULL);
    g_failCopyOut = 0;
    CHECK(DeviceInterruptBusHandlerCreate(&failed) == OS_EOK);
    g_failIo = g_ioCalls + 1;
    g_failUnmap = 1;
    CHECK(DeviceInterruptBusHandlerBind(failed, &resources) != OS_EOK);
    CHECK(DeviceInterruptBusHandlerRelease(failed) != OS_EOK);
    CHECK(g_liveMappings != 0);
    g_failUnmap = 0;
    g_failIo = 0;
    CHECK(DeviceInterruptBusHandlerRelease(failed) == OS_EOK);
    CHECK(g_liveMappings == 0);
    CHECK(DeviceInterruptBusHandlerCreate(&completion) == OS_EOK);
    CHECK(DeviceInterruptBusHandlerBind(completion, &resources) == OS_EOK);
    CHECK(g_liveIo == 1);
    g_currentSpace = 4;
    CHECK(DeviceInterruptBusHandlerRelease(completion) == OS_EPERMISSIONS);

    g_currentSpace = 2;
    CHECK(ScInterruptAllocate(&allocation, &first) == OS_EOK);
    CHECK(ScInterruptGetMessage(first.Handle, 0, &firstMessage) == OS_EOK);
    id = g_groups->Vectors[0].Id;
    provider.Allocation = first.Handle;
    g_currentSpace = 3;
    provider.Allocation++;
    CHECK(DeviceInterruptBusAttach(&provider) == OS_ENOENT);
    provider.Allocation--;
    provider.Principal = 9;
    CHECK(DeviceInterruptBusAttach(&provider) == OS_EPERMISSIONS);
    provider.Principal = 2;
    provider.Count = 2;
    CHECK(DeviceInterruptBusAttach(&provider) == OS_EINVALPARAMS);
    provider.Count = 1;
    provider.ControllerID++;
    CHECK(DeviceInterruptBusAttach(&provider) == OS_EINVALPARAMS);
    provider.ControllerID--;
    vectors[0].Completion = completion;
    CHECK(DeviceInterruptBusAttach(&provider) == OS_EOK);
    CHECK(DeviceInterruptBusAttach(&provider) == OS_EOK);
    g_currentSpace = 4;
    CHECK(DeviceInterruptBusAttach(&provider) == OS_EPERMISSIONS);
    CHECK(DeviceInterruptBusStatus(first.Handle, 2, 42) == OS_EPERMISSIONS);
    CHECK(DeviceInterruptBusClose(first.Handle, 2, 42) == OS_EPERMISSIONS);
    g_currentSpace = 3;
    CHECK(DeviceInterruptBusStatus(first.Handle, 9, 42) == OS_EPERMISSIONS);
    CHECK(DeviceInterruptBusClose(first.Handle, 9, 42) == OS_EPERMISSIONS);
    CHECK(DeviceInterruptBusStatus(first.Handle, 2, 43) == OS_EPERMISSIONS);
    CHECK(DeviceInterruptBusClose(first.Handle, 2, 43) == OS_EPERMISSIONS);
    provider.Device++;
    CHECK(DeviceInterruptBusAttach(&provider) == OS_EPERMISSIONS);
    provider.Device--;
    g_failCopyOut = 1;
    CHECK(DeviceInterruptBusAttach(&provider) != OS_EOK);
    g_failCopyOut = 0;
    CHECK(DeviceInterruptBusAttach(&provider) == OS_EOK);
    CHECK(vectors[0].Message.Data == firstMessage.Data);
    CHECK(DeviceInterruptBusHandlerRelease(completion) == OS_EBUSY);
    closeHandle = first.Handle;

    g_currentSpace = 2;
    CHECK(ScInterruptBind(first.Handle, &bind) == OS_EOK);
    CHECK(ScInterruptRelease(first.Handle) == OS_EBUSY);
    CHECK(ScInterruptEnable(first.Handle) == OS_EOK);
    for (handled = 0; handled < 2; handled++) {
        g_completionChildHandled = handled;
        g_completionAcks = g_completionReads = 0;
        g_completionHandlerBefore = g_handlerCalls;
        g_completionParentBefore = g_ackCalls;
        InterruptHandle(NULL, firstMessage.Data);
        CHECK(g_completionAcks == 1 && g_completionReads == 1);
        CHECK(g_ackCalls == g_completionParentBefore + 1);
    }
    g_currentSpace = 3;
    CHECK(DeviceInterruptBusClose(closeHandle, 2, 42) == OS_EBUSY);
    g_currentSpace = 2;
    InterruptReadEnter();
    g_holdReader = 1;
    CHECK(ScInterruptDisable(first.Handle) == OS_EOK);
    CHECK(!g_holdReader && g_liveIo == 1);
    g_currentSpace = 3;
    CHECK(DeviceInterruptBusClose(closeHandle, 2, 42) == OS_EOK);
    CHECK(DeviceInterruptBusClose(closeHandle, 2, 42) == OS_EOK);
    CHECK(DeviceInterruptBusAttach(&provider) == OS_ENOENT);

    // Closing a newer allocation must not erase the older one's closed state.
    g_currentSpace = 2;
    CHECK(ScInterruptAllocate(&allocation, &second) == OS_EOK);
    CHECK(ScInterruptGetMessage(second.Handle, 0, &secondMessage) == OS_EOK);
    g_currentSpace = 3;
    closeHandle = second.Handle;
    CHECK(DeviceInterruptBusClose(closeHandle, 2, 42) == OS_EOK);
    CHECK(DeviceInterruptBusAttach(&provider) == OS_ENOENT);
    g_currentSpace = 2;
    CHECK(ScInterruptRelease(second.Handle) == OS_EOK);
    CHECK(ScInterruptRelease(first.Handle) == OS_EOK);
    CHECK(InterruptUnregister(id) == OS_EOK);
    g_currentSpace = 3;
    g_failUnmap = 1;
    CHECK(DeviceInterruptBusHandlerRelease(completion) == OS_EUNKNOWN);
    g_failUnmap = 0;
    CHECK(DeviceInterruptBusHandlerRelease(completion) == OS_EOK);
    CHECK(g_busHandlers == NULL);

    g_identityClone = 0;
    g_messageVectors = 0;
    __CheckEmpty();
    puts("Provider completions: callback/EOI order, ownership, replay and mapping failure passed");
}

static void
__TestGroupAttachment(void)
{
    InterruptGroupRequest_t allocation = {
        .Minimum = 3, .Optimal = 3, .Kind = InterruptSourceMessage
    };
    InterruptGroupResult_t result;
    InterruptBindRequest_t bind = { .Resources.Handler = __CompletionChild };
    InterruptResourceTable_t resources = { .Handler = __CompletionCallback };
    struct InterruptBusVector vectors[3] = { 0 };
    struct InterruptBusAttachRequest attach = {
        .Principal = 2, .Device = 42,
        .Count = 3, .Vectors = vectors
    };
    DeviceInterruptMessage_t message;
    uuid_t completions[2];
    uuid_t ids[3];
    uuid_t foreign;
    uuid_t unready;
    uint32_t i;
    unsigned int cycle;

    g_identityClone = 1;
    g_messageVectors = 3;
    allocation.ControllerID = g_testMessageDomain;
    attach.ControllerID = g_testMessageDomain;
    resources.IoResources[0] = &g_completionIo;
    g_currentSpace = 3;
    CHECK(DeviceInterruptBusHandlerCreate(&completions[0]) == OS_EOK);
    CHECK(DeviceInterruptBusHandlerBind(completions[0], &resources) == OS_EOK);
    resources.Handler = __OtherCompletionCallback;
    CHECK(DeviceInterruptBusHandlerCreate(&completions[1]) == OS_EOK);
    CHECK(DeviceInterruptBusHandlerBind(completions[1], &resources) == OS_EOK);
    CHECK(DeviceInterruptBusHandlerCreate(&unready) == OS_EOK);
    g_currentSpace = 4;
    CHECK(DeviceInterruptBusHandlerCreate(&foreign) == OS_EOK);
    CHECK(DeviceInterruptBusHandlerBind(foreign, &resources) == OS_EOK);

    g_currentSpace = 2;
    CHECK(ScInterruptAllocate(&allocation, &result) == OS_EOK);
    attach.Allocation = result.Handle;
    g_currentSpace = 3;
    vectors[0].Completion = completions[0];
    vectors[2].Completion = completions[1];
    attach.Count = 0;
    CHECK(DeviceInterruptBusAttach(&attach) == OS_EINVALPARAMS);
    attach.Count = INTERRUPT_BUS_MAX_VECTORS + 1;
    CHECK(DeviceInterruptBusAttach(&attach) == OS_EINVALPARAMS);
    attach.Count = 3;
    attach.Vectors = NULL;
    CHECK(DeviceInterruptBusAttach(&attach) == OS_EINVALPARAMS);
    attach.Vectors = vectors;
    g_failAllocation = 1;
    CHECK(DeviceInterruptBusAttach(&attach) == OS_EOOM);
    g_failAllocation = 0;
    g_failCopyAddress = vectors;
    CHECK(DeviceInterruptBusAttach(&attach) == OS_EINVALPARAMS);
    g_failCopyAddress = NULL;

    // Failure at the last entry must undo the first reference and the claim,
    // including when the middle vector intentionally has no completion.
    vectors[2].Completion = UINT32_MAX;
    CHECK(DeviceInterruptBusAttach(&attach) == OS_ENOENT);
    vectors[2].Completion = foreign;
    CHECK(DeviceInterruptBusAttach(&attach) == OS_EPERMISSIONS);
    vectors[2].Completion = unready;
    CHECK(DeviceInterruptBusAttach(&attach) == OS_EBUSY);
    CHECK(DeviceInterruptBusHandlerRelease(completions[0]) == OS_EOK);
    resources.Handler = __CompletionCallback;
    CHECK(DeviceInterruptBusHandlerCreate(&completions[0]) == OS_EOK);
    CHECK(DeviceInterruptBusHandlerBind(completions[0], &resources) == OS_EOK);
    vectors[0].Completion = completions[0];
    vectors[2].Completion = completions[1];
    g_currentSpace = 2;
    CHECK(ScInterruptRelease(result.Handle) == OS_EOK);
    CHECK(ScInterruptAllocate(&allocation, &result) == OS_EOK);
    attach.Allocation = result.Handle;
    for (i = 0; i < 3; i++) {
        ids[i] = g_groups->Vectors[i].Id;
    }

    // Attach must not change a group which already has a child binding.
    CHECK(ScInterruptBind(result.Handle, &bind) == OS_EOK);
    g_currentSpace = 3;
    CHECK(DeviceInterruptBusAttach(&attach) == OS_EBUSY);
    g_currentSpace = 2;
    CHECK(ScInterruptDisable(result.Handle) == OS_EOK);
    g_currentSpace = 3;
    g_failCopyOut = 1;
    CHECK(DeviceInterruptBusAttach(&attach) == OS_EINVALPARAMS);
    g_failCopyOut = 0;
    CHECK(DeviceInterruptBusHandlerRelease(completions[0]) == OS_EBUSY);
    CHECK(DeviceInterruptBusHandlerRelease(completions[1]) == OS_EBUSY);
    for (i = 0; i < 3; i++) {
        vectors[i].Message = (DeviceInterruptMessage_t) { 123, 456, 789 };
    }
    CHECK(DeviceInterruptBusAttach(&attach) == OS_EOK);
    CHECK(DeviceInterruptBusAttach(&attach) == OS_EOK);
    CHECK(DeviceInterruptBusStatus(result.Handle, 2, 42) == OS_EBUSY);
    vectors[1].Completion = completions[0];
    CHECK(DeviceInterruptBusAttach(&attach) == OS_EBUSY);
    vectors[1].Completion = UUID_INVALID;

    for (cycle = 0; cycle < 2; cycle++) {
        g_currentSpace = 2;
        for (i = 0; i < 3; i++) {
            CHECK(ScInterruptGetMessage(result.Handle, i, &message) == OS_EOK);
            CHECK(memcmp(&message, &vectors[i].Message, sizeof(message)) == 0);
            bind.Index = i;
            CHECK(ScInterruptBind(result.Handle, &bind) == OS_EOK);
        }
        CHECK(ScInterruptEnable(result.Handle) == OS_EOK);
        g_currentSpace = 3;
        CHECK(DeviceInterruptBusAttach(&attach) == OS_EOK);
        CHECK(DeviceInterruptBusStatus(result.Handle, 2, 42) == OS_EOK);
        for (i = 0; i < 3; i++) {
            g_completionChildHandled = cycle;
            g_completionAcks = 0;
            g_completionReads = 0;
            g_otherCompletionCalls = 0;
            g_completionHandlerBefore = g_handlerCalls;
            g_completionParentBefore = g_ackCalls;
            InterruptHandle(NULL, vectors[i].Message.Data);
            CHECK(g_handlerCalls == g_completionHandlerBefore + 1);
            CHECK(g_ackCalls == g_completionParentBefore + 1);
            CHECK(g_completionAcks == (i == 0 ? 1U : 0U));
            CHECK(g_otherCompletionCalls == (i == 2 ? 1U : 0U));
        }
        g_currentSpace = 2;
        CHECK(ScInterruptDisable(result.Handle) == OS_EOK);
    }

    g_currentSpace = 3;
    CHECK(DeviceInterruptBusClose(result.Handle, 2, 42) == OS_EOK);
    CHECK(DeviceInterruptBusClose(result.Handle, 2, 42) == OS_EOK);
    CHECK(DeviceInterruptBusAttach(&attach) == OS_ENOENT);
    CHECK(DeviceInterruptBusHandlerRelease(completions[0]) == OS_EOK);
    CHECK(DeviceInterruptBusHandlerRelease(completions[1]) == OS_EOK);
    CHECK(DeviceInterruptBusHandlerRelease(unready) == OS_EOK);
    g_currentSpace = 4;
    CHECK(DeviceInterruptBusHandlerRelease(foreign) == OS_EOK);
    g_currentSpace = 2;
    CHECK(ScInterruptRelease(result.Handle) == OS_EOK);
    for (i = 0; i < 3; i++) {
        CHECK(InterruptUnregister(ids[i]) == OS_EOK);
    }
    g_identityClone = 0;
    g_messageVectors = 0;
    __CheckEmpty();
    puts("Group attachment: atomic rollback, copied arrays, retries, per-vector completion selection and rebind passed");
}

static SystemInterrupt_t*          g_bindingEntry;
static struct InterruptBusHandler* g_bindingCallback;

// Runs each time the table lock is dropped. No other CPU may see the handler of
// the reservation without its bus callback.
static void
__CheckBoundCallback(void)
{
    if (g_bindingEntry->BindingState == InterruptBindingBound) {
        CHECK(g_bindingEntry->BusHandler == g_bindingCallback);
    }
}

// The bind of a group stores the bus callback together with the handler. A bind
// that fails stores none, and an unbind or a disable clears it.
static void
__TestBindBusHandler(void)
{
    InterruptGroupRequest_t allocation = {
        .ControllerID = g_testMessageDomain, .Minimum = 1, .Optimal = 1, .Kind = InterruptSourceMessage
    };
    InterruptBindRequest_t bind = {
        .Resources.Handler = __CompletionChild, .Resources.HandleResource = UUID_INVALID,
        .Resources.MemoryResources[0] = { .Address = 0x2005, .Length = 128 }
    };
    InterruptResourceTable_t resources = { .Handler = __CompletionCallback };
    struct InterruptBusVector vectors[1] = { 0 };
    struct InterruptBusAttachRequest attach = {
        .Principal = 2, .Device = 42, .Count = 1, .Vectors = vectors
    };
    InterruptGroupResult_t result;
    InterruptDescriptor_t  descriptor = { .Line = (int)g_testIndex };
    SystemInterrupt_t*     entry;
    uuid_t                 completion;
    uuid_t                 plain;

    g_identityClone = 1;
    g_messageVectors = 1;
    attach.ControllerID = g_testMessageDomain;
    resources.IoResources[0] = &g_completionIo;
    g_currentSpace = 3;
    CHECK(DeviceInterruptBusHandlerCreate(&completion) == OS_EOK);
    CHECK(DeviceInterruptBusHandlerBind(completion, &resources) == OS_EOK);
    g_currentSpace = 2;
    CHECK(ScInterruptAllocate(&allocation, &result) == OS_EOK);
    entry = InterruptGet(__FindGroup(result.Handle)->Vectors[0].Id);
    CHECK(entry != NULL);
    g_currentSpace = 3;
    attach.Allocation = result.Handle;
    vectors[0].Completion = completion;
    CHECK(DeviceInterruptBusAttach(&attach) == OS_EOK);
    g_currentSpace = 2;
    CHECK(g_busHandlers != NULL && entry->BusHandler == NULL);

    // Nothing is mapped when the first clone fails. When the second one fails and
    // the first can't be unmapped, the reservation waits for its cleanup.
    g_cloneCalls = 0;
    g_failClone = 1;
    CHECK(ScInterruptBind(result.Handle, &bind) == OS_EUNKNOWN);
    CHECK(entry->BindingState == InterruptBindingUnbound && entry->BusHandler == NULL);
    g_cloneCalls = 0;
    g_failClone = 2;
    g_failUnmap = 1;
    CHECK(ScInterruptBind(result.Handle, &bind) == OS_EUNKNOWN);
    CHECK(entry->BindingState == InterruptBindingCleanupPending && entry->BusHandler == NULL);
    g_failUnmap = 0;
    g_failClone = 0;
    CHECK(ScInterruptDisable(result.Handle) == OS_EOK);
    CHECK(entry->BindingState == InterruptBindingUnbound && entry->BusHandler == NULL);

    g_bindingEntry = entry;
    g_bindingCallback = g_busHandlers;
    g_tableUnlockAction = __CheckBoundCallback;
    CHECK(ScInterruptBind(result.Handle, &bind) == OS_EOK);
    g_tableUnlockAction = NULL;
    CHECK(entry->BindingState == InterruptBindingBound && entry->BusHandler == g_busHandlers);

    // A second bind is refused and leaves the callback of the first one.
    CHECK(ScInterruptBind(result.Handle, &bind) == OS_EBUSY);
    CHECK(InterruptBind(entry->Id, &bind.Resources, NULL) == OS_EBUSY);
    CHECK(entry->BusHandler == g_busHandlers);

    // Unbind and disable clear it, and a new bind stores it again.
    CHECK(InterruptGroupUnbind(InterruptGroupCallerProcess, result.Handle) == OS_EOK);
    CHECK(entry->BusHandler == NULL);
    CHECK(ScInterruptBind(result.Handle, &bind) == OS_EOK && entry->BusHandler == g_busHandlers);
    CHECK(ScInterruptDisable(result.Handle) == OS_EOK && entry->BusHandler == NULL);
    InterruptPut(entry);

    // Without a bus callback the bind stores none.
    CHECK(InterruptReserve(&descriptor, 0, &plain) == OS_EOK);
    CHECK(InterruptBind(plain, &bind.Resources, NULL) == OS_EOK);
    entry = InterruptGet(plain);
    CHECK(entry != NULL && entry->BindingState == InterruptBindingBound && entry->BusHandler == NULL);
    InterruptPut(entry);
    CHECK(InterruptUnregister(plain) == OS_EOK);

    g_currentSpace = 3;
    CHECK(DeviceInterruptBusClose(result.Handle, 2, 42) == OS_EOK);
    CHECK(DeviceInterruptBusHandlerRelease(completion) == OS_EOK);
    g_currentSpace = 2;
    CHECK(ScInterruptRelease(result.Handle) == OS_EOK);
    g_messageVectors = 0;
    g_identityClone = 0;
    __CheckEmpty();
    puts("Bus callbacks: stored with the handler by the bind, none after a failed bind or an unbind passed");
}

// The cleanup after a process runs in the janitor thread, which belongs to no
// process. Process 1 stands in for it, so no owner check can pass by chance.
#define __JANITOR_SPACE 1

// Check that the slot of a message vector was kept (retired) after its group
// went away, that dispatch never reaches a handler there, and remove it. In
// production the slot stays until reboot.
static void
__CheckMessageRetired(
    _In_ uint32_t data)
{
    SystemInterrupt_t* tombstone = atomic_load(&__TableEntry(data)->Descriptor);
    unsigned int       calls = g_handlerCalls;
    uuid_t             current = g_currentSpace;

    CHECK(tombstone != NULL && tombstone->GroupEnabled == &g_retiredGroupEnabled &&
          tombstone->BindingState == InterruptBindingUnbound);
    InterruptHandle(NULL, data);
    CHECK(g_handlerCalls == calls);

    // Only the process that reserved the slot can remove it.
    g_currentSpace = tombstone->Owner;
    CHECK(InterruptUnregister(tombstone->Id) == OS_EOK);
    g_currentSpace = current;
}

// When a process ends, the kernel releases its groups before its pages are
// freed. A handler that runs on another CPU is waited for while its mapping
// still exists, the kernel clones are gone afterwards, the handler is never
// called again, and the message slots stay reserved for late device writes,
// also for a group that was never enabled. Kernel handler groups and the
// groups of other processes stay.
static void
__TestProcessExit(void)
{
    InterruptGroupRequest_t allocation = {
        .Minimum = 1, .Optimal = 1, .Kind = InterruptSourceMessage
    };
    InterruptGroupResult_t enabled;
    InterruptGroupResult_t idle;
    InterruptGroupResult_t kernel;
    InterruptGroupResult_t other;
    InterruptBindRequest_t bind = { .Resources.Handler = __CountHandler };
    DeviceInterruptMessage_t enabledMessage;
    DeviceInterruptMessage_t idleMessage;
    DeviceInterruptMessage_t otherMessage;
    unsigned int calls;
    unsigned int yields;

    g_identityClone = 1;
    g_messageVectors = 4;
    allocation.ControllerID = g_testMessageDomain;

    // Process 2 has a bound and enabled group, a bound group that was never
    // enabled, and a kernel handler group made while it was current.
    g_currentSpace = 2;
    CHECK(ScInterruptAllocate(&allocation, &enabled) == OS_EOK);
    CHECK(ScInterruptGetMessage(enabled.Handle, 0, &enabledMessage) == OS_EOK);
    CHECK(ScInterruptBind(enabled.Handle, &bind) == OS_EOK);
    CHECK(ScInterruptEnable(enabled.Handle) == OS_EOK);
    CHECK(ScInterruptAllocate(&allocation, &idle) == OS_EOK);
    CHECK(ScInterruptGetMessage(idle.Handle, 0, &idleMessage) == OS_EOK);
    CHECK(ScInterruptBind(idle.Handle, &bind) == OS_EOK);
    CHECK(InterruptGroupCreate(&allocation, 1, &kernel) == OS_EOK);

    // Process 4 has an enabled group of its own.
    g_currentSpace = 4;
    CHECK(ScInterruptAllocate(&allocation, &other) == OS_EOK);
    CHECK(ScInterruptGetMessage(other.Handle, 0, &otherMessage) == OS_EOK);
    CHECK(ScInterruptBind(other.Handle, &bind) == OS_EOK);
    CHECK(ScInterruptEnable(other.Handle) == OS_EOK);
    CHECK(g_liveMappings == 3);

    g_currentSpace = 2;
    calls = g_handlerCalls;
    InterruptHandle(NULL, enabledMessage.Data);
    CHECK(g_handlerCalls == calls + 1);

    // A handler of process 2 runs on another CPU when the process ends. The
    // yield fake checks that mappings still exist while the release waits.
    g_currentSpace = __JANITOR_SPACE;
    yields = g_yields;
    InterruptReadEnter();
    g_holdReader = 1;
    __CaptureDiagnostics("InterruptReleaseProcess: process 2: released 2 groups and 0 bus callbacks, "
                         "disabled 0 groups of other processes, 0 failures", OSSYSLOGLEVEL_DEBUG);
    InterruptReleaseProcess(2);
    CHECK(g_matchingDiagnostics == 1 && g_allDiagnostics == 1);
    g_captureDiagnostics = 0;
    CHECK(!g_holdReader && g_yields == yields + 1);
    CHECK(g_liveMappings == 1);

    // Both groups of process 2 are gone and their slots are kept.
    CHECK(ScInterruptDisable(enabled.Handle) == OS_ENOENT);
    CHECK(ScInterruptDisable(idle.Handle) == OS_ENOENT);
    __CheckMessageRetired(enabledMessage.Data);
    __CheckMessageRetired(idleMessage.Data);

    // The kernel handler group and the group of process 4 stay.
    CHECK(ScInterruptDisable(kernel.Handle) == OS_EPERMISSIONS);
    calls = g_handlerCalls;
    InterruptHandle(NULL, otherMessage.Data);
    CHECK(g_handlerCalls == calls + 1);

    // A process that holds nothing leaves no line in the log.
    __CaptureDiagnostics(NULL, OSSYSLOGLEVEL_DEBUG);
    InterruptReleaseProcess(7);
    CHECK(g_allDiagnostics == 0);
    g_captureDiagnostics = 0;

    g_currentSpace = 4;
    CHECK(ScInterruptDisable(other.Handle) == OS_EOK);
    CHECK(ScInterruptRelease(other.Handle) == OS_EOK);
    __CheckMessageRetired(otherMessage.Data);
    CHECK(InterruptGroupRelease(InterruptGroupCallerKernel, kernel.Handle) == OS_EOK);
    g_currentSpace = 2;
    g_identityClone = 0;
    g_messageVectors = 0;
    __CheckEmpty();
    puts("Process exit: groups released before the pages go, handlers waited for, slots kept passed");
}

// When a bus process ends, the groups of live drivers attached to it are
// disabled and lose the bus callbacks, and then the callbacks are released.
// Each driver keeps its group: enable and bind answer OS_EPERMISSIONS, and
// disable and release still work without the bus closing the attachment.
static void
__TestBusProcessExit(void)
{
    InterruptGroupRequest_t allocation = {
        .Minimum = 1, .Optimal = 1, .Kind = InterruptSourceMessage
    };
    InterruptGroupResult_t enabled;
    InterruptGroupResult_t attached;
    InterruptBindRequest_t bind = { .Resources.Handler = __CompletionChild };
    InterruptResourceTable_t resources = { .Handler = __CompletionCallback };
    struct InterruptBusVector vectors[1] = { 0 };
    struct InterruptBusAttachRequest attach = {
        .Principal = 2, .Device = 42, .Count = 1, .Vectors = vectors
    };
    DeviceInterruptMessage_t enabledMessage;
    DeviceInterruptMessage_t attachedMessage;
    SystemInterrupt_t* entry;
    uuid_t completion;
    uuid_t foreign;
    uuid_t id;
    unsigned int calls;
    unsigned int acks;
    unsigned int yields;
    unsigned int disables;

    g_identityClone = 1;
    g_messageVectors = 2;
    allocation.ControllerID = g_testMessageDomain;
    attach.ControllerID = g_testMessageDomain;
    resources.IoResources[0] = &g_completionIo;

    // Bus process 3 has one callback. Driver 2 has an enabled group and
    // driver 4 a group that is only attached, both on that callback. Another
    // bus process, 5, has a callback of its own.
    g_currentSpace = 5;
    CHECK(DeviceInterruptBusHandlerCreate(&foreign) == OS_EOK);
    CHECK(DeviceInterruptBusHandlerBind(foreign, &resources) == OS_EOK);
    g_currentSpace = 3;
    CHECK(DeviceInterruptBusHandlerCreate(&completion) == OS_EOK);
    CHECK(DeviceInterruptBusHandlerBind(completion, &resources) == OS_EOK);
    g_currentSpace = 2;
    CHECK(ScInterruptAllocate(&allocation, &enabled) == OS_EOK);
    CHECK(ScInterruptGetMessage(enabled.Handle, 0, &enabledMessage) == OS_EOK);
    id = g_groups->Vectors[0].Id;
    g_currentSpace = 4;
    CHECK(ScInterruptAllocate(&allocation, &attached) == OS_EOK);
    CHECK(ScInterruptGetMessage(attached.Handle, 0, &attachedMessage) == OS_EOK);
    g_currentSpace = 3;
    vectors[0].Completion = completion;
    attach.Allocation = enabled.Handle;
    CHECK(DeviceInterruptBusAttach(&attach) == OS_EOK);
    attach.Allocation = attached.Handle;
    attach.Principal = 4;
    CHECK(DeviceInterruptBusAttach(&attach) == OS_EOK);
    g_currentSpace = 2;
    CHECK(ScInterruptBind(enabled.Handle, &bind) == OS_EOK);
    CHECK(ScInterruptEnable(enabled.Handle) == OS_EOK);
    g_completionChildHandled = 1;
    g_completionAcks = g_completionReads = 0;
    g_completionHandlerBefore = g_handlerCalls;
    g_completionParentBefore = g_ackCalls;
    InterruptHandle(NULL, enabledMessage.Data);
    CHECK(g_completionAcks == 1);
    CHECK(g_liveMappings == 3 && g_liveIo == 2);

    // The bus process ends while driver 2's handler runs on another CPU.
    g_currentSpace = __JANITOR_SPACE;
    disables = g_disableCalls;
    yields = g_yields;
    InterruptReadEnter();
    g_holdReader = 1;
    __CaptureDiagnostics("InterruptReleaseProcess: process 3: released 0 groups and 1 bus callbacks, "
                         "disabled 2 groups of other processes, 0 failures", OSSYSLOGLEVEL_DEBUG);
    InterruptReleaseProcess(3);
    CHECK(g_matchingDiagnostics == 1 && g_allDiagnostics == 1);
    g_captureDiagnostics = 0;
    CHECK(!g_holdReader && g_yields == yields + 1);

    // Both references are dropped and the callback is gone with its mapping
    // and its I/O. Driver 2's handler mapping and the callback of bus 5 stay.
    CHECK(g_busHandlers != NULL && g_busHandlers->Handle == foreign && g_busHandlers->Next == NULL);
    CHECK(g_liveMappings == 2 && g_liveIo == 1);

    // Driver 2's vector is stopped at the controller and no longer points at
    // the callback. Its handler stays bound, and neither runs again.
    CHECK(g_disableCalls == disables + 1);
    entry = InterruptGet(id);
    CHECK(entry != NULL && entry->BindingState == InterruptBindingBound &&
          entry->BusHandler == NULL && !atomic_load(&entry->Enabled));
    InterruptPut(entry);
    calls = g_handlerCalls;
    acks = g_completionAcks;
    InterruptHandle(NULL, enabledMessage.Data);
    CHECK(g_handlerCalls == calls && g_completionAcks == acks);

    // The drivers live on. Enable and bind are refused, so nothing can run
    // without the bus. Disable and release need no close from the bus.
    g_currentSpace = 2;
    CHECK(ScInterruptEnable(enabled.Handle) == OS_EPERMISSIONS);
    CHECK(ScInterruptBind(enabled.Handle, &bind) == OS_EPERMISSIONS);
    InterruptHandle(NULL, enabledMessage.Data);
    CHECK(g_handlerCalls == calls);
    CHECK(ScInterruptDisable(enabled.Handle) == OS_EOK);
    CHECK(g_liveMappings == 1);
    CHECK(ScInterruptRelease(enabled.Handle) == OS_EOK);
    __CheckMessageRetired(enabledMessage.Data);
    g_currentSpace = 4;
    CHECK(ScInterruptEnable(attached.Handle) == OS_EPERMISSIONS);
    CHECK(ScInterruptRelease(attached.Handle) == OS_EOK);
    g_currentSpace = 5;
    CHECK(DeviceInterruptBusHandlerRelease(foreign) == OS_EOK);
    g_currentSpace = 2;
    g_identityClone = 0;
    g_messageVectors = 0;
    __CheckEmpty();
    puts("Bus process exit: attached groups disabled and closed, callbacks detached and released passed");
}

// Updating marks one group or callback operation of another thread. The
// cleanup waits for it (ArchThreadYield) and then does its work, so nothing
// is skipped and nothing waits forever.
static struct __InterruptGroup*    g_updatingGroup;
static struct InterruptBusHandler* g_updatingCallback;

static void
__FinishCallbackUpdate(void)
{
    g_updatingCallback->Updating = 0;
}

static void
__FinishGroupUpdate(void)
{
    g_updatingGroup->Updating = 0;
    if (g_updatingCallback != NULL) {
        g_yieldAction = __FinishCallbackUpdate;
    }
}

static void
__TestProcessExitWaits(void)
{
    InterruptGroupRequest_t allocation = {
        .Minimum = 1, .Optimal = 1, .Kind = InterruptSourceMessage
    };
    InterruptGroupResult_t driver;
    InterruptGroupResult_t attached;
    InterruptResourceTable_t resources = { .Handler = __CompletionCallback };
    struct InterruptBusVector vectors[1] = { 0 };
    struct InterruptBusAttachRequest attach = {
        .Principal = 4, .Device = 42, .Count = 1, .Vectors = vectors
    };
    DeviceInterruptMessage_t message;
    uuid_t completion;

    g_identityClone = 1;
    g_messageVectors = 2;
    allocation.ControllerID = g_testMessageDomain;
    attach.ControllerID = g_testMessageDomain;
    resources.IoResources[0] = &g_completionIo;

    // The bus of driver 2 is changing its group when the driver ends.
    g_currentSpace = 2;
    CHECK(ScInterruptAllocate(&allocation, &driver) == OS_EOK);
    CHECK(ScInterruptGetMessage(driver.Handle, 0, &message) == OS_EOK);
    g_updatingGroup = g_groups;
    g_updatingGroup->Updating = 1;
    g_yieldAction = __FinishGroupUpdate;
    g_updateYields = 0;
    g_currentSpace = __JANITOR_SPACE;
    InterruptReleaseProcess(2);
    CHECK(g_updateYields == 1 && g_yieldAction == NULL && g_groups == NULL);
    __CheckMessageRetired(message.Data);

    // Bus 3 ends while driver 4 changes its attached group, and while the
    // callback is still marked by a call that is finishing.
    g_currentSpace = 3;
    CHECK(DeviceInterruptBusHandlerCreate(&completion) == OS_EOK);
    CHECK(DeviceInterruptBusHandlerBind(completion, &resources) == OS_EOK);
    g_currentSpace = 4;
    CHECK(ScInterruptAllocate(&allocation, &attached) == OS_EOK);
    CHECK(ScInterruptGetMessage(attached.Handle, 0, &message) == OS_EOK);
    g_currentSpace = 3;
    vectors[0].Completion = completion;
    attach.Allocation = attached.Handle;
    CHECK(DeviceInterruptBusAttach(&attach) == OS_EOK);
    g_updatingGroup = g_groups;
    g_updatingGroup->Updating = 1;
    g_updatingCallback = g_busHandlers;
    g_updatingCallback->Updating = 1;
    g_yieldAction = __FinishGroupUpdate;
    g_updateYields = 0;
    g_currentSpace = __JANITOR_SPACE;
    InterruptReleaseProcess(3);
    CHECK(g_updateYields == 2 && g_yieldAction == NULL);
    CHECK(g_busHandlers == NULL && g_groups->Bus.State == __InterruptBusLeaseClosed &&
          g_groups->Vectors[0].BusHandler == NULL);
    g_updatingGroup = NULL;
    g_updatingCallback = NULL;

    g_currentSpace = 4;
    CHECK(ScInterruptRelease(attached.Handle) == OS_EOK);
    g_currentSpace = 2;
    g_identityClone = 0;
    g_messageVectors = 0;
    __CheckEmpty();
    puts("Process exit: groups and callbacks that another thread is changing are waited for passed");
}

// Bus 3 makes a callback, and driver 4's group is attached to it, bound and
// enabled.
static void
__AttachEndedBusGroup(
    _In_  InterruptResourceTable_t*         resources,
    _In_  struct InterruptBusAttachRequest* attach,
    _In_  InterruptBindRequest_t*           bind,
    _Out_ uuid_t*                           completion,
    _Out_ InterruptGroupResult_t*           attached,
    _Out_ DeviceInterruptMessage_t*         message)
{
    g_currentSpace = 3;
    CHECK(DeviceInterruptBusHandlerCreate(completion) == OS_EOK);
    CHECK(DeviceInterruptBusHandlerBind(*completion, resources) == OS_EOK);
    g_currentSpace = 4;
    CHECK(ScInterruptAllocate(&(InterruptGroupRequest_t) {
        .ControllerID = g_testMessageDomain, .Minimum = 1, .Optimal = 1, .Kind = InterruptSourceMessage
    }, attached) == OS_EOK);
    CHECK(ScInterruptGetMessage(attached->Handle, 0, message) == OS_EOK);
    g_currentSpace = 3;
    attach->Vectors[0].Completion = *completion;
    attach->Allocation = attached->Handle;
    CHECK(DeviceInterruptBusAttach(attach) == OS_EOK);
    g_currentSpace = 4;
    CHECK(ScInterruptBind(attached->Handle, bind) == OS_EOK);
    CHECK(ScInterruptEnable(attached->Handle) == OS_EOK);
}

// A failed cleanup step leaves the handlers disabled, is logged once with the
// handle and status, and the cleanup goes on with the rest. The tests run the
// cleanup a second time only to remove what the failure left behind.
static void
__TestProcessExitFailures(void)
{
    InterruptGroupRequest_t allocation = {
        .Minimum = 1, .Optimal = 1, .Kind = InterruptSourceMessage
    };
    InterruptGroupResult_t driver;
    InterruptGroupResult_t attached;
    InterruptBindRequest_t bind = { .Resources.Handler = __CompletionChild };
    InterruptResourceTable_t resources = { .Handler = __CompletionCallback };
    struct InterruptBusVector vectors[1] = { 0 };
    struct InterruptBusAttachRequest attach = {
        .Principal = 4, .Device = 42, .Count = 1, .Vectors = vectors
    };
    DeviceInterruptMessage_t driverMessage;
    DeviceInterruptMessage_t attachedMessage;
    SystemInterrupt_t* entry;
    uuid_t completion;
    unsigned int calls;
    unsigned int acks;
    char expected[160];

    g_identityClone = 1;
    g_messageVectors = 2;
    allocation.ControllerID = g_testMessageDomain;
    attach.ControllerID = g_testMessageDomain;
    resources.IoResources[0] = &g_completionIo;

    // The unmap of driver 2's handler fails. Its group stays, disabled.
    g_currentSpace = 2;
    CHECK(ScInterruptAllocate(&allocation, &driver) == OS_EOK);
    CHECK(ScInterruptGetMessage(driver.Handle, 0, &driverMessage) == OS_EOK);
    CHECK(ScInterruptBind(driver.Handle, &bind) == OS_EOK);
    CHECK(ScInterruptEnable(driver.Handle) == OS_EOK);
    g_currentSpace = __JANITOR_SPACE;
    g_failUnmap = 1;
    snprintf(expected, sizeof(expected), "InterruptReleaseProcess: releasing group %u of process 2 failed: %u",
             driver.Handle, OS_EUNKNOWN);
    __CaptureDiagnostics(expected, OSSYSLOGLEVEL_ERROR);
    InterruptReleaseProcess(2);
    CHECK(g_matchingDiagnostics == 1);
    g_captureDiagnostics = 0;
    g_failUnmap = 0;
    CHECK(g_groups != NULL && g_groups->Handle == driver.Handle && !atomic_load(&g_groups->Enabled));
    calls = g_handlerCalls;
    InterruptHandle(NULL, driverMessage.Data);
    CHECK(g_handlerCalls == calls);
    InterruptReleaseProcess(2);
    CHECK(g_groups == NULL && g_liveMappings == 0);
    __CheckMessageRetired(driverMessage.Data);

    // The controller refuses to stop driver 4's vector when bus 3 ends. The
    // group flag is closed and the vector no longer points at the callback,
    // so the group drops its reference and the callback is freed at once.
    // The error is logged once and counted. Nothing runs, and enable stays
    // refused. Driver 4's own disable stops the controller later.
    __AttachEndedBusGroup(&resources, &attach, &bind, &completion, &attached, &attachedMessage);
    CHECK(g_busHandlers != NULL && g_busHandlers->References == 1);
    g_currentSpace = __JANITOR_SPACE;
    g_failConfigure = 1;
    snprintf(expected, sizeof(expected), "InterruptReleaseProcess: detaching ended bus 3 from group %u failed: %u",
             attached.Handle, OS_EUNKNOWN);
    __CaptureDiagnostics(expected, OSSYSLOGLEVEL_ERROR);
    InterruptReleaseProcess(3);
    CHECK(g_matchingDiagnostics == 1);
    g_captureDiagnostics = 0;
    g_failConfigure = 0;
    CHECK(g_busHandlers == NULL && g_liveIo == 0 && g_liveMappings == 1);
    CHECK(g_groups->Bus.State == __InterruptBusLeaseClosed && g_groups->Vectors[0].BusHandler == NULL);
    calls = g_handlerCalls;
    acks = g_completionAcks;
    InterruptHandle(NULL, attachedMessage.Data);
    CHECK(g_handlerCalls == calls && g_completionAcks == acks);
    g_currentSpace = 4;
    CHECK(ScInterruptEnable(attached.Handle) == OS_EPERMISSIONS);
    CHECK(ScInterruptDisable(attached.Handle) == OS_EOK);
    CHECK(ScInterruptRelease(attached.Handle) == OS_EOK);
    __CheckMessageRetired(attachedMessage.Data);

    // Driver 4's vector is being changed, so the detach changes nothing. The
    // group keeps its reference, and the callback record stays without
    // mappings until the driver releases the group.
    __AttachEndedBusGroup(&resources, &attach, &bind, &completion, &attached, &attachedMessage);
    entry = InterruptGet(g_groups->Vectors[0].Id);
    CHECK(entry != NULL);
    entry->Updating = 1;
    g_currentSpace = __JANITOR_SPACE;
    snprintf(expected, sizeof(expected), "InterruptBusHandlerReleaseProcess: callback %u of process 3 is still used",
             completion);
    __CaptureDiagnostics(expected, OSSYSLOGLEVEL_ERROR);
    InterruptReleaseProcess(3);
    CHECK(g_matchingDiagnostics == 1);
    g_captureDiagnostics = 0;
    entry->Updating = 0;
    InterruptPut(entry);
    CHECK(g_busHandlers != NULL && g_busHandlers->References == 1 && g_busHandlers->Resources.Handler == NULL);
    CHECK(g_liveIo == 0 && g_liveMappings == 1 && g_groups->Bus.State == __InterruptBusLeaseClosed);
    calls = g_handlerCalls;
    acks = g_completionAcks;
    InterruptHandle(NULL, attachedMessage.Data);
    CHECK(g_handlerCalls == calls && g_completionAcks == acks);
    g_currentSpace = 4;
    CHECK(ScInterruptEnable(attached.Handle) == OS_EPERMISSIONS);
    CHECK(ScInterruptDisable(attached.Handle) == OS_EOK);
    CHECK(ScInterruptRelease(attached.Handle) == OS_EOK);
    __CheckMessageRetired(attachedMessage.Data);
    CHECK(g_busHandlers != NULL && g_busHandlers->References == 0);
    g_currentSpace = __JANITOR_SPACE;
    InterruptReleaseProcess(3);
    CHECK(g_busHandlers == NULL);

    // The unmap of bus 3's callback fails. Its record and mapping stay.
    g_currentSpace = 3;
    CHECK(DeviceInterruptBusHandlerCreate(&completion) == OS_EOK);
    CHECK(DeviceInterruptBusHandlerBind(completion, &resources) == OS_EOK);
    g_currentSpace = __JANITOR_SPACE;
    g_failUnmap = 1;
    snprintf(expected, sizeof(expected), "InterruptBusHandlerReleaseProcess: releasing callback %u of process 3 failed: %u",
             completion, OS_EUNKNOWN);
    __CaptureDiagnostics(expected, OSSYSLOGLEVEL_ERROR);
    InterruptReleaseProcess(3);
    CHECK(g_matchingDiagnostics == 1);
    g_captureDiagnostics = 0;
    g_failUnmap = 0;
    CHECK(g_busHandlers != NULL && g_liveMappings == 1);
    InterruptReleaseProcess(3);
    CHECK(g_busHandlers == NULL);

    g_currentSpace = 2;
    g_identityClone = 0;
    g_messageVectors = 0;
    __CheckEmpty();
    puts("Process exit failures: handlers stay disabled, one log line per failure, the rest is cleaned up passed");
}
