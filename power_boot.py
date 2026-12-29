"""Boot Vali on QEMU with the power system call test (testing/target/powertest).

The runner builds its own system image from a build directory after
make install_prepare: the normal GPT model with powertest added to the
initial ramdisk as a service. powertest waits until the boot is done, then
makes the power system call (SystemPower) once. The mode decides what is
checked:

  off      powertest has the power-control capability and asks for a
           power-off. QEMU must exit by itself (ACPI S5 on AMD64, PSCI
           SYSTEM_OFF on AArch64), so the runner never stops it.
  reboot   powertest asks for a reset. The serial log must show a second
           boot that starts powertest again. The runner then stops QEMU.
  refused  powertest runs without the capability (powertest-nocap.yaml). The
           call must return OS_EPERMISSIONS, and the system must keep running.
  invalid  powertest has the capability and asks for kind 0. The call must
           return OS_EINVALPARAMS, and the system must keep running.
  shutdown powertest runs without the capability. It writes files to a data
           disk without flushing them, then runs the shutdown tool
           (apps/shutdown.c), which the runner adds to the ramdisk as
           /initfs/bin/shutdown.run. The tool asks powerd for a power-off.
           powerd must log the request and each step: filed unmounts every
           filesystem (sys_file shutdown), deviced stops every driver
           (sys_device shutdown), then powerd makes the power call. filed
           and deviced must answer OS_EOK, deviced must have asked every
           driver it started, and the GPIO and clock controller drivers must
           stop last. QEMU must exit by itself, and the files must be on the
           disk image byte for byte with consistent MFS records. --data
           picks the disk: the system disk's vali-data partition (/data), or
           an NVMe namespace (AMD64), where QEMU's trace must also show a
           Flush after the last write and the controller's normal shutdown
           (CC.SHN) after that Flush. --data none writes no files, and is the
           one choice for a Raspberry Pi build, which has no disk on QEMU.
  shutdown-reboot
           The same through the tool with -r, without files. powerd must run
           each step and ask the kernel for a reset, and the serial log must
           show a second boot. The runner then stops QEMU.

A Raspberry Pi 4 build (VALI_PLATFORM rpi) boots on QEMU raspi4b from the
kernel, the boot payload with the new ramdisk and the board's device tree,
with no SD card. The Raspberry Pi 4 resets through the watchdog of its power
management block, which QEMU models, so reboot and shutdown-reboot must show
a second boot. For a power-off (off, and the end of shutdown) the kernel
writes boot partition 63 to PM_RSTS and resets through the watchdog. On a
board the firmware then halts. QEMU's model of the block takes partition 63
with a watchdog reset as a guest shutdown, so QEMU must exit by itself
without a second boot, and the serial log must show the PM_RSTS write.

With --iommu intel (AMD64 on --machine q35) the runner adds an Intel VT-d unit,
and the disks use device addresses. The kernel must turn the unit's translation
off before it asks the platform to power off or reset. In the modes that get
that far, the serial log must show the start of the unit and one stop line, and
QEMU's trace must show that the guest turned translation off after it went on and
before the machine reset or powered off. refused and invalid must show neither
the line nor translation going off. A run without --iommu must have no stop line.

The system image is deleted after the run unless --keep-images is given.
results.json in --output holds the checks and the lines that prove them.
"""
import argparse
import json
import mmap
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time

import nvme_boot
import sdhci_card
import sdtransfer_image
import virtio_boot

ROOT = Path(__file__).resolve().parents[1]
PROGRAM = sdtransfer_image.Program('powertest', ('powertest.c',), 'POWERTEST_ARGUMENTS')

# Seconds powertest waits before the call, so the boot can finish first.
DELAY_SECONDS = 5

# The kind powertest sends, and the manifest it runs with, per mode.
MODES = {
    'off': ('off', 'powertest.yaml'),
    'reboot': ('reboot', 'powertest.yaml'),
    'refused': ('off', 'powertest-nocap.yaml'),
    'invalid': ('invalid', 'powertest.yaml'),
    'shutdown': ('shutdown', 'powertest-nocap.yaml'),
    'shutdown-reboot': ('shutdown-reboot', 'powertest-nocap.yaml'),
}

# The modes that run the shutdown tool, which asks powerd.
POWERD_MODES = ('shutdown', 'shutdown-reboot')

# The modes that reset the machine, so QEMU must let the guest reset.
REBOOT_MODES = ('reboot', 'shutdown-reboot')

# The modes in which the kernel reaches the platform's power-off or reset.
PLATFORM_MODES = ('off', 'shutdown') + REBOOT_MODES

# Where the runner puts the shutdown tool in the ramdisk. powertest.c starts
# it from /initfs/bin/shutdown.run.
SHUTDOWN_TOOL = ('bin/shutdown.run', 'bin/shutdown.run')

# The files the shutdown mode writes, with their seeds. powertest.c has the
# same table (g_files) and the same pattern.
SHUTDOWN_FILES = (('shutdown-small.bin', 300, 1), ('shutdown-page.bin', 4096, 2),
                  ('shutdown-large.bin', 200003, 3))

# The NVMe data disk of the shutdown mode: serial, partition label and
# sector size.
NVME_SERIAL = 'vali-power-0001'
NVME_LABEL = 'power-data'
NVME_SECTOR_SIZE = 512
FILED_DONE = re.compile(r'VFSShutdown every filesystem is unmounted: (\d+)')
DEVICED_DONE = re.compile(r'DmShutdown: every started driver was asked to stop: (\d+)')
# One line when deviced asks a driver, and one with the outcome. The path is
# the driver's program, for example /initfs/modules/nvme.dll.
DRIVER_ASKED = re.compile(r'DmShutdown: stopping driver (\d+) \(([^)]*)\)')
DRIVER_OUTCOME = re.compile(r'DmShutdown: driver (\d+) \(([^)]*)\) (stopped|did not stop: \d+|is not asked[^\n]*)')
# The module runtime logs this in the driver when the stop request arrives.
DRIVER_STOP_RECEIVED = 'ctt_driver_stop_invocation stopping the driver for a system shutdown'
# The drivers that work as GPIO or clock controllers. deviced stops them after
# the drivers of the devices that use them.
CONTROLLER_DRIVERS = ('rpi-firmware', 'brcm-soc', 'rp1.dll')
# powertest starts the shutdown tool, and the lines powerd logs for the
# request and each step.
TOOL_STARTED = re.compile(r'powertest: running /initfs/bin/shutdown\.run "([^"]*)"')
TOOL_FAILED = re.compile(r'powertest: FAIL[^\n]*')
POWERD_REQUEST = re.compile(r'powerd: (power-off|reboot) asked by principal 0x[0-9a-f]+')
POWERD_FILED = re.compile(r'powerd: filed (unmounted every filesystem|did not unmount every filesystem: \d+)')
POWERD_DEVICED = re.compile(r'powerd: deviced (stopped every driver|did not stop every driver: \d+)')
POWERD_POWER_CALL = re.compile(r'powerd: asking the kernel for the (power-off|reboot)')
POWERD_REFUSED = re.compile(r'powerd: the kernel refused the [^\n]*')

# Lines that end a run as failed. A refused call logs "CapabilityVerify
# missing", which only the refused mode expects.
FATAL_MARKERS = ('DebugPanic(', 'Crashed in module', 'FATAL EXCEPTION OCCURRED', 'Received signal',
                 'did not complete startup')

ARGUMENTS_LINE = 'powertest: arguments'
CALLING = re.compile(r'powertest: calling SystemPower\((\w+)\)')
RETURNED = re.compile(r'powertest: SystemPower\((\w+)\) returned (\d+) \(([^)]*)\)')
STILL_RUNNING = re.compile(r'powertest: still running (\d+) s after the call')
KERNEL_REQUEST = re.compile(r'ScSystemPower: (power-off|reboot) asked by thread [^\n]*')
KERNEL_HALTING = re.compile(r'ScSystemPower: \d+ other core\(s\) asked to halt, calling the platform')
KERNEL_REFUSED = re.compile(r'ScSystemPower: the power-off asked by memory space \d+ was refused: \d+')
CAPABILITY_MISSING = re.compile(r'CapabilityVerify missing capabilities 0x200')
RPI_UNSUPPORTED = re.compile(r'ArchPlatformPower: the Raspberry Pi cannot turn itself off without PSCI, '
                             r'the cores halt and the power can be cut now')
# The Raspberry Pi 4 power-off: boot partition 63 (0x555) in PM_RSTS.
RPI_HALT_PARTITION = re.compile(r'ArchPlatformPower: PM_RSTS is 0x([0-9a-f]+), the firmware halts after the watchdog reset')
KERNEL_FAILED = re.compile(r'ScSystemPower: the platform could not do the (power-off|reboot): (\d+), halting')
# The kernel logs this for each VT-d unit whose translation it turned off
# (kernel/arch/x86/iommu/vtd/unit.c).
UNIT_STOPPED = re.compile(r'VTDUnitStop: unit at ([0-9a-f]+) no longer translates')

# QEMU trace events of a run with --iommu intel. A guest write of the global
# command register (vtd_reg_write_gcmd) that changes the translation bit is
# followed by vtd_dmar_enable with the new value. A reset of the machine also
# turns translation off, but it shows as vtd_reset_exit and as neither of the
# other two. qemu_system_shutdown_request is the power-off.
UNIT_TRACE_EVENTS = ('vtd_reg_write_gcmd', 'vtd_dmar_enable', 'vtd_reset_exit', 'qemu_system_shutdown_request')
UNIT_COMMAND = re.compile(r'vtd_reg_write_gcmd status 0x[0-9a-f]+ value 0x([0-9a-f]+)')
UNIT_SWITCH = re.compile(r'vtd_dmar_enable enable (\d+)')
MACHINE_END = re.compile(r'(vtd_reset_exit|qemu_system_shutdown_request)\b')
# The translation bit of the global command register.
UNIT_COMMAND_TRANSLATION = 0x80000000


def build_system_image(build, work, logs, output, arguments, manifest, mkcdk):
    """The normal GPT system image with powertest in the ramdisk."""
    cache = sdtransfer_image.read_cache(build)
    arch = cache['VALI_ARCH']
    ramdisk_arch = 'arm64' if arch == 'aarch64' else arch
    model_source = ROOT / ('cmake/models/vali-arm64-gpt.yaml' if arch == 'aarch64' else 'cmake/models/vali-gpt.yaml')
    dll = sdtransfer_image.build_program(build, work, arguments, logs / 'program.log', PROGRAM)
    initrd = sdtransfer_image.build_initrd(build, work, dll, ramdisk_arch, logs / 'mkvafs.log', PROGRAM,
                                           manifest=PROGRAM.directory / manifest,
                                           extra_files=[(build / SHUTDOWN_TOOL[0], SHUTDOWN_TOOL[1])])
    stage = work / 'stage'
    stage.mkdir()
    sdtransfer_image.stage_generic(build, stage, initrd)
    model = work / 'model.yaml'
    model.write_text(model_source.read_text())
    sdhci_card.run_mkcdk(stage, output, sdtransfer_image.GENERIC_IMAGE_SIZE, model, logs / 'mkcdk-system.log', mkcdk)
    if not output.exists() or output.stat().st_size == 0:
        raise SystemExit(f'mkcdk did not build {output}, see {logs}')
    return arch


def build_rpi_boot(build, work, logs, out, arguments, manifest):
    """The boot payload with powertest in the ramdisk, and the board's device
    tree with the PL011 as serial0, so the kernel has a console."""
    dll = sdtransfer_image.build_program(build, work, arguments, logs / 'program.log', PROGRAM)
    initrd = sdtransfer_image.build_initrd(build, work, dll, 'arm64', logs / 'mkvafs.log', PROGRAM,
                                           manifest=PROGRAM.directory / manifest,
                                           extra_files=[(build / SHUTDOWN_TOOL[0], SHUTDOWN_TOOL[1])])
    payload = out / 'boot-payload.bin'
    board = out / 'board.dtb'
    assets = build / 'boot-assets'
    with (logs / 'bundle.log').open('w') as log:
        subprocess.run(['python3', str(ROOT / 'tools/rpi/bundle.py'), '--phoenix', str(build / 'bin/phoenix.mos'),
                        '--ramdisk', str(initrd), '--output', str(payload)],
                       check=True, stdout=log, stderr=subprocess.STDOUT, timeout=300)
        subprocess.run(['fdtoverlay', '-i', str(assets / 'bcm2711-rpi-4-b.dtb'), '-o', str(board),
                        str(assets / 'overlays/disable-bt.dtbo')],
                       check=True, stdout=log, stderr=subprocess.STDOUT, timeout=60)
    return assets / 'kernel8.img', payload, board


def rpi_qemu_command(executable, out, kernel, payload, board, mode):
    """QEMU raspi4b, as in docs/arm64-rpi-boot.md, without an SD card. Only
    the reboot modes let QEMU reset the guest."""
    command = [str(executable), '-machine', 'raspi4b', '-accel', 'tcg', '-m', '2G', '-smp', '4',
               '-kernel', str(kernel), '-initrd', str(payload), '-dtb', str(board),
               '-display', 'none', '-monitor', 'none', '-net', 'none',
               '-serial', f'file:{out.as_posix()}/serial.log']
    if mode not in REBOOT_MODES:
        command.append('-no-reboot')
    return command


def pattern(length, seed):
    """The bytes powertest writes: __PatternByte in powertest.c."""
    return bytes(((index * 167) + ((index >> 11) * 13) + (seed * 29)) & 0xFF for index in range(length))


def check_shutdown_disk(image, partition_name, sector_size):
    """Reads the data partition of image on the host. Every file powertest
    wrote must hold its bytes, and the MFS master record must be consistent.
    The image is mapped, not read, as the system disk is 4 GB."""
    report = {'image': str(image), 'files': {}, 'problems': []}
    with image.open('rb') as handle, mmap.mmap(handle.fileno(), 0, access=mmap.ACCESS_READ) as data:
        try:
            partitions = sdhci_card.read_gpt(data, sector_size)['partitions']
            partition = next(entry for entry in partitions if partition_name in (None, entry['name']))
            volume = sdhci_card.MfsVolume(data, partition['first'], sector_size)
        except (ValueError, StopIteration) as error:
            report['problems'].append(f'the data partition cannot be read: {error!r}')
            return report
        records = {path: record for path, record in volume.walk() if not record['directory']}
        for name, size, seed in SHUTDOWN_FILES:
            record = records.get(name)
            found = volume.read_file(record) if record else None
            report['files'][name] = found == pattern(size, seed)
            if record is None:
                report['problems'].append(f'{name} is missing')
            elif found != pattern(size, seed):
                report['problems'].append(f'{name} holds {len(found)} bytes that differ from the {size} written')
        report['problems'] += sdhci_card.master_record_problems(volume)
    return report


def flush_after_last_write(trace_path):
    """Reads QEMU's trace line by line: the line of the last NVMe write
    (opcode 0x1), of the last Flush and of the last normal shutdown (CC.SHN
    set). Only three numbers are kept, whatever the size of the trace."""
    last_write = last_flush = shutdown = None
    write = re.compile(r'pci_nvme_io_cmd cid \d+ nsid 0x[0-9a-f]+ sqid \d+ opc 0x1\b')
    with trace_path.open(errors='replace') as trace:
        for number, line in enumerate(trace):
            if write.search(line):
                last_write = number
            elif 'pci_nvme_flush_ns' in line:
                last_flush = number
            elif 'pci_nvme_mmio_shutdown_set' in line:
                shutdown = number
    return {'last_write_line': last_write, 'last_flush_line': last_flush, 'shutdown_line': shutdown,
            'flush_after_last_write': last_write is not None and last_flush is not None and last_flush > last_write,
            'shutdown_after_flush': last_flush is not None and shutdown is not None and shutdown > last_flush}


def read_unit_trace(lines):
    """Follows the translation of the VT-d unit through QEMU's trace, from the
    first time it goes on to the next reset or power-off of the machine. Later
    lines belong to the next boot. Only a few lines are kept, whatever the size
    of the trace, each with its number."""
    seen = {'on_write': None, 'on': None, 'off_writes': 0, 'off_write': None, 'offs': 0, 'off': None, 'end': None}
    for number, line in enumerate(lines, 1):
        switch = UNIT_SWITCH.search(line)
        command = UNIT_COMMAND.search(line)
        if seen['on'] is None:
            if command and int(command.group(1), 16) & UNIT_COMMAND_TRANSLATION:
                seen['on_write'] = [number, line.strip()]
            if switch and switch.group(1) == '1':
                seen['on'] = [number, line.strip()]
            continue
        if command and not int(command.group(1), 16) & UNIT_COMMAND_TRANSLATION:
            seen['off_writes'] += 1
            seen['off_write'] = seen['off_write'] or [number, line.strip()]
        elif switch and switch.group(1) == '0':
            seen['offs'] += 1
            seen['off'] = seen['off'] or [number, line.strip()]
        elif MACHINE_END.search(line):
            seen['end'] = [number, line.strip()]
            break
    return seen


def check_unit_stop(mode, iommu, text, trace_lines):
    """Checks when the kernel turned the VT-d unit off. trace_lines are the lines
    of QEMU's trace, or None without --iommu intel."""
    stopped = list(UNIT_STOPPED.finditer(text))
    evidence = {'stop_lines': [match.group(0) for match in stopped]}
    if iommu != 'intel':
        return {'no_unit_stop_line': not stopped}, evidence

    # A reboot starts the unit a second time, so only the first boot is read.
    halting = KERNEL_HALTING.search(text)
    unit = virtio_boot.check_vtd_unit_started(text[:halting.start()] if halting else text)
    trace = read_unit_trace(trace_lines)
    evidence['unit'] = unit
    evidence['trace'] = trace
    checks = {'unit_started': not unit['problems'],
              'trace_guest_turned_translation_on': trace['on_write'] is not None and trace['on'] is not None}
    if mode not in PLATFORM_MODES:
        checks['no_unit_stop_line'] = not stopped
        checks['trace_translation_stayed_on'] = (trace['off_writes'] == 0 and trace['offs'] == 0
                                                 and trace['end'] is None)
        return checks, evidence

    checks['one_unit_stop_line'] = len(stopped) == 1
    checks['stop_line_after_cores_halted'] = (halting is not None and len(stopped) > 0
                                              and stopped[0].start() > halting.start())
    checks['stop_line_names_the_unit'] = ([match.group(1) for match in stopped]
                                          == [address for address, _, _ in unit['waiting']])
    # The lines are in time order, and read_unit_trace ends at the reset or
    # power-off, so an off it found comes before that.
    checks['trace_guest_turned_translation_off'] = (trace['off_writes'] == 1 and trace['offs'] == 1
                                                    and trace['off_write'][0] < trace['off'][0])
    end = 'vtd_reset_exit' if mode in REBOOT_MODES else 'qemu_system_shutdown_request'
    checks['trace_machine_ended_after'] = trace['end'] is not None and end in trace['end'][1]
    return checks, evidence


def qemu_command(executable, arch, out, system, firmware, mode, data_disk=None, machine=None, iommu='none'):
    """The QEMU command line. Only the reboot mode lets QEMU reset the guest.
    No mode passes -no-shutdown, so a power-off ends QEMU. The shutdown mode
    with the system disk writes to it, so it is no snapshot then. data_disk is
    the NVMe namespace image, or None. machine is the AMD64 machine, pc when it
    is None."""
    machine = 'virt-11.1,gic-version=3,iommu=none' if arch == 'aarch64' else machine or 'pc'
    traces = []
    command = [str(executable), '-machine', machine, '-accel', 'tcg',
               '-smp', '4', '-m', '4096', '-display', 'none', '-monitor', 'none',
               '-net', 'none', '-serial', f'file:{out.as_posix()}/serial.log',
               '-drive', f'if=pflash,format=raw,readonly=on,file={firmware.resolve()}',
               '-drive', f'if=pflash,format=raw,file={out.as_posix()}/vars.fd']
    if mode not in REBOOT_MODES:
        command += ['-no-reboot']
    if arch == 'aarch64':
        command += ['-cpu', 'cortex-a57']
    system_device = 'virtio-blk-pci,drive=storage,bootindex=1'
    if iommu == 'intel':
        # QEMU only puts a unit in front of the devices that come after it on
        # the command line. The system disk needs ACCESS_PLATFORM to use device
        # addresses, which QEMU offers without the legacy interface only.
        traces += UNIT_TRACE_EVENTS
        command += ['-device', 'intel-iommu']
        system_device += ',disable-legacy=on,iommu_platform=on'
    snapshot = 'off' if mode == 'shutdown' and data_disk is None else 'on'
    command += ['-drive', f'if=none,id=storage,format=raw,snapshot={snapshot},file={system.as_posix()}',
                '-device', system_device]
    if data_disk is not None:
        command += ['-device', f'nvme,id=nvme0,serial={NVME_SERIAL}',
                    '-drive', f'if=none,id=ns1,format=raw,file={data_disk.as_posix()}',
                    '-device', f'nvme-ns,drive=ns1,bus=nvme0,nsid=1,'
                    f'logical_block_size={NVME_SECTOR_SIZE},physical_block_size={NVME_SECTOR_SIZE}']
        traces += ['pci_nvme_io_cmd', 'pci_nvme_flush_ns', 'pci_nvme_mmio_shutdown_set']
    for event in traces:
        command += ['-trace', event]
    if traces:
        command += ['-D', f'{out.as_posix()}/trace.log']
    return command


def stop(process):
    """Ends QEMU if it still runs, and reaps it. QEMU gets SIGTERM and 10
    seconds to exit, then SIGKILL. The process is not reaped before the kill,
    so its ID can't have been reused by another process. SIGINT and SIGTERM
    are held back until QEMU is reaped, so a second Ctrl-C can't cut this
    short.
    """
    held = signal.pthread_sigmask(signal.SIG_BLOCK, {signal.SIGINT, signal.SIGTERM})
    try:
        if process.poll() is None:
            process.terminate()
            try:
                process.wait(timeout=10)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()
    finally:
        signal.pthread_sigmask(signal.SIG_SETMASK, held)


def exit_on_sigterm(number, frame):
    """Turns SIGTERM into a normal exit. Python skips finally blocks when SIGTERM
    ends the runner, and those blocks end QEMU. Later SIGTERMs are ignored, so
    they can't cut that cleanup short.
    """
    signal.signal(signal.SIGTERM, signal.SIG_IGN)
    sys.exit(128 + number)


def watch(process, out, mode, timeout, rpi):
    """Follows the serial log until the mode's outcome is clear. Returns what
    was seen and whether QEMU ended by itself."""
    seen = {'qemu_exited_by_itself': False, 'qemu_exit_code': None, 'boots': 0, 'failures': [],
            'stopped_by_runner': False, 'seconds': 0}
    started = time.monotonic()
    text = ''
    while time.monotonic() - started < timeout:
        serial_log = out / 'serial.log'
        text = serial_log.read_text(errors='replace') if serial_log.exists() else ''
        seen['boots'] = text.count(ARGUMENTS_LINE)
        seen['failures'] = [line for line in text.splitlines() if any(marker in line for marker in FATAL_MARKERS)]
        if process.poll() is not None:
            seen['qemu_exited_by_itself'] = True
            seen['qemu_exit_code'] = process.returncode
            break
        if seen['failures']:
            break
        # A reset shows as powertest starting a second time.
        if mode in REBOOT_MODES and seen['boots'] >= 2:
            break
        # The Raspberry Pi halts. Give it a few seconds to show it stays so.
        if rpi and mode in ('off', 'shutdown') and (KERNEL_FAILED.search(text) or seen['boots'] >= 2):
            if 'halted_at' not in seen:
                seen['halted_at'] = time.monotonic()
            elif time.monotonic() - seen['halted_at'] > 5:
                del seen['halted_at']
                break
        # A refused call: powertest logs three times that it still runs.
        if mode in ('refused', 'invalid') and any(int(match) >= 3 for match in STILL_RUNNING.findall(text)):
            break
        time.sleep(1)
    seen['seconds'] = round(time.monotonic() - started, 1)
    if process.poll() is None:
        seen['stopped_by_runner'] = True
        stop(process)
    return seen, text


def first(pattern, text):
    match = pattern.search(text)
    return match.group(0) if match else None


def driver_stops(text):
    """The drivers deviced asked to stop, in the order of the log, each with
    its outcome line."""
    asked = [{'id': match.group(1), 'path': match.group(2)} for match in DRIVER_ASKED.finditer(text)]
    outcomes = [{'id': match.group(1), 'path': match.group(2), 'outcome': match.group(3)}
                for match in DRIVER_OUTCOME.finditer(text)]
    return asked, outcomes


def shutdown_checks(mode, text, checks, evidence):
    """The checks of the powerd modes: the tool, powerd's steps, filed and
    deviced, and the order the drivers stopped in."""
    name = 'power-off' if mode == 'shutdown' else 'reboot'
    tool = TOOL_STARTED.search(text)
    request = POWERD_REQUEST.search(text)
    filed_step = POWERD_FILED.search(text)
    deviced_step = POWERD_DEVICED.search(text)
    power_call = POWERD_POWER_CALL.search(text)
    done = FILED_DONE.search(text)
    deviced_done = DEVICED_DONE.search(text)
    asked, outcomes = driver_stops(text)
    evidence['tool_started'] = tool.group(0) if tool else None
    evidence['powertest_failures'] = TOOL_FAILED.findall(text)
    evidence['powerd_request'] = request.group(0) if request else None
    evidence['powerd_filed'] = filed_step.group(0) if filed_step else None
    evidence['powerd_deviced'] = deviced_step.group(0) if deviced_step else None
    evidence['powerd_power_call'] = power_call.group(0) if power_call else None
    evidence['powerd_refused'] = first(POWERD_REFUSED, text)
    evidence['filed_done'] = done.group(0) if done else None
    evidence['deviced_done'] = deviced_done.group(0) if deviced_done else None
    evidence['driver_stops'] = outcomes
    evidence['driver_stop_requests_received'] = text.count(DRIVER_STOP_RECEIVED)
    checks['shutdown_tool_started'] = tool is not None and tool.group(1) == ('' if mode == 'shutdown' else '-r')
    checks['powertest_had_no_failure'] = not evidence['powertest_failures']
    checks['powerd_logged_request'] = request is not None and request.group(1) == name
    # The steps must come in this order in the log: the request, filed,
    # deviced, then the power call.
    positions = [match.start() if match else -1 for match in (request, filed_step, deviced_step, power_call)]
    checks['powerd_steps_in_order'] = -1 not in positions and positions == sorted(positions)
    checks['powerd_filed_step_ok'] = filed_step is not None and filed_step.group(1) == 'unmounted every filesystem'
    checks['powerd_deviced_step_ok'] = deviced_step is not None and deviced_step.group(1) == 'stopped every driver'
    checks['powerd_power_call_kind'] = power_call is not None and power_call.group(1) == name
    checks['powerd_not_refused'] = evidence['powerd_refused'] is None
    checks['filed_unmounted_everything'] = done is not None and done.group(1) == '0'
    checks['deviced_stopped_every_driver'] = deviced_done is not None and deviced_done.group(1) == '0'
    checks['drivers_were_asked'] = len(asked) > 0
    checks['every_asked_driver_stopped'] = ([entry['id'] for entry in asked] ==
                                            [entry['id'] for entry in outcomes if entry['outcome'] == 'stopped'])
    checks['every_driver_got_the_request'] = evidence['driver_stop_requests_received'] == len(asked)
    controllers = [index for index, entry in enumerate(outcomes)
                   if any(name in entry['path'] for name in CONTROLLER_DRIVERS)]
    others = [index for index, entry in enumerate(outcomes) if index not in controllers]
    checks['controllers_stopped_last'] = all(index > other for index in controllers for other in others)
    # powerd makes the power call, not powertest.
    checks['kernel_call_from_powerd'] = 'powerd.dll' in (evidence['kernel_request'] or '')


def rpi_power_off_checks(seen, evidence, checks):
    """The end of a power-off on the Raspberry Pi 4 build: boot partition 63
    with the password in PM_RSTS, then the watchdog reset, which QEMU's model
    turns into a guest shutdown. The halt of the firmware itself is only seen
    on a board."""
    partition = RPI_HALT_PARTITION.search(evidence['rpi_halt_partition'] or '')
    value = int(partition.group(1), 16) if partition else 0
    checks['pm_rsts_has_partition_63'] = partition is not None and (value & 0x555) == 0x555
    checks['pm_rsts_has_password'] = partition is not None and (value >> 24) == 0x5a
    checks['kernel_did_not_halt'] = evidence['kernel_failed'] is None
    checks['qemu_exited_by_itself'] = seen['qemu_exited_by_itself'] and not seen['stopped_by_runner']
    checks['qemu_exit_code_0'] = seen['qemu_exit_code'] == 0
    checks['no_second_boot'] = seen['boots'] == 1


def check(mode, seen, text, rpi):
    """The checks of the mode, each with the line that proves it."""
    calling = CALLING.findall(text)
    returned = RETURNED.search(text)
    checks = {'no_failures': not seen['failures']}
    if mode not in POWERD_MODES:
        checks['powertest_called'] = bool(calling)
    evidence = {
        'calling': first(CALLING, text),
        'returned': returned.group(0) if returned else None,
        'kernel_request': first(KERNEL_REQUEST, text),
        'kernel_halting': first(KERNEL_HALTING, text),
        'kernel_refused': first(KERNEL_REFUSED, text),
        'capability_missing': first(CAPABILITY_MISSING, text),
        'still_running': STILL_RUNNING.findall(text),
        'rpi_unsupported': first(RPI_UNSUPPORTED, text),
        'rpi_halt_partition': first(RPI_HALT_PARTITION, text),
        'kernel_failed': first(KERNEL_FAILED, text),
    }
    if rpi and mode == 'off':
        checks['kernel_logged_request'] = 'power-off' in (evidence['kernel_request'] or '')
        checks['other_cores_halted_first'] = evidence['kernel_halting'] is not None
        checks['call_did_not_return'] = returned is None
        rpi_power_off_checks(seen, evidence, checks)
    elif mode in POWERD_MODES:
        shutdown_checks(mode, text, checks, evidence)
        name = 'power-off' if mode == 'shutdown' else 'reboot'
        checks['kernel_logged_request'] = name in (evidence['kernel_request'] or '')
        if rpi and mode == 'shutdown':
            rpi_power_off_checks(seen, evidence, checks)
        elif mode == 'shutdown':
            checks['qemu_exited_by_itself'] = seen['qemu_exited_by_itself'] and not seen['stopped_by_runner']
        else:
            checks['second_boot'] = seen['boots'] >= 2
            checks['qemu_did_not_exit'] = not seen['qemu_exited_by_itself']
    elif mode == 'off':
        checks['kernel_logged_request'] = 'power-off' in (evidence['kernel_request'] or '')
        checks['other_cores_halted_first'] = evidence['kernel_halting'] is not None
        checks['call_did_not_return'] = returned is None
        checks['qemu_exited_by_itself'] = seen['qemu_exited_by_itself'] and not seen['stopped_by_runner']
    elif mode == 'reboot':
        checks['kernel_logged_request'] = 'reboot' in (evidence['kernel_request'] or '')
        checks['other_cores_halted_first'] = evidence['kernel_halting'] is not None
        checks['call_did_not_return'] = returned is None
        checks['second_boot'] = seen['boots'] >= 2
        checks['qemu_did_not_exit'] = not seen['qemu_exited_by_itself']
    else:
        expected = 'OS_EPERMISSIONS' if mode == 'refused' else 'OS_EINVALPARAMS'
        checks['call_returned_' + expected] = returned is not None and returned.group(3) == expected
        checks['kept_running'] = (not seen['qemu_exited_by_itself']
                                  and any(int(match) >= 3 for match in evidence['still_running']))
        checks['no_kernel_power_step'] = evidence['kernel_halting'] is None
        if mode == 'refused':
            checks['kernel_logged_refusal'] = evidence['kernel_refused'] is not None
            checks['capability_check_logged'] = evidence['capability_missing'] is not None
    return checks, evidence


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--build', type=Path, required=True, help='OS build directory after make install_prepare')
    parser.add_argument('--output', type=Path, required=True, help='New directory for the image and run artifacts')
    parser.add_argument('--mode', choices=sorted(MODES), required=True)
    parser.add_argument('--qemu', type=Path, help='QEMU executable (default: /usr/bin/qemu-system-<arch>)')
    parser.add_argument('--machine', choices=['pc', 'q35'],
                        help='AMD64: the QEMU machine, pc by default. q35 has the ICH9 chipset and a PCI Express '
                             'root complex')
    parser.add_argument('--iommu', choices=['none', 'intel'], default='none',
                        help='AMD64 with --machine q35: intel puts an Intel VT-d unit in front of the PCI devices')
    parser.add_argument('--firmware', type=Path, help='Read-only UEFI code image (generic builds)')
    parser.add_argument('--firmware-vars', type=Path, help='UEFI variables template, copied (generic builds)')
    parser.add_argument('--mkcdk', type=Path, help='mkcdk executable. Defaults to mkcdk from PATH')
    parser.add_argument('--timeout', type=int, default=600)
    parser.add_argument('--keep-images', action='store_true', help='Keep the system image after the run')
    parser.add_argument('--data', choices=('system', 'nvme', 'none'), default='system',
                        help='The data disk of the shutdown mode: the system disk, an NVMe namespace, '
                        'or none to write no files')
    args = parser.parse_args()
    signal.signal(signal.SIGTERM, exit_on_sigterm)
    if args.iommu == 'intel' and args.machine != 'q35':
        parser.error('--iommu=intel requires --machine=q35')

    build = args.build.resolve()
    cache = sdtransfer_image.read_cache(build)
    if args.machine is not None and cache['VALI_ARCH'] != 'amd64':
        parser.error('--machine requires an AMD64 build')
    rpi = cache['VALI_PLATFORM'] == 'rpi'
    if not rpi and (args.firmware is None or args.firmware_vars is None):
        parser.error('--firmware and --firmware-vars are needed for a generic build')
    # Only the generic image is built with mkcdk.
    mkcdk = None if rpi else sdhci_card.find_mkcdk(args.mkcdk)
    if rpi and args.mode == 'shutdown' and args.data != 'none':
        parser.error('a Raspberry Pi build has no disk on QEMU, use --data none')
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    logs = out / 'logs'
    logs.mkdir()
    kind, manifest = MODES[args.mode]
    arguments = f'{kind} {DELAY_SECONDS}'
    nvme = args.mode == 'shutdown' and args.data == 'nvme'
    files = args.mode == 'shutdown' and args.data != 'none'
    if files:
        arguments += ' ' + (f'/storage/{NVME_SERIAL}-n1/{NVME_LABEL}' if nvme else '/data')

    system = out / 'system.img'
    data_disk = out / 'nvme-ns1.raw' if nvme else None
    with tempfile.TemporaryDirectory(prefix='vali-power-boot-', dir=out) as directory:
        if rpi:
            arch = cache['VALI_ARCH']
            kernel, payload, board = build_rpi_boot(build, Path(directory), logs, out, arguments, manifest)
        else:
            arch = build_system_image(build, Path(directory), logs, system, arguments, manifest, mkcdk)
        if nvme:
            image, _, _ = nvme_boot.build_data_disk(Path(directory), logs, NVME_LABEL, NVME_SECTOR_SIZE, mkcdk)
            shutil.move(image, data_disk)

    executable = args.qemu or Path('/usr/bin/qemu-system-' + ('aarch64' if arch == 'aarch64' else 'x86_64'))
    version = subprocess.run([str(executable), '--version'], check=True, capture_output=True, text=True).stdout
    (out / 'qemu-version.txt').write_text(version)
    if rpi:
        command = rpi_qemu_command(executable, out, kernel, payload, board, args.mode)
    else:
        shutil.copyfile(args.firmware_vars, out / 'vars.fd')
        command = qemu_command(executable, arch, out, system, args.firmware, args.mode, data_disk,
                               args.machine, args.iommu)
    (out / 'command.json').write_text(json.dumps(command, indent=2))

    with (out / 'qemu.log').open('w') as log:
        # QEMU's temporary disk snapshot must be writable even when the
        # host's default /var/tmp is not.
        process = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=log, stderr=log, cwd=out,
                                   env={**os.environ, 'TMPDIR': str(out)})
        # watch stops QEMU at its normal end and at its timeout. The finally
        # block also ends it on an exception in watch, Ctrl-C or SIGTERM.
        try:
            seen, text = watch(process, out, args.mode, args.timeout, rpi)
        finally:
            stop(process)

    checks, evidence = check(args.mode, seen, text, rpi)
    if args.iommu == 'intel':
        with (out / 'trace.log').open(errors='replace') as trace:
            unit_checks, evidence['iommu'] = check_unit_stop(args.mode, args.iommu, text, trace)
    else:
        unit_checks, evidence['iommu'] = check_unit_stop(args.mode, args.iommu, text, None)
    checks.update(unit_checks)
    if files:
        disk = (check_shutdown_disk(data_disk, None, NVME_SECTOR_SIZE) if nvme
                else check_shutdown_disk(system, 'vali-data', sdhci_card.SECTOR_SIZE))
        evidence['disk'] = disk
        checks['files_on_disk_byte_for_byte'] = all(disk['files'].get(name) for name, _, _ in SHUTDOWN_FILES)
        checks['mfs_records_consistent'] = not disk['problems']
        if nvme:
            evidence['trace'] = flush_after_last_write(out / 'trace.log')
            checks['flush_after_last_write'] = evidence['trace']['flush_after_last_write']
            checks['nvme_shutdown_after_flush'] = evidence['trace']['shutdown_after_flush']
    result = {'arch': arch, 'platform': cache['VALI_PLATFORM'], 'mode': args.mode, 'machine': args.machine,
              'iommu': args.iommu, 'program_arguments': arguments,
              'manifest': manifest, 'mkcdk': mkcdk, 'mkcdk_version': sdhci_card.mkcdk_version(mkcdk) if mkcdk else None,
              'seen': seen, 'evidence': evidence, 'checks': checks, 'pass': all(checks.values())}
    (out / 'results.json').write_text(json.dumps(result, indent=2))
    if not args.keep_images:
        system.unlink(missing_ok=True)
        if data_disk is not None:
            data_disk.unlink(missing_ok=True)
    print(json.dumps({'mode': args.mode, 'arch': arch, 'checks': checks, 'evidence': evidence}, indent=2), flush=True)
    if not result['pass']:
        raise SystemExit('power boot test failed; inspect ' + str(out))


if __name__ == '__main__':
    main()
