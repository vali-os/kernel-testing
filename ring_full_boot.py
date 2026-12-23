"""Boot Vali on QEMU with the ring full test (testing/target/ringfull).

Every program has a ring of 16 KiB in which the kernel puts the messages for it.
The test fills such rings and checks that a program that does not read holds up
nobody else, and that no message is lost or comes twice. ringfull.c describes the
six cases.

The runner builds its own system images from a build directory after make
install_prepare: the normal GPT model with two programs added to the initial
ramdisk, the service ringfull and the console program ringclient. It generates
the code of their contract (ringfull.gr) with the generator of this source tree.

The cases are run in groups, and each group has its own image and its own boot.
The cases 1 and 2 share a boot, as case 2 reads the answers that case 1 left
unread. The same is true for 3 and 4, where case 4 ends the subscriber of case 3.
A kernel with the old send can damage memory in these cases, so no group can
disturb another one.

A case has one of these results:

    pass     its PASS line is in the log
    fail     its FAIL line is in the log
    crash    the kernel or a program crashed while the case ran
    hang     the test did not end in time while the case ran
    busy     the test ended, but a core of the guest is still at full load. The
             last case of the group gets this result in place of a pass
    ended    QEMU ended by itself while the case ran
    missing  the boot ended before the case started, or before its result

The kernel drops log messages when they come faster than it prints them. A kernel
with the old send can log thousands of errors per second, so a line of the test can be
missing. log_messages_dropped in results.json tells how many messages are gone.

A call must be answered within 100 ms, so run this on a quiet host. With more work than
cores on the host, the cases 1, 3 and 4 can fail because "the service answered every call,
but some of them late". results.json has the load of the host as host_load.

Everything but pass counts as failed. The run passes when no case failed. With
--expect-fail it passes when exactly the named cases failed, which is how the
defect of a tree without the fix is recorded.

The images are deleted after the run unless --keep-images is given. results.json
in --output holds the results and the lines that prove them. Each group has a
directory with its serial log.
"""
import argparse
from collections import Counter, namedtuple
import json
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time

import client_reader_boot
import power_boot
import sdhci_card
import sdtransfer_image
import thread_end_boot

ROOT = Path(__file__).resolve().parents[1]
PROGRAM = sdtransfer_image.Program('ringfull', ('ringfull.c',), 'RINGFULL_ARGUMENTS')
CLIENT_SOURCES = ('calls.c', 'children.c', 'ringclient.c')
CLIENT_FILE = 'ringclient.run'
CONTRACT = PROGRAM.directory / 'ringfull.gr'
GENERATOR = ROOT / 'librt/libgracht/generator/parser.py'

# A boot of the test: the name that ringfull.c gets, and its cases in order.
Group = namedtuple('Group', ('name', 'cases'))
GROUPS = (Group('flood', (1, 2)), Group('subscriber', (3, 4)), Group('end', (5,)), Group('waiters', (6,)))
CASES = tuple(case for group in GROUPS for case in group.cases)

# Seconds ringfull waits before the first case, so the boot can finish.
DELAY_SECONDS = 5

# How often the load is measured after the test, 5 seconds each time, until the guest is
# idle. The boot can still have work to do on a busy host. A program that spins never stops.
IDLE_TRIES = 6

# A QEMU thread above this share of a host core counts as busy.
BUSY_PERCENT = client_reader_boot.BUSY_PERCENT

FATAL_MARKERS = thread_end_boot.FATAL_MARKERS
PASS_LINE = re.compile(r'ringfull: PASS case (\d+)')
FAIL_LINE = re.compile(r'ringfull: FAIL case (\d+) ([^\r\n]*)')
STOP_LINE = re.compile(r'ringfull: FAIL (?!case |\d+ cases)[^\r\n]*')
LAST_LINE = re.compile(r'ringfull: (?:PASS all|FAIL \d+ cases)')
RUNNING = re.compile(r'ringfull: running case (\d+)')
DETAIL_LINE = re.compile(r'ringfull: (case \d+: [^\r\n]*)')
RECEIVER_LINE = re.compile(r'receiver', re.IGNORECASE)

# Warnings and errors of the rest of the system. The number before the dash is the core.
PROBLEM_LINE = re.compile(r'\[(?:warn|error)-[^\]]*\] ([^\r\n]*)')
PROBLEMS_KEPT = 15


def parse_cases(text):
    """Turns "1,3" into a sorted tuple of case numbers."""
    try:
        cases = tuple(sorted({int(word) for word in text.split(',')}))
    except ValueError:
        raise argparse.ArgumentTypeError(f'"{text}" is not a list of cases such as 1,3')
    if not set(cases) <= set(CASES):
        raise argparse.ArgumentTypeError(f'"{text}" names a case that is not one of {", ".join(map(str, CASES))}')
    return cases


def is_finished(text):
    """Whether the log holds the last line of the test, or a line that ends the run early."""
    return (LAST_LINE.search(text) is not None or STOP_LINE.search(text) is not None
            or any(marker in text for marker in FATAL_MARKERS))


def running_case(text):
    """The number of the case that started last, or None."""
    started = RUNNING.findall(text)
    return int(started[-1]) if started else None


def first_fatal(text):
    """The position of the first line of a crash, or None."""
    positions = [text.find(marker) for marker in FATAL_MARKERS if marker in text]
    return min(positions) if positions else None


def judge(text, group, seen):
    """The result of each case of a group, as {case: (result, reason)}.

    seen holds what watch saw: timed_out, qemu_exited_by_itself, and busy_after,
    which is whether a core was at full load after the last line."""
    passed = {int(case) for case in PASS_LINE.findall(text)}
    failed = {int(case): reason for case, reason in FAIL_LINE.findall(text)}
    stops = STOP_LINE.findall(text)
    crash = first_fatal(text)
    results = {}
    for case in group.cases:
        if case in failed:
            results[case] = ('fail', failed[case])
        elif case in passed:
            results[case] = ('pass', '')
        else:
            results[case] = ('missing', stops[0] if stops else 'the log has no result of this case')

    # What ended the boot belongs to the case that ran at that time.
    if crash is not None:
        line = text[text.rfind('\n', 0, crash) + 1:].splitlines()[0]
        case = running_case(text[:crash]) or group.cases[0]
        results[case] = ('crash', line)
    elif seen['qemu_exited_by_itself']:
        case = running_case(text) or group.cases[0]
        results[case] = ('ended', 'QEMU ended by itself')
    elif seen['timed_out']:
        case = running_case(text) or group.cases[0]
        results[case] = ('hang', f'no last line after {seen["seconds"]} seconds')
    elif seen['busy_after'] and results[group.cases[-1]][0] == 'pass':
        results[group.cases[-1]] = ('busy', 'a core of the guest is at full load after the test')
    return results


def evidence(text):
    """The lines of a log that show how the cases went."""
    start = RUNNING.search(text)
    rest = text[start.start():] if start else ''
    others = [line for line in rest.splitlines() if 'ringfull: ' not in line]
    problems = Counter(re.sub(r'\d+', 'N', match.group(1)) for match in map(PROBLEM_LINE.search, others) if match)
    return {
        'details': DETAIL_LINE.findall(text),
        'fatal_lines': [line for line in text.splitlines() if any(marker in line for marker in FATAL_MARKERS)],
        # The line that a program logs about a receiver that does not read, if it has one.
        'receiver_lines': [line for line in others if RECEIVER_LINE.search(line)][:PROBLEMS_KEPT],
        # Other warnings and errors since the first case, with N for each number.
        'problems': dict(problems.most_common(PROBLEMS_KEPT)),
        'log_messages_dropped': sum(int(count) for count in thread_end_boot.DROPPED.findall(text)),
    }


def is_expected(results, expect_fail):
    """Whether exactly the cases of expect_fail failed. results maps a case to (result, reason)."""
    return {case for case, (result, _) in results.items() if result != 'pass'} == set(expect_fail)


def build_programs(build, work, arguments, log):
    """Generates the contract, then compiles and links both programs. Returns the
    paths of the service and of the client."""
    generated = work / 'contract'
    generated.mkdir()
    compiler, target = sdtransfer_image.service_flags(build)
    flags = [compiler] + target + ['-fms-extensions', '-ffreestanding', '-nostdlib', '-nostdlibinc', '-O2', '-Wall',
                                   '-Werror', '-Wno-address-of-packed-member', '-Wno-unused-function']
    includes = ['-I' + str(ROOT / 'librt' / name / 'include') for name in
                ('libc', 'libos', 'libddk', 'libds', 'libgracht')]
    includes += ['-I' + str(build / 'protocols'), '-I' + str(generated)]
    libraries = [str(build / 'lib' / library) for library in sdtransfer_image.LINK_LIBRARIES]
    service = work / f'{PROGRAM.name}.dll'
    client = work / CLIENT_FILE

    with log.open('w') as handle:
        def run(command):
            handle.write(' '.join(command) + '\n')
            handle.flush()
            subprocess.run(command, check=True, stdout=handle, stderr=subprocess.STDOUT, timeout=300)

        def compile_all(sources):
            objects = []
            for source in sources:
                objects.append(str(work / (source.name + '.obj')))
                run(flags + [f'-D{PROGRAM.arguments_define}="{arguments}"'] + includes +
                    ['-c', str(source), '-o', objects[-1]])
            return objects

        run([sys.executable, '-B', str(GENERATOR), '--service', str(CONTRACT), '--out', str(generated), '--lang-c',
             '--client', '--server'])
        objects = compile_all([PROGRAM.directory / source for source in PROGRAM.sources] +
                              [generated / 'test_ringfull_service_server.c'])
        run(flags + ['-D_DLL', '-shared', '-Xlinker', '-lldmap',
                     '-Xlinker', f'-entry:{sdtransfer_image.ENTRY_POINTS[PROGRAM.kind]}',
                     '-Xlinker', f'-implib:{work / (PROGRAM.name + ".dll.lib")}', '-o', str(service)] +
            objects + libraries)
        objects = compile_all([PROGRAM.directory / source for source in CLIENT_SOURCES] +
                              [generated / 'test_ringfull_service_client.c'])
        run(flags + ['-Xlinker', '-lldmap', '-o', str(client)] + objects + libraries)
    return service, client


def build_system_image(build, work, logs, output, arguments, mkcdk):
    """The normal GPT system image with both programs in the ramdisk."""
    arch = sdtransfer_image.read_cache(build)['VALI_ARCH']
    ramdisk_arch = 'arm64' if arch == 'aarch64' else arch
    model_source = ROOT / ('cmake/models/vali-arm64-gpt.yaml' if arch == 'aarch64' else 'cmake/models/vali-gpt.yaml')
    service, client = build_programs(build, work, arguments, logs / 'program.log')
    initrd = sdtransfer_image.build_initrd(build, work, service, ramdisk_arch, logs / 'mkvafs.log', PROGRAM,
                                           extra_files=[(client, f'bin/{CLIENT_FILE}')])
    stage = work / 'stage'
    stage.mkdir()
    sdtransfer_image.stage_generic(build, stage, initrd)
    model = work / 'model.yaml'
    model.write_text(model_source.read_text())
    sdhci_card.run_mkcdk(stage, output, sdtransfer_image.GENERIC_IMAGE_SIZE, model, logs / 'mkcdk-system.log', mkcdk)
    if not output.exists() or output.stat().st_size == 0:
        raise SystemExit(f'mkcdk did not build {output}, see {logs}')


def watch(process, out, timeout):
    """Follows the serial log until the test is finished, QEMU ends or the time
    runs out. Meanwhile it counts, for each case, the seconds in which a core of
    the guest was at full load. Returns what was seen and the log."""
    seen = {'qemu_exited_by_itself': False, 'timed_out': True, 'busy_after': False}
    busy = Counter()
    started = time.monotonic()
    before, measured = client_reader_boot.thread_seconds(process), started
    while time.monotonic() - started < timeout and process.poll() is None:
        time.sleep(1)
        now = time.monotonic()
        used = client_reader_boot.thread_seconds(process)
        text = thread_end_boot.read_log(out)
        case = running_case(text)
        load = max((used[name] - before.get(name, 0) for name in used), default=0) / (now - measured)
        if case is not None and 100 * load >= BUSY_PERCENT:
            busy[case] += now - measured
        before, measured = used, now
        if is_finished(text):
            seen['timed_out'] = False
            break
    seen['seconds'] = round(time.monotonic() - started, 1)

    if not seen['timed_out'] and process.poll() is None:
        # This also gives a panic that follows the last line time to reach the log.
        for _ in range(IDLE_TRIES):
            seen['load_after'] = client_reader_boot.measure_load(process)
            seen['busy_after'] = any(percent >= BUSY_PERCENT for percent in seen['load_after'].values())
            if not seen['busy_after'] or process.poll() is not None:
                break
    if process.poll() is not None:
        seen.update(qemu_exited_by_itself=True, qemu_exit_code=process.returncode)
    seen['host_load'] = round(os.getloadavg()[0], 1)
    seen['busy_seconds'] = {case: round(seconds) for case, seconds in sorted(busy.items())}
    power_boot.stop(process)
    return seen, thread_end_boot.read_log(out)


def run_group(group, args, build, arch, mkcdk, executable, out):
    """Builds the image of a group and boots it. Returns the results of its cases and the evidence."""
    logs = out / 'logs'
    logs.mkdir(parents=True)
    system = out / 'system.img'
    try:
        with tempfile.TemporaryDirectory(prefix='vali-ring-full-', dir=out) as directory:
            build_system_image(build, Path(directory), logs, system, f'{DELAY_SECONDS} {group.name}', mkcdk)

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
    return judge(text, group, seen), {'seen': seen, **evidence(text)}


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--build', type=Path, required=True, help='OS build directory after make install_prepare')
    parser.add_argument('--output', type=Path, required=True, help='New directory for the images and run artifacts')
    parser.add_argument('--firmware', type=Path, required=True, help='Read-only UEFI code image')
    parser.add_argument('--firmware-vars', type=Path, required=True, help='UEFI variables template, copied')
    parser.add_argument('--qemu', type=Path, help='QEMU executable (default: /usr/bin/qemu-system-<arch>)')
    parser.add_argument('--mkcdk', type=Path, help='mkcdk executable. Defaults to mkcdk from PATH')
    parser.add_argument('--smp', type=int, default=4, help='Number of cores (default: 4)')
    parser.add_argument('--timeout', type=int, default=400, help='Seconds until a boot without a last line fails')
    parser.add_argument('--cases', type=parse_cases, default=CASES, metavar='N[,N]',
                        help='The cases to run. The other case of the same group runs as well (default: all)')
    parser.add_argument('--expect-fail', type=parse_cases, default=(), metavar='N[,N]',
                        help='The run passes only when exactly these cases fail')
    parser.add_argument('--keep-images', action='store_true', help='Keep the system images after the run')
    args = parser.parse_args()
    signal.signal(signal.SIGTERM, power_boot.exit_on_sigterm)

    groups = [group for group in GROUPS if set(group.cases) & set(args.cases)]
    if not set(args.expect_fail) <= {case for group in groups for case in group.cases}:
        parser.error('--expect-fail names a case that does not run')
    build = args.build.resolve()
    cache = sdtransfer_image.read_cache(build)
    if cache['VALI_PLATFORM'] == 'rpi':
        parser.error('a Raspberry Pi build is not supported, use a generic build')
    arch = cache['VALI_ARCH']
    mkcdk = sdhci_card.find_mkcdk(args.mkcdk)
    executable = args.qemu or Path('/usr/bin/qemu-system-' + ('aarch64' if arch == 'aarch64' else 'x86_64'))
    version = subprocess.run([str(executable), '--version'], check=True, capture_output=True, text=True).stdout
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    (out / 'qemu-version.txt').write_text(version)

    results = {}
    boots = {}
    for group in groups:
        group_results, boots[group.name] = run_group(group, args, build, arch, mkcdk, executable, out / group.name)
        for case, (result, reason) in group_results.items():
            print(f'case {case} {"PASS" if result == "pass" else "FAIL"} ({result}) {reason}'.rstrip(), flush=True)
        results.update(group_results)

    passed = is_expected(results, args.expect_fail)
    (out / 'results.json').write_text(json.dumps({
        'arch': arch, 'smp': args.smp, 'mkcdk': mkcdk, 'expect_fail': args.expect_fail,
        'cases': {case: {'result': result, 'reason': reason} for case, (result, reason) in results.items()},
        'boots': boots, 'pass': passed}, indent=2))
    if not passed:
        wanted = f'cases {", ".join(map(str, args.expect_fail))} to fail' if args.expect_fail else 'every case to pass'
        raise SystemExit(f'ring full boot test failed, expected {wanted}; inspect {out}')
    print('ring_full_boot: PASS')


if __name__ == '__main__':
    main()
