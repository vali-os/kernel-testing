/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation ? , either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 *
 * Host test of the xHCI driver on a controller that the ACPI device bus
 * publishes (stage B4 of docs/acpi-device-bus-design.md, decision D25).
 *
 * The real HCIControllerCreate and HCIControllerDestroy (controller.c), the
 * DWC3 code (dwc3.c) and the interrupt code (interrupt.c) run against a
 * register model of a DWC_usb31 core as firmware leaves it on the Snapdragon
 * X2 Elite: xHCI registers below 0x8000 and the DWC3 global registers from
 * 0xC100. The values are the ones the design records for the laptop. The
 * USB manager, the bus requests, DMA and the queues are faked.
 *
 * The model fails the test on:
 *   - any write outside the xHCI registers, the DWC3 global registers
 *     included, unless the device is the RP1 DWC3 (which writes its
 *     settings with DeviceIoWrite),
 *   - a register read of the xHCI block that is not 32 bits wide,
 *   - a read of the DWC3 global registers other than through DeviceIoRead.
 *
 * Checked: an ACPI controller starts and stops, the DWC3 profile does not
 * run for it, the log line that names the device comes before the first
 * register read, GSNPSID and GCTL are read once and only for the _HID
 * QCOM0FEE, 64-byte contexts, the firmware handoff, an interrupt that reads
 * the event ring without a log line, and the RP1 profile as before. Run by
 * xhci_acpi_test.py.
 */

#include <threads.h>
// The register waits of the driver sleep between reads. The model answers at
// once, so the sleeps return at once.
static int __TestSleep(const struct timespec* duration, struct timespec* remaining);
#define thrd_sleep __TestSleep
#include "../modules/serial/usb/xhci/dwc3.c"
#include "../modules/serial/usb/xhci/interrupt.c"
#include "../modules/serial/usb/xhci/controller.c"
#undef thrd_sleep
#include <stdarg.h>
#include <stdio.h>

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

/******************************************************************************
 * The register model
 *****************************************************************************/

#define MODEL_LENGTH        0x100000U
#define MODEL_FIRMWARE_SIZE 0xFFFFFU   // the _CRS length firmware gives
#define MODEL_PHYSICAL      0xA400000U

// xHCI layout of the model. CAPLENGTH 0x30, extended capabilities at 0x840
// (HCCPARAMS1.xECP 0x210), runtime registers at 0xA00, doorbells at 0x1000.
#define MODEL_OPERATIONAL   0x30U
#define MODEL_USBCMD        (MODEL_OPERATIONAL + 0x00)
#define MODEL_USBSTS        (MODEL_OPERATIONAL + 0x04)
#define MODEL_PORTS         (MODEL_OPERATIONAL + 0x400)
#define MODEL_PORT_COUNT    4U
#define MODEL_EXTCAPS       0x840U   // behind the registers of 64 root ports
#define MODEL_LEGACY        (MODEL_EXTCAPS + 0x10)
#define MODEL_RUNTIME       0xA00U
#define MODEL_INTERRUPTER   (MODEL_RUNTIME + 0x20)
#define MODEL_DOORBELLS     0x1000U
#define MODEL_DWC3_GLOBALS  0xC100U

static _Alignas(4096) uint32_t g_mmio[MODEL_LENGTH / 4];
static int                     g_rp1Profile;
static unsigned int            g_dwc3Reads;
static size_t                  g_dwc3ReadOffsets[8];
static unsigned int            g_dwc3Writes;
static int                     g_firstAccessLog = -1;

/******************************************************************************
 * The log
 *****************************************************************************/

struct TestLogLine {
    enum OSSysLogLevel Level;
    char               Text[256];
};

static struct TestLogLine g_log[128];
static int                g_logCount;

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format,
    ...)
{
    va_list arguments;

    CHECK(g_logCount < (int)(sizeof(g_log) / sizeof(g_log[0])));
    va_start(arguments, format);
    vsnprintf(g_log[g_logCount].Text, sizeof(g_log[0].Text), format, arguments);
    va_end(arguments);
    g_log[g_logCount].Level = level;
    g_logCount++;
}

// Returns the index of the only log line that contains text, -1 when there
// is none. Two lines fail the test.
static int
__FindLine(
    _In_ const char* text)
{
    int found = -1;

    for (int i = 0; i < g_logCount; i++) {
        if (strstr(g_log[i].Text, text) != NULL) {
            CHECK(found == -1);
            found = i;
        }
    }
    return found;
}

static int
__CountLevel(
    _In_ enum OSSysLogLevel level)
{
    int count = 0;

    for (int i = 0; i < g_logCount; i++) {
        count += g_log[i].Level == level;
    }
    return count;
}

/******************************************************************************
 * Register access
 *****************************************************************************/

static int
__InModel(
    _In_ const volatile void* address,
    _Out_ size_t*             offsetOut)
{
    uintptr_t value = (uintptr_t)address;

    if (value < (uintptr_t)g_mmio || value >= (uintptr_t)g_mmio + sizeof(g_mmio)) {
        return 0;
    }
    *offsetOut = value - (uintptr_t)g_mmio;
    return 1;
}

static void
__NoteAccess(void)
{
    if (g_firstAccessLog < 0) {
        g_firstAccessLog = g_logCount;
    }
}

// The root ports the driver may use, 4 unless a test changes it.
static uint32_t g_portCount = MODEL_PORT_COUNT;

// The xHCI registers the driver may write: the operational registers, the
// root ports, the extended capabilities, interrupter 0 and the doorbells.
static int
__XhciWritable(
    _In_ size_t offset)
{
    return (offset >= MODEL_OPERATIONAL && offset < MODEL_OPERATIONAL + 0x40) ||
           (offset >= MODEL_PORTS && offset < MODEL_PORTS + g_portCount * 0x10) ||
           (offset >= MODEL_EXTCAPS && offset < MODEL_EXTCAPS + 0x20) ||
           (offset >= MODEL_INTERRUPTER && offset < MODEL_INTERRUPTER + 0x20) ||
           (offset >= MODEL_DOORBELLS && offset < MODEL_DOORBELLS + 65 * 4);
}

static void
__ModelWrite(
    _In_ size_t   offset,
    _In_ uint32_t value)
{
    switch (offset) {
        case MODEL_USBCMD: {
            // HCRESET clears itself and leaves the controller halted. RUN
            // decides HCHalted.
            if (value & XHCI_OP_USBCMD_HCRESET) {
                value = 0;
                g_mmio[MODEL_USBSTS / 4] = XHCI_OP_USBSTS_HALTED;
            }
            g_mmio[MODEL_USBCMD / 4] = value;
            if (value & XHCI_OP_USBCMD_RUN) {
                g_mmio[MODEL_USBSTS / 4] &= ~XHCI_OP_USBSTS_HALTED;
            } else {
                g_mmio[MODEL_USBSTS / 4] |= XHCI_OP_USBSTS_HALTED;
            }
        } break;

        case MODEL_USBSTS: {
            // EINT, HSE and PCD are cleared by writing one.
            g_mmio[MODEL_USBSTS / 4] &= ~(value & 0x1CU);
        } break;

        case MODEL_LEGACY: {
            // Firmware gives the controller up as soon as the OS asks.
            if (value & XHCI_LEGSUP_OS_OWNED) {
                value &= ~XHCI_LEGSUP_BIOS_OWNED;
            }
            g_mmio[MODEL_LEGACY / 4] = value;
        } break;

        default: {
            g_mmio[offset / 4] = value;
        } break;
    }
}

void
ReadVolatileMemory(
    _In_ const volatile void* source,
    _In_ volatile void*       destination,
    _In_ size_t               length)
{
    size_t offset;

    if (!__InModel(source, &offset)) {
        memcpy((void*)destination, (const void*)source, length);
        return;
    }

    __NoteAccess();
    CHECK(length == 4 && (offset & 3) == 0);
    CHECK(offset < MODEL_DWC3_GLOBALS);
    *(volatile uint32_t*)destination = g_mmio[offset / 4];
}

void
WriteVolatileMemory(
    _In_ volatile void* destination,
    _In_ void*          source,
    _In_ size_t         length)
{
    size_t   offset;
    uint32_t value;

    if (!__InModel(destination, &offset)) {
        memcpy((void*)destination, source, length);
        return;
    }

    __NoteAccess();
    CHECK(length == 4 && (offset & 3) == 0);
    CHECK(__XhciWritable(offset));
    memcpy(&value, source, sizeof(value));
    __ModelWrite(offset, value);
}

size_t
DeviceIoRead(
    _In_ DeviceIo_t* io,
    _In_ size_t      offset,
    _In_ size_t      width)
{
    CHECK(io->Access.Memory.VirtualBase == (uintptr_t)g_mmio);
    CHECK(width == 4 && offset + width <= io->Access.Memory.Length);
    __NoteAccess();
    if (g_dwc3Reads < sizeof(g_dwc3ReadOffsets) / sizeof(g_dwc3ReadOffsets[0])) {
        g_dwc3ReadOffsets[g_dwc3Reads] = offset;
    }
    g_dwc3Reads++;
    return g_mmio[offset / 4];
}

oserr_t
DeviceIoWrite(
    _In_ DeviceIo_t* io,
    _In_ size_t      offset,
    _In_ size_t      value,
    _In_ size_t      width)
{
    // Only the RP1 profile writes DWC3 settings.
    CHECK(g_rp1Profile);
    CHECK(io->Access.Memory.VirtualBase == (uintptr_t)g_mmio);
    CHECK(width == 4 && offset >= MODEL_DWC3_GLOBALS && offset + width <= io->Access.Memory.Length);
    __NoteAccess();
    g_dwc3Writes++;
    g_mmio[offset / 4] = (uint32_t)value;
    return OS_EOK;
}

/******************************************************************************
 * The USB manager, the bus requests, DMA and the queues
 *****************************************************************************/

static XhciTrb_t              g_eventRing[XHCI_EVENT_RING_ENTRIES];
static struct DeviceResources g_resources;
static enum DeviceStage       g_stages[4];
static unsigned int           g_stageCount;
static uint64_t               g_dmaLimit;
static unsigned int           g_portScans;

UsbManagerController_t*
UsbManagerCreateController(
    _In_ Device_t*              device,
    _In_ enum USBControllerKind kind,
    _In_ size_t                 structureSize)
{
    UsbManagerController_t* controller = calloc(1, structureSize);

    CHECK(controller != NULL && kind == USBCONTROLLER_KIND_XHCI);
    controller->Device = device;
    return controller;
}

oserr_t
DeviceSetStage(
    _In_ uuid_t           device,
    _In_ enum DeviceStage stage)
{
    (void)device;
    CHECK(g_stageCount < 4);
    g_stages[g_stageCount++] = stage;
    return OS_EOK;
}

oserr_t
DeviceGetResources(
    _In_  uuid_t                  device,
    _Out_ struct DeviceResources* resources)
{
    (void)device;
    *resources = g_resources;
    return OS_EOK;
}

oserr_t
DeviceIoAcquire(
    _In_ DeviceIo_t* io)
{
    CHECK(io->Type == DeviceIoMemoryBased && io->Access.Memory.PhysicalBase == MODEL_PHYSICAL);
    io->Access.Memory.VirtualBase = (uintptr_t)g_mmio;
    return OS_EOK;
}

oserr_t
DeviceIoRelease(
    _In_ DeviceIo_t* io)
{
    io->Access.Memory.VirtualBase = 0;
    return OS_EOK;
}

oserr_t
UsbManagerConfigureInterrupt(
    _In_ UsbManagerController_t* controller,
    _In_ InterruptHandler_t      handler,
    _In_ size_t                  controllerSize)
{
    CHECK(controller != NULL && handler != NULL && controllerSize == sizeof(XhciController_t));
    // Interrupts must be off in USBCMD before the handler is installed.
    CHECK(!(g_mmio[MODEL_USBCMD / 4] & XHCI_OP_USBCMD_INTERRUPTER));
    return OS_EOK;
}

oserr_t
DMAOpen(
    _In_    uuid_t              device,
    _In_    uint64_t            addressLimit,
    _InOut_ struct DMAContext** contextOut)
{
    (void)device;
    CHECK(*contextOut == NULL);
    g_dmaLimit = addressLimit;
    *contextOut = (struct DMAContext*)1;
    return OS_EOK;
}

oserr_t
DMAClose(
    _InOut_ struct DMAContext** context)
{
    *context = NULL;
    return OS_EOK;
}

oserr_t
XhciQueueInitialize(
    _In_ XhciController_t* controller)
{
    memset(g_eventRing, 0, sizeof(g_eventRing));
    controller->EventRing = g_eventRing;
    controller->EventRingIndex = 0;
    controller->EventRingCycle = 1;
    controller->EventRingDeviceAddress = 0x80002000ULL;
    controller->ErstDeviceAddress = 0x80003000ULL;
    controller->DCBaaDeviceAddress = 0x80000000ULL;
    controller->CommandRing.DeviceBase = 0x80001000ULL;
    return OS_EOK;
}

oserr_t
XhciQueueDestroy(
    _In_ XhciController_t* controller)
{
    controller->EventRing = NULL;
    return OS_EOK;
}

oserr_t
DeviceInterruptEnable(
    _InOut_ DeviceInterrupt_t* interrupt)
{
    (void)interrupt;
    return OS_EOK;
}

oserr_t
DeviceInterruptDestroy(
    _InOut_ DeviceInterrupt_t* interrupt)
{
    (void)interrupt;
    return OS_EOK;
}

oserr_t
UsbManagerRegisterController(
    _In_ UsbManagerController_t* controller)
{
    (void)controller;
    return OS_EOK;
}

bool
UsbManagerCompleteControllerInitialization(
    _In_ UsbManagerController_t* controller)
{
    controller->State.Phase = USB_CONTROLLER_READY;
    return true;
}

bool
UsbManagerBeginControllerDestroy(
    _In_ UsbManagerController_t* controller)
{
    controller->State.Phase = USB_CONTROLLER_DESTROYING;
    return true;
}

void
UsbManagerRetryControllerDestroy(
    _In_ UsbManagerController_t* controller)
{
    (void)controller;
    CHECK(0);
}

void
UsbManagerDestroyController(
    _In_ UsbManagerController_t* controller)
{
    (void)controller;
}

void
UsbManagerClearTransfers(
    _In_ UsbManagerController_t* controller)
{
    (void)controller;
}

// The detaches that wait when the controller fails (command.c).
static int g_failedDetaches;

void
XhciDevicesFailDetaches(
    _In_ XhciController_t* controller)
{
    (void)controller;
    g_failedDetaches++;
}

void
UsbManagerWakeTransfers(
    _In_ UsbManagerController_t* controller)
{
    (void)controller;
}

void
UsbManagerProcessTransfers(
    _In_ UsbManagerController_t* controller)
{
    (void)controller;
}

void
XhciPortScan(
    _In_ XhciController_t* controller,
    _In_ bool              initial)
{
    (void)controller;
    (void)initial;
    g_portScans++;
}

bool
XhciTransferHandleEvent(
    _In_ XhciController_t* controller,
    _In_ XhciTrb_t*        eventTrb)
{
    (void)controller;
    (void)eventTrb;
    return false;
}

void
XhciCommandHandleCompletion(
    _In_ XhciController_t* controller,
    _In_ XhciTrb_t*        eventTrb)
{
    (void)controller;
    (void)eventTrb;
}

// The lists of libds take a lock. The test runs on one thread.
void spinlock_init(spinlock_t* lock) { (void)lock; }
void spinlock_acquire(spinlock_t* lock) { (void)lock; }
void spinlock_release(spinlock_t* lock) { (void)lock; }

static int
__TestSleep(
    _In_      const struct timespec* duration,
    _Out_Opt_ struct timespec*       remaining)
{
    (void)duration;
    (void)remaining;
    return 0;
}

/******************************************************************************
 * Fixtures
 *****************************************************************************/

// The register state that firmware leaves on the laptop's USB3 (the values
// of "Open questions" in the design). Everything else holds a pattern that
// must survive, so a stray write shows.
static void
__ModelReset(void)
{
    for (size_t i = 0; i < sizeof(g_mmio) / sizeof(g_mmio[0]); i++) {
        g_mmio[i] = 0xA5A50000U | (uint32_t)i;
    }
    memset(g_mmio, 0, MODEL_DWC3_GLOBALS);
    g_mmio[0x00 / 4] = 0x01200030U;              // HCIVERSION 1.20, CAPLENGTH 0x30
    g_mmio[0x04 / 4] = 0x04000340U;              // 64 slots, 3 interrupters, 4 ports
    g_mmio[0x08 / 4] = 0;                        // no scratchpads
    g_mmio[0x10 / 4] = 0x0210FFC5U;              // AC64, CSZ, xECP at 0x840
    g_mmio[0x14 / 4] = MODEL_DOORBELLS;          // DBOFF
    g_mmio[0x18 / 4] = MODEL_RUNTIME;            // RTSOFF
    g_mmio[MODEL_USBCMD / 4] = XHCI_OP_USBCMD_RUN | XHCI_OP_USBCMD_INTERRUPTER;
    g_mmio[MODEL_USBSTS / 4] = 0x18U;
    // A supported protocol capability, then the legacy support capability
    // with the BIOS semaphore still held.
    g_mmio[MODEL_EXTCAPS / 4] = 2U | (4U << 8);
    g_mmio[MODEL_LEGACY / 4] = XHCI_EXTCAP_LEGACY_SUPPORT | XHCI_LEGSUP_BIOS_OWNED;
    g_mmio[(MODEL_LEGACY + 4) / 4] = 0xE0000001U;
    // The DWC3 global registers.
    g_mmio[0xC110 / 4] = 0x00101005U;            // GCTL, port in host mode
    g_mmio[0xC120 / 4] = 0x33313130U;            // GSNPSID, DWC_usb31
    g_mmio[0xC140 / 4] = 0x40208009U;            // GHWPARAMS0, host only

    memset(&g_resources, 0, sizeof(g_resources));
    g_resources.Count = 1;
    g_resources.Registers[0].Type = DeviceIoMemoryBased;
    g_resources.Registers[0].Access.Memory.PhysicalBase = MODEL_PHYSICAL;
    g_resources.Registers[0].Access.Memory.Length = MODEL_FIRMWARE_SIZE;

    g_rp1Profile = 0;
    g_dwc3Reads = g_dwc3Writes = 0;
    g_firstAccessLog = -1;
    g_logCount = 0;
    g_stageCount = 0;
    g_dmaLimit = 0;
    g_portScans = 0;
}

static AcpiDevice_t*
__AcpiDevice(
    _In_ const char* ids,
    _In_ size_t      idLength,
    _In_ const char* path)
{
    AcpiDevice_t* device = calloc(1, sizeof(*device));

    CHECK(device != NULL && idLength <= sizeof(device->Ids));
    device->Base.Kind = DeviceDescriptionAcpi;
    device->Base.Length = sizeof(*device);
    device->Base.Id = 12;
    device->Version = ACPI_DEVICE_VERSION;
    device->Status = 0x0F;
    memcpy(device->Ids, ids, idLength);
    device->IdLength = (uint32_t)idLength;
    strcpy(device->Uid, "3");
    strcpy(device->Path, path);
    CHECK(AcpiDeviceValidate(device));
    return device;
}

// Nothing outside the xHCI registers changed: the DWC3 global registers and
// every other word keep the pattern or the value __ModelReset gave them.
static void
__CheckOutsideUnchanged(void)
{
    for (size_t offset = 0x2000; offset < sizeof(g_mmio); offset += 4) {
        uint32_t expected = 0xA5A50000U | (uint32_t)(offset / 4);

        if (offset == 0xC110) {
            expected = 0x00101005U;
        } else if (offset == 0xC120) {
            expected = 0x33313130U;
        } else if (offset == 0xC140) {
            expected = 0x40208009U;
        } else if (offset < MODEL_DWC3_GLOBALS) {
            expected = 0;
        }
        if (g_mmio[offset / 4] != expected) {
            printf("offset 0x%zx changed to 0x%x\n", offset, g_mmio[offset / 4]);
            CHECK(0);
        }
    }
}

// Runs the creation of one ACPI controller and the checks every ACPI
// controller shares. Returns the running controller.
static XhciController_t*
__StartAcpi(
    _In_ AcpiDevice_t* device)
{
    XhciController_t* controller;
    char              announce[300];
    int               line;

    controller = (XhciController_t*)HCIControllerCreate(&device->Base);
    CHECK(controller != NULL);

    // The line that names the device and its register base comes before the
    // first register read, so a hang on an unclocked block leaves it last.
    snprintf(announce, sizeof(announce), "XHCI 12: %s registers at 0xa400000 (0xfffff bytes), reading them now",
             device->Path);
    line = __FindLine(announce);
    CHECK(line >= 0 && g_log[line].Level == OSSYSLOGLEVEL_DEBUG);
    CHECK(g_firstAccessLog > line);

    // The identity of the xHCI part, with 64-byte contexts.
    line = __FindLine("XHCI 12: xHCI 1.20, 64 slots, 4 ports, 3 interrupters, 64-byte contexts");
    CHECK(line >= 0 && g_log[line].Level == OSSYSLOGLEVEL_DEBUG);
    CHECK(controller->ContextSize == 64 && controller->SlotCount == 64 && controller->Base.PortCount == 4);

    // The whole first range is the xHCI window. No DWC3 profile ran.
    CHECK(controller->RegisterLength == MODEL_FIRMWARE_SIZE);
    CHECK(controller->Dwc3.Registers == NULL && controller->Dwc3.Changed == 0);
    CHECK(g_dwc3Writes == 0);

    // Firmware gave the controller up, and the driver reset and ran it.
    CHECK((g_mmio[MODEL_LEGACY / 4] & (XHCI_LEGSUP_OS_OWNED | XHCI_LEGSUP_BIOS_OWNED)) == XHCI_LEGSUP_OS_OWNED);
    CHECK(g_mmio[(MODEL_LEGACY + 4) / 4] == 0);
    CHECK(g_mmio[MODEL_USBCMD / 4] == (XHCI_OP_USBCMD_RUN | XHCI_OP_USBCMD_INTERRUPTER));
    CHECK(g_mmio[(MODEL_OPERATIONAL + 0x38) / 4] == 64);
    CHECK(g_mmio[MODEL_INTERRUPTER / 4] == XHCI_INTERRUPTER_MANAGEMENT_ENABLE);
    CHECK(g_stageCount == 2 && g_stages[0] == DevicePrepare && g_stages[1] == DeviceStart);
    CHECK(g_dmaLimit == UINT64_MAX && g_portScans == 1);
    CHECK(controller->Base.State.Phase == USB_CONTROLLER_READY);

    // A normal start logs nothing at warning or error level.
    CHECK(__CountLevel(OSSYSLOGLEVEL_WARNING) == 0 && __CountLevel(OSSYSLOGLEVEL_ERROR) == 0);
    __CheckOutsideUnchanged();
    return controller;
}

static void
__Stop(
    _In_ XhciController_t* controller)
{
    CHECK(HCIControllerDestroy(&controller->Base) == OS_EOK);
    CHECK(g_mmio[MODEL_USBSTS / 4] & XHCI_OP_USBSTS_HALTED);
    CHECK(g_stageCount == 3 && g_stages[2] == DeviceStop);
    CHECK(g_dwc3Writes == 0);
    __CheckOutsideUnchanged();
}

/******************************************************************************
 * Tests
 *****************************************************************************/

// The laptop's USB3: _HID QCOM0FEE, _CID PNP0D15.
static void
__TestQualcomm(void)
{
    static const char ids[] = "QCOM0FEE\0PNP0D15";
    AcpiDevice_t*     device;
    XhciController_t* controller;
    int               line;
    int               count;

    __ModelReset();
    device = __AcpiDevice(ids, sizeof(ids), "\\_SB_.USB3");
    controller = __StartAcpi(device);

    // GSNPSID and GCTL are read once, after the line that names the device,
    // and logged in one debug line.
    CHECK(g_dwc3Reads == 2);
    CHECK(g_dwc3ReadOffsets[0] == 0xC120 && g_dwc3ReadOffsets[1] == 0xC110);
    line = __FindLine("XHCI 12: DWC3 core GSNPSID 0x33313130, GCTL 0x00101005");
    CHECK(line >= 0 && g_log[line].Level == OSSYSLOGLEVEL_DEBUG);
    CHECK(line > __FindLine("reading them now"));

    // A normal start prints four lines. The last one names the interrupt
    // moderation the driver set and the value the controller had before.
    CHECK(g_logCount == 4);
    line = __FindLine("XHCI 12: interrupt moderation set to 160 units of 250 ns, it was ");
    CHECK(line == 3 && g_log[line].Level == OSSYSLOGLEVEL_DEBUG);

    // An interrupt reads the waiting port event from the event ring, scans
    // the ports and adds no line.
    count = g_logCount;
    g_eventRing[0].Control = XHCI_TRB_CONTROL_CYCLE | XHCI_TRB_CONTROL_TYPE(XHCI_TRB_TYPE_PORT_STATUS_CHANGE);
    atomic_store(&controller->Base.InterruptStatus, XHCI_OP_USBSTS_EVENT);
    HciInterruptCallback(&controller->Base);
    CHECK(g_logCount == count);
    CHECK(controller->EventRingIndex == 1 && g_portScans == 2);

    __Stop(controller);
    CHECK(g_dwc3Reads == 2);
    free(device);
    puts("xHCI on ACPI: QCOM0FEE starts as plain xHCI, DWC3 read once, nothing written outside xHCI");
}

// The generic ID PNP0D10 reads no DWC3 register and prints three lines.
static void
__TestGeneric(void)
{
    static const char ids[] = "PNP0D10";
    AcpiDevice_t*     device;
    XhciController_t* controller;

    __ModelReset();
    device = __AcpiDevice(ids, sizeof(ids), "\\_SB_.XHC0");
    controller = __StartAcpi(device);
    CHECK(g_dwc3Reads == 0 && __FindLine("DWC3") < 0);
    CHECK(g_logCount == 3);
    __Stop(controller);
    free(device);
    puts("xHCI on ACPI: PNP0D10 starts as plain xHCI, no DWC3 read");
}

// QCOM0FEE as a _CID is not the Qualcomm host: no DWC3 register is read.
static void
__TestQualcommAsCid(void)
{
    static const char ids[] = "VALI0001\0QCOM0FEE\0PNP0D15";
    AcpiDevice_t*     device;
    XhciController_t* controller;

    __ModelReset();
    device = __AcpiDevice(ids, sizeof(ids), "\\_SB_.USB9");
    controller = __StartAcpi(device);
    CHECK(g_dwc3Reads == 0 && __FindLine("DWC3") < 0);
    __Stop(controller);
    free(device);
    puts("xHCI on ACPI: a QCOM0FEE _CID reads no DWC3 register");
}

// A PCI controller has no ACPI line and reads no DWC3 register.
static void
__TestPci(void)
{
    BusDevice_t*      device = calloc(1, sizeof(*device));
    XhciController_t* controller;

    CHECK(device != NULL);
    __ModelReset();
    device->Base.Kind = DeviceDescriptionBus;
    device->Base.Length = sizeof(*device);
    device->Base.Id = 12;
    device->Type = BusTypePci;
    controller = (XhciController_t*)HCIControllerCreate(&device->Base);
    CHECK(controller != NULL);
    CHECK(__FindLine("reading them now") < 0 && g_dwc3Reads == 0);
    CHECK(__FindLine("XHCI 12: xHCI 1.20, 64 slots, 4 ports, 3 interrupters, 64-byte contexts") == 0);
    CHECK(__FindLine("XHCI 12: interrupt moderation set to 160 units of 250 ns, it was ") == 1);
    CHECK(g_logCount == 2);
    __Stop(controller);
    free(device);
    puts("xHCI on PCI: no ACPI line, no DWC3 read");
}

// The RP1 profile of a Device Tree "snps,dwc3" node is unchanged: its
// settings are written, the xHCI window is limited to 0x8000, and the
// settings are restored at the stop.
static void
__TestRp1(void)
{
    static const char compatibles[] = "snps,dwc3";
    PlatformDevice_t* device = calloc(1, sizeof(*device));
    XhciController_t* controller;

    CHECK(device != NULL);
    __ModelReset();
    g_rp1Profile = 1;
    g_mmio[0xC120 / 4] = 0x5533330AU;
    g_mmio[0xC140 / 4] = 1;
    g_resources.ParentPci = (struct DeviceParentPciIdentity) { 0x1de4, 1, 0 };
    device->Base.Kind = DeviceDescriptionPlatform;
    device->Base.Length = sizeof(*device);
    device->Base.Id = 12;
    device->Version = PLATFORM_DEVICE_VERSION;
    device->CompatibleLength = sizeof(compatibles);
    memcpy(device->Compatibles, compatibles, sizeof(compatibles));
    CHECK(PlatformDeviceValidate(device));

    controller = (XhciController_t*)HCIControllerCreate(&device->Base);
    CHECK(controller != NULL);
    CHECK(controller->RegisterLength == 0x8000);
    CHECK(controller->Dwc3.Changed == 6 && g_dwc3Writes == 6);
    CHECK((g_mmio[0xC110 / 4] & (3U << 12)) == (1U << 12));
    CHECK(__FindLine("reading them now") < 0 && __FindLine("GSNPSID") < 0);

    // The controller reports a host error. No command runs any more, so the
    // detaches that wait are ended.
    CHECK(g_failedDetaches == 0);
    atomic_store(&controller->Base.InterruptStatus, XHCI_OP_USBSTS_HOSTERROR);
    HciInterruptCallback(&controller->Base);
    CHECK(g_failedDetaches == 1 && controller->State != XHCI_CONTROLLER_RUNNING);
    CHECK(HCIControllerDestroy(&controller->Base) == OS_EOK);
    CHECK(g_mmio[0xC110 / 4] == 0x00101005U && g_dwc3Writes == 12);
    free(device);
    puts("xHCI on RP1: DWC3 profile, 0x8000 window and restore unchanged");
}

// The driver uses every root port up to USB_MAX_PORTS. Only a controller with more
// is limited, with one warning.
static void
__TestRootPorts(void)
{
    static const uint32_t counts[] = { 26, USB_MAX_PORTS, USB_MAX_PORTS + 1, 255 };
    static const char     ids[] = "PNP0D10";

    for (size_t i = 0; i < sizeof(counts) / sizeof(counts[0]); i++) {
        AcpiDevice_t*     device;
        XhciController_t* controller;
        char              warning[100];
        bool              limited = counts[i] > USB_MAX_PORTS;

        __ModelReset();
        g_mmio[0x04 / 4] = (counts[i] << 24) | 0x340U;
        g_portCount = limited ? USB_MAX_PORTS : counts[i];
        device = __AcpiDevice(ids, sizeof(ids), "\\_SB_.XHC0");
        controller = (XhciController_t*)HCIControllerCreate(&device->Base);
        CHECK(controller != NULL && controller->Base.PortCount == (limited ? USB_MAX_PORTS : counts[i]));
        CHECK(__CountLevel(OSSYSLOGLEVEL_WARNING) == (limited ? 1 : 0) && __CountLevel(OSSYSLOGLEVEL_ERROR) == 0);
        snprintf(warning, sizeof(warning), "XHCI: limiting exposed root ports from %u to %u", counts[i], USB_MAX_PORTS);
        CHECK((__FindLine(warning) >= 0) == limited);
        CHECK(HCIControllerDestroy(&controller->Base) == OS_EOK);
        free(device);
    }
    g_portCount = MODEL_PORT_COUNT;
    puts("xHCI root ports: 26 ports are all used, more than USB_MAX_PORTS are limited with a warning");
}

int
main(void)
{
    __TestRootPorts();
    __TestQualcomm();
    __TestGeneric();
    __TestQualcommAsCid();
    __TestPci();
    __TestRp1();
    return 0;
}
