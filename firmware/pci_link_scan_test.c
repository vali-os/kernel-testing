/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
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
 * Host tests for PciFindCapability, PCIe link and slot scanning, pending
 * bridge bus-number assignment, scan recovery, and the ACS and bus mastering
 * setup that the scan does on hosts with translated DMA.
 */

#include <bus/pci/host-private.h>
#include <bus/pci/config.h>
#include <bus/pci/device.h>
#include <bus/pci/function-handlers.h>
#include <bus/pci/interrupts.h>
#include <ddk/devices/bus.h>
#include <os/syslog.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>

#define CHECK(value) do { if (!(value)) { printf("line %d: %s\n", __LINE__, #value); exit(1); } } while (0)

static unsigned int g_allocations;
static unsigned int g_failAllocationAt;

static void*
__TestCalloc(
    _In_ size_t count,
    _In_ size_t size)
{
    g_allocations++;
    if (g_failAllocationAt != 0 && g_allocations == g_failAllocationAt) {
        g_failAllocationAt = 0;
        return NULL;
    }
    return calloc(count, size);
}

static void*
__TestMalloc(
    _In_ size_t size)
{
    return malloc(size);
}

list_t g_pciDevices = LIST_INIT;
list_t g_pciRoots = LIST_INIT;

PciDevice_t*
PciFindDevice(
    _In_ unsigned int segment,
    _In_ unsigned int bus,
    _In_ unsigned int slot,
    _In_ unsigned int function)
{
    element_t*   element;
    PciDevice_t* device;

    _foreach(element, &g_pciDevices) {
        device = element->value;
        if ((unsigned int)device->Host->Identification.Segment != segment) {
            continue;
        }
        if (device->Bus == bus && device->Slot == slot && device->Function == function) {
            return device;
        }
    }
    return NULL;
}

// A handler for the attach test. It counts its calls and attaches nothing.
static unsigned int g_attachCalls;
static int          g_useHandler;
// What the PciBarNeedsAddress stub answers for every BAR.
static int          g_barNeedsAddress;

static oserr_t
__TestAttach(
    _In_  PciDevice_t*                       device,
    _In_  const struct PciFunctionResources* resources,
    _Out_ void**                             attachmentOut)
{
    (void)device;
    (void)resources;
    g_attachCalls++;
    *attachmentOut = NULL;
    return OS_EOK;
}

static const struct PciFunctionHandler g_testHandler = {
    .Attach = __TestAttach
};

const struct PciFunctionHandler*
PciFunctionHandlerFind(
    _In_ const PciDevice_t* device)
{
    (void)device;
    return g_useHandler ? &g_testHandler : NULL;
}

void
PciProbeBars(
    _In_  PciHost_t*         host,
    _In_  const BusDevice_t* device,
    _In_  uint32_t           headerType,
    _Out_ struct PciBar      bars[PCI_BAR_COUNT])
{
    // The probe tells a host bridge from the class that the scan passes on.
    CHECK(device->Base.Class == PciRead8(host, device->Bus, device->Slot, device->Function, PCI_CLASS_OFFSET));
    CHECK(device->Base.Subclass == PciRead8(host, device->Bus, device->Slot, device->Function,
        PCI_SUBCLASS_OFFSET));
    (void)headerType;
    memset(bars, 0, sizeof(struct PciBar) * PCI_BAR_COUNT);
}

void
PciDiagnoseBars(
    _In_ PciHost_t*          host,
    _In_ const BusDevice_t*  device,
    _In_ const struct PciBar bars[PCI_BAR_COUNT])
{
    (void)host;
    (void)device;
    (void)bars;
}

// The probe stub leaves every BAR absent. g_barNeedsAddress stands in for a
// BAR that PciAssignHostBars still has to place.
int
PciBarNeedsAddress(
    _In_ const struct PciBar* bar)
{
    (void)bar;
    return g_barNeedsAddress;
}

void
PciResolveInterruptLineAndPin(
    _In_ PciDevice_t* parent,
    _In_ int          bus,
    _In_ int          slot,
    _In_ int          function,
    _In_ PciDevice_t* pciDevice)
{
    (void)parent;
    (void)bus;
    (void)slot;
    (void)function;
    (void)pciDevice;
}

static unsigned int g_warnings;
static unsigned int g_traces;
static const char*  g_warningSubstring;
static unsigned int g_warningSubstringMatches;

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format,
    ...)
{
    char    message[512];
    va_list arguments;

    va_start(arguments, format);
    vsnprintf(message, sizeof(message), format, arguments);
    va_end(arguments);

    if (level == OSSYSLOGLEVEL_WARNING) {
        g_warnings++;
        if (g_warningSubstring != NULL && strstr(message, g_warningSubstring) != NULL) {
            g_warningSubstringMatches++;
        }
    } else if (level == OSSYSLOGLEVEL_TRACE) {
        g_traces++;
    }
}

#ifndef CONFIG_SOURCE
#define CONFIG_SOURCE "../../services/deviced/bus/pci/config.c"
#endif
#ifndef SCAN_SOURCE
#define SCAN_SOURCE "../../services/deviced/bus/pci/scan.c"
#endif

#include CONFIG_SOURCE
#define calloc __TestCalloc
#define malloc __TestMalloc
#include SCAN_SOURCE
#undef calloc
#undef malloc
#include "../../services/deviced/bus/pci/strings.c"
#include "../../services/deviced/bus/pci/isolation.c"
#include "../../librt/libds/list.c"

#define MAX_NODES 24

struct __HwNode {
    int          Used;
    int          Parent;
    unsigned int Slot;
    unsigned int Function;
    int          IsBridge;
    int          AliasNonZeroSlots;
    int          FaultOnDownConfig;
    int          FaultOnExtendedRead;
    int          IgnoreBusNumberWrites;
    int          DeadCapabilityReads;
    // The command register reads all ones.
    int          DeadCommandReads;
    // The bus numbers read all ones after this many reads, or never when 0.
    unsigned int DeadBusNumbersAfter;
    // Writes to the expansion ROM register, and whether they are lost.
    unsigned int RomWrites;
    int          StuckRom;
    // Offset of the PCI Express capability, or 0 without one.
    uint8_t      ExpressOffset;
    uint8_t      Config[PCI_EXPRESS_CONFIG_SPACE_SIZE];
};

static struct __HwNode g_hw[MAX_NODES];

#define PCI_AML_CONFIG g_hw
#include "pci_aml_model.inc"

static uint8_t*
__AmlCommand(
    _In_ unsigned int index)
{
    return index < MAX_NODES && g_hw[index].Used ? &g_hw[index].Config[PCI_COMMAND_OFFSET] : NULL;
}

static PciHost_t       g_host;
static PciDevice_t     g_root;
static unsigned int    g_configReads;
// Reads that touch the link status or slot status register of a function.
static unsigned int    g_portStatusReads;
// Reads of the bus numbers of a function with DeadBusNumbersAfter set. It is
// not in the node, as the AML model compares the nodes.
static unsigned int    g_busNumberReads;

static uint16_t
__ReadLe16(
    _In_ const uint8_t* bytes)
{
    return (uint16_t)bytes[0] | ((uint16_t)bytes[1] << 8);
}

static uint32_t
__ReadLe32(
    _In_ const uint8_t* bytes)
{
    return (uint32_t)bytes[0] |
        ((uint32_t)bytes[1] << 8) |
        ((uint32_t)bytes[2] << 16) |
        ((uint32_t)bytes[3] << 24);
}

static void
__WriteLe16(
    _Out_ uint8_t* bytes,
    _In_  uint16_t value)
{
    bytes[0] = (uint8_t)(value & 0xFFU);
    bytes[1] = (uint8_t)(value >> 8);
}

static void
__WriteLe32(
    _Out_ uint8_t* bytes,
    _In_  uint32_t value)
{
    bytes[0] = (uint8_t)(value & 0xFFU);
    bytes[1] = (uint8_t)((value >> 8) & 0xFFU);
    bytes[2] = (uint8_t)((value >> 16) & 0xFFU);
    bytes[3] = (uint8_t)((value >> 24) & 0xFFU);
}

// Routes a configuration request from parentBridge (-1 for root bus) on
// currentBus toward targetBus/slot/function using live Type-1 0x18 registers.
static struct __HwNode*
__RouteConfig(
    _In_ int          parentBridge,
    _In_ unsigned int currentBus,
    _In_ unsigned int targetBus,
    _In_ unsigned int slot,
    _In_ unsigned int function)
{
    unsigned int     effectiveSlot = slot;
    struct __HwNode* match = NULL;
    int              i;

    if (parentBridge >= 0) {
        if (g_hw[parentBridge].FaultOnDownConfig) {
            CHECK(0 && "configuration request crossed a down PCIe link");
        }
        if (g_hw[parentBridge].AliasNonZeroSlots) {
            effectiveSlot = 0;
        }
    }

    if (currentBus == targetBus) {
        for (i = 0; i < MAX_NODES; i++) {
            if (g_hw[i].Used &&
                g_hw[i].Parent == parentBridge &&
                g_hw[i].Slot == effectiveSlot &&
                g_hw[i].Function == function) {
                return &g_hw[i];
            }
        }
        return NULL;
    }

    // Forward across the bridge on currentBus whose programmed range covers targetBus.
    for (i = 0; i < MAX_NODES; i++) {
        uint32_t numbers;
        uint8_t  primary;
        uint8_t  secondary;
        uint8_t  subordinate;

        if (!g_hw[i].Used || g_hw[i].Parent != parentBridge || !g_hw[i].IsBridge) {
            continue;
        }

        numbers = __ReadLe32(&g_hw[i].Config[PCI_BRIDGE_BUS_NUMBERS_OFFSET]);
        primary = (numbers >> PCI_BRIDGE_PRIMARY_BUS_SHIFT) & PCI_BRIDGE_BUS_NUMBER_MASK;
        secondary = (numbers >> PCI_BRIDGE_SECONDARY_BUS_SHIFT) & PCI_BRIDGE_BUS_NUMBER_MASK;
        subordinate = (numbers >> PCI_BRIDGE_SUBORDINATE_BUS_SHIFT) & PCI_BRIDGE_BUS_NUMBER_MASK;

        if (primary == currentBus && secondary != 0 &&
            targetBus >= secondary && targetBus <= subordinate) {
            // Two bridges on the same bus must never decode the same downstream bus.
            CHECK(match == NULL);
            match = &g_hw[i];
        }
    }

    if (match == NULL) {
        return NULL;
    }

    return __RouteConfig(
        (int)(match - g_hw),
        (__ReadLe32(&match->Config[PCI_BRIDGE_BUS_NUMBERS_OFFSET]) >> PCI_BRIDGE_SECONDARY_BUS_SHIFT) & 0xFFU,
        targetBus,
        slot,
        function
    );
}

static int
__IsPortStatusRead(
    _In_ const struct __HwNode* node,
    _In_ size_t                 reg,
    _In_ size_t                 width)
{
    size_t linkStatus = (size_t)node->ExpressOffset + PCI_EXPRESS_LINK_STATUS_OFFSET;
    size_t slotStatus = (size_t)node->ExpressOffset + PCI_EXPRESS_SLOT_STATUS_OFFSET;

    if (node->ExpressOffset == 0) {
        return 0;
    }
    return (reg < linkStatus + sizeof(uint16_t) && reg + width > linkStatus) ||
        (reg < slotStatus + sizeof(uint16_t) && reg + width > slotStatus);
}

static size_t
__HwRead(
    _In_ PciHost_t*   host,
    _In_ unsigned int bus,
    _In_ unsigned int slot,
    _In_ unsigned int function,
    _In_ size_t       reg,
    _In_ size_t       width)
{
    struct __HwNode* node;

    CHECK(++g_configReads < 20000);
    __AmlAccess();
    node = __RouteConfig(-1, host->Identification.BusStart, bus, slot, function);
    if (node == NULL) {
        return (size_t)-1;
    }
    if (node->FaultOnExtendedRead && reg >= PCI_CONFIG_SPACE_SIZE) {
        CHECK(0 && "standard capability walk read into extended configuration space");
    }
    if (node->DeadCapabilityReads && reg >= PCI_CAPABILITY_LIST_MIN_OFFSET) {
        return (size_t)-1;
    }
    if (node->DeadCommandReads && reg == PCI_COMMAND_OFFSET) {
        return (size_t)-1;
    }
    if (node->DeadBusNumbersAfter != 0 && reg == PCI_BRIDGE_BUS_NUMBERS_OFFSET &&
        ++g_busNumberReads > node->DeadBusNumbersAfter) {
        return (size_t)-1;
    }
    if (__IsPortStatusRead(node, reg, width)) {
        g_portStatusReads++;
    }

    if (width == 1) {
        return node->Config[reg];
    }
    if (width == 2) {
        return __ReadLe16(&node->Config[reg]);
    }
    return __ReadLe32(&node->Config[reg]);
}

static void
__HwWrite(
    _In_ PciHost_t*   host,
    _In_ unsigned int bus,
    _In_ unsigned int slot,
    _In_ unsigned int function,
    _In_ size_t       reg,
    _In_ size_t       value,
    _In_ size_t       width)
{
    struct __HwNode* node;

    __AmlAccess();
    __AmlCheckWrite();
    node = __RouteConfig(-1, host->Identification.BusStart, bus, slot, function);
    if (node == NULL) {
        return;
    }
    if (node->IgnoreBusNumberWrites && reg == PCI_BRIDGE_BUS_NUMBERS_OFFSET) {
        return;
    }
    if (reg == PCI_ROM_OFFSET || reg == PCI_BRIDGE_ROM_OFFSET) {
        node->RomWrites++;
        if (node->StuckRom) {
            return;
        }
    }

    if (width == 1) {
        node->Config[reg] = (uint8_t)value;
    } else if (width == 2) {
        __WriteLe16(&node->Config[reg], (uint16_t)value);
    } else {
        __WriteLe32(&node->Config[reg], (uint32_t)value);
    }
}

static const struct PciHostOperations g_hwOperations = {
    .Read = __HwRead,
    .Write = __HwWrite
};

static void
__FreeDiscoveredDevices(void)
{
    element_t*   element;
    element_t*   next;
    PciDevice_t* device;

    for (element = g_pciDevices.head; element != NULL; element = next) {
        next = element->next;
        device = element->value;
        free(device->Header);
        free(device);
    }
    list_construct(&g_pciDevices);
    list_construct(&g_root.Children);
}

static void
__ResetModel(
    _In_ uint8_t busStart,
    _In_ uint8_t busEnd)
{
    __AmlCheckEnd();
    __FreeDiscoveredDevices();
    memset(g_hw, 0, sizeof(g_hw));
    memset(&g_host, 0, sizeof(g_host));
    memset(&g_root, 0, sizeof(g_root));

    g_allocations = 0;
    g_failAllocationAt = 0;
    g_configReads = 0;
    g_portStatusReads = 0;
    g_busNumberReads = 0;
    g_warnings = 0;
    g_traces = 0;
    g_warningSubstring = NULL;
    g_warningSubstringMatches = 0;

    g_host.Identification.HostId = 1;
    g_host.Identification.Segment = 0;
    g_host.Identification.BusStart = busStart;
    g_host.Identification.BusEnd = busEnd;
    g_host.IsExtended = 1;
    g_host.Operations = &g_hwOperations;
    g_host.RootDevice = &g_root;
    __PciHostSetState(&g_host, PciHostReady, OS_EOK);

    g_root.Host = &g_host;
    g_root.Bus = busStart;
    g_root.IsBridge = 1;
    list_construct(&g_root.Children);
}

static int
__AddFunction(
    _In_ int          parent,
    _In_ unsigned int slot,
    _In_ unsigned int function,
    _In_ uint16_t     deviceId,
    _In_ int          isBridge,
    _In_ int          multifunction)
{
    int i;

    for (i = 0; i < MAX_NODES; i++) {
        if (!g_hw[i].Used) {
            g_hw[i].Used = 1;
            g_hw[i].Parent = parent;
            g_hw[i].Slot = slot;
            g_hw[i].Function = function;
            g_hw[i].IsBridge = isBridge;
            __WriteLe16(&g_hw[i].Config[PCI_VENDOR_ID_OFFSET], 0x1234);
            __WriteLe16(&g_hw[i].Config[PCI_DEVICE_ID_OFFSET], deviceId);
            g_hw[i].Config[PCI_CLASS_OFFSET] = isBridge ? PCI_CLASS_BRIDGE : PCI_CLASS_STORAGE;
            g_hw[i].Config[PCI_SUBCLASS_OFFSET] = isBridge ? PCI_BRIDGE_SUBCLASS_PCI : 0x08;
            g_hw[i].Config[PCI_HEADER_TYPE_OFFSET] =
                (isBridge ? PCI_HEADER_TYPE_BRIDGE : PCI_HEADER_TYPE_NORMAL) |
                (multifunction ? PCI_HEADER_TYPE_MULTIFUNCTION : 0);
            return i;
        }
    }
    CHECK(0);
    return -1;
}

static void
__SetBridgeBuses(
    _In_ int     node,
    _In_ uint8_t primary,
    _In_ uint8_t secondary,
    _In_ uint8_t subordinate,
    _In_ uint8_t latency)
{
    uint32_t value = ((uint32_t)primary << PCI_BRIDGE_PRIMARY_BUS_SHIFT) |
        ((uint32_t)secondary << PCI_BRIDGE_SECONDARY_BUS_SHIFT) |
        ((uint32_t)subordinate << PCI_BRIDGE_SUBORDINATE_BUS_SHIFT) |
        ((uint32_t)latency << 24);
    __WriteLe32(&g_hw[node].Config[PCI_BRIDGE_BUS_NUMBERS_OFFSET], value);
}

static void
__AddPcieCapability(
    _In_ int      node,
    _In_ uint8_t  offset,
    _In_ uint8_t  portType,
    _In_ int      slotImplemented,
    _In_ uint32_t linkCapabilities,
    _In_ uint16_t linkStatus,
    _In_ uint16_t slotStatus)
{
    uint16_t status = __ReadLe16(&g_hw[node].Config[PCI_STATUS_OFFSET]);
    uint16_t pcieCap = 2U | ((uint16_t)portType << PCI_EXPRESS_TYPE_SHIFT) |
        (slotImplemented ? PCI_EXPRESS_SLOT_IMPLEMENTED : 0U);

    g_hw[node].ExpressOffset = offset;
    __WriteLe16(&g_hw[node].Config[PCI_STATUS_OFFSET], status | PCI_STATUS_CAPABILITIES_LIST);
    g_hw[node].Config[PCI_CAPABILITY_POINTER_OFFSET] = offset;
    g_hw[node].Config[offset + PCI_CAPABILITY_ID_OFFSET] = PCI_CAPABILITY_ID_EXPRESS;
    g_hw[node].Config[offset + PCI_CAPABILITY_NEXT_OFFSET] = 0;
    __WriteLe16(&g_hw[node].Config[offset + PCI_EXPRESS_CAPABILITIES_OFFSET], pcieCap);
    if ((size_t)offset + PCI_EXPRESS_LINK_REGISTERS_END <= PCI_CONFIG_SPACE_SIZE) {
        __WriteLe32(&g_hw[node].Config[offset + PCI_EXPRESS_LINK_CAPABILITIES_OFFSET], linkCapabilities);
        __WriteLe16(&g_hw[node].Config[offset + PCI_EXPRESS_LINK_STATUS_OFFSET], linkStatus);
    }
    if (slotImplemented && (size_t)offset + PCI_EXPRESS_SLOT_REGISTERS_END <= PCI_CONFIG_SPACE_SIZE) {
        __WriteLe16(&g_hw[node].Config[offset + PCI_EXPRESS_SLOT_STATUS_OFFSET], slotStatus);
    }
}

static void
__TestFindCapability(void)
{
    int endpoint;
    int bridge;
    int cardbus;
    int dead;

    __ResetModel(0, 4);

    // Absent function and function without PCI_STATUS_CAPABILITIES_LIST return 0.
    CHECK(PciFindCapability(&g_host, 0, 0, 0, PCI_CAPABILITY_ID_EXPRESS) == 0);
    endpoint = __AddFunction(-1, 0, 0, 0x1000, 0, 0);
    g_hw[endpoint].Config[PCI_CAPABILITY_POINTER_OFFSET] = 0x50;
    g_hw[endpoint].Config[0x50] = PCI_CAPABILITY_ID_EXPRESS;
    CHECK(PciFindCapability(&g_host, 0, 0, 0, PCI_CAPABILITY_ID_EXPRESS) == 0);

    // Low two reserved pointer bits are masked off; below-0x40 pointers stop.
    __WriteLe16(&g_hw[endpoint].Config[PCI_STATUS_OFFSET], PCI_STATUS_CAPABILITIES_LIST);
    g_hw[endpoint].Config[PCI_CAPABILITY_POINTER_OFFSET] = 0x40 | 0x03;
    g_hw[endpoint].Config[0x40] = PCI_CAPABILITY_ID_MSI;
    g_hw[endpoint].Config[0x41] = 0x58 | 0x02;
    g_hw[endpoint].Config[0x58] = PCI_CAPABILITY_ID_EXPRESS;
    g_hw[endpoint].Config[0x59] = 0x3C;
    CHECK(PciFindCapability(&g_host, 0, 0, 0, PCI_CAPABILITY_ID_MSI) == 0x40);
    CHECK(PciFindCapability(&g_host, 0, 0, 0, PCI_CAPABILITY_ID_EXPRESS) == 0x58);
    CHECK(PciFindCapability(&g_host, 0, 0, 0, PCI_CAPABILITY_ID_MSIX) == 0);

    // A looping capability list terminates after PCI_CAPABILITY_LIST_MAX_ENTRIES.
    bridge = __AddFunction(-1, 1, 0, 0x1001, 1, 0);
    __WriteLe16(&g_hw[bridge].Config[PCI_STATUS_OFFSET], PCI_STATUS_CAPABILITIES_LIST);
    g_hw[bridge].Config[PCI_CAPABILITY_POINTER_OFFSET] = 0x60;
    g_hw[bridge].Config[0x60] = PCI_CAPABILITY_ID_MSI;
    g_hw[bridge].Config[0x61] = 0x70;
    g_hw[bridge].Config[0x70] = PCI_CAPABILITY_ID_MSIX;
    g_hw[bridge].Config[0x71] = 0x60;
    CHECK(PciFindCapability(&g_host, 0, 1, 0, PCI_CAPABILITY_ID_MSIX) == 0x70);
    CHECK(PciFindCapability(&g_host, 0, 1, 0, PCI_CAPABILITY_ID_EXPRESS) == 0);

    // Type 2 (CardBus) headers use 0x34 as an I/O limit register, not a pointer.
    cardbus = __AddFunction(-1, 2, 0, 0x1002, 0, 0);
    g_hw[cardbus].Config[PCI_HEADER_TYPE_OFFSET] = 0x02;
    __WriteLe16(&g_hw[cardbus].Config[PCI_STATUS_OFFSET], PCI_STATUS_CAPABILITIES_LIST);
    g_hw[cardbus].Config[PCI_CAPABILITY_POINTER_OFFSET] = 0x50;
    g_hw[cardbus].Config[0x50] = PCI_CAPABILITY_ID_EXPRESS;
    CHECK(PciFindCapability(&g_host, 0, 2, 0, PCI_CAPABILITY_ID_EXPRESS) == 0);

    // Unreadable capability entries (0xFF) stop immediately instead of walking 48 times.
    dead = __AddFunction(-1, 3, 0, 0x1003, 0, 0);
    __WriteLe16(&g_hw[dead].Config[PCI_STATUS_OFFSET], PCI_STATUS_CAPABILITIES_LIST);
    g_hw[dead].Config[PCI_CAPABILITY_POINTER_OFFSET] = 0x80;
    g_hw[dead].DeadCapabilityReads = 1;
    g_configReads = 0;
    CHECK(PciFindCapability(&g_host, 0, 3, 0, 0xFF) == 0);
    CHECK(g_configReads <= 6);
}

static void
__TestLinkAndSlotScan(void)
{
    int          upRoot;
    int          emptyRoot;
    int          downPopulatedRoot;
    int          downUnslottedRoot;
    int          nonDllUp;
    int          nonDllTraining;
    int          nonDllZeroWidth;
    int          truncatedRoot;
    unsigned int warningsBefore;
    unsigned int tracesBefore;

    __ResetModel(0, 16);

    // Root port with DLL active and slot-aliasing hardware: only slot 0 is scanned,
    // while both functions of a multifunction device at slot 0 are discovered.
    upRoot = __AddFunction(-1, 0, 0, 0x2000, 1, 0);
    g_hw[upRoot].AliasNonZeroSlots = 1;
    __SetBridgeBuses(upRoot, 0, 1, 1, 0);
    __AddPcieCapability(
        upRoot,
        0x70,
        PCI_EXPRESS_TYPE_ROOT_PORT,
        1,
        PCI_EXPRESS_LINK_DLL_ACTIVE_REPORTING,
        PCI_EXPRESS_LINK_DLL_ACTIVE | 0x0010U,
        PCI_EXPRESS_SLOT_PRESENCE_DETECTED
    );
    (void)__AddFunction(upRoot, 0, 0, 0x2001, 0, 1);
    (void)__AddFunction(upRoot, 0, 1, 0x2002, 0, 1);

    // Empty slot: traced, no warning, no config cycle sent across the down link.
    emptyRoot = __AddFunction(-1, 1, 0, 0x2010, 1, 0);
    g_hw[emptyRoot].FaultOnDownConfig = 1;
    __SetBridgeBuses(emptyRoot, 0, 2, 2, 0);
    __AddPcieCapability(
        emptyRoot,
        0x70,
        PCI_EXPRESS_TYPE_ROOT_PORT,
        1,
        PCI_EXPRESS_LINK_DLL_ACTIVE_REPORTING,
        0x0010U,
        0
    );

    PciCheckBus(&g_root, 0);
    CHECK(g_warnings == 0);
    CHECK(g_pciDevices.count == 4);
    CHECK(PciFindDevice(0, 1, 0, 0) != NULL);
    CHECK(PciFindDevice(0, 1, 0, 1) != NULL);
    CHECK(PciFindDevice(0, 1, 1, 0) == NULL);

    // Populated slot and unslotted port with link down both log warnings and skip scan.
    __ResetModel(0, 16);
    downPopulatedRoot = __AddFunction(-1, 0, 0, 0x2020, 1, 0);
    g_hw[downPopulatedRoot].FaultOnDownConfig = 1;
    __SetBridgeBuses(downPopulatedRoot, 0, 1, 1, 0);
    __AddPcieCapability(
        downPopulatedRoot,
        0x70,
        PCI_EXPRESS_TYPE_ROOT_PORT,
        1,
        PCI_EXPRESS_LINK_DLL_ACTIVE_REPORTING,
        0,
        PCI_EXPRESS_SLOT_PRESENCE_DETECTED
    );

    downUnslottedRoot = __AddFunction(-1, 1, 0, 0x2021, 1, 0);
    g_hw[downUnslottedRoot].FaultOnDownConfig = 1;
    __SetBridgeBuses(downUnslottedRoot, 0, 2, 2, 0);
    __AddPcieCapability(
        downUnslottedRoot,
        0x70,
        PCI_EXPRESS_TYPE_DOWNSTREAM_PORT,
        0,
        PCI_EXPRESS_LINK_DLL_ACTIVE_REPORTING,
        0,
        0
    );

    warningsBefore = g_warnings;
    tracesBefore = g_traces;
    PciCheckBus(&g_root, 0);
    CHECK(g_warnings == warningsBefore + 2);
    (void)tracesBefore;
    CHECK(g_pciDevices.count == 2);

    // Ports without DLL_ACTIVE_REPORTING require !LINK_TRAINING and width != 0.
    __ResetModel(0, 16);
    nonDllUp = __AddFunction(-1, 0, 0, 0x2030, 1, 0);
    g_hw[nonDllUp].AliasNonZeroSlots = 1;
    __SetBridgeBuses(nonDllUp, 0, 1, 1, 0);
    __AddPcieCapability(
        nonDllUp,
        0x70,
        PCI_EXPRESS_TYPE_DOWNSTREAM_PORT,
        0,
        0,
        0x0040U,
        0
    );
    (void)__AddFunction(nonDllUp, 0, 0, 0x2031, 0, 0);

    nonDllTraining = __AddFunction(-1, 1, 0, 0x2032, 1, 0);
    g_hw[nonDllTraining].FaultOnDownConfig = 1;
    __SetBridgeBuses(nonDllTraining, 0, 2, 2, 0);
    __AddPcieCapability(
        nonDllTraining,
        0x70,
        PCI_EXPRESS_TYPE_DOWNSTREAM_PORT,
        0,
        0,
        PCI_EXPRESS_LINK_TRAINING | 0x0040U,
        0
    );

    nonDllZeroWidth = __AddFunction(-1, 2, 0, 0x2033, 1, 0);
    g_hw[nonDllZeroWidth].FaultOnDownConfig = 1;
    __SetBridgeBuses(nonDllZeroWidth, 0, 3, 3, 0);
    __AddPcieCapability(
        nonDllZeroWidth,
        0x70,
        PCI_EXPRESS_TYPE_ROOT_PORT,
        0,
        0,
        0,
        0
    );

    PciCheckBus(&g_root, 0);
    CHECK(g_pciDevices.count == 4);
    CHECK(PciFindDevice(0, 1, 0, 0) != NULL);

    // Truncated PCIe capability at 0xF0 must not read into extended config space (0x100+).
    __ResetModel(0, 16);
    truncatedRoot = __AddFunction(-1, 0, 0, 0x2040, 1, 0);
    g_hw[truncatedRoot].FaultOnDownConfig = 1;
    g_hw[truncatedRoot].FaultOnExtendedRead = 1;
    __SetBridgeBuses(truncatedRoot, 0, 1, 1, 0);
    __AddPcieCapability(truncatedRoot, 0xF0, PCI_EXPRESS_TYPE_ROOT_PORT, 1, 0, 0, 0);
    __WriteLe16(&g_hw[truncatedRoot].Config[0xF0 + PCI_EXPRESS_LINK_STATUS_OFFSET],
        PCI_EXPRESS_LINK_DLL_ACTIVE | 0x0040U);
    PciCheckBus(&g_root, 0);
    CHECK(g_pciDevices.count == 1);
    CHECK(g_warnings == 1);
}

// Adds Root Port 00:01.0 with the registers of a pcie-root-port on QEMU q35,
// which plugs PCI devices through ACPI by default. The port reports a link
// that is down and an empty slot, whether or not a device sits behind it.
static int
__AddQ35RootPort(void)
{
    int rootPort;

    rootPort = __AddFunction(-1, 1, 0, 0x2050, 1, 0);
    g_hw[rootPort].AliasNonZeroSlots = 1;
    __AddPcieCapability(rootPort, 0x54, PCI_EXPRESS_TYPE_ROOT_PORT, 1, 0x00300606U, 0x0011U, 0x0000U);
    CHECK(__ReadLe16(&g_hw[rootPort].Config[0x54 + PCI_EXPRESS_CAPABILITIES_OFFSET]) == 0x0142U);
    return rootPort;
}

// A host that reads all ones across a link that is down. The scan asks for
// device 0 behind every port and reads no link or slot status.
static void
__TestDownLinkReadsOnes(void)
{
    int          rootPort;
    PciDevice_t* port;

    // The device behind the port is found although its link reads as down.
    __ResetModel(0, 4);
    g_host.DownLinkRead = PciHostDownLinkReadsOnes;
    rootPort = __AddQ35RootPort();
    __SetBridgeBuses(rootPort, 0, 1, 1, 0);
    (void)__AddFunction(rootPort, 0, 0, 0x2051, 0, 0);
    PciCheckBus(&g_root, 0);
    CHECK(g_pciDevices.count == 2);
    CHECK(PciFindDevice(0, 1, 0, 0) != NULL && PciFindDevice(0, 1, 0, 0)->Header->DeviceId == 0x2051);
    CHECK(g_warnings == 0);
    CHECK(g_portStatusReads == 0);

    // The same machine on a host that does not know. The scan reads both
    // status registers and leaves the bus alone.
    __ResetModel(0, 4);
    rootPort = __AddQ35RootPort();
    __SetBridgeBuses(rootPort, 0, 1, 1, 0);
    (void)__AddFunction(rootPort, 0, 0, 0x2051, 0, 0);
    PciCheckBus(&g_root, 0);
    CHECK(g_pciDevices.count == 1);
    CHECK(g_portStatusReads == 2);

    // Nothing sits behind the port.
    __ResetModel(0, 4);
    g_host.DownLinkRead = PciHostDownLinkReadsOnes;
    rootPort = __AddQ35RootPort();
    __SetBridgeBuses(rootPort, 0, 1, 1, 0);
    PciCheckBus(&g_root, 0);
    PciNumberPendingBridges(&g_host);
    CHECK(g_pciDevices.count == 1);
    CHECK(__ReadLe32(&g_hw[rootPort].Config[PCI_BRIDGE_BUS_NUMBERS_OFFSET]) == 0x00010100U);
    CHECK(g_warnings == 0);
    CHECK(g_portStatusReads == 0);

    // Nothing sits behind the port, and firmware gave it no bus numbers. It
    // gets the lowest free bus. Its range first covers buses 1 to 4 and
    // shrinks to bus 1, as no bridge was found behind it.
    __ResetModel(0, 4);
    g_host.DownLinkRead = PciHostDownLinkReadsOnes;
    rootPort = __AddQ35RootPort();
    PciCheckBus(&g_root, 0);
    port = PciFindDevice(0, 0, 1, 0);
    CHECK(port != NULL && port->BusNumbers == PciBridgeBusesPending);
    PciNumberPendingBridges(&g_host);
    CHECK(port->BusNumbers == PciBridgeBusesAssigned);
    CHECK(__ReadLe32(&g_hw[rootPort].Config[PCI_BRIDGE_BUS_NUMBERS_OFFSET]) == 0x00010100U);
    CHECK(g_pciDevices.count == 1);
    CHECK(g_warnings == 0);
    CHECK(g_portStatusReads == 0);
}

static void
__TestPendingBridgeNumbering(void)
{
    int          rootPortA;
    int          switchUp;
    int          switchDown0;
    int          switchDownEmpty;
    int          switchDown5;
    int          firmwareBridge;
    int          firmwareChild;
    int          rootPortB;
    int          rejectedBridge;
    int          afterRejected;
    int          tightParent;
    int          tightChild;
    PciDevice_t* dev;

    __ResetModel(0, 8);

    // 0:1.0: unnumbered Root Port (latency timer 0x40) -> PCIe switch -> two
    // populated downstream ports (slots 0 and 5) plus one empty downstream port.
    rootPortA = __AddFunction(-1, 1, 0, 0x3000, 1, 0);
    g_hw[rootPortA].AliasNonZeroSlots = 1;
    __SetBridgeBuses(rootPortA, 0, 0, 0, 0x40);
    __AddPcieCapability(
        rootPortA,
        0x80,
        PCI_EXPRESS_TYPE_ROOT_PORT,
        0,
        PCI_EXPRESS_LINK_DLL_ACTIVE_REPORTING,
        PCI_EXPRESS_LINK_DLL_ACTIVE | 0x0040U,
        0
    );

    switchUp = __AddFunction(rootPortA, 0, 0, 0x3001, 1, 0);
    __AddPcieCapability(switchUp, 0x80, PCI_EXPRESS_TYPE_UPSTREAM_PORT, 0, 0, 0, 0);

    switchDown0 = __AddFunction(switchUp, 0, 0, 0x3002, 1, 0);
    g_hw[switchDown0].AliasNonZeroSlots = 1;
    __AddPcieCapability(
        switchDown0,
        0x80,
        PCI_EXPRESS_TYPE_DOWNSTREAM_PORT,
        1,
        PCI_EXPRESS_LINK_DLL_ACTIVE_REPORTING,
        PCI_EXPRESS_LINK_DLL_ACTIVE | 0x0010U,
        PCI_EXPRESS_SLOT_PRESENCE_DETECTED
    );
    (void)__AddFunction(switchDown0, 0, 0, 0x3010, 0, 0);

    switchDownEmpty = __AddFunction(switchUp, 1, 0, 0x3003, 1, 0);
    g_hw[switchDownEmpty].FaultOnDownConfig = 1;
    __AddPcieCapability(
        switchDownEmpty,
        0x80,
        PCI_EXPRESS_TYPE_DOWNSTREAM_PORT,
        1,
        PCI_EXPRESS_LINK_DLL_ACTIVE_REPORTING,
        0,
        0
    );

    // Slot 5 on the switch internal bus checks that Upstream Ports scan all 32 slots.
    switchDown5 = __AddFunction(switchUp, 5, 0, 0x3004, 1, 0);
    g_hw[switchDown5].AliasNonZeroSlots = 1;
    __AddPcieCapability(
        switchDown5,
        0x80,
        PCI_EXPRESS_TYPE_DOWNSTREAM_PORT,
        1,
        PCI_EXPRESS_LINK_DLL_ACTIVE_REPORTING,
        PCI_EXPRESS_LINK_DLL_ACTIVE | 0x0010U,
        PCI_EXPRESS_SLOT_PRESENCE_DETECTED
    );
    (void)__AddFunction(switchDown5, 0, 0, 0x3011, 0, 0);

    // 0:2.0: firmware-numbered bridge owning buses 5..6, with an unnumbered
    // child bridge at 5:3.0 that must receive bus 6 inside its parent's range.
    firmwareBridge = __AddFunction(-1, 2, 0, 0x3020, 1, 0);
    __SetBridgeBuses(firmwareBridge, 0, 5, 6, 0);
    firmwareChild = __AddFunction(firmwareBridge, 3, 0, 0x3021, 1, 0);
    (void)__AddFunction(firmwareChild, 7, 0, 0x3022, 0, 0);

    // 0:3.0: sibling unnumbered Root Port that must skip buses 1..6 and take bus 7,
    // then shrink from 7..8 to 7..7 so 0:4.0 still has bus 8 available to try.
    rootPortB = __AddFunction(-1, 3, 0, 0x3030, 1, 0);
    g_hw[rootPortB].AliasNonZeroSlots = 1;
    __AddPcieCapability(
        rootPortB,
        0x80,
        PCI_EXPRESS_TYPE_ROOT_PORT,
        0,
        PCI_EXPRESS_LINK_DLL_ACTIVE_REPORTING,
        PCI_EXPRESS_LINK_DLL_ACTIVE | 0x0010U,
        0
    );
    (void)__AddFunction(rootPortB, 0, 0, 0x3031, 0, 0);

    // 0:4.0: bridge that ignores writes to 0x18; readback check marks it Unavailable
    // before PciCheckBus can mark bus 8 as scanned, leaving bus 8 free for 0:5.0.
    rejectedBridge = __AddFunction(-1, 4, 0, 0x3040, 1, 0);
    g_hw[rejectedBridge].IgnoreBusNumberWrites = 1;
    afterRejected = __AddFunction(-1, 5, 0, 0x3041, 1, 0);
    (void)__AddFunction(afterRejected, 0, 0, 0x3042, 0, 0);

    PciCheckBus(&g_root, 0);
    PciNumberPendingBridges(&g_host);

    // Verify exact programmed registers, preserved latency timer, and shrunk ranges.
    CHECK(__ReadLe32(&g_hw[rootPortA].Config[PCI_BRIDGE_BUS_NUMBERS_OFFSET]) == 0x40040100U);
    CHECK(__ReadLe32(&g_hw[switchUp].Config[PCI_BRIDGE_BUS_NUMBERS_OFFSET]) == 0x00040201U);
    CHECK(__ReadLe32(&g_hw[switchDown0].Config[PCI_BRIDGE_BUS_NUMBERS_OFFSET]) == 0x00030302U);
    CHECK(__ReadLe32(&g_hw[switchDownEmpty].Config[PCI_BRIDGE_BUS_NUMBERS_OFFSET]) == 0U);
    CHECK(__ReadLe32(&g_hw[switchDown5].Config[PCI_BRIDGE_BUS_NUMBERS_OFFSET]) == 0x00040402U);
    CHECK(__ReadLe32(&g_hw[firmwareBridge].Config[PCI_BRIDGE_BUS_NUMBERS_OFFSET]) == 0x00060500U);
    CHECK(__ReadLe32(&g_hw[firmwareChild].Config[PCI_BRIDGE_BUS_NUMBERS_OFFSET]) == 0x00060605U);
    CHECK(__ReadLe32(&g_hw[rootPortB].Config[PCI_BRIDGE_BUS_NUMBERS_OFFSET]) == 0x00070700U);
    CHECK(__ReadLe32(&g_hw[afterRejected].Config[PCI_BRIDGE_BUS_NUMBERS_OFFSET]) == 0x00080800U);

    CHECK(PciFindDevice(0, 3, 0, 0) != NULL && PciFindDevice(0, 3, 0, 0)->Header->DeviceId == 0x3010);
    CHECK(PciFindDevice(0, 4, 0, 0) != NULL && PciFindDevice(0, 4, 0, 0)->Header->DeviceId == 0x3011);
    CHECK(PciFindDevice(0, 6, 7, 0) != NULL && PciFindDevice(0, 6, 7, 0)->Header->DeviceId == 0x3022);
    CHECK(PciFindDevice(0, 7, 0, 0) != NULL && PciFindDevice(0, 7, 0, 0)->Header->DeviceId == 0x3031);
    CHECK(PciFindDevice(0, 8, 0, 0) != NULL && PciFindDevice(0, 8, 0, 0)->Header->DeviceId == 0x3042);

    dev = PciFindDevice(0, 0, 4, 0);
    CHECK(dev != NULL && dev->BusNumbers == PciBridgeBusesUnavailable);

    // Tight parent bridge (Secondary == Subordinate == 1) leaves no bus numbers behind it;
    // warning message must not print an inverted range like "buses 2-1".
    __ResetModel(0, 2);
    g_warningSubstring = "buses 2-1";
    tightParent = __AddFunction(-1, 0, 0, 0x3050, 1, 0);
    __SetBridgeBuses(tightParent, 0, 1, 1, 0);
    tightChild = __AddFunction(tightParent, 0, 0, 0x3051, 1, 0);
    (void)tightChild;
    PciCheckBus(&g_root, 0);
    PciNumberPendingBridges(&g_host);
    dev = PciFindDevice(0, 1, 0, 0);
    CHECK(dev != NULL && dev->BusNumbers == PciBridgeBusesUnavailable);
    CHECK(g_warnings == 1 && g_warningSubstringMatches == 0);
}

static void
__TestScanRecovery(void)
{
    int          pendingRoot;
    int          firmwareRoot;
    int          rootPort;
    int          switchUp;
    int          switchDown0;
    int          switchDown2;
    int          siblingRoot;
    PciDevice_t* dev;

    // Case 1: allocation fails on a firmware-numbered bridge (0:2.0, bus 1)
    // after an unnumbered bridge (0:1.0) was already added. PciNumberPendingBridges
    // must wait for PciRecoverScan instead of colliding 0:1.0 onto bus 1.
    __ResetModel(0, 4);
    pendingRoot = __AddFunction(-1, 1, 0, 0x4000, 1, 0);
    (void)__AddFunction(pendingRoot, 0, 0, 0x4001, 0, 0);
    firmwareRoot = __AddFunction(-1, 2, 0, 0x4002, 1, 0);
    __SetBridgeBuses(firmwareRoot, 0, 1, 1, 0);
    (void)__AddFunction(firmwareRoot, 0, 0, 0x4003, 0, 0);

    // Fail allocation of 0:2.0 (2nd PciDevice_t calloc).
    g_failAllocationAt = 2;
    PciCheckBus(&g_root, 0);
    PciNumberPendingBridges(&g_host);
    CHECK(g_host.Status.State == PciHostScanIncomplete);
    dev = PciFindDevice(0, 0, 1, 0);
    CHECK(dev != NULL && dev->BusNumbers == PciBridgeBusesPending);
    CHECK(__ReadLe32(&g_hw[pendingRoot].Config[PCI_BRIDGE_BUS_NUMBERS_OFFSET]) == 0U);

    CHECK(PciRecoverScan(&g_host) == OS_EOK);
    CHECK(dev->BusNumbers == PciBridgeBusesAssigned);
    CHECK(__ReadLe32(&g_hw[pendingRoot].Config[PCI_BRIDGE_BUS_NUMBERS_OFFSET]) == 0x00020200U);
    CHECK(PciFindDevice(0, 1, 0, 0) != NULL && PciFindDevice(0, 1, 0, 0)->Header->DeviceId == 0x4003);
    CHECK(PciFindDevice(0, 2, 0, 0) != NULL && PciFindDevice(0, 2, 0, 0)->Header->DeviceId == 0x4001);

    // Case 2: allocation fails inside a nested PciBridgeBusesSizing subtree
    // (2:2.0 behind switch upstream port 1:0.0, behind unnumbered root port 0:0.0).
    // Both 0:0.0 and 1:0.0 must keep their open ranges until PciRecoverScan
    // finishes 2:0.0 and 2:2.0, then shrink to 1..4 and 2..4 so sibling 0:1.0
    // receives the remaining bus 5.
    __ResetModel(0, 5);
    rootPort = __AddFunction(-1, 0, 0, 0x4010, 1, 0);
    g_hw[rootPort].AliasNonZeroSlots = 1;
    __AddPcieCapability(
        rootPort,
        0x80,
        PCI_EXPRESS_TYPE_ROOT_PORT,
        0,
        PCI_EXPRESS_LINK_DLL_ACTIVE_REPORTING,
        PCI_EXPRESS_LINK_DLL_ACTIVE | 0x0040U,
        0
    );
    switchUp = __AddFunction(rootPort, 0, 0, 0x4011, 1, 0);
    __AddPcieCapability(switchUp, 0x80, PCI_EXPRESS_TYPE_UPSTREAM_PORT, 0, 0, 0, 0);

    switchDown0 = __AddFunction(switchUp, 0, 0, 0x4012, 1, 0);
    g_hw[switchDown0].AliasNonZeroSlots = 1;
    __AddPcieCapability(
        switchDown0,
        0x80,
        PCI_EXPRESS_TYPE_DOWNSTREAM_PORT,
        0,
        PCI_EXPRESS_LINK_DLL_ACTIVE_REPORTING,
        PCI_EXPRESS_LINK_DLL_ACTIVE | 0x0010U,
        0
    );
    (void)__AddFunction(switchDown0, 0, 0, 0x4013, 0, 0);

    switchDown2 = __AddFunction(switchUp, 2, 0, 0x4014, 1, 0);
    g_hw[switchDown2].AliasNonZeroSlots = 1;
    __AddPcieCapability(
        switchDown2,
        0x80,
        PCI_EXPRESS_TYPE_DOWNSTREAM_PORT,
        0,
        PCI_EXPRESS_LINK_DLL_ACTIVE_REPORTING,
        PCI_EXPRESS_LINK_DLL_ACTIVE | 0x0010U,
        0
    );
    (void)__AddFunction(switchDown2, 0, 0, 0x4015, 0, 0);

    siblingRoot = __AddFunction(-1, 1, 0, 0x4016, 1, 0);
    (void)__AddFunction(siblingRoot, 0, 0, 0x4017, 0, 0);

    // Allocations: 1=rootPort, 2=siblingRoot, 3=switchUp, 4=switchDown0, 5=switchDown2 (fail).
    g_failAllocationAt = 5;
    PciCheckBus(&g_root, 0);
    PciNumberPendingBridges(&g_host);
    CHECK(g_host.Status.State == PciHostScanIncomplete);
    CHECK(PciFindDevice(0, 0, 0, 0) != NULL &&
          PciFindDevice(0, 0, 0, 0)->BusNumbers == PciBridgeBusesSizing);
    dev = PciFindDevice(0, 1, 0, 0);
    CHECK(dev != NULL && dev->BusNumbers == PciBridgeBusesSizing);
    CHECK(__ReadLe32(&g_hw[rootPort].Config[PCI_BRIDGE_BUS_NUMBERS_OFFSET]) == 0x00050100U);
    CHECK(__ReadLe32(&g_hw[switchUp].Config[PCI_BRIDGE_BUS_NUMBERS_OFFSET]) == 0x00050201U);

    CHECK(PciRecoverScan(&g_host) == OS_EOK);
    CHECK(PciFindDevice(0, 0, 0, 0)->BusNumbers == PciBridgeBusesAssigned);
    CHECK(dev->BusNumbers == PciBridgeBusesAssigned);
    CHECK(__ReadLe32(&g_hw[rootPort].Config[PCI_BRIDGE_BUS_NUMBERS_OFFSET]) == 0x00040100U);
    CHECK(__ReadLe32(&g_hw[switchUp].Config[PCI_BRIDGE_BUS_NUMBERS_OFFSET]) == 0x00040201U);
    CHECK(__ReadLe32(&g_hw[switchDown0].Config[PCI_BRIDGE_BUS_NUMBERS_OFFSET]) == 0x00030302U);
    CHECK(__ReadLe32(&g_hw[switchDown2].Config[PCI_BRIDGE_BUS_NUMBERS_OFFSET]) == 0x00040402U);
    CHECK(__ReadLe32(&g_hw[siblingRoot].Config[PCI_BRIDGE_BUS_NUMBERS_OFFSET]) == 0x00050500U);
    CHECK(PciFindDevice(0, 3, 0, 0) != NULL && PciFindDevice(0, 3, 0, 0)->Header->DeviceId == 0x4013);
    CHECK(PciFindDevice(0, 4, 0, 0) != NULL && PciFindDevice(0, 4, 0, 0)->Header->DeviceId == 0x4015);
    CHECK(PciFindDevice(0, 5, 0, 0) != NULL && PciFindDevice(0, 5, 0, 0)->Header->DeviceId == 0x4017);

    __FreeDiscoveredDevices();
}

// Places an ACS capability at 0x100 that reports SV, RR, CR and UF, with the
// given control bits on.
static void
__AddAcsCapability(
    _In_ int      node,
    _In_ uint16_t control)
{
    __WriteLe32(&g_hw[node].Config[PCI_EXTENDED_CAPABILITY_START], PCI_EXTENDED_CAPABILITY_ID_ACS | (1U << 16));
    __WriteLe16(&g_hw[node].Config[PCI_EXTENDED_CAPABILITY_START + PCI_ACS_CAPABILITY_OFFSET],
        PCI_ACS_ISOLATION_BITS);
    __WriteLe16(&g_hw[node].Config[PCI_EXTENDED_CAPABILITY_START + PCI_ACS_CONTROL_OFFSET], control);
}

static uint16_t
__AcsControl(
    _In_ int node)
{
    return __ReadLe16(&g_hw[node].Config[PCI_EXTENDED_CAPABILITY_START + PCI_ACS_CONTROL_OFFSET]);
}

static uint16_t
__Command(
    _In_ int node)
{
    return __ReadLe16(&g_hw[node].Config[PCI_COMMAND_OFFSET]);
}

// Builds Root Port 00:01.0 (bus 1) with an endpoint 01:00.0 below it, and a
// second endpoint 00:02.0 on the root bus. Firmware left bus mastering on for
// all three and turned no ACS bit on. The Root Port and the endpoint below it
// have an ACS capability, the endpoint on the root bus has none.
static void
__BuildFirmwareState(
    _Out_ int* rootPortOut,
    _Out_ int* endpointOut,
    _Out_ int* plainOut)
{
    int rootPort;
    int endpoint;
    int plain;

    rootPort = __AddFunction(-1, 1, 0, 0x5000, 1, 0);
    __SetBridgeBuses(rootPort, 0, 1, 1, 0);
    __AddPcieCapability(
        rootPort,
        0x80,
        PCI_EXPRESS_TYPE_ROOT_PORT,
        0,
        PCI_EXPRESS_LINK_DLL_ACTIVE_REPORTING,
        PCI_EXPRESS_LINK_DLL_ACTIVE | 0x0010U,
        0
    );
    __AddAcsCapability(rootPort, 0);
    endpoint = __AddFunction(rootPort, 0, 0, 0x5001, 0, 0);
    __AddAcsCapability(endpoint, 0);
    plain = __AddFunction(-1, 2, 0, 0x5002, 0, 0);

    __WriteLe16(&g_hw[rootPort].Config[PCI_COMMAND_OFFSET], PCI_COMMAND_BUSMASTER | PCI_COMMAND_MMIO);
    __WriteLe16(&g_hw[endpoint].Config[PCI_COMMAND_OFFSET], PCI_COMMAND_BUSMASTER | PCI_COMMAND_MMIO);
    __WriteLe16(&g_hw[plain].Config[PCI_COMMAND_OFFSET], PCI_COMMAND_BUSMASTER);

    *rootPortOut = rootPort;
    *endpointOut = endpoint;
    *plainOut = plain;
}

// On a host whose root reports ACPI_PCI_DMA_TRANSLATED, the scan turns ACS on
// for every function and bridge that has the capability, and clears bus
// mastering on every function that is not a bridge. A host with direct DMA
// keeps what firmware left.
// A function whose BARs still need an address is not attached during the
// scan on a host whose windows are assignable. Its attachment is marked to
// be retried after PciAssignHostBars, as RP1 needs on a BCM2712 host. On a
// host with fixed windows nothing would place the BARs, so it is attached
// right away.
static void
__TestAttachAfterPlacement(void)
{
    PciDevice_t* device;

    __ResetModel(0, 16);
    (void)__AddFunction(-1, 0, 0, 0x3000, 0, 0);
    g_useHandler = 1;
    g_barNeedsAddress = 1;
    g_attachCalls = 0;
    g_host.Resources.Policy = PciHostWindowsAssignable;
    PciCheckBus(&g_root, 0);
    CHECK(g_pciDevices.count == 1 && g_attachCalls == 0);
    device = g_pciDevices.head->value;
    CHECK(device->AttachmentStatus == OS_EBUSY && device->Attachment == NULL);

    __ResetModel(0, 16);
    (void)__AddFunction(-1, 0, 0, 0x3000, 0, 0);
    g_host.Resources.Policy = PciHostWindowsFixed;
    PciCheckBus(&g_root, 0);
    CHECK(g_pciDevices.count == 1 && g_attachCalls == 1);
    device = g_pciDevices.head->value;
    CHECK(device->AttachmentStatus == OS_EOK);

    // A complete ACPI host may still move a BAR that looks fine, so every handled
    // function waits there.
    for (g_barNeedsAddress = 0; g_barNeedsAddress < 2; g_barNeedsAddress++) {
        __ResetModel(0, 16);
        (void)__AddFunction(-1, 0, 0, 0x3000, 0, 0);
        g_host.Resources.Policy = PciHostWindowsKeepAndFill;
        PciCheckBus(&g_root, 0);
        CHECK(g_pciDevices.count == 1 && g_attachCalls == 1);
        device = g_pciDevices.head->value;
        CHECK(device->AttachmentStatus == OS_EBUSY && device->Attachment == NULL);
    }

    // BARs that need nothing are attached during the scan on the other hosts.
    __ResetModel(0, 16);
    (void)__AddFunction(-1, 0, 0, 0x3000, 0, 0);
    g_barNeedsAddress = 0;
    g_host.Resources.Policy = PciHostWindowsAssignable;
    PciCheckBus(&g_root, 0);
    CHECK(g_attachCalls == 2);

    __FreeDiscoveredDevices();
    g_useHandler = 0;
}

static void
__TestTranslatedHostPreparation(void)
{
    int rootPort;
    int endpoint;
    int plain;

    __ResetModel(0, 4);
    g_host.AcpiRootId = 3;
    g_host.AcpiDmaStatus = OS_EOK;
    g_host.AcpiDma.Flags = ACPI_PCI_DMA_TRANSLATED;
    __BuildFirmwareState(&rootPort, &endpoint, &plain);
    PciCheckBus(&g_root, 0);
    CHECK(g_pciDevices.count == 3);
    CHECK(g_warnings == 0);
    CHECK(__AcsControl(rootPort) == PCI_ACS_ISOLATION_BITS);
    CHECK(__AcsControl(endpoint) == PCI_ACS_ISOLATION_BITS);
    CHECK(__Command(rootPort) == (PCI_COMMAND_BUSMASTER | PCI_COMMAND_MMIO));
    CHECK(__Command(endpoint) == (PCI_COMMAND_MMIO | PCI_COMMAND_INTDISABLE));
    CHECK(__Command(plain) == PCI_COMMAND_INTDISABLE);

    // The same functions on a host with direct DMA.
    __ResetModel(0, 4);
    g_host.AcpiRootId = 3;
    g_host.AcpiDmaStatus = OS_EOK;
    g_host.AcpiDma.Flags = ACPI_PCI_DMA_DIRECT;
    __BuildFirmwareState(&rootPort, &endpoint, &plain);
    PciCheckBus(&g_root, 0);
    CHECK(g_pciDevices.count == 3);
    CHECK(__AcsControl(rootPort) == 0);
    CHECK(__AcsControl(endpoint) == 0);
    CHECK(__Command(rootPort) == (PCI_COMMAND_BUSMASTER | PCI_COMMAND_MMIO));
    CHECK(__Command(endpoint) == (PCI_COMMAND_BUSMASTER | PCI_COMMAND_MMIO | PCI_COMMAND_INTDISABLE));
    CHECK(__Command(plain) == (PCI_COMMAND_BUSMASTER | PCI_COMMAND_INTDISABLE));

    // A root whose answer failed is not translated, even with the flag set.
    __ResetModel(0, 4);
    g_host.AcpiRootId = 3;
    g_host.AcpiDmaStatus = OS_ENOTSUPPORTED;
    g_host.AcpiDma.Flags = ACPI_PCI_DMA_TRANSLATED;
    __BuildFirmwareState(&rootPort, &endpoint, &plain);
    PciCheckBus(&g_root, 0);
    CHECK(__AcsControl(rootPort) == 0);
    CHECK(__Command(plain) == (PCI_COMMAND_BUSMASTER | PCI_COMMAND_INTDISABLE));

    // A host without an ACPI root is never translated.
    __ResetModel(0, 4);
    g_host.AcpiDmaStatus = OS_EOK;
    g_host.AcpiDma.Flags = ACPI_PCI_DMA_TRANSLATED;
    __BuildFirmwareState(&rootPort, &endpoint, &plain);
    PciCheckBus(&g_root, 0);
    CHECK(__AcsControl(rootPort) == 0);
    CHECK(__Command(plain) == (PCI_COMMAND_BUSMASTER | PCI_COMMAND_INTDISABLE));
    __FreeDiscoveredDevices();
}

// AML runs whenever the scan does not hold the critical section. It must see
// finished registers only, and none of its own changes may be lost. The scan
// turns ACS on, turns bus mastering and INTx off, handles a function and
// numbers a bridge here.
static void
__TestCriticalSection(void)
{
    int rootPort;
    int endpoint;
    int plain;
    int pending;
    int behind;

    __ResetModel(0, 16);
    g_host.AcpiRootId = 3;
    g_host.AcpiDmaStatus = OS_EOK;
    g_host.AcpiDma.Flags = ACPI_PCI_DMA_TRANSLATED;
    __BuildFirmwareState(&rootPort, &endpoint, &plain);
    pending = __AddFunction(-1, 9, 0, 0x4000, 1, 0);
    behind = __AddFunction(pending, 0, 0, 0x4001, 0, 0);
    __WriteLe16(&g_hw[behind].Config[PCI_COMMAND_OFFSET], PCI_COMMAND_BUSMASTER);
    g_useHandler = 1;

    __AmlStart();
    PciCheckBus(&g_root, 0);
    PciNumberPendingBridges(&g_host);
    __AmlStop();
    CHECK(g_pciDevices.count == 5);
    CHECK(__AcsControl(rootPort) == PCI_ACS_ISOLATION_BITS && __AcsControl(endpoint) == PCI_ACS_ISOLATION_BITS);
    CHECK(__Command(endpoint) == (PCI_COMMAND_MMIO | PCI_COMMAND_INTDISABLE));
    CHECK(__Command(behind) == PCI_COMMAND_INTDISABLE);
    g_useHandler = 0;
    __FreeDiscoveredDevices();
}

// A register that can't be read ends its group early. The critical section must
// be free afterwards, or AML and every driver would wait for ever.
static void
__TestUnreadableRegisters(void)
{
    PciDevice_t* device;
    int          dead;
    int          behind;

    // The command register of a function on a translated host.
    __ResetModel(0, 16);
    g_host.AcpiRootId = 3;
    g_host.AcpiDmaStatus = OS_EOK;
    g_host.AcpiDma.Flags = ACPI_PCI_DMA_TRANSLATED;
    dead = __AddFunction(-1, 0, 0, 0x5000, 0, 0);
    g_hw[dead].DeadCommandReads = 1;
    (void)__AddFunction(-1, 1, 0, 0x5001, 0, 0);
    g_warningSubstring = "command register of 0:0:0.0 could not be read";
    __AmlStart();
    PciCheckBus(&g_root, 0);
    __AmlStop();
    CHECK(g_warnings == 1 && g_warningSubstringMatches == 1);
    CHECK(g_pciDevices.count == 2);

    // The bus numbers of a bridge that gets new ones. The header and the scan
    // of the secondary bus read them, and the third read is the one before the
    // write.
    __ResetModel(0, 16);
    dead = __AddFunction(-1, 0, 0, 0x5002, 1, 0);
    g_hw[dead].DeadBusNumbersAfter = 2;
    behind = __AddFunction(dead, 0, 0, 0x5003, 0, 0);
    g_warningSubstring = "__PciWriteBusNumbers: bus numbers of 0:0:0.0 could not be read";
    __AmlStart();
    PciCheckBus(&g_root, 0);
    PciNumberPendingBridges(&g_host);
    __AmlStop();
    CHECK(g_busNumberReads == 3);
    CHECK(g_warnings == 1 && g_warningSubstringMatches == 1);
    CHECK(__ReadLe32(&g_hw[dead].Config[PCI_BRIDGE_BUS_NUMBERS_OFFSET]) == 0);
    CHECK(g_hw[behind].Used && g_pciDevices.count == 1);
    device = g_pciDevices.head->value;
    CHECK(device->BusNumbers == PciBridgeBusesUnavailable);
    __FreeDiscoveredDevices();
}

// The scan turns an expansion ROM off that firmware left on, on an ACPI host. The
// address stays, and nothing is written to any other ROM register.
static void
__TestExpansionRom(void)
{
    static const struct {
        uint8_t  HeaderType;
        uint32_t Rom;
        uint32_t BridgeRom;
        int      IsWritten;
    } cases[] = {
        { PCI_HEADER_TYPE_NORMAL, 0xC0000001, 0x12345601, 1 },
        { PCI_HEADER_TYPE_NORMAL | PCI_HEADER_TYPE_MULTIFUNCTION, 0xC0000001, 0, 1 },
        { PCI_HEADER_TYPE_NORMAL, 0xC0000000, 0x12345601, 0 },
        { PCI_HEADER_TYPE_NORMAL, 0xFFFFFFFF, 0, 0 },
        { PCI_HEADER_TYPE_BRIDGE, 0x12345601, 0xC0000001, 2 },
        { PCI_HEADER_TYPE_BRIDGE, 0x12345601, 0xC0000000, 0 },
        { PCI_HEADER_TYPE_CARDBUS, 0xC0000001, 0xC0000001, 0 },
    };
    int node;

    for (size_t i = 0; i < SIZEOF_ARRAY(cases); i++) {
        for (unsigned int acpi = 0; acpi < 2; acpi++) {
            __ResetModel(0, 16);
            g_host.AcpiRootId = acpi;
            node = __AddFunction(-1, 0, 0, 0x6000, 0, 0);
            g_hw[node].Config[PCI_HEADER_TYPE_OFFSET] = cases[i].HeaderType;
            __WriteLe32(&g_hw[node].Config[PCI_ROM_OFFSET], cases[i].Rom);
            __WriteLe32(&g_hw[node].Config[PCI_BRIDGE_ROM_OFFSET], cases[i].BridgeRom);
            __AmlStart();
            PciCheckBus(&g_root, 0);
            __AmlStop();
            CHECK(g_warnings == 0 && g_pciDevices.count == 1);
            CHECK(g_hw[node].RomWrites == (acpi && cases[i].IsWritten ? 1 : 0));
            CHECK(__ReadLe32(&g_hw[node].Config[PCI_ROM_OFFSET]) ==
                (acpi && cases[i].IsWritten == 1 ? cases[i].Rom & ~1U : cases[i].Rom));
            CHECK(__ReadLe32(&g_hw[node].Config[PCI_BRIDGE_ROM_OFFSET]) ==
                (acpi && cases[i].IsWritten == 2 ? cases[i].BridgeRom & ~1U : cases[i].BridgeRom));
        }
    }

    // A ROM that stays on has one warning.
    __ResetModel(0, 16);
    g_host.AcpiRootId = 1;
    node = __AddFunction(-1, 0, 0, 0x6000, 0, 0);
    __WriteLe32(&g_hw[node].Config[PCI_ROM_OFFSET], 0xC0000001);
    g_hw[node].StuckRom = 1;
    g_warningSubstring = "expansion ROM of 0:0:0.0 stays on, register 0xc0000001";
    PciCheckBus(&g_root, 0);
    CHECK(g_warnings == 1 && g_warningSubstringMatches == 1 && g_pciDevices.count == 1);
    __FreeDiscoveredDevices();
}

int
main(void)
{
    __TestFindCapability();
    __TestLinkAndSlotScan();
    __TestDownLinkReadsOnes();
    __TestPendingBridgeNumbering();
    __TestScanRecovery();
    __TestTranslatedHostPreparation();
    __TestAttachAfterPlacement();
    __TestCriticalSection();
    __TestUnreadableRegisters();
    __TestExpansionRom();
    __AmlCheckEnd();
    puts("PCI link scan: capabilities, link checks, down links that read as all ones, slot limits, "
         "bridge numbering, scan recovery, "
         "translated host preparation, attach after BAR placement, the critical section, unreadable registers and expansion ROMs passed");
    return 0;
}

void
spinlock_init(
    _In_ spinlock_t* lock)
{
    (void)lock;
}

void
spinlock_acquire(
    _In_ spinlock_t* lock)
{
    (void)lock;
}

void
spinlock_release(
    _In_ spinlock_t* lock)
{
    (void)lock;
}
