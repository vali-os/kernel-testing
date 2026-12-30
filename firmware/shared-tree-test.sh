#!/usr/bin/env bash
set -euo pipefail
mutation_check=0
if [[ ${1:-} == --mutation-check && $# == 1 ]]; then
    mutation_check=1
elif [[ $# != 0 ]]; then
    echo "Usage: $0 [--mutation-check]" >&2
    exit 2
fi
root=$(cd "$(dirname "$0")/../.." && pwd)
temporary=$(mktemp -d -t vali-shared-tree-XXXXXX)
trap 'rm -rf "$temporary"' EXIT
for service in device file process contracts/driver contracts/filesystem contracts/usbhost \
               contracts/gpio contracts/clock contracts/pins contracts/reset contracts/power_domain contracts/firmware; do
    python3 "$root/librt/libgracht/generator/parser.py" --service "$root/protocols/$service.gr" \
        --out "$temporary" --lang-c --client --server
done
flags=(-std=c11 -fms-extensions -DKERNELAPI= -DKERNELABI= '-DSERVICEAPI=static inline' -DSERVICEABI=
       -D__time64_t=int64_t -DNDEBUG -DVALI -Wno-macro-redefined
       -ffunction-sections -fdata-sections -Wl,--gc-sections -fsanitize=address,undefined -g
       -I "$temporary")
for include in kernel/include boot/include librt/libc/include librt/libos/include librt/libfdt/include \
               librt/libddk/system/include librt/libddk/sd/include librt/libds/include librt/libgracht/include librt/libusb/include \
               librt/libacpi/source/include services/deviced services/deviced/include; do
    flags+=(-I "$root/$include")
done
clang "${flags[@]}" "$root/testing/firmware/platform_bus_test.c" \
    "$root/librt/libfdt/parser.c" "$root/services/deviced/firmware/bindings/pci.c" \
    "$root/services/deviced/firmware/boards/bcm.c" -o "$temporary/platform"
python3 "$root/testing/firmware/platform_fixtures.py" "$temporary"
for fixture in alias absolute; do
    "$temporary/platform" "$temporary/$fixture.dtb" 0 synthetic
done
for fixture in bad-bus bad-tail; do
    "$temporary/platform" "$temporary/$fixture.dtb" invalid malformed
done
"$temporary/platform" "$temporary/bad-devices.dtb" 0 bad-devices
"$temporary/platform" "$temporary/missing-alias.dtb" 0 missing-alias
"$temporary/platform" "$root/boot/rpi/firmware/bcm2711-rpi-4-b.dtb" 0 pi4
# The Pi 4 tree with the "rpivid_asb" range of the pm node changed: longer
# than 0x24 bytes, starting 0x20 bytes before the end of a page, and named
# "other". The board code grows the range only in the stock case.
pm_path=$(fdtget -t s "$root/boot/rpi/firmware/bcm2711-rpi-4-b.dtb" /__symbols__ pm)
cp "$root/boot/rpi/firmware/bcm2711-rpi-4-b.dtb" "$temporary/pi4-asb-long.dtb"
fdtput -t x "$temporary/pi4-asb-long.dtb" "$pm_path" reg 7e100000 114 7e00a000 24 7ec11000 30
"$temporary/platform" "$temporary/pi4-asb-long.dtb" 0 pi4-asb-long
cp "$root/boot/rpi/firmware/bcm2711-rpi-4-b.dtb" "$temporary/pi4-asb-page.dtb"
fdtput -t x "$temporary/pi4-asb-page.dtb" "$pm_path" reg 7e100000 114 7e00a000 24 7ec11fe0 20
"$temporary/platform" "$temporary/pi4-asb-page.dtb" 0 pi4-asb-page
cp "$root/boot/rpi/firmware/bcm2711-rpi-4-b.dtb" "$temporary/pi4-asb-renamed.dtb"
fdtput -t s "$temporary/pi4-asb-renamed.dtb" "$pm_path" reg-names pm asb other
"$temporary/platform" "$temporary/pi4-asb-renamed.dtb" 0 pi4-asb-renamed
# The Pi 4 tree with a reset on the pm node, and a second node that names
# the same four clocks as the pm node. The board code leaves the clocks out of
# the pm node's plan only, and plans the pm node's reset.
cp "$root/boot/rpi/firmware/bcm2711-rpi-4-b.dtb" "$temporary/pi4-pm-other.dtb"
fdtput -t x "$temporary/pi4-pm-other.dtb" "$pm_path" resets \
    "$(fdtget -t x "$temporary/pi4-pm-other.dtb" /soc/firmware/reset phandle)" 0
fdtput -c "$temporary/pi4-pm-other.dtb" /soc/pm-twin
fdtput -t s "$temporary/pi4-pm-other.dtb" /soc/pm-twin compatible test,pm-twin
fdtput -t x "$temporary/pi4-pm-other.dtb" /soc/pm-twin clocks \
    $(fdtget -t x "$temporary/pi4-pm-other.dtb" "$pm_path" clocks)
"$temporary/platform" "$temporary/pi4-pm-other.dtb" 0 pi4-pm-other
# The Pi 4 tree with a reset line on the GENET PHY: line 1 of the firmware
# GPIO expander, active low. GENET waits for the expander's GPIO kind, and its
# driver sets the line itself.
phy_path=$(fdtget -t s "$root/boot/rpi/firmware/bcm2711-rpi-4-b.dtb" /__symbols__ phy1)
expgpio=$(fdtget -t x "$root/boot/rpi/firmware/bcm2711-rpi-4-b.dtb" /soc/firmware/gpio phandle)
cp "$root/boot/rpi/firmware/bcm2711-rpi-4-b.dtb" "$temporary/pi4-genet-reset.dtb"
fdtput -t x "$temporary/pi4-genet-reset.dtb" "$phy_path" reset-gpios "$expgpio" 1 1
"$temporary/platform" "$temporary/pi4-genet-reset.dtb" 0 pi4-genet-reset
"$temporary/platform" "$root/boot/rpi/firmware/bcm2712-rpi-5-b.dtb" 0 pi5
"$temporary/platform" "$root/boot/rpi/firmware/bcm2712-rpi-cm5-cm5io.dtb" 0 cm5
# The Pi 4 tree with the vali-v3d overlay merged and the memory node of a
# board with 8 GiB. The V3D sits on /v3dbus, which has one address cell and a
# 16 GiB dma-ranges window. The bus must publish, and the V3D must reach the
# RAM above 4 GiB.
dtc -@ -q -I dts -O dtb -o "$temporary/vali-v3d.dtbo" "$root/boot/rpi/firmware/overlays/vali-v3d.dts"
fdtoverlay -i "$root/boot/rpi/firmware/bcm2711-rpi-4-b.dtb" -o "$temporary/pi4-v3d.dtb" "$temporary/vali-v3d.dtbo"
fdtput -t x "$temporary/pi4-v3d.dtb" /memory@0 reg \
    0 0 0x3b400000 0 0x40000000 0xbc000000 1 0 0x80000000 1 0x80000000 0x80000000
"$temporary/platform" "$temporary/pi4-v3d.dtb" 0 pi4-v3d
# The Compute Module 5 tree with the vali-v3d overlay merged. The V3D sits on
# /axi there. It must be published with a DMA description, or the module
# cannot open its DMA context.
fdtoverlay -i "$root/boot/rpi/firmware/bcm2712-rpi-cm5-cm5io.dtb" -o "$temporary/cm5-v3d.dtb" \
    "$temporary/vali-v3d.dtbo"
"$temporary/platform" "$temporary/cm5-v3d.dtb" 0 cm5-v3d
# The Pi 4 and the Compute Module 5 trees with their display overlay merged,
# as an image of the read-only display check (testing/target/hvsprobe) loads
# it. The bus must still publish, with the scaler and the HDMI pixel valves
# on it.
for board in pi4 pi5; do
    dtc -@ -q -I dts -O dtb -o "$temporary/vali-display-$board.dtbo" \
        "$root/boot/rpi/firmware/overlays/vali-display-$board.dts"
done
fdtoverlay -i "$root/boot/rpi/firmware/bcm2711-rpi-4-b.dtb" -o "$temporary/pi4-display.dtb" \
    "$temporary/vali-display-pi4.dtbo"
"$temporary/platform" "$temporary/pi4-display.dtb" 0 pi4-display
fdtoverlay -i "$root/boot/rpi/firmware/bcm2712-rpi-cm5-cm5io.dtb" -o "$temporary/cm5-display.dtb" \
    "$temporary/vali-display-pi5.dtbo"
"$temporary/platform" "$temporary/cm5-display.dtb" 0 cm5-display
# The Compute Module 5 tree with only the scaler enabled. The scaler names
# the interrupt controller "disp_intr", which stays disabled. The bus must
# publish without the scaler, and with every other device.
cp "$root/boot/rpi/firmware/bcm2712-rpi-cm5-cm5io.dtb" "$temporary/cm5-scaler-only.dtb"
fdtput -t s "$temporary/cm5-scaler-only.dtb" \
    "$(fdtget -t s "$temporary/cm5-scaler-only.dtb" /__symbols__ hvs)" status okay
"$temporary/platform" "$temporary/cm5-scaler-only.dtb" 0 cm5-scaler-only

if [[ $mutation_check == 1 ]]; then
    python3 - "$root" "$temporary" <<'PYTHON'
from pathlib import Path
import sys

root = Path(sys.argv[1])
output = Path(sys.argv[2])
source = (root / "librt/libfdt/bcm2712.c").read_text()
mutations = {
    "ignore-soc": ('if (!FdtStringListContains(path->RootCompatible, path->RootCompatibleLength, "brcm,bcm2712")) {',
                   "if (0) {"),
    "ignore-address-cells": ("path->BusAddressCells != 1 ||", ""),
    "ignore-size-cells": ("path->BusSizeCells != 1 ||", ""),
    "ignore-simple-bus": ('!FdtStringListContains(path->BusCompatible, path->BusCompatibleLength, "simple-bus")', "0"),
    "accept-empty-block": ("path->RegisterLength == 0 ||", ""),
    "window-starts-late": ("path->RegisterBase < __BCM2712_SOC_CPU_BASE ||", "path->RegisterBase <= __BCM2712_SOC_CPU_BASE ||"),
    "ignore-window-end": ("path->RegisterBase - __BCM2712_SOC_CPU_BASE >= __BCM2712_SOC_CPU_LENGTH) {", "0) {"),
    "ignore-block-end": ("if (path->RegisterLength > __BCM2712_SOC_CPU_LENGTH - offset) {", "if (0) {"),
    "mailbox-unlimited": ("limit = __BCM2712_VIDEOCORE_DMA_LIMIT;", "limit = __BCM2712_SOC_DMA_LIMIT;"),
    "unlimited-dma": (".ChildLimit = limit", ".ChildLimit = UINT64_MAX"),
    "missing-route": ("        .State = FdtDmaPropertyIdentity", "        .State = FdtDmaPropertyAbsent"),
}
for name, (before, after) in mutations.items():
    if source.count(before) != 1:
        raise SystemExit(f"mutation anchor missing: {name}")
    (output / f"{name}.c").write_text(source.replace(before, after))
PYTHON
    for mutation in ignore-soc ignore-address-cells ignore-size-cells ignore-simple-bus accept-empty-block \
                    window-starts-late ignore-window-end ignore-block-end mailbox-unlimited unlimited-dma \
                    missing-route; do
        clang "${flags[@]}" -I "$root/librt/libfdt" "-DFDT_BCM2712_SOURCE=\"$temporary/$mutation.c\"" \
            "$root/testing/firmware/platform_bus_test.c" "$root/librt/libfdt/parser.c" \
            "$root/services/deviced/firmware/bindings/pci.c" "$root/services/deviced/firmware/boards/bcm.c" \
            -o "$temporary/$mutation"
        if "$temporary/$mutation" "$root/boot/rpi/firmware/bcm2712-rpi-5-b.dtb" 0 pi5 \
            > "$temporary/$mutation.log" 2>&1; then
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

    # Controller, firmware node, hold-back, regulator, supply, device reset,
    # interrupt lease, clock minimum rate and firmware display stop mutations.
    # Each one must be caught by a CHECK in platform_controller_test.inc,
    # firmware_node_test.inc, platform_runtime_test.inc,
    # platform_supply_test.inc, platform_reset_test.inc or
    # platform_display_test.inc.
    python3 - "$root" "$temporary" <<'PYTHON'
from pathlib import Path
import sys

root = Path(sys.argv[1])
output = Path(sys.argv[2])
mutations = {
    "route-wrong-clock": ("services/deviced/firmware/bindings/controllers.c",
                          ".ControllerClock = rules[i].ControllerClock", ".ControllerClock = rules[i].ControllerClock - 1"),
    "route-accepts-ambiguous": ("services/deviced/firmware/bindings/controllers.c",
                                "        if (search.Count > 1) {\n            ERROR(\"__ResolveRoutes",
                                "        if (0) {\n            ERROR(\"__ResolveRoutes"),
    "client-ignores-mboxes": ("services/deviced/firmware/bindings/controllers.c",
                              "        if (mailbox.NodeOffset != search->Device) {", "        if (1) {"),
    "client-child-accepts-ambiguous": ("services/deviced/firmware/bindings/controllers.c",
                                       "    if (search.Count > 1) {\n        ERROR(\"__FindClientChild",
                                       "    if (0) {\n        ERROR(\"__FindClientChild"),
    "node-offset-unchecked": ("services/deviced/firmware/tree/node.c",
                              "    if (offset > measure.Position) {", "    if (0) {"),
    "node-no-size-limit": ("services/deviced/firmware/tree/node.c",
                           "    if (measure.Position > DEVICE_FIRMWARE_NODE_MAX_LENGTH) {", "    if (0) {"),
    "node-disabled-child-enabled": ("services/deviced/firmware/tree/node.c",
                                    "    if (!child->Disabled) {", "    if (1) {"),
    "read-accepts-length-change": ("librt/libddk/system/devices/firmware-node.c",
                                   "    if (request->Length != length) {", "    if (0) {"),
    "read-keeps-failed-description": ("librt/libddk/system/devices/firmware-node.c",
                                      "error:\n    free(data);\n    return status;",
                                      "error:\n    return status;"),
    "parse-accepts-duplicates": ("librt/libddk/system/devices/firmware-node.c",
                                 "            if (!strcmp(__RecordName(&result, earlier), __RecordName(&result, offset))) {",
                                 "            if (0) {"),
    "node-set-depth-unlimited": ("services/deviced/firmware/tree/node.c",
                                 "    if (level > walk->Depth) {", "    if (0) {"),
    "node-set-depth-unchecked": ("services/deviced/firmware/tree/node.c",
                                 "    if (visit == NULL || depth > DEVICE_FIRMWARE_NODE_MAX_DEPTH) {",
                                 "    if (visit == NULL) {"),
    "node-set-disabled-enabled": ("services/deviced/firmware/tree/node.c",
                                  "    if (!node->Disabled && !node->ParentDisabled) {", "    if (1) {"),
    "node-set-parent-disabled-ignored": ("services/deviced/firmware/tree/node.c",
                                         "    if (!node->Disabled && !node->ParentDisabled) {",
                                         "    if (!node->Disabled) {"),
    "node-set-wrong-parent": ("services/deviced/firmware/tree/node.c",
                              "walk->Indexes[level - 1]", "walk->Indexes[0]"),
    "node-set-malformed-kept": ("services/deviced/firmware/tree/node.c",
                                "    if (node->Malformed) {", "    if (0) {"),
    "node-set-no-reg-flag": ("services/deviced/firmware/tree/node.c",
                             "    if (node->Reg != NULL) {", "    if (0) {"),
    "node-set-answers-version-1": ("services/deviced/firmware/tree/node.c",
                                   "    if (depth == 0) {\n        return __EmitNode(",
                                   "    if (1) {\n        return __EmitNode("),
    "firmware-node-depth-dropped": ("services/deviced/dependency/consumer/requests.c",
                                    "        consumer->Node,\n        request->Depth,",
                                    "        consumer->Node,\n        0,"),
    "firmware-node-not-routed": ("services/deviced/dependency/consumer/requests.c",
        "        case OSIOCTLREQUEST_FIRMWARE_NODE:",
        "        case OSIOCTLREQUEST_FIRMWARE_NODE + 1:"),
    "firmware-node-size-unchecked": ("services/deviced/dependency/consumer/requests.c",
        "    if (buffer == NULL || length != sizeof(struct DeviceFirmwareNodeRequest)) {",
        "    if (buffer == NULL) {"),
    "firmware-node-data-kept": ("services/deviced/dependency/consumer/requests.c",
        "    memset(&request->Data[0], 0, sizeof(request->Data));\n",
        ""),
    "firmware-node-of-tree-root": ("services/deviced/dependency/consumer/requests.c",
        "        consumer->Node,\n        request->Depth,",
        "        0,\n        request->Depth,"),
    "firmware-node-offset-dropped": ("services/deviced/dependency/consumer/requests.c",
        "        request->Offset,\n        &request->Data[0],",
        "        0,\n        &request->Data[0],"),
    "firmware-node-needs-prepare": ("services/deviced/dependency/consumer/requests.c",
        "            return __RequestFirmwareNode(consumer, deviceId, buffer, length);",
        "            if (!DmConsumerIsPrepared(consumer)) {\n                return OS_EBUSY;\n            }\n            return __RequestFirmwareNode(consumer, deviceId, buffer, length);"),
    "plan-refuses-phy-handle": ("services/deviced/firmware/bindings/dependencies.c",
                                "    return __PlatformRecordDependencies(tree, resource, plan);\n}",
                                "    uint32_t length;\n    if (FdtProperty(&resource->View, \"phy-handle\", &length) != NULL) {\n        return OS_ENOTSUPPORTED;\n    }\n    return __PlatformRecordDependencies(tree, resource, plan);\n}"),
    "plan-refuses-phys": ("services/deviced/firmware/bindings/dependencies.c",
                          "    return __PlatformRecordDependencies(tree, resource, plan);\n}",
                          "    uint32_t length;\n    if (FdtProperty(&resource->View, \"phys\", &length) != NULL) {\n        return OS_ENOTSUPPORTED;\n    }\n    return __PlatformRecordDependencies(tree, resource, plan);\n}"),
    "plan-refuses-assigned-clocks": ("services/deviced/firmware/bindings/dependencies.c",
                                     "    return __PlatformRecordDependencies(tree, resource, plan);\n}",
                                     "    uint32_t length;\n    if (FdtProperty(&resource->View, \"assigned-clocks\", &length) != NULL) {\n        return OS_ENOTSUPPORTED;\n    }\n    return __PlatformRecordDependencies(tree, resource, plan);\n}"),
    "plan-gpio-self-line": ("services/deviced/firmware/bindings/dependencies.c",
                            "        if (!__PlatformInSubtree(walk->Tree, walk->Device, line.Controller)) {",
                            "        if (1) {"),
    "plan-gpio-hog-decoded": ("services/deviced/firmware/bindings/dependencies.c",
                              "    if (node->Disabled || node->ParentDisabled || FdtProperty(&node->View, \"gpio-hog\", &length) != NULL) {",
                              "    if (node->Disabled || node->ParentDisabled) {"),
    "plan-gpio-disabled-node": ("services/deviced/firmware/bindings/dependencies.c",
                                "    if (node->Disabled || node->ParentDisabled || FdtProperty(&node->View, \"gpio-hog\", &length) != NULL) {",
                                "    if (FdtProperty(&node->View, \"gpio-hog\", &length) != NULL) {"),
    "plan-gpio-short-depth": ("services/deviced/firmware/bindings/dependencies.c",
                              "FdtNodeSetVisit(tree, device->NodeOffset, DEVICE_FIRMWARE_NODE_MAX_DEPTH, __PlatformGpioNode",
                              "FdtNodeSetVisit(tree, device->NodeOffset, 2, __PlatformGpioNode"),
    "plan-gpio-not-planned": ("services/deviced/firmware/bindings/dependencies.c",
                              "    // The GPIO lines of the device and the nodes below it come last.\n    status = __PlatformGpioLines(tree, FdtTreeNode(tree, node), &ldeps);",
                              "    // The GPIO lines of the device and the nodes below it come last.\n    status = OS_EOK;"),
    "lines-owner-accepts-ended": ("services/deviced/dependency/controller/gpio.c",
                                  "    return controller->State == DmControllerWorking && dependency->Kind == FdtPlatformGpio;",
                                  "    return dependency->Kind == FdtPlatformGpio;"),
    "lines-acquire-no-user": ("services/deviced/dependency/controller/gpio.c",
                              "    } else {\n        controller->GpioUsers++;\n    }", "    }"),
    "lines-release-keeps-user": ("services/deviced/dependency/controller/gpio.c",
                                 "    } else {\n        controller->GpioUsers--;\n    }", "    }"),
    "lines-kind-no-owner": ("services/deviced/dependency/controller/controller.c",
                            "        status = DmGpioLinesRegister(controller, nodes.GpioNode);",
                            "        status = OS_EOK;"),
    "lines-disable-keeps-owner": ("services/deviced/dependency/controller/controller.c",
                                  "    if (kinds & DEVICE_CONTROLLER_GPIO) {\n        status = DmGpioLinesUnregister(controller);\n        if (status != OS_EOK) {\n            return status;\n        }",
                                  "    if (kinds & DEVICE_CONTROLLER_GPIO) {\n        status = OS_EOK;\n        if (status != OS_EOK) {\n            return status;\n        }"),
    "line-not-routed": ("services/deviced/dependency/consumer/requests.c",
                        "        case OSIOCTLREQUEST_GPIO_LINE:\n            // DmConsumerGpioLine",
                        "        case OSIOCTLREQUEST_GPIO_LINE + 1:\n            // DmConsumerGpioLine"),
    "line-polarity-ignored": ("services/deviced/dependency/consumer/gpio-line.c",
                              "DM_GPIO_OUTPUT, request->Level ^ activeLow);", "DM_GPIO_OUTPUT, request->Level);"),
    "line-set-polarity-ignored": ("services/deviced/dependency/consumer/gpio-line.c",
                                  "            return DmGpioSetValue(line->Controller, line->Line, request->Level ^ activeLow);",
                                  "            return DmGpioSetValue(line->Controller, line->Line, request->Level);"),
    "line-read-polarity-ignored": ("services/deviced/dependency/consumer/gpio-line.c",
                                   "                request->Level = level ^ activeLow;", "                request->Level = level;"),
    "line-regulator-allowed": ("services/deviced/dependency/consumer/gpio-line.c",
                               "    if (regulator) {", "    if (0) {"),
    "line-disabled-node-allowed": ("services/deviced/dependency/consumer/gpio-line.c",
                                   "    if (search.State != __GpioLineNodeFound || !search.Enabled) {",
                                   "    if (search.State != __GpioLineNodeFound) {"),
    "line-any-property": ("services/deviced/dependency/consumer/gpio-line.c",
                          "        !__GpioLineIsProperty(&request->Property[0])) {", "        0) {"),
    "line-version-unchecked": ("services/deviced/dependency/consumer/gpio-line.c",
                               "    if (request == NULL || length != sizeof(struct DeviceGpioLineRequest) ||\n        request->Version != DEVICE_GPIO_LINE_VERSION) {",
                               "    if (request == NULL || length != sizeof(struct DeviceGpioLineRequest)) {"),
    "line-operation-unchecked": ("services/deviced/dependency/consumer/gpio-line.c",
                                 "        case DeviceGpioLineGetLevel:\n            return OS_EOK;\n        default:",
                                 "        default:\n            return OS_EOK;\n        case DeviceGpioLineGetLevel:"),
    "line-entry-not-required": ("services/deviced/dependency/consumer/prepare.c",
                                "          \"device (%u)\", consumer->Node, line, controller, property, node, OS_EPERMISSIONS);\n    return OS_EPERMISSIONS;",
                                "          \"device (%u)\", consumer->Node, line, controller, property, node, OS_EPERMISSIONS);\n    return OS_EOK;"),
    "line-regulator-unknown": ("services/deviced/dependency/owners/regulator.c",
                               "                __RegulatorLineIs(&regulator->Description.Selector, controller, line)) {\n                return 1;",
                               "                __RegulatorLineIs(&regulator->Description.Selector, controller, line)) {\n                return 0;"),
    "line-ddk-wrong-request": ("librt/libddk/system/devices/gpio-line.c",
                               "        OSIOCTLREQUEST_GPIO_LINE,", "        OSIOCTLREQUEST_CLOCK_RATE,"),
    "line-ddk-depth-not-sent": ("librt/libddk/system/devices/gpio-line.c",
                                "    request->Depth = line->Depth;\n", ""),
    "line-ddk-entry-not-sent": ("librt/libddk/system/devices/gpio-line.c",
                                "    request->Entry = line->Entry;\n", ""),
    "read-sends-no-depth": ("librt/libddk/system/devices/firmware-node.c",
                            "        request->Depth = depth;\n", ""),
    "read-tree-depth-unchecked": ("librt/libddk/system/devices/firmware-node.c",
                                  "    if (depth == 0 || depth > DEVICE_FIRMWARE_NODE_MAX_DEPTH) {", "    if (0) {"),
    "parse-tree-accepts-wrong-parent": ("librt/libddk/system/devices/firmware-node.c",
                                        "        record->Parent != walk->LastAtDepth[record->Depth - 1] ||\n", ""),
    "parse-tree-accepts-deep-node": ("librt/libddk/system/devices/firmware-node.c",
                                     "    if (record->Depth == 0 || record->Depth > walk->Depth ||",
                                     "    if (record->Depth == 0 ||"),
    "parse-tree-accepts-first-parent": ("librt/libddk/system/devices/firmware-node.c",
                                        "        if (record->Parent != DEVICE_FIRMWARE_NODE_NO_PARENT || record->Depth != 0) {",
                                        "        if (0) {"),
    "parse-tree-branch-kept": ("librt/libddk/system/devices/firmware-node.c",
                               "        walk->LastAtDepth[level] = DEVICE_FIRMWARE_NODE_NO_PARENT;\n    }\n    walk->Offset",
                               "    }\n    walk->Offset"),
    "parse-tree-accepts-trailing": ("librt/libddk/system/devices/firmware-node.c",
                                    "    if (walk.Offset != header.Length) {", "    if (0) {"),
    "parse-tree-unterminated-name": ("librt/libddk/system/devices/firmware-node.c",
                                     "    if (memchr(name, 0, record.NameLength) != name + record.NameLength - 1) {",
                                     "    if (0) {"),
    "parse-tree-node-description-unchecked": ("librt/libddk/system/devices/firmware-node.c",
                                              "    status = DeviceFirmwareNodeParse(name + nameSize, record.Length, &description);\n    if (status != OS_EOK) {",
                                              "    status = DeviceFirmwareNodeParse(name + nameSize, record.Length, &description);\n    if (0) {"),
    "parse-find-accepts-twins": ("librt/libddk/system/devices/firmware-node.c",
                                 "            if (found && result.Index != candidate.Index) {", "            if (0) {"),
    "parse-find-zero-phandle": ("librt/libddk/system/devices/firmware-node.c",
                                "    if (phandle == 0 || phandle == 0xFFFFFFFFU) {", "    if (0) {"),
    "parse-find-first-name-only": ("librt/libddk/system/devices/firmware-node.c",
                                   "    static const char* const names[] = { \"phandle\", \"linux,phandle\" };",
                                   "    static const char* const names[] = { \"phandle\" };"),
    "parse-node-at-first": ("librt/libddk/system/devices/firmware-node.c",
                            "    } while (result.Index != index);", "    } while (0);"),
    "parse-reg-size-from-address": ("librt/libddk/system/devices/firmware-node.c",
                                    "    *size = __ReadCells(reg + node->ParentAddressCells * 4, node->ParentSizeCells);",
                                    "    *size = __ReadCells(reg, node->ParentSizeCells);"),
    "parse-reg-no-length-check": ("librt/libddk/system/devices/firmware-node.c",
                                  "    if (length == 0 || length % entrySize != 0) {", "    if (0) {"),
    "parse-reg-wide-cells": ("librt/libddk/system/devices/firmware-node.c",
                             "    if (node->ParentAddressCells == 0 || node->ParentAddressCells > 2 || node->ParentSizeCells > 2) {",
                             "    if (node->ParentAddressCells == 0) {"),
    "parse-reg-high-half-lost": ("librt/libddk/system/devices/firmware-node.c",
                                 "        value = (value << 32) | DDKReadBe32(bytes + 4 * i);",
                                 "        value = DDKReadBe32(bytes + 4 * i);"),
    "no-hold-back": ("services/deviced/dependency/consumer/waiting.c",
                     "    return missing != 0;\n}", "    return 0;\n}"),
    "disable-ignores-users": ("services/deviced/dependency/controller/controller.c",
                              "    if ((kinds & DEVICE_CONTROLLER_GPIO) &&\n        (controller->GpioUsers != 0 || DmGpioLinesUsers(controller) != 0)) {",
                              "    if (0) {"),
    "stop-running-clock": ("services/deviced/dependency/controller/clock-owner.c",
                           "        if (!enabled) {", "        if (1) {"),
    "call-ended-controller": ("services/deviced/dependency/controller/calls.c",
                              "    if (!DmControllerIsWorking(controller)) {\n        return OS_ENOTCONNECTED;\n    }\n\n    *request",
                              "    *request"),
    "no-deadline": ("librt/libddk/system/ipc/request-wait.c",
                    "if (!__TimeBefore(&now, deadline)) {", "if (0) {"),
    "supply-ignore-opt-out": ("services/deviced/dependency/consumer/prepare.c",
                              "!(managed & (1U << index))", "1"),
    "regulator-flag-polarity": ("services/deviced/firmware/bindings/regulators.c",
                                "    regulator->Enable.ActiveLow = activeHigh ? 0 : 1;\n\n    return __RegulatorOptionalScalar(node, \"off-on-delay-us\"",
                                "    (void)activeHigh;\n\n    return __RegulatorOptionalScalar(node, \"off-on-delay-us\""),
    "regulator-no-settling": ("services/deviced/dependency/owners/regulator.c",
                              "return __RegulatorWaitUs(regulator, description->SettlingTimeUs);", "return OS_EOK;"),
    "regulator-no-off-on-delay": ("services/deviced/dependency/owners/regulator.c",
                                  "if (on && description->OffOnDelayUs != 0) {", "if (0) {"),
    "regulator-unknown-off-time-no-delay": ("services/deviced/dependency/owners/regulator.c",
                                            "            return __RegulatorWaitUs(regulator, regulator->Description.OffOnDelayUs);",
                                            "            return OS_EOK;"),
    "regulator-off-fails-without-clock": ("services/deviced/dependency/owners/regulator.c",
                                          "            regulator->OffTime = DmRegulatorOffTimeUnknown;\n            return OS_EOK;",
                                          "            regulator->OffTime = DmRegulatorOffTimeUnknown;\n            return OS_EUNKNOWN;"),
    "release-without-binding-job": ("services/deviced/dependency/consumer/waiting.c",
                                    "              deviceId);\n        return;\n    }",
                                    "              deviceId);\n    }"),
    "free-controller-with-clock-users": ("services/deviced/dependency/controller/controller.c",
                                         "        __ControllerEnd(controller, \"its clock nodes could not be unregistered\");\n        return status;\n    }",
                                         "    }"),
    "unregister-ignores-clock-users": ("services/deviced/dependency/controller/clock-owner.c",
                                       "        if (users != 0) {", "        if (0) {"),
    "fixed-clock-zero-rate": ("services/deviced/firmware/bindings/dependencies.c",
                              "    if (frequency == 0) {", "    if (0) {"),
    "fixed-clock-any-node": ("services/deviced/firmware/bindings/dependencies.c",
                             "    if (!FdtCompatible(node, \"fixed-clock\")) {", "    if (0) {"),
    "pins-without-default": ("services/deviced/firmware/bindings/dependencies.c",
                             "        if (names != NULL) {\n            FDT_DECODE_ERROR(\"__PlatformPins: node %u has no default pinctrl state",
                             "        if (0) {\n            FDT_DECODE_ERROR(\"__PlatformPins: node %u has no default pinctrl state"),
    "regulator-accepts-early": ("services/deviced/dependency/owners/regulator.c",
                                "    if (regulator->Description.Enable.Present &&\n        !DmGpioIsReady(",
                                "    if (0 &&\n        !DmGpioIsReady("),
    "regulator-start-up-no-rollback": ("services/deviced/dependency/owners/regulator.c",
                                       "        rollback = __RegulatorSetOutput(regulator, 0);",
                                       "        rollback = OS_EOK;"),
    "release-leaves-on": ("services/deviced/dependency/owners/regulator.c",
                          "if (regulatorToken->On && regulator->OnRequests == 1 && __RegulatorCanSwitchOff(regulator)) {", "if (0) {"),
    "loud-plan-collect": ("services/deviced/dependency/consumer/plan.c",
                          "    FdtDecodeQuietBegin();\n    status = __PlanDecode(consumer, &plan);\n    FdtDecodeQuietEnd();",
                          "    status = __PlanDecode(consumer, &plan);"),
    "broken-plan-no-reason": ("services/deviced/dependency/consumer/plan.c",
                              "    status = __PlanDecode(consumer, &discarded);",
                              "    (void)discarded;\n    status = consumer->PlanStatus;"),
    "stored-plan-short": ("services/deviced/dependency/consumer/plan.c",
                          "    consumer->PlanCount = plan.Count;", "    consumer->PlanCount = plan.Count - 1;"),
    "notice-every-waiting": ("services/deviced/bus/platform/lifecycle/waiting.c",
                             "if (!DmDriverAnyMatches(&identification)) {", "if (0) {"),
    "regulator-gpio-unsupported": ("services/deviced/dependency/owners/regulator.c",
                                   "            return DmOwnerDriverResult(status);\n        }\n        return OS_EOK;\n    }\n\n"
                                   "    status = DmGpioSetValue(line->Line.Controller, line->Line.Line, value);\n"
                                   "    if (status != OS_EOK) {\n        return DmOwnerDriverResult(status);",
                                   "            return status;\n        }\n        return OS_EOK;\n    }\n\n"
                                   "    status = DmGpioSetValue(line->Line.Controller, line->Line.Line, value);\n"
                                   "    if (status != OS_EOK) {\n        return status;"),
    "regulator-selector-unsupported": ("services/deviced/dependency/owners/regulator.c",
                                       "regulator->Name, status, DmOwnerDriverResult(status));\n        return DmOwnerDriverResult(status);",
                                       "regulator->Name, status, DmOwnerDriverResult(status));\n        return status;"),
    "clock-unsupported-passed": ("services/deviced/dependency/controller/clock-owner.c",
                                 "    status = DmControllerClockGetRate(node->Controller, state->Clock, rate);\n"
                                 "    usched_mtx_unlock(&node->Controller->OperationLock);\n"
                                 "    if (status != OS_EOK) {\n        return DmOwnerDriverResult(status);\n    }",
                                 "    status = DmControllerClockGetRate(node->Controller, state->Clock, rate);\n"
                                 "    usched_mtx_unlock(&node->Controller->OperationLock);\n"
                                 "    if (status != OS_EOK) {\n        return status;\n    }"),
    # The minimum rate request, from the libddk wrapper to the request sent
    # to the controller driver.
    "min-rate-unsupported-passed": ("services/deviced/dependency/controller/clock-owner.c",
        "    status = DmControllerClockSetMinRate(node->Controller, state->Clock, minimum, rate);\n"
        "    usched_mtx_unlock(&node->Controller->OperationLock);\n"
        "    if (status != OS_EOK) {\n        return DmOwnerDriverResult(status);\n    }",
        "    status = DmControllerClockSetMinRate(node->Controller, state->Clock, minimum, rate);\n"
        "    usched_mtx_unlock(&node->Controller->OperationLock);\n"
        "    if (status != OS_EOK) {\n        return status;\n    }"),
    "min-rate-not-sent": ("services/deviced/dependency/controller/calls.c",
        "    sent = ctt_clock_set_min_rate(\n        GetGrachtClient(),\n        &request.Message.base,\n        controller->Target.DeviceId,\n        clock,\n        minimum\n    );",
        "    sent = ctt_clock_set_min_rate(\n        GetGrachtClient(),\n        &request.Message.base,\n        controller->Target.DeviceId,\n        clock,\n        1\n    );"),
    "min-rate-read-instead": ("services/deviced/dependency/consumer/prepare.c",
        "    return prepared->Owner->Operations->ClockSetMinRate(prepared->Owner->Context, prepared->Token, minimum, rate);",
        "    return prepared->Owner->Operations->ClockRate(prepared->Owner->Context, prepared->Token, rate);"),
    "min-rate-zero-accepted": ("services/deviced/dependency/consumer/clock.c",
        "        request->Reserved != 0 || request->Rate == 0) {",
        "        request->Reserved != 0) {"),
    "min-rate-before-prepare": ("services/deviced/dependency/consumer/clock.c",
        "    status = DmConsumerRequirePreparedBy(consumer, principal, \"clock minimum rate request\");\n"
        "    if (status != OS_EOK) {\n        return status;\n    }",
        ""),
    "min-rate-not-routed": ("services/deviced/dependency/consumer/requests.c",
        "        case OSIOCTLREQUEST_CLOCK_MIN_RATE:\n            return __RequestClockMinRate(consumer, deviceId, principal, buffer, length, rules);\n",
        ""),
    "min-rate-ddk-wrong-request": ("librt/libddk/system/devices/clock.c",
        "        OSIOCTLREQUEST_CLOCK_MIN_RATE,", "        OSIOCTLREQUEST_CLOCK_RATE,"),
    "min-rate-ddk-slower-accepted": ("librt/libddk/system/devices/clock.c",
        "    if (request.Rate < hz) {", "    if (0) {"),
    "interrupt-parent-controller-only": ("services/deviced/firmware/tree/resources.c",
                                         "        node->InterruptParent = nodes[index - 1].HasInterruptCells ?",
                                         "        node->InterruptParent = nodes[index - 1].IsInterruptController ?"),
    # Stage 3 of the deviced lock rework: no request to a driver and no sleep
    # with the dependency lock or a bus lock held.
    "request-under-dependency-lock": ("services/deviced/dependency/consumer/requests.c",
        "    status = __RequestDependencies(consumer, deviceId, principal, request, buffer, length, rules);\n    DmDependencyLock();",
        "    DmDependencyLock();\n    status = __RequestDependencies(consumer, deviceId, principal, request, buffer, length, rules);"),
    "firmware-stop-not-counted": ("services/deviced/dependency/controller/firmware.c",
        "    status = DmControllerCallBegin(controller);\n    DmDependencyUnlock();\n    if (status != OS_EOK) {\n        return status;\n    }\n",
        "    DmDependencyUnlock();\n"),
    "firmware-stop-count-kept-on-failure": ("services/deviced/dependency/controller/firmware.c",
        "    DmDependencyLock();\n    DmControllerCallEnd(controller);\n    DmDependencyUnlock();\n    return status;",
        "    DmDependencyLock();\n    if (status == OS_EOK) {\n        DmControllerCallEnd(controller);\n    }\n    DmDependencyUnlock();\n    return status;"),
    "firmware-stop-under-dependency-lock": ("services/deviced/dependency/controller/firmware.c",
        "    usched_mtx_lock(&controller->OperationLock);\n    status = DmControllerFirmwareStopDisplay(controller);\n    usched_mtx_unlock(&controller->OperationLock);\n\n    DmDependencyLock();",
        "    DmDependencyLock();\n    status = DmControllerFirmwareStopDisplay(controller);"),
    "acpi-call-not-counted": ("services/deviced/dependency/controller/gpio.c",
        "    status = DmControllerCallBegin(gpio);\n    DmDependencyUnlock();",
        "    status = OS_EOK;\n    DmDependencyUnlock();"),
    "acpi-route-count-kept-on-failure": ("services/deviced/dependency/controller/gpio.c",
        "    DmDependencyLock();\n    DmControllerCallEnd(gpio);\n    DmDependencyUnlock();\n    if (status != OS_EOK) {",
        "    DmDependencyLock();\n    if (status == OS_EOK) {\n        DmControllerCallEnd(gpio);\n    }\n    DmDependencyUnlock();\n    if (status != OS_EOK) {"),
    "acpi-connect-count-kept-on-failure": ("services/deviced/dependency/controller/gpio.c",
        "    DmControllerCallEnd(gpio);\n    DmDependencyUnlock();\n    return status;",
        "    if (status == OS_EOK) {\n        DmControllerCallEnd(gpio);\n    }\n    DmDependencyUnlock();\n    return status;"),
    "collect-ignores-calls-in-flight": ("services/deviced/dependency/controller/controller.c",
        "    return controller->State == DmControllerEnded && __ControllerUsers(controller) == 0 &&\n           controller->CallsInFlight == 0;",
        "    return controller->State == DmControllerEnded && __ControllerUsers(controller) == 0;"),
    "gpio-line-without-operation-lock": ("services/deviced/dependency/controller/gpio.c",
        "    usched_mtx_lock(&gpio->OperationLock);\n    status = DmControllerGpioSetValue(gpio, line, value);\n    usched_mtx_unlock(&gpio->OperationLock);",
        "    status = DmControllerGpioSetValue(gpio, line, value);"),
    "regulator-delay-under-dependency-lock": ("services/deviced/dependency/owners/regulator.c",
        "    return __RegulatorWaitUntil(regulator, &deadline);\n}",
        "    {\n        oserr_t waited;\n\n        DmDependencyLock();\n        waited = __RegulatorWaitUntil(regulator, &deadline);\n"
        "        DmDependencyUnlock();\n        return waited;\n    }\n}"),
    "regulators-share-one-lock": ("services/deviced/dependency/owners/regulator.c",
        "    usched_mtx_lock(&regulator->OperationLock);\n    if (enable) {\n        status = __RegulatorSwitchOn(regulator, token);\n"
        "    } else {\n        status = __RegulatorSwitchOff(regulator, token);\n    }\n    usched_mtx_unlock(&regulator->OperationLock);",
        "    static struct usched_mtx shared;\n\n"
        "    usched_mtx_lock(&shared);\n    if (enable) {\n        status = __RegulatorSwitchOn(regulator, token);\n"
        "    } else {\n        status = __RegulatorSwitchOff(regulator, token);\n    }\n    usched_mtx_unlock(&shared);"),
    "regulator-switch-without-lock": ("services/deviced/dependency/owners/regulator.c",
        "    usched_mtx_lock(&regulator->OperationLock);\n    if (enable) {\n        status = __RegulatorSwitchOn(regulator, token);\n"
        "    } else {\n        status = __RegulatorSwitchOff(regulator, token);\n    }\n    usched_mtx_unlock(&regulator->OperationLock);",
        "    if (enable) {\n        status = __RegulatorSwitchOn(regulator, token);\n"
        "    } else {\n        status = __RegulatorSwitchOff(regulator, token);\n    }"),
    # Controllers of the ACPI device bus (stage N3): kinds, keys, waits,
    # route answers and connected pins as users.
    "acpi-clock-kind-accepted": ("services/deviced/dependency/controller/controller.c",
        "    if ((body->Kinds & ~__CONTROLLER_ACPI_KINDS) != 0) {", "    if (0) {"),
    "acpi-any-kind-found": ("services/deviced/dependency/controller/controller.c",
        "        if (controller->AcpiPath != NULL && (controller->Kinds & kind) != 0 &&",
        "        if (controller->AcpiPath != NULL &&"),
    "acpi-path-not-compared": ("services/deviced/dependency/controller/controller.c",
        "            strcmp(controller->AcpiPath, path) == 0) {", "            1) {"),
    "acpi-never-waits": ("services/deviced/dependency/consumer/waiting.c",
        "    return controller == NULL || controller->State != DmControllerWorking;",
        "    return 0;"),
    "acpi-route-any-kind": ("services/deviced/dependency/controller/gpio.c",
        "    if (kind != __ROUTE_DIRECT) {", "    if (0) {"),
    "acpi-connect-no-user": ("services/deviced/dependency/controller/gpio.c",
        "        } else {\n            gpio->GpioUsers++;\n        }",
        "        }"),
    "acpi-idle-pin-kept": ("services/deviced/dependency/controller/gpio.c",
        "    if (status == OS_ENOENT) {\n        status = OS_ENOTCONNECTED;", "    if (0) {\n        status = OS_ENOTCONNECTED;"),
    "acpi-route-pin-not-sent": ("services/deviced/dependency/controller/calls.c",
        "    sent = ctt_gpio_interrupt_route(\n        GetGrachtClient(),\n        &request.Message.base,\n        controller->Target.DeviceId,\n        pin,\n        flags\n    );",
        "    sent = ctt_gpio_interrupt_route(\n        GetGrachtClient(),\n        &request.Message.base,\n        controller->Target.DeviceId,\n        0,\n        flags\n    );"),
    "controller-not-listed": ("services/deviced/dependency/controller/controller.c",
                              "    controller->Next = g_controllers;\n    g_controllers = controller;\n", ""),
    "manage-after-prepare": ("services/deviced/dependency/consumer/supply.c",
                             "    if (consumer->Preparation != NULL) {\n        WARNING(\"__SupplyRecordManaged",
                             "    if (0) {\n        WARNING(\"__SupplyRecordManaged"),
    "platform-skip-brcm-l2": ("services/deviced/firmware/bindings/platform.c",
                              "    if (__BrcmL2Trigger(resources, &trigger)) {",
                              "    if (0) {"),
    "platform-accept-non-controller": ("services/deviced/firmware/bindings/platform.c",
                                       "    if (!resources->IsInterruptController) {",
                                       "    if (0) {"),
    "platform-l2-unbounded-line": ("services/deviced/firmware/bindings/platform.c",
                                   "        if (line >= __BRCM_L2_INTERRUPT_COUNT) {",
                                   "        if (0) {"),
    "platform-l2-wrong-cells": ("services/deviced/firmware/bindings/platform.c",
                                "        if (resources->InterruptCells != 1) {",
                                "        if (0) {"),
    "platform-l2-wrong-trigger": ("services/deviced/firmware/bindings/platform.c",
                                  "        *trigger = FdtGicTriggerLevelHigh;",
                                  "        *trigger = FdtGicTriggerRisingEdge;"),
    "platform-disabled-controller-stops-bus": ("services/deviced/firmware/bindings/platform.c",
                                               "            if (FdtPhandleIsDisabled(tree, controller)) {",
                                               "            if (0) {"),
    "platform-missing-controller-skipped": ("services/deviced/firmware/tree/resources.c",
                                            "    index = __PhandleIndexFind(tree, phandle);\n"
                                            "    if (index == tree->PhandleCount) {\n        return 0;",
                                            "    index = __PhandleIndexFind(tree, phandle);\n"
                                            "    if (index == tree->PhandleCount) {\n        return 1;"),
    "platform-disabled-parent-ignored": ("services/deviced/firmware/tree/resources.c",
                                         "    return result->Disabled || result->ParentDisabled;",
                                         "    return result->Disabled;"),
    "reset-release-forward": ("services/deviced/dependency/consumer/prepare.c",
        "    for (uint32_t i = preparation->Count; i > 0; i--) {\n        prepared = &preparation->Dependencies[i - 1];",
        "    for (uint32_t i = 1; i <= preparation->Count; i++) {\n        prepared = &preparation->Dependencies[i - 1];"),
    "reset-acquire-backward": ("services/deviced/dependency/consumer/prepare.c",
        "    for (uint32_t i = 0; i < preparation->Count; i++) {\n        prepared = &preparation->Dependencies[i];\n        if (!__IsOwnReset",
        "    for (uint32_t i = preparation->Count; i > 0; i--) {\n        prepared = &preparation->Dependencies[i - 1];\n        if (!__IsOwnReset"),
    "reset-touches-everything": ("services/deviced/dependency/consumer/prepare.c",
        "    return dependency->Kind == FdtPlatformReset && dependency->Consumer == consumer->Node;",
        "    return 1;"),
    "reset-takes-bus-resets": ("services/deviced/dependency/consumer/prepare.c",
        "    return dependency->Kind == FdtPlatformReset && dependency->Consumer == consumer->Node;",
        "    return dependency->Kind == FdtPlatformReset;"),
    "reset-checks-idle": ("services/deviced/dependency/consumer/requests.c",
        "    status = DmConsumerReset(consumer, principal);",
        "    status = rules->Stage.InUse(rules->Stage.Context) ? OS_EBUSY : OS_EOK;\n    if (status == OS_EOK) {\n        status = DmConsumerReset(consumer, principal);\n    }"),
    "reset-any-principal": ("services/deviced/dependency/consumer/prepare.c",
        "    if (preparation->Principal != principal) {\n        ERROR(\"DmConsumerReset",
        "    if (0) {\n        ERROR(\"DmConsumerReset"),
    "reset-before-prepare": ("services/deviced/dependency/consumer/prepare.c",
        "        (preparation->State != DmPreparationComplete && preparation->State != DmPreparationResetting)) {",
        "        0) {"),
    "reset-without-entries": ("services/deviced/dependency/consumer/prepare.c",
        "    if (resets == 0) {",
        "    if (0) {"),
    "stop-releases-twice": ("services/deviced/dependency/consumer/prepare.c",
        "        if (prepared->State == __PreparedDependencyReleased) {\n            preparation->Count--;\n            continue;\n        }\n",
        ""),
    "released-not-marked": ("services/deviced/dependency/consumer/prepare.c",
        "        prepared->State = __PreparedDependencyReleased;",
        "        (void)0;"),
    "failed-reset-still-prepared": ("services/deviced/dependency/consumer/prepare.c",
        "    preparation->State = DmPreparationResetting;\n    status = __ResetRelease",
        "    status = __ResetRelease"),
    "reset-not-completed": ("services/deviced/dependency/consumer/prepare.c",
        "    preparation->State = DmPreparationComplete;\n    return OS_EOK;\n}\n\nstatic oserr_t\n__PreparedDependencyFind",
        "    return OS_EOK;\n}\n\nstatic oserr_t\n__PreparedDependencyFind"),
    "reset-release-keeps-user": ("services/deviced/dependency/consumer/prepare.c",
        "        DmDependencyLock();\n        prepared->Owner->Users--;\n        DmDependencyUnlock();\n        prepared->Token = NULL;",
        "        prepared->Token = NULL;"),
    "reset-acquire-no-user": ("services/deviced/dependency/consumer/prepare.c",
        "        owner->Users++;\n        prepared->Owner = owner;",
        "        prepared->Owner = owner;"),
    "reset-release-failure-ignored": ("services/deviced/dependency/consumer/prepare.c",
        "could not be released (%u)\",\n                  consumer->Node, prepared->PlanIndex, prepared->Owner->Node, status);\n            return status;",
        "could not be released (%u)\",\n                  consumer->Node, prepared->PlanIndex, prepared->Owner->Node, status);\n            continue;"),
    "reset-acquire-failure-ignored": ("services/deviced/dependency/consumer/prepare.c",
        "could not be acquired again (%u)\",\n                  consumer->Node, prepared->PlanIndex, prepared->Owner->Node, status);\n"
        "            DmDependencyLock();\n            prepared->Owner->Users--;\n            DmDependencyUnlock();\n            return status;",
        "could not be acquired again (%u)\",\n                  consumer->Node, prepared->PlanIndex, prepared->Owner->Node, status);\n"
        "            DmDependencyLock();\n            prepared->Owner->Users--;\n            DmDependencyUnlock();\n            continue;"),
    "reset-argument-unchecked": ("services/deviced/dependency/consumer/requests.c",
        "    status = __CheckReservedWord(consumer, \"device reset\", buffer, length);",
        "    status = OS_EOK;"),
    "reset-ddk-wrong-request": ("librt/libddk/system/devices/resources.c",
        "        OSIOCTLREQUEST_DEVICE_RESET,",
        "        OSIOCTLREQUEST_DISPLAY_STOP_FIRMWARE,"),
    "reset-ddk-nonzero-word": ("librt/libddk/system/devices/resources.c",
        "    uint32_t reserved = 0;",
        "    uint32_t reserved = 1;"),
    "reset-not-routed": ("services/deviced/dependency/consumer/requests.c",
        "        case OSIOCTLREQUEST_DEVICE_RESET:\n            return __RequestDeviceReset(consumer, deviceId, principal, buffer, length, rules);\n",
        ""),
    # The interrupt leases that the platform bus shares with the ACPI bus
    # (core/interrupt-leases.c), reached through the platform bus.
    "lease-conflict-ignored": ("services/deviced/core/interrupt-leases.c",
        "    if (DmInterruptLeaseInUse(lease) &&\n        (lease->Allocation",
        "    if (0 &&\n        (lease->Allocation"),
    "lease-second-source": ("services/deviced/core/interrupt-leases.c",
        "        if (i != request->Index && lines->Leases[i].Allocation == request->Allocation) {",
        "        if (0) {"),
    "lease-pending-freed": ("services/deviced/core/interrupt-leases.c",
        "    lease->State = DmInterruptLeasePending;", "    lease->State = DmInterruptLeaseFree;"),
    "lease-busy-attach-retried": ("services/deviced/core/interrupt-leases.c",
        "    if (status == OS_EBUSY) {\n        return OS_EUNKNOWN;", "    if (0) {\n        return OS_EUNKNOWN;"),
    "lease-failed-attach-not-closed": ("services/deviced/core/interrupt-leases.c",
        "    cleanup = DeviceInterruptBusClose(request->Allocation, principal, lines->DeviceId);",
        "    cleanup = OS_EOK;"),
    "lease-attached-as-pending": ("services/deviced/core/interrupt-leases.c",
        "    lease->State = DmInterruptLeaseAttached;", "    lease->State = DmInterruptLeasePending;"),
    "lease-attach-flags-lost": ("services/deviced/core/interrupt-leases.c",
        "        .LineFlags = line->Flags,", "        .LineFlags = 0,"),
    "lease-release-keeps": ("services/deviced/core/interrupt-leases.c",
        "            __LeaseClear(lease);\n        }\n        return OS_EOK;", "        }\n        return OS_EOK;"),
    "lease-attached-cleared-on-close-failure": ("services/deviced/core/interrupt-leases.c",
        "    if (lease == NULL || lease->State == DmInterruptLeaseAttached) {", "    if (lease == NULL) {"),
    "lease-pending-unsupported-kept": ("services/deviced/core/interrupt-leases.c",
        "    if (status != OS_EPERMISSIONS && status != OS_ENOTSUPPORTED) {", "    if (status != OS_EPERMISSIONS) {"),
    "lease-never-in-use": ("services/deviced/core/interrupt-leases.c",
        "        if (DmInterruptLeaseInUse(&leases[i])) {", "        if (0) {"),
    # The cleanup after a driver whose process ended (__NativeDriverLost in
    # platform_runtime_test.inc and __ControllerDriverLost in
    # platform_controller_test.inc).
    "lease-gone-group-kept": ("services/deviced/core/interrupt-leases.c",
        "    if (status == OS_EOK || status == OS_ENOENT) {\n        if (status == OS_ENOENT) {",
        "    if (status == OS_EOK) {\n        if (status == OS_ENOENT) {"),
    "lost-not-in-table": ("services/deviced/bus/platform/requests/device.c",
        "    .Control = __PlatformControl,\n    .DriverLost = __PlatformDriverLost\n",
        "    .Control = __PlatformControl\n"),
    "lost-without-gate": ("services/deviced/dependency/consumer/requests.c",
        "    status = DmConsumerRequestBegin(consumer, rules->Lock, rules->Idle, NULL, NULL);",
        "    status = OS_EOK;"),
    "lost-gate-never-ended": ("services/deviced/dependency/consumer/requests.c",
        "    DmConsumerPreparationEnd(consumer, &rules->Stage);\n    DmConsumerRequestEnd(consumer, rules->Lock, rules->Idle);\n",
        "    DmConsumerPreparationEnd(consumer, &rules->Stage);\n"),
    "lost-gate-skipped": ("services/deviced/dependency/consumer/requests.c",
        "    status = DmConsumerRequestBegin(consumer, rules->Lock, rules->Idle, NULL, NULL);\n"
        "    if (status != OS_EOK) {\n"
        "        ERROR(\"DmConsumerDriverLost: node %u could not be marked busy, its driver's setup stays (%u)\",\n"
        "              consumer->Node, status);\n        return;\n    }\n\n"
        "    // No more requests go to the ended driver.\n"
        "    DmDependencyLock();\n    DmControllerEnd(consumer);\n    DmDependencyUnlock();\n\n"
        "    // Both log what they could not release. The interrupts go first, because\n"
        "    // the preparation is kept while one of them still uses the device.\n"
        "    rules->ReleaseInterrupts(rules->Stage.Context);\n"
        "    DmConsumerPreparationEnd(consumer, &rules->Stage);\n"
        "    DmConsumerRequestEnd(consumer, rules->Lock, rules->Idle);\n",
        "    (void)status;\n"
        "    DmDependencyLock();\n    DmControllerEnd(consumer);\n    DmDependencyUnlock();\n"
        "    rules->ReleaseInterrupts(rules->Stage.Context);\n"
        "    DmConsumerPreparationEnd(consumer, &rules->Stage);\n"),
    "lost-refused-during-removal": ("services/deviced/bus/platform/requests/device.c",
        "    PlatformRequestRules(entry, &rules);\n    DmConsumerDriverLost(&entry->Consumer, &rules);",
        "    if (entry->Bus->State == PlatformBusRemoving) {\n        return;\n    }\n"
        "    PlatformRequestRules(entry, &rules);\n    DmConsumerDriverLost(&entry->Consumer, &rules);"),
    "lost-controller-kept": ("services/deviced/dependency/consumer/requests.c",
        "    DmDependencyLock();\n    DmControllerEnd(consumer);\n    DmDependencyUnlock();",
        "    DmDependencyLock();\n    DmDependencyUnlock();"),
    "lost-lines-kept": ("services/deviced/dependency/consumer/requests.c",
        "    rules->ReleaseInterrupts(rules->Stage.Context);\n", ""),
    "lost-preparation-kept": ("services/deviced/dependency/consumer/requests.c",
        "    DmConsumerPreparationEnd(consumer, &rules->Stage);\n", ""),
    "lost-preparation-under-bus-lock": ("services/deviced/dependency/consumer/requests.c",
        "    DmConsumerPreparationEnd(consumer, &rules->Stage);\n",
        "    usched_mtx_lock(rules->Lock);\n    DmConsumerPreparationEnd(consumer, &rules->Stage);\n"
        "    usched_mtx_unlock(rules->Lock);\n"),
    # The leases go before the preparation, which is kept while one is held.
    "lost-lines-after-preparation": ("services/deviced/dependency/consumer/requests.c",
        "    rules->ReleaseInterrupts(rules->Stage.Context);\n"
        "    DmConsumerPreparationEnd(consumer, &rules->Stage);\n",
        "    DmConsumerPreparationEnd(consumer, &rules->Stage);\n"
        "    rules->ReleaseInterrupts(rules->Stage.Context);\n"),
    "lost-lines-stop-at-failure": ("services/deviced/bus/platform/requests/interrupts.c",
        "request.Allocation, lines.Leases[i].Principal, status);\n        }",
        "request.Allocation, lines.Leases[i].Principal, status);\n            return;\n        }"),
    "lost-lines-without-process": ("services/deviced/bus/platform/requests/interrupts.c",
        "        status = DmInterruptLeaseControl(&lines, lines.Leases[i].Principal, &request);",
        "        status = DmInterruptLeaseControl(&lines, entry->DeviceId, &request);"),
    "lost-supply-choices-kept": ("services/deviced/dependency/consumer/prepare.c",
        "    DmConsumerSupplyChoicesClear(consumer);\n", ""),
    "lost-dma-ignored": ("services/deviced/dependency/consumer/prepare.c",
        "    if (inUse) {\n        ERROR(\"DmConsumerPreparationEnd", "    if (0) {\n        ERROR(\"DmConsumerPreparationEnd"),
    # A stop looks at the DMA leases that the registry counts.
    "stop-ignores-dma-lease": ("services/deviced/bus/platform/requests/prepare.c",
        "    if (DmDeviceDmaInUse(entry->DeviceId)) {\n        WARNING(\"__PlatformInUse",
        "    if (0) {\n        WARNING(\"__PlatformInUse"),
    "stop-ignores-interrupt-lease": ("services/deviced/bus/platform/requests/prepare.c",
        "    if (PlatformInterruptsInUse(entry, &i)) {", "    if (0) {"),
    "stop-ignores-in-use": ("services/deviced/dependency/consumer/prepare.c",
        "        if (inUse) {\n            WARNING(\"DmConsumerSetStage",
        "        if (0) {\n            WARNING(\"DmConsumerSetStage"),
    # The firmware display stop request, from the libddk wrapper through the
    # scaler rule of the platform bus to the request sent to the firmware
    # driver, and the firmware kind of a controller.
    "display-not-routed": ("services/deviced/bus/platform/requests/device.c",
        "        case OSIOCTLREQUEST_DISPLAY_STOP_FIRMWARE:\n            return __PlatformDisplayStop(entry, principal, buffer, length);\n",
        ""),
    # The rules the platform bus gives the shared request handler, and what
    # the handler does with them (dependency/consumer/requests.c).
    # The rules hand PlatformWaitingReleaseCallback to the shared handler.
    # The waiting state of a device (__WaitingStates in platform_bus_test.c).
    "waiting-publish-ignores-owners": ("services/deviced/bus/platform/lifecycle/bus.c",
        "        waiting = DmConsumerWaitingMark(&entry->Consumer, &bus->Lock, DmWaitingLogTrace);",
        "        waiting = 0;"),
    "waiting-publish-names-every-device": ("services/deviced/bus/platform/lifecycle/bus.c",
        "&bus->Lock, DmWaitingLogTrace);",
        "&bus->Lock, DmWaitingLogNotice);"),
    "waiting-publish-late-owner-ignored": ("services/deviced/bus/platform/lifecycle/bus.c",
        "    if (DmConsumerIsWaiting(&entry->Consumer, &bus->Lock)) {",
        "    if (1) {"),
    "waiting-publish-binds-waiting": ("services/deviced/bus/platform/lifecycle/bus.c",
        "    if (DmConsumerIsWaiting(&entry->Consumer, &bus->Lock)) {",
        "    if (0) {"),
    "waiting-callback-during-removal": ("services/deviced/bus/platform/lifecycle/waiting.c",
        "    if (bus->State != PlatformBusRemoving) {",
        "    if (1) {"),
    "waiting-report-counts-every-device": ("services/deviced/bus/platform/lifecycle/waiting.c",
        "entry->Consumer.Binding == DmConsumerBindingWaiting && !entry->IsBus;",
        "!entry->IsBus;"),
    "waiting-mark-not-kept": ("services/deviced/dependency/consumer/waiting.c",
        "    consumer->Binding = waiting ? DmConsumerBindingWaiting : DmConsumerBindingAllowed;",
        "    consumer->Binding = DmConsumerBindingAllowed;"),
    "waiting-read-always-held": ("services/deviced/dependency/consumer/waiting.c",
        "    waiting = consumer->Binding == DmConsumerBindingWaiting;",
        "    waiting = 1;"),
    "waiting-release-without-owners": ("services/deviced/dependency/consumer/waiting.c",
        "DmConsumerWaitingCheck(consumer, DmWaitingLogNone)",
        "0"),
    "waiting-release-unmarked-device": ("services/deviced/dependency/consumer/waiting.c",
        "consumer->Binding != DmConsumerBindingWaiting || ",
        ""),
    "waiting-release-job-without-id": ("services/deviced/dependency/consumer/waiting.c",
        "    if (deviceId == UUID_INVALID) {",
        "    if (0) {"),
    "waiting-release-keeps-mark": ("services/deviced/dependency/consumer/waiting.c",
        "__BusName(consumer), consumer->Name);\n    consumer->Binding = DmConsumerBindingAllowed;",
        "__BusName(consumer), consumer->Name);"),
    "platform-waiting-callback-skips": ("services/deviced/bus/platform/lifecycle/waiting.c",
        "        PlatformWaitingRelease(bus);", "        (void)bus;"),
    "platform-rules-no-kinds": ("services/deviced/bus/platform/requests/prepare.c",
        "    rules->ControllerKinds = PLATFORM_CONTROLLER_KINDS;", "    rules->ControllerKinds = 0;"),
    "enable-no-waiting-release": ("services/deviced/dependency/consumer/requests.c",
        "        rules->ReleaseWaiting(rules->Bus);", "        (void)0;"),
    # The request gate (__NativeRequestGate in platform_runtime_test.inc and
    # the lock checks of the fake owners and drivers).
    "gate-bus-lock-kept": ("services/deviced/bus/platform/requests/device.c",
        "    status = __PlatformRequest(entry, principal, request, buffer, length);\n    DmConsumerRequestEnd(",
        "    usched_mtx_lock(&bus->Lock);\n    status = __PlatformRequest(entry, principal, request, buffer, length);\n"
        "    usched_mtx_unlock(&bus->Lock);\n    DmConsumerRequestEnd("),
    "gate-idle-only-on-success": ("services/deviced/bus/platform/requests/device.c",
        "    DmConsumerRequestEnd(&entry->Consumer, &bus->Lock, &bus->Idle);\n    return status;",
        "    if (status == OS_EOK) {\n        DmConsumerRequestEnd(&entry->Consumer, &bus->Lock, &bus->Idle);\n    }\n    return status;"),
    "gate-no-wakeup": ("services/deviced/dependency/consumer/requests.c",
        "    usched_cnd_notify_all(busIdle);\n", ""),
    "gate-no-wait": ("services/deviced/dependency/consumer/requests.c",
        "        if (consumer->RequestState == DmConsumerIdle) {\n            break;\n        }",
        "        if (1) {\n            break;\n        }"),
    "gate-no-recheck-after-wait": ("services/deviced/dependency/consumer/requests.c",
        "        usched_cnd_wait(busIdle, busLock);\n",
        "        usched_cnd_wait(busIdle, busLock);\n        if (consumer->RequestState == DmConsumerIdle) {\n            break;\n        }\n"),
    "gate-release-waiting-under-dependency-lock": ("services/deviced/dependency/consumer/requests.c",
        "        rules->ReleaseWaiting(rules->Bus);",
        "        DmDependencyLock();\n        rules->ReleaseWaiting(rules->Bus);\n        DmDependencyUnlock();"),
    "gate-idle-check-under-dependency-lock": ("services/deviced/dependency/consumer/prepare.c",
        "        inUse = checks->InUse(checks->Context);",
        "        DmDependencyLock();\n        inUse = checks->InUse(checks->Context);\n        DmDependencyUnlock();"),
    "gate-prepare-dma-ignores-busy": ("services/deviced/bus/platform/requests/dma.c",
        "    if (DmConsumerIsBusy(&entry->Consumer)) {", "    if (0) {"),
    "dma-direct-names-bus": ("services/deviced/bus/platform/requests/dma.c",
        "    result.HostId = entry->DeviceId;", "    result.HostId = entry->Bus->DeviceId;"),
    "dma-translated-names-device": ("services/deviced/bus/platform/requests/dma.c",
        "        result.HostId = entry->Bus->DeviceId;", "        result.HostId = entry->DeviceId;"),
    "dma-unregistered-device-described": ("services/deviced/bus/platform/requests/dma.c",
        "    if (entry->DeviceId == UUID_INVALID) {", "    if (0) {"),
    "gate-destroy-ignores-busy": ("services/deviced/bus/platform/lifecycle/bus.c",
        "        if (DmConsumerIsBusy(&entry->Consumer)) {\n            TRACE(\"PlatformBusDestroy",
        "        if (0) {\n            TRACE(\"PlatformBusDestroy"),
    "stage-not-routed": ("services/deviced/dependency/consumer/requests.c",
        "        case OSIOCTLREQUEST_DEVICE_SET_STAGE:\n            return __RequestStage(consumer, deviceId, principal, buffer, length, rules);\n",
        ""),
    "supply-not-routed": ("services/deviced/dependency/consumer/requests.c",
        "            return DmConsumerSupplyControl(consumer, principal, buffer, length);\n",
        "            return OS_ENOTSUPPORTED;\n"),
    "display-any-device": ("services/deviced/bus/platform/requests/display.c",
        "    if (!__IsScaler(entry)) {", "    if (0) {"),
    "display-pi4-scaler-missing": ("services/deviced/bus/platform/requests/display.c",
        "    \"brcm,bcm2711-hvs\",\n", ""),
    "display-pi5-scaler-missing": ("services/deviced/bus/platform/requests/display.c",
        "    \"brcm,bcm2712-hvs\"\n", ""),
    "display-before-prepare": ("services/deviced/bus/platform/requests/display.c",
        "    status = DmConsumerRequirePreparedBy(&entry->Consumer, principal, \"firmware display stop request\");\n"
        "    if (status != OS_EOK) {\n        return status;\n    }\n",
        ""),
    "display-unsupported-passed": ("services/deviced/bus/platform/requests/display.c",
        "        status = DmOwnerDriverResult(status);\n", ""),
    "display-argument-unchecked": ("services/deviced/bus/platform/requests/display.c",
        "    if (buffer == NULL || length != sizeof(uint32_t) || *(const uint32_t*)buffer != 0) {",
        "    if (0) {"),
    "firmware-ended-controller-used": ("services/deviced/dependency/controller/firmware.c",
        "        if (controller->State == DmControllerWorking && (controller->Kinds & DEVICE_CONTROLLER_FIRMWARE)) {",
        "        if (controller->Kinds & DEVICE_CONTROLLER_FIRMWARE) {"),
    "firmware-kind-shared": ("services/deviced/dependency/controller/controller.c",
        "    if ((kinds & DEVICE_CONTROLLER_FIRMWARE) && DmFirmwareFindController() != NULL) {",
        "    if (0) {"),
    "firmware-kind-without-client": ("services/deviced/firmware/bindings/controllers.c",
        "    if (clients->Count == 0) {\n        WARNING(\"__FindFirmwareClient",
        "    if (0) {\n        WARNING(\"__FindFirmwareClient"),
    "stop-display-not-sent": ("services/deviced/dependency/controller/calls.c",
        "    sent = ctt_firmware_stop_display(GetGrachtClient(), &request.Message.base, controller->Target.DeviceId);",
        "    sent = 0;"),
    "stop-display-lost-driver-kept": ("services/deviced/dependency/controller/calls.c",
        "    return DmControllerEndIfDriverLost(request->Controller, status);",
        "    return status;"),
    # The display stop waits DM_CONTROLLER_DISPLAY_STOP_DEADLINE_MS, every
    # other request DM_CONTROLLER_CALL_DEADLINE_MS.
    "stop-display-default-deadline": ("services/deviced/dependency/controller/calls.c",
        "        DM_CONTROLLER_DISPLAY_STOP_DEADLINE_MS\n    );",
        "        DM_CONTROLLER_CALL_DEADLINE_MS\n    );"),
    "stop-display-deadline-for-every-call": ("services/deviced/dependency/controller/calls.c",
        "number, DM_CONTROLLER_CALL_DEADLINE_MS);",
        "number, DM_CONTROLLER_DISPLAY_STOP_DEADLINE_MS);"),
    "stop-display-ddk-wrong-request": ("librt/libddk/system/devices/display.c",
        "        OSIOCTLREQUEST_DISPLAY_STOP_FIRMWARE,", "        OSIOCTLREQUEST_DEVICE_RESET,"),
    "stop-display-ddk-nonzero-word": ("librt/libddk/system/devices/display.c",
        "    uint32_t reserved = 0;", "    uint32_t reserved = 1;"),
    # The platform side of a reservation in requests/interrupts.c.
    "platform-lease-check-skipped": ("services/deviced/bus/platform/requests/interrupts.c",
        "    return DmInterruptLeaseCheck(lines, principal, request);", "    return OS_EOK;"),
    "platform-line-flags-lost": ("services/deviced/bus/platform/requests/interrupts.c",
        "    line.Flags = __PlatformInterruptLineFlags(source);", "    line.Flags = 0;"),
    # The owner list keys an owner by node and kind (__OwnerKindKey in
    # platform_runtime_test.inc).
    "owner-key-node-only": ("services/deviced/dependency/owners.c",
        "        if (owner->Node == node && owner->Kind == kind) {", "        if (owner->Node == node) {"),
    "owner-key-same-kind-twice": ("services/deviced/dependency/owners.c",
        "    if (__FindOwner(hostNode, kind) != NULL) {", "    if (0) {"),
    "owner-key-find-ignores-kind": ("services/deviced/dependency/owners.c",
        "    owner = __FindOwner(dependency->NodeOffset, dependency->Kind);",
        "    owner = __FindOwner(dependency->NodeOffset, FdtPlatformClock);"),
    "owner-key-users-ignore-kind": ("services/deviced/dependency/owners.c",
        "    owner = __FindOwner(hostNode, kind);\n    return owner == NULL ? 0 : owner->Users;",
        "    owner = __FindOwner(hostNode, FdtPlatformClock);\n    return owner == NULL ? 0 : owner->Users;"),
    "owner-key-unregister-any-kind": ("services/deviced/dependency/owners.c",
        "        if (owner->Node != hostNode || owner->Kind != kind) {", "        if (owner->Node != hostNode) {"),
    # The HDMI nodes wait for a controller on the dvp node (__DvpControllerBoard
    # in platform_display_test.inc), on the Pi 4 tree with the display overlay.
    # The I2C kind of a tree device, on the DDC controllers of the HDMI nodes
    # (__DdcControllerBoard).
    "ddc-lookup-refuses-i2c": ("services/deviced/firmware/bindings/controllers.c",
        "                                 DEVICE_CONTROLLER_I2C | DEVICE_CONTROLLER_PINS |",
        "                                 DEVICE_CONTROLLER_PINS |"),
    "ddc-enable-skips-owner": ("services/deviced/dependency/controller/controller.c",
        "        status = DmI2cRegister(controller, &nodes);", "        status = OS_EOK;"),
    "ddc-waiting-kind-unnamed": ("services/deviced/dependency/consumer/waiting.c",
        "        case FdtPlatformI2c:    return \"I2C controller\";\n", ""),
    "ddc-property-not-planned": ("services/deviced/firmware/bindings/dependencies.c",
        "    status = __PlatformDdc(tree, FdtTreeNode(tree, node), &ldeps);", "    status = OS_EOK;"),
    "ddc-waiting-ignores-i2c": ("services/deviced/dependency/consumer/waiting.c",
        "        if (consumer->Plan[i].Fixed) {",
        "        if (consumer->Plan[i].Fixed || consumer->Plan[i].Kind == FdtPlatformI2c) {"),
    "ddc-prepare-reserves-no-user": ("services/deviced/dependency/consumer/prepare.c",
        "        if (consumer->Plan[i].Fixed) {\n            continue;\n        }\n\n        owners[i] = ",
        "        if (consumer->Plan[i].Fixed || consumer->Plan[i].Kind == FdtPlatformI2c) {\n            continue;\n        }\n\n        owners[i] = "),
    # Which I2C controller serves a node (DmControllerI2cTarget).
    "ddc-target-any-node": ("services/deviced/dependency/controller/controller.c",
        "        if (controller->I2cNode == node && controller->State == DmControllerWorking) {",
        "        if (controller->I2cNode != FDT_CONTROLLER_NONE && controller->State == DmControllerWorking) {"),
    "ddc-target-ended": ("services/deviced/dependency/controller/controller.c",
        "        if (controller->I2cNode == node && controller->State == DmControllerWorking) {",
        "        if (controller->I2cNode == node) {"),
    "ddc-target-first-only": ("services/deviced/dependency/controller/controller.c",
        "    for (controller = g_controllers; controller != NULL; controller = controller->Next) {\n"
        "        if (controller->I2cNode == node &&",
        "    for (controller = g_controllers; controller != NULL; controller = NULL) {\n"
        "        if (controller->I2cNode == node &&"),
    "ddc-target-ids-swapped": ("services/deviced/dependency/controller/controller.c",
        "            *deviceId = controller->Target.DeviceId;\n            *driverHandle = controller->Target.DriverHandle;",
        "            *deviceId = controller->Target.DriverHandle;\n            *driverHandle = controller->Target.DeviceId;"),
    # The connections request (consumer/connections.c), its route and the
    # libddk wrapper.
    "connections-not-routed": ("services/deviced/dependency/consumer/requests.c",
        "        case OSIOCTLREQUEST_DEVICE_CONNECTIONS:", "        case OSIOCTLREQUEST_DEVICE_CONNECTIONS + 1:"),
    "connections-need-prepare": ("services/deviced/dependency/consumer/requests.c",
        "            return DmConsumerConnections(consumer, buffer, length);",
        "            if (!DmConsumerIsPrepared(consumer)) {\n                return OS_EBUSY;\n            }\n            return DmConsumerConnections(consumer, buffer, length);"),
    "connections-size-unchecked": ("services/deviced/dependency/consumer/connections.c",
        "    if (buffer == NULL || length != sizeof(struct DeviceConnectionsRequest)) {", "    if (buffer == NULL) {"),
    "connections-version-unchecked": ("services/deviced/dependency/consumer/connections.c",
        "    if (request->Version != DEVICE_CONNECTIONS_VERSION) {", "    if (0) {"),
    "connections-broken-plan-answered": ("services/deviced/dependency/consumer/connections.c",
        "    status = DmConsumerPlanRequire(consumer);", "    status = OS_EOK;"),
    "connections-index-unchecked": ("services/deviced/dependency/consumer/connections.c",
        "        if (request->Index >= answer.ConnectionCount) {", "        if (0) {"),
    "connections-index-one-past": ("services/deviced/dependency/consumer/connections.c",
        "        if (request->Index >= answer.ConnectionCount) {", "        if (request->Index > answer.ConnectionCount) {"),
    "connections-other-kind-counted": ("services/deviced/dependency/consumer/connections.c",
        "        if (dependency->Kind != FdtPlatformI2c || dependency->Consumer != consumer->Node) {",
        "        if (dependency->Consumer != consumer->Node) {"),
    "connections-other-node-counted": ("services/deviced/dependency/consumer/connections.c",
        "        if (dependency->Kind != FdtPlatformI2c || dependency->Consumer != consumer->Node) {",
        "        if (dependency->Kind != FdtPlatformI2c) {"),
    "connections-wrong-controller": ("services/deviced/dependency/consumer/connections.c",
        "            *node = dependency->NodeOffset;", "            *node = dependency->Consumer;"),
    "connections-values-describe-controller": ("services/deviced/dependency/consumer/connections.c",
        "    if (request->Index != DEVICE_CONNECTIONS_DEVICE) {", "    __DescribeController(node, &answer.Connection);\n    if (request->Index != DEVICE_CONNECTIONS_DEVICE) {"),
    "connections-values-refused": ("services/deviced/dependency/consumer/connections.c",
        "    if (request->Index != DEVICE_CONNECTIONS_DEVICE) {", "    if (1) {"),
    "connections-wrong-kind": ("services/deviced/dependency/consumer/connections.c",
        "    connection->Kind = DeviceConnectionI2c;", "    connection->Kind = DeviceConnectionSpi;"),
    "connections-interrupt-zero": ("services/deviced/dependency/consumer/connections.c",
        "    connection->InterruptIndex = DEVICE_CONNECTION_NO_INTERRUPT;\n", ""),
    "connections-index-not-answered": ("services/deviced/dependency/consumer/connections.c",
        "    answer.Index = request->Index;\n", ""),
    "connections-version-not-answered": ("services/deviced/dependency/consumer/connections.c",
        "    answer.Version = DEVICE_CONNECTIONS_VERSION;\n", ""),
    "connections-without-dependency-lock": ("services/deviced/dependency/consumer/connections.c",
        "    DmDependencyLock();\n    status = DmControllerI2cTarget(node, &connection->ControllerId, &connection->ControllerDriver);\n    DmDependencyUnlock();",
        "    status = DmControllerI2cTarget(node, &connection->ControllerId, &connection->ControllerDriver);"),
    "connections-ddk-wrong-version": ("librt/libddk/system/devices/connections.c",
        "    request.Version = DEVICE_CONNECTIONS_VERSION;", "    request.Version = DEVICE_CONNECTIONS_VERSION + 1;"),
    "connections-ddk-index-not-sent": ("librt/libddk/system/devices/connections.c",
        "    request.Index = index;\n", ""),
    "connections-ddk-failure-copied": ("librt/libddk/system/devices/connections.c",
        "    if (status != OS_EOK) {\n        return status;", "    if (status != OS_EOK) {\n        *answer = request;\n        return status;"),
    "dvp-kept-from-drivers": ("services/deviced/bus/platform/lifecycle/managed-nodes.c",
        "    \"brcm,brcmstb-reset\",\n", "    \"brcm,brcmstb-reset\",\n    \"brcm,brcm2711-dvp\",\n"),
    "dvp-waiting-ignores-reset": ("services/deviced/dependency/consumer/waiting.c",
        "        if (consumer->Plan[i].Fixed) {",
        "        if (consumer->Plan[i].Fixed || consumer->Plan[i].Kind == FdtPlatformReset) {"),
    "dvp-waiting-ignores-clock": ("services/deviced/dependency/consumer/waiting.c",
        "        if (consumer->Plan[i].Fixed) {",
        "        if (consumer->Plan[i].Fixed || consumer->Plan[i].Kind == FdtPlatformClock) {"),
    "dvp-enable-skips-reset": ("services/deviced/dependency/controller/controller.c",
        "    if (kinds & DEVICE_CONTROLLER_RESET) {\n        status = DmControllerResetsRegister(controller, &nodes);",
        "    if (0) {\n        status = DmControllerResetsRegister(controller, &nodes);"),
    "dvp-enable-no-release": ("services/deviced/dependency/consumer/requests.c",
        "        rules->ReleaseWaiting(rules->Bus);", "        (void)0;"),
    # What deviced knows about the Pi 4 trees (firmware/boards/bcm.c): the
    # "rpivid_asb" range of the pm node grows to 0x24 bytes, and the clocks of
    # the pm node are not its own dependencies (__BoardRangeChecks and
    # __PmClockRuleChecks in platform_bus_test.c).
    "board-range-not-grown": ("services/deviced/firmware/bindings/platform.c",
        "        length = __BoardRangeLength(node, i, base, length);\n", ""),
    "board-range-shrinks": ("services/deviced/firmware/bindings/platform.c",
        "    if (minimum <= length) {", "    if (minimum == length) {"),
    "board-range-page-rule-skipped": ("services/deviced/firmware/bindings/platform.c",
        "    if (minimum - 1 > UINT64_MAX - base ||\n"
        "        (base + length - 1) / __RANGE_PAGE_SIZE != (base + minimum - 1) / __RANGE_PAGE_SIZE) {",
        "    if (minimum - 1 > UINT64_MAX - base) {"),
    "board-bcm-range-any-name": ("services/deviced/firmware/boards/bcm.c",
        "    if (FdtCompatible(node, \"brcm,bcm2711-pm\") && strcmp(rangeName, \"rpivid_asb\") == 0) {",
        "    if (FdtCompatible(node, \"brcm,bcm2711-pm\")) {"),
    "board-bcm-range-any-node": ("services/deviced/firmware/boards/bcm.c",
        "    if (FdtCompatible(node, \"brcm,bcm2711-pm\") && strcmp(rangeName, \"rpivid_asb\") == 0) {",
        "    if (strcmp(rangeName, \"rpivid_asb\") == 0) {"),
    "board-bcm-pm-clocks-kept": ("services/deviced/firmware/boards/bcm.c",
        "    return !FdtCompatible(node, \"brcm,bcm2711-pm\");", "    (void)node;\n    return 1;"),
    "board-bcm-every-node-loses-clocks": ("services/deviced/firmware/boards/bcm.c",
        "    return !FdtCompatible(node, \"brcm,bcm2711-pm\");", "    (void)node;\n    return 0;"),
    "pm-clock-rule-ignored": ("services/deviced/firmware/bindings/dependencies.c",
        "    if (g_fdtPlatformBoardHooks.ClocksAreDependencies(&resource->View)) {", "    if (1) {"),
    "pm-clock-rule-drops-resets": ("services/deviced/firmware/bindings/dependencies.c",
        "                             resource->NodeOffset, status);\n            return status;\n        }\n    }\n",
        "                             resource->NodeOffset, status);\n            return status;\n        }\n    }\n"
        "    if (!g_fdtPlatformBoardHooks.ClocksAreDependencies(&resource->View)) {\n        return OS_EOK;\n    }\n"),
    # The V3D node waits for a controller on the pm node (__PmControllerBoard
    # in platform_display_test.inc), on the Pi 4 tree with the V3D overlay.
    # A malformed device costs that device only, a malformed bus node the bus.
    "platform-malformed-device-ends-bus": ("services/deviced/bus/platform/lifecycle/collect.c",
        "        if (node->IsSimpleBus) {\n            ERROR(", "        if (1) {\n            ERROR("),
    "platform-malformed-device-collected": ("services/deviced/bus/platform/lifecycle/collect.c",
        "        WARNING(\"__CollectDevice: skipping malformed description for node %u (%s) (%u)\",\n"
        "                node->NodeOffset, node->Name, status);\n        return;\n",
        "        WARNING(\"__CollectDevice: skipping malformed description for node %u (%s) (%u)\",\n"
        "                node->NodeOffset, node->Name, status);\n"),
    "platform-malformed-bus-skipped": ("services/deviced/bus/platform/lifecycle/collect.c",
        "        if (node->IsSimpleBus) {\n            ERROR(", "        if (0) {\n            ERROR("),
    "pm-kept-from-drivers": ("services/deviced/bus/platform/lifecycle/managed-nodes.c",
        "    \"brcm,brcmstb-reset\",\n", "    \"brcm,brcmstb-reset\",\n    \"brcm,bcm2711-pm\",\n"),
    "v3d-waiting-ignores-power": ("services/deviced/dependency/consumer/waiting.c",
        "        if (consumer->Plan[i].Fixed) {",
        "        if (consumer->Plan[i].Fixed || consumer->Plan[i].Kind == FdtPlatformPower) {"),
    "v3d-enable-skips-power-domain": ("services/deviced/dependency/controller/controller.c",
        "    if (kinds & DEVICE_CONTROLLER_POWER_DOMAIN) {\n        status = DmControllerPowerDomainsRegister(controller, &nodes);",
        "    if (0) {\n        status = DmControllerPowerDomainsRegister(controller, &nodes);"),
}
# The plan order of the V3D node: power domain, clock, reset. Each mutation
# moves one call of __PlatformRecordDependencies to another place.
_deps = (root / "services/deviced/firmware/bindings/dependencies.c").read_text()
_resets = _deps[_deps.index("    status = __PlatformReferences(\n        tree,\n        resource,\n        \"resets\","):]
_resets = _resets[:_resets.index("        return status;\n    }\n") + len("        return status;\n    }\n")]
_clocks = _deps[_deps.index("    // A board may know that the \"clocks\" of a node"):]
_clocks = _clocks[:_clocks.index("        }\n    }\n") + len("        }\n    }\n")]
_power = _deps[_deps.index("    status = __PlatformReferences(\n        tree,\n        resource,\n        \"power-domains\","):]
_power = _power[:_power.index("        return status;\n    }\n") + len("        return status;\n    }\n")]
mutations["resets-planned-before-clocks"] = ("services/deviced/firmware/bindings/dependencies.c",
    _clocks + "\n" + _resets, _resets + "\n" + _clocks)
mutations["power-planned-after-clocks"] = ("services/deviced/firmware/bindings/dependencies.c",
    _power + "\n" + _deps[_deps.index(_power) + len(_power) + 1:_deps.index(_clocks)] + _clocks,
    _deps[_deps.index(_power) + len(_power) + 1:_deps.index(_clocks)] + _clocks + "\n" + _power)
for name, (filename, before, after) in mutations.items():
    source = (root / filename).read_text()
    if source.count(before) != 1:
        raise SystemExit(f"mutation anchor missing: {name}")
    (output / f"{name}.c").write_text(source.replace(before, after))
PYTHON
    for mutation in route-wrong-clock route-accepts-ambiguous client-ignores-mboxes \
                    client-child-accepts-ambiguous node-offset-unchecked node-no-size-limit \
                    node-disabled-child-enabled read-accepts-length-change read-keeps-failed-description \
                    parse-accepts-duplicates node-set-depth-unlimited node-set-depth-unchecked \
                    node-set-disabled-enabled node-set-parent-disabled-ignored node-set-wrong-parent \
                    node-set-malformed-kept node-set-no-reg-flag node-set-answers-version-1 \
                    firmware-node-not-routed firmware-node-size-unchecked firmware-node-data-kept \
                    firmware-node-of-tree-root firmware-node-offset-dropped firmware-node-needs-prepare \
                    firmware-node-depth-dropped read-sends-no-depth read-tree-depth-unchecked \
                    plan-refuses-phy-handle plan-refuses-phys plan-refuses-assigned-clocks plan-gpio-self-line plan-gpio-hog-decoded plan-gpio-disabled-node plan-gpio-short-depth \
                    plan-gpio-not-planned lines-owner-accepts-ended lines-acquire-no-user lines-release-keeps-user \
                    lines-kind-no-owner lines-disable-keeps-owner line-not-routed line-polarity-ignored \
                    line-set-polarity-ignored line-read-polarity-ignored line-regulator-allowed \
                    line-disabled-node-allowed line-any-property line-version-unchecked line-operation-unchecked \
                    line-entry-not-required line-regulator-unknown line-ddk-wrong-request line-ddk-depth-not-sent \
                    line-ddk-entry-not-sent \
                    parse-tree-accepts-wrong-parent \
                    parse-tree-accepts-deep-node parse-tree-accepts-first-parent parse-tree-branch-kept \
                    parse-tree-accepts-trailing parse-tree-unterminated-name \
                    parse-tree-node-description-unchecked parse-find-accepts-twins parse-find-zero-phandle \
                    parse-find-first-name-only parse-node-at-first parse-reg-size-from-address \
                    parse-reg-no-length-check parse-reg-wide-cells parse-reg-high-half-lost \
                    no-hold-back disable-ignores-users stop-running-clock \
                    call-ended-controller no-deadline supply-ignore-opt-out regulator-flag-polarity \
                    regulator-no-settling regulator-no-off-on-delay regulator-accepts-early \
                    release-leaves-on regulator-start-up-no-rollback regulator-gpio-unsupported regulator-selector-unsupported \
                    clock-unsupported-passed loud-plan-collect broken-plan-no-reason stored-plan-short \
                    notice-every-waiting manage-after-prepare interrupt-parent-controller-only \
                    regulator-unknown-off-time-no-delay regulator-off-fails-without-clock \
                    release-without-binding-job free-controller-with-clock-users \
                    unregister-ignores-clock-users fixed-clock-zero-rate fixed-clock-any-node \
                    pins-without-default request-under-dependency-lock controller-not-listed \
                    firmware-stop-not-counted firmware-stop-count-kept-on-failure \
                    firmware-stop-under-dependency-lock acpi-call-not-counted \
                    acpi-route-count-kept-on-failure acpi-connect-count-kept-on-failure \
                    collect-ignores-calls-in-flight gpio-line-without-operation-lock \
                    regulator-delay-under-dependency-lock regulator-switch-without-lock \
                    regulators-share-one-lock \
                    platform-skip-brcm-l2 platform-accept-non-controller \
                    platform-l2-unbounded-line platform-l2-wrong-cells platform-l2-wrong-trigger \
                    platform-disabled-controller-stops-bus platform-missing-controller-skipped \
                    platform-disabled-parent-ignored \
                    reset-release-forward reset-acquire-backward reset-touches-everything \
                    reset-takes-bus-resets reset-checks-idle reset-any-principal reset-before-prepare \
                    reset-without-entries stop-releases-twice released-not-marked failed-reset-still-prepared \
                    reset-not-completed reset-release-keeps-user reset-acquire-no-user \
                    reset-release-failure-ignored reset-acquire-failure-ignored reset-argument-unchecked \
                    reset-not-routed reset-ddk-wrong-request reset-ddk-nonzero-word \
                    lease-conflict-ignored lease-second-source lease-pending-freed lease-busy-attach-retried \
                    lease-failed-attach-not-closed lease-attached-as-pending lease-attach-flags-lost \
                    lease-release-keeps lease-attached-cleared-on-close-failure lease-pending-unsupported-kept \
                    lease-never-in-use platform-lease-check-skipped platform-line-flags-lost \
                    lease-gone-group-kept lost-not-in-table lost-without-gate lost-gate-never-ended lost-gate-skipped lost-refused-during-removal \
                    lost-controller-kept lost-lines-kept lost-preparation-kept lost-preparation-under-bus-lock \
                    lost-lines-stop-at-failure lost-lines-without-process lost-supply-choices-kept \
                    lost-dma-ignored lost-lines-after-preparation stop-ignores-dma-lease stop-ignores-interrupt-lease stop-ignores-in-use \
                    min-rate-unsupported-passed min-rate-not-sent min-rate-read-instead \
                    min-rate-zero-accepted min-rate-before-prepare min-rate-not-routed \
                    min-rate-ddk-wrong-request min-rate-ddk-slower-accepted \
                    display-not-routed display-any-device display-pi4-scaler-missing \
                    display-pi5-scaler-missing display-before-prepare display-unsupported-passed \
                    display-argument-unchecked firmware-ended-controller-used firmware-kind-shared \
                    firmware-kind-without-client stop-display-not-sent stop-display-lost-driver-kept \
                    stop-display-default-deadline stop-display-deadline-for-every-call \
                    stop-display-ddk-wrong-request stop-display-ddk-nonzero-word \
                    acpi-clock-kind-accepted acpi-any-kind-found acpi-path-not-compared \
                    acpi-never-waits acpi-route-any-kind acpi-connect-no-user \
                    acpi-route-pin-not-sent acpi-idle-pin-kept \
                    waiting-publish-ignores-owners waiting-publish-names-every-device \
                    waiting-publish-late-owner-ignored waiting-publish-binds-waiting \
                    waiting-callback-during-removal waiting-report-counts-every-device \
                    waiting-mark-not-kept waiting-read-always-held \
                    waiting-release-without-owners waiting-release-unmarked-device \
                    waiting-release-job-without-id waiting-release-keeps-mark \
                    platform-waiting-callback-skips platform-rules-no-kinds \
                    enable-no-waiting-release stage-not-routed supply-not-routed \
                    gate-bus-lock-kept gate-idle-only-on-success gate-no-wakeup gate-no-wait \
                    gate-no-recheck-after-wait gate-release-waiting-under-dependency-lock \
                    gate-idle-check-under-dependency-lock gate-prepare-dma-ignores-busy \
                    gate-destroy-ignores-busy \
                    owner-key-node-only owner-key-same-kind-twice owner-key-find-ignores-kind \
                    owner-key-users-ignore-kind owner-key-unregister-any-kind \
                    ddc-lookup-refuses-i2c ddc-enable-skips-owner ddc-waiting-kind-unnamed \
                    ddc-property-not-planned ddc-waiting-ignores-i2c ddc-prepare-reserves-no-user \
                    ddc-target-any-node ddc-target-ended ddc-target-first-only ddc-target-ids-swapped \
                    connections-not-routed connections-need-prepare connections-size-unchecked \
                    connections-version-unchecked connections-broken-plan-answered \
                    connections-index-unchecked connections-index-one-past connections-other-kind-counted \
                    connections-other-node-counted connections-wrong-controller \
                    connections-values-describe-controller connections-values-refused \
                    connections-wrong-kind connections-interrupt-zero connections-index-not-answered \
                    connections-version-not-answered connections-without-dependency-lock \
                    connections-ddk-wrong-version connections-ddk-index-not-sent \
                    connections-ddk-failure-copied \
                    dvp-kept-from-drivers dvp-waiting-ignores-reset dvp-waiting-ignores-clock \
                    dvp-enable-skips-reset dvp-enable-no-release \
                    board-range-not-grown board-range-shrinks board-range-page-rule-skipped \
                    board-bcm-range-any-name board-bcm-range-any-node board-bcm-pm-clocks-kept \
                    board-bcm-every-node-loses-clocks pm-clock-rule-ignored pm-clock-rule-drops-resets \
                    platform-malformed-device-ends-bus platform-malformed-device-collected \
                    platform-malformed-bus-skipped dma-direct-names-bus dma-translated-names-device \
                    dma-unregistered-device-described \
                    pm-kept-from-drivers v3d-waiting-ignores-power v3d-enable-skips-power-domain \
                    resets-planned-before-clocks power-planned-after-clocks; do
        bcm_source="$root/services/deviced/firmware/boards/bcm.c"
        case "$mutation" in
            route-wrong-clock) macro=CONTROLLERS_SOURCE; fixture=("$root/boot/rpi/firmware/bcm2711-rpi-4-b.dtb" 0 pi4) ;;
            route-accepts-ambiguous|client-ignores-mboxes|client-child-accepts-ambiguous)
                macro=CONTROLLERS_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            node-*) macro=NODE_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            read-*|parse-*) macro=DDK_FIRMWARE_NODE_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            firmware-node-*) macro=CONSUMER_REQUESTS_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            plan-refuses-phy-handle)
                macro=DEPENDENCIES_SOURCE; fixture=("$temporary/pi4-genet-reset.dtb" 0 pi4-genet-reset) ;;
            plan-refuses-phys|plan-refuses-assigned-clocks)
                macro=DEPENDENCIES_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            plan-gpio-*) macro=DEPENDENCIES_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            lines-owner-*|lines-acquire-*|lines-release-*) macro=GPIO_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            lines-kind-*|lines-disable-*) macro=CONTROLLER_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            line-not-routed) macro=CONSUMER_REQUESTS_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            line-entry-not-required) macro=CONSUMER_PREPARE_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            line-regulator-unknown) macro=REGULATOR_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            line-ddk-*) macro=DDK_GPIO_LINE_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            line-*) macro=CONSUMER_GPIO_LINE_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            stop-running-clock) macro=CONTROLLER_CLOCK_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            call-ended-controller) macro=CONTROLLER_CALLS_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            no-hold-back|release-without-binding-job)
                macro=CONSUMER_WAITING_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            unregister-ignores-clock-users)
                macro=CONTROLLER_CLOCK_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            fixed-clock-zero-rate|fixed-clock-any-node|pins-without-default)
                macro=DEPENDENCIES_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            no-deadline) macro=REQUEST_WAIT_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            supply-ignore-opt-out) macro=CONSUMER_PREPARE_SOURCE; fixture=("$root/boot/rpi/firmware/bcm2711-rpi-4-b.dtb" 0 pi4) ;;
            regulator-flag-polarity) macro=REGULATORS_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            regulator-gpio-unsupported|regulator-selector-unsupported)
                macro=REGULATOR_SOURCE; fixture=("$root/boot/rpi/firmware/bcm2711-rpi-4-b.dtb" 0 pi4) ;;
            clock-unsupported-passed)
                macro=CONTROLLER_CLOCK_SOURCE; fixture=("$root/boot/rpi/firmware/bcm2711-rpi-4-b.dtb" 0 pi4) ;;
            regulator-*|regulators-share-one-lock|release-leaves-on) macro=REGULATOR_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            loud-plan-collect|broken-plan-no-reason|stored-plan-short)
                macro=PLAN_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            notice-every-waiting) macro=WAITING_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            manage-after-prepare) macro=SUPPLY_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            request-under-dependency-lock|enable-no-waiting-release|stage-not-routed|supply-not-routed)
                macro=CONSUMER_REQUESTS_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            platform-rules-*) macro=PLATFORM_PREPARE_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            waiting-publish-*) macro=BUS_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            waiting-callback-*|waiting-report-*) macro=WAITING_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            waiting-*) macro=CONSUMER_WAITING_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            platform-waiting-callback-skips) macro=WAITING_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            gate-bus-lock-kept|gate-idle-only-on-success)
                macro=DEVICE_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            gate-no-*|gate-release-waiting-under-dependency-lock)
                macro=CONSUMER_REQUESTS_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            gate-idle-check-under-dependency-lock)
                macro=CONSUMER_PREPARE_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            gate-prepare-dma-ignores-busy|dma-*) macro=PLATFORM_DMA_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            gate-destroy-ignores-busy) macro=BUS_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            interrupt-parent-controller-only)
                macro=TREE_RESOURCES_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            platform-skip-brcm-l2|platform-l2-wrong-trigger)
                macro=PLATFORM_BINDING_SOURCE; fixture=("$root/boot/rpi/firmware/bcm2712-rpi-cm5-cm5io.dtb" 0 cm5) ;;
            reset-checks-idle|reset-argument-unchecked|reset-not-routed)
                macro=CONSUMER_REQUESTS_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            reset-ddk-*) macro=DDK_RESOURCES_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            reset-*|stop-releases-twice|released-not-marked|failed-reset-still-prepared)
                macro=CONSUMER_PREPARE_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            platform-accept-non-controller|platform-l2-unbounded-line|platform-l2-wrong-cells| \
            platform-disabled-controller-stops-bus)
                macro=PLATFORM_BINDING_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            platform-missing-controller-skipped|platform-disabled-parent-ignored)
                macro=TREE_RESOURCES_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            lease-*) macro=INTERRUPT_LEASES_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            platform-lease-check-skipped|platform-line-flags-lost|lost-lines-stop-at-failure| \
            lost-lines-without-process)
                macro=INTERRUPTS_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            stop-ignores-in-use) macro=CONSUMER_PREPARE_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            lost-without-gate|lost-gate-never-ended|lost-gate-skipped|lost-controller-kept|lost-lines-kept| \
            lost-preparation-kept|lost-preparation-under-bus-lock|lost-lines-after-preparation)
                macro=CONSUMER_REQUESTS_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            lost-supply-choices-kept|lost-dma-ignored)
                macro=CONSUMER_PREPARE_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            stop-ignores-dma-lease|stop-ignores-interrupt-lease)
                macro=PLATFORM_PREPARE_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            lost-*) macro=DEVICE_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            min-rate-unsupported-passed)
                macro=CONTROLLER_CLOCK_SOURCE; fixture=("$root/boot/rpi/firmware/bcm2711-rpi-4-b.dtb" 0 pi4) ;;
            min-rate-not-sent) macro=CONTROLLER_CALLS_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            min-rate-read-instead) macro=CONSUMER_PREPARE_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            min-rate-zero-accepted|min-rate-before-prepare)
                macro=CONSUMER_CLOCK_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            min-rate-not-routed) macro=CONSUMER_REQUESTS_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            min-rate-ddk-*) macro=DDK_CLOCK_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            display-not-routed) macro=DEVICE_SOURCE; fixture=("$temporary/pi4-display.dtb" 0 pi4-display) ;;
            display-any-device) macro=PLATFORM_DISPLAY_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            display-pi5-scaler-missing)
                macro=PLATFORM_DISPLAY_SOURCE; fixture=("$temporary/cm5-display.dtb" 0 cm5-display) ;;
            display-*) macro=PLATFORM_DISPLAY_SOURCE; fixture=("$temporary/pi4-display.dtb" 0 pi4-display) ;;
            firmware-ended-controller-used|firmware-stop-*)
                macro=CONTROLLER_FIRMWARE_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            acpi-call-not-counted|acpi-route-count-kept-on-failure|acpi-connect-count-kept-on-failure| \
            gpio-line-without-operation-lock)
                macro=GPIO_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            firmware-kind-shared) macro=CONTROLLER_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            firmware-kind-without-client)
                macro=CONTROLLERS_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            stop-display-ddk-*) macro=DDK_DISPLAY_SOURCE; fixture=("$temporary/pi4-display.dtb" 0 pi4-display) ;;
            stop-display-*) macro=CONTROLLER_CALLS_SOURCE; fixture=("$temporary/pi4-display.dtb" 0 pi4-display) ;;
            acpi-never-waits) macro=CONSUMER_WAITING_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            acpi-route-any-kind|acpi-connect-no-user|acpi-idle-pin-kept) macro=GPIO_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            acpi-route-pin-not-sent) macro=CONTROLLER_CALLS_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            owner-key-*) macro=DEPENDENCY_OWNERS_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            ddc-lookup-refuses-i2c) macro=CONTROLLERS_SOURCE; fixture=("$temporary/pi4-display.dtb" 0 pi4-display) ;;
            ddc-property-not-planned)
                macro=DEPENDENCIES_SOURCE; fixture=("$temporary/pi4-display.dtb" 0 pi4-display) ;;
            ddc-prepare-reserves-no-user)
                macro=CONSUMER_PREPARE_SOURCE; fixture=("$temporary/pi4-display.dtb" 0 pi4-display) ;;
            ddc-waiting-ignores-i2c)
                macro=CONSUMER_WAITING_SOURCE; fixture=("$temporary/pi4-display.dtb" 0 pi4-display) ;;
            connections-not-routed|connections-need-prepare)
                macro=CONSUMER_REQUESTS_SOURCE; fixture=("$temporary/cm5-display.dtb" 0 cm5-display) ;;
            connections-ddk-*)
                macro=DDK_CONNECTIONS_SOURCE; fixture=("$temporary/cm5-display.dtb" 0 cm5-display) ;;
            connections-*)
                macro=CONSUMER_CONNECTIONS_SOURCE; fixture=("$temporary/pi4-display.dtb" 0 pi4-display) ;;
            ddc-waiting-kind-unnamed)
                macro=CONSUMER_WAITING_SOURCE; fixture=("$temporary/cm5-display.dtb" 0 cm5-display) ;;
            ddc-*) macro=CONTROLLER_SOURCE; fixture=("$temporary/pi4-display.dtb" 0 pi4-display) ;;
            dvp-kept-from-drivers)
                macro=MANAGED_NODES_SOURCE; fixture=("$temporary/pi4-display.dtb" 0 pi4-display) ;;
            dvp-waiting-*) macro=CONSUMER_WAITING_SOURCE; fixture=("$temporary/pi4-display.dtb" 0 pi4-display) ;;
            dvp-enable-skips-reset) macro=CONTROLLER_SOURCE; fixture=("$temporary/pi4-display.dtb" 0 pi4-display) ;;
            dvp-enable-no-release)
                macro=CONSUMER_REQUESTS_SOURCE; fixture=("$temporary/pi4-display.dtb" 0 pi4-display) ;;
            board-range-not-grown)
                macro=PLATFORM_BINDING_SOURCE; fixture=("$root/boot/rpi/firmware/bcm2711-rpi-4-b.dtb" 0 pi4) ;;
            board-range-shrinks)
                macro=PLATFORM_BINDING_SOURCE; fixture=("$temporary/pi4-asb-long.dtb" 0 pi4-asb-long) ;;
            board-range-page-rule-skipped)
                macro=PLATFORM_BINDING_SOURCE; fixture=("$temporary/pi4-asb-page.dtb" 0 pi4-asb-page) ;;
            board-bcm-every-node-loses-clocks)
                macro=UNUSED_MUTATION_SOURCE; bcm_source="$temporary/$mutation.c"
                fixture=("$temporary/pi4-pm-other.dtb" 0 pi4-pm-other) ;;
            board-bcm-*)
                macro=UNUSED_MUTATION_SOURCE; bcm_source="$temporary/$mutation.c"
                fixture=("$root/boot/rpi/firmware/bcm2711-rpi-4-b.dtb" 0 pi4) ;;
            pm-clock-rule-ignored)
                macro=DEPENDENCIES_SOURCE; fixture=("$root/boot/rpi/firmware/bcm2711-rpi-4-b.dtb" 0 pi4) ;;
            pm-clock-rule-drops-resets)
                macro=DEPENDENCIES_SOURCE; fixture=("$temporary/pi4-pm-other.dtb" 0 pi4-pm-other) ;;
            platform-malformed-device-ends-bus|platform-malformed-device-collected)
                macro=COLLECT_SOURCE; fixture=("$temporary/bad-devices.dtb" 0 bad-devices) ;;
            platform-malformed-bus-skipped)
                macro=COLLECT_SOURCE; fixture=("$temporary/bad-bus.dtb" invalid malformed) ;;
            pm-kept-from-drivers)
                macro=MANAGED_NODES_SOURCE; fixture=("$temporary/pi4-v3d.dtb" 0 pi4-v3d) ;;
            v3d-waiting-ignores-power)
                macro=CONSUMER_WAITING_SOURCE; fixture=("$temporary/pi4-v3d.dtb" 0 pi4-v3d) ;;
            v3d-enable-skips-power-domain) macro=CONTROLLER_SOURCE; fixture=("$temporary/pi4-v3d.dtb" 0 pi4-v3d) ;;
            resets-planned-before-clocks|power-planned-after-clocks)
                macro=DEPENDENCIES_SOURCE; fixture=("$temporary/pi4-v3d.dtb" 0 pi4-v3d) ;;
            *) macro=CONTROLLER_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
        esac
        clang "${flags[@]}" "-D$macro=\"$temporary/$mutation.c\"" \
            "$root/testing/firmware/platform_bus_test.c" "$root/librt/libfdt/parser.c" \
            "$root/services/deviced/firmware/bindings/pci.c" "$bcm_source" \
            -o "$temporary/$mutation"
        if "$temporary/$mutation" "${fixture[@]}" > "$temporary/$mutation.log" 2>&1; then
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
