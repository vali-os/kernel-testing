#!/usr/bin/env python3
"""Check which interrupt vectors of x86 a program may call.

An int instruction works like an interrupt, but the CPU first compares the level of the gate with
the one of the caller. Only the system call may be open to programs. For seven exceptions the CPU
stores an error code, and an int instruction does not. The entry then takes the wrong values for
the saved registers and would load them in kernel mode. Other vectors stop the kernel, or run the
handler of a device that did not ask for it.

x86_gate_test.c builds the table of AMD64 and i386 with the production idt.c and reads all 256
gates as the CPU does. It also runs the production _irq.s and enters through each vector
without an error code, to show for which vectors the saved registers are wrong. Instructions that a
program may not run are left out for that: cli, sti and swapgs, and on i386 the loads of the kernel
segments.

The runner reads the sources too. Programs and their libraries may use the int instruction only for
the system call, as every other vector ends them now.

A host without 32-bit libraries leaves i386 out, and the output says so. --mutation-check breaks each
rule in a copy of the files and requires that a check of that rule fails. Needs nasm and clang. CC
names another clang."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile

import x86_entry_flags_test as entry_flags

ROOT = Path(__file__).resolve().parents[1]
HARNESS = 'testing/x86_gate_test.c'
TABLE = {64: 'kernel/arch/x86/descriptors/idt-x64.c', 32: 'kernel/arch/x86/descriptors/idt-x32.c'}
INCLUDES = ('kernel/include', 'kernel/arch/x86/cpu/include', 'kernel/arch/x86/descriptors/include',
            'boot/include', 'librt/libc/include', 'librt/libos/include', 'librt/libddk/system/include',
            'librt/libds/include', 'librt/libacpi/source/include')
TIMEOUT = 60

# Where programs come from. The compiler runtime is not built with its sanitizers, and the ACPICA
# tools and Mesa are not checked here.
PROGRAMS = ('librt/libc', 'librt/libcrt', 'librt/libos', 'librt/libds', 'librt/libddk', 'librt/libusb', 'librt/libgracht',
            'services', 'modules', 'apps', 'testing/target', 'testing/modules')
SUFFIXES = ('.c', '.h', '.s', '.S', '.asm', '.inc')
SYSCALL_VECTOR = 0x60
CALL = re.compile(r'(?:^|["\n;])\s*(int3\b|into\b|int\s+\$?(0x[0-9a-fA-F]+|[0-9][0-9a-fA-F]*h|[0-9]+)\b)\s*(?=$|["\\;])', re.M)
BREAKS = re.compile(r'\b(__debugbreak|__builtin_debugtrap|DebugBreak)\s*\(')

ALL = 'IDT_RING0 | IDT_PRESENT | IDT_INTERRUPT_GATE32'
EXCEPTIONS = 'GDT_KCODE_SEGMENT, \n\t\t\tIDT_RING0'
DEVICES = 'GDT_KCODE_SEGMENT,\n\t\t\tIDT_RING0'
SYSCALL = {64: 'IDT_RING3 | IDT_PRESENT | IDT_INTERRUPT_GATE32', 32: 'IDT_RING3 | IDT_PRESENT | IDT_TRAP_GATE32'}


def both(before, after):
    return {64: [(before, after)], 32: [(before, after)]}


# (reason, rule that must fail, {word size: [(text, replacement)]}). Each text is in the file once.
MUTATIONS = [
    ('every gate is open to programs (the code from before)', 'closed', {bits: [
        (EXCEPTIONS, EXCEPTIONS.replace('RING0', 'RING3')), (DEVICES, DEVICES.replace('RING0', 'RING3'))] for bits in TABLE}),
    ('the exceptions are open to programs', 'closed', both(EXCEPTIONS, EXCEPTIONS.replace('RING0', 'RING3'))),
    ('the interrupts of devices are open to programs', 'closed', both(DEVICES, DEVICES.replace('RING0', 'RING3'))),
    ('the page fault is open to programs', 'closed', both(EXCEPTIONS, EXCEPTIONS.replace('IDT_RING0', '(i == 14 ? IDT_RING3 : IDT_RING0)'))),
    ('the breakpoint is open to programs', 'closed', both(EXCEPTIONS, EXCEPTIONS.replace('IDT_RING0', '(i == 3 ? IDT_RING3 : IDT_RING0)'))),
    ('the yield of the kernel is open to programs', 'closed', both(DEVICES, DEVICES.replace('IDT_RING0', '(i == 0x61 ? IDT_RING3 : IDT_RING0)'))),
    ('the last vector is open to programs', 'closed', both(DEVICES, DEVICES.replace('IDT_RING0', '(i == 255 ? IDT_RING3 : IDT_RING0)'))),
    ('no program can make a system call', 'open', {bits: [(SYSCALL[bits], SYSCALL[bits].replace('RING3', 'RING0'))] for bits in TABLE}),
    ('the system call has another type of gate', 'type', {
        64: [(SYSCALL[64], SYSCALL[64].replace('INTERRUPT_GATE32', 'TRAP_GATE32'))],
        32: [(SYSCALL[32], SYSCALL[32].replace('TRAP_GATE32', 'INTERRUPT_GATE32'))]}),
    ('exceptions leave interrupts on', 'type', both(EXCEPTIONS + ' | IDT_PRESENT | IDT_INTERRUPT_GATE32',
                                                    EXCEPTIONS + ' | IDT_PRESENT | IDT_TRAP_GATE32')),
    ('the gates of devices are missing', 'present', both(DEVICES + ' | IDT_PRESENT', DEVICES)),
    ('the gates run in the code segment of programs', 'selector', both(EXCEPTIONS, EXCEPTIONS.replace('KCODE', 'UCODE'))),
    ('the vectors are off by one', 'address', both('for (; i < IDT_DESCRIPTOR_COUNT; i++) {\n', 'for (; i < IDT_DESCRIPTOR_COUNT; i++) {\n\t\tif (i == 40) continue;\n')),
]


def run(command, what):
    """Runs a build step. An error stops the runner, as it says nothing about the kernel."""
    result = subprocess.run([str(part) for part in command], capture_output=True, text=True, timeout=120)
    if result.returncode != 0:
        raise SystemExit(f'x86_gate_test: cannot build {what}:\n{result.stdout}{result.stderr}')


def write_entries(directory, text):
    """Writes the list of the entries from the macros in _irq.s."""
    vectors = re.findall(r'^irq_(no_error|error|normal)\s+(\d+)', text, re.M)
    if [int(number) for _, number in vectors] != list(range(256)):
        raise SystemExit('x86_gate_test: the vectors of _irq.s are not in order')
    lines = [f'extern void asm_irq_handler{number}(void);' for _, number in vectors]
    lines.append('static const struct Entry g_entries[] = {')
    lines += [f'    {{ asm_irq_handler{number}, {int(kind == "error")} }},' for kind, number in vectors]
    (directory / 'x86_gate_list.h').write_text('\n'.join(lines) + '\n};\n')


def test(directory, bits, text):
    """Builds and runs the test with this text of idt.c. Returns the output and the broken rules."""
    directory.mkdir()
    entries = (ROOT / entry_flags.IRQ[bits]).read_text()
    write_entries(directory, entries)
    for segment in entry_flags.SEGMENTS if bits == 32 else ():
        if entries.count(segment) != 1:
            raise SystemExit(f'x86_gate_test: {segment.strip()} is not once in {entry_flags.IRQ[32]}')
        entries = entries.replace(segment, '')
    (directory / 'irq.s').write_text(entries)
    # C names start with an underscore on i386, which completes the prefix.
    run(['nasm', '-f', f'elf{bits}', '--gprefix', 'asm' if bits == 32 else 'asm_', '-dcli=nop', '-dsti=nop', '-dswapgs=nop',
         directory / 'irq.s', '-o', directory / 'irq.o'], entry_flags.IRQ[bits])
    (directory / 'idt.c').write_text(text)
    flags = [os.environ.get('CC', 'clang'), f'-m{bits}', '-std=gnu11', '-fms-extensions', '-O1', '-g', '-fno-pie', '-no-pie',
             '-mno-red-zone', '-fomit-frame-pointer', '-D__i386__' if bits == 32 else '-D__amd64__', '-DMOLLENOS', '-DVALI', '-D__LIBDS_KERNEL__',
             '-DKERNELAPI=', '-DKERNELABI=', '-DSERVICEAPI=', '-DSERVICEABI=', '-D__time64_t=int64_t', '-Wno-macro-redefined',
             '-Wno-pointer-to-int-cast', '-Wno-pragma-pack', '-I', directory]
    for include in INCLUDES:
        flags += ['-I', ROOT / include]
    binary = directory / 'x86-gate'
    run([*flags, ROOT / HARNESS, directory / 'idt.c', directory / 'irq.o', '-Wl,--defsym=syscall_entry=asm_syscall_entry',
         *[f'-Wl,--defsym=asm_{name}={name}' for name in ('ExceptionEntry', 'X86InterruptHandle', 'SyscallHandle')],
         '-Wl,-z,noexecstack', '-o', binary], f'the {bits}-bit test')
    try:
        result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=TIMEOUT)
    except subprocess.TimeoutExpired:
        raise SystemExit(f'x86_gate_test: the {bits}-bit test hangs in {directory}')
    if result.returncode not in (0, 1) or (result.returncode == 1) != ('FAIL ' in result.stdout):
        raise SystemExit(f'x86_gate_test: the {bits}-bit test ended with {result.returncode}:\n'
                         f'{result.stdout[-2000:]}{result.stderr[-2000:]}')
    return result.stdout.strip(), {line.split()[1].rstrip(':') for line in result.stdout.splitlines() if line.startswith('FAIL ')}


def vector_number(text):
    """The number of an int instruction, which nasm also takes with an h behind it."""
    return int(text[:-1], 16) if text.endswith('h') else int(text, 0)


def find_calls(name, text):
    """The int instructions of a source that are no system call."""
    problems = []
    for match in CALL.finditer(text):
        if match[2] is None or vector_number(match[2]) != SYSCALL_VECTOR:
            problems.append(f'{name}: "{match[1]}" calls a vector that is closed to programs')
    for match in BREAKS.finditer(text):
        problems.append(f'{name}: {match[1]} calls the breakpoint vector, which is closed to programs')
    return problems


def check_programs():
    """Reads the sources of the programs. Returns the problems and the number of files."""
    problems, count = [], 0
    for directory in PROGRAMS:
        for path in sorted((ROOT / directory).rglob('*')):
            if path.suffix in SUFFIXES and path.is_file():
                count += 1
                problems += find_calls(path.relative_to(ROOT).as_posix(), path.read_text(errors='replace'))
    return problems, count


# Texts that find_calls must report, and texts that it must not.
CALLS = ('\tint 0x61\n', '    int3\n', '"int $0x20\\n"', '__asm__("int3");', 'int 14\n', '  int 80h\n',
         '__debugbreak();', '__builtin_debugtrap();')
NO_CALLS = ('    int 0x60\n', '    int 60h\n', '    int c\n', '"int $0x60"', 'int main(void)\n', 'int\nmain(void)', '    int i = 3;\n', 'uint32_t into;\n', '// print 10 lines\n')


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()
    for text in CALLS:
        if not find_calls('text', text):
            raise SystemExit(f'x86_gate_test: the reader does not see {text!r}')
    for text in NO_CALLS:
        if find_calls('text', text):
            raise SystemExit(f'x86_gate_test: the reader takes {text!r} for an int instruction')
    problems, count = check_programs()
    if problems or count == 0:
        raise SystemExit('\n'.join(problems) or 'x86_gate_test: no source of a program was found')
    print(f'{count} source files of programs: the system call is the only vector that they call')

    texts = {bits: (ROOT / path).read_text() for bits, path in TABLE.items()}
    with tempfile.TemporaryDirectory(prefix='vali-x86-gate-') as name:
        directory = Path(name)
        if not entry_flags.can_run_32_bit(directory):
            print('i386: left out, as this host runs no 32-bit programs')
            del texts[32]
        broken = set()
        for bits, text in texts.items():
            output, failed = test(directory / f'production-{bits}', bits, text)
            print(output, flush=True)
            broken |= failed
        if broken:
            raise SystemExit('x86_gate_test: the test failed')
        if args.mutation_check:
            total = 0
            for number, (reason, rule, changes) in enumerate(MUTATIONS):
                for bits, text in texts.items():
                    for before, after in changes[bits]:
                        if text.count(before) != 1:
                            raise SystemExit(f'x86_gate_test: "{reason}" does not fit {TABLE[bits]}, {text.count(before)} times')
                        text = text.replace(before, after)
                    _, failed = test(directory / f'mutant-{number}-{bits}', bits, text)
                    if rule not in failed:
                        raise SystemExit(f'x86_gate_test: mutation not caught ({bits} bits): {reason}\n'
                                         f'expected {rule}, got {sorted(failed)}')
                    print(f'Rejected mutation ({bits} bits): {reason} ({", ".join(sorted(failed))})', flush=True)
                    total += 1
            print(f'{total} mutations rejected')
    print('x86_gate_test: PASS')


if __name__ == '__main__':
    main()
