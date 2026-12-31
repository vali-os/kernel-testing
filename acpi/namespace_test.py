#!/usr/bin/env python3
"""Check deviced's ACPI namespace code on a POSIX host with the real ACPICA.

namespace_test.c is linked with the ACPICA core from librt/libacpi, the
userspace OS layer (osvaliu*.c) and the namespace files of
services/deviced/firmware/acpi, built as for generic AArch64. The kernel is
faked (namespace_test.c). This runner writes a synthetic DSDT with aml.py for
each scenario, runs the test with it and checks what deviced logged and
answered:

  pci       PCI roots, bus ranges and windows, a root that _STA hides, _PRT
            with a link device, a direct GSI and a link that is refused, a
            route behind a bridge, PCI_Config through ECAM from the MCFG,
            _CCA with direct and translated DMA from FirmwareDmaQuery, and
            _OSC and _OSI.
  dma       _CCA 0 against coherent tables, a missing _CCA, a _DMA object,
            and tables that disagree with _CCA.
  failures  a failing _INI, a failing _STA, a load-time reference to a
            missing name, operation regions without a handler (embedded
            controller, GPIO), firmware RAM and refused kernel RAM. The load
            goes on and the summary line counts the failures.
  bad-root  two roots with overlapping buses: the later one is left out.
  bad-windows    a root with a wrong bus range is left out. Windows with a
                 wrong length, windows that overlap, windows that can't be
                 used and a window of an earlier root cost only themselves,
                 and translated DMA keeps out of them.
  repeat-page    AML reads one configuration page twice and writes it.
                 Each access registers the page and removes it again, and
                 the fake kernel refuses a page that is still registered,
                 so a registration that is not removed fails the next one.
  ecam-refused   the kernel refuses the ECAM page (someone else than a host
                 of deviced holds it): the access fails with one line.
  host           a registered PCI host covers the bus: AML goes through the
                 host and registers nothing.
  host-limit     the host is a legacy one: a register above 255 is refused
                 with one line.
  host-other-bus the host covers other buses: AML maps per access.
  no-tables the table step could not start: no namespace, no roots.
  timeout        the first _PRT of a root waits 3 seconds, longer than the
                 PCI query may take (1 second in the test build). That query
                 gives up with OS_ETIMEOUT, a query queued behind it gives up
                 on its own deadline without ever running, the late _PRT ends
                 and its request is freed by the AML thread (LeakSanitizer is
                 on), and a query after that is answered as usual.
  load-timeout   an _INI waits 6 seconds, longer than the namespace load may
                 take (4 seconds in the test build). The load fails with
                 OS_ETIMEOUT, and once the AML thread goes on, the PCI
                 configuration access of the next _INI is refused.

The x86 scenarios build the same files for x86, with a full FADT (PM1 and
GPE blocks in I/O ports) and a DSDT shaped like QEMU q35's:

  x86-links      \_PIC(1) runs once and before any _PRT is read, so the
                 I/O APIC routes are used. Link devices: one without a
                 current IRQ gets the least used IRQ of its _PRS through
                 _SRS (once, though two routes name it), one keeps its
                 current IRQ, an Extended IRQ link like q35's GSIx, and a
                 link without _PRS. Direct GSIs are active low. \_S5 is
                 handed to the kernel once. The SCI handler is never
                 installed, the GPE and PM1 enable bits are cleared, and one
                 line says the ACPI events are off. The power-off
                 preparation runs _PTS(5), turns the GPEs off again and
                 clears the fixed event status bits.
  x86-no-s5      no \_S5: nothing is handed over, and the power-off
                 preparation runs nothing.
  x86-bad-s5     an empty \\_S5 package: the same.
  x86-refused    the kernel refuses the values: the preparation runs nothing.
  x86-ports      no MCFG: segment 0 goes through the ports 0xCF8 and 0xCFC,
                 registered per access, with the address format of the
                 kernel and the byte lane of the data port. A register above
                 255 and segment 1 are not covered.
  x86-ports-host no MCFG, and the legacy host covers the bus: AML goes
                 through the host and never registers the ports.
  x86-pts-timeout _PTS waits 3 seconds, longer than the power-off
                 preparation may take (1 second in the test build): it gives
                 up with OS_ETIMEOUT.

Every scenario checks that deviced queued the AML thread as a detached job
and the SCI job (x86) as a job of the main unit, both with the default stack.

--dsdt <file> loads a DSDT from a firmware dump instead (any address maps as
zeroed memory) and prints the summary line. It is meant for a local
robustness check; never commit such a file.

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

ROOT = osl.ROOT
LAYER = osl.LAYER
# The platform _OSC needs AcpiUtConvertStringToUuid, which utuuid.c only
# builds with ACPI_LIBRARY, as libacpi-user is built. On the host that
# definition would also turn on the AML debugger, so only utuuid.c gets it.
UUID_SOURCE = 'librt/libacpi/source/components/utilities/utuuid.c'
FIRMWARE = 'services/deviced/firmware/acpi/'
# devices.c is the walk of the ACPI device bus, with resources.c for the _CRS
# of each device. namespace.c runs it on the AML thread, so both are linked
# here too. testing/acpi/acpi_bus_test.py tests them.
DEVICED = [FIRMWARE + name for name in ('tables.c', 'namespace.c', 'osl.c', 'events.c', 'ec.c', 'power.c', 'pci-config.c',
                                        'pci-dma.c', 'pci-motherboard.c', 'pci-roots.c', 'pci-routing.c', 'devices.c', 'resources.c',
                                        'sci.c', 'sci-registers.c', 'sleep.c', 'evaluate.c')]
# namespace.c runs the evaluation of evaluate.c, which checks the packed
# values with the readers of libddk. The libddk file also sends requests, so
# device_ioctl_stub.c stands in for OSDeviceIOCtl. acpi_bus_test.py tests the
# evaluation.
EVALUATE_SOURCES = ['librt/libddk/system/devices/acpi-evaluate.c', 'testing/acpi/device_ioctl_stub.c']
# sci-event.c waits on a real I/O set, so sci_fake.c takes its place, and
# that of the device interrupt calls and the job of the SCI.
SCI_FAKE = 'testing/acpi/sci_fake.c'
# ACPICA's global lock code, built again with the global lock of the
# userspace OS layer (AcpiOsAcquireGlobalLock in osvaliuxf.c), as
# acvali.h builds it on x86. The host build of ACPICA otherwise always gets
# the lock.
GLOBAL_LOCK_SOURCE = 'librt/libacpi/source/components/events/evglock.c'
GLOBAL_LOCK_FLAGS = [
    '-DACPI_ACQUIRE_GLOBAL_LOCK(GLptr,Acq)=do { extern unsigned char AcpiOsAcquireGlobalLock(void*); '
    '(Acq) = AcpiOsAcquireGlobalLock(GLptr); } while (0)',
    '-DACPI_RELEASE_GLOBAL_LOCK(GLptr,Pnd)=do { extern unsigned char AcpiOsReleaseGlobalLock(void*); '
    '(Pnd) = AcpiOsReleaseGlobalLock(GLptr); } while (0)']
# deviced's PCI host code that turns a root into a DMA description, so a
# scenario can check the windows that reach DmaDomainCreate.
PCI_HOST = ['services/deviced/bus/pci/' + name for name in ('host-windows.c', 'acpi-query.c', 'dma.c')]
PCI_HOST_FLAGS = ['-I' + str(ROOT / directory) for directory in ('librt/libfdt/include', 'librt/libds/include',
                                                               'librt/libgracht/include')]
LAYER_SOURCES = [osl.XF, osl.MEM, osl.TBL, osl.HOST_USCHED]
TEST = 'testing/acpi/namespace_test.c'
# The deviced files are built for AArch64, so the AArch64 rules apply: _CCA
# is required and PCI links are read from _CRS.
DEVICED_FLAGS = ['-D__OSCONFIG_ACPI_SUPPORT']
# Shorter deadlines of the AML requests (namespace.c), so the timeout
# scenarios run in seconds. The other scenarios stay far below them.
DEADLINE_FLAGS = ['-D__AML_LOAD_DEADLINE_MS=4000U', '-D__AML_PCI_QUERY_DEADLINE_MS=1000U',
                  '-D__AML_DEVICE_LIST_DEADLINE_MS=4000U', '-D__AML_POWER_OFF_DEADLINE_MS=1000U']
ARM64_FLAGS = ['-U__amd64__', '-D__aarch64__']

# Conform flags (os/types/interrupt.h): present, level, shared, fixed line.
LEVEL_SHARED_FIXED = 0x1b
OK, ENOENT, EINVALPARAMS, ETIMEOUT, ENOTSUPPORTED = 0, 3, 4, 6, 8
EPERMISSIONS, EDEVFAULT = 5, 24
STARTUP_FAILED = 2
COHERENT = 2
DIRECT, TRANSLATED = 1, 2


def link(path, interrupt, active_high=True):
    """A PCI interrupt link device as QEMU writes them: _PRS lists one
    interrupt and _CRS returns it."""
    return aml.device(path,
                      aml.name('_HID', aml.string('PNP0C0F')),
                      aml.name('_UID', aml.integer(interrupt)),
                      aml.name('_PRS', aml.resource_template(aml.extended_interrupt(interrupt,
                                                                                    active_high=active_high))),
                      aml.method('_CRS', 0, aml.return_(aml.reference('_PRS'))))


def pci_root(path, segment, first_bus, last_bus, *terms, cca=aml.ONE, windows=None):
    if windows is None:
        windows = [aml.dword_memory(0x10000000, 0x3effffff),
                   aml.qword_memory(0x8000000000, 0xffffffffff, prefetchable=True)]
    body = [aml.name('_HID', aml.string('PNP0A08')), aml.name('_CID', aml.string('PNP0A03')),
            aml.name('_SEG', aml.integer(segment)), aml.name('_BBN', aml.integer(first_bus)),
            aml.name('_CRS', aml.resource_template(aml.word_bus_numbers(first_bus, last_bus), *windows))]
    if cca is not None:
        body.append(aml.name('_CCA', cca))
    return aml.device(path, *body, *terms)


def osc_method():
    """\\_SB._OSC that returns the capabilities it gets, as most firmware
    does for bits it accepts."""
    return aml.method('_OSC', 4, aml.return_(aml.ARG3))


def dsdt_pci():
    prt = aml.name('_PRT', aml.package(
        aml.prt_entry(1, 0, 'GSI0', 0),
        aml.prt_entry(2, 1, None, 40),
        aml.prt_entry(4, 0, '\\_SB.LNKX', 0),
        aml.prt_entry(6, 0, '\\_SB.LNKE', 0)))
    root_port = aml.device('RP1',
                           aml.name('_ADR', aml.integer(0x00010000)),
                           aml.name('_PRT', aml.package(aml.prt_entry(0, 0, None, 50))),
                           aml.name('VIDV', aml.integer(0xffff)),
                           aml.operation_region('PCFG', aml.PCI_CONFIG, 0, 0x100),
                           aml.field('PCFG', 3, ('VDID', 32)),
                           aml.method('_INI', 0, aml.store(aml.reference('VDID'), aml.reference('VIDV'))))
    return aml.table('DSDT', aml.scope(
        '\\_SB',
        osc_method(),
        link('GSI0', 35),
        link('LNKX', 36, active_high=False),
        # A link whose _CRS holds no interrupt.
        aml.device('LNKE', aml.name('_HID', aml.string('PNP0C0F')), aml.name('_UID', aml.integer(37)),
                   aml.name('_CRS', aml.resource_template())),
        pci_root('PCI0', 0, 0, 0x3f, prt, root_port),
        # Present but not enabled: AcpiGetDevices passes it on, and the root
        # scan must skip it.
        pci_root('PCI1', 1, 0, 0xff, aml.method('_STA', 0, aml.return_(aml.ONE))),
        pci_root('PCI2', 2, 0, 0xff, windows=[aml.dword_memory(0x40000000, 0x4fffffff)])))


def dsdt_dma():
    return aml.table('DSDT', aml.scope(
        '\\_SB',
        pci_root('PCI0', 0, 0, 0xff, cca=aml.ZERO),
        pci_root('PCI1', 1, 0, 0xff, cca=None),
        pci_root('PCI2', 2, 0, 0xff, aml.name('_DMA', aml.resource_template())),
        pci_root('PCI3', 3, 0, 0xff)))


def dsdt_failures():
    missing = aml.store(aml.reference('\\_SB.MISS'), aml.LOCAL0)
    return aml.table('DSDT', aml.scope(
        '\\_SB',
        # A package that names a device the DSDT never defines, as the
        # laptop's DSDT does with \_SB.PCI6.RP1.MHI1.PEVD.
        aml.name('PKG0', aml.package(aml.reference('\\_SB.PCI6.RP1.MHI1.PEVD'))),
        aml.device('FINI', aml.name('_HID', aml.string('VALI0001')), aml.method('_INI', 0, missing)),
        aml.device('FSTA', aml.name('_HID', aml.string('VALI0002')),
                   aml.method('_STA', 0, aml.return_(aml.reference('\\OSYS'))),
                   aml.method('_INI', 0, aml.store(aml.ONE, aml.LOCAL0))),
        aml.device('ECRG', aml.name('_HID', aml.string('VALI0003')),
                   aml.operation_region('ECR0', aml.EMBEDDED_CONTROL, 0, 0x10),
                   aml.field('ECR0', 1, ('ECV0', 8)),
                   aml.method('_INI', 0, aml.store(aml.reference('ECV0'), aml.LOCAL0))),
        aml.device('GPRG', aml.name('_HID', aml.string('VALI0004')),
                   aml.operation_region('GPR0', aml.GENERAL_PURPOSE_IO, 0, 0x10),
                   aml.field('GPR0', 1, ('GPV0', 1)),
                   aml.method('_INI', 0, aml.store(aml.reference('GPV0'), aml.LOCAL0))),
        aml.device('FRAM', aml.name('_HID', aml.string('VALI0005')),
                   aml.name('VALU', aml.ZERO),
                   aml.operation_region('FRM0', aml.SYSTEM_MEMORY, 0x81d20000, 0x10),
                   aml.field('FRM0', 3, ('MBX0', 32)),
                   aml.method('_INI', 0, aml.store(aml.reference('MBX0'), aml.reference('VALU')))),
        aml.device('KRAM', aml.name('_HID', aml.string('VALI0006')),
                   aml.operation_region('KRM0', aml.SYSTEM_MEMORY, 0x40001000, 0x10),
                   aml.field('KRM0', 3, ('KRV0', 32)),
                   aml.method('_INI', 0, aml.store(aml.reference('KRV0'), aml.LOCAL0))),
        pci_root('PCI0', 0, 0, 0xff)))


def dsdt_bad_root():
    return aml.table('DSDT', aml.scope(
        '\\_SB',
        pci_root('PCI0', 0, 0, 0x3f),
        pci_root('PCI1', 0, 0x20, 0xff)))


def dsdt_bad_windows():
    """Roots with faults in _CRS, next to PCI0 without one. PCI1 has the wrong
    bus range. PCI2 has one window of each kind of fault. PCI3 names a window of
    PCI0 and one of its own."""
    wrong_bus = aml.device('PCI1', aml.name('_HID', aml.string('PNP0A08')), aml.name('_CID', aml.string('PNP0A03')),
                           aml.name('_SEG', aml.integer(1)), aml.name('_CCA', aml.ONE),
                           aml.name('_CRS', aml.resource_template(aml.word_bus_numbers(0, 0xff, length=0x80))))
    return aml.table('DSDT', aml.scope(
        '\\_SB',
        pci_root('PCI0', 0, 0, 0x3f),
        wrong_bus,
        pci_root('PCI2', 2, 0, 0xff, windows=[
            aml.dword_memory(0x40000000, 0x4fffffff, length=0x1000),
            aml.dword_memory(0x50000000, 0x500fffff),
            aml.dword_memory(0x50080000, 0x501fffff),
            aml.dword_memory(0x60000000, 0x600fffff, subtractive=True),
            aml.dword_memory(0x61000000, 0x610fffff, source='\\_SB.PCI0')]),
        pci_root('PCI3', 3, 0, 0xff, windows=[
            aml.dword_memory(0x3ef00000, 0x3fffffff),
            aml.dword_memory(0x70000000, 0x700fffff)])))


def motherboard(path, *descriptors, hid=None, cid=None):
    ids = [aml.name('_HID', hid or aml.eisa_id('PNP0C02'))] + ([] if cid is None else [aml.name('_CID', cid)])
    return aml.device(path, *ids, aml.name('_CRS', aml.resource_template(*descriptors)))


def dsdt_motherboard():
    """Motherboard devices of every kind. MB00 has one descriptor of each kind
    and more of them than the ACPI device bus keeps. MB03 is hidden, MB04 has a
    _CRS that fails, and MB06 sits below a device whose _STA fails."""
    missing = aml.return_(aml.reference('\\OSYS'))
    return aml.table('DSDT', aml.scope(
        '\\_SB',
        pci_root('PCI0', 0, 0, 0x3f, aml.device(
            'LPCB', aml.name('_ADR', aml.integer(0x001f0000)),
            motherboard('MB00', aml.io(0x400, 0x80), aml.fixed_io(0x92, 1), aml.irq(9),
                        aml.memory24(0xfed400, 0x5000), aml.memory32(0xfed10000, 0x8000),
                        aml.fixed_memory32(0xfed90000, 0x4000), aml.word_io(0x1800, 0x18ff),
                        aml.dword_memory(0xe0000000, 0xefffffff), aml.qword_memory_consumer(0x4000000000, 0x400000ffff),
                        aml.extended_memory(0x5000000000, 0x5000000fff), aml.word_memory(0x1000, 0x1fff),
                        aml.dword_memory(0x20000000, 0x2000ffff, length=0x1000)))),
        motherboard('MB01', aml.fixed_memory32(0xfed1c000, 0x4000), hid=aml.string('PNP0C01')),
        motherboard('MB02', aml.fixed_memory32(0xfed45000, 0x1000), hid=aml.string('VALI0009'),
                    cid=aml.package(aml.string('VALI000A'), aml.eisa_id('PNP0C02'))),
        aml.device('MB03', aml.name('_HID', aml.eisa_id('PNP0C02')), aml.method('_STA', 0, aml.return_(aml.ZERO)),
                   aml.name('_CRS', aml.resource_template(aml.fixed_memory32(0x30000000, 0x1000)))),
        aml.device('MB04', aml.name('_HID', aml.eisa_id('PNP0C02')), aml.method('_CRS', 0, missing)),
        motherboard('MB05', aml.fixed_memory32(0x31000000, 0x1000)),
        aml.device('FSTA', aml.name('_HID', aml.string('VALI0002')), aml.method('_STA', 0, missing),
                   motherboard('MB06', aml.fixed_memory32(0x32000000, 0x1000))),
        aml.device('MB07', aml.name('_HID', aml.eisa_id('PNP0C02'))),
        aml.device('OTHR', aml.name('_HID', aml.eisa_id('PNP0C0F')),
                   aml.name('_CRS', aml.resource_template(aml.fixed_memory32(0x33000000, 0x1000))))))


def config_device(path, initialize=True):
    """Function 1.0 with PCI_Config fields: the vendor and device ID (VDID,
    32 bits at 0), the low byte of the device ID (DIDB, 8 bits at 2), a byte
    at 0x40 (WRTB) and an extended register (EXTV, 32 bits at 0x100). Its _INI
    reads VDID twice and writes 0x5a to WRTB."""
    terms = [aml.name('_ADR', aml.integer(0x00010000)),
             aml.name('VIDV', aml.integer(0xffff)),
             aml.name('VID2', aml.integer(0xffff)),
             aml.operation_region('PCFG', aml.PCI_CONFIG, 0, 4),
             aml.field('PCFG', 3, ('VDID', 32)),
             aml.operation_region('PCFB', aml.PCI_CONFIG, 2, 1),
             aml.field('PCFB', 1, ('DIDB', 8)),
             aml.operation_region('PCFW', aml.PCI_CONFIG, 0x40, 1),
             aml.field('PCFW', 1, ('WRTB', 8)),
             aml.operation_region('PCFX', aml.PCI_CONFIG, 0x100, 4),
             aml.field('PCFX', 3, ('EXTV', 32))]
    if initialize:
        terms.append(aml.method('_INI', 0, aml.store(aml.reference('VDID'), aml.reference('VIDV')),
                                aml.store(aml.reference('VDID'), aml.reference('VID2')),
                                aml.store(aml.integer(0x5a), aml.reference('WRTB'))))
    return aml.device(path, *terms)


def dsdt_config(cca=aml.ONE):
    """PCI0 (segment 0) with config_device RP1, and PCI1 (segment 1) with a
    config_device RP2 that runs nothing by itself."""
    return aml.table('DSDT', aml.scope('\\_SB',
                                       pci_root('PCI0', 0, 0, 0xff, config_device('RP1'), cca=cca),
                                       pci_root('PCI1', 1, 0, 0xff, config_device('RP2', initialize=False),
                                                cca=cca)))


class Run:
    """What one run printed."""

    def __init__(self, text):
        self.text = text
        self.logs = []
        self.roots = []
        self.windows = []
        self.domain_windows = []
        self.irqs = {}
        self.reads = {}
        self.starts = {}
        self.ecam = None
        self.lines = text.splitlines()
        for line in text.splitlines():
            parts = line.split(' ')
            if parts[0] == 'log':
                self.logs.append((int(parts[1]), ' '.join(parts[2:])))
            elif parts[0] in ('start', 'again'):
                self.starts[parts[0] + ' ' + parts[1]] = (int(parts[2]), int(parts[3]))
            elif parts[0] == 'root':
                self.roots.append(tuple(int(value, 0) for value in parts[1:]))
            elif parts[0] == 'window':
                self.windows.append(tuple(int(value, 0) for value in parts[1:]))
            elif parts[0] == 'domainwindow':
                self.domain_windows.append(tuple(int(value, 0) for value in parts[1:]))
            elif parts[0] == 'irq':
                self.irqs[parts[1]] = (int(parts[2]), int(parts[3]), int(parts[4], 0))
            elif parts[0] == 'read':
                self.reads[parts[1]] = (int(parts[2]), int(parts[3], 0))
            elif parts[0] == 'ecam':
                self.ecam = tuple(int(value) for value in parts[1:])
            elif parts[0] in ('pages', 'ports', 'host'):
                setattr(self, parts[0], tuple(int(value) for value in parts[1:]))
        self.done = 'done' in text.splitlines()

    def log(self, pattern, level=None):
        return [text for lvl, text in self.logs if re.search(pattern, text) and (level is None or lvl == level)]

    def all(self, keyword):
        return [line[len(keyword) + 1:] for line in self.lines if line.startswith(keyword + ' ')]

    def after(self, marker, keyword):
        """The keyword lines that come after the marker line."""
        index = self.lines.index(marker)
        return [line[len(keyword) + 1:] for line in self.lines[index:] if line.startswith(keyword + ' ')]

    def summary(self):
        lines = self.log(r'^acpi: AML runs in deviced: ')
        assert len(lines) == 1, lines
        match = re.match(r'acpi: AML runs in deviced: (\d+) AML tables, (\d+) devices, '
                         r'failed _INI (\d+) _STA (\d+) other (\d+)$', lines[0])
        assert match, lines[0]
        return tuple(int(value) for value in match.groups())


def check_jobs(run, sci=False):
    """The AML thread was queued as a detached job, the SCI job (with sci)
    as a job of the main unit."""
    assert run.all('jobs') == ['1 1' if sci else '1 0'], run.all('jobs')


def check_pci(run):
    assert run.log(r'^acpi: 3 tables from RSDP 0x7f000000, 0 unreadable$')
    check_jobs(run)
    assert run.starts['start namespace'] == (0, OK), run.starts
    assert run.starts['again namespace'] == (0, OK)
    tables, devices, ini, sta, other = run.summary()
    assert (tables, ini, sta, other) == (1, 0, 0, 0), run.summary()
    # \_SB has GSI0, LNKX, LNKE, PCI0 with RP1, PCI1, PCI2.
    assert devices == 7, devices
    # PCI1's _STA hides it. The roots keep firmware order and their ids.
    assert run.roots == [(1, 0, 0, 0x3f, 2, OK, DIRECT, 0xffffffffff, COHERENT),
                         (2, 2, 0, 0xff, 1, OK, DIRECT, 0xffffffffff, COHERENT)], run.roots
    assert (1, 0, 2, 0, 0x10000000, 0x10000000, 0x2f000000) in run.windows, run.windows
    assert (1, 1, 3, 0x40000000, 0x8000000000, 0x8000000000, 0x8000000000) in run.windows, run.windows
    assert (2, 0, 2, 0, 0x40000000, 0x40000000, 0x10000000) in run.windows, run.windows
    assert len(run.windows) == 3
    # A device below a translated root passes exactly the memory windows that
    # the namespace reported for the root to DmaDomainCreate, in _CRS order.
    reported = [window[:1] + window[2:] for window in run.windows if window[2] != 1]
    assert [window[:1] + window[2:] for window in run.domain_windows] == reported, run.domain_windows
    assert len(run.domain_windows) == 3
    root_lines = run.log(r'^acpi: PCI root ')
    assert root_lines == ['acpi: PCI root \\_SB_.PCI0 segment 0 buses 00-3f, 2 windows, DMA direct (0)',
                          'acpi: PCI root \\_SB_.PCI2 segment 2 buses 00-ff, 1 windows, DMA direct (0)'], root_lines
    # The link gives its GSI, a direct GSI is active high on AArch64, an
    # active-low link is refused, and a device without a route is ENOENT.
    assert run.irqs['1,-,1,0,1'] == (OK, 35, LEVEL_SHARED_FIXED), run.irqs
    assert run.irqs['1,-,2,3,2'] == (OK, 40, LEVEL_SHARED_FIXED), run.irqs
    assert run.irqs['1,-,4,0,1'][0] == ENOTSUPPORTED, run.irqs
    assert run.irqs['1,-,6,0,1'][0] == ENOTSUPPORTED, run.irqs
    assert run.irqs['1,-,5,0,1'][0] == ENOENT, run.irqs
    assert run.irqs['1,-,2,0,1'][0] == ENOENT, run.irqs
    assert run.irqs['1,1.0,0,0,1'] == (OK, 50, LEVEL_SHARED_FIXED), run.irqs
    assert run.irqs['1,9.0,0,0,1'][0] == ENOENT, run.irqs
    assert run.irqs['1,-,1,0,5'][0] == EINVALPARAMS, run.irqs
    assert run.irqs['3,-,1,0,1'][0] == ENOENT, run.irqs
    # RP1's _INI read its vendor and device ID through ECAM.
    assert run.reads['\\_SB.PCI0.RP1.VIDV'] == (0, 0x000c1b36), run.reads
    assert run.ecam is not None and run.ecam[0] >= 1 and run.ecam[2] == 0, run.ecam


def check_translated(run):
    assert run.roots[0][5:8] == (OK, TRANSLATED, 0xffffffffff), run.roots
    assert run.log(r'^acpi: PCI root \\_SB_.PCI0 .* DMA translated \(0\)$')


def check_no_tables_route(run):
    # The reason of the kernel's answer is kept.
    assert [root[5] for root in run.roots] == [ENOENT, ENOENT], run.roots
    assert all(root[6] == 0 and root[7] == 0 for root in run.roots), run.roots
    assert run.log(r'^acpi: PCI root .* DMA none \(3\)$')


def check_dma(run):
    status = {root[1]: root[5] for root in run.roots}
    # _CCA 0, no _CCA and _DMA are refused on AArch64. PCI3 is fine.
    assert status == {0: ENOTSUPPORTED, 1: ENOTSUPPORTED, 2: ENOTSUPPORTED, 3: OK}, run.roots
    assert len(run.log(r'requires coherent _CCA and absent _DMA', level=2)) == 3


def check_incoherent(run):
    # The tables say the root is not coherent while _CCA says it is.
    assert [root[5] for root in run.roots] == [ENOTSUPPORTED], run.roots
    assert run.log(r'_CCA is 1 but the firmware tables say 0, no DMA', level=2)


def check_failures(run):
    assert run.starts['start namespace'] == (0, OK), run.starts
    tables, devices, ini, sta, other = run.summary()
    # FINI, ECRG, GPRG and KRAM fail their _INI. FSTA's _STA fails while
    # ACPICA runs _INI. (It fails again in the PCI root scan, which runs
    # after the summary line.)
    assert (ini, sta, other) == (4, 1, 0), run.summary()
    assert len(run.log(r'^ACPI Error: Aborting method \\_SB.FSTA._STA')) == 2
    assert devices == 7, devices
    # FRAM read firmware RAM, KRAM was refused with a warning.
    assert run.reads['\\_SB.FRAM.VALU'] == (0, 0x5aa5f00d), run.reads
    assert run.log(r'^ACPI memory: mapping 0x40001000 .* failed: 5$', level=2), run.logs
    # The root after the failing devices is still found.
    assert len(run.roots) == 1 and run.roots[0][5] == OK, run.roots


def check_bad_root(run):
    # PCI1 has buses of PCI0. Only PCI1 is left out.
    assert run.roots == [(1, 0, 0, 0x3f, 2, OK, DIRECT, 0xffffffffff, COHERENT)], run.roots
    assert run.log(r'^ACPI PCI: root \\_SB_.PCI1 is left out: its buses 20-ff of segment 0 overlap those of root '
                   r'\\_SB_.PCI0$', level=3) and len(run.log(r'^ACPI PCI: ', level=3)) == 1, run.logs


# The marks of a window in os/types/pci_window.h.
KEEP_ONLY, LEFT_OUT = 0x10000000, 0x08000000


def check_motherboard(run):
    ports, memory32, memory64 = 1, 2, 3
    ranges = [tuple(int(value, 0) for value in line.split()) for line in run.all('motherboard')[:-1]]
    # PNP0C01 comes first, then PNP0C02 in namespace order.
    assert ranges == [
        (memory32, 0xfed1c000, 0x4000),
        (ports, 0x400, 0x80), (ports, 0x92, 1), (memory32, 0xfed400, 0x5000), (memory32, 0xfed10000, 0x8000),
        (memory32, 0xfed90000, 0x4000), (ports, 0x1800, 0x100), (memory32, 0xe0000000, 0x10000000),
        (memory64, 0x4000000000, 0x10000), (memory64, 0x5000000000, 0x1000), (memory32, 0x1000, 0x1000),
        (memory32, 0x20000000, 0x10000),
        (memory32, 0xfed45000, 0x1000), (memory32, 0x31000000, 0x1000), (memory32, 0x32000000, 0x1000)], ranges
    assert run.all('motherboard')[-1] == f'end {ENOENT}'
    # MB04 logs one line, and nothing else about the ranges is wrong.
    assert len(run.log(r'^ACPI PCI: ', level=2)) == 1, run.logs
    assert run.log(r'^ACPI PCI: the address ranges of \\_SB_.MB04 are not known, _CRS failed: AE_', level=2), run.logs
    assert [root[:5] for root in run.roots] == [(1, 0, 0, 0x3f, 2)], run.roots


def check_bad_windows(run):
    assert [root[:5] for root in run.roots] == [(1, 0, 0, 0x3f, 2), (2, 2, 0, 0xff, 4), (3, 3, 0, 0xff, 2)], run.roots
    assert run.log(r'^ACPI PCI: root \\_SB_.PCI1 is left out: bus range 0x0-0xff length 0x80 is wrong, '
                   r'its length does not match$', level=3) and len(run.log(r'^ACPI PCI: ', level=3)) == 1, run.logs
    windows = [window for window in run.windows if window[0] != 1]
    assert windows == [(2, 0, 2, KEEP_ONLY, 0x40000000, 0x40000000, 0x10000000),
                       (2, 1, 2, KEEP_ONLY, 0x50000000, 0x50000000, 0x200000),
                       (2, 2, 2, LEFT_OUT, 0x60000000, 0x60000000, 0x100000),
                       (2, 3, 2, LEFT_OUT, 0x61000000, 0x61000000, 0x100000),
                       (3, 0, 2, 0, 0x70000000, 0x70000000, 0x100000),
                       (3, 1, 2, LEFT_OUT, 0x3ef00000, 0x3ef00000, 0x1100000)], windows
    # A translated domain keeps out of every one of them, and the kernel sees
    # no mark of deviced.
    domain = [window for window in run.domain_windows if window[0] != 1]
    assert domain == [window[:3] + (0,) + window[4:] for window in windows], domain
    faults = run.log(r'^ACPI PCI: root .* window', level=2)
    assert len(faults) == 5, faults
    assert run.log(r'^acpi: PCI root \\_SB_.PCI2 segment 2 buses 00-ff, 2 windows, DMA direct \(0\)$'), run.logs
    assert run.log(r'^acpi: PCI root \\_SB_.PCI3 segment 3 buses 00-ff, 1 windows, DMA direct \(0\)$'), run.logs


VENDOR_DEVICE = 0x000c1b36
AE_NOT_EXIST = 0x0006
CONFIG_READS = ['read=\\_SB.PCI0.RP1.VIDV', 'read=\\_SB.PCI0.RP1.VID2', 'read=\\_SB.PCI0.RP1.DIDB',
                'read=\\_SB.PCI0.RP1.WRTB', 'read=\\_SB.PCI0.RP1.EXTV', 'read=\\_SB.PCI1.RP2.VDID']


def check_config_values(run):
    """_INI read the IDs twice and wrote WRTB, and the reads after it see
    the same values, through whichever path the scenario has."""
    assert run.starts['start namespace'] == (0, OK), run.starts
    assert run.summary()[2] == 0, run.summary()
    assert run.reads['\\_SB.PCI0.RP1.VIDV'] == (0, VENDOR_DEVICE), run.reads
    assert run.reads['\\_SB.PCI0.RP1.VID2'] == (0, VENDOR_DEVICE), run.reads
    assert run.reads['\\_SB.PCI0.RP1.DIDB'] == (0, 0x0c), run.reads
    assert run.reads['\\_SB.PCI0.RP1.WRTB'] == (0, 0x5a), run.reads


def check_repeat_page(run):
    check_config_values(run)
    # Every access registered its page and removed it again. Besides the
    # accesses of the fields, ACPICA reads the header type (0x0e) when it
    # sets up each region.
    reads, writes, live = run.ecam
    assert live == 0 and writes == 1 and reads >= 5, run.ecam
    assert run.pages == (reads + writes,), (run.pages, run.ecam)
    assert run.host == (0, 0), run.host
    # Segment 1 has no ECAM window, and AArch64 has no ports.
    assert run.reads['\\_SB.PCI1.RP2.VDID'][0] == AE_NOT_EXIST, run.reads
    assert run.log(r'^ACPI PCI: 1:0:1.0 register 0x[0-9a-f]+: no PCI host, MCFG window or configuration port '
                   r'reaches it: AE_NOT_EXIST$', level=2), run.logs
    assert not run.log(r'^ACPI PCI: 0:'), run.logs


def check_ecam_refused(run):
    assert run.starts['start namespace'] == (0, OK), run.starts
    assert run.reads['\\_SB.PCI0.RP1.VIDV'] == (0, 0xffff), run.reads
    assert run.log(r'^ACPI PCI: 0:0:1.0 register 0x[0-9a-f]+: registering configuration space at 0x4010008000 '
                   r'failed: 10$',
                   level=2), run.logs
    assert run.summary()[2] == 1, run.summary()
    assert run.ecam[2] == 0 and run.pages == (0,), (run.ecam, run.pages)


def check_host(run):
    check_config_values(run)
    # Nothing was registered or mapped. The host did every access.
    assert run.pages == (0,) and run.ports == (0, 0), (run.pages, run.ports)
    assert run.ecam == (0, 0, 0), run.ecam
    assert run.host[0] >= 5 and run.host[1] == 1, run.host
    assert run.reads['\\_SB.PCI0.RP1.EXTV'] == (0, 0), run.reads


def check_host_limit(run):
    check_config_values(run)
    assert run.pages == (0,) and run.host[0] >= 4 and run.host[1] == 1, (run.pages, run.host)
    # A register the legacy host can't reach is refused with one line.
    assert run.reads['\\_SB.PCI0.RP1.EXTV'][0] == AE_NOT_EXIST, run.reads
    assert run.log(r"^ACPI PCI: 0:0:1.0 register 0x100: the PCI host of this bus can't reach the register: "
                   r"AE_NOT_EXIST$",
                   level=2), run.logs


def check_host_other_bus(run):
    check_config_values(run)
    assert run.host == (0, 0), run.host
    assert run.pages[0] >= 6 and run.ecam[2] == 0, (run.pages, run.ecam)


def check_x86_ports(run):
    check_config_values(run)
    assert run.pages == (0,) and run.host == (0, 0), (run.pages, run.host)
    # Each access registered the ports and removed them again, and wrote
    # one address: bit 31, bus 0, device 1, function 0 and the aligned
    # register. The fields are at 0, 2 (in the register at 0) and 0x40, and
    # ACPICA reads the header type at 0x0e (in the register at 0x0c).
    addresses = run.all('pciaddress')
    assert run.ports == (len(addresses), 0), (run.ports, addresses)
    assert set(addresses) == {'0x80000800', '0x80000840', '0x8000080c'}, addresses
    assert addresses.count('0x80000840') == 2, addresses
    # EXTV and segment 1 never reach the ports.
    assert run.reads['\\_SB.PCI0.RP1.EXTV'][0] == AE_NOT_EXIST, run.reads
    assert run.log(r'^ACPI PCI: 0:0:1.0 register 0x100: no PCI host, MCFG window or configuration port reaches it: '
                   r'AE_NOT_EXIST$',
                   level=2), run.logs
    assert run.reads['\\_SB.PCI1.RP2.VDID'][0] == AE_NOT_EXIST, run.reads
    assert run.log(r'^ACPI PCI: 1:0:1.0 register 0x[0-9a-f]+: no PCI host, MCFG window or configuration port '
                   r'reaches it: AE_NOT_EXIST$', level=2), run.logs


def check_x86_ports_host(run):
    check_config_values(run)
    assert run.ports == (0, 0) and run.pages == (0,), (run.ports, run.pages)
    assert run.host[0] >= 4 and run.host[1] == 1, run.host
    assert run.all('pciaddress') == [], run.all('pciaddress')


def check_no_tables(run):
    # The table step asks for another attempt, the namespace step fails, and
    # the PCI step then finds no roots without asking the AML thread.
    assert run.starts['start tables'] == (1, 1), run.starts
    assert run.starts['start namespace'] == (2, 11), run.starts
    assert run.roots == [] and 'roots end 3' in run.text, run.text
    assert not run.log(r'AML thread is not running'), run.logs


PCI_QUERIES = ['irq=1,-,1,0,1', 'irq=1,-,2,3,2', 'irq=1,-,2,0,1', 'irq=1,-,4,0,1', 'irq=1,-,6,0,1', 'irq=1,-,5,0,1', 'irq=1,1.0,0,0,1',
               'irq=1,9.0,0,0,1', 'irq=1,-,1,0,5', 'irq=3,-,1,0,1', 'read=\\_SB.PCI0.RP1.VIDV']

# (name, DSDT, options, check)
def dsdt_timeout():
    """A root whose _PRT counts its calls in PRTC and waits 3 seconds on the
    first one."""
    prt = aml.method('_PRT', 0,
                     aml.increment(aml.reference('PRTC')),
                     aml.if_(aml.lequal(aml.reference('PRTC'), aml.ONE), aml.sleep(1500), aml.sleep(1500)),
                     aml.return_(aml.package(aml.prt_entry(1, 0, 'GSI0', 0))))
    return aml.table('DSDT', aml.scope(
        '\\_SB',
        link('GSI0', 35),
        pci_root('PCI0', 0, 0, 0xff, aml.name('PRTC', aml.ZERO), prt)))


TIMEOUT_QUERY = 'irq=1,-,1,0,1'


def check_timeout(run):
    assert run.starts['start namespace'] == (0, OK), run.starts
    check_jobs(run)
    # The first query gives up while its _PRT runs, the second while it is
    # still queued behind it. Neither touches the caller's result. The third
    # comes after the slow _PRT ended and is answered.
    queries = run.all('irq')
    assert queries == [f'1,-,1,0,1 {ETIMEOUT} 0 0x0', f'1,-,1,0,1 {ETIMEOUT} 0 0x0',
                       f'1,-,1,0,1 {OK} 35 0x{LEVEL_SHARED_FIXED:x}'], queries
    running = run.log(r'^acpi: the PCI query did not finish within 1000 ms \(it ran for \d+ ms\), '
                      r'its caller gives up$', level=3)
    queued = run.log(r'^acpi: the PCI query did not start within 1000 ms, the AML thread is still busy with an '
                     r'earlier request$', level=3)
    late = run.log(r'^acpi: the PCI query finished after \d+ ms, after its caller gave up, and its result is '
                   r'dropped \(0\)$', level=2)
    assert len(running) == 1 and len(queued) == 1 and len(late) == 1, run.logs
    # The queued query never ran: _PRT ran for the first and the third.
    assert run.reads['\\_SB.PCI0.PRTC'] == (0, 2), run.reads


def dsdt_load_timeout():
    """A device whose _INI waits 6 seconds, then a PCI device whose _INI
    reads its IDs through PCI configuration space."""
    return aml.table('DSDT', aml.scope(
        '\\_SB',
        aml.device('SLOW', aml.name('_HID', aml.string('VALI0003')),
                   aml.method('_INI', 0, aml.sleep(2000), aml.sleep(2000), aml.sleep(2000))),
        pci_root('PCI0', 0, 0, 0xff, config_device('RP1'))))


def check_load_timeout(run):
    check_jobs(run)
    assert run.starts['start namespace'] == (STARTUP_FAILED, ETIMEOUT), run.starts
    assert run.starts['again namespace'] == (STARTUP_FAILED, ETIMEOUT), run.starts
    assert run.log(r'^acpi: the namespace load did not finish within 4000 ms \(it ran for \d+ ms\), '
                   r'its caller gives up$', level=3), run.logs
    assert run.log(r'^acpi: the namespace load finished after \d+ ms, after its caller gave up, and its result is '
                   r'dropped \(0\)$', level=2), run.logs
    # RP1's _INI ran after the load was abandoned: its access was refused
    # with one line, and nothing reached configuration space.
    refused = run.log(r'^ACPI PCI: 0:0:1.0 register 0x[0-9a-f]+: the namespace load was abandoned, PCI configuration '
                      r'access is refused from now on: AE_ACCESS$', level=2)
    assert len(refused) == 1, run.logs
    assert run.ecam == (0, 0, 0), run.ecam
    assert run.pages == (0,), run.pages
    # The namespace is failed, so there are no roots and no answers.
    assert run.roots == [], run.roots
    assert run.all('irq') == [f'1,-,1,0,1 {ENOENT} 0 0x0'], run.all('irq')


def dsdt_power():
    """Three PCI functions with an ACPI node: _PS0 counts its runs, there is no _PS0, and
    _PS0 fails."""
    def function(name, slot, *terms):
        return aml.device(name, aml.name('_ADR', aml.integer(slot << 16)), aml.name('CNTR', aml.ZERO),
                          aml.method('GCNT', 0, aml.return_(aml.name_string('CNTR'))), *terms)
    return aml.table('DSDT', aml.scope(
        '\\_SB',
        pci_root('PCI0', 0, 0, 0x3f,
                 function('I2C0', 4, aml.method('_PS0', 0, aml.increment(aml.name_string('CNTR')))),
                 function('I2C1', 5),
                 function('I2C2', 6, aml.method('_PS0', 0, aml.return_(aml.reference('\\OSYS')))))))


def check_power(run):
    # The bus runs _PS0 once. A driver that asks for it is refused, and it does not run.
    lines = [line for line in run.text.splitlines() if line.startswith(('power ', 'driver '))]
    assert lines == ['power \\_SB_.PCI0.I2C0 0', 'driver _PS0 %d 0' % EPERMISSIONS, 'driver GCNT 0 1',
                     'power \\_SB_.PCI0.I2C1 %d' % ENOENT, 'driver _PS0 %d 0' % EPERMISSIONS, 'driver GCNT 0 0',
                     'power \\_SB_.PCI0.I2C2 %d' % EDEVFAULT, 'driver _PS0 %d 0' % EPERMISSIONS,
                     'driver GCNT 0 0'], lines
    assert len(run.log(r'_PS0 of \\_SB_.PCI0.I2C2 failed', level=3)) == 1, run.logs


SCENARIOS = [
    ('pci', dsdt_pci, ['dma=direct'] + PCI_QUERIES, check_pci),
    ('translated', dsdt_pci, ['dma=translated'], check_translated),
    ('no-tables-route', dsdt_pci, ['dma=none'], check_no_tables_route),
    ('dma', dsdt_dma, ['dma=direct'], check_dma),
    ('incoherent', dsdt_bad_root, ['dma=incoherent'], None),
    ('failures', dsdt_failures, ['dma=direct', 'read=\\_SB.FRAM.VALU'], check_failures),
    ('bad-root', dsdt_bad_root, ['dma=direct'], check_bad_root),
    ('bad-windows', dsdt_bad_windows, ['dma=direct'], check_bad_windows),
    ('motherboard', dsdt_motherboard, ['dma=direct', 'motherboard'], check_motherboard),
    ('repeat-page', dsdt_config, ['dma=direct'] + CONFIG_READS, check_repeat_page),
    ('ecam-refused', dsdt_config, ['dma=direct', 'ecam-busy', 'read=\\_SB.PCI0.RP1.VIDV'], check_ecam_refused),
    ('host', dsdt_config, ['dma=direct', 'host=0,0,255,ecam'] + CONFIG_READS, check_host),
    ('host-limit', dsdt_config, ['dma=direct', 'host=0,0,255,legacy'] + CONFIG_READS, check_host_limit),
    ('host-other-bus', dsdt_config, ['dma=direct', 'host=0,1,255,ecam'] + CONFIG_READS, check_host_other_bus),
    ('no-tables', dsdt_bad_root, ['dma=direct', 'query-fails'], check_no_tables),
    ('timeout', dsdt_timeout, ['dma=direct', TIMEOUT_QUERY, TIMEOUT_QUERY, 'wait=3000', TIMEOUT_QUERY,
                               'read=\\_SB.PCI0.PRTC'], check_timeout),
    ('load-timeout', dsdt_load_timeout, ['dma=direct', 'wait=4000', TIMEOUT_QUERY], check_load_timeout),
    ('power', dsdt_power, ['dma=direct', 'power=4', 'power=5', 'power=6'], check_power),
]

# Scenarios that run with LeakSanitizer on, so a request that is never
# freed fails them.
LEAK_CHECKED = {'timeout'}


def dsdt_incoherent():
    return aml.table('DSDT', aml.scope('\\_SB', pci_root('PCI0', 0, 0, 0xff)))


SCENARIOS[4] = ('incoherent', dsdt_incoherent, ['dma=incoherent'], check_incoherent)


# The x86 register blocks of namespace_test.c's full FADT.
PM1A_STATUS, PM1A_ENABLE = 0x600, 0x602
GPE0_ENABLE = 0x624
# The enable and status bits of the fixed events in PM1: timer, global lock,
# power button, sleep button and RTC. Other bits of PM1 enable are reserved,
# and ACPICA keeps them as they read.
FIXED_EVENTS = 0x0721
# With the SCI handler, ACPICA installs its global lock handler, which
# enables the global lock event (GBL_EN), with a FACS or without one.
GLOBAL_LOCK_ENABLE = 0x0020
# deviced installs a handler for the fixed power button, which enables it.
POWER_BUTTON_ENABLE = 0x0100
# Conform flags: an active-low direct GSI on x86, and the flags of link IRQs.
X86_DIRECT = 0x1f
LEVEL_LOW_SHARED = 0xf
LEVEL_HIGH_SHARED = 0xb
EEXISTS = 2
EBUSY = 9


def x86_link(path, uid, possible, current=None):
    """A PCI link device with legacy IRQ descriptors (level, active low,
    shared, as on a PC). current is the IRQ _CRS gives, or None for a link
    that is disabled until _SRS sets one. _SRS stores what it gets, so _CRS
    gives it after, and counts its calls in SRSC."""
    possible_irqs = aml.irq(*possible, edge=False, active_high=False, shared=True)
    current_irqs = aml.irq(*([] if current is None else [current]), edge=False, active_high=False, shared=True)
    return aml.device(path,
                      aml.name('_HID', aml.string('PNP0C0F')),
                      aml.name('_UID', aml.integer(uid)),
                      aml.name('_PRS', aml.resource_template(possible_irqs)),
                      aml.name('SRSV', aml.resource_template(current_irqs)),
                      aml.name('SRSC', aml.ZERO),
                      aml.method('_CRS', 0, aml.return_(aml.reference('SRSV'))),
                      aml.method('_SRS', 1, aml.store(aml.ARG0, aml.reference('SRSV')),
                                 aml.increment(aml.reference('SRSC'))))


def dsdt_x86(s5=True, bad_s5=False, slow_pts=False):
    """A DSDT shaped like QEMU q35's: \\_PIC picks the _PRT routes, links of
    both kinds, \\_S5 and _PTS. With slow_pts, _PTS waits 3 seconds before
    it stores its argument."""
    sleep = []
    if bad_s5:
        sleep = [aml.name('_S5', aml.package())]
    elif s5:
        sleep = [aml.name('_S5', aml.package(aml.integer(5), aml.integer(2), aml.ZERO, aml.ZERO))]
    apic_routes = aml.package(
        aml.prt_entry(3, 0, None, 5),             # a direct GSI: IRQ 5 is used once
        aml.prt_entry(2, 0, '\\_SB.LNKB', 0),     # current IRQ 10: used once
        aml.prt_entry(1, 0, '\\_SB.LNKA', 0),     # no IRQ yet: 11 is the least used
        aml.prt_entry(4, 0, '\\_SB.GSIA', 0),
        aml.prt_entry(5, 0, '\\_SB.LNKN', 0),     # no _PRS
        aml.prt_entry(6, 0, '\\_SB.LNKA', 0),     # the same link again
        aml.prt_entry(7, 0, '\\_SB.LNKS', 0))     # _SRS takes no effect
    pic_routes = aml.package(*[aml.prt_entry(device, 0, '\\_SB.LNKP', 0) for device in range(1, 7)])
    prt = aml.method('_PRT', 0,
                     aml.if_(aml.lequal(aml.reference('\\PICM'), aml.ZERO), aml.return_(pic_routes)),
                     aml.return_(apic_routes))
    return aml.table('DSDT',
                     aml.name('PICM', aml.ZERO),
                     aml.name('PICC', aml.ZERO),
                     aml.method('_PIC', 1, aml.store(aml.ARG0, aml.reference('PICM')),
                                aml.increment(aml.reference('PICC'))),
                     aml.name('PTSV', aml.ZERO),
                     aml.method('_PTS', 1, *([aml.sleep(1500), aml.sleep(1500)] if slow_pts else []),
                                aml.store(aml.ARG0, aml.reference('PTSV'))),
                     *sleep,
                     aml.scope('\\_SB',
                               osc_method(),
                               x86_link('LNKA', 1, [5, 10, 11]),
                               x86_link('LNKB', 2, [10, 11], current=10),
                               x86_link('LNKP', 3, [3], current=3),
                               aml.device('LNKN', aml.name('_HID', aml.string('PNP0C0F')),
                                          aml.name('_UID', aml.integer(4)),
                                          aml.name('_CRS', aml.resource_template(
                                              aml.irq(9, edge=False, active_high=False, shared=True)))),
                               # A link whose _SRS takes no effect: it stays
                               # without a current IRQ.
                               aml.device('LNKS', aml.name('_HID', aml.string('PNP0C0F')),
                                          aml.name('_UID', aml.integer(5)),
                                          aml.name('_PRS', aml.resource_template(
                                              aml.irq(7, edge=False, active_high=False, shared=True))),
                                          aml.name('_CRS', aml.resource_template(
                                              aml.irq(edge=False, active_high=False, shared=True))),
                                          aml.method('_SRS', 1)),
                               link('GSIA', 16),
                               pci_root('PCI0', 0, 0, 0xff, prt, cca=None)))


X86_QUERIES = ['irq=1,-,1,0,1', 'irq=1,-,6,0,1', 'irq=1,-,2,0,1', 'irq=1,-,3,0,1', 'irq=1,-,4,0,1',
               'irq=1,-,5,0,1', 'irq=1,-,7,0,1']


def check_x86_load(run, sci=True):
    """What every x86 load must show: the SCI reserved on IRQ 9 (level,
    active low, shared), or with sci=False events off, the enable bits the
    firmware left cleared, \\_PIC(1) before any _PRT."""
    assert run.starts['start namespace'] == (0, OK), run.starts
    check_jobs(run, sci)
    if sci:
        check_x86_sci_reserved(run)
    else:
        assert run.all('sci') == ['-1 0x0'], run.all('sci')
        assert len(run.log(r'^acpi: ACPI events are off: no SCI handler', level=2)) == 1, run.logs
    assert not run.log(r'AcpiOsInstallInterruptHandler'), run.logs
    assert run.reads['\\PICM'] == (0, 1) and run.reads['\\PICC'] == (0, 1), run.reads
    # Loading the namespace disabled every fixed event and GPE, except the
    # global lock event and the power button when the SCI is there. This
    # DSDT has no GPE method.
    pm1, gpe = (int(value, 0) for value in run.all('enables')[0].split())
    assert pm1 & FIXED_EVENTS == ((GLOBAL_LOCK_ENABLE | POWER_BUTTON_ENABLE) if sci else 0) and gpe == 0, \
        run.all('enables')
    assert len(run.roots) == 1 and run.roots[0][5] == OK, run.roots


def check_x86_links(run):
    check_x86_load(run)
    # LNKA had no IRQ: 5 and 10 are used once, 11 not at all. One _SRS,
    # though two routes name LNKA.
    assert run.irqs['1,-,1,0,1'] == (OK, 11, LEVEL_LOW_SHARED), run.irqs
    assert run.irqs['1,-,6,0,1'] == (OK, 11, LEVEL_LOW_SHARED), run.irqs
    assert run.reads['\\_SB.LNKA.SRSC'] == (0, 1), run.reads
    assert run.irqs['1,-,2,0,1'] == (OK, 10, LEVEL_LOW_SHARED), run.irqs
    assert run.reads['\\_SB.LNKB.SRSC'] == (0, 0), run.reads
    # A direct GSI is active low on x86, the Extended IRQ link active high.
    assert run.irqs['1,-,3,0,1'] == (OK, 5, X86_DIRECT), run.irqs
    assert run.irqs['1,-,4,0,1'] == (OK, 16, LEVEL_HIGH_SHARED), run.irqs
    # A link without _PRS is refused, and so is a link that still has no
    # current IRQ after _SRS.
    assert run.irqs['1,-,5,0,1'][0] == ENOTSUPPORTED, run.irqs
    assert run.irqs['1,-,7,0,1'][0] == ENOTSUPPORTED, run.irqs
    assert run.log(r'^ACPI PCI: link \\_SB_.LNKS has no current IRQ that its _PRS lists$', level=2), run.logs
    # LNKN has no _PRS, so it is the one link without an IRQ.
    assert run.log(r'^acpi: 4 PCI links set up, 2 kept the IRQ of firmware, 2 got one$', level=1), run.logs
    assert run.log(r'^acpi: 1 of 5 PCI links have no IRQ, devices routed through them get no interrupt$',
                   level=2), run.logs
    # \_S5 was handed over once, and the power-off ran _PTS(5), turned the
    # GPEs and the power button off again and cleared the status of every
    # fixed event.
    assert run.all('sleepvalues') == ['5 5 2'], run.all('sleepvalues')
    assert run.all('poweroff') == ['begin', str(OK)], run.all('poweroff')
    assert run.reads['\\PTSV'] == (0, 5), run.reads
    pm1, gpe = (int(value, 0) for value in run.all('enables')[-1].split())
    assert pm1 & FIXED_EVENTS == GLOBAL_LOCK_ENABLE and gpe == 0, run.all('enables')
    cleared = 0
    for line in run.after('poweroff begin', 'portwrite'):
        port, width, value = (int(part, 0) for part in line.split())
        if port == PM1A_STATUS and width == 2:
            cleared |= value
    assert cleared & FIXED_EVENTS == FIXED_EVENTS, hex(cleared)


def check_x86_no_values(sleep_log):
    def check(run):
        check_x86_load(run)
        assert run.all('sleepvalues') in ([], ['5 5 2']), run.all('sleepvalues')
        assert run.log(sleep_log), run.logs
        # Without values the kernel refuses the power-off, and deviced runs
        # no _PTS for it.
        assert run.all('poweroff') == ['begin', str(OK)], run.all('poweroff')
        assert run.reads['\\PTSV'] == (0, 0), run.reads
    return check


def check_x86_pts_timeout(run):
    check_x86_sci_reserved(run)
    check_jobs(run, sci=True)
    # The preparation gave up while _PTS still ran, and _PTS ended later on
    # the AML thread.
    assert run.all('poweroff') == ['begin', str(ETIMEOUT)], run.all('poweroff')
    assert run.log(r'^acpi: the power-off preparation did not finish within 1000 ms \(it ran for \d+ ms\), '
                   r'its caller gives up$', level=3), run.logs
    assert run.log(r'^acpi: the power-off preparation finished after \d+ ms, after its caller gave up, and its '
                   r'result is dropped \(0\)$', level=2), run.logs


def dsdt_x86_events():
    """A DSDT with a level GPE method (_L01 counts its calls in GPEC), a
    control method power button whose _PRW names GPE 3 (which has a method
    too), a device with a malformed _PRW, a method that notifies the button
    (NTFY) and one that takes the global lock (GLCK)."""
    return aml.table('DSDT',
                     aml.name('GPEC', aml.ZERO),
                     aml.name('GLOK', aml.ZERO),
                     aml.scope('\\_GPE', aml.method('_L01', 0, aml.increment(aml.reference('\\GPEC'))),
                               aml.method('_L03', 0, aml.increment(aml.reference('\\GPEC')))),
                     aml.scope('\\_SB',
                               aml.device('PWRB', aml.name('_HID', aml.string('PNP0C0C')),
                                          aml.name('_PRW', aml.package(aml.integer(3), aml.integer(4)))),
                               aml.device('BADW', aml.name('_HID', aml.string('PNP0C0D')),
                                          aml.name('_PRW', aml.integer(5)))),
                     aml.method('NTFY', 0, aml.notify(aml.reference('\\_SB.PWRB'), aml.integer(0x80)),
                                aml.return_(aml.ONE)),
                     aml.method('GLCK', 0,
                                aml.store(aml.acquire(aml.reference('\\_GL_'), 0xFFFF), aml.LOCAL0),
                                aml.store(aml.ONE, aml.reference('GLOK')),
                                aml.release(aml.reference('\\_GL_')),
                                aml.return_(aml.reference('GLOK'))))


def check_x86_sci_reserved(run):
    """The namespace loaded and the SCI is reserved on IRQ 9, level, active
    low and shared."""
    assert run.starts['start namespace'] == (0, OK), run.starts
    assert run.all('sci') == ['9 0xf'], run.all('sci')
    assert run.log(r'^acpi: SCI on IRQ 9, 2 event blocks, 5 event registers$', level=1), run.logs
    assert not run.log(r'^acpi: ACPI events are off'), run.logs


def check_x86_sci(run):
    """The GPEs after the load: GPE 1 (_L01) enabled by AcpiUpdateAllGpes,
    GPE 3 left off as the wake GPE of the button's _PRW, and the malformed
    _PRW counted. Then a level GPE: raised, masked by the fast handler,
    handed to ACPICA by the SCI job, its method run on the AML thread, its
    status cleared and its enable bit back in hardware. Then an SCI with
    nothing of ACPI pending, which the fast handler does not handle, a
    power button press, and a Notify 0x80 of the button."""
    check_x86_sci_reserved(run)
    assert run.log(r'^acpi: GPEs enabled, 1 wake GPEs from _PRW, fixed power button logged$', level=1), run.logs
    assert run.log(r'^acpi: 1 devices with _PRW could not be set up for wake$', level=2), run.logs
    assert run.log(r'^acpi: reading _PRW of \\_SB_\.BADW failed: ', level=1), run.logs
    assert run.all('gpe') == ['0x0 0x2', '0x0 0x2'], run.all('gpe')
    assert run.all('fire') == ['gpe1 1', 'none 0', 'powerbutton 1'], run.all('fire')
    assert run.reads['\\GPEC'] == (0, 1), run.reads
    assert run.log(r'^acpi: power button pressed$', level=1), run.logs
    # ACPICA cleared the status, and the enable bit is back.
    pm1_status, pm1_enable = (int(value, 0) for value in run.all('pm1')[0].split())
    assert pm1_status & POWER_BUTTON_ENABLE == 0 and pm1_enable & POWER_BUTTON_ENABLE, run.all('pm1')
    assert run.log(r'^acpi: notify 0x80 for \\_SB_\.PWRB, not handled yet$', level=1), run.logs


def check_x86_global_lock(run):
    """Firmware holds the global lock. ACPICA waits for it, and only the
    global lock event that ACPICA's SCI handler takes on the SCI job wakes
    it. GLCK then gets the lock."""
    check_x86_sci_reserved(run)
    assert run.all('fire') == ['globallock 1'], run.all('fire')
    assert run.all('global lock') == [f'{OK} 0x1'], run.all('global lock')


def check_x86_events_off(reason, gpe_in_ports=True):
    """The SCI could not be set up: one line gives the reason, and the
    namespace loads with events off. GPE0 in memory is not printed."""
    def check(run):
        if gpe_in_ports:
            check_x86_load(run, sci=False)
        else:
            assert run.starts['start namespace'] == (0, OK), run.starts
            assert run.all('sci') == ['-1 0x0'], run.all('sci')
            assert len(run.log(r'^acpi: ACPI events are off: no SCI handler', level=2)) == 1, run.logs
        assert len(run.log(reason, level=2)) == 1, run.logs
    return check


def dsdt_x86_penalty():
    """Links for the penalty table (Linux's pci_link.c), in _PRT order:
    LNKZ [3, 4], firmware set 4: keeps it, no _SRS.
    LNKK [11, 12], firmware set 11: keeps it, and 11 costs PCI_USING more.
    LNKW [10, 11]: 10, which would tie with 11 without LNKK's use.
    LNKX [9, 10]: IRQ 9 is the SCI, so 10.
    LNKV [5, 6], and device 6 routes to GSI 6 directly: direct GSIs are not
    counted, so the last entry (6) wins.
    LNKY [0, 1, 2]: the timer, the keyboard and the cascade, refused.
    LNKU [9]: only the SCI. Taken when the SCI is level and active low,
    refused when the MADT says the SCI is active high (madt-sci-high)."""
    routes = aml.package(
        aml.prt_entry(1, 0, '\\_SB.LNKZ', 0),
        aml.prt_entry(9, 0, '\\_SB.LNKK', 0),
        aml.prt_entry(2, 0, '\\_SB.LNKW', 0),
        aml.prt_entry(3, 0, '\\_SB.LNKX', 0),
        aml.prt_entry(4, 0, '\\_SB.LNKV', 0),
        aml.prt_entry(6, 0, None, 6),
        aml.prt_entry(7, 0, '\\_SB.LNKY', 0),
        aml.prt_entry(8, 0, '\\_SB.LNKU', 0))
    return aml.table('DSDT',
                     aml.name('PICM', aml.ZERO),
                     aml.method('_PIC', 1, aml.store(aml.ARG0, aml.reference('PICM'))),
                     aml.scope('\\_SB',
                               osc_method(),
                               x86_link('LNKZ', 1, [3, 4], current=4),
                               x86_link('LNKK', 7, [11, 12], current=11),
                               x86_link('LNKW', 2, [10, 11]),
                               x86_link('LNKX', 3, [9, 10]),
                               x86_link('LNKV', 4, [5, 6]),
                               x86_link('LNKY', 5, [0, 1, 2]),
                               x86_link('LNKU', 6, [9]),
                               pci_root('PCI0', 0, 0, 0xff, aml.name('_PRT', routes), cca=None)))


PENALTY_QUERIES = ['irq=1,-,%d,0,1' % device for device in (1, 9, 2, 3, 4, 7, 8)]
PENALTY_READS = ['read=\\_SB.LNK%s.SRSC' % name for name in 'ZKWXVYU']


def check_x86_penalty(sci_high):
    def check(run):
        assert run.starts['start namespace'] == (0, OK), run.starts
        assert run.irqs['1,-,1,0,1'][:2] == (OK, 4), run.irqs
        assert run.reads['\\_SB.LNKZ.SRSC'] == (0, 0), run.reads
        assert run.irqs['1,-,9,0,1'][:2] == (OK, 11), run.irqs
        assert run.reads['\\_SB.LNKK.SRSC'] == (0, 0), run.reads
        assert run.irqs['1,-,2,0,1'][:2] == (OK, 10), run.irqs
        assert run.irqs['1,-,3,0,1'][:2] == (OK, 10), run.irqs
        assert run.irqs['1,-,4,0,1'][:2] == (OK, 6), run.irqs
        assert run.irqs['1,-,7,0,1'][0] == ENOTSUPPORTED, run.irqs
        assert run.reads['\\_SB.LNKY.SRSC'] == (0, 0), run.reads
        if sci_high:
            assert run.irqs['1,-,8,0,1'][0] == ENOTSUPPORTED, run.irqs
            assert run.reads['\\_SB.LNKU.SRSC'] == (0, 0), run.reads
            summary = '^acpi: 5 PCI links set up, 2 kept the IRQ of firmware, 3 got one$'
            failed = '^acpi: 2 of 7 PCI links have no IRQ'
        else:
            assert run.irqs['1,-,8,0,1'][:2] == (OK, 9), run.irqs
            summary = '^acpi: 6 PCI links set up, 2 kept the IRQ of firmware, 4 got one$'
            failed = '^acpi: 1 of 7 PCI links have no IRQ'
        assert run.log(summary, level=1), run.logs
        assert run.log(failed, level=2), run.logs
        assert run.log(r'^ACPI PCI: link \\_SB_\.LNKY: every IRQ of its _PRS is taken or reserved', level=1), run.logs
    return check


X86_OPTIONS = ['x86', 'dma=direct'] + X86_QUERIES + ['read=\\PICM', 'read=\\PICC', 'read=\\_SB.LNKA.SRSC',
                                                    'read=\\_SB.LNKB.SRSC', 'poweroff', 'read=\\PTSV']

# (name, DSDT, options, check), run with the x86 build.
X86_SCENARIOS = [
    ('x86-links', dsdt_x86, X86_OPTIONS, check_x86_links),
    ('x86-no-s5', lambda: dsdt_x86(s5=False), X86_OPTIONS,
     check_x86_no_values(r'^acpi: the firmware has no \\_S5')),
    ('x86-bad-s5', lambda: dsdt_x86(bad_s5=True), X86_OPTIONS,
     check_x86_no_values(r'^acpi: \\_S5 can\'t be read')),
    ('x86-refused', dsdt_x86, X86_OPTIONS + [f'sleep-result={EEXISTS}'],
     check_x86_no_values(r'^acpi: the kernel refused the \\_S5 values')),
    ('x86-penalty', dsdt_x86_penalty, ['x86', 'dma=direct'] + PENALTY_QUERIES + PENALTY_READS,
     check_x86_penalty(sci_high=False)),
    ('x86-penalty-sci-high', dsdt_x86_penalty, ['x86', 'dma=direct', 'madt-sci-high'] + PENALTY_QUERIES +
     PENALTY_READS, check_x86_penalty(sci_high=True)),
    ('x86-sci', dsdt_x86_events, ['x86', 'dma=direct', 'print-gpe', 'fire-gpe=1', 'fire-none', 'read=\\GPEC',
                                  'fire-power-button', 'read=\\NTFY', 'wait-events'], check_x86_sci),
    ('x86-global-lock', dsdt_x86_events, ['x86', 'dma=direct', 'facs', 'gl-firmware'], check_x86_global_lock),
    ('x86-sci-refused', dsdt_x86, X86_OPTIONS + [f'sci-refused={EBUSY}'],
     check_x86_events_off(r'^acpi: ACPI events are off: reserving the SCI on IRQ 9 failed: 9$')),
    ('x86-gpe-memory', dsdt_x86, X86_OPTIONS + ['gpe-memory'],
     check_x86_events_off(r'^acpi: ACPI events are off: the GPE0 block at 0xa400000 \(space 0\) is not in I/O ports$',
                          gpe_in_ports=False)),
    ('x86-ports', lambda: dsdt_config(cca=None), ['x86', 'dma=direct', 'no-mcfg'] + CONFIG_READS, check_x86_ports),
    ('x86-ports-host', lambda: dsdt_config(cca=None), ['x86', 'dma=direct', 'no-mcfg', 'host=0,0,255,legacy'] +
     CONFIG_READS, check_x86_ports_host),
    ('x86-pts-timeout', lambda: dsdt_x86(slow_pts=True), ['x86', 'dma=direct', 'poweroff', 'wait=3000'],
     check_x86_pts_timeout),
]


def build(temporary, archive, replace=None, arch='arm64', short_deadlines=True):
    """Builds the test, with the deviced files built for arch ('arm64' or
    'x86', the host). replace maps a source path to its changed text.
    short_deadlines builds namespace.c with DEADLINE_FLAGS."""
    replace = replace or {}
    objects = []
    flags = osl.COMMON + osl.STRICT + DEVICED_FLAGS + (DEADLINE_FLAGS if short_deadlines else [])
    for path in DEVICED + PCI_HOST + LAYER_SOURCES + [TEST, SCI_FAKE] + EVALUATE_SOURCES:
        text = osl.absolute_includes(replace.get(path, (ROOT / path).read_text()), path)
        source = Path(temporary) / ('ns-' + arch + '-' + Path(path).name)
        source.write_text(text)
        output = source.with_suffix('.o')
        extra = ARM64_FLAGS if path in DEVICED + PCI_HOST and arch == 'arm64' else []
        extra += PCI_HOST_FLAGS if path in PCI_HOST + [TEST] else []
        subprocess.run(flags + extra + ['-c', str(source), '-o', str(output)], check=True)
        objects.append(str(output))
    uuid = Path(temporary) / 'ns-utuuid.o'
    subprocess.run(osl.COMMON + ['-w', '-DACPI_LIBRARY', '-UACPI_USE_LOCAL_CACHE', '-c', str(ROOT / UUID_SOURCE),
                                 '-o', str(uuid)], check=True)
    objects.append(str(uuid))
    # Linked before the archive, so the archive's evglock.c is not used.
    global_lock = Path(temporary) / ('ns-' + arch + '-evglock.o')
    subprocess.run(osl.COMMON + ['-O1', '-w'] + GLOBAL_LOCK_FLAGS + ['-c', str(ROOT / GLOBAL_LOCK_SOURCE),
                                                                     '-o', str(global_lock)], check=True)
    objects.append(str(global_lock))
    binary = Path(temporary) / ('namespace-test-' + arch)
    subprocess.run(flags + objects + [str(archive), '-o', str(binary)], check=True)
    return binary


def build_all(temporary, archive, replace=None):
    return {arch: build(temporary, archive, replace, arch) for arch in ('arm64', 'x86')}


def run_binary(binary, dsdt, options, temporary, timeout=60, leaks=False):
    path = Path(temporary) / 'dsdt.aml'
    path.write_bytes(dsdt)
    result = subprocess.run([str(binary), str(path)] + options, capture_output=True, text=True, timeout=timeout,
                            env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=' + ('1' if leaks else '0')})
    return result


def run_scenarios(binaries, temporary, check=True):
    scenarios = [('arm64',) + scenario for scenario in SCENARIOS] + \
        [('x86',) + scenario for scenario in X86_SCENARIOS]
    for arch, name, dsdt, options, checker in scenarios:
        try:
            result = run_binary(binaries[arch], dsdt(), options, temporary, leaks=name in LEAK_CHECKED)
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
            if checker is not None:
                checker(run)
        except AssertionError as error:
            if check:
                raise SystemExit(f'scenario {name}: {error}\n{result.stdout}')
            return False
        if check:
            print(f'scenario {name}: PASS', flush=True)
    return True


# Each mutation puts a plausible mistake into a deviced source and must make
# a scenario fail: (source, text, replacement, reason).
MUTATIONS = [
    ('services/deviced/bus/pci/acpi-query.c', 'DeviceAcpiCallInitialize(&call, "_PS0")', 'DeviceAcpiCallInitialize(&call, "_PS3")',
     'the power step runs another method'),
    ('services/deviced/bus/pci/acpi-query.c', '    return AcpiNamespaceEvaluate(handle, path, &call.Request);', '    return OS_EOK;',
     'the power step runs no method'),
    ('services/deviced/bus/pci/acpi-query.c', '    status = AcpiEvaluateCheckRequest(path, request);', '    status = OS_EOK;',
     'a driver of a PCI function may run a power method'),
    (FIRMWARE + 'namespace.c', '    if (ACPI_COMPARE_NAMESEG(&name, METHOD_NAME__INI)) {\n        g_methodFailures.Ini++;',
     '    if (ACPI_COMPARE_NAMESEG(&name, METHOD_NAME__INI)) {\n        g_methodFailures.Other++;',
     '_INI failures are not counted'),
    (FIRMWARE + 'namespace.c', '        g_methodFailures.Sta++;', '        g_methodFailures.Other++;',
     '_STA failures are not counted'),
    (FIRMWARE + 'namespace.c', '    return amlStatus;\n}', '    return AE_OK;\n}', 'a failing method is hidden'),
    (FIRMWARE + 'namespace.c', '    status = AcpiInstallExceptionHandler(__CountMethodFailure);',
     '    status = AE_OK;', 'the failure counter is not installed'),
    (FIRMWARE + 'namespace.c', '    AcpiPciInitializeConfig();\n', '', 'PCI configuration access is not set up'),
    (FIRMWARE + 'namespace.c', '    AcpiPciScan();\n    return OS_EOK;', '    return OS_EOK;', 'the PCI roots are not scanned'),
    (FIRMWARE + 'namespace.c', '    status = AcpiInitializeObjects(ACPI_FULL_INITIALIZATION);',
     '    status = AcpiInitializeObjects(ACPI_NO_DEVICE_INIT);', '_INI is not run'),
    (FIRMWARE + 'namespace.c', '        case __NamespaceLoaded:\n        case __NamespaceAbsent:\n            __DmStartupFromStatus(OS_EOK, result);\n            return;',
     '        case __NamespaceLoaded:\n        case __NamespaceAbsent:\n            break;', 'the namespace is loaded twice'),
    (FIRMWARE + 'namespace.c', '    // kernel answered on a system without them.\n'
                               '    if (g_namespaceState != __NamespaceLoaded) {\n        return OS_ENOENT;',
     '    // kernel answered on a system without them.\n'
     '    if (g_namespaceState == __NamespaceAbsent) {\n        return OS_ENOENT;',
     'queries run without a namespace'),
    (FIRMWARE + 'namespace.c', '    request->State = __AmlRequestDone;\n', '',
     'a request is never finished'),
    # Deadlines of the AML requests.
    (FIRMWARE + 'namespace.c', 'usched_cnd_timedwait(&g_aml.Signal, &g_aml.Lock, &deadline)',
     'usched_cnd_timedwait(&g_aml.Signal, &g_aml.Lock, NULL)', 'a request has no deadline'),
    (FIRMWARE + 'namespace.c', '    [__AmlOperationPowerOffPrepare] = { "power-off preparation", __AML_POWER_OFF_DEADLINE_MS }',
     '    [__AmlOperationPowerOffPrepare] = { "power-off preparation", __AML_LOAD_DEADLINE_MS }',
     'the power-off preparation waits as long as the load'),
    (FIRMWARE + 'namespace.c', '                (unsigned long long)__MillisecondsSince(&request->Started), request->Status);\n'
     '        __FreeRequest(request);\n',
     '                (unsigned long long)__MillisecondsSince(&request->Started), request->Status);\n',
     'an abandoned request is never freed'),
    (FIRMWARE + 'namespace.c', '          kind->Name, kind->DeadlineMs, (unsigned long long)ranMs);\n}',
     '          kind->Name, kind->DeadlineMs, (unsigned long long)ranMs);\n    __FreeRequest(request);\n}',
     'the caller frees a request the AML thread still runs'),
    (FIRMWARE + 'namespace.c', '        __RemoveQueued(request);\n', '',
     'a request that gave up stays on the queue after it is freed'),
    (FIRMWARE + 'namespace.c', '    if (request->State == __AmlRequestQueued) {\n        __RemoveQueued(request);',
     '    if (0) {\n        __RemoveQueued(request);', 'a request that gave up before it started still runs'),
    (FIRMWARE + 'namespace.c', '        g_aml.Load = __AmlLoadAbandoned;\n', '',
     'an abandoned load is not recorded'),
    (FIRMWARE + 'namespace.c', '            *(union AcpiPciResult*)output = request->PciResult;\n', '',
     'the answer of a PCI query is not given to the caller'),
    (FIRMWARE + 'namespace.c', '    usched_job_parameters_set_detached(&parameters, true);\n', '',
     'the AML thread runs on the main unit'),
    (FIRMWARE + 'pci-config.c', '    if (AcpiNamespaceLoadAbandoned()) {', '    if (0) {',
     'PCI configuration is accessed after the load was abandoned'),
    (FIRMWARE + 'namespace.c', "    if (!AcpiGbl_ReducedHardware) {\n        sciStatus = AcpiSciPrepare();\n    }\n\n    // A timed out load is not tried again. The AML thread may still be\n    // running it, so a new request would wait behind it, and ACPICA can't\n    // load a namespace twice.\n    status = __StartAmlThread();\n",
     '    status = __StartAmlThread();\n    if (!AcpiGbl_ReducedHardware) {\n        sciStatus = AcpiSciPrepare();\n    }\n',
     'the SCI is prepared after the AML thread started'),
    (FIRMWARE + 'pci-roots.c', "    if ((value & 3) != 3) {\n        __FreeRoot(root);", "    if (0) {\n        __FreeRoot(root);",
     'a root that _STA hides is listed'),
    (FIRMWARE + 'pci-roots.c', '            status = AE_BAD_DATA;\n            goto leave_out;\n', '            continue;\n',
     'overlapping roots are accepted'),
    (FIRMWARE + 'pci-roots.c', '    __FreeRoot(root);\n    return status == AE_NO_MEMORY ? status : AE_OK;',
     '    __FreeRoot(root);\n    return status;', 'a bad root ends the scan'),
    (FIRMWARE + 'pci-roots.c', '    } else if (address->ResourceSource.StringLength) {', '    } else if (0) {',
     'a window of another device is used'),
    (FIRMWARE + 'pci-roots.c', '    __LeaveOutSharedWindows(root);\n', '', 'a window of an earlier root is used'),
    ('services/deviced/bus/pci/dma.c', '    entry->Attributes &= PCI_WINDOW_PREFETCHABLE;\n', '',
     'the kernel gets the marks of deviced'),
    (FIRMWARE + 'pci-roots.c', '    root->Value.BusEnd = (uint8_t)maximum;', '    root->Value.BusEnd = 0xff;',
     'the bus range end is lost'),
    (FIRMWARE + 'pci-roots.c', '            value.Attributes = PCI_WINDOW_PREFETCHABLE;', '',
     'prefetchable windows are not marked'),
    (FIRMWARE + 'pci-roots.c', '    __LogRoot(root);\n', '', 'roots are not logged'),
    (FIRMWARE + 'pci-roots.c', '    AcpiPciReadMotherboard();\n', '', 'the motherboard ranges are not read'),
    (FIRMWARE + 'pci-motherboard.c', '        return status == AE_NO_MEMORY ? status : AE_OK;', '        return status;',
     'a motherboard device that fails ends the list'),
    (FIRMWARE + 'pci-motherboard.c', 'AcpiGetDevices(ids[i], __ReadMotherboardDevice, NULL, NULL);',
     'AcpiGetDevices(NULL, __ReadMotherboardDevice, NULL, NULL);', 'every device is taken for a motherboard device'),
    (FIRMWARE + 'pci-roots.c', '    return AcpiPciRoute(bus, query, &result->Interrupt);',
     '    return AcpiPciRoute(root->Handle, query, &result->Interrupt);', 'bridges are not followed'),
    (FIRMWARE + 'pci-routing.c', '#else\n#define __DIRECT_GSI_CONFORM (INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_FIXED | \\\n'
     '    INTERRUPT_ACPICONFORM_TRIGGERMODE | INTERRUPT_ACPICONFORM_SHAREABLE)',
     '#else\n#define __DIRECT_GSI_CONFORM (INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_FIXED | \\\n'
     '    INTERRUPT_ACPICONFORM_TRIGGERMODE | INTERRUPT_ACPICONFORM_POLARITY | INTERRUPT_ACPICONFORM_SHAREABLE)',
     'direct GSIs are active low on AArch64'),
    (FIRMWARE + 'pci-routing.c', 'irq->Polarity != ACPI_ACTIVE_HIGH ||', 'false ||', 'active-low links are accepted'),
    (FIRMWARE + 'pci-routing.c', '        if (link->Scan == __PciLinkInterruptFound) {\n            link->Scan = __PciLinkEnded;\n        }',
     '        link->Scan = __PciLinkEnded;', 'an empty link is accepted'),
    (FIRMWARE + 'pci-routing.c', '        if ((entry->Address >> 16) != query->Address.Device || entry->Pin != query->Pin - 1U) {',
     '        if ((entry->Address >> 16) != query->Address.Device) {', 'the pin is ignored'),
    (FIRMWARE + 'pci-dma.c', '    if (!properties.CoherencyPresent || !properties.Coherent || properties.HasDma) {',
     '    if (!properties.CoherencyPresent || properties.HasDma) {', '_CCA 0 gets DMA'),
    (FIRMWARE + 'pci-dma.c', '    if (properties.CoherencyPresent && (properties.Coherent ? 1U : 0U) != route.TableCoherent) {',
     '    if (0) {', 'disagreeing tables are accepted'),
    (FIRMWARE + 'pci-dma.c', '    dmaOut->Flags = route.Flags;', '    dmaOut->Flags = ACPI_PCI_DMA_DIRECT;',
     'translated DMA is reported as direct'),
    (FIRMWARE + 'pci-dma.c', '        return OSERR_VALID(routeOut->Status) ? (oserr_t)routeOut->Status : OS_EUNKNOWN;',
     '        return OS_EOK;', 'a missing table route gives DMA'),
    (FIRMWARE + 'pci-config.c', '        physical = entry->Address + ((uint64_t)id->Bus << 20) +\n            ((uint64_t)id->Device << 15)',
     '        physical = entry->Address + ((uint64_t)id->Bus << 20) +\n            ((uint64_t)id->Device << 12)',
     'the device number is placed wrong'),
    (FIRMWARE + 'pci-config.c', '        *value = DeviceIoRead(&io, reg, bytes);', '        *value = 0;',
     'configuration reads return nothing'),
    (FIRMWARE + 'pci-config.c', 'destroy:\n    status = DeviceIoDestroy(&io);\n    if (status != OS_EOK) {\n'
     '        ERROR("ACPI PCI: %u:%u:%u.%u register 0x%x: removing the registration of configuration space',
     'destroy:\n    status = OS_EOK;\n    if (status != OS_EOK) {\n'
     '        ERROR("ACPI PCI: %u:%u:%u.%u register 0x%x: removing the registration of configuration space',
     'a configuration page stays registered'),
    (FIRMWARE + 'pci-config.c', '    g_pciMcfg = table;\n    g_pciMcfgState = __McfgValid;',
     '    g_pciMcfg = table;\n    g_pciMcfgState = __McfgAbsent;', 'the MCFG is never used'),
    (FIRMWARE + 'pci-config.c', '    if (__AccessThroughHost(id, reg, bytes, value, write, &result) != OS_ENOENT) {',
     '    if (0) {', 'AML maps pages below a registered host'),
    (FIRMWARE + 'pci-config.c', '                *value = hostValue;\n', '', 'a read through the host is lost'),
    (FIRMWARE + 'pci-config.c', '            *resultOut = AE_NOT_EXIST;\n', '            *resultOut = AE_OK;\n',
     'a register the host can\'t reach reads as success'),
    (FIRMWARE + 'pci-config.c', '((size_t)id->Device << 11)', '((size_t)id->Device << 12)',
     'the port address places the device wrong'),
    (FIRMWARE + 'pci-config.c', '    dataPort = __PCI_PORTS_DATA + (reg & 0x3);', '    dataPort = __PCI_PORTS_DATA;',
     'a byte access through the ports uses the wrong lane'),
    (FIRMWARE + 'pci-config.c', 'reg + bytes <= __PCI_PORTS_CONFIG_SIZE', 'reg + bytes <= __PCI_FUNCTION_CONFIG_SIZE',
     'an extended register goes through the ports'),
    (FIRMWARE + 'pci-config.c', '    if (id->Segment == 0 && reg + bytes', '    if (reg + bytes',
     'another segment goes through the ports'),
    (FIRMWARE + 'pci-config.c', 'destroy:\n    status = DeviceIoDestroy(&io);\n    if (status != OS_EOK) {\n'
     '        ERROR("ACPI PCI: %u:%u:%u.%u register 0x%x: removing the registration of the configuration ports',
     'destroy:\n    status = OS_EOK;\n    if (status != OS_EOK) {\n'
     '        ERROR("ACPI PCI: %u:%u:%u.%u register 0x%x: removing the registration of the configuration ports',
     'the configuration ports stay registered'),
    (FIRMWARE + 'pci-config.c', '    status = DeviceIoRelease(&io);\n    if (status != OS_EOK) {\n'
     '        ERROR("ACPI PCI: %u:%u:%u.%u register 0x%x: releasing the configuration ports',
     '    status = OS_EOK;\n    if (status != OS_EOK) {\n'
     '        ERROR("ACPI PCI: %u:%u:%u.%u register 0x%x: releasing the configuration ports',
     'the configuration ports stay acquired'),
    # x86.
    (FIRMWARE + 'namespace.c', '        status = AcpiEnableSubsystem(ACPI_NO_HANDLER_INIT);',
     '        status = AcpiEnableSubsystem(ACPI_FULL_INITIALIZATION);', 'the SCI handler is installed'),
    (FIRMWARE + 'namespace.c', '    AcpiPciSetInterruptModel();\n', '', '\\_PIC is not run'),
    (FIRMWARE + 'namespace.c', '    AcpiPciLinksSetup();\n', '', 'the PCI links are not set up'),
    (FIRMWARE + 'namespace.c', '    AcpiSleepValuesHandOver();\n', '', 'the \\_S5 values are not handed over'),
    (FIRMWARE + 'namespace.c', '            request->Status = AcpiSleepPowerOffPrepare();',
     '            request->Status = OS_EOK;', 'the power-off is not prepared'),
    (FIRMWARE + 'pci-routing.c', '#define __PIC_MODEL_IO_APIC 1', '#define __PIC_MODEL_IO_APIC 0',
     '\\_PIC asks for the 8259 PIC'),
    (FIRMWARE + 'pci-routing.c', '            __TakeIrq(&setup, link, link->Current.Irq);\n', '',
     'the IRQ a link keeps is not counted'),
    (FIRMWARE + 'pci-routing.c', '    status = __SetLinkIrq(link->Handle, link->Name, best);', '    status = OS_EOK;',
     '_SRS is not run'),
    (FIRMWARE + 'pci-routing.c', '        if (setup->Links[i].Handle == handle) {\n            return OS_EOK;',
     '        if (0) {\n            return OS_EOK;', 'a link is set up twice'),
    (FIRMWARE + 'pci-routing.c', '    if (choice->Polarity == ACPI_ACTIVE_LOW) {', '    if (0) {',
     'active-low links are reported active high'),
    (FIRMWARE + 'pci-routing.c', '    if (choice->Triggering == ACPI_LEVEL_SENSITIVE) {', '    if (0) {',
     'level links are reported edge triggered'),
    (FIRMWARE + 'pci-routing.c', '    if (choice->Shareable) {', '    if (0) {', 'shared links are reported exclusive'),
    (FIRMWARE + 'pci-routing.c', '    if (choice == NULL) {\n        WARNING("ACPI PCI: link %s has no current IRQ',
     '    if (choice == NULL) {\n        choice = &choices->Entries[0];\n    }\n    if (0) {\n        WARNING("ACPI PCI: link %s has no current IRQ',
     'a link without a current IRQ answers its first possible one'),
    (FIRMWARE + 'sleep.c', '    if (!__HasSleepRegisters()) {', '    if (1) {', '\\_S5 is never read'),
    (FIRMWARE + 'sleep.c', '    if (g_sleepValues != __SleepValuesGiven) {', '    if (0) {',
     '_PTS runs although the kernel has no values'),
    (FIRMWARE + 'sleep.c', '    status = AcpiEnterSleepStatePrep(ACPI_STATE_S5);', '    status = AE_OK;', '_PTS is not run'),
    (FIRMWARE + 'sleep.c', '    status = AcpiDisableAllGpes();', '    status = AE_OK;', 'the GPEs stay enabled'),
    (FIRMWARE + 'sleep.c', '        status = AcpiClearEvent(event);', '        status = AE_OK;',
     'the fixed event status stays set'),
    (FIRMWARE + 'sleep.c', '    if (acpiStatus == AE_NOT_FOUND) {', '    if (0) {', 'a missing \\_S5 is not reported'),
    # The SCI (stage A4, step 2).
    (FIRMWARE + 'namespace.c', '    if (AcpiGbl_ReducedHardware || sciStatus == OS_EOK) {',
     '    if (AcpiGbl_ReducedHardware || (sciStatus == OS_EOK && 0)) {',
     'the SCI is prepared, but ACPICA installs no handlers'),
    (FIRMWARE + 'sci.c', '    g_sci.Interrupt.Line.AcpiConform = __SCI_LINE_FLAGS;\n', '',
     'the SCI is reserved without level, active low and shared'),
    (FIRMWARE + 'sci.c', '    result = handler->Routine(handler->Context);',
     '    result = ACPI_INTERRUPT_HANDLED;\n    (void)handler;',
     'the SCI job does not run ACPICA\'s handler'),
    (FIRMWARE + 'sci.c', '    if (g_sci.State != __SciReady) {\n        return AE_NOT_FOUND;',
     '    if (1) {\n        return AE_NOT_FOUND;', 'ACPICA reads the masked enable registers'),
    (FIRMWARE + 'sci.c', '        reg->Events = pm1 ? __PM1_EVENTS : 0xFF;', '        reg->Events = pm1 ? 0 : 0xFF;',
     'the fast handler ignores the fixed events'),
    (FIRMWARE + 'sci.c', '    if (address->SpaceId != ACPI_ADR_SPACE_SYSTEM_IO || address->Address + length > 0x10000) {',
     '    if (0) {', 'an event block in memory is taken for ports'),
    (osl.XF, '    status = AcpiSciPortAccess(Address, Width, Value, 0);', '    status = AE_NOT_FOUND;',
     'the layer reads the event blocks itself'),
    # The GPEs and the power button (stage A4, step 2, stage 3).
    (FIRMWARE + 'namespace.c', '        AcpiEventsEnable();\n', '', 'the GPEs and the power button are not set up'),
    (FIRMWARE + 'events.c', '    status = AcpiSetupGpeForWake(device, gpeDevice, gpeNumber);', '    status = AE_OK;',
     'wake GPEs are enabled at runtime'),
    (FIRMWARE + 'events.c', '        *gpeNumber = (UINT32)gpe->Integer.Value;', '        *gpeNumber = (UINT32)gpe->Integer.Value + 1;',
     'the wrong GPE is set up for wake'),
    (FIRMWARE + 'events.c', '    status = AcpiUpdateAllGpes();', '    status = AE_OK;', 'no GPE is enabled'),
    (FIRMWARE + 'events.c', '        status = AcpiInstallFixedEventHandler(ACPI_EVENT_POWER_BUTTON, __PowerButtonPressed, NULL);',
     '        status = AE_OK;', 'the power button has no handler'),
    (FIRMWARE + 'events.c', '    if (!(AcpiGbl_FADT.Flags & ACPI_FADT_POWER_BUTTON)) {', '    if (AcpiGbl_FADT.Flags & ACPI_FADT_POWER_BUTTON) {',
     'the power button flag of the FADT is read the wrong way round'),
    (FIRMWARE + 'events.c', 'ACPI_ROOT_OBJECT, ACPI_ALL_NOTIFY, __NotifyHandler', 'ACPI_ROOT_OBJECT, ACPI_SYSTEM_NOTIFY, __NotifyHandler',
     'device notifications are not logged'),
    (FIRMWARE + 'events.c', '    status = AcpiDisableEvent(ACPI_EVENT_POWER_BUTTON, 0);', '    status = AE_OK;',
     'the power button stays enabled at S5'),
    (FIRMWARE + 'events.c', '        __LogWakeFailure(device, "reading _PRW", status);\n        counts->Failed++;',
     '        __LogWakeFailure(device, "reading _PRW", status);', 'a malformed _PRW is not counted'),
    # The link penalties (stage A4, step 2, stage 4).
    (FIRMWARE + 'pci-routing.c', '    __PENALTY_ISA_ALWAYS, __PENALTY_ISA_ALWAYS, __PENALTY_ISA_ALWAYS,\n',
     '    __PENALTY_ISA_TYPICAL, __PENALTY_ISA_TYPICAL, __PENALTY_ISA_TYPICAL,\n', 'IRQ 0 to 2 can be taken'),
    (FIRMWARE + 'pci-routing.c', '        if (bestPenalty > penalty) {', '        if (bestPenalty >= penalty) {',
     'between equal penalties the first entry wins'),
    (FIRMWARE + 'pci-routing.c', '    if (bestPenalty >= __PENALTY_ISA_ALWAYS) {', '    if (0) {',
     'an IRQ with the penalty ALWAYS is taken'),
    (FIRMWARE + 'pci-routing.c', '                if (override->SourceIrq == sci->Irq) {', '                if (0) {',
     'the MADT override of the SCI is not read'),
    # The global lock of the FACS (x86).
    (osl.XF, '        if (old & __GLOBAL_LOCK_HELD) {\n            new |= __GLOBAL_LOCK_PENDING;\n        }\n', '',
     'the pending bit is not set when firmware owns the global lock'),
    (osl.XF, '    return !(old & __GLOBAL_LOCK_HELD);', '    return 1;',
     'the global lock is taken while firmware owns it'),
]


def run_dsdt(path):
    """Loads a DSDT of a firmware dump and prints the counts."""
    with tempfile.TemporaryDirectory(prefix='vali-acpi-namespace-') as temporary:
        archive = osl.compile_acpica(temporary)
        binary = build(temporary, archive, short_deadlines=False)
        result = run_binary(binary, Path(path).read_bytes(), ['dma=translated', 'any-memory'], temporary,
                            timeout=600)
        run = Run(result.stdout)
        print(f'exit code {result.returncode}, finished {run.done}')
        if result.returncode != 0:
            print(result.stderr[-4000:])
        for line in run.log(r'^acpi: '):
            print(line)
        errors = len([1 for level, text in run.logs if level == 2 and text.startswith('ACPI Error')])
        exceptions = len([1 for level, text in run.logs if level == 2 and text.startswith('ACPI Exception')])
        refused = len(run.log(r'^ACPI memory: mapping .* failed'))
        print(f'ACPI Error lines {errors}, ACPI Exception lines {exceptions}, refused mappings {refused}')
        print(f'roots {len(run.roots)}')
        for root in run.roots:
            print('root', root)
        return 0 if result.returncode == 0 and run.done else 1


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation-check', action='store_true')
    parser.add_argument('--dsdt', help='a DSDT file of a firmware dump, for a local robustness check')
    args = parser.parse_args()

    if args.dsdt:
        raise SystemExit(run_dsdt(args.dsdt))

    with tempfile.TemporaryDirectory(prefix='vali-acpi-namespace-') as temporary:
        archive = osl.compile_acpica(temporary)
        run_scenarios(build_all(temporary, archive), temporary, check=True)
        if not args.mutation_check:
            return
        for path, old, new, reason in MUTATIONS:
            original = (ROOT / path).read_text()
            assert original.count(old) == 1, reason
            try:
                binaries = build_all(temporary, archive, {path: original.replace(old, new)})
            except subprocess.CalledProcessError:
                raise SystemExit('mutation does not build: ' + reason)
            assert not run_scenarios(binaries, temporary, check=False), 'mutation not caught: ' + reason
            print('Rejected mutation:', reason, flush=True)
        print(f'{len(MUTATIONS)} mutations rejected')


if __name__ == '__main__':
    main()
