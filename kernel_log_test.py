"""Check the kernel log ring buffer in kernel/output/log.c and
SpinlockTryAcquireIrq in kernel/sync/spinlock.c on a POSIX host with ASan and
UBSan.

Set CC to the compiler. --mutation-check builds changed copies of the sources
and fails if the test does not catch each change.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
LOG_SOURCE = ROOT / 'kernel/output/log.c'
SPINLOCK_SOURCE = ROOT / 'kernel/sync/spinlock.c'

# A mutant that hangs (for example by waiting on a stuck lock) counts as
# caught once this many seconds have passed.
MUTANT_TIMEOUT = 30

# Each mutation must make an assertion in kernel_log_test.c fail, make the
# sanitizers stop the test, or make the test hang.
MUTATIONS = (
    (LOG_SOURCE, 'LOG_SOURCE',
     '        atomic_store(&g_kernelLog.OutputState, __LOG_OUTPUT_IDLE);\n'
     '        if (!__HasPendingOutput()) {\n            return;\n        }',
     '        atomic_store(&g_kernelLog.OutputState, __LOG_OUTPUT_IDLE);\n'
     '        return;',
     'a message added while giving up OutputState is never printed'),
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
     '    // messages stay stored until LogConsoleTakeBack.\n    __PrintPendingRecords();',
     '    // messages stay stored until LogConsoleTakeBack.',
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
     '    return __SerialAvailable() ? OSLOGCONSOLE_KERNEL : OSLOGCONSOLE_NONE;',
     '    return OSLOGCONSOLE_KERNEL;',
     'LogRead reports a serial console that does not exist'),
    (LOG_SOURCE, 'LOG_SOURCE',
     '    result->ConsoleState    = (uint32_t)consoleState;',
     '    result->ConsoleState    = OSLOGCONSOLE_NONE;',
     'LogRead hides the serial console from the syslog service'),
    (LOG_SOURCE, 'LOG_SOURCE',
     '        consoleSequence = g_kernelLog.ConsoleSequence;',
     '        consoleSequence = g_kernelLog.OutputSequence;',
     'LogRead reports the output cursor in place of the release point'),
    (LOG_SOURCE, 'LOG_SOURCE',
     '    if (atomic_load(&g_kernelLog.ConsoleState) == OSLOGCONSOLE_DRIVER) {\n'
     '        __UnlockLog();\n        return OS_ENOENT;\n    }',
     '',
     'the kernel prints while a driver has the port'),
    (LOG_SOURCE, 'LOG_SOURCE',
     '    pending = __ConsoleState() == OSLOGCONSOLE_KERNEL &&\n              ',
     '    pending = ',
     'a driver state counts as waiting output'),
    (LOG_SOURCE, 'LOG_SOURCE',
     '        if (__ConsoleState() == OSLOGCONSOLE_KERNEL) {\n'
     '            __PrintRecord(&record, &text[0]);\n        }',
     '        __PrintRecord(&record, &text[0]);',
     'a stuck lock prints while a driver has the port'),
    (LOG_SOURCE, 'LOG_SOURCE',
     '    __PrintPendingRecords();\n\n    status = SerialPortRelease();',
     '    status = SerialPortRelease();',
     'a release leaves waiting messages unprinted'),
    (LOG_SOURCE, 'LOG_SOURCE',
     '    g_kernelLog.ConsoleSequence = g_kernelLog.OutputSequence;',
     '    g_kernelLog.ConsoleSequence = g_kernelLog.HeadSequence;',
     'a message added during a release is lost'),
    (LOG_SOURCE, 'LOG_SOURCE',
     '    if (state == OSLOGCONSOLE_DRIVER) {\n        return OS_EBUSY;\n    }',
     '',
     'a second release replaces the first'),
    (LOG_SOURCE, 'LOG_SOURCE',
     '            *irqStateOut = InterruptDisable();',
     '            *irqStateOut = 0;',
     'a release or resume runs with interrupts enabled'),
    (LOG_SOURCE, 'LOG_SOURCE',
     '    atomic_store(&g_kernelLog.OutputState, __LOG_OUTPUT_IDLE);\n'
     '    InterruptRestoreState(irqState);\n    __FlushOutput();',
     '    atomic_store(&g_kernelLog.OutputState, __LOG_OUTPUT_IDLE);\n    __FlushOutput();',
     'a release or resume leaves interrupts disabled'),
    (LOG_SOURCE, 'LOG_SOURCE',
     '    InterruptRestoreState(irqState);\n    __FlushOutput();\n}',
     '    InterruptRestoreState(irqState);\n}',
     'a resume does not print the waiting messages'),
    (LOG_SOURCE, 'LOG_SOURCE',
     '        if ((uint64_t)(now - start) >= __LOG_CONSOLE_WAIT_NS) {',
     '        if (false) {',
     'a release waits forever for another CPU'),
    (LOG_SOURCE, 'LOG_SOURCE',
     '    if (sequence < g_kernelLog.OutputSequence || sequence > g_kernelLog.HeadSequence) {',
     '    if (sequence > g_kernelLog.HeadSequence) {',
     'an acknowledge moves the cursor back'),
    (LOG_SOURCE, 'LOG_SOURCE',
     '    g_kernelLog.OutputPosition = position;\n    g_kernelLog.OutputSequence = sequence;',
     '    g_kernelLog.OutputSequence = sequence;',
     'an acknowledge leaves the cursor position behind'),
    (LOG_SOURCE, 'LOG_SOURCE',
     '        g_kernelLog.OutputDropped += g_kernelLog.TailSequence - sequence;',
     '',
     'messages dropped while a driver has the port are not reported'),
    (LOG_SOURCE, 'LOG_SOURCE',
     '    if (releasedTo != device) {',
     '    if (false) {',
     'a resume for another device is accepted'),
    (LOG_SOURCE, 'LOG_SOURCE',
     '    status = SerialPortResume();\n    if (status != OS_EOK) {\n        return status;\n    }\n\n    status = __LockLog();',
     '    status = OS_EOK;\n    if (status != OS_EOK) {\n        return status;\n    }\n\n    status = __LockLog();',
     'a resume prints without setting the port up'),
    (LOG_SOURCE, 'LOG_SOURCE',
     '        __RewindOutputCursor(&g_kernelLog, LOG_PANIC_REPLAY_SIZE);',
     '',
     'a take-back does not print the recent lines again'),
    (LOG_SOURCE, 'LOG_SOURCE',
     '    if (log->OutputPosition - log->Tail > size) {',
     '    if (true) {',
     'a take-back rewinds past the oldest message'),
    (LOG_SOURCE, 'LOG_SOURCE',
     '    while (position != log->Head && position < target) {',
     '    while (position != log->Head && position <= target) {',
     'a take-back skips the first message in the replay'),
    (LOG_SOURCE, 'LOG_SOURCE',
     '        irqState = InterruptDisable();\n        __PrintPendingRecords();',
     '        irqState = 0;\n        __PrintPendingRecords();',
     'printing runs with interrupts enabled'),
    (SPINLOCK_SOURCE, 'SPINLOCK_SOURCE',
     '        InterruptRestoreState(irqState);\n        return OS_EBUSY;',
     '        return OS_EBUSY;',
     'a failed try leaves interrupts disabled'),
    (SPINLOCK_SOURCE, 'SPINLOCK_SOURCE',
     '    expected = current;',
     '    expected = atomic_load(&spinlock->Next);',
     'a try takes a ticket behind the holder'),
)


def compile_command(binary):
    command = [os.environ.get('CC', 'clang'), '-std=gnu11', '-fms-extensions',
               '-DMOLLENOS', '-DVALI', '-D__LIBDS_KERNEL__', '-DKERNELAPI=',
               '-DKERNELABI=', '-DSERVICEAPI=', '-DSERVICEABI=', '-D__time64_t=int64_t',
               '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
               '-Wno-unused-function', '-Wno-sign-compare', '-Wno-macro-redefined',
               '-Wno-unknown-warning-option', '-g', '-fsanitize=address,undefined',
               '-fno-sanitize-recover=all', '-pthread', '-fuse-ld=lld']
    for include in ('kernel/include', 'kernel/components', 'boot/include',
                    'librt/libc/include', 'librt/libos/include', 'librt/libddk/include',
                    'librt/libds/include'):
        command += ['-I', str(ROOT / include)]
    command += [str(ROOT / 'testing/kernel_log_test.c'), '-o', str(binary)]
    return command


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='vali-kernel-log-') as directory:
        output = Path(directory)
        binary = output / 'test'
        command = compile_command(binary)
        subprocess.run(command, check=True)
        subprocess.run([str(binary)], check=True)
        if not args.mutation_check:
            return
        for source, macro, before, after, reason in MUTATIONS:
            text = source.read_text()
            assert text.count(before) == 1, before
            mutant = output / source.name
            mutant.write_text(text.replace(before, after))
            subprocess.run(command + [f'-D{macro}="{mutant}"'], check=True)
            try:
                result = subprocess.run([str(binary)], capture_output=True,
                                        timeout=MUTANT_TIMEOUT)
                if result.returncode == 0:
                    raise RuntimeError('Undetected regression: ' + reason)
            except subprocess.TimeoutExpired:
                pass
            print('Rejected mutation: ' + reason, flush=True)


if __name__ == '__main__':
    main()
