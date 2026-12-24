"""Check the log parsing of the USB disk pull tests without QEMU.

This script gives check_usb_disk_removal of virtio_boot.py and unexpected_lines of
usb_disk_boot.py logs built by hand: the log of a good pull must pass, and a log with one
thing wrong must fail. Run from anywhere.
"""
from pathlib import Path
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
import usb_disk_boot as runner  # noqa: E402  The functions under test.
import virtio_boot  # noqa: E402

FAILURES = []

DISK = ('0:1', '3', '22')
TOLD = '000000010 [trace-3-30] sys_storage_unregister_invocation(driver=297, device=22, reason=1)'
GONE = '000000011 [debug-3-297] MSD device 22: the device is gone, the driver let it go'
DROPPED = ('000000012 [debug-0-75] DmDeviceUnregister: device 22 is removed: driver 297 answered 0, bus stopped, '
           '20 devices left')
REMOVED = '000000013 [debug-2-46] [usb] [0:1] device 22 at address 3 removed, detach status 0, deviced status 0'
UNMOUNTED = '000000014 [trace-3-30] VFSFileSystemUnmount(fs=4)'
FREED = '000000015 [trace-2-306] FsDestroy the storage is gone, it is not flushed'
GOOD = [TOLD, GONE, DROPPED, REMOVED, UNMOUNTED, FREED]

EXPLAINED = (
    '1 [error-2-306] Failed to write sector 1992',
    '1 [error-2-306] Failed to read sector',
    '1 [error-2-306] MfsUpdateEntry Failed to read bucket 0',
    '1 [warn-3-30] VFSNodeClose failed to close filesystem state: 3',
    '1 [warn-0-90] netd: worker latency 80 ms',
    '1 [trace-0-90] MSD device 22: a trace line',
)
UNEXPLAINED = (
    '1 [error-0-297] MSD device 22: WRITE (10) data stage: no response (transfer code 5)',
    '1 [warn-3-30] VFSNodeClose failed to close filesystem state: 25',
    '1 [error-0-75] DmDeviceUnregister: device 22: driver 297 did not let go of it: 12',
    '1 [warn-2-46] [usb] [0:1] device 22 was not let go by its driver (12), address 3 stays reserved',
    '1 [warn-3-30] __StorageUnmount failed to unmount filesystem 4: 1',
)


def expect(condition, message):
    if not condition:
        FAILURES.append(message)


def problems_of(lines):
    """The problems of a removal with these lines. The check waits for lines that are not
    there, so the clock is moved on by its sleeps."""
    now = [0.0]

    class Clock:
        @staticmethod
        def monotonic():
            return now[0]

        @staticmethod
        def sleep(seconds):
            now[0] += seconds

    original = virtio_boot.time
    virtio_boot.time = Clock
    try:
        with tempfile.TemporaryDirectory(prefix='vali-usb-disk-') as directory:
            serial = Path(directory) / 'serial.log'
            serial.write_text('\n'.join(lines) + '\n')
            return virtio_boot.check_usb_disk_removal(serial, 0, DISK, {})
    finally:
        virtio_boot.time = original


def test_removal():
    expect(problems_of(GOOD) == [], 'a good removal passes')
    for line in GOOD:
        expect(problems_of([entry for entry in GOOD if entry != line]), f'a missing line fails: {line}')
    expect(problems_of([TOLD, DROPPED, GONE, REMOVED, UNMOUNTED, FREED]), 'a wrong order fails')
    expect(problems_of([line.replace('answered 0', 'answered 8') for line in GOOD]), 'an error of the driver fails')
    expect(problems_of([line.replace('detach status 0', 'detach status 9') for line in GOOD]), 'no proof fails')
    expect(problems_of([line.replace('deviced status 0', 'deviced status 8') for line in GOOD]),
           'an error of deviced fails')
    expect(problems_of([line.replace('reason=1', 'reason=2') for line in GOOD]), 'the wrong reason fails')
    expect(problems_of([line.replace('device=22', 'device=21') for line in GOOD]), 'another disk fails')


def test_lines():
    for line in EXPLAINED:
        expect(runner.unexpected_lines(line) == [], f'this line is allowed: {line}')
    for line in UNEXPLAINED:
        expect(runner.unexpected_lines(line) == [line], f'this line is not allowed: {line}')


def main():
    test_removal()
    test_lines()
    for failure in FAILURES:
        print('FAIL ' + failure)
    if FAILURES:
        raise SystemExit(1)
    print('usb_disk_boot_test: PASS')


if __name__ == '__main__':
    main()
