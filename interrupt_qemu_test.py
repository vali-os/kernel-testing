"""Boot a staged EFI tree without modifying the user's disk image.

Stage BOOTX64.EFI (BOOTAA64.EFI with --arch arm64) in EFI/BOOT and
kernel.mos (aPLib), phoenix.mos and initrd.mos in EFI/vali under --esp.
Use --kernel-selftest only with an image containing the legacy APIC test.
With --edu, also build
VALI_EDU_SELFTEST=ON and stage its module to validate real PCI MSI delivery.
With --rocker, build VALI_ROCKER_SELFTEST=ON for PCI MSI-X delivery.

With --arch arm64 the VM is QEMU virt with a GICv3 and its ITS, and the ESP
is a virtio-blk disk, as virtio_boot.py does. Message interrupts go through
the ITS there, so the run also requires that the self-test device used a
controller the kernel created for it through the ITS, that QEMU's ITS and
GICv3 model wrote nothing to the guest error log, and that a reservation of
the self-test driver that follows a release gets no higher LPI than its
first one (a released LPI is given out again). With --edu the driver also
checks the two ITS claims of docs/gic-its-lpi-design.md on AArch64, and the
run requires both of its PASS lines there, and its skip line on AMD64.

With --end-with-interrupts (and --edu) the image must be built with
VALI_EDU_END_WITH_INTERRUPTS=ON. The EDU driver then ends its process at the
end with its interrupt group bound and enabled, and a DMA transfer started
whose completion message is due 100 ms later. The run requires the kernel's
cleanup line for one group with no failures after the driver's last line, no
error line after it, and the boot still running and logging afterwards.

With --sleep-probe (and --edu) the run also requires the EDU driver's sleep
probe: one thrd_sleep that must take its full length on the monotonic clock,
with the kernel's wall clock sync inside it. Use it on AMD64 with -smp 1 and
an image with kernel trace, where the driver starts before that sync. Without
the option the probe result is only recorded in results.json.
"""
import argparse
import json
import os
import re
from pathlib import Path
import shutil
import socket
import subprocess
import time

# QEMU does not stall its ITS on a command it cannot run, as hardware does.
# It writes a line to the guest error log (-d guest_errors) and goes on. This
# is the match of testing/acpi/boot_arm64.py, which lists the forms of these
# lines. Lines of other devices are kept in the results, not failed.
GIC_ERROR = re.compile(r'^(ITS[ :]|(its_\w+|gicv3_\w+|gic[dr]_\w+|process_\w+|do_process_its_cmd'
                       r'|extract_table_params|vmovp_callback): )')

# The kernel's line for each PCI function that gets a message controller
# through the GICv3 ITS (kernel/arch/aarch64/acpi/its-pci.c), its line for
# each device the ITS maps on its first message (its-device.c), and libddk's
# line for the interrupt mode a driver selected (librt/libddk/interrupts/pci.c).
ITS_FUNCTION_LINE = re.compile(r'GICv3 ITS PCI function: segment=\d+ requester=[0-9a-f]{4} its=(\d+) '
                               r'device-id=(\d+) controller=(\d+)')
ITS_DEVICE_MAPPED_LINE = re.compile(r'GICv3 ITS device mapped: id=(\d+) device-id=(\d+) ')
PCI_IRQ_LINE = re.compile(r'PCI IRQ selected: device=(\d+) mode=(\S+) allocation=\d+ count=\d+ controller=(\d+)')

# The kernel's line for each event the ITS maps (its-device.c). Each
# reservation of a message prints it once, with the LPI the event got.
ITS_EVENT_MAPPED_LINE = re.compile(r'GICv3 ITS event mapped: id=(\d+) device-id=(\d+) event-id=(\d+) lpi=(\d+)')

# The lines of the EDU driver for the two ITS claims of docs/gic-its-lpi-design.md
# (Stage I4 notes). It runs them on AArch64 and skips them with one line on
# AMD64, where the platform controller retires the vector of a released message.
# The claim 1 line says whether the message raised while the interrupt was
# disabled reached the handler after the enable, which the interrupt core does
# not promise. Both outcomes pass, and the results record which one was seen.
EDU_CLAIM_LINES = {
    'arm64': ('EDU MSI claim 1: PASS', 'EDU MSI claim 2: PASS'),
    'amd64': ('EDU MSI claims: skipped',),
}
EDU_STALE_MESSAGE = re.compile(r'EDU MSI claim 1: PASS .*the stale message was (dropped|delivered) after enable')

# The EDU driver's last line before it ends with an enabled interrupt, and the
# kernel's line for the cleanup of a process that held interrupts
# (InterruptReleaseProcess in kernel/interrupts/group.c). Serial lines start
# with the time since boot in milliseconds.
EDU_END_LINE = 'EDU MSI end with interrupts: ending the driver'
RELEASE_LINE = re.compile(r'InterruptReleaseProcess: process (\d+): released (\d+) groups and (\d+) bus callbacks, '
                          r'disabled (\d+) groups of other processes, (\d+) failures')
SERIAL_TIME = re.compile(r'^(\d{9}) \[(\w+)-', re.M)

# Part of the kernel's report of a wait deadline far ahead of the monotonic
# clock (__ReportFarDeadline in kernel/components/scheduler.c).
WALL_CLOCK_DEADLINE_MARKER = 'was a wall clock time passed?'

# The EDU driver's sleep probe (__SleepProbe), with times on the monotonic
# clock in milliseconds, and the kernel's line for the moment it sets the wall
# clock from the RTC (kernel/components/timer.c). The kernel prints the second
# one only in builds with kernel trace (VALI_ENABLE_KERNEL_TRACE=ON).
SLEEP_PROBE_LINE = re.compile(r'EDU sleep probe: asked (\d+) ms, start (\d+) ms, end (\d+) ms, status (-?\d+)')
WALL_CLOCK_SYNC_LINE = re.compile(r'^(\d{9}) \[[^\]]+\] (?:__SynchronizeWallClockAndClocks|SystemTimerHandleSync) '
                                  r'synced at', re.M)


def check_sleep_probe(text):
    """Check that the EDU sleep probe slept its full length across the wall clock sync.

    The result says how long the sleep asked for and took, and when the sync
    happened. The probe proves nothing when the sync is not inside the sleep,
    so that case is a problem of its own and never a pass.
    """
    probe = SLEEP_PROBE_LINE.search(text)
    if probe is None:
        return {'problems': ['the EDU driver printed no sleep probe line']}
    asked, start, end, status = (int(value) for value in probe.groups())
    syncs = [int(match[1]) for match in WALL_CLOCK_SYNC_LINE.finditer(text)]
    result = {'asked_ms': asked, 'start_ms': start, 'end_ms': end, 'slept_ms': end - start,
              'status': status, 'sync_ms': syncs, 'problems': []}
    if not any(start <= sync <= end for sync in syncs):
        result['problems'].append('inconclusive: the wall clock sync was not inside the sleep '
                                  f'(sleep {start}-{end} ms, sync at {syncs or "no line"})')
    if end - start < asked:
        result['problems'].append(f'the sleep ended early: asked {asked} ms, slept {end - start} ms')
    return result


def check_end_with_interrupts(text):
    """Check the cleanup after the EDU driver ended with an enabled interrupt.

    Requires the driver's last line, then exactly one cleanup line of the
    kernel for one group, no bus callbacks, no groups of other processes and
    no failures, no error line from the driver's last line on, and at least
    one log line after the cleanup line, as a sign that the system still runs.
    Returns the measured times and the problems found.
    """
    problems = []
    end = text.find(EDU_END_LINE)
    if end < 0:
        return {'problems': ['the EDU driver never ended with an enabled interrupt']}
    end = text.rfind('\n', 0, end) + 1
    releases = list(RELEASE_LINE.finditer(text, end))
    if len(releases) != 1:
        return {'problems': [f'expected one InterruptReleaseProcess line after the driver ended, found {len(releases)}']}
    release = releases[0]
    if [int(value) for value in release.groups()[1:]] != [1, 0, 0, 0]:
        problems.append('unexpected cleanup line: ' + release[0])
    times = {match.start(): (int(match[1]), match[2]) for match in SERIAL_TIME.finditer(text, end)}
    errors = [position for position, (_, level) in times.items() if level == 'error']
    if errors:
        line = text[errors[0]:text.find('\n', errors[0])]
        problems.append(f'{len(errors)} error lines after the driver ended, the first: {line}')
    release_line = text.rfind('\n', 0, release.start()) + 1
    later = [position for position in times if position > release_line]
    if not later:
        problems.append('no log line after the cleanup line')
    return {'process': int(release[1]), 'driver_end_ms': times[end][0],
            'cleanup_ms': times[release_line][0], 'cleanup_delay_ms': times[release_line][0] - times[end][0],
            'lines_after_cleanup': len(later), 'problems': problems}


def check_lpi_reuse(text, devices):
    """Check that a released LPI is given out again.

    The self-test drivers reserve, release and reserve their messages again,
    and the kernel takes the lowest free LPI. So a later reservation of an
    event must get an LPI no higher than the first reservation of that event
    did. When released LPIs stay taken, each reservation gets a higher one.
    devices are the (ITS, DeviceID) pairs of the self-test functions, and one
    of them must have reserved an event more than once, so a run that never
    reserves again does not pass by default. Returns the LPIs of each event
    in the order they were mapped, and the problems found.
    """
    lpis = {}
    for match in ITS_EVENT_MAPPED_LINE.finditer(text):
        lpis.setdefault((int(match[1]), int(match[2]), int(match[3])), []).append(int(match[4]))
    problems = [f'ITS {key[0]} DeviceID {key[1]} EventID {key[2]} got LPIs {values}: a later reservation '
                'got a higher LPI than the first one' for key, values in sorted(lpis.items())
                if any(value > values[0] for value in values[1:])]
    if not any(len(values) > 1 for key, values in lpis.items() if key[:2] in devices):
        problems.append('no self-test function reserved an event of the ITS a second time')
    return {f'{key[0]}:{key[1]}:{key[2]}': values for key, values in sorted(lpis.items())}, problems


def check_its_delivery(text, modes, errors):
    """Check that each self-test mode used a controller of the ITS on ARM64.

    modes lists the modes the run requires (MSI for EDU, MSI-X for Rocker).
    For each, a driver must have selected it on a controller that the
    kernel created through the ITS, whose device the ITS mapped. errors is
    QEMU's guest error log, where no line of its ITS or GICv3 model may be.
    The LPIs of the self-test functions must also be given out again
    (check_lpi_reuse).
    """
    functions = {int(match[3]): (int(match[1]), int(match[2])) for match in ITS_FUNCTION_LINE.finditer(text)}
    mapped = {(int(match[1]), int(match[2])) for match in ITS_DEVICE_MAPPED_LINE.finditer(text)}
    selections = [(int(match[1]), match[2], int(match[3])) for match in PCI_IRQ_LINE.finditer(text)]
    lines = errors.read_text(errors='replace').splitlines() if errors.exists() else []
    gic = [line for line in lines if GIC_ERROR.match(line)]
    problems = [f'no {mode} selection on a controller of the ITS' for mode in modes
                if not any(mode == selected and controller in functions and functions[controller] in mapped
                           for _, selected, controller in selections)]
    devices = {functions[controller] for _, selected, controller in selections
               if selected in modes and controller in functions}
    lpis, reuse = check_lpi_reuse(text, devices)
    problems += reuse
    if gic:
        problems.append('QEMU\'s ITS or GICv3 model refused the kernel: ' + '; '.join(gic[:5]))
    return {'its_functions': {str(key): value for key, value in functions.items()},
            'its_mapped': sorted(mapped), 'selections': selections, 'event_lpis': lpis, 'gic_errors': gic,
            'other_guest_errors': [line for line in lines if not GIC_ERROR.match(line)], 'problems': problems}


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--arch', choices=['amd64', 'arm64'], default='amd64')
    parser.add_argument('--qemu', type=Path, required=True)
    parser.add_argument('--code', type=Path, required=True)
    parser.add_argument('--vars', type=Path, required=True)
    parser.add_argument('--esp', type=Path, required=True)
    parser.add_argument('--disk', type=Path)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--smp', type=int, default=1)
    parser.add_argument('--timeout', type=int, default=180)
    parser.add_argument('--no-hpet', action='store_true')
    parser.add_argument('--edu', action='store_true',
                        help='Attach EDU and require the PCI MSI driver self-test')
    parser.add_argument('--end-with-interrupts', action='store_true',
                        help='With --edu, require the kernel cleanup after the EDU driver ended with an '
                             'enabled interrupt (VALI_EDU_END_WITH_INTERRUPTS=ON images)')
    parser.add_argument('--sleep-probe', action='store_true',
                        help='With --edu, require that the EDU driver\'s sleep probe slept its full length '
                             'and that the wall clock sync happened during it (AMD64, kernel trace builds)')
    parser.add_argument('--rocker', action='store_true',
                        help='Attach Rocker and require the PCI MSI-X driver self-test')
    parser.add_argument('--kernel-selftest', action='store_true',
                        help='Require the legacy kernel APIC allocation self-test')
    parser.add_argument('--intx', action='store_true',
                        help='Disable Virtio MSI-X and require INTx storage delivery')
    parser.add_argument('--debug-exceptions', action='store_true')
    parser.add_argument('--debug-state', action='store_true', help='Capture QMP state without an exception trace')
    parser.add_argument('--trace-events', type=Path,
                        help='File of QEMU trace event names, traced to trace.log in the output directory')
    parser.add_argument('--require', default='PmCreateProcess',
                        help='Serial marker required after the APIC self-test')
    args = parser.parse_args()
    if args.intx and not args.disk:
        parser.error('--intx requires --disk to exercise storage interrupts')
    if args.end_with_interrupts and not args.edu:
        parser.error('--end-with-interrupts requires --edu')
    if args.sleep_probe and not args.edu:
        parser.error('--sleep-probe requires --edu')
    debug = args.debug_state or args.debug_exceptions
    if args.arch == 'arm64' and (args.no_hpet or args.kernel_selftest or debug):
        parser.error('--no-hpet, --kernel-selftest and the debug options require AMD64')
    args.output.mkdir(parents=True, exist_ok=True)
    variables = args.output / 'vars.fd'
    serial = args.output / 'serial.log'
    # Reusing an output directory must not leave a previous acceptance result
    # behind if this boot exits early or fails its observation window.
    (args.output / 'results.json').unlink(missing_ok=True)
    shutil.copyfile(args.vars, variables)
    serial.write_text('')
    errors = args.output / 'guest-errors.log'
    if args.arch == 'arm64':
        machine = ['-machine', 'virt-11.1,gic-version=3', '-cpu', 'cortex-a57',
                   '-d', 'guest_errors', '-D', str(errors.resolve())]
        esp_device = 'virtio-blk-pci,drive=esp,bootindex=1'
    else:
        machine = ['-machine', 'pc,hpet=off' if args.no_hpet else 'pc']
        esp_device = 'ide-hd,drive=esp,bootindex=1'
    command = [str(args.qemu)] + machine + ['-accel', 'tcg', '-smp', str(args.smp),
               '-m', '1024', '-display', 'none', '-monitor', 'none', '-net', 'none',
               '-no-reboot', '-serial', f'file:{serial.resolve().as_posix()}',
               '-drive', f'if=pflash,format=raw,readonly=on,file={args.code.resolve().as_posix()}',
               '-drive', f'if=pflash,format=raw,file={variables.resolve().as_posix()}',
               '-drive', f'if=none,id=esp,format=raw,snapshot=on,file=fat:ro:{args.esp.resolve().as_posix()}',
               '-device', esp_device]
    if args.disk:
        command += ['-drive', f'if=none,id=osdisk,format=raw,snapshot=on,file={args.disk.resolve().as_posix()}',
                    '-device', 'virtio-blk-pci,drive=osdisk' + (',vectors=0' if args.intx else '')]
    if args.edu:
        # The DMA message of --end-with-interrupts comes from a buffer above
        # EDU's default 28-bit DMA limit (RAM starts at 1 GiB on QEMU virt).
        command += ['-device', 'edu,dma_mask=0xffffffffffffffff' if args.end_with_interrupts else 'edu']
    if args.rocker:
        command += ['-device', 'rocker,name=msix-test']
    if args.trace_events:
        command += ['-trace', f'events={args.trace_events.resolve().as_posix()},'
                              f'file={(args.output / "trace.log").resolve().as_posix()}']
    if debug:
        with socket.socket() as listener:
            listener.bind(('127.0.0.1', 0))
            qmp_port = listener.getsockname()[1]
        command += ['-qmp', f'tcp:127.0.0.1:{qmp_port},server=on,wait=off']
        if args.debug_exceptions:
            command += ['-d', 'int,guest_errors', '-D', str((args.output / 'exceptions.log').resolve())]
    (args.output / 'command.txt').write_text(subprocess.list2cmdline(command))
    with (args.output / 'qemu.log').open('w') as output:
        process = subprocess.Popen(command, stdout=output, stderr=output,
                                   creationflags=subprocess.CREATE_NO_WINDOW if os.name == 'nt' else 0)
        try:
            deadline = time.monotonic() + args.timeout
            passed = None
            ready_since = None
            inspected = False
            if debug:
                for attempt in range(30):
                    try:
                        qmp_socket = socket.create_connection(('127.0.0.1', qmp_port), timeout=2)
                        break
                    except OSError:
                        time.sleep(0.1)
                else:
                    raise RuntimeError('Cannot connect to the QEMU localhost debug socket')
                qmp = qmp_socket.makefile('rwb')
                qmp.readline()
                def monitor(request):
                    qmp.write((json.dumps(request) + '\n').encode())
                    qmp.flush()
                    while True:
                        result = json.loads(qmp.readline())
                        if 'return' in result or 'error' in result:
                            return result
                monitor({'execute': 'qmp_capabilities'})
            while time.monotonic() < deadline:
                text = serial.read_text(errors='replace')
                # The scheduler's report of a deadline far ahead of the
                # monotonic clock means a caller passed a wall clock time.
                if any(marker in text for marker in ('Interrupt allocation self-test FAILED',
                        'DebugPanic(', 'MSSync timeout', 'did not complete startup',
                        'EDU MSI self-test: FAILED', 'ROCKER MSI-X self-test: FAILED',
                        WALL_CLOCK_DEADLINE_MARKER)):
                    if debug:
                        monitor({'execute': 'stop'})
                        state = monitor({'execute': 'human-monitor-command',
                                         'arguments': {'command-line': 'info registers -a'}})
                        (args.output / 'failure-registers.txt').write_text(state.get('return', str(state)))
                        stacks = re.findall(r'\[debug-(\d+)-[^\]]+\] RSP 0x[0-9a-f]+ \(UserRSP (0x[0-9a-f]+)\)', text)
                        if stacks:
                            cpu, stack = stacks[-1]
                            state = monitor({'execute': 'human-monitor-command',
                                             'arguments': {'command-line': f'x /96gx {stack}', 'cpu-index': int(cpu)}})
                            (args.output / 'failure-stack.txt').write_text(state.get('return', str(state)))
                    raise RuntimeError(f'Kernel boot failed; see {serial}')
                if 'Interrupt allocation self-test: PASS' in text and passed is None:
                    passed = time.monotonic()
                    print(f'SMP={args.smp}: real APIC interrupt allocation self-test PASS', flush=True)
                # Continue after the kernel checks to observe userspace boot.
                online = set(re.findall(r'CpuCoreStart (\d+) is online', text))
                inspect_since = passed if args.kernel_selftest else ready_since
                if debug and inspect_since is not None and not inspected and time.monotonic() - inspect_since >= 25:
                    monitor({'execute': 'stop'})
                    state = monitor({'execute': 'human-monitor-command',
                                     'arguments': {'command-line': 'info registers -a'}})
                    (args.output / 'registers.txt').write_text(state.get('return', str(state)))
                    registers = state.get('return', '')
                    for cpu, stack in re.findall(r'CPU#(\d+).*?RSP=([0-9a-fA-F]+)', registers, re.S):
                        state = monitor({'execute': 'human-monitor-command',
                                         'arguments': {'command-line': f'x /96gx 0x{stack}', 'cpu-index': int(cpu)}})
                        (args.output / f'stack-{cpu}.txt').write_text(state.get('return', str(state)))
                    commands = [('info pic', 0), ('info irq', 0)]
                    commands += [('info lapic', cpu) for cpu in range(args.smp)]
                    with (args.output / 'interrupt-state.txt').open('w') as state_file:
                        for command, cpu in commands:
                            state = monitor({'execute': 'human-monitor-command',
                                             'arguments': {'command-line': command, 'cpu-index': cpu}})
                            state_file.write(f'{command} (CPU {cpu})\n' + state.get('return', str(state)) + '\n')
                    monitor({'execute': 'cont'})
                    inspected = True
                if process.poll() is not None:
                    raise RuntimeError(f'QEMU exited ({process.returncode}); see {args.output}')
                # Current kernels no longer include the legacy APIC test. Its
                # markers remain mandatory when explicitly requested, while the
                # device tests always require their own delivery evidence.
                kernel_ready = (not args.kernel_selftest or
                                (passed is not None and
                                 f'Interrupt allocation self-test: CPUs={args.smp} ' in text))
                # With vectors=0 Virtio exposes no MSI-X capability (and has no
                # MSI capability). Require both the guest interrupt callback and
                # a consumed completion so an idle device cannot pass this test.
                intx_ready = (not args.intx or
                              ('OnEvent interrupt status=0x1' in text and
                               'VirtioSplitQueuePoll queue=' in text))
                # The EDU driver prints its claim lines before its PASS line.
                claims = {line: line in text for line in EDU_CLAIM_LINES[args.arch]} if args.edu else {}
                ready = (kernel_ready and intx_ready and len(online) == args.smp - 1 and
                        (not args.edu or 'EDU MSI self-test: PASS' in text) and all(claims.values()) and
                        (not args.rocker or 'ROCKER MSI-X self-test: PASS' in text) and
                        args.require in text)
                # Slow userspace startup must not consume the observation window.
                # The overall deadline still bounds startup plus observation.
                if ready and ready_since is None:
                    ready_since = time.monotonic()
                    print(f'SMP={args.smp}: all boot milestones reached; observing for 40 seconds', flush=True)
                if ready and time.monotonic() - ready_since >= 40:
                    its = None
                    if args.arch == 'arm64':
                        modes = (['MSI'] if args.edu else []) + (['MSI-X'] if args.rocker else [])
                        its = check_its_delivery(text, modes, errors)
                    ended = check_end_with_interrupts(text) if args.end_with_interrupts else None
                    probe = check_sleep_probe(text) if args.edu else None
                    probe_failed = args.sleep_probe and bool(probe['problems'])
                    result = {'pass': ((its is None or not its['problems']) and
                                       (ended is None or not ended['problems']) and not probe_failed),
                              'end_with_interrupts': ended,
                              'sleep_probe': probe,
                              'arch': args.arch, 'its': its, 'edu_claims': claims,
                              'edu_stale_message': next((match[1] for match in EDU_STALE_MESSAGE.finditer(text)),
                                                        None),
                              'cpus': args.smp,
                              'kernel_selftest': args.kernel_selftest,
                              'edu_msi': args.edu, 'rocker_msix': args.rocker,
                              'forced_intx': args.intx,
                              'intx_callbacks': text.count('OnEvent interrupt status=0x1'),
                              'virtio_completions': text.count('VirtioSplitQueuePoll queue='),
                              'observed_seconds': time.monotonic() - ready_since}
                    (args.output / 'results.json').write_text(json.dumps(result, indent=2))
                    print(f'SMP={args.smp}: boot observation complete; serial log: {serial}', flush=True)
                    if not result['pass']:
                        raise RuntimeError(f"Checks failed: ITS {its and its['problems']}, "
                                           f"end with interrupts {ended and ended['problems']}, "
                                           f"sleep probe {probe and probe['problems']}")
                    return
                time.sleep(1)
            raise RuntimeError(f'No completed self-test boot before timeout; see {serial}')
        finally:
            if debug and 'qmp' in locals():
                qmp.close()
                qmp_socket.close()
            if process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()


if __name__ == '__main__':
    main()
