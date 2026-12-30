#!/usr/bin/env bash
# Regulator and SD host decoders and the "ddc" entries of a dependency plan: a
# synthetic fixture checked node by node,
# and every bundled Raspberry Pi 4 and 5 tree compared with its expected
# decoding in supply_expected/. Run with --update to rewrite the expected
# files after a reviewed change, and with --mutation-check to make sure the
# checks catch broken decoders.
set -euo pipefail
mode=check
if [[ ${1:-} == --mutation-check && $# == 1 ]]; then
    mode=mutation
elif [[ ${1:-} == --update && $# == 1 ]]; then
    mode=update
elif [[ $# != 0 ]]; then
    echo "Usage: $0 [--mutation-check|--update]" >&2
    exit 2
fi
root=$(cd "$(dirname "$0")/../.." && pwd)
temporary=$(mktemp -d -t vali-supply-XXXXXX)
trap 'rm -rf "$temporary"' EXIT
flags=(-std=c11 -fms-extensions -DKERNELAPI= -DKERNELABI= '-DSERVICEAPI=static inline' -DSERVICEABI=
       -D__time64_t=int64_t -DNDEBUG -DVALI -Wno-macro-redefined -Wno-unused-command-line-argument
       -ffunction-sections -fdata-sections -Wl,--gc-sections -fsanitize=address,undefined -g)
for include in kernel/include boot/include librt/libc/include librt/libos/include librt/libfdt/include \
               librt/libddk/system/include librt/libddk/sd/include librt/libds/include librt/libgracht/include \
               librt/libacpi/source/include services/deviced services/deviced/include; do
    flags+=(-I "$root/$include")
done
for source in services/deviced/firmware/tree/node.c services/deviced/firmware/bindings/regulators.c \
              librt/libddk/system/devices/supply.c librt/libddk/system/devices/clock.c librt/libddk/system/devices/firmware-node.c \
              librt/libddk/sd/firmware.c; do
    clang "${flags[@]}" -fsyntax-only "$root/$source"
done

# The bundled check below uses the controller keys of the firmware driver's
# manifest. Fail when the manifest no longer declares them.
python3 - "$root/modules/platform/rpi-firmware/rpi-firmware.yaml" <<'PYTHON'
from pathlib import Path
import re
import sys

text = Path(sys.argv[1]).read_text()
compatibles = re.search(r"controller-compatibles:\s*\n\s*- (\S+)\s*\n\s*- (\S+)\s*\n", text)
if compatibles is None or compatibles.groups() != ("raspberrypi,firmware-gpio", "raspberrypi,firmware-clocks"):
    raise SystemExit("rpi-firmware.yaml no longer names the firmware GPIO and clock nodes")
route = re.search(r"clock-routes:\s*\n\s*- compatible: (\S+)\s*\n\s*clock: (\d+)\s*\n\s*controller-clock: (\d+)", text)
if route is None or route.groups() != ("brcm,bcm2711-cprman", "51", "12"):
    raise SystemExit("rpi-firmware.yaml no longer routes cprman clock 51 to firmware clock 12")
PYTHON
clang "${flags[@]}" "$root/testing/firmware/supply_decode_test.c" "$root/librt/libfdt/parser.c" \
    -o "$temporary/decode"
python3 "$root/testing/firmware/supply_fixtures.py" "$temporary/supply.dtb"
"$temporary/decode" synthetic "$temporary/supply.dtb"

trees=(bcm2711-rpi-4-b bcm2711-rpi-400 bcm2711-rpi-cm4 bcm2711-rpi-cm4-io bcm2711-rpi-cm4s
       bcm2712-rpi-5-b bcm2712d0-rpi-5-b bcm2712-d-rpi-5-b bcm2712-rpi-500 bcm2712-rpi-cm5-cm4io
       bcm2712-rpi-cm5-cm5io bcm2712-rpi-cm5l-cm4io bcm2712-rpi-cm5l-cm5io)
for tree in "${trees[@]}"; do
    expected="$root/testing/firmware/supply_expected/$tree.txt"
    "$temporary/decode" bundled "$root/boot/rpi/firmware/$tree.dtb" > "$temporary/$tree.txt"
    if [[ $mode == update ]]; then
        cp "$temporary/$tree.txt" "$expected"
    elif ! diff -u "$expected" "$temporary/$tree.txt"; then
        echo "Decoding of $tree changed" >&2
        exit 1
    fi
    echo "Regulator and SD decoding: $tree matches"
done

# The eMMC host of a Compute Module 5 must list "mmc-hs200-1_8v"
# (SD_FIRMWARE_TIMING_MMC_HS200_1V8, 0x400). The SDHCI board hooks allow
# HS200 only for that bit. It must also list "mmc-hs400-1_8v"
# (SD_FIRMWARE_TIMING_MMC_HS400_1V8, 0x1000) and "mmc-hs400-enhanced-strobe"
# (SD_FIRMWARE_TIMING_MMC_HS400_STROBE, 0x4000). The board hooks allow HS400
# with enhanced strobe only when both bits are set.
for tree in bcm2712-rpi-cm5-cm4io bcm2712-rpi-cm5-cm5io; do
    timings=$(sed -n 's/^sd mmc@fff000: .* timings=\(0x[0-9a-f]*\) .*/\1/p' "$temporary/$tree.txt")
    if [[ -z $timings ]] || (( (timings & 0x400) == 0 )); then
        echo "$tree: mmc@fff000 does not list mmc-hs200-1_8v (timings ${timings:-missing})" >&2
        exit 1
    fi
    echo "SD decoding: $tree eMMC host lists mmc-hs200-1_8v"
    if (( (timings & 0x1000) == 0 || (timings & 0x4000) == 0 )); then
        echo "$tree: mmc@fff000 does not list mmc-hs400-1_8v and mmc-hs400-enhanced-strobe (timings $timings)" >&2
        exit 1
    fi
    echo "SD decoding: $tree eMMC host lists mmc-hs400-1_8v and mmc-hs400-enhanced-strobe"
done

if [[ $mode == mutation ]]; then
    python3 - "$root" "$temporary" <<'PYTHON'
from pathlib import Path
import sys

root = Path(sys.argv[1])
output = Path(sys.argv[2])
mutations = {
    "sd-allow-contradiction": ("librt/libddk/sd/firmware.c",
                               "if (((flags & __SLOT_NON_REMOVABLE) && (cdPresent || (flags & __SLOT_BROKEN_CD))) ||\n"
                               "        ((flags & __SLOT_BROKEN_CD) && cdPresent)) {",
                               "if (0) {"),
    "sd-width-absent-filled-in": ("librt/libddk/sd/firmware.c",
                                  "        *busWidth = 0;", "        *busWidth = 4;"),
    "sd-ignore-function": ("librt/libddk/sd/firmware.c",
                           "            *role = SDFirmwareRoleSdio;", "            *role = SDFirmwareRoleMemory;"),
    "sd-disabled-function": ("librt/libddk/sd/firmware.c",
                             "if ((child.Flags & DEVICE_FIRMWARE_CHILD_ENABLED) && (child.Flags & DEVICE_FIRMWARE_CHILD_HAS_REG)) {",
                             "if (child.Flags & DEVICE_FIRMWARE_CHILD_HAS_REG) {"),
    "sd-second-line": ("librt/libddk/sd/firmware.c",
                       "    if (length != __GPIO_ENTRY_SIZE) {", "    if (0) {"),
    "sd-hs400-property-ignored": ("librt/libddk/sd/firmware.c",
                                  "    { \"mmc-hs400-1_8v\",            SD_FIRMWARE_TIMING_MMC_HS400_1V8 },",
                                  "    { \"mmc-hs400-1_8v\",            0 },"),
    "sd-strobe-property-ignored": ("librt/libddk/sd/firmware.c",
                                   "    { \"mmc-hs400-enhanced-strobe\", SD_FIRMWARE_TIMING_MMC_HS400_STROBE }",
                                   "    { \"mmc-hs400-enhanced-strobe\", 0 }"),
    "plan-gpio-line-unchecked": ("services/deviced/firmware/bindings/dependencies.c",
                                 "    if (status != OS_ENOENT) {\n        FDT_DECODE_ERROR(\"__PlatformGpioProperty",
                                 "    if (0) {\n        FDT_DECODE_ERROR(\"__PlatformGpioProperty"),
    "plan-gpio-empty-property": ("services/deviced/firmware/bindings/dependencies.c",
                                 "    if (index == 0) {\n        FDT_DECODE_ERROR(\"__PlatformGpioProperty",
                                 "    if (0) {\n        FDT_DECODE_ERROR(\"__PlatformGpioProperty"),
    "plan-gpio-flags-lost": ("services/deviced/firmware/bindings/dependencies.c",
                             "            dependency.Arguments[1] = line.Flags;", "            dependency.Arguments[1] = 0;"),
    "plan-gpio-one-entry": ("services/deviced/firmware/bindings/dependencies.c",
                            "        index++;\n        status = FdtGpioReference(walk->Tree, node, property, index, &line);",
                            "        index++;\n        status = OS_ENOENT;"),
    "plan-gpio-only-gpios": ("services/deviced/firmware/bindings/dependencies.c",
                             "    return !strcmp(name, \"gpios\") || (length > 6 && !strcmp(name + length - 6, \"-gpios\"));",
                             "    return !strcmp(name, \"gpios\");"),
    # The I2C controller that a device's own node names in "ddc".
    "plan-ddc-not-planned": ("services/deviced/firmware/bindings/dependencies.c",
                             "    status = __PlatformDdc(tree, FdtTreeNode(tree, node), &ldeps);\n", "    status = OS_EOK;\n"),
    "plan-ddc-not-planned-locally": ("services/deviced/firmware/bindings/dependencies.c",
                                     "    status = __PlatformDdc(tree, FdtTreeNode(tree, node), &result);\n", "    status = OS_EOK;\n"),
    "plan-ddc-of-parent-planned": ("services/deviced/firmware/bindings/dependencies.c",
                                   "    // The \"ddc\" of the device's own node only.",
                                   "    if (FdtTreeParent(tree, node) != NULL) {\n"
                                   "        (void)__PlatformDdc(tree, FdtTreeParent(tree, node), &ldeps);\n    }\n"
                                   "    // The \"ddc\" of the device's own node only."),
    "plan-handle-length-unchecked": ("services/deviced/firmware/bindings/dependencies.c",
                                     "    if (length != 4) {\n        FDT_DECODE_ERROR(\"__PlatformSingleHandle",
                                     "    if (length < 4) {\n        FDT_DECODE_ERROR(\"__PlatformSingleHandle"),
    "plan-handle-short-accepted": ("services/deviced/firmware/bindings/dependencies.c",
                                   "    if (length != 4) {\n        FDT_DECODE_ERROR(\"__PlatformSingleHandle",
                                   "    if (length > 4) {\n        FDT_DECODE_ERROR(\"__PlatformSingleHandle"),
    "plan-ddc-bad-handle-ignored": ("services/deviced/firmware/bindings/dependencies.c",
                                    "&controller);\n    if (status != OS_EOK) {\n        return status;",
                                    "&controller);\n    if (status != OS_EOK) {\n        return OS_EOK;"),
    "plan-ddc-self-entry": ("services/deviced/firmware/bindings/dependencies.c",
                            "    if (controller.NodeOffset == device->NodeOffset) {", "    if (0) {"),
    "plan-ddc-wrong-kind": ("services/deviced/firmware/bindings/dependencies.c",
                            "{ .Kind = FdtPlatformI2c, .Property = \"ddc\" }",
                            "{ .Kind = FdtPlatformGpio, .Property = \"ddc\" }"),
    "plan-ddc-no-consumer": ("services/deviced/firmware/bindings/dependencies.c",
                             "    dependency.NodeOffset = controller.NodeOffset;\n    dependency.Consumer = device->NodeOffset;\n",
                             "    dependency.NodeOffset = controller.NodeOffset;\n"),
    "plan-ddc-full-plan-ignored": ("services/deviced/firmware/bindings/dependencies.c",
                                   "                         device->NodeOffset, controller.NodeOffset, status);\n        return status;",
                                   "                         device->NodeOffset, controller.NodeOffset, status);\n        return OS_EOK;"),
    "plan-ddc-after-gpio-lines": ("services/deviced/firmware/bindings/dependencies.c",
                                  "    status = __PlatformDdc(tree, FdtTreeNode(tree, node), &ldeps);\n",
                                  "    status = __PlatformGpioLines(tree, FdtTreeNode(tree, node), &ldeps);\n"
                                  "    if (status != OS_EOK) {\n        return status;\n    }\n"
                                  "    status = __PlatformDdc(tree, FdtTreeNode(tree, node), &ldeps);\n"),
    "regulator-accept-anything": ("services/deviced/firmware/bindings/regulators.c",
                                  "                         node->Name, name);\n        return OS_ENOTSUPPORTED;",
                                  "                         node->Name, name);\n        continue;"),
    "regulator-flag-polarity": ("services/deviced/firmware/bindings/regulators.c",
                                "    regulator->Enable.ActiveLow = activeHigh ? 0 : 1;\n\n    return __RegulatorOptionalScalar(node, \"off-on-delay-us\"",
                                "    (void)activeHigh;\n\n    return __RegulatorOptionalScalar(node, \"off-on-delay-us\""),
}
for name, (filename, before, after) in mutations.items():
    source = (root / filename).read_text()
    if source.count(before) != 1:
        raise SystemExit(f"mutation anchor missing: {name}")
    (output / f"{name}.c").write_text(source.replace(before, after))
PYTHON
    for mutation in sd-allow-contradiction sd-width-absent-filled-in sd-ignore-function sd-disabled-function \
                    sd-second-line sd-hs400-property-ignored sd-strobe-property-ignored plan-gpio-line-unchecked \
                    plan-gpio-empty-property plan-gpio-flags-lost plan-gpio-one-entry plan-gpio-only-gpios \
                    plan-ddc-not-planned plan-ddc-not-planned-locally plan-ddc-of-parent-planned \
                    plan-handle-length-unchecked plan-handle-short-accepted plan-ddc-bad-handle-ignored \
                    plan-ddc-self-entry plan-ddc-wrong-kind plan-ddc-no-consumer plan-ddc-full-plan-ignored \
                    plan-ddc-after-gpio-lines \
                    regulator-accept-anything regulator-flag-polarity; do
        case "$mutation" in
            sd-*) macro=BINDING_SOURCE ;;
            plan-*) macro=DEPENDENCIES_SOURCE ;;
            *) macro=REGULATORS_SOURCE ;;
        esac
        # The mutated copy lives in the temporary directory, so the headers next
        # to the original source are searched first. kernel/include has a
        # firmware.h of its own, which must not hide the SD module's.
        clang -I "$root/librt/libddk/sd/include" "${flags[@]}" \
            "-D$macro=\"$temporary/$mutation.c\"" \
            "$root/testing/firmware/supply_decode_test.c" "$root/librt/libfdt/parser.c" -o "$temporary/$mutation"
        if "$temporary/$mutation" synthetic "$temporary/supply.dtb" > "$temporary/$mutation.log" 2>&1; then
            echo "Mutation survived: $mutation" >&2
            exit 1
        fi
        if ! grep -Eq '^line [0-9]+:' "$temporary/$mutation.log"; then
            cat "$temporary/$mutation.log" >&2
            echo "Mutation did not reach a test assertion: $mutation" >&2
            exit 1
        fi
        echo "Mutation rejected: $mutation"
    done
fi
