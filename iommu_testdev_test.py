#!/usr/bin/env python3
"""Check the test driver for QEMU's iommu-testdev against a model of the device
and of an IOMMU.

iommu_testdev_test.c holds the model and links the production device.c, cases.c
and transfer.c of testing/modules/iommu-testdev. The log lines of a passing run
must also match what testing/virtio_boot.py --iommu-testdev looks for. The
same sources are compiled for every Vali target if the Vali compiler is there.

Everything runs twice: for the driver with its five cases, and for a build with
TESTDEV_RESERVED_ADDRESS, which adds case 6. The lines of both builds are compared
with the boot runner.

Set CC to the host compiler and VALI_CLANG to the Vali compiler.
--mutation-check changes the driver in ways the test must catch.
"""
import argparse
import os
from pathlib import Path
import shutil
import signal
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DRIVER = ROOT / 'testing/modules/iommu-testdev'
sys.path.insert(0, str(ROOT / 'testing'))
import virtio_boot  # noqa: E402  The patterns of the boot runner.

# Driver sources linked into the test. main.c only forwards to device.c. It needs
# the generated protocol headers, so only an image build compiles it.
TEST_SOURCES = ('device.c', 'cases.c', 'transfer.c')
HEADERS = ('device.h', 'cases.h', 'transfer.h')

# The define of a build with VALI_IOMMU_TESTDEV_RESERVED_ADDRESS=0x800000.
RESERVED = ['-DTESTDEV_RESERVED_ADDRESS=0x800000ULL']

# Each mutation: what it breaks, the source, the text and its replacement. Each
# must make an assertion in iommu_testdev_test.c fail.
MUTATIONS = (
    ('the unsafe cases run without an IOMMU', 'cases.c',
     'run.Translated ? __RunTranslated(&run) : __RunDirect(&run)', '__RunTranslated(&run)'),
    ('an IOMMU is taken for none', 'cases.c',
     'run.Translated = (flags & DMA_CONTEXT_TRANSLATED) != 0;', 'run.Translated = false;'),
    ('the wait is too short for the fault worker', 'cases.c',
     '#define TESTDEV_FAULT_WAIT_MS 300', '#define TESTDEV_FAULT_WAIT_MS 50'),
    ('no wait after a transfer', 'cases.c',
     '    status = __WaitForFaultWorker();\n', '    status = OS_EOK;\n'),
    ('case 3 maps for both directions', 'cases.c',
     '        DMAToDevice,\n', '        DMABidirectional,\n'),
    ('case 4 stays inside the buffer', 'cases.c',
     '#define TESTDEV_OVERRUN_LENGTH (2 * TESTDEV_OVERRUN_INSIDE)',
     '#define TESTDEV_OVERRUN_LENGTH TESTDEV_OVERRUN_INSIDE'),
    ('a refused transfer is more than one access', 'cases.c',
     '#define TESTDEV_LENGTH 4\n', '#define TESTDEV_LENGTH 8\n'),
    ('case 4 has more than one access behind the buffer', 'cases.c',
     '#define TESTDEV_OVERRUN_INSIDE 4\n', '#define TESTDEV_OVERRUN_INSIDE 8\n'),
    ('case 5 runs before the buffer is freed', 'cases.c',
     '    status = DMAFree(&run->Buffer);\n', '    status = OS_EOK;\n'),
    ('the case 3 mapping is still there in case 4', 'cases.c',
     '    unmapStatus = DMAUnmap(&mapping);\n', '    unmapStatus = OS_EOK;\n'),
    ('the memory after a transfer is not checked for the pattern', 'cases.c',
     '!TestdevHoldsPattern(test->Data, test->Length)', 'false'),
    ('the memory after a refusal is not checked', 'cases.c',
     '!__IsUnchanged(test->Data, test->Length)', 'false'),
    ('a wrong outcome is not counted', 'cases.c',
     '        run->Counts->Failed++;\n', ''),
    ('a wrong outcome passes', 'cases.c',
     '    *passedOut = outcome == test->Expected && memoryProblem == NULL;', '    *passedOut = memoryProblem == NULL;'),
    ('the mapping is not taken back after a transfer', 'cases.c',
     '    endStatus = DMAEndTransfer(mapping, TESTDEV_BUFFER_SIZE);\n', '    endStatus = OS_EOK;\n'),
    ('the storage of case 3 is not released', 'cases.c',
     '    releaseStatus = SHMRelease(&storage);\n', '    releaseStatus = OS_EOK;\n'),
    ('the buffer is not freed without an IOMMU', 'cases.c',
     '    cleanupStatus = DMAFree(&run.Buffer);\n', '    cleanupStatus = OS_EOK;\n'),
    ('a failed comparison is taken for a transfer that did not run', 'transfer.c',
     '        case TESTDEV_RESULT_MISMATCH:\n', ''),
    ('a result that is not known counts as a refusal', 'transfer.c',
     '            return TestdevOutcomeNotRun;', '            return TestdevOutcomeRefused;'),
    ('the high half of the address is lost', 'transfer.c',
     '(uint32_t)(deviceAddress >> 32)', '0'),
    ('the device is not armed', 'transfer.c',
     'TESTDEV_REGISTER_DOORBELL, TESTDEV_DOORBELL_ARM)', 'TESTDEV_REGISTER_DOORBELL, 0)'),
    ('the pattern has the wrong byte order', 'transfer.c',
     '(i % sizeof(uint32_t)) * 8', '(3 - i % sizeof(uint32_t)) * 8'),
    ('a second BAR is accepted', 'transfer.c',
     '        if (device->IoSpaces[i].Type != DeviceIoInvalid) {', '        if (false) {'),
    ('the last BAR is not checked', 'transfer.c',
     'i < DEVICEMANAGER_MAX_IOSPACES', 'i < DEVICEMANAGER_MAX_IOSPACES - 1'),
    ('a BAR of another length is accepted', 'transfer.c',
     ' || registers->Access.Memory.Length != TESTDEV_BAR_LENGTH', ''),
    ('a result register that is not idle is accepted', 'device.c',
     '    if (result != TESTDEV_RESULT_IDLE) {', '    if (false) {'),
    ('a run with a wrong outcome passes', 'device.c',
     '    if (status != OS_EOK || counts.Failed != 0) {', '    if (status != OS_EOK) {'),
    ('a run with a failed call passes', 'device.c',
     '    if (status != OS_EOK || counts.Failed != 0) {', '    if (counts.Failed != 0) {'),
    ('bus mastering stays off', 'device.c',
     'DEVICEMANAGER_IOCTL_MMIO_ENABLE | DEVICEMANAGER_IOCTL_BUSMASTER_ENABLE', 'DEVICEMANAGER_IOCTL_MMIO_ENABLE'),
    ('the DMA context is not closed', 'device.c',
     '    closeStatus = DMAClose(&dma);\n', '    closeStatus = OS_EOK;\n'),
    ('the registers are not released', 'device.c',
     '    status = DeviceIoRelease(&device->IoSpaces[0]);\n', '    status = OS_EOK;\n'),
    ('the high half of the physical address is lost', 'transfer.c',
     '(uint32_t)(physicalAddress >> 32)', '0'),
)

# Mutations of case 6, which need the build that has it.
RESERVED_MUTATIONS = (
    ('case 6 does not run', 'cases.c',
     '    return __RunReservedMemory(run);', '    return OS_EOK;'),
    ('the device compares physical address 0 in case 6', 'cases.c',
     '    status = TestdevSetPhysicalAddress(run->Registers, TESTDEV_RESERVED_ADDRESS);\n', '    status = OS_EOK;\n'),
    ('the comparison of the device is not used', 'cases.c',
     'outcome == TestdevOutcomeWritten && result != TESTDEV_RESULT_SUCCESS', 'false'),
    ('the page behind the reserved memory is not tried', 'cases.c',
     '    status = __RunTransfer(run, &behind, &behindPassed);\n', '    status = OS_EOK;\n    behindPassed = true;\n'),
    ('the second transfer of case 6 stays in the reserved page', 'cases.c',
     'TESTDEV_RESERVED_ADDRESS + TESTDEV_RESERVED_SIZE,', 'TESTDEV_RESERVED_ADDRESS + 4,'),
    ('a refused reserved page passes', 'cases.c',
     '__CountCase(run, reservedPassed && behindPassed);', '__CountCase(run, behindPassed);'),
    ('a mapping that is too long passes', 'cases.c',
     '__CountCase(run, reservedPassed && behindPassed);', '__CountCase(run, reservedPassed);'),
    ('case 6 counts as two cases', 'cases.c',
     '    __CountCase(run, reservedPassed && behindPassed);\n',
     '    __CountCase(run, reservedPassed);\n    __CountCase(run, behindPassed);\n'),
    ('the skipped case 6 is not named without an IOMMU', 'cases.c',
     '#define TESTDEV_SKIPPED_CASES "2, 4, 5 and 6"', '#define TESTDEV_SKIPPED_CASES "2, 4 and 5"'),
)


def host_flags():
    flags = [os.environ.get('CC', 'clang'), '-std=gnu11', '-D_GNU_SOURCE', '-DVALI', '-DTESTING',
             '-DSERVICEAPI=static inline', '-DSERVICEABI=',
             # The model stands in for the sleep of libc.
             '-Dthrd_sleep=TestThrdSleep',
             '-Wall', '-Wextra', '-Werror',
             '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-g']
    flags += ['-I' + str(ROOT / path) for path in
              ('librt/libos/include', 'librt/libddk/system/include', 'librt/libds/include', 'librt/libgracht/include')]
    return flags + ['-idirafter', str(ROOT / 'librt/libc/include')]


def build(flags, driver, binary):
    sources = [str(driver / source) for source in TEST_SOURCES]
    subprocess.run(flags + ['-I' + str(driver), str(ROOT / 'testing/iommu_testdev_test.c')] + sources +
                   ['-o', str(binary)], check=True)


def check_headers(flags, output):
    """Each header must compile on its own and twice in a row."""
    for header in HEADERS:
        probe = output / 'header_probe.c'
        probe.write_text(f'#include "{DRIVER / header}"\n' * 2 + 'int main(void) { return 0; }\n')
        subprocess.run(flags + ['-fsyntax-only', str(probe)], check=True)


def check_log_lines(binary, environment, routes, reserved=None):
    """The lines of a passing run must be the ones the boot runner looks for.
    reserved is the reserved memory of a build with case 6."""
    for route in routes:
        text = subprocess.run([str(binary), 'log', route], env=environment, capture_output=True, text=True,
                              check=True, timeout=30).stdout
        _, problems = virtio_boot.parse_testdev_cases(text, route == 'translated', reserved)
        if problems:
            raise RuntimeError(f'The boot runner refuses the lines of a {route} run: {problems}\n{text}')
    print(f'iommu-testdev driver: the boot runner accepts its lines ({", ".join(routes)}'
          f'{", with case 6" if reserved else ""})', flush=True)


def cross_compile(output):
    compiler = os.environ.get('VALI_CLANG', '/usr/local/valicc/bin/clang')
    if not Path(compiler).exists():
        print('Vali compiler not found, target compilation skipped:', compiler, flush=True)
        return
    includes = ['-I' + str(ROOT / path) for path in (
        'librt/libc/include', 'librt/libos/include', 'librt/libddk/system/include',
        'librt/libds/include', 'librt/libgracht/include')]
    for arch in ('i386', 'amd64', 'aarch64'):
        flags = [compiler, '--target=' + arch + '-uml-vali', '-std=gnu11', '-fms-extensions', '-ffreestanding',
                 '-nostdlibinc', '-O2', '-Wall', '-Wextra', '-Werror', '-Wno-address-of-packed-member']
        if arch == 'aarch64':
            flags += ['-march=armv8-a', '-mno-outline-atomics']
        for source in TEST_SOURCES:
            for defines in ([], RESERVED):
                subprocess.run(flags + includes + defines + ['-c', str(DRIVER / source), '-o',
                                                             str(output / 'target.o')], check=True)
        print(f'iommu-testdev driver: compiled for {arch}', flush=True)


def mutation_check(flags, output, environment):
    binary = output / 'mutant-test'
    mutations = [(*mutation, []) for mutation in MUTATIONS]
    mutations += [(*mutation, RESERVED) for mutation in RESERVED_MUTATIONS]
    for reason, name, before, after, defines in mutations:
        mutant = output / 'mutant'
        if mutant.exists():
            shutil.rmtree(mutant)
        shutil.copytree(DRIVER, mutant)
        text = (mutant / name).read_text()
        if text.count(before) != 1:
            raise RuntimeError(f'The text of the mutation is not in {name} once: {reason}')
        (mutant / name).write_text(text.replace(before, after))
        # A mutant may leave a function or a constant unused.
        build(flags + defines + ['-w'], mutant, binary)
        result = subprocess.run([str(binary)], env=environment, capture_output=True, timeout=30)
        if result.returncode != -signal.SIGABRT or b'Assertion' not in result.stderr:
            raise RuntimeError(f'Undetected regression: {reason}: {result.stderr.decode()}')
        print(f'Rejected mutation: {reason}', flush=True)
    print(f'{len(mutations)} mutations rejected', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()
    flags = host_flags()
    environment = {**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0'}
    with tempfile.TemporaryDirectory(prefix='vali-iommu-testdev-') as directory:
        output = Path(directory)
        binary = output / 'iommu-testdev-test'
        check_headers(flags, output)
        build(flags + RESERVED, DRIVER, binary)
        subprocess.run([str(binary)], env=environment, check=True, timeout=30)
        # The boot runner has no case for this build without an IOMMU.
        check_log_lines(binary, environment, ('translated',), virtio_boot.TESTDEV_RESERVED_MEMORY)
        build(flags, DRIVER, binary)
        subprocess.run([str(binary)], env=environment, check=True, timeout=30)
        check_log_lines(binary, environment, ('translated', 'direct'))
        cross_compile(output)
        if args.mutation_check:
            mutation_check(flags, output, environment)


if __name__ == '__main__':
    main()
