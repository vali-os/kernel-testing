#!/usr/bin/env bash
# Host test of the reset, power domain and I2C controller kinds: their node
# lookup, the reset owner and the power domain owner of a controller with the
# counting they share, its I2C owner, and DeviceReset through the reset owner
# (reset_controller_test.c).
set -euo pipefail
mutation_check=0
if [[ ${1:-} == --mutation-check && $# == 1 ]]; then
    mutation_check=1
elif [[ $# != 0 ]]; then
    echo "Usage: $0 [--mutation-check]" >&2
    exit 2
fi
root=$(cd "$(dirname "$0")/../.." && pwd)
temporary=$(mktemp -d -t vali-reset-ctrl-XXXXXX)
trap 'rm -rf "$temporary"' EXIT

cat > "$temporary/synth.dts" <<'DTS'
/dts-v1/;
/ {
    #address-cells = <1>;
    #size-cells = <1>;
    resets@1000 {
        compatible = "test,resets";
        #reset-cells = <1>;
    };
    lost-client {
        compatible = "test,lost-client";
        mboxes = <77>;
    };
    mailbox-off@e000 {
        compatible = "test,mailbox";
        #mbox-cells = <0>;
        phandle = <14>;
        status = "disabled";
    };
    off-client {
        compatible = "test,off-client";
        mboxes = <14>;
    };
    short-client {
        compatible = "test,short-client";
        mboxes = [00 00 05];
    };
    mailbox@f000 {
        compatible = "test,mailbox";
        #mbox-cells = <0>;
        phandle = <15>;
    };
    kept-client {
        compatible = "test,kept-client";
        mboxes = <15 77>;
        kept-child {
            gpio-controller;
            #gpio-cells = <2>;
            #clock-cells = <1>;
            #reset-cells = <1>;
            #power-domain-cells = <1>;
        };
    };
    dvp@2000 {
        compatible = "test,dvp";
        #clock-cells = <1>;
        #reset-cells = <1>;
        #mbox-cells = <0>;
        phandle = <2>;
    };
    dvp-client {
        compatible = "test,dvp-client";
        mboxes = <2>;
    };
    plain@3000 {
        compatible = "test,plain";
    };
    wide@4000 {
        compatible = "test,wide";
        #clock-cells = <2>;
        #reset-cells = <2>;
        #power-domain-cells = <2>;
    };
    domains@a000 {
        compatible = "test,domains";
        #power-domain-cells = <1>;
    };
    pm@b000 {
        compatible = "test,pm";
        #power-domain-cells = <1>;
        #reset-cells = <1>;
    };
    expander@c000 {
        compatible = "test,expander";
        gpio-controller;
        #gpio-cells = <2>;
        #mbox-cells = <0>;
        phandle = <12>;
    };
    expander-client {
        compatible = "test,expander-client";
        mboxes = <12>;
    };
    off@d000 {
        compatible = "test,off";
        status = "disabled";
    };
    mailbox@5000 {
        compatible = "test,mailbox";
        #mbox-cells = <0>;
        phandle = <5>;
    };
    firmware {
        compatible = "test,firmware";
        mboxes = <5>;
        child-resets {
            #reset-cells = <1>;
        };
        child-clocks {
            #clock-cells = <1>;
        };
    };
    mailbox@6000 {
        compatible = "test,mailbox";
        #mbox-cells = <0>;
        phandle = <6>;
    };
    firmware-twice {
        compatible = "test,firmware";
        mboxes = <6>;
        first {
            #clock-cells = <1>;
            #reset-cells = <1>;
        };
        second {
            #clock-cells = <1>;
            #reset-cells = <1>;
        };
    };
    pinreset@9000 {
        compatible = "test,pinreset";
        #reset-cells = <1>;
        #mbox-cells = <0>;
        phandle = <9>;
        pinreset-state {
            pins = "gpio1";
        };
    };
    pinreset-client {
        compatible = "test,pinreset-client";
        mboxes = <9>;
    };
    device@7000 {
        compatible = "test,device";
    };
    sibling@8000 {
        compatible = "test,device";
    };
};
DTS
dtc -q -I dts -O dtb -o "$temporary/synth.dtb" "$temporary/synth.dts"

flags=(-std=c11 -fms-extensions -DKERNELAPI= -DKERNELABI= '-DSERVICEAPI=static inline' -DSERVICEABI=
       -D__time64_t=int64_t -DNDEBUG -DVALI -Wno-macro-redefined
       -ffunction-sections -fdata-sections -Wl,--gc-sections -fsanitize=address,undefined -g)
for include in kernel/include boot/include librt/libos/include librt/libfdt/include \
               librt/libddk/system/include librt/libds/include librt/libgracht/include librt/libacpi/source/include; do
    flags+=(-I "$root/$include")
done
flags+=(-idirafter "$root/librt/libc/include")

# Builds the test against the services/deviced tree under source_root and
# runs it. The test includes the deviced sources by their path relative to
# the test file, so the test file is copied next to that tree.
build_and_run() {
    local source_root="$1"
    local output="$2"
    mkdir -p "$source_root/testing/firmware"
    if [[ "$source_root" != "$root" ]]; then
        cp "$root/testing/firmware/reset_controller_test.c" "$source_root/testing/firmware/"
    fi
    clang "${flags[@]}" -I "$source_root/services/deviced" -I "$source_root/services/deviced/include" \
        "$source_root/testing/firmware/reset_controller_test.c" "$root/librt/libfdt/parser.c" \
        -o "$temporary/reset-ctrl"
    "$temporary/reset-ctrl" "$temporary/synth.dtb" > "$output" 2>&1
}

if ! build_and_run "$root" "$temporary/run.log"; then
    cat "$temporary/run.log"
    exit 1
fi
cat "$temporary/run.log"

if [[ $mutation_check -eq 0 ]]; then
    exit 0
fi

# Each mutation is: name, the file under services/deviced, the exact text in
# that file, its replacement. The refusal of a disable while a reset line or
# power domain has users is made by DmControllerSwitchesUnregister and again
# by the owner list (owners.c), so a change to one of them alone changes
# nothing and is not listed. The same goes for the I2C users in
# DmI2cUnregister. The check before any change in __ControllerDisable is
# listed: a disable of two kinds would take the owner of the other kind away
# first.
python3 - "$root" "$temporary" <<'PY' > "$temporary/mutations.txt"
import sys
mutations = [
    ("first acquire switches nothing on", "dependency/controller/switch-owner.c",
     "    if (slot->State == DmControllerSwitchFree) {",
     "    if (0) {"),
    ("every acquire switches on", "dependency/controller/switch-owner.c",
     "    if (slot->State == DmControllerSwitchFree) {",
     "    if (1) {"),
    ("every release switches off", "dependency/controller/switch-owner.c",
     "    if (slot->Users == 1 && DmControllerIsWorking(set->Controller)) {",
     "    if (DmControllerIsWorking(set->Controller)) {"),
    ("last release switches nothing off", "dependency/controller/switch-owner.c",
     "    if (slot->Users == 1 && DmControllerIsWorking(set->Controller)) {",
     "    if (0) {"),
    ("numbers not counted apart", "dependency/controller/switch-owner.c",
     "        if (slot->State != DmControllerSwitchFree && slot->Number == number) {",
     "        if (slot->State != DmControllerSwitchFree) {"),
    ("failed switch on hands out a token", "dependency/controller/switch-owner.c",
     "                  set->Node, set->Name, number, status);\n            return status;\n        }",
     "                  set->Node, set->Name, number, status);\n        }"),
    ("driver unsupported passed on", "dependency/controller/switch-owner.c",
     "            status = DmOwnerDriverResult(status);\n            ERROR(\"__SwitchAcquire",
     "            ERROR(\"__SwitchAcquire"),
    ("failed switch off drops the token", "dependency/controller/switch-owner.c",
     "                  set->Node, set->Name, slot->Number, status);\n            return status;",
     "                  set->Node, set->Name, slot->Number, status);"),
    ("gone driver keeps the token", "dependency/controller/switch-owner.c",
     "        if (status != OS_EOK && DmControllerIsWorking(set->Controller)) {",
     "        if (status != OS_EOK) {"),
    ("ended controller hands out a token", "dependency/controller/switch-owner.c",
     "    if (!DmControllerIsWorking(set->Controller)) {\n        return OS_ENOTCONNECTED;\n    }",
     ""),
    ("ended controller found as owner", "dependency/controller/switch-owner.c",
     "    if (set->Controller->State != DmControllerWorking) {\n        return 0;\n    }\n    return __SwitchSelects(set, dependency);",
     "    return __SwitchSelects(set, dependency);"),
    ("number user count unlimited", "dependency/controller/switch-owner.c",
     "    if (slot->Users == UINT32_MAX) {",
     "    if (0) {"),
    ("number users not counted down", "dependency/controller/switch-owner.c",
     "    slot->Users--;\n", ""),
    ("two-cell entry accepted", "dependency/controller/switch-owner.c",
     "    return dependency->Kind == set->Kind && dependency->ArgumentCount == 1;",
     "    return dependency->Kind == set->Kind;"),
    ("reset owner registered for the clock kind", "dependency/controller/reset-owner.c",
     "&controller->Resets, controller, FdtPlatformReset, \"reset line\", __ResetSwitch);",
     "&controller->Resets, controller, FdtPlatformClock, \"reset line\", __ResetSwitch);"),
    ("reset switch inverted", "dependency/controller/reset-owner.c",
     "    if (on) {\n        return DmControllerResetDeassert(controller, line);",
     "    if (!on) {\n        return DmControllerResetDeassert(controller, line);"),
    ("power domain owner registered for the reset kind", "dependency/controller/power-domain-owner.c",
     "&controller->PowerDomains, controller, FdtPlatformPower, \"power domain\",",
     "&controller->PowerDomains, controller, FdtPlatformReset, \"power domain\","),
    ("power domain switch inverted", "dependency/controller/power-domain-owner.c",
     "    return DmControllerPowerDomainSetEnabled(controller, domain, on);",
     "    return DmControllerPowerDomainSetEnabled(controller, domain, !on);"),
    ("reset users not counted as controller users", "dependency/controller/controller.c",
     "    return consumer->Controller != NULL && __ControllerUsers(consumer->Controller) != 0;",
     "    return consumer->Controller != NULL && __ControllerUsers(consumer->Controller) -\n           DmControllerSwitchesUsers(&consumer->Controller->Resets) != 0;"),
    ("power domain users not counted as controller users", "dependency/controller/controller.c",
     "    return consumer->Controller != NULL && __ControllerUsers(consumer->Controller) != 0;",
     "    return consumer->Controller != NULL && __ControllerUsers(consumer->Controller) -\n           DmControllerSwitchesUsers(&consumer->Controller->PowerDomains) != 0;"),
    ("reset users not counted for ended records", "dependency/controller/controller.c",
     "    return controller->State == DmControllerEnded && __ControllerUsers(controller) == 0 &&",
     "    return controller->State == DmControllerEnded && __ControllerUsers(controller) -\n           DmControllerSwitchesUsers(&controller->Resets) == 0 &&"),
    ("power domain users not counted for ended records", "dependency/controller/controller.c",
     "    return controller->State == DmControllerEnded && __ControllerUsers(controller) == 0 &&",
     "    return controller->State == DmControllerEnded && __ControllerUsers(controller) -\n           DmControllerSwitchesUsers(&controller->PowerDomains) == 0 &&"),
    ("disable checks reset users too late", "dependency/controller/controller.c",
     "    if ((kinds & DEVICE_CONTROLLER_RESET) && DmControllerSwitchesUsers(&controller->Resets) != 0) {",
     "    if (0) {"),
    ("disable checks power domain users too late", "dependency/controller/controller.c",
     "    if ((kinds & DEVICE_CONTROLLER_POWER_DOMAIN) && DmControllerSwitchesUsers(&controller->PowerDomains) != 0) {",
     "    if (0) {"),
    ("disable keeps the reset owner", "dependency/controller/controller.c",
     "    if (kinds & DEVICE_CONTROLLER_RESET) {\n        status = DmControllerResetsUnregister(controller);",
     "    if (0) {\n        status = DmControllerResetsUnregister(controller);"),
    ("disable keeps the power domain owner", "dependency/controller/controller.c",
     "    if (kinds & DEVICE_CONTROLLER_POWER_DOMAIN) {\n        status = DmControllerPowerDomainsUnregister(controller);",
     "    if (0) {\n        status = DmControllerPowerDomainsUnregister(controller);"),
    ("enable skips the power domain owner", "dependency/controller/controller.c",
     "    if (kinds & DEVICE_CONTROLLER_POWER_DOMAIN) {\n        status = DmControllerPowerDomainsRegister(controller, &nodes);",
     "    if (0) {\n        status = DmControllerPowerDomainsRegister(controller, &nodes);"),
    ("failed enable keeps the clock owner", "dependency/controller/controller.c",
     "    if (registered & DEVICE_CONTROLLER_CLOCK) {",
     "    if (0) {"),
    ("failed enable keeps the pin owner", "dependency/controller/controller.c",
     "    if (registered & DEVICE_CONTROLLER_PINS) {",
     "    if (0) {"),
    ("pin registration not recorded", "dependency/controller/controller.c",
     "        registered |= DEVICE_CONTROLLER_PINS;\n",
     ""),
    ("reset node needs clock cells", "firmware/bindings/controllers.c",
     "    status = __FindOneCellNode(tree, node, device, clients, rules, \"#reset-cells\", &result->ResetNode);",
     "    status = __FindOneCellNode(tree, node, device, clients, rules, \"#clock-cells\", &result->ResetNode);"),
    ("power domain node needs reset cells", "firmware/bindings/controllers.c",
     "    status = __FindOneCellNode(tree, node, device, clients, rules, \"#power-domain-cells\",",
     "    status = __FindOneCellNode(tree, node, device, clients, rules, \"#reset-cells\","),
    ("node of any cell count", "firmware/bindings/controllers.c",
     "    if (cells != 1) {",
     "    if (0) {"),
    ("missing reset node accepted", "firmware/bindings/controllers.c",
     "    if (result->ResetNode == FDT_CONTROLLER_NONE) {",
     "    if (0) {"),
    ("missing power domain node accepted", "firmware/bindings/controllers.c",
     "    if (result->PowerDomainNode == FDT_CONTROLLER_NONE) {",
     "    if (0) {"),
    # One bad "mboxes" costs its own node only (docs of FdtFindControllerNodes).
    ("client nodes searched for every controller", "firmware/bindings/controllers.c",
     "    if (__NeedsClients(device, kinds)) {",
     "    if (1) {"),
    ("bad mboxes entry fails the search", "firmware/bindings/controllers.c",
     "                  node->Name, node->NodeOffset, offset, status);\n            return;",
     "                  node->Name, node->NodeOffset, offset, status);\n            search->Status = status;\n            return;"),
    ("bad mboxes entry logged by the decoder too", "firmware/bindings/controllers.c",
     "        FdtDecodeQuietBegin();\n        status = FdtNextReference(\n            search->Tree,\n            mboxes,\n            length,\n"
     "            \"#mbox-cells\",\n            0,\n            &offset,\n            &mailbox,\n            &arguments\n        );\n"
     "        FdtDecodeQuietEnd();\n",
     "        status = FdtNextReference(\n            search->Tree,\n            mboxes,\n            length,\n"
     "            \"#mbox-cells\",\n            0,\n            &offset,\n            &mailbox,\n            &arguments\n        );\n"),
    ("firmware kind without a client search", "firmware/bindings/controllers.c",
     "    if (kinds & DEVICE_CONTROLLER_FIRMWARE) {\n        return 1;",
     "    if (0) {\n        return 1;"),
    ("GPIO kind without a client search", "firmware/bindings/controllers.c",
     "    if ((kinds & DEVICE_CONTROLLER_GPIO) &&", "    if (0 &&"),
    ("clock kind without a client search", "firmware/bindings/controllers.c",
     "    if ((kinds & DEVICE_CONTROLLER_CLOCK) &&", "    if (0 &&"),
    ("reset kind without a client search", "firmware/bindings/controllers.c",
     "    if ((kinds & DEVICE_CONTROLLER_RESET) &&", "    if (0 &&"),
    ("power domain kind without a client search", "firmware/bindings/controllers.c",
     "    return (kinds & DEVICE_CONTROLLER_POWER_DOMAIN) &&", "    return 0 &&"),
    ("clock users not counted down", "dependency/controller/clock-owner.c",
     "    state->Users--;\n", ""),
    # Stage 3 of the deviced lock rework: requests to drivers run without the
    # dependency lock, owners are reserved before Acquire, and each
    # controller's operations are serialized by its operation lock.
    ("dependency lock held across the switch acquire", "dependency/controller/switch-owner.c",
     "    status = __SwitchAcquireLocked(set, dependency, token);",
     "    DmDependencyLock();\n    status = __SwitchAcquireLocked(set, dependency, token);\n    DmDependencyUnlock();"),
    ("no reservation before Acquire", "dependency/consumer/prepare.c",
     "        owners[i]->Users++;\n    }\n    DmDependencyUnlock();",
     "    }\n    DmDependencyUnlock();"),
    ("reservation not taken back on a failed acquire", "dependency/consumer/prepare.c",
     "            __PrepareTakeBackReservations(owners, preparation->Count > held ? i + 1 : i, consumer->PlanCount);\n",
     ""),
    ("reservation of the entries after a failed one kept", "dependency/consumer/prepare.c",
     "            __PrepareTakeBackReservations(owners, preparation->Count > held ? i + 1 : i, consumer->PlanCount);",
     "            __PrepareTakeBackReservations(owners, i, i + 1);"),
    ("reset reservation not taken back on a failed acquire", "dependency/consumer/prepare.c",
     "            DmDependencyLock();\n            prepared->Owner->Users--;\n            DmDependencyUnlock();\n            return status;",
     "            return status;"),
    ("clock acquire without the operation lock", "dependency/controller/clock-owner.c",
     "    usched_mtx_lock(&node->Controller->OperationLock);\n    status = __ClockAcquireLocked(node, dependency, token);\n    usched_mtx_unlock(&node->Controller->OperationLock);",
     "    status = __ClockAcquireLocked(node, dependency, token);"),
    ("collect frees a record that has users", "dependency/controller/controller.c",
     "    return controller->State == DmControllerEnded && __ControllerUsers(controller) == 0 &&",
     "    return controller->State == DmControllerEnded &&"),
    # The I2C kind (stage 1c of docs/display-modes-hotplug-design.md).
    ("I2C kind refused for a tree device", "dependency/controller/controller.h",
     "DEVICE_CONTROLLER_FIRMWARE | DEVICE_CONTROLLER_I2C | \\\n",
     "DEVICE_CONTROLLER_FIRMWARE | \\\n"),
    ("I2C kind refused by the node lookup", "firmware/bindings/controllers.c",
     "                                 DEVICE_CONTROLLER_I2C | DEVICE_CONTROLLER_PINS |",
     "                                 DEVICE_CONTROLLER_PINS |"),
    ("I2C node not recorded by the lookup", "firmware/bindings/controllers.c",
     "        result.I2cNode = node;\n", ""),
    ("I2C node recorded without the kind", "firmware/bindings/controllers.c",
     "    if (kinds & DEVICE_CONTROLLER_I2C) {\n        result.I2cNode = node;",
     "    if (1) {\n        result.I2cNode = node;"),
    ("enable skips the I2C owner", "dependency/controller/controller.c",
     "        status = DmI2cRegister(controller, &nodes);",
     "        status = OS_EOK;"),
    ("enable does not record the I2C node", "dependency/controller/i2c-owner.c",
     "    controller->I2cNode = nodes->I2cNode;\n", ""),
    ("failed enable keeps the I2C owner", "dependency/controller/controller.c",
     "    if (registered & DEVICE_CONTROLLER_I2C) {",
     "    if (0) {"),
    ("I2C registration not recorded", "dependency/controller/controller.c",
     "        registered |= DEVICE_CONTROLLER_I2C;\n", ""),
    ("disable checks I2C users too late", "dependency/controller/controller.c",
     "    if ((kinds & DEVICE_CONTROLLER_I2C) && DmI2cUsers(controller) != 0) {",
     "    if (0) {"),
    ("disable keeps the I2C owner", "dependency/controller/controller.c",
     "    if (kinds & DEVICE_CONTROLLER_I2C) {\n        status = DmI2cUnregister(controller);",
     "    if (0) {\n        status = DmI2cUnregister(controller);"),
    ("I2C users not counted as controller users", "dependency/controller/controller.c",
     "    users += DmI2cUsers(controller);\n", ""),
    ("freed record keeps the I2C owner", "dependency/controller/controller.c",
     "    status = DmI2cUnregister(controller);\n    if (status != OS_EOK) {\n        ERROR(\"__ControllerFree",
     "    status = OS_EOK;\n    if (status != OS_EOK) {\n        ERROR(\"__ControllerFree"),
    ("ended I2C controller found as owner", "dependency/controller/i2c-owner.c",
     "    return controller->State == DmControllerWorking && dependency->Kind == FdtPlatformI2c;",
     "    return dependency->Kind == FdtPlatformI2c;"),
    ("I2C owner accepts another kind", "dependency/controller/i2c-owner.c",
     "    return controller->State == DmControllerWorking && dependency->Kind == FdtPlatformI2c;",
     "    return controller->State == DmControllerWorking;"),
    ("ended I2C controller hands out a token", "dependency/controller/i2c-owner.c",
     "    if (!DmControllerIsWorking(controller)) {",
     "    if (0) {"),
    ("I2C owner registered for the clock kind", "dependency/controller/i2c-owner.c",
     "    status = DmDependencyRegister(nodes->I2cNode, FdtPlatformI2c, &g_i2cOperations, controller);",
     "    status = DmDependencyRegister(nodes->I2cNode, FdtPlatformClock, &g_i2cOperations, controller);"),
    ("ACPI record starts with node 0", "dependency/controller/controller.c",
     "    controller->I2cNode = FDT_CONTROLLER_NONE;\n    DmControllerResetsInitialize",
     "    DmControllerResetsInitialize"),
    ("users of an ACPI record looked up without a node", "dependency/controller/i2c-owner.c",
     "    if (controller->I2cNode == FDT_CONTROLLER_NONE) {\n        return 0;\n    }\n", ""),
    ("ACPI record unregistered without a node", "dependency/controller/i2c-owner.c",
     "    if (node == FDT_CONTROLLER_NONE) {\n        return OS_EOK;\n    }\n", ""),
]
for name, path, before, after in mutations:
    print(repr((name, path, before, after)))
PY

count=0
while IFS= read -r line; do
    mutant="$temporary/mutant"
    rm -rf "$mutant"
    mkdir -p "$mutant/services"
    cp -r "$root/services/deviced" "$mutant/services/deviced"
    name=$(python3 - "$mutant" "$line" <<'PY'
import ast, sys
mutant = sys.argv[1]
name, path, before, after = ast.literal_eval(sys.argv[2])
target = f"{mutant}/services/deviced/{path}"
text = open(target).read()
assert text.count(before) == 1, name
open(target, "w").write(text.replace(before, after))
print(name)
PY
)
    if build_and_run "$mutant" "$temporary/mutant.log"; then
        echo "Mutation survived: $name" >&2
        exit 1
    fi
    # Only a failed check counts. A sanitizer report is not evidence that a
    # rule of the reset owner was checked.
    if ! grep -q '^CHECK failed at line' "$temporary/mutant.log"; then
        cat "$temporary/mutant.log" >&2
        echo "Mutation did not reach a test assertion: $name" >&2
        exit 1
    fi
    echo "reset controller mutation rejected: $name | $(tail -n 1 "$temporary/mutant.log")"
    count=$((count + 1))
done < "$temporary/mutations.txt"
echo "reset controller mutations rejected: $count"
