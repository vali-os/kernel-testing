#!/usr/bin/env python3
"""Check qemu_pci_registers.py against a model of the monitor, without QEMU.

The model holds configuration registers with read-only bits and answers the
commands `o /w` and `i /w` as the QEMU 11.2 monitor does. Run from anywhere.
"""
from pathlib import Path
import re
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import qemu_pci_registers as registers  # noqa: E402  The module under test.

ENDPOINT = (0, 6, 0)
BRIDGE = (0, 3, 0)


class Guest:
    """A guest with an endpoint at 0:6.0 and a bridge at 0:3.0."""

    def __init__(self):
        self.address = 0x80001234
        self.running = True
        self.log = ''
        self.stuck = None
        self.commands = []
        # The value and the writable bits of each register.
        self.space = {
            (*ENDPOINT, 0x00): [0x00051b36, 0], (*ENDPOINT, 0x10): [0x81012000, 0xfffff000],
            (*ENDPOINT, 0x14): [0x00006001, 0xffffff00], (*ENDPOINT, 0x18): [0x0010000c, 0xfff00000],
            (*ENDPOINT, 0x1c): [0x00000080, 0xffffffff], (*ENDPOINT, 0x20): [0x82000000, 0xfffff000],
            (*ENDPOINT, 0x24): [0x00000004, 0xfffff000],
            (*BRIDGE, 0x00): [0x000c1b36, 0], (*BRIDGE, 0x04): [0x00100403, 0x00000547], (*BRIDGE, 0x20): [0x81108100, 0xfff0fff0],
            (*BRIDGE, 0x24): [0x3ff10001, 0xfff0fff0], (*BRIDGE, 0x28): [0x80, 0xffffffff],
            (*BRIDGE, 0x2c): [0x80, 0xffffffff],
            # The endpoint has two capabilities, MSI at 0x50 and power management at 0x80.
            (*ENDPOINT, 0x04): [0x00100007, 0x00000547], (*ENDPOINT, 0x34): [0x50, 0], (*ENDPOINT, 0x50): [0x8005, 0],
            (*ENDPOINT, 0x80): [0x00030001, 0], (*ENDPOINT, 0x84): [0x00000108, 0x00000103],
            (*BRIDGE, 0x34): [0x40, 0], (*BRIDGE, 0x40): [0x0010, 0]}

    def key(self):
        return self.address >> 16 & 0xff, self.address >> 11 & 31, self.address >> 8 & 7, self.address & 0xfc

    def monitor(self, line):
        assert not self.running, 'a port was used while the guest runs'
        write = re.fullmatch(r'o /w (0x[0-9a-f]+) (0x[0-9a-f]+)', line)
        read = re.fullmatch(r'i /w (0x[0-9a-f]+)', line)
        if write:
            port, value = int(write[1], 16), int(write[2], 16)
            if port == 0xcf8:
                self.address = value
            else:
                assert port == 0xcfc
                self.commands.append((self.key(), value))
                entry = self.space[self.key()]
                if self.key() != self.stuck:
                    entry[0] = value & entry[1] | entry[0] & ~entry[1]
            return ''
        port = int(read[1], 16)
        value = self.address if port == 0xcf8 else self.space.get(self.key(), [0xffffffff])[0]
        return f'portl[{port:#06x}] = {value:#010x}\r\n'

    def qmp(self, command, arguments=None):
        if command == 'human-monitor-command':
            return self.monitor(arguments['command-line'])
        self.running = {'stop': False, 'cont': True}[command]
        return {}

    def value(self, function, register):
        return self.space[(*function, register)][0]


def refused(call, *arguments, **keywords):
    try:
        call(*arguments, **keywords)
    except (RuntimeError, ValueError) as error:
        return str(error)
    raise AssertionError(f'{call.__name__}{arguments} was accepted')


def run(specs, guest=None, log='000000000 [trace-0-0] Kernel.Base 0x100000\n'):
    guest = guest or Guest()
    guest.log = log
    ticks = iter(range(1000))
    records = registers.stop_and_clear(guest.qmp, lambda: guest.log, specs, 5, sleep=lambda _: None,
                                       clock=lambda: next(ticks))
    assert guest.running and guest.address == 0x80001234
    return guest, records


def main():
    assert registers.parse_spec('0:1f.2:bar5') == (0, 31, 2, 'bar5')
    for text in ('0:20.0:bar0', '0:6.8:bar0', '0:6.0:bar6', '0:6.0', '0:6.0:window', '0:6.0:bar0 '):
        refused(registers.parse_spec, text)

    # A 32-bit BAR, an I/O BAR that keeps its flag, and a 64-bit BAR with both
    # of its registers.
    guest, records = run(['0:6.0:bar0', '0:6.0:bar1', '0:6.0:bar2'])
    assert [guest.value(ENDPOINT, register) for register in (0x10, 0x14, 0x18, 0x1c, 0x20)] == \
        [0, 1, 0xc, 0, 0x82000000]
    assert [record['register'] for record in records] == [0x10, 0x14, 0x18, 0x1c]
    assert records[0] == {'spec': '0:6.0:bar0', 'register': 0x10, 'before': 0x81012000, 'after': 0}

    # A closed window has its base above its limit.
    guest, _ = run(['0:3.0:memory-window'])
    assert guest.value(BRIDGE, 0x20) == 0xfff0 and guest.value(BRIDGE, 0x24) == 0x3ff10001
    guest, _ = run(['0:3.0:prefetch-window'])
    assert guest.value(BRIDGE, 0x24) == 0x1fff1 and guest.value(BRIDGE, 0x28) == guest.value(BRIDGE, 0x2c) == 0
    assert guest.value(BRIDGE, 0x20) == 0x81108100
    # The other bits of the command and the status stay.
    guest, records = run(['0:3.0:forwarding'])
    assert guest.value(BRIDGE, 0x04) == 0x00100400 and guest.commands == [((*BRIDGE, 0x04), 0x400)]
    # A bridge as after a reset. The type of the prefetchable window is read-only.
    guest, _ = run(['0:3.0:unset'])
    assert [guest.value(BRIDGE, register) for register in (0x04, 0x20, 0x24, 0x28, 0x2c)] == [0x00100400, 0, 0x00010001, 0, 0]
    assert guest.commands[0] == ((*BRIDGE, 0x04), 0x400)
    guest = Guest()
    guest.stuck = (*BRIDGE, 0x04)
    assert 'was written' in refused(run, ['0:3.0:forwarding'], guest)

    # A function that is switched off. Only its power state changes.
    guest, records = run(['0:6.0:d3'])
    assert guest.value(ENDPOINT, 0x84) == 0x10b and guest.commands == [((*ENDPOINT, 0x84), 0x10b)]
    assert records == [{'spec': '0:6.0:d3', 'register': 0x84, 'before': 0x108, 'after': 0x10b}]
    assert 'no power management capability' in refused(run, ['0:3.0:d3'])
    guest = Guest()
    guest.space[(*ENDPOINT, 0x04)][0] = 7
    assert 'no capability list' in refused(run, ['0:6.0:d3'], guest)
    guest = Guest()
    guest.stuck = (*ENDPOINT, 0x84)
    assert 'was written' in refused(run, ['0:6.0:d3'], guest)

    # What deviced must log about it: one line, on the screen, with the way that did it.
    line = '000000001 [debug-1-75] PCI 0:6:0.0 is switched on from D3: {}, BARs written: 1 4\n'
    method = line.format('_PS0 ran, the power register was not needed')
    register = line.format('no _PS0, the power register was written')
    check = registers.check_log
    assert not check(method, ['6:0.0:d3'], power_method=True) and not check(register, ['6:0.0:d3'])
    for text, by_method in ((method, False), (register, True), (method * 2, True), ('', True),
                            (method.replace('debug', 'trace'), True), (method.replace('1 4', 'none'), True),
                            (method.replace('0:6:0.0', '0:6:0.1'), True), (method.replace('D3', 'D2'), True)):
        assert check(text, ['6:0.0:d3'], power_method=by_method), text

    # What must stop the run.
    assert 'no function answers' in refused(run, ['0:7.0:bar0'])
    assert 'last register' in refused(run, ['0:6.0:bar5'])
    guest = Guest()
    guest.stuck = (*ENDPOINT, 0x10)
    assert 'was written' in refused(run, ['0:6.0:bar0'], guest)
    assert guest.address == 0x80001234
    assert 'did not log' in refused(run, ['0:6.0:bar0'], log='BdsDxe: loading\n')
    guest = Guest()
    late = 'Kernel.Base\n000001660 [debug-1-120] acpi: PCI root \\_SB_.PCI0 segment 0\n'
    assert 'before the guest was stopped' in refused(run, ['0:6.0:bar0'], guest, late)
    assert not guest.commands

    line = '000001558 [debug-3-75] PCI 0:0:6.0 BAR0 is missing: memory size 0x1000 at 0x0, not assigned\n'
    placed = '000001559 [debug-3-75] PCI 0:0:6.0 BAR0 is placed at 0x81012000: memory size 0x1000, was at 0x0\n'
    refused_line = ('000001559 [error-3-75] PCI 0:0:6.0 memory decoding stays off: BAR0 has no address, size 0x1000, '
                    'no room\n')
    stays = '000001559 [warn-3-75] PCI 0:0:6.0 BAR0 is missing: memory size 0x1000 at 0x0, no room, bridge, stays\n'
    for outcome in (placed, refused_line, stays):
        assert registers.check_log(line + outcome, ['0:6.0:bar0']) == []
        assert len(registers.check_log(line + outcome, ['0:6.0:bar1', '0:5.0:bar0', '0:6.0:memory-window'])) == 3
    # Another BAR, another function and the other kind of decoding are no outcome.
    for outcome in ('', placed.replace('BAR0', 'BAR1'), stays.replace('BAR0', 'BAR1'), placed.replace('0:0:6.0', '0:0:6.1'),
                    refused_line.replace('memory decoding', 'I/O decoding'), refused_line.replace('0:0:6.0', '0:0:16.0')):
        assert registers.check_log(line + outcome, ['0:6.0:bar0']) == ['BAR0 of 0:0:6.0 has no outcome after 0:6.0:bar0']
    port = line.replace('memory size', 'I/O size')
    assert registers.check_log(port + refused_line.replace('memory decoding', 'I/O decoding'), ['0:6.0:bar0']) == []
    assert len(registers.check_log(port + refused_line, ['0:6.0:bar0'])) == 1
    # A BAR that is missing for another reason was not cleared.
    outside = '000001558 [debug-3-75] PCI 0:0:6.0 BAR0 is missing: memory size 0x1000 at 0x1000, outside the host windows\n'
    assert len(registers.check_log(outside + placed + 'PCI 0:0:5.0 BAR0 is missing: memory size 0x1000 at 0x0, not assigned',
                                   ['0:6.0:bar0'])) == 1
    # A closed window is named by the BARs behind it, with the slot in decimal. Each
    # of them needs an outcome.
    for reason in ('at 0x80200000, bridge 0:0:28.4 does not pass it on', 'at 0x0, not assigned, bridge 0:0:28.4 is closed'):
        line = (f'000001558 [debug-3-75] PCI 0:1:0.0 BAR0 is missing: memory size 0x1000 {reason}\n'
                f'000001558 [debug-3-75] PCI 0:1:0.0 BAR2 is missing: memory64 prefetchable size 0x100000 {reason}\n')
        first = placed.replace('0:0:6.0', '0:1:0.0')
        both = first + first.replace('BAR0', 'BAR2')
        assert registers.check_log(line + both, ['0:1c.4:memory-window', '0:1c.4:prefetch-window']) == []
        assert registers.check_log(line + first, ['0:1c.4:memory-window']) == [
            'BAR2 of 0:1:0.0 has no outcome after 0:1c.4:memory-window']
        assert registers.check_log(line + refused_line.replace('0:0:6.0', '0:1:0.0'), ['0:1c.4:memory-window']) == []
        assert len(registers.check_log(line + both, ['0:1c.0:memory-window'])) == 1
    # The expected outcome.
    outcomes = {'placed': placed, 'refused': refused_line, 'stays': stays}
    line = '000001558 [debug-3-75] PCI 0:0:6.0 BAR0 is missing: memory size 0x1000 at 0x0, not assigned\n'
    for expected in ('placed', 'refused'):
        for name, outcome in outcomes.items():
            problems = registers.check_log(line + outcome, ['0:6.0:bar0'], expected)
            assert problems == ([] if name == expected else [f'BAR0 of 0:0:6.0 is not {expected} after 0:6.0:bar0: {name}'])
        assert registers.check_log(line, ['0:6.0:bar0'], expected) == ['BAR0 of 0:0:6.0 has no outcome after 0:6.0:bar0']

    # Two bridges on one path. The BAR names the inner one, and the outer one has the line
    # of its window. Each kind of window has its own.
    line = ('000001558 [debug-3-75] PCI 0:3:0.0 BAR0 is missing: memory size 0x1000 at 0x81000000, bridge 0:2:0.0 does not '
            'pass it on\n' + placed.replace('0:0:6.0', '0:3:0.0'))
    opened = '000001559 [debug-3-75] PCI 0:0:2.0 {} window is opened: 0x81000000-0x810fffff, size 0x100000\n'
    for kind, name in (('memory', 'memory-window'), ('memory prefetchable', 'prefetch-window'),
                       ('memory64 prefetchable', 'prefetch-window')):
        text = line + opened.format(kind)
        assert registers.check_log(text, ['2:0.0:memory-window', f'0:2.0:{name}'], 'placed') == []
        other = 'prefetch-window' if name == 'memory-window' else 'memory-window'
        assert registers.check_log(text, [f'0:2.0:{other}']) == [f'deviced did not report 0:2.0:{other}']
        assert len(registers.check_log(text, [f'0:3.0:{name}'])) == 1

    # A bridge without forwarding.
    on = ('000001559 [debug-3-75] PCI 0:0:2.0 forwarding is on: command 0x0 is 0x7, bus mastering turned off in 1 function '
          'behind it\n')
    assert registers.check_log(on, ['0:2.0:forwarding']) == []
    assert registers.check_log(on, ['0:3.0:forwarding']) == ['deviced did not report 0:3.0:forwarding']
    assert len(registers.check_log(line + opened.format('memory'), ['0:2.0:forwarding'])) == 1

    # A bridge as after a reset needs both: a BAR that was reported, or an opened window
    # further up, is not enough.
    unset = line.replace('bridge 0:2:0.0', 'bridge 0:0:2.0')
    assert registers.check_log(unset + on, ['0:2.0:unset'], 'placed') == []
    assert registers.check_log(unset, ['0:2.0:unset']) == ['deviced did not turn the forwarding on after 0:2.0:unset']
    assert registers.check_log(unset.replace(placed.replace('0:0:6.0', '0:3:0.0'), '') + on, ['0:2.0:unset']) == [
        'BAR0 of 0:3:0.0 has no outcome after 0:2.0:unset']
    print('QEMU PCI registers: specs, BARs, bridge windows, forwarding, the stop point, outcomes and refusals passed')


if __name__ == '__main__':
    main()
