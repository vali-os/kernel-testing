#!/usr/bin/env python3
"""Check the context that GetContext of the C library stores on AMD64 and i386.

abort() and raise() send this context to processd, which starts the stack trace of the crash
report at its user stack pointer. getcontext_test.c runs the real assembly on the host.

It needs nasm and a compiler that builds 32-bit programs. CC names another compiler.
--mutation-check breaks the assembly in a copy and requires the check to fail."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SOURCES = {64: 'librt/libc/arch/amd64/_getcontext.s', 32: 'librt/libc/arch/i386/_getcontext.s'}
TIMEOUT = 20

STORE_64 = '    mov [rcx + REGISTER_USERESP], rax\n'
STORE_32 = '    mov [eax + REGISTER_USERESP], ecx\n'
# (reason, bits, text, replacement)
MUTATIONS = (
    ('the user stack pointer is 0 (the code from before 2026-12-28)', 64, STORE_64,
     '    mov qword [rcx + REGISTER_USERESP], 0\n'),
    ('the user stack pointer is 0 (the code from before 2026-12-28)', 32, STORE_32,
     '    mov dword [eax + REGISTER_USERESP], 0\n'),
    ('the user stack pointer is not stored', 64, STORE_64, ''),
    ('the user stack pointer is not stored', 32, STORE_32, ''),
    ('the stack pointer is the one inside the routine', 64, 'lea rax, [rsp + 8]', 'lea rax, [rsp]'),
    ('the stack pointer is the one inside the routine', 32, 'lea ecx, [esp + 4]', 'lea ecx, [esp]'),
    ('the user stack segment is not cleared', 64, '    mov qword [rcx + REGISTER_USERSS], 0\n', ''),
    ('the user stack segment is not cleared', 32, '    mov dword [eax + REGISTER_USERSS], 0\n', ''),
)


def run(command, what):
    """Runs a build step. An error stops the runner, as it says nothing about the assembly."""
    result = subprocess.run([str(part) for part in command], capture_output=True, text=True, timeout=60)
    if result.returncode != 0:
        raise SystemExit(f'cannot build {what}:\n{result.stdout}{result.stderr}')


def failure_of(directory, bits, text):
    """Builds and runs the test with this assembly. Returns the failed check or None."""
    directory.mkdir()
    (directory / 'getcontext.s').write_text(text)
    run(['nasm', '-f', f'elf{bits}', directory / 'getcontext.s', '-o', directory / 'getcontext.o'], SOURCES[bits])
    run([os.environ.get('CC', 'clang'), f'-m{bits}', '-std=gnu11', '-O1', '-Wall', '-Wextra', '-Werror', '-DVALI',
         '-mno-red-zone', '-fno-pie', '-no-pie', '-Wl,-z,noexecstack', '-I', ROOT / 'testing/include',
         '-idirafter', ROOT / 'librt/libos/include',
         ROOT / 'testing/getcontext_test.c', directory / 'getcontext.o', '-o', directory / 'getcontext-test'], 'the test')
    try:
        result = subprocess.run([directory / 'getcontext-test'], capture_output=True, text=True, timeout=TIMEOUT)
    except subprocess.TimeoutExpired:
        raise SystemExit(f'the test hangs in {directory}')
    if result.returncode == 0:
        print(result.stdout, end='', flush=True)
        return None
    match = re.search(r'^check failed: (.*)$', result.stdout, re.M)
    if result.returncode != 1 or match is None:
        raise SystemExit(f'the test ended with {result.returncode} without a failed check:\n'
                         f'{result.stdout}{result.stderr}')
    return match[1]


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()
    texts = {bits: (ROOT / path).read_text() for bits, path in SOURCES.items()}
    with tempfile.TemporaryDirectory(prefix='vali-getcontext-') as name:
        failures = {bits: failure_of(Path(name) / f'production-{bits}', bits, text) for bits, text in texts.items()}
        broken = [f'{bits} bits: {failure}' for bits, failure in failures.items() if failure is not None]
        if broken:
            raise SystemExit('getcontext test failed. ' + '. '.join(broken))
        if not args.mutation_check:
            return
        for number, (reason, bits, before, after) in enumerate(MUTATIONS):
            if texts[bits].count(before) != 1:
                raise SystemExit(f'{reason}: the text of the mutation is {texts[bits].count(before)} times in {SOURCES[bits]}')
            failure = failure_of(Path(name) / f'mutant-{number}', bits, texts[bits].replace(before, after))
            if failure is None:
                raise SystemExit(f'mutation not caught ({bits} bits): {reason}')
            print(f'Rejected mutation ({bits} bits): {reason} ({failure})', flush=True)
    print(f'{len(MUTATIONS)} mutations rejected')


if __name__ == '__main__':
    main()
