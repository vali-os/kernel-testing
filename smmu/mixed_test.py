#!/usr/bin/env python3
"""Exercise the SMMUv3, MMU-500 and VT-d backends through the real DMA/SHM bound fixture."""
import argparse
import os
from pathlib import Path
import re
import signal
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import arm64_modules
import x86_modules
from dma_bound_test import ROOT, build_host_fixture

WORKER = 'kernel/memory/dma/faults.c'
BOOT_UNITS = 'kernel/memory/dma/iommu/boot-units.c'


def compile_source(flags, original, target, replacement=None):
    """Keep private includes relative to the original source during mutation."""
    compile_flags = [flag for flag in flags if not flag.startswith('-Wl,')]
    compile_flags += arm64_modules.include_flags()
    compile_flags += x86_modules.include_flags('cpu', 'memory', 'iommu', 'vtd')
    # Vali prints uint64_t with %llx. The host typedef is unsigned long.
    # Both are 64 bits here. Keep format checks on generic DMA/SHM code.
    if original.startswith((arm64_modules.module_dir('smmu') + '/', 'kernel/arch/x86/iommu/')):
        compile_flags += ['-Wno-format']
    # The fault worker cases count the worker's own warnings.
    if original == WORKER:
        compile_flags += ['-DDMA_WARNING_LOG_TEST']
    source = ROOT / original
    if replacement is not None:
        # The copy lives outside the tree. -iquote makes its quoted includes,
        # such as "../utils.h", search the directory of the original first.
        # With -I the AArch64 include directories come first, and
        # kernel/arch/aarch64/timer/utils.h would stand in for
        # kernel/memory/utils.h.
        compile_flags += ['-iquote', str(source.parent)]
        source = replacement
    subprocess.run(compile_flags + ['-c', str(source), '-o', str(target)], check=True)


def run_mutations(output, flags, sources, objects, environment):
    """Only a failed assertion counts. Sanitizer faults and timeouts fail the run."""
    mutations = [
        ('block all reset peers', 'kernel/memory/dma/recovery.c',
         'assert(*count < DMA_MANAGER_MAX_ATTACHMENTS);\n        DMARecoveryBlockLocked(manager, group);',
         'assert(*count < DMA_MANAGER_MAX_ATTACHMENTS);'),
        ('preserve source until removal completes', 'kernel/memory/dma_shm/cleanup.c',
         'status = DMAAddressMappingRelease(&mapping->AddressMapping);\n    if (status != OS_EOK) {',
         'status = DMAAddressMappingRelease(&mapping->AddressMapping);\n    if (false) {'),
        ('keep connection space referenced', 'kernel/memory/dma/connection.c',
         'status = DMAAddressSpaceAcquire(space);', 'status = OS_EOK;'),
        ('keep manager-loss admission closed', 'kernel/memory/dma/binding_context.c',
         'if (group->Access.ManagerState == DMARecoveryManagerClosed) {', 'if (false) {'),
        ('v3 wait for final sync', arm64_modules.source('smmu-v3', 'queue.c'),
         'unit->CommandsCompleted >= batch->EndPosition', 'unit->CommandsCompleted + 1 >= batch->EndPosition'),
        ('mmu500 wait for hardware idle', arm64_modules.source('smmu-mmu500', 'context.c'),
         'if ((active & SMMU500_SYNC_ACTIVE) == 0) {', 'if ((active & 0U) == 0) {'),
        ('v3 reject duplicate SID', arm64_modules.source('smmu-v3', 'stream.c'),
         'if (__IsHardwareIDReserved(unit, sid)) {', 'if (false) {'),
        ('mmu500 reject duplicate SID', arm64_modules.source('smmu-mmu500', 'stream.c'),
         'if ((record->State == SMMU500SlotAllocated || record->State == SMMU500SlotFirmwareManaged) &&\n'
         '                record->SID == sid) {', 'if (false) {'),
    ]
    # FC.4: a device fault record from either Poll goes through
    # DMAManagerReportFault. __TestMixedDeviceFault must reject each change.
    report = 'kernel/memory/dma/domain_faults.c'
    mutations += [
        ('device fault keeps the unit healthy', report,
         '    queued = __QueueFaultEventsLocked(manager, domain);\n',
         '    queued = __QueueFaultEventsLocked(manager, domain);\n    DMAIOMMUUnitFail(unit, OS_EDEVFAULT);\n'),
        ('device fault queues an event', report,
         '        if (attachment->Domain != domain) {', '        if (attachment->Domain != domain || true) {'),
        ('device fault event only for the faulting domain', report,
         '        if (attachment->Domain != domain) {', '        if (attachment->Domain == NULL) {'),
        ('device fault blocks no group', report,
         '            DMA_ATTACHMENT_DEVICE_FAULT\n        );\n',
         '            DMA_ATTACHMENT_DEVICE_FAULT\n        );\n'
         '        DMARecoveryBlockLocked(manager, attachment->RecoveryGroup);\n'),
        ('device fault event uses stop round 0 for a live group', report,
         '            __FaultStopRoundLocked(attachment),', '            __FaultStopRoundLocked(attachment) + 1,'),
        ('unknown stream reaches no domain', 'kernel/memory/dma/domain.c',
         '        if (__HoldsHardwareID(domain, hardwareID)) {',
         '        if (__HoldsHardwareID(domain, hardwareID) || true) {'),
        ('lost reports touch no domain', report,
         '    if (fault->Kind == DMAIOMMUFaultReportsLost) {', '    if (false) {'),
    ]
    # Both backends share one leaf format, so its mutations are checked once.
    shared = arm64_modules.source('smmu-stage2', 'stage2-format.c')
    mutations += [
        ('read-only permission', shared,
         'if (direction != DMAToDevice) {', 'if (true) {'),
        ('write-only permission', shared,
         'if (direction != DMAFromDevice) {', 'if (true) {'),
        ('bidirectional read', shared,
         'if (direction != DMAFromDevice) {', 'if (direction == DMAToDevice) {'),
        ('bidirectional write', shared,
         'if (direction != DMAToDevice) {', 'if (direction == DMAFromDevice) {'),
    ]
    # Both backends run the shared mapping steps, so the two removal mutations
    # live there now. Each name keeps the backend it was first written for.
    mapping = 'kernel/memory/dma/iommu/backend/mapping.c'
    mutations += [
        ('v3 complete removal invalidation', mapping,
         '    status = ops->Invalidate(space, invalidation, start, &deadline);\n'
         '    if (status != OS_EOK) {\n'
         '        return __StepStopped("DMAIOMMUTableMappingRemove", "invalidating", table, mapping, status);\n'
         '    }\n\n'
         '    mapping->Phase = DMAIOMMUTableMappingRemoved;',
         '    (void)start;\n    mapping->Phase = DMAIOMMUTableMappingRemoved;'),
        ('mmu500 complete removal invalidation', mapping,
         'mapping->Phase = DMAIOMMUTableMappingInvalidate;',
         'mapping->Phase = DMAIOMMUTableMappingRemoved; return OS_EOK;'),
    ]
    # The VT-d backend as the third unit. Its own suite (testing/vtd) checks
    # it in depth. These check that the shared layer sees its answers.
    mutations += [
        ('vtd wait for the last wait entry', 'kernel/arch/x86/iommu/vtd/queue.c',
         'unit->QueueCompleted >= batch->EndPosition', 'unit->QueueCompleted + 2U >= batch->EndPosition'),
        ('vtd reject duplicate requester', 'kernel/arch/x86/iommu/vtd/context.c',
         'if (__IsReserved(unit, (uint16_t)requesterID)) {', 'if (false) {'),
        ('vtd refused read without mapping reported as permission', 'kernel/arch/x86/iommu/vtd/fault.c',
         '? DMAIOMMUFaultNoMapping : DMAIOMMUFaultPermission;', '? DMAIOMMUFaultPermission : DMAIOMMUFaultNoMapping;'),
        ('vtd unknown requester reported with a mapping kind', 'kernel/arch/x86/iommu/vtd/fault.c',
         '        case VTD_FAULT_CONTEXT_NOT_PRESENT:\n', ''),
        ('vtd poll ignores queue errors', 'kernel/arch/x86/iommu/vtd/fault.c',
         '    status = VTDQueueCheck(unit);\n', '    status = OS_EOK;\n'),
    ]
    for cache in ('Contexts', 'Translations'):
        mutations.append(('vtd fault acknowledgement preserves ' + cache, 'testing/vtd/register_model.c',
                          '    g_vtdModel.Faults.Freed++;',
                          f'    g_vtdModel.Faults.Freed++; memset(g_vtdModel.Caches.{cache}, 0, sizeof(g_vtdModel.Caches.{cache}));'))
    for backend in ('v3', 'mmu500'):
        model = 'g_smmuv3Model' if backend == 'v3' else 'g_smmu500Model'
        acknowledgement = 'case 0x100AC:' if backend == 'v3' else 'g_smmu500Model.BankRace = 0;'
        for cache in ('Routes', 'Translations'):
            mutations.append((backend + ' fault acknowledgement preserves ' + cache,
                              f'testing/smmu/{backend}/register_model.c', acknowledgement,
                              acknowledgement + f' memset({model}.{cache}, 0, sizeof({model}.{cache}));'))
    # Slice 4B.4: the fault worker. The worker cases must reject each change.
    mutations += [
        ('worker passes NoRoute records on', WORKER,
         'if (faults[i].Kind == DMAIOMMUFaultNoRoute) {', 'if (false) {'),
        ('worker counts NoRoute records in the dropped counter', WORKER,
         'if (!__DMACountFaultPowerOfTwo(&record->NoRouteCount)) {',
         'if (!__DMACountFaultPowerOfTwo(&record->DroppedCount)) {'),
        ('worker counts dropped records in the NoRoute counter', WORKER,
         'if (!__DMACountFaultPowerOfTwo(&record->DroppedCount)) {',
         'if (!__DMACountFaultPowerOfTwo(&record->NoRouteCount)) {'),
        ('worker shares the NoRoute counter between units', WORKER,
         '    __IOMMUFaultUnit_t* record = &g_faultUnits[index];\n\n    if (!__DMACountFaultPowerOfTwo(&record->NoRouteCount)) {',
         '    __IOMMUFaultUnit_t* record = &g_faultUnits[0];\n\n    if (!__DMACountFaultPowerOfTwo(&record->NoRouteCount)) {'),
        ('worker logs every record', WORKER,
         'if (!__DMACountFaultPowerOfTwo(&record->NoRouteCount)) {',
         'if ((__DMACountFaultPowerOfTwo(&record->NoRouteCount), false)) {'),
        ('worker logs only the first record', WORKER,
         'if (!__DMACountFaultPowerOfTwo(&record->NoRouteCount)) {',
         'if ((__DMACountFaultPowerOfTwo(&record->NoRouteCount), record->NoRouteCount != 1)) {'),
        ('worker does not poll again after a full buffer', WORKER,
         '} while (count == DMA_IOMMU_FAULT_BATCH);', '} while (false);'),
        ('worker stops after two full buffers', WORKER,
         '} while (count == DMA_IOMMU_FAULT_BATCH);',
         '} while (count == DMA_IOMMU_FAULT_BATCH && ({ static unsigned int calls; ++calls % 3 != 0; }));'),
        ('worker drops records while a manager exists', WORKER,
         '} else if (manager == NULL) {', '} else if (true) {'),
        ('worker reports records without a manager', WORKER,
         '} else if (manager == NULL) {', '} else if (false) {'),
        ('worker hides a refused report', WORKER,
         'if (status != OS_EOK && status != OS_ENOENT) {\n        ERROR("__ReportRecord',
         'if (false) {\n        ERROR("__ReportRecord'),
        ('worker logs reports without a domain', WORKER,
         'if (status != OS_EOK && status != OS_ENOENT) {\n        ERROR("__ReportRecord',
         'if (status != OS_EOK) {\n        ERROR("__ReportRecord'),
        ('worker polls a failed unit again', WORKER,
         '    g_faultUnits[index].State = __IOMMU_FAULT_UNIT_FAILED;\n', ''),
        ('worker polls every index in every round', WORKER,
         'if (g_faultUnits[i].State != __IOMMU_FAULT_UNIT_POLLING) {', 'if (false) {'),
        ('worker skips the block call', WORKER,
         'status = DMARecoveryBlockFailedUnits(manager);', 'status = OS_EOK;'),
        ('worker does not log the failure', WORKER,
         'ERROR("__HandleUnitFailure: IOMMU unit %u (%p) has failed and is no longer polled", index, (void*)unit);',
         '(void)unit;'),
        ('worker drops the records of a failing call', WORKER,
         '        __HandleRecords(index, unit, manager, faults, count);\n'
         '        if (status == OS_ECANCELLED) {\n'
         '            __HandleUnitFailure(index, unit, manager);\n'
         '            return;\n'
         '        }\n',
         '        if (status == OS_ECANCELLED) {\n'
         '            __HandleUnitFailure(index, unit, manager);\n'
         '            return;\n'
         '        }\n'
         '        __HandleRecords(index, unit, manager, faults, count);\n'),
        ('worker treats a missing unit as unexpected', WORKER,
         'if (status == OS_ENOENT) {\n            return;\n        }', 'if (false) {\n            return;\n        }'),
        ('worker logs a missing unit', WORKER,
         'if (status == OS_ENOENT) {\n            return;\n        }',
         'if (status == OS_ENOENT) {\n            ERROR("__PollUnit: unit %u is missing", index);\n'
         '            return;\n        }'),
        ('worker treats a failed unit as unexpected', WORKER,
         'if ((status != OS_EOK && status != OS_ECANCELLED) || count > DMA_IOMMU_FAULT_BATCH) {',
         'if (status != OS_EOK || count > DMA_IOMMU_FAULT_BATCH) {'),
        ('worker accepts an unexpected status', WORKER,
         'if ((status != OS_EOK && status != OS_ECANCELLED) || count > DMA_IOMMU_FAULT_BATCH) {',
         'if (count > DMA_IOMMU_FAULT_BATCH) {'),
        ('worker keeps polling after an unexpected status', WORKER,
         '    g_faultUnits[index].State = __IOMMU_FAULT_UNIT_STOPPED;\n', ''),
        ('worker keeps the manager reference', WORKER,
         '    DMAManagerRelease(&manager);\n}', '}'),
        ('worker never takes a manager reference', WORKER,
         'manager = DMAManagerReferenceCurrent();', 'manager = NULL;'),
        # The sleep between two rounds is in the loop of the iommu thread
        # in boot-units.c.
        ('worker sleeps for the wrong period', BOOT_UNITS,
         '        } else {\n'
         '            // SchedulerSleep takes a deadline on the monotonic clock, which a\n'
         '            // change of the wall clock does not move.\n'
         '            SystemTimerGetMonotonicTime(&deadline);\n'
         '            OSTimestampAddNsec(&deadline, &deadline, DMA_IOMMU_FAULT_POLL_PERIOD_NS);\n',
         '        } else {\n'
         '            // SchedulerSleep takes a deadline on the monotonic clock, which a\n'
         '            // change of the wall clock does not move.\n'
         '            SystemTimerGetMonotonicTime(&deadline);\n'
         '            OSTimestampAddNsec(&deadline, &deadline, 10 * DMA_IOMMU_FAULT_POLL_PERIOD_NS);\n'),
        ('worker skips the round after an early wake', BOOT_UNITS,
         '            OSTimestampAddNsec(&deadline, &deadline, DMA_IOMMU_FAULT_POLL_PERIOD_NS);\n\n'
         '            status = SchedulerSleep(&deadline);\n',
         '            OSTimestampAddNsec(&deadline, &deadline, DMA_IOMMU_FAULT_POLL_PERIOD_NS);\n\n'
         '            status = SchedulerSleep(&deadline);\n'
         '            if (status == OS_EINTERRUPTED) {\n                continue;\n            }\n'),
        ('worker logs an early wake', BOOT_UNITS,
         '            status = SchedulerSleep(&deadline);\n'
         '            if (status != OS_EOK && status != OS_EINTERRUPTED) {\n'
         '                ERROR("__RunWorker: sleeping between two rounds failed: %u", status);',
         '            status = SchedulerSleep(&deadline);\n'
         '            if (status != OS_EOK) {\n'
         '                ERROR("__RunWorker: sleeping between two rounds failed: %u", status);'),
        ('worker hides a failed sleep', BOOT_UNITS,
         '            status = SchedulerSleep(&deadline);\n'
         '            if (status != OS_EOK && status != OS_EINTERRUPTED) {\n'
         '                ERROR("__RunWorker: sleeping between two rounds failed: %u", status);',
         '            status = SchedulerSleep(&deadline);\n'
         '            if (false) {\n'
         '                ERROR("__RunWorker: sleeping between two rounds failed: %u", status);'),
    ]
    for name, path, before, after in mutations:
        original = (ROOT / path).read_text()
        assert original.count(before) == 1, (name, original.count(before))
        source = output / 'mutant.c'
        source.write_text(original.replace(before, after))
        target = output / 'mutant.o'
        compile_source(flags, path, target, source)
        compiled = objects.copy()
        compiled[sources.index(path)] = str(target)
        binary = output / 'mutant'
        subprocess.run(flags + compiled + ['-o', str(binary)], check=True)
        result = subprocess.run([str(binary)], capture_output=True, env=environment, timeout=60)
        child = re.search(rb'^Mixed SMMU child \d+ failed \(wait status (\d+)\)$', result.stderr, re.M)
        child_aborted = (child is not None and os.WIFSIGNALED(int(child[1])) and
                         os.WTERMSIG(int(child[1])) == signal.SIGABRT)
        aborted = result.returncode == -signal.SIGABRT or (result.returncode == 1 and child_aborted)
        sanitizer_fault = b'AddressSanitizer' in result.stderr or b'runtime error:' in result.stderr
        if not aborted or b'Assertion' not in result.stderr or sanitizer_fault:
            raise AssertionError(f'Mutation did not fail at an assertion: {name}: {result.stderr.decode()}')
        print('Mixed SMMU mutation rejected:', name, flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='vali-smmu-mixed-') as directory:
        output = Path(directory)
        flags, sources, environment = build_host_fixture(output)
        # The arena includes machine/scheduler records directly. Match the
        # time-type include supplied by the real threading header.
        threading = output / 'threading.h'
        shim = threading.read_text()
        # The fault worker cases give ThreadCreate their own body, which
        # captures the worker thread.
        inline = 'static inline oserr_t ThreadCreate('
        assert shim.count(inline) == 1
        shim = shim.replace(inline, 'static inline oserr_t __UnusedThreadCreate(')
        shim += ('#define THREADING_KERNELMODE 0x00000000U\n'
                 'oserr_t ThreadCreate(const char*, void(*)(void*), void*, unsigned int, uuid_t,\n'
                 '                     size_t, size_t, uuid_t*);\n')
        threading.write_text('#include <os/types/time.h>\n' + shim)
        sources[0] = 'testing/smmu/mixed_test.c'
        sources += ['kernel/memory/shm/shm.c', 'kernel/memory/shm/mapping.c', 'kernel/memory/shm/ipc.c',
                    'kernel/memory/dma/iommu/backend/memory.c',
                    arm64_modules.source('smmu-stage2', 'stage2-format.c'), 'kernel/memory/dma/iommu/backend/page-table.c',
                    'kernel/memory/dma/iommu/backend/mapping.c',
                    'kernel/memory/dma/iommu/backend/deadline.c',
                    'kernel/memory/dma/iommu/backend/unit-base.c', 'testing/smmu/v3/register_model.c', 'testing/smmu/mmu500/register_model.c',
                    'librt/libds/sparse_array.c', WORKER, BOOT_UNITS, 'testing/vtd/register_model.c']
        for backend_module in ('smmu-v3', 'smmu-mmu500'):
            sources += [str(path.relative_to(ROOT)) for path in
                        sorted(Path(arm64_modules.module_dir(backend_module, absolute=True)).glob('*.c'))]
        sources += [str(path.relative_to(ROOT)) for path in sorted((ROOT / 'kernel/arch/x86/iommu/vtd').glob('*.c'))]
        flags += ['-DDMA_TEST_REAL_DEVICE_BUFFER', '-DSMMUV3_TEST', '-DSMMU500_TEST', '-DVTD_TEST',
                  '-Wno-sign-compare',
                  '-Wl,--wrap=MemorySpaceMap', '-Wl,--wrap=MemorySpaceUnmap',
                  '-Wl,--wrap=GetCurrentMemorySpace', '-Wl,--wrap=GetDomainMemorySpace',
                  '-Wl,--wrap=SystemMemoryReleaseAllocation', '-Wl,--wrap=DMAManagerReportFault',
                  '-Wl,--wrap=DMAIOMMUBootUnitsPoll']
        binary = output / 'mixed'
        objects = []
        for index, path in enumerate(sources):
            target = output / f'source-{index}.o'
            compile_source(flags, path, target)
            objects.append(str(target))
        subprocess.run(flags + objects + ['-o', str(binary)], check=True)
        subprocess.run([str(binary)], check=True, env=environment, timeout=60)
        if args.mutation_check:
            run_mutations(output, flags, sources, objects, environment)


if __name__ == '__main__':
    main()
