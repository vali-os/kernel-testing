// Run the setup of the x87, SSE and AVX registers against a made-up x86 CPU.
//
// The test links the production xstate.c, cpu.c, thread.c and exceptions.c, and the
// production boot.s and _thread.s of the word size it is built for. The assembly routines have
// the prefix asm_ here, and the wrappers below call them with the calling
// convention of the kernel.
//
// CPUID is answered by the made-up CPU (x86_extended_state_cpu.h). The instructions
// that read or write CR0, CR4 and XCR0 fault in a normal program. The signal handler
// of x86_extended_state_traps.c carries them out on the made-up CPU instead, which
// refuses what a real CPU refuses. FXSAVE and FXRSTOR run on the CPU of the host.
//
// x86_extended_state_test.py builds and runs this file.
#include <arch/interrupts.h>
#include <arch/thread.h>
#include <arch/utils.h>
#include <arch/x86/apic.h>
#include <arch/x86/cpu.h>
#include <arch/x86/memory.h>
#include <component/cpu.h>
#include <heap.h>
#include <log.h>
#include <machine.h>
#include <memoryspace.h>
#include <debug.h>
#include <threading.h>
#if defined(__i386__)
#include <arch/x86/x32/gdt.h>
#else
#include <arch/x86/x64/gdt.h>
#endif

#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../kernel/components/cpu_private.h"
#include "x86_extended_state_cpu.h"

// The runner only counts a mutation as found when this text is in the output.
#define FAIL(...) do { \
    printf("check failed: line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); \
    fflush(NULL); _Exit(1); \
} while (0)
#define CHECK(condition) do { if (!(condition)) { FAIL("%s (%s)", #condition, g_case); } } while (0)

#define CR0_TS          (1u << 3)
#define CR4_PSE         (1u << 4)
#define CR4_PAE         (1u << 5)
#define CR4_MCE         (1u << 6)
#define CR4_PGE         (1u << 7)
#define CR4_OSFXSR      (1u << 9)
#define CR4_OSXMMEXCPT  (1u << 10)
#define CR4_SMXE        (1u << 14)
#define CR4_OSXSAVE     (1u << 18)

#define XCR0_X87        0x1u
#define XCR0_SSE        0x2u
#define XCR0_AVX        0x4u
#define XCR0_AVX512     0xE0u
#define XCR0_AMX        0x60000u

#define FXSAVE_SIZE     512
#define AREA_ALIGNMENT  64
#define OFFSET_CONTROL  0
#define OFFSET_MXCSR    24
#define OFFSET_ST       32
#define OFFSET_XMM      160
#define X87_CONTROL     0x37F
#define MXCSR           0x1F80

#if defined(__i386__)
#define XMM_COUNT 8
#define KERNEL_CALL
#else
#define XMM_COUNT 16
#define KERNEL_CALL __attribute__((ms_abi))
#endif

struct CpuKind {
    const char* Name;
    uint32_t    Ecx;    // CPUID leaf 1, without the OSXSAVE bit
    uint32_t    Groups; // the bits that XCR0 accepts
};

// Each kind but the last has no SMX, so a write of CR4 bit 14 faults there.
static const struct CpuKind g_kinds[] = {
    { "no XSAVE", 0, 0 },
    { "XSAVE without AVX", CPUID_FEAT_ECX_XSAVE, XCR0_X87 | XCR0_SSE },
    { "AVX", CPUID_FEAT_ECX_XSAVE | CPUID_FEAT_ECX_AVX, XCR0_X87 | XCR0_SSE | XCR0_AVX },
    { "AVX-512 and AMX", CPUID_FEAT_ECX_XSAVE | CPUID_FEAT_ECX_AVX,
      XCR0_X87 | XCR0_SSE | XCR0_AVX | XCR0_AVX512 | XCR0_AMX },
    { "AVX and SMX", CPUID_FEAT_ECX_XSAVE | CPUID_FEAT_ECX_AVX | CPUID_FEAT_ECX_SMX,
      XCR0_X87 | XCR0_SSE | XCR0_AVX },
};
#define KIND_COUNT (sizeof(g_kinds) / sizeof(g_kinds[0]))

// What CPUID says about OSXSAVE. A real CPU shows the bit of CR4. The other two
// lie, to show that nothing depends on the answer.
enum OsxsaveAnswer { OSXSAVE_AS_IN_CR4, OSXSAVE_ALWAYS, OSXSAVE_NEVER };

struct Write {
    enum ModelRegister Register;
    uint64_t           Before;
    uint64_t           After;
};

static struct {
    const struct CpuKind* Kind;
    enum OsxsaveAnswer    Answer;
    uint64_t              Cr0;
    uint64_t              Cr4;
    uint64_t              Xcr0;
    struct Write          Writes[32];
    int                   WriteCount;
    uint32_t              Leaves[32];
    int                   LeafCount;
} g_cpu;

// The entry of the exceptions. It has no header.
extern void ExceptionEntry(Context_t* context);

// The threads of the test. A Thread_t pointer is the address of a member.
struct ModelThread {
    PlatformThreadBlock_t Block;
    unsigned int          Flags;
};
enum { THREAD_A, THREAD_B, THREAD_KERNEL, THREAD_IDLE, THREAD_COUNT };
static struct ModelThread g_threads[THREAD_COUNT];

// The saves and loads in order, for example "sA lB". A capital S or L is one with XSAVE.
static char g_events[128];

static SystemMachine_t       g_machine;
static const char*           g_case = "";
static char                  g_log[4][256];
static enum OSSysLogLevel    g_logLevels[4];
static int                   g_logCount;

// The heap. Each block has bytes behind it that must stay.
#define BLOCK_COUNT  8
static uint8_t g_blocks[BLOCK_COUNT][0x1200] __attribute__((aligned(64)));
static int     g_blockUsed[BLOCK_COUNT];
static size_t  g_blockSize;     // of the last request
static size_t  g_blockOffset;   // added to the address of a block
static int     g_heapEmpty;

// What the exception code did.
static int g_signal;
static int g_panics;
static int g_hardFaults;

static uint8_t g_first[FXSAVE_SIZE] __attribute__((aligned(16)));
static uint8_t g_second[FXSAVE_SIZE] __attribute__((aligned(16)));

// ---- The made-up CPU ----

void
ModelWriteRegister(
    enum ModelRegister target,
    uint64_t           value)
{
    uint64_t  features = 0x7FF; // The bits up to OSXMMEXCPT, which every kind has.
    uint64_t* current;

    switch (target) {
        case MODEL_CR0:
            current = &g_cpu.Cr0;
            break;
        case MODEL_CR4:
            current = &g_cpu.Cr4;
            features |= (g_cpu.Kind->Ecx & CPUID_FEAT_ECX_SMX) ? CR4_SMXE : 0;
            features |= (g_cpu.Kind->Ecx & CPUID_FEAT_ECX_XSAVE) ? CR4_OSXSAVE : 0;
            if (value & ~features) {
                FAIL("the CPU faults on the write of 0x%llx to CR4 (%s)", (unsigned long long)value, g_case);
            }
            break;
        default:
            current = &g_cpu.Xcr0;
            if (!(g_cpu.Cr4 & CR4_OSXSAVE)) {
                FAIL("the CPU faults on a write to XCR0 without OSXSAVE (%s)", g_case);
            }
            if ((value & ~(uint64_t)g_cpu.Kind->Groups) || !(value & XCR0_X87) ||
                ((value & XCR0_AVX) && !(value & XCR0_SSE))) {
                FAIL("the CPU faults on the write of 0x%llx to XCR0 (%s)", (unsigned long long)value, g_case);
            }
            break;
    }

    CHECK(g_cpu.WriteCount < 32);
    g_cpu.Writes[g_cpu.WriteCount++] = (struct Write) { target, *current, value };
    *current = value;
}

void
ModelCpuid(
    uint32_t  leaf,
    uint32_t  subleaf,
    uint32_t* eax,
    uint32_t* ebx,
    uint32_t* ecx,
    uint32_t* edx)
{
    int osxsave = g_cpu.Answer == OSXSAVE_ALWAYS ||
        (g_cpu.Answer == OSXSAVE_AS_IN_CR4 && (g_cpu.Cr4 & CR4_OSXSAVE));

    CHECK(g_cpu.LeafCount < 32);
    g_cpu.Leaves[g_cpu.LeafCount++] = leaf;
    *eax = *ebx = *ecx = *edx = 0;
    switch (leaf) {
        case 0:
            *eax = 0xD;
            memcpy(ebx, "Genu", 4);
            memcpy(edx, "ineI", 4);
            memcpy(ecx, "ntel", 4);
            break;
        case 1:
            *ecx = g_cpu.Kind->Ecx | (osxsave ? CPUID_FEAT_ECX_OSXSAVE : 0);
            *edx = CPUID_FEAT_EDX_FPU | CPUID_FEAT_EDX_MSR | CPUID_FEAT_EDX_PGE | CPUID_FEAT_EDX_FXSR |
                CPUID_FEAT_EDX_SSE | CPUID_FEAT_EDX_SSE2;
            break;
        case 0xD:
            *eax = subleaf == 0 ? g_cpu.Kind->Groups : 0;
            *ebx = subleaf == 0 ? 832 : 0;
            break;
        case 0x80000000:
            *eax = 0x80000000;
            break;
        default:
            break;
    }
}

void
ModelRefuse(
    const char* what)
{
    FAIL("the CPU faults on %s (%s)", what, g_case);
}

uint64_t
ModelReadRegister(
    enum ModelRegister source)
{
    switch (source) {
        case MODEL_CR0:
            return g_cpu.Cr0;
        case MODEL_CR4:
            return g_cpu.Cr4;
        default:
            if (!(g_cpu.Cr4 & CR4_OSXSAVE)) {
                FAIL("the CPU faults on a read of XCR0 without OSXSAVE (%s)", g_case);
            }
            return g_cpu.Xcr0;
    }
}

// The kernel files are built without the vector registers, as in the kernel. The same
// must hold for all functions here that they call at a thread switch. Otherwise the
// test itself would change the registers that it looks at.
#pragma clang attribute push(__attribute__((target("general-regs-only"))), apply_to = function)

static void
__AddEvent(
    char             event,
    const uintptr_t* area)
{
    size_t length = 0;
    int    thread = 0;

    while (thread < THREAD_COUNT && g_threads[thread].Block.MathBuffer != (void*)area) {
        thread++;
    }
    while (g_events[length] != 0) {
        length++;
    }
    CHECK(thread < THREAD_COUNT && length < sizeof(g_events) - 4);
    if (length != 0) {
        g_events[length++] = ' ';
    }
    g_events[length++] = event;
    g_events[length++] = "ABKI"[thread];
    g_events[length] = 0;
}

// ---- The assembly routines of the kernel ----

#define ROUTINE(name) \
    extern void KERNEL_CALL asm_##name(void); \
    void name(void) { asm_##name(); }
#define AREA_ROUTINE(name, event) \
    extern void KERNEL_CALL asm_##name(uintptr_t* area); \
    void name(uintptr_t* area) { __AddEvent(event, area); asm_##name(area); }

ROUTINE(CpuEnableSse)
ROUTINE(CpuEnableFpu)
ROUTINE(CpuEnableGpe)
#ifdef TS_ROUTINE
ROUTINE(set_ts)
#endif
AREA_ROUTINE(load_fpu, 'l')
AREA_ROUTINE(save_fpu, 's')
#ifdef OLD_ROUTINES
ROUTINE(CpuEnableXSave)
ROUTINE(CpuEnableAvx)
#else
extern size_t KERNEL_CALL asm_CpuReadControlRegister4(void);
extern void KERNEL_CALL   asm_CpuWriteControlRegister4(size_t value);
size_t CpuReadControlRegister4(void) { return asm_CpuReadControlRegister4(); }
void CpuWriteControlRegister4(size_t value) { asm_CpuWriteControlRegister4(value); }
#endif

// The host may have no XSAVE, so these two are only noted.
void load_fpu_extended(uintptr_t* area) { __AddEvent('L', area); }
void save_fpu_extended(uintptr_t* area) { __AddEvent('S', area); }

// boot.s calls this. The test never runs that part.
void asm_InitializeMachine(void) { abort(); }

// ---- The rest of the kernel ----

SystemMachine_t* GetMachine(void) { return &g_machine; }
void GdtInitialize(void) { }
void IdtInitialize(void) { }
void PicInitialize(void) { }
void OutputInitialize(void) { }
oserr_t SmBiosInitialize(void) { return OS_EOK; }
void _rdmsr(size_t reg, uint64_t* value) { (void)reg; *value = 0; }
void _wrmsr(size_t reg, uint64_t* value) { (void)reg; (void)value; }
PlatformThreadBlock_t* ThreadPlatformBlock(Thread_t* thread) { return &((struct ModelThread*)thread)->Block; }
unsigned int ThreadFlags(Thread_t* thread) { return ((struct ModelThread*)thread)->Flags; }

// ArchThreadEnter calls these for the memory space and the kernel stack.
MemorySpace_t* ThreadMemorySpace(Thread_t* thread) { static MemorySpace_t space; (void)thread; return &space; }
void MemorySpaceSwitch(MemorySpace_t* memorySpace) { (void)memorySpace; }
Context_t* ThreadContext(Thread_t* thread, int context) { (void)thread; (void)context; return NULL; }
void TssUpdateIo(PlatformCpuCoreBlock_t* block, uint8_t* ioMap) { (void)block; (void)ioMap; }
void TssUpdateThreadStack(PlatformCpuCoreBlock_t* block, uintptr_t stack) { (void)block; (void)stack; }
PlatformCpuCoreBlock_t* CpuCorePlatformBlock(SystemCpuCore_t* core) { (void)core; return NULL; }

// Switches like ThreadingAdvance. The registers are in use while it runs, so it gets the
// two threads from here.
static Thread_t* g_switchFrom;
static Thread_t* g_switchTo;

__attribute__((used, noinline)) void
SwitchThreads(void)
{
    if (g_switchFrom != NULL) {
        ArchThreadLeave(g_switchFrom);
    }
    if (g_switchTo != NULL) {
        ArchThreadEnter(NULL, g_switchTo);
    }
}

#pragma clang attribute pop

// The idle thread sets up its core when it is created.
oserr_t ApicIsInitialized(void) { return OS_ENOTSUPPORTED; }
SystemCpuCore_t* GetProcessorCore(uuid_t coreId) { (void)coreId; return NULL; }
oserr_t TssInitialize(PlatformCpuCoreBlock_t* block) { (void)block; return OS_EOK; }

// The exception code calls these.
uintptr_t __getcr2(void) { return 0; }
SystemCpuCore_t* CpuCoreCurrent(void) { return NULL; }
Thread_t* CpuCoreCurrentThread(SystemCpuCore_t* core) { (void)core; return (Thread_t*)&g_threads[THREAD_A]; }
void LogEnterPanicMode(void) { g_hardFaults++; }
oserr_t ArchThreadContextDump(Context_t* context) { (void)context; return OS_EOK; }

void
SignalExecuteLocalThreadTrap(
    Context_t*   context,
    int          signal,
    unsigned int flags,
    void*        argument0,
    void*        argument1)
{
    (void)context;
    CHECK(flags == 0 && argument0 == NULL && argument1 == NULL && g_signal == 0);
    g_signal = signal;
}

// The linker needs these for functions of the kernel files that the test never runs.
uuid_t ApicGetLocalId(void) { abort(); }
oserr_t ApicSendInterrupt(InterruptTarget_t type, uuid_t specific, uint32_t vector)
{ (void)type; (void)specific; (void)vector; abort(); }
oserr_t DebugSingleStep(Context_t* context) { (void)context; abort(); }
oserr_t DebugBreakpoint(Context_t* context) { (void)context; abort(); }
enum OSPageFaultCode DebugPageFault(Context_t* context, uintptr_t address)
{ (void)context; (void)address; abort(); }
MemorySpace_t* GetCurrentMemorySpace(void) { abort(); }
size_t GetMemorySpacePageSize(void) { abort(); }
oserr_t GetMemorySpaceMapping(MemorySpace_t* memorySpace, vaddr_t address, int pages, uintptr_t* physical)
{ (void)memorySpace; (void)address; (void)pages; (void)physical; abort(); }
oserr_t GetMemorySpaceAttributes(MemorySpace_t* memorySpace, vaddr_t address, size_t length, unsigned int* attributes)
{ (void)memorySpace; (void)address; (void)length; (void)attributes; abort(); }
bool TssUpdateOnFault(Context_t* context, PlatformCpuCoreBlock_t* block, const uint8_t* ioMap)
{ (void)context; (void)block; (void)ioMap; abort(); }
const char* ThreadName(Thread_t* thread) { (void)thread; abort(); }
irqstate_t InterruptDisable(void) { abort(); }
int InterruptGetActiveStatus(void) { abort(); }
int ThreadIsCurrentIdle(uuid_t coreId) { (void)coreId; abort(); }
void _yield(void) { abort(); }
void __hlt(void) { abort(); }
void __sti_hlt(void) { abort(); }
void memory_invalidate_addr(uintptr_t address) { (void)address; abort(); }
void memory_reload_cr3(void) { abort(); }

void*
kmalloc(
    size_t size)
{
    g_blockSize = size;
    if (g_heapEmpty) {
        return NULL;
    }
    for (int i = 0; i < BLOCK_COUNT; i++) {
        if (!g_blockUsed[i]) {
            // The heap does not clear memory.
            memset(g_blocks[i], 0xCC, sizeof(g_blocks[i]));
            g_blockUsed[i] = 1;
            return &g_blocks[i][g_blockOffset];
        }
    }
    FAIL("the heap has no block left (%s)", g_case);
}

void
kfree(
    void* object)
{
    for (int i = 0; i < BLOCK_COUNT; i++) {
        if (g_blockUsed[i] && object == &g_blocks[i][g_blockOffset]) {
            g_blockUsed[i] = 0;
            return;
        }
    }
    FAIL("%p was not allocated (%s)", object, g_case);
}

// Panics do not return in the kernel. Here the exception code goes on, and the caller
// of ExceptionEntry checks that nothing else happened.
void
DebugPanic(
    int         scope,
    Context_t*  context,
    const char* message,
    ...)
{
    va_list arguments;

    CHECK(scope == FATAL_SCOPE_KERNEL && context != NULL && g_logCount < 4);
    va_start(arguments, message);
    vsnprintf(g_log[g_logCount], sizeof(g_log[0]), message, arguments);
    va_end(arguments);
    g_logLevels[g_logCount++] = OSSYSLOGLEVEL_ERROR;
    g_panics++;
}

void
LogAppendMessage(
    enum OSSysLogLevel level,
    const char*        format,
    ...)
{
    va_list arguments;

    CHECK(g_logCount < 4);
    va_start(arguments, format);
    vsnprintf(g_log[g_logCount], sizeof(g_log[0]), format, arguments);
    va_end(arguments);
    g_logLevels[g_logCount++] = level;
}

// ---- The checks ----

struct Firmware {
    const char* Name;
    uint32_t    Cr4;     // The bits differ, so a fixed value is wrong in one case
    uint32_t    Groups;  // XCR0, cut to what the CPU has
};

static const struct Firmware g_firmware[] = {
    { "OSXSAVE clear", CR4_PSE | CR4_PAE, XCR0_X87 },
    { "OSXSAVE set", CR4_PSE | CR4_PAE | CR4_MCE | CR4_OSXSAVE, XCR0_X87 },
    { "OSXSAVE set with foreign groups", CR4_PAE | CR4_MCE | CR4_OSXSAVE, 0xFFFFFFFF },
};

static void
__ResetCore(
    const struct CpuKind*  kind,
    const struct Firmware* firmware,
    enum OsxsaveAnswer     answer)
{
    memset(&g_cpu, 0, sizeof(g_cpu));
    g_cpu.Kind   = kind;
    g_cpu.Answer = answer;
    g_cpu.Cr0    = 0x80000011;
    g_cpu.Cr4    = firmware->Cr4;
    g_cpu.Xcr0   = XCR0_X87 | (firmware->Groups & kind->Groups);
}

// Checks each write, and that nothing but the wanted bits changed in the end.
static void
__CheckWrites(
    uint64_t startCr4,
    uint64_t startXcr0)
{
    int osxsaveCleared = 0;

    for (int i = 0; i < g_cpu.WriteCount; i++) {
        const struct Write* write = &g_cpu.Writes[i];
        uint64_t            changed = write->Before ^ write->After;

        CHECK(write->Register != MODEL_XCR0);
        if (write->Register == MODEL_CR4) {
            CHECK(!(write->After & CR4_SMXE));
            if (changed & CR4_OSXSAVE) {
                CHECK(changed == CR4_OSXSAVE);
                CHECK(!(write->After & CR4_OSXSAVE));
                osxsaveCleared++;
            }
        }
    }
    CHECK(osxsaveCleared == ((startCr4 & CR4_OSXSAVE) ? 1 : 0));
    CHECK(g_cpu.Cr4 == ((startCr4 | CR4_PGE | CR4_OSFXSR | CR4_OSXMMEXCPT) & ~(uint64_t)CR4_OSXSAVE));
    CHECK(g_cpu.Xcr0 == startXcr0);
}

static void
__CheckRecord(void)
{
    const X86ExtendedState_t* state = &g_machine.Processor.PlatformData.ExtendedState;

    CHECK(state->Method == X86_STATE_SAVE_FXSAVE);
    CHECK(state->Groups == (X86_STATE_GROUP_X87 | X86_STATE_GROUP_SSE));
    CHECK(state->Groups == (XCR0_X87 | XCR0_SSE));
    CHECK(state->AreaSize == FXSAVE_SIZE);
}

static void
__BootCore(
    const struct CpuKind*  kind,
    const struct Firmware* firmware,
    enum OsxsaveAnswer     answer)
{
    static SystemCpuCore_t core;

    __ResetCore(kind, firmware, answer);
    memset(&g_machine, 0, sizeof(g_machine));
    // A record that nobody writes must not pass for a decision.
    memset(&g_machine.Processor.PlatformData.ExtendedState, 0xFF, sizeof(X86ExtendedState_t));
    g_logCount = 0;
    ArchPlatformInitialize(&g_machine.Processor, &core);
}

static void
__TestSetup(
    const struct CpuKind*  kind,
    const struct Firmware* firmware)
{
    static const uint32_t leaves[] = { 0, 1, 0x80000000 };
    struct Write          bootWrites[32];
    int                   bootWriteCount;
    uint64_t              startCr4, startXcr0;
    char                  name[128];

    snprintf(name, sizeof(name), "%s, %s", kind->Name, firmware->Name);
    g_case = name;

    __ResetCore(kind, firmware, OSXSAVE_AS_IN_CR4);
    startCr4  = g_cpu.Cr4;
    startXcr0 = g_cpu.Xcr0;

    // The boot core decides, logs one line and sets itself up.
    __BootCore(kind, firmware, OSXSAVE_AS_IN_CR4);
    __CheckWrites(startCr4, startXcr0);
    __CheckRecord();
    CHECK(g_logCount == 1);
    CHECK(g_logLevels[0] == OSSYSLOGLEVEL_DEBUG);
    CHECK(strcmp(g_log[0], "X86ExtendedStateInitialize: saving with FXSAVE, groups x87 and SSE (0x3), "
                           "512 bytes") == 0);
    CHECK(g_cpu.LeafCount == 3 && memcmp(g_cpu.Leaves, leaves, sizeof(leaves)) == 0);
    memcpy(bootWrites, g_cpu.Writes, sizeof(bootWrites));
    bootWriteCount = g_cpu.WriteCount;

    // Another core does the same writes. It asks CPUID nothing and logs no line.
    __ResetCore(kind, firmware, OSXSAVE_AS_IN_CR4);
    CpuInitializeFeatures();
    CHECK(g_cpu.WriteCount == bootWriteCount);
    CHECK(memcmp(g_cpu.Writes, bootWrites, sizeof(bootWrites)) == 0);
    CHECK(g_cpu.LeafCount == 0);
    CHECK(g_logCount == 1);
    __CheckRecord();
}

// The answer of CPUID about OSXSAVE changes nothing.
static void
__TestOsxsaveAnswer(
    const struct CpuKind*  kind,
    const struct Firmware* firmware)
{
    struct Write writes[32];
    int          writeCount;

    g_case = "CPUID lies about OSXSAVE";
    __BootCore(kind, firmware, OSXSAVE_AS_IN_CR4);
    memcpy(writes, g_cpu.Writes, sizeof(writes));
    writeCount = g_cpu.WriteCount;
    for (enum OsxsaveAnswer answer = OSXSAVE_ALWAYS; answer <= OSXSAVE_NEVER; answer++) {
        __BootCore(kind, firmware, answer);
        CHECK(g_cpu.WriteCount == writeCount);
        CHECK(memcmp(g_cpu.Writes, writes, sizeof(writes)) == 0);
        __CheckRecord();
    }
}

static void
__CheckArea(
    const uint8_t* area,
    size_t         length)
{
    static const uint8_t control[] = { X87_CONTROL & 0xFF, X87_CONTROL >> 8 };
    static const uint8_t mxcsr[] = { MXCSR & 0xFF, MXCSR >> 8, 0, 0 };

    for (size_t i = 0; i < length; i++) {
        uint8_t expected = 0;

        if (i >= OFFSET_CONTROL && i < OFFSET_CONTROL + sizeof(control)) {
            expected = control[i - OFFSET_CONTROL];
        } else if (i >= OFFSET_MXCSR && i < OFFSET_MXCSR + sizeof(mxcsr)) {
            expected = mxcsr[i - OFFSET_MXCSR];
        }
        if (area[i] != expected) {
            FAIL("byte %zu of a new area is 0x%x, not 0x%x (%s)", i, area[i], expected, g_case);
        }
    }
}

static int
__CountBlocks(void)
{
    int count = 0;

    for (int i = 0; i < BLOCK_COUNT; i++) {
        count += g_blockUsed[i];
    }
    return count;
}

// Creates the thread with these flags. The test has no thread storage of the kernel, so
// the first switch to the thread must not set it up.
static Thread_t*
__CreateThread(
    int          index,
    unsigned int flags)
{
    Thread_t* thread = (Thread_t*)&g_threads[index];

    memset(&g_threads[index], 0, sizeof(g_threads[index]));
    g_threads[index].Flags = flags;
    CHECK(ArchThreadInitialize(thread) == OS_EOK);
    CHECK(g_threads[index].Block.MathBuffer != NULL);
    g_threads[index].Block.Flags = 0;
    return thread;
}

static void
__DestroyThread(
    int index)
{
    CHECK(ArchThreadDestroy((Thread_t*)&g_threads[index]) == OS_EOK);
    memset(&g_threads[index], 0, sizeof(g_threads[index]));
}

static void
__TestArea(void)
{
    static const uint32_t sizes[] = { FXSAVE_SIZE, 832 };
    X86ExtendedState_t*   state = &g_machine.Processor.PlatformData.ExtendedState;
    struct ModelThread*   thread = &g_threads[THREAD_A];
    uint8_t*              area;

    // The record gives the size. 832 is the one with AVX.
    g_case = "new area";
    for (int i = 0; i < 2; i++) {
        state->AreaSize = sizes[i];
        g_logCount = 0;
        __CreateThread(THREAD_A, THREADING_USERMODE);
        area = thread->Block.MathBuffer;
        CHECK(g_blockSize == sizes[i]);
        __CheckArea(area, sizes[i]);
        CHECK(area[sizes[i]] == 0xCC);
        CHECK(g_logCount == 0);
        __DestroyThread(THREAD_A);
        CHECK(__CountBlocks() == 0);
    }
    state->AreaSize = FXSAVE_SIZE;

    // Each address that is not aligned to 64 bytes must be refused, and the block must
    // go back to the heap.
    g_case = "area that is not aligned";
    for (g_blockOffset = 8; g_blockOffset < 4 * AREA_ALIGNMENT; g_blockOffset += 8) {
        if (g_blockOffset % AREA_ALIGNMENT == 0) {
            continue;
        }
        memset(thread, 0, sizeof(*thread));
        g_logCount = 0;
        CHECK(ArchThreadInitialize((Thread_t*)thread) != OS_EOK);
        CHECK(thread->Block.MathBuffer == NULL && __CountBlocks() == 0);
        CHECK(g_logCount >= 1 && g_logLevels[0] == OSSYSLOGLEVEL_ERROR);
        CHECK(strstr(g_log[0], "is not aligned to 64 bytes") != NULL);
    }
    g_blockOffset = 0;

    g_case = "no memory for the area";
    memset(thread, 0, sizeof(*thread));
    g_heapEmpty = 1;
    g_logCount = 0;
    CHECK(ArchThreadInitialize((Thread_t*)thread) == OS_EOOM);
    CHECK(thread->Block.MathBuffer == NULL);
    CHECK(g_logCount >= 1 && g_logLevels[0] == OSSYSLOGLEVEL_ERROR);
    g_heapEmpty = 0;

    // The thread is destroyed all the same, as its creation failed.
    CHECK(ArchThreadDestroy((Thread_t*)thread) == OS_EOK);
    g_logCount = 0;
}

static void
__Switch(
    Thread_t* from,
    Thread_t* to)
{
    g_events[0] = 0;
    g_switchFrom = from;
    g_switchTo = to;
    SwitchThreads();
}

#define CHECK_SWITCH(from, to, events) do { \
    __Switch(from, to); \
    CHECK(g_cpu.WriteCount == 0); \
    if (strcmp(g_events, events) != 0) { FAIL("a switch did \"%s\", not \"%s\" (%s)", g_events, events, g_case); } \
} while (0)

// Which thread is saved and loaded at a switch, with the method of the record. What
// CPUID says must not matter. No switch may touch a control register.
static void
__TestSwitch(
    enum X86StateSaveMethod method,
    uint32_t                ecxFeatures)
{
    // Every kind of thread without user code, and a user thread in each stage of its start.
    static const unsigned int kernelFlags[] = {
        THREADING_KERNELMODE, THREADING_KERNELMODE | THREADING_INHERIT,
        THREADING_FORKED, THREADING_FORKED | THREADING_INHERIT, THREADING_KERNELMODE | THREADING_IDLE
    };
    static const unsigned int userFlags[] = {
        THREADING_USERMODE, THREADING_USERMODE | THREADING_INHERIT, THREADING_USERMODE | THREADING_KERNELENTRY,
        THREADING_USERMODE | THREADING_TRANSITION_USERMODE
    };
    int       extended = method == X86_STATE_SAVE_XSAVE;
    Thread_t* a;
    Thread_t* b;
    Thread_t* kernel;

    g_case = extended ? "switch with XSAVE" : "switch with FXSAVE";
    g_machine.Processor.PlatformData.ExtendedState.Method = method;
    g_machine.Processor.PlatformData.EcxFeatures = ecxFeatures;
    g_cpu.WriteCount = 0;

    for (size_t i = 0; i < sizeof(userFlags) / sizeof(userFlags[0]); i++) {
        a = __CreateThread(THREAD_A, userFlags[i]);
        b = __CreateThread(THREAD_B, THREADING_USERMODE);
        CHECK_SWITCH(NULL, a, extended ? "LA" : "lA");
        CHECK_SWITCH(a, b, extended ? "SA LB" : "sA lB");
        CHECK_SWITCH(b, a, extended ? "SB LA" : "sB lA");
        // The scheduler can choose the same thread again. It is saved and not entered.
        CHECK_SWITCH(a, NULL, extended ? "SA" : "sA");

        for (size_t j = 0; j < sizeof(kernelFlags) / sizeof(kernelFlags[0]); j++) {
            kernel = __CreateThread(THREAD_KERNEL, kernelFlags[j]);
            CHECK_SWITCH(a, kernel, extended ? "SA" : "sA");
            CHECK_SWITCH(kernel, kernel, "");
            CHECK_SWITCH(kernel, b, extended ? "LB" : "lB");
            __DestroyThread(THREAD_KERNEL);
        }
        __DestroyThread(THREAD_A);
        __DestroyThread(THREAD_B);
    }
    CHECK(g_cpu.WriteCount == 0);
    CHECK(__CountBlocks() == 0);
}

// Loads all registers from g_first, switches the threads, and saves all registers to
// g_second. It is one block of assembly, so that nothing else uses the registers.
static void
__SwitchWithRegisters(
    Thread_t* from,
    Thread_t* to)
{
    static const uint32_t normalMxcsr = MXCSR;

    g_events[0] = 0;
    g_switchFrom = from;
    g_switchTo = to;
    __asm__ __volatile__(
        "fxrstor %[first]\n"
        "call SwitchThreads\n"
        "fxsave %[second]\n"
        "fninit\n"
        "ldmxcsr %[normalMxcsr]\n"
        : [second] "=m" (g_second)
        : [first] "m" (g_first), [normalMxcsr] "m" (normalMxcsr)
#if defined(__i386__)
        : "eax", "ecx", "edx",
#else
        : "rax", "rcx", "rdx", "rsi", "rdi", "r8", "r9", "r10", "r11",
          "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15",
#endif
          "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "memory", "cc");
}

// Writes values for all registers that differ for each seed.
static void
__FillRegisters(
    uint8_t* area,
    int      seed)
{
    static const uint16_t controls[] = { 0x027F, 0x067F, 0x0B7F };
    static const uint32_t mxcsrs[] = { 0x3F80, 0x5F80, 0x7F80 };

    memset(area, 0, FXSAVE_SIZE);
    memcpy(area + OFFSET_CONTROL, &controls[seed % 3], sizeof(controls[0]));
    memcpy(area + OFFSET_MXCSR, &mxcsrs[seed % 3], sizeof(mxcsrs[0]));
    area[4] = 0xFF; // all eight x87 registers hold a value
    for (int i = 0; i < 8; i++) {
        for (int j = 0; j < 10; j++) {
            area[OFFSET_ST + i * 16 + j] = (uint8_t)(seed * 31 + i * 10 + j + 1);
        }
        area[OFFSET_ST + i * 16 + 7] |= 0x80;
        area[OFFSET_ST + i * 16 + 9] = 0x40;
    }
    for (int i = 0; i < XMM_COUNT * 16; i++) {
        area[OFFSET_XMM + i] = (uint8_t)(seed * 57 + i * 7 + 1);
    }
}

static void __CompareAreas(const uint8_t* loaded, const uint8_t* saved);

// Real registers through real switches. Thread A, B and a kernel thread share one core.
// Each program changes its registers while it runs, and must find them again.
static void
__TestThreads(void)
{
    static uint8_t firstState[FXSAVE_SIZE];
    static uint8_t valuesA[FXSAVE_SIZE], valuesB[FXSAVE_SIZE];
    Thread_t*      a;
    Thread_t*      b;
    Thread_t*      kernel;
    Thread_t*      idle;

    g_machine.Processor.PlatformData.ExtendedState.Method = X86_STATE_SAVE_FXSAVE;
    a = __CreateThread(THREAD_A, THREADING_USERMODE);
    b = __CreateThread(THREAD_B, THREADING_USERMODE | THREADING_INHERIT);
    kernel = __CreateThread(THREAD_KERNEL, THREADING_KERNELMODE);
    idle = __CreateThread(THREAD_IDLE, THREADING_KERNELMODE | THREADING_IDLE);
    memcpy(firstState, g_threads[THREAD_A].Block.MathBuffer, sizeof(firstState));
    __CheckArea(firstState, sizeof(firstState));
    __FillRegisters(valuesA, 1);
    __FillRegisters(valuesB, 2);

    g_case = "the first run of a thread";
    __FillRegisters(g_first, 3);
    __SwitchWithRegisters(idle, a);
    __CompareAreas(firstState, g_second);

    g_case = "the first run of a second thread";
    memcpy(g_first, valuesA, sizeof(g_first));
    __SwitchWithRegisters(a, b);
    __CompareAreas(valuesA, g_threads[THREAD_A].Block.MathBuffer);
    __CompareAreas(firstState, g_second);

    // The kernel thread leaves the registers of the thread before it in the core.
    g_case = "a thread without user code after a thread with it";
    memcpy(g_first, valuesB, sizeof(g_first));
    __SwitchWithRegisters(b, kernel);
    __CompareAreas(valuesB, g_threads[THREAD_B].Block.MathBuffer);
    __CompareAreas(valuesB, g_second);

    // Whatever is in the registers then belongs to nobody.
    g_case = "a thread that comes back after threads without user code";
    __FillRegisters(g_first, 3);
    __SwitchWithRegisters(kernel, idle);
    __SwitchWithRegisters(idle, a);
    __CompareAreas(valuesA, g_second);
    __CompareAreas(valuesB, g_threads[THREAD_B].Block.MathBuffer);

    g_case = "a thread that comes back after another thread";
    __FillRegisters(valuesA, 4);
    memcpy(g_first, valuesA, sizeof(g_first));
    __SwitchWithRegisters(a, b);
    __CompareAreas(valuesB, g_second);
    memcpy(g_first, valuesB, sizeof(g_first));
    __SwitchWithRegisters(b, a);
    __CompareAreas(valuesA, g_second);

    for (int i = 0; i < THREAD_COUNT; i++) {
        __DestroyThread(i);
    }
    CHECK(__CountBlocks() == 0);
}

// The exception "device not available" loads nothing any more.
static void
__TestDeviceNotAvailable(void)
{
    static Context_t context;

    memset(&context, 0, sizeof(context));
    context.Irq = 7;
    g_machine.BootInformation.Kernel.Base = MEMORY_LOCATION_KERNEL;
    g_machine.BootInformation.Kernel.Length = 0x80000;
    __CreateThread(THREAD_A, THREADING_USERMODE);
    g_cpu.WriteCount = 0;

    g_case = "device not available in user code";
    CONTEXT_IP(&context) = MEMORY_LOCATION_RING3_CODE + 0x1000;
    g_events[0] = 0;
    g_logCount = g_signal = g_panics = g_hardFaults = 0;
    ExceptionEntry(&context);
    CHECK(g_signal == SIGFPE && g_panics == 0 && g_hardFaults == 0 && g_events[0] == 0);

    g_case = "device not available in kernel code";
    CONTEXT_IP(&context) = MEMORY_LOCATION_KERNEL + 0x1000;
    g_logCount = g_signal = g_panics = g_hardFaults = 0;
    ExceptionEntry(&context);
    CHECK(g_signal == 0 && g_panics == 1 && g_events[0] == 0);
    CHECK(strstr(g_log[0], "Device not available") != NULL && strstr(g_log[0], "CR0.TS") != NULL);
    CHECK(g_cpu.WriteCount == 0);
    g_logCount = 0;
    __DestroyThread(THREAD_A);
}

// Fills the registers with other values, loads the area with the kernel's routine,
// reads the control values and saves into g_second. It is one block of assembly, so
// that the compiler uses no such register in between.
static void
__LoadAndSave(
    const uint8_t* area,
    uint16_t*      controlOut,
    uint32_t*      mxcsrOut)
{
    static const uint32_t dirtyMxcsr = 0x5F80, normalMxcsr = MXCSR;
    static const uint16_t dirtyControl = 0x27F;

    // The registers of the arguments are chosen here, because the calls use some.
    __asm__ __volatile__(
        "ldmxcsr %[dirtyMxcsr]\n"
        "fldcw %[dirtyControl]\n"
        "fld1\n"
        "pcmpeqd %%xmm0, %%xmm0\n"
        "pcmpeqd %%xmm5, %%xmm5\n"
        "pcmpeqd %%xmm7, %%xmm7\n"
#if defined(__i386__)
        "pushl %[area]\n"
        "call asm_load_fpu\n"
        "addl $4, %%esp\n"
#else
        "pcmpeqd %%xmm8, %%xmm8\n"
        "pcmpeqd %%xmm15, %%xmm15\n"
        "movq %[area], %%rcx\n"
        "call asm_load_fpu\n"
#endif
        "fnstcw (%[control])\n"
        "stmxcsr (%[mxcsr])\n"
#if defined(__i386__)
        "pushl %[second]\n"
        "call asm_save_fpu\n"
        "addl $4, %%esp\n"
#else
        "movq %[second], %%rcx\n"
        "call asm_save_fpu\n"
#endif
        "fninit\n"
        "ldmxcsr %[normalMxcsr]\n"
        :
        : [dirtyMxcsr] "m" (dirtyMxcsr), [dirtyControl] "m" (dirtyControl), [normalMxcsr] "m" (normalMxcsr),
#if defined(__i386__)
          // EAX is used by the routines, and every operand register must survive them.
          [area] "m" (area), [second] "m" (*&(uint8_t*){ g_second }),
          [control] "S" (controlOut), [mxcsr] "D" (mxcsrOut)
        : "eax", "ecx", "edx",
#else
          [area] "r" (area), [second] "r" (g_second), [control] "r" (controlOut), [mxcsr] "r" (mxcsrOut)
        : "rax", "rcx", "rdx", "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15",
#endif
          "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "memory", "cc");
}

// Compares two areas. The x87 instruction pointers (bytes 6 to 23) and the mask of
// the valid MXCSR bits (28 to 31) are written by the CPU as it likes, and the bytes
// after the XMM registers are not written.
static void
__CompareAreas(
    const uint8_t* loaded,
    const uint8_t* saved)
{
    for (size_t i = 0; i < OFFSET_XMM + XMM_COUNT * 16; i++) {
        if ((i >= 6 && i < OFFSET_MXCSR) || (i >= OFFSET_MXCSR + 4 && i < OFFSET_ST)) {
            continue;
        }
        if (loaded[i] != saved[i]) {
            FAIL("byte %zu is 0x%x after a load and a save, not 0x%x (%s)", i, saved[i], loaded[i], g_case);
        }
    }
}

static void
__TestRegisters(void)
{
    static const uint16_t control = 0x27F;
    static const uint32_t mxcsr = 0x3F80;
    uint16_t              controlLoaded = 0;
    uint32_t              mxcsrLoaded = 0;

    g_case = "registers after the load of a new area";
    __CreateThread(THREAD_A, THREADING_USERMODE);
    memcpy(g_first, g_threads[THREAD_A].Block.MathBuffer, sizeof(g_first));
    __DestroyThread(THREAD_A);
    memset(g_second, 0xEE, sizeof(g_second));
    __LoadAndSave(g_first, &controlLoaded, &mxcsrLoaded);
    CHECK(controlLoaded == X87_CONTROL);
    CHECK(mxcsrLoaded == MXCSR);
    __CompareAreas(g_first, g_second);

    g_case = "registers of a thread";
    memcpy(g_first + OFFSET_CONTROL, &control, sizeof(control));
    memcpy(g_first + OFFSET_MXCSR, &mxcsr, sizeof(mxcsr));
    for (int i = 0; i < XMM_COUNT * 16; i++) {
        g_first[OFFSET_XMM + i] = (uint8_t)(i * 7 + 1);
    }
    memset(g_second, 0xEE, sizeof(g_second));
    __LoadAndSave(g_first, &controlLoaded, &mxcsrLoaded);
    CHECK(controlLoaded == control);
    CHECK(mxcsrLoaded == mxcsr);
    __CompareAreas(g_first, g_second);
}

int
main(void)
{
    ModelInstallTraps();
    for (size_t kind = 0; kind < KIND_COUNT; kind++) {
        // Firmware cannot set OSXSAVE on a CPU without XSAVE.
        size_t states = (g_kinds[kind].Ecx & CPUID_FEAT_ECX_XSAVE) ? 3 : 1;

        for (size_t i = 0; i < states; i++) {
            __TestSetup(&g_kinds[kind], &g_firmware[i]);
        }
    }
    for (size_t kind = 1; kind < KIND_COUNT; kind++) {
        __TestOsxsaveAnswer(&g_kinds[kind], &g_firmware[0]);
        __TestOsxsaveAnswer(&g_kinds[kind], &g_firmware[1]);
    }
    __TestArea();
    __TestSwitch(X86_STATE_SAVE_FXSAVE, CPUID_FEAT_ECX_XSAVE | CPUID_FEAT_ECX_OSXSAVE | CPUID_FEAT_ECX_AVX);
    __TestSwitch(X86_STATE_SAVE_FXSAVE, 0);
    __TestSwitch(X86_STATE_SAVE_XSAVE, CPUID_FEAT_ECX_XSAVE | CPUID_FEAT_ECX_OSXSAVE | CPUID_FEAT_ECX_AVX);
    __TestSwitch(X86_STATE_SAVE_XSAVE, 0);
    __TestRegisters();
    __TestThreads();
    __TestDeviceNotAvailable();
    printf("%d bits: record, control registers, boot log line, second core, new area, switch, registers, "
           "threads and #NM passed\n",
           (int)(sizeof(void*) * 8));
    return 0;
}
