"""Boot Vali on QEMU with the page touch test (testing/target/pagetouch).

Memory of a program is only reserved until its first use. The first access gives a page
fault, and the kernel then adds a page of RAM that is filled with zeros. The program checks
that nobody notices this (docs/x86-no-execute-design.md, section 6.5):

  touch     eight threads use the same new pages at the same moment
  nearby    four threads use new pages, while two others map and unmap memory
  fresh     four threads ask for memory that has its pages from the start
  readonly  shared memory that is asked for with its pages, zeroed and read-only

The part readonly can stop a kernel that has not been repaired. It only runs when --parts
names it, and it must be the last part.

The runner builds its own system image from an AMD64 or generic AArch64 build directory
after make install_prepare: the normal GPT model with pagetouch added to the initial
ramdisk as a service. It changes nothing in the build directory.

The run passes when pagetouch logs a PASS line for every part, with the right number of
pages, and its last line, every core is online, and the log has no FAIL line of it and no
kernel panic. A run without the last line fails at --timeout. When a run fails,
part_started in results.json names the part that ran last.

The system image is deleted after the run unless --keep-images is given.
results.json in --output holds the checks and the lines that prove them.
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

import power_boot
import sdhci_card
import sdtransfer_image
import thread_end_boot

ROOT = Path(__file__).resolve().parents[1]
PROGRAM = sdtransfer_image.Program('pagetouch', ('pagetouch.c',), 'PAGETOUCH_ARGUMENTS')

# Seconds pagetouch waits before the first part, so the boot can finish first.
DELAY_SECONDS = 5

# The parts of pagetouch.c, and the pages that each one uses (threads * rounds * pages, but
# the threads of the part touch share their pages).
PARTS = {'touch': 64 * 32, 'nearby': 4 * 64 * 32, 'fresh': 4 * 64 * 16, 'readonly': 8 * 16}
DEFAULT_PARTS = ('touch', 'nearby', 'fresh')
LAST_PART = 'readonly'

FATAL_MARKERS = thread_end_boot.FATAL_MARKERS
PASS_LINE = re.compile(r'pagetouch: PASS (\w+) threads=\d+ pages=(\d+)')
RUNNING = re.compile(r'pagetouch: running (\w+)')
FAIL_LINE = re.compile(r'pagetouch: FAIL[^\n]*')
LAST_PASS = re.compile(r'pagetouch: PASS all (\d+) parts')
LAST_FAIL = re.compile(r'pagetouch: FAIL \d+ of \d+ parts')


def order_problem(parts):
    """What is wrong with the order of the parts, or None."""
    if LAST_PART in parts[:-1]:
        return f'the part {LAST_PART} can stop the kernel, so it must be the last one'
    return None


def is_finished(text):
    """Whether the log holds the last line of pagetouch, or a line that ends the run early."""
    return (LAST_PASS.search(text) is not None or LAST_FAIL.search(text) is not None
            or any(marker in text for marker in FATAL_MARKERS))


def check(text, parts, smp):
    """The checks of a serial log of a run with these parts and this number of cores, and
    the lines that prove them."""
    last = LAST_PASS.search(text)
    passes = [(name, int(pages)) for name, pages in PASS_LINE.findall(text)]
    running = RUNNING.findall(text)
    evidence = {
        'passes': passes,
        'part_started': running[-1] if running else None,
        'cores_online': 1 + len(set(thread_end_boot.CORE_ONLINE.findall(text))),
        'failures': FAIL_LINE.findall(text),
        'fatal_lines': [line for line in text.splitlines() if any(marker in line for marker in FATAL_MARKERS)],
    }
    checks = {
        'program_started': 'pagetouch: arguments' in text,
        'every_core_online': evidence['cores_online'] == smp,
        'every_part_passed': [name for name, _ in passes] == list(parts),
        'every_page_used': all(PARTS.get(name) == pages for name, pages in passes),
        'last_line_passed': last is not None and int(last.group(1)) == len(parts),
        'no_failure_line': not evidence['failures'],
        'no_fatal_line': not evidence['fatal_lines'],
    }
    return checks, evidence


def build_system_image(build, work, logs, output, arguments, mkcdk):
    """The normal GPT system image with pagetouch in the ramdisk. Returns the architecture."""
    arch = sdtransfer_image.read_cache(build)['VALI_ARCH']
    ramdisk_arch = 'arm64' if arch == 'aarch64' else arch
    model_source = ROOT / ('cmake/models/vali-arm64-gpt.yaml' if arch == 'aarch64' else 'cmake/models/vali-gpt.yaml')
    dll = sdtransfer_image.build_program(build, work, arguments, logs / 'program.log', PROGRAM)
    initrd = sdtransfer_image.build_initrd(build, work, dll, ramdisk_arch, logs / 'mkvafs.log', PROGRAM)
    stage = work / 'stage'
    stage.mkdir()
    sdtransfer_image.stage_generic(build, stage, initrd)
    model = work / 'model.yaml'
    model.write_text(model_source.read_text())
    sdhci_card.run_mkcdk(stage, output, sdtransfer_image.GENERIC_IMAGE_SIZE, model, logs / 'mkcdk-system.log', mkcdk)
    if not output.exists() or output.stat().st_size == 0:
        raise SystemExit(f'mkcdk did not build {output}, see {logs}')
    return arch


def watch(process, out, timeout):
    """Follows the serial log until pagetouch is finished, QEMU ends or the time
    runs out. Returns what was seen and the log."""
    seen = {'qemu_exited_by_itself': False, 'timed_out': True}
    started = time.monotonic()
    while time.monotonic() - started < timeout:
        if process.poll() is not None:
            seen.update(qemu_exited_by_itself=True, qemu_exit_code=process.returncode, timed_out=False)
            break
        if is_finished(thread_end_boot.read_log(out)):
            seen['timed_out'] = False
            # Give a panic that follows the last line time to reach the log.
            time.sleep(2)
            break
        time.sleep(1)
    seen['seconds'] = round(time.monotonic() - started, 1)
    power_boot.stop(process)
    return seen, thread_end_boot.read_log(out)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--build', type=Path, required=True, help='OS build directory after make install_prepare')
    parser.add_argument('--output', type=Path, required=True, help='New directory for the image and run artifacts')
    parser.add_argument('--firmware', type=Path, required=True, help='Read-only UEFI code image')
    parser.add_argument('--firmware-vars', type=Path, required=True, help='UEFI variables template, copied')
    parser.add_argument('--qemu', type=Path, help='QEMU executable (default: /usr/bin/qemu-system-<arch>)')
    parser.add_argument('--mkcdk', type=Path, help='mkcdk executable. Defaults to mkcdk from PATH')
    parser.add_argument('--smp', type=int, default=4, help='Number of cores (default: 4)')
    parser.add_argument('--timeout', type=int, default=600, help='Seconds until a run without a last line fails')
    parser.add_argument('--parts', nargs='+', choices=list(PARTS), default=list(DEFAULT_PARTS),
                        help=f'The parts to run, in order (default: {" ".join(DEFAULT_PARTS)})')
    parser.add_argument('--keep-images', action='store_true', help='Keep the system image after the run')
    args = parser.parse_args()
    signal.signal(signal.SIGTERM, power_boot.exit_on_sigterm)
    problem = order_problem(args.parts)
    if problem is not None:
        parser.error(problem)

    build = args.build.resolve()
    if sdtransfer_image.read_cache(build)['VALI_PLATFORM'] == 'rpi':
        parser.error('a Raspberry Pi build is not supported, use a generic build')
    mkcdk = sdhci_card.find_mkcdk(args.mkcdk)
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    logs = out / 'logs'
    logs.mkdir()
    arguments = ' '.join([str(DELAY_SECONDS)] + args.parts)
    system = out / 'system.img'
    try:
        with tempfile.TemporaryDirectory(prefix='vali-pagetouch-', dir=out) as directory:
            arch = build_system_image(build, Path(directory), logs, system, arguments, mkcdk)

        executable = args.qemu or Path('/usr/bin/qemu-system-' + ('aarch64' if arch == 'aarch64' else 'x86_64'))
        version = subprocess.run([str(executable), '--version'], check=True, capture_output=True, text=True).stdout
        (out / 'qemu-version.txt').write_text(version)
        shutil.copyfile(args.firmware_vars, out / 'vars.fd')
        command = thread_end_boot.qemu_command(executable, arch, out, system, args.firmware, args.smp)
        (out / 'command.json').write_text(json.dumps(command, indent=2))

        with (out / 'qemu.log').open('w') as log:
            # QEMU's temporary disk snapshot must be writable even when the
            # host's default /var/tmp is not.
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
            system.unlink(missing_ok=True)

    checks, evidence = check(text, args.parts, args.smp)
    checks['qemu_did_not_exit'] = not seen['qemu_exited_by_itself']
    checks['finished_in_time'] = not seen['timed_out']
    result = {'arch': arch, 'smp': args.smp, 'program_arguments': arguments, 'mkcdk': mkcdk,
              'seen': seen, 'evidence': evidence, 'checks': checks, 'pass': all(checks.values())}
    (out / 'results.json').write_text(json.dumps(result, indent=2))
    print(json.dumps({'arch': arch, 'smp': args.smp, 'seen': seen, 'checks': checks, 'evidence': evidence}, indent=2),
          flush=True)
    if not result['pass']:
        raise SystemExit('page touch boot test failed; inspect ' + str(out))


if __name__ == '__main__':
    main()
