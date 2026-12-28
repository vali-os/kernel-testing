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
 * Host tests for PciFindExtendedCapability, PciDeviceGetFunctionGroup with its
 * bridge and ACS rules and its table of Root Ports that isolate without an ACS
 * capability, and PciDeviceEnableAcs. The DMA description and the DMA stop of a
 * function group in bus/pci/device.c are tested here too. Each function of the
 * model has its own 4096-byte configuration space. The PciDevice_t tree is
 * built by hand, the way the bus scan would build it.
 */

#include <bus/pci/host-private.h>
#include <bus/pci/device.h>
#include <bus/pci/dma.h>
#include <bus/pci/function-handlers.h>
#include <bus/pci/interrupts.h>
#include <ddk/utils.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>

#define CHECK(value) do { if (!(value)) { printf("line %d: %s\n", __LINE__, #value); exit(1); } } while (0)

static unsigned int g_warnings;
static char         g_lastWarning[512];
static unsigned int g_debugLines;
static char         g_lastDebug[512];
static unsigned int g_errors;
static char         g_lastError[512];

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format,
    ...)
{
    va_list arguments;

    if (level == OSSYSLOGLEVEL_DEBUG) {
        va_start(arguments, format);
        vsnprintf(g_lastDebug, sizeof(g_lastDebug), format, arguments);
        va_end(arguments);
        g_debugLines++;
        return;
    }
    if (level == OSSYSLOGLEVEL_ERROR) {
        va_start(arguments, format);
        vsnprintf(g_lastError, sizeof(g_lastError), format, arguments);
        va_end(arguments);
        g_errors++;
        return;
    }
    if (level != OSSYSLOGLEVEL_WARNING) {
        return;
    }

    va_start(arguments, format);
    vsnprintf(g_lastWarning, sizeof(g_lastWarning), format, arguments);
    va_end(arguments);
    g_warnings++;
}

#ifndef CONFIG_SOURCE
#define CONFIG_SOURCE "../../services/deviced/bus/pci/config.c"
#endif
#ifndef ISOLATION_SOURCE
#define ISOLATION_SOURCE "../../services/deviced/bus/pci/isolation.c"
#endif

#ifndef PCI_DEVICE_SOURCE
#define PCI_DEVICE_SOURCE "../../services/deviced/bus/pci/device.c"
#endif

#include CONFIG_SOURCE
#include ISOLATION_SOURCE
#include PCI_DEVICE_SOURCE
#include "pci_acpi_node_fake.inc"
#include "../../librt/libds/list.c"

// One thread runs here, so the lists need no lock.
void spinlock_init(spinlock_t* lock) { (void)lock; }
void spinlock_acquire(spinlock_t* lock) { (void)lock; }
void spinlock_release(spinlock_t* lock) { (void)lock; }

// A device with 8 functions, a port above it and a device next to it.
#define MAX_FUNCTIONS 10

// Offsets used by the model. Every function that has a PCI Express capability
// keeps it at 0x40. ACS sits at ACS_OFFSET unless a test moves it.
#define EXPRESS_OFFSET 0x40U
#define ACS_OFFSET     0x140U

// A plain extended capability (Advanced Error Reporting) that the walk has to
// step over before it reaches ACS.
#define OTHER_EXTENDED_ID 0x0001U

// Port type for a bridge without a PCI Express capability.
#define NO_EXPRESS -1

struct __TestFunction {
    int          Used;
    unsigned int Bus;
    unsigned int Slot;
    unsigned int Function;
    int          IgnoreAcsWrites;
    // Reads that cover the device ID register return all ones, while the
    // rest of configuration space still answers.
    int          DeviceIdReadFails;
    // The command register keeps its value when it is written.
    int          IgnoreCommandWrites;
    uint8_t      Config[PCI_EXPRESS_CONFIG_SPACE_SIZE];
};

static struct __TestFunction g_functions[MAX_FUNCTIONS];
static PciNativeHeader_t     g_headers[MAX_FUNCTIONS];
static PciDevice_t           g_devices[MAX_FUNCTIONS];
static unsigned int          g_deviceCount;
static PciHost_t             g_host;
static PciDevice_t           g_root;
static unsigned int          g_configReads;
static unsigned int          g_acsWrites;
static uint16_t              g_lastAcsWrite;
// The command register may only be written while a test stops a group.
static int                   g_commandWritesAllowed;
static unsigned int          g_commandWrites;
static unsigned int          g_pciLocks;
// Configuration space may only be read inside the PCI critical section while
// a test calls the bus operations.
static int                   g_lockRequired;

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

static struct __TestFunction*
__FindFunction(
    _In_ unsigned int bus,
    _In_ unsigned int slot,
    _In_ unsigned int function)
{
    int i;

    for (i = 0; i < MAX_FUNCTIONS; i++) {
        if (g_functions[i].Used &&
            g_functions[i].Bus == bus &&
            g_functions[i].Slot == slot &&
            g_functions[i].Function == function) {
            return &g_functions[i];
        }
    }
    return NULL;
}

static size_t
__ModelRead(
    _In_ PciHost_t*   host,
    _In_ unsigned int bus,
    _In_ unsigned int slot,
    _In_ unsigned int function,
    _In_ size_t       reg,
    _In_ size_t       width)
{
    struct __TestFunction* node;

    (void)host;

    // A list that loops without a bound would read forever.
    CHECK(++g_configReads < 5000);
    CHECK(!g_lockRequired || g_pciLocks == 1);
    CHECK(reg + width <= PCI_EXPRESS_CONFIG_SPACE_SIZE && (reg & (width - 1)) == 0);

    node = __FindFunction(bus, slot, function);
    if (node == NULL ||
        (node->DeviceIdReadFails && reg <= PCI_DEVICE_ID_OFFSET && PCI_DEVICE_ID_OFFSET < reg + width)) {
        return width == 1 ? 0xFFU : width == 2 ? 0xFFFFU : 0xFFFFFFFFU;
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
__ModelWrite(
    _In_ PciHost_t*   host,
    _In_ unsigned int bus,
    _In_ unsigned int slot,
    _In_ unsigned int function,
    _In_ size_t       reg,
    _In_ size_t       value,
    _In_ size_t       width)
{
    struct __TestFunction* node;

    (void)host;

    if (g_commandWritesAllowed) {
        CHECK(width == 2 && reg == PCI_COMMAND_OFFSET && g_pciLocks == 1);
        node = __FindFunction(bus, slot, function);
        CHECK(node != NULL);
        g_commandWrites++;
        if (!node->IgnoreCommandWrites) {
            __WriteLe16(&node->Config[reg], (uint16_t)value);
        }
        return;
    }

    // Everything else only ever writes the ACS control register.
    CHECK(width == 2 && reg == ACS_OFFSET + PCI_ACS_CONTROL_OFFSET);
    node = __FindFunction(bus, slot, function);
    CHECK(node != NULL);

    g_acsWrites++;
    g_lastAcsWrite = (uint16_t)value;
    if (node->IgnoreAcsWrites) {
        return;
    }
    __WriteLe16(&node->Config[reg], (uint16_t)value);
}

static const struct PciHostOperations g_modelOperations = {
    .Read = __ModelRead,
    .Write = __ModelWrite
};

static void
__ResetModel(
    _In_ int isExtended)
{
    memset(g_functions, 0, sizeof(g_functions));
    memset(g_headers, 0, sizeof(g_headers));
    memset(g_devices, 0, sizeof(g_devices));
    memset(&g_host, 0, sizeof(g_host));
    memset(&g_root, 0, sizeof(g_root));
    g_deviceCount = 0;

    g_host.Identification.HostId = 1;
    g_host.Identification.Segment = 0;
    g_host.Identification.BusStart = 0;
    g_host.Identification.BusEnd = 16;
    g_host.IsExtended = isExtended;
    g_host.Operations = &g_modelOperations;
    g_host.RootDevice = &g_root;

    // The host root has no configuration header, as in the scan.
    list_construct(&g_root.Children);
    g_root.Host = &g_host;
    g_root.Bus = 0;
    g_root.IsBridge = 1;
}

static void
__ResetCounters(void)
{
    g_configReads = 0;
    g_acsWrites = 0;
    g_lastAcsWrite = 0;
    g_warnings = 0;
    g_lastWarning[0] = '\0';
    g_debugLines = 0;
    g_lastDebug[0] = '\0';
    g_errors = 0;
    g_lastError[0] = '\0';
    g_commandWrites = 0;
}

static struct __TestFunction*
__ModelOf(
    _In_ PciDevice_t* device)
{
    struct __TestFunction* node;

    node = __FindFunction(device->Bus, device->Slot, device->Function);
    CHECK(node != NULL);
    return node;
}

// Adds a function to the model and a matching PciDevice_t below parent. A
// bridge gets a PCI Express capability with the given port type, or none for
// NO_EXPRESS. Functions that are not bridges get no PCI Express capability.
static PciDevice_t*
__AddFunction(
    _In_ PciDevice_t* parent,
    _In_ unsigned int bus,
    _In_ unsigned int slot,
    _In_ unsigned int function,
    _In_ int          isBridge,
    _In_ int          multifunction,
    _In_ int          portType)
{
    struct __TestFunction* node;
    PciDevice_t*           device;

    CHECK(g_deviceCount < MAX_FUNCTIONS);
    node = &g_functions[g_deviceCount];
    device = &g_devices[g_deviceCount];
    device->Header = &g_headers[g_deviceCount];
    g_deviceCount++;

    node->Used = 1;
    node->Bus = bus;
    node->Slot = slot;
    node->Function = function;
    __WriteLe16(&node->Config[PCI_VENDOR_ID_OFFSET], 0x1234);
    __WriteLe16(&node->Config[PCI_DEVICE_ID_OFFSET], 0x5678);
    node->Config[PCI_HEADER_TYPE_OFFSET] =
        (isBridge ? PCI_HEADER_TYPE_BRIDGE : PCI_HEADER_TYPE_NORMAL) |
        (multifunction ? PCI_HEADER_TYPE_MULTIFUNCTION : 0);

    if (isBridge && portType != NO_EXPRESS) {
        // Capability version 2 in bits 3:0 and the port type in bits 7:4.
        __WriteLe16(&node->Config[PCI_STATUS_OFFSET], PCI_STATUS_CAPABILITIES_LIST);
        node->Config[PCI_CAPABILITY_POINTER_OFFSET] = EXPRESS_OFFSET;
        node->Config[EXPRESS_OFFSET + PCI_CAPABILITY_ID_OFFSET] = PCI_CAPABILITY_ID_EXPRESS;
        node->Config[EXPRESS_OFFSET + PCI_CAPABILITY_NEXT_OFFSET] = 0;
        __WriteLe16(
            &node->Config[EXPRESS_OFFSET + PCI_EXPRESS_CAPABILITIES_OFFSET],
            (uint16_t)(0x2U | ((unsigned int)portType << PCI_EXPRESS_TYPE_SHIFT))
        );
    }

    device->Host = &g_host;
    device->Parent = parent;
    device->IsBridge = isBridge;
    device->Bus = bus;
    device->Slot = slot;
    device->Function = function;
    list_construct(&device->Children);
    ELEMENT_INIT(&device->ChildHeader, 0, device);
    list_append(&parent->Children, &device->ChildHeader);
    return device;
}

static void
__SetExtendedHeader(
    _In_ PciDevice_t* device,
    _In_ uint16_t     offset,
    _In_ uint16_t     id,
    _In_ uint16_t     next)
{
    // Version 1 in bits 19:16. The next pointer is written as given, so tests
    // can store reserved low bits in it.
    __WriteLe32(
        &__ModelOf(device)->Config[offset],
        (uint32_t)id | (1U << 16) | ((uint32_t)next << PCI_EXTENDED_CAPABILITY_NEXT_SHIFT)
    );
}

// Places an ACS capability at offset. Another extended capability at 0x100
// comes first, so every lookup has to follow at least one next pointer.
static void
__SetAcsAt(
    _In_ PciDevice_t* device,
    _In_ uint16_t     offset,
    _In_ uint16_t     capabilities,
    _In_ uint16_t     control)
{
    struct __TestFunction* node = __ModelOf(device);

    __SetExtendedHeader(device, PCI_EXTENDED_CAPABILITY_START, OTHER_EXTENDED_ID, offset);
    __SetExtendedHeader(device, offset, PCI_EXTENDED_CAPABILITY_ID_ACS, 0);

    // A capability placed too close to the end has no room for its registers.
    if (offset > PCI_EXPRESS_CONFIG_SPACE_SIZE - PCI_ACS_REGISTERS_END) {
        return;
    }
    __WriteLe16(&node->Config[offset + PCI_ACS_CAPABILITY_OFFSET], capabilities);
    __WriteLe16(&node->Config[offset + PCI_ACS_CONTROL_OFFSET], control);
}

static void
__SetAcs(
    _In_ PciDevice_t* device,
    _In_ uint16_t     capabilities,
    _In_ uint16_t     control)
{
    __SetAcsAt(device, ACS_OFFSET, capabilities, control);
}

static void
__SetFullAcs(
    _In_ PciDevice_t* device)
{
    __SetAcs(device, PCI_ACS_ISOLATION_BITS, PCI_ACS_ISOLATION_BITS);
}

static uint16_t
__AcsControl(
    _In_ PciDevice_t* device)
{
    return __ReadLe16(&__ModelOf(device)->Config[ACS_OFFSET + PCI_ACS_CONTROL_OFFSET]);
}

static uint16_t
__FindAcs(
    _In_ PciDevice_t* device)
{
    return PciFindExtendedCapability(
        device->Host,
        device->Bus,
        device->Slot,
        device->Function,
        PCI_EXTENDED_CAPABILITY_ID_ACS
    );
}

// Asks for the group of a function and expects exactly the given members, in
// this order, and no warning or error in the log.
static void
__CheckGroup(
    _In_ PciDevice_t*  device,
    _In_ PciDevice_t** members,
    _In_ unsigned int  count)
{
    struct PciFunctionGroup group;

    memset(&group, 0xa5, sizeof(group));
    __ResetCounters();
    CHECK(PciDeviceGetFunctionGroup(device, &group) == OS_EOK);
    CHECK(group.Count == count);
    for (unsigned int i = 0; i < count; i++) {
        CHECK(group.Members[i] == members[i]);
    }
    CHECK(g_warnings == 0 && g_errors == 0);
}

// The same, and no debug line either.
static void
__ExpectGroup(
    _In_ PciDevice_t*  device,
    _In_ PciDevice_t** members,
    _In_ unsigned int  count)
{
    __CheckGroup(device, members, count);
    CHECK(g_debugLines == 0);
}

static void
__ExpectGroupOfOne(
    _In_ PciDevice_t* device)
{
    __ExpectGroup(device, &device, 1);
}

// The same for a function that only passes because a port matched the table of
// Root Ports. The single debug line must contain each of the given texts. A
// NULL text is skipped.
static void
__ExpectGroupByTable(
    _In_ PciDevice_t*  device,
    _In_ PciDevice_t** members,
    _In_ unsigned int  count,
    _In_ const char*   text1,
    _In_ const char*   text2)
{
    __CheckGroup(device, members, count);
    CHECK(g_debugLines == 1);
    CHECK(text1 == NULL || strstr(g_lastDebug, text1) != NULL);
    CHECK(text2 == NULL || strstr(g_lastDebug, text2) != NULL);
}

static void
__ExpectGroupOfOneByTable(
    _In_ PciDevice_t* device,
    _In_ const char*  text1,
    _In_ const char*  text2)
{
    __ExpectGroupByTable(device, &device, 1, text1, text2);
}

// Asks for the group of a function and expects a refusal with exactly one
// warning that contains each of the given texts. A NULL text is skipped.
static void
__ExpectGroupRefused(
    _In_ PciDevice_t* device,
    _In_ const char*  text1,
    _In_ const char*  text2)
{
    struct PciFunctionGroup group;

    __ResetCounters();
    CHECK(PciDeviceGetFunctionGroup(device, &group) == OS_ENOTSUPPORTED);
    CHECK(g_warnings == 1);
    CHECK(strstr(g_lastWarning, "PciDeviceGetFunctionGroup: ") == g_lastWarning);
    CHECK(text1 == NULL || strstr(g_lastWarning, text1) != NULL);
    CHECK(text2 == NULL || strstr(g_lastWarning, text2) != NULL);
}

static void
__SetIds(
    _In_ PciDevice_t* device,
    _In_ uint16_t     vendorId,
    _In_ uint16_t     deviceId)
{
    __WriteLe16(&__ModelOf(device)->Config[PCI_VENDOR_ID_OFFSET], vendorId);
    __WriteLe16(&__ModelOf(device)->Config[PCI_DEVICE_ID_OFFSET], deviceId);
}

// Adds function 1 without an ACS capability to the device of function 0. pair
// receives both functions. Function 0 shares a group with its sibling when it
// fails the ACS check, and is a group of one when it passes.
static void
__AddSibling(
    _In_  PciDevice_t*  device,
    _Out_ PciDevice_t** pair)
{
    CHECK(device->Function == 0);
    pair[0] = device;
    pair[1] = __AddFunction(device->Parent, device->Bus, device->Slot, 1, 0, 0, 0);
}

// Builds Root Port 00:01.0 without an ACS capability, with the given IDs,
// and a function 01:00.0 below it. Returns the function.
static PciDevice_t*
__BuildRootPortWithIds(
    _In_  uint16_t      vendorId,
    _In_  uint16_t      deviceId,
    _In_  int           endpointMultifunction,
    _Out_ PciDevice_t** rootPortOut)
{
    PciDevice_t* rootPort;

    rootPort = __AddFunction(&g_root, 0, 1, 0, 1, 0, PCI_EXPRESS_TYPE_ROOT_PORT);
    __SetIds(rootPort, vendorId, deviceId);
    *rootPortOut = rootPort;
    return __AddFunction(rootPort, 1, 0, 0, 0, endpointMultifunction, 0);
}

// Builds Root Port 00:01.0 -> Upstream Port 01:00.0 -> Downstream Port
// 02:00.0 -> endpoint 03:00.0, with every port isolated by ACS. Returns the
// endpoint. The ports are returned through the out parameters.
static PciDevice_t*
__BuildSwitchPath(
    _In_  int           endpointMultifunction,
    _In_  int           upstreamMultifunction,
    _Out_ PciDevice_t** rootPortOut,
    _Out_ PciDevice_t** upstreamOut,
    _Out_ PciDevice_t** downstreamOut)
{
    PciDevice_t* rootPort;
    PciDevice_t* upstream;
    PciDevice_t* downstream;

    rootPort = __AddFunction(&g_root, 0, 1, 0, 1, 0, PCI_EXPRESS_TYPE_ROOT_PORT);
    upstream = __AddFunction(rootPort, 1, 0, 0, 1, upstreamMultifunction, PCI_EXPRESS_TYPE_UPSTREAM_PORT);
    downstream = __AddFunction(upstream, 2, 0, 0, 1, 0, PCI_EXPRESS_TYPE_DOWNSTREAM_PORT);
    __SetFullAcs(rootPort);
    __SetFullAcs(upstream);
    __SetFullAcs(downstream);

    *rootPortOut = rootPort;
    *upstreamOut = upstream;
    *downstreamOut = downstream;
    return __AddFunction(downstream, 3, 0, 0, 0, endpointMultifunction, 0);
}

static void
__TestExtendedCapabilityWalk(void)
{
    PciDevice_t* device;
    PciDevice_t  absent;

    // ACS after another extended capability.
    __ResetModel(1);
    device = __AddFunction(&g_root, 0, 2, 0, 0, 0, 0);
    __SetFullAcs(device);
    __ResetCounters();
    CHECK(__FindAcs(device) == ACS_OFFSET);
    CHECK(g_warnings == 0);

    // A function without extended capabilities reads 0 at 0x100.
    __ResetModel(1);
    device = __AddFunction(&g_root, 0, 2, 0, 0, 0, 0);
    __ResetCounters();
    CHECK(__FindAcs(device) == 0);
    CHECK(g_configReads == 1);

    // A function that does not answer reads all ones. The walk must stop at
    // once instead of following the all-ones next pointer.
    __ResetModel(1);
    absent = (PciDevice_t){ .Host = &g_host, .Bus = 0, .Slot = 9, .Function = 0 };
    __ResetCounters();
    CHECK(__FindAcs(&absent) == 0);
    CHECK(g_configReads == 1);

    // A capability that points to itself, and two that point to each other.
    __ResetModel(1);
    device = __AddFunction(&g_root, 0, 2, 0, 0, 0, 0);
    __SetExtendedHeader(device, PCI_EXTENDED_CAPABILITY_START, OTHER_EXTENDED_ID, PCI_EXTENDED_CAPABILITY_START);
    __ResetCounters();
    CHECK(__FindAcs(device) == 0);
    CHECK(g_configReads == PCI_EXTENDED_CAPABILITY_LIST_MAX_ENTRIES);

    __SetExtendedHeader(device, PCI_EXTENDED_CAPABILITY_START, OTHER_EXTENDED_ID, 0x180);
    __SetExtendedHeader(device, 0x180, OTHER_EXTENDED_ID, PCI_EXTENDED_CAPABILITY_START);
    __ResetCounters();
    CHECK(__FindAcs(device) == 0);
    CHECK(g_configReads == PCI_EXTENDED_CAPABILITY_LIST_MAX_ENTRIES);

    // A next pointer back into the standard configuration space ends the
    // walk. The bytes at 0x40 look like an ACS header, and must not be found.
    __ResetModel(1);
    device = __AddFunction(&g_root, 0, 2, 0, 0, 0, 0);
    __SetExtendedHeader(device, PCI_EXTENDED_CAPABILITY_START, OTHER_EXTENDED_ID, 0x40);
    __SetExtendedHeader(device, 0x40, PCI_EXTENDED_CAPABILITY_ID_ACS, 0);
    __ResetCounters();
    CHECK(__FindAcs(device) == 0);
    CHECK(g_warnings == 0);

    // The low two bits of a next pointer are reserved. 0x142 leads to 0x140.
    __ResetModel(1);
    device = __AddFunction(&g_root, 0, 2, 0, 0, 0, 0);
    __SetFullAcs(device);
    __SetExtendedHeader(device, PCI_EXTENDED_CAPABILITY_START, OTHER_EXTENDED_ID, ACS_OFFSET | 0x2U);
    __ResetCounters();
    CHECK(__FindAcs(device) == ACS_OFFSET);
    CHECK(g_warnings == 0);

    // The last possible header position still works.
    __ResetModel(1);
    device = __AddFunction(&g_root, 0, 2, 0, 0, 0, 0);
    __SetExtendedHeader(device, PCI_EXTENDED_CAPABILITY_START, OTHER_EXTENDED_ID, 0xFFC);
    __SetExtendedHeader(device, 0xFFC, PCI_EXTENDED_CAPABILITY_ID_ACS, 0);
    __ResetCounters();
    CHECK(__FindAcs(device) == 0xFFC);

    // A host without extended configuration space has no list to walk. No
    // access may be tried, so the configuration layer logs nothing.
    __ResetModel(0);
    device = __AddFunction(&g_root, 0, 2, 0, 0, 0, 0);
    __SetFullAcs(device);
    __ResetCounters();
    CHECK(__FindAcs(device) == 0);
    CHECK(g_configReads == 0);
    CHECK(g_warnings == 0);
}

static void
__TestBridgeRule(void)
{
    PciDevice_t* rootPort;
    PciDevice_t* upstream;
    PciDevice_t* downstream;
    PciDevice_t* bridge;
    PciDevice_t* endpoint;

    // A function on the root bus has no bridge above it.
    __ResetModel(1);
    endpoint = __AddFunction(&g_root, 0, 2, 0, 0, 0, 0);
    __ExpectGroupOfOne(endpoint);

    // Root Port only.
    __ResetModel(1);
    rootPort = __AddFunction(&g_root, 0, 1, 0, 1, 0, PCI_EXPRESS_TYPE_ROOT_PORT);
    __SetFullAcs(rootPort);
    endpoint = __AddFunction(rootPort, 1, 0, 0, 0, 0, 0);
    __ExpectGroupOfOne(endpoint);

    // Root Port, switch Upstream Port and Downstream Port.
    __ResetModel(1);
    endpoint = __BuildSwitchPath(0, 0, &rootPort, &upstream, &downstream);
    __ExpectGroupOfOne(endpoint);

    // PCI Express to PCI or PCI-X bridge below a Root Port. The bridge has
    // every ACS bit on, so only the bridge rule can refuse it.
    __ResetModel(1);
    rootPort = __AddFunction(&g_root, 0, 1, 0, 1, 0, PCI_EXPRESS_TYPE_ROOT_PORT);
    __SetFullAcs(rootPort);
    bridge = __AddFunction(rootPort, 1, 0, 0, 1, 0, PCI_EXPRESS_TYPE_PCI_BRIDGE);
    __SetFullAcs(bridge);
    endpoint = __AddFunction(bridge, 2, 3, 0, 0, 0, 0);
    __ExpectGroupRefused(endpoint, "PCI Express to PCI bridge 0:1:0.0", "2:3.0 refused");

    // PCI or PCI-X to PCI Express bridge.
    __ResetModel(1);
    bridge = __AddFunction(&g_root, 0, 1, 0, 1, 0, PCI_EXPRESS_TYPE_PCI_TO_EXPRESS);
    __SetFullAcs(bridge);
    endpoint = __AddFunction(bridge, 1, 0, 0, 0, 0, 0);
    __ExpectGroupRefused(endpoint, "PCI to PCI Express bridge 0:0:1.0", NULL);

    // A conventional bridge without a PCI Express capability.
    __ResetModel(1);
    bridge = __AddFunction(&g_root, 0, 1, 0, 1, 0, NO_EXPRESS);
    __SetFullAcs(bridge);
    endpoint = __AddFunction(bridge, 1, 0, 0, 0, 0, 0);
    __ExpectGroupRefused(endpoint, "bridge without a PCI Express capability 0:0:1.0", NULL);

    // A conventional bridge high up the path refuses everything below it,
    // even when the ports below are switch ports.
    __ResetModel(1);
    bridge = __AddFunction(&g_root, 0, 1, 0, 1, 0, NO_EXPRESS);
    __SetFullAcs(bridge);
    downstream = __AddFunction(bridge, 1, 0, 0, 1, 0, PCI_EXPRESS_TYPE_DOWNSTREAM_PORT);
    __SetFullAcs(downstream);
    endpoint = __AddFunction(downstream, 2, 0, 0, 0, 0, 0);
    __ExpectGroupRefused(endpoint, "bridge without a PCI Express capability 0:0:1.0", NULL);
}

static void
__TestAcsRule(void)
{
    PciDevice_t* rootPort;
    PciDevice_t* upstream;
    PciDevice_t* downstream;
    PciDevice_t* endpoint;
    PciDevice_t* pair[2];

    // A single-function device on the root bus needs no ACS.
    __ResetModel(1);
    endpoint = __AddFunction(&g_root, 0, 2, 0, 0, 0, 0);
    __ExpectGroupOfOne(endpoint);

    // A multi-function device with every bit on, without ACS, and with RR off.
    __ResetModel(1);
    endpoint = __AddFunction(&g_root, 0, 2, 0, 0, 1, 0);
    __AddSibling(endpoint, pair);
    __SetFullAcs(endpoint);
    __ExpectGroupOfOne(endpoint);

    __ResetModel(1);
    endpoint = __AddFunction(&g_root, 0, 2, 0, 0, 1, 0);
    __AddSibling(endpoint, pair);
    __ExpectGroup(endpoint, pair, 2);

    __ResetModel(1);
    endpoint = __AddFunction(&g_root, 0, 2, 0, 0, 1, 0);
    __AddSibling(endpoint, pair);
    __SetAcs(endpoint, PCI_ACS_ISOLATION_BITS, PCI_ACS_ISOLATION_BITS & ~PCI_ACS_REQUEST_REDIRECT);
    __ExpectGroup(endpoint, pair, 2);

    // Only function 0 has to set the multi-function bit. Function 1 without
    // the bit is still part of a multi-function device and needs ACS.
    __ResetModel(1);
    __AddSibling(__AddFunction(&g_root, 0, 2, 0, 0, 1, 0), pair);
    __ExpectGroup(pair[1], pair, 2);
    __SetFullAcs(pair[1]);
    __ExpectGroupOfOne(pair[1]);

    // A bit that the capability register does not report counts as on. UF is
    // not reported and stays off in the control register.
    __ResetModel(1);
    endpoint = __AddFunction(&g_root, 0, 2, 0, 0, 1, 0);
    __AddSibling(endpoint, pair);
    __SetAcs(
        endpoint,
        PCI_ACS_ISOLATION_BITS & ~PCI_ACS_UPSTREAM_FORWARDING,
        PCI_ACS_ISOLATION_BITS & ~PCI_ACS_UPSTREAM_FORWARDING
    );
    __ExpectGroupOfOne(endpoint);

    // ACS registers that read as all ones count as unreadable.
    __ResetModel(1);
    endpoint = __AddFunction(&g_root, 0, 2, 0, 0, 1, 0);
    __SetAcs(endpoint, 0xFFFF, 0xFFFF);
    __ExpectGroupRefused(endpoint, "ACS registers of function 0:0:2.0 could not be read", NULL);

    // An ACS capability whose registers would run past 4096 bytes. Exactly
    // one warning means no access past the end was tried.
    __ResetModel(1);
    endpoint = __AddFunction(&g_root, 0, 2, 0, 0, 1, 0);
    __SetAcsAt(endpoint, 0xFFC, PCI_ACS_ISOLATION_BITS, PCI_ACS_ISOLATION_BITS);
    __ExpectGroupRefused(endpoint, "ACS capability of function 0:0:2.0 at 0xffc is truncated", NULL);

    // A function whose header type cannot be read.
    __ResetModel(1);
    endpoint = __AddFunction(&g_root, 0, 2, 0, 0, 0, 0);
    __ModelOf(endpoint)->Used = 0;
    __ExpectGroupRefused(endpoint, "header type could not be read", NULL);

    // A Root Port without ACS above a single-function device.
    __ResetModel(1);
    endpoint = __BuildSwitchPath(0, 0, &rootPort, &upstream, &downstream);
    memset(&__ModelOf(rootPort)->Config[PCI_EXTENDED_CAPABILITY_START], 0, 0x100);
    __ExpectGroupRefused(endpoint, "Root Port 0:0:1.0 has no ACS capability", "3:0.0 refused");

    // A Downstream Port with CR off.
    __ResetModel(1);
    endpoint = __BuildSwitchPath(0, 0, &rootPort, &upstream, &downstream);
    __SetAcs(downstream, PCI_ACS_ISOLATION_BITS, PCI_ACS_ISOLATION_BITS & ~PCI_ACS_COMPLETION_REDIRECT);
    __ExpectGroupRefused(endpoint, "Downstream Port 0:2:0.0 has ACS bits off: CR (", NULL);

    // A single-function Upstream Port needs no ACS.
    __ResetModel(1);
    endpoint = __BuildSwitchPath(0, 0, &rootPort, &upstream, &downstream);
    memset(&__ModelOf(upstream)->Config[PCI_EXTENDED_CAPABILITY_START], 0, 0x100);
    __ExpectGroupOfOne(endpoint);

    // An Upstream Port that is part of a multi-function device does.
    __ResetModel(1);
    endpoint = __BuildSwitchPath(0, 1, &rootPort, &upstream, &downstream);
    __ExpectGroupOfOne(endpoint);
    memset(&__ModelOf(upstream)->Config[PCI_EXTENDED_CAPABILITY_START], 0, 0x100);
    __ExpectGroupRefused(endpoint, "Upstream Port 0:1:0.0 has no ACS capability", NULL);

    // So does an Upstream Port at function 1 that does not set the
    // multi-function bit itself.
    __ResetModel(1);
    rootPort = __AddFunction(&g_root, 0, 1, 0, 1, 0, PCI_EXPRESS_TYPE_ROOT_PORT);
    upstream = __AddFunction(rootPort, 1, 0, 1, 1, 0, PCI_EXPRESS_TYPE_UPSTREAM_PORT);
    downstream = __AddFunction(upstream, 2, 0, 0, 1, 0, PCI_EXPRESS_TYPE_DOWNSTREAM_PORT);
    __SetFullAcs(rootPort);
    __SetFullAcs(downstream);
    endpoint = __AddFunction(downstream, 3, 0, 0, 0, 0, 0);
    __ExpectGroupRefused(endpoint, "Upstream Port 0:1:0.1 has no ACS capability", NULL);
    __SetFullAcs(upstream);
    __ExpectGroupOfOne(endpoint);

    // The host root device is not a function and is refused before its
    // missing parent is followed.
    __ResetModel(1);
    __ExpectGroupRefused(&g_root, "is not a function below host 1", NULL);

    // A multi-function device below the switch is checked itself as well.
    __ResetModel(1);
    endpoint = __BuildSwitchPath(1, 0, &rootPort, &upstream, &downstream);
    __AddSibling(endpoint, pair);
    __ExpectGroup(endpoint, pair, 2);
    __SetFullAcs(endpoint);
    __ExpectGroupOfOne(endpoint);
}

// The Qualcomm vendor ID and the Root Ports that g_pciAcsRootPorts lists.
#define QUALCOMM_VENDOR_ID 0x17CBU
#define GLYMUR_ROOT_PORT   0x0120U

static void
__TestKnownRootPorts(void)
{
    static const struct {
        uint16_t    DeviceId;
        const char* Description;
    } listed[] = {
        { 0x0400, "Qualcomm QDF2xxx Root Port" },
        { 0x0401, "Qualcomm QDF2xxx Root Port" },
        { 0x0115, "Qualcomm SA8775P Root Port" },
        { 0x0111, "Qualcomm Hamoa Root Port" },
        { GLYMUR_ROOT_PORT, "Qualcomm Glymur Root Port" }
    };
    PciDevice_t* rootPort;
    PciDevice_t* upstream;
    PciDevice_t* downstream;
    PciDevice_t* endpoint;
    PciDevice_t* pair[2];
    size_t       i;

    // Every listed Root Port without an ACS capability passes a
    // single-function device below it, and says so in one debug line.
    for (i = 0; i < SIZEOF_ARRAY(listed); i++) {
        __ResetModel(1);
        endpoint = __BuildRootPortWithIds(QUALCOMM_VENDOR_ID, listed[i].DeviceId, 0, &rootPort);
        __ExpectGroupOfOneByTable(endpoint, "1:0.0: Root Port 0:0:1.0 is a ", listed[i].Description);
        CHECK(strstr(g_lastDebug, "bits SV RR CR UF count as on") != NULL);
    }

    // A Qualcomm Root Port with a device ID that is not listed.
    __ResetModel(1);
    endpoint = __BuildRootPortWithIds(QUALCOMM_VENDOR_ID, 0x0121, 0, &rootPort);
    __ExpectGroupRefused(endpoint, "Root Port 0:0:1.0 has no ACS capability", "SV RR CR UF");

    // A listed device ID from another vendor.
    __ResetModel(1);
    endpoint = __BuildRootPortWithIds(0x8086, GLYMUR_ROOT_PORT, 0, &rootPort);
    __ExpectGroupRefused(endpoint, "Root Port 0:0:1.0 has no ACS capability", NULL);

    // The table comes before the ACS capability, as in Linux. A listed Root
    // Port passes even when its ACS capability reports bits that are off.
    __ResetModel(1);
    endpoint = __BuildRootPortWithIds(QUALCOMM_VENDOR_ID, GLYMUR_ROOT_PORT, 0, &rootPort);
    __SetAcs(rootPort, PCI_ACS_ISOLATION_BITS, 0);
    __ExpectGroupOfOneByTable(endpoint, "Qualcomm Glymur Root Port", NULL);

    // Listed IDs on a Downstream Port do not count. Only Root Ports match.
    __ResetModel(1);
    rootPort = __AddFunction(&g_root, 0, 1, 0, 1, 0, PCI_EXPRESS_TYPE_ROOT_PORT);
    __SetFullAcs(rootPort);
    downstream = __AddFunction(rootPort, 1, 0, 0, 1, 0, PCI_EXPRESS_TYPE_DOWNSTREAM_PORT);
    __SetIds(downstream, QUALCOMM_VENDOR_ID, GLYMUR_ROOT_PORT);
    endpoint = __AddFunction(downstream, 2, 0, 0, 0, 0, 0);
    __ExpectGroupRefused(endpoint, "Downstream Port 0:1:0.0 has no ACS capability", NULL);

    // Nor do they on a multi-function endpoint, which has no port type.
    __ResetModel(1);
    endpoint = __AddFunction(&g_root, 0, 2, 0, 0, 1, 0);
    __SetIds(endpoint, QUALCOMM_VENDOR_ID, GLYMUR_ROOT_PORT);
    __AddSibling(endpoint, pair);
    __ExpectGroup(endpoint, pair, 2);

    // A multi-function device below a listed Root Port still needs ACS of
    // its own, as the table says nothing about the functions inside it.
    __ResetModel(1);
    endpoint = __BuildRootPortWithIds(QUALCOMM_VENDOR_ID, GLYMUR_ROOT_PORT, 1, &rootPort);
    __AddSibling(endpoint, pair);
    __ExpectGroupByTable(endpoint, pair, 2, "Root Port 0:0:1.0", "Qualcomm Glymur Root Port");
    __SetFullAcs(endpoint);
    __ExpectGroupOfOneByTable(endpoint, "Root Port 0:0:1.0", "Qualcomm Glymur Root Port");

    // A listed Root Port whose device ID reads as 0xFFFF matches no entry.
    __ResetModel(1);
    endpoint = __BuildRootPortWithIds(QUALCOMM_VENDOR_ID, GLYMUR_ROOT_PORT, 0, &rootPort);
    __ModelOf(rootPort)->DeviceIdReadFails = 1;
    __ExpectGroupRefused(endpoint, "Root Port 0:0:1.0 has no ACS capability", NULL);

    // A port whose vendor ID reads as 0xFFFF has no readable capability list,
    // so the bridge rule refuses it before the table is consulted.
    __ResetModel(1);
    endpoint = __BuildRootPortWithIds(PCI_VENDOR_ID_NONE, GLYMUR_ROOT_PORT, 0, &rootPort);
    __ExpectGroupRefused(endpoint, "bridge without a PCI Express capability 0:0:1.0", NULL);

    // A listed Root Port two levels up does not excuse a switch below it. The
    // single-function Upstream Port needs no ACS, the Downstream Port does.
    __ResetModel(1);
    rootPort = __AddFunction(&g_root, 0, 1, 0, 1, 0, PCI_EXPRESS_TYPE_ROOT_PORT);
    __SetIds(rootPort, QUALCOMM_VENDOR_ID, GLYMUR_ROOT_PORT);
    upstream = __AddFunction(rootPort, 1, 0, 0, 1, 0, PCI_EXPRESS_TYPE_UPSTREAM_PORT);
    downstream = __AddFunction(upstream, 2, 0, 0, 1, 0, PCI_EXPRESS_TYPE_DOWNSTREAM_PORT);
    endpoint = __AddFunction(downstream, 3, 0, 0, 0, 0, 0);
    __ExpectGroupRefused(endpoint, "Downstream Port 0:2:0.0 has no ACS capability", "3:0.0 refused");
    __SetFullAcs(downstream);
    __ExpectGroupOfOneByTable(endpoint, "0:3:0.0: Root Port 0:0:1.0", "Qualcomm Glymur Root Port");
}

static void
__TestHostWithoutExtendedSpace(void)
{
    PciDevice_t* rootPort;
    PciDevice_t* endpoint;

    // Only a single-function device on the root bus passes.
    __ResetModel(0);
    endpoint = __AddFunction(&g_root, 0, 2, 0, 0, 0, 0);
    __ExpectGroupOfOne(endpoint);

    __ResetModel(0);
    endpoint = __AddFunction(&g_root, 0, 2, 0, 0, 1, 0);
    __SetFullAcs(endpoint);
    __ExpectGroupRefused(endpoint, "has no extended configuration space", NULL);

    // Function 1 counts as multi-function without the header bit.
    __ResetModel(0);
    endpoint = __AddFunction(&g_root, 0, 2, 1, 0, 0, 0);
    __ExpectGroupRefused(endpoint, "0:2.1 refused, host 1 has no extended configuration space", NULL);

    __ResetModel(0);
    rootPort = __AddFunction(&g_root, 0, 1, 0, 1, 0, PCI_EXPRESS_TYPE_ROOT_PORT);
    __SetFullAcs(rootPort);
    endpoint = __AddFunction(rootPort, 1, 0, 0, 0, 0, 0);
    __ExpectGroupRefused(endpoint, "0:1:0.0 refused, host 1 has no extended configuration space", NULL);

    // The bridge rule still comes first.
    __ResetModel(0);
    rootPort = __AddFunction(&g_root, 0, 1, 0, 1, 0, PCI_EXPRESS_TYPE_PCI_BRIDGE);
    endpoint = __AddFunction(rootPort, 1, 0, 0, 0, 0, 0);
    __ExpectGroupRefused(endpoint, "PCI Express to PCI bridge", NULL);
}

static void
__TestEnableAcs(void)
{
    PciDevice_t* device;
    PciDevice_t* pair[2];
    uint16_t     reported;

    // No ACS capability: nothing to do.
    __ResetModel(1);
    device = __AddFunction(&g_root, 0, 2, 0, 0, 0, 0);
    __ResetCounters();
    CHECK(PciDeviceEnableAcs(device) == OS_EOK);
    CHECK(g_acsWrites == 0);
    CHECK(g_warnings == 0);

    // Only SV and RR are reported, plus Egress Control (bit 5) that must not
    // be turned on. Bit 6 is already on in the control register and stays on.
    __ResetModel(1);
    device = __AddFunction(&g_root, 0, 2, 0, 0, 0, 0);
    reported = PCI_ACS_SOURCE_VALIDATION | PCI_ACS_REQUEST_REDIRECT | 0x0020U;
    __SetAcs(device, reported, 0x0040U);
    __ResetCounters();
    CHECK(PciDeviceEnableAcs(device) == OS_EOK);
    CHECK(g_acsWrites == 1);
    CHECK(g_lastAcsWrite == (0x0040U | PCI_ACS_SOURCE_VALIDATION | PCI_ACS_REQUEST_REDIRECT));
    CHECK(__AcsControl(device) == (0x0040U | PCI_ACS_SOURCE_VALIDATION | PCI_ACS_REQUEST_REDIRECT));
    CHECK(g_warnings == 0);

    // The function now passes the check that needed those bits, and does not
    // share a group with its sibling.
    __ModelOf(device)->Config[PCI_HEADER_TYPE_OFFSET] |= PCI_HEADER_TYPE_MULTIFUNCTION;
    __AddSibling(device, pair);
    __ExpectGroupOfOne(device);

    // Every reported bit is already on: the register is not written.
    __ResetCounters();
    CHECK(PciDeviceEnableAcs(device) == OS_EOK);
    CHECK(g_acsWrites == 0);

    // A function that drops the write is detected by the read back.
    __ResetModel(1);
    device = __AddFunction(&g_root, 0, 2, 0, 0, 0, 0);
    __SetAcs(device, PCI_ACS_ISOLATION_BITS, 0);
    __ModelOf(device)->IgnoreAcsWrites = 1;
    __ResetCounters();
    CHECK(PciDeviceEnableAcs(device) == OS_EDEVFAULT);
    CHECK(g_acsWrites == 1);
    CHECK(g_warnings == 1);
    CHECK(strstr(g_lastWarning, "did not keep ACS bits SV RR CR UF on") != NULL);

    // Unreadable ACS registers.
    __ResetModel(1);
    device = __AddFunction(&g_root, 0, 2, 0, 0, 0, 0);
    __SetAcs(device, 0xFFFF, 0xFFFF);
    __ResetCounters();
    CHECK(PciDeviceEnableAcs(device) == OS_EDEVFAULT);
    CHECK(g_acsWrites == 0);
    CHECK(g_warnings == 1);

    // A truncated ACS capability. Exactly one warning means no access past
    // the end was tried.
    __ResetModel(1);
    device = __AddFunction(&g_root, 0, 2, 0, 0, 0, 0);
    __SetAcsAt(device, 0xFFC, PCI_ACS_ISOLATION_BITS, 0);
    __ResetCounters();
    CHECK(PciDeviceEnableAcs(device) == OS_EDEVFAULT);
    CHECK(g_acsWrites == 0);
    CHECK(g_warnings == 1);
    CHECK(strstr(g_lastWarning, "is truncated") != NULL);

    // A host without extended configuration space cannot reach ACS.
    __ResetModel(0);
    device = __AddFunction(&g_root, 0, 2, 0, 0, 0, 0);
    __SetAcs(device, PCI_ACS_ISOLATION_BITS, 0);
    __ResetCounters();
    CHECK(PciDeviceEnableAcs(device) == OS_EOK);
    CHECK(g_configReads == 0);
    CHECK(g_acsWrites == 0);
    CHECK(g_warnings == 0);
}

/*
 * Function groups (PciDeviceGetFunctionGroup), and what the PCI bus makes of
 * them: the DMA description of a member and the DMA stop of the group. The
 * three functions are those of the ICH9 at 00:1f in QEMU q35.
 */

#define ICH9_SLOT 31U

// The interrupt and resource code of device.c calls these. No test here gets
// that far. Its tests are in device_provider_test.c.
int PciIsMsiAvailable(void) { abort(); }
int PciFunctionHasUnplacedBar(const struct PciBar bars[PCI_BAR_COUNT], int io)
{ (void)bars; (void)io; abort(); }
oserr_t PciMsiControl(const struct PciConfigOperations* access, struct PciMsiState* state,
    const struct PciInterruptRequest* request)
{ (void)access; (void)state; (void)request; abort(); }
oserr_t PciMsixDeviceProbe(struct PciDevice* device) { (void)device; abort(); }
oserr_t PciMsixDeviceControl(struct PciDevice* device, const struct PciInterruptRequest* request)
{ (void)device; (void)request; abort(); }
uuid_t PciMsixGetAllocation(const struct PciMsixState* state) { (void)state; abort(); }
void PciMsixUpdateCommand(struct PciMsixState* state, uint16_t command)
{ (void)state; (void)command; abort(); }
oserr_t PciInterruptProbe(const struct PciConfigOperations* access, struct PciInterruptCapabilities* capabilities)
{ (void)access; (void)capabilities; abort(); }
int PciInterruptRequestIsValid(const struct PciInterruptRequest* request) { (void)request; abort(); }

oserr_t
PciHostGetDmaDescription(
    _In_  PciHost_t*                host,
    _Out_ struct PciDmaDescription* description)
{
    CHECK(g_pciLocks == 1);
    memset(description, 0, sizeof(*description));
    description->CachePolicy = DmDmaCacheCoherent;
    if (PciHostIsTranslated(host)) {
        description->RouteKind = DmDmaRouteKindTranslated;
        description->AddressLimit = 0xFFFFFFFFFFULL;
    } else {
        description->RouteKind = DmDmaRouteKindDirect;
        description->Map.Count = 1;
        description->Map.Ranges[0].Length = 0x1000;
    }
    return OS_EOK;
}

void
PciCriticalSectionEnter(void)
{
    CHECK(g_pciLocks == 0);
    g_pciLocks++;
}

void
PciCriticalSectionLeave(void)
{
    CHECK(g_pciLocks == 1);
    g_pciLocks--;
}

// Makes the host one whose DMA passes an IOMMU (PciHostIsTranslated).
static void
__TranslateHost(void)
{
    g_host.AcpiRootId = 1;
    g_host.AcpiDmaStatus = OS_EOK;
    g_host.AcpiDma.Flags = ACPI_PCI_DMA_TRANSLATED;
}

// Builds a translated host with the functions 00:1f.0, 00:1f.2 and 00:1f.3,
// none with an ACS capability. Only function 0 sets the multi-function bit.
// They are added out of order, so the order of a group cannot come from the
// child list. functions[i] is the i-th of them by function number, and gets the
// registry ID 40 + i.
static void
__BuildIch9(
    _Out_ PciDevice_t** functions)
{
    __ResetModel(1);
    __TranslateHost();
    functions[2] = __AddFunction(&g_root, 0, ICH9_SLOT, 3, 0, 0, 0);
    functions[0] = __AddFunction(&g_root, 0, ICH9_SLOT, 0, 0, 1, 0);
    functions[1] = __AddFunction(&g_root, 0, ICH9_SLOT, 2, 0, 0, 0);
    for (unsigned int i = 0; i < 3; i++) {
        functions[i]->DeviceId = 40 + i;
    }
}

static void
__TestFunctionGroup(void)
{
    PciDevice_t* functions[PCI_FUNCTION_GROUP_MAX];
    PciDevice_t* pair[2];
    PciDevice_t* rootPort;
    PciDevice_t* other;
    unsigned int i;

    // Three functions without ACS. Each of them names the same group.
    __BuildIch9(functions);
    for (i = 0; i < 3; i++) {
        __ExpectGroup(functions[i], functions, 3);
    }

    // A capability with a bit off does not separate a function either.
    __SetAcs(functions[2], PCI_ACS_ISOLATION_BITS, PCI_ACS_ISOLATION_BITS & ~PCI_ACS_REQUEST_REDIRECT);
    for (i = 0; i < 3; i++) {
        __ExpectGroup(functions[i], functions, 3);
    }

    // The function in the middle has ACS on. It is alone, and the other two
    // are a group.
    __BuildIch9(functions);
    __SetFullAcs(functions[1]);
    pair[0] = functions[0];
    pair[1] = functions[2];
    __ExpectGroupOfOne(functions[1]);
    __ExpectGroup(functions[0], pair, 2);
    __ExpectGroup(functions[2], pair, 2);

    // Only one function without ACS is left.
    __SetFullAcs(functions[2]);
    for (i = 0; i < 3; i++) {
        __ExpectGroupOfOne(functions[i]);
    }

    // The functions of other devices are no members: one in the next slot, and
    // one with the same device number on another root bus.
    __BuildIch9(functions);
    other = __AddFunction(&g_root, 0, ICH9_SLOT - 1, 1, 0, 0, 0);
    __ExpectGroupOfOne(other);
    other = __AddFunction(&g_root, 5, ICH9_SLOT, 1, 0, 0, 0);
    __ExpectGroupOfOne(other);
    __ExpectGroup(functions[1], functions, 3);

    // All 8 functions of a device.
    __ResetModel(1);
    for (i = PCI_FUNCTION_GROUP_MAX; i-- > 0;) {
        functions[i] = __AddFunction(&g_root, 0, 4, i, 0, i == 0, 0);
    }
    __ExpectGroup(functions[0], functions, PCI_FUNCTION_GROUP_MAX);
    __ExpectGroup(functions[7], functions, PCI_FUNCTION_GROUP_MAX);

    // A single-function device needs no ACS, and no group. This holds for a
    // port as well.
    __ResetModel(1);
    __ExpectGroupOfOne(__AddFunction(&g_root, 0, 2, 0, 0, 0, 0));
    rootPort = __AddFunction(&g_root, 0, 1, 0, 1, 0, PCI_EXPRESS_TYPE_ROOT_PORT);
    __ExpectGroupOfOne(rootPort);

    // Two functions below a Root Port. The port has no ACS, so both are
    // refused, and the warning names the port and not the function.
    pair[0] = __AddFunction(rootPort, 1, 0, 0, 0, 1, 0);
    pair[1] = __AddFunction(rootPort, 1, 0, 1, 0, 0, 0);
    __ExpectGroupRefused(pair[0], "1:0.0 refused, Root Port 0:0:1.0 has no ACS capability", NULL);
    __ExpectGroupRefused(pair[1], "1:0.1 refused, Root Port 0:0:1.0 has no ACS capability", NULL);
    __SetFullAcs(rootPort);
    __ExpectGroup(pair[0], pair, 2);
    __ExpectGroup(pair[1], pair, 2);

    // Below a bridge that may replace their requester IDs.
    __ResetModel(1);
    rootPort = __AddFunction(&g_root, 0, 1, 0, 1, 0, NO_EXPRESS);
    __SetFullAcs(rootPort);
    pair[0] = __AddFunction(rootPort, 1, 0, 0, 0, 1, 0);
    __ExpectGroupRefused(pair[0], "bridge without a PCI Express capability 0:0:1.0", "may replace");

    // The host root device.
    __ExpectGroupRefused(&g_root, "is not a function below host 1", NULL);

    // Without extended configuration space ACS cannot be read.
    __BuildIch9(functions);
    g_host.IsExtended = 0;
    other = __AddFunction(&g_root, 0, 2, 0, 0, 0, 0);
    for (i = 0; i < 3; i++) {
        __ExpectGroupRefused(functions[i], "has no extended configuration space", NULL);
    }
    __ExpectGroupOfOne(other);
}

// A PCI to PCI bridge among the functions that ACS does not separate. The
// others could reach the devices below it, so nobody gets a group.
static void
__TestFunctionGroupWithBridge(void)
{
    PciDevice_t* functions[3];

    __ResetModel(1);
    functions[0] = __AddFunction(&g_root, 0, 28, 0, 0, 1, 0);
    functions[1] = __AddFunction(&g_root, 0, 28, 1, 0, 0, 0);
    functions[2] = __AddFunction(&g_root, 0, 28, 2, 1, 0, PCI_EXPRESS_TYPE_ROOT_PORT);
    __ExpectGroupRefused(functions[0], "0:28.0 refused", "bridge 0:0:28.2");
    __ExpectGroupRefused(functions[1], "0:28.1 refused", "bridge 0:0:28.2");
    __ExpectGroupRefused(functions[2], "0:28.2 refused", "bridge 0:0:28.2");

    // A bridge with ACS on is separate. The other two are a group.
    __SetFullAcs(functions[2]);
    __ExpectGroupOfOne(functions[2]);
    __ExpectGroup(functions[0], functions, 2);
    __ExpectGroup(functions[1], functions, 2);

    // So is a Root Port of the table, without an ACS capability.
    memset(&__ModelOf(functions[2])->Config[PCI_EXTENDED_CAPABILITY_START], 0, 0x100);
    __SetIds(functions[2], QUALCOMM_VENDOR_ID, GLYMUR_ROOT_PORT);
    __ResetCounters();
    {
        struct PciFunctionGroup group;

        CHECK(PciDeviceGetFunctionGroup(functions[0], &group) == OS_EOK);
        CHECK(group.Count == 2 && group.Members[0] == functions[0] && group.Members[1] == functions[1]);
        CHECK(g_warnings == 0);
    }
}

// Nobody can tell whether a function that cannot be read belongs to the group,
// so the whole group is refused.
static void
__TestFunctionGroupUnreadable(void)
{
    PciDevice_t* functions[3];

    __BuildIch9(functions);
    __ModelOf(functions[2])->Used = 0;
    __ExpectGroupRefused(functions[0], "0:31.0 refused, header type of function 0:0:31.3 could not be read", NULL);
    __ExpectGroupRefused(functions[1], "0:31.2 refused, header type of function 0:0:31.3 could not be read", NULL);
    __ExpectGroupRefused(functions[2], "0:31.3 refused, its header type could not be read", NULL);

    __BuildIch9(functions);
    __SetAcs(functions[2], 0xFFFF, 0xFFFF);
    __ExpectGroupRefused(functions[0], "0:31.0 refused, ACS registers of function 0:0:31.3 could not be read", NULL);
    __ExpectGroupRefused(functions[2], "0:31.3 refused, ACS registers of function 0:0:31.3 could not be read", NULL);

    __BuildIch9(functions);
    __SetAcsAt(functions[2], 0xFFC, PCI_ACS_ISOLATION_BITS, PCI_ACS_ISOLATION_BITS);
    __ExpectGroupRefused(functions[0], "0:31.0 refused, ACS capability of function 0:0:31.3 at 0xffc is truncated",
        NULL);
}

// Asks for the DMA description of a function as the device manager does: with
// no lock held before and none left held after.
static oserr_t
__Describe(
    _In_  PciDevice_t*        device,
    _Out_ DmDmaDescription_t* description)
{
    oserr_t status;

    __ResetCounters();
    g_lockRequired = 1;
    status = g_pciDeviceBusOperations.DescribeDma(device, description);
    g_lockRequired = 0;
    CHECK(g_pciLocks == 0);
    return status;
}

// Every member names the registry ID of the lowest function as its host, and
// lists the others by requester ID.
static void
__TestDescribeFunctionGroup(void)
{
    static const uint32_t requesters[3] = { 0x00F8, 0x00FA, 0x00FB };
    PciDevice_t*          functions[3];
    PciDevice_t*          single;
    DmDmaDescription_t    route;
    DmDmaDescription_t    before;
    unsigned int          i;
    unsigned int          j;
    unsigned int          next;

    __BuildIch9(functions);
    for (i = 0; i < 3; i++) {
        CHECK(__Describe(functions[i], &route) == OS_EOK);
        CHECK(g_warnings == 0 && g_errors == 0);
        CHECK(route.RouteKind == DmDmaRouteKindTranslated && route.RequesterKind == DmDmaRequesterPci);
        CHECK(route.HostId == 40 && route.RequesterId == requesters[i]);
        CHECK(route.RootBus == 0 && route.PathLength == 1 && route.Path[0] == requesters[i]);
        CHECK(route.OtherMemberCount == 2);
        for (j = 0, next = 0; j < 3; j++) {
            if (j != i) {
                CHECK(route.OtherMembers[next].DeviceId == 40 + j);
                CHECK(route.OtherMembers[next].RequesterId == requesters[j]);
                next++;
            }
        }
        for (; next < DM_DMA_MAX_OTHER_MEMBERS; next++) {
            CHECK(route.OtherMembers[next].DeviceId == 0 && route.OtherMembers[next].RequesterId == 0);
        }
    }

    // A member without a registry ID holds up the whole group.
    memset(&route, 0xa5, sizeof(route));
    before = route;
    functions[2]->DeviceId = UUID_INVALID;
    for (i = 0; i < 3; i++) {
        CHECK(__Describe(functions[i], &route) == OS_EBUSY);
        CHECK(!memcmp(&route, &before, sizeof(route)));
    }
    // It holds up no other device.
    single = __AddFunction(&g_root, 0, 2, 0, 0, 0, 0);
    single->DeviceId = 50;
    CHECK(__Describe(single, &route) == OS_EOK);
    CHECK(route.HostId == 50 && route.OtherMemberCount == 0);
    functions[2]->DeviceId = 42;

    // A refused group gives no description.
    __ModelOf(functions[2])->Used = 0;
    CHECK(__Describe(functions[0], &route) == OS_ENOTSUPPORTED);
    CHECK(g_warnings == 1);

    // On a direct host every function stands for itself, and nothing is read.
    __BuildIch9(functions);
    g_host.AcpiDma.Flags = ACPI_PCI_DMA_DIRECT;
    for (i = 0; i < 3; i++) {
        CHECK(__Describe(functions[i], &route) == OS_EOK);
        CHECK(route.RouteKind == DmDmaRouteKindDirect && route.HostId == 40 + i);
        CHECK(route.OtherMemberCount == 0 && route.RequesterId == 0 && g_configReads == 0);
    }
}

#define RUNNING_COMMAND (PCI_COMMAND_BUSMASTER | PCI_COMMAND_MMIO | PCI_COMMAND_PORTIO)
#define STOPPED_COMMAND (PCI_COMMAND_MMIO | PCI_COMMAND_PORTIO)

static uint16_t
__Command(
    _In_ PciDevice_t* device)
{
    return __ReadLe16(&__ModelOf(device)->Config[PCI_COMMAND_OFFSET]);
}

static void
__StartFunctions(
    _In_ PciDevice_t** functions,
    _In_ unsigned int  count)
{
    for (unsigned int i = 0; i < count; i++) {
        __WriteLe16(&__ModelOf(functions[i])->Config[PCI_COMMAND_OFFSET], RUNNING_COMMAND);
    }
}

// Stops the DMA of the group whose host is device, as DMA recovery does.
static oserr_t
__Stop(
    _In_ PciDevice_t* device)
{
    oserr_t status;

    __ResetCounters();
    g_lockRequired = 1;
    g_commandWritesAllowed = 1;
    status = g_pciDeviceBusOperations.StopDma(device);
    g_commandWritesAllowed = 0;
    g_lockRequired = 0;
    CHECK(g_pciLocks == 0);
    return status;
}

static void
__TestStopFunctionGroup(void)
{
    static const struct PciFunctionHandler handler = { .LockPciSettings = 1 };
    PciDevice_t* functions[3];
    unsigned int i;

    // All members go off, and the other command bits stay.
    __BuildIch9(functions);
    __StartFunctions(functions, 3);
    CHECK(__Stop(functions[0]) == OS_EOK);
    CHECK(g_commandWrites == 3 && g_warnings == 0 && g_errors == 0);
    for (i = 0; i < 3; i++) {
        CHECK(__Command(functions[i]) == STOPPED_COMMAND);
    }

    // Any one member can keep its bit. The stop fails with one error that
    // names the member, and the other members are off.
    for (i = 0; i < 3; i++) {
        char text[64];

        __StartFunctions(functions, 3);
        __ModelOf(functions[i])->IgnoreCommandWrites = 1;
        CHECK(__Stop(functions[0]) == OS_EDEVFAULT);
        snprintf(text, sizeof(text), "bus mastering of 0:0:31.%u is still on", functions[i]->Function);
        CHECK(g_errors == 1 && strstr(g_lastError, text) != NULL);
        for (unsigned int j = 0; j < 3; j++) {
            CHECK(__Command(functions[j]) == (j == i ? RUNNING_COMMAND : STOPPED_COMMAND));
        }
        __ModelOf(functions[i])->IgnoreCommandWrites = 0;
        // The next try finds all of them willing.
        CHECK(__Stop(functions[0]) == OS_EOK && __Command(functions[i]) == STOPPED_COMMAND);
    }

    // A member that deviced serves itself. Nothing is written.
    __StartFunctions(functions, 3);
    functions[2]->Handler = &handler;
    CHECK(__Stop(functions[0]) == OS_ENOTSUPPORTED);
    CHECK(g_commandWrites == 0 && g_warnings == 1);
    CHECK(strstr(g_lastWarning, "0:0:31.3 cannot be stopped") != NULL);
    functions[2]->Handler = NULL;

    // A function that ACS separates is not in the group and keeps running.
    __SetFullAcs(functions[1]);
    CHECK(__Stop(functions[0]) == OS_EOK && g_commandWrites == 2);
    CHECK(__Command(functions[0]) == STOPPED_COMMAND && __Command(functions[2]) == STOPPED_COMMAND);
    CHECK(__Command(functions[1]) == RUNNING_COMMAND);

    // The members are unknown while one of them does not answer. The stop
    // fails and can be tried again, and nothing is written.
    __BuildIch9(functions);
    __StartFunctions(functions, 3);
    __ModelOf(functions[2])->Used = 0;
    CHECK(__Stop(functions[0]) == OS_EDEVFAULT);
    CHECK(g_commandWrites == 0 && g_errors == 1);
    CHECK(strstr(g_lastError, "function group of 0:0:31.0 could not be read") != NULL);

    // On a direct host the function is stopped alone.
    __BuildIch9(functions);
    g_host.AcpiDma.Flags = ACPI_PCI_DMA_DIRECT;
    __StartFunctions(functions, 3);
    CHECK(__Stop(functions[0]) == OS_EOK && g_commandWrites == 1);
    CHECK(__Command(functions[0]) == STOPPED_COMMAND);
    CHECK(__Command(functions[1]) == RUNNING_COMMAND && __Command(functions[2]) == RUNNING_COMMAND);

    // A bridge on its own and the host root refuse the stop.
    __ResetModel(1);
    __TranslateHost();
    functions[0] = __AddFunction(&g_root, 0, 1, 0, 1, 0, PCI_EXPRESS_TYPE_ROOT_PORT);
    CHECK(__Stop(functions[0]) == OS_ENOTSUPPORTED && g_commandWrites == 0);
    CHECK(__Stop(&g_root) == OS_ENOTSUPPORTED && g_commandWrites == 0);
}

int main(void)
{
    __TestExtendedCapabilityWalk();
    __TestBridgeRule();
    __TestAcsRule();
    __TestKnownRootPorts();
    __TestHostWithoutExtendedSpace();
    __TestEnableAcs();
    __TestFunctionGroup();
    __TestFunctionGroupWithBridge();
    __TestFunctionGroupUnreadable();
    __TestDescribeFunctionGroup();
    __TestStopFunctionGroup();
    printf("PCI isolation: extended capabilities, bridge rule, ACS rule, known Root Ports, "
           "ACS enabling and function groups passed\n");
    return 0;
}
