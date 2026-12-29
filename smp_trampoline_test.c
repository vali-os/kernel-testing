/* Exercise the production trampoline setup without privileged instructions. */
#ifndef SMP_SOURCE
#define SMP_SOURCE "../kernel/arch/x86/smp/smp.c"
#endif
#include SMP_SOURCE
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
const int __GlbTramplineCode_length = 64;
const char __GlbTramplineCode[64] = { 0xFA, 0xFC };
static SystemMachine_t g_machine;
static MemorySpace_t g_space;
static _Alignas(4096) char g_pageCopy[4096];
static uintptr_t g_page = 0x9f000;
static int g_failPhysical, g_failPool, g_failMap, g_failStackAt, g_freed, g_maps;
// Global access memory. The start stacks are one block of it. Nothing is written there, so the
// test only keeps the state of each page.
#define POOL_BLOCK 0x10340000UL
#define POOL_PAGES 2048
enum PageState { PAGE_ABSENT, PAGE_MAPPED, PAGE_TAKEN };
static enum PageState g_pages[POOL_PAGES];
static size_t g_poolLength;
static int g_stackMaps;
extern int pthread_create(unsigned long*, const void*, void* (*)(void*), void*);
extern int pthread_join(unsigned long, void**);
static int g_zeroingPages, g_failZeroing;
static int g_ipis, g_sipis, g_stalls, g_runningAfter, g_failSipi;
// The start of another core. g_steps has one letter for each thing that the core does.
static oserr_t g_features, g_smep;
static char g_steps[16];
static int g_errors, g_halts;
static char g_error[256];
static void* g_powerOff[5];
static void Step(char step) { size_t length = strlen(g_steps); CHECK(length < sizeof(g_steps) - 1); g_steps[length] = step; }
void LogAppendMessage(enum OSSysLogLevel level, const char* format, ...) {
    va_list arguments;
    if (level != OSSYSLOGLEVEL_ERROR) return;
    va_start(arguments, format); vsnprintf(g_error, sizeof(g_error), format, arguments); va_end(arguments);
    g_errors++; Step('E');
}
SystemMachine_t* GetMachine(void) { return &g_machine; }
MemorySpace_t* GetCurrentMemorySpace(void) { return &g_space; }
static enum PageState* PageOf(uintptr_t address) {
    CHECK(address >= POOL_BLOCK && address < POOL_BLOCK + g_poolLength && address % 0x1000 == 0);
    return &g_pages[(address - POOL_BLOCK) / 0x1000];
}
static int MappedPages(void) {
    int count = 0;
    for (int i = 0; i < POOL_PAGES; i++) count += g_pages[i] != PAGE_ABSENT;
    return count;
}
uintptr_t StaticMemoryPoolAllocate(StaticMemoryPool_t* pool, size_t length) {
    CHECK(pool == &g_machine.GlobalAccessMemory && g_poolLength == 0);
    if (g_failPool) return 0;
    CHECK(length != 0 && length <= POOL_PAGES * 0x1000UL);
    g_poolLength = length; return POOL_BLOCK;
}
// The kernel does not use it here any more. A mutation puts the old code back.
void* kmalloc(size_t size) {
    if (size > 0x40000) return NULL; // the largest block of the kernel heap
    CHECK(g_poolLength == 0); g_poolLength = size;
    for (size_t i = 0; i < size / 0x1000; i++) g_pages[i] = PAGE_MAPPED;
    return (void*)POOL_BLOCK;
}
// Frees the addresses as well, so the range goes back in one call.
oserr_t MemorySpaceUnmap(MemorySpace_t* space, vaddr_t address, size_t length) {
    CHECK(space == &g_space && address == POOL_BLOCK && length == g_poolLength);
    memset(g_pages, 0, sizeof(g_pages)); g_poolLength = 0; return OS_EOK;
}
oserr_t AllocatePhysicalMemory(size_t mask, int count, uintptr_t* pages) {
    CHECK(mask == MEMORY_MASK_BIOS && count == 1);
    if (g_failPhysical) return OS_EOOM;
    *pages = g_page; return OS_EOK;
}
void FreePhysicalMemory(int count, const uintptr_t* pages) { CHECK(count == 1 && *pages == g_page); g_freed++; }
oserr_t MemorySpaceMap(MemorySpace_t* space, struct MemorySpaceMapOptions* options, vaddr_t* mapping) {
    CHECK(space == &g_space && options->Pages != NULL);
    if (options->VirtualStart != g_page) {
        CHECK(options->Length == 0x4000 && options->Flags == MAPPING_COMMIT);
        CHECK(options->PlacementFlags == MAPPING_VIRTUAL_FIXED);
        if (++g_stackMaps == g_failStackAt) return OS_EOOM;
        for (size_t i = 0; i < 4; i++) {
            enum PageState* page = PageOf(options->VirtualStart + i * 0x1000);
            CHECK(*page == PAGE_ABSENT); *page = PAGE_MAPPED;
        }
        *mapping = options->VirtualStart; return OS_EOK;
    }
    CHECK(options->Pages != NULL && *options->Pages == g_page && options->Length == 4096);
    CHECK(options->Flags == (MAPPING_COMMIT | MAPPING_EXECUTABLE | MAPPING_PERSISTENT));
    CHECK(options->PlacementFlags == (MAPPING_PHYSICAL_FIXED | MAPPING_VIRTUAL_FIXED));
    g_maps++;
    if (g_failMap) return OS_EOOM;
    *mapping = (vaddr_t)g_pageCopy; return OS_EOK;
}
irqstate_t ArchIrqStateDisable(void) { Step('d'); return 0; }
void GdtInstall(void) { Step('g'); }
void IdtInstall(void) { Step('i'); }
oserr_t CpuInitializeFeatures(void) { Step('f'); return g_features; }
void ApicInitializeForApplicationCore(void) { Step('a'); }
oserr_t CpuSmepEnable(void) { Step('m'); return g_smep; }
uuid_t ArchProcessorCoreId(void) { return 3; }
void CpuCoreStart(void) { Step('s'); }
// A non-maskable interrupt ends a halt, so the first two return. The third ends the test case.
void ArchProcessorHalt(void) { if (++g_halts == 3) __builtin_longjmp(g_powerOff, 1); }
uuid_t CpuCoreId(SystemCpuCore_t* core) { (void)core; return 3; }
SystemCpuState_t CpuCoreState(SystemCpuCore_t* core) {
    (void)core;
    return g_sipis && g_stalls >= g_runningAfter ? CpuStateRunning : CpuStateUnavailable;
}
// A core must be able to zero a page at its first page fault.
oserr_t X86ZeroingPageCreate(SystemCpuCore_t* core) {
    CHECK(core == (SystemCpuCore_t*)1 && g_ipis == 0);
    g_zeroingPages++; return g_failZeroing ? OS_EOOM : OS_EOK;
}
oserr_t ApicPerformIPI(uuid_t id, int assert) { CHECK(g_zeroingPages == 1); CHECK(id == 3 && assert == 1); g_ipis++; return OS_EOK; }
oserr_t ApicPerformSIPI(uuid_t id, uintptr_t address) {
    CHECK(id == 3 && address == g_page); g_sipis++; return g_failSipi ? OS_EUNKNOWN : OS_EOK;
}
void SystemTimerGetMonotonicTime(OSTimestamp_t* time) { memset(time, 0, sizeof(*time)); }
void SystemTimerStall(OSTimestamp_t* deadline) { (void)deadline; g_stalls++; }
static void Reset(void) {
    memset(g_pages, 0, sizeof(g_pages)); g_poolLength = 0; g_stackMaps = 0;
    g_jumpSpace = 0; g_page = 0x9f000; g_space.PlatformData.Cr3PhysicalAddress = 0x1000000;
    atomic_store(&g_machine.NumberOfCores, 4);
    g_failPhysical = g_failPool = g_failMap = g_failStackAt = g_freed = g_maps = 0;
    g_zeroingPages = g_failZeroing = 0;
    g_ipis = g_sipis = g_stalls = g_failSipi = 0; g_runningAfter = 1;
}
static void TestCoreEntry(void) {
    SmpApplicationCoreEntry();
    CHECK(strcmp(g_steps, "dgifams") == 0 && g_errors == 0 && g_halts == 0);

    // A core that lacks a register group logs one error, once the log can name the core, and halts.
    memset(g_steps, 0, sizeof(g_steps));
    g_features = OS_ENOTSUPPORTED;
    g_machine.Processor.PlatformData.ExtendedState.Groups = 0x7;
    if (__builtin_setjmp(g_powerOff) == 0) { SmpApplicationCoreEntry(); CHECK(!"the core did not halt"); }
    CHECK(strcmp(g_steps, "dgifaE") == 0 && g_errors == 1 && g_halts == 3);
    CHECK(strstr(g_error, "core 3 lacks some of the register groups 0x7") != NULL);

    // A core without the SMEP of the boot core halts too. CpuSmepEnable has logged it.
    memset(g_steps, 0, sizeof(g_steps));
    g_features = OS_EOK; g_smep = OS_ENOTSUPPORTED; g_halts = 0;
    if (__builtin_setjmp(g_powerOff) == 0) { SmpApplicationCoreEntry(); CHECK(!"the core did not halt"); }
    CHECK(strcmp(g_steps, "dgifam") == 0 && g_halts == 3);
    memset(g_steps, 0, sizeof(g_steps));
}
// What the start code (boot/bios/ap.asm) does with the two values. All cores do it at once.
static _Atomic(int) g_startCores;
static uint64_t* Parameters(void) { return (uint64_t*)(g_pageCopy + __GlbTramplineCode_length); }
static void* ClaimStack(void* top) {
    while (!atomic_load(&g_startCores)) { }
    *(uint64_t*)top = __atomic_fetch_add(&Parameters()[-3], Parameters()[-4], __ATOMIC_SEQ_CST);
    return NULL;
}
static void TestStacks(void) {
    static const int cores[] = { 2, 17, 18, 64, 256 };
    static uint64_t tops[255];
    unsigned long threads[255];

    // Every core gets a mapped stack that no other core has.
    for (int pass = 0; pass < 2; pass++) for (int i = 0; i < 5; i++) {
        int others = cores[i] - 1;
        Reset(); atomic_store(&g_machine.NumberOfCores, cores[i]);
        if (__InitializeApplicationJumpSpace() != OS_EOK) { printf("no core starts with %d cores\n", cores[i]); exit(1); }
        atomic_store(&g_startCores, 0);
        for (int j = 0; j < others; j++) CHECK(pthread_create(&threads[j], NULL, ClaimStack, &tops[j]) == 0);
        atomic_store(&g_startCores, 1);
        for (int j = 0; j < others; j++) CHECK(pthread_join(threads[j], NULL) == 0);
        for (int j = 0; j < others; j++) {
            CHECK(tops[j] % 16 == 0);
            for (uint64_t address = tops[j] - 0x4000; address < tops[j]; address += 0x1000) {
                CHECK(*PageOf(address) == PAGE_MAPPED); *PageOf(address) = PAGE_TAKEN;
            }
        }
        CHECK(MappedPages() == others * 4);
        // The page below each stack is a part of the range and is not mapped.
        for (int j = 0; pass == 1 && j < others; j++) CHECK(*PageOf(tops[j] - 0x5000) == PAGE_ABSENT);
    }
}
int main(void) {
    TestCoreEntry();
    TestStacks();
    Reset();
    g_space.PlatformData.Cr3PhysicalAddress = 0x100000000ULL;
    CHECK(__InitializeApplicationJumpSpace() == OS_ENOTSUPPORTED && g_maps == 0);
    Reset(); g_failPhysical = 1;
    CHECK(__InitializeApplicationJumpSpace() == OS_EOOM && g_freed == 0);
    Reset(); g_page = 0;
    CHECK(__InitializeApplicationJumpSpace() == OS_ENOTSUPPORTED && g_freed == 1);
    Reset(); g_failPool = 1;
    CHECK(__InitializeApplicationJumpSpace() == OS_EOOM && g_freed == 1 && g_stackMaps == 0);
    CHECK(strstr(g_error, "no addresses are left for the stacks of 3 cores") != NULL);
    // A stack that cannot be mapped takes the ones before it back.
    for (int i = 1; i <= 3; i++) {
        Reset(); g_failStackAt = i;
        CHECK(__InitializeApplicationJumpSpace() == OS_EOOM && g_freed == 1 && g_maps == 0);
        CHECK(MappedPages() == 0 && g_poolLength == 0);
    }
    Reset(); g_failMap = 1;
    ArchProcessorStartCore((SystemCpuCore_t*)1);
    CHECK(g_jumpSpace == 0 && g_freed == 1 && MappedPages() == 0 && g_poolLength == 0 && g_sipis == 0);
    g_failMap = 0; g_zeroingPages = 0;
    ArchProcessorStartCore((SystemCpuCore_t*)1);
    CHECK(g_jumpSpace == g_page && g_sipis == 1 && g_ipis == 1);
    uint64_t* parameters = (uint64_t*)(g_pageCopy + __GlbTramplineCode_length);
    CHECK(parameters[-1] == (uintptr_t)SmpApplicationCoreEntry);
    CHECK(parameters[-2] == 0x1000000 && parameters[-4] == 0x5000);
    CHECK(parameters[-3] == POOL_BLOCK + 0x5000);
    CHECK(g_pageCopy[0] == (char)0xFA && __GlbTramplineCode[63] == 0);
    Reset(); g_runningAfter = 15;
    ArchProcessorStartCore((SystemCpuCore_t*)1);
    CHECK(g_sipis == 2 && g_stalls == 15);
    Reset(); g_runningAfter = 2000;
    memset(g_steps, 0, sizeof(g_steps));
    ArchProcessorStartCore((SystemCpuCore_t*)1);
    CHECK(g_sipis == 2 && g_stalls == 1011 && g_jumpSpace == g_page && MappedPages() == 12);
    CHECK(strstr(g_error, "core 3 did not complete startup") != NULL);
    Reset(); g_failZeroing = 1; memset(g_steps, 0, sizeof(g_steps));
    ArchProcessorStartCore((SystemCpuCore_t*)1);
    CHECK(g_ipis == 0 && g_sipis == 0 && g_maps == 0);
    CHECK(strstr(g_error, "failed to prepare core 3 for zeroing pages") != NULL);
    Reset(); g_failSipi = 1;
    ArchProcessorStartCore((SystemCpuCore_t*)1);
    CHECK(g_sipis == 1 && g_stalls == 1 && MappedPages() == 12);
    Reset();
    puts("SMP start stacks: 2, 17, 18, 64 and 256 cores, claimed at the same moment, with a page below each");
    puts("SMP trampoline: low-page mapping, trailer, allocation failures, retry and bounded waits passed");
    puts("SMP entry: a core starts, and one without the register groups of the boot core halts");
    return 0;
}
