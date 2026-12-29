#!/usr/bin/env python3
"""Run the host tests of the USB pipes, and with --mutation-check make sure
they catch the regressions listed below.

The tests are the cases of testing/xhci_pipe_test.inc. They run the pipes of
the usbhost contract (librt/libddk/usb-hci/transfer/pipe.c) with the
real xHCI transfer, command and endpoint code and the real USB manager,
against the command ring model of testing/xhci_command_test.inc. The program
is xhci_dma_manager_test.c, which testing/xhci_mmio_test.sh and
testing/xhci_command_test.py build as well.

With --mutation-check, each mutation of the driver sources must make the
program fail with a check line or a sanitizer report. The working tree is
never changed: the xHCI driver, the common USB code and the test sources are
copied to a temporary directory, one file there is changed, and the test is
built from that copy. A mutation text that is missing from its file, or
found more than once, stops the runner with an error before anything is
built.

Set CC to the compiler (default clang). Needs Python 3 and Clang with the
address and undefined behaviour sanitizers.
"""
import argparse
from pathlib import Path
import shutil
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
import xhci_command_test as harness  # noqa: E402

ROOT = harness.ROOT
USB = ROOT / 'modules/serial/usb'
USB_HCI = ROOT / 'librt/libddk/usb-hci'
SOURCES = ('xhci_dma_manager_test.c', 'xhci_dma_manager_host.c', 'usb_transfer_bounce_host.c')

PIPE = 'librt/libddk/usb-hci/transfer/pipe.c'
MANAGER = 'librt/libddk/usb-hci/manager.c'
TRANSFER = 'modules/serial/usb/xhci/transfer.c'
COMMAND = 'modules/serial/usb/xhci/command.c'

# (file under repo root, the exact text, its replacement, what the mutation breaks)
MUTATIONS = [
    # Who gets the events of a pipe, and how it is named in them.
    (PIPE, '    if (gracht_server_register_client(message) != 0) {', '    if (false) {',
     'a pipe is opened for a client that cannot get its events'),
    (PIPE, 'pipe->ID         = atomic_fetch_add(&g_nextPipeId, 1);', 'pipe->ID         = atomic_load(&g_nextPipeId);',
     'two pipes get the same ID'),
    # Who may use a pipe, and what a request may name.
    (PIPE, 'if (pipe->ID == pipeId && pipe->Client == client) {', 'if (pipe->ID == pipeId) {',
     'another client can use the pipe'),
    (PIPE, '    if (slot->State != USB_PIPE_SLOT_IDLE) {\n        if (!(pipe->Reports & USB_PIPE_REPORT_SLOT_QUEUED)) {',
     '    if (false) {\n        if (!(pipe->Reports & USB_PIPE_REPORT_SLOT_QUEUED)) {',
     'a slot that is in a transfer is queued again'),
    (PIPE, '    if (request->slot >= pipe->SlotCount) {', '    if (false) {',
     'a slot the pipe does not have is used'),
    # The range check of a request has no mutation here: the element builder
    # of the xHCI driver refuses the same requests, so the test cannot tell.
    (PIPE, 'if (!(pipe->Reports & USB_PIPE_REPORT_SLOT_QUEUED)) {\n            pipe->Reports |= USB_PIPE_REPORT_SLOT_QUEUED;',
     'if (true) {\n            pipe->Reports |= USB_PIPE_REPORT_SLOT_QUEUED;',
     'the line for a queued slot is printed every time'),
    (PIPE, '__SubmitRequest(pipe, &requests[i], i < USB_PIPE_BATCH_MAX ? refusal : OS_EINVALPARAMS);',
     '__SubmitRequest(pipe, &requests[i], refusal);', 'a message may carry more than 32 requests'),
    (PIPE, '    if (__IsGone(pipe)) {\n        refusal = OS_ENOENT;', '    if (false) {\n        refusal = OS_ENOENT;',
     'a request for a pulled device is queued'),
    (PIPE, '    } else if (__IsFlushing(pipe)) {\n        refusal = OS_EBUSY;',
     '    } else if (false) {\n        refusal = OS_EBUSY;', 'a request is queued during a flush'),
    (PIPE, '    HCITransferBatchBegin(controller);\n', '', 'every request writes the doorbell'),

    # Results.
    (PIPE, '        count = MIN(pipe->DoneCount, USB_PIPE_BATCH_MAX);', '        count = pipe->DoneCount;',
     'an event carries more than 32 results'),
    (PIPE, '            for (i = 0; i < count; i++) {\n'
           '                index = pipe->DoneQueue[(pipe->DoneHead + i) % pipe->SlotCount];\n'
           '                pipe->Slots[index].State = USB_PIPE_SLOT_DONE;\n            }\n',
     '', 'a slot is free although its result was not sent'),
    (PIPE, '        pipe->DoneHead = (pipe->DoneHead + count) % pipe->SlotCount;\n        pipe->DoneCount -= count;\n',
     '        pipe->DoneHead = (pipe->DoneHead + count) % pipe->SlotCount;\n        pipe->DoneCount = 0;\n',
     'results beyond the first event are lost'),
    (PIPE, '        transfer->TData.Async.BytesTransferred);\n}', '        0);\n}',
     'a result carries no length'),
    (PIPE, '    __StoreResult(pipe, transfer->PipeSlot, OS_EOK, transfer->ResultCode,',
     '    __StoreResult(pipe, transfer->PipeSlot, OS_EOK, USBTRANSFERCODE_SUCCESS,',
     'a stalled transfer is reported as a success'),

    # Flush.
    (PIPE, '    if (!__IsFlushing(pipe) || pipe->QueuedCount != 0 || pipe->SendingCount != 0) {',
     '    if (!__IsFlushing(pipe) || pipe->SendingCount != 0) {', 'a flush answers while slots are with the controller'),
    (PIPE, '    __DropResults(pipe);\n    pipe->Round++;\n    pipe->State = pipe->State == USB_PIPE_GONE_FLUSHING',
     '    pipe->Round++;\n    pipe->State = pipe->State == USB_PIPE_GONE_FLUSHING',
     'a flush keeps the results that were not sent'),
    (PIPE, '    __DropResults(pipe);\n    pipe->Round++;\n    pipe->State = pipe->State == USB_PIPE_GONE_FLUSHING',
     '    __DropResults(pipe);\n    pipe->State = pipe->State == USB_PIPE_GONE_FLUSHING',
     'a flush that waited starts no new round'),
    (PIPE, '        __DropResults(pipe);\n        pipe->Round++;\n        ctt_usbhost_flush_pipe_response(message, OS_EOK, pipe->Round);',
     '        __DropResults(pipe);\n        ctt_usbhost_flush_pipe_response(message, OS_EOK, pipe->Round);',
     'a flush of an empty pipe starts no new round'),
    (PIPE, '    if (__IsFlushing(pipe)) {\n        // The client asked for its slots back.',
     '    if (false) {\n        // The client asked for its slots back.',
     'a transfer that ends during a flush does not count for it'),
    (PIPE, '    if (pipe->FlushMessage != NULL || pipe->CloseMessage != NULL) {\n        ctt_usbhost_flush_pipe_response(message, OS_EBUSY, pipe->Round);',
     '    if (false) {\n        ctt_usbhost_flush_pipe_response(message, OS_EBUSY, pipe->Round);',
     'a second flush is started while the first waits'),

    # A pulled device.
    (PIPE, '        pipe->State = pipe->State == USB_PIPE_FLUSHING ? USB_PIPE_GONE_FLUSHING : USB_PIPE_GONE;\n\n'
           '        // A transfer that still waits',
     '        // A transfer that still waits', 'a pulled device leaves its pipes open'),
    (PIPE, '            if (slot->State == USB_PIPE_SLOT_QUEUED && __IsOffHardware(slot->Transfer)) {',
     '            if (false) {', 'slots that wait for a pulled device are not taken back'),
    (PIPE, '            __StoreResult(pipe, transfer->PipeSlot, OS_ENOENT, USBTRANSFERCODE_INVALID, 0);\n            break;\n'
           '        case USB_PIPE_OPEN:',
     '            __StoreResult(pipe, transfer->PipeSlot, OS_EDEVFAULT, USBTRANSFERCODE_INVALID, 0);\n            break;\n'
     '        case USB_PIPE_OPEN:', 'a slot of a pulled device does not say OS_ENOENT'),
    (PIPE, '            pipe->Direction == (enum USBTransferDirection)description->direction && !__IsGone(pipe)) {',
     '            pipe->Direction == (enum USBTransferDirection)description->direction) {',
     'the pipe of a pulled device blocks the endpoint for a new device'),

    # Open and close.
    (PIPE, '    if (pageSize % description->slot_size != 0 || pool->RelativeOffset % description->slot_size != 0) {',
     '    if (pageSize % description->slot_size != 0) {', 'the first slot may cross a page'),
    (PIPE, '    if (pageSize % description->slot_size != 0 || pool->RelativeOffset % description->slot_size != 0) {',
     '    if (pool->RelativeOffset % description->slot_size != 0) {', 'slots may cross pages'),
    (PIPE, '    if ((pool->Token.Options.Scope & scope) != scope) {', '    if (false) {',
     'the access of the token is not checked'),
    (PIPE, '        GrantTokenScopeWrite : GrantTokenScopeRead;\n    if ((pool',
     '        GrantTokenScopeRead : GrantTokenScopeWrite;\n    if ((pool',
     'an IN pipe asks for read access and an OUT pipe for write access'),
    (PIPE, '    if (bytes > __SHMTransferLength(pool)) {', '    if (false) {',
     'the slots may be more than the pool holds'),
    (PIPE, '        description->slot_count == 0 || description->slot_count > USB_PIPE_SLOTS_MAX) {',
     '        description->slot_count == 0) {', 'no limit on the number of slots'),
    (PIPE, '    if (description->max_packet_size == 0 || (description->endpoint_address & 0x0F) == 0) {',
     '    if (description->max_packet_size == 0) {', 'a pipe on the control endpoint'),
    (PIPE, '    if ((unsigned int)description->speed > CTT_USB_SPEED_SUPER_PLUS) {', '    if (false) {',
     'a speed the contract does not have is accepted'),
    (PIPE, '    if (__EndpointHasPipe(controller, description)) {', '    if (false) {',
     'two pipes on one endpoint'),
    (PIPE, '    if (pipe->QueuedCount != 0 || pipe->FlushMessage != NULL ||\n', '    if (pipe->FlushMessage != NULL ||\n',
     'a close with slots queued shuts the pipe'),

    # The detach ends the pipes itself.
    (MANAGER, '    if (UsbPipesDetach(controller, &detach->Address) != OS_EOK) {\n        return false;\n    }\n', '',
     'a detach is answered with the pipes still mapped'),
    (MANAGER, '    if (UsbPipesDetach(controller, &detach->Address) != OS_EOK) {\n        return false;\n    }\n',
     '    (void)UsbPipesDetach(controller, &detach->Address);\n', 'a detach is answered although an unmap failed'),
    (MANAGER, '    return !__HasTransfers(controller, &detach->Address);', '    return true;',
     'a detach is answered while a queued transfer is still mapped'),
    (MANAGER, '        if (transfer->Address.HubAddress == address->HubAddress &&\n'
              '            transfer->Address.PortAddress == address->PortAddress &&\n'
              '            transfer->Address.DeviceAddress == address->DeviceAddress) {',
     '        (void)transfer; (void)address;\n        if (true) {', 'a transfer of any device holds up a detach'),
    (MANAGER, '            transfer->Address.DeviceAddress == address->DeviceAddress) {', '            true) {',
     'a transfer of the next device on the port holds up a detach'),
    (MANAGER, '    UsbPipesDeviceDetached(controller, &address);\n', '',
     'the slots that wait for a pulled device are not cancelled'),
    (MANAGER, '        if (detach->State != USB_DETACH_CLEANUP) {', '        if (false) {',
     'a detach is answered before the controller driver is done'),
    (MANAGER, '    if (detach->Status != OS_EOK && detach->Status != OS_ENOENT) {\n        return true;\n    }\n', '',
     'the pipes of a detach that was given up are unmapped'),
    (MANAGER, '        UsbManagerDetachEnded(detach, err);\n', '', 'a refused detach is never answered'),
    (MANAGER, '        __AnswerDetach(controller, controller->Detaches.head->value, OS_EOK);\n    }\n}',
     '        break;\n    }\n}', 'a controller that is taken down leaves a detach unanswered'),
    (PIPE, '        if (pipe->QueuedCount != 0 || pipe->SendingCount != 0 || pipe->FlushMessage != NULL) {',
     '        if (pipe->QueuedCount != 0 || pipe->FlushMessage != NULL) {',
     'a detach unmaps a pipe while its results are being sent'),
    (PIPE, '        if (pipe->DoneCount != 0) {\n            __SendResults(pipe);\n            if (pipe->DoneCount != 0) {\n'
           '                __DropResults(pipe);\n            }\n',
     '        if (pipe->DoneCount != 0) {\n            __SendResults(pipe);\n            if (pipe->DoneCount != 0) {\n'
     '                return OS_EBUSY;\n            }\n', 'a detach waits for a client that is gone'),
    (PIPE, '    pipe->State = USB_PIPE_DETACHED;\n    return OS_EOK;\n}\n\n// Frees the record',
     '    return OS_EOK;\n}\n\n// Frees the record', 'an unmapped pipe is not known as detached'),
    (PIPE, '    if (pipe->State == USB_PIPE_DETACHED) {\n        __FreePipe(controller, pipe);\n        return OS_ENOENT;\n    }\n',
     '', 'a close after the detach says OS_EOK'),
    (PIPE, '    if (pipe->State == USB_PIPE_DETACHED && pipe->SendingCount == 0) {', '    if (false) {',
     'a flush after the detach says OS_EOK and keeps the record'),
    (PIPE, '&slotLimit);\n    if (oserr != OS_EOK) {', '&slotLimit);\n    if (oserr != OS_EOK && oserr != OS_ENOENT) {',
     'a pipe for an absent device is mapped'),
    (TRANSFER, '    return device == NULL || XhciDeviceIsDetaching(device) ? OS_ENOENT : OS_EOK;',
     '    return device == NULL ? OS_ENOENT : OS_EOK;', 'a pipe is mapped for a device that is detaching'),

    # A teardown that is pending.
    (PIPE, '    if (pipe->State != USB_PIPE_DETACHED && controller->State.Phase >= USB_CONTROLLER_DESTROY_PENDING) {',
     '    if (false) {', 'a flush during a pending teardown is taken'),
    (PIPE, ' ||\n        controller->State.Phase >= USB_CONTROLLER_DESTROY_PENDING) {\n        return OS_EBUSY;',
     ') {\n        return OS_EBUSY;', 'a close during a pending teardown unmaps the pipe'),

    # A controller that stops while a flush waits.
    (PIPE, '        if (pipe->State == USB_PIPE_GONE && __UnmapPipe(controller, pipe) != OS_EOK) {\n            return false;\n        }\n',
     '', 'the walk over the pipes never ends for a flush that cannot be answered'),
    (PIPE, '        if (pipe->State == USB_PIPE_GONE && __UnmapPipe(controller, pipe) != OS_EOK) {\n            return false;',
     '        if (pipe->State == USB_PIPE_GONE) {\n            return false;', 'an unmap that failed is not tried again'),
    (PIPE, 'pipe->FlushMessage != NULL ||\n        controller->State.Phase', '__IsFlushing(pipe) ||\n        controller->State.Phase',
     'a close frees a pipe whose flush waits'),
    (PIPE, '    pipe->Reports |= USB_PIPE_REPORT_UNMAP_FAILED;\n', '', 'an unmap that keeps failing is logged every time'),
    (PIPE, '        if (pipe->State != USB_PIPE_DETACHED) {\n            WARNING(', '        if (false) {\n            WARNING(',
     'a pipe that is freed with its pool attached is not logged'),
    (MANAGER, '    } while (UsbPipesAnswerRequests(controller));', '    } while (false);',
     'a flush that arrived during a detach waits for the next pass'),

    # Requests that arrive while an event is being sent.
    (PIPE, '    if (pipe->QueuedCount == 0 && pipe->SendingCount == 0) {', '    if (pipe->QueuedCount == 0) {',
     'a flush drops the results of an event that is being sent'),
    (PIPE, '    if (pipe->SendingCount != 0) {\n        pipe->CloseMessage =', '    if (false) {\n        pipe->CloseMessage =',
     'a close frees the pipe under the event that is being sent'),
    (PIPE, '        pipe->SendingCount = count;\n', '', 'a pipe does not say that an event is being sent'),
    (MANAGER, '    (void)UsbPipesAnswerRequests(controller);\n    do {\n        __FinishDetaches(controller);\n'
              '    } while (UsbPipesAnswerRequests(controller));',
     '    __FinishDetaches(controller);', 'a flush that waited for an event is never answered'),
    (PIPE, '    pipe->State = USB_PIPE_GONE;\n    for (i = 0; pipe->Slots != NULL && i < pipe->SlotCount; i++) {',
     '    for (i = 0; pipe->Slots != NULL && i < pipe->SlotCount; i++) {',
     'a pipe whose close failed takes requests'),
    (PIPE, '        oserr = SHMRelease(&pipe->Pool);\n', '        oserr = OS_EOK;\n',
     'a closed pipe keeps the pool'),
    (PIPE, '    oserr = UsbTransferDmaDestroy(transfer);\n', '    oserr = OS_EOK;\n',
     'a closed pipe keeps its mappings'),
    (PIPE, '    __SendResults(pipe);\n    return __UnmapPipe(controller, pipe);\n',
     '    return __UnmapPipe(controller, pipe);\n',
     'the client is not told when the controller is taken down'),

    # The hooks of the manager.
    (MANAGER, '    if (transfer->Pipe != NULL) {\n        UsbPipeTransferEnded(transfer);\n        return ITERATOR_CONTINUE;\n    }\n',
     '', 'the manager answers and destroys a slot transfer that ended'),
    (MANAGER, '    if (transfer->Pipe != NULL) {\n        UsbPipeTransferRetired(transfer);\n        return ITERATOR_CONTINUE;\n    }\n',
     '', 'the manager answers and destroys a slot transfer that was taken back'),
    (MANAGER, '    UsbPipesSendResults(controller);\n    __FinishRequests(controller);\n\n    controller->State.OperationsInFlight--;\n'
              '    controller->State.ProcessingTransfers = false;',
     '    __FinishRequests(controller);\n\n    controller->State.OperationsInFlight--;\n    controller->State.ProcessingTransfers = false;',
     'no results event after a pass over finished transfers'),
    (MANAGER, '        if (transfer->Pipe != NULL) {\n            if (UsbPipeDetachForTransfer(controller, transfer) != OS_EOK) {\n'
              '                return;\n            }\n            continue;\n        }\n',
     '', 'controller teardown treats a slot transfer like any other'),

    # The xHCI driver.
    (TRANSFER, '    uint64_t                      offset = transfer->Dma.MappingOffset;',
     '    uint64_t                      offset = 0;', 'the controller is pointed at the start of the slot'),
    (TRANSFER, '            transfer->Dma.Mapping,\n            transfer->Dma.MappingOffset,\n',
     '            transfer->Dma.Mapping,\n            0,\n', 'the device access starts at the start of the slot'),
    (TRANSFER, '    if (code == XHCI_TRB_COMPLETION_STOPPED || code == XHCI_TRB_COMPLETION_STOPPED_LENGTH_INVALID ||',
     '    if (code == XHCI_TRB_COMPLETION_STOPPED_LENGTH_INVALID ||',
     'a Stopped event ends its transfer and halts the endpoint'),
    (TRANSFER, '    if (code == XHCI_TRB_COMPLETION_STOPPED || code == XHCI_TRB_COMPLETION_STOPPED_LENGTH_INVALID ||',
     '    if (code == XHCI_TRB_COMPLETION_STOPPED ||',
     'a Stopped - Length Invalid event ends its transfer and halts the endpoint'),
    (TRANSFER, '        code == XHCI_TRB_COMPLETION_STOPPED_SHORT_PACKET) {', '        false) {',
     'a Stopped - Short Packet event ends its transfer and halts the endpoint'),
    (TRANSFER, '    if (controller->DoorbellMode == XHCI_DOORBELL_WRITE_AT_ONCE) {\n        controller->DoorbellMode = XHCI_DOORBELL_HELD;',
     '    if (false) {\n        controller->DoorbellMode = XHCI_DOORBELL_HELD;', 'a batch does not hold the doorbell'),
    (TRANSFER, '    if (controller->DoorbellMode == XHCI_DOORBELL_HELD_AND_OWED) {\n'
               '        __WriteDoorbell(controller, controller->OwedDoorbellSlot, controller->OwedDoorbellTarget);\n    }\n'
               '    controller->DoorbellMode = XHCI_DOORBELL_WRITE_AT_ONCE;',
     '    controller->DoorbellMode = XHCI_DOORBELL_WRITE_AT_ONCE;', 'the doorbell of a batch is never written'),
    (TRANSFER, '    }\n    controller->DoorbellMode = XHCI_DOORBELL_WRITE_AT_ONCE;\n}', '    }\n}',
     'the doorbell stays held after a batch'),
    (TRANSFER, '        (controller->OwedDoorbellSlot != slotId || controller->OwedDoorbellTarget != target)) {',
     '        false) {', 'the doorbell of the first endpoint of a batch is lost'),
    (TRANSFER, '    *slotLimitOut = XHCI_RING_TRB_COUNT - 1;', '    *slotLimitOut = XHCI_RING_TRB_COUNT;',
     'the slot limit counts the link entry of the ring'),
    (COMMAND, '        maxBurst = transfer->MaxBurst;', '        maxBurst = 0;',
     'the burst size does not reach the endpoint context'),
    (COMMAND, '    } else if (transfer->Type == USBTRANSFER_TYPE_BULK && transfer->Speed >= USBSPEED_SUPER) {',
     '    } else if (transfer->Type == USBTRANSFER_TYPE_BULK) {', 'a burst size below SuperSpeed'),
    (COMMAND, '    if (endpoint->State == XHCI_ENDPOINT_HALTED) {\n        return __SubmitResetEndpoint(controller, endpoint);\n    }\n'
              '    return __SubmitStopEndpoint(controller, endpoint);',
     '    return __SubmitStopEndpoint(controller, endpoint);', 'a cancel on a halted endpoint sends Stop Endpoint'),
    (COMMAND, '    XhciTransferMarkCancelled(controller, transfer);\n\n'
              '    if (endpoint->State == XHCI_ENDPOINT_RESET_PENDING ||\n        endpoint->State == XHCI_ENDPOINT_STOP_PENDING ||',
     '    XhciTransferMarkCancelled(controller, transfer);\n\n    if (endpoint->State == XHCI_ENDPOINT_STOP_PENDING ||',
     'a cancel during a Reset Endpoint sends a second command'),
]


def copy_tree(directory):
    """A copy of the xHCI driver, the USB HCI library and the test sources,
    at the same relative places. The rest of librt is linked from the working tree."""
    tree = Path(directory) / 'tree'
    if tree.exists():
        shutil.rmtree(tree)
    shutil.copytree(USB / 'xhci', tree / 'modules/serial/usb/xhci')
    (tree / 'librt/libddk').mkdir(parents=True)
    shutil.copytree(USB_HCI, tree / 'librt/libddk/usb-hci')
    for entry in (ROOT / 'librt').iterdir():
        if entry.name != 'libddk':
            (tree / 'librt' / entry.name).symlink_to(entry)
    for entry in (ROOT / 'librt/libddk').iterdir():
        if entry.name != 'usb-hci':
            (tree / 'librt/libddk' / entry.name).symlink_to(entry)
    testing = tree / 'testing'
    testing.mkdir()
    for path in (ROOT / 'testing').iterdir():
        if path.is_file() and path.name.startswith(('xhci_', 'usb_')) and path.suffix in ('.c', '.inc', '.h'):
            shutil.copy(path, testing / path.name)
    return tree


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()

    for name, before, _, reason in MUTATIONS:
        count = (ROOT / name).read_text().count(before)
        if count != 1:
            raise SystemExit(f'mutation "{reason}": its text is found {count} times in {name}')

    with tempfile.TemporaryDirectory(prefix='vali-usb-pipe-') as directory:
        harness.generate_protocols(directory)
        binary = harness.build(directory, SOURCES, Path(directory) / 'manager')
        result = harness.run(binary)
        print('\n'.join(line for line in result.stdout.splitlines() if line.startswith('USB pipes')))
        if result.returncode != 0:
            print(result.stdout[-2000:], result.stderr[-4000:], sep='')
            raise SystemExit(f'the pipe tests failed with {result.returncode}')
        if not args.mutation_check:
            return

        survivors = []
        for name, before, after, reason in MUTATIONS:
            tree = copy_tree(directory)
            source = tree / name
            source.write_text(source.read_text().replace(before, after))
            binary = harness.build(directory, SOURCES, Path(directory) / 'mutant', tree)
            try:
                result = harness.run(binary)
            except harness.subprocess.TimeoutExpired:
                # A mutant that never ends has failed too.
                print(f'Rejected mutation: {reason} (the test did not end)', flush=True)
                continue
            if result.returncode == 0:
                survivors.append(reason)
                print(f'SURVIVED: {reason}', flush=True)
                continue
            if 'line ' not in result.stdout and 'Sanitizer' not in result.stderr and \
                    'runtime error' not in result.stderr:
                raise SystemExit(f'Mutation "{reason}" failed without a check line:\n'
                                 f'{result.stdout[-1000:]}{result.stderr[-2000:]}')
            print(f'Rejected mutation: {reason}', flush=True)
        if survivors:
            raise SystemExit(f'{len(survivors)} mutations survived: ' + '; '.join(survivors))
        print(f'USB pipes: {len(MUTATIONS)} mutations rejected')


if __name__ == '__main__':
    main()
