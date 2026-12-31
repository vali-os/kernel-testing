// Runs deviced's ACPI namespace code (services/deviced/firmware/acpi) on the
// host, linked with the real ACPICA from librt/libacpi and the userspace OS
// layer (osvaliu*.c), against fake system calls. namespace_test.py builds it
// and checks what it prints.
//
// The fake kernel has a small physical memory with synthetic tables (RSDP,
// XSDT, a hardware-reduced FADT, the MCFG and a DSDT that the runner writes
// with aml.py), one ECAM window for segment 0 bus 0, a page of firmware RAM,
// a page of device registers and kernel RAM that it refuses. FirmwareDmaQuery
// answers what the runner asks for. With x86 the FADT is a full one with PM1
// and GPE register blocks in I/O ports, as on a PC, and FirmwareSleepValuesSet
// prints what deviced hands over.
//
// Usage: namespace-test <dsdt file> [options]
//   dma=direct|translated|none|incoherent  the FirmwareDmaQuery answer
//   any-memory                             map any address that is not
//                                          kernel RAM, as zeroed memory (for
//                                          firmware dumps)
//   ecam-busy                              the ECAM window is registered by
//                                          someone else than a PCI host of
//                                          deviced, so the kernel refuses
//                                          every page of it
//   host=<segment>,<first>,<last>,<kind>   a registered PCI host of deviced
//                                          covers these buses. <kind> is ecam
//                                          or legacy (registers below 256).
//                                          It reads and writes the ECAM
//                                          memory of the test.
//   no-mcfg                                the tables have no MCFG
//   query-fails                            FirmwareQuery fails, so the table
//                                          step can't start
//   x86                                    a full FADT: PM1a event 0x600, PM1a
//                                          control 0x604, PM timer 0x608 and
//                                          GPE0 0x620 (8 bytes), SCI 9. The
//                                          firmware left every PM1 and GPE
//                                          enable bit set. Port writes print.
//   sleep-result=<n>                       what FirmwareSleepValuesSet answers
//   poweroff                               sets the GPE enable bits again,
//                                          then runs AcpiNamespacePowerOffPrepare
//   facs                                   (x86) the FADT names a FACS, so
//                                          ACPICA uses the global lock
//   gl-firmware                            (x86, with facs) firmware holds the
//                                          global lock. When ACPICA marks it
//                                          pending, a firmware thread releases
//                                          it, sets the global lock status and
//                                          fires the SCI, as hardware does.
//   sci-refused=<n>                        the kernel refuses the SCI with <n>
//   gpe-memory                             (x86) GPE0 is in memory, not ports
//   madt-sci-high                          (x86) the tables have a MADT whose
//                                          interrupt source override makes
//                                          the SCI (IRQ 9) level and active
//                                          high, as QEMU's does
//   gpe-enable=<n>                         AcpiEnableGpe for GPE <n>
//   fire-gpe=<n>                           sets the status of GPE <n>, fires
//                                          the SCI and waits until the SCI
//                                          job and the GPE method are done
//   fire-none                              fires the SCI with nothing pending
//                                          (another device on a shared line)
//   fire-power-button                      sets the power button status, fires
//                                          the SCI and waits for the SCI job
//   print-gpe                              prints GPE0 status and enable
//   wait-events                            AcpiOsWaitEventsComplete, so queued
//                                          notify work has run
//   irq=<root>,<bridges>,<device>,<function>,<pin>
//                                          an interrupt query. <bridges> is a
//                                          '/'-separated list of dev.fn, or -.
//   motherboard                            print the ranges of the motherboard
//                                          devices
//   read=<path>                            print an integer of the namespace
//   wait=<ms>                              sleep, so a request the test gave
//                                          up on can finish on the AML thread
//
// It prints one line per log line ("log <level> <text>") and per result:
//   start tables <outcome> <status>, start namespace <outcome> <status>
//   root <id> <segment> <bus start> <bus end> <windows> <dma status> <flags>
//        <limit> <cache policy>
//   window <root> <index> <space> <attributes> <bus> <cpu> <length>
//   domainwindow <root> <index> <space> <attributes> <bus> <cpu> <length>
//        a memory window that deviced's PCI host code passes to
//        DmaDomainCreate when the root is translated
//   irq <query> <status> <line> <conform>
//   motherboard <space> <base> <length>, then motherboard end <status>
//   read <path> <status> <value>
//   portwrite <port> <bytes> <value>         (x86 only)
//   sleepvalues <state> <a> <b>             each FirmwareSleepValuesSet
//   poweroff begin, poweroff <status>, enables <PM1 enable> <GPE0 enable>
//   ecam <reads> <writes> <live registrations>
//   pciaddress <value>                       each write to the address port
//                                            0xCF8 (x86 only)
//   ports <registrations made> <live registrations> of the ports 0xCF8
//   pages <registrations made> of ECAM pages
//   host <reads> <writes>                    accesses through the fake host
//   sci <line> <flags>                       the line deviced reserved for the
//                                            SCI, -1 when it has none
//   fire <what> <handled>                    a fired SCI and the fast handler's
//                                            answer (1 handled, 0 not)
//   gpe <status> <enable>                    GPE0 status and enable after it
//   pm1 <status> <enable>                    PM1a status and enable after a
//                                            power button press
//   global lock <value>                      what \GLCK returned
//   jobs <detached> <shared>                 the jobs deviced queued: the AML
//                                            thread must be detached, the SCI
//                                            job not
#include <firmware/acpi/acpica.h>
#include <firmware/acpi/namespace.h>
#include <firmware/acpi/power.h>
#include <firmware/acpi/tables.h>
#include <bus/pci/acpi-query.h>
#include <bus/pci/config.h>
#include <bus/pci/dma.h>
#include <bus/pci/host-private.h>
#include <ddk/firmware/firmware.h>
#include <ddk/io.h>
#include <os/syslog.h>
#include <assert.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "sci_fake.h"

/******************************************************************************
 * The fake physical memory
 *****************************************************************************/

#define TEST_TABLES_BASE    0x7f000000ULL // firmware RAM, cached: the tables
#define TEST_TABLES_SIZE    0x800000
#define TEST_RSDP           (TEST_TABLES_BASE + 0x0)
#define TEST_XSDT           (TEST_TABLES_BASE + 0x100)
#define TEST_FADT           (TEST_TABLES_BASE + 0x200)
#define TEST_MCFG           (TEST_TABLES_BASE + 0x400)
#define TEST_FACS           (TEST_TABLES_BASE + 0x600)
#define TEST_MADT           (TEST_TABLES_BASE + 0x700)
#define TEST_DSDT           (TEST_TABLES_BASE + 0x1000)
#define TEST_FIRMWARE_RAM   0x81d20000ULL // firmware RAM that AML reads
#define TEST_REGISTERS      0x0a400000ULL // device registers that AML reads
#define TEST_KERNEL_RAM     0x40000000ULL // refused
#define TEST_ECAM_BASE      0x4010000000ULL
#define TEST_ECAM_SIZE      0x100000      // segment 0, bus 0

struct TestRegion {
    uint64_t Physical;
    size_t   Length;
    uint32_t Kind;
    uint8_t* Memory;
};

static _Alignas(4096) uint8_t g_tables[TEST_TABLES_SIZE];
static _Alignas(4096) uint8_t g_firmwareRam[0x1000];
static _Alignas(4096) uint8_t g_registers[0x1000];
static _Alignas(4096) uint8_t g_ecam[TEST_ECAM_SIZE];

static struct TestRegion g_regions[] = {
    { TEST_TABLES_BASE, TEST_TABLES_SIZE, OSFIRMWAREMEMORY_CACHED, g_tables },
    { TEST_FIRMWARE_RAM, sizeof(g_firmwareRam), OSFIRMWAREMEMORY_CACHED, g_firmwareRam },
    { TEST_REGISTERS, sizeof(g_registers), OSFIRMWAREMEMORY_DEVICE, g_registers },
};

// Mappings of any-memory mode: zeroed buffers, freed on unmap.
struct TestAnyMapping {
    void*  Address;
    size_t Length;
};

static struct TestAnyMapping g_anyMappings[4096];
static int                   g_anyMemory;
static int                   g_failQuery;
static int                   g_liveMappings;

static void
__Print(const char* format, ...)
{
    va_list arguments;

    va_start(arguments, format);
    vprintf(format, arguments);
    va_end(arguments);
    fflush(stdout);
}

oserr_t
FirmwareQuery(OSFirmwareInfo_t* infoOut)
{
    if (g_failQuery) {
        return OS_EUNKNOWN;
    }
    memset(infoOut, 0, sizeof(*infoOut));
    infoOut->Available = OSFIRMWARE_ACPI;
    infoOut->Primary = OSFIRMWARE_ACPI;
    infoOut->Acpi.RsdpAddress = TEST_RSDP;
    return OS_EOK;
}

oserr_t
FirmwareMemoryMap(const OSFirmwareMemoryRequest_t* request, OSFirmwareMemoryMapping_t* mappingOut)
{
    assert(request != NULL && mappingOut != NULL && request->Length != 0);
    for (size_t i = 0; i < sizeof(g_regions) / sizeof(g_regions[0]); i++) {
        struct TestRegion* region = &g_regions[i];
        if (request->Physical >= region->Physical && request->Physical - region->Physical < region->Length &&
            request->Length <= region->Length - (request->Physical - region->Physical)) {
            mappingOut->Address = region->Memory + (request->Physical - region->Physical);
            mappingOut->Length = request->Length;
            mappingOut->Kind = region->Kind;
            g_liveMappings++;
            return OS_EOK;
        }
    }

    if (request->Physical >= TEST_KERNEL_RAM && request->Physical < TEST_KERNEL_RAM + 0x10000000) {
        return OS_EPERMISSIONS;
    }

    // A firmware dump touches addresses of its own machine. They read as
    // zeroed Device memory. Very large windows are refused like a range the
    // kernel can't map.
    if (g_anyMemory && request->Length <= 0x4000000) {
        for (size_t i = 0; i < sizeof(g_anyMappings) / sizeof(g_anyMappings[0]); i++) {
            if (g_anyMappings[i].Address == NULL) {
                g_anyMappings[i].Address = calloc(1, request->Length);
                assert(g_anyMappings[i].Address != NULL);
                g_anyMappings[i].Length = request->Length;
                mappingOut->Address = g_anyMappings[i].Address;
                mappingOut->Length = request->Length;
                mappingOut->Kind = OSFIRMWAREMEMORY_DEVICE;
                g_liveMappings++;
                return OS_EOK;
            }
        }
    }
    return OS_ENOTSUPPORTED;
}

oserr_t
FirmwareMemoryUnmap(void* address, size_t length)
{
    for (size_t i = 0; i < sizeof(g_regions) / sizeof(g_regions[0]); i++) {
        struct TestRegion* region = &g_regions[i];
        if ((uint8_t*)address >= region->Memory && (uint8_t*)address + length <= region->Memory + region->Length) {
            g_liveMappings--;
            return OS_EOK;
        }
    }
    for (size_t i = 0; i < sizeof(g_anyMappings) / sizeof(g_anyMappings[0]); i++) {
        if (g_anyMappings[i].Address == address) {
            assert(g_anyMappings[i].Length == length);
            free(address);
            g_anyMappings[i].Address = NULL;
            g_liveMappings--;
            return OS_EOK;
        }
    }
    assert(0 && "unmap of an address FirmwareMemoryMap never returned");
    return OS_EINVALPARAMS;
}

/******************************************************************************
 * The fake DMA tables
 *****************************************************************************/

static const char* g_dmaAnswer = "direct";
static unsigned    g_dmaQueries;

oserr_t
FirmwareTableLocate(const OSFirmwareTableKey_t* key, OSFirmwareTable_t* tableOut)
{
    (void)key;
    (void)tableOut;
    return OS_ENOENT;
}

oserr_t
FirmwareTableRead(const OSFirmwareTableKey_t* key, void* buffer, size_t size, size_t* lengthOut)
{
    (void)key;
    (void)buffer;
    (void)size;
    if (lengthOut != NULL) {
        *lengthOut = 0;
    }
    return OS_ENOENT;
}

void
AcpiPowerReportBattery(const struct AcpiBatterySnapshot* snapshot)
{
    (void)snapshot;
}

void
AcpiPowerReportAcAdapter(const struct AcpiAcAdapterSnapshot* snapshot)
{
    (void)snapshot;
}

oserr_t
FirmwareDmaQuery(const OSFirmwareDmaQuery_t* query, OSFirmwareDmaRoute_t* routeOut)
{
    assert(query->Kind == OSFIRMWAREDMA_PCI_SEGMENT);
    g_dmaQueries++;
    memset(routeOut, 0, sizeof(*routeOut));
    if (!strcmp(g_dmaAnswer, "none")) {
        routeOut->Status = OS_ENOENT;
        return OS_EOK;
    }
    routeOut->Status = OS_EOK;
    routeOut->Flags = !strcmp(g_dmaAnswer, "translated") ? ACPI_PCI_DMA_TRANSLATED : ACPI_PCI_DMA_DIRECT;
    routeOut->TableCoherent = !strcmp(g_dmaAnswer, "incoherent") ? 0 : 1;
    routeOut->AddressLimit = 0xffffffffffULL;
    return OS_EOK;
}

/******************************************************************************
 * The fake device I/O: the ECAM window (memory) and I/O ports
 *****************************************************************************/

static unsigned g_ecamReads;
static unsigned g_ecamWrites;
static unsigned g_ecamRegistrations;
static unsigned g_ecamRegistrationsMade;
static int      g_ecamBusy;
static int      g_noMcfg;
// The ECAM pages registered now. The fake kernel refuses a second
// registration of a page that is still registered, as the real one does.
static uintptr_t g_livePages[16];
// The legacy configuration ports: registrations made and live, and the
// address last written to 0xCF8.
#define TEST_PCI_PORTS     0xCF8
static unsigned g_portRegistrations;
static unsigned g_portRegistrationsMade;
static int      g_portAcquired;
static uint32_t g_pciAddress;
static uint8_t  g_ports[0x10000];
static int      g_x86;

// The x86 register blocks of the full FADT, in I/O ports.
#define TEST_PM1A_EVENT    0x600
#define TEST_PM1A_ENABLE   0x602
#define TEST_PM1A_CONTROL  0x604
#define TEST_PM_TIMER      0x608
#define TEST_GPE0          0x620
#define TEST_GPE0_LENGTH   8
#define TEST_GPE0_ENABLE   (TEST_GPE0 + TEST_GPE0_LENGTH / 2)
#define TEST_SCI           9
// The global lock status bit of PM1 status (GBL_STS).
#define TEST_PM1_GLOBAL_LOCK_STATUS 0x20

static int g_facs;
static int g_madtSciHigh;
static int g_globalLockFirmware;
static int g_gpeMemory;

// PM1 and GPE status registers clear the bits written as 1.
static int
__IsStatusPort(size_t port)
{
    return (port >= TEST_PM1A_EVENT && port < TEST_PM1A_ENABLE) ||
           (port >= TEST_GPE0 && port < TEST_GPE0_ENABLE);
}

oserr_t
DeviceIoCreateMemory(DeviceIo_t* ioSpace, uintptr_t physicalBase, size_t length)
{
    memset(ioSpace, 0, sizeof(*ioSpace));
    assert(physicalBase >= TEST_ECAM_BASE && physicalBase + length <= TEST_ECAM_BASE + TEST_ECAM_SIZE);
    assert(length == 4096 && !(physicalBase & 0xfff));
    if (g_ecamBusy) {
        return OS_EBUSY;
    }
    for (size_t i = 0; i < sizeof(g_livePages) / sizeof(g_livePages[0]); i++) {
        if (g_livePages[i] == physicalBase) {
            return OS_EBUSY;
        }
    }
    for (size_t i = 0; i < sizeof(g_livePages) / sizeof(g_livePages[0]); i++) {
        if (g_livePages[i] == 0) {
            g_livePages[i] = physicalBase;
            break;
        }
    }
    ioSpace->Type = DeviceIoMemoryBased;
    ioSpace->Access.Memory.PhysicalBase = physicalBase;
    ioSpace->Access.Memory.Length = length;
    ioSpace->Id = 1000 + g_ecamRegistrationsMade++;
    g_ecamRegistrations++;
    return OS_EOK;
}

oserr_t
DeviceIoCreatePort(DeviceIo_t* ioSpace, uint16_t port, size_t length)
{
    memset(ioSpace, 0, sizeof(*ioSpace));
    if (port <= TEST_PCI_PORTS + 7 && port + length > TEST_PCI_PORTS) {
        assert(port == TEST_PCI_PORTS && length == 8);
        if (g_portRegistrations != 0) {
            return OS_EBUSY;
        }
        g_portRegistrations++;
        g_portRegistrationsMade++;
    }
    ioSpace->Type = DeviceIoPortBased;
    ioSpace->Access.Port.Base = port;
    ioSpace->Access.Port.Length = length;
    return OS_EOK;
}

oserr_t
DeviceIoAcquire(DeviceIo_t* ioSpace)
{
    if (ioSpace->Type == DeviceIoMemoryBased) {
        ioSpace->Access.Memory.VirtualBase =
            (uintptr_t)&g_ecam[ioSpace->Access.Memory.PhysicalBase - TEST_ECAM_BASE];
    }
    if (ioSpace->Type == DeviceIoPortBased && ioSpace->Access.Port.Base == TEST_PCI_PORTS) {
        assert(!g_portAcquired);
        g_portAcquired = 1;
    }
    return OS_EOK;
}

oserr_t
DeviceIoRelease(DeviceIo_t* ioSpace)
{
    assert(ioSpace->Type != DeviceIoMemoryBased || ioSpace->Access.Memory.VirtualBase != 0);
    if (ioSpace->Type == DeviceIoPortBased && ioSpace->Access.Port.Base == TEST_PCI_PORTS) {
        assert(g_portAcquired);
        g_portAcquired = 0;
    }
    ioSpace->Access.Memory.VirtualBase = 0;
    return OS_EOK;
}

oserr_t
DeviceIoDestroy(DeviceIo_t* ioSpace)
{
    assert(ioSpace->Type != DeviceIoMemoryBased || ioSpace->Access.Memory.VirtualBase == 0);
    if (ioSpace->Type == DeviceIoMemoryBased) {
        assert(g_ecamRegistrations > 0);
        g_ecamRegistrations--;
        for (size_t i = 0; i < sizeof(g_livePages) / sizeof(g_livePages[0]); i++) {
            if (g_livePages[i] == ioSpace->Access.Memory.PhysicalBase) {
                g_livePages[i] = 0;
            }
        }
    }
    if (ioSpace->Type == DeviceIoPortBased && ioSpace->Access.Port.Base == TEST_PCI_PORTS) {
        // The kernel keeps a range that is still acquired registered.
        assert(!g_portAcquired);
        assert(g_portRegistrations > 0);
        g_portRegistrations--;
    }
    return OS_EOK;
}

// The configuration space of one function on segment 0, or NULL. The test
// ECAM memory holds bus 0 of segment 0 only.
static uint8_t*
__ConfigSpace(unsigned int segment, unsigned int bus, unsigned int device, unsigned int function)
{
    if (segment != 0 || bus != 0) {
        return NULL;
    }
    return &g_ecam[(device << 15) | (function << 12)];
}

// The register that the address in 0xCF8 selects, plus the byte lane of the
// data port. NULL when the address is not enabled or names no function of
// the test memory.
static uint8_t*
__PortRegister(size_t lane)
{
    uint8_t* space;

    if (!(g_pciAddress & 0x80000000U)) {
        return NULL;
    }
    space = __ConfigSpace(0, (g_pciAddress >> 16) & 0xff, (g_pciAddress >> 11) & 0x1f, (g_pciAddress >> 8) & 0x7);
    return space == NULL ? NULL : space + (g_pciAddress & 0xfc) + lane;
}

size_t
DeviceIoRead(DeviceIo_t* ioSpace, size_t offset, size_t length)
{
    size_t value = 0;

    if (ioSpace->Type == DeviceIoMemoryBased) {
        assert(offset + length <= ioSpace->Access.Memory.Length && ioSpace->Access.Memory.VirtualBase != 0);
        memcpy(&value, (void*)(ioSpace->Access.Memory.VirtualBase + offset), length);
        g_ecamReads++;
        return value;
    }
    if (ioSpace->Access.Port.Base == TEST_PCI_PORTS) {
        uint8_t* reg;

        // Only the data port is read, with the access inside its 4 bytes.
        assert(offset >= 4 && offset + length <= 8);
        reg = __PortRegister(offset - 4);
        if (reg == NULL) {
            return ((size_t)1 << (length * 8)) - 1;
        }
        memcpy(&value, reg, length);
        return value;
    }
    memcpy(&value, &g_ports[ioSpace->Access.Port.Base + offset], length);
    return value;
}

oserr_t
DeviceIoWrite(DeviceIo_t* ioSpace, size_t offset, size_t value, size_t length)
{
    if (ioSpace->Type == DeviceIoMemoryBased) {
        assert(offset + length <= ioSpace->Access.Memory.Length && ioSpace->Access.Memory.VirtualBase != 0);
        memcpy((void*)(ioSpace->Access.Memory.VirtualBase + offset), &value, length);
        g_ecamWrites++;
        return OS_EOK;
    }
    if (ioSpace->Access.Port.Base == TEST_PCI_PORTS) {
        uint8_t* reg;

        if (offset == 0) {
            assert(length == 4);
            g_pciAddress = (uint32_t)value;
            __Print("pciaddress 0x%x\n", g_pciAddress);
            return OS_EOK;
        }
        assert(offset >= 4 && offset + length <= 8);
        reg = __PortRegister(offset - 4);
        if (reg != NULL) {
            memcpy(reg, &value, length);
        }
        return OS_EOK;
    }
    for (size_t i = 0; i < length; i++) {
        size_t  port = ioSpace->Access.Port.Base + offset + i;
        uint8_t byte = (uint8_t)(value >> (i * 8));

        g_ports[port] = __IsStatusPort(port) ? (uint8_t)(g_ports[port] & ~byte) : byte;
    }
    if (g_x86) {
        __Print("portwrite 0x%zx %zu 0x%zx\n", (size_t)ioSpace->Access.Port.Base + offset, length, value);
    }
    return OS_EOK;
}

/******************************************************************************
 * The fake PCI host of deviced (bus/pci/config.c)
 *****************************************************************************/

// The registered host of the host= option: what it covers and whether it
// reaches extended registers. Without the option no host is registered.
static int          g_hostPresent;
static unsigned int g_hostSegment;
static unsigned int g_hostBusStart;
static unsigned int g_hostBusEnd;
static int          g_hostExtended;
static unsigned     g_hostReads;
static unsigned     g_hostWrites;

// Finds the configuration register an access through the fake host reaches.
static oserr_t
__HostRegister(unsigned int segment, unsigned int bus, unsigned int slot, unsigned int function,
               size_t reg, size_t width, uint8_t** registerOut)
{
    size_t limit = g_hostExtended ? 4096 : 256;

    if (!g_hostPresent || segment != g_hostSegment || bus < g_hostBusStart || bus > g_hostBusEnd) {
        return OS_ENOENT;
    }
    assert(slot < 32 && function < 8 && (width == 1 || width == 2 || width == 4) && !(reg & (width - 1)));
    if (reg >= limit || width > limit - reg) {
        return OS_ENOTSUPPORTED;
    }
    *registerOut = __ConfigSpace(segment, bus, slot, function);
    if (*registerOut != NULL) {
        *registerOut += reg;
    }
    return OS_EOK;
}

oserr_t
PciConfigRead(unsigned int segment, unsigned int bus, unsigned int slot, unsigned int function,
              size_t reg, size_t width, size_t* valueOut)
{
    uint8_t* target = NULL;
    oserr_t  status;

    status = __HostRegister(segment, bus, slot, function, reg, width, &target);
    if (status != OS_EOK) {
        return status;
    }
    g_hostReads++;
    *valueOut = ((size_t)1 << (width * 8)) - 1;
    if (target != NULL) {
        *valueOut = 0;
        memcpy(valueOut, target, width);
    }
    return OS_EOK;
}

oserr_t
PciConfigWrite(unsigned int segment, unsigned int bus, unsigned int slot, unsigned int function,
               size_t reg, size_t width, size_t value)
{
    uint8_t* target = NULL;
    oserr_t  status;

    status = __HostRegister(segment, bus, slot, function, reg, width, &target);
    if (status != OS_EOK) {
        return status;
    }
    g_hostWrites++;
    if (target != NULL) {
        memcpy(target, &value, width);
    }
    return OS_EOK;
}

/******************************************************************************
 * The fake sleep values call
 *****************************************************************************/

static oserr_t g_sleepResult = OS_EOK;

oserr_t
FirmwareSleepValuesSet(uint32_t sleepState, uint8_t sleepTypeA, uint8_t sleepTypeB)
{
    __Print("sleepvalues %u %u %u\n", sleepState, sleepTypeA, sleepTypeB);
    return g_sleepResult;
}

/******************************************************************************
 * The fake log
 *****************************************************************************/

void
OSSysLogWrite(enum OSSysLogLevel level, const char* format, ...)
{
    char    line[1024];
    va_list arguments;

    va_start(arguments, format);
    vsnprintf(line, sizeof(line), format, arguments);
    va_end(arguments);
    assert((unsigned int)level < 4);
    __Print("log %u %s\n", level, line);
}

/******************************************************************************
 * Synthetic tables
 *****************************************************************************/

static void
__Checksum(ACPI_TABLE_HEADER* header)
{
    uint8_t sum = 0;

    header->Checksum = 0;
    for (UINT32 i = 0; i < header->Length; i++) {
        sum += ((uint8_t*)header)[i];
    }
    header->Checksum = (uint8_t)(0 - sum);
}

static void
__Header(ACPI_TABLE_HEADER* header, const char* signature, UINT32 length, UINT8 revision)
{
    memcpy(header->Signature, signature, 4);
    header->Length = length;
    header->Revision = revision;
    memcpy(header->OemId, "VALIOS", 6);
    memcpy(header->OemTableId, "TESTTBLS", 8);
    header->OemRevision = 1;
    memcpy(header->AslCompilerId, "VALI", 4);
    header->AslCompilerRevision = 1;
}

static void
__BuildTables(const char* dsdtPath)
{
    ACPI_TABLE_RSDP*       rsdp = (void*)&g_tables[TEST_RSDP - TEST_TABLES_BASE];
    ACPI_TABLE_XSDT*       xsdt = (void*)&g_tables[TEST_XSDT - TEST_TABLES_BASE];
    ACPI_TABLE_FADT*       fadt = (void*)&g_tables[TEST_FADT - TEST_TABLES_BASE];
    ACPI_TABLE_MCFG*       mcfg = (void*)&g_tables[TEST_MCFG - TEST_TABLES_BASE];
    ACPI_MCFG_ALLOCATION*  allocation = (void*)(mcfg + 1);
    uint8_t*               dsdt = &g_tables[TEST_DSDT - TEST_TABLES_BASE];
    UINT64                 entries[3] = { TEST_FADT, TEST_MCFG, 0 };
    UINT32                 entryCount = g_noMcfg ? 1 : 2;
    FILE*                  file;
    size_t                 length;
    uint8_t                sum = 0;

    file = fopen(dsdtPath, "rb");
    assert(file != NULL);
    length = fread(dsdt, 1, TEST_TABLES_SIZE - (TEST_DSDT - TEST_TABLES_BASE), file);
    assert(length >= sizeof(ACPI_TABLE_HEADER) && feof(file));
    fclose(file);
    assert(((ACPI_TABLE_HEADER*)dsdt)->Length == length);

    memcpy(rsdp->Signature, ACPI_SIG_RSDP, 8);
    memcpy(rsdp->OemId, "VALIOS", 6);
    rsdp->Revision = 2;
    rsdp->Length = sizeof(ACPI_TABLE_RSDP);
    rsdp->XsdtPhysicalAddress = TEST_XSDT;
    for (int i = 0; i < 20; i++) {
        sum += ((uint8_t*)rsdp)[i];
    }
    rsdp->Checksum = (uint8_t)(0 - sum);
    sum = 0;
    for (UINT32 i = 0; i < rsdp->Length; i++) {
        sum += ((uint8_t*)rsdp)[i];
    }
    rsdp->ExtendedChecksum = (uint8_t)(0 - sum);

    if (g_madtSciHigh) {
        ACPI_TABLE_MADT*              madt = (void*)&g_tables[TEST_MADT - TEST_TABLES_BASE];
        ACPI_MADT_INTERRUPT_OVERRIDE* override = (void*)(madt + 1);

        // One interrupt source override: IRQ 9 to GSI 9, level triggered and
        // active high (flags 0xd), as QEMU writes it for the SCI.
        __Header(&madt->Header, ACPI_SIG_MADT, sizeof(ACPI_TABLE_MADT) + sizeof(ACPI_MADT_INTERRUPT_OVERRIDE), 3);
        madt->Address = 0xfee00000;
        override->Header.Type = ACPI_MADT_TYPE_INTERRUPT_OVERRIDE;
        override->Header.Length = sizeof(ACPI_MADT_INTERRUPT_OVERRIDE);
        override->SourceIrq = 9;
        override->GlobalIrq = 9;
        override->IntiFlags = ACPI_MADT_POLARITY_ACTIVE_HIGH | ACPI_MADT_TRIGGER_LEVEL;
        __Checksum(&madt->Header);
        entries[entryCount++] = TEST_MADT;
    }

    __Header(&xsdt->Header, ACPI_SIG_XSDT, sizeof(ACPI_TABLE_HEADER) + entryCount * sizeof(entries[0]), 1);
    memcpy(&xsdt->TableOffsetEntry[0], entries, entryCount * sizeof(entries[0]));
    __Checksum(&xsdt->Header);

    // A hardware-reduced FADT, as on every AArch64 machine. Or a full FADT
    // with the register blocks of a PC, given as 32-bit port blocks, which
    // ACPICA turns into generic address structures. Without an SMI command
    // port the platform is in ACPI mode already.
    __Header(&fadt->Header, ACPI_SIG_FADT, sizeof(ACPI_TABLE_FADT), 6);
    fadt->MinorRevision = 3;
    if (g_x86) {
        fadt->SciInterrupt = TEST_SCI;
        fadt->Pm1aEventBlock = TEST_PM1A_EVENT;
        fadt->Pm1EventLength = 4;
        fadt->Pm1aControlBlock = TEST_PM1A_CONTROL;
        fadt->Pm1ControlLength = 2;
        fadt->PmTimerBlock = TEST_PM_TIMER;
        fadt->PmTimerLength = 4;
        fadt->Gpe0Block = TEST_GPE0;
        fadt->Gpe0BlockLength = TEST_GPE0_LENGTH;
        // The firmware left every event enabled. Loading the namespace must
        // turn them off until ACPICA enables what it handles.
        memset(&g_ports[TEST_PM1A_ENABLE], 0xff, 2);
        memset(&g_ports[TEST_GPE0_ENABLE], 0xff, TEST_GPE0_LENGTH / 2);
        if (g_gpeMemory) {
            fadt->Gpe0Block = 0;
            fadt->XGpe0Block.SpaceId = ACPI_ADR_SPACE_SYSTEM_MEMORY;
            fadt->XGpe0Block.BitWidth = TEST_GPE0_LENGTH * 8;
            fadt->XGpe0Block.Address = TEST_REGISTERS;
        }
        if (g_facs) {
            ACPI_TABLE_FACS* facs = (ACPI_TABLE_FACS*)&g_tables[TEST_FACS - TEST_TABLES_BASE];

            memcpy(facs->Signature, ACPI_SIG_FACS, 4);
            facs->Length = 64;
            facs->Version = 2;
            // Bit 1 owned, bit 0 pending (ACPI 6.5, 5.2.10.1).
            facs->GlobalLock = g_globalLockFirmware ? 0x2 : 0;
            fadt->XFacs = TEST_FACS;
        }
    } else {
        fadt->Flags = ACPI_FADT_HW_REDUCED;
        fadt->ArmBootFlags = ACPI_FADT_PSCI_COMPLIANT;
    }
    fadt->XDsdt = TEST_DSDT;
    __Checksum(&fadt->Header);

    __Header(&mcfg->Header, ACPI_SIG_MCFG, sizeof(ACPI_TABLE_MCFG) + sizeof(ACPI_MCFG_ALLOCATION), 1);
    allocation->Address = TEST_ECAM_BASE;
    allocation->PciSegment = 0;
    allocation->StartBusNumber = 0;
    allocation->EndBusNumber = 0;
    __Checksum(&mcfg->Header);

    // The mailbox that AML reads in firmware RAM.
    g_firmwareRam[0] = 0x0d;
    g_firmwareRam[1] = 0xf0;
    g_firmwareRam[2] = 0xa5;
    g_firmwareRam[3] = 0x5a;

    // Function 0:1.0 (a root port) answers vendor 0x1b36, device 0x000c.
    g_ecam[(1 << 15) + 0] = 0x36;
    g_ecam[(1 << 15) + 1] = 0x1b;
    g_ecam[(1 << 15) + 2] = 0x0c;
    g_ecam[(1 << 15) + 3] = 0x00;
}

/******************************************************************************
 * The checks
 *****************************************************************************/

// deviced's PCI host code takes the identification from the host. The test
// host is never registered, so this only hands back the stored copy.
const struct PciHostIdentification*
PciHostGetIdentification(
    _In_ const PciHost_t* host)
{
    return &host->Identification;
}

// Loads a root into a PCI host through deviced's PCI code, as discovery does,
// and asks for its DMA description with the root treated as translated. The
// root windows in that description are what DmaDomainCreate receives for a
// device below the root.
static void
__PrintDomainWindows(
    _In_ const struct AcpiPciRoot* root)
{
    struct AcpiPciRoot       translated = *root;
    struct PciDmaDescription description;
    PciHost_t                host;
    oserr_t                  status;

    memset(&host, 0, sizeof(host));
    translated.DmaStatus = OS_EOK;
    translated.Dma.Flags = ACPI_PCI_DMA_TRANSLATED;
    translated.Dma.CachePolicy = SHMDeviceCacheCoherent;
    status = PciHostLoadAcpiRoot(&host, &translated);
    if (status != OS_EOK) {
        __Print("domainwindows end %u %u\n", root->Id, status);
        return;
    }

    status = PciHostGetAcpiDma(&host, &description);
    if (status != OS_EOK) {
        __Print("domainwindows end %u %u\n", root->Id, status);
        free(host.Resources.Windows);
        return;
    }

    for (uint32_t i = 0; i < description.RootWindowCount; i++) {
        const struct PciAddressWindow* window = &description.RootWindows[i];

        __Print("domainwindow %u %u %u %u 0x%llx 0x%llx 0x%llx\n", root->Id, i, window->Space,
                window->Attributes, (unsigned long long)window->BusBase,
                (unsigned long long)window->PhysicalBase, (unsigned long long)window->Length);
    }
    free(host.Resources.Windows);
}

// Prints the motherboard ranges as deviced's PCI code asks for them.
static void
__PrintMotherboard(void)
{
    struct AcpiPciQuery query = { .Type = AcpiPciQueryMotherboard };
    union AcpiPciResult result;
    oserr_t             status;

    for (query.Index = 0; ; query.Index++) {
        memset(&result, 0, sizeof(result));
        status = AcpiNamespacePciQuery(&query, &result);
        if (status != OS_EOK) {
            __Print("motherboard end %u\n", status);
            return;
        }
        assert(result.Window.BusBase == result.Window.PhysicalBase && result.Window.Attributes == 0);
        __Print("motherboard %u 0x%llx 0x%llx\n", result.Window.Space,
                (unsigned long long)result.Window.PhysicalBase, (unsigned long long)result.Window.Length);
    }
}

// Evaluates an object of a node as a driver does. Prints its status, and the integer it
// returned or 0.
static void
__EvaluateForDriver(const struct AcpiPciNode* node, const char* name)
{
    DeviceAcpiCall_t  call;
    DeviceAcpiValue_t value;
    uint64_t          integer = 0;
    oserr_t           status;

    assert(DeviceAcpiCallInitialize(&call, name) == OS_EOK);
    status = PciAcpiEvaluate(node->Handle, node->Path, &call.Request);
    if (status == OS_EOK && call.Request.Count != 0) {
        assert(DeviceAcpiValueParse(call.Request.Data, call.Request.Length, 1, &value) == OS_EOK);
        assert(DeviceAcpiValueInteger(&value, &integer) == OS_EOK);
    }
    __Print("driver %s %u %llu\n", name, status, (unsigned long long)integer);
}

// The function 0 of a slot on the first root: runs _PS0 of its node as the power step of the
// PCI bus does, then asks for it as a driver, and reads how often it ran.
static void
__Power(uint8_t slot)
{
    struct AcpiPciQuery query = { .Type = AcpiPciQueryNode, .RootId = 1, .Address = { slot, 0 } };
    union AcpiPciResult result;

    memset(&result, 0, sizeof(result));
    assert(PciAcpiQuery(&query, &result) == OS_EOK);
    __Print("power %s %u\n", result.Node.Path, PciAcpiPowerOn(result.Node.Handle, result.Node.Path));
    __EvaluateForDriver(&result.Node, "_PS0");
    __EvaluateForDriver(&result.Node, "GCNT");
}

static void
__PrintRoots(void)
{
    struct AcpiPciQuery query = { .Type = AcpiPciQueryRoot };
    union AcpiPciResult result;
    struct AcpiPciRoot  root;
    oserr_t             status;

    for (query.Index = 0; ; query.Index++) {
        memset(&result, 0, sizeof(result));
        status = AcpiNamespacePciQuery(&query, &result);
        if (status != OS_EOK) {
            __Print("roots end %u\n", status);
            break;
        }
        root = result.Root;
        __Print("root %u %u %u %u %u %u %u 0x%llx %u\n", root.Id, root.Segment, root.BusStart, root.BusEnd,
                root.WindowCount, root.DmaStatus, root.Dma.Flags, (unsigned long long)root.Dma.AddressLimit,
                root.Dma.CachePolicy);
        for (uint32_t i = 0; i <= root.WindowCount; i++) {
            struct AcpiPciQuery window = { .Type = AcpiPciQueryWindow, .RootId = root.Id, .Index = i };
            memset(&result, 0, sizeof(result));
            status = AcpiNamespacePciQuery(&window, &result);
            if (status != OS_EOK) {
                __Print("windows end %u %u\n", root.Id, status);
                break;
            }
            __Print("window %u %u %u %u 0x%llx 0x%llx 0x%llx\n", root.Id, i, result.Window.Space,
                    result.Window.Attributes, (unsigned long long)result.Window.BusBase,
                    (unsigned long long)result.Window.PhysicalBase, (unsigned long long)result.Window.Length);
        }
        __PrintDomainWindows(&root);
    }
}

static void
__Interrupt(const char* text)
{
    struct AcpiPciQuery query = { .Type = AcpiPciQueryInterrupt };
    union AcpiPciResult result = { 0 };
    char                bridges[256];
    unsigned int        root;
    unsigned int        device;
    unsigned int        function;
    unsigned int        pin;
    char*               cursor;
    oserr_t             status;

    assert(sscanf(text, "%u,%255[^,],%u,%u,%u", &root, bridges, &device, &function, &pin) == 5);
    query.RootId = root;
    query.Address.Device = (uint8_t)device;
    query.Address.Function = (uint8_t)function;
    query.Pin = (uint8_t)pin;
    if (strcmp(bridges, "-") != 0) {
        for (cursor = strtok(bridges, "/"); cursor != NULL; cursor = strtok(NULL, "/")) {
            unsigned int bridgeDevice;
            unsigned int bridgeFunction;

            assert(sscanf(cursor, "%u.%u", &bridgeDevice, &bridgeFunction) == 2);
            query.Bridges[query.BridgeCount].Device = (uint8_t)bridgeDevice;
            query.Bridges[query.BridgeCount].Function = (uint8_t)bridgeFunction;
            query.BridgeCount++;
        }
    }
    status = AcpiNamespacePciQuery(&query, &result);
    __Print("irq %s %u %d 0x%x\n", text, status, result.Interrupt.Line, result.Interrupt.Conform);
}

// Reads an integer object. The AML thread is idle while this runs, so the
// call does not race it.
static void
__Read(const char* path)
{
    ACPI_OBJECT object;
    ACPI_BUFFER buffer = { sizeof(object), &object };
    ACPI_STATUS status;

    status = AcpiEvaluateObjectTyped(NULL, (char*)path, NULL, &buffer, ACPI_TYPE_INTEGER);
    __Print("read %s %u 0x%llx\n", path, status,
            ACPI_SUCCESS(status) ? (unsigned long long)object.Integer.Value : 0ULL);
}

/******************************************************************************
 * The SCI and the global lock
 *****************************************************************************/

// The global lock field of the FACS (offset 16). The table is packed, so the
// field is reached through its offset. The FACS of the test is aligned.
static uint32_t*
__GlobalLockField(void* facs)
{
    return (uint32_t*)((uint8_t*)facs + 16);
}

static int g_globalLockFired = -1;

// The firmware side of the global lock: waits until ACPICA marks the lock
// pending, then releases it and raises the global lock event.
static void*
__GlobalLockFirmware(void* argument)
{
    uint32_t* lock = __GlobalLockField(&g_tables[TEST_FACS - TEST_TABLES_BASE]);

    (void)argument;
    for (int i = 0; i < 10000; i++) {
        if (__atomic_load_n(lock, __ATOMIC_SEQ_CST) & 0x1U) {
            __atomic_store_n(lock, 0, __ATOMIC_SEQ_CST);
            g_ports[TEST_PM1A_EVENT] |= TEST_PM1_GLOBAL_LOCK_STATUS;
            g_globalLockFired = TestSciFire();
            return NULL;
        }
        usleep(1000);
    }
    return NULL;
}

// Runs \GLCK, which acquires the global lock that firmware holds.
static void
__GlobalLock(void)
{
    ACPI_OBJECT object;
    ACPI_BUFFER buffer = { sizeof(object), &object };
    ACPI_STATUS status;
    pthread_t   firmware;

    assert(pthread_create(&firmware, NULL, __GlobalLockFirmware, NULL) == 0);
    status = AcpiEvaluateObjectTyped(NULL, "\\GLCK", NULL, &buffer, ACPI_TYPE_INTEGER);
    assert(pthread_join(firmware, NULL) == 0);
    __Print("fire globallock %d\n", g_globalLockFired);
    __Print("global lock %u 0x%llx\n", status, ACPI_SUCCESS(status) ? (unsigned long long)object.Integer.Value : 0ULL);
}

static void
__PrintGpe(void)
{
    __Print("gpe 0x%x 0x%x\n", g_ports[TEST_GPE0], g_ports[TEST_GPE0_ENABLE]);
}

static void
__FireGpe(unsigned int gpe)
{
    int handled;

    g_ports[TEST_GPE0 + gpe / 8] |= (uint8_t)(1U << (gpe % 8));
    handled = TestSciFire();
    TestSciSettle();
    AcpiOsWaitEventsComplete();
    __Print("fire gpe%u %d\n", gpe, handled);
    __PrintGpe();
}

// Presses the fixed power button: its status bit is set (bit 8 of PM1
// status), the SCI fires, and the SCI job hands it to ACPICA.
static void
__FirePowerButton(void)
{
    int handled;

    g_ports[TEST_PM1A_EVENT + 1] |= 0x01;
    handled = TestSciFire();
    TestSciSettle();
    AcpiOsWaitEventsComplete();
    __Print("fire powerbutton %d\n", handled);
    __Print("pm1 0x%x 0x%x\n", g_ports[TEST_PM1A_EVENT] | (g_ports[TEST_PM1A_EVENT + 1] << 8),
            g_ports[TEST_PM1A_ENABLE] | (g_ports[TEST_PM1A_ENABLE + 1] << 8));
}

static void
__PrintEnables(void)
{
    uint16_t pm1Enable;
    uint32_t gpeEnable;

    memcpy(&pm1Enable, &g_ports[TEST_PM1A_ENABLE], sizeof(pm1Enable));
    memcpy(&gpeEnable, &g_ports[TEST_GPE0_ENABLE], sizeof(gpeEnable));
    __Print("enables 0x%x 0x%x\n", pm1Enable, gpeEnable);
}

// A GPE that is enabled when the machine powers off could raise the SCI
// while the kernel writes the sleep registers. The preparation must turn
// them off again.
static void
__PowerOff(void)
{
    oserr_t status;

    __PrintEnables();
    memset(&g_ports[TEST_GPE0_ENABLE], 0xff, TEST_GPE0_LENGTH / 2);
    __Print("poweroff begin\n");
    status = AcpiNamespacePowerOffPrepare();
    __Print("poweroff %u\n", status);
    __PrintEnables();
}

int
main(int argc, char** argv)
{
    struct DmStartupResult result;

    assert(argc >= 2);
    for (int i = 2; i < argc; i++) {
        if (!strncmp(argv[i], "dma=", 4)) {
            g_dmaAnswer = argv[i] + 4;
        } else if (!strcmp(argv[i], "any-memory")) {
            g_anyMemory = 1;
        } else if (!strcmp(argv[i], "ecam-busy")) {
            g_ecamBusy = 1;
        } else if (!strncmp(argv[i], "host=", 5)) {
            char kind[16];

            assert(sscanf(argv[i] + 5, "%u,%u,%u,%15s", &g_hostSegment, &g_hostBusStart, &g_hostBusEnd, kind) == 4);
            assert(!strcmp(kind, "ecam") || !strcmp(kind, "legacy"));
            g_hostExtended = !strcmp(kind, "ecam");
            g_hostPresent = 1;
        } else if (!strcmp(argv[i], "no-mcfg")) {
            g_noMcfg = 1;
        } else if (!strcmp(argv[i], "query-fails")) {
            g_failQuery = 1;
        } else if (!strcmp(argv[i], "x86")) {
            g_x86 = 1;
        } else if (!strncmp(argv[i], "sleep-result=", 13)) {
            g_sleepResult = (oserr_t)atoi(argv[i] + 13);
        } else if (!strcmp(argv[i], "facs")) {
            g_facs = 1;
        } else if (!strcmp(argv[i], "gl-firmware")) {
            g_globalLockFirmware = 1;
        } else if (!strcmp(argv[i], "madt-sci-high")) {
            g_madtSciHigh = 1;
        } else if (!strcmp(argv[i], "gpe-memory")) {
            g_gpeMemory = 1;
        } else if (!strncmp(argv[i], "sci-refused=", 12)) {
            TestSciRefuse((oserr_t)atoi(argv[i] + 12));
        }
    }
    __BuildTables(argv[1]);

    AcpiTablesStart(&result);
    __Print("start tables %u %u\n", result.Outcome, result.Status);
    AcpiNamespaceStart(&result);
    __Print("start namespace %u %u\n", result.Outcome, result.Status);

    // A second attempt reports the result of the first one.
    AcpiNamespaceStart(&result);
    __Print("again namespace %u %u\n", result.Outcome, result.Status);

    __PrintRoots();
    for (int i = 2; i < argc; i++) {
        if (!strncmp(argv[i], "irq=", 4)) {
            __Interrupt(argv[i] + 4);
        } else if (!strncmp(argv[i], "read=", 5)) {
            __Read(argv[i] + 5);
        } else if (!strcmp(argv[i], "motherboard")) {
            __PrintMotherboard();
        } else if (!strncmp(argv[i], "power=", 6)) {
            __Power((uint8_t)strtoul(argv[i] + 6, NULL, 0));
        } else if (!strcmp(argv[i], "poweroff")) {
            __PowerOff();
        } else if (!strncmp(argv[i], "gpe-enable=", 11)) {
            __Print("gpeenable %u\n", AcpiEnableGpe(NULL, (UINT32)atoi(argv[i] + 11)));
            __PrintGpe();
        } else if (!strncmp(argv[i], "fire-gpe=", 9)) {
            __FireGpe((unsigned int)atoi(argv[i] + 9));
        } else if (!strcmp(argv[i], "fire-none")) {
            __Print("fire none %d\n", TestSciFire());
        } else if (!strcmp(argv[i], "fire-power-button")) {
            __FirePowerButton();
        } else if (!strcmp(argv[i], "print-gpe")) {
            __PrintGpe();
        } else if (!strcmp(argv[i], "wait-events")) {
            AcpiOsWaitEventsComplete();
        } else if (!strcmp(argv[i], "gl-firmware")) {
            __GlobalLock();
        } else if (!strncmp(argv[i], "wait=", 5)) {
            usleep((useconds_t)atoi(argv[i] + 5) * 1000U);
        }
    }
    {
        int detached;
        int shared;

        TestJobsQueued(&detached, &shared);
        __Print("jobs %d %d\n", detached, shared);
    }
    {
        unsigned int flags;
        int          line = TestSciLine(&flags);

        __Print("sci %d 0x%x\n", line, flags);
    }
    __Print("ecam %u %u %u\n", g_ecamReads, g_ecamWrites, g_ecamRegistrations);
    __Print("pages %u\n", g_ecamRegistrationsMade);
    __Print("ports %u %u\n", g_portRegistrationsMade, g_portRegistrations);
    __Print("host %u %u\n", g_hostReads, g_hostWrites);
    __Print("dma queries %u\n", g_dmaQueries);
    __Print("done\n");
    return 0;
}
