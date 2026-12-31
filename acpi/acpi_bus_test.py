#!/usr/bin/env python3
"""Check the ACPI device bus of deviced on a POSIX host with the real ACPICA.

acpi_bus_test.c is linked with the ACPICA core from librt/libacpi, the
userspace OS layer (osvaliu*.c), deviced's namespace files
(services/deviced/firmware/acpi, the walk in devices.c included) and the bus
(services/deviced/bus/acpi/bus.c, bus-log.c), built as for generic AArch64. The kernel
and the device registry are faked. The runner writes a synthetic DSDT with
aml.py for each scenario, runs the test with it and checks the devices that
were published and the log (docs/acpi-device-bus-design.md, stage B1):

  status      _STA missing, 0, failing, not present but functioning, present
              but not enabled, and the children of each.
  identity    integer and string _UID, the _UID limit, an EISA ID _HID, the
              _HID and _CID limits (one ID, all IDs), a _CID package, a
              failing _HID, a device without _HID or _ADR, a 50 level deep
              path that just fits and one that does not.
  companions  _ADR-only children and port objects, PCI roots, links,
              containers, processors, the GED, a power engine plug-in named
              by its _CID, HPET as a kernel ID, _DEP.
  console     the SPCR and the DBG2 consoles are kernel managed. Ranges next
              to the console, a producer window over it and a failing _CRS
              are not.
  zenbook     the USB layout of the Asus Zenbook A16 as the design describes
              it, rebuilt in synthetic AML: USB3 published, USB4 absent, the
              role switch hosts and their companions, the SPCR UART, a _STA
              that fails on a missing name, _DEP on the power engine plug-in.
  not-primary ACPI is not the primary firmware: no bus.
  no-namespace the namespace step failed: the bus fails with its error.
  publish-fails one device can't be published: its child goes to its parent.
  root-fails  the root can't be published: the bus fails, but still logs the
              devices of the walk and both summaries, and nothing after them.
  finish-fails the same when the publication can't be finished.
  off-thread  the walk refuses to run outside the AML thread.

The resources of _CRS and the requests of a driver (stage B2, resources.c,
bus/acpi/device.c and interrupts.c, and the interrupt leases that the bus
shares with the platform bus, core/interrupt-leases.c):

  resources   every memory descriptor, producers and bus numbers counted as
              unsupported, a range of 0xFFFFF bytes, more than 8 ranges,
              extended interrupts (an extended SPI, edge and shared, wake,
              active low, with a resource source, produced), GpioInt,
              GpioIo, I2C, SPI and UART connections, ports and a legacy IRQ
              (unsupported on AArch64), a failing _CRS, one that returns no
              buffer, a template without an end tag, a device without _CRS,
              a hidden device and a kernel-managed one. The resources
              request, with a range whose registration fails once.
  interrupts  the interrupt query of each line (the fake kernel refuses
              active low, as AArch64 does) and the reserve, enable, disable
              and release requests with their refusals.
  usb3        USB3 of the Zenbook rebuilt in synthetic AML: one range of
              0xFFFFF bytes at 0xA400000, nine interrupts with GSIV 164
              first, two GpioIo pins.
  usb3-xhci   what the xHCI driver gets for USB3 (stage B4): the identity,
              the range, the nine lines with the flags of the design's table
              and index 0 as GSIV 164, and the DMA description, with the
              kernel answering direct, non-coherent DMA with a 40-bit limit.
              USB4 is absent and the role switch host URS0 is published.
  ports       (x86 build) I/O ports and legacy IRQs are kept, and the last
              port 0xFFFF can be registered.
  legacy-irqs (x86 build) the lines of IRQ and IRQNoFlags are marked as ISA
              IRQs, and the line of Interrupt is not. The trigger, polarity
              and sharing stay as the descriptor gives them. The kernel, the
              driver and the attach get the same flags.
  legacy-isa-default (x86 build) the fake kernel returns edge, active high
              for the line of a legacy descriptor. The driver and the attach
              get the returned flags, and the resource line in the log keeps
              the ones of the descriptor.
  replaced-*  (x86 build) the fake kernel changes the trigger, the polarity or
              only other flags of a line. Each new reservation logs one
              warning for the first two and none for the last one. A query
              and a repeated request log none.

AMD64 and i386 have no ACPI device bus until stage A4 moves their AML to
deviced. The bus is built for AArch64, and a second build with the x86
rules only runs the ports, legacy-irqs, legacy-isa-default and replaced-*
scenarios.

--dsdt <file> runs the bus over a DSDT from a firmware dump (any address maps
as zeroed memory) and prints the bus lines the screen would show, then the
resource lines of the serial log. It is meant as a local check against real
firmware. Never commit such a file.

The evaluation of an object of a device for its driver
(OSIOCTLREQUEST_ACPI_EVALUATE, firmware/acpi/evaluate.c, the libddk calls of
ddk/devices/acpi_evaluate.h) is in acpi_bus_evaluate.py.

Set CC to the compiler. --mutation-check builds changed copies of the deviced
sources and fails if a scenario does not catch each change.
"""
import argparse
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
import aml  # noqa: E402
import osl_user_test as osl  # noqa: E402
import acpi_bus_b3 as b3  # noqa: E402
import acpi_bus_n3 as n3  # noqa: E402
import acpi_bus_evaluate as s6  # noqa: E402

ROOT = osl.ROOT
UUID_SOURCE = 'librt/libacpi/source/components/utilities/utuuid.c'
FIRMWARE = 'services/deviced/firmware/acpi/'
BUS = 'services/deviced/bus/acpi/bus.c'
BUS_LOG = n3.BUS_LOG
BUS_DEVICE = 'services/deviced/bus/acpi/device.c'
BUS_INTERRUPTS = 'services/deviced/bus/acpi/interrupts.c'
LEASES = 'services/deviced/core/interrupt-leases.c'
BUS_SOURCES = [BUS, BUS_LOG, BUS_DEVICE, BUS_INTERRUPTS, b3.BUS_DMA, LEASES, n3.BUS_CONNECTIONS]
DEVICES = FIRMWARE + 'devices.c'
RESOURCES = FIRMWARE + 'resources.c'
DEVICED = [FIRMWARE + name for name in ('tables.c', 'namespace.c', 'osl.c', 'events.c', 'ec.c', 'power.c', 'pci-config.c',
                                        'pci-dma.c', 'pci-motherboard.c', 'pci-roots.c', 'pci-routing.c', 'devices.c',
                                        'resources.c', 'sci.c', 'sci-registers.c', 'sleep.c',
                                        'evaluate.c')] + BUS_SOURCES
# The FADT here is hardware-reduced, so deviced sets up no SCI. sci.c is
# linked, as the OS layer calls it, and sci_fake.c stands in for sci-event.c
# and the device interrupt calls.
SCI_FAKE = 'testing/acpi/sci_fake.c'
EXTRA_INCLUDES = ['-I' + str(ROOT / directory) for directory in ('librt/libfdt/include', 'librt/libds/include',
                                                                'librt/libgracht/include')]
LAYER_SOURCES = [osl.XF, osl.MEM, osl.TBL, osl.HOST_USCHED]
TEST = 'testing/acpi/acpi_bus_test.c'
DEVICED_FLAGS = ['-D__OSCONFIG_ACPI_SUPPORT']
ARM64_FLAGS = ['-U__amd64__', '-D__aarch64__']

OK, ENOENT, EPERMISSIONS, EOOM = 0, 3, 5, 9
COMPLETE, FAILED = 0, 2
KERNEL_MANAGED = 1


def hid(text):
    return aml.name('_HID', aml.string(text))


def sta(value):
    return aml.method('_STA', 0, aml.return_(aml.integer(value)))


def adr(value):
    return aml.name('_ADR', aml.integer(value))


def crs(*descriptors):
    return aml.name('_CRS', aml.resource_template(*descriptors))


def check_device_list(run):
    """Every device with a _HID is in the packed list, in walk order, and no
    screen line is longer than 150 characters."""
    lines = run.screen()
    assert all(len(line) <= 150 for line in lines), [line for line in lines if len(line) > 150]
    listed = []
    for line in lines[1:]:
        if not line.startswith('acpi: ') or re.match(r'acpi: (not published|refused|kernel managed|bus|_STA|_CRS|'
                                                     r'resources)', line):
            continue
        listed += line[len('acpi: '):].split(' ')
    expected = []
    for path, fields in run.traces().items():
        if fields['ids'] != '-' and path != '-':
            entry = '%s:%s:%s' % (path[6:] if path.startswith('\\_SB_.') else path, fields['ids'].split(',')[0],
                                  fields['role'])
            # An entry longer than a line is cut at the end of its line.
            expected.append(entry if len(entry) <= 144 else entry[:144])
    assert listed == expected, (listed, expected)


def dsdt_status():
    return aml.table('DSDT', aml.scope(
        '\\_SB',
        aml.device('NSTA', hid('VALI0001')),
        aml.device('STA0', hid('VALI0002'), sta(0), aml.device('KID1', hid('VALI0003'))),
        # _STA reads a name the DSDT never defines, as on the laptop.
        aml.device('FAIL', hid('VALI0004'), aml.method('_STA', 0, aml.return_(aml.reference('\\OSYS'))),
                   aml.device('KID2', hid('VALI0005'))),
        aml.device('FUNC', hid('VALI0006'), sta(0x08), aml.device('KID3', hid('VALI0007'))),
        aml.device('DISA', hid('VALI0008'), sta(0x01), aml.device('KID4', hid('VALI0009'))),
        aml.device('STAF', hid('VALI000A'), sta(0x0f))))


def check_status(run):
    check_device_list(run)
    assert run.starts['bus'] == (COMPLETE, OK), run.starts
    assert run.roles() == {
        '\\_SB_.NSTA': 'P', '\\_SB_.STA0': 'A', '\\_SB_.STA0.KID1': 'B', '\\_SB_.FAIL': 'F',
        '\\_SB_.FAIL.KID2': 'P', '\\_SB_.FUNC': 'H', '\\_SB_.FUNC.KID3': 'P', '\\_SB_.DISA': 'H',
        '\\_SB_.DISA.KID4': 'P', '\\_SB_.STAF': 'P'}, run.roles()
    published = run.published()
    assert set(published) == {'\\_SB_.NSTA', '\\_SB_.FAIL.KID2', '\\_SB_.FUNC.KID3', '\\_SB_.DISA.KID4',
                              '\\_SB_.STAF'}, published
    # A missing _STA is 0x0F. The children of unpublished devices hang below
    # the bus root.
    assert published['\\_SB_.NSTA']['sta'] == '0f'
    assert published['\\_SB_.STAF']['sta'] == '0f'
    for path in ('\\_SB_.FAIL.KID2', '\\_SB_.FUNC.KID3', '\\_SB_.DISA.KID4'):
        assert published[path]['parent'] == run.root(), (path, published[path])
    assert run.log(r'^acpi: _STA of \\_SB_\.FAIL failed \(AE_NOT_FOUND\), not published, its children are walked$',
                   level=2)
    # The hidden devices, one line per _STA value.
    assert run.log(r'^acpi: not published, _STA 00: STA0$') and run.log(r'^acpi: not published, _STA 08: FUNC$')
    assert run.log(r'^acpi: not published, _STA 01: DISA$')
    assert run.summary() == {'devices': 10, 'published': 5, 'kernel': 0, 'companions': 0, 'skipped': 0,
                             'no ID': 0, 'hidden': 3, 'below': 1, 'failed': 1, 'refused': 0, 'with _DEP': 0}, \
        run.summary()
    # The second attempt publishes nothing again.
    assert run.starts['again bus'] == (COMPLETE, OK), run.starts
    assert run.text.count('\nfinish\n') == 1


def long_id(length, prefix='VALI'):
    return (prefix + 'X' * length)[:length]


def nested(depth, index=1):
    """A chain of devices L001, L002, ... depth levels deep, each with a _HID."""
    body = [hid('VALI%04X' % index)]
    if index < depth:
        body.append(nested(depth, index + 1))
    return aml.device('L%03d' % index, *body)


def dsdt_identity():
    cids = aml.package(aml.eisa_id('PNP0C02'), aml.string('VALI0C01'), aml.string(''), aml.string('VALI 0C9'),
                       aml.string('VALI0C02'))
    # 9 bytes of _HID and three 60 character IDs (61 bytes each) leave 64
    # bytes: a 63 character ID fits exactly, a further one does not.
    filled = aml.package(*[aml.string(long_id(60, 'CID%d' % i)) for i in range(3)],
                         aml.string(long_id(63, 'LAST')), aml.string('AB'))
    return aml.table('DSDT', aml.scope(
        '\\_SB',
        aml.device('UIDI', hid('VALI0101'), aml.name('_UID', aml.integer(26))),
        aml.device('UIDS', hid('VALI0102'), aml.name('_UID', aml.string('UART-A'))),
        aml.device('UIDM', hid('VALI0103'), aml.name('_UID', aml.string('U' * 31))),
        aml.device('UIDL', hid('VALI0104'), aml.name('_UID', aml.string('U' * 32))),
        aml.device('EISA', aml.name('_HID', aml.eisa_id('PNP0C0C')), aml.name('_CID', cids)),
        aml.device('CIDS', hid('VALI0105'), aml.name('_CID', aml.string('VALI0C03'))),
        aml.device('HMAX', hid(long_id(63))),
        aml.device('HLNG', hid(long_id(64))),
        aml.device('FULL', hid('VALI0106'), aml.name('_CID', filled)),
        aml.device('HFAI', aml.method('_HID', 0, aml.return_(aml.reference('\\MISS')))),
        aml.device('GRP0', aml.device('KID5', hid('VALI0107'))),
        # 50 levels below \_SB_ make a path of 255 characters, the most that
        # fits. The 51st level does not fit.
        nested(51)))


def check_identity(run):
    check_device_list(run)
    published = run.published()
    assert published['\\_SB_.UIDI']['uid'] == '26', published['\\_SB_.UIDI']
    assert published['\\_SB_.UIDS']['uid'] == 'UART-A'
    assert published['\\_SB_.UIDM']['uid'] == 'U' * 31
    assert published['\\_SB_.UIDL']['uid'] == '-'
    assert run.log(r'^acpi: _UID of \\_SB_\.UIDL is 32 characters long', level=2)
    assert published['\\_SB_.EISA']['ids'] == 'PNP0C0C,PNP0C02,VALI0C01,VALI0C02', published['\\_SB_.EISA']
    assert run.log(r'^acpi: _CID of \\_SB_\.EISA is 0 characters long', level=2)
    assert run.log(r'^acpi: _CID of \\_SB_\.EISA holds the byte 0x20, it is left out$', level=2)
    assert published['\\_SB_.CIDS']['ids'] == 'VALI0105,VALI0C03'
    assert published['\\_SB_.HMAX']['ids'] == long_id(63)
    assert '\\_SB_.HLNG' not in published and run.roles()['\\_SB_.HLNG'] == 'R'
    assert run.log(r'^acpi: _HID of \\_SB_\.HLNG is 64 characters long', level=2)
    full = published['\\_SB_.FULL']['ids'].split(',')
    assert full == ['VALI0106'] + [long_id(60, 'CID%d' % i) for i in range(3)] + [long_id(63, 'LAST')], full
    assert run.log(r'^acpi: _CID of \\_SB_\.FULL \(AB\) does not fit in the 256 bytes of IDs', level=2)
    assert run.roles()['\\_SB_.HFAI'] == 'R'
    assert run.roles()['\\_SB_.GRP0'] == 'N'
    assert published['\\_SB_.GRP0.KID5']['parent'] == run.root()
    # The chain: every level is published below the one above it, up to the
    # 50th, whose path is 255 characters.
    path = '\\_SB_'
    parent = run.root()
    for level in range(1, 51):
        path += '.L%03d' % level
        assert path in published, path
        assert published[path]['parent'] == parent, (path, published[path])
        parent = published[path]['id']
    assert len(path) == 255
    assert run.trace('\\_SB_.L001.L002')['parent'] == '\\_SB_.L001'
    assert run.roles()['-'] == 'R', run.roles()
    assert run.log(r'^acpi: refused: HLNG\(bad _HID\) HFAI\(_HID failed\)$')
    # The entry of the path that does not fit names its parent. That is longer
    # than a log line, so it gets a line of its own and is cut there.
    assert run.log(r'^acpi: refused: below L001\.L002\.L003')
    # The long paths of the chain are cut too, and the other devices share
    # lines.
    lines = run.screen()
    assert all(len(line) <= 150 for line in lines), [line for line in lines if len(line) > 150]
    assert any(re.search(r' UIDS:VALI0102:P UIDM:VALI0103:P ', line) for line in lines), lines
    summary = run.summary()
    assert (summary['refused'], summary['no ID']) == (3, 1), summary


def dsdt_companions():
    usb = aml.device('USB0', hid('VALI0201'), aml.name('_DEP', aml.package(aml.reference('\\_SB.PEP0'),
                                                                            aml.reference('\\_SB.GIO0'))),
                     aml.device('RHUB', adr(0),
                                aml.device('PRT1', adr(1)), aml.device('PRT2', adr(2)),
                                aml.device('MP0', adr(3))))
    pci = aml.device('PCI0', hid('PNP0A08'),
                     aml.device('LNKA', hid('PNP0C0F')),
                     aml.device('RP1', adr(0x00010000), aml.device('NVM0', hid('VALI0202'))))
    return aml.table('DSDT', aml.scope(
        '\\_SB',
        aml.device('PEP0', hid('VALI0D80'), aml.name('_CID', aml.string('PNP0D80'))),
        aml.device('GIO0', hid('VALI0203')),
        usb,
        pci,
        aml.device('PCI1', hid('PNP0A03')),
        aml.device('CTNR', hid('PNP0A05'), aml.device('KID6', hid('VALI0204'))),
        aml.device('CPUS', hid('ACPI0010'), aml.device('C000', hid('ACPI0007')),
                   aml.device('C001', hid('ACPI0007'))),
        aml.device('GED0', hid('ACPI0013')),
        aml.device('HPET', aml.name('_HID', aml.eisa_id('PNP0103')))))


def check_companions(run):
    check_device_list(run)
    roles = run.roles()
    assert roles == {
        '\\_SB_.PEP0': 'S', '\\_SB_.GIO0': 'P', '\\_SB_.USB0': 'P', '\\_SB_.USB0.RHUB': 'C',
        '\\_SB_.USB0.RHUB.PRT1': 'C', '\\_SB_.USB0.RHUB.PRT2': 'C', '\\_SB_.USB0.RHUB.MP0_': 'C',
        '\\_SB_.PCI0': 'S', '\\_SB_.PCI0.LNKA': 'S', '\\_SB_.PCI0.RP1_': 'C', '\\_SB_.PCI0.RP1_.NVM0': 'P',
        '\\_SB_.PCI1': 'S',
        '\\_SB_.CTNR': 'S', '\\_SB_.CTNR.KID6': 'P', '\\_SB_.CPUS': 'S', '\\_SB_.CPUS.C000': 'S',
        '\\_SB_.CPUS.C001': 'S', '\\_SB_.GED0': 'S', '\\_SB_.HPET': 'K'}, roles
    # Companions are kept with the nearest device above them that has a _HID.
    for port in ('RHUB', 'RHUB.PRT1', 'RHUB.PRT2', 'RHUB.MP0_'):
        assert run.trace('\\_SB_.USB0.' + port)['parent'] == '\\_SB_.USB0', run.trace('\\_SB_.USB0.' + port)
    assert run.trace('\\_SB_.PCI0.RP1_')['parent'] == '\\_SB_.PCI0'
    assert run.trace('\\_SB_.PEP0')['reason'] == 'power engine plug-in'
    assert run.trace('\\_SB_.PCI0')['reason'] == 'PCI root'
    published = run.published()
    assert published['\\_SB_.HPET']['flags'] == KERNEL_MANAGED and published['\\_SB_.HPET']['ids'] == 'PNP0103'
    assert published['\\_SB_.USB0']['flags'] == 0
    assert published['\\_SB_.PCI0.RP1_.NVM0']['parent'] == run.root()
    # The trace line names the device it is published under, '-' for the root.
    assert run.trace('\\_SB_.PCI0.RP1_.NVM0')['parent'] == '-'
    assert run.trace('\\_SB_.PCI0.LNKA')['parent'] == '\\_SB_.PCI0'
    assert published['\\_SB_.CTNR.KID6']['parent'] == run.root()
    # _DEP is logged and counted, nothing waits for it.
    assert run.trace('\\_SB_.USB0')['dep'] == '2'
    assert run.log(r'^acpi: _DEP of \\_SB_\.USB0: \\_SB_\.PEP0 \\_SB_\.GIO0$', level=0)
    assert run.log(r'^acpi: kernel managed: HPET:PNP0103 HPET$')
    assert run.summary() == {'devices': 19, 'published': 4, 'kernel': 1, 'companions': 5, 'skipped': 9,
                             'no ID': 0, 'hidden': 0, 'below': 0, 'failed': 0, 'refused': 0, 'with _DEP': 1}, \
        run.summary()


SPCR = 0x9000000
DBG2 = 0x9080000


def dsdt_console():
    return aml.table('DSDT', aml.scope(
        '\\_SB',
        aml.device('COM0', hid('ARMH0011'), aml.name('_UID', aml.integer(0)), crs(aml.fixed_memory32(SPCR, 0x1000))),
        # Ends right where the console starts.
        aml.device('COM1', hid('ARMH0011'), aml.name('_UID', aml.integer(1)),
                   crs(aml.fixed_memory32(SPCR - 0x1000, 0x1000))),
        aml.device('COM2', hid('VALI0301'), crs(aml.dword_memory(DBG2, DBG2 + 0xfff, producer=False))),
        # A bridge that forwards a window over the console does not hold it.
        aml.device('BRDG', hid('VALI0302'), crs(aml.dword_memory(0x8000000, 0x9ffffff, producer=True))),
        aml.device('BADC', hid('VALI0303'), aml.method('_CRS', 0, aml.return_(aml.reference('\\MISS'))))))


def check_console(run):
    roles = run.roles()
    assert roles == {'\\_SB_.COM0': 'K', '\\_SB_.COM1': 'P', '\\_SB_.COM2': 'K', '\\_SB_.BRDG': 'P',
                     '\\_SB_.BADC': 'P'}, roles
    published = run.published()
    assert published['\\_SB_.COM0']['flags'] == KERNEL_MANAGED and published['\\_SB_.COM0']['uid'] == '0'
    assert published['\\_SB_.COM2']['flags'] == KERNEL_MANAGED
    assert published['\\_SB_.COM1']['flags'] == 0 and published['\\_SB_.BRDG']['flags'] == 0
    # A _CRS that fails holds no console. The bus warns about it once.
    assert run.log(r'^acpi: _CRS of \\_SB_\.BADC failed \(AE_NOT_FOUND\), it has no resources$', level=2)
    assert run.log(r'^acpi: kernel managed: COM0:ARMH0011 console COM2:VALI0301 console$')
    # The console check reads the kept ranges, so _CRS ran once per device.
    assert run.resources()['\\_SB_.COM0']['mem'] == '0x9000000+0x1000', run.resources()
    assert run.resources()['\\_SB_.BRDG']['unsupported'] == '1', run.resources()


def check_no_console(run):
    # Without SPCR and DBG2 nothing is kernel managed, but every published
    # device still has its resources read.
    assert set(run.roles().values()) == {'P'}, run.roles()
    assert set(run.resources()) == set(run.roles()), run.resources()


def dsdt_zenbook():
    """The USB layout of the laptop, rebuilt from the facts in
    docs/acpi-device-bus-design.md ("What the Zenbook's tables hold"). It is
    not taken from the laptop's tables."""
    def port(name, address):
        return aml.device(name, adr(address), aml.name('_UPC', aml.package(aml.ONE, aml.integer(3), aml.ZERO,
                                                                           aml.ZERO)))

    def role_switch(index, identifier, base):
        host = aml.device('USB%d' % index, adr(0), aml.device('RHUB', adr(0), port('PRT0', 1), port('PRT1', 2)))
        function = aml.device('UFN%d' % index, adr(1))
        return aml.device('URS%d' % index, hid(identifier),
                          aml.name('_CID', aml.package(aml.string('PNP0CA1'), aml.string('QCOMFFE1'))),
                          aml.name('_UID', aml.integer(index)), sta(0x0f),
                          aml.name('_DEP', aml.package(aml.reference('\\_SB.PEP0'), aml.reference('\\_SB.UCS0'))),
                          crs(aml.fixed_memory32(base, 0xfffff)), host, function)

    usb3 = aml.device('USB3', hid('QCOM0FEE'), aml.name('_CID', aml.string('PNP0D15')),
                      aml.name('_UID', aml.integer(3)), sta(0x0f), aml.name('_CCA', aml.ZERO),
                      aml.name('_DEP', aml.package(aml.reference('\\_SB.PEP0'))),
                      crs(aml.fixed_memory32(0xa400000, 0xfffff)),
                      aml.device('RHUB', adr(0), port('MP0', 1), port('MP1', 2), port('MP2', 3), port('MP3', 4)))
    usb4 = aml.device('USB4', hid('QCOM0FEF'), aml.name('_CID', aml.string('PNP0D15')),
                      aml.name('_UID', aml.integer(4)), sta(0),
                      aml.name('_DEP', aml.package(aml.reference('\\_SB.PEP0'))),
                      crs(aml.fixed_memory32(0xa200000, 0xfffff)),
                      aml.device('RHUB', adr(0), port('PRT0', 1)))
    pci6 = aml.device('PCI6', hid('PNP0A08'), aml.name('_CID', aml.string('PNP0A03')),
                      aml.device('RP1', adr(0),
                                 aml.device('MHI1', adr(0),
                                            aml.method('_STA', 0,
                                                       aml.return_(aml.reference('\\_SB.PCI6.RP1.MHI1.PEVD'))))))
    return aml.table('DSDT', aml.scope(
        '\\_SB',
        aml.device('PEP0', hid('VALI0D80'), aml.name('_CID', aml.string('PNP0D80'))),
        aml.device('UCS0', hid('VALI0FC0')),
        aml.device('UARD', hid('QCOM0F16'), aml.name('_UID', aml.integer(22)),
                   crs(aml.fixed_memory32(0x894000, 0x4000))),
        usb3, usb4,
        role_switch(0, 'QCOM0F8B', 0xa600000), role_switch(1, 'QCOM0F8C', 0xa800000),
        role_switch(2, 'QCOM0FED', 0xa000000),
        pci6))


def check_zenbook(run):
    check_device_list(run)
    roles = run.roles()
    assert roles['\\_SB_.USB3'] == 'P' and roles['\\_SB_.USB4'] == 'A', roles
    assert roles['\\_SB_.UARD'] == 'K' and roles['\\_SB_.PEP0'] == 'S'
    assert roles['\\_SB_.PCI6.RP1_.MHI1'] == 'F'
    for port in ('MP0_', 'MP1_', 'MP2_', 'MP3_'):
        assert roles['\\_SB_.USB3.RHUB.' + port] == 'C'
        assert run.trace('\\_SB_.USB3.RHUB.' + port)['parent'] == '\\_SB_.USB3'
    assert roles['\\_SB_.USB4.RHUB'] == 'B' and roles['\\_SB_.USB4.RHUB.PRT0'] == 'B'
    for index in range(3):
        switch = '\\_SB_.URS%d' % index
        assert roles[switch] == 'P'
        for child in ('USB%d' % index, 'USB%d.RHUB' % index, 'USB%d.RHUB.PRT0' % index, 'UFN%d' % index):
            assert roles[switch + '.' + child] == 'C', (child, roles)
            assert run.trace(switch + '.' + child)['parent'] == switch
    published = run.published()
    assert published['\\_SB_.USB3']['ids'] == 'QCOM0FEE,PNP0D15' and published['\\_SB_.USB3']['uid'] == '3'
    assert published['\\_SB_.URS1']['ids'] == 'QCOM0F8C,PNP0CA1,QCOMFFE1'
    assert published['\\_SB_.UARD']['flags'] == KERNEL_MANAGED
    assert '\\_SB_.USB4' not in published
    # The lines of the last screen.
    lines = run.screen()
    assert any(re.search(r'(^| )USB3:QCOM0FEE:P( |$)', line) for line in lines), lines
    assert 'acpi: not published, _STA 00: USB4' in lines, lines
    assert 'acpi: kernel managed: UARD:QCOM0F16 console' in lines, lines
    assert lines[-2] == ('acpi: bus: 33 devices, published 5, kernel 1, companions 21, skipped 2, no ID 0, '
                         '_STA hidden 1 below 2 failed 1, refused 0, with _DEP 5'), lines[-2]
    assert lines[-1] == ('acpi: resources: 6 devices, memory 5, ports 0, interrupts 0 (extended SPI 0), '
                         'connections 0, unsupported 0, _CRS failed 0, without _CRS 1'), lines[-1]
    assert all(len(line) <= 150 for line in lines), [line for line in lines if len(line) > 150]


def dsdt_simple():
    return aml.table('DSDT', aml.scope('\\_SB', aml.device('COM0', hid('ARMH0011'), aml.device('KID0', hid('VALI0401')),
                                                     crs(aml.fixed_memory32(SPCR, 0x1000)))))


def check_not_primary(run):
    assert run.starts['bus'] == (COMPLETE, OK), run.starts
    assert not run.published() and 'finish' not in run.text.splitlines()
    assert run.log(r'^acpi: ACPI is not the primary firmware, no ACPI device bus$')


def check_no_namespace(run):
    assert run.starts['namespace'][0] == FAILED, run.starts
    assert run.starts['bus'] == run.starts['namespace'], run.starts
    assert run.starts['again bus'] == run.starts['namespace'], run.starts
    assert not run.published()


def check_publish_fails(run):
    published = run.published()
    assert '\\_SB_.COM0' not in published
    assert published['\\_SB_.COM0.KID0']['parent'] == run.root(), published
    assert run.log(r'^acpi: \\_SB_\.COM0 could not be published', level=3)


def _check_failed_publication(run, error):
    """The bus failed while it published. It still logs what the walk found,
    in the usual order, and nothing of the steps after the publication."""
    assert run.starts['bus'] == run.starts['again bus'] and run.starts['bus'][0] == FAILED, run.starts
    lines = [text for level, text in run.logs]
    lines = lines[lines.index(error):]
    starts = [' '.join(text.split(' ')[:2]) for text in lines]
    assert starts == [' '.join(error.split(' ')[:2]), 'acpi: dev', 'acpi: dev', 'acpi: res', 'acpi: res',
                      'acpi: devices', 'acpi: COM0:ARMH0011:P', 'acpi: bus:', 'acpi: resources:'], lines
    assert 'prepare-dma' not in run.text.splitlines() and 'enable-binding' not in run.text.splitlines()


def check_root_fails(run):
    _check_failed_publication(run, 'acpi: the root device of the bus could not be published (%u)' % EOOM)
    assert not run.publications, run.publications
    # Nothing is published, so each parent is the device above in the
    # namespace.
    assert run.trace('\\_SB_.COM0.KID0')['parent'] == '\\_SB_.COM0', run.traces()


def check_finish_fails(run):
    _check_failed_publication(run, 'acpi: the publication of the bus could not be finished (%u)' % EOOM)
    assert set(run.published()) == {'\\_SB_.COM0', '\\_SB_.COM0.KID0'}, run.publications


def check_off_thread(run):
    assert run.direct == (EPERMISSIONS, 0), run.direct
    assert run.log(r'^acpi: the namespace walk was called outside the AML thread$', level=3)


# Error codes of oserr_t (librt/libos/include/os/osdefs.h) the requests answer.
EUNKNOWN, EINVALPARAMS, ENOTSUPPORTED, EBUSY = 1, 4, 8, 10

# INTERRUPT_ACPICONFORM_* flags (librt/libos/include/os/types/interrupt.h).
PRESENT, LEVEL, LOW, SHARED, FIXED, ISA_IRQ = 0x01, 0x02, 0x04, 0x08, 0x10, 0x20
CONTROLLER = 0x51
# InterruptSourceFixedLine (librt/libos/include/os/types/interrupt.h).
FIXED_LINE = 2


def dsdt_resources():
    """Every kind of descriptor, kept or counted as unsupported, and _CRS that
    is missing, fails, returns no buffer or holds no valid template."""
    return aml.table('DSDT', aml.scope(
        '\\_SB',
        aml.device('MEMS', hid('VALI0501'), crs(
            aml.fixed_memory32(0x10000000, 0x1000),
            aml.memory32(0x10001000, 0x800),
            aml.memory24(0xa0000, 0x10000),
            aml.word_memory(0xd000, 0xd0ff),
            aml.dword_memory(0x10002000, 0x10002fff, producer=False),
            aml.qword_memory_consumer(0x400000000, 0x400003fff),
            aml.extended_memory(0x10004000, 0x10004fff),
            # A bridge forwards these. They are no resource of the device.
            aml.dword_memory(0x20000000, 0x2fffffff, producer=True),
            aml.word_bus_numbers(0, 0xff),
            # Length 0 describes nothing.
            aml.fixed_memory32(0x10005000, 0),
            aml.generic_register(0x1000))),
        # The register block of the Zenbook's USB controllers is one byte
        # short of 1 MiB. The length is kept as it is.
        aml.device('LONG', hid('VALI0502'), crs(aml.fixed_memory32(0xa400000, 0xfffff))),
        aml.device('MANY', hid('VALI0503'),
                   crs(*[aml.fixed_memory32(0x30000000 + i * 0x1000, 0x100) for i in range(10)])),
        aml.device('IRQS', hid('VALI0504'), crs(
            aml.extended_interrupt(164, 165, shared=False),
            aml.extended_interrupt(4147, level=False, shared=True),
            aml.extended_interrupt(200, shared=False, wake=True),
            aml.extended_interrupt(300, source='\\_SB.GIO0'),
            aml.extended_interrupt(301, consumer=False),
            aml.extended_interrupt(302, active_high=False, shared=False),
            aml.extended_interrupt(303, level=False, active_high=False, shared=False))),
        aml.device('CONN', hid('VALI0505'), crs(
            aml.gpio_int('\\_SB.GIO0', 33, level=True),
            aml.gpio_io('\\_SB.GIO0', 12, 13),
            aml.i2c_serial_bus('\\_SB.I2C1', 0x15, 400000),
            aml.spi_serial_bus('\\_SB.SPI0', 1, 1000000),
            aml.uart_serial_bus('\\_SB.UAR0', 115200),
            aml.fixed_memory32(0x10006000, 0x1000))),
        aml.device('PORT', hid('VALI0506'), crs(aml.io(0x3f8, 8), aml.fixed_io(0x60, 1), aml.irq(4),
                                                aml.word_io(0x2f8, 0x2ff))),
        aml.device('FAIL', hid('VALI0507'), aml.method('_CRS', 0, aml.return_(aml.reference('\\MISS')))),
        aml.device('INTG', hid('VALI0508'), aml.method('_CRS', 0, aml.return_(aml.integer(5)))),
        # A template without its end tag.
        aml.device('NEND', hid('VALI0509'), aml.name('_CRS', aml.buffer(aml.fixed_memory32(0x1000, 0x10)))),
        aml.device('NONE', hid('VALI050A')),
        aml.device('HIDE', hid('VALI050B'), sta(0x01), crs(aml.fixed_memory32(0x40000000, 0x1000))),
        aml.device('HPET', aml.name('_HID', aml.eisa_id('PNP0103')), crs(aml.fixed_memory32(0xfed00000, 0x400))),
        aml.device('GIO0', hid('VALI050C'))))


def check_resources(run):
    check_device_list(run)
    resources = run.resources()
    assert set(resources) == {'\\_SB_.' + name for name in (
        'MEMS', 'LONG', 'MANY', 'IRQS', 'CONN', 'PORT', 'FAIL', 'INTG', 'NEND', 'NONE', 'HPET', 'GIO0')}, resources
    assert resources['\\_SB_.MEMS'] == {
        'mem': '0x10000000+0x1000,0x10001000+0x800,0xa0000+0x10000,0xd000+0x100,0x10002000+0x1000,'
               '0x400000000+0x4000,0x10004000+0x1000', 'io': '-', 'irq': '-', 'conn': '0', 'unsupported': '3'}, \
        resources['\\_SB_.MEMS']
    assert resources['\\_SB_.LONG']['mem'] == '0xa400000+0xfffff'
    assert resources['\\_SB_.MANY']['mem'] == ','.join('0x%x+0x100' % (0x30000000 + i * 0x1000) for i in range(8))
    assert resources['\\_SB_.MANY']['unsupported'] == '2'
    assert run.log(r'^acpi: \\_SB_\.MANY has 2 memory and port ranges more than the 8 that are kept$', level=0)
    assert resources['\\_SB_.IRQS'] == {'mem': '-', 'io': '-', 'irq': '164L,165L,4147Es,200Lw,302L-,303E-',
                                        'conn': '0', 'unsupported': '2'}, resources['\\_SB_.IRQS']
    assert resources['\\_SB_.CONN'] == {'mem': '0x10006000+0x1000', 'io': '-', 'irq': '-', 'conn': '5',
                                        'unsupported': '0'}, resources['\\_SB_.CONN']
    assert run.connections('\\_SB_.CONN') == [
        # The controller path is kept as the descriptor writes it.
        'gpio-int \\_SB.GIO0 pins=33+1', 'gpio-io \\_SB.GIO0 pins=12+2', 'i2c \\_SB.I2C1 address=0x15 speed=400000',
        'spi \\_SB.SPI0 address=0x1 speed=1000000', 'uart \\_SB.UAR0 address=0x0 speed=115200'], \
        run.connections('\\_SB_.CONN')
    # I/O ports and legacy IRQs only exist on x86.
    assert resources['\\_SB_.PORT'] == {'mem': '-', 'io': '-', 'irq': '-', 'conn': '0', 'unsupported': '4'}
    assert resources['\\_SB_.FAIL'] == {'crs': 'failed(AE_NOT_FOUND)'}, resources['\\_SB_.FAIL']
    assert resources['\\_SB_.INTG'] == {'crs': 'failed(AE_TYPE)'}, resources['\\_SB_.INTG']
    assert resources['\\_SB_.NEND'] == {'crs': 'refused(AE_AML_NO_RESOURCE_END_TAG)'}, resources['\\_SB_.NEND']
    assert resources['\\_SB_.NONE'] == {'crs': 'none'} and resources['\\_SB_.GIO0'] == {'crs': 'none'}
    # Kernel-managed devices keep their resources too. Hidden devices are
    # never read.
    assert resources['\\_SB_.HPET']['mem'] == '0xfed00000+0x400'
    assert run.log(r'^acpi: _CRS of \\_SB_\.FAIL failed \(AE_NOT_FOUND\), it has no resources$', level=2)
    assert run.log(r'^acpi: _CRS of \\_SB_\.INTG failed \(AE_TYPE\), it has no resources$', level=2)
    assert run.log(r'^acpi: _CRS of \\_SB_\.NEND is no valid resource template \(AE_AML_NO_RESOURCE_END_TAG\), '
                   r'it has no resources$', level=2)
    lines = run.screen()
    assert all(len(line) <= 150 for line in lines), [line for line in lines if len(line) > 150]
    assert lines[-1] == ('acpi: resources: 12 devices, memory 18, ports 0, interrupts 6 (extended SPI 1), '
                         'connections 5, unsupported 11, _CRS failed 3, without _CRS 2'), lines[-1]
    assert lines[-2].startswith('acpi: _CRS of \\_SB_.NEND '), lines[-2]
    assert lines[-5].startswith('acpi: bus: '), lines[-5]


def check_memory_requests(run):
    """The resources request of MEMS, whose second range fails to register
    once."""
    check_resources(run)
    requests = run.requests['\\_SB_.MEMS']
    ranges = ['memory:0x10000000+0x1000', 'memory:0x10001000+0x800', 'memory:0xa0000+0x10000',
              'memory:0xd000+0x100', 'memory:0x10002000+0x1000', 'memory:0x400000000+0x4000',
              'memory:0x10004000+0x1000']
    first, second, third = requests['resources']
    assert first == [str(EUNKNOWN)], first
    assert second[:3] == ['0', 'count=7', 'parent=0'], second
    assert [entry.rsplit(':', 1)[0] for entry in second[3:]] == ranges, second
    # The handles are made once and kept: the third answer is the second one,
    # and the range made before the failure was not made again.
    assert third == second, (second, third)
    assert len(re.findall(r'^io memory base=0x10000000 ', run.text, re.MULTILINE)) == 1
    assert requests['resources-short'] == [str(EINVALPARAMS)]
    assert requests['query'] == {0: [str(ENOTSUPPORTED), 'kind=0', 'controller=0', 'line=0', 'pin=0', 'flags=0']}
    assert 'control' not in requests


def check_interrupt_requests(run):
    """The interrupt requests of IRQS. The fake kernel refuses active low
    lines, as AArch64 does."""
    requests = run.requests['\\_SB_.IRQS']
    query = requests['query']
    fixed = PRESENT | FIXED
    expected = [(164, fixed | LEVEL), (165, fixed | LEVEL), (4147, fixed | SHARED), (200, fixed | LEVEL)]
    for index, (line, flags) in enumerate(expected):
        assert query[index] == ['0', 'kind=%d' % FIXED_LINE, 'controller=%#x' % CONTROLLER, 'line=%d' % line, 'pin=-1',
                                'flags=%#x' % flags], (index, query[index])
    # Active low, level and edge: the kernel refuses them, and the answer
    # stays as the driver sent it.
    for index in (4, 5):
        assert query[index] == [str(ENOTSUPPORTED), 'kind=0', 'controller=0', 'line=0', 'pin=0', 'flags=0'], query
    assert query[6] == [str(ENOTSUPPORTED), 'kind=0', 'controller=0', 'line=0', 'pin=0', 'flags=0'], query
    assert run.log(r'^acpi: line 4 of \\_SB_\.IRQS \(GSIV 302, flags 0x17\) is refused by the kernel \(8\)$',
                   level=3)
    # The kernel is asked with an identity of the GSIV kind.
    assert re.search(r'^resolve version=2 kind=1 line=4147 flags=0x19$', run.text, re.MULTILINE)
    assert requests['query-dirty'] == [str(EINVALPARAMS)]
    control = requests['control']
    device = run.published()['\\_SB_.IRQS']['id']
    assert control['reserve'] == '0' and control['reserve-again'] == '0', control
    attaches = re.findall(r'^attach (.*)$', run.text, re.MULTILINE)
    assert attaches[0] == 'allocation=100 principal=7 device=%d controller=0x51 count=1 line=164 flags=0x13' % device, \
        attaches
    assert control['reserve-other'] == str(EBUSY) and control['reserve-past'] == str(EINVALPARAMS), control
    assert control['reserve-other-process'] == str(EBUSY), control
    assert control['reserve-second-line'] == str(EINVALPARAMS), control
    assert control['enable-other'] == '5' and control['enable-index'] == str(EINVALPARAMS), control
    assert control['enable'] == '0' and control['disable'] == '0' and control['release'] == '0', control
    assert re.search(r'^status allocation=100 principal=7 device=%d$' % device, run.text, re.MULTILINE)
    assert control['enable-released'] == '3', control
    assert control['no-principal'] == '5' and control['bad-operation'] == str(EINVALPARAMS), control
    # A busy attach whose close fails keeps the line held until a release
    # that the kernel refuses for the process.
    assert control['reserve-attach-fails'] == str(EUNKNOWN), control
    assert control['reserve-while-pending'] == str(EBUSY), control
    assert control['release-pending'] == '0' and control['reserve-after-pending'] == '0', control
    assert control['release-last'] == '0' and control['unknown-request'] == str(ENOTSUPPORTED), control


def dsdt_ports():
    """The x86 descriptors: I/O ports and a legacy IRQ."""
    return aml.table('DSDT', aml.scope(
        '\\_SB',
        aml.device('COM1', aml.name('_HID', aml.eisa_id('PNP0501')),
                   crs(aml.io(0x3f8, 8), aml.irq(4, shared=True), aml.fixed_io(0x60, 1), aml.word_io(0x2f8, 0x2ff),
                       aml.irq(9, edge=False, active_high=False, wake=True), aml.extended_interrupt(20, shared=False),
                       aml.word_io(0xf000, 0xf0ff, producer=True))),
        aml.device('HIGH', hid('VALI0601'), crs(aml.word_io(0xfff0, 0xffff)))))


def check_ports(run):
    resources = run.resources()
    assert resources['\\_SB_.COM1'] == {'mem': '-', 'io': '0x3f8+0x8,0x60+0x1,0x2f8+0x8',
                                        'irq': '4Es,9L-w,20L', 'conn': '0', 'unsupported': '1'}, resources
    assert run.screen()[-1] == ('acpi: resources: 2 devices, memory 0, ports 4, interrupts 3 (extended SPI 0), '
                                'connections 0, unsupported 1, _CRS failed 0, without _CRS 0'), run.screen()[-1]
    requests = run.requests['\\_SB_.COM1']
    first = requests['resources'][0]
    assert [entry.rsplit(':', 1)[0] for entry in first[3:]] == ['port:0x3f8+0x8', 'port:0x60+0x1', 'port:0x2f8+0x8'], \
        first
    assert requests['query'][0][:5] == ['0', 'kind=%d' % FIXED_LINE, 'controller=%#x' % CONTROLLER, 'line=4', 'pin=-1']
    assert requests['query'][0][5] == 'flags=%#x' % (PRESENT | FIXED | SHARED | ISA_IRQ)
    assert requests['query'][1][3:] == ['line=9', 'pin=-1', 'flags=%#x' % (PRESENT | FIXED | LEVEL | LOW | ISA_IRQ)]
    # The last port of the range is 0xffff, which still fits.
    assert run.requests['\\_SB_.HIGH']['resources'][0][3].startswith('port:0xfff0+0x10'), run.requests['\\_SB_.HIGH']


def dsdt_legacy_irqs():
    """Both kinds of interrupt descriptors, all with numbers below 16."""
    return aml.table('DSDT', aml.scope(
        '\\_SB',
        aml.device('LEGA', hid('VALI0602'),
                   crs(aml.irq(12, edge=False, active_high=False, shared=True), aml.irq_no_flags(1),
                       aml.extended_interrupt(10, active_high=False), aml.extended_interrupt(11, level=False, shared=False)))))


def check_legacy_irqs(run):
    # The resource line does not show the kind of the descriptor.
    assert run.resources()['\\_SB_.LEGA']['irq'] == '12L-s,1E,10L-s,11E', run.resources()
    fixed = PRESENT | FIXED
    expected = [(12, fixed | LEVEL | LOW | SHARED | ISA_IRQ), (1, fixed | ISA_IRQ),
                (10, fixed | LEVEL | LOW | SHARED), (11, fixed)]
    query = run.requests['\\_SB_.LEGA']['query']
    for index, (line, flags) in enumerate(expected):
        assert query[index] == ['0', 'kind=%d' % FIXED_LINE, 'controller=%#x' % CONTROLLER, 'line=%d' % line, 'pin=-1',
                                'flags=%#x' % flags], (index, query[index])
        assert re.search(r'^resolve version=2 kind=1 line=%d flags=%#x$' % (line, flags), run.text, re.MULTILINE), line
    # The first line is attached with the flags that the driver got.
    attaches = re.findall(r'^attach (.*)$', run.text, re.MULTILINE)
    assert attaches[0].endswith(' line=12 flags=%#x' % expected[0][1]), attaches
    check_replaced_trigger(None)(run)


def check_legacy_isa_default(run):
    """The kernel returns other flags than the descriptor has."""
    # The resource line keeps what the descriptor says: IRQ 12 is level, active low.
    assert run.resources()['\\_SB_.LEGA']['irq'] == '12L-s,1E,10L-s,11E', run.resources()
    fixed = PRESENT | FIXED
    # The kernel is asked with the flags of the descriptor.
    asked = fixed | LEVEL | LOW | SHARED | ISA_IRQ
    assert re.search(r'^resolve version=2 kind=1 line=12 flags=%#x$' % asked, run.text, re.MULTILINE), run.text
    # Only the lines of legacy descriptors change.
    expected = [(12, fixed | SHARED | ISA_IRQ), (1, fixed | ISA_IRQ), (10, fixed | LEVEL | LOW | SHARED), (11, fixed)]
    query = run.requests['\\_SB_.LEGA']['query']
    for index, (line, flags) in enumerate(expected):
        assert query[index][3:] == ['line=%d' % line, 'pin=-1', 'flags=%#x' % flags], (index, query[index])
    # Every attach of the line has the returned flags, as the driver reserves with them.
    attaches = re.findall(r'^attach .* line=12 flags=(.*)$', run.text, re.MULTILINE)
    assert attaches and set(attaches) == {'%#x' % expected[0][1]}, attaches
    check_replaced_trigger('edge, active high')(run)


# The reservations of __Requests that take a free line: the first one, the one whose
# attach fails and the one after its cleanup.
NEW_RESERVATIONS = ('reserve', 'reserve-attach-fails', 'reserve-after-pending')


def check_replaced_trigger(used):
    """Checks the warnings about line 0 of LEGA, which is level, active low in the firmware.
    used says what the kernel uses, or is None when the bus must log nothing. The warning
    comes once in each new reservation. No query and no repeated request may log it."""
    def check(run):
        warning = ('log 2 acpi: line 0 of \\_SB_.LEGA (GSIV 12) is level, active low in the firmware, '
                   'but the kernel uses %s' % used)
        # The warnings between two answers of the test belong to the later one.
        answers, pending, total = {}, [], 0
        for line in run.text.splitlines():
            if 'but the kernel uses' in line:
                pending.append(line)
                total += 1
            elif line.startswith(('control ', 'query')):
                answers[' '.join(line.split(' ')[:2])] = pending
                pending = []
        assert 'query 0' in answers and 'control reserve-again' in answers, answers
        expected = {'control ' + name for name in NEW_RESERVATIONS} if used else set()
        for name, lines in answers.items():
            assert lines == ([warning] if name in expected else []), (name, lines)
        assert total == len(expected), total
    return check


def dsdt_usb3():
    """USB3 of the Zenbook as the design describes it ("What the Zenbook's
    tables hold"), rebuilt in synthetic AML: one register range of 0xFFFFF
    bytes at 0xA400000, nine interrupts with GSIV 164 first and two GpioIo
    pins. The other eight numbers are made up. Not taken from the laptop's
    tables."""
    return aml.table('DSDT', aml.scope(
        '\\_SB',
        aml.device('GIO0', hid('QCOM0F0F')),
        aml.device('USB3', hid('QCOM0FEE'), aml.name('_CID', aml.string('PNP0D15')),
                   aml.name('_UID', aml.integer(3)), aml.name('_CCA', aml.ZERO),
                   crs(aml.fixed_memory32(0xa400000, 0xfffff),
                       aml.extended_interrupt(164, shared=False),
                       aml.extended_interrupt(165, shared=False),
                       aml.extended_interrupt(166, level=False, shared=False, wake=True),
                       aml.extended_interrupt(167, level=False, shared=False, wake=True),
                       aml.extended_interrupt(168, level=False, shared=False, wake=True),
                       aml.extended_interrupt(169, level=False, shared=False, wake=True),
                       aml.extended_interrupt(170, shared=False),
                       aml.extended_interrupt(171, shared=False),
                       aml.extended_interrupt(172, shared=False),
                       aml.gpio_io('\\_SB.GIO0', 8), aml.gpio_io('\\_SB.GIO0', 9)),
                   aml.device('RHUB', adr(0)))))


def check_usb3(run):
    resources = run.resources()['\\_SB_.USB3']
    assert resources == {'mem': '0xa400000+0xfffff', 'io': '-',
                         'irq': '164L,165L,166Ew,167Ew,168Ew,169Ew,170L,171L,172L', 'conn': '2',
                         'unsupported': '0'}, resources
    assert run.connections('\\_SB_.USB3') == ['gpio-io \\_SB.GIO0 pins=8+1', 'gpio-io \\_SB.GIO0 pins=9+1']
    # The device with connections is published (D19), with its resources.
    assert run.roles()['\\_SB_.USB3'] == 'P'
    requests = run.requests['\\_SB_.USB3']
    first = requests['resources'][0]
    assert first[:2] == ['0', 'count=1'] and first[3].startswith('memory:0xa400000+0xfffff:'), first
    assert requests['query'][0] == ['0', 'kind=%d' % FIXED_LINE, 'controller=%#x' % CONTROLLER, 'line=164', 'pin=-1',
                                    'flags=%#x' % (PRESENT | FIXED | LEVEL)], requests['query']
    assert len(requests['query']) == 10 and requests['query'][9][0] == str(ENOTSUPPORTED)
    assert run.screen()[-1] == ('acpi: resources: 2 devices, memory 1, ports 0, interrupts 9 (extended SPI 0), '
                                'connections 2, unsupported 0, _CRS failed 0, without _CRS 1'), run.screen()[-1]


def dsdt_usb3_xhci():
    """USB3 as the xHCI driver meets it on the laptop (stage B4): the
    interrupt numbers and flags of the design's table (all shared, all but
    the first wake capable, 164 to 585 level, 788 to 791 edge), _CCA 0, USB4
    absent and a role switch host (PNP0CA1) next to it. Synthetic AML built
    from the facts in the design, not from the laptop's tables."""
    usb3_interrupts = [aml.extended_interrupt(164)]
    usb3_interrupts += [aml.extended_interrupt(number, wake=True) for number in (345, 586, 346, 585)]
    usb3_interrupts += [aml.extended_interrupt(number, level=False, wake=True) for number in (788, 789, 790, 791)]
    return aml.table('DSDT', aml.scope(
        '\\_SB',
        aml.device('GIO0', hid('QCOM0F0F')),
        aml.device('USB3', hid('QCOM0FEE'), aml.name('_CID', aml.string('PNP0D15')),
                   aml.name('_UID', aml.integer(3)), aml.name('_CCA', aml.ZERO),
                   crs(aml.fixed_memory32(0xa400000, 0xfffff), *usb3_interrupts,
                       aml.gpio_io('\\_SB.GIO0', 8), aml.gpio_io('\\_SB.GIO0', 184)),
                   aml.device('RHUB', adr(0), aml.device('MP0_', adr(1)), aml.device('MP1_', adr(2)),
                              aml.device('MP2_', adr(3)), aml.device('MP3_', adr(4)))),
        aml.device('USB4', hid('QCOM0FEF'), aml.name('_CID', aml.string('PNP0D15')), sta(0)),
        aml.device('URS0', hid('QCOM0F8B'), aml.name('_CID', aml.package(aml.string('PNP0CA1'),
                                                                          aml.string('QCOMFFE1'))),
                   aml.name('_CCA', aml.ZERO), crs(aml.fixed_memory32(0xa600000, 0xfffff)))))


def check_usb3_xhci(run):
    """What the xHCI driver gets for USB3: the published identity it binds
    by, one register range, interrupt 0 (GSIV 164, level, shared) as the
    line it asks for, and direct, non-coherent DMA with a 40-bit limit."""
    sb = '\\_SB_.'
    published = run.published()
    assert published[sb + 'USB3']['ids'] == 'QCOM0FEE,PNP0D15', published[sb + 'USB3']
    assert published[sb + 'URS0']['ids'] == 'QCOM0F8B,PNP0CA1,QCOMFFE1', published[sb + 'URS0']
    assert sb + 'USB4' not in published and run.roles()[sb + 'USB4'] == 'A', run.roles()
    resources = run.resources()[sb + 'USB3']
    assert resources == {'mem': '0xa400000+0xfffff', 'io': '-',
                         'irq': '164Ls,345Lsw,586Lsw,346Lsw,585Lsw,788Esw,789Esw,790Esw,791Esw',
                         'conn': '2', 'unsupported': '0'}, resources
    requests = run.requests[sb + 'USB3']
    first = requests['resources'][0]
    assert first[:2] == ['0', 'count=1'] and first[3].startswith('memory:0xa400000+0xfffff:'), first
    query = requests['query']
    assert len(query) == 10 and query[9][0] == str(ENOTSUPPORTED), query
    lines = [164, 345, 586, 346, 585, 788, 789, 790, 791]
    for index, line in enumerate(lines):
        flags = PRESENT | FIXED | SHARED | (LEVEL if index < 5 else 0)
        assert query[index] == ['0', 'kind=%d' % FIXED_LINE, 'controller=%#x' % CONTROLLER, 'line=%d' % line,
                                'pin=-1', 'flags=%#x' % flags], (index, query[index])
    # The driver's interrupt is index 0. Reserving and enabling it works.
    assert requests['control']['reserve'] == '0' and requests['control']['enable'] == '0', requests['control']
    # DMA: the description DMAOpen gets, through both bus operations. Direct
    # (route 0), non-coherent (cache 1), one range from 0 to the 40-bit limit.
    expected = ['0', 'route=0', 'limit=0xffffffffff', 'cache=1', 'ranges=1', '0+0x10000000000@0']
    assert requests['dma']['describe'] == expected, requests['dma']
    assert requests['dma']['prepare'] == expected, requests['dma']
    dma_lines = run.log(r'^acpi: dma \\_SB_\.USB3 ', level=0)
    assert dma_lines == ['acpi: dma \\_SB_.USB3 direct non-coherent limit=0xffffffffff'], dma_lines
    assert run.log(r'^acpi: dma: 3 devices, direct 1 \(non-coherent 1\), ', level=1), run.log(r'^acpi: dma: ')


# (name, DSDT, options, check)
SCENARIOS = [
    ('status', dsdt_status, [], check_status),
    ('identity', dsdt_identity, [], check_identity),
    ('companions', dsdt_companions, [], check_companions),
    ('console', dsdt_console, ['spcr=%#x' % SPCR, 'dbg2=%#x' % DBG2], check_console),
    ('no-console', dsdt_console, [], check_no_console),
    ('zenbook', dsdt_zenbook, ['spcr=0x894000'], check_zenbook),
    ('not-primary', dsdt_simple, ['not-primary'], check_not_primary),
    ('no-namespace', dsdt_simple, ['tables-fail'], check_no_namespace),
    ('publish-fails', dsdt_simple, ['publish-fails=\\_SB_.COM0'], check_publish_fails),
    ('root-fails', dsdt_simple, ['publish-fails=ACPI namespace'], check_root_fails),
    ('finish-fails', dsdt_simple, ['finish-fails'], check_finish_fails),
    ('off-thread', dsdt_simple, ['direct-collect'], check_off_thread),
    ('resources', dsdt_resources, ['request=\\_SB_.MEMS', 'fail-io=0x10001000'], check_memory_requests),
    ('interrupts', dsdt_resources, ['request=\\_SB_.IRQS', 'refuse-low'], check_interrupt_requests),
    ('usb3', dsdt_usb3, ['request=\\_SB_.USB3', 'refuse-low'], check_usb3),
    ('usb3-xhci', dsdt_usb3_xhci, ['request=\\_SB_.USB3', 'refuse-low', 'dma-direct=\\_SB_.USB3'],
     check_usb3_xhci),
]

# The scenarios of the x86 build: I/O ports and legacy IRQs are kept there.
X86_SCENARIOS = [
    ('ports', dsdt_ports, ['request=\\_SB_.COM1', 'request=\\_SB_.HIGH'], check_ports),
    ('legacy-irqs', dsdt_legacy_irqs, ['request=\\_SB_.LEGA'], check_legacy_irqs),
    ('legacy-isa-default', dsdt_legacy_irqs, ['request=\\_SB_.LEGA', 'isa-default'], check_legacy_isa_default),
    ('replaced-trigger', dsdt_legacy_irqs, ['request=\\_SB_.LEGA', 'change-flags=%#x' % LEVEL],
     check_replaced_trigger('edge, active low')),
    ('replaced-polarity', dsdt_legacy_irqs, ['request=\\_SB_.LEGA', 'change-flags=%#x' % LOW],
     check_replaced_trigger('level, active high')),
    ('replaced-other-flags', dsdt_legacy_irqs,
     ['request=\\_SB_.LEGA', 'change-flags=%#x' % (PRESENT | SHARED | FIXED | ISA_IRQ)], check_replaced_trigger(None)),
]


class Run:
    """What one run printed."""

    def __init__(self, text):
        self.text = text
        self.logs = []
        self.starts = {}
        self.publications = []
        self.direct = None
        self.requests = {}
        current = None
        for line in text.splitlines():
            parts = line.split(' ')
            if parts[0] == 'log':
                self.logs.append((int(parts[1]), ' '.join(parts[2:])))
            elif parts[0] == 'start':
                self.starts[parts[1]] = (int(parts[2]), int(parts[3]))
            elif parts[0] == 'again':
                self.starts['again ' + parts[1]] = (int(parts[2]), int(parts[3]))
            elif parts[0] == 'publish':
                fields = dict(part.split('=', 1) for part in parts[1:8])
                fields['name'] = line.split(' name=', 1)[1]
                fields['id'] = int(fields['id'])
                fields['parent'] = int(fields['parent'])
                fields['flags'] = int(fields['flags'])
                self.publications.append(fields)
            elif parts[0] == 'direct':
                self.direct = (int(parts[1]), int(parts[2]))
            elif parts[0] == 'request':
                current = self.requests.setdefault(parts[1], {})
            elif parts[0] in ('resources', 'resources-short', 'query-dirty'):
                if parts[0] == 'resources':
                    current.setdefault('resources', []).append(parts[1:])
                else:
                    current[parts[0]] = parts[1:]
            elif parts[0] == 'query':
                current.setdefault('query', {})[int(parts[1])] = parts[2:]
            elif parts[0] == 'control':
                current.setdefault('control', {})[parts[1]] = parts[2]
            elif parts[0] == 'dma':
                current.setdefault('dma', {})[parts[1]] = parts[2:]
        self.done = 'done' in text.splitlines()

    def log(self, pattern, level=None):
        return [text for lvl, text in self.logs if re.search(pattern, text) and (level is None or lvl == level)]

    def root(self):
        roots = [entry['id'] for entry in self.publications if entry['kind'] == 'generic']
        assert len(roots) == 1 and roots[0] == 1, self.publications
        return roots[0]

    def published(self):
        return {entry['name']: entry for entry in self.publications if entry['kind'] == 'acpi'}

    def traces(self):
        """The trace lines of the bus: path -> fields."""
        result = {}
        for text in self.log(r'^acpi: dev ', level=0):
            match = re.match(r'acpi: dev (\S) (\S+) ids=(\S+) uid=(\S+) sta=([0-9a-f]+) dep=(\d+) parent=(\S+)'
                             r'(?: \((.+)\))?$', text)
            assert match, text
            result[match[2]] = {'role': match[1], 'ids': match[3], 'uid': match[4], 'sta': match[5],
                                'dep': match[6], 'parent': match[7], 'reason': match[8]}
        return result

    def trace(self, path):
        return self.traces()[path]

    def roles(self):
        return {path: fields['role'] for path, fields in self.traces().items()}

    def resources(self):
        """The resource trace lines: path -> fields (mem, io, irq, conn and
        unsupported, or crs alone)."""
        result = {}
        for text in self.log(r'^acpi: res ', level=0):
            path, rest = text[len('acpi: res '):].split(' ', 1)
            result[path] = dict(field.split('=', 1) for field in rest.split(' '))
        return result

    def connections(self, path):
        prefix = 'acpi: conn %s ' % path
        return [text[len(prefix):] for text in self.log(r'^acpi: conn ', level=0) if text.startswith(prefix)]

    def screen(self):
        """The bus lines a screen shows (debug level and up), from the legend
        of the device list to the summary of the resources, the last line of
        the bus. Lines of later requests are left out."""
        lines = [text for level, text in self.logs if level >= 1]
        start = max(i for i, text in enumerate(lines) if text.startswith('acpi: devices as PATH:_HID:STATE'))
        end = [i for i, text in enumerate(lines) if i > start and text.startswith('acpi: resources: ')]
        return lines[start:end[0] + 1] if end else lines[start:]

    def summary(self):
        lines = self.log(r'^acpi: bus: ')
        assert len(lines) == 1, lines
        match = re.match(r'acpi: bus: (\d+) devices, published (\d+), kernel (\d+), companions (\d+), '
                         r'skipped (\d+), no ID (\d+), _STA hidden (\d+) below (\d+) failed (\d+), '
                         r'refused (\d+), with _DEP (\d+)$', lines[0])
        assert match, lines[0]
        names = ['devices', 'published', 'kernel', 'companions', 'skipped', 'no ID', 'hidden', 'below', 'failed',
                 'refused', 'with _DEP']
        return dict(zip(names, (int(value) for value in match.groups())))


def _compile(temporary, path, text, arch, tag):
    """Compiles one source for an architecture (arm64 or x86) into an object
    named after tag."""
    flags = osl.COMMON + osl.STRICT + DEVICED_FLAGS
    source = Path(temporary) / ('bus-%s-%s-%s' % (arch, tag, Path(path).name))
    source.write_text(osl.absolute_includes(text, path))
    output = source.with_suffix('.o')
    # The host is x86, so the x86 build needs no extra flags.
    extra = ARM64_FLAGS if path in DEVICED and arch == 'arm64' else []
    extra += EXTRA_INCLUDES if path in BUS_SOURCES + [TEST, b3.BINDING_FAKE] + n3.FAKES + s6.FAKES else []
    extra += n3.extra_flags(path) + s6.extra_flags(path)
    subprocess.run(flags + extra + ['-c', str(source), '-o', str(output)], check=True)
    return str(output)


def build(temporary, archive, replace=None, arch='arm64'):
    """Builds the test for arm64 (the AArch64 rules) or x86 (I/O ports and
    legacy IRQ descriptors). replace maps a source path to its changed text.
    The objects of unchanged sources are built once and reused."""
    replace = replace or {}
    objects = []
    for path in DEVICED + LAYER_SOURCES + [TEST, SCI_FAKE, b3.BINDING_FAKE] + n3.FAKES + s6.FAKES:
        if path in replace:
            objects.append(_compile(temporary, path, replace[path], arch, 'mutant'))
            continue
        cached = Path(temporary) / ('bus-%s-clean-%s' % (arch, Path(path).with_suffix('.o').name))
        if not cached.exists():
            _compile(temporary, path, (ROOT / path).read_text(), arch, 'clean')
        objects.append(str(cached))
    uuid = Path(temporary) / 'bus-utuuid.o'
    if not uuid.exists():
        subprocess.run(osl.COMMON + ['-w', '-DACPI_LIBRARY', '-UACPI_USE_LOCAL_CACHE', '-c', str(ROOT / UUID_SOURCE),
                                     '-o', str(uuid)], check=True)
    objects.append(str(uuid))
    binary = Path(temporary) / ('acpi-bus-test-' + arch)
    subprocess.run(osl.COMMON + osl.STRICT + objects + [str(archive), '-o', str(binary)], check=True)
    return binary


def run_binary(binary, dsdt, options, temporary, timeout=60):
    path = Path(temporary) / 'dsdt.aml'
    path.write_bytes(dsdt)
    return subprocess.run([str(binary), str(path)] + options, capture_output=True, text=True, timeout=timeout,
                          env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0'})


def run_scenarios(binary, temporary, check=True, scenarios=None):
    for name, dsdt, options, checker in SCENARIOS if scenarios is None else scenarios:
        try:
            result = run_binary(binary, dsdt(), options, temporary)
        except subprocess.TimeoutExpired:
            if check:
                raise SystemExit(f'scenario {name} did not finish')
            return False
        if result.returncode != 0:
            if check:
                raise SystemExit(f'scenario {name} failed ({result.returncode}):\n{result.stdout}{result.stderr}')
            return False
        run = Run(result.stdout)
        try:
            assert run.done, 'the test did not finish'
            checker(run)
        except (AssertionError, KeyError, ValueError, IndexError, TypeError) as error:
            if check:
                raise SystemExit(f'scenario {name}: {error!r}\n{result.stdout}')
            return False
        if check:
            print(f'scenario {name}: PASS', flush=True)
    return True


# Lines of bus/acpi/interrupts.c that several mutations change: the kernel is asked for
# a query, the answer of the query is written, and the line of an attach is filled in.
QUERY_RESOLVE = '    status = __ResolveController(interrupt, &result.ControllerID, &result.Line.AcpiConform);\n'
ANSWER_WRITTEN = '    *query = result;\n'
ATTACH_LINE = '    line.Line = interrupt.Gsiv;\n'
# The warning about a replaced trigger or polarity: its call, the flags it compares and
# the comparison.
TRIGGER_WARNING = '        __WarnReplacedTrigger(device, request->Index, &interrupt, line.Flags);\n'
TRIGGER_COMPARED = ('    const unsigned int triggerFlags = INTERRUPT_ACPICONFORM_TRIGGERMODE | '
                    'INTERRUPT_ACPICONFORM_POLARITY;')
TRIGGER_DIFFERS = '    if (((interrupt->AcpiConform ^ acpiConform) & triggerFlags) == 0) {'

# Each mutation puts a plausible mistake into a deviced source and must make
# a scenario fail: (source, text, replacement, reason).
MUTATIONS = [
    # The walk and _STA (D13).
    (DEVICES, '    status = AcpiWalkNamespace(\n        ACPI_TYPE_DEVICE,\n        ACPI_ROOT_OBJECT,\n'
              '        ACPI_UINT32_MAX,\n        __VisitDevice,\n        NULL,\n        &walk,\n        NULL\n    );',
     '    status = AcpiGetDevices(NULL, __VisitDevice, &walk, NULL);', 'AcpiGetDevices skips failed subtrees'),
    (DEVICES, '        node->Description.Status = __STA_MISSING;\n        return 0;',
     '        node->Description.Status = 0;\n        return 0;', 'a missing _STA reads 0'),
    (DEVICES, '        node->Role = AcpiNodeStatusFailed;\n        node->Failure = AcpiFormatException(status);\n'
              '        return 1;', '        return 0;', 'a failing _STA publishes the device'),
    (DEVICES, '    if ((value & ACPI_STA_DEVICE_PRESENT) || (value & ACPI_STA_DEVICE_FUNCTIONING)) {',
     '    if (value & ACPI_STA_DEVICE_PRESENT) {', 'functioning-only devices hide their children'),
    (DEVICES, '    if ((value & ACPI_STA_DEVICE_PRESENT) && (value & ACPI_STA_DEVICE_ENABLED)) {',
     '    if (value & ACPI_STA_DEVICE_PRESENT) {', 'disabled devices are published'),
    (DEVICES, '    if (node->Parent != ACPI_NODE_NONE &&\n', '    if (0 &&\n', 'children of absent devices are run'),
    (DEVICES, '    if (level == 1) {\n        status = AcpiGetName', '    if (0) {\n        status = AcpiGetName',
     'ACPICA\'s own \\_SB_ is listed'),
    # Identity.
    (DEVICES, '    if (length == 0 || length >= ACPI_DEVICE_MAX_ID) {', '    if (length == 0 || length > ACPI_DEVICE_MAX_ID) {',
     'an ID one byte too long is kept'),
    (DEVICES, '    if (length + 1 > ACPI_DEVICE_MAX_IDS - description->IdLength) {',
     '    if (length + 1 >= ACPI_DEVICE_MAX_IDS - description->IdLength) {', 'an ID that fits exactly is refused'),
    (DEVICES, "        if (id[i] <= ' ' || id[i] > '~') {", "        if (id[i] > '~') {", 'empty-looking IDs are kept'),
    (DEVICES, "    text[3] = hex[(id >> 12) & 0xF];", "    text[3] = hex[(id >> 8) & 0xF];",
     'EISA IDs are decoded wrong'),
    (DEVICES, '"%llu", (unsigned long long)object->Integer.Value);', '"%llx", (unsigned long long)object->Integer.Value);',
     'an integer _UID is not decimal'),
    (DEVICES, '        if (length >= sizeof(description->Uid)) {', '        if (length > sizeof(description->Uid)) {',
     'a _UID that does not fit is kept'),
    (DEVICES, '        for (UINT32 i = 0; i < object->Package.Count; i++) {\n'
              '            __AddIdObject(description, &object->Package.Elements[i], METHOD_NAME__CID);',
     '        for (UINT32 i = 0; i < 1 && i < object->Package.Count; i++) {\n'
     '            __AddIdObject(description, &object->Package.Elements[i], METHOD_NAME__CID);',
     'only the first _CID is kept'),
    (DEVICES, '    if (!pathFits) {\n        node->Role = AcpiNodeRefused;', '    if (0) {\n        node->Role = AcpiNodeRefused;',
     'a path that does not fit is published'),
    (DEVICES, '        node->Reason = status == AE_TYPE ? "bad _HID" : "_HID failed";',
     '        node->Reason = "bad _HID";', 'a failing _HID is reported as bad'),
    # Companions and ID rules (D14, D26).
    (DEVICES, '        node->Role = __ReadAddress(handle, node) ? AcpiNodeCompanion : AcpiNodeNoIdentity;',
     '        node->Role = AcpiNodeNoIdentity;', '_ADR-only devices are not companions'),
    (DEVICES, '        if (list->Nodes[index].Description.IdLength != 0) {', '        if (1) {',
     'a companion is kept with a port instead of its controller'),
    (DEVICES, '    { "PNP0A08",  AcpiNodeSkipped,       "PCI root" },\n', '', 'PCI Express roots are published'),
    (DEVICES, '    { "PNP0A03",  AcpiNodeSkipped,       "PCI root" },\n', '', 'PCI roots are published'),
    (DEVICES, '    { "PNP0C0F",  AcpiNodeSkipped,       "PCI link" },\n', '', 'PCI links are published'),
    (DEVICES, '    { "PNP0A05",  AcpiNodeSkipped,       "container" },\n', '', 'containers are published'),
    (DEVICES, '    { "ACPI0007", AcpiNodeSkipped,       "processor" },\n', '', 'processors are published'),
    (DEVICES, '    { "ACPI0013", AcpiNodeSkipped,       "GED" },\n', '', 'the GED is published'),
    (DEVICES, '    { "PNP0103",  AcpiNodeKernelManaged, "HPET" },', '    { "PNP0103",  AcpiNodePublished,     "HPET" },',
     'the HPET can be bound'),
    (DEVICES, '        offset += (uint32_t)strlen(id) + 1;\n    }\n    node->Role = AcpiNodePublished;',
     '        break;\n    }\n    node->Role = AcpiNodePublished;', 'rules ignore _CID'),
    (DEVICES, '    node->Dependencies = object->Package.Count;', '    node->Dependencies = 0;', '_DEP is not counted'),
    # The console (D26).
    (DEVICES, '    __ReadSpcr(&walk.Consoles);\n', '', 'the SPCR console can be bound'),
    (DEVICES, '    __ReadDbg2(&walk.Consoles);\n', '', 'the DBG2 console can be bound'),
    (DEVICES, 'consoles->Address[j] - range->Base < range->Length) {',
     'consoles->Address[j] - range->Base <= range->Length) {', 'a range next to the console holds it'),
    (RESOURCES, '    if (address.ProducerConsumer != ACPI_CONSUMER) {', '    if (0) {',
     'a forwarded window holds the console'),
    (DEVICES, '    if (node->Role == AcpiNodePublished && __HoldsConsole(', '    if (0 && __HoldsConsole(',
     'the console is never found'),
    # The AML thread (D12).
    (DEVICES, '    if (!AcpiAmlThreadIsCurrent()) {', '    if (0) {', 'the walk runs outside the AML thread'),
    (FIRMWARE + 'namespace.c', '            request->Status = AcpiDevicesCollect(&request->Devices);',
     '            request->Status = OS_EOK;', 'the walk is never run'),
    (FIRMWARE + 'namespace.c', '            memset(&request->Devices, 0, sizeof(request->Devices));\n', '',
     'the nodes stay in the request when the bus takes them, and are freed with it'),
    (FIRMWARE + 'namespace.c', '        case __NamespaceFailed:\n            return g_namespaceFailure;\n'
                               '        case __NamespaceNotLoaded:',
     '        case __NamespaceFailed:\n            return OS_ENOENT;\n        case __NamespaceNotLoaded:',
     'a failed namespace looks like no ACPI'),
    # Publication and the log.
    (BUS, '    if (info.Primary != OSFIRMWARE_ACPI) {', '    if (0) {', 'the bus runs when ACPI is not primary'),
    (BUS, '        case __AcpiBusPublished:\n        case __AcpiBusAbsent:\n            __DmStartupFromStatus(OS_EOK, result);\n'
          '            return;', '        case __AcpiBusPublished:\n        case __AcpiBusAbsent:\n            break;',
     'the bus publishes twice'),
    (BUS, '        if (g_acpiBus.DeviceIds[parent] != UUID_INVALID) {\n            return parent;',
     '        if (0) {\n            return parent;', 'every device hangs below the root'),
    (BUS, '        description.Flags |= ACPI_DEVICE_KERNEL_MANAGED;', '', 'kernel-managed devices are not marked'),
    (BUS, '        if (role == AcpiNodePublished || role == AcpiNodeKernelManaged) {',
     '        if (role == AcpiNodePublished) {', 'kernel-managed devices are not published'),
    (BUS_LOG, '        if (node->Role == AcpiNodeStatusFailed) {\n            WARNING(',
     '        if (node->Role == AcpiNodeStatusFailed) {\n            DEBUG(', 'a failed _STA is not a warning'),
    (BUS_LOG, '          counts[AcpiNodeHidden] + counts[AcpiNodeAbsent], counts[AcpiNodeBelowAbsent],',
     '          counts[AcpiNodeHidden], counts[AcpiNodeBelowAbsent],', 'absent devices are not counted'),
    (BUS_LOG, '    if (line->Used != 0 && line->Used + 1 + length > space) {',
     '    if (line->Used != 0 && line->Used + 1 + length > space + 100) {',
     'device lines are not wrapped'),
    (BUS_LOG, '    __LogKernelManaged(nodes);\n    __LogSummary(nodes);', '    __LogSummary(nodes);\n    __LogKernelManaged(nodes);',
     'the summary is not the last line'),
    # The resources of _CRS (stage B2).
    (RESOURCES, '(uint64_t)resource->Data.Memory24.Minimum << 8,', '(uint64_t)resource->Data.Memory24.Minimum,',
     '24-bit memory is read in bytes'),
    (RESOURCES, 'resource->Data.FixedMemory32.AddressLength);', '0x1000);', 'a length is rounded to a page'),
    (RESOURCES, '    if (resources->RangeCount == ACPI_RESOURCES_MAX_RANGES) {',
     '    if (resources->RangeCount == ACPI_RESOURCES_MAX_RANGES - 1) {', 'only 7 ranges are kept'),
    (RESOURCES, '    if (length == 0) {\n        return;\n    }\n', '', 'a range of length 0 is kept'),
    (RESOURCES, '#if defined(__i386__) || defined(__amd64__)\n    __AddRange(decode, AcpiRangePort',
     '#if 1\n    __AddRange(decode, AcpiRangePort', 'ports are kept on AArch64'),
    (RESOURCES, 'descriptor->ProducerConsumer != ACPI_CONSUMER || descriptor->ResourceSource.StringLength != 0',
     '0 || descriptor->ResourceSource.StringLength != 0', 'a produced interrupt is kept'),
    (RESOURCES, '|| descriptor->ResourceSource.StringLength != 0 ||', '|| 0 ||',
     'an interrupt of another controller is kept'),
    (RESOURCES, '    if (triggering == ACPI_LEVEL_SENSITIVE) {', '    if (triggering == ACPI_EDGE_SENSITIVE) {',
     'the trigger is inverted'),
    (RESOURCES, '        flags |= INTERRUPT_ACPICONFORM_POLARITY;\n', '', 'active low is lost'),
    (RESOURCES, '        flags |= INTERRUPT_ACPICONFORM_SHAREABLE;\n', '', 'sharing is lost'),
    (RESOURCES, '    interrupt->WakeCapable = wakeCapable == ACPI_WAKE_CAPABLE ? 1 : 0;',
     '    interrupt->WakeCapable = 0;', 'wake is not recorded'),
    (RESOURCES, '    for (uint8_t i = 0; i < count; i++) {', '    for (uint8_t i = 0; i < 1 && i < count; i++) {',
     'only the first number of a descriptor is kept'),
    (RESOURCES, '        kind = AcpiConnectionGpioIo;', '        kind = AcpiConnectionGpioInterrupt;',
     'GpioIo is kept as GpioInt'),
    (RESOURCES, '    connection->PinCount = descriptor->PinTableLength;', '    connection->PinCount = 1;',
     'the pin count is lost'),
    (RESOURCES, '                connection->Address = resource->Data.I2cSerialBus.SlaveAddress;',
     '                connection->Address = 0;', 'the I2C address is lost'),
    (RESOURCES, '    used = __TemplateLength(data, length);', '    used = length;',
     'a template without an end tag is accepted'),
    (RESOURCES, '        __SetFailure(resources, AcpiResourcesRefused, status);',
     '        __SetFailure(resources, AcpiResourcesFailed, status);', 'a bad template counts as a failed method'),
    (RESOURCES, '    if (ACPI_FAILURE(status)) {\n        resources->State = AcpiResourcesNoMethod;',
     '    if (0) {\n        resources->State = AcpiResourcesNoMethod;', 'a missing _CRS counts as failed'),
    (DEVICES, '    if (node->Role != AcpiNodePublished && node->Role != AcpiNodeKernelManaged) {\n        return AE_OK;',
     '    if (node->Role != AcpiNodePublished) {\n        return AE_OK;', 'kernel-managed devices have no resources'),
    (DEVICES, '    if (node->Role != AcpiNodePublished && node->Role != AcpiNodeKernelManaged) {\n        return AE_OK;',
     '    if (0) {\n        return AE_OK;', 'hidden devices run _CRS'),
    (BUS_LOG, '            WARNING("acpi: _CRS of %s failed', '            DEBUG("acpi: _CRS of %s failed',
     'a failed _CRS is not a warning'),
    (BUS_LOG, '            case AcpiResourcesFailed:\n            case AcpiResourcesRefused:\n                failed++;',
     '            case AcpiResourcesFailed:\n                failed++;\n                break;\n'
     '            case AcpiResourcesRefused:', 'a refused _CRS is not counted'),
    (BUS_LOG, '#define __EXTENDED_SPI_COUNT 1024U', '#define __EXTENDED_SPI_COUNT 0U', 'extended SPIs are not counted'),
    (BUS_LOG, '    __LogResourceFailures(nodes);\n    __LogResourceSummary(nodes);',
     '    __LogResourceSummary(nodes);\n    __LogResourceFailures(nodes);',
     'the resource summary is not the last line'),
    (BUS, '    AcpiBusLogDevices(&g_acpiBus.Nodes);\n    if (status != OS_EOK) {\n        __Fail(status, result);\n'
          '        return;\n    }\n',
     '    if (status != OS_EOK) {\n        __Fail(status, result);\n        return;\n    }\n'
     '    AcpiBusLogDevices(&g_acpiBus.Nodes);\n', 'a failed publication logs no devices'),
    (BUS, '    registration.Bus.Operations = &g_acpiDeviceOperations;\n', '', 'devices get no bus operations'),
    # The requests (stage B2).
    (BUS_DEVICE, '        if (device->Io[i].Id != UUID_INVALID) {\n            continue;',
     '        if (0) {\n            continue;', 'I/O spaces are made again on every request'),
    (BUS_DEVICE, '    answer.Count = resources->RangeCount + device->WindowCount;', '    answer.Count = 1;',
     'only one range is answered'),
    (BUS_DEVICE, '    if (buffer == NULL || length != sizeof(struct DeviceResources)) {', '    if (buffer == NULL) {',
     'a short resources buffer is written'),
    (BUS_INTERRUPTS, '        .Kind = InterruptLineSourceGsiv', '        .Kind = InterruptLineSourceDeviceTree',
     'the line is resolved as a Device Tree line'),
    (BUS_INTERRUPTS, '        .AcpiConform = interrupt->AcpiConform,', '        .AcpiConform = 0,',
     'the kernel does not see the trigger and polarity'),
    (BUS_INTERRUPTS, '    if (index < resources->InterruptCount) {', '    if (index <= resources->InterruptCount) {',
     'a query past the last line is read'),
    (BUS_INTERRUPTS, ANSWER_WRITTEN,
     '    result.Line.AcpiConform = INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_FIXED;\n' + ANSWER_WRITTEN,
     'the answer loses the trigger'),
    (BUS_INTERRUPTS, ATTACH_LINE, ATTACH_LINE + '    line.Flags = 0;\n', 'the attach has no flags'),
    (BUS_INTERRUPTS, QUERY_RESOLVE, QUERY_RESOLVE + '    query->Line.AcpiConform = result.Line.AcpiConform;\n',
     'a refused query changes the flags of the driver'),
    (BUS_INTERRUPTS, QUERY_RESOLVE, QUERY_RESOLVE + '    query->ControllerID = result.ControllerID;\n',
     'a refused query changes the controller of the driver'),
    (BUS_INTERRUPTS, 'query->Index, device->Node->Description.Path, interrupt->Gsiv, interrupt->AcpiConform, status);',
     'query->Index, device->Node->Description.Path, interrupt->Gsiv, result.Line.AcpiConform, status);',
     'the line of a refused query does not show the flags of the descriptor'),
    (LEASES, '(lease->Allocation != request->Allocation || lease->Principal != principal)) {',
     '(lease->Allocation != request->Allocation)) {', 'another process takes a held line'),
    (LEASES, '    lease->State = DmInterruptLeasePending;', '    lease->State = DmInterruptLeaseFree;',
     'an uncertain attach frees the line'),
    (LEASES, '    if (lease != NULL && lease->Principal != principal) {', '    if (0) {',
     'another process enables an allocation'),
    (LEASES, '    if (status == OS_EBUSY) {\n        return OS_EUNKNOWN;', '    if (0) {\n        return OS_EUNKNOWN;',
     'a busy attach tells the driver nothing changed'),
    (LEASES, '    if (request->Index) {', '    if (0) {', 'later operations take an index'),
    (LEASES, '            __LeaseClear(lease);\n        }\n        return OS_EOK;', '        }\n        return OS_EOK;',
     'a release keeps the lease'),
]

# Mutations of the x86 descriptors, checked with the x86 build.
X86_MUTATIONS = [
    (RESOURCES, '        descriptor->Interrupts,\n        sizeof(uint8_t),', '        descriptor->Interrupts,\n        sizeof(uint32_t),',
     'legacy IRQ numbers are read as 32-bit'),
    (RESOURCES, '__AddPorts(decode, resource->Data.Io.Minimum, resource->Data.Io.AddressLength);',
     '__AddPorts(decode, resource->Data.Io.Minimum, 1);', 'the length of an IO descriptor is lost'),
    (RESOURCES, '#if defined(__i386__) || defined(__amd64__)\n    if (descriptor->Polarity == ACPI_ACTIVE_BOTH) {',
     '#if 0\n    if (descriptor->Polarity == ACPI_ACTIVE_BOTH) {', 'legacy IRQs are dropped on x86'),
    (RESOURCES, ' |\n            INTERRUPT_ACPICONFORM_ISA_IRQ,', ',', 'the line of a legacy descriptor is not marked'),
    (RESOURCES, '        sizeof(uint32_t),\n        descriptor->InterruptCount,\n'
                '        __ConformFlags(descriptor->Triggering, descriptor->Polarity, descriptor->Shareable),',
     '        sizeof(uint32_t),\n        descriptor->InterruptCount,\n'
     '        __ConformFlags(descriptor->Triggering, descriptor->Polarity, descriptor->Shareable) |\n'
     '            INTERRUPT_ACPICONFORM_ISA_IRQ,', 'the line of an Interrupt() descriptor is marked as an ISA IRQ'),
    (BUS_INTERRUPTS, ANSWER_WRITTEN,
     '    result.Line.AcpiConform &= ~INTERRUPT_ACPICONFORM_ISA_IRQ;\n' + ANSWER_WRITTEN,
     'the driver does not get the mark of a legacy descriptor'),
    (BUS_INTERRUPTS, ATTACH_LINE, ATTACH_LINE + '    line.Flags &= ~INTERRUPT_ACPICONFORM_ISA_IRQ;\n',
     'the attach does not get the mark of a legacy descriptor'),
    # The flags that the kernel returns (the legacy-isa-default scenario).
    (BUS_INTERRUPTS, ANSWER_WRITTEN,
     '    result.Line.AcpiConform = interrupt->AcpiConform;\n' + ANSWER_WRITTEN,
     'the driver gets the flags of the descriptor'),
    (BUS_INTERRUPTS, ATTACH_LINE, ATTACH_LINE + '    line.Flags = interrupt.AcpiConform;\n',
     'the line is attached with the flags of the descriptor'),
    (BUS_LOG, '(interrupt->AcpiConform & INTERRUPT_ACPICONFORM_TRIGGERMODE) ? \'L\' : \'E\',',
     '(interrupt->AcpiConform & (INTERRUPT_ACPICONFORM_TRIGGERMODE | INTERRUPT_ACPICONFORM_ISA_IRQ)) == '
     'INTERRUPT_ACPICONFORM_TRIGGERMODE ? \'L\' : \'E\',',
     'the resource line does not show the trigger of the descriptor'),
    # The warning about a line whose trigger or polarity the kernel replaces.
    (BUS_INTERRUPTS, TRIGGER_WARNING, '', 'a replaced trigger or polarity is not logged'),
    (BUS_INTERRUPTS, TRIGGER_COMPARED, TRIGGER_COMPARED.replace('INTERRUPT_ACPICONFORM_TRIGGERMODE | ', ''),
     'a replaced trigger alone is not logged'),
    (BUS_INTERRUPTS, TRIGGER_COMPARED, TRIGGER_COMPARED.replace(' | INTERRUPT_ACPICONFORM_POLARITY', ''),
     'a replaced polarity alone is not logged'),
    (BUS_INTERRUPTS, TRIGGER_COMPARED, TRIGGER_COMPARED.replace(';', ' | INTERRUPT_ACPICONFORM_SHAREABLE;'),
     'a change of the sharing is logged as another trigger'),
    (BUS_INTERRUPTS, TRIGGER_COMPARED, TRIGGER_COMPARED.replace(';', ' | INTERRUPT_ACPICONFORM_PRESENT;'),
     'a change of the present flag is logged as another trigger'),
    (BUS_INTERRUPTS, TRIGGER_DIFFERS, '    if (triggerFlags == 0) {', 'equal flags are logged as another trigger'),
    (BUS_INTERRUPTS, '    if (!DmInterruptLeaseInUse(&lines->Leases[request->Index])) {', '    if (1) {',
     'a repeated request logs the replaced trigger again'),
    (BUS_INTERRUPTS, ANSWER_WRITTEN,
     ANSWER_WRITTEN + '    __WarnReplacedTrigger(device, result.Index, interrupt, result.Line.AcpiConform);\n',
     'a query logs the replaced trigger'),
    (BUS_INTERRUPTS, '__GetTriggerName(interrupt->AcpiConform), __GetTriggerName(acpiConform));',
     '__GetTriggerName(acpiConform), __GetTriggerName(interrupt->AcpiConform));',
     'the warning swaps the firmware and the kernel'),
    (BUS_DEVICE, '    if (range->Base > __PORT_LIMIT || range->Length - 1 > __PORT_LIMIT - range->Base) {',
     '    if (range->Base > __PORT_LIMIT || range->Length > __PORT_LIMIT - range->Base) {',
     'the last port can\'t be used'),
]


def run_dsdt(path, options):
    """Runs the bus over a DSDT of a firmware dump and prints what the screen
    would show, with the counts."""
    with tempfile.TemporaryDirectory(prefix='vali-acpi-bus-') as temporary:
        archive = osl.compile_acpica(temporary)
        binary = build(temporary, archive)
        result = run_binary(binary, Path(path).read_bytes(), ['any-memory'] + options, temporary, timeout=600)
        run = Run(result.stdout)
        print(f'exit code {result.returncode}, finished {run.done}')
        if result.returncode != 0:
            print(result.stderr[-4000:])
        print('steps', run.starts)
        print(f'published {len(run.published())}')
        for line in run.screen():
            print(line)
        # The resources of each device, which only the serial port shows.
        print('serial lines of the resources:')
        for line in run.log(r'^acpi: (res|conn) ', level=0):
            print(line)
        return 0 if result.returncode == 0 and run.done else 1


# Stage B3: driver binding and the DMA properties (acpi_bus_b3.py).
SCENARIOS += b3.SCENARIOS
# What the xHCI driver gets for USB3 (the usb3-xhci scenario, stage B4).
MUTATIONS += [
    (b3.BUS_DMA, '    dma.CachePolicy = coherent != 0 ? DmDmaCacheCoherent : DmDmaCacheNonCoherent;',
     '    dma.CachePolicy = DmDmaCacheCoherent;', 'a device with _CCA 0 is described as coherent'),
    (b3.BUS_DMA, '    result.Map.Ranges[0].Length = dma->AddressLimit == UINT64_MAX ? UINT64_MAX : dma->AddressLimit + 1;',
     '    result.Map.Ranges[0].Length = dma->AddressLimit;', 'the DMA range ends one byte below the limit'),
]
MUTATIONS += b3.MUTATIONS
# Stage N3 of docs/acpi-input-design.md: connections, waits and routed lines
# (acpi_bus_n3.py).
SCENARIOS += n3.SCENARIOS
MUTATIONS += n3.MUTATIONS


# The cleanup after a driver whose process ended (__AcpiDriverLost in
# services/deviced/bus/acpi/device.c). ECKB has one routed GpioInt line,
# GIO0 is a GPIO controller with a register window, and the driver of each
# reserves two lines at most (allocations 300 and 301 of process 7).
LOST_ECKB, LOST_GIO0 = n3.SB + 'ECKB', n3.SB + 'GIO0'
LOST_SETUP = [n3.WINDOW, 'enable=' + LOST_GIO0 + ':1', 'enable=\\_SB_.IC20:8', 'driver=' + LOST_ECKB,
              'driver=' + LOST_GIO0, 'refuse-low']


def _lost_events(run, first, last):
    """The kernel closes, the pin requests, the controller ends and the
    window removals between two printed lines."""
    lines = run.text.splitlines()
    return [line for line in lines[lines.index(first) + 1:lines.index(last)]
            if line.split(' ')[0] in ('close', 'disconnect', 'connect', 'controller', 'io')]


def _lost_window(run):
    """The ID of GIO0's register window, which its driver's resources
    request registered."""
    lines = run.text.splitlines()
    return [line for line in lines if line.startswith('io memory base=0xb220000 ')][0].split('id=')[1]


def check_lost_driver(run):
    """The kernel has removed the groups of the ended process, so every
    close answers OS_ENOENT, which counts as released. ECKB's line goes and
    its pin is disconnected. GIO0's controller ends, its lines go, its window
    is removed, and both devices are back in the stopped stage. Nothing is
    logged as an error."""
    published = run.published()
    eckb, gio0 = published[LOST_ECKB]['id'], published[LOST_GIO0]['id']
    lines = run.text.splitlines()
    assert 'driver %s stage=0 resources=0' % LOST_ECKB in lines, lines
    assert 'driver-reserve %s 0 0' % LOST_ECKB in lines, lines
    assert 'driver-reserve %s 1 0' % LOST_GIO0 in lines, lines
    lost_eckb = 'lost %s stage=0 windows=0 leases=0' % LOST_ECKB
    lost_gio0 = 'lost %s stage=0 windows=0 leases=0' % LOST_GIO0
    assert _lost_events(run, 'driver-reserve %s 1 0' % LOST_GIO0, lost_eckb) == [
        'close allocation=300 principal=7 device=%d' % eckb, 'disconnect \\_SB_.GIO0 pin=0x2c0 0'], \
        _lost_events(run, 'driver-reserve %s 1 0' % LOST_GIO0, lost_eckb)
    assert lines[lines.index(lost_eckb) + 1] == 'lost-route %s 0 line=0' % LOST_ECKB, lines
    assert _lost_events(run, lost_eckb, lost_gio0) == [
        'controller end \\_SB_.GIO0', 'close allocation=300 principal=7 device=%d' % gio0,
        'close allocation=301 principal=7 device=%d' % gio0, 'io destroy id=%s' % _lost_window(run)], \
        _lost_events(run, lost_eckb, lost_gio0)
    assert run.log(r'', level=3) == [], run.log(r'', level=3)


def check_lost_driver_refused(run):
    """The kernel refuses every close (OS_EBUSY). Each lease stays and is
    logged, the next one is still tried, and a line that is still leased
    keeps its pin connected. The controller still ends, the window is still
    removed and the stage is still stopped. The driver's own release later
    frees the lines and disconnects the pin."""
    published = run.published()
    gio0 = published[LOST_GIO0]['id']
    lines = run.text.splitlines()
    lost_eckb = 'lost %s stage=0 windows=0 leases=1' % LOST_ECKB
    lost_gio0 = 'lost %s stage=0 windows=0 leases=2' % LOST_GIO0
    assert lines[lines.index(lost_eckb) + 1] == 'lost-route %s 0 line=1' % LOST_ECKB, lines
    assert [event for event in _lost_events(run, 'driver-reserve %s 1 0' % LOST_GIO0, lost_eckb)
            if not event.startswith('close ')] == [], lines
    assert _lost_events(run, lost_eckb, lost_gio0) == [
        'controller end \\_SB_.GIO0', 'close allocation=300 principal=7 device=%d' % gio0,
        'close allocation=301 principal=7 device=%d' % gio0, 'io destroy id=%s' % _lost_window(run)], \
        _lost_events(run, lost_eckb, lost_gio0)
    assert run.log(r'stays reserved', level=3) == [
        'acpi: line 0 of %s, allocation 300 of process 7, stays reserved (%d)' % (LOST_ECKB, EBUSY),
        'acpi: line 0 of %s, allocation 300 of process 7, stays reserved (%d)' % (LOST_GIO0, EBUSY),
        'acpi: line 1 of %s, allocation 301 of process 7, stays reserved (%d)' % (LOST_GIO0, EBUSY)], \
        run.log(r'stays reserved')
    assert 'driver-release %s 0 0' % LOST_ECKB in lines, lines
    assert _lost_events(run, lost_gio0, 'driver-release %s 0 0' % LOST_ECKB)[-1] == \
        'disconnect \\_SB_.GIO0 pin=0x2c0 0', lines


def check_lost_driver_unknown_pin(run):
    """The driver released its line, but the disconnect of its pin failed,
    so the pin is in the unknown state with no lease. The cleanup
    disconnects it again."""
    lines = run.text.splitlines()
    lost = 'lost %s stage=0 windows=0 leases=0' % LOST_ECKB
    assert _lost_events(run, 'driver-reserve %s 0 0' % LOST_ECKB, 'driver-release %s 0 0' % LOST_ECKB)[-2:] == [
        'close allocation=300 principal=7 device=%d' % run.published()[LOST_ECKB]['id'],
        'disconnect \\_SB_.GIO0 pin=0x2c0 %d' % n3.ETIMEOUT], lines
    assert _lost_events(run, 'driver-release %s 0 0' % LOST_ECKB, lost) == [
        'disconnect \\_SB_.GIO0 pin=0x2c0 0'], _lost_events(run, 'driver-release %s 0 0' % LOST_ECKB, lost)
    assert lines[lines.index(lost) + 1] == 'lost-route %s 0 line=0' % LOST_ECKB, lines


SCENARIOS += [
    ('lost-driver', n3.dsdt_input, LOST_SETUP + ['close=%d' % ENOENT, 'lost=' + LOST_ECKB, 'lost=' + LOST_GIO0],
     check_lost_driver),
    ('lost-driver-refused', n3.dsdt_input, LOST_SETUP + ['close=%d' % EBUSY, 'lost=' + LOST_ECKB,
                                                         'lost=' + LOST_GIO0, 'close=0', 'release=' + LOST_ECKB],
     check_lost_driver_refused),
    ('lost-driver-unknown-pin', n3.dsdt_input, ['enable=' + LOST_GIO0 + ':1', 'enable=\\_SB_.IC20:8',
                                                'disconnect-fails-once', 'driver=' + LOST_ECKB,
                                                'release=' + LOST_ECKB, 'lost=' + LOST_ECKB, 'refuse-low'],
     check_lost_driver_unknown_pin),
]
MUTATIONS += [
    (BUS_DEVICE, '    .PrepareDma = __AcpiPrepareDma,\n    .DriverLost = __AcpiDriverLost\n',
     '    .PrepareDma = __AcpiPrepareDma\n', 'the bus has no cleanup after a lost driver'),
    (BUS_DEVICE, '    DmDependencyLock();\n    DmControllerEnd(&device->Consumer);\n    DmDependencyUnlock();\n',
     '', 'the controller of a lost driver keeps working'),
    (BUS_DEVICE, '    DmDependencyLock();\n    DmControllerEnd(&device->Consumer);\n    DmDependencyUnlock();\n',
     '    DmControllerEnd(&device->Consumer);\n', 'the controller of a lost driver ends without the dependency lock'),
    (BUS_DEVICE, '    AcpiInterruptsRelease(device);\n', '', 'the lines of a lost driver stay reserved'),
    (BUS_DEVICE, '    status = __RemoveWindows(device);\n    if (status != OS_EOK) {\n        ERROR("acpi: %s keeps',
     '    status = OS_EOK;\n    if (status != OS_EOK) {\n        ERROR("acpi: %s keeps',
     'the register windows of a lost driver stay'),
    (BUS_DEVICE, '    device->Stage = AcpiBusStageStopped;\n    usched_mtx_unlock(&device->Lock);\n}',
     '    usched_mtx_unlock(&device->Lock);\n}', 'a device whose driver was lost stays prepared'),
    (BUS_INTERRUPTS, '                  i, device->Node->Description.Path, request.Allocation, principal, status);\n        }',
     '                  i, device->Node->Description.Path, request.Allocation, principal, status);\n'
     '            return;\n        }', 'the release of the lines of a lost driver stops at the first failure'),
    (BUS_INTERRUPTS, '        principal = device->Leases[i].Principal;', '        principal = *device->DeviceId;',
     'the lines of a lost driver are released for another process'),
    (BUS_INTERRUPTS, '        if (device->Routes[r].Line == AcpiRouteLineIdle || DmInterruptLeaseInUse(&device->Leases[first + r])) {',
     '        if (first + r < UINT32_MAX) {', 'a pin whose disconnect failed stays connected after its driver was lost'),
    (BUS_INTERRUPTS, '        if (device->Routes[r].Line == AcpiRouteLineIdle || DmInterruptLeaseInUse(&device->Leases[first + r])) {',
     '        if (device->Routes[r].Line == AcpiRouteLineIdle || first + r == UINT32_MAX) {',
     'the pin of a line that is still leased is disconnected'),
    (LEASES, '    if (status == OS_EOK || status == OS_ENOENT) {\n        if (status == OS_ENOENT) {',
     '    if (status == OS_EOK) {\n        if (status == OS_ENOENT) {',
     'a group the kernel removed with the process counts as still attached'),
]

# The evaluation of an object of a device for its driver
# (acpi_bus_evaluate.py). Its scenarios come last, as they wait for AML that
# sleeps.
SCENARIOS += s6.SCENARIOS
MUTATIONS += s6.MUTATIONS


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation-check', action='store_true')
    parser.add_argument('--dsdt', help='a DSDT file of a firmware dump, for a local check against real firmware')
    parser.add_argument('--spcr', help='the SPCR console address of the dump, with --dsdt')
    parser.add_argument('--dbg2', help='the DBG2 serial port address of the dump, with --dsdt')
    args = parser.parse_args()

    if args.dsdt:
        options = (['spcr=' + args.spcr] if args.spcr else []) + (['dbg2=' + args.dbg2] if args.dbg2 else [])
        raise SystemExit(run_dsdt(args.dsdt, options))

    with tempfile.TemporaryDirectory(prefix='vali-acpi-bus-') as temporary:
        archive = osl.compile_acpica(temporary)
        run_scenarios(build(temporary, archive), temporary, check=True)
        run_scenarios(build(temporary, archive, arch='x86'), temporary, check=True, scenarios=X86_SCENARIOS)
        if not args.mutation_check:
            return
        for path, old, new, reason in MUTATIONS + X86_MUTATIONS:
            original = (ROOT / path).read_text()
            assert original.count(old) == 1, reason
            arch = 'x86' if (path, old, new, reason) in X86_MUTATIONS else 'arm64'
            try:
                binary = build(temporary, archive, {path: original.replace(old, new)}, arch=arch)
            except subprocess.CalledProcessError:
                raise SystemExit('mutation does not build: ' + reason)
            scenarios = X86_SCENARIOS if arch == 'x86' else SCENARIOS
            assert not run_scenarios(binary, temporary, check=False, scenarios=scenarios), \
                'mutation not caught: ' + reason
            print('Rejected mutation:', reason, flush=True)
        print(f'{len(MUTATIONS) + len(X86_MUTATIONS)} mutations rejected')


if __name__ == '__main__':
    main()
