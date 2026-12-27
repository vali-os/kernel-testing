/* Run clock selection, RTC programming and APIC/TSC calibration against fake hardware.
 * It also checks that the RTC and the PIT pass on an error of an HPET comparator. */
#define LIBC_KERNEL
#ifndef TIMER_SOURCE
#define TIMER_SOURCE "../kernel/components/timer.c"
#endif
#include TIMER_SOURCE
#ifndef RTC_SOURCE
#define RTC_SOURCE "../kernel/arch/x86/components/rtc.c"
#endif
#ifndef PIT_SOURCE
#define PIT_SOURCE "../kernel/arch/x86/components/pit.c"
#endif
#include RTC_SOURCE
#include PIT_SOURCE
#include "../kernel/arch/x86/components/tsc.c"
#include "../kernel/arch/x86/interrupts/apic/apictimer.c"
#include "../librt/libds/list.c"
#include "../librt/libc/time/common/month_lengths.c"
#include <stdio.h>
#include <stdlib.h>

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
static SystemMachine_t g_machine;
Cmos_t g_cmos;
static uint8_t g_registers[128];
static uint64_t g_referenceTick, g_referenceFrequency = 1024, g_apicStart;
static uint32_t g_initial, g_current;
static clock_t g_elapsed, g_deadline;
static unsigned g_errors;
void LogAppendMessage(enum OSSysLogLevel level, const char* format, ...) { (void)format; g_errors += level == OSSYSLOGLEVEL_ERROR; }
// One core, whose scheduler the test turns on to model a clock change after boot.
static Scheduler_t g_scheduler;
static char g_core;
SystemCpuCore_t* CpuCoreCurrent(void) { return (SystemCpuCore_t*)&g_core; }
Scheduler_t* CpuCoreScheduler(SystemCpuCore_t* core) { CHECK(core == (SystemCpuCore_t*)&g_core); return &g_scheduler; }
void DebugPanic(int scope, Context_t* context, const char* message, ...) { abort(); }
void* kmalloc(size_t n) { return calloc(1, n); }
void kfree(void* p) { free(p); }
SystemMachine_t* GetMachine(void) { return &g_machine; }
void SpinlockConstruct(Spinlock_t* lock) { memset(lock, 0, sizeof(*lock)); }
void SpinlockAcquireIrq(Spinlock_t* lock) { (void)lock; }
void SpinlockReleaseIrq(Spinlock_t* lock) { (void)lock; }
irqstate_t InterruptDisable(void) { return 1; }
irqstate_t InterruptRestoreState(irqstate_t state) { return state; }
uint8_t CmosRead(uint8_t reg) { return g_registers[reg]; }
void CmosWrite(uint8_t reg, uint8_t value) { g_registers[reg] = value; }
bool HPETIsPresent(void) { return false; }
// The HPET has legacy routing only while __TestComparatorErrors runs.
static bool g_hpetLegacy;
static oserr_t g_startStatus, g_stopStatus;
static int g_starts, g_stops, g_unregistered;
bool HPETIsEmulatingLegacyController(void) { return g_hpetLegacy; }
oserr_t HPETComparatorStart(int a, uint64_t b, int c, int d) { CHECK(g_hpetLegacy && b != 0); g_starts++; return g_startStatus; }
oserr_t HPETComparatorStop(int a) { CHECK(g_hpetLegacy); g_stops++; return g_stopStatus; }
oserr_t InterruptUnregister(uuid_t id) { CHECK(id == 1); g_unregistered++; return OS_EOK; }
oserr_t ReadDirectIo(DeviceIoType_t t, uintptr_t a, size_t w, size_t* v) { abort(); }
oserr_t WriteDirectIo(DeviceIoType_t t, uintptr_t a, size_t w, size_t v) { abort(); }
uuid_t InterruptRegister(InterruptDescriptor_t* d, unsigned int f) { return 1; }
oserr_t CpuHasFeatures(unsigned int a, unsigned int b) { return OS_EOK; }
void _rdtsc(uint64_t* value) { *value = g_referenceTick * 1000000; }
uint32_t ApicReadLocal(size_t reg) {
    if (reg == APIC_INITIAL_COUNT) return g_initial;
    CHECK(reg == APIC_CURRENT_COUNT);
    return g_initial == UINT32_MAX ? UINT32_MAX - (uint32_t)((g_referenceTick - g_apicStart) * 1000000) : g_current;
}
void ApicWriteLocal(size_t reg, uint32_t value) {
    if (reg == APIC_INITIAL_COUNT) { g_initial = value; g_apicStart = g_referenceTick; }
}
oserr_t ThreadingAdvance(int preemptive, clock_t elapsed, clock_t* deadline) {
    CHECK(*deadline == 20 * NSEC_PER_MSEC);
    g_elapsed = elapsed; *deadline = g_deadline; return OS_EOK;
}
oserr_t ThreadCreate(const char* n, ThreadEntry_t e, void* a, unsigned int f, uuid_t m, size_t k, size_t u, uuid_t* h) { abort(); }
static void ReferenceRead(void* context, UInteger64_t* tick) { tick->QuadPart = ++g_referenceTick; }
static void ReferenceFrequency(void* context, UInteger64_t* frequency) { frequency->QuadPart = g_referenceFrequency; }

// An error of a comparator reaches the caller of the RTC and PIT operations, and
// the state of the timer stays as it was. No boot runs this code today, as
// neither driver starts when an HPET is present.
static void __TestComparatorErrors(void) {
    UInteger64_t frequency = { .QuadPart = 1000 };
    unsigned errors;
    g_hpetLegacy = true;
    memset(&g_cmos, 0, sizeof(g_cmos));
    g_startStatus = OS_EBUSY; g_stopStatus = OS_EDEVFAULT;
    errors = g_errors;
    CHECK(__RTCConfigure(&g_cmos, &frequency) == OS_EBUSY && g_cmos.Frequency == 0 && g_errors > errors);
    errors = g_errors;
    CHECK(PITConfigure(&g_pit, &frequency) == OS_EBUSY && g_pit.Frequency == 0 && g_errors > errors);
    // Without a frequency, calibration mode must not start the timers.
    g_cmos.RtcAvailable = true; g_pit.Available = true; g_starts = 0;
    RtcSetCalibrationMode(1);
    CHECK(g_starts == 1 && !g_cmos.RtcEnabled);
    PitSetCalibrationMode(1);
    CHECK(g_starts == 2 && !g_pit.Enabled);
    g_startStatus = OS_EOK;
    CHECK(__RTCConfigure(&g_cmos, &frequency) == OS_EOK && g_cmos.Frequency == 1000);
    CHECK(PITConfigure(&g_pit, &frequency) == OS_EOK && g_pit.Frequency == 1000);
    g_startStatus = OS_EBUSY;
    errors = g_errors;
    CHECK(RTCEnable(&g_cmos, true) == OS_EBUSY && !g_cmos.RtcEnabled && g_errors > errors);
    g_startStatus = OS_EOK;
    CHECK(RTCEnable(&g_cmos, true) == OS_EOK && g_cmos.RtcEnabled);
    CHECK(PITEnable(&g_pit, true) == OS_EOK && g_pit.Enabled);
    errors = g_errors;
    CHECK(RTCEnable(&g_cmos, false) == OS_EDEVFAULT && g_cmos.RtcEnabled && g_errors > errors);
    errors = g_errors;
    CHECK(PITEnable(&g_pit, false) == OS_EDEVFAULT && g_pit.Enabled && g_unregistered == 0 && g_errors > errors);
    CHECK(RtcInitialize(&g_cmos) == OS_EDEVFAULT);
    g_stopStatus = OS_EOK;
    CHECK(RTCEnable(&g_cmos, false) == OS_EOK && !g_cmos.RtcEnabled);
    CHECK(PITEnable(&g_pit, false) == OS_EOK && !g_pit.Enabled && g_unregistered == 1);
    g_hpetLegacy = false;
}

int main(void) {
    list_construct(&g_machine.SystemTimers.Timers);
    for (unsigned rate = 3; rate <= 15; rate++) {
        UInteger64_t frequency = { .QuadPart = 32768U >> (rate - 1) };
        CHECK(__RTCConfigure(&g_cmos, &frequency) == OS_EOK);
        CHECK((g_registers[CMOS_REGISTER_STATUS_A] & 15) == rate);
        CHECK(g_cmos.Frequency == (32768U >> (rate - 1)));
    }
    UInteger64_t frequency = { .QuadPart = 1000 };
    CHECK(__RTCConfigure(&g_cmos, &frequency) == OS_EOK && frequency.QuadPart == 1024);
    CHECK(SystemTimerRegister("rtc", &g_rtcOperations, SystemTimeAttributes_IRQ, &g_cmos) == OS_EOK);
    SystemTimerRefreshTimers();
    CHECK(g_cmos.RtcEnabled && g_machine.SystemTimers.Clock->Frequency.QuadPart == 1024);
    g_cmos.Ticks = 1536;
    tick_t timestamp;
    SystemTimerGetTimestamp(&timestamp);
    CHECK(timestamp == 1500000000);
    SystemTimerRefreshTimers();
    CHECK(g_cmos.RtcEnabled && g_machine.SystemTimers.Clock->Frequency.QuadPart == 1024);
    SystemTimerGetTimestamp(&timestamp);
    CHECK(timestamp == 1500000000);
    // The monotonic time is the same clock as the timestamp.
    OSTimestamp_t monotonic;
    SystemTimerGetMonotonicTime(&monotonic);
    CHECK(monotonic.Seconds == 1 && monotonic.Nanoseconds == 500000000);
    CHECK(__FractionToNanoseconds(1499999999, 1500000000) == 999999999);
    CHECK(__FractionToNanoseconds(UINT64_MAX - 1, UINT64_MAX) == 999999999);
    CHECK(__FractionToNanoseconds(UINT64_MAX / 2, UINT64_MAX) == 499999999);
    // An update flag alone must not resynchronize the wall clock every second.
    g_registers[CMOS_REGISTER_STATUS_C] = CMOSC_IRQ_UPDATE | CMOSC_IRQ_PERIODIC;
    RtcInterrupt(NULL, NULL);
    CHECK(g_cmos.Ticks == 1537);
    // Skip non-invariant TSCs. Calibrate invariant ones against the 1024-Hz
    // reference interval instead of assuming 100 ms.
    TscInitialize();
    CHECK(list_count(&g_machine.SystemTimers.Timers) == 1);
    SystemTimer_t reference = { .Operations = { .Read = ReferenceRead, .GetFrequency = ReferenceFrequency } };
    g_machine.SystemTimers.Clock = &reference;
    g_machine.Processor.PlatformData.Flags = X86_CPU_FLAG_INVARIANT_TSC;
    TscInitialize();
    CHECK(g_tscFrequency == 1024000000 && list_count(&g_machine.SystemTimers.Timers) == 2);
    ApicTimerRecalibrate(NULL);
    CHECK(g_lapicTimer.Frequency == 1024000000);
    CHECK(__DeadlineToTicks(20000000) == 20480000);
    CHECK(__DeadlineToTicks(1) == 2 && __DeadlineToTicks(0) == 0);
    CHECK(__DeadlineToTicks(INT64_MAX) == UINT32_MAX);
    g_initial = 1536000; g_current = 0; g_deadline = 1;
    ApicTimerHandler(NULL, NULL);
    CHECK(g_elapsed == 1500000 && g_initial == 2);
    // A stall spins on the monotonic clock until its deadline. The wall clock
    // is far ahead after its sync, which must not end the stall early. Each
    // read of the reference clock moves it one tick (1/1024 s).
    reference.Frequency.QuadPart = g_referenceFrequency;
    SystemWallClock_t wallClock = { .BaseTick = { .QuadPart = 850000000 } };
    g_machine.SystemTimers.WallClock = &wallClock;
    SystemTimerGetMonotonicTime(&monotonic);
    OSTimestamp_t stallDeadline = { .Seconds = monotonic.Seconds + 1, .Nanoseconds = monotonic.Nanoseconds };
    uint64_t stallStart = g_referenceTick;
    SystemTimerStall(&stallDeadline);
    CHECK(g_referenceTick - stallStart >= 1024 && g_referenceTick - stallStart <= 1026);
    g_machine.SystemTimers.WallClock = NULL;
    g_referenceFrequency = 0;
    CHECK(__Calibrate() == OS_ENOTSUPPORTED);
    // Every clock change so far happened during boot. A change after the
    // scheduler started restarts the time since boot, so it is reported.
    CHECK(g_errors == 0);
    g_scheduler.Enabled = 1;
    SystemTimerRefreshTimers();
    CHECK(g_machine.SystemTimers.Clock != &reference && g_errors == 1);
    // An RTC sync interrupt without a registered wall clock is reported and
    // ignored.
    CHECK(g_machine.SystemTimers.WallClock == NULL);
    SystemTimerHandleSync();
    CHECK(g_errors == 2 && g_machine.SystemTimers.WallClock == NULL);
    // Days count from the first of the month, and months from 0 (December is
    // 11). The wall clock counts seconds since 2000-01-01 00:00:00 UTC.
    Integer64_t linear;
    __LinearTime(&(SystemTime_t) { .Year = 2000, .Month = 0, .DayOfMonth = 1 }, &linear);
    CHECK(linear.QuadPart == 0);
    __LinearTime(&(SystemTime_t) { .Year = 2000, .Month = 2, .DayOfMonth = 1 }, &linear);
    CHECK(linear.QuadPart == 60LL * 86400);
    __LinearTime(&(SystemTime_t) { .Year = 2026, .Month = 11, .DayOfMonth = 13, .Hour = 21, .Minute = 7,
                                    .Second = 47 }, &linear);
    CHECK(linear.QuadPart == 850511267LL);
    __LinearTime(&(SystemTime_t) { .Year = 1999, .Month = 11, .DayOfMonth = 31, .Hour = 23, .Minute = 59,
                                    .Second = 59 }, &linear);
    CHECK(linear.QuadPart == -1);
    __TestComparatorErrors();
    while (g_machine.SystemTimers.Timers.head) {
        element_t* node = g_machine.SystemTimers.Timers.head;
        list_remove(&g_machine.SystemTimers.Timers, node); free(node->value);
    }
    puts("Clock: RTC rates, retained fallback, exact timestamps, invariant TSC and APIC deadlines, "
         "monotonic stalls, the late clock change report, RTC dates and HPET comparator errors passed");
    return 0;
}
