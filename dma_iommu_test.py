"""Run translated DMA against a host IOMMU model and compile production targets."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile
from shm_device_test import ROOT, run_host_test


# All translation units use the same checked host mutex layout. The C fixture
# implements these functions and rejects nested native locks. The simulator
# uses its own pthread mutex below the native unit lock.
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

SOURCES = ("testing/dma_iommu_test.c", "testing/dma_iommu_sim.c",
           "kernel/memory/dma/space/address.c", "kernel/memory/dma/space/direct.c",
           "kernel/memory/dma/iommu/unit.c", "kernel/memory/dma/space/translated.c",
           "kernel/memory/dma/space/iova.c", "librt/libds/rbtree.c")


def compile_targets(output):
    compiler = os.environ.get("VALI_CLANG", "/usr/local/valicc/bin/clang")
    includes = ["-I" + str(ROOT / path) for path in (
        "kernel/include", "boot/include", "librt/libc/include", "librt/libos/include",
        "librt/libddk/system/include", "librt/libds/include")]
    header = output / "backend_header.c"
    header.write_text('#include "' + str(ROOT / "kernel/memory/dma/space/private.h") + '"\n'
                      '_Static_assert(sizeof(struct DMAAddressSpace) % '
                      '_Alignof(struct SHMDeviceRange) == 0, "direct range tail alignment");\n')
    for arch in ("i386", "amd64", "aarch64"):
        flags = [compiler, "--target=" + arch + "-uml-vali", "-std=gnu11",
                 "-fms-extensions", "-ffreestanding", "-nostdlibinc", "-O2", "-Wall", "-Werror",
                 "-D__LIBDS_KERNEL__", "-D__OSCONFIG_ENABLE_MULTIPROCESSORS"]
        if arch == "aarch64":
            flags += ["-march=armv8-a", "-mno-outline-atomics"]
        subprocess.run(flags + includes + ["-fsyntax-only", str(header)], check=True)
        for name in ("space/address", "space/direct", "iommu/unit", "space/translated", "space/iova"):
            subprocess.run(flags + includes + ["-c", str(ROOT / ("kernel/memory/dma/" + name + ".c")),
                           "-o", str(output / (arch + "-" + name.replace("/", "-") + ".obj"))], check=True)
        print("DMA IOMMU production compilation passed:", arch, flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-dma-iommu-") as directory:
        output = Path(directory)
        mutex = output / "mutex.h"
        mutex.write_text(MUTEX)
        flags = ("-D_POSIX_C_SOURCE=200809L", "-D__LIBDS_KERNEL__", "-include", str(mutex),
                 "-Wl,--wrap=DMAIOMMUUnitCreate", "-Wl,--wrap=DMAIOVAAllocationRelease")
        header = str(ROOT / "testing/dma_iommu_sim.h")
        run_host_test("dma-iommu-test", header, SOURCES, flags)
        compile_targets(output)
        if args.mutation_check:
            run_mutations(output, header, flags)


def run_mutations(output, header, flags):
    """Each mutation must compile and be rejected at an assertion."""
    mutations = (
        ("accept missing requester prepare", "kernel/memory/dma/iommu/unit.c",
         "ops->PrepareHardwareIDs == NULL ||", "false ||"),
        ("accept missing requester connect", "kernel/memory/dma/iommu/unit.c",
         "ops->ConnectHardwareIDs == NULL ||", "false ||"),
        ("accept missing requester disconnect", "kernel/memory/dma/iommu/unit.c",
         "ops->DisconnectHardwareIDs == NULL ||", "false ||"),
        ("accept missing requester destroy", "kernel/memory/dma/iommu/unit.c",
         "ops->DestroyHardwareIDs == NULL", "false"),
        ("skip the reserved range check", "kernel/memory/dma/iommu/unit.c",
         "status = __CheckReservedRanges(config);",
         "(void)__CheckReservedRanges(config);\n    status = OS_EOK;"),
        ("accept too many reserved ranges", "kernel/memory/dma/iommu/unit.c",
         "if (config->ReservedRangeCount > DMA_IOMMU_MAX_RESERVED_RANGES) {", "if (false) {"),
        ("check only the first reserved range", "kernel/memory/dma/iommu/unit.c",
         "for (uint32_t i = 0; i < DMA_IOMMU_MAX_RESERVED_RANGES; i++) {", "for (uint32_t i = 0; i < 1; i++) {"),
        ("accept an unused reserved range with a start", "kernel/memory/dma/iommu/unit.c",
         "if (range->First != 0 || range->Last != 0) {", "if (range->Last != 0) {"),
        ("accept an unused reserved range with an end", "kernel/memory/dma/iommu/unit.c",
         "if (range->First != 0 || range->Last != 0) {", "if (range->First != 0) {"),
        ("accept a reserved range that ends before it starts", "kernel/memory/dma/iommu/unit.c",
         "if (range->First > range->Last) {", "if (false) {"),
        ("accept a reserved range that starts inside a granule", "kernel/memory/dma/iommu/unit.c",
         "if ((range->First & mask) != 0) {", "if (false) {"),
        ("accept a reserved range that ends inside a granule", "kernel/memory/dma/iommu/unit.c",
         "if ((range->Last & mask) != mask) {", "if (false) {"),
        ("check reserved ranges against the smallest granule", "kernel/memory/dma/iommu/unit.c",
         "mask = config->Granularity - 1;", "mask = __DMA_IOMMU_MIN_GRANULE - 1;"),
        ("accept overlapping reserved ranges", "kernel/memory/dma/iommu/unit.c",
         "if (range->First <= other->Last && other->First <= range->Last) {",
         "if (range->First > other->Last && other->First > range->Last) {"),
        ("refuse a reserved range below another", "kernel/memory/dma/iommu/unit.c",
         "if (range->First <= other->Last && other->First <= range->Last) {", "if (range->First <= other->Last) {"),
        ("refuse a reserved range above another", "kernel/memory/dma/iommu/unit.c",
         "if (range->First <= other->Last && other->First <= range->Last) {", "if (other->First <= range->Last) {"),
        ("report the wrong number of reserved ranges", "kernel/memory/dma/iommu/unit.c",
         "*countOut = unit->Config.ReservedRangeCount;", "*countOut = DMA_IOMMU_MAX_RESERVED_RANGES;"),
        ("report the address limit as the physical limit", "kernel/memory/dma/iommu/unit.c",
         "*limitOut = unit->Config.PhysicalLimit;", "*limitOut = unit->Config.AddressLimit;"),
        ("release without backend removal", "kernel/memory/dma/space/translated.c",
         "mapping->State != DMAAddressMappingPrepared && mapping->State != DMAAddressMappingRemoved", "false"),
        ("forget removal completion", "kernel/memory/dma/space/translated.c",
         "mapping->State = DMAAddressMappingRemoved;", "// Mutant forgets completed removal."),
        ("forget installation attempt", "kernel/memory/dma/space/translated.c",
         "mapping->State = DMAAddressMappingInstallStarted;", "// Mutant permits another install."),
        ("repeat a failed installation", "kernel/memory/dma/space/address.c",
         "mapping->State != DMAAddressMappingPrepared", "mapping->State == DMAAddressMappingInstalled"),
        ("ignore failure after installation", "kernel/memory/dma/iommu/unit.c",
         """    status = DMAIOMMUUnitCheck(unit);
    if (status != OS_EOK) {
        MutexUnlock(&unit->Lock);
        return status;
    }

    *outcomeOut = DMAIOMMUOperationCompleted;""",
         """    status = OS_EOK;
    *outcomeOut = DMAIOMMUOperationCompleted;"""),
        ("ignore failure after removal", "kernel/memory/dma/iommu/unit.c",
         """    status = DMAIOMMUUnitCheck(unit);
    if (status != OS_EOK) {
        MutexUnlock(&unit->Lock);
        ERROR("DMAIOMMUUnitRemoveMapping: unit %p failed while removing mapping: %u",
              (void*)unit, status);
        return status;
    }

    *outcomeOut = DMAIOMMUOperationCompleted;""",
         """    status = OS_EOK;
    *outcomeOut = DMAIOMMUOperationCompleted;"""),
        ("ignore shared unit failure", "kernel/memory/dma/space/address.c",
         "status = DMAIOMMUUnitCheck(space->Translated.Unit);", "status = OS_EOK;"),
        ("discard a release pointer on error", "kernel/memory/dma/space/address.c",
         """        status = DMATranslatedMappingRelease(released);
        if (status != OS_EOK) {
            ERROR("DMAAddressMappingRelease: translated mapping %p release failed: %u", (void*)released, status);
            return status;
        }""",
         """        status = DMATranslatedMappingRelease(released);
        if (status != OS_EOK) {
            ERROR("DMAAddressMappingRelease: translated mapping %p release failed: %u", (void*)released, status);
            *mapping = NULL;
            return status;
        }"""),
        ("drop the mapping space reference", "kernel/memory/dma/space/address.c",
         "reference stays as it was.\n    status = DMAAddressSpaceAcquire(space);",
         "reference stays as it was.\n    status = DMAAddressSpaceAcquire(space); "
         "if (status == OS_EOK) { atomic_fetch_sub(&space->References, 1); }"),
        ("accept partial granules", "kernel/memory/dma/space/translated.c",
         "length == 0 || !IsAligned64(physical, granularity) ||\n            !IsAligned64(length, granularity) ||",
         "length == 0 || (granularity & 0) != 0 ||"),
        ("ignore device limit", "kernel/memory/dma/space/translated.c",
         "request.Limit = addressLimit;", "(void)addressLimit; request.Limit = UINT64_MAX;"),
        ("grant both device permissions", "kernel/memory/dma/space/translated.c",
         "translated->Config.Direction = direction;", "translated->Config.Direction = DMABidirectional;"),
        ("keep caller extents instead of the copy", "kernel/memory/dma/space/translated.c",
         "translated->Config.Extents = translated->Extents;", "translated->Config.Extents = extents;"),
        ("leave cached translations after completion", "testing/dma_iommu_sim.c",
         "leaf->Cache[i].Present = false;", "// Mutant keeps stale translation."),
        ("discard cache before invalidation completion", "testing/dma_iommu_sim.c",
         "leaf->Table[index % __SIM_LEAF_ENTRIES].Present = false;",
         """leaf->Table[index % __SIM_LEAF_ENTRIES].Present = false;
        if (leaf->Cache[index % __SIM_LEAF_ENTRIES].Present) {
            leaf->Cache[index % __SIM_LEAF_ENTRIES].Present = false;
            sim->Stats.CachedTranslations--;
        }"""),
        ("ignore device permissions", "testing/dma_iommu_sim.c",
         "leaf->Cache[slot].Direction != DMABidirectional && leaf->Cache[slot].Direction != access",
         "((void)access, false)"),
        ("resubmit pending command tokens", "testing/dma_iommu_sim.c",
         "command->State != __SimCommandFresh", "false"),
        ("restart the removal deadline", "testing/dma_iommu_sim.c",
         "status = __Submit(sim, &mapping->Removal);",
         "deadline = sim->Now + timeoutNs; status = __Submit(sim, &mapping->Removal);"),
        ("publish output on failed preparation", "kernel/memory/dma/space/address.c",
         """        }
        DMAAddressSpaceRelease(&space);
        return status;
    }

    *mappingOut = mapping;""",
         """        }
        *mappingOut = (struct DMAAddressMapping*)space;
        DMAAddressSpaceRelease(&space);
        return status;
    }

    *mappingOut = mapping;"""),
        ("drop backend record after failed unpublished cleanup", "kernel/memory/dma/space/translated.c",
         """        DMAIOMMUUnitDestroyMapping(
            mapping->Space->Translated.Unit,
            mapping->Space->Translated.BackendSpace,
            &translated->BackendMapping
        );""",
         "        // Mutant leaks backend reference to config storage."),
        # Mappings at a fixed device address.
        ("put a fixed mapping at another device address", "kernel/memory/dma/space/translated.c",
         "translated->Config.DeviceAddress = extents[0].Address;",
         "translated->Config.DeviceAddress = extents[0].Address + DMAAddressSpaceGetGranularity(space);"),
        ("take a fixed mapping from the allocator", "kernel/memory/dma/space/translated.c",
         "        length,\n        NULL,\n        DMABidirectional,",
         "        length,\n        &(DMAIOVARequest_t) { .Length = length, .Limit = UINT64_MAX },\n        DMABidirectional,"),
        ("map a range that the allocator can hand out", "kernel/memory/dma/space/translated.c",
         "if (!DMAIOVARangeIsKeptOut(space->Translated.Allocator, &range)) {",
         "if (false && !DMAIOVARangeIsKeptOut(space->Translated.Allocator, &range)) {"),
        ("check only the first address of a fixed range", "kernel/memory/dma/space/translated.c",
         "    if (!DMAIOVARangeIsKeptOut(", "    range.Last = range.First;\n    if (!DMAIOVARangeIsKeptOut("),
        ("ignore the address limit of the unit", "kernel/memory/dma/space/translated.c",
         "if (range.Last > addressLimit) {", "if (false) {"),
        ("let a device only read a fixed mapping", "kernel/memory/dma/space/translated.c",
         "        DMABidirectional,\n        kind,", "        DMAToDevice,\n        kind,"),
        ("prepare a fixed mapping on a failed unit", "kernel/memory/dma/space/translated.c",
         "unit has failed: %u\",\n                (void*)space, status);\n        return status;\n    }\n\n"
         "    status = __ValidateExtents(\n        space->Translated.Unit,\n        extent,\n        1,",
         "unit has failed: %u\",\n                (void*)space, status);\n        return OS_EINVALPARAMS;\n    }\n\n"
         "    status = __ValidateExtents(\n        space->Translated.Unit,\n        extent,\n        1,"),
        ("replace an existing mapping with a fixed one", "kernel/memory/dma/space/address.c",
         "if (*mappingOut != NULL) {\n        ERROR(\"DMAAddressMappingPrepareFixed:",
         "if (false) {\n        ERROR(\"DMAAddressMappingPrepareFixed:"),
        ("drop the space reference of a fixed mapping", "kernel/memory/dma/space/address.c",
         "status = DMATranslatedMappingPrepareFixed(space, &extent, kind, &mapping);",
         "status = DMATranslatedMappingPrepareFixed(space, &extent, kind, &mapping);\n"
         "    if (status == OS_EOK) { atomic_fetch_sub(&space->References, 1); }"),
        ("keep the space reference of a failed fixed mapping", "kernel/memory/dma/space/address.c",
         "(unsigned long long)length, (void*)space, status);\n        DMAAddressSpaceRelease(&space);",
         "(unsigned long long)length, (void*)space, status);"),
    )
    for name, path, before, after in mutations:
        original = (ROOT / path).read_text()
        # Every mutation names one semantic check, including the unpublished
        # cleanup call now separated from normal destruction by a helper.
        assert original.count(before) == 1, name
        mutant = output / Path(path).name
        mutant.write_text(original.replace(before, after, 1))
        sources = tuple(str(mutant) if source == path else source for source in SOURCES)
        extra = flags + ("-I" + str((ROOT / path).parent),)
        run_host_test("dma-iommu-mutant", header, sources, extra, mutation=name)
        print("Rejected DMA IOMMU mutation:", name, flush=True)



if __name__ == "__main__":
    main()
