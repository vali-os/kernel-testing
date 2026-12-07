"""Check NVMe storage requests: reads and writes in pieces by MDTS and chunk limits, PRPs, status mapping, a full
queue, completions and answers, a write protected namespace, flushes, and the end of requests in flight, with
ASan/UBSan."""
import argparse

import nvme_runner

# Each mutation puts a plausible mistake into request.c and must make the
# test fail: (file, define that names the source, reason, text, replacement).
MUTATIONS = (
    ('request.c', 'NVME_REQUEST_SOURCE', 'the piece limits ignore MDTS',
     '    if (mdts != 0 && mdts < 8) {', '    if (false) {'),
    ('request.c', 'NVME_REQUEST_SOURCE', 'pieces that may bounce use the direct limit',
     '        .BounceLength = controller->BounceLength,', '        .BounceLength = controller->DirectLength,'),
    ('request.c', 'NVME_REQUEST_SOURCE', 'the block length of a piece is 512 bytes on every disk',
     '        .BlockLength = sectorSize\n', '        .BlockLength = 512\n'),
    ('request.c', 'NVME_REQUEST_SOURCE', 'the high word of the starting LBA is lost',
     '    command.Cdw11 = (uint32_t)(firstSector >> 32);', '    command.Cdw11 = 0;'),
    ('request.c', 'NVME_REQUEST_SOURCE', 'the block count is not counted from zero',
     '    command.Cdw12 = slot->PieceSectors - 1U;', '    command.Cdw12 = slot->PieceSectors;'),
    ('request.c', 'NVME_REQUEST_SOURCE', 'every slot uses the first PRP list',
     '    list.Address = listSegments[0].Address + (uint64_t)slotIndex * NVME_PRP_LIST_SIZE;',
     '    list.Address = listSegments[0].Address;'),
    ('request.c', 'NVME_REQUEST_SOURCE', 'a piece starts where the request starts',
     '        request->BufferOffset + (size_t)request->SectorsDone * sectorSize,',
     '        request->BufferOffset,'),
    ('request.c', 'NVME_REQUEST_SOURCE', 'a failed piece copies its bytes back',
     '        status == OS_EOK ? (size_t)slot->PieceSectors * sectorSize : 0\n    );',
     '        (size_t)slot->PieceSectors * sectorSize\n    );'),
    ('request.c', 'NVME_REQUEST_SOURCE', 'a failed piece counts its sectors as done',
     '    if (status == OS_EOK) {\n        request->SectorsDone += slot->PieceSectors;',
     '    if (true) {\n        request->SectorsDone += slot->PieceSectors;'),
    ('request.c', 'NVME_REQUEST_SOURCE', 'the request goes on after a failed piece',
     '    if (request->Status == OS_EOK && request->SectorsDone < request->SectorCount) {',
     '    if (request->SectorsDone < request->SectorCount) {'),
    ('request.c', 'NVME_REQUEST_SOURCE', 'LBA out of range mapped to a device fault',
     '    if (code == NVME_STATUS_INVALID_FIELD || code == NVME_STATUS_LBA_OUT_OF_RANGE) {',
     '    if (code == NVME_STATUS_INVALID_FIELD) {'),
    ('request.c', 'NVME_REQUEST_SOURCE', 'the status code type ignored',
     '    if (type != NVME_STATUS_TYPE_GENERIC) {', '    if (type > NVME_STATUS_TYPE_MEDIA) {'),
    ('request.c', 'NVME_REQUEST_SOURCE', 'a namespace that is not ready is a device fault',
     '    if (code == NVME_STATUS_NAMESPACE_NOT_READY) {', '    if (false) {'),
    ('request.c', 'NVME_REQUEST_SOURCE', 'a write to a write protected namespace is started',
     '    if (write && (ns->Descriptor.Flags & STORAGE_READONLY)) {', '    if (false) {'),
    ('request.c', 'NVME_REQUEST_SOURCE', 'a read past the end of the namespace is started',
     '    if (sectorCount > sectors || firstSector > sectors - sectorCount) {', '    if (sectorCount > sectors) {'),
    ('request.c', 'NVME_REQUEST_SOURCE', 'a full submission queue is not noticed',
     '    oserr = NvmeQueueSubmit(&controller->IoQueue, command);\n    if (oserr != OS_EOK) {',
     '    oserr = NvmeQueueSubmit(&controller->IoQueue, command);\n    if (false) {'),
    ('request.c', 'NVME_REQUEST_SOURCE', 'a short device pool fails the request instead of asking again',
     '    if (oserr == OS_EOOM || oserr == OS_EBUFFER) {', '    if (false) {'),
    ('request.c', 'NVME_REQUEST_SOURCE', 'a refused first piece keeps its slot',
     '        slot->Request = NULL;\n        slot->State = slot->PieceStage == NvmePieceNone ? NvmeSlotFree : NvmeSlotHeld;'
     '\n        return oserr;',
     '        slot->Request = NULL;\n        return oserr;'),
    ('request.c', 'NVME_REQUEST_SOURCE', 'a completion is taken for a free slot',
     '        if (slot == NULL || slot->State != NvmeSlotBusy || slot->CommandId != completion.CommandId) {',
     '        if (slot == NULL) {'),
    ('request.c', 'NVME_REQUEST_SOURCE', 'the completion doorbell is not written',
     '    oserr = DeviceIoWrite(\n        &controller->Registers,\n'
     '        controller->IoQueue.CompletionDoorbell,\n        controller->IoQueue.CompletionHead,\n'
     '        sizeof(uint32_t)\n    );',
     '    oserr = OS_EOK;'),
    ('request.c', 'NVME_REQUEST_SOURCE', 'the teardown leaves requests unanswered',
     '            __SetStatus(slot->Request, result);\n            __FinishRequest(controller, slot);',
     '            __SetStatus(slot->Request, result);'),
    ('request.c', 'NVME_REQUEST_SOURCE', 'the teardown copies back the bytes of a stopped piece',
     '        // No byte of a stopped piece is copied back.\n        oserr = __ReleasePiece(controller, slot, 0);',
     '        oserr = __ReleasePiece(controller, slot, (size_t)slot->PieceSectors * 512U);'),
    ('request.c', 'NVME_REQUEST_SOURCE', 'a held slot is used again',
     '    slot->State = slot->PieceStage == NvmePieceNone ? NvmeSlotFree : NvmeSlotHeld;\n\n    // The namespace may',
     '    slot->State = NvmeSlotFree;\n\n    // The namespace may'),
    ('request.c', 'NVME_REQUEST_SOURCE', 'a kept request is answered a second time',
     '        if (request == NULL || request->State != NvmeRequestActive) {', '        if (request == NULL) {'),
    ('request.c', 'NVME_REQUEST_SOURCE', 'a kept request releases its mapping',
     '        request->State = NvmeRequestAnswered;\n',
     '        request->State = NvmeRequestAnswered;\n'
     '        (void)__ReleasePiece(controller, &controller->Slots[i], 0);\n'),
    ('request.c', 'NVME_REQUEST_SOURCE', 'a write is mapped as if the device wrote the buffer',
     '    enum DMADirection        direction = request->Kind == NvmeRequestKindWrite ? DMAToDevice : DMAFromDevice;',
     '    enum DMADirection        direction = DMAFromDevice;'),
    ('request.c', 'NVME_REQUEST_SOURCE', 'a write is sent as a Read command',
     '    command.Opcode = request->Kind == NvmeRequestKindWrite ? NVME_IO_WRITE : NVME_IO_READ;',
     '    command.Opcode = NVME_IO_READ;'),
    ('request.c', 'NVME_REQUEST_SOURCE', 'a write ends its pieces with no completed bytes',
     '        status == OS_EOK ? (size_t)slot->PieceSectors * sectorSize : 0\n    );',
     '        status == OS_EOK && request->Kind != NvmeRequestKindWrite ? (size_t)slot->PieceSectors * sectorSize : 0\n    );'),
    ('request.c', 'NVME_REQUEST_SOURCE', 'a flush is sent without a volatile write cache',
     '    if (!(controller->Identity.VolatileWriteCache & NVME_VWC_PRESENT)) {', '    if (false) {'),
    ('request.c', 'NVME_REQUEST_SOURCE', 'a flush with a volatile write cache is answered at once',
     '    gracht_server_defer_message(message, &request->Message[0]);\n    return OS_EOK;\n}\n\n// Ends a flush',
     '    gracht_server_defer_message(message, &request->Message[0]);\n'
     '    (void)ctt_storage_flush_response(message, OS_EOK);\n    return OS_EOK;\n}\n\n// Ends a flush'),
    ('request.c', 'NVME_REQUEST_SOURCE', 'a flush is sent as a Write',
     '    command.Opcode = NVME_IO_FLUSH;', '    command.Opcode = NVME_IO_WRITE;'),
    ('request.c', 'NVME_REQUEST_SOURCE', 'a flush is sent for all namespaces',
     '    command.NamespaceId = ns->Id;', '    command.NamespaceId = 0xFFFFFFFFU;'),
    ('request.c', 'NVME_REQUEST_SOURCE', 'a failed flush is answered as a success',
     '    status = NvmeRequestStatusToError(completionStatus);\n    if (status != OS_EOK) {\n        ERROR("NVMe %u: flush',
     '    status = OS_EOK;\n    if (status != OS_EOK) {\n        ERROR("NVMe %u: flush'),
    ('request.c', 'NVME_REQUEST_SOURCE', 'a flush takes a slot that is not free',
     '    // flight are not waited for.\n'
     '    slot = __FindFreeSlot(controller);\n    if (slot == NULL) {\n        return OS_EBUSY;\n    }\n',
     '    // flight are not waited for.\n'
     '    slot = __FindFreeSlot(controller);\n    if (slot == NULL) {\n        slot = &controller->Slots[0];\n    }\n'),
    ('request.c', 'NVME_REQUEST_SOURCE', 'a flush that could not be submitted keeps its slot',
     '        slot->Request = NULL;\n        slot->State = NvmeSlotFree;\n        return oserr;',
     '        slot->Request = NULL;\n        return oserr;'),
    ('request.c', 'NVME_REQUEST_SOURCE', 'a flush completion is taken for a piece',
     '        if (slot->Request->Kind == NvmeRequestKindFlush) {', '        if (false) {'),
)

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--mutation-check', action='store_true')
args = parser.parse_args()
nvme_runner.run('vali-nvme-request-', 'testing/nvme_request_test.c', MUTATIONS, args.mutation_check,
                protocols=True, includes=('testing/sd_storage_include',))
