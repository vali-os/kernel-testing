#!/usr/bin/env python3
"""Boot the built Pi kernel and Phoenix through the native loader under QEMU.

The default fixture supplies an empty /services directory. --ramdisk-root
instead boots a populated system directory and can check service registration.
The gate checks timer IRQ delivery, all four CPU startups, EL0 entry, syscalls,
DT dynamic reservations, no-map exclusion, and Phoenix opening the initramfs.
"""
import argparse
import contextlib
import os
from pathlib import Path
import re
import signal
import shutil
import struct
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]


def run(*arguments):
    subprocess.run([str(argument) for argument in arguments], check=True,
                   stdout=subprocess.DEVNULL)


def symbol(mapping, name):
    match = re.search(r'^([0-9a-fA-F]+).*?\s' + re.escape(name) + r'$', mapping, re.M)
    if not match:
        raise ValueError(f'missing kernel map symbol: {name}')
    return int(match[1], 16)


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


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build', required=True, type=Path)
    parser.add_argument('--mkvafs', required=True, type=Path)
    parser.add_argument('--qemu', default='qemu-system-aarch64')
    parser.add_argument('--gdb', default='gdb')
    parser.add_argument('--ramdisk-root', type=Path,
                        help='Use a populated system directory instead of the minimal fixture')
    parser.add_argument('--kernel-only', action='store_true',
                        help='Check kernel mappings, SMP, timer and EL0 entry without requiring Phoenix ramdisk bootstrap')
    parser.add_argument('--run-seconds', type=int, default=3)
    parser.add_argument('--output-dir', type=Path,
                        help='Retain boot artifacts and debugger output for diagnosis')
    parser.add_argument('--require-service', action='append', default=[],
                        help='Require a named service path to register during the boot')
    args = parser.parse_args()
    signal.signal(signal.SIGTERM, exit_on_sigterm)
    build = args.build.resolve()
    mapping = (build / 'bin/kernel.map').read_text()
    phoenix = build / 'bin/phoenix.mos'
    data = phoenix.read_bytes()
    optional = struct.unpack_from('<I', data, 60)[0] + 24
    image_base = struct.unpack_from('<Q', data, optional + 24)[0]
    phoenix_mapping = (build / 'bin/phoenix.map').read_text()
    entry = image_base
    entry += struct.unpack_from('<I', data, optional + 16)[0]

    if args.output_dir:
        args.output_dir.mkdir(parents=True, exist_ok=True)
        storage = contextlib.nullcontext(str(args.output_dir.resolve()))
    else:
        storage = tempfile.TemporaryDirectory(prefix='vali-kernel-boot-')
    with storage as temporary:
        directory = Path(temporary)
        dtb = directory / 'board.dtb'
        shutil.copyfile(ROOT / 'boot/rpi/firmware/bcm2711-rpi-4-b.dtb', dtb)
        run('fdtput', '-t', 's', dtb, '/chosen', 'stdout-path', 'serial1:115200n8')
        run('fdtput', '-t', 's', dtb, '/soc/serial@7e201000', 'status', 'okay')
        # Keep the firmware's dynamic CMA request enabled. Also add a region
        # that must never acquire a direct mapping, including speculative access.
        run('fdtput', '-c', dtb, '/reserved-memory/boot-test@1000000')
        run('fdtput', '-t', 'x', dtb, '/reserved-memory/boot-test@1000000',
            'reg', '0', '1000000', '1000')
        run('fdtput', dtb, '/reserved-memory/boot-test@1000000', 'no-map')
        # An unknown reservation above the identity window is not RAM. It must
        # neither reject boot nor create a cached mapping for device storage.
        run('fdtput', '-c', dtb, '/reserved-memory/unknown@10000000000')
        run('fdtput', '-t', 'x', dtb, '/reserved-memory/unknown@10000000000',
            'reg', '100', '0', '1000')
        if args.ramdisk_root:
            ramdisk_root = args.ramdisk_root.resolve()
        else:
            ramdisk_root = directory / 'root'
            (ramdisk_root / 'services').mkdir(parents=True, exist_ok=True)
            # VaFS needs a nonempty data stream when finalizing the image.
            (ramdisk_root / 'README').write_text('ARM64 kernel boot fixture\n')
        ramdisk = directory / 'initrd.mos'
        run(args.mkvafs.resolve(), '--arch', 'arm64', '--out', ramdisk, ramdisk_root)
        bundle = directory / 'boot-payload.bin'
        run('python3', ROOT / 'tools/rpi/bundle.py', '--phoenix', phoenix,
            '--ramdisk', ramdisk, '--output', bundle)
        serial = directory / 'serial.log'
        # The runner starts QEMU itself, and gdb connects to its gdb stub over a
        # Unix socket. gdb's "target remote | qemu ..." would start QEMU in a
        # session of its own, out of the runner's reach. gdb then also waits
        # forever for that QEMU to exit when a check fails, as QEMU does not exit
        # when gdb closes the pipe.
        gdb_socket = directory / 'gdb.socket'
        qemu_command = [
            args.qemu, '-M', 'raspi4b', '-m', '2G', '-smp', '4',
            '-kernel', f'{build}/boot-assets/kernel8.img', '-dtb', str(dtb), '-initrd', str(bundle),
            '-display', 'none', '-serial', f'file:{serial}', '-monitor', 'none',
            '-S', '-gdb', f'unix:{gdb_socket},server=on,wait=off',
        ]
        commands = [
            f'target remote {gdb_socket}', 'set python print-stack full',
            'break RpiLoaderStop',
            'break __JumpToKernel',
            'continue',
            'python assert int(gdb.parse_and_eval("$pc")) == '
            'int(gdb.parse_and_eval("&__JumpToKernel")), "loader rejected the boot artifacts"',
            f'set $base = $x1 - {symbol(mapping, "kentry")}',
            'delete breakpoints',
            f'break *($base+{symbol(mapping, "__TimerInterrupt")})',
            f'break *($base+{symbol(mapping, "DebugPanic")})',
            'continue',
            'python assert int(gdb.parse_and_eval("$pc")) == '
            f'int(gdb.parse_and_eval("$base")) + {symbol(mapping, "__TimerInterrupt")}, '
            '"kernel panicked before delivering a timer IRQ"',
            'delete breakpoints',
            f'break *{entry}',
            f'break *($base+{symbol(mapping, "DebugPanic")})',
            'continue',
            f'python assert int(gdb.parse_and_eval("$pc")) == {entry}, "Phoenix did not start"',
            'python assert int(gdb.parse_and_eval("$cpsr")) & 15 == 0, "Phoenix must enter at EL0"',
            'python',
            'inferior = gdb.selected_inferior()',
            'def read64(address):',
            '    return int.from_bytes(inferior.read_memory(address, 8).tobytes(), "little")',
            f'table = read64(int(gdb.parse_and_eval("$base")) + {symbol(mapping, "g_identityTable")})',
            'for shift in (39, 30, 21, 12):',
            '    descriptor = read64(table + ((0x1000000 >> shift) & 511) * 8)',
            '    if descriptor & 1 == 0:',
            '        break',
            '    assert shift != 12 and descriptor & 3 == 3, "no-map region was mapped"',
            '    table = descriptor & 0x0000fffffffff000',
            'end',
            'python',
            'def identity_descriptor(address):',
            f'    table = read64(int(gdb.parse_and_eval("$base")) + {symbol(mapping, "g_identityTable")})',
            '    for shift in (39, 30, 21, 12):',
            '        value = read64(table + ((address >> shift) & 511) * 8)',
            '        if value & 1 == 0 or shift == 12 or value & 3 == 1:',
            '            return value',
            '        table = value & 0x0000fffffffff000',
            f'kernel_address = int(gdb.parse_and_eval("$base")) + {symbol(mapping, "kentry")}',
            'descriptor = identity_descriptor(kernel_address)',
            'assert descriptor & 1 and (descriptor >> 2) & 7 == 0, "Firmware kernel RAM must be Normal cached"',
            'assert identity_descriptor(0x10000000000) & 1 == 0, "unknown high reservation must stay unmapped"',
            'assert identity_descriptor(0xfe201000) & 1 == 0, "UART must have no Normal identity alias"',
            'end',
            'delete breakpoints',
            f'break *($base+{symbol(mapping, "DebugPanic")})',
            *([] if args.kernel_only else [
            # Observe bootstrap completion directly. Its old __ServiceMain
            # trace no longer exists and a registered service alone does not
            # establish that the ramdisk was opened successfully.
            f'tbreak *{image_base + symbol(phoenix_mapping, "PSBootstrap")}',
            'continue',
            f'python assert int(gdb.parse_and_eval("$pc")) == {image_base + symbol(phoenix_mapping, "PSBootstrap")}',
            'tbreak *$x30',
            'continue',
            f'python assert read64({image_base + symbol(phoenix_mapping, "g_vafs")}) != 0, "Phoenix did not open the ramdisk"',
            ]),
            'python import threading, os, signal; '
            f'threading.Timer({args.run_seconds}, lambda: os.kill(os.getpid(), signal.SIGINT)).start()',
            'continue',
            'python assert int(gdb.parse_and_eval("$pc")) != '
            f'int(gdb.parse_and_eval("$base")) + {symbol(mapping, "DebugPanic")}, '
            '"kernel panicked during userspace execution"',
            'thread apply all info registers pc sp x29 x30',
            'python print("ARM64 KERNEL BOOT PASS")',
            # QEMU may close the connection before it answers "monitor quit".
            # That is the expected end of the run, so the error is not a failed
            # check.
            'python',
            'try:',
            '    gdb.execute("monitor quit")',
            'except gdb.error:',
            '    pass',
            'end',
        ]
        script = directory / 'boot.gdb'
        script.write_text('\n'.join(commands) + '\n')
        debugger = directory / 'debugger.log'
        gdb_socket.unlink(missing_ok=True)
        with debugger.open('w') as output_file:
            qemu = subprocess.Popen(qemu_command, stdin=subprocess.DEVNULL, stdout=output_file,
                                    stderr=subprocess.STDOUT, start_new_session=True)
            gdb = None
            try:
                # QEMU creates the socket while it starts, before any CPU runs.
                deadline = time.monotonic() + 10
                while not gdb_socket.exists():
                    if qemu.poll() is not None:
                        raise RuntimeError(f'QEMU exited with code {qemu.returncode} before it created '
                                           f'{gdb_socket}, inspect {debugger}')
                    if time.monotonic() > deadline:
                        raise RuntimeError(f'QEMU did not create {gdb_socket} within 10 seconds')
                    time.sleep(0.1)
                gdb = subprocess.Popen(
                    [args.gdb, '-q', '-batch', str(build / 'boot-assets/bin/rpi-loader.elf'), '-x', str(script)],
                    stdout=output_file, stderr=subprocess.STDOUT, start_new_session=True,
                    env={**os.environ, 'LC_ALL': 'C'})
                try:
                    gdb.wait(timeout=30 + args.run_seconds)
                except subprocess.TimeoutExpired:
                    raise RuntimeError(f'Boot did not reach the requested checkpoint; inspect {debugger}') from None
                # A passing script ends with "monitor quit", so QEMU exits by
                # itself. A failed check leaves QEMU running, and the finally
                # block ends it.
                if gdb.returncode == 0:
                    qemu.wait(timeout=10)
            finally:
                stop(gdb, qemu)
                gdb_socket.unlink(missing_ok=True)
        output = debugger.read_text()
        log = serial.read_text(errors='replace')
        failure = failed_check(script, output)
        if failure:
            raise RuntimeError(f'gdb check failed at {failure}, inspect {debugger} and {serial}')
        if 'ARM64 KERNEL BOOT PASS' not in output or 'AssertionError' in output:
            raise RuntimeError(output + '\n' + log)
        for core in range(1, 4):
            if f'CpuCoreStart {core} is online' not in log:
                raise RuntimeError(f'core {core} did not start\n{log}')
        if not args.kernel_only and ('path=/service/process)' not in log or
                                     'ProcessBootstrap failed to parse ramdisk' in log):
            raise RuntimeError(f'Phoenix did not initialize its service and ramdisk\n{log}')
        if 'DebugPanic(' in log:
            raise RuntimeError(f'The kernel panicked during boot\n{log}')
        if 'Crashed in module' in log or 'HandleProcessCrashReport(' in log:
            raise RuntimeError(f'A userspace process crashed during boot\n{log}')
        for service in args.require_service:
            if f'path={service})' not in log:
                raise RuntimeError(f'Service {service} did not register\n{log}')
        print(log)
        if args.kernel_only:
            print('ARM64 KERNEL CHECKPOINT PASS: four cores, timer IRQ, EL0, RAM attributes, reserved/no-map exclusion')
        else:
            print('ARM64 KERNEL BOOT PASS: four cores, timer IRQ, EL0, syscalls, initramfs, no-map')


if __name__ == '__main__':
    main()
