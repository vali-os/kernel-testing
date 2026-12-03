// Check the device tree decode of GIC interrupt specifiers in deviced
// (services/deviced/firmware/bindings/gic.c). The tree reader is replaced by
// a stub, so only the cell decoding is tested here.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <firmware/tree/resources.h>

#include "../../services/deviced/firmware/bindings/gic.c"

#define CHECK(value) do { if (!(value)) { printf("line %d: %s\n", __LINE__, #value); exit(1); } } while (0)

static unsigned int g_warnings;

void
OSSysLogWrite(
    enum OSSysLogLevel level,
    const char*        format,
    ...)
{
    (void)format;
    if (level == OSSYSLOGLEVEL_WARNING) {
        g_warnings++;
    }
}

int
FdtCompatible(
    const struct FdtNode* node,
    const char*           compatible)
{
    (void)node;
    return !strcmp(compatible, "arm,gic-v3");
}

static void
__WriteCells(
    uint8_t* cells,
    uint32_t type,
    uint32_t number,
    uint32_t trigger)
{
    const uint32_t values[] = {type, number, trigger};

    for (int i = 0; i < 3; i++) {
        cells[i * 4] = (uint8_t)(values[i] >> 24);
        cells[i * 4 + 1] = (uint8_t)(values[i] >> 16);
        cells[i * 4 + 2] = (uint8_t)(values[i] >> 8);
        cells[i * 4 + 3] = (uint8_t)values[i];
    }
}

// Decode one specifier and return its line, or -1 if it was refused. A
// refused specifier must leave the output unchanged and log a warning.
static int
__Decode(
    uint32_t type,
    uint32_t number,
    uint32_t trigger)
{
    struct FdtResources resources = { .Phandle = 7, .InterruptCells = 3, .IsInterruptController = 1 };
    struct FdtInterrupt interrupt = { .Controller = 0xdead, .Line = -2, .Flags = 0xdead };
    uint8_t             cells[12];
    unsigned int        warnings = g_warnings;

    __WriteCells(cells, type, number, trigger);
    if (FdtGicInterrupt(&resources, cells, &interrupt) != OS_EOK) {
        CHECK(interrupt.Controller == 0xdead && interrupt.Line == -2 && interrupt.Flags == 0xdead);
        CHECK(g_warnings == warnings + 1);
        return -1;
    }
    CHECK(interrupt.Controller == 7);
    return interrupt.Line;
}

int
main(void)
{
    struct FdtResources resources = { .Phandle = 7, .InterruptCells = 3, .IsInterruptController = 1 };
    struct FdtInterrupt interrupt;
    uint8_t             cells[12];

    // Require an interrupt-controller node before decoding cells.
    resources.IsInterruptController = 0;
    CHECK(FdtGicInterrupt(&resources, cells, &interrupt) == OS_ENOTSUPPORTED);
    resources.IsInterruptController = 1;

    // Classic SPIs: numbers 0..987 are GIC IDs 32..1019.
    CHECK(__Decode(0, 0, FdtGicTriggerLevelHigh) == 32);
    CHECK(__Decode(0, 987, FdtGicTriggerLevelHigh) == 1019);
    CHECK(__Decode(0, 988, FdtGicTriggerLevelHigh) == -1);
    CHECK(__Decode(0, 4064, FdtGicTriggerLevelHigh) == -1);

    // Extended SPIs (type 2): numbers 0..1023 are GIC IDs 4096..5119.
    CHECK(__Decode(2, 0, FdtGicTriggerRisingEdge) == 4096);
    CHECK(__Decode(2, 5, FdtGicTriggerLevelHigh) == 4101);
    CHECK(__Decode(2, 1023, FdtGicTriggerLevelLow) == 5119);
    CHECK(__Decode(2, 1024, FdtGicTriggerLevelHigh) == -1);
    CHECK(__Decode(2, UINT32_MAX, FdtGicTriggerLevelHigh) == -1);

    // PPIs, extended PPIs and unknown types are refused, and so are bad
    // triggers for any type.
    CHECK(__Decode(1, 5, FdtGicTriggerLevelHigh) == -1);
    CHECK(__Decode(3, 5, FdtGicTriggerLevelHigh) == -1);
    CHECK(__Decode(4, 5, FdtGicTriggerLevelHigh) == -1);
    CHECK(__Decode(2, 5, 3) == -1);
    CHECK(__Decode(0, 5, 0) == -1);

    // Flags follow the trigger for extended SPIs as for classic ones.
    __WriteCells(cells, 2, 5, FdtGicTriggerLevelLow);
    CHECK(FdtGicInterrupt(&resources, cells, &interrupt) == OS_EOK);
    CHECK(interrupt.Flags == (INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_FIXED |
        INTERRUPT_ACPICONFORM_SHAREABLE | INTERRUPT_ACPICONFORM_TRIGGERMODE | INTERRUPT_ACPICONFORM_POLARITY));
    puts("GIC binding: classic and extended SPIs decoded, PPIs and out-of-range numbers refused passed");
    return 0;
}
