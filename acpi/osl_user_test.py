#!/usr/bin/env python3
"""Check the userspace OS layer of ACPICA and deviced's ACPI table step on a
POSIX host.

osl_user_test.c is linked with the real ACPICA from librt/libacpi (built once
into an archive), the userspace OS layer (osvaliuxf.c, osvaliumem.c,
osvaliutbl.c) and services/deviced/firmware/acpi/tables.c, against fake system
calls and a fake AML thread and SCI of deviced. The test and the layer run
with ASan and UBSan. Each scenario runs as its own process, as ACPICA can
only be set up once.

The tables scenario fails if the table step loads the DSDT, as only the
namespace step may. testing/acpi/kernel_no_aml_test.py checks that only the
AML thread files of deviced call ACPICA, and testing/acpi/namespace_test.py
runs the namespace code.

Set CC to the compiler. --mutation-check builds changed copies of the sources
and fails if the test does not catch each change.
"""
import argparse
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
LAYER = 'librt/libacpi/source/os_specific/service_layers/'
XF = LAYER + 'osvaliuxf.c'
MEM = LAYER + 'osvaliumem.c'
TBL = LAYER + 'osvaliutbl.c'
TABLES = 'services/deviced/firmware/acpi/tables.c'
TEST = 'testing/acpi/osl_user_test.c'
SCENARIOS = ['osl', 'tables', 'no-acpi', 'refused']

INCLUDES = ['testing/include', 'librt/libacpi/source/include', 'librt/libacpi/source/include/platform',
            'librt/libos/include', 'librt/libddk/system/include', 'services/deviced', 'services/deviced/include']
COMMON = [os.environ.get('CC', 'clang'), '-std=gnu11', '-D_GNU_SOURCE', '-g', '-DACPI_USE_LOCAL_CACHE', '-DACPI_LARGE_NAMESPACE_NODE',
          '-fms-extensions', '-Wno-microsoft-anon-tag', '-DSERVICEAPI=static inline', '-DSERVICEABI=']
COMMON += ['-I' + str(ROOT / directory) for directory in INCLUDES]
# The layer and the test are checked strictly. ACPICA itself is built as it is.
# osvaliuxf.c waits with usched_cnd_timedwait. osl_host_usched.h declares it
# for the host C library and HOST_USCHED implements it. Every runner that links
# osvaliuxf.c links HOST_USCHED too.
HOST_USCHED = 'testing/acpi/osl_host_usched.c'
STRICT = ['-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-unused-function', '-Wno-unused-but-set-global',
          '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-pthread',
          '-include', str(ROOT / 'testing/acpi/osl_host_usched.h')]
ACPICA_DIRECTORIES = ['dispatcher', 'events', 'executer', 'hardware', 'namespace', 'parser', 'resources',
                      'tables', 'utilities']

# Each mutation puts a plausible mistake into one source and must make a
# scenario fail: (source, text, replacement, reason).
MUTATIONS = [
    # Memory.
    (MEM, '    if (address & (bytes - 1)) {', '    if (0) {', 'unaligned registers are accessed'),
    (MEM, '    if (width != 8 && width != 16 && width != 32 && width != 64) {', '    if (0) {',
     'any register width is accepted'),
    (MEM, '    *Value = 0;\n    status = __MapRegister', '    status = __MapRegister', 'a failed read keeps the old value'),
    (MEM, '        *Value = *(volatile UINT16*)mapping;', '        *Value = *(volatile UINT32*)mapping;',
     'a 16-bit read reads 32 bits'),
    (MEM, '        *(volatile UINT8*)mapping = (UINT8)Value;', '        *(volatile UINT16*)mapping = (UINT16)Value;',
     'an 8-bit write writes 16 bits'),
    (MEM, '    // Logs its own failure. The value was read, so the read still succeeded.\n'
          '    AcpiOsUnmapMemory(mapping, Width / 8);\n', '', 'a register read leaks its mapping'),
    (MEM, '    if (__IsDeviceMemory(Address, bytes)) {', '    if (0) {', 'unaligned Device access is passed on'),
    (MEM, '    return mapping.Kind == OSFIRMWAREMEMORY_DEVICE;', '    return 1;', 'Normal memory is refused'),
    (MEM, '    if (!(Address & (bytes - 1)) ||', '    if (0 ||', 'aligned Device access is refused'),
    (MEM, '        WARNING("ACPI SystemMemory: refused unaligned %u-bit access at 0x%llx (Device memory)",\n'
          '                BitWidth, (unsigned long long)Address);\n', '', 'a refusal is not logged'),
    (MEM, '        WARNING("ACPI memory: mapping 0x%llx (0x%llx bytes) failed: %u",\n', '        DEBUG("ACPI memory: mapping 0x%llx (0x%llx bytes) failed: %u",\n',
     'a refused mapping is not a warning'),
    (MEM, '    status = FirmwareMemoryUnmap(LogicalAddress, Length);', '    status = OS_EOK;',
     'mappings are never removed'),
    # Ports.
    (XF, '        if (port >= base && port + bytes <= end) {', '        if (port >= base) {',
     'a window is used for ports outside it'),
    (XF, '        if (port < end && base < port + bytes) {', '        if (0) {', 'a partial overlap is registered'),
    (XF, '    if (width != 8 && width != 16 && width != 32) {\n        ERROR("ACPI ports',
     '    if (0) {\n        ERROR("ACPI ports', 'any port width is accepted'),
    (XF, '    if (address > 0x10000 - bytes) {', '    if (0) {', 'accesses past the port space are accepted'),
    (XF, '        status = DeviceIoDestroy(&window.Io);', '        status = OS_EOK;',
     'a registration that could not be acquired is kept'),
    (XF, '    g_portWindows[g_portWindowCount] = window;\n    *windowOut = &g_portWindows[g_portWindowCount++];',
     '    g_portWindows[g_portWindowCount] = window;\n    *windowOut = &g_portWindows[g_portWindowCount];',
     'windows are registered again on every access'),
    (XF, '    *Value = 0;\n    // The PM1 and GPE event blocks', '    // The PM1 and GPE event blocks',
     'a failed port read keeps the old value'),
    (XF, '    status = AcpiSciPortAccess(Address, Width, Value, 0);\n    if (status != AE_NOT_FOUND) {',
     '    status = AcpiSciPortAccess(Address, Width, Value, 0);\n    if (0) {', 'an SCI port read is registered'),
    (XF, '    status = AcpiSciPortAccess(Address, Width, &Value, 1);\n    if (status != AE_NOT_FOUND) {',
     '    status = AcpiSciPortAccess(Address, Width, &Value, 1);\n    if (0) {', 'an SCI port write is registered'),
    # Output.
    (XF, '            WARNING("%s", g_outputLine);', '            DEBUG("%s", g_outputLine);',
     'ACPICA errors are debug output'),
    (XF, '    "Firmware Error",\n', '', 'firmware errors are debug output'),
    (XF, '        if (buffer[i] == \'\\n\') {\n            __FlushOutputLine();\n            continue;\n        }\n',
     '', 'pieces are not joined into lines'),
    (XF, '        memcpy(&buffer[length - 3], "...", 3);', '', 'a cut is not marked'),
    # Semaphores.
    (XF, '        if (Timeout == 0) {\n            result = AE_TIME;\n            break;\n        }\n        if (Timeout == ACPI_WAIT_FOREVER) {',
     '        if (Timeout == ACPI_WAIT_FOREVER || Timeout == 0) {', 'a zero time limit waits'),
    (XF, '        deadline.tv_sec  += Timeout / 1000;', '        deadline.tv_sec  += Timeout;',
     'the time limit is counted in seconds'),
    (XF, '        if (usched_cnd_timedwait(&semaphore->Signal, &semaphore->Lock, &deadline) != 0) {',
     '        if (cnd_wait(&semaphore->Signal, &semaphore->Lock) != 0) {', 'the time limit is ignored'),
    (XF, '        if (timespec_get(&deadline, TIME_MONOTONIC) != TIME_MONOTONIC) {',
     '        if (timespec_get(&deadline, TIME_UTC) != TIME_UTC) {', 'the time limit is counted on the wall clock'),
    (XF, '    if (Units > semaphore->MaxUnits - semaphore->Units) {', '    if (0) {', 'a semaphore can be oversignalled'),
    (XF, '    if (semaphore == NULL || Units == 0 || Units > semaphore->MaxUnits) {',
     '    if (semaphore == NULL || Units == 0) {', 'a wait for more units than possible blocks'),
    (XF, '    while (semaphore->Units < Units) {',
     '    for (int once = 1; once && semaphore->Units < Units; once = 0) {',
     'a woken waiter takes units that are not there'),
    # The calls deviced serves.
    (XF, '    return AcpiAmlQueueWork(Type, Function, Context);', '    return AE_OK;', 'deferred work is dropped'),
    (XF, '    *Value = 0;\n    return AcpiPciConfig(PciId, Reg, Value, Width, 0);',
     '    return AcpiPciConfig(PciId, Reg, Value, Width, 0);', 'a refused PCI read keeps the old value'),
    (XF, '    return AcpiPciConfig(PciId, Reg, &Value, Width, 1);', '    return AcpiPciConfig(PciId, Reg, &Value, Width, 0);',
     'a PCI write reads'),
    (XF, '    AcpiSciWaitIdle();\n    AcpiAmlWaitWork();', '    AcpiAmlWaitWork();\n    AcpiSciWaitIdle();',
     'work is waited for before the SCI handler'),
    (XF, '    return AcpiSciInstallHandler(InterruptNumber, ServiceRoutine, Context);', '    return AE_OK;',
     'the SCI handler is not installed'),
    (XF, '    return AcpiSciRemoveHandler(InterruptNumber, ServiceRoutine);', '    return AE_OK;',
     'the SCI handler is not removed'),
    # The root pointer.
    (TBL, '    return (ACPI_PHYSICAL_ADDRESS)info.Acpi.RsdpAddress;', '    return 0;',
     'the RSDP address is not passed on'),
    (TBL, '    if (!(info.Available & OSFIRMWARE_ACPI) || info.Acpi.RsdpAddress == 0) {',
     '    if (0) {', 'a system without ACPI gives an address'),
    # deviced's table step.
    (TABLES, '        status = AcpiGetTableByIndex(index, &header);\n',
     '        status = AcpiGetTableByIndex(index + 1, &header);\n', 'a table is missing from the list'),
    (TABLES, '        AcpiPutTable(header);\n', '', 'a listed table stays mapped'),
    (TABLES, '    status = AcpiInitializeTables(NULL, __INITIAL_TABLE_COUNT, TRUE);\n',
     '    status = AcpiInitializeTables(NULL, __INITIAL_TABLE_COUNT, TRUE);\n    (void)AcpiLoadTables();\n',
     'the namespace is loaded'),
    (TABLES, '        case __TablesFailed:\n            result->Status  = g_tablesFailure;\n            result->Outcome = DmStartupFailed;\n            return;\n',
     '        case __TablesFailed:\n', 'a failed table manager is started again'),
    (TABLES, '        case __TablesListed:\n            __DmStartupFromStatus(OS_EOK, result);\n            return;\n',
     '        case __TablesListed:\n            break;\n', 'the tables are listed again'),
    (TABLES, '    if (!(info.Available & OSFIRMWARE_ACPI) || info.Acpi.RsdpAddress == 0) {\n        DEBUG',
     '    if (0) {\n        DEBUG', 'a system without ACPI starts the table manager'),
]


def compile_acpica(temporary):
    """Builds ACPICA's core once into an archive."""
    # The common/ files only serve the disassembler, which is not built.
    sources = []
    for directory in ACPICA_DIRECTORIES:
        for source in sorted((ROOT / 'librt/libacpi/source/components' / directory).glob('*.c')):
            if source.name != 'rsdump.c':
                sources.append(source)
    objects = [Path(temporary) / ('acpica-' + source.parent.name + '-' + source.stem + '.o') for source in sources]

    def build(pair):
        source, output = pair
        subprocess.run(COMMON + ['-O1', '-w', '-c', str(source), '-o', str(output)], check=True)

    with ThreadPoolExecutor(max_workers=min(8, os.cpu_count() or 1)) as pool:
        list(pool.map(build, zip(sources, objects)))
    archive = Path(temporary) / 'libacpica-host.a'
    subprocess.run(['ar', 'rcs', str(archive)] + [str(item) for item in objects], check=True)
    return archive


def absolute_includes(text, path):
    return re.sub(r'#include "([^"]+)"',
                  lambda match: '#include "' + str(((ROOT / path).parent / match[1]).resolve()) + '"', text)


def build_test(temporary, archive, replace=None):
    """Builds the test. replace maps a source path to its mutated text."""
    replace = replace or {}
    sources = {}
    for path in (TEST, XF, TBL, TABLES, MEM):
        text = replace.get(path, (ROOT / path).read_text())
        sources[path] = Path(temporary) / ('build-' + Path(path).name)
        sources[path].write_text(absolute_includes(text, path))
    # The test includes osvaliumem.c itself.
    test = sources[TEST].read_text()
    assert test.count(str(ROOT / MEM)) == 1
    sources[TEST].write_text(test.replace(str(ROOT / MEM), str(sources[MEM])))
    binary = Path(temporary) / 'osl-user-test'
    subprocess.run(COMMON + STRICT + [str(sources[TEST]), str(sources[XF]), str(sources[TBL]), str(sources[TABLES]),
                                      str(ROOT / HOST_USCHED), str(archive), '-o', str(binary)], check=True)
    return binary


def run_scenarios(binary, check):
    for scenario in SCENARIOS:
        # A scenario takes about a second. A mutant that waits forever is
        # stopped after 20 seconds and counts as caught.
        try:
            result = subprocess.run([str(binary), scenario], capture_output=not check, timeout=20,
                                    env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0'})
        except subprocess.TimeoutExpired:
            if check:
                raise SystemExit(f'scenario {scenario} did not finish')
            return False
        if result.returncode != 0:
            if check:
                raise SystemExit(f'scenario {scenario} failed ({result.returncode})')
            return False
    return True


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()

    with tempfile.TemporaryDirectory(prefix='vali-osl-user-') as temporary:
        archive = compile_acpica(temporary)
        run_scenarios(build_test(temporary, archive), check=True)
        if not args.mutation_check:
            return

        for path, old, new, reason in MUTATIONS:
            original = (ROOT / path).read_text()
            assert original.count(old) == 1, reason
            changed = original.replace(old, new)
            try:
                binary = build_test(temporary, archive, {path: changed})
            except subprocess.CalledProcessError:
                raise SystemExit('mutation does not build: ' + reason)
            assert not run_scenarios(binary, check=False), 'mutation not caught: ' + reason
            print('Rejected mutation:', reason, flush=True)
        print(f'{len(MUTATIONS)} mutations rejected')


if __name__ == '__main__':
    main()
