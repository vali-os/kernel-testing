"""Boot the system with two NVMe namespaces and check reads, writes and flushes on both.

Stage 3 of docs/nvme-driver-design.md. The runner builds its own system image
from a build directory after `make install_prepare`: the normal GPT model
with the test program testing/target/nvmeio added to the initial ramdisk.
The system boots from that image on VirtIO. One QEMU `nvme` controller
carries two namespaces:

- Namespace 1: 512-byte sectors, holding a GPT disk with one MFS partition
  (label nvme-512) that mkcdk builds with 512-byte sectors.
- Namespace 2: 4096-byte sectors, holding the same kind of disk (label
  nvme-4096) that mkcdk builds with `-z 4096`. mkcdk 1.5.10 writes its GPT at
  the wrong place, so pass a fixed mkcdk with --mkcdk.

Each partition holds generated files (testing/sdhci_card.py) and
manifest.txt, which lists them. filed mounts an MFS partition of this type
at /storage/<Serial>/<label>, and the driver names its disks <SN>-n<NSID>.
On each disk the test program reads every file of the manifest, writes the
files of NEW_FILES, changes OVERWRITE_LENGTH bytes of OVERWRITE_FILE, flushes
each written file with OSFlushFile, and reads the written files back. It
logs the SHA-256 of everything it reads.

QEMU traces each NVMe I/O command (pci_nvme_io_cmd) and each namespace it
flushes (pci_nvme_flush_ns) to trace.log. The runner counts the Flush
commands and the flushed namespaces per namespace ID.

After QEMU has quit, the runner reads both data images on the host with the
MFS reader of testing/sdhci_card.py, at the sector size of the image.

Pass: the controller is ready, both namespaces are registered with their
sector sizes, the program reports PASS, every file it read has the hash the
runner expects, at least one flush reached each namespace, the driver logged
no warning or error, and on the host each written file and the overwritten
file hold exactly the expected bytes while every other file is unchanged.

With --hotplug (stage 6) the controller sits in an `nvme-subsys`, and a third
namespace (3, 512-byte sectors, label nvme-hot) is added through the QEMU
monitor once the program is done with the second disk. The controller sends
a Namespace Attribute Changed notice, the driver registers the disk and filed
mounts it, and the program goes through it like the other two. Then the
runner removes the namespace with `device_del`. The driver must unregister
its disk, and filed must unmount it (FileSystemDestroy). QEMU traces its
asynchronous events (pci_nvme_enqueue_event, pci_nvme_aer*) and Get Log Page
(pci_nvme_get_log) to trace.log. The checks above then also hold for the
third disk, and its image is checked on the host too.

With --iommu intel (AMD64 on --machine q35) the runner adds an Intel VT-d unit,
and both the system disk and the NVMe controller use device addresses. The
checks above then also need that the kernel starts the unit, that the unit
translates the controller's transfers at device addresses of its domain without
a fault, and that the driver uses MSI-X and the controller sent messages. The
unit does not translate the messages, because they go to the interrupt range.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import socket
import subprocess
import tempfile
import time

import sdhci_card
import sdtransfer_image
import virtio_boot

ROOT = Path(__file__).resolve().parents[1]

# Lines that end the run at once, whichever driver logs them.
FATAL_MARKERS = ('DebugPanic(', 'Crashed in module', 'FATAL EXCEPTION OCCURRED', 'Received signal',
                 'CapabilityVerify missing', 'did not complete startup')

# The data disks: namespace ID, sector size, partition label, and whether it
# is added through the monitor (--hotplug) instead of at the start.
NAMESPACES = ((1, 512, 'nvme-512', False), (2, 4096, 'nvme-4096', False), (3, 512, 'nvme-hot', True))
DATA_MIB = 64

# Files the runner puts on each data disk. The sizes cover less than one
# sector, one 4 KiB sector, several buckets, and more than one piece of 128
# and 512 KiB.
DATA_FILES = (
    ('readme.txt', 300),
    ('one-page.bin', 4096),
    ('docs/notes.txt', 700),
    ('docs/pattern-64k.bin', 64 * 1024),
    ('data/deep/pattern-300k.bin', 300 * 1024),
    ('data/deep/pattern-700k.bin', 700 * 1024),
)

# What the program writes: name, size, pattern seed. The same table is in
# testing/target/nvmeio/nvmeio.c (g_newFiles), and so are the overwrite
# values below.
NEW_FILES = (
    ('io-small.bin', 300, 1),
    ('io-page.bin', 4096, 2),
    ('io-large.bin', 1200 * 1024, 3),
    ('io-odd.bin', 77777, 4),
)
OVERWRITE_FILE = 'docs/pattern-64k.bin'
OVERWRITE_OFFSET = 10000
OVERWRITE_LENGTH = 5000
OVERWRITE_SEED = 9

PROGRAM = sdtransfer_image.Program('nvmeio', ('nvmeio.c',), 'NVMEIO_ARGUMENTS')


def pattern(first, length, seed):
    """Bytes first to first + length of the program's pattern (__PatternByte)."""
    return bytes(((index * 167) + ((index >> 11) * 13) + seed * 29) & 0xFF
                 for index in range(first, first + length))


def sha256_file(path):
    with Path(path).open('rb') as source:
        return hashlib.file_digest(source, 'sha256').hexdigest()


def identity_pattern(serial):
    """The Identify line of the driver, with the given serial number."""
    return re.compile(r'NVMe (\d+): "([^"]*)", serial "' + re.escape(serial) + r'", firmware "([^"]*)", '
                      r'vendor 0x([0-9a-f]{4}), MDTS (\d+) \((\d+) KiB\), VWC (\d), namespaces (\d+), '
                      r'SQES 0x([0-9a-f]{2}), CQES 0x([0-9a-f]{2})')


def expected_contents(files_directory):
    """What each file the program reads back must hold: path -> bytes."""
    expected = {name: pattern(0, size, seed) for name, size, seed in NEW_FILES}
    original = bytearray((files_directory / OVERWRITE_FILE).read_bytes())
    original[OVERWRITE_OFFSET:OVERWRITE_OFFSET + OVERWRITE_LENGTH] = pattern(
        OVERWRITE_OFFSET, OVERWRITE_LENGTH, OVERWRITE_SEED)
    expected[OVERWRITE_FILE] = bytes(original)
    return expected


def build_data_disk(work, logs, label, sector_size, mkcdk):
    """Build one data disk with mkcdk. Returns (image, {path: sha256}, {path: bytes after the run})."""
    source = work / f'{label}-source'
    files = source / 'files'
    files.mkdir(parents=True)
    hashes = sdhci_card.write_card_files(files, DATA_FILES)
    manifest = ''.join(path + '\n' for path, _ in DATA_FILES).encode()
    hashes['manifest.txt'] = hashlib.sha256(manifest).hexdigest()
    (files / 'manifest.txt').write_bytes(manifest)
    expected = expected_contents(files)
    model = source / 'disk.yaml'
    sdhci_card.write_model(model, label, sdhci_card.MFS_USER_TYPE, 'files')
    image = work / f'{label}.raw'
    with (logs / f'mkcdk-{label}.log').open('w') as log:
        subprocess.run([mkcdk, '-o', str(image), '-s', f'{DATA_MIB}MB', '-z', str(sector_size), str(model)],
                       cwd=source, check=True, stdout=log, stderr=subprocess.STDOUT, timeout=300)
    if not image.exists() or image.stat().st_size != DATA_MIB * 1024 * 1024:
        raise SystemExit(f'mkcdk did not build {image}, see {logs}')
    return image, hashes, expected


def check_data_disk(image, sector_size, hashes):
    """What the host finds in a data disk before the boot."""
    data = image.read_bytes()
    report = {'sector_size': sector_size, 'gpt_at_lba1': data[sector_size:sector_size + 8] == b'EFI PART'}
    if report['gpt_at_lba1']:
        report['writer_problems'] = sdhci_card.writer_problems(data, hashes, sector_size)
    else:
        report['writer_problems'] = [f'no GPT header at LBA 1 (byte {sector_size}); use a mkcdk with the GPT fix']
    return report


def check_data_disk_after(image, sector_size, hashes, expected):
    """Read a data disk on the host after the run. Every written file and the
    overwritten file must hold exactly the expected bytes, and every other
    file must be unchanged."""
    data = image.read_bytes()
    report = {'files': {}, 'problems': []}
    try:
        volume = sdhci_card.MfsVolume(data, sdhci_card.read_gpt(data, sector_size)['partitions'][0]['first'],
                                      sector_size)
    except ValueError as error:
        report['problems'].append(f'the disk cannot be read: {error}')
        return report
    records = {path: record for path, record in volume.walk() if not record['directory']}
    for path, contents in expected.items():
        record = records.get(path)
        found = volume.read_file(record) if record else None
        report['files'][path] = found == contents
        if found != contents:
            report['problems'].append(f'{path} does not hold the expected {len(contents)} bytes')
    for path, sha in hashes.items():
        if path in expected:
            continue
        record = records.get(path)
        unchanged = record is not None and hashlib.sha256(volume.read_file(record)).hexdigest() == sha
        report['files'][path] = unchanged
        if not unchanged:
            report['problems'].append(f'{path} changed')
    report['problems'] += sdhci_card.master_record_problems(volume)
    return report


def check_hotplug(text, trace_path, hotplug, disk):
    """What the serial log and the QEMU trace show of the added and removed
    namespace."""
    trace_text = trace_path.read_text(errors='replace') if trace_path.exists() else ''
    added = text[hotplug.get('added_at_serial_bytes', len(text)):hotplug.get('removed_at_serial_bytes', len(text))]
    removed = text[hotplug.get('removed_at_serial_bytes', len(text)):]
    device = re.search(r'is disk (\d+),', disk['disk_line'] or '')
    changed = re.search(r'NVMe \d+: \d+ namespace\(s\) changed[^\n]*', added)
    gone = re.search(r'NVMe \d+: namespace 3 changed or is gone, disk \d+ is removed', removed)
    # The namespace is gone, so the reason is DISK_GONE (1), and MFS frees
    # the mount without a flush to the removed disk.
    unregister = re.search(rf'sys_storage_unregister_invocation\(driver=\d+, device={device.group(1)}, reason=1\)',
                           removed) if device else None
    destroy = re.search(r'FileSystemDestroy\([^\n]*', removed)
    skipped = re.search(r'FsDestroy the storage is gone, it is not flushed', removed)
    flush_failed = re.search(r'FsDestroy failed to flush the storage[^\n]*', removed)
    report = {
        'events_enqueued': re.findall(r'pci_nvme_enqueue_event type 0x[0-9a-f]+ info 0x[0-9a-f]+ lid 0x[0-9a-f]+',
                                      trace_text),
        'aer_completions': re.findall(r'pci_nvme_aer_post_cqe type 0x[0-9a-f]+ info 0x[0-9a-f]+ lid 0x[0-9a-f]+',
                                      trace_text),
        'changed_list_reads': re.findall(r'pci_nvme_get_log cid \d+ lid 0x4 [^\n]*', trace_text),
        'changed_line_after_add': changed.group(0) if changed else None,
        'removed_line': gone.group(0) if gone else None,
        'filed_unregister': unregister.group(0) if unregister else None,
        'filed_destroy_after_remove': destroy.group(0) if destroy else None,
        'flush_skipped': skipped is not None,
        'flush_failure': flush_failed.group(0) if flush_failed else None,
    }
    report['pass'] = (disk['pass'] and changed is not None and gone is not None and unregister is not None
                      and destroy is not None and skipped is not None and flush_failed is None
                      and len(report['aer_completions']) >= 2)
    return report


def build_system_image(build, work, logs, output, arguments, mkcdk):
    """The normal GPT system image with the test program in the ramdisk."""
    cache = sdtransfer_image.read_cache(build)
    arch = cache['VALI_ARCH']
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


def count_flushes(trace_lines):
    """Flush commands and flushed namespaces per namespace ID, from the lines of trace.log."""
    commands = {}
    flushed = {}
    for line in trace_lines:
        match = re.search(r'pci_nvme_io_cmd cid \d+ nsid 0x([0-9a-f]+) sqid \d+ opc 0x([0-9a-f]+)', line)
        if match and int(match.group(2), 16) == 0:
            namespace = int(match.group(1), 16)
            commands[namespace] = commands.get(namespace, 0) + 1
        match = re.search(r'pci_nvme_flush_ns nsid 0x([0-9a-f]+)', line)
        if match:
            namespace = int(match.group(1), 16)
            flushed[namespace] = flushed.get(namespace, 0) + 1
    return commands, flushed


def check_vtd(text, trace_path, qemu_log):
    """What the serial log and the QEMU trace show of a run behind the VT-d unit.

    Uses the checks of virtio_boot.py for the unit, the domains and the
    translations. The controller must be in one domain and have translated
    transfers there. Its driver must select MSI-X, and the controller must have
    sent messages. A message that does not arrive leaves a command without a
    completion, which the driver reports as a warning.
    """
    domains, problems = virtio_boot.parse_domain_lines(text)
    unit = virtio_boot.check_vtd_unit_started(text)
    problems += unit['problems']
    with trace_path.open(errors='replace') as trace:
        events = virtio_boot.read_trace_events(trace)
    translations = virtio_boot.check_vtd_translations(events, domains)
    problems += translations['problems']
    controller = virtio_boot.find_requester(events, 'nvme')
    own_domains = [domain['domain'] for domain in domains
                   if any(requester['hardware_id'] == controller for requester in domain['requesters'])]
    if controller is None:
        problems.append('the trace has no configuration write to the NVMe controller')
    if len(own_domains) != 1:
        problems.append(f'the NVMe controller is in {len(own_domains)} domains, not one')
    if not translations['translations_by_function'].get(f'{controller or 0:#x}'):
        problems.append('no translation for the NVMe controller')
    if 'translated' not in virtio_boot.ROOT_DMA_LINE.findall(text):
        problems.append('deviced did not describe the root as translated')

    vectors = re.search(r'NVMe \d+: \d+ (\S+) vector\(s\), I/O queue on vector \d+', text)
    if vectors is None or vectors.group(1) != 'MSI-X':
        problems.append('the NVMe driver did not select MSI-X')
    with trace_path.open(errors='replace') as trace:
        messages = sum('pci_nvme_irq_msix ' in line for line in trace)
    if not messages:
        problems.append('the NVMe controller sent no MSI-X message')

    unit_errors = virtio_boot.find_unit_errors(qemu_log)
    fault_lines = [line for line in text.splitlines()
                   if any(prefix in line for prefix in virtio_boot.VTD_FAULT_PATHS)]
    if unit_errors:
        problems.append('QEMU reported errors of the unit')
    if fault_lines:
        problems.append('the serial log has lines from the fault paths')
    return {'unit': unit, 'domains': domains, 'translations': translations,
            'controller_requester': None if controller is None else f'{controller:#x}',
            'controller_domains': own_domains, 'vectors_line': vectors.group(0) if vectors else None,
            'messages': messages, 'unit_errors': unit_errors, 'fault_lines': fault_lines, 'problems': problems}


class Monitor:
    """The QEMU human monitor on a UNIX socket. The socket path is relative,
    as UNIX socket paths are limited to 108 bytes."""

    def __init__(self, directory, name='mon.sock', timeout=30):
        self.socket = socket.socket(socket.AF_UNIX)
        deadline = time.monotonic() + timeout
        while True:
            previous = os.getcwd()
            try:
                os.chdir(directory)
                self.socket.connect(name)
                break
            except (FileNotFoundError, ConnectionRefusedError):
                if time.monotonic() > deadline:
                    raise
                time.sleep(0.5)
            finally:
                os.chdir(previous)
        self.socket.settimeout(10)
        self._read()

    def _read(self):
        data = b''
        while not data.rstrip().endswith(b'(qemu)'):
            data += self.socket.recv(65536)
        return data.decode(errors='replace')

    def run(self, command):
        """Runs one command and returns its output without the echo."""
        self.socket.sendall((command + '\n').encode())
        output = re.sub(r'\x1b\[[0-9;]*[A-Za-z]', '', self._read())
        lines = [line for line in output.splitlines()
                 if line.strip() and line.strip() != '(qemu)' and command not in line]
        return '\n'.join(lines)

    def close(self):
        self.socket.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--build', type=Path, required=True, help='OS build directory after make install_prepare')
    parser.add_argument('--output', type=Path, required=True, help='New directory for the images and run artifacts')
    parser.add_argument('--qemu', type=Path, help='QEMU executable (default: /usr/bin/qemu-system-<arch>)')
    parser.add_argument('--machine', choices=['pc', 'q35'],
                        help='AMD64: the QEMU machine, pc by default. q35 has the ICH9 chipset and a PCI Express '
                             'root complex')
    parser.add_argument('--iommu', choices=['none', 'intel'], default='none',
                        help='AMD64 with --machine q35: intel puts an Intel VT-d unit in front of the PCI devices')
    parser.add_argument('--firmware', type=Path, required=True, help='Read-only UEFI code image')
    parser.add_argument('--firmware-vars', type=Path, required=True, help='UEFI variables template, copied')
    parser.add_argument('--mkcdk', type=Path, help='mkcdk executable. Defaults to mkcdk from PATH')
    parser.add_argument('--serial', default='vali-nvme-0001', help='Serial number given to the NVMe device')
    parser.add_argument('--expect-mdts', type=int, default=7, help='MDTS QEMU reports (7 by default)')
    parser.add_argument('--timeout', type=int, default=600)
    parser.add_argument('--observe-seconds', type=int, default=20,
                        help='How long to keep watching for driver warnings after the test program ended')
    parser.add_argument('--keep-images', action='store_true', help='Keep the system and data images after the run')
    parser.add_argument('--hotplug', action='store_true',
                        help='Add namespace 3 through the monitor during the run and remove it again (stage 6)')
    args = parser.parse_args()
    if args.timeout <= args.observe_seconds:
        parser.error('The timeout must be longer than the observation')
    if args.iommu == 'intel' and args.machine != 'q35':
        parser.error('--iommu=intel requires --machine=q35')

    build = args.build.resolve()
    if args.machine is not None and sdtransfer_image.read_cache(build)['VALI_ARCH'] != 'amd64':
        parser.error('--machine requires an AMD64 build')
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    logs = out / 'logs'
    logs.mkdir()
    mkcdk = sdhci_card.find_mkcdk(args.mkcdk)

    disks = {}
    with tempfile.TemporaryDirectory(prefix='vali-nvme-boot-', dir=out) as directory:
        work = Path(directory)
        for namespace, sector_size, label, hotplug in NAMESPACES:
            if hotplug and not args.hotplug:
                continue
            image, hashes, expected = build_data_disk(work, logs, label, sector_size, mkcdk)
            target = out / f'nvme-ns{namespace}.raw'
            shutil.move(image, target)
            report = check_data_disk(target, sector_size, hashes)
            disks[namespace] = {'label': label, 'sector_size': sector_size, 'image': str(target),
                                'files': hashes, 'host_check': report, 'sha256_before': sha256_file(target),
                                'readable': not report['writer_problems'],
                                'expected': {path: hashlib.sha256(data).hexdigest() for path, data in expected.items()},
                                '_expected_bytes': expected, 'hotplug': hotplug}
        directories = [f'/storage/{args.serial}-n{namespace}/{disk["label"]}'
                       for namespace, disk in disks.items() if disk['readable']]
        # The hot-added disk comes some minutes into the run.
        arguments = ' '.join([('300' if args.hotplug else '60')] + directories)
        system = out / 'system.img'
        arch = build_system_image(build, work, logs, system, arguments, mkcdk)

    executable = args.qemu or Path('/usr/bin/qemu-system-' + ('aarch64' if arch == 'aarch64' else 'x86_64'))
    hashes = {str(path): sha256_file(path) for path in (system, args.firmware, args.firmware_vars)}
    (out / 'image-hashes.json').write_text(json.dumps(hashes, indent=2))
    version = subprocess.run([str(executable), '--version'], check=True, capture_output=True, text=True).stdout
    (out / 'qemu-version.txt').write_text(version)
    shutil.copyfile(args.firmware_vars, out / 'vars.fd')

    machine = 'virt-11.1,gic-version=3,iommu=none' if arch == 'aarch64' else args.machine or 'pc'
    command = [str(executable), '-machine', machine, '-accel', 'tcg',
               '-smp', '4', '-m', '4096', '-display', 'none',
               '-monitor', 'unix:mon.sock,server,nowait' if args.hotplug else 'none',
               '-net', 'none', '-no-reboot', '-serial', f'file:{out.as_posix()}/serial.log',
               '-trace', 'pci_nvme_io_cmd', '-trace', 'pci_nvme_flush_ns', '-trace', 'pci_nvme_enqueue_event*',
               '-trace', 'pci_nvme_aer*', '-trace', 'pci_nvme_get_log', '-D', f'{out.as_posix()}/trace.log',
               '-drive', f'if=pflash,format=raw,readonly=on,file={args.firmware.resolve()}',
               '-drive', f'if=pflash,format=raw,file={out.as_posix()}/vars.fd']
    if arch == 'aarch64':
        command += ['-cpu', 'cortex-a57']
    system_device = 'virtio-blk-pci,drive=storage,bootindex=1'
    if args.iommu == 'intel':
        # QEMU only puts a unit in front of the devices that come after it on
        # the command line. The system disk needs ACCESS_PLATFORM to use device
        # addresses, which QEMU offers without the legacy interface only.
        for event in virtio_boot.VTD_TRACE_EVENTS + ['pci_nvme_irq_msix']:
            command += ['-trace', event]
        command += ['-device', 'intel-iommu']
        system_device += ',disable-legacy=on,iommu_platform=on'
    command += ['-drive', f'if=none,id=storage,format=raw,snapshot=on,file={system.as_posix()}',
                '-device', system_device]
    # A namespace can only be added and removed while the controller is
    # in a subsystem.
    if args.hotplug:
        command += ['-device', 'nvme-subsys,id=subsys0,nqn=vali-nvme-test',
                    '-device', f'nvme,id=nvme0,serial={args.serial},subsys=subsys0']
    else:
        command += ['-device', f'nvme,id=nvme0,serial={args.serial}']
    # The data images are not snapshots: the guest writes them, and the
    # runner reads them on the host after the run.
    for namespace, disk in disks.items():
        if disk['hotplug']:
            continue
        command += ['-drive', f'if=none,id=ns{namespace},format=raw,file={disk["image"]}',
                    '-device', f'nvme-ns,drive=ns{namespace},bus=nvme0,nsid={namespace},'
                    f'logical_block_size={disk["sector_size"]},physical_block_size={disk["sector_size"]}']
    (out / 'command.json').write_text(json.dumps(command, indent=2))

    result = {'arch': arch, 'machine': machine, 'iommu': args.iommu, 'serial': args.serial,
              'program_arguments': arguments, 'ready': False,
              'program_result': None, 'observed_seconds': 0, 'driver_warnings': [], 'failures': [],
              'mkcdk': mkcdk, 'mkcdk_version': sdhci_card.mkcdk_version(mkcdk)}
    hotplug = {'stage': 'off'}
    if args.hotplug:
        hotplug = {'stage': 'waiting to add', 'namespace': 3, 'monitor': []}
        before_hot = f'/storage/{args.serial}-n2/{disks[2]["label"]}/{OVERWRITE_FILE}'
    monitor = None
    text = ''
    with (out / 'qemu.log').open('w') as log:
        # QEMU's temporary disk snapshots must be writable even when the
        # host's default /var/tmp is not. The monitor socket is relative to
        # the working directory.
        process = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=log, stderr=log, cwd=out,
                                   env={**os.environ, 'TMPDIR': str(out)})
        try:
            started = time.monotonic()
            done_at = None
            if args.hotplug:
                monitor = Monitor(out)
            while time.monotonic() - started < args.timeout:
                if process.poll() is not None:
                    result['failures'].append('QEMU exited early')
                    break
                serial_log = out / 'serial.log'
                text = serial_log.read_text(errors='replace') if serial_log.exists() else ''
                lines = text.splitlines()
                result['failures'] = [line for line in lines if any(marker in line for marker in FATAL_MARKERS)]
                # The log tag holds the level, the CPU and the thread. Every
                # line of the driver starts with "NVMe".
                result['driver_warnings'] = [line for line in lines
                                             if re.search(r'\[(?:warn|error)-\d+-\d+\] NVMe', line)]
                if result['failures']:
                    break
                done = re.search(r'nvmeio: result (PASS|FAIL)[^\n]*', text)

                # Hotplug: add namespace 3 when the program is done with the
                # second disk, and remove it when the program has ended.
                if hotplug['stage'] == 'waiting to add' and f'nvmeio: readback {before_hot}' in text:
                    disk = disks[hotplug['namespace']]
                    for line in (f'drive_add 0 if=none,id=hotdrv,format=raw,file={disk["image"]}',
                                 f'device_add nvme-ns,drive=hotdrv,bus=nvme0,nsid={hotplug["namespace"]},id=hotns,'
                                 f'logical_block_size={disk["sector_size"]},physical_block_size={disk["sector_size"]}'):
                        hotplug['monitor'].append([line, monitor.run(line)])
                    hotplug['stage'] = 'added'
                    hotplug['added_at_serial_bytes'] = len(text)
                    print('NVMe: namespace 3 added', flush=True)
                if hotplug['stage'] == 'added' and done is not None:
                    hotplug['monitor'].append(['device_del hotns', monitor.run('device_del hotns')])
                    hotplug['stage'] = 'removed'
                    hotplug['removed_at_serial_bytes'] = len(text)
                    hotplug['removed_at'] = time.monotonic()
                    print('NVMe: namespace 3 removed', flush=True)
                if hotplug['stage'] == 'removed':
                    tail = text[hotplug['removed_at_serial_bytes']:]
                    gone = re.search(r'NVMe \d+: namespace 3 changed or is gone, disk \d+ is removed', tail)
                    if gone or time.monotonic() - hotplug['removed_at'] > 120:
                        hotplug['stage'] = 'done'
                if hotplug['stage'] not in ('off', 'done'):
                    time.sleep(1)
                    continue

                if done is not None and done_at is None:
                    done_at = time.monotonic()
                    print(f'NVMe: {done.group(0)}; observing {args.observe_seconds}s', flush=True)
                if done_at is not None and time.monotonic() - done_at >= args.observe_seconds:
                    break
                time.sleep(1)
            result['observed_seconds'] = round(time.monotonic() - done_at, 1) if done_at else 0
        finally:
            if monitor is not None:
                monitor.close()
            if process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()

    identity = identity_pattern(args.serial).search(text)
    result['identity_line'] = identity.group(0) if identity else None
    result['mdts'] = int(identity.group(5)) if identity else None
    result['vwc'] = int(identity.group(7)) if identity else None
    result['ready'] = re.search(r'NVMe \d+: controller ready', text) is not None
    queues = re.search(r'NVMe \d+: \d+ submission and \d+ completion queues granted[^\n]*', text)
    result['queues_line'] = queues.group(0) if queues else None
    program = re.search(r'nvmeio: result (PASS|FAIL)[^\n]*', text)
    result['program_result'] = program.group(0) if program else None
    trace_path = out / 'trace.log'
    commands, flushed = {}, {}
    if trace_path.exists():
        with trace_path.open(errors='replace') as trace:
            commands, flushed = count_flushes(trace)

    # Each namespace: its disk line, filed's mount, the hashes the program
    # logged, the flushes that reached it, and the host check of its image.
    read_hashes = dict(re.findall(r'nvmeio: file (\S+) \d+ bytes sha256 ([0-9a-f]{64})', text))
    readback_hashes = dict(re.findall(r'nvmeio: readback (\S+) \d+ bytes sha256 ([0-9a-f]{64})', text))
    for namespace, disk in disks.items():
        serial = f'{args.serial}-n{namespace}'
        directory = f'/storage/{serial}/{disk["label"]}'
        line = re.search(rf'NVMe \d+: namespace {namespace} is disk (\d+), "{re.escape(serial)}", '
                         rf'(\d+) sectors of (\d+) bytes', text)
        disk['disk_line'] = line.group(0) if line else None
        disk['registered'] = line is not None and int(line.group(3)) == disk['sector_size']
        mount = re.search(rf'__StorageMount mounting at /storage/{re.escape(serial)}\b', text)
        disk['storage_mount'] = mount.group(0) if mount else None
        disk['read_back'] = {path: read_hashes.get(f'{directory}/{path}') == expected
                             for path, expected in disk['files'].items()}
        disk['written_back'] = {path: readback_hashes.get(f'{directory}/{path}') == expected
                                for path, expected in disk['expected'].items()}
        disk['write_lines'] = re.findall(rf'nvmeio: (?:wrote|overwrote) {re.escape(directory)}/[^\n]*', text)
        disk['flush_commands'] = commands.get(namespace, 0)
        disk['flushed_namespace_events'] = flushed.get(namespace, 0)
        disk['sha256_after'] = sha256_file(disk['image'])
        disk['host_check_after'] = check_data_disk_after(Path(disk['image']), disk['sector_size'], disk['files'],
                                                         disk.pop('_expected_bytes'))
        disk['pass'] = (disk['readable'] and disk['registered'] and all(disk['read_back'].values())
                        and all(disk['written_back'].values()) and disk['flush_commands'] >= 1
                        and not disk['host_check_after']['problems'])
    result['disks'] = disks
    if args.hotplug:
        hotplug.update(check_hotplug(text, trace_path, hotplug, disks[3]))
    result['hotplug'] = hotplug
    if args.iommu == 'intel':
        result['vtd'] = check_vtd(text, trace_path, out / 'qemu.log')
    result['pass'] = (result['ready'] and not result['failures'] and not result['driver_warnings']
                      and result['mdts'] == args.expect_mdts and result['observed_seconds'] >= args.observe_seconds
                      and result['program_result'] is not None and 'PASS' in result['program_result']
                      and all(disk['pass'] for disk in disks.values())
                      and (not args.hotplug or hotplug['pass'])
                      and (args.iommu == 'none' or not result['vtd']['problems']))
    (out / 'results.json').write_text(json.dumps(result, indent=2))
    print(json.dumps(result, indent=2), flush=True)
    if not args.keep_images:
        system.unlink()
        for disk in disks.values():
            Path(disk['image']).unlink()
    if not result['pass']:
        raise RuntimeError('NVMe boot acceptance failed; inspect ' + str(out))


if __name__ == '__main__':
    main()
