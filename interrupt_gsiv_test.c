// Checks the two production versions of ArchInterruptResolveGsiv, the hook
// that turns an ACPI interrupt (a GSIV and the flags of its descriptor) into
// a line (docs/acpi-device-bus-design.md, D18):
//   GSIV_TEST_ARM64  kernel/arch/aarch64/interrupts/interrupt-gsiv.c
//   GSIV_TEST_X86    kernel/arch/x86/interrupts/gsiv.c, and with it
//                    ArchInterruptTranslateLine and ArchInterruptGetSoftwareRange
//                    in kernel/arch/x86/interrupts/api.c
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
#include <string.h>

#include GSIV_SOURCE
#if defined(GSIV_TEST_X86)
#include API_SOURCE
#endif

#define CHECK(value) do { if (!(value)) { printf("line %d: %s\n", __LINE__, #value); exit(1); } } while (0)

#define FIXED   (INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_FIXED)
#define LEVEL   INTERRUPT_ACPICONFORM_TRIGGERMODE
#define LOW     INTERRUPT_ACPICONFORM_POLARITY
#define SHARED  INTERRUPT_ACPICONFORM_SHAREABLE
// The line comes from a legacy descriptor (IRQ or IRQNoFlags).
#define ISA     INTERRUPT_ACPICONFORM_ISA_IRQ

// The warnings since the start of the test, and the text of the last one.
static int  g_warnings;
static char g_warning[200];

void
LogAppendMessage(
    enum OSSysLogLevel level,
    const char*        format, ...)
{
    va_list arguments;

    if (level != OSSYSLOGLEVEL_WARNING) {
        return;
    }
    va_start(arguments, format);
    vsnprintf(g_warning, sizeof(g_warning), format, arguments);
    va_end(arguments);
    g_warnings++;
}

// No line has these flags.
#define UNTOUCHED 0xA5A50000U

// Resolves one GSIV and checks the answer: the line and the flags the line will have.
// Both must stay as they were when the hook refuses. A refusal logs one warning, and an
// accepted GSIV none, also when its flags change.
static void
__CheckFlags(
    uint32_t     gsiv,
    unsigned int flags,
    oserr_t      expected,
    int          expectedLine,
    unsigned int expectedFlags)
{
    int          line = -7;
    unsigned int flagsOut = UNTOUCHED;
    int          warnings = g_warnings;
    oserr_t      status;

    status = ArchInterruptResolveGsiv(gsiv, flags, &line, &flagsOut);
    if (status != expected) {
        printf("GSIV %u flags 0x%x answered %u, expected %u\n", gsiv, flags, status, expected);
        exit(1);
    }
    CHECK(g_warnings == warnings + (status == OS_EOK ? 0 : 1));
    if (status != OS_EOK) {
        CHECK(line == -7 && flagsOut == UNTOUCHED);
        return;
    }
    if (line != expectedLine || flagsOut != expectedFlags) {
        printf("GSIV %u flags 0x%x gave line %d flags 0x%x, expected line %d flags 0x%x\n",
               gsiv, flags, line, flagsOut, expectedLine, expectedFlags);
        exit(1);
    }

    // The device manager reserves with the returned flags, so they must be accepted for
    // the same GSIV and must not change again.
    status = ArchInterruptResolveGsiv(gsiv, flagsOut, &line, &flagsOut);
    CHECK(status == OS_EOK && line == expectedLine && flagsOut == expectedFlags);
    CHECK(g_warnings == warnings);
}

// Resolves a GSIV whose line keeps the flags of the descriptor.
static void
__Check(
    uint32_t     gsiv,
    unsigned int flags,
    oserr_t      expected,
    int          expectedLine)
{
    __CheckFlags(gsiv, flags, expected, expectedLine, flags);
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

    // There are no ISA IRQs. The flag is refused for an SPI and for a number that an
    // ISA IRQ can have.
    __Check(164, FIXED | ISA, OS_EINVALPARAMS, 0);
    __Check(164, FIXED | LEVEL | LOW | ISA, OS_EINVALPARAMS, 0);
    __Check(4, FIXED | ISA, OS_EINVALPARAMS, 0);
    puts("GSIV on AArch64: SPIs and extended SPIs, table slots, active low and ISA IRQs refused passed");
    return 0;
}

#elif defined(GSIV_TEST_X86)

static struct __X86InterruptOverride g_overrides[5];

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

// Whether the boot CPU has AMD Zen cores.
static int g_zen;

int
CpuIsAmdZen(void)
{
    return g_zen;
}

// A line without a table index is refused, and so is one that an override moves to
// such a line. Nothing of the caller changes then.
static void
__CheckLinesWithoutIndex(void)
{
    const int    lines = INTERRUPT_PHYSICAL_END - INTERRUPT_PHYSICAL_BASE;
    const int    refused[] = { lines, INTERRUPT_NONE, -5, 7 };
    int          line = lines - 1;
    unsigned int conform = FIXED | LOW;
    uint32_t     tableIndex = 0xdead;

    CHECK(ArchInterruptTranslateLine(&line, &conform, &tableIndex) == OS_EOK);
    CHECK(line == lines - 1 && conform == (FIXED | LOW) && tableIndex == INTERRUPT_PHYSICAL_END - 1);

    tableIndex = 0xdead;
    for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
        line = refused[i];
        CHECK(ArchInterruptTranslateLine(&line, &conform, &tableIndex) == OS_EINVALPARAMS);
        CHECK(line == refused[i] && conform == (FIXED | LOW) && tableIndex == 0xdead);
    }
}

// The kernel hands out the vectors after the ones of the lines, and none of those that
// the architecture uses itself.
static void
__CheckSoftwareRange(void)
{
    uint32_t first = 0xdead;
    uint32_t count = 0xdead;

    ArchInterruptGetSoftwareRange(&first, &count);
    CHECK(first == INTERRUPT_SOFTWARE_BASE && first >= INTERRUPT_PHYSICAL_END);
    CHECK(count == 16 && first + count == INTERRUPT_SOFTWARE_END);
    CHECK(INTERRUPT_SCHEDULER < first && INTERRUPT_LVTERROR < first);
}

// Resolves the GSIV, then translates the same number as a reservation does.
// Both must give the same line and the same flags, with the trigger and the
// polarity of the override. Fixed and shared stay as given. A reservation with the
// flags of the resolve is checked too. It gives them again and logs nothing.
static void
__CheckReserved(
    uint32_t     gsiv,
    unsigned int flags,
    int          expectedLine,
    unsigned int expectedFlags)
{
    int          line = (int)gsiv;
    unsigned int conform = flags;
    uint32_t     tableIndex = 0;
    int          resolvedLine = -7;
    unsigned int resolved = UNTOUCHED;
    int          warnings;

    __CheckFlags(gsiv, flags, OS_EOK, expectedLine, expectedFlags);
    CHECK(ArchInterruptResolveGsiv(gsiv, flags, &resolvedLine, &resolved) == OS_EOK);
    CHECK(ArchInterruptTranslateLine(&line, &conform, &tableIndex) == OS_EOK);
    CHECK(line == resolvedLine && conform == resolved);
    if (line != expectedLine || conform != expectedFlags) {
        printf("IRQ %u flags 0x%x was reserved as line %d flags 0x%x, expected line %d flags 0x%x\n",
               gsiv, flags, line, conform, expectedLine, expectedFlags);
        exit(1);
    }
    CHECK(tableIndex == INTERRUPT_PHYSICAL_BASE + (uint32_t)expectedLine);

    line = (int)gsiv;
    warnings = g_warnings;
    CHECK(ArchInterruptTranslateLine(&line, &resolved, &tableIndex) == OS_EOK);
    CHECK(line == expectedLine && resolved == expectedFlags && g_warnings == warnings);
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

// Reserves a line whose trigger and polarity the kernel replaces. One warning must name
// the IRQ and what its descriptor says.
static void
__CheckReplaced(
    uint32_t     gsiv,
    unsigned int flags,
    const char*  descriptor)
{
    char text[100];
    int  warnings = g_warnings;

    __CheckReserved(gsiv, flags, (int)gsiv, flags & ~(LEVEL | LOW));
    CHECK(g_warnings == warnings + 1);
    snprintf(text, sizeof(text), "IRQ %u says %s, but edge, active high is used", gsiv, descriptor);
    CHECK(strstr(g_warning, text) != NULL);
}

// Reserves a line that keeps its flags. Nothing is logged then.
static void
__CheckKept(
    uint32_t     gsiv,
    unsigned int flags)
{
    int warnings = g_warnings;

    __CheckReserved(gsiv, flags, (int)gsiv, flags);
    CHECK(g_warnings == warnings);
}

// The rule for a legacy descriptor (IRQ or IRQNoFlags). The table of overrides has
// entries for the IRQs 0, 5, 7 and 9.
static void
__CheckLegacyDescriptors(void)
{
    int warnings;

    // Without an override the line is edge, active high, the default of the ISA bus.
    // The other flags stay.
    __CheckReplaced(4, FIXED | ISA | LEVEL | LOW, "level, active low");
    __CheckReplaced(4, FIXED | ISA | LEVEL | SHARED, "level, active high");
    __CheckReplaced(15, FIXED | ISA | LOW, "edge, active low");
    __CheckReplaced(1, FIXED | ISA | LOW, "edge, active low");
    __CheckReplaced(12, FIXED | ISA | LEVEL | LOW, "level, active low");
    g_interruptMode = InterruptMode_APICX2;
    __CheckReplaced(4, FIXED | ISA | LEVEL | LOW, "level, active low");
    g_interruptMode = InterruptMode_APIC;

    // A descriptor that says the same already changes nothing.
    __CheckKept(4, FIXED | ISA);
    __CheckKept(12, FIXED | ISA | SHARED);

    // An Interrupt() descriptor is used as it is, also for the number of an ISA IRQ.
    __CheckKept(4, FIXED | LEVEL | LOW);
    __CheckKept(1, FIXED | LOW);

    // An override gives the line, the trigger and the polarity. It logs nothing.
    warnings = g_warnings;
    __CheckReserved(5, FIXED | ISA | LOW, 21, FIXED | ISA | LEVEL);
    __CheckReserved(9, FIXED | ISA, 9, FIXED | ISA | LEVEL | LOW);
    __CheckReserved(0, FIXED | ISA | LEVEL | LOW, 2, FIXED | ISA);
    CHECK(g_warnings == warnings);

    // The PIC gets what the descriptor says. The hook still refuses the triggers that it
    // does not have.
    g_interruptMode = InterruptMode_PIC;
    __CheckKept(4, FIXED | ISA | LEVEL | LOW);
    __CheckKept(9, FIXED | ISA | LEVEL | LOW);
    __Check(4, FIXED | ISA | LEVEL, OS_ENOTSUPPORTED, 0);
    __Check(4, FIXED | ISA | LOW, OS_ENOTSUPPORTED, 0);
    g_interruptMode = InterruptMode_APIC;

    // ISA IRQs end at 15.
    __Check(15, FIXED | ISA, OS_EOK, 15);
    __Check(16, FIXED | ISA, OS_EINVALPARAMS, 0);
    __Check(23, FIXED | ISA | LEVEL | LOW, OS_EINVALPARAMS, 0);
    __Check(16, FIXED, OS_EOK, 16);
}

// An AMD Zen CPU keeps the descriptor of the PS/2 lines, IRQ 1 and IRQ 12, and of no
// other one. An override still wins.
static void
__CheckZen(void)
{
    g_zen = 1;
    __CheckKept(1, FIXED | ISA | LOW);
    __CheckKept(12, FIXED | ISA | LEVEL | LOW);
    __CheckReplaced(3, FIXED | ISA | LOW, "edge, active low");
    __CheckReplaced(4, FIXED | ISA | LEVEL | LOW, "level, active low");

    // The override of IRQ 5 goes to IRQ 1, and then to IRQ 12.
    g_overrides[2].SourceLine = 1;
    __CheckReserved(1, FIXED | ISA | LOW, 21, FIXED | ISA | LEVEL);
    __CheckReplaced(5, FIXED | ISA | LOW, "edge, active low");
    g_overrides[2].SourceLine = 12;
    __CheckReserved(12, FIXED | ISA | LOW, 21, FIXED | ISA | LEVEL);
    g_overrides[2].SourceLine = 5;
    g_zen = 0;
}

// Resolves the GSIVs 0 to 23 with every set of flags, in every mode and on both kinds of
// CPU. An accepted GSIV must give what X86InterruptApplyOverride gives, and the returned
// flags must give themselves again. A resolve logs nothing when it accepts.
static void
__CheckEveryResolve(void)
{
    const InterruptMode_t modes[] = { InterruptMode_APIC, InterruptMode_APICX2, InterruptMode_PIC };
    unsigned int          accepted = 0;
    unsigned int          flags;
    unsigned int          resolved;
    unsigned int          reserved;
    int                   resolvedLine;
    int                   reservedLine;
    int                   warnings;

    for (size_t mode = 0; mode < sizeof(modes) / sizeof(modes[0]); mode++) {
        for (uint32_t i = 0; i < 2 * 24 * 16; i++) {
            const uint32_t gsiv = (i / 16) % 24;

            g_interruptMode = modes[mode];
            g_zen = (int)(i / (24 * 16));
            flags = FIXED | ((i & 1) ? LEVEL : 0) | ((i & 2) ? LOW : 0) | ((i & 4) ? SHARED : 0) | ((i & 8) ? ISA : 0);
            warnings = g_warnings;
            if (ArchInterruptResolveGsiv(gsiv, flags, &resolvedLine, &resolved) != OS_EOK) {
                continue;
            }
            accepted++;
            CHECK(g_warnings == warnings);

            reservedLine = (int)gsiv;
            reserved = flags;
            X86InterruptApplyOverride(&reservedLine, &reserved);
            CHECK(reservedLine == resolvedLine && reserved == resolved);

            warnings = g_warnings;
            reservedLine = (int)gsiv;
            X86InterruptApplyOverride(&reservedLine, &reserved);
            CHECK(reservedLine == resolvedLine && reserved == resolved && g_warnings == warnings);
            CHECK(ArchInterruptResolveGsiv(gsiv, resolved, &resolvedLine, &reserved) == OS_EOK);
            CHECK(reservedLine == resolvedLine && reserved == resolved && g_warnings == warnings);
        }
    }
    g_interruptMode = InterruptMode_APIC;
    g_zen = 0;

    // With an I/O APIC only the ISA flag above IRQ 15 is refused: 24 * 16 - 8 * 8 = 320 are
    // accepted. The PIC refuses half of them. Two CPUs, and two modes with an I/O APIC.
    CHECK(accepted == 2 * (2 * 320 + 160));
}

int
main(void)
{
    // Without overrides a GSIV is the line, with the descriptor's flags.
    __Check(20, FIXED | LEVEL | LOW | SHARED, OS_EOK, 20);
    __Check(0, FIXED, OS_EOK, 0);

    // The MADT of a PC: IRQ 0 goes to GSI 2 edge high, IRQ 9 (the SCI) is
    // level low. One entry is unused (SourceLine -1). The last one names a line
    // without a table index.
    g_overrides[0] = (struct __X86InterruptOverride) { .SourceLine = 0, .DestinationLine = 2, .OverrideFlags = 0 };
    g_overrides[1] = (struct __X86InterruptOverride) { .SourceLine = 9, .DestinationLine = 9, .OverrideFlags = LEVEL | LOW };
    g_overrides[2] = (struct __X86InterruptOverride) { .SourceLine = 5, .DestinationLine = 21, .OverrideFlags = LEVEL };
    g_overrides[3] = (struct __X86InterruptOverride) { .SourceLine = -1, .DestinationLine = 0, .OverrideFlags = 0 };
    g_overrides[4] = (struct __X86InterruptOverride) {
        .SourceLine = 7, .DestinationLine = INTERRUPT_PHYSICAL_END - INTERRUPT_PHYSICAL_BASE, .OverrideFlags = LEVEL
    };
    g_interruptOverrides = g_overrides;
    g_interruptOverrideCount = 5;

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
    __CheckLegacyDescriptors();
    __CheckZen();
    __CheckEveryResolve();

    __CheckLinesWithoutIndex();
    __CheckSoftwareRange();

    // Lines are int in the kernel.
    __Check(0x80000000U, FIXED, OS_EINVALPARAMS, 0);
    __Check(0x7FFFFFFFU, FIXED, OS_EOK, 0x7FFFFFFF);
    puts("GSIV on x86: identity, MADT overrides, the same line and flags when it is reserved, every trigger with an I/O APIC, two with the PIC, legacy descriptors, lines without a table index, software interrupts passed");
    return 0;
}

#else
#error "Build with GSIV_TEST_ARM64 or GSIV_TEST_X86"
#endif
