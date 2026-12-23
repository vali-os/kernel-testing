#!/usr/bin/env bash
# Host test of the BAR assigner in deviced (bus/pci/bar-assignment.c). With
# --mutation-check, each mutation below is applied to a private copy of the
# assigner, and the test must stop at a CHECK for every one of them.
set -euo pipefail
mutation_check=0
if [[ ${1:-} == --mutation-check && $# == 1 ]]; then
    mutation_check=1
elif [[ $# != 0 ]]; then
    echo "Usage: $0 [--mutation-check]" >&2
    exit 2
fi
root=$(cd "$(dirname "$0")/../.." && pwd)
temporary=$(mktemp -d -t vali-pci-assignment-XXXXXX)
trap 'rm -rf "$temporary"' EXIT
flags=(-std=c11 -fms-extensions -DKERNELAPI= -DKERNELABI= '-DSERVICEAPI=static inline' -DSERVICEABI=
       -D__time64_t=int64_t -DNDEBUG -Wno-macro-redefined
       -ffunction-sections -fdata-sections -Wl,--gc-sections
       -fsanitize=address,undefined -g)
for include in librt/libfdt/include kernel/include boot/include librt/libc/include librt/libos/include \
               librt/libddk/include librt/libds/include librt/libgracht/include \
               librt/libacpi/source/include services/deviced services/deviced/include; do
    flags+=(-I "$root/$include")
done
clang "${flags[@]}" -DVALI "$root/testing/firmware/pci_assignment_test.c" -o "$temporary/test"
"$temporary/test"

if [[ $mutation_check == 1 ]]; then
    python3 - "$root" "$temporary" <<'PYTHON'
from pathlib import Path
import sys

source = (Path(sys.argv[1]) / "services/deviced/bus/pci/bar-assignment.c").read_text()
output = Path(sys.argv[2])
mutations = (
    ("unplaced-bar-stops-host",
     "            status = __GiveUpBar(device, i, status);\n            if (status != OS_EOK) {\n",
     "            if (status != OS_EOK) {\n"),
    ("decoding-left-on", "    if (command & decoding) {", "    if (0) {"),
    ("wrong-kind-turned-off", "io ? PCI_COMMAND_PORTIO : PCI_COMMAND_MMIO;", "io ? PCI_COMMAND_MMIO : PCI_COMMAND_PORTIO;"),
    ("both-kinds-turned-off", "        command &= ~decoding;", "        command &= ~(PCI_COMMAND_MMIO | PCI_COMMAND_PORTIO);"),
    ("decoding-not-read-back", "        if (readback != command) {", "        if (0) {"),
    ("unplaced-bar-reserves-its-address", "bar->State != PciBarAbsent && bar->State != PciBarUnplaced &&", "bar->State != PciBarAbsent &&"),
    ("placement-report-at-error-level", 'DEBUG("PCI placement host window', 'ERROR("PCI placement host window'),
    ("kind-ignored-in-answer", "bars[i].State == PciBarUnplaced && (bars[i].Space == PciAddressIo) == (io != 0)",
     "bars[i].State == PciBarUnplaced"),
    ("unknown-configuration-goes-on",
     "            if (device->Host->Status.State == PciHostConfigurationUnknown) {\n                return OS_EUNKNOWN;",
     "            if (0) {\n                return OS_EUNKNOWN;"),
)
for name, before, after in mutations:
    if source.count(before) != 1:
        raise SystemExit(f"mutation anchor missing: {name}")
    (output / f"{name}.c").write_text(source.replace(before, after))
(output / "names").write_text("\n".join(name for name, _, _ in mutations) + "\n")
PYTHON
    while read -r mutation; do
        clang "${flags[@]}" -DVALI "-DPCI_ASSIGNMENT_SOURCE=\"$temporary/$mutation.c\"" \
            "$root/testing/firmware/pci_assignment_test.c" -o "$temporary/$mutation"
        if timeout 60 "$temporary/$mutation" > "$temporary/$mutation.log" 2>&1; then
            echo "Mutation survived: $mutation" >&2
            exit 1
        fi
        if ! grep -Eq '^line [0-9]+:' "$temporary/$mutation.log"; then
            cat "$temporary/$mutation.log" >&2
            echo "Mutation did not reach a test assertion: $mutation" >&2
            exit 1
        fi
        echo "Mutation rejected: $mutation | $(grep -E '^line [0-9]+:' "$temporary/$mutation.log")"
    done < "$temporary/names"
fi
