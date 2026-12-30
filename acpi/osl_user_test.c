// Runs the userspace OS layer of ACPICA (osvaliu*.c) and deviced's table
// manager step (services/deviced/firmware/acpi/tables.c) on the host, linked
// with the real ACPICA from librt/libacpi, against fake system calls.
//
// The fake kernel has a small physical memory: firmware RAM with synthetic
// ACPI tables (RSDP, XSDT, FADT, DSDT, FACS, APIC), a page of device
// registers, a page of uncached firmware RAM and kernel RAM that it refuses.
// FirmwareMemoryMap answers the memory kind of each, as the real kernel does.
// The calls the layer makes to deviced's AML thread and SCI are faked too.
//
// The first argument picks the scenario, as ACPICA's state can only be set
// up once per process:
//   osl      the entry points of the layer one by one
//   tables   the table manager step, and that no namespace is loaded
//   no-acpi  the step on a system without ACPI tables
//   refused  the step when the kernel refuses the memory of the RSDP
#include <acpi.h>
#include <accommon.h>
#include <acvaliu.h>
#include <ddk/firmware/firmware.h>
#include <ddk/io.h>
#include <os/syslog.h>
#include <firmware/acpi/tables.h>
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <threads.h>
#include <time.h>

// The SystemMemory handler is file-local, so the layer is included here.
#include "../../librt/libacpi/source/os_specific/service_layers/osvaliumem.c"

/******************************************************************************
 * The fake physical memory
 *****************************************************************************/

#define TEST_TABLES_BASE    0x7ffe0000ULL // firmware RAM, cached: the tables
#define TEST_TABLES_SIZE    0x4000
#define TEST_RSDP           (TEST_TABLES_BASE + 0x0)
#define TEST_XSDT           (TEST_TABLES_BASE + 0x100)
#define TEST_FADT           (TEST_TABLES_BASE + 0x200)
#define TEST_DSDT           (TEST_TABLES_BASE + 0x400)
#define TEST_FACS           (TEST_TABLES_BASE + 0x600)
#define TEST_APIC           (TEST_TABLES_BASE + 0x700)
#define TEST_REGISTERS_BASE 0x9070000ULL  // device registers
#define TEST_UNCACHED_BASE  0x81d30000ULL // firmware RAM, uncached
#define TEST_KERNEL_RAM     0x40000000ULL // refused

struct TestRegion {
    uint64_t Physical;
    size_t   Length;
    uint32_t Kind;
    uint8_t* Memory;
};

static _Alignas(4096) uint8_t g_tables[TEST_TABLES_SIZE];
static _Alignas(4096) uint8_t g_registers[0x1000];
static _Alignas(4096) uint8_t g_uncached[0x1000];

static struct TestRegion g_regions[] = {
    { TEST_TABLES_BASE, TEST_TABLES_SIZE, OSFIRMWAREMEMORY_CACHED, g_tables },
    { TEST_REGISTERS_BASE, sizeof(g_registers), OSFIRMWAREMEMORY_DEVICE, g_registers },
    { TEST_UNCACHED_BASE, sizeof(g_uncached), OSFIRMWAREMEMORY_UNCACHED, g_uncached },
};

static uint64_t     g_rsdpAddress = TEST_RSDP;
static int          g_acpiAvailable = 1;
static int          g_failQuery;
static unsigned int g_maps;
static unsigned int g_unmaps;
static unsigned int g_refusedMaps;
static int          g_liveMappings;

oserr_t
FirmwareQuery(OSFirmwareInfo_t* infoOut)
{
    if (g_failQuery) {
        return OS_EUNKNOWN;
    }
    memset(infoOut, 0, sizeof(*infoOut));
    if (g_acpiAvailable) {
        infoOut->Available = OSFIRMWARE_ACPI;
        infoOut->Primary = OSFIRMWARE_ACPI;
        infoOut->Acpi.RsdpAddress = g_rsdpAddress;
    }
    return OS_EOK;
}

// A request must lie inside one region. Kernel RAM is refused like the real
// kernel refuses it, and anything else as a range it can't map.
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
            g_maps++;
            g_liveMappings++;
            return OS_EOK;
        }
    }
    g_refusedMaps++;
    return request->Physical >= TEST_KERNEL_RAM && request->Physical < TEST_KERNEL_RAM + 0x10000000 ?
        OS_EPERMISSIONS : OS_ENOTSUPPORTED;
}

oserr_t
FirmwareMemoryUnmap(void* address, size_t length)
{
    for (size_t i = 0; i < sizeof(g_regions) / sizeof(g_regions[0]); i++) {
        struct TestRegion* region = &g_regions[i];
        if ((uint8_t*)address >= region->Memory && (uint8_t*)address + length <= region->Memory + region->Length) {
            g_unmaps++;
            g_liveMappings--;
            return OS_EOK;
        }
    }
    assert(0 && "unmap of an address FirmwareMemoryMap never returned");
    return OS_EINVALPARAMS;
}

/******************************************************************************
 * The fake I/O ports
 *****************************************************************************/

static uint8_t      g_ports[0x10000];
static unsigned int g_portRegistrations;
static unsigned int g_portAcquires;
static unsigned int g_portDestroys;
static oserr_t      g_registerResult = OS_EOK;
static oserr_t      g_acquireResult = OS_EOK;

oserr_t
DeviceIoCreatePort(DeviceIo_t* ioSpace, uint16_t port, size_t length)
{
    memset(ioSpace, 0, sizeof(*ioSpace));
    ioSpace->Type = DeviceIoPortBased;
    ioSpace->Access.Port.Base = port;
    ioSpace->Access.Port.Length = length;
    if (g_registerResult != OS_EOK) {
        return g_registerResult;
    }
    ioSpace->Id = 100 + g_portRegistrations++;
    return OS_EOK;
}

oserr_t
DeviceIoAcquire(DeviceIo_t* ioSpace)
{
    assert(ioSpace->Type == DeviceIoPortBased);
    g_portAcquires++;
    return g_acquireResult;
}

oserr_t
DeviceIoDestroy(DeviceIo_t* ioSpace)
{
    assert(ioSpace->Type == DeviceIoPortBased);
    g_portDestroys++;
    return OS_EOK;
}

size_t
DeviceIoRead(DeviceIo_t* ioSpace, size_t offset, size_t length)
{
    size_t value = 0;

    assert(offset + length <= ioSpace->Access.Port.Length);
    memcpy(&value, &g_ports[ioSpace->Access.Port.Base + offset], length);
    return value;
}

oserr_t
DeviceIoWrite(DeviceIo_t* ioSpace, size_t offset, size_t value, size_t length)
{
    assert(offset + length <= ioSpace->Access.Port.Length);
    memcpy(&g_ports[ioSpace->Access.Port.Base + offset], &value, length);
    return OS_EOK;
}

/******************************************************************************
 * The fake log
 *****************************************************************************/

static unsigned int g_logCount[4];
static char         g_lastLine[4][512];
static char         g_tableLines[16][512];
static unsigned int g_tableLineCount;
static char         g_summaryLine[512];

void
OSSysLogWrite(enum OSSysLogLevel level, const char* format, ...)
{
    char    line[512];
    va_list arguments;

    va_start(arguments, format);
    vsnprintf(line, sizeof(line), format, arguments);
    va_end(arguments);
    assert((unsigned int)level < 4);
    g_logCount[level]++;
    strcpy(g_lastLine[level], line);
    if (getenv("OSL_TEST_VERBOSE") != NULL) {
        printf("log %u: %s\n", level, line);
    }
    if (level == OSSYSLOGLEVEL_DEBUG && strncmp(line, "ACPI: ", 6) == 0 && strstr(line, " 0x000000007FFE0") &&
        g_tableLineCount < 16) {
        strcpy(g_tableLines[g_tableLineCount++], line);
    }
    if (level == OSSYSLOGLEVEL_DEBUG && strncmp(line, "acpi: ", 6) == 0 && strstr(line, " tables from RSDP ")) {
        strcpy(g_summaryLine, line);
    }
}

/******************************************************************************
 * The fake AML thread and SCI of deviced (acvaliu.h)
 *****************************************************************************/

// Each fake counts its calls and keeps the arguments of the last one.
// AcpiSciPortAccess answers AE_NOT_FOUND, so the layer accesses the port
// itself, unless g_sciPort names the port.
static unsigned int    g_sciPortCalls;
static ACPI_IO_ADDRESS g_sciPort;
static unsigned int    g_pciCalls;
static int             g_pciWrite;
static UINT64          g_pciWritten;
static ACPI_STATUS     g_pciResult;
static unsigned int    g_workCalls;
static unsigned int    g_waitCalls;
static unsigned int    g_sciWaitCalls;
static unsigned int    g_sciHandlerCalls;
static UINT32          g_sciHandlerLine;

ACPI_STATUS
AcpiSciPortAccess(ACPI_IO_ADDRESS address, UINT32 width, UINT32* value, int write)
{
    g_sciPortCalls++;
    if (g_sciPort == 0 || address != g_sciPort) {
        return AE_NOT_FOUND;
    }
    assert(width == 16);
    if (!write) {
        *value = 0x0120;
    }
    return AE_OK;
}

ACPI_STATUS
AcpiPciConfig(ACPI_PCI_ID* id, UINT32 reg, UINT64* value, UINT32 width, int write)
{
    assert(id->Device == 3 && reg == 4 && width == 32);
    g_pciCalls++;
    g_pciWrite = write;
    if (g_pciResult != AE_OK) {
        return g_pciResult;
    }
    if (write) {
        g_pciWritten = *value;
    } else {
        *value = 0x00100007;
    }
    return AE_OK;
}

ACPI_STATUS
AcpiAmlQueueWork(ACPI_EXECUTE_TYPE type, ACPI_OSD_EXEC_CALLBACK function, void* context)
{
    assert(type == OSL_NOTIFY_HANDLER && function != NULL && context == &g_workCalls);
    g_workCalls++;
    return AE_OK;
}

void
AcpiAmlWaitWork(void)
{
    // ACPICA's SCI handler may queue work, so it must be idle first.
    assert(g_sciWaitCalls == g_waitCalls + 1);
    g_waitCalls++;
}

void
AcpiSciWaitIdle(void)
{
    g_sciWaitCalls++;
}

ACPI_STATUS
AcpiSciInstallHandler(UINT32 interruptNumber, ACPI_OSD_HANDLER routine, void* context)
{
    (void)routine;
    (void)context;
    g_sciHandlerCalls++;
    g_sciHandlerLine = interruptNumber;
    return AE_OK;
}

ACPI_STATUS
AcpiSciRemoveHandler(UINT32 interruptNumber, ACPI_OSD_HANDLER routine)
{
    (void)routine;
    g_sciHandlerCalls++;
    g_sciHandlerLine = interruptNumber;
    return AE_OK;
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

// The DSDT holds one AML object, Name (TST0, One). If anything loads the
// namespace, \TST0 exists.
static const uint8_t g_dsdtAml[] = { 0x08, 'T', 'S', 'T', '0', 0x01 };

static void
__BuildTables(void)
{
    ACPI_TABLE_RSDP*   rsdp = (void*)&g_tables[TEST_RSDP - TEST_TABLES_BASE];
    ACPI_TABLE_XSDT*   xsdt = (void*)&g_tables[TEST_XSDT - TEST_TABLES_BASE];
    ACPI_TABLE_FADT*   fadt = (void*)&g_tables[TEST_FADT - TEST_TABLES_BASE];
    ACPI_TABLE_HEADER* dsdt = (void*)&g_tables[TEST_DSDT - TEST_TABLES_BASE];
    ACPI_TABLE_FACS*   facs = (void*)&g_tables[TEST_FACS - TEST_TABLES_BASE];
    ACPI_TABLE_HEADER* apic = (void*)&g_tables[TEST_APIC - TEST_TABLES_BASE];
    UINT64             entries[2] = { TEST_FADT, TEST_APIC };
    uint8_t            sum = 0;

    memset(g_tables, 0, sizeof(g_tables));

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

    __Header(&fadt->Header, ACPI_SIG_FADT, sizeof(ACPI_TABLE_FADT), 6);
    fadt->MinorRevision = 3;
    fadt->Flags = ACPI_FADT_HW_REDUCED;
    fadt->XDsdt = TEST_DSDT;
    fadt->XFacs = TEST_FACS;
    __Checksum(&fadt->Header);

    __Header(dsdt, ACPI_SIG_DSDT, sizeof(ACPI_TABLE_HEADER) + sizeof(g_dsdtAml), 2);
    memcpy(dsdt + 1, g_dsdtAml, sizeof(g_dsdtAml));
    __Checksum(dsdt);

    memcpy(facs->Signature, ACPI_SIG_FACS, 4);
    facs->Length = sizeof(ACPI_TABLE_FACS);
    facs->Version = 2;

    __Header(apic, ACPI_SIG_MADT, sizeof(ACPI_TABLE_MADT), 5);
    __Checksum(apic);
}

/******************************************************************************
 * Scenario: the entry points of the layer
 *****************************************************************************/

// Memory: the kernel's answer reaches ACPICA unchanged, and a refusal is
// logged and gives NULL.
static void
__TestMapping(void)
{
    unsigned int warnings = g_logCount[OSSYSLOGLEVEL_WARNING];
    void*        view;

    view = AcpiOsMapMemory(TEST_TABLES_BASE + 0x18, 36);
    assert(view == &g_tables[0x18] && g_liveMappings == 1);
    AcpiOsUnmapMemory(view, 36);
    assert(g_liveMappings == 0 && g_unmaps == 1);

    assert(AcpiOsMapMemory(TEST_KERNEL_RAM, 4) == NULL);
    assert(AcpiOsMapMemory(TEST_TABLES_BASE + TEST_TABLES_SIZE - 4, 8) == NULL);
    assert(g_logCount[OSSYSLOGLEVEL_WARNING] == warnings + 2);
    assert(strstr(g_lastLine[OSSYSLOGLEVEL_WARNING], "ACPI memory: mapping 0x7ffe3ffc (0x8 bytes) failed"));
}

// AcpiOsReadMemory and AcpiOsWriteMemory: the widths and the alignment rule of
// the kernel's layer, one mapping per access, and nothing touched on refusal.
static void
__TestRegisters(void)
{
    static const UINT32 widths[] = { 8, 16, 32, 64 };
    UINT64              value;
    unsigned int        maps;
    unsigned int        warnings;
    unsigned int        errors;

    for (size_t i = 0; i < sizeof(widths) / sizeof(widths[0]); i++) {
        UINT32 bytes = widths[i] / 8;
        UINT64 mask = widths[i] == 64 ? UINT64_MAX : ((1ULL << widths[i]) - 1);

        memset(g_registers, 0xA5, sizeof(g_registers));
        maps = g_maps;
        assert(AcpiOsWriteMemory(TEST_REGISTERS_BASE + 0x40, 0x0123456789ABCDEFULL, widths[i]) == AE_OK);
        assert(g_registers[0x40 + bytes] == 0xA5 && g_registers[0x3f] == 0xA5);
        value = 0;
        assert(AcpiOsReadMemory(TEST_REGISTERS_BASE + 0x40, &value, widths[i]) == AE_OK);
        assert(value == (0x0123456789ABCDEFULL & mask));
        assert(g_maps == maps + 2 && g_liveMappings == 0);
    }

    // Unaligned accesses and other widths are refused before anything is mapped.
    maps = g_maps;
    warnings = g_logCount[OSSYSLOGLEVEL_WARNING];
    errors = g_logCount[OSSYSLOGLEVEL_ERROR];
    value = UINT64_MAX;
    assert(AcpiOsReadMemory(TEST_REGISTERS_BASE + 1, &value, 16) == AE_BAD_ADDRESS && value == 0);
    assert(AcpiOsWriteMemory(TEST_REGISTERS_BASE + 4, 0, 64) == AE_BAD_ADDRESS);
    assert(g_logCount[OSSYSLOGLEVEL_WARNING] == warnings + 2);
    assert(AcpiOsReadMemory(TEST_REGISTERS_BASE, &value, 24) == AE_BAD_PARAMETER);
    assert(AcpiOsWriteMemory(TEST_REGISTERS_BASE, 0, 128) == AE_BAD_PARAMETER);
    assert(g_logCount[OSSYSLOGLEVEL_ERROR] == errors + 2);
    assert(g_maps == maps);

    // A register the kernel refuses reads as zero and is logged.
    value = UINT64_MAX;
    assert(AcpiOsReadMemory(TEST_KERNEL_RAM, &value, 32) == AE_NO_MEMORY && value == 0);
    assert(AcpiOsWriteMemory(TEST_KERNEL_RAM, 0, 32) == AE_NO_MEMORY);
    assert(g_logCount[OSSYSLOGLEVEL_ERROR] == errors + 4);
}

// The SystemMemory handler: unaligned accesses to Device memory are refused
// without touching it. Aligned accesses, and unaligned ones to Normal memory,
// go to ACPICA's default handler.
static void
__TestSystemMemoryHandler(void)
{
    ACPI_MEM_SPACE_CONTEXT registers = { .Length = 0x100, .Address = TEST_REGISTERS_BASE };
    ACPI_MEM_SPACE_CONTEXT uncached = { .Length = 0x100, .Address = TEST_UNCACHED_BASE };
    unsigned int           warnings;
    UINT64                 value;

    memset(g_registers, 0, sizeof(g_registers));
    g_registers[0x10] = 0x11;
    g_registers[0x11] = 0x22;
    g_registers[0x12] = 0x33;

    // Aligned access to registers.
    value = 0;
    assert(__SystemMemoryHandler(ACPI_READ, TEST_REGISTERS_BASE + 0x10, 16, &value, NULL, &registers) == AE_OK);
    assert(value == 0x2211);

    // Unaligned access to registers: refused with one warning, nothing read.
    warnings = g_logCount[OSSYSLOGLEVEL_WARNING];
    value = 7;
    assert(__SystemMemoryHandler(ACPI_READ, TEST_REGISTERS_BASE + 0x11, 16, &value, NULL, &registers) ==
           AE_AML_ALIGNMENT);
    assert(value == 7 && g_logCount[OSSYSLOGLEVEL_WARNING] == warnings + 1);
    assert(strstr(g_lastLine[OSSYSLOGLEVEL_WARNING], "refused unaligned 16-bit access at 0x9070011"));
    assert(__SystemMemoryHandler(ACPI_WRITE, TEST_REGISTERS_BASE + 0x12, 32, &value, NULL, &registers) ==
           AE_AML_ALIGNMENT);
    assert(g_registers[0x12] == 0x33);

    // Unaligned access to Normal memory is passed on.
    g_uncached[0x21] = 0x44;
    g_uncached[0x22] = 0x55;
    value = 0;
    assert(__SystemMemoryHandler(ACPI_READ, TEST_UNCACHED_BASE + 0x21, 16, &value, NULL, &uncached) == AE_OK);
    assert(value == 0x5544);

    // When the kernel refuses the probe, the default handler decides, and it
    // fails to map the memory as well.
    ACPI_MEM_SPACE_CONTEXT refused = { .Length = 0x100, .Address = TEST_KERNEL_RAM };
    assert(__SystemMemoryHandler(ACPI_READ, TEST_KERNEL_RAM + 1, 16, &value, NULL, &refused) == AE_NO_MEMORY);
}

// I/O ports: a range is registered and acquired the first time it is used
// and reused after that. Partial overlaps, bad widths and refusals fail.
static void
__TestPorts(void)
{
    UINT32       value;
    unsigned int warnings;

    g_ports[0x80] = 0x5A;
    assert(AcpiOsReadPort(0x80, &value, 8) == AE_OK && value == 0x5A);
    assert(g_portRegistrations == 1 && g_portAcquires == 1);
    assert(AcpiOsReadPort(0x80, &value, 8) == AE_OK && g_portRegistrations == 1);

    assert(AcpiOsWritePort(0xB000, 0x12345678, 32) == AE_OK);
    assert(g_ports[0xB000] == 0x78 && g_ports[0xB003] == 0x12 && g_portRegistrations == 2);
    assert(AcpiOsReadPort(0xB002, &value, 16) == AE_OK && value == 0x1234 && g_portRegistrations == 2);

    // A 16-bit access over 0x80 and 0x81 only partly overlaps the window.
    warnings = g_logCount[OSSYSLOGLEVEL_WARNING];
    value = 1;
    assert(AcpiOsReadPort(0x80, &value, 16) == AE_AML_ILLEGAL_ADDRESS && value == 0);
    assert(AcpiOsWritePort(0x7F, 0, 16) == AE_AML_ILLEGAL_ADDRESS);
    assert(g_logCount[OSSYSLOGLEVEL_WARNING] == warnings + 2 && g_portRegistrations == 2);

    // Widths, and the end of the port space.
    assert(AcpiOsReadPort(0x90, &value, 24) == AE_BAD_PARAMETER);
    assert(AcpiOsReadPort(0xFFFF, &value, 16) == AE_BAD_ADDRESS);
    assert(AcpiOsReadPort(0xFFFF, &value, 8) == AE_OK);
    assert(g_portRegistrations == 3);

    // The kernel refuses the range, or the acquire. A refused acquire gives
    // the registration back.
    g_registerResult = OS_EBUSY;
    assert(AcpiOsReadPort(0x60, &value, 8) == AE_ACCESS);
    g_registerResult = OS_EOK;
    g_acquireResult = OS_EPERMISSIONS;
    assert(AcpiOsReadPort(0x64, &value, 8) == AE_ACCESS && g_portDestroys == 1);
    g_acquireResult = OS_EOK;
    assert(AcpiOsReadPort(0x64, &value, 8) == AE_OK);
}

// AcpiOsVprintf: pieces are joined into lines, ACPICA's error lines are
// warnings and everything else is debug output, and long text is cut.
static void
__TestOutput(void)
{
    unsigned int warnings = g_logCount[OSSYSLOGLEVEL_WARNING];
    unsigned int debugs = g_logCount[OSSYSLOGLEVEL_DEBUG];
    char         longText[700];

    AcpiOsPrintf("ACPI Error: ");
    AcpiOsPrintf("method %s failed\n", "\\_SB.TST0");
    assert(g_logCount[OSSYSLOGLEVEL_WARNING] == warnings + 1);
    assert(!strcmp(g_lastLine[OSSYSLOGLEVEL_WARNING], "ACPI Error: method \\_SB.TST0 failed"));
    AcpiOsPrintf("Firmware Error (ACPI): bad table\nACPI Exception: AE_NOT_FOUND\n");
    assert(g_logCount[OSSYSLOGLEVEL_WARNING] == warnings + 3);
    AcpiOsPrintf("ACPI: plain output\n\n");
    assert(g_logCount[OSSYSLOGLEVEL_DEBUG] == debugs + 1);
    assert(!strcmp(g_lastLine[OSSYSLOGLEVEL_DEBUG], "ACPI: plain output"));

    // Text longer than the buffer is cut and marked, and ends its line.
    memset(longText, 'x', sizeof(longText) - 1);
    longText[sizeof(longText) - 1] = '\0';
    AcpiOsPrintf("%s\n", longText);
    assert(g_logCount[OSSYSLOGLEVEL_DEBUG] == debugs + 2);
    assert(strlen(g_lastLine[OSSYSLOGLEVEL_DEBUG]) == 511);
    assert(!strcmp(&g_lastLine[OSSYSLOGLEVEL_DEBUG][508], "..."));
}

static int
__SignalLater(void* argument)
{
    struct timespec delay = { .tv_nsec = 20 * 1000000L };

    thrd_sleep(&delay, NULL);
    assert(AcpiOsSignalSemaphore(argument, 1) == AE_OK);
    return 0;
}

// A waiter for the two-waiter case. It stores the result of its wait.
struct TestWaiter {
    ACPI_SEMAPHORE Semaphore;
    ACPI_STATUS    Result;
};

static int
__Wait(void* argument)
{
    struct TestWaiter* waiter = argument;

    waiter->Result = AcpiOsWaitSemaphore(waiter->Semaphore, 1, 300);
    return 0;
}

static UINT64
__ElapsedMs(UINT64 start)
{
    return (AcpiOsGetTimer() - start) / 10000;
}

// Semaphores: units, the time limit, waiting for another thread, and the
// checks of the arguments. Locks are semaphores with one unit.
static void
__TestSemaphores(void)
{
    ACPI_SEMAPHORE semaphore;
    ACPI_SPINLOCK  lock;
    thrd_t         thread;
    UINT64         start;
    unsigned int   errors = g_logCount[OSSYSLOGLEVEL_ERROR];

    assert(AcpiOsCreateSemaphore(2, 0, &semaphore) == AE_OK);
    start = AcpiOsGetTimer();
    assert(AcpiOsWaitSemaphore(semaphore, 1, 0) == AE_TIME);
    assert(__ElapsedMs(start) < 20);

    // A time limit of 50 ms waits at least that long and then gives up.
    start = AcpiOsGetTimer();
    assert(AcpiOsWaitSemaphore(semaphore, 1, 50) == AE_TIME);
    assert(__ElapsedMs(start) >= 45 && __ElapsedMs(start) < 2000);

    // A unit signalled by another thread ends the wait.
    assert(thrd_create(&thread, __SignalLater, semaphore) == thrd_success);
    start = AcpiOsGetTimer();
    assert(AcpiOsWaitSemaphore(semaphore, 1, 1000) == AE_OK);
    assert(__ElapsedMs(start) < 900);
    assert(thrd_join(thread, NULL) == thrd_success);
    assert(thrd_create(&thread, __SignalLater, semaphore) == thrd_success);
    assert(AcpiOsWaitSemaphore(semaphore, 1, ACPI_WAIT_FOREVER) == AE_OK);
    assert(thrd_join(thread, NULL) == thrd_success);

    // One unit for two waiters: exactly one of them gets it.
    {
        struct TestWaiter waiters[2] = { { semaphore, AE_ERROR }, { semaphore, AE_ERROR } };
        thrd_t            threads[2];
        struct timespec   delay = { .tv_nsec = 50 * 1000000L };

        assert(thrd_create(&threads[0], __Wait, &waiters[0]) == thrd_success);
        assert(thrd_create(&threads[1], __Wait, &waiters[1]) == thrd_success);
        thrd_sleep(&delay, NULL);
        assert(AcpiOsSignalSemaphore(semaphore, 1) == AE_OK);
        assert(thrd_join(threads[0], NULL) == thrd_success && thrd_join(threads[1], NULL) == thrd_success);
        assert((waiters[0].Result == AE_OK && waiters[1].Result == AE_TIME) ||
               (waiters[0].Result == AE_TIME && waiters[1].Result == AE_OK));
    }

    // Two units, then one too many.
    assert(AcpiOsSignalSemaphore(semaphore, 2) == AE_OK);
    assert(AcpiOsSignalSemaphore(semaphore, 1) == AE_LIMIT);
    assert(g_logCount[OSSYSLOGLEVEL_ERROR] == errors + 1);
    assert(AcpiOsWaitSemaphore(semaphore, 2, 0) == AE_OK);
    assert(AcpiOsWaitSemaphore(semaphore, 3, 0) == AE_BAD_PARAMETER);
    assert(AcpiOsWaitSemaphore(NULL, 1, 0) == AE_BAD_PARAMETER);
    assert(AcpiOsCreateSemaphore(1, 2, &semaphore) == AE_BAD_PARAMETER);
    assert(AcpiOsDeleteSemaphore(semaphore) == AE_OK);

    assert(AcpiOsCreateLock(&lock) == AE_OK);
    (void)AcpiOsAcquireLock(lock);
    assert(AcpiOsWaitSemaphore(lock, 1, 0) == AE_TIME);
    AcpiOsReleaseLock(lock, 0);
    assert(AcpiOsWaitSemaphore(lock, 1, 0) == AE_OK);
    AcpiOsReleaseLock(lock, 0);
    AcpiOsDeleteLock(lock);
}

// Time: the timer counts in 100 ns units, a stall waits, a sleep sleeps.
static void
__TestTime(void)
{
    UINT64 start = AcpiOsGetTimer();

    AcpiOsStall(2000);
    assert(AcpiOsGetTimer() - start >= 20000);
    start = AcpiOsGetTimer();
    AcpiOsSleep(5);
    assert(AcpiOsGetTimer() - start >= 40000);
}

static void
__QueuedWork(void* context)
{
    (void)context;
}

// PCI configuration space, deferred work, the SCI and the ports of its event
// blocks go to deviced. AcpiOsEnterSleep fails with an error line, and the
// RSDP comes from FirmwareQuery.
static void
__TestDevicedCallsAndRoot(void)
{
    ACPI_PCI_ID  pci = { 0, 0, 3, 0 };
    UINT64       value = 5;
    UINT32       port = 0;
    unsigned int errors = g_logCount[OSSYSLOGLEVEL_ERROR];
    unsigned int registrations = g_portRegistrations;
    unsigned int warnings;

    assert(AcpiOsReadPciConfiguration(&pci, 4, &value, 32) == AE_OK && value == 0x00100007);
    assert(g_pciCalls == 1 && g_pciWrite == 0);
    assert(AcpiOsWritePciConfiguration(&pci, 4, 0x0406, 32) == AE_OK);
    assert(g_pciCalls == 2 && g_pciWrite == 1 && g_pciWritten == 0x0406);
    // A refused read gives zero, not what the caller's variable held.
    g_pciResult = AE_ACCESS;
    value = 5;
    assert(AcpiOsReadPciConfiguration(&pci, 4, &value, 32) == AE_ACCESS && value == 0);
    g_pciResult = AE_OK;

    assert(AcpiOsExecute(OSL_NOTIFY_HANDLER, __QueuedWork, &g_workCalls) == AE_OK && g_workCalls == 1);
    AcpiOsWaitEventsComplete();
    assert(g_sciWaitCalls == 1 && g_waitCalls == 1);

    assert(AcpiOsInstallInterruptHandler(9, NULL, NULL) == AE_OK);
    assert(g_sciHandlerCalls == 1 && g_sciHandlerLine == 9);
    assert(AcpiOsRemoveInterruptHandler(9, NULL) == AE_OK);
    assert(g_sciHandlerCalls == 2 && g_sciHandlerLine == 9);

    // A port of the SCI's event blocks is never registered by the layer.
    g_sciPort = 0x604;
    assert(AcpiOsReadPort(0x604, &port, 16) == AE_OK && port == 0x0120);
    assert(AcpiOsWritePort(0x604, 0x0120, 16) == AE_OK);
    assert(g_portRegistrations == registrations);
    g_sciPort = 0;

    assert(AcpiOsEnterSleep(5, 0, 0) == AE_NOT_IMPLEMENTED);
    assert(g_logCount[OSSYSLOGLEVEL_ERROR] == errors + 1);
    assert(strstr(g_lastLine[OSSYSLOGLEVEL_ERROR], "the kernel enters sleep states itself"));

    assert(AcpiOsGetRootPointer() == TEST_RSDP);
    g_acpiAvailable = 0;
    warnings = g_logCount[OSSYSLOGLEVEL_WARNING];
    assert(AcpiOsGetRootPointer() == 0 && g_logCount[OSSYSLOGLEVEL_WARNING] == warnings + 1);
    g_acpiAvailable = 1;
    g_failQuery = 1;
    assert(AcpiOsGetRootPointer() == 0 && g_logCount[OSSYSLOGLEVEL_ERROR] == errors + 2);
    g_failQuery = 0;
}

static void
__ScenarioOsl(void)
{
    assert(AcpiOsInitialize() == AE_OK);
    __TestMapping();
    __TestRegisters();
    __TestSystemMemoryHandler();
    __TestPorts();
    __TestOutput();
    __TestSemaphores();
    __TestTime();
    __TestDevicedCallsAndRoot();
    puts("ACPI userspace OS layer: memory kinds, registers, unaligned Device access refused, ports, "
         "output prefixes, semaphore time limits and the calls deviced serves: PASS");
}

/******************************************************************************
 * Scenarios: deviced's table manager step
 *****************************************************************************/

// The step lists every table and loads no namespace: \TST0 from the DSDT
// does not exist afterwards, and no DSDT was loaded.
static void
__ScenarioTables(void)
{
    struct DmStartupResult result;
    ACPI_HANDLE            handle;
    unsigned int           maps;

    __BuildTables();
    AcpiTablesStart(&result);
    assert(result.Outcome == DmStartupComplete && result.Status == OS_EOK);

    // ACPICA logs one line per table, with its physical address. The step
    // then reads every table whole and logs the summary.
    assert(g_tableLineCount == 6);
    assert(!strcmp(g_tableLines[0], "ACPI: RSDP 0x000000007FFE0000 000024 (v02 VALIOS)"));
    assert(!strcmp(g_tableLines[3], "ACPI: DSDT 0x000000007FFE0400 00002A (v02 VALIOS TESTTBLS 00000001 VALI 00000001)"));
    assert(!strcmp(g_summaryLine, "acpi: 4 tables from RSDP 0x7ffe0000, 0 unreadable"));
    assert(g_liveMappings == 0);

    // No namespace was loaded.
    assert(AcpiGbl_DSDT == NULL);
    assert(AcpiGetHandle(NULL, "\\TST0", &handle) == AE_NOT_FOUND);
    assert(g_refusedMaps == 0);

    // A later attempt does not start the table manager again.
    maps = g_maps;
    AcpiTablesStart(&result);
    assert(result.Outcome == DmStartupComplete && g_maps == maps && g_tableLineCount == 6);
    puts("deviced ACPI tables: table list logged, no namespace loaded: PASS");
}

static void
__ScenarioNoAcpi(void)
{
    struct DmStartupResult result;

    g_acpiAvailable = 0;
    AcpiTablesStart(&result);
    assert(result.Outcome == DmStartupComplete && g_maps == 0);
    assert(!strcmp(g_lastLine[OSSYSLOGLEVEL_DEBUG], "acpi: no ACPI tables"));
    puts("deviced ACPI tables: a system without ACPI completes without work: PASS");
}

// The kernel refuses the memory of the RSDP. The step fails with an error
// line, and a later attempt reports the same failure without trying again.
static void
__ScenarioRefused(void)
{
    struct DmStartupResult result;
    unsigned int           refused;

    g_rsdpAddress = TEST_KERNEL_RAM + 0x10;
    AcpiTablesStart(&result);
    assert(result.Outcome == DmStartupFailed && result.Status == OS_ENOTSUPPORTED);
    assert(strstr(g_lastLine[OSSYSLOGLEVEL_ERROR], "AcpiTablesStart: AcpiInitializeTables failed"));
    assert(g_tableLineCount == 0);
    refused = g_refusedMaps;
    AcpiTablesStart(&result);
    assert(result.Outcome == DmStartupFailed && g_refusedMaps == refused);
    puts("deviced ACPI tables: a refused RSDP fails once and stays failed: PASS");
}

int
main(int argc, char** argv)
{
    assert(argc == 2);
    if (!strcmp(argv[1], "osl")) {
        __ScenarioOsl();
    } else if (!strcmp(argv[1], "tables")) {
        __ScenarioTables();
    } else if (!strcmp(argv[1], "no-acpi")) {
        __ScenarioNoAcpi();
    } else if (!strcmp(argv[1], "refused")) {
        __ScenarioRefused();
    } else {
        assert(0 && "unknown scenario");
    }
    return 0;
}
