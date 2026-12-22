// Checks which cache instructions the AArch64 code sync issues, and in which
// order, for each kind of CPU and for systems that mix them. The production
// kernel/arch/aarch64/cpu/cpu.c is included as it is. The system register and
// cache macros of <arm64/cpu.h> are replaced: register reads return the values
// of the test, and each cache instruction is written to a log. cpu.c holds
// AArch64 instructions, so this is a freestanding AArch64 program run under
// qemu-aarch64, without a C library. QEMU does not model the caches, so whether
// a CPU sees the new code can only be tested on a board.
#include <os/osdefs.h>

static uint64_t __ReadRegister(const char* name);
static void     __WriteRegister(const char* name, uint64_t value);
static void     __LogLine(const char* name, uint64_t address);
static void     __LogStep(const char* name);

#define ARM64_READ_SYSTEM(name, value)  ((value) = __ReadRegister(#name))
#define ARM64_WRITE_SYSTEM(name, value) __WriteRegister(#name, (uint64_t)(value))
#define ARM64_CACHE_LINE(name, address) __LogLine(name, (uint64_t)(address))
#define ARM64_CACHE_STEP(name)          __LogStep(name)

#ifndef CPU_SOURCE
#define CPU_SOURCE "../../kernel/arch/aarch64/cpu/cpu.c"
#endif
#include CPU_SOURCE

// Linux AArch64 system call numbers used by this freestanding program.
#define SYSCALL_WRITE   64
#define SYSCALL_EXIT    93
#define STANDARD_OUTPUT 1

// CTR_EL0 of real CPUs, as their manuals give it and QEMU reports it. Both the
// Cortex-A72 (Raspberry Pi 4) and the Cortex-A76 (Raspberry Pi 5) have a PIPT
// instruction cache with 64 byte lines and need both steps. The Cortex-A53 has
// the same lines and a VIPT cache.
#define CTR_CORTEX_A72 0x8444c004ULL
#define CTR_CORTEX_A76 0x8444c004ULL
#define CTR_CORTEX_A53 0x84448004ULL

// Made-up CPUs. The low four bits are the instruction line size and bits 19:16
// the data line size, both as log2(words). Bits 15:14 are the policy.
#define CTR_PIPT_SMALL_LINES  0x8002c003ULL // PIPT, 16 byte data, 32 byte instruction lines
#define CTR_VPIPT             0x84440004ULL // Policy 0b00
#define CTR_RESERVED_POLICY   0x84444004ULL // Policy 0b01
#define CTR_NO_CLEAN          0x9444c004ULL // PIPT with IDC
#define CTR_NO_INVALIDATE     0xa444c004ULL // PIPT with DIC
#define CTR_NOTHING_NEEDED    0xb444c004ULL // PIPT with IDC and DIC
#define CTR_VIPT_NO_CLEAN     0x94448004ULL // VIPT with IDC
#define CTR_VIPT_NOTHING      0xb4448004ULL // VIPT with IDC and DIC

// The only memory the kernel has mapped in this test. A cache instruction by
// address faults outside of it on a real CPU, so the log refuses that.
#define MAPPED_START 0x40000000ULL
#define MAPPED_END   0x40004000ULL

#define LOG_LIMIT 4096

enum LogKind {
    LogClean,          // dc cvau
    LogInvalidateLine, // ic ivau
    LogInvalidateAll,  // ic ialluis
    LogBarrier,        // dsb ish
    LogContext         // isb
};

struct LogEntry {
    enum LogKind Kind;
    uint64_t     Address;
};

static struct LogEntry g_log[LOG_LIMIT];
static unsigned int    g_logCount;
static unsigned int    g_logRead;
static uint64_t        g_cacheType;

static long
__Syscall(
    _In_ long number,
    _In_ long first,
    _In_ long second,
    _In_ long third)
{
    register long x0 __asm__("x0") = first;
    register long x1 __asm__("x1") = second;
    register long x2 __asm__("x2") = third;
    register long x8 __asm__("x8") = number;

    __asm__ volatile("svc 0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x8) : "memory");
    return x0;
}

static void
__WriteText(
    _In_ const char* text)
{
    unsigned long length = 0;

    while (text[length]) {
        length++;
    }
    __Syscall(SYSCALL_WRITE, STANDARD_OUTPUT, (long)text, (long)length);
}

#define TEXT_OF(value)  #value
#define LINE_TEXT(line) TEXT_OF(line)
#define CHECK(value) do { \
        if (!(value)) { \
            __WriteText("failed at line " LINE_TEXT(__LINE__) ": " #value "\n"); \
            __Syscall(SYSCALL_EXIT, 1, 0, 0); \
        } \
    } while (0)

static bool
__SameText(
    _In_ const char* first,
    _In_ const char* second)
{
    while (*first && *first == *second) {
        first++;
        second++;
    }
    return *first == *second;
}

SystemMachine_t*
GetMachine(void)
{
    CHECK(!"the machine is not used by the code sync");
    return NULL;
}

// The other registers say that no optional CPU feature exists. A register that
// the setup of a CPU does not read today is refused.
static uint64_t
__ReadRegister(
    _In_ const char* name)
{
    if (__SameText(name, "ctr_el0")) {
        return g_cacheType;
    }
    CHECK(__SameText(name, "id_aa64pfr0_el1") || __SameText(name, "id_aa64isar2_el1") ||
          __SameText(name, "cpacr_el1"));
    return 0;
}

static void
__WriteRegister(
    _In_ const char* name,
    _In_ uint64_t    value)
{
    CHECK(__SameText(name, "tpidr_el1") && value != 0);
}

static void
__Log(
    _In_ enum LogKind kind,
    _In_ uint64_t     address)
{
    CHECK(g_logCount < LOG_LIMIT);
    g_log[g_logCount++] = (struct LogEntry){ .Kind = kind, .Address = address };
}

static void
__LogLine(
    _In_ const char* name,
    _In_ uint64_t    address)
{
    CHECK(address >= MAPPED_START && address < MAPPED_END);
    if (__SameText(name, "dc cvau")) {
        __Log(LogClean, address);
        return;
    }
    CHECK(__SameText(name, "ic ivau"));
    __Log(LogInvalidateLine, address);
}

// "ic iallu" and "dsb ishst" are real instructions, but the first one reaches
// only one CPU and the second one does not wait for cache maintenance. So they
// are refused like any other name.
static void
__LogStep(
    _In_ const char* name)
{
    if (__SameText(name, "ic ialluis")) {
        __Log(LogInvalidateAll, 0);
    } else if (__SameText(name, "dsb ish")) {
        __Log(LogBarrier, 0);
    } else {
        CHECK(__SameText(name, "isb"));
        __Log(LogContext, 0);
    }
}

// Starts a system. The CPUs run their real setup, one after the other.
static void
__StartSystem(
    _In_ const uint64_t* cacheTypes,
    _In_ unsigned int    count)
{
    for (unsigned int i = 0; i < count; i++) {
        g_cacheType = cacheTypes[i];
        Arm64InitializeLocal(i);
    }

    // The CPU that runs the sync must use the kept values of the whole system.
    // This value would make it do nothing.
    g_cacheType = CTR_NOTHING_NEEDED;
    g_logCount = 0;
    g_logRead = 0;
}

static void
__StartOne(
    _In_ uint64_t cacheType)
{
    __StartSystem(&cacheType, 1);
}

static void
__ExpectStep(
    _In_ enum LogKind kind)
{
    CHECK(g_logRead < g_logCount);
    CHECK(g_log[g_logRead].Kind == kind);
    g_logRead++;
}

// Expects one instruction for each line from first up to end, in order.
static void
__ExpectLines(
    _In_ enum LogKind kind,
    _In_ uint64_t     first,
    _In_ uint64_t     end,
    _In_ uint64_t     lineSize)
{
    for (uint64_t address = first; address < end; address += lineSize) {
        CHECK(g_logRead < g_logCount);
        CHECK(g_log[g_logRead].Kind == kind);
        CHECK(g_log[g_logRead].Address == address);
        g_logRead++;
    }
}

static void
__ExpectEnd(void)
{
    CHECK(g_logRead == g_logCount);
    g_logCount = 0;
    g_logRead = 0;
}

static void
__ExpectFinish(void)
{
    __ExpectStep(LogBarrier);
    __ExpectStep(LogContext);
    __ExpectEnd();
}

static void
__Sync(
    _In_ uint64_t address,
    _In_ size_t   length)
{
    Arm64CodeSyncRange(address, length);
    Arm64CodeSyncFinish();
}

// Before the boot CPU has added its values, all the work is done with the
// smallest lines the register can describe. Must run first.
static void
__TestBeforeStart(void)
{
    __Sync(MAPPED_START, 16);
    __ExpectLines(LogClean, MAPPED_START, MAPPED_START + 16, 4);
    __ExpectStep(LogBarrier);
    __ExpectStep(LogInvalidateAll);
    __ExpectFinish();
}

// Range by range: clean, wait, invalidate, and the final wait.
static void
__ExpectRangeSync(
    _In_ uint64_t first,
    _In_ uint64_t end,
    _In_ uint64_t dataLine,
    _In_ uint64_t instructionLine)
{
    __ExpectLines(LogClean, first & ~(dataLine - 1), end, dataLine);
    __ExpectStep(LogBarrier);
    __ExpectLines(LogInvalidateLine, first & ~(instructionLine - 1), end, instructionLine);
    __ExpectFinish();
}

static void
__TestPhysicalCaches(void)
{
    static const uint64_t boards[] = { CTR_CORTEX_A72, CTR_CORTEX_A76 };

    for (unsigned int i = 0; i < SIZEOF_ARRAY(boards); i++) {
        __StartOne(boards[i]);
        __Sync(MAPPED_START, 0x1000);
        __ExpectRangeSync(MAPPED_START, MAPPED_START + 0x1000, 64, 64);

        // Starts and ends inside a line: 0x1c0, 0x200 and 0x240.
        __Sync(MAPPED_START + 0x1fc, 0x48);
        __ExpectLines(LogClean, MAPPED_START + 0x1c0, MAPPED_START + 0x280, 64);
        __ExpectStep(LogBarrier);
        __ExpectLines(LogInvalidateLine, MAPPED_START + 0x1c0, MAPPED_START + 0x280, 64);
        __ExpectFinish();

        // Ends at a line boundary, so the next line is not touched.
        __Sync(MAPPED_START + 0x1c1, 0x3f);
        __ExpectRangeSync(MAPPED_START + 0x1c0, MAPPED_START + 0x200, 64, 64);

        // One byte, the last mapped one.
        __Sync(MAPPED_END - 1, 1);
        __ExpectRangeSync(MAPPED_END - 64, MAPPED_END, 64, 64);
    }

    // The two line sizes are separate fields.
    __StartOne(CTR_PIPT_SMALL_LINES);
    __Sync(MAPPED_START + 0x24, 0x20);
    __ExpectLines(LogClean, MAPPED_START + 0x20, MAPPED_START + 0x44, 16);
    __ExpectStep(LogBarrier);
    __ExpectLines(LogInvalidateLine, MAPPED_START + 0x20, MAPPED_START + 0x44, 32);
    __ExpectFinish();
}

// Every policy but PIPT cleans the range and then empties the whole cache.
static void
__TestOtherPolicies(void)
{
    static const uint64_t policies[] = { CTR_CORTEX_A53, CTR_VPIPT, CTR_RESERVED_POLICY };

    for (unsigned int i = 0; i < SIZEOF_ARRAY(policies); i++) {
        __StartOne(policies[i]);
        __Sync(MAPPED_START + 0x1fc, 0x48);
        __ExpectLines(LogClean, MAPPED_START + 0x1c0, MAPPED_START + 0x280, 64);
        __ExpectStep(LogBarrier);
        __ExpectStep(LogInvalidateAll);
        __ExpectFinish();

        // Several ranges still empty the cache once.
        Arm64CodeSyncRange(MAPPED_START, 64);
        Arm64CodeSyncRange(MAPPED_START + 0x2000, 64);
        Arm64CodeSyncFinish();
        __ExpectLines(LogClean, MAPPED_START, MAPPED_START + 64, 64);
        __ExpectLines(LogClean, MAPPED_START + 0x2000, MAPPED_START + 0x2040, 64);
        __ExpectStep(LogBarrier);
        __ExpectStep(LogInvalidateAll);
        __ExpectFinish();
    }
}

// IDC and DIC leave out one step each. The final wait always stays.
static void
__TestStepsNotNeeded(void)
{
    __StartOne(CTR_NO_CLEAN);
    __Sync(MAPPED_START, 0x80);
    __ExpectStep(LogBarrier);
    __ExpectLines(LogInvalidateLine, MAPPED_START, MAPPED_START + 0x80, 64);
    __ExpectFinish();

    __StartOne(CTR_NO_INVALIDATE);
    __Sync(MAPPED_START, 0x80);
    __ExpectLines(LogClean, MAPPED_START, MAPPED_START + 0x80, 64);
    __ExpectFinish();

    __StartOne(CTR_VIPT_NO_CLEAN);
    __Sync(MAPPED_START, 0x80);
    __ExpectStep(LogBarrier);
    __ExpectStep(LogInvalidateAll);
    __ExpectFinish();

    __StartOne(CTR_NOTHING_NEEDED);
    __Sync(MAPPED_START, 0x80);
    __ExpectFinish();

    __StartOne(CTR_VIPT_NOTHING);
    __Sync(MAPPED_START, 0x80);
    __ExpectFinish();
}

// The strictest CPU decides, whichever order the CPUs start in.
static void
__TestMixedSystems(void)
{
    static const uint64_t onePolicy[][3] = {
        { CTR_CORTEX_A53, CTR_CORTEX_A76, CTR_CORTEX_A76 },
        { CTR_CORTEX_A76, CTR_CORTEX_A53, CTR_CORTEX_A76 },
        { CTR_CORTEX_A76, CTR_CORTEX_A76, CTR_CORTEX_A53 }
    };
    static const uint64_t oneWithSteps[][2] = {
        { CTR_NOTHING_NEEDED, CTR_CORTEX_A76 },
        { CTR_CORTEX_A76, CTR_NOTHING_NEEDED },
        { CTR_NO_CLEAN, CTR_NO_INVALIDATE },
        { CTR_NO_INVALIDATE, CTR_NO_CLEAN }
    };
    static const uint64_t smallLines[][2] = {
        { CTR_CORTEX_A76, CTR_PIPT_SMALL_LINES },
        { CTR_PIPT_SMALL_LINES, CTR_CORTEX_A76 }
    };
    static const uint64_t agree[] = { CTR_NOTHING_NEEDED, CTR_NOTHING_NEEDED };
    static const uint64_t otherPolicies[] = { CTR_VPIPT, CTR_CORTEX_A53 };

    for (unsigned int i = 0; i < SIZEOF_ARRAY(onePolicy); i++) {
        __StartSystem(onePolicy[i], 3);
        __Sync(MAPPED_START, 0x80);
        __ExpectLines(LogClean, MAPPED_START, MAPPED_START + 0x80, 64);
        __ExpectStep(LogBarrier);
        __ExpectStep(LogInvalidateAll);
        __ExpectFinish();
    }

    // One CPU needs a clean, one an invalidation, so both are done.
    for (unsigned int i = 0; i < SIZEOF_ARRAY(oneWithSteps); i++) {
        __StartSystem(oneWithSteps[i], 2);
        __Sync(MAPPED_START, 0x80);
        __ExpectRangeSync(MAPPED_START, MAPPED_START + 0x80, 64, 64);
    }

    for (unsigned int i = 0; i < SIZEOF_ARRAY(smallLines); i++) {
        __StartSystem(smallLines[i], 2);
        __Sync(MAPPED_START, 0x80);
        __ExpectRangeSync(MAPPED_START, MAPPED_START + 0x80, 16, 32);
    }

    // A step stays out when no CPU needs it.
    __StartSystem(agree, 2);
    __Sync(MAPPED_START, 0x80);
    __ExpectFinish();

    // Two different policies that are both not PIPT.
    __StartSystem(otherPolicies, 2);
    __Sync(MAPPED_START, 0x40);
    __ExpectLines(LogClean, MAPPED_START, MAPPED_START + 0x40, 64);
    __ExpectStep(LogBarrier);
    __ExpectStep(LogInvalidateAll);
    __ExpectFinish();
}

// An empty range issues nothing, also when its address is not mapped.
static void
__TestEmptyRange(void)
{
    __StartOne(CTR_CORTEX_A76);
    Arm64CodeSyncRange(MAPPED_START + 0x10, 0);
    Arm64CodeSyncRange(0x10, 0);
    __ExpectEnd();
}

void
_start(void)
{
    __TestBeforeStart();
    __TestPhysicalCaches();
    __WriteText("ARM64 code sync by address on PIPT caches: PASS\n");
    __TestOtherPolicies();
    __WriteText("ARM64 code sync of the whole cache on other policies: PASS\n");
    __TestStepsNotNeeded();
    __WriteText("ARM64 code sync leaves out steps the hardware does: PASS\n");
    __TestMixedSystems();
    __WriteText("ARM64 code sync on systems with different CPUs: PASS\n");
    __TestEmptyRange();
    __WriteText("ARM64 code sync of an empty range: PASS\n");
    __Syscall(SYSCALL_EXIT, 0, 0, 0);
    __builtin_unreachable();
}
