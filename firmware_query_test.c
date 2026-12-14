// Runs FirmwareQuery and FirmwareLocate (kernel/firmware/firmware.c) with a fake
// kernel table reader and no Device Tree. deviced starts its own ACPICA table
// manager from the RSDP address in the answer, so the address must be the
// one the kernel's table reader found. The FADT values come from the reader's
// FADT copy, and a table lookup keeps the instance number as it is.
#include <firmware/acpi/acpi.h>
#include <firmware/acpi/tables.h>
#include <firmware/dt/devicetree.h>
#include <firmware/firmware.h>
#include <log.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int               g_acpiAvailable = 1;
static uint64_t          g_rsdp = 0xd6ed3018;
static oserr_t           g_fadtStatus = OS_EOK;
static ACPI_TABLE_FADT   g_fadt;
static ACPI_TABLE_HEADER g_ssdt;
static uint32_t          g_lastInstance;
static unsigned int      g_errors;

void
LogAppendMessage(
    enum OSSysLogLevel level,
    const char*        format,
    ...)
{
    (void)format;
    if (level == OSSYSLOGLEVEL_ERROR) {
        g_errors++;
    }
}

int
AcpiAvailable(void)
{
    return g_acpiAvailable ? ACPI_AVAILABLE : ACPI_NOT_AVAILABLE;
}

oserr_t
AcpiTableGetRootPointer(
    uint64_t* physicalOut)
{
    *physicalOut = g_rsdp;
    return OS_EOK;
}

oserr_t
AcpiTableGetFadt(
    const ACPI_TABLE_FADT** fadtOut)
{
    if (g_fadtStatus == OS_EOK) {
        *fadtOut = &g_fadt;
    }
    return g_fadtStatus;
}

// Only the second SSDT exists. The instance must reach the reader unchanged.
oserr_t
AcpiTableFind(
    const char*               signature,
    uint32_t                  instance,
    const ACPI_TABLE_HEADER** tableOut)
{
    g_lastInstance = instance;
    if (memcmp(signature, "SSDT", 4) || instance != 1) {
        return OS_ENOENT;
    }
    *tableOut = &g_ssdt;
    return OS_EOK;
}

const DeviceTree_t*
DeviceTreeGet(void)
{
    return NULL;
}

int
main(void)
{
    OSFirmwareInfo_t     info;
    OSFirmwareTableKey_t key = { .Source = OSFIRMWARE_ACPI, .Signature = { 'S', 'S', 'D', 'T' } };
    OSFirmwareTable_t    table;
    const void*          data = NULL;

    g_fadt.Header.Revision = 6;
    g_fadt.MinorRevision = 3;
    g_fadt.ArmBootFlags = 3;
    g_fadt.BootFlags = 0x20;
    g_fadt.Century = 0x32;
    memset(&info, 0xA5, sizeof(info));
    assert(FirmwareQuery(&info) == OS_EOK);
    assert(info.Available == OSFIRMWARE_ACPI && info.Primary == OSFIRMWARE_ACPI);
    assert(info.Acpi.Revision == 0x63 && info.Acpi.ArmBootFlags == 3);
    assert(info.Acpi.IaBootFlags == 0x20 && info.Acpi.Century == 0x32);
    assert(info.Acpi.RsdpAddress == 0xd6ed3018);

    // A 64-bit address is passed on whole.
    g_rsdp = 0x8800000018ULL;
    assert(FirmwareQuery(&info) == OS_EOK && info.Acpi.RsdpAddress == 0x8800000018ULL);

    // Without an FADT the FADT values are zero, and ACPI is still there.
    g_fadtStatus = OS_ENOENT;
    memset(&info, 0xA5, sizeof(info));
    assert(FirmwareQuery(&info) == OS_EOK);
    assert(info.Available == OSFIRMWARE_ACPI && info.Acpi.Revision == 0 && info.Acpi.Century == 0);
    assert(info.Acpi.IaBootFlags == 0 && info.Acpi.ArmBootFlags == 0);
    assert(info.Acpi.RsdpAddress == 0x8800000018ULL && g_errors == 0);
    g_fadtStatus = OS_EOK;

    // Table instances count from 0 in the system call and in the reader.
    g_ssdt.Length = 0x1234;
    g_ssdt.Revision = 2;
    key.Instance = 1;
    assert(FirmwareLocate(&key, &data, &table) == OS_EOK);
    assert(data == &g_ssdt && table.Length == 0x1234 && table.Revision == 2 && g_lastInstance == 1);
    key.Instance = 0;
    assert(FirmwareLocate(&key, &data, &table) == OS_ENOENT && g_lastInstance == 0);

    // Without ACPI the address is zero, and no table is found.
    g_acpiAvailable = 0;
    memset(&info, 0xA5, sizeof(info));
    assert(FirmwareQuery(&info) == OS_EOK);
    assert(info.Available == OSFIRMWARE_NONE && info.Acpi.RsdpAddress == 0);
    key.Instance = 1;
    assert(FirmwareLocate(&key, &data, &table) == OS_ENOENT);
    puts("FirmwareQuery and FirmwareLocate: RSDP address and FADT copy passed on, instances kept: PASS");
    return 0;
}
