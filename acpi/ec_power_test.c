// Host test harness for deviced's ACPI Embedded Controller (ec.c), Control
// Method Battery (PNP0C0A), and AC Adapter (ACPI0003) (power.c) linked with
// the real ACPICA core and userspace OS layer.
//
// Usage: ec-power-test <dsdt file> [options]
//   ecdt=<file>       serve this file from FirmwareTableLocate/Read as ECDT
//   mmio              expose the EC state machine on MMIO (0xFED10000 data,
//                     0xFED10004 control) instead of ports 0x62 / 0x66
//   ec-init=XX:VV     initialize EC RAM offset XX (hex) to VV (hex)
//   ec-stuck          leave EC IBF permanently set (triggers AE_TIME)
//   ec-float          EC status port reads 0xFF (no EC hardware)
//   ec-query=XX       queue query code XX (hex) and assert SCI_EVT
//   fire-gpe=<n>      set GPE <n> status, fire SCI, settle SCI + AML work
//   set-ec=XX:VV      update EC RAM offset XX (hex) to VV (hex) at runtime
//   poweroff          call AcpiNamespacePowerOffPrepare()
//   wait-events       call AcpiOsWaitEventsComplete()
//   print-ec=XX       print EC RAM byte at XX (hex)
//   read=<path>       evaluate integer at <path> and print it
//   global-lock-check print number of global lock acquisitions observed

#include <firmware/acpi/acpica.h>
#include <firmware/acpi/namespace.h>
#include <firmware/acpi/power.h>
#include <firmware/acpi/tables.h>
#include <bus/pci/config.h>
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

#define TEST_TABLES_BASE    0x7f000000ULL
#define TEST_TABLES_SIZE    0x800000U
#define TEST_RSDP           (TEST_TABLES_BASE + 0x0)
#define TEST_XSDT           (TEST_TABLES_BASE + 0x100)
#define TEST_FADT           (TEST_TABLES_BASE + 0x200)
#define TEST_FACS           (TEST_TABLES_BASE + 0x400)
#define TEST_DSDT           (TEST_TABLES_BASE + 0x1000)

#define TEST_EC_MMIO_BASE   0xfed10000ULL
#define TEST_EC_MMIO_SIZE   0x1000U
#define TEST_EC_MMIO_DATA   (TEST_EC_MMIO_BASE + 0x0)
#define TEST_EC_MMIO_CMD    (TEST_EC_MMIO_BASE + 0x4)

#define TEST_EC_PORT_DATA   0x62U
#define TEST_EC_PORT_CMD    0x66U

#define TEST_PM1A_EVENT     0x600U
#define TEST_PM1A_ENABLE    0x602U
#define TEST_PM1A_CONTROL   0x604U
#define TEST_PM_TIMER       0x608U
#define TEST_GPE0           0x620U
#define TEST_GPE0_LENGTH    8U
#define TEST_GPE0_ENABLE    (TEST_GPE0 + TEST_GPE0_LENGTH / 2)

#define EC_OBF              0x01U
#define EC_IBF              0x02U
#define EC_SCI_EVT          0x20U

enum __EcModelState {
    __EcModelIdle = 0,
    __EcModelReadAddr,
    __EcModelWriteAddr,
    __EcModelWriteData
};

static _Alignas(4096) uint8_t g_tables[TEST_TABLES_SIZE];
static _Alignas(4096) uint8_t g_ecMmio[TEST_EC_MMIO_SIZE];
static uint8_t*               g_ecdtData;
static size_t                 g_ecdtLength;

static uint8_t                g_ports[0x10000];
static uuid_t                 g_nextIoId = 1;

static pthread_mutex_t        g_ecLock = PTHREAD_MUTEX_INITIALIZER;
static uint8_t                g_ecRam[256];
static uint8_t                g_ecOutByte;
static uint8_t                g_ecStatus;
static uint8_t                g_ecPendingAddr;
static enum __EcModelState    g_ecState = __EcModelIdle;
static uint8_t                g_ecQueries[16];
static unsigned int           g_ecQueryHead;
static unsigned int           g_ecQueryTail;
static int                    g_ecMmioMode;
static int                    g_ecStuck;
static int                    g_ecFloat;
static unsigned int           g_ecReadCmds;
static unsigned int           g_ecWriteCmds;
static unsigned int           g_ecQueryCmds;
static unsigned int           g_globalLockCalls;

static void
__Print(const char* format, ...)
{
    va_list args;

    va_start(args, format);
    vprintf(format, args);
    va_end(args);
    fflush(stdout);
}

static void
__EcPushQuery(uint8_t code)
{
    pthread_mutex_lock(&g_ecLock);
    g_ecQueries[g_ecQueryTail % 16] = code;
    g_ecQueryTail++;
    g_ecStatus |= EC_SCI_EVT;
    pthread_mutex_unlock(&g_ecLock);
}

static uint8_t
__EcReadStatus(void)
{
    uint8_t value;

    pthread_mutex_lock(&g_ecLock);
    if (g_ecFloat) {
        value = 0xFFU;
    } else if (g_ecStuck) {
        value = EC_IBF;
    } else {
        if (g_ecQueryHead != g_ecQueryTail) {
            g_ecStatus |= EC_SCI_EVT;
        }
        value = g_ecStatus;
    }
    pthread_mutex_unlock(&g_ecLock);
    return value;
}

static uint8_t
__EcReadData(void)
{
    uint8_t value;

    pthread_mutex_lock(&g_ecLock);
    value = g_ecOutByte;
    g_ecStatus &= (uint8_t)~EC_OBF;
    pthread_mutex_unlock(&g_ecLock);
    return value;
}

static void
__EcWriteCmd(uint8_t cmd)
{
    pthread_mutex_lock(&g_ecLock);
    if (cmd == 0x80U) {
        g_ecReadCmds++;
        g_ecState = __EcModelReadAddr;
    } else if (cmd == 0x81U) {
        g_ecWriteCmds++;
        g_ecState = __EcModelWriteAddr;
    } else if (cmd == 0x84U) {
        g_ecQueryCmds++;
        if (g_ecQueryHead != g_ecQueryTail) {
            g_ecOutByte = g_ecQueries[g_ecQueryHead % 16];
            g_ecQueryHead++;
            if (g_ecQueryHead == g_ecQueryTail) {
                g_ecStatus &= (uint8_t)~EC_SCI_EVT;
            }
        } else {
            g_ecOutByte = 0;
            g_ecStatus &= (uint8_t)~EC_SCI_EVT;
        }
        g_ecStatus |= EC_OBF;
        g_ecState = __EcModelIdle;
    }
    pthread_mutex_unlock(&g_ecLock);
}

static void
__EcWriteData(uint8_t data)
{
    pthread_mutex_lock(&g_ecLock);
    if (g_ecState == __EcModelReadAddr) {
        g_ecOutByte = g_ecRam[data];
        g_ecStatus |= EC_OBF;
        g_ecState = __EcModelIdle;
    } else if (g_ecState == __EcModelWriteAddr) {
        g_ecPendingAddr = data;
        g_ecState = __EcModelWriteData;
    } else if (g_ecState == __EcModelWriteData) {
        g_ecRam[g_ecPendingAddr] = data;
        g_ecState = __EcModelIdle;
    }
    pthread_mutex_unlock(&g_ecLock);
}

// Override AcpiOsReadMemory / WriteMemory only for our MMIO EC page via
// FirmwareMemoryMap intercept? No — AcpiOsReadMemory calls FirmwareMemoryMap
// directly and dereferences volatile UINT8*. So in MMIO mode, intercept
// AcpiOsReadMemory / AcpiOsWriteMemory using linker --wrap? Even simpler:
// wrap is not needed if we replace osvaliumem? No, better: define a thin
// wrapper in ec_power_test.py via -DAcpiOsReadMemory=__TestReadMemory for ec.c!
// That keeps osvaliumem.c 100% real for all ACPI table reads.
ACPI_STATUS
TestEcReadMemory(ACPI_PHYSICAL_ADDRESS address, UINT64* value, UINT32 width)
{
    if (g_ecMmioMode && width == 8) {
        if (address == TEST_EC_MMIO_CMD) {
            *value = __EcReadStatus();
            return AE_OK;
        }
        if (address == TEST_EC_MMIO_DATA) {
            *value = __EcReadData();
            return AE_OK;
        }
    }
    return AcpiOsReadMemory(address, value, width);
}

ACPI_STATUS
TestEcWriteMemory(ACPI_PHYSICAL_ADDRESS address, UINT64 value, UINT32 width)
{
    if (g_ecMmioMode && width == 8) {
        if (address == TEST_EC_MMIO_CMD) {
            __EcWriteCmd((UINT8)value);
            return AE_OK;
        }
        if (address == TEST_EC_MMIO_DATA) {
            __EcWriteData((UINT8)value);
            return AE_OK;
        }
    }
    return AcpiOsWriteMemory(address, value, width);
}

ACPI_STATUS
TestEcAcquireGlobalLock(UINT16 timeout, UINT32* handle)
{
    (void)timeout;
    *handle = 1;
    g_globalLockCalls++;
    return AE_OK;
}

ACPI_STATUS
TestEcReleaseGlobalLock(UINT32 handle)
{
    assert(handle == 1);
    return AE_OK;
}

const struct PciHostIdentification*
PciHostGetIdentification(_In_ const PciHost_t* host)
{
    return &host->Identification;
}

oserr_t
FirmwareQuery(OSFirmwareInfo_t* infoOut)
{
    memset(infoOut, 0, sizeof(*infoOut));
    infoOut->Available = OSFIRMWARE_ACPI;
    infoOut->Primary = OSFIRMWARE_ACPI;
    infoOut->Acpi.RsdpAddress = TEST_RSDP;
    return OS_EOK;
}

oserr_t
FirmwareMemoryMap(const OSFirmwareMemoryRequest_t* request, OSFirmwareMemoryMapping_t* mappingOut)
{
    if (request->Physical >= TEST_TABLES_BASE &&
        request->Physical - TEST_TABLES_BASE < TEST_TABLES_SIZE &&
        request->Length <= TEST_TABLES_SIZE - (request->Physical - TEST_TABLES_BASE)) {
        mappingOut->Address = g_tables + (request->Physical - TEST_TABLES_BASE);
        mappingOut->Length = request->Length;
        mappingOut->Kind = OSFIRMWAREMEMORY_CACHED;
        return OS_EOK;
    }
    if (request->Physical >= TEST_EC_MMIO_BASE &&
        request->Physical - TEST_EC_MMIO_BASE < TEST_EC_MMIO_SIZE &&
        request->Length <= TEST_EC_MMIO_SIZE - (request->Physical - TEST_EC_MMIO_BASE)) {
        mappingOut->Address = g_ecMmio + (request->Physical - TEST_EC_MMIO_BASE);
        mappingOut->Length = request->Length;
        mappingOut->Kind = OSFIRMWAREMEMORY_DEVICE;
        return OS_EOK;
    }
    return OS_ENOTSUPPORTED;
}

oserr_t
FirmwareMemoryUnmap(void* address, size_t length)
{
    (void)address;
    (void)length;
    return OS_EOK;
}

oserr_t
FirmwareTableLocate(const OSFirmwareTableKey_t* key, OSFirmwareTable_t* tableOut)
{
    if (key != NULL && key->Source == OSFIRMWARE_ACPI &&
        !memcmp(key->Signature, ACPI_SIG_ECDT, 4) && g_ecdtData != NULL) {
        memset(tableOut, 0, sizeof(*tableOut));
        tableOut->Length = (uint32_t)g_ecdtLength;
        return OS_EOK;
    }
    return OS_ENOENT;
}

oserr_t
FirmwareTableRead(const OSFirmwareTableKey_t* key, void* buffer, size_t size, size_t* lengthOut)
{
    if (key != NULL && key->Source == OSFIRMWARE_ACPI &&
        !memcmp(key->Signature, ACPI_SIG_ECDT, 4) && g_ecdtData != NULL) {
        *lengthOut = g_ecdtLength;
        if (size < g_ecdtLength) {
            return OS_EBUFFER;
        }
        memcpy(buffer, g_ecdtData, g_ecdtLength);
        return OS_EOK;
    }
    if (lengthOut != NULL) {
        *lengthOut = 0;
    }
    return OS_ENOENT;
}

oserr_t
FirmwareDmaQuery(const OSFirmwareDmaQuery_t* query, OSFirmwareDmaRoute_t* routeOut)
{
    (void)query;
    memset(routeOut, 0, sizeof(*routeOut));
    routeOut->Status = OS_ENOENT;
    return OS_EOK;
}

oserr_t
FirmwareSleepValuesSet(uint32_t sleepState, uint8_t sleepTypeA, uint8_t sleepTypeB)
{
    __Print("sleepvalues %u %u %u\n", sleepState, sleepTypeA, sleepTypeB);
    return OS_EOK;
}

void
AcpiPowerReportBattery(const struct AcpiBatterySnapshot* snapshot)
{
    __Print("battery %s presence=%u unit=%u tech=%u state=0x%x pct=%u design=%u full=%u "
            "volt=%u warn=%u low=%u cycles=%u rate=%u rem=%u pvolt=%u "
            "model=%s serial=%s type=%s oem=%s\n",
            snapshot->Path, (unsigned)snapshot->Presence, (unsigned)snapshot->Unit,
            (unsigned)snapshot->Technology, snapshot->State, snapshot->Percentage,
            snapshot->DesignCapacity, snapshot->LastFullCapacity, snapshot->DesignVoltageMv,
            snapshot->WarningCapacity, snapshot->LowCapacity, snapshot->CycleCount,
            snapshot->PresentRate, snapshot->RemainingCapacity, snapshot->PresentVoltageMv,
            snapshot->Model, snapshot->Serial, snapshot->BatteryType, snapshot->OemInfo);
}

void
AcpiPowerReportAcAdapter(const struct AcpiAcAdapterSnapshot* snapshot)
{
    __Print("ac %s state=%u\n", snapshot->Path, (unsigned)snapshot->State);
}

oserr_t
DeviceIoCreateMemory(DeviceIo_t* ioSpace, uintptr_t physicalBase, size_t length)
{
    memset(ioSpace, 0, sizeof(*ioSpace));
    ioSpace->Id = g_nextIoId++;
    ioSpace->Type = DeviceIoMemoryBased;
    ioSpace->Access.Memory.PhysicalBase = physicalBase;
    ioSpace->Access.Memory.Length = length;
    return OS_EOK;
}

oserr_t
DeviceIoCreatePort(DeviceIo_t* ioSpace, uint16_t port, size_t length)
{
    memset(ioSpace, 0, sizeof(*ioSpace));
    ioSpace->Id = g_nextIoId++;
    ioSpace->Type = DeviceIoPortBased;
    ioSpace->Access.Port.Base = port;
    ioSpace->Access.Port.Length = length;
    return OS_EOK;
}

oserr_t DeviceIoAcquire(DeviceIo_t* ioSpace) { (void)ioSpace; return OS_EOK; }
oserr_t DeviceIoRelease(DeviceIo_t* ioSpace) { (void)ioSpace; return OS_EOK; }
oserr_t DeviceIoDestroy(DeviceIo_t* ioSpace) { ioSpace->Id = UUID_INVALID; return OS_EOK; }

size_t
DeviceIoRead(DeviceIo_t* ioSpace, size_t offset, size_t length)
{
    size_t port = ioSpace->Access.Port.Base + offset;
    size_t value = 0;

    if (!g_ecMmioMode && length == 1) {
        if (port == TEST_EC_PORT_CMD) {
            return __EcReadStatus();
        }
        if (port == TEST_EC_PORT_DATA) {
            return __EcReadData();
        }
    }
    for (size_t i = 0; i < length; i++) {
        value |= (size_t)g_ports[port + i] << (i * 8);
    }
    return value;
}

oserr_t
DeviceIoWrite(DeviceIo_t* ioSpace, size_t offset, size_t value, size_t length)
{
    size_t port = ioSpace->Access.Port.Base + offset;

    if (!g_ecMmioMode && length == 1) {
        if (port == TEST_EC_PORT_CMD) {
            __EcWriteCmd((uint8_t)value);
            return OS_EOK;
        }
        if (port == TEST_EC_PORT_DATA) {
            __EcWriteData((uint8_t)value);
            return OS_EOK;
        }
    }
    for (size_t i = 0; i < length; i++) {
        if (port >= TEST_GPE0 && port < TEST_GPE0_ENABLE) {
            g_ports[port + i] &= (uint8_t)~((value >> (i * 8)) & 0xFF);
        } else {
            g_ports[port + i] = (uint8_t)((value >> (i * 8)) & 0xFF);
        }
    }
    return OS_EOK;
}

oserr_t
PciConfigRead(unsigned int segment, unsigned int bus, unsigned int slot, unsigned int function,
              size_t offset, size_t length, size_t* valueOut)
{
    (void)segment; (void)bus; (void)slot; (void)function; (void)offset; (void)length;
    *valueOut = 0xFFFFFFFFU;
    return OS_ENOENT;
}

oserr_t
PciConfigWrite(unsigned int segment, unsigned int bus, unsigned int slot, unsigned int function,
               size_t offset, size_t length, size_t value)
{
    (void)segment; (void)bus; (void)slot; (void)function; (void)offset; (void)length; (void)value;
    return OS_ENOENT;
}

void
OSSysLogWrite(enum OSSysLogLevel level, const char* format, ...)
{
    char    line[1024];
    va_list args;

    va_start(args, format);
    vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    __Print("log %d %s\n", (int)level, line);
}

static uint8_t
__Checksum(ACPI_TABLE_HEADER* header)
{
    uint8_t* bytes = (uint8_t*)header;
    uint8_t  sum = 0;

    header->Checksum = 0;
    for (uint32_t i = 0; i < header->Length; i++) {
        sum += bytes[i];
    }
    return (uint8_t)(0 - sum);
}

static void
__Header(ACPI_TABLE_HEADER* header, const char* signature, uint32_t length, uint8_t revision)
{
    memset(header, 0, length);
    memcpy(header->Signature, signature, 4);
    header->Length = length;
    header->Revision = revision;
    memcpy(header->OemId, "VALI  ", 6);
    memcpy(header->OemTableId, "ECTEST  ", 8);
    header->Checksum = __Checksum(header);
}

static uint8_t*
__LoadFile(const char* path, size_t* lengthOut)
{
    FILE*    file = fopen(path, "rb");
    uint8_t* data;
    long     size;

    assert(file != NULL);
    fseek(file, 0, SEEK_END);
    size = ftell(file);
    fseek(file, 0, SEEK_SET);
    assert(size > 0 && size < 0x100000);
    data = malloc((size_t)size);
    assert(data != NULL);
    assert(fread(data, 1, (size_t)size, file) == (size_t)size);
    fclose(file);
    *lengthOut = (size_t)size;
    return data;
}

static void
__BuildTables(const char* dsdtPath)
{
    ACPI_TABLE_RSDP* rsdp = (ACPI_TABLE_RSDP*)(g_tables + (TEST_RSDP - TEST_TABLES_BASE));
    ACPI_TABLE_XSDT* xsdt = (ACPI_TABLE_XSDT*)(g_tables + (TEST_XSDT - TEST_TABLES_BASE));
    ACPI_TABLE_FADT* fadt = (ACPI_TABLE_FADT*)(g_tables + (TEST_FADT - TEST_TABLES_BASE));
    ACPI_TABLE_FACS* facs = (ACPI_TABLE_FACS*)(g_tables + (TEST_FACS - TEST_TABLES_BASE));
    uint8_t*         dsdt;
    size_t           dsdtLength;
    uint8_t          sum = 0;

    memset(g_tables, 0, sizeof(g_tables));
    dsdt = __LoadFile(dsdtPath, &dsdtLength);
    memcpy(g_tables + (TEST_DSDT - TEST_TABLES_BASE), dsdt, dsdtLength);
    free(dsdt);

    memcpy(facs->Signature, ACPI_SIG_FACS, 4);
    facs->Length = sizeof(*facs);
    facs->Version = 2;

    __Header(&fadt->Header, ACPI_SIG_FADT, sizeof(*fadt), 6);
    fadt->Facs = (uint32_t)TEST_FACS;
    fadt->XFacs = TEST_FACS;
    fadt->Dsdt = (uint32_t)TEST_DSDT;
    fadt->XDsdt = TEST_DSDT;
    fadt->SciInterrupt = 9;
    fadt->Pm1aEventBlock = TEST_PM1A_EVENT;
    fadt->Pm1aControlBlock = TEST_PM1A_CONTROL;
    fadt->PmTimerBlock = TEST_PM_TIMER;
    fadt->Gpe0Block = TEST_GPE0;
    fadt->Pm1EventLength = 4;
    fadt->Pm1ControlLength = 2;
    fadt->PmTimerLength = 4;
    fadt->Gpe0BlockLength = TEST_GPE0_LENGTH;
    fadt->XPm1aEventBlock = (ACPI_GENERIC_ADDRESS){ ACPI_ADR_SPACE_SYSTEM_IO, 32, 0, 2, TEST_PM1A_EVENT };
    fadt->XPm1aControlBlock = (ACPI_GENERIC_ADDRESS){ ACPI_ADR_SPACE_SYSTEM_IO, 16, 0, 2, TEST_PM1A_CONTROL };
    fadt->XPmTimerBlock = (ACPI_GENERIC_ADDRESS){ ACPI_ADR_SPACE_SYSTEM_IO, 32, 0, 3, TEST_PM_TIMER };
    fadt->XGpe0Block = (ACPI_GENERIC_ADDRESS){ ACPI_ADR_SPACE_SYSTEM_IO, TEST_GPE0_LENGTH * 8, 0, 1, TEST_GPE0 };
    fadt->Flags = ACPI_FADT_POWER_BUTTON;
    fadt->Header.Checksum = __Checksum(&fadt->Header);

    __Header(&xsdt->Header, ACPI_SIG_XSDT, sizeof(ACPI_TABLE_HEADER) + sizeof(uint64_t), 1);
    xsdt->TableOffsetEntry[0] = TEST_FADT;
    xsdt->Header.Checksum = __Checksum(&xsdt->Header);

    memcpy(rsdp->Signature, ACPI_SIG_RSDP, 8);
    memcpy(rsdp->OemId, "VALI  ", 6);
    rsdp->Revision = 2;
    rsdp->Length = sizeof(*rsdp);
    rsdp->XsdtPhysicalAddress = TEST_XSDT;
    for (size_t i = 0; i < 20; i++) {
        sum += ((uint8_t*)rsdp)[i];
    }
    rsdp->Checksum = (uint8_t)(0 - sum);
    sum = 0;
    for (size_t i = 0; i < rsdp->Length; i++) {
        sum += ((uint8_t*)rsdp)[i];
    }
    rsdp->ExtendedChecksum = (uint8_t)(0 - sum);
}

static void
__ReadInteger(const char* path)
{
    ACPI_HANDLE handle = NULL;
    ACPI_BUFFER buffer = { ACPI_ALLOCATE_BUFFER, NULL };
    ACPI_OBJECT* object;
    ACPI_STATUS status;

    status = AcpiGetHandle(NULL, (ACPI_STRING)path, &handle);
    if (ACPI_SUCCESS(status)) {
        status = AcpiEvaluateObject(handle, NULL, NULL, &buffer);
    }
    if (ACPI_FAILURE(status) || buffer.Pointer == NULL) {
        __Print("read %s %u 0\n", path, status);
        return;
    }
    object = buffer.Pointer;
    assert(object->Type == ACPI_TYPE_INTEGER);
    __Print("read %s %u %llu\n", path, status, (unsigned long long)object->Integer.Value);
    AcpiOsFree(object);
}

static void
__FireGpe(unsigned int gpe)
{
    g_ports[TEST_GPE0 + gpe / 8] |= (uint8_t)(1U << (gpe % 8));
    __Print("fire gpe=%u handled=%d\n", gpe, TestSciFire());
    TestSciSettle();
    AcpiOsWaitEventsComplete();
}

int
main(int argc, char** argv)
{
    struct DmStartupResult result;

    assert(argc >= 2);
    for (int i = 2; i < argc; i++) {
        if (!strncmp(argv[i], "ecdt=", 5)) {
            g_ecdtData = __LoadFile(argv[i] + 5, &g_ecdtLength);
        } else if (!strcmp(argv[i], "mmio")) {
            g_ecMmioMode = 1;
        } else if (!strncmp(argv[i], "ec-init=", 8)) {
            unsigned int addr = 0;
            unsigned int val = 0;

            assert(sscanf(argv[i] + 8, "%x:%x", &addr, &val) == 2 && addr < 256);
            g_ecRam[addr] = (uint8_t)val;
        } else if (!strcmp(argv[i], "ec-stuck")) {
            g_ecStuck = 1;
        } else if (!strcmp(argv[i], "ec-float")) {
            g_ecFloat = 1;
        } else if (!strncmp(argv[i], "ec-query=", 9)) {
            // Handled in the post-start loop below.
            continue;
        }
    }

    __BuildTables(argv[1]);

    AcpiTablesStart(&result);
    __Print("start tables %d %u\n", (int)result.Outcome, result.Status);
    assert(result.Outcome == DmStartupComplete);

    AcpiNamespaceStart(&result);
    __Print("start namespace %d %u\n", (int)result.Outcome, result.Status);
    assert(result.Outcome == DmStartupComplete);

    AcpiOsWaitEventsComplete();

    for (int i = 2; i < argc; i++) {
        if (!strncmp(argv[i], "fire-gpe=", 9)) {
            __FireGpe((unsigned int)strtoul(argv[i] + 9, NULL, 10));
        } else if (!strncmp(argv[i], "ec-query=", 9)) {
            unsigned int code = 0;

            assert(sscanf(argv[i] + 9, "%x", &code) == 1);
            __EcPushQuery((uint8_t)code);
        } else if (!strncmp(argv[i], "set-ec=", 7)) {
            unsigned int addr = 0;
            unsigned int val = 0;

            assert(sscanf(argv[i] + 7, "%x:%x", &addr, &val) == 2 && addr < 256);
            pthread_mutex_lock(&g_ecLock);
            g_ecRam[addr] = (uint8_t)val;
            pthread_mutex_unlock(&g_ecLock);
        } else if (!strcmp(argv[i], "poweroff")) {
            __Print("poweroff %u\n", AcpiNamespacePowerOffPrepare());
        } else if (!strcmp(argv[i], "wait-events")) {
            AcpiOsWaitEventsComplete();
        } else if (!strncmp(argv[i], "print-ec=", 9)) {
            unsigned int addr = (unsigned int)strtoul(argv[i] + 9, NULL, 16);

            assert(addr < 256);
            pthread_mutex_lock(&g_ecLock);
            __Print("ecbyte %02x=%02x\n", addr, g_ecRam[addr]);
            pthread_mutex_unlock(&g_ecLock);
        } else if (!strncmp(argv[i], "read=", 5)) {
            __ReadInteger(argv[i] + 5);
        } else if (!strcmp(argv[i], "global-lock-check")) {
            __Print("globallock %u\n", g_globalLockCalls);
        } else if (!strcmp(argv[i], "ec-stats")) {
            pthread_mutex_lock(&g_ecLock);
            __Print("ecstats reads=%u writes=%u queries=%u\n",
                    g_ecReadCmds, g_ecWriteCmds, g_ecQueryCmds);
            pthread_mutex_unlock(&g_ecLock);
        } else if (!strncmp(argv[i], "ec-query-late=", 14)) {
            unsigned int code = 0;

            assert(sscanf(argv[i] + 14, "%x", &code) == 1);
            __EcPushQuery((uint8_t)code);
        }
    }

    free(g_ecdtData);
    return 0;
}
