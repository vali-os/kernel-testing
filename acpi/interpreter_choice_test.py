#!/usr/bin/env python3
"""Check that a build can only run one AML interpreter.

Each build picks where AML runs with VALI_ACPI_INTERPRETER
(cmake/AcpiInterpreter.cmake, docs/acpi-device-bus-design.md D3). The build
enforces the choice three ways, and this runner checks each of them on both
sides:

1. CMake builds the files that run AML only on their side: the AML files of
   kernel/acpi and kernel/arch/aarch64/acpi/pci-irq.c when the kernel runs
   AML, the namespace files of services/deviced/firmware/acpi when deviced
   runs it.
2. Each of those files stops the compile with #error on the other side. The
   runner compiles every one of them with the other side's definition and
   expects that error. It also scans every kernel source that an AArch64
   build compiles and every deviced source: a file that calls ACPICA to load
   the namespace or run AML must carry the guard.
3. kernel/include/acpi_interpreter.h (included by acpiinterface.h and
   arch/acpi.h) and services/deviced/firmware/acpi/acpica.h poison those
   ACPICA calls on the side that must not make them. The runner compiles a
   call through each header on both sides, and checks that both headers
   poison the same list.

Set CC to the host compiler. --mutation-check removes a guard, a poisoned
name or a CMake condition in a copy of the sources and fails if the checks
do not catch it.
"""
import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
KERNEL_HEADER = 'kernel/include/acpi_interpreter.h'
DEVICED_HEADER = 'services/deviced/firmware/acpi/acpica.h'
KERNEL_CMAKE = 'kernel/acpi/CMakeLists.txt'
ARM64_CMAKE = 'kernel/arch/aarch64/CMakeLists.txt'
DEVICED_CMAKE = 'services/deviced/firmware/acpi/CMakeLists.txt'
KERNEL_DEFINE = '__OSCONFIG_ACPI_INTERPRETER_KERNEL'
DEVICED_DEFINE = '__OSCONFIG_ACPI_INTERPRETER_DEVICED'
KERNEL_GUARD = '#if !defined(' + KERNEL_DEFINE + ')\n#error '
DEVICED_GUARD = '#if !defined(' + DEVICED_DEFINE + ')\n#error '

# The files that run AML on each side, and where CMake lists them.
KERNEL_AML_FILES = ['kernel/acpi/' + name for name in (
    'pci-config.c', 'pci-dma.c', 'pci-roots.c', 'irq.c', 'functions.c', 'handlers.c', 'init.c', 'osl.c',
    'scan.c')] + ['kernel/arch/aarch64/acpi/pci-irq.c']
DEVICED_AML_FILES = ['services/deviced/firmware/acpi/' + name for name in (
    'events.c', 'namespace.c', 'osl.c', 'pci-config.c', 'pci-dma.c', 'pci-roots.c', 'pci-routing.c')]

# Host compiler flags for a syntax check. The kernel files get the kernel's
# environment, the deviced files the userspace one.
CC = os.environ.get('CC', 'clang')
KERNEL_FLAGS = [CC, '-std=c11', '-fsyntax-only', '-DVALI', '-fms-extensions', '-fasm-blocks', '-DKERNELAPI=',
                '-DKERNELABI=', '-DLIBC_KERNEL', '-D__LIBDS_KERNEL__', '-D__OSCONFIG_ACPI_SUPPORT',
                '-U__amd64__', '-D__aarch64__', '-DVALI_ARM64_SMMU']
for directory in ('testing/include', 'kernel/include', 'librt/libos/include', 'librt/libacpi/source/include',
                  'librt/libfdt/include'):
    KERNEL_FLAGS += ['-I' + str(ROOT / directory)]
for directory in ('librt/libds/include', 'librt/libddk/include', 'boot/include'):
    KERNEL_FLAGS += ['-isystem', str(ROOT / directory)]
DEVICED_FLAGS = [CC, '-std=gnu11', '-fsyntax-only', '-D_GNU_SOURCE', '-fms-extensions', '-Wno-microsoft-anon-tag',
                 '-DACPI_LARGE_NAMESPACE_NODE', '-DSERVICEAPI=static inline', '-DSERVICEABI=',
                 '-D__OSCONFIG_ACPI_SUPPORT', '-U__amd64__', '-D__aarch64__']
for directory in ('testing/include', 'librt/libacpi/source/include', 'librt/libacpi/source/include/platform',
                  'librt/libos/include', 'librt/libddk/include', 'services/deviced', 'services/deviced/include'):
    DEVICED_FLAGS += ['-I' + str(ROOT / directory)]


def poison_list(text):
    names = []
    for line in text.splitlines():
        if line.startswith('#pragma GCC poison'):
            names += line.split()[3:]
    return names


def call_pattern(names):
    return re.compile(r'\b(' + '|'.join(names) + r')\s*\(')


def read(path, replace):
    return replace.get(path, (ROOT / path).read_text())


def kernel_sources_for_arm64():
    """Kernel sources an AArch64 build can compile: all but the x86 ones."""
    for source in sorted((ROOT / 'kernel').rglob('*.c')):
        relative = str(source.relative_to(ROOT))
        if relative.startswith('kernel/arch/x86/'):
            continue
        yield relative


def deviced_sources():
    for source in sorted((ROOT / 'services/deviced').rglob('*')):
        if source.suffix in ('.c', '.h'):
            yield str(source.relative_to(ROOT))


def check_lists(replace):
    """Both headers poison the same calls, and every call the old A2 check
    named is among them."""
    errors = []
    kernel = poison_list(read(KERNEL_HEADER, replace))
    deviced = poison_list(read(DEVICED_HEADER, replace))
    if sorted(kernel) != sorted(deviced):
        errors.append(f'poison lists differ: kernel only {sorted(set(kernel) - set(deviced))}, '
                      f'deviced only {sorted(set(deviced) - set(kernel))}')
    required = {'AcpiLoadTables', 'AcpiEnableSubsystem', 'AcpiInitializeObjects', 'AcpiEvaluateObject',
                'AcpiWalkNamespace', 'AcpiGetDevices', 'AcpiInstallAddressSpaceHandler',
                'AcpiOsInstallSystemMemoryHandler', 'AcpiInitialize', 'AcpiDevicesScan'}
    for name in sorted(required - set(kernel)):
        errors.append(f'{KERNEL_HEADER} does not poison {name}')
    for name in sorted(required - set(deviced)):
        errors.append(f'{DEVICED_HEADER} does not poison {name}')
    if f'#if defined({DEVICED_DEFINE})' not in read(KERNEL_HEADER, replace):
        errors.append(f'{KERNEL_HEADER} does not poison in the deviced build')
    if f'#if !defined({DEVICED_DEFINE})' not in read(DEVICED_HEADER, replace):
        errors.append(f'{DEVICED_HEADER} does not poison in the kernel build')
    return errors, kernel


def strip_comments(text):
    """Removes C comments, so a comment that names a call is not a call."""
    text = re.sub(r'/\*.*?\*/', ' ', text, flags=re.S)
    return re.sub(r'//[^\n]*', ' ', text)


def listed(name, text):
    """Whether a CMake source list names the file (not a longer name)."""
    return re.search(r'(^|\s)' + re.escape(name) + r'(\s|$)', text) is not None


def strip_blocks(text, define):
    """Removes the code between '#if defined(<define>)' and its #endif, which
    is only compiled on that define's side."""
    lines = text.splitlines()
    kept = []
    depth = 0
    for line in lines:
        stripped = line.strip()
        if depth == 0:
            if stripped == f'#if defined({define})':
                depth = 1
                continue
            kept.append(line)
            continue
        if stripped.startswith('#if'):
            depth += 1
        elif stripped.startswith('#endif'):
            depth -= 1
    return '\n'.join(kept)


def check_guards(replace, names):
    """Every file that calls a poisoned function carries the guard of its side,
    or makes the call only inside an '#if defined(<side>)' block."""
    errors = []
    pattern = call_pattern(names)
    for path in kernel_sources_for_arm64():
        text = read(path, replace)
        if pattern.search(strip_comments(strip_blocks(text, KERNEL_DEFINE))) and KERNEL_GUARD not in text:
            errors.append(f'{path} calls AML but has no kernel interpreter guard')
    for path in KERNEL_AML_FILES:
        if KERNEL_GUARD not in read(path, replace):
            errors.append(f'{path} has no kernel interpreter guard')
    for path in deviced_sources():
        text = read(path, replace)
        if path == DEVICED_HEADER:
            continue
        if pattern.search(strip_comments(strip_blocks(text, DEVICED_DEFINE))) and DEVICED_GUARD not in text:
            errors.append(f'{path} calls AML but has no deviced interpreter guard')
    for path in DEVICED_AML_FILES:
        if DEVICED_GUARD not in read(path, replace):
            errors.append(f'{path} has no deviced interpreter guard')
    return errors


def check_cmake(replace):
    """The AML files are only listed under their side's condition."""
    errors = []
    kernel = read(KERNEL_CMAKE, replace)
    common, _, interpreter = kernel.partition('set (ACPI_INTERPRETER_SOURCES')
    interpreter = interpreter.split(')', 1)[0]
    for path in KERNEL_AML_FILES[:-1]:
        name = Path(path).name
        if listed(name, common) or not listed(name, interpreter):
            errors.append(f'{KERNEL_CMAKE} does not list {name} only for the kernel interpreter')
    if 'if (VALI_ACPI_INTERPRETER_SELECTED STREQUAL "kernel")\n    add_kernel_library (vali-core-acpi "" ' \
       '${ACPI_TABLE_SOURCES} ${ACPI_INTERPRETER_SOURCES})' not in kernel:
        errors.append(f'{KERNEL_CMAKE} does not build the AML files only for the kernel interpreter')
    arm64 = read(ARM64_CMAKE, replace)
    if arm64.count('acpi/pci-irq.c') != 1 or \
       'if (VALI_ACPI_INTERPRETER_SELECTED STREQUAL "kernel")\n        list(APPEND AARCH64_SOURCES acpi/pci-irq.c)' \
            not in arm64:
        errors.append(f'{ARM64_CMAKE} does not build acpi/pci-irq.c only for the kernel interpreter')
    deviced = read(DEVICED_CMAKE, replace)
    common, _, interpreter = deviced.partition('if (VALI_ACPI_INTERPRETER_SELECTED STREQUAL "deviced")')
    for path in DEVICED_AML_FILES:
        name = Path(path).name
        if listed(name, common) or not listed(name, interpreter):
            errors.append(f'{DEVICED_CMAKE} does not list {name} only for the deviced interpreter')
    return errors


def compile_text(flags, text, suffix, directory, name):
    source = Path(directory) / (name + suffix)
    source.write_text(text)
    return subprocess.run(flags + [str(source)], capture_output=True, text=True)


def absolute_includes(text, path):
    return re.sub(r'#include "([^"]+)"',
                  lambda match: '#include "' + str(((ROOT / path).parent / match[1]).resolve()) + '"', text)


def check_compiles(replace, directory):
    """Each AML file fails with its #error on the other side, and the poison
    stops a call on the wrong side and lets it through on the right one."""
    errors = []
    for path in KERNEL_AML_FILES:
        result = compile_text(KERNEL_FLAGS + ['-D' + DEVICED_DEFINE], absolute_includes(read(path, replace), path),
                              '.c', directory, 'kernel-aml')
        if result.returncode == 0 or 'this build runs the AML interpreter in deviced' not in result.stderr:
            errors.append(f'{path} compiles in a build where deviced runs AML')
    for path in DEVICED_AML_FILES:
        result = compile_text(DEVICED_FLAGS + ['-D' + KERNEL_DEFINE], absolute_includes(read(path, replace), path),
                              '.c', directory, 'deviced-aml')
        if result.returncode == 0 or 'this build runs the AML interpreter in the kernel' not in result.stderr:
            errors.append(f'{path} compiles in a build where the kernel runs AML')

    # The headers are compiled from a copy, so a mutated header is used.
    include = Path(directory) / 'include'
    shutil.rmtree(include, ignore_errors=True)
    (include / 'firmware/acpi').mkdir(parents=True)
    (include / 'acpi_interpreter.h').write_text(read(KERNEL_HEADER, replace))
    (include / 'firmware/acpi/acpica.h').write_text(read(DEVICED_HEADER, replace))
    kernel_call = '#include <acpiinterface.h>\nvoid Test(void) { (void)AcpiEvaluateObject(NULL, NULL, NULL, NULL); }\n'
    arch_call = '#include <arch/acpi.h>\nvoid Test(void) { (void)AcpiLoadTables(); }\n'
    deviced_call = '#include <firmware/acpi/acpica.h>\nvoid Test(void) { (void)AcpiLoadTables(); }\n'
    for name, flags, text in (('acpiinterface.h', KERNEL_FLAGS, kernel_call), ('arch/acpi.h', KERNEL_FLAGS, arch_call)):
        flags = flags[:2] + ['-I' + str(include)] + flags[2:]
        if compile_text(flags + ['-D' + DEVICED_DEFINE], text, '.c', directory, 'poison').returncode == 0:
            errors.append(f'{name}: an AML call compiles in the kernel when deviced runs AML')
        if compile_text(flags + ['-D' + KERNEL_DEFINE], text, '.c', directory, 'poison').returncode != 0:
            errors.append(f'{name}: an AML call does not compile in the kernel when the kernel runs AML')
    flags = DEVICED_FLAGS[:2] + ['-I' + str(include)] + DEVICED_FLAGS[2:]
    if compile_text(flags + ['-D' + KERNEL_DEFINE], deviced_call, '.c', directory, 'poison').returncode == 0:
        errors.append(f'{DEVICED_HEADER}: an AML call compiles in deviced when the kernel runs AML')
    if compile_text(flags + ['-D' + DEVICED_DEFINE], deviced_call, '.c', directory, 'poison').returncode != 0:
        errors.append(f'{DEVICED_HEADER}: an AML call does not compile in deviced when deviced runs AML')
    return errors


def run_checks(replace, directory):
    errors, names = check_lists(replace)
    errors += check_guards(replace, names)
    errors += check_cmake(replace)
    errors += check_compiles(replace, directory)
    return errors


# Each mutation weakens one of the three ways: (path, text, replacement, reason).
MUTATIONS = [
    ('kernel/acpi/init.c', '#if !defined(__OSCONFIG_ACPI_INTERPRETER_KERNEL)\n#error',
     '#if 0\n#error', 'the kernel namespace load has no guard'),
    ('kernel/arch/aarch64/acpi/pci-irq.c', '#if !defined(__OSCONFIG_ACPI_INTERPRETER_KERNEL)\n#error',
     '#if 0\n#error', 'the AArch64 link code has no guard'),
    ('services/deviced/firmware/acpi/namespace.c', '#if !defined(__OSCONFIG_ACPI_INTERPRETER_DEVICED)\n#error',
     '#if 0\n#error', 'the deviced namespace load has no guard'),
    ('services/deviced/firmware/acpi/pci-routing.c', '#if !defined(__OSCONFIG_ACPI_INTERPRETER_DEVICED)\n#error',
     '#if 0\n#error', 'the deviced _PRT code has no guard'),
    (KERNEL_HEADER, '#pragma GCC poison AcpiLoadTables AcpiLoadTable AcpiEnableSubsystem AcpiInitializeObjects\n',
     '', 'the kernel may load tables'),
    (KERNEL_HEADER, '#pragma GCC poison AcpiEvaluateObject AcpiEvaluateObjectTyped',
     '#pragma GCC poison AcpiEvaluateObjectTyped', 'the kernel may evaluate methods'),
    (KERNEL_HEADER, '#if defined(__OSCONFIG_ACPI_INTERPRETER_DEVICED)', '#if 0', 'the kernel poisons nothing'),
    (DEVICED_HEADER, '#pragma GCC poison AcpiLoadTables AcpiLoadTable AcpiEnableSubsystem AcpiInitializeObjects\n',
     '', 'deviced may load tables'),
    (DEVICED_HEADER, '#if !defined(__OSCONFIG_ACPI_INTERPRETER_DEVICED)', '#if 0', 'deviced poisons nothing'),
    ('services/deviced/firmware/acpi/tables.c', '    __ReadTables(info.Acpi.RsdpAddress);\n',
     '    __ReadTables(info.Acpi.RsdpAddress);\n    (void)AcpiLoadTables();\n',
     'the table step loads the namespace'),
    ('kernel/firmware.c', '#include <acpiinterface.h>\n',
     '#include <acpiinterface.h>\nstatic void __Load(void) { (void)AcpiLoadTables(); }\n',
     'a table-only kernel file loads the namespace'),
    (KERNEL_CMAKE, 'if (VALI_ACPI_INTERPRETER_SELECTED STREQUAL "kernel")\n',
     'if (VALI_BUILD_FEATURE_ACPI)\n', 'the kernel builds its AML files in every build'),
    (KERNEL_CMAKE, '    early_init.c\n    madt-flags.c\n', '    early_init.c\n    madt-flags.c\n    init.c\n',
     'the namespace load is a table file'),
    (ARM64_CMAKE, '        acpi/pci-dma.c\n', '        acpi/pci-dma.c\n        acpi/pci-irq.c\n',
     'the AArch64 link code is built in every build'),
    (DEVICED_CMAKE, 'set (DEVICED_ACPI_SOURCES\n    tables.c\n',
     'set (DEVICED_ACPI_SOURCES\n    tables.c\n    namespace.c\n', 'deviced builds its namespace code in every build'),
]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()

    with tempfile.TemporaryDirectory(prefix='vali-acpi-interpreter-') as directory:
        errors = run_checks({}, directory)
        if errors:
            raise SystemExit('one-interpreter checks failed:\n' + '\n'.join(errors))
        print('one AML interpreter per build: CMake lists, guards and poisoned calls: PASS', flush=True)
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
