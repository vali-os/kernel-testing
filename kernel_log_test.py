"""Check the kernel log ring buffer in kernel/output/log.c and
SpinlockTryAcquireIrq in kernel/sync/spinlock.c on a POSIX host, once with ASan
and UBSan and once with TSan.

Set CC to the compiler, which must be a clang. --mutation-check builds changed
copies of the sources, each in a directory of its own, and fails if the test does
not catch each change. The test itself must find the fault. A changed copy that
does not end within TIME_LIMIT seconds fails the runner, which names it.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
LOG_SOURCE = ROOT / 'kernel/output/log.c'
SPINLOCK_SOURCE = ROOT / 'kernel/sync/spinlock.c'

# Seconds one run of the test may take. It needs about one second, so only a test
# that hangs gets here, also on a busy machine. No check depends on this number.
TIME_LIMIT = 300

SANITIZERS = ('address,undefined', 'thread')

# Each mutation must make an assertion in kernel_log_test.c fail or make the
# sanitizers stop the test. A mutation is one change, or a tuple of changes that
# belong together.
MUTATIONS = (
    (LOG_SOURCE, 'LOG_SOURCE',
     '        if (state != __LOG_OUTPUT_PRINTING) {',
     '        if (true) {',
     'a CPU does not wait, so the other one prints for as long as messages come'),
    (LOG_SOURCE, 'LOG_SOURCE',
     '        if (atomic_load(&g_kernelLog.OutputState) == __LOG_OUTPUT_WAITED_FOR &&',
     '        if (false &&',
     'the printing CPU prints on although another one waits'),
    (LOG_SOURCE, 'LOG_SOURCE',
     '    if (atomic_compare_exchange_strong(&g_kernelLog.OutputState, &expected, __LOG_OUTPUT_IDLE)) {',
     '    if (false && expected) {',
     'the printing is handed over although nobody waits'),
    (LOG_SOURCE, 'LOG_SOURCE',
     '        if (state != __LOG_OUTPUT_PRINTING) {',
     '        if (state == __LOG_OUTPUT_HANDED_OVER) {',
     'a second CPU waits as well'),
    (LOG_SOURCE, 'LOG_SOURCE',
     '        if (atomic_load(&g_kernelLog.OutputCore) == ArchGetProcessorCoreId()) {',
     '        if (false) {',
     'a CPU waits for itself'),
    (LOG_SOURCE, 'LOG_SOURCE',
     '                if (atomic_load(&g_kernelLog.Mode) == __LOG_MODE_PANIC) {',
     '                if (false) {',
     'a CPU waits on in a panic'),
    (LOG_SOURCE, 'LOG_SOURCE',
     '                MemorySpaceSyncProcessPending();',
     '',
     'a waiting CPU does not answer memory syncs'),
    (LOG_SOURCE, 'LOG_SOURCE',
     ('            while (atomic_load(&g_kernelLog.OutputState) != __LOG_OUTPUT_HANDED_OVER) {',
      '                MemorySpaceSyncProcessPending();'),
     ('            MemorySpaceSyncProcessPending();\n'
      '            while (atomic_load(&g_kernelLog.OutputState) != __LOG_OUTPUT_HANDED_OVER) {',
      ''),
     'a waiting CPU answers a memory sync once, before it waits'),
    (LOG_SOURCE, 'LOG_SOURCE',
     '    irqState = ArchIrqStateDisable();\n    if (__BeginOutput() == OS_EOK) {',
     '    irqState = 0;\n    if (__BeginOutput() == OS_EOK) {\n        (void)ArchIrqStateDisable();',
     'interrupts are enabled while a CPU waits'),
    (LOG_SOURCE, 'LOG_SOURCE',
     '        __EndOutput();\n    }',
     '        ArchIrqStateRestore(irqState);\n        __EndOutput();\n    }',
     'interrupts are enabled before the printing is given up'),
    (LOG_SOURCE, 'LOG_SOURCE',
     '    atomic_store(&g_kernelLog.OutputCore, ArchGetProcessorCoreId());\n',
     '',
     'the printing CPU does not store its ID'),
    (LOG_SOURCE, 'LOG_SOURCE',
     ('    atomic_store(&g_kernelLog.OutputCore, ArchGetProcessorCoreId());\n',
      '        __EndOutput();\n    }'),
     ('',
      '        atomic_store(&g_kernelLog.OutputCore, ArchGetProcessorCoreId());\n'
      '        __EndOutput();\n    }'),
     'the printing CPU stores its ID after it has printed'),
    (LOG_SOURCE, 'LOG_SOURCE',
     '            atomic_store(&g_kernelLog.OutputState, __LOG_OUTPUT_PRINTING);\n            break;',
     '            break;',
     'the state stays HANDED_OVER while the next CPU prints'),
    (LOG_SOURCE, 'LOG_SOURCE',
     '        // now. Look at the state again from the start.\n        state = __LOG_OUTPUT_IDLE;',
     '        // now. Look at the state again from the start.\n        return OS_EBUSY;',
     'a CPU that is too late to wait leaves its message behind'),
    (LOG_SOURCE, 'LOG_SOURCE',
     '        // now. Look at the state again from the start.\n        state = __LOG_OUTPUT_IDLE;',
     '        // now. Look at the state again from the start.',
     'a CPU takes the printing from the one that waits'),
    (LOG_SOURCE, 'LOG_SOURCE',
     '            atomic_load(&g_kernelLog.Mode) == __LOG_MODE_NORMAL) {',
     '            true) {',
     'panic mode stops printing for a CPU that waits'),
    (LOG_SOURCE, 'LOG_SOURCE',
     '    if (bytesToEnd < recordSize) {',
     '    if (false) {',
     'a record is written across the end of the buffer'),
    (LOG_SOURCE, 'LOG_SOURCE',
     '    if (record->Level != __LOG_PADDING_LEVEL) {\n        log->TailSequence++;\n    }',
     '    log->TailSequence++;',
     'dropping a padding record changes the oldest sequence number'),
    (LOG_SOURCE, 'LOG_SOURCE',
     '        dropped  = g_kernelLog.TailSequence - sequence;',
     '        dropped  = 0;',
     'LogRead does not report dropped messages'),
    (LOG_SOURCE, 'LOG_SOURCE',
     '    if (log->OutputPosition >= log->Tail) {\n        return;\n    }',
     '    return;',
     'the output cursor keeps pointing at a dropped record'),
    (LOG_SOURCE, 'LOG_SOURCE',
     '    } else if (written > OSKERNELLOG_MESSAGE_MAX) {\n        written = OSKERNELLOG_MESSAGE_MAX;\n    }',
     '    }',
     'the full length of a cut off message is stored'),
    (LOG_SOURCE, 'LOG_SOURCE',
     '        if (SpinlockTryAcquireIrq(&g_kernelLog.SyncObject) == OS_EOK) {',
     '        SpinlockAcquireIrq(&g_kernelLog.SyncObject);\n        if (true) {',
     'panic mode waits on a stuck lock'),
    (LOG_SOURCE, 'LOG_SOURCE',
     '    // for OutputState. Print whatever has not been printed yet.\n    __PrintPendingRecords();',
     '    // for OutputState. Print whatever has not been printed yet.',
     'panic mode does not print waiting messages'),
    (LOG_SOURCE, 'LOG_SOURCE',
     '    upgraded.HeadSequence   = g_kernelLog.TailSequence;',
     '    upgraded.HeadSequence   = 0;',
     'moving to the full buffer renumbers the messages'),
    (LOG_SOURCE, 'LOG_SOURCE',
     '        if (record->Sequence == g_kernelLog.OutputSequence) {\n'
     '            upgraded.OutputPosition = upgraded.Head;\n        }',
     '',
     'moving to the full buffer loses the output cursor'),
    (LOG_SOURCE, 'LOG_SOURCE',
     '    if (level >= sizeof(g_levelNames) / sizeof(g_levelNames[0])) {',
     '    if (false) {',
     'an unknown level reads past the name table'),
    (LOG_SOURCE, 'LOG_SOURCE',
     '    while (__SerialAvailable()) {',
     '    while (true) {',
     'messages are marked printed before any output exists'),
    (LOG_SOURCE, 'LOG_SOURCE',
     '    result->Flags        = __SerialAvailable() ? OSKERNELLOG_READ_SERIAL_CONSOLE : 0;',
     '    result->Flags        = OSKERNELLOG_READ_SERIAL_CONSOLE;',
     'LogRead reports a serial console that does not exist'),
    (LOG_SOURCE, 'LOG_SOURCE',
     '    result->Flags        = __SerialAvailable() ? OSKERNELLOG_READ_SERIAL_CONSOLE : 0;',
     '    result->Flags        = 0;',
     'LogRead hides the serial console from the syslog service'),
    (LOG_SOURCE, 'LOG_SOURCE',
     '    irqState = ArchIrqStateDisable();\n    if (__BeginOutput() == OS_EOK) {',
     '    irqState = 0;\n    if (__BeginOutput() == OS_EOK) {',
     'printing runs with interrupts enabled'),
    (SPINLOCK_SOURCE, 'SPINLOCK_SOURCE',
     '        ArchIrqStateRestore(irqState);\n        return OS_EBUSY;',
     '        return OS_EBUSY;',
     'a failed try leaves interrupts disabled'),
    (SPINLOCK_SOURCE, 'SPINLOCK_SOURCE',
     '    expected = current;',
     '    expected = atomic_load(&spinlock->Next);',
     'a try takes a ticket behind the holder'),
)


def compile_command(binary, sanitizer):
    command = [os.environ.get('CC', 'clang'), '-std=gnu11', '-fms-extensions',
               '-DMOLLENOS', '-DVALI', '-D__LIBDS_KERNEL__', '-DKERNELAPI=',
               '-DKERNELABI=', '-DSERVICEAPI=', '-DSERVICEABI=', '-D__time64_t=int64_t',
               '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
               '-Wno-unused-function', '-Wno-sign-compare', '-Wno-macro-redefined',
               '-Wno-unknown-warning-option', '-g', f'-fsanitize={sanitizer}',
               '-fno-sanitize-recover=all', '-pthread', '-fuse-ld=lld']
    for include in ('kernel/include', 'kernel/components', 'boot/include',
                    'librt/libc/include', 'librt/libos/include', 'librt/libddk/include',
                    'librt/libds/include'):
        command += ['-I', str(ROOT / include)]
    command += [str(ROOT / 'testing/kernel_log_test.c'), '-o', str(binary)]
    return command


def run_test(binary):
    """Runs the test and returns its result, or None when it does not end."""
    try:
        return subprocess.run([str(binary)], capture_output=True, text=True, errors='replace',
                              timeout=TIME_LIMIT)
    except subprocess.TimeoutExpired:
        return None


def last_line(result):
    lines = (result.stdout + result.stderr).strip().splitlines()
    failed = [line for line in lines
              if line.startswith('line ') or 'ERROR:' in line or 'runtime error:' in line]
    return (failed or lines or ['no output'])[0]


def check_sources(output, sanitizer):
    binary = output / f'test-{sanitizer}'
    subprocess.run(compile_command(binary, sanitizer), check=True)
    result = run_test(binary)
    if result is None:
        raise SystemExit(f'The test with {sanitizer} did not end within {TIME_LIMIT} seconds')
    if result.returncode != 0:
        raise SystemExit(f'The test with {sanitizer} failed:\n{result.stdout}{result.stderr}')
    print(f'{result.stdout.strip()} ({sanitizer})', flush=True)


def check_mutation(directory, source, macro, before, after, reason):
    text = source.read_text()
    changes = [(before, after)] if isinstance(before, str) else zip(before, after)
    for old, new in changes:
        assert text.count(old) == 1, old
        text = text.replace(old, new)
    directory.mkdir()
    mutant = directory / source.name
    mutant.write_text(text)
    binary = directory / 'test'
    subprocess.run(compile_command(binary, SANITIZERS[0]) + [f'-D{macro}="{mutant}"'], check=True)
    result = run_test(binary)
    if result is None:
        raise SystemExit(f'The mutation did not end within {TIME_LIMIT} seconds: {reason}')
    if result.returncode == 0:
        raise SystemExit(f'Undetected regression: {reason}')
    print(f'Rejected mutation: {reason} [{last_line(result)}]', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='vali-kernel-log-') as directory:
        output = Path(directory)
        for sanitizer in SANITIZERS:
            check_sources(output, sanitizer)
        if args.mutation_check:
            for index, mutation in enumerate(MUTATIONS):
                check_mutation(output / f'mutation-{index}', *mutation)
            print(f'{len(MUTATIONS)} mutations rejected', flush=True)


if __name__ == '__main__':
    main()
