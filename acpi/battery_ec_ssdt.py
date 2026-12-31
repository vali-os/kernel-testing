#!/usr/bin/env python3
"""Write an SSDT (and optional ECDT) defining an ACPI Embedded Controller,
two Control Method Batteries (_BIX and _BIF fallback), and an AC Adapter for
QEMU -acpitable testing (testing/virtio_boot.py --expect-acpi-power).

Pass the generated tables to QEMU with:
  -acpitable file=<ssdt>
or:
  -acpitable file=<ecdt> -acpitable file=<ssdt>
"""
import argparse
from pathlib import Path
import struct

import aml


def make_gas(space_id, bit_width, address):
    return struct.pack('<BBBBQ', space_id, bit_width, 0, 1, address)


def build_ecdt():
    ec_path = b'\\_SB.EC0\x00'
    body = make_gas(aml.SYSTEM_IO, 8, 0x66) + make_gas(aml.SYSTEM_IO, 8, 0x62) + \
        struct.pack('<IB', 0, 5) + ec_path
    return aml.table('ECDT', body, oem_table_id=b'VALIECDT')


def build_ssdt():
    ec = aml.device(
        'EC0',
        aml.name('_HID', aml.eisa_id('PNP0C09')),
        aml.name('_UID', aml.integer(0)),
        aml.name('_GPE', aml.integer(5)),
        aml.name('_CRS', aml.resource_template(aml.io(0x62, 1), aml.io(0x66, 1))),
        aml.operation_region('ECOR', aml.EMBEDDED_CONTROL, 0, 0x100),
        aml.name('REGV', aml.ZERO),
        aml.method('_REG', 2,
                   aml.if_(aml.lequal(aml.ARG0, aml.integer(3)),
                           aml.store(b'\x69', aml.reference('REGV')))))

    # BAT0: _BIX (Rev 1, 21 elements), 75% charging.
    bix0 = aml.package(
        aml.integer(1),          # 0 Revision
        aml.integer(0),          # 1 PowerUnit (mWh)
        aml.integer(60000),      # 2 DesignCapacity
        aml.integer(50000),      # 3 LastFullCapacity
        aml.integer(1),          # 4 Technology (secondary)
        aml.integer(11400),      # 5 DesignVoltage
        aml.integer(5000),       # 6 WarningCapacity
        aml.integer(2500),       # 7 LowCapacity
        aml.integer(12),         # 8 CycleCount
        aml.integer(95000),      # 9 MeasurementAccuracy
        aml.integer(0),          # 10 MaxSampleTime
        aml.integer(0),          # 11 MinSampleTime
        aml.integer(0),          # 12 MaxAvgInterval
        aml.integer(0),          # 13 MinAvgInterval
        aml.integer(100),        # 14 Granularity1
        aml.integer(100),        # 15 Granularity2
        aml.string('VALI-BAT0'), # 16 Model
        aml.string('SN0001'),    # 17 Serial
        aml.string('LION'),      # 18 BatteryType
        aml.string('VALI'),      # 19 OemInfo
        aml.integer(0))          # 20 SwappingCapability (Rev 1)

    bat0 = aml.device(
        'BAT0',
        aml.name('_HID', aml.eisa_id('PNP0C0A')),
        aml.name('_UID', aml.integer(0)),
        aml.method('_STA', 0, aml.return_(aml.integer(0x1F))),
        aml.method('_BIX', 0, aml.return_(bix0)),
        aml.method('_BST', 0,
                   aml.return_(aml.package(
                       aml.integer(0x02),   # charging
                       aml.integer(1200),   # present rate
                       aml.integer(37500),  # remaining (75% of 50000)
                       aml.integer(12200)))))

    # BAT1: _BIF fallback, 50% discharging.
    bif1 = aml.package(
        aml.integer(1),          # 0 PowerUnit (mAh)
        aml.integer(4000),       # 1 DesignCapacity
        aml.integer(4000),       # 2 LastFullCapacity
        aml.integer(1),          # 3 Technology (secondary)
        aml.integer(10800),      # 4 DesignVoltage
        aml.integer(400),        # 5 WarningCapacity
        aml.integer(200),        # 6 LowCapacity
        aml.integer(50),         # 7 Granularity1
        aml.integer(50),         # 8 Granularity2
        aml.string('VALI-BAT1'), # 9 Model
        aml.string('SN0002'),    # 10 Serial
        aml.string('LION'),      # 11 BatteryType
        aml.string('VALI'))      # 12 OemInfo

    bat1 = aml.device(
        'BAT1',
        aml.name('_HID', aml.eisa_id('PNP0C0A')),
        aml.name('_UID', aml.integer(1)),
        aml.method('_STA', 0, aml.return_(aml.integer(0x1F))),
        aml.method('_BIF', 0, aml.return_(bif1)),
        aml.method('_BST', 0,
                   aml.return_(aml.package(
                       aml.integer(0x01),   # discharging
                       aml.integer(800),    # present rate
                       aml.integer(2000),   # remaining (50% of 4000)
                       aml.integer(11100)))))

    ac0 = aml.device(
        'AC0',
        aml.name('_HID', aml.string('ACPI0003')),
        aml.method('_STA', 0, aml.return_(aml.integer(0x0F))),
        aml.method('_PSR', 0, aml.return_(aml.ONE)))

    return aml.table('SSDT', aml.scope('\\_SB', ec, bat0, bat1, ac0), oem_table_id=b'VALIBATT')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('output', type=Path, help='Output path for the SSDT AML file')
    parser.add_argument('--ecdt', type=Path, help='Optional output path for the ECDT table')
    args = parser.parse_args()

    args.output.write_bytes(build_ssdt())
    if args.ecdt is not None:
        args.ecdt.write_bytes(build_ecdt())


if __name__ == '__main__':
    main()
