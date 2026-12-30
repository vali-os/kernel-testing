#!/usr/bin/env python3
"""Check that a thread whose exit was requested ends only at a safe point.

The runner builds thread_end_test.c, which runs ThreadingAdvance, ThreadExit and
ThreadJoin of kernel/threads/threads.c and SyscallHandle of kernel/api/entry.c on a
model of one core. Every modeled thread has its own stack, so a thread that is
switched out in the middle of kernel code goes on there.

A thread in state TERMINATING is ended in user code, before its first run, or when
it is STOPPED. In kernel code it is saved, queued and entered again, and its wait is
broken at every switch. A thread is saved before the scheduler gets it back, as another
core may run it then. SyscallHandle ends it before and after the handler, without
a result or a signal. A signal that cannot be added at the end of a call, because
another thread holds the mapping lock, is tried again until it is added. The runner also reads the kernel sources: only one place may
set STOPPED.

Set CC to the compiler (clang by default). --mutation-check breaks each rule in
a copy of the source and requires the check to fail.
"""
import argparse
import os
from pathlib import Path
import re
import resource
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
THREADS = 'kernel/threads/threads.c'
ENTRY = 'kernel/api/entry.c'
DEFINES = {THREADS: 'THREADS_SOURCE', ENTRY: 'ENTRY_SOURCE'}

# A store of the state STOPPED, with any of the atomic operations.
STOPPED_STORE = re.compile(r'\batomic_(?:store|exchange|compare_exchange)\w*\([^;]*?,\s*ThreadState_STOPPED\b')

STOP = '    atomic_store(&current->State, ThreadState_STOPPED);\n'
MARK_CHILDREN = '    (void)__TerminateWithChildren(current, exitCode);\n'
OUTGOING = '    canFinish = __CanFinishThread(currentThread, state);\n'
SELECTED = '        canFinish = __CanFinishThread(nextThread, state);\n'
OLD_TEST = 'state == ThreadState_TERMINATING || state == ThreadState_STOPPED;\n'
SAVE = '    if (!canFinish) {\n        ArchThreadLeave(currentThread);\n'
PENDING = '        signalsPending = atomic_load(&currentThread->Signaling.Pending) > 0;\n'
EXPEDITE = '        if (signalsPending || state == ThreadState_TERMINATING) {\n'
NEVER_RAN = '    return thread->ContextActive == NULL ||\n'
TRANSITION = '           (thread->Flags & THREADING_TRANSITION_USERMODE) != 0 ||\n'
USER_CODE = '           !IS_KERNEL_CODE(CONTEXT_IP(thread->ContextActive));\n'
STOPPED_ENDS = '    if (state == ThreadState_STOPPED) {\n        return 1;\n    }\n'
EXIT_CHECK = '    if (atomic_load(&current->State) == ThreadState_TERMINATING) {\n        ThreadExit('
JOIN_CHECK = ('        if (atomic_load(&current->State) == ThreadState_TERMINATING) {\n'
              '            oserr = OS_EINTERRUPTED;\n'
              '            break;\n'
              '        }\n')
FINISH_CHECK = ('    assert(atomic_load(&thread->State) == ThreadState_TERMINATING ||\n'
                '           atomic_load(&thread->State) == ThreadState_STOPPED);\n')
EXISTING = ('    if (state == ThreadState_TERMINATING || state == ThreadState_STOPPED ||\n'
            '        state == ThreadState_FINISHED) {\n')
REQUEST = '    while (state == ThreadState_RUNNING || state == ThreadState_INITIALIZING) {\n'
REQUEST_SWAP = 'atomic_compare_exchange_weak(&thread->State, &state, ThreadState_TERMINATING)'
CALL = '    ThreadExitIfRequested();\n'
BEFORE = CALL + '\n    if (index >= SYSTEM_CALL_COUNT) {\n'
AFTER = CALL + '\n    // Set the return code'
FORKED = '    if (ThreadFlags(thread) & THREADING_FORKED) {\n'
RESULT = '    CONTEXT_SC_RET0(context) = returnValue;\n'
SIGNAL_TRY = 'SignalProcessQueued(thread, context)'
YIELD = '        ArchThreadYield();\n'
RETRY_EXIT = '        ThreadExitIfRequested();\n'
SIGNALS = f'    while ({SIGNAL_TRY} == OS_EBUSY) {{\n{YIELD}{RETRY_EXIT}    }}\n'
SWITCH_SIGNALS = '        (void)SignalProcessQueued(nextThread, nextThread->ContextActive);\n'
NO_AFTER = (AFTER, '    // Set the return code')

# Each mutation breaks one rule and must make the test or the source check fail:
# (file, replacements of text that occurs once, reason).
MUTATIONS = [
    (THREADS, [(STOP, '')], 'ThreadExit does not set STOPPED'),
    (THREADS, [(STOP, ''), (MARK_CHILDREN, STOP + MARK_CHILDREN)], 'STOPPED is set before the children are marked'),
    (THREADS, [('    MutexUnlock(&thread->SyncObject);\n    ArchIrqStateRestore(irqState);\n',
                            '    if (thread->Handle == ThreadCurrentHandle()) {\n'
                            '        atomic_store(&thread->State, ThreadState_STOPPED);\n    }\n'
                            '    ArchIrqStateRestore(irqState);\n    MutexUnlock(&thread->SyncObject);\n')],
     'STOPPED is set while the thread holds its mutex'),
    (THREADS, [(OUTGOING, '    canFinish = ' + OLD_TEST)], 'the running thread is ended in kernel code'),
    (THREADS, [(SELECTED, '        canFinish = ' + OLD_TEST)], 'a thread from a run queue is ended in kernel code'),
    (THREADS, [(NEVER_RAN, '    if (thread->ContextActive == NULL) {\n        return 0;\n    }\n    return\n')],
     'a thread that never ran is entered'),
    (THREADS, [(NEVER_RAN, '    return\n')], 'the missing context of a new thread is not checked'),
    (THREADS, [(TRANSITION, '')], 'a thread about to enter user code is not ended'),
    (THREADS, [(USER_CODE, '           0;\n')], 'a thread in user code is not ended'),
    (THREADS, [(STOPPED_ENDS, '')], 'a STOPPED thread is not ended'),
    (THREADS, [(SAVE, '    if (!canFinish) {\n        if (state == ThreadState_RUNNING) {\n'
                      '            ArchThreadLeave(currentThread);\n        }\n')],
     'a marked thread in kernel code is not saved'),
    (THREADS, [(SAVE, SAVE.replace('!canFinish', '1'))], 'an ended thread is saved'),
    (THREADS, [(SAVE, '    if (!canFinish) {\n'),
               ('    // Set next active thread\n', '    if (currentThread != NULL) {\n        ArchThreadLeave(currentThread);\n    }\n'
                                                   '    // Set next active thread\n')],
     'a thread is saved after the scheduler has queued it'),
    (THREADS, [(PENDING, PENDING.replace(' > 0', ''))], 'a count of signals below zero breaks a wait'),
    (THREADS, [(EXPEDITE, '        if (state == ThreadState_TERMINATING) {\n')], 'a queued signal breaks no wait'),
    (THREADS, [(EXPEDITE, '        if (signalsPending) {\n')], 'the wait of a marked thread is not broken at the switch'),
    (THREADS, [(EXPEDITE, '        if (!(currentThread->Flags & THREADING_IDLE)) {\n')], 'the wait of every thread is broken at the switch'),
    (THREADS, [(EXIT_CHECK, EXIT_CHECK.replace('== ThreadState_TERMINATING', '!= ThreadState_STOPPED'))],
     'ThreadExitIfRequested ends a RUNNING thread'),
    (THREADS, [(EXIT_CHECK, EXIT_CHECK.replace('atomic_load(&current->State) == ThreadState_TERMINATING', '0'))],
     'ThreadExitIfRequested never ends the thread'),
    (THREADS, [(JOIN_CHECK, '')], 'a marked joiner waits again'),
    (THREADS, [(JOIN_CHECK, JOIN_CHECK.replace('break;', 'return oserr;'))], 'a marked joiner keeps its reference'),
    (THREADS, [('        if (oserr != OS_EOK && oserr != OS_EINTERRUPTED) {\n', '        if (oserr != OS_EOK) {\n')],
     'a signal ends the join'),
    (THREADS, [(JOIN_CHECK, JOIN_CHECK.replace('OS_EINTERRUPTED', 'OS_EOK'))], 'a marked joiner reports success'),
    (THREADS, [(FINISH_CHECK, FINISH_CHECK.replace('    assert(', '    assert(atomic_load(&thread->State) == ThreadState_RUNNING ||\n           '))],
     'ThreadingFinish accepts RUNNING'),
    (THREADS, [(FINISH_CHECK, '')], 'ThreadingFinish accepts every state'),
    (THREADS, [(FINISH_CHECK, '    assert(atomic_load(&thread->State) == ThreadState_TERMINATING);\n')],
     'ThreadingFinish refuses STOPPED'),
    (THREADS, [(EXISTING, EXISTING.replace(' || state == ThreadState_STOPPED ||\n       ', ' ||\n       '))],
     'a request changes the exit code of a STOPPED thread'),
    (THREADS, [(REQUEST, '    while (state != ThreadState_TERMINATING && state != ThreadState_FINISHED) {\n')],
     'a request replaces STOPPED'),
    (THREADS, [(REQUEST_SWAP, REQUEST_SWAP.replace('TERMINATING', 'STOPPED'))], 'a request sets STOPPED'),
    (ENTRY, [(BEFORE, '    if (index >= SYSTEM_CALL_COUNT) {\n')], 'the thread is not checked before the handler'),
    (ENTRY, [(BEFORE, '    if (index >= SYSTEM_CALL_COUNT) {\n'),
             ('    handler = &g_systemCallsTable[index];\n', CALL + '    handler = &g_systemCallsTable[index];\n')],
     'a marked thread gets the result of an invalid call'),
    (ENTRY, [NO_AFTER], 'the thread is not checked after the handler'),
    (ENTRY, [NO_AFTER, (RESULT, RESULT + CALL)], 'the thread is checked after the result is stored'),
    (ENTRY, [NO_AFTER, (SIGNALS, SIGNALS + CALL)], 'the thread is checked after the signals are added'),
    (ENTRY, [NO_AFTER, (RESULT, SIGNALS + CALL + RESULT), (SIGNALS + '    return', '    return')],
     'the signals are added before the thread is checked'),
    (ENTRY, [NO_AFTER, (FORKED, CALL + FORKED)], 'a marked forked thread does not report its completion'),
    (ENTRY, [(SIGNALS, f'    (void){SIGNAL_TRY};\n')],
     'a call returns before its signal is added (the code from before 2026-12-27)'),
    (ENTRY, [(SIGNALS, SIGNALS.replace('while (', 'if ('))], 'a signal is tried once more only'),
    (ENTRY, [(YIELD, '')], 'the thread tries again without giving the core away'),
    (ENTRY, [(RETRY_EXIT, '')], 'a marked thread keeps trying'),
    (ENTRY, [(YIELD + RETRY_EXIT, RETRY_EXIT + YIELD)], 'a thread that was marked during the yield tries again'),
    (ENTRY, [(RESULT, ''), (SIGNALS, SIGNALS + RESULT)], 'the result is stored after the signals are added'),
    (ENTRY, [(YIELD, YIELD + '        CONTEXT_SC_RET0(context) = OS_EBUSY;\n')], 'a retry changes the result'),
    (ENTRY, [(SIGNALS, '    irqstate_t irqState = ArchIrqStateDisable();\n' + SIGNALS + '    ArchIrqStateRestore(irqState);\n')],
     'the signals are added with interrupts off'),
    (ENTRY, [(SIGNALS, '    ArchThreadYield();\n' + SIGNALS)], 'a call without a signal gives the core away'),
    (THREADS, [(SWITCH_SIGNALS, SWITCH_SIGNALS.replace('(void)', 'while (').replace(');', ') == OS_EBUSY) { }'))],
     'the switch tries again'),
]


def flags():
    result = [os.environ.get('CC', 'clang'), '-std=gnu11', '-fms-extensions', '-DMOLLENOS', '-DVALI',
              '-D__LIBDS_KERNEL__', '-DKERNELAPI=', '-DKERNELABI=', '-DSERVICEAPI=', '-DSERVICEABI=',
              '-D__time64_t=int64_t', '-Wno-macro-redefined', '-fuse-ld=lld', '-g', '-no-pie',
              # The handlers that the test does not call stay unresolved.
              '-Wl,--unresolved-symbols=ignore-all',
              # SyscallHandle calls every handler through one function type.
              '-fsanitize=undefined', '-fno-sanitize=function', '-fno-sanitize-recover=all',
              '-I', str(ROOT / 'kernel/threads')]
    for include in ('kernel/include', 'boot/include', 'librt/libc/include', 'librt/libos/include',
                    'librt/libddk/system/include', 'librt/libds/include', 'librt/libgracht/include',
                    'librt/libacpi/source/include'):
        result += ['-I', str(ROOT / include)]
    return result


def check_sources(path=None, text=None):
    """Returns the failure, or None. The text replaces the file at path if given."""
    stores = []
    for source in sorted((ROOT / 'kernel').rglob('*.c')):
        name = source.relative_to(ROOT).as_posix()
        content = text if name == path else source.read_text(errors='replace')
        stores += [name] * len(STOPPED_STORE.findall(content))
    if stores != [THREADS]:
        return f'STOPPED must be set once, in ThreadExit, but is set in {stores}'
    return None


def run_test(output, path=None, text=None):
    """Runs the test, with the text in place of the file at path if given.

    Returns the failure, or None. A build error is no test failure.
    """
    binary = output / 'thread-end'
    switch = output / 'switch.o'
    command = flags()
    if path is not None:
        source = output / Path(path).name
        source.write_text(text)
        command.append(f'-D{DEFINES[path]}="{source.as_posix()}"')
    if not switch.exists():
        subprocess.run([command[0], '-std=gnu11', '-g', '-c', str(ROOT / 'testing/thread_end_switch.c'),
                        '-o', str(switch)], check=True)
    subprocess.run(command + [str(ROOT / 'testing/thread_end_test.c'), str(switch), '-o', str(binary)], check=True)
    try:
        result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=10)
    except subprocess.TimeoutExpired:
        return 'no end within 10 seconds'
    if result.returncode == 0:
        return check_sources(path, text)

    # The program prints the name of each test before it runs it.
    lines = result.stdout.strip().splitlines()
    if lines and lines[-1].startswith('line '):
        return ': '.join(lines[-2:])
    return f'exit {result.returncode} in {lines[-1] if lines else "the start"}'


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    with tempfile.TemporaryDirectory(prefix='vali-thread-end-') as directory:
        output = Path(directory)
        failure = run_test(output)
        if failure is not None:
            raise SystemExit('Thread end test failed: ' + failure)
        print('Thread end: a marked thread leaves the kernel before it ends', flush=True)
        if not args.mutation_check:
            return
        for path, replacements, reason in MUTATIONS:
            text = (ROOT / path).read_text()
            for before, after in replacements:
                assert text.count(before) == 1, f'{reason}: {before!r} occurs {text.count(before)} times'
                text = text.replace(before, after)
            failure = run_test(output, path, text)
            if failure is None:
                raise SystemExit('mutation not caught: ' + reason)
            print(f'Rejected mutation: {reason} ({failure})', flush=True)
        print(f'{len(MUTATIONS)} mutations rejected')


if __name__ == '__main__':
    main()
