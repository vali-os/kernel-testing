#!/usr/bin/env bash
# Host test of RP1 BAR placement on the bundled Raspberry Pi 5 and Compute
# Module 5 trees: the BAR assigner in services/deviced/bus/pci followed by the
# RP1 child enumeration in services/deviced/firmware/boards/rp1.c. With
# --mutation-check, every listed change to the assigner must make the test
# fail.
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
temporary=$(mktemp -d -t vali-rp1-bars-XXXXXX)
trap 'rm -rf "$temporary"' EXIT
flags=(-std=c11 -fms-extensions -DKERNELAPI= -DKERNELABI= '-DSERVICEAPI=static inline' -DSERVICEABI=
       -D__time64_t=int64_t -DNDEBUG -DVALI -Wno-macro-redefined
       -ffunction-sections -fdata-sections -Wl,--gc-sections -fsanitize=address,undefined -g)
includes=()
for include in kernel/include boot/include librt/libc/include librt/libos/include librt/libfdt/include \
               librt/libddk/system/include librt/libds/include librt/libgracht/include librt/libacpi/source/include; do
    includes+=(-I "$root/$include")
done
trees=("$root/boot/rpi/firmware/bcm2712-rpi-5-b.dtb" "$root/boot/rpi/firmware/bcm2712-rpi-cm5-cm5io.dtb")

# Builds the test against the deviced sources in $1 into the binary $2.
build() {
    clang "${flags[@]}" "${includes[@]}" -I "$1/services/deviced" -I "$1/services/deviced/include" \
        "$1/testing/firmware/rp1_bar_placement_test.c" "$root/librt/libfdt/parser.c" -o "$2"
}

build "$root" "$temporary/rp1-bars"
for tree in "${trees[@]}"; do
    "$temporary/rp1-bars" "$tree"
done

if [[ "${1:-}" != "--mutation-check" ]]; then
    exit 0
fi

# Each mutation is: name, the file under services/deviced, the exact text in
# that file, its replacement.
mutations=(
    "bus address 0 skipped"
    "bus/pci/bar-assignment.c"
    "    address = range.Base;"
    "    address = range.Base ? range.Base : bar->Size;"
    "BARs placed in number order"
    "bus/pci/bar-assignment.c"
    "        if (largest == PCI_BAR_COUNT || device->Resources.Bars[i].Size > device->Resources.Bars[largest].Size) {"
    "        if (largest == PCI_BAR_COUNT) {"
    "assigned BAR at 0 treated as unassigned"
    "bus/pci/bar-assignment.c"
    "    PciDescribeAssignedBar(device->Host, bar->Space, bar->Attributes, address, bar->Size, &assigned);"
    "    PciDescribeBar(device->Host, bar->Space, bar->Attributes, address, bar->Size, &assigned);"
    "BAR at 0 not reserved"
    "bus/pci/bar-assignment.c"
    "    return bar->Size != 0 && bar->State != PciBarAbsent &&"
    "    return bar->Size != 0 && bar->BusAddress != 0 && bar->State != PciBarAbsent &&"
    "BAR outside host windows not reassigned"
    "bus/pci/bar-assignment.c"
    "        (bar->State == PciBarUnassigned || bar->State == PciBarOutsideWindow);"
    "        bar->State == PciBarUnassigned;"
)
for ((i = 0; i < ${#mutations[@]}; i += 4)); do
    name=${mutations[i]}
    mutant="$temporary/mutant"
    rm -rf "$mutant"
    mkdir -p "$mutant/services" "$mutant/testing/firmware"
    cp -r "$root/services/deviced" "$mutant/services/"
    cp "$root/testing/firmware/rp1_bar_placement_test.c" "$root/testing/firmware/pci_aml_model.inc" \
        "$root/testing/firmware/pci_kept_out_stub.inc" "$mutant/testing/firmware/"
    MUTANT_FILE="$mutant/services/deviced/${mutations[i + 1]}" BEFORE="${mutations[i + 2]}" AFTER="${mutations[i + 3]}" \
        python3 -c '
import os
path = os.environ["MUTANT_FILE"]
text = open(path).read()
assert text.count(os.environ["BEFORE"]) == 1, os.environ["BEFORE"]
open(path, "w").write(text.replace(os.environ["BEFORE"], os.environ["AFTER"]))
'
    build "$mutant" "$temporary/mutant-test" 2>/dev/null
    failed=0
    for tree in "${trees[@]}"; do
        if ! output=$("$temporary/mutant-test" "$tree" 2>&1); then
            # Only a failed check counts. A sanitizer report is not evidence
            # that a check saw the change.
            if grep -q "^line [0-9]*:" <<<"$output" && ! grep -q "Sanitizer\|runtime error:" <<<"$output"; then
                failed=1
                break
            fi
            echo "Mutation crashed instead of failing a check: $name" >&2
            echo "$output" >&2
            exit 1
        fi
    done
    if [[ $failed -ne 1 ]]; then
        echo "Mutation survived: $name" >&2
        exit 1
    fi
    echo "RP1 BAR placement mutation rejected: $name"
done
