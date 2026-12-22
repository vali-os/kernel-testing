// Builds deviced's PCI configuration access for AML
// (services/deviced/firmware/acpi/pci-config.c), as pci-config-deviced for
// AArch64 and pci-config-deviced-x86. It first asks the registered PCI host
// of the bus (PciConfigRead, PciConfigWrite, faked here: step H). Without a
// host it registers and maps each configuration page as device I/O, and on
// x86 it uses the legacy ports where the MCFG does not reach. The steps of
// an access: H through the host, C create a page, P create the ports,
// A acquire, R read or W write, L release, D destroy.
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
static unsigned int g_errors;
static int g_failMap;
static int g_failUnmap;
static int g_busy;
static char g_steps[16];
static struct { ACPI_TABLE_MCFG Table; ACPI_MCFG_ALLOCATION Entry; } g_table;

// The answer of the fake host. OS_ENOENT means no host covers the bus.
static oserr_t g_hostAnswer = OS_ENOENT;
static size_t  g_hostValue;
static struct {
    unsigned int Segment, Bus, Slot, Function;
    size_t       Register, Width, Value;
} g_hostAccess;

// What AcpiNamespaceLoadAbandoned answers: 1 once the caller of the
// namespace load gave up.
static int g_loadAbandoned;

// The ports: the address last written to 0xCF8, and whether they are
// registered and acquired.
static uint32_t g_portAddress;
static int      g_portsRegistered;
static int      g_portsAcquired;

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

static oserr_t
__HostAccess(unsigned int segment, unsigned int bus, unsigned int slot, unsigned int function,
             size_t reg, size_t width, size_t value)
{
    __TestStep('H');
    g_hostAccess.Segment = segment;
    g_hostAccess.Bus = bus;
    g_hostAccess.Slot = slot;
    g_hostAccess.Function = function;
    g_hostAccess.Register = reg;
    g_hostAccess.Width = width;
    g_hostAccess.Value = value;
    return g_hostAnswer;
}
oserr_t PciConfigRead(unsigned int segment, unsigned int bus, unsigned int slot, unsigned int function,
                      size_t reg, size_t width, size_t* valueOut)
{
    oserr_t status = __HostAccess(segment, bus, slot, function, reg, width, 0);

    if (status == OS_EOK) {
        *valueOut = g_hostValue;
    }
    return status;
}
oserr_t PciConfigWrite(unsigned int segment, unsigned int bus, unsigned int slot, unsigned int function,
                       size_t reg, size_t width, size_t value)
{
    return __HostAccess(segment, bus, slot, function, reg, width, value);
}

int AcpiNamespaceLoadAbandoned(void)
{
    return g_loadAbandoned;
}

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
oserr_t DeviceIoCreatePort(DeviceIo_t* io, uint16_t port, size_t length)
{
    __TestStep('P');
    assert(port == 0xCF8 && length == 8 && !g_portsRegistered);
    memset(io, 0, sizeof(*io));
    if (g_busy) return OS_EBUSY;
    io->Type = DeviceIoPortBased;
    io->Access.Port.Base = port;
    io->Access.Port.Length = length;
    g_portsRegistered = 1;
    return OS_EOK;
}
oserr_t DeviceIoAcquire(DeviceIo_t* io)
{
    __TestStep('A');
    if (g_failMap) return OS_EOOM;
    if (io->Type == DeviceIoPortBased) {
        g_portsAcquired = 1;
        return OS_EOK;
    }
    io->Access.Memory.VirtualBase = (uintptr_t)g_registers; g_maps++;
    return OS_EOK;
}
// The register a port access reaches: the aligned register of the address
// in 0xCF8, plus the byte lane of the data port. The fake function holds the
// test registers whatever the address names.
static uint8_t*
__PortTarget(size_t offset, size_t length)
{
    assert(g_portsAcquired && (g_portAddress & 0x80000000U));
    assert(offset >= 4 && offset + length <= 8);
    return (uint8_t*)g_registers + (g_portAddress & 0xfc) + (offset - 4);
}
size_t DeviceIoRead(DeviceIo_t* io, size_t offset, size_t length)
{
    size_t value = 0;

    __TestStep('R');
    if (io->Type == DeviceIoPortBased) {
        memcpy(&value, __PortTarget(offset, length), length);
        return value;
    }
    assert(io->Access.Memory.VirtualBase == (uintptr_t)g_registers && offset + length <= 4096);
    memcpy(&value, (uint8_t*)g_registers + offset, length);
    return value;
}
oserr_t DeviceIoWrite(DeviceIo_t* io, size_t offset, size_t value, size_t length)
{
    __TestStep('W');
    if (io->Type == DeviceIoPortBased) {
        if (offset == 0) {
            assert(length == 4 && g_portsAcquired);
            g_portAddress = (uint32_t)value;
            return OS_EOK;
        }
        memcpy(__PortTarget(offset, length), &value, length);
        return OS_EOK;
    }
    assert(io->Access.Memory.VirtualBase == (uintptr_t)g_registers && offset + length <= 4096);
    memcpy((uint8_t*)g_registers + offset, &value, length);
    return OS_EOK;
}
oserr_t DeviceIoRelease(DeviceIo_t* io)
{
    __TestStep('L');
    if (io->Type == DeviceIoPortBased) {
        g_portsAcquired = 0;
        return g_failUnmap ? OS_EUNKNOWN : OS_EOK;
    }
    io->Access.Memory.VirtualBase = 0; g_unmaps++;
    return g_failUnmap ? OS_EUNKNOWN : OS_EOK;
}
oserr_t DeviceIoDestroy(DeviceIo_t* io)
{
    __TestStep('D');
    if (io->Type == DeviceIoPortBased) {
        // A range that is still acquired would stay registered.
        assert(!g_portsAcquired);
        g_portsRegistered = 0;
    }
    return OS_EOK;
}

static void
__CheckAccess(ACPI_PCI_ID* id, UINT32 reg, UINT64* value, UINT32 width, int write,
              ACPI_STATUS expected, const char* steps)
{
    ACPI_STATUS status;

    g_steps[0] = 0;
    status = AcpiPciConfig(id, reg, value, width, write);
    if (status != expected || strcmp(g_steps, steps) != 0) {
        printf("register 0x%x: status 0x%x steps \"%s\", expected 0x%x \"%s\"\n", reg, status, g_steps,
               expected, steps);
        fflush(stdout);
    }
    assert(status == expected);
    assert(strcmp(g_steps, steps) == 0);
}

// The host of the bus does the access, with the address and the width in
// bytes, and nothing is registered. Its refusals become ACPICA errors with
// one log line each.
static void
__TestHost(void)
{
    ACPI_PCI_ID id = { .Segment = 7, .Bus = 40, .Device = 3, .Function = 2 };
    UINT64 value = 0;

    g_errors = 0;
    g_hostAnswer = OS_EOK;
    g_hostValue = 0x8086;
    __CheckAccess(&id, 0x2, &value, 16, 0, AE_OK, "H");
    assert(value == 0x8086);
    assert(g_hostAccess.Segment == 7 && g_hostAccess.Bus == 40 && g_hostAccess.Slot == 3);
    assert(g_hostAccess.Function == 2 && g_hostAccess.Register == 2 && g_hostAccess.Width == 2);
    value = 0x5a;
    __CheckAccess(&id, 0x41, &value, 8, 1, AE_OK, "H");
    assert(g_hostAccess.Register == 0x41 && g_hostAccess.Width == 1 && g_hostAccess.Value == 0x5a);
    assert(g_errors == 0);

    // A register the host can't reach, such as one above 255 on the legacy
    // ports, is refused and not cut off.
    value = 0x1234;
    g_hostAnswer = OS_ENOTSUPPORTED;
    __CheckAccess(&id, 0x100, &value, 32, 0, AE_NOT_EXIST, "H");
    assert(value == 0x1234 && g_errors == 1);
    g_hostAnswer = OS_EINVALPARAMS;
    __CheckAccess(&id, 0x100, &value, 32, 0, AE_BAD_PARAMETER, "H");
    assert(g_errors == 2);
    g_hostAnswer = OS_EUNKNOWN;
    __CheckAccess(&id, 0x100, &value, 32, 1, AE_ERROR, "H");
    assert(g_errors == 3);
    g_hostAnswer = OS_ENOENT;
    g_errors = 0;
    puts("AML PCI_Config in deviced: through the registered host, refusals logged: PASS");
}

// After the caller of the namespace load gave up, nothing is accessed: not
// the host, not a page, not the ports. Only the first refusal is logged.
static void
__TestAbandonedLoad(void)
{
    ACPI_PCI_ID id = { .Segment = 7, .Bus = 32, .Device = 3, .Function = 2 };
    UINT64 value = 0x1234;

    g_errors = 0;
    g_loadAbandoned = 1;
    __CheckAccess(&id, 16, &value, 32, 0, AE_ACCESS, "");
    __CheckAccess(&id, 16, &value, 32, 1, AE_ACCESS, "");
    id.Segment = 0;
    __CheckAccess(&id, 0x60, &value, 32, 0, AE_ACCESS, "");
    assert(value == 0x1234 && g_errors == 1);
    g_loadAbandoned = 0;
    g_errors = 0;
    puts("AML PCI_Config in deviced: refused after the namespace load was abandoned: PASS");
}

#if defined(__i386__) || defined(__amd64__)
// x86 without an MCFG entry: segment 0 goes through the ports, one
// registration per access, with the kernel's address format and the byte
// lane of the data port. A register above 255 and another segment are not
// covered.
static void
__TestPorts(void)
{
    ACPI_PCI_ID id = { .Segment = 0, .Bus = 5, .Device = 31, .Function = 7 };
    UINT64 value = 0;

    g_pciMcfgState = __McfgAbsent;
    g_errors = 0;
    g_registers[0x60 / 4] = 0x0b0a0908;
    __CheckAccess(&id, 0x60, &value, 32, 0, AE_OK, "HPAWRLD");
    assert(value == 0x0b0a0908);
    assert(g_portAddress == (0x80000000U | (5 << 16) | (31 << 11) | (7 << 8) | 0x60));
    __CheckAccess(&id, 0x62, &value, 8, 0, AE_OK, "HPAWRLD");
    assert(value == 0x0a && g_portAddress == (0x80000000U | (5 << 16) | (31 << 11) | (7 << 8) | 0x60));
    __CheckAccess(&id, 0x63, &value, 8, 0, AE_OK, "HPAWRLD");
    assert(value == 0x0b);
    __CheckAccess(&id, 0x62, &value, 16, 0, AE_OK, "HPAWRLD");
    assert(value == 0x0b0a);
    value = 0x80;
    __CheckAccess(&id, 0x61, &value, 8, 1, AE_OK, "HPAWWLD");
    assert(g_registers[0x60 / 4] == 0x0b0a8008);
    __CheckAccess(&id, 0xfc, &value, 32, 0, AE_OK, "HPAWRLD");
    assert(!g_portsRegistered && !g_portsAcquired && g_errors == 0);

    // Not reachable through the ports: nothing is registered.
    __CheckAccess(&id, 0x100, &value, 32, 0, AE_NOT_EXIST, "H");
    __CheckAccess(&id, 0xfe, &value, 32, 0, AE_BAD_PARAMETER, "");
    id.Segment = 1;
    __CheckAccess(&id, 0x60, &value, 32, 0, AE_NOT_EXIST, "H");
    assert(g_errors == 2);
    id.Segment = 0;

    // Refusals are logged and leave nothing registered.
    g_busy = 1;
    __CheckAccess(&id, 0x60, &value, 32, 0, AE_ACCESS, "HP");
    g_busy = 0;
    g_failMap = 1;
    __CheckAccess(&id, 0x60, &value, 32, 0, AE_ACCESS, "HPAD");
    g_failMap = 0;
    g_failUnmap = 1;
    __CheckAccess(&id, 0x60, &value, 32, 0, AE_ERROR, "HPAWRLD");
    g_failUnmap = 0;
    assert(g_errors == 5 && !g_portsRegistered);
    g_pciMcfgState = __McfgValid;
    puts("AML PCI_Config in deviced: legacy ports per access, address format, byte lanes and limits: PASS");
}
#endif

int main(void)
{
    ACPI_PCI_ID id = { .Segment = 7, .Bus = 32, .Device = 3, .Function = 2 };
    UINT64 value = 0;
    g_table.Table.Header.Length = sizeof(g_table);
    g_table.Entry = (ACPI_MCFG_ALLOCATION) { .Address = 0x80000000, .PciSegment = 7, .StartBusNumber = 32, .EndBusNumber = 63 };
    g_pciMcfg = &g_table.Table.Header; g_pciMcfgState = __McfgValid; g_registers[4] = 0x12345678;

    // Without a host, each access asks the host, then registers, maps,
    // accesses, releases and destroys the page.
    __CheckAccess(&id, 16, &value, 32, 0, AE_OK, "HCARLD");
    assert(value == 0x12345678);
    assert(g_physical == 0x8201a000 && g_maps == 1 && g_unmaps == 1);
    value = 0xaabb;
    __CheckAccess(&id, 18, &value, 16, 1, AE_OK, "HCAWLD");
    assert(g_registers[4] == 0xaabb5678);
    __CheckAccess(&id, 17, &value, 8, 0, AE_OK, "HCARLD");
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

    // A page someone else holds is refused with a warning, untouched.
    g_busy = 1;
    __CheckAccess(&id, 0, &value, 32, 0, AE_NO_MEMORY, "HC");
    assert(g_errors == 1);
    g_busy = 0;

    // A refused mapping is logged, and the registration is removed.
    g_failMap = 1;
    __CheckAccess(&id, 0, &value, 32, 0, AE_NO_MEMORY, "HCAD");
    assert(g_errors == 2);
    g_failMap = 0;

    // A failed release is logged and reported.
    g_failUnmap = 1;
    __CheckAccess(&id, 0, &value, 32, 0, AE_ERROR, "HCARLD");
    assert(g_errors == 3);
    g_failUnmap = 0;

    // An invalid MCFG answers bad data, with one line.
    g_pciMcfgState = __McfgInvalid;
    __CheckAccess(&id, 0, &value, 32, 0, AE_BAD_DATA, "H");
    assert(g_errors == 4);
    g_pciMcfgState = __McfgValid;
    assert(g_maps == g_unmaps);
    puts("AML PCI_Config in deviced: segment, width, bounds and device I/O lifecycle: PASS");

    __TestHost();
    __TestAbandonedLoad();
#if defined(__i386__) || defined(__amd64__)
    __TestPorts();
#else
    // Segment 0 without an MCFG entry: AArch64 has no legacy ports.
    id.Segment = 0;
    g_errors = 0;
    __CheckAccess(&id, 0, &value, 32, 0, AE_NOT_EXIST, "H");
    __CheckAccess(&id, 0x100, &value, 32, 0, AE_NOT_EXIST, "H");
    assert(g_errors == 2);
    puts("AML PCI_Config in deviced: no ports outside x86: PASS");
#endif
    return 0;
}
