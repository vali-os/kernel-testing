"""Run the x86 timer, RTC date, APIC IPI and SMP start host tests with host Clang.

The tests are timer_clock_test.c (clock selection, the RTC timer, the TSC and
APIC calibration, stalls, the late clock change report, the wall clock date and
the errors of an HPET comparator in the RTC and PIT drivers), rtc_date_test.c
(the date that the CMOS driver reads, when the wall clock offers RequestSync,
and that a machine without a CMOS RTC gets no wall clock), timer_boot_test.c
(the boot order of clock discovery and calibration), apic_ipi_test.c (IPI
delivery waits) and smp_trampoline_test.c (the start of the other cores, and the
halt of one that lacks a register group of the boot core). Each
one includes the production sources it checks. smp_boot_test.ps1 runs all but
the RTC date test among others on Windows.

Set CC to the compiler. --mutation-check changes the production code in ways
each test must catch.
"""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
TESTS = ('timer_clock_test', 'timer_boot_test', 'rtc_date_test', 'apic_ipi_test', 'smp_trampoline_test')

# Each mutation: the test, the macro that names the changed source, the
# source, the text to change, its replacement and what the change breaks.
# The start stacks as they were, in one block of the kernel heap.
HEAP_STACKS = (
    ('    range = StaticMemoryPoolAllocate(&GetMachine()->GlobalAccessMemory, count * __CORE_START_STACK_STEP);\n',
     '    (void)pages; (void)mapping; (void)status; (void)memorySpace;\n'
     '    range = (vaddr_t)kmalloc(count * __CORE_START_STACK_STEP);\n'
     '    *rangeOut = range;\n'
     '    return range != 0 ? OS_EOK : OS_EOOM;\n'),
    ('#define __CORE_START_STACK_STEP (__CORE_START_STACK_SIZE + PAGE_SIZE)\n', '#define __CORE_START_STACK_STEP __CORE_START_STACK_SIZE\nvoid* kmalloc(size_t);\n'),
)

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
    ('rtc_date_test', 'CMOS_SOURCE', 'kernel/arch/x86/timer/cmos.c',
     '    systemTime->Month--;',
     '    systemTime->DayOfMonth++;',
     'the RTC month counted from 1 and the day one late'),
    ('rtc_date_test', 'CMOS_SOURCE', 'kernel/arch/x86/timer/cmos.c',
     '    if (g_cmos.RtcAvailable) {\n        ops.RequestSync',
     '    if (!HPETIsEmulatingLegacyController()) {\n        ops.RequestSync',
     'RequestSync offered whenever the HPET has no legacy routing'),
    ('rtc_date_test', 'CMOS_SOURCE', 'kernel/arch/x86/timer/cmos.c',
     '    if (g_cmos.RtcAvailable) {\n        ops.RequestSync',
     '    if (initializeRtc) {\n        ops.RequestSync',
     'RequestSync offered with an HPET that replaces the RTC'),
    ('rtc_date_test', 'CMOS_SOURCE', 'kernel/arch/x86/timer/cmos.c',
     '    if (g_cmos.RtcAvailable) {\n        ops.RequestSync',
     '    if (0) {\n        ops.RequestSync',
     'RequestSync never offered'),
    ('rtc_date_test', 'CMOS_SOURCE', 'kernel/arch/x86/timer/cmos.c',
     '        g_cmos.RtcAvailable = false;\n    }\n',
     '    }\n',
     'RequestSync offered after the RTC interrupt could not be registered'),
    ('rtc_date_test', 'CMOS_SOURCE', 'kernel/arch/x86/timer/cmos.c',
     '    ops.PerformSync = __WaitForUpdate;\n',
     '',
     'a wall clock without PerformSync'),
    ('rtc_date_test', 'CMOS_SOURCE', 'kernel/arch/x86/timer/cmos.c',
     '    return rtcStatus;',
     '    return OS_EOK;',
     'a failed RTC setup reported as a success'),
    ('rtc_date_test', 'CMOS_SOURCE', 'kernel/arch/x86/timer/cmos.c',
     '    if (!initializeRtc) {',
     '    if (0) {',
     'the report of a missing CMOS RTC ignored'),
    ('rtc_date_test', 'CMOS_SOURCE', 'kernel/arch/x86/timer/cmos.c',
     '    if (!initializeRtc) {',
     '    if (!initializeRtc && !HPETIsPresent()) {',
     'the report of a missing CMOS RTC ignored with an HPET'),
    ('rtc_date_test', 'CMOS_SOURCE', 'kernel/arch/x86/timer/cmos.c',
     '        g_cmos.RtcAvailable = false;\n        return OS_EOK;\n',
     '        g_cmos.RtcAvailable = false;\n        ops.PerformSync = __WaitForUpdate;\n'
     '        ops.Read = __ReadSystemTime;\n        return SystemWallClockRegister(&ops, &g_cmos);\n',
     'a wall clock registered without a CMOS RTC'),
    ('rtc_date_test', 'CMOS_SOURCE', 'kernel/arch/x86/timer/cmos.c',
     '        g_cmos.RtcAvailable = false;\n        return OS_EOK;\n',
     '        g_cmos.RtcAvailable = false;\n        return RtcInitialize(&g_cmos);\n',
     'the RTC set up without a CMOS RTC'),
    ('rtc_date_test', 'CMOS_SOURCE', 'kernel/arch/x86/timer/cmos.c',
     '        g_cmos.RtcAvailable = false;\n        return OS_EOK;\n',
     '        g_cmos.RtcAvailable = false;\n        (void)CmosRead(CMOS_REGISTER_STATUS_B);\n        return OS_EOK;\n',
     'a CMOS port read without a CMOS RTC'),
    ('rtc_date_test', 'CMOS_SOURCE', 'kernel/arch/x86/timer/cmos.c',
     '        g_cmos.RtcAvailable = false;\n        return OS_EOK;\n',
     '        g_cmos.RtcAvailable = false;\n        CmosWrite(CMOS_REGISTER_STATUS_B, 0);\n        return OS_EOK;\n',
     'a CMOS port written without a CMOS RTC'),
    ('rtc_date_test', 'CMOS_SOURCE', 'kernel/arch/x86/timer/cmos.c',
     '        g_cmos.RtcAvailable = false;\n        return OS_EOK;\n',
     '        g_cmos.RtcAvailable = true;\n        return OS_EOK;\n',
     'the RTC marked as available without a CMOS RTC'),
    ('rtc_date_test', 'CMOS_SOURCE', 'kernel/arch/x86/timer/cmos.c',
     '        g_cmos.RtcAvailable = false;\n        return OS_EOK;\n',
     '        g_cmos.RtcAvailable = false;\n        return OS_ENOTSUPPORTED;\n',
     'a missing CMOS RTC reported as an error'),
    ('rtc_date_test', 'RTC_SOURCE', 'kernel/arch/x86/timer/rtc.c',
     '        g_cmos.RtcAvailable = false;\n',
     '',
     'the RTC still available when an HPET replaces it'),
    ('timer_clock_test', 'RTC_SOURCE', 'kernel/arch/x86/timer/rtc.c',
     '        oserr = HPETComparatorStart(1, frequency->u.LowPart, 1, cmos->InterruptLine);\n        if (oserr != OS_EOK) {',
     '        oserr = HPETComparatorStart(1, frequency->u.LowPart, 1, cmos->InterruptLine);\n        if (0) {',
     'a failed comparator start ignored when the RTC is configured'),
    ('timer_clock_test', 'RTC_SOURCE', 'kernel/arch/x86/timer/rtc.c',
     '        oserr = HPETComparatorStart(1, cmos->Frequency, 1, cmos->InterruptLine);\n        if (oserr != OS_EOK) {',
     '        oserr = HPETComparatorStart(1, cmos->Frequency, 1, cmos->InterruptLine);\n        if (0) {',
     'a failed comparator start ignored when the RTC is enabled'),
    ('timer_clock_test', 'RTC_SOURCE', 'kernel/arch/x86/timer/rtc.c',
     '        oserr = HPETComparatorStop(1);\n        if (oserr != OS_EOK) {',
     '        oserr = HPETComparatorStop(1);\n        if (0) {',
     'a failed comparator stop ignored when the RTC is disabled'),
    ('timer_clock_test', 'PIT_SOURCE', 'kernel/arch/x86/timer/pit.c',
     '        oserr = HPETComparatorStart(0, frequency->u.LowPart, 1, pit->InterruptLine);\n        if (oserr != OS_EOK) {',
     '        oserr = HPETComparatorStart(0, frequency->u.LowPart, 1, pit->InterruptLine);\n        if (0) {',
     'a failed comparator start ignored when the PIT is configured'),
    ('timer_clock_test', 'PIT_SOURCE', 'kernel/arch/x86/timer/pit.c',
     '            oserr = HPETComparatorStop(0);\n            if (oserr != OS_EOK) {',
     '            oserr = HPETComparatorStop(0);\n            if (0) {',
     'a failed comparator stop ignored when the PIT is disabled'),
    ('smp_trampoline_test', 'SMP_SOURCE', 'kernel/arch/x86/smp/smp.c',
     HEAP_STACKS, None,
     'the stacks in one block of the heap, so that no core starts from 18 cores on (the code from before)',
     'no core starts with 18 cores'),
    ('smp_trampoline_test', 'SMP_SOURCE', 'kernel/arch/x86/smp/smp.c',
     '#define __CORE_START_STACK_STEP (__CORE_START_STACK_SIZE + PAGE_SIZE)\n',
     '#define __CORE_START_STACK_STEP (__CORE_START_STACK_SIZE)\n',
     'the step without the unmapped page'),
    ('smp_trampoline_test', 'SMP_SOURCE', 'kernel/arch/x86/smp/smp.c',
     'range + (i * __CORE_START_STACK_STEP) + PAGE_SIZE,',
     'range + (i * __CORE_START_STACK_STEP),',
     'the unmapped page above each stack'),
    ('smp_trampoline_test', 'SMP_SOURCE', 'kernel/arch/x86/smp/smp.c',
     '    range = StaticMemoryPoolAllocate(&GetMachine()->GlobalAccessMemory, count * __CORE_START_STACK_STEP);\n',
     '    range = StaticMemoryPoolAllocate(&GetMachine()->GlobalAccessMemory, (count - 1) * __CORE_START_STACK_STEP);\n',
     'a range that is one stack too short'),
    ('smp_trampoline_test', 'SMP_SOURCE', 'kernel/arch/x86/smp/smp.c',
     '(stacks + __CORE_START_STACK_STEP);\n',
     '(stacks + 2 * __CORE_START_STACK_STEP);\n',
     'the first top one step too high'),
    ('smp_trampoline_test', 'SMP_SOURCE', 'kernel/arch/x86/smp/smp.c',
     '(stacks + __CORE_START_STACK_STEP);\n',
     '(stacks);\n',
     'the first top one step too low'),
    ('smp_trampoline_test', 'SMP_SOURCE', 'kernel/arch/x86/smp/smp.c',
     '            __DestroyStartStacks(memorySpace, range, count);\n',
     '',
     'the stacks before a failed one left mapped'),
    ('smp_trampoline_test', 'SMP_SOURCE', 'kernel/arch/x86/smp/smp.c',
     '        __DestroyStartStacks(memorySpace, stacks, (size_t)(numberOfCores - 1));\n',
     '',
     'the stacks left mapped when the trampoline page cannot be mapped'),
    ('timer_clock_test', 'RTC_SOURCE', 'kernel/arch/x86/timer/rtc.c',
     '    oserr = __DisableRtc(cmos);\n    if (oserr != OS_EOK) {',
     '    oserr = __DisableRtc(cmos);\n    if (0) {',
     'the RTC set up although it could not be disabled'),
    ('timer_clock_test', 'RTC_SOURCE', 'kernel/arch/x86/timer/rtc.c',
     '''        oserr = __RTCConfigure(&g_cmos, &(UInteger64_t) {.QuadPart = 1000});
        if (oserr != OS_EOK) {''',
     '''        oserr = __RTCConfigure(&g_cmos, &(UInteger64_t) {.QuadPart = 1000});
        if (0) {''',
     'the RTC started without a frequency'),
    ('timer_clock_test', 'PIT_SOURCE', 'kernel/arch/x86/timer/pit.c',
     '''        oserr = PITConfigure(&g_pit, &(UInteger64_t) { .QuadPart = 1000 });
        if (oserr != OS_EOK) {''',
     '''        oserr = PITConfigure(&g_pit, &(UInteger64_t) { .QuadPart = 1000 });
        if (0) {''',
     'the PIT started without a frequency'),
    ('smp_trampoline_test', 'SMP_SOURCE', 'kernel/arch/x86/smp/smp.c',
     '    if (oserr != OS_EOK) {\n        ERROR("SmpApplicationCoreEntry',
     '    if (0) {\n        ERROR("SmpApplicationCoreEntry',
     'a core without the register groups of the boot core runs threads'),
    ('smp_trampoline_test', 'SMP_SOURCE', 'kernel/arch/x86/smp/smp.c',
     '    for (;;) {\n        ArchProcessorHalt();\n    }\n',
     '    ArchProcessorHalt();\n',
     'such a core goes on after a non-maskable interrupt'),
    ('smp_trampoline_test', 'SMP_SOURCE', 'kernel/arch/x86/smp/smp.c',
     '    oserr = CpuSmepEnable();\n    if (oserr != OS_EOK) {',
     '    oserr = CpuSmepEnable();\n    if (0) {',
     'a core without the SMEP of the boot core runs threads'),
    ('smp_trampoline_test', 'SMP_SOURCE', 'kernel/arch/x86/smp/smp.c',
     '    oserr = CpuSmepEnable();\n', '    oserr = OS_EOK;\n',
     'SMEP not set up on the other cores (the code from before)'),
    ('smp_trampoline_test', 'SMP_SOURCE', 'kernel/arch/x86/smp/smp.c',
     '    // that rely on being able to retrieve the core id. Again we can do this as we are running\n',
     '    if (oserr != OS_EOK) ERROR("early");\n',
     'such a core logs before its APIC is set up'),
    ('smp_trampoline_test', 'SMP_SOURCE', 'kernel/arch/x86/smp/smp.c',
     '        ERROR(" > core %" PRIuIN " did not complete startup", coreId);\n',
     '',
     'nobody reports a core that did not come up'),
    ('smp_trampoline_test', 'SMP_SOURCE', 'kernel/arch/x86/smp/smp.c',
     '    status = X86ZeroingPageCreate(core);\n', '    status = OS_EOK;\n',
     'a core started without the address for zeroing pages'),
    ('smp_trampoline_test', 'SMP_SOURCE', 'kernel/arch/x86/smp/smp.c',
     '    if (status != OS_EOK) {\n        ERROR(" > failed to prepare core',
     '    if (0) {\n        ERROR(" > failed to prepare core',
     'a core started although it has no address for zeroing pages'),
)


# The start code takes the top of a stack and adds the step in one locked instruction. The step is
# larger than a stack, so the start code must not use it for anything else.
START_CODE = 'boot/bios/ap.asm'
CLAIMS = (r'mov\s+rax, \[rel dRunStackSize\]\n\s*lock xadd \[rel dRunStackAddress\], rax\n',
          r'mov\s+eax, \[ebx \+ dRunStackSize\]\n\s*lock xadd \[ebx \+ dRunStackAddress\], eax\n')
START_CODE_MUTATIONS = (
    ('lock xadd [rel dRunStackAddress], rax', 'xadd [rel dRunStackAddress], rax', 'a stack taken without the lock on AMD64'),
    ('lock xadd [ebx + dRunStackAddress], eax', 'xadd [ebx + dRunStackAddress], eax', 'a stack taken without the lock on i386'),
    ('    mov rsp, rax\n', '    mov rsp, rax\n    mov rcx, [rel dRunStackSize]\n', 'the step used for something else'),
)


def start_code_problem(text):
    text = re.sub(r'[ \t]*;[^\n]*', '', text)
    for claim in CLAIMS:
        if len(re.findall(claim, text)) != 1:
            return 'a core does not take its stack with one locked xadd'
    for name in ('dRunStackSize', 'dRunStackAddress'):
        if len(re.findall(rf'\b{name}\b', text)) != 3: # two claims and the variable itself
            return f'{name} is used in another place'
    return None


def compile_flags():
    flags = [os.environ.get('CC', 'clang'), '-std=gnu11', '-fms-extensions',
             '-DMOLLENOS', '-DVALI', '-D__LIBDS_KERNEL__', '-DKERNELAPI=',
             '-DKERNELABI=', '-DSERVICEAPI=', '-DSERVICEABI=', '-D__time64_t=int64_t',
             '-DNDEBUG', '-Wno-macro-redefined']
    if os.name != 'nt':
        flags += ['-fsanitize=undefined', '-fno-sanitize-recover=all']
    for include in ('kernel/include', 'kernel/arch/x86/cpu/include', 'kernel/arch/x86/memory/include', 'kernel/arch/x86/descriptors/include', 'kernel/arch/x86/interrupts/apic/include', 'kernel/arch/x86/timer', 'boot/include', 'librt/libc/include',
                    'librt/libos/include', 'librt/libddk/system/include', 'librt/libds/include',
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
        start_code = (ROOT / START_CODE).read_text()
        problem = start_code_problem(start_code)
        if problem is not None:
            raise SystemExit(f'{START_CODE}: {problem}')
        if not args.mutation_check:
            return
        rejected = 0
        for before, after, reason in START_CODE_MUTATIONS:
            assert start_code.count(before) == 1, before
            problem = start_code_problem(start_code.replace(before, after))
            if problem is None:
                raise RuntimeError('Undetected regression: ' + reason)
            rejected += 1
            print(f'Rejected mutation: {reason} ({problem})', flush=True)
        for test, macro, source, before, after, reason, *expected in MUTATIONS:
            text = (ROOT / source).read_text()
            # A mutation of several places has a list of (text, new text).
            for old, new in before if after is None else ((before, after),):
                assert text.count(old) == 1, old
                text = text.replace(old, new)
            mutant = output / Path(source).name
            mutant.write_text(text)
            binary = output / (test + '-mutant')
            subprocess.run(flags + [f'-D{macro}="{mutant.as_posix()}"',
                                    str(ROOT / 'testing' / (test + '.c')), '-o', str(binary)], check=True)
            result = subprocess.run([str(binary)], capture_output=True, text=True)
            if result.returncode == 0:
                raise RuntimeError('Undetected regression: ' + reason)
            if expected and expected[0] not in result.stdout:
                raise RuntimeError(f'Rejected for another reason: {reason}\n{result.stdout}{result.stderr}')
            rejected += 1
            failure = (result.stdout + result.stderr).strip().splitlines()
            print(f'Rejected mutation: {reason} ({failure[-1] if failure else "crashed"})', flush=True)
        print(f'{rejected} mutations rejected')


if __name__ == '__main__':
    main()
