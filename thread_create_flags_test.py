#!/usr/bin/env python3
"""Check which thread flags a program can pass to ScThreadCreate.

The runner builds thread_create_flags_test.c, which runs ScThreadCreate of
kernel/api/threads.c against a model of ThreadCreate. Only the bits of
THREADING_PROGRAM_FLAGS (kernel/include/threading.h) may pass, and every other bit
is refused before a thread is created. Today the set is empty. The test names the
set it expects, so a change of the set must change the test too.

A second build has a wider set. It checks that an allowed flag reaches ThreadCreate
unchanged and that the others are still refused.

Set CC to the compiler (clang by default). --mutation-check breaks each rule in a
copy of the source, each in its own directory, and requires the check to fail. The
first mutation is the code from before the check. A mutant that does not build or
that hangs stops the runner.
"""
import argparse
import os
from pathlib import Path
import resource
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
API = 'kernel/api/threads.c'
HEADER = 'kernel/include/threading.h'

SET = '#define THREADING_PROGRAM_FLAGS         0x00000000U\n'

# The wider set of the second build: a flag with a name and a bit without one.
WIDE_SET = '0x00000050U'

READ = 'configuration = READ_VOLATILE(Parameters->Configuration);\n'
TEST = '        if (configuration & ~THREADING_PROGRAM_FLAGS) {\n'
LOG = ('            ERROR("ScThreadCreate: configuration 0x%x has bits that a program may not set: 0x%x",\n'
       '                  configuration, configuration & ~THREADING_PROGRAM_FLAGS);\n')
REFUSE = '            return OS_EINVALPARAMS;\n        }\n'
CHECK = TEST + LOG + REFUSE
USE = '        threadCurrentMode |= configuration;\n'
SPACE = '        memorySpaceHandle  = Parameters->MemorySpaceHandle;\n'
NAME = '        name               = Parameters->Name;\n'
CREATE = '    return ThreadCreate(name, Entry, Arguments, threadCurrentMode, memorySpaceHandle,\n                        0, 0, HandleOut);\n'


def program_set(value):
    return [(SET, SET.replace('0x00000000U', value))]


# Each mutation breaks one rule and must make the test fail:
# (file, replacements of text that occurs once, reason).
MUTATIONS = [
    (API, [('        ' + READ, ''), (CHECK, ''), (USE, '        threadCurrentMode |= Parameters->Configuration;\n')],
     'the code from before the check'),
    (API, [(CHECK, '        configuration &= THREADING_PROGRAM_FLAGS;\n')], 'other bits are dropped without an error'),
    (API, [(TEST, '        if (configuration & THREADING_KERNELENTRY) {\n')], 'only the kernel entry is refused'),
    (API, [(TEST, '        if (configuration & (THREADING_KERNELENTRY | THREADING_IDLE | THREADING_INHERIT |\n'
                  '            THREADING_FORKED | THREADING_TRANSITION_USERMODE | THREADING_USERMODE)) {\n')],
     'only the flags with a name are refused'),
    (API, [(TEST, '        if (configuration != 0 && (configuration & THREADING_PROGRAM_FLAGS) == 0) {\n')],
     'an allowed flag covers another one'),
    (API, [(TEST, '        if (configuration != 0) {\n')], 'an allowed flag is refused'),
    (API, [(TEST, '        if ((configuration & ~THREADING_PROGRAM_FLAGS) && Parameters->MemorySpaceHandle == UUID_INVALID) {\n')],
     'a configuration with a memory space is not checked'),
    (API, [(CHECK, ''), (CREATE, '    oserr_t status = ThreadCreate(name, Entry, Arguments, threadCurrentMode, memorySpaceHandle,\n'
                                 '                                  0, 0, HandleOut);\n'
                                 '    if (Parameters != NULL && (configuration & ~THREADING_PROGRAM_FLAGS)) {\n'
                                 + LOG + '        return OS_EINVALPARAMS;\n    }\n    return status;\n')],
     'the thread is created before the check'),
    (API, [(USE, '        threadCurrentMode |= Parameters->Configuration;\n')], 'the configuration is read again after the check'),
    (API, [('        ' + READ, '        (void)READ_VOLATILE(Parameters->Configuration);\n'
                               '        configuration = Parameters->Configuration;\n')],
     'the configuration is read twice before the check'),
    (API, [(READ, 'configuration = Parameters->Configuration;\n')], 'the compiler may read the configuration again'),
    (API, [(LOG, '')], 'the refusal is not logged'),
    (API, [(REFUSE, '            return OS_EOK;\n        }\n')], 'the refusal is reported as success'),
    (API, [(REFUSE, '        }\n')], 'the refusal is only logged'),
    (API, [(USE, '')], 'an allowed flag is lost'),
    (API, [(SPACE, '')], 'the memory space is lost'),
    (API, [(NAME, '')], 'the name is lost'),
    (API, [('    if (Parameters != NULL) {\n', '    if (Parameters == NULL) {\n        return OS_EINVALPARAMS;\n    } else {\n')],
     'a call without parameters is refused'),
    (HEADER, program_set('THREADING_KERNELENTRY'), 'a program may set the kernel entry'),
    (HEADER, program_set('THREADING_IDLE'), 'a program may set the idle flag'),
    (HEADER, program_set('THREADING_INHERIT'), 'a program may set the inherit flag'),
    (HEADER, program_set('THREADING_FORKED'), 'a program may set the forked flag'),
    (HEADER, program_set('THREADING_TRANSITION_USERMODE'), 'a program may set the transition flag'),
    (HEADER, program_set('THREADING_USERMODE'), 'a program may set the run mode'),
    (HEADER, program_set('0x00000040U'), 'a program may set a bit without a name'),
    (HEADER, program_set('0xFFFFFFFFU'), 'a program may set every bit'),
]


def replaced(path, replacements, reason):
    """The text of a source with each replacement made. Each text must occur once."""
    text = (ROOT / path).read_text()
    for before, after in replacements:
        if text.count(before) != 1:
            raise SystemExit(f'{reason}: {before!r} occurs {text.count(before)} times in {path}')
        text = text.replace(before, after)
    return text


def run_build(directory, sources, expected):
    """Builds and runs the test with the given texts in place of the sources.

    Returns the failure, or None. A build error or a hang stops the runner."""
    directory.mkdir()
    binary = directory / 'thread-create-flags'
    command = [os.environ.get('CC', 'clang'), '-std=gnu11', '-fms-extensions', '-DMOLLENOS', '-DVALI',
               '-D__LIBDS_KERNEL__', '-DKERNELAPI=', '-DKERNELABI=', '-DSERVICEAPI=', '-DSERVICEABI=',
               '-D__time64_t=int64_t', '-Wno-macro-redefined', '-fuse-ld=lld', '-g', '-no-pie',
               # The other system calls of the file use functions that the test does not have.
               '-Wl,--unresolved-symbols=ignore-all',
               '-fsanitize=undefined', '-fno-sanitize-recover=all', f'-DEXPECTED_PROGRAM_FLAGS={expected}']
    for path, text in sources.items():
        (directory / Path(path).name).write_text(text)
    if API in sources:
        command.append(f'-DAPI_SOURCE="{(directory / Path(API).name).as_posix()}"')

    # A header of the directory comes before the one in the tree.
    command += ['-I', str(directory)]
    for include in ('kernel/include', 'boot/include', 'librt/libc/include', 'librt/libos/include',
                    'librt/libddk/system/include', 'librt/libds/include', 'librt/libgracht/include',
                    'librt/libacpi/source/include'):
        command += ['-I', str(ROOT / include)]
    subprocess.run(command + [str(ROOT / 'testing/thread_create_flags_test.c'), '-o', str(binary)],
                   check=True, timeout=120)
    result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=10)
    if result.returncode == 0:
        return None
    lines = (result.stdout + result.stderr).strip().splitlines()
    return lines[0] if lines else f'exit {result.returncode}'


def run_test(directory, sources):
    """Runs the test with the set of the tree and with the wider set. Returns the
    failure, or None."""
    directory.mkdir()
    failure = run_build(directory / 'today', sources, '0U')
    if failure is not None:
        return failure
    header = sources.get(HEADER, (ROOT / HEADER).read_text())
    if header.count(SET) != 1:
        raise SystemExit(f'{HEADER} does not hold {SET!r} once')
    wide = {**sources, HEADER: header.replace(SET, SET.replace('0x00000000U', WIDE_SET))}
    failure = run_build(directory / 'wide', wide, WIDE_SET)
    return None if failure is None else 'wider set: ' + failure


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    with tempfile.TemporaryDirectory(prefix='vali-thread-flags-') as directory:
        output = Path(directory)
        failure = run_test(output / 'tree', {})
        if failure is not None:
            raise SystemExit('Thread create flags test failed: ' + failure)
        print('Thread create flags: a program can set no flag of the kernel', flush=True)
        if not args.mutation_check:
            return
        for index, (path, replacements, reason) in enumerate(MUTATIONS):
            failure = run_test(output / f'mutant-{index}', {path: replaced(path, replacements, reason)})
            if failure is None:
                raise SystemExit('mutation not caught: ' + reason)
            print(f'Rejected mutation: {reason} ({failure})', flush=True)
        print(f'{len(MUTATIONS)} mutations rejected')


if __name__ == '__main__':
    main()
