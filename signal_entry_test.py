"""Test the signal entry code of x86 on the host.

The kernel starts a signal handler at __signalentry in
librt/libc/arch/<amd64|i386>/_signal.s, between two instructions of a program. The
program must get back every register, the CPU flags and the control values of the
floating point units, and the handler must start with the normal control values.

The runner assembles the real file with nasm for the host and links it with
signal_entry_test.c, which does the work of the kernel and stands in for the C
handler. It also compares the offsets in the file with Context_t of os/context.h.

The 32-bit file needs a host compiler with 32-bit libraries (-m32). Without them it
is only assembled, and the runner says so.

--mutation-check changes a copy of the file in one place at a time. The test must
then fail with the rule that the change breaks. The first change is the entry code
from before 2026-12-27, which kept the general registers only. A change that does
not build, or that hangs, stops the runner and never counts as found.
"""
import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
HARNESS = ROOT / 'testing/signal_entry_test.c'
VALI_CLANG = os.environ.get('VALI_CLANG', '/usr/local/valicc/bin/clang')
TIMEOUT = 120

# The entry code from before the repair, without its comments.
OLD_AMD64 = """
bits 64
segment .text
global __signalentry
extern StdInvokeSignal
__signalentry:
    mov rbx, 0x28
    mov rax, rsp
    and rax, 0xF
    jnz .skip_padding
    add rbx, 0x08
    .skip_padding:
    sub rsp, rbx
    call StdInvokeSignal
    add rsp, rbx
    pop rdi
    pop rsi
    pop rbp
    add rsp, 8
    pop rbx
    pop rdx
    pop rcx
    pop rax
    pop r8
    pop r9
    pop r10
    pop r11
    pop r12
    pop r13
    pop r14
    pop r15
    mov rsp, [rsp + (5 * 8)]
    ret
"""
OLD_I386 = """
bits 32
segment .text
global ___signalentry
extern _StdInvokeSignal
___signalentry:
    push eax
    push ebx
    push ecx
    push edx
    call _StdInvokeSignal
    add esp, 16
    popad
    mov esp, [esp + (9 * 4)]
    ret
"""

# (name, [(old text, new text)], rules that must fail). Each old text must be in
# the file once.
MUTATIONS_AMD64 = [
    ('the extended registers are not loaded back', [('    fxrstor64 [rsp + HOME_SPACE]\n', '')],
     ('xmm', 'x87', 'x87-control', 'mxcsr')),
    ('the x87 registers are reset after the load',
     [('    fxrstor64 [rsp + HOME_SPACE]\n', '    fxrstor64 [rsp + HOME_SPACE]\n    fninit\n')], ('x87',)),
    ('the control values are set before the save',
     [('    fxsave64 [rsp]\n',
       '    fninit\n    mov dword [rsp], MXCSR_DEFAULT\n    ldmxcsr [rsp]\n    fxsave64 [rsp]\n')],
     ('x87-control', 'mxcsr')),
    ('MXCSR is set to the normal value after the load',
     [('    fxrstor64 [rsp + HOME_SPACE]\n',
       '    fxrstor64 [rsp + HOME_SPACE]\n    mov dword [rsp], MXCSR_DEFAULT\n    ldmxcsr [rsp]\n')], ('mxcsr',)),
    ('the handler gets the x87 state of the program', [('    fninit\n', '')], ('handler-x87',)),
    ('the handler gets the MXCSR of the program', [('    ldmxcsr [rsp]\n', '')], ('handler-mxcsr',)),
    ('the handler gets the direction flag of the program', [('    cld\n', '')], ('handler-direction',)),
    ('the flags are not restored', [('    push qword [rsp + CONTEXT_RFLAGS]\n    popfq\n', '')], ('flags',)),
    ('an instruction after the restore changes the flags',
     [('    popfq\n', '    popfq\n    add rsp, 0\n')], ('flags',)),
    ('the direction flag is cleared at the end', [('    popfq\n', '    popfq\n    cld\n')], ('flags',)),
    ('the call is not aligned',
     [('    sub rsp, HOME_SPACE\n', '    sub rsp, HOME_SPACE + 8\n'),
      ('    fxrstor64 [rsp + HOME_SPACE]\n', '    fxrstor64 [rsp + HOME_SPACE + 8]\n')], ('alignment',)),
    ('the stack is not aligned for the save', [('    and rsp, -16\n', '')], ('crash',)),
    ('the handler has too little space above its return address',
     [('%define HOME_SPACE      32', '%define HOME_SPACE      16')], ('x87', 'x87-control')),
    ('the saved registers reach into the context',
     [('%define FXSAVE_SIZE     512', '%define FXSAVE_SIZE     400')], ('context',)),
    ('a word far below the stack is written', [('    cld\n', '    cld\n    mov qword [rsp - 256], 0\n')], ('below',)),
    ('the word below the return address is written',
     [('    cld\n', '    cld\n    mov qword [rsp - 16], 0\n')], ('below',)),
    ('a word above the frame is written', [('    cld\n', '    cld\n    mov qword [rbx + 240], 0\n')], ('above',)),
    ('two general registers are mixed up',
     [('    pop r12\n    pop r13\n', '    pop r13\n    pop r12\n')], ('general',)),
    ('the handler gets another context', [('    cld\n', '    cld\n    add rcx, 8\n')], ('arguments',)),
]
MUTATIONS_I386 = [
    ('the extended registers are not loaded back', [('    fxrstor [esp + ARGUMENTS_SIZE]\n', '')],
     ('xmm', 'x87', 'x87-control', 'mxcsr')),
    ('the handler gets the x87 state of the program', [('    fninit\n', '')], ('handler-x87',)),
    ('the handler gets the MXCSR of the program', [('    ldmxcsr [esp]\n', '')], ('handler-mxcsr',)),
    ('the handler gets the direction flag of the program', [('    cld\n', '')], ('handler-direction',)),
    ('the flags are not restored', [('    push dword [esp + CONTEXT_EFLAGS]\n    popfd\n', '')], ('flags',)),
    ('the arguments are in the wrong order',
     [('    mov [esp], eax\n', '    mov [esp], edx\n'), ('    mov [esp + 12], edx\n', '    mov [esp + 12], eax\n')],
     ('arguments',)),
    ('the stack is not aligned for the save', [('    and esp, -16\n', '')], ('crash',)),
]


class Architecture:
    """The files, tools and checks of one word size."""

    def __init__(self, name, bits, triple, flags_offset, stack_offset, flags_member, stack_member, old, old_rules,
                 mutations):
        self.name = name
        self.bits = bits
        self.triple = triple
        self.source = ROOT / f'librt/libc/arch/{name}/_signal.s'
        self.members = {flags_offset: flags_member, stack_offset: stack_member}
        self.old = old
        self.old_rules = old_rules
        self.mutations = mutations


AMD64 = Architecture('amd64', 64, 'amd64-uml-vali', 'CONTEXT_RFLAGS', 'CONTEXT_USERRSP', 'Rflags', 'UserRsp',
                     OLD_AMD64, ('xmm', 'x87', 'x87-control', 'mxcsr', 'flags', 'handler-x87', 'handler-mxcsr',
                      'handler-direction', 'alignment'), MUTATIONS_AMD64)
I386 = Architecture('i386', 32, 'i386-uml-vali', 'CONTEXT_EFLAGS', 'CONTEXT_USERESP', 'Eflags', 'UserEsp', OLD_I386,
                    ('xmm', 'x87', 'x87-control', 'mxcsr', 'flags', 'handler-x87', 'handler-mxcsr',
                     'handler-direction', 'alignment', 'arguments'), MUTATIONS_I386)


def run(command, what):
    """Runs a build step. A failure ends the runner."""
    result = subprocess.run([str(word) for word in command], capture_output=True, text=True, timeout=TIMEOUT)
    if result.returncode != 0:
        raise SystemExit(f'signal_entry_test: {what} failed\n{result.stdout}{result.stderr}')


def can_run_32_bits(compiler, directory):
    """Whether the host builds and runs 32-bit programs."""
    source = directory / 'probe.c'
    source.write_text('#include <stdio.h>\nint main(void) { return puts("probe") < 0; }\n')
    program = directory / 'probe'
    built = subprocess.run([compiler, '-m32', str(source), '-o', str(program)], capture_output=True, timeout=TIMEOUT)
    if built.returncode != 0:
        return False
    return subprocess.run([str(program)], capture_output=True, timeout=TIMEOUT).returncode == 0


def assemble(arch, text, directory, output_format):
    """Assembles the text of an entry file. Returns the object."""
    source = directory / '_signal.s'
    source.write_text(text)
    output = directory / f'signal-{output_format}.o'
    run(['nasm', '-Xvc', '-f', output_format, '-o', output, source], f'assembling the {arch.name} entry code')
    return output


def test_entry(arch, text, compiler, directory):
    """Builds and runs the test with this entry code. Returns the exit code, the
    rules that failed and the output."""
    directory.mkdir()
    entry = assemble(arch, text, directory, f'elf{arch.bits}')
    program = directory / 'test'
    run([compiler, f'-m{arch.bits}', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-fno-pie', '-no-pie',
         '-Wl,-z,noexecstack', HARNESS, entry, '-o', program], f'building the {arch.name} test')
    # A timeout raises TimeoutExpired, which ends the runner.
    result = subprocess.run([str(program)], capture_output=True, text=True, timeout=TIMEOUT)
    if result.returncode not in (0, 1):
        raise SystemExit(f'signal_entry_test: the {arch.name} test ended with {result.returncode}\n'
                         f'{result.stdout}{result.stderr}')
    return result.returncode, set(re.findall(r'^FAIL ([\w-]+):', result.stdout, re.MULTILINE)), result.stdout


def check_offsets(arch, text, directory):
    """Compares the offsets of the entry code with the real Context_t. The general
    registers have been popped, so the offsets count from the member Irq on
    AMD64 and from Gs on i386."""
    base = 'Irq' if arch.bits == 64 else 'Gs'
    lines = ['#include <stddef.h>', '#include <os/context.h>']
    for define, member in arch.members.items():
        value = int(re.search(rf'^%define {define}\s+(\d+)$', text, re.MULTILINE).group(1))
        lines.append(f'_Static_assert(offsetof(Context_t, {member}) - offsetof(Context_t, {base}) == {value}, '
                     f'"{define}");')
    source = directory / f'offsets-{arch.name}.c'
    source.write_text('\n'.join(lines) + '\n')
    includes = [f'-I{ROOT / "librt" / name / "include"}' for name in ('libc', 'libos')]
    run([VALI_CLANG, f'--target={arch.triple}', '-fms-extensions', '-ffreestanding', '-nostdlibinc', '-fsyntax-only',
         *includes, source], f'comparing the {arch.name} offsets with Context_t')


def check_mutations(arch, text, compiler, directory):
    """Every changed entry code must fail with its rules."""
    changed = [('the entry code from before the repair', arch.old, arch.old_rules)]
    for name, edits, rules in arch.mutations:
        mutant = text
        for old, new in edits:
            if mutant.count(old) != 1:
                raise SystemExit(f'signal_entry_test: {arch.name}: "{name}" does not fit the source')
            mutant = mutant.replace(old, new)
        changed.append((name, mutant, rules))

    for number, (name, mutant, rules) in enumerate(changed):
        _, failed, output = test_entry(arch, mutant, compiler, directory / f'{arch.name}-mutant-{number}')
        missing = set(rules) - failed
        if missing:
            first_lines = '\n'.join(output.splitlines()[:10])
            raise SystemExit(f'signal_entry_test: {arch.name}: mutation not caught: {name}\n'
                             f'expected {sorted(missing)}, got {sorted(failed)}\n{first_lines}')
        print(f'Rejected mutation: {arch.name}: {name} ({", ".join(sorted(failed))})')


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--mutation-check', action='store_true', help='Also test that each rule can fail')
    args = parser.parse_args()
    compiler = shutil.which('gcc') or shutil.which('clang')
    if compiler is None or shutil.which('nasm') is None:
        raise SystemExit('signal_entry_test: needs nasm and a C compiler')

    with tempfile.TemporaryDirectory(prefix='vali-signal-entry-') as name:
        directory = Path(name)
        for arch in (AMD64, I386):
            text = arch.source.read_text()
            check_offsets(arch, text, directory)
            objects = directory / f'{arch.name}-object'
            objects.mkdir()
            assemble(arch, text, objects, f'win{arch.bits}')
            if arch.bits == 32 and not can_run_32_bits(compiler, directory):
                print('i386: assembled only, this host cannot run 32-bit programs')
                continue
            code, _, output = test_entry(arch, text, compiler, directory / arch.name)
            print(output, end='')
            if code != 0:
                raise SystemExit(1)
            if args.mutation_check:
                check_mutations(arch, text, compiler, directory)
    print('signal_entry_test: PASS')


if __name__ == '__main__':
    sys.exit(main())
