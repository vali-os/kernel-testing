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
//   isa-default             the fake kernel returns edge, active high for the
//                           line of a legacy descriptor, as x86 does
//   change-flags=<bits>     the fake kernel inverts these bits in the flags it
//                           returns for every line
//   dma-direct=<path>       FirmwareDmaQuery answers direct, non-coherent DMA
//                           with a 40-bit limit for this device, as the
//                           kernel's MMU-500 check does for USB3 on the
//                           laptop (stage B3)
//   enable=<path>:<kinds>   the driver of this device prepares it and enables
//                           it as a controller of kinds (1 GPIO, 8 I2C), then
//                           the queued jobs run (stage N3, see __Enable)
//   connections=<path>      the driver of this device asks for its
//                           connections (see __Connections)
//   routes=<path>           print the state and status of each GpioInt route
//                           of this device (see __Routes)
//   route-past-end          the GPIO controller's driver answers a resource
//                           one past the last one (acpi_bus_connections_fake.c)
//   windows=<path>:<a>:<l>  the driver of this device declares one register
//                           window in its manifest (stage N4)
//   route-timeout=<pin>     the first route request for the pin times out
//   disconnect-fails-once   the first disconnect of a pin fails
//   jobs-twice              every release job is queued twice
//   io-refuse=<a>:<status>  the kernel refuses the range at address a
//   stop=<path>             the driver of this device stops it (prints
//                           "stop <status>")
//   driver=<path>           the driver of this device prepares it, asks for
//                           its resources and reserves every interrupt line
//                           (see __Driver)
//   release=<path>          that driver releases every line it reserved
//   close=<status>          the kernel answers every later close with status
//   lost=<path>             the process of the device's driver ended: the
//                           bus cleans up after it (see __Lost)
//   evaluate=<case>         the driver of \_SB_.PRNT.EVL0 evaluates objects
//                           of its device (acpi_bus_evaluate_test.c)
// The request, enable, connections, routes, stop, driver, release, close,
// lost and evaluate options run in the order they are given, after the bus
// started.
//
// It prints one line per log line ("log <level> <text>"), one line per
// published device:
//   publish id=<id> parent=<id> kind=<acpi|generic> flags=<flags> sta=<sta>
//           uid=<uid> ids=<id,id> name=<name>
// and "start <step> <outcome> <status>" per startup step, then "done". The
// lines of the requests are described at __Requests.
#include <firmware/acpi/acpica.h>
#include <firmware/acpi/power.h>
#include <firmware/acpi/devices.h>
#include <firmware/acpi/namespace.h>
#include <firmware/acpi/tables.h>
#include <bus/acpi/bus.h>
#include <bus/acpi/device.h>
#include <bus/pci/config.h>
#include <core/io.h>
#include <core/publication.h>
#include <ddk/devices/acpi.h>
#include <ddk/devices/connections.h>
#include <ddk/devices/controller.h>
#include <ddk/firmware/firmware.h>
#include <ddk/interrupts/bus.h>
#include <ddk/io.h>
#include <ddk/types/interrupt_source.h>
#include <os/types/acpi_pci.h>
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
static int                   g_finishFails;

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

// The tables name no device, so every device gets "not in the tables",
// except the one of dma-direct. That one gets what the kernel answers for
// USB3 on the laptop: direct DMA, not coherent, 40 address bits.
#define TEST_DMA_LIMIT 0xFFFFFFFFFFULL

static const char* g_dmaDirect;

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
    memset(routeOut, 0, sizeof(*routeOut));
    if (g_dmaDirect != NULL && query->Kind == OSFIRMWAREDMA_ACPI_PATH && !strcmp(query->Path, g_dmaDirect)) {
        routeOut->Status = OS_EOK;
        routeOut->Flags = ACPI_PCI_DMA_DIRECT;
        routeOut->TableCoherent = 0;
        routeOut->AddressLimit = TEST_DMA_LIMIT;
        return OS_EOK;
    }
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
// io-refuse=<address>:<status>: the kernel refuses every registration of the
// range at this address, as it does over RAM (OS_EPERMISSIONS) or over a
// range another driver registered (OS_EEXISTS).
static uint64_t g_refuseIo;
static oserr_t  g_refuseIoStatus;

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
    if (g_refuseIo != 0 && base == g_refuseIo) {
        __Print("io memory base=%#llx length=%#llx refused %u\n", (unsigned long long)base,
                (unsigned long long)length, g_refuseIoStatus);
        return g_refuseIoStatus;
    }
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

static int          g_refuseLow;
static int         g_isaDefault;
static unsigned int g_changedFlags;

// Checks the identity of the GSIV kind and answers the controller and the flags of
// the line. With refuse-low, an active low line is refused as the AArch64 hook does.
// With isa-default, the line of a legacy descriptor becomes edge, active high, as the
// x86 hook does. With change-flags, the given bits are inverted. The flags are returned
// as they are otherwise.
// A refused line gets both outputs written, which the kernel never does. The bus must
// keep them out of the answer to the driver.
oserr_t
DeviceInterruptLineSourceResolve(const InterruptLineSourceIdentity_t* identity, uuid_t* id, unsigned int* acpiConform)
{
    __Print("resolve version=%u kind=%u line=%u flags=%#x\n", identity->Version, identity->Kind, identity->Line,
            identity->AcpiConform);
    if (identity->Version != 2 || identity->Kind != InterruptLineSourceGsiv) {
        return OS_EINVALPARAMS;
    }
    if (g_refuseLow && (identity->AcpiConform & INTERRUPT_ACPICONFORM_POLARITY)) {
        *id = 0xdead;
        *acpiConform = 0xdead;
        return OS_ENOTSUPPORTED;
    }
    *id = TEST_CONTROLLER;
    *acpiConform = identity->AcpiConform;
    if (g_isaDefault && (identity->AcpiConform & INTERRUPT_ACPICONFORM_ISA_IRQ)) {
        *acpiConform &= ~(INTERRUPT_ACPICONFORM_TRIGGERMODE | INTERRUPT_ACPICONFORM_POLARITY);
    }
    *acpiConform ^= g_changedFlags;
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
        if (g_publishFails != NULL && !strcmp(name, g_publishFails)) {
            return OS_EOOM;
        }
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
    if (g_finishFails) {
        return OS_EOOM;
    }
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
//   dma <describe|prepare> <status> route=<kind> limit=<l> cache=<c> ranges=<n> <physical>+<length>@<device>
//                                       (the DMA description DMAOpen gets)
static void
__PrintDma(const char* name, oserr_t status, const DmDmaDescription_t* description)
{
    __Print("dma %s %u", name, status);
    if (status == OS_EOK) {
        __Print(" route=%u limit=%#llx cache=%u ranges=%u", description->RouteKind,
                (unsigned long long)description->AddressLimit, description->CachePolicy, description->Map.Count);
        for (uint32_t i = 0; i < description->Map.Count && i < DM_DMA_MAX_RANGES; i++) {
            __Print(" %#llx+%#llx@%#llx", (unsigned long long)description->Map.Ranges[i].PhysicalBase,
                    (unsigned long long)description->Map.Ranges[i].Length,
                    (unsigned long long)description->Map.Ranges[i].DeviceBase);
        }
    }
    __Print("\n");
}

static void
__Requests(const char* path)
{
    const struct TestRegistration*    device = NULL;
    struct DeviceResources            resources;
    struct DeviceInterruptSourceQuery query;
    DmDmaDescription_t                description;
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

    lines = AcpiBusDeviceLineCount(device->Context);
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

    memset(&description, 0xAB, sizeof(description));
    status = device->Operations->DescribeDma(device->Context, &description);
    __PrintDma("describe", status, &description);
    memset(&description, 0xAB, sizeof(description));
    status = device->Operations->PrepareDma(device->Context, TEST_PRINCIPAL, &description);
    __PrintDma("prepare", status, &description);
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

/******************************************************************************
 * Controllers and connections (stage N3)
 *****************************************************************************/

void TestRunJobs(void);
void TestPciEnable(const char* path);
extern const char* g_pciEarlyPath;
void TestSetWindow(const char* argument);
extern int g_routePastEnd;
extern uint32_t g_routeTimeoutPin;
extern int g_disconnectFailsOnce;
extern int g_jobsTwice;

static const struct TestRegistration*
__Registration(const char* path)
{
    for (size_t i = 0; i < g_registrationCount; i++) {
        if (!strcmp(g_registrations[i].Name, path)) {
            return &g_registrations[i];
        }
    }
    return NULL;
}

// Finds a published device by its path, or by its ID when path is NULL, for
// acpi_bus_evaluate_test.c. Each output may be NULL. Returns 0 when there is
// no such device.
int
TestDeviceFind(const char* path, uuid_t id, uuid_t* idOut, const DmDeviceBusOperations_t** operationsOut,
               void** contextOut)
{
    for (size_t i = 0; i < g_registrationCount; i++) {
        if (path != NULL ? strcmp(g_registrations[i].Name, path) != 0 : g_registrations[i].Id != id) {
            continue;
        }
        if (idOut != NULL) {
            *idOut = g_registrations[i].Id;
        }
        if (operationsOut != NULL) {
            *operationsOut = g_registrations[i].Operations;
        }
        if (contextOut != NULL) {
            *contextOut = g_registrations[i].Context;
        }
        return 1;
    }
    return 0;
}

void TestEvaluate(const char* name);

// The driver of a controller's device: an enable before DevicePrepare, the
// prepare, the enable, a stop that must be refused while it is a
// controller, then the jobs the enable queued. Prints:
//   enable-early <status>
//   enable <path> <status>
//   stop-controller <status>
// The stop must read the controller field under the dependency lock, which
// the fake counts (acpi_bus_connections_fake.c).
unsigned int TestDependencyLockTakes(void);

static void
__Enable(const char* argument)
{
    const struct TestRegistration* device;
    struct DeviceControllerRequest request;
    char                           path[ACPI_DEVICE_MAX_PATH];
    const char*                    colon = strrchr(argument, ':');
    enum DeviceStage               stage;
    unsigned int                   takes;
    oserr_t                        status;

    assert(colon != NULL && (size_t)(colon - argument) < sizeof(path));
    memcpy(path, argument, (size_t)(colon - argument));
    path[colon - argument] = '\0';
    request.Kinds = (uint32_t)strtoul(colon + 1, NULL, 0);
    device = __Registration(path);
    assert(device != NULL);

    __Print("enable-early %u\n", __Control(device, TEST_PRINCIPAL, OSIOCTLREQUEST_CONTROLLER_ENABLE, &request,
                                           sizeof(request)));
    stage = DevicePrepare;
    assert(__Control(device, TEST_PRINCIPAL, OSIOCTLREQUEST_DEVICE_SET_STAGE, &stage, sizeof(stage)) == OS_EOK);
    __Print("enable %s %u\n", path, __Control(device, TEST_PRINCIPAL, OSIOCTLREQUEST_CONTROLLER_ENABLE, &request,
                                              sizeof(request)));
    stage = DeviceStop;
    takes = TestDependencyLockTakes();
    status = __Control(device, TEST_PRINCIPAL, OSIOCTLREQUEST_DEVICE_SET_STAGE, &stage, sizeof(stage));
    assert(TestDependencyLockTakes() == takes + 1);
    __Print("stop-controller %u\n", status);
    TestRunJobs();
}

// The connections a driver reads: the device part, every connection and one
// past the last, and requests of the version before and after the current
// one. Prints:
//   conn-device <path> <status> count=<n> lines=<n>
//   conn <index> <status> kind=<k> flags=<f> pins=<first>+<count> pull=<p> address=<a> speed=<s>
//        irq=<index|-> controller=<path|-> id=<id|-> driver=<handle|->
//   conn-bad-version <status>
//   conn-old-version <status>
static void
__Connections(const char* path)
{
    const struct TestRegistration*  device = __Registration(path);
    struct DeviceConnectionsRequest request;
    const struct DeviceConnection*  connection = &request.Connection;
    oserr_t                         status;
    uint32_t                        count;

    assert(device != NULL);
    memset(&request, 0, sizeof(request));
    request.Version = DEVICE_CONNECTIONS_VERSION;
    request.Index = DEVICE_CONNECTIONS_DEVICE;
    status = __Control(device, TEST_PRINCIPAL, OSIOCTLREQUEST_DEVICE_CONNECTIONS, &request, sizeof(request));
    __Print("conn-device %s %u count=%u lines=%u\n", path, status, request.ConnectionCount, request.InterruptCount);
    count = request.ConnectionCount;

    for (uint32_t i = 0; i <= count; i++) {
        memset(&request, 0, sizeof(request));
        request.Version = DEVICE_CONNECTIONS_VERSION;
        request.Index = i;
        status = __Control(device, TEST_PRINCIPAL, OSIOCTLREQUEST_DEVICE_CONNECTIONS, &request, sizeof(request));
        __Print("conn %u %u", i, status);
        if (status == OS_EOK) {
            __Print(" kind=%u flags=%#x pins=%#x+%u pull=%u address=%#x speed=%u", connection->Kind, connection->Flags,
                    connection->FirstPin, connection->PinCount, connection->Pull, connection->Address,
                    connection->Speed);
            if (connection->InterruptIndex == DEVICE_CONNECTION_NO_INTERRUPT) {
                __Print(" irq=-");
            } else {
                __Print(" irq=%u", connection->InterruptIndex);
            }
            __Print(" controller=%s", connection->Controller[0] ? connection->Controller : "-");
            if (connection->ControllerId == UUID_INVALID) {
                __Print(" id=- driver=-");
            } else {
                __Print(" id=%u driver=%#x", connection->ControllerId, connection->ControllerDriver);
            }
        }
        __Print("\n");
    }

    memset(&request, 0, sizeof(request));
    request.Version = DEVICE_CONNECTIONS_VERSION + 1;
    __Print("conn-bad-version %u\n", __Control(device, TEST_PRINCIPAL, OSIOCTLREQUEST_DEVICE_CONNECTIONS, &request,
                                               sizeof(request)));
    memset(&request, 0, sizeof(request));
    request.Version = DEVICE_CONNECTIONS_VERSION - 1;
    __Print("conn-old-version %u\n", __Control(device, TEST_PRINCIPAL, OSIOCTLREQUEST_DEVICE_CONNECTIONS, &request,
                                               sizeof(request)));
}

// The routes of a device's GpioInt pins as the bus keeps them, so a check
// can see a refused route and its status, which no request answers.
// Prints:
//   route-state <path> <route> state=<AcpiRouteState> status=<status>
static void
__Routes(const char* path)
{
    const struct TestRegistration* registration = __Registration(path);
    const struct AcpiBusDevice*    device;

    assert(registration != NULL);
    device = registration->Context;
    for (uint32_t i = 0; i < device->RouteCount; i++) {
        __Print("route-state %s %u state=%u status=%u\n", path, i, device->Routes[i].State,
                device->Routes[i].Status);
    }
}

/******************************************************************************
 * A driver whose process ends
 *****************************************************************************/

#define TEST_LOST_ALLOCATION 300

int TestDependencyLocked(void);

// The driver of a device leaves it set up: prepared, its resources asked for
// (which registers the windows of its manifest) and its first two interrupt
// lines reserved, line i with allocation 300 + i. Prints:
//   driver <path> stage=<status> resources=<status>
//   driver-reserve <path> <line> <status>
static void
__Driver(const char* path)
{
    const struct TestRegistration* device = __Registration(path);
    struct DeviceResources         resources;
    enum DeviceStage               stage = DevicePrepare;
    oserr_t                        status;
    uint32_t                       lines;

    assert(device != NULL);
    status = __Control(device, TEST_PRINCIPAL, OSIOCTLREQUEST_DEVICE_SET_STAGE, &stage, sizeof(stage));
    __Print("driver %s stage=%u resources=%u\n", path, status,
            __Control(device, TEST_PRINCIPAL, OSIOCTLREQUEST_DEVICE_RESOURCES, &resources, sizeof(resources)));
    lines = AcpiBusDeviceLineCount(device->Context);
    for (uint32_t i = 0; i < lines && i < 2; i++) {
        __Print("driver-reserve %s %u %u\n", path, i, __Interrupt(device, TEST_PRINCIPAL,
                DeviceInterruptSourceReserve, TEST_LOST_ALLOCATION + i, i));
    }
}

// The driver releases the lines that __Driver reserved. Prints:
//   driver-release <path> <line> <status>
static void
__DriverRelease(const char* path)
{
    const struct TestRegistration* device = __Registration(path);
    uint32_t                       lines;

    assert(device != NULL);
    lines = AcpiBusDeviceLineCount(device->Context);
    for (uint32_t i = 0; i < lines && i < 2; i++) {
        __Print("driver-release %s %u %u\n", path, i, __Interrupt(device, TEST_PRINCIPAL,
                DeviceInterruptSourceRelease, TEST_LOST_ALLOCATION + i, 0));
    }
}

// Runs DriverLost as the device manager does: with no lock held before and
// none left held after. Prints what the bus keeps afterwards:
//   lost <path> stage=<AcpiBusStage> windows=<n> leases=<lines still leased>
//   lost-route <path> <route> line=<AcpiRouteLine>
static void
__Lost(const char* path)
{
    const struct TestRegistration* registration = __Registration(path);
    struct AcpiBusDevice*          device;
    uint32_t                       leased = 0;

    assert(registration != NULL && registration->Operations->DriverLost != NULL);
    device = registration->Context;
    assert(!TestDependencyLocked() && device->Lock.references == 0);
    registration->Operations->DriverLost(device);
    assert(!TestDependencyLocked() && device->Lock.references == 0);
    for (uint32_t i = 0; i < AcpiBusDeviceLineCount(device); i++) {
        leased += DmInterruptLeaseInUse(&device->Leases[i]) ? 1 : 0;
    }
    __Print("lost %s stage=%u windows=%u leases=%u\n", path, device->Stage, device->WindowCount, leased);
    for (uint32_t i = 0; i < device->RouteCount; i++) {
        __Print("lost-route %s %u line=%u\n", path, i, device->Routes[i].Line);
    }
}

int
main(int argc, char** argv)
{
    const char*            pciFirstPath = NULL;
    struct DmStartupResult result;
    struct AcpiNodeList    list = { 0 };
    uint64_t               spcr = 0;
    uint64_t               dbg2 = 0;
    const char*            requests[16];
    char                   actions[16];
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
        } else if (!strcmp(argv[i], "finish-fails")) {
            g_finishFails = 1;
        } else if (!strcmp(argv[i], "direct-collect")) {
            directCollect = 1;
        } else if (!strcmp(argv[i], "any-memory")) {
            g_anyMemory = 1;
        } else if (!strncmp(argv[i], "request=", 8) && requestCount < 16) {
            actions[requestCount] = 'r';
            requests[requestCount++] = argv[i] + 8;
        } else if (!strncmp(argv[i], "enable=", 7) && requestCount < 16) {
            actions[requestCount] = 'e';
            requests[requestCount++] = argv[i] + 7;
        } else if (!strncmp(argv[i], "pci-enable=", 11) && requestCount < 16) {
            actions[requestCount] = 'p';
            requests[requestCount++] = argv[i] + 11;
        } else if (!strncmp(argv[i], "pci-early=", 10)) {
            g_pciEarlyPath = argv[i] + 10;
        } else if (!strncmp(argv[i], "pci-first=", 10)) {
            // The enable comes before the bus has a device.
            pciFirstPath = argv[i] + 10;
        } else if (!strncmp(argv[i], "connections=", 12) && requestCount < 16) {
            actions[requestCount] = 'c';
            requests[requestCount++] = argv[i] + 12;
        } else if (!strncmp(argv[i], "routes=", 7) && requestCount < 16) {
            actions[requestCount] = 'o';
            requests[requestCount++] = argv[i] + 7;
        } else if (!strcmp(argv[i], "route-past-end")) {
            g_routePastEnd = 1;
        } else if (!strncmp(argv[i], "route-timeout=", 14)) {
            g_routeTimeoutPin = (uint32_t)strtoul(argv[i] + 14, NULL, 0);
        } else if (!strcmp(argv[i], "disconnect-fails-once")) {
            g_disconnectFailsOnce = 1;
        } else if (!strcmp(argv[i], "jobs-twice")) {
            g_jobsTwice = 1;
        } else if (!strncmp(argv[i], "io-refuse=", 10)) {
            char* end;

            g_refuseIo = strtoull(argv[i] + 10, &end, 0);
            assert(*end == ':');
            g_refuseIoStatus = (oserr_t)strtoul(end + 1, NULL, 0);
        } else if (!strncmp(argv[i], "windows=", 8)) {
            TestSetWindow(argv[i] + 8);
        } else if (!strncmp(argv[i], "stop=", 5) && requestCount < 16) {
            actions[requestCount] = 's';
            requests[requestCount++] = argv[i] + 5;
        } else if (!strncmp(argv[i], "driver=", 7) && requestCount < 16) {
            actions[requestCount] = 'd';
            requests[requestCount++] = argv[i] + 7;
        } else if (!strncmp(argv[i], "release=", 8) && requestCount < 16) {
            actions[requestCount] = 'x';
            requests[requestCount++] = argv[i] + 8;
        } else if (!strncmp(argv[i], "close=", 6) && requestCount < 16) {
            actions[requestCount] = 'k';
            requests[requestCount++] = argv[i] + 6;
        } else if (!strncmp(argv[i], "lost=", 5) && requestCount < 16) {
            actions[requestCount] = 'l';
            requests[requestCount++] = argv[i] + 5;
        } else if (!strncmp(argv[i], "evaluate=", 9) && requestCount < 16) {
            actions[requestCount] = 'v';
            requests[requestCount++] = argv[i] + 9;
        } else if (!strncmp(argv[i], "fail-io=", 8)) {
            g_failIo = strtoull(argv[i] + 8, NULL, 0);
        } else if (!strcmp(argv[i], "refuse-low")) {
            g_refuseLow = 1;
        } else if (!strcmp(argv[i], "isa-default")) {
            g_isaDefault = 1;
        } else if (!strncmp(argv[i], "change-flags=", 13)) {
            g_changedFlags = (unsigned int)strtoul(argv[i] + 13, NULL, 0);
        } else if (!strncmp(argv[i], "dma-direct=", 11)) {
            g_dmaDirect = argv[i] + 11;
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
    if (pciFirstPath != NULL) {
        TestPciEnable(pciFirstPath);
    }
    AcpiBusEnumerate(&result);
    __Print("start bus %u %u\n", result.Outcome, result.Status);
    TestRunJobs();

    // A second attempt reports the result of the first one and publishes
    // nothing again.
    AcpiBusEnumerate(&result);
    __Print("again bus %u %u\n", result.Outcome, result.Status);

    for (int i = 0; i < requestCount; i++) {
        if (actions[i] == 'e') {
            __Enable(requests[i]);
        } else if (actions[i] == 'p') {
            TestPciEnable(requests[i]);
        } else if (actions[i] == 's') {
            enum DeviceStage stop = DeviceStop;
            unsigned int     takes = TestDependencyLockTakes();
            oserr_t          status;

            assert(__Registration(requests[i]) != NULL);
            status = __Control(__Registration(requests[i]), TEST_PRINCIPAL, OSIOCTLREQUEST_DEVICE_SET_STAGE,
                               &stop, sizeof(stop));
            assert(TestDependencyLockTakes() == takes + 1);
            __Print("stop %u\n", status);
        } else if (actions[i] == 'c') {
            __Connections(requests[i]);
        } else if (actions[i] == 'o') {
            __Routes(requests[i]);
        } else if (actions[i] == 'd') {
            __Driver(requests[i]);
        } else if (actions[i] == 'x') {
            __DriverRelease(requests[i]);
        } else if (actions[i] == 'k') {
            g_closeStatus = (oserr_t)strtoul(requests[i], NULL, 0);
        } else if (actions[i] == 'l') {
            __Lost(requests[i]);
        } else if (actions[i] == 'v') {
            TestEvaluate(requests[i]);
        } else {
            __Requests(requests[i]);
        }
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
