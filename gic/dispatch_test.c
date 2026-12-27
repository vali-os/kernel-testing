// Check the AArch64 interrupt dispatch path end to end: the production
// interrupts.c, gic-table.c and gicv3.c run against the shared GICv3 register
// model (gicv3_model.inc). interrupts.c uses raw AArch64 instructions (dsb,
// daif), so this test is built as a freestanding AArch64 program and run
// under qemu-aarch64 user mode, without a C library.
//
// The shared interrupt core is replaced by stubs that record what the
// architecture code asked for. InterruptHandle stands in for the shared
// dispatcher. Like the real one, it completes the interrupt through
// InterruptsAcknowledge before it returns.
// The fake device pool of gicv3_model.inc hands out host addresses as
// physical addresses. An identity limit above every user address makes
// Arm64RamKernelAddress return them unchanged.
#define ARM64_BOOT_IDENTITY_LIMIT (1ULL << 47)

#include <assert.h>
#include <stdint.h>
#include <string.h>
#include <component/cpu.h>
#include <machine.h>
#include <log.h>
#include <spinlock.h>
#include <debug.h>
#include <arch/interrupts.h>
#include <arch/utils.h>
#include <interrupts/controller.h>
#include "../../kernel/components/cpu_private.h"
#include <arm64/cpu.h>
#include <arm64/gic.h>
#include <arm64/gic-ids.h>
#include <arm64/interrupts.h>
#include <arm64/memory.h>
#include <arm64/platform.h>

#include "gicv3_model.inc"

// Linux AArch64 system call numbers used by this freestanding program.
#define SYSCALL_WRITE      64
#define SYSCALL_EXIT       93
#define SYSCALL_KILL       129
#define SYSCALL_GETPID     172
#define SIGNAL_ABORT       6
#define STANDARD_OUTPUT    1
#define STANDARD_ERROR     2

// Called from the IRQ vector in vectors.S (declared in <arm64/interrupts.h>).

const struct Arm64GicOperations g_arm64GicV2;
struct Arm64CpuLocal            g_arm64CpuLocals[ARM64_CPU_COUNT];

static Context_t    g_switchedContext;
static unsigned int g_dispatchCount;
static int          g_dispatchIndex;
static unsigned int g_dispatchEoiCount;
static unsigned int g_fatalCount;
static unsigned int g_fatalEoiCount;
static unsigned int g_enterCount;
static unsigned int g_advanceCount;
static unsigned int g_exitCount;
static unsigned int g_exitEoiCount;
static uint32_t     g_platformGicId;
static uint32_t     g_platformCount;
static unsigned int g_boardInitCalls;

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

size_t
strlen(
    _In_ const char* string)
{
    size_t length = 0;

    while (string[length]) {
        length++;
    }
    return length;
}

int
strcmp(
    _In_ const char* first,
    _In_ const char* second)
{
    while (*first && *first == *second) {
        first++;
        second++;
    }
    return (unsigned char)*first - (unsigned char)*second;
}

void*
memset(
    _In_ void*  destination,
    _In_ int    value,
    _In_ size_t length)
{
    unsigned char* bytes = destination;

    while (length--) {
        *bytes++ = (unsigned char)value;
    }
    return destination;
}

void*
memcpy(
    _In_ void*       destination,
    _In_ const void* source,
    _In_ size_t      length)
{
    unsigned char*       to = destination;
    const unsigned char* from = source;

    while (length--) {
        *to++ = *from++;
    }
    return destination;
}

static void
__Print(
    _In_ int         descriptor,
    _In_ const char* text)
{
    __Syscall(SYSCALL_WRITE, descriptor, (long)text, (long)strlen(text));
}

// Called by assert from the Vali C library headers. Report the failed check,
// then end the process with SIGABRT, as a hosted assert would.
void
_assert_panic(
    _In_ const char* text)
{
    __Print(STANDARD_ERROR, text);
    __Print(STANDARD_ERROR, "\n");
    __Syscall(SYSCALL_KILL, __Syscall(SYSCALL_GETPID, 0, 0, 0), SIGNAL_ABORT, 0);
    __Syscall(SYSCALL_EXIT, 1, 0, 0);
    __builtin_unreachable();
}

uuid_t
ArchGetProcessorCoreId(void)
{
    return g_current;
}

// The line controller that ArchInterruptInitialize creates.
static SystemInterruptLineController_t g_lineController;
static uuid_t                          g_lineControllerId;
static unsigned int                    g_lineControllerCalls;
static oserr_t                         g_lineControllerStatus = OS_EOK;

oserr_t
Arm64BoardInterruptInitialize(
    _In_ uint32_t gicId,
    _In_ uint32_t interruptCount)
{
    assert(g_lineControllerCalls == 1);
    g_boardInitCalls++;
    g_platformGicId = gicId;
    g_platformCount = interruptCount;
    return OS_EOK;
}

// The number of SGIs that are taken, from the first one that can be reserved.
static int g_takenSgis;

int
InterruptGetLeastLoaded(
    _In_ int interruptVectors[],
    _In_ int count)
{
    assert(count == ARM64_GIC_ALLOCATABLE_SGI_COUNT);
    return g_takenSgis < count ? interruptVectors[g_takenSgis] : INTERRUPT_NONE;
}

void
DebugPanic(
    _In_ int         fatalityScope,
    _In_ Context_t*  context,
    _In_ const char* message,
    ...)
{
    (void)context;
    (void)message;
    assert(fatalityScope == FATAL_SCOPE_KERNEL);
    g_fatalCount++;
    g_fatalEoiCount = g_eoiCount;
}

void
CpuCoreEnterInterrupt(
    _In_ Context_t* interruptContext)
{
    (void)interruptContext;
    assert(g_advanceCount == g_enterCount && g_eoiCount == 0);
    g_enterCount++;
}

void
Arm64TimerAdvance(
    _In_ int preemptive)
{
    assert(preemptive == 0 && g_enterCount == g_advanceCount + 1 && g_eoiCount == 0);
    g_advanceCount++;
}

Context_t*
CpuCoreExitInterrupt(
    _In_ Context_t* interruptContext)
{
    (void)interruptContext;
    assert(g_advanceCount == g_exitCount + 1);
    g_exitCount++;
    g_exitEoiCount = g_eoiCount;
    return &g_switchedContext;
}

Context_t*
InterruptHandle(
    _In_ Context_t* context,
    _In_ int        tableIndex)
{
    g_dispatchCount++;
    g_dispatchIndex = tableIndex;
    g_dispatchEoiCount = g_eoiCount;
    ArchInterruptAcknowledge(0, (uint32_t)tableIndex);
    return context;
}

oserr_t
CreateInterruptController(
    _In_     uuid_t                                id,
    _In_     int                                   interruptLineBase,
    _In_     int                                   numberOfInterrupts,
    _In_     const struct InterruptLineOperations* operations,
    _In_Opt_ void*                                 context)
{
    g_lineControllerCalls++;
    g_lineControllerId = id;
    g_lineController = (SystemInterruptLineController_t) {
        .InterruptLineBase      = interruptLineBase,
        .NumberOfInterruptLines = numberOfInterrupts,
        .Operations             = *operations,
        .Context                = context
    };
    return g_lineControllerStatus;
}

// Verify that ArchInterruptInitialize refuses invalid versions, GIC driver
// init failures, and line controller creation failures without marking the
// boot CPU ready or invoking board interrupt setup.
static void
__CheckInitErrors(void)
{
    // Unsupported GIC version.
    __Reset();
    g_arm64Platform.Gic.GicId = 42;
    g_arm64Platform.Gic.Version = 0;
    g_lineControllerCalls = 0;
    g_lineControllerStatus = OS_EOK;
    g_boardInitCalls = 0;
    assert(ArchInterruptInitialize() == OS_ENOTSUPPORTED);
    assert(g_lineControllerCalls == 0 && g_boardInitCalls == 0);
    assert(g_cores[0].PlatformData.Gic.Ready == 0);

    // GIC driver initialization failure (mapping the distributor fails).
    __Reset();
    g_arm64Platform.Gic.GicId = 42;
    g_denyMap = 1;
    g_lineControllerCalls = 0;
    g_lineControllerStatus = OS_EOK;
    g_boardInitCalls = 0;
    assert(ArchInterruptInitialize() != OS_EOK);
    assert(g_lineControllerCalls == 0 && g_boardInitCalls == 0);
    assert(g_cores[0].PlatformData.Gic.Ready == 0);
    g_denyMap = 0;

    // Line controller registration failure.
    __Reset();
    __SetExtendedRange(64);
    g_arm64Platform.Gic.GicId = 42;
    g_lineControllerCalls = 0;
    g_lineControllerStatus = OS_EOOM;
    g_boardInitCalls = 0;
    assert(ArchInterruptInitialize() == OS_EOOM);
    assert(g_lineControllerCalls == 1 && g_boardInitCalls == 0);
    assert(g_cores[0].PlatformData.Gic.Ready == 0);
}

// Reset the model with 128 classic IDs and extendedCount extended SPIs, and
// with LPI support when lpis is set, then run the production interrupt setup
// on it.
static void
__Boot(
    _In_ unsigned int extendedCount,
    _In_ int          lpis)
{
    __Reset();
    __SetExtendedRange(extendedCount);
    if (lpis) {
        __SetLpiSupport();
    }
    g_arm64Platform.Gic.GicId = 42;
    g_dispatchCount = g_fatalCount = g_enterCount = g_advanceCount = g_exitCount = 0;
    g_lineControllerCalls = 0;
    g_lineControllerId = 0;
    g_lineControllerStatus = OS_EOK;
    g_boardInitCalls = 0;
    g_platformGicId = 0;
    g_platformCount = 0;
    assert(ArchInterruptInitialize() == OS_EOK);
    assert(g_lineControllerCalls == 1 && g_lineControllerId == 42);
    assert(g_lineController.InterruptLineBase == 0);
    assert(g_lineController.NumberOfInterruptLines == ARM64_GIC_LINE_COUNT);
    assert(g_lineController.Operations.SetEnabled != NULL && g_lineController.Operations.CheckOneShot != NULL);
    assert(g_lineController.Operations.Mask != NULL && g_lineController.Operations.Unmask != NULL);
    assert(g_boardInitCalls == 1 && g_platformGicId == 42 && g_platformCount == 128);
    assert(g_cores[0].PlatformData.Gic.Ready == 1);
}

static oserr_t
__ResolveLine(
    _In_  int     line,
    _Out_ uuid_t* tableIndex)
{
    InterruptDescriptor_t descriptor;

    memset(&descriptor, 0, sizeof(descriptor));
    descriptor.Line = line;
    return ArchInterruptResolve(&descriptor, 0, tableIndex);
}

static oserr_t
__ConfigureLine(
    _In_ int line,
    _In_ int enable)
{
    InterruptControllerResource_t resource;

    memset(&resource, 0, sizeof(resource));
    resource.Line = line;
    return g_lineController.Operations.SetEnabled(g_lineController.Context, &resource, enable);
}

// Deliver one interrupt with the given IAR token and return the context the
// handler resumes. Counts are cleared first, so the caller checks only this
// delivery.
static Context_t*
__Deliver(
    _In_ uint32_t   token,
    _In_ Context_t* context)
{
    g_iar = token;
    g_eoi = UINT32_MAX;
    g_eoiCount = g_dispatchCount = g_fatalCount = 0;
    g_enterCount = g_advanceCount = g_exitCount = 0;
    g_dispatchIndex = -1;
    return Arm64HandleInterrupt(context);
}

// An ID with no table slot is completed with its own token and reported
// through FATAL, in that order, and never reaches the dispatcher.
static void
__CheckNoSlot(
    _In_ uint32_t token)
{
    Context_t context;

    assert(__Deliver(token, &context) == &context);
    assert(g_dispatchCount == 0);
    assert(g_eoiCount == 1 && g_eoi == token);
    assert(g_fatalCount == 1 && g_fatalEoiCount == 1);
}

static void
__CheckResolveAndConfigure(void)
{
    uuid_t       index;
    unsigned int id;

    // The table index is the GIC ID, for classic and extended IDs alike.
    assert(__ResolveLine(4096 + 5, &index) == OS_EOK && index == 4096 + 5);
    assert(__ResolveLine(4096 + 63, &index) == OS_EOK && index == 4096 + 63);
    assert(__ResolveLine(45, &index) == OS_EOK && index == 45);
    assert(__ResolveLine(16, &index) == OS_EOK && index == 16);

    // SGIs, special IDs, IDs above the classic range, the gap and extended IDs
    // past the reported range are refused.
    assert(__ResolveLine(INTERRUPT_SCHEDULER, &index) == OS_EINVALPARAMS);
    assert(__ResolveLine(7, &index) == OS_EINVALPARAMS);
    for (id = 1020; id <= 1023; id++) {
        assert(__ResolveLine(id, &index) == OS_EINVALPARAMS);
        assert(__ConfigureLine(id, 1) == OS_EINVALPARAMS);
    }
    assert(__ResolveLine(128, &index) == OS_EINVALPARAMS);
    assert(__ResolveLine(2000, &index) == OS_EINVALPARAMS);
    assert(__ResolveLine(4096 + 64, &index) == OS_EINVALPARAMS);

    // Configure programs the extended registers of ID 4133 (bit 5 of the
    // second enable word, edge trigger in bits 11:10 of the third ICFGR word)
    // and leaves the classic registers of ID 37 alone.
    assert(__ConfigureLine(4096 + 37, 1) == OS_EOK);
    assert(__Dist32(MODEL_ISENABLER_E + 4) == (1U << 5));
    assert(__Dist32(MODEL_ICFGR_E + 8) == (2U << 10));
    assert(!(__Dist32(0x104) & (1U << 5)));
    assert(__ConfigureLine(4096 + 37, 0) == OS_EOK);
    assert(__Dist32(MODEL_ISENABLER_E + 4) == 0);
    assert(__ConfigureLine(45, 1) == OS_EOK);
    assert(__Dist32(0x104) & (1U << 13));
    assert(__ConfigureLine(7, 1) == OS_EINVALPARAMS);
    assert(__ConfigureLine(128, 1) == OS_EINVALPARAMS);
    assert(__ConfigureLine(2000, 1) == OS_EINVALPARAMS);
    assert(__ConfigureLine(4096 + 64, 1) == OS_EINVALPARAMS);
}

// A software interrupt gets a free SGI. When all of them are taken, the answer is
// OS_EBUSY and the output keeps its value.
static void
__CheckSoftwareInterrupts(void)
{
    InterruptDescriptor_t descriptor;
    uuid_t                index = 0xdead;

    memset(&descriptor, 0, sizeof(descriptor));
    assert(ArchInterruptResolve(&descriptor, INTERRUPT_SOFT, &index) == OS_EOK);
    assert(index == ARM64_GIC_ALLOCATABLE_SGI_BASE);
    g_takenSgis = ARM64_GIC_ALLOCATABLE_SGI_COUNT - 1;
    assert(ArchInterruptResolve(&descriptor, INTERRUPT_SOFT, &index) == OS_EOK);
    assert(index == ARM64_GIC_ALLOCATABLE_SGI_BASE + ARM64_GIC_ALLOCATABLE_SGI_COUNT - 1);

    g_takenSgis = ARM64_GIC_ALLOCATABLE_SGI_COUNT;
    index = 0xdead;
    assert(ArchInterruptResolve(&descriptor, INTERRUPT_SOFT, &index) == OS_EBUSY);
    assert(index == 0xdead);
    g_takenSgis = 0;
}

// The line operations of the GIC for a one-shot line
// (docs/interrupt-oneshot-design.md, O7 and O8). Only a level SPI, classic or
// extended, that this GIC has can be one-shot. A PPI is private to one CPU and
// an edge needs no hold. The interrupt core refuses software and message
// interrupts itself. Mask and unmask change only the line's enable bit and keep
// its trigger.
static void
__CheckOneShotHooks(void)
{
    InterruptControllerResource_t resource;

    memset(&resource, 0, sizeof(resource));
    resource.AcpiConform = INTERRUPT_ACPICONFORM_TRIGGERMODE;
    resource.Line = 45;
    assert(g_lineController.Operations.CheckOneShot(g_lineController.Context, &resource) == OS_EOK);
    resource.Line = 4096 + 37;
    assert(g_lineController.Operations.CheckOneShot(g_lineController.Context, &resource) == OS_EOK);
    resource.Line = 30;
    assert(g_lineController.Operations.CheckOneShot(g_lineController.Context, &resource) == OS_ENOTSUPPORTED);
    resource.Line = 128;
    assert(g_lineController.Operations.CheckOneShot(g_lineController.Context, &resource) == OS_ENOTSUPPORTED);
    resource.Line = 4096 + 64;
    assert(g_lineController.Operations.CheckOneShot(g_lineController.Context, &resource) == OS_ENOTSUPPORTED);
    resource.Line = 45;
    resource.AcpiConform = 0;
    assert(g_lineController.Operations.CheckOneShot(g_lineController.Context, &resource) == OS_ENOTSUPPORTED);

    // ID 45 is bit 13 of the second enable word and bits 27:26 of the third
    // ICFGR word. ID 4133 is bit 5 of the second extended enable word.
    resource.AcpiConform = INTERRUPT_ACPICONFORM_TRIGGERMODE;
    assert(g_lineController.Operations.SetEnabled(g_lineController.Context, &resource, 1) == OS_EOK);
    assert(__Dist32(0x104) & (1U << 13));
    assert(!(__Dist32(0xc08) & (3U << 26)));
    g_lineController.Operations.Mask(g_lineController.Context, &resource);
    assert(!(__Dist32(0x104) & (1U << 13)) && !(__Dist32(0xc08) & (3U << 26)));
    g_lineController.Operations.Unmask(g_lineController.Context, &resource);
    assert(__Dist32(0x104) & (1U << 13));
    resource.Line = 4096 + 37;
    assert(g_lineController.Operations.SetEnabled(g_lineController.Context, &resource, 1) == OS_EOK);
    g_lineController.Operations.Mask(g_lineController.Context, &resource);
    assert(__Dist32(MODEL_ISENABLER_E + 4) == 0);
    g_lineController.Operations.Unmask(g_lineController.Context, &resource);
    assert(__Dist32(MODEL_ISENABLER_E + 4) == (1U << 5));
    assert(g_lineController.Operations.SetEnabled(g_lineController.Context, &resource, 0) == OS_EOK);
}

static void
__CheckDispatch(void)
{
    Context_t    context;
    unsigned int id;

    // An extended SPI reaches the dispatcher once, with its own ID as table
    // index. The EOI comes from InterruptsAcknowledge after that, with the
    // same ID as token.
    assert(__Deliver(4096 + 5, &context) == &context);
    assert(g_dispatchCount == 1 && g_dispatchIndex == 4096 + 5);
    assert(g_dispatchEoiCount == 0);
    assert(g_eoiCount == 1 && g_eoi == 4096 + 5);
    assert(g_fatalCount == 0);

    // A classic SPI uses its own number as table index.
    assert(__Deliver(45, &context) == &context);
    assert(g_dispatchCount == 1 && g_dispatchIndex == 45);
    assert(g_dispatchEoiCount == 0 && g_eoiCount == 1 && g_eoi == 45);

    // The scheduler SGI is handled here: enter, advance the timer, complete,
    // then exit with the context the scheduler picked.
    assert(__Deliver(INTERRUPT_SCHEDULER, &context) == &g_switchedContext);
    assert(g_dispatchCount == 0);
    assert(g_enterCount == 1 && g_advanceCount == 1 && g_exitCount == 1);
    assert(g_exitEoiCount == 1 && g_eoiCount == 1 && g_eoi == INTERRUPT_SCHEDULER);

    // Special IDs mean no interrupt was taken. Nothing is dispatched or completed.
    for (id = 1020; id <= 1023; id++) {
        assert(__Deliver(id, &context) == &context);
        assert(g_dispatchCount == 0 && g_eoiCount == 0 && g_fatalCount == 0);
    }

    // IDs that may not have a handler: past the classic count, past the
    // extended range, the gaps, the extended PPIs and an LPI.
    __CheckNoSlot(128);
    __CheckNoSlot(4096 + 64);
    __CheckNoSlot(2000);
    __CheckNoSlot(1056);
    __CheckNoSlot(6000);
    __CheckNoSlot(8193);
}

static void
__CheckFullRange(void)
{
    Context_t context;
    uuid_t    index;

    // With all 1024 extended SPIs, the last one, ID 5119, is a normal
    // interrupt: resolved, configured and dispatched with its own ID.
    __Boot(1024, 0);
    assert(__ResolveLine(5118, &index) == OS_EOK && index == 5118);
    assert(__ResolveLine(5119, &index) == OS_EOK && index == 5119);
    assert(__ConfigureLine(5119, 1) == OS_EOK);
    assert(__ConfigureLine(5119, 0) == OS_EOK);
    assert(__Deliver(5119, &context) == &context);
    assert(g_dispatchCount == 1 && g_dispatchIndex == 5119);
    assert(g_dispatchEoiCount == 0 && g_eoiCount == 1 && g_eoi == 5119);
    assert(g_fatalCount == 0);
    assert(__ResolveLine(5120, &index) == OS_EINVALPARAMS);
    __CheckNoSlot(5120);
    __CheckNoSlot(8192);
    __CheckNoSlot(10239);
}

// With LPIs on, the first and the last LPI of the block reach the dispatcher
// with their own ID as table index. The IDs on either side of the block do
// not. An LPI is a message interrupt, so it is refused as a device line,
// and it has no line registers to configure.
static void
__CheckLpis(void)
{
    Context_t context;
    uuid_t    index;

    __Boot(64, 1);
    assert(__Deliver(8192, &context) == &context);
    assert(g_dispatchCount == 1 && g_dispatchIndex == 8192);
    assert(g_dispatchEoiCount == 0 && g_eoiCount == 1 && g_eoi == 8192);
    assert(__Deliver(10239, &context) == &context);
    assert(g_dispatchCount == 1 && g_dispatchIndex == 10239);
    assert(g_dispatchEoiCount == 0 && g_eoiCount == 1 && g_eoi == 10239);
    assert(g_fatalCount == 0);
    __CheckNoSlot(8191);
    __CheckNoSlot(10240);
    assert(__ResolveLine(8192, &index) == OS_EINVALPARAMS);
    assert(__ResolveLine(10239, &index) == OS_EINVALPARAMS);
    assert(__ConfigureLine(8192, 1) == OS_EINVALPARAMS);

    // Refusing the line does not stop the LPI on the dispatch path.
    assert(__Deliver(8192, &context) == &context);
    assert(g_dispatchCount == 1 && g_dispatchIndex == 8192 && g_fatalCount == 0);

    // Without an ITS, LPIs stay off and every LPI is refused.
    __Boot(64, 0);
    __CheckNoSlot(8192);
    __CheckNoSlot(10239);
}

// The fixed device line hook accepts classic and extended SPIs by the GIC
// numbering, before and independent of what the controller reports.
static void
__CheckFixedLines(void)
{
    const int    accepted[] = {32, 1019, 4096, 4101, 5119};
    const int    refused[] = {-1, 0, 16, 31, 1020, 1023, 2000, 4095, 5120, 8192};
    unsigned int i;

    for (i = 0; i < sizeof(accepted) / sizeof(accepted[0]); i++) {
        assert(ArchInterruptValidateFixedLine(accepted[i]) == OS_EOK);
    }
    for (i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
        assert(ArchInterruptValidateFixedLine(refused[i]) == OS_EINVALPARAMS);
    }
}

void
_start(void)
{
    __CheckFixedLines();
    __CheckInitErrors();
    __Boot(64, 0);
    __CheckResolveAndConfigure();
    __CheckSoftwareInterrupts();
    __CheckOneShotHooks();
    __CheckDispatch();
    __CheckFullRange();
    __CheckLpis();
    __Print(STANDARD_OUTPUT, "AArch64 interrupt dispatch with extended SPIs and LPIs: PASS\n");
    __Syscall(SYSCALL_EXIT, 0, 0, 0);
    __builtin_unreachable();
}
