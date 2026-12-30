"""Exercise the driver contract's stop and remove_device requests in the module
runtime.

The test builds testing/module_stop_test.c, which includes
librt/libcrt/module.c and librt/libcrt/module-dev.c. With --mutation-check,
each mutation below is applied to a copy of one source and must make the test
fail at a check.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]

MODULE = "librt/libcrt/module.c"
MODULE_STOP = "librt/libcrt/module-dev.c"

# name, source, macro that selects the source, text, replacement
MUTATIONS = (
    ("OnUnload runs twice", MODULE, "MODULE_SOURCE",
     "    if (!atomic_compare_exchange_strong(&g_moduleState, &expected, __MODULE_STOPPING)) {",
     "    if (0) {"),
    ("never marked stopped", MODULE, "MODULE_SOURCE",
     "    atomic_store(&g_moduleState, __MODULE_STOPPED);\n", ""),
    ("marked stopped before OnUnload ends", MODULE, "MODULE_SOURCE",
     "    OnUnload();\n    atomic_store(&g_moduleState, __MODULE_STOPPED);",
     "    atomic_store(&g_moduleState, __MODULE_STOPPED);\n    OnUnload();"),
    ("stopping reported as stopped", MODULE, "MODULE_SOURCE",
     "        if (expected == __MODULE_STOPPING) {", "        if (0) {"),
    ("loop goes on after the stop", MODULE, "MODULE_SOURCE",
     "            if (__ModuleStopped()) {", "            if (0) {"),
    ("exit runs OnUnload directly", MODULE, "MODULE_SOURCE",
     "    if (atexit(__ModuleUnloadAtExit) != 0) {", "    if (atexit(OnUnload) != 0) {"),
    ("quick_exit runs OnUnload directly", MODULE, "MODULE_SOURCE",
     "    if (at_quick_exit(__ModuleUnloadAtExit) != 0) {", "    if (at_quick_exit(OnUnload) != 0) {"),
    ("no answer", MODULE_STOP, "MODULE_STOP_SOURCE",
     "    status = ctt_driver_stop_response(message, oserr);", "    status = 0;"),
    ("answer is always OS_EOK", MODULE_STOP, "MODULE_STOP_SOURCE",
     "    status = ctt_driver_stop_response(message, oserr);",
     "    status = ctt_driver_stop_response(message, OS_EOK);"),
    ("unknown reason handed to the driver", MODULE_STOP, "MODULE_STOP_SOURCE",
     "    if (reason > DeviceRemoveLeaving) {", "    if (0) {"),
    ("last reason refused", MODULE_STOP, "MODULE_STOP_SOURCE",
     "    if (reason > DeviceRemoveLeaving) {", "    if (reason >= DeviceRemoveLeaving) {"),
    ("removal without its reason", MODULE_STOP, "MODULE_STOP_SOURCE",
     "OnDeviceRemove(deviceId, (enum DeviceRemoveReason)reason);", "OnDeviceRemove(deviceId, DeviceRemoveGone);"),
    ("result of the removal not sent", MODULE_STOP, "MODULE_STOP_SOURCE",
     "    status = ctt_driver_remove_device_response(message, oserr);",
     "    status = ctt_driver_remove_device_response(message, OS_EOK);"),
    ("removal not answered", MODULE_STOP, "MODULE_STOP_SOURCE",
     "    status = ctt_driver_remove_device_response(message, oserr);", "    status = 0;"),
)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-module-stop-") as directory:
        output = Path(directory)
        for service in ("device", "contracts/driver"):
            subprocess.run(["python3", str(ROOT / "librt/libgracht/generator/parser.py"),
                            "--service", str(ROOT / "protocols" / (service + ".gr")),
                            "--out", directory, "--lang-c", "--client", "--server"], check=True)
        flags = [os.environ.get("CC", "clang"), "-std=c11", "-fms-extensions",
                 "-DKERNELAPI=", "-DKERNELABI=", "-DSERVICEAPI=static inline", "-DSERVICEABI=",
                 "-D__time64_t=int64_t", "-DNDEBUG", "-DVALI", "-DMOLLENOS",
                 "-Wno-macro-redefined", "-ffunction-sections", "-fdata-sections",
                 "-Wl,--gc-sections", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                 "-g", "-I" + directory]
        flags += ["-I" + str(ROOT / path) for path in (
            "librt/libc/include", "librt/libos/include", "librt/libddk/system/include",
            "librt/libds/include", "librt/libgracht/include")]
        source = str(ROOT / "testing/module_stop_test.c")
        environment = dict(os.environ)
        environment["ASAN_OPTIONS"] = environment.get("ASAN_OPTIONS", "") + ":detect_leaks=0"
        binary = output / "test"
        subprocess.run(flags + [source, "-o", str(binary)], check=True)
        subprocess.run([str(binary)], check=True, env=environment, timeout=60)

        if args.mutation_check:
            for name, path, macro, before, after in MUTATIONS:
                original = (ROOT / path).read_text()
                if original.count(before) != 1:
                    raise AssertionError(f"mutation text is not found exactly once: {name}")
                mutant = output / "mutant.c"
                mutant.write_text(original.replace(before, after))
                subprocess.run(flags + ["-I" + str((ROOT / path).parent), f'-D{macro}="{mutant}"',
                                        source, "-o", str(binary)], check=True)
                result = subprocess.run([str(binary)], capture_output=True, env=environment, timeout=60)
                if result.returncode != 1 or b"line " not in result.stdout:
                    raise AssertionError(f"Mutation was not rejected by a check: {name}: {result}")
                print("mutation rejected:", name)
            print(f"{len(MUTATIONS)} mutations rejected")


if __name__ == "__main__":
    main()
