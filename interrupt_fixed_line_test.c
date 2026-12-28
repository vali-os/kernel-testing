// Checks the x86 version of InterruptValidateFixedLine
// (kernel/arch/x86/interrupts/api.c), the hook that tells which numbers can
// be fixed device lines (docs/acpi-device-bus-design.md, stage B3). A fixed
// x86 line is the GSIV that firmware gives, before any MADT override, and it
// must have a physical vector: 0 to INTERRUPT_PHYSICAL_END -
// INTERRUPT_PHYSICAL_BASE - 1. It also checks X86InterruptLineToTableIndex
// (kernel/arch/x86/interrupts/lock/include/x86/interrupt_lines.h), which knows that range.
// interrupt_gsiv_test.py builds it with
// FIXED_LINE_SOURCE naming the file, so it can build mutated copies. Only
// this hook is used. The linker drops the rest of api.c, so its other
// calls need no fakes.
#include FIXED_LINE_SOURCE
#include <stdio.h>
#include <stdlib.h>

#define CHECK(value) do { if (!(value)) { printf("line %d: %s\n", __LINE__, #value); exit(1); } } while (0)

int
main(void)
{
    const int lines = INTERRUPT_PHYSICAL_END - INTERRUPT_PHYSICAL_BASE;

    // ISA IRQs, the GSIs of the first I/O APIC, and the last line that has
    // a physical vector.
    CHECK(ArchInterruptValidateFixedLine(0) == OS_EOK);
    CHECK(ArchInterruptValidateFixedLine(1) == OS_EOK);
    CHECK(ArchInterruptValidateFixedLine(12) == OS_EOK);
    CHECK(ArchInterruptValidateFixedLine(23) == OS_EOK);
    CHECK(ArchInterruptValidateFixedLine(lines - 1) == OS_EOK);
    // No vector, or a negative number from a large unsigned value.
    CHECK(ArchInterruptValidateFixedLine(lines) == OS_EINVALPARAMS);
    CHECK(ArchInterruptValidateFixedLine(1020) == OS_EINVALPARAMS);
    CHECK(ArchInterruptValidateFixedLine(-1) == OS_EINVALPARAMS);
    CHECK(ArchInterruptValidateFixedLine(-2147483647 - 1) == OS_EINVALPARAMS);

    CHECK(X86InterruptLineToTableIndex(0) == INTERRUPT_PHYSICAL_BASE);
    CHECK(X86InterruptLineToTableIndex(lines - 1) == INTERRUPT_PHYSICAL_END - 1);
    CHECK(X86InterruptLineToTableIndex(lines) == INTERRUPT_NONE);
    CHECK(X86InterruptLineToTableIndex(-1) == INTERRUPT_NONE);
    CHECK(X86InterruptLineToTableIndex(-2147483647 - 1) == INTERRUPT_NONE);
    CHECK(X86InterruptLineToTableIndex(2147483647) == INTERRUPT_NONE);
    printf("x86 fixed lines: ISA IRQs and GSIs with a physical vector, nothing else passed\n");
    return 0;
}
