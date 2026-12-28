// Checks the line operations of x86 for a one-shot line
// (docs/interrupt-oneshot-design.md, K9 and K10) and for the enable and disable of
// every line: the two sets in kernel/arch/x86/interrupts/lines.c, the I/O APIC
// entry functions and the controller lock in apicio.c, the IMR changes of the
// legacy PIC in pic.c and the EOI of old I/O APICs in apichelpers.c. The tests
// call the operations through the controllers that
// X86InterruptCreateLineControllers creates. The trigger and polarity of a line
// are also checked with the MADT overrides of gsiv.c, whose flags the real madt.c
// converts.
//
// The I/O APIC is a model of its select (IOREGSEL) and window (IOWIN)
// registers. It replaces registers.h and checks that every access runs
// under the controller lock. The PIC is a model of its IMR and ELCR ports.
// x86_ioapic_mask_test.py builds this file, also with mutated copies of the
// sources, named by the *_SOURCE macros.
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(value) do { if (!(value)) { printf("line %d: %s\n", __LINE__, #value); exit(1); } } while (0)

#ifndef LOCK_SOURCE
#define LOCK_SOURCE "../kernel/arch/x86/interrupts/lock/lock.c"
#endif
#ifndef LINES_SOURCE
#define LINES_SOURCE "../kernel/arch/x86/interrupts/lines.c"
#endif
#ifndef IOAPIC_SOURCE
#define IOAPIC_SOURCE "../kernel/arch/x86/interrupts/apic/ioapic.c"
#endif
#ifndef APICIO_SOURCE
#define APICIO_SOURCE "../kernel/arch/x86/interrupts/apic/apicio.c"
#endif
#ifndef PIC_SOURCE
#define PIC_SOURCE "../kernel/arch/x86/interrupts/pic/pic.c"
#endif
#ifndef APICHELPERS_SOURCE
#define APICHELPERS_SOURCE "../kernel/arch/x86/interrupts/apic/apichelpers.c"
#endif
#ifndef GSIV_SOURCE
#define GSIV_SOURCE "../kernel/arch/x86/interrupts/gsiv.c"
#endif

#include <os/osdefs.h>
#include <spinlock.h>

// The model of one I/O APIC with 24 pins: the 0x40 registers behind its
// window, the register that IOREGSEL selects, and the order of the accesses.
// g_controllerLockDepth counts how deep the controller lock of apicio.c is
// held. Every select, read and write must find it held once.
#define MODEL_IOAPIC_BASE 0x7fe00000U
static uint32_t     g_ioApicRegisters[0x40];
static uint32_t     g_ioApicSelected;
static int          g_ioApicSelectValid;
static int          g_controllerLockDepth;
static unsigned int g_windowReads;
static unsigned int g_windowWrites;
static int          g_lastWindowWasRead;
// The values written to the low half of the entry of pin 20, in order.
static uint32_t     g_pin20Writes[8];
static unsigned int g_pin20WriteCount;

#define __VALI_X86_IOAPIC_REGISTERS_H__
static inline void
__IoApicSelect(
    _In_ uintptr_t base,
    _In_ uint32_t  index)
{
    CHECK(base == MODEL_IOAPIC_BASE && index < 0x40);
    CHECK(g_controllerLockDepth == 1);
    g_ioApicSelected = index;
    g_ioApicSelectValid = 1;
}

static inline uint32_t
__IoApicReadWindow(
    _In_ uintptr_t base)
{
    CHECK(base == MODEL_IOAPIC_BASE && g_ioApicSelectValid);
    CHECK(g_controllerLockDepth == 1);
    g_windowReads++;
    g_lastWindowWasRead = 1;
    return g_ioApicRegisters[g_ioApicSelected];
}

static inline void
__IoApicWriteWindow(
    _In_ uintptr_t base,
    _In_ uint32_t  value)
{
    CHECK(base == MODEL_IOAPIC_BASE && g_ioApicSelectValid);
    CHECK(g_controllerLockDepth == 1);
    g_windowWrites++;
    g_lastWindowWasRead = 0;
    g_ioApicRegisters[g_ioApicSelected] = value;
    if (g_ioApicSelected == 0x10 + 2 * 20 && g_pin20WriteCount < 8) {
        g_pin20Writes[g_pin20WriteCount++] = value;
    }
}

#include LOCK_SOURCE
#include APICIO_SOURCE
#include IOAPIC_SOURCE
#include LINES_SOURCE
#include PIC_SOURCE
#include APICHELPERS_SOURCE
// gsiv.c only stores MADT overrides in a build with ACPI.
#ifndef __OSCONFIG_ACPI_SUPPORT
#define __OSCONFIG_ACPI_SUPPORT
#endif
#include GSIV_SOURCE
#include "../kernel/firmware/acpi/madt.c"

// The PIC model: the two IMR ports and the two ELCR ports.
static uint8_t g_primaryMask;
static uint8_t g_secondaryMask;
static uint8_t g_elcrLow;
static uint8_t g_elcrHigh;

static SystemMachine_t             g_testMachine;
static SystemInterruptController_t g_ioApic;
static SystemInterruptController_t g_pic;
// The controller of the lines that __Line builds.
static SystemInterruptController_t* g_testController = &g_ioApic;
static unsigned int                 g_createCalls;
static int                          g_expectFatal;
static unsigned int                 g_fatals;
static uint32_t                    g_localApic[0x400 / 4];
uintptr_t                          g_localApicBaseAddress;

void
SpinlockAcquireIrq(
    _In_ Spinlock_t* spinlock)
{
    CHECK(spinlock == &g_controllerLock);
    CHECK(g_controllerLockDepth == 0);
    g_controllerLockDepth++;
}

void
SpinlockReleaseIrq(
    _In_ Spinlock_t* spinlock)
{
    CHECK(spinlock == &g_controllerLock);
    CHECK(g_controllerLockDepth == 1);
    g_controllerLockDepth--;
}

static int g_requireReadLock;

oserr_t
ReadDirectIo(
    _In_  DeviceIoType_t type,
    _In_  uintptr_t      address,
    _In_  size_t         width,
    _Out_ size_t*        value)
{
    CHECK(type == DeviceIoPortBased && width == 1);
    if (g_requireReadLock) {
        CHECK(g_controllerLockDepth == 1);
    }
    switch (address) {
        case PIC_PORT_PRIMARY + PIC_REGISTER_IMR: *value = g_primaryMask; break;
        case PIC_PORT_SECONDARY + PIC_REGISTER_IMR: *value = g_secondaryMask; break;
        case PIC_PORT_ELCR: *value = g_elcrLow; break;
        case PIC_PORT_ELCR + 1: *value = g_elcrHigh; break;
        default: CHECK(!"unexpected port read");
    }
    return OS_EOK;
}

oserr_t
WriteDirectIo(
    _In_ DeviceIoType_t type,
    _In_ uintptr_t      address,
    _In_ size_t         width,
    _In_ size_t         value)
{
    // Every change of the IMR or the ELCR runs under the controller lock.
    CHECK(type == DeviceIoPortBased && width == 1);
    CHECK(g_controllerLockDepth == 1);
    switch (address) {
        case PIC_PORT_PRIMARY + PIC_REGISTER_IMR: g_primaryMask = (uint8_t)value; break;
        case PIC_PORT_SECONDARY + PIC_REGISTER_IMR: g_secondaryMask = (uint8_t)value; break;
        case PIC_PORT_ELCR: g_elcrLow = (uint8_t)value; break;
        case PIC_PORT_ELCR + 1: g_elcrHigh = (uint8_t)value; break;
        default: CHECK(!"unexpected port write");
    }
    return OS_EOK;
}

// The kernel's assert. The x2APIC registers are never used here.
void
_assert_panic(
    _In_ const char* text)
{
    printf("%s\n", text);
    exit(1);
}

void
CpuReadModelRegister(
    _In_  uint32_t  registerIndex,
    _Out_ uint64_t* value)
{
    (void)registerIndex;
    (void)value;
    CHECK(!"x2APIC register read");
}

void
CpuWriteModelRegister(
    _In_ uint32_t  registerIndex,
    _In_ uint64_t* value)
{
    (void)registerIndex;
    (void)value;
    CHECK(!"x2APIC register write");
}

void*
kmalloc(
    _In_ size_t size)
{
    return malloc(size);
}

// madt.c asks for the SCI only when an override "conforms to the bus". Without an
// FADT such an override is edge, active high.
oserr_t
AcpiTableGetFadt(
    _Out_ const ACPI_TABLE_FADT** fadtOut)
{
    (void)fadtOut;
    return OS_ENOENT;
}

InterruptMode_t
GetApicInterruptMode(void)
{
    return InterruptMode_APIC;
}

// interrupt_gsiv_test.c covers the lines that a Zen CPU treats differently.
int
CpuIsAmdZen(void)
{
    return 0;
}

// Copies the controller, as the interrupt core does. Only the PIC has no context.
oserr_t
InterruptControllerCreate(
    _In_     uuid_t                                id,
    _In_     int                                   interruptLineBase,
    _In_     int                                   numberOfInterrupts,
    _In_     const struct InterruptLineOperations* operations,
    _In_Opt_ void*                                 context)
{
    SystemInterruptController_t* controller = context != NULL ? &g_ioApic : &g_pic;

    g_createCalls++;
    controller->Id = id;
    controller->Type = SystemInterruptControllerLine;
    controller->Line.InterruptLineBase = interruptLineBase;
    controller->Line.NumberOfInterruptLines = numberOfInterrupts;
    controller->Line.Operations = *operations;
    controller->Line.Context = context;
    return OS_EOK;
}

static oserr_t
__SetEnabled(
    _In_ const InterruptControllerResource_t* resource,
    _In_ int                                  enable)
{
    const SystemInterruptLineController_t* line = &resource->Controller->Line;
    return line->Operations.SetEnabled(line->Context, resource, enable);
}

static oserr_t
__CheckOneShot(
    _In_ const InterruptControllerResource_t* resource)
{
    const SystemInterruptLineController_t* line = &resource->Controller->Line;
    return line->Operations.CheckOneShot(line->Context, resource);
}

static void
__Mask(
    _In_ const InterruptControllerResource_t* resource)
{
    const SystemInterruptLineController_t* line = &resource->Controller->Line;
    line->Operations.Mask(line->Context, resource);
}

static void
__Unmask(
    _In_ const InterruptControllerResource_t* resource)
{
    const SystemInterruptLineController_t* line = &resource->Controller->Line;
    line->Operations.Unmask(line->Context, resource);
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

// The last warning, and how many there were.
static char         g_warning[200];
static unsigned int g_warnings;

void
LogAppendMessage(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format,
    ...)
{
    va_list arguments;

    if (level != OSSYSLOGLEVEL_WARNING) {
        return;
    }
    va_start(arguments, format);
    vsnprintf(g_warning, sizeof(g_warning), format, arguments);
    va_end(arguments);
    g_warnings++;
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
    CHECK(g_expectFatal);
    g_fatals++;
}

static uint32_t
__EntryLow(
    _In_ int pin)
{
    return g_ioApicRegisters[0x10 + 2 * pin];
}

static uint32_t
__EntryHigh(
    _In_ int pin)
{
    return g_ioApicRegisters[0x10 + 2 * pin + 1];
}

static InterruptControllerResource_t
__Line(
    _In_ int          line,
    _In_ int          pin,
    _In_ unsigned int acpiConform)
{
    InterruptControllerResource_t resource;

    memset(&resource, 0, sizeof(resource));
    resource.Controller = g_testController;
    resource.TableIndex = INTERRUPT_PHYSICAL_BASE + line;
    resource.Line = line;
    resource.ControllerLine = line - g_testController->Line.InterruptLineBase;
    resource.Pin = pin;
    resource.AcpiConform = acpiConform;
    return resource;
}

// The trigger and polarity bits of a redirection entry.
#define ENTRY_LEVEL_LOW  (APIC_LEVEL_TRIGGER | APIC_ACTIVE_LOW)
#define ENTRY_LEVEL_HIGH APIC_LEVEL_TRIGGER
#define ENTRY_EDGE_LOW   APIC_ACTIVE_LOW
#define ENTRY_EDGE_HIGH  0

// Enables a line on a pin that was never used, and returns the trigger and
// polarity bits of the entry. The entry is reset by hand before and after, so the
// check does not depend on the disable or on an earlier reservation.
static uint32_t
__EnabledTrigger(
    _In_ int          line,
    _In_ int          pin,
    _In_ unsigned int acpiConform)
{
    InterruptControllerResource_t resource = __Line(line, pin, acpiConform);
    uint32_t                      low;

    g_ioApicRegisters[0x10 + 2 * line] = APIC_MASKED;
    g_ioApicRegisters[0x10 + 2 * line + 1] = 0;
    CHECK(__SetEnabled(&resource, 1) == OS_EOK);
    low = __EntryLow(line);
    CHECK(!(low & APIC_MASKED));
    g_ioApicRegisters[0x10 + 2 * line] = APIC_MASKED;
    g_ioApicRegisters[0x10 + 2 * line + 1] = 0;
    return low & ENTRY_LEVEL_LOW;
}

// Takes a line as ArchInterruptTranslateLine does, which applies the MADT override
// of the line, and enables it. Checks the pin that the override names.
static uint32_t
__OverriddenTrigger(
    _In_ int          line,
    _In_ unsigned int acpiConform,
    _In_ int          expectedLine)
{
    X86InterruptApplyOverride(&line, &acpiConform);
    CHECK(line == expectedLine);
    return __EnabledTrigger(line, INTERRUPT_NONE, acpiConform);
}

// The trigger and polarity of a line come from firmware when it describes the
// line, with its own flags or with a MADT override. Other lines have defaults:
// the ELCR for an ISA line, and level, active low for the rest.
static void
__TestTriggerRules(void)
{
    static const struct {
        unsigned int Conform;
        uint32_t     Entry;
    } described[] = {
        { INTERRUPT_ACPICONFORM_PRESENT, ENTRY_EDGE_HIGH },
        { INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_POLARITY, ENTRY_EDGE_LOW },
        { INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_TRIGGERMODE, ENTRY_LEVEL_HIGH },
        { INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_TRIGGERMODE | INTERRUPT_ACPICONFORM_POLARITY,
          ENTRY_LEVEL_LOW }
    };
    // What deviced asks for the SCI: level, active low, shared.
    const unsigned int            sciConform = INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_TRIGGERMODE |
        INTERRUPT_ACPICONFORM_POLARITY | INTERRUPT_ACPICONFORM_SHAREABLE;
    InterruptControllerResource_t resource;

    g_elcrInitialized = 1;
    g_elcrLow = 0;
    g_elcrHigh = 0;

    // A described line gets what firmware says, with and without a PCI pin.
    for (size_t i = 0; i < sizeof(described) / sizeof(described[0]); i++) {
        CHECK(__EnabledTrigger(20, INTERRUPT_NONE, described[i].Conform) == described[i].Entry);
        CHECK(__EnabledTrigger(20, 1, described[i].Conform) == described[i].Entry);
        CHECK(g_elcrLow == 0 && g_elcrHigh == 0);
    }

    // The same for an ISA line. Only a level line sets its ELCR bit. A bit that
    // was set before does not turn a described edge line into a level line.
    for (size_t i = 0; i < sizeof(described) / sizeof(described[0]); i++) {
        g_elcrLow = 0;
        CHECK(__EnabledTrigger(5, INTERRUPT_NONE, described[i].Conform) == described[i].Entry);
        CHECK(g_elcrLow == ((described[i].Entry & APIC_LEVEL_TRIGGER) ? (1U << 5) : 0));
        g_elcrLow = 1U << 5;
        CHECK(__EnabledTrigger(5, INTERRUPT_NONE, described[i].Conform) == described[i].Entry);
    }
    g_elcrLow = 0;

    // MADT overrides: IRQ 0 conforms to the bus (edge, active high), IRQ 9 and
    // 10 are level, active high, and IRQ 5 is edge, active high on GSI 21.
    CHECK(CreateInterruptOverrides(4) == OS_EOK);
    CHECK(RegisterInterruptOverride(0, 2, 0) == OS_EOK);
    CHECK(RegisterInterruptOverride(9, 9, ACPI_MADT_TRIGGER_LEVEL | ACPI_MADT_POLARITY_ACTIVE_HIGH) == OS_EOK);
    CHECK(RegisterInterruptOverride(10, 10, ACPI_MADT_TRIGGER_LEVEL | ACPI_MADT_POLARITY_ACTIVE_HIGH) == OS_EOK);
    CHECK(RegisterInterruptOverride(5, 21, ACPI_MADT_TRIGGER_EDGE | ACPI_MADT_POLARITY_ACTIVE_HIGH) == OS_EOK);

    // An override replaces what the descriptor of the SCI says.
    CHECK(__EnabledTrigger(9, INTERRUPT_NONE, sciConform) == ENTRY_LEVEL_LOW);
    CHECK(__OverriddenTrigger(9, sciConform, 9) == ENTRY_LEVEL_HIGH);

    // It also describes a line whose caller has no description. The defaults of
    // line 10 and of line 21 would be edge, active high and level, active low.
    g_elcrHigh = 0;
    CHECK(__OverriddenTrigger(10, 0, 10) == ENTRY_LEVEL_HIGH);
    CHECK(__OverriddenTrigger(5, 0, 21) == ENTRY_EDGE_HIGH);
    CHECK(__OverriddenTrigger(0, 0, 2) == ENTRY_EDGE_HIGH);

    // A legacy descriptor (IRQ or IRQNoFlags) of IRQ 4, which has no override, gives an
    // edge, active high pin whatever it says, and the ELCR stays as it is. An
    // Interrupt() descriptor of the same line is used as it is. The override of IRQ 10
    // describes the line for a legacy descriptor too.
    g_elcrLow = 0;
    g_elcrHigh = 0;
    for (size_t i = 0; i < sizeof(described) / sizeof(described[0]); i++) {
        CHECK(__OverriddenTrigger(4, described[i].Conform | INTERRUPT_ACPICONFORM_ISA_IRQ, 4) == ENTRY_EDGE_HIGH);
        CHECK(g_elcrLow == 0);
    }
    for (size_t i = 0; i < sizeof(described) / sizeof(described[0]); i++) {
        CHECK(__OverriddenTrigger(4, described[i].Conform, 4) == described[i].Entry);
        CHECK(__OverriddenTrigger(10, described[i].Conform | INTERRUPT_ACPICONFORM_ISA_IRQ, 10) == ENTRY_LEVEL_HIGH);
    }
    free(g_interruptOverrides);
    g_interruptOverrides = NULL;
    g_interruptOverrideCount = 0;

    // The defaults of a line that nothing describes.
    g_elcrLow = 0;
    g_elcrHigh = 0;
    CHECK(__EnabledTrigger(20, INTERRUPT_NONE, 0) == ENTRY_LEVEL_LOW);
    CHECK(__EnabledTrigger(5, INTERRUPT_NONE, 0) == ENTRY_EDGE_HIGH && g_elcrLow == 0);
    g_elcrLow = 1U << 5;
    CHECK(__EnabledTrigger(5, INTERRUPT_NONE, 0) == ENTRY_LEVEL_LOW);
    CHECK(__EnabledTrigger(11, 1, 0) == ENTRY_LEVEL_LOW);

    // The one-shot check follows the same rules. The polarity does not matter.
    for (size_t i = 0; i < sizeof(described) / sizeof(described[0]); i++) {
        resource = __Line(20, INTERRUPT_NONE, described[i].Conform);
        CHECK(__CheckOneShot(&resource) ==
              ((described[i].Entry & APIC_LEVEL_TRIGGER) ? OS_EOK : OS_ENOTSUPPORTED));
    }

    // In PIC mode too. The ELCR bit of a described line is not looked at.
    g_testController = &g_pic;
    resource = __Line(5, INTERRUPT_NONE, INTERRUPT_ACPICONFORM_PRESENT);
    CHECK(__CheckOneShot(&resource) == OS_ENOTSUPPORTED);
    resource = __Line(5, INTERRUPT_NONE, 0);
    CHECK(__CheckOneShot(&resource) == OS_EOK);
    g_testController = &g_ioApic;

    // The trigger does not change where an interrupt goes: an ISA line to the
    // boot CPU, every other line to the CPU with the lowest priority.
    resource = __Line(5, INTERRUPT_NONE, described[3].Conform);
    CHECK(__GetApicConfiguration(&resource) == ENTRY_LEVEL_LOW);
    resource = __Line(20, INTERRUPT_NONE, described[0].Conform);
    CHECK(__GetApicConfiguration(&resource) == (((uint64_t)APIC_DESTINATION(APIC_DESTINATION_ALL) << 32) |
          APIC_DESTINATION_LOGICAL | APIC_DELIVERY_MODE(APIC_MODE_LOWEST_PRIORITY)));
    resource.Line = 11;
    resource.Pin = 1;
    CHECK(__GetApicConfiguration(&resource) == (((uint64_t)APIC_DESTINATION(APIC_DESTINATION_ALL) << 32) |
          APIC_DESTINATION_LOGICAL | APIC_DELIVERY_MODE(APIC_MODE_LOWEST_PRIORITY)));

    g_elcrLow = 0;
    g_elcrInitialized = 0;
    CHECK(g_controllerLockDepth == 0);
    puts("x86 trigger rules: described lines as firmware says, overrides, legacy descriptors, and the defaults of "
         "other lines passed");
}

// The check accepts a level line and refuses an edge line. A line without a pin
// never gets here, as InterruptControllerResolve finds no controller for it.
static void
__TestCheck(void)
{
    InterruptControllerResource_t resource;

    resource = __Line(20, INTERRUPT_NONE, 0);
    CHECK(__CheckOneShot(&resource) == OS_EOK);
    resource = __Line(4, INTERRUPT_NONE, 0);
    CHECK(__CheckOneShot(&resource) == OS_ENOTSUPPORTED);
    resource = __Line(4, INTERRUPT_NONE, INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_TRIGGERMODE);
    CHECK(__CheckOneShot(&resource) == OS_EOK);
    // A PCI pin without routing is level. With routing on an ISA line it
    // takes the routing's trigger.
    resource = __Line(11, 1, 0);
    CHECK(__CheckOneShot(&resource) == OS_EOK);
    resource = __Line(11, 1, INTERRUPT_ACPICONFORM_PRESENT);
    CHECK(__CheckOneShot(&resource) == OS_ENOTSUPPORTED);
    resource = __Line(11, 1, INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_TRIGGERMODE);
    CHECK(__CheckOneShot(&resource) == OS_EOK);

    // In PIC mode only an ISA line in level mode, which needs the ELCR. The PIC
    // has level mode with active low only.
    g_testController = &g_pic;
    g_elcrInitialized = 1;
    resource = __Line(10, INTERRUPT_NONE,
        INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_TRIGGERMODE | INTERRUPT_ACPICONFORM_POLARITY);
    CHECK(__CheckOneShot(&resource) == OS_EOK);
    resource = __Line(10, INTERRUPT_NONE, 0);
    CHECK(__CheckOneShot(&resource) == OS_ENOTSUPPORTED);
    g_elcrHigh = 1U << 2;
    CHECK(__CheckOneShot(&resource) == OS_EOK);
    g_elcrHigh = 0;
    g_elcrInitialized = 0;
    resource = __Line(10, INTERRUPT_NONE,
        INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_TRIGGERMODE | INTERRUPT_ACPICONFORM_POLARITY);
    CHECK(__CheckOneShot(&resource) == OS_ENOTSUPPORTED);
    g_elcrInitialized = 1;
    g_testController = &g_ioApic;
    puts("x86 one-shot check: level I/O APIC pins and level ELCR lines only passed");
}

// Mask and unmask change only the mask bit of the redirection entry, read it
// back, and keep the vector, the delivery mode, the polarity, the trigger and
// the destination. Every access runs under the controller lock.
static void
__TestIoApicMask(void)
{
    InterruptControllerResource_t resource = __Line(20, INTERRUPT_NONE, 0);
    uint32_t                      low;
    uint32_t                      high;
    unsigned int                  reads;

    // A level, active low PCI line, installed by SetEnabled.
    g_ioApicRegisters[0x10 + 2 * 20] = APIC_MASKED;
    CHECK(__SetEnabled(&resource, 1) == OS_EOK);
    low = __EntryLow(20);
    high = __EntryHigh(20);
    CHECK(!(low & APIC_MASKED) && (low & APIC_LEVEL_TRIGGER) && (low & APIC_ACTIVE_LOW));
    CHECK((low & 0xFF) == INTERRUPT_PHYSICAL_BASE + 20);

    reads = g_windowReads;
    __Mask(&resource);
    CHECK(__EntryLow(20) == (low | APIC_MASKED) && __EntryHigh(20) == high);
    CHECK(g_lastWindowWasRead && g_windowReads >= reads + 2);
    CHECK(g_controllerLockDepth == 0);
    __Unmask(&resource);
    CHECK(__EntryLow(20) == low && __EntryHigh(20) == high);
    CHECK(g_controllerLockDepth == 0);

    // A pin that is installed already keeps its entry on a second enable,
    // and a masked pin gets the whole entry. The neighbours never change.
    g_ioApicRegisters[0x10 + 2 * 19] = 0x12345;
    g_ioApicRegisters[0x10 + 2 * 21] = 0x6789A;
    g_ioApicRegisters[0x10 + 2 * 20 + 1] = 0x0F000000;
    CHECK(__SetEnabled(&resource, 1) == OS_EOK);
    CHECK(__EntryLow(20) == low && __EntryHigh(20) == 0x0F000000);
    g_ioApicRegisters[0x10 + 2 * 20 + 1] = high;
    __Mask(&resource);
    CHECK(__SetEnabled(&resource, 1) == OS_EOK);
    CHECK(__EntryLow(20) == low);
    CHECK(__SetEnabled(&resource, 0) == OS_EOK);
    CHECK(__EntryLow(20) == (low | APIC_MASKED) && __EntryHigh(20) == high);
    CHECK(g_lastWindowWasRead);
    CHECK(g_ioApicRegisters[0x10 + 2 * 19] == 0x12345 && g_ioApicRegisters[0x10 + 2 * 21] == 0x6789A);

    // A pin that is on with the vector of another table slot is a kernel bug.
    CHECK(__SetEnabled(&resource, 1) == OS_EOK && g_fatals == 0);
    resource.TableIndex++;
    g_expectFatal = 1;
    (void)__SetEnabled(&resource, 1);
    g_expectFatal = 0;
    CHECK(g_fatals == 1 && __EntryLow(20) == low);
    resource.TableIndex--;
    CHECK(__SetEnabled(&resource, 0) == OS_EOK);
    puts("x86 one-shot mask: only the mask bit changes, read back, under the controller lock passed");
}

// An enable of a pin that still has an SMI entry of the firmware, masked or not. The
// pin gets the whole entry of the driver, with one warning that shows the old one.
// Any other unmasked entry with another vector stays a fatal error, also when its
// delivery mode shares a bit with SMI.
static void
__TestSmiEntry(void)
{
    InterruptControllerResource_t resource = __Line(20, INTERRUPT_NONE, 0);
    unsigned int                  warnings = g_warnings;
    unsigned int                  fatals = g_fatals;
    uint32_t                      low;
    uint32_t                      high;

    // A masked plain pin logs nothing.
    g_ioApicRegisters[0x10 + 2 * 20] = APIC_MASKED;
    g_ioApicRegisters[0x10 + 2 * 20 + 1] = 0;
    CHECK(__SetEnabled(&resource, 1) == OS_EOK && g_warnings == warnings);
    low = __EntryLow(20);
    high = __EntryHigh(20);
    CHECK(!(low & APIC_MASKED) && !ApicIsSmiEntry(low));

    for (int masked = 0; masked <= 1; masked++) {
        g_ioApicRegisters[0x10 + 2 * 20] = 0x231U | (masked ? APIC_MASKED : 0);
        g_ioApicRegisters[0x10 + 2 * 20 + 1] = 0x03000000U;
        CHECK(__SetEnabled(&resource, 1) == OS_EOK);
        CHECK(__EntryLow(20) == low && __EntryHigh(20) == high);
        CHECK(++warnings == g_warnings && g_fatals == fatals);
        CHECK(!strcmp(g_warning, masked ?
            "I/O APIC 2: pin 20 (line 20) had the SMI entry 0x0300000000010231 of the firmware, the entry of the driver replaces it" :
            "I/O APIC 2: pin 20 (line 20) had the SMI entry 0x0300000000000231 of the firmware, the entry of the driver replaces it"));

        // The next enable finds the entry of the driver.
        CHECK(__SetEnabled(&resource, 1) == OS_EOK && g_warnings == warnings);
    }

    // A disable changes only the mask bit of an SMI entry too.
    g_ioApicRegisters[0x10 + 2 * 20] = 0x231U;
    CHECK(__SetEnabled(&resource, 0) == OS_EOK && __EntryLow(20) == (0x231U | APIC_MASKED));

    // The other modes, unmasked and with another vector.
    for (uint32_t mode = 0; mode < 8; mode++) {
        if (mode == APIC_MODE_SMI) {
            continue;
        }
        g_ioApicRegisters[0x10 + 2 * 20] = 0x31U | (mode << 8);
        g_expectFatal = 1;
        (void)__SetEnabled(&resource, 1);
        g_expectFatal = 0;
        CHECK(g_fatals == ++fatals && __EntryLow(20) == (0x31U | (mode << 8)) && g_warnings == warnings);
    }
    g_ioApicRegisters[0x10 + 2 * 20] = APIC_MASKED;
    g_ioApicRegisters[0x10 + 2 * 20 + 1] = 0;
    puts("x86 I/O APIC: an enable replaces an SMI entry with one warning, any other installed entry is fatal passed");
}

// The request bit of a pin, as QEMU's ioapic_set_irq keeps it. A level pin
// follows its line, also while it is masked. An edge pin ignores a line that
// falls, and a line that rises while the pin is masked.
static uint32_t g_pinRequests;

static void
__SetPin(
    _In_ int pin,
    _In_ int level)
{
    if (__EntryLow(pin) & APIC_LEVEL_TRIGGER) {
        g_pinRequests = level ? (g_pinRequests | (1U << pin)) : (g_pinRequests & ~(1U << pin));
    } else if (level && !(__EntryLow(pin) & APIC_MASKED)) {
        g_pinRequests |= 1U << pin;
    }
}

static int
__PinDelivers(
    _In_ int pin)
{
    return !(__EntryLow(pin) & APIC_MASKED) && (g_pinRequests & (1U << pin));
}

// SetEnabled turns a pin off with its mask bit alone, for every line.
// The I/O APIC then still follows a level line, and the next enable finds the
// state that the device is in now. A later reservation replaces the entry.
static void
__TestIoApicDisable(void)
{
    InterruptControllerResource_t resource = __Line(20, INTERRUPT_NONE, 0);
    InterruptControllerResource_t level = __Line(11, 1,
        INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_TRIGGERMODE | INTERRUPT_ACPICONFORM_POLARITY);
    InterruptControllerResource_t edge = __Line(11, 1, INTERRUPT_ACPICONFORM_PRESENT);
    uint32_t                      low;

    // A cause that is raised while the line is off is delivered by the enable.
    g_ioApicRegisters[0x10 + 2 * 20] = APIC_MASKED;
    CHECK(__SetEnabled(&resource, 1) == OS_EOK);
    low = __EntryLow(20);
    CHECK(__SetEnabled(&resource, 0) == OS_EOK);
    CHECK(__EntryLow(20) == (low | APIC_MASKED));
    __SetPin(20, 1);
    CHECK(!__PinDelivers(20));
    CHECK(__SetEnabled(&resource, 1) == OS_EOK);
    CHECK(__EntryLow(20) == low && __PinDelivers(20));

    // A cause that the device takes back while the line is off is gone.
    CHECK(__SetEnabled(&resource, 0) == OS_EOK);
    __SetPin(20, 0);
    CHECK(__SetEnabled(&resource, 1) == OS_EOK);
    CHECK(!__PinDelivers(20));

    // A disable of a line that a one-shot hold has masked keeps it masked, and
    // the next enable opens it.
    __Mask(&resource);
    CHECK(__SetEnabled(&resource, 0) == OS_EOK);
    CHECK(__EntryLow(20) == (low | APIC_MASKED));
    CHECK(__SetEnabled(&resource, 1) == OS_EOK && __EntryLow(20) == low);

    // The EOI of an old I/O APIC for a line that was turned off meanwhile
    // keeps the entry as the disable left it.
    CHECK(__SetEnabled(&resource, 0) == OS_EOK);
    g_localApic[APIC_VERSION / 4] = 0x01;
    ApicSendEoi(20);
    g_localApic[APIC_VERSION / 4] = 0x14;
    CHECK(__EntryLow(20) == (low | APIC_MASKED));

    // A new reservation of a released pin gets its own trigger and polarity,
    // in both directions, and its own vector.
    g_ioApicRegisters[0x10 + 2 * 11] = APIC_MASKED;
    CHECK(__SetEnabled(&level, 1) == OS_EOK);
    low = __EntryLow(11);
    CHECK(!(low & APIC_MASKED) && (low & APIC_LEVEL_TRIGGER) && (low & APIC_ACTIVE_LOW));
    CHECK(__SetEnabled(&level, 0) == OS_EOK);
    edge.TableIndex = INTERRUPT_PHYSICAL_BASE + 12;
    CHECK(__SetEnabled(&edge, 1) == OS_EOK);
    low = __EntryLow(11);
    CHECK(!(low & (APIC_MASKED | APIC_LEVEL_TRIGGER | APIC_ACTIVE_LOW)));
    CHECK((low & 0xFF) == INTERRUPT_PHYSICAL_BASE + 12);
    CHECK(__SetEnabled(&edge, 0) == OS_EOK && __EntryLow(11) == (low | APIC_MASKED));
    CHECK(__SetEnabled(&level, 1) == OS_EOK);
    CHECK((__EntryLow(11) & APIC_LEVEL_TRIGGER) && (__EntryLow(11) & 0xFF) == INTERRUPT_PHYSICAL_BASE + 11);
    CHECK(__SetEnabled(&level, 0) == OS_EOK);
    CHECK(g_controllerLockDepth == 0);
    puts("x86 disable: the trigger and the vector stay, the state of a level line is followed, and a new "
         "reservation gets its own entry passed");
}

// The pin of a second I/O APIC is the line counted from its first GSI. GSI 44 is
// pin 20 of an I/O APIC that starts at GSI 24. Its vector still comes from the GSI.
// The model has one set of registers, which the second I/O APIC uses here.
static void
__TestSecondIoApic(void)
{
    X86IoApic_t                   ioApic = *ApicGetNextIoApic(NULL);
    SystemInterruptController_t   controller = g_ioApic;
    InterruptControllerResource_t resource;
    uint32_t                      low;

    ioApic.Id = 7;
    ioApic.GsiBase = 24;
    controller.Id = ioApic.Id;
    controller.Line.InterruptLineBase = ioApic.GsiBase;
    controller.Line.Context = &ioApic;
    g_testController = &controller;
    resource = __Line(44, INTERRUPT_NONE, 0);

    g_ioApicRegisters[0x10 + 2 * 20] = APIC_MASKED;
    CHECK(__SetEnabled(&resource, 1) == OS_EOK);
    low = __EntryLow(20);
    CHECK(!(low & APIC_MASKED) && (low & 0xFF) == INTERRUPT_PHYSICAL_BASE + 44);
    __Mask(&resource);
    CHECK(__EntryLow(20) == (low | APIC_MASKED));
    __Unmask(&resource);
    CHECK(__EntryLow(20) == low);
    CHECK(__SetEnabled(&resource, 0) == OS_EOK && __EntryLow(20) == (low | APIC_MASKED));
    g_testController = &g_ioApic;
    puts("x86 second I/O APIC: a line is a pin counted from the first GSI passed");
}

// An old I/O APIC (version below 0x10) takes no EOI from the local APIC. The
// EOI switches the entry to masked edge mode and back. A pin that a one-shot
// line holds masked stays masked and level after it.
static void
__TestOldIoApicEoi(void)
{
    InterruptControllerResource_t resource = __Line(20, INTERRUPT_NONE, 0);
    uint32_t                      low;

    g_ioApicRegisters[0x10 + 2 * 20] = APIC_MASKED;
    CHECK(__SetEnabled(&resource, 1) == OS_EOK);
    low = __EntryLow(20);
    __Mask(&resource);
    g_localApic[APIC_VERSION / 4] = 0x01;
    ApicSendEoi(20);
    CHECK(__EntryLow(20) == (low | APIC_MASKED));
    __Unmask(&resource);
    g_pin20WriteCount = 0;
    ApicSendEoi(20);
    CHECK(__EntryLow(20) == low);
    // The entry went through masked edge mode, which clears the remote IRR.
    CHECK(g_pin20WriteCount == 2 && g_pin20Writes[1] == low);
    CHECK(g_pin20Writes[0] == ((low | APIC_MASKED) & ~APIC_LEVEL_TRIGGER));
    g_localApic[APIC_VERSION / 4] = 0x14;
    CHECK(__SetEnabled(&resource, 0) == OS_EOK);
    puts("x86 one-shot EOI of an old I/O APIC: the mask survives passed");
}

// In PIC mode the mask is the line's IMR bit. Every other line keeps its bit.
static void
__TestPicMask(void)
{
    InterruptControllerResource_t primary;
    InterruptControllerResource_t secondary;

    g_testController = &g_pic;
    primary = __Line(3, INTERRUPT_NONE, 0);
    secondary = __Line(10, INTERRUPT_NONE, 0);
    g_primaryMask = 0xA0;
    g_secondaryMask = 0x41;
    __Mask(&primary);
    CHECK(g_primaryMask == 0xA8 && g_secondaryMask == 0x41);
    __Unmask(&primary);
    CHECK(g_primaryMask == 0xA0 && g_secondaryMask == 0x41);
    __Mask(&secondary);
    CHECK(g_primaryMask == 0xA0 && g_secondaryMask == 0x45);
    __Unmask(&secondary);
    CHECK(g_primaryMask == 0xA0 && g_secondaryMask == 0x41);

    // A disable in PIC mode also changes only the IMR bit, not the ELCR.
    g_elcrLow = 0x08;
    CHECK(__SetEnabled(&primary, 0) == OS_EOK);
    CHECK(g_primaryMask == 0xA8 && g_secondaryMask == 0x41 && g_elcrLow == 0x08);
    CHECK(__SetEnabled(&primary, 1) == OS_EOK);
    CHECK(g_primaryMask == 0xA0 && g_elcrLow == 0x08);
    g_elcrLow = 0;
    CHECK(g_controllerLockDepth == 0);
    g_testController = &g_ioApic;
    puts("x86 one-shot PIC mask: only the line's IMR bit changes, under the controller lock passed");
}

// A level ISA line gets its ELCR bit in both modes when it is enabled. A line
// that nothing describes keeps the bit as it is.
static void
__TestIsaTrigger(void)
{
    const unsigned int            level = INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_TRIGGERMODE |
        INTERRUPT_ACPICONFORM_POLARITY;
    SystemInterruptController_t*  controllers[] = { &g_ioApic, &g_pic };
    InterruptControllerResource_t resource;

    for (size_t i = 0; i < sizeof(controllers) / sizeof(controllers[0]); i++) {
        g_testController = controllers[i];
        g_elcrLow = 0;
        g_primaryMask = 0xFF;
        g_ioApicRegisters[0x10 + 2 * 5] = APIC_MASKED;
        resource = __Line(5, INTERRUPT_NONE, 0);
        CHECK(__SetEnabled(&resource, 1) == OS_EOK && g_elcrLow == 0);
        CHECK(__SetEnabled(&resource, 0) == OS_EOK);
        resource = __Line(5, INTERRUPT_NONE, level);
        CHECK(__SetEnabled(&resource, 1) == OS_EOK && g_elcrLow == (1U << 5));
        CHECK(__SetEnabled(&resource, 0) == OS_EOK && g_elcrLow == (1U << 5));
        CHECK(g_primaryMask == 0xFF);
    }
    // In APIC mode the PIC's own mask of the line is never touched.
    g_testController = &g_ioApic;
    resource = __Line(5, INTERRUPT_NONE, level);
    CHECK(__SetEnabled(&resource, 1) == OS_EOK && g_primaryMask == 0xFF);
    CHECK(__SetEnabled(&resource, 0) == OS_EOK);
    g_elcrLow = 0;
    puts("x86 ISA trigger: a level line sets its ELCR bit in both modes passed");
}

int
main(void)
{
    // Without an I/O APIC the PIC gets the ISA lines.
    X86InterruptCreateLineControllers();
    CHECK(g_createCalls == 1 && g_pic.Line.InterruptLineBase == 0 && g_pic.Line.NumberOfInterruptLines == 16);

    // One I/O APIC with 24 pins at GSI 0 and a local APIC of version 0x14.
    CHECK(ApicRegisterIoApic(2, 0, 0xfec00000) == OS_EOK);
    ApicGetNextIoApic(NULL)->Registers = MODEL_IOAPIC_BASE;
    ApicGetNextIoApic(NULL)->PinCount = 24;
    X86InterruptCreateLineControllers();
    CHECK(g_createCalls == 2 && g_ioApic.Id == 2 && g_ioApic.Line.NumberOfInterruptLines == 24);
    g_localApicBaseAddress = (uintptr_t)g_localApic;
    g_localApic[APIC_VERSION / 4] = 0x14;
    for (int pin = 0; pin < 24; pin++) {
        g_ioApicRegisters[0x10 + 2 * pin] = APIC_MASKED;
    }

    // PicGetConfiguration must read both IMR and ELCR while holding the lock.
    g_elcrInitialized = 1;
    g_elcrHigh = 1U << 2;
    g_secondaryMask = 0x41;
    {
        int enabled = -1;
        int levelTriggered = -1;

        g_requireReadLock = 1;
        PicGetConfiguration(10, &enabled, &levelTriggered);
        g_requireReadLock = 0;
        CHECK(enabled == 1 && levelTriggered == 1);
        CHECK(g_controllerLockDepth == 0);
    }
    g_elcrHigh = 0;
    g_elcrInitialized = 0;

    // ApicSetTaskPriority must preserve reserved high bits in TPR.
    g_localApic[APIC_TASK_PRIORITY / 4] = 0x12340055U;
    ApicSetTaskPriority(0xABU);
    CHECK(g_localApic[APIC_TASK_PRIORITY / 4] == 0x123400ABU);

    // First, so a broken trigger rule fails in the test of the rules.
    __TestTriggerRules();
    __TestCheck();
    __TestIoApicMask();
    __TestSmiEntry();
    __TestIoApicDisable();
    __TestSecondIoApic();
    __TestOldIoApicEoi();
    __TestPicMask();
    __TestIsaTrigger();
    free(g_ioApics);
    return 0;
}
