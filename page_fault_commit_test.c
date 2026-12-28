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
 *
 *
 * The commit of a reserved page when it is first touched (DebugPageFault).
 *
 * The real page fault handler runs here with a fake memory space. The faults are
 * at addresses inside three real pages of this program, which are filled with a
 * pattern. The handler must never write there, as another thread of the program
 * may use the page already. It checks:
 *   - the page is committed by its first address, wherever the fault was,
 *   - the frame of a MEMORY_CLEAN mapping is zeroed first and committed after that,
 *     also when the mapping is read-only,
 *   - the frame goes back when another thread was first, or when something fails,
 *   - a page that was not asked to be clean is not zeroed,
 *   - a trap page is reported and left alone, as its handler commits it.
 */

#include <debug.h>
#include <machine.h>
#include <memoryspace.h>
#include <shm/shm.h>
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define PAGE       4096UL
#define PAGE_COUNT 3
#define PATTERN    0xa5
#define SHM_TAG    12
#define FRAME      0x7ff3000UL // The frame that the allocator hands out.
#define FAULT_PAGE 1 // The page in the middle. The other two must stay as they are.

static uint8_t              g_memory[PAGE_COUNT * PAGE] __attribute__((aligned(4096)));
static MemorySpace_t        g_space;
static OSMemoryDescriptor_t g_descriptor;
static oserr_t              g_queryStatus;
static oserr_t              g_commitStatus;
static oserr_t              g_shmStatus;
static vaddr_t              g_commitAddress;
static int                  g_commits;
static int                  g_shmCommits;
static vaddr_t              g_shmAddress;
static oserr_t              g_allocateStatus;
static oserr_t              g_zeroStatus;
static unsigned int         g_zeroFlags;
static uintptr_t            g_committedFrame;

// The steps in the order in which they were done, one letter each: A allocate, Z zero,
// C commit and F free.
static char                 g_steps[8];

static uintptr_t
__FaultPage(void)
{
    return (uintptr_t)&g_memory[FAULT_PAGE * PAGE];
}

static void
__Step(
    _In_ char step)
{
    size_t count = strlen(g_steps);

    assert(count < sizeof(g_steps) - 1);
    g_steps[count] = step;
}

oserr_t
AllocatePhysicalMemory(
    _In_  size_t     pageMask,
    _In_  int        pageCount,
    _Out_ uintptr_t* pages)
{
    assert(pageMask == 0 && pageCount == 1);
    __Step('A');
    if (g_allocateStatus == OS_EOK) {
        *pages = FRAME;
    }
    return g_allocateStatus;
}

void
FreePhysicalMemory(
    _In_ int              pageCount,
    _In_ const uintptr_t* pages)
{
    assert(pageCount == 1 && *pages == FRAME);
    __Step('F');
}

oserr_t
ArchMmuZeroFrame(
    _In_ paddr_t      frame,
    _In_ unsigned int flags)
{
    assert(frame == FRAME);
    g_zeroFlags = flags;
    __Step('Z');
    return g_zeroStatus;
}

MemorySpace_t*
GetCurrentMemorySpace(void)
{
    return &g_space;
}

size_t
GetMemorySpacePageSize(void)
{
    return PAGE;
}

oserr_t
MemorySpaceQuery(
    _In_ MemorySpace_t*        memorySpace,
    _In_ vaddr_t               address,
    _In_ OSMemoryDescriptor_t* descriptor)
{
    assert(memorySpace == &g_space);
    assert(address / PAGE == __FaultPage() / PAGE);
    if (g_queryStatus == OS_EOK) {
        *descriptor = g_descriptor;
    }
    return g_queryStatus;
}

oserr_t
MemorySpaceCommit(
    _In_ MemorySpace_t* memorySpace,
    _In_ vaddr_t        address,
    _In_ uintptr_t*     physicalAddressValues,
    _In_ size_t         size,
    _In_ size_t         pageMask,
    _In_ unsigned int   placementFlags)
{
    assert(memorySpace == &g_space && physicalAddressValues != NULL);
    assert(size == PAGE && pageMask == 0);
    // A frame of the caller is only used with this flag. Without it the commit takes one.
    assert(placementFlags == 0 || placementFlags == MAPPING_PHYSICAL_FIXED);
    g_committedFrame = placementFlags == MAPPING_PHYSICAL_FIXED ? *physicalAddressValues : 0;
    __Step('C');
    g_commitAddress = address;
    g_commits++;
    return g_commitStatus;
}

oserr_t
SHMCommitFault(
    _In_ uuid_t  shmID,
    _In_ vaddr_t mappingAddress,
    _In_ vaddr_t faultAddress)
{
    assert(shmID == SHM_TAG && mappingAddress == g_descriptor.StartAddress);
    g_shmAddress = faultAddress;
    g_shmCommits++;
    return g_shmStatus;
}

static void
__Reset(
    _In_ unsigned int attributes)
{
    memset(g_memory, PATTERN, sizeof(g_memory));
    g_descriptor = (OSMemoryDescriptor_t) {
        .SHMTag = UUID_INVALID,
        .StartAddress = (uintptr_t)g_memory,
        .AllocationSize = sizeof(g_memory),
        .Attributes = attributes
    };
    g_queryStatus = OS_EOK;
    g_commitStatus = OS_EOK;
    g_shmStatus = OS_EOK;
    g_commitAddress = 0;
    g_commits = 0;
    g_shmCommits = 0;
    g_shmAddress = 0;
    g_allocateStatus = OS_EOK;
    g_zeroStatus = OS_EOK;
    g_zeroFlags = 0;
    g_committedFrame = 0;
    memset(g_steps, 0, sizeof(g_steps));
}

static enum OSPageFaultCode
__Fault(
    _In_ size_t offset)
{
    Context_t context;

    memset(&context, 0, sizeof(context));
    return DebugPageFault(&context, __FaultPage() + offset);
}

// Expects these steps for the page. The handler never writes through the address of the
// program.
static void
__ExpectSteps(
    _In_ const char* steps)
{
    bool commits = strchr(steps, 'C') != NULL;

    assert(strcmp(g_steps, steps) == 0);
    assert(g_commits == (commits ? 1 : 0) && g_shmCommits == 0);
    assert(g_commitAddress == (commits ? __FaultPage() : 0));
    for (size_t i = 0; i < sizeof(g_memory); i++) {
        assert(g_memory[i] == PATTERN);
    }
}

static void
__TestCleanPage(void)
{
    static const size_t       offsets[] = { 0, 1, 8, PAGE / 2 + 3, PAGE - 1 };
    static const unsigned int attributes[] = {
        MAPPING_USERSPACE | MAPPING_CLEAN,
        MAPPING_USERSPACE | MAPPING_CLEAN | MAPPING_STACK,
        MAPPING_USERSPACE | MAPPING_CLEAN | MAPPING_READONLY,
        MAPPING_USERSPACE | MAPPING_CLEAN | MAPPING_NOCACHE
    };

    for (size_t i = 0; i < SIZEOF_ARRAY(attributes); i++) {
        for (size_t j = 0; j < SIZEOF_ARRAY(offsets); j++) {
            __Reset(attributes[i]);
            assert(__Fault(offsets[j]) == OSPAGEFAULT_RESULT_MAPPED);
            __ExpectSteps("AZC");
            assert(g_committedFrame == FRAME);
            assert((g_zeroFlags & MAPPING_NOCACHE) == (attributes[i] & MAPPING_NOCACHE));
        }
    }
    puts("page fault: a clean page is zeroed first and committed by its first byte after that");
}

static void
__TestOtherPages(void)
{
    static const unsigned int attributes[] = {
        MAPPING_USERSPACE,
        MAPPING_USERSPACE | MAPPING_READONLY,
    };

    for (size_t i = 0; i < SIZEOF_ARRAY(attributes); i++) {
        __Reset(attributes[i]);
        assert(__Fault(20) == OSPAGEFAULT_RESULT_MAPPED);
        __ExpectSteps("C");
        assert(g_committedFrame == 0);
    }

    // Kernel memory has no allocation record.
    __Reset(MAPPING_CLEAN);
    g_queryStatus = OS_ENOENT;
    assert(__Fault(20) == OSPAGEFAULT_RESULT_MAPPED);
    __ExpectSteps("C");
    puts("page fault: pages without the clean flag are not zeroed");
}

static void
__TestCommitResults(void)
{
    // Another thread touched the page first and may have written to it already.
    __Reset(MAPPING_USERSPACE | MAPPING_CLEAN);
    g_commitStatus = OS_EEXISTS;
    assert(__Fault(20) == OSPAGEFAULT_RESULT_MAPPED);
    __ExpectSteps("AZCF");
    __Reset(MAPPING_USERSPACE);
    g_commitStatus = OS_EEXISTS;
    assert(__Fault(20) == OSPAGEFAULT_RESULT_MAPPED);
    __ExpectSteps("C");

    // The page was freed in the meantime.
    __Reset(MAPPING_USERSPACE | MAPPING_CLEAN);
    g_commitStatus = OS_ENOENT;
    assert(__Fault(20) == OSPAGEFAULT_RESULT_FAULT);
    __ExpectSteps("AZCF");

    __Reset(MAPPING_USERSPACE | MAPPING_CLEAN);
    g_zeroStatus = OS_EINVALPARAMS;
    assert(__Fault(20) == OSPAGEFAULT_RESULT_FAULT);
    __ExpectSteps("AZF");

    __Reset(MAPPING_USERSPACE | MAPPING_CLEAN);
    g_allocateStatus = OS_EOOM;
    assert(__Fault(20) == OSPAGEFAULT_RESULT_FAULT);
    __ExpectSteps("A");
    puts("page fault: a frame that is not used goes back");
}

static void
__TestNoCommit(void)
{
    // A freed page and the guard page of a stack are never committed.
    __Reset(MAPPING_USERSPACE | MAPPING_CLEAN);
    g_descriptor.AllocationSize = 0;
    assert(__Fault(20) == OSPAGEFAULT_RESULT_FAULT && g_commits == 0);
    __Reset(MAPPING_USERSPACE | MAPPING_CLEAN | MAPPING_STACK);
    g_descriptor.StartAddress = __FaultPage() + PAGE;
    assert(__Fault(20) == OSPAGEFAULT_RESULT_OVERFLOW && g_commits == 0);

    // Shared memory gets the address of the fault and commits the page itself.
    __Reset(MAPPING_USERSPACE | MAPPING_CLEAN);
    g_descriptor.SHMTag = SHM_TAG;
    assert(__Fault(20) == OSPAGEFAULT_RESULT_MAPPED);
    assert(g_commits == 0 && g_steps[0] == 0);
    assert(g_shmCommits == 1 && g_shmAddress == __FaultPage() + 20);
    puts("page fault: freed pages, guard pages and shared memory go their own way");
}

// The handler in userspace commits a trap page once it has filled it. Its commit
// fails if the page fault has committed the page before.
static void
__TestTrapPage(void)
{
    static const unsigned int attributes[] = {
        MAPPING_USERSPACE | MAPPING_TRAPPAGE,
        MAPPING_USERSPACE | MAPPING_TRAPPAGE | MAPPING_CLEAN,
        MAPPING_USERSPACE | MAPPING_TRAPPAGE | MAPPING_READONLY
    };

    for (size_t i = 0; i < SIZEOF_ARRAY(attributes); i++) {
        for (int shared = 0; shared < 2; shared++) {
            __Reset(attributes[i]);
            g_descriptor.SHMTag = shared ? SHM_TAG : UUID_INVALID;
            assert(__Fault(100) == OSPAGEFAULT_RESULT_TRAP);
            assert(g_commits == 0 && g_shmCommits == 0 && g_steps[0] == 0);
        }
    }

    // A page of the mapping that was freed again is an ordinary fault.
    __Reset(attributes[0]);
    g_descriptor.AllocationSize = 0;
    assert(__Fault(100) == OSPAGEFAULT_RESULT_FAULT && g_commits == 0);
    puts("page fault: a trap page is reported and left to its handler");
}

int
main(void)
{
    __TestCleanPage();
    __TestOtherPages();
    __TestCommitResults();
    __TestNoCommit();
    __TestTrapPage();
    return 0;
}
