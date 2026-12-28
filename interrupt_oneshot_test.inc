// The one-shot interrupt line (docs/interrupt-oneshot-design.md, stage 1):
// the reservation rules, the dispatch, the driver's acknowledge through
// ArchIrqStateEnable (row 19), the end of a hold on every way out of a
// reservation, the kernel's default handler and DeviceInterruptAcknowledge.
//
// The test line is g_testResolveIndex. g_lineOpen models the one bit that
// SetEnabled, Mask and Unmask of its controller change for it: the enable bit of
// a GIC SPI, or the mask bit of an I/O APIC redirection entry. The test runs
// on one thread. A dispatch that runs on another CPU is modelled by setting
// the hold state to Running, and MemorySpaceSyncProcessPending, which the
// kernel calls while it waits for that dispatch, finishes it.
//
// __TestActiveLineEnable also covers ordinary lines and message groups: the
// order in which InterruptGroupSetEnabled turns a group on.

static unsigned int g_lineMasks;
static unsigned int g_lineUnmasks;
static oserr_t      g_oneShotCheck = OS_EOK;
static unsigned int g_oneShotChecks;
static void       (*g_syncAction)(void);
static unsigned int g_syncCalls;
static uint32_t     g_syncHoldState;

static irqstatus_t  g_oneShotAnswer = IRQSTATUS_HANDLED;
static irqstatus_t  g_sharerAnswer = IRQSTATUS_NOT_HANDLED;
static unsigned int g_oneShotCalls;
static unsigned int g_sharerCalls;

static oserr_t
__TestLineCheckOneShot(
    _In_ void*                                context,
    _In_ const InterruptControllerResource_t* resource)
{
    __CheckLineCall(context, resource);
    g_oneShotChecks++;
    return g_oneShotCheck;
}

static void
__TestLineMask(
    _In_ void*                                context,
    _In_ const InterruptControllerResource_t* resource)
{
    __CheckLineCall(context, resource);

    // Dispatch masks only once it has the hold as Running.
    CHECK(resource->TableIndex == g_testResolveIndex);
    CHECK(LOWORD(atomic_load(&__TableEntry(g_testResolveIndex)->HoldState)) == __HoldRunning);
    g_lineMasks++;
    g_lineOpen = 0;
}

static void
__TestLineUnmask(
    _In_ void*                                context,
    _In_ const InterruptControllerResource_t* resource)
{
    __CheckLineCall(context, resource);

    // A line is only unmasked after a mask, and never while the slot is held:
    // a hold ends with the slot idle first, so a delivery that comes at once
    // finds it idle.
    CHECK(resource->TableIndex == g_testResolveIndex);
    CHECK(!g_lineOpen);
    CHECK(LOWORD(atomic_load(&__TableEntry(g_testResolveIndex)->HoldState)) != __HoldHeld);
    g_lineUnmasks++;
    g_lineOpen = 1;
}

void
MemorySpaceSyncProcessPending(void)
{
    void (*action)(void) = g_syncAction;

    // Only the wait for a dispatch on another CPU comes here, and only when a
    // case set up that dispatch. The bound keeps a broken wait from hanging.
    CHECK(action != NULL);
    CHECK(++g_syncCalls < 16);
    g_syncAction = NULL;
    action();
}

// The other CPU finishes its dispatch: step 4 records g_syncHoldState.
static void
__FinishOtherDispatch(void)
{
    atomic_store(&__TableEntry(g_testResolveIndex)->HoldState, g_syncHoldState);
}

// Puts the slot into the state of a dispatch on another CPU that has masked
// the line and runs its handlers. It ends with finalState when the waiting
// call yields to it.
static void
__StartOtherDispatch(
    _In_ uint32_t finalState)
{
    atomic_store(&__TableEntry(g_testResolveIndex)->HoldState, __HOLD_RUNNING);
    g_lineOpen = 0;
    g_syncHoldState = finalState;
    g_syncAction = __FinishOtherDispatch;
    g_syncCalls = 0;
}

static irqstatus_t
__OneShotHandler(
    _In_ InterruptFunctionTable_t* table,
    _In_ void*                     context)
{
    (void)table;
    (void)context;
    // The line is masked before the fast handlers run (O2).
    CHECK(!g_lineOpen);
    g_oneShotCalls++;
    return g_oneShotAnswer;
}

static irqstatus_t
__SharerHandler(
    _In_ InterruptFunctionTable_t* table,
    _In_ void*                     context)
{
    (void)table;
    (void)context;
    CHECK(!g_lineOpen);
    g_sharerCalls++;
    return g_sharerAnswer;
}

static uint32_t
__HoldState(void)
{
    return atomic_load(&__TableEntry(g_testResolveIndex)->HoldState);
}

// A slot with EnabledCount 0 is idle, and no slot rests in Running.
static void
__CheckHoldInvariant(void)
{
    InterruptTableEntry_t* slot = __TableEntry(g_testResolveIndex);

    CHECK(LOWORD(atomic_load(&slot->HoldState)) != __HoldRunning);
    if (slot->EnabledCount == 0) {
        CHECK(atomic_load(&slot->HoldState) == __HOLD_IDLE);
    }
}

static uuid_t
__GroupVector(
    _In_ uuid_t handle)
{
    struct __InterruptGroup* group = __FindGroup(handle);

    CHECK(group != NULL && group->Count == 1);
    return group->Vectors[0].Id;
}

static void
__Deliver(void)
{
    InterruptHandle(NULL, g_testResolveIndex);
    __CheckHoldInvariant();
}

// Allocates, binds and enables a one-shot line group of the current process.
static uuid_t
__EnableOneShotGroup(
    _In_ unsigned int       flags,
    _In_ InterruptHandler_t handler)
{
    InterruptGroupRequest_t request = {
        .Line = { (int)g_testIndex, INTERRUPT_NONE, INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_TRIGGERMODE },
        .Flags = flags, .Minimum = 1, .Optimal = 1, .Kind = InterruptSourceLine
    };
    InterruptBindRequest_t bind = { .Index = 0, .Resources.Handler = handler,
                                    .Resources.HandleResource = UUID_INVALID };
    InterruptGroupResult_t result;

    CHECK(ScInterruptAllocate(&request, &result) == OS_EOK);
    CHECK(ScInterruptBind(result.Handle, &bind) == OS_EOK);
    CHECK(ScInterruptEnable(result.Handle) == OS_EOK);
    return result.Handle;
}

// Reservation rules: the arch check, the refused kinds, the agreement of all
// users of a slot (O5) and the three request checks of the flag (K1).
static void
__TestOneShotReservation(void)
{
    InterruptDescriptor_t          descriptor = { .Line = (int)g_testIndex };
    InterruptGroupRequest_t        request = {
        .Line = { (int)g_testIndex, INTERRUPT_NONE, INTERRUPT_ACPICONFORM_PRESENT },
        .Flags = INTERRUPT_ONESHOT, .Minimum = 1, .Optimal = 1, .Kind = InterruptSourceLine
    };
    InterruptGroupResult_t         result;
    SystemInterruptController_t    cascade = {
        .Type = SystemInterruptControllerLine, .Line.Operations = g_testCascadeOperations
    };
    InterruptControllerResource_t  cascadeLine = { .Controller = &cascade, .TableIndex = g_testIndex };
    InterruptMessage_t             message;
    uuid_t                         first;
    uuid_t                         second;
    unsigned int                   checks;

    // The architecture refuses an edge line or a private line. Nothing stays.
    g_oneShotCheck = OS_ENOTSUPPORTED;
    CHECK(InterruptReserve(&descriptor, INTERRUPT_ONESHOT, &first) == OS_ENOTSUPPORTED);
    CHECK(first == UUID_INVALID);
    __CheckEmpty();
    g_oneShotCheck = OS_EOK;

    // Kernel handlers, software interrupts, messages and the lines of a
    // controller without one-shot operations are refused by the shared code.
    checks = g_oneShotChecks;
    CHECK(InterruptReserve(&descriptor, INTERRUPT_ONESHOT | INTERRUPT_KERNEL, &first) == OS_ENOTSUPPORTED);
    CHECK(InterruptReserve(&descriptor, INTERRUPT_ONESHOT | INTERRUPT_SOFT, &first) == OS_ENOTSUPPORTED);
    g_messageVectors = 2;
    CHECK(__ReserveTestMessage(g_testMessageDomain, 0, INTERRUPT_ONESHOT, &first, &message) == OS_ENOTSUPPORTED);
    g_messageVectors = 0;
    CHECK(InterruptCheckOneShotLine(&cascadeLine, INTERRUPT_ONESHOT) == OS_ENOTSUPPORTED);
    CHECK(g_oneShotChecks == checks);
    __CheckEmpty();

    // All users of a slot agree on one-shot, in both orders.
    CHECK(InterruptReserve(&descriptor, INTERRUPT_ONESHOT, &first) == OS_EOK);
    CHECK(g_oneShotChecks == checks + 1);
    CHECK(atomic_load(&__TableEntry(g_testIndex)->OneShot) == 1);
    CHECK(InterruptReserve(&descriptor, 0, &second) == OS_EBUSY);
    CHECK(InterruptReserve(&descriptor, INTERRUPT_ONESHOT, &second) == OS_EOK);
    CHECK(InterruptUnregister(second) == OS_EOK);
    CHECK(InterruptUnregister(first) == OS_EOK);
    __CheckEmpty();
    CHECK(InterruptReserve(&descriptor, 0, &first) == OS_EOK);
    CHECK(InterruptReserve(&descriptor, INTERRUPT_ONESHOT, &second) == OS_EBUSY);
    CHECK(InterruptUnregister(first) == OS_EOK);
    __CheckEmpty();

    // The group request and the system call accept the flag for a line and
    // refuse it for messages.
    CHECK(ScInterruptAllocate(&request, &result) == OS_EOK);
    CHECK(__FindGroup(result.Handle)->OneShot == 1);
    CHECK(ScInterruptRelease(result.Handle) == OS_EOK);
    request.Kind = InterruptSourceMessage;
    request.Line = (DeviceInterruptLine_t) { 0 };
    request.ControllerID = g_testMessageDomain;
    g_messageVectors = 2;
    CHECK(ScInterruptAllocate(&request, &result) == OS_EINVALPARAMS);
    CHECK(InterruptGroupCreate(&request, 0, &result) == OS_EINVALPARAMS);
    g_messageVectors = 0;
    request.Flags = 0x20;
    CHECK(ScInterruptAllocate(&request, &result) == OS_EINVALPARAMS);
    __CheckEmpty();
    puts("One-shot lines: arch check, refused kinds, agreement of all users and request checks passed");
}

// One delivery, a delivery nobody handled, a delivery while held and the
// acknowledge through ArchIrqStateEnable (O2, O4, O13).
static void
__TestOneShotDispatch(void)
{
    InterruptDescriptor_t  descriptor = { .Line = (int)g_testIndex };
    uuid_t                 handle;
    uuid_t                 vector;
    uuid_t                 plain;
    unsigned int           enables;

    g_identityClone = 1;
    handle = __EnableOneShotGroup(INTERRUPT_ONESHOT, __OneShotHandler);
    vector = __GroupVector(handle);
    CHECK(g_lineOpen && g_lineMasks == 0 && g_lineUnmasks == 0);

    // Handled: masked before the handler, held, no unmask before the acknowledge.
    g_oneShotAnswer = IRQSTATUS_HANDLED;
    __Deliver();
    CHECK(g_oneShotCalls == 1 && g_lineMasks == 1 && g_lineUnmasks == 0 && !g_lineOpen);
    CHECK(__HoldState() == __HOLD_STATE(__HoldHeld, vector));

    // A delivery that was in flight before the mask runs no handler.
    __Deliver();
    CHECK(g_oneShotCalls == 1 && g_lineMasks == 1 && !g_lineOpen);

    // The acknowledge unmasks once and makes the slot idle. A second one and
    // an acknowledge with nothing held answer OS_EOK and change nothing.
    CHECK(ScInterruptEnable(handle) == OS_EOK);
    CHECK(g_lineUnmasks == 1 && g_lineOpen && __HoldState() == __HOLD_IDLE);
    CHECK(ScInterruptEnable(handle) == OS_EOK);
    CHECK(g_lineUnmasks == 1 && g_lineOpen);

    // Not handled: mask and unmask in the same delivery, and idle again.
    g_oneShotAnswer = IRQSTATUS_NOT_HANDLED;
    __Deliver();
    CHECK(g_oneShotCalls == 2 && g_lineMasks == 2 && g_lineUnmasks == 2 && g_lineOpen);
    CHECK(__HoldState() == __HOLD_IDLE);
    g_oneShotAnswer = IRQSTATUS_HANDLED;

    // The acknowledge does not take the mutex of the group: it does not wait for
    // deviced's status call or another operation on the group.
    __Deliver();
    CHECK(!g_lineOpen);
    __HoldGroup(__FindGroup(handle));
    CHECK(ScInterruptEnable(handle) == OS_EOK);
    __LetGroupGo(__FindGroup(handle));
    CHECK(g_lineOpen && g_lineUnmasks == 3 && __HoldState() == __HOLD_IDLE);

    // The acknowledge from another CPU while the dispatch still runs waits for
    // it, and then ends the hold that the dispatch recorded.
    __StartOtherDispatch(__HOLD_STATE(__HoldHeld, vector));
    CHECK(ScInterruptEnable(handle) == OS_EOK);
    CHECK(g_syncCalls == 1 && g_lineOpen && g_lineUnmasks == 4 && __HoldState() == __HOLD_IDLE);

    // Another process can't acknowledge the line, also while another thread holds
    // the group. The group refuses it, so InterruptEndHold is not asked. It would
    // answer OS_ENOENT.
    __Deliver();
    g_currentSpace = 3;
    CHECK(ScInterruptEnable(handle) == OS_EPERMISSIONS);
    __HoldGroup(__FindGroup(handle));
    CHECK(ScInterruptEnable(handle) == OS_EPERMISSIONS);
    __LetGroupGo(__FindGroup(handle));
    CHECK(InterruptEndHold(vector) == OS_ENOENT);
    g_currentSpace = 2;
    CHECK(!g_lineOpen && g_lineUnmasks == 4 && __HoldState() == __HOLD_STATE(__HoldHeld, vector));
    CHECK(ScInterruptEnable(handle) == OS_EOK && g_lineOpen);

    // An enable of a disabled one-shot group keeps its old meaning. A
    // delivery that was on its way when the line was switched off runs no
    // handler and leaves the line off.
    CHECK(InterruptGroupSetEnabled(InterruptGroupCallerKernel, handle, 0) == OS_EOK);
    CHECK(!g_lineOpen && __HoldState() == __HOLD_IDLE);
    enables = g_oneShotCalls;
    __Deliver();
    CHECK(g_oneShotCalls == enables && !g_lineOpen && __HoldState() == __HOLD_IDLE);
    enables = g_enableCalls;
    CHECK(ScInterruptEnable(handle) == OS_EOK);
    CHECK(g_enableCalls == enables + 1 && g_lineOpen && atomic_load(&__FindGroup(handle)->Enabled));
    CHECK(ScInterruptRelease(handle) == OS_EOK);
    CHECK(!g_lineOpen);
    __CheckEmpty();

    // An enable of an enabled group that is not one-shot keeps its old
    // meaning too, and waits for another operation. Its line is never masked.
    handle = __EnableOneShotGroup(0, __CountHandler);
    enables = g_enableCalls;
    CHECK(ScInterruptEnable(handle) == OS_EOK && g_enableCalls == enables);
    __HoldGroupUntilWait(__FindGroup(handle));
    CHECK(ScInterruptEnable(handle) == OS_EOK && g_enableCalls == enables && g_mutexWaitAction == NULL);
    enables = g_lineMasks;
    __Deliver();
    CHECK(g_lineMasks == enables && g_lineOpen);
    CHECK(ScInterruptRelease(handle) == OS_EOK);
    __CheckEmpty();

    // An acknowledge that races a release finds no reservation and answers
    // OS_EOK. The release ended the hold.
    handle = __EnableOneShotGroup(INTERRUPT_ONESHOT, __OneShotHandler);
    vector = __GroupVector(handle);
    __Deliver();
    CHECK(!g_lineOpen);
    CHECK(ScInterruptRelease(handle) == OS_EOK);
    enables = g_lineUnmasks;
    CHECK(InterruptEndHold(vector) == OS_EOK);
    CHECK(g_lineUnmasks == enables && !g_lineOpen);
    __CheckEmpty();

    // A kernel line is never one-shot, and InterruptEndHold refuses it.
    CHECK(InterruptReserve(&descriptor, INTERRUPT_KERNEL, &plain) == OS_EOK);
    CHECK(InterruptEndHold(plain) == OS_ENOENT);
    CHECK(InterruptUnregister(plain) == OS_EOK);
    __CheckEmpty();
    g_identityClone = 0;
    puts("One-shot lines: mask before the handlers, hold, acknowledge without the group's mutex, "
         "wait for a running dispatch, old enable and release race passed");
}

// Every way out of a reservation ends its hold (K4): disable, release, reap
// after the process ended and the bus detach. The last enabled entry leaves
// the line off without an unmask. With a sharer the line is unmasked once.
static void
__TestOneShotEndOfHold(void)
{
    uuid_t       holder;
    uuid_t       sharer;
    uuid_t       vector;
    unsigned int unmasks;
    int          detached;
    enum {
        __WayDisable,
        __WayRelease,
        __WayReap,
        __WayDetach,
        __WayCount
    } way;

    g_identityClone = 1;
    for (way = __WayDisable; way < __WayCount; way++) {
        for (int withSharer = 0; withSharer < 2; withSharer++) {
            sharer = UUID_INVALID;
            if (withSharer) {
                g_currentSpace = 3;
                g_sharerAnswer = IRQSTATUS_NOT_HANDLED;
                sharer = __EnableOneShotGroup(INTERRUPT_ONESHOT, __SharerHandler);
                g_currentSpace = 2;
            }
            holder = __EnableOneShotGroup(INTERRUPT_ONESHOT, __OneShotHandler);
            vector = __GroupVector(holder);
            g_oneShotAnswer = IRQSTATUS_HANDLED;
            __Deliver();
            CHECK(__HoldState() == __HOLD_STATE(__HoldHeld, vector) && !g_lineOpen);
            unmasks = g_lineUnmasks;
            if (withSharer) {
                // The sharer's acknowledge does not end the holder's hold.
                g_currentSpace = 3;
                CHECK(ScInterruptEnable(sharer) == OS_EOK);
                g_currentSpace = 2;
                CHECK(__HoldState() == __HOLD_STATE(__HoldHeld, vector) && !g_lineOpen);
                CHECK(g_lineUnmasks == unmasks);
            }

            if (way == __WayDisable) {
                CHECK(ScInterruptDisable(holder) == OS_EOK);
            } else if (way == __WayRelease) {
                CHECK(ScInterruptRelease(holder) == OS_EOK);
            } else if (way == __WayReap) {
                InterruptReleaseProcess(2);
                CHECK(__FindGroup(holder) == NULL);
            } else {
                CHECK(InterruptDetachBusHandler(vector, &detached) == OS_EOK && detached == 1);
            }
            __CheckHoldInvariant();
            CHECK(__HoldState() == __HOLD_IDLE);
            if (withSharer) {
                CHECK(g_lineUnmasks == unmasks + 1 && g_lineOpen);
                // The sharer is served again.
                __Deliver();
                CHECK(g_sharerCalls != 0 && g_lineOpen);
            } else {
                CHECK(g_lineUnmasks == unmasks && !g_lineOpen);
                CHECK(__TableEntry(g_testIndex)->EnabledCount == 0);
            }

            if (way == __WayDisable || way == __WayDetach) {
                CHECK(ScInterruptRelease(holder) == OS_EOK);
            }
            if (withSharer) {
                g_currentSpace = 3;
                CHECK(ScInterruptRelease(sharer) == OS_EOK);
                g_currentSpace = 2;
            }
            __CheckEmpty();
        }
    }

    // A disable that starts while the dispatch runs on another CPU waits for
    // it, and then ends the hold that the dispatch recorded.
    holder = __EnableOneShotGroup(INTERRUPT_ONESHOT, __OneShotHandler);
    vector = __GroupVector(holder);
    unmasks = g_lineUnmasks;
    __StartOtherDispatch(__HOLD_STATE(__HoldHeld, vector));
    CHECK(ScInterruptDisable(holder) == OS_EOK);
    CHECK(g_syncCalls == 1 && __HoldState() == __HOLD_IDLE && g_lineUnmasks == unmasks && !g_lineOpen);
    CHECK(ScInterruptRelease(holder) == OS_EOK);
    __CheckEmpty();
    g_identityClone = 0;
    puts("One-shot lines: hold ended by disable, release, reap and bus detach, with and without a sharer, "
         "and a disable that waits for a running dispatch passed");
}

// The kernel's default handler (O3, K14): its bind rules, one signal per
// delivery, the hold, no code window and the exclusive slot.
static void
__TestOneShotDefaultHandler(void)
{
    InterruptDescriptor_t descriptor = { .Line = (int)g_testIndex };
    InterruptResourceTable_t resources = { .Handler = NULL, .HandleResource = g_eventHandle };
    DeviceIo_t            io = { 0 };
    uuid_t                id;
    uuid_t                other;
    unsigned int          clones = g_cloneCalls;
    unsigned int          signals;

    CHECK(g_eventReferences == 1 && g_eventGrant && g_eventOwner == 2);

    // Refused: no one-shot flag, no exclusive flag, a kernel reservation.
    CHECK(InterruptReserve(&descriptor, INTERRUPT_EXCLUSIVE, &id) == OS_EOK);
    CHECK(InterruptBind(id, &resources, NULL) == OS_EINVALPARAMS);
    CHECK(InterruptUnregister(id) == OS_EOK);
    CHECK(InterruptReserve(&descriptor, INTERRUPT_ONESHOT, &id) == OS_EOK);
    CHECK(InterruptBind(id, &resources, NULL) == OS_EINVALPARAMS);
    CHECK(InterruptUnregister(id) == OS_EOK);
    CHECK(InterruptReserve(&descriptor, INTERRUPT_KERNEL | INTERRUPT_EXCLUSIVE, &id) == OS_EOK);
    CHECK(InterruptBind(id, &resources, NULL) == OS_EINVALPARAMS);
    CHECK(InterruptUnregister(id) == OS_EOK);
    CHECK(g_eventReferences == 1);
    __CheckEmpty();

    // Refused: no event, an I/O or a memory resource.
    CHECK(InterruptReserve(&descriptor, INTERRUPT_ONESHOT | INTERRUPT_EXCLUSIVE, &id) == OS_EOK);
    resources.HandleResource = UUID_INVALID;
    CHECK(InterruptBind(id, &resources, NULL) == OS_EINVALPARAMS);
    resources.HandleResource = g_eventHandle;
    resources.IoResources[1] = &io;
    CHECK(InterruptBind(id, &resources, NULL) == OS_EINVALPARAMS);
    resources.IoResources[1] = NULL;
    resources.MemoryResources[2].Length = 64;
    CHECK(InterruptBind(id, &resources, NULL) == OS_EINVALPARAMS);
    resources.MemoryResources[2].Length = 0;
    CHECK(g_eventReferences == 1);

    // Accepted: no code window is mapped, the event is referenced.
    CHECK(InterruptBind(id, &resources, NULL) == OS_EOK);
    CHECK(g_cloneCalls == clones && g_liveMappings == 0 && g_eventReferences == 2);
    CHECK(atomic_load(&__TableEntry(g_testIndex)->Descriptor)->HandlerKind == InterruptHandlerDefault);

    // The slot is exclusive: a second reservation of the line is refused.
    CHECK(InterruptReserve(&descriptor, INTERRUPT_ONESHOT, &other) == OS_EBUSY);
    CHECK(InterruptReserve(&descriptor, 0, &other) == OS_EBUSY);

    // One signal per delivery, and the line is held until the acknowledge.
    CHECK(InterruptSetEnabled(id, 1) == OS_EOK && g_lineOpen);
    signals = g_eventSignals;
    atomic_store(&g_eventCounter, 0);
    __Deliver();
    CHECK(g_eventSignals == signals + 1 && !g_lineOpen);
    CHECK(__HoldState() == __HOLD_STATE(__HoldHeld, id));
    atomic_store(&g_eventCounter, 0);
    __Deliver();
    CHECK(g_eventSignals == signals + 1);

    // A disable that the controller refuses keeps the hold and the entry.
    g_failConfigure = 1;
    CHECK(InterruptSetEnabled(id, 0) == OS_EUNKNOWN);
    g_failConfigure = 0;
    CHECK(__HoldState() == __HOLD_STATE(__HoldHeld, id) && !g_lineOpen);
    CHECK(atomic_load(&atomic_load(&__TableEntry(g_testIndex)->Descriptor)->Enabled) == 1);
    CHECK(InterruptEndHold(id) == OS_EOK && g_lineOpen && __HoldState() == __HOLD_IDLE);
    __Deliver();
    CHECK(g_eventSignals == signals + 2 && !g_lineOpen);

    // Unbind and release unmap no code window. MemorySpaceUnmap would find no
    // mapping and fail the test.
    CHECK(InterruptSetEnabled(id, 0) == OS_EOK);
    CHECK(__HoldState() == __HOLD_IDLE);
    CHECK(InterruptUnbind(id) == OS_EOK);
    CHECK(g_eventReferences == 1 && g_liveMappings == 0);
    CHECK(atomic_load(&__TableEntry(g_testIndex)->Descriptor)->HandlerKind == InterruptHandlerDriver);
    CHECK(InterruptBind(id, &resources, NULL) == OS_EOK && g_eventReferences == 2);
    CHECK(InterruptUnregister(id) == OS_EOK);
    CHECK(g_eventReferences == 1 && g_liveMappings == 0 && g_cloneCalls == clones);
    __CheckEmpty();

    // The other order: a shared one-shot reservation first keeps the exclusive
    // reservation that the default handler needs from the slot.
    CHECK(InterruptReserve(&descriptor, INTERRUPT_ONESHOT, &other) == OS_EOK);
    CHECK(InterruptReserve(&descriptor, INTERRUPT_ONESHOT | INTERRUPT_EXCLUSIVE, &id) == OS_EBUSY);
    CHECK(InterruptUnregister(other) == OS_EOK);
    __CheckEmpty();
    puts("One-shot lines: default handler bind rules, one signal per delivery, hold, "
         "no code window and the exclusive slot in both orders passed");
}

// DeviceInterruptAcknowledge and the default handler through libddk (K6).
static void
__TestOneShotDdk(void)
{
    DeviceInterrupt_t interrupt;
    uint32_t          count;
    unsigned int      signals;

    DeviceInterruptInitialize(&interrupt, NULL);
    interrupt.Line.Line = (int)g_testIndex;
    interrupt.Line.AcpiConform = INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_TRIGGERMODE;
    CHECK(DeviceInterruptAcknowledge(NULL) == OS_EINVALPARAMS);
    CHECK(DeviceInterruptAcknowledge(&interrupt) == OS_EINVALPARAMS);

    // Without the exclusive flag a vector still needs a handler, and libddk
    // refuses it before the kernel is asked.
    interrupt.Flags = INTERRUPT_ONESHOT;
    CHECK(DeviceInterruptAllocate(&interrupt, 1, 1, &count) == OS_EOK && count == 1);
    CHECK(DeviceInterruptSetDescriptor(&interrupt, 0, 7) == OS_EOK);
    __CaptureDiagnostics("has no handler and is not exclusive", OSSYSLOGLEVEL_WARNING);
    CHECK(DeviceInterruptEnable(&interrupt) == OS_EINVALPARAMS);
    g_captureDiagnostics = 0;
    CHECK(g_matchingDiagnostics == 0 && interrupt.State->Delivery == InterruptDeliveryStopped);
    CHECK(DeviceInterruptDestroy(&interrupt) == OS_EOK);
    __CheckEmpty();

    interrupt.Flags = INTERRUPT_ONESHOT | INTERRUPT_EXCLUSIVE;
    CHECK(DeviceInterruptAllocate(&interrupt, 1, 1, &count) == OS_EOK && count == 1);
    CHECK(DeviceInterruptSetDescriptor(&interrupt, 0, 7) == OS_EOK);
    CHECK(DeviceInterruptAcknowledge(&interrupt) == OS_EBUSY);
    CHECK(DeviceInterruptEnable(&interrupt) == OS_EOK && g_lineOpen);

    signals = g_eventSignals;
    atomic_store(&g_eventCounter, 0);
    __Deliver();
    CHECK(g_eventSignals == signals + 1 && !g_lineOpen);
    CHECK(DeviceInterruptAcknowledge(&interrupt) == OS_EOK && g_lineOpen);
    CHECK(DeviceInterruptAcknowledge(&interrupt) == OS_EOK && g_lineOpen);

    // A stopped object refuses the acknowledge, so it can't enable the line.
    CHECK(DeviceInterruptDisable(&interrupt) == OS_EOK && !g_lineOpen);
    CHECK(DeviceInterruptAcknowledge(&interrupt) == OS_EBUSY && !g_lineOpen);
    CHECK(DeviceInterruptDestroy(&interrupt) == OS_EOK);
    CHECK(g_eventReferences == 1);
    __CheckEmpty();
    puts("One-shot lines: DeviceInterruptAcknowledge and the default handler through libddk passed");
}

// A device that raises the test line until its handler silences it. The model
// of one CPU: the interrupt is taken as soon as the table lock is dropped, and
// again and again while the line is open and active. The bound turns an endless
// loop into a failure.
static int          g_lineActive;
static unsigned int g_activeDeliveries;
static unsigned int g_activeCalls;

static void
__TakeActiveLine(void)
{
    while (g_lineActive && g_lineOpen) {
        CHECK(++g_activeDeliveries < 8);
        InterruptHandle(NULL, g_testResolveIndex);
    }
}

// Silences the device, as a driver with an ordinary level line does.
static irqstatus_t
__SilencingHandler(
    _In_ InterruptFunctionTable_t* table,
    _In_ void*                     context)
{
    (void)table;
    (void)context;
    g_activeCalls++;
    g_lineActive = 0;
    return IRQSTATUS_HANDLED;
}

static void
__RaiseActiveLine(void)
{
    g_lineActive = 1;
    g_activeDeliveries = 0;
    g_activeCalls = 0;
    g_tableUnlockAction = __TakeActiveLine;
}

static void
__StopActiveLine(void)
{
    g_tableUnlockAction = NULL;
    g_lineActive = 0;
}

// The order of the enable of a group (__EnableGroup). A line that is active
// when it is turned on fires before the enable returns. In a group of one line
// that delivery must run the handler, or the line fires without end. A message
// group keeps its handlers off until all of its vectors are on.
static void
__TestActiveLineEnable(void)
{
    InterruptGroupRequest_t  message = {
        .ControllerID = g_testMessageDomain, .Minimum = 1, .Optimal = 1, .Kind = InterruptSourceMessage
    };
    InterruptResourceTable_t resources = { .Handler = __CountHandler, .HandleResource = UUID_INVALID };
    InterruptGroupResult_t   result;
    uuid_t                   handle;
    uuid_t                   vector;
    unsigned int             calls;
    unsigned int             yields;

    g_identityClone = 1;

    // An ordinary level line: one delivery, and the handler silences it.
    handle = __EnableOneShotGroup(0, __SilencingHandler);
    CHECK(ScInterruptDisable(handle) == OS_EOK && !g_lineOpen);
    CHECK(ScInterruptBind(handle, &(InterruptBindRequest_t) {
        .Index = 0, .Resources.Handler = __SilencingHandler, .Resources.HandleResource = UUID_INVALID
    }) == OS_EOK);
    __RaiseActiveLine();
    CHECK(ScInterruptEnable(handle) == OS_EOK);
    CHECK(g_activeDeliveries == 1 && g_activeCalls == 1 && g_lineOpen);
    __StopActiveLine();
    CHECK(ScInterruptRelease(handle) == OS_EOK);
    __CheckEmpty();

    // A one-shot line: one delivery, and the line is held, not unmasked again
    // and again. The device is silenced later, by the driver's thread.
    handle = __EnableOneShotGroup(INTERRUPT_ONESHOT, __OneShotHandler);
    vector = __GroupVector(handle);
    CHECK(ScInterruptDisable(handle) == OS_EOK && !g_lineOpen);
    CHECK(ScInterruptBind(handle, &(InterruptBindRequest_t) {
        .Index = 0, .Resources.Handler = __OneShotHandler, .Resources.HandleResource = UUID_INVALID
    }) == OS_EOK);
    g_oneShotAnswer = IRQSTATUS_HANDLED;
    calls = g_oneShotCalls;
    __RaiseActiveLine();
    CHECK(ScInterruptEnable(handle) == OS_EOK);
    CHECK(g_activeDeliveries == 1 && g_oneShotCalls == calls + 1);
    CHECK(!g_lineOpen && __HoldState() == __HOLD_STATE(__HoldHeld, vector));
    g_lineActive = 0;
    CHECK(ScInterruptEnable(handle) == OS_EOK);
    CHECK(g_lineOpen && __HoldState() == __HOLD_IDLE && g_activeDeliveries == 1);
    __StopActiveLine();

    // An enable that the controller refuses leaves the flag clear and the
    // entry disabled, after it has waited for a handler on another CPU. A
    // delivery after it runs no handler.
    CHECK(ScInterruptDisable(handle) == OS_EOK);
    CHECK(ScInterruptBind(handle, &(InterruptBindRequest_t) {
        .Index = 0, .Resources.Handler = __OneShotHandler, .Resources.HandleResource = UUID_INVALID
    }) == OS_EOK);
    calls = g_oneShotCalls;
    yields = g_yields;
    g_failEnableCall = g_enableCalls + 1;
    g_holdReader = 1;
    __EnterWalk(1);
    CHECK(ScInterruptEnable(handle) == OS_EUNKNOWN);
    g_failEnableCall = 0;
    CHECK(!g_holdReader && g_yields == yields + 1);
    CHECK(atomic_load(&__FindGroup(handle)->Enabled) == 0);
    CHECK(atomic_load(&atomic_load(&__TableEntry(g_testIndex)->Descriptor)->Enabled) == 0);
    CHECK(__TableEntry(g_testIndex)->EnabledCount == 0 && !g_lineOpen);
    __Deliver();
    CHECK(g_oneShotCalls == calls && __HoldState() == __HOLD_IDLE);
    CHECK(ScInterruptEnable(handle) == OS_EOK && g_lineOpen);
    CHECK(ScInterruptRelease(handle) == OS_EOK);
    __CheckEmpty();

    // A message group with one vector is no line, and keeps the old order.
    // InterruptConfigure delivers during the enable and checks that no handler
    // runs. __TestGroups does the same with four vectors.
    g_messageVectors = 1;
    CHECK(InterruptGroupCreate(&message, 1, &result) == OS_EOK && result.Count == 1);
    CHECK(InterruptGroupBind(InterruptGroupCallerKernel, result.Handle, 0, &resources) == OS_EOK);
    g_dispatchOnConfigure = 1;
    CHECK(InterruptGroupSetEnabled(InterruptGroupCallerKernel, result.Handle, 1) == OS_EOK);
    g_dispatchOnConfigure = 0;
    CHECK(InterruptGroupSetEnabled(InterruptGroupCallerKernel, result.Handle, 0) == OS_EOK);
    CHECK(InterruptGroupRelease(InterruptGroupCallerKernel, result.Handle) == OS_EOK);
    g_messageVectors = 0;
    __CheckEmpty();
    g_identityClone = 0;
    puts("Active lines: the handler runs for a delivery during the enable, a refused enable leaves the group "
         "off, and message groups keep their order passed");
}

static void
__TestOneShotLines(void)
{
    __TestOneShotReservation();
    __TestOneShotDispatch();
    __TestOneShotEndOfHold();
    __TestOneShotDefaultHandler();
    __TestOneShotDdk();
    __TestActiveLineEnable();
}
