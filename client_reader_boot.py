"""Boot Vali on QEMU with the client reader test (testing/target/clientreader).

Most calls of the C library send a request and sleep until another job of the
program has read the answer. The start-up code has that job (librt/libcrt). The
test checks it in a console program and in a service. It also makes many waits
where the calling job reads the client itself, which must get the execution unit
while the reader is awake.

The runner builds its own system image from a build directory after
make install_prepare: the normal GPT model with two programs added to the
initial ramdisk, the service clientreader and the console program clientconsole.
clientreader starts the console program twice. The second time it returns from
main with an open file.

The run passes when clientreader logs a PASS line for every step and its last
line, both reads of a whole file return its size and the right sum, the checks of
ungetc, fwrite, update mode, fseek, append mode and fclose logged their line, the
kernel wrote and read a structure that lies in two mappings, and the log has no
FAIL line of it and no crash. No console process may be left
either. processd must log that the primary thread of each one is gone, and after
the test no thread of QEMU may be busy, as a job that spins keeps a core of the
guest at full load.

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
PROGRAM = sdtransfer_image.Program('clientreader', ('waits.c', 'clientreader.c'), 'CLIENTREADER_ARGUMENTS',
                                   protocol_sources=('sys_process_service_client.c',))
CONSOLE_SOURCES = ('waits.c', 'clientconsole.c')
CONSOLE_FILE = 'clientconsole.run'

# The file that clientconsole.c reads to its end, in the build directory. It must
# be smaller than the __READ_BYTES of that program.
READ_FILE = 'deploy/hdd/system/services/netd.yaml'

# Seconds clientreader waits before the first step, so the boot can finish.
DELAY_SECONDS = 5

# Seconds processd gets to see the end of the console processes, and seconds the
# load of the idle guest is measured for.
EXIT_SECONDS = 15
IDLE_SECONDS = 5

# A QEMU thread above this share of a host core counts as busy. A guest core
# whose program spins is close to 100 percent, an idle one is below 10.
BUSY_PERCENT = 50

STEPS = ('console calls', 'console openfile', 'service')
FATAL_MARKERS = thread_end_boot.FATAL_MARKERS
PASS_LINE = re.compile(r'clientreader: PASS (console \w+|service|all)')
FAIL_LINE = re.compile(r'clientreader: FAIL[^\n]*')
LAST_FAIL = re.compile(r'clientreader: FAIL \d+ steps')
RETURNED = re.compile(r'clientreader: process (\d+) \((\w+)\) returned (-?\d+)')
READ_LINE = re.compile(r'clientreader: read \S+ bytes=(\d+) sum=(\d+)')
STDIO_LINES = ('clientreader: characters pushed back were read again', 'clientreader: wrote ',
               'clientreader: changed one byte of ', 'clientreader: every seek reached its byte',
               'clientreader: seek after ungetc, append with seek and full memory passed')
TWO_MAPPINGS = 'clientreader: the kernel wrote and read across two mappings'
NO_NEIGHBOURS = 'clientreader: FAIL found no two neighbouring mappings'
PROCESS_GONE = re.compile(r'PmRemoveExitedProcesses process (\d+) is gone')
PROCESS_STAYS = re.compile(r'PmRemoveExitedProcesses process (\d+) still runs')


def is_finished(text):
    """Whether the log holds the last line of clientreader, or a line that ends the run early."""
    return ('clientreader: PASS all' in text or LAST_FAIL.search(text) is not None
            or any(marker in text for marker in FATAL_MARKERS))


def processes_left(text):
    """The console processes that returned and that processd has not seen the end of."""
    gone = set(PROCESS_GONE.findall(text)) - set(PROCESS_STAYS.findall(text))
    return sorted({process for process, _, _ in RETURNED.findall(text)} - gone)


def check(text, file_bytes, load):
    """The checks of a serial log. file_bytes holds the bytes that the
    console program reads from its file. load maps each QEMU thread to its share of a host
    core after the test, or is None when it was not measured."""
    passes = PASS_LINE.findall(text)
    reads = [(int(size), int(total)) for size, total in READ_LINE.findall(text)]
    evidence = {
        'passes': passes,
        'failures': FAIL_LINE.findall(text),
        'fatal_lines': [line for line in text.splitlines() if any(marker in line for marker in FATAL_MARKERS)],
        'processes': RETURNED.findall(text),
        'processes_left': processes_left(text),
        'reads': reads,
        'load_percent': load,
    }
    checks = {
        'program_started': 'clientreader: arguments' in text,
        'every_step_passed': [name for name in passes if name != 'all'] == list(STEPS),
        'last_line_passed': 'all' in passes,
        'file_content': reads == [(len(file_bytes), sum(file_bytes))] * 2,
        'stdio_checks_passed': all(line in text for line in STDIO_LINES),
        'neighbouring_mappings_found': NO_NEIGHBOURS not in text,
        'copies_across_two_mappings': TWO_MAPPINGS in text,
        'no_process_left': len(evidence['processes']) == 2 and not evidence['processes_left'],
        'guest_is_idle': load is not None and all(percent < BUSY_PERCENT for percent in load.values()),
        'no_failure_line': not evidence['failures'],
        'no_fatal_line': not evidence['fatal_lines'],
    }
    return checks, evidence


def build_console(build, work, log):
    """Compiles and links the console program as the programs under apps/ are. Returns its path."""
    compiler, target = sdtransfer_image.service_flags(build)
    flags = [compiler] + target + ['-fms-extensions', '-ffreestanding', '-nostdlib', '-nostdlibinc', '-O2', '-Wall',
                                   '-Werror', '-Wno-address-of-packed-member', '-Wno-unused-function']
    includes = ['-I' + str(ROOT / 'librt' / name / 'include') for name in
                ('libc', 'libos', 'libddk', 'libds', 'libgracht')] + ['-I' + str(build / 'protocols')]
    objects = []
    program = work / CONSOLE_FILE
    commands = []
    for source in [PROGRAM.directory / name for name in CONSOLE_SOURCES] + [build / 'protocols/sys_process_service_client.c']:
        output = work / f'console-{source.name}.obj'
        commands.append(flags + includes + ['-c', str(source), '-o', str(output)])
        objects.append(str(output))
    commands.append(flags + ['-Xlinker', '-lldmap', '-o', str(program)] + objects +
                    [str(build / 'lib' / library) for library in sdtransfer_image.LINK_LIBRARIES])
    with log.open('w') as handle:
        for command in commands:
            handle.write(' '.join(command) + '\n')
            handle.flush()
            subprocess.run(command, check=True, stdout=handle, stderr=subprocess.STDOUT, timeout=300)
    return program


def build_system_image(build, work, logs, output, mkcdk):
    """The normal GPT system image with both programs in the ramdisk. Returns the architecture."""
    arch = sdtransfer_image.read_cache(build)['VALI_ARCH']
    ramdisk_arch = 'arm64' if arch == 'aarch64' else arch
    model_source = ROOT / ('cmake/models/vali-arm64-gpt.yaml' if arch == 'aarch64' else 'cmake/models/vali-gpt.yaml')
    dll = sdtransfer_image.build_program(build, work, str(DELAY_SECONDS), logs / 'program.log', PROGRAM)
    console = build_console(build, work, logs / 'console.log')
    initrd = sdtransfer_image.build_initrd(build, work, dll, ramdisk_arch, logs / 'mkvafs.log', PROGRAM,
                                           extra_files=[(console, f'bin/{CONSOLE_FILE}')])
    stage = work / 'stage'
    stage.mkdir()
    sdtransfer_image.stage_generic(build, stage, initrd)
    model = work / 'model.yaml'
    model.write_text(model_source.read_text())
    sdhci_card.run_mkcdk(stage, output, sdtransfer_image.GENERIC_IMAGE_SIZE, model, logs / 'mkcdk-system.log', mkcdk)
    if not output.exists() or output.stat().st_size == 0:
        raise SystemExit(f'mkcdk did not build {output}, see {logs}')
    return arch


def thread_seconds(process):
    """The CPU seconds that each thread of QEMU has used, by thread ID."""
    seconds = {}
    for task in Path(f'/proc/{process.pid}/task').iterdir():
        try:
            fields = (task / 'stat').read_text().rpartition(')')[2].split()
        except OSError:
            # The thread ended.
            continue
        seconds[task.name] = (int(fields[11]) + int(fields[12])) / os.sysconf('SC_CLK_TCK')
    return seconds


def measure_load(process):
    """The share of a host core each QEMU thread uses over IDLE_SECONDS, in percent."""
    before = thread_seconds(process)
    started = time.monotonic()
    time.sleep(IDLE_SECONDS)
    elapsed = time.monotonic() - started
    return {name: round(100 * (used - before.get(name, 0)) / elapsed, 1)
            for name, used in thread_seconds(process).items()}


def watch(process, out, timeout):
    """Follows the serial log until clientreader is finished, QEMU ends or the
    time runs out. Then waits for the end of the console processes and measures
    the load. Returns what was seen, the load and the log."""
    seen = {'qemu_exited_by_itself': False, 'timed_out': True}
    load = None
    started = time.monotonic()
    while time.monotonic() - started < timeout and process.poll() is None:
        if is_finished(thread_end_boot.read_log(out)):
            seen['timed_out'] = False
            break
        time.sleep(1)

    exit_limit = time.monotonic() + EXIT_SECONDS
    while (processes_left(thread_end_boot.read_log(out)) and time.monotonic() < exit_limit
           and process.poll() is None):
        time.sleep(1)
    if process.poll() is None:
        load = measure_load(process)
    if process.poll() is not None:
        seen.update(qemu_exited_by_itself=True, qemu_exit_code=process.returncode)
    seen['seconds'] = round(time.monotonic() - started, 1)
    power_boot.stop(process)
    return seen, load, thread_end_boot.read_log(out)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--build', type=Path, required=True, help='OS build directory after make install_prepare')
    parser.add_argument('--output', type=Path, required=True, help='New directory for the image and run artifacts')
    parser.add_argument('--firmware', type=Path, required=True, help='Read-only UEFI code image')
    parser.add_argument('--firmware-vars', type=Path, required=True, help='UEFI variables template, copied')
    parser.add_argument('--qemu', type=Path, help='QEMU executable (default: /usr/bin/qemu-system-<arch>)')
    parser.add_argument('--mkcdk', type=Path, help='mkcdk executable. Defaults to mkcdk from PATH')
    parser.add_argument('--smp', type=int, default=4, help='Number of cores (default: 4)')
    parser.add_argument('--timeout', type=int, default=400, help='Seconds until a run without a last line fails')
    parser.add_argument('--keep-images', action='store_true', help='Keep the system image after the run')
    args = parser.parse_args()
    signal.signal(signal.SIGTERM, power_boot.exit_on_sigterm)

    build = args.build.resolve()
    if sdtransfer_image.read_cache(build)['VALI_PLATFORM'] == 'rpi':
        parser.error('a Raspberry Pi build is not supported, use a generic build')
    mkcdk = sdhci_card.find_mkcdk(args.mkcdk)
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    logs = out / 'logs'
    logs.mkdir()
    system = out / 'system.img'
    try:
        with tempfile.TemporaryDirectory(prefix='vali-client-reader-', dir=out) as directory:
            arch = build_system_image(build, Path(directory), logs, system, mkcdk)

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
                seen, load, text = watch(process, out, args.timeout)
            finally:
                power_boot.stop(process)
    finally:
        if not args.keep_images:
            system.unlink(missing_ok=True)

    checks, evidence = check(text, (build / READ_FILE).read_bytes(), load)
    checks['qemu_did_not_exit'] = not seen['qemu_exited_by_itself']
    checks['finished_in_time'] = not seen['timed_out']
    result = {'arch': arch, 'smp': args.smp, 'mkcdk': mkcdk, 'seen': seen, 'evidence': evidence, 'checks': checks,
              'pass': all(checks.values())}
    (out / 'results.json').write_text(json.dumps(result, indent=2))
    print(json.dumps({'arch': arch, 'smp': args.smp, 'seen': seen, 'checks': checks, 'evidence': evidence}, indent=2),
          flush=True)
    if not result['pass']:
        raise SystemExit('client reader boot test failed; inspect ' + str(out))


if __name__ == '__main__':
    main()
