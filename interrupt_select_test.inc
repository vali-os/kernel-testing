// The choice of the table slot for a line or a software interrupt
// (InterruptSelectRoute in kernel/interrupts/core/select.c), and what the
// controller layer does for the one that was picked (InterruptControllerResolve).
//
// The architecture is the model of g_modelLines: line n has slot
// __TEST_MODEL_LINE_SLOT + n, and one line can have an override. Controllers 6
// (lines 0 to 23) and 7 (lines 24 to 47) leave the slot to it. Controller 9 has
// lines 48 to 63 and gives the slots 100 to 115 itself. Lines 64 to 95 have a slot
// and no controller. Higher lines have no slot.

#define __TEST_LEVEL (INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_TRIGGERMODE)

// Makes a line look busier with count shared reservations of a kernel handler.
static void
__LoadLine(
    int     line,
    int     count,
    uuid_t* idsOut)
{
    InterruptDescriptor_t descriptor;

    for (int i = 0; i < count; i++) {
        descriptor = (InterruptDescriptor_t) { .Line = line, .Pin = INTERRUPT_NONE };
        CHECK(InterruptReserve(&descriptor, INTERRUPT_KERNEL, &idsOut[i]) == OS_EOK);
    }
}

static void
__UnloadLines(
    const uuid_t* ids,
    int           count)
{
    for (int i = 0; i < count; i++) {
        CHECK(InterruptUnregister(ids[i]) == OS_EOK);
    }
}

// Reserves one of count lines, and checks which one it is and that the caller and
// the reservation both know it. expected is INTERRUPT_NONE when no line is left.
// The refusal is one warning, and a line that is left out is never an error.
static void
__CheckCandidates(
    const int*   lines,
    int          count,
    int          expected,
    unsigned int expectedConform)
{
    InterruptDescriptor_t descriptor = {
        .Line = INTERRUPT_NONE, .Pin = INTERRUPT_NONE, .AcpiConform = INTERRUPT_ACPICONFORM_SHAREABLE
    };
    SystemInterrupt_t*    entry;
    uuid_t                id;

    for (int i = 0; i < INTERRUPT_MAXVECTORS; i++) {
        // An entry after the end of the list must not be read. Line 23 is free.
        descriptor.Vectors[i] = i < count ? lines[i] : (i == count ? INTERRUPT_NONE : 23);
    }

    __CaptureDiagnostics("lines in the list can be reserved", OSSYSLOGLEVEL_WARNING);
    if (expected == INTERRUPT_NONE) {
        CHECK(InterruptReserve(&descriptor, INTERRUPT_KERNEL | INTERRUPT_VECTOR, &id) == OS_EBUSY);
        CHECK(id == UUID_INVALID && descriptor.Line == INTERRUPT_NONE);
        CHECK(descriptor.AcpiConform == INTERRUPT_ACPICONFORM_SHAREABLE);
        CHECK(g_matchingDiagnostics == 1 && g_problemDiagnostics == 1);
        g_captureDiagnostics = 0;
        return;
    }

    CHECK(InterruptReserve(&descriptor, INTERRUPT_KERNEL | INTERRUPT_VECTOR, &id) == OS_EOK);
    CHECK(g_problemDiagnostics == 0);
    g_captureDiagnostics = 0;
    CHECK(descriptor.Line == expected && descriptor.AcpiConform == expectedConform);
    entry = InterruptGet(id);
    CHECK(entry != NULL && entry->Routing.Line == expected && entry->Routing.AcpiConform == expectedConform);
    CHECK(entry->Routing.Controller == InterruptControllerLookupByLine(expected));
    InterruptPut(entry);
    CHECK(InterruptUnregister(id) == OS_EOK);
}

static void
__TestSoftwareSelection(void)
{
    InterruptDescriptor_t         descriptor = { .Line = 97, .Pin = INTERRUPT_NONE, .Vectors = { 10, INTERRUPT_NONE } };
    const unsigned int            flags = INTERRUPT_KERNEL | INTERRUPT_SOFT;
    InterruptControllerResource_t resource;
    uuid_t                        ids[8];
    uuid_t                        id;
    unsigned int                  translates = g_translateCalls;

    // A fixed index, which the range does not have to hold.
    CHECK(InterruptReserve(&descriptor, flags | INTERRUPT_EXCLUSIVE, &ids[0]) == OS_EOK);
    CHECK(LOWORD(ids[0]) == 97 && descriptor.Line == 97);
    CHECK(InterruptReserve(&descriptor, flags | INTERRUPT_EXCLUSIVE, &id) == OS_EBUSY);
    CHECK(InterruptUnregister(ids[0]) == OS_EOK);
    descriptor.Line = MAX_SUPPORTED_INTERRUPTS;
    CHECK(InterruptReserve(&descriptor, flags, &id) == OS_EINVALPARAMS && id == UUID_INVALID);

    // Without an index each exclusive one gets the next free slot of the range. The
    // descriptor keeps asking for any, so it can be used again.
    descriptor.Line = INTERRUPT_NONE;
    for (unsigned int i = 0; i < __TEST_SOFTWARE_COUNT; i++) {
        CHECK(InterruptReserve(&descriptor, flags | INTERRUPT_EXCLUSIVE, &ids[i]) == OS_EOK);
        CHECK(LOWORD(ids[i]) == __TEST_SOFTWARE_FIRST + i && descriptor.Line == INTERRUPT_NONE);
    }
    __CaptureDiagnostics("none of the 4 software interrupts from table index 8 is free", OSSYSLOGLEVEL_WARNING);
    CHECK(InterruptReserve(&descriptor, flags, &id) == OS_EBUSY && id == UUID_INVALID);
    CHECK(g_matchingDiagnostics == 1 && g_problemDiagnostics == 1);
    g_captureDiagnostics = 0;
    CHECK(InterruptUnregister(ids[2]) == OS_EOK);
    CHECK(InterruptReserve(&descriptor, flags, &ids[2]) == OS_EOK && LOWORD(ids[2]) == __TEST_SOFTWARE_FIRST + 2);
    __UnloadLines(ids, __TEST_SOFTWARE_COUNT);

    // Shared ones go to the slot with the fewest reservations: 2, 1, 0 and 1.
    for (int i = 0; i < 4; i++) {
        descriptor.Line = (int)__TEST_SOFTWARE_FIRST + (const int[]) { 0, 0, 1, 3 }[i];
        CHECK(InterruptReserve(&descriptor, flags, &ids[i]) == OS_EOK);
    }
    descriptor.Line = INTERRUPT_NONE;
    CHECK(InterruptReserve(&descriptor, flags, &ids[4]) == OS_EOK && LOWORD(ids[4]) == __TEST_SOFTWARE_FIRST + 2);
    CHECK(InterruptReserve(&descriptor, flags, &ids[5]) == OS_EOK && LOWORD(ids[5]) == __TEST_SOFTWARE_FIRST + 1);
    __UnloadLines(ids, 6);

    // A list of lines is for hardware lines only, and a message never comes here.
    __CaptureDiagnostics("a software interrupt can't have a list of lines", OSSYSLOGLEVEL_WARNING);
    CHECK(InterruptReserve(&descriptor, flags | INTERRUPT_VECTOR, &id) == OS_EINVALPARAMS && id == UUID_INVALID);
    CHECK(g_matchingDiagnostics == 1);
    descriptor.Line = 10;
    __CaptureDiagnostics("a message has no line to resolve", OSSYSLOGLEVEL_ERROR);
    CHECK(InterruptSelectRoute(&descriptor, INTERRUPT_KERNEL | INTERRUPT_MSI, &resource) == OS_EINVALPARAMS);
    CHECK(InterruptSelectRoute(&descriptor, INTERRUPT_KERNEL | INTERRUPT_MSI | INTERRUPT_VECTOR, &resource) ==
          OS_EINVALPARAMS);
    CHECK(g_matchingDiagnostics == 2 && g_problemDiagnostics == 2);
    g_captureDiagnostics = 0;
    CHECK(g_translateCalls == translates);
}

static void
__TestCandidateSelection(
    struct __TestLines* own)
{
    const int    full[INTERRUPT_MAXVECTORS] = { 10, 11, 12, 13, 14, 15, 16, 17 };
    uuid_t       ids[INTERRUPT_MAXVECTORS + 2];
    unsigned int resolves;
    unsigned int releases;

    // The first one of equal slots, the last one of a full list, and no line
    // after the end of a shorter list.
    __CheckCandidates(full, INTERRUPT_MAXVECTORS, 10, INTERRUPT_ACPICONFORM_SHAREABLE);
    for (int i = 0; i < INTERRUPT_MAXVECTORS - 1; i++) {
        __LoadLine(full[i], 1, &ids[i]);
    }
    __CheckCandidates(full, INTERRUPT_MAXVECTORS, 17, INTERRUPT_ACPICONFORM_SHAREABLE);
    __CheckCandidates(full, 3, 10, INTERRUPT_ACPICONFORM_SHAREABLE);
    __CheckCandidates(full, 0, INTERRUPT_NONE, 0);
    __UnloadLines(ids, INTERRUPT_MAXVECTORS - 1);

    // Line 5 is routed to line 20, whose slot has two reservations. The bare slot
    // of line 5 is free, but no interrupt arrives there.
    g_overrideSource = 5;
    g_overrideLine = 20;
    g_overrideFlags = __TEST_LEVEL;
    __LoadLine(20, 2, &ids[0]);
    __LoadLine(6, 1, &ids[2]);
    __CheckCandidates((const int[]) { 5, 6 }, 2, 6, INTERRUPT_ACPICONFORM_SHAREABLE);
    __UnloadLines(ids, 2);
    // Now line 20 is free. The caller gets it with the flags of the override.
    __CheckCandidates((const int[]) { 6, 5 }, 2, 20, __TEST_LEVEL);
    __UnloadLines(&ids[2], 1);
    g_overrideSource = INTERRUPT_NONE;

    // Line 96 and -5 have no slot, and line 70 has no controller. Line 11 is busy, but
    // it is the only one that works.
    __LoadLine(11, 2, ids);
    __CheckCandidates((const int[]) { 96, 11, -5, 70 }, 4, 11, INTERRUPT_ACPICONFORM_SHAREABLE);
    __CheckCandidates((const int[]) { 96, -5, 70 }, 3, INTERRUPT_NONE, 0);
    __UnloadLines(ids, 2);

    // A slot with an exclusive reservation can't be picked.
    {
        InterruptDescriptor_t descriptor = { .Line = 10, .Pin = INTERRUPT_NONE };

        CHECK(InterruptReserve(&descriptor, INTERRUPT_KERNEL | INTERRUPT_EXCLUSIVE, &ids[0]) == OS_EOK);
        __CheckCandidates((const int[]) { 10, 12 }, 2, 12, INTERRUPT_ACPICONFORM_SHAREABLE);
        __CheckCandidates((const int[]) { 10 }, 1, INTERRUPT_NONE, 0);
        CHECK(InterruptUnregister(ids[0]) == OS_EOK);
    }

    // Lines of a controller that gives the slots itself. Each Resolve gets one
    // Release: at once for a line that was not picked, and at the end for the other.
    __LoadLine(50, 1, ids);
    resolves = own->ResolveCalls;
    releases = own->ReleaseCalls;
    __CheckCandidates((const int[]) { 50, 51 }, 2, 51, INTERRUPT_ACPICONFORM_SHAREABLE);
    CHECK(own->ResolveCalls == resolves + 2 && own->ReleaseCalls == releases + 2);
    CHECK(own->LastControllerLine == 3);
    __CheckCandidates((const int[]) { 51, 50 }, 2, 51, INTERRUPT_ACPICONFORM_SHAREABLE);
    CHECK(own->ResolveCalls == resolves + 4 && own->ReleaseCalls == releases + 4);
    CHECK(own->LastControllerLine == 3);
    __UnloadLines(ids, 1);
}

// One line: the slot comes from its controller, or from the architecture when the
// controller gives none. The architecture is not asked for the first kind.
static void
__TestSingleLine(
    struct __TestLines* own)
{
    unsigned int                  resolves = own->ResolveCalls;
    unsigned int                  translates = g_translateCalls;
    InterruptControllerResource_t resource;
    uuid_t                        id;

    resource = __ReserveRoutedLine(50, INTERRUPT_KERNEL, &id);
    CHECK(resource.TableIndex == 102 && resource.Controller->Id == 9);
    CHECK(own->ResolveCalls == resolves + 1 && g_translateCalls == translates);
    CHECK(InterruptUnregister(id) == OS_EOK);

    resource = __ReserveRoutedLine(26, INTERRUPT_KERNEL, &id);
    CHECK(resource.TableIndex == __TEST_MODEL_LINE_SLOT + 26 && resource.Controller->Id == 7);
    CHECK(own->ResolveCalls == resolves + 1 && g_translateCalls == translates + 1);
    CHECK(InterruptUnregister(id) == OS_EOK);
}

static void
__TestRouteSelection(void)
{
    const struct InterruptLineOperations system = { .SetEnabled = __TestLinesSetEnabled };
    const struct InterruptLineOperations own = {
        .Resolve = __TestLinesResolve, .SetEnabled = __TestLinesSetEnabled, .Release = __TestLinesRelease
    };
    SystemInterruptController_t* controllers = g_interruptControllers;
    struct __TestLines           systemLines = { 0 };
    struct __TestLines           ownLines = { .FirstSlot = 100 };

    g_interruptControllers = NULL;
    __CreateLines(6, 0, 24, &system, &systemLines, OS_EOK);
    __CreateLines(7, 24, 24, &system, &systemLines, OS_EOK);
    __CreateLines(9, 48, 16, &own, &ownLines, OS_EOK);
    g_modelLines = 1;

    __TestSoftwareSelection();
    __TestCandidateSelection(&ownLines);
    __TestSingleLine(&ownLines);

    g_modelLines = 0;
    __RestoreControllers(controllers);
    __CheckEmpty();
    puts("Route selection: fixed and free software interrupts, the least loaded line of a list after its routing, "
         "lines that can't be used left out, one release for each resolve passed");
}
