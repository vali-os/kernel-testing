#!/usr/bin/env python3
"""Exercise the BCM2712 IOMMU backend with modeled registers, iommuc, DT, and mutations."""
import argparse
import os
from pathlib import Path
import shutil
import signal
import struct
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "testing"))
import arm64_modules
BACKEND = Path("kernel/arch/aarch64/iommu/bcm2712")
IOMMU = Path("kernel/memory/dma/iommu")
IOMMU_BACKEND = IOMMU / "backend"
TESTS = Path("testing/bcm2712-iommu")
# The stock Compute Module 5 tree. Its hvs node is disabled, and iommu2 has two
# enabled users (hevc_dec and pisp_be).
CM5_TREE = Path("boot/rpi/firmware/bcm2712-rpi-cm5-cm5io.dtb")
CM5_NODES = {
    "Hvs": "/hvs@107c580000",
    "HevcDec": "/axi/codec@800000",
    "PispBe": "/axi/pisp_be@880000",
}

MUTEX = """#ifndef __VALI_MUTEX_H__
#define __VALI_MUTEX_H__
#include <pthread.h>
typedef struct { pthread_mutex_t Native; } Mutex_t;
#define MUTEX_FLAG_PLAIN 0
void MutexConstruct(Mutex_t*, unsigned int);
void MutexDestruct(Mutex_t*);
void MutexLock(Mutex_t*);
void MutexUnlock(Mutex_t*);
#endif
"""


def cells(*values):
    return struct.pack(">" + "I" * len(values), *values)


def node(name, properties=None, children=None):
    return [name, properties or {}, children or []]


def encode(tree):
    strings = bytearray()
    data = bytearray()

    def visit(entry):
        name, properties, children = entry
        data.extend(cells(1) + name.encode() + b"\0")
        data.extend(bytes(-len(data) % 4))
        for key, value in properties.items():
            data.extend(cells(3, len(value), len(strings)) + value)
            data.extend(bytes(-len(data) % 4))
            strings.extend(key.encode() + b"\0")
        for child in children:
            visit(child)
        data.extend(cells(2))

    visit(tree)
    data.extend(cells(9))
    offset = 56 + len(data)
    return cells(0xd00dfeed, offset + len(strings), 56, offset, 40,
                 17, 16, 0, len(strings), len(data)) + bytes(16) + data + strings


def c_array(name, blob):
    hex_bytes = ", ".join(f"0x{b:02x}" for b in blob)
    return (
        f"static const unsigned char {name}[] = {{ {hex_bytes} }};\n"
        f"static const size_t {name}Length = sizeof({name});\n"
    )


def generate_fixtures():
    cache0 = node("iommuc@1000508000", {
        "compatible": b"brcm,bcm2712-iommuc\0", "phandle": cells(10),
        "reg": cells(0x10, 0x00508000, 0, 0x20),
    })
    iommu4_mainline = node("iommu@1000510000", {
        "compatible": b"brcm,bcm2712-iommu\0", "phandle": cells(1),
        "#iommu-cells": cells(0), "reg": cells(0x10, 0x00510000, 0, 0x100),
        "brcm,iommu-cache": cells(10),
    })
    iommu4_downstream = node("iommu@1000510000", {
        "compatible": b"brcm,bcm2712-iommu\0", "phandle": cells(1),
        "#iommu-cells": cells(0), "reg": cells(0x10, 0x00510000, 0, 0x100),
        "cache": cells(10),
    })
    iommu2 = node("iommu@1000520000", {
        "compatible": b"brcm,bcm2712-iommu\0", "phandle": cells(2),
        "#iommu-cells": cells(0), "reg": cells(0x10, 0x00520000, 0, 0x100),
        "brcm,iommu-cache": cells(10),
    })
    iommu2_downstream = node("iommu@1000520000", {
        "compatible": b"brcm,bcm2712-iommu\0", "phandle": cells(2),
        "#iommu-cells": cells(0), "reg": cells(0x10, 0x00520000, 0, 0x100),
        "cache": cells(10),
    })
    hvs = node("hvs@107c500000", {
        "phandle": cells(100), "iommus": cells(1),
    })
    pisp = node("pisp", {
        "phandle": cells(101), "iommus": cells(2), "dma-coherent": b"",
    })
    pisp_on_iommu4 = node("pisp", {
        "phandle": cells(101), "iommus": cells(1), "dma-coherent": b"",
    })
    pci = node("pcie", {
        "device_type": b"pci\0", "phandle": cells(102), "iommus": cells(1),
    })

    dt_mainline = encode(node("", {
        "#address-cells": cells(2), "#size-cells": cells(2),
    }, [node("axi", {
        "compatible": b"simple-bus\0", "#address-cells": cells(2), "#size-cells": cells(2),
        "ranges": b"", "dma-ranges": cells(0, 0, 0, 0, 0x10, 0),
    }, [cache0, iommu4_mainline, iommu2]), hvs, pisp, pci]))

    dt_downstream = encode(node("", {
        "#address-cells": cells(2), "#size-cells": cells(2),
    }, [node("axi", {
        "compatible": b"simple-bus\0", "#address-cells": cells(2), "#size-cells": cells(2),
        "ranges": b"", "dma-ranges": cells(0, 0, 0, 0, 0x10, 0),
    }, [cache0, iommu4_downstream, iommu2_downstream]), hvs, pisp, pci]))

    cache1 = node("iommuc@1000538000", {
        "compatible": b"brcm,bcm2712-iommuc\0", "phandle": cells(11),
        "reg": cells(0x10, 0x00538000, 0, 0x20),
    })
    bad_conflict = node("iommu@1000510000", {
        "compatible": b"brcm,bcm2712-iommu\0", "phandle": cells(1),
        "#iommu-cells": cells(0), "reg": cells(0x10, 0x00510000, 0, 0x100),
        "brcm,iommu-cache": cells(10), "cache": cells(11),
    })
    bad_disabled = node("iommu@1000520000", {
        "compatible": b"brcm,bcm2712-iommu\0", "phandle": cells(2),
        "#iommu-cells": cells(0), "reg": cells(0x10, 0x00520000, 0, 0x100),
        "status": b"disabled\0", "brcm,iommu-cache": cells(10),
    })
    bad_cells = node("iommu@1000500000", {
        "compatible": b"brcm,bcm2712-iommu\0", "phandle": cells(3),
        "#iommu-cells": cells(1), "reg": cells(0x10, 0x00500000, 0, 0x100),
        "brcm,iommu-cache": cells(10),
    })
    bad_consumer = node("dev", {"phandle": cells(200), "iommus": cells(1)})
    dt_bad_variants = encode(node("", {
        "#address-cells": cells(2), "#size-cells": cells(2),
    }, [node("axi", {
        "compatible": b"simple-bus\0", "#address-cells": cells(2), "#size-cells": cells(2),
        "ranges": b"", "dma-ranges": b"",
    }, [cache0, cache1, bad_conflict, bad_disabled, bad_cells]), bad_consumer]))

    dt_bad_dma_ranges = encode(node("", {
        "#address-cells": cells(2), "#size-cells": cells(2),
    }, [node("axi", {
        "compatible": b"simple-bus\0", "#address-cells": cells(2), "#size-cells": cells(2),
        "ranges": b"", "dma-ranges": cells(0, 0, 0, 0x2000, 0x10, 0),
    }, [cache0, iommu4_mainline])]))

    # Two enabled users of iommu4. One unit serves one domain, so it is not started.
    dt_two_users = encode(node("", {
        "#address-cells": cells(2), "#size-cells": cells(2),
    }, [node("axi", {
        "compatible": b"simple-bus\0", "#address-cells": cells(2), "#size-cells": cells(2),
        "ranges": b"", "dma-ranges": cells(0, 0, 0, 0, 0x10, 0),
    }, [cache0, iommu4_mainline]), hvs, pisp_on_iommu4]))

    return "\n".join([
        "#ifndef __BCM2712_DT_FIXTURES_H__",
        "#define __BCM2712_DT_FIXTURES_H__",
        "#include <stddef.h>",
        c_array("g_dtMainline", dt_mainline),
        c_array("g_dtDownstream", dt_downstream),
        c_array("g_dtBadVariants", dt_bad_variants),
        c_array("g_dtBadDmaRanges", dt_bad_dma_ranges),
        c_array("g_dtTwoUsers", dt_two_users),
    ])


def fdt_command(*arguments):
    return subprocess.run(list(arguments), check=True, capture_output=True, text=True).stdout


def generate_cm5_fixtures(output):
    """Embeds the stock CM5 tree and a copy with hvs enabled, as the display overlay does."""
    for tool in ("fdtget", "fdtput"):
        if shutil.which(tool) is None:
            raise FileNotFoundError(f"Missing {tool} (device-tree-compiler package)")
    stock = (ROOT / CM5_TREE).read_bytes()
    display = output / "cm5-display.dtb"
    shutil.copyfile(ROOT / CM5_TREE, display)
    fdt_command("fdtput", "-t", "s", str(display), CM5_NODES["Hvs"], "status", "okay")
    assert fdt_command("fdtget", str(display), CM5_NODES["Hvs"], "status").strip() == "okay"
    lines = [c_array("g_dtCm5Stock", stock), c_array("g_dtCm5Display", display.read_bytes())]
    for name, path in CM5_NODES.items():
        phandle = int(fdt_command("fdtget", "-t", "x", str(ROOT / CM5_TREE), path, "phandle"), 16)
        lines.append(f"#define CM5_PHANDLE_{name.upper()} 0x{phandle:x}U")
    return "\n".join(lines)


def prepare(output):
    paths = list((ROOT / BACKEND).glob("*.[ch]")) + list((ROOT / TESTS).glob("*.[ch]"))
    paths += [ROOT / IOMMU_BACKEND / name for name in ("memory.c", "deadline.c",
                                                       "mapping.c", "page-table.c",
                                                       "unit-base.c")]
    paths += [ROOT / IOMMU / name for name in ("unit.c", "unit_internal.h")]
    paths += [ROOT / ("kernel/memory/dma/space/" + name) for name in ("private.h", "iova.h")]
    for source in paths:
        target = output / source.relative_to(ROOT)
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source, target)
    (output / "mutex.h").write_text(MUTEX)
    (output / TESTS / "dt_fixtures.h").write_text(
        generate_fixtures() + "\n" + generate_cm5_fixtures(output) + "\n#endif\n")


def host_run(output, mutation=None):
    prepare(output)
    if mutation:
        name, path, before, after = mutation
        target = output / path
        source = target.read_text()
        assert source.count(before) == 1, (name, path, source.count(before))
        target.write_text(source.replace(before, after))
    flags = [os.environ.get("CC", "clang"), "-std=c11", "-DVALI", "-fms-extensions",
             "-fasm-blocks", "-DKERNELAPI=", "-DKERNELABI=", "-DSERVICEAPI=static inline",
             "-DSERVICEABI=", "-DLIBC_KERNEL", "-D__LIBDS_KERNEL__", "-DTEST_ARM64",
             "-U__amd64__", "-D__aarch64__", '-DPRIuIN="zu"', '-DPRIiIN="zi"', '-DPRIxIN="zx"',
             "-DBCM2712_IOMMU_TEST", "-D_POSIX_C_SOURCE=200809L", "-include", str(output / "mutex.h"),
             "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-Wno-unused-parameter",
             "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g", "-pthread",
             "-I" + str(output / TESTS)]
    for directory in ("testing/include", "kernel/include", "librt/libos/include", "librt/libfdt/include"):
        flags += ["-I" + str(ROOT / directory)]
    flags += arm64_modules.include_flags()
    for directory in ("librt/libds/include", "librt/libddk/system/include", "boot/include"):
        flags += ["-isystem", str(ROOT / directory)]
    sources = list((output / BACKEND).glob("*.c")) + list((output / TESTS).glob("*.c"))
    sources += [output / IOMMU_BACKEND / name for name in ("memory.c", "deadline.c", "mapping.c",
                                                           "page-table.c", "unit-base.c")]
    sources += [output / IOMMU / "unit.c"]
    sources += [ROOT / path for path in (
        "kernel/components/memory.c", "kernel/utils/memory_stack.c",
        "kernel/firmware/devicetree/tree.c", "kernel/firmware/devicetree/resources.c",
        "librt/libfdt/parser.c", "librt/libfdt/dma.c",
        "kernel/memory/dma/space/address.c", "kernel/memory/dma/space/direct.c",
        "kernel/memory/dma/space/translated.c", "kernel/memory/dma/space/iova.c",
        "librt/libds/rbtree.c", "librt/libds/list.c")]
    binary = output / "backend-test"
    subprocess.run(flags + [str(path) for path in sources] +
                   ["-Wl,--wrap=SystemMemoryReleaseAllocation", "-o", str(binary)], check=True)
    result = subprocess.run([str(binary)], timeout=60, capture_output=mutation is not None,
                            env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0"})
    if mutation is None:
        result.check_returncode()
    elif (result.returncode != -signal.SIGABRT or b"Assertion" not in result.stderr
          or b"AddressSanitizer" in result.stderr or b"runtime error:" in result.stderr):
        raise AssertionError(f"Mutation did not fail cleanly at an assertion: {mutation[0]}\n"
                             + (result.stdout + result.stderr).decode(errors="replace"))


def compile_target(output):
    clang = os.environ.get("VALI_CLANG", "/usr/local/valicc/bin/clang")
    if not Path(clang).exists():
        raise FileNotFoundError(f"Missing target compiler: {clang}")
    flags = [clang, "--target=aarch64-uml-vali", "-std=gnu11", "-fms-extensions", "-ffreestanding",
             "-nostdlibinc", "-O2", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
             "-march=armv8-a", "-mno-outline-atomics", "-D__LIBDS_KERNEL__", "-DLIBC_KERNEL"]
    for directory in ("kernel/include", "boot/include", "librt/libc/include", "librt/libos/include",
                      "librt/libddk/system/include", "librt/libds/include", "librt/libfdt/include"):
        flags += ["-I" + str(ROOT / directory)]
    flags += arm64_modules.include_flags()
    for source in list((ROOT / BACKEND).glob("*.c")):
        subprocess.run(flags + ["-c", str(source), "-o", str(output / (source.stem + ".obj"))], check=True)
    for name in ("bcm2712-iommu", "private", "registers"):
        header = output / "header.c"
        header.write_text('#include "' + str(ROOT / BACKEND / (name + ".h")) + '"\n')
        subprocess.run(flags + ["-fsyntax-only", str(header)], check=True)
    print("BCM2712 IOMMU: AArch64 production sources and standalone headers passed", flush=True)


def run_mutations(output):
    mutations = (
        ("reject translating unit at start", BACKEND / "unit.c",
         "    unit->FoundState = (ctrl & BCM2712_CTRL_ENABLE) != 0 ?\n"
         "                       BCM2712IommuFoundTranslating : BCM2712IommuFoundOff;",
         "    if ((ctrl & BCM2712_CTRL_ENABLE) != 0) return OS_ENOTSUPPORTED;\n"
         "    unit->FoundState = BCM2712IommuFoundOff;"),
        ("reserve device addresses", BACKEND / "unit.c",
         ".CompletionTimeoutNs = DMA_IOMMU_WAIT_MAX_NS\n",
         ".CompletionTimeoutNs = DMA_IOMMU_WAIT_MAX_NS,\n        .ReservedRangeCount = 1,\n"
         "        .ReservedRanges = { { 0xFEE00000ULL, 0xFEEFFFFFULL } }\n"),
        ("ignore translating sibling", BACKEND / "unit.c",
         "        if ((ctrl & BCM2712_CTRL_ENABLE) != 0) {", "        if (false) {"),
        ("ignore debug info version", BACKEND / "unit.c",
         "    if (version < BCM2712_DEBUG_MIN_VERSION ||",
         "    if (false ||"),
        ("accept cached table pool", BACKEND / "unit.c",
         "    if (unit->Base.Memory.Allocation.Cached) {", "    if (false) {"),
        ("write on Poll in Read state", BACKEND / "fault.c",
         "    if (unit->HardwareState == BCM2712IommuUnitRead) {\n        return DMAIOMMUUnitCheck(unit->Base.Backend);\n    }",
         ""),
        ("latch cleared by full TLB clear", BACKEND / "fault.c",
         "        unit->PendingFaults |= sticky;", ""),
        ("clear CTRL.ENABLE on disconnect", BACKEND / "table.c",
         "            BCM2712_CTRL_OPERATING | BCM2712_CTRL_TLB_CLEAR\n"
         "        );\n"
         "        __BCM2712Barrier();\n"
         "        unit->HardwareState = BCM2712IommuUnitBlocking;",
         "            BCM2712_CTRL_TLB_CLEAR\n"
         "        );\n"
         "        __BCM2712Barrier();\n"
         "        unit->HardwareState = BCM2712IommuUnitBlocking;"),
        ("disconnect leaves PT_PA_BASE unchanged", BACKEND / "table.c",
         "__BCM2712Write32(unit->Base.Registers, BCM2712_REG_PT_PA_BASE, blockingPpn);\n"
         "        __BCM2712Barrier();\n"
         "        connection->Phase = BCM2712ConnectionDisconnectingCache;",
         "(void)blockingPpn;\n"
         "        __BCM2712Barrier();\n"
         "        connection->Phase = BCM2712ConnectionDisconnectingCache;"),
        ("widen DMAFromDevice to bidirectional", BACKEND / "table.c",
         "    if (config->Direction == DMAFromDevice) {\n        return OS_ENOTSUPPORTED;\n    }", ""),
        ("allow device register page kind", BACKEND / "table.c",
         "    if (config->Kind != DMAIOMMUPageRam) {\n        return OS_ENOTSUPPORTED;\n    }", ""),
        ("use write bit on DMAToDevice", BACKEND / "table.c",
         "    if (direction == DMABidirectional) {", "    if (true) {"),
        ("skip 64 KiB leaf hint", BACKEND / "table.c",
         "    if (bigShift == BCM2712_EXPECTED_BIG_SHIFT) {",
         "    (void)bigShift;\n    if (false) {"),
        ("skip 1 MiB leaf hint", BACKEND / "table.c",
         "    if (superShift == BCM2712_EXPECTED_SUPER_SHIFT) {",
         "    (void)superShift;\n    if (false) {"),
        ("skip cache flush before TLB clear", BACKEND / "table.c",
         "            case BCM2712InvalidationCacheFlush:\n"
         "                status = __FlushCacheWithTimeout(unit, deadline);\n"
         "                if (status != OS_EOK) {\n"
         "                    return status;\n"
         "                }",
         "            case BCM2712InvalidationCacheFlush:"),
        ("always shoot down above threshold", BACKEND / "table.c",
         "invalidation->Length >= BCM2712_IOMMU_SHOOT_DOWN_THRESHOLD ?",
         "false ?"),
        ("one timeout fails unit immediately", BACKEND / "unit.c",
         "if (unit->ConsecutiveTimeouts >= 2U) {", "if (unit->ConsecutiveTimeouts >= 1U) {"),
        ("accept nonzero hardware ID", BACKEND / "table.c",
         "if (hardwareIDCount != 1U || hardwareIDs[0] != 0) {", "if (hardwareIDCount != 1U) {"),
        ("fail on unexpected CTRL disable", BACKEND / "fault.c",
         "if (requireEnabled && (ctrl & BCM2712_CTRL_ENABLE) == 0) {", "if (false) {"),
        ("skip cache flush lock", BACKEND / "cache.c",
         "    SpinlockAcquire(&cache->Lock);\n"
         "    __BCM2712CacheWrite32(",
         "    __BCM2712CacheWrite32("),
        ("hold interrupts off during the cache flush", BACKEND / "cache.c",
         "    SpinlockAcquire(&cache->Lock);\n"
         "    __BCM2712CacheWrite32(",
         "    SpinlockAcquireIrq(&cache->Lock);\n"
         "    __BCM2712CacheWrite32("),
        ("turn translation on only after the first cache flush", BACKEND / "table.c",
         "    __BCM2712Write32(unit->Base.Registers, BCM2712_REG_CTRL, BCM2712_CTRL_OPERATING);\n"
         "    __BCM2712Barrier();\n"
         "    unit->HardwareState = BCM2712IommuUnitBlocking;",
         "    unit->HardwareState = BCM2712IommuUnitBlocking;"),
        ("turn translation on without the blocking table", BACKEND / "table.c",
         "__BCM2712Write32(unit->Base.Registers, BCM2712_REG_PT_PA_BASE, blockingPpn);\n"
         "    __BCM2712Write32(\n"
         "        unit->Base.Registers,\n"
         "        BCM2712_REG_ILLEGAL_ADR,",
         "(void)blockingPpn;\n"
         "    __BCM2712Write32(\n"
         "        unit->Base.Registers,\n"
         "        BCM2712_REG_ILLEGAL_ADR,"),
        ("keep Read state after the first enable", BACKEND / "table.c",
         "    __BCM2712Barrier();\n"
         "    unit->HardwareState = BCM2712IommuUnitBlocking;\n"
         "    return OS_EOK;",
         "    __BCM2712Barrier();\n"
         "    return OS_EOK;"),
        ("disconnect accepts a unit that reads back off", BACKEND / "table.c",
         "        status = BCM2712CheckCtrl(unit, true, NULL);\n"
         "        if (status != OS_EOK) {\n"
         "            return status;\n"
         "        }\n"
         "\n"
         "        // Point translation",
         "        status = BCM2712CheckCtrl(unit, false, NULL);\n"
         "        if (status != OS_EOK) {\n"
         "            return status;\n"
         "        }\n"
         "\n"
         "        // Point translation"),
        ("start a unit with many users", BACKEND / "devicetree.c",
         "} else if (unitUsers[i].Count > 1U) {", "} else if (false) {"),
        ("log every newly latched fault", BACKEND / "fault.c",
         "        if ((count & (count - 1)) != 0) {\n"
         "            continue;\n"
         "        }\n",
         ""),
        ("one log count for all fault kinds", BACKEND / "fault.c",
         "        if (unit->FaultLogCounts[i] != UINT64_MAX) {\n"
         "            unit->FaultLogCounts[i]++;\n"
         "        }\n"
         "\n"
         "        count = unit->FaultLogCounts[i];",
         "        if (unit->FaultLogCounts[0] != UINT64_MAX) {\n"
         "            unit->FaultLogCounts[0]++;\n"
         "        }\n"
         "\n"
         "        count = unit->FaultLogCounts[0];"),
        ("ignore iommuc flush loop", BACKEND / "cache.c",
         "if ((value & BCM2712_CACHE_FLUSHING) == 0) {", "if ((value & 0U) == 0) {"),
        ("ignore downstream cache property", BACKEND / "devicetree.c",
         '    downstreamStatus = __ResolveCacheReference(\n'
         '        tree, unitNode, cacheNodes, cacheCount, "cache", &downstreamIndex);',
         '    downstreamStatus = OS_ENOENT;'),
        ("ignore conflicting cache properties", BACKEND / "devicetree.c",
         "if (mainlineIndex != downstreamIndex) {", "if (false) {"),
        ("accept nonzero #iommu-cells", BACKEND / "devicetree.c",
         "if (status != OS_EOK || iommuCells != 0) {", "if (status != OS_EOK) { (void)iommuCells;"),
        ("accept non-identity dma-ranges", BACKEND / "devicetree.c",
         "if (window->ChildBase != window->ParentBase) {", "if (false) {"),
        ("treat all DT consumers as coherent", BACKEND / "devicetree.c",
         "    *policyOut = SHMDeviceCacheNonCoherent;\n    for (node = device",
         "    *policyOut = SHMDeviceCacheCoherent;\n    for (node = device"),
        ("accept a missing PCI requester", BACKEND / "hooks.c",
         "if (requester == NULL || routeOut == NULL) {", "if (routeOut == NULL) {"),
        ("report no number of firmware ranges", BACKEND / "hooks.c",
         "    *countOut = 0;\n", ""),
        ("accept a missing list for firmware ranges", BACKEND / "hooks.c",
         "if (requester == NULL || ranges == NULL || countOut == NULL) {",
         "if (requester == NULL || countOut == NULL) {"),
    )
    for mutation in mutations:
        with tempfile.TemporaryDirectory(prefix="vali-bcm2712-mut-") as directory:
            host_run(Path(directory), mutation)
        print("Mutation rejected:", mutation[0], flush=True)
    print(f"BCM2712 IOMMU: {len(mutations)} mutations rejected", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-bcm2712-test-") as directory:
        output = Path(directory)
        host_run(output)
        compile_target(output)
    if args.mutation_check:
        run_mutations(None)


if __name__ == "__main__":
    main()
