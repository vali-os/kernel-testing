#!/usr/bin/env python3
"""BCM2711 firmware, receiver model and production interrupt-core tests."""
import argparse
import os
import pathlib
import platform
import struct
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'testing'))
import arm64_modules

BACKEND = arm64_modules.source('board-rpi-interrupts', 'bcm2711-msi.c')

# The undo of a failed start: name, text before, text after.
MUTATIONS = [
    ('a failed unregister is ignored', '    if (undoStatus != OS_EOK) {', '    if (0) {'),
    ('the context is freed after a failed unregister',
     'route.ParentInterrupt, undoStatus);\n        return status;\n', 'route.ParentInterrupt, undoStatus);\n'),
    ('the result of the unregister hides why the start failed',
     'route.ParentInterrupt, undoStatus);\n        return status;\n',
     'route.ParentInterrupt, undoStatus);\n        return undoStatus;\n'),
    ('the parent stays reserved after a failed start',
     '    undoStatus = InterruptUnregister(controller->ParentId);\n', '    undoStatus = OS_EOK;\n'),
    ('a failed mapping is not logged',
     '        ERROR("BCM2711 MSI %s: refused, registers at 0x%llx can\'t be mapped",\n'
     '              route.Host->Name, route.RegisterBase);\n', ''),
]


def fixture(mode):
    strings, data = bytearray(), bytearray()

    def cells(*values):
        return struct.pack('>' + 'I' * len(values), *values)

    def begin(name):
        data.extend(cells(1) + name.encode() + b'\0')
        data.extend(bytes(-len(data) % 4))

    def end():
        data.extend(cells(2))

    def prop(name, value):
        data.extend(cells(3, len(value), len(strings)) + value)
        data.extend(bytes(-len(data) % 4))
        strings.extend(name.encode() + b'\0')

    begin('')
    prop('#address-cells', cells(2))
    prop('#size-cells', cells(2))
    prop('interrupt-parent', cells(1))
    begin('gic')
    prop('compatible', b'arm,gic-400\0')
    prop('phandle', cells(1))
    prop('#interrupt-cells', cells(3))
    prop('interrupt-controller', b'')
    end()
    begin('scb')
    prop('#address-cells', cells(2))
    prop('#size-cells', cells(1))
    prop('ranges', cells(0, 0x7c000000, 0, 0xfc000000, 0x03800000))
    if mode == 'disabled-bus':
        prop('status', b'disabled\0')
    for index in range(2 if mode == 'duplicate-host' else 1):
        begin('pcie@' + str(index))
        prop('compatible', b'brcm,bcm2711-pcie\0')
        prop('phandle', cells(2 + index))
        prop('reg', cells(0, 0x7d500001 if mode == 'unaligned' else 0x7d500000,
                          0x100 if mode == 'short-reg' else 0x9310))
        if mode == 'disabled-host':
            prop('status', b'disabled\0')
        if mode != 'missing-parent':
            prop('msi-parent', cells(1 if mode == 'external-parent' else 2 + index) +
                 (cells(0) if mode == 'parent-args' else b''))
        if mode != 'missing-marker':
            prop('msi-controller', cells(0) if mode == 'bad-marker' else b'')
        prop('#msi-cells', b'' if mode == 'bad-cells' else cells(1 if mode == 'msi-cells' else 0))
        names = b'pcie\0msi\0'
        if mode == 'duplicate-name':
            names = b'msi\0msi\0'
        if mode == 'unterminated-name':
            names = b'pcie\0msi'
        if mode == 'reordered':
            names = b'msi\0pcie\0'
        if mode != 'missing-name':
            prop('interrupt-names', names)
        irq = cells(1 if mode == 'ppi' else 0, 988 if mode == 'overflow' else 148,
                    1 if mode == 'edge' else 4)
        normal = cells(0, 147, 4)
        if mode == 'extended':
            prop('interrupts-extended', cells(1) + normal + cells(1) + irq)
        elif mode == 'reordered':
            prop('interrupts', irq + normal)
        else:
            interrupts = normal + irq
            prop('interrupts', interrupts[:-4] if mode == 'short-interrupts' else interrupts)
        end()
    end()
    end()
    data.extend(cells(9))
    offset = 56 + len(data)
    return cells(0xd00dfeed, offset + len(strings), 56, offset, 40, 17, 16, 0,
                 len(strings), len(data)) + bytes(16) + data + strings


def host_defaults():
    # Windows hosts use the ValiCC install in the home folder and build an
    # ARM64 MSVC executable. Other hosts use VALI_CLANG, or the standard Vali
    # compiler install, and build for the host's own Linux ABI.
    if os.name == 'nt':
        return str(pathlib.Path.home() / 'ValiCC/bin/clang.exe'), 'aarch64-pc-windows-msvc'
    return (os.environ.get('VALI_CLANG', '/usr/local/valicc/bin/clang'),
            platform.machine() + '-linux-gnu')


def main():
    compiler, target = host_defaults()
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--compiler', default=compiler)
    parser.add_argument('--target', default=target)
    parser.add_argument('--asan', action='store_true')
    parser.add_argument('--mutation-check', action='store_true')
    parser.add_argument('--output', type=pathlib.Path, default=ROOT / 'build/interrupt-tests/bcm2711-msi')
    args = parser.parse_args()
    output = args.output
    output.mkdir(parents=True, exist_ok=True)
    binary = output / 'bcm2711-msi-test.exe'
    command = [args.compiler, '--target=' + args.target, '-std=c11',
               '-fms-extensions', '-DMOLLENOS',
               '-DKERNELAPI=', '-DKERNELABI=', '-DSERVICEAPI=', '-DSERVICEABI=',
               '-D__time64_t=int64_t', '-DNDEBUG', '-Wno-macro-redefined',
               '-ffunction-sections', '-fdata-sections']
    if 'windows' in args.target:
        command += ['-DINTERRUPT_WINDOWS_HOST_TEST', '-fuse-ld=lld', '-Wl,/opt:ref', '-llegacy_stdio_definitions']
    else:
        command += ['-Wl,--gc-sections']
    if args.asan:
        command += ['-fsanitize=address', '-g']
    for include in ['kernel/include', 'kernel/interrupts/resources/include',
                    'kernel/interrupts/controller/include', 'kernel/interrupts/bus_handler/include',
                    'kernel/interrupts/core/include', 'kernel/interrupts/core',
                    'kernel/interrupts/controller', 'kernel/interrupts/group',
                    'boot/include', 'librt/libc/include', 'librt/libos/include',
                    'librt/libddk/system/include', 'librt/libds/include', 'librt/libgracht/include',
                    'librt/libacpi/source/include', 'librt/libfdt/include']:
        command += ['-I', str(ROOT / include)]
    command += arm64_modules.include_flags()
    for source in ['testing/arm64-kernel/bcm2711_msi_test.c', 'testing/interrupt_host_windows.c',
                   arm64_modules.source('board-rpi-interrupts', 'bcm2711-msi-firmware.c'),
                   arm64_modules.source('firmware-devicetree', 'gic-interrupt.c'),
                   'kernel/firmware/devicetree/tree.c',
                   'kernel/firmware/devicetree/resources.c', 'librt/libfdt/parser.c']:
        command.append(str(ROOT / source))
    subprocess.run(command + ['-o', str(binary)], check=True)
    cases = {mode: (0, 1) for mode in ['valid', 'reordered', 'extended']}
    for mode in ['disabled-bus', 'disabled-host', 'missing-parent', 'external-parent', 'msi-cells']:
        cases[mode] = (0, 0)
    for mode in ['duplicate-host', 'unaligned', 'short-reg', 'parent-args', 'missing-marker',
                 'bad-marker', 'bad-cells', 'duplicate-name', 'unterminated-name',
                 'missing-name', 'ppi', 'overflow', 'edge', 'short-interrupts']:
        cases[mode] = (4, 0)
    for mode, (status, domains) in cases.items():
        path = output / (mode + '.dtb')
        path.write_bytes(fixture(mode))
        subprocess.run([str(binary), str(path), str(status), str(domains)], check=True)
    for name, domains in [('bcm2711-rpi-4-b.dtb', 1), ('bcm2712-rpi-5-b.dtb', 0)]:
        subprocess.run([str(binary), str(ROOT / 'boot/rpi/firmware' / name), '0', str(domains)], check=True)
    print(f'BCM2711 MSI: {len(cases)} synthetic cases and both bundled Pi trees passed')
    if args.mutation_check:
        check_mutations(command, output)


def check_mutations(command, output):
    """Builds the test with each mutated copy of the backend. The tree with a receiver
    must fail."""
    original = (ROOT / BACKEND).read_text()
    header = (ROOT / BACKEND).with_name('bcm2711-msi.h').as_posix()
    mutant = output / 'bcm2711-msi-mutant.c'
    binary = output / 'bcm2711-msi-mutant.exe'
    for name, before, after in MUTATIONS:
        if original.count(before) != 1:
            raise SystemExit(f'mutation anchor missing or not unique: {name}')
        mutant.write_text(original.replace(before, after).replace('"bcm2711-msi.h"', f'"{header}"'))
        subprocess.run(command + [f'-DBCM2711_MSI_SOURCE="{mutant.resolve().as_posix()}"', '-o', str(binary)], check=True)
        result = subprocess.run([str(binary), str(output / 'valid.dtb'), '0', '1'], capture_output=True, text=True)
        if result.returncode == 0:
            raise SystemExit(f'Mutation was not detected: {name}')
        print(f'Rejected mutation: {name} ({(result.stdout + result.stderr).strip()})', flush=True)
    print(f'BCM2711 MSI: all {len(MUTATIONS)} mutations rejected')


if __name__ == '__main__':
    main()
