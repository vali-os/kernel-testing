"""Exercise powerd's battery and AC adapter registry and RPC handlers.

The test builds testing/powerd_supply_test.c, which includes
services/powerd/supply.c and services/powerd/main.c. With --mutation-check,
each mutation below is applied to a copy of one source and must make the test
fail at a check.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]

SUPPLY = "services/powerd/supply.c"
MAIN = "services/powerd/main.c"

MUTATIONS = (
    ("battery capability check bypassed", MAIN, "MAIN_SOURCE",
     "    if (!ServiceCallerHasCapabilities(&message->security, CAPABILITY_FIRMWARE_ACCESS)) {\n"
     "        WARNING(\"powerd: refused report_battery from caller without FIRMWARE_ACCESS\");",
     "    if (0) {\n"
     "        WARNING(\"powerd: refused report_battery from caller without FIRMWARE_ACCESS\");"),
    ("ac adapter capability check bypassed", MAIN, "MAIN_SOURCE",
     "    if (!ServiceCallerHasCapabilities(&message->security, CAPABILITY_FIRMWARE_ACCESS)) {\n"
     "        WARNING(\"powerd: refused report_ac_adapter from caller without FIRMWARE_ACCESS\");",
     "    if (0) {\n"
     "        WARNING(\"powerd: refused report_ac_adapter from caller without FIRMWARE_ACCESS\");"),
    ("battery broadcast dropped", MAIN, "MAIN_SOURCE",
     "        status = sys_power_event_battery_changed_all(g_powerServer, &snapshot);",
     "        status = 0;"),
    ("ac adapter broadcast dropped", MAIN, "MAIN_SOURCE",
     "        status = sys_power_event_ac_adapter_changed_all(g_powerServer, &snapshot);",
     "        status = 0;"),
    ("battery upsert allocates new id", SUPPLY, "SUPPLY_SOURCE",
     "            if (!strcmp(g_batteries[i].Strings.Name, info->name)) {",
     "            if (0) {"),
    ("ac adapter upsert allocates new id", SUPPLY, "SUPPLY_SOURCE",
     "            if (!strcmp(g_acAdapters[i].Strings.Name, info->name)) {",
     "            if (0) {"),
    ("empty battery name accepted", SUPPLY, "SUPPLY_SOURCE",
     "    if (nameLength == 0 || nameLength >= POWERD_MAX_SUPPLY_NAME) {\n        return 0;\n    }\n\n"
     "    if (info->presence != SYS_BATTERY_PRESENCE_ABSENT &&",
     "    if (nameLength >= POWERD_MAX_SUPPLY_NAME) {\n        return 0;\n    }\n\n"
     "    if (info->presence != SYS_BATTERY_PRESENCE_ABSENT &&"),
    ("invalid battery presence accepted", SUPPLY, "SUPPLY_SOURCE",
     "    if (info->presence != SYS_BATTERY_PRESENCE_ABSENT &&\n"
     "        info->presence != SYS_BATTERY_PRESENCE_PRESENT) {",
     "    if (0) {"),
    ("invalid battery unit accepted", SUPPLY, "SUPPLY_SOURCE",
     "    if (info->unit != SYS_BATTERY_UNIT_MWH &&\n"
     "        info->unit != SYS_BATTERY_UNIT_MAH) {",
     "    if (0) {"),
    ("invalid ac adapter state accepted", SUPPLY, "SUPPLY_SOURCE",
     "    if (info->state != SYS_AC_ADAPTER_STATE_OFFLINE &&\n"
     "        info->state != SYS_AC_ADAPTER_STATE_ONLINE &&\n"
     "        info->state != SYS_AC_ADAPTER_STATE_UNKNOWN) {",
     "    if (0) {"),
    ("battery pagination ignores after", SUPPLY, "SUPPLY_SOURCE",
     "        if (g_batteries[i].State != PowerSupplySlotActive || g_batteries[i].Info.id <= after) {",
     "        if (g_batteries[i].State != PowerSupplySlotActive || g_batteries[i].Info.id < after) {"),
    ("ac adapter pagination ignores after", SUPPLY, "SUPPLY_SOURCE",
     "        if (g_acAdapters[i].State != PowerSupplySlotActive || g_acAdapters[i].Info.id <= after) {",
     "        if (g_acAdapters[i].State != PowerSupplySlotActive || g_acAdapters[i].Info.id < after) {"),
)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-powerd-supply-") as directory:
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
        source = str(ROOT / "testing/powerd_supply_test.c")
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
