"""Boot Vali on QEMU with the user pointer test (testing/target/useraccess).

The program passes good and wrong pointers to system calls that copy to or from its memory,
and measures how long such calls take (docs/x86-no-execute-design.md, sections 5.10 and 6.4):

  pointers  wrong pointers give an error, and good ones work
  fresh     memory that was never touched works too (--fresh refused for a kernel from before
            stage 4, whose copies looked at the pages first)
  unmap     a second thread frees the memory during the calls
  flags     calls with the flag AC set, on AMD64 only
  cost      the time of 13 calls. It only runs when --parts names it

The runner builds its own system image from an AMD64 or generic AArch64 build directory
after make install_prepare: the normal GPT model with useraccess added to the initial
ramdisk as a service. It changes nothing in the build directory.

The run passes when useraccess logs a PASS line for every part with the right number of
calls, and its last line, every core is online, and the log has no FAIL line of it and no
kernel panic. A run without the last line fails at --timeout.

Measuring: use --parts cost --smp 1 --kvm --runs 5, once with the build from before a change
and once with the one from after it, on the same machine and at about the same load. Each boot
measures 200 batches of each call, in turns, so a slow moment of the machine hits every
call. results.json has the median of each boot in ns for one call. The speed of a loaded
machine changes from boot to boot by far more than a change of the kernel does, so each median
is also divided by the one of the call "nothing" in the same boot. That call copies nothing
and does nothing. The numbers of the software CPU of QEMU say nothing about a real one.

  useraccess_boot.py --compare BEFORE/results.json AFTER/results.json

prints both. A difference only counts when this quotient is lower in every boot of one side
than in every boot of the other. With five boots on each side, chance alone does that in 1 of
126 comparisons. The other calls that copy nothing must show no difference. When they do,
something else has changed too. A change to the entry of every system call also changes the
call "nothing", and then only the times in ns can show it. No number makes a run fail.

The system image is deleted after the runs unless --keep-images is given.
results.json in --output holds the checks and the lines that prove them.
"""
import argparse
import json
import os
from pathlib import Path
import re
import shutil
import signal
import statistics
import subprocess
import tempfile
import time

import power_boot
import sdhci_card
import sdtransfer_image
import thread_end_boot
import xstate_boot

ROOT = Path(__file__).resolve().parents[1]
PROGRAM = sdtransfer_image.Program('useraccess', ('useraccess.c',), 'USERACCESS_ARGUMENTS')

# Seconds useraccess waits before the first part, so the boot can finish first.
DELAY_SECONDS = 5

# The parts of useraccess.c, and the number in the PASS line of each one.
PARTS = {'pointers': 7, 'fresh': 7, 'unmap': 256, 'flags': 1000, 'cost': 13}
DEFAULT_PARTS = {'amd64': ('pointers', 'fresh', 'unmap', 'flags'), 'aarch64': ('pointers', 'fresh', 'unmap')}
AMD64_PARTS = ('flags',)

# The kernel fills such memory since its copies take no lock. An older one refuses it.
DEFAULT_FRESH = 'works'

# The calls of the part cost, and what the kernel copies for each with its copy functions. The
# ones with 'nothing' read or write the memory of the program without these functions, or not
# at all.
COSTS = {
    'nothing': 'nothing', 'clock': 'nothing', 'wake': 'nothing',
    'wait': 'nothing', 'wait-deadline': 'reads 16 bytes',
    'event': 'nothing', 'event-deadline': 'reads 16 bytes',
    'send-64': 'nothing', 'send-64-deadline': 'reads 16 bytes', 'send-4096': 'nothing',
    'query-1': 'writes 4 bytes', 'query-64': 'writes 256 bytes', 'query-1024': 'writes 256 bytes 16 times',
}
# The call that the others are compared with.
CONTROL = 'nothing'
BATCHES = 200

FATAL_MARKERS = thread_end_boot.FATAL_MARKERS
PASS_LINE = re.compile(r'useraccess: PASS (\w+) calls=(\d+)')
FRESH_LINE = re.compile(r'useraccess: fresh memory (works|is refused)')
RUNNING = re.compile(r'useraccess: running (\w+)')
COST_LINE = re.compile(r'useraccess: cost ([\w-]+) calls=(\d+) batches=(\d+) batch ns min=(\d+) low=(\d+) median=(\d+) high=(\d+)')
FAIL_LINE = re.compile(r'useraccess: FAIL[^\n]*')
LAST_PASS = re.compile(r'useraccess: PASS all (\d+) parts')
LAST_FAIL = re.compile(r'useraccess: FAIL \d+ of \d+ parts')


def is_finished(text):
    """Whether the log holds the last line of useraccess, or a line that ends the run early."""
    return (LAST_PASS.search(text) is not None or LAST_FAIL.search(text) is not None
            or any(marker in text for marker in FATAL_MARKERS))


def read_costs(text):
    """The times of the part cost, in ns for one call."""
    costs = {}
    for name, calls, batches, *times in COST_LINE.findall(text):
        values = [round(int(value) / int(calls), 1) for value in times]
        costs[name] = {'batches': int(batches), **dict(zip(('min', 'low', 'median', 'high'), values))}
    return costs


def check(text, parts, smp, fresh):
    """The checks of a serial log of a run with these parts and this number of cores, and
    the lines that prove them. fresh is what the kernel must do with memory that was never
    touched: 'works' or 'refused'."""
    last = LAST_PASS.search(text)
    passes = [(name, int(calls)) for name, calls in PASS_LINE.findall(text)]
    running = RUNNING.findall(text)
    evidence = {
        'passes': passes,
        'part_started': running[-1] if running else None,
        'fresh': [answer.removeprefix('is ') for answer in FRESH_LINE.findall(text)],
        'costs': read_costs(text),
        'cores_online': 1 + len(set(thread_end_boot.CORE_ONLINE.findall(text))),
        'failures': FAIL_LINE.findall(text),
        'fatal_lines': [line for line in text.splitlines() if any(marker in line for marker in FATAL_MARKERS)],
    }
    checks = {
        'program_started': 'useraccess: arguments' in text,
        'every_core_online': evidence['cores_online'] == smp,
        'every_part_passed': [name for name, _ in passes] == list(parts),
        'every_call_made': all(PARTS.get(name) == calls for name, calls in passes),
        'fresh_memory_as_expected': 'fresh' not in parts or evidence['fresh'] == [fresh],
        # The numbers must be there. Nothing judges them.
        'cost_reported': 'cost' not in parts or (
            set(evidence['costs']) == set(COSTS) and all(cost['batches'] == BATCHES for cost in evidence['costs'].values())),
        'last_line_passed': last is not None and int(last.group(1)) == len(parts),
        'no_failure_line': not evidence['failures'],
        'no_fatal_line': not evidence['fatal_lines'],
    }
    return checks, evidence


def summarize(boots):
    """The times of several boots. Each one is a dictionary of read_costs."""
    summary = {}
    for name in COSTS:
        measured = [boot for boot in boots if name in boot and CONTROL in boot]
        if measured:
            quotients = [round(boot[name]['median'] / boot[CONTROL]['median'], 3) for boot in measured]
            summary[name] = {'median_ns': round(statistics.median(boot[name]['median'] for boot in measured), 1),
                             'medians_ns': [boot[name]['median'] for boot in measured],
                             'relative': round(statistics.median(quotients), 3), 'lowest': min(quotients),
                             'highest': max(quotients)}
    return summary


def compare(before, after):
    """Lines that compare two summaries."""
    lines = [f'{"call":18}{"copies":27}{"before ns":>10}{"after ns":>10}{"before":>9} {"range":>15}{"after":>9} {"range":>15}{"change":>9}']
    for name, copies in COSTS.items():
        if name not in before or name not in after:
            continue
        old, new = before[name], after[name]
        if new['highest'] < old['lowest']:
            verdict = 'faster'
        elif new['lowest'] > old['highest']:
            verdict = 'slower'
        else:
            verdict = 'no difference shown'
        ranges = [f'{side["lowest"]}-{side["highest"]}' for side in (old, new)]
        change = (new['relative'] - old['relative']) / old['relative'] * 100
        lines.append(f'{name:18}{copies:27}{old["median_ns"]:>10}{new["median_ns"]:>10}{old["relative"]:>9} {ranges[0]:>15}'
                     f'{new["relative"]:>9} {ranges[1]:>15}{change:>+8.1f}%  {verdict}')
    return lines


def compare_files(paths):
    """Compares the results.json of two runs with the part cost."""
    results = [json.loads(path.read_text()) for path in paths]
    for path, result in zip(paths, results):
        if not result['pass'] or not result['cost']:
            raise SystemExit(f'{path} is of a run that failed or did not measure')
    for key in ('host', 'arch', 'kvm', 'smp'):
        if results[0][key] != results[1][key]:
            raise SystemExit(f'the two runs cannot be compared: {key} is {results[0][key]!r} and {results[1][key]!r}')
    counts = [len(result['boots']) for result in results]
    print(f'{counts[0]} boots before and {counts[1]} after on {results[0]["host"]}')
    for name, result in zip(('before', 'after'), results):
        print(f'load of the machine {name}: {", ".join(str(boot["load"]) for boot in result["boots"])}')
    print('\n'.join(compare(results[0]['cost'], results[1]['cost'])))


def host_name():
    """The CPU model of this machine."""
    match = re.search(r'^model name\s*:\s*(.+)$', Path('/proc/cpuinfo').read_text(), re.M)
    return match[1] if match else 'an unknown CPU'


def build_system_image(build, arch, work, logs, output, arguments, mkcdk):
    """The normal GPT system image with useraccess in the ramdisk."""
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


def watch(process, out, timeout):
    """Follows the serial log until useraccess is finished, QEMU ends or the time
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


def boot(args, arch, executable, out, system, parts):
    """Boots the image once with its files in the directory out. Returns the result."""
    out.mkdir()
    shutil.copyfile(args.firmware_vars, out / 'vars.fd')
    command = thread_end_boot.qemu_command(executable, arch, out, system, args.firmware, args.smp)
    if args.kvm:
        command = xstate_boot.use_kvm(command)
    (out / 'command.json').write_text(json.dumps(command, indent=2))
    load = os.getloadavg()[0]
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

    checks, evidence = check(text, parts, args.smp, args.fresh)
    checks['qemu_did_not_exit'] = not seen['qemu_exited_by_itself']
    checks['finished_in_time'] = not seen['timed_out']
    return {'load': round(load, 1), 'seen': seen, 'checks': checks, 'evidence': evidence, 'pass': all(checks.values())}


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--compare', type=Path, nargs=2, metavar=('BEFORE', 'AFTER'),
                        help='Compare the times in two results.json and boot nothing')
    parser.add_argument('--build', type=Path, help='OS build directory after make install_prepare')
    parser.add_argument('--output', type=Path, help='New directory for the image and run artifacts')
    parser.add_argument('--firmware', type=Path, help='Read-only UEFI code image')
    parser.add_argument('--firmware-vars', type=Path, help='UEFI variables template, copied')
    parser.add_argument('--qemu', type=Path, help='QEMU executable (default: /usr/bin/qemu-system-<arch>)')
    parser.add_argument('--mkcdk', type=Path, help='mkcdk executable. Defaults to mkcdk from PATH')
    parser.add_argument('--smp', type=int, default=4, help='Number of cores (default: 4)')
    parser.add_argument('--timeout', type=int, default=600, help='Seconds until a boot without a last line fails')
    parser.add_argument('--parts', nargs='+', choices=list(PARTS), help='The parts to run, in order (default: all but cost)')
    parser.add_argument('--fresh', choices=('works', 'refused'), default=DEFAULT_FRESH,
                        help=f'What the kernel must do with memory that was never touched (default: {DEFAULT_FRESH})')
    parser.add_argument('--kvm', action='store_true', help='Run QEMU with KVM and the CPU of the host. For the part cost')
    parser.add_argument('--runs', type=int, default=1, help='Boot the same image this many times (default: 1)')
    parser.add_argument('--keep-images', action='store_true', help='Keep the system image after the run')
    args = parser.parse_args()
    if args.compare:
        compare_files(args.compare)
        return
    for name in ('build', 'output', 'firmware', 'firmware_vars'):
        if getattr(args, name) is None:
            parser.error(f'--{name.replace("_", "-")} is needed for a run')

    build = args.build.resolve()
    cache = sdtransfer_image.read_cache(build)
    arch = cache['VALI_ARCH']
    if cache['VALI_PLATFORM'] == 'rpi' or arch not in DEFAULT_PARTS:
        parser.error('use an AMD64 or a generic AArch64 build')
    parts = args.parts or list(DEFAULT_PARTS[arch])
    if arch != 'amd64' and (args.kvm or any(part in AMD64_PARTS for part in parts)):
        parser.error('--kvm and the part flags are for AMD64')
    if 'cost' in parts and args.smp != 1:
        parser.error('the part cost needs --smp 1, so that nothing else runs next to the calls')
    if args.runs < 1:
        parser.error('--runs must be at least 1')
    signal.signal(signal.SIGTERM, power_boot.exit_on_sigterm)

    mkcdk = sdhci_card.find_mkcdk(args.mkcdk)
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    logs = out / 'logs'
    logs.mkdir()
    arguments = ' '.join([str(DELAY_SECONDS), *parts])
    system = out / 'system.img'
    executable = args.qemu or Path('/usr/bin/qemu-system-' + ('aarch64' if arch == 'aarch64' else 'x86_64'))
    version = subprocess.run([str(executable), '--version'], check=True, capture_output=True, text=True).stdout
    (out / 'qemu-version.txt').write_text(version)
    boots = []
    try:
        with tempfile.TemporaryDirectory(prefix='vali-useraccess-', dir=out) as directory:
            build_system_image(build, arch, Path(directory), logs, system, arguments, mkcdk)
        for number in range(1, args.runs + 1):
            boots.append(boot(args, arch, executable, out / f'boot-{number}', system, parts))
            if not boots[-1]['pass']:
                break
    finally:
        if not args.keep_images:
            system.unlink(missing_ok=True)

    result = {'host': host_name(), 'arch': arch, 'smp': args.smp, 'kvm': args.kvm, 'program_arguments': arguments, 'mkcdk': mkcdk,
              'boots': boots, 'cost': summarize([entry['evidence']['costs'] for entry in boots]),
              'pass': len(boots) == args.runs and all(entry['pass'] for entry in boots)}
    (out / 'results.json').write_text(json.dumps(result, indent=2))
    print(json.dumps(result, indent=2), flush=True)
    if not result['pass']:
        raise SystemExit('user pointer boot test failed; inspect ' + str(out))


if __name__ == '__main__':
    main()
