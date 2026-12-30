#!/usr/bin/env python3
"""Test the x86 device helpers X86MapDevice and X86CacheFlushRange on the host.

The production device.c is copied into a temporary tree, so a mutation never
touches the working tree. The test is built as an AMD64 program and as an
i386 program (-m32), as the accepted physical addresses depend on the build.
"""
import argparse
import os
from pathlib import Path
import shutil
import signal
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DEVICE = Path("kernel/arch/x86/memory/device.c")

ARCHITECTURES = {
    "amd64": ["-D__amd64__", '-DPRIxIN="lx"'],
    "i386": ["-m32", '-DPRIxIN="x"'],
}

# (name, path, before, after). "before" must occur exactly once. A mutant is
# rejected when at least one build stops at an assertion, and no build reports
# a sanitizer error.
MUTATIONS = (
    ("map: empty range accepted", DEVICE,
     "if (length == 0 || physical >= __PHYSICAL_ADDRESS_END ||",
     "if (physical >= __PHYSICAL_ADDRESS_END ||"),
    ("map: start past the physical addresses accepted", DEVICE,
     "if (length == 0 || physical >= __PHYSICAL_ADDRESS_END ||",
     "if (length == 0 ||"),
    ("map: end past the physical addresses accepted", DEVICE,
     "        length > __PHYSICAL_ADDRESS_END - physical) {",
     "        length > UINT64_MAX - physical) {"),
    ("map: length in pages not checked against size_t", DEVICE,
     "if ((size_t)mappedLength != mappedLength) {",
     "if (0) {"),
    ("map: last page rounded one page too far", DEVICE,
     "mappedLength = (offset + length + PAGE_SIZE - 1)",
     "mappedLength = (offset + length + PAGE_SIZE)"),
    ("map: classifier asked for the unrounded range", DEVICE,
     "ArchFirmwareClassifyMemory(base, (size_t)mappedLength, &classification)",
     "ArchFirmwareClassifyMemory(physical, (size_t)length, &classification)"),
    ("map: classifier failure ignored", DEVICE,
     "    if (status != OS_EOK) {\n        ERROR(\"X86MapDevice: checking",
     "    if (0) {\n        ERROR(\"X86MapDevice: checking"),
    ("map: firmware RAM accepted", DEVICE,
     "if (classification.Class != FirmwareMemoryClassDevice) {",
     "if (classification.Class == FirmwareMemoryClassKernelRam) {"),
    ("map: RAM accepted", DEVICE,
     "if (classification.Class != FirmwareMemoryClassDevice) {",
     "if (0) {"),
    ("map: cached mapping", DEVICE,
     ".Flags = MAPPING_COMMIT | MAPPING_NOCACHE | MAPPING_DEVICE | MAPPING_PERSISTENT,",
     ".Flags = MAPPING_COMMIT | MAPPING_DEVICE | MAPPING_PERSISTENT,"),
    ("map: pages handed to the page allocator on unmap", DEVICE,
     ".Flags = MAPPING_COMMIT | MAPPING_NOCACHE | MAPPING_DEVICE | MAPPING_PERSISTENT,",
     ".Flags = MAPPING_COMMIT | MAPPING_NOCACHE | MAPPING_DEVICE,"),
    ("map: user mapping", DEVICE,
     ".Flags = MAPPING_COMMIT | MAPPING_NOCACHE | MAPPING_DEVICE | MAPPING_PERSISTENT,",
     ".Flags = MAPPING_COMMIT | MAPPING_NOCACHE | MAPPING_DEVICE | MAPPING_PERSISTENT | MAPPING_USERSPACE,"),
    ("map: process memory", DEVICE,
     ".PlacementFlags = MAPPING_PHYSICAL_CONTIGUOUS | MAPPING_VIRTUAL_GLOBAL",
     ".PlacementFlags = MAPPING_PHYSICAL_CONTIGUOUS | MAPPING_VIRTUAL_PROCESS"),
    ("map: mapping failure ignored", DEVICE,
     "    if (status != OS_EOK) {\n        ERROR(\"X86MapDevice: mapping",
     "    if (0) {\n        ERROR(\"X86MapDevice: mapping"),
    ("map: page offset dropped", DEVICE,
     "return (uintptr_t)virtual + (uintptr_t)offset;",
     "return (uintptr_t)virtual;"),
    ("flush: zero length not skipped", DEVICE,
     "    if (length == 0) {\n        return;\n    }\n\n    // cpu.c",
     "    // cpu.c"),
    ("flush: wrapping range flushed", DEVICE,
     "if (lineSize == 0 || length - 1 > UINTPTR_MAX - start) {",
     "if (lineSize == 0) {"),
    ("flush: first line not aligned down", DEVICE,
     "firstLine = start - (start % lineSize);",
     "firstLine = start;"),
    ("flush: one byte past the range", DEVICE,
     "lastByte = start + (length - 1);",
     "lastByte = start + length;"),
    ("flush: partial last line left out", DEVICE,
     "    for (line = firstLine; ; line += lineSize) {\n"
     "        __clflush((const void*)line);\n"
     "        if (line == lastLine) {",
     "    for (line = firstLine; ; line += lineSize) {\n"
     "        if (line == lastLine) {\n"
     "            break;\n"
     "        }\n"
     "        __clflush((const void*)line);\n"
     "        if (line == lastLine) {"),
    ("flush: no fence before the flushes", DEVICE,
     "    __mfence();\n    for (line = firstLine;",
     "    for (line = firstLine;"),
    ("flush: no fence after the flushes", DEVICE,
     "    }\n    __mfence();\n}",
     "    }\n}"),
)


def prepare(output, mutation):
    target = output / DEVICE
    target.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(ROOT / DEVICE, target)
    if mutation:
        name, path, before, after = mutation
        source = (output / path).read_text()
        assert source.count(before) == 1, (name, source.count(before))
        (output / path).write_text(source.replace(before, after))


def build(output, architecture):
    flags = [os.environ.get("CC", "clang"), "-std=c11", "-DVALI", "-fms-extensions",
             "-fasm-blocks", "-DKERNELAPI=", "-DKERNELABI=", "-DSERVICEAPI=static inline",
             "-DSERVICEABI=", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
             "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g"]
    flags += ARCHITECTURES[architecture]
    for directory in ("testing/include", "kernel/include", "kernel/arch/x86/cpu/include",
                      "kernel/arch/x86/memory/include", "librt/libos/include"):
        flags += ["-I" + str(ROOT / directory)]
    for directory in ("librt/libds/include", "librt/libddk/system/include", "boot/include"):
        flags += ["-isystem", str(ROOT / directory)]
    binary = output / f"x86-device-{architecture}"
    sources = [ROOT / "testing/x86_device_test.c", output / DEVICE,
               ROOT / "kernel/arch/x86/memory/memory-map.c"]
    subprocess.run(flags + [str(path) for path in sources] +
                   ["-Wl,--wrap=ArchFirmwareClassifyMemory", "-o", str(binary)], check=True)
    return binary


def run_binary(binary, capture):
    return subprocess.run([str(binary)], timeout=120, capture_output=capture,
                          env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0"})


def host_run(output, mutation=None):
    prepare(output, mutation)
    stopped = False
    for architecture in ARCHITECTURES:
        binary = build(output, architecture)
        result = run_binary(binary, mutation is not None)
        if mutation is None:
            result.check_returncode()
            print(f"x86 device ({architecture}): passed", flush=True)
            continue
        text = result.stdout + result.stderr
        if b"AddressSanitizer" in text or b"runtime error:" in text:
            raise AssertionError(f"Mutation hit a sanitizer error: {mutation[0]} ({architecture})\n"
                                 + text.decode(errors="replace"))
        if result.returncode == -signal.SIGABRT and b"Assertion" in result.stderr:
            stopped = True
        elif result.returncode != 0:
            raise AssertionError(f"Mutation did not fail cleanly at an assertion: {mutation[0]} "
                                 f"({architecture})\n" + text.decode(errors="replace"))
    if mutation is not None and not stopped:
        raise AssertionError(f"Mutation was not detected: {mutation[0]}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-x86-device-") as temporary:
        host_run(Path(temporary) / "original")
        if args.mutation_check:
            for index, mutation in enumerate(MUTATIONS):
                host_run(Path(temporary) / f"mutation-{index}", mutation)
                print(f"Rejected mutation: {mutation[0]}", flush=True)


if __name__ == "__main__":
    main()
