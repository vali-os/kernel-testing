/**
 * Host test of the bridge windows that deviced opens on an ACPI host and of the
 * forwarding that it turns on (services/deviced/bus/pci/bridge-windows.c). The whole
 * assignment runs, so the search, the record and the refusals are the real ones.
 *
 * The host is the model in pci_acpi_host_model.inc. It checks every write to a bridge,
 * and after each run that every bridge passes on exactly what works behind it.
 *
 * The runner also builds this file for a 32-bit CPU. The addresses above 4 GiB can't be
 * used there.
 */
#include "pci_acpi_host_model.inc"

#define MIB 0x100000ULL
#define HIGH_BASE (sizeof(uintptr_t) == 8 ? 0x400000000ULL : 0xB0000000ULL)

// The range of a window that was opened, or an empty one.
static struct PciAddressRange
__Opened(
    _In_ unsigned int         node,
    _In_ enum PciBridgeWindow kind)
{
    const struct PciSetupEntry* entry = PciRecordedWindowEntry(g_host.FirmwareSetup, &g_nodes[node], kind);

    return entry->Verdict == PciSetupOpened ? entry->Range : PCI_ADDRESS_RANGE_EMPTY;
}

static int
__OpenedAt(
    _In_ unsigned int         node,
    _In_ enum PciBridgeWindow kind,
    _In_ uint64_t             base,
    _In_ uint64_t             size)
{
    struct PciAddressRange range = __Opened(node, kind);

    return range.Base == base && range.Limit == base + size - 1;
}

static int
__IsClosed(
    _In_ unsigned int         node,
    _In_ enum PciBridgeWindow kind)
{
    return PciRecordedWindowEntry(g_host.FirmwareSetup, &g_nodes[node], kind)->Verdict == PciSetupClosed;
}

static uint16_t
__Command(
    _In_ unsigned int node)
{
    return g_config[node][1] & 7;
}

// One port with a device, as on QEMU when both windows are closed.
static void
__TestOneBridge(void)
{
    char text[96];

    for (unsigned int aml = 0; aml < 2; aml++) {
        __Reset();
        __Bridge(1, 0);
        __Decode(1, PCI_COMMAND_MMIO | PCI_COMMAND_PORTIO);
        __Child(2, 1);
        __Bar(2, 0, 0, 0xC0000000, 0x1000);
        __Bar(2, 2, WIDE | PREFETCH, 0x400000000ULL, MIB);
        __Decode(2, PCI_COMMAND_BUSMASTER);
        if (aml) {
            __AmlStart();
        }
        __Place(2);
        if (aml) {
            __AmlStop();
        }
        // The old addresses are free, as the device does not decode.
        CHECK(__OpenedAt(1, PciBridgeWindowMemory, 0xC0000000, MIB) && __At(2, 0) == 0xC0000000);
        CHECK(__OpenedAt(1, PciBridgeWindowPrefetchable, HIGH_BASE, MIB) && __At(2, 2) == HIGH_BASE);
        CHECK(__Command(1) == 7 && __Command(2) == 0);

        // One write for the normal window. The other one takes three for the test, which
        // runs once, and five to open.
        CHECK(g_windowWrites == 1 + 3 + 5);
        CHECK(__Count(OSSYSLOGLEVEL_DEBUG, "PCI 0:0:1.0 memory window is opened: 0xc0000000-0xc00fffff, size 0x100000") == 1);
        snprintf(text, sizeof(text), "PCI 0:0:1.0 memory64 prefetchable window is opened: 0x%llx-0x%llx, size 0x100000",
            HIGH_BASE, HIGH_BASE + MIB - 1);
        CHECK(__Count(OSSYSLOGLEVEL_DEBUG, text) == 1);
        CHECK(aml || __Count(OSSYSLOGLEVEL_DEBUG, "PCI 0:0:1.0 forwarding is on: command 0x3 is 0x7, "
            "bus mastering turned off in 1 function behind it") == 1);
        CHECK(__Count(OSSYSLOGLEVEL_DEBUG, "0 BARs kept, 2 missing, 2 placed, 0 refused, 0 left alone, 1 bridges, "
            "2 of 3 bridge windows open, 2 opened, new addresses possible") == 1);
        CHECK(__Count(OSSYSLOGLEVEL_WARNING, "") == 0 && __Count(OSSYSLOGLEVEL_ERROR, "") == 0);
    }
}

// Bridges that must keep every register. The model counts the writes.
static void
__TestUntouched(void)
{
    // Open windows and nothing behind, closed windows and nothing behind, and registers
    // that nobody has set. In the second run the forwarding is on.
    for (unsigned int command = 0; command < 8; command += 7) {
        __Reset();
        __Bridge(1, 0);
        __MemoryWindow(1, 0xC1000000, 0xC1FFFFFF);
        __PrefetchWindow(1, 0x410000000ULL, 0x41FFFFFFFULL);
        __IoWindow(1, 0x2000, 0x2FFF);
        __Bridge(2, 0);
        __Bridge(3, 0);
        __PrefetchKind(3, __PrefetchMissing);
        g_config[3][8] = 0;
        // A BAR of the bridge itself is not behind it.
        __Bridge(4, 0);
        __Bar(4, 0, 0, 0xC2000000, 0x1000);
        for (unsigned int i = 1; i <= 4; i++) {
            __Decode(i, command & ~PCI_COMMAND_BUSMASTER);
        }
        __Place(0);
        CHECK(g_writes == 0);
    }

    // BARs that work, and a bridge that passes everything on already.
    __Reset();
    __Bridge(1, 0);
    __MemoryWindow(1, 0xC1000000, 0xC1FFFFFF);
    __IoWindow(1, 0x2000, 0x2FFF);
    __Decode(1, 7);
    __Child(2, 1);
    __Bar(2, 0, 0, 0xC1000000, 0x1000);
    __Bar(2, 1, IO_FLAG, 0x2000, 0x20);
    __Decode(2, 7);
    __Place(0);
    CHECK(g_writes == 0 && __Count(OSSYSLOGLEVEL_DEBUG, "forwarding") == 0);

    // A closed window next to a BAR that works in the other one.
    __Reset();
    __Bridge(1, 0);
    __PrefetchWindow(1, 0x410000000ULL, 0x4100FFFFFULL);
    __Decode(1, 7);
    __Child(2, 1);
    __Bar(2, 0, WIDE | PREFETCH, 0x410000000ULL, 0x1000);
    __Place(0);
    CHECK(g_writes == 0);

    // No I/O window is opened. The BAR is refused and nothing works behind the bridge.
    __Reset();
    __Bridge(1, 0);
    __Child(2, 1);
    __Bar(2, 0, IO_FLAG, 0, 0x20);
    __Place(0);
    CHECK(g_writes == 0);
    CHECK(__Count(OSSYSLOGLEVEL_ERROR, "PCI 0:0:2.0 I/O decoding stays off: BAR0 has no address, size 0x20, "
        "bridge 0:0:1.0 is closed") == 1);

    // The screen may use a display BAR, so it is not missing for a window.
    __Reset();
    __Bridge(1, 0);
    __Child(2, 1);
    __Bar(2, 0, 0, 0xC1000000, 0x1000);
    __Decode(2, PCI_COMMAND_MMIO);
    g_headers[2].Class = PCI_CLASS_VIDEO;
    __Place(0);
    CHECK(g_writes == 0 && __Verdict(2, 0) == PciSetupStays);

    // A BAR with room in an open window. The closed one stays closed and is not tested.
    __Reset();
    __Bridge(1, 0);
    __MemoryWindow(1, 0xC1000000, 0xC10FFFFF);
    __Child(2, 1);
    __Bar(2, 0, WIDE | PREFETCH, 0, 0x1000);
    __Place(1);
    CHECK(g_windowWrites == 0 && __At(2, 0) == 0xC1000000);
}

// What a window is sized for.
static void
__TestLayout(void)
{
    // Sorted by alignment 7 MiB are enough. A small BAR costs a whole block.
    for (unsigned int small = 0; small < 2; small++) {
        __Reset();
        __Bridge(1, 0);
        __Child(2, 1);
        __Bar(2, 0, 0, 0, MIB);
        __Bar(2, 1, 0, 0, 4 * MIB);
        __Bar(2, 2, 0, 0, 2 * MIB);
        if (small) {
            __Bar(2, 3, 0, 0, 0x1000);
        }
        __Place(3 + small);
        CHECK(__OpenedAt(1, PciBridgeWindowMemory, 0xC0000000, (7 + small) * MIB));
        CHECK(__At(2, 1) == 0xC0000000 && __At(2, 2) == 0xC0400000 && __At(2, 0) == 0xC0600000);
    }

    // The alignment is the largest one inside, and not the size. The window behind it is
    // half as large as an aligned one would be.
    __Reset();
    g_windows[1].Length = 0x28000000;
    __Bridge(1, 0);
    __Child(2, 1);
    __Bar(2, 0, 0, 0, 256 * MIB);
    __Bar(2, 1, 0, 0, MIB);
    __Child(3, 0);
    __Bar(3, 0, 0, 0xC0000000, 0x1000);
    __Place(2);
    CHECK(__OpenedAt(1, PciBridgeWindowMemory, 0xD0000000, 257 * MIB));

    // A window of a bridge behind it keeps its size. The next BAR leaves a gap.
    __Reset();
    __Bridge(1, 0);
    __Bridge(2, 1);
    __Child(3, 2);
    __Bar(3, 0, 0, 0, 4 * MIB);
    __Bar(3, 1, 0, 0, MIB);
    __Child(4, 1);
    __Bar(4, 0, 0, 0, 2 * MIB);
    __Place(3);
    CHECK(__OpenedAt(1, PciBridgeWindowMemory, 0xC0000000, 8 * MIB));
    CHECK(__OpenedAt(2, PciBridgeWindowMemory, 0xC0000000, 5 * MIB) && __At(4, 0) == 0xC0600000);

    // The same total in a host window where a wrapped size would find a place.
    for (unsigned int extra = 0; extra < 2; extra++) {
        __Reset();
        g_windows[3] = (struct PciAddressWindow) { PciAddressMemory64, 0, 1ULL << 62, 1ULL << 62, 1ULL << 62 };
        __Bridge(1, 0);
        for (unsigned int i = 0; i < 2; i++) {
            __Child(2 + i, 1);
            __Bar(2 + i, 0, WIDE | PREFETCH, 0, 1ULL << 62);
            __Bar(2 + i, 2, WIDE | PREFETCH, 0, 1ULL << 62);
        }
        if (extra) {
            __Bar(3, 4, WIDE | PREFETCH, 0, MIB);
        }
        __Place(0);
        CHECK(__IsClosed(1, PciBridgeWindowPrefetchable));
    }

    // Two BARs whose sizes don't fit in 64 bits together, one that does, and one that
    // is larger than a normal window can be.
    for (unsigned int run = 0; run < 3; run++) {
        __Reset();
        __Bridge(1, 0);
        __Child(2, 1);
        __Bar(2, 0, WIDE, 0, run == 2 ? 1ULL << 32 : 1ULL << 63);
        if (run == 0) {
            __Bar(2, 2, WIDE, 0, 1ULL << 63);
        }
        // What comes after the overflow must not start again at 0.
        __Bar(2, 4, 0, 0, 0x1000);
        __Place(0);
        CHECK(g_windowWrites == 0 && __IsClosed(1, PciBridgeWindowMemory));
        CHECK(__Count(OSSYSLOGLEVEL_ERROR, "no room for a window of bridge 0:0:1.0") == 1);
    }

    // Windows and BARs of a bus have one order. Equal alignments go as in the scan.
    __Reset();
    __Child(1, 0);
    __Bar(1, 0, 0, 0, MIB);
    __Bridge(2, 0);
    __Child(3, 2);
    __Bar(3, 0, 0, 0, 0x1000);
    __Child(4, 0);
    __Bar(4, 0, 0, 0, MIB);
    __Bridge(5, 0);
    __Child(6, 5);
    __Bar(6, 0, 0, 0, 2 * MIB);
    __Place(4);
    CHECK(__OpenedAt(5, PciBridgeWindowMemory, 0xC0000000, 2 * MIB) && __At(1, 0) == 0xC0200000);
    CHECK(__OpenedAt(2, PciBridgeWindowMemory, 0xC0300000, MIB) && __At(4, 0) == 0xC0400000);
}

// A port and a switch with two ports of different needs.
static void
__TestSwitch(void)
{
    __Reset();
    __Bridge(1, 0);
    __Bridge(2, 1);
    __Bridge(3, 2);
    __Bridge(4, 2);
    __Bridge(5, 2);
    __Child(6, 3);
    __Bar(6, 0, 0, 0, MIB);
    __Bar(6, 2, WIDE | PREFETCH, 0, 2 * MIB);
    __Child(7, 4);
    __Bar(7, 0, 0, 0, 2 * MIB);
    __AmlStart();
    __Place(3);
    __AmlStop();
    for (unsigned int i = 1; i <= 2; i++) {
        CHECK(__OpenedAt(i, PciBridgeWindowMemory, 0xC0000000, 3 * MIB));
        CHECK(__OpenedAt(i, PciBridgeWindowPrefetchable, HIGH_BASE, 2 * MIB));
    }
    CHECK(__OpenedAt(4, PciBridgeWindowMemory, 0xC0000000, 2 * MIB) && __IsClosed(4, PciBridgeWindowPrefetchable));
    CHECK(__OpenedAt(3, PciBridgeWindowMemory, 0xC0200000, MIB));
    CHECK(__OpenedAt(3, PciBridgeWindowPrefetchable, HIGH_BASE, 2 * MIB));
    // The third port has nothing behind it.
    CHECK(__IsClosed(5, PciBridgeWindowMemory) && __Command(5) == 0);
    CHECK(__Command(1) == 6 && __Command(2) == 6 && __Command(3) == 6 && __Command(4) == 6);
    CHECK(__Count(OSSYSLOGLEVEL_DEBUG, "7 of 15 bridge windows open, 7 opened") == 1);

    // Only the inner bridge is closed. Its window goes into the open one.
    __Reset();
    __Bridge(1, 0);
    __MemoryWindow(1, 0xC1000000, 0xC12FFFFF);
    __Bridge(2, 1);
    __Child(3, 1);
    __Bar(3, 0, 0, 0xC1000000, 0x1000);
    __Child(4, 2);
    __Bar(4, 0, 0, 0, MIB);
    __Bar(4, 1, 0, 0, 0x1000);
    __Place(2);
    CHECK(__OpenedAt(2, PciBridgeWindowMemory, 0xC1100000, 2 * MIB));

    // The outermost window without room is named.
    __Reset();
    g_windows[1].Length = MIB;
    __Bridge(1, 0);
    __Bridge(2, 1);
    __Child(3, 2);
    __Bar(3, 0, 0, 0, 2 * MIB);
    __Place(0);
    CHECK(__Count(OSSYSLOGLEVEL_ERROR, "no room for a window of bridge 0:0:1.0") == 1);

    // The prefetchable window of the outer bridge finds no place. That is no reason for a
    // BAR that is not prefetchable. Its reason is the normal window of the same bridge,
    // which stays closed above the open one of the inner bridge.
    __Reset();
    __Bridge(1, 0);
    __Child(2, 1);
    __Bar(2, 0, WIDE | PREFETCH, 0, 1ULL << 33);
    __Bridge(3, 1);
    __MemoryWindow(3, 0xC1000000, 0xC10FFFFF);
    __Child(4, 3);
    __Bar(4, 0, 0, 0xC1000000, 0x1000);
    __Place(0);
    CHECK(__Count(OSSYSLOGLEVEL_ERROR, "PCI 0:0:2.0 memory decoding stays off: BAR0 has no address, size 0x200000000, "
        "no room for a window of bridge 0:0:1.0") == 1);
    CHECK(__Count(OSSYSLOGLEVEL_ERROR, "PCI 0:0:4.0 memory decoding stays off: BAR0 has no address, size 0x1000, "
        "bridge 0:0:1.0 is closed") == 1);

    // All or nothing: one BAR that is too large costs the others their address.
    __Reset();
    __Bridge(1, 0);
    __Child(2, 1);
    __Bar(2, 0, 0, 0, 0x20000000);
    __Child(3, 1);
    __Bar(3, 0, 0, 0, 0x1000);
    __Bar(3, 1, IO_FLAG, 0, 0x20);
    __Place(0);
    CHECK(__Verdict(2, 0) == PciSetupRefused && __Verdict(3, 0) == PciSetupRefused && g_windowWrites == 0);
    // An I/O BAR never waits for a new window.
    CHECK(__Count(OSSYSLOGLEVEL_ERROR, "PCI 0:0:3.0 I/O decoding stays off: BAR0") == 0);
    CHECK(__Count(OSSYSLOGLEVEL_ERROR, "PCI 0:0:3.0 I/O decoding stays off: BAR1 has no address, size 0x20, "
        "bridge 0:0:1.0 is closed") == 1);
}

// Which window is opened for which BAR.
static void
__TestWindowChoice(void)
{
    for (unsigned int kind = __Prefetch64; kind <= __PrefetchMissing; kind++) {
        for (unsigned int flags = 0; flags <= (WIDE | PREFETCH); flags += 4) {
            int narrow = kind == __Prefetch32 || kind == __Prefetch64Narrow;
            int prefetch = (flags & PREFETCH) && (narrow || (kind == __Prefetch64 && (flags & WIDE)));

            __Reset();
            __Bridge(1, 0);
            __PrefetchKind(1, kind);
            // With the forwarding off a window at 0 would be closed first
            // (__TestWindowAtZero).
            __Decode(1, flags & PREFETCH ? 0 : PCI_COMMAND_MMIO);
            __Child(2, 1);
            __Bar(2, 0, flags, 0, 0x1000);
            __Place(1);
            CHECK(__IsClosed(1, prefetch ? PciBridgeWindowMemory : PciBridgeWindowPrefetchable));
            // A normal window needs a host window that is not prefetchable. A narrow one
            // stays below 4 GiB.
            CHECK(!prefetch || __OpenedAt(1, PciBridgeWindowPrefetchable, narrow ? 0xB0000000 : HIGH_BASE, MIB));
            CHECK(prefetch || __OpenedAt(1, PciBridgeWindowMemory, 0xC0000000, MIB));
            // Nothing is tested for a BAR that can't use the window.
            CHECK((flags & PREFETCH) || g_windowWrites == 1);
            CHECK(__Count(OSSYSLOGLEVEL_DEBUG, narrow && prefetch ? "PCI 0:0:1.0 memory prefetchable window is opened" :
                prefetch ? "PCI 0:0:1.0 memory64 prefetchable window is opened" : "PCI 0:0:1.0 memory window is opened") == 1);
        }
    }

    // A window of an unknown kind is not used, and not written.
    __Reset();
    __Bridge(1, 0);
    g_config[1][9] = 0x0002FFF2;
    __Child(2, 1);
    __Bar(2, 0, WIDE | PREFETCH, 0, 0x1000);
    __Place(1);
    CHECK(__OpenedAt(1, PciBridgeWindowMemory, 0xC0000000, MIB) && g_windowWrites == 1);

    // Two bridges on one path that differ. The outer one has a 64-bit window, and the
    // window below it is a 32-bit one, which can't use it.
    __Reset();
    __Bridge(1, 0);
    __Bridge(2, 1);
    __PrefetchKind(2, __Prefetch32);
    __Child(3, 2);
    __Bar(3, 0, WIDE | PREFETCH, 0, 0x1000);
    __Place(1);
    CHECK(__OpenedAt(1, PciBridgeWindowMemory, 0xC0000000, MIB) && __IsClosed(1, PciBridgeWindowPrefetchable));
    CHECK(__OpenedAt(2, PciBridgeWindowPrefetchable, 0xC0000000, MIB) && __IsClosed(2, PciBridgeWindowMemory));

    // A 32-bit BAR has no use for an open window above 4 GiB, so it needs the normal one.
    __Reset();
    __Bridge(1, 0);
    __PrefetchWindow(1, 0x410000000ULL, 0x4100FFFFFULL);
    __Child(2, 1);
    __Bar(2, 0, PREFETCH, 0, 0x1000);
    __Place(1);
    CHECK(__OpenedAt(1, PciBridgeWindowMemory, 0xC0000000, MIB));

    // A bridge that reads all ones does not answer. Nothing is written to it. The BAR on
    // the root bus makes a second round.
    __Reset();
    __Bridge(1, 0);
    for (unsigned int i = 0; i < 16; i++) {
        g_config[1][i] = UINT32_MAX;
    }
    __Child(2, 1);
    __Bar(2, 0, WIDE | PREFETCH, 0, 0x1000);
    __Child(3, 0);
    __Bar(3, 0, 0, 0, 0x1000);
    __Place(1);
    CHECK(g_windowWrites == 0);
    CHECK(__Count(OSSYSLOGLEVEL_ERROR, "PCI 0:0:1.0 does not answer, its memory window stays closed") == 1);
    CHECK(__Count(OSSYSLOGLEVEL_ERROR, "bridge 0:0:1.0 did not take a window") == 1);
}

// Everything that a new window keeps out of lies in a row, one block each.
static void
__TestPlace(void)
{
    __Reset();
    __KeepOut(0xC0000000, 0xC00FFFFF, PciKeptOutHpet);
    __Bridge(1, 0);
    __PrefetchWindow(1, 0xC0400000, 0xC04FFFFF);
    __Bar(1, 0, 0, 0xC0200000, 0x1000);
    __Bridge(2, 0);
    __MemoryWindow(2, 0xC0100000, 0xC01FFFFF);
    // It still answers at its old address, which no bridge passes on.
    __Child(3, 1);
    __Bar(3, 0, 0, 0xC0300000, 0x1000);
    __Decode(3, PCI_COMMAND_MMIO);
    __Place(1);
    CHECK(__OpenedAt(1, PciBridgeWindowMemory, 0xC0500000, MIB) && __At(3, 0) == 0xC0500000);

    // The next window keeps out of the one before.
    __Reset();
    for (unsigned int i = 0; i < 2; i++) {
        __Bridge(1 + i, 0);
        __Child(3 + i, 1 + i);
        __Bar(3 + i, 0, 0, 0, 0x1000);
    }
    __Place(2);
    CHECK(__OpenedAt(1, PciBridgeWindowMemory, 0xC0000000, MIB) && __OpenedAt(2, PciBridgeWindowMemory, 0xC0100000, MIB));

    // A window of the host that only keeps what is in it gets nothing new.
    __Reset();
    g_windows[1].Attributes = PCI_WINDOW_KEEP_ONLY;
    __Bridge(1, 0);
    __Child(2, 1);
    __Bar(2, 0, 0, 0, 0x1000);
    __Place(0);
    CHECK(g_windowWrites == 0);
}

// Bridges with subtractive decode need no window. The BARs behind them need one in the
// bridge above.
static void
__TestSubtractiveBridges(void)
{
    __Reset();
    __Bridge(1, 0);
    __Bridge(2, 1);
    g_headers[2].Interface = PCI_BRIDGE_INTERFACE_SUBTRACTIVE;
    __Child(3, 2);
    __Bar(3, 0, 0, 0, MIB);
    __Bar(3, 1, 0, 0, 4 * MIB);
    __Child(4, 1);
    __Bar(4, 0, 0, 0, 2 * MIB);
    // Behind it is a bridge that needs a window again.
    __Bridge(5, 2);
    __Child(6, 5);
    __Bar(6, 0, 0, 0, 0x1000);
    __Place(4);
    // The bus of the outer bridge comes first, then the one behind the inner bridge.
    CHECK(__OpenedAt(1, PciBridgeWindowMemory, 0xC0000000, 10 * MIB));
    CHECK(__At(4, 0) == 0xC0000000 && __At(3, 1) == 0xC0400000);
    CHECK(__IsClosed(2, PciBridgeWindowMemory) && !__IsClosed(5, PciBridgeWindowMemory));
    CHECK(__Command(2) == 6);

    // The largest BAR is on the inner bus, which is counted last. Its alignment still
    // counts for the window. Function 5 keeps 2 MiB, so the first free address has only
    // the alignment of the outer bus. In a window from there the largest BAR does not fit.
    __Reset();
    __Bridge(1, 0);
    __Bridge(2, 1);
    g_headers[2].Interface = PCI_BRIDGE_INTERFACE_SUBTRACTIVE;
    __Child(3, 2);
    __Bar(3, 0, 0, 0, 4 * MIB);
    __Child(4, 1);
    __Bar(4, 0, 0, 0, 2 * MIB);
    __Bar(4, 1, 0, 0, MIB);
    __Child(5, 0);
    __Bar(5, 0, 0, 0xC0000000, 2 * MIB);
    __Place(3);
    CHECK(__OpenedAt(1, PciBridgeWindowMemory, 0xC0400000, 8 * MIB));
    CHECK(__At(4, 0) == 0xC0400000 && __At(4, 1) == 0xC0600000 && __At(3, 0) == 0xC0800000);

    // On the root bus.
    __Reset();
    __Bridge(1, 0);
    g_headers[1].Interface = PCI_BRIDGE_INTERFACE_SUBTRACTIVE;
    __Child(2, 1);
    __Bar(2, 0, WIDE | PREFETCH, 0, 0x1000);
    __Place(1);
    CHECK(g_windowWrites == 0 && __Command(1) == 6);
}

// The model checks that no write opens a window at a wrong range. This covers what the
// registers can hold before, and new ranges on both sides of 4 GiB.
static void
__TestWriteOrder(void)
{
    static const uint32_t start[][3] = {
        { 0x0001FFF1, 0xFFFFFFFF, 0 }, { 0x0001FFF1, 0, 0 }, { 0x0001FFF1, 5, 3 }, { 0x00010001, 0, 0 },
        { 0x80018001, 5, 4 }, { 0x00010001, 0, 7 }
    };

    for (unsigned int i = 0; i < SIZEOF_ARRAY(start); i++) {
        for (unsigned int low = 0; low < 2; low++) {
            __Reset();
            g_host.Resources.Count = low ? 3 : 4;
            __Bridge(1, 0);
            memcpy(&g_config[1][9], start[i], sizeof(start[i]));
            __Child(2, 1);
            __Bar(2, 0, WIDE | PREFETCH, 0, 0x1000);
            __Place(1);
            CHECK(__OpenedAt(1, PciBridgeWindowPrefetchable, low ? 0xB0000000 : HIGH_BASE, MIB));
            CHECK(g_windowWrites == 3 + 5);
        }
    }

    // A normal window that nobody has set.
    __Reset();
    __Bridge(1, 0);
    g_config[1][8] = 0;
    __Child(2, 1);
    __Bar(2, 0, 0, 0, 0x1000);
    __Place(1);
    CHECK(__OpenedAt(1, PciBridgeWindowMemory, 0xC0000000, MIB));
}

// A window that does not take its range. It is closed again, and the BAR behind it gets its
// try at the other window. Nothing else is placed in the first round, so only the window
// that failed makes the second one.
static void
__TestLostWrites(void)
{
    static const struct {
        unsigned int Register;
        unsigned int After;
        uint32_t     Flags;
    } lost[] = {
        { 0x20, 0, 0 }, { 0x24, 1, WIDE | PREFETCH }, { 0x28, 2, WIDE | PREFETCH }, { 0x2C, 2, WIDE | PREFETCH }
    };

    // The last two are 0 in a range below 4 GiB, which a 32-bit CPU gets. One write is
    // lost, or all from there on.
    for (unsigned int i = 0; i < (sizeof(uintptr_t) == 8 ? 4 : 2); i++) {
        for (unsigned int writes = 1; writes <= 100; writes += 99) {
            int prefetch = lost[i].Flags != 0;

            __Reset();
            __Bridge(1, 0);
            __Child(2, 1);
            __Bar(2, 0, lost[i].Flags, 0, 0x1000);
            g_stuckRegister = 256 + lost[i].Register;
            g_stuckAfter = lost[i].After;
            g_stuckWrites = writes;
            __Place(prefetch);
            CHECK(__IsClosed(1, prefetch ? PciBridgeWindowPrefetchable : PciBridgeWindowMemory));
            CHECK(__Count(OSSYSLOGLEVEL_ERROR, " reads back 0x") == 1 && __Count(OSSYSLOGLEVEL_ERROR, ", it is not used") == 1);
            CHECK(__Count(OSSYSLOGLEVEL_ERROR, "") == 2U - prefetch);
            if (prefetch) {
                CHECK(__OpenedAt(1, PciBridgeWindowMemory, 0xC0000000, MIB) && __At(2, 0) == 0xC0000000);
            } else {
                CHECK(__Count(OSSYSLOGLEVEL_ERROR, "bridge 0:0:1.0 did not take a window") == 1);
            }
        }
    }

    // The upper half of the base loses a bit, and the lower halves can't be closed again
    // after that. The upper half alone still closes the window.
    if (sizeof(uintptr_t) == 8) {
        __Reset();
        __Bridge(1, 0);
        g_brokenUpperBase[1] = 4;
        g_stuckRegister = 256 + 0x24;
        g_stuckAfter = 2;
        g_stuckWrites = 100;
        __Child(2, 1);
        __Bar(2, 0, WIDE | PREFETCH, 0, 0x1000);
        __Place(1);
        CHECK(g_config[1][9] == 0x00010001 && g_config[1][10] == 0xFFFFFFFB && g_config[1][11] == 0);
        CHECK(__At(2, 0) == 0xC0000000);
    }

    // There is no other window for a plain BAR. A normal window that takes nothing reads
    // 0 before and after, which is a window at 0 and not a closed one.
    __Reset();
    __Bridge(1, 0);
    g_config[1][8] = 0;
    g_stuckRegister = 256 + 0x20;
    g_stuckWrites = 100;
    __Child(2, 1);
    __Bar(2, 0, 0, 0, 0x1000);
    __Place(0);
    CHECK(__Count(OSSYSLOGLEVEL_ERROR, "bridge 0:0:1.0 did not take a window") == 1);

    // The fallback goes up the path. The outer bridge opens its normal window for the
    // normal window of the inner one in the second round.
    __Reset();
    __Bridge(1, 0);
    __Bridge(2, 1);
    __Child(3, 2);
    __Bar(3, 0, WIDE | PREFETCH, 0, 0x1000);
    g_stuckRegister = 2 * 256 + 0x24;
    g_stuckAfter = 1;
    g_stuckWrites = 100;
    __Place(1);
    CHECK(__OpenedAt(1, PciBridgeWindowMemory, 0xC0000000, MIB) && __OpenedAt(2, PciBridgeWindowMemory, 0xC0000000, MIB));
    CHECK(__At(3, 0) == 0xC0000000);

    // The base loses its highest bit, so the window is open at a wrong range after the
    // write. It can be closed, or it can't. The host stops only then, and nothing is
    // written after that.
    for (unsigned int stop = 0; stop < 2; stop++) {
        unsigned int writes;

        __Reset();
        __Bridge(1, 0);
        g_brokenWindow[1] = 0x8000;
        g_config[1][8] = 0x7FF0;
        __Child(2, 1);
        __Bar(2, 0, 0, 0, 0x1000);
        __Bar(2, 2, 0, 0, 0x1000);
        if (!stop) {
            __Place(0);
            CHECK(__Count(OSSYSLOGLEVEL_ERROR, "PCI 0:0:1.0 memory window at 0xc0000000 reads back 0x0:0x0:0xc0004000 after "
                "writing 0x0:0x0:0xc000c000, it is not used") == 1);
            continue;
        }
        g_stuckRegister = 256 + 0x20;
        g_stuckAfter = 1;
        g_stuckWrites = 1;
        __StartWindows();
        CHECK(PciAssignHostBars(&g_nodes[0]) == OS_EUNKNOWN);
        CHECK(g_host.Status.State == PciHostConfigurationUnknown);
        CHECK(__Count(OSSYSLOGLEVEL_ERROR, "PCI 0:0:1.0: a memory window could not be closed and reads 0x0:0x0:0xc0004000, the "
            "host configuration is unknown and the host is blocked until teardown") == 1);
        CHECK(__Command(1) == 0);
        writes = g_writes;
        CHECK(PciAssignHostBars(&g_nodes[0]) == OS_ENOTSUPPORTED && g_writes == writes);
    }
}

// Windows that find a place later, and BARs that are not counted.
static void
__TestRounds(void)
{
    // Function 1 answers where the window has to go, and moves away.
    __Reset();
    g_host.Resources.Count = 3;
    g_windows[1].Length = MIB;
    g_windows[2].Length = 2 * MIB;
    __Child(1, 0);
    __Bar(1, 0, 0, 0xB0000000, 0x1000);
    __Decode(1, PCI_COMMAND_MMIO);
    __Bridge(2, 0);
    __Child(3, 2);
    __Bar(3, 0, WIDE | PREFETCH, 0, 2 * MIB);
    __Place(2);
    CHECK(__OpenedAt(2, PciBridgeWindowPrefetchable, 0xB0000000, 2 * MIB) && __At(1, 0) == 0xC0000000);
    // The test of the window ran in the first round only.
    CHECK(g_windowWrites == 3 + 5);

    // Function 1 is too large and is refused. Its old address is free after that.
    __Reset();
    g_host.Resources.Count = 2;
    g_windows[1].Length = 2 * MIB;
    __Child(1, 0);
    __Bar(1, 0, 0, 0xC0000000, 4 * MIB);
    __Decode(1, PCI_COMMAND_MMIO);
    __Bridge(2, 0);
    __Child(3, 2);
    __Bar(3, 0, 0, 0, 2 * MIB);
    __Place(1);
    CHECK(__OpenedAt(2, PciBridgeWindowMemory, 0xC0000000, 2 * MIB) && __Verdict(1, 0) == PciSetupRefused);

    // Function 3 fits into the open window at first. The window that is opened for function
    // 5 takes the place, and function 5 can't be written then. So nothing was placed in
    // this round, and function 3 still gets the other window in the next one.
    __Reset();
    __Bridge(1, 0);
    __MemoryWindow(1, 0xC1000000, 0xC11FFFFF);
    __Bridge(2, 1);
    __Child(5, 2);
    __Bar(5, 0, 0, 0, MIB);
    __Bar(5, 1, 0, 0, MIB);
    __Decode(5, PCI_COMMAND_MMIO);
    g_fixedCommand[5] = PCI_COMMAND_MMIO;
    __Child(3, 1);
    __Bar(3, 0, WIDE | PREFETCH, 0, MIB);
    __Place(1);
    CHECK(__OpenedAt(2, PciBridgeWindowMemory, 0xC1000000, 2 * MIB));
    CHECK(__OpenedAt(1, PciBridgeWindowPrefetchable, HIGH_BASE, MIB) && __At(3, 0) == HIGH_BASE);

    // Function 2 answers where its own window would have to go, and there is no other
    // place. It is refused, and nobody needs the window after that.
    __Reset();
    g_windows[1].Length = 2 * MIB;
    __Bridge(1, 0);
    __Child(2, 1);
    __Bar(2, 0, 0, 0xC0000000, 2 * MIB);
    __Decode(2, PCI_COMMAND_MMIO);
    __Place(0);
    CHECK(g_windowWrites == 0 && __Verdict(2, 0) == PciSetupRefused);

    // Function 2 answers and is too large for the window of the host. Once it is refused
    // the window is counted again without it, and function 3 fits. The same when its
    // decoding can't be turned off, as it is not tried again then.
    for (unsigned int stuck = 0; stuck < 2; stuck++) {
        __Reset();
        g_windows[1].Length = 2 * MIB;
        __Bridge(1, 0);
        __Child(2, 1);
        __Bar(2, 0, 0, 0, 4 * MIB);
        __Decode(2, PCI_COMMAND_MMIO);
        g_fixedCommand[2] = stuck ? PCI_COMMAND_MMIO : 0;
        __Child(3, 1);
        __Bar(3, 0, 0, 0, 0x1000);
        __Place(1);
        CHECK(__OpenedAt(1, PciBridgeWindowMemory, 0xC0000000, MIB) && __At(3, 0) == 0xC0000000);
        CHECK(__Verdict(2, 0) == (stuck ? PciSetupMissing : PciSetupRefused));
    }
}

// Layouts in which a prefetchable BAR takes a place that was counted for another BAR. One
// of them is refused then (docs/pci-bar-assignment-design.md, "As built in S3").
static void
__TestTakenPlace(void)
{
    // The 32-bit BAR is counted in the normal window. But the 64-bit window got a range
    // below 4 GiB here, and the search prefers that one for it. The window of the inner
    // bridge finds no place after that.
    __Reset();
    g_host.Resources.Count = 3;
    __Bridge(1, 0);
    __Child(2, 1);
    __Bar(2, 0, PREFETCH, 0, MIB);
    __Bridge(3, 1);
    __Child(4, 3);
    for (unsigned int i = 0; i < 6; i += 2) {
        __Bar(4, i, WIDE | PREFETCH, 0, MIB);
    }
    __Place(1);
    CHECK(__OpenedAt(1, PciBridgeWindowPrefetchable, 0xB0000000, 3 * MIB) && __At(2, 0) == 0xB0000000);
    CHECK(__OpenedAt(1, PciBridgeWindowMemory, 0xC0000000, MIB));
    CHECK(__Count(OSSYSLOGLEVEL_ERROR, "PCI 0:0:4.0 memory decoding stays off: BAR0 and 2 more have no address, "
        "size 0x100000, no room for a window of bridge 0:0:3.0") == 1);

    // The prefetchable window does not take its range in the round in which the normal one is
    // opened for BAR2 alone. BAR0 takes the place there.
    __Reset();
    __Bridge(1, 0);
    __Child(2, 1);
    __Bar(2, 0, WIDE | PREFETCH, 0, MIB);
    __Bar(2, 2, 0, 0, MIB);
    g_stuckRegister = 256 + 0x24;
    g_stuckAfter = 1;
    g_stuckWrites = 100;
    __Place(1);
    CHECK(__OpenedAt(1, PciBridgeWindowMemory, 0xC0000000, MIB) && __At(2, 0) == 0xC0000000);
    CHECK(__Verdict(2, 2) == PciSetupRefused);

    // Firmware opened the normal window outside and the prefetchable one inside. BAR0 is not
    // counted, as it has an open window. The normal window that is opened for BAR1 lies
    // lower, so BAR0 takes it.
    __Reset();
    __Bridge(1, 0);
    __MemoryWindow(1, 0xC1000000, 0xC1FFFFFF);
    __Bridge(2, 1);
    __PrefetchWindow(2, 0xC1800000, 0xC1FFFFFF);
    __Child(3, 2);
    __Bar(3, 0, PREFETCH, 0, MIB);
    __Bar(3, 1, 0, 0, MIB);
    __Place(1);
    CHECK(__OpenedAt(2, PciBridgeWindowMemory, 0xC1000000, MIB) && __At(3, 0) == 0xC1000000);
    CHECK(__Verdict(3, 1) == PciSetupRefused);
}

// Which bridges pass what on.
static void
__TestForwarding(void)
{
    // One kind of BAR turns on one kind of forwarding. Other bits of the command stay.
    for (unsigned int kinds = 0; kinds < 4; kinds++) {
        __Reset();
        for (unsigned int i = 1; i <= 2; i++) {
            __Bridge(i, i - 1);
            __MemoryWindow(i, 0xC1000000, 0xC10FFFFF);
            __IoWindow(i, 0x2000, 0x2FFF);
            __Decode(i, PCI_COMMAND_INTDISABLE);
        }
        __Child(3, 2);
        if (kinds & 1) {
            __Bar(3, 0, IO_FLAG, 0x2000, 0x20);
        }
        if (kinds & 2) {
            __Bar(3, 1, 0, 0xC1000000, 0x1000);
        }
        __Place(0);
        CHECK(__Command(1) == (kinds ? kinds | PCI_COMMAND_BUSMASTER : 0) && __Command(2) == __Command(1));
        CHECK((g_config[1][1] & PCI_COMMAND_INTDISABLE) && __Command(3) == 0);
    }

    // Two bridges side by side. Behind the first one nothing works: the function has a
    // refused BAR, so the BAR that has an address does not answer either.
    __Reset();
    for (unsigned int i = 1; i <= 2; i++) {
        __Bridge(i, 0);
        __MemoryWindow(i, 0xC1000000 + i * MIB, 0xC10FFFFF + i * MIB);
        __Child(2 + i, i);
        __Bar(2 + i, 0, 0, 0xC1000000 + i * MIB, 0x1000);
    }
    __Bar(3, 1, 0, 0, 2 * MIB);
    __Place(0);
    CHECK(__Command(1) == 0 && __Command(2) == 6 && __Verdict(3, 0) == PciSetupKept);

    // Functions that are left alone don't count, and neither does a display that stays.
    __Reset();
    __Bridge(1, 0);
    __MemoryWindow(1, 0xC1000000, 0xC10FFFFF);
    __Child(2, 1);
    __Bar(2, 0, 0, 0xC1000000, 0x1000);
    g_headers[2].Class = PCI_CLASS_NONE;
    __Child(3, 1);
    __Bar(3, 0, 0, 0xC2000000, 0x1000);
    __Decode(3, PCI_COMMAND_MMIO);
    g_headers[3].Class = PCI_CLASS_VIDEO;
    __Place(0);
    CHECK(__Command(1) == 0);

    // A bridge behind it counts like any other function.
    __Reset();
    __Bridge(1, 0);
    __MemoryWindow(1, 0xC1000000, 0xC10FFFFF);
    __Bridge(2, 1);
    __Bar(2, 0, 0, 0xC1000000, 0x1000);
    __Place(0);
    CHECK(__Command(1) == 6 && __Command(2) == 0);
}

// The DMA of what firmware left running behind a bridge.
static void
__TestBusMastering(void)
{
    // The outer bridge has bus mastering and the next one has not. Function 4 is beside
    // the next one and keeps its own. Functions 5 and 6 are behind it.
    __Reset();
    for (unsigned int i = 1; i <= 3; i++) {
        __Bridge(i, i - 1);
        __MemoryWindow(i, 0xC1000000 + i * MIB, 0xC1FFFFFF);
        __Decode(i, i == 2 ? PCI_COMMAND_MMIO : PCI_COMMAND_MMIO | PCI_COMMAND_BUSMASTER);
        __Child(3 + i, i);
        __Bar(3 + i, 0, 0, 0xC1000000 + i * MIB, 0x1000);
        __Decode(3 + i, PCI_COMMAND_MMIO | PCI_COMMAND_BUSMASTER);
    }
    // One without a BAR can do DMA too, and one that does not answer is not written.
    __Child(7, 3);
    __Decode(7, PCI_COMMAND_BUSMASTER);
    __Child(8, 3);
    __Decode(8, 0xFFFFFFFF);
    __Child(9, 3);
    __Decode(9, PCI_COMMAND_PORTIO);
    __Place(0);
    CHECK(__Command(4) == 6 && __Command(5) == 2 && __Command(6) == 2 && __Command(7) == 0);
    CHECK(__Command(1) == 6 && __Command(2) == 6 && __Command(3) == 6);
    CHECK(g_writes == 3 + 1);
    CHECK(__Count(OSSYSLOGLEVEL_DEBUG, "PCI 0:0:2.0 forwarding is on: command 0x2 is 0x6, "
        "bus mastering turned off in 3 functions behind it") == 1);

    // The same with AML on its thread.
    __Reset();
    __Bridge(1, 0);
    __MemoryWindow(1, 0xC1000000, 0xC10FFFFF);
    __Child(2, 1);
    __Bar(2, 0, 0, 0xC1000000, 0x1000);
    __Decode(2, PCI_COMMAND_MMIO | PCI_COMMAND_BUSMASTER);
    __AmlStart();
    __Place(0);
    __AmlStop();
    CHECK(__Command(1) == 6 && __Command(2) == 2);

    // A bridge that has bus mastering but no forwarding. Nothing starts anew.
    __Reset();
    __Bridge(1, 0);
    __MemoryWindow(1, 0xC1000000, 0xC10FFFFF);
    __Decode(1, PCI_COMMAND_BUSMASTER);
    __Child(2, 1);
    __Bar(2, 0, 0, 0xC1000000, 0x1000);
    __Decode(2, PCI_COMMAND_BUSMASTER);
    __Place(0);
    CHECK(__Command(1) == 6 && __Command(2) == PCI_COMMAND_BUSMASTER && g_writes == 1);
}

// A bridge that does not take the bits, and what is behind it and beside it.
static void
__TestStuckBridge(void)
{
    for (unsigned int stop = 0; stop < 2; stop++) {
        __Reset();
        for (unsigned int i = 1; i <= 3; i++) {
            __Bridge(i, i == 3 ? 0 : i - 1);
            __MemoryWindow(i, i == 3 ? 0xC2000000 : 0xC1000000, i == 3 ? 0xC20FFFFF : 0xC10FFFFF);
        }
        __Child(4, 2);
        __Bar(4, 0, 0, 0xC1000000, 0x1000);
        __Child(5, 3);
        __Bar(5, 0, 0, 0xC2000000, 0x1000);
        g_missingCommand[1] = PCI_COMMAND_BUSMASTER;
        g_staysOff[1] = g_staysOff[2] = 7;
        if (!stop) {
            __Place(0);
            CHECK(__Command(1) == 0 && __Command(2) == 0 && __Command(3) == 6);
            CHECK(__Count(OSSYSLOGLEVEL_ERROR, "PCI 0:0:1.0 forwarding can't be turned on: command 0x0 reads 0x2 after "
                "writing 0x6, and 0x0 now") == 1);
            continue;
        }

        // The old command is not taken either.
        g_stuckRegister = 256 + PCI_COMMAND_OFFSET;
        g_stuckAfter = 1;
        g_stuckWrites = 1;
        __StartWindows();
        CHECK(PciAssignHostBars(&g_nodes[0]) == OS_EUNKNOWN);
        CHECK(g_host.Status.State == PciHostConfigurationUnknown && __Command(3) == 0);
        CHECK(__Count(OSSYSLOGLEVEL_ERROR, "the host is blocked until teardown") == 1);
        CHECK(PciAssignHostBars(&g_nodes[0]) == OS_ENOTSUPPORTED && __Command(3) == 0);
    }

    // The inner bridge can't be put back. That ends the walk from below as well.
    __Reset();
    __Bridge(1, 0);
    __MemoryWindow(1, 0xC1000000, 0xC10FFFFF);
    __Bridge(2, 1);
    __MemoryWindow(2, 0xC1000000, 0xC10FFFFF);
    __Child(3, 2);
    __Bar(3, 0, 0, 0xC1000000, 0x1000);
    __Bridge(4, 0);
    __MemoryWindow(4, 0xC2000000, 0xC20FFFFF);
    __Child(5, 4);
    __Bar(5, 0, 0, 0xC2000000, 0x1000);
    g_missingCommand[2] = PCI_COMMAND_BUSMASTER;
    g_stuckRegister = 2 * 256 + PCI_COMMAND_OFFSET;
    g_stuckAfter = 1;
    g_stuckWrites = 1;
    __StartWindows();
    CHECK(PciAssignHostBars(&g_nodes[0]) == OS_EUNKNOWN && __Command(4) == 0);
}

// A closed window above one that firmware left open. Both stay, and what is behind the open
// one is refused. A BAR beside it still gets a window, which keeps clear of the open one.
static void
__TestOpenBelowClosed(void)
{
    for (unsigned int beside = 0; beside < 2; beside++) {
        __Reset();
        __Bridge(1, 0);
        __Bridge(2, 1);
        __MemoryWindow(2, 0xC0000000, 0xC00FFFFF);
        __Child(3, 2);
        __Bar(3, 0, 0, 0xC0000000, 0x1000);
        __Bar(3, 1, 0, 0, 0x1000);
        if (beside) {
            __Child(4, 1);
            __Bar(4, 0, 0, 0, 0x1000);
        }
        __Place(beside);
        CHECK(__Verdict(3, 0) == PciSetupRefused && __Verdict(3, 1) == PciSetupRefused);
        CHECK(beside || g_writes == 0);
        CHECK(!beside || __OpenedAt(1, PciBridgeWindowMemory, 0xC0100000, MIB));
        CHECK(beside || __Count(OSSYSLOGLEVEL_ERROR, "PCI 0:0:3.0 memory decoding stays off: BAR0 and 1 more have no address, "
            "size 0x1000, bridge 0:0:1.0 is closed") == 1);
    }

    // A prefetchable BAR behind the open window has another way: the prefetchable windows of
    // both bridges are closed. The normal ones stay as they are.
    __Reset();
    __Bridge(1, 0);
    __Bridge(2, 1);
    __MemoryWindow(2, 0xC0000000, 0xC00FFFFF);
    __Child(3, 2);
    __Bar(3, 0, WIDE | PREFETCH, 0, 0x1000);
    __Place(1);
    CHECK(__OpenedAt(1, PciBridgeWindowPrefetchable, HIGH_BASE, MIB) && __OpenedAt(2, PciBridgeWindowPrefetchable, HIGH_BASE, MIB));
    CHECK(__IsClosed(1, PciBridgeWindowMemory) && __At(3, 0) == HIGH_BASE);
}

// A prefetchable BAR that finds no place in the open window of a bridge gets the closed one
// opened.
static void
__TestOtherWindow(void)
{
    // The open one is the normal or the prefetchable window. The BAR is too large for it.
    for (unsigned int prefetch = 0; prefetch < 2; prefetch++) {
        __Reset();
        __Bridge(1, 0);
        if (prefetch) {
            __PrefetchWindow(1, 0xC1000000, 0xC10FFFFF);
        } else {
            __MemoryWindow(1, 0xC1000000, 0xC10FFFFF);
        }
        __Child(2, 1);
        __Bar(2, 0, WIDE | PREFETCH, 0, 4 * MIB);
        __Place(1);
        CHECK(__OpenedAt(1, prefetch ? PciBridgeWindowMemory : PciBridgeWindowPrefetchable,
            prefetch ? 0xC0000000 : HIGH_BASE, 4 * MIB));
    }

    // The table of the windows still counts: a 32-bit BAR does not get a 64-bit window,
    // and a plain BAR has no other window at all.
    for (unsigned int flags = 0; flags <= PREFETCH; flags += PREFETCH) {
        for (unsigned int narrow = 0; narrow < 2; narrow++) {
            int opens = flags != 0 && narrow;

            __Reset();
            __Bridge(1, 0);
            __PrefetchKind(1, narrow ? __Prefetch32 : __Prefetch64);
            __Decode(1, PCI_COMMAND_MMIO);
            __MemoryWindow(1, 0xC1000000, 0xC10FFFFF);
            __Child(2, 1);
            __Bar(2, 0, flags, 0, 4 * MIB);
            __Place(opens);
            CHECK(opens == !__IsClosed(1, PciBridgeWindowPrefetchable));
            CHECK(opens || __Count(OSSYSLOGLEVEL_ERROR, "no room behind bridge 0:0:1.0") == 1);
        }
    }

    // Two BARs that fit alone but not together. The second one gets the new window, which
    // is only sized for this one.
    __Reset();
    __Bridge(1, 0);
    __MemoryWindow(1, 0xC1000000, 0xC10FFFFF);
    __Child(2, 1);
    __Bar(2, 0, WIDE | PREFETCH, 0, MIB);
    __Bar(2, 2, WIDE | PREFETCH, 0, MIB);
    __Place(2);
    CHECK(__At(2, 0) == 0xC1000000 && __OpenedAt(1, PciBridgeWindowPrefetchable, HIGH_BASE, MIB) && __At(2, 2) == HIGH_BASE);

    // The same for the window of a bridge behind it. It goes into the open window when it
    // fits there.
    for (unsigned int large = 0; large < 2; large++) {
        __Reset();
        __Bridge(1, 0);
        __MemoryWindow(1, 0xC1000000, 0xC10FFFFF);
        __Bridge(2, 1);
        __Child(3, 2);
        __Bar(3, 0, WIDE | PREFETCH, 0, large ? 2 * MIB : MIB);
        __Place(1);
        CHECK(__At(3, 0) == (large ? HIGH_BASE : 0xC1000000));
        CHECK(__IsClosed(1, PciBridgeWindowPrefetchable) == !large);
    }

    // No room for the other window either.
    __Reset();
    __Bridge(1, 0);
    __MemoryWindow(1, 0xC1000000, 0xC10FFFFF);
    __Child(2, 1);
    __Bar(2, 0, WIDE | PREFETCH, 0, 1ULL << 33);
    __Place(0);
    CHECK(__Count(OSSYSLOGLEVEL_ERROR, "no room for a window of bridge 0:0:1.0") == 1);
}

// A function that keeps its bus mastering behind a bridge that has none.
static void
__TestRunningDma(void)
{
    // The bridge still passes memory on, and so does the one behind it, which had bus
    // mastering. The next bridge on the root bus gets everything.
    __Reset();
    for (unsigned int i = 1; i <= 3; i++) {
        __Bridge(i, i == 2 ? 1 : 0);
        __MemoryWindow(i, i == 3 ? 0xC2000000 : 0xC1000000, i == 3 ? 0xC20FFFFF : 0xC10FFFFF);
        __Child(3 + i, i);
        __Bar(3 + i, 0, 0, (i == 3 ? 0xC2000000 : 0xC1000000) + (i == 2 ? 0 : 0x1000), 0x1000);
        __Decode(3 + i, PCI_COMMAND_BUSMASTER);
    }
    // Function 4 lies beside the inner window.
    __MemoryWindow(1, 0xC1000000, 0xC11FFFFF);
    __Bar(4, 0, 0, 0xC1100000, 0x1000);
    __Decode(2, PCI_COMMAND_BUSMASTER);
    g_fixedCommand[5] = PCI_COMMAND_BUSMASTER;
    g_staysOff[1] = PCI_COMMAND_BUSMASTER;
    __StartWindows();
    CHECK(PciAssignHostBars(&g_nodes[0]) == OS_EOK);
    CHECK(__Command(1) == 2 && __Command(2) == 6 && __Command(3) == 6 && __Command(6) == 0);
    CHECK(__Count(OSSYSLOGLEVEL_ERROR, "PCI 0:0:5.0 bus mastering can't be turned off, command 0x4 reads 0x4 after writing "
        "0x0") == 1);
    CHECK(__Count(OSSYSLOGLEVEL_ERROR, "PCI 0:0:1.0 stays without bus mastering, a function behind the bridge keeps its own") == 1);
    CHECK(__Count(OSSYSLOGLEVEL_ERROR, "") == 2);

    // The bridge passes memory on already, so nothing is left to write to it. The bridge
    // behind it is still visited.
    __Reset();
    for (unsigned int i = 1; i <= 2; i++) {
        __Bridge(i, i - 1);
        __MemoryWindow(i, 0xC1000000, 0xC10FFFFF);
    }
    __Decode(1, PCI_COMMAND_MMIO);
    __Decode(2, PCI_COMMAND_BUSMASTER);
    __Child(3, 2);
    __Bar(3, 0, 0, 0xC1000000, 0x1000);
    __Decode(3, PCI_COMMAND_BUSMASTER);
    g_fixedCommand[3] = PCI_COMMAND_BUSMASTER;
    __StartWindows();
    CHECK(PciAssignHostBars(&g_nodes[0]) == OS_EOK);
    CHECK(__Command(1) == 2 && __Command(2) == 6);
}

// Forwarding that would do harm. Each kind is decided alone.
static void
__TestUnsafeForwarding(void)
{
    // A BAR of the bridge itself has no address. Behind it are a bridge and BARs of both
    // kinds.
    for (unsigned int io = 0; io < 2; io++) {
        __Reset();
        for (unsigned int i = 1; i <= 2; i++) {
            __Bridge(i, i - 1);
            __MemoryWindow(i, 0xC1000000, 0xC10FFFFF);
            __IoWindow(i, 0x2000, 0x2FFF);
        }
        __Bar(1, io, io ? IO_FLAG : 0, 0, 0x80000000);
        __Child(3, 2);
        __Bar(3, 0, 0, 0xC1000000, 0x1000);
        __Bar(3, 1, IO_FLAG, 0x2000, 0x20);
        g_staysOff[1] = io ? PCI_COMMAND_PORTIO : PCI_COMMAND_MMIO;
        __Place(0);
        CHECK(__Command(1) == (io ? 6 : 5) && __Command(2) == 7);
        CHECK(__Count(OSSYSLOGLEVEL_WARNING, io ? "PCI 0:0:1.0 I/O forwarding stays off, BAR1 of the bridge has no address" :
            "PCI 0:0:1.0 memory forwarding stays off, BAR0 of the bridge has no address") == 1);
        CHECK(__Count(OSSYSLOGLEVEL_WARNING, "forwarding stays off") == 1);
    }

    // Something else answers in a window of the bridge: a display, a bridge, a function
    // that is left alone. When it does not answer or lies elsewhere, all is well.
    for (unsigned int run = 0; run < 5; run++) {
        int unsafe = run == 0 || run == 1 || run == 3;

        __Reset();
        __Bridge(1, 0);
        __MemoryWindow(1, 0xC1000000, 0xC1FFFFFF);
        __Child(2, 1);
        __Bar(2, 0, 0, 0xC1000000, 0x1000);
        if (run == 1 || run == 2) {
            __Bridge(3, 0);
            __MemoryWindow(3, 0xC1800000, 0xC27FFFFF);
            __Decode(3, run == 1 ? PCI_COMMAND_MMIO : PCI_COMMAND_PORTIO);
        } else {
            __Child(3, 0);
            __Bar(3, 0, 0, run == 4 ? 0xC2000000 : 0xC1800000, 0x1000);
            __Decode(3, PCI_COMMAND_MMIO);
            g_headers[3].Class = run == 0 || run == 4 ? PCI_CLASS_VIDEO : PCI_CLASS_NONE;
        }
        g_staysOff[1] = unsafe ? PCI_COMMAND_MMIO : 0;
        __Place(0);
        CHECK(__Command(1) == (unsafe ? 4 : 6));
        CHECK(__Count(OSSYSLOGLEVEL_WARNING,
            "PCI 0:0:1.0 memory forwarding stays off, 0:0:3.0 answers in a window of the bridge") == (unsigned int)unsafe);
    }

    // The only kind stays off and the bridge has bus mastering, or nothing at all goes on.
    // Nothing is written in both runs. The bridge behind is visited in the first one only.
    for (unsigned int dma = 0; dma < 2; dma++) {
        __Reset();
        for (unsigned int i = 1; i <= 2; i++) {
            __Bridge(i, i - 1);
            __MemoryWindow(i, 0xC1000000, 0xC10FFFFF);
        }
        __Bar(1, 0, 0, 0, 0x80000000);
        __Child(3, 2);
        __Bar(3, 0, 0, 0xC1000000, 0x1000);
        __Decode(1, dma ? PCI_COMMAND_BUSMASTER : 0);
        __Decode(3, dma ? 0 : PCI_COMMAND_BUSMASTER);
        g_fixedCommand[3] = dma ? 0 : PCI_COMMAND_BUSMASTER;
        __StartWindows();
        CHECK(PciAssignHostBars(&g_nodes[0]) == OS_EOK);
        CHECK(__Command(1) == (dma ? 4 : 0) && __Command(2) == (dma ? 6 : 0));
    }
}

// Windows that read as starting at 0. The record calls them closed, but the bridge does not.
static void
__TestWindowAtZero(void)
{
    // A bridge that firmware never set up. The BAR behind it needs the normal window only.
    // Every kind of the other window is closed before memory goes on, but a missing one
    // reads the same as before.
    for (unsigned int kind = __Prefetch64; kind <= __PrefetchMissing; kind++) {
        struct PciAddressRange range;

        __Reset();
        __Bridge(1, 0);
        g_config[1][8] = 0;
        __PrefetchKind(1, kind);
        __Child(2, 1);
        __Bar(2, 0, 0, 0, 0x1000);
        __AmlStart();
        __Place(1);
        __AmlStop();
        range = __RegisterRange(1, PciBridgeWindowPrefetchable);
        CHECK(__OpenedAt(1, PciBridgeWindowMemory, 0xC0000000, MIB) && __Command(1) == 6);
        CHECK(kind == __PrefetchMissing ? g_config[1][9] == 0 : __PciRangeIsEmpty(&range));
        CHECK(__Count(OSSYSLOGLEVEL_WARNING, "") == 0);
    }

    // The normal one is at 0, and the BAR behind works in the other one.
    __Reset();
    __Bridge(1, 0);
    g_config[1][8] = 0;
    __PrefetchWindow(1, 0xC1000000, 0xC10FFFFF);
    __Child(2, 1);
    __Bar(2, 0, PREFETCH, 0xC1000000, 0x1000);
    __Place(0);
    CHECK(g_config[1][8] == 0xFFF0 && g_windowWrites == 1 && __Command(1) == 6);

    // The write does not take. Memory stays off, and the rest goes on.
    __Reset();
    __Bridge(1, 0);
    g_config[1][8] = 0;
    __PrefetchWindow(1, 0xC1000000, 0xC10FFFFF);
    __IoWindow(1, 0x2000, 0x2FFF);
    g_stuckRegister = 256 + 0x20;
    g_stuckWrites = 100;
    __Child(2, 1);
    __Bar(2, 0, PREFETCH, 0xC1000000, 0x1000);
    __Bar(2, 1, IO_FLAG, 0x2000, 0x20);
    g_staysOff[1] = PCI_COMMAND_MMIO;
    __Place(0);
    CHECK(__Command(1) == 5);
    CHECK(__Count(OSSYSLOGLEVEL_WARNING, "PCI 0:0:1.0 memory forwarding stays off, a window of the bridge starts at 0") == 1);

    // It reads neither closed nor as before. The host stops.
    __Reset();
    __Bridge(1, 0);
    g_config[1][8] = 0;
    g_brokenWindow[1] = 0xFFF0;
    g_config[1][8] = 0x00100000;
    __PrefetchWindow(1, 0xC1000000, 0xC10FFFFF);
    __Child(2, 1);
    __Bar(2, 0, PREFETCH, 0xC1000000, 0x1000);
    __Bridge(3, 0);
    __MemoryWindow(3, 0xC2000000, 0xC20FFFFF);
    __Child(4, 3);
    __Bar(4, 0, 0, 0xC2000000, 0x1000);
    __StartWindows();
    CHECK(PciAssignHostBars(&g_nodes[0]) == OS_EUNKNOWN && g_host.Status.State == PciHostConfigurationUnknown);
    CHECK(__Command(1) == 0 && __Command(3) == 0);

    // With the forwarding on already nothing is closed, as firmware chose it.
    __Reset();
    __Bridge(1, 0);
    __MemoryWindow(1, 0xC1000000, 0xC10FFFFF);
    __PrefetchKind(1, __Prefetch32);
    __Decode(1, PCI_COMMAND_MMIO);
    __Child(2, 1);
    __Bar(2, 0, 0, 0xC1000000, 0x1000);
    __Place(0);
    CHECK(g_windowWrites == 0 && __Command(1) == 6);

    // Nothing is closed either when another reason keeps memory off.
    __Reset();
    __Bridge(1, 0);
    __MemoryWindow(1, 0xC1000000, 0xC10FFFFF);
    __PrefetchKind(1, __Prefetch32);
    __Bar(1, 0, 0, 0, 0x80000000);
    __Child(2, 1);
    __Bar(2, 0, 0, 0xC1000000, 0x1000);
    g_staysOff[1] = PCI_COMMAND_MMIO;
    __Place(0);
    CHECK(g_windowWrites == 0 && __Command(1) == 4);

    // An I/O window at 0 is never written. The BAR works, as the bridge passes everything
    // on that its windows do not cover.
    __Reset();
    __Bridge(1, 0);
    g_headers[1].Interface = PCI_BRIDGE_INTERFACE_SUBTRACTIVE;
    g_config[1][7] = 0;
    __Child(2, 1);
    __Bar(2, 0, IO_FLAG, 0x2000, 0x20);
    __Bar(2, 1, 0, 0xC1000000, 0x1000);
    g_staysOff[1] = PCI_COMMAND_PORTIO;
    __Place(0);
    CHECK(g_config[1][7] == 0 && __Command(1) == 6);
    CHECK(__Count(OSSYSLOGLEVEL_WARNING, "PCI 0:0:1.0 I/O forwarding stays off, a window of the bridge starts at 0") == 1);
}

// Hosts on which nothing may be placed keep every bridge as it is.
static void
__TestOtherHosts(void)
{
    for (unsigned int run = 0; run < 3; run++) {
        __Reset();
        if (run == 0) {
            g_host.Resources.Policy = PciHostWindowsFixed;
        } else if (run == 1) {
            g_state = PciKeptOutIncomplete;
        } else {
            g_host.Resources.Count = 0;
        }
        __Bridge(1, 0);
        __MemoryWindow(1, 0xC1000000, 0xC10FFFFF);
        __Child(2, 1);
        __Bar(2, 0, 0, 0xC1000000, 0x1000);
        __Bridge(3, 0);
        __Child(4, 3);
        __Bar(4, 0, 0, 0, 0x1000);
        __Place(0);
        CHECK(g_writes == 0 && __Command(1) == 0);
    }
}

int
main(void)
{
    __TestOneBridge();
    __TestUntouched();
    __TestLayout();
    __TestSwitch();
    __TestWindowChoice();
    __TestPlace();
    __TestSubtractiveBridges();
    __TestWriteOrder();
    __TestLostWrites();
    __TestRounds();
    __TestTakenPlace();
    __TestForwarding();
    __TestBusMastering();
    __TestStuckBridge();
    __TestOpenBelowClosed();
    __TestOtherWindow();
    __TestRunningDma();
    __TestUnsafeForwarding();
    __TestWindowAtZero();
    __TestOtherHosts();
    __Reset();
    puts("PCI bridge windows: one port, untouched bridges, sizes, a switch, the choice of the window, places, subtractive "
         "bridges, the order of writes, lost writes, rounds, taken places, forwarding, bus mastering, stuck bridges, an "
         "open window below a closed one, the other window, running DMA, unsafe forwarding, windows at 0 and hosts without new addresses passed");
    return 0;
}
