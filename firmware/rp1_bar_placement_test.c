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
 * Host test of BAR placement for RP1 on a bundled Raspberry Pi 5 or Compute
 * Module 5 tree. It runs the real BAR assigner (bus/pci/bar-assignment.c)
 * and the real RP1 child enumeration (firmware/boards/rp1.c) one after the
 * other.
 *
 * Why this matters: the firmware resets the PCIe controller in front of RP1
 * before the kernel starts (pciex4_reset=1), leaving RP1's BARs either at 0 or
 * holding their 0xffffffff size masks (0xffffc000, 0xffc00000 and 0xffff0000,
 * which extend past BCM2712's 0xfffffffc outbound window).
 * deviced must place them. The "ranges" of the rp1 node map RP1's
 * peripherals to PCI bus address 0, 0x410000 bytes long. That only matches
 * BAR1 (4 MiB) at bus address 0 with BAR2 (64 KiB) right after it, which is
 * where Linux places them. Each RP1 child must lie inside an assigned BAR, so
 * with any other layout no child is found, and with it RP1 UART0, the serial
 * port of a normal build on GPIO 14 and 15.
 *
 * The PCI configuration space is a model: the root port on bus 0 and RP1 on
 * bus 1. The root port forwards memory the way __BcmBridgeWindow in
 * bus/pci/hosts/broadcom/bcm.c programs it.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <threads.h>
static int __TestSleep(const struct timespec*, struct timespec*);
#define thrd_sleep __TestSleep
#include "../../services/deviced/firmware/tree/decode-log.c"
#include "../../services/deviced/firmware/tree/reader.c"
#include "../../services/deviced/firmware/tree/tree.c"
#include "../../services/deviced/firmware/tree/resources.c"
#include "../../services/deviced/firmware/tree/shared-tree.c"
#include "../../services/deviced/firmware/tree/node.c"
#include "../../services/deviced/firmware/bindings/gic.c"
#include "../../services/deviced/firmware/bindings/pci.c"
#include "../../services/deviced/firmware/boards/bcm.c"
#include "../../services/deviced/firmware/boards/rp1.c"
#include "../../services/deviced/bus/pci/bars.c"
#include "../../services/deviced/bus/pci/bar-assignment.c"
#include "../../services/deviced/bus/pci/bar-placement.c"
#include "../../services/deviced/bus/pci/bridge-windows.c"
#include "../../services/deviced/bus/pci/firmware-setup.c"
#include "pci_kept_out_stub.inc"
#include "../../services/deviced/bus/pci/config.c"
#include "../../librt/libds/list.c"

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

// The RP1 PCIe host in the BCM2712 trees.
#define RP1_HOST_PATH "/axi/pcie@1000120000"

// RP1's BAR sizes, as RP1 reports them when its BARs are probed.
#define RP1_BAR0_SIZE 0x4000ULL
#define RP1_BAR1_SIZE 0x400000ULL
#define RP1_BAR2_SIZE 0x10000ULL

// Configuration space words of the modelled functions, by bus number: the
// root port is on bus 0 and RP1 on bus 1. Both are slot 0, function 0.
#define ROOT_PORT 0
#define RP1       1
static uint32_t g_config[2][64];

#define PCI_AML_CONFIG g_config
#include "pci_aml_model.inc"

static uint8_t*
__AmlCommand(
    _In_ unsigned int index)
{
    return index <= RP1 ? (uint8_t*)&g_config[index][PCI_COMMAND_OFFSET / 4] : NULL;
}

// The root port forwards bus addresses 0 to 0xffffffff, the range that
// __BcmBridgeWindow programs from the non-prefetchable window of the tree
// (base bits 15:4 are 0, limit bits 31:20 are 0xfff).
#define ROOT_PORT_MEMORY_WINDOW 0xfff00000U

// The register at which RP1 UART0 must end up: the tree's 0xc0_40030000 is
// bus address 0x30000, which the host window maps at CPU 0x1f_00000000.
#define RP1_UART0_CPU_ADDRESS 0x1f00030000ULL

// Set RP1_BAR_TEST_LOG in the environment to see deviced's log lines.
void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format,
    ...)
{
    va_list arguments;

    (void)level;
    if (getenv("RP1_BAR_TEST_LOG") == NULL) {
        return;
    }
    va_start(arguments, format);
    vprintf(format, arguments);
    va_end(arguments);
    printf("\n");
}

static int
__TestSleep(
    _In_  const struct timespec* interval,
    _Out_ struct timespec*       remaining)
{
    (void)interval;
    (void)remaining;
    return 0;
}

void spinlock_init(spinlock_t* lock) { (void)lock; }
void spinlock_acquire(spinlock_t* lock) { (void)lock; }
void spinlock_release(spinlock_t* lock) { (void)lock; }

static size_t
__ConfigRead(
    _In_ PciHost_t*   host,
    _In_ unsigned int bus,
    _In_ unsigned int slot,
    _In_ unsigned int function,
    _In_ size_t       reg,
    _In_ size_t       width)
{
    (void)host;
    __AmlAccess();
    CHECK(bus <= RP1 && slot == 0 && function == 0 && reg + width <= sizeof(g_config[0]));
    return (g_config[bus][reg / 4] >> ((reg & 3) * 8)) & (width == 2 ? 0xffff : UINT32_MAX);
}

static void
__ConfigWrite(
    _In_ PciHost_t*   host,
    _In_ unsigned int bus,
    _In_ unsigned int slot,
    _In_ unsigned int function,
    _In_ size_t       reg,
    _In_ size_t       value,
    _In_ size_t       width)
{
    (void)host;
    __AmlAccess();
    __AmlCheckWrite();
    CHECK(bus <= RP1 && slot == 0 && function == 0 && reg + width <= sizeof(g_config[0]));
    if (width == 2) {
        uint32_t shift = (reg & 3) * 8;
        g_config[bus][reg / 4] = (g_config[bus][reg / 4] & ~(0xffffU << shift)) | ((uint32_t)value << shift);
    } else {
        g_config[bus][reg / 4] = (uint32_t)value;
    }
}

static const struct PciHostOperations g_operations = {
    .Read = __ConfigRead,
    .Write = __ConfigWrite
};

/** @brief The modelled host: the RP1 PCIe host, its root port and RP1. */
struct __Host {
    struct FdtPciHost       Firmware;
    int                     Found;
    struct PciAddressWindow Windows[16];
    PciHost_t               Host;
    PciDevice_t             Root;
    PciDevice_t             RootPort;
    PciDevice_t             Rp1;
};

static void
__FindRp1Host(
    _In_    const struct FdtPciHost* host,
    _InOut_ void*                    context)
{
    struct __Host*             model = context;
    const struct FdtResources* node = FdtTreeFindPath(host->Tree, RP1_HOST_PATH, strlen(RP1_HOST_PATH));

    if (node != NULL && node->NodeOffset == host->NodeOffset) {
        model->Firmware = *host;
        model->Found = 1;
    }
}

// Copies the host windows the way PciHostLoadDtWindows in
// bus/pci/host-windows.c does, which also sets the policy that lets deviced
// place BARs.
static void
__LoadWindows(
    _InOut_ struct __Host* model)
{
    CHECK(model->Firmware.WindowCount > 0 && model->Firmware.WindowCount <= 16);
    for (uint32_t i = 0; i < model->Firmware.WindowCount; i++) {
        model->Windows[i] = (struct PciAddressWindow) {
            .Space = model->Firmware.Windows[i].Space,
            .Attributes = model->Firmware.Windows[i].Attributes & PCI_WINDOW_PREFETCHABLE,
            .BusBase = model->Firmware.Windows[i].BusBase,
            .PhysicalBase = model->Firmware.Windows[i].PhysicalBase,
            .Length = model->Firmware.Windows[i].Length
        };
    }
    model->Host.Resources.Windows = model->Windows;
    model->Host.Resources.Count = model->Firmware.WindowCount;
    model->Host.Resources.Policy = PciHostWindowsAssignable;
}

// Builds the host as deviced has it after a scan that followed the
// firmware's PCIe reset: every RP1 BAR reads 0, and decoding is off.
static void
__BuildHost(
    _Out_ struct __Host*  model,
    _In_  struct FdtTree* tree)
{
    memset(model, 0, sizeof(*model));
    memset(g_config, 0, sizeof(g_config));
    CHECK(FdtEnumeratePciHosts(tree, __FindRp1Host, model) == OS_EOK);
    CHECK(model->Found);
    __LoadWindows(model);

    model->Host.Operations = &g_operations;
    model->Host.Firmware = &model->Firmware;
    model->Host.RootDevice = &model->Root;
    model->Host.Identification.BusEnd = 255;

    model->Root.Host = &model->Host;
    model->RootPort.Host = &model->Host;
    model->Rp1.Host = &model->Host;
    model->RootPort.Bus = ROOT_PORT;
    model->Rp1.Bus = RP1;
    model->RootPort.IsBridge = 1;
    list_construct(&model->Root.Children);
    list_construct(&model->RootPort.Children);
    list_construct(&model->Rp1.Children);
    ELEMENT_INIT(&model->RootPort.ChildHeader, 0, &model->RootPort);
    ELEMENT_INIT(&model->Rp1.ChildHeader, 0, &model->Rp1);
    model->RootPort.Parent = &model->Root;
    model->Rp1.Parent = &model->RootPort;
    list_append(&model->Root.Children, &model->RootPort.ChildHeader);
    list_append(&model->RootPort.Children, &model->Rp1.ChildHeader);

    g_config[ROOT_PORT][PCI_COMMAND_OFFSET / 4] = PCI_COMMAND_MMIO | PCI_COMMAND_BUSMASTER;
    g_config[ROOT_PORT][PCI_BRIDGE_MEMORY_BASE_OFFSET / 4] = ROOT_PORT_MEMORY_WINDOW;
    g_config[ROOT_PORT][PCI_BRIDGE_PREFETCH_BASE_OFFSET / 4] = PCI_BRIDGE_MEMORY_WINDOW_OFF;

    PciDescribeBar(&model->Host, PciAddressMemory32, 0, 0, RP1_BAR0_SIZE, &model->Rp1.Resources.Bars[0]);
    PciDescribeBar(&model->Host, PciAddressMemory32, 0, 0, RP1_BAR1_SIZE, &model->Rp1.Resources.Bars[1]);
    PciDescribeBar(&model->Host, PciAddressMemory32, 0, 0, RP1_BAR2_SIZE, &model->Rp1.Resources.Bars[2]);
    for (unsigned int i = 0; i < 3; i++) {
        CHECK(model->Rp1.Resources.Bars[i].State == PciBarUnassigned);
    }
}

/** @brief What the RP1 child enumeration gave back. */
struct __Children {
    unsigned int Count;
    uint64_t     UartBase;
};

static void
__CountChild(
    _In_ const struct FdtRp1Device* device,
    _In_ void*                      context)
{
    struct __Children* children = context;

    children->Count++;
    if (!strcmp(device->Name, "serial@30000")) {
        CHECK(device->RegisterCount == 1);
        children->UartBase = device->Registers[0].Base;
    }
}

// Runs the RP1 child enumeration on the assigned memory BARs. The ranges are
// built the way __Rp1CollectRanges in bus/rp1/rp1.c builds them.
static oserr_t
__EnumerateChildren(
    _In_  struct __Host*     model,
    _Out_ struct __Children* children)
{
    struct FdtRp1Range ranges[PCI_BAR_COUNT];
    uint32_t           count = 0;

    for (unsigned int i = 0; i < PCI_BAR_COUNT; i++) {
        const struct PciBar* bar = &model->Rp1.Resources.Bars[i];
        if (bar->State != PciBarAssigned || bar->Size == 0 ||
            (bar->Space != PciAddressMemory32 && bar->Space != PciAddressMemory64)) {
            continue;
        }
        ranges[count].Base = bar->CpuAddress;
        ranges[count].Length = bar->Size;
        count++;
    }

    memset(children, 0, sizeof(*children));
    return FdtEnumerateRp1Children(&model->Firmware, ranges, count, __CountChild, children);
}

// The BARs read 0 after the firmware's PCIe reset. deviced must place them
// where the tree expects them: BAR1 at bus address 0, BAR2 after it, BAR0 after
// that. Then every enabled RP1 child is found, UART0 at its tree address.
static void
__TestResetBars(
    _In_ struct FdtTree* tree)
{
    struct __Host     model;
    struct __Children children;
    const uint32_t    bar0 = PCI_BAR_OFFSET(0) / 4;
    const uint32_t    bar1 = PCI_BAR_OFFSET(1) / 4;
    const uint32_t    bar2 = PCI_BAR_OFFSET(2) / 4;

    __BuildHost(&model, tree);
    CHECK(PciAssignHostBars(&model.Root) == OS_EOK);
    __AmlCheckEnd();

    CHECK(model.Rp1.Resources.Bars[1].State == PciBarAssigned);
    CHECK(model.Rp1.Resources.Bars[1].BusAddress == 0);
    CHECK(model.Rp1.Resources.Bars[1].CpuAddress == 0x1f00000000ULL);
    CHECK(model.Rp1.Resources.Bars[2].BusAddress == RP1_BAR1_SIZE);
    CHECK(model.Rp1.Resources.Bars[0].BusAddress == RP1_BAR1_SIZE + RP1_BAR2_SIZE);
    CHECK(g_config[RP1][bar1] == 0 && g_config[RP1][bar2] == 0x400000 && g_config[RP1][bar0] == 0x410000);

    // Placing the BARs must not turn decoding on. Drivers ask for that later.
    CHECK((g_config[RP1][PCI_COMMAND_OFFSET / 4] & (PCI_COMMAND_MMIO | PCI_COMMAND_PORTIO)) == 0);

    CHECK(__EnumerateChildren(&model, &children) == OS_EOK);
    CHECK(children.Count > 0);
    CHECK(children.UartBase == RP1_UART0_CPU_ADDRESS);

    // A second pass finds nothing to do, and leaves BAR1 at bus address 0.
    CHECK(PciAssignHostBars(&model.Root) == OS_EOK);
    __AmlCheckEnd();
    CHECK(model.Rp1.Resources.Bars[1].BusAddress == 0 && g_config[RP1][bar1] == 0);
    printf("RP1 BARs after reset: BAR1 at bus 0x0, BAR2 at 0x%llx, BAR0 at 0x%llx, %u children\n",
        (unsigned long long)model.Rp1.Resources.Bars[2].BusAddress,
        (unsigned long long)model.Rp1.Resources.Bars[0].BusAddress, children.Count);
}

// On Pi 5 and CM5 hardware after pciex4_reset=1, RP1's BARs read back their
// size masks (0xffffc000, 0xffc00000 and 0xffff0000), which end at 0xffffffff
// and fall outside the 0x00000000..0xfffffffb outbound window. deviced marks
// them PciBarOutsideWindow during probing and must reassign all three to
// BAR1=0x0, BAR2=0x400000 and BAR0=0x410000.
static void
__TestMaskBars(
    _In_ struct FdtTree* tree)
{
    struct __Host     model;
    struct __Children children;
    const uint32_t    bar0 = PCI_BAR_OFFSET(0) / 4;
    const uint32_t    bar1 = PCI_BAR_OFFSET(1) / 4;
    const uint32_t    bar2 = PCI_BAR_OFFSET(2) / 4;
    const uint32_t    mask0 = (uint32_t)(~(RP1_BAR0_SIZE - 1));
    const uint32_t    mask1 = (uint32_t)(~(RP1_BAR1_SIZE - 1));
    const uint32_t    mask2 = (uint32_t)(~(RP1_BAR2_SIZE - 1));

    __BuildHost(&model, tree);
    g_config[RP1][bar0] = mask0;
    g_config[RP1][bar1] = mask1;
    g_config[RP1][bar2] = mask2;
    PciDescribeBar(&model.Host, PciAddressMemory32, 0, mask0, RP1_BAR0_SIZE, &model.Rp1.Resources.Bars[0]);
    PciDescribeBar(&model.Host, PciAddressMemory32, 0, mask1, RP1_BAR1_SIZE, &model.Rp1.Resources.Bars[1]);
    PciDescribeBar(&model.Host, PciAddressMemory32, 0, mask2, RP1_BAR2_SIZE, &model.Rp1.Resources.Bars[2]);
    for (unsigned int i = 0; i < 3; i++) {
        CHECK(model.Rp1.Resources.Bars[i].State == PciBarOutsideWindow);
    }

    CHECK(PciAssignHostBars(&model.Root) == OS_EOK);
    __AmlCheckEnd();

    CHECK(model.Rp1.Resources.Bars[1].State == PciBarAssigned);
    CHECK(model.Rp1.Resources.Bars[1].BusAddress == 0);
    CHECK(model.Rp1.Resources.Bars[1].CpuAddress == 0x1f00000000ULL);
    CHECK(model.Rp1.Resources.Bars[2].State == PciBarAssigned);
    CHECK(model.Rp1.Resources.Bars[2].BusAddress == RP1_BAR1_SIZE);
    CHECK(model.Rp1.Resources.Bars[0].State == PciBarAssigned);
    CHECK(model.Rp1.Resources.Bars[0].BusAddress == RP1_BAR1_SIZE + RP1_BAR2_SIZE);
    CHECK(g_config[RP1][bar1] == 0 && g_config[RP1][bar2] == 0x400000 && g_config[RP1][bar0] == 0x410000);
    CHECK((g_config[RP1][PCI_COMMAND_OFFSET / 4] & (PCI_COMMAND_MMIO | PCI_COMMAND_PORTIO)) == 0);

    CHECK(__EnumerateChildren(&model, &children) == OS_EOK);
    CHECK(children.Count > 0);
    CHECK(children.UartBase == RP1_UART0_CPU_ADDRESS);
    printf("RP1 BARs from hardware size masks: BAR1 at bus 0x0, BAR2 at 0x%llx, BAR0 at 0x%llx, %u children\n",
        (unsigned long long)model.Rp1.Resources.Bars[2].BusAddress,
        (unsigned long long)model.Rp1.Resources.Bars[0].BusAddress, children.Count);
}

// The layout deviced chose before bus address 0 could be used: BAR0 at
// 0x4000, BAR2 at 0x10000, BAR1 at 0x400000. RP1's children are then outside
// every BAR and the enumeration refuses them all. A normal Pi 5 build then
// gets no RP1 devices, and so no serial output on GPIO 14 and 15.
static void
__TestOldLayout(
    _In_ struct FdtTree* tree)
{
    struct __Host     model;
    struct __Children children;

    __BuildHost(&model, tree);
    PciDescribeAssignedBar(&model.Host, PciAddressMemory32, 0, 0x4000, RP1_BAR0_SIZE, &model.Rp1.Resources.Bars[0]);
    PciDescribeAssignedBar(&model.Host, PciAddressMemory32, 0, 0x400000, RP1_BAR1_SIZE, &model.Rp1.Resources.Bars[1]);
    PciDescribeAssignedBar(&model.Host, PciAddressMemory32, 0, 0x10000, RP1_BAR2_SIZE, &model.Rp1.Resources.Bars[2]);
    CHECK(__EnumerateChildren(&model, &children) == OS_EINVALPARAMS);
    CHECK(children.Count == 0);
    printf("RP1 BARs in the old layout: children refused\n");
}

// A BAR that firmware placed at a nonzero address is kept, and a reset BAR of
// the same device is placed around it.
static void
__TestKeptBar(
    _In_ struct FdtTree* tree)
{
    struct __Host model;

    __BuildHost(&model, tree);
    PciDescribeBar(&model.Host, PciAddressMemory32, 0, 0x800000, RP1_BAR2_SIZE, &model.Rp1.Resources.Bars[2]);
    CHECK(model.Rp1.Resources.Bars[2].State == PciBarAssigned);
    CHECK(PciAssignHostBars(&model.Root) == OS_EOK);
    __AmlCheckEnd();
    CHECK(model.Rp1.Resources.Bars[1].BusAddress == 0);
    CHECK(model.Rp1.Resources.Bars[2].BusAddress == 0x800000);
    CHECK(model.Rp1.Resources.Bars[0].BusAddress == RP1_BAR1_SIZE);
    printf("RP1 BAR kept by firmware: reset BARs placed around it\n");
}

/** @brief Where RP1 UART0 is in the tree. */
struct __Uart0 {
    int      Found;
    uint32_t NodeOffset;
};

// Finds RP1 UART0 in the tree. The walk hands out temporary copies of the
// nodes, so only the node offset is kept.
static void
__FindUart0(
    _In_    const struct FdtResources* nodes,
    _In_    int                        depth,
    _InOut_ void*                      context)
{
    struct __Uart0* uart = context;

    if (FdtCompatible(&nodes[depth].View, "arm,pl011-axi") && !strcmp(nodes[depth].Name, "serial@30000")) {
        uart->Found = 1;
        uart->NodeOffset = nodes[depth].NodeOffset;
    }
}

// The bundled trees mark RP1 UART0 as disabled. The firmware enables it when
// config.txt loads the uart0-pi5 overlay, so the test does the same.
static void
__EnableUart0(
    _In_ struct FdtTree* tree)
{
    struct __Uart0       found = { 0 };
    struct FdtResources* uart;

    CHECK(FdtWalkResources(tree, __FindUart0, &found) == OS_EOK && found.Found);
    uart = (struct FdtResources*)FdtTreeNode(tree, found.NodeOffset);
    CHECK(uart != NULL && uart->Disabled);
    uart->Disabled = 0;
}

int
main(
    _In_ int    argc,
    _In_ char** argv)
{
    struct FdtTree* tree;
    FILE*           file;
    long            length;
    void*           blob;

    CHECK(argc == 2);
    file = fopen(argv[1], "rb");
    CHECK(file != NULL && fseek(file, 0, SEEK_END) == 0);
    length = ftell(file);
    CHECK(length > 0 && fseek(file, 0, SEEK_SET) == 0);
    blob = malloc((size_t)length);
    CHECK(blob != NULL && fread(blob, 1, (size_t)length, file) == (size_t)length);
    fclose(file);
    CHECK(FdtTreeCreate(blob, (size_t)length, &tree) == OS_EOK);
    __EnableUart0(tree);

    __TestResetBars(tree);
    __TestMaskBars(tree);
    __TestOldLayout(tree);
    __TestKeptBar(tree);

    FdtTreeRelease(tree);
    free(blob);
    printf("RP1 BAR placement: %s passed\n", argv[1]);
    return 0;
}
