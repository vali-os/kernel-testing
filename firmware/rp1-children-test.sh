#!/usr/bin/env bash
# Host test of the children of an RP1 in deviced: a child that cannot be used
# is left out, and the others stay (firmware/boards/rp1.c and bus/rp1/rp1.c).
# The cases are in rp1_test.inc, which pci_host_test.c runs on the bundled
# Raspberry Pi 5 tree. With --mutation-check, each mutation below is applied to
# a private copy of one source, and the test must stop at a CHECK for every one
# of them.
set -euo pipefail
mutation_check=0
if [[ ${1:-} == --mutation-check && $# == 1 ]]; then
    mutation_check=1
elif [[ $# != 0 ]]; then
    echo "Usage: $0 [--mutation-check]" >&2
    exit 2
fi
root=$(cd "$(dirname "$0")/../.." && pwd)
temporary=$(mktemp -d -t vali-rp1-children-XXXXXX)
trap 'rm -rf "$temporary"' EXIT
flags=(-std=c11 -fms-extensions -DKERNELAPI= -DKERNELABI= '-DSERVICEAPI=static inline' -DSERVICEABI=
       -D__time64_t=int64_t -DNDEBUG -DVALI -Wno-macro-redefined
       -ffunction-sections -fdata-sections -Wl,--gc-sections
       -fsanitize=address,undefined -g)
for include in librt/libfdt/include kernel/include boot/include librt/libc/include librt/libos/include \
               librt/libddk/system/include librt/libds/include librt/libgracht/include \
               librt/libacpi/source/include services/deviced services/deviced/include; do
    flags+=(-I "$root/$include")
done
arguments=("$root/boot/rpi/firmware/bcm2711-rpi-4-b.dtb" "$root/boot/rpi/firmware/bcm2712-rpi-5-b.dtb" --bcm2712-only)
clang "${flags[@]}" "$root/testing/firmware/pci_host_test.c" -o "$temporary/children"
"$temporary/children" "${arguments[@]}"

if [[ $mutation_check == 1 ]]; then
    python3 - "$root" "$temporary" <<'PYTHON'
from pathlib import Path
import sys

root = Path(sys.argv[1])
output = Path(sys.argv[2])
firmware, bus = "RP1_FIRMWARE_SOURCE", "RP1_BUS_SOURCE"
files = {firmware: "firmware/boards/rp1.c", bus: "bus/rp1/rp1.c"}
mutations = (
    ("bad-child-ends-enumeration", firmware,
     "            node->Name, node->NodeOffset, status);\n        return OS_EOK;",
     "            node->Name, node->NodeOffset, status);\n        return status;"),
    ("bad-child-handed-out", firmware,
     "            node->Name, node->NodeOffset, status);\n        return OS_EOK;",
     "            node->Name, node->NodeOffset, status);"),
    ("children-read-twice", firmware,
     "    if (walk->Callback == NULL) {\n        return OS_EOK;\n    }\n",
     "    if (walk->Callback == NULL) {\n        if (node->Compatible != NULL && node->Reg != NULL &&\n"
     "            __Rp1ChildResources(node, rp1, walk, &device) != OS_EOK) {\n"
     "            ERROR(\"child is left out, \");\n        }\n        return OS_EOK;\n    }\n"),
    ("bad-bus-ranges-accepted", firmware, "        return __Rp1CheckRanges(rp1, walk);", "        return OS_EOK;"),
    ("bars-in-another-place-accepted", firmware,
     "        if (!__Rp1IsAssigned(walk, physical, length)) {", "        if (0) {"),
    ("bars-with-a-gap-accepted", firmware,
     "        address = range->Base + range->Length;\n        i = 0;\n", "        return 1;\n"),
    ("shared-source-first-child-kept", bus,
     "        if (sourceUses[source] > 1) {",
     "        if (sourceUses[source] > 1 &&\n"
     "            strcmp(child->Firmware.Name, \"usb@200000\") != 0) {"),
    ("shared-source-kept", bus,
     "        if (sourceUses[source] > 1) {", "        if (0) {"),
    ("source-out-of-range-kept", bus,
     "        if (source >= FDT_RP1_INTERRUPT_COUNT) {\n",
     "        if (source >= FDT_RP1_INTERRUPT_COUNT) {\n            continue;\n"),
    ("child-without-dma-path-kept", bus, "    if (status != OS_EOK || map.Count == 0) {", "    if (0) {"),
    ("dma-path-not-checked", bus, "status == OS_EOK ? &hostDma.Map : NULL", "NULL"),
    ("child-count-not-lowered", bus, "    bus->ChildCount--;\n", ""),
)
names = []
for name, macro, before, after in mutations:
    source = (root / "services/deviced" / files[macro]).read_text()
    if source.count(before) != 1:
        raise SystemExit(f"mutation anchor missing: {name}")
    (output / f"{name}.c").write_text(source.replace(before, after))
    names.append(f"{name} {macro}")
(output / "names").write_text("\n".join(names) + "\n")
PYTHON
    while read -r mutation macro; do
        clang "${flags[@]}" "-D$macro=\"$temporary/$mutation.c\"" \
            "$root/testing/firmware/pci_host_test.c" -o "$temporary/$mutation"
        if "$temporary/$mutation" "${arguments[@]}" > "$temporary/$mutation.log" 2>&1; then
            echo "Mutation survived: $mutation" >&2
            exit 1
        fi
        # A CHECK failure proves the assertion rejected the mutant. A crash or
        # sanitizer setup failure alone does not count.
        if ! grep -Eq '^line [0-9]+:' "$temporary/$mutation.log"; then
            cat "$temporary/$mutation.log" >&2
            echo "Mutation did not reach a test assertion: $mutation" >&2
            exit 1
        fi
        echo "Mutation rejected: $mutation | $(grep -E '^line [0-9]+:' "$temporary/$mutation.log")"
    done < "$temporary/names"
fi
