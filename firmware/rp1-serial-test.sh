#!/usr/bin/env bash
# Host test of the RP1 UART setup in deviced on the bundled Raspberry Pi 5 and
# Compute Module 5 trees: the clock block as a clock controller and the GPIO
# block as a GPIO and pin controller, both served by a fake rp1 driver, the
# stage and controller requests of an RP1 child, the children that wait for
# an owner, and the removal of the bus (serial.c, child-resources.c, child.c,
# publish.c, waiting.c, runtime.c and rp1.c in services/deviced/bus/rp1, with
# the clock owner, the pin owner and the controller code of
# services/deviced/dependency). The register work of the driver is tested by
# testing/rp1_clocks_test.py and testing/rp1_gpio_pins_test.py. With
# --mutation-check, every listed change to those files must make the test
# fail.
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
temporary=$(mktemp -d -t vali-rp1-serial-XXXXXX)
trap 'rm -rf "$temporary"' EXIT
flags=(-std=c11 -fms-extensions -DKERNELAPI= -DKERNELABI= '-DSERVICEAPI=static inline' -DSERVICEABI=
       -D__time64_t=int64_t -DNDEBUG -DVALI -Wno-macro-redefined
       -ffunction-sections -fdata-sections -Wl,--gc-sections -fsanitize=address,undefined -g)
includes=()
for include in kernel/include boot/include librt/libc/include librt/libos/include librt/libfdt/include \
               librt/libddk/include librt/libds/include librt/libgracht/include librt/libacpi/source/include \
               services/deviced services/deviced/include; do
    includes+=(-I "$root/$include")
done
trees=("$root/boot/rpi/firmware/bcm2712-rpi-5-b.dtb" "$root/boot/rpi/firmware/bcm2712-rpi-cm5-cm5io.dtb")

for source in bus/rp1/serial bus/rp1/child-resources bus/rp1/child bus/rp1/publish bus/rp1/waiting \
              bus/rp1/runtime bus/rp1/rp1 dependency/consumer/phy-reset dependency/consumer/requests; do
    clang "${flags[@]}" "${includes[@]}" -Wall -Wextra -Wno-unused-parameter -Werror -Wno-unused-command-line-argument \
        -fsyntax-only "$root/services/deviced/$source.c"
done
clang "${flags[@]}" "${includes[@]}" "$root/testing/firmware/rp1_serial_test.c" "$root/librt/libfdt/parser.c" \
    -o "$temporary/rp1-serial"
for tree in "${trees[@]}"; do
    "$temporary/rp1-serial" "$tree"
done

if [[ "${1:-}" != "--mutation-check" ]]; then
    exit 0
fi

# Each mutation is: name, the file under services/deviced, the exact text in
# that file, its replacement. Removing the prepare check of the clock rate
# request reads setup state that does not exist yet. The sanitizer reports
# that before any check, so it is not listed here. The refusal of a disable
# while a clock has users is made twice, by the controller's clock owner and
# by the owner list (owners.c), so a change to one of them alone changes
# nothing and is not listed. The refusal of a pin disable is made twice as
# well, by __ControllerDisable and DmControllerPinsUnregister.
mutations=(
    "clock rate request not handled"
    "dependency/consumer/requests.c"
    "        case OSIOCTLREQUEST_CLOCK_RATE:
            return __RequestClockRate(consumer, deviceId, principal, buffer, length);"
    "        case OSIOCTLREQUEST_CLOCK_RATE:
            return OS_ENOTSUPPORTED;"
    "stop with an interrupt source held"
    "bus/rp1/child-resources.c"
    "    if (__Rp1ChildInUse(child)) {
        WARNING(\"__StageCheckIdle"
    "    if (0) {
        WARNING(\"__StageCheckIdle"
    "clock names not checked"
    "bus/rp1/serial.c"
    "    if (status != OS_EOK || index != RP1_SERIAL_UART_CLOCK_INDEX) {"
    "    if (0) {"
    "another process accepted"
    "dependency/consumer/prepare.c"
    "    if (consumer->Preparation != NULL && consumer->Preparation->Principal != principal) {"
    "    if (0) {"
    "chip ID not checked"
    "bus/rp1/child-resources.c"
    "    if (child->Bus->ChipId != RP1_CHIP_ID_C0) {
        WARNING(\"__StageCheckPrepare"
    "    if (0) {
        WARNING(\"__StageCheckPrepare"
    "controller kinds outside the kinds of the bus accepted"
    "dependency/consumer/requests.c"
    "    if (refused != 0) {"
    "    if (0) {"
    "unknown kind bits answered as a refused kind"
    "dependency/consumer/requests.c"
    "    refused = body->Kinds & DM_CONTROLLER_KNOWN_KINDS & ~rules->ControllerKinds;"
    "    refused = body->Kinds & ~rules->ControllerKinds;"
    "RP1 rules carry no controller kinds"
    "bus/rp1/child-resources.c"
    "    rules->ControllerKinds = RP1_CONTROLLER_KINDS;"
    "    rules->ControllerKinds = 0;"
    "GPIO and pin kinds refused"
    "bus/rp1/child-resources.c"
    "#define RP1_CONTROLLER_KINDS (DEVICE_CONTROLLER_CLOCK | DEVICE_CONTROLLER_GPIO | DEVICE_CONTROLLER_PINS)"
    "#define RP1_CONTROLLER_KINDS (DEVICE_CONTROLLER_CLOCK)"
    "firmware kind accepted"
    "bus/rp1/child-resources.c"
    "#define RP1_CONTROLLER_KINDS (DEVICE_CONTROLLER_CLOCK | DEVICE_CONTROLLER_GPIO | DEVICE_CONTROLLER_PINS)"
    "#define RP1_CONTROLLER_KINDS (DEVICE_CONTROLLER_CLOCK | DEVICE_CONTROLLER_GPIO | DEVICE_CONTROLLER_PINS | DEVICE_CONTROLLER_FIRMWARE)"
    "owners of the plan not asked by the RP1 waiting check"
    "bus/rp1/waiting.c"
    "    if (DmConsumerWaitingCheck(&child->Consumer, log)) {"
    "    if (0) {"
    "publication does not use the RP1 waiting check"
    "bus/rp1/publish.c"
    "    if (Rp1WaitingCheck(child, DmWaitingLogNotice)) {"
    "    if (DmConsumerWaitingCheck(&child->Consumer, DmWaitingLogNotice)) {"
    "pins applied in reverse order"
    "dependency/controller/pins-owner.c"
    "        const struct FdtPinSetting* setting = &state->State.Pins[i];"
    "        const struct FdtPinSetting* setting = &state->State.Pins[state->State.Count - 1U - i];"
    "pins restored in tree order"
    "dependency/controller/pins-owner.c"
    "        const struct FdtPinSetting* setting = &state->State.Pins[state->AppliedCount - 1U];"
    "        const struct FdtPinSetting* setting = &state->State.Pins[state->State.Count - state->AppliedCount];"
    "applied pins kept after a failed apply"
    "dependency/controller/pins-owner.c"
    "            cleanup = __RestoreApplied(controller, state);"
    "            cleanup = OS_EOK;"
    "users of pin states not counted as controller users"
    "dependency/controller/controller.c"
    "    users = controller->GpioUsers;
    if (controller->PinsNode != FDT_CONTROLLER_NONE) {
        users += DmDependencyUsers(controller->PinsNode, FdtPlatformPins);"
    "    users = controller->GpioUsers;
    if (controller->PinsNode != FDT_CONTROLLER_NONE) {
        users += 0;"
    "controller enable while the bus shuts down"
    "dependency/consumer/requests.c"
    "        status = __RequireRunningBus(rules, deviceId, \"controller enable\");"
    "        status = OS_EOK;"
    "RP1 rules never report a bus that shuts down"
    "bus/rp1/child-resources.c"
    "    return Rp1BusIsShuttingDown(bus);"
    "    return 0;"
    "prepare while the bus shuts down"
    "dependency/consumer/requests.c"
    "    status = __RequireRunningBus(rules, deviceId, \"stage request\");"
    "    status = OS_EOK;"
    "controller request without the dependency lock"
    "dependency/consumer/requests.c"
    "    DmDependencyLock();
    status = __RequestLocked("
    "    status = __RequestLocked("
    "controller enable before prepare"
    "dependency/controller/controller.c"
    "    status = DmConsumerRequirePreparedBy(consumer, principal, \"controller enable\");"
    "    status = OS_EOK;"
    "waiting children bound inside the enable request"
    "dependency/consumer/waiting.c"
    "    job = usched_job_queue(__BindWaitingDevice, (void*)(uintptr_t)deviceId);"
    "    __BindWaitingDevice((void*)(uintptr_t)deviceId, NULL);
    job = 1;"
    "waiting children not released after an enable"
    "dependency/consumer/requests.c"
    "        rules->ReleaseWaiting(rules->Bus);"
    "        (void)0;"
    "RP1 rules release no waiting children"
    "bus/rp1/child-resources.c"
    "    Rp1WaitingRelease(bus);"
    "    (void)bus;"
    "other buses not notified on enable"
    "dependency/consumer/requests.c"
    "        DmWaitingNotifyOtherBuses(rules->Bus);"
    "        (void)0;"
    "child with a missing owner bound by the group"
    "bus/rp1/publish.c"
    "firmware->Name, !waiting, &child->DeviceId);"
    "firmware->Name, 1, &child->DeviceId);"
    "second UART asks the driver again"
    "dependency/controller/clock-owner.c"
    "    if (state->State == DmControllerClockFree) {"
    "    if (1) {"
    "clock stopped under another UART"
    "dependency/controller/clock-owner.c"
    "    if (state->Users == 1 && state->State == DmControllerClockStarted &&"
    "    if (state->State == DmControllerClockStarted &&"
    "failed clock start accepted"
    "dependency/controller/clock-owner.c"
    "            status = DmControllerClockSetEnabled(controller, clock, 1);
            if (status != OS_EOK) {"
    "            status = DmControllerClockSetEnabled(controller, clock, 1);
            if (0) {"
    "disable passed on as an enable"
    "dependency/consumer/requests.c"
    "    status = DmControllerControl(consumer, deviceId, principal, request, buffer, length);"
    "    status = DmControllerControl(consumer, deviceId, principal,
                                 OSIOCTLREQUEST_CONTROLLER_ENABLE, buffer, length);"
    "controller kept working after the clock block is removed"
    "bus/rp1/child.c"
    "    DmDependencyLock();
    DmControllerEnd(&child->Consumer);"
    "    DmDependencyLock();"
    "removal allowed while the controller is in use"
    "bus/rp1/runtime.c"
    "        if (Rp1ChildControllerInUse(child)) {"
    "        if (0) {"
    "controller users not counted"
    "dependency/controller/controller.c"
    "        users += DmDependencyUsers(controller->ClockNodes[i].Node, FdtPlatformClock);
    }
    return users != 0;"
    "        users += 0;
    }
    return users != 0;"
    "destroy releases the children before the controller ends"
    "bus/rp1/rp1.c"
    "    __Rp1EndControllers(bus);
    for (child"
    "    for (child"
    "ended controllers not freed before the children"
    "bus/rp1/rp1.c"
    "    DmDependencyLock();
    DmControllerCollect();"
    "    DmDependencyLock();"
    "bus lock taken under the dependency lock"
    "bus/rp1/rp1.c"
    "    usched_mtx_lock(&bus->Lock);
    DmDependencyLock();
    for (child = bus->Children; child != NULL; child = child->Next) {
        DmControllerEnd("
    "    DmDependencyLock();
    usched_mtx_lock(&bus->Lock);
    for (child = bus->Children; child != NULL; child = child->Next) {
        DmControllerEnd("
)
for ((i = 0; i < ${#mutations[@]}; i += 4)); do
    name=${mutations[i]}
    mutant="$temporary/mutant"
    rm -rf "$mutant"
    mkdir -p "$mutant/services/deviced/bus/rp1" "$mutant/testing/firmware"
    cp -r "$root/services" "$mutant/" 2>/dev/null || true
    cp "$root/testing/firmware/rp1_serial_test.c" "$mutant/testing/firmware/"
    MUTANT_FILE="$mutant/services/deviced/${mutations[i + 1]}" BEFORE="${mutations[i + 2]}" AFTER="${mutations[i + 3]}" \
        python3 -c '
import os
path = os.environ["MUTANT_FILE"]
text = open(path).read()
assert text.count(os.environ["BEFORE"]) == 1, os.environ["BEFORE"]
open(path, "w").write(text.replace(os.environ["BEFORE"], os.environ["AFTER"]))
'
    mutant_includes=()
    for include in kernel/include boot/include librt/libc/include librt/libos/include librt/libfdt/include \
                   librt/libddk/include librt/libds/include librt/libgracht/include librt/libacpi/source/include; do
        mutant_includes+=(-I "$root/$include")
    done
    mutant_includes+=(-I "$mutant/services/deviced" -I "$mutant/services/deviced/include")
    clang "${flags[@]}" "${mutant_includes[@]}" "$mutant/testing/firmware/rp1_serial_test.c" \
        "$root/librt/libfdt/parser.c" -o "$temporary/mutant-test" 2>/dev/null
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
    echo "RP1 UART mutation rejected: $name"
done
