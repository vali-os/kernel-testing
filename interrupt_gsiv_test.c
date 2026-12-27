// Checks the two production versions of ArchInterruptResolveGsiv, the hook
// that turns an ACPI interrupt (a GSIV and the flags of its descriptor) into
// a line (docs/acpi-device-bus-design.md, D18):
//   GSIV_TEST_ARM64  kernel/arch/aarch64/interrupts/interrupt-gsiv.c
//   GSIV_TEST_X86    kernel/arch/x86/interrupts/gsiv.c, and with it
//                    ArchInterruptResolve in kernel/arch/x86/interrupts/api.c
// interrupt_gsiv_test.py builds one binary per hook, with GSIV_SOURCE and
// API_SOURCE naming the files, which lets it build mutated copies. The shared
// part of the resolve (kernel/interrupts/controller/line.c) is checked by
// interrupt_registration_test.c.
// Only the hook brings the kernel headers of its architecture, so the
// AArch64 build does not mix them with the x86 ones of the host.
#include <os/types/interrupt.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>

#include GSIV_SOURCE
#if defined(GSIV_TEST_X86)
#include API_SOURCE
#endif

#define CHECK(value) do { if (!(value)) { printf("line %d: %s\n", __LINE__, #value); exit(1); } } while (0)

#define FIXED   (INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_FIXED)
#define LEVEL   INTERRUPT_ACPICONFORM_TRIGGERMODE
#define LOW     INTERRUPT_ACPICONFORM_POLARITY
#define SHARED  INTERRUPT_ACPICONFORM_SHAREABLE

// The warnings since the start of the test.
static int g_warnings;

void
LogAppendMessage(
    enum OSSysLogLevel level,
    const char*        format, ...)
{
    (void)format;
    if (level == OSSYSLOGLEVEL_WARNING) {
        g_warnings++;
    }
}

// Resolves one GSIV and checks the answer. The line must stay as it was when
// the hook refuses. A refusal logs one warning, and an accepted GSIV none.
static void
__Check(
    uint32_t     gsiv,
    unsigned int flags,
    oserr_t      expected,
    int          expectedLine)
{
    int     line = -7;
    int     warnings = g_warnings;
    oserr_t status;

    status = ArchInterruptResolveGsiv(gsiv, flags, &line);
    if (status != expected) {
        printf("GSIV %u flags 0x%x answered %u, expected %u\n", gsiv, flags, status, expected);
        exit(1);
    }
    CHECK(g_warnings == warnings + (status == OS_EOK ? 0 : 1));
    if (status != OS_EOK) {
        CHECK(line == -7);
        return;
    }
    if (line != expectedLine) {
        printf("GSIV %u flags 0x%x gave line %d, expected line %d\n", gsiv, flags, line, expectedLine);
        exit(1);
    }
}

#if defined(GSIV_TEST_ARM64)

// The GIC of the test: classic IDs below g_classicSlots and extended SPIs
// 4096 to 4096 + g_extendedSlots have table slots.
static unsigned int g_classicSlots = 1020;
static unsigned int g_extendedSlots = 1024;

bool
Arm64GicHasTableSlot(
    unsigned int interruptId)
{
    return interruptId < g_classicSlots || (interruptId >= 4096 && interruptId - 4096 < g_extendedSlots);
}

int
main(void)
{
    // The line is the GSIV: level high, rising edge, shared, an extended SPI
    // (4147, as on the Zenbook).
    __Check(164, FIXED | LEVEL, OS_EOK, 164);
    __Check(165, FIXED, OS_EOK, 165);
    __Check(4147, FIXED | SHARED, OS_EOK, 4147);
    __Check(32, FIXED | LEVEL | SHARED, OS_EOK, 32);
    __Check(1019, FIXED, OS_EOK, 1019);
    __Check(4096, FIXED, OS_EOK, 4096);
    __Check(5119, FIXED, OS_EOK, 5119);

    // SGIs, PPIs, special IDs and the IDs between the ranges are no SPIs.
    __Check(0, FIXED, OS_EINVALPARAMS, 0);
    __Check(31, FIXED, OS_EINVALPARAMS, 0);
    __Check(1020, FIXED, OS_EINVALPARAMS, 0);
    __Check(4095, FIXED, OS_EINVALPARAMS, 0);
    __Check(5120, FIXED, OS_EINVALPARAMS, 0);
    __Check(0x80000000U, FIXED, OS_EINVALPARAMS, 0);

    // An SPI this GIC has no table slot for.
    g_extendedSlots = 64;
    g_classicSlots = 512;
    __Check(4160, FIXED, OS_EINVALPARAMS, 0);
    __Check(600, FIXED, OS_EINVALPARAMS, 0);
    __Check(4159, FIXED, OS_EOK, 4159);
    __Check(511, FIXED, OS_EOK, 511);

    // Active low, level or edge, can't be told to the GIC.
    __Check(164, FIXED | LEVEL | LOW, OS_ENOTSUPPORTED, 0);
    __Check(164, FIXED | LOW, OS_ENOTSUPPORTED, 0);
    __Check(4147, FIXED | LOW | SHARED, OS_ENOTSUPPORTED, 0);
    puts("GSIV on AArch64: SPIs and extended SPIs, table slots, active low refused passed");
    return 0;
}

#elif defined(GSIV_TEST_X86)

static struct __X86InterruptOverride g_overrides[4];

void*
kmalloc(
    size_t size)
{
    return malloc(size);
}

unsigned int
ConvertAcpiFlagsToConformFlags(
    uint16_t intiFlags,
    int      source)
{
    (void)source;
    return intiFlags;
}

static InterruptMode_t g_interruptMode = InterruptMode_APIC;

InterruptMode_t
GetApicInterruptMode(void)
{
    return g_interruptMode;
}

// The candidates of the last call, and the position of the one to pick. A line
// that firmware fixes to a device is never picked from a list.
static int g_candidates[16];
static int g_candidateCount;
static int g_leastLoadedCalls;
static int g_pickCandidate;

int
InterruptGetLeastLoaded(
    int interruptVectors[],
    int count)
{
    CHECK(count >= 0 && count <= 16);
    g_leastLoadedCalls++;
    g_candidateCount = count;
    for (int i = 0; i < count; i++) {
        g_candidates[i] = interruptVectors[i];
    }
    return g_pickCandidate < count ? interruptVectors[g_pickCandidate] : INTERRUPT_NONE;
}

// Reserves one of count candidate lines, 40 and up, as the HPET does. Every
// candidate must be offered with its vector, and only those. The last one is
// picked.
static void
__CheckCandidates(
    int count)
{
    InterruptDescriptor_t descriptor = { .Line = INTERRUPT_NONE, .Pin = INTERRUPT_NONE };
    uuid_t                tableIndex = 0xdead;
    int                   calls = g_leastLoadedCalls;

    for (int i = 0; i < INTERRUPT_MAXVECTORS; i++) {
        // An entry after the end of the list must not be read.
        descriptor.Vectors[i] = i < count ? 40 + i : (i == count ? INTERRUPT_NONE : 70);
    }
    g_pickCandidate = count > 0 ? count - 1 : 0;
    if (count == 0) {
        CHECK(ArchInterruptResolve(&descriptor, INTERRUPT_VECTOR, &tableIndex) == OS_EBUSY);
        CHECK(tableIndex == 0xdead);
    } else {
        CHECK(ArchInterruptResolve(&descriptor, INTERRUPT_VECTOR, &tableIndex) == OS_EOK);
        CHECK(descriptor.Line == 40 + count - 1);
        CHECK(tableIndex == INTERRUPT_PHYSICAL_BASE + (uuid_t)descriptor.Line);
    }
    CHECK(g_leastLoadedCalls == calls + 1 && g_candidateCount == count);
    for (int i = 0; i < count; i++) {
        CHECK(g_candidates[i] == INTERRUPT_PHYSICAL_BASE + 40 + i);
    }

    // Every candidate is taken.
    g_pickCandidate = INTERRUPT_MAXVECTORS;
    tableIndex = 0xdead;
    CHECK(ArchInterruptResolve(&descriptor, INTERRUPT_VECTOR, &tableIndex) == OS_EBUSY && tableIndex == 0xdead);
}

// A line without a table index is left out of the candidates, and is refused when it
// is named.
static void
__CheckLinesWithoutIndex(void)
{
    const int             lines = INTERRUPT_PHYSICAL_END - INTERRUPT_PHYSICAL_BASE;
    InterruptDescriptor_t descriptor = {
        .Line = INTERRUPT_NONE, .Pin = INTERRUPT_NONE, .Vectors = { lines, 41, -5, lines - 1, INTERRUPT_NONE }
    };
    uuid_t                tableIndex = 0xdead;

    g_pickCandidate = 1;
    CHECK(ArchInterruptResolve(&descriptor, INTERRUPT_VECTOR, &tableIndex) == OS_EOK);
    CHECK(g_candidateCount == 2 && g_candidates[0] == INTERRUPT_PHYSICAL_BASE + 41);
    CHECK(g_candidates[1] == INTERRUPT_PHYSICAL_END - 1);
    CHECK(descriptor.Line == lines - 1 && tableIndex == INTERRUPT_PHYSICAL_END - 1);

    tableIndex = 0xdead;
    descriptor.Line = lines;
    CHECK(ArchInterruptResolve(&descriptor, 0, &tableIndex) == OS_EINVALPARAMS && tableIndex == 0xdead);
    descriptor.Line = -5;
    CHECK(ArchInterruptResolve(&descriptor, 0, &tableIndex) == OS_EINVALPARAMS && tableIndex == 0xdead);
}

// Resolves the GSIV, then reserves the same number as InterruptReserve does.
// Both must give the same line. The reservation also applies the trigger and
// the polarity of the override. Fixed and shared stay as given.
static void
__CheckReserved(
    uint32_t     gsiv,
    unsigned int flags,
    int          expectedLine,
    unsigned int expectedFlags)
{
    InterruptDescriptor_t descriptor = { .Line = (int)gsiv, .Pin = INTERRUPT_NONE, .AcpiConform = flags };
    uuid_t                tableIndex = UUID_INVALID;

    __Check(gsiv, flags, OS_EOK, expectedLine);
    CHECK(ArchInterruptResolve(&descriptor, 0, &tableIndex) == OS_EOK);
    if (descriptor.Line != expectedLine || descriptor.AcpiConform != expectedFlags) {
        printf("IRQ %u flags 0x%x was reserved as line %d flags 0x%x, expected line %d flags 0x%x\n",
               gsiv, flags, descriptor.Line, descriptor.AcpiConform, expectedLine, expectedFlags);
        exit(1);
    }
    CHECK(tableIndex == INTERRUPT_PHYSICAL_BASE + (uuid_t)expectedLine);
}

// The PIC only has edge, active high and level, active low. The hook refuses the
// other two. An I/O APIC takes all four.
static void
__CheckPicTriggers(void)
{
    __Check(4, FIXED, OS_EOK, 4);
    __Check(4, FIXED | LOW, OS_EOK, 4);
    __Check(4, FIXED | LEVEL, OS_EOK, 4);
    __Check(4, FIXED | LEVEL | LOW, OS_EOK, 4);

    g_interruptMode = InterruptMode_PIC;
    __Check(4, FIXED | SHARED, OS_EOK, 4);
    __Check(4, FIXED | LEVEL | LOW | SHARED, OS_EOK, 4);
    __Check(4, FIXED | LEVEL, OS_ENOTSUPPORTED, 0);
    __Check(4, FIXED | LOW, OS_ENOTSUPPORTED, 0);
    g_interruptMode = InterruptMode_APIC;
}

int
main(void)
{
    // Without overrides a GSIV is the line, with the descriptor's flags.
    __Check(20, FIXED | LEVEL | LOW | SHARED, OS_EOK, 20);
    __Check(0, FIXED, OS_EOK, 0);

    // The MADT of a PC: IRQ 0 goes to GSI 2 edge high, IRQ 9 (the SCI) is
    // level low. One entry is unused (SourceLine -1).
    g_overrides[0] = (struct __X86InterruptOverride) { .SourceLine = 0, .DestinationLine = 2, .OverrideFlags = 0 };
    g_overrides[1] = (struct __X86InterruptOverride) { .SourceLine = 9, .DestinationLine = 9, .OverrideFlags = LEVEL | LOW };
    g_overrides[2] = (struct __X86InterruptOverride) { .SourceLine = 5, .DestinationLine = 21, .OverrideFlags = LEVEL };
    g_overrides[3] = (struct __X86InterruptOverride) { .SourceLine = -1, .DestinationLine = 0, .OverrideFlags = 0 };
    g_interruptOverrides = g_overrides;
    g_interruptOverrideCount = 4;

    // The override gives the pin, and the reservation its trigger and
    // polarity.
    __CheckReserved(0, FIXED | LEVEL | LOW | SHARED, 2, FIXED | SHARED);
    __CheckReserved(9, FIXED, 9, FIXED | LEVEL | LOW);
    __CheckReserved(5, FIXED | LOW, 21, FIXED | LEVEL);
    // Active low is fine on an I/O APIC, and GSIs without an override stay.
    __CheckReserved(4, FIXED | LOW, 4, FIXED | LOW);
    __CheckReserved(23, FIXED | LEVEL | LOW | SHARED, 23, FIXED | LEVEL | LOW | SHARED);

    // X86InterruptApplyOverride must preserve the fixed and shared bits, and set
    // the present bit when the caller has no description of the line. A line
    // without an override stays undescribed.
    {
        int          line = 0;
        unsigned int flags = FIXED | LEVEL | LOW | SHARED;

        X86InterruptApplyOverride(&line, &flags);
        CHECK(line == 2 && flags == (FIXED | SHARED));

        line = 9;
        flags = FIXED | SHARED;
        X86InterruptApplyOverride(&line, &flags);
        CHECK(line == 9 && flags == (FIXED | SHARED | LEVEL | LOW));

        line = 0;
        flags = 0;
        X86InterruptApplyOverride(&line, &flags);
        CHECK(line == 2 && flags == INTERRUPT_ACPICONFORM_PRESENT);

        line = 4;
        flags = 0;
        X86InterruptApplyOverride(&line, &flags);
        CHECK(line == 4 && flags == 0);
    }
    __CheckPicTriggers();

    CHECK(g_leastLoadedCalls == 0);

    // A full list has no INTERRUPT_NONE at its end.
    __CheckCandidates(INTERRUPT_MAXVECTORS);
    __CheckCandidates(INTERRUPT_MAXVECTORS - 1);
    __CheckCandidates(3);
    __CheckCandidates(0);
    __CheckLinesWithoutIndex();

    // Lines are int in the kernel.
    __Check(0x80000000U, FIXED, OS_EINVALPARAMS, 0);
    __Check(0x7FFFFFFFU, FIXED, OS_EOK, 0x7FFFFFFF);
    puts("GSIV on x86: identity, MADT overrides, the same line when it is reserved, every trigger with an I/O APIC, two with the PIC, candidate lines passed");
    return 0;
}

#else
#error "Build with GSIV_TEST_ARM64 or GSIV_TEST_X86"
#endif
