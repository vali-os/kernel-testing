"""Stage B3 of docs/acpi-device-bus-design.md in acpi_bus_test.py: driver
binding and the DMA properties of the ACPI device bus.

acpi_bus_test.py links BINDING_FAKE and dma.c into its test, and runs the
scenarios and mutations of this module with its own:

  dma       _CCA read and inherited from the device above (a hidden device
            and a container pass theirs on), a device below one with _CCA
            does not read its own, a bad _CCA and _DMA pass to the children,
            a kernel-managed device, the DMA lines and their summary, and the
            binding calls: every published device except the kernel-managed
            one is marked for binding, then the routes, then binding.
  dma-root  _CCA of \\_SB reaches the devices at the top.

The kernel's FirmwareDmaQuery fake in acpi_bus_test.c answers that the
tables do not name any device, so a device with a usable _CCA shows "not in
the tables" and the routes of dma.c itself are checked by
acpi_bus_dma_test.py.
"""
import re

import aml

BINDING_FAKE = 'testing/acpi/acpi_bus_binding_fake.c'
BUS_DMA = 'services/deviced/bus/acpi/dma.c'
DEVICES = 'services/deviced/firmware/acpi/devices.c'
BUS = 'services/deviced/bus/acpi/bus.c'


def _hid(text):
    return aml.name('_HID', aml.string(text))


def _cca(value):
    return aml.name('_CCA', aml.integer(value))


def dsdt_dma():
    dma_ranges = aml.name('_DMA', aml.resource_template(aml.qword_memory(0, 0xFFFFFFFF)))
    return aml.table('DSDT', aml.scope(
        '\\_SB',
        aml.device('NOCA', _hid('VALI0501')),
        aml.device('CCA0', _hid('VALI0502'), _cca(0)),
        aml.device('CCA1', _hid('VALI0503'), _cca(1), aml.device('KID1', _hid('VALI0504'))),
        aml.device('BADC', _hid('VALI0505'), _cca(2), aml.device('KIDB', _hid('VALI0506'))),
        aml.device('OWNC', _hid('VALI0507'), _cca(0), aml.device('OWNK', _hid('VALI0508'), _cca(5))),
        aml.device('DMAP', _hid('VALI0509'), _cca(0), dma_ranges,
                   aml.device('KIDD', _hid('VALI050A'), _cca(0))),
        aml.device('HIDN', _hid('VALI050B'), aml.method('_STA', 0, aml.return_(aml.integer(0x01))), _cca(0),
                   aml.device('KIDH', _hid('VALI050C'))),
        aml.device('CONT', _hid('PNP0A05'), _cca(1), aml.device('KIDC', _hid('VALI050D'))),
        aml.device('HPET', _hid('PNP0103'), _cca(0))))


def dsdt_dma_root():
    return aml.table('DSDT', aml.scope('\\_SB', _cca(1), aml.device('ROOT', _hid('VALI0510'))))


def _dma_lines(run):
    """The DMA line of each device: path -> route text."""
    result = {}
    for text in run.log(r'^acpi: dma \\', level=0):
        match = re.match(r'acpi: dma (\S+) (.+)$', text)
        assert match, text
        result[match[1]] = match[2]
    return result


def _check_binding(run, kernel_managed):
    """Every published device but the kernel-managed ones is marked for
    binding while the group collects, then the routes are registered, then
    binding is enabled, once."""
    lines = run.text.splitlines()
    published = run.published()
    allowed = sorted(int(line.split('=')[1]) for line in lines if line.startswith('allow id='))
    expected = sorted(entry['id'] for name, entry in published.items() if name not in kernel_managed)
    assert allowed == expected, (allowed, expected)
    assert lines.count('prepare-dma') == 1 and lines.count('enable-binding') == 1, lines
    finish = lines.index('finish')
    assert all(i < finish for i, line in enumerate(lines) if line.startswith('allow id=')), lines
    assert finish < lines.index('prepare-dma') < lines.index('enable-binding'), lines
    assert run.log(r'^acpi: binding enabled for %u devices, kernel-managed devices are never bound$'
                   % len(expected), level=1)


def check_dma(run):
    assert run.starts['bus'] == (0, 0) and run.starts['again bus'] == (0, 0), run.starts
    sb = '\\_SB_.'
    assert _dma_lines(run) == {
        sb + 'NOCA': 'none (no _CCA)',
        sb + 'CCA0': 'none (not in the tables)',
        sb + 'CCA1': 'none (not in the tables)',
        sb + 'CCA1.KID1': 'none (not in the tables)',
        sb + 'BADC': 'none (bad _CCA)',
        sb + 'BADC.KIDB': 'none (bad _CCA)',
        sb + 'OWNC': 'none (not in the tables)',
        sb + 'OWNC.OWNK': 'none (not in the tables)',
        sb + 'DMAP': 'none (_DMA)',
        sb + 'DMAP.KIDD': 'none (_DMA)',
        sb + 'HIDN.KIDH': 'none (not in the tables)',
        sb + 'CONT.KIDC': 'none (not in the tables)',
        sb + 'HPET': 'none (kernel managed)',
    }, _dma_lines(run)
    assert run.log(r'^acpi: dma: 13 devices, direct 0 \(non-coherent 0\), kernel 1, no _CCA 1, bad _CCA 2, '
                   r'_DMA 2, not in the tables 7, refused 0, translated 0, _CCA conflict 0, other 0$', level=1)
    # One warning for the bad _CCA that is read. The child of OWNC inherits
    # and never reads its own bad _CCA.
    assert len(run.log(r'^acpi: _CCA of ', level=2)) == 1, run.log(r'_CCA', level=2)
    assert run.log(r'^acpi: _CCA of \\_SB_\.BADC is not 0 or 1 \(type 1\), the device gets no DMA$', level=2)
    assert len(run.log(r'has _DMA', level=2)) == 2, run.log(r'_DMA', level=2)
    _check_binding(run, {sb + 'HPET'})


def check_dma_root(run):
    assert _dma_lines(run) == {'\\_SB_.ROOT': 'none (not in the tables)'}, _dma_lines(run)
    _check_binding(run, set())


SCENARIOS = [
    ('dma', dsdt_dma, [], check_dma),
    ('dma-root', dsdt_dma_root, [], check_dma_root),
]

# (source, text, replacement, reason), as MUTATIONS of acpi_bus_test.py.
MUTATIONS = [
    (DEVICES, '    if (inherited != AcpiCoherencyMissing) {', '    if (0) {',
     'a device reads its own _CCA below one that has _CCA'),
    (DEVICES, '        inherited = walk->List->Nodes[node->Parent].Coherency;', '',
     '_CCA is not inherited from the device above'),
    (DEVICES, '    node->HasDmaObject = hasDmaObject || __HasDmaObject(handle);',
     '    node->HasDmaObject = (hasDmaObject && 0) || __HasDmaObject(handle);', '_DMA is not inherited'),
    (DEVICES, '        if (node->Role != AcpiNodeAbsent) {\n            __ReadDmaProperties(handle, walk, node);\n'
              '        }', '', 'a hidden device passes no _CCA on'),
    (DEVICES, '    if (object->Type != ACPI_TYPE_INTEGER || object->Integer.Value > 1) {',
     '    if (object->Type != ACPI_TYPE_INTEGER) {', 'a _CCA above 1 is accepted'),
    (DEVICES, '    walk->RootCoherency = __ReadCoherency(systemBus, "\\\\_SB_");', '',
     '_CCA of \\_SB is not read'),
    (BUS, '    if (g_acpiBus.Nodes.Nodes[index].Role != AcpiNodePublished || g_acpiBus.DeviceIds[index] == UUID_INVALID) {',
     '    if (g_acpiBus.DeviceIds[index] == UUID_INVALID) {', 'a kernel-managed device is marked for binding'),
    (BUS, '    status = DmPublicationPrepareDma(&g_acpiBus.Publication);',
     '    status = OS_EOK;', 'binding is enabled before the routes are registered'),
    (BUS, '    __ResolveDma();\n', '', 'the routes are not worked out'),
]
