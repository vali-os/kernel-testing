// Check the production GIC ID to interrupt table index mapping. Built once for
// generic AArch64 and once with __OSCONFIG_RPI, where the extended SPI block is
// empty and the table slots from 1024 belong to the Pi 4 MSI controller.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <log.h>
#include <interrupts/types.h>
#include "../../kernel/arch/aarch64/common/private.h"
#include "../../kernel/arch/aarch64/common/gic-table.h"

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
    _In_ unsigned int extendedCount)
{
    struct Arm64GicInterruptCounts counts = {
        .InterruptCount = interruptCount,
        .ExtendedCount  = extendedCount
    };

    return Arm64GicTableInitialize(&counts);
}

static int
__HasIndex(
    _In_ unsigned int interruptId,
    _In_ uint32_t     expected)
{
    uint32_t index = UINT32_MAX;

    return Arm64GicIdToTableIndex(interruptId, &index) == OS_EOK && index == expected;
}

static int
__HasNoIndex(
    _In_ unsigned int interruptId)
{
    uint32_t index = UINT32_MAX;

    // Failure must leave the output untouched.
    return Arm64GicIdToTableIndex(interruptId, &index) == OS_ENOENT && index == UINT32_MAX;
}

static int
__HasId(
    _In_ uint32_t     tableIndex,
    _In_ unsigned int expected)
{
    unsigned int id = UINT32_MAX;

    return Arm64GicTableIndexToId(tableIndex, &id) == OS_EOK && id == expected;
}

static int
__HasNoId(
    _In_ uint32_t tableIndex)
{
    unsigned int id = UINT32_MAX;

    return Arm64GicTableIndexToId(tableIndex, &id) == OS_ENOENT && id == UINT32_MAX;
}

// Every ID with a slot must map back to itself, and no two IDs share a slot.
static void
__CheckRoundTrip(void)
{
    unsigned char used[MAX_SUPPORTED_INTERRUPTS] = { 0 };
    unsigned int  id;
    unsigned int  back;
    uint32_t      index;
    uint32_t      again;

    for (id = 0; id < 2 * INTERRUPT_EXTENDED_SPI_BASE; id++) {
        if (Arm64GicIdToTableIndex(id, &index) != OS_EOK) {
            continue;
        }
        assert(index < MAX_SUPPORTED_INTERRUPTS);
        assert(!used[index]);
        used[index] = 1;
        assert(Arm64GicTableIndexToId(index, &back) == OS_EOK && back == id);
    }
    for (index = 0; index < MAX_SUPPORTED_INTERRUPTS + 16; index++) {
        if (Arm64GicTableIndexToId(index, &back) != OS_EOK) {
            assert(index >= MAX_SUPPORTED_INTERRUPTS || !used[index]);
            continue;
        }
        assert(Arm64GicIdToTableIndex(back, &again) == OS_EOK && again == index);
    }
}

static void
__CheckClassicRange(void)
{
    // Before the layout is set, no ID has a slot.
    assert(__HasNoIndex(0) && __HasNoIndex(45) && __HasNoId(45));

    assert(__SetLayout(ARM64_GIC_SPECIAL_ID_BASE + 1, 0) == OS_EINVALPARAMS);
    assert(__HasNoIndex(45));

    assert(__SetLayout(128, 0) == OS_EOK);
    assert(__HasIndex(0, 0) && __HasIndex(INTERRUPT_LAPIC, INTERRUPT_LAPIC));
    assert(__HasIndex(16, 16) && __HasIndex(45, 45) && __HasIndex(127, 127));
    assert(__HasNoIndex(128) && __HasNoIndex(1019));
    assert(__HasId(45, 45) && __HasNoId(128));

    assert(__SetLayout(ARM64_GIC_SPECIAL_ID_BASE, 0) == OS_EOK);
    assert(__HasIndex(1019, 1019));
    for (unsigned int id = ARM64_GIC_SPECIAL_ID_BASE; id <= ARM64_GIC_SPECIAL_ID_LAST; id++) {
        assert(__HasNoIndex(id) && __HasNoId(id));
    }

    // No extended SPIs are reported, so the gap, the extended range and LPIs
    // all have no slot.
    assert(__HasNoIndex(1024) && __HasNoIndex(INTERRUPT_EXTENDED_SPI_BASE - 1));
    assert(__HasNoIndex(INTERRUPT_EXTENDED_SPI_BASE) && __HasNoIndex(8192));
    assert(__HasNoId(INTERRUPT_EXTENDED_TABLE_BASE));
    assert(__HasNoIndex(UINT32_MAX));
    __CheckRoundTrip();
}

#if INTERRUPT_EXTENDED_SPI_MAX_COUNT > 0
static void
__CheckExtendedRange(void)
{
    assert(__SetLayout(ARM64_GIC_SPECIAL_ID_BASE, INTERRUPT_EXTENDED_SPI_MAX_COUNT + 1) == OS_EINVALPARAMS);
    assert(__HasNoIndex(INTERRUPT_EXTENDED_SPI_BASE));

    assert(__SetLayout(256, 64) == OS_EOK);
    assert(__HasIndex(255, 255) && __HasNoIndex(256));
    for (unsigned int id = 1020; id < INTERRUPT_EXTENDED_SPI_BASE; id++) {
        assert(__HasNoIndex(id));
    }
    assert(__HasIndex(INTERRUPT_EXTENDED_SPI_BASE, INTERRUPT_EXTENDED_TABLE_BASE));
    assert(__HasIndex(INTERRUPT_EXTENDED_SPI_BASE + 63, INTERRUPT_EXTENDED_TABLE_BASE + 63));
    assert(__HasNoIndex(INTERRUPT_EXTENDED_SPI_BASE + 64));
    assert(__HasId(INTERRUPT_EXTENDED_TABLE_BASE, INTERRUPT_EXTENDED_SPI_BASE));
    assert(__HasId(INTERRUPT_EXTENDED_TABLE_BASE + 63, INTERRUPT_EXTENDED_SPI_BASE + 63));
    assert(__HasNoId(INTERRUPT_EXTENDED_TABLE_BASE + 64));
    assert(__HasNoId(256) && __HasNoId(1023));
    __CheckRoundTrip();

    // With the full block, only the slot that ends in the group handle tag
    // is left out, and the block ends exactly at the table end.
    assert(__SetLayout(ARM64_GIC_SPECIAL_ID_BASE, INTERRUPT_EXTENDED_SPI_MAX_COUNT) == OS_EOK);
    assert(__HasIndex(INTERRUPT_EXTENDED_SPI_BASE + 1022, INTERRUPT_EXTENDED_TABLE_BASE + 1022));
    assert(__HasNoIndex(INTERRUPT_EXTENDED_SPI_BASE + 1023));
    assert(__HasNoId(INTERRUPT_EXTENDED_TABLE_BASE + 1023));
    assert(((INTERRUPT_EXTENDED_TABLE_BASE + 1023) & INTERRUPT_GROUP_TAG) == INTERRUPT_GROUP_TAG);
    assert(__HasNoIndex(INTERRUPT_EXTENDED_SPI_BASE + INTERRUPT_EXTENDED_SPI_MAX_COUNT));
    assert(__HasNoId(MAX_SUPPORTED_INTERRUPTS));
    assert(__HasNoIndex(8192));
    __CheckRoundTrip();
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
    assert(MAX_SUPPORTED_INTERRUPTS == INTERRUPT_EXTENDED_TABLE_BASE + INTERRUPT_EXTENDED_SPI_MAX_COUNT);
    __CheckExtendedRange();
    puts("GIC table mapping (generic): PASS");
#else
    // RPi: extended SPIs are refused, and the MSI slots are not GIC IDs.
    assert(__SetLayout(ARM64_GIC_SPECIAL_ID_BASE, 1) == OS_EINVALPARAMS);
    assert(__HasNoIndex(INTERRUPT_EXTENDED_SPI_BASE));
    assert(__HasNoId(INTERRUPT_MESSAGE_BASE) && __HasNoId(INTERRUPT_MESSAGE_BASE + 31));
    puts("GIC table mapping (RPi): PASS");
#endif
    return 0;
}
