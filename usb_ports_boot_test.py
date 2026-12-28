"""Check the log parsing of virtio_boot.py --usb-ports and of the DMA answer without QEMU.

This script gives the checks lines built by hand: a good log must pass, and a log with one
thing wrong must fail. Run from anywhere.
"""
import argparse
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import virtio_boot  # noqa: E402  The functions under test.

IDENTITY = '000001088 [debug-2-164] XHCI 4: xHCI 1.00, 64 slots, %d ports, 16 interrupters, 32-byte contexts'
LIMITED = '000001088 [warn-2-164] XHCI: limiting exposed root ports from 30 to 16'
ROOT = '000001453 [debug-1-120] acpi: PCI root \\_SB_.PCI0 segment 0 buses 00-ff, 6 windows, DMA %s'


def parse(value):
    try:
        return virtio_boot.parse_usb_ports(value)
    except argparse.ArgumentTypeError:
        return None


def main():
    assert parse('15,15') == (15, 15) and parse('1,4') == (1, 4)
    for wrong in ('0,4', '16,4', '4,16', '4', '4,4,4', 'a,4', '-1,4', ''):
        assert parse(wrong) is None, wrong

    good = '\n'.join([IDENTITY % 8, IDENTITY % 30])
    assert virtio_boot.check_usb_ports(good, (15, 15)) == []
    # Another count, no controller, and a driver that leaves ports out.
    assert len(virtio_boot.check_usb_ports(IDENTITY % 8, (15, 15))) == 1
    assert len(virtio_boot.check_usb_ports('', (15, 15))) == 1
    problems = virtio_boot.check_usb_ports(good + '\n' + LIMITED, (15, 15))
    assert len(problems) == 1 and 'from 30 to 16' in problems[0]

    # The DMA answer of the kernel for the PCI root.
    assert virtio_boot.ROOT_DMA_LINE.findall(ROOT % 'direct (0)') == ['direct']
    assert virtio_boot.ROOT_DMA_LINE.findall(ROOT % 'translated (0)') == ['translated']
    assert virtio_boot.ROOT_DMA_LINE.findall(ROOT % 'none (8)') == []
    print('USB port and DMA answer checks of virtio_boot.py passed')


if __name__ == '__main__':
    main()
