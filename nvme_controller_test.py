"""Check the NVMe controller bring-up and teardown against a register and admin queue model, with ASan/UBSan:
enable and disable, Identify, the I/O queue pair, the namespace scan and the registration of the disks."""
import argparse

import nvme_runner

# Each mutation puts a plausible mistake into one source and must make the
# test fail: (file, define that names the source, reason, text, replacement).
MUTATIONS = (
    ('controller.c', 'NVME_CONTROLLER_SOURCE', 'MPSMIN above 4 KiB accepted',
     '    if (NVME_CAP_MPSMIN(capabilities) != 0) {', '    if (false) {'),
    ('controller.c', 'NVME_CONTROLLER_SOURCE', 'a controller without the NVM command set accepted',
     '    if (!(NVME_CAP_CSS(capabilities) & NVME_CAP_CSS_NVM)) {', '    if (false) {'),
    ('controller.c', 'NVME_CONTROLLER_SOURCE', 'CAP.TO read in the wrong unit',
     '    controller->ReadyTimeoutUs = (uint64_t)timeoutUnits * NVME_TIMEOUT_UNIT_US;',
     '    controller->ReadyTimeoutUs = (uint64_t)timeoutUnits * 50000U;'),
    ('controller.c', 'NVME_CONTROLLER_SOURCE', 'CSTS.CFS ignored during the enable',
     '        __FatalChecked, &status);\n    if (oserr == OS_EDEVFAULT) {',
     '        __FatalIgnored, &status);\n    if (oserr == OS_EDEVFAULT) {'),
    ('controller.c', 'NVME_CONTROLLER_SOURCE', 'the disable does not wait for CSTS.RDY = 0',
     '    oserr = __WaitForStatus(controller, NVME_CSTS_RDY, 0, controller->ReadyTimeoutUs, __FatalIgnored, &status);',
     '    oserr = OS_EOK;'),
    ('controller.c', 'NVME_CONTROLLER_SOURCE', 'a controller left enabled by firmware is not disabled',
     '    if (configuration & NVME_CC_EN) {\n        oserr = __WriteRegister32(',
     '    if (false) {\n        oserr = __WriteRegister32('),
    ('controller.c', 'NVME_CONTROLLER_SOURCE', 'memory released although CSTS.RDY never cleared',
     '        status = __StopController(controller);\n        if (status != OS_EOK) {\n            return status;\n        }',
     '        status = __StopController(controller);\n        controller->Setup = NvmeSetupInterrupts;'),
    ('controller.c', 'NVME_CONTROLLER_SOURCE', 'the shutdown ignores RTD3E',
     '        timeoutUs = controller->Identity.ShutdownLatencyUs;', '        (void)timeoutUs;'),
    ('controller.c', 'NVME_CONTROLLER_SOURCE', 'no normal shutdown before the disable',
     '    status = NvmeControllerShutdown(controller);\n    if (status != OS_EOK) {\n        TRACE(',
     '    status = OS_EOK;\n    if (status != OS_EOK) {\n        TRACE('),
    ('controller.c', 'NVME_CONTROLLER_SOURCE', 'AQA counts from one',
     '#define NVME_AQA', '#define NVME_AQA_UNUSED'),
    ('admin.c', 'NVME_ADMIN_SOURCE', 'SQES and CQES not checked',
     '    if (!__EntrySizeAllowed(identity->SubmissionEntrySizes, NVME_SUBMISSION_ENTRY_SHIFT) ||',
     '    if (false &&'),
    ('admin.c', 'NVME_ADMIN_SOURCE', 'a failed admin command taken as success',
     '    status = completion->Status;\n    if (NVME_STATUS_CODE(status) != 0 || NVME_STATUS_TYPE(status) != 0) {',
     '    status = completion->Status;\n    if (false) {'),
    ('admin.c', 'NVME_ADMIN_SOURCE', 'the completion doorbell is not written',
     '    oserr = DeviceIoWrite(&controller->Registers, controller->AdminQueue.CompletionDoorbell,\n'
     '        controller->AdminQueue.CompletionHead, sizeof(uint32_t));',
     '    oserr = OS_EOK;'),
    ('worker.c', 'NVME_WORKER_SOURCE', 'DeviceStart after the enable',
     '    { "DeviceStart", NvmeControllerStart },\n    { "interrupts", NvmeInterruptSetup },\n'
     '    { "enable", NvmeControllerEnable },',
     '    { "interrupts", NvmeInterruptSetup },\n    { "enable", NvmeControllerEnable },\n'
     '    { "DeviceStart", NvmeControllerStart },'),
    ('worker.c', 'NVME_WORKER_SOURCE', 'a failed bring-up is not torn down',
     '        cleanup = NvmeControllerDestroy(controller);', '        cleanup = OS_EOK;'),
    ('worker.c', 'NVME_WORKER_SOURCE', 'the bring-up goes on after a removal',
     '        if (controller->State == NvmeControllerRemoving) {\n            return OS_ECANCELLED;\n        }\n'
     '        ERROR(',
     '        ERROR('),
    ('controller.c', 'NVME_CONTROLLER_SOURCE', 'a status wait counts its sleeps instead of reading the clock',
     '        now = DDKGetTimeUs(OSTimeSource_MONOTONIC);\n    }',
     '        now += NVME_POLL_INTERVAL_US;\n    }'),
    ('worker.c', 'NVME_WORKER_SOURCE', 'a failed UTC clock read for the admin wait is ignored',
     '    if (usched_deadline_after_us(timeoutUs, &deadline) != 0) {',
     '    if (usched_deadline_after_us(timeoutUs, &deadline) != 0 && false) {'),
    ('controller.c', 'NVME_CONTROLLER_SOURCE', 'queue memory freed with bus mastering on',
     '    if (controller->Setup >= NvmeSetupStarted) {\n        status = DeviceSetStage(controller->Device->Base.Id, DeviceStop);',
     '    if (controller->Setup >= NvmeSetupStarted) {\n        controller->Setup = NvmeSetupMemory;\n    }\n'
     '    if (false) {\n        status = DeviceSetStage(controller->Device->Base.Id, DeviceStop);'),
    ('controller.c', 'NVME_CONTROLLER_SOURCE', 'a shutdown is asked of a controller with a fatal error',
     '    if (!(status & NVME_CSTS_RDY) || (status & NVME_CSTS_CFS)) {', '    if (!(status & NVME_CSTS_RDY)) {'),
    ('controller.c', 'NVME_CONTROLLER_SOURCE', 'an unresponsive controller is trusted again',
     '    if (controller->State == NvmeControllerUnresponsive) {\n        return OS_ETIMEOUT;\n    }', ''),
    ('admin.c', 'NVME_ADMIN_SOURCE', 'the status type of an admin completion ignored',
     '    status = completion->Status;\n    if (NVME_STATUS_CODE(status) != 0 || NVME_STATUS_TYPE(status) != 0) {',
     '    status = completion->Status;\n    if (NVME_STATUS_CODE(status) != 0) {'),
    ('admin.c', 'NVME_ADMIN_SOURCE', 'a completion with another command ID completes the command',
     ' && completion.CommandId == waiting->CommandId) {', ') {'),
    ('worker.c', 'NVME_WORKER_SOURCE', 'a removal during the last step registers the disks and leaves the controller ready',
     '    // A removal during the last step must not leave disks behind.\n'
     '    if (controller->State == NvmeControllerRemoving) {\n        return OS_ECANCELLED;\n    }\n', ''),
    ('interrupt.c', 'NVME_INTERRUPT_SOURCE', 'INTx allowed',
     '        INTERRUPT_STRATEGY_MSIX | INTERRUPT_STRATEGY_MSI,', '        INTERRUPT_STRATEGY_ANY,'),
    ('interrupt.c', 'NVME_INTERRUPT_SOURCE', 'only the first vector gets a handler',
     '    for (vector = 0; vector < controller->VectorCount; vector++) {',
     '    for (vector = 0; vector < 1; vector++) {'),
    ('interrupt.c', 'NVME_INTERRUPT_SOURCE', 'the MSI message stays masked',
     '    if (controller->InterruptResource.Mode != INTERRUPT_STRATEGY_MSI) {\n        return;\n    }',
     '    if (true) {\n        return;\n    }'),
    ('admin.c', 'NVME_ADMIN_SOURCE', 'more than one I/O queue pair asked for',
     '    command.Cdw11 = NVME_QUEUE_COUNTS(1, 1);', '    command.Cdw11 = NVME_QUEUE_COUNTS(2, 2);'),
    ('admin.c', 'NVME_ADMIN_SOURCE', 'the I/O completion queue without interrupts',
     '    command.Cdw11 = NVME_QUEUE_CONTIGUOUS | NVME_COMPLETION_QUEUE_INTERRUPTS |',
     '    command.Cdw11 = NVME_QUEUE_CONTIGUOUS |'),
    ('admin.c', 'NVME_ADMIN_SOURCE', 'the I/O submission queue posts to the admin completion queue',
     '    command.Cdw11 = NVME_QUEUE_CONTIGUOUS | NVME_SUBMISSION_QUEUE_COMPLETION(NVME_IO_QUEUE_ID);',
     '    command.Cdw11 = NVME_QUEUE_CONTIGUOUS | NVME_SUBMISSION_QUEUE_COMPLETION(0);'),
    ('admin.c', 'NVME_ADMIN_SOURCE', 'the I/O queues are not marked as created',
     '    controller->Setup = NvmeSetupIoQueues;\n', ''),
    ('admin.c', 'NVME_ADMIN_SOURCE', 'the piece limits are not set from MDTS',
     '    NvmeRequestSetLimits(controller);\n', ''),
    ('controller.c', 'NVME_CONTROLLER_SOURCE', 'the I/O queue depth is not capped at 64',
     '    if (ioDepth > NVME_IO_QUEUE_DEPTH_MAXIMUM) {', '    if (false) {'),
    ('controller.c', 'NVME_CONTROLLER_SOURCE', 'a command slot for every queue entry',
     '    controller->SlotCount = (uint16_t)(ioDepth - 1U);', '    controller->SlotCount = (uint16_t)ioDepth;'),
    ('controller.c', 'NVME_CONTROLLER_SOURCE', 'the requests in flight are never ended',
     '    status = NvmeRequestEndAll(controller, OS_ECANCELLED);\n    if (status != OS_EOK) {\n        return status;\n    }\n',
     ''),
    ('controller.c', 'NVME_CONTROLLER_SOURCE', 'the requests in flight end before the controller stopped',
     '    status = NvmeControllerShutdown(controller);\n    if (status != OS_EOK) {\n        TRACE(',
     '    (void)NvmeRequestEndAll(controller, OS_ECANCELLED);\n'
     '    status = NvmeControllerShutdown(controller);\n    if (status != OS_EOK) {\n        TRACE('),
    ('controller.c', 'NVME_CONTROLLER_SOURCE', 'the clients of an unresponsive controller are never answered',
     '    NvmeRequestFailKept(controller);\n    NvmeNamespaceUnregisterAll(controller, SYS_STORAGE_UNREGISTER_REASON_DISK_GONE);',
     '    NvmeNamespaceUnregisterAll(controller, SYS_STORAGE_UNREGISTER_REASON_DISK_GONE);'),
    ('controller.c', 'NVME_CONTROLLER_SOURCE', 'the disks stay registered after the teardown',
     '    NvmeNamespaceFreeAll(controller);\n    return OS_EOK;', '    return OS_EOK;'),
    ('controller.c', 'NVME_CONTROLLER_SOURCE', 'an unresponsive controller unregisters its disks as reachable',
     '    NvmeRequestFailKept(controller);\n    NvmeNamespaceUnregisterAll(controller, SYS_STORAGE_UNREGISTER_REASON_DISK_GONE);',
     '    NvmeRequestFailKept(controller);\n    NvmeNamespaceUnregisterAll(controller, SYS_STORAGE_UNREGISTER_REASON_DRIVER_STOPPING);'),
    ('worker.c', 'NVME_WORKER_SOURCE', 'the idle worker wakes on a timer',
     '    if (NvmeRequestCommandsInFlight(controller) == 0) {\n'
     '        if (controller->AsyncEvent.State != NvmeAsyncEventReported) {\n'
     '            usched_cnd_wait(&controller->WorkerCondition, controller->Lock);\n        }\n'
     '        return;\n    }\n', ''),
    ('controller.c', 'NVME_CONTROLLER_SOURCE', 'an unresponsive controller at the teardown keeps bus mastering on',
     '    status = DeviceSetStage(controller->Device->Base.Id, DeviceStop);\n    if (status != OS_EOK) {\n'
     '        ERROR("NVMe %u: DeviceStop failed: %u", controller->Device->Base.Id, status);\n    }\n'
     '    NvmeRequestFailKept(controller);',
     '    status = OS_EOK;\n    if (status != OS_EOK) {\n'
     '        ERROR("NVMe %u: DeviceStop failed: %u", controller->Device->Base.Id, status);\n    }\n'
     '    NvmeRequestFailKept(controller);'),
    ('admin.c', 'NVME_ADMIN_SOURCE', 'the admin command counter gives out the ID of the event request',
     '    if (controller->NextCommandId == NVME_ASYNC_EVENT_COMMAND_ID) {\n        controller->NextCommandId = 0;\n    }\n',
     ''),
    ('admin.c', 'NVME_ADMIN_SOURCE', 'the Namespace Attribute Notices are not turned on',
     '    command.Cdw11 = controller->Identity.AsyncEventsSupported & NVME_ASYNC_EVENT_NAMESPACE_NOTICES;',
     '    command.Cdw11 = 0;'),
    ('admin.c', 'NVME_ADMIN_SOURCE', 'notices are turned on that OAES does not list',
     '    command.Cdw11 = controller->Identity.AsyncEventsSupported & NVME_ASYNC_EVENT_NAMESPACE_NOTICES;',
     '    command.Cdw11 = NVME_ASYNC_EVENT_NAMESPACE_NOTICES;'),
    ('admin.c', 'NVME_ADMIN_SOURCE', 'a refused event configuration fails the bring-up',
     '    if (oserr == OS_EDEVFAULT) {\n        WARNING("NVMe %u: the controller refused',
     '    if (false) {\n        WARNING("NVMe %u: the controller refused'),
    ('worker.c', 'NVME_WORKER_SOURCE', 'the bring-up sends no event request',
     '    { "namespaces", NvmeNamespaceScan },\n    { "asynchronous events", NvmeAdminStartEvents }\n};\n\n// The reset',
     '    { "namespaces", NvmeNamespaceScan }\n};\n\n// The reset'),
    ('interrupt.c', 'NVME_INTERRUPT_SOURCE', 'the I/O queue always on vector 0',
     '        controller->IoVector = 1;', '        controller->IoVector = 0;'),
    ('interrupt.c', 'NVME_INTERRUPT_SOURCE', 'the I/O queue on vector 1 with MSI',
     '    if (controller->InterruptResource.Mode == INTERRUPT_STRATEGY_MSIX && controller->VectorCount >= 2) {',
     '    if (controller->VectorCount >= 2) {'),
)


def prepare(name, source, before):
    """AQA is computed by the macro in registers.h. Its mutant replaces the
    macro with one that does not subtract one."""
    if name == 'controller.c' and before.startswith('#define NVME_AQA'):
        return ('#include "registers.h"\n#undef NVME_AQA\n'
                '#define NVME_AQA(s, c) (((uint32_t)(c) << 16) | (uint32_t)(s))\n' + source)
    return None


parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--mutation-check', action='store_true')
args = parser.parse_args()
nvme_runner.run('vali-nvme-controller-', 'testing/nvme_controller_test.c', MUTATIONS, args.mutation_check,
                extra_sources=('librt/libds/list.c',), protocols=True, prepare=prepare)
