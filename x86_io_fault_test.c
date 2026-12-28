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
 * Host test of the I/O permission map refresh in the x86 general protection
 * fault handler (kernel/arch/x86/exceptions/tss.c). It builds the
 * production TssUpdateOnFault together with the production TssIoNeedsUpdate
 * and TssUpdateIo of the gdt.c of the build's width. x86_io_fault_test.py
 * builds it as an AMD64 program (x64/gdt.c) and as an i386 program
 * (x32/gdt.c).
 */

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef IO_FAULT_SOURCE
#define IO_FAULT_SOURCE "../kernel/arch/x86/exceptions/tss.c"
#endif

#ifndef GDT_SOURCE
#if defined(__i386__)
#define GDT_SOURCE "../kernel/arch/x86/descriptors/gdt-x32.c"
#else
#define GDT_SOURCE "../kernel/arch/x86/descriptors/gdt-x64.c"
#endif
#endif

#include IO_FAULT_SOURCE
#include GDT_SOURCE

// gdt.c refers to these from the functions this test does not call.
void GdtInstall(void) { abort(); }
void TssInstall(int gdtIndex) { (void)gdtIndex; abort(); }
void* kmalloc(size_t length) { (void)length; abort(); }
void kfree(void* memory) { (void)memory; abort(); }
MemorySpace_t* GetCurrentMemorySpace(void) { abort(); }

// Selectors as the processor pushes them: the kernel code segment at level 0
// and the user code segment with requested privilege level 3.
#define KERNEL_CS GDT_KCODE_SEGMENT
#define USER_CS   (GDT_UCODE_SEGMENT | 0x3)

// The test port. Its bit is 0 (granted) in the memory space map and 1
// (denied) in the old TSS copy.
#define TEST_PORT 0x80

static TssDescriptor_t        g_tss;
static PlatformCpuCoreBlock_t g_coreBlock = { .Tss = &g_tss };
static uint8_t                g_spaceMap[GDT_IOMAP_SIZE];
static int                    g_failures;

#define CHECK(condition, message) do { \
        if (!(condition)) { \
            fprintf(stderr, "FAIL: %s (line %d)\n", message, __LINE__); \
            g_failures++; \
        } \
    } while (0)

static void
__SetupStaleTss(void)
{
    // An application map starts with every port denied.
    memset(g_spaceMap, 0xFF, sizeof(g_spaceMap));
    memset(&g_tss.IoMap[0], 0xFF, GDT_IOMAP_SIZE);

    // Another core granted the port in the memory space map only.
    g_spaceMap[TEST_PORT / 8] &= (uint8_t)~(1U << (TEST_PORT % 8));
}

static Context_t
__Fault(
    _In_ unsigned int codeSegment)
{
    Context_t context;
    memset(&context, 0, sizeof(context));
    context.Irq       = 13;
    context.ErrorCode = 0;
    context.Cs        = codeSegment;
    CONTEXT_IP(&context) = 0x1000;
    return context;
}

static void
__TestMapsDiffer(void)
{
    Context_t context;

    __SetupStaleTss();
    context = __Fault(USER_CS);
    CHECK(TssUpdateOnFault(&context, &g_coreBlock, g_spaceMap) == true,
          "differing maps in user mode must be copied and the instruction run again");
    CHECK(memcmp(&g_tss.IoMap[0], g_spaceMap, GDT_IOMAP_SIZE) == 0,
          "the TSS must hold the memory space map after the copy");

    // The instruction runs again. If it faults a second time, the maps are
    // equal and the fault is real.
    CHECK(TssUpdateOnFault(&context, &g_coreBlock, g_spaceMap) == false,
          "a second fault after the copy must be a real fault");
}

static void
__TestLastByteDiffers(void)
{
    Context_t context;

    memset(g_spaceMap, 0xFF, sizeof(g_spaceMap));
    memset(&g_tss.IoMap[0], 0xFF, GDT_IOMAP_SIZE);
    g_spaceMap[GDT_IOMAP_SIZE - 1] = 0x7F;

    context = __Fault(USER_CS);
    CHECK(TssUpdateOnFault(&context, &g_coreBlock, g_spaceMap) == true,
          "a difference in the last byte of the map (port 0xFFFF) must be found");
    CHECK(g_tss.IoMap[GDT_IOMAP_SIZE - 1] == 0x7F,
          "the last byte must be copied");
}

static void
__TestMapsEqual(void)
{
    Context_t context;

    __SetupStaleTss();
    memcpy(&g_tss.IoMap[0], g_spaceMap, GDT_IOMAP_SIZE);
    context = __Fault(USER_CS);
    CHECK(TssUpdateOnFault(&context, &g_coreBlock, g_spaceMap) == false,
          "equal maps must leave the fault to the normal path");
}

static void
__TestKernelFault(void)
{
    Context_t context;
    uint8_t   before[GDT_IOMAP_SIZE];

    __SetupStaleTss();
    memcpy(before, &g_tss.IoMap[0], GDT_IOMAP_SIZE);
    context = __Fault(KERNEL_CS);
    CHECK(TssUpdateOnFault(&context, &g_coreBlock, g_spaceMap) == false,
          "a kernel mode fault must never be retried");
    CHECK(memcmp(&g_tss.IoMap[0], before, GDT_IOMAP_SIZE) == 0,
          "a kernel mode fault must leave the TSS unchanged");
}

static void
__TestNullMap(void)
{
    Context_t context;
    uint8_t   before[GDT_IOMAP_SIZE];

    __SetupStaleTss();
    memcpy(before, &g_tss.IoMap[0], GDT_IOMAP_SIZE);
    context = __Fault(USER_CS);
    CHECK(TssUpdateOnFault(&context, &g_coreBlock, NULL) == false,
          "a memory space without a map must leave the fault to the normal path");
    CHECK(memcmp(&g_tss.IoMap[0], before, GDT_IOMAP_SIZE) == 0,
          "a memory space without a map must leave the TSS unchanged");
}

static void
__TestSameMap(void)
{
    Context_t context;

    // The kernel memory space points at the map of the boot core's TSS.
    __SetupStaleTss();
    context = __Fault(USER_CS);
    CHECK(TssIoNeedsUpdate(&g_coreBlock, &g_tss.IoMap[0]) == false,
          "the TSS map compared with itself must be equal");
    CHECK(TssUpdateOnFault(&context, &g_coreBlock, &g_tss.IoMap[0]) == false,
          "the TSS map itself as the memory space map must be a real fault");
}

int
main(void)
{
    __TestMapsDiffer();
    __TestLastByteDiffers();
    __TestMapsEqual();
    __TestKernelFault();
    __TestNullMap();
    __TestSameMap();
    if (g_failures != 0) {
        fprintf(stderr, "%d checks failed\n", g_failures);
        return 1;
    }
    printf("x86 I/O map refresh: all checks passed\n");
    return 0;
}
