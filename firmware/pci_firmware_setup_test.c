/**
 * Host test of the record of what firmware set up on a PCI host
 * (services/deviced/bus/pci/firmware-setup.c): which BARs have no address that
 * works and why, in which order the BARs are judged, and what is logged.
 *
 * The configuration space is a model with 8 functions. The record is made without
 * the placement (pci_bar_placement_test.c), so no register may be written, and no
 * BAR description may change. AML runs whenever the PCI
 * critical section is not held (pci_aml_model.inc), and can move a 64-bit
 * window of a bridge then.
 */
#ifndef PCI_SETUP_SOURCE
#define PCI_SETUP_SOURCE "../../services/deviced/bus/pci/firmware-setup.c"
#endif
#include <stdlib.h>
static void* __TestCalloc(size_t count, size_t size);
#define calloc __TestCalloc
#include PCI_SETUP_SOURCE
#undef calloc
#ifndef PCI_BARS_SOURCE
#define PCI_BARS_SOURCE "../../services/deviced/bus/pci/bars.c"
#endif
#include PCI_BARS_SOURCE
#ifndef PCI_RESOURCES_SOURCE
#define PCI_RESOURCES_SOURCE "../../services/deviced/bus/pci/bar-resources.c"
#endif
#include PCI_RESOURCES_SOURCE
#include "../../services/deviced/bus/pci/bar-placement.c"
#include "../../services/deviced/bus/pci/bridge-windows.c"
#include "../../services/deviced/bus/pci/bar-assignment.c"
#include "../../services/deviced/bus/pci/config.c"
#include "../../librt/libds/list.c"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); __PrintLog(); exit(1); } } while (0)

#define TEST_NODES 8

static void __PrintLog(void);

static uint32_t g_config[TEST_NODES][64];

#define PCI_AML_CONFIG g_config
#include "pci_aml_model.inc"

static uint8_t*
__AmlCommand(
    _In_ unsigned int index)
{
    return index < TEST_NODES ? (uint8_t*)&g_config[index][1] : NULL;
}

static struct PciAddressWindow g_windows[4];
static struct PciAddressWindow g_leftOut[2];
static PciHost_t               g_host;
static PciDevice_t             g_nodes[TEST_NODES];
static PciNativeHeader_t       g_headers[TEST_NODES];
static struct PciKeptOutRange  g_keptOut[24];
static size_t                  g_keptOutCount;
static enum PciKeptOutState    g_keptOutState;
static unsigned int            g_keptOutLoads;
static int                     g_failCalloc;
static unsigned int            g_callocs;
// The function whose prefetchable window AML moves, or 0.
static unsigned int            g_movedWindow;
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

    // The section must be short, so nothing is logged inside.
    CHECK(g_pciSectionDepth == 0);
    if (level == OSSYSLOGLEVEL_TRACE) {
        return;
    }
    CHECK(g_logCount < SIZEOF_ARRAY(g_log));
    va_start(arguments, format);
    vsnprintf(g_log[g_logCount], sizeof(g_log[0]), format, arguments);
    va_end(arguments);
    g_levels[g_logCount++] = level;
}

static void*
__TestCalloc(
    _In_ size_t count,
    _In_ size_t size)
{
    g_callocs++;
    return g_failCalloc ? NULL : calloc(count, size);
}

enum PciKeptOutState
PciKeptOutRangesLoad(void)
{
    // It waits for the AML thread, which may need the section.
    CHECK(g_pciSectionDepth == 0 && g_pciSections == 0);
    g_keptOutLoads++;
    return g_keptOutState;
}

const struct PciKeptOutRange*
PciKeptOutRangeGet(
    _In_ size_t index)
{
    return index < g_keptOutCount ? &g_keptOut[index] : NULL;
}

const char*
PciKeptOutSourceName(
    _In_ enum PciKeptOutSource source)
{
    return source == PciKeptOutHpet ? "HPET" : "other";
}

// The real rules have a test of their own. Here a Reserved range is ignored
// when it covers the window, and bus addresses equal CPU addresses.
enum PciKeptOutMatch
PciKeptOutRangeMatch(
    _In_  const struct PciHost*          host,
    _In_  const struct PciAddressWindow* window,
    _In_  const struct PciKeptOutRange*  range,
    _Out_ uint64_t*                      baseOut,
    _Out_ uint64_t*                      limitOut)
{
    uint64_t limit = window->BusBase + window->Length - 1;

    if (range->IsPort != (window->Space == PciAddressIo) || range->Limit < window->BusBase || range->Base > limit) {
        return PciKeptOutOutside;
    }
    if (range->Source == PciKeptOutReserved && range->Base <= window->BusBase && range->Limit >= limit) {
        return PciKeptOutIgnored;
    }
    *baseOut = range->Base > window->BusBase ? range->Base : window->BusBase;
    *limitOut = range->Limit < limit ? range->Limit : limit;
    return PciKeptOutBlocks;
}

static void __PrefetchWindow(_In_ unsigned int node, _In_ uint64_t base, _In_ uint64_t limit);

// What AML does with the window: it goes from above 4 GiB to below, and back.
static void
__MoveWindow(void)
{
    if (g_config[g_movedWindow][0x28 / 4] != 0) {
        __PrefetchWindow(g_movedWindow, 0xC2000000, 0xC2FFFFFF);
    } else {
        __PrefetchWindow(g_movedWindow, 0x410000000ULL, 0x41FFFFFFFULL);
    }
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
    if (g_movedWindow != 0 && g_pciSectionDepth == 0) {
        __MoveWindow();
    }
    CHECK(slot < TEST_NODES && reg + width <= 256);
    return (g_config[slot][reg / 4] >> ((reg & 3) * 8)) & (width == 2 ? 0xffff : UINT32_MAX);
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
    CHECK(!"a register was written");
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
    memset(g_leftOut, 0, sizeof(g_leftOut));
    g_keptOutCount = 0;
    g_keptOutState = PciKeptOutComplete;
    g_keptOutLoads = 0;
    g_failCalloc = 0;
    g_callocs = 0;
    g_movedWindow = 0;
    g_logCount = 0;
    g_pciSections = 0;
    g_host.Operations = &g_operations;
    g_host.Resources.Windows = g_windows;
    g_host.Resources.LeftOut = g_leftOut;
    g_host.Resources.Count = 4;
    g_host.Resources.Policy = PciHostWindowsKeepAndFill;
    g_host.RootDevice = &g_nodes[0];
    g_host.Identification.BusEnd = 255;
    // The windows as a PC has them: ports, memory below 4 GiB, a prefetchable
    // one below 4 GiB and one above.
    g_windows[0] = (struct PciAddressWindow) { PciAddressIo, 0, 0x1000, 0x1000, 0xF000 };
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
        // Decoding is off, as OVMF leaves it in most functions.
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
__Class(
    _In_ unsigned int node,
    _In_ uint8_t      class,
    _In_ uint8_t      subclass,
    _In_ uint8_t      interface)
{
    g_headers[node].Class = class;
    g_headers[node].Subclass = subclass;
    g_headers[node].Interface = interface;
}

// A bridge whose three windows are closed: every base lies above its limit.
static void
__Bridge(
    _In_ unsigned int node,
    _In_ unsigned int parent)
{
    __Child(node, parent);
    __Class(node, PCI_CLASS_BRIDGE, PCI_BRIDGE_SUBCLASS_PCI, 0);
    g_nodes[node].IsBridge = 1;
    g_config[node][0x1C / 4] = 0x01F1;
    g_config[node][0x20 / 4] = 0x0000FFF0;
    g_config[node][0x24 / 4] = 0x0001FFF1;
    g_config[node][0x28 / 4] = 0xFFFFFFFF;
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
    _In_ uint32_t     space,
    _In_ uint32_t     attributes,
    _In_ uint64_t     address,
    _In_ uint64_t     size)
{
    PciDescribeBar(&g_host, space, attributes, address, size, &g_nodes[node].Resources.Bars[index]);
}

// A 32-bit memory BAR of 4 KiB.
static void
__Memory(
    _In_ unsigned int node,
    _In_ unsigned int index,
    _In_ uint64_t     address)
{
    __Bar(node, index, PciAddressMemory32, 0, address, 0x1000);
}

static void
__Decode(
    _In_ unsigned int node,
    _In_ uint32_t     bits)
{
    g_config[node][1] = bits;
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

// Counts the lines with a text about a missing BAR, at both of their levels.
static unsigned int
__CountMissing(
    _In_ const char* text)
{
    return __Count(OSSYSLOGLEVEL_WARNING, text) + __Count(OSSYSLOGLEVEL_DEBUG, text);
}

// Records the host and checks what must hold for every record: only reads, no
// changed BAR, one run, and this many missing BARs with one line each. The line
// is a warning when the BAR can't get a new address.
static void
__Record(
    _In_ unsigned int missing)
{
    static uint32_t                    config[TEST_NODES][64];
    static struct PciFunctionResources resources[TEST_NODES];
    unsigned int                       lines;
    unsigned int                       callocs;
    unsigned int                       warnings;
    int                                canPlace = g_host.Resources.Policy == PciHostWindowsKeepAndFill &&
        g_keptOutState == PciKeptOutComplete && g_host.Resources.Count != 0;
    BusDevice_t                        device = { 0 };

    // The scan looks at every BAR first. It must leave the warning to the pass.
    for (unsigned int i = 1; i < TEST_NODES; i++) {
        device.Slot = i;
        PciDiagnoseBars(&g_host, &device, g_nodes[i].Resources.Bars);
    }
    memcpy(config, g_config, sizeof(config));
    for (unsigned int i = 0; i < TEST_NODES; i++) {
        resources[i] = g_nodes[i].Resources;
    }
    CHECK(PciFirmwareSetupRecord(&g_nodes[0]) != 0);
    CHECK(g_host.FirmwareSetupState == PciFirmwareSetupRecorded && g_host.FirmwareSetup != NULL);
    PciFirmwareSetupLogSummary(&g_host);
    warnings = canPlace ? __Count(OSSYSLOGLEVEL_WARNING, ", stays") : missing;
    CHECK(__CountMissing("is missing: ") == missing);
    CHECK(__Count(OSSYSLOGLEVEL_WARNING, "is missing: ") == warnings);
    // Only the scan warns about an invalid BAR.
    CHECK(__Count(OSSYSLOGLEVEL_WARNING, "") == warnings + __Count(OSSYSLOGLEVEL_WARNING, "has an invalid encoding"));
    CHECK(__Count(OSSYSLOGLEVEL_ERROR, "") == 0);
    for (unsigned int i = 0; i < TEST_NODES; i++) {
        CHECK(memcmp(&resources[i], &g_nodes[i].Resources, sizeof(resources[i])) == 0);
    }
    if (!g_amlStarted) {
        CHECK(memcmp(config, g_config, sizeof(config)) == 0);
    }

    // A retry of the publication says nothing again.
    lines = g_logCount;
    callocs = g_callocs;
    CHECK(PciFirmwareSetupRecord(&g_nodes[0]) == 0);
    CHECK(g_logCount == lines && g_callocs == callocs && g_keptOutLoads == 1);
}

static int
__Reported(
    _In_ const char* text)
{
    return __CountMissing(text) == 1;
}

static const struct PciSetupEntry*
__Entry(
    _In_ unsigned int         node,
    _In_ enum PciBridgeWindow window,
    _In_ unsigned int         bar)
{
    const struct PciFirmwareSetup* setup = g_host.FirmwareSetup;

    for (size_t i = 0; i < setup->Count; i++) {
        if (setup->Entries[i].Device == &g_nodes[node] && setup->Entries[i].Window == window &&
            (window != PciBridgeWindowCount || setup->Entries[i].Bar == bar)) {
            return &setup->Entries[i];
        }
    }
    CHECK(!"the entry is not in the record");
    return NULL;
}

static enum PciSetupVerdict
__Verdict(
    _In_ unsigned int node,
    _In_ unsigned int bar)
{
    return __Entry(node, PciBridgeWindowCount, bar)->Verdict;
}

// A machine whose firmware set up everything, with the exact lines it gives.
static void
__TestClean(void)
{
    __Reset();
    __Child(1, 0);
    __Memory(1, 0, 0xC0000000);
    __Bar(1, 1, PciAddressIo, 1, 0x6000, 0x20);
    __Bar(1, 2, PciAddressMemory64, 12, 0x400000000ULL, 0x100000);
    __Bridge(2, 0);
    __IoWindow(2, 0x2000, 0x2FFF);
    __MemoryWindow(2, 0xC1000000, 0xC1FFFFFF);
    __Child(3, 2);
    __Memory(3, 0, 0xC1000000);
    __Memory(3, 1, 0xC1FFF000);
    __Bar(3, 2, PciAddressIo, 1, 0x2FE0, 0x20);
    g_keptOut[g_keptOutCount++] = (struct PciKeptOutRange) { 0, 0xC4000000, 0xC4000FFF, PciKeptOutHpet, 0 };
    g_keptOut[g_keptOutCount++] = (struct PciKeptOutRange) { 0, 0xB0000000, 0xB0FFFFFF, PciKeptOutReserved, 0 };
    g_keptOut[g_keptOutCount++] = (struct PciKeptOutRange) { 0, 0xFED00000, 0xFED00FFF, PciKeptOutHpet, 0 };
    g_keptOut[g_keptOutCount++] = (struct PciKeptOutRange) { 1, 0x1000, 0x1FFF, PciKeptOutRam, 0 };
    __Record(0);
    CHECK(g_logCount == 8);
    CHECK(!strcmp(g_log[0], "pci 0:00-ff: keep out of 0xc4000000-0xc4000fff (HPET)"));
    CHECK(!strcmp(g_log[1], "pci 0:00-ff: keep out of 0xb0000000-0xb0ffffff (other), covers the window, ignored"));
    CHECK(!strcmp(g_log[2], "pci 0:00-ff: keep out of ports 0x1000-0x1fff (other)"));
    CHECK(!strcmp(g_log[3], "pci 0:00-ff: window I/O 0x1000-0xffff, largest gap 0x9fe0 at 0x6020"));
    CHECK(!strcmp(g_log[4], "pci 0:00-ff: window memory 0xc0000000-0xcfffffff, largest gap 0xbfff000 at 0xc4001000"));
    CHECK(!strcmp(g_log[5], "pci 0:00-ff: window memory 0xb0000000-0xb0ffffff, prefetchable, "
                            "largest gap 0x1000000 at 0xb0000000"));
    CHECK(!strcmp(g_log[6], "pci 0:00-ff: window memory 0x400000000-0x4ffffffff, largest gap 0xfff00000 at 0x400100000"));
    CHECK(!strcmp(g_log[7], "pci 0:00-ff: 6 BARs kept, 0 missing, 0 placed, 0 refused, 0 left alone, 1 bridges, 2 of 3 bridge windows open, 0 opened, "
                            "new addresses possible"));
    CHECK(__Count(OSSYSLOGLEVEL_DEBUG, "") == g_logCount);
    CHECK(__Entry(3, PciBridgeWindowCount, 2)->Range.Base == 0x2FE0 && __Entry(3, PciBridgeWindowCount, 2)->Range.Limit == 0x2FFF);
}

// The reasons on the root bus.
static void
__TestHostWindows(void)
{
    __Reset();
    __Child(1, 0);
    __Bar(1, 0, PciAddressIo, 1, 0, 0x80);
    __Memory(1, 1, 0xE0000000);
    __Memory(1, 2, 0xB0000000);
    __Bar(1, 3, PciAddressMemory32, 8, 0xB0001000, 0x1000);
    __Memory(1, 4, 0xA0000000);
    __Memory(1, 5, 0xCFFFF000);
    g_leftOut[0] = (struct PciAddressWindow) { PciAddressMemory32, PCI_WINDOW_LEFT_OUT, 0xA0000000, 0xA0000000, 0x1000 };
    g_host.Resources.LeftOutCount = 1;
    g_host.Resources.Policy = PciHostWindowsFixed;
    g_windows[1].Attributes = PCI_WINDOW_KEEP_ONLY;
    __Record(4);
    CHECK(__Reported("PCI 0:0:1.0 BAR0 is missing: I/O size 0x80 at 0x0, not assigned"));
    CHECK(__Reported("PCI 0:0:1.0 BAR1 is missing: memory size 0x1000 at 0xe0000000, outside the host windows"));
    CHECK(__Reported("BAR2 is missing: memory size 0x1000 at 0xb0000000, not prefetchable in a prefetchable host window"));
    CHECK(__Reported("BAR4 is missing: memory size 0x1000 at 0xa0000000, in a host window that was left out"));
    CHECK(__Verdict(1, 3) == PciSetupKept && __Verdict(1, 5) == PciSetupKept);
    CHECK(__Count(OSSYSLOGLEVEL_DEBUG, "2 BARs kept, 4 missing, 0 placed, 0 refused, 0 left alone, 0 bridges, 0 of 0 bridge windows open, 0 opened, "
                                       "no new addresses, a window was left out") == 1);
    CHECK(__Count(OSSYSLOGLEVEL_DEBUG, "window memory 0xc0000000-0xcfffffff, nothing new, largest gap 0xffff000 at 0xc0000000") == 1);
    // A missing BAR holds no range.
    CHECK(__PciRangeIsEmpty(&__Entry(1, PciBridgeWindowCount, 1)->Range));

    // A left out range of the other kind has nothing to do with the BAR.
    __Reset();
    __Child(1, 0);
    __Memory(1, 0, 0xA0000000);
    __Bar(1, 1, PciAddressMemory64, 4, 0x300000000ULL, 0x1000);
    __Bar(1, 3, PciAddressMemory64, 12, 0, 0x1000);
    g_leftOut[0] = (struct PciAddressWindow) { PciAddressIo, PCI_WINDOW_LEFT_OUT, 0xA0000000, 0xA0000000, 0x1000 };
    g_host.Resources.LeftOutCount = 1;
    g_host.Resources.Policy = PciHostWindowsFixed;
    g_keptOutState = PciKeptOutIncomplete;
    __Record(3);
    CHECK(__Reported("BAR0 is missing: memory size 0x1000 at 0xa0000000, outside the host windows"));
    CHECK(__Reported("BAR1 is missing: memory64 size 0x1000 at 0x300000000, outside the host windows"));
    CHECK(__Reported("BAR3 is missing: memory64 prefetchable size 0x1000 at 0x0, not assigned"));
    CHECK(__Count(OSSYSLOGLEVEL_DEBUG, "no new addresses, a window was left out") == 1);

    __Reset();
    g_keptOutState = PciKeptOutIncomplete;
    __Record(0);
    CHECK(__Count(OSSYSLOGLEVEL_DEBUG, "0 BARs kept, 0 missing, 0 placed, 0 refused, 0 left alone, 0 bridges, 0 of 0 bridge windows open, 0 opened, "
                                       "no new addresses, ranges to keep out of are not known") == 1);
}

// Three bridges behind each other. A BAR must fit every one of them.
static void
__TestNestedBridges(void)
{
    for (unsigned int closed = 0; closed < 4; closed++) {
        for (unsigned int kind = 0; kind < 3; kind++) {
            char bridge[64];

            __Reset();
            for (unsigned int i = 1; i <= 3; i++) {
                __Bridge(i, i - 1);
                __IoWindow(i, 0x2000, 0x3FFF);
                __MemoryWindow(i, 0xC1000000, 0xC1FFFFFF);
                __PrefetchWindow(i, 0x410000000ULL, 0x41FFFFFFFULL);
            }
            // The fault: the window ends one step too early.
            if (closed != 0 && kind == 0) {
                __IoWindow(closed, 0x2000, 0x2FFF);
            } else if (closed != 0 && kind == 1) {
                __MemoryWindow(closed, 0xC1000000, 0xC1EFFFFF);
            } else if (closed != 0) {
                __PrefetchWindow(closed, 0x410000000ULL, 0x41FEFFFFFULL);
            }
            __Child(4, 3);
            __Bar(4, 0, PciAddressIo, 1, 0x3FE0, 0x20);
            __Memory(4, 1, 0xC1FFF000);
            __Bar(4, 2, PciAddressMemory64, 12, 0x41FF00000ULL, 0x100000);
            __Record(closed != 0);
            // Windows inside each other are no conflict.
            for (unsigned int i = 1; i <= 3; i++) {
                CHECK(__Entry(i, PciBridgeWindowMemory, 0)->Verdict == PciSetupKept);
            }
            if (closed != 0) {
                snprintf(bridge, sizeof(bridge), "PCI 0:0:4.0 BAR%u is missing: ", kind);
                CHECK(__Reported(bridge));
                snprintf(bridge, sizeof(bridge), "bridge 0:0:%u.0 does not pass it on", closed);
                CHECK(__Reported(bridge));
            }
        }
    }
}

// Which window of a bridge serves which BAR.
static void
__TestBridgeWindows(void)
{
    __Reset();
    __Bridge(1, 0);
    __MemoryWindow(1, 0xC1000000, 0xC1FFFFFF);
    __PrefetchWindow(1, 0xC2000000, 0xC2FFFFFF);
    __Child(2, 1);
    __Memory(2, 0, 0xC2000000);
    __Bar(2, 1, PciAddressMemory32, 8, 0xC2001000, 0x1000);
    __Bar(2, 2, PciAddressMemory32, 8, 0xC1000000, 0x1000);
    __Memory(2, 3, 0xC1001000);
    // An I/O BAR whose address lies in the memory windows by chance.
    g_windows[0].Length = 0xF0000000;
    __Bar(2, 4, PciAddressIo, 1, 0xC1002000, 0x20);
    __Bar(2, 5, PciAddressIo, 1, 0xC2002000, 0x20);
    __Record(3);
    CHECK(__Reported("BAR0 is missing: memory size 0x1000 at 0xc2000000, not prefetchable in the prefetchable window of "
                   "bridge 0:0:1.0"));
    CHECK(__Reported("BAR4 is missing: I/O size 0x20 at 0xc1002000, bridge 0:0:1.0 does not pass it on"));
    CHECK(__Reported("BAR5 is missing: I/O size 0x20 at 0xc2002000, bridge 0:0:1.0 does not pass it on"));

    // A BAR that starts in the window and runs past its end, and one that starts
    // before it.
    __Reset();
    __Bridge(1, 0);
    __MemoryWindow(1, 0xC1000000, 0xC1FFFFFF);
    __Child(2, 1);
    __Bar(2, 0, PciAddressMemory32, 0, 0xC1F00000, 0x200000);
    __Bar(2, 1, PciAddressMemory32, 0, 0xC0F00000, 0x200000);
    __Record(2);
    CHECK(__CountMissing("bridge 0:0:1.0 does not pass it on") == 2);

    // Registers that read 0 look like windows at 0. They are closed.
    __Reset();
    __Bridge(1, 0);
    g_config[1][0x1C / 4] = 0;
    g_config[1][0x20 / 4] = 0;
    g_config[1][0x24 / 4] = 0;
    g_config[1][0x28 / 4] = 0;
    g_windows[0].BusBase = 0;
    g_windows[1].BusBase = 0;
    __Child(2, 1);
    __Memory(2, 0, 0x1000);
    __Bar(2, 1, PciAddressIo, 1, 0x800, 0x20);
    __Record(2);
    CHECK(__CountMissing("bridge 0:0:1.0 does not pass it on") == 2);
    CHECK(__Count(OSSYSLOGLEVEL_DEBUG, "0 of 3 bridge windows open") == 1);
    CHECK(__Entry(1, PciBridgeWindowMemory, 0)->Verdict == PciSetupClosed);
    // The reader itself reports them as they are, as the RP1 sits at 0.
    CHECK(PciReadBridgeWindow(&g_nodes[1], PciBridgeWindowMemory).Base == 0);
    CHECK(PciReadBridgeWindow(&g_nodes[1], PciBridgeWindowMemory).Limit == 0xFFFFF);
    CHECK(PciReadBridgeWindow(&g_nodes[1], PciBridgeWindowIo).Limit == 0xFFF);
}

// Every form of the window registers, with the section left after each.
static void
__TestReader(void)
{
    struct PciAddressRange range;

    __Reset();
    __Bridge(1, 0);
    for (unsigned int i = 0; i < PciBridgeWindowCount; i++) {
        range = PciReadBridgeWindow(&g_nodes[1], i);
        CHECK(range.Base > range.Limit && g_pciSectionDepth == 0);
    }
    g_config[1][0x1C / 4] = 0x3020;
    range = PciReadBridgeWindow(&g_nodes[1], PciBridgeWindowIo);
    CHECK(range.Base == 0x2000 && range.Limit == 0x3FFF);
    __IoWindow(1, 0x12000, 0x23FFF);
    range = PciReadBridgeWindow(&g_nodes[1], PciBridgeWindowIo);
    CHECK(range.Base == 0x12000 && range.Limit == 0x23FFF);
    g_config[1][0x1C / 4] = 0x3222;
    range = PciReadBridgeWindow(&g_nodes[1], PciBridgeWindowIo);
    CHECK(range.Base > range.Limit && g_pciSectionDepth == 0);
    __MemoryWindow(1, 0xC1000000, 0xC1FFFFFF);
    range = PciReadBridgeWindow(&g_nodes[1], PciBridgeWindowMemory);
    CHECK(range.Base == 0xC1000000 && range.Limit == 0xC1FFFFFF);
    g_config[1][0x24 / 4] = 0xC2F0C200;
    range = PciReadBridgeWindow(&g_nodes[1], PciBridgeWindowPrefetchable);
    CHECK(range.Base == 0xC2000000 && range.Limit == 0xC2FFFFFF);
    __PrefetchWindow(1, 0x410000000ULL, 0x51FFFFFFFULL);
    range = PciReadBridgeWindow(&g_nodes[1], PciBridgeWindowPrefetchable);
    CHECK(range.Base == 0x410000000ULL && range.Limit == 0x51FFFFFFFULL);
    g_config[1][0x24 / 4] = 0xC2F2C202;
    range = PciReadBridgeWindow(&g_nodes[1], PciBridgeWindowPrefetchable);
    CHECK(range.Base > range.Limit && g_pciSectionDepth == 0);
    // All ones, as from a function that does not answer.
    memset(&g_config[1][0x1C / 4], 0xFF, 0x18);
    for (unsigned int i = 0; i < PciBridgeWindowCount; i++) {
        range = PciReadBridgeWindow(&g_nodes[1], i);
        CHECK(range.Base > range.Limit && g_pciSectionDepth == 0);
    }
}

// A bridge that also passes on what no window covers is no limit. The bridge
// above it still is.
static void
__TestSubtractive(void)
{
    for (unsigned int above = 0; above < 2; above++) {
        __Reset();
        __Bridge(1, 0);
        if (above == 0) {
            __MemoryWindow(1, 0xC1000000, 0xC1FFFFFF);
        }
        __Bridge(2, 1);
        g_headers[2].Interface = PCI_BRIDGE_INTERFACE_SUBTRACTIVE;
        __Child(3, 2);
        __Memory(3, 0, 0xC1000000);
        __Bar(3, 1, PciAddressIo, 1, 0, 0x20);
        __Record(above == 0 ? 1 : 2);
        CHECK(__Reported("BAR1 is missing: I/O size 0x20 at 0x0, not assigned, bridge 0:0:1.0 is closed"));
        if (above == 1) {
            CHECK(__Reported("BAR0 is missing: memory size 0x1000 at 0xc1000000, bridge 0:0:1.0 does not pass it on"));
        }
    }

    // A BAR that is not prefetchable stays out of the prefetchable window, also
    // here.
    __Reset();
    __Bridge(1, 0);
    g_headers[1].Interface = PCI_BRIDGE_INTERFACE_SUBTRACTIVE;
    __PrefetchWindow(1, 0xC2000000, 0xC2FFFFFF);
    __Child(2, 1);
    __Memory(2, 0, 0xC2000000);
    __Record(1);
    CHECK(__Reported("not prefetchable in the prefetchable window of bridge 0:0:1.0"));
}

// A BAR that reads 0 names the nearest closed bridge above it.
static void
__TestUnassigned(void)
{
    __Reset();
    __Bridge(1, 0);
    __Bridge(2, 1);
    __PrefetchWindow(2, 0x410000000ULL, 0x41FFFFFFFULL);
    __Child(3, 2);
    __Memory(3, 0, 0);
    __Bar(3, 1, PciAddressMemory64, 12, 0, 0x1000);
    __Bar(3, 3, PciAddressIo, 1, 0, 0x20);
    __Record(3);
    CHECK(__Reported("BAR0 is missing: memory size 0x1000 at 0x0, not assigned, bridge 0:0:2.0 is closed"));
    CHECK(__Reported("BAR1 is missing: memory64 prefetchable size 0x1000 at 0x0, not assigned, bridge 0:0:1.0 is closed"));
    CHECK(__Reported("BAR3 is missing: I/O size 0x20 at 0x0, not assigned, bridge 0:0:2.0 is closed"));

    __Reset();
    __Bridge(1, 0);
    __MemoryWindow(1, 0xC1000000, 0xC1FFFFFF);
    __IoWindow(1, 0x2000, 0x2FFF);
    __Child(2, 1);
    __Memory(2, 0, 0);
    __Bar(2, 1, PciAddressIo, 1, 0, 0x20);
    __Bar(2, 2, PciAddressMemory32, 8, 0, 0x1000);
    __Record(3);
    CHECK(__CountMissing("not assigned") == 3 && __CountMissing("closed") == 0);
}

// The function whose decoding is on keeps an address that two BARs hold,
// whichever comes first in the scan. Each kind of decoding counts for itself.
static void
__TestDecodingOrder(void)
{
    for (unsigned int on = 1; on <= 2; on++) {
        __Reset();
        __Child(1, 0);
        __Child(2, 0);
        for (unsigned int node = 1; node <= 2; node++) {
            __Memory(node, 0, 0xC0000000);
            __Bar(node, 1, PciAddressIo, 1, 0x6000, 0x20);
        }
        // Memory is on in one function, I/O in the other one.
        __Decode(on, PCI_COMMAND_MMIO);
        __Decode(3 - on, PCI_COMMAND_PORTIO);
        __Record(2);
        CHECK(__Verdict(on, 0) == PciSetupKept && __Verdict(3 - on, 0) == PciSetupMissing);
        CHECK(__Verdict(on, 1) == PciSetupMissing && __Verdict(3 - on, 1) == PciSetupKept);
        CHECK(__Reported(on == 1 ? "PCI 0:0:2.0 BAR0 is missing: memory size 0x1000 at 0xc0000000, overlaps BAR0 of 0:0:1.0" :
                                 "PCI 0:0:1.0 BAR0 is missing: memory size 0x1000 at 0xc0000000, overlaps BAR0 of 0:0:2.0"));
        CHECK(__Reported(on == 1 ? "PCI 0:0:1.0 BAR1 is missing: I/O size 0x20 at 0x6000, overlaps BAR1 of 0:0:2.0" :
                                 "PCI 0:0:2.0 BAR1 is missing: I/O size 0x20 at 0x6000, overlaps BAR1 of 0:0:1.0"));
    }

    // With equal decoding the scan order decides, a bridge before the function
    // behind it. The function behind the bridge decodes here.
    __Reset();
    __Child(1, 0);
    __Child(2, 0);
    __Memory(1, 0, 0xC0000000);
    __Memory(2, 0, 0xC0000000);
    __Record(1);
    CHECK(__Verdict(1, 0) == PciSetupKept && __Verdict(2, 0) == PciSetupMissing);

    __Reset();
    __Bridge(1, 0);
    __MemoryWindow(1, 0xC1000000, 0xC1FFFFFF);
    __Child(2, 1);
    __Child(3, 0);
    __Memory(2, 0, 0xC1000000);
    __Memory(3, 0, 0xC0000000);
    __Decode(2, PCI_COMMAND_MMIO);
    __Record(0);
}

// Where two ranges touch and where they overlap.
static void
__TestOverlap(void)
{
    __Reset();
    __Child(1, 0);
    __Bar(1, 0, PciAddressMemory32, 0, 0xC0002000, 0x2000);
    __Memory(1, 1, 0xC0001000);
    __Memory(1, 2, 0xC0004000);
    __Memory(1, 3, 0xC0003000);
    // The missing BAR3 holds nothing, so BAR4 may have its first address. It
    // overlaps by its size only. I/O and memory never overlap.
    g_windows[0].Length = 0xF0000000;
    __Bar(1, 4, PciAddressIo, 1, 0xC0002000, 0x20);
    __Bar(1, 5, PciAddressMemory32, 0, 0xC0008000, 0x8000);
    __Child(2, 0);
    __Memory(2, 0, 0xC000F000);
    __Bar(2, 1, PciAddressMemory32, 0, 0xC0000000, 0x1000000);
    __Memory(2, 2, 0xC0007000);
    __Record(3);
    CHECK(__Reported("PCI 0:0:1.0 BAR3 is missing: memory size 0x1000 at 0xc0003000, overlaps BAR0 of 0:0:1.0"));
    CHECK(__Reported("PCI 0:0:2.0 BAR0 is missing: memory size 0x1000 at 0xc000f000, overlaps BAR5 of 0:0:1.0"));
    CHECK(__Reported("PCI 0:0:2.0 BAR1 is missing: memory size 0x1000000 at 0xc0000000, overlaps BAR0 of 0:0:1.0"));
    CHECK(__Verdict(2, 2) == PciSetupKept);

    // A window of a sibling bridge counts, also with nothing behind it, and so
    // does the window of a bridge for the bridge's own BAR.
    __Reset();
    __Child(1, 0);
    __Memory(1, 0, 0xC1800000);
    __Bridge(2, 0);
    __MemoryWindow(2, 0xC1000000, 0xC1FFFFFF);
    __Memory(2, 0, 0xC1000000);
    __Memory(2, 1, 0xC2000000);
    __Decode(1, PCI_COMMAND_MMIO);
    __Record(2);
    CHECK(__Reported("PCI 0:0:1.0 BAR0 is missing: memory size 0x1000 at 0xc1800000, overlaps a window of bridge 0:0:2.0"));
    CHECK(__Reported("PCI 0:0:2.0 BAR0 is missing: memory size 0x1000 at 0xc1000000, overlaps a window of bridge 0:0:2.0"));
}

// The windows of two bridges overlap. The first one counts. Behind the second
// one a BAR is only missing in the shared part.
static void
__TestWindowConflict(void)
{
    __Reset();
    __Bridge(1, 0);
    __MemoryWindow(1, 0xC1000000, 0xC1FFFFFF);
    __Child(2, 1);
    __Memory(2, 0, 0xC1800000);
    __Bridge(3, 0);
    __MemoryWindow(3, 0xC1800000, 0xC2FFFFFF);
    // A bridge behind the second one, inside its own part.
    __Bridge(4, 3);
    __MemoryWindow(4, 0xC2000000, 0xC20FFFFF);
    __Child(5, 4);
    __Memory(5, 0, 0xC2000000);
    __Child(6, 3);
    __Memory(6, 0, 0xC1900000);
    __Memory(6, 1, 0xC2800000);
    // On the root bus, in the part of the second one alone.
    __Child(7, 0);
    __Memory(7, 0, 0xC2F00000);
    __Record(1);
    CHECK(__Reported("PCI 0:0:6.0 BAR0 is missing: memory size 0x1000 at 0xc1900000, overlaps a window of bridge 0:0:1.0"));
    CHECK(__Entry(1, PciBridgeWindowMemory, 0)->Verdict == PciSetupKept);
    CHECK(__Entry(3, PciBridgeWindowMemory, 0)->Verdict == PciSetupConflict);
    CHECK(__Entry(4, PciBridgeWindowMemory, 0)->Verdict == PciSetupKept);
    CHECK(__Entry(3, PciBridgeWindowMemory, 0)->Range.Limit == 0xC2FFFFFF);
    // The window still decodes, so it is no free range and counts as open.
    CHECK(__Count(OSSYSLOGLEVEL_DEBUG, "0xc0000000-0xcfffffff, largest gap 0xd000000 at 0xc3000000") == 1);
    CHECK(__Count(OSSYSLOGLEVEL_DEBUG, "3 of 9 bridge windows open") == 1);

    // A third window that only overlaps the second one counts, as nothing
    // before it that counts holds its addresses.
    __Reset();
    __Bridge(1, 0);
    __MemoryWindow(1, 0xC1000000, 0xC1FFFFFF);
    __Bridge(2, 0);
    __MemoryWindow(2, 0xC1800000, 0xC2FFFFFF);
    __Bridge(3, 0);
    __MemoryWindow(3, 0xC2800000, 0xC3FFFFFF);
    __Record(0);
    CHECK(__Entry(2, PciBridgeWindowMemory, 0)->Verdict == PciSetupConflict);
    CHECK(__Entry(3, PciBridgeWindowMemory, 0)->Verdict == PciSetupKept);

    // One bridge may have two windows over the same addresses.
    __Reset();
    __Bridge(1, 0);
    __MemoryWindow(1, 0xC1000000, 0xC1FFFFFF);
    __PrefetchWindow(1, 0xC1000000, 0xC1FFFFFF);
    __Child(2, 1);
    __Memory(2, 0, 0xC1000000);
    __Record(0);
    CHECK(__Entry(1, PciBridgeWindowPrefetchable, 0)->Verdict == PciSetupKept);

    // Ports and memory with the same numbers are no conflict.
    __Reset();
    __Bridge(1, 0);
    __IoWindow(1, 0xC1000000, 0xC1FFFFFF);
    __Bridge(2, 0);
    __MemoryWindow(2, 0xC1000000, 0xC1FFFFFF);
    __Record(0);
    CHECK(__Entry(2, PciBridgeWindowMemory, 0)->Verdict == PciSetupKept);
}

// Functions that S2 leaves alone.
static void
__TestLeftAlone(void)
{
    // Channel 1 uses fixed ports, channel 2 its BARs, then the other way round.
    for (unsigned int native = 0; native < 4; native++) {
        unsigned int first = native & 1 ? PCI_IDE_PRIMARY_NATIVE_MODE : 0;
        unsigned int second = native & 2 ? PCI_IDE_SECONDARY_NATIVE_MODE : 0;

        __Reset();
        __Child(1, 0);
        __Class(1, PCI_CLASS_STORAGE, PCI_STORAGE_SUBCLASS_IDE, 0x80 | first | second);
        for (unsigned int i = 0; i < 5; i++) {
            __Bar(1, i, PciAddressIo, 1, i % 2 ? 0x10 : 0, 0x10);
        }
        __Decode(1, PCI_COMMAND_PORTIO);
        __Record((first ? 2 : 0) + (second ? 2 : 0) + 1);
        CHECK(__Verdict(1, 0) == (first ? PciSetupMissing : PciSetupLeftAlone));
        CHECK(__Verdict(1, 1) == (first ? PciSetupMissing : PciSetupLeftAlone));
        CHECK(__Verdict(1, 2) == (second ? PciSetupMissing : PciSetupLeftAlone));
        CHECK(__Verdict(1, 3) == (second ? PciSetupMissing : PciSetupLeftAlone));
        CHECK(__Verdict(1, 4) == PciSetupMissing);
        // The value in an unused BAR means nothing.
        CHECK(__PciRangeIsEmpty(&__Entry(1, PciBridgeWindowCount, 1)->Range));
    }
    // Another storage controller has no such channels.
    __Reset();
    __Child(1, 0);
    __Class(1, PCI_CLASS_STORAGE, 0x06, 0);
    __Memory(1, 0, 0);
    __Record(1);

    for (unsigned int decoding = 0; decoding < 2; decoding++) {
        __Reset();
        for (unsigned int i = 1; i <= 5; i++) {
            __Child(i, 0);
            __Decode(i, decoding ? PCI_COMMAND_MMIO : 0);
            __Memory(i, 0, 0xE0000000);
            __Memory(i, 1, 0);
        }
        __Class(1, PCI_CLASS_BRIDGE, PCI_BRIDGE_SUBCLASS_HOST, 0);
        __Class(2, PCI_CLASS_NONE, 0, 0);
        __Class(3, PCI_CLASS_PERIPHERAL, PCI_PERIPHERAL_SUBCLASS_PIC, 0x20);
        // Close to the second and third one, but neither.
        __Class(4, PCI_CLASS_NONE, 0xFF, 0);
        __Class(5, PCI_CLASS_PERIPHERAL, 0x01, 0);
        __Record(decoding ? 4 : 6);
        CHECK(__Verdict(1, 0) == PciSetupLeftAlone && __Verdict(1, 1) == PciSetupLeftAlone);
        CHECK(__Verdict(2, 0) == PciSetupLeftAlone);
        CHECK(__Verdict(3, 0) == (decoding ? PciSetupLeftAlone : PciSetupMissing));
        CHECK(__Verdict(4, 0) == PciSetupMissing && __Verdict(5, 0) == PciSetupMissing);
        // It answers at its address while its decoding is on.
        CHECK(__PciRangeIsEmpty(&__Entry(1, PciBridgeWindowCount, 0)->Range) == !decoding);
        CHECK(__PciRangeIsEmpty(&__Entry(1, PciBridgeWindowCount, 1)->Range));
        CHECK(__Count(OSSYSLOGLEVEL_DEBUG, decoding ? " 6 left alone" : " 4 left alone") == 1);
    }

    // An interrupt controller with I/O decoding only.
    __Reset();
    __Child(1, 0);
    __Class(1, PCI_CLASS_PERIPHERAL, PCI_PERIPHERAL_SUBCLASS_PIC, 0x20);
    __Decode(1, PCI_COMMAND_PORTIO);
    __Memory(1, 0, 0xC0000000);
    __Record(0);
    CHECK(__Verdict(1, 0) == PciSetupLeftAlone && __PciRangeIsEmpty(&__Entry(1, PciBridgeWindowCount, 0)->Range));

    // An invalid BAR was reported by the scan.
    __Reset();
    __Child(1, 0);
    __Bar(1, 0, PciAddressMemory64, 4, UINT64_MAX - 0xFFF, 0x2000);
    CHECK(g_nodes[1].Resources.Bars[0].State == PciBarInvalid && g_logCount == 1);
    g_logCount = 0;
    __Record(0);
    CHECK(__Verdict(1, 0) == PciSetupLeftAlone);
}

// The display keeps an address that does not fit while it decodes memory.
static void
__TestDisplay(void)
{
    for (unsigned int decoding = 0; decoding < 2; decoding++) {
        __Reset();
        __Child(1, 0);
        __Class(1, PCI_CLASS_VIDEO, 0, 0);
        __Decode(1, PCI_COMMAND_PORTIO | (decoding ? PCI_COMMAND_MMIO : 0));
        __Memory(1, 0, 0xE0000000);
        __Memory(1, 1, 0);
        __Bar(1, 2, PciAddressIo, 1, 0x10, 0x20);
        __Record(3);
        CHECK(__Count(OSSYSLOGLEVEL_WARNING, ", display, stays") == decoding);
        CHECK(__Count(OSSYSLOGLEVEL_DEBUG, " 0 BARs kept, 3 missing, 0 placed,") == 1);
        CHECK(!decoding || __Reported("BAR0 is missing: memory size 0x1000 at 0xe0000000, outside the host windows, display, stays"));
        CHECK(__Verdict(1, 0) == (decoding ? PciSetupStays : PciSetupMissing));
        CHECK(__Verdict(1, 1) == PciSetupMissing && __Verdict(1, 2) == PciSetupMissing);
        CHECK(__PciRangeIsEmpty(&__Entry(1, PciBridgeWindowCount, 0)->Range) == !decoding);
        CHECK(__PciRangeIsEmpty(&__Entry(1, PciBridgeWindowCount, 1)->Range) && __PciRangeIsEmpty(&__Entry(1, PciBridgeWindowCount, 2)->Range));
    }
    // Another function with the same setup gets no exception.
    __Reset();
    __Child(1, 0);
    __Decode(1, PCI_COMMAND_MMIO);
    __Memory(1, 0, 0xE0000000);
    __Record(1);
    CHECK(__Count(OSSYSLOGLEVEL_WARNING, "display") == 0);
}

// A missing BAR keeps its old range in the record while its function decodes that
// kind. The gap of the window then leaves it out.
static void
__TestOldRange(void)
{
    const struct PciSetupEntry* entry;

    for (unsigned int decoding = 0; decoding < 2; decoding++) {
        __Reset();
        __Child(1, 0);
        __Memory(1, 0, 0xC0000000);
        __Child(2, 0);
        __Bar(2, 0, PciAddressMemory32, 0, 0xC0000000, 0x4000);
        __Bar(2, 1, PciAddressIo, 1, 0x100, 0x20);
        __Decode(1, PCI_COMMAND_MMIO);
        // The other bit is on in both runs, and must not count.
        __Decode(2, decoding ? PCI_COMMAND_MMIO : PCI_COMMAND_PORTIO);
        __Memory(1, 1, 0xC0010000);
        __Record(2);
        CHECK(__Verdict(1, 0) == PciSetupKept);
        entry = __Entry(2, PciBridgeWindowCount, 0);
        CHECK(entry->Verdict == PciSetupMissing && __PciRangeIsEmpty(&entry->Range));
        CHECK(__PciRangeIsEmpty(&entry->OldRange) == !decoding);
        CHECK(!decoding || (entry->OldRange.Base == 0xC0000000 && entry->OldRange.Limit == 0xC0003FFF));
        CHECK(__PciRangeIsEmpty(&__Entry(1, PciBridgeWindowCount, 0)->OldRange));
        entry = __Entry(2, PciBridgeWindowCount, 1);
        CHECK(entry->Verdict == PciSetupMissing && __PciRangeIsEmpty(&entry->OldRange) == decoding);
    }

    // The gap starts after the range that a missing BAR still answers at.
    for (unsigned int decoding = 0; decoding < 2; decoding++) {
        __Reset();
        g_host.Resources.Count = 1;
        g_windows[0] = (struct PciAddressWindow) { PciAddressMemory32, 0, 0xC0000000, 0xC0000000, 0x10000 };
        __Child(1, 0);
        __Memory(1, 0, 0xC0000000);
        __Child(2, 0);
        __Decode(1, PCI_COMMAND_MMIO);
        __Bar(2, 0, PciAddressMemory32, 0, 0xC0000000, 0x4000);
        __Decode(2, decoding ? PCI_COMMAND_MMIO : 0);
        __Record(1);
        CHECK(__Count(OSSYSLOGLEVEL_DEBUG, decoding ? "largest gap 0xc000 at 0xc0004000" :
                                                      "largest gap 0xf000 at 0xc0001000") == 1);
    }
}

// The new policy, the incomplete list and the lost window each have a value, which
// the placement reads.
static void
__TestPlacing(void)
{
    __Reset();
    __Record(0);
    CHECK(g_host.FirmwareSetup->Placing == PciPlacingPossible);
    __Reset();
    g_keptOutState = PciKeptOutIncomplete;
    __Record(0);
    CHECK(g_host.FirmwareSetup->Placing == PciPlacingRangesUnknown);
    __Reset();
    g_host.Resources.Policy = PciHostWindowsFixed;
    __Record(0);
    CHECK(g_host.FirmwareSetup->Placing == PciPlacingWindowLeftOut);
    __Reset();
    g_host.Resources.Count = 0;
    __Record(0);
    CHECK(g_host.FirmwareSetup->Placing == PciPlacingNoWindow);
}

// The largest free range of a window, and the limit of the range lines.
static void
__TestWindowLines(void)
{
    __Reset();
    g_host.Resources.Count = 1;
    g_windows[0] = (struct PciAddressWindow) { PciAddressMemory32, 0, 0xC0000000, 0xC0000000, 0x10000 };
    __Child(1, 0);
    __Memory(1, 0, 0xC0003000);
    __Bar(1, 1, PciAddressMemory32, 0, 0xC0008000, 0x4000);
    // Ranges inside each other and across the end of a BAR.
    g_keptOut[g_keptOutCount++] = (struct PciKeptOutRange) { 0, 0xC0003800, 0xC0004FFF, PciKeptOutHpet, 0 };
    g_keptOut[g_keptOutCount++] = (struct PciKeptOutRange) { 0, 0xC0009000, 0xC0009FFF, PciKeptOutHpet, 0 };
    __Record(0);
    CHECK(__Count(OSSYSLOGLEVEL_DEBUG, "largest gap 0x4000 at 0xc000c000") == 1);
    CHECK(__Count(OSSYSLOGLEVEL_DEBUG, "keep out of") == 2);

    // A small gap at the end does not hide the first one. The I/O BAR has the
    // number of a memory address and does not use it.
    __Reset();
    g_host.Resources.Count = 2;
    g_windows[0] = (struct PciAddressWindow) { PciAddressMemory32, 0, 0xC0000000, 0xC0000000, 0x10000 };
    g_windows[1] = (struct PciAddressWindow) { PciAddressIo, 0, 0xC0000000, 0xC0000000, 0x10000 };
    __Child(1, 0);
    __Memory(1, 0, 0xC0008000);
    __Memory(1, 1, 0xC000E000);
    __Bar(1, 2, PciAddressIo, 1, 0xC0001000, 0x1000);
    __Record(0);
    CHECK(__Count(OSSYSLOGLEVEL_DEBUG, "window memory 0xc0000000-0xc000ffff, largest gap 0x8000 at 0xc0000000") == 1);
    CHECK(__Count(OSSYSLOGLEVEL_DEBUG, "window I/O 0xc0000000-0xc000ffff, largest gap 0xe000 at 0xc0002000") == 1);

    // Full to the last byte, and one byte left.
    for (unsigned int left = 0; left < 2; left++) {
        __Reset();
        g_host.Resources.Count = 1;
        g_windows[0] = (struct PciAddressWindow) { PciAddressMemory32, 0, 0xC0000000, 0xC0000000, 0x10000 };
        g_keptOut[g_keptOutCount++] = (struct PciKeptOutRange) { 0, 0xC0008000, 0xC000FFFF, PciKeptOutHpet, 0 };
        g_keptOut[g_keptOutCount++] = (struct PciKeptOutRange) { 0, 0xC0000000, 0xC0007FFF - left, PciKeptOutHpet, 0 };
        __Record(0);
        CHECK(__Count(OSSYSLOGLEVEL_DEBUG, left ? "largest gap 0x1 at 0xc0007fff" : "0xc0000000-0xc000ffff, full") == 1);
    }

    // One byte is used at the start.
    __Reset();
    g_host.Resources.Count = 1;
    g_windows[0] = (struct PciAddressWindow) { PciAddressMemory32, 0, 0xC0000000, 0xC0000000, 0x10000 };
    g_keptOut[g_keptOutCount++] = (struct PciKeptOutRange) { 0, 0xC0000000, 0xC0000000, PciKeptOutHpet, 0 };
    __Record(0);
    CHECK(__Count(OSSYSLOGLEVEL_DEBUG, "largest gap 0xffff at 0xc0000001") == 1);

    // The largest window there is, and one that ends at the last address.
    __Reset();
    g_host.Resources.Count = 2;
    g_windows[0] = (struct PciAddressWindow) { PciAddressMemory64, 0, 0, 0, UINT64_MAX };
    g_windows[1] = (struct PciAddressWindow) { PciAddressMemory64, 0, 0xFFFFFFFFFFFF0000ULL, 0xFFFFFFFFFFFF0000ULL, 0x10000 };
    g_keptOut[g_keptOutCount++] = (struct PciKeptOutRange) { 0, 0xFFFFFFFFFFFFF000ULL, UINT64_MAX, PciKeptOutHpet, 0 };
    __Record(0);
    CHECK(__Count(OSSYSLOGLEVEL_DEBUG, "window memory 0x0-0xfffffffffffffffe, largest gap 0xfffffffffffff000 at 0x0") == 1);
    CHECK(__Count(OSSYSLOGLEVEL_DEBUG, "0xffffffffffff0000-0xffffffffffffffff, largest gap 0xf000 at 0xffffffffffff0000") == 1);

    // The free range goes up to the last address there is.
    __Reset();
    g_host.Resources.Count = 1;
    g_windows[0] = (struct PciAddressWindow) { PciAddressMemory64, 0, 0xFFFFFFFFFFFF0000ULL, 0xFFFFFFFFFFFF0000ULL, 0x10000 };
    g_keptOut[g_keptOutCount++] = (struct PciKeptOutRange) { 0, 0xFFFFFFFFFFFF0000ULL, 0xFFFFFFFFFFFF0FFFULL, PciKeptOutHpet, 0 };
    __Record(0);
    CHECK(__Count(OSSYSLOGLEVEL_DEBUG, "largest gap 0xf000 at 0xffffffffffff1000") == 1);

    // A host without windows, as a _CRS with no window gives it.
    __Reset();
    g_host.Resources.Count = 0;
    __Child(1, 0);
    __Memory(1, 0, 0xC0000000);
    __Record(1);
    CHECK(__Reported("outside the host windows") && g_logCount == 2);
    CHECK(__Count(OSSYSLOGLEVEL_DEBUG, "no new addresses, the host has no window") == 1);

    // A range that covers one window and blocks a part of another one is not
    // called ignored, whichever window comes first. The first range blocks
    // window 1 and covers window 2, and the second one the other way round.
    __Reset();
    g_keptOut[g_keptOutCount++] = (struct PciKeptOutRange) { 0, 0xB0000000, 0xC0000FFF, PciKeptOutReserved, 0 };
    g_keptOut[g_keptOutCount++] = (struct PciKeptOutRange) { 0, 0xB0FFF000, 0xCFFFFFFF, PciKeptOutReserved, 0 };
    g_keptOut[g_keptOutCount++] = (struct PciKeptOutRange) { 0, 0xC0000000, 0xCFFFFFFF, PciKeptOutReserved, 0 };
    __Record(0);
    CHECK(!strcmp(g_log[0], "pci 0:00-ff: keep out of 0xb0000000-0xc0000fff (other)"));
    CHECK(!strcmp(g_log[1], "pci 0:00-ff: keep out of 0xb0fff000-0xcfffffff (other)"));
    CHECK(!strcmp(g_log[2], "pci 0:00-ff: keep out of 0xc0000000-0xcfffffff (other), covers the window, ignored"));
    CHECK(__Count(OSSYSLOGLEVEL_DEBUG, "keep out of") == 3);

    for (unsigned int more = 0; more < 3; more++) {
        __Reset();
        for (unsigned int i = 0; i < __MAX_LOGGED_RANGES + more; i++) {
            g_keptOut[g_keptOutCount++] = (struct PciKeptOutRange) { 0, 0xC0000000 + i * 0x1000, 0xC0000000 + i * 0x1000,
                                                                     PciKeptOutHpet, 0 };
        }
        // A range outside of every window does not count.
        g_keptOut[g_keptOutCount++] = (struct PciKeptOutRange) { 0, 0xFED00000, 0xFED00FFF, PciKeptOutHpet, 0 };
        __Record(0);
        CHECK(__Count(OSSYSLOGLEVEL_DEBUG, "(HPET)") == __MAX_LOGGED_RANGES);
        CHECK(__Count(OSSYSLOGLEVEL_DEBUG, "more ranges") == (more != 0));
        CHECK(more != 2 || __Count(OSSYSLOGLEVEL_DEBUG, "pci 0:00-ff: keep out of 2 more ranges") == 1);
    }
}

// Hosts without the pass, and a pass that fails.
static void
__TestStates(void)
{
    __Reset();
    __Child(1, 0);
    __Memory(1, 0, 0xE0000000);
    g_host.Resources.Policy = PciHostWindowsAbsent;
    CHECK(PciAssignHostBars(&g_nodes[0]) == OS_EOK);
    CHECK(PciFirmwareSetupRecord(&g_nodes[0]) == 0);
    g_host.Resources.Policy = PciHostWindowsAssignable;
    CHECK(PciFirmwareSetupRecord(&g_nodes[0]) == 0);
    CHECK(g_logCount == 0 && g_callocs == 0 && g_keptOutLoads == 0);
    CHECK(g_host.FirmwareSetupState == PciFirmwareSetupNotRecorded && g_host.FirmwareSetup == NULL);

    // No memory: one error, nothing else, and no second try.
    g_host.Resources.Policy = PciHostWindowsKeepAndFill;
    g_failCalloc = 1;
    CHECK(PciAssignHostBars(&g_nodes[0]) == OS_EOK);
    CHECK(g_logCount == 1 && __Count(OSSYSLOGLEVEL_ERROR, "pci 0:00-ff: no memory to record the firmware setup") == 1);
    CHECK(g_host.FirmwareSetupState == PciFirmwareSetupFailed && g_host.FirmwareSetup == NULL);
    g_failCalloc = 0;
    CHECK(PciAssignHostBars(&g_nodes[0]) == OS_EOK);
    CHECK(g_logCount == 1 && g_callocs == 1 && g_host.FirmwareSetup == NULL);
    // Without a record nothing is refused.
    CHECK(g_nodes[1].Resources.Bars[0].State == PciBarOutsideWindow);
}

// AML runs at every access that is not inside the section. Each time it moves
// the prefetchable window between two places. The record must hold one of them.
static void
__TestCriticalSection(void)
{
    struct PciAddressRange range;

    __Reset();
    __Bridge(1, 0);
    __IoWindow(1, 0x12000, 0x23FFF);
    __PrefetchWindow(1, 0x410000000ULL, 0x41FFFFFFFULL);
    __Child(2, 1);
    __Memory(2, 0, 0);
    __AmlStart();
    __Record(1);
    // One section for each window of the bridge.
    CHECK(g_pciSections == PciBridgeWindowCount);
    __AmlStop();

    __Reset();
    __Bridge(1, 0);
    __PrefetchWindow(1, 0x410000000ULL, 0x41FFFFFFFULL);
    g_movedWindow = 1;
    for (unsigned int i = 0; i < 4; i++) {
        range = PciReadBridgeWindow(&g_nodes[1], PciBridgeWindowPrefetchable);
        CHECK((range.Base == 0x410000000ULL && range.Limit == 0x41FFFFFFFULL) ||
              (range.Base == 0xC2000000ULL && range.Limit == 0xC2FFFFFFULL));
    }
}

int
main(void)
{
    __TestClean();
    __TestHostWindows();
    __TestNestedBridges();
    __TestBridgeWindows();
    __TestReader();
    __TestSubtractive();
    __TestUnassigned();
    __TestDecodingOrder();
    __TestOverlap();
    __TestWindowConflict();
    __TestLeftAlone();
    __TestDisplay();
    __TestOldRange();
    __TestPlacing();
    __TestWindowLines();
    __TestStates();
    __TestCriticalSection();
    __Reset();
    puts("PCI firmware setup: host windows, nested and subtractive bridges, window conflicts, decoding order, overlaps, "
         "functions left alone, the display, log lines and the critical section passed");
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
