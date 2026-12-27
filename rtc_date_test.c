/* Read the date from fake CMOS registers with the production RTC driver
 * (kernel/arch/x86/components/cmos.c), and check the SystemTime_t it gives:
 * the month counts from 0, and the day of the month from 1, as the RTC gives
 * it. kernel/components/timer.c turns that into seconds since 2000, which
 * timer_clock_test.c checks.
 *
 * It also runs CmosInitialize with the production RtcInitialize (rtc.c) on
 * machines with and without an HPET. The wall clock must offer RequestSync
 * exactly when the RTC interrupt handler is installed. On a machine without a
 * CMOS RTC there must be no wall clock, and no CMOS port may be touched. */
#define LIBC_KERNEL
#ifndef CMOS_SOURCE
#define CMOS_SOURCE "../kernel/arch/x86/components/cmos.c"
#endif
#ifndef RTC_SOURCE
#define RTC_SOURCE "../kernel/arch/x86/components/rtc.c"
#endif
#include <hpet.h>
#include CMOS_SOURCE
#include RTC_SOURCE
#include <stdio.h>
#include <stdlib.h>

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

// The RTC registers, the register that the select port picked, and the number of
// reads and writes of the CMOS ports.
static uint8_t g_registers[128];
static uint8_t g_selected;
static int     g_portAccesses;
static SystemWallClockOperations_t g_operations;

// The machine: its HPET, and whether an interrupt can be registered.
static bool g_hpetPresent;
static bool g_hpetLegacy;
static bool g_registerFails;

// What the drivers did: wall clocks and system timers registered, the installed
// interrupt handler, and the syncs it reported.
static int                g_wallClocks;
static int                g_timers;
static InterruptHandler_t g_handler;
static int                g_syncs;

void LogAppendMessage(enum OSSysLogLevel level, const char* format, ...) { (void)level; (void)format; }
void DebugPanic(int scope, Context_t* context, const char* message, ...) { abort(); }
irqstate_t InterruptDisable(void) { return 1; }
irqstate_t InterruptRestoreState(irqstate_t state) { return state; }
int AcpiAvailable(void) { return ACPI_NOT_AVAILABLE; }
oserr_t AcpiTableGetFadt(const ACPI_TABLE_FADT** fadt) { abort(); }
bool HPETIsPresent(void) { return g_hpetPresent; }
bool HPETIsEmulatingLegacyController(void) { return g_hpetLegacy; }
oserr_t HPETComparatorStart(int index, uint64_t frequency, int periodic, int legacyIrq) { abort(); }
oserr_t HPETComparatorStop(int index) { abort(); }
void SystemTimerHandleSync(void) { g_syncs++; }

uuid_t
InterruptRegister(
    _In_ InterruptDescriptor_t* descriptor,
    _In_ unsigned int           flags)
{
    CHECK(descriptor->Line == CMOS_RTC_IRQ && g_handler == NULL);
    if (g_registerFails) {
        return UUID_INVALID;
    }
    g_handler = descriptor->ResourceTable.Handler;
    return 1;
}

oserr_t
SystemTimerRegister(
    _In_ const char*               name,
    _In_ SystemTimerOperations_t*  operations,
    _In_ enum SystemTimeAttributes attributes,
    _In_ void*                     context)
{
    CHECK(context == &g_cmos);
    g_timers++;
    return OS_EOK;
}

oserr_t
SystemWallClockRegister(
    _In_ SystemWallClockOperations_t* operations,
    _In_ void*                        context)
{
    CHECK(context == &g_cmos);
    g_operations = *operations;
    g_wallClocks++;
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
    g_portAccesses++;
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
    g_portAccesses++;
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

// Runs CmosInitialize on a machine that has not used the CMOS yet.
static oserr_t
__StartMachine(
    _In_ bool hpetPresent,
    _In_ bool hpetLegacy,
    _In_ int  rtcAvailable)
{
    memset(&g_cmos, 0, sizeof(g_cmos));
    memset(&g_operations, 0, sizeof(g_operations));
    memset(g_registers, 0, sizeof(g_registers));
    g_portAccesses = 0;
    g_hpetPresent  = hpetPresent;
    g_hpetLegacy   = hpetLegacy;
    g_wallClocks   = 0;
    g_timers       = 0;
    g_handler      = NULL;
    g_syncs        = 0;
    return CmosInitialize(rtcAvailable);
}

// The wall clock must be registered without RequestSync, as no handler would
// answer it. The time-sync thread uses PerformSync then.
static void
__CheckPollingOnly(void)
{
    CHECK(g_handler == NULL && g_timers == 0);
    CHECK(g_wallClocks == 1 && g_operations.Read != NULL);
    CHECK(g_operations.RequestSync == NULL);
    CHECK(g_operations.PerformSync != NULL);
}

// The firmware reports no CMOS RTC. Nothing may be registered, and the ports of
// the missing chip must be left alone.
static void
__CheckNoCmosRtc(
    _In_ bool hpetPresent,
    _In_ bool hpetLegacy)
{
    oserr_t oserr = __StartMachine(hpetPresent, hpetLegacy, 0);

    CHECK(g_wallClocks == 0);
    CHECK(g_handler == NULL && g_timers == 0);
    CHECK(g_portAccesses == 0);
    CHECK(!g_cmos.RtcAvailable);
    CHECK(oserr == OS_EOK);
}

static void
__TestWallClockSync(void)
{
    // An HPET replaces the RTC, with legacy routing and without it.
    CHECK(__StartMachine(true, true, 1) == OS_EOK);
    __CheckPollingOnly();
    CHECK(__StartMachine(true, false, 1) == OS_EOK);
    __CheckPollingOnly();

    // No CMOS RTC, without an HPET and with one.
    __CheckNoCmosRtc(false, false);
    __CheckNoCmosRtc(true, false);
    __CheckNoCmosRtc(true, true);

    // No HPET, but the RTC interrupt can't be registered. The caller gets the
    // error, and the wall clock still works.
    g_registerFails = true;
    CHECK(__StartMachine(false, false, 1) != OS_EOK);
    __CheckPollingOnly();
    g_registerFails = false;

    // No HPET, and the RTC is used. The handler answers a requested sync once and
    // turns the update interrupt off again.
    CHECK(__StartMachine(false, false, 1) == OS_EOK);
    CHECK(g_handler == RtcInterrupt && g_timers == 1);
    CHECK(g_wallClocks == 1 && g_operations.Read != NULL);
    CHECK(g_operations.RequestSync != NULL && g_operations.PerformSync != NULL);
    g_operations.RequestSync(&g_cmos);
    CHECK((g_registers[CMOS_REGISTER_STATUS_B] & CMOSB_IRQ_UPDATE) && g_syncs == 0);
    g_registers[CMOS_REGISTER_STATUS_C] = CMOSC_IRQ_UPDATE;
    CHECK(g_handler(NULL, &g_cmos) == IRQSTATUS_HANDLED && g_syncs == 1);
    CHECK(!(g_registers[CMOS_REGISTER_STATUS_B] & CMOSB_IRQ_UPDATE));
}

int
main(void)
{
    SystemTime_t time;

    __TestWallClockSync();
    CHECK(__StartMachine(false, false, 1) == OS_EOK && g_operations.Read != NULL);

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

    puts("RTC date: binary and BCD dates read with the month from 0 and the day of the month from 1, "
         "RequestSync only with the RTC handler, no wall clock without a CMOS RTC passed");
    return 0;
}
