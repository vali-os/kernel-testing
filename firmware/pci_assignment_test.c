// Exercise actual BAR placement and configuration writes with modeled PCI functions.
#include "../../services/deviced/bus/pci/bars.c"
#ifndef PCI_ASSIGNMENT_SOURCE
#define PCI_ASSIGNMENT_SOURCE "../../services/deviced/bus/pci/bar-assignment.c"
#endif
#include PCI_ASSIGNMENT_SOURCE
#include "../../services/deviced/bus/pci/bar-placement.c"
#include "../../services/deviced/bus/pci/bridge-windows.c"
#include "../../services/deviced/bus/pci/firmware-setup.c"
#include "pci_kept_out_stub.inc"
#include "../../services/deviced/bus/pci/config.c"
#include "../../librt/libds/list.c"
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

static uint32_t g_config[8][64];

#define PCI_AML_CONFIG g_config
#include "pci_aml_model.inc"

static uint8_t*
__AmlCommand(
    _In_ unsigned int index)
{
    return index < 8 ? (uint8_t*)&g_config[index][1] : NULL;
}

static unsigned int g_writes;
static unsigned int g_rejectBar;
static int g_badRollback;
static int g_rejectCommand;
// Bits of the command register that can't be cleared.
static unsigned int g_fixedCommand;
static struct PciAddressWindow g_windows[16];
static PciHost_t g_host;
static PciDevice_t g_nodes[8];
// The error lines, and those among them that say a BAR has no address.
static unsigned int g_errors;
static unsigned int g_unplacedLines;

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char* format,
    ...)
{
    if (level != OSSYSLOGLEVEL_ERROR) {
        return;
    }
    g_errors++;
    if (strstr(format, "has no address, %s decoding") != NULL) {
        g_unplacedLines++;
    }
}

static size_t
__Read(
    _In_ PciHost_t* host,
    _In_ unsigned int bus,
    _In_ unsigned int slot,
    _In_ unsigned int function,
    _In_ size_t reg,
    _In_ size_t width)
{
    __AmlAccess();
    CHECK(slot < 8 && reg + width <= 256);
    return (g_config[slot][reg / 4] >> ((reg & 3) * 8)) & (width == 2 ? 0xffff : UINT32_MAX);
}

static void
__Write(
    _In_ PciHost_t* host,
    _In_ unsigned int bus,
    _In_ unsigned int slot,
    _In_ unsigned int function,
    _In_ size_t reg,
    _In_ size_t value,
    _In_ size_t width)
{
    __AmlAccess();
    __AmlCheckWrite();
    g_writes++;
    if (reg == 4 && g_rejectCommand && value != 0) {
        return;
    }
    if (reg >= 0x10 && reg < 0x28) {
        CHECK((g_config[slot][1] & 7) == 0);
        if (g_rejectBar == reg) {
            g_rejectBar = 0;
            g_config[slot][reg / 4] = 0xdead0000;
            return;
        }
        if (g_badRollback && value == 0) {
            return;
        }
    }
    if (width == 2) {
        g_config[slot][reg / 4] = (g_config[slot][reg / 4] & 0xffff0000) | value | (reg == 4 ? g_fixedCommand : 0);
    } else {
        g_config[slot][reg / 4] = value;
    }
}

static const struct PciHostOperations g_operations = {
    .Read = __Read,
    .Write = __Write
};

static void
__Reset(void)
{
    unsigned int i;

    __AmlCheckEnd();
    memset(g_config, 0, sizeof(g_config));
    memset(g_nodes, 0, sizeof(g_nodes));
    memset(&g_host, 0, sizeof(g_host));
    memset(g_windows, 0, sizeof(g_windows));
    g_writes = 0;
    g_errors = 0;
    g_unplacedLines = 0;
    g_rejectBar = 0;
    g_badRollback = 0;
    g_rejectCommand = 0;
    g_fixedCommand = 0;
    g_host.Operations = &g_operations;
    g_host.Resources.Windows = g_windows;
    g_host.Resources.Count = 1;
    g_host.Resources.Policy = PciHostWindowsAssignable;
    g_host.RootDevice = &g_nodes[0];
    g_host.Identification.BusEnd = 255;
    g_windows[0] = (struct PciAddressWindow) {
        .Space = PciAddressMemory32, .BusBase = 0xc0000000,
        .PhysicalBase = 0x600000000ULL, .Length = 0x4000000
    };
    for (i = 0; i < 8; i++) {
        g_nodes[i].Host = &g_host;
        g_nodes[i].Slot = i;
        list_construct(&g_nodes[i].Children);
        ELEMENT_INIT(&g_nodes[i].ChildHeader, 0, &g_nodes[i]);
        g_config[i][1] = 7;
    }
}

static void
__Child(
    _In_ unsigned int node,
    _In_ unsigned int parent)
{
    g_nodes[node].Parent = &g_nodes[parent];
    list_append(&g_nodes[parent].Children, &g_nodes[node].ChildHeader);
}

static void
__Bar(
    _In_ unsigned int node,
    _In_ unsigned int index,
    _In_ uint32_t space,
    _In_ uint32_t attributes,
    _In_ uint64_t address,
    _In_ uint64_t size)
{
    PciDescribeBar(&g_host, space, attributes, address, size, &g_nodes[node].Resources.Bars[index]);
    g_config[node][4 + index] = (uint32_t)address | attributes;
    if (space == 3) {
        g_config[node][5 + index] = address >> 32;
    }
}

// Runs the assignment and checks that it gave up on exactly count BARs, with
// one error line for each. A second pass, as startup makes one, changes and
// logs nothing.
static void
__AssignUnplaced(
    _In_ unsigned int count)
{
    unsigned int writes;

    g_errors = 0;
    g_unplacedLines = 0;
    CHECK(PciAssignHostBars(&g_nodes[0]) == OS_EOK);
    CHECK(g_unplacedLines == count);
    CHECK(g_errors == count);
    CHECK(g_host.Status.State != PciHostConfigurationUnknown);

    writes = g_writes;
    CHECK(PciAssignHostBars(&g_nodes[0]) == OS_EOK);
    CHECK(g_writes == writes);
    CHECK(g_errors == count);
}

static void
__TestPi4(void)
{
    unsigned int writes;

    __Reset();
    __Child(1, 0);
    g_nodes[1].IsBridge = 1;
    g_config[1][0x20 / 4] = 0xc3f0c000;
    __Child(2, 1);
    __Child(3, 1);
    // The later function's assigned BAR must be reserved before assigning node 2.
    __Bar(3, 0, 2, 0, 0xc0000000, 0x2000);
    __Bar(2, 0, 2, 0, 0, 0x1000);
    CHECK(PciAssignHostBars(&g_nodes[0]) == OS_EOK);
    CHECK(g_config[2][4] == 0xc0002000);
    CHECK(g_config[3][4] == 0xc0000000);
    CHECK(g_nodes[2].Resources.Bars[0].CpuAddress == 0x600002000ULL);
    CHECK(g_config[2][1] == 7);
    writes = g_writes;
    CHECK(PciAssignHostBars(&g_nodes[0]) == OS_EOK && g_writes == writes);
}

static void
__TestLimits(void)
{
    __Reset();
    __Child(1, 0);
    g_windows[0].BusBase = 0x100001001ULL;
    g_windows[0].Length = 0x10000;
    __Bar(1, 0, 3, 4, 0, 0x4000);
    CHECK(PciAssignHostBars(&g_nodes[0]) == OS_EOK);
    CHECK(g_config[1][4] == 0x4004 && g_config[1][5] == 1);
    CHECK(g_nodes[1].Resources.Bars[0].BusAddress == 0x100004000ULL);
    // The window has no address below 4 GiB for a 32-bit BAR. The BAR that has
    // an address keeps it, and memory decoding goes off for the function.
    __Bar(1, 2, 2, 0, 0, 0x1000);
    __AssignUnplaced(1);
    CHECK(g_config[1][6] == 0 && g_nodes[1].Resources.Bars[2].State == PciBarUnplaced);
    CHECK(g_config[1][4] == 0x4004 && g_nodes[1].Resources.Bars[0].State == PciBarAssigned);
    CHECK(g_config[1][1] == (7 & ~PCI_COMMAND_MMIO));
    CHECK(PciFunctionHasUnplacedBar(g_nodes[1].Resources.Bars, 0));
    CHECK(!PciFunctionHasUnplacedBar(g_nodes[1].Resources.Bars, 1));

    __Reset();
    __Child(1, 0);
    g_windows[0].BusBase = UINT64_MAX - 0xfff;
    g_windows[0].Length = 0x1000;
    __Bar(1, 0, 3, 4, 0, 0x1000);
    CHECK(PciAssignHostBars(&g_nodes[0]) == OS_EOK);
    __Bar(1, 2, 3, 4, 0, 0x1000);
    __AssignUnplaced(1);
    CHECK(g_nodes[1].Resources.Bars[2].State == PciBarUnplaced);

    __Reset();
    __Child(1, 0);
    g_windows[0].Length = 0x800;
    __Bar(1, 0, 2, 0, 0, 0x1000);
    __AssignUnplaced(1);
    CHECK(g_config[1][4] == 0 && g_config[1][1] == (7 & ~PCI_COMMAND_MMIO));
    __Bar(1, 0, 2, 0, 0, 0x1000);
    g_windows[0].Length = 0x1000;
    CHECK(PciAssignHostBars(&g_nodes[0]) == OS_EOK);
    CHECK(g_nodes[1].Resources.Bars[0].State == PciBarAssigned);

    __Reset();
    __Child(1, 0);
    g_windows[0].Attributes = PCI_WINDOW_PREFETCHABLE;
    __Bar(1, 0, 2, 0, 0, 0x1000);
    __AssignUnplaced(1);
    __Bar(1, 0, 2, 8, 0, 0x1000);
    CHECK(PciAssignHostBars(&g_nodes[0]) == OS_EOK);

    __Reset();
    __Child(1, 0);
    g_windows[0].Space = PciAddressIo;
    g_windows[0].BusBase = 0x1000;
    __Bar(1, 0, 1, 1, 0, 0x100);
    CHECK(PciAssignHostBars(&g_nodes[0]) == OS_EOK && g_config[1][4] == 0x1001);

    // A smaller BAR straddling the end of a tight window is PciBarOutsideWindow
    // and must neither stay unplaced nor block a larger BAR from taking the
    // start of that window first.
    __Reset();
    __Child(1, 0);
    g_windows[0].BusBase = 0xc0000000;
    g_windows[0].Length = 0x3000;
    __Bar(1, 0, 2, 0, 0xc0001000, 0x4000);
    CHECK(g_nodes[1].Resources.Bars[0].State == PciBarOutsideWindow);
    g_nodes[1].Resources.Bars[0].Size = 0x1000;
    __Bar(1, 1, 2, 0, 0xffffc000, 0x2000);
    CHECK(g_nodes[1].Resources.Bars[1].State == PciBarOutsideWindow);
    CHECK(PciAssignHostBars(&g_nodes[0]) == OS_EOK);
    CHECK(g_nodes[1].Resources.Bars[1].State == PciBarAssigned && g_nodes[1].Resources.Bars[1].BusAddress == 0xc0000000);
    CHECK(g_nodes[1].Resources.Bars[0].State == PciBarAssigned && g_nodes[1].Resources.Bars[0].BusAddress == 0xc0002000);
}

static void
__TestBridges(void)
{
    __Reset();
    __Child(1, 0);
    __Child(2, 0);
    g_nodes[2].IsBridge = 1;
    g_config[2][0x20 / 4] = 0xc000c000; // sibling reserves the first MiB
    g_config[2][0x24 / 4] = 0xfff0; // disabled prefetch window
    __Bar(1, 0, 2, 0, 0, 0x1000);
    CHECK(PciAssignHostBars(&g_nodes[0]) == OS_EOK && g_config[1][4] == 0xc0100000);

    __Reset();
    __Child(1, 0);
    __Child(2, 1);
    g_nodes[1].IsBridge = 1;
    g_config[1][0x20 / 4] = 0xc010c010;
    __Bar(2, 0, 2, 0, 0, 0x1000);
    CHECK(PciAssignHostBars(&g_nodes[0]) == OS_EOK && g_config[2][4] == 0xc0100000);
    __Bar(2, 1, 2, 0, 0, 0x1000);
    g_config[1][0x20 / 4] = 0xfff0; // disabled forwarding
    __AssignUnplaced(1);
    CHECK(g_nodes[2].Resources.Bars[1].State == PciBarUnplaced);
}

// One BAR without a place costs its function the decoding of its kind only.
static void
__TestUnplaced(void)
{
    // An I/O BAR on a host with a memory window, as an Ethernet card on a
    // Raspberry Pi has one. Node 1 keeps its memory BAR and memory decoding,
    // and node 2 behind it in the walk is placed as well.
    __Reset();
    __Child(1, 0);
    __Child(2, 0);
    __Bar(1, 0, 2, 0, 0, 0x1000);
    __Bar(1, 2, 1, 1, 0, 0x20);
    __Bar(2, 0, 2, 0, 0, 0x1000);
    __AssignUnplaced(1);
    CHECK(g_nodes[1].Resources.Bars[2].State == PciBarUnplaced);
    CHECK(g_nodes[1].Resources.Bars[0].State == PciBarAssigned && g_config[1][4] == 0xc0000000);
    CHECK(g_config[1][1] == (7 & ~PCI_COMMAND_PORTIO));
    CHECK(PciFunctionHasUnplacedBar(g_nodes[1].Resources.Bars, 1));
    CHECK(!PciFunctionHasUnplacedBar(g_nodes[1].Resources.Bars, 0));
    CHECK(g_nodes[2].Resources.Bars[0].State == PciBarAssigned && g_config[2][4] == 0xc0001000);
    CHECK(g_config[2][1] == 7);

    // The BAR that finds no place is the largest one and is tried first. It
    // holds a stale address inside the window that the next BAR gets. The stale
    // address reserves nothing, as the BAR does not decode it.
    __Reset();
    __Child(1, 0);
    __Bar(1, 0, 2, 0, 0xc0000000, 0x8000000);
    CHECK(g_nodes[1].Resources.Bars[0].State == PciBarOutsideWindow);
    __Bar(1, 1, 2, 0, 0, 0x1000);
    __AssignUnplaced(1);
    CHECK(g_nodes[1].Resources.Bars[0].State == PciBarUnplaced);
    CHECK(g_nodes[1].Resources.Bars[1].State == PciBarAssigned && g_config[1][5] == 0xc0000000);
    CHECK(g_config[1][1] == (7 & ~PCI_COMMAND_MMIO));

    // A bridge whose own memory BAR has no place forwards no memory any more,
    // so the memory BAR behind it has no place either. Node 3 beside the
    // bridge is not touched.
    __Reset();
    __Child(1, 0);
    __Child(2, 1);
    __Child(3, 0);
    g_nodes[1].IsBridge = 1;
    g_config[1][0x20 / 4] = 0xc010c010;
    __Bar(1, 0, 2, 0, 0, 0x8000000);
    __Bar(2, 0, 2, 0, 0, 0x1000);
    __Bar(3, 0, 2, 0, 0, 0x1000);
    __AssignUnplaced(2);
    CHECK(g_nodes[1].Resources.Bars[0].State == PciBarUnplaced);
    CHECK(g_nodes[2].Resources.Bars[0].State == PciBarUnplaced);
    CHECK(g_config[1][1] == (7 & ~PCI_COMMAND_MMIO) && g_config[2][1] == (7 & ~PCI_COMMAND_MMIO));
    CHECK(g_nodes[3].Resources.Bars[0].State == PciBarAssigned && g_config[3][1] == 7);

    // Decoding that cannot be turned off stops the whole host.
    __Reset();
    __Child(1, 0);
    __Bar(1, 0, 1, 1, 0, 0x20);
    g_rejectCommand = 1;
    CHECK(PciAssignHostBars(&g_nodes[0]) == OS_EUNKNOWN);
    CHECK(g_host.Status.State == PciHostConfigurationUnknown);
    CHECK(PciAssignHostBars(&g_nodes[0]) == OS_ENOTSUPPORTED);
}

static void
__TestFailures(void)
{
    unsigned int writes;

    __Reset();
    __Child(1, 0);
    __Bar(1, 0, 3, 4, 0, 0x1000);
    // A BAR that does not take its address is put back and given up on.
    g_rejectBar = 0x14;
    CHECK(PciAssignHostBars(&g_nodes[0]) == OS_EOK);
    CHECK(g_config[1][4] == 4 && g_config[1][5] == 0);
    CHECK(g_config[1][1] == (7 & ~PCI_COMMAND_MMIO));
    CHECK(g_nodes[1].Resources.Bars[0].State == PciBarUnplaced);
    CHECK(g_unplacedLines == 1);

    __Reset();
    __Child(1, 0);
    __Bar(1, 0, 2, 0, 0, 0x1000);
    g_rejectBar = 0x10;
    g_badRollback = 1;
    CHECK(PciAssignHostBars(&g_nodes[0]) == OS_EUNKNOWN);
    CHECK(g_host.Status.State == PciHostConfigurationUnknown && g_config[1][1] == 0);
    writes = g_writes;
    CHECK(PciAssignHostBars(&g_nodes[0]) == OS_ENOTSUPPORTED && g_writes == writes);

    __Reset();
    __Child(1, 0);
    __Bar(1, 0, 2, 0, 0, 0x1000);
    g_rejectCommand = 1;
    CHECK(PciAssignHostBars(&g_nodes[0]) == OS_EUNKNOWN);
    CHECK(g_host.Status.State == PciHostConfigurationUnknown && g_config[1][1] == 0);
    CHECK(g_nodes[1].Resources.Bars[0].State == PciBarAssigned);
    writes = g_writes;
    CHECK(PciAssignHostBars(&g_nodes[0]) == OS_ENOTSUPPORTED && g_writes == writes);

    // The BAR is put back, and the command register is not.
    __Reset();
    __Child(1, 0);
    __Child(2, 0);
    __Bar(1, 0, 3, 4, 0, 0x1000);
    __Bar(2, 0, 2, 0, 0, 0x1000);
    g_rejectBar = 0x14;
    g_rejectCommand = 1;
    CHECK(PciAssignHostBars(&g_nodes[0]) == OS_EUNKNOWN);
    CHECK(g_host.Status.State == PciHostConfigurationUnknown && g_config[1][1] == 0 && g_config[1][4] == 4);
    CHECK(g_config[2][4] == 0);

    // Decoding stays on. This stops a device tree host, while a BAR is written and
    // while one is given up on. An ACPI host goes on (pci_bar_placement_test.c).
    for (unsigned int giveUp = 0; giveUp < 2; giveUp++) {
        __Reset();
        __Child(1, 0);
        __Child(2, 0);
        __Bar(1, 0, 2, 0, 0, giveUp ? 0x8000000 : 0x1000);
        __Bar(2, 0, 2, 0, 0, 0x1000);
        g_fixedCommand = PCI_COMMAND_MMIO;
        CHECK(PciAssignHostBars(&g_nodes[0]) == OS_EUNKNOWN);
        CHECK(g_host.Status.State == PciHostConfigurationUnknown);
        CHECK(g_config[1][4] == 0 && g_config[2][4] == 0 && g_nodes[1].Resources.Bars[0].State == PciBarUnassigned);
        // The register stays as the write left it, as nobody uses the host any more.
        CHECK((g_config[1][1] & 0xffff) == (giveUp ? 7 : PCI_COMMAND_MMIO));
        writes = g_writes;
        CHECK(PciAssignHostBars(&g_nodes[0]) == OS_ENOTSUPPORTED && g_writes == writes);
    }
}

// The bridge window that a BAR may use under a host window that is not marked
// prefetchable, as most PCs have.
static void
__TestPlainHostWindow(void)
{
    // Node 1 is a bridge with a normal window and a prefetchable 64-bit
    // window, node 2 is behind it. Its large BAR only fits the second one.
    __Reset();
    __Child(1, 0);
    __Child(2, 1);
    g_nodes[1].IsBridge = 1;
    g_windows[0].BusBase = 0x8000000000ULL;
    g_windows[0].PhysicalBase = 0x8000000000ULL;
    g_windows[0].Length = 0x100000000ULL;
    g_windows[1] = (struct PciAddressWindow) {
        .Space = PciAddressMemory32, .BusBase = 0xc0000000,
        .PhysicalBase = 0xc0000000, .Length = 0x4000000
    };
    g_host.Resources.Count = 2;
    g_config[1][0x20 / 4] = 0xc010c010;
    g_config[1][0x24 / 4] = 0x10f11001;
    g_config[1][0x28 / 4] = 0x80;
    g_config[1][0x2c / 4] = 0x80;
    __Bar(2, 0, 3, 0xc, 0, 0x400000);
    // A small one fits the normal window and gets the place it always got.
    __Bar(2, 2, 3, 0xc, 0, 0x1000);
    CHECK(PciAssignHostBars(&g_nodes[0]) == OS_EOK);
    CHECK(g_nodes[2].Resources.Bars[0].State == PciBarAssigned);
    CHECK(g_nodes[2].Resources.Bars[0].BusAddress == 0x8010000000ULL);
    CHECK(g_nodes[2].Resources.Bars[2].BusAddress == 0xc0100000);
    CHECK(g_config[1][0x24 / 4] == 0x10f11001 && g_errors == 0);

    // A 32-bit BAR and a BAR that is not prefetchable can't use it. The
    // window lies below 4 GiB here, so only their kind is in the way.
    for (unsigned int i = 0; i < 2; i++) {
        __Reset();
        __Child(1, 0);
        __Child(2, 1);
        g_nodes[1].IsBridge = 1;
        g_config[1][0x20 / 4] = 0xfff0;
        g_config[1][0x24 / 4] = 0xc0f1c001;
        __Bar(2, 0, i == 0 ? 2 : 3, i == 0 ? 0x8 : 0x4, 0, 0x1000);
        __AssignUnplaced(1);
        __Bar(2, 0, 3, 0xc, 0, 0x1000);
        CHECK(PciAssignHostBars(&g_nodes[0]) == OS_EOK);
        CHECK(g_nodes[2].Resources.Bars[0].BusAddress == 0xc0000000);
    }

    // A bridge without a prefetchable window reads 0 there. That is no window
    // at bus address 0, also when the host window starts there, as on the
    // Raspberry Pi 5.
    __Reset();
    __Child(1, 0);
    __Child(2, 1);
    g_nodes[1].IsBridge = 1;
    g_windows[0].BusBase = 0;
    g_config[1][0x20 / 4] = 0xfff0;
    g_config[1][0x24 / 4] = 0;
    __Bar(2, 0, 3, 0xc, 0, 0x1000);
    __AssignUnplaced(1);
    CHECK(g_nodes[2].Resources.Bars[0].State == PciBarUnplaced);

    // A prefetchable host window that starts at 0 keeps its rule.
    __Reset();
    __Child(1, 0);
    __Child(2, 1);
    g_nodes[1].IsBridge = 1;
    g_windows[0].BusBase = 0;
    g_windows[0].Attributes = PCI_WINDOW_PREFETCHABLE;
    g_config[1][0x20 / 4] = 0xfff0;
    g_config[1][0x24 / 4] = 0x00f10001;
    __Bar(2, 0, 3, 0xc, 0, 0x1000);
    CHECK(PciAssignHostBars(&g_nodes[0]) == OS_EOK);
    CHECK(g_nodes[2].Resources.Bars[0].State == PciBarAssigned && g_nodes[2].Resources.Bars[0].BusAddress == 0);
}

// A window whose description has a fault keeps its BARs and gets no new ones.
static void
__TestKeepOnlyWindow(void)
{
    __Reset();
    __Child(1, 0);
    __Child(2, 0);
    g_windows[0].Attributes = PCI_WINDOW_KEEP_ONLY;
    __Bar(1, 0, 2, 0, 0xc0000000, 0x1000);
    __Bar(2, 0, 2, 0, 0, 0x1000);
    __AssignUnplaced(1);
    CHECK(g_nodes[1].Resources.Bars[0].State == PciBarAssigned && g_config[1][4] == 0xc0000000);
    CHECK(g_nodes[2].Resources.Bars[0].State == PciBarUnplaced);

    // A second window without a fault takes the BAR.
    g_windows[1] = (struct PciAddressWindow) {
        .Space = PciAddressMemory32, .BusBase = 0xd0000000,
        .PhysicalBase = 0xd0000000, .Length = 0x100000
    };
    g_host.Resources.Count = 2;
    __Bar(2, 0, 2, 0, 0, 0x1000);
    CHECK(PciAssignHostBars(&g_nodes[0]) == OS_EOK && g_config[2][4] == 0xd0000000);
}

// AML runs whenever the assigner does not hold the critical section. It must
// see finished BARs only, and none of its own changes may be lost.
static void
__TestCriticalSection(void)
{
    __Reset();
    __Child(1, 0);
    __Child(2, 0);
    __Bar(1, 0, 3, 4, 0, 0x4000);
    __Bar(1, 2, 2, 0, 0, 0x8000000);
    __Bar(2, 0, 2, 0, 0, 0x1000);
    __Bar(2, 1, 1, 1, 0, 0x20);
    __AmlStart();
    CHECK(PciAssignHostBars(&g_nodes[0]) == OS_EOK);
    // Four BARs, each written or given up in a section of its own.
    CHECK(g_pciSections == 4);
    __AmlStop();
    CHECK(g_nodes[1].Resources.Bars[0].State == PciBarAssigned);
    CHECK(g_nodes[1].Resources.Bars[2].State == PciBarUnplaced);
    CHECK(g_nodes[2].Resources.Bars[0].State == PciBarAssigned);
    CHECK(g_nodes[2].Resources.Bars[1].State == PciBarUnplaced);
    CHECK(g_config[1][1] == (7 & ~PCI_COMMAND_MMIO) && g_config[2][1] == (7 & ~PCI_COMMAND_PORTIO));
}

int
main(void)
{
    __TestPi4();
    __TestLimits();
    __TestBridges();
    __TestUnplaced();
    __TestFailures();
    __TestPlainHostWindow();
    __TestKeepOnlyWindow();
    __TestCriticalSection();
    __AmlCheckEnd();
    puts("PCI BAR assignment: placement, bridge routing, widths, unplaced BARs, preservation, failure recovery, "
         "plain host windows, windows that only keep BARs and the critical section passed");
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
