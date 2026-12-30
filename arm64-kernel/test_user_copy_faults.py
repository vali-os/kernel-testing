#!/usr/bin/env python3
"""Check the copies between the kernel and a program on AArch64, with aborts inside them.

user_copy_fault_test.c runs the production assembly (memory/usercopy.S) under qemu-aarch64 and
hands each failed access to the production exception handler. A page of the program can be missing,
reserved, read-only or one that only a handler of the program can fill, and the border between a
good and such a page lies at every byte of a copy. Every other kind of abort (alignment, bus,
access flag and so on) must end the copy at once, as the CPU would report it again without an end.
An abort on the kernel side of a copy must stop the kernel.

The runner also reads the object code that the compiler of Vali makes. Every load and store must
lie between the two labels of its routines, the ones for the program must be LDTR and STTR, and
nothing there may leave the copy or use a register that belongs to the caller.

ARM64_CLANG names another compiler. --mutation-check breaks each rule in a copy of the files and
requires that a check of that rule fails."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'testing'))
import arm64_modules  # noqa: E402

HARNESS = ROOT / 'testing/arm64-kernel/user_copy_fault_test.c'
ASSEMBLY = arm64_modules.source('memory', 'usercopy.S')
FAULT = arm64_modules.source('memory', 'usercopy.c')
HANDLER = arm64_modules.source('exceptions', 'exceptions.c')
COPY = 'kernel/memory/space/usercopy.c'
MACROS = {HANDLER: 'EXCEPTIONS_SOURCE', COPY: 'USER_COPY_SOURCE', FAULT: 'ARM64_COPY_SOURCE'}
COMPILER = os.environ.get('ARM64_CLANG', '/usr/local/valicc/bin/clang')
INCLUDES = ('librt/libfdt/include', 'kernel/include', 'boot/include', 'librt/libc/include', 'librt/libos/include',
            'librt/libddk/system/include', 'librt/libds/include', 'librt/libgracht/include', 'librt/libacpi/source/include',
            'kernel/memory/space')
RANGES = ('MayFill', 'MustNotFill')
TIMEOUT = 60

KIND = '    if ((kind == ARM64_ABORT_TRANSLATION || kind == ARM64_ABORT_PERMISSION) &&\n'
WORD = '    ldtr x3, [x1]\n    add x1, x1, #8\n'
END = '    b.ne .Lto_byte\\name\n.globl Arm64Copy\\name\\()End\nArm64Copy\\name\\()End:\n'
CALL = '    if (exceptionClass == ARM64_EC_DATA_ABORT_KERNEL && CpuCoreCurrentThread(CpuCoreCurrent()) != NULL) {\n'

# (reason, rule that must fail, file, text, replacement). Each text is in its file once.
MUTATIONS = [
    # The assembly.
    ('the copy ends without an error', 'result', ASSEMBLY, '    mov w0, #1\n', '    mov w0, wzr\n'),
    ('the last byte is left out', 'bytes', ASSEMBLY, '    strb w3, [x0], #1\n    subs x2, x2, #1\n    b.ne .Lfrom_byte\\name\n',
     '    strb w3, [x0], #1\n    subs x2, x2, #1\n    b.ls .Lfrom_tail\\name\n    cmp x2, #1\n    b.ne .Lfrom_byte\\name\n'),
    ('a program is read with the rights of the kernel', 'object', ASSEMBLY, WORD, WORD.replace('ldtr', 'ldr')),
    ('a register of the caller is used', 'object', ASSEMBLY, WORD, '    mov x19, x3\n' + WORD),
    ('a call between the labels', 'object', ASSEMBLY, WORD, WORD + '    bl Arm64Copy\\name\\()Exit\n'),
    ('an access behind the last label', 'object', ASSEMBLY, END, END + '    ldtrb w3, [x0]\n'),
    ('the pointer into the program moves with the access', 'object', ASSEMBLY, WORD, '    ldr x3, [x1], #8\n'),
    # The handler.
    ('an abort in a copy stops the kernel (the code from before)', 'result', HANDLER, CALL, '    if (false) {\n'),
    ('an address that the program chose is taken for a copy of the kernel buffer', 'kernel-side', FAULT,
     'if ((instruction & __UNPRIVILEGED_MASK) != __UNPRIVILEGED_VALUE) {', 'if (false) {'),
    ('an address of the kernel ends the copy', 'kernel-side', FAULT, 'return MemorySpaceIsUserRange(*addressOut, 1);', 'return true;'),
    ('a bus error without an address stops the kernel', 'other-abort', FAULT,
     '(context->ErrorCode & ARM64_ABORT_NO_ADDRESS) ?', 'false ?'),
    ('every abort can be repeated', 'endless', FAULT, KIND, '    if (\n'),
    ('a missing right ends the copy', 'result', FAULT, KIND, '    if (kind == ARM64_ABORT_TRANSLATION &&\n'),
    ('a missing page ends the copy', 'result', FAULT, KIND, '    if (kind == ARM64_ABORT_PERMISSION &&\n'),
    ('every abort counts as a read', 'endless', FAULT, '(context->ErrorCode & ARM64_ABORT_WRITE) != 0;', 'false;'),
    ('the first instruction is no part of the copy', 'labels', FAULT, 'address >= (uintptr_t)begin', 'address > (uintptr_t)begin'),
    ('a copy that must not fill fills a page', 'must-not-fill', FAULT, '        exit = (uintptr_t)Arm64CopyMustNotFillExit;\n',
     '        exit = (uintptr_t)Arm64CopyMustNotFillExit;\n        mayFill = true;\n'),
    ('the wrong exit', 'labels', FAULT, 'exit = (uintptr_t)Arm64CopyMustNotFillExit;', 'exit = (uintptr_t)Arm64CopyMayFillExit;'),
    ('a page is filled with interrupts off', 'interrupts-off', FAULT,
     'if (mayFill && (context->Pstate & ARM64_PSTATE_IRQ_MASKED)) {', 'if (false) {'),
    ('the mistake is logged each time', 'interrupts-off', FAULT, 'atomic_exchange(&reported, 1) == 0', 'true'),
    ('a read that may fill does not', 'functions', FAULT, 'failed = Arm64CopyFromUserMayFill(', 'failed = Arm64CopyFromUserMustNotFill('),
    ('a write that must not fill does', 'functions', FAULT, 'failed = Arm64CopyToUserMustNotFill(', 'failed = Arm64CopyToUserMayFill('),
    # The copy functions and the decision, which x86_user_copy_test.py checks in full.
    ('a read never fills a page', 'sleeping', COPY, 'status = ArchCopyFromUser(kernelBuffer, userBuffer, length, mayFill);',
     'status = ArchCopyFromUser(kernelBuffer, userBuffer, length, false);'),
    ('the first half of a failed read stays', 'half', COPY, '        memset(kernelBuffer, 0, length);\n', ''),
    ('the old copy of the entry stays', 'endless', COPY,
     '        ArchMmuInvalidateTlb((void*)address, pageSize);\n        return true;\n', '        return true;\n'),
]


def run(command, what):
    """Runs a build step. An error stops the runner, as it says nothing about the kernel."""
    result = subprocess.run([str(part) for part in command], capture_output=True, text=True, timeout=120)
    if result.returncode != 0:
        raise SystemExit(f'test_user_copy_faults: cannot build {what}:\n{result.stdout}{result.stderr}')
    return result.stdout


def flags(target):
    result = [COMPILER, f'--target={target}', '-ffreestanding', '-fms-extensions', '-mgeneral-regs-only', '-DMOLLENOS',
              '-D_INTEGRAL_MAX_BITS=64', '-DLIBC_KERNEL', '-D__LIBDS_KERNEL__']
    for include in INCLUDES:
        result += ['-I', ROOT / include]
    return result + arm64_modules_flags()


def arm64_modules_flags():
    return run([sys.executable, '-B', ROOT / 'testing/arm64_modules.py', 'include-flags'], 'the include paths').split()


def check_object(directory, text):
    """Reads the object code of the assembly file. Returns the broken rules as FAIL lines."""
    source, target = directory / 'object.S', directory / 'object.o'
    source.write_text(text)
    run([*flags('aarch64-uml-vali'), '-c', source, '-o', target], ASSEMBLY)
    listing = run(['llvm-objdump', '-d', '--no-show-raw-insn', target], 'the listing')
    labels = {name: int(address, 16) for address, name in re.findall(r'^([0-9a-f]+) <(Arm64Copy\w+)>:', listing, re.M)}
    code = [(int(address, 16), re.sub(r'\s*(//|<).*', '', rest).strip())
            for address, rest in re.findall(r'^\s+([0-9a-f]+):\s+(\S.*)$', listing, re.M)]
    problems = []
    ranges = []
    for name in RANGES:
        try:
            begin, end, leave = (labels[f'Arm64Copy{name}{part}'] for part in ('Begin', 'End', 'Exit'))
        except KeyError as missing:
            return [f'FAIL object: no label {missing}']
        if not begin < end <= leave:
            problems.append(f'{name}: the labels are in the wrong order')
        ranges.append((begin, end))
        inside = [(address, instruction) for address, instruction in code if begin <= address < end]
        accesses = [instruction.split()[0] for _, instruction in inside if '[' in instruction]
        if sorted(accesses) != sorted(['ldtr', 'str', 'ldtrb', 'strb', 'ldr', 'sttr', 'ldrb', 'sttrb']):
            problems.append(f'{name}: the accesses are {accesses}')
        for address, instruction in inside:
            mnemonic = instruction.split()[0]
            if re.match(r'(bl|blr|br|ret|svc|msr|eret)$', mnemonic):
                problems.append(f'{name}: "{instruction}" at {address:#x} is between the labels')
            elif re.match(r'(b|b\..*|cbn?z|tbn?z)$', mnemonic):
                goal = int(re.search(r'0x([0-9a-f]+)$', instruction)[1], 16)
                if not begin <= goal <= end:
                    problems.append(f'{name}: "{instruction}" at {address:#x} leaves the copy')
    for address, instruction in code:
        if '[' in instruction and not any(begin <= address < end for begin, end in ranges):
            problems.append(f'"{instruction}" at {address:#x} is outside of the labels')
        for register in re.findall(r'\b[xw](\d+)\b', instruction):
            if int(register) > 3:
                problems.append(f'"{instruction}" at {address:#x} uses a register of the caller')
    return [f'FAIL object: {problem}' for problem in problems]


def test(directory, path=None, before=None, after=None, rule=None):
    """Builds and runs the test, with one change when a path is given. Returns the output and the broken rules."""
    directory.mkdir()
    texts = {name: (ROOT / name).read_text() for name in (ASSEMBLY, *MACROS)}
    if path is not None:
        if texts[path].count(before) != 1:
            raise SystemExit(f'test_user_copy_faults: the text of a mutation is {texts[path].count(before)} times in {path}: {before!r}')
        texts[path] = texts[path].replace(before, after)
    lines = check_object(directory, texts[ASSEMBLY])
    if rule != 'object':
        # The copies include their neighbours by paths beside them.
        defines = []
        for name, macro in MACROS.items():
            copy = directory / f'{macro.lower()}.c'
            copy.write_text(texts[name])
            defines.append(f'-D{macro}="{copy}"')
        assembly, binary = directory / 'usercopy.S', directory / 'test'
        assembly.write_text(texts[ASSEMBLY])
        run([*flags('aarch64-linux-gnu'), *defines, '-fuse-ld=lld', '-nostdlib', '-static', '-fno-builtin', '-fno-stack-protector',
             '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections', '-Wl,-e,_start', '-O1', HARNESS, assembly, '-o', binary],
            'the test')
        try:
            result = subprocess.run(['qemu-aarch64', str(binary)], capture_output=True, text=True, timeout=TIMEOUT)
        except subprocess.TimeoutExpired:
            raise SystemExit(f'test_user_copy_faults: the test hangs in {directory}')
        if result.returncode not in (0, 1) or (result.returncode == 1) != ('FAIL ' in result.stdout):
            raise SystemExit(f'test_user_copy_faults: the test ended with {result.returncode}:\n{result.stdout[-2000:]}'
                             f'{result.stderr[-2000:]}')
        lines += result.stdout.splitlines()
    return '\n'.join(lines), {line.split()[1].rstrip(':') for line in lines if line.startswith('FAIL ')}


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='vali-arm-user-copy-faults-') as name:
        directory = Path(name)
        output, failed = test(directory / 'production')
        print(output, flush=True)
        if failed:
            raise SystemExit('test_user_copy_faults: the test failed')
        if args.mutation_check:
            for number, (reason, rule, path, before, after) in enumerate(MUTATIONS):
                _, failed = test(directory / f'mutant-{number}', path, before, after, rule)
                if rule not in failed:
                    raise SystemExit(f'test_user_copy_faults: mutation not caught: {reason}\n'
                                     f'expected {rule}, got {sorted(failed)}')
                print(f'Rejected mutation: {reason} ({", ".join(sorted(failed))})', flush=True)
            print(f'{len(MUTATIONS)} mutations rejected')
    print('test_user_copy_faults: PASS')


if __name__ == '__main__':
    main()
