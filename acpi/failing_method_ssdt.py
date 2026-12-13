#!/usr/bin/env python3
"""Write a small SSDT whose \\_SB.TFAIL._INI method fails, for checking how
deviced counts and logs a failing ACPI method in a real boot (the failed _INI
count of its namespace summary, testing/virtio_boot.py --expect-failed-ini).
Pass it to QEMU with -acpitable file=<output>. The method reads \\_SB.MISS,
which does not exist, so ACPICA reports "Could not resolve symbol" and aborts
the method.

The AML is written with the test encoder (aml.py), as iasl may not be
installed:
  Scope (\\_SB) { Device (TFAI) { Method (_INI, 0) { Store (\\_SB.MISS, Local0) } } }
"""
import argparse
from pathlib import Path

import aml


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()

    store = aml.store(aml.reference('\\_SB.MISS'), aml.LOCAL0)
    terms = aml.scope('\\_SB', aml.device('TFAI', aml.method('_INI', 0, store)))
    args.output.write_bytes(aml.table('SSDT', terms, oem_table_id=b'TESTFAIL'))


if __name__ == '__main__':
    main()
