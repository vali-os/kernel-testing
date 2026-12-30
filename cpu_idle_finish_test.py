#!/usr/bin/env python3
"""Check that an idle core finishes a thread that ended before it sleeps.

The runner builds cpu_idle_finish_test.c, which runs CpuCoreIdleStep,
CpuCoreEnterInterrupt and CpuCoreDeferFinish of kernel/components/cpu.c on a
model of one core. An interrupt that ends a thread is raised at every point of
the idle step in turn.

It also reads the sources that a host cannot run. The three idle loops must call
CpuCoreIdleStep, and nothing else may call ArchProcessorIdle. The x86 halt must be
STI and HLT with nothing between them, and the AArch64 halt must unmask IRQs
after WFI.

Set CC to the compiler (clang by default). --mutation-check breaks each rule in
a copy of the source and requires the check to fail.
"""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile

import x86_modules

ROOT = Path(__file__).resolve().parents[1]
CPU = 'kernel/components/cpu.c'
THREADS = 'kernel/threads/threads.c'
MACHINE = 'kernel/machine.c'
X86_CPU = x86_modules.source('cpu', 'cpu.c')
X64_IRQ = x86_modules.source('exceptions', 'irq-x64.s')
X32_IRQ = x86_modules.source('exceptions', 'irq-x32.s')
ARM64_CPU = 'kernel/arch/aarch64/cpu/cpu.c'

# The files with an idle loop. Each has one.
IDLE_LOOPS = (CPU, THREADS, MACHINE)

DISABLE = '    (void)ArchIrqStateDisable();\n'
ACTIVE = '        InterruptSetActiveStatus(1);\n'
INACTIVE = '        InterruptSetActiveStatus(0);\n'
CHECK = '    if (core->PendingFinish != UUID_INVALID) {\n'
NO_CHECK = '    if (0) {\n'
MARKED_FINISH = ACTIVE + '        __FinishPendingThread(core);\n' + INACTIVE
ENABLE = '    (void)ArchIrqStateEnable();\n'
# The same check, for a place after the halt.
LATE_CHECK = DISABLE + CHECK + MARKED_FINISH + '    }\n' + ENABLE
HALT = '    ArchProcessorIdle();\n'
CLEAR = '    core->PendingFinish = UUID_INVALID;\n'
FINISH = '    ThreadingFinish(pendingFinish);\n'

# Each mutation breaks one rule and must make the test or a source check fail:
# (file, replacements of text that occurs once, reason).
MUTATIONS = [
    (CPU, [(CHECK, NO_CHECK)], 'the idle step does not look for an ended thread'),
    (CPU, [(CHECK, NO_CHECK), (HALT, HALT + LATE_CHECK)], 'the idle step looks for an ended thread after the halt'),
    (CPU, [(CLEAR + FINISH, FINISH)], 'the slot is not cleared'),
    (CPU, [(CLEAR + FINISH, FINISH + CLEAR)], 'the slot is cleared after the finish'),
    (CPU, [(DISABLE, '')], 'the idle step runs with interrupts on'),
    (CPU, [(DISABLE, ''), (HALT, DISABLE + HALT)], 'interrupts are turned off after the check'),
    (CPU, [(HALT, ENABLE + DISABLE + HALT)], 'an interrupt can come between the check and the halt'),
    (CPU, [(HALT, ENABLE + HALT)], 'interrupts are turned on before the halt'),
    (CPU, [(MARKED_FINISH, '        __FinishPendingThread(core);\n')], 'a wake inside the finish can switch away from the idle thread'),
    (CPU, [(MARKED_FINISH, ACTIVE + '        __FinishPendingThread(core);\n')], 'the core stays marked as handling an interrupt'),
    (CPU, [('    if (core->InterruptNesting == 1) {\n        __FinishPendingThread(core);\n    }\n', '')],
     'the interrupt entry finishes nothing'),
    (CPU, [('    if (core->InterruptNesting == 1) {\n', '    if (core->InterruptNesting >= 1) {\n')],
     'a nested interrupt entry finishes the thread'),
    (CPU, [('\t\tCpuCoreIdleStep();\n', '\t\tArchProcessorIdle();\n')], 'the loop of a started core halts without the check'),
    (THREADS, [('            CpuCoreIdleStep();\n', '            ArchProcessorIdle();\n')],
     'the loop of an idle thread halts without the check'),
    (MACHINE, [('        CpuCoreIdleStep();\n', '        ArchProcessorIdle();\n')],
     'the loop of the boot core halts without the check'),
    (X86_CPU, [('\t__sti_hlt();\n', '\t__hlt();\n')], 'the x86 halt leaves interrupts off'),
    (X64_IRQ, [('\tsti\n\thlt\n', '\tsti\n\tnop\n\thlt\n')], 'the x64 halt can lose an interrupt'),
    (X32_IRQ, [('    sti\n    hlt\n', '    hlt\n    sti\n')], 'the x32 halt runs with interrupts off'),
    (ARM64_CPU, [('"wfi\\nmsr daifclr, %0\\nisb"', '"msr daifclr, %0\\nisb\\nwfi"')],
     'the AArch64 halt can lose an interrupt'),
    (ARM64_CPU, [('"wfi\\nmsr daifclr, %0\\nisb"', '"wfi\\nmsr daifclr, %0"')],
     'the AArch64 halt does not wait for the unmask'),
]


def flags():
    result = [os.environ.get('CC', 'clang'), '-std=gnu11', '-fms-extensions', '-DMOLLENOS', '-DVALI',
              '-D__LIBDS_KERNEL__', '-DKERNELAPI=', '-DKERNELABI=', '-DSERVICEAPI=', '-DSERVICEABI=',
              '-D__time64_t=int64_t', '-Wno-macro-redefined', '-fuse-ld=lld', '-ffunction-sections',
              '-fdata-sections', '-Wl,--gc-sections', '-g', '-I', str(ROOT / 'kernel/components')]
    for include in ('kernel/include', 'boot/include', 'librt/libc/include', 'librt/libos/include',
                    'librt/libddk/system/include', 'librt/libds/include', 'librt/libgracht/include',
                    'librt/libacpi/source/include'):
        result += ['-I', str(ROOT / include)]
    return result


def run_model(output, cpu_source):
    """Returns the failure of the model test, or None. A build error is no test failure."""
    binary = output / 'cpu-idle-finish'
    subprocess.run(flags() + [f'-DCPU_SOURCE="{Path(cpu_source).as_posix()}"',
                              str(ROOT / 'testing/cpu_idle_finish_test.c'), '-o', str(binary)], check=True)
    result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=60)
    if result.returncode == 0:
        return None
    return (result.stdout + result.stderr).strip() or f'exit {result.returncode}'


def shared_kernel_sources():
    """Every C file of the kernel outside the architecture directories."""
    return [path.relative_to(ROOT).as_posix() for path in (ROOT / 'kernel').rglob('*.c')
            if 'arch' not in path.relative_to(ROOT / 'kernel').parts]


def function_body(text, name):
    match = re.search(r'^' + name + r'\(void\)\n\{\n(.*?)^\}', text, re.M | re.S)
    assert match, f'{name} not found'
    return re.sub(r'//[^\n]*', '', match[1])


def assembly_body(text, label):
    """The instructions of an assembly function, up to and with its ret."""
    match = re.search(r'^' + label + r':\n(.*?\bret\b)', text, re.M | re.S)
    assert match, f'{label} not found'
    lines = (line.split(';')[0].strip() for line in match[1].splitlines())
    return [line for line in lines if line]


def check_sources(read):
    """Returns the first rule that the sources break, or None. read gives the text of a file."""
    for path in shared_kernel_sources():
        text = re.sub(r'//[^\n]*', '', read(path))
        calls = len(re.findall(r'\bArchProcessorIdle\(\)', text))
        if calls != (1 if path == CPU else 0):
            return f'{path}: {calls} calls of ArchProcessorIdle'
        loops = len(re.findall(r'for \(;;\) \{\s*CpuCoreIdleStep\(\);\s*\}', text))
        if loops != (1 if path in IDLE_LOOPS else 0):
            return f'{path}: {loops} idle loops'

    if function_body(read(X86_CPU), 'ArchProcessorIdle').split() != ['__sti_hlt();']:
        return f'{X86_CPU}: ArchProcessorIdle is not one STI and HLT'
    for path, label in ((X64_IRQ, '__sti_hlt'), (X32_IRQ, '___sti_hlt')):
        if assembly_body(read(path), label) != ['sti', 'hlt', 'ret']:
            return f'{path}: {label} is not STI, HLT and RET'
    if '"wfi\\nmsr daifclr, %0\\nisb" :: "i"(ARM64_DAIF_IRQ)' not in function_body(read(ARM64_CPU), 'ArchProcessorIdle'):
        return f'{ARM64_CPU}: ArchProcessorIdle does not unmask IRQs after WFI'
    return None


def check(output, path, text):
    """Runs both checks with the text in place of the file at path. Returns the failure or None."""
    def read(name):
        return text if name == path else (ROOT / name).read_text()

    failure = check_sources(read)
    if failure is not None or path != CPU:
        return failure
    source = output / 'cpu.c'
    source.write_text(text)
    return run_model(output, source)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='vali-cpu-idle-finish-') as directory:
        output = Path(directory)
        failure = check(output, CPU, (ROOT / CPU).read_text())
        if failure is not None:
            raise SystemExit('CPU idle finish test failed: ' + failure)
        print('CPU idle finish: an ended thread is finished before the core sleeps', flush=True)
        if not args.mutation_check:
            return
        for path, replacements, reason in MUTATIONS:
            text = (ROOT / path).read_text()
            for before, after in replacements:
                assert text.count(before) == 1, f'{reason}: {before!r} occurs {text.count(before)} times'
                text = text.replace(before, after)
            failure = check(output, path, text)
            if failure is None:
                raise SystemExit('mutation not caught: ' + reason)
            print(f'Rejected mutation: {reason} ({failure.splitlines()[0]})', flush=True)
        print(f'{len(MUTATIONS)} mutations rejected')


if __name__ == '__main__':
    main()
