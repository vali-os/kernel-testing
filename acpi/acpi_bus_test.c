// Runs the ACPI device bus of deviced (services/deviced/bus/acpi, the walk in
// services/deviced/firmware/acpi/devices.c and the _CRS decoder in
// resources.c) on the host, linked with the real ACPICA from librt/libacpi,
// the userspace OS layer (osvaliu*.c) and deviced's namespace code, against
// fake system calls and a fake device registry. acpi_bus_test.py builds it
// and checks what it prints.
//
// The fake kernel holds synthetic tables in a small physical memory: RSDP,
// XSDT, a hardware-reduced FADT, an SPCR and a DBG2 when asked for, and the
// DSDT that the runner writes with aml.py. There is no MCFG and no ECAM, so
// AML that touches PCI configuration space fails.
//
// Usage: acpi-bus-test <dsdt file> [options]
//   spcr=<address>          an SPCR whose serial port is at <address>
//   dbg2=<address>          a DBG2 with one serial port at <address>
//   not-primary             FirmwareQuery says the Device Tree is primary
//   tables-fail             the first FirmwareQuery fails, so the table step
//                           and the namespace step fail and the bus does not
//   publish-fails=<path>    the registry refuses this device
//   direct-collect          also call the walk from the main thread, which
//                           must be refused
//   any-memory              map any address that is not listed as zeroed
//                           memory (for firmware dumps)
//   request=<path>          after the bus started, send this device the
//                           requests of a driver (see __Requests)
//   fail-io=<address>       the first registration of the range at this
//                           address fails
//   refuse-low              the fake kernel refuses active low lines, as
//                           AArch64 does
//
// It prints one line per log line ("log <level> <text>"), one line per
// published device:
//   publish id=<id> parent=<id> kind=<acpi|generic> flags=<flags> sta=<sta>
//           uid=<uid> ids=<id,id> name=<name>
// and "start <step> <outcome> <status>" per startup step, then "done". The
// lines of the requests are described at __Requests.
#include <firmware/acpi/acpica.h>
#include <firmware/acpi/devices.h>
#include <firmware/acpi/namespace.h>
#include <firmware/acpi/tables.h>
#include <bus/acpi/bus.h>
#include <bus/acpi/device.h>
#include <bus/pci/config.h>
#include <core/io.h>
#include <core/publication.h>
#include <ddk/devices/acpi.h>
#include <ddk/firmware.h>
#include <ddk/interrupts/bus.h>
#include <ddk/io.h>
#include <ddk/types/interrupt-source.h>
#include <os/syslog.h>
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/******************************************************************************
 * The fake physical memory
 *****************************************************************************/

#define TEST_TABLES_BASE 0x7f000000ULL // firmware RAM, cached: the tables
#define TEST_TABLES_SIZE 0x800000
#define TEST_RSDP        (TEST_TABLES_BASE + 0x0)
#define TEST_XSDT        (TEST_TABLES_BASE + 0x100)
#define TEST_FADT        (TEST_TABLES_BASE + 0x200)
#define TEST_SPCR        (TEST_TABLES_BASE + 0x400)
#define TEST_DBG2        (TEST_TABLES_BASE + 0x600)
#define TEST_DSDT        (TEST_TABLES_BASE + 0x1000)

static _Alignas(4096) uint8_t g_tables[TEST_TABLES_SIZE];

struct TestAnyMapping {
    void*  Address;
    size_t Length;
};

static struct TestAnyMapping g_anyMappings[4096];
static int                   g_anyMemory;
static int                   g_notPrimary;
static int                   g_failQueries;
static const char*           g_publishFails;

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
    if (g_failQueries > 0) {
        g_failQueries--;
        return OS_EUNKNOWN;
    }
    memset(infoOut, 0, sizeof(*infoOut));
    infoOut->Available = OSFIRMWARE_ACPI;
    infoOut->Primary = g_notPrimary ? 0 : OSFIRMWARE_ACPI;
    infoOut->Acpi.RsdpAddress = TEST_RSDP;
    return OS_EOK;
}

oserr_t
FirmwareMemoryMap(const OSFirmwareMemoryRequest_t* request, OSFirmwareMemoryMapping_t* mappingOut)
{
    assert(request != NULL && mappingOut != NULL && request->Length != 0);
    if (request->Physical >= TEST_TABLES_BASE && request->Physical - TEST_TABLES_BASE < TEST_TABLES_SIZE &&
        request->Length <= TEST_TABLES_SIZE - (request->Physical - TEST_TABLES_BASE)) {
        mappingOut->Address = &g_tables[request->Physical - TEST_TABLES_BASE];
        mappingOut->Length = request->Length;
        mappingOut->Kind = OSFIRMWAREMEMORY_CACHED;
        return OS_EOK;
    }

    // A firmware dump touches addresses of its own machine. They read as
    // zeroed Device memory.
    if (g_anyMemory && request->Length <= 0x4000000) {
        for (size_t i = 0; i < sizeof(g_anyMappings) / sizeof(g_anyMappings[0]); i++) {
            if (g_anyMappings[i].Address == NULL) {
                g_anyMappings[i].Address = calloc(1, request->Length);
                assert(g_anyMappings[i].Address != NULL);
                g_anyMappings[i].Length = request->Length;
                mappingOut->Address = g_anyMappings[i].Address;
                mappingOut->Length = request->Length;
                mappingOut->Kind = OSFIRMWAREMEMORY_DEVICE;
                return OS_EOK;
            }
        }
    }
    return OS_ENOTSUPPORTED;
}

oserr_t
FirmwareMemoryUnmap(void* address, size_t length)
{
    if ((uint8_t*)address >= g_tables && (uint8_t*)address + length <= g_tables + sizeof(g_tables)) {
        return OS_EOK;
    }
    for (size_t i = 0; i < sizeof(g_anyMappings) / sizeof(g_anyMappings[0]); i++) {
        if (g_anyMappings[i].Address == address) {
            assert(g_anyMappings[i].Length == length);
            free(address);
            g_anyMappings[i].Address = NULL;
            return OS_EOK;
        }
    }
    assert(0 && "unmap of an address FirmwareMemoryMap never returned");
    return OS_EINVALPARAMS;
}

// The PCI roots of a scenario get no DMA route. The bus does not use DMA.
oserr_t
FirmwareDmaQuery(const OSFirmwareDmaQuery_t* query, OSFirmwareDmaRoute_t* routeOut)
{
    (void)query;
    memset(routeOut, 0, sizeof(*routeOut));
    routeOut->Status = OS_ENOENT;
    return OS_EOK;
}

// The \_S5 values go to the kernel after the namespace has loaded. The tables
// of the scenarios have none, so this is not called there.
oserr_t
FirmwareSleepValuesSet(uint32_t sleepState, uint8_t sleepTypeA, uint8_t sleepTypeB)
{
    __Print("sleep-values %u %u %u\n", sleepState, sleepTypeA, sleepTypeB);
    return OS_EOK;
}

/******************************************************************************
 * Device I/O. There is no ECAM, and port I/O reads zero.
 *****************************************************************************/

oserr_t
DeviceIoCreateMemory(DeviceIo_t* ioSpace, uintptr_t physicalBase, size_t length)
{
    (void)physicalBase;
    (void)length;
    memset(ioSpace, 0, sizeof(*ioSpace));
    return OS_ENOTSUPPORTED;
}

static uuid_t   g_nextIoId = 0x100;
static uint64_t g_failIo;

oserr_t
DeviceIoCreatePort(DeviceIo_t* ioSpace, uint16_t port, size_t length)
{
    memset(ioSpace, 0, sizeof(*ioSpace));
    ioSpace->Id = g_nextIoId++;
    ioSpace->Type = DeviceIoPortBased;
    ioSpace->Access.Port.Base = port;
    ioSpace->Access.Port.Length = length;
    __Print("io port base=%#x length=%#zx id=%u\n", port, length, ioSpace->Id);
    return OS_EOK;
}

// The device manager's registration of a memory range.
oserr_t
DmIoCreateMemory(DeviceIo_t* io, uint64_t base, uint64_t length)
{
    if (g_failIo != 0 && base == g_failIo) {
        g_failIo = 0;
        __Print("io memory base=%#llx length=%#llx failed\n", (unsigned long long)base,
                (unsigned long long)length);
        return OS_EUNKNOWN;
    }
    memset(io, 0, sizeof(*io));
    io->Id = g_nextIoId++;
    io->Type = DeviceIoMemoryBased;
    io->Access.Memory.PhysicalBase = (uintptr_t)base;
    io->Access.Memory.Length = (size_t)length;
    __Print("io memory base=%#llx length=%#llx id=%u\n", (unsigned long long)base, (unsigned long long)length,
            io->Id);
    return OS_EOK;
}

/******************************************************************************
 * The fake interrupt calls of the kernel
 *****************************************************************************/

#define TEST_CONTROLLER 0x51

static int g_refuseLow;

// Checks the identity of the GSIV kind and answers the controller. With
// refuse-low, an active low line is refused as the AArch64 hook does.
oserr_t
DeviceInterruptLineSourceResolve(const InterruptLineSourceIdentity_t* identity, uuid_t* id)
{
    __Print("resolve version=%u kind=%u line=%u flags=%#x\n", identity->Version, identity->Kind, identity->Line,
            identity->AcpiConform);
    if (identity->Version != 2 || identity->Kind != InterruptLineSourceGsiv) {
        return OS_EINVALPARAMS;
    }
    if (g_refuseLow && (identity->AcpiConform & INTERRUPT_ACPICONFORM_POLARITY)) {
        return OS_ENOTSUPPORTED;
    }
    *id = TEST_CONTROLLER;
    return OS_EOK;
}

static oserr_t g_attachStatus = OS_EOK;
static oserr_t g_closeStatus = OS_EOK;

oserr_t
DeviceInterruptBusAttach(const InterruptBusAttachRequest_t* request)
{
    __Print("attach allocation=%u principal=%u device=%u controller=%#x count=%u line=%u flags=%#x\n",
            request->Allocation, request->Principal, request->Device, request->ControllerID, request->Count,
            request->Line, request->LineFlags);
    return g_attachStatus;
}

oserr_t
DeviceInterruptBusStatus(uuid_t handle, uuid_t principal, uuid_t device)
{
    __Print("status allocation=%u principal=%u device=%u\n", handle, principal, device);
    return OS_EOK;
}

oserr_t
DeviceInterruptBusClose(uuid_t handle, uuid_t principal, uuid_t device)
{
    __Print("close allocation=%u principal=%u device=%u\n", handle, principal, device);
    return g_closeStatus;
}

/******************************************************************************
 * The scheduler mutex. The test runs the requests on one thread.
 *****************************************************************************/

void usched_mtx_init(struct usched_mtx* mutex, int type) { memset(mutex, 0, sizeof(*mutex)); mutex->type = type; }

void
usched_mtx_lock(struct usched_mtx* mutex)
{
    assert(mutex->references == 0);
    mutex->references = 1;
}

void
usched_mtx_unlock(struct usched_mtx* mutex)
{
    assert(mutex->references == 1);
    mutex->references = 0;
}

oserr_t DeviceIoAcquire(DeviceIo_t* ioSpace) { (void)ioSpace; return OS_EOK; }
oserr_t DeviceIoRelease(DeviceIo_t* ioSpace) { (void)ioSpace; return OS_EOK; }
oserr_t DeviceIoDestroy(DeviceIo_t* ioSpace) { (void)ioSpace; return OS_EOK; }

size_t
DeviceIoRead(DeviceIo_t* ioSpace, size_t offset, size_t length)
{
    (void)ioSpace;
    (void)offset;
    (void)length;
    return 0;
}

oserr_t
DeviceIoWrite(DeviceIo_t* ioSpace, size_t offset, size_t value, size_t length)
{
    (void)ioSpace;
    (void)offset;
    (void)value;
    (void)length;
    return OS_EOK;
}

// deviced's PCI hosts (bus/pci/config.c). None is registered in this test,
// so the AML handler of PCI_Config regions maps per access.
oserr_t
PciConfigRead(unsigned int segment, unsigned int bus, unsigned int slot, unsigned int function,
              size_t reg, size_t width, size_t* valueOut)
{
    (void)segment;
    (void)bus;
    (void)slot;
    (void)function;
    (void)reg;
    (void)width;
    (void)valueOut;
    return OS_ENOENT;
}

oserr_t
PciConfigWrite(unsigned int segment, unsigned int bus, unsigned int slot, unsigned int function,
               size_t reg, size_t width, size_t value)
{
    (void)segment;
    (void)bus;
    (void)slot;
    (void)function;
    (void)reg;
    (void)width;
    (void)value;
    return OS_ENOENT;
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
 * The fake device registry
 *****************************************************************************/

static uuid_t g_nextId = 1;
static int    g_finished;

// The bus operations each published ACPI device was registered with.
struct TestRegistration {
    char                           Name[ACPI_DEVICE_MAX_PATH];
    uuid_t                         Id;
    const DmDeviceBusOperations_t* Operations;
    void*                          Context;
};

static struct TestRegistration g_registrations[512];
static size_t                  g_registrationCount;

oserr_t
DmPublicationAddCopy(
    struct DmPublicationGroup*    group,
    const DmDeviceRegistration_t* registration,
    const char*                   name,
    int                           allowBinding,
    uuid_t*                       deviceId)
{
    const AcpiDevice_t* acpi;
    char                ids[ACPI_DEVICE_MAX_IDS];

    assert(group != NULL && registration != NULL && name != NULL && deviceId != NULL);
    assert(*deviceId == UUID_INVALID && !g_finished);
    // Binding stays off until stage B3.
    assert(allowBinding == 0);

    if (registration->Kind == DmDeviceDescriptionGeneric) {
        assert(registration->Bus.Operations == NULL && registration->Bus.Context == NULL);
        assert(registration->Description->Length == sizeof(Device_t));
        *deviceId = g_nextId++;
        __Print("publish id=%u parent=%d kind=generic flags=0 sta=0 uid=- ids=- name=%s\n", *deviceId,
                registration->Description->ParentId == UUID_INVALID ? -1 : (int)registration->Description->ParentId,
                name);
        return OS_EOK;
    }

    // Every ACPI device answers the requests of its driver.
    assert(registration->Kind == DmDeviceDescriptionAcpi);
    assert(registration->Bus.Operations == &g_acpiDeviceOperations && registration->Bus.Context != NULL);
    assert(registration->Bus.Operations->AddReference(registration->Bus.Context) == OS_EOK);
    acpi = (const AcpiDevice_t*)registration->Description;
    if (!AcpiDeviceValidate(acpi)) {
        __Print("invalid %s\n", name);
        return OS_EINVALPARAMS;
    }
    assert(!strcmp(name, acpi->Path));
    if (g_publishFails != NULL && !strcmp(name, g_publishFails)) {
        return OS_EOOM;
    }

    // The IDs, joined by commas.
    memcpy(ids, acpi->Ids, acpi->IdLength);
    for (uint32_t i = 0; i + 1 < acpi->IdLength; i++) {
        if (ids[i] == '\0') {
            ids[i] = ',';
        }
    }

    *deviceId = g_nextId++;
    assert(g_registrationCount < sizeof(g_registrations) / sizeof(g_registrations[0]));
    snprintf(g_registrations[g_registrationCount].Name, ACPI_DEVICE_MAX_PATH, "%s", name);
    g_registrations[g_registrationCount].Id = *deviceId;
    g_registrations[g_registrationCount].Operations = registration->Bus.Operations;
    g_registrations[g_registrationCount].Context = registration->Bus.Context;
    g_registrationCount++;
    __Print("publish id=%u parent=%u kind=acpi flags=%u sta=%02x uid=%s ids=%s name=%s\n", *deviceId,
            acpi->Base.ParentId, acpi->Flags, acpi->Status, acpi->Uid[0] ? acpi->Uid : "-", ids, name);
    return OS_EOK;
}

oserr_t
DmPublicationFinish(struct DmPublicationGroup* group)
{
    assert(group->State == DmPublicationCollecting && !g_finished);
    group->State = DmPublicationReady;
    g_finished = 1;
    __Print("finish\n");
    return OS_EOK;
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
__MemoryAddress(ACPI_GENERIC_ADDRESS* address, uint64_t physical)
{
    address->SpaceId = ACPI_ADR_SPACE_SYSTEM_MEMORY;
    address->BitWidth = 32;
    address->AccessWidth = 3;
    address->Address = physical;
}

static void
__BuildTables(const char* dsdtPath, uint64_t spcr, uint64_t dbg2)
{
    ACPI_TABLE_RSDP* rsdp = (void*)&g_tables[TEST_RSDP - TEST_TABLES_BASE];
    ACPI_TABLE_XSDT* xsdt = (void*)&g_tables[TEST_XSDT - TEST_TABLES_BASE];
    ACPI_TABLE_FADT* fadt = (void*)&g_tables[TEST_FADT - TEST_TABLES_BASE];
    uint8_t*         dsdt = &g_tables[TEST_DSDT - TEST_TABLES_BASE];
    UINT64           entries[3] = { TEST_FADT };
    UINT32           count = 1;
    FILE*            file;
    size_t           length;
    uint8_t          sum = 0;

    file = fopen(dsdtPath, "rb");
    assert(file != NULL);
    length = fread(dsdt, 1, TEST_TABLES_SIZE - (TEST_DSDT - TEST_TABLES_BASE), file);
    assert(length >= sizeof(ACPI_TABLE_HEADER) && feof(file));
    fclose(file);
    assert(((ACPI_TABLE_HEADER*)dsdt)->Length == length);

    if (spcr != 0) {
        ACPI_TABLE_SPCR* table = (void*)&g_tables[TEST_SPCR - TEST_TABLES_BASE];

        __Header(&table->Header, ACPI_SIG_SPCR, 80, 2);
        table->InterfaceType = 3; // ARM PL011
        __MemoryAddress(&table->SerialPort, spcr);
        __Checksum(&table->Header);
        entries[count++] = TEST_SPCR;
    }

    if (dbg2 != 0) {
        ACPI_TABLE_DBG2*  table = (void*)&g_tables[TEST_DBG2 - TEST_TABLES_BASE];
        ACPI_DBG2_DEVICE* device = (ACPI_DBG2_DEVICE*)(table + 1);
        uint8_t*          data = (uint8_t*)(device + 1);
        UINT32            size = 0x1000;

        device->Revision = 0;
        device->RegisterCount = 1;
        device->BaseAddressOffset = sizeof(ACPI_DBG2_DEVICE);
        device->AddressSizeOffset = sizeof(ACPI_DBG2_DEVICE) + sizeof(ACPI_GENERIC_ADDRESS);
        device->NamepathOffset = device->AddressSizeOffset + sizeof(UINT32);
        device->NamepathLength = 2;
        device->PortType = ACPI_DBG2_SERIAL_PORT;
        device->PortSubtype = 3;
        device->Length = device->NamepathOffset + device->NamepathLength;
        __MemoryAddress((ACPI_GENERIC_ADDRESS*)data, dbg2);
        memcpy(data + sizeof(ACPI_GENERIC_ADDRESS), &size, sizeof(size));
        memcpy(data + sizeof(ACPI_GENERIC_ADDRESS) + sizeof(size), ".", 2);
        table->InfoOffset = sizeof(ACPI_TABLE_DBG2);
        table->InfoCount = 1;
        __Header(&table->Header, ACPI_SIG_DBG2, sizeof(ACPI_TABLE_DBG2) + device->Length, 0);
        __Checksum(&table->Header);
        entries[count++] = TEST_DBG2;
    }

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

    __Header(&xsdt->Header, ACPI_SIG_XSDT, sizeof(ACPI_TABLE_HEADER) + count * sizeof(UINT64), 1);
    memcpy(&xsdt->TableOffsetEntry[0], entries, count * sizeof(UINT64));
    __Checksum(&xsdt->Header);

    // A hardware-reduced FADT, as on every AArch64 machine.
    __Header(&fadt->Header, ACPI_SIG_FADT, sizeof(ACPI_TABLE_FADT), 6);
    fadt->MinorRevision = 3;
    fadt->Flags = ACPI_FADT_HW_REDUCED;
    fadt->ArmBootFlags = ACPI_FADT_PSCI_COMPLIANT;
    fadt->XDsdt = TEST_DSDT;
    __Checksum(&fadt->Header);
}

/******************************************************************************
 * The requests of a driver
 *****************************************************************************/

#define TEST_PRINCIPAL       7
#define TEST_OTHER_PRINCIPAL 8
#define TEST_ALLOCATION      100

static oserr_t
__Control(const struct TestRegistration* device, uuid_t principal, enum OSIOCtlRequest request, void* buffer,
          size_t length)
{
    return device->Operations->Control(device->Context, principal, request, buffer, length);
}

static oserr_t
__Interrupt(const struct TestRegistration* device, uuid_t principal, uint32_t operation, uuid_t allocation,
            uint32_t index)
{
    struct DeviceInterruptSourceRequest request = {
        .Operation = operation, .Allocation = allocation, .Index = index
    };
    return __Control(device, principal, OSIOCTLREQUEST_INTERRUPT_CONTROL, &request, sizeof(request));
}

// Sends one device the requests a driver makes, and prints:
//   resources <status> count=<n> <memory|port>:<base>+<length>:<id> ...
//                                       (twice, the second must reuse the IDs)
//   query <index> <status> kind=<k> controller=<c> line=<l> pin=<p> flags=<f>
//                                       (for each line and one past the end)
//   control <name> <status>             (reserve, enable, disable, release of
//                                        line 0 and the refused requests)
static void
__Requests(const char* path)
{
    const struct TestRegistration*    device = NULL;
    struct DeviceResources            resources;
    struct DeviceInterruptSourceQuery query;
    oserr_t                           status;
    uint32_t                          lines;

    for (size_t i = 0; i < g_registrationCount; i++) {
        if (!strcmp(g_registrations[i].Name, path)) {
            device = &g_registrations[i];
        }
    }
    if (device == NULL) {
        __Print("request %s not-published\n", path);
        return;
    }

    __Print("request %s\n", path);
    for (int round = 0; round < 3; round++) {
        memset(&resources, 0xAB, sizeof(resources));
        status = __Control(device, TEST_PRINCIPAL, OSIOCTLREQUEST_DEVICE_RESOURCES, &resources, sizeof(resources));
        __Print("resources %u", status);
        if (status == OS_EOK) {
            __Print(" count=%u parent=%u", resources.Count, resources.ParentPci.VendorId);
            for (uint32_t i = 0; i < resources.Count; i++) {
                const DeviceIo_t* io = &resources.Registers[i];

                if (io->Type == DeviceIoMemoryBased) {
                    __Print(" memory:%#llx+%#llx:%u", (unsigned long long)io->Access.Memory.PhysicalBase,
                            (unsigned long long)io->Access.Memory.Length, io->Id);
                } else {
                    __Print(" port:%#x+%#zx:%u", io->Access.Port.Base, io->Access.Port.Length, io->Id);
                }
            }
        }
        __Print("\n");
    }
    status = __Control(device, TEST_PRINCIPAL, OSIOCTLREQUEST_DEVICE_RESOURCES, &resources, sizeof(resources) - 1);
    __Print("resources-short %u\n", status);

    lines = ((const struct AcpiBusDevice*)device->Context)->Node->Resources.InterruptCount;
    for (uint32_t i = 0; i <= lines; i++) {
        memset(&query, 0, sizeof(query));
        query.Index = i;
        status = __Control(device, TEST_PRINCIPAL, OSIOCTLREQUEST_INTERRUPT_QUERY, &query, sizeof(query));
        __Print("query %u %u kind=%u controller=%#x line=%d pin=%d flags=%#x\n", i, status, query.Kind,
                query.ControllerID, query.Line.Line, query.Line.Pin, query.Line.AcpiConform);
    }
    memset(&query, 0, sizeof(query));
    query.Line.Line = 5;
    __Print("query-dirty %u\n", __Control(device, TEST_PRINCIPAL, OSIOCTLREQUEST_INTERRUPT_QUERY, &query,
                                          sizeof(query)));
    if (lines == 0) {
        return;
    }

    __Print("control reserve %u\n", __Interrupt(device, TEST_PRINCIPAL, DeviceInterruptSourceReserve,
                                                TEST_ALLOCATION, 0));
    __Print("control reserve-again %u\n", __Interrupt(device, TEST_PRINCIPAL, DeviceInterruptSourceReserve,
                                                      TEST_ALLOCATION, 0));
    __Print("control reserve-other %u\n", __Interrupt(device, TEST_OTHER_PRINCIPAL, DeviceInterruptSourceReserve,
                                                      TEST_ALLOCATION + 1, 0));
    __Print("control reserve-other-process %u\n", __Interrupt(device, TEST_OTHER_PRINCIPAL,
                                                              DeviceInterruptSourceReserve, TEST_ALLOCATION, 0));
    __Print("control reserve-past %u\n", __Interrupt(device, TEST_PRINCIPAL, DeviceInterruptSourceReserve,
                                                     TEST_ALLOCATION + 2, lines));
    if (lines > 1) {
        __Print("control reserve-second-line %u\n", __Interrupt(device, TEST_PRINCIPAL,
                                                                DeviceInterruptSourceReserve, TEST_ALLOCATION, 1));
    }
    __Print("control enable-other %u\n", __Interrupt(device, TEST_OTHER_PRINCIPAL, DeviceInterruptSourceEnable,
                                                     TEST_ALLOCATION, 0));
    __Print("control enable-index %u\n", __Interrupt(device, TEST_PRINCIPAL, DeviceInterruptSourceEnable,
                                                     TEST_ALLOCATION, 1));
    __Print("control enable %u\n", __Interrupt(device, TEST_PRINCIPAL, DeviceInterruptSourceEnable,
                                               TEST_ALLOCATION, 0));
    __Print("control disable %u\n", __Interrupt(device, TEST_PRINCIPAL, DeviceInterruptSourceDisable,
                                                TEST_ALLOCATION, 0));
    __Print("control release %u\n", __Interrupt(device, TEST_PRINCIPAL, DeviceInterruptSourceRelease,
                                                TEST_ALLOCATION, 0));
    __Print("control enable-released %u\n", __Interrupt(device, TEST_PRINCIPAL, DeviceInterruptSourceEnable,
                                                        TEST_ALLOCATION, 0));
    __Print("control no-principal %u\n", __Interrupt(device, UUID_INVALID, DeviceInterruptSourceReserve,
                                                     TEST_ALLOCATION, 0));
    __Print("control bad-operation %u\n", __Interrupt(device, TEST_PRINCIPAL, DeviceInterruptSourceRelease + 1,
                                                      TEST_ALLOCATION, 0));

    // A failed attach whose close fails too keeps the line held, and a
    // release that the kernel then refuses for the process frees it.
    g_attachStatus = OS_EBUSY;
    g_closeStatus = OS_EUNKNOWN;
    __Print("control reserve-attach-fails %u\n", __Interrupt(device, TEST_PRINCIPAL, DeviceInterruptSourceReserve,
                                                             TEST_ALLOCATION + 3, 0));
    g_attachStatus = OS_EOK;
    __Print("control reserve-while-pending %u\n", __Interrupt(device, TEST_PRINCIPAL,
                                                              DeviceInterruptSourceReserve, TEST_ALLOCATION + 4, 0));
    g_closeStatus = OS_EPERMISSIONS;
    __Print("control release-pending %u\n", __Interrupt(device, TEST_PRINCIPAL, DeviceInterruptSourceRelease,
                                                        TEST_ALLOCATION + 3, 0));
    g_closeStatus = OS_EOK;
    __Print("control reserve-after-pending %u\n", __Interrupt(device, TEST_PRINCIPAL,
                                                              DeviceInterruptSourceReserve, TEST_ALLOCATION + 4, 0));
    __Print("control release-last %u\n", __Interrupt(device, TEST_PRINCIPAL, DeviceInterruptSourceRelease,
                                                     TEST_ALLOCATION + 4, 0));
    __Print("control unknown-request %u\n", __Control(device, TEST_PRINCIPAL, OSIOCTLREQUEST_CLOCK_RATE,
                                                       NULL, 0));
}

int
main(int argc, char** argv)
{
    struct DmStartupResult result;
    struct AcpiNodeList    list = { 0 };
    uint64_t               spcr = 0;
    uint64_t               dbg2 = 0;
    const char*            requests[16];
    int                    requestCount = 0;
    int                    directCollect = 0;
    oserr_t                status;

    assert(argc >= 2);
    for (int i = 2; i < argc; i++) {
        if (!strncmp(argv[i], "spcr=", 5)) {
            spcr = strtoull(argv[i] + 5, NULL, 0);
        } else if (!strncmp(argv[i], "dbg2=", 5)) {
            dbg2 = strtoull(argv[i] + 5, NULL, 0);
        } else if (!strcmp(argv[i], "not-primary")) {
            g_notPrimary = 1;
        } else if (!strcmp(argv[i], "tables-fail")) {
            g_failQueries = 1;
        } else if (!strncmp(argv[i], "publish-fails=", 14)) {
            g_publishFails = argv[i] + 14;
        } else if (!strcmp(argv[i], "direct-collect")) {
            directCollect = 1;
        } else if (!strcmp(argv[i], "any-memory")) {
            g_anyMemory = 1;
        } else if (!strncmp(argv[i], "request=", 8) && requestCount < 16) {
            requests[requestCount++] = argv[i] + 8;
        } else if (!strncmp(argv[i], "fail-io=", 8)) {
            g_failIo = strtoull(argv[i] + 8, NULL, 0);
        } else if (!strcmp(argv[i], "refuse-low")) {
            g_refuseLow = 1;
        } else {
            fprintf(stderr, "unknown option %s\n", argv[i]);
            return 2;
        }
    }
    __BuildTables(argv[1], spcr, dbg2);

    AcpiTablesStart(&result);
    __Print("start tables %u %u\n", result.Outcome, result.Status);
    AcpiNamespaceStart(&result);
    __Print("start namespace %u %u\n", result.Outcome, result.Status);
    AcpiBusEnumerate(&result);
    __Print("start bus %u %u\n", result.Outcome, result.Status);

    // A second attempt reports the result of the first one and publishes
    // nothing again.
    AcpiBusEnumerate(&result);
    __Print("again bus %u %u\n", result.Outcome, result.Status);

    for (int i = 0; i < requestCount; i++) {
        __Requests(requests[i]);
    }

    // The walk may only run on the AML thread.
    if (directCollect) {
        status = AcpiDevicesCollect(&list);
        __Print("direct %u %u\n", status, list.Count);
        AcpiNodeListDestroy(&list);
    }
    __Print("done\n");
    return 0;
}
