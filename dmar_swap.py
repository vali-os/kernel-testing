#!/usr/bin/env python3
"""The DMAR table and the system disk of virtio_boot.py --vtd-case reserved-memory.

The table is the one that QEMU 11.2 builds for the machine of that case, plus one
reserved memory entry for the iommu-testdev. QEMU can't add such an entry itself.
The UEFI program testing/uefi/dmar-swap gives the table to the kernel: it runs
before the Vali loader and swaps it for the table of QEMU. build_disk puts both on
the boot partition of a system disk.

Run it on its own to write a table with any range:
python3 testing/dmar_swap.py --first 0x10000000 --last 0x10000fff --output dmar.bin
"""
import argparse
from pathlib import Path
import shutil
import struct
import tempfile

ROOT = Path(__file__).resolve().parents[1]

# The unit of QEMU: 48 address bits, interrupt remapping (flag 1), registers at this
# address.
ADDRESS_BITS = 48
TABLE_FLAGS = 1
UNIT_BASE = 0xfed90000

# Types of the table entries, and of the device entries in them.
UNIT_ENTRY = 0
RESERVED_MEMORY_ENTRY = 1
PCI_FUNCTION = 1
IO_APIC = 3

# The enumeration ID that QEMU gives the I/O APIC.
IO_APIC_ID = 0

# The test device sits at 0:3.0.
TESTDEV_PATH = (0x03, 0)

# The PCI functions that QEMU names behind the unit, as (device, function) on bus 0:
# the host bridge, the VGA card, the system disk, the test device and the three ICH9
# functions. A machine with other devices needs another table.
UNIT_PATHS = ((0x00, 0), (0x01, 0), (0x02, 0), TESTDEV_PATH, (0x1f, 0), (0x1f, 2), (0x1f, 3))

# Where a build puts the test program (testing/uefi/dmar-swap/CMakeLists.txt).
PROGRAM = Path('testing-modules/dmar-swap/dmar-swap.efi')

# The loader in cmake/models/vali-gpt.yaml, and what replaces it: the whole directory
# with the program, the loader and the table.
MODEL = ROOT / 'cmake/models/vali-gpt.yaml'
MODEL_LOADER = """      - type: file
        source: boot-assets/boot/EFI/BOOT/BOOTX64.EFI
        target: /EFI/BOOT/BOOTX64.EFI
"""
MODEL_DIRECTORY = """      - type: dir
        source: boot-assets/boot/EFI/BOOT
        target: /EFI/BOOT/
"""


def device_entry(kind, path, enumeration_id=0, bus=0):
    """A device entry with a path of one step."""
    return struct.pack('<BBHBBBB', kind, 8, 0, enumeration_id, bus, *path)


def unit_entry():
    """The unit and the devices that QEMU names behind it. The I/O APIC has the
    requester ID ff:00.0."""
    devices = device_entry(IO_APIC, (0x00, 0), IO_APIC_ID, 0xff)
    devices += b''.join(device_entry(PCI_FUNCTION, path) for path in UNIT_PATHS)
    return struct.pack('<HHBBHQ', UNIT_ENTRY, 16 + len(devices), 0, 0, 0, UNIT_BASE) + devices


def reserved_memory_entry(first, last):
    """A reserved memory entry that names the test device. last is the last byte."""
    device = device_entry(PCI_FUNCTION, TESTDEV_PATH)
    return struct.pack('<HHHHQQ', RESERVED_MEMORY_ENTRY, 24 + len(device), 0, 0, first, last) + device


def build_table(entries, oem_id=b'VALI  '):
    """A DMAR table with the given entries. Every byte of a table sums to 0."""
    body = struct.pack('<BB10x', ADDRESS_BITS - 1, TABLE_FLAGS) + b''.join(entries)
    header = struct.pack('<4sIBB6s8sI4sI', b'DMAR', 36 + len(body), 1, 0, oem_id, b'BXPC    ', 1, b'BXPC', 1)
    table = bytearray(header + body)
    table[9] = -sum(table) & 0xff
    return bytes(table)


def build_test_table(first, last):
    """The table of QEMU plus a reserved memory entry from first to last."""
    return build_table([unit_entry(), reserved_memory_entry(first, last)])


def disk_model():
    """The model of the system disk with the whole boot directory of the stage."""
    model = MODEL.read_text()
    if model.count(MODEL_LOADER) != 1:
        raise SystemExit(f'{MODEL} does not name the loader as expected')
    return model.replace(MODEL_LOADER, MODEL_DIRECTORY)


def build_disk(build, table, output, log, mkcdk=None):
    """Build a system disk that starts the test program first.

    build is the build directory. The disk has the files of its normal image. In
    /EFI/BOOT the program takes the name that the firmware looks for, with the loader
    and the table next to it. The files are staged in a temporary directory next to
    output, which is removed again, also when the build fails.
    """
    # Only this function needs the modules.
    import sdhci_card
    import sdtransfer_image

    program = build / PROGRAM
    if not program.is_file():
        raise SystemExit(f'{program} is missing. The build needs VALI_IOMMU_TESTDEV_SELFTEST=ON')
    with tempfile.TemporaryDirectory(dir=output.parent, prefix='dmar-swap-') as directory:
        stage = Path(directory) / 'stage'
        stage.mkdir()
        sdtransfer_image.stage_generic(build, stage, build / 'deploy/hdd/boot/initrd.mos')
        boot = stage / 'boot-assets/boot/EFI/BOOT'
        (boot / 'BOOTX64.EFI').rename(boot / 'LOADER.EFI')
        shutil.copyfile(program, boot / 'BOOTX64.EFI')
        (boot / 'DMAR.BIN').write_bytes(table)
        model = Path(directory) / 'model.yaml'
        model.write_text(disk_model())
        sdhci_card.run_mkcdk(stage, output, sdtransfer_image.GENERIC_IMAGE_SIZE, model, log,
                             sdhci_card.find_mkcdk(mkcdk))
    if not output.exists() or output.stat().st_size == 0:
        raise SystemExit(f'mkcdk did not build {output}, see {log}')


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--first', type=lambda text: int(text, 0), required=True, help='First byte of the range')
    parser.add_argument('--last', type=lambda text: int(text, 0), required=True, help='Last byte of the range')
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.write_bytes(build_test_table(args.first, args.last))


if __name__ == '__main__':
    main()
