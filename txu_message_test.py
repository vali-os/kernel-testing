#!/usr/bin/env python3
"""Check the function messages between cores when the message pool is small.

The runner builds txu_message_test.c, which runs the senders of
kernel/components/scheduler.c, kernel/sync/signal.c and kernel/components/cpu.c
and the message code of kernel/components/txu.c on a model of four cores.

A wake or a signal to another core must not take a message from the pool, and the
target core must not touch the message of a woken thread once the wake has run.
The signal message of a thread must be in one queue at most, and every signal must
get a callback that reads the signal queue after it. A thread that signals itself is in
a system call, where the core has no interrupted context. That signal must wait for the
end of the call. An empty pool must be an
error for the other senders: nothing is queued and nothing is written.

Set CC to the compiler (clang by default). --mutation-check breaks each rule in
a copy of the source and requires the check to fail.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
CPU = 'kernel/components/cpu.c'
SCHEDULER = 'kernel/components/scheduler.c'
HANDLERS = 'kernel/components/txu.c'
SIGNAL = 'kernel/sync/signal.c'
DEFINES = {CPU: 'CPU_SOURCE', SCHEDULER: 'SCHEDULER_SOURCE', HANDLERS: 'HANDLERS_SOURCE', SIGNAL: 'SIGNAL_SOURCE'}

STORED_SEND = 'TxuMessageSendStored(object->CoreId, &object->WakeMessage, __QueueOnCoreFunction, object)'
POOL_SEND = 'TxuMessageSend(object->CoreId, CpuFunctionCustom, __QueueOnCoreFunction, object, 1)'
LAST_TRANSITION = '    { STATE_BLOCKED,  EVENT_QUEUE,        STATE_QUEUEING }\n'
DELIVERED = '        atomic_store(&Message->Delivered, 1);\n'
CALL = '        Function(Argument);\n'
STORAGE_CHECK = '        if (Storage == TxuMessageStoragePool) {\n'
PUSH = '            queue_push(&TxuReusableBin, Element);\n'
NO_MESSAGE = '    if (Message == NULL) {\n'
NO_MESSAGE_LOG = ('        ERROR("[txu] [send] no free message for core %u (type %i), nothing was sent", CoreId, Type);\n')
NOT_DELIVERED = '    atomic_store(&message->Delivered, 0);\n'
SET_ARGUMENT = '    message->Argument = argument;\n'
QUEUE = '    CpuCoreQueueIpc(GetProcessorCore(coreId), type, &message->Header);\n'
SEND_INTERRUPT = '    return ArchProcessorSendInterrupt(coreId, InterruptHandlers[type]);\n'
FAILED_SEND = '    if (Status != OS_EOK) {\n        if (!Asynchronous) {\n'
STORED_LOG = ('        ERROR("[txu] [send] failed to interrupt core %u: %u, its message stays queued", coreId, oserr);\n')
SIGNAL_CLEAR = '    atomic_store(&thread->Signaling.MessageState, ThreadSignalMessage_IDLE);\n'
SIGNAL_DELIVER = '    __DeliverSignal(thread);\n'
SIGNAL_DIRECT = '        __DeliverSignal(target);\n'
SIGNAL_QUEUE = '    streambuffer_stream_out(\n'
SIGNAL_SWAP = ('    if (!atomic_compare_exchange_strong(\n'
               '            &target->Signaling.MessageState,\n'
               '            &messageState,\n'
               '            ThreadSignalMessage_SENT)) {\n')
SIGNAL_DISABLE = '    irqState = ArchIrqStateDisable();\n' + SIGNAL_SWAP
SIGNAL_RESTORE = '        ArchIrqStateRestore(irqState);\n'
SIGNAL_RELEASE = SIGNAL_SWAP + SIGNAL_RESTORE + '        ReleaseGlobalHandle(threadId);\n'
SIGNAL_SEND = ('    oserr = TxuMessageSendStored(\n'
               '        targetCore,\n'
               '        &target->Signaling.Message,\n'
               '        __DeliverSignalMessage,\n'
               '        target\n'
               '    );\n'
               '    ArchIrqStateRestore(irqState);\n')
SIGNAL_SENT = SIGNAL_SEND + '    return oserr;\n'
SIGNAL_CONTEXT = ('        if (currentContext != NULL && !IS_KERNEL_CODE(CONTEXT_IP(currentContext))) {\n'
                  '            TRACE("[signal] [execute] case 1.2");\n'
                  '            // This runs in an interrupt, so there is one try. A signal that has\n'
                  '            // to wait stays queued.\n'
                  '            (void)SignalProcessQueued(thread, currentContext);\n        }\n')
SIGNAL_BUSY = '            return OS_EBUSY;\n'
SIGNAL_STACK_LOST = '        if (status != OS_EOK) {\n            ERROR("SignalProcessQueued: dropping'
SIGNAL_NO_HANDLER = '    if (!handler) {\n        return OS_EOK;\n    }\n'
SIGNAL_WAITING = '        if (IS_KERNEL_CODE(CONTEXT_IP(thread->ContextActive))) {\n'
SIGNAL_TAKEN = '    if (atomic_load(&thread->Signaling.Pending) > 0 &&\n'
CLEAR_CONTEXT = '        core->InterruptRegisters = NULL;\n'
HALT_SEND = '            oserr = TxuMessageSend(core->Id, CpuFunctionHalt, __HaltRequest, NULL, 1);\n'
CORES_CHECK = '            if (Status == OS_EOK) {\n                Executions++;\n'

# Each mutation breaks one rule and must make the test fail:
# (file, replacements of text that occurs once, reason).
MUTATIONS = [
    (SCHEDULER, [(STORED_SEND, POOL_SEND)], 'a wake takes a message from the pool'),
    (SCHEDULER, [(LAST_TRANSITION, LAST_TRANSITION.rstrip('\n') + ',\n    { STATE_QUEUEING, EVENT_QUEUE, STATE_QUEUEING }\n')],
     'a second wake is sent while the first is on its way'),
    (HANDLERS, [(STORAGE_CHECK, '        if (1) {\n')], 'the message of a thread goes in the bin'),
    (HANDLERS, [('        TxuMessageStorageCaller,\n', '        TxuMessageStoragePool,\n')],
     'the message of a thread is marked as a pool message'),
    (HANDLERS, [(STORAGE_CHECK, '        if (Message->Storage == TxuMessageStoragePool) {\n')],
     'the handler reads the message after the function ran'),
    (HANDLERS, [(DELIVERED, ''), (CALL, CALL + DELIVERED)], 'the handler writes the message after the function ran'),
    (HANDLERS, [(STORAGE_CHECK, '        if (0) {\n')], 'a pool message does not come back'),
    (HANDLERS, [(CALL, ''), (PUSH + '        }\n', PUSH + '        }\n' + CALL)],
     'a pool message comes back before its function ran'),
    (HANDLERS, [(NO_MESSAGE, '    if (0) {\n')], 'an empty pool is not checked'),
    (HANDLERS, [('        return OS_EBUFFER;\n', '        return OS_EOK;\n')], 'an empty pool is no error'),
    (HANDLERS, [(NO_MESSAGE_LOG, '')], 'an empty pool is not logged'),
    (HANDLERS, [(NOT_DELIVERED, ''), (QUEUE, QUEUE + NOT_DELIVERED)], 'the sender writes the message after it is queued'),
    (HANDLERS, [(SET_ARGUMENT, ''), (QUEUE, QUEUE + SET_ARGUMENT)], 'the message is queued before it is complete'),
    (HANDLERS, [(QUEUE, ''), (SEND_INTERRUPT, SEND_INTERRUPT.replace('return', 'oserr_t oserr =') + QUEUE + '    return oserr;\n')],
     'the interrupt is sent before the message is queued'),
    (HANDLERS, [(FAILED_SEND, FAILED_SEND.replace('{\n', '{\n        queue_push(&TxuReusableBin, &Message->Header);\n', 1))],
     'a queued message also goes in the bin when the interrupt fails'),
    (HANDLERS, [(STORED_LOG + '    }\n    return oserr;\n', STORED_LOG + '    }\n    return OS_EOK;\n')],
     'a wake hides a failed interrupt'),
    (HANDLERS, [(STORED_LOG, '')], 'a wake does not log a failed interrupt'),
    (SIGNAL, [(SIGNAL_CLEAR, ''), (SIGNAL_DELIVER, SIGNAL_DELIVER + SIGNAL_CLEAR)],
     'the signal callback clears the state after it has read the queue'),
    (SIGNAL, [(SIGNAL_CLEAR, '')], 'the signal callback does not clear the state'),
    (SIGNAL, [(SIGNAL_DIRECT, SIGNAL_CLEAR.replace('    atomic', '        atomic').replace('thread', 'target', 1) + SIGNAL_DIRECT)],
     'a signal on the own core clears the state'),
    (SIGNAL, [(SIGNAL_SWAP, '    if (0) {\n')], 'a signal is sent without the swap'),
    (SIGNAL, [(SIGNAL_SWAP, SIGNAL_SWAP.replace('SENT)) {', 'SENT) && 0) {'))],
     'a sender queues a message that is already on its way'),
    (SIGNAL, [(SIGNAL_QUEUE, '    int sent = atomic_load(&target->Signaling.MessageState);\n' + SIGNAL_QUEUE),
              (SIGNAL_SWAP, SIGNAL_SWAP.replace('if (', 'if (sent || '))],
     'a sender looks at the state before its signal is queued'),
    (SIGNAL, [(SIGNAL_RELEASE, SIGNAL_SWAP + SIGNAL_RESTORE)], 'a sender without a message keeps its reference'),
    (SIGNAL, [(SIGNAL_SEND, SIGNAL_SEND + '    ReleaseGlobalHandle(threadId);\n')],
     'the reference of a queued callback is released by the sender'),
    (SIGNAL, [(SIGNAL_SEND, SIGNAL_SEND + '    if (oserr != OS_EOK) {\n        ReleaseGlobalHandle(threadId);\n    }\n')],
     'the sender releases the reference after a failed interrupt'),
    (SIGNAL, [(SIGNAL_SENT, SIGNAL_SEND + '    return OS_EOK;\n')], 'a signal hides a failed interrupt'),
    (SIGNAL, [(SIGNAL_SEND, '    oserr = TxuMessageSend(targetCore, CpuFunctionCustom, __DeliverSignalMessage, target, 1);\n'
                             '    ArchIrqStateRestore(irqState);\n')],
     'a signal takes a message from the pool'),
    (SIGNAL, [(SIGNAL_DISABLE, '    irqState = 1;\n' + SIGNAL_SWAP)],
     'the swap and the send run with interrupts on'),
    (SIGNAL, [(SIGNAL_SWAP + SIGNAL_RESTORE, SIGNAL_SWAP)],
     'interrupts stay off when the message is already on its way'),
    (SIGNAL, [(SIGNAL_SEND, SIGNAL_SEND.replace('    ArchIrqStateRestore(irqState);\n', ''))],
     'interrupts stay off after the message is sent'),
    (SIGNAL, [(SIGNAL_DISABLE, SIGNAL_SWAP), (SIGNAL_RESTORE + '        ReleaseGlobalHandle', '        ReleaseGlobalHandle'),
              (SIGNAL_SEND, '    irqState = ArchIrqStateDisable();\n' + SIGNAL_SEND)],
     'interrupts are turned off after the swap'),
    (SIGNAL, [(SIGNAL_CONTEXT, SIGNAL_CONTEXT.replace('currentContext != NULL && ', ''))],
     'a thread that signals itself has no interrupted context (the code from before 2026-12-27)'),
    (SIGNAL, [(SIGNAL_CONTEXT, SIGNAL_CONTEXT.replace('currentContext != NULL', 'currentContext == NULL'))],
     'only a missing context gets the signals'),
    (SIGNAL, [(SIGNAL_CONTEXT, SIGNAL_CONTEXT + '        if (currentContext == NULL) {\n'
                               '            SignalProcessQueued(thread, thread->ContextActive);\n        }\n')],
     'a signal to itself goes to the context of the last switch'),
    (SIGNAL, [(SIGNAL_CONTEXT, SIGNAL_CONTEXT.replace(' && !IS_KERNEL_CODE(CONTEXT_IP(currentContext))', ''))],
     'an interrupted system call gets the signals'),
    (SIGNAL, [(SIGNAL_CONTEXT, '')], 'interrupted user code does not get the signals'),
    (SIGNAL, [(SIGNAL_WAITING, SIGNAL_WAITING.replace('IS_KERNEL', '!IS_KERNEL'))],
     'the wait of a thread in user code is broken'),
    (SIGNAL, [(SIGNAL_BUSY, '            break;\n')], 'the caller is not told that a signal had to wait'),
    (SIGNAL, [(SIGNAL_BUSY, '            continue;\n')], 'an interrupt tries again and again'),
    (SIGNAL, [(SIGNAL_STACK_LOST, '        if (status != OS_EOK) {\n            return OS_EBUSY;\n        }\n' + SIGNAL_STACK_LOST)],
     'a stack that cannot take the frame is tried again'),
    (SIGNAL, [(SIGNAL_NO_HANDLER, SIGNAL_NO_HANDLER.replace('OS_EOK', 'OS_EBUSY'))],
     'a signal without a handler is tried again'),
    (SIGNAL, [(SIGNAL_TAKEN, '    if (\n')],
     'a message breaks a wait after its signal was taken (the code from before 2026-12-28)'),
    (SIGNAL, [(SIGNAL_TAKEN, SIGNAL_TAKEN.replace('> 0', '!= 0'))], 'a count below zero breaks a wait'),
    (CPU, [(CLEAR_CONTEXT, '')], 'the context of an ended interrupt is kept'),
    (CPU, [(HALT_SEND, HALT_SEND + '            oserr = OS_EOK;\n')], 'the halt counts cores it did not reach'),
    (CPU, [(CORES_CHECK, CORES_CHECK.replace('Status == OS_EOK', '1'))],
     'the send to several cores counts cores it did not reach'),
]


def flags():
    result = [os.environ.get('CC', 'clang'), '-std=gnu11', '-fms-extensions', '-DMOLLENOS', '-DVALI',
              '-D__LIBDS_KERNEL__', '-DKERNELAPI=', '-DKERNELABI=', '-DSERVICEAPI=', '-DSERVICEABI=',
              '-D__time64_t=int64_t', '-DNDEBUG', '-Wno-macro-redefined', '-fuse-ld=lld', '-ffunction-sections',
              '-fdata-sections', '-Wl,--gc-sections', '-g', '-fsanitize=undefined', '-fno-sanitize-recover=all',
              '-I', str(ROOT / 'kernel/components')]
    for include in ('kernel/include', 'boot/include', 'librt/libc/include', 'librt/libos/include',
                    'librt/libddk/system/include', 'librt/libds/include', 'librt/libgracht/include',
                    'librt/libacpi/source/include'):
        result += ['-I', str(ROOT / include)]
    return result


def run_test(output, path=None, text=None):
    """Runs the test, with the text in place of the file at path if given.

    Returns the failure, or None. A build error is no test failure.
    """
    binary = output / 'txu-message'
    command = flags()
    if path is not None:
        source = output / Path(path).name
        source.write_text(text)
        command.append(f'-D{DEFINES[path]}="{source.as_posix()}"')
    subprocess.run(command + [str(ROOT / 'testing/txu_message_test.c'), '-o', str(binary)], check=True)
    try:
        result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=60)
    except subprocess.TimeoutExpired:
        return 'no end within 60 seconds'
    if result.returncode == 0:
        return None

    # The program prints the name of each test before it runs it.
    lines = result.stdout.strip().splitlines()
    if lines and lines[-1].startswith('line '):
        return ': '.join(lines[-2:])
    return f'exit {result.returncode} in {lines[-1] if lines else "the start"}'


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='vali-txu-message-') as directory:
        output = Path(directory)
        failure = run_test(output)
        if failure is not None:
            raise SystemExit('Message test failed: ' + failure)
        print('Messages: a wake or a signal needs no pool message, and an empty pool is an error', flush=True)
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
