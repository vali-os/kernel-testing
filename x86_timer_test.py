"""Run the x86 timer, RTC date, APIC IPI and SMP start host tests with host Clang.

The tests are timer_clock_test.c (clock selection, the RTC timer, the TSC and
APIC calibration, stalls, the late clock change report and the wall clock
date), rtc_date_test.c (the date that the CMOS driver reads), apic_ipi_test.c
(IPI delivery waits) and smp_trampoline_test.c (the start of the other
cores). Each one includes the production sources it checks.
smp_boot_test.ps1 runs the first, third and fourth among others on Windows.

Set CC to the compiler. --mutation-check changes the production code in ways
each test must catch.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
TESTS = ('timer_clock_test', 'rtc_date_test', 'apic_ipi_test', 'smp_trampoline_test')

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
)


def compile_flags():
    flags = [os.environ.get('CC', 'clang'), '-std=gnu11', '-fms-extensions',
             '-DMOLLENOS', '-DVALI', '-D__LIBDS_KERNEL__', '-DKERNELAPI=',
             '-DKERNELABI=', '-DSERVICEAPI=', '-DSERVICEABI=', '-D__time64_t=int64_t',
             '-DNDEBUG', '-Wno-macro-redefined']
    if os.name != 'nt':
        flags += ['-fsanitize=undefined', '-fno-sanitize-recover=all']
    for include in ('kernel/include', 'boot/include', 'librt/libc/include',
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
            if subprocess.run([str(binary)], capture_output=True).returncode == 0:
                raise RuntimeError('Undetected regression: ' + reason)
            rejected += 1
            print('Rejected mutation: ' + reason, flush=True)
        print(f'{rejected} mutations rejected')


if __name__ == '__main__':
    main()
