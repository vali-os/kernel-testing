"""Run the x86 timer, RTC date, APIC IPI and SMP start host tests with host Clang.

The tests are timer_clock_test.c (clock selection, the RTC timer, the TSC and
APIC calibration, stalls, the late clock change report, the wall clock date and
the errors of an HPET comparator in the RTC and PIT drivers), rtc_date_test.c
(the date that the CMOS driver reads, when the wall clock offers RequestSync,
and that a machine without a CMOS RTC gets no wall clock), timer_boot_test.c
(the boot order of clock discovery and calibration), apic_ipi_test.c (IPI
delivery waits) and smp_trampoline_test.c (the start of the other cores). Each
one includes the production sources it checks. smp_boot_test.ps1 runs all but
the RTC date test among others on Windows.

Set CC to the compiler. --mutation-check changes the production code in ways
each test must catch.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
TESTS = ('timer_clock_test', 'timer_boot_test', 'rtc_date_test', 'apic_ipi_test', 'smp_trampoline_test')

# Each mutation: the test, the macro that names the changed source, the
# source, the text to change, its replacement and what the change breaks.
MUTATIONS = (
    ('timer_clock_test', 'TIMER_SOURCE', 'kernel/components/timer.c',
     '    } while (OSTimestampCompare(&currentTime, deadline) == -1);',
     '    } while (0);',
     'a stall that does not wait'),
    ('timer_clock_test', 'TIMER_SOURCE', 'kernel/components/timer.c',
     '        SystemTimerGetMonotonicTime(&currentTime);\n    } while',
     '        SystemTimerGetWallClockTime(&currentTime);\n    } while',
     'a stall on the wall clock'),
    ('timer_clock_test', 'TIMER_SOURCE', 'kernel/components/timer.c',
     '        days    = __days_before_month[isLeap][time->Month] + time->DayOfMonth - 1;',
     '        days    = __days_before_month[isLeap][time->Month] + time->DayOfMonth;',
     'the RTC date one day late'),
    ('timer_clock_test', 'TIMER_SOURCE', 'kernel/components/timer.c',
     '        if (core != NULL && CpuCoreScheduler(core)->Enabled) {',
     '        if (0) {',
     'a clock change after boot is not reported'),
    ('timer_clock_test', 'TIMER_SOURCE', 'kernel/components/timer.c',
     '    if (wallClock == NULL) {\n        ERROR("SystemTimerHandleSync: called without a registered wall clock");\n'
     '        return;\n    }\n',
     '',
     'a sync without a wall clock'),
    ('rtc_date_test', 'CMOS_SOURCE', 'kernel/arch/x86/components/cmos.c',
     '    systemTime->Month--;',
     '    systemTime->DayOfMonth++;',
     'the RTC month counted from 1 and the day one late'),
    ('rtc_date_test', 'CMOS_SOURCE', 'kernel/arch/x86/components/cmos.c',
     '    if (g_cmos.RtcAvailable) {\n        ops.RequestSync',
     '    if (!HPETIsEmulatingLegacyController()) {\n        ops.RequestSync',
     'RequestSync offered whenever the HPET has no legacy routing'),
    ('rtc_date_test', 'CMOS_SOURCE', 'kernel/arch/x86/components/cmos.c',
     '    if (g_cmos.RtcAvailable) {\n        ops.RequestSync',
     '    if (initializeRtc) {\n        ops.RequestSync',
     'RequestSync offered with an HPET that replaces the RTC'),
    ('rtc_date_test', 'CMOS_SOURCE', 'kernel/arch/x86/components/cmos.c',
     '    if (g_cmos.RtcAvailable) {\n        ops.RequestSync',
     '    if (0) {\n        ops.RequestSync',
     'RequestSync never offered'),
    ('rtc_date_test', 'CMOS_SOURCE', 'kernel/arch/x86/components/cmos.c',
     '        g_cmos.RtcAvailable = false;\n    }\n',
     '    }\n',
     'RequestSync offered after the RTC interrupt could not be registered'),
    ('rtc_date_test', 'CMOS_SOURCE', 'kernel/arch/x86/components/cmos.c',
     '    ops.PerformSync = __WaitForUpdate;\n',
     '',
     'a wall clock without PerformSync'),
    ('rtc_date_test', 'CMOS_SOURCE', 'kernel/arch/x86/components/cmos.c',
     '    return rtcStatus;',
     '    return OS_EOK;',
     'a failed RTC setup reported as a success'),
    ('rtc_date_test', 'CMOS_SOURCE', 'kernel/arch/x86/components/cmos.c',
     '    if (!initializeRtc) {',
     '    if (0) {',
     'the report of a missing CMOS RTC ignored'),
    ('rtc_date_test', 'CMOS_SOURCE', 'kernel/arch/x86/components/cmos.c',
     '    if (!initializeRtc) {',
     '    if (!initializeRtc && !HPETIsPresent()) {',
     'the report of a missing CMOS RTC ignored with an HPET'),
    ('rtc_date_test', 'CMOS_SOURCE', 'kernel/arch/x86/components/cmos.c',
     '        g_cmos.RtcAvailable = false;\n        return OS_EOK;\n',
     '        g_cmos.RtcAvailable = false;\n        ops.PerformSync = __WaitForUpdate;\n'
     '        ops.Read = __ReadSystemTime;\n        return SystemWallClockRegister(&ops, &g_cmos);\n',
     'a wall clock registered without a CMOS RTC'),
    ('rtc_date_test', 'CMOS_SOURCE', 'kernel/arch/x86/components/cmos.c',
     '        g_cmos.RtcAvailable = false;\n        return OS_EOK;\n',
     '        g_cmos.RtcAvailable = false;\n        return RtcInitialize(&g_cmos);\n',
     'the RTC set up without a CMOS RTC'),
    ('rtc_date_test', 'CMOS_SOURCE', 'kernel/arch/x86/components/cmos.c',
     '        g_cmos.RtcAvailable = false;\n        return OS_EOK;\n',
     '        g_cmos.RtcAvailable = false;\n        (void)CmosRead(CMOS_REGISTER_STATUS_B);\n        return OS_EOK;\n',
     'a CMOS port read without a CMOS RTC'),
    ('rtc_date_test', 'CMOS_SOURCE', 'kernel/arch/x86/components/cmos.c',
     '        g_cmos.RtcAvailable = false;\n        return OS_EOK;\n',
     '        g_cmos.RtcAvailable = false;\n        CmosWrite(CMOS_REGISTER_STATUS_B, 0);\n        return OS_EOK;\n',
     'a CMOS port written without a CMOS RTC'),
    ('rtc_date_test', 'CMOS_SOURCE', 'kernel/arch/x86/components/cmos.c',
     '        g_cmos.RtcAvailable = false;\n        return OS_EOK;\n',
     '        g_cmos.RtcAvailable = true;\n        return OS_EOK;\n',
     'the RTC marked as available without a CMOS RTC'),
    ('rtc_date_test', 'CMOS_SOURCE', 'kernel/arch/x86/components/cmos.c',
     '        g_cmos.RtcAvailable = false;\n        return OS_EOK;\n',
     '        g_cmos.RtcAvailable = false;\n        return OS_ENOTSUPPORTED;\n',
     'a missing CMOS RTC reported as an error'),
    ('rtc_date_test', 'RTC_SOURCE', 'kernel/arch/x86/components/rtc.c',
     '        g_cmos.RtcAvailable = false;\n',
     '',
     'the RTC still available when an HPET replaces it'),
    ('timer_clock_test', 'RTC_SOURCE', 'kernel/arch/x86/components/rtc.c',
     '        oserr = HPETComparatorStart(1, frequency->u.LowPart, 1, cmos->InterruptLine);\n        if (oserr != OS_EOK) {',
     '        oserr = HPETComparatorStart(1, frequency->u.LowPart, 1, cmos->InterruptLine);\n        if (0) {',
     'a failed comparator start ignored when the RTC is configured'),
    ('timer_clock_test', 'RTC_SOURCE', 'kernel/arch/x86/components/rtc.c',
     '        oserr = HPETComparatorStart(1, cmos->Frequency, 1, cmos->InterruptLine);\n        if (oserr != OS_EOK) {',
     '        oserr = HPETComparatorStart(1, cmos->Frequency, 1, cmos->InterruptLine);\n        if (0) {',
     'a failed comparator start ignored when the RTC is enabled'),
    ('timer_clock_test', 'RTC_SOURCE', 'kernel/arch/x86/components/rtc.c',
     '        oserr = HPETComparatorStop(1);\n        if (oserr != OS_EOK) {',
     '        oserr = HPETComparatorStop(1);\n        if (0) {',
     'a failed comparator stop ignored when the RTC is disabled'),
    ('timer_clock_test', 'PIT_SOURCE', 'kernel/arch/x86/components/pit.c',
     '        oserr = HPETComparatorStart(0, frequency->u.LowPart, 1, pit->InterruptLine);\n        if (oserr != OS_EOK) {',
     '        oserr = HPETComparatorStart(0, frequency->u.LowPart, 1, pit->InterruptLine);\n        if (0) {',
     'a failed comparator start ignored when the PIT is configured'),
    ('timer_clock_test', 'PIT_SOURCE', 'kernel/arch/x86/components/pit.c',
     '            oserr = HPETComparatorStop(0);\n            if (oserr != OS_EOK) {',
     '            oserr = HPETComparatorStop(0);\n            if (0) {',
     'a failed comparator stop ignored when the PIT is disabled'),
    ('timer_clock_test', 'RTC_SOURCE', 'kernel/arch/x86/components/rtc.c',
     '    oserr = __DisableRtc(cmos);\n    if (oserr != OS_EOK) {',
     '    oserr = __DisableRtc(cmos);\n    if (0) {',
     'the RTC set up although it could not be disabled'),
    ('timer_clock_test', 'RTC_SOURCE', 'kernel/arch/x86/components/rtc.c',
     '''        oserr = __RTCConfigure(&g_cmos, &(UInteger64_t) {.QuadPart = 1000});
        if (oserr != OS_EOK) {''',
     '''        oserr = __RTCConfigure(&g_cmos, &(UInteger64_t) {.QuadPart = 1000});
        if (0) {''',
     'the RTC started without a frequency'),
    ('timer_clock_test', 'PIT_SOURCE', 'kernel/arch/x86/components/pit.c',
     '''        oserr = PITConfigure(&g_pit, &(UInteger64_t) { .QuadPart = 1000 });
        if (oserr != OS_EOK) {''',
     '''        oserr = PITConfigure(&g_pit, &(UInteger64_t) { .QuadPart = 1000 });
        if (0) {''',
     'the PIT started without a frequency'),
)


def compile_flags():
    flags = [os.environ.get('CC', 'clang'), '-std=gnu11', '-fms-extensions',
             '-DMOLLENOS', '-DVALI', '-D__LIBDS_KERNEL__', '-DKERNELAPI=',
             '-DKERNELABI=', '-DSERVICEAPI=', '-DSERVICEABI=', '-D__time64_t=int64_t',
             '-DNDEBUG', '-Wno-macro-redefined']
    if os.name != 'nt':
        flags += ['-fsanitize=undefined', '-fno-sanitize-recover=all']
    for include in ('kernel/include', 'kernel/arch/x86/interrupts/apic/include', 'boot/include', 'librt/libc/include',
                    'librt/libos/include', 'librt/libddk/include', 'librt/libds/include',
                    'librt/libgracht/include', 'librt/libacpi/source/include'):
        flags += ['-I', str(ROOT / include)]
    return flags


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()
    flags = compile_flags()
    with tempfile.TemporaryDirectory(prefix='vali-timer-apic-smp-') as directory:
        output = Path(directory)
        for test in TESTS:
            binary = output / test
            subprocess.run(flags + [str(ROOT / 'testing' / (test + '.c')), '-o', str(binary)], check=True)
            subprocess.run([str(binary)], check=True)
        if not args.mutation_check:
            return
        rejected = 0
        for test, macro, source, before, after, reason in MUTATIONS:
            text = (ROOT / source).read_text()
            assert text.count(before) == 1, before
            mutant = output / Path(source).name
            mutant.write_text(text.replace(before, after))
            binary = output / (test + '-mutant')
            subprocess.run(flags + [f'-D{macro}="{mutant.as_posix()}"',
                                    str(ROOT / 'testing' / (test + '.c')), '-o', str(binary)], check=True)
            result = subprocess.run([str(binary)], capture_output=True, text=True)
            if result.returncode == 0:
                raise RuntimeError('Undetected regression: ' + reason)
            rejected += 1
            failure = (result.stdout + result.stderr).strip().splitlines()
            print(f'Rejected mutation: {reason} ({failure[-1] if failure else "crashed"})', flush=True)
        print(f'{rejected} mutations rejected')


if __name__ == '__main__':
    main()
