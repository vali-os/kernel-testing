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
 *
 * Host test of ArchMmuZeroFrame of x86 (kernel/arch/x86/memory/memory.c).
 *
 * The function maps a page of RAM at an address of the core, zeroes it and takes the mapping
 * away. x86_zero_frame_test.py links this file with the production memory.c. The RAM is a
 * file of the host. A made-up core reads the page table entry when the address is used for the
 * first time, and it keeps what it read until the kernel drops the address, as a real one
 * does (x86_zero_frame_host.c). So an entry that is not dropped zeroes the wrong page.
 *
 * An interrupt can come whenever interrupts are on. The thread may then go on at another
 * core. The test does that at once in every place where it is possible.
 *
 * Each rule has a name. A broken rule prints one line, "FAIL <name>: ...".
 */
#include <arch/interrupts.h>
#include <arch/mmu.h>
#include <arch/x86/arch.h>
#include <x86/memory.h>
#include <component/cpu.h>
#include <debug.h>
#include <machine.h>
#include <memoryspace.h>

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "x86_zero_frame_host.h"

#define CORES   2
#define PATTERN 0xA5
#define COUNT(a) ((int)(sizeof(a) / sizeof((a)[0])))

#if defined(__amd64__)
static const paddr_t g_frames[HOST_FRAMES] = { 0x1000, 0xFFFFF000, 0x100000000ULL, 0x000FFFFFFFFFF000ULL };
#else
static const paddr_t g_frames[HOST_FRAMES] = { 0x1000, 0x00400000, 0x80000000, 0xFFFFF000 };
#endif

uintptr_t g_kernelcr3;
uintptr_t g_kernelpd = 0x5000;

static SystemMachine_t  g_machine;
static SystemCpuCore_t* g_cores[CORES] = { (SystemCpuCore_t*)0x100, (SystemCpuCore_t*)0x200 };
static PlatformCpuCoreBlock_t g_blocks[CORES];
static PageTable_t      g_table __attribute__((aligned(4096)));
static int              g_hasTable = 1;
static int              g_addressesLeft = CORES;
static int              g_core;
static int              g_interruptsOn = 1;
static int              g_errors;
static uintptr_t        g_seenEntry;
static int              g_failures;
static const char*      g_case = "start";

#define EXPECT(rule, condition) do { \
    if (!(condition)) { \
        g_failures++; \
        printf("FAIL %s: line %d, %s: %s\n", rule, __LINE__, g_case, #condition); \
    } \
} while (0)

// ---- The rest of the kernel ----

SystemMachine_t* GetMachine(void) { return &g_machine; }
uuid_t CpuCoreId(SystemCpuCore_t* core) { return core == g_cores[1]; }
PlatformCpuCoreBlock_t* CpuCorePlatformBlock(SystemCpuCore_t* core) { return &g_blocks[core == g_cores[1]]; }
void LogAppendMessage(enum OSSysLogLevel level, const char* format, ...) { (void)format; g_errors += level == OSSYSLOGLEVEL_ERROR; }

// Interrupts are on after this, so another thread runs, and this one goes on at the other core.
static void
__OtherThreadRuns(void)
{
    EXPECT("translation", !HostIsMapped(0) && !HostIsMapped(1));
    for (int i = 0; i < ENTRIES_PER_PAGE; i++) {
        EXPECT("entry", atomic_load(&g_table.Pages[i]) == 0);
    }
    g_core = !g_core;
}

irqstate_t
ArchIrqStateDisable(void)
{
    irqstate_t previous = (irqstate_t)g_interruptsOn;
    g_interruptsOn = 0;
    return previous;
}

irqstate_t
ArchIrqStateRestore(irqstate_t state)
{
    irqstate_t previous = (irqstate_t)g_interruptsOn;
    g_interruptsOn = (int)state;
    if (g_interruptsOn) {
        __OtherThreadRuns();
    }
    return previous;
}

SystemCpuCore_t*
CpuCoreCurrent(void)
{
    SystemCpuCore_t* core = g_cores[g_core];
    if (g_interruptsOn) {
        __OtherThreadRuns();
    }
    return core;
}

uintptr_t
StaticMemoryPoolAllocate(StaticMemoryPool_t* pool, size_t size)
{
    EXPECT("create", pool == &g_machine.GlobalAccessMemory && size == PAGE_SIZE);
    if (g_addressesLeft == 0) {
        return 0;
    }
    return HostAddress(CORES - g_addressesLeft--);
}

PageTable_t*
MmVirtualGetTable(PAGE_MASTER_LEVEL* parent, PAGE_MASTER_LEVEL* directory, vaddr_t address, int isCurrent,
                  int create, int* update)
{
    (void)isCurrent;
    EXPECT("table", parent == NULL && directory == (PAGE_MASTER_LEVEL*)g_kernelpd);
    EXPECT("table", !create && (address == HostAddress(0) || address == HostAddress(1)));
    *update = 0;
    return g_hasTable ? &g_table : NULL;
}

void
memory_invalidate_addr(uintptr_t address)
{
    if (address == HostAddress(0) || address == HostAddress(1)) {
        HostUnmap(address == HostAddress(1));
    }
}

// The core uses an address that it has no translation for. Returns the frame, or -1.
int
CoreReadsEntry(int page)
{
    uintptr_t entry = atomic_load(&g_table.Pages[PAGE_TABLE_INDEX(HostAddress(page))]);

    EXPECT("core", page == g_core);
    EXPECT("interrupts", !g_interruptsOn);
    EXPECT("access", (entry & 0x3) == 0x3); // present and writable
    g_seenEntry = entry;
    for (int i = 0; i < HOST_FRAMES; i++) {
        if ((entry & ~(uintptr_t)0xFFF) == g_frames[i]) {
            return i;
        }
    }
    printf("FAIL frame: %s: the entry 0x%llx names no page of RAM\n", g_case, (unsigned long long)entry);
    fflush(NULL);
    return -1;
}

// ---- The checks ----

static void
__FillFrames(void)
{
    for (int i = 0; i < HOST_FRAMES; i++) {
        memset(HostFrame(i), PATTERN, PAGE_SIZE);
    }
}

// Expects zeros in this frame and the pattern in all others. -1 stands for no frame.
static void
__ExpectZeroed(
    int zeroed)
{
    for (int i = 0; i < HOST_FRAMES; i++) {
        const uint8_t* bytes = HostFrame(i);
        int            wrong = 0;

        for (int j = 0; j < PAGE_SIZE; j++) {
            wrong += bytes[j] != (i == zeroed ? 0 : PATTERN);
        }
        EXPECT("zeros", wrong == 0);
    }
}

static void
__TestZero(void)
{
    static const unsigned int flags[] = {
        MAPPING_USERSPACE | MAPPING_CLEAN, MAPPING_USERSPACE | MAPPING_CLEAN | MAPPING_READONLY,
        MAPPING_USERSPACE | MAPPING_CLEAN | MAPPING_NOCACHE
    };

    for (int start = 0; start < CORES; start++) {
        for (int on = 0; on < 2; on++) {
            for (int i = 0; i < COUNT(flags) * HOST_FRAMES; i++) {
                int frame = i % HOST_FRAMES;

                g_case = flags[i / HOST_FRAMES] & MAPPING_NOCACHE ? "uncached page" : "cached page";
                g_core = start;
                g_interruptsOn = on;
                __FillFrames();
                EXPECT("zeros", ArchMmuZeroFrame(g_frames[frame], flags[i / HOST_FRAMES]) == OS_EOK);
                __ExpectZeroed(frame);
                EXPECT("interrupts", g_interruptsOn == on);
                EXPECT("translation", !HostIsMapped(0) && !HostIsMapped(1));
                EXPECT("entry", atomic_load(&g_table.Pages[PAGE_TABLE_INDEX(HostAddress(start))]) == 0);

                // No program may use the address, and no core keeps the entry as a global one.
                EXPECT("access", (g_seenEntry & 0x104) == 0);
                EXPECT("memory-type", ((g_seenEntry & 0x10) != 0) == ((flags[i / HOST_FRAMES] & MAPPING_NOCACHE) != 0));
            }
        }
    }
}

static void
__TestRefused(void)
{
    static const paddr_t frames[] = { 0, 0x1008, 0x400001 };
    uintptr_t            address = g_blocks[0].ZeroingPage;

    g_core = 0;
    for (int i = 0; i < COUNT(frames); i++) {
        g_case = "no page";
        __FillFrames();
        g_errors = 0;
        EXPECT("refused", ArchMmuZeroFrame(frames[i], MAPPING_CLEAN) == OS_EINVALPARAMS && g_errors == 1);
        __ExpectZeroed(-1);
    }

    for (int on = 0; on < 2; on++) {
        g_case = "no address";
        g_core = 0;
        g_interruptsOn = on;
        g_blocks[0].ZeroingPage = 0;
        g_errors = 0;
        EXPECT("refused", ArchMmuZeroFrame(g_frames[1], MAPPING_CLEAN) == OS_ENOTSUPPORTED && g_errors == 1);
        EXPECT("interrupts", g_interruptsOn == on);
        g_blocks[0].ZeroingPage = address;

        g_case = "no table";
        g_core = 0;
        g_hasTable = 0;
        g_errors = 0;
        EXPECT("refused", ArchMmuZeroFrame(g_frames[1], MAPPING_CLEAN) == OS_ENOENT && g_errors == 1);
        EXPECT("interrupts", g_interruptsOn == on);
        g_hasTable = 1;
        __ExpectZeroed(-1);
    }
}

static void
__TestCreate(void)
{
    uintptr_t first;

    g_case = "create";
    EXPECT("create", X86ZeroingPageCreate(g_cores[0]) == OS_EOK && X86ZeroingPageCreate(g_cores[1]) == OS_EOK);
    first = g_blocks[0].ZeroingPage;
    EXPECT("create", first != 0 && g_blocks[1].ZeroingPage != 0 && first != g_blocks[1].ZeroingPage);

    // A second start of a core keeps the address.
    EXPECT("create", X86ZeroingPageCreate(g_cores[0]) == OS_EOK && g_blocks[0].ZeroingPage == first);
    EXPECT("create", g_errors == 0);

    g_blocks[1].ZeroingPage = 0;
    EXPECT("create", X86ZeroingPageCreate(g_cores[1]) == OS_EOOM && g_errors == 1 && g_blocks[1].ZeroingPage == 0);
    g_blocks[1].ZeroingPage = HostAddress(1);
}

int
main(void)
{
    HostStart();
    __TestCreate();
    __TestZero();
    __TestRefused();
    printf("zeroing a page of RAM, %d bits: %d failures\n", (int)sizeof(void*) * 8, g_failures);
    fflush(NULL);
    return g_failures == 0 ? 0 : 1;
}
