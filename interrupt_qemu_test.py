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
error line after it, and the boot still running and logging afterwards. It
also requires deviced's cleanup after the exit event of the driver: one exit
line, the PCI line with bus mastering off and the MSI reservation released,
and the device unbound with its requests returned and its DMA lease released
after the PCI bus stopped the EDU function (one __PciStopDma line, no line
that keeps a lease or the bus guards).

With --disk-after-exit (and --end-with-interrupts) the runner builds its own
image from --build, an EDU self-test build after make install_prepare: the
staged EFI tree and a system disk with a vali-data partition, both with a
ramdisk that also holds the disk check of testing/target/disktouch. The
check waits --disk-touch-seconds (20), so the EDU driver has ended, then
writes a file of 4 MiB to /data, flushes it, reads it back and compares it.
The disk is a virtio-blk function on the same PCI host as EDU. The run
requires, after the EDU driver's last line, the check's PASS line, virtio-blk
completions, and no warning or error line of virtio, filed or DMA recovery.
It fails on a tree where every function of a PCI host shares one DMA recovery
group: the end of the EDU driver then closes the disk's DMA binding too.
The image is deleted after the run.

With --sleep-probe (and --edu) the run also requires the EDU driver's sleep
probe: one thrd_sleep that must take its full length on the monotonic clock,
with the kernel's wall clock sync inside it. Use it on AMD64 with -smp 1 and
an image with kernel trace, where the driver starts before that sync. Without
the option the probe result is only recorded in results.json.

With --oneshot (and --edu) the image must be built with VALI_EDU_ONESHOT=ON.
The EDU driver then checks the one-shot interrupt line on its PCI INTx pin in
place of MSI (docs/interrupt-oneshot-design.md, stage 2). QEMU's EDU keeps the
pin raised until its status is cleared. The run requires one line of the
driver for each step, with the exact number of deliveries. No line of the MSI
checks is required. Use --machine q35 on AMD64.

With --oneshot and --end-with-interrupts (images with both options ON) the
driver ends its process while the line is held and EDU still raises it. The
runner adds an e1000 network card in a slot with the same INTx line. Its test
driver (testing/modules/edu-next) reserves that line 60 seconds after its
start, first as a one-shot line and then as an ordinary one, and the run
requires that 8 interrupts of the card arrive each time, after the cleanup
line. So the cleanup ended the hold and did not leave the line masked.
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
# line for the interrupt mode a driver selected (librt/libddk/system/interrupts/pci.c).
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
# (InterruptReleaseProcess in kernel/interrupts/group/reap.c). Serial lines
# start with the time since boot in milliseconds.
EDU_END_LINE = 'EDU MSI end with interrupts: ending the driver'
RELEASE_LINE = re.compile(r'InterruptReleaseProcess: process (\d+): released (\d+) groups and (\d+) bus callbacks, '
                          r'disabled (\d+) groups of other processes, (\d+) failures')
SERIAL_TIME = re.compile(r'^(\d{9}) \[(\w+)-', re.M)

# The lines of the one-shot EDU driver (testing/modules/edu/oneshot.c), in this
# order. The numbers are what the driver counted, so each line passes only with
# the count that the design asks for.
EDU_ONESHOT_STEPS = (
    'EDU one-shot step 1: deliveries=1 status=0x1 while held',
    'EDU one-shot step 2: deliveries=1 status=0x0 after the acknowledge',
    'EDU one-shot step 3: causes=64 deliveries=64',
    'EDU one-shot step 4: causes=1 deliveries=2 with an early acknowledge',
    'EDU one-shot step 5: answer=0 deliveries=0 with nothing held',
    'EDU one-shot step 6: causes=2 events=2 with the default handler',
)
EDU_ONESHOT_PASS = 'EDU one-shot self-test: PASS'
EDU_ONESHOT_LINE = re.compile(r'EDU one-shot reserved: line=(-?\d+) pin=(-?\d+) flags=0x([0-9a-f]+) '
                              r'handler=(driver|default)')
EDU_ONESHOT_END_LINE = 'EDU one-shot end with interrupts: ending the driver'
EDU_ONESHOT_END = re.compile(EDU_ONESHOT_END_LINE + r' with line=(-?\d+) held, status=0x1')

# The driver of the next device on the EDU line (testing/modules/edu-next). It
# raises 8 interrupts on the line reserved with INTERRUPT_ONESHOT (0x10), and 8
# on the line reserved again without flags. The slots of the two devices differ by 4, which gives
# them the same INTx line on every machine used here.
NEXT_USER_RESERVED = 'EDU next user: reserved line='
NEXT_USER_DELIVERED = re.compile(r'EDU next user: line=(-?\d+) flags=0x([0-9a-f]+) deliveries=(\d+)')
NEXT_USER_PASS = 'EDU next user self-test: PASS'
NEXT_USER_FAILED = 'EDU next user self-test: FAILED'
NEXT_USER_ROUNDS = (('10', '8'), ('0', '8'))
EDU_SLOT = 0x10
NEXT_USER_SLOT = EDU_SLOT + 4

# INTERRUPT_ACPICONFORM_TRIGGERMODE of os/types/interrupt.h: a level line.
ACPI_CONFORM_LEVEL = 0x2

# deviced's lines for the exit of the EDU driver (services/deviced): the exit
# event of processd handled (__DriverExitJob in core/drivers.c), the PCI side
# of the cleanup (__PciDriverLost in bus/pci/device.c) and the device left
# without a driver (DmDeviceDriverLost in core/devices.c).
DRIVER_EXIT_LINE = re.compile(r'__DriverExitJob: driver (\d+) \((\S*edu-msi\S*)\) process (\d+) ended '
                              r'with exit code 0, (\d+) devices')
PCI_STOP_LINE = re.compile(r'__PciStopDma: \d+:\d+:\d+\.\d+ bus mastering off, its DMA is stopped')
GUARDS_KEPT_MARKERS = ('keeping its bus guards', 'keeps the DMA lease')
PCI_LOST_LINE = re.compile(r'__PciDriverLost: \d+:\d+:\d+\.\d+ bus mastering (\S+), MSI (\S+), MSI-X (\S+)')
DEVICE_LOST_LINE = re.compile(r'DmDeviceDriverLost: device (\d+) \((\w+)\) is unbound: requests ([\w ]+), '
                              r'DMA lease ([\w ]+), bus state (\w+)')

# The result lines of the disk check (testing/target/disktouch), a virtio
# completion, and the parts of warning and error lines that name the storage
# path or DMA recovery. A serial line starts with the time and the level.
DISKTOUCH_PASS = re.compile(r'disktouch: PASS (\d+)')
DISKTOUCH_FAILED = re.compile(r'disktouch: FAILED [^\n]*')
VIRTIO_COMPLETION = 'VirtioSplitQueuePoll queue='
STORAGE_FAULT = re.compile(r'^\d{9} \[(?:warn|error)-[^\]]*\] [^\n]*(?:[Vv]irtio|filed|VFS|[Ss]torage|DMA recovery)'
                           r'[^\n]*', re.M)
DISK_TOUCH_MIB = 4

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


def __check_driver_exit(text, end, problems, oneshot):
    """deviced's side of the end of the EDU driver, from position end on.
    The one-shot driver holds no MSI reservation and no DMA context, so its
    cleanup releases no message and stops no DMA. Adds each problem to
    problems and returns the lines found."""
    msi = 'unused' if oneshot else 'released'
    exits = list(DRIVER_EXIT_LINE.finditer(text, end))
    pci = list(PCI_LOST_LINE.finditer(text, end))
    unbound = list(DEVICE_LOST_LINE.finditer(text, end))
    found = {'exit': exits[0][0] if exits else None, 'pci': pci[0][0] if pci else None,
             'unbound': unbound[0][0] if unbound else None}
    if len(exits) != 1:
        problems.append(f'expected one exit line of deviced for the EDU driver, found {len(exits)}')
        return found
    if exits[0][4] != '1':
        problems.append('the EDU driver should have one device: ' + exits[0][0])
    if len(pci) != 1 or pci[0].groups() != ('off', msi, 'unused'):
        problems.append(f'expected one PCI cleanup line with bus mastering off and MSI {msi}, found '
                        + str([match[0] for match in pci]))
    # The MSI driver ends with its DMA context open, so the kernel asks deviced to
    # stop its recovery group, which is the EDU function alone. The PCI bus
    # turns its bus mastering off, and the lease is released after the stop.
    stops = list(PCI_STOP_LINE.finditer(text, end))
    found['stop'] = stops[0][0] if stops else None
    expected_stops = 0 if oneshot else 1
    if len(stops) != expected_stops:
        problems.append(f'expected {expected_stops} __PciStopDma lines for the EDU function, found {len(stops)}')
    kept = [marker for marker in GUARDS_KEPT_MARKERS if marker in text[end:]]
    if kept:
        problems.append('a lease or the bus guards were kept: ' + ', '.join(kept))
    if (len(unbound) != 1 or unbound[0][3] != 'returned' or unbound[0][4] != 'released' or
            unbound[0][5] != 'released'):
        problems.append('expected one device unbound with its requests returned and its DMA lease and bus '
                        'state released, found ' + str([match[0] for match in unbound]))
    elif pci and not exits[0].start() < pci[0].start() < unbound[0].start():
        problems.append('the deviced cleanup lines are out of order')
    return found


def check_disk_after_exit(text):
    """Check that the disk on the PCI host of EDU still works after the EDU
    driver ended with its DMA open.

    Requires, after the driver's last line, one PASS line of the disk check
    for its file, no FAILED line, at least one virtio completion, and no
    warning or error line of virtio, filed or DMA recovery. Returns what was
    found and the problems.
    """
    problems = []
    end = text.find(EDU_END_LINE)
    if end < 0:
        return {'problems': ['the EDU driver never ended, so the disk was not checked after it']}
    after = text[end:]
    passes = DISKTOUCH_PASS.findall(after)
    failures = DISKTOUCH_FAILED.findall(text)
    completions = after.count(VIRTIO_COMPLETION)
    faults = STORAGE_FAULT.findall(after)
    if passes != [str(DISK_TOUCH_MIB * 1024 * 1024)]:
        problems.append(f'expected one disktouch PASS line of {DISK_TOUCH_MIB} MiB after the EDU driver ended, '
                        f'found {passes}')
    if failures:
        problems.append('the disk check failed: ' + failures[0])
    if completions == 0:
        problems.append('no virtio completion after the EDU driver ended')
    if faults:
        problems.append(f'{len(faults)} storage or DMA recovery warnings after the EDU driver ended, '
                        f'the first: {faults[0]}')
    return {'passes': passes, 'failures': failures, 'virtio_completions_after_end': completions,
            'storage_faults': faults[:5], 'problems': problems}


def build_disk_touch_image(build, output, arch, seconds, mkcdk):
    """Stage the EFI tree and build the system disk for --disk-after-exit.

    Both hold the build's ramdisk with the disk check added as a service.
    Returns the EFI tree and the disk image, both in output.
    """
    import sdhci_card
    import sdtransfer_image

    cache = sdtransfer_image.read_cache(build)
    if (cache['VALI_ARCH'] == 'aarch64') != (arch == 'arm64'):
        raise SystemExit(f'--build {build} is a {cache["VALI_ARCH"]} build, the run is {arch}')
    program = sdtransfer_image.PROGRAMS['disktouch']
    logs = output / 'logs'
    logs.mkdir(exist_ok=True)
    work = output / 'disktouch-work'
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir()
    dll = sdtransfer_image.build_program(build, work, f'{seconds} {DISK_TOUCH_MIB} /data',
                                         logs / 'disktouch-program.log', program)
    initrd = sdtransfer_image.build_initrd(build, work, dll, arch, logs / 'disktouch-mkvafs.log', program)

    esp = output / 'esp'
    shutil.rmtree(esp, ignore_errors=True)
    (esp / 'EFI/BOOT').mkdir(parents=True)
    (esp / 'EFI/vali').mkdir(parents=True)
    loader = 'BOOTAA64.EFI' if arch == 'arm64' else 'BOOTX64.EFI'
    shutil.copyfile(build / 'boot-assets/boot/EFI/BOOT' / loader, esp / 'EFI/BOOT' / loader)
    for name in ('kernel.mos', 'phoenix.mos'):
        shutil.copyfile(build / 'deploy/hdd/boot' / name, esp / 'EFI/vali' / name)
    shutil.copyfile(initrd, esp / 'EFI/vali/initrd.mos')

    stage = work / 'stage'
    stage.mkdir()
    sdtransfer_image.stage_generic(build, stage, initrd)
    model = work / 'model.yaml'
    model.write_text((sdtransfer_image.ROOT / ('cmake/models/vali-arm64-gpt.yaml' if arch == 'arm64' else
                              'cmake/models/vali-gpt.yaml')).read_text())
    disk = output / 'system.img'
    sdhci_card.run_mkcdk(stage, disk, sdtransfer_image.GENERIC_IMAGE_SIZE, model, logs / 'disktouch-mkcdk.log',
                         sdhci_card.find_mkcdk(mkcdk))
    if not disk.exists() or disk.stat().st_size == 0:
        raise SystemExit(f'mkcdk did not build {disk}, see {logs}')
    shutil.rmtree(work)
    return esp, disk


def check_oneshot(text):
    """Check the steps of the one-shot EDU driver.

    Requires each step line exactly once and in order, then the PASS line. The
    driver must have reserved one level line twice: first with its own fast
    handler, then with the default handler of the kernel. Returns that line
    with its trigger flags, and the problems found.
    """
    problems = []
    position = 0
    for step in EDU_ONESHOT_STEPS + (EDU_ONESHOT_PASS,):
        if text.count(step) != 1:
            problems.append(f'expected one line "{step}", found {text.count(step)}')
            continue
        if text.find(step) < position:
            problems.append(f'out of order: "{step}"')
        position = text.find(step)
    reserved = [match.groups() for match in EDU_ONESHOT_LINE.finditer(text)]
    if [handler for *_, handler in reserved] != ['driver', 'default'] or reserved[0][:3] != reserved[1][:3]:
        problems.append(f'expected one line reserved with the driver\'s and then the default handler, found {reserved}')
    elif not int(reserved[0][2], 16) & ACPI_CONFORM_LEVEL:
        problems.append(f'the line is not described as a level line: {reserved[0]}')
    return {'line': int(reserved[0][0]) if reserved else None,
            'trigger_flags': int(reserved[0][2], 16) if reserved else None, 'problems': problems}


def check_next_user(text):
    """Check that the EDU line works again after its driver ended with it held.

    The next driver of the line must reserve it after the kernel's cleanup
    line, on the line that the EDU driver named last, and must see every
    interrupt that it raises, as a one-shot line and as an ordinary one. A
    line that the cleanup left masked or held delivers none. Returns the line
    and flags with the deliveries of each round, and the problems found.
    """
    problems = []
    ended = EDU_ONESHOT_END.search(text)
    release = RELEASE_LINE.search(text, ended.end()) if ended else None
    if release is None:
        return {'problems': ['no cleanup line after the EDU driver ended with its line held']}
    if text.find(NEXT_USER_RESERVED) < release.start():
        problems.append('the next driver did not reserve the line after the cleanup of the EDU driver')
    rounds = [match.groups() for match in NEXT_USER_DELIVERED.finditer(text)]
    expected = [(ended[1], *values) for values in NEXT_USER_ROUNDS]
    if rounds != expected:
        problems.append(f'expected (line, flags, deliveries) {expected} for the next driver, found {rounds}')
    return {'rounds': rounds, 'problems': problems}


def check_end_with_interrupts(text, oneshot=False):
    """Check the cleanup after the EDU driver ended with an enabled interrupt.

    Requires the driver's last line, then exactly one cleanup line of the
    kernel for one group, no bus callbacks, no groups of other processes and
    no failures, no error line from the driver's last line on, and at least
    one log line after the cleanup line, as a sign that the system still runs.
    deviced must then handle the exit event of the driver once, for one
    device: bus mastering off and the MSI reservation released on the PCI
    side, the EDU function stopped by turning its bus mastering off, and the
    device unbound with its requests returned and its DMA lease released.
    With oneshot, the driver is the one-shot EDU driver, which ends with its
    line held and has no message and no DMA. Returns the measured times and
    the problems found.
    """
    problems = []
    end = text.find(EDU_ONESHOT_END_LINE if oneshot else EDU_END_LINE)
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
    deviced = __check_driver_exit(text, end, problems, oneshot)
    return {'process': int(release[1]), 'driver_end_ms': times[end][0], 'deviced': deviced,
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


def split_guest_errors(errors):
    """Read QEMU's guest error log and return the lines of its ITS and GICv3
    model, and the lines of other devices."""
    lines = errors.read_text(errors='replace').splitlines() if errors.exists() else []
    return ([line for line in lines if GIC_ERROR.match(line)],
            [line for line in lines if not GIC_ERROR.match(line)])


def check_gic_errors(errors):
    """Check only that QEMU's ITS and GICv3 model wrote no guest error, for a
    run whose self-test uses no message interrupt."""
    gic, other = split_guest_errors(errors)
    return {'gic_errors': gic, 'other_guest_errors': other,
            'problems': ['QEMU\'s ITS or GICv3 model refused the kernel: ' + '; '.join(gic[:5])] if gic else []}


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
    gic, other = split_guest_errors(errors)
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
            'other_guest_errors': other, 'problems': problems}


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--arch', choices=['amd64', 'arm64'], default='amd64')
    parser.add_argument('--qemu', type=Path, required=True)
    parser.add_argument('--code', type=Path, required=True)
    parser.add_argument('--vars', type=Path, required=True)
    parser.add_argument('--esp', type=Path,
                        help='Staged EFI tree. Not with --disk-after-exit, which stages its own')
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
    parser.add_argument('--oneshot', action='store_true',
                        help='With --edu, require the one-shot interrupt line self-test on the INTx pin of EDU '
                             '(VALI_EDU_ONESHOT=ON images)')
    parser.add_argument('--machine', choices=['pc', 'q35'], default='pc',
                        help='AMD64: the QEMU machine')
    parser.add_argument('--disk-after-exit', action='store_true',
                        help='With --end-with-interrupts, build an image from --build with the disk check of '
                             'testing/target/disktouch, and require that the disk on the PCI host of EDU '
                             'still works after the EDU driver ended')
    parser.add_argument('--build', type=Path,
                        help='EDU self-test build directory after make install_prepare, for --disk-after-exit')
    parser.add_argument('--disk-touch-seconds', type=int, default=20,
                        help='How long the disk check waits before it writes, for --disk-after-exit')
    parser.add_argument('--mkcdk', type=Path, help='mkcdk executable for --disk-after-exit (default: from PATH)')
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
    if args.oneshot and not args.edu:
        parser.error('--oneshot requires --edu')
    if args.oneshot and (args.sleep_probe or args.disk_after_exit):
        parser.error('--sleep-probe and --disk-after-exit need the MSI self-test, not --oneshot')
    if args.arch == 'arm64' and args.machine != 'pc':
        parser.error('--machine q35 requires AMD64')
    if args.sleep_probe and not args.edu:
        parser.error('--sleep-probe requires --edu')
    if args.disk_after_exit:
        if not args.end_with_interrupts:
            parser.error('--disk-after-exit requires --end-with-interrupts')
        if args.build is None or args.esp is not None or args.disk is not None:
            parser.error('--disk-after-exit takes --build, and builds its own EFI tree and disk')
    elif args.esp is None:
        parser.error('--esp is required')
    debug = args.debug_state or args.debug_exceptions
    if args.arch == 'arm64' and (args.no_hpet or args.kernel_selftest or debug):
        parser.error('--no-hpet, --kernel-selftest and the debug options require AMD64')
    args.output.mkdir(parents=True, exist_ok=True)
    if args.disk_after_exit:
        args.esp, args.disk = build_disk_touch_image(args.build.resolve(), args.output.resolve(), args.arch,
                                                     args.disk_touch_seconds, args.mkcdk)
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
        machine = ['-machine', args.machine + (',hpet=off' if args.no_hpet else '')]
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
    if args.oneshot:
        command += ['-device', f'edu,addr={EDU_SLOT:#x}']
        if args.end_with_interrupts:
            # Without its option ROM the firmware leaves the card alone.
            command += ['-device', f'e1000,addr={NEXT_USER_SLOT:#x},romfile=']
    elif args.edu:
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
                        'EDU one-shot self-test: FAILED', NEXT_USER_FAILED,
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
                # The one-shot driver has no claims.
                claims = ({line: line in text for line in EDU_CLAIM_LINES[args.arch]}
                          if args.edu and not args.oneshot else {})
                edu_pass = EDU_ONESHOT_PASS if args.oneshot else 'EDU MSI self-test: PASS'
                ready = (kernel_ready and intx_ready and len(online) == args.smp - 1 and
                        (not args.edu or edu_pass in text) and all(claims.values()) and
                        # The next driver of the EDU line waits on purpose.
                        (not (args.oneshot and args.end_with_interrupts) or NEXT_USER_PASS in text) and
                        (not args.rocker or 'ROCKER MSI-X self-test: PASS' in text) and
                        args.require in text and
                        # The disk check waits on purpose, so its result line
                        # also starts the observation window.
                        (not args.disk_after_exit or DISKTOUCH_PASS.search(text) or
                         DISKTOUCH_FAILED.search(text)))
                # Slow userspace startup must not consume the observation window.
                # The overall deadline still bounds startup plus observation.
                if ready and ready_since is None:
                    ready_since = time.monotonic()
                    print(f'SMP={args.smp}: all boot milestones reached; observing for 40 seconds', flush=True)
                if ready and time.monotonic() - ready_since >= 40:
                    its = None
                    if args.arch == 'arm64' and args.oneshot:
                        its = check_gic_errors(errors)
                    elif args.arch == 'arm64':
                        modes = (['MSI'] if args.edu else []) + (['MSI-X'] if args.rocker else [])
                        its = check_its_delivery(text, modes, errors)
                    ended = check_end_with_interrupts(text, args.oneshot) if args.end_with_interrupts else None
                    oneshot = check_oneshot(text) if args.oneshot else None
                    next_user = check_next_user(text) if args.oneshot and args.end_with_interrupts else None
                    touched = check_disk_after_exit(text) if args.disk_after_exit else None
                    probe = check_sleep_probe(text) if args.edu and not args.oneshot else None
                    probe_failed = args.sleep_probe and bool(probe['problems'])
                    result = {'pass': ((its is None or not its['problems']) and
                                       (ended is None or not ended['problems']) and
                                       (oneshot is None or not oneshot['problems']) and
                                       (next_user is None or not next_user['problems']) and
                                       (touched is None or not touched['problems']) and not probe_failed),
                              'end_with_interrupts': ended,
                              'oneshot': oneshot, 'next_user': next_user,
                              'disk_after_exit': touched,
                              'sleep_probe': probe,
                              'arch': args.arch, 'machine': machine[1], 'its': its, 'edu_claims': claims,
                              'edu_stale_message': next((match[1] for match in EDU_STALE_MESSAGE.finditer(text)),
                                                        None),
                              'cpus': args.smp,
                              'kernel_selftest': args.kernel_selftest,
                              'edu_msi': args.edu and not args.oneshot, 'rocker_msix': args.rocker,
                              'forced_intx': args.intx,
                              'intx_callbacks': text.count('OnEvent interrupt status=0x1'),
                              'virtio_completions': text.count('VirtioSplitQueuePoll queue='),
                              'observed_seconds': time.monotonic() - ready_since}
                    (args.output / 'results.json').write_text(json.dumps(result, indent=2))
                    print(f'SMP={args.smp}: boot observation complete; serial log: {serial}', flush=True)
                    if not result['pass']:
                        raise RuntimeError(f"Checks failed: ITS {its and its['problems']}, "
                                           f"end with interrupts {ended and ended['problems']}, "
                                           f"one-shot {oneshot and oneshot['problems']}, "
                                           f"next user {next_user and next_user['problems']}, "
                                           f"disk after exit {touched and touched['problems']}, "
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
            # The disk image of --disk-after-exit is 4 GB on disk.
            if args.disk_after_exit:
                args.disk.unlink(missing_ok=True)


if __name__ == '__main__':
    main()
