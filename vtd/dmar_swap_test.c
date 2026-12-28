/**
 * Copyright 2026, Philip Meulengracht
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Reads the table of testing/dmar_swap.py with the kernel's DMAR decoder
 * (kernel/arch/x86/iommu/dmar.c). The runner (dmar_swap_test.py) builds both and
 * passes the file with the table and the range that it asked for.
 */

#include "../../kernel/arch/x86/iommu/dmar.h"
#include <dma/iommu/backend.h>
#include <firmware/acpi/tables.h>
#include <log.h>
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

// The register address of QEMU's unit.
#define TEST_UNIT_BASE 0xFED90000ULL

// The table has 160 bytes.
#define TEST_CAPACITY 4096

// The PCI functions of the machine, all on bus 0, and the one that has the reserved
// memory.
static const X86DmarPathStep_t g_functions[] = {
    { 0x00, 0 }, { 0x01, 0 }, { 0x02, 0 }, { 0x03, 0 }, { 0x1f, 0 }, { 0x1f, 2 }, { 0x1f, 3 }
};
#define TEST_FUNCTION_COUNT (sizeof(g_functions) / sizeof(g_functions[0]))
#define TEST_RESERVED_DEVICE 0x03

static X86DmarCatalogue_t g_catalogue;

// The decoder logs a summary of the table. A warning or an error fails the test.
void
LogAppendMessage(
    enum OSSysLogLevel level,
    const char*        format,
    ...)
{
    va_list arguments;

    va_start(arguments, format);
    vprintf(format, arguments);
    va_end(arguments);
    putchar('\n');
    assert(level < OSSYSLOGLEVEL_WARNING);
}

// X86DmarRead needs it, and this test does not call that.
oserr_t
AcpiTableFind(
    const char*               signature,
    uint32_t                  instance,
    const ACPI_TABLE_HEADER** tableOut)
{
    (void)signature;
    (void)instance;
    (void)tableOut;
    assert(0);
    return OS_ENOENT;
}

static size_t
TestReadTable(
    const char* path,
    uint8_t*    bytes)
{
    FILE*  file = fopen(path, "rb");
    size_t length;

    assert(file != NULL);
    length = fread(bytes, 1, TEST_CAPACITY, file);
    assert(length < TEST_CAPACITY && ferror(file) == 0);
    fclose(file);
    return length;
}

static void
TestReservedMemory(
    uint64_t first,
    uint64_t last)
{
    DMAIOMMUReservedRange_t range;
    uint32_t                count;
    uint32_t                unitIndex;

    assert(g_catalogue.ReservedMemoryCount == 1);
    assert(X86DmarCountReservedMemory(&g_catalogue, 0, &count) == OS_EOK && count == 1);

    for (size_t i = 0; i < TEST_FUNCTION_COUNT; i++) {
        assert(X86DmarFindUnit(&g_catalogue, 0, 0, &g_functions[i], 1, &unitIndex) == OS_EOK && unitIndex == 0);
        assert(X86DmarFindReservedMemory(&g_catalogue, 0, 0, &g_functions[i], 1, &range, 1, &count) == OS_EOK);
        if (g_functions[i].Device == TEST_RESERVED_DEVICE) {
            assert(count == 1 && range.First == first && range.Last == last);
        } else {
            assert(count == 0);
        }
    }
}

int
main(
    int    argc,
    char** argv)
{
    static uint8_t bytes[TEST_CAPACITY];
    size_t         length;

    assert(argc == 4);
    length = TestReadTable(argv[1], bytes);
    assert(X86DmarDecode(bytes, length, &g_catalogue) == OS_EOK);
    assert(g_catalogue.State == X86DmarCatalogueDecoded && g_catalogue.HostAddressWidth == 48);
    assert(g_catalogue.UnitCount == 1 && g_catalogue.Units[0].RegisterBase == TEST_UNIT_BASE);
    assert(g_catalogue.Units[0].Segment == 0 && g_catalogue.Units[0].Flags == 0);
    TestReservedMemory(strtoull(argv[2], NULL, 0), strtoull(argv[3], NULL, 0));
    puts("DMAR test table: the kernel reads it as intended");
    return 0;
}
