// Run the five functions of kernel/include/arch/interrupts.h of one architecture
// against a model of the CPU's interrupt mask. irqstate_test.py builds the file
// once for each architecture:
//   TEST_ARM64  the functions of kernel/arch/aarch64/interrupts/interrupts.c, cut
//               out of the file, with a call into the model for each of their
//               five accesses to DAIF
//   TEST_X86    kernel/arch/x86/interrupts/irqstate.c, with a model of the
//               assembly functions __cli, __sti and __getflags
// The mask of AArch64 has four bits. The model keeps the other three in view, as
// only the IRQ bit may ever change.
#include <arch/interrupts.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#define CHECK(condition) do { if (!(condition)) { \
    printf("line %d: %s\n", __LINE__, #condition); exit(1); \
} } while (0)

#if defined(TEST_ARM64)

// DAIF: debug, SError, IRQ and FIQ masks in bits 9 to 6. DAIFSet and DAIFClr take
// the same four bits as bits 3 to 0.
#define ARM64_DAIF_IRQ      2
#define ARM64_DAIF_IRQ_MASK (1U << 7)
#define OTHER_BITS         (0x3c0U & ~ARM64_DAIF_IRQ_MASK)

static uint64_t g_daif;

static uint64_t
__ReadDaif(void)
{
    return g_daif;
}

static void
__WriteDaif(
    _In_ uint64_t value)
{
    g_daif = value;
}

static void
__SetDaif(
    _In_ unsigned int bits)
{
    g_daif |= (uint64_t)bits << 6;
}

static void
__ClearDaif(
    _In_ unsigned int bits)
{
    g_daif &= ~((uint64_t)bits << 6);
}

#include IRQSTATE_SOURCE

static void
__SetHardware(
    _In_ int      enabled,
    _In_ unsigned others)
{
    g_daif = (enabled ? 0 : ARM64_DAIF_IRQ_MASK) | others;
}

static int
__HardwareEnabled(void)
{
    return !(g_daif & ARM64_DAIF_IRQ_MASK);
}

static unsigned
__HardwareOthers(void)
{
    return (unsigned)(g_daif & ~(uint64_t)ARM64_DAIF_IRQ_MASK);
}

#elif defined(TEST_X86)

// EFLAGS: bit 9 is the interrupt flag. The other bits stand for the rest of the
// flags.
#define FLAGS_INTERRUPT (1U << 9)
#define OTHER_BITS     0xD5U

static unsigned g_flags;

#include IRQSTATE_SOURCE

void
__cli(void)
{
    g_flags &= ~FLAGS_INTERRUPT;
}

void
__sti(void)
{
    g_flags |= FLAGS_INTERRUPT;
}

reg_t
__getflags(void)
{
    return g_flags;
}

static void
__SetHardware(
    _In_ int      enabled,
    _In_ unsigned others)
{
    g_flags = (enabled ? FLAGS_INTERRUPT : 0) | others;
}

static int
__HardwareEnabled(void)
{
    return (g_flags & FLAGS_INTERRUPT) != 0;
}

static unsigned
__HardwareOthers(void)
{
    return g_flags & ~FLAGS_INTERRUPT;
}

#else
#error "Build with TEST_ARM64 or TEST_X86"
#endif

// The mask must be as given, and ArchIrqStateIsDisabled must agree with it.
static void
__CheckHardware(
    _In_ int      enabled,
    _In_ unsigned others)
{
    CHECK(__HardwareEnabled() == enabled && __HardwareOthers() == others);
    CHECK(ArchIrqStateIsDisabled() == !enabled);
    CHECK(__HardwareEnabled() == enabled && __HardwareOthers() == others);
}

// Saves the state in one situation and restores it in another. Interrupts must be
// as they were at the save, and every other bit as it was before the restore.
static void
__CheckRestore(
    _In_ int      savedEnabled,
    _In_ unsigned savedOthers,
    _In_ int      currentEnabled,
    _In_ unsigned currentOthers)
{
    irqstate_t state;
    irqstate_t previous;

    __SetHardware(savedEnabled, savedOthers);
    state = ArchIrqStateSave();
    __CheckHardware(savedEnabled, savedOthers);

    __SetHardware(currentEnabled, currentOthers);
    previous = ArchIrqStateRestore(state);
    __CheckHardware(savedEnabled, currentOthers);

    // The answer of the restore brings the state before it back.
    ArchIrqStateRestore(previous);
    __CheckHardware(currentEnabled, currentOthers);

    // Disable and enable answer a state that can be restored as well.
    state = ArchIrqStateDisable();
    __CheckHardware(0, currentOthers);
    ArchIrqStateRestore(state);
    __CheckHardware(currentEnabled, currentOthers);
    state = ArchIrqStateEnable();
    __CheckHardware(1, currentOthers);
    ArchIrqStateRestore(state);
    __CheckHardware(currentEnabled, currentOthers);
}

int
main(void)
{
    for (int saved = 0; saved <= 1; saved++) {
        for (int current = 0; current <= 1; current++) {
            __CheckRestore(saved, 0, current, 0);
            __CheckRestore(saved, OTHER_BITS, current, OTHER_BITS);
            __CheckRestore(saved, 0, current, OTHER_BITS);
            __CheckRestore(saved, OTHER_BITS, current, 0);
        }
    }
#if defined(TEST_ARM64)
    puts("AArch64 interrupt state: only the IRQ mask is saved and restored passed");
#else
    puts("x86 interrupt state: only the interrupt flag is saved and restored passed");
#endif
    return 0;
}
