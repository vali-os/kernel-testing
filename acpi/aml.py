#!/usr/bin/env python3
"""A small AML encoder for tests: it writes DSDTs and SSDTs without iasl.

It covers what the ACPI tests need (docs/acpi-device-bus-design.md, "Tests
under testing"): names, integers, strings, buffers, packages, methods with
Return, Store, If, LEqual and Notify, devices and scopes, operation regions
with fields, and resource templates (bus, memory and interrupt descriptors).
Each function returns the bytes of one AML term, so terms nest the way the
ASL they stand for does:

    device('PCI0', name('_HID', string('PNP0A08')), name('_CCA', ONE))

table() wraps a term list in a table header with a valid checksum. The
encoder writes only what the ACPI specification allows, but it does not check
the meaning (a Return outside a method is written as asked).
"""
import struct

ZERO = b'\x00'
ONE = b'\x01'
ONES = b'\xff'
LOCAL0 = b'\x60'
ARG0 = b'\x68'
ARG3 = b'\x6b'

# Operation region spaces (ACPI 6.5, table 19.33).
SYSTEM_MEMORY = 0x00
SYSTEM_IO = 0x01
PCI_CONFIG = 0x02
EMBEDDED_CONTROL = 0x03
GENERIC_SERIAL_BUS = 0x09
GENERAL_PURPOSE_IO = 0x08


def pkg_length(body_length):
    """The PkgLength encoding for a body of body_length bytes. The length
    counts the PkgLength bytes themselves."""
    for extra in range(4):
        total = body_length + 1 + extra
        if extra == 0 and total < 0x40:
            return bytes([total])
        if extra > 0 and total < (1 << (4 + 8 * extra)):
            encoded = [(extra << 6) | (total & 0x0f)]
            value = total >> 4
            for _ in range(extra):
                encoded.append(value & 0xff)
                value >>= 8
            return bytes(encoded)
    raise ValueError('AML package too long')


def package_op(opcode, body):
    return opcode + pkg_length(len(body)) + body


def name_seg(text):
    """One four character name segment, padded with '_'."""
    assert 1 <= len(text) <= 4 and text == text.upper(), text
    return text.ljust(4, '_').encode('ascii')


def name_string(path):
    r"""A NameString: '\\_SB.PCI0.GSI0', 'GSI0' or '^PCI0'."""
    prefix = b''
    while path.startswith('\\') or path.startswith('^'):
        prefix += path[0].encode('ascii')
        path = path[1:]
    segments = [name_seg(part) for part in path.split('.')] if path else []
    if not segments:
        return prefix + b'\x00'
    if len(segments) == 1:
        return prefix + segments[0]
    if len(segments) == 2:
        return prefix + b'\x2e' + segments[0] + segments[1]
    return prefix + b'\x2f' + bytes([len(segments)]) + b''.join(segments)


def integer(value):
    if value == 0:
        return ZERO
    if value == 1:
        return ONE
    if value <= 0xff:
        return b'\x0a' + struct.pack('<B', value)
    if value <= 0xffff:
        return b'\x0b' + struct.pack('<H', value)
    if value <= 0xffffffff:
        return b'\x0c' + struct.pack('<I', value)
    return b'\x0e' + struct.pack('<Q', value)


def string(text):
    return b'\x0d' + text.encode('ascii') + b'\x00'


def buffer(data):
    return package_op(b'\x11', integer(len(data)) + data)


def package(*elements):
    return package_op(b'\x12', bytes([len(elements)]) + b''.join(elements))


def name(path, value):
    return b'\x08' + name_string(path) + value


def method(path, arguments, *terms, serialized=False):
    flags = arguments | (0x08 if serialized else 0)
    return package_op(b'\x14', name_string(path) + bytes([flags]) + b''.join(terms))


def return_(value):
    return b'\xa4' + value


def store(source, target):
    return b'\x70' + source + target


def lequal(left, right):
    return b'\x93' + left + right


def if_(predicate, *terms):
    return package_op(b'\xa0', predicate + b''.join(terms))


def notify(target, value):
    return b'\x86' + target + value


def increment(target):
    """Increment: adds one to a named integer, for example to count calls."""
    return b'\x75' + target


def acquire(mutex, timeout):
    """Acquire: takes a mutex, waiting at most timeout milliseconds (0xFFFF
    waits for ever). \\_GL is the global lock. As a value it is true when the
    wait timed out."""
    return b'\x5b\x23' + mutex + timeout.to_bytes(2, 'little')


def release(mutex):
    """Release: gives a mutex back."""
    return b'\x5b\x27' + mutex


def sleep(milliseconds):
    """Sleep: the method waits milliseconds. ACPICA sleeps at most 2 seconds
    per Sleep (ACPI_MAX_SLEEP), so a longer wait takes several."""
    return b'\x5b\x22' + integer(milliseconds)


def reference(path):
    """A name used as a value, for example a link device in a _PRT entry or a
    named object that Store reads."""
    return name_string(path)


def device(path, *terms):
    return package_op(b'\x5b\x82', name_string(path) + b''.join(terms))


def scope(path, *terms):
    return package_op(b'\x10', name_string(path) + b''.join(terms))


def operation_region(path, space, offset, length):
    return b'\x5b\x80' + name_string(path) + bytes([space]) + integer(offset) + integer(length)


def field(region, access, *fields):
    """A Field with one named field per (name, bit width) pair. access is the
    AccessType (1 byte, 2 word, 3 dword) with Lock and Update rules 0."""
    body = name_string(region) + bytes([access])
    for field_name, bits in fields:
        body += name_seg(field_name) + _field_length(bits)
    return package_op(b'\x5b\x81', body)


def _field_length(bits):
    # A field's width is written as a PkgLength value (without counting itself).
    if bits < 0x40:
        return bytes([bits])
    assert bits < 0x1000
    return bytes([0x40 | (bits & 0x0f), bits >> 4])


def eisa_id(text):
    """The compressed EISA ID integer of a string such as 'PNP0A08'."""
    letters = [ord(c) - 0x40 for c in text[:3]]
    value = (letters[0] << 26) | (letters[1] << 21) | (letters[2] << 16) | int(text[3:], 16)
    swapped = struct.unpack('<I', struct.pack('>I', value))[0]
    return integer(swapped)


# Resource descriptors (ACPI 6.5, section 6.4).

def word_bus_numbers(first, last, length=None):
    """A Word Address Space descriptor for a bus number range, produced by the
    bridge (WordBusNumber). length replaces the right length, as faulty
    firmware does."""
    flags = 0x0c  # MinFixed, MaxFixed, positive decode, producer
    return b'\x88' + struct.pack('<HBBBHHHHH', 13, 2, flags, 0, 0, first, last, 0,
                                 last - first + 1 if length is None else length)


def dword_memory(minimum, maximum, translation=0, prefetchable=False, producer=True, length=None,
                 subtractive=False, source=None):
    """A DWordMemory address descriptor. length replaces the right length, as
    faulty firmware does. source names another device (a ResourceSource)."""
    flags = 0x0c | (0 if producer else 0x01) | (0x02 if subtractive else 0)
    specific = 0x01 | ((0x03 if prefetchable else 0x01) << 1)
    tail = b'' if source is None else b'\x00' + source.encode('ascii') + b'\x00'
    return b'\x87' + struct.pack('<HBBBIIIII', 23 + len(tail), 0, flags, specific, 0, minimum, maximum, translation,
                                 maximum - minimum + 1 if length is None else length) + tail


def qword_memory(minimum, maximum, translation=0, prefetchable=False):
    specific = 0x01 | ((0x03 if prefetchable else 0x01) << 1)
    return b'\x8a' + struct.pack('<HBBBQQQQQ', 43, 0, 0x0c, specific, 0, minimum, maximum, translation,
                                 maximum - minimum + 1)


def fixed_memory32(base, length, writable=True):
    """A Memory32Fixed descriptor, the register range of a device."""
    return b'\x86' + struct.pack('<HBII', 9, 1 if writable else 0, base, length)


def extended_interrupt(*interrupts, level=True, active_high=True, shared=True, consumer=True, wake=False,
                       source=None):
    """An Extended Interrupt descriptor. source names another interrupt
    controller (a ResourceSource), as a device behind a GPIO controller
    would."""
    flags = (0x01 if consumer else 0) | (0 if level else 0x02) | (0 if active_high else 0x04) | \
        (0x08 if shared else 0) | (0x10 if wake else 0)
    tail = b'' if source is None else b'\x00' + source.encode('ascii') + b'\x00'
    return b'\x89' + struct.pack('<HBB', 2 + 4 * len(interrupts) + len(tail), flags, len(interrupts)) + \
        b''.join(struct.pack('<I', value) for value in interrupts) + tail


def memory24(base, length, writable=True):
    """A Memory24 descriptor. Address and length are in units of 256 bytes."""
    return b'\x81' + struct.pack('<HBHHHH', 9, 1 if writable else 0, base >> 8, base >> 8, 1, length >> 8)


def memory32(base, length, writable=True):
    """A Memory32 descriptor with a fixed base (minimum equals maximum)."""
    return b'\x85' + struct.pack('<HBIIII', 17, 1 if writable else 0, base, base, 1, length)


def word_memory(minimum, maximum, producer=False):
    """A WordMemory address descriptor."""
    flags = 0x0c | (0 if producer else 0x01)
    return b'\x88' + struct.pack('<HBBBHHHHH', 13, 0, flags, 0x01, 0, minimum, maximum, 0, maximum - minimum + 1)


def word_io(minimum, maximum, producer=False):
    """A WordIO address descriptor."""
    flags = 0x0c | (0 if producer else 0x01)
    return b'\x88' + struct.pack('<HBBBHHHHH', 13, 1, flags, 0x03, 0, minimum, maximum, 0, maximum - minimum + 1)


def qword_memory_consumer(minimum, maximum):
    """A QWordMemory address descriptor that the device uses."""
    return b'\x8a' + struct.pack('<HBBBQQQQQ', 43, 0, 0x0d, 0x03, 0, minimum, maximum, 0, maximum - minimum + 1)


def extended_memory(minimum, maximum, producer=False):
    """An ExtendedMemory address descriptor."""
    flags = 0x0c | (0 if producer else 0x01)
    return b'\x8b' + struct.pack('<HBBBBBQQQQQQ', 53, 0, flags, 0x03, 1, 0, 0, minimum, maximum, 0,
                                 maximum - minimum + 1, 0)


def io(base, length):
    """An IO descriptor with 16-bit decode and a fixed base."""
    return b'\x47' + struct.pack('<BHHBB', 1, base, base, 1, length)


def fixed_io(base, length):
    """A FixedIO descriptor."""
    return b'\x4b' + struct.pack('<HB', base, length)


def irq(*numbers, edge=True, active_high=True, shared=False, wake=False):
    """A legacy IRQ descriptor (with its flags byte) for ISA IRQs 0 to 15."""
    mask = 0
    for number in numbers:
        mask |= 1 << number
    flags = (0x01 if edge else 0) | (0 if active_high else 0x08) | (0x10 if shared else 0) | (0x20 if wake else 0)
    return b'\x23' + struct.pack('<HB', mask, flags)


def irq_no_flags(*numbers):
    """A legacy IRQNoFlags descriptor: edge triggered, active high, not shared."""
    mask = 0
    for number in numbers:
        mask |= 1 << number
    return b'\x22' + struct.pack('<H', mask)


def generic_register(address, space=0):
    """A Generic Register descriptor, as the processor idle states use."""
    return b'\x82' + struct.pack('<HBBBBQ', 12, space, 32, 0, 3, address)


def _gpio(connection_type, controller, pins, interrupt_flags, pin_config=0):
    """A GPIO connection descriptor (GpioInt or GpioIo) with the pin table and
    the controller path after the 23 byte header. pin_config is the PinConfig
    byte: 0 default, 1 pull up, 2 pull down, 3 no pull."""
    pin_table = b''.join(struct.pack('<H', pin) for pin in pins)
    name = controller.encode('ascii') + b'\x00'
    pin_offset = 23
    name_offset = pin_offset + len(pin_table)
    vendor_offset = name_offset + len(name)
    body = struct.pack('<BBHHBHHHBHHH', 1, connection_type, 0x01, interrupt_flags, pin_config, 0, 0, pin_offset, 0,
                       name_offset, vendor_offset, 0) + pin_table + name
    return b'\x8c' + struct.pack('<H', len(body)) + body


def gpio_int(controller, *pins, level=False, active_high=True, shared=False, wake=False, both=False, pull=0):
    """A GpioInt descriptor. both makes it active on both edges, and pull is
    the PinConfig byte."""
    polarity = 0x04 if both else (0 if active_high else 0x02)
    flags = (0 if level else 0x01) | polarity | (0x08 if shared else 0) | (0x10 if wake else 0)
    return _gpio(0, controller, pins, flags, pull)


def gpio_io(controller, *pins):
    return _gpio(1, controller, pins, 0x03)


def _serial_bus(bus_type, controller, type_flags, type_data):
    """A serial bus connection descriptor that the device uses (ACPI 6.5,
    6.4.3.8.2), with the controller path after the type data."""
    name = controller.encode('ascii') + b'\x00'
    body = struct.pack('<BBBBHBH', 2, 0, bus_type, 0x02, type_flags, 1, len(type_data)) + type_data + name
    return b'\x8e' + struct.pack('<H', len(body)) + body


def i2c_serial_bus(controller, address, speed, ten_bit=False):
    return _serial_bus(1, controller, 0x01 if ten_bit else 0, struct.pack('<IH', speed, address))


def spi_serial_bus(controller, chip_select, speed):
    return _serial_bus(2, controller, 0, struct.pack('<IBBBH', speed, 8, 0, 0, chip_select))


def uart_serial_bus(controller, baud):
    return _serial_bus(3, controller, 0x30, struct.pack('<IHHBB', baud, 64, 64, 0, 0))


def resource_template(*descriptors):
    """A Buffer with the descriptors and an end tag."""
    return buffer(b''.join(descriptors) + b'\x79\x00')


def prt_entry(device_number, pin, source, source_index):
    """One _PRT entry. source is None for a GSI named directly by
    source_index, or the path of a link device."""
    address = (device_number << 16) | 0xffff
    return package(integer(address), integer(pin), ZERO if source is None else reference(source),
                   integer(source_index))


def table(signature, *terms, oem_table_id=b'VALITEST', revision=2):
    """A DSDT or SSDT holding the terms, with its checksum set."""
    body = b''.join(terms)
    header = bytearray(struct.pack('<4sIBB6s8sI4sI', signature.encode('ascii'), 36 + len(body), revision, 0,
                                   b'VALI  ', oem_table_id, 1, b'VALI', 1))
    data = header + body
    data[9] = (-sum(data)) & 0xff
    return bytes(data)
