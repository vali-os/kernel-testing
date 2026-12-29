#!/usr/bin/env python3
"""Boot a built AMD64 kernel through UEFI and BIOS to the post-MMU ACPI checkpoint.

Uses a minimal read-only MFS fixture for BIOS. No host disk builder or system
installation is required. This checks loader handoff, kernel resource/stack
mapping and the kernel's copy of the memory map; it does not assert that later
ACPI or userspace initialization succeeds.
"""
import argparse
import os
from pathlib import Path
import re
import shutil
import signal
import struct
import subprocess
import sys
import time


def run(*arguments):
    subprocess.run([str(argument) for argument in arguments], check=True,
                   stdout=subprocess.DEVNULL)


def symbol(mapping, name):
    return int(re.search(r'^([0-9a-fA-F]+).*?\s' + re.escape(name) + r'$', mapping, re.M)[1], 16)


def stop(*processes):
    """Ends processes that this runner started, and reaps them. None is ignored.

    Each process was started with start_new_session, so it leads its own
    process group. The kill goes to that group only. A process is not reaped
    before the kill, so its ID can't have been reused by another process.
    SIGINT and SIGTERM are held back until every process is reaped, so a
    second Ctrl-C can't cut the cleanup short.
    """
    held = signal.pthread_sigmask(signal.SIG_BLOCK, {signal.SIGINT, signal.SIGTERM})
    try:
        for process in processes:
            if process is None:
                continue
            if process.poll() is None:
                try:
                    os.killpg(process.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
            process.wait()
    finally:
        signal.pthread_sigmask(signal.SIG_SETMASK, held)


def exit_on_sigterm(number, frame):
    """Turns SIGTERM into a normal exit. Python skips finally blocks when SIGTERM
    ends the runner, and those blocks end QEMU and gdb. Later SIGTERMs are ignored,
    so they can't cut that cleanup short.
    """
    signal.signal(signal.SIGTERM, signal.SIG_IGN)
    sys.exit(128 + number)


def failed_check(script, result):
    """The script line of the check that stopped gdb, or None.

    gdb stops the script at the first failed command, logs the script line
    and the error, and exits. For a "python" ... "end" block gdb logs the line
    of "end". The Python traceback (print-stack full) then holds the failed
    line, counted from the first line of the block.
    """
    failure = re.search(r'^\S+:(\d+): Error in sourced command file:\n(.*)$', result, re.M)
    if not failure:
        return None
    lines = script.read_text().splitlines()
    number = int(failure[1])
    inside = re.search(r'File "<string>", line (\d+), in <module>', result)
    if lines[number - 1] == 'end' and inside:
        start = max(index for index in range(number - 1) if lines[index] == 'python')
        number = start + 1 + int(inside[1])
    return f'{script}:{number} ({lines[number - 1].strip()}): {failure[2]}'


def bios_image(output, build, files):
    # The loader only reads this fixture. A single root bucket contains three
    # ordinary file records, each backed by one consecutive run of 4 KiB buckets.
    # Offsets match boot/bios/stage{1,2}'s MFS reader and the MFS record format.
    sector_size = 512
    sectors_per_bucket = 8
    partition_sector = 1
    partition_sectors = 65535
    stage2 = (build / 'deploy/stage2.sys').read_bytes()
    master_sector = 1 + (len(stage2) + 511) // 512
    reserved = (master_sector + 1 + 7) & ~7
    bucket_count = (partition_sectors - reserved) // sectors_per_bucket
    map_sectors = (bucket_count * 8 + 511) // 512
    map_sector = partition_sectors - map_sectors
    backup_sector = map_sector - 1
    data_sector = partition_sector + reserved
    image = bytearray((partition_sectors + partition_sector) * sector_size)
    image[:446] = (build / 'deploy/mbr.sys').read_bytes()[:446]
    struct.pack_into('<8BII', image, 446, 0x80, 0, 2, 0, 0x61, 15, 63, 64,
                     partition_sector, partition_sectors)
    image[510:512] = b'\x55\xaa'
    vbr = bytearray((build / 'deploy/stage1.sys').read_bytes())
    struct.pack_into('<4sBBBHHHQHHQQ', vbr, 3, b'MFS1', 1, 1, 0x80, 512, 63, 16,
                     partition_sectors, reserved, sectors_per_bucket, master_sector, backup_sector)
    image[512:1024] = vbr
    image[1024:1024 + len(stage2)] = stage2
    master = bytearray(512)
    master[:4] = b'MFS1'
    master[12:21] = b'boot-test'
    struct.pack_into('<I', master, 80, 0)
    struct.pack_into('<QQ', master, 92, map_sector, bucket_count * 8)
    map_base = (partition_sector + map_sector) * sector_size
    struct.pack_into('<II', image, map_base, 0xffffffff, 1)
    next_bucket = 1
    for i, name in enumerate(['kernel.mos', 'phoenix.mos', 'initrd.mos']):
        contents = (files / name).read_bytes()
        buckets = (len(contents) + 4095) // 4096
        record = data_sector * sector_size + i * 1024
        struct.pack_into('<III', image, record, 0x80000000, next_bucket, buckets)
        struct.pack_into('<QQ', image, record + 0x30, len(contents), buckets * 4096)
        encoded = name.encode() + b'\0'
        image[record + 0x44:record + 0x44 + len(encoded)] = encoded
        destination = data_sector * sector_size + next_bucket * 4096
        assert destination + len(contents) < backup_sector * sector_size
        image[destination:destination + len(contents)] = contents
        struct.pack_into('<II', image, map_base + next_bucket * 8, 0xffffffff, buckets)
        next_bucket += buckets
    # Leave a valid free run and master checksum even though this gate never
    # mounts the filesystem for writing or starts the filesystem service.
    free_buckets = (backup_sector - reserved) // 8 - next_bucket
    struct.pack_into('<II', image, map_base + next_bucket * 8, 0xffffffff, free_buckets)
    struct.pack_into('<I', master, 76, next_bucket)
    struct.pack_into('<I', master, 8, sum(master))
    for sector in [master_sector, backup_sector]:
        offset = (partition_sector + sector) * sector_size
        image[offset:offset + 512] = master
    output.write_bytes(image)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build', required=True, type=Path)
    parser.add_argument('--uefi-loader', required=True, type=Path)
    parser.add_argument('--firmware', required=True, type=Path)
    parser.add_argument('--lzss', required=True, type=Path)
    parser.add_argument('--mkvafs', required=True, type=Path)
    parser.add_argument('--output-dir', required=True, type=Path)
    parser.add_argument('--acpi', action='store_true', help='Also require successful early ACPI initialization')
    parser.add_argument('--qemu', default='qemu-system-x86_64')
    parser.add_argument('--gdb', default='gdb')
    args = parser.parse_args()
    signal.signal(signal.SIGTERM, exit_on_sigterm)
    build = args.build.resolve()
    directory = args.output_dir.resolve()
    esp = directory / 'esp'
    files = esp / 'EFI/VALI'
    files.mkdir(parents=True, exist_ok=True)
    (esp / 'EFI/BOOT').mkdir(parents=True, exist_ok=True)
    shutil.copy2(args.uefi_loader, esp / 'EFI/BOOT/BOOTX64.EFI')
    shutil.copy2(build / 'bin/phoenix.mos', files / 'phoenix.mos')
    run(args.lzss.resolve(), 'c', build / 'bin/kernel.mos', files / 'kernel.mos')
    ramdisk = directory / 'ramdisk'
    (ramdisk / 'services').mkdir(parents=True, exist_ok=True)
    (ramdisk / 'README').write_text('x86 boot resource fixture\n')
    run(args.mkvafs.resolve(), '--arch', 'amd64', '--out', files / 'initrd.mos', ramdisk)
    bios_image(directory / 'bios.img', build, files)
    data = (build / 'bin/kernel.mos').read_bytes()
    optional = struct.unpack_from('<I', data, 60)[0] + 24
    image_base = struct.unpack_from('<Q', data, optional + 24)[0]
    mapping = (build / 'bin/kernel.map').read_text()
    memory_entry = image_base + symbol(mapping, 'ArchMmuLoadKernel')
    acpi_entry = image_base + symbol(mapping, 'AcpiInitializeEarly')
    panic = image_base + symbol(mapping, 'DebugPanic')
    # The copy of the memory map that ArchMmuLoadKernel keeps (memory-map.c). An
    # entry is 36 bytes: Type, PhysicalBase, VirtualBase, Length, Attributes.
    saved_count = image_base + symbol(mapping, 'g_savedEntryCount')
    saved_state = image_base + symbol(mapping, 'g_savedMapState')
    saved_entries = image_base + symbol(mapping, 'g_savedEntries')
    for mode in ['uefi', 'bios']:
        serial = directory / (mode + '.serial.log')
        debugger = directory / (mode + '.debugger.log')
        script = directory / (mode + '.gdb')
        gdb_socket = directory / (mode + '.gdb.socket')
        if mode == 'uefi':
            machine = 'q35'
            drive = ['-bios', str(args.firmware.resolve()),
                     '-drive', f'if=virtio,format=raw,file=fat:{esp},readonly=on']
        else:
            machine = 'pc'
            # Stage 1 uses CHS reads. Match the fixture's boot-sector geometry
            # explicitly instead of letting QEMU infer it from a small image.
            drive = ['-drive', f'if=none,id=hd0,format=raw,file={directory}/bios.img',
                     '-device', 'ide-hd,drive=hd0,cyls=66,heads=16,secs=63,bios-chs-trans=none']
        # The runner starts QEMU itself, and gdb connects to its gdb stub over a
        # Unix socket. gdb's "target remote | qemu ..." would start QEMU in a
        # session of its own, out of the runner's reach. gdb then also waits
        # forever for that QEMU to exit when a check fails, as QEMU does not exit
        # when gdb closes the pipe.
        qemu_command = [
            args.qemu, '-machine', machine, '-accel', 'tcg', '-cpu', 'qemu64', '-m', '1024', '-smp', '1',
            *drive, '-display', 'none', '-serial', f'file:{serial}', '-monitor', 'none', '-no-reboot',
            '-S', '-gdb', f'unix:{gdb_socket},server=on,wait=off',
        ]
        script.write_text('\n'.join([
            f'target remote {gdb_socket}', 'set python print-stack full',
            f'break *{memory_entry}', f'break *{panic}', 'continue',
            f'python assert int(gdb.parse_and_eval("$pc")) == {memory_entry}, "memory initialization not reached"',
            'delete breakpoints', f'break *{acpi_entry}', f'break *{panic}', 'continue',
            f'python assert int(gdb.parse_and_eval("$pc")) == {acpi_entry}, "page-table/stack switch failed"',
            # After the switch the kernel still has the map: entries were kept,
            # none had to be left out (state 1, __MemoryMapSaved), and the first
            # kept entry is RAM of some type (1 to 6, not Reserved) with a length.
            f'python assert int(gdb.parse_and_eval("*(unsigned int*){saved_count}")) > 0, "memory map not saved"',
            f'python assert int(gdb.parse_and_eval("*(unsigned int*){saved_state}")) == 1, "memory map not saved whole"',
            f'python assert 1 <= int(gdb.parse_and_eval("*(unsigned int*){saved_entries}")) <= 6, "bad first entry type"',
            f'python assert int(gdb.parse_and_eval("*(unsigned long long*){saved_entries + 20}")) != 0, "empty first entry"',
            f'python print("X86 MEMORY MAP ENTRIES", int(gdb.parse_and_eval("*(unsigned int*){saved_count}")))',
            *([
                'set $acpi_return = *(unsigned long long*)$rsp',
                'delete breakpoints', 'break *$acpi_return', f'break *{panic}', 'continue',
                'python assert int(gdb.parse_and_eval("$pc")) == int(gdb.parse_and_eval("$acpi_return")), "ACPI did not return"',
                'python assert int(gdb.parse_and_eval("$eax")) == 0, "early ACPI failed"',
                'python print("X86 EARLY ACPI PASS")',
            ] if args.acpi else []),
            'python print("X86 KERNEL MEMORY PASS")',
            # QEMU may close the connection before it answers "monitor quit".
            # That is the expected end of the run, so the error is not a failed
            # check.
            'python',
            'try:',
            '    gdb.execute("monitor quit")',
            'except gdb.error:',
            '    pass',
            'end',
        ]) + '\n')
        gdb_socket.unlink(missing_ok=True)
        with debugger.open('w') as output:
            qemu = subprocess.Popen(qemu_command, stdin=subprocess.DEVNULL, stdout=output,
                                    stderr=subprocess.STDOUT, start_new_session=True)
            gdb = None
            try:
                # QEMU creates the socket while it starts, before any CPU runs.
                deadline = time.monotonic() + 10
                while not gdb_socket.exists():
                    if qemu.poll() is not None:
                        raise RuntimeError(f'{mode}: QEMU exited with code {qemu.returncode} before it '
                                           f'created {gdb_socket}, inspect {debugger}')
                    if time.monotonic() > deadline:
                        raise RuntimeError(f'{mode}: QEMU did not create {gdb_socket} within 10 seconds')
                    time.sleep(0.1)
                gdb = subprocess.Popen([args.gdb, '-q', '-batch', '-ex',
                                        'set architecture i386:x86-64', '-x', str(script)],
                                       stdout=output, stderr=subprocess.STDOUT, start_new_session=True)
                try:
                    gdb.wait(timeout=55)
                except subprocess.TimeoutExpired:
                    raise RuntimeError(f'{mode}: gdb did not finish within 55 seconds, '
                                       f'inspect {debugger} and {serial}') from None
                # A passing script ends with "monitor quit", so QEMU exits by
                # itself. A failed check leaves QEMU running, and the finally
                # block ends it.
                if gdb.returncode == 0:
                    qemu.wait(timeout=10)
            finally:
                stop(gdb, qemu)
                gdb_socket.unlink(missing_ok=True)
        result = debugger.read_text()
        failure = failed_check(script, result)
        if failure:
            raise RuntimeError(f'{mode}: gdb check failed at {failure}, inspect {debugger} and {serial}')
        if 'X86 KERNEL MEMORY PASS' not in result or 'AssertionError' in result:
            raise RuntimeError(f'{mode} failed; inspect {debugger} and {serial}')
        checkpoint = 'memory/stack and ACPI' if args.acpi else 'memory/stack'
        print(f'{mode}: kernel {checkpoint} checkpoint PASS ({debugger})', flush=True)


if __name__ == '__main__':
    main()
