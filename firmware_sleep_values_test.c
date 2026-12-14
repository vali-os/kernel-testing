// Runs the FirmwareSleepValuesSet system call (kernel/api/firmware.c) with
// the kernel's real store of the S5 values (kernel/firmware/acpi/sleep.c).
// deviced reads \_S5 from AML and hands SLP_TYPa and SLP_TYPb over once, and
// the kernel's power-off writes them to the PM1 control registers
// (docs/acpi-device-bus-design.md, D9). The capability check and the log are
// doubles. firmware_memory_test.py builds and runs it.
#include <firmware/acpi/sleep.h>
#include <capabilities.h>
#include <log.h>
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

extern oserr_t ScFirmwareSleepValuesSet(uint32_t sleepState, uint8_t sleepTypeA, uint8_t sleepTypeB);

static int          g_capability = 1;
static unsigned int g_capabilityChecks;
static unsigned int g_warnings;
static unsigned int g_errors;
static char         g_lastLine[256];

void
LogAppendMessage(enum OSSysLogLevel level, const char* format, ...)
{
    va_list arguments;

    va_start(arguments, format);
    vsnprintf(g_lastLine, sizeof(g_lastLine), format, arguments);
    va_end(arguments);
    if (level == OSSYSLOGLEVEL_WARNING) {
        g_warnings++;
    }
    if (level == OSSYSLOGLEVEL_ERROR) {
        g_errors++;
    }
}

oserr_t
CapabilityVerify(Capabilities_t capabilities)
{
    assert(capabilities == CAPABILITY_FIRMWARE_ACCESS);
    g_capabilityChecks++;
    return g_capability ? OS_EOK : OS_EPERMISSIONS;
}

// Checks that no values are stored.
static void
__CheckNoValues(void)
{
    uint8_t sleepTypeA = 0xee;
    uint8_t sleepTypeB = 0xee;

    assert(AcpiSleepValuesGet(ACPI_STATE_S5, &sleepTypeA, &sleepTypeB) == OS_ENOENT);
}

static void
__CheckValues(uint8_t expectedA, uint8_t expectedB)
{
    uint8_t sleepTypeA = 0xee;
    uint8_t sleepTypeB = 0xee;

    assert(AcpiSleepValuesGet(ACPI_STATE_S5, &sleepTypeA, &sleepTypeB) == OS_EOK);
    assert(sleepTypeA == expectedA && sleepTypeB == expectedB);
}

int
main(void)
{
    // A caller without the capability stores nothing.
    g_capability = 0;
    assert(ScFirmwareSleepValuesSet(ACPI_STATE_S5, 5, 5) == OS_EPERMISSIONS);
    assert(g_capabilityChecks == 1);
    __CheckNoValues();
    g_capability = 1;

    // Only S5 is accepted, with values that fit the 3-bit SLP_TYP field.
    // A refusal is an error line and stores nothing.
    assert(ScFirmwareSleepValuesSet(ACPI_STATE_S3, 5, 5) == OS_EINVALPARAMS);
    assert(g_errors == 1 && strstr(g_lastLine, "refused sleep state 3") != NULL);
    assert(ScFirmwareSleepValuesSet(ACPI_STATE_S5, 8, 0) == OS_EINVALPARAMS);
    assert(ScFirmwareSleepValuesSet(ACPI_STATE_S5, 0, 8) == OS_EINVALPARAMS);
    assert(g_errors == 3);
    __CheckNoValues();

    // The first valid call stores the values. The capability is checked on
    // every call.
    assert(ScFirmwareSleepValuesSet(ACPI_STATE_S5, 5, 2) == OS_EOK);
    assert(g_capabilityChecks == 5);
    __CheckValues(5, 2);

    // A second call, as a restarted deviced would make, is refused with a
    // warning, and the first values stay.
    assert(ScFirmwareSleepValuesSet(ACPI_STATE_S5, 1, 1) == OS_EEXISTS);
    assert(g_warnings == 1 && strstr(g_lastLine, "set already") != NULL);
    assert(g_errors == 3);
    __CheckValues(5, 2);

    // Without the capability a later call is refused before the store.
    g_capability = 0;
    assert(ScFirmwareSleepValuesSet(ACPI_STATE_S5, 1, 1) == OS_EPERMISSIONS);
    __CheckValues(5, 2);

    puts("Firmware sleep values: capability, S5 only, SLP_TYP range, stored once: PASS");
    return 0;
}
