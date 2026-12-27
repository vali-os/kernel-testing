"""Check the log parsing and the link command of driver_end_boot.py without QEMU.

driver_end_boot.py decides from the serial log whether a run passed. This script
gives its check a log built by hand: the log of a good run must pass, and a log
with one line missing or wrong must fail the checks that are about it. It also
checks the command that links the driver again. Run from anywhere.
"""
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import driver_end_boot as runner  # noqa: E402  The functions under test.

FAILURES = []

LINK = '000001140 [debug-2-104] netadapter device=5 port=0 link is up'
RUNNING = ('000001322 [debug-2-104] netadapter device=5 port=0 is running: instance=1 mac=52:54:00:12:34:56 '
           'mtu=1500')
BOUND = ('000001703 [debug-1-114] NET-DHCP: device 5 port 0 got the address 10.0.2.15/24, router 10.0.2.2, '
         'lease 3600 seconds, dns 10.0.2.3')
WATCHING = '000003800 [trace-3-80] netdriverend: watching, interface 1 of device 5 is bound'
ENDING = '000006860 [trace-0-197] netdriverend: interface 1 of device 5 is bound, ending the driver'
EXIT = ('000007018 [error-2-75] __DriverExitJob: driver 6 (/initfs/modules/virtio-net.dll) process 196 ended with '
        'exit code 77, 1 devices')
# The kernel cancels the DMA handles of the ended driver while deviced asks it to
# finish the stop, and answers OS_EBUSY (10). That is expected and must not be
# logged as an error.
STOP_BUSY = ('000007032 [error-2-75] ScDmaAttachmentCompleteStop: DMAManagerCompleteStop manager 106, group 4, '
             'epoch 1 failed: 10')
LATE_SEND = ('000007898 [warn-0-122] NET-ADAPTER: device 5 port 0: sending request 14 failed: -1, '
             'failed requests are sent again')
SENDS_WORK = '000009000 [debug-0-122] NET-ADAPTER: device 5 port 0: sending works again after 3 failed sends'
UNBOUND = ('000008037 [trace-2-75] DmDeviceDriverLost: device 5 (bus) is unbound: requests returned, '
           'DMA lease released, bus state released')
REMOVED = '000008038 [debug-3-57] netadapter device=5 port=0 was removed: instance=1'
LOST = '000008040 [debug-1-130] NET-DHCP: device 5 port 0 lost the address 10.0.2.15/24: the interface was removed'
GONE = '000008088 [trace-3-80] netdriverend: interface 1 of device 5 is gone after 4098 ms'
PASS = '000023232 [trace-3-80] netdriverend: PASS netd answered 60 queries in 15143 ms and has no interface'
GOOD = [LINK, RUNNING, BOUND, WATCHING, ENDING, EXIT, LATE_SEND, UNBOUND, REMOVED, LOST, GONE, PASS]

# Lines that must fail a run, with the checks that see them. They are added
# between the end of the driver and the last line.
BAD_LINES = {
    '000009000 [debug-3-57] netadapter device=5 port=0 is running again: instance=2 mac=52:54:00:12:34:56 mtu=1500':
        ['no_reattach'],
    '000009000 [warn-3-57] netadapter device=5 port=0 session ended: state=9 error=1, reattach in 1000 ms':
        ['no_reattach', 'no_session_fault'],
    '000009000 [error-3-57] NET-ADAPTER: device 5 port 0 is quarantined in state 4 with error 6, request 3 was not '
    'settled': ['no_other_error', 'no_quarantine', 'no_session_fault'],
    '000009000 [warn-3-57] netadapter device=5 port=0 state=8 error=6': ['no_quarantine'],
    '000009000 [error-3-57] NET-ADAPTER: device 5 port 0: the driver did not answer request 3 in 5 attempts':
        ['no_other_error', 'no_session_fault'],
    '000009000 [error-1-130] NET-BRIDGE: adapter bridge fault: a slot was given back twice':
        ['no_bridge_fault', 'no_other_error'],
    '000009000 [warn-2-75] DmDeviceDriverLost: telling the clients that device 5 is gone failed: -1':
        ['event_not_failed'],
    '000009000 [error-1-90] MFS: a line that no good run has': ['no_other_error'],
    '000009000 [error-1-984] DebugPanic(Scope 0)': ['no_fatal_line', 'no_other_error'],
    '000009000 [error-1-12] netd.dll: Crashed in module netd.dll, at offset 0x10 (0x10) with reason 8':
        ['no_fatal_line', 'no_other_error'],
    '000009000 [error-3-80] netdriverend: FAIL netd has an interface again': ['no_other_error', 'no_test_failure'],
    STOP_BUSY: ['no_other_error'],
    STOP_BUSY.replace('failed: 10', 'failed: 1'): ['no_other_error'],
    LATE_SEND.replace('device 5', 'device 6'): ['no_session_fault'],
    # The line of an older netd.
    LATE_SEND.replace('failed requests are', 'it is'): ['no_session_fault'],
    # Sends to a driver that has ended cannot work again.
    SENDS_WORK: ['no_session_fault'],
    # netd logs the first failed send of a port only.
    LATE_SEND: ['late_send_logged_once'],
    REMOVED: ['port_removed_once'],
    EXIT: ['deviced_saw_the_end'],
}


# The good log of --nic usb-net. The watcher's last line comes before the replug.
USB_GOOD = [
    LINK, RUNNING, BOUND, WATCHING, ENDING, EXIT.replace('virtio-net.dll', 'usb-cdc.dll'),
    LATE_SEND,
    UNBOUND.replace('(bus)', '(usb)').replace('bus state released', 'bus state none'),
    '000008038 [trace-2-75] DmDeviceDriverLost: device 5: process 4294967337 is told that the driver has ended',
    '000008039 [debug-1-46] [usb] [0:4] the driver of device 5 has ended, the device is taken off the bus',
    '000008040 [warn-0-90] USB pipe 1: a results event could not be sent, 32 results are kept',
    '000008041 [debug-2-75] DmDeviceUnregister: device 5 is removed: driver 0 answered 0, bus stopped, 20 devices left',
    REMOVED, LOST,
    '000008043 [debug-1-46] [usb] [0:4] device 5 at address 1 removed, detach status 0, deviced status 0',
    '000008044 [debug-1-46] [usb] [0:4] the port is disabled until a device is plugged in again',
    GONE, PASS,
    '000026000 [debug-1-46] [usb] [0:4] full-speed device 0525:a4a2 class 02 at address 1, registered as device 31',
    '000026001 [warn-2-75] DmDriverFind: driver 6 for device 31 has ended and is not started again',
]
USB_TOLD, USB_TAKEN, USB_PIPE, USB_DEVICED = USB_GOOD[8:12]
USB_REMOVED, USB_DISABLED, USB_NEW, USB_REFUSED = USB_GOOD[14], USB_GOOD[15], USB_GOOD[18], USB_GOOD[19]


def expect(condition, message):
    if not condition:
        FAILURES.append(message)


def failed_checks(lines, nic='virtio', before=True, after=False):
    """The names of the checks that a log with these lines fails, sorted."""
    checks, _ = runner.check('\n'.join(lines) + '\n', nic, before, after)
    return sorted(name for name, passed in checks.items() if not passed)


def without(line):
    return [entry for entry in GOOD if entry != line]


def replaced(line, old, new):
    changed = line.replace(old, new)
    assert changed != line, f'{old} is not in {line}'
    return [changed if entry == line else entry for entry in GOOD]


def expect_failed(lines, names, message, **options):
    failed = failed_checks(lines, **options)
    expect(failed == sorted(names), f'{message}: failed {failed} instead of {sorted(names)}')


def test_good_log():
    expect_failed(GOOD, [], 'a good log passes')
    expect_failed(without(LATE_SEND), [], 'a log without a late send passes')
    expect_failed([line.replace('virtio-net.dll', 'e1000e.dll') for line in GOOD], [], 'the log of e1000e passes',
                  nic='e1000e')
    _, evidence = runner.check('\n'.join(GOOD) + '\n', 'virtio', True, False)
    expect(len(evidence['sends_to_the_ended_driver']) == 1, 'the late send is counted')
    expect(evidence['driver_starts_after_the_end'] == 0, 'no second start of the driver')
    start = '000009000 [trace-1-12] PmCreateProcess(path=/initfs/modules/virtio-net.dll, args=--id 6)'
    _, evidence = runner.check('\n'.join(GOOD[:-1] + [start, PASS]) + '\n', 'virtio', True, False)
    expect(evidence['driver_starts_after_the_end'] == 1, 'a second start of the driver is counted')


def test_missing_lines():
    """Each line that the runner needs is missing once."""
    expect_failed(without(LINK), ['link_came_up'], 'no link')
    expect_failed(without(BOUND), ['address_bound'], 'no lease')
    expect_failed(without(EXIT), ['deviced_saw_the_end'], 'deviced did not see the end')
    expect_failed(without(UNBOUND), ['device_unbound'], 'the device was not unbound')
    expect_failed(without(REMOVED), ['port_removed_once'], 'the port was not removed')
    expect_failed(without(LOST), ['address_dropped'], 'the address was not dropped')
    expect_failed(without(WATCHING), ['watcher_saw_the_lease'], 'the watcher saw no lease')
    expect_failed(without(GONE), ['watcher_saw_it_gone'], 'the watcher did not see it gone')
    expect_failed(without(PASS), ['watcher_passed'], 'no last line')
    failed = failed_checks(without(RUNNING))
    expect('adapter_ran_once' in failed and 'port_removed_once' in failed, f'the adapter never ran: {failed}')
    failed = failed_checks(without(ENDING))
    expect('driver_ended_itself' in failed, f'the driver did not end itself: {failed}')


def test_wrong_lines():
    expect_failed(replaced(EXIT, 'code 77', 'code 1'), ['deviced_saw_the_end'], 'another exit code')
    expect_failed(replaced(EXIT, 'code 77', 'code 77 after a crash'), ['deviced_saw_the_end'], 'a crash')
    expect_failed(replaced(EXIT, '1 devices', '0 devices'), ['deviced_saw_the_end'], 'no device')
    expect_failed(replaced(EXIT, 'virtio-net', 'virtio-blk'), ['deviced_saw_the_end'], 'another driver')
    expect_failed(replaced(UNBOUND, 'lease released', 'lease kept'), ['device_unbound'], 'the DMA lease was kept')
    expect_failed(replaced(UNBOUND, 'device 5', 'device 6'), ['device_unbound'], 'another device was unbound')
    expect_failed(replaced(REMOVED, 'instance=1', 'instance=2'), ['port_removed_once'], 'another instance')
    expect_failed(replaced(LOST, 'the interface was removed', 'it expired'), ['address_dropped'], 'another reason')
    for line, names in BAD_LINES.items():
        expect_failed(GOOD[:-1] + [line, PASS], names, line)
    # A send that fails while the driver still runs is a fault.
    expect_failed([LATE_SEND] + GOOD, ['no_session_fault'], 'a failed send before the end')
    expect_failed([SENDS_WORK] + GOOD, ['no_session_fault'], 'sends that work again before the end')


def test_link_answers():
    expect_failed(GOOD, ['guest_answered_before'], 'no ARP answer before', before=False)
    expect_failed(GOOD, ['guest_silent_after'], 'an ARP answer after', after=True)


def test_driver_that_stays():
    """The log of --keep-driver: every check about the end fails, and the run ends at the watcher's line."""
    keeps = ENDING.replace('ending the driver', 'the driver keeps running')
    fail = '000066000 [error-3-80] netdriverend: FAIL interface 1 of device 5 is not gone: 6'
    log = [LINK, RUNNING, BOUND, WATCHING, keeps, fail]
    expect(runner.is_finished('\n'.join(log)), 'a FAIL line ends the run')
    failed = failed_checks(log, after=True)
    for name in ('driver_ended_itself', 'deviced_saw_the_end', 'device_unbound', 'port_removed_once',
                 'address_dropped', 'watcher_saw_it_gone', 'watcher_passed', 'no_test_failure', 'guest_silent_after'):
        expect(name in failed, f'a driver that stays fails {name}')


def test_is_finished():
    expect(not runner.is_finished('\n'.join(GOOD[:-1])), 'the run goes on until the last line')
    expect(runner.is_finished('\n'.join(GOOD)), 'the last line ends the run')
    expect(runner.is_finished(ENDING + '\nDebugPanic(Scope 0)'), 'a panic ends the run')


def test_link_command():
    """Only the outputs change, and the objects and the wrap option are added."""
    words = ['clang', '-shared', '-Xlinker', '-implib:../../lib/virtio-net.dll.lib', '-o', '../../bin/virtio-net.dll',
             'main.c.obj', '../../lib/c.dll.lib']
    command = runner.driver_link_command(words, [Path('/work/end.obj')], Path('/work/virtio-net.dll'),
                                         Path('/work/virtio-net.dll.lib'))
    expect(command == ['clang', '-shared', '-Xlinker', '-implib:/work/virtio-net.dll.lib', '-o',
                       '/work/virtio-net.dll', 'main.c.obj', '../../lib/c.dll.lib', '-Xlinker', '-wrap:OnLoad',
                       '/work/end.obj'], f'the link command is {command}')
    for missing in (words[:4] + words[6:], words[:2] + words[4:]):
        try:
            runner.driver_link_command(missing, [], Path('a'), Path('b'))
            expect(False, 'a link command that would write into the build directory is refused')
        except SystemExit:
            pass


def usb_failed(lines):
    return failed_checks(lines, nic='usb-net')


def usb_without(line):
    return [entry for entry in USB_GOOD if entry != line]


def test_usb():
    """The checks that --nic usb-net has on top of the others."""
    expect(usb_failed(USB_GOOD) == [], f'a good usb-net log fails {usb_failed(USB_GOOD)}')
    # Without device_update netd keeps the port.
    for line, names in {REMOVED: ['event_after_the_proof', 'port_removed_once'],
                        USB_TOLD: ['removal_in_order', 'usbd_told_once'],
                        USB_TAKEN: ['event_after_the_proof', 'new_device_in_the_same_port', 'port_disabled',
                                    'removal_in_order', 'taken_off_the_bus_once'],
                        USB_DEVICED: ['deviced_removed_it', 'removal_in_order'],
                        USB_REMOVED: ['removal_in_order', 'usbd_removed_it'],
                        USB_DISABLED: ['port_disabled', 'removal_in_order'],
                        USB_NEW: ['new_device_in_the_same_port', 'new_device_refused', 'new_device_registered'],
                        USB_REFUSED: ['new_device_refused']}.items():
        failed = usb_failed(usb_without(line))
        expect(failed == names, f'without "{line}" the run fails {failed} instead of {names}')
    # The same line with something wrong in it.
    for line, old, new, name in ((USB_DEVICED, 'driver 0 answered', 'driver 688 answered', 'deviced_removed_it'),
                                 (USB_DEVICED, 'bus stopped', 'bus not stopped', 'deviced_removed_it'),
                                 (USB_REMOVED, 'detach status 0', 'detach status 9', 'usbd_removed_it'),
                                 (USB_DISABLED, '[0:4]', '[0:5]', 'port_disabled'),
                                 (USB_NEW, '[0:4]', '[0:5]', 'new_device_in_the_same_port'),
                                 (USB_NEW, 'as device 31', 'as device 5', 'new_device_registered'),
                                 (USB_REFUSED, 'driver 6', 'driver 7', 'new_device_refused')):
        changed = line.replace(old, new)
        expect(changed != line, f'{old} is not in {line}')
        failed = usb_failed([changed if entry == line else entry for entry in USB_GOOD])
        expect(name in failed, f'"{changed}" fails {failed} and not {name}')
    # The event must not come before the device is off the bus.
    early = usb_without(REMOVED)
    early.insert(early.index(USB_TAKEN), REMOVED)
    expect(usb_failed(early) == ['event_after_the_proof'], f'an early event fails {usb_failed(early)}')
    # Lines that a good run does not have. The two lines of NET-OUTPUT are in no list.
    for line, name in (('000009000 [warn-1-130] NET-OUTPUT: the bridge refused a frame for interface slot 0: 29',
                        'no_other_warning'),
                       ('000009000 [warn-1-130] NET-OUTPUT: dropping a frame that waited for a neighbor on '
                        'interface slot 0: 29', 'no_other_warning'),
                       ('000009000 [warn-1-46] [usb] [0:4] device 5 was not let go by its driver (8)',
                        'no_other_warning'),
                       (LATE_SEND.replace('device 5', 'device 6'), 'no_other_warning'),
                       (LATE_SEND, 'late_send_logged_once'), (SENDS_WORK, 'no_session_fault'),
                       (USB_REMOVED, 'usbd_removed_it'), (USB_TAKEN, 'taken_off_the_bus_once'),
                       (RUNNING.replace('device=5', 'device=31'), 'no_reattach')):
        failed = usb_failed(USB_GOOD + [line])
        expect(name in failed, f'"{line}" fails {failed} and not {name}')
    expect('no_other_warning' in usb_failed(USB_GOOD + [USB_PIPE] * 2), 'three warnings of two pipes')
    expect(usb_failed(USB_GOOD + ['000009000 [warn-1-130] NET-RUNTIME: worker latency: 9 ms']) == [],
           'the allowed line of usb_replug.py')
    # The driver that stays, and the other cards have none of these checks.
    keeps = ENDING.replace('ending the driver', 'the driver keeps running')
    failed = usb_failed([LINK, RUNNING, BOUND, WATCHING, keeps])
    for name in ('driver_ended_itself', 'port_removed_once', 'usbd_told_once', 'new_device_refused'):
        expect(name in failed, f'a usb-net driver that stays fails {name}')
    checks, evidence = runner.check('\n'.join(GOOD) + '\n', 'virtio', True, False)
    expect('usbd_told_once' not in checks and 'usb_removal' not in evidence, 'virtio has no check of usb-net')


def main():
    test_good_log()
    test_usb()
    test_missing_lines()
    test_wrong_lines()
    test_link_answers()
    test_driver_that_stays()
    test_is_finished()
    test_link_command()
    for failure in FAILURES:
        print(f'driver_end_boot_test: {failure}', file=sys.stderr)
    if FAILURES:
        return 1
    print('driver_end_boot_test: ok')
    return 0


if __name__ == '__main__':
    sys.exit(main())
