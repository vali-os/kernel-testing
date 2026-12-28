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
 * Host test of the copies between the kernel and a program on x86.
 *
 * The production assembly (memory/usercopy.s) copies between real pages of the host. A few of
 * them play the memory of a program. Each has an entry in a made-up page table, and the host
 * gives the page the rights of that entry. When the CPU faults, the production page fault
 * handler (exceptions.c) gets the fault and decides with the production code of
 * components/usercopy.c and memory/space/usercopy.c.
 *
 * So the copy really stops in the middle and goes on, or ends at the exit. The test puts the
 * border between a good and a bad page at every byte of a copy.
 *
 * Each rule has a name. A broken rule prints one line, "FAIL <name>: ...".
 */
#include <arch/mmu.h>
#include <arch/thread.h>
#include <arch/utils.h>
#include <arch/x86/arch.h>
#include <x86/memory.h>
#include <x86/usercopy.h>
#include <component/cpu.h>
#include <debug.h>
#include <handles/global.h>
#include <log.h>
#include <machine.h>
#include <memoryspace.h>
#include <threading.h>
#include "../kernel/memory/space/private.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "x86_user_copy_host.h"

#define COUNT(a) ((int)(sizeof(a) / sizeof((a)[0])))

// The memory of the program, and a kernel buffer whose second page can be taken away. The
// addresses are free on the host, for programs of both word sizes.
#define USER_BASE    0x50000000UL
#define USER_PAGES   6
#define KERNEL_BASE  0x58000000UL
#define KERNEL_PAGES 6

// The bits of the error code, from the manual of the CPU.
#define FAULT_PRESENT  0x01
#define FAULT_WRITE    0x02
#define FAULT_USER     0x04
#define FAULT_RESERVED 0x08
#define FAULT_FETCH    0x10
#define FAULT_KEY      0x20

#define LONG_MAX_SHORT 90 // Longer than what the routines copy without a string instruction
#define STOPPED        0x100

#define USER MAPPING_USERSPACE
#define DONE MAPPING_COMMIT
#define READ MAPPING_READONLY

enum PageKind {
    PAGE_WRITABLE,
    PAGE_CONSTANT,
    PAGE_RESERVED_WRITABLE,
    PAGE_RESERVED_CONSTANT,
    PAGE_EMPTY,          // no mapping, a guard page or a page that was freed
    PAGE_NO_TABLE,       // the query of the attributes fails
    PAGE_FOR_HANDLER,    // only a handler of the program can fill it
    PAGE_NO_MEMORY,      // reserved, and no memory is left
    PAGE_OLD_COPY,       // writable, but the CPU still has an old entry
    PAGE_KERNEL,         // an entry without the rights of a program
    PAGE_KIND_COUNT
};

static const struct {
    const char*  Name;
    unsigned int Attributes;
} g_kinds[PAGE_KIND_COUNT] = {
    { "a writable page", USER | DONE },
    { "a read-only page", USER | DONE | READ },
    { "a reserved page", USER },
    { "a reserved read-only page", USER | READ },
    { "an empty entry", 0 },
    { "no page table", 0 },
    { "a page for a handler of the program", USER },
    { "a reserved page without memory left", USER },
    { "a page with an old copy", USER | DONE },
    { "a page of the kernel", DONE },
};

static struct {
    enum PageKind Kind;
    unsigned int  Attributes;
} g_pages[USER_PAGES];

static struct {
    int  Faults;
    int  Fills;
    int  Locks;
    int  Queries;
    int  Invalidations;
    int  Signals;
    int  Errors;
    char Log[512];
} g_seen;

static SystemMachine_t  g_machine;
static MemorySpace_t    g_space;
static struct MSContext g_context;
static int              g_locked;
static int              g_interruptsOff;
static unsigned int     g_extraError;    // more bits for the error code
static int              g_vanishAfter;   // queries until the pages lose their memory, or -1
static unsigned int     g_vanishTo;      // what their entries hold then
static int              g_direction;     // the CPU flag is set before a copy
static void*            g_stop[5];
static char             g_case[200];
static int              g_failures;
static int              g_copies;

#define EXPECT(rule, condition) do { \
    if (!(condition)) { \
        g_failures++; \
        if (g_failures < 60) { printf("FAIL %s: line %d, %s: %s\n", rule, __LINE__, g_case, #condition); } \
    } \
} while (0)

extern void ExceptionEntry(Context_t* context);

// ---- The routines of the assembly file, which the runner gives the prefix asm_ ----

#if defined(__i386__)
#define KERNEL_CALL
#else
#define KERNEL_CALL __attribute__((ms_abi))
#endif
extern int KERNEL_CALL asm_CopyUserMayFill(void*, const void*, size_t);
extern int KERNEL_CALL asm_CopyUserMustNotFill(void*, const void*, size_t);
extern const char asm_CopyUserMayFillBegin[], asm_CopyUserMayFillEnd[], asm_CopyUserMayFillExit[];
extern const char asm_CopyUserMustNotFillBegin[], asm_CopyUserMustNotFillEnd[], asm_CopyUserMustNotFillExit[];

// Calls a routine and checks that it keeps what belongs to the caller, on every way out.
static int
__Call(
    int KERNEL_CALL (*routine)(void*, const void*, size_t),
    void*             destination,
    const void*       source,
    size_t            length)
{
    int       result;
    uintptr_t first = 0x1234, second = 0x5678, before = 0, after = 1;

    g_copies++;
    if (g_direction) {
        __asm__ __volatile__("std");
    }
#if defined(__i386__)
    __asm__ __volatile__(
        "movl %%esp, %[before]\n"
        "pushl %[length]\n pushl %[source]\n pushl %[destination]\n"
        "movl $0x1234, %%esi\n movl $0x5678, %%edi\n"
        "call *%%ecx\n"
        "addl $12, %%esp\n"
        "movl %%esi, %[first]\n movl %%edi, %[second]\n movl %%esp, %[after]\n cld\n"
        : "=a" (result), [first] "=m" (first), [second] "=m" (second), [before] "=m" (before), [after] "=m" (after)
        : "c" (routine), [length] "a" (length), [source] "d" (source), [destination] "b" (destination)
        : "esi", "edi", "memory", "cc");
#else
    register const void* sourceRegister __asm__("rdx") = source;
    register size_t      lengthRegister __asm__("r8") = length;
    register void*       routineRegister __asm__("rax") = (void*)routine;
    __asm__ __volatile__(
        "movq %%rsp, %%rbx\n subq $32, %%rsp\n andq $-16, %%rsp\n movq %%rsp, %%r12\n"
        "movq $0x1234, %%rsi\n movq $0x5678, %%rdi\n"
        "call *%%rax\n"
        "movq %%rsp, %%r13\n movq %%rbx, %%rsp\n"
        "movq %%rsi, %[first]\n movq %%rdi, %[second]\n movq %%r12, %[before]\n movq %%r13, %[after]\n cld\n"
        : "+r" (routineRegister), "+c" (destination), "+r" (sourceRegister), "+r" (lengthRegister),
          [first] "=m" (first), [second] "=m" (second), [before] "=m" (before), [after] "=m" (after)
        : : "rsi", "rdi", "rbx", "r12", "r13", "r9", "r10", "r11", "memory", "cc");
    result = (int)(uintptr_t)routineRegister;
#endif
    EXPECT("registers", first == 0x1234 && second == 0x5678 && before == after);
    return result;
}

int CopyUserMayFill(void* destination, const void* source, size_t length)
{ return __Call(asm_CopyUserMayFill, destination, source, length); }
int CopyUserMustNotFill(void* destination, const void* source, size_t length)
{ return __Call(asm_CopyUserMustNotFill, destination, source, length); }

// ---- The rest of the kernel ----

SystemMachine_t* GetMachine(void) { return &g_machine; }
static uintptr_t g_cr2;
uintptr_t __getcr2(void) { return g_cr2; }
SystemCpuCore_t* CpuCoreCurrent(void) { return NULL; }
Thread_t* CpuCoreCurrentThread(SystemCpuCore_t* core) { (void)core; return (Thread_t*)&g_machine; }
const char* ThreadName(Thread_t* thread) { (void)thread; return "tester"; }
MemorySpace_t* GetCurrentMemorySpace(void) { return &g_space; }
size_t GetMemorySpacePageSize(void) { return PAGE_SIZE; }
void LogEnterPanicMode(void) { }
oserr_t ArchThreadContextDump(Context_t* context) { (void)context; return OS_EOK; }
MemorySpace_t* ThreadMemorySpace(Thread_t* thread) { (void)thread; abort(); }
PlatformCpuCoreBlock_t* CpuCorePlatformBlock(SystemCpuCore_t* core) { (void)core; abort(); }
oserr_t DebugSingleStep(Context_t* context) { (void)context; abort(); }
oserr_t DebugBreakpoint(Context_t* context) { (void)context; abort(); }
bool TssUpdateOnFault(Context_t* context, PlatformCpuCoreBlock_t* block, const uint8_t* ioMap)
{ (void)context; (void)block; (void)ioMap; abort(); }
void ArchMmuSyncCode(MemorySpace_t* space, vaddr_t address, size_t length) { (void)space; (void)address; (void)length; abort(); }
void* LookupGlobalHandle(uuid_t handle, HandleType_t type) { (void)handle; (void)type; return &g_context; }
void MutexLock(Mutex_t* mutex) { (void)mutex; g_seen.Locks++; g_locked = 1; }
oserr_t MutexTryLock(Mutex_t* mutex) { MutexLock(mutex); return OS_EOK; }
void MutexUnlock(Mutex_t* mutex) { (void)mutex; g_locked = 0; }

void
LogAppendMessage(
    enum OSSysLogLevel level,
    const char*        format,
    ...)
{
    size_t  length = strlen(g_seen.Log);
    va_list arguments;

    if (level != OSSYSLOGLEVEL_ERROR) {
        return;
    }
    g_seen.Errors++;
    va_start(arguments, format);
    vsnprintf(&g_seen.Log[length], sizeof(g_seen.Log) - length, format, arguments);
    va_end(arguments);
}

void
DebugPanic(
    int         scope,
    Context_t*  context,
    const char* message,
    ...)
{
    (void)scope;
    (void)context;
    (void)message;
    __builtin_longjmp(g_stop, 1);
}

void
SignalExecuteLocalThreadTrap(
    Context_t*   context,
    int          signal,
    unsigned int flags,
    void*        argument0,
    void*        argument1)
{
    (void)signal; (void)flags; (void)argument0; (void)argument1;
    // The real one stops the kernel for code of the kernel image. All code of the test that
    // can fault plays the kernel.
    g_seen.Signals++;
    DebugPanic(FATAL_SCOPE_KERNEL, context, "Crash at address");
}

static uintptr_t __PageAddress(int page) { return USER_BASE + (uintptr_t)page * PAGE_SIZE; }

// Gives the page of the host the rights that the entry has.
static void
__ApplyEntry(
    int page)
{
    unsigned int attributes = g_pages[page].Attributes;

    HostSetRights(__PageAddress(page), !(attributes & DONE) ? HOST_NONE : (attributes & READ) ? HOST_READ : HOST_WRITE);
}

oserr_t
GetMemorySpaceAttributes(
    MemorySpace_t* memorySpace,
    vaddr_t        address,
    size_t         length,
    unsigned int*  attributes)
{
    int page = (int)((address - USER_BASE) / PAGE_SIZE);

    g_seen.Queries++;
    EXPECT("query", memorySpace == &g_space && length == PAGE_SIZE && address >= USER_BASE && page < USER_PAGES);
    if (page >= USER_PAGES || g_pages[page].Kind == PAGE_NO_TABLE) {
        return OS_ENOENT;
    }
    *attributes = g_pages[page].Attributes;
    if (g_vanishAfter > 0 && --g_vanishAfter == 0) {
        // Another thread takes the pages away, right behind the check.
        for (int i = 1; i < USER_PAGES; i++) {
            g_pages[i].Attributes = g_vanishTo;
            __ApplyEntry(i);
        }
    }
    return OS_EOK;
}

oserr_t
GetMemorySpaceMapping(
    MemorySpace_t* memorySpace,
    vaddr_t        address,
    int            pages,
    uintptr_t*     physical)
{
    (void)memorySpace; (void)address; (void)pages; (void)physical;
    return OS_ENOENT;
}

// Fills a reservation, as __HandleUserspaceFault and __MapFaultingAddress do. That can sleep and
// takes the lock of the mappings.
enum OSPageFaultCode
DebugPageFault(
    Context_t* context,
    uintptr_t  address)
{
    int page = (int)((address - USER_BASE) / PAGE_SIZE);

    (void)context;
    g_seen.Fills++;
    EXPECT("fill-lock", !g_locked && !g_interruptsOff);
    if (address < USER_BASE || page >= USER_PAGES || g_pages[page].Attributes == 0 || g_pages[page].Kind == PAGE_NO_MEMORY) {
        return OSPAGEFAULT_RESULT_FAULT;
    }
    if (g_pages[page].Kind == PAGE_FOR_HANDLER) {
        return OSPAGEFAULT_RESULT_TRAP;
    }
    g_pages[page].Attributes |= DONE;
    __ApplyEntry(page);
    return OSPAGEFAULT_RESULT_MAPPED;
}

void
CpuInvalidateMemoryCache(
    void*  start,
    size_t length)
{
    int page = (int)(((uintptr_t)start - USER_BASE) / PAGE_SIZE);

    EXPECT("invalidate", (uintptr_t)start >= USER_BASE && page < USER_PAGES && length == PAGE_SIZE);
    g_seen.Invalidations++;
    __ApplyEntry(page);
}

// ---- The CPU ----

static void
__SetFlags(
    Context_t*   context,
    unsigned int flags)
{
#if defined(__i386__)
    context->Eflags = flags;
#else
    context->Rflags = flags;
#endif
}

// Hands a real page fault to the production handler, as the entry code of the kernel does.
void
OnHostFault(
    struct HostFault* fault)
{
    static Context_t context;
    int              page = (int)((fault->Address - USER_BASE) / PAGE_SIZE);
    int              isUser = fault->Address >= USER_BASE && page < USER_PAGES;

    if (++g_seen.Faults > 40) {
        printf("FAIL endless: %s: the access is repeated without an end\n", g_case);
        fflush(NULL);
        _Exit(1);
    }
    memset(&context, 0, sizeof(context));
    context.Irq       = 14;
    context.ErrorCode = (fault->IsWrite ? FAULT_WRITE : 0) | g_extraError;
    if (isUser && (g_pages[page].Attributes & DONE)) {
        context.ErrorCode |= FAULT_PRESENT;
    }
    CONTEXT_IP(&context) = fault->Instruction;
    __SetFlags(&context, g_interruptsOff ? 0x2 : 0x202);
    g_cr2 = fault->Address;
    ExceptionEntry(&context);
    fault->Instruction = CONTEXT_IP(&context);
}

// ---- The checks ----

static void
__SetPage(
    int           page,
    enum PageKind kind)
{
    g_pages[page].Kind = kind;
    g_pages[page].Attributes = g_kinds[kind].Attributes;
    __ApplyEntry(page);
    if (kind == PAGE_OLD_COPY || kind == PAGE_KERNEL) {
        HostSetRights(__PageAddress(page), HOST_NONE);
    }
}

static uint8_t __Pattern(size_t index) { return (uint8_t)(index * 7 + index / 256 + 1); }

// Fills the pages of the program and the kernel buffer with values that differ.
static void
__Reset(void)
{
    for (int i = 0; i < USER_PAGES; i++) {
        __SetPage(i, PAGE_WRITABLE);
    }
    memset(&g_seen, 0, sizeof(g_seen));
    g_locked = 0;
}

// Runs a copy. Returns its result, or STOPPED when the kernel stopped.
static int
__Copy(
    int       toUser,
    uintptr_t user,
    uintptr_t kernel,
    size_t    length,
    bool      mayFill)
{
    if (__builtin_setjmp(g_stop)) {
        __asm__ __volatile__("cld");
        return STOPPED;
    }
    return toUser ? (int)ArchCopyToUser((void*)user, (const void*)kernel, length, mayFill)
                  : (int)ArchCopyFromUser((void*)kernel, (const void*)user, length, mayFill);
}

// Whether the access to such a page succeeds in the end.
static int
__IsUsable(
    enum PageKind kind,
    int           toUser,
    bool          mayFill)
{
    switch (kind) {
        case PAGE_WRITABLE:
        case PAGE_OLD_COPY:
            return 1;
        case PAGE_CONSTANT:
            return !toUser;
        case PAGE_RESERVED_WRITABLE:
            return mayFill;
        case PAGE_RESERVED_CONSTANT:
            return mayFill && !toUser;
        default:
            return 0;
    }
}

// Copies length bytes. The first good of them lie on a good page, and the others on a page of
// this kind.
static void
__TestBorder(
    enum PageKind kind,
    int           toUser,
    bool          mayFill,
    size_t        length,
    size_t        good)
{
    uintptr_t      user = __PageAddress(2) - good;
    uintptr_t      kernel = KERNEL_BASE + 64;
    uint8_t*       source;
    uint8_t*       destination;
    int            usable = good == length || __IsUsable(kind, toUser, mayFill);
    int            result;
    size_t         copied = 0;

    __Reset();
    source = (uint8_t*)(toUser ? kernel : user);
    destination = (uint8_t*)(toUser ? user : kernel);
    for (size_t i = 0; i < length; i++) {
        source[i] = __Pattern(i);
        destination[i] = (uint8_t)~__Pattern(i);
    }
    destination[length] = 0xEE;
    __SetPage(2, kind);
    memset(&g_seen, 0, sizeof(g_seen));

    result = __Copy(toUser, user, kernel, length, mayFill);

    snprintf(g_case, sizeof(g_case), "%zu bytes %s the program, %zu before %s, %s", length, toUser ? "to" : "from", good,
             g_kinds[kind].Name, mayFill ? "may fill" : "must not fill");
    EXPECT("result", result == (usable ? OS_EOK : OS_EINVALPARAMS));
    EXPECT("must-not-fill", mayFill || g_seen.Fills == 0);
    EXPECT("sleep", g_seen.Locks == 0);
    EXPECT("log", g_seen.Errors == 0 && g_seen.Signals == 0);
    EXPECT("fills", g_seen.Fills <= 1 && g_seen.Invalidations <= 1);
    EXPECT("faults", good != length || g_seen.Faults == 0);

    // Everything before the border must be there but for the last word, and nothing behind it.
    HostSetRights(__PageAddress(2), HOST_WRITE);
    while (copied < length && destination[copied] == __Pattern(copied)) {
        copied++;
    }
    if (usable) {
        EXPECT("bytes", copied == length);
    } else {
        EXPECT("bytes", copied <= good && copied + sizeof(uintptr_t) > good);
        for (size_t i = copied; i < length; i++) {
            if (destination[i] != (uint8_t)~__Pattern(i)) {
                EXPECT("bytes", !"nothing is written behind the part that was copied");
                break;
            }
        }
    }
    EXPECT("bytes", destination[length] == 0xEE);
}

static void
__TestBorders(void)
{
    static const size_t longLengths[] = { 511, 4096, 4099 };

    for (int kind = 0; kind < PAGE_KIND_COUNT; kind++) {
        for (int bits = 0; bits < 4; bits++) {
            for (size_t length = 1; length <= LONG_MAX_SHORT; length++) {
                for (size_t good = 0; good <= length; good++) {
                    __TestBorder(kind, bits & 1, (bits & 2) != 0, length, good);
                }
            }
            for (int i = 0; i < COUNT(longLengths); i++) {
                for (size_t good = 0; good <= longLengths[i]; good += good < 20 || good + 20 >= longLengths[i] ? 1 : 101) {
                    __TestBorder(kind, bits & 1, (bits & 2) != 0, longLengths[i], good);
                }
            }
        }
    }
}

// A copy over several pages that are all missing. Each is filled once.
static void
__TestManyPages(void)
{
    uint8_t* kernel = (uint8_t*)KERNEL_BASE;

    for (int toUser = 0; toUser < 2; toUser++) {
        g_direction = toUser;
        __Reset();
        for (int i = 1; i < USER_PAGES - 1; i++) {
            __SetPage(i, PAGE_RESERVED_WRITABLE);
        }
        snprintf(g_case, sizeof(g_case), "four missing pages, %s the program", toUser ? "to" : "from");
        EXPECT("many", __Copy(toUser, __PageAddress(1) + 5, (uintptr_t)kernel + 3, 4 * PAGE_SIZE - 10, true) == OS_EOK);
        EXPECT("many", g_seen.Fills == 4 && g_seen.Faults == 4);
    }

    // The program has set the direction flag, which would turn the string instruction round.
    __Reset();
    g_direction = 1;
    snprintf(g_case, sizeof(g_case), "the direction flag is set");
    for (int i = 0; i < 600; i++) {
        kernel[i] = __Pattern((size_t)i);
        ((uint8_t*)__PageAddress(1))[i] = 0;
    }
    EXPECT("direction", __Copy(1, __PageAddress(1), (uintptr_t)kernel, 600, true) == OS_EOK);
    EXPECT("direction", memcmp((void*)__PageAddress(1), kernel, 600) == 0);
    g_direction = 0;
}

// The kernel side of a copy, and addresses that are none of the program. That stops the kernel.
static void
__TestKernelFault(void)
{
    for (int bits = 0; bits < 4; bits++) {
        int  toUser = bits & 1;
        bool mayFill = (bits & 2) != 0;

        __Reset();
        snprintf(g_case, sizeof(g_case), "the kernel side faults, %s the program, %s", toUser ? "to" : "from",
                 mayFill ? "may fill" : "must not fill");
        HostSetRights(KERNEL_BASE + PAGE_SIZE, HOST_NONE);
        EXPECT("kernel-side", __Copy(toUser, __PageAddress(1), KERNEL_BASE + PAGE_SIZE - 40, 100, mayFill) == STOPPED);
        EXPECT("kernel-side", g_seen.Faults == 1);
        HostSetRights(KERNEL_BASE + PAGE_SIZE, HOST_WRITE);

        // The caller forgot to check the address.
        __Reset();
        snprintf(g_case, sizeof(g_case), "no address of a program, bits %d", bits);
        EXPECT("kernel-side", __Copy(toUser, KERNEL_BASE + 0x100000, KERNEL_BASE, 100, mayFill) == STOPPED);

        // Damaged page tables.
        __Reset();
        __SetPage(1, PAGE_OLD_COPY);
        snprintf(g_case, sizeof(g_case), "a reserved bit, bits %d", bits);
        g_extraError = FAULT_RESERVED;
        EXPECT("reserved-bit", __Copy(toUser, __PageAddress(1), KERNEL_BASE, 100, mayFill) == STOPPED);
        g_extraError = 0;
    }
}

// The key of a page refuses the access. The page is there and its attributes allow the access,
// so only the error code tells it from a page with an old copy. The first fault ends the copy.
static void
__TestKeyFault(void)
{
    for (int bits = 0; bits < 4; bits++) {
        int  toUser = bits & 1;
        bool mayFill = (bits & 2) != 0;

        __Reset();
        __SetPage(1, PAGE_OLD_COPY);
        snprintf(g_case, sizeof(g_case), "a protection key, %s the program, %s", toUser ? "to" : "from",
                 mayFill ? "may fill" : "must not fill");
        g_extraError = FAULT_KEY;
        EXPECT("key", __Copy(toUser, __PageAddress(1), KERNEL_BASE, 100, mayFill) == OS_EINVALPARAMS);
        EXPECT("key", g_seen.Faults == 1 && g_seen.Fills == 0);

        // On the kernel side it stops the kernel like every other fault there.
        __Reset();
        HostSetRights(KERNEL_BASE + PAGE_SIZE, HOST_NONE);
        EXPECT("key", __Copy(toUser, __PageAddress(1), KERNEL_BASE + PAGE_SIZE - 40, 100, mayFill) == STOPPED);
        HostSetRights(KERNEL_BASE + PAGE_SIZE, HOST_WRITE);
        g_extraError = 0;
    }
}

// Kernel code outside of the routines goes on as before.
static __attribute__((noinline)) int
__ReadByKernel(
    uintptr_t address)
{
    if (__builtin_setjmp(g_stop)) {
        return STOPPED;
    }
    return *(volatile uint8_t*)address;
}

static void
__TestOtherCode(void)
{
    __Reset();
    *(uint8_t*)__PageAddress(1) = 0x42;
    __SetPage(1, PAGE_RESERVED_WRITABLE);
    snprintf(g_case, sizeof(g_case), "other kernel code reads a reserved page");
    EXPECT("other-code", __ReadByKernel(__PageAddress(1)) == 0x42 && g_seen.Fills == 1);

    __Reset();
    __SetPage(1, PAGE_EMPTY);
    snprintf(g_case, sizeof(g_case), "other kernel code reads an empty page");
    EXPECT("other-code", __ReadByKernel(__PageAddress(1)) == STOPPED);
}

// A copy that may fill pages runs with interrupts off. That is a mistake of the kernel.
static void
__TestInterruptsOff(void)
{
    g_interruptsOff = 1;
    for (int i = 0; i < 2; i++) {
        __Reset();
        __SetPage(1, PAGE_RESERVED_WRITABLE);
        snprintf(g_case, sizeof(g_case), "interrupts are off, time %d", i + 1);
        EXPECT("interrupts-off", __Copy(0, __PageAddress(1), KERNEL_BASE, 100, true) == OS_EINVALPARAMS);
        EXPECT("interrupts-off", g_seen.Fills == 0 && g_seen.Errors == (i == 0 ? 1 : 0));

        // The other routine is made for this, so it logs nothing. A page that is there works.
        __Reset();
        __SetPage(1, PAGE_RESERVED_WRITABLE);
        EXPECT("interrupts-off", __Copy(0, __PageAddress(1), KERNEL_BASE, 100, false) == OS_EINVALPARAMS);
        EXPECT("interrupts-off", g_seen.Errors == 0);
        __SetPage(1, PAGE_OLD_COPY);
        EXPECT("interrupts-off", __Copy(0, __PageAddress(1), KERNEL_BASE, 100, false) == OS_EOK);
    }
    g_interruptsOff = 0;
}

// The labels themselves. The exit is outside, so a fault there stops the kernel and does not
// run in a circle.
static void
__TestLabels(void)
{
    const struct {
        const char* Begin;
        const char* End;
        const char* Exit;
    } routines[] = {
        { asm_CopyUserMayFillBegin, asm_CopyUserMayFillEnd, asm_CopyUserMayFillExit },
        { asm_CopyUserMustNotFillBegin, asm_CopyUserMustNotFillEnd, asm_CopyUserMustNotFillExit },
    };

    for (int i = 0; i < 2; i++) {
        const struct {
            uintptr_t Instruction;
            int       Inside;
        } places[] = {
            { (uintptr_t)routines[i].Begin - 1, 0 }, { (uintptr_t)routines[i].Begin, 1 },
            { (uintptr_t)routines[i].End - 1, 1 }, { (uintptr_t)routines[i].End, 0 }, { (uintptr_t)routines[i].Exit, 0 },
        };

        for (int j = 0; j < COUNT(places); j++) {
            Context_t context;

            __Reset();
            __SetPage(1, PAGE_EMPTY);
            memset(&context, 0, sizeof(context));
            __SetFlags(&context, 0x202);
            CONTEXT_IP(&context) = places[j].Instruction;
            snprintf(g_case, sizeof(g_case), "routine %d, place %d", i, j);
            EXPECT("labels", X86UserCopyHandleFault(&context, __PageAddress(1), false) == (places[j].Inside != 0));
            EXPECT("labels", CONTEXT_IP(&context) == (places[j].Inside ? (uintptr_t)routines[i].Exit : places[j].Instruction));

            // An address of the kernel changes nothing, also inside.
            CONTEXT_IP(&context) = places[j].Instruction;
            EXPECT("labels", !X86UserCopyHandleFault(&context, KERNEL_BASE, false));
            EXPECT("labels", CONTEXT_IP(&context) == places[j].Instruction);
        }
    }
}

// The two functions that can sleep, on every kind of page. They take no lock and look up no page
// before the copy. The CPU and the page fault handler decide, and nothing else refuses a page.
static void
__TestSleepingFunctions(void)
{
    uint8_t* kernel = (uint8_t*)KERNEL_BASE;
    uint8_t* user = (uint8_t*)__PageAddress(1) - 50;

    for (int run = 0; run < 2 * PAGE_KIND_COUNT; run++) {
        enum PageKind kind = (enum PageKind)(run / 2);
        int           toUser = run % 2;
        int           usable = __IsUsable(kind, toUser, true);
        uint8_t*      target = toUser ? user : kernel;
        oserr_t       status;

        __Reset();
        memset(kernel, toUser ? 0x77 : 0xAA, 200);
        memset(user, toUser ? 0xAA : 0x77, 200);
        __SetPage(1, kind);
        memset(&g_seen, 0, sizeof(g_seen));
        snprintf(g_case, sizeof(g_case), "%s the program, the second page is %s", toUser ? "to" : "from", g_kinds[kind].Name);
        if (__builtin_setjmp(g_stop) != 0) {
            EXPECT("sleeping", !"the kernel stops");
            continue;
        }
        status = toUser ? MemorySpaceCopyToUser(user, kernel, 100) : MemorySpaceCopyFromUser(kernel, user, 100);
        EXPECT("sleeping", status == (usable ? OS_EOK : OS_EINVALPARAMS));
        EXPECT("sleeping", g_seen.Faults <= 2 && g_seen.Fills <= 1 && g_seen.Errors == 0);

        // Only the lookup of the fault handler may happen, and no lock is taken.
        EXPECT("no-lock", g_seen.Locks == 0 && g_seen.Queries == g_seen.Faults);

        // A failed read leaves nothing, and a failed write leaves what fitted.
        HostSetRights(__PageAddress(1), HOST_WRITE);
        for (int i = 0; usable && toUser && i < 100; i++) {
            EXPECT("sleeping", target[i] == 0x77);
        }
        for (int i = 0; !usable && i < 100; i++) {
            EXPECT("half", toUser ? target[i] == (i < 48 ? 0x77 : 0xAA) || (i >= 48 && i < 50) : target[i] == 0);
        }
        EXPECT("half", toUser || target[100] == 0xAA);
    }

    // A kernel thread has no user memory.
    __Reset();
    snprintf(g_case, sizeof(g_case), "a kernel thread");
    g_space.GroupGlobalHandleID = UUID_INVALID;
    EXPECT("sleeping", MemorySpaceCopyFromUser(kernel, user, 100) == OS_EINVALPARAMS);
    EXPECT("sleeping", MemorySpaceCopyToUser(user, kernel, 100) == OS_EINVALPARAMS);
    g_space.GroupGlobalHandleID = 1;
}

// The function for callers that cannot sleep checks the pages first and holds the lock, so a
// fault only comes when a page goes away behind the check.
static void
__TestTryFunction(void)
{
    uint8_t* kernel = (uint8_t*)KERNEL_BASE;
    uint8_t* user = (uint8_t*)__PageAddress(1) - 50;

    __Reset();
    memset(kernel, 0xAA, 200);
    memset(user, 0x55, 200);
    snprintf(g_case, sizeof(g_case), "without sleeping, both pages");
    EXPECT("try", MemorySpaceTryCopyToUser(user, kernel, 100) == OS_EOK && memcmp(kernel, user, 100) == 0 && user[100] == 0x55);
    EXPECT("try", g_seen.Locks == 1 && !g_locked && g_seen.Faults == 0);

    for (int run = 0; run < 3; run++) {
        // Nothing is written when the check finds the bad page. Otherwise both pages are
        // checked, and then the second one is gone or only reserved.
        __Reset();
        memset(kernel, 0xAA, 200);
        memset(user, 0x55, 200);
        if (run == 0) {
            __SetPage(1, PAGE_RESERVED_WRITABLE);
        } else {
            g_vanishAfter = 2;
            g_vanishTo = run == 1 ? 0 : USER;
        }
        snprintf(g_case, sizeof(g_case), "without sleeping, the second page %s",
                 run == 0 ? "is reserved" : run == 1 ? "vanishes" : "is reserved again");
        if (__builtin_setjmp(g_stop) == 0) {
            EXPECT("vanish", MemorySpaceTryCopyToUser(user, kernel, 100) == OS_EINVALPARAMS);
            EXPECT("vanish", !g_locked && g_seen.Fills == 0 && g_seen.Faults == (run != 0));
            EXPECT("vanish", user[0] == (run == 0 ? 0x55 : 0xAA));
        } else {
            EXPECT("vanish", !"the kernel stops");
        }
        g_vanishAfter = -1;
    }
}

int
main(void)
{
    g_vanishAfter = -1;
    HostInitialize();
    HostMap(USER_BASE, USER_PAGES);
    HostMap(KERNEL_BASE, KERNEL_PAGES);
    g_space.GroupGlobalHandleID = 1;
    g_machine.MemoryMap.UserCode = (SystemMemoryRange_t) { .Start = USER_BASE, .Length = 2 * PAGE_SIZE };
    g_machine.MemoryMap.UserHeap = (SystemMemoryRange_t) { .Start = USER_BASE + 2 * PAGE_SIZE, .Length = 3 * PAGE_SIZE };
    g_machine.MemoryMap.ThreadLocal = (SystemMemoryRange_t) { .Start = USER_BASE + 5 * PAGE_SIZE, .Length = PAGE_SIZE - 1 };

    __TestLabels();
    __TestBorders();
    __TestManyPages();
    __TestKernelFault();
    __TestKeyFault();
    __TestOtherCode();
    __TestInterruptsOff();
    __TestSleepingFunctions();
    __TestTryFunction();
    printf("%d bits: %d copies, %d failures\n", (int)(sizeof(void*) * 8), g_copies, g_failures);
    return g_failures == 0 ? 0 : 1;
}
