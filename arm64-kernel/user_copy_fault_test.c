/**
 * Host test of the copies between the kernel and a program on AArch64, with aborts inside them.
 *
 * The production assembly (memory/usercopy.S) copies between real pages. A few of them play the
 * memory of a program. Each has an entry in a made-up page table, and the page gets the rights
 * of that entry from mprotect. When an access fails, the production exception handler gets a
 * data abort and decides with the production code of memory/usercopy.c and
 * kernel/memory/space/usercopy.c.
 *
 * The program runs under qemu-aarch64 without a C library, so it makes its own system calls.
 * There LDTR and STTR work like LDR and STR. The page rights are the ones of a program then too.
 *
 * Each rule has a name. A broken rule prints one line, "FAIL <name>: ...".
 */
#ifndef EXCEPTIONS_SOURCE
#define EXCEPTIONS_SOURCE "../../kernel/arch/aarch64/exceptions/exceptions.c"
#endif
#ifndef USER_COPY_SOURCE
#define USER_COPY_SOURCE "../../kernel/memory/space/usercopy.c"
#endif
#ifndef ARM64_COPY_SOURCE
#define ARM64_COPY_SOURCE "../../kernel/arch/aarch64/memory/usercopy.c"
#endif
#include EXCEPTIONS_SOURCE
#include USER_COPY_SOURCE
#undef __MODULE
#include ARM64_COPY_SOURCE

#define PAGE_BYTES   4096UL
#define USER_BASE    0x50000000UL
#define USER_PAGES   6
#define KERNEL_BASE  0x58000000UL
#define KERNEL_PAGES 6
#define LONG_SHORT   34 // Four words and more than a word of single bytes
#define STOPPED      0x100

#define USER MAPPING_USERSPACE
#define DONE MAPPING_COMMIT
#define READ MAPPING_READONLY

// The kinds of a data abort, from the manual of the CPU (DFSC, for the last table level).
#define ABORT_TRANSLATION 0x07
#define ABORT_ACCESS_FLAG 0x0b
#define ABORT_PERMISSION  0x0f
#define ABORT_BUS         0x10
#define ABORT_TAG         0x11
#define ABORT_WALK        0x17
#define ABORT_PARITY      0x18
#define ABORT_ALIGNMENT   0x21
#define ABORT_CONFLICT    0x30
#define ABORT_ATOMIC      0x35

enum PageKind {
    PAGE_WRITABLE,
    PAGE_CONSTANT,
    PAGE_RESERVED_WRITABLE,
    PAGE_RESERVED_CONSTANT,
    PAGE_EMPTY,
    PAGE_NO_TABLE,
    PAGE_FOR_HANDLER,
    PAGE_NO_MEMORY,
    PAGE_OLD_COPY,
    PAGE_OF_KERNEL,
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
    int Faults;
    int Fills;
    int Invalidations;
    int Errors;
    int Panics;
} g_seen;

static SystemMachine_t  g_machine;
static MemorySpace_t    g_space;
static struct MSContext g_context;
static int              g_interruptsOff;
static unsigned int     g_abortKind;   // another kind of abort, or 0 for what the entry says
static int              g_noAddress;   // the CPU does not report the address
static const char*      g_case;
static size_t           g_caseLength, g_caseGood;
static int              g_failures;
static int              g_copies;

// ---- System calls of the host ----

static long
__HostCall(long number, long a, long b, long c, long d, long e, long f)
{
    register long x0 __asm__("x0") = a;
    register long x1 __asm__("x1") = b;
    register long x2 __asm__("x2") = c;
    register long x3 __asm__("x3") = d;
    register long x4 __asm__("x4") = e;
    register long x5 __asm__("x5") = f;
    register long x8 __asm__("x8") = number;

    __asm__ volatile("svc 0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x8) : "memory");
    return x0;
}

static void __Exit(int code) { __HostCall(93, code, 0, 0, 0, 0, 0); __builtin_unreachable(); }

static void
__Print(
    const char* text)
{
    size_t length = 0;

    while (text[length] != 0) {
        length++;
    }
    __HostCall(64, 1, (long)text, (long)length, 0, 0, 0);
}

static void
__PrintNumber(
    size_t number)
{
    char  digits[24];
    char* digit = &digits[sizeof(digits) - 1];

    *digit = 0;
    do {
        *--digit = (char)('0' + number % 10);
        number /= 10;
    } while (number != 0);
    __Print(digit);
}

static void
__Fail(
    const char* rule,
    const char* condition,
    int         line)
{
    if (++g_failures > 25) {
        return;
    }
    __Print("FAIL "); __Print(rule); __Print(": line "); __PrintNumber((size_t)line); __Print(", ");
    __Print(g_case); __Print(", "); __PrintNumber(g_caseLength); __Print(" bytes, "); __PrintNumber(g_caseGood);
    __Print(" before the border: "); __Print(condition); __Print("\n");
}

#define EXPECT(rule, condition) do { if (!(condition)) { __Fail(rule, #condition, __LINE__); } } while (0)

// The compiler can call these on its own.
void* memset(void* target, int value, size_t length)
{ volatile uint8_t* bytes = target; for (size_t i = 0; i < length; i++) { bytes[i] = (uint8_t)value; } return target; }
void* memcpy(void* target, const void* source, size_t length)
{ volatile uint8_t* to = target; const uint8_t* from = source; for (size_t i = 0; i < length; i++) { to[i] = from[i]; } return target; }

// ---- The rest of the kernel ----

SystemMachine_t* GetMachine(void) { return &g_machine; }
SystemCpuCore_t* CpuCoreCurrent(void) { return NULL; }
Thread_t* CpuCoreCurrentThread(SystemCpuCore_t* core) { (void)core; return (Thread_t*)&g_machine; }
MemorySpace_t* GetCurrentMemorySpace(void) { return &g_space; }
size_t GetMemorySpacePageSize(void) { return PAGE_BYTES; }
void* LookupGlobalHandle(uuid_t handle, HandleType_t type) { (void)handle; (void)type; return &g_context; }
void MutexLock(Mutex_t* mutex) { (void)mutex; }
oserr_t MutexTryLock(Mutex_t* mutex) { (void)mutex; return OS_EOK; }
void MutexUnlock(Mutex_t* mutex) { (void)mutex; }
void ArchMmuSyncCode(MemorySpace_t* space, vaddr_t address, size_t length) { (void)space; (void)address; (void)length; }
irqstate_t ArchIrqStateEnable(void) { return 0; }
irqstate_t ArchIrqStateDisable(void) { return 0; }
Context_t* SyscallHandle(Context_t* context) { return context; }
void CpuCoreEnterInterrupt(Context_t* context) { (void)context; }
Context_t* CpuCoreExitInterrupt(Context_t* context) { return context; }
void Arm64TimerAdvance(int preemptive) { (void)preemptive; }
void SignalExecuteLocalThreadTrap(Context_t* context, int signal, unsigned int flags, void* first, void* second)
{ (void)context; (void)signal; (void)flags; (void)first; (void)second; __Fail("signal", "no program gets a signal", __LINE__); }
void LogAppendMessage(enum OSSysLogLevel level, const char* format, ...) { (void)level; (void)format; g_seen.Errors++; }
void DebugPanic(int scope, Context_t* context, const char* message, ...) { (void)scope; (void)context; (void)message; g_seen.Panics++; }
void ArchProcessorHalt(void) { }

static uintptr_t __PageAddress(int page) { return USER_BASE + (uintptr_t)page * PAGE_BYTES; }

static void
__SetRights(
    uintptr_t address,
    int       rights)
{
    if (__HostCall(226, (long)address, PAGE_BYTES, rights, 0, 0, 0) != 0) {
        __Print("mprotect failed\n");
        __Exit(3);
    }
}

static void
__ApplyEntry(
    int page)
{
    unsigned int attributes = g_pages[page].Attributes;

    __SetRights(__PageAddress(page), !(attributes & DONE) ? 0 : (attributes & READ) ? 1 : 3);
}

oserr_t
GetMemorySpaceAttributes(
    MemorySpace_t* space,
    vaddr_t        address,
    size_t         length,
    unsigned int*  attributes)
{
    int page = (int)((address - USER_BASE) / PAGE_BYTES);

    (void)space;
    EXPECT("query", length == PAGE_BYTES && address >= USER_BASE && page < USER_PAGES);
    if (page >= USER_PAGES || g_pages[page].Kind == PAGE_NO_TABLE) {
        return OS_ENOENT;
    }
    *attributes = g_pages[page].Attributes;
    return OS_EOK;
}

enum OSPageFaultCode
DebugPageFault(
    Context_t* context,
    uintptr_t  address)
{
    int page = (int)((address - USER_BASE) / PAGE_BYTES);

    (void)context;
    if (address < USER_BASE || page >= USER_PAGES) {
        return OSPAGEFAULT_RESULT_FAULT;
    }
    g_seen.Fills++;
    EXPECT("fill", !g_interruptsOff);
    if (g_pages[page].Attributes == 0 || g_pages[page].Kind == PAGE_NO_MEMORY) {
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
    EXPECT("invalidate", (uintptr_t)start >= USER_BASE && length == PAGE_BYTES);
    g_seen.Invalidations++;
    // A CPU that faults for another reason does so again.
    if (g_abortKind == 0) {
        __ApplyEntry((int)(((uintptr_t)start - USER_BASE) / PAGE_BYTES));
    }
}

// ---- The CPU ----

// The part of the signal frame of Linux that is used here: the siginfo (128 bytes) and the
// ucontext, whose machine context starts at byte 176.
struct HostContext {
    uint8_t  Before[176];
    uint64_t FaultAddress;
    uint64_t Registers[31];
    uint64_t Sp;
    uint64_t Pc;
    uint64_t Pstate;
};

static void
__OnFault(
    int                 signal,
    void*               information,
    struct HostContext* host)
{
    static Context_t context;
    uint32_t         instruction = *(const uint32_t*)host->Pc;
    uintptr_t        address = *(uintptr_t*)((uint8_t*)information + 16);
    int              page = (int)((address - USER_BASE) / PAGE_BYTES);
    unsigned int     kind = ABORT_TRANSLATION;

    (void)signal;
    if (++g_seen.Faults > 30) {
        __Print("FAIL endless: ");
        __Print(g_case);
        __Print(": the access is repeated without an end\n");
        __Exit(1);
    }
    if (g_abortKind != 0) {
        kind = g_abortKind;
    } else if (address >= USER_BASE && page < USER_PAGES && (g_pages[page].Attributes & DONE)) {
        kind = ABORT_PERMISSION;
    }
    for (int i = 0; i < 31; i++) {
        context.X[i] = host->Registers[i];
    }
    context.Pc = host->Pc;
    context.Pstate = 5 | (g_interruptsOff ? 0x80 : 0);
    context.FaultAddress = g_noAddress ? 0xdead0000ULL : address;
    // Bit 22 of a load or store of one register is clear for a store.
    context.ErrorCode = (0x25ULL << 26) | (1U << 25) | kind | ((instruction & (1U << 22)) ? 0 : (1U << 6)) |
        (g_noAddress ? (1U << 10) : 0);
    Arm64HandleException(&context);
    host->Pc = context.Pc;
    if (g_seen.Panics != 0) {
        // The kernel stops. The routines call nothing, so their return address is in x30.
        host->Registers[0] = STOPPED;
        host->Pc = host->Registers[30];
    }
}

// ---- The checks ----

static void
__Reset(void)
{
    for (int i = 0; i < USER_PAGES; i++) {
        g_pages[i].Kind = PAGE_WRITABLE;
        g_pages[i].Attributes = g_kinds[PAGE_WRITABLE].Attributes;
        __ApplyEntry(i);
    }
    memset(&g_seen, 0, sizeof(g_seen));
}

static void
__SetPage(
    int           page,
    enum PageKind kind)
{
    g_pages[page].Kind = kind;
    g_pages[page].Attributes = g_kinds[kind].Attributes;
    __ApplyEntry(page);
    if (kind == PAGE_OLD_COPY || kind == PAGE_OF_KERNEL) {
        __SetRights(__PageAddress(page), 0);
    }
}

static uint8_t __Pattern(size_t index) { return (uint8_t)(index * 7 + index / 256 + 1); }

// Calls the routine itself, as the function around it would turn STOPPED into an error.
static int
__Copy(
    int       toUser,
    uintptr_t user,
    uintptr_t kernel,
    size_t    length,
    bool      mayFill)
{
    g_copies++;
    if (toUser) {
        return mayFill ? Arm64CopyToUserMayFill((void*)user, (void*)kernel, length)
                       : Arm64CopyToUserMustNotFill((void*)user, (void*)kernel, length);
    }
    return mayFill ? Arm64CopyFromUserMayFill((void*)kernel, (void*)user, length)
                   : Arm64CopyFromUserMustNotFill((void*)kernel, (void*)user, length);
}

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

static void
__TestBorder(
    enum PageKind kind,
    int           toUser,
    bool          mayFill,
    size_t        length,
    size_t        good)
{
    uintptr_t user = __PageAddress(2) - good;
    uintptr_t kernel = KERNEL_BASE + 61;
    uint8_t*  source = (uint8_t*)(toUser ? kernel : user);
    uint8_t*  destination = (uint8_t*)(toUser ? user : kernel);
    int       usable = good == length || __IsUsable(kind, toUser, mayFill);
    int       result;
    size_t    copied = 0;

    __Reset();
    for (size_t i = 0; i < length; i++) {
        source[i] = __Pattern(i);
        destination[i] = (uint8_t)~__Pattern(i);
    }
    destination[length] = 0xEE;
    __SetPage(2, kind);
    memset(&g_seen, 0, sizeof(g_seen));
    g_case = g_kinds[kind].Name;
    g_caseLength = length;
    g_caseGood = good;

    result = __Copy(toUser, user, kernel, length, mayFill);
    EXPECT("result", result == (usable ? 0 : 1));
    EXPECT("must-not-fill", mayFill || g_seen.Fills == 0);
    EXPECT("log", g_seen.Errors == 0);
    EXPECT("faults", g_seen.Faults <= 2 && (good != length || g_seen.Faults == 0));
    EXPECT("faults", g_seen.Fills <= 1 && g_seen.Invalidations <= 1);

    __SetRights(__PageAddress(2), 3);
    while (copied < length && destination[copied] == __Pattern(copied)) {
        copied++;
    }
    EXPECT("bytes", usable ? copied == length : (copied <= good && copied + 8 > good));
    for (size_t i = copied; i < length; i++) {
        if (destination[i] != (uint8_t)~__Pattern(i)) {
            EXPECT("bytes", !"nothing is written behind the part that was copied");
            break;
        }
    }
    EXPECT("bytes", destination[length] == 0xEE);
}

static void
__TestBorders(void)
{
    for (int kind = 0; kind < PAGE_KIND_COUNT; kind++) {
        for (int bits = 0; bits < 4; bits++) {
            for (size_t length = 1; length <= LONG_SHORT; length++) {
                for (size_t good = 0; good <= length; good++) {
                    __TestBorder(kind, bits & 1, (bits & 2) != 0, length, good);
                }
            }
            for (size_t good = 0; good <= 4099; good += 241) {
                __TestBorder(kind, bits & 1, (bits & 2) != 0, 4099, good);
            }
        }
    }
}

// A page that is there and allows the access, and an abort of another kind each time. The CPU
// would report it again without an end, so the first one must end the copy.
static void
__TestOtherAborts(void)
{
    static const struct {
        unsigned int Kind;
        const char*  Name;
    } aborts[] = {
        { ABORT_ACCESS_FLAG, "the access flag is clear" }, { ABORT_BUS, "a bus error" }, { ABORT_TAG, "a wrong tag" },
        { ABORT_WALK, "a bus error at a page table" }, { ABORT_PARITY, "a parity error" },
        { ABORT_ALIGNMENT, "an alignment error" }, { ABORT_CONFLICT, "two translations" },
        { ABORT_ATOMIC, "no atomic access" },
    };

    for (size_t i = 0; i < sizeof(aborts) / sizeof(aborts[0]); i++) {
        for (int bits = 0; bits < 8; bits++) {
            int  toUser = bits & 1;
            bool mayFill = (bits & 2) != 0;

            // Only a bus error can come without an address.
            if ((bits & 4) && aborts[i].Kind != ABORT_BUS) {
                continue;
            }
            __Reset();
            g_case = aborts[i].Name;
            g_caseLength = 100;
            g_caseGood = 0;
            __SetRights(__PageAddress(2), 0);
            g_abortKind = aborts[i].Kind;
            g_noAddress = (bits & 4) != 0;
            EXPECT("other-abort", __Copy(toUser, __PageAddress(2), KERNEL_BASE, 100, mayFill) == 1);
            EXPECT("other-abort", g_seen.Faults == 1 && g_seen.Fills == 0 && g_seen.Invalidations == 0);

            // The same on the kernel side stops the kernel.
            __Reset();
            __SetRights(KERNEL_BASE + PAGE_BYTES, 0);
            EXPECT("kernel-side", __Copy(toUser, __PageAddress(1), KERNEL_BASE + PAGE_BYTES - 40, 100, mayFill) == STOPPED);
            __SetRights(KERNEL_BASE + PAGE_BYTES, 3);
            g_abortKind = 0;
            g_noAddress = 0;
        }
    }
}

static void
__TestKernelFault(void)
{
    g_caseLength = 100;
    g_caseGood = 40;
    for (int bits = 0; bits < 4; bits++) {
        int  toUser = bits & 1;
        bool mayFill = (bits & 2) != 0;

        // At a word and at a single byte.
        g_case = "the kernel side is missing";
        for (size_t length = 41; length <= 100; length += 59) {
            __Reset();
            __SetRights(KERNEL_BASE + PAGE_BYTES, 0);
            EXPECT("kernel-side", __Copy(toUser, __PageAddress(1), KERNEL_BASE + PAGE_BYTES - 40, length, mayFill) == STOPPED);
            EXPECT("kernel-side", g_seen.Faults == 1);
            __SetRights(KERNEL_BASE + PAGE_BYTES, 3);
        }

        // The kernel buffer lies in the memory of a program by mistake. The access still belongs
        // to the kernel side.
        g_case = "the kernel side is a program address";
        __Reset();
        __SetPage(3, PAGE_EMPTY);
        EXPECT("kernel-side", __Copy(toUser, __PageAddress(1), __PageAddress(3), 100, mayFill) == STOPPED);

        g_case = "no address of a program";
        __Reset();
        EXPECT("kernel-side", __Copy(toUser, KERNEL_BASE + 0x100000, KERNEL_BASE, 100, mayFill) == STOPPED);
    }
}

static void
__TestInterruptsOff(void)
{
    g_interruptsOff = 1;
    g_case = "interrupts are off";
    for (int i = 0; i < 2; i++) {
        __Reset();
        __SetPage(1, PAGE_RESERVED_WRITABLE);
        EXPECT("interrupts-off", __Copy(0, __PageAddress(1), KERNEL_BASE, 100, true) == 1);
        EXPECT("interrupts-off", g_seen.Fills == 0 && g_seen.Errors == (i == 0 ? 1 : 0));

        __Reset();
        __SetPage(1, PAGE_RESERVED_WRITABLE);
        EXPECT("interrupts-off", __Copy(0, __PageAddress(1), KERNEL_BASE, 100, false) == 1 && g_seen.Errors == 0);
        __SetPage(1, PAGE_OLD_COPY);
        EXPECT("interrupts-off", __Copy(0, __PageAddress(1), KERNEL_BASE, 100, false) == 0);
    }
    g_interruptsOff = 0;
}

static void
__TestLabels(void)
{
    const char* const labels[2][3] = {
        { Arm64CopyMayFillBegin, Arm64CopyMayFillEnd, Arm64CopyMayFillExit },
        { Arm64CopyMustNotFillBegin, Arm64CopyMustNotFillEnd, Arm64CopyMustNotFillExit },
    };

    g_case = "the labels";
    for (int i = 0; i < 2; i++) {
        // The first instruction is an access of the program's memory (from), and the last one
        // before the branch at the end too, but for two (to).
        const struct {
            uintptr_t Pc;
            int       Inside;
        } places[] = {
            { (uintptr_t)labels[i][0], 1 }, { (uintptr_t)labels[i][0] - 4, 0 }, { (uintptr_t)labels[i][1] - 16, 1 },
            { (uintptr_t)labels[i][1], 0 }, { (uintptr_t)labels[i][2], 0 },
        };

        for (size_t j = 0; j < sizeof(places) / sizeof(places[0]); j++) {
            Context_t context;

            __Reset();
            __SetPage(1, PAGE_EMPTY);
            memset(&context, 0, sizeof(context));
            context.Pc = places[j].Pc;
            context.Pstate = 5;
            context.FaultAddress = __PageAddress(1);
            context.ErrorCode = (0x25ULL << 26) | ABORT_TRANSLATION;
            g_caseLength = (size_t)i;
            g_caseGood = j;
            EXPECT("labels", Arm64UserCopyHandleFault(&context) == (places[j].Inside != 0));
            EXPECT("labels", context.Pc == (places[j].Inside ? (uintptr_t)labels[i][2] : places[j].Pc));
        }
    }
}

// The functions around the routines, which the shared code calls.
static void
__TestFunctions(void)
{
    uint8_t* kernel = (uint8_t*)KERNEL_BASE;
    uint8_t* user = (uint8_t*)__PageAddress(1);

    g_case = "the functions";
    for (int fill = 0; fill < 2; fill++) {
        for (int toUser = 0; toUser < 2; toUser++) {
            oserr_t status;

            __Reset();
            memset(kernel, 0x11, 32);
            memset(user, 0x22, 32);
            status = toUser ? ArchCopyToUser(user, kernel, 32, fill != 0) : ArchCopyFromUser(kernel, user, 32, fill != 0);
            EXPECT("functions", status == OS_EOK && kernel[31] == user[31] && user[31] == (toUser ? 0x11 : 0x22));

            // Only the one that may fill gets a reserved page.
            __Reset();
            __SetPage(1, PAGE_RESERVED_WRITABLE);
            status = toUser ? ArchCopyToUser(user, kernel, 32, fill != 0) : ArchCopyFromUser(kernel, user, 32, fill != 0);
            EXPECT("functions", status == (fill ? OS_EOK : OS_EINVALPARAMS) && g_seen.Fills == fill);
        }
    }
}

// The two functions that can sleep, on every kind of page. They look up no page before the
// copy, so the CPU and the exception handler decide.
static void
__TestSleepingFunctions(void)
{
    uint8_t* kernel = (uint8_t*)KERNEL_BASE;
    uint8_t* user = (uint8_t*)__PageAddress(1) - 50;

    g_caseLength = 100;
    g_caseGood = 50;
    for (int run = 0; run < 2 * PAGE_KIND_COUNT; run++) {
        enum PageKind kind = (enum PageKind)(run / 2);
        int           toUser = run % 2;
        int           usable = __IsUsable(kind, toUser, true);
        oserr_t       status;

        __Reset();
        memset(kernel, toUser ? 0x77 : 0xAA, 200);
        memset(user, toUser ? 0xAA : 0x77, 200);
        __SetPage(1, kind);
        memset(&g_seen, 0, sizeof(g_seen));
        g_case = g_kinds[kind].Name;
        status = toUser ? MemorySpaceCopyToUser(user, kernel, 100) : MemorySpaceCopyFromUser(kernel, user, 100);
        EXPECT("sleeping", status == (usable ? OS_EOK : OS_EINVALPARAMS));
        EXPECT("sleeping", g_seen.Faults <= 2 && g_seen.Fills <= 1 && g_seen.Panics == 0);
        if (usable && toUser) {
            EXPECT("sleeping", user[0] == 0x77 && user[99] == 0x77);
        }

        // Nothing of the program stays behind when a read failed.
        for (int i = 0; !usable && !toUser && i < 100; i++) {
            EXPECT("half", kernel[i] == 0);
        }
        EXPECT("half", toUser || kernel[100] == 0xAA);
    }

    // A kernel thread has no user memory.
    __Reset();
    g_case = "a kernel thread";
    g_space.GroupGlobalHandleID = UUID_INVALID;
    EXPECT("sleeping", MemorySpaceCopyFromUser(kernel, user, 100) == OS_EINVALPARAMS);
    EXPECT("sleeping", MemorySpaceCopyToUser(user, kernel, 100) == OS_EINVALPARAMS);
    g_space.GroupGlobalHandleID = 1;
}

static void
__RunTests(void)
{
    // The kernel's sigaction: handler, flags (SA_SIGINFO and SA_NODEFER) and mask. The kernel
    // of the host returns from the handler by itself on this architecture.
    static struct { void* Handler; unsigned long Flags; void* Restorer; unsigned long Mask; } action;

    action.Handler = (void*)__OnFault;
    action.Flags = 4 | 0x40000000;
    if (__HostCall(134, 11, (long)&action, 0, 8, 0, 0) != 0 || __HostCall(134, 7, (long)&action, 0, 8, 0, 0) != 0 ||
        __HostCall(222, USER_BASE, USER_PAGES * PAGE_BYTES, 3, 0x32, -1, 0) != (long)USER_BASE ||
        __HostCall(222, KERNEL_BASE, KERNEL_PAGES * PAGE_BYTES, 3, 0x32, -1, 0) != (long)KERNEL_BASE) {
        __Print("cannot set the test up\n");
        __Exit(3);
    }
    g_space.GroupGlobalHandleID = 1;
    g_machine.MemoryMap.UserHeap = (SystemMemoryRange_t) { .Start = USER_BASE, .Length = USER_PAGES * PAGE_BYTES };

    __TestLabels();
    __TestBorders();
    __TestOtherAborts();
    __TestKernelFault();
    __TestInterruptsOff();
    __TestFunctions();
    __TestSleepingFunctions();
    __PrintNumber((size_t)g_copies);
    __Print(" copies, ");
    __PrintNumber((size_t)g_failures);
    __Print(" failures\n");
    __Exit(g_failures == 0 ? 0 : 1);
}

void __attribute__((naked))
_start(void)
{
    __asm__("mov x29, xzr\n mov x30, xzr\n b __EnterTests\n");
}

void __EnterTests(void) { __RunTests(); }
