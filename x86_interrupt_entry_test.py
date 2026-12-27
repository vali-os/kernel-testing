#!/usr/bin/env python3
"""Build x86_interrupt_entry_test.c and reject mutations of the C entry of the
x86 interrupts (kernel/arch/x86/interrupts/entry.c).

The test runs X86InterruptHandle with the production dispatch.c and cpu.c against
a model of one core and its local APIC. It checks that the task priority register
(TPR) holds the vector while its handlers run, that a nested interrupt gives the
TPR the value it found, and that the outer interrupt gives it the priority of the
core's thread, also after the scheduler selected another one. It runs once with
and once without nested interrupts.

The runner also reads the sources that a host cannot run. Both stubs in _irq.s
must call X86InterruptHandle, no other x86 file may call InterruptHandle, and no
shared file may name a task priority.

Set CC to the compiler (clang by default). --mutation-check breaks each rule in
a copy of the source and requires the check to fail."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
ENTRY = 'kernel/arch/x86/interrupts/entry.c'
DISPATCH = 'kernel/interrupts/core/dispatch.c'
CPU = 'kernel/components/cpu.c'
X64_IRQ = 'kernel/arch/x86/x64/_irq.s'
X32_IRQ = 'kernel/arch/x86/x32/_irq.s'
SOURCES = {ENTRY: 'ENTRY_SOURCE', DISPATCH: 'DISPATCH_SOURCE', CPU: 'CPU_SOURCE'}
SHARED = ('kernel/components', 'kernel/interrupts')

RAISE = '    ApicSetTaskPriority((uint32_t)tableIndex);\n'
READ = '    entryPriority = ApicGetTaskPriority();\n'
KEEP = ('    if (!InterruptGetActiveStatus()) {\n'
        '        CpuCoreSetPriority(core, (int)entryPriority);\n'
        '    }\n')
HANDLE = '    context = InterruptHandle(context, tableIndex);\n'
NESTED_EXIT = '        ApicSetTaskPriority(entryPriority);\n'
OUTER_EXIT = '        ApicSetTaskPriority((uint32_t)CpuCorePriority(core));\n'
LOWER = '    if (InterruptGetActiveStatus()) {\n' + NESTED_EXIT + '    } else {\n' + OUTER_EXIT + '    }\n'

# Each mutation breaks one rule and must make the test or a source check fail:
# (file, replacements of text that occurs once, reason).
MUTATIONS = [
    (ENTRY, [(RAISE, '')], 'the TPR is not raised'),
    (ENTRY, [(READ + RAISE, RAISE + READ)], 'the TPR is read after it was raised'),
    (ENTRY, [(RAISE, ''), (HANDLE, HANDLE + RAISE)], 'the TPR is raised after the handlers'),
    (ENTRY, [(KEEP, '')], 'the priority of the interrupted thread is not kept'),
    (ENTRY, [(KEEP, '    CpuCoreSetPriority(core, (int)entryPriority);\n')],
     'a nested entry replaces the priority of the thread'),
    (ENTRY, [(KEEP, ''), (HANDLE, HANDLE + '    if (!InterruptGetActiveStatus()) {\n'
                                           '        CpuCoreSetPriority(core, (int)entryPriority);\n    }\n')],
     'the priority of the selected thread is replaced'),
    (ENTRY, [(NESTED_EXIT, OUTER_EXIT)], 'a nested exit gives the TPR the priority of the thread'),
    (ENTRY, [(OUTER_EXIT, NESTED_EXIT)], 'the outer exit ignores the selected thread'),
    (ENTRY, [(LOWER, '')], 'the TPR is not lowered'),
    (ENTRY, [(LOWER, ''), (HANDLE, LOWER + HANDLE)], 'the TPR is lowered before the handlers'),
    (DISPATCH, [('    ArchInterruptAcknowledge(interruptSource, tableIndex);\n', ''),
                ('    CpuCoreEnterInterrupt(context);\n',
                 '    CpuCoreEnterInterrupt(context);\n    ArchInterruptAcknowledge(INTERRUPT_NONE, tableIndex);\n'),
                ('    int interruptSource;\n\n', '    int interruptSource;\n\n    (void)interruptSource;\n')],
     'the EOI comes before the handlers'),
    (CPU, [('        InterruptSetActiveStatus(0);\n    }\n    return InterruptContext;', '    }\n    return InterruptContext;')],
     'the outer exit leaves the core marked as active'),
    (X64_IRQ, [('\tcall X86InterruptHandle\n', '\tcall InterruptHandle\n')], 'the x64 stub skips the entry'),
    (X32_IRQ, [('    call _X86InterruptHandle ;', '    call _InterruptHandle ;')], 'the x32 stub skips the entry'),
]


def flags():
    result = [os.environ.get('CC', 'clang'), '-std=gnu11', '-fms-extensions', '-DMOLLENOS', '-DVALI',
              '-D__LIBDS_KERNEL__', '-DKERNELAPI=', '-DKERNELABI=', '-DSERVICEAPI=', '-DSERVICEABI=',
              '-D__time64_t=int64_t', '-D__amd64__', '-Wno-macro-redefined', '-fuse-ld=lld', '-ffunction-sections',
              '-fdata-sections', '-Wl,--gc-sections', '-fsanitize=undefined', '-fno-sanitize-recover=all', '-g',
              '-I', str(ROOT / 'kernel/components'), '-I', str(ROOT / 'kernel/interrupts/core')]
    for include in ('kernel/include', 'kernel/interrupts/resources/include', 'kernel/interrupts/controller/include',
                    'kernel/interrupts/chain/include', 'kernel/interrupts/core/include',
                    'kernel/arch/x86/interrupts/apic/include', 'boot/include', 'librt/libc/include',
                    'librt/libos/include', 'librt/libddk/include', 'librt/libds/include',
                    'librt/libgracht/include', 'librt/libacpi/source/include'):
        result += ['-I', str(ROOT / include)]
    return result


def run_model(output, sources):
    """Returns the output of the test and its failure or None. A build error is no test failure."""
    lines = []
    for nested in ([], ['-D__OSCONFIG_NESTED_INTERRUPTS']):
        binary = output / 'x86-interrupt-entry'
        command = flags() + nested
        for path, macro in SOURCES.items():
            command.append(f'-D{macro}="{Path(sources.get(path, ROOT / path)).as_posix()}"')
        subprocess.run(command + [str(ROOT / 'testing/x86_interrupt_entry_test.c'), '-o', str(binary)], check=True)
        result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=60)
        if result.returncode != 0:
            return lines, (result.stdout + result.stderr).strip() or f'exit {result.returncode}'
        lines.append(result.stdout.strip())
    return lines, None


def code(text, comment):
    """The text without the comments that start with the given marker."""
    return re.sub(comment + r'[^\n]*', '', re.sub(r'/\*.*?\*/', '', text, flags=re.S))


def check_sources(read):
    """Returns the first rule that the sources break, or None. read gives the text of a file."""
    for path, prefix in ((X64_IRQ, ''), (X32_IRQ, '_')):
        text = code(read(path), ';')
        if len(re.findall(r'\bcall ' + prefix + r'X86InterruptHandle\b', text)) != 1:
            return f'{path}: the interrupt stub does not call X86InterruptHandle'
        if re.search(r'\b' + prefix + r'InterruptHandle\b', text):
            return f'{path}: the interrupt stub names InterruptHandle'

    for source in sorted((ROOT / 'kernel/arch/x86').rglob('*.c')):
        path = source.relative_to(ROOT).as_posix()
        calls = len(re.findall(r'\bInterruptHandle\(', code(read(path), '//')))
        if calls != (1 if path == ENTRY else 0):
            return f'{path}: {calls} calls of InterruptHandle'

    for directory in SHARED:
        for source in sorted((ROOT / directory).rglob('*.[ch]')):
            path = source.relative_to(ROOT).as_posix()
            if re.search(r'\b(ArchInterrupt|Apic)\w*Priority\b', code(read(path), '//')):
                return f'{path}: shared code changes the task priority'
    return None


def check(output, path, text):
    """Runs both checks with the text in place of the file at path."""
    def read(name):
        return text if name == path else (ROOT / name).read_text()

    failure = check_sources(read)
    if failure is not None or path not in SOURCES:
        return [], failure
    # The copies include headers next to the original, which are on the include path.
    source = output / Path(path).name
    source.write_text(text)
    return run_model(output, {path: source})


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='vali-x86-interrupt-entry-') as directory:
        output = Path(directory)
        lines, failure = check(output, ENTRY, (ROOT / ENTRY).read_text())
        if failure is not None:
            raise SystemExit('x86 interrupt entry test failed: ' + failure)
        print('\n'.join(lines), flush=True)
        if not args.mutation_check:
            return
        for path, replacements, reason in MUTATIONS:
            text = (ROOT / path).read_text()
            for before, after in replacements:
                assert text.count(before) == 1, f'{reason}: {before!r} occurs {text.count(before)} times'
                text = text.replace(before, after)
            _, failure = check(output, path, text)
            if failure is None:
                raise SystemExit('mutation not caught: ' + reason)
            print(f'Rejected mutation: {reason} ({failure.splitlines()[0]})', flush=True)
        print(f'{len(MUTATIONS)} mutations rejected')


if __name__ == '__main__':
    main()
