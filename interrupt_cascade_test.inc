// Line controllers with line numbers of their own (InterruptLineOperations with
// Resolve, kernel/interrupts/controller/line.c), with a fake backend. The fake is
// a cascade: it collects device lines into one interrupt at its parent, as the
// Broadcom L2 controllers of the Raspberry Pi do
// (docs/brcm-l2-interrupts-design.md, mechanisms L2 and L3). A Device Tree line
// names a line of the controller counted from 0, and the kernel adds the
// controller's first line. The fake gives line n the table slot of its first
// line plus n and counts every call of its operations. __TestLineNumbers at the
// end compares it with controllers that use system line numbers.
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

// The resource names the line twice: counted from 0 and as the system line.
static void
__CheckCascadeResource(
    const struct __TestCascade*          cascade,
    const InterruptControllerResource_t* resource)
{
    CHECK(resource->ControllerLine >= 0 && resource->ControllerLine < cascade->LineCount);
    CHECK(resource->Line == cascade->FirstLine + resource->ControllerLine);
    CHECK(resource->Controller->Line.Context == cascade);
}

static oserr_t
__TestCascadeSetEnabled(
    void*                                context,
    const InterruptControllerResource_t* resource,
    int                                  enable)
{
    struct __TestCascade* cascade = context;

    __CheckCascadeResource(cascade, resource);
    CHECK(enable == 0 || enable == 1);
    // The interrupt core holds its dispatch lock during this call.
    CHECK(atomic_load(&g_interruptTableLock.Current) == 1);
    cascade->LastLine = resource->ControllerLine;
    if (enable) {
        cascade->EnableCalls++;
        return cascade->EnableStatus;
    }
    cascade->DisableCalls++;
    return OS_EOK;
}

static oserr_t
__TestCascadeRelease(
    void*                                context,
    const InterruptControllerResource_t* resource)
{
    struct __TestCascade* cascade = context;

    __CheckCascadeResource(cascade, resource);
    cascade->ReleaseCalls++;
    cascade->LastLine = resource->ControllerLine;
    return cascade->ReleaseStatus;
}

static const struct InterruptLineOperations g_testCascadeOperations = {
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

// Creation: bad arguments, an ID that another line controller has, and a line
// that another controller owns are refused, and nothing is kept.
static void
__TestCascadeCreate(void)
{
    struct InterruptLineOperations operations = g_testCascadeOperations;
    unsigned int                   live = g_liveDescriptors;
    char                           expected[128];

    CHECK(InterruptControllerCreate(UUID_INVALID, 400, 4, &g_testCascadeOperations, NULL) == OS_EINVALPARAMS);
    CHECK(InterruptControllerCreate(92, -1, 4, &g_testCascadeOperations, NULL) == OS_EINVALPARAMS);
    CHECK(InterruptControllerCreate(92, 400, 0, &g_testCascadeOperations, NULL) == OS_EINVALPARAMS);
    CHECK(InterruptControllerCreate(92, INT_MAX, 2, &g_testCascadeOperations, NULL) == OS_EINVALPARAMS);
    CHECK(InterruptControllerCreate(92, 400, 4, NULL, NULL) == OS_EINVALPARAMS);
    operations.SetEnabled = NULL;
    CHECK(InterruptControllerCreate(92, 400, 4, &operations, NULL) == OS_EINVALPARAMS);
    g_active = 1;
    CHECK(InterruptControllerCreate(92, 400, 4, &g_testCascadeOperations, NULL) == OS_EINVALPARAMS);
    g_active = 0;
    g_failAllocation = 1;
    CHECK(InterruptControllerCreate(92, 400, 4, &g_testCascadeOperations, NULL) == OS_EOOM);
    g_failAllocation = 0;
    CHECK(g_liveDescriptors == live);

    CHECK(InterruptControllerCreate(
        __TEST_CASCADE_A, __TEST_CASCADE_A_FIRST, __TEST_CASCADE_A_COUNT, &g_testCascadeOperations, &g_cascadeA) == OS_EOK);
    CHECK(InterruptControllerCreate(
        __TEST_CASCADE_B, __TEST_CASCADE_B_FIRST, __TEST_CASCADE_B_COUNT, &g_testCascadeOperations, &g_cascadeB) == OS_EOK);
    g_registryAllocations += 2;
    live = g_liveDescriptors;

    // The ID of a controller with line numbers of its own, and of one with
    // system line numbers (77).
    __CaptureDiagnostics("controller 90 exists already", OSSYSLOGLEVEL_WARNING);
    CHECK(InterruptControllerCreate(__TEST_CASCADE_A, 400, 4, &g_testCascadeOperations, NULL) == OS_EEXISTS);
    CHECK(g_matchingDiagnostics == 1);
    g_captureDiagnostics = 0;
    CHECK(InterruptControllerCreate(77, 400, 4, &g_testCascadeOperations, NULL) == OS_EEXISTS);

    // The last line of a controller, the first line of another, the first and
    // the last line of a controller with line numbers of its own. The log names
    // the controller in the way.
    snprintf(expected, sizeof(expected), "lines 47 to 47 of controller 92 overlap controller %u, whose first line is 32",
             g_testMessageDomain);
    __CaptureDiagnostics(expected, OSSYSLOGLEVEL_WARNING);
    CHECK(InterruptControllerCreate(92, 47, 1, &g_testCascadeOperations, NULL) == OS_EBUSY);
    CHECK(g_matchingDiagnostics == 1);
    g_captureDiagnostics = 0;
    CHECK(InterruptControllerCreate(92, 64, 1, &g_testCascadeOperations, NULL) == OS_EBUSY);
    CHECK(InterruptControllerCreate(92, __TEST_CASCADE_A_FIRST - 1, 2, &g_testCascadeOperations, NULL) ==
          OS_EBUSY);
    CHECK(InterruptControllerCreate(92, __TEST_CASCADE_A_FIRST + __TEST_CASCADE_A_COUNT - 1, 1,
                                    &g_testCascadeOperations, NULL) == OS_EBUSY);
    CHECK(InterruptControllerCreate(92, __TEST_CASCADE_B_FIRST + 5, 1, &g_testCascadeOperations, NULL) ==
          OS_EBUSY);
    // A range that holds a whole controller.
    CHECK(InterruptControllerCreate(92, 40, 40, &g_testCascadeOperations, NULL) == OS_EBUSY);
    CHECK(g_liveDescriptors == live);

    // The new controllers own their system lines.
    CHECK(InterruptControllerLookupByLine(__TEST_CASCADE_A_FIRST)->Id == __TEST_CASCADE_A);
    CHECK(InterruptControllerLookupByLine(__TEST_CASCADE_A_FIRST + 15)->Id == __TEST_CASCADE_A);
    CHECK(InterruptControllerLookupByLine(__TEST_CASCADE_A_FIRST + 16)->Id == 77);
    CHECK(InterruptControllerLookupByLine(__TEST_CASCADE_B_FIRST + 31)->Id == __TEST_CASCADE_B);
    // The lines right before and after controller B have no controller.
    CHECK(InterruptControllerLookupByLine(__TEST_CASCADE_B_FIRST - 1) == NULL);
    CHECK(InterruptControllerLookupByLine(__TEST_CASCADE_B_FIRST + __TEST_CASCADE_B_COUNT) == NULL);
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
        CHECK(__ResolveLineSource(&identity, &id) == OS_EOK && id == __TEST_CASCADE_A);
        __TestLineSourceKeepsAnswers(&identity);
        identity.Line = __TEST_CASCADE_A_COUNT - 1;
        CHECK(__ResolveLineSource(&identity, &id) == OS_EOK && id == __TEST_CASCADE_A);

        id = 0xdead;
        identity.Line = __TEST_CASCADE_A_COUNT;
        CHECK(__ResolveLineSource(&identity, &id) == OS_EINVALPARAMS && id == 0xdead);
        // Above INT_MAX, so negative as an int.
        identity.Line = 0x80000002U;
        CHECK(__ResolveLineSource(&identity, &id) == OS_EINVALPARAMS && id == 0xdead);
    }

    // Version 2 with the Device Tree kind, and the second controller.
    identity = (InterruptLineSourceIdentity_t) {
        .Version = 2, .Kind = InterruptLineSourceDeviceTree, .FirmwareController = __TEST_CASCADE_B, .Line = 31
    };
    CHECK(__ResolveLineSource(&identity, &id) == OS_EOK && id == __TEST_CASCADE_B);
    CHECK(InterruptLineSourceValidate(__TEST_CASCADE_B, 31, &systemLine) == OS_EOK);
    CHECK(systemLine == __TEST_CASCADE_B_FIRST + 31);
    CHECK(InterruptLineSourceValidate(__TEST_CASCADE_A, 0, &systemLine) == OS_EOK);
    CHECK(systemLine == __TEST_CASCADE_A_FIRST);

    // A controller no one created. The GIC rule refuses line 2 by number,
    // the x86 rule finds controller 84 at line 2.
    id = 0xdead;
    identity = (InterruptLineSourceIdentity_t) { .Version = 1, .FirmwareController = 95, .Line = 2 };
    g_fixedLineRule = TestFixedLineGic;
    CHECK(__ResolveLineSource(&identity, &id) == OS_EINVALPARAMS && id == 0xdead);
    g_fixedLineRule = TestFixedLineX86;
    CHECK(__ResolveLineSource(&identity, &id) == OS_ENOTSUPPORTED && id == 0xdead);

    // A controller with line numbers of its own is never named by a system
    // line, neither as a Device Tree line of controller 77 nor as a GSIV. The
    // x86 rule accepts the number, so only the owner refuses it.
    identity.FirmwareController = 77;
    identity.Line = __TEST_CASCADE_A_FIRST + 2;
    CHECK(__ResolveLineSource(&identity, &id) == OS_ENOTSUPPORTED && id == 0xdead);
    identity = (InterruptLineSourceIdentity_t) {
        .Version = 2, .Kind = InterruptLineSourceGsiv, .AcpiConform = fixed, .Line = __TEST_CASCADE_A_FIRST + 2
    };
    CHECK(__ResolveLineSource(&identity, &id) == OS_ENOTSUPPORTED && id == 0xdead);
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
    CHECK(InterruptGroupDisable(InterruptGroupCallerKernel, second) == OS_EOK);
    CHECK(InterruptGroupRelease(InterruptGroupCallerKernel, second) == OS_EOK);
    __CheckCascadeCalls(&g_cascadeA, 3, 2, 1, 2);
    CHECK(g_cascadeA.LastLine == 9);
    CHECK(__TableEntry(slot2)->Penalty == 1 && __TableEntry(slot2)->EnabledCount == 1);

    // Line 2: one disable and one release.
    CHECK(InterruptGroupSetEnabled(InterruptGroupCallerKernel, first, 0) == OS_EOK);
    __CheckCascadeCalls(&g_cascadeA, 3, 2, 2, 2);
    CHECK(g_cascadeA.LastLine == 2);
    CHECK(InterruptGroupDisable(InterruptGroupCallerKernel, first) == OS_EOK);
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
    __CaptureDiagnostics("(controller line 31), enable 1 failed", OSSYSLOGLEVEL_ERROR);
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
    CHECK(InterruptGroupDisable(InterruptGroupCallerKernel, group) == OS_EOK);
    CHECK(InterruptGroupRelease(InterruptGroupCallerKernel, group) == OS_EOK);
    __CheckCascadeCalls(&g_cascadeB, 1, 2, 1, 1);
    CHECK(g_cascadeB.LastLine == 31);

    // Kernel platform code reserves a cascade line by its system line.
    descriptor.Line = __TEST_CASCADE_B_FIRST + 4;
    descriptor.Pin = INTERRUPT_NONE;
    g_cascadeB.ResolveStatus = OS_EBUSY;
    __CaptureDiagnostics("Resolve controller 91, line 4 failed", OSSYSLOGLEVEL_ERROR);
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

    // For a software interrupt Line is a table index, even when a cascade has a
    // line with that number. The controller is not asked.
    CHECK(InterruptReserve(&descriptor, INTERRUPT_KERNEL | INTERRUPT_SOFT, &id) == OS_EOK);
    CHECK(LOWORD(id) == (uuid_t)descriptor.Line);
    CHECK(InterruptRelease(id, 0) == OS_EOK);
    __CheckCascadeCalls(&g_cascadeB, 4, 2, 1, 3);
    __CheckEmpty();
}

// A failed Release keeps the reservation, so cleanup can be retried
// (Release in InterruptLineOperations). The test sees the reservation by its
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
    __CaptureDiagnostics("Release line controller 90, line 53 (controller line 5) failed", OSSYSLOGLEVEL_ERROR);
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

// A line controller of __TestLineNumbers. It records the calls of its
// operations and the line that the last one got.
struct __TestLines {
    unsigned int ResolveCalls;
    unsigned int EnableCalls;
    unsigned int DisableCalls;
    unsigned int ReleaseCalls;
    unsigned int CheckCalls;
    int          LastLine;
    int          LastControllerLine;
    // The slot of line 0 for Resolve, and the answer of CheckOneShot.
    uuid_t       FirstSlot;
    oserr_t      CheckStatus;
};

static void
__RecordLine(
    struct __TestLines*                  lines,
    const InterruptControllerResource_t* resource)
{
    lines->LastLine = resource->Line;
    lines->LastControllerLine = resource->ControllerLine;
}

static oserr_t
__TestLinesResolve(
    void*   context,
    int     controllerLine,
    uuid_t* tableIndexOut)
{
    struct __TestLines* lines = context;

    lines->ResolveCalls++;
    lines->LastControllerLine = controllerLine;
    *tableIndexOut = lines->FirstSlot + (uuid_t)controllerLine;
    return OS_EOK;
}

static oserr_t
__TestLinesSetEnabled(
    void*                                context,
    const InterruptControllerResource_t* resource,
    int                                  enable)
{
    struct __TestLines* lines = context;

    __RecordLine(lines, resource);
    if (enable) {
        lines->EnableCalls++;
    } else {
        lines->DisableCalls++;
    }
    return OS_EOK;
}

static oserr_t
__TestLinesRelease(
    void*                                context,
    const InterruptControllerResource_t* resource)
{
    struct __TestLines* lines = context;

    __RecordLine(lines, resource);
    lines->ReleaseCalls++;
    return OS_EOK;
}

static oserr_t
__TestLinesCheckOneShot(
    void*                                context,
    const InterruptControllerResource_t* resource)
{
    struct __TestLines* lines = context;

    __RecordLine(lines, resource);
    lines->CheckCalls++;
    return lines->CheckStatus;
}

// No line of these controllers is delivered, so none is ever masked.
static void
__TestLinesMask(
    void*                                context,
    const InterruptControllerResource_t* resource)
{
    (void)context;
    (void)resource;
    CHECK(0);
}

// Creates a controller, and checks the answer and that a refusal keeps nothing.
static void
__CreateLines(
    uuid_t                                id,
    int                                   firstLine,
    int                                   lineCount,
    const struct InterruptLineOperations* operations,
    struct __TestLines*                   lines,
    oserr_t                               expected)
{
    unsigned int live = g_liveDescriptors;

    CHECK(InterruptControllerCreate(id, firstLine, lineCount, operations, lines) == expected);
    CHECK(g_liveDescriptors == live + (expected == OS_EOK ? 1 : 0));
}

// Removes the controllers that a test created and puts the others back.
static void
__RestoreControllers(
    SystemInterruptController_t* controllers)
{
    SystemInterruptController_t* controller;

    while (g_interruptControllers != NULL) {
        controller = g_interruptControllers;
        g_interruptControllers = controller->Link;
        kfree(controller);
    }
    g_interruptControllers = controllers;
}

// Checks which operations and which IDs a line controller can have. Runs without
// any other controller.
static void
__TestLineCreation(void)
{
    const struct InterruptLineOperations enableOnly = { .SetEnabled = __TestLinesSetEnabled };
    struct InterruptLineOperations       operations;
    struct __TestLines                   lines = { 0 };
    InterruptLineSourceIdentity_t        identity = { .Version = 1, .Line = 2 };
    int                                  systemLine = 0;
    uuid_t                               id = 0xdead;

    // All eight ways to give the one-shot operations. Only none and all three
    // are accepted.
    for (unsigned int given = 0; given < 8; given++) {
        operations = enableOnly;
        operations.CheckOneShot = (given & 1U) ? __TestLinesCheckOneShot : NULL;
        operations.Mask = (given & 2U) ? __TestLinesMask : NULL;
        operations.Unmask = (given & 4U) ? __TestLinesMask : NULL;
        __CreateLines(5, 0, 8, &operations, &lines, given == 0 || given == 7 ? OS_EOK : OS_EINVALPARAMS);
        __RestoreControllers(NULL);
    }

    g_active = 1;
    __CreateLines(5, 0, 8, &enableOnly, &lines, OS_EINVALPARAMS);
    g_active = 0;

    // Two controllers with ID 0 and lines of their own, such as an I/O APIC with
    // ID 0 and another one. A third one can't take their lines.
    __CreateLines(UUID_INVALID, 0, 24, &enableOnly, &lines, OS_EOK);
    __CreateLines(UUID_INVALID, 24, 24, &enableOnly, &lines, OS_EOK);
    __CreateLines(UUID_INVALID, 47, 2, &enableOnly, &lines, OS_EBUSY);
    __CreateLines(7, 23, 1, &enableOnly, &lines, OS_EBUSY);
    // Firmware can give two I/O APICs the same ID. Both work, as each is found by
    // its lines.
    __CreateLines(7, 48, 8, &enableOnly, &lines, OS_EOK);
    __CreateLines(7, 56, 8, &enableOnly, &lines, OS_EOK);
    CHECK(InterruptControllerLookupByLine(55)->Line.InterruptLineBase == 48);
    CHECK(InterruptControllerLookupByLine(56)->Line.InterruptLineBase == 56);
    CHECK(InterruptControllerLookupByLine(23)->Line.InterruptLineBase == 0);
    CHECK(InterruptControllerLookupByLine(24)->Line.InterruptLineBase == 24);

    // A Device Tree identity never finds a controller with ID 0. The GSIV of a
    // line does, as it names no controller.
    g_fixedLineRule = TestFixedLineX86;
    CHECK(__ResolveLineSource(&identity, &id) == OS_EINVALPARAMS && id == 0xdead);
    identity = (InterruptLineSourceIdentity_t) {
        .Version = 2, .Kind = InterruptLineSourceGsiv, .Line = 26,
        .AcpiConform = INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_FIXED
    };
    CHECK(__ResolveLineSource(&identity, &id) == OS_EOK && id == UUID_INVALID);

    // A line of each controller with ID 7 can be reserved by that ID.
    CHECK(InterruptLineSourceValidate(7, 50, &systemLine) == OS_EOK && systemLine == 50);
    CHECK(InterruptLineSourceValidate(7, 60, &systemLine) == OS_EOK && systemLine == 60);
    g_fixedLineRule = TestFixedLineRefused;

    // A controller with line numbers of its own is searched by its ID. It must
    // have one, and no other controller can have the same, in both orders.
    operations = enableOnly;
    operations.Resolve = __TestLinesResolve;
    __CreateLines(UUID_INVALID, 64, 8, &operations, &lines, OS_EINVALPARAMS);
    __CreateLines(7, 64, 8, &operations, &lines, OS_EEXISTS);
    __CreateLines(8, 64, 8, &operations, &lines, OS_EOK);
    __CreateLines(8, 72, 8, &operations, &lines, OS_EEXISTS);
    __CreateLines(8, 72, 8, &enableOnly, &lines, OS_EEXISTS);
    __RestoreControllers(NULL);
}

// Reserves a system line for a kernel handler and returns its routing.
static InterruptControllerResource_t
__ReserveRoutedLine(
    int          systemLine,
    unsigned int flags,
    uuid_t*      idOut)
{
    InterruptDescriptor_t         descriptor = { .Line = systemLine, .Pin = INTERRUPT_NONE };
    InterruptControllerResource_t resource;
    SystemInterrupt_t*            entry;

    CHECK(InterruptReserve(&descriptor, flags, idOut) == OS_EOK);
    entry = InterruptGet(*idOut);
    CHECK(entry != NULL);
    resource = entry->Routing;
    InterruptPut(entry);
    return resource;
}

// Three controllers side by side: 6 and 7 use system line numbers, as two I/O
// APICs with 24 pins do, and 9 has line numbers of its own. The first line of 7
// is 24, so line 2 named at each of them tells the two rules apart.
static void
__TestLineNumbers(void)
{
    const struct InterruptLineOperations system = {
        .SetEnabled = __TestLinesSetEnabled, .Release = __TestLinesRelease,
        .CheckOneShot = __TestLinesCheckOneShot, .Mask = __TestLinesMask, .Unmask = __TestLinesMask
    };
    const struct InterruptLineOperations own = {
        .Resolve = __TestLinesResolve, .SetEnabled = __TestLinesSetEnabled
    };
    SystemInterruptController_t*  controllers = g_interruptControllers;
    InterruptResourceTable_t      resources = { .Handler = __CountHandler };
    struct __TestLines            first = { 0 };
    struct __TestLines            second = { .CheckStatus = OS_EOK };
    struct __TestLines            third = { .FirstSlot = 100 };
    InterruptDescriptor_t         descriptor = { .Pin = INTERRUPT_NONE };
    InterruptControllerResource_t resource;
    SystemInterrupt_t*            entry;
    InterruptMessage_t            message;
    int                          systemLine = 0;
    uuid_t                        id;
    uuid_t                        shared;

    // A message has no line of a controller, whatever its backend stores.
    g_messageVectors = 2;
    CHECK(__ReserveTestMessage(g_testMessageDomain, 0, INTERRUPT_KERNEL, &id, &message) == OS_EOK);
    entry = InterruptGet(id);
    CHECK(entry != NULL && entry->Routing.ControllerLine == INTERRUPT_NONE);
    InterruptPut(entry);
    CHECK(InterruptRelease(id, 0) == OS_EOK);
    g_messageVectors = 0;

    g_interruptControllers = NULL;
    __TestLineCreation();
    __CreateLines(6, 0, 24, &system, &first, OS_EOK);
    __CreateLines(7, 24, 24, &system, &second, OS_EOK);
    __CreateLines(9, 48, 16, &own, &third, OS_EOK);

    // Line 2 is a system line at 6 and 7, and only 6 has it. At 9 it is the
    // third line. The architecture check runs for 6 and 7 alone.
    g_fixedLineRule = TestFixedLineX86;
    CHECK(InterruptLineSourceValidate(6, 2, &systemLine) == OS_EOK && systemLine == 2);
    CHECK(InterruptLineSourceValidate(7, 2, &systemLine) == OS_ENOTSUPPORTED && systemLine == 2);
    CHECK(InterruptLineSourceValidate(7, 26, &systemLine) == OS_EOK && systemLine == 26);
    CHECK(InterruptLineSourceValidate(9, 2, &systemLine) == OS_EOK && systemLine == 50);
    CHECK(InterruptLineSourceValidate(9, 50, &systemLine) == OS_EINVALPARAMS && systemLine == 50);
    g_fixedLineRule = TestFixedLineRefused;
    CHECK(InterruptLineSourceValidate(7, 26, &systemLine) == OS_ENOTSUPPORTED && systemLine == 50);
    CHECK(InterruptLineSourceValidate(9, 3, &systemLine) == OS_EOK && systemLine == 51);

    // The architecture gives the slot of a line of 7. Two users share the line:
    // one release for each, but one enable and one disable for both.
    g_testResolveIndex = g_testIndex;
    resource = __ReserveRoutedLine(26, INTERRUPT_KERNEL, &id);
    CHECK(resource.TableIndex == g_testIndex && resource.Line == 26 && resource.ControllerLine == 2);
    CHECK(resource.Controller == InterruptControllerLookupByLine(26) && second.ResolveCalls == 0);
    resource = __ReserveRoutedLine(26, INTERRUPT_KERNEL, &shared);
    CHECK(InterruptBind(id, &resources, NULL) == OS_EOK && InterruptBind(shared, &resources, NULL) == OS_EOK);
    CHECK(InterruptSetEnabled(id, 1) == OS_EOK && InterruptSetEnabled(shared, 1) == OS_EOK);
    CHECK(second.EnableCalls == 1 && second.LastControllerLine == 2 && second.LastLine == 26);
    CHECK(InterruptUnregister(id) == OS_EOK);
    CHECK(second.DisableCalls == 0 && second.ReleaseCalls == 1);
    CHECK(InterruptUnregister(shared) == OS_EOK);
    CHECK(second.EnableCalls == 1 && second.DisableCalls == 1 && second.ReleaseCalls == 2);

    // Controller 9 gives the slot, and it has no Release operation.
    g_failResolve = 1;
    resource = __ReserveRoutedLine(50, INTERRUPT_KERNEL, &id);
    CHECK(resource.TableIndex == 102 && resource.Line == 50 && resource.ControllerLine == 2);
    CHECK(third.ResolveCalls == 1 && third.LastControllerLine == 2);
    CHECK(InterruptUnregister(id) == OS_EOK);
    CHECK(third.ReleaseCalls == 0 && second.ReleaseCalls == 2 && first.ReleaseCalls == 0);
    g_failResolve = 0;

    // The architecture moves line 3 to line 27, so the line of the controller
    // is counted after that.
    g_resolvedLine = 27;
    resource = __ReserveRoutedLine(3, INTERRUPT_KERNEL, &id);
    CHECK(resource.Line == 27 && resource.ControllerLine == 3 && resource.Controller->Id == 7);
    CHECK(InterruptUnregister(id) == OS_EOK);
    CHECK(second.ReleaseCalls == 3 && first.ReleaseCalls == 0);
    g_resolvedLine = INTERRUPT_NONE;

    // A software interrupt has no controller, also when its line has one.
    resource = __ReserveRoutedLine(26, INTERRUPT_KERNEL | INTERRUPT_SOFT, &id);
    CHECK(resource.Controller == NULL && resource.ControllerLine == INTERRUPT_NONE);
    CHECK(InterruptUnregister(id) == OS_EOK);
    CHECK(second.ReleaseCalls == 3);

    // The controller decides on a one-shot line with CheckOneShot. One without
    // the one-shot operations has no such line. A refusal is undone.
    resource = __ReserveRoutedLine(26, INTERRUPT_ONESHOT, &id);
    CHECK(second.CheckCalls == 1 && second.LastControllerLine == 2);
    CHECK(InterruptUnregister(id) == OS_EOK && second.ReleaseCalls == 4);
    second.CheckStatus = OS_ENOTSUPPORTED;
    descriptor.Line = 26;
    CHECK(InterruptReserve(&descriptor, INTERRUPT_ONESHOT, &id) == OS_ENOTSUPPORTED);
    CHECK(second.CheckCalls == 2 && second.ReleaseCalls == 5);
    descriptor.Line = 50;
    __CaptureDiagnostics("controller 9 of line 50 can't mask a line", OSSYSLOGLEVEL_WARNING);
    CHECK(InterruptReserve(&descriptor, INTERRUPT_ONESHOT, &id) == OS_ENOTSUPPORTED);
    CHECK(g_matchingDiagnostics == 1);
    g_captureDiagnostics = 0;

    __RestoreControllers(controllers);
    __CheckEmpty();
    puts("Line numbers: slots from the controller or the architecture, lines counted from the first line, "
         "one-shot operations all or none, IDs and ranges without conflicts passed");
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
    __TestLineNumbers();
    puts("Cascade controllers: creation conflicts, lines counted from the controller, no GIC check, "
         "one call per reserve, enable, disable and release, independent lines, failed enable and "
         "failed release kept for retry passed");
}
