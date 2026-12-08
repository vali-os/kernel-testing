// Builds the production pci-config.c against a fake page mapper. The same
// test runs as an x86 build (pci-config) and as an AArch64 build
// (pci-config-arm64). Every architecture must map configuration space the
// same way, and only x86 may fall back to the legacy configuration ports.
//
// With TEST_DEVICED it builds deviced's copy instead
// (services/deviced/firmware/acpi/pci-config.c, pci-config-deviced), which
// registers and maps each configuration page as device I/O. The cases are
// the same. Only the steps of an access differ: C create, A acquire, R read
// or W write, L release, D destroy.
#ifdef TEST_DEVICED
#ifndef PCI_CONFIG_SOURCE
#define PCI_CONFIG_SOURCE "../../services/deviced/firmware/acpi/pci-config.c"
#endif
#include PCI_CONFIG_SOURCE
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t g_registers[1024];
static uint64_t g_physical;
static unsigned int g_maps;
static unsigned int g_unmaps;
static unsigned int g_legacy;
static unsigned int g_errors;
static int g_failMap;
static int g_failUnmap;
static int g_busy;
static char g_steps[16];
static struct { ACPI_TABLE_MCFG Table; ACPI_MCFG_ALLOCATION Entry; } g_table;

static void
__TestStep(char step)
{
    size_t length = strlen(g_steps);

    assert(length < sizeof(g_steps) - 1);
    g_steps[length] = step;
    g_steps[length + 1] = 0;
}

void OSSysLogWrite(enum OSSysLogLevel level, const char* format, ...)
{
    if ((level == OSSYSLOGLEVEL_ERROR || level == OSSYSLOGLEVEL_WARNING) && strstr(format, "ACPI PCI:") == format) {
        g_errors++;
    }
}
const char* AcpiFormatException(ACPI_STATUS status) { (void)status; return "error"; }
ACPI_STATUS AcpiGetTable(char* signature, UINT32 instance, ACPI_TABLE_HEADER** out)
{
    assert(0 && "the test sets the MCFG itself");
    return AE_ERROR;
}
void AcpiPutTable(ACPI_TABLE_HEADER* table) { (void)table; }
oserr_t DeviceIoCreateMemory(DeviceIo_t* io, uintptr_t physical, size_t length)
{
    __TestStep('C');
    assert(length == 4096 && !(physical & 0xfff));
    memset(io, 0, sizeof(*io));
    if (g_busy) return OS_EBUSY;
    io->Type = DeviceIoMemoryBased;
    io->Access.Memory.PhysicalBase = physical;
    io->Access.Memory.Length = length;
    g_physical = physical;
    return OS_EOK;
}
oserr_t DeviceIoAcquire(DeviceIo_t* io)
{
    __TestStep('A');
    if (g_failMap) return OS_EOOM;
    io->Access.Memory.VirtualBase = (uintptr_t)g_registers; g_maps++;
    return OS_EOK;
}
size_t DeviceIoRead(DeviceIo_t* io, size_t offset, size_t length)
{
    size_t value = 0;

    __TestStep('R');
    assert(io->Access.Memory.VirtualBase == (uintptr_t)g_registers && offset + length <= 4096);
    memcpy(&value, (uint8_t*)g_registers + offset, length);
    return value;
}
oserr_t DeviceIoWrite(DeviceIo_t* io, size_t offset, size_t value, size_t length)
{
    __TestStep('W');
    assert(io->Access.Memory.VirtualBase == (uintptr_t)g_registers && offset + length <= 4096);
    memcpy((uint8_t*)g_registers + offset, &value, length);
    return OS_EOK;
}
oserr_t DeviceIoRelease(DeviceIo_t* io)
{
    __TestStep('L');
    io->Access.Memory.VirtualBase = 0; g_unmaps++;
    return g_failUnmap ? OS_EUNKNOWN : OS_EOK;
}
oserr_t DeviceIoDestroy(DeviceIo_t* io) { (void)io; __TestStep('D'); return OS_EOK; }

static void
__CheckAccess(ACPI_PCI_ID* id, UINT32 reg, UINT64* value, UINT32 width, int write,
              ACPI_STATUS expected, const char* steps)
{
    g_steps[0] = 0;
    assert(AcpiPciConfig(id, reg, value, width, write) == expected);
    assert(strcmp(g_steps, steps) == 0);
}

int main(void)
{
    ACPI_PCI_ID id = { .Segment = 7, .Bus = 32, .Device = 3, .Function = 2 };
    UINT64 value = 0;
    g_table.Table.Header.Length = sizeof(g_table);
    g_table.Entry = (ACPI_MCFG_ALLOCATION) { .Address = 0x80000000, .PciSegment = 7, .StartBusNumber = 32, .EndBusNumber = 63 };
    g_pciMcfg = &g_table.Table.Header; g_pciMcfgState = __McfgValid; g_registers[4] = 0x12345678;

    // Each access registers, maps, accesses, releases and destroys the page.
    __CheckAccess(&id, 16, &value, 32, 0, AE_OK, "CARLD");
    assert(value == 0x12345678);
    assert(g_physical == 0x8201a000 && g_maps == 1 && g_unmaps == 1 && !g_legacy);
    value = 0xaabb;
    __CheckAccess(&id, 18, &value, 16, 1, AE_OK, "CAWLD");
    assert(g_registers[4] == 0xaabb5678);
    __CheckAccess(&id, 17, &value, 8, 0, AE_OK, "CARLD");
    assert(value == 0x56);
    assert(g_maps == 3 && g_unmaps == 3 && !g_errors);
    assert(AcpiPciConfig(&id,17,&value,16,0) == AE_BAD_PARAMETER);
    assert(AcpiPciConfig(&id,4095,&value,32,0) == AE_BAD_PARAMETER);
    assert(AcpiPciConfig(&id,4096,&value,8,0) == AE_BAD_PARAMETER);
    assert(AcpiPciConfig(&id,0,&value,64,0) == AE_BAD_PARAMETER);
    id.Device = 32; assert(AcpiPciConfig(&id,0,&value,32,0) == AE_BAD_PARAMETER); id.Device = 3;
    id.Function = 8; assert(AcpiPciConfig(&id,0,&value,32,0) == AE_BAD_PARAMETER); id.Function = 2;
    id.Bus = 64; assert(AcpiPciConfig(&id,0,&value,32,0) == AE_NOT_EXIST); id.Bus = 32;
    g_errors = 0;

    // A page that a PCI host holds is refused with a warning, untouched.
    g_busy = 1;
    __CheckAccess(&id, 0, &value, 32, 0, AE_NO_MEMORY, "C");
    assert(g_errors == 1);
    g_busy = 0;

    // A refused mapping is logged, and the registration is removed.
    g_failMap = 1;
    __CheckAccess(&id, 0, &value, 32, 0, AE_NO_MEMORY, "CAD");
    assert(g_errors == 2);
    g_failMap = 0;

    // A failed release is logged and reported.
    g_failUnmap = 1;
    __CheckAccess(&id, 0, &value, 32, 0, AE_ERROR, "CARLD");
    assert(g_errors == 3);
    g_failUnmap = 0;

    // Segment 0 without an MCFG entry: deviced has no legacy ports.
    id.Segment = 0;
    __CheckAccess(&id, 0, &value, 32, 0, AE_NOT_EXIST, "");
    assert(AcpiPciConfig(&id,256,&value,32,0) == AE_NOT_EXIST);
    g_pciMcfgState = __McfgInvalid; assert(AcpiPciConfig(&id,0,&value,32,0) == AE_BAD_DATA);
    assert(g_legacy == 0);
    assert(g_maps == g_unmaps); puts("AML PCI_Config in deviced: segment, width, bounds and device I/O lifecycle: PASS");
    return 0;
}
#else
#include <os/barrier.h>

// Count the barriers of pci-config.c. barrier.h has already been included,
// so the source sees this definition of mb().
static void __TestBarrier(void);
#undef mb
#define mb() __TestBarrier()

#ifndef PCI_CONFIG_SOURCE
#define PCI_CONFIG_SOURCE "../../kernel/acpi/pci-config.c"
#endif
#include PCI_CONFIG_SOURCE
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// The flags every configuration mapping must reach MemorySpaceMap with.
#define TEST_CONFIG_FLAGS (MAPPING_COMMIT | MAPPING_NOCACHE | MAPPING_DEVICE | MAPPING_PERSISTENT)

static uint32_t g_registers[1024];
static uint64_t g_physical;
static unsigned int g_maps;
static unsigned int g_unmaps;
static unsigned int g_legacy;
static unsigned int g_errors;
static int g_failMap;
static int g_failUnmap;
// One letter per step of an access: M map, B barrier, U unmap, L legacy port.
static char g_steps[16];
static struct { ACPI_TABLE_MCFG Table; ACPI_MCFG_ALLOCATION Entry; } g_table;

static void
__TestStep(char step)
{
    size_t length = strlen(g_steps);

    assert(length < sizeof(g_steps) - 1);
    g_steps[length] = step;
    g_steps[length + 1] = 0;
}

static void __TestBarrier(void) { __TestStep('B'); }

void LogAppendMessage(enum OSSysLogLevel level, const char* format, ...)
{
    if (level == OSSYSLOGLEVEL_ERROR && strstr(format, "ACPI PCI:") == format) {
        g_errors++;
    }
}

MemorySpace_t* GetDomainMemorySpace(void) { return (void*)1; }
oserr_t MemorySpaceMap(MemorySpace_t* space, struct MemorySpaceMapOptions* options, vaddr_t* out)
{
    __TestStep('M');
    if (g_failMap) return OS_EOOM;
    assert(options->Length == 4096);
    assert(options->Flags == TEST_CONFIG_FLAGS);
    assert(options->PlacementFlags == (MAPPING_PHYSICAL_CONTIGUOUS | MAPPING_VIRTUAL_GLOBAL));
    g_physical = options->PhysicalStart; g_maps++; *out = (uintptr_t)g_registers; return OS_EOK;
}
oserr_t MemorySpaceUnmap(MemorySpace_t* space, vaddr_t mapping, size_t length)
{
    __TestStep('U');
    assert(mapping == (uintptr_t)g_registers && length == 4096); g_unmaps++;
    return g_failUnmap ? OS_EUNKNOWN : OS_EOK;
}
oserr_t ReadDirectPci(unsigned int bus, unsigned int slot, unsigned int function, unsigned int reg, size_t width, size_t* value)
{
    __TestStep('L'); g_legacy++; *value = 0xabcd; return OS_EOK;
}
oserr_t WriteDirectPci(unsigned int bus, unsigned int slot, unsigned int function, unsigned int reg, size_t width, size_t value)
{
    __TestStep('L'); g_legacy++; return OS_EOK;
}

// Runs one access and checks the steps it took and its result.
static void
__CheckAccess(ACPI_PCI_ID* id, UINT32 reg, UINT64* value, UINT32 width, int write,
              ACPI_STATUS expected, const char* steps)
{
    g_steps[0] = 0;
    assert(AcpiPciConfig(id, reg, value, width, write) == expected);
    assert(strcmp(g_steps, steps) == 0);
}

int main(void)
{
    ACPI_PCI_ID id = { .Segment = 7, .Bus = 32, .Device = 3, .Function = 2 };
    UINT64 value = 0;
    g_table.Table.Header.Length = sizeof(g_table);
    g_table.Entry = (ACPI_MCFG_ALLOCATION) { .Address = 0x80000000, .PciSegment = 7, .StartBusNumber = 32, .EndBusNumber = 63 };
    g_pciMcfg = &g_table.Table.Header; g_registers[4] = 0x12345678;

    // Each access maps the page once, has a barrier on each side and unmaps
    // the page once.
    __CheckAccess(&id, 16, &value, 32, 0, AE_OK, "MBBU");
    assert(value == 0x12345678);
    assert(g_physical == 0x8201a000 && g_maps == 1 && g_unmaps == 1 && !g_legacy);
    value = 0xaabb;
    __CheckAccess(&id, 18, &value, 16, 1, AE_OK, "MBBU");
    assert(g_registers[4] == 0xaabb5678);
    __CheckAccess(&id, 17, &value, 8, 0, AE_OK, "MBBU");
    assert(value == 0x56);
    assert(g_maps == 3 && g_unmaps == 3 && !g_errors);
    assert(AcpiPciConfig(&id,17,&value,16,0) == AE_BAD_PARAMETER);
    assert(AcpiPciConfig(&id,4095,&value,32,0) == AE_BAD_PARAMETER);
    assert(AcpiPciConfig(&id,4096,&value,8,0) == AE_BAD_PARAMETER);
    assert(AcpiPciConfig(&id,0,&value,64,0) == AE_BAD_PARAMETER);
    id.Device = 32; assert(AcpiPciConfig(&id,0,&value,32,0) == AE_BAD_PARAMETER); id.Device = 3;
    id.Function = 8; assert(AcpiPciConfig(&id,0,&value,32,0) == AE_BAD_PARAMETER); id.Function = 2;
    id.Bus = 64; assert(AcpiPciConfig(&id,0,&value,32,0) == AE_NOT_EXIST); id.Bus = 32;

    // A refused mapping is logged, and nothing is accessed or unmapped.
    g_failMap = 1;
    __CheckAccess(&id, 0, &value, 32, 0, AE_NO_MEMORY, "M");
    assert(g_errors == 1);
    g_failMap = 0;

    // A failed unmap is logged and reported.
    g_failUnmap = 1;
    __CheckAccess(&id, 0, &value, 32, 0, AE_ERROR, "MBBU");
    assert(g_errors == 2);
    g_failUnmap = 0;

    // Segment 0 without an MCFG entry. Only x86 has the legacy ports.
    id.Segment = 0;
#if defined(__i386__) || defined(__amd64__)
    __CheckAccess(&id, 0, &value, 32, 0, AE_OK, "L");
    assert(g_legacy == 1 && value == 0xabcd);
#else
    __CheckAccess(&id, 0, &value, 32, 0, AE_NOT_EXIST, "");
    assert(g_legacy == 0);
#endif
    assert(AcpiPciConfig(&id,256,&value,32,0) == AE_NOT_EXIST);
    g_pciMcfgInvalid = 1; assert(AcpiPciConfig(&id,0,&value,32,0) == AE_BAD_DATA);
    assert(g_legacy <= 1);
    assert(g_maps == g_unmaps); puts("AML PCI_Config segment, width, bounds and mapping lifecycle: PASS"); return 0;
}
#endif //TEST_DEVICED
