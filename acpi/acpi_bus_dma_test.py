#!/usr/bin/env python3
"""Run acpi_bus_dma_test.c: the DMA route of an ACPI bus device (stage B3 of
docs/acpi-device-bus-design.md, D20 and D21), built once for AArch64 and once
for x86 on the host.

With --mutation-check, each mutation of services/deviced/bus/acpi/dma.c or
device.c must make one of the two builds fail.
"""
import argparse
import os
from pathlib import Path
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
import osl_user_test as osl  # noqa: E402

ROOT = osl.ROOT
DMA = 'services/deviced/bus/acpi/dma.c'
DEVICE = 'services/deviced/bus/acpi/device.c'
HEADER = 'services/deviced/bus/acpi/dma.h'
TEST = 'testing/acpi/acpi_bus_dma_test.c'
INCLUDES = ['librt/libfdt/include', 'librt/libds/include', 'librt/libgracht/include']
FLAGS = ['-D__OSCONFIG_ACPI_SUPPORT']
ARCHES = {'arm64': ['-U__amd64__', '-D__aarch64__'], 'x86': []}

# (source, text, replacement, reason). Each must be caught.
MUTATIONS = [
    (DMA, '    if (node->Role == AcpiNodeKernelManaged) {', '    if (0) {',
     'a kernel-managed device gets DMA'),
    (DMA, '    } else if (node->Coherency == AcpiCoherencyInvalid) {', '    } else if (0) {',
     'a bad _CCA is ignored'),
    (DMA, '    } else if (node->HasDmaObject) {', '    } else if (0) {', '_DMA is ignored'),
    (DMA, '    } else if (node->Coherency == AcpiCoherencyMissing && __CCA_REQUIRED) {', '    } else if (0) {',
     'a missing _CCA is allowed on AArch64'),
    (DMA, '    if (length >= sizeof(query.Path)) {', '    if (length > sizeof(query.Path)) {',
     'a path without room for its NUL is sent'),
    (DMA, '    if (route.Status == OS_ENOENT) {\n        dma->Route = AcpiBusDmaNotNamed;\n        return;\n    }',
     '', 'a device the tables do not name gets DMA'),
    (DMA, '    if (route.Status != OS_EOK) {', '    if (0) {', 'a refused route is used'),
    (DMA, '    dma->Route = route.Flags == ACPI_PCI_DMA_TRANSLATED ?\n                 AcpiBusDmaTranslated : AcpiBusDmaDirect;',
     '    dma->Route = AcpiBusDmaDirect;', 'a translated route is used as direct'),
    (DMA, '(route.Flags != ACPI_PCI_DMA_DIRECT && route.Flags != ACPI_PCI_DMA_TRANSLATED) ||',
     '0 ||', 'unknown flags are accepted'),
    (DMA, '        route.AddressLimit == 0 || ', '        0 || ', 'a zero limit is accepted'),
    (DMA, ' || route.TableCoherent > 1', '', 'a bad table coherency is accepted'),
    (DMA, '    if (coherent != tableCoherent) {', '    if (0) {', '_CCA and the tables may disagree'),
    (DMA, "coherent != 0 ? DmDmaCacheCoherent : DmDmaCacheNonCoherent",
     'DmDmaCacheCoherent', 'a non-coherent device is described as coherent'),
    (DMA, '    if (dma->Route != AcpiBusDmaDirect) {\n        return OS_ENOTSUPPORTED;\n    }', '',
     'a device without a route is described'),
    (DMA, 'dma->AddressLimit + 1;', 'dma->AddressLimit;', 'the range is one byte short'),
    (HEADER, '    AcpiBusDmaNotResolved = 0,\n    // Direct DMA up to AddressLimit, with CachePolicy.\n    AcpiBusDmaDirect,',
     '    AcpiBusDmaDirect = 0,\n    AcpiBusDmaNotResolved,', 'a zeroed context has DMA'),
    (DEVICE, '    if (stage != DevicePrepare && stage != DeviceStart && stage != DeviceStop) {', '    if (0) {',
     'an unknown stage is accepted'),
    (DEVICE, '    .PrepareDma = __AcpiPrepareDma,\n', '', 'PrepareDma is missing'),
    (DEVICE, '    return AcpiBusDmaDescribe(&device->Dma, *device->DeviceId, device->Node->Description.Path, description);',
     '    return AcpiBusDmaDescribe(&device->Dma, 1, device->Node->Description.Path, description);', 'the devices of the bus share one DMA host'),
    (DEVICE, '    status = AcpiBusDmaDescribe(&device->Dma, *device->DeviceId, device->Node->Description.Path, description);',
     '    status = AcpiBusDmaDescribe(&device->Dma, 1, device->Node->Description.Path, description);',
     'PrepareDma names another DMA host than DescribeDma'),
]


def build(directory, arch, replace=None):
    replace = replace or {}
    command = osl.COMMON + osl.STRICT + FLAGS + ARCHES[arch]
    # A changed header goes first on the include path, at the place
    # <bus/acpi/dma.h> is looked up.
    if HEADER in replace:
        header = Path(directory) / 'include' / 'bus/acpi/dma.h'
        header.parent.mkdir(parents=True, exist_ok=True)
        header.write_text(replace[HEADER])
        command[1:1] = ['-I' + str(Path(directory) / 'include')]
    command += ['-I' + str(ROOT / path) for path in INCLUDES]
    for path, macro in ((DMA, 'DMA_SOURCE'), (DEVICE, 'DEVICE_SOURCE')):
        if path in replace:
            mutant = Path(directory) / Path(path).name
            mutant.write_text(osl.absolute_includes(replace[path], path))
            command.append(f'-D{macro}="{mutant}"')
    binary = Path(directory) / f'acpi-bus-dma-{arch}'
    command += [str(ROOT / TEST), '-o', str(binary)]
    subprocess.run(command, check=True)
    return binary


def run(binary):
    return subprocess.run([str(binary)], capture_output=True, text=True, timeout=60,
                          env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0'})


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='vali-acpi-bus-dma-') as directory:
        for arch in ARCHES:
            result = run(build(directory, arch))
            if result.returncode != 0:
                raise SystemExit(f'{arch} failed:\n{result.stdout}{result.stderr}')
            print(f'{arch}: ' + ', '.join(line for line in result.stdout.splitlines() if line.startswith('ACPI DMA')))
        if not args.mutation_check:
            return
        for path, before, after, reason in MUTATIONS:
            source = (ROOT / path).read_text()
            if source.count(before) != 1:
                raise SystemExit(f'mutation anchor missing or repeated: {reason}')
            caught = False
            for arch in ARCHES:
                result = run(build(directory, arch, {path: source.replace(before, after)}))
                if result.returncode != 0:
                    caught = True
                    break
            if not caught:
                raise SystemExit(f'Mutation survived: {reason}')
            print(f'Rejected mutation: {reason}')
        print(f'{len(MUTATIONS)} mutations rejected')


if __name__ == '__main__':
    main()
