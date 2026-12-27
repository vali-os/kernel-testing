"""Boot a generic build on QEMU with the GLES read-back test on Mesa's software renderer.

testing/glesreadback_boot.py boots the same program on a machine whose Mesa
has no software renderer, where it must fail at eglInitialize. This runner is
for a Mesa build with llvmpipe (docs/graphics-mesa-build.md, "llvmpipe"). QEMU
has no graphics device, so eglInitialize looks for one once, which takes 2
seconds, and then takes llvmpipe. llvmpipe compiles the shaders to machine code
at run time with LLVM.

The runner builds its own system image from a build directory after
make install_prepare: the normal GPT model with the program and the DLLs it
imports added to the initial ramdisk. That ramdisk is not compressed. With
LLVM inside, gallium_dri.dll has more than 50 MB, and compressing it takes far
longer than the boot. --system-image boots an image that an earlier run kept
with --keep-images.

The run passes when the renderer line of the program names llvmpipe, the last
line is "gles-readback: PASS", every core came online and no fatal line came.
results.json in --output holds the checks and the lines that prove them.

Example:

    python3 testing/glesreadback_software_boot.py --build build/v3d-arm64 \\
        --mesa-build build/mesa-aarch64-llvmpipe \\
        --firmware /usr/share/AAVMF/AAVMF_CODE.fd \\
        --firmware-vars /usr/share/AAVMF/AAVMF_VARS.fd \\
        --output build/boot-tests/glesreadback-software/arm64
"""
import argparse
import json
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
import tempfile
import time

import glesreadback_boot
import glesreadback_build
import power_boot
import sdhci_card
import sdtransfer_image
import thread_end_boot

ROOT = Path(__file__).resolve().parents[1]
PROGRAM = glesreadback_boot.PROGRAM

# The searches for a graphics device that eglInitialize makes before it takes
# the software renderer. Only its first attempt looks for one. The attempts for
# Zink and for the software renderer do not (platform_surfaceless.c). A Mesa
# build from before 2026-12-27 looks three times.
SEARCHES = 1

RENDERER = re.compile(r'gles-readback: renderer: ok, ([^\n]*)')
PASSED = 'gles-readback: PASS'


def check(text, smp):
    """The checks of a serial log, each with the lines that prove it."""
    program_lines = glesreadback_boot.PROGRAM_LINE.findall(text)
    renderer = RENDERER.search(text)
    evidence = {
        'program_lines': program_lines,
        'mesa_lines': glesreadback_boot.MESA_LINE.findall(text),
        'renderer': renderer.group(1) if renderer else None,
        'summaries': [match.group(0) for match in glesreadback_boot.SUMMARY.finditer(text)],
        'fatal_lines': [line for line in text.splitlines()
                        if any(marker in line for marker in thread_end_boot.FATAL_MARKERS)],
        'cores_online': 1 + len(set(thread_end_boot.CORE_ONLINE.findall(text))),
        'device_searches': len(glesreadback_boot.DEVICE_SEARCH_LINE.findall(text)),
    }
    checks = {
        'program_started': any(line.endswith(glesreadback_boot.STARTED) for line in program_lines),
        'no_device_found': evidence['device_searches'] == SEARCHES,
        'llvmpipe_rendered': renderer is not None and 'llvmpipe' in renderer.group(1),
        'passed': evidence['summaries'] == [PASSED],
        'every_core_online': evidence['cores_online'] == smp,
        'no_fatal_line': not evidence['fatal_lines'],
    }
    return checks, evidence


def build_initrd(build, work, dll, ramdisk_arch, log, extra_files, program):
    """The build's ramdisk with the program and its DLLs, not compressed."""
    tree = work / 'initrd-root'
    shutil.copytree(build / 'deploy/hdd/system', tree, symlinks=True)
    shutil.copyfile(dll, tree / 'services' / dll.name)
    shutil.copyfile(program.directory / f'{program.name}.yaml', tree / 'services' / f'{program.name}.yaml')
    for source, target in extra_files:
        shutil.copyfile(source, tree / target)
    initrd = work / 'initrd.mos'
    with log.open('w') as handle:
        subprocess.run([str(build / 'tools/host/bin/mkvafs'), '--arch', ramdisk_arch, '--compression', 'none',
                        '--out', str(initrd), str(tree)],
                       check=True, stdout=handle, stderr=subprocess.STDOUT, timeout=sdtransfer_image.MKVAFS_TIMEOUT)
    return initrd


def build_system_image(build, work, logs, output, program_file, runtime_dirs, mkcdk, program=PROGRAM):
    """The normal GPT system image with the program and its DLLs in the ramdisk."""
    arch = sdtransfer_image.read_cache(build)['VALI_ARCH']
    ramdisk_arch = 'arm64' if arch == 'aarch64' else arch
    model_source = ROOT / ('cmake/models/vali-arm64-gpt.yaml' if arch == 'aarch64' else 'cmake/models/vali-gpt.yaml')
    dll = work / f'{program.name}.dll'
    dll.write_bytes(program_file.read_bytes())
    extra_files = sdtransfer_image.runtime_files(build, dll, runtime_dirs)
    initrd = build_initrd(build, work, dll, ramdisk_arch, logs / 'mkvafs.log', extra_files, program)
    stage = work / 'stage'
    stage.mkdir()
    sdtransfer_image.stage_generic(build, stage, initrd)
    model = work / 'model.yaml'
    model.write_text(model_source.read_text())
    sdhci_card.run_mkcdk(stage, output, sdtransfer_image.GENERIC_IMAGE_SIZE, model, logs / 'mkcdk-system.log', mkcdk)
    if not output.exists() or output.stat().st_size == 0:
        raise SystemExit(f'mkcdk did not build {output}, see {logs}')
    return {
        'program': str(program_file),
        'program_bytes': program_file.stat().st_size,
        'initrd_bytes': initrd.stat().st_size,
        'runtime_files': [{'source': str(source), 'ramdisk': '/' + str(target), 'bytes': source.stat().st_size}
                          for source, target in extra_files],
    }


def watch(process, out, timeout):
    """Follows the serial log until the program's last line, a fatal line,
    QEMU's exit or the timeout. Returns what was seen and the log."""
    seen = {'qemu_exited_by_itself': False, 'timed_out': True}
    started = time.monotonic()
    while time.monotonic() - started < timeout:
        text = thread_end_boot.read_log(out)
        if process.poll() is not None:
            seen.update(qemu_exited_by_itself=True, qemu_exit_code=process.returncode, timed_out=False)
            break
        if (glesreadback_boot.SUMMARY.search(text)
                or any(marker in text for marker in thread_end_boot.FATAL_MARKERS)):
            seen['timed_out'] = False
            # Give the lines that follow time to reach the log.
            time.sleep(2)
            break
        time.sleep(1)
    seen['seconds'] = round(time.monotonic() - started, 1)
    power_boot.stop(process)
    return seen, thread_end_boot.read_log(out)


def parse_arguments(description, builder, add_options=None):
    """The command line. testing/gleswindow_software_boot.py has the same one. builder is the
    script that builds the program. add_options adds options of one runner to the parser."""
    parser = argparse.ArgumentParser(description=description, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--build', type=Path, required=True, help='Generic OS build directory after install_prepare')
    parser.add_argument('--output', type=Path, required=True, help='New directory for the image and run artifacts')
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument('--program', type=Path, help=f'The program file from testing/{builder.__name__}.py')
    source.add_argument('--mesa-build', type=Path, help='Vali Mesa build directory to build the program from')
    source.add_argument('--system-image', type=Path, help='Image of an earlier run. Nothing is built')
    parser.add_argument('--runtime-dir', type=Path, action='append', default=[],
                        help='Directory with the DLLs the program imports. Default: those the program was built with')
    parser.add_argument('--firmware', type=Path, required=True, help='Read-only UEFI code image')
    parser.add_argument('--firmware-vars', type=Path, required=True, help='UEFI variables template, copied')
    parser.add_argument('--qemu', type=Path, help='QEMU executable (default: /usr/bin/qemu-system-<arch>)')
    parser.add_argument('--mkcdk', type=Path, help='mkcdk executable. Defaults to mkcdk from PATH')
    parser.add_argument('--smp', type=int, default=4, help='Number of cores (default: 4)')
    parser.add_argument('--timeout', type=int, default=900, help='Seconds until a run without a last line fails')
    parser.add_argument('--keep-images', action='store_true', help='Keep the system image after the run')
    if add_options is not None:
        add_options(parser)
    args = parser.parse_args()
    if sdtransfer_image.read_cache(args.build.resolve())['VALI_PLATFORM'] == 'rpi':
        parser.error('a Raspberry Pi build is not supported, use a generic build')
    return args


def find_image(args, out, logs, program=PROGRAM, builder=glesreadback_build):
    """The image to boot, and the facts about it. It is built as system.img in the output
    directory, unless the arguments name one."""
    if args.system_image is not None:
        return args.system_image.resolve(), {}
    system = out / 'system.img'
    program_file, runtime_dirs = glesreadback_boot.find_program(args, out, builder)
    with tempfile.TemporaryDirectory(prefix=f'vali-{program.name}-', dir=out) as directory:
        facts = build_system_image(args.build.resolve(), Path(directory), logs, system, program_file, runtime_dirs,
                                   sdhci_card.find_mkcdk(args.mkcdk), program)
    return system, facts


def main():
    args = parse_arguments(__doc__, glesreadback_build)
    signal.signal(signal.SIGTERM, power_boot.exit_on_sigterm)

    build = args.build.resolve()
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    logs = out / 'logs'
    logs.mkdir()
    try:
        boot_image, facts = find_image(args, out, logs)
        arch = sdtransfer_image.read_cache(build)['VALI_ARCH']
        executable = args.qemu or Path('/usr/bin/qemu-system-' + ('aarch64' if arch == 'aarch64' else 'x86_64'))
        version = subprocess.run([str(executable), '--version'], check=True, capture_output=True, text=True).stdout
        (out / 'qemu-version.txt').write_text(version)
        shutil.copyfile(args.firmware_vars, out / 'vars.fd')
        command = thread_end_boot.qemu_command(executable, arch, out, boot_image, args.firmware, args.smp)
        (out / 'command.json').write_text(json.dumps(command, indent=2))
        with (out / 'qemu.log').open('w') as log:
            process = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=log, stderr=log, cwd=out,
                                       env={**os.environ, 'TMPDIR': str(out)})
            # watch stops QEMU at its normal end and at its timeout. The finally
            # block also ends it on an exception in watch, Ctrl-C or SIGTERM.
            try:
                seen, text = watch(process, out, args.timeout)
            finally:
                power_boot.stop(process)
    finally:
        if not args.keep_images:
            (out / 'system.img').unlink(missing_ok=True)

    checks, evidence = check(text, args.smp)
    checks['qemu_did_not_exit'] = not seen['qemu_exited_by_itself']
    checks['finished_in_time'] = not seen['timed_out']
    result = {'arch': arch, 'smp': args.smp, 'build': str(build), **facts, 'seen': seen, 'evidence': evidence,
              'checks': checks, 'pass': all(checks.values())}
    (out / 'results.json').write_text(json.dumps(result, indent=2))
    print(json.dumps({'seen': seen, 'checks': checks, 'evidence': evidence}, indent=2), flush=True)
    if not result['pass']:
        raise SystemExit('glesreadback software boot test failed; inspect ' + str(out))


if __name__ == '__main__':
    main()
