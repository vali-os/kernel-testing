#!/usr/bin/env python3
"""Write a small SSDT that gives a PCI function of QEMU q35 a _PS0, for checking in a real
boot that deviced switches the function on before its driver starts
(testing/virtio_boot.py --expect-power-method). Pass it to QEMU with -acpitable
file=<output>.

The function is the boot disk behind the root port at 0:2.0 (--disk-behind port). QEMU
describes it as \\_SB.PCI0.S10.S00. Behind a root port its virtio devices have a power
management capability, and --power-control is the offset of its control register. The
results.json of a run with --pci-clear 1:0.0:d3 names it.

QEMU keeps the BARs of a function in D3. A real chip may lose them, and the _PS3 of some
PCs clears one. So this _PS0 clears both BARs of the disk after it has set D0. The disk only
works when deviced writes them again. The table is written with the test encoder (aml.py):
  Scope (\\_SB.PCI0.S10.S00) {
    OperationRegion (PCFG, PCI_Config, 0, 0x100)
    Field (PCFG, DWordAcc) { Offset (0x14), BAR1, 32, Offset (0x20), BAR4, 32, BAR5, 32 }
    Field (PCFG, WordAcc) { Offset (<power control>), PMCS, 16 }
    Method (_PS0) { PMCS = 0  BAR1 = 0  BAR4 = 0  BAR5 = 0 }
  }
"""
import argparse
from pathlib import Path

import aml

NODE = '\\_SB.PCI0.S10.S00'
DWORD, WORD = 3, 2


def padding(bits):
    """The unnamed part of a field list, up to the next named field."""
    return b'\x00' + aml._field_length(bits)


def field(access, start, *names, width):
    """A Field with names of one width in a row, from the byte offset start on."""
    body = aml.name_string('PCFG') + bytes([access]) + padding(start * 8)
    for name in names:
        body += aml.name_seg(name) + aml._field_length(width)
    return aml.package_op(b'\x5b\x81', body)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--power-control', type=lambda text: int(text, 0), required=True)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()

    clear = [aml.store(aml.ZERO, aml.name_string(name)) for name in ('PMCS', 'BAR1', 'BAR4', 'BAR5')]
    terms = aml.scope(NODE,
                      aml.operation_region('PCFG', aml.PCI_CONFIG, 0, 0x100),
                      field(DWORD, 0x14, 'BAR1', width=32), field(DWORD, 0x20, 'BAR4', 'BAR5', width=32),
                      field(WORD, args.power_control, 'PMCS', width=16),
                      aml.method('_PS0', 0, *clear))
    args.output.write_bytes(aml.table('SSDT', terms, oem_table_id=b'TESTPOWR'))


if __name__ == '__main__':
    main()
