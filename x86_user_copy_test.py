#!/usr/bin/env python3
"""Check the copies between the kernel and a program on x86, with page faults inside them.

x86_user_copy_test.c runs the production assembly (memory/usercopy.s of AMD64 and i386) on real
pages of the host, and hands each page fault of the CPU to the production page fault handler. A
page of the program can be missing, reserved, read-only, a guard page or one that only a handler
of the program can fill. The border between a good and such a page lies at every byte of a copy,
in both directions and for both routines. The copy must go on or end with an error, and never
stop the kernel. A fault on the kernel side of a copy must stop it.

The runner also reads the object code that nasm makes with the flags of the kernel. The page fault
handler knows a copy by the address of its instruction, so every instruction that touches memory
other than the stack must lie between the two labels of its routine, and nothing there may leave
the routine or call another one.

The test runs for AMD64 and for i386. A host without 32-bit libraries leaves i386 out, and
the output says so. --mutation-check breaks each rule in a copy of the files and requires that a
check of that rule fails. Needs nasm, llvm-objdump and clang. CC names another clang."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
HARNESS, HOST = 'testing/x86_user_copy_test.c', 'testing/x86_user_copy_host.c'
ASSEMBLY = {64: 'kernel/arch/x86/memory/usercopy-x64.s', 32: 'kernel/arch/x86/memory/usercopy-x32.s'}
FAULT = 'kernel/arch/x86/memory/usercopy.c'
HANDLER = 'kernel/arch/x86/exceptions/exceptions.c'
COPY = 'kernel/memory/space/usercopy.c'
INCLUDES = ('kernel/include', 'kernel/arch/x86/cpu/include', 'kernel/arch/x86/memory/include',
            'kernel/arch/x86/exceptions', 'kernel/memory/space', 'boot/include', 'librt/libc/include',
            'librt/libos/include', 'librt/libddk/include', 'librt/libds/include', 'librt/libgracht/include',
            'librt/libacpi/source/include')
ROUTINES = ('CopyUserMayFill', 'CopyUserMustNotFill')
TIMEOUT = 60

BOTH = (64, 32)
FILLS = '''    if (mayFill) {
        failed = CopyUserMayFill(destination, source, length);
'''
CLEAR = '''    if (status != OS_EOK) {
        memset(kernelBuffer, 0, length);
    }
'''
READ = '    status = ArchCopyFromUser(kernelBuffer, userBuffer, length, mayFill);\n'
WRITE = '    return ArchCopyToUser(userBuffer, kernelBuffer, length, mayFill);\n'
READ_ONLY = '''    if (isWrite && (attributes & MAPPING_READONLY)) {
        return false;
    }

    // The page is there'''
OLD_ENTRY = '''    if (attributes & MAPPING_COMMIT) {
        CpuInvalidateMemoryCache((void*)address, pageSize);
        return true;
    }
'''
CALL = '''    if (!(context->ErrorCode & (PAGE_FAULT_USER | PAGE_FAULT_FETCH)) &&
        X86UserCopyHandleFault('''
WORDS = {64: '    mov rax, [rsi]\n    mov [rdi], rax\n', 32: '    mov eax, [esi]\n    mov [edi], eax\n'}
EXITS = {64: '%1Exit:\n    mov eax, 1\n    mov rdi, r10\n    mov rsi, r11\n', 32: '_%1Exit:\n    mov eax, 1\n    pop esi\n    pop edi\n'}
BEGIN = {64: '%1Begin:\n%%words:\n', 32: '_%1Begin:\n%%words:\n'}
END = {64: '    jnz %%bytes\n%1End:\n', 32: '    jnz %%bytes\n_%1End:\n'}


def each(texts):
    return {bits: [(ASSEMBLY[bits], *texts[bits])] for bits in BOTH}


def shared(path, before, after):
    return {64: [(path, before, after)]}


# (reason, rule that must fail, {word size: [(file, text, replacement)]}). Each text is in its file once.
MUTATIONS = [
    # The assembly.
    ('the copy ends without an error', 'result', each({
        64: (EXITS[64], EXITS[64].replace('eax, 1', 'eax, 0')), 32: (EXITS[32], EXITS[32].replace('eax, 1', 'eax, 0'))})),
    ('the exit does not give the registers back', 'registers', each({
        64: (EXITS[64], EXITS[64].replace('mov rdi, r10\n    mov rsi, r11', 'mov rdi, r11\n    mov rsi, r10')),
        32: (EXITS[32], EXITS[32].replace('pop esi\n    pop edi', 'pop edi\n    pop esi'))})),
    ('the bytes behind the last word are left out', 'bytes', each({
        64: ('    and r8d, 7\n', '    xor r8d, r8d\n'), 32: ('    and edx, 3\n', '    xor edx, edx\n')})),
    ('the direction flag stays set', 'direction', each({64: ('    cld\n', ''), 32: ('    cld\n', '')})),
    # The object code.
    ('an access before the first label', 'object', each({
        64: (BEGIN[64], '%%words:\n    mov al, [rsi]\n%1Begin:\n'), 32: (BEGIN[32], '%%words:\n    mov al, [esi]\n_%1Begin:\n')})),
    ('an access behind the last label', 'object', each({
        64: (END[64], '%1End:\n    mov al, [rsi]\n    jnz %%bytes\n'), 32: (END[32], '_%1End:\n    mov al, [esi]\n    jnz %%bytes\n')})),
    ('the stack is used between the labels', 'object', each({
        64: (WORDS[64], '    push rax\n    pop rax\n' + WORDS[64]), 32: (WORDS[32], '    push eax\n    pop eax\n' + WORDS[32])})),
    ('a call between the labels', 'object', each({
        64: (WORDS[64], WORDS[64] + '    call %1Exit\n'), 32: (WORDS[32], WORDS[32] + '    call _%1Exit\n')})),
    # The handler.
    ('a fault in a copy stops the kernel (the code from before)', 'result', shared(HANDLER, CALL, CALL.replace('if (!(', 'if (0 && !('))),
    ('damaged page tables only end the copy', 'reserved-bit', shared(
        HANDLER, '(context->ErrorCode & PAGE_FAULT_RESERVED)) {', 'false) {')),
    ('every fault counts as a read', 'endless', shared(HANDLER, '(context->ErrorCode & PAGE_FAULT_WRITE) != 0)) {', 'false)) {')),
    ('the kernel side of a copy ends it with an error', 'kernel-side', shared(
        FAULT, '    if (!MemorySpaceIsUserRange(address, 1)) {', '    if (false) {')),
    ('the last instruction is no part of the copy', 'labels', shared(FAULT, 'address < (uintptr_t)end', 'address + 1 < (uintptr_t)end')),
    ('the instruction behind the copy is a part of it', 'labels', shared(FAULT, 'address < (uintptr_t)end', 'address <= (uintptr_t)end')),
    ('the first instruction is no part of the copy', 'labels', shared(FAULT, 'address >= (uintptr_t)begin', 'address > (uintptr_t)begin')),
    ('a copy that must not fill fills a page', 'must-not-fill', shared(
        FAULT, '        exit = (uintptr_t)CopyUserMustNotFillExit;\n', '        exit = (uintptr_t)CopyUserMustNotFillExit;\n        mayFill = true;\n')),
    ('the wrong exit', 'labels', shared(
        FAULT, 'exit = (uintptr_t)CopyUserMustNotFillExit;', 'exit = (uintptr_t)CopyUserMayFillExit;')),
    ('a copy that may fill uses the other routine', 'result', shared(FAULT, FILLS, FILLS.replace('CopyUserMayFill', 'CopyUserMustNotFill'))),
    ('a page is filled with interrupts off', 'interrupts-off', shared(FAULT, '    if (mayFill && !__AreInterruptsOn(context)) {', '    if (false) {')),
    ('the mistake is logged each time', 'interrupts-off', shared(FAULT, 'atomic_exchange(&reported, 1) == 0', 'true')),
    ('a protection key is taken for an old copy of the entry', 'key', shared(
        FAULT, '(context->ErrorCode & __PAGE_FAULT_KEY) ||\n        ', '')),
    ('a wrong bit counts as the protection key', 'key', shared(FAULT, '__PAGE_FAULT_KEY 0x20', '__PAGE_FAULT_KEY 0x40')),
    # The decision.
    ('a write to a read-only page is repeated', 'endless', shared(COPY, READ_ONLY, '    // The page is there')),
    ('a page with an old copy ends the copy', 'result', shared(COPY, OLD_ENTRY, OLD_ENTRY.replace('return true', 'return false'))),
    ('the old copy of the entry stays', 'endless', shared(COPY, OLD_ENTRY, OLD_ENTRY.replace(
        '        CpuInvalidateMemoryCache((void*)address, pageSize);\n', ''))),
    ('a page of the kernel is repeated', 'result', shared(
        COPY, 'if (status != OS_EOK || !(attributes & MAPPING_USERSPACE)) {\n        return false;', 'if (status != OS_EOK) {\n        return false;')),
    ('a page that cannot be filled is repeated', 'endless', shared(
        COPY, 'return mayFill && DebugPageFault(context, address) == OSPAGEFAULT_RESULT_MAPPED;',
        'return mayFill && (DebugPageFault(context, address), true);')),
    # The copy functions.
    ('the first half of a failed read stays', 'half', shared(COPY, CLEAR, '')),
    ('a failed copy is reported as done', 'sleeping', shared(COPY, CLEAR + '    return status;\n', CLEAR + '    return OS_EOK;\n')),
    ('a read never fills a page', 'sleeping', shared(COPY, READ, READ.replace('mayFill', 'false'))),
    ('a write never fills a page', 'sleeping', shared(COPY, WRITE, WRITE.replace('mayFill', 'false'))),
    ('a read looks the page up first (the code from before)', 'no-lock', shared(
        COPY, READ, '    (void)__ValidateUserCopyPages(GetCurrentMemorySpace(), (uintptr_t)userBuffer & ~0xFFFUL, 1, false);\n' + READ)),
    ('a page is filled with the lock held', 'fill-lock', shared(COPY, '    bool              mayFill = false;\n', '    bool              mayFill = true;\n')),
]


def run(command, what):
    """Runs a build step. An error stops the runner, as it says nothing about the kernel."""
    result = subprocess.run([str(part) for part in command], capture_output=True, text=True, timeout=120)
    if result.returncode != 0:
        raise SystemExit(f'x86_user_copy_test: cannot build {what}:\n{result.stdout}{result.stderr}')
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


def text_of(path, edits):
    text = (ROOT / path).read_text()
    for target, before, after in edits:
        if target == path:
            if text.count(before) != 1:
                raise SystemExit(f'x86_user_copy_test: the text of a mutation is {text.count(before)} times in {path}: {before!r}')
            text = text.replace(before, after)
    return text


def check_object(directory, bits, edits):
    """Reads the object code of the assembly file. Returns the broken rules as FAIL lines."""
    source, target = directory / f'object{bits}.s', directory / f'object{bits}.obj'
    source.write_text(text_of(ASSEMBLY[bits], edits))
    run(['nasm', '-Xvc', '-f', f'win{bits}', source, '-o', target], ASSEMBLY[bits])
    listing = run(['llvm-objdump', '-d', '--no-show-raw-insn', target], 'the listing')
    labels = {name: int(address, 16) for address, name in re.findall(r'^([0-9a-f]+) <_?(CopyUser\w+)>:', listing, re.M)}
    code = [(int(address, 16), rest) for address, rest in re.findall(r'^\s+([0-9a-f]+):\s+(\S.*)$', listing, re.M)]
    problems = []
    for name in ROUTINES:
        try:
            start, begin, end, leave = (labels[name + part] for part in ('', 'Begin', 'End', 'Exit'))
        except KeyError as missing:
            return [f'FAIL object: {bits} bits, no label {missing}']
        if not start < begin < end <= leave:
            problems.append(f'{name}: the labels are in the wrong order')
        # The next routine or the end of the code ends this one.
        last = min([address for label, address in labels.items() if label in ROUTINES and address > start] + [code[-1][0] + 1])
        for address, instruction in code:
            if not start <= address < last:
                continue
            inside = begin <= address < end
            mnemonic = instruction.split()[0]
            touches = '(' in instruction and '%esp' not in instruction and '%rsp' not in instruction
            if touches and not inside:
                problems.append(f'{name}: "{instruction}" at {address:#x} is outside of the labels')
            if inside and re.match(r'(call|ret|push|pop|int|cli|sti)', mnemonic):
                problems.append(f'{name}: "{instruction}" at {address:#x} is between the labels')
            if inside and mnemonic.startswith('j'):
                goal = int(re.search(r'0x([0-9a-f]+)', instruction)[1], 16)
                if not begin <= goal <= end:
                    problems.append(f'{name}: "{instruction}" at {address:#x} leaves the copy')
        if sum(begin <= address < end and '(' in instruction for address, instruction in code) != 5:
            problems.append(f'{name}: there are not five accesses between the labels')
    return [f'FAIL object: {bits} bits, {problem}' for problem in problems]


def test(directory, bits, edits):
    """Builds and runs the test with these edits. Returns the output and the broken rules."""
    directory.mkdir()
    lines = check_object(directory, bits, edits)
    # Every symbol gets the prefix asm_. C names start with an underscore on i386, which completes it.
    prefix = 'asm' if bits == 32 else 'asm_'
    source = directory / 'usercopy.s'
    source.write_text(text_of(ASSEMBLY[bits], edits))
    run(['nasm', '-f', f'elf{bits}', '--gprefix', prefix, source, '-o', directory / 'usercopy.o'], ASSEMBLY[bits])
    compiler = [os.environ.get('CC', 'clang'), f'-m{bits}', '-std=gnu11', '-fno-pie', '-g', '-O1', '-mno-red-zone']
    flags = [*compiler, '-fms-extensions', '-ffunction-sections', '-fdata-sections', '-Werror=implicit-function-declaration',
             '-mgeneral-regs-only', '-DMOLLENOS', '-DVALI', '-D__LIBDS_KERNEL__', '-DKERNELAPI=', '-DKERNELABI=',
             '-DSERVICEAPI=', '-DSERVICEABI=', '-D__time64_t=int64_t', '-DNDEBUG', '-Wno-macro-redefined', '-Wno-format']
    for include in INCLUDES:
        flags += ['-I', ROOT / include]
    objects = [directory / 'usercopy.o']
    for index, path in enumerate((FAULT, HANDLER, COPY)):
        copy = directory / f'{index}-{Path(path).name}'
        copy.write_text(text_of(path, edits))
        objects.append(copy.with_suffix('.o'))
        run([*flags, '-c', copy, '-o', objects[-1]], path)
    objects.append(directory / 'host.o')
    run([*compiler, '-c', ROOT / HOST, '-o', objects[-1]], HOST)
    # The production C code knows the labels without the prefix.
    names = [name + part for name in ROUTINES for part in ('Begin', 'End', 'Exit')]
    binary = directory / 'x86-user-copy'
    run([*flags, ROOT / HARNESS, *objects, '-no-pie', '-Wl,--gc-sections', '-Wl,-z,noexecstack',
         *[f'-Wl,--defsym={name}=asm_{name}' for name in names], '-o', binary], f'the {bits}-bit test')
    try:
        result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=TIMEOUT)
    except subprocess.TimeoutExpired:
        raise SystemExit(f'x86_user_copy_test: the {bits}-bit test hangs in {directory}')
    failed = [line for line in lines + result.stdout.splitlines() if line.startswith('FAIL ')]
    if result.returncode not in (0, 1) or (result.returncode == 1 and 'FAIL ' not in result.stdout):
        raise SystemExit(f'x86_user_copy_test: the {bits}-bit test ended with {result.returncode}:\n'
                         f'{result.stdout[-2000:]}{result.stderr[-2000:]}')
    return '\n'.join(lines + [result.stdout.rstrip()]).strip(), {line.split()[1].rstrip(':') for line in failed}


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='vali-x86-user-copy-') as name:
        directory = Path(name)
        sizes = [64]
        if can_run_32_bit(directory):
            sizes.append(32)
        else:
            print('i386: only the object code is checked, as this host runs no 32-bit programs')
            problems = check_object(directory, 32, [])
            if problems:
                raise SystemExit('\n'.join(problems))
        for bits in sizes:
            output, failed = test(directory / f'production-{bits}', bits, [])
            print(output, flush=True)
            if failed:
                raise SystemExit(f'x86_user_copy_test: the {bits}-bit test failed')
        if args.mutation_check:
            count = 0
            for number, (reason, rule, edits) in enumerate(MUTATIONS):
                for bits, changes in edits.items():
                    if bits not in sizes:
                        continue
                    if rule == 'object':
                        # Such a routine can run in circles, so only its object code is read.
                        failed = {rule} if check_object(directory, bits, changes) else set()
                    else:
                        _, failed = test(directory / f'mutant-{number}-{bits}', bits, changes)
                    if rule not in failed:
                        raise SystemExit(f'x86_user_copy_test: mutation not caught ({bits} bits): {reason}\n'
                                         f'expected {rule}, got {sorted(failed)}')
                    print(f'Rejected mutation ({bits} bits): {reason} ({", ".join(sorted(failed))})', flush=True)
                    count += 1
            print(f'{count} mutations rejected')
    print('x86_user_copy_test: PASS')


if __name__ == '__main__':
    main()
