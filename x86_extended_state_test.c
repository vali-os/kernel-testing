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
// refuses what a real CPU refuses. FXSAVE, FXRSTOR, XSAVE and XRSTOR run on the CPU of the
// host. A host without XSAVE or without AVX leaves the parts out that need it, and says so.
//
// x86_extended_state_test.py builds and runs this file.
#include <arch/types.h>
#include <arch/platform.h>
#include <arch/cpu.h>
#include <arch/interrupts.h>
#include <arch/thread.h>
#include <x86/apic.h>
#include <x86/cpu.h>
#include <x86/usercopy.h>
#include <x86/memory.h>
#include <component/cpu.h>
#include <heap.h>
#include <log.h>
#include <machine.h>
#include <memoryspace.h>
#include <debug.h>
#include <threading.h>
#include <x86/gdt.h>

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
#define CR0_MP          (1u << 1)
#define CR0_EM          (1u << 2)
#define CR0_TS          (1u << 3)
#define CR0_NE          (1u << 5)
#define CR0_WP          (1u << 16)
#define CR4_PSE         (1u << 4)
#define CR4_PAE         (1u << 5)
#define CR4_MCE         (1u << 6)
#define CR4_PGE         (1u << 7)
#define CR4_OSFXSR      (1u << 9)
#define CR4_OSXMMEXCPT  (1u << 10)
#define CR4_SMXE        (1u << 14)
#define CR4_OSXSAVE     (1u << 18)
#define CR4_SMEP        (1u << 20)
#define CR4_SMAP        (1u << 21)
#define CR4_PKE         (1u << 22)
#define EBX7_SMEP       (1u << 7)  // CPUID leaf 7, subleaf 0
#define EBX7_SMAP       (1u << 20)

#define XCR0_X87        0x1u
#define XCR0_SSE        0x2u
#define XCR0_AVX        0x4u
#define XCR0_AVX512     0xE0u
#define XCR0_AMX        0x60000u

#define FXSAVE_SIZE     512
#define HEADER_SIZE     64
#define SSE_SIZE        576 // an XSAVE area for x87 and SSE
#define AVX_SIZE        832 // an XSAVE area for x87, SSE and AVX
#define AREA_ALIGNMENT  64
#define OFFSET_CONTROL  0
#define OFFSET_STATUS   2
#define OFFSET_POINTERS 8  // the addresses of the last x87 instruction and its operand
#define OFFSET_MXCSR    24
#define OFFSET_ST       32
#define OFFSET_XMM      160
#define OFFSET_HEADER   512 // bytes 0 to 7 name the groups that the area holds
#define OFFSET_YMM      576 // the upper halves of the YMM registers
#define X87_CONTROL     0x37F
#define MXCSR           0x1F80

#if defined(__i386__)
#define XMM_COUNT 8
#define KERNEL_CALL
#else
#define XMM_COUNT 16
#define KERNEL_CALL __attribute__((ms_abi))
#endif

#define ECX_XSAVE       CPUID_FEAT_ECX_XSAVE
#define ECX_AVX         (CPUID_FEAT_ECX_XSAVE | CPUID_FEAT_ECX_AVX)
#define GROUPS_SSE      (XCR0_X87 | XCR0_SSE)
#define GROUPS_AVX      (XCR0_X87 | XCR0_SSE | XCR0_AVX)

struct CpuKind {
    const char* Name;
    uint32_t    Ecx;    // CPUID leaf 1, without the OSXSAVE bit
    uint32_t    Groups; // leaf 0xD: the bits that XCR0 accepts
    uint32_t    Wanted; // the groups that the kernel must turn on, or 0 when it must use FXSAVE
    uint32_t    Size;   // leaf 0xD: a wrong size of the area, or 0 for the right one
    uint32_t    MaxLeaf;
};

// Only one kind has SMX. A write of CR4 bit 14 faults on the others. The kind without XSAVE
// still answers leaf 0xD, so that the kernel must look at the XSAVE bit.
static const struct CpuKind g_kinds[] = {
    { "no XSAVE", 0, GROUPS_AVX, 0, 0, 0xD },
    { "XSAVE without AVX", ECX_XSAVE, GROUPS_SSE, GROUPS_SSE, 0, 0xD },
    { "AVX", ECX_AVX, GROUPS_AVX, GROUPS_AVX, 0, 0xD },
    { "AVX-512 and AMX", ECX_AVX, GROUPS_AVX | XCR0_AVX512 | XCR0_AMX, GROUPS_AVX, 0, 0x20 },
    { "AVX and SMX", ECX_AVX | CPUID_FEAT_ECX_SMX, GROUPS_AVX, GROUPS_AVX, 0, 0xD },
    { "AVX that leaf 0xD does not list", ECX_AVX, GROUPS_SSE, GROUPS_SSE, 0, 0xD },
    { "AVX that only leaf 0xD lists", ECX_XSAVE, GROUPS_AVX, GROUPS_SSE, 0, 0xD },
    { "XSAVE without the SSE group", ECX_XSAVE, XCR0_X87, 0, 0, 0xD },
    { "XSAVE without leaf 0xD", ECX_AVX, GROUPS_AVX, 0, 0, 0x4 },
    { "a highest leaf of 0xC", ECX_AVX, GROUPS_AVX, 0, 0, 0xC },
    { "a highest leaf of 0xD", ECX_AVX, GROUPS_AVX, GROUPS_AVX, 0, 0xD },
    { "an area of 4096 bytes", ECX_AVX, GROUPS_AVX, GROUPS_AVX, 4096, 0xD },
    { "an area of 4097 bytes", ECX_AVX, GROUPS_AVX, 0, 4097, 0xD },
    { "an area too small for AVX", ECX_AVX, GROUPS_AVX, 0, AVX_SIZE - 1, 0xD },
    { "an area too small for the header", ECX_XSAVE, GROUPS_SSE, 0, SSE_SIZE - 1, 0xD },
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

// Who made the CPU (leaf 0), and its family, model and stepping (EAX of leaf 1).
static const char* g_vendor = "GenuineIntel";
static uint32_t    g_signature;

// EBX of leaf 7, subleaf 0. The CPU has the feature also when its highest leaf is too low to
// tell, as firmware can limit that.
static uint32_t    g_leaf7;
static int         g_hasKeys; // whether the CPU has protection keys

// The entry of the exceptions. It has no header.
extern void ExceptionEntry(Context_t* context);

// The threads of the test. A Thread_t pointer is the address of a member.
struct ModelThread {
    ArchThreadBlock_t Block;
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

static uint8_t g_first[AVX_SIZE] __attribute__((aligned(64)));
static uint8_t g_second[AVX_SIZE] __attribute__((aligned(64)));

// Loaded before the registers of a check, and after it.
static uint8_t g_dirty[AVX_SIZE] __attribute__((aligned(64)));
static uint8_t g_clean[AVX_SIZE] __attribute__((aligned(64)));

// The groups of XCR0 on the host, cut to the ones the kernel uses. 0 without XSAVE.
static uint32_t g_hostGroups;

// Whether the XSAVE routines run on the host or are only noted.
static int g_runXsave;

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
            features |= (g_leaf7 & EBX7_SMEP) ? CR4_SMEP : 0;
            features |= (g_leaf7 & EBX7_SMAP) ? CR4_SMAP : 0;
            features |= g_hasKeys ? CR4_PKE : 0;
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

// The size of an area for the groups that are in XCR0 at this moment.
static uint32_t
__GetAreaSize(void)
{
    if (!(g_cpu.Cr4 & CR4_OSXSAVE)) {
        return SSE_SIZE;
    }
    if (g_cpu.Kind->Size != 0) {
        return g_cpu.Kind->Size;
    }
    if (g_cpu.Xcr0 & XCR0_AMX) {
        return 11008;
    }
    if (g_cpu.Xcr0 & XCR0_AVX512) {
        return 2688;
    }
    return (g_cpu.Xcr0 & XCR0_AVX) ? AVX_SIZE : SSE_SIZE;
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
            *eax = g_cpu.Kind->MaxLeaf;
            memcpy(ebx, g_vendor, 4);
            memcpy(edx, g_vendor + 4, 4);
            memcpy(ecx, g_vendor + 8, 4);
            break;
        case 1:
            *eax = g_signature;
            *ecx = g_cpu.Kind->Ecx | (osxsave ? CPUID_FEAT_ECX_OSXSAVE : 0);
            *edx = CPUID_FEAT_EDX_FPU | CPUID_FEAT_EDX_MSR | CPUID_FEAT_EDX_PGE | CPUID_FEAT_EDX_FXSR |
                CPUID_FEAT_EDX_SSE | CPUID_FEAT_EDX_SSE2;
            break;
        case 7:
            CHECK(g_cpu.Kind->MaxLeaf >= 7);
            *ebx = subleaf == 0 ? g_leaf7 : ~g_leaf7;
            break;
        case 0xD:
            *eax = subleaf == 0 ? g_cpu.Kind->Groups : 0;
            *ebx = subleaf == 0 ? __GetAreaSize() : 0;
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
ROUTINE(CpuEnableWriteProtect)
#ifdef TS_ROUTINE
ROUTINE(set_ts)
#endif
AREA_ROUTINE(load_fpu, 'l')
AREA_ROUTINE(save_fpu, 's')
extern size_t KERNEL_CALL asm_CpuReadControlRegister4(void);
extern void KERNEL_CALL   asm_CpuWriteControlRegister4(size_t value);
extern void KERNEL_CALL   asm_CpuWriteExtendedControlRegister0(uint32_t groups);
size_t CpuReadControlRegister4(void) { return asm_CpuReadControlRegister4(); }
void CpuWriteControlRegister4(size_t value) { asm_CpuWriteControlRegister4(value); }
void CpuWriteExtendedControlRegister0(uint32_t groups) { asm_CpuWriteExtendedControlRegister0(groups); }

// CPUID overwrites the B register, which the routine must keep for its caller. The routine
// must also set the leaf (eax) and the subleaf (ecx) itself, so both hold a wrong value here.
uint32_t
CpuReadExtendedStateSize(void)
{
    uint32_t size;
    uint32_t kept;

#if defined(__i386__)
    __asm__ __volatile__("movl $0x5a5a1234, %%ebx; movl $0x5a5a0001, %%eax; movl $0x5a5a0002, %%ecx;"
                         "call asm_CpuReadExtendedStateSize; movl %%ebx, %1"
                         : "=a" (size), "=r" (kept) : : "ebx", "ecx", "edx", "memory", "cc");
#else
    __asm__ __volatile__("movl $0x5a5a1234, %%ebx; movl $0x5a5a0001, %%eax; movl $0x5a5a0002, %%ecx;"
                         "call asm_CpuReadExtendedStateSize; movl %%ebx, %1"
                         : "=a" (size), "=r" (kept) : : "rbx", "rcx", "rdx", "r8", "r9", "r10", "r11", "memory", "cc");
#endif
    CHECK(kept == 0x5a5a1234);
    return size;
}

#define GROUP_ROUTINE(name, event) \
    extern void KERNEL_CALL asm_##name(uintptr_t* area, uint32_t groups); \
    void name(uintptr_t* area, uint32_t groups) { \
        __AddEvent(event, area); \
        CHECK(groups == g_machine.Processor.PlatformData.ExtendedState.Groups); \
        if (g_runXsave) { asm_##name(area, groups); } \
    }

GROUP_ROUTINE(load_fpu_extended, 'L')
GROUP_ROUTINE(save_fpu_extended, 'S')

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
ArchThreadBlock_t* ThreadPlatformBlock(Thread_t* thread) { return &((struct ModelThread*)thread)->Block; }
unsigned int ThreadFlags(Thread_t* thread) { return ((struct ModelThread*)thread)->Flags; }

// ArchThreadEnter calls these for the memory space and the kernel stack.
MemorySpace_t* ThreadMemorySpace(Thread_t* thread) { static MemorySpace_t space; (void)thread; return &space; }
void MemorySpaceSwitch(MemorySpace_t* memorySpace) { (void)memorySpace; }
Context_t* ThreadContext(Thread_t* thread, int context) { (void)thread; (void)context; return NULL; }
void TssUpdateIo(ArchCpuCoreBlock_t* block, uint8_t* ioMap) { (void)block; (void)ioMap; }
void TssUpdateThreadStack(ArchCpuCoreBlock_t* block, uintptr_t stack) { (void)block; (void)stack; }
ArchCpuCoreBlock_t* CpuCorePlatformBlock(SystemCpuCore_t* core) { (void)core; return NULL; }
void CpuCoreSetId(SystemCpuCore_t* core, uuid_t coreId) { core->Id = coreId; }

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
// The APIC of the boot core works by the time that another core starts.
static uuid_t g_coreId;
uuid_t ArchProcessorCoreId(void) { return g_coreId; }
void ArchMmuInvalidateTlb(void* start, size_t length) { (void)start; (void)length; }
oserr_t ApicIsInitialized(void) { return g_coreId != 0 ? OS_EOK : OS_ENOTSUPPORTED; }
SystemCpuCore_t* GetProcessorCore(uuid_t coreId) { (void)coreId; return NULL; }
oserr_t TssInitialize(ArchCpuCoreBlock_t* block) { (void)block; return OS_EOK; }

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
uuid_t ApicGetLocalId(void) { CHECK(g_coreId != 0); return g_coreId; }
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
// No page fault is raised here.
bool X86UserCopyHandleFault(Context_t* context, uintptr_t address, bool isWrite)
{ (void)context; (void)address; (void)isWrite; abort(); }
bool TssUpdateOnFault(Context_t* context, ArchCpuCoreBlock_t* block, const uint8_t* ioMap)
{ (void)context; (void)block; (void)ioMap; abort(); }
const char* ThreadName(Thread_t* thread) { (void)thread; abort(); }
irqstate_t ArchIrqStateDisable(void) { abort(); }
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
    uint32_t    Cr0;     // The first is what a BIOS boot leaves, the second what UEFI does
    uint32_t    Cr4;     // The bits differ, so a fixed value is wrong in one case
    uint32_t    Groups;  // XCR0, cut to what the CPU has
};

static const struct Firmware g_firmware[] = {
    { "OSXSAVE clear", 0x80000011, CR4_PSE | CR4_PAE, XCR0_X87 },
    { "OSXSAVE set", 0x80010033, CR4_PSE | CR4_PAE | CR4_MCE | CR4_OSXSAVE, XCR0_X87 },
    { "OSXSAVE set with foreign groups", 0x8004001D, CR4_PAE | CR4_MCE | CR4_OSXSAVE, 0xFFFFFFFF },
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
    g_cpu.Cr0    = firmware->Cr0;
    g_cpu.Cr4    = firmware->Cr4;
    g_cpu.Xcr0   = XCR0_X87 | (firmware->Groups & kind->Groups);
}

// Checks each write, and that nothing but the wanted bits changed in the end. groups is
// what XCR0 must have, or 0 when XSAVE must be off.
static void
__CheckWrites(
    const struct Firmware* firmware,
    uint32_t               groups)
{
    // The kernel obeys read-only pages, and the x87 unit is there and reports its errors itself.
    uint64_t wantedCr0 = (firmware->Cr0 & ~(uint64_t)(CR0_EM | CR0_TS)) | CR0_MP | CR0_NE | CR0_WP;
    uint64_t wantedCr4 = firmware->Cr4 | CR4_PGE | CR4_OSFXSR | CR4_OSXMMEXCPT;

    for (int i = 0; i < g_cpu.WriteCount; i++) {
        const struct Write* write = &g_cpu.Writes[i];
        uint64_t            changed = write->Before ^ write->After;

        if (write->Register == MODEL_CR0) {
            CHECK(!(changed & CR0_WP) || changed == CR0_WP);
        } else if (write->Register == MODEL_CR4) {
            CHECK(!(write->After & CR4_SMXE));
            CHECK(!(changed & CR4_OSXSAVE) || changed == CR4_OSXSAVE);
        } else if (write->Register == MODEL_XCR0) {
            CHECK((write->After & ~(uint64_t)GROUPS_AVX) == 0);
        }
    }
    wantedCr4 = groups != 0 ? wantedCr4 | CR4_OSXSAVE : wantedCr4 & ~(uint64_t)CR4_OSXSAVE;
    CHECK(g_cpu.Cr0 == wantedCr0);
    CHECK(g_cpu.Cr4 == wantedCr4);
    CHECK(groups == 0 || g_cpu.Xcr0 == groups);
}

static uint32_t
__GetWantedSize(
    const struct CpuKind* kind)
{
    if (kind->Wanted == 0) {
        return FXSAVE_SIZE;
    }
    if (kind->Size != 0) {
        return kind->Size;
    }
    return kind->Wanted == GROUPS_AVX ? AVX_SIZE : SSE_SIZE;
}

static void
__CheckRecord(
    const struct CpuKind* kind)
{
    const X86ExtendedState_t* state = &g_machine.Processor.PlatformData.ExtendedState;

    CHECK(X86_STATE_GROUP_X87 == XCR0_X87 && X86_STATE_GROUP_SSE == XCR0_SSE && X86_STATE_GROUP_AVX == XCR0_AVX);
    CHECK(state->Method == (kind->Wanted != 0 ? X86_STATE_SAVE_XSAVE : X86_STATE_SAVE_FXSAVE));
    CHECK(state->Groups == (kind->Wanted != 0 ? kind->Wanted : GROUPS_SSE));
    CHECK(state->AreaSize == __GetWantedSize(kind));
}

static void
__CheckLog(
    const struct CpuKind* kind)
{
    char line[256];
    int  sizeIsWrong = kind->Size != 0 && kind->Wanted == 0;

    snprintf(line, sizeof(line), "X86ExtendedStateInitialize: saving with %s, groups %s (0x%x), %u bytes",
             kind->Wanted != 0 ? "XSAVE" : "FXSAVE", kind->Wanted == GROUPS_AVX ? "x87, SSE and AVX" : "x87 and SSE",
             kind->Wanted != 0 ? kind->Wanted : GROUPS_SSE, __GetWantedSize(kind));
    CHECK(g_logCount == 1 + sizeIsWrong);
    CHECK(g_logLevels[g_logCount - 1] == OSSYSLOGLEVEL_DEBUG);
    CHECK(strcmp(g_log[g_logCount - 1], line) == 0);
    if (sizeIsWrong) {
        snprintf(line, sizeof(line), "reports %u bytes for the register groups 0x%x", kind->Size, kind->Groups);
        CHECK(g_logLevels[0] == OSSYSLOGLEVEL_ERROR);
        CHECK(strstr(g_log[0], line) != NULL && strstr(g_log[0], "XSAVE stays off") != NULL);
    }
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
    g_coreId = 0;
    ArchPlatformInitialize(&g_machine.Processor, &core);
}

// The boot core decides, logs one line and sets itself up.
static void
__TestSetup(
    const struct CpuKind*  kind,
    const struct Firmware* firmware)
{
    char name[128];

    snprintf(name, sizeof(name), "%s, %s", kind->Name, firmware->Name);
    g_case = name;
    __BootCore(kind, firmware, OSXSAVE_AS_IN_CR4);
    __CheckWrites(firmware, kind->Wanted);
    __CheckRecord(kind);
    __CheckLog(kind);

    // Only a wrong size turns XSAVE on for a moment. In every other case the CPU could fault.
    for (int i = 0; i < g_cpu.WriteCount && kind->Wanted == 0 && kind->Size == 0; i++) {
        const struct Write* write = &g_cpu.Writes[i];

        CHECK(write->Register != MODEL_XCR0);
        CHECK(write->Register != MODEL_CR4 || !(write->After & ~write->Before & CR4_OSXSAVE));
    }
}

// Another core follows the record. One that lacks a group must change neither OSXSAVE nor
// XCR0. The caller reports it, so no line is logged here.
static void
__TestOtherCore(
    const struct CpuKind*  boot,
    const struct CpuKind*  kind,
    const struct Firmware* firmware)
{
    uint32_t supported = 0;
    char     name[192];
    oserr_t  oserr;

    // The size plays no part here. It has no meaning but on the boot core.
    if ((kind->Ecx & ECX_XSAVE) && kind->MaxLeaf >= 0xD && (kind->Groups & GROUPS_SSE) == GROUPS_SSE) {
        supported = GROUPS_SSE | ((kind->Ecx & CPUID_FEAT_ECX_AVX) ? kind->Groups & XCR0_AVX : 0);
    }

    snprintf(name, sizeof(name), "%s on the boot core, %s on another one, %s", boot->Name, kind->Name, firmware->Name);
    g_case = name;
    __BootCore(boot, &g_firmware[0], OSXSAVE_AS_IN_CR4);
    g_logCount = 0;
    __ResetCore(kind, firmware, OSXSAVE_AS_IN_CR4);
    g_coreId = 3;
    oserr = CpuInitializeFeatures();
    g_coreId = 0;
    CHECK(g_logCount == 0);
    __CheckRecord(boot);

    if (boot->Wanted == 0) {
        CHECK(oserr == OS_EOK && g_cpu.LeafCount == 0);
        __CheckWrites(firmware, 0);
    } else if ((supported & boot->Wanted) == boot->Wanted) {
        CHECK(oserr == OS_EOK);
        __CheckWrites(firmware, boot->Wanted);
    } else {
        CHECK(oserr == OS_ENOTSUPPORTED);
        CHECK(g_cpu.Cr0 & CR0_WP);
        CHECK((g_cpu.Cr4 & CR4_OSXSAVE) == (firmware->Cr4 & CR4_OSXSAVE));
        for (int i = 0; i < g_cpu.WriteCount; i++) {
            CHECK(g_cpu.Writes[i].Register != MODEL_XCR0);
        }
    }
}

// The routine sets one bit of CR0 and leaves every other one as it was, whatever the
// register holds before.
static void
__TestWriteProtect(void)
{
    g_case = "write protection";
    for (int i = 0; i < 2 * 33; i++) {
        uint32_t bits = i % 33 == 32 ? 0 : 1u << (i % 33);
        uint32_t start = i < 33 ? bits : ~bits; // one bit alone, or all but one

        __ResetCore(&g_kinds[0], &g_firmware[0], OSXSAVE_AS_IN_CR4);
        g_cpu.Cr0 = start;
        CpuEnableWriteProtect();
        CHECK(g_cpu.WriteCount == 1 && g_cpu.Writes[0].Register == MODEL_CR0);
        CHECK(g_cpu.Cr0 == (start | CR0_WP));
    }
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
        __CheckRecord(kind);
    }
}

// The kinds of CPU for SMEP. wanted is whether the kernel must turn it on.
static const struct SmepKind {
    struct CpuKind Cpu;
    uint32_t       Leaf7;
    int            Wanted;
} g_smepKinds[] = {
    { { "a highest leaf of 6", 0, 0, 0, 0, 6 }, EBX7_SMEP, 0 },
    { { "leaf 7 without SMEP", 0, 0, 0, 0, 7 }, ~EBX7_SMEP, 0 },
    { { "SMEP and a highest leaf of 7", 0, 0, 0, 0, 7 }, EBX7_SMEP, 1 },
    { { "SMEP, SMAP and a highest leaf of 0x20", 0, 0, 0, 0, 0x20 }, EBX7_SMEP | (1u << 20), 1 },
};
#define SMEP_KIND_COUNT (sizeof(g_smepKinds) / sizeof(g_smepKinds[0]))

// The call must write CR4 once and change no other bit.
static void
__CheckSmep(
    int writesBefore,
    int wanted)
{
    const struct Write* write = &g_cpu.Writes[writesBefore];

    CHECK(g_cpu.WriteCount == writesBefore + 1 && write->Register == MODEL_CR4);
    CHECK(((write->Before ^ write->After) & ~(uint64_t)CR4_SMEP) == 0);
    CHECK(((g_cpu.Cr4 & CR4_SMEP) != 0) == wanted);
}

// The boot core. SMEP stays as firmware left it until CpuSmepInitialize is called, as the
// kernel still runs on the page tables of the loader.
static void
__BootWithSmep(
    const struct SmepKind* kind,
    uint32_t               start)
{
    struct Firmware firmware = { "SMEP", 0x80000011, CR4_PSE | CR4_PAE | start, XCR0_X87 };
    int             writes;

    g_leaf7 = kind->Leaf7;
    __BootCore(&kind->Cpu, &firmware, OSXSAVE_AS_IN_CR4);
    CHECK((g_cpu.Cr4 & CR4_SMEP) == start);

    g_machine.Processor.PlatformData.Flags = X86_CPU_FLAG_INVARIANT_TSC;
    g_logCount = 0;
    writes = g_cpu.WriteCount;
    CpuSmepInitialize();
    __CheckSmep(writes, kind->Wanted);
    CHECK(g_machine.Processor.PlatformData.Flags ==
          (X86_CPU_FLAG_INVARIANT_TSC | (kind->Wanted ? X86_CPU_FLAG_SMEP : 0)));
    CHECK(g_logCount == 1 && g_logLevels[0] == OSSYSLOGLEVEL_DEBUG);
    CHECK(strstr(g_log[0], kind->Wanted ? "CpuSmepInitialize: SMEP is on," : "CpuSmepInitialize: SMEP is off,") != NULL);
}

// Another core asks its own CPUID. One that lacks the SMEP of the boot core is refused.
static void
__OtherCoreWithSmep(
    const struct SmepKind* boot,
    const struct SmepKind* kind,
    uint32_t               start)
{
    struct Firmware firmware = { "SMEP", 0x80010033, CR4_PSE | CR4_PAE | start, XCR0_X87 };
    unsigned int    flags;
    int             writes;
    oserr_t         oserr;

    __BootWithSmep(boot, 0);
    flags = g_machine.Processor.PlatformData.Flags;
    g_leaf7 = kind->Leaf7;
    __ResetCore(&kind->Cpu, &firmware, OSXSAVE_AS_IN_CR4);
    g_logCount = 0;
    g_coreId = 3;
    CHECK(CpuInitializeFeatures() == OS_EOK && (g_cpu.Cr4 & CR4_SMEP) == start);
    writes = g_cpu.WriteCount;
    oserr = CpuSmepEnable();
    g_coreId = 0;
    __CheckSmep(writes, kind->Wanted);
    CHECK(g_machine.Processor.PlatformData.Flags == flags);
    CHECK(oserr == (boot->Wanted && !kind->Wanted ? OS_ENOTSUPPORTED : OS_EOK));
    CHECK(g_logCount == (boot->Wanted != kind->Wanted));
    if (g_logCount != 0) {
        CHECK(g_logLevels[0] == (boot->Wanted ? OSSYSLOGLEVEL_ERROR : OSSYSLOGLEVEL_WARNING));
        CHECK(strstr(g_log[0], boot->Wanted ? "core 3 has no SMEP" : "core 3 has SMEP on") != NULL);
    }
}

static void
__TestSmep(void)
{
    char name[160];

    for (size_t boot = 0; boot < SMEP_KIND_COUNT; boot++) {
        for (uint32_t start = 0; start <= (g_smepKinds[boot].Leaf7 & EBX7_SMEP ? CR4_SMEP : 0); start += CR4_SMEP) {
            snprintf(name, sizeof(name), "%s, CR4.SMEP %s", g_smepKinds[boot].Cpu.Name, start ? "set" : "clear");
            g_case = name;
            __BootWithSmep(&g_smepKinds[boot], start);
            for (size_t other = 0; other < SMEP_KIND_COUNT; other++) {
                // The start value is the one of the other core here.
                snprintf(name, sizeof(name), "%s on the boot core, %s on another one, CR4.SMEP %s",
                         g_smepKinds[other].Cpu.Name, g_smepKinds[boot].Cpu.Name, start ? "set" : "clear");
                __OtherCoreWithSmep(&g_smepKinds[other], &g_smepKinds[boot], start);
            }
        }
    }
    g_leaf7 = 0;
}

// Firmware can leave SMAP and the protection keys on. Every core turns both off without
// touching another bit, and only the boot core logs it.
static void
__TestUnusedProtections(void)
{
    static const uint32_t left[] = { 0, CR4_SMAP, CR4_PKE, CR4_SMAP | CR4_PKE };
    const uint32_t        others = CR4_PSE | CR4_PAE | CR4_MCE;
    const uint32_t        unused = CR4_SMAP | CR4_PKE;
    char                  name[80];

    g_leaf7 = EBX7_SMEP | EBX7_SMAP;
    g_hasKeys = 1;
    for (size_t i = 0; i < sizeof(left) / sizeof(left[0]); i++) {
        struct Firmware firmware = { "unused protections", 0x80000011, others | left[i], XCR0_X87 };
        uint64_t        before;

        snprintf(name, sizeof(name), "firmware left 0x%x on in CR4", left[i]);
        g_case = name;
        __BootCore(&g_smepKinds[3].Cpu, &firmware, OSXSAVE_AS_IN_CR4);
        before = g_cpu.Cr4;
        g_logCount = 0;
        CpuSmepInitialize();
        CHECK(g_cpu.Cr4 == ((before & ~(uint64_t)unused) | CR4_SMEP));
        CHECK(g_logCount == (left[i] != 0 ? 2 : 1));
        if (left[i] != 0) {
            CHECK(g_logLevels[0] == OSSYSLOGLEVEL_WARNING && strstr(g_log[0], "firmware left SMAP or protection keys on") != NULL);
        }

        __ResetCore(&g_smepKinds[3].Cpu, &firmware, OSXSAVE_AS_IN_CR4);
        g_logCount = 0;
        CHECK(CpuInitializeFeatures() == OS_EOK);
        before = g_cpu.Cr4;
        CHECK(CpuSmepEnable() == OS_EOK && g_logCount == 0);
        CHECK(g_cpu.Cr4 == ((before & ~(uint64_t)unused) | CR4_SMEP));
    }
    g_leaf7 = 0;
    g_hasKeys = 0;
}

// CpuIsAmdZen, which the interrupt code asks (gsiv.c). An AMD CPU has Zen cores from
// family 0x17 on, and a Hygon CPU always has them.
static void
__TestZen(void)
{
    static const struct {
        const char* Name;
        const char* Vendor;
        uint32_t    Signature;
        int         Zen;
    } cpus[] = {
        { "AMD family 0x17", "AuthenticAMD", 0x00800F11, 1 },
        { "AMD family 0x19", "AuthenticAMD", 0x00A40F41, 1 },
        { "AMD family 0x1A", "AuthenticAMD", 0x00B40F40, 1 },
        { "AMD family 0x16", "AuthenticAMD", 0x00730F01, 0 },
        { "AMD family 0xF, no extended family", "AuthenticAMD", 0x00000F4A, 0 },
        // The extended family only counts with a base family of 0xF.
        { "AMD base family 0xE with an extended family", "AuthenticAMD", 0x01000E00, 0 },
        { "Hygon family 0x18", "HygonGenuine", 0x00900F02, 1 },
        { "Hygon with another family", "HygonGenuine", 0x00000F00, 1 },
        { "Intel family 0x17", "GenuineIntel", 0x00800F11, 0 },
        { "Intel family 6", "GenuineIntel", 0x000906EA, 0 },
    };

    for (size_t i = 0; i < sizeof(cpus) / sizeof(cpus[0]); i++) {
        g_case = cpus[i].Name;
        g_vendor = cpus[i].Vendor;
        g_signature = cpus[i].Signature;
        __BootCore(&g_kinds[0], &g_firmware[0], OSXSAVE_AS_IN_CR4);
        CHECK(CpuIsAmdZen() == cpus[i].Zen);
    }
    g_vendor = "GenuineIntel";
    g_signature = 0;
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
    static const uint32_t sizes[] = { FXSAVE_SIZE, SSE_SIZE, AVX_SIZE };
    X86ExtendedState_t*   state = &g_machine.Processor.PlatformData.ExtendedState;
    struct ModelThread*   thread = &g_threads[THREAD_A];
    uint8_t*              area;

    // The record gives the size. All bytes but the control values are zero. That is also
    // what XRSTOR demands of the header.
    g_case = "new area";
    for (int i = 0; i < 3; i++) {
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
    g_machine.Processor.PlatformData.ExtendedState.Groups = extended ? GROUPS_AVX : GROUPS_SSE;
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

#if defined(__i386__)
#define REGISTER_CLOBBERS "eax", "ecx", "edx", \
    "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "memory", "cc"
#define XSAVE_ALL  "xsave"
#define XRSTOR_ALL "xrstor"
#else
#define REGISTER_CLOBBERS "rax", "rcx", "rdx", "rsi", "rdi", "r8", "r9", "r10", "r11", \
    "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15", \
    "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "memory", "cc"
#define XSAVE_ALL  "xsave64"
#define XRSTOR_ALL "xrstor64"
#endif

// Loads all registers from g_first, switches the threads, and saves all registers to
// g_second. It is one block of assembly, so that nothing else uses the registers. g_clean
// is loaded at the end, so that the test goes on with the normal control values.
static void
__SwitchWithRegisters(
    Thread_t* from,
    Thread_t* to)
{
    g_events[0] = 0;
    g_switchFrom = from;
    g_switchTo = to;
    memset(g_second, 0, sizeof(g_second));
    if (!g_runXsave) {
        __asm__ __volatile__(
            "fxrstor %[first]\n"
            "call SwitchThreads\n"
            "fxsave %[second]\n"
            "fxrstor %[clean]\n"
            : [second] "=m" (g_second) : [first] "m" (g_first), [clean] "m" (g_clean)
            : REGISTER_CLOBBERS);
        return;
    }
    __asm__ __volatile__(
        "movl %[groups], %%eax\n xorl %%edx, %%edx\n"
        XRSTOR_ALL " %[first]\n"
        "call SwitchThreads\n"
        "movl %[groups], %%eax\n xorl %%edx, %%edx\n"
        XSAVE_ALL " %[second]\n"
        XRSTOR_ALL " %[clean]\n"
        : [second] "+m" (g_second) : [first] "m" (g_first), [clean] "m" (g_clean), [groups] "m" (g_hostGroups)
        : REGISTER_CLOBBERS);
}

// Writes values for all registers that differ for each seed. The header names the groups,
// for an area that XRSTOR loads. FXRSTOR does not look at it.
static void
__FillRegisters(
    uint8_t* area,
    int      seed)
{
    static const uint16_t controls[] = { 0x027F, 0x067F, 0x0B7F };
    static const uint32_t mxcsrs[] = { 0x3F80, 0x5F80, 0x7F80 };

    memset(area, 0, AVX_SIZE);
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
    if (g_runXsave) {
        area[OFFSET_HEADER] = (uint8_t)g_hostGroups;
        for (int i = 0; i < XMM_COUNT * 16 && (g_hostGroups & XCR0_AVX); i++) {
            area[OFFSET_YMM + i] = (uint8_t)(seed * 91 + i * 5 + 3);
        }
    }
}

// The value that a load of the area gives a byte of the registers. A group whose bit is
// clear in the header of an XSAVE area has its start values, whatever the area holds. MXCSR
// comes from the area all the same.
static uint8_t
__GetLoadedByte(
    const uint8_t* area,
    size_t         offset)
{
    uint8_t groups = g_runXsave ? area[OFFSET_HEADER] : GROUPS_SSE;

    if (offset < OFFSET_CONTROL + 2 && !(groups & XCR0_X87)) {
        return (uint8_t)(X87_CONTROL >> (offset * 8));
    }
    if ((offset < OFFSET_MXCSR || (offset >= OFFSET_ST && offset < OFFSET_XMM)) && !(groups & XCR0_X87)) {
        return 0;
    }
    if (offset >= OFFSET_XMM && offset < OFFSET_HEADER && !(groups & XCR0_SSE)) {
        return 0;
    }
    return offset >= OFFSET_YMM && !(groups & XCR0_AVX) ? 0 : area[offset];
}

// Compares the registers of two areas. The x87 instruction pointers (bytes 6 to 23) and the
// mask of the valid MXCSR bits (28 to 31) are written by the CPU as it likes, and the
// bytes between the XMM and the YMM registers hold no register. __TestX87Pointers looks at
// the pointers.
static void
__CompareAreas(
    const uint8_t* loaded,
    const uint8_t* saved)
{
    size_t end = g_runXsave && (g_hostGroups & XCR0_AVX) ? OFFSET_YMM + XMM_COUNT * 16 : OFFSET_XMM + XMM_COUNT * 16;

    for (size_t i = 0; i < end; i++) {
        if ((i >= 6 && i < OFFSET_MXCSR) || (i >= OFFSET_MXCSR + 4 && i < OFFSET_ST) ||
            (i >= OFFSET_XMM + XMM_COUNT * 16 && i < OFFSET_YMM)) {
            continue;
        }
        if (__GetLoadedByte(loaded, i) != __GetLoadedByte(saved, i)) {
            FAIL("byte %zu is 0x%x after a load and a save, not 0x%x (%s)", i, __GetLoadedByte(saved, i),
                 __GetLoadedByte(loaded, i), g_case);
        }
    }
}

// Lets the kernel use this method with the registers of the host.
static void
__UseRealMethod(
    enum X86StateSaveMethod method)
{
    X86ExtendedState_t* state = &g_machine.Processor.PlatformData.ExtendedState;

    g_runXsave      = method == X86_STATE_SAVE_XSAVE;
    state->Method   = method;
    state->Groups   = g_runXsave ? g_hostGroups : GROUPS_SSE;
    state->AreaSize = !g_runXsave ? FXSAVE_SIZE : (g_hostGroups & XCR0_AVX) ? AVX_SIZE : SSE_SIZE;
}

// Real registers through real switches. Thread A, B and a kernel thread share one core.
// Each program changes its registers while it runs, and must find them again.
static void
__TestThreads(void)
{
    static uint8_t firstState[AVX_SIZE];
    static uint8_t valuesA[AVX_SIZE], valuesB[AVX_SIZE];
    size_t         size = g_machine.Processor.PlatformData.ExtendedState.AreaSize;
    Thread_t*      a;
    Thread_t*      b;
    Thread_t*      kernel;
    Thread_t*      idle;

    a = __CreateThread(THREAD_A, THREADING_USERMODE);
    b = __CreateThread(THREAD_B, THREADING_USERMODE | THREADING_INHERIT);
    kernel = __CreateThread(THREAD_KERNEL, THREADING_KERNELMODE);
    idle = __CreateThread(THREAD_IDLE, THREADING_KERNELMODE | THREADING_IDLE);
    memset(firstState, 0, sizeof(firstState));
    memcpy(firstState, g_threads[THREAD_A].Block.MathBuffer, size);
    __CheckArea(firstState, size);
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

    // The CPU may leave a group out that has its start values. It clears the bit of the
    // group in the header then, and the old values in the area must not come back.
    g_case = "a thread that has cleared its registers";
    memcpy(g_first, firstState, sizeof(g_first));
    __SwitchWithRegisters(a, b);
    __CompareAreas(valuesB, g_second);
    memcpy(g_first, valuesB, sizeof(g_first));
    __SwitchWithRegisters(b, a);
    __CompareAreas(firstState, g_second);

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

// The arguments of the assembly below. They are static, so that no operand depends on the
// stack pointer.
static const void* g_loadArea;
static uint32_t    g_loadGroups;
static uint32_t    g_saveGroups;
static void*       g_loadRoutine;
static void*       g_saveRoutine;
static void*       g_secondArea = g_second;

// Fills the registers with the values of g_dirty, loads the area with a routine of the
// kernel and saves into g_second with another one. Each routine gets its groups. It is one
// block of assembly, so that the compiler uses no such register in between.
static void
__LoadAndSave(
    const uint8_t* area,
    uint32_t       loadGroups,
    uint32_t       saveGroups)
{
    g_loadArea = area;
    g_loadGroups = loadGroups;
    g_saveGroups = saveGroups;
    g_loadRoutine = g_runXsave ? (void*)asm_load_fpu_extended : (void*)asm_load_fpu;
    g_saveRoutine = g_runXsave ? (void*)asm_save_fpu_extended : (void*)asm_save_fpu;
    __FillRegisters(g_dirty, 5);

    __asm__ __volatile__(
        "cmpl $0, %[runXsave]\n"
        "je 1f\n"
        "movl %[hostGroups], %%eax\n xorl %%edx, %%edx\n"
        XRSTOR_ALL " %[dirty]\n"
        "jmp 2f\n"
        "1: fxrstor %[dirty]\n"
        "2:\n"
#if defined(__i386__)
        "pushl %[loadGroups]\n pushl %[area]\n call *%[load]\n addl $8, %%esp\n"
        "pushl %[saveGroups]\n pushl %[second]\n call *%[save]\n addl $8, %%esp\n"
#else
        "movl %[loadGroups], %%edx\n movq %[area], %%rcx\n call *%[load]\n"
        "movl %[saveGroups], %%edx\n movq %[second], %%rcx\n call *%[save]\n"
#endif
        "cmpl $0, %[runXsave]\n"
        "je 3f\n"
        "movl %[hostGroups], %%eax\n xorl %%edx, %%edx\n"
        XRSTOR_ALL " %[clean]\n"
        "jmp 4f\n"
        "3: fxrstor %[clean]\n"
        "4:\n"
        :
        : [runXsave] "m" (g_runXsave), [hostGroups] "m" (g_hostGroups), [dirty] "m" (g_dirty), [clean] "m" (g_clean),
          [loadGroups] "m" (g_loadGroups), [saveGroups] "m" (g_saveGroups), [area] "m" (g_loadArea), [load] "m" (g_loadRoutine),
          [second] "m" (g_secondArea), [save] "m" (g_saveRoutine)
        : REGISTER_CLOBBERS);
}

// The x87 unit keeps the addresses of its last instruction and operand. The 64-bit form of
// XSAVE and XRSTOR handles 8 bytes of each, and the other form cuts them to 4. An AMD CPU
// only stores them while an x87 error waits, so the area has one. XSAVE and XRSTOR do not
// raise it.
// The save with FXSAVE uses the short form, so it is not checked.
static void
__TestX87Pointers(
    uint32_t groups)
{
#if !defined(__i386__)
    static const uint16_t control = 0x37E, status = 0x8081;
    static const uint64_t pointers[2] = { 0x0000234567890040ULL, 0x0000123456789ABCULL };

    g_case = "the x87 pointers";
    __FillRegisters(g_first, 1);
    memcpy(g_first + OFFSET_CONTROL, &control, sizeof(control));
    memcpy(g_first + OFFSET_STATUS, &status, sizeof(status));
    memcpy(g_first + OFFSET_POINTERS, pointers, sizeof(pointers));
    memset(g_second, 0, sizeof(g_second));
    __LoadAndSave(g_first, groups, groups);
    CHECK(memcmp(g_second + OFFSET_STATUS, &status, sizeof(status)) == 0);
    CHECK(memcmp(g_second + OFFSET_POINTERS, pointers, sizeof(pointers)) == 0);
#else
    (void)groups;
#endif
}

static void
__TestRegisters(void)
{
    static const uint32_t mxcsr = 0x3F80;
    uint32_t              groups = g_machine.Processor.PlatformData.ExtendedState.Groups;
    size_t                size = g_machine.Processor.PlatformData.ExtendedState.AreaSize;

    // The area is loaded as it is, so XRSTOR also checks its header.
    g_case = "registers after the load of a new area";
    __CreateThread(THREAD_A, THREADING_USERMODE);
    memset(g_first, 0, sizeof(g_first));
    memcpy(g_first, g_threads[THREAD_A].Block.MathBuffer, size);
    memset(g_second, 0, sizeof(g_second));
    __LoadAndSave(g_threads[THREAD_A].Block.MathBuffer, groups, groups);
    __DestroyThread(THREAD_A);
    __CompareAreas(g_first, g_second);
    CHECK(__GetLoadedByte(g_second, 0) == (X87_CONTROL & 0xFF) && __GetLoadedByte(g_second, 1) == X87_CONTROL >> 8);
    CHECK(g_second[OFFSET_MXCSR] == (MXCSR & 0xFF) && g_second[OFFSET_MXCSR + 1] == MXCSR >> 8);

    g_case = "registers of a thread";
    __FillRegisters(g_first, 1);
    memset(g_second, 0, sizeof(g_second));
    __LoadAndSave(g_first, groups, groups);
    __CompareAreas(g_first, g_second);
    if (!g_runXsave) {
        return;
    }
    __TestX87Pointers(groups);

    // The first area depends on this. No group is in the area, and MXCSR is loaded.
    g_case = "MXCSR of an area without a group";
    memset(g_first, 0, sizeof(g_first));
    memcpy(g_first + OFFSET_MXCSR, &mxcsr, sizeof(mxcsr));
    memset(g_second, 0, sizeof(g_second));
    __LoadAndSave(g_first, groups, groups);
    CHECK(memcmp(g_second + OFFSET_MXCSR, &mxcsr, sizeof(mxcsr)) == 0);
    __CompareAreas(g_first, g_second);

    // XSAVE writes the first eight bytes of the header and no other, so an area that was
    // cleared once stays right.
    g_case = "the header after a save";
    __FillRegisters(g_first, 2);
    memset(g_second, 0x5A, sizeof(g_second));
    memset(g_second + OFFSET_HEADER, 0, 8);
    __LoadAndSave(g_first, groups, groups);
    CHECK(g_second[OFFSET_HEADER] == groups);
    for (int i = 1; i < HEADER_SIZE; i++) {
        CHECK(g_second[OFFSET_HEADER + i] == (i < 8 ? 0 : 0x5A));
    }

    // The routines must handle the groups they are given and no other. A save without AVX
    // leaves the area alone behind the header. A load without it leaves the YMM registers
    // alone, so they still have the values of g_dirty.
    if (!(g_hostGroups & XCR0_AVX)) {
        return;
    }
    g_case = "a save without AVX";
    memset(g_second, 0x5A, sizeof(g_second));
    memset(g_second + OFFSET_HEADER, 0, HEADER_SIZE);
    __LoadAndSave(g_first, groups, GROUPS_SSE);
    CHECK(g_second[OFFSET_HEADER] == GROUPS_SSE);
    for (int i = OFFSET_YMM; i < AVX_SIZE; i++) {
        CHECK(g_second[i] == 0x5A);
    }

    g_case = "a load without AVX";
    memset(g_second, 0, sizeof(g_second));
    __LoadAndSave(g_first, GROUPS_SSE, groups);
    CHECK(g_second[OFFSET_HEADER] == groups);
    CHECK(memcmp(g_second + OFFSET_XMM, g_first + OFFSET_XMM, XMM_COUNT * 16) == 0);
    CHECK(memcmp(g_second + OFFSET_YMM, g_dirty + OFFSET_YMM, XMM_COUNT * 16) == 0);
}

// Reads what the kernel of the host has turned on. XGETBV is only allowed when CPUID shows
// OSXSAVE (bit 27 of ecx in leaf 1).
static uint32_t
__GetHostGroups(void)
{
    uint32_t eax = 1, ebx, ecx = 0, edx;

    __asm__ __volatile__("cpuid" : "+a" (eax), "=b" (ebx), "+c" (ecx), "=d" (edx));
    if (!(ecx & (1u << 27))) {
        return 0;
    }
    __asm__ __volatile__("xgetbv" : "=a" (eax), "=d" (edx) : "c" (0));
    return (eax & GROUPS_AVX) == GROUPS_AVX ? GROUPS_AVX : GROUPS_SSE;
}

int
main(void)
{
    static const uint16_t control = X87_CONTROL;
    static const uint32_t mxcsr = MXCSR;

    g_hostGroups = __GetHostGroups();
    memcpy(g_clean + OFFSET_CONTROL, &control, sizeof(control));
    memcpy(g_clean + OFFSET_MXCSR, &mxcsr, sizeof(mxcsr));

    ModelInstallTraps();
    __TestWriteProtect();
    __TestSmep();
    __TestUnusedProtections();
    for (size_t kind = 0; kind < KIND_COUNT; kind++) {
        // Firmware cannot set OSXSAVE on a CPU without XSAVE.
        size_t states = (g_kinds[kind].Ecx & CPUID_FEAT_ECX_XSAVE) ? 3 : 1;

        for (size_t i = 0; i < states; i++) {
            __TestSetup(&g_kinds[kind], &g_firmware[i]);
        }
        for (size_t boot = 0; boot < KIND_COUNT; boot++) {
            for (size_t i = 0; i < states; i++) {
                __TestOtherCore(&g_kinds[boot], &g_kinds[kind], &g_firmware[i]);
            }
        }
    }
    for (size_t kind = 1; kind < KIND_COUNT; kind++) {
        __TestOsxsaveAnswer(&g_kinds[kind], &g_firmware[0]);
        __TestOsxsaveAnswer(&g_kinds[kind], &g_firmware[1]);
    }
    __TestZen();
    __TestArea();
    __TestSwitch(X86_STATE_SAVE_FXSAVE, CPUID_FEAT_ECX_XSAVE | CPUID_FEAT_ECX_OSXSAVE | CPUID_FEAT_ECX_AVX);
    __TestSwitch(X86_STATE_SAVE_FXSAVE, 0);
    __TestSwitch(X86_STATE_SAVE_XSAVE, CPUID_FEAT_ECX_XSAVE | CPUID_FEAT_ECX_OSXSAVE | CPUID_FEAT_ECX_AVX);
    __TestSwitch(X86_STATE_SAVE_XSAVE, 0);
    __UseRealMethod(X86_STATE_SAVE_FXSAVE);
    __TestRegisters();
    __TestThreads();
    if (g_hostGroups != 0) {
        __UseRealMethod(X86_STATE_SAVE_XSAVE);
        __TestRegisters();
        __TestThreads();
        g_runXsave = 0;
    }
    __TestDeviceNotAvailable();
    printf("%d bits: record, control registers, boot log line, second core, SMEP, unused protections, Zen CPUs, new area, switch, registers, "
           "threads and #NM passed. Registers saved with FXSAVE%s\n", (int)(sizeof(void*) * 8),
           g_hostGroups == 0 ? " only, this host has no XSAVE" :
           (g_hostGroups & XCR0_AVX) ? " and with XSAVE and AVX" : " and with XSAVE, this host has no AVX");
    return 0;
}
