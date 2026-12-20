"""Check the shared platform controller host (modules/platform/common):
setup and teardown order, ServiceLock discipline, protocol deduplication and
bounds, partial setup rollback, resumable teardown failures, ReleaseAll, and
driver protocol registration on a POSIX host with ASan/UBSan."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
COMMON = ROOT / "modules/platform/common"
HEADERS = ("controller-host.h",)
CHECK_EXIT = 1
SANITIZER_EXIT = 86

MUTATIONS = (
    ("duplicate registration not rejected", "controller-host.c",
     "    if (__FindDevice(host, deviceId) != NULL) {",
     "    if (false) {"),
    ("range count above maximum accepted", "controller-host.c",
     "    if (device->RangeCount > PLATFORM_CONTROLLER_MAX_RANGES) {",
     "    if (false) {"),
    ("protocol registered twice", "controller-host.c",
     "        if (host->RegisteredProtocols[i] == protocol) {",
     "        if (false) {"),
    ("protocol table limit off by one", "controller-host.c",
     "    if (host->RegisteredProtocolCount >= PLATFORM_CONTROLLER_MAX_PROTOCOLS) {",
     "    if (host->RegisteredProtocolCount >= PLATFORM_CONTROLLER_MAX_PROTOCOLS - 1) {"),
    ("device does not serve while enable runs", "controller-host.c",
     "    __SetServe(host, device, PlatformControllerServeOn);",
     "    __SetServe(host, device, PlatformControllerServeOff);"),
    ("busy controller disable ignored", "controller-host.c",
     "        if (oserr != OS_EOK && oserr != OS_ENOENT) {",
     "        if (false) {"),
    ("OS_ENOENT disable treated as failure", "controller-host.c",
     "        if (oserr != OS_EOK && oserr != OS_ENOENT) {",
     "        if (oserr != OS_EOK) {"),
    ("restore hook skipped on teardown", "controller-host.c",
     "    if (host->Operations.Restore != NULL) {",
     "    if (false) {"),
    ("ranges released forward instead of reverse", "controller-host.c",
     "        oserr = DeviceIoRelease(&device->Ranges[device->RangesAcquired - 1]);",
     "        oserr = DeviceIoRelease(&device->Ranges[0]);"),
    ("failed range release decrements counter", "controller-host.c",
     "            ERROR(\"%s %u: releasing register range %u failed: %u\",\n"
     "                  host->LogTag, device->DeviceId, device->RangesAcquired - 1, oserr);\n"
     "            return oserr;",
     "            ERROR(\"%s %u: releasing register range %u failed: %u\",\n"
     "                  host->LogTag, device->DeviceId, device->RangesAcquired - 1, oserr);\n"
     "            device->RangesAcquired--;\n"
     "            return oserr;"),
    ("DeviceStop skipped on teardown", "controller-host.c",
     "    if (device->Stage == PlatformControllerStagePrepared) {",
     "    if (false) {"),
    ("LockServing ignores serve state", "controller-host.c",
     "    if (device == NULL || device->Serve != PlatformControllerServeOn) {",
     "    if (device == NULL) {"),
    ("driver protocol failure returned as OS_EOK", "controller-host.c",
     "        return OS_EUNKNOWN;\n    }\n    return OS_EOK;\n}",
     "        return OS_EOK;\n    }\n    return OS_EOK;\n}"),
    ("ControllerKinds zero still enables controller", "controller-host.c",
     "    if (device->ControllerKinds != 0) {",
     "    if (true) {"),
)


def host_flags(common_root):
    flags = [os.environ.get("CC", "clang"), "-std=gnu11", "-DVALI", "-DTESTING",
             "-DSERVICEAPI=static inline", "-DSERVICEABI=",
             "-fms-extensions", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
             "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g",
             "-I" + str(common_root)]
    flags += ["-I" + str(ROOT / path) for path in
              ("testing/include", "librt/libos/include", "librt/libddk/include",
               "librt/libds/include", "librt/libgracht/include")]
    flags += ["-idirafter", str(ROOT / "librt/libc/include")]
    return flags


def check_headers(output):
    flags = host_flags(COMMON)
    for header in HEADERS:
        probe = output / "header_probe.c"
        include = '#include "' + str(COMMON / header) + '"\n'
        probe.write_text(include + include + "int main(void) { return 0; }\n")
        subprocess.run(flags + ["-fsyntax-only", str(probe)], check=True)
        print("Header compiles alone and twice:", header, flush=True)


def cross_compile(output):
    compiler = os.environ.get("VALI_CLANG", "/usr/local/valicc/bin/clang")
    if not Path(compiler).exists():
        print("Vali compiler not found, cross-compilation skipped:", compiler, flush=True)
        return
    includes = ["-I" + str(COMMON)]
    includes += ["-I" + str(ROOT / path) for path in (
        "librt/libc/include", "librt/libos/include", "librt/libddk/include",
        "librt/libds/include", "librt/libgracht/include")]
    for arch in ("i386", "amd64", "aarch64"):
        target_flags = [compiler, "--target=" + arch + "-uml-vali", "-std=gnu11",
                        "-fms-extensions", "-ffreestanding", "-nostdlibinc", "-O2",
                        "-Wall", "-Wextra", "-Werror", "-Wno-unused-function"]
        if arch == "aarch64":
            target_flags += ["-march=armv8-a", "-mno-outline-atomics"]
        subprocess.run(target_flags + includes + ["-c", str(COMMON / "controller-host.c"),
                       "-o", str(output / "target.o")], check=True)
        print("platform-common production compilation:", arch, "passed", flush=True)


def run_test(common_root, binary, environment):
    flags = host_flags(common_root)
    sources = [str(common_root / "controller-host.c"),
               str(ROOT / "testing/platform_controller_test.c"),
               str(ROOT / "librt/libds/list.c")]
    subprocess.run(flags + sources + ["-o", str(binary)], check=True)
    return subprocess.run([str(binary)], capture_output=True, env=environment, timeout=60)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-platform-ctrl-") as directory:
        output = Path(directory)
        binary = output / "platform_controller_test"
        environment = dict(os.environ)
        sanitizer = f":exitcode={SANITIZER_EXIT}:halt_on_error=1"
        environment["ASAN_OPTIONS"] = environment.get("ASAN_OPTIONS", "") + ":detect_leaks=1" + sanitizer
        environment["UBSAN_OPTIONS"] = environment.get("UBSAN_OPTIONS", "") + ":print_stacktrace=1" + sanitizer

        check_headers(output)
        completed = run_test(COMMON, binary, environment)
        print(completed.stdout.decode(), end="", flush=True)
        if completed.returncode != 0:
            raise AssertionError("platform_controller_test failed: " + completed.stderr.decode())
        cross_compile(output)
        if not args.mutation_check:
            return

        for name, file_name, before, after in MUTATIONS:
            mutant_root = output / "mutant"
            if mutant_root.exists():
                shutil.rmtree(mutant_root)
            shutil.copytree(COMMON, mutant_root)
            target = mutant_root / file_name
            original = target.read_text()
            assert original.count(before) == 1, name
            target.write_text(original.replace(before, after))
            try:
                completed = run_test(mutant_root, binary, environment)
            except subprocess.TimeoutExpired:
                raise AssertionError(f"Mutation hung instead of failing a CHECK: {name}")
            stderr = completed.stderr
            sanitizer_fault = b"AddressSanitizer" in stderr or b"runtime error:" in stderr or \
                b"LeakSanitizer" in stderr
            if completed.returncode != CHECK_EXIT or b"CHECK failed" not in completed.stdout or sanitizer_fault:
                raise AssertionError(f"Mutation did not fail a CHECK: {name}: exit {completed.returncode}: "
                                     f"{completed.stdout.decode()[-400:]} {stderr.decode()[-400:]}")
            print("platform-common mutation rejected:", name, "|",
                  completed.stdout.decode().strip().splitlines()[-1], flush=True)
        print("platform-common mutations rejected:", len(MUTATIONS), flush=True)


if __name__ == "__main__":
    main()
