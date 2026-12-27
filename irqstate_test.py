#!/usr/bin/env python3
"""Build irqstate_test.c for AArch64 and x86 and reject mutations of the functions
that disable, enable, save and restore the interrupts of a CPU.

A program can't change DAIF, so the AArch64 functions are cut out of
interrupts.c, and each of their accesses to DAIF becomes a call into a model. The
runner knows every form of access. A new one makes it stop.

The runner also reads the kernel sources: no code outside the architecture
directories may test or compare a saved state (irqstate_t). Its value means
something else on each architecture.

Set CC to the compiler (clang by default)."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'testing'))
import arm64_modules

ARM64 = arm64_modules.source('interrupts', 'interrupts.c')
X86 = 'kernel/arch/x86/interrupts/irqstate.c'

# The accesses to DAIF, and the calls of the model that stand in for them.
DAIF_ACCESSES = (
    (r'__asm__ volatile\("mrs %0, daif" : "=r"\((\w+)\)\);', r'\1 = __ReadDaif();'),
    (r'__asm__ volatile\("msr daif, %0" :: "r"\((.+)\) : "memory"\);', r'__WriteDaif(\1);'),
    (r'__asm__ volatile\("msr daifset, %0" :: "i"\((\w+)\) : "memory"\);', r'__SetDaif(\1);'),
    (r'__asm__ volatile\("msr daifclr, %0" :: "i"\((\w+)\) : "memory"\);', r'__ClearDaif(\1);'),
)

RESTORE = ('    if (state & ARM64_DAIF_IRQ_MASK) {\n        return InterruptDisable();\n    }\n'
           '    return InterruptEnable();\n')

# Each mutation breaks one rule and must make the test fail:
# (file, text, replacement, reason).
MUTATIONS = [
    (ARM64, RESTORE, '    irqstate_t previous = InterruptSaveState();\n\n'
     '    __asm__ volatile("msr daif, %0" :: "r"((uint64_t)state) : "memory");\n    return previous;\n',
     'AArch64: the restore changes the masks of the other exceptions'),
    (ARM64, '    if (state & ARM64_DAIF_IRQ_MASK) {', '    if (!(state & ARM64_DAIF_IRQ_MASK)) {',
     'AArch64: the restore reads the bit the wrong way round'),
    (ARM64, '    if (state & ARM64_DAIF_IRQ_MASK) {', '    if (state) {',
     'AArch64: the restore takes another mask for the IRQ mask'),
    (ARM64, '    return (InterruptSaveState() & ARM64_DAIF_IRQ_MASK) != 0;', '    return InterruptSaveState() != 0;',
     'AArch64: another mask counts as disabled interrupts'),
    (ARM64, '    return (InterruptSaveState() & ARM64_DAIF_IRQ_MASK) != 0;',
     '    return (InterruptSaveState() & ARM64_DAIF_IRQ_MASK) == 0;', 'AArch64: disabled is reported as enabled'),
    (X86, '    if (State != 0) {', '    if (State == 0) {', 'x86: the restore reads the state the wrong way round'),
    (X86, '    return !InterruptSaveState();', '    return InterruptSaveState();', 'x86: disabled is reported as enabled'),
    (X86, '    irqState = InterruptSaveState();\n    __cli();', '    __cli();\n    irqState = InterruptSaveState();',
     'x86: the disable answers the state after it'),
]


def arm64_functions(text):
    """The five functions, with the model in place of DAIF."""
    match = re.search(r'^irqstate_t\nInterruptSaveState\(.*?^InterruptIsDisabled\(.*?^\}\n', text, re.M | re.S)
    assert match, 'the interrupt state functions are not found'
    code = match[0]
    for access, call in DAIF_ACCESSES:
        code = re.sub(access, call, code)
    assert '__asm__' not in code, 'unknown access to DAIF'
    return code


def failure_of(directory, path, text, mutated):
    """Builds and runs the test for the file. Returns the failure or None."""
    source = directory / 'irqstate.c'
    source.write_text(arm64_functions(text) if path == ARM64 else text)
    binary = directory / 'irqstate-test'
    command = [os.environ.get('CC', 'clang'), '-std=c11', '-fms-extensions', '-DKERNELAPI=', '-DKERNELABI=',
               '-D__time64_t=int64_t', '-Wall', '-Werror', '-Wno-macro-redefined', '-Wno-unused-function',
               '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-g',
               '-DTEST_ARM64' if path == ARM64 else '-DTEST_X86', f'-DIRQSTATE_SOURCE="{source.as_posix()}"']
    for include in ('kernel/include', 'librt/libc/include', 'librt/libos/include', 'librt/libddk/include',
                    'librt/libds/include'):
        command += ['-I', str(ROOT / include)]
    subprocess.run(command + [str(ROOT / 'testing/irqstate_test.c'), '-o', str(binary)], check=True)
    result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=30)
    if result.returncode == 0:
        if not mutated:
            print(result.stdout.strip(), flush=True)
        return None
    return (result.stdout + result.stderr).strip().splitlines()[0]


def state_readers(files):
    """Returns the lines that test, compare or compute with a saved interrupt state."""
    found = []
    for path, text in files:
        code = re.sub(r'//[^\n]*', '', re.sub(r'/\*.*?\*/', lambda match: '\n' * match[0].count('\n'), text, flags=re.S))
        names = set(re.findall(r'\birqstate_t\s+(\w+)\b(?!\()', code)) | {'IrqState'}
        state = r'(?:\w+(?:->|\.))?\b(?:' + '|'.join(sorted(names)) + r')\b'
        call = r'\bInterrupt(?:SaveState|Disable|Enable|RestoreState)\s*\([^()]*\)'
        value = '(?:' + state + '|' + call + ')'
        # A condition on the value, an operator beside it, or a log argument.
        misuse = re.compile(r'(?:\b(?:if|while|switch)\s*\(\s*!?\s*' + value + r'\s*(?:\)|&&|\|\|))'
                            r'|(?:!\s*' + value + r')'
                            r'|(?:' + value + r'\s*(?:==|!=|<=|>=|<|>|&|\||\^|\+|-(?!>)|\?))'
                            r'|(?:(?:==|!=|<=|>=|[^&]&|\||\^|\+)\s*' + value + r')'
                            r'|(?:\b(?:TRACE|DEBUG|WARNING|ERROR)\([^;]*,\s*' + value + r')')
        for number, line in enumerate(code.splitlines(), 1):
            if misuse.search(line):
                found.append(f'{path}:{number}: {line.strip()}')
    return found


def shared_sources():
    for directory in ('kernel', 'librt/libds'):
        for path in sorted((ROOT / directory).rglob('*.[ch]')):
            name = path.relative_to(ROOT).as_posix()
            if not name.startswith(('kernel/arch/aarch64/interrupts/interrupts.c', X86)):
                yield name, path.read_text(errors='replace')


# Code that reads a saved state, which state_readers must find.
READER_MUTATIONS = (
    ('kernel/sync/spinlock.c', '    InterruptRestoreState(irqState);\n}\n',
     '    if (irqState) {\n        InterruptEnable();\n    }\n}\n', 'a saved state is tested'),
    ('kernel/sync/spinlock.c', '    InterruptRestoreState(irqState);\n}\n',
     '    assert(spinlock->IrqState == 1);\n}\n', 'a saved state is compared'),
    ('kernel/sync/spinlock.c', '    irqState = spinlock->IrqState;\n',
     '    irqState = !InterruptSaveState();\n', 'the current state is read from a saved one'),
)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()
    files = dict(shared_sources())
    readers = state_readers(files.items())
    if readers:
        raise SystemExit('a saved interrupt state is interpreted:\n' + '\n'.join(readers))
    print('Interrupt state: no kernel code interprets a saved state', flush=True)
    with tempfile.TemporaryDirectory(prefix='vali-irqstate-') as directory:
        directory = Path(directory)
        for path in (ARM64, X86):
            failure = failure_of(directory, path, (ROOT / path).read_text(), False)
            if failure is not None:
                raise SystemExit(f'interrupt state test failed for {path}: {failure}')
        if not args.mutation_check:
            return
        for path, before, after, reason in MUTATIONS:
            original = (ROOT / path).read_text()
            assert original.count(before) == 1, reason
            failure = failure_of(directory, path, original.replace(before, after), True)
            if failure is None:
                raise SystemExit('mutation not caught: ' + reason)
            print(f'Rejected mutation: {reason} ({failure})', flush=True)
    for path, before, after, reason in READER_MUTATIONS:
        # The text can occur more than once. The last place is changed.
        position = files[path].rindex(before)
        mutant = files[path][:position] + after + files[path][position + len(before):]
        if not state_readers([(path, mutant)]):
            raise SystemExit('mutation not caught: ' + reason)
        print('Rejected mutation: ' + reason, flush=True)
    print(f'{len(MUTATIONS) + len(READER_MUTATIONS)} mutations rejected')


if __name__ == '__main__':
    main()
