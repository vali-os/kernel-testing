/**
 * Configuration access by segment and bus (PciConfigRead, PciConfigWrite in
 * bus/pci/config.c), as the AML handler of deviced uses it, and the lock of
 * the legacy configuration ports (bus/pci/hosts/legacy.c).
 *
 * Checked:
 *   Only a registered host that covers the segment and bus is used. A host
 *   that teardown started on, or that lost its configuration access, is not.
 *   The access goes through the host's accessor with the host's offsets,
 *   inside the PCI critical section.
 *   Invalid slots, functions, widths and alignments are refused, and so is a
 *   register the host can't reach (above 255 on the legacy ports), without
 *   any I/O.
 *   The legacy host holds the lock of its port pair from the address write
 *   until the data access is done, also outside the critical section.
 *   Each host says what a read across a link that is down returns. Only the
 *   two hosts of a PC say "all ones".
 */

static void
__ConfigAccessEcamHost(void)
{
    struct PciEcamHostConfiguration configuration = {
        .Identification = { .Segment = 9, .BusStart = 4, .BusEnd = 5 },
        .Base = 0xc0400000,
        .IoResourcePolicy = PciIoResourceMemory
    };
    PciHost_t* host;
    size_t     value = 0;

    CHECK(PciEcamHostCreate(&configuration, &host) == OS_EOK);

    // A host that is built but not registered is not used.
    g_selectedIo = NULL;
    CHECK(PciConfigRead(9, 4, 0, 0, 0, 4, &value) == OS_ENOENT && g_selectedIo == NULL);
    CHECK(PciHostAttach(host, NULL) == OS_EOK);

    g_expectPciLock = 1;
    g_defaultConfigValue = 0x12345678;
    CHECK(PciConfigRead(9, 5, 3, 2, 0x104, 4, &value) == OS_EOK);
    CHECK(value == 0x12345678 && g_selectedIo == &host->IoSpace);
    CHECK(g_ioOffset == ((1U << 20) | (3U << 15) | (2U << 12) | 0x104));
    CHECK(PciConfigWrite(9, 4, 31, 7, 0x41, 1, 0x5a) == OS_EOK);
    CHECK(g_ioOffset == ((31U << 15) | (7U << 12) | 0x41) && g_lastWriteValue == 0x5a);
    CHECK(PciConfigRead(9, 4, 0, 0, 0xffc, 4, &value) == OS_EOK);
    CHECK(g_lockDepth == 0);

    // Not covered: other segments and buses. Nothing is accessed.
    g_selectedIo = NULL;
    value = 7;
    CHECK(PciConfigRead(9, 3, 0, 0, 0, 4, &value) == OS_ENOENT);
    CHECK(PciConfigRead(9, 6, 0, 0, 0, 4, &value) == OS_ENOENT);
    CHECK(PciConfigRead(8, 4, 0, 0, 0, 4, &value) == OS_ENOENT);
    CHECK(PciConfigWrite(10, 4, 0, 0, 0, 4, 0) == OS_ENOENT);

    // Invalid addresses and accesses, and registers past the host's reach.
    CHECK(PciConfigRead(9, 4, 32, 0, 0, 4, &value) == OS_EINVALPARAMS);
    CHECK(PciConfigRead(9, 4, 0, 8, 0, 4, &value) == OS_EINVALPARAMS);
    CHECK(PciConfigRead(9, 4, 0, 0, 0, 3, &value) == OS_EINVALPARAMS);
    CHECK(PciConfigRead(9, 4, 0, 0, 2, 4, &value) == OS_EINVALPARAMS);
    CHECK(PciConfigRead(9, 4, 0, 0, 0x1000, 4, &value) == OS_ENOTSUPPORTED);
    CHECK(PciConfigWrite(9, 4, 0, 0, 0xffe, 4, 0) == OS_EINVALPARAMS);
    CHECK(g_selectedIo == NULL && value == 7 && g_lockDepth == 0);

    // A host that teardown started on, or that lost its configuration
    // access, is not used.
    __PciHostSetState(host, PciHostRemoving, OS_EOK);
    CHECK(PciConfigRead(9, 4, 0, 0, 0, 4, &value) == OS_ENOENT);
    __PciHostSetState(host, PciHostReady, OS_EOK);
    host->IoAcquired = 0;
    CHECK(PciConfigRead(9, 4, 0, 0, 0, 4, &value) == OS_ENOENT);
    host->IoAcquired = 1;
    CHECK(g_selectedIo == NULL);

    g_expectPciLock = 0;
    g_defaultConfigValue = 0x1234;
    CHECK(PciHostDestroy(host) == OS_EOK);
    CHECK(PciConfigRead(9, 4, 0, 0, 0, 4, &value) == OS_ENOENT);
}

#ifdef __OSCONFIG_HAS_LEGACY_PCI
static void
__ConfigAccessLegacyHost(void)
{
    PciHost_t* host;
    size_t     value = 0;

    CHECK(PciLegacyHostCreate(&host) == OS_EOK);
    CHECK(PciHostAttach(host, NULL) == OS_EOK);

    // Through the host: the data port of the register's byte lane, with both
    // locks held.
    g_expectPciLock = 1;
    g_expectPortLock = 1;
    g_defaultConfigValue = 0xab;
    CHECK(PciConfigRead(0, 2, 31, 0, 0x62, 1, &value) == OS_EOK);
    CHECK(value == 0xab && g_selectedIo == &host->IoSpace && g_ioOffset == 6);
    CHECK(PciConfigWrite(0, 0, 1, 0, 0x60, 2, 0x8086) == OS_EOK);
    CHECK(g_ioOffset == 4 && g_lastWriteValue == 0x8086);
    CHECK(g_lockDepth == 0);

    // The ports reach the first 256 bytes only. An access beyond them is
    // refused. Cutting the register to 8 bits would reach another one.
    g_selectedIo = NULL;
    CHECK(PciConfigRead(0, 0, 1, 0, 0x100, 4, &value) == OS_ENOTSUPPORTED);
    CHECK(PciConfigWrite(0, 0, 1, 0, 0xfe, 4, 0) == OS_EINVALPARAMS);
    CHECK(PciConfigRead(1, 0, 1, 0, 0, 4, &value) == OS_ENOENT);
    CHECK(g_selectedIo == NULL);

    // The bus scan holds the lock of the port pair without the critical
    // section.
    g_expectPciLock = 0;
    CHECK(PciRead8(host, 0, 1, 0, 0x0e) == 0xab);
    PciWrite32(host, 0, 1, 0, 0x10, 0xffffffff);
    CHECK(g_lockDepth == 0);
    g_expectPortLock = 0;
    g_defaultConfigValue = 0x1234;
    CHECK(PciHostDestroy(host) == OS_EOK);
}
#endif

// Finds a host by discovery and checks what it says about a link that is down.
static void
__CheckDiscoveredDownLinkRead(
    _In_ const struct FdtPciHost* firmware,
    _In_ enum PciHostDownLinkRead expected)
{
    PciHost_t* host;

    PciDiscoverEcamHost(9, 4, 5, 0xc0400000, firmware, NULL, NULL);
    CHECK(g_pciRoots.count == 1);
    host = ((PciDevice_t*)g_pciRoots.head->value)->Host;
    CHECK(host->DownLinkRead == expected);
    CHECK(PciHostDestroy(host) == OS_EOK);
}

static void
__ConfigDownLinkReads(void)
{
    struct PciEcamHostConfiguration configuration = {
        .Identification = { .Segment = 9, .BusStart = 4, .BusEnd = 5 },
        .Base = 0xc0400000,
        .IoResourcePolicy = PciIoResourceMemory
    };
    struct FdtPciHost firmware = { .Type = FdtPciHostEcam, .Segment = 9, .BusStart = 4, .BusEnd = 5 };
    PciHost_t*        host;

    // The ECAM host takes the answer from its configuration.
    CHECK(PciEcamHostCreate(&configuration, &host) == OS_EOK);
    CHECK(host->DownLinkRead == PciHostDownLinkUnknown);
    CHECK(PciHostDestroy(host) == OS_EOK);
    configuration.DownLinkRead = PciHostDownLinkReadsOnes;
    CHECK(PciEcamHostCreate(&configuration, &host) == OS_EOK);
    CHECK(host->DownLinkRead == PciHostDownLinkReadsOnes);
    CHECK(PciHostDestroy(host) == OS_EOK);

    // No device answers, so the scan of a discovered host adds nothing.
    g_defaultConfigValue = UINT32_MAX;
    __CheckDiscoveredDownLinkRead(&firmware, PciHostDownLinkUnknown);
#ifdef __OSCONFIG_HAS_LEGACY_PCI
    __CheckDiscoveredDownLinkRead(NULL, PciHostDownLinkReadsOnes);
    CHECK(PciLegacyHostCreate(&host) == OS_EOK);
    CHECK(host->DownLinkRead == PciHostDownLinkReadsOnes);
    CHECK(PciHostDestroy(host) == OS_EOK);
#else
    __CheckDiscoveredDownLinkRead(NULL, PciHostDownLinkUnknown);
#endif
    g_defaultConfigValue = 0x1234;
}

static void
__ConfigAccessByAddress(void)
{
    size_t value = 0;

    CHECK(g_pciRoots.count == 0);
    CHECK(PciConfigRead(0, 0, 0, 0, 0, 4, &value) == OS_ENOENT);
    __ConfigAccessEcamHost();
#ifdef __OSCONFIG_HAS_LEGACY_PCI
    __ConfigAccessLegacyHost();
#endif
    __ConfigDownLinkReads();
    CHECK(g_pciRoots.count == 0);
    puts("PCI configuration by address: registered hosts only, critical section, refusals, port lock and "
         "down link answers passed");
}
