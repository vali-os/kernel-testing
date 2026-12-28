#!/usr/bin/env python3
"""Write a small SSDT that adds a method and a child device to the ACPI node of the
PCI function 0:6.0 of QEMU q35, for checking in a real boot that a driver of the
function can use its node (testing/virtio_boot.py --pci-acpi-node). Pass it to QEMU
with -acpitable file=<output>.

QEMU describes every PCI device of its root bus in the DSDT. The device in slot 6,
function 0, is \\_SB.PCI0.S30 there, with _ADR 0x00060000. The table is written with
the test encoder (aml.py), as iasl may not be installed:
  Scope (\\_SB.PCI0.S30) {
    Method (TMNG) { Return (Package () { 0x1B8, 0x24F, 0x1E }) }
    Device (TCHD) {
      Name (_HID, "VALI0C51")                       // no driver has this ID
      Name (_CRS, ResourceTemplate () {
        I2cSerialBusV2 (0x2C, ControllerInitiated, 400000, AddressingMode7Bit, "\\_SB.PCI0.S30")
      })
    }
    Device (TGPC) { Name (_HID, "VALI0C52") }       // a GPIO controller without a driver
    Device (TPIN) {
      Name (_HID, "VALI0C53")
      Name (_CRS, ResourceTemplate () {
        I2cSerialBusV2 (0x2D, ControllerInitiated, 400000, AddressingMode7Bit, "\\_SB.PCI0.S30")
        GpioInt (Level, ActiveLow, Exclusive, PullDefault, 0, "\\_SB.PCI0.S30.TGPC") { 0x15 }
      })
    }
  }
deviced publishes TCHD and holds it back until an I2C controller has the path of the
node. The test driver testing/modules/pci-acpi-node becomes that controller. TPIN is like
the touchpad of some PCs: it also needs a GPIO controller, which never comes. deviced logs
that it still waits.
"""
import argparse
from pathlib import Path

import aml

NODE = '\\_SB.PCI0.S30'
TIMING = (0x1B8, 0x24F, 0x1E)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()

    timing = aml.method('TMNG', 0, aml.return_(aml.package(*(aml.integer(value) for value in TIMING))))
    child = aml.device('TCHD', aml.name('_HID', aml.string('VALI0C51')),
                       aml.name('_CRS', aml.resource_template(aml.i2c_serial_bus(NODE, 0x2C, 400000))))
    gpio = aml.device('TGPC', aml.name('_HID', aml.string('VALI0C52')))
    pin = aml.device('TPIN', aml.name('_HID', aml.string('VALI0C53')),
                     aml.name('_CRS', aml.resource_template(
                         aml.i2c_serial_bus(NODE, 0x2D, 400000),
                         aml.gpio_int(NODE + '.TGPC', 0x15, level=True, active_high=False))))
    args.output.write_bytes(aml.table('SSDT', aml.scope(NODE, timing, child, gpio, pin), oem_table_id=b'TESTNODE'))


if __name__ == '__main__':
    main()
