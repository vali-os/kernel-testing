"""Check the NVMe recovery and asynchronous events: command deadlines, Abort, controller reset, the CID
generation, a fatal status, requests during a reset, namespaces across a reset, failed resets, a controller that
never stops, namespace notices, error and health events, lost log pages, stray and failed event requests and
namespaces that go during a read, with ASan/UBSan."""
import argparse

import nvme_runner

# Each mutation puts a plausible mistake into one source and must make the
# test fail: (file, define that names the source, reason, text, replacement).
MUTATIONS = (
    ('worker.c', 'NVME_WORKER_SOURCE', 'a late command resets the controller without an Abort',
     '        if (slot->Timeout == NvmeSlotAbortSent) {', '        if (true) {'),
    ('request.c', 'NVME_REQUEST_SOURCE', 'a new command in the slot of an aborted one starts as already aborted',
     '    slot->Timeout = NvmeSlotInTime;\n', ''),
    ('admin.c', 'NVME_ADMIN_SOURCE', 'the Abort outcome is read the wrong way round',
     '? NvmeAbortNotDone : NvmeAbortDone;', '? NvmeAbortDone : NvmeAbortNotDone;'),
    ('worker.c', 'NVME_WORKER_SOURCE', 'an aborted command gets no new deadline',
     '        slot->Timeout = NvmeSlotAbortSent;\n        slot->DeadlineUs = now + NVME_IO_TIMEOUT_US;\n',
     '        slot->Timeout = NvmeSlotAbortSent;\n'),
    ('worker.c', 'NVME_WORKER_SOURCE', 'a failed Abort does not reset the controller',
     '        if (oserr != OS_EOK) {\n            ERROR("NVMe %u: the Abort of CID 0x%x failed: %u"',
     '        if (oserr != OS_EOK && false) {\n            ERROR("NVMe %u: the Abort of CID 0x%x failed: %u"'),
    ('worker.c', 'NVME_WORKER_SOURCE', 'CSTS.CFS is not checked while commands are in flight',
     '    if (status & NVME_CSTS_CFS) {\n        ERROR("NVMe %u: the controller reports a fatal error',
     '    if (false) {\n        ERROR("NVMe %u: the controller reports a fatal error'),
    ('worker.c', 'NVME_WORKER_SOURCE', 'the reset leaves the commands in flight unanswered',
     '    status = NvmeRequestEndAll(controller, OS_EDEVFAULT);', '    status = OS_EOK;'),
    ('worker.c', 'NVME_WORKER_SOURCE', 'the reset keeps the generation',
     '    controller->Generation++;\n', ''),
    ('request.c', 'NVME_REQUEST_SOURCE', 'a completion of an older generation is not told apart',
     '        if (NVME_CID_GENERATION(completion.CommandId) != (controller->Generation & NVME_CID_GENERATION_MASK)) {',
     '        if (false) {'),
    ('controller.c', 'NVME_CONTROLLER_SOURCE', 'the reset does not clear the queues',
     '        memset(DMABufferData(queues[i]), 0, DMABufferSize(queues[i]));', '        (void)queues[i];'),
    ('namespace.c', 'NVME_NAMESPACE_SOURCE', 'an unchanged namespace gets a new disk after a reset',
     '    unchanged = __FindUnchanged(previous, namespaceId, data, sectorSize);', '    unchanged = NULL;'),
    ('namespace.c', 'NVME_NAMESPACE_SOURCE', 'a namespace that changed size keeps its disk',
     '            ns->Descriptor.SectorCount == data->Size &&\n', ''),
    ('namespace.c', 'NVME_NAMESPACE_SOURCE', 'a namespace that is gone stays registered',
     '    __RemoveNamespaces(controller, &previous);\n', ''),
    ('worker.c', 'NVME_WORKER_SOURCE', 'a failed reset is not tried again',
     '    for (attempt = 1; attempt <= NVME_RESET_ATTEMPTS; attempt++) {',
     '    for (attempt = 1; attempt <= 1; attempt++) {'),
    ('worker.c', 'NVME_WORKER_SOURCE', 'a controller given up after failed resets keeps its disks',
     '    NvmeNamespaceUnregisterAll(controller, SYS_STORAGE_UNREGISTER_REASON_DISK_GONE);\n    controller->State = NvmeControllerFailed;',
     '    controller->State = NvmeControllerFailed;'),
    ('worker.c', 'NVME_WORKER_SOURCE', 'a controller given up after failed resets unregisters its disks as reachable',
     '    NvmeNamespaceUnregisterAll(controller, SYS_STORAGE_UNREGISTER_REASON_DISK_GONE);\n    controller->State = NvmeControllerFailed;',
     '    NvmeNamespaceUnregisterAll(controller, SYS_STORAGE_UNREGISTER_REASON_DRIVER_STOPPING);\n    controller->State = NvmeControllerFailed;'),
    ('worker.c', 'NVME_WORKER_SOURCE', 'a removal during a reset is overwritten by the next attempt',
     '        if (controller->State == NvmeControllerRemoving) {\n            return OS_ECANCELLED;\n        }\n'
     '        if (controller->State == NvmeControllerUnresponsive) {',
     '        if (controller->State == NvmeControllerUnresponsive) {'),
    ('request.c', 'NVME_REQUEST_SOURCE', 'a read during a reset is started',
     '    if (controller->State == NvmeControllerResetting) {\n        return OS_EBUSY;\n    }\n\n'
     '    oserr = __CheckTransfer(',
     '    oserr = __CheckTransfer('),
    ('request.c', 'NVME_REQUEST_SOURCE', 'the first command in flight does not wake the worker',
     '        usched_cnd_notify_all(&controller->WorkerCondition);\n    }\n\n    // The command is in the queue now.',
     '    }\n\n    // The command is in the queue now.'),
    ('controller.c', 'NVME_CONTROLLER_SOURCE', 'an unresponsive controller keeps bus mastering on',
     '    status = DeviceSetStage(controller->Device->Base.Id, DeviceStop);\n    if (status != OS_EOK) {\n'
     '        ERROR("NVMe %u: DeviceStop failed: %u", controller->Device->Base.Id, status);\n    }\n'
     '    NvmeRequestFailKept(controller);',
     '    status = OS_EOK;\n    if (status != OS_EOK) {\n'
     '        ERROR("NVMe %u: DeviceStop failed: %u", controller->Device->Base.Id, status);\n    }\n'
     '    NvmeRequestFailKept(controller);'),
    ('worker.c', 'NVME_WORKER_SOURCE', 'a reset goes on when the controller does not stop',
     '        NvmeControllerStopUnresponsive(controller);\n        return status;\n    }\n    controller->Setup = NvmeSetupInterrupts;',
     '    }\n    controller->Setup = NvmeSetupInterrupts;'),
    ('controller.c', 'NVME_CONTROLLER_SOURCE', 'an unresponsive controller keeps its disks registered',
     '    NvmeRequestFailKept(controller);\n    NvmeNamespaceUnregisterAll(controller, SYS_STORAGE_UNREGISTER_REASON_DISK_GONE);\n}',
     '    NvmeRequestFailKept(controller);\n}'),
    ('worker.c', 'NVME_WORKER_SOURCE', 'the request is not sent again after an event',
     '    oserr = NvmeAdminRequestEvent(controller);\n    if (oserr != OS_EOK) {\n        ERROR("NVMe %u: sending the Asynchronous',
     '    oserr = OS_EOK;\n    if (oserr != OS_EOK) {\n        ERROR("NVMe %u: sending the Asynchronous'),
    ('admin.c', 'NVME_ADMIN_SOURCE', 'a request that ended with an error is handled as an event',
     'NVME_STATUS_TYPE(status), NVME_STATUS_CODE(status));\n        return;\n    }',
     'NVME_STATUS_TYPE(status), NVME_STATUS_CODE(status));\n    }'),
    ('worker.c', 'NVME_WORKER_SOURCE', 'the reset sends no new request',
     '    { "namespaces", NvmeNamespaceScan },\n    { "asynchronous events", NvmeAdminStartEvents }\n};\n\n// What a scan',
     '    { "namespaces", NvmeNamespaceScan }\n};\n\n// What a scan'),
    ('worker.c', 'NVME_WORKER_SOURCE', 'the log page of an event is not read',
     '    oserr = NvmeAdminReadLog(controller, logId, namespaceId, __LogLength(logId));',
     '    oserr = OS_EOK;\n    (void)namespaceId;'),
    ('admin.c', 'NVME_ADMIN_SOURCE', 'the log page is read with RAE set',
     '    command.Cdw10 = NVME_LOG_PAGE_CDW10(logId, bytes);',
     '    command.Cdw10 = NVME_LOG_PAGE_CDW10(logId, bytes) | NVME_LOG_PAGE_RAE;'),
    ('worker.c', 'NVME_WORKER_SOURCE', 'the health log is read for one namespace',
     '    uint32_t namespaceId = logId == NVME_LOG_HEALTH_INFORMATION ? 0xFFFFFFFFU : 0;',
     '    uint32_t namespaceId = 0;'),
    ('worker.c', 'NVME_WORKER_SOURCE', 'a list overflow is read as a list',
     '    if (changed[0] == NVME_CHANGED_NAMESPACE_OVERFLOW) {', '    if (false) {'),
    ('worker.c', 'NVME_WORKER_SOURCE', 'a namespace notice does not scan',
     '        oserr = __HandleNamespaceChange(controller);', '        oserr = OS_EOK;'),
    ('worker.c', 'NVME_WORKER_SOURCE', 'a second event that comes during the handling of the first is lost',
     '    oserr = NvmeAdminRequestEvent(controller);\n    if (oserr != OS_EOK) {\n        ERROR("NVMe %u: sending the Asynchronous',
     '    oserr = NvmeAdminRequestEvent(controller);\n    controller->AsyncEvent.State = NvmeAsyncEventIdle;\n'
     '    if (oserr != OS_EOK) {\n        ERROR("NVMe %u: sending the Asynchronous'),
    ('request.c', 'NVME_REQUEST_SOURCE', 'a removed namespace is not freed after its last request',
     '    NvmeNamespaceRelease(controller, ns);\n}', '    (void)ns;\n}'),
    ('namespace.c', 'NVME_NAMESPACE_SOURCE', 'a namespace a read uses is freed when it goes',
     '        if (NvmeRequestUsesNamespace(controller, ns)) {\n            ns->Registration = NvmeNamespaceRemoved;',
     '        if (false) {\n            ns->Registration = NvmeNamespaceRemoved;'),
    ('admin.c', 'NVME_ADMIN_SOURCE', 'a completion with the request CID is handled while no request is sent',
     '    if (controller->AsyncEvent.State != NvmeAsyncEventQueued) {\n', '    if (false) {\n'),
    ('admin.c', 'NVME_ADMIN_SOURCE', 'a request that ended with status type 1 and code 0 is handled as an event',
     '    if (NVME_STATUS_CODE(status) != 0 || NVME_STATUS_TYPE(status) != 0) {\n'
     '        controller->AsyncEvent.State = NvmeAsyncEventStopped;',
     '    if (NVME_STATUS_CODE(status) != 0) {\n        controller->AsyncEvent.State = NvmeAsyncEventStopped;'),
    ('admin.c', 'NVME_ADMIN_SOURCE', 'a reported event does not wake the idle worker',
     '    controller->AsyncEvent.State = NvmeAsyncEventReported;\n'
     '    usched_cnd_notify_all(&controller->WorkerCondition);',
     '    controller->AsyncEvent.State = NvmeAsyncEventReported;'),
    ('worker.c', 'NVME_WORKER_SOURCE', 'a notice that names another log page scans the namespaces',
     ' &&\n               logId == NVME_LOG_CHANGED_NAMESPACES) {', ') {'),
    ('worker.c', 'NVME_WORKER_SOURCE', 'a lost log page does not reset the controller',
     'timed out", controller->Device->Base.Id, logId);\n        return __ScanNeedsReset;',
     'timed out", controller->Device->Base.Id, logId);\n        return __ScanDone;'),
    ('worker.c', 'NVME_WORKER_SOURCE', 'the request is sent again after the removal',
     '    if (controller->State != NvmeControllerReady) {\n        return __ScanDone;\n    }\n\n'
     '    oserr = NvmeAdminRequestEvent(controller);',
     '    oserr = NvmeAdminRequestEvent(controller);'),
)

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--mutation-check', action='store_true')
args = parser.parse_args()
nvme_runner.run('vali-nvme-recovery-', 'testing/nvme_recovery_test.c', MUTATIONS, args.mutation_check,
                extra_sources=('librt/libds/list.c',), protocols=True, includes=('testing/sd_storage_include',))
