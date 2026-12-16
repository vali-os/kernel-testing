"""Check deviced's owner of the HDMI resets and clock gates of the dvp block."""
import argparse
import os
from pathlib import Path
import shutil
import signal
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
FIRMWARE = ROOT / "boot/rpi/firmware"
DVP = "services/deviced/bus/platform/owners/dvp.c"
MANAGED_NODES = "services/deviced/bus/platform/lifecycle/managed-nodes.c"

# Each case is a bundled tree and the changes made to a copy of it with
# fdtput. "enable" sets the status of the named symbols to "okay". "parents"
# sets the "clocks" of the dvp node: each entry is a symbol and the argument
# cells that follow its handle.
CASES = (
    ("pi4-stock", "bcm2711-rpi-4-b", (), None),
    ("pi4", "bcm2711-rpi-4-b", ("dvp", "hdmi0", "hdmi1"), None),
    ("pi4-firmware-parent", "bcm2711-rpi-4-b", ("dvp", "hdmi0", "hdmi1"), (("firmware_clocks", 13),)),
    ("pi4-two-parents", "bcm2711-rpi-4-b", ("dvp", "hdmi0", "hdmi1"), (("clk_108MHz",), ("clk_27MHz",))),
    ("cm5-stock", "bcm2712-rpi-cm5-cm5io", (), None),
    ("cm5", "bcm2712-rpi-cm5-cm5io", ("dvp", "hdmi0", "hdmi1"), None),
)

# Each mutation must make an assertion in dvp_owner_test.c fail. The path is
# relative to the repository root. A mutation may change several places.
MUTATIONS = (
    ("reset register offset", DVP,
     (("#define __DVP_RESET_REGISTER 0x04U", "#define __DVP_RESET_REGISTER 0x08U"),)),
    ("gate register offset", DVP,
     (("#define __DVP_GATE_REGISTER 0x08U", "#define __DVP_GATE_REGISTER 0x04U"),)),
    ("clock 0 gate bit", DVP,
     (("#define __DVP_GATE_CLOCK0_BIT 3U", "#define __DVP_GATE_CLOCK0_BIT 2U"),)),
    ("clock 1 gate bit", DVP,
     (("#define __DVP_GATE_CLOCK1_BIT 4U", "#define __DVP_GATE_CLOCK1_BIT 5U"),)),
    ("too few resets", DVP,
     (("#define __DVP_RESET_COUNT 6U", "#define __DVP_RESET_COUNT 5U"),)),
    ("too many resets", DVP,
     (("#define __DVP_RESET_COUNT 6U", "#define __DVP_RESET_COUNT 7U"),)),
    ("too many clocks", DVP,
     (("#define __DVP_CLOCK_COUNT 2U", "#define __DVP_CLOCK_COUNT 3U"),)),
    ("range length not checked", DVP,
     (("#define __DVP_MINIMUM_LENGTH (__DVP_GATE_REGISTER + 4U)",
       "#define __DVP_MINIMUM_LENGTH (__DVP_GATE_REGISTER + 0x0cU)"),)),
    ("run does not clear the bit", DVP,
     (("        value &= ~(1U << lineSwitch->Bit);", "        (void)0;"),)),
    ("stop does not set the bit", DVP,
     (("        value |= 1U << lineSwitch->Bit;", "        (void)0;"),)),
    ("polarity inverted", DVP,
     (("    if (direction == __DvpDirectionRun) {\n        value &= ~(1U << lineSwitch->Bit);",
       "    if (direction != __DvpDirectionRun) {\n        value &= ~(1U << lineSwitch->Bit);"),)),
    ("other bits dropped", DVP,
     (("    value = (uint32_t)DeviceIoRead(&block->Io, lineSwitch->Register, sizeof(uint32_t));",
       "    value = (uint32_t)DeviceIoRead(&block->Io, lineSwitch->Register, sizeof(uint32_t)) & 0x3fU;"),)),
    ("write dropped", DVP,
     (("    status = DeviceIoWrite(&block->Io, lineSwitch->Register, value, sizeof(uint32_t));",
       "    (void)value;\n    status = OS_EOK;"),)),
    ("failed write ignored", DVP,
     (("              direction == __DvpDirectionRun ? \"on\" : \"off\", lineSwitch->Register, status);\n"
       "        return status;",
       "              direction == __DvpDirectionRun ? \"on\" : \"off\", lineSwitch->Register, status);\n"
       "        return OS_EOK;"),)),
    ("every acquire switches", DVP,
     (("    if (lineSwitch->Users == 0) {\n        status = __DvpMap(block);",
       "    if (1) {\n        status = __DvpMap(block);"),)),
    ("every release switches", DVP,
     (("    if (lineSwitch->Users == 1) {", "    if (1) {"),)),
    ("users not counted down", DVP,
     (("    lineSwitch->Users--;", "    (void)0;"),)),
    ("release without users allowed", DVP,
     (("    if (lineSwitch->Users == 0) {\n        ERROR(\"__DvpRelease:",
       "    if (0) {\n        ERROR(\"__DvpRelease:"),)),
    ("foreign token allowed", DVP,
     (("    lineSwitch = __DvpToken(block, token);\n    if (lineSwitch == NULL) {\n        ERROR(\"__DvpRelease:",
       "    lineSwitch = token;\n    if (lineSwitch == NULL) {\n        ERROR(\"__DvpRelease:"),)),
    ("cell count not checked", DVP,
     (("    if (dependency->ArgumentCount != 1) {\n        return NULL;", "    if (0) {\n        return NULL;"),)),
    ("refused selector not logged", DVP,
     (("        __DvpLogRefused(block, dependency);\n", ""),)),
    ("registers mapped at registration", DVP,
     (("    __DvpSwitchesInitialize(block);\n", "    __DvpSwitchesInitialize(block);\n    (void)__DvpMap(block);\n"),)),
    ("parent not checked", DVP,
     (("number < __DVP_CLOCK_COUNT &&\n        block->Parent == PlatformDvpParentFixed) {",
       "number < __DVP_CLOCK_COUNT) {"),)),
    ("second parent allowed", DVP,
     (("    if (offset != length) {", "    if (0) {"),)),
    ("non-fixed parent allowed", DVP,
     (("    status = FdtFixedClockRate(&parent.View, &rate);\n    if (status != OS_EOK) {",
       "    status = FdtFixedClockRate(&parent.View, &rate);\n    if (status != OS_EOK && 0) {"),)),
    ("rate not from the parent", DVP,
     (("    *rate = block->ParentRate;", "    *rate = 0;"),)),
    ("rate of a reset allowed", DVP,
     (("    if (lineSwitch == NULL || lineSwitch->Kind != PlatformDvpSwitchGate) {",
       "    if (lineSwitch == NULL) {"),)),
    ("owner removed while in use", DVP,
     (("        if (DmDependencyUsers(block->Node) != 0) {", "        if (0) {"),)),
    ("registers not unmapped", DVP,
     (("        status = __DvpUnmap(block);", "        status = OS_EOK;"),)),
    ("disabled node gets an owner", DVP,
     (("    if (walk->Status != OS_EOK || depth == 0 || node->Disabled || node->ParentDisabled ||",
       "    if (walk->Status != OS_EOK || depth == 0 || node->ParentDisabled ||"),)),
    ("dvp node given to drivers", MANAGED_NODES,
     (("    \"brcm,brcm2711-dvp\",\n", ""),)),
)


def host_flags():
    flags = [os.environ.get("CC", "clang"), "-std=c11", "-fms-extensions", "-DKERNELAPI=", "-DKERNELABI=",
             "-DSERVICEAPI=static inline", "-DSERVICEABI=", "-D__time64_t=int64_t", "-DVALI",
             "-Wall", "-Wextra", "-Werror", "-Wno-macro-redefined", "-Wno-unused-function",
             "-Wno-unused-parameter", "-Wno-unused-command-line-argument",
             "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g"]
    # The host's C library comes first, so assert() and stdio are the
    # host's. The Vali C library only fills in what the host lacks.
    for include in ("testing/include", "kernel/include", "boot/include", "librt/libos/include",
                    "librt/libfdt/include", "librt/libddk/include", "librt/libds/include",
                    "librt/libgracht/include", "librt/libacpi/source/include",
                    "services/deviced", "services/deviced/include"):
        flags += ["-I", str(ROOT / include)]
    flags += ["-idirafter", str(ROOT / "librt/libc/include")]
    return flags


def symbol(tree, name):
    return subprocess.run(["fdtget", "-t", "s", str(tree), "/__symbols__", name], check=True,
                          capture_output=True, text=True).stdout.strip()


def phandle(tree, name):
    value = subprocess.run(["fdtget", "-t", "u", str(tree), symbol(tree, name), "phandle"], check=True,
                           capture_output=True, text=True).stdout.strip()
    return int(value)


def prepare_trees(output):
    trees = {}
    for name, base, enable, parents in CASES:
        tree = output / (name + ".dtb")
        shutil.copyfile(FIRMWARE / (base + ".dtb"), tree)
        for node in enable:
            subprocess.run(["fdtput", "-t", "s", str(tree), symbol(tree, node), "status", "okay"], check=True)
        if parents is not None:
            cells = []
            for entry in parents:
                cells += [str(phandle(tree, entry[0]))] + [str(cell) for cell in entry[1:]]
            subprocess.run(["fdtput", "-t", "u", str(tree), symbol(tree, "dvp"), "clocks"] + cells, check=True)
        trees[name] = tree
    return trees


def run_test(flags, sources, binary, trees, environment):
    command = flags + [f"-D{name}=\"{path}\"" for name, path in sources.items()]
    subprocess.run(command + [str(ROOT / "testing/dvp_owner_test.c"), str(ROOT / "librt/libfdt/parser.c"),
                              "-o", str(binary)], check=True)
    results = []
    for name, _, _, _ in CASES:
        results.append(subprocess.run([str(binary), str(trees[name]), name], capture_output=True,
                                      env=environment, timeout=120))
        if results[-1].returncode != 0:
            break
    return results


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-dvp-owner-") as directory:
        output = Path(directory)
        environment = dict(os.environ)
        environment["ASAN_OPTIONS"] = environment.get("ASAN_OPTIONS", "") + ":detect_leaks=0"
        flags = host_flags()
        trees = prepare_trees(output)

        for completed in run_test(flags, {}, output / "dvp", trees, environment):
            print(completed.stdout.decode(), end="", flush=True)
            if completed.returncode != 0:
                raise AssertionError("dvp owner test failed: " + completed.stderr.decode())
        if not args.mutation_check:
            return

        for name, file_name, replacements in MUTATIONS:
            content = (ROOT / file_name).read_text()
            for before, after in replacements:
                assert content.count(before) == 1, (name, before)
                content = content.replace(before, after)
            mutant = output / ("mutant-" + Path(file_name).name)
            mutant.write_text(content)
            key = "DVP_SOURCE" if file_name == DVP else "MANAGED_NODES_SOURCE"
            results = run_test(flags, {key: str(mutant)}, output / "mutant", trees, environment)
            failed = results[-1]
            # A sanitizer crash or an arbitrary nonzero exit is not evidence
            # that a regression assertion detected the changed behavior.
            sanitizer_fault = b"AddressSanitizer" in failed.stderr or b"runtime error:" in failed.stderr
            if failed.returncode != -signal.SIGABRT or b"Assertion" not in failed.stderr or sanitizer_fault:
                raise AssertionError(f"Mutation did not fail an assertion: {name}: {failed.stderr.decode()[-2000:]}")
            print("dvp owner mutation rejected:", name, flush=True)


if __name__ == "__main__":
    main()
