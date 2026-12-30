"""Exercise powerd's system shutdown against its production sources.

The test builds testing/powerd_shutdown_test.c, which includes
services/powerd/shutdown.c and services/powerd/main.c. With --mutation-check,
each mutation below is applied to a copy of one source and must make the test
fail at a check.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]

SHUTDOWN = "services/powerd/shutdown.c"
MAIN = "services/powerd/main.c"

# name, source, macro that selects the source, text, replacement
MUTATIONS = (
    ("unknown kind accepted", SHUTDOWN, "SHUTDOWN_SOURCE",
     "    if (powerKind == 0) {", "    if (0) {"),
    ("reboot sent as power-off", SHUTDOWN, "SHUTDOWN_SOURCE",
     "        case SYS_SHUTDOWN_KIND_REBOOT:    return OSSYSTEMPOWER_REBOOT;",
     "        case SYS_SHUTDOWN_KIND_REBOOT:    return OSSYSTEMPOWER_OFF;"),
    ("deviced always gets a reboot", SHUTDOWN, "SHUTDOWN_SOURCE",
     "    oserr = __ShutdownDeviced(powerKind);", "    oserr = __ShutdownDeviced(OSSYSTEMPOWER_REBOOT);"),
    ("second request runs too", SHUTDOWN, "SHUTDOWN_SOURCE",
     "    if (g_shutdownState == PowerShutdownRunning) {", "    if (0) {"),
    ("state kept after a refused power call", SHUTDOWN, "SHUTDOWN_SOURCE",
     "    g_shutdownState = PowerShutdownIdle;\n    usched_mtx_unlock(&g_shutdownLock);\n    return oserr;",
     "    usched_mtx_unlock(&g_shutdownLock);\n    return oserr;"),
    ("filed skipped", SHUTDOWN, "SHUTDOWN_SOURCE",
     "    oserr = __ShutdownFiled();", "    oserr = OS_EOK;"),
    ("deviced before filed", SHUTDOWN, "SHUTDOWN_SOURCE",
     "    oserr = __ShutdownFiled();", "    oserr = __ShutdownDeviced(powerKind);\n    oserr = __ShutdownFiled();"),
    ("shutdown stops after a failed filed step", SHUTDOWN, "SHUTDOWN_SOURCE",
     "        WARNING(\"powerd: filed did not unmount every filesystem: %u, going on\", oserr);",
     "        WARNING(\"powerd: filed did not unmount every filesystem: %u, going on\", oserr);\n        return oserr;"),
    ("shutdown stops after a failed deviced step", SHUTDOWN, "SHUTDOWN_SOURCE",
     "        WARNING(\"powerd: deviced did not stop every driver: %u, going on\", oserr);",
     "        WARNING(\"powerd: deviced did not stop every driver: %u, going on\", oserr);\n        return oserr;"),
    ("deviced waited for with the filed limit", SHUTDOWN, "SHUTDOWN_SOURCE",
     "\"deviced shutdown\", POWERD_DEVICED_LIMIT_MS", "\"deviced shutdown\", POWERD_FILED_LIMIT_MS"),
    ("filed limit of 6 s", SHUTDOWN, "SHUTDOWN_SOURCE",
     "#include \"shutdown.h\"\n",
     "#include \"shutdown.h\"\n#undef POWERD_FILED_LIMIT_MS\n#define POWERD_FILED_LIMIT_MS 6000\n"),
    ("unsent request waited for", SHUTDOWN, "SHUTDOWN_SOURCE",
     "    if (sent != 0) {", "    if (0) {"),
    ("undecodable filed answer accepted", SHUTDOWN, "SHUTDOWN_SOURCE",
     "    if (status != 0) {\n        ERROR(\"powerd: the answer of filed", "    if (0) {\n        ERROR(\"powerd: the answer of filed"),
    ("filed answer ignored", SHUTDOWN, "SHUTDOWN_SOURCE",
     "        return OS_EPROTOCOL;\n    }\n    return result;\n}\n\n// Step 2",
     "        return OS_EPROTOCOL;\n    }\n    return OS_EOK;\n}\n\n// Step 2"),
    ("request answered with success", MAIN, "MAIN_SOURCE",
     "    status = sys_power_shutdown_response(message, oserr);",
     "    status = sys_power_shutdown_response(message, OS_EOK);"),
    ("caller principal not logged", MAIN, "MAIN_SOURCE",
     "        principal = message->security.principal;", "        principal = 0;"),
)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-powerd-") as directory:
        output = Path(directory)
        for service in ("power", "file", "device"):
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
            "librt/libds/include", "librt/libgracht/include", "services/powerd")]
        source = str(ROOT / "testing/powerd_shutdown_test.c")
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
