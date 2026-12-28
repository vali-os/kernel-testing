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
 * Host test of the page fault handler of x86 (kernel/arch/x86/exceptions/exceptions.c).
 *
 * There are two parts. The first one gives the real ExceptionEntry every error code that a
 * CPU can report, from a program and from the kernel, for pages of every kind, and checks
 * each step of the handler.
 *
 * The second part is a small machine with one page. A program or the kernel reads, writes or
 * runs the page. The machine makes the error code itself, from the entry or from an old copy
 * of it that a core still has. It repeats the access after each fault, as a CPU does. Only
 * the end counts there: the access is done, the program gets a signal, or the kernel stops.
 *
 * The functions below that stand in for the kernel answer as the real ones do. In
 * particular a signal for code in the kernel image stops the kernel.
 *
 * Each rule has a name. A broken rule prints one line, "FAIL <name>: ...".
 */
#include <arch/thread.h>
#include <arch/utils.h>
#include <arch/x86/arch.h>
#include <x86/memory.h>
#include <x86/usercopy.h>
#include <component/cpu.h>
#include <debug.h>
#include <log.h>
#include <machine.h>
#include <memoryspace.h>
#include <os/types/signal.h>
#include <threading.h>

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define COUNT(a) ((int)(sizeof(a) / sizeof((a)[0])))

// The bits of the error code, from the manual of the CPU.
#define FAULT_PRESENT  0x01
#define FAULT_WRITE    0x02
#define FAULT_USER     0x04
#define FAULT_RESERVED 0x08
#define FAULT_FETCH    0x10
#define FAULT_CODES    0x20

#define PAGE_ADDRESS   (MEMORY_LOCATION_RING3_HEAP + 0x5123)
#define USER_CODE      (MEMORY_LOCATION_RING3_CODE + 0x1000)
#define KERNEL_CODE    (MEMORY_LOCATION_KERNEL + 0x1000)

// Whether the page belongs to an allocation of a special kind.
enum PageUse { USE_NORMAL, USE_GUARD, USE_TRAP };

struct Page {
    const char*  Name;
    int          HasTable;   // Without a page table the query of the attributes fails.
    unsigned int Attributes; // 0 is an empty entry. Without MAPPING_COMMIT it is a reservation.
    enum PageUse Use;
};

#define USER MAPPING_USERSPACE
#define DONE MAPPING_COMMIT
#define CODE MAPPING_EXECUTABLE
#define READ MAPPING_READONLY

static const struct Page g_pages[] = {
    { "no page table", 0, 0, USE_NORMAL },
    { "an empty entry", 1, 0, USE_NORMAL },
    { "program data", 1, USER | DONE, USE_NORMAL },
    { "program constants", 1, USER | DONE | READ, USE_NORMAL },
    { "program code", 1, USER | DONE | READ | CODE, USE_NORMAL },
    { "writable program code", 1, USER | DONE | CODE, USE_NORMAL },
    { "reserved program data", 1, USER, USE_NORMAL },
    { "reserved program constants", 1, USER | READ, USE_NORMAL },
    { "reserved program code", 1, USER | READ | CODE, USE_NORMAL },
    { "a guard page", 1, 0, USE_GUARD },
    { "a page for a handler of the program", 1, USER, USE_TRAP },
    { "code for a handler of the program", 1, USER | CODE, USE_TRAP },
    { "kernel data", 1, DONE, USE_NORMAL },
    { "kernel constants", 1, DONE | READ, USE_NORMAL },
    { "kernel code", 1, DONE | READ | CODE, USE_NORMAL },
    { "reserved kernel data", 1, 0x20 /* MAPPING_PERSISTENT */, USE_NORMAL },
};

enum Outcome { OUTCOME_RESUME, OUTCOME_SIGNAL, OUTCOME_STOP };
static const char* const g_outcomes[] = { "goes on", "gives a signal", "stops the kernel" };

// What the handler did.
static struct {
    int       Signals;
    int       Signal;
    int       Code;
    uintptr_t Address;
    int       Commits;      // calls of DebugPageFault
    int       Invalidations;
    int       HardFaults;
    int       CopyCalls;    // calls of X86UserCopyHandleFault
    char      Log[512];
} g_seen;

static struct Page     g_page;
static uintptr_t       g_address;
static void*           g_stop[5];
static SystemMachine_t g_machine;
static char            g_case[160];
static int             g_failures;
static int             g_cases;
static int             g_isCopy;        // Whether the fault belongs to a copy that can go on or end

// The copy of the entry that the core still has, in the second part.
static unsigned int g_cached;
static int          g_hasCached;

#define EXPECT(rule, condition) do { \
    if (!(condition)) { \
        g_failures++; \
        if (g_failures < 200) { printf("FAIL %s: line %d, %s: %s\n", rule, __LINE__, g_case, #condition); } \
    } \
} while (0)

extern void ExceptionEntry(Context_t* context);

// ---- The rest of the kernel ----

SystemMachine_t* GetMachine(void) { return &g_machine; }
uintptr_t __getcr2(void) { return g_address; }
SystemCpuCore_t* CpuCoreCurrent(void) { return NULL; }
Thread_t* CpuCoreCurrentThread(SystemCpuCore_t* core) { (void)core; return (Thread_t*)&g_machine; }
const char* ThreadName(Thread_t* thread) { (void)thread; return "tester"; }
MemorySpace_t* GetCurrentMemorySpace(void) { return (MemorySpace_t*)&g_machine; }
size_t GetMemorySpacePageSize(void) { return PAGE_SIZE; }
void LogEnterPanicMode(void) { g_seen.HardFaults++; }
oserr_t ArchThreadContextDump(Context_t* context) { (void)context; return OS_EOK; }

// Never used for a page fault.
MemorySpace_t* ThreadMemorySpace(Thread_t* thread) { static MemorySpace_t space; (void)thread; return &space; }
PlatformCpuCoreBlock_t* CpuCorePlatformBlock(SystemCpuCore_t* core) { (void)core; return NULL; }
oserr_t DebugSingleStep(Context_t* context) { (void)context; abort(); }
oserr_t DebugBreakpoint(Context_t* context) { (void)context; abort(); }
bool TssUpdateOnFault(Context_t* context, PlatformCpuCoreBlock_t* block, const uint8_t* ioMap)
{ (void)context; (void)block; (void)ioMap; return false; } // the fault has another cause than a port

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

// Writes nothing when there is no page table, as ArchMmuGetPageAttributes does.
oserr_t
GetMemorySpaceAttributes(
    MemorySpace_t* memorySpace,
    vaddr_t        address,
    size_t         length,
    unsigned int*  attributes)
{
    (void)memorySpace;
    EXPECT("query", address == g_address && length == PAGE_SIZE);
    if (!g_page.HasTable) {
        return OS_ENOENT;
    }
    *attributes = g_page.Attributes;
    return OS_EOK;
}

oserr_t
GetMemorySpaceMapping(
    MemorySpace_t* memorySpace,
    vaddr_t        address,
    int            pages,
    uintptr_t*     physical)
{
    (void)memorySpace;
    (void)address;
    (void)pages;
    *physical = 0;
    return g_page.HasTable ? OS_EOK : OS_ENOENT;
}

// Commits a reservation, as __HandleUserspaceFault and __MapFaultingAddress do. A page that
// another thread has committed in the meantime is fine too.
enum OSPageFaultCode
DebugPageFault(
    Context_t* context,
    uintptr_t  address)
{
    (void)context;
    EXPECT("commit-address", address == g_address);
    g_seen.Commits++;
    if (g_page.Use == USE_GUARD) {
        return OSPAGEFAULT_RESULT_OVERFLOW;
    }
    if (g_page.Use == USE_TRAP) {
        return OSPAGEFAULT_RESULT_TRAP;
    }
    if (!g_page.HasTable || g_page.Attributes == 0) {
        return OSPAGEFAULT_RESULT_FAULT;
    }
    g_page.Attributes |= MAPPING_COMMIT;
    return OSPAGEFAULT_RESULT_MAPPED;
}

// The faults inside a copy have a test of their own (x86_user_copy_test.c). The handler must ask
// for each access of the kernel, and not for one of a program or for a fetch.
bool
X86UserCopyHandleFault(
    Context_t* context,
    uintptr_t  address,
    bool       isWrite)
{
    EXPECT("copy-address", address == g_address && isWrite == ((context->ErrorCode & FAULT_WRITE) != 0));
    EXPECT("copy-order", g_seen.Commits == 0 && g_seen.Signals == 0 && g_seen.Invalidations == 0);
    g_seen.CopyCalls++;
    return g_isCopy;
}

void
CpuInvalidateMemoryCache(
    void*  start,
    size_t length)
{
    EXPECT("invalidate-address", start == (void*)g_address && length == PAGE_SIZE);
    g_seen.Invalidations++;
    g_hasCached = 0;
}

void
SignalExecuteLocalThreadTrap(
    Context_t*   context,
    int          signal,
    unsigned int flags,
    void*        argument0,
    void*        argument1)
{
    EXPECT("signal-flags", flags == (context->Irq == 14 ? SIGNAL_FLAG_PAGEFAULT : 0));
    if (CONTEXT_IP(context) != 0 && IS_KERNEL_CODE(CONTEXT_IP(context))) {
        DebugPanic(FATAL_SCOPE_KERNEL, context, "Crash at address");
    }
    g_seen.Signals++;
    g_seen.Signal  = signal;
    g_seen.Address = (uintptr_t)argument0;
    g_seen.Code    = (int)(uintptr_t)argument1;
}

// ---- The checks ----

static enum Outcome
__RaiseFault(
    unsigned int errorCode)
{
    static Context_t context;

    memset(&g_seen, 0, sizeof(g_seen));
    memset(&context, 0, sizeof(context));
    context.Irq       = 14;
    context.ErrorCode = errorCode;
    // The instruction that the kernel could not fetch is at the address of the fault.
    CONTEXT_IP(&context) = (errorCode & FAULT_USER) ? USER_CODE : (errorCode & FAULT_FETCH) ? g_address : KERNEL_CODE;
    if (__builtin_setjmp(g_stop)) {
        return OUTCOME_STOP;
    }
    ExceptionEntry(&context);
    return g_seen.Signals ? OUTCOME_SIGNAL : OUTCOME_RESUME;
}

static void
__ExpectOutcome(
    const char*  rule,
    enum Outcome seen,
    enum Outcome wanted)
{
    if (seen != wanted) {
        g_failures++;
        if (g_failures < 200) {
            printf("FAIL %s: %s: it %s, but the right end is: it %s\n", rule, g_case, g_outcomes[seen], g_outcomes[wanted]);
        }
    }
}

static int
__Logged(
    const char* word)
{
    return strstr(g_seen.Log, word) != NULL;
}

// The log of a fetch by the kernel that is refused. It must say what the kernel ran, and where.
static void
__ExpectKernelRan(
    unsigned int attributes)
{
    char address[32];

    // The macro for addresses prints 32 bits in a host build of the kernel.
    snprintf(address, sizeof(address), "0x%x, ", (unsigned int)g_address);
    EXPECT("kernel-fetch-log", __Logged("EXECUTE_ACCESS_VIOLATION") && __Logged(address));
    EXPECT("kernel-fetch-log", __Logged("kernel ran program memory") == ((attributes & MAPPING_USERSPACE) != 0));
    EXPECT("kernel-fetch-log", __Logged("kernel ran memory that is no code") == !(attributes & MAPPING_USERSPACE));
}

// The signal of a refused access. The program must get the address and the code.
static void
__ExpectSignal(
    const char* rule,
    int         code)
{
    EXPECT(rule, g_seen.Signals == 1 && g_seen.Signal == SIGSEGV);
    EXPECT(rule, g_seen.Address == g_address && g_seen.Code == code);
}

// One error code for one page. A signal for the kernel's own code stops the kernel.
static void
__TestErrorCode(
    const struct Page* page,
    unsigned int       code)
{
    int          user = (code & FAULT_USER) != 0;
    int          fetch = (code & FAULT_FETCH) != 0;
    unsigned int attributes = page->HasTable ? page->Attributes : 0;
    int          committed;
    enum Outcome refused = user ? OUTCOME_SIGNAL : OUTCOME_STOP;
    enum Outcome seen;

    snprintf(g_case, sizeof(g_case), "error code 0x%02x, %s", code, page->Name);
    g_page = *page;
    g_address = PAGE_ADDRESS;
    g_cases++;
    seen = __RaiseFault(code);
    committed = g_seen.Commits;

    // The CPU looks at reserved bits in present entries only.
    if ((code & FAULT_PRESENT) && (code & FAULT_RESERVED)) {
        __ExpectOutcome("reserved-bit", seen, OUTCOME_STOP);
        EXPECT("reserved-bit", __Logged("RESERVED_BIT") && !__Logged("EXECUTE") && g_seen.HardFaults && !committed);
        return;
    }
    EXPECT("reserved-bit", !__Logged("RESERVED_BIT"));

    if (code & FAULT_PRESENT) {
        EXPECT("present", !committed);
        if (user && !(attributes & MAPPING_USERSPACE)) {
            __ExpectOutcome("kernel-page", seen, OUTCOME_SIGNAL);
            __ExpectSignal("kernel-page", OSPAGEFAULT_RESULT_MAPPED);
            EXPECT("kernel-page", __Logged(": ACCESS_VIOLATION"));
        } else if (code & FAULT_WRITE) {
            __ExpectOutcome("write", seen, (attributes & MAPPING_READONLY) ? refused : OUTCOME_RESUME);
            EXPECT("write", g_seen.Invalidations == ((attributes & MAPPING_READONLY) ? 0 : 1));
            EXPECT("write", __Logged("WRITE_ACCESS") == ((attributes & MAPPING_READONLY) != 0));
        } else if (fetch) {
            int allowed = (attributes & MAPPING_EXECUTABLE) && (user || !(attributes & MAPPING_USERSPACE));

            __ExpectOutcome(user ? "fetch" : "kernel-fetch", seen, allowed ? OUTCOME_RESUME : refused);
            EXPECT("fetch-log", __Logged("EXECUTE_ACCESS_VIOLATION") == !allowed && !__Logged("READ_ACCESS"));
            EXPECT("fetch-retry", g_seen.Invalidations == (allowed ? 1 : 0));
            if (user && !allowed) {
                __ExpectSignal("fetch-signal", OSPAGEFAULT_RESULT_FAULT);
            } else if (!allowed) {
                __ExpectKernelRan(attributes);
            }
            EXPECT("fetch-log", !user || !__Logged("kernel ran"));
        } else {
            __ExpectOutcome(user ? "read" : "kernel-read", seen, user ? OUTCOME_RESUME : OUTCOME_STOP);
            EXPECT("read", g_seen.Invalidations == (user ? 1 : 0));
            EXPECT("read", __Logged("READ_ACCESS") == !user);
        }
        return;
    }

    // Code of the kernel is always present, so the kernel never gets a page for a fetch.
    if (fetch && !user) {
        __ExpectOutcome("kernel-fetch-missing", seen, OUTCOME_STOP);
        EXPECT("kernel-fetch-commit", !committed && !g_seen.Signals && g_page.Attributes == page->Attributes);
        __ExpectKernelRan(attributes);
        return;
    }

    if (fetch && attributes != 0 && !(attributes & MAPPING_EXECUTABLE)) {
        __ExpectOutcome("fetch-reserved", seen, OUTCOME_SIGNAL);
        EXPECT("fetch-commit", !committed && g_page.Attributes == page->Attributes);
        EXPECT("fetch-log", __Logged("EXECUTE_ACCESS_VIOLATION"));
        __ExpectSignal("fetch-signal", OSPAGEFAULT_RESULT_FAULT);
        return;
    }

    EXPECT("missing", committed == 1 && !__Logged("EXECUTE"));
    if (page->Use == USE_NORMAL && attributes != 0) {
        __ExpectOutcome("missing", seen, OUTCOME_RESUME);
        return;
    }
    __ExpectOutcome("missing", seen, refused);
    if (user) {
        __ExpectSignal("missing", page->Use == USE_GUARD ? OSPAGEFAULT_RESULT_OVERFLOW :
                                  page->Use == USE_TRAP ? OSPAGEFAULT_RESULT_TRAP : OSPAGEFAULT_RESULT_FAULT);
    }
}

// A fault inside a copy is done once the copy code has taken it.
static void
__TestCopyFault(
    const struct Page* page,
    unsigned int       code)
{
    int          asked = !(code & (FAULT_USER | FAULT_FETCH)) && !((code & FAULT_PRESENT) && (code & FAULT_RESERVED));
    enum Outcome seen;

    snprintf(g_case, sizeof(g_case), "a copy, error code 0x%02x, %s", code, page->Name);
    g_page = *page;
    g_address = PAGE_ADDRESS;
    g_isCopy = 1;
    g_cases++;
    seen = __RaiseFault(code);
    g_isCopy = 0;
    EXPECT("copy-asked", g_seen.CopyCalls == asked);
    if (asked) {
        __ExpectOutcome("copy", seen, OUTCOME_RESUME);
        EXPECT("copy", !g_seen.Commits && !g_seen.Invalidations && !g_seen.Log[0] && g_page.Attributes == page->Attributes);
    }
}

// The first page of memory is never mapped. An access there is a null pointer.
static void
__TestNullPointer(
    unsigned int code)
{
    snprintf(g_case, sizeof(g_case), "error code 0x%02x at address 0x10", code);
    g_page = g_pages[0];
    g_address = 0x10;
    g_cases++;
    __ExpectOutcome("null", __RaiseFault(code), (code & FAULT_USER) ? OUTCOME_SIGNAL : OUTCOME_STOP);
    EXPECT("null", g_seen.Commits == 0);
    if ((code & FAULT_FETCH) && !(code & FAULT_USER)) {
        // The kernel called a function through a null pointer.
        __ExpectKernelRan(0);
    }
    if (code & FAULT_USER) {
        __ExpectSignal("null", OSPAGEFAULT_RESULT_FAULT);
    }
}

// A kernel stack that overflows ends in a double fault, as the CPU cannot store the page fault
// in the guard page. The log must name the address.
static void
__TestDoubleFault(void)
{
    static Context_t context;
    char             address[32];

    snprintf(g_case, sizeof(g_case), "double fault");
    memset(&g_seen, 0, sizeof(g_seen));
    memset(&context, 0, sizeof(context));
    context.Irq = 8;
    CONTEXT_IP(&context) = KERNEL_CODE;
    g_address = MEMORY_LOCATION_SHARED_START + 0x4FF8;
    snprintf(address, sizeof(address), "0x%llx", (unsigned long long)g_address);
    g_cases++;
    if (__builtin_setjmp(g_stop) == 0) {
        ExceptionEntry(&context);
        EXPECT("double-fault", !"the kernel stops");
    }
    EXPECT("double-fault", g_seen.HardFaults == 1 && __Logged("double-fault") && __Logged(address));
    EXPECT("double-fault", g_seen.Commits == 0 && g_seen.Signals == 0);
}

// A program calls a vector that is closed to it, with an int instruction. The CPU raises a
// general protection fault. Its error code has the vector, and bit 1 says that it is one. The
// program gets a signal, and the log names the vector and the instruction.
static void
__TestClosedVector(
    int vector)
{
    static Context_t context;
    char             code[32];
    char             instruction[32];

    snprintf(g_case, sizeof(g_case), "int %d by a program", vector);
    memset(&g_seen, 0, sizeof(g_seen));
    memset(&context, 0, sizeof(context));
    context.Irq       = 13;
    context.ErrorCode = (unsigned int)vector * 8 + 2;
    CONTEXT_IP(&context) = PAGE_ADDRESS + 0x123;
    snprintf(code, sizeof(code), "FAULT: 0x%x,", vector * 8 + 2);
    // The macro for addresses prints 32 bits in a host build of the kernel.
    snprintf(instruction, sizeof(instruction), "0x%x, ", (unsigned int)(PAGE_ADDRESS + 0x123));
    g_cases++;
    if (__builtin_setjmp(g_stop) != 0) {
        EXPECT("closed-vector", !"the kernel goes on");
        return;
    }
    ExceptionEntry(&context);
    EXPECT("closed-vector", g_seen.Signals == 1 && g_seen.Signal == SIGSEGV && g_seen.HardFaults == 0);
    EXPECT("closed-vector", __Logged(code) && __Logged(instruction));
}

enum Access { ACCESS_READ, ACCESS_WRITE, ACCESS_FETCH, ACCESS_COUNT };
static const char* const g_accesses[] = { "read", "write", "run" };

// What the CPU says about an access to an entry with these attributes: 0, or the error
// code with a mark that there is a fault. nxe is whether it knows the no-execute bit, and smep
// whether the kernel may not run pages of a program.
#define FAULTED 0x100U
static unsigned int
__TryAccess(
    unsigned int attributes,
    enum Access  access,
    int          user,
    int          nxe,
    int          smep)
{
    unsigned int code = (user ? FAULT_USER : 0) | (access == ACCESS_WRITE ? FAULT_WRITE : 0);
    int          allowed = 1;

    if (access == ACCESS_FETCH && (nxe || smep)) {
        code |= FAULT_FETCH;
    }
    if (!(attributes & MAPPING_COMMIT)) {
        return FAULTED | code;
    }
    allowed &= !user || (attributes & MAPPING_USERSPACE);
    allowed &= access != ACCESS_WRITE || !(attributes & MAPPING_READONLY);
    allowed &= access != ACCESS_FETCH || !nxe || (attributes & MAPPING_EXECUTABLE);
    allowed &= access != ACCESS_FETCH || !smep || user || !(attributes & MAPPING_USERSPACE);
    return allowed ? 0 : FAULTED | code | FAULT_PRESENT;
}

// Repeats an access until it ends. A core that keeps an old copy of the entry uses it first.
static void
__TestAccess(
    const struct Page* page,
    unsigned int       cached,
    int                hasCached,
    enum Access        access,
    int                user,
    int                nxe,
    int                smep)
{
    enum Outcome seen = OUTCOME_RESUME;
    enum Outcome wanted;
    unsigned int attributes;
    int          rounds = 0;

    // Without the bit every entry can be executed, and the kernel reports it like that.
    g_page = *page;
    g_page.Attributes |= !nxe && page->Attributes != 0 ? CODE : 0;
    attributes = g_page.Attributes;
    g_address = PAGE_ADDRESS;
    g_cached = cached | (nxe ? 0 : CODE);
    g_hasCached = hasCached;
    snprintf(g_case, sizeof(g_case), "%s %ss %s%s, %s%s", user ? "a program" : "the kernel", g_accesses[access], page->Name,
             hasCached ? " with an old copy" : "", nxe ? "bit in use" : "bit not in use", smep ? ", SMEP" : "");
    g_cases++;

    if (hasCached && !(__TryAccess(g_cached, access, user, nxe, smep) & FAULTED)) {
        // The CPU looks at nothing else.
        wanted = OUTCOME_RESUME;
    } else if (hasCached && !user && access == ACCESS_FETCH && (attributes & USER)) {
        // The kernel has no business in the code of a program. Once it faults there, it stops.
        wanted = OUTCOME_STOP;
    } else if (!user && access == ACCESS_FETCH && (nxe || smep) && !(attributes & MAPPING_COMMIT)) {
        // No page is filled for the kernel to run it. Without both features the fetch looks
        // like a read, and the handler cannot tell.
        wanted = OUTCOME_STOP;
    } else if (attributes != 0 && page->Use == USE_NORMAL &&
               !(__TryAccess(attributes | MAPPING_COMMIT, access, user, nxe, smep) & FAULTED)) {
        // The page is present or can be committed, and its rights allow the access.
        wanted = OUTCOME_RESUME;
    } else {
        wanted = user ? OUTCOME_SIGNAL : OUTCOME_STOP;
    }

    for (; rounds < 8 && seen == OUTCOME_RESUME; rounds++) {
        unsigned int code = __TryAccess(g_hasCached ? g_cached : g_page.Attributes, access, user, nxe, smep);
        if (!(code & FAULTED)) {
            break;
        }
        // The CPU drops its copy of a missing page by itself, as it never keeps one.
        seen = __RaiseFault(code & (FAULT_CODES - 1));
    }
    EXPECT("endless", rounds < 8);
    __ExpectOutcome(user ? "program" : "kernel", seen, wanted);
}

int
main(void)
{
    // Tells the kernel code apart.
    g_machine.BootInformation.Kernel.Base   = MEMORY_LOCATION_KERNEL;
    g_machine.BootInformation.Kernel.Length = 0x80000;

    for (int i = 0; i < COUNT(g_pages); i++) {
        for (unsigned int code = 0; code < FAULT_CODES; code++) {
            // An access is a write or a fetch, never both.
            if (!((code & FAULT_WRITE) && (code & FAULT_FETCH))) {
                __TestErrorCode(&g_pages[i], code);
                __TestCopyFault(&g_pages[i], code);
            }
        }
    }
    for (unsigned int code = 0; code < FAULT_CODES; code++) {
        if (!(code & (FAULT_PRESENT | FAULT_RESERVED)) && !((code & FAULT_WRITE) && (code & FAULT_FETCH))) {
            __TestNullPointer(code);
        }
    }
    __TestDoubleFault();
    for (int vector = 0; vector < 256; vector++) {
        __TestClosedVector(vector);
    }

    for (int i = 0; i < COUNT(g_pages); i++) {
        for (int bits = 0; bits < 16; bits++) {
            int user = bits & 1, nxe = (bits >> 1) & 1, smep = (bits >> 2) & 1, old = (bits >> 3) & 1;

            for (enum Access access = ACCESS_READ; access < ACCESS_COUNT; access++) {
                const struct Page* page = &g_pages[i];

                if (!old) {
                    __TestAccess(page, 0, 0, access, user, nxe, smep);
                } else if (page->Attributes & MAPPING_COMMIT) {
                    // The rights were lower a moment ago: no write, no execute, no program.
                    __TestAccess(page, (page->Attributes | READ) & ~CODE, 1, access, user, nxe, smep);
                    __TestAccess(page, page->Attributes & ~USER, 1, access, user, nxe, smep);
                }
            }
        }
    }

    printf("%d bits: %d cases, %d failures\n", (int)(sizeof(void*) * 8), g_cases, g_failures);
    return g_failures == 0 ? 0 : 1;
}
