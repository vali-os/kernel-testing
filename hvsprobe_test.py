"""Host test of the read-only board check of the display hardware (testing/target/hvsprobe).

Steps:

1. hvsprobe.h compiles alone and twice in a row.
2. testing/hvsprobe_test.c runs against the probe's own sources (common.c,
   iommu.c, pixelvalve.c, scaler.c), built with clang, ASan and UBSan. It
   reads synthetic register images and checks the offsets read, the
   decoding, the log lines and the walk over display lists, malformed ones
   included (no end word, an entry past the list memory, an entry of length
   0, too many entries, a start outside the memory).
3. Every source of the probe, main_vali.c included, compiles for AArch64
   with the Vali clang and -Werror, against generated driver contract
   bindings. It needs /usr/local/valicc/bin/clang or VALI_CLANG and is
   skipped without it.
4. The overlays boot/rpi/firmware/overlays/vali-display-pi4.dts and
   vali-display-pi5.dts are compiled as the build compiles them and applied
   with fdtoverlay to every Pi 4 and Pi 5 board tree the firmware ships. On
   each tree the scaler and the two HDMI pixel valves must read "okay", and
   with their old status put back the tree must be the board tree again.
   The interrupt controller of every node an overlay enables must be
   enabled too, as deviced does not publish a node whose interrupt
   controller is disabled. On the Pi 5 that is why the overlay also enables
   "disp_intr", the interrupt controller of the scaler. The Pi 4 overlay
   must fail on a Pi 5 tree.

With --mutation-check, each mutation in MUTATIONS is applied to a copy of
the sources and must make an assertion of step 2 fail.

Example:

    python3 testing/hvsprobe_test.py --mutation-check --work build/v3d-work/stage1
"""
import argparse
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
PROBE = ROOT / "testing/target/hvsprobe"
FIRMWARE = ROOT / "boot/rpi/firmware"
TEST_SOURCE = ROOT / "testing/hvsprobe_test.c"

# The sources the host test links, and the ones that must also build for Vali.
HOST_SOURCES = ("common.c", "iommu.c", "pixelvalve.c", "scaler.c")
TARGET_SOURCES = HOST_SOURCES + ("main_vali.c",)

# The overlays, the board trees each one is for, and the label of every node
# it enables.
OVERLAYS = (
    ("vali-display-pi4", ("bcm2711-rpi-4-b", "bcm2711-rpi-400", "bcm2711-rpi-cm4", "bcm2711-rpi-cm4-io",
                          "bcm2711-rpi-cm4s"),
     ("hvs", "pixelvalve2", "pixelvalve4", "dvp", "aon_intr", "hdmi0", "hdmi1", "ddc0", "ddc1")),
    ("vali-display-pi5", ("bcm2712-rpi-5-b", "bcm2712d0-rpi-5-b", "bcm2712-d-rpi-5-b", "bcm2712-rpi-500",
                          "bcm2712-rpi-cm5-cm4io", "bcm2712-rpi-cm5-cm5io", "bcm2712-rpi-cm5l-cm4io",
                          "bcm2712-rpi-cm5l-cm5io"),
     ("hvs", "disp_intr", "pixelvalve0", "pixelvalve1", "aon_intr", "hdmi0", "hdmi1", "ddc0", "ddc1")),
)

# Each mutation must make an assertion in hvsprobe_test.c fail. The file is
# relative to testing/target/hvsprobe.
MUTATIONS = (
    ("unaligned offset read", "common.c",
     "    if ((offset % sizeof(uint32_t)) != 0 || (uint64_t)offset + sizeof(uint32_t) > window->Length) {",
     "    if ((uint64_t)offset + sizeof(uint32_t) > window->Length) {"),
    ("register across the window end read", "common.c",
     "(uint64_t)offset + sizeof(uint32_t) > window->Length) {",
     "(uint64_t)offset > window->Length) {"),
    ("only the first compatible looked at", "common.c",
     "        offset = (size_t)(end - compatibles) + 1;",
     "        break;"),
    ("IOMMU offset of unknown meaning read", "iommu.c",
     "        { HVSPROBE_IOMMU_VIOLATION,    &registers->Violation },",
     "        { 0x28U,                       &registers->Violation },"),
    ("short IOMMU window read in part", "iommu.c",
     "    if (window->Length < HVSPROBE_IOMMU_WINDOW_BYTES) {",
     "    if (0) {"),
    ("address cap end one unit short", "iommu.c",
     "(registers->AddressCap & HVSPROBE_IOMMU_VALUE_MASK) + 1U)",
     "(registers->AddressCap & HVSPROBE_IOMMU_VALUE_MASK))"),
    ("fault flag and abort bit swapped", "iommu.c",
     "        __Bit(control, HVSPROBE_IOMMU_CTRL_PT_INVALID + 3U), __Bit(control, HVSPROBE_IOMMU_CTRL_PT_INVALID),",
     "        __Bit(control, HVSPROBE_IOMMU_CTRL_PT_INVALID + 2U), __Bit(control, HVSPROBE_IOMMU_CTRL_PT_INVALID),"),
    ("bypass end state read from the bypass start register", "iommu.c",
     "        __IsSet(registers->BypassEnd, HVSPROBE_IOMMU_ENABLE_BIT), registers->BypassEnd & HVSPROBE_IOMMU_VALUE_MASK,",
     "        __IsSet(registers->BypassStart, HVSPROBE_IOMMU_ENABLE_BIT), registers->BypassEnd & HVSPROBE_IOMMU_VALUE_MASK,"),
    ("pixel valve front porch and active swapped", "pixelvalve.c",
     "        __LOW_HALF(registers->HorzB), __HIGH_HALF(registers->HorzB),",
     "        __HIGH_HALF(registers->HorzB), __LOW_HALF(registers->HorzB),"),
    ("short pixel valve window read in part", "pixelvalve.c",
     "    if (window->Length < HVSPROBE_PV_LAST_REGISTER + sizeof(uint32_t)) {",
     "    if (0) {"),
    ("list start outside the memory followed", "scaler.c",
     "    if (index >= scaler->ListWords) {\n        walk->End = HvsProbeWalkStartOutside;",
     "    if (0) {\n        walk->End = HvsProbeWalkStartOutside;"),
    ("entry past the list memory read", "scaler.c",
     "        if (words > scaler->ListWords - index) {",
     "        if (0) {"),
    ("entry of length 0 not caught", "scaler.c",
     "        if (words == 0) {",
     "        if (0) {"),
    ("entry limit one short", "scaler.c",
     "        if (walk->EntryCount == HVSPROBE_MAX_ENTRIES) {",
     "        if (walk->EntryCount == HVSPROBE_MAX_ENTRIES - 1U) {"),
    ("list memory not cut to the window", "scaler.c",
     "    scaler->ListWords = windowWords < listSize ? windowWords : listSize;",
     "    scaler->ListWords = listSize;"),
    ("generation 5 list memory not cut to the window", "scaler.c",
     "    scaler->ListWords = windowWords < HVSPROBE_HVS5_LIST_WORDS ? windowWords : HVSPROBE_HVS5_LIST_WORDS;",
     "    scaler->ListWords = HVSPROBE_HVS5_LIST_WORDS;"),
    ("D0 stepping read at C0 offsets", "scaler.c",
     "            dl = HVSPROBE_HVS6D_DL;",
     "            dl = HVSPROBE_HVS6C_DL;"),
    ("position 1 of a scaled plane ignored", "scaler.c",
     "    position2 = plane->Unity ? 3U : 4U;",
     "    position2 = 3U;"),
    ("generation 6 size taken without the one", "scaler.c",
     "        plane->Width = __HVS6_POS2_WIDTH(plane->Raw[position2]) + 1U;",
     "        plane->Width = __HVS6_POS2_WIDTH(plane->Raw[position2]);"),
    ("generation 6 upper address bits at the wrong place", "scaler.c",
     "__HVS6_UPPER_ADDRESS(plane->Raw[pointer0]) << 32)",
     "__HVS6_UPPER_ADDRESS(plane->Raw[pointer0]) << 24)"),
    ("generation 6 pitch cut to 16 bits", "scaler.c",
     "#define __HVS6_PITCH(word)       ((word) & 0x1FFFFU)",
     "#define __HVS6_PITCH(word)       ((word) & 0xFFFFU)"),
    ("generation 6 channel mode from the wrong bits", "scaler.c",
     "#define __HVS6_CHANNEL_MODE(word)   (((word) >> 13) & 0x3U)",
     "#define __HVS6_CHANNEL_MODE(word)   ((word) >> 30)"),
    ("raw words read past the entry", "scaler.c",
     "    plane->RawCount = words < HVSPROBE_RAW_WORDS ? words : HVSPROBE_RAW_WORDS;",
     "    plane->RawCount = HVSPROBE_RAW_WORDS;"),
    ("generation 5 format read with the 4 bits of generation 4", "scaler.c",
     "#define __HVS5_FORMAT(word)      ((word) & 0x1FU)",
     "#define __HVS5_FORMAT(word)      ((word) & 0xFU)"),
    ("pitch not compared", "scaler.c",
     "    if (plane->Pitch != mode->Pitch) {",
     "    if (0) {"),
    ("silent generation 5 scaler taken as present", "scaler.c",
     "    if (scaler->Control == 0 && scaler->Identity == 0) {",
     "    if (0) {"),
)


def host_flags():
    return [os.environ.get("CC", "clang"), "-std=gnu11", "-Wall", "-Wextra", "-Werror",
            "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g",
            "-idirafter", str(ROOT / "librt/libos/include"), "-idirafter", str(ROOT / "librt/libc/include")]


def check_header(flags, output):
    # The header must compile on its own, and twice in a row, to prove that
    # it includes what it needs and that its include guard works.
    probe = output / "header_probe.c"
    include = '#include "' + str(PROBE / "hvsprobe.h") + '"\n'
    probe.write_text(include + include + "int main(void) { return 0; }\n")
    subprocess.run(flags + ["-fsyntax-only", str(probe)], check=True)
    print("Header compiles alone and twice: hvsprobe.h", flush=True)


def run_test(flags, sources, binary, environment):
    subprocess.run(flags + ["-I" + str(sources), str(TEST_SOURCE)] +
                   [str(sources / source) for source in HOST_SOURCES] + ["-o", str(binary)], check=True)
    return subprocess.run([str(binary)], capture_output=True, env=environment, timeout=120)


def cross_compile(output):
    compiler = os.environ.get("VALI_CLANG", "/usr/local/valicc/bin/clang")
    if not Path(compiler).exists():
        print("Vali compiler not found, cross-compilation skipped:", compiler, flush=True)
        return
    generated = output / "generated"
    generated.mkdir()
    subprocess.run(["python3", str(ROOT / "librt/libgracht/generator/parser.py"),
                    "--service", str(ROOT / "protocols/contracts/driver.gr"),
                    "--out", str(generated), "--lang-c", "--server"],
                   check=True, capture_output=True)
    includes = ["-isystem", str(generated)]
    includes += ["-I" + str(ROOT / path) for path in (
        "librt/libc/include", "librt/libos/include", "librt/libddk/system/include",
        "librt/libds/include", "librt/libgracht/include")]
    flags = [compiler, "--target=aarch64-uml-vali", "-march=armv8-a", "-mno-outline-atomics", "-std=gnu11",
             "-fms-extensions", "-ffreestanding", "-nostdlibinc", "-O2", "-Wall", "-Wextra", "-Werror",
             "-Wno-address-of-packed-member"]
    for source in TARGET_SOURCES:
        subprocess.run(flags + includes + ["-c", str(PROBE / source), "-o", str(output / "target.o")], check=True)
    print("hvsprobe production compilation: aarch64 passed", flush=True)


def dts(path):
    return subprocess.run(["dtc", "-q", "-I", "dtb", "-O", "dts", str(path)], check=True,
                          capture_output=True, text=True).stdout


def node_path(tree, label):
    return subprocess.run(["fdtget", "-t", "s", str(tree), "/__symbols__", label], check=True,
                          capture_output=True, text=True).stdout.strip()


def tree_nodes(tree):
    # Reads the status, the phandle and the interrupt-parent of every node
    # from the text form of a compiled tree. The key is the path of the node.
    nodes = {}
    stack = []
    for line in dts(tree).splitlines():
        text = line.strip()
        if text.endswith("{"):
            name = text[:-1].split(":")[-1].strip()
            stack.append("" if name == "/" else name)
            nodes["/".join(stack) or "/"] = {}
        elif text == "};":
            stack.pop()
        elif stack:
            match = re.fullmatch(r'(status) = "([^"]*)";|(phandle|interrupt-parent) = <(0x[0-9a-f]+)>;', text)
            if match and match.group(1):
                nodes["/".join(stack) or "/"][match.group(1)] = match.group(2)
            elif match:
                nodes["/".join(stack) or "/"][match.group(3)] = int(match.group(4), 16)
    return nodes


def interrupt_controller(nodes, path):
    # A node without an interrupt-parent of its own uses the nearest one
    # above it. Returns the path of the controller, or None.
    while "interrupt-parent" not in nodes[path]:
        if path == "/":
            return None
        path = path.rsplit("/", 1)[0] or "/"
    for candidate, properties in nodes.items():
        if properties.get("phandle") == nodes[path]["interrupt-parent"]:
            return candidate
    return None


def check_overlays(output):
    # The overlays are compiled the way boot/rpi/firmware/CMakeLists.txt
    # compiles them.
    compiled = {}
    for name, _, _ in OVERLAYS:
        compiled[name] = output / (name + ".dtbo")
        subprocess.run(["dtc", "-@", "-q", "-I", "dts", "-O", "dtb", "-o", str(compiled[name]),
                        str(FIRMWARE / "overlays" / (name + ".dts"))], check=True)

    for name, trees, labels in OVERLAYS:
        for tree in trees:
            base = FIRMWARE / (tree + ".dtb")
            merged = output / (tree + "-" + name + ".dtb")
            subprocess.run(["fdtoverlay", "-i", str(base), "-o", str(merged), str(compiled[name])], check=True)
            restored = output / (tree + "-restored.dtb")
            shutil.copyfile(merged, restored)
            nodes = tree_nodes(merged)
            for label in labels:
                path = node_path(base, label)
                controller = interrupt_controller(nodes, path)
                assert controller is not None, (tree, label)
                assert nodes[controller].get("status") != "disabled", (tree, label, controller)
                after = subprocess.run(["fdtget", "-t", "s", str(merged), path, "status"], check=True,
                                       capture_output=True, text=True).stdout.strip()
                assert after == "okay", (tree, label, after)
                before = subprocess.run(["fdtget", "-t", "s", str(base), path, "status"],
                                        capture_output=True, text=True)
                if before.returncode == 0:
                    subprocess.run(["fdtput", "-t", "s", str(restored), path, "status", before.stdout.strip()],
                                   check=True)
                else:
                    subprocess.run(["fdtput", "-d", str(restored), path, "status"], check=True)
            assert dts(restored) == dts(base), (tree, name)
            print("Overlay changes only the status of", ", ".join(labels), "->", tree, flush=True)

    # fdtoverlay refuses an overlay whose labels the tree does not have,
    # and the firmware is expected to do the same (not checked on a board).
    # The Pi 5 trees have no pixelvalve2 and pixelvalve4, so the Pi 4 overlay
    # fails there, which is why each family has its own overlay. The labels
    # of the Pi 5 overlay exist in the Pi 4 trees too (pixel valves 0 and 1
    # feed DSI and DPI there), so config.txt names each overlay under its
    # own [pi4] or [pi5] section only.
    pi5_tree = OVERLAYS[1][1][0]
    failed = subprocess.run(["fdtoverlay", "-i", str(FIRMWARE / (pi5_tree + ".dtb")),
                             "-o", str(output / "wrong.dtb"), str(compiled["vali-display-pi4"])],
                            capture_output=True, text=True)
    assert failed.returncode != 0, pi5_tree
    print("Overlay vali-display-pi4 does not apply to", pi5_tree, flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--mutation-check", action="store_true")
    parser.add_argument("--work", type=Path, help="Directory for the temporary build directory")
    args = parser.parse_args()
    if args.work is not None:
        args.work.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="vali-hvsprobe-", dir=args.work) as directory:
        output = Path(directory)
        binary = output / "hvsprobe"
        environment = dict(os.environ)
        environment["ASAN_OPTIONS"] = environment.get("ASAN_OPTIONS", "") + ":detect_leaks=0"
        flags = host_flags()

        check_header(flags, output)
        completed = run_test(flags, PROBE, binary, environment)
        print(completed.stdout.decode(), end="", flush=True)
        if completed.returncode != 0:
            raise AssertionError("hvsprobe test failed: " + completed.stderr.decode())
        cross_compile(output)
        check_overlays(output)
        if not args.mutation_check:
            return

        for name, file_name, before, after in MUTATIONS:
            mutant = output / "mutant"
            if mutant.exists():
                shutil.rmtree(mutant)
            shutil.copytree(PROBE, mutant)
            target = mutant / file_name
            original = target.read_text()
            assert original.count(before) == 1, name
            target.write_text(original.replace(before, after))
            # A mutant may leave a function or parameter unused. That is
            # not what the check is about, so warnings do not stop it.
            completed = run_test(flags + ["-Wno-error"], mutant, binary, environment)
            # A sanitizer crash or an arbitrary nonzero exit is not evidence
            # that a regression assertion detected the changed behavior.
            sanitizer_fault = b"AddressSanitizer" in completed.stderr or b"runtime error:" in completed.stderr
            if completed.returncode != -signal.SIGABRT or b"Assertion" not in completed.stderr or sanitizer_fault:
                raise AssertionError(f"Mutation did not fail an assertion: {name}: {completed.stderr.decode()}")
            print("hvsprobe mutation rejected:", name, flush=True)


if __name__ == "__main__":
    main()
