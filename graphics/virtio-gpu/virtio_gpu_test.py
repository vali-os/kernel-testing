#!/usr/bin/env python3
"""Host regression, cross-compile and mutation tests for modules/virtio/gpu."""

import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
MODULE = ROOT / 'modules/virtio/gpu'
EDID = ROOT / 'librt/libddk/edid'
EDID_TEST = ROOT / 'testing/graphics/edid'

HOST_SOURCES = ('command.c', 'device.c', 'modes.c', 'service.c', 'storage.c')
EDID_SOURCES = ('edid.c', 'modes.c', 'tables.c')

FLAGS = [
    '-std=c11', '-O1', '-g', '-fms-extensions', '-D_DEFAULT_SOURCE', '-DVALI',
    '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
    '-fsanitize=address,undefined', '-fno-sanitize=function',
    '-fno-sanitize-recover=all', '-fno-omit-frame-pointer', '-UNDEBUG',
]

INCLUDES = [
    ROOT / 'testing/include',
    ROOT / 'librt/libos/include',
    ROOT / 'librt/libddk/system/include',
    ROOT / 'librt/libddk/virtio/include',
    ROOT / 'librt/libddk/display/include',
    ROOT / 'librt/libddk/edid/include',
    ROOT / 'librt/libddk/session-handle/include',
    ROOT / 'librt/libds/include',
    ROOT / 'librt/libgracht/include',
    ROOT / 'librt/libc/include',
]

MUTATIONS = {
    'edid-feature-dropped': {
        'file': 'device.c',
        'old': '(VIRTIO_GPU_F_EDID | VIRTIO_F_RING_EVENT_IDX | VIRTIO_F_RING_RESET)',
        'new': '(VIRTIO_F_RING_EVENT_IDX | VIRTIO_F_RING_RESET)',
    },
    'virgl-log-dropped': {
        'file': 'device.c',
        'old': 'if ((device->DeviceFeatures & VIRTIO_GPU_F_VIRGL) != 0ULL) {',
        'new': 'if (false) {',
    },
    'padded-resource-width-wrong': {
        'file': 'storage.c',
        'old': 'image->ResourceWidth = description->Stride / DISPLAY_BYTES_PER_PIXEL;',
        'new': 'image->ResourceWidth = description->Width;',
    },
    'rollback-detach-skipped': {
        'file': 'storage.c',
        'old': '    undoStatus = VirtioGpuCmdResourceDetachBacking(device, image->ResourceId);\n',
        'new': '    undoStatus = OS_EOK;\n',
    },
    'dirty-rows-coalesce-broken': {
        'file': 'service.c',
        'old': '    if (slot->DirtyCount != 0U) {\n',
        'new': '    if (false) {\n',
    },
    'present-always-sets-scanout': {
        'file': 'service.c',
        'old': 'return __CommitList(context, output, scanout, sequence, false);',
        'new': 'return __CommitList(context, output, scanout, sequence, true);',
    },
    'ack-after-refresh': {
        'file': 'service.c',
        'old': (
            '        status = VirtioGpuAckEvents(device, VIRTIO_GPU_EVENT_DISPLAY);\n'
            '        if (status != OS_EOK) {\n'
            '            ERROR("virtio-gpu %u: acknowledging display event failed: %u", device->DeviceId, status);\n'
            '            return;\n'
            '        }\n'
            '        status = VirtioGpuRefreshOutputs(device, true);\n'
        ),
        'new': (
            '        status = VirtioGpuRefreshOutputs(device, true);\n'
            '        if (status != OS_EOK) {\n'
            '            ERROR("virtio-gpu %u: refreshing outputs after hotplug failed: %u", device->DeviceId, status);\n'
            '        }\n'
            '        status = VirtioGpuAckEvents(device, VIRTIO_GPU_EVENT_DISPLAY);\n'
        ),
    },
    'cursor-move-when-hidden': {
        'file': 'service.c',
        'old': 'if (slot->CursorState != VirtioGpuCursorVisible) {',
        'new': 'if (false) {',
    },
}


def build_and_run(module_dir: Path, work_dir: Path) -> subprocess.CompletedProcess:
    binary = work_dir / 'virtio_gpu_test'
    cmd = ['clang', *FLAGS, f'-I{module_dir}']
    for inc in INCLUDES:
        if inc != ROOT / 'librt/libc/include':
            cmd.append(f'-I{inc}')
    for src in HOST_SOURCES:
        cmd.append(str(module_dir / src))
    for src in EDID_SOURCES:
        cmd.append(str(EDID / src))
    cmd.append(str(EDID_TEST / 'builder.c'))
    cmd.append(str(HERE / 'host_stubs.c'))
    cmd.append(str(HERE / 'virtio_gpu_test.c'))
    cmd += ['-o', str(binary)]
    subprocess.run(cmd, check=True)
    return subprocess.run([str(binary)], capture_output=True, text=True, timeout=60)


def check_vali_compile():
    valicc = Path(os.environ.get('VALICC', '/usr/local/valicc'))
    clang = valicc / 'bin/clang'
    if not clang.is_file():
        print('VALICC not found; skipping cross-compile check')
        return
    with tempfile.TemporaryDirectory(prefix='vali-vgpu-xcomp-') as tmp:
        out = Path(tmp)
        vali_includes = [inc for inc in INCLUDES if inc != ROOT / 'testing/include']
        for arch in ('i386', 'amd64', 'aarch64'):
            for src in ('command.c', 'device.c', 'interrupt.c', 'modes.c',
                        'service.c', 'session_handle.c', 'storage.c'):
                cmd = [
                    str(clang), f'--target={arch}-uml-vali', '-std=c11',
                    '-fms-extensions', '-DVALI', '-DMOLLENOS', '-O2',
                    '-Wall', '-Wextra', '-c', str(MODULE / src),
                    '-o', str(out / f'{arch}-{src}.o'),
                ]
                for inc in vali_includes:
                    cmd.append(f'-I{inc}')
                subprocess.run(cmd, check=True)
            print(f'virtio-gpu cross-compile: {arch} passed')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()

    check_vali_compile()

    with tempfile.TemporaryDirectory(prefix='vali-vgpu-test-') as tmp:
        work = Path(tmp)
        result = build_and_run(MODULE, work)
        if result.returncode != 0:
            raise SystemExit(f'virtio-gpu host test failed:\n{result.stdout}{result.stderr}')
        print(result.stdout.strip())

        if args.mutation_check:
            for name, spec in MUTATIONS.items():
                copy = work / f'mut-{name}'
                shutil.copytree(MODULE, copy)
                target = copy / spec['file']
                text = target.read_text()
                if text.count(spec['old']) != 1:
                    raise SystemExit(f'{name}: target snippet not unique in {spec["file"]}')
                target.write_text(text.replace(spec['old'], spec['new'], 1))
                res = build_and_run(copy, work)
                if res.returncode == 0:
                    raise SystemExit(f'Undetected mutation: {name}')
                print(f'Rejected mutation: {name}')
            print(f'All {len(MUTATIONS)} mutations rejected')


if __name__ == '__main__':
    main()
