#!/usr/bin/env python3
"""Write a small SSDT with a HID over I2C device whose controllers no driver
serves, for checking in a real boot that the ACPI device bus publishes it
and holds it back with one line and no warning (stage N3 of
docs/acpi-input-design.md, testing/virtio_boot.py --expect-waiting). Pass it
to QEMU q35 with -acpitable file=<output>.

The AML is written with the test encoder (aml.py), as iasl may not be
installed:
  Scope (\\_SB) {
    Device (TI2C) { Name (_HID, "VALI0F10") }      // an I2C controller
    Device (TGPI) { Name (_HID, "VALI0F0C") }      // a GPIO controller
    Device (TIHD) {
      Name (_HID, "VALI0C50")
      Name (_CID, "PNP0C50")
      Method (_DSM, 4) { ... function 1 returns 1 ... }
      Name (_CRS, ResourceTemplate () {
        I2cSerialBusV2 (0x15, ControllerInitiated, 400000, AddressingMode7Bit, "\\_SB.TI2C")
        GpioInt (Level, ActiveLow, ExclusiveAndWake, PullUp, , "\\_SB.TGPI") { 0x2C0 }
      })
    }
  }
The lines the runner expects: "acpi: 1 device waits for controllers: TIHD" on
the screen and "acpi: wait \\_SB_.TIHD for TI2C,TGPI" on the serial port.
"""
import argparse
from pathlib import Path

import aml

# The HID over I2C _DSM UUID 3cdff6f7-4267-4555-ad05-b30a3d8938de, as ToUUID
# writes it.
HID_DSM_UUID = bytes([0xF7, 0xF6, 0xDF, 0x3C, 0x67, 0x42, 0x55, 0x45, 0xAD, 0x05, 0xB3, 0x0A, 0x3D, 0x89, 0x38,
                      0xDE])
ARG2 = b'\x6a'


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()

    dsm = aml.method('_DSM', 4, aml.if_(
        aml.lequal(aml.ARG0, aml.buffer(HID_DSM_UUID)),
        aml.if_(aml.lequal(ARG2, aml.ZERO), aml.return_(aml.buffer(b'\x03'))),
        aml.if_(aml.lequal(ARG2, aml.ONE), aml.return_(aml.ONE))),
        aml.return_(aml.buffer(b'\x00')))
    crs = aml.name('_CRS', aml.resource_template(
        aml.i2c_serial_bus('\\_SB.TI2C', 0x15, 400000),
        aml.gpio_int('\\_SB.TGPI', 0x2C0, level=True, active_high=False, wake=True, pull=1)))
    terms = aml.scope(
        '\\_SB',
        aml.device('TI2C', aml.name('_HID', aml.string('VALI0F10'))),
        aml.device('TGPI', aml.name('_HID', aml.string('VALI0F0C'))),
        aml.device('TIHD', aml.name('_HID', aml.string('VALI0C50')), aml.name('_CID', aml.string('PNP0C50')),
                   dsm, crs))
    args.output.write_bytes(aml.table('SSDT', terms, oem_table_id=b'TESTWAIT'))


if __name__ == '__main__':
    main()
