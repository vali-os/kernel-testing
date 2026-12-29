/**
 * Copyright 2026, Philip Meulengracht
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
 *
 * Host test of the x86 device helpers (kernel/arch/x86/memory/device.c).
 * The runner (x86_device_test.py) links the production device.c and the
 * production memory map classifier (memory-map.c) with the fakes below, once
 * as an AMD64 program and once as an i386 program.
 *
 * - X86MapDevice: the refusals, the range given to the classifier, the
 *   mapping options given to MemorySpaceMap and the kept page offset.
 *   ArchFirmwareClassifyMemory is wrapped (-Wl,--wrap), so the test sees its
 *   arguments and can make it fail.
 * - X86CacheFlushRange: __mfence and __clflush are recorders here in place
 *   of the instructions in _irq.s. The test checks that every touched line
 *   is flushed once, in order, between two fences.
 */

#include <arch/cache.h>
#include <arch/firmware.h>
#include <arch/mmu.h>
#include <x86/device.h>
#include <x86/memory-map.h>
#include <assert.h>
#include <log.h>
#include <memoryspace.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

// The address the fake MemorySpaceMap gives to every mapping.
#define TEST_VIRTUAL_BASE  0x40000000U

// At most this many fences and flushes are recorded for one call of
// X86CacheFlushRange. The ranges below need far fewer, so a flush loop that
// does not stop ends at an assertion.
#define TEST_EVENT_CAPACITY 64

#define TEST_PAGE_SIZE 0x1000ULL

// The end of the physical addresses X86MapDevice accepts.
#if defined(__i386__)
#define TEST_PHYSICAL_END 0x100000000ULL
#else
#define TEST_PHYSICAL_END 0x10000000000000ULL
#endif

enum TestEventType {
    TestEventFence,
    TestEventFlush
};

struct TestEvent {
    enum TestEventType Type;
    uintptr_t          Address;
};

// The memory space GetDomainMemorySpace hands out. Only its address is used.
static char g_domainSpace;

// Log lines at error level, and the text of the last one.
static unsigned int g_errors;
static char         g_lastError[512];

// What the fake MemorySpaceMap was asked, and its answer.
static unsigned int                 g_maps;
static MemorySpace_t*               g_mapSpace;
static struct MemorySpaceMapOptions g_mapOptions;
static oserr_t                      g_mapResult;

// What the classifier was asked. While g_classifyResult is not OS_EOK the
// wrapper returns it without asking the real classifier.
static unsigned int g_classifyCalls;
static uint64_t     g_classifyPhysical;
static size_t       g_classifyLength;
static oserr_t      g_classifyResult;

static size_t           g_lineSize;
static struct TestEvent g_events[TEST_EVENT_CAPACITY];
static unsigned int     g_eventCount;

void
LogAppendMessage(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format,
    ...)
{
    va_list arguments;

    if (level != OSSYSLOGLEVEL_ERROR) {
        return;
    }

    va_start(arguments, format);
    vsnprintf(g_lastError, sizeof(g_lastError), format, arguments);
    va_end(arguments);
    g_errors++;
}

MemorySpace_t*
GetDomainMemorySpace(void)
{
    return (MemorySpace_t*)&g_domainSpace;
}

oserr_t
MemorySpaceMap(
    _In_  MemorySpace_t*                memorySpace,
    _In_  struct MemorySpaceMapOptions* options,
    _Out_ vaddr_t*                      mappingOut)
{
    g_maps++;
    g_mapSpace = memorySpace;
    g_mapOptions = *options;
    if (g_mapResult != OS_EOK) {
        *mappingOut = 0;
        return g_mapResult;
    }
    *mappingOut = TEST_VIRTUAL_BASE;
    return OS_EOK;
}

oserr_t
__real_ArchFirmwareClassifyMemory(
    _In_  uint64_t                             physical,
    _In_  size_t                               length,
    _Out_ FirmwareMemoryClassification_t* classificationOut);

oserr_t
__wrap_ArchFirmwareClassifyMemory(
    _In_  uint64_t                             physical,
    _In_  size_t                               length,
    _Out_ FirmwareMemoryClassification_t* classificationOut)
{
    g_classifyCalls++;
    g_classifyPhysical = physical;
    g_classifyLength = length;
    if (g_classifyResult != OS_EOK) {
        return g_classifyResult;
    }
    return __real_ArchFirmwareClassifyMemory(physical, length, classificationOut);
}

size_t
ArchDataCacheLineSize(void)
{
    return g_lineSize;
}

static void
__RecordEvent(
    _In_ enum TestEventType type,
    _In_ uintptr_t          address)
{
    assert(g_eventCount < TEST_EVENT_CAPACITY);
    g_events[g_eventCount].Type = type;
    g_events[g_eventCount].Address = address;
    g_eventCount++;
}

void
__mfence(void)
{
    __RecordEvent(TestEventFence, 0);
}

void
__clflush(
    _In_ const void* address)
{
    __RecordEvent(TestEventFlush, (uintptr_t)address);
}

static void
__ResetRecords(void)
{
    g_errors = 0;
    g_lastError[0] = '\0';
    g_maps = 0;
    g_mapSpace = NULL;
    memset(&g_mapOptions, 0, sizeof(g_mapOptions));
    g_mapResult = OS_EOK;
    g_classifyCalls = 0;
    g_classifyPhysical = 0;
    g_classifyLength = 0;
    g_classifyResult = OS_EOK;
    g_eventCount = 0;
}

/**
 * The memory map of the test machine:
 * - RAM from 1 MiB to 0x3FF00000, ACPI NVS up to 1 GiB.
 * - A Reserved page at 0x50000000, and RAM right after it.
 * - The IOAPIC page at 0xFEC00000, Reserved.
 * Every other address is in no entry, so it is device registers.
 */
static struct VBootMemoryEntry g_mapEntries[] = {
    { .Type = VBootMemoryType_Available, .PhysicalBase = 0x100000,   .Length = 0x3FE00000 },
    { .Type = VBootMemoryType_NVS,       .PhysicalBase = 0x3FF00000, .Length = 0x100000 },
    { .Type = VBootMemoryType_Reserved,  .PhysicalBase = 0x50000000, .Length = 0x1000 },
    { .Type = VBootMemoryType_Available, .PhysicalBase = 0x50001000, .Length = 0xFFF000 },
    { .Type = VBootMemoryType_Reserved,  .PhysicalBase = 0xFEC00000, .Length = 0x1000 }
};

static void
__SaveMemoryMap(void)
{
    struct VBoot boot;

    memset(&boot, 0, sizeof(boot));
    boot.Memory.NumberOfEntries = sizeof(g_mapEntries) / sizeof(g_mapEntries[0]);
    boot.Memory.EntrySize = sizeof(struct VBootMemoryEntry);
    boot.Memory.Entries = (uintptr_t)&g_mapEntries[0];
    assert(X86MemoryMapSave(&boot) == OS_EOK);
}

/**
 * Maps a range that holds only device registers, and checks the range given
 * to the classifier, the mapping options and the returned address.
 */
static void
__ExpectMapped(
    _In_ uint64_t physical,
    _In_ uint64_t length,
    _In_ uint64_t expectedBase,
    _In_ uint64_t expectedLength)
{
    uintptr_t address;

    __ResetRecords();
    address = X86MapDevice(physical, length);
    assert(address == TEST_VIRTUAL_BASE + (uintptr_t)(physical - expectedBase));
    assert(g_errors == 0);

    assert(g_classifyCalls == 1);
    assert(g_classifyPhysical == expectedBase);
    assert(g_classifyLength == expectedLength);

    assert(g_maps == 1);
    assert(g_mapSpace == GetDomainMemorySpace());
    assert(g_mapOptions.PhysicalStart == expectedBase);
    assert(g_mapOptions.Length == expectedLength);
    assert(g_mapOptions.Flags == (MAPPING_COMMIT | MAPPING_NOCACHE | MAPPING_DEVICE | MAPPING_PERSISTENT));
    assert(g_mapOptions.PlacementFlags == (MAPPING_PHYSICAL_CONTIGUOUS | MAPPING_VIRTUAL_GLOBAL));
    assert(!(g_mapOptions.Flags & (MAPPING_USERSPACE | MAPPING_EXECUTABLE)));
}

/**
 * Checks that a range is refused before the classifier is asked.
 */
static void
__ExpectInvalid(
    _In_ uint64_t physical,
    _In_ uint64_t length)
{
    __ResetRecords();
    assert(X86MapDevice(physical, length) == 0);
    assert(g_classifyCalls == 0);
    assert(g_maps == 0);
    assert(g_errors == 1);
    assert(strstr(g_lastError, "X86MapDevice: ") == g_lastError);
}

/**
 * Checks that a range is refused because it is not device registers.
 */
static void
__ExpectRefused(
    _In_ uint64_t    physical,
    _In_ uint64_t    length,
    _In_ const char* className)
{
    char physicalText[32];

    snprintf(physicalText, sizeof(physicalText), "0x%llx", (unsigned long long)physical);
    __ResetRecords();
    assert(X86MapDevice(physical, length) == 0);
    assert(g_classifyCalls == 1);
    assert(g_maps == 0);
    assert(g_errors == 1);
    assert(strstr(g_lastError, "X86MapDevice: refused ") == g_lastError);
    assert(strstr(g_lastError, physicalText) != NULL);
    assert(strstr(g_lastError, className) != NULL);
}

static void
__TestMapDevice(void)
{
    // Before the memory map is saved nothing is known about any range, and
    // the classifier answers kernel RAM.
    __ExpectRefused(0xFED90000, 0x1000, "kernel RAM");

    __SaveMemoryMap();

    // Device registers that no entry lists, and a Reserved entry.
    __ExpectMapped(0xFED90000, 0x1000, 0xFED90000, 0x1000);
    __ExpectMapped(0xFEC00000, 0x20, 0xFEC00000, 0x1000);

    // The offset into the first page is kept. A range that crosses a page
    // boundary maps both pages. A range that ends on a page boundary does
    // not map the page after it.
    __ExpectMapped(0xFED90F00, 0x200, 0xFED90000, 0x2000);
    __ExpectMapped(0xFED90010, 0xFF0, 0xFED90000, 0x1000);
    __ExpectMapped(0xFED90010, 0xFF1, 0xFED90000, 0x2000);
    __ExpectMapped(0xFED90FFF, 1, 0xFED90000, 0x1000);

    // The last page below the end of the physical addresses is accepted.
    __ExpectMapped(TEST_PHYSICAL_END - TEST_PAGE_SIZE, TEST_PAGE_SIZE,
                   TEST_PHYSICAL_END - TEST_PAGE_SIZE, TEST_PAGE_SIZE);

    // Empty ranges, ranges that wrap and ranges past the physical addresses
    // of the build.
    __ExpectInvalid(0xFED90000, 0);
    __ExpectInvalid(0, 0);
    __ExpectInvalid(UINT64_MAX, 1);
    __ExpectInvalid(UINT64_MAX - 0xFFF, 0x2000);
    __ExpectInvalid(0xFED90000, UINT64_MAX);
    __ExpectInvalid(TEST_PHYSICAL_END, TEST_PAGE_SIZE);
    __ExpectInvalid(TEST_PHYSICAL_END - TEST_PAGE_SIZE, TEST_PAGE_SIZE + 1);
#if defined(__i386__)
    // All 4 GiB end at the limit, but the length in pages does not fit a
    // 32-bit size_t.
    __ExpectInvalid(0, TEST_PHYSICAL_END);
#endif

    // RAM is refused: RAM the kernel uses, firmware RAM, and a range whose
    // first page is device registers and whose second page is RAM.
    __ExpectRefused(0x200000, 0x1000, "kernel RAM");
    __ExpectRefused(0x3FF00000, 0x1000, "firmware RAM");
    __ExpectRefused(0x3FFFF000, 0x2000, "firmware RAM");
    __ExpectRefused(0x50000F00, 0x200, "kernel RAM");
    __ExpectRefused(0x50000000, 0x1001, "kernel RAM");

    // A failed classification maps nothing. The answer is left at device
    // registers, so only the status check can stop the mapping.
    __ResetRecords();
    g_classifyResult = OS_EUNKNOWN;
    assert(X86MapDevice(0xFED90000, 0x1000) == 0);
    assert(g_classifyCalls == 1 && g_maps == 0 && g_errors == 1);
    assert(strstr(g_lastError, "X86MapDevice: checking 0xfed90000") == g_lastError);

    // A failed mapping returns zero, also when the range has an offset.
    __ResetRecords();
    g_mapResult = OS_EOOM;
    assert(X86MapDevice(0xFED90F00, 0x10) == 0);
    assert(g_classifyCalls == 1 && g_maps == 1 && g_errors == 1);
    assert(strstr(g_lastError, "X86MapDevice: mapping 0xfed90000") == g_lastError);
    puts("x86 device: X86MapDevice passed");
}

/**
 * Flushes a range and checks the recorded fences and flushes against the
 * lines that hold its bytes: a fence, each line once in increasing order,
 * and a fence.
 */
static void
__ExpectFlushed(
    _In_ uintptr_t address,
    _In_ size_t    length)
{
    uintptr_t    lastByte = address + (length - 1);
    uintptr_t    line = address - (address % g_lineSize);
    unsigned int index = 1;

    __ResetRecords();
    X86CacheFlushRange((const void*)address, length);
    assert(g_errors == 0);
    assert(g_eventCount >= 3);
    assert(g_events[0].Type == TestEventFence);
    for (;;) {
        assert(index < g_eventCount - 1);
        assert(g_events[index].Type == TestEventFlush);
        assert(g_events[index].Address == line);
        index++;
        if (lastByte - line < g_lineSize) {
            break;
        }
        line += g_lineSize;
    }
    assert(index == g_eventCount - 1);
    assert(g_events[index].Type == TestEventFence);
}

/**
 * Checks that a flush does nothing and logs one error.
 */
static void
__ExpectFlushRefused(
    _In_ uintptr_t address,
    _In_ size_t    length)
{
    __ResetRecords();
    X86CacheFlushRange((const void*)address, length);
    assert(g_eventCount == 0);
    assert(g_errors == 1);
    assert(strstr(g_lastError, "X86CacheFlushRange: ") == g_lastError);
}

static void
__TestCacheFlush(void)
{
    static const size_t lineSizes[] = { 64, 32, 48 };

    // A zero length does nothing, not even a fence, and is not an error.
    g_lineSize = 64;
    __ResetRecords();
    X86CacheFlushRange((const void*)0x1000, 0);
    assert(g_eventCount == 0 && g_errors == 0);

    // Fixed cases with 64-byte lines.
    __ExpectFlushed(0x1000, 0x40);
    __ExpectFlushed(0x1000, 0x41);
    __ExpectFlushed(0x1030, 0x20);
    __ExpectFlushed(0x1001, 1);
    __ExpectFlushed(0x103F, 2);
    __ExpectFlushed(0x1000, 0x80);
    assert(g_eventCount == 4);

    // Every start and length in a small window, for line sizes that are and
    // are not a power of two.
    for (size_t i = 0; i < sizeof(lineSizes) / sizeof(lineSizes[0]); i++) {
        g_lineSize = lineSizes[i];
        for (uintptr_t address = 0x2000; address < 0x2000 + 200; address++) {
            for (size_t length = 1; length <= 200; length++) {
                __ExpectFlushed(address, length);
            }
        }
    }

    // A range in the last line of the address space must not wrap.
    g_lineSize = 64;
    __ExpectFlushed(UINTPTR_MAX - 0x3F, 0x40);
    __ExpectFlushed(UINTPTR_MAX - 0x7F, 0x80);
    __ExpectFlushed(UINTPTR_MAX, 1);

    // A range that wraps, and a line size of zero, flush nothing.
    __ExpectFlushRefused(UINTPTR_MAX - 10, 20);
    g_lineSize = 0;
    __ExpectFlushRefused(0x1000, 0x40);
    puts("x86 device: X86CacheFlushRange passed");
}

int
main(void)
{
    __TestMapDevice();
    __TestCacheFlush();
    return 0;
}
