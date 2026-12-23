/**
 * Copyright, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation ? , either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 */

// Compiles the production kernel/memory/dma/domain_layout.c and checks the
// address settings of translated domains (docs/iommu-patch-4b.md, B5).
#include <os/osdefs.h>
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#define _DEBUG_H_
static unsigned int g_errors;

static void __Error(const char* format, ...) __attribute__((format(printf, 1, 2)));
static void __Error(const char* format, ...)
{
    char    line[256];
    va_list arguments;

    va_start(arguments, format);
    assert(vsnprintf(line, sizeof(line), format, arguments) > 0);
    va_end(arguments);
    assert(strncmp(line, "DMADomainLayoutBuild:", 21) == 0);
    g_errors++;
}

#define ERROR(...)   __Error(__VA_ARGS__)
#define WARNING(...) ((void)0)
#define TRACE(...)   ((void)0)

#ifndef DMA_DOMAIN_LAYOUT_SOURCE
#define DMA_DOMAIN_LAYOUT_SOURCE "../kernel/memory/dma/domain_layout.c"
#endif
#include DMA_DOMAIN_LAYOUT_SOURCE

#define MIB 0x100000ULL

static struct PciAddressWindow
__Memory(
    _In_ uint64_t busBase,
    _In_ uint64_t length)
{
    return (struct PciAddressWindow) {
        .Space = PciAddressMemory32, .BusBase = busBase, .PhysicalBase = busBase, .Length = length
    };
}

static const DMADomainLayout_t g_untouched = { .AddressLimit = 0x55, .ReservedCount = 99 };

// Builds with reserved ranges of the unit, and checks that a failure leaves the
// output as it was.
static oserr_t
__BuildWithUnitRanges(
    _In_  uint64_t                       id,
    _In_  uint64_t                       limit,
    _In_  const struct PciAddressWindow* windows,
    _In_  uint32_t                       count,
    _In_  const DMAIOMMUReservedRange_t* unitRanges,
    _In_  uint32_t                       unitRangeCount,
    _Out_ DMADomainLayout_t*             layout)
{
    oserr_t status;

    *layout = g_untouched;
    status = DMADomainLayoutBuild(id, limit, windows, count, unitRanges, unitRangeCount, NULL, 0, layout);
    if (status != OS_EOK) {
        assert(memcmp(layout, &g_untouched, sizeof(*layout)) == 0);
    }
    return status;
}

// Builds with memory that firmware keeps in use, and checks that a failure
// leaves the output as it was.
static oserr_t
__BuildWithFirmwareRanges(
    _In_  uint64_t                       limit,
    _In_  const struct PciAddressWindow* windows,
    _In_  uint32_t                       count,
    _In_  const DMAIOMMUReservedRange_t* unitRanges,
    _In_  uint32_t                       unitRangeCount,
    _In_  const DMAIOMMUReservedRange_t* firmwareRanges,
    _In_  uint32_t                       firmwareRangeCount,
    _Out_ DMADomainLayout_t*             layout)
{
    oserr_t status;

    *layout = g_untouched;
    status = DMADomainLayoutBuild(10, limit, windows, count, unitRanges, unitRangeCount,
                                  firmwareRanges, firmwareRangeCount, layout);
    if (status != OS_EOK) {
        assert(memcmp(layout, &g_untouched, sizeof(*layout)) == 0);
    }
    return status;
}

// Builds for a unit that has no reserved ranges.
static oserr_t
__Build(
    _In_  uint64_t                       id,
    _In_  uint64_t                       limit,
    _In_  const struct PciAddressWindow* windows,
    _In_  uint32_t                       count,
    _Out_ DMADomainLayout_t*             layout)
{
    return __BuildWithUnitRanges(id, limit, windows, count, NULL, 0, layout);
}

static void
__ExpectReserved(
    _In_ const DMADomainLayout_t* layout,
    _In_ uint32_t                 index,
    _In_ uint64_t                 first,
    _In_ uint64_t                 last)
{
    assert(index < layout->ReservedCount);
    assert(layout->Reserved[index].First == first);
    assert(layout->Reserved[index].Last == last);
}

// Without windows, the domain uses everything from 1 MiB to its limit.
static void
TestBoundsAndGroup(void)
{
    DMADomainLayout_t layout;

    assert(__Build(7, UINT64_MAX, NULL, 0, &layout) == OS_EOK);
    assert(layout.AddressLimit == UINT64_MAX);
    assert(layout.RequesterGroup == (7ULL | (1ULL << 63)));
    assert(layout.Bounds.First == MIB && layout.Bounds.Last == UINT64_MAX);
    assert(layout.ReservedCount == 0);
    assert(g_errors == 0);
}

// The limit is rounded down to a granule. The domain keeps the limit itself.
static void
TestLimitRounding(void)
{
    DMADomainLayout_t layout;

    assert(__Build(1, 0xFFFFFFFFULL, NULL, 0, &layout) == OS_EOK);
    assert(layout.Bounds.Last == 0xFFFFFFFFULL);

    assert(__Build(1, 0x12345678ULL, NULL, 0, &layout) == OS_EOK);
    assert(layout.Bounds.Last == 0x12344FFFULL && layout.AddressLimit == 0x12345678ULL);

    // Exactly one granule above 1 MiB still fits.
    assert(__Build(1, MIB + 0xFFF, NULL, 0, &layout) == OS_EOK);
    assert(layout.Bounds.Last == MIB + 0xFFF);

    // Less than a granule above 1 MiB, or a limit below one granule, does not.
    assert(__Build(1, MIB + 0xFFE, NULL, 0, &layout) == OS_ENOTSUPPORTED);
    assert(__Build(1, MIB - 1, NULL, 0, &layout) == OS_ENOTSUPPORTED);
    assert(__Build(1, 0x500, NULL, 0, &layout) == OS_ENOTSUPPORTED);
    assert(__Build(1, 0, NULL, 0, &layout) == OS_ENOTSUPPORTED);
    assert(g_errors == 4);
    g_errors = 0;
}

static void
TestInvalidInput(void)
{
    struct PciAddressWindow window = __Memory(0x10000000, 0x1000);
    DMADomainLayout_t       layout;

    assert(__Build(0, UINT64_MAX, NULL, 0, &layout) == OS_EINVALPARAMS);
    assert(__Build(1ULL << 63, UINT64_MAX, NULL, 0, &layout) == OS_EINVALPARAMS);
    assert(__Build(1, UINT64_MAX, NULL, 1, &layout) == OS_EINVALPARAMS);
    assert(DMADomainLayoutBuild(1, UINT64_MAX, NULL, 0, NULL, 0, NULL, 0, NULL) == OS_EINVALPARAMS);

    // The limit is wrong too, so the answer shows that the missing list of
    // unit ranges is refused before the limit is looked at. The same goes for
    // the list of firmware ranges.
    assert(__BuildWithUnitRanges(1, 0, NULL, 0, NULL, 1, &layout) == OS_EINVALPARAMS);
    assert(__BuildWithFirmwareRanges(0, NULL, 0, NULL, 0, NULL, 1, &layout) == OS_EINVALPARAMS);

    window.Length = 0;
    assert(__Build(1, UINT64_MAX, &window, 1, &layout) == OS_EINVALPARAMS);
    window = __Memory(UINT64_MAX - 0xFFF, 0x2000);
    assert(__Build(1, UINT64_MAX, &window, 1, &layout) == OS_EINVALPARAMS);
    assert(g_errors == 8);
    g_errors = 0;
}

// Windows are widened to whole granules and cut to the bounds. Windows outside
// the bounds and port I/O windows are left out.
static void
TestWindowsAreWidenedAndCut(void)
{
    struct PciAddressWindow windows[6];
    DMADomainLayout_t       layout;

    windows[0] = __Memory(0x10000100, 0x200);
    windows[1] = __Memory(0x80000, 0x100000);
    windows[2] = __Memory(0xFFFF0000, 0x20000);
    windows[3] = __Memory(0x0, 0x1000);
    windows[4] = __Memory(0x200000000ULL, 0x1000);
    windows[5] = __Memory(0x30000000, 0x1000);
    windows[5].Space = PciAddressIo;

    assert(__Build(3, 0xFFFFFFFFULL, windows, 6, &layout) == OS_EOK);
    assert(layout.ReservedCount == 3);
    __ExpectReserved(&layout, 0, MIB, 0x17FFFFULL);
    __ExpectReserved(&layout, 1, 0x10000000ULL, 0x10000FFFULL);
    __ExpectReserved(&layout, 2, 0xFFFF0000ULL, 0xFFFFFFFFULL);

    // A 64-bit window counts the same as a 32-bit one.
    windows[0].Space = PciAddressMemory64;
    assert(__Build(3, 0xFFFFFFFFULL, windows, 1, &layout) == OS_EOK);
    __ExpectReserved(&layout, 0, 0x10000000ULL, 0x10000FFFULL);
}

// The output is sorted. Duplicates and ranges that overlap after widening are
// merged. Ranges that only touch stay separate.
static void
TestMerging(void)
{
    struct PciAddressWindow windows[5];
    DMADomainLayout_t       layout;

    windows[0] = __Memory(0x40000000, 0x1000);
    windows[1] = __Memory(0x20000000, 0x1000);
    windows[2] = __Memory(0x20000000, 0x1000);
    windows[3] = __Memory(0x30000100, 0x10);
    windows[4] = __Memory(0x30000800, 0x10);
    assert(__Build(4, UINT64_MAX, windows, 5, &layout) == OS_EOK);
    assert(layout.ReservedCount == 3);
    __ExpectReserved(&layout, 0, 0x20000000ULL, 0x20000FFFULL);
    __ExpectReserved(&layout, 1, 0x30000000ULL, 0x30000FFFULL);
    __ExpectReserved(&layout, 2, 0x40000000ULL, 0x40000FFFULL);

    windows[0] = __Memory(0x50000000, 0x1000);
    windows[1] = __Memory(0x50001000, 0x1000);
    assert(__Build(4, UINT64_MAX, windows, 2, &layout) == OS_EOK);
    assert(layout.ReservedCount == 2);
    __ExpectReserved(&layout, 0, 0x50000000ULL, 0x50000FFFULL);
    __ExpectReserved(&layout, 1, 0x50001000ULL, 0x50001FFFULL);

    // One window that covers two neighbours in the list takes in both.
    windows[0] = __Memory(0x60000000, 0x1000);
    windows[1] = __Memory(0x60002000, 0x1000);
    windows[2] = __Memory(0x70000000, 0x1000);
    windows[3] = __Memory(0x60000800, 0x2000);
    assert(__Build(4, UINT64_MAX, windows, 4, &layout) == OS_EOK);
    assert(layout.ReservedCount == 2);
    __ExpectReserved(&layout, 0, 0x60000000ULL, 0x60002FFFULL);
    __ExpectReserved(&layout, 1, 0x70000000ULL, 0x70000FFFULL);
}

// More ranges than the list holds is refused, unless merging makes them fit.
static void
TestTooManyRanges(void)
{
    struct PciAddressWindow windows[DMA_DOMAIN_MAX_RESERVED + 1];
    DMADomainLayout_t       layout;

    for (uint32_t i = 0; i <= DMA_DOMAIN_MAX_RESERVED; i++) {
        windows[i] = __Memory(0x10000000ULL + i * 0x10000ULL, 0x1000);
    }
    assert(__Build(5, UINT64_MAX, windows, DMA_DOMAIN_MAX_RESERVED, &layout) == OS_EOK);
    assert(layout.ReservedCount == DMA_DOMAIN_MAX_RESERVED);
    assert(__Build(5, UINT64_MAX, windows, DMA_DOMAIN_MAX_RESERVED + 1, &layout) == OS_ENOTSUPPORTED);
    assert(g_errors == 1);
    g_errors = 0;

    windows[DMA_DOMAIN_MAX_RESERVED] = windows[0];
    assert(__Build(5, UINT64_MAX, windows, DMA_DOMAIN_MAX_RESERVED + 1, &layout) == OS_EOK);
    assert(layout.ReservedCount == DMA_DOMAIN_MAX_RESERVED);
}

// The reserved ranges of the unit are cut to the bounds like windows. A range
// outside the bounds is left out.
static void
TestUnitRangesAreCut(void)
{
    const DMAIOMMUReservedRange_t interrupts = { 0xFEE00000ULL, 0xFEEFFFFFULL };
    const DMAIOMMUReservedRange_t edges[] = { { 0x80000, 0x17FFFF }, { 0xFFFF0000ULL, 0x10000FFFFULL } };
    const DMAIOMMUReservedRange_t outside[] = { { 0, 0xFFFFF }, { 0x100000000ULL, 0x100000FFFULL } };
    DMADomainLayout_t             layout;

    // Inside the bounds: the range is taken as it is.
    assert(__BuildWithUnitRanges(6, UINT64_MAX, NULL, 0, &interrupts, 1, &layout) == OS_EOK);
    assert(layout.ReservedCount == 1);
    __ExpectReserved(&layout, 0, 0xFEE00000ULL, 0xFEEFFFFFULL);

    // A limit inside the range cuts it. A limit right below it leaves it out.
    assert(__BuildWithUnitRanges(6, 0xFEE7FFFFULL, NULL, 0, &interrupts, 1, &layout) == OS_EOK);
    assert(layout.ReservedCount == 1);
    __ExpectReserved(&layout, 0, 0xFEE00000ULL, 0xFEE7FFFFULL);
    assert(__BuildWithUnitRanges(6, 0xFEDFFFFFULL, NULL, 0, &interrupts, 1, &layout) == OS_EOK);
    assert(layout.ReservedCount == 0);

    assert(__BuildWithUnitRanges(6, 0xFFFFFFFFULL, NULL, 0, edges, 2, &layout) == OS_EOK);
    assert(layout.ReservedCount == 2);
    __ExpectReserved(&layout, 0, MIB, 0x17FFFFULL);
    __ExpectReserved(&layout, 1, 0xFFFF0000ULL, 0xFFFFFFFFULL);

    assert(__BuildWithUnitRanges(6, 0xFFFFFFFFULL, NULL, 0, outside, 2, &layout) == OS_EOK);
    assert(layout.ReservedCount == 0);
    assert(g_errors == 0);
}

// The ranges of the unit and the windows end up in one sorted list, and a
// range that overlaps a window is merged with it.
static void
TestUnitRangesMergeWithWindows(void)
{
    const DMAIOMMUReservedRange_t interrupts = { 0xFEE00000ULL, 0xFEEFFFFFULL };
    struct PciAddressWindow       windows[2];
    DMADomainLayout_t             layout;

    windows[0] = __Memory(0x100000000ULL, 0x1000);
    windows[1] = __Memory(0xC0000000ULL, 0x1000);
    assert(__BuildWithUnitRanges(8, UINT64_MAX, windows, 2, &interrupts, 1, &layout) == OS_EOK);
    assert(layout.ReservedCount == 3);
    __ExpectReserved(&layout, 0, 0xC0000000ULL, 0xC0000FFFULL);
    __ExpectReserved(&layout, 1, 0xFEE00000ULL, 0xFEEFFFFFULL);
    __ExpectReserved(&layout, 2, 0x100000000ULL, 0x100000FFFULL);

    windows[1] = __Memory(0xFE000000ULL, 0xE80000);
    assert(__BuildWithUnitRanges(8, UINT64_MAX, windows, 2, &interrupts, 1, &layout) == OS_EOK);
    assert(layout.ReservedCount == 2);
    __ExpectReserved(&layout, 0, 0xFE000000ULL, 0xFEEFFFFFULL);
    __ExpectReserved(&layout, 1, 0x100000000ULL, 0x100000FFFULL);
    assert(g_errors == 0);
}

// A unit range that finds the list full is refused like a window, unless it
// overlaps an entry of the list or lies outside the bounds.
static void
TestUnitRangeInFullList(void)
{
    const DMAIOMMUReservedRange_t interrupts = { 0xFEE00000ULL, 0xFEEFFFFFULL };
    const DMAIOMMUReservedRange_t overlapping = { 0x10000000ULL, 0x10001FFFULL };
    struct PciAddressWindow       windows[DMA_DOMAIN_MAX_RESERVED];
    DMADomainLayout_t             layout;

    for (uint32_t i = 0; i < DMA_DOMAIN_MAX_RESERVED; i++) {
        windows[i] = __Memory(0x10000000ULL + i * 0x10000ULL, 0x1000);
    }
    assert(__BuildWithUnitRanges(9, UINT64_MAX, windows, DMA_DOMAIN_MAX_RESERVED - 1, &interrupts, 1, &layout) == OS_EOK);
    assert(layout.ReservedCount == DMA_DOMAIN_MAX_RESERVED);

    assert(__BuildWithUnitRanges(9, UINT64_MAX, windows, DMA_DOMAIN_MAX_RESERVED, &interrupts, 1, &layout) ==
           OS_ENOTSUPPORTED);
    assert(g_errors == 1);
    g_errors = 0;

    assert(__BuildWithUnitRanges(9, UINT64_MAX, windows, DMA_DOMAIN_MAX_RESERVED, &overlapping, 1, &layout) == OS_EOK);
    assert(layout.ReservedCount == DMA_DOMAIN_MAX_RESERVED);
    __ExpectReserved(&layout, 0, 0x10000000ULL, 0x10001FFFULL);
    assert(__BuildWithUnitRanges(9, 0x7FFFFFFFULL, windows, DMA_DOMAIN_MAX_RESERVED, &interrupts, 1, &layout) == OS_EOK);
    assert(layout.ReservedCount == DMA_DOMAIN_MAX_RESERVED);
    assert(g_errors == 0);
}

// Memory that firmware keeps in use is cut to the bounds like the other ranges.
// A range below 1 MiB or above the limit needs no entry.
static void
TestFirmwareRangesAreCut(void)
{
    const DMAIOMMUReservedRange_t inside[] = { { 0x7D800000ULL, 0x7FFFFFFFULL }, { 0x70000000ULL, 0x70000FFFULL } };
    const DMAIOMMUReservedRange_t edges[] = { { 0xF0000ULL, 0x10FFFFULL }, { 0xFFFF0000ULL, 0x10000FFFFULL } };
    const DMAIOMMUReservedRange_t outside[] = {
        { 0, 0xFFF }, { 0xE0000ULL, 0xFFFFFULL }, { 0x100000000ULL, 0x100000FFFULL } };
    DMADomainLayout_t             layout;

    assert(__BuildWithFirmwareRanges(UINT64_MAX, NULL, 0, NULL, 0, inside, 2, &layout) == OS_EOK);
    assert(layout.ReservedCount == 2);
    __ExpectReserved(&layout, 0, 0x70000000ULL, 0x70000FFFULL);
    __ExpectReserved(&layout, 1, 0x7D800000ULL, 0x7FFFFFFFULL);

    assert(__BuildWithFirmwareRanges(0xFFFFFFFFULL, NULL, 0, NULL, 0, edges, 2, &layout) == OS_EOK);
    assert(layout.ReservedCount == 2);
    __ExpectReserved(&layout, 0, MIB, 0x10FFFFULL);
    __ExpectReserved(&layout, 1, 0xFFFF0000ULL, 0xFFFFFFFFULL);

    assert(__BuildWithFirmwareRanges(0xFFFFFFFFULL, NULL, 0, NULL, 0, outside, 3, &layout) == OS_EOK);
    assert(layout.ReservedCount == 0);
    assert(g_errors == 0);
}

// The windows, the ranges of the unit and the firmware ranges end up in one
// sorted list. A firmware range that overlaps one of the others is merged with
// it.
static void
TestFirmwareRangesMerge(void)
{
    const DMAIOMMUReservedRange_t interrupts = { 0xFEE00000ULL, 0xFEEFFFFFULL };
    const DMAIOMMUReservedRange_t apart = { 0xD0000000ULL, 0xD0000FFFULL };
    const DMAIOMMUReservedRange_t overWindow = { 0xBFFFF000ULL, 0xC0000FFFULL };
    const DMAIOMMUReservedRange_t overBoth = { 0xC0001000ULL, 0xFEE00FFFULL };
    const struct PciAddressWindow window = __Memory(0xC0000000ULL, 0x2000);
    DMADomainLayout_t             layout;

    assert(__BuildWithFirmwareRanges(UINT64_MAX, &window, 1, &interrupts, 1, &apart, 1, &layout) == OS_EOK);
    assert(layout.ReservedCount == 3);
    __ExpectReserved(&layout, 0, 0xC0000000ULL, 0xC0001FFFULL);
    __ExpectReserved(&layout, 1, 0xD0000000ULL, 0xD0000FFFULL);
    __ExpectReserved(&layout, 2, 0xFEE00000ULL, 0xFEEFFFFFULL);

    assert(__BuildWithFirmwareRanges(UINT64_MAX, &window, 1, &interrupts, 1, &overWindow, 1, &layout) == OS_EOK);
    assert(layout.ReservedCount == 2);
    __ExpectReserved(&layout, 0, 0xBFFFF000ULL, 0xC0001FFFULL);
    __ExpectReserved(&layout, 1, 0xFEE00000ULL, 0xFEEFFFFFULL);

    assert(__BuildWithFirmwareRanges(UINT64_MAX, &window, 1, &interrupts, 1, &overBoth, 1, &layout) == OS_EOK);
    assert(layout.ReservedCount == 1);
    __ExpectReserved(&layout, 0, 0xC0000000ULL, 0xFEEFFFFFULL);
    assert(g_errors == 0);
}

// A firmware range that finds the list full is refused with one line, unless it
// overlaps an entry of the list or lies outside the bounds.
static void
TestFirmwareRangeInFullList(void)
{
    const DMAIOMMUReservedRange_t interrupts = { 0xFEE00000ULL, 0xFEEFFFFFULL };
    const DMAIOMMUReservedRange_t apart = { 0x20000000ULL, 0x20000FFFULL };
    const DMAIOMMUReservedRange_t overlapping = { 0x10000000ULL, 0x10001FFFULL };
    const DMAIOMMUReservedRange_t low = { 0x1000, 0x1FFF };
    struct PciAddressWindow       windows[DMA_DOMAIN_MAX_RESERVED];
    DMADomainLayout_t             layout;

    for (uint32_t i = 0; i < DMA_DOMAIN_MAX_RESERVED; i++) {
        windows[i] = __Memory(0x10000000ULL + i * 0x10000ULL, 0x1000);
    }
    assert(__BuildWithFirmwareRanges(UINT64_MAX, windows, DMA_DOMAIN_MAX_RESERVED - 2, &interrupts, 1,
                                     &apart, 1, &layout) == OS_EOK);
    assert(layout.ReservedCount == DMA_DOMAIN_MAX_RESERVED);
    assert(g_errors == 0);

    assert(__BuildWithFirmwareRanges(UINT64_MAX, windows, DMA_DOMAIN_MAX_RESERVED - 1, &interrupts, 1,
                                     &apart, 1, &layout) == OS_ENOTSUPPORTED);
    assert(g_errors == 1);
    g_errors = 0;

    assert(__BuildWithFirmwareRanges(UINT64_MAX, windows, DMA_DOMAIN_MAX_RESERVED, NULL, 0,
                                     &overlapping, 1, &layout) == OS_EOK);
    assert(layout.ReservedCount == DMA_DOMAIN_MAX_RESERVED);
    __ExpectReserved(&layout, 0, 0x10000000ULL, 0x10001FFFULL);
    assert(__BuildWithFirmwareRanges(UINT64_MAX, windows, DMA_DOMAIN_MAX_RESERVED, NULL, 0, &low, 1, &layout) == OS_EOK);
    assert(layout.ReservedCount == DMA_DOMAIN_MAX_RESERVED);
    assert(g_errors == 0);
}

int
main(void)
{
    TestBoundsAndGroup();
    TestLimitRounding();
    TestInvalidInput();
    TestWindowsAreWidenedAndCut();
    TestMerging();
    TestTooManyRanges();
    TestUnitRangesAreCut();
    TestUnitRangesMergeWithWindows();
    TestUnitRangeInFullList();
    TestFirmwareRangesAreCut();
    TestFirmwareRangesMerge();
    TestFirmwareRangeInFullList();
    printf("DMA domain layout tests passed\n");
    return 0;
}
