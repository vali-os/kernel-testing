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

def word_bus_numbers(first, last):
    """A Word Address Space descriptor for a bus number range, produced by the
    bridge (WordBusNumber)."""
    flags = 0x0c  # MinFixed, MaxFixed, positive decode, producer
    return b'\x88' + struct.pack('<HBBBHHHHH', 13, 2, flags, 0, 0, first, last, 0, last - first + 1)


def dword_memory(minimum, maximum, translation=0, prefetchable=False, producer=True):
    flags = 0x0c | (0 if producer else 0x01)
    specific = 0x01 | ((0x03 if prefetchable else 0x01) << 1)
    return b'\x87' + struct.pack('<HBBBIIIII', 23, 0, flags, specific, 0, minimum, maximum, translation,
                                 maximum - minimum + 1)


def qword_memory(minimum, maximum, translation=0, prefetchable=False):
    specific = 0x01 | ((0x03 if prefetchable else 0x01) << 1)
    return b'\x8a' + struct.pack('<HBBBQQQQQ', 43, 0, 0x0c, specific, 0, minimum, maximum, translation,
                                 maximum - minimum + 1)


def extended_interrupt(*interrupts, level=True, active_high=True, shared=True, consumer=True):
    flags = (0x01 if consumer else 0) | (0 if level else 0x02) | (0 if active_high else 0x04) | \
        (0x08 if shared else 0)
    return b'\x89' + struct.pack('<HBB', 2 + 4 * len(interrupts), flags, len(interrupts)) + \
        b''.join(struct.pack('<I', value) for value in interrupts)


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
