#!/usr/bin/env python3
"""Run the production ARM64 ACPI readers on a directory of firmware tables.

Each file in the directory must hold one whole ACPI table, header included.
Tables are found by their signature, so both a Windows/Linux table dump
("apic.dat") and a QEMU capture from testing/virtio_boot.py ("APIC-1.bin")
work. The tool prints what the kernel would take from each table, and exits
with status 1 if a table the boot path needs is refused.
"""
import argparse
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
SOURCES = ['testing/acpi/firmware_tables.c',
           'kernel/arch/aarch64/acpi/platform.c', 'kernel/arch/aarch64/acpi/tables.c',
           'kernel/arch/aarch64/acpi/madt.c', 'kernel/arch/aarch64/acpi/gtdt.c',
           'kernel/arch/aarch64/acpi/fadt.c', 'kernel/arch/aarch64/acpi/spcr.c',
           'kernel/arch/aarch64/acpi/iort.c', 'kernel/arch/aarch64/acpi/iort-catalogue.c',
           'kernel/arch/aarch64/acpi/iort-dma.c', 'kernel/arch/aarch64/acpi/iort-msi.c',
           'kernel/arch/aarch64/smmu/discovery.c', 'kernel/arch/aarch64/smmu/iort.c',
           'kernel/utils/acpi_path.c']


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('tables', type=Path, help='Directory with one ACPI table per file')
    parser.add_argument('--boot-mpidr', help='MPIDR of the boot CPU (default: first enabled GICC entry)')
    parser.add_argument('--geni-console', action='store_true',
                        help='Build the readers as with VALI_ARM64_GENI_CONSOLE=ON')
    args = parser.parse_args()
    flags = [os.environ.get('CC', 'clang'), '-std=c11', '-DVALI', '-fms-extensions', '-fasm-blocks',
             '-DKERNELAPI=', '-DKERNELABI=', '-DSERVICEAPI=static inline', '-DSERVICEABI=',
             '-DLIBC_KERNEL', '-D__LIBDS_KERNEL__', '-DTEST_ARM64', '-U__amd64__', '-D__aarch64__',
             '-DPRIuIN="zu"', '-DPRIiIN="zi"', '-DPRIxIN="zx"', '-Wall', '-Wextra', '-Werror',
             '-Wno-unused-function', '-Wno-unused-parameter',
             '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-g']
    if args.geni_console:
        flags.append('-DVALI_ARM64_GENI_CONSOLE')
    for directory in ['testing/include', 'kernel/include', 'librt/libos/include',
                      'librt/libacpi/source/include', 'librt/libfdt/include']:
        flags += ['-I' + str(ROOT / directory)]
    for directory in ['librt/libds/include', 'librt/libddk/include', 'boot/include']:
        flags += ['-isystem', str(ROOT / directory)]
    with tempfile.TemporaryDirectory(prefix='vali-firmware-tables-') as temporary:
        binary = Path(temporary) / 'firmware-tables'
        subprocess.run(flags + [str(ROOT / source) for source in SOURCES] + ['-o', str(binary)], check=True)
        command = [str(binary), str(args.tables.resolve())] + ([args.boot_mpidr] if args.boot_mpidr else [])
        result = subprocess.run(command, env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0'})
    return result.returncode


if __name__ == '__main__':
    sys.exit(main())
