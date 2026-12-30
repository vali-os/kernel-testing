"""Build the real SHM device context with the existing host-test header setup."""
import argparse
import os
from pathlib import Path
import signal
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def run_host_test(name, header, sources, extra_flags=(), *, mutation=None, replaced=None):
    """Build kernel sources with sanitizers and run them, without a boot.

    Shared with other kernel memory host tests so they all use the same flags.
    A named mutation must compile and fail at an assertion. Build errors,
    timeouts and other runtime failures remain test errors. replaced names the
    production source that a mutant copy stands in for. It is left out of the
    build, also when this function adds it on its own.
    """
    with tempfile.TemporaryDirectory(prefix="vali-" + name + "-") as directory:
        output = Path(directory)
        flags = [os.environ.get("CC", "clang"), "-std=c11", "-DVALI", "-DTESTING", "-fms-extensions", "-fasm-blocks",
                 "-DKERNELAPI=", "-DKERNELABI=", "-DSERVICEAPI=static inline", "-DSERVICEABI=",
                 "-Wall", "-Wextra", "-Werror",
                 "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                 "-g", "-pthread"]
        flags += ["-I" + str(ROOT / path) for path in
                  ("testing/include", "kernel/include", "librt/libos/include")]
        # SHM's private header and the DDK barriers pull these in. Their own
        # warnings are not under test.
        flags += ["-isystem" + str(ROOT / path) for path in
                  ("librt/libds/include", "librt/libddk/system/include", "boot/include")]
        # A separate translation unit catches accidental reliance on include order.
        header_source = output / "header.c"
        header_source.write_text("#include <" + header + ">\n")
        subprocess.run(flags + ["-fsyntax-only", str(header_source)], check=True)
        flags += ["-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections"]
        flags += list(extra_flags)
        if "kernel/memory/shm/shm.c" in sources:
            sources = (*sources, "kernel/memory/shm/backing.c",
                       "kernel/memory/shm/mapping.c", "kernel/memory/shm/ipc.c")
        if any(path in sources for path in ("kernel/memory/shm/shm.c", "kernel/memory/shm/access.c", "kernel/memory/dma_shm/device.c")):
            sources = (*sources, "kernel/memory/shm/view.c",
                       "kernel/memory/space/mapping.c")
        if "kernel/memory/dma_shm/context.c" in sources:
            sources = (*sources, "kernel/memory/shm/backing.c",
                       "kernel/memory/dma/space/address.c", "kernel/memory/dma/space/direct.c",
                       "kernel/memory/dma_shm/cache.c", "kernel/memory/dma_shm/transfer.c",
                       "kernel/memory/dma_shm/bounce.c", "kernel/memory/dma_shm/layout.c",
                       "kernel/memory/dma_shm/cleanup.c", "kernel/memory/dma_shm/attachment.c")
        if "kernel/memory/dma_shm/context.c" in sources:
            sources = (*sources, "kernel/memory/dma_shm/region_mapping.c",
                       "kernel/memory/dma_shm/region_session.c", "kernel/memory/shm/region_usage.c")
            if "testing/shm_region_test.c" not in sources:
                sources = (*sources, "kernel/memory/shm/region.c")
            sources = tuple(dict.fromkeys(sources))
        if "kernel/memory/dma/space/direct.c" in sources:
            # Both modes are linked even when the fixture creates only direct
            # spaces. Keep the common dispatcher and allocator code real.
            if "kernel/memory/dma/space/iova.c" not in sources:
                sources = (*sources, "kernel/memory/dma/iommu/unit.c", "kernel/memory/dma/space/translated.c",
                           "kernel/memory/dma/space/iova.c", "librt/libds/rbtree.c")
                sources = tuple(dict.fromkeys(sources))
            flags += ["-D__LIBDS_KERNEL__"]
        # A mutant replaces one production source, which the lines above may
        # have added to the list.
        if replaced is not None:
            sources = tuple(path for path in sources if path != replaced)
        binary = str(output / name)
        subprocess.run(flags + [str(ROOT / path) for path in sources] + ["-o", binary], check=True)
        # Match other host tests: explicit live-allocation counts cover leaks
        # even in sandboxes where LeakSanitizer cannot inspect the process.
        environment = dict(os.environ)
        environment["ASAN_OPTIONS"] = environment.get("ASAN_OPTIONS", "") + ":detect_leaks=0"
        result = subprocess.run([binary], env=environment, timeout=30,
                                capture_output=mutation is not None)
        if mutation is None:
            result.check_returncode()
        elif result.returncode != -signal.SIGABRT or b"Assertion" not in result.stderr:
            raise AssertionError(
                f"Mutation did not fail at an assertion: {mutation}\n"
                f"Exit status: {result.returncode}\n"
                + (result.stdout + result.stderr).decode(errors="replace"))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    sources = ("testing/shm_device_test.c", "kernel/memory/dma_shm/context.c",
               "kernel/memory/shm/access.c", "testing/shm_access_futex.c",
               "kernel/memory/dma_shm/device.c", "kernel/components/memory.c",
               "kernel/utils/memory_stack.c")
    run_host_test("shm-device-test", "shm/device.h", sources)
    if not args.mutation_check:
        return

    original = (ROOT / "kernel/memory/shm/access.c").read_text()
    mutations = (
        ("admit an initially cancelled reservation",
         "if (access->Lifecycle == SHMAccessCancelled) {\n        MutexUnlock(&buffer->Mutex);",
         "if (false) {\n        MutexUnlock(&buffer->Mutex);"),
        ("ignore cancellation after a wait",
         "if (access->Lifecycle == SHMAccessCancelled) {\n            status = OS_ECANCELLED;",
         "if (false) {\n            status = OS_ECANCELLED;"),
        ("remove quarantine when a waiter returns",
         "} else if (access->Phase != SHMAccessQuarantined) {", "} else {"),
        ("quarantine only the submitted prefix",
         "    __AccessSetBounds(access, 0, access->Length);", "    // Mutant leaves old bounds."),
        ("extend cancelled access",
         "if (access->Lifecycle == SHMAccessCancelled) {\n        status = OS_ECANCELLED;",
         "if (false) {\n        status = OS_ECANCELLED;"),
        ("remove quarantine through ordinary end",
         "access->Phase != SHMAccessIdle && access->Phase != SHMAccessQuarantined",
         "access->Phase != SHMAccessIdle"),
    )
    for name, old, new in mutations:
        assert original.count(old) == 1, name
        with tempfile.TemporaryDirectory(prefix="vali-shm-mutation-") as directory:
            source = Path(directory) / "access.c"
            # The copied production file still includes its module-private header.
            source.write_text(original.replace(old, new).replace(
                '#include "private.h"',
                '#include "' + str(ROOT / "kernel/memory/shm/private.h") + '"'
            ))
            mutated = tuple(str(source) if path == "kernel/memory/shm/access.c" else path
                            for path in sources)
            run_host_test("shm-device-mutant", "shm/device.h", mutated, mutation=name)
            print("Rejected mutation:", name, flush=True)

    # A direct-only request refused because the device cannot reach the pages
    # or they break the cache rules is an expected answer, so it must not be
    # logged above trace level. Each mutant makes one such refusal a warning.
    log_mutations = (
        ("warn on an unreachable page", "kernel/memory/dma/space/direct.c",
         '                TRACE("DMADirectWalkSegments: physical address',
         '                WARNING("DMADirectWalkSegments: physical address'),
        ("warn on a cache line refusal", "kernel/memory/dma_shm/layout.c",
         '    TRACE("__CheckCacheLineFallback: context %p mapping kind',
         '    WARNING("__CheckCacheLineFallback: context %p mapping kind'),
        ("report every direct bounce mapping", "kernel/memory/dma_shm/bounce.c",
         "    if (SHMDeviceContextCountDirectBounceMapping(context)) {",
         "    if (SHMDeviceContextCountDirectBounceMapping(context) || true) {"),
    )
    # A device mapping of uncached storage must not do cache work. Each mutant
    # decides from the device pool alone, as before the buffer had a policy.
    policy_mutations = (
        ("device mapping of uncached storage is cached", "kernel/memory/dma_shm/layout.c",
         "    mapping->CpuCache = layout->Bounce.Mode != SHMDeviceBounceNone ?\n"
         "        layout->Bounce.CpuCache : SHMBufferGetCachePolicy(buffer);",
         "    mapping->CpuCache = layout->Bounce.Mode != SHMDeviceBounceNone ?\n"
         "        layout->Bounce.CpuCache : ((SHMBufferIsDevicePool(buffer) && SHMBufferUncached(buffer)) ? SHMCpuCacheUncached : SHMCpuCacheCached);"),
        ("uncached storage bounces for cache lines", "kernel/memory/dma_shm/layout.c",
         "    if (SHMBufferUncached(buffer)) {\n        return false;\n    }",
         "    if (SHMBufferIsDevicePool(buffer) && SHMBufferUncached(buffer)) {\n"
         "        return false;\n    }"),
        # Storage for a context takes its CPU cache policy from the context, and
        # only a valid Submit token of that context may create it.
        ("storage policy inverted", "kernel/memory/dma_shm/device.c",
         "            *cpuCacheOut = SHMCpuCacheUncached;\n        } break;\n\n"
         "        case SHMDeviceCacheCoherent: {\n            *cpuCacheOut = SHMCpuCacheCached;",
         "            *cpuCacheOut = SHMCpuCacheCached;\n        } break;\n\n"
         "        case SHMDeviceCacheCoherent: {\n            *cpuCacheOut = SHMCpuCacheUncached;"),
        ("storage always cached", "kernel/memory/dma_shm/device.c",
         "            *cpuCacheOut = SHMCpuCacheUncached;",
         "            *cpuCacheOut = SHMCpuCacheCached;"),
        ("storage always uncached", "kernel/memory/dma_shm/device.c",
         "        case SHMDeviceCacheCoherent: {\n            *cpuCacheOut = SHMCpuCacheCached;",
         "        case SHMDeviceCacheCoherent: {\n            *cpuCacheOut = SHMCpuCacheUncached;"),
        ("storage for an unknown policy", "kernel/memory/dma_shm/device.c",
         "                    context, (unsigned int)context->CachePolicy);\n            return OS_ENOTSUPPORTED;",
         "                    context, (unsigned int)context->CachePolicy);\n            *cpuCacheOut = SHMCpuCacheCached;"),
        ("storage without a context token", "kernel/memory/dma_shm/device.c",
         "    if (!SHMDeviceOperationIsValid(operation, context, NULL, SHMDeviceOperationSubmit)) {\n"
         "        return OS_EINVALPARAMS;\n    }\n\n    status = __StorageCachePolicy",
         "    (void)operation;\n    status = __StorageCachePolicy"),
    )
    for name, path, old, new in log_mutations + policy_mutations:
        original = (ROOT / path).read_text()
        assert original.count(old) == 1, name
        with tempfile.TemporaryDirectory(prefix="vali-shm-log-mutation-") as directory:
            source = Path(directory) / Path(path).name
            source.write_text(original.replace(old, new))
            # The copy includes its private headers relative to its own folder.
            run_host_test("shm-device-mutant", "shm/device.h", (*sources, str(source)),
                          ["-I" + str((ROOT / path).parent)], mutation=name,
                          replaced=path)
            print("Rejected mutation:", name, flush=True)


if __name__ == "__main__":
    main()
