#!/usr/bin/env python3
"""Exercise ACPI PCI roots, ECAM, routing and deviced swizzling with ASan/UBSan."""
import argparse
import os
import re
import signal
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
# The kernel's PCI code is tested as it is built when the kernel runs the AML
# interpreter (cmake/AcpiInterpreter.cmake).
flags = [os.environ.get('CC', 'clang'), '-std=c11', '-DVALI', '-fms-extensions',
         '-fasm-blocks', '-DKERNELAPI=', '-DKERNELABI=', '-DSERVICEAPI=static inline',
         '-DSERVICEABI=', '-DLIBC_KERNEL', '-D__LIBDS_KERNEL__', '-D__OSCONFIG_ACPI_INTERPRETER_KERNEL',
         '-DPRIuIN="zu"', '-DPRIiIN="zi"', '-DPRIxIN="zx"',
         '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-Wno-unused-variable',
         '-Wno-unused-parameter', '-Wno-sign-compare', '-Wno-unused-but-set-variable',
         '-Wno-unused-but-set-global', '-fsanitize=address,undefined',
         '-fno-sanitize-recover=all', '-ffunction-sections', '-fdata-sections',
         '-Wl,--gc-sections', '-g']
for directory in ['testing/include', 'kernel/include', 'librt/libos/include',
                  'librt/libacpi/source/include', 'librt/libfdt/include', 'services/deviced',
                  'services/deviced/include', 'librt/libgracht/include']:
    flags += ['-I' + str(ROOT / directory)]
for directory in ['librt/libds/include', 'librt/libddk/include', 'boot/include']:
    flags += ['-isystem', str(ROOT / directory)]
# deviced's copies of the AML code (services/deviced/firmware/acpi), built as
# in a generic AArch64 build where deviced runs the AML interpreter
# (cmake/AcpiInterpreter.cmake). The kernel cases above keep running against
# the kernel code, which AMD64 and i386 build until stage A5.
DEVICED = ['-DTEST_DEVICED', '-U__OSCONFIG_ACPI_INTERPRETER_KERNEL', '-D__OSCONFIG_ACPI_INTERPRETER_DEVICED',
           '-U__amd64__', '-D__aarch64__', '-I' + str(ROOT / 'librt/libacpi/source/include/platform')]
cases = [
    ('pci-roots-deviced', ['testing/acpi/pci_roots_test.c']),
    ('pci-prt-deviced', ['testing/acpi/pci_prt_test.c']),
    ('pci-config-deviced', ['testing/acpi/pci_config_test.c']),
    ('pci-dma', ['testing/acpi/pci_dma_test.c']),
    ('pci-dma-smmu', ['testing/acpi/pci_dma_test.c']),
    ('pci-dma-x86', ['testing/acpi/pci_dma_x86_test.c']),
    ('pci-dma-host', ['testing/acpi/pci_dma_host_test.c']),
    ('pci-dma-host-legacy', ['testing/acpi/pci_dma_host_test.c']),
    ('pci-dma-host-arm64', ['testing/acpi/pci_dma_host_test.c']),
    ('pci-links', ['testing/acpi/pci_links_test.c', 'librt/libds/list.c']),
    ('pci-swizzle', ['testing/acpi/pci_swizzle_test.c']),
    ('pci-config', ['testing/acpi/pci_config_test.c']),
    ('pci-config-arm64', ['testing/acpi/pci_config_test.c']),
    ('pci-roots', ['testing/acpi/pci_roots_test.c']),
    ('pci-windows', ['testing/acpi/pci_windows_test.c']),
    ('pci-prt', ['testing/acpi/pci_prt_test.c']),
    ('pci-prt-arm64', ['testing/acpi/pci_prt_test.c']),
]


def compile_dma_abi(output):
    """Keep the existing query and result layout on every supported ABI."""
    source = output / "pci-dma-abi.c"
    source.write_text("""
#include <ddk/pci/acpi.h>
#include <stddef.h>
_Static_assert(sizeof(AcpiPciDma_t) == 16, "DMA result size");
_Static_assert(offsetof(AcpiPciDma_t, CachePolicy) == 8, "cache policy offset");
_Static_assert(offsetof(AcpiPciDma_t, Flags) == 12, "flags offset");
_Static_assert(sizeof(union AcpiPciResult) == 32, "existing result size");
_Static_assert(sizeof(struct AcpiPciQuery) == 528, "existing query size");
_Static_assert(offsetof(struct AcpiPciQuery, Bridges) == 18, "bridge array offset");
_Static_assert(sizeof(struct AcpiPciRoot) == 32, "root fits existing result");
_Static_assert(offsetof(struct AcpiPciRoot, Id) == 0, "root ID prefix");
_Static_assert(offsetof(struct AcpiPciRoot, WindowCount) == 4, "window count prefix");
_Static_assert(offsetof(struct AcpiPciRoot, Segment) == 8, "segment prefix");
_Static_assert(offsetof(struct AcpiPciRoot, BusStart) == 10, "bus start prefix");
_Static_assert(offsetof(struct AcpiPciRoot, BusEnd) == 11, "bus end prefix");
_Static_assert(offsetof(struct AcpiPciRoot, DmaStatus) == 12, "DMA status offset");
_Static_assert(offsetof(struct AcpiPciRoot, Dma) == 16, "DMA policy offset");
_Static_assert(AcpiPciQueryInterrupt == 2, "existing query kinds");
""")
    compiler = os.environ.get("VALI_CLANG", "/usr/local/valicc/bin/clang")
    for arch in ("i386", "amd64", "aarch64"):
        command = [compiler, "--target=" + arch + "-uml-vali", "-std=gnu11",
                   "-fms-extensions", "-ffreestanding", "-nostdlibinc", "-Wall", "-Werror",
                   "-D__OSCONFIG_ACPI_INTERPRETER_KERNEL"]
        for directory in ("kernel/include", "boot/include", "librt/libc/include", "librt/libos/include",
                          "librt/libddk/include", "librt/libds/include", "librt/libacpi/source/include",
                          "librt/libfdt/include", "librt/libgracht/include", "services/deviced", "services/deviced/include"):
            command += ["-I" + str(ROOT / directory)]
        sources = [str(source), str(ROOT / "kernel/acpi/pci-dma.c"), str(ROOT / "kernel/acpi/pci-roots.c"),
                   str(ROOT / "kernel/acpi/irq.c"), str(ROOT / "kernel/acpi/pci-config.c"),
                   str(ROOT / "services/deviced/bus/pci/dma.c"),
                   str(ROOT / "services/deviced/bus/pci/host-windows.c"),
                   str(ROOT / "services/deviced/bus/pci/discovery.c"),
                   str(ROOT / "services/deviced/bus/pci/discovery-acpi.c"),
                   str(ROOT / "services/deviced/bus/pci/acpi-query.c"),
                   str(ROOT / "services/deviced/bus/pci/discovery-ecam.c"),
                   str(ROOT / "services/deviced/bus/pci/discovery-legacy.c"),
                   str(ROOT / "services/deviced/bus/pci/hosts/ecam.c"),
                   str(ROOT / "services/deviced/bus/pci/hosts/legacy.c")]
        if arch == "aarch64":
            sources += [str(ROOT / "kernel/arch/aarch64/acpi/pci-dma.c"),
                        str(ROOT / "kernel/arch/aarch64/acpi/pci-irq.c")]
        else:
            sources += [str(ROOT / "kernel/arch/x86/components/acpi-pci.c")]
        for index, path in enumerate(sources):
            # Match the kernel's ACPICA environment. Its userspace typedefs
            # have a different data model on the Vali targets.
            extra = ["-DLIBC_KERNEL", "-D__LIBDS_KERNEL__"] if path.startswith(str(ROOT / "kernel") + "/") else []
            if path.endswith(("hosts/legacy.c", "discovery-legacy.c")) and arch != "aarch64":
                extra += ["-D__OSCONFIG_HAS_LEGACY_PCI"]
            subprocess.run(command + extra + ["-c", path, "-o", str(output / f"{arch}-{index}.obj")], check=True)
        print(f"ACPI PCI DMA: {arch} ABI and production compilation passed", flush=True)


def run_mutations(output):
    mutations = (
        ("host unknown flags", "services/deviced/bus/pci/dma.c", "PCI_DMA_HOST_SOURCE", "pci_dma_host_test.c",
         "policy->Flags & ~(ACPI_PCI_DMA_DIRECT | ACPI_PCI_DMA_TRANSLATED)", "false"),
        ("host both DMA flags", "services/deviced/bus/pci/dma.c", "PCI_DMA_HOST_SOURCE", "pci_dma_host_test.c",
         "policy->Flags == (ACPI_PCI_DMA_DIRECT | ACPI_PCI_DMA_TRANSLATED)", "false"),
        ("host translated as direct", "services/deviced/bus/pci/dma.c", "PCI_DMA_HOST_SOURCE", "pci_dma_host_test.c",
         "if (policy->Flags & ACPI_PCI_DMA_TRANSLATED) {", "if (false) {"),
        ("host translated kind", "services/deviced/bus/pci/dma.c", "PCI_DMA_HOST_SOURCE", "pci_dma_host_test.c",
         "result.RouteKind = DmDmaRouteKindTranslated;", "result.RouteKind = DmDmaRouteKindDirect;"),
        ("host translated limit", "services/deviced/bus/pci/dma.c", "PCI_DMA_HOST_SOURCE", "pci_dma_host_test.c",
         "result.AddressLimit = policy->AddressLimit;", "result.AddressLimit = UINT64_MAX;"),
        ("host no DMA policy", "services/deviced/bus/pci/dma.c", "PCI_DMA_HOST_SOURCE", "pci_dma_host_test.c",
         "!(policy->Flags & (ACPI_PCI_DMA_DIRECT | ACPI_PCI_DMA_TRANSLATED))", "false"),
        ("host DMA status", "services/deviced/bus/pci/dma.c", "PCI_DMA_HOST_SOURCE", "pci_dma_host_test.c",
         "host->AcpiDmaStatus != OS_EOK", "false"),
        ("host valid status", "services/deviced/bus/pci/dma.c", "PCI_DMA_HOST_SOURCE", "pci_dma_host_test.c",
         "!OSERR_VALID(host->AcpiDmaStatus)", "false"),
        ("host cache policy", "services/deviced/bus/pci/dma.c", "PCI_DMA_HOST_SOURCE", "pci_dma_host_test.c",
         "policy->CachePolicy != SHMDeviceCacheCoherent", "false"),
        ("host inclusive limit", "services/deviced/bus/pci/dma.c", "PCI_DMA_HOST_SOURCE", "pci_dma_host_test.c",
         "policy->AddressLimit + 1", "policy->AddressLimit"),
        ("host full-width limit", "services/deviced/bus/pci/dma.c", "PCI_DMA_HOST_SOURCE", "pci_dma_host_test.c",
         "policy->AddressLimit == UINT64_MAX", "false"),
        ("root policy copy", "services/deviced/bus/pci/host-windows.c", "PCI_ROOT_LOAD_SOURCE", "pci_dma_host_test.c",
         "host->AcpiDma = root->Dma;", "host->AcpiDma.Flags = 0;"),
        ("root status copy", "services/deviced/bus/pci/host-windows.c", "PCI_ROOT_LOAD_SOURCE", "pci_dma_host_test.c",
         "host->AcpiDmaStatus = root->DmaStatus;", "host->AcpiDmaStatus = OS_EOK;"),
        ("coherency requirement", "kernel/arch/aarch64/acpi/pci-dma.c", "ARM64_PCI_DMA_SOURCE", "pci_dma_test.c",
         "!properties.Coherent ||", "false ||"),
        ("inherited coherency", "kernel/acpi/pci-dma.c", "ACPI_PCI_DMA_SOURCE", "pci_dma_test.c",
         "!checkCoherency || scan->Properties.CoherencyPresent ||", "!checkCoherency ||"),
        ("DMA restriction", "kernel/arch/aarch64/acpi/pci-dma.c", "ARM64_PCI_DMA_SOURCE", "pci_dma_test.c",
         "|| properties.HasDma", "|| false"),
        ("namespace work bound", "kernel/acpi/pci-dma.c", "ACPI_PCI_DMA_SOURCE", "pci_dma_test.c",
         "scan->Visited == ACPI_PCI_DMA_MAX_OBJECTS", "false"),
        ("subtree depth bound", "kernel/acpi/pci-dma.c", "ACPI_PCI_DMA_SOURCE", "pci_dma_test.c",
         "level > ACPI_PCI_DMA_MAX_DEPTH", "false"),
        ("VIOT gate", "kernel/arch/aarch64/acpi/pci-dma.c", "ARM64_PCI_DMA_SOURCE", "pci_dma_test.c",
         'WARNING("ACPI PCI DMA: segment %u requires VIOT support", segment);',
         'WARNING("ACPI PCI DMA: segment %u requires VIOT support", segment); dmaOut->Flags = ACPI_PCI_DMA_DIRECT; return OS_EOK;'),
        ("translated only after a refused direct route", "kernel/arch/aarch64/acpi/pci-dma.c", "ARM64_PCI_DMA_SOURCE",
         "pci_dma_test.c", "if (status == OS_ENOTSUPPORTED) {", "if (true) {"),
        ("translated answer ignored", "kernel/arch/aarch64/acpi/pci-dma.c", "ARM64_PCI_DMA_SOURCE", "pci_dma_test.c",
         "if (translatedStatus == OS_EOK) {", "if (false) {"),
        ("translated answer marked direct", "kernel/arch/aarch64/acpi/pci-dma.c", "ARM64_PCI_DMA_SOURCE",
         "pci_dma_test.c", "dmaOut->Flags = ACPI_PCI_DMA_TRANSLATED;", "dmaOut->Flags = ACPI_PCI_DMA_DIRECT;"),
        ("translated answer for a refused unit", "kernel/arch/aarch64/acpi/pci-dma.c", "ARM64_PCI_DMA_SOURCE",
         "pci_dma_test.c", "if (translatedStatus == OS_EOK) {", "if (true) {"),
        ("stored DMA failure", "kernel/acpi/pci-roots.c", "ACPI_PCI_ROOTS_SOURCE", "pci_roots_test.c",
         "root->Value.DmaStatus = ArchAcpiGetPciDma(handle, &root->Value, &root->Value.Dma);",
         "ArchAcpiGetPciDma(handle, &root->Value, &root->Value.Dma); root->Value.DmaStatus = OS_EOK;"),
    )
    # Configuration space is mapped the same way on every architecture.
    config_mutations = (
        ("config Device flag", "MAPPING_COMMIT | MAPPING_NOCACHE | MAPPING_DEVICE | MAPPING_PERSISTENT",
         "MAPPING_COMMIT | MAPPING_NOCACHE | MAPPING_PERSISTENT"),
        ("config NOCACHE flag", "MAPPING_COMMIT | MAPPING_NOCACHE | MAPPING_DEVICE | MAPPING_PERSISTENT",
         "MAPPING_COMMIT | MAPPING_DEVICE | MAPPING_PERSISTENT"),
        ("config unmap dropped", "    status = MemorySpaceUnmap(GetDomainMemorySpace(), mapping, 4096);",
         "    status = OS_EOK;"),
        ("config unmap failure ignored", "        return AE_ERROR;\n    }\n    return AE_OK;", "    }\n    return AE_OK;"),
        ("config map failure not logged",
         '        ERROR("ACPI PCI: mapping configuration space at 0x%llx failed: %u",\n'
         '              (unsigned long long)physical, status);\n', ""),
        ("config barrier removed", "    mb();\n", ""),
    )
    mutations += tuple((name, "kernel/acpi/pci-config.c", "PCI_CONFIG_SOURCE", "pci_config_test.c", before, after)
                       for name, before, after in config_mutations)
    mutations += (("legacy ACPI policy", "services/deviced/bus/pci/hosts/legacy.c", "PCI_LEGACY_DMA_SOURCE", "pci_dma_host_test.c",
                   "host->AcpiRootId != 0", "false"),)
    mutations += (("_SRS buffer release", "kernel/acpi/irq.c", "ACPI_PCI_IRQ_SOURCE", "pci_links_test.c",
                   "kfree(acpiBuffer.Pointer);", ""),
                  ("_SRS end tag placement", "kernel/acpi/irq.c", "ACPI_PCI_IRQ_SOURCE", "pci_links_test.c",
                   "endResource         = ACPI_NEXT_RESOURCE(irqResource);", "endResource         = irqResource;"))
    link_mutations = (
        ("link resource index", "route->SourceIndex != 0", "false"),
        ("link resource type", "resource->Type != ACPI_RESOURCE_TYPE_EXTENDED_IRQ", "false"),
        ("link single descriptor", "link->Found ||", "false ||"),
        ("link resource length", "resource->Length < ACPI_RS_SIZE(ACPI_RESOURCE_EXTENDED_IRQ)", "false"),
        ("link interrupt count", "irq->InterruptCount != 1 ||", "false ||"),
        ("link consumer", "irq->ProducerConsumer != ACPI_CONSUMER ||", "false ||"),
        ("link trigger", "irq->Triggering != ACPI_LEVEL_SENSITIVE ||", "false ||"),
        ("link polarity", "irq->Polarity != ACPI_ACTIVE_HIGH ||", "false ||"),
        ("link sharing flag", "irq->Shareable > ACPI_SHARED ||", "false ||"),
        ("link resource source", "irq->ResourceSource.StringLength != 0", "false"),
        ("link SPI check", "!Arm64GicIsSpiId(irq->Interrupts[0])", "false"),
        ("link missing descriptor", "!link.Found ||", "false ||"),
        ("link missing end tag", "!link.Ended", "false"),
        ("link fixed GSI", "link->Interrupt.Conform = INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_FIXED |",
         "link->Interrupt.Conform = INTERRUPT_ACPICONFORM_PRESENT |"),
        ("link preserve sharing", "if (irq->Shareable == ACPI_SHARED)", "if (false)"),
    )
    window_mutations = (
        ("windows scan status", "if (g_pciRootStatus != OS_EOK) {\n        return g_pciRootStatus;\n    }\n\n    for (root",
         "if (false) {\n        return g_pciRootStatus;\n    }\n\n    for (root"),
        ("windows segment", "if (root->Value.Segment == segment &&", "if (true &&"),
        ("windows bus range", "root->Value.BusStart <= bus && bus <= root->Value.BusEnd", "true"),
        ("windows partial list", "if (count > capacity) {", "if (false) {"),
        ("windows port I/O copy",
         "    count = 0;\n    for (window = root->Windows; window != NULL; window = window->Next) {\n"
         "        if (window->Value.Space != PciAddressIo) {",
         "    count = 0;\n    for (window = root->Windows; window != NULL; window = window->Next) {\n"
         "        if (true) {"),
    )
    mutations += tuple((name, "kernel/acpi/pci-roots.c", "ACPI_PCI_ROOTS_SOURCE", "pci_roots_test.c", before, after)
                       for name, before, after in window_mutations)
    mutations += tuple((name, "kernel/arch/aarch64/acpi/pci-irq.c", "ARM64_PCI_IRQ_SOURCE", "pci_prt_test.c", before, after)
                       for name, before, after in link_mutations)
    deviced_roots = "services/deviced/firmware/acpi/pci-roots.c"
    deviced_routing = "services/deviced/firmware/acpi/pci-routing.c"
    deviced_config = "services/deviced/firmware/acpi/pci-config.c"
    mutations += (("deviced stored DMA failure", deviced_roots, "ACPI_PCI_ROOTS_SOURCE", "pci_roots_test.c",
                   "root->Value.DmaStatus = AcpiPciGetRootDma(handle, &root->Value, &root->Value.Dma);",
                   "AcpiPciGetRootDma(handle, &root->Value, &root->Value.Dma); root->Value.DmaStatus = OS_EOK;"),
                  ("deviced root _BBN", deviced_roots, "ACPI_PCI_ROOTS_SOURCE", "pci_roots_test.c",
                   "status != AE_NOT_FOUND && (ACPI_FAILURE(status) || value != root->Value.BusStart)", "false"),
                  ("deviced direct GSI polarity", deviced_routing, "ACPI_PCI_IRQ_SOURCE", "pci_prt_test.c",
                   "        result->Conform = __DIRECT_GSI_CONFORM;",
                   "        result->Conform = __DIRECT_GSI_CONFORM | INTERRUPT_ACPICONFORM_POLARITY;"),
                  ("deviced exact function wins", deviced_routing, "ACPI_PCI_IRQ_SOURCE", "pci_prt_test.c",
                   "        if (match && matchedExact == exact) {", "        if (0) {"))
    deviced_links = (
        ("link resource index", "route->SourceIndex != 0", "false"),
        ("link resource type", "resource->Type != ACPI_RESOURCE_TYPE_EXTENDED_IRQ", "false"),
        ("link single descriptor", "link->Scan != __PciLinkEmpty ||", "false ||"),
        ("link resource length", "resource->Length < ACPI_RS_SIZE(ACPI_RESOURCE_EXTENDED_IRQ)", "false"),
        ("link interrupt count", "irq->InterruptCount != 1 ||", "false ||"),
        ("link consumer", "irq->ProducerConsumer != ACPI_CONSUMER ||", "false ||"),
        ("link trigger", "irq->Triggering != ACPI_LEVEL_SENSITIVE ||", "false ||"),
        ("link polarity", "irq->Polarity != ACPI_ACTIVE_HIGH ||", "false ||"),
        ("link sharing flag", "irq->Shareable > ACPI_SHARED ||", "false ||"),
        ("link resource source", "irq->ResourceSource.StringLength != 0", "false"),
        ("link SPI check", "!__IsSharedGicInterrupt(irq->Interrupts[0])", "false"),
        ("link missing descriptor or end tag", "    if (link.Scan != __PciLinkEnded) {", "    if (link.Scan == __PciLinkEmpty) {"),
        ("link fixed GSI", "link->Interrupt.Conform = INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_FIXED |",
         "link->Interrupt.Conform = INTERRUPT_ACPICONFORM_PRESENT |"),
        ("link preserve sharing", "if (irq->Shareable == ACPI_SHARED)", "if (false)"),
    )
    mutations += tuple(("deviced " + name, deviced_routing, "ACPI_PCI_IRQ_SOURCE", "pci_prt_test.c", before, after)
                       for name, before, after in deviced_links)
    deviced_configs = (
        ("config release dropped", "    status = DeviceIoRelease(&io);", "    status = OS_EOK;"),
        ("config registration kept", "destroy:\n    status = DeviceIoDestroy(&io);", "destroy:\n    status = OS_EOK;"),
        ("config refused page not logged",
         '        WARNING("ACPI PCI: registering configuration space at 0x%llx failed: %u",\n', '        TRACE("",\n'),
        ("config failed release ignored", '              (unsigned long long)physical, status);\n        result = AE_ERROR;\n    }\n\ndestroy:',
         '              (unsigned long long)physical, status);\n    }\n\ndestroy:'),
        ("config register offset", "        *value = DeviceIoRead(&io, reg, bytes);", "        *value = DeviceIoRead(&io, 0, bytes);"),
        ("config invalid MCFG used", "    if (g_pciMcfgState == __McfgInvalid) {", "    if (0) {"),
        ("config width check", "    if (width != 8 && width != 16 && width != 32) {", "    if (width != 8 && width != 16 && width != 32 && width != 64) {"),
    )
    mutations += tuple(("deviced " + name, deviced_config, "PCI_CONFIG_SOURCE", "pci_config_test.c", before, after)
                       for name, before, after in deviced_configs)
    for name, path, macro, fixture, before, after in mutations:
        original = (ROOT / path).read_text()
        assert original.count(before) == 1, name
        changed = original.replace(before, after)
        changed = re.sub(r'#include "([^"]+)"',
                         lambda match: '#include "' + str((ROOT / path).parent / match[1]) + '"', changed)
        mutant = output / "mutant.c"
        mutant.write_text(changed)
        binary = output / "mutant"
        extra = ['-U__amd64__', '-D__aarch64__'] if macro == "ARM64_PCI_IRQ_SOURCE" else []
        if path.startswith("services/deviced/firmware/acpi/"):
            extra = list(DEVICED)
        if macro == "PCI_LEGACY_DMA_SOURCE":
            extra += ["-D__OSCONFIG_HAS_LEGACY_PCI"]
        # The translated answer only exists with VALI_ARM64_SMMU, which the
        # build sets for every generic AArch64 kernel with ACPI support.
        if macro == "ARM64_PCI_DMA_SOURCE":
            extra += ["-DVALI_ARM64_SMMU"]
        command = flags + extra + [f'-D{macro}="{mutant}"']
        # Link the same extra sources as the fixture's normal test case.
        fixture_sources = next(sources for case, sources in cases if sources[0] == "testing/acpi/" + fixture
                               and case.endswith('-deviced') == path.startswith("services/deviced/firmware/acpi/"))
        command += [str(ROOT / p) for p in fixture_sources] + ["-o", str(binary)]
        subprocess.run(command, check=True)
        result = subprocess.run([str(binary)], capture_output=True, timeout=30,
                                env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0"})
        sanitizer = b"AddressSanitizer" in result.stderr or b"runtime error:" in result.stderr
        if result.returncode != -signal.SIGABRT or b"Assertion" not in result.stderr or sanitizer:
            raise AssertionError(f"Mutation did not fail an assertion: {name}: {result.stderr.decode()}")
        print("Rejected ACPI PCI mutation:", name, flush=True)


def check_same_dma_walk():
    """deviced's copy of the _CCA and _DMA walk (AcpiPciReadDmaProperties) must
    stay the kernel's code, so the pci-dma cases above cover both. deviced's
    combination with FirmwareDmaQuery is checked by namespace_test.py."""
    kernel = (ROOT / "kernel/acpi/pci-dma.c").read_text()
    deviced = (ROOT / "services/deviced/firmware/acpi/pci-dma.c").read_text()
    start = "// Limits for reading the firmware namespace."
    kernel_walk = kernel[kernel.index(start):].rstrip()
    deviced_walk = deviced[deviced.index(start):deviced.index("// Asks the kernel what the firmware tables say")].rstrip()
    assert kernel_walk == deviced_walk, "the _CCA and _DMA walk of deviced differs from the kernel's"
    print("ACPI PCI DMA: deviced's _CCA and _DMA walk is the kernel's code", flush=True)


parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--mutation-check", action="store_true")
args = parser.parse_args()
check_same_dma_walk()
with tempfile.TemporaryDirectory(prefix='vali-acpi-pci-') as temporary:
    for name, sources in cases:
        binary = Path(temporary) / name
        extra = ['-U__amd64__', '-D__aarch64__'] if name.endswith('-arm64') else []
        if name.endswith('-deviced'):
            extra = list(DEVICED)
        if name.endswith('-legacy'):
            extra += ['-D__OSCONFIG_HAS_LEGACY_PCI']
        if name.endswith('-smmu'):
            extra += ['-DVALI_ARM64_SMMU']
        subprocess.run(flags + extra + [str(ROOT / p) for p in sources] + ['-o', str(binary)], check=True)
        subprocess.run([str(binary)], check=True, env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0'})
    compile_dma_abi(Path(temporary))
    if args.mutation_check:
        run_mutations(Path(temporary))
