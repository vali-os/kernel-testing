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
 * Host test for the board hooks of a device tree host (platform.c) with the
 * BCM2711 controller variant and the real engine, with the fakes of
 * sdhci_fake_host.inc. The firmware node comes through the real libddk
 * wrapper (DeviceFirmwareNodeRead) and the SD layer's decoder
 * (SDFirmwareDecode). The register ranges ("reg" and "reg-names") and the
 * default for a missing "bus-width" are decoded by platform.c itself, and
 * tested here. This file answers the wrapper's device request with a
 * node description built from the case's board values, and adds fakes of
 * the other libddk calls a platform host makes: DeviceSupplyManage,
 * DeviceSupplySetState, DeviceSupplySetVoltage and DeviceClockGetRate. Each
 * one is recorded in the shared event list, so a case can check the order of
 * these calls against DevicePrepare, the register reads and the power
 * control writes.
 *
 * The host is the Raspberry Pi 4 EMMC2 with the register values of a real
 * board, whose capability register reports an embedded slot. Its "vqmmc"
 * gives 3.3 V and 1.8 V, so the slot can switch to 1.8 V. The signaling
 * cases also run it with a "vqmmc" fixed at 3.3 V or at 1.8 V, without
 * "vqmmc" and with "no-1-8-v", and check the requests that find out whether
 * the slot can switch, the switch hook and the return to 3.3 V at the next
 * card power on. One case sets up the
 * Compute Module 5 host (BCM2712 variant) with its host and config ranges.
 * The HS200 cases check that the board allows HS200 only for
 * "mmc-hs200-1_8v" without "no-1-8-v", that the "SD config" line says so,
 * and that the engine lists HS200 only on the Compute Module 5 slot. The
 * HS400 cases check the same for HS400 with enhanced strobe, which needs
 * both "mmc-hs400-1_8v" and "mmc-hs400-enhanced-strobe".
 */

#include "sdhci_fake_host.inc"
#include <ddk/devices/clock.h>
#include <ddk/devices/platform.h>
#include <ddk/devices/firmware_node.h>
#include <ddk/devices/supply.h>
#include <os/device.h>
#include "sdhci/variants/bcm2711.h"
#include "sdhci/variants/bcm2712.h"
#include "sdhci/platform.h"

// Register values read from a Raspberry Pi 4 EMMC2 host: a 100 MHz base
// clock, ADMA2, high speed, 3.3 V and 1.8 V, eight data lines, 2048-byte
// blocks and an embedded slot type. The host version register reports 3.00.
#define BOARD_CAPABILITIES  0x45EE6432U
#define BOARD_CAPABILITIES1 0x0000A525U
#define BOARD_BASE_CLOCK_HZ 100000000U

// Values of the Offset field of the supply events.
#define SUPPLY_VMMC  1U
#define SUPPLY_VQMMC 2U

#define CLOCK_400K   400000U
#define CLOCK_50M    50000000U
#define CLOCK_200M   200000000U

// The libddk calls a case can make fail.
enum PlatformFail {
    PlatformFailNone,
    PlatformFailConfiguration,
    PlatformFailManageVmmc,
    PlatformFailManageVqmmc,
    PlatformFailClock,
    PlatformFailVoltage,
    PlatformFailVmmcOn,
    PlatformFailVmmcOff,
    // Switching vmmc off fails with OS_EDEVFAULT, which is what deviced now
    // gives for a failed GPIO line, as on the second board run.
    PlatformFailVmmcOffFault,
    // Every request for 1.8 V on vqmmc fails with OS_EDEVFAULT, as a failed
    // GPIO line under the regulator does.
    PlatformFailVoltage1V8,
    // A request for 3.3 V right after 1.8 V on vqmmc fails with
    // OS_ETIMEOUT: the supply does not go back.
    PlatformFailVoltageBack
};

static SDHCIController_t            g_controller;
static SDHCIPlatform_t              g_platform;
static PlatformDevice_t             g_platformDevice;
// How the node of the case describes its register ranges.
enum NodeRegisters {
    // One range and no "reg-names": the host registers are the first range.
    NodeRegistersOne,
    // Two ranges named "cfg" and "host", so the host registers are range 1.
    NodeRegistersCfgHost,
    // The Compute Module 5 node: "host" at 0xfff000, then "cfg".
    NodeRegistersHostCfg,
    // One range named "cfg" only. No range holds the host registers.
    NodeRegistersCfgOnly,
    // Two ranges, but only one name.
    NodeRegistersNameMissing,
    // A "reg-names" entry without its terminating zero.
    NodeRegistersMalformed,
    // A "reg" of 12 bytes, which is not whole entries of 8 bytes.
    NodeRegistersPartialEntry
};

// The board values of the case. The node description is built from them. A
// BusWidth of zero leaves "bus-width" out of the node.
static SDFirmwareConfiguration_t     g_configuration;
static enum NodeRegisters           g_nodeRegisters;
static enum PlatformFail            g_platformFail;
static uint64_t                     g_clockRateHz;
// The fake "vmmc" is always on: switching it off answers OS_ENOTSUPPORTED.
static bool                         g_vmmcAlwaysOn;
// A fixed "vqmmc": any other voltage answers OS_ENOTSUPPORTED, as deviced's
// fixed regulator does. Zero for a supply that gives every voltage, as the
// Raspberry Pi 4 "regulator-gpio" with its 1.8 V and 3.3 V states does for
// the two voltages the glue asks for.
static uint32_t                     g_vqmmcFixedMicrovolts;
// The voltage vqmmc gave last, zero before the first request that worked.
static uint32_t                     g_vqmmcMicrovolts;
// The variant SDHCIPlatformSetup must choose for the case.
static const SDHCIVariant_t*        g_expectedVariant;

// ---------------------------------------------------------------------------
// libddk fakes
// ---------------------------------------------------------------------------

static uint32_t
__SupplyId(
    _In_ const char* name)
{
    if (strcmp(name, "vmmc") == 0) {
        return SUPPLY_VMMC;
    }
    assert(strcmp(name, "vqmmc") == 0);
    return SUPPLY_VQMMC;
}

/**
 * @brief The node description of the case, as deviced would pack it.
 */
static struct {
    uint8_t  Data[512];
    uint32_t Length;
    uint32_t PropertyCount;
    uint32_t ChildCount;
} g_node;

static void
__NodeU32(
    _In_ uint32_t value)
{
    memcpy(&g_node.Data[g_node.Length], &value, sizeof(value));
    g_node.Length += sizeof(value);
}

static void
__NodeBytes(
    _In_ const void* data,
    _In_ uint32_t    length)
{
    uint32_t padded = (length + 3U) & ~3U;

    assert(g_node.Length + padded <= sizeof(g_node.Data));
    memset(&g_node.Data[g_node.Length], 0, padded);
    if (length != 0) {
        memcpy(&g_node.Data[g_node.Length], data, length);
    }
    g_node.Length += padded;
}

static void
__NodeProperty(
    _In_ const char* name,
    _In_ const void* value,
    _In_ uint32_t    length)
{
    __NodeU32((uint32_t)strlen(name) + 1);
    __NodeU32(length);
    __NodeBytes(name, (uint32_t)strlen(name) + 1);
    __NodeBytes(value, length);
    g_node.PropertyCount++;
}

static void
__NodeCells(
    _In_ const char* name,
    _In_ uint32_t    count,
    _In_ uint32_t    first,
    _In_ uint32_t    second)
{
    uint32_t values[2] = { first, second };
    uint8_t  bytes[8];

    // Firmware cells are big-endian.
    for (uint32_t i = 0; i < count; i++) {
        bytes[i * 4] = (uint8_t)(values[i] >> 24);
        bytes[i * 4 + 1] = (uint8_t)(values[i] >> 16);
        bytes[i * 4 + 2] = (uint8_t)(values[i] >> 8);
        bytes[i * 4 + 3] = (uint8_t)values[i];
    }
    __NodeProperty(name, bytes, count * 4);
}

// Builds the EMMC2 node of the bundled Raspberry Pi 4 tree, changed by the
// case's board values. One cell per address and size, as below "emmc2bus".
static void
__BuildNode(void)
{
    static const char hostNames[] = "cfg\0host";

    memset(&g_node, 0, sizeof(g_node));
    g_node.Length = sizeof(struct DeviceFirmwareNodeHeader);
    if (g_expectedVariant == &g_sdhciBcm2712Variant) {
        static const char compatibles[] = "brcm,bcm2712-sdhci\0brcm,sdhci-brcmstb";
        __NodeProperty("compatible", compatibles, sizeof(compatibles));
    } else {
        __NodeProperty("compatible", "brcm,bcm2711-emmc2", sizeof("brcm,bcm2711-emmc2"));
    }
    switch (g_nodeRegisters) {
        case NodeRegistersHostCfg: {
            // The Compute Module 5 node: "host" at 0xfff000 (0x260 bytes),
            // then "cfg" at 0xfff400 (0x200 bytes).
            static const char cm5Names[] = "host\0cfg";
            uint8_t reg[16] = { 0, 0xff, 0xf0, 0x00, 0, 0, 0x02, 0x60, 0, 0xff, 0xf4, 0x00, 0, 0, 0x02, 0x00 };
            __NodeProperty("reg", reg, sizeof(reg));
            __NodeProperty("reg-names", cm5Names, sizeof(cm5Names));
            break;
        }
        case NodeRegistersCfgHost:
        case NodeRegistersNameMissing: {
            uint8_t reg[16] = { 0x7e, 0x34, 0x00, 0x00, 0, 0, 1, 0, 0x7e, 0x34, 0x01, 0x00, 0, 0, 1, 0 };
            __NodeProperty("reg", reg, sizeof(reg));
            if (g_nodeRegisters == NodeRegistersCfgHost) {
                __NodeProperty("reg-names", hostNames, sizeof(hostNames));
            } else {
                __NodeProperty("reg-names", "host", sizeof("host"));
            }
            break;
        }
        case NodeRegistersCfgOnly:
            __NodeCells("reg", 2, 0x7e340000U, 0x100);
            __NodeProperty("reg-names", "cfg", sizeof("cfg"));
            break;
        case NodeRegistersMalformed:
            __NodeCells("reg", 2, 0x7e340000U, 0x100);
            __NodeProperty("reg-names", "host", strlen("host"));
            break;
        case NodeRegistersPartialEntry: {
            uint8_t reg[12] = { 0x7e, 0x34, 0x00, 0x00, 0, 0, 1, 0, 0x7e, 0x34, 0x01, 0x00 };
            __NodeProperty("reg", reg, sizeof(reg));
            break;
        }
        default:
            __NodeCells("reg", 2, 0x7e340000U, 0x100);
            break;
    }
    if (g_configuration.BusWidth != 0) {
        __NodeCells("bus-width", 1, g_configuration.BusWidth, 0);
    }
    if (g_configuration.MaxFrequency != 0) {
        __NodeCells("max-frequency", 1, g_configuration.MaxFrequency, 0);
    }
    if (g_configuration.Removable == 0) {
        __NodeProperty("non-removable", NULL, 0);
    }
    if (g_configuration.CardDetect == SDFirmwareCardDetectPolling) {
        __NodeProperty("broken-cd", NULL, 0);
    }
    if (g_configuration.Timings & SD_FIRMWARE_TIMING_MMC_DDR_3V3) {
        __NodeProperty("mmc-ddr-3_3v", NULL, 0);
    }
    if (g_configuration.Timings & SD_FIRMWARE_TIMING_MMC_HS200_1V8) {
        __NodeProperty("mmc-hs200-1_8v", NULL, 0);
    }
    if (g_configuration.Timings & SD_FIRMWARE_TIMING_MMC_HS400_1V8) {
        __NodeProperty("mmc-hs400-1_8v", NULL, 0);
    }
    if (g_configuration.Timings & SD_FIRMWARE_TIMING_MMC_HS400_STROBE) {
        __NodeProperty("mmc-hs400-enhanced-strobe", NULL, 0);
    }
    if ((g_configuration.Voltages & SD_FIRMWARE_SIGNAL_1V8) == 0) {
        __NodeProperty("no-1-8-v", NULL, 0);
    }
    if (g_configuration.Supplies & SD_FIRMWARE_SUPPLY_VQMMC) {
        __NodeCells("vqmmc-supply", 1, 0x24, 0);
    }
    if (g_configuration.Supplies & SD_FIRMWARE_SUPPLY_VMMC) {
        __NodeCells("vmmc-supply", 1, 0x25, 0);
    }

    // An SDIO function is an enabled child with "reg".
    if (g_configuration.Role == SDFirmwareRoleSdio) {
        __NodeU32(sizeof("wifi@1"));
        __NodeU32(DEVICE_FIRMWARE_CHILD_ENABLED | DEVICE_FIRMWARE_CHILD_HAS_REG);
        __NodeBytes("wifi@1", sizeof("wifi@1"));
        g_node.ChildCount++;
    }

    ((struct DeviceFirmwareNodeHeader*)g_node.Data)[0] = (struct DeviceFirmwareNodeHeader) {
        .Version = DEVICE_FIRMWARE_NODE_VERSION,
        .Length = g_node.Length,
        .ParentAddressCells = 1,
        .ParentSizeCells = 1,
        .PropertyCount = g_node.PropertyCount,
        .ChildCount = g_node.ChildCount
    };
}

// The libddk firmware node wrapper reaches deviced through this call.
oserr_t
OSDeviceIOCtl(
    _In_ uuid_t              device,
    _In_ enum OSIOCtlRequest request,
    _In_ void*               buffer,
    _In_ size_t              length)
{
    struct DeviceFirmwareNodeRequest* body = buffer;

    assert(device == DEVICE_ID);
    assert(request == OSIOCTLREQUEST_FIRMWARE_NODE && length == sizeof(*body));
    // Firmware data only: nothing is prepared yet when it is read.
    assert(!g_prepared);
    __Record(EventSdConfiguration, 0, 0, 0);
    if (g_platformFail == PlatformFailConfiguration) {
        return OS_EPROTOCOL;
    }

    __BuildNode();
    assert(body->Offset == 0 && body->Depth == 0);
    body->Length = g_node.Length;
    body->Count = g_node.Length;
    memcpy(&body->Data[0], &g_node.Data[0], g_node.Length);
    return OS_EOK;
}

oserr_t
DeviceSupplyManage(
    _In_ uuid_t      device,
    _In_ const char* name)
{
    uint32_t supply = __SupplyId(name);

    assert(device == DEVICE_ID);
    // deviced answers OS_EBUSY on a prepared device. The glue must never ask
    // that late.
    assert(!g_prepared);
    __Record(EventSupplyManage, supply, 0, 0);
    if ((supply == SUPPLY_VMMC && g_platformFail == PlatformFailManageVmmc) ||
        (supply == SUPPLY_VQMMC && g_platformFail == PlatformFailManageVqmmc)) {
        return OS_EPERMISSIONS;
    }
    return OS_EOK;
}

oserr_t
DeviceSupplySetState(
    _In_ uuid_t      device,
    _In_ const char* name,
    _In_ bool        on)
{
    uint32_t supply = __SupplyId(name);

    assert(device == DEVICE_ID);
    assert(g_prepared);
    // The glue only ever switches card power.
    assert(supply == SUPPLY_VMMC);
    __Record(EventSupplyState, supply, 0, on ? 1U : 0U);
    if (on && g_platformFail == PlatformFailVmmcOn) {
        return OS_ETIMEOUT;
    }
    if (!on && g_vmmcAlwaysOn) {
        return OS_ENOTSUPPORTED;
    }
    if (!on && g_platformFail == PlatformFailVmmcOff) {
        return OS_ENOTCONNECTED;
    }
    if (!on && g_platformFail == PlatformFailVmmcOffFault) {
        return OS_EDEVFAULT;
    }
    return OS_EOK;
}

oserr_t
DeviceSupplySetVoltage(
    _In_ uuid_t      device,
    _In_ const char* name,
    _In_ uint32_t    microvolts)
{
    uint32_t supply = __SupplyId(name);

    assert(device == DEVICE_ID);
    assert(g_prepared);
    assert(supply == SUPPLY_VQMMC);
    __Record(EventSupplyVoltage, supply, 0, microvolts);
    if (g_platformFail == PlatformFailVoltage) {
        return OS_EDEVFAULT;
    }
    if (g_platformFail == PlatformFailVoltage1V8 && microvolts == SDHCI_PLATFORM_SIGNAL_1V8_UV) {
        return OS_EDEVFAULT;
    }
    if (g_platformFail == PlatformFailVoltageBack && microvolts == SDHCI_PLATFORM_SIGNAL_3V3_UV &&
        g_vqmmcMicrovolts == SDHCI_PLATFORM_SIGNAL_1V8_UV) {
        return OS_ETIMEOUT;
    }
    if (g_vqmmcFixedMicrovolts != 0 && microvolts != g_vqmmcFixedMicrovolts) {
        return OS_ENOTSUPPORTED;
    }
    g_vqmmcMicrovolts = microvolts;
    return OS_EOK;
}

oserr_t
DeviceSupplyGetVoltage(
    _In_  uuid_t      device,
    _In_  const char* name,
    _Out_ uint32_t*   microvolts)
{
    // The glue never reads a voltage back.
    (void)device;
    (void)name;
    (void)microvolts;
    assert(false);
    return OS_ENOTSUPPORTED;
}

oserr_t
DeviceClockGetRate(
    _In_  uuid_t    device,
    _In_  uint32_t  index,
    _Out_ uint64_t* hz)
{
    assert(device == DEVICE_ID);
    assert(g_prepared);
    __Record(EventClockRate, index, 0, (uint32_t)g_clockRateHz);
    if (g_platformFail == PlatformFailClock) {
        return OS_ETIMEOUT;
    }
    *hz = g_clockRateHz;
    return OS_EOK;
}

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

static void
__SetCompatibles(
    _In_ const char* list,
    _In_ size_t      length)
{
    memset(g_platformDevice.Compatibles, 0, sizeof(g_platformDevice.Compatibles));
    memcpy(g_platformDevice.Compatibles, list, length);
    g_platformDevice.CompatibleLength = (uint32_t)length;
}

// The Raspberry Pi 4 slot as deviced describes it with the bundled tree.
static void
__ConfigureBoard(
    _In_ uint32_t capabilities)
{
    static const char compatible[] = "brcm,bcm2711-emmc2";

    __Reset();
    __AddBar(0, 0x100, true);
    __SetHost(SDHCI_SPEC_300, capabilities);
    __StoreRegister(SDHCI_CAPABILITIES1, 4, BOARD_CAPABILITIES1);
    g_wordAccessOnly = true;
    g_lineResetBusyReads = 0;

    memset(&g_platformDevice, 0, sizeof(g_platformDevice));
    g_platformDevice.Base.Id = DEVICE_ID;
    g_platformDevice.Base.Kind = DeviceDescriptionPlatform;
    g_platformDevice.Base.Length = sizeof(PlatformDevice_t);
    g_platformDevice.Version = PLATFORM_DEVICE_VERSION;
    __SetCompatibles(compatible, sizeof(compatible));
    g_platformDevice.RegisterCount = 1;
    g_platformDevice.Registers[0].Base = 0xFE340000ULL;
    g_platformDevice.Registers[0].Length = 0x100;
    g_platformDevice.InterruptCount = 1;
    g_platformDevice.Interrupts[0].Controller = 1;
    g_platformDevice.Interrupts[0].Number = 158;
    g_platformDevice.Interrupts[0].Type = 4;

    memset(&g_configuration, 0, sizeof(g_configuration));
    g_configuration.Role = SDFirmwareRoleMemory;
    g_configuration.BusWidth = 4;
    g_configuration.MaxFrequency = 0;
    g_configuration.Removable = 1;
    g_configuration.CardDetect = SDFirmwareCardDetectPolling;
    g_configuration.WriteProtect = SDFirmwareWriteProtectHost;
    g_configuration.Voltages = SD_FIRMWARE_SIGNAL_3V3 | SD_FIRMWARE_SIGNAL_1V8;
    g_configuration.Timings = SD_FIRMWARE_TIMING_MMC_DDR_3V3;
    g_configuration.Supplies = SD_FIRMWARE_SUPPLY_VMMC | SD_FIRMWARE_SUPPLY_VQMMC;
    g_nodeRegisters = NodeRegistersOne;

    g_platformFail = PlatformFailNone;
    g_clockRateHz = BOARD_BASE_CLOCK_HZ;
    g_vmmcAlwaysOn = false;
    g_vqmmcFixedMicrovolts = 0;
    g_vqmmcMicrovolts = 0;
    g_expectedVariant = &g_sdhciBcm2711Variant;
    memset(&g_platform, 0, sizeof(g_platform));
    memset(&g_controller, 0, sizeof(g_controller));
}

// SDHCIPlatformSetup, then SDHCIWorkerInitialize and SDHCIControllerPrepare
// with its variant and board hooks, as main.c runs them.
static oserr_t
__SetupPlatform(void)
{
    const SDHCIVariant_t* variant = NULL;
    const SDHCIBoard_t*   board = NULL;
    oserr_t               status;

    status = SDHCIPlatformSetup(&g_platform, &g_platformDevice.Base, &g_controller, &variant, &board);
    if (status != OS_EOK) {
        assert(variant == NULL && board == NULL);
        return status;
    }
    assert(variant == g_expectedVariant && board == &g_sdhciPlatformBoard);
    assert(g_controller.BoardContext == &g_platform);
    SDHCIWorkerInitialize(&g_controller.Worker);
    return SDHCIControllerPrepare(&g_controller, &g_platformDevice.Base, variant, board);
}

static uint32_t
__Count(
    _In_ enum EventKind kind,
    _In_ uint32_t       start)
{
    uint32_t count = 0;
    uint32_t i;

    for (i = start; i < g_eventCount; i++) {
        if (g_events[i].Kind == kind) {
            count++;
        }
    }
    return count;
}

static int
__FindSupply(
    _In_ enum EventKind kind,
    _In_ uint32_t       supply,
    _In_ uint32_t       value,
    _In_ uint32_t       start)
{
    uint32_t i;

    for (i = start; i < g_eventCount; i++) {
        if (g_events[i].Kind == kind && g_events[i].Offset == supply &&
            (value == ANY_VALUE || g_events[i].Value == value)) {
            return (int)i;
        }
    }
    return -1;
}

static int
__FindPowerWrite(
    _In_ bool     busOn,
    _In_ uint32_t start)
{
    uint32_t i;

    // The power control byte lives in the word at 0x28, bits 15:8, and this
    // host takes 32-bit writes only.
    for (i = start; i < g_eventCount; i++) {
        uint32_t power;
        if (g_events[i].Kind != EventWrite || g_events[i].Offset != (SDHCI_POWER_CONTROL & ~3U)) {
            continue;
        }
        power = (g_events[i].Value >> ((SDHCI_POWER_CONTROL & 3U) * 8U)) & 0xFFU;
        if (((power & SDHCI_POWER_BUS_ON) != 0) == busOn) {
            return (int)i;
        }
    }
    return -1;
}

static oserr_t
__SetPower(
    _In_ enum SDBusPower power)
{
    SDBusSettings_t settings = {
        .ClockHz = CLOCK_400K,
        .Width = SDBusWidth1,
        .Timing = SDBusTimingDefault,
        .Power = power,
        .Device = SDBusDeviceSd,
        .Signal = SDBusSignal330
    };
    uint32_t        clockHz = 0;

    // The voltage the host lists, 3.3 V where it lists it, as the card
    // layer chooses it.
    if ((g_controller.Host.Limits.SignalVoltages & SD_HOST_SIGNAL_330) == 0) {
        settings.Signal = SDBusSignal180;
    }
    return SDHCIBusSet(&g_controller, &settings, &clockHz);
}

static void
__Destroy(void)
{
    assert(SDHCIControllerDestroy(&g_controller) == OS_EOK);
    assert(g_liveBuffers == 0 && g_liveContexts == 0);
    assert(!g_acquired && !g_prepared);
}

// ---------------------------------------------------------------------------
// Cases
// ---------------------------------------------------------------------------

static void
__TestCallOrder(void)
{
    int configuration;
    int manageVmmc;
    int manageVqmmc;
    int prepare;
    int resources;
    int acquire;
    int clock;
    int voltage;
    int vmmcOn;
    int busOn;
    int busOff;
    int vmmcOff;
    int teardownOff;
    int stop;
    uint32_t mark;

    // Configuration, both supplies taken over, DevicePrepare, the register
    // window at the host register position, the input clock while the
    // capabilities are decoded.
    __ConfigureBoard(BOARD_CAPABILITIES);
    assert(__SetupPlatform() == OS_EOK);
    configuration = __Find(EventSdConfiguration, 0, ANY_VALUE, 0);
    manageVmmc = __FindSupply(EventSupplyManage, SUPPLY_VMMC, ANY_VALUE, 0);
    manageVqmmc = __FindSupply(EventSupplyManage, SUPPLY_VQMMC, ANY_VALUE, 0);
    prepare = __Find(EventPrepare, 0, ANY_VALUE, 0);
    resources = __Find(EventResources, 0, ANY_VALUE, 0);
    acquire = __Find(EventAcquire, 0, BAR_ID_BASE, 0);
    clock = __Find(EventClockRate, 0, ANY_VALUE, 0);
    assert(configuration == 0);
    assert(configuration < manageVmmc && manageVmmc < manageVqmmc && manageVqmmc < prepare);
    assert(prepare < resources && resources < acquire && acquire < clock);
    assert(g_events[clock].Offset == SDHCI_PLATFORM_INPUT_CLOCK);
    assert(__Count(EventClockRate, 0) == 1);
    // DevicePrepare does not switch anything, and no card supply is switched
    // before card setup asks for power. The signaling voltage is chosen once,
    // after DevicePrepare and the capabilities, so the engine can publish it.
    // The same call finds out that vqmmc can also give 1.8 V, with 1.8 V and
    // then 3.3 V again (see __TestSignalSwitch).
    assert(__Count(EventSupplyState, 0) == 0 && __Count(EventSupplyVoltage, 0) == 3);
    voltage = __FindSupply(EventSupplyVoltage, SUPPLY_VQMMC, SDHCI_PLATFORM_SIGNAL_3V3_UV, 0);
    assert(voltage > clock);
    assert(strstr(g_log, "SD config: memory slot, 4 lines, max none, removable, cd polling, wp host, "
        "supplies vmmc vqmmc, host reg 0, hs200 no, hs400es no, 1v8 yes") != NULL);

    // The start's interrupt setup selects firmware source 0 before the
    // allocation, through the board hook.
    assert(SDHCIControllerStart(&g_controller, EVENT_DESCRIPTOR) == OS_EOK);
    assert(__Find(EventInterrupt, InterruptCallSelectSource, 0, 0) >= 0);
    {
        int select = -1;
        int allocate = -1;
        uint32_t i;
        for (i = 0; i < g_eventCount; i++) {
            if (g_events[i].Kind == EventInterrupt && g_events[i].Offset == InterruptCallSelectSource) {
                select = (int)i;
                assert(g_events[i].Value == SDHCI_PLATFORM_INTERRUPT_SOURCE);
            }
            if (g_events[i].Kind == EventInterrupt && g_events[i].Offset == InterruptCallAllocate) {
                allocate = (int)i;
            }
        }
        assert(select >= 0 && select < allocate);
    }

    // Power on: 3.3 V on vqmmc, then vmmc on, then the power control
    // register (voltage select, then bus power).
    mark = g_eventCount;
    assert(__SetPower(SDBusPowerOn) == OS_EOK);
    voltage = __FindSupply(EventSupplyVoltage, SUPPLY_VQMMC, SDHCI_PLATFORM_SIGNAL_3V3_UV, mark);
    vmmcOn = __FindSupply(EventSupplyState, SUPPLY_VMMC, 1, mark);
    busOn = __FindPowerWrite(true, mark);
    assert(voltage >= 0 && voltage < vmmcOn && vmmcOn < busOn);

    // Power off: bus power cleared first, then vmmc off.
    mark = g_eventCount;
    assert(__SetPower(SDBusPowerOff) == OS_EOK);
    busOff = __FindPowerWrite(false, mark);
    vmmcOff = __FindSupply(EventSupplyState, SUPPLY_VMMC, 0, mark);
    assert(busOff >= 0 && busOff < vmmcOff);
    assert(__Count(EventSupplyVoltage, mark) == 0);

    // Teardown: the host reset, then vmmc off once more, then DeviceStop.
    mark = g_eventCount;
    __Destroy();
    teardownOff = __FindSupply(EventSupplyState, SUPPLY_VMMC, 0, mark);
    stop = __Find(EventStop, 0, ANY_VALUE, mark);
    assert(teardownOff >= 0 && teardownOff < stop);
    assert(__Count(EventSupplyState, mark) == 1);
    printf("Platform call order passed\n");
}

static void
__TestLeftAlone(void)
{
    // An SDIO host: only the configuration is read. No supply, no prepare,
    // no register access.
    __ConfigureBoard(BOARD_CAPABILITIES);
    g_configuration.Role = SDFirmwareRoleSdio;
    assert(__SetupPlatform() == OS_ENOTSUPPORTED);
    assert(g_eventCount == 1 && g_events[0].Kind == EventSdConfiguration);
    assert(strstr(g_log, "left alone") != NULL);
    __Destroy();
    assert(g_eventCount == 1);

    // An unknown compatible: nothing at all is called. The BRCMSTB fallback
    // alone is not enough, other BRCMSTB hosts need other quirks.
    __ConfigureBoard(BOARD_CAPABILITIES);
    __SetCompatibles("brcm,sdhci-brcmstb", sizeof("brcm,sdhci-brcmstb"));
    assert(SDHCIPlatformFindVariant(&g_platformDevice.Base) == NULL);
    assert(__SetupPlatform() == OS_ENOTSUPPORTED);
    assert(g_eventCount == 0);
    assert(strstr(g_log, "no controller variant for platform device \"brcm,sdhci-brcmstb\"") != NULL);

    // The BCM2712 host matches by its first compatible.
    __SetCompatibles("brcm,bcm2712-sdhci\0brcm,sdhci-brcmstb", sizeof("brcm,bcm2712-sdhci\0brcm,sdhci-brcmstb"));
    assert(SDHCIPlatformFindVariant(&g_platformDevice.Base) == &g_sdhciBcm2712Variant);

    // A later compatible in the list still matches.
    __ConfigureBoard(BOARD_CAPABILITIES);
    __SetCompatibles("vendor,unknown\0brcm,bcm2711-emmc2", sizeof("vendor,unknown\0brcm,bcm2711-emmc2"));
    assert(SDHCIPlatformIsDevice(&g_platformDevice.Base));
    assert(SDHCIPlatformFindVariant(&g_platformDevice.Base) == &g_sdhciBcm2711Variant);

    // A bus device is not a platform device.
    assert(!SDHCIPlatformIsDevice(&g_device.Base));
    printf("Platform hosts left alone passed\n");
}

static void
__TestSupplies(void)
{
    uint32_t mark;

    // Without vqmmc: only vmmc is taken over, and power on switches vmmc
    // without a voltage selection.
    __ConfigureBoard(BOARD_CAPABILITIES);
    g_configuration.Supplies = SD_FIRMWARE_SUPPLY_VMMC;
    assert(__SetupPlatform() == OS_EOK);
    assert(__Count(EventSupplyManage, 0) == 1);
    assert(__FindSupply(EventSupplyManage, SUPPLY_VMMC, ANY_VALUE, 0) >= 0);
    assert(strstr(g_log, "supplies vmmc, host reg 0") != NULL);
    mark = g_eventCount;
    assert(g_sdhciPlatformBoard.SetCardPower(&g_controller, SDBusPowerOn) == OS_EOK);
    assert(__Count(EventSupplyVoltage, mark) == 0);
    assert(__FindSupply(EventSupplyState, SUPPLY_VMMC, 1, mark) >= 0);
    __Destroy();

    // Without any supply: nothing is taken over or switched.
    __ConfigureBoard(BOARD_CAPABILITIES);
    g_configuration.Supplies = 0;
    assert(__SetupPlatform() == OS_EOK);
    assert(__Count(EventSupplyManage, 0) == 0);
    assert(strstr(g_log, "supplies none") != NULL);
    assert(g_sdhciPlatformBoard.SetCardPower(&g_controller, SDBusPowerOn) == OS_EOK);
    assert(g_sdhciPlatformBoard.SetCardPower(&g_controller, SDBusPowerOff) == OS_EOK);
    assert(__Count(EventSupplyState, 0) == 0 && __Count(EventSupplyVoltage, 0) == 0);
    __Destroy();

    // An always-on vmmc: power off is "no power cycle", logged once, and
    // the call succeeds.
    __ConfigureBoard(BOARD_CAPABILITIES);
    g_vmmcAlwaysOn = true;
    assert(__SetupPlatform() == OS_EOK);
    assert(g_sdhciPlatformBoard.SetCardPower(&g_controller, SDBusPowerOff) == OS_EOK);
    assert(g_sdhciPlatformBoard.SetCardPower(&g_controller, SDBusPowerOff) == OS_EOK);
    assert(__Count(EventSupplyState, 0) == 2);
    {
        const char* first = strstr(g_log, "cannot be switched off");
        assert(first != NULL && strstr(first + 1, "cannot be switched off") == NULL);
    }
    __Destroy();
    printf("Platform supplies passed\n");
}

static void
__TestFailures(void)
{
    uint32_t mark;

    // Configuration: nothing else is called.
    __ConfigureBoard(BOARD_CAPABILITIES);
    g_platformFail = PlatformFailConfiguration;
    assert(__SetupPlatform() == OS_EPROTOCOL);
    assert(g_eventCount == 1);
    assert(strstr(g_log, "reading the firmware node failed") != NULL);

    // Each supply take-over stops setup before DevicePrepare.
    __ConfigureBoard(BOARD_CAPABILITIES);
    g_platformFail = PlatformFailManageVmmc;
    assert(__SetupPlatform() == OS_EPERMISSIONS);
    assert(__Count(EventSupplyManage, 0) == 1 && __Count(EventPrepare, 0) == 0);
    __ConfigureBoard(BOARD_CAPABILITIES);
    g_platformFail = PlatformFailManageVqmmc;
    assert(__SetupPlatform() == OS_EPERMISSIONS);
    assert(__Count(EventSupplyManage, 0) == 2 && __Count(EventPrepare, 0) == 0);
    assert(strstr(g_log, "taking over vqmmc") != NULL);

    // DevicePrepare: teardown releases nothing that was not set up.
    __ConfigureBoard(BOARD_CAPABILITIES);
    g_failPoint = FailPrepare;
    assert(__SetupPlatform() == OS_EPERMISSIONS);
    __Destroy();
    assert(__Count(EventStop, 0) == 0);

    // A host register position outside the resources.
    __ConfigureBoard(BOARD_CAPABILITIES);
    g_nodeRegisters = NodeRegistersCfgHost;
    assert(__SetupPlatform() == OS_ENOENT);
    assert(__Count(EventAcquire, 0) == 0);
    assert(strstr(g_log, "host register range 1 is not among the 1 device resources") != NULL);
    __Destroy();

    // The input clock fails while the host reports its own base clock: a
    // warning, and the capability value is used.
    __ConfigureBoard(BOARD_CAPABILITIES);
    g_platformFail = PlatformFailClock;
    assert(__SetupPlatform() == OS_EOK);
    assert(g_controller.Capabilities.BaseClockHz == BOARD_BASE_CLOCK_HZ);
    assert(strstr(g_log, "no platform input clock") != NULL);
    __Destroy();

    // The input clock fails and the capabilities give none: setup fails.
    __ConfigureBoard(BOARD_CAPABILITIES & ~SDHCI_CAPS_BASE_CLOCK_MASK_V3);
    g_platformFail = PlatformFailClock;
    assert(__SetupPlatform() == OS_ETIMEOUT);
    assert(strstr(g_log, "reading the rate of input clock 0 failed") != NULL);
    __Destroy();

    // The voltage selection during controller setup fails with an error
    // other than "cannot give that voltage": no 1.8 V attempt, vmmc is never
    // switched and setup fails.
    __ConfigureBoard(BOARD_CAPABILITIES);
    g_platformFail = PlatformFailVoltage;
    assert(__SetupPlatform() == OS_EDEVFAULT);
    assert(__Count(EventSupplyState, 0) == 0 && __Count(EventSupplyVoltage, 0) == 1);
    assert(__FindSupply(EventSupplyVoltage, SUPPLY_VQMMC, SDHCI_PLATFORM_SIGNAL_1V8_UV, 0) < 0);
    assert(strstr(g_log, "selecting 3300000 uV on vqmmc failed") != NULL);
    assert(g_platform.Signal == SDHCIPlatformSignalNotChosen);
    g_platformFail = PlatformFailNone;
    __Destroy();

    // The same failure at power on, after setup chose 3.3 V: vmmc stays off
    // and power on fails. The choice is kept.
    __ConfigureBoard(BOARD_CAPABILITIES);
    assert(__SetupPlatform() == OS_EOK);
    g_platformFail = PlatformFailVoltage;
    mark = g_eventCount;
    assert(__SetPower(SDBusPowerOn) == OS_EDEVFAULT);
    assert(__Count(EventSupplyState, mark) == 0 && __Count(EventSupplyVoltage, mark) == 1);
    assert(g_platform.Signal == SDHCIPlatformSignal3V3);
    g_platformFail = PlatformFailNone;
    __Destroy();

    // vmmc does not come on.
    __ConfigureBoard(BOARD_CAPABILITIES);
    assert(__SetupPlatform() == OS_EOK);
    g_platformFail = PlatformFailVmmcOn;
    assert(g_sdhciPlatformBoard.SetCardPower(&g_controller, SDBusPowerOn) == OS_ETIMEOUT);
    assert(strstr(g_log, "switching vmmc on failed") != NULL);
    __Destroy();

    // vmmc does not go off: power off fails with that error. Teardown goes
    // on, because DeviceStop releases the supply too. The hook logs each
    // failure once, and the engine adds no warning of its own.
    __ConfigureBoard(BOARD_CAPABILITIES);
    assert(__SetupPlatform() == OS_EOK);
    assert(SDHCIControllerStart(&g_controller, EVENT_DESCRIPTOR) == OS_EOK);
    assert(__SetPower(SDBusPowerOn) == OS_EOK);
    g_platformFail = PlatformFailVmmcOff;
    assert(g_sdhciPlatformBoard.SetCardPower(&g_controller, SDBusPowerOff) == OS_ENOTCONNECTED);
    assert(strstr(g_log, "switching vmmc off failed") != NULL);
    mark = g_eventCount;
    __Destroy();
    assert(__Count(EventSupplyState, mark) == 1 && __Count(EventStop, mark) == 1);
    assert(strstr(strstr(g_log, "switching vmmc off failed") + 1, "switching vmmc off failed") != NULL);
    assert(strstr(g_log, "switching the card supply off failed") == NULL);

    // A device fault at power off fails the power cycle. It is not read as
    // an always-on vmmc.
    __ConfigureBoard(BOARD_CAPABILITIES);
    assert(__SetupPlatform() == OS_EOK);
    g_platformFail = PlatformFailVmmcOffFault;
    assert(g_sdhciPlatformBoard.SetCardPower(&g_controller, SDBusPowerOff) == OS_EDEVFAULT);
    assert(strstr(g_log, "switching vmmc off failed") != NULL);
    assert(strstr(g_log, "cannot be switched off") == NULL && !g_platform.PowerCycleLogged);
    g_platformFail = PlatformFailNone;
    __Destroy();
    printf("Platform failures passed\n");
}

static void
__TestBoardValues(void)
{
    // The real capability dump reports an embedded slot. The configuration
    // decides: removable.
    __ConfigureBoard(BOARD_CAPABILITIES);
    assert(__SetupPlatform() == OS_EOK);
    assert((g_controller.Host.Limits.Flags & SD_HOST_FLAG_REMOVABLE) != 0);
    assert((g_controller.Host.Limits.Flags & SD_HOST_FLAG_WRITE_PROTECT) == 0);
    assert(g_controller.Host.Limits.BusWidths == (SD_HOST_BUS_WIDTH_1 | SD_HOST_BUS_WIDTH_4));
    assert(g_controller.Host.Limits.MaximumClockHz == BOARD_BASE_CLOCK_HZ);
    // No working detect line: card state stays unknown, the card layer probes.
    // "broken-cd" reaches the variant as a slot value.
    {
        uint32_t state;
        assert(SDHCICardDetectGetState(&g_controller, &state) == OS_ENOTSUPPORTED);
    }
    assert(g_controller.BoardValues.Flags == (SDHCI_BOARD_BROKEN_CARD_DETECT | SDHCI_BOARD_SIGNAL_SWITCH));
    __Destroy();

    // A non-removable slot (soldered eMMC) on a host whose slot type field
    // says removable. The configuration decides again. The binding does not
    // allow "broken-cd" on such a slot, so the node leaves it out.
    __ConfigureBoard((BOARD_CAPABILITIES & ~SDHCI_CAPS_SLOT_TYPE_MASK) |
        (SDHCI_CAPS_SLOT_REMOVABLE << SDHCI_CAPS_SLOT_TYPE_SHIFT));
    g_configuration.Removable = 0;
    g_configuration.CardDetect = SDFirmwareCardDetectHost;
    assert(__SetupPlatform() == OS_EOK);
    assert((g_controller.Host.Limits.Flags & SD_HOST_FLAG_REMOVABLE) == 0);
    assert(strstr(g_log, "non-removable") != NULL);
    assert(g_controller.BoardValues.Flags ==
        (SDHCI_BOARD_CARD_DETECT | SDHCI_BOARD_WRITE_PROTECT | SDHCI_BOARD_SIGNAL_SWITCH));
    __Destroy();

    // Eight wired lines, and a maximum frequency below the base clock.
    __ConfigureBoard(BOARD_CAPABILITIES);
    g_configuration.BusWidth = 8;
    g_configuration.MaxFrequency = CLOCK_50M;
    assert(__SetupPlatform() == OS_EOK);
    assert(g_controller.Host.Limits.BusWidths == (SD_HOST_BUS_WIDTH_1 | SD_HOST_BUS_WIDTH_4 | SD_HOST_BUS_WIDTH_8));
    assert(g_controller.Host.Limits.MaximumClockHz == CLOCK_50M);
    assert(strstr(g_log, "8 lines, max 50000000 Hz") != NULL);
    __Destroy();

    // One wired line, and a maximum frequency above the base clock changes
    // nothing.
    __ConfigureBoard(BOARD_CAPABILITIES);
    g_configuration.BusWidth = 1;
    g_configuration.MaxFrequency = CLOCK_200M;
    assert(__SetupPlatform() == OS_EOK);
    assert(g_controller.Host.Limits.BusWidths == SD_HOST_BUS_WIDTH_1);
    assert(g_controller.Host.Limits.MaximumClockHz == BOARD_BASE_CLOCK_HZ);
    __Destroy();

    // A width the binding does not allow is refused by the decoder, before
    // anything is changed.
    __ConfigureBoard(BOARD_CAPABILITIES);
    g_configuration.BusWidth = 2;
    assert(__SetupPlatform() == OS_EINVALPARAMS);
    assert(strstr(g_log, "bus-width 2 is not 1, 4 or 8") != NULL);
    assert(strstr(g_log, "decoding the SD configuration failed") != NULL);
    assert(__Count(EventPrepare, 0) == 0 && __Count(EventSupplyManage, 0) == 0);
    __Destroy();

    // A node without "bus-width": the SDHCI register interface wires four
    // data lines, while the SD decoder leaves the width to the host.
    __ConfigureBoard(BOARD_CAPABILITIES);
    g_configuration.BusWidth = 0;
    assert(__SetupPlatform() == OS_EOK);
    assert(g_platform.Configuration.BusWidth == SDHCI_PLATFORM_DEFAULT_BUS_WIDTH);
    assert(g_controller.BoardValues.WiredBusWidth == SDBusWidth4);
    assert(g_controller.Host.Limits.BusWidths == (SD_HOST_BUS_WIDTH_1 | SD_HOST_BUS_WIDTH_4));
    assert(strstr(g_log, "SD config: memory slot, 4 lines") != NULL);
    __Destroy();
    printf("Platform board values passed\n");
}

static void
__TestRegisterRanges(void)
{
    static const struct {
        enum NodeRegisters Registers;
        const char*        Log;
    } refused[] = {
        { NodeRegistersCfgOnly,      "reg-names is malformed or names no host range" },
        { NodeRegistersNameMissing,  "1 reg-names for 2 ranges" },
        { NodeRegistersMalformed,    "reg-names is malformed or names no host range" },
        { NodeRegistersPartialEntry, "reg length 12 does not fit a stride of 8" }
    };
    uint32_t i;

    // The ranges named "cfg" and "host": the host registers are the second
    // range, and the config range the first.
    __ConfigureBoard(BOARD_CAPABILITIES);
    g_nodeRegisters = NodeRegistersCfgHost;
    assert(__SetupPlatform() == OS_ENOENT);
    assert(g_platform.HostRegister == 1 && g_platform.ConfigRegister == 0);
    __Destroy();

    // One range without names: the host registers, and no config range.
    __ConfigureBoard(BOARD_CAPABILITIES);
    assert(__SetupPlatform() == OS_EOK);
    assert(g_platform.HostRegister == 0 && g_platform.ConfigRegister == SDHCI_PLATFORM_REGISTER_NONE);
    __Destroy();

    // Register ranges the firmware node does not describe as the binding
    // asks are refused before anything is changed, as the SD decoder
    // refused them before this moved here.
    for (i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
        __ConfigureBoard(BOARD_CAPABILITIES);
        g_nodeRegisters = refused[i].Registers;
        assert(__SetupPlatform() == OS_EINVALPARAMS);
        assert(strstr(g_log, refused[i].Log) != NULL);
        assert(strstr(g_log, "decoding the SD configuration failed") == NULL);
        assert(__Count(EventPrepare, 0) == 0 && __Count(EventSupplyManage, 0) == 0);
        __Destroy();
    }
    printf("Platform register ranges passed\n");
}

static void
__TestBaseClock(void)
{
    // Same rate in both places: one line with both values, no warning.
    __ConfigureBoard(BOARD_CAPABILITIES);
    assert(__SetupPlatform() == OS_EOK);
    assert(strstr(g_log, "base clock 100000000 Hz in the capabilities, platform input clock 100000000 Hz") != NULL);
    assert(strstr(g_log, "differ") == NULL);
    assert(g_controller.Capabilities.BaseClockHz == BOARD_BASE_CLOCK_HZ);
    __Destroy();

    // The firmware reports another rate: a warning, and the capability
    // value stays in use. Setup does not fail.
    __ConfigureBoard(BOARD_CAPABILITIES);
    g_clockRateHz = CLOCK_200M;
    assert(__SetupPlatform() == OS_EOK);
    assert(strstr(g_log, "capability base clock 100000000 Hz and platform input clock 200000000 Hz differ") != NULL);
    assert(g_controller.Capabilities.BaseClockHz == BOARD_BASE_CLOCK_HZ);
    __Destroy();

    // No base clock in the capabilities: the firmware rate is used, and the
    // firmware is asked only once.
    __ConfigureBoard(BOARD_CAPABILITIES & ~SDHCI_CAPS_BASE_CLOCK_MASK_V3);
    g_clockRateHz = CLOCK_50M;
    assert(__SetupPlatform() == OS_EOK);
    assert(g_controller.Capabilities.BaseClockHz == CLOCK_50M);
    assert(__Count(EventClockRate, 0) == 1);
    assert(strstr(g_log, "differ") == NULL);
    __Destroy();

    // A rate above 32 bits is refused when the engine needs it.
    __ConfigureBoard(BOARD_CAPABILITIES & ~SDHCI_CAPS_BASE_CLOCK_MASK_V3);
    g_clockRateHz = 0x100000000ULL;
    assert(__SetupPlatform() == OS_ENOTSUPPORTED);
    __Destroy();
    printf("Platform base clock passed\n");
}


// The number of times needle appears in the log.
static uint32_t
__LogCount(
    _In_ const char* needle)
{
    const char* at = g_log;
    uint32_t    count = 0;

    while ((at = strstr(at, needle)) != NULL) {
        count++;
        at++;
    }
    return count;
}

static void
__PowerCycle(void)
{
    assert(__SetPower(SDBusPowerOff) == OS_EOK);
    assert(__SetPower(SDBusPowerOn) == OS_EOK);
}

static void
__TestSignalVoltage(void)
{
    uint32_t mark;
    int      ask33;
    int      ask18;
    int      bit;
    int      vmmcOn;
    int      busOn;

    // "vqmmc" gives 3.3 V only (fixed at 3.3 V). Controller setup chooses
    // it, finds no 1.8 V and publishes 3.3 V. Every power on asks once more,
    // as before, and host control 2 never gets the 1.8 V bit. The Raspberry
    // Pi 4 case, which can switch, is in __TestSignalSwitch.
    __ConfigureBoard(BOARD_CAPABILITIES);
    g_vqmmcFixedMicrovolts = SDHCI_PLATFORM_SIGNAL_3V3_UV;
    assert(g_platform.Signal == SDHCIPlatformSignalNotChosen);
    assert(__SetupPlatform() == OS_EOK);
    assert(__Count(EventSupplyVoltage, 0) == 2);
    assert(__FindSupply(EventSupplyVoltage, SUPPLY_VQMMC, SDHCI_PLATFORM_SIGNAL_3V3_UV, 0) >= 0);
    assert(__Count(EventSupplyState, 0) == 0);
    assert(g_platform.Signal == SDHCIPlatformSignal3V3);
    assert(g_controller.Host.Limits.SignalVoltages == SD_HOST_SIGNAL_330);
    mark = g_eventCount;
    assert(__SetPower(SDBusPowerOn) == OS_EOK);
    assert(__Count(EventSupplyVoltage, mark) == 1);
    assert(__FindSupply(EventSupplyVoltage, SUPPLY_VQMMC, SDHCI_PLATFORM_SIGNAL_3V3_UV, mark) >= 0);
    assert(g_controller.Bus.Signal == SDBusSignal330);
    assert((__LoadRegister(SDHCI_HOST_CONTROL2, 2) & SDHCI_HOST_CONTROL2_1V8_ENABLE) == 0);
    mark = g_eventCount;
    __PowerCycle();
    assert(__Count(EventSupplyVoltage, mark) == 1);
    assert(__FindSupply(EventSupplyVoltage, SUPPLY_VQMMC, SDHCI_PLATFORM_SIGNAL_3V3_UV, mark) >= 0);
    assert(__LogCount("the slot signals at 3.3 V") == 1);
    __Destroy();

    // A fixed 1.8 V "vqmmc" (Compute Module 5). Controller setup asks for
    // 3.3 V, which is refused, then selects 1.8 V and publishes only 1.8 V.
    // The card supply stays off, and host control 2 keeps the value of the
    // reset until power on.
    __ConfigureBoard(BOARD_CAPABILITIES);
    g_vqmmcFixedMicrovolts = SDHCI_PLATFORM_SIGNAL_1V8_UV;
    assert(__SetupPlatform() == OS_EOK);
    ask33 = __FindSupply(EventSupplyVoltage, SUPPLY_VQMMC, SDHCI_PLATFORM_SIGNAL_3V3_UV, 0);
    ask18 = __FindSupply(EventSupplyVoltage, SUPPLY_VQMMC, SDHCI_PLATFORM_SIGNAL_1V8_UV, 0);
    assert(ask33 >= 0 && ask18 > ask33);
    assert(__Count(EventSupplyState, 0) == 0);
    assert(g_platform.Signal == SDHCIPlatformSignal1V8);
    assert(g_controller.Host.Limits.SignalVoltages == SD_HOST_SIGNAL_180);
    assert(g_controller.Bus.Signal == SDBusSignal330);
    assert(__LoadRegister(SDHCI_HOST_CONTROL2, 2) == 0);
    assert(strstr(g_log, "vqmmc cannot give 3.3 V, the slot signals at 1.8 V") != NULL);

    // Power on selects 1.8 V again, then the 1.8 V bit, then vmmc, then bus
    // power.
    mark = g_eventCount;
    assert(__SetPower(SDBusPowerOn) == OS_EOK);
    assert(__Count(EventSupplyVoltage, mark) == 1);
    ask18 = __FindSupply(EventSupplyVoltage, SUPPLY_VQMMC, SDHCI_PLATFORM_SIGNAL_1V8_UV, mark);
    bit = __Find(EventWrite, SDHCI_AUTO_CMD_STATUS, ANY_VALUE, (uint32_t)ask18);
    vmmcOn = __FindSupply(EventSupplyState, SUPPLY_VMMC, 1, mark);
    busOn = __FindPowerWrite(true, mark);
    assert(ask18 >= 0 && bit > ask18 && vmmcOn > bit && busOn > vmmcOn);
    assert(__LoadRegister(SDHCI_HOST_CONTROL2, 2) == SDHCI_HOST_CONTROL2_1V8_ENABLE);
    assert(g_controller.Bus.Signal == SDBusSignal180);

    // The choice is kept: the next power on asks for 1.8 V only, and a full
    // reset puts the bit back.
    mark = g_eventCount;
    __PowerCycle();
    assert(__Count(EventSupplyVoltage, mark) == 1);
    assert(__FindSupply(EventSupplyVoltage, SUPPLY_VQMMC, SDHCI_PLATFORM_SIGNAL_1V8_UV, mark) >= 0);
    assert(__LogCount("the slot signals at 1.8 V") == 1);
    assert(SDHCIBusReset(&g_controller) == OS_EOK);
    assert(__LoadRegister(SDHCI_HOST_CONTROL2, 2) == SDHCI_HOST_CONTROL2_1V8_ENABLE);
    __Destroy();

    // The board rules out 1.8 V ("no-1-8-v"): controller setup fails, and
    // vmmc is never switched.
    __ConfigureBoard(BOARD_CAPABILITIES);
    g_configuration.Voltages = SD_FIRMWARE_SIGNAL_3V3;
    g_vqmmcFixedMicrovolts = SDHCI_PLATFORM_SIGNAL_1V8_UV;
    assert(__SetupPlatform() == OS_ENOTSUPPORTED);
    assert(__Count(EventSupplyVoltage, 0) == 1 && __Count(EventSupplyState, 0) == 0);
    assert(strstr(g_log, "vqmmc cannot give 3.3 V and the board rules out 1.8 V") != NULL);
    assert(g_platform.Signal == SDHCIPlatformSignalNotChosen);
    __Destroy();
    assert(__Count(EventSupplyState, 0) == 0);

    // No "vqmmc": 3.3 V, nothing is asked, and the bit stays clear.
    __ConfigureBoard(BOARD_CAPABILITIES);
    g_configuration.Supplies = SD_FIRMWARE_SUPPLY_VMMC;
    assert(__SetupPlatform() == OS_EOK);
    assert(g_controller.Host.Limits.SignalVoltages == SD_HOST_SIGNAL_330);
    __PowerCycle();
    assert(__Count(EventSupplyVoltage, 0) == 0);
    assert(g_platform.Signal == SDHCIPlatformSignal3V3);
    assert((__LoadRegister(SDHCI_HOST_CONTROL2, 2) & SDHCI_HOST_CONTROL2_1V8_ENABLE) == 0);
    __Destroy();
    printf("Platform signaling voltage passed\n");
}

// The voltage switch of an SD card, as the card layer asks for it after
// CMD11: SetBus with the card clock stopped, power on and 1.8 V.
static oserr_t
__SwitchLines(void)
{
    SDBusSettings_t settings = {
        .ClockHz = 0,
        .Width = SDBusWidth1,
        .Timing = SDBusTimingDefault,
        .Power = SDBusPowerOn,
        .Device = SDBusDeviceSd,
        .Signal = SDBusSignal180
    };
    uint32_t        clockHz = 0;

    return SDHCIBusSet(&g_controller, &settings, &clockHz);
}

// The voltage requests on vqmmc from event start on, in order, into
// microvolts. Returns how many there were.
static uint32_t
__VoltageRequests(
    _In_  uint32_t start,
    _Out_ uint32_t microvolts[8])
{
    uint32_t count = 0;
    uint32_t i;

    for (i = start; i < g_eventCount; i++) {
        if (g_events[i].Kind == EventSupplyVoltage) {
            assert(g_events[i].Offset == SUPPLY_VQMMC && count < 8);
            microvolts[count++] = g_events[i].Value;
        }
    }
    return count;
}

// Whether the slot can switch to 1.8 V (SDHCI_BOARD_SIGNAL_SWITCH), for each
// condition on its own, and the requests on vqmmc that find it out.
static void
__TestSignalSwitch(void)
{
    uint32_t requests[8];
    int      lastRequest = -1;
    int      firstWrite = -1;
    uint32_t i;

    // Raspberry Pi 4: vqmmc gives 3.3 V and 1.8 V. Controller setup asks
    // for 3.3 V, then 1.8 V, then 3.3 V again, all before the first full
    // reset and with vmmc never switched. The board values carry the flag,
    // and the engine lists both voltages with the host's SD UHS-I timings.
    __ConfigureBoard(BOARD_CAPABILITIES);
    assert(__SetupPlatform() == OS_EOK);
    assert(__VoltageRequests(0, requests) == 3);
    assert(requests[0] == SDHCI_PLATFORM_SIGNAL_3V3_UV);
    assert(requests[1] == SDHCI_PLATFORM_SIGNAL_1V8_UV);
    assert(requests[2] == SDHCI_PLATFORM_SIGNAL_3V3_UV);
    for (i = 0; i < g_eventCount; i++) {
        if (g_events[i].Kind == EventSupplyVoltage) {
            lastRequest = (int)i;
        }
        if (g_events[i].Kind == EventWrite && firstWrite < 0) {
            firstWrite = (int)i;
        }
    }
    assert(lastRequest >= 0 && firstWrite > lastRequest);
    assert(__Count(EventSupplyState, 0) == 0);
    assert(g_platform.Signal == SDHCIPlatformSignal3V3 && g_platform.CanSwitchTo1V8);
    assert((g_controller.BoardValues.Flags & SDHCI_BOARD_SIGNAL_SWITCH) != 0);
    assert(g_controller.Host.Limits.SignalVoltages == (SD_HOST_SIGNAL_330 | SD_HOST_SIGNAL_180));
    assert((g_controller.Host.Limits.Timings & SD_HOST_TIMINGS_SD_UHS) ==
        (SD_HOST_TIMING_SD_SDR12 | SD_HOST_TIMING_SD_SDR25 | SD_HOST_TIMING_SD_SDR50 | SD_HOST_TIMING_SD_DDR50));
    assert(strstr(g_log, "hs400es no, 1v8 yes") != NULL);
    assert(__LogCount("vqmmc gives 3.3 V, the slot signals at 3.3 V") == 1);
    assert(__LogCount("vqmmc can also give 1.8 V, an SD card may switch the slot to 1.8 V") == 1);
    assert(strstr(g_log, "SD UHS-I available at 3.3 V and 1.8 V, timings SDR12 SDR25 SDR50 DDR50, "
        "tuning at SDR50 DDR50") != NULL);
    __Destroy();

    // No vqmmc: nothing is asked, and the slot cannot switch.
    __ConfigureBoard(BOARD_CAPABILITIES);
    g_configuration.Supplies = SD_FIRMWARE_SUPPLY_VMMC;
    assert(__SetupPlatform() == OS_EOK);
    assert(__Count(EventSupplyVoltage, 0) == 0);
    assert(!g_platform.CanSwitchTo1V8);
    assert((g_controller.BoardValues.Flags & SDHCI_BOARD_SIGNAL_SWITCH) == 0);
    assert(g_controller.Host.Limits.SignalVoltages == SD_HOST_SIGNAL_330);
    assert((g_controller.Host.Limits.Timings & SD_HOST_TIMINGS_SD_UHS) == 0);
    __Destroy();

    // "no-1-8-v": 3.3 V only, and vqmmc is never asked for 1.8 V.
    __ConfigureBoard(BOARD_CAPABILITIES);
    g_configuration.Voltages = SD_FIRMWARE_SIGNAL_3V3;
    assert(__SetupPlatform() == OS_EOK);
    assert(__VoltageRequests(0, requests) == 1 && requests[0] == SDHCI_PLATFORM_SIGNAL_3V3_UV);
    assert(!g_platform.CanSwitchTo1V8);
    assert((g_controller.BoardValues.Flags & SDHCI_BOARD_SIGNAL_SWITCH) == 0);
    assert(g_controller.Host.Limits.SignalVoltages == SD_HOST_SIGNAL_330);
    assert(strstr(g_log, "hs400es no, 1v8 no") != NULL);
    assert(strstr(g_log, "can also give 1.8 V") == NULL && strstr(g_log, "cannot give 1.8 V") == NULL);
    __Destroy();

    // vqmmc fixed at 3.3 V: 1.8 V is refused with OS_ENOTSUPPORTED, which is
    // no error. Nothing more is asked, and setup goes on at 3.3 V.
    __ConfigureBoard(BOARD_CAPABILITIES);
    g_vqmmcFixedMicrovolts = SDHCI_PLATFORM_SIGNAL_3V3_UV;
    assert(__SetupPlatform() == OS_EOK);
    assert(__VoltageRequests(0, requests) == 2);
    assert(requests[0] == SDHCI_PLATFORM_SIGNAL_3V3_UV && requests[1] == SDHCI_PLATFORM_SIGNAL_1V8_UV);
    assert(g_platform.Signal == SDHCIPlatformSignal3V3 && !g_platform.CanSwitchTo1V8);
    assert((g_controller.BoardValues.Flags & SDHCI_BOARD_SIGNAL_SWITCH) == 0);
    assert(g_controller.Host.Limits.SignalVoltages == SD_HOST_SIGNAL_330);
    assert(__LogCount("vqmmc cannot give 1.8 V, the slot stays at 3.3 V") == 1);
    assert(g_logLevelLines[OSSYSLOGLEVEL_ERROR] == 0);
    __Destroy();

    // vqmmc fixed at 1.8 V: the slot signals at 1.8 V from power on, so it
    // has nothing to switch.
    __ConfigureBoard(BOARD_CAPABILITIES);
    g_vqmmcFixedMicrovolts = SDHCI_PLATFORM_SIGNAL_1V8_UV;
    assert(__SetupPlatform() == OS_EOK);
    assert(__VoltageRequests(0, requests) == 2);
    assert(requests[0] == SDHCI_PLATFORM_SIGNAL_3V3_UV && requests[1] == SDHCI_PLATFORM_SIGNAL_1V8_UV);
    assert(g_platform.Signal == SDHCIPlatformSignal1V8 && !g_platform.CanSwitchTo1V8);
    assert((g_controller.BoardValues.Flags & SDHCI_BOARD_SIGNAL_SWITCH) == 0);
    assert(g_controller.Host.Limits.SignalVoltages == SD_HOST_SIGNAL_180);
    __Destroy();

    // The 1.8 V request fails with another error: setup fails with it, no
    // voltage is chosen and vmmc is never switched.
    __ConfigureBoard(BOARD_CAPABILITIES);
    g_platformFail = PlatformFailVoltage1V8;
    assert(__SetupPlatform() == OS_EDEVFAULT);
    assert(__VoltageRequests(0, requests) == 2);
    assert(g_platform.Signal == SDHCIPlatformSignalNotChosen && !g_platform.CanSwitchTo1V8);
    assert(strstr(g_log, "selecting 1800000 uV on vqmmc failed: ") != NULL);
    assert(__Count(EventDmaOpen, 0) == 0);
    g_platformFail = PlatformFailNone;
    __Destroy();
    assert(__Count(EventSupplyState, 0) == 0);

    // vqmmc does not go back to 3.3 V: setup fails with that error.
    __ConfigureBoard(BOARD_CAPABILITIES);
    g_platformFail = PlatformFailVoltageBack;
    assert(__SetupPlatform() == OS_ETIMEOUT);
    assert(__VoltageRequests(0, requests) == 3);
    assert(g_platform.Signal == SDHCIPlatformSignalNotChosen && !g_platform.CanSwitchTo1V8);
    assert(strstr(g_log, "selecting 3300000 uV on vqmmc failed: ") != NULL);
    assert(strstr(g_log, "can also give 1.8 V") == NULL);
    assert(__Count(EventDmaOpen, 0) == 0);
    g_platformFail = PlatformFailNone;
    __Destroy();
    assert(__Count(EventSupplyState, 0) == 0);
    printf("Platform signal switch passed\n");
}

// The hook that moves vqmmc to 1.8 V for an SD card's voltage switch, and
// 3.3 V again at the next card power on.
static void
__TestSwitchSignalTo180(void)
{
    uint32_t requests[8];
    uint32_t mark;
    int      ask18;
    int      bit;
    int      ask33;
    int      vmmcOn;

    // The switch asks vqmmc for 1.8 V once, before the 1.8 V bit goes into
    // host control 2 (the word at 0x3C on this host). vmmc stays on.
    __ConfigureBoard(BOARD_CAPABILITIES);
    assert(__SetupPlatform() == OS_EOK);
    assert(__SetPower(SDBusPowerOn) == OS_EOK);
    mark = g_eventCount;
    assert(__SwitchLines() == OS_EOK);
    assert(__VoltageRequests(mark, requests) == 1 && requests[0] == SDHCI_PLATFORM_SIGNAL_1V8_UV);
    ask18 = __FindSupply(EventSupplyVoltage, SUPPLY_VQMMC, SDHCI_PLATFORM_SIGNAL_1V8_UV, mark);
    bit = __Find(EventWrite, SDHCI_AUTO_CMD_STATUS, ANY_VALUE, (uint32_t)ask18);
    assert(ask18 >= 0 && bit > ask18);
    assert(__LoadRegister(SDHCI_HOST_CONTROL2, 2) == SDHCI_HOST_CONTROL2_1V8_ENABLE);
    assert(__Count(EventSupplyState, mark) == 0);
    assert(g_controller.Bus.Signal == SDBusSignal180);

    // Power off, then on: vqmmc goes back to 3.3 V before vmmc comes on, and
    // host control 2 has no 1.8 V bit.
    assert(__SetPower(SDBusPowerOff) == OS_EOK);
    mark = g_eventCount;
    assert(__SetPower(SDBusPowerOn) == OS_EOK);
    assert(__VoltageRequests(mark, requests) == 1 && requests[0] == SDHCI_PLATFORM_SIGNAL_3V3_UV);
    ask33 = __FindSupply(EventSupplyVoltage, SUPPLY_VQMMC, SDHCI_PLATFORM_SIGNAL_3V3_UV, mark);
    vmmcOn = __FindSupply(EventSupplyState, SUPPLY_VMMC, 1, mark);
    assert(ask33 >= 0 && vmmcOn > ask33);
    assert(g_vqmmcMicrovolts == SDHCI_PLATFORM_SIGNAL_3V3_UV);
    assert((__LoadRegister(SDHCI_HOST_CONTROL2, 2) & SDHCI_HOST_CONTROL2_1V8_ENABLE) == 0);
    assert(g_controller.Bus.Signal == SDBusSignal330);
    __Destroy();

    // vqmmc fails to give 1.8 V: the switch fails with that error, and the
    // 1.8 V bit is not written. The hook logs the failure.
    __ConfigureBoard(BOARD_CAPABILITIES);
    assert(__SetupPlatform() == OS_EOK);
    assert(__SetPower(SDBusPowerOn) == OS_EOK);
    g_platformFail = PlatformFailVoltage1V8;
    mark = g_eventCount;
    assert(__SwitchLines() == OS_EDEVFAULT);
    assert(__VoltageRequests(mark, requests) == 1 && requests[0] == SDHCI_PLATFORM_SIGNAL_1V8_UV);
    assert(__Find(EventWrite, SDHCI_AUTO_CMD_STATUS, ANY_VALUE, mark) < 0);
    assert(__LogCount("selecting 1800000 uV on vqmmc failed: ") == 1);
    g_platformFail = PlatformFailNone;
    __Destroy();

    // A slot that cannot switch refuses the hook without a supply request.
    // The engine never calls it there, so this is a fault in the module.
    __ConfigureBoard(BOARD_CAPABILITIES);
    g_vqmmcFixedMicrovolts = SDHCI_PLATFORM_SIGNAL_3V3_UV;
    assert(__SetupPlatform() == OS_EOK);
    mark = g_eventCount;
    assert(g_sdhciPlatformBoard.SwitchSignalTo180(&g_controller) == OS_EPROTOCOL);
    assert(__Count(EventSupplyVoltage, mark) == 0);
    assert(strstr(g_log, "asked to switch the lines to 1.8 V, but vqmmc cannot switch") != NULL);
    __Destroy();
    printf("Platform switch to 1.8 V passed\n");
}

// Capabilities 1 of the Compute Module 5 host, as its log of 2026-11-27
// reads it: SDR50, SDR104 and DDR50.
#define CM5_CAPABILITIES1 0x8000A527U

// The timing properties of the Compute Module 5 node in the bundled trees.
#define CM5_TIMINGS (SD_FIRMWARE_TIMING_MMC_HS200_1V8 | SD_FIRMWARE_TIMING_MMC_HS400_1V8 | \
                     SD_FIRMWARE_TIMING_MMC_HS400_STROBE)

// The Compute Module 5 slot as deviced describes it with the bundled tree:
// the BCM2712 host with "host" and "cfg" ranges, eight lines, "broken-cd",
// "mmc-hs200-1_8v", "mmc-hs400-1_8v", "mmc-hs400-enhanced-strobe", a fixed
// 200 MHz clock and a fixed 1.8 V "vqmmc".
static void
__ConfigureComputeModule5(void)
{
    static const char compatibles[] = "brcm,bcm2712-sdhci\0brcm,sdhci-brcmstb";

    // No 1.8 V bus power bit: the module's card supply is a fixed 3.3 V
    // regulator, and its lines still signal at 1.8 V.
    __ConfigureBoard(SDHCI_CAPS_ADMA2 | SDHCI_CAPS_HIGH_SPEED | SDHCI_CAPS_VOLTAGE_330 |
        SDHCI_CAPS_8BIT | (200U << SDHCI_CAPS_BASE_CLOCK_SHIFT));
    __StoreRegister(SDHCI_CAPABILITIES1, 4, CM5_CAPABILITIES1);
    g_configuration.Timings = CM5_TIMINGS;
    __AddBar(0, 0x260, true);
    __AddBar(1, 0x200, true);
    g_configWindowId = BAR_ID_BASE + 1;
    g_wordAccessOnly = false;
    __SetCompatibles(compatibles, sizeof(compatibles));
    g_platformDevice.RegisterCount = 2;
    g_platformDevice.Registers[0].Base = 0x1000fff000ULL;
    g_platformDevice.Registers[0].Length = 0x260;
    g_platformDevice.Registers[1].Base = 0x1000fff400ULL;
    g_platformDevice.Registers[1].Length = 0x200;
    g_configuration.BusWidth = 8;
    g_nodeRegisters = NodeRegistersHostCfg;
    g_vqmmcFixedMicrovolts = SDHCI_PLATFORM_SIGNAL_1V8_UV;
    g_clockRateHz = CLOCK_200M;
    g_expectedVariant = &g_sdhciBcm2712Variant;
}

static void
__TestComputeModule5(void)
{
    // Setup takes the "cfg" range as the config window and forces card
    // presence for "broken-cd".
    __ConfigureComputeModule5();
    assert(__SetupPlatform() == OS_EOK);
    assert(__Find(EventAcquire, 0, BAR_ID_BASE + 1, 0) > __Find(EventAcquire, 0, BAR_ID_BASE, 0));
    assert(strstr(g_log, "config registers are device resource 1") != NULL);
    assert(__LoadConfig(SDHCI_BCM2712_CFG_CTRL) == SDHCI_BCM2712_CFG_CTRL_SDCD_TEST_EN);
    assert(g_controller.Host.Limits.BusWidths == (SD_HOST_BUS_WIDTH_1 | SD_HOST_BUS_WIDTH_4 | SD_HOST_BUS_WIDTH_8));
    assert(strstr(g_log, "differ") == NULL);

    // "mmc-hs200-1_8v" allows HS200, and with SDR104 and the slot at 1.8 V
    // the engine lists it. "mmc-hs400-1_8v" with "mmc-hs400-enhanced-strobe"
    // allows HS400 with enhanced strobe, and the BCM2712 variant, eight lines
    // and 1.8 V let the engine list it too. The variant selects its delay
    // line clock.
    assert(strstr(g_log, "SD config: memory slot, 8 lines, max none, removable, cd polling, wp host, "
        "supplies vmmc vqmmc, host reg 0, hs200 yes, hs400es yes") != NULL);
    assert(g_controller.BoardValues.Flags ==
        (SDHCI_BOARD_BROKEN_CARD_DETECT | SDHCI_BOARD_MMC_HS200 | SDHCI_BOARD_MMC_HS400_ES));
    assert((g_controller.Host.Limits.Timings & SD_HOST_TIMING_MMC_HS200) != 0);
    assert((g_controller.Host.Limits.Timings & SD_HOST_TIMING_MMC_HS400_ES) != 0);
    assert(strstr(g_log, "MMC HS400 with enhanced strobe available") != NULL);
    assert(g_controller.Host.Limits.SignalVoltages == SD_HOST_SIGNAL_180);
    assert(__LoadConfig(SDHCI_BCM2712_CFG_MAX_50MHZ_MODE) == SDHCI_BCM2712_CFG_MAX_50MHZ_MODE_STRAP_OVERRIDE);

    // Card power on signals at 1.8 V, and the pins start in SD mode.
    assert(__SetPower(SDBusPowerOn) == OS_EOK);
    assert(__LoadRegister(SDHCI_HOST_CONTROL2, 2) == SDHCI_HOST_CONTROL2_1V8_ENABLE);
    assert(__LoadConfig(SDHCI_BCM2712_CFG_PIN_SEL) == SDHCI_BCM2712_CFG_PIN_SEL_SD);
    __Destroy();
    assert(!g_configAcquired);

    // A node without "reg-names" names no "cfg" range: setup fails before
    // the first register read.
    __ConfigureComputeModule5();
    g_nodeRegisters = NodeRegistersOne;
    assert(__SetupPlatform() == OS_ENOENT);
    assert(strstr(g_log, "the firmware node names no \"cfg\" register range") != NULL);
    assert(__Count(EventRead, 0) == 0 && !g_configAcquired);
    __Destroy();
    printf("Platform Compute Module 5 passed\n");
}

static void
__TestHs200(void)
{
    // The Compute Module 5 node without "mmc-hs200-1_8v": the board does not
    // allow HS200, although the host lists SDR104 and the slot signals at
    // 1.8 V. The delay line clock is left alone.
    __ConfigureComputeModule5();
    g_configuration.Timings = 0;
    assert(__SetupPlatform() == OS_EOK);
    assert(strstr(g_log, "host reg 0, hs200 no, hs400es no") != NULL);
    assert(g_controller.BoardValues.Flags == SDHCI_BOARD_BROKEN_CARD_DETECT);
    assert((g_controller.Host.Limits.Timings & SD_HOST_TIMING_MMC_HS200) == 0);
    assert(strstr(g_log, "no MMC HS200, the platform board does not allow it") != NULL);
    assert(__LoadConfig(SDHCI_BCM2712_CFG_MAX_50MHZ_MODE) == 0);
    __Destroy();

    // "mmc-hs200-1_8v" next to "no-1-8-v" on a Raspberry Pi 4 slot, whose
    // "vqmmc" gives 3.3 V: the lines may not run at 1.8 V, so the board does
    // not allow HS200.
    __ConfigureBoard(BOARD_CAPABILITIES);
    g_configuration.Timings = SD_FIRMWARE_TIMING_MMC_HS200_1V8;
    g_configuration.Voltages = SD_FIRMWARE_SIGNAL_3V3;
    assert(__SetupPlatform() == OS_EOK);
    assert(strstr(g_log, "host reg 0, hs200 no") != NULL);
    assert((g_controller.BoardValues.Flags & SDHCI_BOARD_MMC_HS200) == 0);
    __Destroy();

    // The same slot without "no-1-8-v": the board allows HS200 and says so,
    // and the engine still leaves it out, because this host does not list
    // SDR104 and the slot signals at 3.3 V.
    __ConfigureBoard(BOARD_CAPABILITIES);
    g_configuration.Timings = SD_FIRMWARE_TIMING_MMC_HS200_1V8;
    assert(__SetupPlatform() == OS_EOK);
    assert(strstr(g_log, "host reg 0, hs200 yes") != NULL);
    assert((g_controller.BoardValues.Flags & SDHCI_BOARD_MMC_HS200) != 0);
    assert((g_controller.Host.Limits.Timings & SD_HOST_TIMING_MMC_HS200) == 0);
    assert(strstr(g_log, "no MMC HS200, the host does not list SDR104") != NULL);
    __Destroy();
    printf("Platform HS200 passed\n");
}

static void
__TestHs400Es(void)
{
    // The Compute Module 5 node with "mmc-hs400-1_8v" but without
    // "mmc-hs400-enhanced-strobe": plain HS400 is not in the engine, so the
    // board allows nothing new. The delay line clock is still selected for
    // HS200.
    __ConfigureComputeModule5();
    g_configuration.Timings = SD_FIRMWARE_TIMING_MMC_HS200_1V8 | SD_FIRMWARE_TIMING_MMC_HS400_1V8;
    assert(__SetupPlatform() == OS_EOK);
    assert(strstr(g_log, "host reg 0, hs200 yes, hs400es no") != NULL);
    assert(g_controller.BoardValues.Flags == (SDHCI_BOARD_BROKEN_CARD_DETECT | SDHCI_BOARD_MMC_HS200));
    assert((g_controller.Host.Limits.Timings & SD_HOST_TIMING_MMC_HS400_ES) == 0);
    assert(strstr(g_log, "no MMC HS400 with enhanced strobe, the platform board does not allow it") != NULL);
    assert(__LoadConfig(SDHCI_BCM2712_CFG_MAX_50MHZ_MODE) == SDHCI_BCM2712_CFG_MAX_50MHZ_MODE_STRAP_OVERRIDE);
    __Destroy();

    // "mmc-hs400-enhanced-strobe" alone does not say that the board carries
    // HS400 at 1.8 V.
    __ConfigureComputeModule5();
    g_configuration.Timings = SD_FIRMWARE_TIMING_MMC_HS400_STROBE;
    assert(__SetupPlatform() == OS_EOK);
    assert(strstr(g_log, "host reg 0, hs200 no, hs400es no") != NULL);
    assert(g_controller.BoardValues.Flags == SDHCI_BOARD_BROKEN_CARD_DETECT);
    assert(__LoadConfig(SDHCI_BCM2712_CFG_MAX_50MHZ_MODE) == 0);
    __Destroy();

    // Both properties without "mmc-hs200-1_8v": HS400 with enhanced strobe
    // is listed and HS200 is not. The delay line clock is selected for it.
    __ConfigureComputeModule5();
    g_configuration.Timings = SD_FIRMWARE_TIMING_MMC_HS400_1V8 | SD_FIRMWARE_TIMING_MMC_HS400_STROBE;
    assert(__SetupPlatform() == OS_EOK);
    assert(strstr(g_log, "host reg 0, hs200 no, hs400es yes") != NULL);
    assert(g_controller.BoardValues.Flags == (SDHCI_BOARD_BROKEN_CARD_DETECT | SDHCI_BOARD_MMC_HS400_ES));
    assert((g_controller.Host.Limits.Timings & SD_HOST_TIMING_MMC_HS400_ES) != 0);
    assert((g_controller.Host.Limits.Timings & SD_HOST_TIMING_MMC_HS200) == 0);
    assert(__LoadConfig(SDHCI_BCM2712_CFG_MAX_50MHZ_MODE) == SDHCI_BCM2712_CFG_MAX_50MHZ_MODE_STRAP_OVERRIDE);
    __Destroy();

    // Both properties next to "no-1-8-v" on a Raspberry Pi 4 slot: the
    // lines may not run at 1.8 V, so the board does not allow the timing.
    __ConfigureBoard(BOARD_CAPABILITIES);
    g_configuration.Timings = SD_FIRMWARE_TIMING_MMC_HS400_1V8 | SD_FIRMWARE_TIMING_MMC_HS400_STROBE;
    g_configuration.Voltages = SD_FIRMWARE_SIGNAL_3V3;
    assert(__SetupPlatform() == OS_EOK);
    assert(strstr(g_log, "host reg 0, hs200 no, hs400es no") != NULL);
    assert((g_controller.BoardValues.Flags & SDHCI_BOARD_MMC_HS400_ES) == 0);
    __Destroy();

    // The same slot without "no-1-8-v": the board allows the timing and says
    // so, and the engine still leaves it out, because the BCM2711 variant
    // has no strobe switch.
    __ConfigureBoard(BOARD_CAPABILITIES);
    g_configuration.Timings = SD_FIRMWARE_TIMING_MMC_HS400_1V8 | SD_FIRMWARE_TIMING_MMC_HS400_STROBE;
    assert(__SetupPlatform() == OS_EOK);
    assert(strstr(g_log, "host reg 0, hs200 no, hs400es yes") != NULL);
    assert((g_controller.BoardValues.Flags & SDHCI_BOARD_MMC_HS400_ES) != 0);
    assert((g_controller.Host.Limits.Timings & SD_HOST_TIMING_MMC_HS400_ES) == 0);
    assert(strstr(g_log, "no MMC HS400 with enhanced strobe, the bcm2711 variant cannot sample with the strobe") !=
        NULL);
    __Destroy();
    printf("Platform HS400 with enhanced strobe passed\n");
}

static void
__TestRejectedHost(void)
{
    uint32_t mark;

    // QEMU's EMMC2 model has no ADMA2. Setup stops after the capabilities,
    // and teardown sends no supply request, because card power was never
    // asked for. The clock was read once, at the capabilities.
    __ConfigureBoard(BOARD_CAPABILITIES & ~SDHCI_CAPS_ADMA2);
    assert(__SetupPlatform() == OS_ENOTSUPPORTED);
    assert(strstr(g_log, "host has no ADMA2") != NULL);
    mark = g_eventCount;
    __Destroy();
    assert(__Count(EventSupplyState, 0) == 0 && __Count(EventSupplyVoltage, 0) == 0);
    assert(__Count(EventStop, mark) == 1 && __Count(EventRelease, mark) == 1);
    printf("Platform rejected host passed\n");
}

int
main(void)
{
    __TestCallOrder();
    __TestLeftAlone();
    __TestSupplies();
    __TestFailures();
    __TestBoardValues();
    __TestRegisterRanges();
    __TestBaseClock();
    __TestSignalVoltage();
    __TestSignalSwitch();
    __TestSwitchSignalTo180();
    __TestComputeModule5();
    __TestHs200();
    __TestHs400Es();
    __TestRejectedHost();
    printf("SDHCI platform tests passed\n");
    return 0;
}
