#!/usr/bin/env python3
"""Check the DMAR table of testing/dmar_swap.py on the host.

The table without its reserved memory entry must be the table of QEMU 11.2, byte for
byte, apart from the OEM name. The bytes of the whole table are checked at the
offsets of the VT-d specification. Then the kernel's decoder
(kernel/arch/x86/iommu/dmar.c) reads the table, built as in dmar_test.py.

--mutation-check breaks copies of dmar_swap.py, and the checks of the bytes must
notice each change.
"""
import argparse
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import types

ROOT = Path(__file__).resolve().parents[2]
BUILDER = ROOT / 'testing/dmar_swap.py'
sys.path[:0] = [str(ROOT / 'testing'), str(ROOT / 'testing/vtd')]
import dmar_test  # noqa: E402  Builds the decoder.
import virtio_boot  # noqa: E402  The range that the boot runner uses.

# The table of QEMU 11.2 q35 with -device intel-iommu, a virtio disk at 0:2.0 and the
# iommu-testdev at 0:3.0, read from guest memory after a boot.
QEMU_TABLE = bytes.fromhex(
    '444d41528000000001e8424f4348532042585043202020200100000042585043'
    '010000002f010000000000000000000000005000000000000000d9fe00000000'
    '0308000000ff0000010800000000000001080000000001000108000000000200'
    '01080000000003000108000000001f000108000000001f020108000000001f03')

# The ranges to check: that of the boot runner, one of 32 pages, and one above 4 GiB.
RANGES = (virtio_boot.TESTDEV_RESERVED_MEMORY, (0x10000000, 0x1001ffff), (0x123456000, 0x123456fff))

# A mutation of dmar_swap.py: what it breaks, the text and its replacement.
MUTATIONS = (
    ('no checksum', 'table[9] = -sum(table) & 0xff', 'table[9] = 0'),
    ('the length field misses the header', '36 + len(body), 1, 0, oem_id', 'len(body), 1, 0, oem_id'),
    ('the width is not one less', "'<BB10x', ADDRESS_BITS - 1,", "'<BB10x', ADDRESS_BITS,"),
    ('the unit has another address', 'UNIT_BASE = 0xfed90000', 'UNIT_BASE = 0xfed91000'),
    ('the test device is not behind the unit', '(0x02, 0), TESTDEV_PATH, (0x1f, 0)', '(0x02, 0), (0x1f, 0)'),
    ('the test device has another address', 'TESTDEV_PATH = (0x03, 0)', 'TESTDEV_PATH = (0x04, 0)'),
    ('the entry names a bridge', 'device = device_entry(PCI_FUNCTION, TESTDEV_PATH)',
     'device = device_entry(2, TESTDEV_PATH)'),
    ('the entry names another device', 'device = device_entry(PCI_FUNCTION, TESTDEV_PATH)',
     'device = device_entry(PCI_FUNCTION, UNIT_PATHS[2])'),
    ('the entry misses the length of its device', 'RESERVED_MEMORY_ENTRY, 24 + len(device)',
     'RESERVED_MEMORY_ENTRY, 24'),
    ('the entry has another type', 'RESERVED_MEMORY_ENTRY = 1', 'RESERVED_MEMORY_ENTRY = 2'),
    ('the last byte is the first byte behind the range', '0, 0, first, last) + device',
     '0, 0, first, last + 1) + device'),
    ('no reserved memory entry', '[unit_entry(), reserved_memory_entry(first, last)]', '[unit_entry()]'),
)


def check_bytes(builder):
    """Every byte of the table, against QEMU's table and the specification."""
    assert builder.build_table([builder.unit_entry()], b'BOCHS ') == QEMU_TABLE, 'not the table of QEMU'
    for first, last in RANGES:
        table = builder.build_test_table(first, last)
        length = len(QEMU_TABLE) + 32
        assert len(table) == length and table[:4] == b'DMAR', 'another length or signature'
        assert struct.unpack_from('<I', table, 4) == (length,), 'the length field is wrong'
        assert sum(table) & 0xff == 0, 'the checksum is wrong'
        # Everything but the length, the checksum and the OEM name is QEMU's.
        assert table[8] == QEMU_TABLE[8] and table[16:len(QEMU_TABLE)] == QEMU_TABLE[16:], 'the unit differs'
        entry = table[len(QEMU_TABLE):]
        # Type 1, 32 bytes, a reserved field, segment 0, the first and the last byte.
        assert struct.unpack_from('<HHHHQQ', entry) == (1, 32, 0, 0, first, last), 'the entry is wrong'
        # A PCI function, 8 bytes, a reserved field, no ID, bus 0, device 3, function 0.
        assert entry[24:] == bytes((1, 8, 0, 0, 0, 0, 3, 0)), 'the entry names another device'


def check_decoder(output, builder):
    """Let the kernel's decoder read the table of each range."""
    dmar_test.prepare(output, None)
    # The build of dmar_test.py compiles its own test file. This one takes the place.
    shutil.copyfile(ROOT / 'testing/vtd/dmar_swap_test.c', output / dmar_test.TEST)
    binary = dmar_test.build(output)
    for first, last in RANGES:
        path = output / 'table.bin'
        path.write_bytes(builder.build_test_table(first, last))
        subprocess.run([str(binary), str(path), hex(first), hex(last)], check=True, timeout=60,
                       env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0'})


def load_builder(source):
    builder = types.ModuleType('dmar_swap')
    builder.__file__ = str(BUILDER)
    exec(compile(source, str(BUILDER), 'exec'), builder.__dict__)
    return builder


def mutation_check():
    source = BUILDER.read_text()
    for reason, before, after in MUTATIONS:
        if source.count(before) != 1:
            raise RuntimeError(f'The text of the mutation is not in dmar_swap.py once: {reason}')
        try:
            check_bytes(load_builder(source.replace(before, after)))
        except AssertionError as error:
            print(f'Rejected mutation: {reason} ({error})', flush=True)
        else:
            raise RuntimeError(f'Undetected regression: {reason}')
    print(f'{len(MUTATIONS)} mutations rejected', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()
    builder = load_builder(BUILDER.read_text())
    check_bytes(builder)
    # Stops if the model of the system disk no longer names the loader as expected.
    builder.disk_model()
    with tempfile.TemporaryDirectory(prefix='vali-dmar-swap-') as directory:
        check_decoder(Path(directory), builder)
    print('DMAR test table: passed', flush=True)
    if args.mutation_check:
        mutation_check()


if __name__ == '__main__':
    main()
