#!/usr/bin/env python3
"""Check that the kernel runs no AML and links no ACPICA code.

deviced runs the one AML interpreter (docs/acpi-device-bus-design.md, stage
A5). The kernel reads its static tables with its own reader
(kernel/firmware/acpi-tables.c) and uses the ACPICA headers only for the
table layouts. The runner checks:

1. CMake: the kernel never links libacpi, librt builds no ACPICA library with
   a kernel OS layer, kernel/acpi builds only its table files, and the table
   reader is built in every ACPI build.
2. Sources: no kernel source calls a function of ACPICA's interface
   (acpixf.h, acpiosxf.h) or reads ACPICA's globals.
3. kernel/include/acpi_no_aml.h poisons the ACPICA calls that load the
   namespace or run AML, in every build. firmware/acpi/acpi.h and arch/acpi.h
   include it, so such a call does not compile in the kernel.
4. In deviced only the AML thread files (services/deviced/firmware/acpi)
   call ACPICA (D12). No other deviced source calls a function of ACPICA's
   interface or includes an ACPICA header, and the headers of firmware/acpi
   that other code may include (devices.h, resources.h, tables.h) include no
   ACPICA. Only main.c, bus/pci/acpi-query.c and core/shutdown.c may include
   namespace.h, to start the namespace, to queue PCI queries and to prepare
   a power-off.

With --map (once per build) it reads a kernel.map: no ACPICA symbol may be
in it (AcpiDs, AcpiEx, AcpiPs, AcpiNs and the rest of ACPICA's components,
its globals and its interface), and the table reader must be.

Set CC to the host compiler. --mutation-check changes a copy of the checked
text in one place and fails if the checks do not catch it.
"""
import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
KERNEL_HEADER = 'kernel/include/acpi_no_aml.h'
KERNEL_TOP_CMAKE = 'kernel/CMakeLists.txt'
KERNEL_ACPI_CMAKE = 'kernel/acpi/CMakeLists.txt'
LIBACPI_CMAKE = 'librt/libacpi/CMakeLists.txt'
READER_CMAKE = 'kernel/firmware/CMakeLists.txt'
# The only files kernel/acpi builds. The HPET driver has its own folder.
KERNEL_ACPI_FILES = ['early_init.c', 'madt-flags.c']

# Where deviced calls ACPICA, and the headers of that folder that other
# deviced code may include. The plain headers hold no ACPICA.
DEVICED_ACPI_FOLDER = 'services/deviced/firmware/acpi/'
PLAIN_HEADERS = [DEVICED_ACPI_FOLDER + 'devices.h', DEVICED_ACPI_FOLDER + 'resources.h', DEVICED_ACPI_FOLDER + 'tables.h']
NAMESPACE_USERS = ['services/deviced/main.c', 'services/deviced/bus/pci/acpi-query.c',
                   'services/deviced/core/shutdown.c']
ACPICA_INTERFACES = ['librt/libacpi/source/include/acpixf.h', 'librt/libacpi/source/include/acpiosxf.h']
# The ACPICA headers, as deviced code would include them.
ACPICA_HEADERS = sorted(path.name for path in (ROOT / 'librt/libacpi/source/include').glob('*.h')) + ['acvaliu.h']
# ACPICA's globals (AcpiGbl_FADT and the rest).
ACPICA_GLOBALS = re.compile(r'\bAcpiGbl_\w+')
# The calls the poison list must hold at least.
REQUIRED_POISON = {'AcpiLoadTables', 'AcpiEnableSubsystem', 'AcpiInitializeObjects', 'AcpiEvaluateObject',
                   'AcpiWalkNamespace', 'AcpiGetDevices', 'AcpiInstallAddressSpaceHandler', 'AcpiGetTable',
                   'AcpiInitializeSubsystem', 'AcpiInitializeTables'}

# Host compiler flags for a syntax check of a call through the kernel headers.
CC = os.environ.get('CC', 'clang')
KERNEL_FLAGS = [CC, '-std=c11', '-fsyntax-only', '-DVALI', '-fms-extensions', '-fasm-blocks', '-DKERNELAPI=',
                '-DKERNELABI=', '-DLIBC_KERNEL', '-D__LIBDS_KERNEL__', '-D__OSCONFIG_ACPI_SUPPORT',
                '-U__amd64__', '-D__aarch64__', '-DVALI_ARM64_SMMU']
for directory in ('testing/include', 'kernel/include', 'librt/libos/include', 'librt/libacpi/source/include',
                  'librt/libfdt/include'):
    KERNEL_FLAGS += ['-I' + str(ROOT / directory)]
for directory in ('librt/libds/include', 'librt/libddk/include', 'boot/include'):
    KERNEL_FLAGS += ['-isystem', str(ROOT / directory)]

# Symbols only ACPICA defines, as they appear in a kernel.map: its components
# (AcpiUt, AcpiTb, AcpiNs, AcpiPs, AcpiDs, AcpiEx, ...), its OS layer, its
# globals and its interface. i386 names start with an underscore.
ACPICA_SYMBOL = re.compile(r'\s_?(Acpi(Ut|Tb|Ns|Ps|Ds|Ex|Ev|Hw|Rs|Os)[A-Z]\w*|AcpiGbl_\w+|'
                           r'Acpi(GetTable|GetTableByIndex|GetTableHeader|PutTable|InitializeSubsystem|'
                           r'InitializeTables|FindRootPointer|LoadTables|EnableSubsystem|InitializeObjects|'
                           r'EvaluateObject|WalkNamespace|GetSleepTypeData|EnterSleepStatePrep|EnterSleepState|'
                           r'Reset))$', re.M)
READER_SYMBOLS = ['AcpiTablesInitialize', 'AcpiTableFind', 'AcpiTableGetFadt', 'AcpiTableGetRootPointer']


def poison_list(text):
    names = []
    for line in text.splitlines():
        if line.startswith('#pragma GCC poison'):
            names += line.split()[3:]
    return names


def strip_comments(text):
    """Removes C comments, so a comment that names a call is not a call."""
    text = re.sub(r'/\*.*?\*/', ' ', text, flags=re.S)
    return re.sub(r'//[^\n]*', ' ', text)


def call_pattern(names):
    return re.compile(r'\b(' + '|'.join(names) + r')\s*\(')


def read(path, replace):
    return replace.get(path, (ROOT / path).read_text())


def kernel_sources():
    for source in sorted((ROOT / 'kernel').rglob('*')):
        if source.suffix in ('.c', '.h'):
            yield str(source.relative_to(ROOT))


def deviced_sources():
    for source in sorted((ROOT / 'services/deviced').rglob('*')):
        if source.suffix in ('.c', '.h'):
            yield str(source.relative_to(ROOT))


def listed(name, text):
    """Whether a CMake source list names the file (not a longer name)."""
    return re.search(r'(^|\s)' + re.escape(name) + r'(\s|$)', text) is not None


def check_cmake(replace):
    """The kernel links no ACPICA, librt builds none for it, kernel/acpi
    builds only its table files, and the table reader is always built."""
    errors = []
    kernel = read(KERNEL_TOP_CMAKE, replace)
    if re.search(r'target_link_libraries\s*\([^)]*\blibacpi\b', kernel):
        errors.append(f'{KERNEL_TOP_CMAKE} links libacpi')
    if 'if (VALI_BUILD_FEATURE_ACPI)\n    add_subdirectory(acpi)\n    add_subdirectory(firmware)' not in kernel:
        errors.append(f'{KERNEL_TOP_CMAKE} does not build the table reader in every ACPI build')
    libacpi = read(LIBACPI_CMAKE, replace)
    if re.search(r'add_library\s*\(\s*libacpi\s', libacpi) or 'osvalik' in libacpi:
        errors.append(f'{LIBACPI_CMAKE} builds ACPICA with the kernel OS layer')
    acpi = read(KERNEL_ACPI_CMAKE, replace)
    sources = set(re.findall(r'[\w-]+\.c', acpi))
    if sources != set(KERNEL_ACPI_FILES) or 'if (' in acpi:
        errors.append(f'{KERNEL_ACPI_CMAKE} builds {sorted(sources)}, not only {KERNEL_ACPI_FILES}')
    reader = read(READER_CMAKE, replace)
    if not listed('acpi-tables.c', reader) or not listed('acpi-sleep.c', reader) or 'if (' in reader:
        errors.append(f'{READER_CMAKE} does not build the reader without a condition')
    return errors


def check_kernel_sources(replace):
    """No kernel source calls ACPICA's interface or reads its globals. The
    poison header is the one file that names the calls."""
    errors = []
    pattern = call_pattern(acpica_functions())
    for path in kernel_sources():
        if path == KERNEL_HEADER:
            continue
        text = strip_comments(read(path, replace))
        match = pattern.search(text)
        if match:
            errors.append(f'{path} calls ACPICA ({match[1]})')
        match = ACPICA_GLOBALS.search(text)
        if match:
            errors.append(f'{path} reads ACPICA\'s global {match[0]}')
    return errors


def check_poison(replace, directory):
    """The kernel header poisons the AML calls in every build, the kernel
    headers include it, and a call through them does not compile."""
    errors = []
    text = read(KERNEL_HEADER, replace)
    names = poison_list(text)
    for name in sorted(REQUIRED_POISON - set(names)):
        errors.append(f'{KERNEL_HEADER} does not poison {name}')
    if re.search(r'^\s*#\s*if', text.split('#define __VALI_ACPI_NO_AML_H__', 1)[-1], re.M):
        errors.append(f'{KERNEL_HEADER} poisons only under a condition')
    include = Path(directory) / 'include'
    shutil.rmtree(include, ignore_errors=True)
    include.mkdir(parents=True)
    (include / 'acpi_no_aml.h').write_text(text)
    for header, call in (('firmware/acpi/acpi.h', 'AcpiEvaluateObject(NULL, NULL, NULL, NULL)'),
                         ('arch/acpi.h', 'AcpiLoadTables()')):
        if '#include <acpi_no_aml.h>' not in read('kernel/include/' + header, replace):
            errors.append(f'kernel/include/{header} does not include acpi_no_aml.h')
            continue
        source = Path(directory) / 'poison.c'
        source.write_text(f'#include <{header}>\nvoid Test(void) {{ (void){call}; }}\n')
        flags = KERNEL_FLAGS[:2] + ['-I' + str(include)] + KERNEL_FLAGS[2:]
        if subprocess.run(flags + [str(source)], capture_output=True).returncode == 0:
            errors.append(f'kernel/include/{header}: an AML call compiles in the kernel')
    return errors


def acpica_functions():
    """The names of ACPICA's interface: every function acpixf.h and
    acpiosxf.h declare."""
    names = set()
    for path in ACPICA_INTERFACES:
        names.update(re.findall(r'^(Acpi\w+) \(', (ROOT / path).read_text(), re.M))
    return sorted(names)


def included(text):
    return re.findall(r'^\s*#\s*include\s*[<"]([^>"]+)[>"]', text, re.M)


def check_aml_thread(replace):
    """Only firmware/acpi calls ACPICA. Other deviced code includes no
    ACPICA header, and only the plain headers of firmware/acpi (and
    namespace.h in the two files that need it)."""
    errors = []
    pattern = call_pattern(acpica_functions())
    for path in deviced_sources():
        if path.startswith(DEVICED_ACPI_FOLDER):
            continue
        text = read(path, replace)
        match = pattern.search(strip_comments(text))
        if match:
            errors.append(f'{path} calls ACPICA ({match[1]}) outside the AML thread files')
        for header in included(text):
            if header in ACPICA_HEADERS:
                errors.append(f'{path} includes the ACPICA header {header}')
            elif header.startswith('firmware/acpi/'):
                name = 'services/deviced/' + header
                if name == DEVICED_ACPI_FOLDER + 'namespace.h' and path in NAMESPACE_USERS:
                    continue
                if name not in PLAIN_HEADERS:
                    errors.append(f'{path} includes {header}, which holds ACPICA')
    for path in PLAIN_HEADERS:
        for header in included(read(path, replace)):
            # A plain header may include another plain header.
            if (header.startswith('firmware/acpi/') and 'services/deviced/' + header not in PLAIN_HEADERS) or \
                    header in ACPICA_HEADERS:
                errors.append(f'{path} is included outside firmware/acpi but includes {header}')
    return errors


def check_map(path):
    """The symbols of a built kernel: no ACPICA, and the table reader."""
    errors = []
    mapping = Path(path).read_text()
    acpica = sorted({match[1] for match in ACPICA_SYMBOL.finditer(mapping)})
    if acpica:
        errors.append(f'{path}: the kernel links ACPICA: ' + ', '.join(acpica[:10]))
    for name in READER_SYMBOLS:
        if not re.search(r'\s_?' + name + r'$', mapping, re.M):
            errors.append(f'{path}: the kernel does not link {name}')
    return errors


def run_checks(replace, directory):
    return (check_cmake(replace) + check_kernel_sources(replace) + check_poison(replace, directory) +
            check_aml_thread(replace))


# Each mutation weakens one check: (path, text, replacement, reason).
MUTATIONS = [
    ('kernel/acpi/hpet/hpet.c', '    status = AcpiTableFind(ACPI_SIG_HPET, 0, &header);',
     '    status = AcpiGetTable(ACPI_SIG_HPET, 1, (ACPI_TABLE_HEADER**)&header) ? OS_ENOENT : OS_EOK;',
     'the HPET is read through ACPICA\'s table manager'),
    ('kernel/arch/x86/components/timers.c', '        if (osStatus == OS_EOK && (fadt->BootFlags & ACPI_FADT_NO_CMOS_RTC)) {',
     '        if (osStatus == OS_EOK && (AcpiGbl_FADT.BootFlags & ACPI_FADT_NO_CMOS_RTC)) {',
     'the x86 timers read ACPICA\'s FADT'),
    ('kernel/firmware.c', '    status = AcpiTableGetRootPointer(&infoOut->Acpi.RsdpAddress);',
     '    infoOut->Acpi.RsdpAddress = AcpiOsGetRootPointer(); status = OS_EOK;',
     'FirmwareQuery asks ACPICA for the RSDP'),
    ('kernel/firmware.c', '#include <firmware/acpi/acpi.h>\n',
     '#include <firmware/acpi/acpi.h>\nstatic void __Load(void) { (void)AcpiLoadTables(); }\n',
     'a kernel file loads the namespace'),
    (KERNEL_TOP_CMAKE, '    add_subdirectory(acpi)\n    add_subdirectory(firmware)\n', '    add_subdirectory(acpi)\n',
     'the table reader is not built'),
    (KERNEL_TOP_CMAKE, 'target_link_libraries(vali-core libdsk libk librt)',
     'target_link_libraries(vali-core libdsk libk librt libacpi)', 'the kernel links ACPICA'),
    (LIBACPI_CMAKE, 'add_library(libacpi-user\n', 'add_library(libacpi\n    source/common/ahids.c\n)\n'
     'add_library(libacpi-user\n', 'librt builds ACPICA for the kernel'),
    (KERNEL_ACPI_CMAKE, '    madt-flags.c\n', '    madt-flags.c\n    init.c\n', 'kernel/acpi builds a namespace file'),
    (KERNEL_HEADER, '#pragma GCC poison AcpiLoadTables AcpiLoadTable AcpiEnableSubsystem AcpiInitializeObjects\n',
     '', 'the kernel may load tables'),
    (KERNEL_HEADER, '#pragma GCC poison AcpiEvaluateObject AcpiEvaluateObjectTyped',
     '#pragma GCC poison AcpiEvaluateObjectTyped', 'the kernel may evaluate methods'),
    (KERNEL_HEADER, '#define __VALI_ACPI_NO_AML_H__\n', '#define __VALI_ACPI_NO_AML_H__\n#if 0\n',
     'the kernel poisons nothing'),
    ('kernel/include/firmware/acpi/acpi.h', '#include <acpi_no_aml.h>\n', '', 'firmware/acpi/acpi.h does not poison'),
    ('services/deviced/core/shutdown.c', '#include <firmware/acpi/namespace.h>\n',
     '#include <firmware/acpi/namespace.h>\n#include <firmware/acpi/pci.h>\n',
     'the shutdown includes the PCI namespace code'),
    ('services/deviced/bus/acpi/bus.c', '    status = AcpiNamespaceListDevices(&g_acpiBus.Nodes);',
     '    (void)AcpiGetTable(ACPI_SIG_SPCR, 1, NULL);\n    status = AcpiNamespaceListDevices(&g_acpiBus.Nodes);',
     'the bus calls ACPICA outside the AML thread'),
    ('services/deviced/bus/acpi/bus.c', '#include <firmware/acpi/devices.h>\n',
     '#include <firmware/acpi/devices.h>\n#include <firmware/acpi/namespace.h>\n', 'the bus includes ACPICA'),
    ('services/deviced/firmware/acpi/devices.h', '#include <ddk/devices/acpi.h>\n',
     '#include <ddk/devices/acpi.h>\n#include <firmware/acpi/acpica.h>\n', 'the bus list header includes ACPICA'),
    ('services/deviced/bus/pci/discovery-acpi.c', '#include <ddk/acpi.h>\n', '#include <ddk/acpi.h>\n#include <acpi.h>\n',
     'the PCI code includes ACPICA'),
]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation-check', action='store_true')
    parser.add_argument('--map', type=Path, action='append', default=[],
                        help='kernel.map of a build (repeat for several builds)')
    args = parser.parse_args()

    with tempfile.TemporaryDirectory(prefix='vali-acpi-no-aml-') as directory:
        errors = run_checks({}, directory)
        for path in args.map:
            errors += check_map(path)
        if errors:
            raise SystemExit('kernel AML checks failed:\n' + '\n'.join(errors))
        print('no AML in the kernel: CMake, sources, poisoned calls and the AML thread of deviced: PASS', flush=True)
        for path in args.map:
            print(f'kernel map {path}: PASS', flush=True)
        if not args.mutation_check:
            return

        for path, old, new, reason in MUTATIONS:
            original = (ROOT / path).read_text()
            assert original.count(old) == 1, reason
            errors = run_checks({path: original.replace(old, new)}, directory)
            assert errors, 'mutation not caught: ' + reason
            print('Rejected mutation:', reason, flush=True)
        print(f'{len(MUTATIONS)} mutations rejected')


if __name__ == '__main__':
    main()
