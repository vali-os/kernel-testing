#!/usr/bin/env python3
"""Check the x86 pool selection and saved failure using production memory code."""
import argparse
import os
from pathlib import Path
import signal
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]

# The pool size depends on the build (X86_DEVICE_POOL_SIZE), so the test runs
# as an AMD64 program and as an i386 program (-m32). Clang links 32-bit
# sanitizer programs with --export-dynamic, which keeps every function of
# memory.c and the kernel calls they make. --no-export-dynamic lets
# --gc-sections drop them again, as it does for the AMD64 program.
ARCHITECTURES = {
    "amd64": ["-D__amd64__", '-DPRIxIN="lx"'],
    "i386": ["-m32", '-DPRIxIN="x"', "-Wl,--no-export-dynamic"],
}


def run(mutation_check):
    with tempfile.TemporaryDirectory(prefix="vali-x86-pool-") as temporary:
        out = Path(temporary)
        source = ROOT / "kernel/arch/x86/memory/memory.c"
        flags = [os.environ.get("CC", "clang"), "-std=c11", "-DVALI",
                 "-DKERNELAPI=", "-DKERNELABI=",
                 "-DSERVICEAPI=static inline", "-DSERVICEABI=", "-fms-extensions",
                 "-fasm-blocks", "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
                 "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g", "-no-pie"]
        for path in ("testing/include", "kernel/include", "kernel/arch/x86/cpu/include",
                     "kernel/arch/x86/memory/include", "librt/libos/include",
                     "librt/libddk/system/include", "boot/include", "librt/libds/include"):
            flags += ["-I", str(ROOT / path)]
        environment = {**os.environ, "ASAN_OPTIONS": "detect_leaks=0"}

        def build(memory, name, architecture):
            binary = out / f"{name}-{architecture}"
            subprocess.run(flags + ARCHITECTURES[architecture] +
                           [str(ROOT / "testing/x86_device_pool_test.c"), str(memory),
                            str(ROOT / "kernel/memory/memory_region.c"), "-o", str(binary)], check=True)
            return binary

        def expect_assertion(binary, mode):
            result = subprocess.run([str(binary), mode], env=environment, capture_output=True, timeout=10)
            assert result.returncode == -signal.SIGABRT and b"Assertion" in result.stderr, result.stderr
            assert b"AddressSanitizer" not in result.stderr and b"runtime error:" not in result.stderr, \
                result.stderr

        for architecture in ARCHITECTURES:
            binary = build(source, "pool", architecture)
            for mode in ("success", "failure"):
                subprocess.run([str(binary), mode], env=environment, check=True, timeout=10)
            print(f"x86 device pool ({architecture}): passed", flush=True)

        if mutation_check:
            content = source.read_text()
            anchor = "if (!g_devicePoolSelected)"
            assert content.count(anchor) == 1
            mutant = out / "recompute.c"
            mutant.write_text(content.replace(anchor, "if (true)"))
            for architecture in ARCHITECTURES:
                binary = build(mutant, "recompute", architecture)
                for mode in ("success", "failure"):
                    expect_assertion(binary, mode)
            print("Rejected mutation: recompute x86 pool selection and failure", flush=True)
            anchor = "    configuration->FirstAllocatableAddress = (paddr_t)X86_FIRMWARE_PAGE_END;\n"
            assert content.count(anchor) == 1
            mutant = out / "page-zero.c"
            mutant.write_text(content.replace(anchor, ""))
            binary = build(mutant, "page-zero", "amd64")
            expect_assertion(binary, "success")
            print("Rejected mutation: x86 hands out page 0", flush=True)
            # Each build must use its own pool size.
            sizes = (
                ("amd64-small", "amd64", "#define X86_DEVICE_POOL_SIZE 0x1000000\n",
                 "#define X86_DEVICE_POOL_SIZE 0x200000\n", "AMD64 keeps a 2 MiB pool"),
                ("i386-large", "i386", "#if defined(__amd64__)\n#define X86_DEVICE_POOL_SIZE",
                 "#if 1\n#define X86_DEVICE_POOL_SIZE", "i386 takes a 16 MiB pool"),
            )
            for name, architecture, before, after, description in sizes:
                assert content.count(before) == 1, name
                mutant = out / f"{name}.c"
                mutant.write_text(content.replace(before, after))
                binary = build(mutant, name, architecture)
                expect_assertion(binary, "success")
                print(f"Rejected mutation: {description}", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    run(parser.parse_args().mutation_check)
