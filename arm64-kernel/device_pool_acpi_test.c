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
 * Device pool placement on ACPI machines (no Device Tree): below 2 GiB, else
 * below 4 GiB, else the free RAM entry with the lowest address that fits.
 * Runs the production device-pool.c, boot-memory.c, the generic platform's
 * device-pool-size.c and the shared memory_region.c on built memory maps, and
 * reads what MmuGetDevicePool logs.
 */

#define _POSIX_C_SOURCE 200809L

#include "../../kernel/arch/aarch64/common/device-pool.h"
#include "../../kernel/arch/aarch64/common/boot-memory.h"
#include "../../kernel/arch/aarch64/common/platform.h"
#include "../../kernel/arch/aarch64/common/private.h"
#include <arch/aarch64/arch.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <os/types/syslog.h>

#define TEST_MAX_ENTRIES 512
// The size the generic platform answers (common/device-pool-size.c).
#define POOL             0x1000000ULL
#define BLOCK            ARM64_BLOCK_SIZE

static struct VBootMemoryEntry g_entries[TEST_MAX_ENTRIES];
static struct VBoot            g_boot;
static unsigned int            g_count;

void LogAppendMessage(enum OSSysLogLevel level, const char* format, ...)
{
    (void)level;
    (void)format;
}

static void
__Reset(void)
{
    g_count = 0;
    // Loader and firmware memory at the bottom, as on a real machine.
    g_entries[g_count++] = (struct VBootMemoryEntry){ VBootMemoryType_Firmware, 0, 0, 0x100000, 0 };
}

static void
__Add(
    enum VBootMemoryType type,
    uint64_t             base,
    uint64_t             end)
{
    assert(g_count < TEST_MAX_ENTRIES && end > base);
    g_entries[g_count++] = (struct VBootMemoryEntry){ type, base, 0, end - base, 0 };
}

// Runs selection the way Arm64BootMemoryInitialize does: the map is
// validated, then the pool is chosen. Validation rejects RAM above the
// identity limit, so every map here lies below it. Returns what
// MmuGetDevicePool logs.
static char*
__Select(
    oserr_t               expected,
    PlatformDevicePool_t* poolOut)
{
    char*   output = NULL;
    size_t  length = 0;
    FILE*   realOutput;
    FILE*   realError;
    oserr_t status;

    g_boot = (struct VBoot){ .Magic = VBOOT_MAGIC, .Version = VBOOT_VERSION,
        .Memory = { g_count, sizeof(g_entries[0]), (uintptr_t)g_entries } };
    assert(Arm64ValidateBootMemory(&g_boot, ARM64_BOOT_IDENTITY_LIMIT) == OS_EOK);
    status = Arm64PrepareDevicePool(&g_boot);
    if (status != expected) {
        fprintf(stderr, "pool status %u, expected %u\n", status, expected);
    }
    assert(status == expected);

    // DEBUG and WARNING go to stdout in host builds, ERROR to stderr.
    fflush(stdout);
    fflush(stderr);
    realOutput = stdout;
    realError = stderr;
    stdout = open_memstream(&output, &length);
    stderr = stdout;
    assert(stdout != NULL);
    assert(MmuGetDevicePool(poolOut) == expected);
    assert(fclose(stdout) == 0);
    stdout = realOutput;
    stderr = realError;
    return output;
}

// The pool must lie inside one free RAM entry, be aligned to 2 MiB blocks and
// end at or below the identity limit.
static void
__CheckInsideFreeRam(
    const PlatformDevicePool_t* pool)
{
    bool inside = false;

    assert(pool->Length == POOL && pool->Base % BLOCK == 0 && !pool->Cached);
    assert(pool->Base < ARM64_BOOT_IDENTITY_LIMIT && pool->Length <= ARM64_BOOT_IDENTITY_LIMIT - pool->Base);
    for (unsigned int i = 0; i < g_count; i++) {
        if (g_entries[i].Type == VBootMemoryType_Available && pool->Base >= g_entries[i].PhysicalBase &&
            pool->Base + pool->Length <= g_entries[i].PhysicalBase + g_entries[i].Length) {
            inside = true;
        }
    }
    assert(inside);
}

// RAM below 2 GiB keeps the pool where the shared search alone puts it below
// 2 GiB, which is where every working machine had it before.
static void
__TestBelow2GiB(void)
{
    PlatformDevicePool_t pool;
    paddr_t              base;
    size_t               length;
    char*                log;

    // The QEMU virt map with 1 GiB: free RAM 0x48000000-0x7fffdfff.
    __Reset();
    __Add(VBootMemoryType_Firmware, 0x40000000, 0x48000000);
    __Add(VBootMemoryType_Available, 0x48000000, 0x7fffe000);
    __Add(VBootMemoryType_Firmware, 0x7fffe000, 0x80000000);
    log = __Select(OS_EOK, &pool);
    assert(SystemMemoryFitDeviceRegion(&g_boot, POOL, ARM64_MEMORY_MASK_LOW, BLOCK, &base, &length) == OS_EOK);
    assert(pool.Base == base && pool.Base == 0x7ee00000);
    __CheckInsideFreeRam(&pool);
    assert(strstr(log, "device pool at 0x7ee00000 placed below 2 GiB") != NULL);
    assert(strstr(log, "32-bit") == NULL);
    free(log);

    // RAM on both sides of 2 GiB: still below 2 GiB, not higher.
    __Reset();
    __Add(VBootMemoryType_Available, 0x40000000, 0x100000000ULL);
    log = __Select(OS_EOK, &pool);
    assert(pool.Base == 0x80000000 - POOL);
    free(log);
}

// The laptop: no RAM below 2 GiB, free RAM up to 4 GiB with holes, RAM from
// 34 GiB to 64 GiB, and a free 16 GiB bank at 544 GiB.
static void
__TestBelow4GiB(void)
{
    PlatformDevicePool_t pool;
    char*                log;

    __Reset();
    __Add(VBootMemoryType_Available, 0x81a60000, 0x81bc0000);
    __Add(VBootMemoryType_Reserved, 0x81bc0000, 0x81c00000);
    __Add(VBootMemoryType_Available, 0x81c00000, 0x83f00000);
    __Add(VBootMemoryType_Reserved, 0x83f00000, 0x84400000);
    __Add(VBootMemoryType_Available, 0x84400000, 0xa8f00000);
    __Add(VBootMemoryType_Firmware, 0xa8f00000, 0xa9000000);
    __Add(VBootMemoryType_Reserved, 0xa9000000, 0xa9100000);
    __Add(VBootMemoryType_Available, 0xa9100000, 0xd6da0000);
    __Add(VBootMemoryType_NVS, 0xd6da0000, 0xd6e00000);
    __Add(VBootMemoryType_ACPI, 0xd6e00000, 0xd6f00000);
    __Add(VBootMemoryType_Available, 0xd6f00000, 0xf9a20000);
    __Add(VBootMemoryType_Reserved, 0xf9a20000, 0xfade7000);
    __Add(VBootMemoryType_Available, 0xfadf0000, 0xff800000);
    __Add(VBootMemoryType_Firmware, 0xff800000, 0x100000000ULL);
    __Add(VBootMemoryType_Available, 0x880000000ULL, 0x8c0000000ULL);
    __Add(VBootMemoryType_Available, 0x8c0000000ULL, 0x1000000000ULL);
    __Add(VBootMemoryType_Available, 0x8800000000ULL, 0x8c00000000ULL);
    log = __Select(OS_EOK, &pool);
    assert(pool.Base == 0xff800000 - POOL);
    __CheckInsideFreeRam(&pool);
    assert(strstr(log, "placed below 4 GiB") != NULL && strstr(log, "32-bit") == NULL);
    free(log);
}

// RAM only above 4 GiB: the lowest free RAM entry that holds the pool, even
// though a higher one is larger, with the 32-bit warning.
static void
__TestLowestRam(void)
{
    PlatformDevicePool_t pool;
    char*                log;

    __Reset();
    __Add(VBootMemoryType_Available, 0x900000000ULL, 0x940000000ULL);
    __Add(VBootMemoryType_Available, 0x300000000ULL, 0x300800000ULL);
    __Add(VBootMemoryType_Available, 0x400000000ULL, 0x404000000ULL);
    __Add(VBootMemoryType_Available, 0x880000000ULL, 0x8c0000000ULL);
    log = __Select(OS_EOK, &pool);
    assert(pool.Base == 0x404000000ULL - POOL);
    __CheckInsideFreeRam(&pool);
    assert(strstr(log, "placed in the lowest RAM that fits, above 4 GiB") != NULL);
    assert(strstr(log, "devices limited to 32-bit addresses cannot use it without translation") != NULL);
    free(log);

    // Free RAM below 4 GiB in 8 MiB pieces only: too small for the pool, so
    // it goes to the lowest RAM above 4 GiB.
    __Reset();
    for (uint64_t base = 0x80000000; base < 0x100000000ULL; base += 0x1000000) {
        __Add(VBootMemoryType_Available, base, base + 0x800000);
    }
    __Add(VBootMemoryType_Available, 0x880000000ULL, 0x8c0000000ULL);
    log = __Select(OS_EOK, &pool);
    assert(pool.Base == 0x8c0000000ULL - POOL);
    assert(strstr(log, "lowest RAM that fits") != NULL);
    free(log);
}

static void
__TestNothingFits(void)
{
    PlatformDevicePool_t pool = { .Base = 0xfeed, .Length = 0xfeed, .Cached = true };
    char*                log;

    // Only small pieces of free RAM.
    __Reset();
    __Add(VBootMemoryType_Available, 0x40000000, 0x40800000);
    __Add(VBootMemoryType_Available, 0xc0000000, 0xc0800000);
    __Add(VBootMemoryType_Available, 0x900000000ULL, 0x900800000ULL);
    log = __Select(OS_ENOENT, &pool);
    assert(pool.Base == 0xfeed && pool.Length == 0xfeed && Arm64SelectedDevicePool().Length == 0);
    assert(strstr(log, "device pool unavailable") != NULL);
    assert(strstr(log, "no free RAM fits the pool below 2 GiB, below 4 GiB or in any free RAM entry"));
    free(log);

    // Free RAM that ends exactly at the identity limit holds the pool at its
    // end.
    __Reset();
    __Add(VBootMemoryType_Available, ARM64_BOOT_IDENTITY_LIMIT - POOL, ARM64_BOOT_IDENTITY_LIMIT);
    log = __Select(OS_EOK, &pool);
    assert(pool.Base == ARM64_BOOT_IDENTITY_LIMIT - POOL);
    free(log);
}

// A pool the boot loader marked wins over the platform size and keeps its own
// length, even where a pool of the platform size would fit higher.
static void
__TestLoaderPool(void)
{
    PlatformDevicePool_t pool;
    char*                log;

    __Reset();
    __Add(VBootMemoryType_Available, 0x40000000, 0x60000000);
    __Add(VBootMemoryType_DevicePool, 0x60000000, 0x60400000);
    __Add(VBootMemoryType_Available, 0x60400000, 0x80000000);
    log = __Select(OS_EOK, &pool);
    assert(pool.Base == 0x60000000 && pool.Length == 0x400000 && !pool.Cached);
    assert(strstr(log, "device pool at 0x60000000 placed below 2 GiB") != NULL);
    free(log);
}

int
main(void)
{
    assert(Arm64PlatformDevicePoolSize() == POOL);
    __TestBelow2GiB();
    __TestBelow4GiB();
    __TestLowestRam();
    __TestNothingFits();
    __TestLoaderPool();
    puts("ACPI device pool: platform size, below 2 GiB, below 4 GiB, lowest RAM, no fit, identity limit "
         "and loader pool cases passed");
    return 0;
}
