#ifdef INTERRUPT_WINDOWS_HOST_TEST
#undef mb
#define mb() atomic_thread_fence(memory_order_seq_cst)
#endif
#include <os/types/interrupt_group.h>
#include <os/types/interrupt_controller.h>
#include <os/barrier.h>
// INTERRUPT_TEST_TABLE_SIZE models another architecture's table size on the
// host, as arm64-kernel/mip_test.c does: 2048 is generic AArch64, where
// indices 256 and up live in leaves that the table allocates.
#ifdef INTERRUPT_TEST_TABLE_SIZE
#include <arch/platform.h>
#undef MAX_SUPPORTED_INTERRUPTS
#define MAX_SUPPORTED_INTERRUPTS INTERRUPT_TEST_TABLE_SIZE
#endif
// interrupt_table_test.py swaps in mutated copies of the resources, core,
// controller, chain, group, and priv sources.
#ifndef RESOURCES_SOURCE
#define RESOURCES_SOURCE "../kernel/interrupts/resources/resources.c"
#endif
#ifndef CORE_TABLE_SOURCE
#define CORE_TABLE_SOURCE "../kernel/interrupts/core/table.c"
#endif
#ifndef CORE_ONESHOT_SOURCE
#define CORE_ONESHOT_SOURCE "../kernel/interrupts/core/oneshot.c"
#endif
#ifndef CORE_LIFECYCLE_SOURCE
#define CORE_LIFECYCLE_SOURCE "../kernel/interrupts/core/lifecycle.c"
#endif
#ifndef CORE_DISPATCH_SOURCE
#define CORE_DISPATCH_SOURCE "../kernel/interrupts/core/dispatch.c"
#endif
#include RESOURCES_SOURCE
#include CORE_TABLE_SOURCE
#include CORE_ONESHOT_SOURCE
#include CORE_LIFECYCLE_SOURCE
#include CORE_DISPATCH_SOURCE
#include "../librt/libds/sparse_array.c"
// interrupt_table_test.py also swaps in mutated copies of chain.c.
#ifndef CHAIN_SOURCE
#define CHAIN_SOURCE "../kernel/interrupts/chain/chain.c"
#endif
#include CHAIN_SOURCE
// interrupt_table_test.py also swaps in mutated copies of the controller files.
#ifndef CONTROLLER_LINE_SOURCE
#define CONTROLLER_LINE_SOURCE "../kernel/interrupts/controller/line.c"
#endif
#ifndef CONTROLLER_MESSAGE_SOURCE
#define CONTROLLER_MESSAGE_SOURCE "../kernel/interrupts/controller/message.c"
#endif
#ifndef CONTROLLER_ROUTING_SOURCE
#define CONTROLLER_ROUTING_SOURCE "../kernel/interrupts/controller/routing.c"
#endif
#include CONTROLLER_LINE_SOURCE
#include CONTROLLER_MESSAGE_SOURCE
#include CONTROLLER_ROUTING_SOURCE
#ifndef INIT_SOURCE
#define INIT_SOURCE "../kernel/interrupts/init.c"
#endif
#include INIT_SOURCE
#ifndef GROUP_SOURCE
#define GROUP_SOURCE "../kernel/interrupts/group/group.c"
#endif
#ifndef GROUP_BUS_SOURCE
#define GROUP_BUS_SOURCE "../kernel/interrupts/group/bus.c"
#endif
#ifndef GROUP_REAP_SOURCE
#define GROUP_REAP_SOURCE "../kernel/interrupts/group/reap.c"
#endif
#include GROUP_SOURCE
#include GROUP_BUS_SOURCE
#include GROUP_REAP_SOURCE
// interrupt_table_test.py also swaps in mutated copies of priv.c.
#ifndef PRIV_SOURCE
#define PRIV_SOURCE "../kernel/api/priv.c"
#endif
#include PRIV_SOURCE
#include "../kernel/sync/userevent.c"
#include <stdio.h>
#include <stdarg.h>
#include <os/device.h>
#include <stdlib.h>

#define CHECK(value) do { if (!(value)) { printf("line %d: %s\n", __LINE__, #value); exit(1); } } while (0)

// Test fixed INTx and the kernel vector backend here. pci_msi_ddk_test.c covers
// PCI RPC programming with the service's configuration engine.
static oserr_t __NativeTestIoctl(uuid_t device, enum OSIOCtlRequest request, void* buffer, size_t length);
oserr_t OSDeviceIOCtl(uuid_t device, enum OSIOCtlRequest request, void* buffer, size_t length)
{
    return __NativeTestIoctl(device, request, buffer, length);
}

static _Atomic(unsigned int) g_liveDescriptors;
static unsigned int g_registryAllocations;
// Capabilities of the calling process. A check passes only when every
// requested bit is held, as in the kernel. Tests lower the set to model a
// driver, and set it back to CAPABILITY_ALL when they are done.
static Capabilities_t g_callerCapabilities = CAPABILITY_ALL;
// The capabilities of a driver manifest that lists deviceio-access and
// interrupt-control.
#define __TEST_DRIVER_CAPABILITIES (CAPABILITY_DEVICEIO_ACCESS | CAPABILITY_INTERRUPT_CONTROL)
static uuid_t       g_testMessageDomain;
static unsigned int g_liveMappings;
static unsigned int g_liveIo;
static unsigned int g_cloneCalls;
static unsigned int g_ioCalls;
static unsigned int g_failClone;
static unsigned int g_failIo;
static int          g_failAllocation;
static int          g_failResolve;
static int          g_failConfigure;
static int          g_holdReader;
static int          g_active;
static unsigned int g_enableCalls;
static unsigned int g_disableCalls;
static int          g_failUnmap;
static unsigned int g_yields;
static unsigned int g_handlerCalls;
static unsigned int g_ackCalls;
static int          g_failCopy;
static int          g_failCopyOut;
static void*        g_failCopyAddress;
static int          g_failSyscall = -1;
static uuid_t       g_updateProbe = UUID_INVALID;
static const uuid_t g_testIndex = 64;
static uuid_t       g_testResolveIndex = g_testIndex;
static uint32_t     g_messageVectors;
static unsigned int g_failEnableCall;
static int          g_dispatchOnConfigure;
// The test line's delivery bit (interrupt_oneshot_test.inc): set by an enable
// and by the Unmask operation of its line controller, cleared by a disable and
// by the Mask operation.
static int          g_lineOpen;
static _Atomic(unsigned int) g_allocationCalls;
static unsigned int g_failAllocationCall;
static int          g_failIoMap;
static uintptr_t    g_expectedIoUnmap;
static size_t       g_expectedIoLength;
static int          g_captureDiagnostics;
static const char*  g_expectedDiagnostic;
static enum OSSysLogLevel g_expectedDiagnosticLevel;
static unsigned int g_matchingDiagnostics;
static char         g_lastMatch[512];
static unsigned int g_problemDiagnostics;
static unsigned int g_traceDiagnostics;
static unsigned int g_allDiagnostics;

static SystemMachine_t g_testMachine;

// Enables or disables an interrupt of the model. The message controllers of the
// tests and the line controllers (__TestLineSetEnabled) all come here.
static oserr_t __TestConfigure(const InterruptControllerResource_t* interrupt, int enable);

oserr_t InitializeInterruptTable(void) { return OS_EOK; }
void InitializeInterruptHandlers(void) { }
static uint32_t
__TestMessageCapacity(
    _In_ void* context)
{
    (void)context;
    return g_messageVectors;
}

static oserr_t
__TestMessageAllocateOrdinal(
    _In_    void*                          context,
    _In_    uint32_t                       ordinal,
    _InOut_ InterruptControllerResource_t* resource)
{
    (void)context;
    if (ordinal >= g_messageVectors) {
        return OS_EINVALPARAMS;
    }
    resource->TableIndex = 224 + ordinal;
    resource->Line = (int)resource->TableIndex;
    resource->Message.Address = 0xFEE02000;
    resource->Message.Data = (uint32_t)resource->Line;
    return OS_EOK;
}

static oserr_t
__TestMessageSetEnabled(
    _In_ void*                                context,
    _In_ const InterruptControllerResource_t* resource,
    _In_ int                                  enable)
{
    (void)context;
    return __TestConfigure(resource, enable);
}

static oserr_t
__TestMessageRelease(
    _In_ void*                                context,
    _In_ const InterruptControllerResource_t* resource,
    _In_ int                                  retire)
{
    (void)context;
    (void)resource;
    (void)retire;
    return OS_EOK;
}

oserr_t
ArchInterruptInitialize(void)
{
    const InterruptMessageControllerIdentity_t source = {
        .Version = 1,
        .Kind = InterruptMessageControllerKindPlatform
    };
    const struct InterruptMessageBackend backend = {
        .Operations = {
            .Capacity = __TestMessageCapacity,
            .AllocateOrdinal = __TestMessageAllocateOrdinal,
            .SetEnabled = __TestMessageSetEnabled,
            .Release = __TestMessageRelease
        }
    };
    uuid_t controllerId;

    if (g_messageVectors == 0) {
        return OS_EOK;
    }
    return CreateInterruptMessageController(&source, &backend, &controllerId);
}
void ArchProcessorHalt(void) { abort(); }

SystemMachine_t*
GetMachine(void)
{
    return &g_testMachine;
}

void
LogAppendMessage(
    enum OSSysLogLevel level,
    const char* format, ...)
{
    char    message[512];
    va_list arguments;

    if (!g_captureDiagnostics) {
        return;
    }
    g_allDiagnostics++;
    if (level == OSSYSLOGLEVEL_WARNING || level == OSSYSLOGLEVEL_ERROR) {
        g_problemDiagnostics++;
    }
    if (level == OSSYSLOGLEVEL_TRACE) {
        g_traceDiagnostics++;
    }
    va_start(arguments, format);
    vsnprintf(message, sizeof(message), format, arguments);
    va_end(arguments);
    if (g_expectedDiagnostic != NULL && level == g_expectedDiagnosticLevel &&
        strstr(message, g_expectedDiagnostic) != NULL) {
        g_matchingDiagnostics++;
        memcpy(g_lastMatch, message, sizeof(message));
    }
}

void OSSysLogWrite(enum OSSysLogLevel level, const char* format, ...)
{
    char message[512];
    va_list args;
    va_start(args, format);
    vsnprintf(message, sizeof(message), format, args);
    va_end(args);
    LogAppendMessage(level, "%s", message);
}

static void
__CaptureDiagnostics(
    _In_ const char*         expected,
    _In_ enum OSSysLogLevel level)
{
    g_expectedDiagnostic = expected;
    g_expectedDiagnosticLevel = level;
    g_matchingDiagnostics = 0;
    g_problemDiagnostics = 0;
    g_traceDiagnostics = 0;
    g_allDiagnostics = 0;
    g_captureDiagnostics = 1;
}

void*
kmalloc(size_t size)
{
    void* allocation;

    if (++g_allocationCalls == g_failAllocationCall || g_failAllocation) {
        return NULL;
    }
    allocation = malloc(size);
    CHECK(allocation != NULL);
    g_liveDescriptors++;
    return allocation;
}

void
kfree(void* allocation)
{
    CHECK(g_liveDescriptors > 0);
    g_liveDescriptors--;
    free(allocation);
}

static _Atomic(unsigned int) g_spinlocksHeld;

// Set by a test to run each time the interrupt table lock is taken, with the
// lock held. Models a handler that starts on another CPU at that moment.
static void (*g_tableLockAction)(void);
// Runs when the table lock is dropped, which turns interrupts on again. An
// interrupt that became pending under the lock is taken there.
static void (*g_tableUnlockAction)(void);

void
SpinlockAcquireIrq(Spinlock_t* lock)
{
    while (atomic_exchange(&lock->Current, 1) != 0) { }
    g_spinlocksHeld++;
    if (lock == &g_interruptTableLock && g_tableLockAction != NULL) {
        g_tableLockAction();
    }
}

void
SpinlockReleaseIrq(Spinlock_t* lock)
{
    CHECK(atomic_load(&lock->Current) == 1);
    CHECK(g_spinlocksHeld > 0);
    g_spinlocksHeld--;
    atomic_store(&lock->Current, 0);
    if (lock == &g_interruptTableLock && g_tableUnlockAction != NULL) {
        g_tableUnlockAction();
    }
}

// libds allocation hooks, used only for interrupt table leaves. A leaf may be
// allocated only before the table lock is taken and never while an
// interrupt is being handled (g_active is set by CpuCoreEnterInterrupt).
// Leaves stay until the process ends, so they are not counted as live
// descriptors.
static errno_t      g_errno;
static unsigned int g_leafAllocations;
static int          g_failLeafAllocation;

// The test builds against Vali's errno.h. Kernel builds keep one global
// errno, so this does the same.
errno_t*
__errno(void)
{
    return &g_errno;
}

void*
dsalloc(size_t size)
{
    void* leaf;

    CHECK(g_spinlocksHeld == 0);
    CHECK(!g_active);
    if (g_failLeafAllocation) {
        return NULL;
    }
    leaf = malloc(size);
    CHECK(leaf != NULL);
    g_leafAllocations++;
    return leaf;
}

void
dsfree(void* leaf)
{
    // Only a reserve that loses a race frees a leaf. This test is single
    // threaded, so that never happens.
    CHECK(!"interrupt table leaf freed");
    free(leaf);
}

// Builds the interrupt table before any test runs, as SystemInterruptsInitialize
// does during boot. The mip and bcm2711 tests include this file and reserve
// interrupts from their own main, so a constructor is used rather than a call
// from main.
__attribute__((constructor)) static void
__ConstructInterruptTable(void)
{
    if (InterruptTableConstruct() != OS_EOK) {
        abort();
    }
}

// Table entry at index, or a zeroed entry when its leaf does not exist. The
// kernel treats a missing leaf the same way. Tests only read the result.
static InterruptTableEntry_t g_emptyTableEntry;

static InterruptTableEntry_t*
__TableEntry(
    uuid_t index)
{
    InterruptTableEntry_t* slot = sparse_array_lookup(&g_interruptTable, index);

    return slot != NULL ? slot : &g_emptyTableEntry;
}

uuid_t
ThreadCurrentHandle(void)
{
    return 1;
}

// Set by a test to model another thread that finishes a group or callback
// update (Updating) while the cleanup after a process waits for it.
static void (*g_yieldAction)(void);
static unsigned int g_updateYields;

void
ArchThreadYield(void)
{
    void (*action)(void) = g_yieldAction;

    if (action != NULL) {
        g_yieldAction = NULL;
        g_updateYields++;
        action();
        return;
    }

    // Model another CPU finishing the reader that disable must wait for.
    CHECK(g_holdReader);
    CHECK(g_liveMappings > 0);
    g_holdReader = 0;
    g_yields++;
    InterruptReadExit();
}

SystemCpuCore_t*
CpuCoreCurrent(void)
{
    return NULL;
}

SystemCpuState_t
CpuCoreState(
    SystemCpuCore_t* core)
{
    (void)core;
    return g_active ? CpuStateInterruptActive : 0;
}

static uuid_t       g_currentSpace = 2;
static uuid_t       g_processPrincipal;
static DeviceIo_t   g_completionIo;
static unsigned int g_completionAcks;
static unsigned int g_completionReads;
static unsigned int g_completionHandlerBefore;
static unsigned int g_completionParentBefore;
static int          g_identityClone;

// Clones the fake has handed out. Unmap must use the returned address and the
// length that was cloned, because the kernel rounds both out to whole pages.
struct __TestClone {
    vaddr_t Address;
    size_t  Length;
};
static struct __TestClone g_clones[16];

oserr_t
CapabilityVerify(
    _In_ Capabilities_t capabilities)
{
    CHECK(capabilities == CAPABILITY_INTERRUPT_CONTROL || capabilities == CAPABILITY_INTERRUPT_HOST ||
        capabilities == CAPABILITY_DEVICEIO_ACCESS || capabilities == CAPABILITY_DEVICEIO_MANAGEMENT);
    if ((g_callerCapabilities & capabilities) != capabilities) {
        return OS_EPERMISSIONS;
    }
    return OS_EOK;
}

oserr_t
CapabilityGrant(
    _In_ Capabilities_t capabilities,
    _In_ uuid_t         memorySpaceHandle)
{
    abort();
}

uuid_t
GetCurrentMemorySpaceHandle(void)
{
    return g_currentSpace;
}

MSContextSecurity_t*
MemorySpaceGetSecurityContext(void)
{
    static _Thread_local MSContextSecurity_t security;
    security.GlobalHandleID = g_processPrincipal != 0 ? g_processPrincipal : g_currentSpace;
    return &security;
}

static void* __LookupTestEventHandle(uuid_t handle);

void*
LookupGlobalHandle(
    _In_ uuid_t       globalHandleID,
    _In_ HandleType_t type)
{
    // Only events are looked up. Nothing in the interrupt layer asks whether
    // a process is still alive.
    CHECK(type == HandleTypeUserEvent);
    return __LookupTestEventHandle(globalHandleID);
}

MemorySpace_t*
GetCurrentMemorySpace(void)
{
    return NULL;
}

size_t
GetMemorySpacePageSize(void)
{
    return 4096;
}

oserr_t
MemorySpaceCloneMapping(
    MemorySpace_t* sourceSpace,
    MemorySpace_t* destinationSpace,
    vaddr_t sourceAddress,
    vaddr_t* destinationAddress,
    size_t length,
    unsigned int memoryFlags,
    unsigned int placementFlags)
{
    (void)sourceSpace;
    (void)destinationSpace;
    (void)sourceAddress;
    (void)length;
    (void)memoryFlags;
    (void)placementFlags;
    if (g_updateProbe != UUID_INVALID) {
        CHECK(InterruptSetEnabled(g_updateProbe, 1) == OS_EBUSY);
        CHECK(InterruptUnregister(g_updateProbe) == OS_EBUSY);
    }
    if (++g_cloneCalls == g_failClone) {
        return OS_EUNKNOWN;
    }
    // The clone keeps the page offset of the source address.
    *destinationAddress = g_identityClone ? sourceAddress : g_cloneCalls * 4096 + sourceAddress % 4096;
    for (size_t i = 0; i < sizeof(g_clones) / sizeof(g_clones[0]); i++) {
        if (g_clones[i].Address == 0) {
            g_clones[i] = (struct __TestClone) { *destinationAddress, length };
            break;
        }
    }
    g_liveMappings++;
    return OS_EOK;
}

oserr_t
MemorySpaceUnmap(
    MemorySpace_t* memorySpace,
    vaddr_t address,
    size_t size)
{
    (void)memorySpace;
    CHECK(address != 0 && size != 0 && g_liveMappings > 0);
    if (g_expectedIoUnmap != 0) {
        CHECK(address == g_expectedIoUnmap && size == g_expectedIoLength);
        g_expectedIoUnmap = 0;
    }
    if (g_failUnmap) {
        return OS_EUNKNOWN;
    }
    for (size_t i = 0; i < sizeof(g_clones) / sizeof(g_clones[0]); i++) {
        if (g_clones[i].Address == address) {
            CHECK(size == g_clones[i].Length);
            g_clones[i] = (struct __TestClone) { 0 };
            break;
        }
    }
    g_liveMappings--;
    return OS_EOK;
}

oserr_t
MapSystemDeviceIo(uuid_t id, size_t offset, size_t length, uintptr_t* mapping)
{
    CHECK(id == 77 && offset == 0x128 && length == 64);
    if (g_failIoMap) {
        return OS_EOOM;
    }
    *mapping = 0x8128;
    g_liveMappings++;
    return OS_EOK;
}

static void
__TestIoMapSyscall(void)
{
    uintptr_t mapping = 0;

    CHECK(ScIoSpaceMap(77, 0x128, 64, NULL) == OS_EINVALPARAMS);
    g_failIoMap = 1;
    CHECK(ScIoSpaceMap(77, 0x128, 64, &mapping) == OS_EOOM && mapping == 0);
    g_failIoMap = 0;
    g_failCopyOut = 1;
    g_expectedIoUnmap = 0x8000;
    g_expectedIoLength = 0x168;
    CHECK(ScIoSpaceMap(77, 0x128, 64, &mapping) != OS_EOK);
    CHECK(g_expectedIoUnmap == 0 && g_liveMappings == 0 && mapping == 0);
    g_failCopyOut = 0;
    CHECK(ScIoSpaceMap(77, 0x128, 64, &mapping) == OS_EOK && mapping == 0x8128);
    CHECK(MemorySpaceUnmap(NULL, mapping - 0x128, 0x168) == OS_EOK);
    puts("MMIO mapping syscall: invalid output, map failure and copyout rollback passed");
}

oserr_t
CreateKernelSystemDeviceIo(
    DeviceIo_t* source,
    DeviceIo_t** destination)
{
    if (++g_ioCalls == g_failIo) {
        return OS_EUNKNOWN;
    }
    *destination = source->Id == 900 ? &g_completionIo : source;
    g_liveIo++;
    return OS_EOK;
}

oserr_t
ReleaseKernelSystemDeviceIo(DeviceIo_t* resource)
{
    CHECK(resource != NULL && g_liveIo > 0);
    g_liveIo--;
    return OS_EOK;
}

// The line that the architecture moves the next reservations to, as a MADT
// interrupt source override does on x86, or INTERRUPT_NONE to keep the line.
static int g_resolvedLine = INTERRUPT_NONE;

oserr_t
ArchInterruptResolve(
    InterruptDescriptor_t* interrupt,
    unsigned int flags,
    uuid_t* tableIndex)
{
    CHECK(!(flags & INTERRUPT_MSI));
    if (g_resolvedLine != INTERRUPT_NONE) {
        interrupt->Line = g_resolvedLine;
    }
    *tableIndex = g_testResolveIndex;
    return g_failResolve ? OS_EUNKNOWN : OS_EOK;
}

// Model of the ArchInterruptValidateFixedLine architecture hook. The production
// versions live in kernel/arch, and need that architecture's headers, so the
// test copies their rules. GIC: classic SPIs 32..1019 and extended SPIs
// 4096..5119 (AArch64). X86: every line with a physical vector, 0 to 95
// (kernel/arch/x86/interrupts/api.c). Refused: an architecture without fixed
// device lines, which refuses every line with OS_ENOTSUPPORTED.
enum __TestFixedLineRule {
    TestFixedLineRefused,
    TestFixedLineGic,
    TestFixedLineX86
};
static enum __TestFixedLineRule g_fixedLineRule = TestFixedLineRefused;

oserr_t
ArchInterruptValidateFixedLine(
    int line)
{
    if (g_fixedLineRule == TestFixedLineGic) {
        return (line >= 32 && line < 1020) || (line >= 4096 && line < 5120) ? OS_EOK : OS_EINVALPARAMS;
    }
    if (g_fixedLineRule == TestFixedLineX86) {
        return line >= 0 && line < 0x60 ? OS_EOK : OS_EINVALPARAMS;
    }
    return OS_ENOTSUPPORTED;
}

// Model of the ArchInterruptResolveGsiv architecture hook, for the rule in
// force. The production versions live in kernel/arch and are tested on their
// own by interrupt_gsiv_test.py. GIC: the line is the GSIV, an SPI with a
// table slot (the test's GIC has g_extendedSlots extended SPIs), and active
// low is refused. X86 and Refused: an ISA IRQ with an override moves to the
// override's GSI. The test has one override, IRQ 0 to GSI 2.
static unsigned int g_extendedSlots = 1024;
static unsigned int g_gsivHookCalls;

oserr_t
ArchInterruptResolveGsiv(
    uint32_t     gsiv,
    unsigned int acpiFlags,
    int*         lineOut)
{
    g_gsivHookCalls++;
    if (g_fixedLineRule == TestFixedLineGic) {
        if (!((gsiv >= 32 && gsiv < 1020) || (gsiv >= 4096 && gsiv - 4096 < g_extendedSlots))) {
            return OS_EINVALPARAMS;
        }
        if (acpiFlags & INTERRUPT_ACPICONFORM_POLARITY) {
            return OS_ENOTSUPPORTED;
        }
        *lineOut = (int)gsiv;
        return OS_EOK;
    }
    if (gsiv == 0) {
        *lineOut = 2;
        return OS_EOK;
    }
    *lineOut = (int)gsiv;
    return OS_EOK;
}

static oserr_t
__TestConfigure(
    const InterruptControllerResource_t* interrupt,
    int enable)
{
    CHECK(enable == 0 || enable == 1);
    if (enable) {
#ifdef INTERRUPT_MIP_HOST_TEST
        CHECK(interrupt->TableIndex >= 32 && interrupt->TableIndex < 1020);
#else
    CHECK(interrupt->TableIndex == g_testResolveIndex || (interrupt->Flags & INTERRUPT_MSI));
#endif
        g_enableCalls++;
        if (g_dispatchOnConfigure) {
            unsigned int calls = g_handlerCalls;
            InterruptHandle(NULL, interrupt->TableIndex);
            CHECK(g_handlerCalls == calls);
        }
        if (g_enableCalls == g_failEnableCall) {
            return OS_EUNKNOWN;
        }
    } else {
        g_disableCalls++;
    }
    if (g_failConfigure) {
        return OS_EUNKNOWN;
    }
    if (interrupt->TableIndex == g_testResolveIndex) {
        g_lineOpen = enable;
    }
    return OS_EOK;
}

// The operations of every line controller in these tests. The one-shot ones are
// in interrupt_oneshot_test.inc. Each checks that it gets the context of its
// controller and a line of its controller.
#define __TEST_LINE_CONTROLLER 70

static int g_testLineContext;

static void
__CheckLineCall(
    void*                                context,
    const InterruptControllerResource_t* resource)
{
    const SystemInterruptLineController_t* line = &resource->Controller->Line;

    CHECK(context == &g_testLineContext && resource->Controller->Type == SystemInterruptControllerLine);
    CHECK(!(resource->Flags & (INTERRUPT_SOFT | INTERRUPT_MSI)));
    CHECK(resource->Line >= line->InterruptLineBase && resource->Line - line->InterruptLineBase < line->NumberOfInterruptLines);
}

static oserr_t
__TestLineSetEnabled(
    void*                                context,
    const InterruptControllerResource_t* resource,
    int                                  enable)
{
    __CheckLineCall(context, resource);
    return __TestConfigure(resource, enable);
}

static oserr_t __TestLineCheckOneShot(void* context, const InterruptControllerResource_t* resource);
static void __TestLineMask(void* context, const InterruptControllerResource_t* resource);
static void __TestLineUnmask(void* context, const InterruptControllerResource_t* resource);

static const struct InterruptLineOperations g_testLineOperations = {
    .SetEnabled   = __TestLineSetEnabled,
    .CheckOneShot = __TestLineCheckOneShot,
    .Mask         = __TestLineMask,
    .Unmask       = __TestLineUnmask
};

static oserr_t
__CreateLineController(
    uuid_t id,
    int    firstLine,
    int    lineCount)
{
    return CreateInterruptController(id, firstLine, lineCount, &g_testLineOperations, &g_testLineContext);
}

// The controller of the test lines for the cases that need no particular one.
// The cases that create controllers of their own run without it. Production
// controllers are never removed.
static void
__AddTestLines(
    int firstLine,
    int lineCount)
{
    CHECK(__CreateLineController(__TEST_LINE_CONTROLLER, firstLine, lineCount) == OS_EOK);
    g_registryAllocations++;
}

static void
__RemoveTestLines(void)
{
    SystemInterruptController_t** link = &g_interruptControllers;
    SystemInterruptController_t*  controller;

    while (*link != NULL && ((*link)->Type != SystemInterruptControllerLine || (*link)->Id != __TEST_LINE_CONTROLLER)) {
        link = &(*link)->Link;
    }
    controller = *link;
    CHECK(controller != NULL);
    *link = controller->Link;
    kfree(controller);
    g_registryAllocations--;
}

static void
__CheckEmpty(void)
{
    CHECK(atomic_load(&__TableEntry(g_testIndex)->Descriptor) == NULL);
    CHECK(__TableEntry(g_testIndex)->Penalty == 0);
    CHECK(__TableEntry(g_testIndex)->EnabledCount == 0);
    CHECK(__TableEntry(g_testIndex)->Sharable == 0);
    CHECK(atomic_load(&__TableEntry(g_testIndex)->OneShot) == 0);
    CHECK(atomic_load(&__TableEntry(g_testIndex)->HoldState) == __HOLD_IDLE);
    CHECK(g_retiredInterrupts == NULL);
    CHECK(g_liveDescriptors == g_registryAllocations + 0 && g_liveMappings == 0 && g_liveIo == 0);
}

static void
__TestRegistration(void)
{
    DeviceIo_t         io = {0};
    InterruptDescriptor_t  interrupt = {0};
    SystemInterrupt_t* existing;
    uuid_t             id;

    interrupt.Line = g_testIndex;
    interrupt.ResourceTable.Handler = (InterruptHandler_t)(uintptr_t)0x1003;
    interrupt.ResourceTable.IoResources[0] = &io;
    interrupt.ResourceTable.IoResources[1] = &io;
    interrupt.ResourceTable.MemoryResources[0].Address = 0x2005;
    interrupt.ResourceTable.MemoryResources[0].Length = 128;
    interrupt.ResourceTable.MemoryResources[1].Address = 0x3007;
    interrupt.ResourceTable.MemoryResources[1].Length = 256;

    CHECK(InterruptRegister(NULL, 0) == UUID_INVALID);
    g_failAllocation = 1;
    CHECK(InterruptRegister(&interrupt, 0) == UUID_INVALID);
    g_failAllocation = 0;
    g_failResolve = 1;
    CHECK(InterruptRegister(&interrupt, 0) == UUID_INVALID);
    g_failResolve = 0;
    __CheckEmpty();

    for (unsigned int failure = 1; failure <= 3; failure++) {
        g_cloneCalls = g_ioCalls = 0;
        g_failClone = failure;
        CHECK(InterruptRegister(&interrupt, 0) == UUID_INVALID);
        __CheckEmpty();
    }
    g_failClone = 0;
    for (unsigned int failure = 1; failure <= 2; failure++) {
        g_cloneCalls = g_ioCalls = 0;
        g_failIo = failure;
        CHECK(InterruptRegister(&interrupt, 0) == UUID_INVALID);
        __CheckEmpty();
    }
    g_failIo = 0;

    g_failConfigure = 1;
    CHECK(InterruptRegister(&interrupt, INTERRUPT_EXCLUSIVE) == UUID_INVALID);
    __CheckEmpty();
    g_failConfigure = 0;

    id = InterruptRegister(&interrupt, INTERRUPT_KERNEL);
    CHECK(id != UUID_INVALID);
    existing = atomic_load(&__TableEntry(g_testIndex)->Descriptor);
    CHECK(existing != NULL && existing->Id == id);
    CHECK(InterruptRegister(&interrupt, INTERRUPT_EXCLUSIVE) == UUID_INVALID);
    CHECK(InterruptUnregister(id) == OS_EOK);
    __CheckEmpty();

    id = InterruptRegister(&interrupt, INTERRUPT_KERNEL | INTERRUPT_EXCLUSIVE);
    CHECK(id != UUID_INVALID);
    CHECK(InterruptRegister(&interrupt, 0) == UUID_INVALID);
    CHECK(InterruptUnregister(id) == OS_EOK);
    __CheckEmpty();

    id = InterruptRegister(&interrupt, 0);
    CHECK(id != UUID_INVALID);
    existing = atomic_load(&__TableEntry(g_testIndex)->Descriptor);
    CHECK(existing != NULL && existing->Owner == 2);
    // Kernel copies keep the page offset that the clone returns, without adding it twice.
    CHECK((uintptr_t)existing->KernelResources.Handler % 4096 == 0x003);
    CHECK(existing->KernelResources.MemoryResources[0].Address % 4096 == 0x005);
    CHECK(existing->KernelResources.MemoryResources[0].Length == 128);
    CHECK(existing->KernelResources.MemoryResources[1].Address % 4096 == 0x007);
    CHECK(existing->KernelResources.MemoryResources[1].Length == 256);
    g_currentSpace = 3;
    CHECK(InterruptUnregister(id) == OS_ENOENT);
    CHECK(atomic_load(&__TableEntry(g_testIndex)->Descriptor) == existing);
    g_currentSpace = 2;
    CHECK(InterruptUnregister(id) == OS_EOK);
    __CheckEmpty();

    interrupt.Line = 17;
    id = InterruptRegister(&interrupt, 0);
    CHECK(id != UUID_INVALID);
    existing = atomic_load(&__TableEntry(g_testIndex)->Descriptor);
    CHECK(existing != NULL && LOWORD(existing->Id) == g_testIndex);
    CHECK(existing->Routing.Source == 17);
    CHECK(InterruptUnregister(id) == OS_EOK);
    __CheckEmpty();

    puts("Interrupt registration: failure returns, resource cleanup, shared-line rollback and reader lifetime passed");
}
/** Exercises dispatch, not just flags, so disabled handlers cannot slip through. */
void CpuCoreEnterInterrupt(Context_t* context)
{
    (void)context;
    g_active = 1;
}
Context_t* CpuCoreExitInterrupt(Context_t* context)
{
    g_active = 0;
    return context;
}
void ArchInterruptAcknowledge(int source, uint32_t index)
{
    (void)source;
#ifdef INTERRUPT_MIP_HOST_TEST
    CHECK(index >= 32 && index < MAX_SUPPORTED_INTERRUPTS);
#else
    // 160 to 179 are the slots of the LateWrites test controllers.
    CHECK(index == g_testResolveIndex || index == 200 || (index >= 160 && index < 180) ||
          (index >= 224 && index < 240));
#endif
    if (index >= 224 && index < 240) {
        CHECK(source == INTERRUPT_NONE);
    }
    g_ackCalls++;
}
static oserr_t __CompletionWrite(DeviceIo_t* io, size_t offset, size_t value, size_t width)
{
    CHECK(io == &g_completionIo && offset == 24 && value == 0x5a && width == 4);
    CHECK(g_handlerCalls == g_completionHandlerBefore + 1);
    CHECK(g_ackCalls == g_completionParentBefore);
    g_completionAcks++;
    return OS_EOK;
}
static size_t __CompletionRead(DeviceIo_t* io, size_t offset, size_t width)
{
    CHECK(io == &g_completionIo && offset == 28 && width == 4);
    CHECK(g_completionAcks == g_completionReads + 1);
    g_completionReads++;
    return 0;
}
InterruptFunctionTable_t* GetFastInterruptTable(void)
{
    static InterruptFunctionTable_t functions = {
        .ReadIoSpace = __CompletionRead,
        .WriteIoSpace = __CompletionWrite,
        .EventSignal = UserEventSignal
    };
    return &functions;
}

static irqstatus_t
__CountHandler(InterruptFunctionTable_t* table, void* context)
{
    (void)table;
    (void)context;
    g_handlerCalls++;
    return IRQSTATUS_NOT_HANDLED;
}

/** Checks the actual userspace-copy boundary while keeping addresses host-local. */
static oserr_t
__CopyInterruptUser(void* user, void* kernel, size_t length, bool toUser)
{
    if (g_failCopy || user == g_failCopyAddress || (toUser && g_failCopyOut)) {
        return OS_EINVALPARAMS;
    }
    memcpy(toUser ? user : kernel, toUser ? kernel : user, length);
    return OS_EOK;
}

oserr_t
MemorySpaceCopyFromUser(
    _Out_ void*       kernelBuffer,
    _In_  const void* userBuffer,
    _In_  size_t      length)
{
    return __CopyInterruptUser((void*)userBuffer, kernelBuffer, length, false);
}

oserr_t
MemorySpaceCopyToUser(
    _Out_ void*       userBuffer,
    _In_  const void* kernelBuffer,
    _In_  size_t      length)
{
    return __CopyInterruptUser(userBuffer, (void*)kernelBuffer, length, true);
}

/** Replaces only the machine trap: the real DDK requests enter the real gate. */
#include <internal/_syscalls.h>

// The numbers of the interrupt system calls, taken from the generated
// wrappers in <internal/_syscalls.h>, so this dispatch follows syscalls.table.
// While the constants are defined, syscallN gives only its number.
#define syscall1(number, ...) (number)
#define syscall2(number, ...) (number)
#define syscall3(number, ...) (number)
enum __TestSyscall {
    __SC_INTERRUPT_ALLOCATE                     = Syscall_InterruptAllocate(0, 0),
    __SC_INTERRUPT_BIND                         = Syscall_InterruptBind(0, 0),
    __SC_INTERRUPT_ENABLE                       = Syscall_InterruptEnable(0),
    __SC_INTERRUPT_DISABLE                      = Syscall_InterruptDisable(0),
    __SC_INTERRUPT_LINE_SOURCE_RESOLVE          = Syscall_InterruptLineSourceResolve(0, 0),
    __SC_INTERRUPT_RELEASE                      = Syscall_InterruptRelease(0),
    __SC_INTERRUPT_GET_MESSAGE                  = Syscall_InterruptGetMessage(0, 0, 0),
    __SC_INTERRUPT_BUS_HANDLER_CREATE           = Syscall_InterruptBusHandlerCreate(0),
    __SC_INTERRUPT_BUS_HANDLER_BIND             = Syscall_InterruptBusHandlerBind(0, 0),
    __SC_INTERRUPT_BUS_HANDLER_RELEASE          = Syscall_InterruptBusHandlerRelease(0),
    __SC_INTERRUPT_BUS_ATTACH                   = Syscall_InterruptBusAttach(0),
    __SC_INTERRUPT_BUS_STATUS                   = Syscall_InterruptBusStatus(0, 0, 0),
    __SC_INTERRUPT_BUS_CLOSE                    = Syscall_InterruptBusClose(0, 0, 0),
    __SC_INTERRUPT_MESSAGE_CONTROLLER_RESOLVE   = Syscall_InterruptMessageControllerResolve(0, 0)
};
#undef syscall1
#undef syscall2
#undef syscall3

SCTYPE
syscall3(SCTYPE number, SCTYPE handle, SCTYPE index, SCTYPE output)
{
    if (number == g_failSyscall) {
        return OS_EUNKNOWN;
    }
    switch (number) {
        case __SC_INTERRUPT_GET_MESSAGE:
            return ScInterruptGetMessage(handle, index, (void*)(uintptr_t)output);
        case __SC_INTERRUPT_BUS_STATUS:
            return ScInterruptBusStatus(handle, index, output);
        case __SC_INTERRUPT_BUS_CLOSE:
            return ScInterruptBusClose(handle, index, output);
        default:
            CHECK(0);
            return OS_EINVALPARAMS;
    }
}

SCTYPE
syscall2(SCTYPE number, SCTYPE first, SCTYPE second)
{
    switch (number) {
        case __SC_INTERRUPT_LINE_SOURCE_RESOLVE:
            return ScInterruptLineSourceResolve((void*)(uintptr_t)first, (void*)(uintptr_t)second);
        case __SC_INTERRUPT_MESSAGE_CONTROLLER_RESOLVE:
            return ScInterruptMessageControllerResolve((void*)(uintptr_t)first, (void*)(uintptr_t)second);
        case __SC_INTERRUPT_ALLOCATE:
            return ScInterruptAllocate((void*)(uintptr_t)first, (void*)(uintptr_t)second);
        case __SC_INTERRUPT_BIND:
            return ScInterruptBind(first, (void*)(uintptr_t)second);
        case __SC_INTERRUPT_BUS_HANDLER_BIND:
            return ScInterruptBusHandlerBind(first, (void*)(uintptr_t)second);
        default:
            CHECK(0);
            return OS_EINVALPARAMS;
    }
}

/** Dispatch the dedicated traps so a wrong syscall number fails the DDK test. */
SCTYPE
syscall1(SCTYPE number, SCTYPE handle)
{
    if (number == g_failSyscall) {
        return OS_EUNKNOWN;
    }
    switch (number) {
        case __SC_INTERRUPT_ENABLE:
            return ScInterruptEnable(handle);
        case __SC_INTERRUPT_DISABLE:
            return ScInterruptDisable(handle);
        case __SC_INTERRUPT_RELEASE:
            return ScInterruptRelease(handle);
        case __SC_INTERRUPT_BUS_HANDLER_CREATE:
            return ScInterruptBusHandlerCreate((void*)(uintptr_t)handle);
        case __SC_INTERRUPT_BUS_HANDLER_RELEASE:
            return ScInterruptBusHandlerRelease(handle);
        case __SC_INTERRUPT_BUS_ATTACH:
            return ScInterruptBusAttach((void*)(uintptr_t)handle);
        default:
            CHECK(0);
            return OS_EINVALPARAMS;
    }
}
uuid_t GetNativeHandle(int descriptor) { return descriptor == 7 ? 77 : UUID_INVALID; }

static int g_failLocalAllocation;
static int g_localAllocationCalls;
static int g_localAllocations;

/** Track both local allocations so each malloc failure proves complete rollback. */
static void* __TestCalloc(size_t count, size_t size)
{
    void* result;
    if (++g_localAllocationCalls == g_failLocalAllocation) {
        return NULL;
    }
    result = calloc(count, size);
    CHECK(result != NULL);
    g_localAllocations++;
    return result;
}
static void __TestFree(void* value)
{
    if (value != NULL) {
        CHECK(g_localAllocations > 0);
        g_localAllocations--;
        free(value);
    }
}
#define calloc __TestCalloc
#define free __TestFree
// interrupt_table_test.py also swaps in mutated copies of libddk's interrupt.c.
#ifndef DDK_INTERRUPT_SOURCE
#define DDK_INTERRUPT_SOURCE "../librt/libddk/interrupts/interrupt.c"
#endif
#include DDK_INTERRUPT_SOURCE
#include "../librt/libddk/interrupts/pci.c"
#undef calloc
#undef free
#include "../librt/libddk/interrupts/bus.c"

/** Verify reservation, sharing, synchronization and ownership independently of DDK. */
static void
__TestLifecycle(void)
{
    InterruptDescriptor_t descriptor = {0};
    SystemInterrupt_t* entry;
    uuid_t first;
    uuid_t second;
    uuid_t rejected;
    unsigned int enables;
    unsigned int disables;
    unsigned int calls;

    descriptor.Line = g_testIndex;
    descriptor.ResourceTable.Handler = __CountHandler;
    enables = g_enableCalls;
    disables = g_disableCalls;
    CHECK(InterruptReserve(&descriptor, INTERRUPT_KERNEL, &first) == OS_EOK);
    CHECK(InterruptReserve(&descriptor, INTERRUPT_KERNEL, &second) == OS_EOK);
    CHECK(g_enableCalls == enables && g_disableCalls == disables);
    CHECK(InterruptReserve(&descriptor, INTERRUPT_EXCLUSIVE, &rejected) == OS_EBUSY);
    CHECK(InterruptSetEnabled(first, 1) == OS_EINVALPARAMS);
    CHECK(InterruptBind(first, &descriptor.ResourceTable, NULL) == OS_EOK);
    CHECK(InterruptBind(first, &descriptor.ResourceTable, NULL) == OS_EBUSY);
    calls = g_handlerCalls;
    InterruptHandle(NULL, g_testIndex);
    CHECK(g_handlerCalls == calls);
    CHECK(InterruptSetEnabled(first, 1) == OS_EOK);
    CHECK(InterruptSetEnabled(first, 1) == OS_EOK);
    CHECK(g_enableCalls == enables + 1);
    InterruptHandle(NULL, g_testIndex);
    CHECK(g_handlerCalls == calls + 1);
    CHECK(InterruptUnbind(first) == OS_EBUSY);
    CHECK(InterruptBind(second, &descriptor.ResourceTable, NULL) == OS_EOK);
    CHECK(InterruptSetEnabled(second, 1) == OS_EOK);
    CHECK(g_enableCalls == enables + 1);
    InterruptHandle(NULL, g_testIndex);
    CHECK(g_handlerCalls == calls + 3);
    CHECK(InterruptSetEnabled(first, 0) == OS_EOK);
    CHECK(g_disableCalls == disables);
    InterruptHandle(NULL, g_testIndex);
    CHECK(g_handlerCalls == calls + 4);
    CHECK(InterruptUnbind(first) == OS_EOK);
    CHECK(InterruptUnregister(first) == OS_EOK);
    CHECK(g_disableCalls == disables);
    g_failConfigure = 1;
    CHECK(InterruptSetEnabled(second, 0) == OS_EUNKNOWN);
    CHECK(__TableEntry(g_testIndex)->EnabledCount == 1);
    InterruptHandle(NULL, g_testIndex);
    CHECK(g_handlerCalls == calls + 5);
    CHECK(InterruptUnregister(second) == OS_EUNKNOWN);
    g_failConfigure = 0;
    CHECK(InterruptUnregister(second) == OS_EOK);
    __CheckEmpty();

    // A disabled exclusive reservation still prevents later shared allocations.
    CHECK(InterruptReserve(&descriptor, INTERRUPT_EXCLUSIVE, &first) == OS_EOK);
    CHECK(InterruptReserve(&descriptor, 0, &rejected) == OS_EBUSY);
    g_currentSpace = 3;
    CHECK(InterruptBind(first, &descriptor.ResourceTable, NULL) == OS_ENOENT);
    CHECK(InterruptSetEnabled(first, 1) == OS_ENOENT);
    CHECK(InterruptUnbind(first) == OS_ENOENT);
    CHECK(InterruptUnregister(first) == OS_ENOENT);
    g_currentSpace = 2;
    g_updateProbe = first;
    CHECK(InterruptBind(first, &descriptor.ResourceTable, NULL) == OS_EOK);
    g_updateProbe = UUID_INVALID;
    CHECK(InterruptSetEnabled(first, 1) == OS_EOK);
    InterruptReadEnter();
    g_holdReader = 1;
    CHECK(InterruptSetEnabled(first, 0) == OS_EOK);
    CHECK(g_yields == 1 && !g_holdReader);
    CHECK(g_liveMappings == 1);
    g_failUnmap = 1;
    CHECK(InterruptUnbind(first) == OS_EUNKNOWN);
    CHECK(InterruptSetEnabled(first, 1) == OS_EINVALPARAMS);
    g_failUnmap = 0;
    CHECK(InterruptUnbind(first) == OS_EOK);
    CHECK(g_liveMappings == 0);
    CHECK(InterruptUnregister(first) == OS_EOK);
    __CheckEmpty();

    // A release with failed mapping cleanup must keep a reachable reservation.
    CHECK(InterruptReserve(&descriptor, 0, &first) == OS_EOK);
    CHECK(InterruptBind(first, &descriptor.ResourceTable, NULL) == OS_EOK);
    CHECK(InterruptSetEnabled(first, 1) == OS_EOK);
    g_failUnmap = 1;
    CHECK(InterruptUnregister(first) == OS_EUNKNOWN);
    CHECK(g_liveDescriptors == g_registryAllocations + 1 && g_liveMappings == 1);
    CHECK(__TableEntry(g_testIndex)->EnabledCount == 0);
    CHECK(InterruptSetEnabled(first, 1) == OS_EINVALPARAMS);
    g_failUnmap = 0;
    CHECK(InterruptUnregister(first) == OS_EOK);
    __CheckEmpty();

    // A retained reference and a running reader each prevent early freeing.
    CHECK(InterruptReserve(&descriptor, INTERRUPT_KERNEL | INTERRUPT_EXCLUSIVE, &first) == OS_EOK);
    entry = InterruptGet(first);
    CHECK(entry != NULL);
    InterruptReadEnter();
    g_active = 1;
    CHECK(InterruptUnregister(first) == OS_EOK);
    CHECK(g_liveDescriptors == g_registryAllocations + 1 && __TableEntry(g_testIndex)->Penalty == 1);
    CHECK(InterruptReserve(&descriptor, INTERRUPT_KERNEL | INTERRUPT_EXCLUSIVE, &rejected) == OS_EBUSY);
    // A reclaim while a handler runs backs off and changes nothing.
    CHECK(InterruptReclaimRetired() == OS_EBUSY);
    CHECK(__TableEntry(g_testIndex)->Penalty == 1 && g_retiredInterrupts != NULL);
    InterruptReadExit();
    g_active = 0;
    // The reclaim runs. The referenced entry stays on the list, but its
    // penalty is released.
    CHECK(InterruptReclaimRetired() == OS_EOK);
    CHECK(g_liveDescriptors == g_registryAllocations + 1);
    CHECK(__TableEntry(g_testIndex)->Penalty == 0 && g_retiredInterrupts != NULL);
    InterruptPut(entry);
    __CheckEmpty();

    g_testResolveIndex = MAX_SUPPORTED_INTERRUPTS;
    CHECK(InterruptReserve(&descriptor, 0, &first) == OS_EINVALPARAMS);
    g_testResolveIndex = g_testIndex;
    __CheckEmpty();
    puts("INTx lifecycle: dispatch, sharing, reservations, ownership, retries and reader lifetime passed");
}

// Index used for a leaf that the table has to allocate: 1029 on generic
// AArch64 (leaf 4). Builds with only the static leaf (x86) skip those cases.
#if MAX_SUPPORTED_INTERRUPTS > 1029
#define __TEST_LEAF_INDEX 1029U
#elif MAX_SUPPORTED_INTERRUPTS > 256
#define __TEST_LEAF_INDEX (MAX_SUPPORTED_INTERRUPTS - 1U)
#endif

// Gets a penalty that stays for the rest of the run. It is in the static leaf, and no
// other test uses it.
#define __TEST_PENALTY_INDEX 140

// Reserves a kernel line interrupt at index with __CountHandler, bound and
// enabled. Returns the reservation ID.
static uuid_t
__ReserveCountingLine(
    uuid_t index)
{
    InterruptDescriptor_t descriptor = {0};
    uuid_t id;

    descriptor.Line = (int)index;
    descriptor.ResourceTable.Handler = __CountHandler;
    g_testResolveIndex = index;
    CHECK(InterruptReserve(&descriptor, INTERRUPT_KERNEL, &id) == OS_EOK);
    CHECK(InterruptBind(id, &descriptor.ResourceTable, NULL) == OS_EOK);
    CHECK(InterruptSetEnabled(id, 1) == OS_EOK);
    return id;
}

// Handlers that start on another CPU while a release reclaims. Each one
// starts as the reclaim takes the table lock, after its first check of the
// reader count, and finishes at the next ArchThreadYield.
static unsigned int g_lateHandlerStarts;

static void
__LateHandlerFinishes(void)
{
    InterruptReadExit();
}

static void
__LateHandlerStarts(void)
{
    if (g_retiredInterrupts == NULL || g_lateHandlerStarts == 0) {
        return;
    }
    g_lateHandlerStarts--;
    InterruptReadEnter();
    g_yieldAction = __LateHandlerFinishes;
}

// A release outside interrupt context returns only after a reclaim has run,
// even when a handler starts between its wait and its reclaim. The slot can
// then be reserved exclusively at once. The reservation itself never waits.
static void
__TestReleaseReclaims(void)
{
    InterruptDescriptor_t descriptor = {0};
    uuid_t                first;
    uuid_t                second;
    unsigned int          yields;

    descriptor.Line = g_testIndex;
    descriptor.ResourceTable.Handler = __CountHandler;
    CHECK(InterruptReserve(&descriptor, INTERRUPT_KERNEL | INTERRUPT_EXCLUSIVE, &first) == OS_EOK);

    // The first start hits the reclaim of InterruptPut, which backs off. The
    // second hits the reclaim after the release waited for the first one.
    yields = g_updateYields;
    g_lateHandlerStarts = 2;
    g_tableLockAction = __LateHandlerStarts;
    CHECK(InterruptUnregister(first) == OS_EOK);
    g_tableLockAction = NULL;
    CHECK(g_retiredInterrupts == NULL && __TableEntry(g_testIndex)->Penalty == 0);
    CHECK(g_liveDescriptors == g_registryAllocations);
    CHECK(g_lateHandlerStarts == 0 && g_yieldAction == NULL);
    CHECK(atomic_load(&g_interruptReaders) == 0 && g_updateYields == yields + 2);

    CHECK(InterruptReserve(&descriptor, INTERRUPT_KERNEL | INTERRUPT_EXCLUSIVE, &second) == OS_EOK);
    CHECK(InterruptUnregister(second) == OS_EOK);
    __CheckEmpty();
    puts("Release: a handler that starts before the reclaim is waited for, and the slot is free on return");
}

// The interrupt table is a sparse array: the first 256 entries are static,
// the rest live in leaves allocated on first reservation. A missing leaf must
// read as an empty entry, a failed leaf allocation must leave nothing
// reserved, and no leaf may be allocated under the table lock or while an
// interrupt is handled (dsalloc checks both).
static void
__TestTableLeaves(void)
{
    unsigned int leaves = g_leafAllocations;
    unsigned int calls;
    uuid_t id;
#ifdef __TEST_LEAF_INDEX
    InterruptDescriptor_t descriptor = {0};
    unsigned int acks;
#endif

    // The static leaf: entries exist from boot and never allocate.
    CHECK(sparse_array_lookup(&g_interruptTable, 0) == (void*)&g_interruptTableFirstLeaf[0]);
    CHECK(sparse_array_lookup(&g_interruptTable, 255) == (void*)&g_interruptTableFirstLeaf[255]);
    id = __ReserveCountingLine(255);
    calls = g_handlerCalls;
    InterruptHandle(NULL, 255);
    CHECK(g_handlerCalls == calls + 1);
    CHECK(InterruptUnregister(id) == OS_EOK);
    // A penalty stays for the rest of the run, so it goes to an index that no other
    // test uses.
    CHECK(InterruptGetPenalty(__TEST_PENALTY_INDEX) == 0);
    CHECK(InterruptIncreasePenalty(__TEST_PENALTY_INDEX) == OS_EOK);
    CHECK(InterruptGetPenalty(__TEST_PENALTY_INDEX) == INTERRUPT_NONE);
    CHECK(g_leafAllocations == leaves);
    CHECK(sparse_array_lookup(&g_interruptTable, MAX_SUPPORTED_INTERRUPTS) == NULL);

#ifdef __TEST_LEAF_INDEX
    // A leaf that was never created reads as empty: no descriptor, penalty 0,
    // no reservation to find, and dispatch acknowledges with no handler.
    CHECK(sparse_array_lookup(&g_interruptTable, __TEST_LEAF_INDEX) == NULL);
    CHECK(InterruptGetPenalty((int)__TEST_LEAF_INDEX) == 0);
    CHECK(InterruptGet((7U << 16) | __TEST_LEAF_INDEX) == NULL);
    CHECK(InterruptSetEnabled((7U << 16) | __TEST_LEAF_INDEX, 1) == OS_ENOENT);
    g_testResolveIndex = __TEST_LEAF_INDEX;
    calls = g_handlerCalls;
    acks = g_ackCalls;
    InterruptHandle(NULL, (int)__TEST_LEAF_INDEX);
    CHECK(g_handlerCalls == calls && g_ackCalls == acks + 1);
    CHECK(sparse_array_lookup(&g_interruptTable, __TEST_LEAF_INDEX) == NULL);

    // The leaf allocation fails: nothing is reserved and nothing leaks.
    descriptor.Line = (int)__TEST_LEAF_INDEX;
    descriptor.ResourceTable.Handler = __CountHandler;
    g_failLeafAllocation = 1;
    CHECK(InterruptReserve(&descriptor, INTERRUPT_KERNEL, &id) == OS_EOOM && id == UUID_INVALID);
    CHECK(InterruptIncreasePenalty((int)__TEST_LEAF_INDEX) == OS_EOOM);
    g_failLeafAllocation = 0;
    CHECK(sparse_array_lookup(&g_interruptTable, __TEST_LEAF_INDEX) == NULL);
    CHECK(g_leafAllocations == leaves);
    __CheckEmpty();

    // The first reservation allocates the leaf, dispatch finds the handler,
    // and the leaf stays after the release with an empty entry.
    id = __ReserveCountingLine(__TEST_LEAF_INDEX);
    CHECK(g_leafAllocations == leaves + 1);
    CHECK(__TableEntry(__TEST_LEAF_INDEX)->Penalty == 1 && __TableEntry(__TEST_LEAF_INDEX)->EnabledCount == 1);
    calls = g_handlerCalls;
    InterruptHandle(NULL, (int)__TEST_LEAF_INDEX);
    CHECK(g_handlerCalls == calls + 1);
    CHECK(InterruptUnregister(id) == OS_EOK);
    CHECK(sparse_array_lookup(&g_interruptTable, __TEST_LEAF_INDEX) != NULL);
    CHECK(atomic_load(&__TableEntry(__TEST_LEAF_INDEX)->Descriptor) == NULL);
    CHECK(__TableEntry(__TEST_LEAF_INDEX)->Penalty == 0 && __TableEntry(__TEST_LEAF_INDEX)->EnabledCount == 0);

#if MAX_SUPPORTED_INTERRUPTS >= 2048
    {
        // Several leaves at once: 256 and 511 share leaf 1, 512 is leaf 2,
        // 1029 already has leaf 4 and 2047 is in leaf 7.
        const uuid_t indices[] = { 256, 511, 512, __TEST_LEAF_INDEX, 2047 };
        uuid_t ids[sizeof(indices) / sizeof(indices[0])];
        SystemInterrupt_t* entry;
        unsigned int i;

        leaves = g_leafAllocations;
        for (i = 0; i < sizeof(indices) / sizeof(indices[0]); i++) {
            ids[i] = __ReserveCountingLine(indices[i]);
            CHECK(LOWORD(ids[i]) == indices[i]);
        }
        CHECK(g_leafAllocations == leaves + 3);
        for (i = 0; i < sizeof(indices) / sizeof(indices[0]); i++) {
            entry = InterruptGet(ids[i]);
            CHECK(entry != NULL && atomic_load(&__TableEntry(indices[i])->Descriptor) == entry);
            InterruptPut(entry);
        }

        // Release in another order. 2047 goes through the retire path: a
        // running handler keeps its penalty until the reader leaves.
        CHECK(InterruptUnregister(ids[2]) == OS_EOK);
        CHECK(InterruptUnregister(ids[0]) == OS_EOK);
        CHECK(InterruptSetEnabled(ids[4], 0) == OS_EOK);
        InterruptReadEnter();
        g_active = 1;
        CHECK(InterruptUnregister(ids[4]) == OS_EOK);
        CHECK(__TableEntry(2047)->Penalty == 1 && atomic_load(&__TableEntry(2047)->Descriptor) == NULL);
        CHECK(g_retiredInterrupts != NULL);
        InterruptReadExit();
        g_active = 0;
        CHECK(InterruptReclaimRetired() == OS_EOK);
        CHECK(__TableEntry(2047)->Penalty == 0 && g_retiredInterrupts == NULL);
        CHECK(InterruptUnregister(ids[3]) == OS_EOK);
        CHECK(InterruptUnregister(ids[1]) == OS_EOK);
        for (i = 0; i < sizeof(indices) / sizeof(indices[0]); i++) {
            CHECK(atomic_load(&__TableEntry(indices[i])->Descriptor) == NULL);
            CHECK(__TableEntry(indices[i])->Penalty == 0 && __TableEntry(indices[i])->EnabledCount == 0);
        }

        // No index is lost to the group tag: an interrupt ID is never taken
        // for a group handle.
        for (i = 0; i < sizeof(indices) / sizeof(indices[0]); i++) {
            InterruptMessage_t message;

            CHECK(InterruptGroupGetMessage(InterruptGroupCallerKernel, ids[i], 0, &message) == OS_ENOENT);
        }

        // A penalty on a new leaf allocates it. The slot then has a penalty and no
        // sharable reservation, so it can't be reserved. A second penalty finds the
        // leaf. Both stay for the rest of the run, and no other test uses index 1300.
        CHECK(sparse_array_lookup(&g_interruptTable, 1300) == NULL);
        CHECK(InterruptIncreasePenalty(1300) == OS_EOK);
        CHECK(g_leafAllocations == leaves + 4);
        CHECK(InterruptGetPenalty(1300) == INTERRUPT_NONE);
        CHECK(__TableEntry(1300)->Penalty == 1);
        g_testResolveIndex = 1300;
        descriptor.Line = 1300;
        CHECK(InterruptReserve(&descriptor, INTERRUPT_KERNEL, &id) == OS_EBUSY && id == UUID_INVALID);
        CHECK(InterruptIncreasePenalty(1300) == OS_EOK);
        CHECK(__TableEntry(1300)->Penalty == 2 && InterruptGetPenalty(1300) == INTERRUPT_NONE);
        CHECK(g_leafAllocations == leaves + 4);
    }
#endif
#if MAX_SUPPORTED_INTERRUPTS >= 10240
    {
        // The generic AArch64 table: index = GIC ID. The last extended SPI
        // (5119) and LPI indexes with the old group tag bits (9215, 10239)
        // are ordinary entries now, each in its own leaf.
        const uuid_t indices[] = { 5119, 9215, 10239 };
        uuid_t ids[sizeof(indices) / sizeof(indices[0])];
        InterruptMessage_t message;
        unsigned int i;

        leaves = g_leafAllocations;
        for (i = 0; i < sizeof(indices) / sizeof(indices[0]); i++) {
            ids[i] = __ReserveCountingLine(indices[i]);
            CHECK(LOWORD(ids[i]) == indices[i]);
            calls = g_handlerCalls;
            InterruptHandle(NULL, (int)indices[i]);
            CHECK(g_handlerCalls == calls + 1);
            CHECK(InterruptGroupGetMessage(InterruptGroupCallerKernel, ids[i], 0, &message) == OS_ENOENT);
        }
        CHECK(g_leafAllocations == leaves + 3);
        for (i = 0; i < sizeof(indices) / sizeof(indices[0]); i++) {
            CHECK(InterruptUnregister(ids[i]) == OS_EOK);
            CHECK(atomic_load(&__TableEntry(indices[i])->Descriptor) == NULL);
        }
        g_testResolveIndex = MAX_SUPPORTED_INTERRUPTS;
        descriptor.Line = MAX_SUPPORTED_INTERRUPTS;
        CHECK(InterruptReserve(&descriptor, INTERRUPT_KERNEL, &id) == OS_EINVALPARAMS);
    }
#endif
#endif
    g_testResolveIndex = g_testIndex;
    __CheckEmpty();
    printf("Interrupt table: %u entries, static and allocated leaves, missing leaves and failure rollback passed\n",
           (unsigned int)MAX_SUPPORTED_INTERRUPTS);
}

static void
__TestDiagnostics(void)
{
    const InterruptMessageControllerIdentity_t query = {
        .Version = 1,
        .Kind = InterruptMessageControllerKindDeviceTree,
        .FirmwareNode = 0xfedc
    };
    InterruptDescriptor_t descriptor = { 0 };
    uuid_t                id;
    uuid_t                rejected;
    char                  expected[256];

    descriptor.Line = g_testIndex;
    descriptor.ResourceTable.Handler = __CountHandler;
    descriptor.ResourceTable.MemoryResources[0].Address = 0x2005;
    descriptor.ResourceTable.MemoryResources[0].Length = 128;

    __CaptureDiagnostics(NULL, OSSYSLOGLEVEL_ERROR);
    CHECK(InterruptMessageControllerResolve(&query, &rejected) == OS_ENOTSUPPORTED);
    CHECK(InterruptReserve(&descriptor, INTERRUPT_KERNEL | INTERRUPT_EXCLUSIVE, &id) == OS_EOK);
    CHECK(InterruptReserve(&descriptor, INTERRUPT_KERNEL, &rejected) == OS_EBUSY);
    CHECK(g_problemDiagnostics == 0);
#if defined(__TRACE) && defined(__OSCONFIG_LOGGING_KTRACE)
    CHECK(g_traceDiagnostics > 0);
#else
    CHECK(g_traceDiagnostics == 0);
#endif
    CHECK(InterruptBind(id, &descriptor.ResourceTable, NULL) == OS_EOK);
    CHECK(InterruptSetEnabled(id, 1) == OS_EOK);
    __CaptureDiagnostics(NULL, OSSYSLOGLEVEL_ERROR);
    InterruptHandle(NULL, g_testIndex);
    CHECK(g_problemDiagnostics == 0 && g_traceDiagnostics == 0);
    CHECK(InterruptUnregister(id) == OS_EOK);

    snprintf(expected, sizeof(expected),
             "InterruptControllerResolve: ArchInterruptResolve line %u, flags 0x0 failed: %u",
             g_testIndex, OS_EUNKNOWN);
    __CaptureDiagnostics(expected, OSSYSLOGLEVEL_ERROR);
    g_failResolve = 1;
    CHECK(InterruptReserve(&descriptor, 0, &id) == OS_EUNKNOWN);
    CHECK(g_matchingDiagnostics == 1);
    g_failResolve = 0;
    __CheckEmpty();

    CHECK(InterruptReserve(&descriptor, 0, &id) == OS_EOK);
    snprintf(expected, sizeof(expected),
             "InterruptResolveMemoryResources: MemorySpaceCloneMapping id %u, resource 0, address 0x2005, length 128 failed:",
             id);
    __CaptureDiagnostics(expected, OSSYSLOGLEVEL_ERROR);
    g_cloneCalls = 0;
    g_failClone = 2;
    g_failUnmap = 1;
    CHECK(InterruptBind(id, &descriptor.ResourceTable, NULL) == OS_EUNKNOWN);
    CHECK(g_matchingDiagnostics == 1);
    CHECK(g_liveMappings == 1);

    snprintf(expected, sizeof(expected),
             "InterruptUnbind: InterruptReleaseResources id %u failed, cleanup remains retryable: %u",
             id, OS_EUNKNOWN);
    __CaptureDiagnostics(expected, OSSYSLOGLEVEL_ERROR);
    CHECK(InterruptUnbind(id) == OS_EUNKNOWN);
    CHECK(g_matchingDiagnostics == 1);
    CHECK(g_liveMappings == 1);
    g_failUnmap = 0;
    g_failClone = 0;
    CHECK(InterruptUnbind(id) == OS_EOK);
    CHECK(InterruptBind(id, &descriptor.ResourceTable, NULL) == OS_EOK);

    snprintf(expected, sizeof(expected),
             "InterruptControllerSetEnabled: SetEnabled line controller %u, line %u, enable 1 failed: %u",
             __TEST_LINE_CONTROLLER, g_testIndex, OS_EUNKNOWN);
    __CaptureDiagnostics(expected, OSSYSLOGLEVEL_ERROR);
    g_failConfigure = 1;
    CHECK(InterruptSetEnabled(id, 1) == OS_EUNKNOWN);
    CHECK(g_matchingDiagnostics == 1);
    CHECK(__TableEntry(g_testIndex)->EnabledCount == 0);
    g_failConfigure = 0;
    CHECK(InterruptSetEnabled(id, 1) == OS_EOK);
    CHECK(InterruptUnregister(id) == OS_EOK);
    g_captureDiagnostics = 0;
    __CheckEmpty();
    puts("Interrupt diagnostics: operation/resource context, cleanup retry, quiet misses and dispatch passed");
}

/** Checks malformed requests cannot bypass the public wrapper's constraints. */
static void
__TestGate(void)
{
    InterruptGroupRequest_t request = {0};
    InterruptGroupResult_t result = {0};
    InterruptBindRequest_t bind = {0};
    InterruptDescriptor_t kernel = {0};
    uuid_t id;

    request.Line.Line = g_testIndex;
    request.Minimum = 1;
    request.Optimal = 1;
    request.Kind = InterruptSourceLine;
    CHECK(ScInterruptAllocate(NULL, &result) == OS_EINVALPARAMS);
    CHECK(ScInterruptAllocate(&request, NULL) == OS_EINVALPARAMS);
    request.Flags = INTERRUPT_KERNEL;
    CHECK(ScInterruptAllocate(&request, &result) == OS_EINVALPARAMS);
    request.Flags = 0;
    request.Line.Line = INTERRUPT_NONE;
    CHECK(ScInterruptAllocate(&request, &result) == OS_ENOENT);
    request.Line.Line = g_testIndex;
    request.Minimum = 0;
    CHECK(ScInterruptAllocate(&request, &result) == OS_EINVALPARAMS);
    request.Minimum = 2;
    CHECK(ScInterruptAllocate(&request, &result) == OS_EINVALPARAMS);
    request.Minimum = 1;
    g_failCopy = 1;
    CHECK(ScInterruptAllocate(&request, &result) == OS_EINVALPARAMS);
    g_failCopy = 0;
    g_failCopyOut = 1;
    CHECK(ScInterruptAllocate(&request, &result) == OS_EINVALPARAMS);
    g_failCopyOut = 0;
    __CheckEmpty();
    CHECK(ScInterruptAllocate(&request, &result) == OS_EOK);
    CHECK(result.Count == 1 && result.Kind == InterruptSourceLine);
    bind.Index = 1;
    bind.Resources.Handler = __CountHandler;
    CHECK(ScInterruptBind(result.Handle, &bind) == OS_EINVALPARAMS);
    bind.Index = 0;
    bind.Resources.MemoryResources[0].Address = UINTPTR_MAX - 1;
    bind.Resources.MemoryResources[0].Length = 8;
    CHECK(ScInterruptBind(result.Handle, &bind) == OS_EINVALPARAMS);
    bind.Resources.MemoryResources[0].Address = 0;
    CHECK(ScInterruptBind(result.Handle, &bind) == OS_EINVALPARAMS);
    memset(&bind.Resources.MemoryResources[0], 0, sizeof(bind.Resources.MemoryResources[0]));
    CHECK(ScInterruptBind(result.Handle, NULL) == OS_EINVALPARAMS);
    g_currentSpace = 3;
    CHECK(ScInterruptBind(result.Handle, &bind) == OS_EPERMISSIONS);
    CHECK(ScInterruptEnable(result.Handle) == OS_EPERMISSIONS);
    CHECK(ScInterruptDisable(result.Handle) == OS_EPERMISSIONS);
    CHECK(ScInterruptRelease(result.Handle) == OS_EPERMISSIONS);
    g_currentSpace = 2;
    CHECK(ScInterruptRelease(result.Handle) == OS_EOK);
    CHECK(ScInterruptRelease(result.Handle) == OS_ENOENT);
    CHECK(ScInterruptBind(result.Handle, &bind) == OS_ENOENT);
    CHECK(ScInterruptEnable(result.Handle) == OS_ENOENT);
    CHECK(ScInterruptDisable(result.Handle) == OS_ENOENT);
    CHECK(InterruptReserve(&kernel, INTERRUPT_KERNEL, &id) == OS_EOK);
    CHECK(ScInterruptBind(id, &bind) == OS_ENOENT);
    CHECK(ScInterruptEnable(id) == OS_ENOENT);
    CHECK(ScInterruptDisable(id) == OS_ENOENT);
    CHECK(ScInterruptRelease(id) == OS_ENOENT);
    CHECK(InterruptUnregister(id) == OS_EOK);
    __CheckEmpty();
    puts("Interrupt syscall gate: copied requests, copy-out rollback, index and owner checks passed");
}

// The five calls on an existing group, made by the current process. Each one must
// answer expected.
static void
__CheckGroupCalls(
    _In_ uuid_t  handle,
    _In_ oserr_t expected)
{
    InterruptBindRequest_t   bind = { .Resources.Handler = __CountHandler };
    DeviceInterruptMessage_t message = { 1, 2, 3 };

    CHECK(ScInterruptGetMessage(handle, 0, &message) == expected);
    CHECK(message.AddressLow == 1 && message.AddressHigh == 2 && message.Data == 3);
    CHECK(ScInterruptBind(handle, &bind) == expected);
    CHECK(ScInterruptEnable(handle) == expected);
    CHECK(ScInterruptDisable(handle) == expected);
    CHECK(ScInterruptRelease(handle) == expected);
}

// A process may use only the groups it created. The answers come in the order
// OS_ENOENT, OS_EPERMISSIONS and OS_EBUSY, and a refused call changes nothing.
// The kernel may use every group.
static void
__TestGroupCaller(void)
{
    InterruptGroupRequest_t  request = {
        .ControllerID = g_testMessageDomain, .Minimum = 1, .Optimal = 1, .Kind = InterruptSourceMessage
    };
    InterruptBindRequest_t   bind = { .Resources.Handler = __CountHandler };
    InterruptGroupResult_t   user;
    InterruptGroupResult_t   kernel;
    struct __InterruptGroup* userGroup;
    struct __InterruptGroup* kernelGroup;
    InterruptMessage_t       message;
    DeviceInterruptMessage_t copy;

    g_identityClone = 1;
    g_messageVectors = 2;
    CHECK(ScInterruptAllocate(&request, &user) == OS_EOK);
    CHECK(ScInterruptBind(user.Handle, &bind) == OS_EOK);
    CHECK(ScInterruptEnable(user.Handle) == OS_EOK);

    // The kernel makes this group while process 2 runs, so Owner alone would let
    // process 2 use it.
    CHECK(InterruptGroupCreate(&request, 1, &kernel) == OS_EOK);
    userGroup = __FindGroup(user.Handle);
    kernelGroup = __FindGroup(kernel.Handle);
    CHECK(userGroup->Owner == 2 && kernelGroup->Owner == 2);

    // The group of another process and a kernel group, also while they are busy.
    // The refused calls neither take nor clear the Updating mark.
    for (int updating = 0; updating < 2; updating++) {
        userGroup->Updating = updating;
        kernelGroup->Updating = updating;
        g_currentSpace = 3;
        __CheckGroupCalls(user.Handle, OS_EPERMISSIONS);
        __CheckGroupCalls(kernel.Handle, OS_EPERMISSIONS);
        CHECK(InterruptGroupUnbind(InterruptGroupCallerProcess, user.Handle) == OS_EPERMISSIONS);
        g_currentSpace = 2;
        __CheckGroupCalls(kernel.Handle, OS_EPERMISSIONS);
        CHECK(InterruptGroupUnbind(InterruptGroupCallerProcess, kernel.Handle) == OS_EPERMISSIONS);
        CHECK(userGroup->Updating == updating && kernelGroup->Updating == updating);
    }

    // The process that made the group gets OS_EBUSY, and an unknown handle is not
    // found, whoever asks.
    __CheckGroupCalls(user.Handle, OS_EBUSY);
    userGroup->Updating = 0;
    kernelGroup->Updating = 0;
    __CheckGroupCalls(kernel.Handle + (1U << 16U), OS_ENOENT);
    CHECK(__FindGroup(user.Handle) == userGroup && atomic_load(&userGroup->Enabled) && g_liveMappings == 1);
    CHECK(__FindGroup(kernel.Handle) == kernelGroup && !atomic_load(&kernelGroup->Enabled));

    // A missing user pointer is refused before the group is looked up.
    CHECK(ScInterruptGetMessage(user.Handle, 0, NULL) == OS_EINVALPARAMS);
    CHECK(ScInterruptGetMessage(kernel.Handle, 0, NULL) == OS_EINVALPARAMS);
    CHECK(ScInterruptBind(kernel.Handle, NULL) == OS_EINVALPARAMS);

    g_currentSpace = 3;
    CHECK(InterruptGroupGetMessage(InterruptGroupCallerKernel, user.Handle, 0, &message) == OS_EOK);
    CHECK(InterruptGroupGetMessage(InterruptGroupCallerKernel, kernel.Handle, 0, &message) == OS_EOK);
    CHECK(InterruptGroupRelease(InterruptGroupCallerKernel, kernel.Handle) == OS_EOK);
    g_currentSpace = 2;
    CHECK(ScInterruptGetMessage(user.Handle, 0, &copy) == OS_EOK);
    CHECK(ScInterruptDisable(user.Handle) == OS_EOK);
    CHECK(ScInterruptRelease(user.Handle) == OS_EOK);
    CHECK(InterruptUnregister(atomic_load(&__TableEntry(copy.Data)->Descriptor)->Id) == OS_EOK);
    g_messageVectors = 0;
    g_identityClone = 0;
    __CheckEmpty();
    puts("Group callers: other processes and kernel groups refused before the busy check in every call passed");
}

static void
__TestDdkDisableRetry(void)
{
    DeviceInterrupt_t interrupt;
    uint32_t         count;
    unsigned int     calls;

    g_identityClone = 1;
    DeviceInterruptInitialize(&interrupt, NULL);
    interrupt.Line.Line = g_testIndex;
    CHECK(DeviceInterruptAllocate(&interrupt, 1, 1, &count) == OS_EOK);
    CHECK(DeviceInterruptSetHandler(&interrupt, 0, __CountHandler) == OS_EOK);
    CHECK(DeviceInterruptEnable(&interrupt) == OS_EOK);
    calls = g_handlerCalls;
    InterruptHandle(NULL, g_testIndex);
    CHECK(g_handlerCalls == calls + 1);

    // The group closes dispatch before the controller disable can fail. Enable
    // must finish that incomplete stop and reopen dispatch, even without a bus
    // provider to set the DDK's pending-cleanup state.
    g_failConfigure = 1;
    CHECK(DeviceInterruptDisable(&interrupt) == OS_EUNKNOWN);
    CHECK(ScInterruptEnable(interrupt.State->Handle) == OS_EBUSY);
    calls = g_handlerCalls;
    InterruptHandle(NULL, g_testIndex);
    CHECK(g_handlerCalls == calls);
    g_failConfigure = 0;
    CHECK(DeviceInterruptEnable(&interrupt) == OS_EOK);
    InterruptHandle(NULL, g_testIndex);
    CHECK(g_handlerCalls == calls + 1);

    // The combined syscall can also fail after dispatch stopped, while removing
    // mappings. Neither direct enable nor the DDK may reuse this partial group.
    g_failUnmap = 1;
    CHECK(DeviceInterruptDisable(&interrupt) == OS_EUNKNOWN);
    CHECK(ScInterruptEnable(interrupt.State->Handle) == OS_EBUSY);
    CHECK(DeviceInterruptEnable(&interrupt) == OS_EUNKNOWN);
    g_failUnmap = 0;
    CHECK(DeviceInterruptEnable(&interrupt) == OS_EOK);
    calls = g_handlerCalls;
    InterruptHandle(NULL, g_testIndex);
    CHECK(g_handlerCalls == calls + 1);

    // Kernel callers may stop dispatch without unmapping. A failed stop still
    // requires cleanup rather than allowing an old descriptor bit to reopen it.
    g_failConfigure = 1;
    CHECK(InterruptGroupSetEnabled(InterruptGroupCallerKernel, interrupt.State->Handle, 0) == OS_EUNKNOWN);
    CHECK(ScInterruptEnable(interrupt.State->Handle) == OS_EBUSY);
    g_failConfigure = 0;
    CHECK(DeviceInterruptDisable(&interrupt) == OS_EOK);
    CHECK(DeviceInterruptEnable(&interrupt) == OS_EOK);

    CHECK(DeviceInterruptDestroy(&interrupt) == OS_EOK);
    g_identityClone = 0;
    __CheckEmpty();
    puts("DDK line disable retry: Enable restores delivery after controller stop failure passed");
}

/** Runs the DDK through the actual gate/core, including every allocation stage. */
static void
__TestDdk(void)
{
    BusDevice_t bus = {0};
    DeviceIo_t io = {0};
    DeviceInterrupt_t interrupt = {0};
    uint32_t count;
    unsigned int i;
    unsigned int mappings;

    bus.Base.Id = 123;
    bus.InterruptLine = g_testIndex;
    bus.InterruptPin = 1;
    CHECK(DeviceInterruptDestroy(&interrupt) == OS_EOK);
    CHECK(DeviceInterruptDestroy(NULL) == OS_EINVALPARAMS);
    bus.Base.Length = sizeof(bus);
    DeviceInterruptInitialize(&interrupt, &bus.Base);
    CHECK(interrupt.DeviceId == 123 && interrupt.Line.Line == g_testIndex);
    CHECK(DeviceInterruptEnable(&interrupt) == OS_EINVALPARAMS);
    CHECK(DeviceInterruptSetHandler(&interrupt, 0, __CountHandler) == OS_EINVALPARAMS);
    CHECK(DeviceInterruptAllocate(&interrupt, 0, 1, &count) == OS_EINVALPARAMS);
    CHECK(count == 0);
    CHECK(DeviceInterruptAllocate(&interrupt, 2, 1, &count) == OS_EINVALPARAMS);
    CHECK(DeviceInterruptAllocate(&interrupt, 2, 8, &count) == OS_ENOTSUPPORTED);
    CHECK(DeviceInterruptAllocatePci(&interrupt, 1, 1, INTERRUPT_STRATEGY_MSI, &count) == OS_EINVALPARAMS);
    CHECK(DeviceInterruptAllocatePci(&interrupt, 1, 1, 0x80, &count) == OS_EINVALPARAMS);
    for (i = 1; i <= 2; i++) {
        g_localAllocationCalls = 0;
        g_failLocalAllocation = i;
        CHECK(DeviceInterruptAllocate(&interrupt, 1, 1, &count) == OS_EOOM);
        CHECK(g_localAllocations == 0 && interrupt.State == NULL);
        __CheckEmpty();
    }
    g_failLocalAllocation = 0;
    // Vector storage now follows kernel reservation. Keep that reservation
    // reachable if both storage allocation and rollback fail.
    g_localAllocationCalls = 0;
    g_failLocalAllocation = 2;
    g_failSyscall = __SC_INTERRUPT_RELEASE;
    CHECK(DeviceInterruptAllocate(&interrupt, 1, 8, &count) == OS_EOOM);
    CHECK(count == 0 && interrupt.State != NULL && interrupt.Vectors == NULL);
    CHECK(g_localAllocations == 1);
    CHECK(DeviceInterruptEnable(&interrupt) == OS_EBUSY);
    CHECK(DeviceInterruptSetHandler(&interrupt, 0, __CountHandler) == OS_EBUSY);
    g_failLocalAllocation = 0;
    g_failSyscall = -1;
    CHECK(DeviceInterruptDestroy(&interrupt) == OS_EOK);
    __CheckEmpty();
    g_failAllocation = 1;
    CHECK(DeviceInterruptAllocate(&interrupt, 1, 1, &count) == OS_EOOM);
    CHECK(g_localAllocations == 0);
    g_failAllocation = 0;
    CHECK(DeviceInterruptAllocate(&interrupt, 1, 8, &count) == OS_EOK);
    CHECK(count == 1 && interrupt.Count == 1 && interrupt.Kind == InterruptSourceLine);
    CHECK(DeviceInterruptAllocate(&interrupt, 1, 1, &count) == OS_EBUSY);
    CHECK(DeviceInterruptEnable(&interrupt) == OS_EINVALPARAMS);
    CHECK(DeviceInterruptSetHandler(&interrupt, 1, __CountHandler) == OS_EINVALPARAMS);
    CHECK(DeviceInterruptSetHandler(&interrupt, 0, NULL) == OS_EINVALPARAMS);
    CHECK(DeviceInterruptSetAffinity(&interrupt, 0, 0) == OS_EINVALPARAMS);
    CHECK(DeviceInterruptSetAffinity(&interrupt, 0, 1) == OS_ENOTSUPPORTED);
    CHECK(DeviceInterruptSetAffinity(&interrupt, 0, UINT32_MAX) == OS_EOK);
    CHECK(DeviceInterruptSetDescriptor(&interrupt, 0, -1) == OS_EINVALPARAMS);
    CHECK(DeviceInterruptSetDescriptor(&interrupt, 0, 8) == OS_EINVALPARAMS);
    CHECK(DeviceInterruptSetDescriptor(&interrupt, 0, 7) == OS_EOK);
    CHECK(DeviceInterruptSetHandler(&interrupt, 0, __CountHandler) == OS_EOK);
    CHECK(DeviceInterruptAddIoResource(&interrupt, 0, NULL) == OS_EINVALPARAMS);
    CHECK(DeviceInterruptAddMemoryResource(&interrupt, 0, UINTPTR_MAX - 2, 4, 0) == OS_EINVALPARAMS);
    CHECK(DeviceInterruptAddMemoryResource(&interrupt, 0, 0x1000, 1, 2) == OS_EINVALPARAMS);
    for (i = 0; i < INTERRUPT_MAX_IO_RESOURCES; i++) {
        CHECK(DeviceInterruptAddIoResource(&interrupt, 0, &io) == OS_EOK);
    }
    CHECK(DeviceInterruptAddIoResource(&interrupt, 0, &io) == OS_EOOM);
    for (i = 0; i < INTERRUPT_MAX_MEMORY_RESOURCES; i++) {
        CHECK(DeviceInterruptAddMemoryResource(&interrupt, 0, 0x1000 + i * 0x1000, 64, 0) == OS_EOK);
    }
    CHECK(DeviceInterruptAddMemoryResource(&interrupt, 0, 0x1000, 64, 0) == OS_EOOM);
    g_cloneCalls = 0;
    g_failClone = 2;
    CHECK(DeviceInterruptEnable(&interrupt) == OS_EUNKNOWN);
    CHECK(g_liveMappings == 0 && interrupt.State->Delivery == InterruptDeliveryStopped);
    g_cloneCalls = 0;
    g_failUnmap = 1;
    CHECK(DeviceInterruptEnable(&interrupt) == OS_EUNKNOWN);
    CHECK(interrupt.State->Delivery == InterruptDeliveryBound && g_liveMappings != 0);
    g_failUnmap = 0;
    CHECK(DeviceInterruptDisable(&interrupt) == OS_EOK);
    CHECK(interrupt.State->Delivery == InterruptDeliveryStopped && g_liveMappings == 0);
    g_failClone = 0;
    g_failConfigure = 1;
    CHECK(DeviceInterruptEnable(&interrupt) == OS_EUNKNOWN);
    CHECK(g_liveMappings == 0 && interrupt.State->Delivery == InterruptDeliveryStopped);
    g_failUnmap = 1;
    CHECK(DeviceInterruptEnable(&interrupt) == OS_EUNKNOWN);
    CHECK(interrupt.State->Delivery == InterruptDeliveryBound);
    CHECK(DeviceInterruptSetHandler(&interrupt, 0, __CountHandler) == OS_EBUSY);
    CHECK(DeviceInterruptEnable(&interrupt) == OS_EUNKNOWN);
    g_failUnmap = g_failConfigure = 0;
    CHECK(DeviceInterruptEnable(&interrupt) == OS_EOK);
    mappings = g_liveMappings;
    CHECK(atomic_load(&__TableEntry(g_testIndex)->Descriptor)->KernelResources.HandleResource == 77);
    CHECK(atomic_load(&__TableEntry(g_testIndex)->Descriptor)->KernelResources.IoResources[0] == &io);
    CHECK(DeviceInterruptEnable(&interrupt) == OS_EOK && g_liveMappings == mappings);
    CHECK(DeviceInterruptSetDescriptor(&interrupt, 0, 7) == OS_EBUSY);
    CHECK(DeviceInterruptSetAffinity(&interrupt, 0, UINT32_MAX) == OS_EBUSY);
    CHECK(DeviceInterruptAddIoResource(&interrupt, 0, &io) == OS_EBUSY);
    CHECK(DeviceInterruptAddMemoryResource(&interrupt, 0, 0x1000, 64, 0) == OS_EBUSY);
    g_failConfigure = 1;
    CHECK(DeviceInterruptDestroy(&interrupt) == OS_EUNKNOWN);
    CHECK(interrupt.State->Delivery == InterruptDeliveryKernelEnabled && g_liveMappings == mappings);
    g_failConfigure = 0;
    CHECK(DeviceInterruptDisable(&interrupt) == OS_EOK);
    CHECK(g_liveMappings == 0 && g_liveDescriptors == g_registryAllocations + 2);
    CHECK(DeviceInterruptDisable(&interrupt) == OS_EOK);
    // This object has begun Destroy, unlike an ordinary reusable Disable.
    // Finishing its stop does not undo the terminal teardown decision.
    CHECK(DeviceInterruptSetHandler(&interrupt, 0, __CountHandler) == OS_EBUSY);
    CHECK(DeviceInterruptEnable(&interrupt) == OS_EBUSY);
    CHECK(DeviceInterruptDisable(&interrupt) == OS_EOK);
    g_failSyscall = __SC_INTERRUPT_RELEASE;
    CHECK(DeviceInterruptDestroy(&interrupt) == OS_EUNKNOWN);
    CHECK(interrupt.State != NULL && g_localAllocations == 2);
    g_failSyscall = -1;
    CHECK(DeviceInterruptDestroy(&interrupt) == OS_EOK);
    CHECK(interrupt.State == NULL && interrupt.Vectors == NULL && interrupt.Count == 0);
    CHECK(interrupt.DeviceId == 123 && g_localAllocations == 0);
    CHECK(DeviceInterruptDestroy(&interrupt) == OS_EOK);
    CHECK(DeviceInterruptAllocate(&interrupt, 1, 1, &count) == OS_EOK);
    CHECK(DeviceInterruptDestroy(&interrupt) == OS_EOK);
    __CheckEmpty();
    puts("DDK interrupt lifecycle: allocation failures, setters, retries and reallocation passed");
}

static void
__TestMessageQuery(void)
{
    InterruptGroupRequest_t request = {
        .ControllerID = g_testMessageDomain,
        .Minimum = 2,
        .Optimal = 8,
        .Kind = InterruptSourceMessage
    };
    InterruptGroupResult_t result;
    DeviceInterrupt_t interrupt = {0};
    DeviceInterruptMessage_t message;
    DeviceInterruptMessage_t sentinel = { 0x11, 0x22, 0x33 };
    uint32_t i;

    g_messageVectors = 3;
    // Exercise the production syscall with a partial multi-vector grant.
    g_failCopyOut = 1;
    CHECK(ScInterruptAllocate(&request, &result) == OS_EINVALPARAMS);
    g_failCopyOut = 0;
    __CheckEmpty();
    CHECK(ScInterruptAllocate(&request, &result) == OS_EOK);
    CHECK(result.Count == 3);
    interrupt.State = __TestCalloc(1, sizeof(*interrupt.State));
    interrupt.State->Handle = result.Handle;
    interrupt.Count = result.Count;
    interrupt.Kind = result.Kind;
    CHECK(__AllocateVectors(&interrupt) == OS_EOK);
    interrupt.State->Phase = InterruptPhaseReady;

    for (i = 0; i < interrupt.Count; i++) {
        CHECK(interrupt.Vectors[i].AffinityMask == UINT32_MAX);
        CHECK(interrupt.Vectors[i].ResourceTable.HandleResource == UUID_INVALID);
        CHECK(interrupt.Vectors[i].ResourceTable.Handler == NULL);
        CHECK(DeviceInterruptSetHandler(&interrupt, i, __CountHandler) == OS_EOK);
        CHECK(DeviceInterruptGetMessage(&interrupt, i, &message) == OS_EOK);
        CHECK(message.AddressLow == 0xfee02000 && message.AddressHigh == 0);
        CHECK(message.Data == 224 + i);
    }
    g_groups->Vectors[2].Message.Address = 0x12345678fee02000ULL;
    CHECK(DeviceInterruptGetMessage(&interrupt, 2, &message) == OS_EOK);
    CHECK(message.AddressLow == 0xfee02000 && message.AddressHigh == 0x12345678);
    CHECK(message.Data == 226);

    message = sentinel;
    CHECK(DeviceInterruptGetMessage(NULL, 0, &message) == OS_EINVALPARAMS);
    CHECK(DeviceInterruptGetMessage(&interrupt, 0, NULL) == OS_EINVALPARAMS);
    CHECK(DeviceInterruptGetMessage(&interrupt, 3, &message) == OS_EINVALPARAMS);
    CHECK(ScInterruptGetMessage(result.Handle, 3, &message) == OS_EINVALPARAMS);
    CHECK(ScInterruptGetMessage(result.Handle, 0, NULL) == OS_EINVALPARAMS);
    CHECK(ScInterruptGetMessage(UUID_INVALID, 0, &message) == OS_ENOENT);
    g_currentSpace = 3;
    CHECK(ScInterruptGetMessage(result.Handle, 0, &message) == OS_EPERMISSIONS);
    g_currentSpace = 2;
    g_failCopyOut = 1;
    CHECK(ScInterruptGetMessage(result.Handle, 0, &message) == OS_EINVALPARAMS);
    CHECK(DeviceInterruptGetMessage(&interrupt, 0, &message) == OS_EINVALPARAMS);
    g_failCopyOut = 0;
    g_failSyscall = __SC_INTERRUPT_GET_MESSAGE;
    CHECK(DeviceInterruptGetMessage(&interrupt, 0, &message) == OS_EUNKNOWN);
    g_failSyscall = -1;
    g_groups->Updating = 1;
    CHECK(ScInterruptGetMessage(result.Handle, 0, &message) == OS_EBUSY);
    g_groups->Updating = 0;
    CHECK(memcmp(&message, &sentinel, sizeof(message)) == 0);
    CHECK(interrupt.State->Delivery == InterruptDeliveryStopped && g_liveMappings == 0);
    CHECK(DeviceInterruptDestroy(&interrupt) == OS_EOK);
    CHECK(ScInterruptGetMessage(result.Handle, 0, &message) == OS_ENOENT);
    CHECK(DeviceInterruptGetMessage(&interrupt, 0, &message) == OS_EINVALPARAMS);
    CHECK(g_localAllocations == 0);

    CHECK(InterruptGroupCreate(&request, 1, &result) == OS_EOK);
    CHECK(ScInterruptGetMessage(result.Handle, 0, &message) == OS_EPERMISSIONS);
    CHECK(InterruptGroupRelease(InterruptGroupCallerKernel, result.Handle) == OS_EOK);
    request.Minimum = 1;
    request.Kind = InterruptSourceLine;
    request.Optimal = 1;
    request.ControllerID = 0;
    request.Line.Line = g_testIndex;
    CHECK(InterruptGroupCreate(&request, 0, &result) == OS_EOK);
    CHECK(ScInterruptGetMessage(result.Handle, 0, &message) == OS_ENOTSUPPORTED);
    CHECK(InterruptGroupRelease(InterruptGroupCallerKernel, result.Handle) == OS_EOK);
    CHECK(memcmp(&message, &sentinel, sizeof(message)) == 0);
    __CheckEmpty();
    g_messageVectors = 0;
    puts("Indexed messages: ownership, bounds, copy-out, independent vectors and DDK storage passed");
}

static void
__TestGroups(void)
{
    InterruptGroupRequest_t request = {
        .Minimum = 2, .Optimal = 4, .Kind = InterruptSourceMessage
    };
    InterruptGroupResult_t result = {0}, second = {0};
    InterruptResourceTable_t resources = { .Handler = __CountHandler };
    InterruptMessage_t messages[4], sentinel = { .Address = 123, .Data = 456 };
    unsigned int calls, enables;

    g_messageVectors = 4;
    for (unsigned int stage = 1; stage <= 5; stage++) {
        g_allocationCalls = 0;
        g_failAllocationCall = stage;
        CHECK(InterruptGroupCreate(&request, 1, &result) == OS_EOOM);
        CHECK(result.Handle == 0 && g_groups == NULL);
        __CheckEmpty();
    }
    g_failAllocationCall = 0;
    CHECK(InterruptGroupCreate(NULL, 1, &result) == OS_EINVALPARAMS);
    request.Minimum = 0;
    CHECK(InterruptGroupCreate(&request, 1, &result) == OS_EINVALPARAMS);
    request.Minimum = 2;
    CHECK(InterruptGroupCreate(&request, 1, &result) == OS_EOK);
    CHECK(result.Count == 4 && result.Kind == InterruptSourceMessage);
    // A group handle keeps the group tag in its low 16 bits, where an
    // interrupt ID keeps its table index, so interrupt calls never find it.
    CHECK((result.Handle & 0xFFFFU) == INTERRUPT_GROUP_TAG && (result.Handle >> 16) != 0);
    CHECK(InterruptGet(result.Handle) == NULL);
    CHECK(InterruptSetEnabled(result.Handle, 1) == OS_EINVALPARAMS);
    CHECK(ScInterruptEnable(result.Handle) == OS_EPERMISSIONS);
    CHECK(ScInterruptRelease(result.Handle) == OS_EPERMISSIONS);
    CHECK(InterruptGroupGetMessage(InterruptGroupCallerKernel, result.Handle, 4, &sentinel) == OS_EINVALPARAMS);
    CHECK(sentinel.Address == 123 && sentinel.Data == 456);
    CHECK(InterruptGroupBind(InterruptGroupCallerKernel, result.Handle, 4, &resources) == OS_EINVALPARAMS);
    CHECK(InterruptGroupCreate(&request, 1, &second) == OS_EBUSY);
    CHECK(second.Handle == 0);
    for (uint32_t i = 0; i < result.Count; i++) {
        CHECK(InterruptGroupGetMessage(InterruptGroupCallerKernel, result.Handle, i, &messages[i]) == OS_EOK);
        CHECK(messages[i].Address == 0xFEE02000 && messages[i].Data == 224 + i);
        CHECK(InterruptGroupBind(InterruptGroupCallerKernel, result.Handle, i, &resources) == OS_EOK);
        if (i + 1 < result.Count) {
            enables = g_enableCalls;
            CHECK(InterruptGroupSetEnabled(InterruptGroupCallerKernel, result.Handle, 1) == OS_EINVALPARAMS);
            CHECK(g_enableCalls == enables);
        }
    }
    calls = g_handlerCalls;
    for (uint32_t i = 0; i < result.Count; i++) {
        InterruptHandle(NULL, messages[i].Data);
    }
    CHECK(g_handlerCalls == calls);
    // Inject an interrupt each time hardware is enabled. The group gate must
    // block it, even if a later enable fails and triggers rollback.
    g_dispatchOnConfigure = 1;
    g_failEnableCall = g_enableCalls + 2;
    CHECK(InterruptGroupSetEnabled(InterruptGroupCallerKernel, result.Handle, 1) == OS_EUNKNOWN);
    CHECK(g_handlerCalls == calls);
    for (uint32_t i = 0; i < result.Count; i++) {
        CHECK(__TableEntry(messages[i].Data)->EnabledCount == 0);
    }
    g_failEnableCall = 0;
    CHECK(InterruptGroupSetEnabled(InterruptGroupCallerKernel, result.Handle, 1) == OS_EOK);
    g_dispatchOnConfigure = 0;
    CHECK(InterruptGroupUnbind(InterruptGroupCallerKernel, result.Handle) == OS_EBUSY);
    CHECK(InterruptGroupBind(InterruptGroupCallerKernel, result.Handle, 0, &resources) == OS_EBUSY);
    for (uint32_t i = 0; i < result.Count; i++) {
        InterruptHandle(NULL, messages[i].Data);
    }
    CHECK(g_handlerCalls == calls + 4);
    CHECK(InterruptGroupSetEnabled(InterruptGroupCallerKernel, result.Handle, 0) == OS_EOK);
    for (uint32_t i = 0; i < result.Count; i++) {
        InterruptHandle(NULL, messages[i].Data);
    }
    CHECK(g_handlerCalls == calls + 4);
    CHECK(InterruptGroupUnbind(InterruptGroupCallerKernel, result.Handle) == OS_EOK);
    CHECK(InterruptGroupRelease(InterruptGroupCallerKernel, result.Handle) == OS_EOK);
    CHECK(InterruptGroupRelease(InterruptGroupCallerKernel, result.Handle) == OS_ENOENT);
    __CheckEmpty();

    // Single-message policy is expressed by an exact count, not a PCI mode.
    request.Kind = InterruptSourceMessage;
    request.Optimal = 1;
    CHECK(InterruptGroupCreate(&request, 1, &result) == OS_EINVALPARAMS);
    request.Minimum = 1;
    CHECK(InterruptGroupCreate(&request, 1, &result) == OS_EOK);
    CHECK(result.Count == 1 && result.Kind == InterruptSourceMessage);
    // Skip an occupied vector and negotiate independent message vectors.
    request.Optimal = 4;
    request.Minimum = 2;
    request.Kind = InterruptSourceMessage;
    CHECK(InterruptGroupCreate(&request, 1, &second) == OS_EOK);
    CHECK(second.Count == 3 && second.Handle != result.Handle);
    CHECK(InterruptGroupGetMessage(InterruptGroupCallerKernel, second.Handle, 0, &sentinel) == OS_EOK);
    CHECK(sentinel.Data == 225);
    CHECK(InterruptGroupRelease(InterruptGroupCallerKernel, second.Handle) == OS_EOK);
    request.Minimum = 4;
    CHECK(InterruptGroupCreate(&request, 1, &second) == OS_EBUSY);
    CHECK(g_liveDescriptors == g_registryAllocations + 2); // Only the first group and its vector remain.
    CHECK(InterruptGroupRelease(InterruptGroupCallerKernel, result.Handle) == OS_EOK);
    for (uint32_t i = 224; i < 228; i++) {
        CHECK(__TableEntry(i)->Penalty == 0);
        CHECK(atomic_load(&__TableEntry(i)->Descriptor) == NULL);
    }
    __CheckEmpty();

    // Keep the whole group when only some user mappings could be cleaned up.
    request.Minimum = 2;
    request.ControllerID = g_testMessageDomain;
    CHECK(InterruptGroupCreate(&request, 0, &result) == OS_EOK);
    g_cloneCalls = 0;
    g_failClone = 2;
    CHECK(InterruptGroupBind(InterruptGroupCallerKernel, result.Handle, 0, &resources) == OS_EOK);
    CHECK(InterruptGroupBind(InterruptGroupCallerKernel, result.Handle, 1, &resources) == OS_EUNKNOWN);
    CHECK(InterruptGroupSetEnabled(InterruptGroupCallerKernel, result.Handle, 1) == OS_EINVALPARAMS);
    g_failClone = 0;
    g_failUnmap = 1;
    CHECK(InterruptGroupRelease(InterruptGroupCallerKernel, result.Handle) == OS_EUNKNOWN);
    CHECK(g_liveDescriptors == g_registryAllocations + 5 && g_liveMappings == 1);
    CHECK(InterruptGroupSetEnabled(InterruptGroupCallerKernel, result.Handle, 1) == OS_EBUSY);
    g_failUnmap = 0;
    CHECK(InterruptGroupRelease(InterruptGroupCallerKernel, result.Handle) == OS_EOK);
    request.ControllerID = UUID_INVALID;
    __CheckEmpty();

    // The kernel never falls back from messages to lines. PCI policy owns that.
    g_messageVectors = 0;
    request.Minimum = 1;
    request.Kind = InterruptSourceMessage;
    CHECK(InterruptGroupCreate(&request, 1, &result) == OS_ENOTSUPPORTED);
    request.Kind = InterruptSourceLine;
    request.Line.Line = g_testIndex;
    request.Optimal = 1;
    CHECK(InterruptGroupCreate(&request, 1, &result) == OS_EOK);
    CHECK(result.Kind == InterruptSourceLine && result.Count == 1);
    CHECK(InterruptGroupGetMessage(InterruptGroupCallerKernel, result.Handle, 0, &sentinel) == OS_ENOTSUPPORTED);
    CHECK(InterruptGroupRelease(InterruptGroupCallerKernel, result.Handle) == OS_EOK);
    request.Minimum = 2;
    CHECK(InterruptGroupCreate(&request, 1, &result) == OS_EINVALPARAMS);
    __CheckEmpty();
    puts("Interrupt groups: independent MSI-X, single MSI, gating, rollback, exhaustion and teardown passed");
}

#ifdef INTERRUPT_WINDOWS_HOST_TEST
// Keep Windows SDK headers out of the kernel-header translation unit.
__declspec(dllimport) void* __stdcall CreateThread(void*, size_t,
    unsigned long (__stdcall*)(void*), void*, unsigned long, unsigned long*);
__declspec(dllimport) unsigned long __stdcall WaitForSingleObject(void*, unsigned long);
__declspec(dllimport) int __stdcall CloseHandle(void*);
static _Atomic(unsigned int) g_claimedMessages[16];

static unsigned long __stdcall
__GroupWorker(void* context)
{
    (void)context;
    for (unsigned int iteration = 0; iteration < 250; iteration++) {
        InterruptGroupRequest_t request = {
            .Minimum = 1, .Optimal = iteration % 2 ? 1 : 2,
            .Kind = InterruptSourceMessage
        };
        InterruptGroupResult_t result;
        InterruptMessage_t messages[2];
        CHECK(InterruptGroupCreate(&request, 1, &result) == OS_EOK);
        CHECK(result.Count == (iteration % 2 ? 1U : 2U));
        for (uint32_t i = 0; i < result.Count; i++) {
            CHECK(InterruptGroupGetMessage(InterruptGroupCallerKernel, result.Handle, i, &messages[i]) == OS_EOK);
            CHECK(atomic_exchange(&g_claimedMessages[messages[i].Data - 224], 1) == 0);
        }
        for (uint32_t i = 0; i < result.Count; i++) {
            CHECK(atomic_exchange(&g_claimedMessages[messages[i].Data - 224], 0) == 1);
        }
        CHECK(InterruptGroupRelease(InterruptGroupCallerKernel, result.Handle) == OS_EOK);
    }
    return 0;
}

static void __TestConcurrentGroups(void)
{
    void* threads[4];
    g_messageVectors = 16;
    for (unsigned int i = 0; i < 4; i++) {
        threads[i] = CreateThread(NULL, 0, __GroupWorker, NULL, 0, NULL);
        CHECK(threads[i] != NULL);
    }
    for (unsigned int i = 0; i < 4; i++) {
        CHECK(WaitForSingleObject(threads[i], 30000) == 0);
        CHECK(CloseHandle(threads[i]));
    }
    for (unsigned int i = 224; i < 240; i++) {
        CHECK(__TableEntry(i)->Penalty == 0);
        CHECK(atomic_load(&__TableEntry(i)->Descriptor) == NULL);
    }
    CHECK(g_groups == NULL);
    g_messageVectors = 0;
    __CheckEmpty();
    puts("Interrupt groups: 1000 allocations/releases across four concurrent threads passed");
}
#endif

// The group generation is the upper 16 bits of a handle. The last generation
// still makes a valid handle, and after it no group can be created, so a
// released handle never names a newer group.
static void
__TestGroupGeneration(void)
{
    InterruptGroupRequest_t request = {
        .Minimum = 1, .Optimal = 1, .Kind = InterruptSourceMessage
    };
    InterruptGroupResult_t result = {0};
    uint32_t saved = g_groupGeneration;

    g_messageVectors = 4;
    g_groupGeneration = UINT16_MAX - 1U;
    CHECK(InterruptGroupCreate(&request, 1, &result) == OS_EOK);
    CHECK(result.Handle == 0xFFFFFFFFU && result.Handle != UUID_INVALID);
    CHECK(InterruptGet(result.Handle) == NULL);
    CHECK(InterruptGroupRelease(InterruptGroupCallerKernel, result.Handle) == OS_EOK);
    result.Handle = 0;
    CHECK(InterruptGroupCreate(&request, 1, &result) == OS_EOOM && result.Handle == 0);
    CHECK(g_groupGeneration == UINT16_MAX && g_groups == NULL);
    g_groupGeneration = saved;
    g_messageVectors = 0;
    __CheckEmpty();
    puts("Interrupt groups: last generation and exhaustion passed");
}

static void __TestPciRetirement(void)
{
    InterruptGroupRequest_t request = {
        .ControllerID = g_testMessageDomain,
        .Minimum = 1, .Optimal = 1, .Kind = InterruptSourceMessage
    };
    InterruptGroupResult_t first, second;
    DeviceInterruptMessage_t firstMessage, secondMessage;
    InterruptResourceTable_t resources = { .Handler = __CountHandler };
    SystemInterrupt_t* tombstone;
    uuid_t retired;
    unsigned calls;
    g_messageVectors = 2;
    CHECK(ScInterruptAllocate(&request, &first) == OS_EOK);
    CHECK(ScInterruptGetMessage(first.Handle, 0, &firstMessage) == OS_EOK);
    CHECK(firstMessage.AddressLow == 0xfee02000 && firstMessage.AddressHigh == 0);
    CHECK(InterruptGroupBind(InterruptGroupCallerKernel, first.Handle, 0, &resources) == OS_EOK);
    CHECK(ScInterruptEnable(first.Handle) == OS_EOK);
    CHECK(ScInterruptRelease(first.Handle) == OS_EOK);
    CHECK(g_groups == NULL && g_liveMappings == 0);
    tombstone = atomic_load(&__TableEntry(firstMessage.Data)->Descriptor);
    CHECK(tombstone != NULL && tombstone->BindingState == InterruptBindingUnbound && !atomic_load(&tombstone->Enabled));
    CHECK(tombstone->GroupEnabled == &g_retiredGroupEnabled);
    retired = tombstone->Id;
    CHECK(ScInterruptAllocate(&request, &second) == OS_EOK);
    CHECK(ScInterruptGetMessage(second.Handle, 0, &secondMessage) == OS_EOK);
    CHECK(secondMessage.Data != firstMessage.Data);
    calls = g_handlerCalls;
    InterruptHandle(NULL, firstMessage.Data);
    CHECK(g_handlerCalls == calls);
    // These groups were never enabled, so no late messages prevent reuse.
    CHECK(ScInterruptRelease(second.Handle) == OS_EOK);
    CHECK(ScInterruptAllocate(&request, &second) == OS_EOK);
    CHECK(ScInterruptGetMessage(second.Handle, 0, &secondMessage) == OS_EOK);
    CHECK(secondMessage.Data != firstMessage.Data);
    CHECK(InterruptGroupBind(InterruptGroupCallerKernel, second.Handle, 0, &resources) == OS_EOK);
    CHECK(ScInterruptEnable(second.Handle) == OS_EOK);
    CHECK(ScInterruptRelease(second.Handle) == OS_EOK);
    uuid_t secondRetired = atomic_load(&__TableEntry(secondMessage.Data)->Descriptor)->Id;
    CHECK(ScInterruptAllocate(&request, &second) == OS_EBUSY);
    calls = g_handlerCalls;
    InterruptHandle(NULL, LOWORD(retired));
    InterruptHandle(NULL, LOWORD(secondRetired));
    CHECK(g_handlerCalls == calls);
    // Remove the retired descriptor here. In production it stays until reboot.
    CHECK(InterruptUnregister(retired) == OS_EOK);
    CHECK(InterruptUnregister(secondRetired) == OS_EOK);
    g_messageVectors = 0;
    __CheckEmpty();
    puts("PCI vector retirement: late messages suppressed and enabled vectors not reused passed");
}

static void
__TestPciMsixRetirement(void)
{
    InterruptGroupRequest_t request = {
        .ControllerID = g_testMessageDomain,
        .Minimum = 2, .Optimal = 2, .Kind = InterruptSourceMessage
    };
    InterruptGroupResult_t result;
    InterruptBindRequest_t bind = { .Resources.Handler = __CountHandler };
    DeviceInterruptMessage_t messages[2];
    SystemInterrupt_t* tombstone;
    uuid_t retired[2];
    unsigned int calls;
    unsigned int i;

    g_messageVectors = 2;
    CHECK(ScInterruptAllocate(&request, &result) == OS_EOK && result.Count == 2);
    for (i = 0; i < 2; i++) {
        CHECK(ScInterruptGetMessage(result.Handle, i, &messages[i]) == OS_EOK);
        bind.Index = i;
        CHECK(ScInterruptBind(result.Handle, &bind) == OS_EOK);
    }
    CHECK(ScInterruptEnable(result.Handle) == OS_EOK);
    CHECK(ScInterruptRelease(result.Handle) == OS_EOK);
    CHECK(g_groups == NULL && g_liveMappings == 0);
    calls = g_handlerCalls;
    for (i = 0; i < 2; i++) {
        tombstone = atomic_load(&__TableEntry(messages[i].Data)->Descriptor);
        CHECK(tombstone != NULL && tombstone->BindingState == InterruptBindingUnbound && !atomic_load(&tombstone->Enabled));
        CHECK(tombstone->GroupEnabled == &g_retiredGroupEnabled);
        retired[i] = tombstone->Id;
        InterruptHandle(NULL, messages[i].Data);
    }
    CHECK(g_handlerCalls == calls);
    CHECK(ScInterruptAllocate(&request, &result) == OS_EBUSY);
    for (i = 0; i < 2; i++) {
        InterruptHandle(NULL, messages[i].Data);
        CHECK(g_handlerCalls == calls);
        CHECK(InterruptUnregister(retired[i]) == OS_EOK);
    }
    g_messageVectors = 0;
    __CheckEmpty();
    puts("PCI MSI-X retirement: all enabled vectors retained and late dispatch suppressed passed");
}

// The resolve calls and the six bus calls need interrupt-host, which only
// deviced holds. A driver's capabilities are refused for each of them, and
// interrupt-host alone passes, without device management. The calls on a
// driver's own group keep needing only interrupt-control, and interrupt-host
// includes it. A polled driver without interrupt-control is refused each of
// those six calls, and nothing changes.
static void
__TestInterruptHostCapability(void)
{
    const InterruptMessageControllerIdentity_t messageQuery = {
        .Version = 1, .Kind = InterruptMessageControllerKindPlatform
    };
    InterruptLineSourceIdentity_t lineQuery = { .Version = 1, .FirmwareController = 81 };
    InterruptGroupRequest_t       request = {
        .Minimum = 1, .Optimal = 1, .Kind = InterruptSourceMessage
    };
    InterruptBindRequest_t        bind = { .Resources.Handler = __CountHandler };
    InterruptResourceTable_t      resources = { .Handler = __CountHandler };
    InterruptBusVector_t          vectors[1] = { 0 };
    InterruptBusAttachRequest_t   attach = {
        .Principal = 2, .Device = 42, .Count = 1, .Vectors = vectors
    };
    InterruptGroupResult_t        group;
    InterruptGroupResult_t        refused = { .Handle = 0xdead };
    DeviceInterruptMessage_t      message;
    unsigned int                  allocations;
    uuid_t                        controller = 0xdead;
    uuid_t                        handler = 0xdead;

    request.ControllerID = g_testMessageDomain;
    g_messageVectors = 1;

    g_callerCapabilities = __TEST_DRIVER_CAPABILITIES;
    CHECK(DeviceInterruptMessageControllerResolve(&messageQuery, &controller) == OS_EPERMISSIONS);
    CHECK(DeviceInterruptLineSourceResolve(&lineQuery, &controller) == OS_EPERMISSIONS);
    CHECK(DeviceInterruptBusHandlerCreate(&handler) == OS_EPERMISSIONS);
    CHECK(DeviceInterruptBusHandlerBind(1, &resources) == OS_EPERMISSIONS);
    CHECK(DeviceInterruptBusHandlerRelease(1) == OS_EPERMISSIONS);
    CHECK(DeviceInterruptBusAttach(&attach) == OS_EPERMISSIONS);
    CHECK(DeviceInterruptBusStatus(1, 2, 42) == OS_EPERMISSIONS);
    CHECK(DeviceInterruptBusClose(1, 2, 42) == OS_EPERMISSIONS);
    CHECK(controller == 0xdead && handler == 0xdead && g_busHandlers == NULL);

    // The same driver can still use its own group.
    CHECK(ScInterruptAllocate(&request, &group) == OS_EOK);
    CHECK(ScInterruptGetMessage(group.Handle, 0, &message) == OS_EOK);
    CHECK(ScInterruptBind(group.Handle, &bind) == OS_EOK);
    CHECK(ScInterruptDisable(group.Handle) == OS_EOK);
    // Disable unbinds the handler. Enable then passes the capability check and
    // is refused for the missing binding, so no message is enabled. An enabled
    // message would keep its slot after the release.
    CHECK(ScInterruptEnable(group.Handle) == OS_EINVALPARAMS);
    CHECK(ScInterruptRelease(group.Handle) == OS_EOK);

    // A polled driver (deviceio-access only, as brcm-soc) is refused each
    // call on a group. The group comes from a caller with interrupt-control.
    CHECK(ScInterruptAllocate(&request, &group) == OS_EOK);
    allocations = atomic_load(&g_allocationCalls);
    memset(&message, 0xA5, sizeof(message));
    g_callerCapabilities = CAPABILITY_DEVICEIO_ACCESS;
    CHECK(ScInterruptAllocate(&request, &refused) == OS_EPERMISSIONS);
    CHECK(ScInterruptGetMessage(group.Handle, 0, &message) == OS_EPERMISSIONS);
    CHECK(ScInterruptBind(group.Handle, &bind) == OS_EPERMISSIONS);
    CHECK(ScInterruptEnable(group.Handle) == OS_EPERMISSIONS);
    CHECK(ScInterruptDisable(group.Handle) == OS_EPERMISSIONS);
    CHECK(ScInterruptRelease(group.Handle) == OS_EPERMISSIONS);
    CHECK(refused.Handle == 0xdead && message.Data == 0xA5A5A5A5U);
    CHECK(atomic_load(&g_allocationCalls) == allocations);

    // Nothing was bound or released, so the group is still usable.
    g_callerCapabilities = __TEST_DRIVER_CAPABILITIES;
    CHECK(ScInterruptBind(group.Handle, &bind) == OS_EOK);
    CHECK(ScInterruptDisable(group.Handle) == OS_EOK);
    CHECK(ScInterruptRelease(group.Handle) == OS_EOK);
    __CheckEmpty();

    // interrupt-host alone passes each check. Where a call would change
    // state, a failed copy of its input shows that the check was passed.
    g_callerCapabilities = CAPABILITY_INTERRUPT_HOST;
    CHECK(DeviceInterruptMessageControllerResolve(&messageQuery, &controller) == OS_EOK);
    CHECK(controller == g_testMessageDomain);
    g_failCopy = 1;
    CHECK(DeviceInterruptLineSourceResolve(&lineQuery, &controller) == OS_EINVALPARAMS);
    CHECK(DeviceInterruptBusAttach(&attach) == OS_EINVALPARAMS);
    g_failCopy = 0;
    CHECK(DeviceInterruptBusHandlerCreate(&handler) == OS_EOK);
    g_failCopy = 1;
    CHECK(DeviceInterruptBusHandlerBind(handler, &resources) == OS_EINVALPARAMS);
    g_failCopy = 0;
    CHECK(DeviceInterruptBusHandlerRelease(handler) == OS_EOK);
    CHECK(DeviceInterruptBusStatus(0, 2, 42) == OS_EINVALPARAMS);
    CHECK(DeviceInterruptBusClose(0, 2, 42) == OS_EINVALPARAMS);
    CHECK(ScInterruptAllocate(&request, &group) == OS_EOK);
    CHECK(ScInterruptRelease(group.Handle) == OS_EOK);

    g_callerCapabilities = CAPABILITY_ALL;
    g_messageVectors = 0;
    CHECK(g_busHandlers == NULL);
    __CheckEmpty();
    puts("Interrupt host: resolve and bus calls refused for a driver and allowed with interrupt-host alone, "
         "group calls refused without interrupt-control passed");
}

#include "interrupt_reserve_message.inc"
#include "interrupt_controller_test.inc"

#include "interrupt_completion_test.inc"
#include "native_interrupt_test.inc"
#include "interrupt_cascade_test.inc"
#include "interrupt_event_test.inc"
#include "interrupt_oneshot_test.inc"

int main(void)
{
    const InterruptMessageControllerIdentity_t query = {
        .Version = 1, .Kind = InterruptMessageControllerKindPlatform
    };
    SystemInterruptController_t* controller;

    // Platform discovery happens before any user requests, even on a host with
    // no published PCI devices. Tests vary capacity afterwards to model exhaustion.
    __TestLocalReservationBeforeDiscovery();
    CHECK(SystemInterruptsInitialize() == OS_EOK);
    CHECK(g_interruptControllers == NULL);
    CHECK(InterruptIncreasePenalty(-1) == OS_EINVALPARAMS);
    CHECK(InterruptIncreasePenalty(MAX_SUPPORTED_INTERRUPTS) == OS_EINVALPARAMS);
    g_messageVectors = 2;
    CHECK(SystemInterruptsInitialize() == OS_EOK);
    CHECK(InterruptMessageControllerResolve(&query, &g_testMessageDomain) == OS_EOK);
    g_registryAllocations = 1;
    g_messageVectors = 0;
    __AddTestLines(0, INT_MAX);
    __TestIoMapSyscall();
    __TestRegistration();
    __TestLifecycle();
    __TestReleaseReclaims();
    __TestTableLeaves();
    __TestDiagnostics();
    __TestGate();
    __TestGroupCaller();
    __TestDdk();
    __TestDdkDisableRetry();
    __RemoveTestLines();
    __TestMixedControllerComponents();
    __TestLineControllers();
    __AddTestLines((int)g_testIndex, 8);
    __TestControllerBoundary();
    __TestInterruptHostCapability();
    __TestControllerBackends();
    __TestPciFunctionIdentity();
    __TestPciFunctionRegistration();
    __TestPciFunctionHook();
    __TestMessageQuery();
    __TestGroups();
    __TestGroupGeneration();
    __TestCommonMessageReservations();
    __TestPciRetirement();
    __TestPciMsixRetirement();
    __TestLateWrites();
    __TestDiscardFailure();
    __TestCompletionBindings();
    __TestGroupAttachment();
    __TestBindBusHandler();
    __TestProcessExit();
    __TestBusProcessExit();
    __TestProcessExitWaits();
    __TestProcessExitFailures();
    __RemoveTestLines();
    // This creates controller 77 for the test line, and the later cases use it.
    __TestNativeInterrupts();
    __TestCascadeControllers();
    __TestInterruptEvents();
    __TestOneShotLines();
#ifdef INTERRUPT_WINDOWS_HOST_TEST
    __TestConcurrentGroups();
#endif
    // Only the harness simulates shutdown; production domains live until reboot.
    while (g_interruptControllers != NULL) {
        controller = g_interruptControllers;
        g_interruptControllers = controller->Link;
        kfree(controller);
    }
    g_registryAllocations = 0;
    __CheckEmpty();
    return 0;
}
