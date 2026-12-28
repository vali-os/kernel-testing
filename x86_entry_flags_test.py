#!/usr/bin/env python3
"""Check that the kernel does not run with the direction flag of a program on x86.

The flag makes the string instructions of the CPU run downwards. A program can set it, and an
interrupt, an exception or a system call leaves it as it is. The compiler expects it to be clear
and uses string instructions to copy structures, so each entry must clear it before the first C
function.

x86_entry_flags_test.c runs the production _irq.s of AMD64 and i386 in a host program and enters
through every vector and through the system call with the flag set. The handler must find it
clear, a copy there must go upwards, and the program must get its own flag back. Instructions
that a program may not run are left out for that: cli, sti and swapgs, and on i386 the loads of
the kernel segments. The runner also reads the object code that nasm makes with the flags of the
kernel. In each entry one CLD must come before the first call, and no string instruction before it.

A host without 32-bit libraries leaves the run for i386 out, and the output says so.
--mutation-check breaks each rule in a copy of the files and requires that a check of that rule
fails. Needs nasm, llvm-objdump and clang. CC names another clang."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
HARNESS = 'testing/x86_entry_flags_test.c'
IRQ = {64: 'kernel/arch/x86/exceptions/irq-x64.s', 32: 'kernel/arch/x86/exceptions/irq-x32.s'}
ENTRIES = ('exception_common', 'irq_common', 'syscall_entry')
TIMEOUT = 60

# The loads of the kernel segments in save_state of i386.
SEGMENTS = [f'    mov {segment}, ax\n' for segment in ('ds', 'es', 'fs', 'gs')]
STRING = re.compile(r'(rep|movs[bwlq]\b|stos[bwlq]\b|lods[bwlq]\b|scas[bwlq]\b|cmps[bwlq]\b)')

EXCEPTION = '    cld\n'
MACRO_64, MACRO_32 = '    push rsi\n    push rdi\n', '    pushad\n'
INTERRUPT = '    cld ; the direction flag, see {0}exception_common\n\n\t; Set current stack as argument 1\n\t; Set tableindex'
SYSCALL = {64: '    cld ; the direction flag, see exception_common\n    \n',
           32: '    cld ; the direction flag, see _exception_common\n\n\t; Set current stack as argument 1\n    push esp\n'}


def dropped(text):
    return text, re.sub(r'    cld[^\n]*\n', '', text)


# (reason, rule that must fail, {word size: (text, replacement)}). Each text is in its file once.
MUTATIONS = [
    ('exceptions keep the flag', 'flag', {64: dropped(EXCEPTION), 32: dropped(EXCEPTION)}),
    ('interrupts keep the flag', 'flag', {64: dropped(INTERRUPT.format('')), 32: dropped(INTERRUPT.format('_'))}),
    ('system calls keep the flag', 'flag', {bits: dropped(SYSCALL[bits]) for bits in IRQ}),
    ('exceptions clear the flag behind the handler', 'copy', {
        64: ('    call ExceptionEntry\n', '    std\n    call ExceptionEntry\n    cld\n'),
        32: ('    call _ExceptionEntry ;', '    std\n    call _ExceptionEntry ;')}),
    ('the saved flags lose the flag', 'program', {
        64: (MACRO_64, MACRO_64 + '    btr dword [rsp + 160], 10\n'), 32: (MACRO_32, MACRO_32 + '    btr dword [esp + 64], 10\n')}),
    ('a string instruction before the flag is cleared', 'object', {
        64: ('    cld\n', '    lodsb\n    cld\n'), 32: ('    cld\n', '    lodsb\n    cld\n')}),
]


def run(command, what):
    """Runs a build step. An error stops the runner, as it says nothing about the kernel."""
    result = subprocess.run([str(part) for part in command], capture_output=True, text=True, timeout=120)
    if result.returncode != 0:
        raise SystemExit(f'x86_entry_flags_test: cannot build {what}:\n{result.stdout}{result.stderr}')
    return result.stdout


def can_run_32_bit(directory):
    source = directory / 'probe.c'
    source.write_text('#include <stdio.h>\nint main(void) { return sizeof(void*) == 4 ? 0 : 1; }\n')
    binary = directory / 'probe'
    try:
        subprocess.run([os.environ.get('CC', 'clang'), '-m32', str(source), '-o', str(binary)], check=True,
                       capture_output=True, timeout=60)
        return subprocess.run([str(binary)], timeout=10).returncode == 0
    except (OSError, subprocess.CalledProcessError):
        return False


def check_object(directory, bits, text):
    """Reads the object code of the entries. Returns the broken rules as FAIL lines."""
    source, target = directory / f'object{bits}.s', directory / f'object{bits}.obj'
    source.write_text(text)
    run(['nasm', '-Xvc', '-f', f'win{bits}', source, '-o', target], IRQ[bits])
    listing = run(['llvm-objdump', '-d', '--no-show-raw-insn', target], 'the listing')
    problems = []
    for name in ENTRIES:
        body = re.search(rf'^[0-9a-f]+ <_?{name}>:\n(.*?)\bcall', listing, re.M | re.S)
        if body is None:
            problems.append(f'no call in {name}')
            continue
        # The labels inside of the routine are left out.
        code = [match[1] for match in re.finditer(r'^\s+[0-9a-f]+:\s+(\S.*)$', body[1], re.M)]
        if code.count('cld') != 1:
            problems.append(f'{name} has {code.count("cld")} CLD before its first call')
        elif any(STRING.match(instruction) for instruction in code[:code.index('cld')]):
            problems.append(f'{name} runs a string instruction before its CLD')
    return [f'FAIL object: {bits} bits, {problem}' for problem in problems]


def write_entries(directory, bits, text):
    """Writes the list of all entries from the macros in the file. Returns their number."""
    vectors = re.findall(r'^irq_(no_error|error|normal)\s+(\d+)', text, re.M)
    if [int(number) for _, number in vectors] != list(range(256)):
        raise SystemExit(f'x86_entry_flags_test: the vectors of {IRQ[bits]} are not in order')
    lines = [f'extern void asm_irq_handler{number}(void);' for _, number in vectors] + ['extern void asm_syscall_entry(void);']
    lines.append('static const struct Entry g_entries[] = {')
    for kind, number in vectors:
        lines.append(f'    {{ asm_irq_handler{number}, {"ENTRY_INTERRUPT" if kind == "normal" else "ENTRY_EXCEPTION"}, '
                     f'{number}, {int(kind == "error")} }},')
    lines.append('    { asm_syscall_entry, ENTRY_SYSCALL, 0x60, 0 },\n};')
    (directory / 'x86_entry_flags_list.h').write_text('\n'.join(lines) + '\n')


def test(directory, bits, text, can_run):
    """Runs both checks with this text of the file. Returns the output and the broken rules."""
    directory.mkdir()
    lines = check_object(directory, bits, text)
    if can_run:
        write_entries(directory, bits, text)
        for segment in SEGMENTS if bits == 32 else ():
            if text.count(segment) != 1:
                raise SystemExit(f'x86_entry_flags_test: {segment.strip()} is not once in {IRQ[32]}')
            text = text.replace(segment, '')
        source = directory / 'irq.s'
        source.write_text(text)
        # The entries get the prefix asm_, and so do the handlers that they call. C names start
        # with an underscore on i386, which completes the prefix.
        run(['nasm', '-f', f'elf{bits}', '--gprefix', 'asm' if bits == 32 else 'asm_', '-dcli=nop', '-dsti=nop', '-dswapgs=nop',
             source, '-o', directory / 'irq.o'], IRQ[bits])
        binary = directory / 'x86-entry-flags'
        run([os.environ.get('CC', 'clang'), f'-m{bits}', '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-fno-pie',
             '-no-pie', '-mno-red-zone', '-mgeneral-regs-only', '-fomit-frame-pointer', '-I', directory,
             ROOT / HARNESS, directory / 'irq.o',
             *[f'-Wl,--defsym=asm_{name}={name}' for name in ('ExceptionEntry', 'X86InterruptHandle', 'SyscallHandle')],
             '-Wl,-z,noexecstack', '-o', binary], f'the {bits}-bit test')
        try:
            result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=TIMEOUT)
        except subprocess.TimeoutExpired:
            raise SystemExit(f'x86_entry_flags_test: the {bits}-bit test hangs in {directory}')
        if result.returncode not in (0, 1) or (result.returncode == 1) != ('FAIL ' in result.stdout):
            raise SystemExit(f'x86_entry_flags_test: the {bits}-bit test ended with {result.returncode}:\n'
                             f'{result.stdout[-2000:]}{result.stderr[-2000:]}')
        lines += result.stdout.splitlines()
    return '\n'.join(lines), {line.split()[1].rstrip(':') for line in lines if line.startswith('FAIL ')}


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()
    texts = {bits: (ROOT / path).read_text() for bits, path in IRQ.items()}
    with tempfile.TemporaryDirectory(prefix='vali-x86-entry-flags-') as name:
        directory = Path(name)
        can_run = {64: True, 32: can_run_32_bit(directory)}
        if not can_run[32]:
            print('i386: only the object code is checked, as this host runs no 32-bit programs')
        broken = set()
        for bits, text in texts.items():
            output, failed = test(directory / f'production-{bits}', bits, text, can_run[bits])
            print(output, flush=True)
            broken |= failed
        if broken:
            raise SystemExit('x86_entry_flags_test: the test failed')
        if args.mutation_check:
            count = 0
            for number, (reason, rule, changes) in enumerate(MUTATIONS):
                for bits, (before, after) in changes.items():
                    if texts[bits].count(before) != 1:
                        raise SystemExit(f'x86_entry_flags_test: "{reason}" does not fit {IRQ[bits]}, '
                                         f'{texts[bits].count(before)} times')
                    if not can_run[bits] and rule != 'object':
                        continue
                    # The code of an object mutation needs registers that the kernel has set, so it is only read.
                    _, failed = test(directory / f'mutant-{number}-{bits}', bits, texts[bits].replace(before, after),
                                     can_run[bits] and rule != 'object')
                    if rule not in failed:
                        raise SystemExit(f'x86_entry_flags_test: mutation not caught ({bits} bits): {reason}\n'
                                         f'expected {rule}, got {sorted(failed)}')
                    print(f'Rejected mutation ({bits} bits): {reason} ({", ".join(sorted(failed))})', flush=True)
                    count += 1
            print(f'{count} mutations rejected')
    print('x86_entry_flags_test: PASS')


if __name__ == '__main__':
    main()
