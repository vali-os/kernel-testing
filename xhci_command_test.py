#!/usr/bin/env python3
"""Run the host tests of the xHCI command ring and the endpoint resets, and
with --mutation-check make sure they catch the regressions listed below.

The tests are the cases of testing/xhci_command_test.inc, a model of the
command ring and the endpoint contexts that xhci_dma_manager_test.c runs
against the real command.c, endpoint.c and the common USB manager. The
other cases of xhci_dma_test.c run as well, as testing/xhci_mmio_test.sh
runs them.

With --mutation-check, each mutation of the driver sources must make one of
the two test programs fail with a check line or a sanitizer report. The
working tree is never
changed: the driver directory and the test sources are copied to a
temporary directory, one file there is changed, and the tests are built
from that copy. A mutation text that is missing from its file, or found
more than once, stops the runner with an error.

Set CC to the compiler (default clang). Needs Python 3, Clang with the
address and undefined behaviour sanitizers.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DRIVER = ROOT / 'modules/serial/usb/xhci'

# The two test programs: (name, the test sources the build compiles).
PROGRAMS = (
    ('manager', ('xhci_dma_manager_test.c', 'xhci_dma_manager_host.c', 'usb_transfer_bounce_host.c')),
    ('dma', ('xhci_dma_test.c', 'xhci_dma_host.c', 'usb_transfer_work_host.c', 'usb_transfer_bounce_host.c')),
)

# (file, the exact text, its replacement, what the mutation breaks)
MUTATIONS = [
    # Time limit of a command.
    ('command.c',
     '    __CommandCheckTimeout(controller);\n'
     '    if (controller->State != XHCI_CONTROLLER_RUNNING) {\n        return;\n    }\n',
     '', 'no call of __CommandCheckTimeout'),
    ('xhci.h', '#define XHCI_COMMAND_TIMEOUT_TICKS 5\n', '#define XHCI_COMMAND_TIMEOUT_TICKS 4\n',
     'the time limit is 4 ticks'),
    ('xhci.h', '#define XHCI_COMMAND_TIMEOUT_TICKS 5\n', '#define XHCI_COMMAND_TIMEOUT_TICKS 6\n',
     'the time limit is 6 ticks'),
    ('command.c',
     '    if (controller->CommandRing.Used == 0) {\n'
     '        controller->CommandWatchIndex = XHCI_COMMAND_WATCH_NONE;\n    }\n\n'
     '    oserr = XhciRingEnqueue',
     '    oserr = XhciRingEnqueue',
     'the time counted from the queueing (the count is not started again for a command on an empty ring)'),
    ('command.c',
     '        controller->CommandWatchIndex = head;\n        controller->CommandWatchTicks = 0;\n'
     '        return;',
     '        controller->CommandWatchIndex = head;\n        controller->CommandWatchTicks = 0;',
     'the time counted from the queueing (the tick that sees a new command counts)'),

    # Abort of a command.
    ('command.c',
     '    WRITE_VOLATILE(trb->Control, XHCI_TRB_CONTROL_TYPE(XHCI_TRB_TYPE_NOOP_COMMAND) |\n'
     '        (control & XHCI_TRB_CONTROL_CYCLE));\n',
     '', 'no No Op in place of an aborted command'),
    ('command.c',
     '    WRITE_VOLATILE(trb->Control, XHCI_TRB_CONTROL_TYPE(XHCI_TRB_TYPE_NOOP_COMMAND) |\n'
     '        (control & XHCI_TRB_CONTROL_CYCLE));\n',
     '    WRITE_VOLATILE(trb->Control, XHCI_TRB_CONTROL_TYPE(XHCI_TRB_TYPE_NOOP_COMMAND));\n',
     'the No Op loses its cycle bit'),
    ('command.c',
     '    if (fault) {\n        ERROR("XHCI-Failure: command %s',
     '    if (0) {\n        ERROR("XHCI-Failure: command %s',
     'no handling of a failed abort'),
    ('command.c',
     '    if (command->Device != NULL) {\n'
     '        __CommandApply(controller, command, XHCI_TRB_COMPLETION_COMMAND_ABORTED, 0);\n    }\n',
     '', 'the waiter of an aborted command is not told'),
    ('command.c',
     '    if (command->Device == NULL || !(command->Device->Reports & XHCI_DEVICE_REPORT_COMMAND_TIMEOUT)) {',
     '    if (1) {', 'the time limit line printed for every command of a device'),

    # Command Ring Stopped and the restart of the ring.
    ('command.c',
     '    if (code == XHCI_TRB_COMPLETION_COMMAND_RING_STOPPED) {\n'
     '        __CommandRingStopped(controller, eventTrb->Parameter);\n        return;\n    }\n',
     '', 'no handling of Command Ring Stopped'),
    ('command.c',
     '    if (code == XHCI_TRB_COMPLETION_COMMAND_RING_STOPPED) {\n'
     '        __CommandRingStopped(controller, eventTrb->Parameter);\n        return;\n    }\n\n'
     '    // A completion names a command TRB. The Link TRB is none.\n'
     '    commandIndex = __CommandIndex(controller, eventTrb->Parameter);\n'
     '    if (commandIndex == XHCI_COMMAND_INDEX_NONE || commandIndex == controller->CommandRing.TrbCount - 1) {\n'
     '        return;\n    }\n',
     '    commandIndex = __CommandIndex(controller, eventTrb->Parameter);\n'
     '    if (commandIndex == XHCI_COMMAND_INDEX_NONE || commandIndex == controller->CommandRing.TrbCount - 1) {\n'
     '        return;\n    }\n'
     '    if (code == XHCI_TRB_COMPLETION_COMMAND_RING_STOPPED) {\n'
     '        __CommandRingStopped(controller, eventTrb->Parameter);\n        return;\n    }\n',
     'Command Ring Stopped checked after the pointer checks of a command'),
    ('command.c',
     '    if (stoppedIndex == controller->CommandRing.TrbCount - 1) {\n        stoppedIndex = 0;\n    }\n',
     '', 'a Command Ring Stopped pointer at the Link TRB not taken as entry 0'),
    ('command.c',
     '    if (controller->CommandRing.Used != 0) {\n        dma_mb();\n'
     '        WRITE_VOLATILE(controller->Doorbells[0], 0);\n    }\n}\n',
     '}\n', 'Command Ring Stopped does not ring the doorbell'),
    ('command.c',
     '        if (controller->CommandWatchTicks == XHCI_COMMAND_RESTART_TICKS) {',
     '        if (0) {', 'no second doorbell after an abort when Command Ring Stopped does not come'),
    ('command.c',
     '        } else if (controller->CommandWatchTicks >= XHCI_COMMAND_TIMEOUT_TICKS) {\n'
     '            __ControllerFailed(',
     '        } else if (0) {\n            __ControllerFailed(',
     'an aborted command that never finishes does not give the controller up'),
    ('command.c',
     '    __CommandReleaseSkipped(controller, commandIndex);\n    command = &controller->Commands[commandIndex];',
     '    command = &controller->Commands[commandIndex];',
     'skipped aborted entries kept when a later command completes'),
    ('command.c', '        if (lostSlot) {', '        if (0) {',
     'the late Success of a timed-out Enable Slot ignored'),

    # A controller that is given up.
    ('command.c',
     '            __CommandApply(controller, command, XHCI_TRB_COMPLETION_COMMAND_ABORTED, 0);\n'
     '        }\n        __CommandRelease(controller, command);',
     '        }\n        __CommandRelease(controller, command);',
     'a controller given up leaves the queued commands unanswered'),
    ('command.c',
     '        if (endpoint->Pending.head != NULL && __FailAllPending(controller, endpoint) != OS_EOK) {',
     '        if (0) {',
     'a controller given up keeps the transfers queued on its endpoints'),

    # Endpoint resets.
    ('command.c',
     '    return __SubmitToggleReset(controller, endpoint, contextState == XHCI_EP_CONTEXT_STATE_RUNNING);',
     '    return __SubmitSetTRDequeuePointer(controller, endpoint);',
     'Set TR Dequeue Pointer for an endpoint that is not halted'),
    ('command.c',
     '    return __SubmitToggleReset(controller, endpoint, contextState == XHCI_EP_CONTEXT_STATE_RUNNING);',
     '    return __SubmitToggleReset(controller, endpoint, true);',
     'Stop Endpoint sent to a stopped endpoint'),
    ('command.c',
     '    return __SubmitToggleReset(controller, endpoint, contextState == XHCI_EP_CONTEXT_STATE_RUNNING);',
     '    return __SubmitToggleReset(controller, endpoint, false);',
     'a running endpoint gets no Stop Endpoint'),
    ('command.c',
     '    if (endpoint->Pending.head != NULL) {\n        __ReportResetRefused(',
     '    if (0) {\n        __ReportResetRefused(',
     'a reset with transfers pending'),
    ('command.c',
     '    if (endpoint->Reports & XHCI_ENDPOINT_REPORT_RESET_REFUSED) {\n        return;\n    }\n',
     '', 'a refused reset printed every time'),
    ('endpoint.c', '    if (address->EndpointAddress & 0x80) {', '    if (0) {',
     'the direction bit of a reset ignored'),
    ('command.c',
     '    if (__InputContextBusy(controller, endpoint->Device)) {',
     '    if (0) {',
     'a reset changes the input context of a queued command of the device'),
    ('command.c',
     '            command->Endpoint->State = XHCI_ENDPOINT_RUNNING;\n'
     '            __FinishEndpointRecovery(controller, command->Endpoint);\n        } else if',
     '            command->Endpoint->State = XHCI_ENDPOINT_RUNNING;\n        } else if',
     'a detach that waits for a reset does not go on when the reset completes'),

    # Configuration and detach.
    ('command.c',
     '    if (__InputContextBusy(controller, device)) {\n        return OS_EINCOMPLETE;',
     '    if (0) {\n        return OS_EINCOMPLETE;',
     'a Configure Endpoint changes the input context of a queued command of the device'),
    ('command.c',
     '        if (device->SlotId == 0 && !__DeviceHasCommands(controller, device)) {',
     '        if (0) {',
     'a device without a slot gets Disable Slot at its detach'),
]


def generate_protocols(directory):
    for protocol in ('device', 'file', 'process', 'usb', 'contracts/driver', 'contracts/filesystem',
                     'contracts/usbhost'):
        subprocess.run(['python3', str(ROOT / 'librt/libgracht/generator/parser.py'), '--service',
                        str(ROOT / 'protocols' / (protocol + '.gr')), '--out', str(directory), '--lang-c',
                        '--client', '--server'], check=True, stdout=subprocess.DEVNULL)


def flags(directory):
    # The same flags as testing/xhci_mmio_test.sh, with every sanitizer
    # report fatal.
    result = ['-std=gnu11', '-fms-extensions', '-DKERNELAPI=', '-DKERNELABI=', '-DSERVICEAPI=static inline',
              '-DSERVICEABI=', '-D__time64_t=int64_t', '-DNDEBUG', '-DTESTING', '-DMOLLENOS', '-DVALI',
              '-Wno-macro-redefined', '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections',
              '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-g', '-I' + str(directory)]
    for include in ('librt/libfdt/include', 'kernel/include', 'boot/include', 'librt/libc/include',
                    'librt/libos/include', 'librt/libddk/include', 'librt/libds/include',
                    'librt/libgracht/include', 'librt/libacpi/source/include', 'services/deviced',
                    'services/deviced/include', 'librt/libusb/include'):
        result.append('-I' + str(ROOT / include))
    return result


def build(directory, sources, output, tree=None):
    """Build one test program. With tree, the test sources are taken from
    tree/testing, where their relative includes reach the mutated driver."""
    base = ROOT if tree is None else tree
    command = [os.environ.get('CC', 'clang')] + flags(directory)
    command += [str(base / 'testing' / source) for source in sources]
    command += ['-o', str(output)]
    subprocess.run(command, check=True)
    return output


def mutated_tree(directory, name, before, after):
    """A copy of the driver directory and of the test sources, at the same
    relative places, with one driver file changed. The common USB code and
    librt are linked from the working tree."""
    tree = Path(directory) / 'tree'
    driver = tree / 'modules/serial/usb/xhci'
    driver.mkdir(parents=True, exist_ok=True)
    for path in DRIVER.iterdir():
        if path.is_file():
            (driver / path.name).write_text(path.read_text())
    common = tree / 'modules/serial/usb/common'
    if not common.exists():
        common.symlink_to(ROOT / 'modules/serial/usb/common')
    librt = tree / 'librt'
    if not librt.exists():
        librt.symlink_to(ROOT / 'librt')
    testing = tree / 'testing'
    testing.mkdir(exist_ok=True)
    for path in (ROOT / 'testing').iterdir():
        if path.is_file() and path.name.startswith(('xhci_', 'usb_')) and path.suffix in ('.c', '.inc', '.h'):
            (testing / path.name).write_text(path.read_text())
    text = (DRIVER / name).read_text()
    if text.count(before) != 1:
        raise SystemExit(f'mutation text missing or repeated in {name}: {before!r}')
    (driver / name).write_text(text.replace(before, after))
    return tree


def run(binary):
    return subprocess.run([str(binary)], capture_output=True, text=True, timeout=600)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='vali-xhci-command-') as directory:
        generate_protocols(directory)
        for name, sources in PROGRAMS:
            binary = build(directory, sources, Path(directory) / name)
            result = run(binary)
            print(result.stdout, end='')
            if result.returncode != 0:
                print(result.stderr, end='')
                raise SystemExit(f'{sources[0]} failed with {result.returncode}')
        if not args.mutation_check:
            return
        for name, before, after, reason in MUTATIONS:
            tree = mutated_tree(directory, name, before, after)
            caught = False
            for program, sources in PROGRAMS:
                binary = build(directory, sources, Path(directory) / 'mutant', tree)
                result = run(binary)
                if result.returncode != 0:
                    # A check line, or a sanitizer report of the mutant.
                    if 'line ' not in result.stdout and 'Sanitizer' not in result.stderr and \
                            'runtime error' not in result.stderr:
                        raise SystemExit(f'Mutation "{reason}" failed without a check line:\n'
                                         f'{result.stdout}{result.stderr}')
                    caught = True
                    break
            if not caught:
                raise SystemExit(f'Mutation survived: {reason}')
            print(f'Rejected mutation: {reason}', flush=True)
        print(f'{len(MUTATIONS)} mutations rejected')


if __name__ == '__main__':
    main()
