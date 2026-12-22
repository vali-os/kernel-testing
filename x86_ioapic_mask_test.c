// Checks the x86 line hooks of a one-shot line (docs/interrupt-oneshot-design.md,
// K9 and K10) and the disable of every x86 line: InterruptLineCheckOneShot, InterruptLineMask and
// InterruptLineUnmask in kernel/arch/x86/interrupts/api.c, the I/O APIC entry
// functions and the controller lock in apicio.c, the IMR changes of the
// legacy PIC in pic.c and the EOI of old I/O APICs in apichelpers.c.
//
// The I/O APIC is a model of its select (IOREGSEL) and window (IOWIN)
// registers. It replaces ioapic-registers.h and checks that every access runs
// under the controller lock. The PIC is a model of its IMR and ELCR ports.
// x86_ioapic_mask_test.py builds this file, also with mutated copies of the
// sources, named by the *_SOURCE macros.
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(value) do { if (!(value)) { printf("line %d: %s\n", __LINE__, #value); exit(1); } } while (0)

#ifndef API_SOURCE
#define API_SOURCE "../kernel/arch/x86/interrupts/api.c"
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

#include API_SOURCE
#include APICIO_SOURCE
#include PIC_SOURCE
#include APICHELPERS_SOURCE

// The PIC model: the two IMR ports and the two ELCR ports.
static uint8_t g_primaryMask;
static uint8_t g_secondaryMask;
static uint8_t g_elcrLow;
static uint8_t g_elcrHigh;

static SystemMachine_t             g_testMachine;
static InterruptMode_t             g_testMode = InterruptMode_APIC;
static SystemInterruptController_t g_ioApic;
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

oserr_t
ReadDirectIo(
    _In_  DeviceIoType_t type,
    _In_  uintptr_t      address,
    _In_  size_t         width,
    _Out_ size_t*        value)
{
    CHECK(type == DeviceIoPortBased && width == 1);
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

InterruptMode_t
GetApicInterruptMode(void)
{
    return g_testMode;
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

SystemInterruptController_t*
GetInterruptControllerByLine(
    _In_ int line)
{
    return line >= 0 && line < 24 ? &g_ioApic : NULL;
}

int
GetPinOffsetByLine(
    _In_ int line)
{
    return line >= 0 && line < 24 ? line : APIC_NO_GSI;
}

void
LogAppendMessage(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format,
    ...)
{
    (void)level;
    (void)format;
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
    CHECK(!"FATAL");
    (void)message;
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
    resource.Controller = &g_ioApic;
    resource.TableIndex = INTERRUPT_PHYSICAL_BASE + line;
    resource.Line = line;
    resource.Source = line;
    resource.Pin = pin;
    resource.AcpiConform = acpiConform;
    return resource;
}

// The check accepts a level line that an I/O APIC pin has, and refuses
// edges, lines without a pin and lines without a hardware line.
static void
__TestCheck(void)
{
    InterruptControllerResource_t resource;
    SystemInterruptController_t   unmapped = { .Type = SystemInterruptControllerLine };

    // The platform's fallback line controller has no registers.
    unmapped.Line.NumberOfInterruptLines = 24;

    g_testMode = InterruptMode_APIC;
    resource = __Line(20, INTERRUPT_NONE, 0);
    CHECK(InterruptLineCheckOneShot(&resource) == OS_EOK);
    resource = __Line(4, INTERRUPT_NONE, 0);
    CHECK(InterruptLineCheckOneShot(&resource) == OS_ENOTSUPPORTED);
    resource = __Line(4, INTERRUPT_NONE, INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_TRIGGERMODE);
    CHECK(InterruptLineCheckOneShot(&resource) == OS_EOK);
    // A PCI pin without routing is level. With routing on an ISA line it
    // takes the routing's trigger.
    resource = __Line(11, 1, 0);
    CHECK(InterruptLineCheckOneShot(&resource) == OS_EOK);
    resource = __Line(11, 1, INTERRUPT_ACPICONFORM_PRESENT);
    CHECK(InterruptLineCheckOneShot(&resource) == OS_ENOTSUPPORTED);
    resource = __Line(11, 1, INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_TRIGGERMODE);
    CHECK(InterruptLineCheckOneShot(&resource) == OS_EOK);
    resource = __Line(30, INTERRUPT_NONE, 0);
    CHECK(InterruptLineCheckOneShot(&resource) == OS_ENOTSUPPORTED);
    resource = __Line(20, INTERRUPT_NONE, 0);
    resource.Controller = &unmapped;
    CHECK(InterruptLineCheckOneShot(&resource) == OS_ENOTSUPPORTED);
    resource = __Line(20, INTERRUPT_NONE, 0);
    resource.Flags = INTERRUPT_MSI;
    CHECK(InterruptLineCheckOneShot(&resource) == OS_ENOTSUPPORTED);
    resource.Flags = INTERRUPT_SOFT;
    CHECK(InterruptLineCheckOneShot(&resource) == OS_ENOTSUPPORTED);

    // In PIC mode only an ISA line in level mode, which needs the ELCR.
    g_testMode = InterruptMode_PIC;
    g_elcrInitialized = 1;
    resource = __Line(10, INTERRUPT_NONE, INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_TRIGGERMODE);
    CHECK(InterruptLineCheckOneShot(&resource) == OS_EOK);
    resource = __Line(10, INTERRUPT_NONE, 0);
    CHECK(InterruptLineCheckOneShot(&resource) == OS_ENOTSUPPORTED);
    g_elcrHigh = 1U << 2;
    CHECK(InterruptLineCheckOneShot(&resource) == OS_EOK);
    g_elcrHigh = 0;
    g_elcrInitialized = 0;
    resource = __Line(10, INTERRUPT_NONE, INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_TRIGGERMODE);
    CHECK(InterruptLineCheckOneShot(&resource) == OS_ENOTSUPPORTED);
    g_elcrInitialized = 1;
    resource = __Line(20, INTERRUPT_NONE, 0);
    CHECK(InterruptLineCheckOneShot(&resource) == OS_ENOTSUPPORTED);
    g_testMode = InterruptMode_APIC;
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

    // A level, active low PCI line, installed by InterruptConfigure.
    g_ioApicRegisters[0x10 + 2 * 20] = APIC_MASKED;
    CHECK(InterruptConfigure(&resource, 1) == OS_EOK);
    low = __EntryLow(20);
    high = __EntryHigh(20);
    CHECK(!(low & APIC_MASKED) && (low & APIC_LEVEL_TRIGGER) && (low & APIC_ACTIVE_LOW));
    CHECK((low & 0xFF) == INTERRUPT_PHYSICAL_BASE + 20);

    reads = g_windowReads;
    InterruptLineMask(&resource);
    CHECK(__EntryLow(20) == (low | APIC_MASKED) && __EntryHigh(20) == high);
    CHECK(g_lastWindowWasRead && g_windowReads >= reads + 2);
    CHECK(g_controllerLockDepth == 0);
    InterruptLineUnmask(&resource);
    CHECK(__EntryLow(20) == low && __EntryHigh(20) == high);
    CHECK(g_controllerLockDepth == 0);

    // A pin that is installed already keeps its entry on a second enable,
    // and a masked pin gets the whole entry. The neighbours never change.
    g_ioApicRegisters[0x10 + 2 * 19] = 0x12345;
    g_ioApicRegisters[0x10 + 2 * 21] = 0x6789A;
    g_ioApicRegisters[0x10 + 2 * 20 + 1] = 0x0F000000;
    CHECK(InterruptConfigure(&resource, 1) == OS_EOK);
    CHECK(__EntryLow(20) == low && __EntryHigh(20) == 0x0F000000);
    g_ioApicRegisters[0x10 + 2 * 20 + 1] = high;
    InterruptLineMask(&resource);
    CHECK(InterruptConfigure(&resource, 1) == OS_EOK);
    CHECK(__EntryLow(20) == low);
    CHECK(InterruptConfigure(&resource, 0) == OS_EOK);
    CHECK(__EntryLow(20) == (low | APIC_MASKED) && __EntryHigh(20) == high);
    CHECK(g_lastWindowWasRead);
    CHECK(g_ioApicRegisters[0x10 + 2 * 19] == 0x12345 && g_ioApicRegisters[0x10 + 2 * 21] == 0x6789A);
    puts("x86 one-shot mask: only the mask bit changes, read back, under the controller lock passed");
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

// InterruptConfigure turns a pin off with its mask bit alone, for every line.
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
    CHECK(InterruptConfigure(&resource, 1) == OS_EOK);
    low = __EntryLow(20);
    CHECK(InterruptConfigure(&resource, 0) == OS_EOK);
    CHECK(__EntryLow(20) == (low | APIC_MASKED));
    __SetPin(20, 1);
    CHECK(!__PinDelivers(20));
    CHECK(InterruptConfigure(&resource, 1) == OS_EOK);
    CHECK(__EntryLow(20) == low && __PinDelivers(20));

    // A cause that the device takes back while the line is off is gone.
    CHECK(InterruptConfigure(&resource, 0) == OS_EOK);
    __SetPin(20, 0);
    CHECK(InterruptConfigure(&resource, 1) == OS_EOK);
    CHECK(!__PinDelivers(20));

    // A disable of a line that a one-shot hold has masked keeps it masked, and
    // the next enable opens it.
    InterruptLineMask(&resource);
    CHECK(InterruptConfigure(&resource, 0) == OS_EOK);
    CHECK(__EntryLow(20) == (low | APIC_MASKED));
    CHECK(InterruptConfigure(&resource, 1) == OS_EOK && __EntryLow(20) == low);

    // The EOI of an old I/O APIC for a line that was turned off meanwhile
    // keeps the entry as the disable left it.
    CHECK(InterruptConfigure(&resource, 0) == OS_EOK);
    g_localApic[APIC_VERSION / 4] = 0x01;
    ApicSendEoi(20, INTERRUPT_PHYSICAL_BASE + 20);
    g_localApic[APIC_VERSION / 4] = 0x14;
    CHECK(__EntryLow(20) == (low | APIC_MASKED));

    // A new reservation of a released pin gets its own trigger and polarity,
    // in both directions, and its own vector.
    g_ioApicRegisters[0x10 + 2 * 11] = APIC_MASKED;
    CHECK(InterruptConfigure(&level, 1) == OS_EOK);
    low = __EntryLow(11);
    CHECK(!(low & APIC_MASKED) && (low & APIC_LEVEL_TRIGGER) && (low & APIC_ACTIVE_LOW));
    CHECK(InterruptConfigure(&level, 0) == OS_EOK);
    edge.TableIndex = INTERRUPT_PHYSICAL_BASE + 12;
    CHECK(InterruptConfigure(&edge, 1) == OS_EOK);
    low = __EntryLow(11);
    CHECK(!(low & (APIC_MASKED | APIC_LEVEL_TRIGGER | APIC_ACTIVE_LOW)));
    CHECK((low & 0xFF) == INTERRUPT_PHYSICAL_BASE + 12);
    CHECK(InterruptConfigure(&edge, 0) == OS_EOK && __EntryLow(11) == (low | APIC_MASKED));
    CHECK(InterruptConfigure(&level, 1) == OS_EOK);
    CHECK((__EntryLow(11) & APIC_LEVEL_TRIGGER) && (__EntryLow(11) & 0xFF) == INTERRUPT_PHYSICAL_BASE + 11);
    CHECK(InterruptConfigure(&level, 0) == OS_EOK);
    CHECK(g_controllerLockDepth == 0);
    puts("x86 disable: the trigger and the vector stay, the state of a level line is followed, and a new "
         "reservation gets its own entry passed");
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
    CHECK(InterruptConfigure(&resource, 1) == OS_EOK);
    low = __EntryLow(20);
    InterruptLineMask(&resource);
    g_localApic[APIC_VERSION / 4] = 0x01;
    ApicSendEoi(20, INTERRUPT_PHYSICAL_BASE + 20);
    CHECK(__EntryLow(20) == (low | APIC_MASKED));
    InterruptLineUnmask(&resource);
    g_pin20WriteCount = 0;
    ApicSendEoi(20, INTERRUPT_PHYSICAL_BASE + 20);
    CHECK(__EntryLow(20) == low);
    // The entry went through masked edge mode, which clears the remote IRR.
    CHECK(g_pin20WriteCount == 2 && g_pin20Writes[1] == low);
    CHECK(g_pin20Writes[0] == ((low | APIC_MASKED) & ~APIC_LEVEL_TRIGGER));
    g_localApic[APIC_VERSION / 4] = 0x14;
    CHECK(InterruptConfigure(&resource, 0) == OS_EOK);
    puts("x86 one-shot EOI of an old I/O APIC: the mask survives passed");
}

// In PIC mode the mask is the line's IMR bit. Every other line keeps its bit.
static void
__TestPicMask(void)
{
    InterruptControllerResource_t primary = __Line(3, INTERRUPT_NONE, 0);
    InterruptControllerResource_t secondary = __Line(10, INTERRUPT_NONE, 0);

    g_testMode = InterruptMode_PIC;
    g_primaryMask = 0xA0;
    g_secondaryMask = 0x41;
    InterruptLineMask(&primary);
    CHECK(g_primaryMask == 0xA8 && g_secondaryMask == 0x41);
    InterruptLineUnmask(&primary);
    CHECK(g_primaryMask == 0xA0 && g_secondaryMask == 0x41);
    InterruptLineMask(&secondary);
    CHECK(g_primaryMask == 0xA0 && g_secondaryMask == 0x45);
    InterruptLineUnmask(&secondary);
    CHECK(g_primaryMask == 0xA0 && g_secondaryMask == 0x41);

    // A disable in PIC mode also changes only the IMR bit, not the ELCR.
    g_elcrLow = 0x08;
    CHECK(InterruptConfigure(&primary, 0) == OS_EOK);
    CHECK(g_primaryMask == 0xA8 && g_secondaryMask == 0x41 && g_elcrLow == 0x08);
    CHECK(InterruptConfigure(&primary, 1) == OS_EOK);
    CHECK(g_primaryMask == 0xA0 && g_elcrLow == 0x08);
    g_elcrLow = 0;
    CHECK(g_controllerLockDepth == 0);
    g_testMode = InterruptMode_APIC;
    puts("x86 one-shot PIC mask: only the line's IMR bit changes, under the controller lock passed");
}

int
main(void)
{
    // One I/O APIC with 24 pins at GSI 0 and a local APIC of version 0x14.
    g_ioApic.Type = SystemInterruptControllerLine;
    g_ioApic.Line.MemoryAddress = MODEL_IOAPIC_BASE;
    g_ioApic.Line.InterruptLineBase = 0;
    g_ioApic.Line.NumberOfInterruptLines = 24;
    g_localApicBaseAddress = (uintptr_t)g_localApic;
    g_localApic[APIC_VERSION / 4] = 0x14;
    for (int pin = 0; pin < 24; pin++) {
        g_ioApicRegisters[0x10 + 2 * pin] = APIC_MASKED;
    }

    __TestCheck();
    __TestIoApicMask();
    __TestIoApicDisable();
    __TestOldIoApicEoi();
    __TestPicMask();
    return 0;
}
