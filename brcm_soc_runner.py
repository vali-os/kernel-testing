"""The build and run steps that the host tests of the brcm-soc module share
(brcm_soc_dvp_test.py, brcm_soc_pm_test.py): the generated contracts, the
host flags, the header check, the build of every module source with the Vali
compiler, one run of a test file, and the mutation pass."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
MODULE = ROOT / "modules/platform/brcm-soc"
COMMON = ROOT / "librt/libddk/platform"
TEST_SOURCES = ("dvp.c", "gio.c", "pm.c")
TARGET_SOURCES = TEST_SOURCES + ("device.c",)
# The shared host, the module and the adapters of the contracts the module
# serves, linked from the copy next to the module.
COMMON_SOURCES = ("controller-host.c", "controller-module.c", "contract-clock.c", "contract-gpio.c",
                  "contract-power-domain.c", "contract-reset.c")
HEADERS = ("dvp.h", "gio.h", "pm.h")
CONTRACTS = ("driver", "clock", "gpio", "power_domain", "reset")
CHECK_EXIT = 1
SANITIZER_EXIT = 86


def generate_protocols(output):
    for contract in CONTRACTS:
        subprocess.run(["python3", str(ROOT / "librt/libgracht/generator/parser.py"),
                        "--service", str(ROOT / "protocols/contracts" / (contract + ".gr")),
                        "--out", str(output), "--lang-c", "--server"], check=True, stdout=subprocess.DEVNULL)


def host_flags(output, module_root):
    flags = [os.environ.get("CC", "clang"), "-std=gnu11", "-DVALI", "-DTESTING",
             "-DSERVICEAPI=static inline", "-DSERVICEABI=", "-fms-extensions",
             "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-Wno-sign-compare",
             "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g",
             "-I" + str(output), "-I" + str(module_root), "-I" + str(COMMON / "include" if module_root == MODULE else module_root.parent / "common/include")]
    flags += ["-I" + str(ROOT / path) for path in
              ("testing/include", "librt/libos/include", "librt/libddk/system/include",
               "librt/libds/include", "librt/libgracht/include")]
    flags += ["-idirafter", str(ROOT / "librt/libc/include")]
    return flags


def check_headers(output):
    flags = host_flags(output, MODULE)
    for header in HEADERS:
        probe = output / "header_probe.c"
        include = '#include "' + str(MODULE / header) + '"\n'
        probe.write_text(include + include + "int main(void) { return 0; }\n")
        subprocess.run(flags + ["-fsyntax-only", str(probe)], check=True)
        print("Header compiles alone and twice:", header, flush=True)


def cross_compile(output):
    compiler = os.environ.get("VALI_CLANG", "/usr/local/valicc/bin/clang")
    if not Path(compiler).exists():
        print("Vali compiler not found, cross-compilation skipped:", compiler, flush=True)
        return
    includes = ["-I" + str(output), "-I" + str(MODULE), "-I" + str(COMMON / "include")]
    includes += ["-I" + str(ROOT / path) for path in (
        "librt/libc/include", "librt/libos/include", "librt/libddk/system/include",
        "librt/libds/include", "librt/libgracht/include")]
    for arch in ("i386", "amd64", "aarch64"):
        target_flags = [compiler, "--target=" + arch + "-uml-vali", "-std=gnu11",
                        "-fms-extensions", "-ffreestanding", "-nostdlibinc", "-O2",
                        "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-Wno-sign-compare"]
        if arch == "aarch64":
            target_flags += ["-march=armv8-a", "-mno-outline-atomics"]
        for source in TARGET_SOURCES:
            subprocess.run(target_flags + includes + ["-c", str(MODULE / source),
                           "-o", str(output / "target.o")], check=True)
        print("brcm-soc production compilation:", arch, "passed", flush=True)


def run_test(output, module_root, test_file, binary, environment):
    flags = host_flags(output, module_root)
    flags.append('-DBRCM_SOC_DEVICE_SOURCE="' + str(module_root / "device.c") + '"')
    sources = [str(module_root / source) for source in TEST_SOURCES]
    sources += [str((COMMON if module_root == MODULE else module_root.parent / "common") / source) for source in COMMON_SOURCES]
    sources += [str(ROOT / "testing" / test_file),
                str(ROOT / "librt/libds/list.c"),
                str(ROOT / "librt/libddk/system/devices/firmware-node.c")]
    subprocess.run(flags + sources + ["-o", str(binary)], check=True)
    return subprocess.run([str(binary)], capture_output=True, env=environment, timeout=60)


def run(description, test_file, label, mutations, mutation_check):
    """Builds and runs test_file, then each mutation when mutation_check is
    set. label names the test in the output."""
    with tempfile.TemporaryDirectory(prefix="vali-brcm-soc-") as directory:
        output = Path(directory)
        binary = output / "brcm_soc_test"
        environment = dict(os.environ)
        sanitizer = f":exitcode={SANITIZER_EXIT}:halt_on_error=1"
        environment["ASAN_OPTIONS"] = environment.get("ASAN_OPTIONS", "") + ":detect_leaks=1" + sanitizer
        environment["UBSAN_OPTIONS"] = environment.get("UBSAN_OPTIONS", "") + ":print_stacktrace=1" + sanitizer

        generate_protocols(output)
        check_headers(output)
        completed = run_test(output, MODULE, test_file, binary, environment)
        print(completed.stdout.decode(), end="", flush=True)
        if completed.returncode != 0:
            raise AssertionError(description + " failed: " + completed.stderr.decode())
        cross_compile(output)
        if not mutation_check:
            return

        for name, file_name, before, after in mutations:
            mutant_root = output / "mutant"
            if mutant_root.exists():
                shutil.rmtree(mutant_root)
            # The shared host is copied next to the module, so a mutation
            # may name "../common/controller-host.c".
            shutil.copytree(MODULE, mutant_root / MODULE.name)
            shutil.copytree(COMMON, mutant_root / "common")
            target = mutant_root / MODULE.name / file_name
            original = target.read_text()
            assert original.count(before) == 1, name
            target.write_text(original.replace(before, after))
            try:
                completed = run_test(output, mutant_root / MODULE.name, test_file, binary, environment)
            except subprocess.TimeoutExpired:
                raise AssertionError(f"Mutation hung instead of failing a CHECK: {name}")
            stderr = completed.stderr
            sanitizer_fault = b"AddressSanitizer" in stderr or b"runtime error:" in stderr or \
                b"LeakSanitizer" in stderr
            if completed.returncode != CHECK_EXIT or b"CHECK failed" not in completed.stdout or sanitizer_fault:
                raise AssertionError(f"Mutation did not fail a CHECK: {name}: exit {completed.returncode}: "
                                     f"{completed.stdout.decode()[-400:]} {stderr.decode()[-400:]}")
            print(label + " mutation rejected:", name, "|",
                  completed.stdout.decode().strip().splitlines()[-1], flush=True)
        print(label + " mutations rejected:", len(mutations), flush=True)
