#!/usr/bin/env python3
"""Write a small SSDT whose \\_SB.TFAIL._INI method fails, for checking how the
kernel logs a failing ACPI method in a real boot. Pass it to QEMU with
-acpitable file=<output>. The method reads \\_SB.MISS, which does not exist, so
ACPICA reports "Could not resolve symbol" and aborts the method.

The AML is written by hand, as iasl may not be installed:
  Scope (\\_SB) { Device (TFAI) { Method (_INI, 0) { Store (\\_SB.MISS, Local0) } } }
"""
import argparse
from pathlib import Path
import struct


def package(opcode, body):
    # PkgLength covers itself and the body. Two bytes cover up to 4095 bytes.
    length = len(body) + 2
    assert length < 4096
    return opcode + bytes([0x40 | (length & 0x0f), length >> 4]) + body


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()

    # Store (\_SB.MISS, Local0): StoreOp, root prefix, dual name, Local0.
    store = b'\x70' + b'\x5c\x2e' + b'_SB_' + b'MISS' + b'\x60'
    method = package(b'\x14', b'_INI' + b'\x00' + store)
    device = package(b'\x5b\x82', b'TFAI' + method)
    scope = package(b'\x10', b'\x5c' + b'_SB_' + device)

    header = bytearray(struct.pack('<4sIBB6s8sI4sI', b'SSDT', 36 + len(scope), 2, 0, b'VALI  ',
                                   b'TESTFAIL', 1, b'VALI', 1))
    table = header + scope
    table[9] = (-sum(table)) & 0xff
    args.output.write_bytes(bytes(table))


if __name__ == '__main__':
    main()
