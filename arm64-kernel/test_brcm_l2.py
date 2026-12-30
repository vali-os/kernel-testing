#!/usr/bin/env python3
"""Broadcom L2 interrupt controllers: device tree reader, start, parent handler
flows and the production interrupt core, against a register model.

Builds testing/arm64-kernel/brcm_l2_test.c with the production
kernel/arch/aarch64/rpi/brcm-l2.c and brcm-l2-firmware.c and runs it on
synthetic trees and on the bundled Raspberry Pi 4 and Compute Module 5 trees.
With --mutation-check every mutation of the backend must make a case fail.
"""
import argparse
import os
import pathlib
import platform
import shutil
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'testing'))
import arm64_modules

FIRMWARE = ROOT / 'boot/rpi/firmware'
BACKEND = arm64_modules.source('board-rpi-interrupts', 'brcm-l2.c')
READER = arm64_modules.source('board-rpi-interrupts', 'brcm-l2-firmware.c')


def l2(name, address, compatibles, spi, trigger=4, phandle=None, length=0x30, extra=''):
    """One L2 node on the /soc bus. trigger 4 is level high, 1 rising edge."""
    names = ', '.join(f'"{compatible}"' for compatible in compatibles)
    handle = f'phandle = <{phandle}>;' if phandle is not None else ''
    return (f'{name}@{address:x} {{ compatible = {names}; reg = <0x{address:x} 0x{length:x}>; '
            f'interrupts = <0 {spi} {trigger}>; interrupt-controller; #interrupt-cells = <1>; '
            f'{handle} {extra} }};\n')


def tree(nodes, extra_bus=''):
    """A tree with a GIC and a /soc bus that maps bus address 0 to CPU
    address 0x10_0000_0000, as the BCM2712 trees do."""
    return ('/dts-v1/;\n/ {\n #address-cells = <2>; #size-cells = <2>; interrupt-parent = <1>;\n'
            ' gic@ff841000 { compatible = "arm,gic-400"; reg = <0 0xff841000 0 0x1000>;'
            ' #interrupt-cells = <3>; interrupt-controller; phandle = <1>; };\n'
            ' soc { compatible = "simple-bus"; #address-cells = <1>; #size-cells = <1>;'
            ' ranges = <0x0 0x10 0x0 0x80000000>;\n' + nodes + ' };\n' + extra_bus + '};\n')


def controller(phandle, address, parent, trigger, layout, flow, outcome='start', lines=None):
    """lines is the set of lines the controller has, 32 lines when None."""
    text = f'{phandle}:{address:#x}:{parent}:{trigger}:{layout}:{flow}:{outcome}'
    return text if lines is None else text + f':{lines:#x}'


def synthetic_cases():
    """Each case: name, DTS text, mode, refused nodes that warn, controllers."""
    cases = []
    bcm2711 = ['brcm,bcm2711-l2-intc', 'brcm,l2-intc']
    # The controller that does not mask comes first: it is refused, and the
    # next controller gets its slots.
    nodes = l2('stuck', 0x7d607000, ['brcm,l2-intc'], 102, phandle=20, length=0x18)
    nodes += l2('disp', 0x7c502000, bcm2711, 97, phandle=10)
    nodes += l2('cpu', 0x7d503000, ['brcm,l2-intc'], 238, phandle=11, length=0x18)
    nodes += l2('bsc', 0x7d508380, ['brcm,bcm7271-l2-intc'], 242, phandle=12, length=0x10)
    nodes += l2('hif', 0x7d600000, ['brcm,hif-spi-l2-intc'], 100, trigger=1, phandle=13, length=0x18)
    nodes += l2('aux', 0x7d601000, ['brcm,upg-aux-aon-l2-intc'], 101, phandle=14, length=0x18)
    # The specific name decides, also when it is listed second.
    nodes += l2('reversed', 0x7d609000, ['brcm,l2-intc', 'brcm,bcm2711-l2-intc'], 103, trigger=1, phandle=15)
    # Left alone without a warning: a disabled controller and a node that is
    # not an L2 controller.
    nodes += l2('disabled', 0x7d602000, bcm2711, 104, phandle=16, extra='status = "disabled";')
    nodes += l2('other', 0x7d603000, ['brcm,bcm2835-gpio'], 105, phandle=17)
    # Refused with one warning each, as is the controller that does not mask.
    nodes += l2('nophandle', 0x7d604000, ['brcm,l2-intc'], 106, length=0x18)
    nodes += l2('levellow', 0x7d605000, ['brcm,l2-intc'], 107, trigger=8, phandle=18, length=0x18)
    nodes += l2('short', 0x7d606000, ['brcm,bcm7271-l2-intc'], 108, phandle=19, length=0x0c)
    nodes += l2('unaligned', 0x7d608002, ['brcm,l2-intc'], 109, phandle=21, length=0x18)
    # A parent on another controller with GIC-shaped cells.
    nodes += ('intc@7d613000 { compatible = "vendor,intc"; reg = <0x7d613000 0x100>;'
              ' interrupt-controller; #interrupt-cells = <3>; phandle = <25>; };\n')
    nodes += ('chained@7d610000 { compatible = "brcm,l2-intc"; reg = <0x7d610000 0x18>; interrupt-parent = <25>;'
              ' interrupts = <0 9 4>; interrupt-controller; #interrupt-cells = <1>; phandle = <22>; };\n')
    nodes += ('private@7d611000 { compatible = "brcm,l2-intc"; reg = <0x7d611000 0x18>;'
              ' interrupts = <1 9 4>; interrupt-controller; #interrupt-cells = <1>; phandle = <23>; };\n')
    # A controller under a disabled bus is left alone too.
    hidden = (' hidden { compatible = "simple-bus"; #address-cells = <1>; #size-cells = <1>;'
              ' ranges = <0x0 0x10 0x0 0x80000000>; status = "disabled";\n' +
              l2('behind', 0x7d612000, bcm2711, 110, phandle=24) + ' };\n')
    cases.append(('mixed', tree(nodes, hidden), 'tree', 7, [
        controller(20, 0x107d607000, 134, 'level', 'edge', 'edge', 'stuck'),
        controller(10, 0x107c502000, 129, 'level', 'edge', 'level'),
        controller(11, 0x107d503000, 270, 'level', 'edge', 'edge'),
        controller(12, 0x107d508380, 274, 'level', 'level', 'level'),
        controller(13, 0x107d600000, 132, 'edge', 'edge', 'edge'),
        controller(14, 0x107d601000, 133, 'level', 'edge', 'edge'),
        controller(15, 0x107d609000, 135, 'edge', 'edge', 'level'),
    ]))
    # Seven controllers fill the slots. The eighth is refused with one line
    # and never touched.
    nodes = ''
    expected = []
    for index in range(8):
        address = 0x7d700000 + index * 0x1000
        nodes += l2(f'l2-{index}', address, ['brcm,bcm7271-l2-intc'], 120 + index, phandle=30 + index, length=0x10)
        expected.append(controller(30 + index, 0x1000000000 + address, 152 + index, 'level', 'level', 'level',
                                   'start' if index < 7 else 'full'))
    cases.append(('eight', tree(nodes), 'tree', 1, expected))
    # Controllers with fewer than 32 lines, as on the boards of 2026-12-19:
    # 12 lines (edge layout, level flow), 2 lines (level layout), 1 line,
    # and a controller where no line takes the mask, which is refused.
    nodes = l2('twelve', 0x7c502000, bcm2711, 97, phandle=10)
    nodes += l2('two', 0x7d508400, ['brcm,bcm7271-l2-intc'], 244, phandle=11, length=0x10)
    nodes += l2('one', 0x7d600000, ['brcm,l2-intc'], 100, trigger=1, phandle=12, length=0x18)
    nodes += l2('none', 0x7d601000, ['brcm,l2-intc'], 101, phandle=13, length=0x18)
    nodes += l2('all', 0x7d503000, ['brcm,l2-intc'], 238, phandle=14, length=0x18)
    cases.append(('partial', tree(nodes), 'tree', 1, [
        controller(10, 0x107c502000, 129, 'level', 'edge', 'level', lines=0xfff),
        controller(11, 0x107d508400, 276, 'level', 'level', 'level', lines=0x3),
        controller(12, 0x107d600000, 132, 'edge', 'edge', 'edge', lines=0x1),
        controller(13, 0x107d601000, 133, 'level', 'edge', 'edge', 'stuck'),
        controller(14, 0x107d503000, 270, 'level', 'edge', 'edge'),
    ]))
    # Each step of the start fails once.
    cases.append(('failures', tree(l2('disp', 0x7c502000, bcm2711, 97, phandle=10)), 'failures', 0, [
        controller(10, 0x107c502000, 129, 'level', 'edge', 'level'),
    ]))
    return cases


def board_cases(output):
    """The bundled trees, and copies with the disabled L2 nodes enabled."""
    pi4 = FIRMWARE / 'bcm2711-rpi-4-b.dtb'
    cm5 = FIRMWARE / 'bcm2712-rpi-cm5-cm5io.dtb'
    pi4_aon = output / 'pi4-aon-okay.dtb'
    shutil.copyfile(pi4, pi4_aon)
    subprocess.run(['fdtput', '-t', 's', str(pi4_aon), '/soc/interrupt-controller@7ef00100',
                    'status', 'okay'], check=True)
    cm5_display = output / 'cm5-display-okay.dtb'
    shutil.copyfile(cm5, cm5_display)
    for path in ['/soc@107c000000/interrupt-controller@7c502000', '/soc@107c000000/interrupt-controller@7d510600']:
        subprocess.run(['fdtput', '-t', 's', str(cm5_display), path, 'status', 'okay'], check=True)
    # Tree order on the CM5: aon_intr, disp_intr, bsc_irq, main_irq, cpu_l2_irq.
    # The line sets are the mask status the boards read on 2026-12-19 after
    # every line was masked.
    cm5_always = [
        controller(0x11, 0x107d508380, 274, 'level', 'level', 'level', lines=0xf),
        controller(0x1e, 0x107d508400, 276, 'level', 'level', 'level', lines=0x3),
        controller(0x59, 0x107d503000, 270, 'level', 'edge', 'edge'),
    ]
    return [
        ('pi4', pi4, []),
        ('pi4-aon-okay', pi4_aon, [controller(0x2c, 0xfef00100, 128, 'edge', 'edge', 'level', lines=0xfff)]),
        ('cm5', cm5, cm5_always),
        ('cm5-display-okay', cm5_display, [
            controller(0x13, 0x107d510600, 271, 'level', 'edge', 'level', lines=0xffff),
            controller(0x0f, 0x107c502000, 129, 'level', 'edge', 'level', lines=0x7fffff),
        ] + cm5_always),
    ]


# Each mutation: name, source file, text before, text after. Every one must
# make at least one case fail.
MUTATIONS = [
    ('no-mask-all', BACKEND,
     '    __BrcmL2Write(controller, controller->Layout->MaskSet, BRCM_L2_ALL_LINES);\n', ''),
    ('no-clear-all', BACKEND,
     '        __BrcmL2Write(controller, controller->Layout->Clear, BRCM_L2_ALL_LINES);\n', ''),
    ('no-mask-readback', BACKEND, '    if (mask == 0) {', '    if (0) {'),
    ('all-lines-required', BACKEND, '    if (mask == 0) {', '    if (mask != BRCM_L2_ALL_LINES) {'),
    ('lines-not-kept', BACKEND, '    controller->PresentLines = mask;', '    controller->PresentLines = BRCM_L2_ALL_LINES;'),
    ('lines-taken-before-mask-write', BACKEND,
     '    controller->PresentLines = mask;', '    controller->PresentLines = *firmwareMaskOut;'),
    ('resolve-ignores-lines', BACKEND, '    if (!(controller->PresentLines & (1U << controllerLine))) {', '    if (0) {'),
    ('handler-ignores-lines', BACKEND,
     '    pending = status & ~mask & controller->PresentLines;', '    pending = status & ~mask;'),
    ('edge-mask-set-is-mask-clear', BACKEND,
     '        .MaskSet = BRCM_L2_EDGE_MASK_SET,', '        .MaskSet = BRCM_L2_EDGE_MASK_CLEAR,'),
    ('edge-mask-clear-is-mask-set', BACKEND,
     '        .MaskClear = BRCM_L2_EDGE_MASK_CLEAR,', '        .MaskClear = BRCM_L2_EDGE_MASK_SET,'),
    ('level-layout-has-clear', BACKEND,
     '        .Clear = __BRCM_L2_NO_REGISTER,', '        .Clear = BRCM_L2_EDGE_CLEAR,'),
    ('level-mask-status-at-edge-offset', BACKEND,
     '        .MaskStatus = BRCM_L2_LEVEL_MASK_STATUS,', '        .MaskStatus = BRCM_L2_EDGE_MASK_STATUS,'),
    ('handler-ignores-mask', BACKEND,
     '    pending = status & ~mask & controller->PresentLines;', '    pending = status & controller->PresentLines;'),
    ('edge-runs-before-clear', BACKEND,
     '    __BrcmL2Write(controller, controller->Layout->Clear, 1U << line);\n'
     '    InterruptHandleDirect(controller->FirstSlot + line);',
     '    InterruptHandleDirect(controller->FirstSlot + line);\n'
     '    __BrcmL2Write(controller, controller->Layout->Clear, 1U << line);'),
    ('level-no-mask-before-run', BACKEND,
     '    __BrcmL2Write(controller, controller->Layout->MaskSet, bit);\n'
     '    if (controller->Layout->Clear != __BRCM_L2_NO_REGISTER) {',
     '    if (controller->Layout->Clear != __BRCM_L2_NO_REGISTER) {'),
    ('level-no-clear', BACKEND,
     '    if (controller->Layout->Clear != __BRCM_L2_NO_REGISTER) {\n'
     '        __BrcmL2Write(controller, controller->Layout->Clear, bit);',
     '    if (0) {\n'
     '        __BrcmL2Write(controller, controller->Layout->Clear, bit);'),
    ('level-unmask-always', BACKEND, '    if (controller->EnabledLines & bit) {', '    if (1) {'),
    ('lock-held-while-handlers-run', BACKEND,
     '    InterruptHandleDirect(controller->FirstSlot + line);\n\n    SpinlockAcquireIrq(&controller->Lock);\n',
     '    SpinlockAcquireIrq(&controller->Lock);\n    InterruptHandleDirect(controller->FirstSlot + line);\n\n'),
    ('enable-not-recorded', BACKEND, '        controller->EnabledLines |= bit;', '        ;'),
    ('disable-not-recorded', BACKEND, '        controller->EnabledLines &= ~bit;', '        ;'),
    ('resolve-ignores-line', BACKEND,
     '    *tableIndexOut = controller->FirstSlot + (uint32_t)controllerLine;', '    *tableIndexOut = controller->FirstSlot;'),
    ('enable-uses-system-line', BACKEND, 'line = resource->ControllerLine;\n    uint32_t                   bit;',
     'line = resource->Line;\n    uint32_t                   bit;'),
    ('release-uses-system-line', BACKEND, 'line = resource->ControllerLine;\n\n', 'line = resource->Line;\n\n'),
    ('lines-named-by-system-line', BACKEND, '    .Resolve = __BrcmL2Resolve,\n', ''),
    ('empty-log-no-limit', BACKEND, '    if (count > __BRCM_L2_EMPTY_LOG_LIMIT) {', '    if (0) {'),
    ('parent-shared', BACKEND,
     'INTERRUPT_KERNEL | INTERRUPT_EXCLUSIVE, &controller->ParentId', 'INTERRUPT_KERNEL, &controller->ParentId'),
    ('parent-left-disabled', BACKEND, '    status = InterruptSetEnabled(controller->ParentId, 1);',
     '    status = OS_EOK;'),
    ('no-rollback-after-cascade-failure', BACKEND, '        goto disable;', '        return status;'),
    ('eighth-started', BACKEND, '        if (started == BRCM_L2_CONTROLLER_COUNT) {', '        if (0) {'),
    ('same-slots-for-all', BACKEND,
     'INTERRUPT_CASCADE_BASE + started * BRCM_L2_LINE_COUNT', 'INTERRUPT_CASCADE_BASE'),
    ('refused-keeps-slots', BACKEND,
     '        if (status == OS_EOK) {\n            started++;\n        }', '        started++;'),
    ('disabled-node-started', READER,
     '    if (compatible == NULL || !DeviceTreeIsEnabled(node)) {', '    if (compatible == NULL) {'),
    ('bcm2711-after-l2-intc', READER,
     '    { "brcm,bcm2711-l2-intc",     Arm64BrcmL2LayoutEdge,  Arm64BrcmL2FlowLevel },\n'
     '    { "brcm,bcm7271-l2-intc",     Arm64BrcmL2LayoutLevel, Arm64BrcmL2FlowLevel },\n'
     '    { "brcm,l2-intc",             Arm64BrcmL2LayoutEdge,  Arm64BrcmL2FlowEdge },\n',
     '    { "brcm,bcm7271-l2-intc",     Arm64BrcmL2LayoutLevel, Arm64BrcmL2FlowLevel },\n'
     '    { "brcm,l2-intc",             Arm64BrcmL2LayoutEdge,  Arm64BrcmL2FlowEdge },\n'
     '    { "brcm,bcm2711-l2-intc",     Arm64BrcmL2LayoutEdge,  Arm64BrcmL2FlowLevel },\n'),
    ('bcm2711-edge-flow', READER,
     '    { "brcm,bcm2711-l2-intc",     Arm64BrcmL2LayoutEdge,  Arm64BrcmL2FlowLevel },',
     '    { "brcm,bcm2711-l2-intc",     Arm64BrcmL2LayoutEdge,  Arm64BrcmL2FlowEdge },'),
    ('parent-trigger-ignored', READER,
     '        description->ParentFlags |= INTERRUPT_ACPICONFORM_TRIGGERMODE;', '        ;'),
    ('no-phandle-accepted', READER, '    if (node->Phandle == 0) {', '    if (0) {'),
    ('short-registers-accepted', READER, '    if (length < needed ||', '    if (0 ||'),
    ('parent-on-any-controller', READER, '    if (reference.Node != gic) {', '    if (0) {'),
]


def host_defaults():
    # Windows hosts use the ValiCC install in the home folder and build an
    # ARM64 MSVC executable. Other hosts use VALI_CLANG, or the standard Vali
    # compiler install, and build for the host's own Linux ABI.
    if os.name == 'nt':
        return str(pathlib.Path.home() / 'ValiCC/bin/clang.exe'), 'aarch64-pc-windows-msvc'
    return (os.environ.get('VALI_CLANG', '/usr/local/valicc/bin/clang'),
            platform.machine() + '-linux-gnu')


def compile_test(args, binary, backend=None, reader=None):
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
    if backend is not None:
        # A mutated copy lives outside the source tree. Its relative includes
        # are found through the directory of the real file.
        command += [f'-DBRCM_L2_SOURCE="{backend}"', '-I', str((ROOT / BACKEND).parent)]
    command += [str(ROOT / 'testing/arm64-kernel/brcm_l2_test.c'), str(ROOT / 'testing/interrupt_host_windows.c'),
                str(reader if reader is not None else ROOT / READER),
                arm64_modules.source('firmware-devicetree', 'gic-interrupt.c', absolute=True),
                str(ROOT / 'kernel/firmware/devicetree/tree.c'),
                str(ROOT / 'kernel/firmware/devicetree/resources.c'), str(ROOT / 'librt/libfdt/parser.c')]
    if reader is not None:
        command += ['-I', str((ROOT / READER).parent)]
    subprocess.run(command + ['-o', str(binary)], check=True)


def run_cases(binary, cases, capture):
    """Runs every case. Returns the name of the first failing case, or None."""
    for name, dtb, mode, warnings, controllers in cases:
        try:
            result = subprocess.run([str(binary), str(dtb), mode, str(warnings), *controllers],
                                    capture_output=capture, timeout=20)
        except subprocess.TimeoutExpired:
            return name
        if result.returncode != 0:
            if not capture:
                raise SystemExit(f'case {name} failed with exit code {result.returncode}')
            return name
    return None


def main():
    compiler, target = host_defaults()
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--compiler', default=compiler)
    parser.add_argument('--target', default=target)
    parser.add_argument('--asan', action='store_true')
    parser.add_argument('--mutation-check', action='store_true')
    parser.add_argument('--output', type=pathlib.Path, default=ROOT / 'build/interrupt-tests/brcm-l2')
    args = parser.parse_args()
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)

    cases = []
    for name, source, mode, warnings, controllers in synthetic_cases():
        dts, dtb = output / (name + '.dts'), output / (name + '.dtb')
        dts.write_text(source)
        subprocess.run(['dtc', '-q', '-I', 'dts', '-O', 'dtb', '-o', str(dtb), str(dts)], check=True)
        cases.append((name, dtb, mode, warnings, controllers))
    for name, dtb, controllers in board_cases(output):
        cases.append((name, dtb, 'tree', 0, controllers))

    binary = output / 'brcm-l2-test.exe'
    compile_test(args, binary)
    run_cases(binary, cases, capture=False)
    print(f'BRCM L2: {len(cases)} cases passed (synthetic trees, bundled Pi 4 and CM5 trees, '
          'and both with their disabled L2 nodes enabled)', flush=True)

    if not args.mutation_check:
        return
    mutations = output / 'mutations'
    mutations.mkdir(exist_ok=True)
    for name, source, before, after in MUTATIONS:
        content = (ROOT / source).read_text()
        if content.count(before) != 1:
            raise SystemExit(f'mutation anchor missing or not unique: {name}')
        mutant = mutations / (name + '-' + pathlib.Path(source).name)
        mutant.write_text(content.replace(before, after))
        target_binary = mutations / (name + '.exe')
        if source == BACKEND:
            compile_test(args, target_binary, backend=mutant)
        else:
            compile_test(args, target_binary, reader=mutant)
        failed = run_cases(target_binary, cases, capture=True)
        if failed is None:
            raise SystemExit(f'Mutation survived: {name}')
        print(f'Rejected mutation: {name} (case {failed})', flush=True)
    print(f'BRCM L2: all {len(MUTATIONS)} mutations rejected')


if __name__ == '__main__':
    main()
