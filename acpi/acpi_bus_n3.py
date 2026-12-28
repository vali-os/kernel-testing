"""Stage N3 of docs/acpi-input-design.md in acpi_bus_test.py: the connections
of the ACPI device bus, the waits for their controllers and the interrupt
lines of routed GpioInt pins.

acpi_bus_test.py links services/deviced/bus/acpi/connections.c, the fake
dependency layer acpi_bus_connections_fake.c and the route rule of the TLMM
driver (modules/platform/qcom-tlmm/route.c), and runs the scenarios and
mutations of this module with its own. The DSDT rebuilds what the design
says of the Asus Zenbook A16's input devices in synthetic AML: GIO0 with its
17 interrupt resources, the I2C controllers IC20, I2C1 and IC11, ECKB, TCPD
and ECAP with their I2C and GpioInt connections and _DSM, and USB3 with its
two GpioIo pins. Nothing comes from the laptop's tables.

  input-publish  published, nothing enabled: the devices with an I2C or
                 GpioInt connection wait and are not marked for binding,
                 USB3 (GpioIo only) is. One line names every waiting device
                 and what it waits for, also a device whose controller path
                 names no object. The devices keep their _DSM and CLKD
                 (good and bad ones, as before 2026-12-21), but the walk
                 evaluates neither: the drivers do (I7 and I11 as amended).
                 A _DSM and a CLKD that would log an ACPICA error if they
                 ran show it. The connections request before any
                 controller is enabled, with version 2 of the answer, and
                 requests of version 1 and 3 refused.
  many-waits     more waiting devices than the screen line has room for: the
                 names that fit and the number of the others as "+N". The
                 serial port has one line for each.
  input-route    GIO0's driver enables GPIO: the GpioInt pins are routed by
                 the TLMM rule (ECKB 751, TCPD 658, ECAP 4157, all edge
                 high, a plain pin refused), the devices with only a GpioInt
                 pin are bound, ECKB, TCPD and ECAP keep waiting for their
                 I2C controller with one line each. IC20's driver enables
                 I2C: ECKB is bound. Its connections then name both
                 controllers and the routed line, which INTERRUPT_QUERY
                 answers and whose reservation and release connect and
                 disconnect the pin. An enable before DevicePrepare and a
                 stop of a controller are refused.
  pci-node       a device below the ACPI node of a PCI function, which has an
                 _ADR and no _HID, waits for an I2C controller with the path of
                 that node. The driver of the function enables it, and the
                 device is bound. Its connection names the PCI function.
  pci-node-early the same, but the enable comes after the bus decided the waits
                 and before it enabled binding. The device is bound after that,
                 once.
  input-past-end the GPIO controller's driver names a resource GIO0 does
                 not have: the route is refused.
  input-windows  the register window of the driver's manifest
                 ("register-windows", stage N4): registered at the first
                 resources request after the range of _CRS, reused, removed
                 by DeviceStop and registered again.
  input-window-refused
                 a window the kernel refuses fails the resources request
                 with one error line.
  shared-pins    RPT1 names one pin twice in its own _CRS: its first route
                 is routed, the later one is refused (OS_EEXISTS) and no
                 line is logged. SHB1 names a pin twice and SHB2 names it
                 too: every route is refused, with one line naming both.

Routed lines are edge lines (I10 as changed on 2026-12-14): a level-low pin
is connected as a falling-edge pin.
"""
import re

import aml

BUS_CONNECTIONS = 'services/deviced/bus/acpi/connections.c'
CONNECTIONS_FAKE = 'testing/acpi/acpi_bus_connections_fake.c'
TLMM_ROUTE = 'modules/platform/qcom-tlmm/route.c'
FAKES = [CONNECTIONS_FAKE, TLMM_ROUTE]
DEVICES = 'services/deviced/firmware/acpi/devices.c'
RESOURCES = 'services/deviced/firmware/acpi/resources.c'
BUS = 'services/deviced/bus/acpi/bus.c'
BUS_LOG = 'services/deviced/bus/acpi/bus-log.c'
BUS_DEVICE = 'services/deviced/bus/acpi/device.c'
BUS_INTERRUPTS = 'services/deviced/bus/acpi/interrupts.c'

OK, EUNKNOWN, EEXISTS, ENOENT, EINVALPARAMS, ETIMEOUT, ENOTSUPPORTED, EBUSY, EPROTOCOL = 0, 1, 2, 3, 4, 6, 8, 10, 25
PRESENT, LEVEL, SHARED, FIXED = 0x01, 0x02, 0x08, 0x10
GPIO_LEVEL, GPIO_LOW, GPIO_WAKE = 0x01, 0x02, 0x10
KIND_GPIO_INT, KIND_GPIO_IO, KIND_I2C = 1, 2, 3
SB = '\\_SB_.'

# The HID over I2C _DSM UUID 3cdff6f7-4267-4555-ad05-b30a3d8938de, as ToUUID
# writes it.
HID_DSM_UUID = bytes([0xF7, 0xF6, 0xDF, 0x3C, 0x67, 0x42, 0x55, 0x45, 0xAD, 0x05, 0xB3, 0x0A, 0x3D, 0x89, 0x38,
                      0xDE])
ARG2 = b'\x6a'


def extra_flags(path):
    """connections.c queues its job through a renamed call, as sci_fake.c has
    the scheduler's queue of the SCI job."""
    return ['-Dusched_job_queue=__TestBusJobQueue'] if path == BUS_CONNECTIONS else []


def _hid(text):
    return aml.name('_HID', aml.string(text))


def _cid(text):
    return aml.name('_CID', aml.string(text))


def _crs(*descriptors):
    return aml.name('_CRS', aml.resource_template(*descriptors))


def _dsm(answer):
    """A _DSM that answers the HID over I2C UUID: function 0 the mask 0x03,
    function 1 the value answer."""
    return aml.method('_DSM', 4, aml.if_(
        aml.lequal(aml.ARG0, aml.buffer(HID_DSM_UUID)),
        aml.if_(aml.lequal(ARG2, aml.ZERO), aml.return_(aml.buffer(b'\x03'))),
        aml.if_(aml.lequal(ARG2, aml.ONE), aml.return_(answer))),
        aml.return_(aml.buffer(b'\x00')))


def _clkd(*rows):
    """CLKD in the form of the Zenbook's DSDT: a package of rows of seven
    integers (0, source kHz, bus kHz, divider, cycle, high, low), ended by a
    row of zeroes."""
    rows = [(0,) + row for row in rows] + [(0,) * 7]
    return aml.name('CLKD', aml.package(*[aml.package(*[aml.integer(value) for value in row]) for row in rows]))


# GIO0's interrupt resources by the design's table: four summary lines, then
# the 13 direct lines with their flags in GIO0._CRS.
GIO0_DIRECT = [(836, False, True), (758, False, True), (760, False, True), (285, False, True), (828, False, True),
               (832, False, True), (842, True, True), (751, False, True), (4151, False, True), (750, False, False),
               (658, False, True), (4157, False, True), (4147, True, True)]


def dsdt_input():
    gio0_lines = [aml.extended_interrupt(240, 240, 240, 240)]
    gio0_lines += [aml.extended_interrupt(gsiv, level=level, active_high=high, shared=False)
                   for gsiv, level, high in GIO0_DIRECT]
    # The rows of Linux's geni_i2c_clk_map for a 19.2 MHz source, and the
    # 400 kHz rows of IC20 and I2C1 as the design gives them.
    ic20_rows = [(19200, 100, 7, 26, 10, 11), (19200, 400, 2, 24, 5, 12), (19200, 1000, 1, 18, 3, 9)]
    i2c1_rows = [(19200, 400, 2, 22, 3, 10)]
    return aml.table('DSDT', aml.scope(
        '\\_SB',
        aml.device('GIO0', _hid('QCOM0F0C'), _cid('QCOMFFEB'),
                   _crs(aml.fixed_memory32(0xF100000, 0xF00000), *gio0_lines)),
        aml.device('IC20', _hid('QCOM0F10'), _cid('QCOMFFEA'), _clkd(*ic20_rows),
                   _crs(aml.fixed_memory32(0x88C000, 0x4000), aml.extended_interrupt(617, shared=False))),
        aml.device('I2C1', _hid('QCOM0F10'), _cid('QCOMFFEA'), _clkd(*i2c1_rows),
                   _crs(aml.fixed_memory32(0xB80000, 0x4000), aml.extended_interrupt(4188, shared=False))),
        # Seven integers in one package, and rows of six, are no table of
        # seven-integer rows.
        aml.device('IC11', _hid('QCOM0F10'), aml.name('CLKD', aml.package(*[aml.integer(1)] * 7)),
                   _crs(aml.fixed_memory32(0xA88000, 0x4000), aml.extended_interrupt(387, shared=False))),
        aml.device('I2C6', _hid('QCOM0F10'), _crs(aml.fixed_memory32(0xB94000, 0x4000))),
        aml.device('IC21', _hid('QCOM0F10'),
                   aml.name('CLKD', aml.package(aml.package(*[aml.integer(v) for v in (19200, 400, 2, 24, 5, 12)]))),
                   _crs(aml.fixed_memory32(0x890000, 0x4000))),
        aml.device('ECKB', _hid('QTEC0001'), _cid('PNP0C50'), aml.name('_UID', aml.integer(3)), _dsm(aml.ONE),
                   _crs(aml.i2c_serial_bus('\\_SB.IC20', 0x15, 400000),
                        aml.gpio_int('\\_SB.GIO0', 0x2C0, level=True, active_high=False, wake=True, pull=1))),
        aml.device('TCPD', _hid('ASUF1209'), _cid('PNP0C50'), _dsm(aml.ONE),
                   _crs(aml.i2c_serial_bus('\\_SB.I2C1', 0x15, 400000),
                        aml.gpio_int('\\_SB.GIO0', 0x380, level=True, active_high=False, wake=True, pull=1))),
        aml.device('ECAP', _hid('QTEC0003'), _cid('PNP0C50'), _dsm(aml.ONE),
                   _crs(aml.i2c_serial_bus('\\_SB.IC11', 0x17, 400000),
                        aml.gpio_int('\\_SB.GIO0', 0x3C0, active_high=False, wake=True, pull=1))),
        aml.device('USB3', _hid('QCOM0FEE'), _cid('PNP0D15'),
                   _crs(aml.fixed_memory32(0xA400000, 0xFFFFF), aml.gpio_io('\\_SB.GIO0', 8),
                        aml.gpio_io('\\_SB.GIO0', 184))),
        # A GpioInt pin named relative to the device, and a UART
        # connection, which never makes a device wait.
        aml.device('UART', _hid('VALI0C01'),
                   _crs(aml.gpio_int('^GIO0', 0x340, active_high=False),
                        aml.uart_serial_bus('\\_SB.GIO0', 115200))),
        # A plain pin, which has no line of its own.
        aml.device('PLNP', _hid('VALI0C02'), _crs(aml.gpio_int('\\_SB.GIO0', 0x33, level=True, active_high=False))),
        # A controller that is no object: the device waits for good.
        aml.device('WAIT', _hid('VALI0C03'), _cid('PNP0C50'), _dsm(aml.ONE),
                   _crs(aml.i2c_serial_bus('\\_SB.I2CX', 0x2A, 100000, ten_bit=True))),
        aml.device('DSMF', _hid('VALI0C04'), _cid('PNP0C50'),
                   aml.method('_DSM', 4, aml.return_(aml.reference('\\MISS')))),
        aml.device('DSMB', _hid('ACPI0C50'), _dsm(aml.integer(0x12345))),
        aml.device('NODS', _hid('ACPI0C50')),
        # A full table: eight rows and the row of zeroes, which is no table
        # that is too long.
        aml.device('I2C8', _hid('QCOM0F10'), _clkd(*([(19200, 400, 2, 24, 5, 12)] * 8)),
                   _crs(aml.fixed_memory32(0xA90000, 0x4000))),
        # A CLKD method that reads a name the DSDT never defines: ACPICA
        # would log an error if the walk ran it.
        aml.device('I2C9', _hid('QCOM0F10'), aml.method('CLKD', 0, aml.return_(aml.reference('\\NOCK'))),
                   _crs(aml.fixed_memory32(0xA80000, 0x4000))),
        # A _UID method that returns nothing, which the walk must not read as
        # an object (it read I2C9's CLKD for that before 2026-12-21).
        aml.device('NUID', _hid('VALI0C0A'), aml.method('_UID', 0)),
        # Two devices on one GpioInt pin: neither gets a line, and neither
        # waits for it.
        aml.device('SHA1', _hid('VALI0C05'), _crs(aml.gpio_int('\\_SB.GIO0', 0x100, active_high=False))),
        aml.device('SHA2', _hid('VALI0C06'), _crs(aml.gpio_int('\\_SB.GIO0', 0x100, active_high=False)))))


def dsdt_shared_pins():
    """GIO0 and devices that name one GpioInt pin more than once. RPT1 names
    pin 0x2c0 twice in its own _CRS and no other device names it. SHB1 names
    pin 0x380 twice and SHB2 names it once."""
    gio0_lines = [aml.extended_interrupt(240, 240, 240, 240)]
    gio0_lines += [aml.extended_interrupt(gsiv, level=level, active_high=high, shared=False)
                   for gsiv, level, high in GIO0_DIRECT]
    return aml.table('DSDT', aml.scope(
        '\\_SB',
        aml.device('GIO0', _hid('QCOM0F0C'), _cid('QCOMFFEB'),
                   _crs(aml.fixed_memory32(0xF100000, 0xF00000), *gio0_lines)),
        aml.device('RPT1', _hid('VALI0C07'), _crs(aml.gpio_int('\\_SB.GIO0', 0x2C0, active_high=False),
                                                  aml.gpio_int('\\_SB.GIO0', 0x2C0, active_high=False))),
        aml.device('SHB1', _hid('VALI0C08'), _crs(aml.gpio_int('\\_SB.GIO0', 0x380, active_high=False),
                                                  aml.gpio_int('\\_SB.GIO0', 0x380, active_high=False))),
        aml.device('SHB2', _hid('VALI0C09'), _crs(aml.gpio_int('\\_SB.GIO0', 0x380, active_high=False)))))


def dsdt_pci_node():
    """A PCI root whose function 0:21.1 has an ACPI node, I2C1, with a HID over I2C
    device behind it. Another device waits for a controller that nobody enables."""
    return aml.table('DSDT', aml.scope(
        '\\_SB',
        aml.device('PCI0', _hid('PNP0A08'), aml.name('_BBN', aml.ZERO), _crs(aml.word_bus_numbers(0, 255)),
                   aml.device('I2C1', aml.name('_ADR', aml.integer(0x00150001)),
                              aml.device('TPD0', _hid('VALI0C20'),
                                         _crs(aml.i2c_serial_bus('\\_SB.PCI0.I2C1', 0x2C, 400000)))),
                   aml.device('I2C2', aml.name('_ADR', aml.integer(0x00150002)),
                              aml.device('TPD1', _hid('VALI0C21'),
                                         _crs(aml.i2c_serial_bus('\\_SB.PCI0.I2C2', 0x2C, 400000)))))))


def dsdt_still_waiting():
    """Devices behind the ACPI nodes of two PCI functions, I2C1 and I2C2, and a GPIO
    controller that no driver enables. TPD0 is the touchpad of a PC whose interrupt is a
    GPIO pin. MANY waits for all three and names the GPIO controller for two pins. RELD
    waits for I2C1 alone, and OTHR for I2C2 alone. BOTH names one path as an I2C and as a
    GPIO controller. SHA1 waits for I2C2, and its pin is refused as SHA2 names it too."""
    def i2c(number, address):
        return aml.i2c_serial_bus('\\_SB.PCI0.I2C%d' % number, address, 400000)

    def pin(number):
        return aml.gpio_int('\\_SB.PCI0.GPI0', number, level=True, active_high=False)

    return aml.table('DSDT', aml.scope(
        '\\_SB',
        aml.device('PCI0', _hid('PNP0A08'), aml.name('_BBN', aml.ZERO), _crs(aml.word_bus_numbers(0, 255)),
                   aml.device('GPI0', _hid('INT3450'), _crs(aml.fixed_memory32(0xFD6B0000, 0x10000))),
                   aml.device('I2C1', aml.name('_ADR', aml.integer(0x00150001)),
                              aml.device('TPD0', _hid('VALI0C20'), _crs(i2c(1, 0x2C), pin(0x15))),
                              aml.device('RELD', _hid('VALI0C22'), _crs(i2c(1, 0x2D))),
                              aml.device('MANY', _hid('VALI0C23'), _crs(i2c(1, 0x2E), i2c(2, 0x2E), pin(0x16),
                                                                       pin(0x17))),
                              aml.device('BOTH', _hid('VALI0C25'),
                                         _crs(i2c(1, 0x2F), aml.i2c_serial_bus('\\_SB.PCI0.GPI0', 0x30, 400000),
                                              pin(0x18)))),
                   aml.device('I2C2', aml.name('_ADR', aml.integer(0x00150002)),
                              aml.device('OTHR', _hid('VALI0C21'), _crs(i2c(2, 0x2C))),
                              aml.device('SHA1', _hid('VALI0C26'), _crs(i2c(2, 0x2D), pin(0x20))),
                              aml.device('SHA2', _hid('VALI0C27'), _crs(pin(0x20)))))))


def dsdt_two_i2c():
    """A device that names GIO0 and two I2C controllers."""
    gio0_lines = [aml.extended_interrupt(240, 240, 240, 240)]
    gio0_lines += [aml.extended_interrupt(gsiv, level=level, active_high=high, shared=False)
                   for gsiv, level, high in GIO0_DIRECT]
    return aml.table('DSDT', aml.scope(
        '\\_SB',
        aml.device('GIO0', _hid('QCOM0F0C'), _cid('QCOMFFEB'),
                   _crs(aml.fixed_memory32(0xF100000, 0xF00000), *gio0_lines)),
        aml.device('IC20', _hid('QCOM0F10'), _crs(aml.fixed_memory32(0x88C000, 0x4000))),
        aml.device('IC11', _hid('QCOM0F10'), _crs(aml.fixed_memory32(0xA88000, 0x4000))),
        aml.device('DUAL', _hid('VALI0C24'),
                   _crs(aml.i2c_serial_bus('\\_SB.IC20', 0x15, 400000), aml.i2c_serial_bus('\\_SB.IC11', 0x15, 400000),
                        aml.gpio_int('\\_SB.GIO0', 0x2C0, active_high=False)))))


def dsdt_many_waits():
    """23 devices that wait for an I2C controller that is no object. The
    names of 19 of them take 95 of the 100 characters the screen line has for
    names. PRNT.KID0 does not fit any more, and the short names after it
    would."""
    def waiting(name):
        return aml.device(name, _hid('VALI0D01'), _crs(aml.i2c_serial_bus('\\_SB.NONE', 0x10, 100000)))

    return aml.table('DSDT', aml.scope(
        '\\_SB', *[waiting('W%03d' % i) for i in range(19)],
        aml.device('PRNT', _hid('VALI0D02'), waiting('KID0')),
        *[waiting('W%03d' % i) for i in range(19, 22)]))


def _lines(run, prefix):
    return [line for line in run.text.splitlines() if line.startswith(prefix)]


def _connections(run, path):
    """The connections answers of one device: (device fields, {index: fields})."""
    lines = run.text.splitlines()
    start = lines.index(next(line for line in lines if line.startswith('conn-device %s ' % path)))
    device = lines[start].split(' ')
    answers = {}
    for line in lines[start + 1:]:
        if not line.startswith('conn '):
            break
        parts = line.split(' ')
        answers[int(parts[1])] = parts[2:]
    return device[2:], answers


def check_input_publish(run):
    assert run.starts['bus'] == (0, 0), run.starts
    published = run.published()
    waiting = {'ECKB', 'TCPD', 'ECAP', 'UART', 'PLNP', 'WAIT'}
    allowed = sorted(int(line.split('=')[1]) for line in _lines(run, 'allow id='))
    expected = sorted(entry['id'] for name, entry in published.items() if name[len(SB):] not in waiting)
    assert allowed == expected, (allowed, expected)
    # The screen gets one line with the count and the names in walk order,
    # the serial port one line per device with the controllers it still
    # needs. GpioIo, SPI and UART never wait.
    assert run.log(r'wait', level=1) == [
        'acpi: 6 devices wait for controllers: ECKB TCPD ECAP UART PLNP WAIT'], run.log(r'wait')
    assert run.log(r'^acpi: wait \\', level=0) == [
        'acpi: wait \\_SB_.ECKB for IC20,GIO0', 'acpi: wait \\_SB_.TCPD for I2C1,GIO0',
        'acpi: wait \\_SB_.ECAP for IC11,GIO0', 'acpi: wait \\_SB_.UART for GIO0',
        'acpi: wait \\_SB_.PLNP for GIO0', 'acpi: wait \\_SB_.WAIT for \\_SB.I2CX'], run.log(r'wait')
    assert run.log(r'^acpi: binding enabled for %u devices, ' % len(expected), level=1)
    # The controller path is resolved from a relative path, and one that
    # names no object is a trace line.
    assert run.log(r'^acpi: \\_SB_\.WAIT names the controller \\_SB\.I2CX, which is no object', level=0)
    assert not run.log(r'names the controller \^GIO0'), run.log(r'names the controller')
    # The walk runs no _DSM and no CLKD (the drivers evaluate them): no line
    # names either, and the _DSM of DSMF and the CLKD of I2C9, which read
    # names the DSDT never defines, never ran.
    assert not run.log(r'_DSM|CLKD|MISS|NOCK'), run.log(r'_DSM|CLKD|MISS|NOCK')
    # The shared pin: one line, no route asked, both devices bound.
    assert run.log(r'^acpi: gpio-int', level=1) == [
        'acpi: gpio-int \\_SB_.GIO0 pin 0x100 is named 2 times, by \\_SB_.SHA1 and \\_SB_.SHA2, no device gets '
        'a line for it'], run.log(r'gpio-int')

    device, answers = _connections(run, SB + 'ECKB')
    assert device == ['0', 'count=2', 'lines=0'], device
    assert answers[0] == ['0', 'kind=%d' % KIND_I2C, 'flags=0', 'pins=0+0', 'pull=0', 'address=0x15',
                          'speed=400000', 'irq=-', 'controller=\\_SB_.IC20', 'id=-', 'driver=-'], answers[0]
    assert answers[1] == ['0', 'kind=%d' % KIND_GPIO_INT, 'flags=%#x' % (GPIO_LEVEL | GPIO_LOW | GPIO_WAKE),
                          'pins=0x2c0+1', 'pull=1', 'address=0', 'speed=0', 'irq=-', 'controller=\\_SB_.GIO0',
                          'id=-', 'driver=-'], answers[1]
    assert answers[2] == [str(ENOENT)], answers
    # Version 2 is the only one deviced answers.
    assert _lines(run, 'conn-bad-version') == ['conn-bad-version %d' % EINVALPARAMS] * 6, _lines(run, 'conn-bad')
    assert _lines(run, 'conn-old-version') == ['conn-old-version %d' % EINVALPARAMS] * 6, _lines(run, 'conn-old')
    device, _ = _connections(run, SB + 'IC20')
    assert device == ['0', 'count=0', 'lines=1'], device
    device, _ = _connections(run, SB + 'DSMF')
    assert device == ['0', 'count=0', 'lines=0'], device
    device, answers = _connections(run, SB + 'USB3')
    assert answers[0][1:4] == ['kind=%d' % KIND_GPIO_IO, 'flags=0', 'pins=0x8+1'], answers
    device, answers = _connections(run, SB + 'WAIT')
    assert answers[0] == ['0', 'kind=%d' % KIND_I2C, 'flags=0x20', 'pins=0+0', 'pull=0', 'address=0x2a',
                          'speed=100000', 'irq=-', 'controller=-', 'id=-', 'driver=-'], answers[0]


def _route_lines(run):
    return run.log(r'^acpi: \\_SB_\.[A-Z0-9]{4} (gpio-int|has its)')


def check_input_route(run):
    published = run.published()
    # A controller must be prepared, and can't be stopped while it is one.
    assert _lines(run, 'enable-early') == ['enable-early %d' % EBUSY] * 2, _lines(run, 'enable-early')
    assert _lines(run, 'stop-controller') == ['stop-controller %d' % EBUSY] * 2, _lines(run, 'stop-controller')
    assert _lines(run, 'enable ') == ['enable \\_SB_.GIO0 0', 'enable \\_SB_.IC20 0'], _lines(run, 'enable ')
    # GIO0 first. Each GpioInt pin is asked for once, with its flags.
    assert _lines(run, 'route ') == [
        'route \\_SB_.GIO0 pin=0x2c0 flags=0x13 0 resource=11',
        'route \\_SB_.GIO0 pin=0x380 flags=0x13 0 resource=14',
        'route \\_SB_.GIO0 pin=0x3c0 flags=0x12 0 resource=15',
        'route \\_SB_.GIO0 pin=0x340 flags=0x2 0 resource=13',
        'route \\_SB_.GIO0 pin=0x33 flags=0x3 %d resource=0' % ENOTSUPPORTED], _lines(run, 'route ')
    # The waiting devices get a screen line with their line, the others a
    # serial line as they go to their driver. Then IC20 releases ECKB.
    assert run.log(r'^acpi: \\_SB_\.(ECKB|TCPD|ECAP) gpio-int', level=1) == [
        'acpi: \\_SB_.ECKB gpio-int GIO0 pin 0x2c0 is GSIV 751 edge high, waits for i2c IC20',
        'acpi: \\_SB_.TCPD gpio-int GIO0 pin 0x380 is GSIV 658 edge high, waits for i2c I2C1',
        'acpi: \\_SB_.ECAP gpio-int GIO0 pin 0x3c0 is GSIV 4157 edge high, waits for i2c IC11'], _route_lines(run)
    assert run.log(r'^acpi: \\_SB_\.(UART|PLNP|ECKB) (gpio-int|has)', level=0) == [
        'acpi: \\_SB_.UART gpio-int GIO0 pin 0x340 is GSIV 750 edge high, binding its driver',
        'acpi: \\_SB_.PLNP gpio-int GIO0 pin 0x33 has no line (%d), binding its driver' % ENOTSUPPORTED], \
        _route_lines(run)
    # ECKB had a line on the screen, so its release goes there too.
    assert run.log(r'^acpi: \\_SB_\.ECKB has', level=1) == [
        'acpi: \\_SB_.ECKB has its controllers, binding its driver'], _route_lines(run)
    assert len(_route_lines(run)) == 6, _route_lines(run)
    # Nothing repeats while a device waits: the second enable logs no line
    # for TCPD and ECAP.
    assert len(run.log(r'waits for', level=1)) == 3, run.log(r'waits for')
    binds = [int(line.split('=')[1]) for line in _lines(run, 'bind id=')]
    assert binds == [published[SB + name]['id'] for name in ('UART', 'PLNP', 'ECKB')], binds

    # ECKB's driver now sees both controllers and its interrupt line 0.
    device, answers = _connections(run, SB + 'ECKB')
    gio0, ic20 = published[SB + 'GIO0']['id'], published[SB + 'IC20']['id']
    assert answers[0][-3:] == ['controller=\\_SB_.IC20', 'id=%d' % ic20, 'driver=0x500'], answers[0]
    assert answers[1][-4:] == ['irq=0', 'controller=\\_SB_.GIO0', 'id=%d' % gio0, 'driver=0x500'], answers[1]
    device, answers = _connections(run, SB + 'PLNP')
    assert answers[0][7] == 'irq=-', answers[0]

    # The routed line is an edge line, active high (I10 as changed on
    # 2026-12-14). The pin is connected as a falling-edge pin: active low and
    # wake, without the level bit. The reservation connects it before the
    # attach, the release disconnects it.
    query = run.requests[SB + 'ECKB']['query']
    assert query[0] == ['0', 'kind=2', 'controller=0x51', 'line=751', 'pin=-1',
                        'flags=%#x' % (PRESENT | FIXED)], query[0]
    assert query[1][0] == str(ENOTSUPPORTED), query
    lines = run.text.splitlines()
    connect = lines.index('connect \\_SB_.GIO0 pin=0x2c0 flags=0x12 line=751')
    assert lines[connect + 1].startswith('attach ') and 'line=751 flags=0x11' in lines[connect + 1], lines[connect + 1]
    assert lines.count('connect \\_SB_.GIO0 pin=0x2c0 flags=0x12 line=751') == \
        lines.count('disconnect \\_SB_.GIO0 pin=0x2c0 0'), lines
    assert run.requests[SB + 'ECKB']['control']['reserve'] == '0', run.requests[SB + 'ECKB']['control']
    # PLNP's pin has no line, so its index answers nothing.
    assert run.requests[SB + 'PLNP']['query'][0][0] == str(ENOTSUPPORTED), run.requests[SB + 'PLNP']


def check_input_past_end(run):
    assert run.log(r'^acpi: \\_SB_\.ECKB gpio-int', level=1) == [
        'acpi: \\_SB_.ECKB gpio-int GIO0 pin 0x2c0 has no line (%d), waits for i2c IC20' % EPROTOCOL], \
        _route_lines(run)


ROUTE_OPTIONS = ['enable=\\_SB_.GIO0:1', 'enable=\\_SB_.IC20:8', 'connections=\\_SB_.ECKB',
                 'connections=\\_SB_.PLNP', 'request=\\_SB_.ECKB', 'request=\\_SB_.PLNP', 'refuse-low']

def check_input_windows(run):
    """The register window of the driver's manifest (stage N4, decision 2):
    registered at the first resources request and handed over after the
    range of _CRS, reused by the next requests, removed when the driver stops
    the device and registered again by the next resources request."""
    requests = run.requests[SB + 'GIO0']['resources']
    assert len(requests) == 6, requests
    first = requests[0]
    assert first[:3] == ['0', 'count=2', 'parent=0'], first
    assert first[3].startswith('memory:0xf100000+0xf00000:') and first[4].startswith('memory:0xb220000+0x2000:'), first
    assert requests[1] == first and requests[2] == first, requests
    lines = run.text.splitlines()
    assert lines.count('io memory base=0xb220000 length=0x2000 id=%s' % first[4].split(':')[2]) == 1, lines
    assert _lines(run, 'stop ') == ['stop 0'], _lines(run, 'stop ')
    assert lines.index('io destroy id=%s' % first[4].split(':')[2]) > lines.index('stop 0') - 2, lines
    # After the stop, the next request registers it again.
    assert requests[3][1] == 'count=2' and requests[3][4] != first[4], requests


def check_input_window_refused(run):
    """A window the kernel refuses (here as over another registration,
    OS_EEXISTS) fails the resources request. Every request tries again, and
    only the first refusal is logged."""
    requests = run.requests[SB + 'GIO0']['resources']
    assert requests == [[str(EEXISTS)]] * 3, requests
    assert run.log(r'register window', level=3) == [
        'acpi: the register window 0xb220000+0x2000 of the driver of \\_SB_.GIO0 was refused (%d), later '
        'refusals are not logged' % EEXISTS], run.log(r'window')


def check_input_route_timeout(run):
    """A route request that times out is no refusal: the route stays not
    asked, the device keeps waiting with one line, and the next enable asks
    again."""
    routes = [line for line in _lines(run, 'route ') if 'pin=0x2c0' in line]
    assert routes == ['route \\_SB_.GIO0 pin=0x2c0 flags=0x13 %d resource=11' % ETIMEOUT,
                      'route \\_SB_.GIO0 pin=0x2c0 flags=0x13 0 resource=11'], routes
    assert run.log(r'^acpi: \\_SB_\.ECKB', level=1) == [
        'acpi: \\_SB_.ECKB gpio-int GIO0 pin 0x2c0 got no answer (%d), asked again at the next enable, waits for '
        'i2c IC20' % ETIMEOUT,
        'acpi: \\_SB_.ECKB gpio-int GIO0 pin 0x2c0 is GSIV 751 edge high, binding its driver'], run.log(r'ECKB')
    published = run.published()
    assert published[SB + 'ECKB']['id'] in [int(line.split('=')[1]) for line in _lines(run, 'bind id=')]


def check_input_reconnect(run):
    """A disconnect that fails leaves the pin unknown. The next reservation
    disconnects it again, then connects it, so the controller counts the pin
    once."""
    pins = [line for line in run.text.splitlines() if 'pin=0x2c0' in line and line.split(' ')[0] in
            ('connect', 'disconnect')]
    assert pins[:4] == ['connect \\_SB_.GIO0 pin=0x2c0 flags=0x12 line=751',
                        'disconnect \\_SB_.GIO0 pin=0x2c0 %d' % ETIMEOUT,
                        'disconnect \\_SB_.GIO0 pin=0x2c0 0',
                        'connect \\_SB_.GIO0 pin=0x2c0 flags=0x12 line=751'], pins
    assert len([p for p in pins if p.startswith('connect')]) == len([p for p in pins if p.endswith(' 0')]), pins
    assert len(run.log(r'could not be disconnected', level=3)) == 1, run.log(r'disconnected')


ROUTE_NOT_ASKED, ROUTE_ROUTED, ROUTE_REFUSED = 0, 1, 2


def check_shared_pins(run):
    """A device's own repeats of a pin are one pin: its first route is routed
    and the later one is refused with OS_EEXISTS, without a log line. A pin
    that two devices name is refused on every route, the repeats included,
    with one line that names both devices."""
    states = ['route-state %s%s %d state=%d status=%d' % (SB, name, index, state, status)
              for name, index, state, status in (
                  ('RPT1', 0, ROUTE_NOT_ASKED, OK), ('RPT1', 1, ROUTE_REFUSED, EEXISTS),
                  ('SHB1', 0, ROUTE_REFUSED, EEXISTS), ('SHB1', 1, ROUTE_REFUSED, EEXISTS),
                  ('SHB2', 0, ROUTE_REFUSED, EEXISTS),
                  ('RPT1', 0, ROUTE_ROUTED, OK), ('RPT1', 1, ROUTE_REFUSED, EEXISTS))]
    assert _lines(run, 'route-state ') == states, _lines(run, 'route-state ')
    assert run.log(r'is named') == [
        'acpi: gpio-int \\_SB_.GIO0 pin 0x380 is named 3 times, by \\_SB_.SHB1 and \\_SB_.SHB2, no device gets '
        'a line for it'], run.log(r'is named')
    assert run.log(r'is named', level=1) == run.log(r'is named'), run.log(r'is named')
    # SHB1 and SHB2 wait for nothing. RPT1 waits for the route of its first
    # pin, which is asked for once, and is bound with its line.
    published = run.published()
    allowed = [int(line.split('=')[1]) for line in _lines(run, 'allow id=')]
    assert published[SB + 'SHB1']['id'] in allowed and published[SB + 'SHB2']['id'] in allowed, allowed
    assert published[SB + 'RPT1']['id'] not in allowed, allowed
    assert _lines(run, 'route ') == ['route \\_SB_.GIO0 pin=0x2c0 flags=0x2 0 resource=11'], _lines(run, 'route ')
    assert run.log(r'^acpi: \\_SB_\.RPT1 ', level=0) == [
        'acpi: \\_SB_.RPT1 gpio-int GIO0 pin 0x2c0 is GSIV 751 edge high, binding its driver'], run.log(r'RPT1')
    binds = [int(line.split('=')[1]) for line in _lines(run, 'bind id=')]
    assert binds == [published[SB + 'RPT1']['id']], binds
    # The first connection is interrupt line 0, the repeat has none.
    _, answers = _connections(run, SB + 'RPT1')
    assert answers[0][7] == 'irq=0' and answers[1][7] == 'irq=-', answers


PCI_NODE = SB + 'PCI0.I2C1'


def check_pci_node(run):
    lines = run.text.splitlines()
    published = run.published()
    touchpad = published[PCI_NODE + '.TPD0']['id']
    assert set(published) == {PCI_NODE + '.TPD0', SB + 'PCI0.I2C2.TPD1'}, published
    assert _lines(run, 'allow id=') == [], _lines(run, 'allow id=')
    # The device is bound once, after the enable and after the bus enabled binding.
    assert _lines(run, 'bind id=') == ['bind id=%d' % touchpad], _lines(run, 'bind id=')
    bind = lines.index('bind id=%d' % touchpad)
    assert bind > lines.index('pci-enable ' + PCI_NODE) and bind > lines.index('enable-binding'), lines
    assert run.log(r'binding its driver') == [
        'acpi: %s.TPD0 has its controllers, binding its driver' % PCI_NODE], run.log(r'binding its driver')
    _, answers = _connections(run, PCI_NODE + '.TPD0')
    assert answers[0][-3:] == ['controller=' + PCI_NODE, 'id=%d' % 0x900, 'driver=0x500'], answers[0]


def _still_lines(run):
    return run.log(r' still waits for ')


STILL_I2C1 = ['acpi: %s.TPD0 still waits for gpio PCI0.GPI0' % PCI_NODE,
              'acpi: %s.MANY still waits for i2c PCI0.I2C2, gpio PCI0.GPI0' % PCI_NODE,
              'acpi: %s.BOTH still waits for i2c PCI0.GPI0, gpio PCI0.GPI0' % PCI_NODE]


def check_still_waiting(run):
    """A device that still waits after one of its controllers came gets one line with all that
    is missing, also when the controller came before the bus decided who waits. A device
    that was released and one that waits for another controller get none."""
    assert _still_lines(run) == STILL_I2C1, _still_lines(run)
    # The screen shows debug lines and up.
    assert run.log(r' still waits for ', level=1) == STILL_I2C1, _still_lines(run)
    published = run.published()
    assert _lines(run, 'bind id=') == ['bind id=%d' % published[PCI_NODE + '.RELD']['id']], _lines(run, 'bind id=')


def check_still_waiting_first(run):
    """The driver of the PCI function was faster than the bus. RELD never waits then, and the
    devices that wait for another controller get their line all the same."""
    lines = run.text.splitlines()
    assert lines.index('pci-enable ' + PCI_NODE) < lines.index('start bus 0 0'), lines
    assert run.log(r' still waits for ', level=1) == STILL_I2C1, _still_lines(run)
    published = run.published()
    assert 'allow id=%d' % published[PCI_NODE + '.RELD']['id'] in lines, lines
    assert not run.log(r'binding its driver'), run.log(r'binding its driver')


def check_still_waiting_twice(run):
    """The second controller changes only what waits for it. TPD0 gets no second line, and
    the release line of a device keeps its level."""
    assert _still_lines(run) == STILL_I2C1 + ['acpi: %s.MANY still waits for gpio PCI0.GPI0' % PCI_NODE], \
        _still_lines(run)
    assert run.log(r'binding its driver', level=0) == [
        'acpi: %s.RELD has its controllers, binding its driver' % PCI_NODE,
        'acpi: %sPCI0.I2C2.OTHR has its controllers, binding its driver' % SB,
        'acpi: %sPCI0.I2C2.SHA1 has its controllers, binding its driver' % SB], run.log(r'binding its driver')


def check_still_waiting_none(run):
    """No controller of these devices came, or the line of the route names the one that is
    missing."""
    assert not _still_lines(run), _still_lines(run)


def check_input_i2c_first(run):
    """The three devices of the Zenbook that name two controllers, with the I2C controllers
    first: one line each, which is the most a boot can have."""
    assert _still_lines(run) == ['acpi: \\_SB_.%s still waits for gpio GIO0' % name
                                 for name in ('ECKB', 'TCPD', 'ECAP')], _still_lines(run)
    # GIO0 comes last. The release is on the screen as well, so the screen does not end on a
    # line that is not true any more. UART and PLNP had no line there.
    assert run.log(r'binding its driver', level=1) == [
        'acpi: \\_SB_.ECKB gpio-int GIO0 pin 0x2c0 is GSIV 751 edge high, binding its driver',
        'acpi: \\_SB_.TCPD gpio-int GIO0 pin 0x380 is GSIV 658 edge high, binding its driver',
        'acpi: \\_SB_.ECAP gpio-int GIO0 pin 0x3c0 is GSIV 4157 edge high, binding its driver'], \
        run.log(r'binding its driver')


def check_two_i2c(run):
    """The line of the route names one of two missing controllers, so both get a line."""
    assert run.log(r'DUAL', level=1)[-2:] == [
        'acpi: \\_SB_.DUAL gpio-int GIO0 pin 0x2c0 is GSIV 751 edge high, waits for i2c IC20',
        'acpi: \\_SB_.DUAL still waits for i2c IC20, i2c IC11'], run.log(r'DUAL')


WINDOW = 'windows=\\_SB_.GIO0:0xb220000:0x2000'

def check_many_waits(run):
    names = ['W%03d' % i for i in range(19)]
    left = ['PRNT.KID0', 'W019', 'W020', 'W021']
    # Once a name does not fit, it and every later one are only counted.
    assert run.log(r'for controllers', level=1) == [
        'acpi: 23 devices wait for controllers: %s +4' % ' '.join(names)], run.log(r'for controllers')
    # The serial port names them all.
    assert run.log(r'^acpi: wait \\', level=0) == [
        'acpi: wait %s%s for \\_SB.NONE' % (SB, name) for name in names + left], run.log(r'^acpi: wait ')


SCENARIOS = [
    ('many-waits', dsdt_many_waits, [], check_many_waits),
    ('input-publish', dsdt_input, ['connections=' + SB + name for name in ('ECKB', 'IC20', 'I2C1', 'DSMF', 'USB3',
                                                                          'WAIT')], check_input_publish),
    ('input-route', dsdt_input, ROUTE_OPTIONS, check_input_route),
    ('pci-node', dsdt_pci_node, ['pci-enable=' + SB + 'PCI0.I2C1', 'connections=' + SB + 'PCI0.I2C1.TPD0'],
     check_pci_node),
    ('pci-node-early', dsdt_pci_node, ['pci-early=' + SB + 'PCI0.I2C1', 'connections=' + SB + 'PCI0.I2C1.TPD0'],
     check_pci_node),
    ('still-waiting', dsdt_still_waiting, ['pci-enable=' + SB + 'PCI0.I2C1'], check_still_waiting),
    ('still-waiting-early', dsdt_still_waiting, ['pci-early=' + SB + 'PCI0.I2C1'], check_still_waiting),
    ('still-waiting-first', dsdt_still_waiting, ['pci-first=' + SB + 'PCI0.I2C1'], check_still_waiting_first),
    ('still-waiting-twice', dsdt_still_waiting, ['pci-enable=' + SB + 'PCI0.I2C1', 'pci-enable=' + SB + 'PCI0.I2C2'],
     check_still_waiting_twice),
    ('still-waiting-none', dsdt_still_waiting, [], check_still_waiting_none),
    ('still-waiting-route', dsdt_input, ['enable=\\_SB_.GIO0:1'], check_still_waiting_none),
    ('input-i2c-first', dsdt_input, ['enable=\\_SB_.%s:8' % name for name in ('IC20', 'I2C1', 'IC11')] +
     ['enable=\\_SB_.GIO0:1'],
     check_input_i2c_first),
    ('two-i2c', dsdt_two_i2c, ['enable=\\_SB_.GIO0:1'], check_two_i2c),
    ('input-past-end', dsdt_input, ['enable=\\_SB_.GIO0:1', 'route-past-end'], check_input_past_end),
    ('input-windows', dsdt_input, [WINDOW, 'request=\\_SB_.GIO0', 'stop=\\_SB_.GIO0', 'request=\\_SB_.GIO0',
                                   'refuse-low'], check_input_windows),
    ('input-window-refused', dsdt_input, [WINDOW, 'io-refuse=0xb220000:%d' % EEXISTS, 'request=\\_SB_.GIO0',
                                          'refuse-low'], check_input_window_refused),
    ('input-route-timeout', dsdt_input, ['enable=\\_SB_.GIO0:1', 'route-timeout=0x2c0', 'enable=\\_SB_.IC20:8'],
     check_input_route_timeout),
    ('input-reconnect', dsdt_input, ROUTE_OPTIONS + ['disconnect-fails-once'], check_input_reconnect),
    ('input-route-twice', dsdt_input, ROUTE_OPTIONS + ['jobs-twice'], check_input_route),
    ('shared-pins', dsdt_shared_pins, ['routes=' + SB + name for name in ('RPT1', 'SHB1', 'SHB2')] +
     ['enable=\\_SB_.GIO0:1', 'routes=' + SB + 'RPT1', 'connections=' + SB + 'RPT1'], check_shared_pins),
]

# (source, text, replacement, reason), as MUTATIONS of acpi_bus_test.py.
# The end of the walk's visit of one device, and a read of one object of the
# device put back in front of it.
WALK_END = ('        node->Reason = "console";\n    }\n    return AE_OK;\n}')
_READ_BACK = ('    {\n        ACPI_BUFFER        read;\n        enum __ObjectState state;\n\n'
              '        if (ACPI_SUCCESS(__Evaluate(handle, "%s", &read, &state))) {\n'
              '            ACPI_FREE(read.Pointer);\n        }\n    }\n    return AE_OK;')

MUTATIONS = [
    (BUS_CONNECTIONS, '    if (!AcpiBusBindingIsEnabled()) {\n        return;\n    }\n', '',
     'a device is bound before the DMA routes of the bus are registered'),
    (BUS, '                AcpiConnectionsReleaseWaiting("a controller");\n', '',
     'a controller that came during the publication releases nothing'),
    (BUS, '    return g_acpiBus.State == __AcpiBusPublished;', '    return 0;', 'the bus never releases a device'),
    (BUS_CONNECTIONS, '    return connection->Flags & ~DEVICE_CONNECTION_GPIO_LEVEL;',
     '    return connection->Flags;', 'a level-low pin is connected as a level pin'),
    (BUS_CONNECTIONS, '    return INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_FIXED;',
     '    return INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_FIXED | INTERRUPT_ACPICONFORM_TRIGGERMODE;',
     'a routed line is a level line'),
    (BUS_CONNECTIONS, '    if (status != OS_ENOTSUPPORTED && status != OS_EPROTOCOL) {', '    if (0) {',
     'a route that timed out is refused for good'),
    (BUS_CONNECTIONS, '    if (route->Line == AcpiRouteLineUnknown) {', '    if (0) {',
     'a pin whose disconnect failed is connected again without a disconnect'),
    (BUS_CONNECTIONS, '        route->Line = AcpiRouteLineUnknown;', '        route->Line = AcpiRouteLineIdle;',
     'a failed disconnect leaves the pin idle'),
    (BUS_CONNECTIONS, '            if (__DevicesNamingPin(pin) > 1) {', '            if (__DevicesNamingPin(pin) > 100) {',
     'a pin two devices name is not refused'),
    (BUS_CONNECTIONS, '        count += __RoutesNamingPin(device, pin) != 0;',
     '        count += __RoutesNamingPin(device, pin);', 'a device\'s own repeats of a pin count as sharing'),
    (BUS_CONNECTIONS, '        count += __RoutesNamingPin(device, pin) != 0;',
     '        count += __RoutesNamingPin(device, pin) == 1;',
     'a pin two devices name is not refused when one of them repeats it'),
    (BUS_CONNECTIONS, '            if (__NamedEarlier(device, j)) {', '            if (0) {',
     'the later repeat of a pin by one device is not refused'),
    (BUS_CONNECTIONS, '            if (device != owner && other == NULL) {', '            if (other == NULL) {',
     'the shared pin line names one device twice'),
    (BUS_DEVICE, '            if (device->WindowLog == AcpiBusWindowLogQuiet) {', '            if (1) {',
     'every refused window is logged'),
    (DEVICES, '    if (ACPI_SUCCESS(status) && buffer->Pointer == NULL) {', '    if (0) {',
     'a method that returns nothing is read as an object'),
    (BUS, '    AcpiConnectionsRefuseSharedPins();', '', 'shared pins are not looked for'),
    (BUS_CONNECTIONS, '    if (device->WaitLog == AcpiBusWaitLogScreen) {', '    if (0) {',
     'the release of a device whose wait was on the screen is not'),
    (BUS_LOG, '        if (left != 0 || written < 0 ||', '        if (written < 0 ||',
     'a short name is listed after one that did not fit'),
    (BUS_LOG, '    if (left != 0) {\n        DEBUG(', '    if (0) {\n        DEBUG(',
     'the names that do not fit are not counted'),
    (BUS_LOG, '        NOTICE("acpi: wait %s for %s", path, controllers);', '',
     'the serial port does not name what a device waits for'),
    (BUS_DEVICE, '    status = __RegisterWindows(device, principal, resources->RangeCount);\n    if (status != OS_EOK) {\n        return status;\n    }\n',
     '', 'the register windows of the manifest are not handed over'),
    (BUS_DEVICE, '    if (stage == DeviceStop) {\n        status = __RemoveWindows(device);',
     '    if (0) {\n        status = __RemoveWindows(device);', 'a stopped driver keeps its register windows'),
    (BUS_DEVICE, '    if (__WindowsMatch(device, &windows)) {', '    if (0) {',
     'every resources request registers the windows again'),
    (BUS_CONNECTIONS, '        return DmWaitingForController(connection->ControllerPath, DEVICE_CONTROLLER_I2C);',
     '        return 0;', 'an I2C device does not wait for its controller'),
    (BUS_CONNECTIONS, '    if (connection->Kind != AcpiConnectionGpioInterrupt) {\n        return 0;\n    }',
     '    if (connection->Kind == AcpiConnectionGpioIo) {\n        return 1;\n    }', 'a GpioIo pin makes USB3 wait'),
    (BUS_CONNECTIONS, '        if (controller == NULL || resource >= controller->Resources.InterruptCount) {',
     '        if (controller == NULL) {', 'a resource past the end of GIO0 is used'),
    (BUS_CONNECTIONS, '            answer->InterruptIndex = device->Node->Resources.InterruptCount + i;',
     '            answer->InterruptIndex = i + 1;', 'the routed line gets the wrong index'),
    (BUS_CONNECTIONS, '    if (request == OSIOCTLREQUEST_CONTROLLER_ENABLE && device->Stage == AcpiBusStageStopped) {',
     '    if (0) {', 'a controller is enabled before DevicePrepare'),
    (BUS_CONNECTIONS, '        if (changed) {\n', '        if (1) {\n', 'a waiting device logs again'),
    (BUS_CONNECTIONS, '            __LogStillWaiting(device, changed);\n', '', 'nothing says what a device still waits for'),
    (BUS_CONNECTIONS, '            __LogStillWaiting(device, changed);\n            device->WaitLog = AcpiBusWaitLogScreen;\n',
     '            __LogStillWaiting(device, changed);\n', 'the screen does not show that a device waits no more'),
    (BUS_CONNECTIONS, '        if (controllerCame) {', '        if (controllerCame || 1) {', 'every pass says what a device waits for'),
    (BUS_CONNECTIONS, '    device->WaitCount = waitCount;\n', '', 'each later pass repeats what a device waits for'),
    (BUS_CONNECTIONS, '    device->WaitCount = __CountWaitable(device);\n\n    DmDependencyLock();\n',
     '    DmDependencyLock();\n    device->WaitCount = __CountWaits(device);\n',
     'a controller that came before the waits were decided gives no line'),
    (BUS_CONNECTIONS, '        count += device->Routes[i].State == AcpiRouteNotAsked;', '        count++;',
     'a refused pin counts as a controller that came'),
    (BUS_CONNECTIONS, ' || __WaitNamedEarlier(device, i)) {', ') {', 'a controller is named for each of its pins'),
    (BUS_CONNECTIONS, "connections[i].Kind == connections[index].Kind && ", '', 'the kind is not compared'),
    (BUS_CONNECTIONS, 'resources->Connections[i].Kind == AcpiConnectionI2c ? "i2c" : "gpio",\n                 __ControllerName(',
     'resources->Connections[i].Kind == AcpiConnectionI2c ? "gpio" : "i2c",\n                 __ControllerName(',
     'the kinds of the missing controllers are swapped'),
    (BUS_CONNECTIONS, '    if (count > (isNamed ? 1U : 0U)) {', '    if (count > 0U) {',
     'the one missing controller is named by two lines'),
    (BUS_CONNECTIONS, '    if (count > (isNamed ? 1U : 0U)) {', '    if (!isNamed) {',
     'the second missing controller is left out'),
    (BUS_CONNECTIONS, '    if (count > (isNamed ? 1U : 0U)) {\n        DEBUG(', '    if (count > (isNamed ? 1U : 0U)) {\n        NOTICE(',
     'the screen does not show what a device still waits for'),
    (BUS, '    if (AcpiConnectionsMustWait(&g_acpiBus.Devices[index])) {\n        return;\n    }', '',
     'a waiting device is marked for binding'),
    (BUS_CONNECTIONS,
     '    device->Consumer.Binding = first != UINT32_MAX ? DmConsumerBindingWaiting : DmConsumerBindingAllowed;',
     '    device->Consumer.Binding = DmConsumerBindingAllowed;', 'a waiting device gets no mark'),
    (BUS_CONNECTIONS, '        if (device->Consumer.Binding != DmConsumerBindingWaiting) {', '        if (0) {',
     'a device that does not wait is released'),
    (BUS_CONNECTIONS, '            device->Consumer.Binding = DmConsumerBindingAllowed;', '            (void)0;',
     'a released device keeps its mark'),
    (BUS_DEVICE, '        worksAsController = device->Consumer.Controller != NULL;\n',
     '        worksAsController = 0;\n', 'a controller is stopped'),
    (BUS_DEVICE,
     '        DmDependencyLock();\n        worksAsController = device->Consumer.Controller != NULL;\n'
     '        DmDependencyUnlock();\n',
     '        worksAsController = device->Consumer.Controller != NULL;\n',
     'a stop reads the controller field without the dependency lock'),
    (BUS_INTERRUPTS, '        status = AcpiConnectionsConnectLine(device, route);', '        status = OS_EOK;',
     'a routed line is attached without connecting its pin'),
    (BUS_INTERRUPTS, '        (void)AcpiConnectionsDisconnectLine(device, route);', '',
     'a released line stays connected'),
    (RESOURCES, '        connection->Flags |= DEVICE_CONNECTION_GPIO_LEVEL;\n', '',
     'the trigger of a GpioInt pin is lost'),
    # The walk reads neither _DSM nor CLKD since 2026-12-21: putting a read
    # back is seen.
    (DEVICES, WALK_END, WALK_END.replace('    return AE_OK;', _READ_BACK % 'CLKD'),
     'the walk runs CLKD again'),
    (DEVICES, WALK_END, WALK_END.replace('    return AE_OK;', _READ_BACK % '_DSM'),
     'the walk runs _DSM again'),
    (RESOURCES, '    status = AcpiGetHandle(decode->Handle, connection->Controller, &controller);',
     '    status = AcpiGetHandle(NULL, connection->Controller, &controller);',
     'a relative controller path is not resolved'),
]
