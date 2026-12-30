"""Exercise restricted SHM against real grants and VM code with a simulated MMU."""
import argparse
import os
from pathlib import Path
import signal
import subprocess
import tempfile
from handle_lifetime_test import SHIMS
from handle_grants_test import grant_syscall_flags

ROOT = Path(__file__).resolve().parents[1]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-shm-restricted-") as directory:
        output = Path(directory)
        for name, source in SHIMS.items():
            if name == "memoryspace.h":
                continue
            if name == "threading.h":
                source = "#pragma once\n" + source
                source += "\n#include <os/types/time.h>\ntypedef struct Thread Thread_t;\n"
            if name == "threading.h":
                source += "Thread_t* ThreadCurrentForCore(int);\nMemorySpace_t* ThreadMemorySpace(Thread_t*);\nuuid_t ThreadMemorySpaceHandle(Thread_t*);\n"
            path = output / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(source)
        (output / "ioset.h").write_text((ROOT / "librt/libc/include/ioset.h").read_text())
        flags = [os.environ.get("CC", "clang"), "-std=gnu11", "-D_POSIX_C_SOURCE=200809L",
                 "-DVALI", "-D__LIBDS_KERNEL__", "-DKERNELAPI=", "-DKERNELABI=",
                 "-DSERVICEAPI=static inline", "-DSERVICEABI=", "-Wall", "-Wextra", "-Werror",
                 "-fms-extensions", "-fasm-blocks", "-ffunction-sections", "-fdata-sections",
                 "-Wl,--gc-sections", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                 "-Wno-unused-function", "-Wno-unused-parameter", "-Wno-sign-compare", "-g", '-DPRIxIN="zx"', "-I" + directory]
        flags += grant_syscall_flags()
        flags += ["-I" + str(ROOT / path) for path in
                  ("testing/include", "kernel", "kernel/include", "librt/libos/include")]
        flags += ["-isystem" + str(ROOT / path) for path in
                  ("librt/libds/include", "librt/libddk/system/include", "boot/include")]
        flags += ["-idirafter", str(ROOT / "librt/libc/include")]
        binary = str(output / "shm-restricted")
        sources = ("testing/shm_restricted_test.c", "librt/libds/hashtable.c",
                   "librt/libds/queue.c", "librt/libds/streambuffer.c", "librt/libds/list.c",
                   "librt/libds/rbtree.c")
        subprocess.run(flags + [str(ROOT / path) for path in sources] + ["-o", binary], check=True)
        environment = dict(os.environ)
        environment["ASAN_OPTIONS"] = environment.get("ASAN_OPTIONS", "") + ":detect_leaks=0"
        subprocess.run([binary], check=True, env=environment, timeout=10)
        if args.mutation_check:
            source = (ROOT / "kernel/handles/set.c").read_text()
            before = "source->Resource = SHMViewBufferID(view);"
            assert source.count(before) == 1
            mutant = output / "handle-set-mutant.c"
            mutant.write_text(source.replace(before, "source->Resource = handle; (void)view;"))
            command = flags + ['-DHANDLE_SET_SOURCE="' + str(mutant) + '"',
                               "-iquote", str(ROOT / "kernel/handles")]
            subprocess.run(command + [str(ROOT / path) for path in sources] + ["-o", binary], check=True)
            result = subprocess.run([binary], stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                    env=environment, timeout=10)
            if result.returncode == 0:
                raise AssertionError("SHM notification routing mutation survived")
            if b"Assertion" not in result.stdout and b"Sanitizer" not in result.stdout:
                raise AssertionError(result.stdout.decode())
            print("mutation rejected: dispatch restricted SHM by view ID")

            source = (ROOT / "kernel/memory/space/map.c").read_text()
            before = "            sourceAddress - pageOffset,"
            assert source.count(before) == 1
            mutant = output / "map-mutant.c"
            mutant.write_text(source.replace(before, "            sourceAddress,"))
            command = flags + ['-DMEMORY_SPACE_MAP_SOURCE="' + str(mutant) + '"',
                               "-iquote", str(ROOT / "kernel/memory/space")]
            subprocess.run(command + [str(ROOT / path) for path in sources] + ["-o", binary], check=True)
            result = subprocess.run([binary], stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                    env=environment, timeout=10)
            if (result.returncode != -signal.SIGABRT or b"Assertion" not in result.stdout
                    or b"__Page(clone)->Physical == 0x500000" not in result.stdout
                    or b"Sanitizer" in result.stdout or b"runtime error:" in result.stdout):
                raise AssertionError("unaligned clone mutation was not caught by its regression:\n"
                                     + result.stdout.decode())
            print("mutation rejected: preserve byte offset in cloned physical page")

            # Each mutant breaks one part of the unaligned clone contract. The
            # regression must stop on the named assertion. A sanitizer report
            # means the test failed for some other reason.
            clone_mutants = (
                ("kernel/memory/space/map.c", "MEMORY_SPACE_MAP_SOURCE",
                 "\n    *destinationAddress = virtualBase + pageOffset;",
                 "\n    *destinationAddress = virtualBase;",
                 b"clone == destination + offsets[i]",
                 "return the address of the source byte"),
                ("kernel/memory/space/map.c", "MEMORY_SPACE_MAP_SOURCE",
                 "    mappingLength = DIVUP(length + pageOffset, pageSize) * pageSize;",
                 "    mappingLength = DIVUP(length, pageSize) * pageSize;",
                 b"__Page(destination + PAGE_SIZE)->Physical == 0x700000",
                 "map the last page that the byte range touches"),
                ("kernel/memory/space/unmap.c", "MEMORY_SPACE_UNMAP_SOURCE",
                 "        address -= pageOffset;\n",
                 "",
                 b"MemorySpaceUnmap(&g_space, clone, PAGE_SIZE) == OS_EOK",
                 "unmap a clone from the address it returned"),
                # A clone gives its source reference back exactly once.
                ("kernel/memory/space/unmap.c", "MEMORY_SPACE_UNMAP_SOURCE",
                 "    releaseStatus = MSCloneSourceRelease(&cloneSource);",
                 "    releaseStatus = OS_EOK;",
                 b"__SourceReferences(&first, source) == 1",
                 "no release on unmap"),
                ("kernel/memory/space/allocations.c", "MEMORY_SPACE_ALLOCATIONS_SOURCE",
                 "    if (bitmap_bits_clear_count(&allocation->Pages) == 0) {\n"
                 "        *cloneSourceOut = allocation->CloneSource;",
                 "    *cloneSourceOut = allocation->CloneSource;\n"
                 "    if (bitmap_bits_clear_count(&allocation->Pages) == 0) {",
                 b"__SourceReferences(&first, source) == 2",
                 "release on a partial free"),
                ("kernel/memory/space/map.c", "MEMORY_SPACE_MAP_SOURCE",
                 "        if (cloneReference == __CloneReferenceHeld) {\n"
                 "            cleanupStatus = MSCloneSourceRelease(&cloneSource);",
                 "        if (cloneReference != __CloneReferenceNone) {\n"
                 "            cleanupStatus = MSCloneSourceRelease(&cloneSource);",
                 b"__SourceReferences(&first, source) == 2",
                 "double release after a linked failure"),
                ("kernel/memory/space/context.c", "MEMORY_SPACE_CONTEXT_SOURCE",
                 "        status = MSCloneSourceRelease(&allocation->CloneSource);",
                 "        status = OS_EOK;",
                 b"__SourceReferences(&first, source) == 1",
                 "no release at context destroy"),
                ("kernel/memory/space/context.c", "MEMORY_SPACE_CONTEXT_SOURCE",
                 " &&\n        allocation->CloneSource.ContextID != msContext->Security.GlobalHandleID",
                 "",
                 b"g_contextAcquireCount == 0",
                 "release attempted for the dying context itself"),
            )
            for path, macro, before, after, assertion, name in clone_mutants:
                source = (ROOT / path).read_text()
                assert source.count(before) == 1, before
                mutant = output / ("mutant-" + Path(path).name)
                mutant.write_text(source.replace(before, after))
                command = flags + ['-D' + macro + '="' + str(mutant) + '"',
                                   "-iquote", str(ROOT / Path(path).parent)]
                subprocess.run(command + [str(ROOT / path) for path in sources] + ["-o", binary], check=True)
                result = subprocess.run([binary], stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                        env=environment, timeout=10)
                if (result.returncode != -signal.SIGABRT or b"Assertion" not in result.stdout
                        or assertion not in result.stdout
                        or b"Sanitizer" in result.stdout or b"runtime error:" in result.stdout):
                    raise AssertionError("clone mutation was not caught by its regression: " + name + "\n"
                                         + result.stdout.decode())
                print("mutation rejected: " + name)


if __name__ == "__main__":
    main()
