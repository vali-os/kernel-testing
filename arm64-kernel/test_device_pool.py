#!/usr/bin/env python3
"""Exercise early firmware DMA pool selection and its saved boot handoff."""
import argparse
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'testing'))
import arm64_modules

# The pool sizes the kernel picks when the loader marks no pool:
# - Raspberry Pi 4 (BCM2711): 184 MiB (contiguous scanbuffers), or 48 MiB when
#   no free RAM region that every DMA route reaches holds 184 MiB.
# - Raspberry Pi 5 / CM5 (BCM2712): 24 MiB (iommu4 scattered scanbuffers).
# - Generic ACPI ARM64: 16 MiB.
POOL = 0xb800000
SMALL_POOL = 0x3000000
PI5_POOL = 0x1800000
GENERIC_POOL = 0x1000000
RPI_SIZE_SOURCE = arm64_modules.source('board-rpi', 'device-pool.c')
GENERIC_SIZE_SOURCE = arm64_modules.source('board-generic', 'device-pool.c')
MEMORY_DEVICE_POOL = arm64_modules.source('memory', 'device-pool.c')
MEMORY_BOOT = arm64_modules.source('memory', 'boot-memory.c')
RPI_BOARD = arm64_modules.source('board-rpi', 'board.c')
RPI_BOARD_INTERRUPTS = arm64_modules.source('board-rpi-interrupts', 'interrupts.c')
DT_DEVICE_POOL = arm64_modules.source('firmware-devicetree', 'device-pool.c')


def tree(body, root_properties=''):
    return '/dts-v1/; / { #address-cells = <2>; #size-cells = <2>; ' + root_properties + body + ' };'


def bus(name, ranges, children='', extra=''):
    prop = '' if ranges is None else ('dma-ranges;' if ranges == '' else f'dma-ranges = <{ranges}>;')
    return f'{name} {{ compatible = "simple-bus"; #address-cells = <2>; #size-cells = <2>; {prop} {extra} {children} }};'


def run(args):
    # Status values come from the production error-code ABI.
    ok, invalid, unsupported, missing = 0, 4, 8, 3
    low = bus('bus', '0 0xc0000000 0 0 0 0x40000000')
    pi5 = 'compatible = "raspberrypi,5-model-b", "brcm,bcm2712";'
    sdio = ('soc { compatible = "simple-bus"; #address-cells = <1>; #size-cells = <1>; '
            'ranges = <0x1000 0x10 0xfff000 0x1000>; '
            'sdio { compatible = "brcm,bcm2712-sdhci"; reg = <0x1000 0x260>; }; };')
    fixtures = [
        ('low-alias', tree(low), 0x40000000 - POOL, ok, 0),
        ('expanded-route', tree(bus('bus', '0 0 0 0 0 0x80000000')), 0x80000000 - POOL, ok, 0),
        ('high-physical', tree(bus('bus', '0 0 1 0 1 0')), 0x200000000 - POOL, ok, 0),
        ('nested', tree(bus('bus', '0 0xc0000000 0 0 0 0x40000000',
                           bus('child', '0 0x10000000 0 0xc0000000 0 0x4000000'))), 0x4000000 - SMALL_POOL, ok, 11),
        ('intersection', tree(bus('a', '0 0 0 0x80000000 0 0x40000000') +
                              bus('b', '0 0 0 0xa0000000 0 0x40000000')), 0xc0000000 - POOL, ok, 0),
        ('holes', tree(bus('bus', '0 0 0 0 0 0x8000000 0 0x80000000 0 0x20000000 0 0x8000000')), 0x28000000 - SMALL_POOL, ok, 11),
        # A window of exactly the preferred size is enough. One that is 2 MiB
        # shorter is not.
        ('exact-window', tree(bus('bus', f'0 0 0 0x10000000 0 {hex(POOL)}')), 0x10000000, ok, 0),
        ('short-window', tree(bus('bus', f'0 0 0 0x10000000 0 {hex(POOL - 0x200000)}')),
         0x10000000 + POOL - 0x200000 - SMALL_POOL, ok, 11),
        # A Raspberry Pi 5 has one size. A window that is too short for it
        # leaves the board without a pool.
        ('pi5-short-window', tree(bus('bus', '0 0 0 0x10000000 0 0x1600000'), pi5), 0, missing, 10),
        ('translation-boundary', tree(bus('bus', '0 0 0 0x1000000 0 0x200000 0 0x10000000 0 0x1200000 0 0x200000')), 0, missing, 0),
        ('disjoint', tree(low + bus('other', '0 0 1 0 0 0x10000000')), 0, missing, 0),
        ('identity', tree(bus('bus', '')), 0x200000000 - POOL, ok, 0),
        ('missing', tree(bus('bus', None)), 0, unsupported, 0),
        ('missing-parent', tree(bus('bus', None, bus('child', '0 0 0 0 0 0x40000000'))), 0, unsupported, 0),
        ('disabled', tree(low + bus('other', '0 0 1 0 0 0x10000000', extra='status = "disabled";')), 0x40000000 - POOL, ok, 0),
        ('disabled-parent', tree(low + bus('other', None, bus('child', '1'), extra='status = "disabled";')), 0x40000000 - POOL, ok, 0),
        ('inactive-bus', tree(low + bus('other', '1', 'device { status = "disabled"; };')), 0x40000000 - POOL, ok, 0),
        ('active-malformed-bus', tree(low + bus('other', '1', 'device {};')), 0, invalid, 0),
        ('dma-parent', tree(low + bus('other', '1', extra='dma-parent = <1>;')), 0x40000000 - POOL, ok, 0),
        ('iommu-map', tree(low + bus('other', '1', extra='iommu-map = <1>;')), 0x40000000 - POOL, ok, 0),
        ('iommu-input', tree(low + bus('other', '1', extra='iommus = <1>;')), 0x40000000 - POOL, ok, 0),
        ('memory-region', tree(low + bus('other', '1', extra='memory-region = <1>;')), 0x40000000 - POOL, ok, 0),
        ('memory-region-empty', tree(low + bus('other', '1', extra='memory-region;')), 0x40000000 - POOL, ok, 0),
        ('memory-region-child', tree(low + bus('other', '1', 'device { memory-region = <1>; };')), 0x40000000 - POOL, ok, 0),
        ('truncated', tree(bus('bus', '0 0 0')), 0, invalid, 0),
        ('overflow', tree(bus('bus', '0 0 0xffffffff 0xfffff000 0 0x2000')), 0, invalid, 0),
        ('overlap', tree(bus('bus', '0 0 0 0 0 0x40000000 0 0 1 0 0 0x40000000')), 0, invalid, 0),
        ('marked-unreachable', tree(low), 0x40000000 - POOL, ok, 1),
        ('marked-crossing', tree(low), 0x3fe00000 - POOL, ok, 7),
        ('marked-reachable', tree(bus('bus', '0 0 0 0x80000000 0 0x40000000')), 0x90000000, ok, 1),
        ('unreserved-tree', tree(low), 0, invalid, 2),
        ('nomap-tree', tree(low), 0, invalid, 3),
        ('bad-tree-address', tree(low), 0, invalid, 4),
        ('split-tree-storage', tree(low), 0x40000000 - POOL, ok, 5),
        ('no-low-ram', tree(low), 0, missing, 6),
        ('pci', tree('pci { device_type = "pci"; #address-cells = <3>; #size-cells = <2>; '
                     'dma-ranges = <0x02000000 0 0xc0000000 0 0 0 0x40000000>; };'), 0x40000000 - POOL, ok, 0),
        # Raspberry Pi 4 firmware puts its PCIe inbound window at PCI address
        # 0x4_00000000 and still tags it as 32-bit memory. The tag must not
        # limit the window, or the whole pool is lost.
        ('pci-firmware-window', tree(low + 'pci { device_type = "pci"; #address-cells = <3>; #size-cells = <2>; '
                     'dma-ranges = <0x02000000 0x4 0 0 0 0x1 0>; };'), 0x40000000 - POOL, ok, 0),
        ('pci-io', tree('pci { device_type = "pci"; #address-cells = <3>; #size-cells = <2>; '
                        'dma-ranges = <0x01000000 0 0 0 0 0 0x40000000>; };'), 0, unsupported, 0),
        ('pci-disabled-child', tree('pci { device_type = "pci"; #address-cells = <3>; #size-cells = <2>; '
                     'dma-ranges = <0x02000000 0 0xc0000000 0 0 0 0x40000000>; '
                     'device { status = "disabled"; }; };' + bus('bus', '')), 0x40000000 - POOL, ok, 0),
        ('sdio-compatibility', tree(sdio + bus('bus', ''), pi5), 0x100000000 - PI5_POOL, ok, 10),
        ('sdio-other-board', tree(sdio + bus('bus', '')), 0x200000000 - POOL, ok, 0),
        ('pi4-compatible', tree(low, 'compatible = "raspberrypi,4-model-b", "brcm,bcm2711";'), 0x40000000 - POOL, ok, 0),
        # Any device on the BCM2712 peripheral bus gets the route, whatever its
        # register offset. A register block outside the bus window gets none.
        ('sdio-other-register', tree(sdio.replace('reg = <0x1000', 'reg = <0x1004') + bus('bus', ''), pi5), 0x100000000 - PI5_POOL, ok, 10),
        ('sdio-outside-window', tree(sdio.replace('0x10 0xfff000 0x1000', '0x10 0x80000000 0x1000') + bus('bus', ''), pi5),
         0x200000000 - PI5_POOL, ok, 10),
        # The VideoCore mailbox only reaches the first 1 GiB, so an active
        # mailbox pulls the pool below 1 GiB.
        ('soc-mailbox', tree(sdio.replace('brcm,bcm2712-sdhci', 'brcm,bcm2835-mbox') + bus('bus', ''), pi5), 0x40000000 - PI5_POOL, ok, 10),
        ('sdio-explicit-route', tree(sdio.replace('ranges = ', 'dma-ranges = <0 0 0 0x20000000>; ranges = '), pi5), 0x20000000 - PI5_POOL, ok, 10),
        ('sdio-disabled', tree(sdio.replace('reg = ', 'status = "disabled"; reg = ') + bus('bus', ''), pi5), 0x200000000 - PI5_POOL, ok, 10),
        ('sdio-inactive-children', tree(sdio.replace('reg = <0x1000 0x260>;',
            'reg = <0x1000 0x260>; child { status = "disabled"; };') + bus('bus', ''), pi5), 0x200000000 - PI5_POOL, ok, 10),
        ('sdio-memory-region', tree(sdio.replace('reg = ', 'memory-region = <1>; reg = ') + bus('bus', ''), pi5), 0x200000000 - PI5_POOL, ok, 10),
        ('sdio-nested', tree(bus('outer', '', sdio) + bus('bus', ''), pi5), 0x200000000 - PI5_POOL, ok, 10),
        ('sdio-mmio-truncated', tree(sdio.replace('0xfff000 0x1000>', '0xfff000>') + bus('bus', ''), pi5), 0x200000000 - PI5_POOL, ok, 10),
        ('sdio-mmio-parent-overflow', tree(sdio.replace('0x10 0xfff000 0x1000',
            '0xffffffff 0xfffffff0 0x1000') + bus('bus', ''), pi5), 0x200000000 - PI5_POOL, ok, 10),
        ('sdio-mmio-child-overflow', tree(sdio.replace('ranges = <0x1000',
            'ranges = <0xfffffff0') + bus('bus', ''), pi5), 0x200000000 - PI5_POOL, ok, 10),
        ('sdio-mmio-ambiguous', tree(sdio.replace('0xfff000 0x1000>',
            '0xfff000 0x1000 0x1000 0x10 0xfff000 0x1000>') + bus('bus', ''), pi5), 0x200000000 - PI5_POOL, ok, 10),
        ('sdio-mmio-partial-overlap', tree(sdio.replace('0xfff000 0x1000>',
            '0xfff000 0x1000 0x1100 0 0x2000 0x100>') + bus('bus', ''), pi5), 0x200000000 - PI5_POOL, ok, 10),
        ('sdio-pci-device', tree(sdio.replace('reg = ', 'device_type = "pci"; reg = ') + bus('bus', ''), pi5), 0x200000000 - PI5_POOL, ok, 10),
        ('sdio-pci-bus', tree(sdio.replace('soc {', 'soc { device_type = "pci";') + bus('bus', ''), pi5), 0x200000000 - PI5_POOL, ok, 10),
        ('bad-root-cells', '/dts-v1/; / { #address-cells = <3>; #size-cells = <2>; };', 0, unsupported, 0),
        ('window-capacity', tree(bus('bus', ' '.join(
            f'0 {i * 0x400000} 0 {i * 0x400000} 0 0x400000' for i in range(17)))), 0, unsupported, 0),
    ]
    # Text the single failure log must contain, naming what rejected the pool.
    reasons = {
        'missing-parent': 'DMA route rejected by node child',
        'active-malformed-bus': 'DMA route rejected by node other',
        'missing': 'no node in the device tree has a DMA route',
        'bad-root-cells': 'DMA route rejected by node /',
        'unreserved-tree': 'the device tree could not be scanned',
        'no-low-ram': 'DMA route rejected by node bus',
        'translation-boundary': 'no RAM reachable by every DMA route',
    }
    with tempfile.TemporaryDirectory(prefix='vali-dt-pool-') as temporary:
        out = Path(temporary)
        flags = [os.environ.get('CC', 'clang'), '-std=c11', '-DVALI', '-DTESTING',
                 '-DKERNELAPI=', '-DKERNELABI=', '-DSERVICEAPI=static inline', '-DSERVICEABI=',
                 '-fms-extensions', '-fasm-blocks', '-Wall', '-Wextra', '-Werror',
                 '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-g', '-no-pie',
                 '-Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc']
        for path in ('testing/include', 'kernel/include', 'librt/libos/include',
                     'librt/libfdt/include', 'boot/include', 'librt/libds/include'):
            flags += ['-I', str(ROOT / path)]
        flags += arm64_modules.include_flags()
        sources = ['testing/arm64-kernel/device_pool_test.c',
                   MEMORY_DEVICE_POOL,
                   MEMORY_BOOT,
                   'kernel/memory/memory_region.c']
        dt_sources = [DT_DEVICE_POOL,
                      'librt/libfdt/parser.c', 'librt/libfdt/dma.c', 'librt/libfdt/board.c', 'librt/libfdt/bcm2712.c',
                      RPI_SIZE_SOURCE]
        dt_flags = ['-D__OSCONFIG_DEVICETREE_SUPPORT', f'-DTEST_POOL_SIZE={hex(POOL)}',
                    f'-DTEST_PI5_POOL_SIZE={hex(PI5_POOL)}',
                    f'-DTEST_SMALL_POOL_SIZE={hex(SMALL_POOL)}',
                    '-I', str((ROOT / RPI_SIZE_SOURCE).parent), '-Wl,--wrap=Arm64FindDevicePool']
        binary = out / 'device-pool'
        subprocess.run(flags + dt_flags +
                       [str(ROOT / path) for path in sources + dt_sources] + ['-o', str(binary)], check=True)
        environment = {**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0'}
        cases = []
        for name, source, base, status, mode in fixtures:
            dts, dtb = out / (name + '.dts'), out / (name + '.dtb')
            dts.write_text(source)
            subprocess.run(['dtc', '-q', '-I', 'dts', '-O', 'dtb', '-o', str(dtb), str(dts)], check=True)
            command = [str(dtb), hex(base), str(status), str(mode)]
            if name in reasons:
                command.append(reasons[name])
            subprocess.run([str(binary), *command], env=environment, check=True, timeout=10)
            cases.append((name, command))
        # Every board ends below 1 GiB: Pi 4 gets 184 MiB, Pi 5 and CM5 get 24 MiB.
        for board, size, mode in (
                ('bcm2711-rpi-4-b', POOL, '0'),
                ('bcm2712-rpi-5-b', PI5_POOL, '10'),
                ('bcm2712-rpi-cm5-cm5io', PI5_POOL, '10')):
            dtb = ROOT / 'boot/rpi/firmware' / (board + '.dtb')
            command = [str(dtb), hex(0x40000000 - size), str(ok), mode]
            subprocess.run([str(binary), *command], env=environment, check=True, timeout=10)
            cases.append((board, command))
        # The tree a 4 GB Raspberry Pi 4 hands over: firmware fills the memory
        # node and moves the PCIe inbound window to PCI address 0x4_00000000.
        # Mode 8 gives the matching loader memory map. Every route reaches the
        # top of the first RAM range, just below the GPU's memory.
        board = out / 'bcm2711-rpi-4-b-4gb.dtb'
        board.write_bytes((ROOT / 'boot/rpi/firmware/bcm2711-rpi-4-b.dtb').read_bytes())
        subprocess.run(['fdtput', '-t', 'x', str(board), '/memory@0', 'reg',
                        '0', '0', '0x3b400000', '0', '0x40000000', '0xbc000000'], check=True)
        subprocess.run(['fdtput', '-t', 'x', str(board), '/scb/pcie@7d500000', 'dma-ranges',
                        '0x02000000', '0x4', '0', '0', '0', '0x1', '0'], check=True)
        command = [str(board), hex(0x3b400000 - POOL), str(ok), '8']
        subprocess.run([str(binary), *command], env=environment, check=True, timeout=10)
        cases.append(('pi4-4gb', command))
        # The tree an 8 GB Raspberry Pi 4 hands over: a third RAM range from
        # 4 GiB to 8 GiB and an 8 GiB PCIe inbound window. Mode 9 gives the
        # matching loader memory map. The pool still ends below the GPU's
        # memory in the first 1 GiB.
        board = out / 'bcm2711-rpi-4-b-8gb.dtb'
        board.write_bytes((ROOT / 'boot/rpi/firmware/bcm2711-rpi-4-b.dtb').read_bytes())
        subprocess.run(['fdtput', '-t', 'x', str(board), '/memory@0', 'reg',
                        '0', '0', '0x3b400000', '0', '0x40000000', '0xbc000000',
                        '1', '0', '1', '0'], check=True)
        subprocess.run(['fdtput', '-t', 'x', str(board), '/scb/pcie@7d500000', 'dma-ranges',
                        '0x02000000', '0x4', '0', '0', '0', '0x2', '0'], check=True)
        command = [str(board), hex(0x3b400000 - POOL), str(ok), '9']
        subprocess.run([str(binary), *command], env=environment, check=True, timeout=10)
        cases.append(('pi4-8gb', command))
        # The tree a 1 GB Raspberry Pi 4 hands over. This is an assumption, no
        # boot log of such a board exists: the firmware keeps the same RAM for
        # the GPU as on the 4 GB board, and the PCIe inbound window covers the
        # 1 GiB of RAM. Mode 12 gives the matching loader memory map. The pool
        # has the same size and place as on the 4 GB board.
        board = out / 'bcm2711-rpi-4-b-1gb.dtb'
        board.write_bytes((ROOT / 'boot/rpi/firmware/bcm2711-rpi-4-b.dtb').read_bytes())
        subprocess.run(['fdtput', '-t', 'x', str(board), '/memory@0', 'reg',
                        '0', '0', '0x3b400000'], check=True)
        subprocess.run(['fdtput', '-t', 'x', str(board), '/scb/pcie@7d500000', 'dma-ranges',
                        '0x02000000', '0x4', '0', '0', '0', '0', '0x40000000'], check=True)
        command = [str(board), hex(0x3b400000 - POOL), str(ok), '12']
        subprocess.run([str(binary), *command], env=environment, check=True, timeout=10)
        cases.append(('pi4-1gb', command))
        # The 4 GB tree with free RAM in small pieces below 1 GiB. Mode 13
        # leaves room for the smaller pool only, mode 14 for none.
        board = out / 'bcm2711-rpi-4-b-4gb.dtb'
        command = [str(board), hex(0x3b400000 - SMALL_POOL), str(ok), '13']
        subprocess.run([str(binary), *command], env=environment, check=True, timeout=10)
        cases.append(('pi4-step-back', command))
        command = [str(board), '0', str(missing), '14', 'no RAM reachable by every DMA route fits the pool']
        subprocess.run([str(binary), *command], env=environment, check=True, timeout=10)
        cases.append(('pi4-no-region', command))
        # The Pi 4 tree with the vali-v3d overlay merged: the V3D node enables
        # /v3dbus, whose one-cell dma-ranges window is 16 GiB long. The window
        # only has to start inside the child cells, so the bus keeps its
        # route and the pool is chosen as on the plain tree.
        overlay = out / 'vali-v3d.dtbo'
        subprocess.run(['dtc', '-@', '-q', '-I', 'dts', '-O', 'dtb', '-o', str(overlay),
                        str(ROOT / 'boot/rpi/firmware/overlays/vali-v3d.dts')], check=True)
        board = out / 'bcm2711-rpi-4-b-v3d.dtb'
        subprocess.run(['fdtoverlay', '-i', str(ROOT / 'boot/rpi/firmware/bcm2711-rpi-4-b.dtb'),
                        '-o', str(board), str(overlay)], check=True)
        command = [str(board), hex(0x40000000 - POOL), str(ok), '0']
        subprocess.run([str(binary), *command], env=environment, check=True, timeout=10)
        cases.append(('pi4-v3d', command))
        print(f'DT pool: {len(fixtures)} fixtures, the bundled Pi 4 (184 MiB), Pi 5 and CM5 (24 MiB) boards, '
              'the 1 GB, 4 GB and 8 GB Pi 4 trees, the step back to 48 MiB, the last case without a pool and '
              'the Pi 4 tree with the V3D enabled passed', flush=True)
        # The board setup prints the report of the pool size and forwards GicId.
        board_sources = ['testing/arm64-kernel/rpi_board_test.c', RPI_BOARD, RPI_BOARD_INTERRUPTS]
        board_flags = flags + ['-U__amd64__', '-D__aarch64__', '-D__OSCONFIG_DEVICETREE_SUPPORT',
                               '-I', str((ROOT / RPI_BOARD).parent),
                               '-I', str((ROOT / RPI_BOARD_INTERRUPTS).parent)]
        # This program has no allocations to guard.
        board_flags.remove('-Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc')
        board_setup = out / 'rpi-board'
        subprocess.run(board_flags + [str(ROOT / path) for path in board_sources] + ['-o', str(board_setup)], check=True)
        subprocess.run([str(board_setup)], env=environment, check=True, timeout=10)
        acpi = out / 'acpi-pool'
        subprocess.run(flags + [f'-DTEST_POOL_SIZE={hex(GENERIC_POOL)}'] +
                       [str(ROOT / path) for path in sources + [GENERIC_SIZE_SOURCE]] + ['-o', str(acpi)], check=True)
        subprocess.run([str(acpi), cases[0][1][0], hex(0x80000000 - GENERIC_POOL), str(ok), '0'],
                       env=environment, check=True)
        print('ACPI pool: unchanged 2 GiB placement with a 16 MiB pool and saved handoff passed', flush=True)
        # The ACPI placement steps: below 2 GiB, below 4 GiB, then the free
        # RAM entry with the lowest address that fits, with the log line that
        # names the step.
        acpi_sources = ['testing/arm64-kernel/device_pool_acpi_test.c',
                        MEMORY_DEVICE_POOL,
                        MEMORY_BOOT,
                        'kernel/memory/memory_region.c',
                        GENERIC_SIZE_SOURCE]
        acpi_steps = out / 'acpi-steps'
        subprocess.run(flags + [str(ROOT / path) for path in acpi_sources] + ['-o', str(acpi_steps)], check=True)
        subprocess.run([str(acpi_steps)], env=environment, check=True, timeout=10)
        if args.mutation_check:
            mutations = [
                ('ignore-common-ranges', DT_DEVICE_POOL,
                 'status = __IntersectRoute(scan, &node->Map);', '(void)__IntersectRoute; scan->Routes++; status = OS_EOK;', 'low-alias'),
                ('ignore-memory-region', 'librt/libfdt/dma.c',
                 'node->HasMemoryRegion', 'false', 'memory-region'),
                ('ignore-board-pool-limit', DT_DEVICE_POOL,
                 'if (node->LimitsPool)', 'if (node->LimitsPool && node->State != __PoolNodeBoardRoute)', 'sdio-compatibility'),
                ('ignore-videocore-limit', 'librt/libfdt/bcm2712.c',
                 'limit = __BCM2712_VIDEOCORE_DMA_LIMIT;', '(void)0;', 'soc-mailbox'),
                ('ignore-loader-reachability', 'kernel/memory/memory_region.c',
                 'if (entry->Length - 1 > limit - entry->PhysicalBase)', 'if (false)', 'marked-crossing'),
                ('restore-pci-32-bit-limit', 'librt/libfdt/dma.c',
                 'if (window->ChildBase > child->ChildLimit ||',
                 'if (window->ChildBase > (FDT_PCI_SPACE_FROM_ATTRIBUTES(window->ChildAttributes) == '
                 'FdtPciSpaceMemory32 ? UINT32_MAX : child->ChildLimit) ||', 'pci-firmware-window'),
                ('restore-child-cell-extent', 'librt/libfdt/dma.c',
                 '!__DmaExtentValid(window->ChildBase, window->Length, UINT64_MAX)',
                 '!__DmaExtentValid(window->ChildBase, window->Length, child->ChildLimit)', 'pi4-v3d'),
                # The Raspberry Pi 4 answers the generic 16 MiB: the pool lands
                # 168 MiB higher.
                ('rpi-pool-generic-size', RPI_SIZE_SOURCE,
                 '#define __RPI4_DEVICE_POOL_SIZE       0xB800000U', '#define __RPI4_DEVICE_POOL_SIZE       0x1000000U',
                 'bcm2711-rpi-4-b'),
                ('rpi5-pool-pi4-size', RPI_SIZE_SOURCE,
                 '#define __RPI5_DEVICE_POOL_SIZE       0x1800000U', '#define __RPI5_DEVICE_POOL_SIZE       0xB800000U',
                 'bcm2712-rpi-5-b'),
                ('rpi4-pool-old-size', RPI_SIZE_SOURCE,
                 '#define __RPI4_DEVICE_POOL_SIZE       0xB800000U', '#define __RPI4_DEVICE_POOL_SIZE       0x3000000U',
                 'pi4-4gb'),
                # The size before the console image got its room.
                ('rpi4-pool-without-console', RPI_SIZE_SOURCE,
                 '#define __RPI4_DEVICE_POOL_SIZE       0xB800000U', '#define __RPI4_DEVICE_POOL_SIZE       0xB000000U',
                 'pi4-4gb'),
                # A Raspberry Pi 4 without RAM above 1 GiB gets the small pool.
                ('rpi4-1gb-small-pool', RPI_SIZE_SOURCE,
                 '    const size_t* sizes = g_rpi4PoolSizes;',
                 '    const size_t* sizes = g_rpi4PoolSizes + (((const struct VBootMemoryEntry*)(uintptr_t)\n'
                 '        boot->Memory.Entries)[boot->Memory.NumberOfEntries - 1].PhysicalBase < 0x40000000);',
                 'pi4-1gb'),
                ('rpi4-no-step-back', RPI_SIZE_SOURCE,
                 '{ __RPI4_DEVICE_POOL_SIZE, __RPI4_DEVICE_POOL_SMALL_SIZE }', '{ __RPI4_DEVICE_POOL_SIZE }',
                 'pi4-step-back'),
                ('rpi4-small-size-first', RPI_SIZE_SOURCE,
                 '{ __RPI4_DEVICE_POOL_SIZE, __RPI4_DEVICE_POOL_SMALL_SIZE }',
                 '{ __RPI4_DEVICE_POOL_SMALL_SIZE, __RPI4_DEVICE_POOL_SIZE }', 'bcm2711-rpi-4-b'),
                ('rpi4-small-size-wrong', RPI_SIZE_SOURCE,
                 '#define __RPI4_DEVICE_POOL_SMALL_SIZE 0x3000000U', '#define __RPI4_DEVICE_POOL_SMALL_SIZE 0x2000000U',
                 'pi4-step-back'),
                ('rpi5-steps-back', RPI_SIZE_SOURCE,
                 'g_rpi5PoolSizes[] = { __RPI5_DEVICE_POOL_SIZE }',
                 'g_rpi5PoolSizes[] = { __RPI5_DEVICE_POOL_SIZE, 0x1000000U }', 'pi5-short-window'),
                ('rpi-tries-again-after-tree-error', RPI_SIZE_SOURCE,
                 '        } else if (status != OS_ENOENT) {', '        } else if (false) {', 'missing'),
                ('rpi-missing-region-ignored', RPI_SIZE_SOURCE,
                 '    return status;\n}\n\nvoid', '    return OS_EOK;\n}\n\nvoid', 'pi4-no-region'),
                ('rpi-placement-not-recorded', RPI_SIZE_SOURCE,
                 '            *placementOut = Arm64DevicePoolDeviceTree;\n', '', 'pi4-4gb'),
                ('rpi-step-back-placement-not-recorded', RPI_SIZE_SOURCE,
                 '            *placementOut = Arm64DevicePoolDeviceTree;\n',
                 '            if (i == 0) {\n                *placementOut = Arm64DevicePoolDeviceTree;\n            }\n',
                 'pi4-step-back'),
                # The smaller pool is found and the board still answers that
                # it has none.
                ('rpi-step-back-counts-as-missing', RPI_SIZE_SOURCE,
                 '            return OS_EOK;\n', '            return i == 0 ? OS_EOK : OS_ENOENT;\n', 'pi4-step-back'),
                ('rpi-step-back-not-reported', RPI_SIZE_SOURCE,
                 '            if (i != 0) {', '            if (false) {', 'pi4-step-back'),
                ('rpi-step-back-always-reported', RPI_SIZE_SOURCE,
                 '            if (i != 0) {', '            if (true) {', 'pi4-4gb'),
                ('rpi-old-step-back-reported', RPI_SIZE_SOURCE,
                 '    g_missedPoolSize = 0;\n', '', 'pi4-step-back'),
                ('rpi5-compatible-ignored', RPI_SIZE_SOURCE,
                 'if (FdtStringListContains(value, valueLength, "brcm,bcm2712")) {',
                 '(void)value; (void)valueLength; if (false) {',
                 'bcm2712-rpi-cm5-cm5io'),
                ('board-find-failure-ignored', MEMORY_DEVICE_POOL,
                 '    if (g_poolStatus != OS_EOK) {\n'
                 '        g_poolPlacement = Arm64DevicePoolNotPlaced;\n'
                 '        return g_poolStatus;\n'
                 '    }',
                 '    if (false) {\n'
                 '        g_poolPlacement = Arm64DevicePoolNotPlaced;\n'
                 '        return g_poolStatus;\n'
                 '    }', 'missing'),
                ('loader-pool-ignored', 'kernel/memory/memory_region.c',
                 '        if (entries[i].Type != VBootMemoryType_DevicePool) {', '        if (true) {',
                 'marked-reachable'),
            ]
            for name, source, before, after, case in mutations:
                content = (ROOT / source).read_text()
                assert content.count(before) == 1, name
                mutant = out / (name + '.c')
                mutant.write_text(content.replace(before, after))
                selected = [str(mutant) if path == source else str(ROOT / path) for path in sources + dt_sources]
                target = out / name
                subprocess.run(flags + dt_flags + ['-I', str((ROOT / source).parent)] +
                               selected + ['-o', str(target)], check=True)
                command = next(command for label, command in cases if label == case)
                result = subprocess.run([str(target), *command], env=environment, capture_output=True, timeout=10)
                assert result.returncode == -signal.SIGABRT and b'Assertion' in result.stderr, (name, result.stderr)
                print('Rejected mutation:', name, flush=True)
            board_mutations = [
                ('rpi-board-no-report', RPI_BOARD, '    RpiDevicePoolReport();\n', ''),
                ('rpi-board-early-report', RPI_BOARD,
                 '    RpiInitializeConsole(&description.Platform);\n',
                 '    RpiDevicePoolReport();\n    RpiInitializeConsole(&description.Platform);\n'),
                ('rpi-board-platform-not-published', RPI_BOARD,
                 '    g_arm64Platform = description.Platform;\n', ''),
                ('rpi-board-mip-wrong-gic-id', RPI_BOARD_INTERRUPTS,
                 'Arm64MipInitialize(tree, gicId, interruptCount);',
                 'Arm64MipInitialize(tree, 0, interruptCount);'),
                ('rpi-board-msi-wrong-gic-id', RPI_BOARD_INTERRUPTS,
                 'Arm64Bcm2711MsiInitialize(tree, gicId, interruptCount);',
                 'Arm64Bcm2711MsiInitialize(tree, 0, interruptCount);'),
                ('rpi-board-l2-wrong-gic-id', RPI_BOARD_INTERRUPTS,
                 'Arm64BrcmL2Initialize(tree, gicId, interruptCount);',
                 'Arm64BrcmL2Initialize(tree, 0, interruptCount);'),
            ]
            for name, source, before, after in board_mutations:
                content = (ROOT / source).read_text()
                assert content.count(before) == 1, name
                mutant = out / (name + '.c')
                mutant.write_text(content.replace(before, after))
                selected = [str(mutant) if path == source else str(ROOT / path) for path in board_sources]
                target = out / name
                subprocess.run(board_flags + selected + ['-o', str(target)], check=True)
                result = subprocess.run([str(target)], env=environment, capture_output=True, timeout=10)
                assert result.returncode == -signal.SIGABRT and b'Assertion' in result.stderr, (name, result.stderr)
                print('Rejected mutation:', name, flush=True)
            # The ACPI placement steps and sizes, each checked with the ACPI
            # step test.
            step_mutations = [
                ('acpi-4gib-step-first', GENERIC_SIZE_SOURCE,
                 '    { ARM64_MEMORY_MASK_LOW, Arm64DevicePoolBelow2GiB },\n'
                 '    { ARM64_MEMORY_MASK_32,  Arm64DevicePoolBelow4GiB }',
                 '    { ARM64_MEMORY_MASK_32,  Arm64DevicePoolBelow4GiB },\n'
                 '    { ARM64_MEMORY_MASK_LOW, Arm64DevicePoolBelow2GiB }'),
                ('acpi-second-step-2gib', GENERIC_SIZE_SOURCE,
                 '    { ARM64_MEMORY_MASK_32,  Arm64DevicePoolBelow4GiB }',
                 '    { ARM64_MEMORY_MASK_LOW, Arm64DevicePoolBelow4GiB }'),
                ('acpi-last-step-highest', GENERIC_SIZE_SOURCE,
                 '    status = __FitLowestEntry(boot, __GENERIC_DEVICE_POOL_SIZE, alignment, poolOut);',
                 '    status = SystemMemoryFitDeviceRegion(boot, __GENERIC_DEVICE_POOL_SIZE, UINT64_MAX,\n'
                 '                                         alignment, &poolOut->Base, &poolOut->Length);'),
                ('acpi-highest-entry-first', GENERIC_SIZE_SOURCE,
                 'if (next == NULL || entry->PhysicalBase < next->PhysicalBase) {',
                 'if (next == NULL || entry->PhysicalBase > next->PhysicalBase) {'),
                ('acpi-placement-not-recorded', GENERIC_SIZE_SOURCE,
                 '            *placementOut = step->Placement;', '            ;'),
                ('acpi-lowest-ram-not-recorded', GENERIC_SIZE_SOURCE,
                 '        *placementOut = Arm64DevicePoolLowestRam;', '        ;'),
                ('acpi-no-32-bit-warning', MEMORY_DEVICE_POOL,
                 '    if (g_poolPlacement == Arm64DevicePoolLowestRam) {', '    if (false) {'),
                ('generic-pool-rpi-size', GENERIC_SIZE_SOURCE,
                 '#define __GENERIC_DEVICE_POOL_SIZE 0x1000000U', '#define __GENERIC_DEVICE_POOL_SIZE 0x3000000U'),
                ('acpi-loader-pool-ignored', 'kernel/memory/memory_region.c',
                 '        if (entries[i].Type != VBootMemoryType_DevicePool) {', '        if (true) {'),
            ]
            for name, source, old, after in step_mutations:
                content = (ROOT / source).read_text()
                assert content.count(old) == 1, name
                mutant = out / (name + '.c')
                mutant.write_text(content.replace(old, after))
                selected = [str(mutant) if path == source else str(ROOT / path) for path in acpi_sources]
                target = out / name
                subprocess.run(flags + ['-Wno-unused-function', '-I', str((ROOT / source).parent)] + selected +
                               ['-o', str(target)], check=True)
                result = subprocess.run([str(target)], env=environment, capture_output=True, timeout=10)
                assert result.returncode == -signal.SIGABRT and b'Assertion' in result.stderr, (name, result.stderr)
                print('Rejected mutation:', name, flush=True)

if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation-check', action='store_true')
    run(parser.parse_args())
