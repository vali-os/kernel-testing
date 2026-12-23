"""Boot Vali on QEMU, end the driver of the network card and check what follows.

The runner builds its own system image from an AMD64 build directory after
make install_prepare. The image is the normal one with two changes
(testing/target/netdriverend):
  - The driver of the card (--nic) is linked again from its unchanged object
    files, with driver_end.c added. Once netd has a DHCP lease for the card,
    this code ends the driver process with _Exit(77), which runs no cleanup.
  - A second program, the watcher, is added as a service. It asks netd for its
    interfaces before and after that.
The guest runs on a q35 machine. This script is its DHCP server and the only
other host on its link (see ping_boot.py and dhcp_server.py).

deviced must see that the process ended, unbind the device and send a
device_update event. netd must then close the session without its driver and
remove the port. The script checks, from the serial log and on the link:
  1. The adapter ran with link and got the address 10.0.2.15, and the guest
     answered ARP for it.
  2. The driver ended itself, and deviced logged the end with exit code 77 and
     one device.
  3. deviced unbound the device, with its requests returned and its DMA lease
     and bus state released. It did not log that sending the event failed.
     deviced has no line for an event that was sent. The proof is check 4, as
     only this event makes netd remove the port here.
  4. netd removed the port once, with the instance that ran before, and dropped
     the address because the interface was removed.
  5. netd did not attach to the port again, and logged no quarantine, no session
     fault and no bridge fault. A request that could not be sent to the ended
     driver is only counted.
  6. The watcher got answers from netd for 15 more seconds, and netd had no
     interface in that time. The guest no longer answers ARP.
  7. No panic, no crash, and no error line after the end of the driver but the
     one of check 2 and the ones of a DMA stop that deviced tries again.
Every wait has a time limit. A run without the last line of the watcher fails at
--timeout. The result also says, without a check, if deviced started the driver
again and if the guest looked for a DHCP server again.

With --keep-driver the driver does not end. Such a run must fail. It shows that
the checks see a missing event.

The system image is deleted after the run unless --keep-images is given.
results.json in --output holds the checks and the lines that prove them.
"""
import argparse
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import signal
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import dhcp_server  # noqa: E402  The DHCP server and the link to the guest.
import ping_boot  # noqa: E402  The QEMU setup and the frame helpers.
import power_boot  # noqa: E402  Ending QEMU, and the lines that end a run.
import sdhci_card  # noqa: E402  mkcdk.
import sdtransfer_image  # noqa: E402  Building a test program and its ramdisk.

ROOT = Path(__file__).resolve().parents[2]
PROGRAM = sdtransfer_image.Program('netdriverend', ('interface_query.c', 'netdriverend.c'))

# The sources that go into the driver, and the define of --keep-driver.
DRIVER_SOURCES = ('interface_query.c', 'driver_end.c')
KEEP_DEFINE = '-DNETDRIVEREND_KEEP_RUNNING'

# The driver of each network card. usb-net is left out: deviced sends no event
# for a USB device (gap G17 in docs/usb-ethernet-design.md).
DRIVERS = {'virtio': 'virtio-net', 'e1000e': 'e1000e'}

# The exit code of driver_end.c.
EXIT_CODE = 77

# The seconds that the guest may take to answer an ARP request, and the seconds
# without an answer that count as silence.
ANSWER_TIMEOUT = 5.0
SILENCE_TIMEOUT = 2.0

FATAL_MARKERS = power_boot.FATAL_MARKERS + ('Crash at address', 'Crashed at address')

ADAPTER_LINK = re.compile(r'netadapter device=(\d+) port=(\d+) link is up')
ADAPTER_RUNNING = re.compile(r'netadapter device=(\d+) port=(\d+) is running( again)?: instance=(\d+) [^\n]*')
ADDRESS_BOUND = re.compile(r'NET-DHCP: device (\d+) port (\d+) got the address 10\.0\.2\.15/24[^\n]*')
DRIVER_ENDING = re.compile(r'netdriverend: interface (\d+) of device (\d+) is bound, ending the driver')
DRIVER_EXIT = re.compile(r'__DriverExitJob: driver (\d+) \((\S+)\) process (\d+) ended with exit code (-?\d+)'
                         r'( after a crash)?, (\d+) devices')
DEVICE_UNBOUND = re.compile(r'DmDeviceDriverLost: device (\d+) \((\w+)\) is unbound: requests ([\w ]+), '
                            r'DMA lease ([\w ]+), bus state ([\w ]+)')
EVENT_FAILED = re.compile(r'DmDeviceDriverLost: telling the clients that device \d+ is gone failed[^\n]*')
PORT_REMOVED = re.compile(r'netadapter device=(\d+) port=(\d+) was removed: instance=(\d+)')
ADDRESS_LOST = re.compile(r'NET-DHCP: device (\d+) port (\d+) lost the address 10\.0\.2\.15/24: ([^\n]*)')
REATTACH = re.compile(r'[^\n]*(?:reattach in \d+ ms|netadapter device=\d+ port=\d+ is running)[^\n]*')
QUARANTINE = re.compile(r'[^\n]*(?:is quarantined in state|netadapter device=\d+ port=\d+ state=\d+)[^\n]*')
# netd can send a request between the end of the driver and the event. The send
# fails then, which is expected and only counted.
SEND_FAILED = re.compile(r'NET-ADAPTER: device (\d+) port \d+: sending request \d+ failed: -?\d+, it is sent again')
SESSION_FAULT = re.compile(r'[^\n]*(?:NET-ADAPTER: |netadapter device=\d+ port=\d+ session ended)[^\n]*')
BRIDGE_FAULT = re.compile(r'[^\n]*NET-BRIDGE: [^\n]*')
WATCH_BOUND = re.compile(r'netdriverend: watching, interface (\d+) of device (\d+) is bound')
WATCH_GONE = re.compile(r'netdriverend: interface (\d+) of device (\d+) is gone after (\d+) ms')
WATCH_PASS = re.compile(r'netdriverend: PASS [^\n]*')
TEST_FAIL = re.compile(r'netdriverend: FAIL [^\n]*')
# deviced asks the kernel to finish the DMA stop, and the answer is OS_EBUSY (10)
# while a DMA call of the ended process still runs. deviced asks again later. The
# kernel logs the first answer as an error. device_unbound checks that the stop
# worked in the end.
STOP_BUSY = re.compile(r'ScDmaAttachmentCompleteStop: DMAManagerCompleteStop manager \d+, group \d+, '
                       r'epoch \d+ failed: 10$')
ERROR_LINE = re.compile(r'^\d+ \[error-[^\n]*', re.MULTILINE)


def is_finished(text):
    """Whether the log holds the last line of the watcher, or a line that ends the run early."""
    return (WATCH_PASS.search(text) is not None or TEST_FAIL.search(text) is not None
            or any(marker in text for marker in FATAL_MARKERS))


def lines_of(pattern, text):
    """The whole match of every place in text where pattern matches."""
    return [match.group(0).strip() for match in pattern.finditer(text)]


def check_before(text):
    """Check 1, the part in the log. Returns the checks and the (device, instance) of the adapter, or None."""
    running = list(ADAPTER_RUNNING.finditer(text))
    adapter = (running[0].group(1), running[0].group(4)) if len(running) == 1 else None
    device = adapter[0] if adapter else None
    checks = {
        'adapter_ran_once': adapter is not None and running[0].group(2) == '0',
        'link_came_up': any(match.group(1) == device for match in ADAPTER_LINK.finditer(text)),
        'address_bound': any(match.group(1) == device for match in ADDRESS_BOUND.finditer(text)),
    }
    return checks, adapter


def check(text, nic, answered_before, answered_after):
    """The checks of a run, each with the lines that prove it. answered_before and
    answered_after say if the guest answered ARP before and after the driver ended."""
    ending = DRIVER_ENDING.search(text)
    before, after = (text[:ending.start()], text[ending.start():]) if ending else (text, '')
    checks, adapter = check_before(before)
    device, instance = adapter if adapter else (None, None)
    exits = list(DRIVER_EXIT.finditer(after))
    unbound = list(DEVICE_UNBOUND.finditer(after))
    removed = list(PORT_REMOVED.finditer(after))
    lost = list(ADDRESS_LOST.finditer(after))
    gone = WATCH_GONE.search(after)
    watched = WATCH_BOUND.search(text)
    errors = ERROR_LINE.findall(after)
    late_sends = [match.group(0) for match in SEND_FAILED.finditer(after) if match.group(1) == device]
    evidence = {
        'before': lines_of(ADAPTER_LINK, before) + lines_of(ADAPTER_RUNNING, before) + lines_of(ADDRESS_BOUND, before),
        'driver_ending': ending.group(0) if ending else None,
        'driver_exit': lines_of(DRIVER_EXIT, after),
        'device_unbound': lines_of(DEVICE_UNBOUND, after),
        'event_failed': lines_of(EVENT_FAILED, after),
        'port_removed': lines_of(PORT_REMOVED, after),
        'address_lost': lines_of(ADDRESS_LOST, after),
        'watcher': lines_of(WATCH_BOUND, text) + lines_of(WATCH_GONE, text) + lines_of(WATCH_PASS, text),
        'test_failures': TEST_FAIL.findall(text),
        'reattach_lines': lines_of(REATTACH, after),
        'quarantine_lines': lines_of(QUARANTINE, text),
        'session_faults': lines_of(SESSION_FAULT, before)
        + [line for line in lines_of(SESSION_FAULT, after) if not any(line.endswith(sent) for sent in late_sends)],
        'sends_to_the_ended_driver': late_sends,
        'bridge_faults': lines_of(BRIDGE_FAULT, text),
        'fatal_lines': [line for line in text.splitlines() if any(marker in line for marker in FATAL_MARKERS)],
        # The line of the ended driver is an error line, as its exit code is not 0.
        'other_errors': [line for line in errors
                         if DRIVER_EXIT.search(line) is None and STOP_BUSY.search(line) is None],
        'busy_dma_stops': sum(STOP_BUSY.search(line) is not None for line in errors),
        # deviced does not start an ended driver again. processd logs every start on a build with trace.
        'driver_starts_after_the_end': after.count(f'PmCreateProcess(path=/initfs/modules/{DRIVERS[nic]}.dll'),
    }
    checks.update({
        'guest_answered_before': answered_before,
        'driver_ended_itself': ending is not None and ending.group(2) == device,
        'deviced_saw_the_end': len(exits) == 1 and exits[0].group(2).endswith(f'/{DRIVERS[nic]}.dll')
        and exits[0].group(4) == str(EXIT_CODE) and exits[0].group(5) is None and exits[0].group(6) == '1',
        'device_unbound': len(unbound) == 1 and unbound[0].group(1) == device
        and unbound[0].group(3, 4, 5) == ('returned', 'released', 'released'),
        'event_not_failed': not evidence['event_failed'],
        'port_removed_once': len(removed) == 1 and removed[0].group(1, 2, 3) == (device, '0', instance),
        'address_dropped': len(lost) == 1 and lost[0].group(1) == device
        and lost[0].group(3).strip() == 'the interface was removed',
        'no_reattach': not evidence['reattach_lines'],
        'no_quarantine': not evidence['quarantine_lines'],
        'no_session_fault': not evidence['session_faults'],
        'no_bridge_fault': not evidence['bridge_faults'],
        'watcher_saw_the_lease': watched is not None and watched.group(2) == device,
        'watcher_saw_it_gone': gone is not None and gone.group(2) == device,
        'watcher_passed': WATCH_PASS.search(after) is not None,
        'no_test_failure': not evidence['test_failures'],
        'guest_silent_after': not answered_after,
        'no_fatal_line': not evidence['fatal_lines'],
        'no_other_error': not evidence['other_errors'],
    })
    return checks, evidence


def driver_link_command(words, objects, output, implib):
    """The link command of the test driver, from the words of the driver's own link command.

    The output files are replaced, the objects are added and OnLoad is wrapped.
    Everything else stays as the build has it.
    """
    command = []
    replaced = set()
    index = 0
    while index < len(words):
        if words[index] == '-o' and index + 1 < len(words):
            command += ['-o', str(output)]
            replaced.add('output')
            index += 2
            continue
        if words[index].startswith('-implib:'):
            command.append(f'-implib:{implib}')
            replaced.add('implib')
        else:
            command.append(words[index])
        index += 1
    # Without both, the linker would write into the build directory.
    if replaced != {'output', 'implib'}:
        raise SystemExit('the link command of the driver has no output or no import library: ' + ' '.join(words))
    return command + ['-Xlinker', '-wrap:OnLoad'] + [str(path) for path in objects]


def build_driver(build, work, nic, keep_driver, log):
    """Links the driver of the card again with driver_end.c. Returns the DLL."""
    name = DRIVERS[nic]
    links = list((build / 'modules').glob(f'**/CMakeFiles/{name}.dir/link.txt'))
    if len(links) != 1:
        raise SystemExit(f'expected one link command of {name} in {build}/modules, found {len(links)}')
    compiler, target = sdtransfer_image.service_flags(build)
    flags = [compiler] + target + ['-fms-extensions', '-ffreestanding', '-nostdlib', '-nostdlibinc', '-O2', '-Wall',
                                   '-Werror', '-Wno-address-of-packed-member', '-Wno-unused-function']
    flags += ['-I' + str(ROOT / path) for path in ('librt/libc/include', 'librt/libos/include', 'librt/libddk/include',
                                                   'librt/libds/include', 'librt/libgracht/include')]
    flags += ['-I' + str(build / 'protocols')] + ([KEEP_DEFINE] if keep_driver else [])
    objects = []
    output = work / f'{name}.dll'
    with log.open('w') as handle:
        for source in DRIVER_SOURCES:
            objects.append(work / f'driver-{source}.obj')
            command = flags + ['-c', str(PROGRAM.directory / source), '-o', str(objects[-1])]
            run_logged(command, handle)
        command = driver_link_command(shlex.split(links[0].read_text()), objects, output, work / f'{name}.dll.lib')
        # The paths in the link command are relative to the directory above CMakeFiles.
        run_logged(command, handle, cwd=links[0].parents[2])
    return output


def run_logged(command, handle, cwd=None):
    handle.write(' '.join(command) + '\n')
    handle.flush()
    subprocess.run(command, check=True, stdout=handle, stderr=subprocess.STDOUT, timeout=300, cwd=cwd)


def build_system_image(args, build, work, logs, output, mkcdk):
    """The normal GPT system image with the test driver and the watcher in the ramdisk."""
    driver = build_driver(build, work, args.nic, args.keep_driver, logs / 'driver.log')
    name = f'modules/{driver.name}'
    if not (build / 'deploy/hdd/system' / name).is_file():
        raise SystemExit(f'the ramdisk of {build} has no {name}, run make install_prepare')
    dll = sdtransfer_image.build_program(build, work, '', logs / 'program.log', PROGRAM)
    initrd = sdtransfer_image.build_initrd(build, work, dll, 'amd64', logs / 'mkvafs.log', PROGRAM,
                                           extra_files=[(driver, name)])
    stage = work / 'stage'
    stage.mkdir()
    sdtransfer_image.stage_generic(build, stage, initrd)
    model = work / 'model.yaml'
    model.write_text((ROOT / 'cmake/models/vali-gpt.yaml').read_text())
    sdhci_card.run_mkcdk(stage, output, sdtransfer_image.GENERIC_IMAGE_SIZE, model, logs / 'mkcdk-system.log', mkcdk)
    if not output.exists() or output.stat().st_size == 0:
        raise SystemExit(f'mkcdk did not build {output}, see {logs}')


def qemu_command(args, out, link):
    """The command of ping_boot.py on a q35 machine."""
    command = ping_boot.qemu_command(args, out, link)
    command[command.index('-machine') + 1] = 'q35'
    return command


def watch(process, link, serial, deadline):
    """Serves the DHCP client of the guest and follows the log until the watcher is
    finished, QEMU ends or the time runs out. Returns what was seen."""
    seen = {'dhcp_problems': [], 'answered_before': False, 'answered_after': False, 'timed_out': False,
            'dhcp_messages_after_the_end': 0}
    seen['dhcp_problems'] = dhcp_server.serve_until_bound(link, deadline)
    if seen['dhcp_problems']:
        return seen
    # The driver ends 3 seconds after the lease. Until then the guest answers.
    seen['answered_before'] = dhcp_server.ask_address(link, ANSWER_TIMEOUT)
    link.dhcp.clear()
    while not is_finished(serial.read_text(errors='replace')):
        if process.poll() is not None:
            return seen
        if time.monotonic() >= deadline:
            seen['timed_out'] = True
            return seen
        link.receive(0.5)
    seen['answered_after'] = dhcp_server.ask_address(link, SILENCE_TIMEOUT)
    seen['dhcp_messages_after_the_end'] = len(link.dhcp)
    return seen


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--build', type=Path, required=True, help='AMD64 build directory after make install_prepare')
    parser.add_argument('--output', type=Path, required=True, help='New directory for the image and run artifacts')
    parser.add_argument('--firmware', type=Path, required=True, help='Read-only UEFI code image')
    parser.add_argument('--firmware-vars', type=Path, required=True, help='UEFI variables template, copied')
    parser.add_argument('--qemu', type=Path, default=Path('/usr/bin/qemu-system-x86_64'), help='QEMU executable')
    parser.add_argument('--mkcdk', type=Path, help='mkcdk executable. Defaults to mkcdk from PATH')
    parser.add_argument('--nic', choices=list(DRIVERS), default='virtio', help='Network card whose driver ends')
    parser.add_argument('--keep-driver', action='store_true',
                        help='Do not end the driver. The run must then fail, which shows that the checks work')
    parser.add_argument('--timeout', type=int, default=400, help='Seconds until a run without a last line fails')
    parser.add_argument('--keep-images', action='store_true', help='Keep the system image after the run')
    args = parser.parse_args()
    signal.signal(signal.SIGTERM, power_boot.exit_on_sigterm)
    for path in (args.qemu, args.firmware, args.firmware_vars):
        if not path.is_file():
            parser.error(f'file not found: {path}')

    build = args.build.resolve()
    if sdtransfer_image.read_cache(build)['VALI_ARCH'] != 'amd64':
        parser.error('only an AMD64 build is supported')
    mkcdk = sdhci_card.find_mkcdk(args.mkcdk)
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    logs = out / 'logs'
    logs.mkdir()
    args.arch = 'amd64'
    args.disk = out / 'system.img'
    serial = out / 'serial.log'
    serial.write_text('')
    try:
        with tempfile.TemporaryDirectory(prefix='vali-driver-end-', dir=out) as directory:
            build_system_image(args, build, Path(directory), logs, args.disk, mkcdk)
        shutil.copyfile(args.firmware_vars, out / 'vars.fd')
        link = dhcp_server.Link()
        command = qemu_command(args, out, link)
        (out / 'command.json').write_text(json.dumps(command, indent=2))
        with (out / 'qemu.log').open('w') as log:
            # QEMU's temporary disk snapshot must be writable even when the
            # host's default /var/tmp is not.
            process = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=log, stderr=log, cwd=out,
                                       env={**os.environ, 'TMPDIR': str(out)})
            try:
                seen = watch(process, link, serial, time.monotonic() + args.timeout)
                seen['qemu_exit_code'] = process.poll()
            finally:
                power_boot.stop(process)
    finally:
        if not args.keep_images:
            args.disk.unlink(missing_ok=True)

    checks, evidence = check(serial.read_text(errors='replace'), args.nic, seen['answered_before'],
                             seen['answered_after'])
    checks['dhcp_served'] = not seen['dhcp_problems']
    checks['qemu_did_not_exit'] = seen['qemu_exit_code'] is None
    checks['finished_in_time'] = not seen['timed_out']
    result = {'nic': args.nic, 'keep_driver': args.keep_driver, 'seen': seen, 'checks': checks,
              'evidence': evidence, 'pass': all(checks.values())}
    (out / 'results.json').write_text(json.dumps(result, indent=2))
    print(json.dumps(result, indent=2))
    if not result['pass']:
        failed = ', '.join(name for name, passed in checks.items() if not passed)
        print(f'driver_end_boot: FAILED: {failed}', file=sys.stderr)
        return 1
    print('driver_end_boot: ok')
    return 0


if __name__ == '__main__':
    sys.exit(main())
