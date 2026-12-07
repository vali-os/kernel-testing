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
 * Host tests for PciFindExtendedCapability, the bridge and ACS rules in
 * PciDeviceCheckIsolation with its table of Root Ports that isolate without
 * an ACS capability, and PciDeviceEnableAcs. Each function of the model
 * has its own 4096-byte configuration space. The PciDevice_t tree is built by
 * hand, the way the bus scan would build it.
 */

#include <bus/pci/host-private.h>
#include <bus/pci/device.h>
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

#include CONFIG_SOURCE
#include ISOLATION_SOURCE

#define MAX_FUNCTIONS 8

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

    // The code under test only ever writes the ACS control register.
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

// Checks one function and expects a refusal with exactly one warning that
// contains each of the given texts. A NULL text is skipped.
static void
__ExpectRefused(
    _In_ PciDevice_t* device,
    _In_ const char*  text1,
    _In_ const char*  text2)
{
    __ResetCounters();
    CHECK(PciDeviceCheckIsolation(device) == OS_ENOTSUPPORTED);
    CHECK(g_warnings == 1);
    CHECK(text1 == NULL || strstr(g_lastWarning, text1) != NULL);
    CHECK(text2 == NULL || strstr(g_lastWarning, text2) != NULL);
}

static void
__ExpectAccepted(
    _In_ PciDevice_t* device)
{
    __ResetCounters();
    CHECK(PciDeviceCheckIsolation(device) == OS_EOK);
    CHECK(g_warnings == 0);
    CHECK(g_debugLines == 0);
}

// Checks one function and expects it to pass because a port matched the
// table of Root Ports. The single debug line must contain each given text.
static void
__ExpectAcceptedByTable(
    _In_ PciDevice_t* device,
    _In_ const char*  text1,
    _In_ const char*  text2)
{
    __ResetCounters();
    CHECK(PciDeviceCheckIsolation(device) == OS_EOK);
    CHECK(g_warnings == 0);
    CHECK(g_debugLines == 1);
    CHECK(text1 == NULL || strstr(g_lastDebug, text1) != NULL);
    CHECK(text2 == NULL || strstr(g_lastDebug, text2) != NULL);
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
    __ExpectAccepted(endpoint);

    // Root Port only.
    __ResetModel(1);
    rootPort = __AddFunction(&g_root, 0, 1, 0, 1, 0, PCI_EXPRESS_TYPE_ROOT_PORT);
    __SetFullAcs(rootPort);
    endpoint = __AddFunction(rootPort, 1, 0, 0, 0, 0, 0);
    __ExpectAccepted(endpoint);

    // Root Port, switch Upstream Port and Downstream Port.
    __ResetModel(1);
    endpoint = __BuildSwitchPath(0, 0, &rootPort, &upstream, &downstream);
    __ExpectAccepted(endpoint);

    // PCI Express to PCI or PCI-X bridge below a Root Port. The bridge has
    // every ACS bit on, so only the bridge rule can refuse it.
    __ResetModel(1);
    rootPort = __AddFunction(&g_root, 0, 1, 0, 1, 0, PCI_EXPRESS_TYPE_ROOT_PORT);
    __SetFullAcs(rootPort);
    bridge = __AddFunction(rootPort, 1, 0, 0, 1, 0, PCI_EXPRESS_TYPE_PCI_BRIDGE);
    __SetFullAcs(bridge);
    endpoint = __AddFunction(bridge, 2, 3, 0, 0, 0, 0);
    __ExpectRefused(endpoint, "PCI Express to PCI bridge 0:1:0.0", "2:3.0 refused");

    // PCI or PCI-X to PCI Express bridge.
    __ResetModel(1);
    bridge = __AddFunction(&g_root, 0, 1, 0, 1, 0, PCI_EXPRESS_TYPE_PCI_TO_EXPRESS);
    __SetFullAcs(bridge);
    endpoint = __AddFunction(bridge, 1, 0, 0, 0, 0, 0);
    __ExpectRefused(endpoint, "PCI to PCI Express bridge 0:0:1.0", NULL);

    // A conventional bridge without a PCI Express capability.
    __ResetModel(1);
    bridge = __AddFunction(&g_root, 0, 1, 0, 1, 0, NO_EXPRESS);
    __SetFullAcs(bridge);
    endpoint = __AddFunction(bridge, 1, 0, 0, 0, 0, 0);
    __ExpectRefused(endpoint, "bridge without a PCI Express capability 0:0:1.0", NULL);

    // A conventional bridge high up the path refuses everything below it,
    // even when the ports below are switch ports.
    __ResetModel(1);
    bridge = __AddFunction(&g_root, 0, 1, 0, 1, 0, NO_EXPRESS);
    __SetFullAcs(bridge);
    downstream = __AddFunction(bridge, 1, 0, 0, 1, 0, PCI_EXPRESS_TYPE_DOWNSTREAM_PORT);
    __SetFullAcs(downstream);
    endpoint = __AddFunction(downstream, 2, 0, 0, 0, 0, 0);
    __ExpectRefused(endpoint, "bridge without a PCI Express capability 0:0:1.0", NULL);
}

static void
__TestAcsRule(void)
{
    PciDevice_t* rootPort;
    PciDevice_t* upstream;
    PciDevice_t* downstream;
    PciDevice_t* endpoint;

    // A single-function device on the root bus needs no ACS.
    __ResetModel(1);
    endpoint = __AddFunction(&g_root, 0, 2, 0, 0, 0, 0);
    __ExpectAccepted(endpoint);

    // A multi-function device with every bit on, without ACS, and with RR off.
    __ResetModel(1);
    endpoint = __AddFunction(&g_root, 0, 2, 0, 0, 1, 0);
    __SetFullAcs(endpoint);
    __ExpectAccepted(endpoint);

    __ResetModel(1);
    endpoint = __AddFunction(&g_root, 0, 2, 0, 0, 1, 0);
    __ExpectRefused(endpoint, "function 0:0:2.0 has no ACS capability", "SV RR CR UF");

    __ResetModel(1);
    endpoint = __AddFunction(&g_root, 0, 2, 0, 0, 1, 0);
    __SetAcs(endpoint, PCI_ACS_ISOLATION_BITS, PCI_ACS_ISOLATION_BITS & ~PCI_ACS_REQUEST_REDIRECT);
    __ExpectRefused(endpoint, "function 0:0:2.0 has ACS bits off: RR (", NULL);

    // Only function 0 has to set the multi-function bit. Function 1 without
    // the bit is still part of a multi-function device and needs ACS.
    __ResetModel(1);
    endpoint = __AddFunction(&g_root, 0, 2, 1, 0, 0, 0);
    __ExpectRefused(endpoint, "function 0:0:2.1 has no ACS capability", NULL);
    __SetFullAcs(endpoint);
    __ExpectAccepted(endpoint);

    // A bit that the capability register does not report counts as on. UF is
    // not reported and stays off in the control register.
    __ResetModel(1);
    endpoint = __AddFunction(&g_root, 0, 2, 0, 0, 1, 0);
    __SetAcs(
        endpoint,
        PCI_ACS_ISOLATION_BITS & ~PCI_ACS_UPSTREAM_FORWARDING,
        PCI_ACS_ISOLATION_BITS & ~PCI_ACS_UPSTREAM_FORWARDING
    );
    __ExpectAccepted(endpoint);

    // ACS registers that read as all ones count as unreadable.
    __ResetModel(1);
    endpoint = __AddFunction(&g_root, 0, 2, 0, 0, 1, 0);
    __SetAcs(endpoint, 0xFFFF, 0xFFFF);
    __ExpectRefused(endpoint, "ACS registers of function 0:0:2.0 could not be read", NULL);

    // An ACS capability whose registers would run past 4096 bytes. Exactly
    // one warning means no access past the end was tried.
    __ResetModel(1);
    endpoint = __AddFunction(&g_root, 0, 2, 0, 0, 1, 0);
    __SetAcsAt(endpoint, 0xFFC, PCI_ACS_ISOLATION_BITS, PCI_ACS_ISOLATION_BITS);
    __ExpectRefused(endpoint, "ACS capability of function 0:0:2.0 at 0xffc is truncated", NULL);

    // A function whose header type cannot be read.
    __ResetModel(1);
    endpoint = __AddFunction(&g_root, 0, 2, 0, 0, 0, 0);
    __ModelOf(endpoint)->Used = 0;
    __ExpectRefused(endpoint, "header type could not be read", NULL);

    // A Root Port without ACS above a single-function device.
    __ResetModel(1);
    endpoint = __BuildSwitchPath(0, 0, &rootPort, &upstream, &downstream);
    memset(&__ModelOf(rootPort)->Config[PCI_EXTENDED_CAPABILITY_START], 0, 0x100);
    __ExpectRefused(endpoint, "Root Port 0:0:1.0 has no ACS capability", "3:0.0 refused");

    // A Downstream Port with CR off.
    __ResetModel(1);
    endpoint = __BuildSwitchPath(0, 0, &rootPort, &upstream, &downstream);
    __SetAcs(downstream, PCI_ACS_ISOLATION_BITS, PCI_ACS_ISOLATION_BITS & ~PCI_ACS_COMPLETION_REDIRECT);
    __ExpectRefused(endpoint, "Downstream Port 0:2:0.0 has ACS bits off: CR (", NULL);

    // A single-function Upstream Port needs no ACS.
    __ResetModel(1);
    endpoint = __BuildSwitchPath(0, 0, &rootPort, &upstream, &downstream);
    memset(&__ModelOf(upstream)->Config[PCI_EXTENDED_CAPABILITY_START], 0, 0x100);
    __ExpectAccepted(endpoint);

    // An Upstream Port that is part of a multi-function device does.
    __ResetModel(1);
    endpoint = __BuildSwitchPath(0, 1, &rootPort, &upstream, &downstream);
    __ExpectAccepted(endpoint);
    memset(&__ModelOf(upstream)->Config[PCI_EXTENDED_CAPABILITY_START], 0, 0x100);
    __ExpectRefused(endpoint, "Upstream Port 0:1:0.0 has no ACS capability", NULL);

    // So does an Upstream Port at function 1 that does not set the
    // multi-function bit itself.
    __ResetModel(1);
    rootPort = __AddFunction(&g_root, 0, 1, 0, 1, 0, PCI_EXPRESS_TYPE_ROOT_PORT);
    upstream = __AddFunction(rootPort, 1, 0, 1, 1, 0, PCI_EXPRESS_TYPE_UPSTREAM_PORT);
    downstream = __AddFunction(upstream, 2, 0, 0, 1, 0, PCI_EXPRESS_TYPE_DOWNSTREAM_PORT);
    __SetFullAcs(rootPort);
    __SetFullAcs(downstream);
    endpoint = __AddFunction(downstream, 3, 0, 0, 0, 0, 0);
    __ExpectRefused(endpoint, "Upstream Port 0:1:0.1 has no ACS capability", NULL);
    __SetFullAcs(upstream);
    __ExpectAccepted(endpoint);

    // The host root device is not a function and is refused before its
    // missing parent is followed.
    __ResetModel(1);
    __ExpectRefused(&g_root, "is not a function below host 1", NULL);

    // A multi-function device below the switch is checked itself as well.
    __ResetModel(1);
    endpoint = __BuildSwitchPath(1, 0, &rootPort, &upstream, &downstream);
    __ExpectRefused(endpoint, "function 0:3:0.0 has no ACS capability", NULL);
    __SetFullAcs(endpoint);
    __ExpectAccepted(endpoint);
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
    size_t       i;

    // Every listed Root Port without an ACS capability passes a
    // single-function device below it, and says so in one debug line.
    for (i = 0; i < SIZEOF_ARRAY(listed); i++) {
        __ResetModel(1);
        endpoint = __BuildRootPortWithIds(QUALCOMM_VENDOR_ID, listed[i].DeviceId, 0, &rootPort);
        __ExpectAcceptedByTable(endpoint, "1:0.0: Root Port 0:0:1.0 is a ", listed[i].Description);
        CHECK(strstr(g_lastDebug, "bits SV RR CR UF count as on") != NULL);
    }

    // A Qualcomm Root Port with a device ID that is not listed.
    __ResetModel(1);
    endpoint = __BuildRootPortWithIds(QUALCOMM_VENDOR_ID, 0x0121, 0, &rootPort);
    __ExpectRefused(endpoint, "Root Port 0:0:1.0 has no ACS capability", "SV RR CR UF");

    // A listed device ID from another vendor.
    __ResetModel(1);
    endpoint = __BuildRootPortWithIds(0x8086, GLYMUR_ROOT_PORT, 0, &rootPort);
    __ExpectRefused(endpoint, "Root Port 0:0:1.0 has no ACS capability", NULL);

    // The table comes before the ACS capability, as in Linux. A listed Root
    // Port passes even when its ACS capability reports bits that are off.
    __ResetModel(1);
    endpoint = __BuildRootPortWithIds(QUALCOMM_VENDOR_ID, GLYMUR_ROOT_PORT, 0, &rootPort);
    __SetAcs(rootPort, PCI_ACS_ISOLATION_BITS, 0);
    __ExpectAcceptedByTable(endpoint, "Qualcomm Glymur Root Port", NULL);

    // Listed IDs on a Downstream Port do not count. Only Root Ports match.
    __ResetModel(1);
    rootPort = __AddFunction(&g_root, 0, 1, 0, 1, 0, PCI_EXPRESS_TYPE_ROOT_PORT);
    __SetFullAcs(rootPort);
    downstream = __AddFunction(rootPort, 1, 0, 0, 1, 0, PCI_EXPRESS_TYPE_DOWNSTREAM_PORT);
    __SetIds(downstream, QUALCOMM_VENDOR_ID, GLYMUR_ROOT_PORT);
    endpoint = __AddFunction(downstream, 2, 0, 0, 0, 0, 0);
    __ExpectRefused(endpoint, "Downstream Port 0:1:0.0 has no ACS capability", NULL);

    // Nor do they on a multi-function endpoint, which has no port type.
    __ResetModel(1);
    endpoint = __AddFunction(&g_root, 0, 2, 0, 0, 1, 0);
    __SetIds(endpoint, QUALCOMM_VENDOR_ID, GLYMUR_ROOT_PORT);
    __ExpectRefused(endpoint, "function 0:0:2.0 has no ACS capability", NULL);

    // A multi-function device below a listed Root Port still needs ACS of
    // its own, as the table says nothing about the functions inside it.
    __ResetModel(1);
    endpoint = __BuildRootPortWithIds(QUALCOMM_VENDOR_ID, GLYMUR_ROOT_PORT, 1, &rootPort);
    __ExpectRefused(endpoint, "function 0:1:0.0 has no ACS capability", NULL);
    __SetFullAcs(endpoint);
    __ExpectAcceptedByTable(endpoint, "Root Port 0:0:1.0", "Qualcomm Glymur Root Port");

    // A listed Root Port whose device ID reads as 0xFFFF matches no entry.
    __ResetModel(1);
    endpoint = __BuildRootPortWithIds(QUALCOMM_VENDOR_ID, GLYMUR_ROOT_PORT, 0, &rootPort);
    __ModelOf(rootPort)->DeviceIdReadFails = 1;
    __ExpectRefused(endpoint, "Root Port 0:0:1.0 has no ACS capability", NULL);

    // A port whose vendor ID reads as 0xFFFF has no readable capability list,
    // so the bridge rule refuses it before the table is consulted.
    __ResetModel(1);
    endpoint = __BuildRootPortWithIds(PCI_VENDOR_ID_NONE, GLYMUR_ROOT_PORT, 0, &rootPort);
    __ExpectRefused(endpoint, "bridge without a PCI Express capability 0:0:1.0", NULL);

    // A listed Root Port two levels up does not excuse a switch below it. The
    // single-function Upstream Port needs no ACS, the Downstream Port does.
    __ResetModel(1);
    rootPort = __AddFunction(&g_root, 0, 1, 0, 1, 0, PCI_EXPRESS_TYPE_ROOT_PORT);
    __SetIds(rootPort, QUALCOMM_VENDOR_ID, GLYMUR_ROOT_PORT);
    upstream = __AddFunction(rootPort, 1, 0, 0, 1, 0, PCI_EXPRESS_TYPE_UPSTREAM_PORT);
    downstream = __AddFunction(upstream, 2, 0, 0, 1, 0, PCI_EXPRESS_TYPE_DOWNSTREAM_PORT);
    endpoint = __AddFunction(downstream, 3, 0, 0, 0, 0, 0);
    __ExpectRefused(endpoint, "Downstream Port 0:2:0.0 has no ACS capability", "3:0.0 refused");
    __SetFullAcs(downstream);
    __ExpectAcceptedByTable(endpoint, "0:3:0.0: Root Port 0:0:1.0", "Qualcomm Glymur Root Port");
}

static void
__TestHostWithoutExtendedSpace(void)
{
    PciDevice_t* rootPort;
    PciDevice_t* endpoint;

    // Only a single-function device on the root bus passes.
    __ResetModel(0);
    endpoint = __AddFunction(&g_root, 0, 2, 0, 0, 0, 0);
    __ExpectAccepted(endpoint);

    __ResetModel(0);
    endpoint = __AddFunction(&g_root, 0, 2, 0, 0, 1, 0);
    __SetFullAcs(endpoint);
    __ExpectRefused(endpoint, "has no extended configuration space", NULL);

    // Function 1 counts as multi-function without the header bit.
    __ResetModel(0);
    endpoint = __AddFunction(&g_root, 0, 2, 1, 0, 0, 0);
    __ExpectRefused(endpoint, "0:2.1 refused, host 1 has no extended configuration space", NULL);

    __ResetModel(0);
    rootPort = __AddFunction(&g_root, 0, 1, 0, 1, 0, PCI_EXPRESS_TYPE_ROOT_PORT);
    __SetFullAcs(rootPort);
    endpoint = __AddFunction(rootPort, 1, 0, 0, 0, 0, 0);
    __ExpectRefused(endpoint, "0:1:0.0 refused, host 1 has no extended configuration space", NULL);

    // The bridge rule still comes first.
    __ResetModel(0);
    rootPort = __AddFunction(&g_root, 0, 1, 0, 1, 0, PCI_EXPRESS_TYPE_PCI_BRIDGE);
    endpoint = __AddFunction(rootPort, 1, 0, 0, 0, 0, 0);
    __ExpectRefused(endpoint, "PCI Express to PCI bridge", NULL);
}

static void
__TestEnableAcs(void)
{
    PciDevice_t* device;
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

    // The function now passes the check that needed those bits.
    __ModelOf(device)->Config[PCI_HEADER_TYPE_OFFSET] |= PCI_HEADER_TYPE_MULTIFUNCTION;
    __ExpectAccepted(device);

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

int main(void)
{
    __TestExtendedCapabilityWalk();
    __TestBridgeRule();
    __TestAcsRule();
    __TestKnownRootPorts();
    __TestHostWithoutExtendedSpace();
    __TestEnableAcs();
    printf("PCI isolation: extended capabilities, bridge rule, ACS rule, known Root Ports and "
           "ACS enabling passed\n");
    return 0;
}
