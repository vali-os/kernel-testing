// Checks the two production versions of ArchInterruptResolveGsiv, the hook
// that turns an ACPI interrupt (a GSIV and the flags of its descriptor) into
// a line (docs/acpi-device-bus-design.md, D18):
//   GSIV_TEST_ARM64  kernel/arch/aarch64/common/interrupt-gsiv.c
//   GSIV_TEST_X86    kernel/arch/x86/interrupts/gsiv.c
// interrupt_gsiv_test.py builds one binary per hook, with GSIV_SOURCE naming
// the file, which lets it build mutated copies. The shared part of the
// resolve (kernel/components/ic.c) is checked by interrupt_registration_test.c.
// Only the hook brings the kernel headers of its architecture, so the
// AArch64 build does not mix them with the x86 ones of the host.
#include <os/types/interrupt.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>

#include GSIV_SOURCE

#define CHECK(value) do { if (!(value)) { printf("line %d: %s\n", __LINE__, #value); exit(1); } } while (0)

#define FIXED   (INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_FIXED)
#define LEVEL   INTERRUPT_ACPICONFORM_TRIGGERMODE
#define LOW     INTERRUPT_ACPICONFORM_POLARITY
#define SHARED  INTERRUPT_ACPICONFORM_SHAREABLE

void
LogAppendMessage(
    enum OSSysLogLevel level,
    const char*        format, ...)
{
    (void)level;
    (void)format;
}

// Resolves one GSIV and checks the answer. The outputs must stay as they
// were when the hook refuses.
static void
__Check(
    uint32_t     gsiv,
    unsigned int flags,
    oserr_t      expected,
    int          expectedLine,
    unsigned int expectedFlags)
{
    int          line = -7;
    unsigned int flagsOut = 0xdead;
    oserr_t      status;

    status = ArchInterruptResolveGsiv(gsiv, flags, &line, &flagsOut);
    if (status != expected) {
        printf("GSIV %u flags 0x%x answered %u, expected %u\n", gsiv, flags, status, expected);
        exit(1);
    }
    if (status != OS_EOK) {
        CHECK(line == -7 && flagsOut == 0xdead);
        return;
    }
    if (line != expectedLine || flagsOut != expectedFlags) {
        printf("GSIV %u flags 0x%x gave line %d flags 0x%x, expected line %d flags 0x%x\n",
               gsiv, flags, line, flagsOut, expectedLine, expectedFlags);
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
    // The line is the GSIV, and the flags stay as given: level high, rising
    // edge, shared, an extended SPI (4147, as on the Zenbook).
    __Check(164, FIXED | LEVEL, OS_EOK, 164, FIXED | LEVEL);
    __Check(165, FIXED, OS_EOK, 165, FIXED);
    __Check(4147, FIXED | SHARED, OS_EOK, 4147, FIXED | SHARED);
    __Check(32, FIXED | LEVEL | SHARED, OS_EOK, 32, FIXED | LEVEL | SHARED);
    __Check(1019, FIXED, OS_EOK, 1019, FIXED);
    __Check(4096, FIXED, OS_EOK, 4096, FIXED);
    __Check(5119, FIXED, OS_EOK, 5119, FIXED);

    // SGIs, PPIs, special IDs and the IDs between the ranges are no SPIs.
    __Check(0, FIXED, OS_EINVALPARAMS, 0, 0);
    __Check(31, FIXED, OS_EINVALPARAMS, 0, 0);
    __Check(1020, FIXED, OS_EINVALPARAMS, 0, 0);
    __Check(4095, FIXED, OS_EINVALPARAMS, 0, 0);
    __Check(5120, FIXED, OS_EINVALPARAMS, 0, 0);
    __Check(0x80000000U, FIXED, OS_EINVALPARAMS, 0, 0);

    // An SPI this GIC has no table slot for.
    g_extendedSlots = 64;
    g_classicSlots = 512;
    __Check(4160, FIXED, OS_EINVALPARAMS, 0, 0);
    __Check(600, FIXED, OS_EINVALPARAMS, 0, 0);
    __Check(4159, FIXED, OS_EOK, 4159, FIXED);
    __Check(511, FIXED, OS_EOK, 511, FIXED);

    // Active low, level or edge, can't be told to the GIC.
    __Check(164, FIXED | LEVEL | LOW, OS_ENOTSUPPORTED, 0, 0);
    __Check(164, FIXED | LOW, OS_ENOTSUPPORTED, 0, 0);
    __Check(4147, FIXED | LOW | SHARED, OS_ENOTSUPPORTED, 0, 0);
    puts("GSIV on AArch64: SPIs and extended SPIs, table slots, active low refused passed");
    return 0;
}

#elif defined(GSIV_TEST_X86)

static SystemMachine_t           g_machine;
static SystemInterruptOverride_t g_overrides[4];

SystemMachine_t*
GetMachine(void)
{
    return &g_machine;
}

int
main(void)
{
    // Without overrides a GSIV is the line, with the descriptor's flags.
    __Check(20, FIXED | LEVEL | LOW | SHARED, OS_EOK, 20, FIXED | LEVEL | LOW | SHARED);
    __Check(0, FIXED, OS_EOK, 0, FIXED);

    // The MADT of a PC: IRQ 0 goes to GSI 2 edge high, IRQ 9 (the SCI) is
    // level low. One entry is unused (SourceLine -1).
    g_overrides[0] = (SystemInterruptOverride_t) { .SourceLine = 0, .DestinationLine = 2, .OverrideFlags = 0 };
    g_overrides[1] = (SystemInterruptOverride_t) { .SourceLine = 9, .DestinationLine = 9, .OverrideFlags = LEVEL | LOW };
    g_overrides[2] = (SystemInterruptOverride_t) { .SourceLine = 5, .DestinationLine = 21, .OverrideFlags = LEVEL };
    g_overrides[3] = (SystemInterruptOverride_t) { .SourceLine = -1, .DestinationLine = 0, .OverrideFlags = 0 };
    g_machine.Overrides = g_overrides;
    g_machine.NumberOfOverrides = 4;

    // The override gives the pin, the trigger and the polarity. Present,
    // fixed and shared stay as the descriptor gives them.
    __Check(0, FIXED | LEVEL | LOW | SHARED, OS_EOK, 2, FIXED | SHARED);
    __Check(9, FIXED, OS_EOK, 9, FIXED | LEVEL | LOW);
    __Check(5, FIXED | LOW, OS_EOK, 21, FIXED | LEVEL);
    // Active low is fine on an I/O APIC, and GSIs without an override stay.
    __Check(4, FIXED | LOW, OS_EOK, 4, FIXED | LOW);
    __Check(23, FIXED | LEVEL | LOW | SHARED, OS_EOK, 23, FIXED | LEVEL | LOW | SHARED);

    // Lines are int in the kernel.
    __Check(0x80000000U, FIXED, OS_EINVALPARAMS, 0, 0);
    __Check(0x7FFFFFFFU, FIXED, OS_EOK, 0x7FFFFFFF, FIXED);
    puts("GSIV on x86: identity, MADT overrides with their flags, active low accepted passed");
    return 0;
}

#else
#error "Build with GSIV_TEST_ARM64 or GSIV_TEST_X86"
#endif
