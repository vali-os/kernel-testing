// Checks PIC mode on x86: the mode of a machine with a local APIC whose firmware
// lists no I/O APIC. The two 8259 chips (the PIC) then deliver lines 0 to 15.
// No QEMU machine of the test list runs it, so only this test covers it. It
// checks:
// - the vector bases and the masks that PicInitialize sets
// - the table index of a line and back
// - the EOI of a PIC line and of every other vector, in PIC mode and in APIC mode
// - the enable, disable and one-shot check of a PIC line
// - that MADT interrupt source overrides are applied in APIC mode only
//
// It builds the real routing.c, api.c, gsiv.c, madt.c, lines.c, pic.c, ioapic.c
// and apichelpers.c. The PIC is a model of its command, data and ELCR ports, and
// the local APIC is a model of its version and EOI registers.
// x86_pic_mode_test.py builds this file, also with mutated copies of the sources,
// named by the *_SOURCE macros. A failed check prints the name of its test first,
// so the runner can tell that a mutation failed in the test of its own rule.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char* g_testName = "setup";

#define CHECK(value) do { if (!(value)) { printf("%s: line %d: %s\n", g_testName, __LINE__, #value); exit(1); } } while (0)

#ifndef API_SOURCE
#define API_SOURCE "../kernel/arch/x86/interrupts/api.c"
#endif
#ifndef LINES_SOURCE
#define LINES_SOURCE "../kernel/arch/x86/interrupts/lines.c"
#endif
#ifndef GSIV_SOURCE
#define GSIV_SOURCE "../kernel/arch/x86/interrupts/gsiv.c"
#endif
#ifndef PIC_SOURCE
#define PIC_SOURCE "../kernel/arch/x86/interrupts/pic/pic.c"
#endif

#include <os/osdefs.h>
#include <spinlock.h>

// gsiv.c only stores MADT overrides in a build with ACPI.
#ifndef __OSCONFIG_ACPI_SUPPORT
#define __OSCONFIG_ACPI_SUPPORT
#endif
#include "../kernel/arch/x86/interrupts/lock/lock.c"
#include "../kernel/interrupts/controller/routing.c"
#include API_SOURCE
#include GSIV_SOURCE
#include LINES_SOURCE
#include PIC_SOURCE
#include "../kernel/arch/x86/interrupts/apic/ioapic.c"
#include "../kernel/arch/x86/interrupts/apic/apichelpers.c"
#include "../kernel/firmware/acpi/madt.c"

// One PIC of the model. After an ICW1 on the command port, the next three writes
// to the data port are ICW2 to ICW4. Every other one changes the IMR.
struct ModelPic {
    uintptr_t Port;
    int       InitializationStep;
    uint8_t   VectorBase;
    uint8_t   Mask;
};

struct PortWrite {
    uintptr_t Port;
    size_t    Value;
};

#define MODEL_FIRST_PORT  0x20
#define MODEL_SECOND_PORT 0xA0
#define MODEL_EOI         0x20
#define MODEL_CASCADE_BIT (1 << 2)
#define MODEL_LINE_MASKED(line) ((g_pics[(line) / 8].Mask >> ((line) % 8)) & 1)

static struct ModelPic g_pics[2] = { { .Port = MODEL_FIRST_PORT }, { .Port = MODEL_SECOND_PORT } };
static uint16_t        g_elcr;
static int             g_elcrMissing;

// Every port write since the last __ResetRecords, in order.
static struct PortWrite g_writes[64];
static unsigned int     g_writeCount;
static int              g_lockDepth;

static InterruptMode_t g_mode = InterruptMode_PIC;
static uint32_t        g_localVersion;
static unsigned int    g_localEoiCount;
static unsigned int    g_clearedPinCount;
static int             g_clearedPin;
static unsigned int    g_fatalCount;
static unsigned int    g_warningCount;

static SystemMachine_t             g_testMachine;
static SystemInterruptController_t g_lineController;

static void
__ResetRecords(void)
{
    g_writeCount = 0;
    g_localEoiCount = 0;
    g_clearedPinCount = 0;
    g_clearedPin = -1;
    g_fatalCount = 0;
    g_warningCount = 0;
}

void
SpinlockAcquireIrq(
    _In_ Spinlock_t* spinlock)
{
    (void)spinlock;
    CHECK(g_lockDepth == 0);
    g_lockDepth++;
}

void
SpinlockReleaseIrq(
    _In_ Spinlock_t* spinlock)
{
    (void)spinlock;
    CHECK(g_lockDepth == 1);
    g_lockDepth--;
}

// A machine without an ELCR reads all ones from its ports.
oserr_t
ReadDirectIo(
    _In_  DeviceIoType_t type,
    _In_  uintptr_t      address,
    _In_  size_t         width,
    _Out_ size_t*        value)
{
    CHECK(type == DeviceIoPortBased && width == 1);
    switch (address) {
        case MODEL_FIRST_PORT:
        case MODEL_SECOND_PORT: *value = 0; break;
        case MODEL_FIRST_PORT + 1: *value = g_pics[0].Mask; break;
        case MODEL_SECOND_PORT + 1: *value = g_pics[1].Mask; break;
        case 0x4D0: *value = g_elcrMissing ? 0xFF : (g_elcr & 0xFF); break;
        case 0x4D1: *value = g_elcrMissing ? 0xFF : (g_elcr >> 8); break;
        default: CHECK(!"unexpected port read");
    }
    return OS_EOK;
}

static void
__WritePic(
    _In_ struct ModelPic* pic,
    _In_ int              isData,
    _In_ uint8_t          value)
{
    if (!isData) {
        if (value & 0x10) {
            pic->InitializationStep = 2;
        }
        return;
    }
    if (pic->InitializationStep == 0) {
        pic->Mask = value;
        return;
    }
    if (pic->InitializationStep == 2) {
        pic->VectorBase = value;
    }
    pic->InitializationStep = pic->InitializationStep == 4 ? 0 : pic->InitializationStep + 1;
}

oserr_t
WriteDirectIo(
    _In_ DeviceIoType_t type,
    _In_ uintptr_t      address,
    _In_ size_t         width,
    _In_ size_t         value)
{
    CHECK(type == DeviceIoPortBased && width == 1 && value <= 0xFF);
    CHECK(g_writeCount < sizeof(g_writes) / sizeof(g_writes[0]));
    g_writes[g_writeCount++] = (struct PortWrite) { .Port = address, .Value = value };
    switch (address) {
        case MODEL_FIRST_PORT:
        case MODEL_FIRST_PORT + 1: __WritePic(&g_pics[0], (int)(address - MODEL_FIRST_PORT), (uint8_t)value); break;
        case MODEL_SECOND_PORT:
        case MODEL_SECOND_PORT + 1: __WritePic(&g_pics[1], (int)(address - MODEL_SECOND_PORT), (uint8_t)value); break;
        case 0x4D0: g_elcr = (uint16_t)((g_elcr & 0xFF00) | value); break;
        case 0x4D1: g_elcr = (uint16_t)((g_elcr & 0x00FF) | (value << 8)); break;
        default: CHECK(!"unexpected port write");
    }
    return OS_EOK;
}

uint32_t
ApicReadLocal(
    _In_ size_t reg)
{
    CHECK(reg == APIC_VERSION);
    return g_localVersion;
}

void
ApicWriteLocal(
    _In_ size_t   reg,
    _In_ uint32_t value)
{
    CHECK(reg == APIC_INTERRUPT_ACK && value == 0);
    g_localEoiCount++;
}

// Only an old local APIC (version below 0x10) needs this step. It shows the GSI
// that ApicSendEoi got, as the I/O APIC of the test starts at GSI 0.
void
ApicClearIoEntryRemoteIrr(
    _In_ uintptr_t base,
    _In_ int       pin)
{
    (void)base;
    g_clearedPinCount++;
    g_clearedPin = pin;
}

// The I/O APIC operations of lines.c are not called here.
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

InterruptMode_t
GetApicInterruptMode(void)
{
    return g_mode;
}

// interrupt_gsiv_test.c covers the lines that a Zen CPU treats differently.
int
CpuIsAmdZen(void)
{
    return 0;
}

SystemInterruptController_t*
InterruptControllerLookupByLine(
    _In_ int interruptLine)
{
    int firstLine = g_lineController.Line.InterruptLineBase;

    if (interruptLine < firstLine || interruptLine >= firstLine + g_lineController.Line.NumberOfInterruptLines) {
        return NULL;
    }
    return &g_lineController;
}

oserr_t
InterruptControllerCreate(
    _In_     uuid_t                                id,
    _In_     int                                   interruptLineBase,
    _In_     int                                   numberOfInterrupts,
    _In_     const struct InterruptLineOperations* operations,
    _In_Opt_ void*                                 context)
{
    g_lineController.Id = id;
    g_lineController.Type = SystemInterruptControllerLine;
    g_lineController.Line.InterruptLineBase = interruptLineBase;
    g_lineController.Line.NumberOfInterruptLines = numberOfInterrupts;
    g_lineController.Line.Operations = *operations;
    g_lineController.Line.Context = context;
    return OS_EOK;
}

// No override of the test "conforms to the bus", so the FADT is never needed.
oserr_t
AcpiTableGetFadt(
    _Out_ const ACPI_TABLE_FADT** fadtOut)
{
    (void)fadtOut;
    return OS_ENOENT;
}

void*
kmalloc(
    _In_ size_t size)
{
    return malloc(size);
}

SystemMachine_t*
GetMachine(void)
{
    return &g_testMachine;
}

SystemDomain_t*
GetCurrentDomain(void)
{
    return NULL;
}

uuid_t
CpuCoreId(
    _In_ SystemCpuCore_t* core)
{
    (void)core;
    return 0;
}

void
LogAppendMessage(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format,
    ...)
{
    (void)format;
    if (level == OSSYSLOGLEVEL_WARNING) {
        g_warningCount++;
    }
}

void
DebugPanic(
    _In_ int         fatalityScope,
    _In_ Context_t*  context,
    _In_ const char* message,
    ...)
{
    (void)fatalityScope;
    (void)context;
    (void)message;
    g_fatalCount++;
}

void
_assert_panic(
    _In_ const char* text)
{
    printf("%s: %s\n", g_testName, text);
    exit(1);
}

// Reserves a line with the real routing code, as InterruptReserve does.
static InterruptControllerResource_t
__ReserveLine(
    _In_ int          line,
    _In_ unsigned int acpiConform)
{
    InterruptDescriptor_t         descriptor = { .Line = line, .Pin = INTERRUPT_NONE, .AcpiConform = acpiConform };
    InterruptControllerResource_t resource;

    CHECK(InterruptControllerResolve(&descriptor, 0, &resource) == OS_EOK);
    return resource;
}

// Reserves the scheduler vector as __InstallSoftwareHandlers in init.c does.
static InterruptControllerResource_t
__ReserveScheduler(void)
{
    InterruptDescriptor_t         descriptor = { .Line = INTERRUPT_SCHEDULER, .Pin = INTERRUPT_NONE };
    InterruptControllerResource_t resource;

    descriptor.Vectors[0] = INTERRUPT_NONE;
    CHECK(InterruptControllerResolve(&descriptor, INTERRUPT_SOFT | INTERRUPT_KERNEL | INTERRUPT_EXCLUSIVE,
        &resource) == OS_EOK);
    CHECK(resource.TableIndex == INTERRUPT_SCHEDULER);
    return resource;
}

// The PIC must deliver a line on the table index of the line, where its handlers
// are. Every device line starts masked. The cascade line must be open, or no line
// from 8 up ever arrives.
static void
__TestInitialize(void)
{
    g_testName = "initialize";
    g_elcrMissing = 1;
    PicInitialize();
    CHECK(!PicIsElcrPresent());
    g_elcrMissing = 0;
    PicInitialize();
    CHECK(PicIsElcrPresent());

    CHECK(g_pics[0].InitializationStep == 0 && g_pics[1].InitializationStep == 0);
    for (int line = 0; line < 16; line++) {
        CHECK(g_pics[line / 8].VectorBase + line % 8 == X86InterruptLineToTableIndex(line));
    }
    CHECK(g_pics[0].Mask == (0xFF & ~MODEL_CASCADE_BIT));
    CHECK(g_pics[1].Mask == 0xFF);
    puts("x86 PIC mode, initialize: vectors are table indexes and only the cascade line is open passed");
}

static void
__TestTableIndex(void)
{
    static const uint32_t noLine[] = {
        0, 0x20, INTERRUPT_SCHEDULER, INTERRUPT_LVTERROR, INTERRUPT_PHYSICAL_BASE - 1, INTERRUPT_PHYSICAL_END,
        INTERRUPT_SOFTWARE_BASE, 0xFFFFFFFFU
    };

    g_testName = "table index";
    for (int line = 0; line < 16; line++) {
        CHECK(X86InterruptTableIndexToLine((uint32_t)X86InterruptLineToTableIndex(line)) == line);
    }
    CHECK(X86InterruptTableIndexToLine(INTERRUPT_PHYSICAL_END - 1) ==
        INTERRUPT_PHYSICAL_END - INTERRUPT_PHYSICAL_BASE - 1);
    for (size_t i = 0; i < sizeof(noLine) / sizeof(noLine[0]); i++) {
        CHECK(X86InterruptTableIndexToLine(noLine[i]) == INTERRUPT_NONE);
    }
    puts("x86 PIC mode, table index: the line of an index, and none for software interrupts passed");
}

// Acknowledges the vector of a PIC line and checks the EOIs.
static void
__CheckPicEoi(
    _In_ int line)
{
    unsigned int next = 0;

    __ResetRecords();
    ArchInterruptAcknowledge((uint32_t)X86InterruptLineToTableIndex(line));
    CHECK(g_writeCount == (line >= 8 ? 2 : 1));
    if (line >= 8) {
        CHECK(g_writes[next].Port == MODEL_SECOND_PORT && g_writes[next].Value == MODEL_EOI);
        next++;
    }
    CHECK(g_writes[next].Port == MODEL_FIRST_PORT && g_writes[next].Value == MODEL_EOI);
    CHECK(g_localEoiCount == 0);
}

// Acknowledges a vector that is no line of the PIC. Only the local APIC knows it.
static void
__CheckLocalEoi(
    _In_ uint32_t tableIndex)
{
    __ResetRecords();
    ArchInterruptAcknowledge(tableIndex);
    CHECK(g_writeCount == 0);
    CHECK(g_localEoiCount == 1 && g_clearedPinCount == 0 && g_fatalCount == 0);
}

static void
__TestPicAcknowledge(void)
{
    InterruptControllerResource_t scheduler = __ReserveScheduler();

    g_testName = "PIC line EOI";
    for (int line = 0; line < 16; line++) {
        __CheckPicEoi(line);
    }

    g_testName = "PIC mode software EOI";
    __CheckLocalEoi(scheduler.TableIndex);
    __CheckLocalEoi(INTERRUPT_SOFTWARE_BASE);
    __CheckLocalEoi((uint32_t)X86InterruptLineToTableIndex(16));
    puts("x86 PIC mode, EOI: one controller for each vector passed");
}

// In APIC mode the PIC gets no EOI. An old local APIC shows which GSI
// ApicSendEoi got.
static void
__TestApicAcknowledge(void)
{
    InterruptControllerResource_t scheduler = __ReserveScheduler();
    const uint32_t                line20 = (uint32_t)X86InterruptLineToTableIndex(20);

    g_mode = InterruptMode_APIC;
    CHECK(ApicRegisterIoApic(2, 0, 0xfec00000) == OS_EOK);
    ApicGetNextIoApic(NULL)->Registers = 0x1000;
    ApicGetNextIoApic(NULL)->PinCount = 24;

    g_testName = "APIC mode line EOI";
    g_localVersion = 0x04;
    __ResetRecords();
    ArchInterruptAcknowledge(line20);
    CHECK(g_clearedPinCount == 1 && g_clearedPin == 20);
    CHECK(g_localEoiCount == 1 && g_writeCount == 0 && g_fatalCount == 0);

    g_testName = "APIC mode software EOI";
    __CheckLocalEoi(scheduler.TableIndex);

    g_localVersion = 0x14;
    g_testName = "APIC mode line EOI";
    __CheckLocalEoi(line20);
    __CheckLocalEoi((uint32_t)X86InterruptLineToTableIndex(5));
    g_mode = InterruptMode_PIC;
    puts("x86 APIC mode, EOI: the GSI comes from the vector, and a software interrupt has none passed");
}

// A line that the PIC can't serve must change no port, and logs one line.
static void
__CheckRefused(
    _In_ int          line,
    _In_ unsigned int acpiConform)
{
    InterruptControllerResource_t resource = __ReserveLine(line, acpiConform);

    __ResetRecords();
    CHECK(InterruptControllerSetEnabled(&resource, 1) == OS_ENOTSUPPORTED);
    CHECK(g_writeCount == 0 && g_warningCount == 1);
    CHECK(InterruptControllerCheckOneShot(&resource) == OS_ENOTSUPPORTED);
    CHECK(g_writeCount == 0 && g_warningCount == 2);
}

static void
__TestLines(void)
{
    const unsigned int            edgeHigh = INTERRUPT_ACPICONFORM_PRESENT;
    const unsigned int            edgeLow = INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_POLARITY;
    const unsigned int            levelHigh = INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_TRIGGERMODE;
    const unsigned int            levelLow = levelHigh | INTERRUPT_ACPICONFORM_POLARITY;
    InterruptControllerResource_t resource;

    // Level, active low sets the ELCR bit of the line and opens only its IMR bit.
    g_testName = "level line";
    PicInitialize();
    g_elcr = 0;
    resource = __ReserveLine(11, levelLow);
    CHECK(g_pics[1].VectorBase + 3 == (int)resource.TableIndex);
    CHECK(InterruptControllerCheckOneShot(&resource) == OS_EOK);
    CHECK(InterruptControllerSetEnabled(&resource, 1) == OS_EOK);
    CHECK(g_elcr == (1U << 11));
    CHECK(g_pics[1].Mask == (0xFF & ~(1 << 3)) && g_pics[0].Mask == (0xFF & ~MODEL_CASCADE_BIT));
    CHECK(InterruptControllerSetEnabled(&resource, 0) == OS_EOK);
    CHECK(g_elcr == (1U << 11) && g_pics[1].Mask == 0xFF && g_pics[0].Mask == (0xFF & ~MODEL_CASCADE_BIT));

    // Edge, active high clears a bit that firmware left, and no other one.
    g_testName = "edge line";
    g_elcr = (1U << 11) | (1U << 5);
    resource = __ReserveLine(5, edgeHigh);
    CHECK(InterruptControllerCheckOneShot(&resource) == OS_ENOTSUPPORTED);
    CHECK(InterruptControllerSetEnabled(&resource, 1) == OS_EOK);
    CHECK(g_elcr == (1U << 11) && !MODEL_LINE_MASKED(5));
    CHECK(InterruptControllerSetEnabled(&resource, 0) == OS_EOK && MODEL_LINE_MASKED(5));

    // A line that nothing describes keeps its ELCR bit, set or clear.
    g_testName = "line without a description";
    g_elcr = 1U << 5;
    resource = __ReserveLine(5, 0);
    CHECK(InterruptControllerSetEnabled(&resource, 1) == OS_EOK && g_elcr == (1U << 5));
    CHECK(InterruptControllerSetEnabled(&resource, 0) == OS_EOK);
    resource = __ReserveLine(6, 0);
    CHECK(InterruptControllerSetEnabled(&resource, 1) == OS_EOK && g_elcr == (1U << 5));
    CHECK(InterruptControllerSetEnabled(&resource, 0) == OS_EOK);
    g_elcr = 0;

    g_testName = "refused trigger";
    __CheckRefused(5, levelHigh);
    __CheckRefused(5, edgeLow);

    g_testName = "level line without an ELCR";
    g_elcrMissing = 1;
    PicInitialize();
    __CheckRefused(5, levelLow);
    resource = __ReserveLine(5, edgeHigh);
    CHECK(InterruptControllerSetEnabled(&resource, 1) == OS_EOK && !MODEL_LINE_MASKED(5));
    g_elcrMissing = 0;
    PicInitialize();

    g_testName = "cascade line";
    __CheckRefused(2, 0);
    __CheckRefused(2, levelLow);
    resource = __ReserveLine(2, 0);
    CHECK(InterruptControllerSetEnabled(&resource, 0) == OS_EOK);
    CHECK(!MODEL_LINE_MASKED(2));
    CHECK(g_lockDepth == 0);
    puts("x86 PIC mode, lines: the ELCR and the mask of a line, refused triggers and the cascade line passed");
}

// The usual MADT of a PC moves IRQ 0 to GSI 2, and makes IRQ 9 level, active
// high. Both describe pins of an I/O APIC, so PIC mode ignores them.
static void
__TestOverrides(void)
{
    const unsigned int descriptor = INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_FIXED |
        INTERRUPT_ACPICONFORM_TRIGGERMODE | INTERRUPT_ACPICONFORM_POLARITY;
    unsigned int       flags;
    int                line;

    g_testName = "overrides";
    CHECK(CreateInterruptOverrides(2) == OS_EOK);
    CHECK(RegisterInterruptOverride(0, 2, ACPI_MADT_TRIGGER_EDGE | ACPI_MADT_POLARITY_ACTIVE_HIGH) == OS_EOK);
    CHECK(RegisterInterruptOverride(9, 9, ACPI_MADT_TRIGGER_LEVEL | ACPI_MADT_POLARITY_ACTIVE_HIGH) == OS_EOK);

    g_mode = InterruptMode_PIC;
    line = 0;
    flags = 0;
    X86InterruptApplyOverride(&line, &flags);
    CHECK(line == 0 && flags == 0);
    line = 9;
    flags = descriptor;
    X86InterruptApplyOverride(&line, &flags);
    CHECK(line == 9 && flags == descriptor);
    line = -1;
    CHECK(ArchInterruptResolveGsiv(0, descriptor, &line, &flags) == OS_EOK && line == 0);
    CHECK(flags == descriptor);

    g_testName = "overrides in APIC mode";
    g_mode = InterruptMode_APIC;
    line = 0;
    flags = 0;
    X86InterruptApplyOverride(&line, &flags);
    CHECK(line == 2 && flags == INTERRUPT_ACPICONFORM_PRESENT);
    line = 9;
    flags = descriptor;
    X86InterruptApplyOverride(&line, &flags);
    CHECK(line == 9 && flags == (descriptor & ~INTERRUPT_ACPICONFORM_POLARITY));
    line = -1;
    CHECK(ArchInterruptResolveGsiv(0, descriptor, &line, &flags) == OS_EOK && line == 2);
    CHECK(flags == (INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_FIXED));

    g_mode = InterruptMode_PIC;
    free(g_interruptOverrides);
    puts("x86 PIC mode, overrides: applied in APIC mode only passed");
}

// In PIC mode a legacy descriptor (IRQ or IRQNoFlags) is used as it is, from the
// reservation to the ELCR. In APIC mode its line becomes edge, active high.
static void
__TestLegacyDescriptor(void)
{
    const unsigned int            levelLow = INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_FIXED |
        INTERRUPT_ACPICONFORM_TRIGGERMODE | INTERRUPT_ACPICONFORM_POLARITY | INTERRUPT_ACPICONFORM_ISA_IRQ;
    InterruptControllerResource_t resource;
    unsigned int                  flags = levelLow;
    int                           line = 5;

    g_testName = "legacy descriptor";
    PicInitialize();
    g_elcr = 0;
    __ResetRecords();
    resource = __ReserveLine(5, levelLow);
    CHECK(resource.AcpiConform == levelLow && g_warningCount == 0);
    CHECK(InterruptControllerSetEnabled(&resource, 1) == OS_EOK);
    CHECK(g_elcr == (1U << 5) && !MODEL_LINE_MASKED(5));
    CHECK(InterruptControllerSetEnabled(&resource, 0) == OS_EOK);

    g_testName = "legacy descriptor in APIC mode";
    g_mode = InterruptMode_APIC;
    X86InterruptApplyOverride(&line, &flags);
    CHECK(line == 5 && g_warningCount == 1);
    CHECK(flags == (levelLow & ~(INTERRUPT_ACPICONFORM_TRIGGERMODE | INTERRUPT_ACPICONFORM_POLARITY)));
    g_mode = InterruptMode_PIC;
    g_elcr = 0;
    puts("x86 PIC mode, legacy descriptor: its trigger and polarity are used passed");
}

int
main(void)
{
    // Without an I/O APIC the PIC gets lines 0 to 15.
    X86InterruptCreateLineControllers();
    CHECK(g_lineController.Line.InterruptLineBase == 0 && g_lineController.Line.NumberOfInterruptLines == 16);
    g_localVersion = 0x14;

    __TestInitialize();
    __TestTableIndex();
    __TestPicAcknowledge();
    __TestLines();
    __TestLegacyDescriptor();
    __TestOverrides();
    // Last, as it adds an I/O APIC.
    __TestApicAcknowledge();
    free(g_ioApics);
    return 0;
}
