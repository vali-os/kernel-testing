#include <acpi.h>
#include <arm64/acpi.h>
#include <arm64/mmio.h>
#include <arm64/platform.h>
#include <log.h>
#include <assert.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

struct Arm64Platform g_arm64Platform;
// ACPI_TABLE_SPCR ends in the revision 4 namespace string, a flexible array,
// so the extra bytes overlay the table instead of following it in a struct.
static union {
    ACPI_TABLE_SPCR Table;
    uint8_t Bytes[sizeof(ACPI_TABLE_SPCR) + 16];
} g_fixture;

// Firmware such as QEMU still builds revision 2 tables, which end after
// UartClkFreq. sizeof(ACPI_TABLE_SPCR) is larger than that.
#define SPCR_REVISION2_LENGTH 80
_Static_assert(offsetof(ACPI_TABLE_SPCR, PreciseBaudrate) == SPCR_REVISION2_LENGTH, "revision 2 SPCR length");
static unsigned int g_queries;
static oserr_t g_tableStatus;

void LogAppendMessage(enum OSSysLogLevel level, const char* format, ...) { (void)level; (void)format; }

// The kernel's table reader keeps tables mapped for good, so nothing is
// released.
oserr_t AcpiTableFind(const char* signature, uint32_t instance, const ACPI_TABLE_HEADER** output)
{
    assert(!memcmp(signature, "SPCR", 4) && instance == 0);
    g_queries++;
    if (g_tableStatus == OS_EOK) {
        *output = &g_fixture.Table.Header;
    }
    return g_tableStatus;
}
static void __Checksum(void)
{
    uint8_t sum = 0;
    size_t i;
    g_fixture.Table.Header.Checksum = 0;
    for (i = 0; i < g_fixture.Table.Header.Length; i++) {
        sum += ((uint8_t*)&g_fixture)[i];
    }
    g_fixture.Table.Header.Checksum = (uint8_t)-sum;
}
static void __Reset(void)
{
    memset(&g_fixture, 0, sizeof(g_fixture));
    memset(&g_arm64Platform, 0, sizeof(g_arm64Platform));
    g_queries = 0;
    g_tableStatus = OS_EOK;
    memcpy(g_fixture.Table.Header.Signature, "SPCR", 4);
    g_fixture.Table.Header.Length = SPCR_REVISION2_LENGTH;
    g_fixture.Table.Header.Revision = 2;
    g_fixture.Table.InterfaceType = ACPI_DBG2_ARM_PL011;
    g_fixture.Table.SerialPort.SpaceId = ACPI_ADR_SPACE_SYSTEM_MEMORY;
    g_fixture.Table.SerialPort.BitWidth = 32;
    g_fixture.Table.SerialPort.AccessWidth = 3;
    g_fixture.Table.SerialPort.Address = 0x9000000;
    g_fixture.Table.FlowControl = 2;
    __Checksum();
}
static void __Accepted(enum Arm64UartKind kind, uint64_t minLength)
{
    assert(Arm64AcpiReadConsole(&g_arm64Platform) == OS_EOK);
    assert(g_queries == 1);
    assert(g_arm64Platform.Uart == g_fixture.Table.SerialPort.Address);
    assert(g_arm64Platform.UartKind == kind);
    assert(g_arm64Platform.UartLength == minLength);
}
static void __Rejected(void)
{
    assert(Arm64AcpiReadConsole(&g_arm64Platform) != OS_EOK);
    assert(g_queries == 1);
    assert(!g_arm64Platform.Uart && !g_arm64Platform.UartLength && g_arm64Platform.UartKind == Arm64UartPl011);
}
int main(void)
{
    assert(Arm64AcpiReadConsole(NULL) == OS_EINVALPARAMS);
    __Reset();
    __Accepted(Arm64UartPl011, ARM64_UART_REGION_MINIMUM);
    __Reset();
    g_fixture.Table.Header.Revision = 4;
    g_fixture.Table.Header.Length = sizeof(g_fixture);
    g_fixture.Table.SerialPort.AccessWidth = 0;
    g_fixture.Table.SerialPort.BitWidth = 0;
    __Checksum();
    __Accepted(Arm64UartPl011, ARM64_UART_REGION_MINIMUM);
    __Reset(); g_tableStatus = OS_ENOENT;
    assert(Arm64AcpiReadConsole(&g_arm64Platform) == OS_ENOENT);
    assert(g_queries == 1 && !g_arm64Platform.Uart);
    __Reset(); g_fixture.Table.Header.Length = sizeof(ACPI_TABLE_HEADER); __Rejected();
    __Reset(); g_fixture.Table.Header.Length = SPCR_REVISION2_LENGTH - 1; __Checksum(); __Rejected();
    __Reset(); g_fixture.Table.Header.Revision = 1; __Checksum(); __Rejected();
    __Reset(); g_fixture.Table.Header.Checksum++; __Rejected();
    __Reset(); g_fixture.Table.SerialPort.Address = 0; __Checksum(); __Rejected();
    __Reset(); g_fixture.Table.InterfaceType = 0; __Checksum(); __Rejected();
#if defined(VALI_ARM64_GENI_CONSOLE)
    // The Qualcomm GENI UART types (0x11 and 0x13, only the clock differs)
    // select the GENI backend, with the GENI register region.
    __Reset(); g_fixture.Table.InterfaceType = ACPI_DBG2_SDM845_7_372MHZ; __Checksum();
    __Accepted(Arm64UartGeni, ARM64_GENI_REGION_MINIMUM);
    __Reset(); g_fixture.Table.InterfaceType = ACPI_DBG2_SDM845_1_8432MHZ; __Checksum();
    __Accepted(Arm64UartGeni, ARM64_GENI_REGION_MINIMUM);
    // The same access size mistake as on a Snapdragon laptop's GENI console.
    __Reset(); g_fixture.Table.InterfaceType = ACPI_DBG2_SDM845_7_372MHZ;
    g_fixture.Table.SerialPort.AccessWidth = 32; __Checksum();
    __Accepted(Arm64UartGeni, ARM64_GENI_REGION_MINIMUM);
#else
    // Without VALI_ARM64_GENI_CONSOLE the GENI types are an unsupported
    // console: nothing is mapped, and the boot goes on without serial.
    __Reset(); g_fixture.Table.InterfaceType = ACPI_DBG2_SDM845_7_372MHZ; __Checksum(); __Rejected();
    __Reset(); g_fixture.Table.InterfaceType = ACPI_DBG2_SDM845_1_8432MHZ; __Checksum(); __Rejected();
#endif
    // An interface type with no backend only leaves the boot without a
    // serial console. It does not stop the boot.
    __Reset(); g_fixture.Table.InterfaceType = ACPI_DBG2_16550_COMPATIBLE; __Checksum(); __Rejected();
    __Reset(); g_fixture.Table.InterfaceType = ACPI_DBG2_ARM_SBSA_GENERIC; __Checksum(); __Rejected();
    __Reset(); g_fixture.Table.SerialPort.SpaceId = ACPI_ADR_SPACE_SYSTEM_IO; __Checksum(); __Rejected();
    __Reset(); g_fixture.Table.SerialPort.BitOffset = 1; __Checksum(); __Rejected();
    __Reset(); g_fixture.Table.SerialPort.AccessWidth = 1; __Checksum(); __Rejected();
    // Firmware that puts the bit width (32) in the access size byte is
    // accepted, but only together with a 32-bit register.
    __Reset(); g_fixture.Table.SerialPort.AccessWidth = 32; __Checksum();
    __Accepted(Arm64UartPl011, ARM64_UART_REGION_MINIMUM);
    __Reset(); g_fixture.Table.SerialPort.AccessWidth = 32; g_fixture.Table.SerialPort.BitWidth = 8; __Checksum(); __Rejected();
    __Reset(); g_fixture.Table.SerialPort.AccessWidth = 32; g_fixture.Table.SerialPort.BitWidth = 0; __Checksum(); __Rejected();
    __Reset(); g_fixture.Table.SerialPort.AccessWidth = 4; __Checksum(); __Rejected();
    __Reset(); g_fixture.Table.SerialPort.BitWidth = 8; __Checksum(); __Rejected();
    __Reset(); g_fixture.Table.SerialPort.Address++; __Checksum(); __Rejected();
    __Reset(); g_fixture.Table.FlowControl = 4; __Checksum(); __Rejected();
    puts("SPCR validation and console publication: PASS");
    return 0;
}
