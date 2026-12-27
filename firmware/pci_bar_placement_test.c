/**
 * Host test of the new addresses that BARs get on an ACPI host: the search
 * (services/deviced/bus/pci/bar-placement.c) and the writes
 * (services/deviced/bus/pci/bar-assignment.c). The record of the firmware setup and
 * the match of the ranges to keep out of are the real ones.
 *
 * The host is the model in pci_acpi_host_model.inc. After each run it checks that no BAR
 * with an address that works and no open bridge window has changed. The closed bridge
 * windows have their own test (pci_bridge_window_test.c).
 *
 * The runner also builds this file for a 32-bit CPU.
 */
#include "pci_acpi_host_model.inc"

// Each kind of BAR on the root bus of a PC, and the lines.
static void
__TestRootBus(void)
{
    __Reset();
    __Child(1, 0);
    __Bar(1, 0, 0, 0xC0000000, 0x1000);
    __Child(2, 0);
    __Bar(2, 0, 0, 0, 0x1000);
    __Bar(2, 1, IO_FLAG, 0, 0x20);
    __Bar(2, 2, WIDE | PREFETCH, 0, 0x100000);
    __Bar(2, 4, PREFETCH, 0, 0x2000);
    __Decode(2, PCI_COMMAND_MMIO | PCI_COMMAND_BUSMASTER);
    __AmlStart();
    __Place(4);
    __AmlStop();
    CHECK(__At(2, 0) == 0xC0001000 && g_nodes[2].Resources.Bars[0].CpuAddress == 0xC0001000);
    CHECK(__At(2, 1) == 0x1000);
    // An i386 build can't reach the window above 4 GiB. BAR2 is the largest, so it
    // has the start of the prefetchable window then, which lies lowest.
    CHECK(__At(2, 2) == (sizeof(uintptr_t) == 8 ? 0x400000000ULL : 0xB0000000));
    CHECK(__At(2, 4) == (sizeof(uintptr_t) == 8 ? 0xB0000000 : 0xB0100000));
    CHECK(__Count(OSSYSLOGLEVEL_DEBUG, "PCI 0:0:2.0 BAR0 is placed at 0xc0001000: memory size 0x1000, was at 0x0") == 1);
    CHECK(__Count(OSSYSLOGLEVEL_DEBUG, "PCI 0:0:2.0 BAR1 is placed at 0x1000: I/O size 0x20, was at 0x0") == 1);
    CHECK(__Count(OSSYSLOGLEVEL_DEBUG, ": memory64 prefetchable size 0x100000, was at 0x0") == 1);
    CHECK(__Count(OSSYSLOGLEVEL_DEBUG, ": memory prefetchable size 0x2000, was at 0x0") == 1);
    CHECK(__Count(OSSYSLOGLEVEL_DEBUG, "PCI 0:0:2.0 BAR0 is missing: memory size 0x1000 at 0x0, not assigned") == 1);
    CHECK(__Count(OSSYSLOGLEVEL_DEBUG, "pci 0:00-ff: 1 BARs kept, 4 missing, 4 placed, 0 refused, 0 left alone, 0 bridges, "
                                       "0 of 0 bridge windows open, 0 opened, new addresses possible") == 1);
    CHECK(__Count(OSSYSLOGLEVEL_WARNING, "") == 0 && __Count(OSSYSLOGLEVEL_ERROR, "") == 0);
    // The summary comes last.
    CHECK(strstr(g_log[g_logCount - 1], " BARs kept, ") != NULL);

    // A BAR with an address that does not work moves, and the line names the old one.
    __Reset();
    __Child(1, 0);
    __Bar(1, 0, 0, 0xE0000000, 0x1000);
    __Place(1);
    CHECK(__At(1, 0) == 0xC0000000);
    CHECK(__Count(OSSYSLOGLEVEL_DEBUG, "BAR0 is placed at 0xc0000000: memory size 0x1000, was at 0xe0000000") == 1);
}

// Hosts where nothing may be placed. Nothing changes there, not even a state.
static void
__TestNothingPlaced(void)
{
    for (unsigned int i = 0; i < 5; i++) {
        __Reset();
        __Child(1, 0);
        __Bar(1, 0, 0, 0xC0000000, 0x1000);
        __Decode(1, PCI_COMMAND_MMIO);
        __Child(2, 0);
        __Bar(2, 0, 0, 0xC0000000, 0x1000);
        __Bar(2, 1, IO_FLAG, 0, 0x20);
        if (i == 0) {
            g_host.Resources.Policy = PciHostWindowsFixed;
            g_host.Resources.LeftOutCount = 1;
        } else if (i == 1) {
            g_state = PciKeptOutIncomplete;
        } else if (i == 2) {
            // Every window has a fault, but the host is described as a whole. So the
            // BARs are refused.
            for (unsigned int j = 0; j < 4; j++) {
                g_windows[j].Attributes |= PCI_WINDOW_KEEP_ONLY;
            }
            __Place(0);
            CHECK(__Verdict(2, 0) == PciSetupRefused && __Verdict(2, 1) == PciSetupRefused);
            CHECK(__Verdict(1, 0) == PciSetupKept);
            CHECK(__Count(OSSYSLOGLEVEL_ERROR, "PCI 0:0:2.0 memory decoding stays off: BAR0 has no address, "
                                               "size 0x1000, no window for it") == 1);
            continue;
        } else if (i == 3) {
            // No window at all. The scan has called every BAR misplaced then.
            g_host.Resources.Count = 0;
            __Bar(1, 0, 0, 0xC0000000, 0x1000);
            __Bar(2, 0, 0, 0xC0000000, 0x1000);
        } else {
            // The overlap stays with the first one, so this host works.
            __Place(2);
            CHECK(__At(2, 0) == 0xC0001000 && __At(2, 1) == 0x1000);
            continue;
        }
        // Function 2 decodes, so a refusal would write its command register.
        __Decode(2, PCI_COMMAND_MMIO | PCI_COMMAND_PORTIO);
        __Place(0);
        CHECK(g_writes == 0 && __Count(OSSYSLOGLEVEL_ERROR, "") == 0);
        CHECK(__Verdict(2, 0) == PciSetupMissing && __Verdict(2, 1) == PciSetupMissing);
        // A driver still gets the BAR that overlaps the one of function 1.
        CHECK(g_nodes[2].Resources.Bars[0].State == (i == 3 ? PciBarOutsideWindow : PciBarAssigned));
        CHECK(g_nodes[2].Resources.Bars[1].State == PciBarUnassigned);
    }
}

// Which BAR goes first. The lowest address shows who was first.
static void
__TestOrder(void)
{
    // The largest one first. Then the order of the scan, also when only the later
    // function decodes and is therefore recorded first.
    __Reset();
    __Child(1, 0);
    __Bar(1, 0, 0, 0, 0x1000);
    __Bar(1, 1, 0, 0, 0x4000);
    __Child(2, 0);
    __Bar(2, 0, 0, 0, 0x4000);
    __Bar(2, 1, 0, 0, 0x10000);
    __Decode(2, PCI_COMMAND_MMIO);
    __Place(4);
    CHECK(__At(2, 1) == 0xC0000000 && __At(1, 1) == 0xC0010000 && __At(2, 0) == 0xC0014000);
    CHECK(__At(1, 0) == 0xC0018000);

    // Each bus has its own order. The small BAR of the root bus goes before the
    // large one behind the bridge, which stands before it in the scan.
    __Reset();
    __Bridge(1, 0);
    __MemoryWindow(1, 0xC1000000, 0xC10FFFFF);
    __Child(2, 1);
    __Bar(2, 0, 0, 0, 0x1000);
    __Bar(2, 1, 0, 0, 0x8000);
    __Child(3, 0);
    __Bar(3, 0, 0, 0, 0x2000);
    __Place(3);
    CHECK(__At(2, 1) == 0xC1000000 && __At(2, 0) == 0xC1008000 && __At(3, 0) == 0xC0000000);
    CHECK(strstr(g_log[g_logCount - 5], "PCI 0:0:3.0 BAR0 is placed") != NULL);
    CHECK(strstr(g_log[g_logCount - 4], "PCI 0:0:2.0 BAR1 is placed") != NULL);
}

// The choice between the windows of the host.
static void
__TestWindows(void)
{
    // The lowest address counts, whatever the order of the list.
    for (unsigned int first = 1; first <= 2; first++) {
        __Reset();
        g_windows[first] = (struct PciAddressWindow) { PciAddressMemory32, 0, 0xC0000000, 0xC0000000, 0x10000 };
        g_windows[3 - first] = (struct PciAddressWindow) { PciAddressMemory32, 0, 0xD0000000, 0xD0000000, 0x10000 };
        __Child(1, 0);
        __Bar(1, 0, 0, 0, 0x1000);
        __Place(1);
        CHECK(__At(1, 0) == 0xC0000000);
    }

    // A window with a fault gets nothing, the one after it does.
    __Reset();
    g_windows[2] = (struct PciAddressWindow) { PciAddressMemory32, 0, 0xD0000000, 0xD0000000, 0x1000000 };
    g_windows[1].Attributes = PCI_WINDOW_KEEP_ONLY;
    __Child(1, 0);
    __Bar(1, 0, 0, 0, 0x1000);
    __Place(1);
    CHECK(__At(1, 0) == 0xD0000000);

    // A BAR that is not prefetchable never goes into a prefetchable window.
    __Reset();
    g_windows[1].Length = 0x1000;
    __Child(1, 0);
    __Bar(1, 0, 0, 0xC0000000, 0x1000);
    __Child(2, 0);
    __Bar(2, 0, 0, 0, 0x1000);
    __Bar(2, 1, PREFETCH, 0, 0x1000);
    __Place(1);
    CHECK(__At(2, 1) == 0xB0000000 && __Verdict(2, 0) == PciSetupRefused);

    if (sizeof(uintptr_t) == 8) {
        // No room above 4 GiB. The BAR falls back to the space below.
        __Reset();
        g_windows[3].Length = 0x1000;
        __Child(1, 0);
        __Bar(1, 0, WIDE, 0, 0x2000);
        __Place(1);
        CHECK(__At(1, 0) == 0xC0000000);

        // A window across 4 GiB. A 32-bit BAR stays below, and a 64-bit one goes
        // above.
        __Reset();
        g_host.Resources.Count = 1;
        g_windows[0] = (struct PciAddressWindow) { PciAddressMemory64, 0, 0xFFFF0000, 0xFFFF0000, 0x20000 };
        __Child(1, 0);
        __Bar(1, 0, 0, 0, 0x8000);
        __Bar(1, 1, 0, 0, 0x8000);
        __Bar(1, 2, 0, 0, 0x8000);
        __Bar(1, 4, WIDE, 0, 0x8000);
        __Place(3);
        CHECK(__At(1, 0) == 0xFFFF0000 && __At(1, 1) == 0xFFFF8000 && __At(1, 4) == 0x100000000ULL);
        CHECK(__Verdict(1, 2) == PciSetupRefused);

        // The last address there is. The search ends when it is in use.
        __Reset();
        g_host.Resources.Count = 1;
        g_windows[0] = (struct PciAddressWindow) { PciAddressMemory64, 0, 0xFFFFFFFFFFFF0000ULL, 0xFFFFFFFFFFFF0000ULL, 0x10000 };
        __KeepOut(0xFFFFFFFFFFFF1000ULL, UINT64_MAX, PciKeptOutHpet);
        __Child(1, 0);
        __Bar(1, 0, WIDE, 0, 0x2000);
        __Bar(1, 2, WIDE, 0, 0x1000);
        __Bar(1, 4, WIDE, 0, 0x1000);
        __Place(1);
        CHECK(__At(1, 2) == 0xFFFFFFFFFFFF0000ULL);

        // The end of the window is in use, but not up to the last address. The next
        // place for the BAR lies behind the last address, and the search must not go
        // on at the bottom of the address space.
        __Reset();
        g_host.Resources.Count = 1;
        g_windows[0] = (struct PciAddressWindow) { PciAddressMemory64, 0, 0xFFFFFFFFFFFF0000ULL, 0xFFFFFFFFFFFF0000ULL, 0x10000 };
        __KeepOut(0xFFFFFFFFFFFF0000ULL, 0xFFFFFFFFFFFFF7FFULL, PciKeptOutHpet);
        __Child(1, 0);
        __Bar(1, 0, WIDE, 0, 0x1000);
        // It answers at 0, so 0 is in use and the search would go on after it.
        __Decode(1, PCI_COMMAND_MMIO);
        __Place(0);
        CHECK(__Count(OSSYSLOGLEVEL_ERROR, "") == 1);
    }

    // The obsolete kind below 1 MiB.
    __Reset();
    g_windows[2] = (struct PciAddressWindow) { PciAddressMemory32, 0, 0xF0000, 0xF0000, 0x20000 };
    __Child(1, 0);
    __Bar(1, 0, PCI_BAR_MEMORY_TYPE_BELOW_1MB, 0, 0x10000);
    __Bar(1, 1, PCI_BAR_MEMORY_TYPE_BELOW_1MB, 0, 0x10000);
    __Place(1);
    CHECK(__At(1, 0) == 0xF0000 && __Verdict(1, 1) == PciSetupRefused);
}

// The CPU must reach the address. The bus address alone does not tell.
static void
__TestCpuLimit(void)
{
    int wide = sizeof(uintptr_t) == 8;

    // The bus address is low and the CPU address is high.
    __Reset();
    g_host.Resources.Count = 1;
    g_windows[0] = (struct PciAddressWindow) { PciAddressMemory32, 0, 0xC0000000, 0x600000000ULL, 0x1000000 };
    __Child(1, 0);
    __Bar(1, 0, 0, 0, 0x1000);
    __Place(wide);
    CHECK(!wide || (__At(1, 0) == 0xC0000000 && g_nodes[1].Resources.Bars[0].CpuAddress == 0x600000000ULL));

    // The CPU side passes 4 GiB in the middle of the window.
    __Reset();
    g_host.Resources.Count = 1;
    g_windows[0] = (struct PciAddressWindow) { PciAddressMemory32, 0, 0xC0000000, 0xFFFFF000, 0x3000 };
    __Child(1, 0);
    __Bar(1, 0, 0, 0, 0x1000);
    __Bar(1, 1, 0, 0, 0x1000);
    __Place(wide ? 2 : 1);
    CHECK(__At(1, 0) == 0xC0000000 && __At(1, 1) == (wide ? 0xC0001000 : 0));

    // Ports above 16 bits don't exist, but I/O through memory reaches them.
    for (unsigned int ports = 0; ports < 2; ports++) {
        __Reset();
        g_host.IoResourcePolicy = ports ? PciIoResourcePorts : PciIoResourceMemory;
        g_host.Resources.Count = 1;
        g_windows[0] = (struct PciAddressWindow) { PciAddressIo, 0, 0xFFE0, 0xFFE0, 0x1000 };
        __Child(1, 0);
        __Bar(1, 0, IO_FLAG, 0, 0x20);
        __Place(!ports);
        CHECK(ports || __At(1, 0) == 0xFFE0);
    }
    __Reset();
    g_host.Resources.Count = 1;
    g_windows[0] = (struct PciAddressWindow) { PciAddressIo, 0, 0xFC00, 0xFC00, 0x1000 };
    __Child(1, 0);
    __Bar(1, 0, IO_FLAG, 0, 0x100);
    __Bar(1, 1, IO_FLAG, 0, 0x100);
    __Place(1);
    CHECK(__At(1, 0) == 0xFC00);
    __Reset();
    g_host.Resources.Count = 1;
    g_windows[0] = (struct PciAddressWindow) { PciAddressIo, 0, 0x1000, 0x11000, 0x1000 };
    __Child(1, 0);
    __Bar(1, 0, IO_FLAG, 0, 0x100);
    __Place(0);
}

// The lowest addresses, and the ports of ISA cards.
static void
__TestLowAddresses(void)
{
    // As on QEMU virt: I/O is memory for the CPU, and the window starts at 0. The
    // floor counts the same on a PC.
    for (unsigned int ports = 0; ports < 2; ports++) {
        __Reset();
        g_host.IoResourcePolicy = ports ? PciIoResourcePorts : PciIoResourceMemory;
        g_host.Resources.Count = 1;
        g_windows[0] = (struct PciAddressWindow) { PciAddressIo, 0, 0, ports ? 0 : 0x3EFF0000, 0x10000 };
        __Child(1, 0);
        __Bar(1, 0, IO_FLAG, 0, 0x80);
        __Place(1);
        CHECK(__At(1, 0) == 0x1000 && g_nodes[1].Resources.Bars[0].CpuAddress == (ports ? 0x1000 : 0x3EFF1000));
    }

    // A window that ends below the floor has no room.
    __Reset();
    g_host.Resources.Count = 1;
    g_windows[0] = (struct PciAddressWindow) { PciAddressIo, 0, 0, 0, 0xCF8 };
    __Child(1, 0);
    __Bar(1, 0, IO_FLAG, 0, 0x20);
    __Place(0);

    // Memory at bus address 0. That address means "not set".
    __Reset();
    g_host.Resources.Count = 1;
    g_windows[0] = (struct PciAddressWindow) { PciAddressMemory32, 0, 0, 0x40000000, 0x100000 };
    __Child(1, 0);
    __Bar(1, 0, 0, 0, 0x4000);
    __Place(1);
    CHECK(__At(1, 0) == 0x4000 && g_nodes[1].Resources.Bars[0].CpuAddress == 0x40004000);

    // The rules for ports don't count for memory: no floor, and no bits to keep
    // clear.
    __Reset();
    g_host.Resources.Count = 1;
    g_windows[0] = (struct PciAddressWindow) { PciAddressMemory32, 0, 0, 0x40000000, 0x100000 };
    __Child(1, 0);
    __Bar(1, 0, 0, 0, 0x100);
    __Bar(1, 1, 0, 0, 0x100);
    __Place(2);
    CHECK(__At(1, 0) == 0x100 && __At(1, 1) == 0x200);

    // On a PC a port has bits 9:8 clear, whatever the size. Elsewhere the ports
    // follow each other. A size of 0x400 has the bits clear anyway.
    for (unsigned int ports = 0; ports < 2; ports++) {
        __Reset();
        g_host.IoResourcePolicy = ports ? PciIoResourcePorts : PciIoResourceMemory;
        __Child(1, 0);
        __Bar(1, 0, IO_FLAG, 0, 0x400);
        __Bar(1, 1, IO_FLAG, 0, 0x200);
        __Bar(1, 2, IO_FLAG, 0, 0x100);
        __Bar(1, 3, IO_FLAG, 0, 0x100);
        __Bar(1, 4, IO_FLAG, 0, 0x20);
        __Bar(1, 5, IO_FLAG, 0, 0x20);
        __Place(6);
        CHECK(__At(1, 0) == 0x1000 && __At(1, 1) == 0x1400);
        CHECK(__At(1, 2) == (ports ? 0x1800 : 0x1600) && __At(1, 3) == (ports ? 0x1C00 : 0x1700));
        CHECK(__At(1, 4) == (ports ? 0x2000 : 0x1800) && __At(1, 5) == (ports ? 0x2020 : 0x1820));
    }
}

// The ranges to keep out of are CPU addresses. Each window has its own offset.
static void
__TestKeptOut(void)
{
    __Reset();
    g_host.IoResourcePolicy = PciIoResourceMemory;
    g_host.Resources.Count = 2;
    g_windows[0] = (struct PciAddressWindow) { PciAddressMemory32, 0, 0x80000000, 0x20000000, 0x100000 };
    g_windows[1] = (struct PciAddressWindow) { PciAddressIo, 0, 0, 0x30000000, 0x10000 };
    __KeepOut(0x20000000, 0x20000FFF, PciKeptOutHpet);
    // Not aligned to the BAR, and it lies in the way of the next address.
    __KeepOut(0x20001800, 0x200018FF, PciKeptOutRam);
    __KeepOut(0x30001000, 0x300010FF, PciKeptOutMotherboard);
    // It covers the whole window, and is ignored there.
    __KeepOut(0x20000000, 0x200FFFFF, PciKeptOutReserved);
    // Bus addresses of the first window. Nothing is there for the CPU.
    __KeepOut(0x80002000, 0x80002FFF, PciKeptOutHpet);
    __Child(1, 0);
    __Bar(1, 0, 0, 0, 0x1000);
    __Bar(1, 1, IO_FLAG, 0, 0x20);
    __Place(2);
    CHECK(__At(1, 0) == 0x80002000 && __At(1, 1) == 0x1100);

    // RAM that covers the window blocks it.
    __Reset();
    __KeepOut(0xC0000000, 0xCFFFFFFF, PciKeptOutRam);
    __Child(1, 0);
    __Bar(1, 0, 0, 0, 0x1000);
    __Place(0);
}

// Three bridges behind each other. Each of them limits the range at one end.
static void
__TestNestedBridges(void)
{
    for (unsigned int narrow = 1; narrow <= 3; narrow++) {
        __Reset();
        for (unsigned int i = 1; i <= 3; i++) {
            __Bridge(i, i - 1);
            __MemoryWindow(i, i == narrow ? 0xC2000000 : 0xC1000000, i == narrow ? 0xC21FFFFF : 0xC2FFFFFF);
            __IoWindow(i, i == narrow ? 0x3000 : 0x2000, i == narrow ? 0x3FFF : 0x5FFF);
        }
        __Child(4, 3);
        __Bar(4, 0, 0, 0, 0x100000);
        __Bar(4, 1, 0, 0, 0x100000);
        __Bar(4, 2, 0, 0, 0x100000);
        __Bar(4, 3, IO_FLAG, 0, 0x20);
        __Place(3);
        CHECK(__At(4, 0) == 0xC2000000 && __At(4, 1) == 0xC2100000 && __At(4, 3) == 0x3000);
        CHECK(__Verdict(4, 2) == PciSetupRefused);
    }

    // A closed window is opened when every bridge above it has room. One above an open
    // window is not, so the BAR is refused (pci_bridge_window_test.c has the details). A
    // bridge does not need its forwarding on.
    for (unsigned int closed = 0; closed <= 3; closed++) {
        __Reset();
        for (unsigned int i = 1; i <= 3; i++) {
            __Bridge(i, i - 1);
            if (i != closed) {
                __MemoryWindow(i, 0xC1000000, 0xC1FFFFFF);
            }
        }
        __Child(4, 3);
        __Bar(4, 0, 0, 0, 0x1000);
        __Place(closed == 0 || closed == 3);
        CHECK(__At(4, 0) == (closed == 0 || closed == 3 ? 0xC1000000 : 0));
    }
}

// Which window of a bridge a BAR uses.
static void
__TestBridgeWindows(void)
{
    // One bridge with both windows. A prefetchable BAR takes the prefetchable one,
    // although the other one is lower.
    for (unsigned int flags = 0; flags <= (WIDE | PREFETCH); flags += 4) {
        __Reset();
        __Bridge(1, 0);
        __MemoryWindow(1, 0xC1000000, 0xC10FFFFF);
        __PrefetchWindow(1, 0xC2000000, 0xC20FFFFF);
        __Child(2, 1);
        __Bar(2, 0, flags, 0, 0x100000);
        __Bar(2, 2, flags, 0, 0x100000);
        __Bar(2, 4, flags, 0, 0x100000);
        // When it is full, the normal window takes the next one.
        __Place(flags & PREFETCH ? 2 : 1);
        CHECK(__At(2, 0) == (flags & PREFETCH ? 0xC2000000 : 0xC1000000));
        CHECK(!(flags & PREFETCH) || __At(2, 2) == 0xC1000000);
    }

    if (sizeof(uintptr_t) == 8) {
        // Above 4 GiB, for a 64-bit BAR only.
        __Reset();
        __Bridge(1, 0);
        __MemoryWindow(1, 0xC1000000, 0xC10FFFFF);
        __PrefetchWindow(1, 0x410000000ULL, 0x4100FFFFFULL);
        __Child(2, 1);
        __Bar(2, 0, WIDE | PREFETCH, 0, 0x1000);
        __Bar(2, 2, PREFETCH, 0, 0x1000);
        __Bar(2, 3, WIDE, 0, 0x1000);
        __Place(3);
        CHECK(__At(2, 0) == 0x410000000ULL && __At(2, 2) == 0xC1000000 && __At(2, 3) == 0xC1001000);
    }

    // A path that mixes the two kinds, both ways round.
    for (unsigned int outer = 0; outer < 2; outer++) {
        __Reset();
        __Bridge(1, 0);
        __Bridge(2, 1);
        if (outer) {
            __PrefetchWindow(1, 0xC1000000, 0xC1FFFFFF);
            __MemoryWindow(2, 0xC1800000, 0xC1FFFFFF);
        } else {
            __MemoryWindow(1, 0xC1000000, 0xC1FFFFFF);
            __PrefetchWindow(2, 0xC1800000, 0xC1FFFFFF);
        }
        __Child(3, 2);
        __Bar(3, 0, PREFETCH, 0, 0x1000);
        // A BAR that is not prefetchable has no window here. In the other run the
        // normal window of the inner bridge could be opened for it.
        if (outer) {
            __Bar(3, 1, 0, 0, 0x1000);
        }
        __Place(1);
        CHECK(__At(3, 0) == 0xC1800000 && (!outer || __Verdict(3, 1) == PciSetupRefused));
    }

    // The search goes on at the next window of a bridge. The range that starts
    // below the end of the first window does not fit there.
    __Reset();
    __Bridge(1, 0);
    __MemoryWindow(1, 0xC1000000, 0xC10FFFFF);
    __PrefetchWindow(1, 0xC2000000, 0xC21FFFFF);
    __Bridge(2, 1);
    __MemoryWindow(2, 0xC1000000, 0xC2FFFFFF);
    __Child(3, 2);
    __Bar(3, 0, PREFETCH, 0, 0x200000);
    __Place(1);
    CHECK(__At(3, 0) == 0xC2000000);
}

// A bridge that passes everything on is no limit, but a BAR that is not
// prefetchable keeps out of its prefetchable window.
static void
__TestSubtractive(void)
{
    for (unsigned int above = 0; above < 2; above++) {
        __Reset();
        __Bridge(1, 0);
        __MemoryWindow(1, 0xC1000000, 0xC1FFFFFF);
        g_headers[1].Interface = above ? 0 : PCI_BRIDGE_INTERFACE_SUBTRACTIVE;
        __Bridge(2, 1);
        g_headers[2].Interface = PCI_BRIDGE_INTERFACE_SUBTRACTIVE;
        __Child(3, 2);
        __Bar(3, 0, 0, 0, 0x1000);
        __Place(1);
        CHECK(__At(3, 0) == (above ? 0xC1000000 : 0xC0000000));
    }

    // The BAR of the bridge itself is in the way, as of any other function.
    __Reset();
    __Bridge(1, 0);
    __Bar(1, 0, 0, 0xC0000000, 0x1000);
    g_headers[1].Interface = PCI_BRIDGE_INTERFACE_SUBTRACTIVE;
    __Child(2, 1);
    __Bar(2, 0, 0, 0, 0x1000);
    __Place(1);
    CHECK(__At(2, 0) == 0xC0001000);

    __Reset();
    __Bridge(1, 0);
    g_headers[1].Interface = PCI_BRIDGE_INTERFACE_SUBTRACTIVE;
    __PrefetchWindow(1, 0xC0000000, 0xC00FFFFF);
    __Child(2, 1);
    __Bar(2, 0, 0, 0, 0x1000);
    __Bar(2, 1, PREFETCH, 0, 0x1000);
    __Place(2);
    CHECK(__At(2, 0) == 0xC0100000 && __At(2, 1) == 0xC0000000);
}

// The windows of the bridges next to a BAR.
static void
__TestOtherWindows(void)
{
    // A window on the same bus, and the windows of the bridge that has the BAR.
    __Reset();
    __Bridge(1, 0);
    __MemoryWindow(1, 0xC0000000, 0xC0FFFFFF);
    __Bar(1, 0, 0, 0, 0x1000);
    __Child(2, 0);
    __Bar(2, 0, 0, 0, 0x1000);
    __Place(2);
    CHECK(__At(1, 0) == 0xC1000000 && __At(2, 0) == 0xC1001000);

    // The windows of two bridges share 0xC1800000 to 0xC1FFFFFF. Nothing new goes
    // there, from behind either bridge.
    __Reset();
    __Bridge(1, 0);
    __MemoryWindow(1, 0xC1000000, 0xC1FFFFFF);
    __Bridge(2, 0);
    __MemoryWindow(2, 0xC1800000, 0xC27FFFFF);
    __Child(3, 1);
    __Bar(3, 0, 0, 0, 0x800000);
    __Bar(3, 1, 0, 0, 0x100000);
    __Child(4, 2);
    __Bar(4, 0, 0, 0, 0x800000);
    __Bar(4, 1, 0, 0, 0x100000);
    // Two bridges must not pass the same addresses on.
    g_staysOff[2] = PCI_COMMAND_MMIO;
    __Place(2);
    CHECK(__At(3, 0) == 0xC1000000 && __At(4, 0) == 0xC2000000);
    CHECK(__Verdict(3, 1) == PciSetupRefused && __Verdict(4, 1) == PciSetupRefused);
}

// A missing BAR that decodes still answers at its old address. Nothing new goes
// there before it has moved.
static void
__TestOldRange(void)
{
    for (unsigned int decoding = 0; decoding < 2; decoding++) {
        // BAR0 of function 2 is not prefetchable, and firmware put it into the
        // prefetchable window. Function 1 has the same size and goes first.
        // Function 3 goes last and finds the old place free.
        __Reset();
        __Child(1, 0);
        __Bar(1, 0, PREFETCH, 0, 0x2000);
        __Child(2, 0);
        __Bar(2, 0, 0, 0xB0000000, 0x2000);
        __Decode(2, decoding ? PCI_COMMAND_MMIO : PCI_COMMAND_PORTIO);
        __Child(3, 0);
        __Bar(3, 0, PREFETCH, 0, 0x1000);
        __Place(3);
        CHECK(__At(1, 0) == (decoding ? 0xB0002000 : 0xB0000000) && __At(2, 0) == 0xC0000000);
        CHECK(__At(3, 0) == (decoding ? 0xB0000000 : 0xB0002000));
    }

    // Function 1 needs the whole window. It finds no place before function 2 has
    // moved away, and gets it in the next round.
    __Reset();
    g_windows[2].Length = 0x2000;
    g_windows[1].Length = 0x1000;
    __Child(1, 0);
    __Bar(1, 0, PREFETCH, 0, 0x2000);
    __Child(2, 0);
    __Bar(2, 0, 0, 0xB0000000, 0x1000);
    __Decode(2, PCI_COMMAND_MMIO);
    __Place(2);
    CHECK(__At(1, 0) == 0xB0000000 && __At(2, 0) == 0xC0000000);

    // Function 2 finds no place itself. Its range is free once it is refused.
    __Reset();
    g_windows[2].Length = 0x2000;
    g_windows[1].Attributes = PCI_WINDOW_KEEP_ONLY;
    __Child(1, 0);
    __Bar(1, 0, PREFETCH, 0, 0x2000);
    __Child(2, 0);
    __Bar(2, 0, 0, 0xB0000000, 0x1000);
    __Decode(2, PCI_COMMAND_MMIO);
    __Place(1);
    CHECK(__At(1, 0) == 0xB0000000 && __Verdict(2, 0) == PciSetupRefused);

    // Behind different bridges, or on the root bus and behind one.
    __Reset();
    __Bridge(1, 0);
    __Child(2, 1);
    __Bar(2, 0, 0, 0xC0000000, 0x1000);
    __Decode(2, PCI_COMMAND_MMIO);
    __Child(3, 0);
    __Bar(3, 0, 0, 0, 0x1000);
    __Place(2);
    CHECK(__At(3, 0) == 0xC0001000 && __At(2, 0) == 0xC0100000);
}

// The memory of a display function that decodes is not moved, and nothing new goes
// there.
static void
__TestDisplay(void)
{
    __Reset();
    __Bridge(1, 0);
    __Child(2, 1);
    g_headers[2].Class = PCI_CLASS_VIDEO;
    __Bar(2, 0, 0, 0xC0000000, 0x1000);
    __Decode(2, PCI_COMMAND_MMIO);
    __Child(3, 0);
    __Bar(3, 0, 0, 0, 0x1000);
    __Place(1);
    CHECK(__Verdict(2, 0) == PciSetupStays && g_nodes[2].Resources.Bars[0].State == PciBarConflict);
    CHECK(__At(3, 0) == 0xC0001000);
    CHECK(__Count(OSSYSLOGLEVEL_WARNING, "BAR0 is missing: memory size 0x1000 at 0xc0000000, bridge 0:0:1.0 does not pass it "
                                         "on, display, stays") == 1);
    CHECK(__Count(OSSYSLOGLEVEL_DEBUG, "0 BARs kept, 2 missing, 1 placed, 0 refused, ") == 1);

    // It stays although there is room. The same BAR moves when nothing answers
    // there.
    for (unsigned int decoding = 0; decoding < 2; decoding++) {
        __Reset();
        __Child(1, 0);
        g_headers[1].Class = PCI_CLASS_VIDEO;
        __Bar(1, 0, 0, 0xE0000000, 0x1000);
        __Decode(1, decoding ? PCI_COMMAND_MMIO : 0);
        __Place(!decoding);
        CHECK(__At(1, 0) == (decoding ? 0xE0000000 : 0xC0000000));
    }
}

// The functions that are neither moved nor refused.
static void
__TestLeftAlone(void)
{
    __Reset();
    for (unsigned int i = 1; i <= 4; i++) {
        __Child(i, 0);
        __Decode(i, PCI_COMMAND_MMIO | PCI_COMMAND_PORTIO);
        __Bar(i, 0, i == 4 ? IO_FLAG : 0, 0, 0x1000);
    }
    g_headers[1].Class = PCI_CLASS_BRIDGE;
    g_headers[2].Class = PCI_CLASS_NONE;
    g_headers[3].Class = PCI_CLASS_PERIPHERAL;
    g_headers[4].Class = PCI_CLASS_STORAGE;
    g_headers[4].Subclass = PCI_STORAGE_SUBCLASS_IDE;
    __Place(0);
    CHECK(g_writes == 0 && __Count(OSSYSLOGLEVEL_DEBUG, "0 BARs kept, 0 missing, 0 placed, 0 refused, 4 left alone") == 1);
}

// A BAR that does not take its address gets the old values back, and the other BARs
// go on. The first write of one half is lost.
static void
__TestWriteFails(void)
{
    for (unsigned int half = 0; half < 2; half++) {
        // Both halves of the old address differ from every new one, or a lost write
        // would go unnoticed.
        __Reset();
        __Child(1, 0);
        __Bar(1, 0, WIDE, 0xE00004000ULL, 0x2000);
        __Bar(1, 2, 0, 0, 0x1000);
        __Decode(1, PCI_COMMAND_MMIO | PCI_COMMAND_BUSMASTER | PCI_COMMAND_INTDISABLE);
        g_stuckRegister = 256 + 0x10 + half * 4;
        g_stuckWrites = 1;
        __AmlStart();
        __Place(1);
        __AmlStop();
        CHECK(g_stuckWrites == 0);
        CHECK(__Verdict(1, 0) == PciSetupRefused && __Verdict(1, 2) == PciSetupPlaced);
        // One try, one line that names the values, and the refusal.
        CHECK(__Count(OSSYSLOGLEVEL_ERROR, "PCI 0:0:1.0 BAR0 reads back ") == 1 && __Count(OSSYSLOGLEVEL_ERROR, "") == 2);
        CHECK(__Count(OSSYSLOGLEVEL_ERROR, "BAR0 has no address, size 0x2000, the register did not take the address") == 1);
    }
}

// What a function loses when a BAR finds no place: the decoding of that kind, once
// every BAR of the host had its try.
static void
__TestRefusal(void)
{
    // Function 1 has two memory BARs and one I/O BAR too many. Function 2 is not
    // touched. In the second run function 1 answers over both windows, so its small
    // BARs find no place either before its decoding goes off.
    for (unsigned int blocks = 0; blocks < 2; blocks++) {
        __Reset();
        g_host.Resources.Count = 2;
        g_windows[1].Length = 0x10000;
        __Child(1, 0);
        __Bar(1, 0, 0, 0, 0x1000);
        __Bar(1, 1, 0, 0, 0x20000);
        __Bar(1, 2, 0, blocks ? 0xC0000000 : 0xE0000000, 0x40000);
        __Bar(1, 3, IO_FLAG, 0, 0x20000);
        __Bar(1, 4, IO_FLAG, 0, 0x20);
        __Decode(1, PCI_COMMAND_MMIO | (blocks ? PCI_COMMAND_PORTIO : 0) | PCI_COMMAND_BUSMASTER | PCI_COMMAND_INTDISABLE);
        __Child(2, 0);
        __Bar(2, 0, 0, 0, 0x1000);
        __Decode(2, PCI_COMMAND_MMIO | PCI_COMMAND_PORTIO);
        __AmlStart();
        __Place(blocks ? 1 : 3);
        __AmlStop();
        CHECK((g_config[1][1] & 0xffff) == (PCI_COMMAND_BUSMASTER | PCI_COMMAND_INTDISABLE));
        CHECK(__Verdict(2, 0) == PciSetupPlaced);
        CHECK(__Count(OSSYSLOGLEVEL_ERROR, blocks ?
            "PCI 0:0:1.0 memory decoding stays off: BAR0 and 2 more have no address, size 0x1000, no room" :
            "PCI 0:0:1.0 memory decoding stays off: BAR1 and 1 more have no address, size 0x20000, no room") == 1);
        CHECK(__Count(OSSYSLOGLEVEL_ERROR, blocks ?
            "PCI 0:0:1.0 I/O decoding stays off: BAR3 and 1 more have no address, size 0x20000, no room" :
            "PCI 0:0:1.0 I/O decoding stays off: BAR3 has no address, size 0x20000, no room") == 1);
        CHECK(__Count(OSSYSLOGLEVEL_ERROR, "") == 2 && __Count(OSSYSLOGLEVEL_WARNING, "") == 0);
        CHECK(__Count(OSSYSLOGLEVEL_DEBUG, blocks ? "0 BARs kept, 6 missing, 1 placed, 5 refused, 0 left alone" :
                                                    "0 BARs kept, 6 missing, 3 placed, 3 refused, 0 left alone") == 1);
        CHECK(PciFunctionHasUnplacedBar(g_nodes[1].Resources.Bars, 0) && PciFunctionHasUnplacedBar(g_nodes[1].Resources.Bars, 1));
    }

    // One kind only. The other one stays on.
    for (unsigned int io = 0; io < 2; io++) {
        __Reset();
        __Child(1, 0);
        __Bar(1, 0, io ? IO_FLAG : 0, 0, 0x80000000);
        __Decode(1, PCI_COMMAND_MMIO | PCI_COMMAND_PORTIO);
        __Place(0);
        CHECK((g_config[1][1] & 0xffff) == (io ? PCI_COMMAND_MMIO : PCI_COMMAND_PORTIO));
        CHECK(PciFunctionHasUnplacedBar(g_nodes[1].Resources.Bars, !io) == 0);
    }

    // Function 1 answers over the whole window and has no place itself. Function 2
    // gets one once function 1 is refused, although it stands behind it. A bridge that
    // stays is not refused, so its old range stays in use.
    for (unsigned int stays = 0; stays < 2; stays++) {
        __Reset();
        g_windows[1].Length = 0x10000;
        if (stays) {
            __Bridge(1, 0);
        } else {
            __Child(1, 0);
        }
        __Bar(1, 0, 0, 0xC0000000, 0x40000);
        __Decode(1, PCI_COMMAND_MMIO);
        __Child(2, 0);
        __Bar(2, 0, 0, 0, 0x1000);
        __Place(!stays);
        CHECK(__Verdict(1, 0) == (stays ? PciSetupStays : PciSetupRefused));
        CHECK(__At(2, 0) == (stays ? 0 : 0xC0000000) && __Verdict(2, 0) == (stays ? PciSetupRefused : PciSetupPlaced));
    }

    // Nothing is written when the decoding is off already.
    __Reset();
    __Child(1, 0);
    __Bar(1, 0, 0, 0, 0x80000000);
    __Decode(1, PCI_COMMAND_PORTIO);
    __Place(0);
    CHECK(g_writes == 0 && __Verdict(1, 0) == PciSetupRefused);

    // The reasons that name a bridge. A closed one is named when its window is not
    // opened, and otherwise the nearest one.
    for (unsigned int closed = 0; closed <= 2; closed++) {
        static const char* reasons[] = {
            "no room behind bridge 0:0:2.0", "bridge 0:0:1.0 is closed", "no room for a window of bridge 0:0:2.0"
        };

        __Reset();
        for (unsigned int i = 1; i <= 2; i++) {
            __Bridge(i, i - 1);
            if (i != closed) {
                __MemoryWindow(i, 0xC1000000, 0xC10FFFFF);
            }
        }
        __Child(3, 2);
        __Bar(3, 0, 0, 0, 0x200000);
        __Decode(3, PCI_COMMAND_MMIO);
        __Place(0);
        CHECK(__Count(OSSYSLOGLEVEL_ERROR, reasons[closed]) == 1);
    }
}

// A refusal must not take away more than the BAR. Three functions keep decoding, and
// their BAR stays as it is with a warning. Each of them is placed when there is room.
static void
__TestNeededDecoding(void)
{
    for (unsigned int room = 0; room < 2; room++) {
        for (unsigned int kind = 0; kind < 3; kind++) {
            uint32_t flags = kind == 2 ? IO_FLAG : 0;

            __Reset();
            if (kind == 0) {
                __Bridge(1, 0);
            } else {
                __Child(1, 0);
                g_headers[1].Class = kind == 1 ? PCI_CLASS_VIDEO : PCI_CLASS_STORAGE;
                g_headers[1].Subclass = kind == 1 ? 0 : PCI_STORAGE_SUBCLASS_IDE;
                // One channel uses its BARs, the other one the fixed ports.
                g_headers[1].Interface = kind == 1 ? 0 : PCI_IDE_PRIMARY_NATIVE_MODE;
            }
            // BAR0 of the display and the bridge, BAR4 of the IDE controller.
            __Bar(1, kind == 2 ? 4 : 0, flags, 0, room ? 0x20 : 0x80000000);
            __Decode(1, PCI_COMMAND_MMIO | PCI_COMMAND_PORTIO);
            __Place(room);
            CHECK((g_config[1][1] & 0xffff) == (PCI_COMMAND_MMIO | PCI_COMMAND_PORTIO));
            CHECK(__Verdict(1, kind == 2 ? 4 : 0) == (room ? PciSetupPlaced : PciSetupStays));
            CHECK(room || g_nodes[1].Resources.Bars[kind == 2 ? 4 : 0].State == PciBarUnassigned);
            CHECK(__Count(OSSYSLOGLEVEL_ERROR, "") == 0);
            CHECK(__Count(OSSYSLOGLEVEL_WARNING, kind == 0 ? "BAR0 is missing: memory size 0x80000000 at 0x0, no room, bridge, stays" :
                                                 kind == 1 ? "BAR0 is missing: memory size 0x80000000 at 0x0, no room, display, stays" :
                                                 "BAR4 is missing: I/O size 0x80000000 at 0x0, no room, IDE ports, stays") == !room);
        }
    }

    // What is close to the three and gets no exception: a display that does not
    // decode memory, the I/O of a display, the memory of an IDE controller, an IDE
    // controller with both channels on its BARs, and another storage controller.
    for (unsigned int kind = 0; kind < 5; kind++) {
        unsigned int io = kind == 1 || kind >= 3;

        __Reset();
        __Child(1, 0);
        g_headers[1].Class = kind < 2 ? PCI_CLASS_VIDEO : PCI_CLASS_STORAGE;
        g_headers[1].Subclass = kind == 2 || kind == 3 ? PCI_STORAGE_SUBCLASS_IDE : 0;
        g_headers[1].Interface = kind == 3 ? PCI_IDE_PRIMARY_NATIVE_MODE | PCI_IDE_SECONDARY_NATIVE_MODE : 0;
        __Bar(1, 5, io ? IO_FLAG : 0, 0, 0x80000000);
        __Decode(1, kind == 0 ? PCI_COMMAND_PORTIO : PCI_COMMAND_MMIO | PCI_COMMAND_PORTIO);
        __Place(0);
        CHECK(__Verdict(1, 5) == PciSetupRefused);
    }

    // A bridge keeps both kinds, also when its forwarding is off. The second IDE
    // channel counts as well as the first.
    __Reset();
    __Bridge(1, 0);
    __Bar(1, 0, IO_FLAG, 0, 0x80000000);
    __Child(2, 0);
    g_headers[2].Class = PCI_CLASS_STORAGE;
    g_headers[2].Subclass = PCI_STORAGE_SUBCLASS_IDE;
    g_headers[2].Interface = PCI_IDE_SECONDARY_NATIVE_MODE;
    __Bar(2, 4, IO_FLAG, 0, 0x80000000);
    __Place(0);
    CHECK(__Verdict(1, 0) == PciSetupStays && __Verdict(2, 4) == PciSetupStays);

    // Two BARs that stay have a line each, and a BAR over another one stays too. No
    // driver gets it.
    __Reset();
    g_windows[1].Attributes = PCI_WINDOW_KEEP_ONLY;
    __Child(1, 0);
    __Bar(1, 0, 0, 0xC0000000, 0x1000);
    __Decode(1, PCI_COMMAND_MMIO);
    __Bridge(2, 0);
    __Bar(2, 0, 0, 0xC0000000, 0x1000);
    __Bar(2, 1, 0, 0xE0000000, 0x1000);
    __Place(0);
    CHECK(g_nodes[2].Resources.Bars[0].State == PciBarConflict && g_nodes[2].Resources.Bars[1].State == PciBarOutsideWindow);
    CHECK(__Count(OSSYSLOGLEVEL_WARNING, "no window for it, bridge, stays") == 2);
}

// A command register whose decoding can't be turned off costs one function on an
// ACPI host. Nothing of it changes, and the others go on.
static void
__TestStuckCommand(void)
{
    // Fixed memory decoding, while a BAR is placed and while one is refused. The
    // I/O BAR of the function is not tried after that, and is not refused either.
    // AML changes the same register in the second half of the runs.
    for (unsigned int run = 0; run < 4; run++) {
        unsigned int refuse = run & 1;
        unsigned int aml = run >> 1;

        __Reset();
        __Child(1, 0);
        __Bar(1, 0, 0, 0xE0000000, refuse ? 0x80000000 : 0x2000);
        __Bar(1, 1, 0, 0, refuse ? 0x40000000 : 0x1000);
        __Bar(1, 2, IO_FLAG, 0, refuse ? 0x80000000 : 0x20);
        __Decode(1, PCI_COMMAND_MMIO | PCI_COMMAND_PORTIO | PCI_COMMAND_BUSMASTER);
        g_fixedCommand[1] = PCI_COMMAND_MMIO;
        __Child(2, 0);
        __Bar(2, 0, 0, 0, 0x1000);
        if (aml) {
            __AmlStart();
        }
        __Place(1);
        if (aml) {
            __AmlStop();
        }
        CHECK((g_config[1][1] & 0xffff) == (PCI_COMMAND_MMIO | PCI_COMMAND_PORTIO | PCI_COMMAND_BUSMASTER));
        for (unsigned int i = 0; i < 3; i++) {
            CHECK(__Verdict(1, i) == PciSetupMissing);
        }
        CHECK(g_nodes[1].Resources.Bars[0].State == PciBarOutsideWindow && g_nodes[1].Resources.Bars[2].State == PciBarUnassigned);
        CHECK(__At(2, 0) == 0xC0000000);
        CHECK(__Count(OSSYSLOGLEVEL_ERROR, "") == 1);
        CHECK(aml || __Count(OSSYSLOGLEVEL_ERROR, refuse ?
            "PCI 0:0:1.0 decoding can't be turned off, the function is left as it is: command 0x7 reads 0x7 after writing 0x5, "
            "and 0x7 now" :
            "PCI 0:0:1.0 decoding can't be turned off, the function is left as it is: command 0x7 reads 0x2 after writing 0x0, "
            "and 0x7 now") == 1);
        // One write turns it off, and one puts the old value back.
        CHECK(g_writes == 2 + 3);
        CHECK(__Count(OSSYSLOGLEVEL_DEBUG, "4 missing, 1 placed, 0 refused") == 1);
    }

    // It still answers at its old address, so nothing new goes there.
    __Reset();
    __Child(1, 0);
    __Bar(1, 0, 0, 0xB0000000, 0x1000);
    __Decode(1, PCI_COMMAND_MMIO);
    g_fixedCommand[1] = PCI_COMMAND_MMIO;
    __Child(2, 0);
    __Bar(2, 0, PREFETCH, 0, 0x1000);
    __Place(1);
    CHECK(__At(2, 0) == 0xB0001000);

    // A command that is not put back after a write stops every kind of host: after
    // one that worked, and after one that was undone. Nothing is written after that.
    for (unsigned int undone = 0; undone < 2; undone++) {
        unsigned int writes;

        __Reset();
        __Child(1, 0);
        __Bar(1, 0, undone ? WIDE : 0, undone ? 0xE00004000ULL : 0xE0000000, 0x2000);
        __Decode(1, PCI_COMMAND_MMIO);
        __Child(2, 0);
        __Bar(2, 0, 0, 0, 0x1000);
        __Bar(2, 1, 0, 0, 0x80000000);
        __Decode(2, PCI_COMMAND_MMIO);
        g_stuckRegister = 256 + PCI_COMMAND_OFFSET;
        g_stuckAfter = 1;
        g_stuckWrites = 1;
        g_lostHalf = undone;
        CHECK(PciAssignHostBars(&g_nodes[0]) == OS_EUNKNOWN);
        CHECK(g_host.Status.State == PciHostConfigurationUnknown);
        CHECK(g_config[2][4] == 0 && (g_config[2][1] & 0xffff) == PCI_COMMAND_MMIO);
        CHECK(__Count(OSSYSLOGLEVEL_ERROR, "the host is blocked until teardown") == 1);
        CHECK(g_nodes[2].Resources.Bars[1].State == PciBarUnassigned);
        writes = g_writes;
        CHECK(PciAssignHostBars(&g_nodes[0]) == OS_ENOTSUPPORTED && g_writes == writes);
    }
}

int
main(void)
{
    __TestRootBus();
    __TestNothingPlaced();
    __TestOrder();
    __TestWindows();
    __TestCpuLimit();
    __TestLowAddresses();
    __TestKeptOut();
    __TestNestedBridges();
    __TestBridgeWindows();
    __TestSubtractive();
    __TestOtherWindows();
    __TestOldRange();
    __TestDisplay();
    __TestLeftAlone();
    __TestWriteFails();
    __TestRefusal();
    __TestNeededDecoding();
    __TestStuckCommand();
    __Reset();
    puts("PCI BAR placement: root bus, order, host windows, CPU limits, low addresses, ranges to keep out of, nested, "
         "mixed and subtractive bridges, old ranges, the display, functions left alone, failed writes, "
         "refusals, decoding that something else needs and stuck command registers passed");
    return 0;
}
