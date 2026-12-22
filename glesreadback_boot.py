"""Boot a Raspberry Pi 4 build on QEMU raspi4b with the GLES read-back test (testing/target/glesreadback).

The runner takes the program built by testing/glesreadback_build.py
(--program), or builds it from a Vali Mesa build directory into the output
directory (--mesa-build). It adds the program and the DLLs it imports to a
copy of the build's initial ramdisk (testing/sdtransfer_image.py, the same
way as for --prebuilt there), packs the boot payload again, merges the
disable-bt and vali-v3d overlays into the board's device tree, and boots
that on QEMU's raspi4b machine without an SD card, as
testing/v3dtest_boot.py does. It follows the serial log until the
program's summary line, a fatal line or the timeout, then stops QEMU.

QEMU's raspi4b machine has no V3D, so no graphics device appears. The
expected run:

- The program loads and starts. This is the first time Mesa's code, its
  thread local storage and its C++ constructors run on Vali, so a crash in
  the loader, in the TLS setup or in a constructor shows here.
- eglInitialize looks for the graphics driver for 2 seconds (Mesa's device
  layer, src/broadcom/vali/v3d_vali_transport.c) and fails. Mesa's own
  error lines reach the serial console through the system log
  (src/util/log.c).
- The last line of the program is
      gles-readback: FAIL at initialize: eglInitialize failed after <n> ms, EGL error 0x3001 (EGL_NOT_INITIALIZED)
  with n at least 2000.

The run passes when that is what happened, no fatal line came and all four
cores came online. results.json in --output holds every line of the
program, Mesa's lines, the V3D module's lines and the checks.

Example:

    python3 testing/glesreadback_boot.py --build build/v3d-rpi4 \\
        --program build/glesreadback-vali/glesreadback.run \\
        --output build/boot-tests/glesreadback/rpi4
"""
import argparse
import json
import os
from pathlib import Path
import re
import signal
import subprocess
import tempfile
import time

import glesreadback_build
import sdtransfer_image
import v3dtest_boot

ROOT = Path(__file__).resolve().parents[1]
PROGRAM = sdtransfer_image.PROGRAMS['glesreadback']

# The driver search of Mesa's device layer on Vali gives up after 2 s.
SEARCH_MS = 2000

STARTED = 'gles-readback: started, surfaceless EGL and GLES 2, a 64x64 RGBA8 target'
SUMMARY = re.compile(r'gles-readback: (?:PASS|FAIL at [^\n]*)')
EXPECTED_SUMMARY = re.compile(r'gles-readback: FAIL at initialize: eglInitialize failed after (\d+) ms, '
                              r'EGL error 0x3001 \(EGL_NOT_INITIALIZED\)$')
PROGRAM_LINE = re.compile(r'[^\n]*gles-readback: [^\n]*')
MESA_LINE = re.compile(r'[^\n]*\bMESA(?:-EGL)?(?: \(\d+/\d+\))?: [^\n]*')
DEVICE_SEARCH_LINE = re.compile(r'MESA: vali: no device of protocol \d+ was announced before the deadline')
LOADER_LINE = re.compile(r'[^\n]*(?:glesreadback|__SpawnService|PeLoad|Crashed)[^\n]*')


def build_boot(build, work, logs, out, program_file, runtime_dirs, program=PROGRAM):
    """The boot payload with the program in the ramdisk, and the board's
    device tree with the PL011 as serial0 and the V3D enabled."""
    dll = work / f'{program.name}.dll'
    dll.write_bytes(program_file.read_bytes())
    extra_files = sdtransfer_image.runtime_files(build, dll, runtime_dirs)
    initrd = sdtransfer_image.build_initrd(build, work, dll, 'arm64', logs / 'mkvafs.log', program,
                                           extra_files=extra_files)
    payload = out / 'boot-payload.bin'
    board = out / 'board.dtb'
    assets = build / 'boot-assets'
    overlays = [v3dtest_boot.find_overlay(build, 'disable-bt'), v3dtest_boot.find_overlay(build, 'vali-v3d')]
    with (logs / 'bundle.log').open('w') as log:
        subprocess.run(['python3', str(ROOT / 'tools/rpi/bundle.py'), '--phoenix', str(build / 'bin/phoenix.mos'),
                        '--ramdisk', str(initrd), '--output', str(payload)],
                       check=True, stdout=log, stderr=subprocess.STDOUT, timeout=300)
        subprocess.run(['fdtoverlay', '-i', str(assets / 'bcm2711-rpi-4-b.dtb'), '-o', str(board)]
                       + [str(overlay) for overlay in overlays],
                       check=True, stdout=log, stderr=subprocess.STDOUT, timeout=60)
    return assets / 'kernel8.img', payload, board, overlays, extra_files, initrd.stat().st_size


def watch(process, out, timeout, summary=SUMMARY):
    """Follows the serial log until the program's summary, a fatal line,
    QEMU's exit or the timeout, then stops QEMU. Returns what was seen and
    the log."""
    seen = {'qemu_exited_by_itself': False, 'qemu_exit_code': None, 'seconds': 0, 'failures': []}
    started = time.monotonic()
    text = ''
    while time.monotonic() - started < timeout:
        serial_log = out / 'serial.log'
        text = serial_log.read_text(errors='replace') if serial_log.exists() else ''
        seen['failures'] = [line for line in text.splitlines()
                            if any(marker in line for marker in v3dtest_boot.FATAL_MARKERS)]
        if process.poll() is not None:
            seen['qemu_exited_by_itself'] = True
            seen['qemu_exit_code'] = process.returncode
            break
        if seen['failures'] or summary.search(text):
            break
        time.sleep(1)
    seen['seconds'] = round(time.monotonic() - started, 1)
    v3dtest_boot.stop(process)
    return seen, text


def find_program(args, out, builder=glesreadback_build):
    """The program file and the directories to take its DLLs from. With
    --mesa-build the program is built into the output directory first. The
    description next to the program (its name with .json) gives the default DLL
    directories. builder is the script that builds the program."""
    if args.mesa_build is not None:
        description = builder.build(args.mesa_build, out / 'program')
        if description['platform'] != 'vali':
            raise SystemExit(f'{args.mesa_build} is not a Mesa build for Vali')
        program_file = Path(description['program'])
    else:
        program_file = args.program.resolve()
    runtime_dirs = list(args.runtime_dir)
    description_file = program_file.with_suffix('.json')
    if not runtime_dirs and description_file.exists():
        info = json.loads(description_file.read_text())
        if info.get('runtime_dirs'):
            runtime_dirs = [Path(path) for path in info['runtime_dirs']]
        elif info.get('sdk'):
            runtime_dirs = [Path(info['sdk']) / 'bin']
    return program_file, runtime_dirs


def parse_arguments(description, builder):
    """The command line. testing/gleswindow_boot.py has the same one."""
    parser = argparse.ArgumentParser(description=description, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--build', type=Path, required=True, help='Raspberry Pi 4 build directory')
    parser.add_argument('--output', type=Path, required=True, help='New directory for the run artifacts')
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument('--program', type=Path, help=f'The program file from testing/{builder.__name__}.py')
    source.add_argument('--mesa-build', type=Path, help='Vali Mesa build directory to build the program from')
    parser.add_argument('--runtime-dir', type=Path, action='append', default=[],
                        help='Directory with the DLLs the program imports. Default: bin in the program\'s SDK')
    parser.add_argument('--qemu', type=Path, default=Path('/usr/bin/qemu-system-aarch64'), help='QEMU executable')
    parser.add_argument('--timeout', type=int, default=300, help='Seconds to wait for the program\'s last line')
    return parser.parse_args()


def boot(args, program=PROGRAM, builder=glesreadback_build, summary=SUMMARY):
    """Builds the boot payload with the program, boots it and follows the log.
    Returns the output directory, what was seen, the log and the facts about
    the run that go into results.json."""
    signal.signal(signal.SIGTERM, v3dtest_boot.exit_on_sigterm)

    build = args.build.resolve()
    cache = sdtransfer_image.read_cache(build)
    if cache['VALI_PLATFORM'] != 'rpi' or cache.get('VALI_PLATFORM_VARIANT') != '4':
        raise SystemExit(f'{build} is not a Raspberry Pi 4 build')
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    logs = out / 'logs'
    logs.mkdir()

    program_file, runtime_dirs = find_program(args, out, builder)
    with tempfile.TemporaryDirectory(prefix=f'vali-{program.name}-boot-', dir=out) as directory:
        kernel, payload, board, overlays, extra_files, initrd_bytes = build_boot(
            build, Path(directory), logs, out, program_file, runtime_dirs, program)

    version = subprocess.run([str(args.qemu), '--version'], check=True, capture_output=True, text=True).stdout
    (out / 'qemu-version.txt').write_text(version)
    command = v3dtest_boot.qemu_command(args.qemu, out, kernel, payload, board)
    (out / 'command.json').write_text(json.dumps(command, indent=2))
    with (out / 'qemu.log').open('w') as log:
        process = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=log, stderr=log, cwd=out,
                                   env={**os.environ, 'TMPDIR': str(out)})
        # watch stops QEMU at its normal end and at its timeout. The finally
        # block also ends it on an exception in watch, Ctrl-C or SIGTERM.
        try:
            seen, text = watch(process, out, args.timeout, summary)
        finally:
            v3dtest_boot.stop(process)
    facts = {
        'build': str(build),
        'program': str(program_file),
        'overlays': [str(overlay) for overlay in overlays],
        'program_bytes': program_file.stat().st_size,
        'initrd_bytes': initrd_bytes,
        'payload_bytes': payload.stat().st_size,
        'runtime_files': [{'source': str(source), 'ramdisk': '/' + str(target)} for source, target in extra_files],
    }
    return out, seen, text, facts


def finish(name, out, seen, facts, evidence, checks):
    """Writes results.json and ends with an error when a check failed."""
    result = {**facts, 'seen': seen, 'evidence': evidence, 'checks': checks, 'pass': all(checks.values())}
    (out / 'results.json').write_text(json.dumps(result, indent=2))
    print(json.dumps({'checks': checks, 'evidence': evidence}, indent=2), flush=True)
    if not result['pass']:
        raise SystemExit(f'{name} boot test failed; inspect ' + str(out))


def main():
    out, seen, text, facts = boot(parse_arguments(__doc__, glesreadback_build))

    program_lines = PROGRAM_LINE.findall(text)
    summaries = [match.group(0) for match in SUMMARY.finditer(text)]
    expected = EXPECTED_SUMMARY.search(summaries[-1]) if summaries else None
    mesa_lines = MESA_LINE.findall(text)
    evidence = {
        'program_lines': program_lines,
        'mesa_lines': mesa_lines,
        'loader_lines': [line for line in LOADER_LINE.findall(text) if 'gles-readback:' not in line],
        'v3d_module_lines': v3dtest_boot.V3D_MODULE_LINE.findall(text),
        'cores_online': v3dtest_boot.CORE_ONLINE.findall(text),
        'summaries': summaries,
        'initialize_ms': int(expected.group(1)) if expected else None,
    }
    checks = {
        'no_failures': not seen['failures'],
        'cores_online': len(evidence['cores_online']) >= v3dtest_boot.SECONDARY_CORES,
        'program_started': any(line.endswith(STARTED) for line in program_lines),
        'summary_is_initialize': len(summaries) == 1 and expected is not None,
        'search_ran_out': expected is not None and int(expected.group(1)) >= SEARCH_MS,
        'mesa_lines_on_serial': any(DEVICE_SEARCH_LINE.search(line) for line in mesa_lines),
        'summary_is_last_line': bool(program_lines) and bool(summaries) and program_lines[-1].endswith(summaries[-1]),
    }
    finish('glesreadback', out, seen, facts, evidence, checks)


if __name__ == '__main__':
    main()
