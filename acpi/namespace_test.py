#!/usr/bin/env python3
"""Check deviced's ACPI namespace code on a POSIX host with the real ACPICA.

namespace_test.c is linked with the ACPICA core from librt/libacpi, the
userspace OS layer (osvaliu*.c) and the namespace files of
services/deviced/firmware/acpi, built as for a build where deviced runs the
AML interpreter on AArch64 (cmake/AcpiInterpreter.cmake). The kernel is faked
(namespace_test.c). This runner writes a synthetic DSDT with aml.py for each
scenario, runs the test with it and checks what deviced logged and answered:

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
  bad-root  two roots with overlapping buses: the whole list is rejected.
  busy-ecam the ECAM page is held by a PCI host, AML access fails cleanly.
  no-tables the table step could not start: no namespace, no roots.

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
DEVICED = [FIRMWARE + name for name in ('tables.c', 'namespace.c', 'osl.c', 'events.c', 'pci-config.c',
                                        'pci-dma.c', 'pci-roots.c', 'pci-routing.c')]
LAYER_SOURCES = [osl.XF, osl.MEM, osl.TBL]
TEST = 'testing/acpi/namespace_test.c'
# The deviced files are built for AArch64, so the AArch64 rules apply: _CCA
# is required and PCI links are read from _CRS.
DEVICED_FLAGS = ['-D__OSCONFIG_ACPI_INTERPRETER_DEVICED', '-D__OSCONFIG_ACPI_SUPPORT']
ARM64_FLAGS = ['-U__amd64__', '-D__aarch64__']

# Conform flags (os/types/interrupt.h): present, level, shared, fixed line.
LEVEL_SHARED_FIXED = 0x1b
OK, ENOENT, EINVALPARAMS, ENOTSUPPORTED = 0, 3, 4, 8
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
        pci_root('PCI2', 2, 0, 0xff, windows=[aml.dword_memory(0x20000000, 0x2fffffff)])))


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


def dsdt_busy_ecam():
    root_port = aml.device('RP1',
                           aml.name('_ADR', aml.integer(0x00010000)),
                           aml.name('VIDV', aml.integer(0xffff)),
                           aml.operation_region('PCFG', aml.PCI_CONFIG, 0, 0x100),
                           aml.field('PCFG', 3, ('VDID', 32)),
                           aml.method('_INI', 0, aml.store(aml.reference('VDID'), aml.reference('VIDV'))))
    return aml.table('DSDT', aml.scope('\\_SB', pci_root('PCI0', 0, 0, 0xff, root_port)))


class Run:
    """What one run printed."""

    def __init__(self, text):
        self.text = text
        self.logs = []
        self.roots = []
        self.windows = []
        self.irqs = {}
        self.reads = {}
        self.starts = {}
        self.ecam = None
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
            elif parts[0] == 'irq':
                self.irqs[parts[1]] = (int(parts[2]), int(parts[3]), int(parts[4], 0))
            elif parts[0] == 'read':
                self.reads[parts[1]] = (int(parts[2]), int(parts[3], 0))
            elif parts[0] == 'ecam':
                self.ecam = tuple(int(value) for value in parts[1:])
        self.done = 'done' in text.splitlines()

    def log(self, pattern, level=None):
        return [text for lvl, text in self.logs if re.search(pattern, text) and (level is None or lvl == level)]

    def summary(self):
        lines = self.log(r'^acpi: AML runs in deviced: ')
        assert len(lines) == 1, lines
        match = re.match(r'acpi: AML runs in deviced: (\d+) AML tables, (\d+) devices, '
                         r'failed _INI (\d+) _STA (\d+) other (\d+)$', lines[0])
        assert match, lines[0]
        return tuple(int(value) for value in match.groups())


def check_pci(run):
    assert run.log(r'^acpi: 3 tables from RSDP 0x7f000000, 0 unreadable, read by deviced, AML runs in deviced$')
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
    assert (2, 0, 2, 0, 0x20000000, 0x20000000, 0x10000000) in run.windows, run.windows
    assert len(run.windows) == 3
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
    assert run.roots == [], run.roots
    assert run.log(r'^ACPI PCI: the PCI root list is rejected', level=3)
    assert run.log(r'^ACPI PCI: root metadata rejected', level=3)


def check_busy_ecam(run):
    assert run.starts['start namespace'] == (0, OK), run.starts
    assert run.reads['\\_SB.PCI0.RP1.VIDV'] == (0, 0xffff), run.reads
    assert run.log(r'^ACPI PCI: registering configuration space at 0x4010008000 failed: 10$', level=2), run.logs
    assert run.summary()[2] == 1, run.summary()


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
SCENARIOS = [
    ('pci', dsdt_pci, ['dma=direct'] + PCI_QUERIES, check_pci),
    ('translated', dsdt_pci, ['dma=translated'], check_translated),
    ('no-tables-route', dsdt_pci, ['dma=none'], check_no_tables_route),
    ('dma', dsdt_dma, ['dma=direct'], check_dma),
    ('incoherent', dsdt_bad_root, ['dma=incoherent'], None),
    ('failures', dsdt_failures, ['dma=direct', 'read=\\_SB.FRAM.VALU'], check_failures),
    ('bad-root', dsdt_bad_root, ['dma=direct'], check_bad_root),
    ('busy-ecam', dsdt_busy_ecam, ['dma=direct', 'ecam-busy', 'read=\\_SB.PCI0.RP1.VIDV'], check_busy_ecam),
    ('no-tables', dsdt_bad_root, ['dma=direct', 'query-fails'], check_no_tables),
]


def dsdt_incoherent():
    return aml.table('DSDT', aml.scope('\\_SB', pci_root('PCI0', 0, 0, 0xff)))


SCENARIOS[4] = ('incoherent', dsdt_incoherent, ['dma=incoherent'], check_incoherent)


def build(temporary, archive, replace=None):
    """Builds the test. replace maps a source path to its changed text."""
    replace = replace or {}
    objects = []
    flags = osl.COMMON + osl.STRICT + DEVICED_FLAGS
    for path in DEVICED + LAYER_SOURCES + [TEST]:
        text = osl.absolute_includes(replace.get(path, (ROOT / path).read_text()), path)
        source = Path(temporary) / ('ns-' + Path(path).name)
        source.write_text(text)
        output = source.with_suffix('.o')
        extra = ARM64_FLAGS if path in DEVICED else []
        subprocess.run(flags + extra + ['-c', str(source), '-o', str(output)], check=True)
        objects.append(str(output))
    uuid = Path(temporary) / 'ns-utuuid.o'
    subprocess.run(osl.COMMON + ['-w', '-DACPI_LIBRARY', '-UACPI_USE_LOCAL_CACHE', '-c', str(ROOT / UUID_SOURCE),
                                 '-o', str(uuid)], check=True)
    objects.append(str(uuid))
    binary = Path(temporary) / 'namespace-test'
    subprocess.run(flags + objects + [str(archive), '-o', str(binary)], check=True)
    return binary


def run_binary(binary, dsdt, options, temporary, timeout=60):
    path = Path(temporary) / 'dsdt.aml'
    path.write_bytes(dsdt)
    result = subprocess.run([str(binary), str(path)] + options, capture_output=True, text=True, timeout=timeout,
                            env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0'})
    return result


def run_scenarios(binary, temporary, check=True):
    for name, dsdt, options, checker in SCENARIOS:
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
    (FIRMWARE + 'namespace.c', '    if (g_namespaceState != __NamespaceLoaded) {\n        return OS_ENOENT;',
     '    if (g_namespaceState == __NamespaceAbsent) {\n        return OS_ENOENT;',
     'queries run without a namespace'),
    (FIRMWARE + 'namespace.c', '        request->State = __AmlRequestDone;\n', '',
     'a request is never finished'),
    (FIRMWARE + 'pci-roots.c', "    if ((value & 3) != 3) {\n        return AE_OK;", "    if (0) {\n        return AE_OK;",
     'a root that _STA hides is listed'),
    (FIRMWARE + 'pci-roots.c', '            goto invalid;\n        }\n    }\n\n    root->Value.Id',
     '            break;\n        }\n    }\n\n    root->Value.Id', 'overlapping roots are accepted'),
    (FIRMWARE + 'pci-roots.c', '        root->Value.BusEnd = (uint8_t)maximum;', '        root->Value.BusEnd = 0xff;',
     'the bus range end is lost'),
    (FIRMWARE + 'pci-roots.c', '            value.Attributes = PCI_WINDOW_PREFETCHABLE;', '',
     'prefetchable windows are not marked'),
    (FIRMWARE + 'pci-roots.c', '    __LogRoot(root);\n', '', 'roots are not logged'),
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
    (FIRMWARE + 'pci-config.c', '    physical = entry->Address + ((uint64_t)id->Bus << 20) +\n        ((uint64_t)id->Device << 15)',
     '    physical = entry->Address + ((uint64_t)id->Bus << 20) +\n        ((uint64_t)id->Device << 12)',
     'the device number is placed wrong'),
    (FIRMWARE + 'pci-config.c', '        *value = DeviceIoRead(&io, reg, bytes);', '        *value = 0;',
     'configuration reads return nothing'),
    (FIRMWARE + 'pci-config.c', 'destroy:\n    status = DeviceIoDestroy(&io);', 'destroy:\n    status = OS_EOK;',
     'a configuration page stays registered'),
    (FIRMWARE + 'pci-config.c', '    g_pciMcfg = table;\n    g_pciMcfgState = __McfgValid;',
     '    g_pciMcfg = table;\n    g_pciMcfgState = __McfgAbsent;', 'the MCFG is never used'),
    (FIRMWARE + 'tables.c', 'AML runs in " __AML_SIDE', 'AML runs in the kernel"', 'the table line names the wrong side'),
]


def run_dsdt(path):
    """Loads a DSDT of a firmware dump and prints the counts."""
    with tempfile.TemporaryDirectory(prefix='vali-acpi-namespace-') as temporary:
        archive = osl.compile_acpica(temporary)
        binary = build(temporary, archive)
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
        run_scenarios(build(temporary, archive), temporary, check=True)
        if not args.mutation_check:
            return
        for path, old, new, reason in MUTATIONS:
            original = (ROOT / path).read_text()
            assert original.count(old) == 1, reason
            try:
                binary = build(temporary, archive, {path: original.replace(old, new)})
            except subprocess.CalledProcessError:
                raise SystemExit('mutation does not build: ' + reason)
            assert not run_scenarios(binary, temporary, check=False), 'mutation not caught: ' + reason
            print('Rejected mutation:', reason, flush=True)
        print(f'{len(MUTATIONS)} mutations rejected')


if __name__ == '__main__':
    main()
