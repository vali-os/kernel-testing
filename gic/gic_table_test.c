// Check which GIC IDs may have a handler in the interrupt table (their table
// index is the ID). Built once for generic AArch64 and once with
// __OSCONFIG_RPI, where there are no extended SPIs and no LPIs, and the table
// indexes from 1024 belong to the Pi 4 MSI controller.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <log.h>
#include <arm64/gic.h>
#include <arm64/gic-ids.h>
#include "../../kernel/arch/aarch64/interrupts/line-table.h"

void
LogAppendMessage(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format,
    ...)
{
    (void)level;
    (void)format;
}

static oserr_t
__SetLayout(
    _In_ unsigned int interruptCount,
    _In_ unsigned int extendedCount,
    _In_ unsigned int lpiCount)
{
    struct Arm64GicInterruptCounts counts = {
        .InterruptCount = interruptCount,
        .ExtendedCount  = extendedCount,
        .LpiCount       = lpiCount
    };

    return Arm64GicTableInitialize(&counts);
}

// The table index of a GIC ID is the ID itself, so a check is all there is.
static int
__HasSlot(
    _In_ unsigned int interruptId)
{
    return Arm64GicHasTableSlot(interruptId) ? 1 : 0;
}

// Every ID that may have a handler is a valid table index, and no other ID
// below twice the LPI start passes. LPIs start at ID 8192.
static void
__CheckOnlyReported(
    _In_ unsigned int interruptCount,
    _In_ unsigned int extendedCount,
    _In_ unsigned int lpiCount)
{
    unsigned int id;
    int          expected;

    for (id = 0; id < 2 * 8192U; id++) {
        expected = id < interruptCount ||
            (id >= INTERRUPT_EXTENDED_SPI_BASE && id - INTERRUPT_EXTENDED_SPI_BASE < extendedCount) ||
            (id >= 8192U && id - 8192U < lpiCount);
        assert(__HasSlot(id) == expected);
        if (expected) {
            assert(id < MAX_SUPPORTED_INTERRUPTS);
        }
    }
    assert(!__HasSlot(UINT32_MAX));
}

static void
__CheckClassicRange(void)
{
    // Before the counts are set, no ID may have a handler.
    assert(!__HasSlot(0) && !__HasSlot(45));

    assert(__SetLayout(ARM64_GIC_SPECIAL_ID_BASE + 1, 0, 0) == OS_EINVALPARAMS);
    assert(!__HasSlot(45));

    assert(__SetLayout(128, 0, 0) == OS_EOK);
    assert(__HasSlot(0) && __HasSlot(INTERRUPT_SCHEDULER));
    assert(__HasSlot(16) && __HasSlot(45) && __HasSlot(127));
    assert(!__HasSlot(128) && !__HasSlot(1019));
    __CheckOnlyReported(128, 0, 0);

    assert(__SetLayout(ARM64_GIC_SPECIAL_ID_BASE, 0, 0) == OS_EOK);
    assert(__HasSlot(1019));
    for (unsigned int id = ARM64_GIC_SPECIAL_ID_BASE; id <= ARM64_GIC_SPECIAL_ID_LAST; id++) {
        assert(!__HasSlot(id));
    }

    // No extended SPIs are reported, so the gap, the extended PPIs, the
    // extended range and LPIs are all refused.
    assert(!__HasSlot(1024) && !__HasSlot(1056) && !__HasSlot(1119));
    assert(!__HasSlot(INTERRUPT_EXTENDED_SPI_BASE - 1));
    assert(!__HasSlot(INTERRUPT_EXTENDED_SPI_BASE) && !__HasSlot(8192));
    __CheckOnlyReported(ARM64_GIC_SPECIAL_ID_BASE, 0, 0);
}

#if INTERRUPT_EXTENDED_SPI_MAX_COUNT > 0
static void
__CheckExtendedRange(void)
{
    assert(__SetLayout(ARM64_GIC_SPECIAL_ID_BASE, INTERRUPT_EXTENDED_SPI_MAX_COUNT + 1, 0) == OS_EINVALPARAMS);
    assert(!__HasSlot(INTERRUPT_EXTENDED_SPI_BASE));

    assert(__SetLayout(256, 64, 0) == OS_EOK);
    assert(__HasSlot(255) && !__HasSlot(256));
    assert(__HasSlot(INTERRUPT_EXTENDED_SPI_BASE) && __HasSlot(INTERRUPT_EXTENDED_SPI_BASE + 63));
    assert(!__HasSlot(INTERRUPT_EXTENDED_SPI_BASE + 64));
    __CheckOnlyReported(256, 64, 0);

    // With the full block, every extended SPI up to 5119 may have a handler,
    // and its table index fits in the table. Nothing past it does, LPIs
    // included.
    assert(__SetLayout(ARM64_GIC_SPECIAL_ID_BASE, INTERRUPT_EXTENDED_SPI_MAX_COUNT, 0) == OS_EOK);
    assert(__HasSlot(INTERRUPT_EXTENDED_SPI_BASE + 1022) && __HasSlot(5119));
    assert(5119 < MAX_SUPPORTED_INTERRUPTS);
    assert(!__HasSlot(5120) && !__HasSlot(8192) && !__HasSlot(9215) && !__HasSlot(10239));
    __CheckOnlyReported(ARM64_GIC_SPECIAL_ID_BASE, INTERRUPT_EXTENDED_SPI_MAX_COUNT, 0);
}

// LPIs are accepted from INTERRUPT_LPI_BASE up to the count the GIC backend
// reports, at most the INTERRUPT_LPI_SLOT_COUNT the table has room for.
static void
__CheckLpiRange(void)
{
    assert(__SetLayout(ARM64_GIC_SPECIAL_ID_BASE, 0, INTERRUPT_LPI_SLOT_COUNT + 1) == OS_EINVALPARAMS);
    assert(!__HasSlot(8192));

    // While the count is zero, no LPI may have a handler.
    assert(__SetLayout(ARM64_GIC_SPECIAL_ID_BASE, 0, 0) == OS_EOK);
    assert(!__HasSlot(8192) && !__HasSlot(10239));

    // The first and the last LPI of the block, and nothing on either side.
    assert(__SetLayout(256, 64, INTERRUPT_LPI_SLOT_COUNT) == OS_EOK);
    assert(__HasSlot(8192) && __HasSlot(8193) && __HasSlot(10239));
    assert(!__HasSlot(8191) && !__HasSlot(10240));
    assert(10239 < MAX_SUPPORTED_INTERRUPTS);
    __CheckOnlyReported(256, 64, INTERRUPT_LPI_SLOT_COUNT);

    // A smaller count ends the range early.
    assert(__SetLayout(128, 0, 16) == OS_EOK);
    assert(__HasSlot(8192 + 15) && !__HasSlot(8192 + 16));
    __CheckOnlyReported(128, 0, 16);
}
#endif

// Firmware readers only check the architectural SPI layout, the same on
// every build: classic 32..1019 and extended 4096..5119.
static void
__CheckSpiIds(void)
{
    const uint32_t accepted[] = {32, 1019, 4096, 4101, 5119};
    const uint32_t refused[] = {0, 16, 31, 1020, 1023, 1024, 2000, 4095, 5120, 8192, UINT32_MAX};

    for (size_t i = 0; i < sizeof(accepted) / sizeof(accepted[0]); i++) {
        assert(Arm64GicIsSpiId(accepted[i]));
    }
    for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
        assert(!Arm64GicIsSpiId(refused[i]));
    }
}

int
main(void)
{
    __CheckSpiIds();
    __CheckClassicRange();
#if INTERRUPT_EXTENDED_SPI_MAX_COUNT > 0
    // Generic: the table reaches the first INTERRUPT_LPI_SLOT_COUNT LPIs.
    assert(MAX_SUPPORTED_INTERRUPTS == 10240);
    assert(MAX_SUPPORTED_INTERRUPTS == INTERRUPT_LPI_BASE + INTERRUPT_LPI_SLOT_COUNT);
    __CheckExtendedRange();
    __CheckLpiRange();
    puts("GIC table IDs (generic): PASS");
#else
    // RPi: extended SPIs are refused, and the MSI table indexes are never
    // taken for GIC IDs.
    assert(__SetLayout(ARM64_GIC_SPECIAL_ID_BASE, 1, 0) == OS_EINVALPARAMS);
    assert(__SetLayout(ARM64_GIC_SPECIAL_ID_BASE, 0, 0) == OS_EOK);
    assert(!__HasSlot(INTERRUPT_EXTENDED_SPI_BASE));

    // RPi builds have no LPIs at all.
    assert(INTERRUPT_LPI_SLOT_COUNT == 0);
    assert(__SetLayout(ARM64_GIC_SPECIAL_ID_BASE, 0, 1) == OS_EINVALPARAMS);
    assert(!__HasSlot(8192));
    for (unsigned int index = INTERRUPT_MESSAGE_BASE; index < MAX_SUPPORTED_INTERRUPTS; index++) {
        assert(!__HasSlot(index));
    }
    puts("GIC table IDs (RPi): PASS");
#endif
    return 0;
}
