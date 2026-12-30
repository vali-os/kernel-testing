"""Boot Vali on QEMU, end the driver of the network card and check what follows.

The runner builds its own system image from a generic build directory (AMD64, or
AArch64 with --arch arm64) after make install_prepare. The image is the normal one with two changes
(testing/target/netdriverend):
  - The driver of the card (--nic) is linked again from its unchanged object
    files, with driver_end.c added. Once netd has a DHCP lease for the card,
    this code ends the driver process with _Exit(77), which runs no cleanup.
  - A second program, the watcher, is added as a service. It asks netd for its
    interfaces before and after that.
The guest runs on a q35 machine, or on the virt machine with --arch arm64. This
script is its DHCP server and the only other host on its link (see ping_boot.py and
dhcp_server.py).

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
     fault and no bridge fault. The one line about requests that could not be sent
     to the ended driver is expected. A line that says that sends work again is not.
  6. The watcher got answers from netd for 15 more seconds, and netd had no
     interface in that time. The guest no longer answers ARP.
  7. No panic, no crash, and no error line after the end of the driver but the
     one of check 2.

With --nic usb-net the driver is usb-cdc, and the adapter is behind a USB hub. usbd
disables the port of the adapter in the end. QEMU's hub can do that, while QEMU's xHCI
controller ignores it for a root port. The device has no bus state in deviced, and
its USB controller goes on with the transfers of the ended driver. So deviced tells
usbd, usbd takes the device off the bus, and only then netd gets the event. These
checks come on top:
  8. deviced told usbd once. usbd took the device off the bus once, with status 0
     from the USB controller driver and from deviced. deviced removed the device
     without asking the ended driver, and the bus had stopped. usbd then disabled the
     port, as the device is still plugged in.
  9. The script then pulls the adapter and plugs a new one into the same port. It is
     a new device. deviced refuses it, as its driver has ended, and netd gets no
     adapter.
 10. The only warnings are the lines of the list in usb_replug.py, a failed send to
     the ended driver, results of its two pipes that could not be sent, and the
     refused driver.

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
import usb_replug  # noqa: E402  Pulling and plugging the USB adapter.

ROOT = Path(__file__).resolve().parents[2]
PROGRAM = sdtransfer_image.Program('netdriverend', ('interface_query.c', 'netdriverend.c'),
                                   protocol_sources=('sys_netconfig_service_client.c',))

# The sources that go into the driver, and the define of --keep-driver.
DRIVER_SOURCES = ('interface_query.c', 'driver_end.c')
KEEP_DEFINE = '-DNETDRIVEREND_KEEP_RUNNING'

# The driver of each network card.
DRIVERS = {'virtio': 'virtio-net', 'e1000e': 'e1000e', 'usb-net': 'usb-cdc'}

# What deviced logs about the bus state of the device when the driver has ended. Only a
# PCI function has one.
BUS_STATE = {'virtio': 'released', 'e1000e': 'released', 'usb-net': 'none'}

# The architecture of a build, its image model, and the machine and QEMU of --arch.
BUILD_ARCH = {'amd64': 'amd64', 'arm64': 'aarch64'}
IMAGE_MODEL = {'amd64': 'vali-gpt.yaml', 'arm64': 'vali-arm64-gpt.yaml'}
QEMU = {'amd64': '/usr/bin/qemu-system-x86_64', 'arm64': '/usr/bin/qemu-system-aarch64'}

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
# netd can send requests between the end of the driver and the event. The sends
# fail then, which is expected. netd logs the first one only. SESSION_FAULT finds
# every other line of the port, also the one that says that sends work again.
SEND_FAILED = re.compile(r'NET-ADAPTER: device (\d+) port \d+: sending request \d+ failed: -?\d+, '
                         r'failed requests are sent again')
SESSION_FAULT = re.compile(r'[^\n]*(?:NET-ADAPTER: |netadapter device=\d+ port=\d+ session ended)[^\n]*')
BRIDGE_FAULT = re.compile(r'[^\n]*NET-BRIDGE: [^\n]*')
WATCH_BOUND = re.compile(r'netdriverend: watching, interface (\d+) of device (\d+) is bound')
WATCH_GONE = re.compile(r'netdriverend: interface (\d+) of device (\d+) is gone after (\d+) ms')
WATCH_PASS = re.compile(r'netdriverend: PASS [^\n]*')
TEST_FAIL = re.compile(r'netdriverend: FAIL [^\n]*')
ERROR_LINE = re.compile(r'^\d+ \[error-[^\n]*', re.MULTILINE)

# The lines of a USB device whose driver has ended.
USBD_TOLD = re.compile(r'DmDeviceDriverLost: device (\d+): process \d+ is told that the driver has ended')
USBD_TAKES_OFF = re.compile(r'\[usb\] \[(\d+:\d+)\] the driver of device (\d+) has ended, '
                            r'the device is taken off the bus')
PORT_DISABLED = re.compile(r'\[usb\] \[(\d+:\d+)\] the port is disabled until a device is plugged in again')
DRIVER_REFUSED = re.compile(r'DmDriverFind: driver (\d+) for device (\d+) has ended and is not started again')
PIPE_RESULTS_LOST = re.compile(r'USB pipe \d+: a results event could not be sent, \d+ results are kept')
WARNING_LINE = re.compile(r'^\d+ \[warn-[^\]]*\] (.*)$', re.MULTILINE)

# The hub on a root port, and the port of the USB adapter on the hub, as QEMU names them.
# Without a name QEMU gives the new adapter another port.
USB_HUB = 'usb-hub,id=usbhub,bus=usbxhci.0,port=1'
USB_PORT = '1.1'

# The seconds that a refused adapter is watched for an interface in netd.
REFUSED_WATCH = 5.0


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
        'other_errors': [line for line in errors if DRIVER_EXIT.search(line) is None],
        # deviced does not start an ended driver again. processd logs every start on a build with trace.
        'driver_starts_after_the_end': after.count(f'PmCreateProcess(path=/initfs/modules/{DRIVERS[nic]}.dll'),
    }
    checks.update({
        'guest_answered_before': answered_before,
        'driver_ended_itself': ending is not None and ending.group(2) == device,
        'deviced_saw_the_end': len(exits) == 1 and exits[0].group(2).endswith(f'/{DRIVERS[nic]}.dll')
        and exits[0].group(4) == str(EXIT_CODE) and exits[0].group(5) is None and exits[0].group(6) == '1',
        'device_unbound': len(unbound) == 1 and unbound[0].group(1) == device
        and unbound[0].group(3, 4, 5) == ('returned', 'released', BUS_STATE[nic]),
        'event_not_failed': not evidence['event_failed'],
        'port_removed_once': len(removed) == 1 and removed[0].group(1, 2, 3) == (device, '0', instance),
        'address_dropped': len(lost) == 1 and lost[0].group(1) == device
        and lost[0].group(3).strip() == 'the interface was removed',
        'no_reattach': not evidence['reattach_lines'],
        'no_quarantine': not evidence['quarantine_lines'],
        'no_session_fault': not evidence['session_faults'],
        'late_send_logged_once': len(late_sends) <= 1,
        'no_bridge_fault': not evidence['bridge_faults'],
        'watcher_saw_the_lease': watched is not None and watched.group(2) == device,
        'watcher_saw_it_gone': gone is not None and gone.group(2) == device,
        'watcher_passed': WATCH_PASS.search(after) is not None,
        'no_test_failure': not evidence['test_failures'],
        'guest_silent_after': not answered_after,
        'no_fatal_line': not evidence['fatal_lines'],
        'no_other_error': not evidence['other_errors'],
    })
    if nic == 'usb-net':
        usb_checks, usb_evidence = check_usb(after, device)
        checks.update(usb_checks)
        evidence.update(usb_evidence)
    return checks, evidence


def is_known_warning(line, device):
    """Whether a run with usb-net may log this warning after the end of the driver."""
    late_send = SEND_FAILED.fullmatch(line)
    return (any(re.match(pattern, line) for pattern in usb_replug.ALLOWED_LINES)
            or (late_send is not None and late_send.group(1) == device)
            or PIPE_RESULTS_LOST.fullmatch(line) is not None or DRIVER_REFUSED.fullmatch(line) is not None)


def check_usb(after, device):
    """Checks 8 to 10, from the log after the end of the driver."""
    told = list(USBD_TOLD.finditer(after))
    takes_off = list(USBD_TAKES_OFF.finditer(after))
    disabled = list(PORT_DISABLED.finditer(after))
    deviced = list(re.finditer(usb_replug.DEVICED_REMOVED % r'\d+', after))
    usbd = list(re.finditer(usb_replug.USBD_REMOVED % r'\d+', after))
    unbound = DEVICE_UNBOUND.search(after)
    port_removed = PORT_REMOVED.search(after)
    registered = list(re.finditer(usb_replug.REGISTERED, after))
    refused = list(DRIVER_REFUSED.finditer(after))
    exits = DRIVER_EXIT.search(after)
    warnings = WARNING_LINE.findall(after)
    # Each step starts after the one before it. netd has the event before usbd has its answer, or just after.
    steps = [unbound, told[0] if told else None, takes_off[0] if takes_off else None,
             deviced[0] if deviced else None, usbd[0] if usbd else None, disabled[0] if disabled else None]
    checks = {
        'usbd_told_once': len(told) == 1 and told[0].group(1) == device,
        'taken_off_the_bus_once': len(takes_off) == 1 and takes_off[0].group(2) == device,
        'deviced_removed_it': len(deviced) == 1 and deviced[0].group(1, 2) == ('0', 'stopped')
        and f'device {device} is removed: driver 0 answered' in deviced[0].group(0),
        'usbd_removed_it': len(usbd) == 1 and usbd[0].groups() == ('0', '0')
        and f'] device {device} at address' in usbd[0].group(0),
        'port_disabled': len(disabled) == 1 and len(takes_off) == 1
        and disabled[0].group(1) == takes_off[0].group(1),
        'removal_in_order': all(steps)
        and [step.start() for step in steps] == sorted(step.start() for step in steps),
        'event_after_the_proof': port_removed is not None and bool(takes_off)
        and takes_off[0].start() < port_removed.start(),
        'new_device_registered': len(registered) == 1 and device is not None
        and int(registered[0].group(3)) > int(device),
        'new_device_in_the_same_port': len(registered) == 1 and len(takes_off) == 1
        and registered[0].group(1) == takes_off[0].group(1),
        'new_device_refused': len(refused) == 1 and len(registered) == 1 and exits is not None
        and refused[0].group(1, 2) == (exits.group(1), registered[0].group(3)),
        'no_other_warning': all(is_known_warning(line, device) for line in warnings)
        and sum(PIPE_RESULTS_LOST.fullmatch(line) is not None for line in warnings) <= 2,
    }
    evidence = {
        'usb_removal': lines_of(USBD_TOLD, after) + lines_of(USBD_TAKES_OFF, after)
        + [match.group(0) for match in deviced + usbd + disabled],
        'usb_replug': [match.group(0) for match in registered + refused],
        'warnings': warnings,
    }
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
    flags += ['-I' + str(ROOT / path) for path in ('librt/libc/include', 'librt/libos/include', 'librt/libddk/system/include',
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
    initrd = sdtransfer_image.build_initrd(build, work, dll, args.arch, logs / 'mkvafs.log', PROGRAM,
                                           extra_files=[(driver, name)])
    stage = work / 'stage'
    stage.mkdir()
    sdtransfer_image.stage_generic(build, stage, initrd)
    model = work / 'model.yaml'
    model.write_text((ROOT / 'cmake/models' / IMAGE_MODEL[args.arch]).read_text())
    sdhci_card.run_mkcdk(stage, output, sdtransfer_image.GENERIC_IMAGE_SIZE, model, logs / 'mkcdk-system.log', mkcdk)
    if not output.exists() or output.stat().st_size == 0:
        raise SystemExit(f'mkcdk did not build {output}, see {logs}')


def qemu_command(args, out, link):
    """The command of ping_boot.py, for AMD64 on a q35 machine. The USB adapter is
    behind a hub, and has an ID so that it can be pulled over QEMU's monitor."""
    command = ping_boot.qemu_command(args, out, link)
    if args.nic == 'usb-net':
        command = usb_replug.prepare_command(command) + ['-qmp', 'stdio']
        index = next(i for i, word in enumerate(command) if word.startswith('usb-net,'))
        command[index] += f',port={USB_PORT}'
        command[index - 1:index - 1] = ['-device', USB_HUB]
    if args.arch == 'amd64':
        command[command.index('-machine') + 1] = 'q35'
    return command


def replug(link, monitor, serial):
    """Pulls the USB adapter whose driver has ended and plugs in a new one. Returns
    whether the guest answered ARP afterwards."""
    start = len(serial.read_text(errors='replace'))
    monitor.command('device_del', id=usb_replug.QDEV)
    # The pull changes nothing in the guest, so there is no line to wait for.
    time.sleep(2)
    monitor.command('device_add', driver='usb-net', id=f'{usb_replug.QDEV}2', bus='usbxhci.0', port=USB_PORT,
                    netdev='net0', mac=ping_boot.GUEST_MAC.hex(':'))
    usb_replug.wait_for(serial, DRIVER_REFUSED.pattern, start, usb_replug.RUN_TIMEOUT)
    time.sleep(REFUSED_WATCH)
    return dhcp_server.ask_address(link, SILENCE_TIMEOUT)


def watch(process, link, serial, deadline, monitor=None):
    """Serves the DHCP client of the guest and follows the log until the watcher is
    finished, QEMU ends or the time runs out. With a monitor the USB adapter is then
    replaced. Returns what was seen."""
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
    if monitor is not None and WATCH_PASS.search(serial.read_text(errors='replace')) is not None:
        seen['answered_after'] = replug(link, monitor, serial) or seen['answered_after']
    seen['dhcp_messages_after_the_end'] = len(link.dhcp)
    return seen


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--build', type=Path, required=True, help='Generic build directory after make install_prepare')
    parser.add_argument('--arch', choices=list(BUILD_ARCH), default='amd64', help='Architecture of the build')
    parser.add_argument('--output', type=Path, required=True, help='New directory for the image and run artifacts')
    parser.add_argument('--firmware', type=Path, required=True, help='Read-only UEFI code image')
    parser.add_argument('--firmware-vars', type=Path, required=True, help='UEFI variables template, copied')
    parser.add_argument('--qemu', type=Path, help='QEMU executable. Defaults to the one of --arch in /usr/bin')
    parser.add_argument('--mkcdk', type=Path, help='mkcdk executable. Defaults to mkcdk from PATH')
    parser.add_argument('--nic', choices=list(DRIVERS), default='virtio', help='Network card whose driver ends')
    parser.add_argument('--keep-driver', action='store_true',
                        help='Do not end the driver. The run must then fail, which shows that the checks work')
    parser.add_argument('--timeout', type=int, default=400, help='Seconds until a run without a last line fails')
    parser.add_argument('--keep-images', action='store_true', help='Keep the system image after the run')
    args = parser.parse_args()
    signal.signal(signal.SIGTERM, power_boot.exit_on_sigterm)
    args.qemu = args.qemu or Path(QEMU[args.arch])
    for path in (args.qemu, args.firmware, args.firmware_vars):
        if not path.is_file():
            parser.error(f'file not found: {path}')

    build = args.build.resolve()
    if sdtransfer_image.read_cache(build)['VALI_ARCH'] != BUILD_ARCH[args.arch]:
        parser.error(f'{build} is no build for {args.arch}')
    mkcdk = sdhci_card.find_mkcdk(args.mkcdk)
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    logs = out / 'logs'
    logs.mkdir()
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
            # The monitor of usb-net is on the pipes of QEMU.
            streams = {'stdin': subprocess.DEVNULL, 'stdout': log}
            if args.nic == 'usb-net':
                streams = {'stdin': subprocess.PIPE, 'stdout': subprocess.PIPE}
            process = subprocess.Popen(command, stderr=log, cwd=out, env={**os.environ, 'TMPDIR': str(out)}, **streams)
            try:
                monitor = ping_boot.Monitor(process) if args.nic == 'usb-net' else None
                seen = watch(process, link, serial, time.monotonic() + args.timeout, monitor)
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
    result = {'arch': args.arch, 'nic': args.nic, 'keep_driver': args.keep_driver, 'seen': seen, 'checks': checks,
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
