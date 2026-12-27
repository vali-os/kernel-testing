// Cascade controllers (SystemInterruptControllerCascade, kernel/interrupts/controller/controller.c)
// with a fake backend. A cascade controller collects device lines into one
// interrupt at its parent, as the Broadcom L2 controllers of the Raspberry Pi
// do (docs/brcm-l2-interrupts-design.md, mechanisms L2 and L3). A Device Tree
// line names a line of the controller counted from 0, and the kernel adds the
// controller's first line. The fake gives line n the table slot of its first
// line plus n and counts every call of its operations.
struct __TestCascade {
    int          FirstLine;
    int          LineCount;
    unsigned int ResolveCalls;
    unsigned int EnableCalls;
    unsigned int DisableCalls;
    unsigned int ReleaseCalls;
    int          LastLine;
    // Answers of Resolve, of an enable and of Release. A SlotOverride other
    // than UUID_INVALID is the slot Resolve answers for every line.
    oserr_t      ResolveStatus;
    oserr_t      EnableStatus;
    oserr_t      ReleaseStatus;
    uuid_t       SlotOverride;
};

// Controller A owns system lines 48 to 63, between the line controllers of
// g_testMessageDomain (32 to 47) and 77 (64 to 71), so it also shows that
// ranges which touch are accepted. Controller B owns the last 32 table slots,
// which on the Raspberry Pi table (1280 entries) are slots 1248 to 1279.
#define __TEST_CASCADE_A        90
#define __TEST_CASCADE_B        91
#define __TEST_CASCADE_A_FIRST  48
#define __TEST_CASCADE_A_COUNT  16
#define __TEST_CASCADE_B_FIRST  ((int)MAX_SUPPORTED_INTERRUPTS - 32)
#define __TEST_CASCADE_B_COUNT  32

static struct __TestCascade g_cascadeA = {
    .FirstLine = __TEST_CASCADE_A_FIRST, .LineCount = __TEST_CASCADE_A_COUNT, .LastLine = -1
};
static struct __TestCascade g_cascadeB = {
    .FirstLine = __TEST_CASCADE_B_FIRST, .LineCount = __TEST_CASCADE_B_COUNT, .LastLine = -1
};

static oserr_t
__TestCascadeResolve(
    void*   context,
    int     line,
    uuid_t* tableIndexOut)
{
    struct __TestCascade* cascade = context;

    CHECK(line >= 0 && line < cascade->LineCount);
    cascade->ResolveCalls++;
    cascade->LastLine = line;
    if (cascade->ResolveStatus != OS_EOK) {
        return cascade->ResolveStatus;
    }
    *tableIndexOut = cascade->SlotOverride != UUID_INVALID ?
        cascade->SlotOverride : (uuid_t)(cascade->FirstLine + line);
    return OS_EOK;
}

static oserr_t
__TestCascadeSetEnabled(
    void* context,
    int   line,
    int   enable)
{
    struct __TestCascade* cascade = context;

    CHECK(line >= 0 && line < cascade->LineCount);
    CHECK(enable == 0 || enable == 1);
    // The interrupt core holds its dispatch lock during this call.
    CHECK(atomic_load(&g_interruptTableLock.Current) == 1);
    cascade->LastLine = line;
    if (enable) {
        cascade->EnableCalls++;
        return cascade->EnableStatus;
    }
    cascade->DisableCalls++;
    return OS_EOK;
}

static oserr_t
__TestCascadeRelease(
    void* context,
    int   line)
{
    struct __TestCascade* cascade = context;

    CHECK(line >= 0 && line < cascade->LineCount);
    cascade->ReleaseCalls++;
    cascade->LastLine = line;
    return cascade->ReleaseStatus;
}

static const struct InterruptCascadeOperations g_testCascadeOperations = {
    .Resolve = __TestCascadeResolve,
    .SetEnabled = __TestCascadeSetEnabled,
    .Release = __TestCascadeRelease
};

// Checks the call counts of a fake: resolve, enable, disable and release.
static void
__CheckCascadeCalls(
    const struct __TestCascade* cascade,
    unsigned int                resolves,
    unsigned int                enables,
    unsigned int                disables,
    unsigned int                releases)
{
    CHECK(cascade->ResolveCalls == resolves);
    CHECK(cascade->EnableCalls == enables);
    CHECK(cascade->DisableCalls == disables);
    CHECK(cascade->ReleaseCalls == releases);
}

// Creation: bad arguments, an ID that a line or cascade controller has, and
// a line that another controller owns are refused, and nothing is kept.
static void
__TestCascadeCreate(void)
{
    struct InterruptCascadeOperations operations = g_testCascadeOperations;
    unsigned int                      live = g_liveDescriptors;

    CHECK(CreateInterruptCascadeController(UUID_INVALID, 400, 4, &g_testCascadeOperations, NULL) == OS_EINVALPARAMS);
    CHECK(CreateInterruptCascadeController(92, -1, 4, &g_testCascadeOperations, NULL) == OS_EINVALPARAMS);
    CHECK(CreateInterruptCascadeController(92, 400, 0, &g_testCascadeOperations, NULL) == OS_EINVALPARAMS);
    CHECK(CreateInterruptCascadeController(92, INT_MAX, 2, &g_testCascadeOperations, NULL) == OS_EINVALPARAMS);
    CHECK(CreateInterruptCascadeController(92, 400, 4, NULL, NULL) == OS_EINVALPARAMS);
    operations.Resolve = NULL;
    CHECK(CreateInterruptCascadeController(92, 400, 4, &operations, NULL) == OS_EINVALPARAMS);
    operations = g_testCascadeOperations;
    operations.SetEnabled = NULL;
    CHECK(CreateInterruptCascadeController(92, 400, 4, &operations, NULL) == OS_EINVALPARAMS);
    operations = g_testCascadeOperations;
    operations.Release = NULL;
    CHECK(CreateInterruptCascadeController(92, 400, 4, &operations, NULL) == OS_EINVALPARAMS);
    g_active = 1;
    CHECK(CreateInterruptCascadeController(92, 400, 4, &g_testCascadeOperations, NULL) == OS_EINVALPARAMS);
    g_active = 0;
    g_failAllocation = 1;
    CHECK(CreateInterruptCascadeController(92, 400, 4, &g_testCascadeOperations, NULL) == OS_EOOM);
    g_failAllocation = 0;
    CHECK(g_liveDescriptors == live);

    CHECK(CreateInterruptCascadeController(
        __TEST_CASCADE_A, __TEST_CASCADE_A_FIRST, __TEST_CASCADE_A_COUNT, &g_testCascadeOperations, &g_cascadeA) == OS_EOK);
    CHECK(CreateInterruptCascadeController(
        __TEST_CASCADE_B, __TEST_CASCADE_B_FIRST, __TEST_CASCADE_B_COUNT, &g_testCascadeOperations, &g_cascadeB) == OS_EOK);
    g_registryAllocations += 2;
    live = g_liveDescriptors;

    // The ID of a cascade controller and of a line controller (77).
    __CaptureDiagnostics("controller 90 exists already", OSSYSLOGLEVEL_WARNING);
    CHECK(CreateInterruptCascadeController(__TEST_CASCADE_A, 400, 4, &g_testCascadeOperations, NULL) == OS_EEXISTS);
    CHECK(g_matchingDiagnostics == 1);
    g_captureDiagnostics = 0;
    CHECK(CreateInterruptCascadeController(77, 400, 4, &g_testCascadeOperations, NULL) == OS_EEXISTS);

    // The last line of a line controller, the first line of another, the
    // first and the last line of a cascade controller.
    __CaptureDiagnostics("lines 47 to 47 of controller 92 are owned by controller", OSSYSLOGLEVEL_WARNING);
    CHECK(CreateInterruptCascadeController(92, 47, 1, &g_testCascadeOperations, NULL) == OS_EBUSY);
    CHECK(g_matchingDiagnostics == 1);
    g_captureDiagnostics = 0;
    CHECK(CreateInterruptCascadeController(92, 64, 1, &g_testCascadeOperations, NULL) == OS_EBUSY);
    CHECK(CreateInterruptCascadeController(92, __TEST_CASCADE_A_FIRST - 1, 2, &g_testCascadeOperations, NULL) ==
          OS_EBUSY);
    CHECK(CreateInterruptCascadeController(92, __TEST_CASCADE_A_FIRST + __TEST_CASCADE_A_COUNT - 1, 1,
                                           &g_testCascadeOperations, NULL) == OS_EBUSY);
    CHECK(CreateInterruptCascadeController(92, __TEST_CASCADE_B_FIRST + 5, 1, &g_testCascadeOperations, NULL) ==
          OS_EBUSY);
    // A range that holds a whole controller.
    CHECK(CreateInterruptCascadeController(92, 40, 40, &g_testCascadeOperations, NULL) == OS_EBUSY);
    CHECK(g_liveDescriptors == live);

    // The new controllers own their system lines.
    CHECK(GetInterruptControllerByLine(__TEST_CASCADE_A_FIRST)->Id == __TEST_CASCADE_A);
    CHECK(GetInterruptControllerByLine(__TEST_CASCADE_A_FIRST + 15)->Id == __TEST_CASCADE_A);
    CHECK(GetInterruptControllerByLine(__TEST_CASCADE_A_FIRST + 16)->Id == 77);
    CHECK(GetInterruptControllerByLine(__TEST_CASCADE_B_FIRST + 31)->Id == __TEST_CASCADE_B);
    // The lines right before and after controller B have no controller.
    CHECK(GetInterruptControllerByLine(__TEST_CASCADE_B_FIRST - 1) == NULL);
    CHECK(GetInterruptControllerByLine(__TEST_CASCADE_B_FIRST + __TEST_CASCADE_B_COUNT) == NULL);
    __CheckCascadeCalls(&g_cascadeA, 0, 0, 0, 0);
}

// Resolve: a Device Tree line of a cascade controller is counted from 0. The
// architecture check of fixed lines does not apply to it, so the GIC rule,
// which refuses 0 to 31, and an architecture without fixed lines both accept
// it. A line past the count, a negative line and a line of an unknown
// controller are refused.
static void
__TestCascadeResolveLines(void)
{
    const enum __TestFixedLineRule rules[] = { TestFixedLineGic, TestFixedLineRefused, TestFixedLineX86 };
    const unsigned int             fixed = INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_FIXED;
    InterruptLineSourceIdentity_t  identity = { .Version = 1, .FirmwareController = __TEST_CASCADE_A };
    int                            systemLine = 0;
    uuid_t                         id;

    for (size_t i = 0; i < SIZEOF_ARRAY(rules); i++) {
        g_fixedLineRule = rules[i];
        identity.Line = 2;
        id = 0xdead;
        CHECK(DeviceInterruptLineSourceResolve(&identity, &id) == OS_EOK && id == __TEST_CASCADE_A);
        identity.Line = __TEST_CASCADE_A_COUNT - 1;
        CHECK(DeviceInterruptLineSourceResolve(&identity, &id) == OS_EOK && id == __TEST_CASCADE_A);

        id = 0xdead;
        identity.Line = __TEST_CASCADE_A_COUNT;
        CHECK(DeviceInterruptLineSourceResolve(&identity, &id) == OS_EINVALPARAMS && id == 0xdead);
        // Above INT_MAX, so negative as an int.
        identity.Line = 0x80000002U;
        CHECK(DeviceInterruptLineSourceResolve(&identity, &id) == OS_EINVALPARAMS && id == 0xdead);
    }

    // Version 2 with the Device Tree kind, and the second controller.
    identity = (InterruptLineSourceIdentity_t) {
        .Version = 2, .Kind = InterruptLineSourceDeviceTree, .FirmwareController = __TEST_CASCADE_B, .Line = 31
    };
    CHECK(DeviceInterruptLineSourceResolve(&identity, &id) == OS_EOK && id == __TEST_CASCADE_B);
    CHECK(InterruptLineSourceValidate(__TEST_CASCADE_B, 31, &systemLine) == OS_EOK);
    CHECK(systemLine == __TEST_CASCADE_B_FIRST + 31);
    CHECK(InterruptLineSourceValidate(__TEST_CASCADE_A, 0, &systemLine) == OS_EOK);
    CHECK(systemLine == __TEST_CASCADE_A_FIRST);

    // A controller no one created. The GIC rule refuses line 2 by number,
    // the x86 rule finds controller 84 at line 2.
    id = 0xdead;
    identity = (InterruptLineSourceIdentity_t) { .Version = 1, .FirmwareController = 95, .Line = 2 };
    g_fixedLineRule = TestFixedLineGic;
    CHECK(DeviceInterruptLineSourceResolve(&identity, &id) == OS_EINVALPARAMS && id == 0xdead);
    g_fixedLineRule = TestFixedLineX86;
    CHECK(DeviceInterruptLineSourceResolve(&identity, &id) == OS_ENOTSUPPORTED && id == 0xdead);

    // A system line of a cascade controller is never a line of a line
    // controller, neither as a Device Tree line of line controller 77 nor as
    // a GSIV. The x86 rule accepts the number, so only the owner refuses it.
    identity.FirmwareController = 77;
    identity.Line = __TEST_CASCADE_A_FIRST + 2;
    CHECK(DeviceInterruptLineSourceResolve(&identity, &id) == OS_ENOTSUPPORTED && id == 0xdead);
    identity = (InterruptLineSourceIdentity_t) {
        .Version = 2, .Kind = InterruptLineSourceGsiv, .AcpiConform = fixed, .Line = __TEST_CASCADE_A_FIRST + 2
    };
    CHECK(DeviceInterruptLineSourceResolve(&identity, &id) == OS_ENOTSUPPORTED && id == 0xdead);
    g_fixedLineRule = TestFixedLineRefused;

    // Resolving reserves nothing and calls no operation.
    __CheckCascadeCalls(&g_cascadeA, 0, 0, 0, 0);
    __CheckCascadeCalls(&g_cascadeB, 0, 0, 0, 0);
}

// Creates a kernel group for one fixed line of a cascade controller and binds
// __CountHandler to it.
static uuid_t
__CreateCascadeGroup(
    uuid_t controller,
    int    line)
{
    InterruptGroupRequest_t request = {
        .Line = { line, INTERRUPT_NONE, INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_FIXED },
        .Minimum = 1, .Optimal = 1, .Kind = InterruptSourceFixedLine,
        .ControllerID = controller
    };
    InterruptResourceTable_t resources = { .Handler = __CountHandler };
    InterruptGroupResult_t   result = {0};

    CHECK(InterruptGroupCreate(&request, 1, &result) == OS_EOK);
    CHECK(result.Count == 1 && result.Kind == InterruptSourceFixedLine);
    CHECK(InterruptGroupBind(InterruptGroupCallerKernel, result.Handle, 0, &resources) == OS_EOK);
    return result.Handle;
}

// Dispatches one table slot. The acknowledge model accepts the slot of
// g_testResolveIndex, so it is set for the call.
static void
__HandleCascadeSlot(
    uuid_t slot)
{
    g_testResolveIndex = slot;
    InterruptHandle(NULL, (int)slot);
    g_testResolveIndex = g_testIndex;
}

// Reserve, enable, disable and release of a fixed line reach the fake once
// each with the line counted from 0, and never the architecture
// (InterruptResolve and InterruptConfigure). Two lines of one controller are
// independent.
static void
__TestCascadeLifecycle(void)
{
    InterruptGroupRequest_t request = {
        .Line = { 2, INTERRUPT_NONE, INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_FIXED },
        .Minimum = 1, .Optimal = 1, .Kind = InterruptSourceFixedLine,
        .ControllerID = __TEST_CASCADE_A
    };
    const uuid_t           slot2 = __TEST_CASCADE_A_FIRST + 2;
    const uuid_t           slot9 = __TEST_CASCADE_A_FIRST + 9;
    InterruptGroupResult_t result = {0};
    unsigned int           configures = g_enableCalls + g_disableCalls;
    unsigned int           calls;
    uuid_t                 first;
    uuid_t                 second;

    // The architecture fails any call, so a cascade line that reaches it fails.
    g_failResolve = 1;
    g_fixedLineRule = TestFixedLineGic;

    // A line past the count reserves nothing.
    request.Line.Line = __TEST_CASCADE_A_COUNT;
    CHECK(ScInterruptAllocate(&request, &result) == OS_EINVALPARAMS);
    request.Line.Line = 2;
    request.ControllerID = 95;
    CHECK(ScInterruptAllocate(&request, &result) == OS_EINVALPARAMS);
    request.ControllerID = __TEST_CASCADE_A;
    __CheckCascadeCalls(&g_cascadeA, 0, 0, 0, 0);

    // The system call path, as a driver takes the line.
    CHECK(ScInterruptAllocate(&request, &result) == OS_EOK && result.Count == 1);
    __CheckCascadeCalls(&g_cascadeA, 1, 0, 0, 0);
    CHECK(g_cascadeA.LastLine == 2);
    CHECK(__TableEntry(slot2)->Penalty == 1);
    CHECK(ScInterruptRelease(result.Handle) == OS_EOK);
    __CheckCascadeCalls(&g_cascadeA, 1, 0, 0, 1);
    CHECK(g_cascadeA.LastLine == 2 && __TableEntry(slot2)->Penalty == 0);

    // Kernel handlers on lines 2 and 9.
    first = __CreateCascadeGroup(__TEST_CASCADE_A, 2);
    __CheckCascadeCalls(&g_cascadeA, 2, 0, 0, 1);
    CHECK(g_cascadeA.LastLine == 2);
    second = __CreateCascadeGroup(__TEST_CASCADE_A, 9);
    __CheckCascadeCalls(&g_cascadeA, 3, 0, 0, 1);
    CHECK(g_cascadeA.LastLine == 9);
    CHECK(__TableEntry(slot2)->Penalty == 1 && __TableEntry(slot9)->Penalty == 1);

    CHECK(InterruptGroupSetEnabled(InterruptGroupCallerKernel, first, 1) == OS_EOK);
    __CheckCascadeCalls(&g_cascadeA, 3, 1, 0, 1);
    CHECK(g_cascadeA.LastLine == 2);
    CHECK(InterruptGroupSetEnabled(InterruptGroupCallerKernel, second, 1) == OS_EOK);
    __CheckCascadeCalls(&g_cascadeA, 3, 2, 0, 1);
    CHECK(g_cascadeA.LastLine == 9);

    // Each slot runs only its own handler.
    calls = g_handlerCalls;
    __HandleCascadeSlot(slot2);
    CHECK(g_handlerCalls == calls + 1);
    __HandleCascadeSlot(slot9);
    CHECK(g_handlerCalls == calls + 2);

    // Disabling line 9 leaves line 2 on.
    CHECK(InterruptGroupSetEnabled(InterruptGroupCallerKernel, second, 0) == OS_EOK);
    __CheckCascadeCalls(&g_cascadeA, 3, 2, 1, 1);
    CHECK(g_cascadeA.LastLine == 9);
    CHECK(__TableEntry(slot2)->EnabledCount == 1 && __TableEntry(slot9)->EnabledCount == 0);
    calls = g_handlerCalls;
    __HandleCascadeSlot(slot9);
    CHECK(g_handlerCalls == calls);
    __HandleCascadeSlot(slot2);
    CHECK(g_handlerCalls == calls + 1);

    // Releasing line 9 leaves line 2 reserved and on.
    CHECK(InterruptGroupUnbind(InterruptGroupCallerKernel, second) == OS_EOK);
    CHECK(InterruptGroupRelease(InterruptGroupCallerKernel, second) == OS_EOK);
    __CheckCascadeCalls(&g_cascadeA, 3, 2, 1, 2);
    CHECK(g_cascadeA.LastLine == 9);
    CHECK(__TableEntry(slot2)->Penalty == 1 && __TableEntry(slot2)->EnabledCount == 1);

    // Line 2: one disable and one release.
    CHECK(InterruptGroupSetEnabled(InterruptGroupCallerKernel, first, 0) == OS_EOK);
    __CheckCascadeCalls(&g_cascadeA, 3, 2, 2, 2);
    CHECK(g_cascadeA.LastLine == 2);
    CHECK(InterruptGroupUnbind(InterruptGroupCallerKernel, first) == OS_EOK);
    CHECK(InterruptGroupRelease(InterruptGroupCallerKernel, first) == OS_EOK);
    __CheckCascadeCalls(&g_cascadeA, 3, 2, 2, 3);
    CHECK(g_cascadeA.LastLine == 2);

    // Controller B was never asked, and neither was the architecture.
    __CheckCascadeCalls(&g_cascadeB, 0, 0, 0, 0);
    CHECK(g_enableCalls + g_disableCalls == configures);
    g_failResolve = 0;
    g_fixedLineRule = TestFixedLineRefused;
    __CheckEmpty();
}

// A failed enable is reported and leaves the line off with no state. A failed
// resolve reserves nothing, and a slot outside the table undoes the
// reservation with one release.
static void
__TestCascadeFailures(void)
{
    InterruptDescriptor_t descriptor = {0};
    const uuid_t          slot = (uuid_t)(__TEST_CASCADE_B_FIRST + 31);
    unsigned int          calls;
    uuid_t                group;
    uuid_t                id = UUID_INVALID;

    g_failResolve = 1;
    group = __CreateCascadeGroup(__TEST_CASCADE_B, 31);
    __CheckCascadeCalls(&g_cascadeB, 1, 0, 0, 0);
    g_cascadeB.EnableStatus = OS_EUNKNOWN;
    __CaptureDiagnostics("SetEnabled cascade controller 91, line 31, enable 1 failed", OSSYSLOGLEVEL_ERROR);
    CHECK(InterruptGroupSetEnabled(InterruptGroupCallerKernel, group, 1) == OS_EUNKNOWN);
    CHECK(g_matchingDiagnostics == 1);
    g_captureDiagnostics = 0;
    __CheckCascadeCalls(&g_cascadeB, 1, 1, 0, 0);
    CHECK(__TableEntry(slot)->EnabledCount == 0);
    calls = g_handlerCalls;
    __HandleCascadeSlot(slot);
    CHECK(g_handlerCalls == calls);

    // The next enable works, and its disable is the only one.
    g_cascadeB.EnableStatus = OS_EOK;
    CHECK(InterruptGroupSetEnabled(InterruptGroupCallerKernel, group, 1) == OS_EOK);
    __CheckCascadeCalls(&g_cascadeB, 1, 2, 0, 0);
    __HandleCascadeSlot(slot);
    CHECK(g_handlerCalls == calls + 1);
    CHECK(InterruptGroupSetEnabled(InterruptGroupCallerKernel, group, 0) == OS_EOK);
    CHECK(InterruptGroupUnbind(InterruptGroupCallerKernel, group) == OS_EOK);
    CHECK(InterruptGroupRelease(InterruptGroupCallerKernel, group) == OS_EOK);
    __CheckCascadeCalls(&g_cascadeB, 1, 2, 1, 1);
    CHECK(g_cascadeB.LastLine == 31);

    // Kernel platform code reserves a cascade line by its system line.
    descriptor.Line = __TEST_CASCADE_B_FIRST + 4;
    descriptor.Pin = INTERRUPT_NONE;
    g_cascadeB.ResolveStatus = OS_EBUSY;
    __CaptureDiagnostics("Resolve cascade controller 91, line 4 failed", OSSYSLOGLEVEL_ERROR);
    CHECK(InterruptReserve(&descriptor, INTERRUPT_KERNEL, &id) == OS_EBUSY && id == UUID_INVALID);
    CHECK(g_matchingDiagnostics == 1);
    g_captureDiagnostics = 0;
    __CheckCascadeCalls(&g_cascadeB, 2, 2, 1, 1);
    g_cascadeB.ResolveStatus = OS_EOK;
    g_cascadeB.SlotOverride = MAX_SUPPORTED_INTERRUPTS;
    CHECK(InterruptReserve(&descriptor, INTERRUPT_KERNEL, &id) == OS_EINVALPARAMS && id == UUID_INVALID);
    __CheckCascadeCalls(&g_cascadeB, 3, 2, 1, 2);
    CHECK(g_cascadeB.LastLine == 4);
    g_cascadeB.SlotOverride = UUID_INVALID;
    CHECK(InterruptReserve(&descriptor, INTERRUPT_KERNEL, &id) == OS_EOK);
    CHECK(LOWORD(id) == (uuid_t)(__TEST_CASCADE_B_FIRST + 4));
    CHECK(InterruptRelease(id, 0) == OS_EOK);
    __CheckCascadeCalls(&g_cascadeB, 4, 2, 1, 3);
    g_failResolve = 0;

    // A software interrupt gets its slot from the architecture, even when
    // the descriptor holds a cascade line.
    CHECK(InterruptReserve(&descriptor, INTERRUPT_KERNEL | INTERRUPT_SOFT, &id) == OS_EOK);
    CHECK(LOWORD(id) == g_testIndex);
    CHECK(InterruptRelease(id, 0) == OS_EOK);
    __CheckCascadeCalls(&g_cascadeB, 4, 2, 1, 3);
    __CheckEmpty();
}

// A failed Release keeps the reservation, so cleanup can be retried
// (InterruptCascadeOperations in ic.h). The test sees the reservation by its
// table slot: the penalty stays 1, the descriptor stays linked, and an
// exclusive reservation of the same line is refused. A second release with a
// working Release succeeds and calls Release exactly once more. Both paths
// that release a line are run: a group released through the system call, and
// a kernel reservation released with InterruptRelease.
static void
__TestCascadeReleaseFailure(void)
{
    InterruptGroupRequest_t request = {
        .Line = { 5, INTERRUPT_NONE, INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_FIXED },
        .Minimum = 1, .Optimal = 1, .Kind = InterruptSourceFixedLine,
        .ControllerID = __TEST_CASCADE_A, .Flags = INTERRUPT_EXCLUSIVE
    };
    InterruptDescriptor_t  descriptor = {0};
    const uuid_t           slot = __TEST_CASCADE_A_FIRST + 5;
    InterruptGroupResult_t result = {0};
    InterruptGroupResult_t second = {0};
    unsigned int           resolves = g_cascadeA.ResolveCalls;
    unsigned int           releases = g_cascadeA.ReleaseCalls;
    uuid_t                 id = UUID_INVALID;
    uuid_t                 other = UUID_INVALID;

    g_failResolve = 1;

    // The system call path of a group, with a line the group holds alone.
    CHECK(ScInterruptAllocate(&request, &result) == OS_EOK && result.Count == 1);
    CHECK(g_cascadeA.ResolveCalls == resolves + 1);
    g_cascadeA.ReleaseStatus = OS_EUNKNOWN;
    __CaptureDiagnostics("Release cascade controller 90, line 5 failed", OSSYSLOGLEVEL_ERROR);
    CHECK(ScInterruptRelease(result.Handle) == OS_EUNKNOWN);
    CHECK(g_matchingDiagnostics == 1);
    g_captureDiagnostics = 0;
    CHECK(g_cascadeA.ReleaseCalls == releases + 1 && g_cascadeA.LastLine == 5);
    CHECK(__TableEntry(slot)->Penalty == 1 && atomic_load(&__TableEntry(slot)->Descriptor) != NULL);
    // The group is still there and still holds the line. The refused
    // reservation undoes its Resolve with a Release, which must work.
    g_cascadeA.ReleaseStatus = OS_EOK;
    CHECK(ScInterruptAllocate(&request, &second) == OS_EBUSY && second.Handle == 0);
    CHECK(g_cascadeA.ResolveCalls == resolves + 2 && g_cascadeA.ReleaseCalls == releases + 2);
    CHECK(ScInterruptRelease(result.Handle) == OS_EOK);
    CHECK(g_cascadeA.ReleaseCalls == releases + 3 && g_cascadeA.LastLine == 5);
    CHECK(__TableEntry(slot)->Penalty == 0 && atomic_load(&__TableEntry(slot)->Descriptor) == NULL);
    CHECK(ScInterruptRelease(result.Handle) == OS_ENOENT);
    CHECK(g_cascadeA.ReleaseCalls == releases + 3);
    __CheckEmpty();

    // A kernel reservation of the same line, released with InterruptRelease.
    descriptor.Line = (int)slot;
    descriptor.Pin = INTERRUPT_NONE;
    CHECK(InterruptReserve(&descriptor, INTERRUPT_KERNEL | INTERRUPT_EXCLUSIVE, &id) == OS_EOK);
    CHECK(g_cascadeA.ResolveCalls == resolves + 3);
    g_cascadeA.ReleaseStatus = OS_EUNKNOWN;
    CHECK(InterruptRelease(id, 0) == OS_EUNKNOWN);
    CHECK(g_cascadeA.ReleaseCalls == releases + 4);
    CHECK(__TableEntry(slot)->Penalty == 1 && atomic_load(&__TableEntry(slot)->Descriptor) != NULL);
    g_cascadeA.ReleaseStatus = OS_EOK;
    CHECK(InterruptReserve(&descriptor, INTERRUPT_KERNEL | INTERRUPT_EXCLUSIVE, &other) == OS_EBUSY);
    CHECK(other == UUID_INVALID);
    CHECK(g_cascadeA.ResolveCalls == resolves + 4 && g_cascadeA.ReleaseCalls == releases + 5);
    CHECK(InterruptRelease(id, 0) == OS_EOK);
    CHECK(g_cascadeA.ReleaseCalls == releases + 6 && g_cascadeA.LastLine == 5);
    CHECK(__TableEntry(slot)->Penalty == 0 && atomic_load(&__TableEntry(slot)->Descriptor) == NULL);
    CHECK(InterruptRelease(id, 0) == OS_ENOENT);
    CHECK(g_cascadeA.ReleaseCalls == releases + 6);

    // Nothing was enabled, and the architecture was never asked.
    CHECK(g_cascadeA.EnableCalls == 2 && g_cascadeA.DisableCalls == 2);
    g_failResolve = 0;
    __CheckEmpty();
}

static void
__TestCascadeControllers(void)
{
    __TestCascadeCreate();
    __TestCascadeResolveLines();
    __TestCascadeLifecycle();
    __TestCascadeFailures();
    __CheckCascadeCalls(&g_cascadeA, 3, 2, 2, 3);
    __TestCascadeReleaseFailure();
    __CheckCascadeCalls(&g_cascadeA, 7, 2, 2, 9);
    puts("Cascade controllers: creation conflicts, lines counted from the controller, no GIC check, "
         "one call per reserve, enable, disable and release, independent lines, failed enable and "
         "failed release kept for retry passed");
}
