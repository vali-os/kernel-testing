/* Read the date from fake CMOS registers with the production RTC driver
 * (kernel/arch/x86/components/cmos.c), and check the SystemTime_t it gives:
 * the month counts from 0, and the day of the month from 1, as the RTC gives
 * it. kernel/components/timer.c turns that into seconds since 2000, which
 * timer_clock_test.c checks. */
#define LIBC_KERNEL
#ifndef CMOS_SOURCE
#define CMOS_SOURCE "../kernel/arch/x86/components/cmos.c"
#endif
#include CMOS_SOURCE
#include <stdio.h>
#include <stdlib.h>

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

// The RTC registers and the register that the select port picked.
static uint8_t g_registers[128];
static uint8_t g_selected;
static SystemWallClockOperations_t g_operations;

void LogAppendMessage(enum OSSysLogLevel level, const char* format, ...) { (void)level; (void)format; }
void DebugPanic(int scope, Context_t* context, const char* message, ...) { abort(); }
irqstate_t InterruptDisable(void) { return 1; }
irqstate_t InterruptRestoreState(irqstate_t state) { return state; }
int AcpiAvailable(void) { return ACPI_NOT_AVAILABLE; }
oserr_t AcpiTableGetFadt(const ACPI_TABLE_FADT** fadt) { abort(); }
bool HPETIsEmulatingLegacyController(void) { return false; }
oserr_t RtcInitialize(Cmos_t* cmos) { abort(); }

oserr_t
SystemWallClockRegister(
    _In_ SystemWallClockOperations_t* operations,
    _In_ void*                        context)
{
    CHECK(context == &g_cmos);
    g_operations = *operations;
    return OS_EOK;
}

oserr_t
ReadDirectIo(
    _In_  DeviceIoType_t type,
    _In_  uintptr_t      address,
    _In_  size_t         width,
    _Out_ size_t*        value)
{
    CHECK(type == DeviceIoPortBased && width == 1);
    if (address == CMOS_IO_BASE + CMOS_IO_SELECT) {
        *value = 0;
    } else {
        CHECK(address == CMOS_IO_BASE + CMOS_IO_DATA);
        *value = g_registers[g_selected];
    }
    return OS_EOK;
}

oserr_t
WriteDirectIo(
    _In_ DeviceIoType_t type,
    _In_ uintptr_t      address,
    _In_ size_t         width,
    _In_ size_t         value)
{
    CHECK(type == DeviceIoPortBased && width == 1);
    if (address == CMOS_IO_BASE + CMOS_IO_SELECT) {
        g_selected = (uint8_t)(value & CMOS_ALLBITS_NONMI);
    } else {
        CHECK(address == CMOS_IO_BASE + CMOS_IO_DATA);
        g_registers[g_selected] = (uint8_t)value;
    }
    return OS_EOK;
}

// Puts a date into the registers, in binary or in BCD as statusB says.
static void
__SetDate(
    _In_ int     binary,
    _In_ uint8_t year,
    _In_ uint8_t month,
    _In_ uint8_t day,
    _In_ uint8_t hour,
    _In_ uint8_t minute,
    _In_ uint8_t second)
{
    uint8_t values[] = { second, minute, hour, day, month, year };
    uint8_t registers[] = {
        CMOS_REGISTER_SECOND, CMOS_REGISTER_MINUTE, CMOS_REGISTER_HOUR,
        CMOS_REGISTER_DAY_OF_MONTH, CMOS_REGISTER_MONTH, CMOS_REGISTER_YEAR
    };

    g_registers[CMOS_REGISTER_STATUS_B] = CMOSB_FORMAT_24HOUR | (binary ? CMOSB_FORMAT_BINARY : 0);
    for (size_t i = 0; i < sizeof(values); i++) {
        g_registers[registers[i]] = binary ? values[i] : (uint8_t)(((values[i] / 10) << 4) | (values[i] % 10));
    }
}

int
main(void)
{
    SystemTime_t time;

    CHECK(CmosInitialize(0) == OS_EOK && g_operations.Read != NULL);

    // 13 December 2026, 21:07:47. December is month 11, and the 13th stays 13.
    __SetDate(1, 26, 12, 13, 21, 7, 47);
    g_operations.Read(&g_cmos, &time);
    CHECK(time.Year == 2026 && time.Month == 11 && time.DayOfMonth == 13);
    CHECK(time.Hour == 21 && time.Minute == 7 && time.Second == 47);

    // The same date in BCD.
    __SetDate(0, 26, 12, 13, 21, 7, 47);
    g_operations.Read(&g_cmos, &time);
    CHECK(time.Year == 2026 && time.Month == 11 && time.DayOfMonth == 13);

    // The first day of the year is month 0, day 1.
    __SetDate(1, 30, 1, 1, 0, 0, 0);
    g_operations.Read(&g_cmos, &time);
    CHECK(time.Year == 2030 && time.Month == 0 && time.DayOfMonth == 1);

    puts("RTC date: binary and BCD dates read with the month from 0 and the day of the month from 1 passed");
    return 0;
}
