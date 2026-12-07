// Runs FirmwareQuery (kernel/firmware.c) with fake ACPI and Device Tree
// state. deviced starts its own ACPICA table manager from the RSDP address
// in the answer, so the address must be the one the kernel's OS layer finds.
#include <acpiinterface.h>
#include <devicetree.h>
#include <firmware.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int                   g_acpiAvailable = 1;
static ACPI_PHYSICAL_ADDRESS g_rsdp = 0xd6ed3018;

ACPI_TABLE_FADT AcpiGbl_FADT;

int
AcpiAvailable(void)
{
    return g_acpiAvailable ? 1 : ACPI_NOT_AVAILABLE;
}

ACPI_PHYSICAL_ADDRESS
AcpiOsGetRootPointer(void)
{
    return g_rsdp;
}

// FirmwareLocate is not tested here.
ACPI_STATUS
AcpiGetTable(char* signature, UINT32 instance, ACPI_TABLE_HEADER** table)
{
    (void)signature;
    (void)instance;
    (void)table;
    abort();
}

const DeviceTree_t*
DeviceTreeGet(void)
{
    return NULL;
}

int
main(void)
{
    OSFirmwareInfo_t info;

    AcpiGbl_FADT.Header.Revision = 6;
    AcpiGbl_FADT.MinorRevision = 3;
    AcpiGbl_FADT.ArmBootFlags = 3;
    memset(&info, 0xA5, sizeof(info));
    assert(FirmwareQuery(&info) == OS_EOK);
    assert(info.Available == OSFIRMWARE_ACPI && info.Primary == OSFIRMWARE_ACPI);
    assert(info.Acpi.Revision == 0x63 && info.Acpi.ArmBootFlags == 3);
    assert(info.Acpi.RsdpAddress == 0xd6ed3018);

    // A 64-bit address is passed on whole.
    g_rsdp = 0x8800000018ULL;
    assert(FirmwareQuery(&info) == OS_EOK && info.Acpi.RsdpAddress == 0x8800000018ULL);

    // Without ACPI the address is zero.
    g_acpiAvailable = 0;
    memset(&info, 0xA5, sizeof(info));
    assert(FirmwareQuery(&info) == OS_EOK);
    assert(info.Available == OSFIRMWARE_NONE && info.Acpi.RsdpAddress == 0);
    puts("FirmwareQuery: RSDP address passed on, zero without ACPI: PASS");
    return 0;
}
