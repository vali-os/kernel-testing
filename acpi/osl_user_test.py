#!/usr/bin/env python3
"""Check the userspace OS layer of ACPICA and deviced's ACPI table step on a
POSIX host.

osl_user_test.c is linked with the real ACPICA from librt/libacpi (built once
into an archive), the userspace OS layer (osvaliuxf.c, osvaliumem.c,
osvaliutbl.c) and services/deviced/firmware/acpi/tables.c, against fake system
calls. The test and the layer run with ASan and UBSan. Each scenario runs as
its own process, as ACPICA can only be set up once.

Only one AML interpreter may run on a machine, and each build picks where
it runs (cmake/AcpiInterpreter.cmake, docs/acpi-device-bus-design.md D3).
The layer and tables.c are built here as in a build where the kernel runs
AML. Two checks keep deviced from loading a namespace in such a build: the
tables scenario fails if the DSDT was loaded, and this runner fails if a
deviced source calls a function that loads the namespace or runs AML,
unless that source stops the compile with #error in any build but one where
deviced runs AML. testing/acpi/interpreter_choice_test.py checks the other
ways the choice is enforced, and testing/acpi/namespace_test.py runs the
namespace code.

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

# Calls that load the namespace, run AML or set up what only runs with a
# namespace. A deviced source may only make them when it is built only where
# deviced runs AML (DEVICED_GUARD).
FORBIDDEN = ['AcpiLoadTables', 'AcpiLoadTable', 'AcpiEnableSubsystem', 'AcpiInitializeObjects',
             'AcpiEvaluateObject', 'AcpiEvaluateObjectTyped', 'AcpiWalkNamespace', 'AcpiGetDevices',
             'AcpiInstallAddressSpaceHandler', 'AcpiOsInstallSystemMemoryHandler', 'AcpiInstallNotifyHandler',
             'AcpiInstallGlobalEventHandler', 'AcpiUpdateAllGpes', 'AcpiEnable', 'AcpiInstallMethod',
             'AcpiExecuteReg', 'AcpiEnterSleepStatePrep', 'AcpiEnterSleepState']

DEVICED_GUARD = '#if !defined(__OSCONFIG_ACPI_INTERPRETER_DEVICED)\n#error '

INCLUDES = ['testing/include', 'librt/libacpi/source/include', 'librt/libacpi/source/include/platform',
            'librt/libos/include', 'librt/libddk/include', 'services/deviced', 'services/deviced/include']
COMMON = [os.environ.get('CC', 'clang'), '-std=gnu11', '-D_GNU_SOURCE', '-g', '-DACPI_USE_LOCAL_CACHE', '-DACPI_LARGE_NAMESPACE_NODE',
          '-fms-extensions', '-Wno-microsoft-anon-tag', '-DSERVICEAPI=static inline', '-DSERVICEABI=']
COMMON += ['-I' + str(ROOT / directory) for directory in INCLUDES]
# The layer and the test are checked strictly. ACPICA itself is built as it is.
STRICT = ['-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-unused-function', '-Wno-unused-but-set-global',
          '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-pthread']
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
    (XF, '    *Value = 0;\n    status = __PreparePortAccess', '    status = __PreparePortAccess',
     'a failed port read keeps the old value'),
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
    (XF, '            status = cnd_timedwait(&semaphore->Signal, &semaphore->Lock, &deadline);',
     '            status = cnd_wait(&semaphore->Signal, &semaphore->Lock);', 'the time limit is ignored'),
    (XF, '    if (Units > semaphore->MaxUnits - semaphore->Units) {', '    if (0) {', 'a semaphore can be oversignalled'),
    (XF, '    if (semaphore == NULL || Units == 0 || Units > semaphore->MaxUnits) {',
     '    if (semaphore == NULL || Units == 0) {', 'a wait for more units than possible blocks'),
    (XF, '    while (semaphore->Units < Units) {',
     '    for (int once = 1; once && semaphore->Units < Units; once = 0) {',
     'a woken waiter takes units that are not there'),
    # Later stages fail loudly.
    (XF, '    ERROR("AcpiOsExecute: work of type %u', '    DEBUG("AcpiOsExecute: work of type %u',
     'deferred work fails silently'),
    (XF, '    *Value = 0;\n#if defined(__OSCONFIG_ACPI_INTERPRETER_DEVICED)\n    return AcpiPciConfig(PciId, Reg, Value, Width, 0);',
     '#if defined(__OSCONFIG_ACPI_INTERPRETER_DEVICED)\n    return AcpiPciConfig(PciId, Reg, Value, Width, 0);',
     'a refused PCI read keeps the old value'),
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
                                      str(archive), '-o', str(binary)], check=True)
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


def scan_deviced(replace=None):
    """Returns the forbidden calls found in deviced's sources that are built
    where the kernel runs AML. Comments are skipped."""
    replace = replace or {}
    found = []
    pattern = re.compile(r'\b(' + '|'.join(FORBIDDEN) + r')\s*\(')
    for source in sorted((ROOT / 'services/deviced').rglob('*')):
        if source.suffix not in ('.c', '.h'):
            continue
        relative = str(source.relative_to(ROOT))
        text = replace.get(relative, source.read_text())
        if DEVICED_GUARD in text or relative.endswith('firmware/acpi/acpica.h'):
            continue
        code = re.sub(r'//[^\n]*', ' ', re.sub(r'/\*.*?\*/', ' ', text, flags=re.S))
        for match in pattern.finditer(code):
            found.append(f'{relative}: {match[1]}')
    return found


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()

    found = scan_deviced()
    if found:
        raise SystemExit('deviced calls functions that load the namespace or run AML:\n' + '\n'.join(found))
    print('deviced sources: no call that loads the namespace or runs AML: PASS', flush=True)

    with tempfile.TemporaryDirectory(prefix='vali-osl-user-') as temporary:
        archive = compile_acpica(temporary)
        run_scenarios(build_test(temporary, archive), check=True)
        if not args.mutation_check:
            return

        for path, old, new, reason in MUTATIONS:
            original = (ROOT / path).read_text()
            assert original.count(old) == 1, reason
            changed = original.replace(old, new)
            scanned = bool(scan_deviced({path: changed}))
            try:
                binary = build_test(temporary, archive, {path: changed})
            except subprocess.CalledProcessError:
                # tables.c poisons the namespace calls (firmware/acpi/acpica.h)
                # in this build, so a namespace load does not compile.
                if reason == 'the namespace is loaded':
                    assert scanned, 'namespace load not caught by the scan'
                    print('Rejected mutation:', reason, '(does not compile)', flush=True)
                    continue
                raise SystemExit('mutation does not build: ' + reason)
            failed = not run_scenarios(binary, check=False)
            # A loaded namespace must be caught by the scan and by the test.
            if reason == 'the namespace is loaded':
                assert scanned and failed, 'namespace load not caught by both checks'
            assert scanned or failed, 'mutation not caught: ' + reason
            print('Rejected mutation:', reason, flush=True)
        print(f'{len(MUTATIONS)} mutations rejected')


if __name__ == '__main__':
    main()
