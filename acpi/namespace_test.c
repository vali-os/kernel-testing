// Runs deviced's ACPI namespace code (services/deviced/firmware/acpi) on the
// host, linked with the real ACPICA from librt/libacpi and the userspace OS
// layer (osvaliu*.c), against fake system calls. namespace_test.py builds it
// and checks what it prints.
//
// The fake kernel has a small physical memory with synthetic tables (RSDP,
// XSDT, a hardware-reduced FADT, the MCFG and a DSDT that the runner writes
// with aml.py), one ECAM window for segment 0 bus 0, a page of firmware RAM,
// a page of device registers and kernel RAM that it refuses. FirmwareDmaQuery
// answers what the runner asks for.
//
// Usage: namespace-test <dsdt file> [options]
//   dma=direct|translated|none|incoherent  the FirmwareDmaQuery answer
//   any-memory                             map any address that is not
//                                          kernel RAM, as zeroed memory (for
//                                          firmware dumps)
//   ecam-busy                              the ECAM page is held by a PCI host
//   query-fails                            FirmwareQuery fails, so the table
//                                          step can't start
//   irq=<root>,<bridges>,<device>,<function>,<pin>
//                                          an interrupt query. <bridges> is a
//                                          '/'-separated list of dev.fn, or -.
//   read=<path>                            print an integer of the namespace
//
// It prints one line per log line ("log <level> <text>") and per result:
//   start tables <outcome> <status>, start namespace <outcome> <status>
//   root <id> <segment> <bus start> <bus end> <windows> <dma status> <flags>
//        <limit> <cache policy>
//   window <root> <index> <space> <attributes> <bus> <cpu> <length>
//   irq <query> <status> <line> <conform>
//   read <path> <status> <value>
//   ecam <reads> <writes>, maps <live mappings>
#include <firmware/acpi/acpica.h>
#include <firmware/acpi/namespace.h>
#include <firmware/acpi/tables.h>
#include <ddk/firmware.h>
#include <ddk/io.h>
#include <os/syslog.h>
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/******************************************************************************
 * The fake physical memory
 *****************************************************************************/

#define TEST_TABLES_BASE    0x7f000000ULL // firmware RAM, cached: the tables
#define TEST_TABLES_SIZE    0x800000
#define TEST_RSDP           (TEST_TABLES_BASE + 0x0)
#define TEST_XSDT           (TEST_TABLES_BASE + 0x100)
#define TEST_FADT           (TEST_TABLES_BASE + 0x200)
#define TEST_MCFG           (TEST_TABLES_BASE + 0x400)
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
static int      g_ecamBusy;
static uint8_t  g_ports[0x10000];

oserr_t
DeviceIoCreateMemory(DeviceIo_t* ioSpace, uintptr_t physicalBase, size_t length)
{
    memset(ioSpace, 0, sizeof(*ioSpace));
    assert(physicalBase >= TEST_ECAM_BASE && physicalBase + length <= TEST_ECAM_BASE + TEST_ECAM_SIZE);
    assert(length == 4096 && !(physicalBase & 0xfff));
    if (g_ecamBusy) {
        return OS_EBUSY;
    }
    ioSpace->Type = DeviceIoMemoryBased;
    ioSpace->Access.Memory.PhysicalBase = physicalBase;
    ioSpace->Access.Memory.Length = length;
    ioSpace->Id = 1000 + g_ecamRegistrations++;
    return OS_EOK;
}

oserr_t
DeviceIoCreatePort(DeviceIo_t* ioSpace, uint16_t port, size_t length)
{
    memset(ioSpace, 0, sizeof(*ioSpace));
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
    return OS_EOK;
}

oserr_t
DeviceIoRelease(DeviceIo_t* ioSpace)
{
    assert(ioSpace->Type != DeviceIoMemoryBased || ioSpace->Access.Memory.VirtualBase != 0);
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
    }
    return OS_EOK;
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
    memcpy(&g_ports[ioSpace->Access.Port.Base + offset], &value, length);
    return OS_EOK;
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
    UINT64                 entries[2] = { TEST_FADT, TEST_MCFG };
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

    __Header(&xsdt->Header, ACPI_SIG_XSDT, sizeof(ACPI_TABLE_HEADER) + sizeof(entries), 1);
    memcpy(&xsdt->TableOffsetEntry[0], entries, sizeof(entries));
    __Checksum(&xsdt->Header);

    // A hardware-reduced FADT, as on every AArch64 machine.
    __Header(&fadt->Header, ACPI_SIG_FADT, sizeof(ACPI_TABLE_FADT), 6);
    fadt->MinorRevision = 3;
    fadt->Flags = ACPI_FADT_HW_REDUCED;
    fadt->ArmBootFlags = ACPI_FADT_PSCI_COMPLIANT;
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
        } else if (!strcmp(argv[i], "query-fails")) {
            g_failQuery = 1;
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
        }
    }
    __Print("ecam %u %u %u\n", g_ecamReads, g_ecamWrites, g_ecamRegistrations);
    __Print("dma queries %u\n", g_dmaQueries);
    __Print("done\n");
    return 0;
}
