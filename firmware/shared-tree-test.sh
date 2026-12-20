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
               librt/libddk/include librt/libds/include librt/libgracht/include librt/libusb/include \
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
for fixture in bad-reg bad-tail; do
    "$temporary/platform" "$temporary/$fixture.dtb" invalid malformed
done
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
    "read-accepts-length-change": ("librt/libddk/devices/firmware-node.c",
                                   "    if (request->Length != length) {", "    if (0) {"),
    "read-keeps-failed-description": ("librt/libddk/devices/firmware-node.c",
                                      "error:\n    free(data);\n    return status;",
                                      "error:\n    return status;"),
    "parse-accepts-duplicates": ("librt/libddk/devices/firmware-node.c",
                                 "            if (!strcmp(__RecordName(&result, earlier), __RecordName(&result, offset))) {",
                                 "            if (0) {"),
    "no-hold-back": ("services/deviced/dependency/consumer/waiting.c",
                     "    return missing != 0;\n}", "    return 0;\n}"),
    "disable-ignores-users": ("services/deviced/dependency/controller/controller.c",
                              "    if ((kinds & DEVICE_CONTROLLER_GPIO) && controller->GpioUsers != 0) {", "    if (0) {"),
    "stop-running-clock": ("services/deviced/dependency/controller/clock-owner.c",
                           "        if (!enabled) {", "        if (1) {"),
    "call-ended-controller": ("services/deviced/dependency/controller/calls.c",
                              "    if (controller->State == DmControllerEnded) {\n        return OS_ENOTCONNECTED;\n    }\n    return OS_EOK;",
                              "    return OS_EOK;"),
    "no-deadline": ("librt/libddk/ipc/request-wait.c",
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
    "release-without-binding-job": ("services/deviced/bus/platform/lifecycle/waiting.c",
                                    "        if (status != OS_EOK) {\n            continue;\n        }",
                                    "        (void)status;"),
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
                                 "    if (status != OS_EOK) {\n        return DmOwnerDriverResult(status);\n    }",
                                 "    status = DmControllerClockGetRate(node->Controller, state->Clock, rate);\n"
                                 "    if (status != OS_EOK) {\n        return status;\n    }"),
    # The minimum rate request, from the libddk wrapper to the request sent
    # to the controller driver.
    "min-rate-unsupported-passed": ("services/deviced/dependency/controller/clock-owner.c",
        "    status = DmControllerClockSetMinRate(node->Controller, state->Clock, minimum, rate);\n"
        "    if (status != OS_EOK) {\n        return DmOwnerDriverResult(status);\n    }",
        "    status = DmControllerClockSetMinRate(node->Controller, state->Clock, minimum, rate);\n"
        "    if (status != OS_EOK) {\n        return status;\n    }"),
    "min-rate-not-sent": ("services/deviced/dependency/controller/calls.c",
        "    sent = ctt_clock_set_min_rate(GetGrachtClient(), &msg.base, target->DeviceId, clock, minimum);",
        "    sent = ctt_clock_set_min_rate(GetGrachtClient(), &msg.base, target->DeviceId, clock, 1);"),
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
    "min-rate-ddk-wrong-request": ("librt/libddk/devices/clock.c",
        "        OSIOCTLREQUEST_CLOCK_MIN_RATE,", "        OSIOCTLREQUEST_CLOCK_RATE,"),
    "min-rate-ddk-slower-accepted": ("librt/libddk/devices/clock.c",
        "    if (request.Rate < hz) {", "    if (0) {"),
    "interrupt-parent-controller-only": ("services/deviced/firmware/tree/resources.c",
                                         "        node->InterruptParent = nodes[index - 1].HasInterruptCells ?",
                                         "        node->InterruptParent = nodes[index - 1].IsInterruptController ?"),
    "request-without-dependency-lock": ("services/deviced/dependency/consumer/requests.c",
                                        "    DmDependencyLock();\n    status = __RequestLocked(", "    status = __RequestLocked("),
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
        "    gpio->GpioUsers++;\n    return OS_EOK;\n}\n\noserr_t\nDmGpioInterruptDisconnectAcpi(",
        "    return OS_EOK;\n}\n\noserr_t\nDmGpioInterruptDisconnectAcpi("),
    "acpi-idle-pin-kept": ("services/deviced/dependency/controller/gpio.c",
        "    if (status == OS_ENOENT) {\n        status = OS_ENOTCONNECTED;", "    if (0) {\n        status = OS_ENOTCONNECTED;"),
    "acpi-route-pin-not-sent": ("services/deviced/dependency/controller/calls.c",
        "    sent = ctt_gpio_interrupt_route(GetGrachtClient(), &msg.base, target->DeviceId, pin, flags);",
        "    sent = ctt_gpio_interrupt_route(GetGrachtClient(), &msg.base, target->DeviceId, 0, flags);"),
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
        "    status = rules->Stage.CheckIdle(rules->Stage.Context, DeviceStop);\n    if (status == OS_EOK) {\n        status = DmConsumerReset(consumer, principal);\n    }"),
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
        "        prepared->Owner->Users--;\n        prepared->Token = NULL;",
        "        prepared->Token = NULL;"),
    "reset-acquire-no-user": ("services/deviced/dependency/consumer/prepare.c",
        "        prepared->Owner->Users++;\n        prepared->Token = token;",
        "        prepared->Token = token;"),
    "reset-release-failure-ignored": ("services/deviced/dependency/consumer/prepare.c",
        "could not be released (%u)\",\n                  consumer->Node, prepared->PlanIndex, prepared->Owner->Node, status);\n            return status;",
        "could not be released (%u)\",\n                  consumer->Node, prepared->PlanIndex, prepared->Owner->Node, status);\n            continue;"),
    "reset-acquire-failure-ignored": ("services/deviced/dependency/consumer/prepare.c",
        "could not be acquired again (%u)\",\n                  consumer->Node, prepared->PlanIndex, prepared->Owner->Node, status);\n            return status;",
        "could not be acquired again (%u)\",\n                  consumer->Node, prepared->PlanIndex, prepared->Owner->Node, status);\n            continue;"),
    "reset-argument-unchecked": ("services/deviced/dependency/consumer/requests.c",
        "    status = __CheckReservedWord(consumer, \"device reset\", buffer, length);",
        "    status = OS_EOK;"),
    "reset-ddk-wrong-request": ("librt/libddk/devices/resources.c",
        "        OSIOCTLREQUEST_DEVICE_RESET,",
        "        OSIOCTLREQUEST_ETHERNET_PHY_RESET,"),
    "reset-ddk-nonzero-word": ("librt/libddk/devices/resources.c",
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
    # The firmware display stop request, from the libddk wrapper through the
    # scaler rule of the platform bus to the request sent to the firmware
    # driver, and the firmware kind of a controller.
    "display-not-routed": ("services/deviced/bus/platform/requests/device.c",
        "        case OSIOCTLREQUEST_DISPLAY_STOP_FIRMWARE:\n            return __PlatformDisplayStop(entry, principal, buffer, length);\n",
        ""),
    # The rules the platform bus gives the shared request handler, and what
    # the handler does with them (dependency/consumer/requests.c).
    "platform-rules-no-waiting-release": ("services/deviced/bus/platform/requests/prepare.c",
        "    PlatformWaitingRelease(bus);", "    (void)bus;"),
    "platform-rules-no-kinds": ("services/deviced/bus/platform/requests/prepare.c",
        "    rules->ControllerKinds = PLATFORM_CONTROLLER_KINDS;", "    rules->ControllerKinds = 0;"),
    "enable-no-waiting-release": ("services/deviced/dependency/consumer/requests.c",
        "        rules->ReleaseWaiting(rules->Bus);", "        (void)0;"),
    "stage-not-routed": ("services/deviced/dependency/consumer/requests.c",
        "        case OSIOCTLREQUEST_DEVICE_SET_STAGE:\n            return __RequestStage(consumer, deviceId, principal, buffer, length, rules);\n",
        ""),
    "supply-not-routed": ("services/deviced/dependency/consumer/requests.c",
        "        case OSIOCTLREQUEST_SUPPLY_CONTROL:\n            return __RequestSupply(consumer, deviceId, principal, buffer, length);\n",
        ""),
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
        "    sent = ctt_firmware_stop_display(GetGrachtClient(), &msg.base, target->DeviceId);",
        "    sent = 0;"),
    "stop-display-lost-driver-kept": ("services/deviced/dependency/controller/calls.c",
        "    status = __SendFirmwareStopDisplay(&controller->Target);\n    return DmControllerEndIfDriverLost(controller, status);",
        "    return __SendFirmwareStopDisplay(&controller->Target);"),
    # The display stop waits DM_CONTROLLER_DISPLAY_STOP_DEADLINE_MS, every
    # other request DM_CONTROLLER_CALL_DEADLINE_MS.
    "stop-display-default-deadline": ("services/deviced/dependency/controller/calls.c",
        "        DM_CONTROLLER_DISPLAY_STOP_DEADLINE_MS\n    );",
        "        DM_CONTROLLER_CALL_DEADLINE_MS\n    );"),
    "stop-display-deadline-for-every-call": ("services/deviced/dependency/controller/calls.c",
        "number, DM_CONTROLLER_CALL_DEADLINE_MS);",
        "number, DM_CONTROLLER_DISPLAY_STOP_DEADLINE_MS);"),
    "stop-display-ddk-wrong-request": ("librt/libddk/devices/display.c",
        "        OSIOCTLREQUEST_DISPLAY_STOP_FIRMWARE,", "        OSIOCTLREQUEST_DEVICE_RESET,"),
    "stop-display-ddk-nonzero-word": ("librt/libddk/devices/display.c",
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
                    parse-accepts-duplicates no-hold-back disable-ignores-users stop-running-clock \
                    call-ended-controller no-deadline supply-ignore-opt-out regulator-flag-polarity \
                    regulator-no-settling regulator-no-off-on-delay regulator-accepts-early \
                    release-leaves-on regulator-start-up-no-rollback regulator-gpio-unsupported regulator-selector-unsupported \
                    clock-unsupported-passed loud-plan-collect broken-plan-no-reason stored-plan-short \
                    notice-every-waiting manage-after-prepare interrupt-parent-controller-only \
                    regulator-unknown-off-time-no-delay regulator-off-fails-without-clock \
                    release-without-binding-job free-controller-with-clock-users \
                    unregister-ignores-clock-users fixed-clock-zero-rate fixed-clock-any-node \
                    pins-without-default request-without-dependency-lock controller-not-listed \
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
                    platform-rules-no-waiting-release platform-rules-no-kinds \
                    enable-no-waiting-release stage-not-routed supply-not-routed \
                    owner-key-node-only owner-key-same-kind-twice owner-key-find-ignores-kind \
                    owner-key-users-ignore-kind owner-key-unregister-any-kind \
                    dvp-kept-from-drivers dvp-waiting-ignores-reset dvp-waiting-ignores-clock \
                    dvp-enable-skips-reset dvp-enable-no-release \
                    board-range-not-grown board-range-shrinks board-range-page-rule-skipped \
                    board-bcm-range-any-name board-bcm-range-any-node board-bcm-pm-clocks-kept \
                    board-bcm-every-node-loses-clocks pm-clock-rule-ignored pm-clock-rule-drops-resets \
                    pm-kept-from-drivers v3d-waiting-ignores-power v3d-enable-skips-power-domain \
                    resets-planned-before-clocks power-planned-after-clocks; do
        bcm_source="$root/services/deviced/firmware/boards/bcm.c"
        case "$mutation" in
            route-wrong-clock) macro=CONTROLLERS_SOURCE; fixture=("$root/boot/rpi/firmware/bcm2711-rpi-4-b.dtb" 0 pi4) ;;
            route-accepts-ambiguous|client-ignores-mboxes|client-child-accepts-ambiguous)
                macro=CONTROLLERS_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            node-*) macro=NODE_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            read-*|parse-*) macro=DDK_FIRMWARE_NODE_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            stop-running-clock) macro=CONTROLLER_CLOCK_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            call-ended-controller) macro=CONTROLLER_CALLS_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            no-hold-back) macro=CONSUMER_WAITING_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            release-without-binding-job)
                macro=WAITING_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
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
            regulator-*|release-leaves-on) macro=REGULATOR_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            loud-plan-collect|broken-plan-no-reason|stored-plan-short)
                macro=PLAN_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            notice-every-waiting) macro=WAITING_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            manage-after-prepare) macro=SUPPLY_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            request-without-dependency-lock|enable-no-waiting-release|stage-not-routed|supply-not-routed)
                macro=CONSUMER_REQUESTS_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            platform-rules-*) macro=PLATFORM_PREPARE_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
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
            platform-lease-check-skipped|platform-line-flags-lost)
                macro=INTERRUPTS_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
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
            firmware-ended-controller-used)
                macro=CONTROLLER_FIRMWARE_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            firmware-kind-shared) macro=CONTROLLER_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            firmware-kind-without-client)
                macro=CONTROLLERS_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            stop-display-ddk-*) macro=DDK_DISPLAY_SOURCE; fixture=("$temporary/pi4-display.dtb" 0 pi4-display) ;;
            stop-display-*) macro=CONTROLLER_CALLS_SOURCE; fixture=("$temporary/pi4-display.dtb" 0 pi4-display) ;;
            acpi-never-waits) macro=CONSUMER_WAITING_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            acpi-route-any-kind|acpi-connect-no-user|acpi-idle-pin-kept) macro=GPIO_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            acpi-route-pin-not-sent) macro=CONTROLLER_CALLS_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
            owner-key-*) macro=DEPENDENCY_OWNERS_SOURCE; fixture=("$temporary/alias.dtb" 0 synthetic) ;;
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
