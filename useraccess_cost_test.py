#!/usr/bin/env python3
"""Run the part cost of useraccess.c on the host, with a kernel made of a few functions.

The program compares the answer of each measured call with its table g_costs, and one wrong entry
ends the part. useraccess_cost_host.h answers what the kernel answers. ANSWERS names the text of the
kernel that each answer was read from. When such a text is gone, read the call again, correct the
stand-in and then ANSWERS.

--mutation-check gives each entry of the table another answer, breaks the calls themselves, and
requires that the test names the call. --program runs the test on another version of the program.
CC names another clang."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
PROGRAM = ROOT / 'testing/target/useraccess/useraccess.c'
HOST = ROOT / 'testing/useraccess_cost_host.h'
TIMEOUT = 120

# (calls of the table, file, function, text in it that decides the answer)
ANSWERS = [
    ('nothing', 'kernel/api/threads.c', 'ScThreadGetCurrentId', 'return ThreadCurrentHandle();'),
    ('clock', 'kernel/api/time.c', 'ScSystemTime', 'case OSTimeSource_MONOTONIC:'),
    ('wake', 'kernel/sync/futex.c', '__FutexWake', 'status = OS_ENOENT;'),
    ('wake', 'kernel/sync/futex.c', '__FutexWake', 'if (element == NULL) {\n            break;'),
    ('wait wait-deadline', 'kernel/sync/futex.c', 'FutexWait', 'return OS_EINTERRUPTED;'),
    ('event event-deadline', 'kernel/handles/set.c', 'MarkHandle', 'return status;'),
    ('event event-deadline', 'kernel/handles/set.c', 'WaitForHandleSet', '*numEventsOut = count;\n    status = OS_EOK;'),
    ('send-64 send-64-deadline send-4096', 'kernel/ipc.c', '__ReservePacket', 'packetCtx) != 0) {\n            return OS_EOK;'),
    ('send-64 send-64-deadline send-4096', 'librt/libos/ipc.c', 'IPCContextRecv', '*bytesReceived = payloadLength;\n    return OS_EOK;'),
    ('query-1 query-64 query-1024', 'kernel/api/memory.c', 'ScMemoryQueryAttributes', 'done += count;\n    }\n    return OS_EOK;'),
    ('memory-1 memory-64 memory-64-clean', 'kernel/memory/space/allocations.c', 'MSAllocationFree', 'oserr = OS_EOK;'),
]

ENTRY = re.compile(r'^    \{ "([\w-]+)", \d+, (__Cost\w+), (OS_E\w+) \},$', re.M)
ASSEMBLY = re.compile(r'#if defined\(__amd64__\)\nstatic oserr_t\n__CallOnStack\(.*?#endif\n', re.S)
STAND_IN = 'static oserr_t __CallOnStack(uintptr_t a, int b, uint64_t c, uint64_t d) { return HostStop("has no frames"); }\n'

# (reason, text of the program, new text, part of the output that must follow)
MUTATIONS = [
    ('nobody reports the event of a call without a deadline', 'oserr = OSNotificationQueuePost(&g_eventSource, IOSETIN);',
     'oserr = OS_EOK;', 'HOST sleeps on a set without events'),
    ('the event source is in no set', 'oserr = OSNotificationQueueCtrl(&g_queue, IOSET_ADD, &g_eventSource, &event);',
     'oserr = OS_EOK;', 'FAIL cost event: the kernel answered 3'),
    ('the messages stay in the ring', 'oserr = IPCContextRecv(&g_ring, &g_received[0], length, IPC_DONTWAIT, NULL, NULL, &context, &received);',
     'received = length;', 'FAIL cost send-64: the kernel answered 10'),
    ('the ring is too small for the long message', 'IPCContextCreate(__RING_SIZE, NULL, &g_ring)',
     'IPCContextCreate(__PAGE_SIZE, NULL, &g_ring)', 'FAIL cost send-4096: the kernel answered 10'),
    ('the word has the value that the wait expects', 'static _Atomic(int) g_word = 1;', 'static _Atomic(int) g_word = 0;',
     'HOST sleeps on a word that nobody wakes'),
]


def body_of(text, name):
    """The text of a function whose name starts a line."""
    m = re.search(rf'^{name}\([^;{{]*?\)\n\{{\n.*?^\}}', text, re.M | re.S)
    return m[0] if m else ''


def check_answers(names, changed=None):
    """Looks for the texts of ANSWERS in the kernel. The entry with the number changed is taken as gone."""
    failures = []
    for number, (calls, file, function, text) in enumerate(ANSWERS):
        if text not in body_of((ROOT / file).read_text(), function).replace(text if number == changed else '\0', ''):
            failures.append(f'{calls}: {function} in {file} has changed. Read what it answers now')
    known = {name for calls, *_ in ANSWERS for name in calls.split()}
    failures += [f'{name}: nobody has read what the kernel answers. Add it to ANSWERS' for name in names if name not in known]
    return failures


def run(directory, text):
    """Builds the program with this text and runs its part cost."""
    directory.mkdir()
    for name in re.findall(r'^#include <((?:ddk|internal|os)/[\w/]+\.h|ioset\.h)>', text, re.M):
        path = directory / 'include' / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text('')
    (directory / 'include/os').mkdir(exist_ok=True)
    # osdefs.h has the numbers of the answers. The headers of Vali's libc would hide those of the host.
    (directory / 'include/crtdefs.h').write_text('')
    (directory / 'include/os/osdefs.h').write_text((ROOT / 'librt/libos/include/os/osdefs.h').read_text())
    text = ASSEMBLY.sub(lambda _: STAND_IN, text.replace('(int)Syscall_FutexWake(0)', '0'))
    source, binary = directory / 'useraccess.c', directory / 'useraccess'
    source.write_text(text)
    result = subprocess.run([os.environ.get('CC', 'clang'), '-std=gnu11', '-O1', '-g', '-w', '-fsanitize=address,undefined',
                             '-fno-sanitize-recover=all', '-DUSERACCESS_ARGUMENTS="0 cost"', '-I', directory / 'include',
                             '-include', HOST, source, '-o', binary], capture_output=True, text=True, timeout=TIMEOUT)
    if result.returncode != 0:
        raise SystemExit(f'useraccess_cost_test: cannot build the program:\n{result.stderr[-3000:]}')
    try:
        result = subprocess.run([binary], capture_output=True, text=True, timeout=TIMEOUT)
    except subprocess.TimeoutExpired:
        raise SystemExit('useraccess_cost_test: the program hangs on the host')
    return result.stdout + result.stderr


def find_failures(output, count):
    lines = re.findall(r'^(?:useraccess: FAIL .*|HOST (?!ends).*|==\d+==ERROR.*|.*runtime error.*)$', output, re.M)
    if f'useraccess: PASS cost calls={count}\n' not in output or 'HOST ends' not in output:
        lines.append('the part does not pass')
    return lines


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--mutation-check', action='store_true')
    parser.add_argument('--program', type=Path, default=PROGRAM, help='The program to test (default: useraccess.c)')
    args = parser.parse_args()
    text = args.program.read_text()
    entries = ENTRY.findall(text)
    if not entries or len(entries) != text.count(', __Cost'):
        raise SystemExit('useraccess_cost_test: cannot read the table g_costs')

    with tempfile.TemporaryDirectory(prefix='vali-useraccess-cost-') as name:
        directory = Path(name)
        failures = check_answers([entry[0] for entry in entries])
        failures += find_failures(run(directory / 'program', text), len(entries))
        if failures:
            raise SystemExit('\n'.join(['useraccess_cost_test: the test failed', *failures]))
        print(f'{len(entries)} calls answer what the table expects')

        if args.mutation_check:
            mutations = list(MUTATIONS)
            for call, function, answer in entries:
                other = 'OS_EINTERRUPTED' if answer == 'OS_EOK' else 'OS_EOK'
                mutations.append((f'{call} expects {other}', f'{function}, {answer} }}', f'{function}, {other} }}',
                                  f'FAIL cost {call}: the kernel answered'))
            for number, (reason, before, after, expected) in enumerate(mutations):
                if text.count(before) != 1:
                    raise SystemExit(f'useraccess_cost_test: "{reason}" does not fit the program')
                failures = find_failures(run(directory / f'mutant-{number}', text.replace(before, after)), len(entries))
                if not any(expected in failure for failure in failures):
                    raise SystemExit(f'useraccess_cost_test: mutation not caught: {reason}: {failures}')
                print(f'Rejected mutation: {reason} ({failures[0]})', flush=True)
            for number, (calls, _, function, _) in enumerate(ANSWERS):
                if len(check_answers(calls.split(), number)) != 1:
                    raise SystemExit(f'useraccess_cost_test: mutation not caught: {function} answers something else')
                print(f'Rejected mutation: {function} answers something else ({calls})')
            print(f'{len(mutations) + len(ANSWERS)} mutations rejected')
    print('useraccess_cost_test: PASS')


if __name__ == '__main__':
    main()
