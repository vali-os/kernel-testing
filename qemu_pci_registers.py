"""Clear PCI registers of a QEMU x86 guest between firmware and deviced.

OVMF gives every BAR an address and opens every bridge window. The boot runner
uses this module to take them away again: it stops the guest at its first kernel
line, when the firmware is done and no driver runs yet, and writes the registers
with the monitor commands `o` and `i` through the configuration ports 0xCF8 and
0xCFC. Then the guest goes on.

A spec names what is cleared, as BUS:SLOT.FUNCTION:NAME in hex. NAME is one of:
  bar0 to bar5     the BAR gets the address 0. For a 64-bit BAR this includes
                   the register after it.
  memory-window    the bridge window is closed: its base lies above its limit.
  prefetch-window  the same for the prefetchable window.
  forwarding       a bridge passes no memory, I/O and DMA on: the three low bits of
                   its command register are 0.
  unset            a bridge as after a reset: no forwarding, and 0 in the registers of
                   both memory windows, which reads as windows at 0.
  d3               a function is switched off: the power state in its power management
                   register is D3. QEMU then answers no access to its BARs, and
                   keeps the values of its registers.

This file starts no guest. qemu_pci_registers_test.py checks it without QEMU.
"""
import re
import time

SPEC = re.compile(r'([0-9a-fA-F]{1,2}):([0-9a-fA-F]{1,2})\.([0-7]):(bar[0-5]|memory-window|prefetch-window|forwarding|unset|d3)')

# The first line of the kernel. The loader has ended the boot services by then.
STOP_LINE = 'Kernel.Base'
# deviced logs this line right before it scans the first PCI root. The registers
# must be written before it.
SCAN_LINE = 'acpi: PCI root '

ADDRESS_PORT = 0xcf8
DATA_PORT = 0xcfc

# The command register, with the status register in the upper half.
COMMAND = 0x04
# The bit in the upper half that says that there is a capability list, the register
# with the start of the list, and the ID of the power management capability. Its
# control register is 4 bytes in.
CAPABILITY_LIST = 0x00100000
CAPABILITY_POINTER = 0x34
CAPABILITY_POWER = 0x01
POWER_CONTROL = 4
POWER_STATE_D3 = 0x3
# I/O, memory and bus mastering.
COMMAND_FORWARDING = 0x7

# Offsets in the header of a PCI bridge.
MEMORY_WINDOW = 0x20
PREFETCH_WINDOW = 0x24
PREFETCH_BASE_UPPER = 0x28
PREFETCH_LIMIT_UPPER = 0x2c


def parse_spec(text):
    """Returns (bus, slot, function, name), or raises ValueError."""
    match = SPEC.fullmatch(text)
    if match is None or int(match[2], 16) > 31:
        raise ValueError(f'{text!r} is not BUS:SLOT.FUNCTION:NAME with a NAME of bar0 to bar5, memory-window, '
                         'prefetch-window, forwarding, unset or d3')
    return int(match[1], 16), int(match[2], 16), int(match[3]), match[4]


class ConfigPorts:
    """Reads and writes 32-bit configuration registers. monitor runs one human
    monitor command and returns its text."""

    def __init__(self, monitor):
        self.monitor = monitor

    def _select(self, function, register):
        bus, slot, number = function
        address = 0x80000000 | bus << 16 | slot << 11 | number << 8 | register
        self.monitor(f'o /w {ADDRESS_PORT:#x} {address:#x}')

    def _input(self, port):
        text = self.monitor(f'i /w {port:#x}')
        match = re.search(r'= (0x[0-9a-fA-F]+)', text)
        if match is None:
            raise RuntimeError(f'the monitor gave no value for port {port:#x}: {text!r}')
        return int(match[1], 16)

    def address(self):
        return self._input(ADDRESS_PORT)

    def set_address(self, value):
        self.monitor(f'o /w {ADDRESS_PORT:#x} {value:#x}')

    def read(self, function, register):
        self._select(function, register)
        return self._input(DATA_PORT)

    def write(self, function, register, value):
        self._select(function, register)
        self.monitor(f'o /w {DATA_PORT:#x} {value:#x}')


def _find_power_control(ports, function):
    """Returns the offset of the power management control register."""
    if not ports.read(function, COMMAND) & CAPABILITY_LIST:
        raise RuntimeError('the function has no capability list')
    offset = ports.read(function, CAPABILITY_POINTER) & 0xfc
    for _ in range(48):
        if offset < 0x40:
            break
        entry = ports.read(function, offset)
        if entry & 0xff == CAPABILITY_POWER:
            return offset + POWER_CONTROL
        offset = entry >> 8 & 0xfc
    raise RuntimeError('the function has no power management capability')


def _writes(ports, function, name):
    """Lists (register, value, bits that must read back) for one spec."""
    everything = 0xffffffff
    if name == 'memory-window':
        return [(MEMORY_WINDOW, 0x0000fff0, everything)]
    if name == 'prefetch-window':
        # The low four bits of each half say whether the window is 64 bits wide.
        # They are read-only.
        return [(PREFETCH_WINDOW, 0x0000fff0, 0xfff0fff0), (PREFETCH_BASE_UPPER, 0, everything),
                (PREFETCH_LIMIT_UPPER, 0, everything)]

    if name == 'forwarding':
        # Writing 0 to the status bits changes nothing.
        command = ports.read(function, COMMAND) & 0xffff
        return [(COMMAND, command & ~COMMAND_FORWARDING, COMMAND_FORWARDING)]

    if name == 'unset':
        # The forwarding goes off first, so the windows at 0 never pass anything on.
        return _writes(ports, function, 'forwarding') + [
            (MEMORY_WINDOW, 0, everything), (PREFETCH_WINDOW, 0, 0xfff0fff0), (PREFETCH_BASE_UPPER, 0, everything),
            (PREFETCH_LIMIT_UPPER, 0, everything)]

    if name == 'd3':
        register = _find_power_control(ports, function)
        return [(register, ports.read(function, register) & ~POWER_STATE_D3 | POWER_STATE_D3, POWER_STATE_D3)]

    index = int(name[3:])
    register = 0x10 + 4 * index
    low = ports.read(function, register)
    # The flags in the low bits are read-only.
    if low & 1:
        return [(register, 0, 0xfffffffc)]
    if low & 6 == 4:
        if index == 5:
            raise RuntimeError(f'{name} is a 64-bit BAR in the last register')
        return [(register, 0, 0xfffffff0), (register + 4, 0, everything)]
    return [(register, 0, 0xfffffff0)]


def clear(monitor, specs):
    """Clears every spec in a stopped guest. Returns one record per register
    with its value before and after, and raises RuntimeError when a function
    does not answer or a register keeps its value."""
    ports = ConfigPorts(monitor)
    records = []

    # The guest may have been stopped between its write to the address port and
    # its access to the data port.
    saved = ports.address()
    try:
        for text in specs:
            bus, slot, number, name = parse_spec(text)
            function = (bus, slot, number)
            if ports.read(function, 0) in (0, 0xffffffff):
                raise RuntimeError(f'{text}: no function answers there')
            for register, value, mask in _writes(ports, function, name):
                before = ports.read(function, register)
                ports.write(function, register, value)
                after = ports.read(function, register)
                records.append({'spec': text, 'register': register, 'before': before, 'after': after})
                if after & mask != value & mask:
                    raise RuntimeError(f'{text}: register {register:#x} reads {after:#x} after {value:#x} was written')
    finally:
        ports.set_address(saved)
    return records


def stop_and_clear(qmp, read_log, specs, timeout, sleep=time.sleep, clock=time.monotonic):
    """Waits for the first kernel line, stops the guest, clears the specs and
    lets the guest go on. qmp runs one QMP command, read_log returns the serial
    log so far. Returns the records of clear. Raises RuntimeError when the line
    does not come, or when deviced has already looked at the PCI roots."""
    end = clock() + timeout
    # deviced scans about 1.5 seconds after this line, so the wait is short.
    while STOP_LINE not in read_log():
        if clock() > end:
            raise RuntimeError(f'the guest did not log {STOP_LINE!r} within {timeout} seconds')
        sleep(0.01)
    qmp('stop')
    if SCAN_LINE in read_log():
        raise RuntimeError('deviced had read the PCI roots before the guest was stopped')
    records = clear(lambda line: qmp('human-monitor-command', {'command-line': line}), specs)
    qmp('cont')
    return records


def _find_outcome(text, function, index, port):
    """Tells what deviced did with a missing BAR: "placed" when it got a new address,
    "refused" when the decoding of its function was turned off because no address was
    free, "stays" when something else needs that decoding, or None."""
    placed = rf'PCI {re.escape(function)} BAR{index} is placed at 0x'
    refused = rf'PCI {re.escape(function)} {"I/O" if port else "memory"} decoding stays off: '
    stays = rf'PCI {re.escape(function)} BAR{index} is missing: [^\n]*, stays(\n|$)'
    for outcome, line in (('placed', placed), ('refused', refused), ('stays', stays)):
        if re.search(line, text):
            return outcome
    return None


def _bridge_was_changed(text, function, name):
    """Tells whether deviced undid what was cleared in a bridge."""
    line = {'memory-window': 'memory window is opened: ',
            'prefetch-window': '(memory|memory64) prefetchable window is opened: ',
            'forwarding': 'forwarding is on: ', 'unset': 'forwarding is on: '}[name]
    return re.search(rf'PCI {re.escape(function)} {line}', text) is not None


def _check_power(text, function, method):
    """Checks what deviced logged about a function that was switched off. method says that
    its ACPI node has a _PS0 that switches it on. The line must be there once and at the level
    that the screen shows. Without _PS0 the power register does the work."""
    how = '_PS0 ran, the power register was not needed' if method else 'no _PS0, the power register was written'
    lines = re.findall(rf'\[(\w+)-[^\]]*\] PCI {re.escape(function)} (is switched on from D[^\r\n]*)', text)
    wanted = rf'is switched on from D3: {re.escape(how)}, BARs written: [0-5][0-5 ]*'
    if len(lines) != 1 or lines[0][0] != 'debug' or not re.fullmatch(wanted, lines[0][1]):
        return [f'expected one debug line that {function} is switched on from D3 ({how}): {lines}']
    return []


def check_log(text, specs, expected=None, power_method=False):
    """Checks what deviced logged about each spec. Returns the problems. A
    cleared BAR must be reported as missing because it has no address. deviced
    names a bridge with a closed window only when a BAR behind it needed the
    window, so the bridge must have such a device behind it. A BAR names the nearest
    bridge alone, so a bridge further up must have a line that says that its window was
    opened. A bridge without forwarding must have a line that says that it is on, also when a BAR
    behind it was reported. Each
    BAR that was reported must have an outcome: a new address, a function that no longer
    decodes, or a BAR that stays. expected names the one that all of them must have.
    power_method says that a function in D3 has a _PS0 (_check_power)."""
    problems = []
    for spec in specs:
        bus, slot, number, name = parse_spec(spec)
        function = f'0:{bus}:{slot}.{number}'
        if name == 'd3':
            problems += _check_power(text, function, power_method)
            continue
        if name.startswith('bar'):
            # The size and the kind are not known here.
            line = rf'PCI ({re.escape(function)}) BAR({name[3:]}) is missing: (I/O|memory)[^\n]* at 0x0, not assigned'
        else:
            line = (rf'PCI (\S+) BAR(\d) is missing: (I/O|memory)[^\n]* bridge {re.escape(function)} '
                    r'(?:does not pass it on|is closed)')
        found = [] if name == 'forwarding' else re.findall(line, text)
        if found and name == 'unset' and not _bridge_was_changed(text, function, name):
            problems.append(f'deviced did not turn the forwarding on after {spec}')
        if not found and (name.startswith('bar') or not _bridge_was_changed(text, function, name)):
            problems.append(f'deviced did not report {spec}')
        for missing, index, kind in found:
            outcome = _find_outcome(text, missing, index, kind == 'I/O')
            if outcome is None:
                problems.append(f'BAR{index} of {missing} has no outcome after {spec}')
            elif expected is not None and outcome != expected:
                problems.append(f'BAR{index} of {missing} is not {expected} after {spec}: {outcome}')
    return problems
