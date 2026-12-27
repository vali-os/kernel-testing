/**
 * An ACPI host with a small PCI tree, for the host tests of the new BAR addresses and
 * of the bridge windows (pci_bar_placement_test.c, pci_bridge_window_test.c). The
 * includer defines nothing. The sources of deviced are compiled in here, and the
 * runners replace one of them with a changed copy through the PCI_..._SOURCE macros.
 *
 * The registers behave like hardware. A BAR only takes the bits of an address. The type
 * bits of a bridge window are read-only, and a missing window takes nothing. Writes can
 * get lost and command bits can stick. AML runs whenever the PCI critical section is
 * not held (pci_aml_model.inc).
 *
 * Each write is checked. The section is held. A bridge window that was open at the
 * start is never written. A window is only opened at the range it has in the end. A
 * bridge only gets bus mastering when no function behind it has it.
 */
#include "../../services/deviced/bus/pci/kept-out-ranges.c"
#ifndef PCI_SETUP_SOURCE
#define PCI_SETUP_SOURCE "../../services/deviced/bus/pci/firmware-setup.c"
#endif
#include PCI_SETUP_SOURCE
#include "../../services/deviced/bus/pci/bars.c"
#ifndef PCI_PLACEMENT_SOURCE
#define PCI_PLACEMENT_SOURCE "../../services/deviced/bus/pci/bar-placement.c"
#endif
#include PCI_PLACEMENT_SOURCE
#ifndef PCI_WINDOWS_SOURCE
#define PCI_WINDOWS_SOURCE "../../services/deviced/bus/pci/bridge-windows.c"
#endif
#include PCI_WINDOWS_SOURCE
#ifndef PCI_ASSIGNMENT_SOURCE
#define PCI_ASSIGNMENT_SOURCE "../../services/deviced/bus/pci/bar-assignment.c"
#endif
#include PCI_ASSIGNMENT_SOURCE
#include "../../services/deviced/bus/pci/config.c"
#include "../../librt/libds/list.c"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); __PrintLog(); exit(1); } } while (0)

#define TEST_NODES 12

#define IO_FLAG    1U
#define PREFETCH   8U
#define WIDE       4U

static void __PrintLog(void);

enum __PrefetchModel {
    __Prefetch64,
    __Prefetch32,
    // The type bits say 64 bits, but the upper halves take nothing.
    __Prefetch64Narrow,
    __PrefetchMissing
};

static uint32_t g_config[TEST_NODES][64];

#define PCI_AML_CONFIG g_config
#include "pci_aml_model.inc"

static uint8_t*
__AmlCommand(
    _In_ unsigned int index)
{
    return index < TEST_NODES ? (uint8_t*)&g_config[index][1] : NULL;
}

static struct PciAddressWindow g_windows[6];
static struct PciAddressWindow g_leftOut[1];
static PciHost_t               g_host;
static PciDevice_t             g_nodes[TEST_NODES];
static PciNativeHeader_t       g_headers[TEST_NODES];
static struct PciKeptOutRange  g_keptOut[8];
static unsigned int            g_writes;
// The register that takes nothing, as slot * 256 + register, how many writes to it are
// lost, and how many go through before that.
static unsigned int            g_stuckRegister;
static unsigned int            g_stuckWrites;
static unsigned int            g_stuckAfter;
// Whether the first write to the lower half of BAR0 of function 1 is lost.
static int                     g_lostHalf;
// Bits of the command register that can't be cleared, for each function.
static uint32_t                g_fixedCommand[TEST_NODES];
// Bits of the command register that can't be set, for each function.
static uint32_t                g_missingCommand[TEST_NODES];
// Which prefetchable window each bridge has.
static enum __PrefetchModel    g_prefetch[TEST_NODES];
// The windows that were open at the start, and the range that each one was opened at.
static struct PciAddressRange  g_startWindows[TEST_NODES][PciBridgeWindowCount];
static struct PciAddressRange  g_seenWindows[TEST_NODES][PciBridgeWindowCount];
// Command bits that a bridge must not get, although something behind it works.
static uint32_t                g_staysOff[TEST_NODES];
// Bits of the normal window that a broken bridge does not take. Its window can be open at
// a wrong range for a moment, so that is not checked.
static uint32_t                g_brokenWindow[TEST_NODES];
// The same for the upper half of the base of the prefetchable window.
static uint32_t                g_brokenUpperBase[TEST_NODES];
// The number of writes to bridge windows.
static unsigned int            g_windowWrites;
static char                    g_log[64][256];
static enum OSSysLogLevel      g_levels[64];
static unsigned int            g_logCount;

static void
__PrintLog(void)
{
    for (unsigned int i = 0; i < g_logCount; i++) {
        printf("  %u %s\n", g_levels[i], g_log[i]);
    }
}

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format,
    ...)
{
    va_list arguments;

    if (level == OSSYSLOGLEVEL_TRACE) {
        return;
    }
    CHECK(g_logCount < SIZEOF_ARRAY(g_log));
    va_start(arguments, format);
    vsnprintf(g_log[g_logCount], sizeof(g_log[0]), format, arguments);
    va_end(arguments);
    g_levels[g_logCount++] = level;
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

// The sources of the list are tested in kept_out_ranges_test.c. Here the list is
// set by hand, so none of them is read.
oserr_t
AcpiQueryTable(
    _In_ const char*         signature,
    _In_ ACPI_TABLE_HEADER** table)
{
    CHECK(!"a table was read");
}

oserr_t
FirmwareMemoryQuery(
    _In_  const OSFirmwareMemoryRange_t* range,
    _Out_ OSFirmwareMemoryEntry_t*       entry)
{
    CHECK(!"the memory map was read");
}

oserr_t
PciAcpiQuery(
    _In_  const struct AcpiPciQuery* query,
    _Out_ union AcpiPciResult*       result)
{
    CHECK(!"the AML thread was asked");
}

static size_t
__Read(
    _In_ PciHost_t*   host,
    _In_ unsigned int bus,
    _In_ unsigned int slot,
    _In_ unsigned int function,
    _In_ size_t       reg,
    _In_ size_t       width)
{
    __AmlAccess();
    CHECK(slot < TEST_NODES && reg + width <= 256);
    return (g_config[slot][reg / 4] >> ((reg & 3) * 8)) & (width == 2 ? 0xffff : UINT32_MAX);
}

// What a BAR register keeps of a written value: the address bits above the size,
// and the flags of the register.
static uint32_t
__BarValue(
    _In_ unsigned int node,
    _In_ unsigned int index,
    _In_ uint32_t     value)
{
    const struct PciBar* bars = &g_nodes[node].Resources.Bars[0];

    if (index > 0 && bars[index - 1].Size != 0 && bars[index - 1].Space == PciAddressMemory64) {
        return value & (uint32_t)(~(bars[index - 1].Size - 1) >> 32);
    }
    CHECK(bars[index].Size != 0);
    return (value & (uint32_t)~(bars[index].Size - 1)) | bars[index].Attributes;
}

// The range that the registers of a window hold, whatever its base is. This is a copy of
// the rule and not the code of deviced.
static struct PciAddressRange
__RegisterRange(
    _In_ unsigned int         node,
    _In_ enum PciBridgeWindow kind)
{
    uint32_t               low = g_config[node][kind == PciBridgeWindowMemory ? 8 : 9];
    struct PciAddressRange range = { (uint64_t)(low & 0xFFF0) << 16, (low & 0xFFF00000) | 0xFFFFF };

    if (kind == PciBridgeWindowIo) {
        low = g_config[node][7];
        range.Base = (low & 0xF0) << 8 | (g_config[node][12] & 0xFFFF) << 16;
        range.Limit = (low & 0xF000) | 0xFFF | (g_config[node][12] & 0xFFFF0000);
    } else if (kind == PciBridgeWindowPrefetchable && (low & 0xF) == 1) {
        range.Base |= (uint64_t)g_config[node][10] << 32;
        range.Limit |= (uint64_t)g_config[node][11] << 32;
    }
    return range;
}

// Checks that a write to a window left it closed or at the one range it is opened at.
static void
__CheckWindow(
    _In_ unsigned int         node,
    _In_ enum PciBridgeWindow kind)
{
    struct PciAddressRange range = __RegisterRange(node, kind);

    CHECK(__PciRangeIsEmpty(&g_startWindows[node][kind]));
    g_windowWrites++;
    // Registers that nobody has set can hold 0 before the first write is done.
    if (__PciRangeIsEmpty(&range) || range.Base == 0 || g_brokenWindow[node] != 0) {
        return;
    }
    if (__PciRangeIsEmpty(&g_seenWindows[node][kind])) {
        g_seenWindows[node][kind] = range;
    }
    CHECK(range.Base == g_seenWindows[node][kind].Base && range.Limit == g_seenWindows[node][kind].Limit);
}

static void
__WriteWindowRegister(
    _In_ unsigned int node,
    _In_ size_t       reg,
    _In_ uint32_t     value)
{
    if (reg == PCI_BRIDGE_MEMORY_BASE_OFFSET) {
        g_config[node][reg / 4] = value & 0xFFF0FFF0 & ~g_brokenWindow[node];
        __CheckWindow(node, PciBridgeWindowMemory);
        return;
    }

    if (g_prefetch[node] == __PrefetchMissing) {
        value = 0;
    } else if (reg == PCI_BRIDGE_PREFETCH_BASE_OFFSET) {
        value = (value & 0xFFF0FFF0) | (g_prefetch[node] == __Prefetch32 ? 0 : 0x00010001);
    } else if (g_prefetch[node] != __Prefetch64) {
        value = 0;
    } else if (reg == PCI_BRIDGE_PREFETCH_BASE_UPPER_OFFSET) {
        value &= ~g_brokenUpperBase[node];
    }
    g_config[node][reg / 4] = value;
    __CheckWindow(node, PciBridgeWindowPrefetchable);
}

// No function behind a bridge has bus mastering when the bridge gets it, except one that
// can't turn it off.
static void
__CheckDmaStopped(
    _In_ const PciDevice_t* parent)
{
    const PciDevice_t* device;

    foreach (element, &parent->Children) {
        device = element->value;
        CHECK(device->IsBridge || !(g_config[device->Slot][1] & PCI_COMMAND_BUSMASTER) ||
              (g_config[device->Slot][1] & 0xFFFF) == 0xFFFF);
        __CheckDmaStopped(device);
    }
}

static void
__Write(
    _In_ PciHost_t*   host,
    _In_ unsigned int bus,
    _In_ unsigned int slot,
    _In_ unsigned int function,
    _In_ size_t       reg,
    _In_ size_t       value,
    _In_ size_t       width)
{
    __AmlAccess();
    __AmlCheckWrite();
    g_writes++;
    CHECK(slot < TEST_NODES && (reg == PCI_COMMAND_OFFSET || (reg >= 0x10 && reg < 0x28) ||
        (reg < 0x30 && g_nodes[slot].IsBridge)));
    if (g_lostHalf && slot == 1 && reg == 0x10) {
        g_lostHalf = 0;
        return;
    }
    if (g_stuckWrites != 0 && g_stuckRegister == slot * 256 + reg) {
        if (g_stuckAfter == 0) {
            g_stuckWrites--;
            return;
        }
        g_stuckAfter--;
    }
    if (reg == PCI_COMMAND_OFFSET) {
        CHECK(width == 2);
        value &= ~(size_t)g_missingCommand[slot];
        if (g_nodes[slot].IsBridge && (value & ~g_config[slot][1] & PCI_COMMAND_BUSMASTER)) {
            __CheckDmaStopped(&g_nodes[slot]);
        }
        g_config[slot][1] = (g_config[slot][1] & 0xffff0000) | (uint32_t)value | g_fixedCommand[slot];
        return;
    }
    if (g_nodes[slot].IsBridge && reg >= 0x18) {
        CHECK(width == 4 && reg >= PCI_BRIDGE_MEMORY_BASE_OFFSET);
        __WriteWindowRegister(slot, reg, (uint32_t)value);
        return;
    }
    // Nothing decodes and nothing starts DMA while an address is half written.
    CHECK(width == 4 && (g_config[slot][1] & 7) == 0);
    g_config[slot][reg / 4] = __BarValue(slot, (reg - 0x10) / 4, (uint32_t)value);
}

static const struct PciHostOperations g_operations = {
    .Read = __Read,
    .Write = __Write
};

static void
__Reset(void)
{
    __AmlCheckEnd();
    free(g_host.FirmwareSetup);
    memset(g_config, 0, sizeof(g_config));
    memset(g_nodes, 0, sizeof(g_nodes));
    memset(g_headers, 0, sizeof(g_headers));
    memset(&g_host, 0, sizeof(g_host));
    memset(g_windows, 0, sizeof(g_windows));
    g_ranges = g_keptOut;
    g_rangeCount = 0;
    g_state = PciKeptOutComplete;
    g_writes = 0;
    g_stuckWrites = 0;
    g_stuckAfter = 0;
    g_lostHalf = 0;
    memset(g_fixedCommand, 0, sizeof(g_fixedCommand));
    memset(g_missingCommand, 0, sizeof(g_missingCommand));
    memset(g_prefetch, 0, sizeof(g_prefetch));
    memset(g_staysOff, 0, sizeof(g_staysOff));
    memset(g_brokenWindow, 0, sizeof(g_brokenWindow));
    memset(g_brokenUpperBase, 0, sizeof(g_brokenUpperBase));
    g_windowWrites = 0;
    g_logCount = 0;
    g_host.Operations = &g_operations;
    g_host.Resources.Windows = g_windows;
    g_host.Resources.LeftOut = g_leftOut;
    g_host.Resources.Count = 4;
    g_host.Resources.Policy = PciHostWindowsKeepAndFill;
    g_host.IoResourcePolicy = PciIoResourcePorts;
    g_host.AcpiRootId = 1;
    g_host.RootDevice = &g_nodes[0];
    g_host.Identification.BusEnd = 255;
    // The windows as a PC has them: ports, memory below 4 GiB, a prefetchable one
    // below 4 GiB and one above.
    g_windows[0] = (struct PciAddressWindow) { PciAddressIo, 0, 0x0D00, 0x0D00, 0xF300 };
    g_windows[1] = (struct PciAddressWindow) { PciAddressMemory32, 0, 0xC0000000, 0xC0000000, 0x10000000 };
    g_windows[2] = (struct PciAddressWindow) { PciAddressMemory32, PCI_WINDOW_PREFETCHABLE, 0xB0000000, 0xB0000000, 0x1000000 };
    g_windows[3] = (struct PciAddressWindow) { PciAddressMemory64, 0, 0x400000000ULL, 0x400000000ULL, 0x100000000ULL };
    for (unsigned int i = 0; i < TEST_NODES; i++) {
        g_nodes[i].Host = &g_host;
        g_nodes[i].Slot = i;
        g_nodes[i].Header = i == 0 ? NULL : &g_headers[i];
        g_headers[i].Class = PCI_CLASS_NETWORK;
        list_construct(&g_nodes[i].Children);
        ELEMENT_INIT(&g_nodes[i].ChildHeader, 0, &g_nodes[i]);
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

// A bridge whose three windows are closed: every base lies above its limit.
static void
__Bridge(
    _In_ unsigned int node,
    _In_ unsigned int parent)
{
    __Child(node, parent);
    g_headers[node].Class = PCI_CLASS_BRIDGE;
    g_headers[node].Subclass = PCI_BRIDGE_SUBCLASS_PCI;
    g_nodes[node].IsBridge = 1;
    g_config[node][0x1C / 4] = 0x01F1;
    g_config[node][0x20 / 4] = 0x0000FFF0;
    g_config[node][0x24 / 4] = 0x0001FFF1;
    g_config[node][0x28 / 4] = 0xFFFFFFFF;
}

// Gives a bridge another kind of prefetchable window. Nobody has set it.
static void
__PrefetchKind(
    _In_ unsigned int         node,
    _In_ enum __PrefetchModel kind)
{
    g_prefetch[node] = kind;
    g_config[node][0x24 / 4] = kind == __Prefetch64 || kind == __Prefetch64Narrow ? 0x00010001 : 0;
    g_config[node][0x28 / 4] = 0;
    g_config[node][0x2C / 4] = 0;
}

static void
__IoWindow(
    _In_ unsigned int node,
    _In_ uint32_t     base,
    _In_ uint32_t     limit)
{
    g_config[node][0x1C / 4] = ((base >> 8) & 0xF0) | (limit & 0xF000) | 0x0101;
    g_config[node][0x30 / 4] = (base >> 16) | (limit & 0xFFFF0000);
}

static void
__MemoryWindow(
    _In_ unsigned int node,
    _In_ uint32_t     base,
    _In_ uint32_t     limit)
{
    g_config[node][0x20 / 4] = (base >> 16) | (limit & 0xFFF00000);
}

static void
__PrefetchWindow(
    _In_ unsigned int node,
    _In_ uint64_t     base,
    _In_ uint64_t     limit)
{
    g_config[node][0x24 / 4] = ((uint32_t)base >> 16) | ((uint32_t)limit & 0xFFF00000) | 0x00010001;
    g_config[node][0x28 / 4] = base >> 32;
    g_config[node][0x2C / 4] = limit >> 32;
}

static void
__Bar(
    _In_ unsigned int node,
    _In_ unsigned int index,
    _In_ uint32_t     flags,
    _In_ uint64_t     address,
    _In_ uint64_t     size)
{
    uint32_t space = flags & IO_FLAG ? PciAddressIo : flags & WIDE ? PciAddressMemory64 : PciAddressMemory32;

    PciDescribeBar(&g_host, space, flags, address, size, &g_nodes[node].Resources.Bars[index]);
    g_config[node][4 + index] = (uint32_t)address | flags;
    if (flags & WIDE) {
        g_config[node][5 + index] = address >> 32;
    }
}

static void
__Decode(
    _In_ unsigned int node,
    _In_ uint32_t     bits)
{
    g_config[node][1] = bits;
}

static void
__KeepOut(
    _In_ uint64_t              base,
    _In_ uint64_t              limit,
    _In_ enum PciKeptOutSource source)
{
    CHECK(g_rangeCount < SIZEOF_ARRAY(g_keptOut));
    g_keptOut[g_rangeCount++] = (struct PciKeptOutRange) { 0, base, limit, source, 0 };
}

static unsigned int
__Count(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        text)
{
    unsigned int count = 0;

    for (unsigned int i = 0; i < g_logCount; i++) {
        count += g_levels[i] == level && strstr(g_log[i], text) != NULL;
    }
    return count;
}

// Notes which windows are open. Call it when the tree is complete, before the host is
// assigned.
static void
__StartWindows(void)
{
    for (unsigned int i = 1; i < TEST_NODES; i++) {
        for (unsigned int j = 0; j < PciBridgeWindowCount; j++) {
            g_seenWindows[i][j] = PCI_ADDRESS_RANGE_EMPTY;
            g_startWindows[i][j] = g_nodes[i].IsBridge ? __RegisterRange(i, j) : PCI_ADDRESS_RANGE_EMPTY;
            if (g_startWindows[i][j].Base == 0) {
                g_startWindows[i][j] = PCI_ADDRESS_RANGE_EMPTY;
            }
        }
    }
}

// Tells whether a BAR of one kind works behind a bridge.
static int
__WorksBehind(
    _In_ const PciDevice_t* parent,
    _In_ int                io)
{
    const PciDevice_t* device;
    int                works;

    foreach (element, &parent->Children) {
        device = element->value;
        works = 0;
        for (unsigned int i = 0; i < PCI_BAR_COUNT; i++) {
            const struct PciBar* bar = &device->Resources.Bars[i];
            if (bar->Size == 0 || (bar->Space == PciAddressIo) != io) {
                continue;
            }
            if (bar->State == PciBarUnplaced) {
                works = 0;
                break;
            }
            works |= bar->State == PciBarAssigned &&
                PciRecordedBar(g_host.FirmwareSetup, device, i)->Verdict != PciSetupLeftAlone;
        }
        if (works || __WorksBehind(device, io)) {
            return 1;
        }
    }
    return 0;
}

// Checks the windows and the command register of a bridge after a run. command is its
// command register at the start. opened counts the windows that were opened. Returns 1
// when the bridge got bus mastering.
static int
__CheckBridge(
    _In_    unsigned int    node,
    _In_    const uint32_t* start,
    _InOut_ unsigned int*   opened)
{
    const struct PciSetupEntry* entry;
    struct PciAddressRange      range;
    uint32_t                    command = start[1];
    int                         placing = g_host.FirmwareSetup->Placing == PciPlacingPossible;

    // The I/O window, the numbers of the buses and everything behind the windows.
    CHECK(memcmp(&start[6], &g_config[node][6], 2 * 4) == 0 && memcmp(&start[12], &g_config[node][12], 52 * 4) == 0);
    for (unsigned int i = PciBridgeWindowMemory; i < PciBridgeWindowCount; i++) {
        entry = PciRecordedWindowEntry(g_host.FirmwareSetup, &g_nodes[node], i);
        range = __RegisterRange(node, i);
        if (entry->Verdict == PciSetupOpened) {
            (*opened)++;
            CHECK(range.Base == entry->Range.Base && range.Limit == entry->Range.Limit);
            CHECK(range.Base != 0 && (range.Base & (entry->Alignment ? entry->Alignment - 1 : 0xFFFFF)) == 0);
            continue;
        }
        CHECK(__PciRangeIsEmpty(&g_seenWindows[node][i]));
        CHECK(__PciRangeIsEmpty(&range) ||
              memcmp(&start[i == PciBridgeWindowMemory ? 8 : 9], &g_config[node][i == PciBridgeWindowMemory ? 8 : 9],
                  i == PciBridgeWindowMemory ? 4 : 12) == 0);
    }

    if (placing) {
        command |= __WorksBehind(&g_nodes[node], 0) ? PCI_COMMAND_MMIO | PCI_COMMAND_BUSMASTER : 0;
        command |= __WorksBehind(&g_nodes[node], 1) ? PCI_COMMAND_PORTIO | PCI_COMMAND_BUSMASTER : 0;
        command = start[1] | (command & ~g_staysOff[node]);
    }
    CHECK(((g_config[node][1] ^ command) & 0xFEFF) == 0);
    return (command & ~start[1] & PCI_COMMAND_BUSMASTER) != 0;
}

// Assigns the host and checks what must hold for every run: this many BARs are
// placed with one line each, a function that has a refused BAR lost the decoding of
// that kind and has one error line for it, a bridge passes on what works behind it and
// has one line for each window that was opened, everything else is as before, and a
// second call does nothing.
static void
__Place(
    _In_ unsigned int placed)
{
    static uint32_t                    config[TEST_NODES][64];
    static struct PciFunctionResources resources[TEST_NODES];
    const struct PciSetupEntry*        entry;
    const struct PciBar*               bar;
    unsigned int                       writes;
    unsigned int                       lines;
    unsigned int                       found = 0;
    unsigned int                       refusals = 0;
    unsigned int                       stays = 0;
    unsigned int                       opened = 0;
    unsigned int                       forwarded = 0;
    uint32_t                           refusedDecoding;
    uint32_t                           command;
    int                                started[TEST_NODES] = { 0 };

    memcpy(config, g_config, sizeof(config));
    for (unsigned int i = 0; i < TEST_NODES; i++) {
        resources[i] = g_nodes[i].Resources;
    }
    __StartWindows();
    CHECK(PciAssignHostBars(&g_nodes[0]) == OS_EOK);
    CHECK(g_host.Status.State == PciHostReady);
    CHECK(__Count(OSSYSLOGLEVEL_DEBUG, " is placed at 0x") == placed);
    CHECK(__Count(OSSYSLOGLEVEL_DEBUG, " BARs kept, ") == 1);

    for (unsigned int i = 1; i < TEST_NODES; i++) {
        refusedDecoding = 0;
        if (g_nodes[i].IsBridge) {
            started[i] = __CheckBridge(i, config[i], &opened);
            forwarded += ((config[i][1] ^ g_config[i][1]) & 7) != 0;
        } else {
            // Everything behind the BARs.
            CHECK(memcmp(&config[i][10], &g_config[i][10], 54 * 4) == 0);
        }
        for (unsigned int j = 0; j < PCI_BAR_COUNT; j++) {
            bar = &g_nodes[i].Resources.Bars[j];
            if (bar->Size == 0) {
                continue;
            }
            entry = PciRecordedBar(g_host.FirmwareSetup, &g_nodes[i], j);
            CHECK(entry != NULL);
            if (entry->Verdict == PciSetupPlaced) {
                found++;
                CHECK(bar->State == PciBarAssigned && bar->BusAddress != 0);
                CHECK(g_config[i][4 + j] == ((uint32_t)bar->BusAddress | bar->Attributes));
                CHECK(bar->Space != PciAddressMemory64 || g_config[i][5 + j] == bar->BusAddress >> 32);
                CHECK(entry->Range.Base == bar->BusAddress && entry->Range.Limit == bar->BusAddress + bar->Size - 1);
                continue;
            }
            stays += entry->Verdict == PciSetupStays;
            if (entry->Verdict == PciSetupRefused) {
                CHECK(bar->State == PciBarUnplaced && __PciRangeIsEmpty(&entry->OldRange));
                refusedDecoding |= entry->IsIo ? PCI_COMMAND_PORTIO : PCI_COMMAND_MMIO;
            } else {
                // Only a refused BAR keeps a driver from turning its decoding on.
                CHECK(bar->State != PciBarUnplaced);
            }
            // A BAR that is still missing has a function that kept its decoding on,
            // or a host where nothing may be placed.
            CHECK(entry->Verdict != PciSetupMissing || entry->Failure == PciPlacementStuckCommand ||
                  g_host.FirmwareSetup->Placing != PciPlacingPossible);
            CHECK(config[i][4 + j] == g_config[i][4 + j]);
            CHECK(bar->Space != PciAddressMemory64 || config[i][5 + j] == g_config[i][5 + j]);
            // Only the state of a BAR that does not work can change.
            if (entry->Verdict == PciSetupKept || entry->Verdict == PciSetupLeftAlone ||
                g_host.FirmwareSetup->Placing != PciPlacingPossible) {
                CHECK(memcmp(bar, &resources[i].Bars[j], sizeof(*bar)) == 0);
            } else {
                CHECK(bar->State != PciBarAssigned);
            }
        }
        refusals += ((refusedDecoding & PCI_COMMAND_PORTIO) != 0) + ((refusedDecoding & PCI_COMMAND_MMIO) != 0);
        // A bridge has been checked above. Behind one that got bus mastering no
        // function keeps its own, but one that does not answer reads all ones.
        if (!g_nodes[i].IsBridge && config[i][1] != UINT32_MAX) {
            command = config[i][1] & ~refusedDecoding;
            for (const PciDevice_t* bridge = PciBridgeAbove(&g_nodes[i]); bridge != NULL; bridge = PciBridgeAbove(bridge)) {
                command &= started[bridge->Slot] ? ~PCI_COMMAND_BUSMASTER : UINT32_MAX;
            }
            CHECK(((g_config[i][1] ^ command) & ~0x100U) == 0);
        }
    }
    CHECK(found == placed);
    CHECK(__Count(OSSYSLOGLEVEL_ERROR, " decoding stays off: ") == refusals);
    CHECK(__Count(OSSYSLOGLEVEL_WARNING, ", stays") == stays);
    CHECK(__Count(OSSYSLOGLEVEL_DEBUG, " window is opened: 0x") == opened);
    CHECK(__Count(OSSYSLOGLEVEL_DEBUG, " forwarding is on: ") == forwarded);

    writes = g_writes;
    lines = g_logCount;
    CHECK(PciAssignHostBars(&g_nodes[0]) == OS_EOK);
    CHECK(g_writes == writes && g_logCount == lines);
}

static uint64_t
__At(
    _In_ unsigned int node,
    _In_ unsigned int index)
{
    return g_nodes[node].Resources.Bars[index].BusAddress;
}

static enum PciSetupVerdict
__Verdict(
    _In_ unsigned int node,
    _In_ unsigned int index)
{
    return PciRecordedBar(g_host.FirmwareSetup, &g_nodes[node], index)->Verdict;
}
