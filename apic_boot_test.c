// Run ApicInitialize (kernel/arch/x86/interrupts/apic/apicinit.c) with the
// production I/O APIC records (ioapic.c) and the production EOI (apichelpers.c)
// against a model of the hardware, and then create the line controllers
// (kernel/arch/x86/interrupts/lines.c). It also runs ArchInterruptInitialize
// (kernel/arch/x86/interrupts/init.c), which calls both in the boot order. The
// model is in apic_boot_model.inc.
//
// The penalties go to the production interrupt table (kernel/interrupts/core/table.c),
// and lines are reserved with the production InterruptReserve (lifecycle.c),
// InterruptSelectRoute (select.c) and ArchInterruptTranslateLine (api.c).
//
// Without an argument the test prints every hardware access of five machines.
// apic_init_test.py compares the output with testing/apic_boot_access.txt. With
// the argument "refusals" it checks what is refused, what the log says then, the
// order of the steps in ArchInterruptInitialize, and which lines are blocked.
#ifndef APIC_INIT_SOURCE
#define APIC_INIT_SOURCE "../kernel/arch/x86/interrupts/apic/apicinit.c"
#endif
#ifndef APIC_HELPERS_SOURCE
#define APIC_HELPERS_SOURCE "../kernel/arch/x86/interrupts/apic/apichelpers.c"
#endif
#ifndef IOAPIC_SOURCE
#define IOAPIC_SOURCE "../kernel/arch/x86/interrupts/apic/ioapic.c"
#endif
#ifndef LINES_SOURCE
#define LINES_SOURCE "../kernel/arch/x86/interrupts/lines.c"
#endif
#ifndef INIT_SOURCE
#define INIT_SOURCE "../kernel/arch/x86/interrupts/init.c"
#endif
#include APIC_INIT_SOURCE
#include APIC_HELPERS_SOURCE
#include IOAPIC_SOURCE
#undef __TRACE
#include LINES_SOURCE
#include INIT_SOURCE
#include "../kernel/arch/x86/interrupts/api.c"
#include "../kernel/arch/x86/interrupts/gsiv.c"
#include "../librt/libds/sparse_array.c"
// The model prints every penalty before the table gets it, and software
// interrupts are not registered in the table.
#define InterruptIncreasePenalty __TableIncreasePenalty
#define InterruptRegister        __TableRegister
#include "../kernel/interrupts/core/table.c"
#include "../kernel/interrupts/core/select.c"
#include "../kernel/interrupts/core/lifecycle.c"
#undef InterruptRegister
#undef InterruptIncreasePenalty
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "apic_boot_model.inc"

// The line controllers that were created since the last machine started.
struct CreatedController {
    uuid_t                                Id;
    int                                   FirstLine;
    int                                   LineCount;
    struct InterruptLineOperations        Operations;
    void*                                 Context;
};

static struct CreatedController g_created[4];
static int                      g_createdCount;
static oserr_t                  g_createStatus;
static int                      g_failAllocation;

// The error and warning lines since the last machine started.
static char g_errors[2048];
// The debug lines about the entries that firmware left, one after the other, and
// their number.
static char g_entryLines[8192];
static int  g_entryLineCount;

void*
kmalloc(
    _In_ size_t size)
{
    return g_failAllocation ? NULL : malloc(size);
}

void
LogAppendMessage(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format, ...)
{
    size_t  length = strlen(g_errors);
    va_list arguments;

    if (level == OSSYSLOGLEVEL_DEBUG && strstr(format, "firmware entry") != NULL) {
        length = strlen(g_entryLines);
        va_start(arguments, format);
        vsnprintf(g_entryLines + length, sizeof(g_entryLines) - length, format, arguments);
        va_end(arguments);
        strncat(g_entryLines, "\n", sizeof(g_entryLines) - strlen(g_entryLines) - 1);
        g_entryLineCount++;
        return;
    }
    if (level != OSSYSLOGLEVEL_ERROR && level != OSSYSLOGLEVEL_WARNING) {
        return;
    }
    va_start(arguments, format);
    vsnprintf(g_errors + length, sizeof(g_errors) - length, format, arguments);
    va_end(arguments);
}

oserr_t
InterruptControllerCreate(
    _In_     uuid_t                                id,
    _In_     int                                   interruptLineBase,
    _In_     int                                   numberOfInterrupts,
    _In_     const struct InterruptLineOperations* operations,
    _In_Opt_ void*                                 context)
{
    // The I/O APICs are set up before any controller is created.
    CHECK(g_interruptsOn);
    CHECK(g_createdCount < 4);
    if (g_createStatus != OS_EOK) {
        return g_createStatus;
    }
    g_created[g_createdCount++] = (struct CreatedController) {
        id, interruptLineBase, numberOfInterrupts, *operations, context
    };
    return OS_EOK;
}

// The interrupt table looks at the walks of each core. No handler ever runs here, and
// the machine has one core.
SystemCpuCore_t*
CpuCoreNext(
    _In_ SystemCpuCore_t* cpuCore)
{
    (void)cpuCore;
    return NULL;
}

CpuInterruptWalks_t*
CpuCoreInterruptWalks(
    _In_ SystemCpuCore_t* cpuCore)
{
    static CpuInterruptWalks_t walks;

    (void)cpuCore;
    return &walks;
}

// The rest of what ArchInterruptInitialize calls. The message controller is
// registered last, so it records how many line controllers exist by then.
static int g_createdBeforeMessages;

oserr_t
X86InterruptRegisterMessageController(void)
{
    g_createdBeforeMessages = g_createdCount;
    return OS_EOK;
}

uuid_t
InterruptRegister(
    _In_ InterruptDescriptor_t* descriptor,
    _In_ unsigned int           flags)
{
    CHECK(flags & INTERRUPT_SOFT);
    return 1;
}

oserr_t
CpuHasFeatures(
    _In_ unsigned int ecx,
    _In_ unsigned int edx)
{
    return OS_EOK;
}

irqstatus_t
ApicTimerHandler(
    _In_ InterruptFunctionTable_t* functions,
    _In_ void*                     context)
{
    abort();
}

// The operations are only compared here. x86_ioapic_mask_test.c runs them.
SystemDomain_t*
GetCurrentDomain(void)
{
    abort();
}

// Only asked for a line from a legacy ACPI descriptor, which no machine here has.
int
CpuIsAmdZen(void)
{
    abort();
}

void
PicConfigureLine(
    _In_ int irq,
    _In_ int enable,
    _In_ int levelTriggered)
{
    abort();
}

int
PicIsElcrPresent(void)
{
    abort();
}

void
PicGetConfiguration(
    _In_  int  irq,
    _Out_ int* enabled,
    _Out_ int* levelTriggered)
{
    abort();
}

uint64_t
ApicInstallIoEntry(
    _In_ uintptr_t base,
    _In_ int       pin,
    _In_ uint64_t  entry)
{
    abort();
}

void
ApicMaskIoEntry(
    _In_ uintptr_t base,
    _In_ int       pin)
{
    abort();
}

void
ApicUnmaskIoEntry(
    _In_ uintptr_t base,
    _In_ int       pin)
{
    abort();
}

// What InterruptReserve needs besides the table. Every line has a controller.
void
SpinlockAcquireIrq(
    _In_ Spinlock_t* lock)
{
    (void)lock;
}

void
SpinlockReleaseIrq(
    _In_ Spinlock_t* lock)
{
    (void)lock;
}

void
kfree(
    _In_ void* object)
{
    free(object);
}

uuid_t
ThreadCurrentHandle(void)
{
    return 1;
}

uuid_t
InterruptCurrentOwner(void)
{
    return 1;
}

int*
__errno(void)
{
    static int error;
    return &error;
}

// Leaf 0 of the table is static, so no leaf is ever allocated.
void*
dsalloc(
    _In_ size_t size)
{
    abort();
}

void
dsfree(
    _In_ void* object)
{
    abort();
}

oserr_t
InterruptControllerResolve(
    _InOut_ InterruptDescriptor_t*         descriptor,
    _In_    unsigned int                   flags,
    _Out_   InterruptControllerResource_t* resource)
{
    oserr_t status;

    memset(resource, 0, sizeof(*resource));
    CHECK(!(flags & INTERRUPT_SOFT));
    status = ArchInterruptTranslateLine(&descriptor->Line, &descriptor->AcpiConform, &resource->TableIndex);
    resource->Line = descriptor->Line;
    resource->AcpiConform = descriptor->AcpiConform;
    return status;
}

oserr_t
InterruptControllerAllocateMessage(
    _In_  SystemInterruptController_t*   controller,
    _In_  uint32_t                       ordinal,
    _In_  unsigned int                   flags,
    _Out_ InterruptControllerResource_t* resource)
{
    abort();
}

oserr_t
InterruptControllerRelease(
    _In_ const InterruptControllerResource_t* resource,
    _In_ int                                  retire)
{
    return OS_EOK;
}

oserr_t
InterruptMessageControllerLookup(
    _In_  uuid_t                        id,
    _In_  int                           kernelHandlers,
    _Out_ SystemInterruptController_t** controllerOut)
{
    abort();
}

uint32_t
InterruptMessageControllerCapacity(
    _In_ SystemInterruptController_t* controller)
{
    abort();
}

oserr_t
InterruptReleaseResources(
    _In_ uuid_t                    id,
    _In_ InterruptResourceTable_t* resources)
{
    abort();
}

void
InterruptReleaseEvent(
    _In_ InterruptResourceTable_t* resources)
{
    abort();
}

oserr_t
InterruptCheckOneShotLine(
    _In_ const InterruptControllerResource_t* routing,
    _In_ unsigned int                         flags)
{
    abort();
}

// Empties the interrupt table. The entries of earlier reservations stay allocated.
static void
__ResetTable(void)
{
    memset(g_interruptTableFirstLeaf, 0, sizeof(g_interruptTableFirstLeaf));
    memset(g_interruptTableLeaves, 0, sizeof(g_interruptTableLeaves));
    CHECK(InterruptTableConstruct() == OS_EOK);
}

static void
__RecordIoApic(
    _In_ uuid_t    id,
    _In_ int       gsiBase,
    _In_ uintptr_t address)
{
    CHECK(ApicRegisterIoApic(id, (uint32_t)gsiBase, address) == OS_EOK);
}

static void
__ForgetIoApics(void)
{
    X86IoApic_t* next;

    while (g_ioApics != NULL) {
        next = g_ioApics->Link;
        free(g_ioApics);
        g_ioApics = next;
    }
    g_createdCount = 0;
    g_createStatus = OS_EOK;
    g_errors[0] = '\0';
    g_entryLines[0] = '\0';
    g_entryLineCount = 0;
}

// An I/O APIC that was mapped has one controller, with its own ID, first GSI and
// record, and the pin count that the hardware gave. The I/O APICs of the
// machines are 2 at GSI 0 and 7 at GSI 24.
static void
__CheckIoApicController(
    _In_ const struct CreatedController* controller,
    _In_ uuid_t                          id,
    _In_ int                             firstLine,
    _In_ int                             pinCount)
{
    const X86IoApic_t* ioApic = controller->Context;

    CHECK(controller->Id == id && controller->FirstLine == firstLine && controller->LineCount == pinCount);
    CHECK(!memcmp(&controller->Operations, &g_ioApicOperations, sizeof(g_ioApicOperations)));
    CHECK(ioApic != NULL && ioApic->Id == id && __Model(ioApic->Registers)->PinCount == pinCount);
}

static void
__CheckMachine(
    _In_ int recorded,
    _In_ int firstPins,
    _In_ int secondPins)
{
    int next = 0;

    // ApicInitialize creates no controller. That is the step after it.
    CHECK(g_createdCount == 0);
    X86InterruptCreateLineControllers();
    if (recorded == 0) {
        // The PIC has lines 0 to 15, and only without an I/O APIC.
        CHECK(GetApicInterruptMode() == InterruptMode_PIC);
        CHECK(g_createdCount == 1 && g_created[0].Id == 0);
        CHECK(g_created[0].FirstLine == 0 && g_created[0].LineCount == 16);
        CHECK(!memcmp(&g_created[0].Operations, &g_picOperations, sizeof(g_picOperations)));
        CHECK(g_errors[0] == '\0');
        return;
    }

    CHECK(GetApicInterruptMode() == (g_x2Apic ? InterruptMode_APICX2 : InterruptMode_APIC));
    CHECK(g_createdCount == (firstPins != 0) + (secondPins != 0));
    if (firstPins != 0) {
        __CheckIoApicController(&g_created[next++], 2, 0, firstPins);
    }
    if (secondPins != 0) {
        __CheckIoApicController(&g_created[next++], 7, 24, secondPins);
    }

    // The log names an I/O APIC that can't be mapped, and says what is missing.
    if (recorded == 2 && firstPins == 0) {
        CHECK(strstr(g_errors, "I/O APIC 2 at 0xfec00000 can't be mapped") != NULL);
        CHECK(strstr(g_errors, "its lines from GSI 0 can't be used") != NULL);
    } else {
        CHECK(g_errors[0] == '\0');
    }
}

// The checks that need no comparison with the access log.
static void
__TestRefusals(void)
{
    // A GSI base that leaves no room for the pins, and no memory for a record.
    __StartMachine("refused records", 0x50014);
    CHECK(ApicRegisterIoApic(9, INT_MAX - 254, 0xfec02000) == OS_EINVALPARAMS);
    CHECK(strstr(g_errors, "I/O APIC 9 at 0xfec02000 starts at GSI 2147483393") != NULL);
    CHECK(ApicRegisterIoApic(9, 0xFFFFFFFFU, 0xfec02000) == OS_EINVALPARAMS);
    g_errors[0] = '\0';
    g_failAllocation = 1;
    CHECK(ApicRegisterIoApic(9, 0, 0xfec02000) == OS_EOOM);
    g_failAllocation = 0;
    CHECK(strstr(g_errors, "allocation failed for I/O APIC 9 at 0xfec02000") != NULL);
    CHECK(ApicGetNextIoApic(NULL) == NULL);
    CHECK(ApicRegisterIoApic(9, INT_MAX - 255, 0xfec02000) == OS_EOK);

    // A failed controller is logged with its ID, first line and line count, and
    // the next one is still created.
    __StartMachine("failed controllers", 0x50014);
    __AddIoApic(2, 0, 0xfec00000, 24);
    __AddIoApic(7, 24, 0xfec01100, 120);
    CHECK(ApicInitialize() == OS_EOK);
    g_createStatus = OS_EOOM;
    X86InterruptCreateLineControllers();
    CHECK(strstr(g_errors, "I/O APIC 2 at 0xfec00000 (first line 0, 24 lines) failed") != NULL);
    CHECK(strstr(g_errors, "I/O APIC 7 at 0xfec01100 (first line 24, 120 lines) failed") != NULL);

    __StartMachine("failed PIC controller", 0x50014);
    CHECK(ApicInitialize() == OS_EOK);
    g_createStatus = OS_EOOM;
    X86InterruptCreateLineControllers();
    CHECK(strstr(g_errors, "PIC controller 0 (first line 0, 16 lines) failed") != NULL);

    // No I/O APIC can be mapped. The PIC does not come back, as the I/O APICs
    // are there and the local APIC is set up for them.
    __StartMachine("no I/O APIC can be mapped", 0x50014);
    __AddIoApic(2, 0, 0xfec00000, 24)->Unmappable = 1;
    CHECK(ApicInitialize() == OS_EOK);
    X86InterruptCreateLineControllers();
    CHECK(GetApicInterruptMode() == InterruptMode_APIC && g_createdCount == 0);

    // The lookup of a GSI: the last pin of each I/O APIC, and no line after it.
    __StartMachine("lines of two I/O APICs", 0x50014);
    __AddIoApic(2, 0, 0xfec00000, 24);
    __AddIoApic(7, 32, 0xfec01100, 24);
    CHECK(ApicGetIoApicByGsi(0) == NULL);
    CHECK(ApicInitialize() == OS_EOK);
    CHECK(ApicGetIoApicByGsi(0)->Id == 2 && ApicGetIoApicByGsi(23)->Id == 2 && ApicGetIoApicByGsi(24) == NULL);
    CHECK(ApicGetIoApicByGsi(31) == NULL && ApicGetIoApicByGsi(32)->Id == 7 && ApicGetIoApicByGsi(55)->Id == 7);
    CHECK(ApicGetIoApicByGsi(56) == NULL && ApicGetIoApicByGsi(-1) == NULL);

    // An old local APIC gets an EOI for a line whose I/O APIC is not mapped. The
    // log names the I/O APIC before the kernel stops.
    __StartMachine("EOI without an I/O APIC", 0x50001);
    __AddIoApic(2, 0, 0xfec00000, 24);
    g_expectFatal = 1;
    ApicSendEoi(4);
    CHECK(g_expectFatal == 0);
    CHECK(strstr(g_errors, "I/O APIC 2 at 0xfec00000 (first GSI 0) is not mapped. The EOI of GSI 4 is skipped") != NULL);
    __ForgetIoApics();
}

// The ID of the local APIC. An xAPIC has 8 bits in the highest byte, and the bits
// below are reserved. An x2APIC has 32 bits.
static void
__TestLocalId(void)
{
    __StartMachine("local APIC ID", 0x50014);
    g_local[APIC_PROCESSOR_ID / 0x10] = 0xFE123456U;
    CHECK(ApicGetLocalId() == 0xFE);
    g_x2Apic = 1;
    CHECK(ApicGetLocalId() == 0xFE123456U);

    // The logical destination of the boot CPU, for ID 5 with a reserved bit set (see
    // __RunMachines) and in x2APIC mode.
    __StartMachine("logical destination of APIC ID 5", 0x50014);
    g_local[APIC_PROCESSOR_ID / 0x10] = (5U << 24) | 1U;
    CHECK(ApicInitialize() == OS_EOK);
    CHECK(g_local[APIC_LOGICAL_DEST / 0x10] == APIC_DESTINATION((1U << 6) | 1U));
    __StartMachine("no logical destination in x2APIC mode", 0x50014);
    g_x2Apic = 1;
    g_local[APIC_PROCESSOR_ID / 0x10] = 5;
    CHECK(ApicInitialize() == OS_EOK);
    CHECK(g_local[APIC_LOGICAL_DEST / 0x10] == 0 && g_local[APIC_DEST_FORMAT / 0x10] == 0);
}

// A penalty that fails is logged with the I/O APIC and the line, and the setup
// goes on.
static void
__TestFailedPenalty(void)
{
    __StartMachine("failed penalties", 0x50014);
    __AddIoApic(7, 8, 0xfec01100, 24);
    g_penaltyStatus = OS_EINVALPARAMS;
    CHECK(ApicInitialize() == OS_EOK);
    CHECK(strstr(g_errors, "InterruptIncreasePenalty for line 8 of I/O APIC 7 failed") != NULL);
    CHECK(strstr(g_errors, "line 13") == NULL);
    CHECK(g_models[0].Entries[23] == APIC_MASKED && g_interruptsOn);
}

// ArchInterruptInitialize creates the line controllers after ApicInitialize, as
// the pin counts are known then, and before the message controller. With an I/O
// APIC and with the PIC.
static void
__TestBootOrder(void)
{
    __StartMachine("boot order with an I/O APIC", 0x50014);
    __AddIoApic(2, 0, 0xfec00000, 24);
    g_createdBeforeMessages = -1;
    CHECK(ArchInterruptInitialize() == OS_EOK);
    CHECK(g_createdBeforeMessages == 1 && g_createdCount == 1);
    __CheckIoApicController(&g_created[0], 2, 0, 24);

    __StartMachine("boot order with the PIC", 0x50014);
    g_createdBeforeMessages = -1;
    CHECK(ArchInterruptInitialize() == OS_EOK);
    CHECK(g_createdBeforeMessages == 1 && g_createdCount == 1 && g_created[0].LineCount == 16);
    __ForgetIoApics();
}

// Reserves a line by its number, as the kernel and the drivers do.
static oserr_t
__ReserveLine(
    _In_ int line)
{
    InterruptDescriptor_t descriptor = { .Line = line, .Pin = INTERRUPT_NONE };
    uuid_t                id;
    oserr_t               status;

    status = InterruptReserve(&descriptor, INTERRUPT_KERNEL | INTERRUPT_EXCLUSIVE, &id);
    CHECK(status != OS_EOK || LOWORD(id) == INTERRUPT_PHYSICAL_BASE + line);
    return status;
}

// Picks one of count lines, as a reservation with a list does, and returns it.
// Returns INTERRUPT_NONE when none of them can be reserved. Reserves nothing.
static int
__PickLine(
    _In_ const int* lines,
    _In_ int        count)
{
    InterruptDescriptor_t         descriptor = { .Line = INTERRUPT_NONE, .Pin = INTERRUPT_NONE };
    InterruptControllerResource_t resource;

    for (int i = 0; i < count; i++) {
        descriptor.Vectors[i] = lines[i];
    }
    descriptor.Vectors[count] = INTERRUPT_NONE;
    if (InterruptSelectRoute(&descriptor, INTERRUPT_KERNEL | INTERRUPT_VECTOR, &resource) != OS_EOK) {
        return INTERRUPT_NONE;
    }
    CHECK(resource.TableIndex == (uuid_t)(INTERRUPT_PHYSICAL_BASE + descriptor.Line));
    return descriptor.Line;
}

// The slot of every table index has a penalty exactly if it is the index of one of
// the count lines.
static void
__CheckPenalties(
    _In_ const int* lines,
    _In_ int        count)
{
    for (int index = 0; index < MAX_SUPPORTED_INTERRUPTS; index++) {
        int expected = 0;

        for (int i = 0; i < count; i++) {
            if (index == INTERRUPT_PHYSICAL_BASE + lines[i]) {
                expected = 1;
            }
        }
        if ((g_interruptTableFirstLeaf[index].Penalty > 0) != expected ||
            g_interruptTableFirstLeaf[index].Penalty < 0) {
            printf("table index 0x%x has penalty %d, expected %s\n",
                   index, g_interruptTableFirstLeaf[index].Penalty, expected ? "one" : "none");
            exit(1);
        }
    }
}

// Without the 8259 and without an SMI pin no line is blocked after the setup. Every
// line with a table index can be reserved.
static void
__TestFreeLines(void)
{
    struct ModelIoApic* model;

    __StartMachine("no 8259 and no SMI", 0x50014);
    model = __AddIoApic(2, 0, 0xfec00000, 24);
    model->Entries[0] = APIC_MASKED;
    model->Entries[5] = APIC_MASKED;
    CHECK(ArchInterruptInitialize() == OS_EOK);
    __CheckPenalties(NULL, 0);
    CHECK(g_errors[0] == '\0');
    CHECK(__ReserveLine(8) == OS_EOK && __ReserveLine(0) == OS_EOK);
    CHECK(__ReserveLine(8) == OS_EBUSY);

    // The interrupts above the last line are software interrupts. A line there is
    // refused and does not take one.
    CHECK(__ReserveLine(INTERRUPT_PHYSICAL_END - INTERRUPT_PHYSICAL_BASE - 1) == OS_EOK);
    CHECK(__ReserveLine(INTERRUPT_PHYSICAL_END - INTERRUPT_PHYSICAL_BASE) == OS_EINVALPARAMS);
    CHECK(g_interruptTableFirstLeaf[INTERRUPT_PHYSICAL_END].Penalty == 0);
}

// The line of the 8259 is blocked, by number and in a list. No other line is, also
// not the one of an SMI.
static void
__TestFirmwarePenalties(void)
{
    static const int lines[] = { 0 };
    static const int lastLine[] = { INTERRUPT_PHYSICAL_END - INTERRUPT_PHYSICAL_BASE - 1 };
    static const int candidates[] = { 0, 5 };

    __StartMachine("8259 on line 0, SMI on line 5", 0x50014);
    __AddIoApic(2, 0, 0xfec00000, 24);
    CHECK(ArchInterruptInitialize() == OS_EOK);
    __CheckPenalties(lines, 1);
    CHECK(__ReserveLine(0) == OS_EBUSY);
    CHECK(__PickLine(candidates, 2) == 5);
    CHECK(__PickLine(candidates, 1) == INTERRUPT_NONE);
    CHECK(__ReserveLine(5) == OS_EOK && __ReserveLine(6) == OS_EOK);

    // The last line with a table index.
    __StartMachine("8259 on line 95", 0x50014);
    __AddIoApic(7, lastLine[0], 0xfec01100, 24);
    CHECK(ArchInterruptInitialize() == OS_EOK);
    __CheckPenalties(lastLine, 1);
    CHECK(strstr(g_errors, "of I/O APIC 7") == NULL && __ReserveLine(lastLine[0]) == OS_EBUSY);

    // The first line without one. Its number plus the base would be the first
    // software interrupt.
    __StartMachine("8259 on line 96", 0x50014);
    __AddIoApic(7, INTERRUPT_PHYSICAL_END - INTERRUPT_PHYSICAL_BASE, 0xfec01100, 24);
    CHECK(ArchInterruptInitialize() == OS_EOK);
    __CheckPenalties(NULL, 0);
    CHECK(strstr(g_errors, "line 96 of I/O APIC 7 has no table index, its penalty is skipped") != NULL);
    CHECK(__FindSoftwareIndex() == INTERRUPT_SOFTWARE_BASE);
    CHECK(g_models[0].Entries[23] == APIC_MASKED && g_interruptsOn);
    __ForgetIoApics();
}

// Every delivery mode, masked and not, on an ISA pin. Bits outside the mode are set
// too. Only an SMI entry stays as firmware wrote it, and only the unmasked ExtINT pin
// has a blocked line. One line in the log names each entry that is not plain.
static void
__TestFirmwareEntries(void)
{
    static const int    isaLine[] = { 4 };
    const uint64_t      rest = 0x0300000000002031ULL;
    struct ModelIoApic* model;
    char                expected[200];

    for (uint64_t entry = 0; entry < 16; entry++) {
        uint64_t    mode = entry & 7;
        int         masked = entry >= 8;
        uint64_t    firmware = rest | (mode << 8) | (masked ? APIC_MASKED : 0);
        int         smi = mode == APIC_MODE_SMI;
        int         legacy = mode == APIC_MODE_EXTINT && !masked;
        const char* action = smi ? "left alone as an SMI entry" :
            legacy ? "masked and blocked as the route of the 8259" : "masked and cleared";

        __StartMachine("one firmware entry", 0x50014);
        model = __AddIoApic(2, 0, 0xfec00000, 24);
        for (int pin = 0; pin < 24; pin++) {
            model->Entries[pin] = APIC_MASKED;
        }
        model->Entries[4] = firmware;
        CHECK(ArchInterruptInitialize() == OS_EOK);
        CHECK(model->Entries[4] == (smi ? firmware : APIC_MASKED));
        for (int pin = 0; pin < 24; pin++) {
            CHECK(pin == 4 || model->Entries[pin] == APIC_MASKED);
        }
        __CheckPenalties(isaLine, legacy);
        CHECK(__ReserveLine(4) == (legacy ? OS_EBUSY : OS_EOK));
        CHECK(g_errors[0] == '\0');

        // A masked entry with fixed delivery is plain.
        if (masked && mode == APIC_MODE_FIXED) {
            CHECK(g_entryLineCount == 0);
            continue;
        }
        snprintf(expected, sizeof(expected), "I/O APIC 2: pin 4 (GSI 4) has firmware entry 0x%016llx, %s\n",
                 (unsigned long long)firmware, action);
        CHECK(g_entryLineCount == 1 && !strcmp(g_entryLines, expected));
    }

    // The line names the pin and the GSI of the second I/O APIC. The 8259 is on pin 0
    // of the first one, so an ExtINT pin that follows is only cleared.
    __StartMachine("entries of two I/O APICs", 0x50014);
    __AddIoApic(2, 0, 0xfec00000, 24);
    model = __AddIoApic(7, 24, 0xfec01100, 24);
    g_models[0].Entries[7] = APIC_EXTINT_ROUTE;
    CHECK(ArchInterruptInitialize() == OS_EOK);
    CHECK(strstr(g_entryLines, "I/O APIC 2: pin 0 (GSI 0) has firmware entry 0x0000000000000700, masked and blocked") != NULL);
    CHECK(strstr(g_entryLines, "I/O APIC 2: pin 7 (GSI 7) has firmware entry 0x0000000000000700, masked and cleared") != NULL);
    CHECK(strstr(g_entryLines, "I/O APIC 7: pin 5 (GSI 29) has firmware entry 0x0000000000000200, left alone") != NULL);
    CHECK(model->Entries[5] == APIC_DELIVERY_MODE(APIC_MODE_SMI) && g_models[0].Entries[7] == APIC_MASKED);
    __ForgetIoApics();
}

int
main(
    int    argc,
    char** argv)
{
    if (argc == 2 && !strcmp(argv[1], "refusals")) {
        __TestRefusals();
        __TestLocalId();
        __TestFailedPenalty();
        __TestBootOrder();
        __TestFreeLines();
        __TestFirmwarePenalties();
        __TestFirmwareEntries();
        return 0;
    }
    CHECK(argc == 1);
    __RunMachines(__CheckMachine);
    __ForgetIoApics();
    return 0;
}
