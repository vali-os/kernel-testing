#!/usr/bin/env bash
# Host test of the RP1 UART setup in deviced on the bundled Raspberry Pi 5 and
# Compute Module 5 trees: the clock block as a clock controller and the GPIO
# block as a GPIO and pin controller, both served by a fake rp1 driver, the
# stage and controller requests of an RP1 child, the children that wait for
# an owner, and the removal of the bus (child-resources.c, child.c,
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
               librt/libddk/system/include librt/libds/include librt/libgracht/include librt/libacpi/source/include \
               services/deviced services/deviced/include; do
    includes+=(-I "$root/$include")
done
trees=("$root/boot/rpi/firmware/bcm2712-rpi-5-b.dtb" "$root/boot/rpi/firmware/bcm2712-rpi-cm5-cm5io.dtb")

for source in bus/rp1/child-resources bus/rp1/child bus/rp1/publish bus/rp1/waiting \
              bus/rp1/runtime bus/rp1/rp1 dependency/consumer/requests \
              dependency/consumer/gpio-line dependency/consumer/connections; do
    clang "${flags[@]}" "${includes[@]}" -Wall -Wextra -Wno-unused-parameter -Werror -Wno-unused-command-line-argument \
        -fsyntax-only "$root/services/deviced/$source.c"
done
clang "${flags[@]}" "${includes[@]}" "$root/testing/firmware/rp1_serial_test.c" "$root/librt/libfdt/parser.c" \
    -o "$temporary/rp1-serial"
for tree in "${trees[@]}"; do
    "$temporary/rp1-serial" "$tree"
done

# The Raspberry Pi 5 tree with one more GPIO line on the UART that the test
# enables: "test-gpios", line 9 of the RP1 GPIO block, active low.
uart_path=$(fdtget -t s "${trees[0]}" /__symbols__ uart0)
gpio_phandle=$(fdtget -t x "${trees[0]}" "${uart_path%/*}/gpio@d0000" phandle)
cp "${trees[0]}" "$temporary/pi5-uart-line.dtb"
fdtput -t x "$temporary/pi5-uart-line.dtb" "$uart_path" test-gpios "$gpio_phandle" 9 1
"$temporary/rp1-serial" "$temporary/pi5-uart-line.dtb" line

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
    "            return DmConsumerClockRate(consumer, principal, buffer, length);"
    "            return OS_ENOTSUPPORTED;"
    "stop with an interrupt source held"
    "bus/rp1/child-resources.c"
    "    if (holdsSource) {"
    "    if (0) {"
    "DMA and interrupts keep the preparation of a child without owned entries"
    "bus/rp1/child-resources.c"
    "    if (!__Rp1ChildHasOwnedEntries(child)) {
        return 0;"
    "    if (0) {
        return 0;"
    "stop of a child in use not refused"
    "dependency/consumer/prepare.c"
    "        if (inUse) {
            WARNING(\"DmConsumerSetStage"
    "        if (0) {
            WARNING(\"DmConsumerSetStage"
    "another process accepted"
    "dependency/consumer/prepare.c"
    "    if (consumer->Preparation != NULL && consumer->Preparation->Principal != principal) {"
    "    if (0) {"
    "children get no plan"
    "bus/rp1/child-resources.c"
    "    status = DmConsumerPlanCollect(&child->Consumer);"
    "    status = OS_EOK;"
    "DMA and interrupts given to a child with owned entries before its prepare"
    "bus/rp1/child-resources.c"
    "    if (!__Rp1ChildHasOwnedEntries(child)) {
        return OS_EOK;
    }

    // A bus that is shutting down"
    "    if (1) {
        return OS_EOK;
    }

    // A bus that is shutting down"
    "fixed entries counted as owned"
    "bus/rp1/child-resources.c"
    "        if (!child->Consumer.Plan[i].Fixed) {"
    "        if (1) {"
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
    "I2C kind accepted"
    "bus/rp1/child-resources.c"
    "#define RP1_CONTROLLER_KINDS (DEVICE_CONTROLLER_CLOCK | DEVICE_CONTROLLER_GPIO | DEVICE_CONTROLLER_PINS)"
    "#define RP1_CONTROLLER_KINDS (DEVICE_CONTROLLER_CLOCK | DEVICE_CONTROLLER_GPIO | DEVICE_CONTROLLER_PINS | DEVICE_CONTROLLER_I2C)"
    "owners of the plan not asked by the RP1 waiting release"
    "dependency/consumer/waiting.c"
    "DmConsumerWaitingCheck(consumer, DmWaitingLogNone)"
    "0"
    "publication does not use the waiting check"
    "bus/rp1/publish.c"
    "    waiting = DmConsumerWaitingMark(&child->Consumer, &child->Bus->Lock, DmWaitingLogNotice);"
    "    waiting = 0;"
    "waiting child not named at NOTICE level"
    "bus/rp1/publish.c"
    "&child->Bus->Lock, DmWaitingLogNotice);"
    "&child->Bus->Lock, DmWaitingLogTrace);"
    "owner of a child that has no ID yet ignored"
    "bus/rp1/publish.c"
    "    if (DmConsumerIsWaiting(&child->Consumer, &child->Bus->Lock)) {"
    "    if (1) {"
    "child that still waits bound after its publication"
    "bus/rp1/publish.c"
    "    if (DmConsumerIsWaiting(&child->Consumer, &child->Bus->Lock)) {"
    "    if (0) {"
    "RP1 waiting callback runs while the bus shuts down"
    "bus/rp1/waiting.c"
    "    if (!Rp1BusIsShuttingDown(bus)) {"
    "    if (1) {"
    "child marked without the bus lock"
    "dependency/consumer/waiting.c"
    "    usched_mtx_lock(busLock);

    // The check asks"
    "    // The check asks"
    "mark of a waiting child not kept"
    "dependency/consumer/waiting.c"
    "    consumer->Binding = waiting ? DmConsumerBindingWaiting : DmConsumerBindingAllowed;"
    "    consumer->Binding = DmConsumerBindingAllowed;"
    "marked child read as not waiting"
    "dependency/consumer/waiting.c"
    "    waiting = consumer->Binding == DmConsumerBindingWaiting;"
    "    waiting = 0;"
    "child that is not marked released"
    "dependency/consumer/waiting.c"
    "consumer->Binding != DmConsumerBindingWaiting || "
    ""
    "job queued for a child without an ID"
    "dependency/consumer/waiting.c"
    "    if (deviceId == UUID_INVALID) {"
    "    if (0) {"
    "child without a binding job no longer waits"
    "dependency/consumer/waiting.c"
    "              deviceId);
        return;
    }"
    "              deviceId);
    }"
    "released child keeps its mark"
    "dependency/consumer/waiting.c"
    "__BusName(consumer), consumer->Name);
    consumer->Binding = DmConsumerBindingAllowed;"
    "__BusName(consumer), consumer->Name);"
    "release logged for the platform bus"
    "dependency/consumer/waiting.c"
    "    return consumer->BusName != NULL ? consumer->BusName : \"Platform\";"
    "    return \"Platform\";"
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
    "    uint32_t users = controller->GpioUsers + DmGpioLinesUsers(controller);

    if (controller->PinsNode != FDT_CONTROLLER_NONE) {
        users += DmDependencyUsers(controller->PinsNode, FdtPlatformPins);"
    "    uint32_t users = controller->GpioUsers + DmGpioLinesUsers(controller);

    if (controller->PinsNode != FDT_CONTROLLER_NONE) {
        users += 0;"
    "connections request not routed"
    "dependency/consumer/requests.c"
    "        case OSIOCTLREQUEST_DEVICE_CONNECTIONS:"
    "        case OSIOCTLREQUEST_DEVICE_CONNECTIONS + 1:"
    "connections request refused while the bus shuts down"
    "dependency/consumer/requests.c"
    "            return DmConsumerConnections(consumer, buffer, length);"
    "            if (__RequireRunningBus(rules, deviceId, \"connections request\") != OS_EOK) {
                return OS_EBUSY;
            }
            return DmConsumerConnections(consumer, buffer, length);"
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
    "child request under the dependency lock"
    "dependency/consumer/requests.c"
    "    status = __RequestDependencies(consumer, deviceId, principal, request, buffer, length, rules);
    DmDependencyLock();"
    "    DmDependencyLock();
    status = __RequestDependencies(consumer, deviceId, principal, request, buffer, length, rules);"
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
    "RP1 waiting callback releases no children"
    "bus/rp1/waiting.c"
    "        Rp1WaitingRelease(bus);"
    "        (void)bus;"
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
    DmControllerEnd(&child->Consumer);
    DmDependencyUnlock();
    usched_mtx_unlock(&bus->Lock);"
    "    DmDependencyLock();
    DmDependencyUnlock();
    usched_mtx_unlock(&bus->Lock);"
    "removal allowed while the controller is in use"
    "bus/rp1/runtime.c"
    "        if (Rp1ChildControllerInUse(child)) {"
    "        if (0) {"
    "controller users not counted"
    "dependency/controller/controller.c"
    "        users += DmDependencyUsers(controller->ClockNodes[i].Node, FdtPlatformClock);
    }
    return users;"
    "        users += 0;
    }
    return users;"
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
    "child request keeps the bus lock"
    "bus/rp1/child.c"
    "    status = __Rp1BusRequest(child, principal, request, buffer, length);"
    "    usched_mtx_lock(&child->Bus->Lock);
    status = __Rp1BusRequest(child, principal, request, buffer, length);
    usched_mtx_unlock(&child->Bus->Lock);"
    "child left busy after a failed request"
    "bus/rp1/child.c"
    "    DmConsumerRequestEnd(&child->Consumer, &child->Bus->Lock, &child->Bus->Idle);
    return status;"
    "    if (status == OS_EOK) {
        DmConsumerRequestEnd(&child->Consumer, &child->Bus->Lock, &child->Bus->Idle);
    }
    return status;"
    "DMA preparation ignores a busy child"
    "bus/rp1/child.c"
    "    if (DmConsumerIsBusy(&child->Consumer)) {
        TRACE(\"__Rp1BusPrepareDma"
    "    if (0) {
        TRACE(\"__Rp1BusPrepareDma"
    "removal of the runtime ignores a busy child"
    "bus/rp1/runtime.c"
    "        if (DmConsumerIsBusy(&child->Consumer)) {"
    "        if (0) {"
    "gate does not check the bus again after a wait"
    "dependency/consumer/requests.c"
    "        usched_cnd_wait(busIdle, busLock);
"
    "        usched_cnd_wait(busIdle, busLock);
        if (consumer->RequestState == DmConsumerIdle) {
            break;
        }
"
    "gate does not wake the waiting requests"
    "dependency/consumer/requests.c"
    "    usched_cnd_notify_all(busIdle);
"
    ""
    "child dependencies released under the dependency lock"
    "bus/rp1/child-resources.c"
    "        // here, and their release sends nothing to a driver.
        status = DmConsumerRelease(&child->Consumer);"
    "        // here, and their release sends nothing to a driver.
        DmDependencyLock();
        status = DmConsumerRelease(&child->Consumer);
        DmDependencyUnlock();"
    "clock acquire without the operation lock"
    "dependency/controller/clock-owner.c"
    "    usched_mtx_lock(&node->Controller->OperationLock);
    status = __ClockAcquireLocked(node, dependency, token);
    usched_mtx_unlock(&node->Controller->OperationLock);"
    "    status = __ClockAcquireLocked(node, dependency, token);"
    "waiting children released under the dependency lock"
    "dependency/consumer/requests.c"
    "        rules->ReleaseWaiting(rules->Bus);"
    "        DmDependencyLock();
        rules->ReleaseWaiting(rules->Bus);
        DmDependencyUnlock();"
    "lost driver cleanup not in the operations"
    "bus/rp1/child.c"
    "    .Control = __Rp1BusControl,
    .DriverLost = __Rp1BusDriverLost
"
    "    .Control = __Rp1BusControl
"
    "lost driver cleanup skips the request gate"
    "dependency/consumer/requests.c"
    "    status = DmConsumerRequestBegin(consumer, rules->Lock, rules->Idle, NULL, NULL);"
    "    status = OS_EOK;"
    "lost driver cleanup keeps the controller"
    "dependency/consumer/requests.c"
    "    // No more requests go to the ended driver.
    DmDependencyLock();
    DmControllerEnd(consumer);
"
    "    // No more requests go to the ended driver.
    DmDependencyLock();
"
    "lost driver cleanup keeps the interrupt sources"
    "dependency/consumer/requests.c"
    "    rules->ReleaseInterrupts(rules->Stage.Context);
"
    ""
    "interrupt sources of a lost driver released without the bus lock"
    "bus/rp1/child-resources.c"
    "    usched_mtx_lock(&child->Bus->Lock);
    Rp1RuntimeReleaseChildSources(child);
    usched_mtx_unlock(&child->Bus->Lock);"
    "    Rp1RuntimeReleaseChildSources(child);"
    "lost driver cleanup keeps the preparation"
    "dependency/consumer/requests.c"
    "    DmConsumerPreparationEnd(consumer, &rules->Stage);
"
    ""
    "interrupt sources of a lost driver released after its preparation"
    "dependency/consumer/requests.c"
    "    rules->ReleaseInterrupts(rules->Stage.Context);
    DmConsumerPreparationEnd(consumer, &rules->Stage);
"
    "    DmConsumerPreparationEnd(consumer, &rules->Stage);
    rules->ReleaseInterrupts(rules->Stage.Context);
"
    "users of a lost driver's child asked for under the dependency lock"
    "dependency/consumer/prepare.c"
    "    inUse = checks->InUse(checks->Context);
    if (inUse) {
        ERROR"
    "    DmDependencyLock();
    inUse = checks->InUse(checks->Context);
    DmDependencyUnlock();
    if (inUse) {
        ERROR"
    "release of the sources stops at the first failure"
    "bus/rp1/runtime-source.c"
    "\"stays reserved (%u)\", child->DeviceId, i, request.Allocation, principal, status);
        }"
    "\"stays reserved (%u)\", child->DeviceId, i, request.Allocation, principal, status);
            return;
        }"
    "sources of a lost driver released for another process"
    "bus/rp1/runtime-source.c"
    "        principal = source->Principal;"
    "        principal = child->DeviceId;"
    "group the kernel removed with the process kept as reserved"
    "bus/rp1/runtime-source.c"
    "    if (status != OS_EOK && status != OS_ENOENT) {
        if (source->State != Rp1SourceUnattached"
    "    if (status != OS_EOK) {
        if (source->State != Rp1SourceUnattached"
    "lost driver preparation released while a source or DMA uses the child"
    "dependency/consumer/prepare.c"
    "    if (inUse) {
        ERROR"
    "    if (0) {
        ERROR"
    "stop with a DMA lease held"
    "bus/rp1/child-resources.c"
    "    if (DmDeviceDmaInUse(child->DeviceId)) {"
    "    if (0) {"
    "runtime removed with a DMA lease held"
    "bus/rp1/runtime.c"
    "        if (Rp1ChildHoldsDependencies(child) || DmDeviceDmaInUse(child->DeviceId)) {"
    "        if (Rp1ChildHoldsDependencies(child)) {"
    "GPIO line entry of a child acquires no user"
    "dependency/controller/gpio.c"
    "    } else {
        controller->GpioUsers++;
    }"
    "    }"
    "GPIO line request not routed"
    "dependency/consumer/requests.c"
    "        case OSIOCTLREQUEST_GPIO_LINE:"
    "        case OSIOCTLREQUEST_GPIO_LINE + 1:"
    "firmware node request not routed"
    "dependency/consumer/requests.c"
    "        case OSIOCTLREQUEST_FIRMWARE_NODE:"
    "        case OSIOCTLREQUEST_FIRMWARE_NODE + 1:"
    "firmware node buffer of another size accepted"
    "dependency/consumer/requests.c"
    "    if (buffer == NULL || length != sizeof(struct DeviceFirmwareNodeRequest)) {"
    "    if (buffer == NULL) {"
    "bytes of the driver kept behind the firmware node"
    "dependency/consumer/requests.c"
    "    memset(&request->Data[0], 0, sizeof(request->Data));
"
    ""
    "firmware node outside the device answered"
    "dependency/consumer/requests.c"
    "        consumer->Node,
        request->Depth,"
    "        0,
        request->Depth,"
    "firmware node offset not passed on"
    "dependency/consumer/requests.c"
    "        request->Offset,
        &request->Data[0],"
    "        0,
        &request->Data[0],"
    "firmware node refused before prepare"
    "dependency/consumer/requests.c"
    "            return __RequestFirmwareNode(consumer, deviceId, buffer, length);"
    "            if (!DmConsumerIsPrepared(consumer)) {
                return OS_EBUSY;
            }
            return __RequestFirmwareNode(consumer, deviceId, buffer, length);"
    "firmware node refused while the removal of the bus is prepared"
    "dependency/consumer/requests.c"
    "            return __RequestFirmwareNode(consumer, deviceId, buffer, length);"
    "            if (__RequireRunningBus(rules, deviceId, \"firmware node request\") != OS_EOK) {
                return OS_EBUSY;
            }
            return __RequestFirmwareNode(consumer, deviceId, buffer, length);"
    "firmware node depth not passed on"
    "dependency/consumer/requests.c"
    "        consumer->Node,
        request->Depth,"
    "        consumer->Node,
        0,"
    "lost driver supply choices kept"
    "dependency/consumer/prepare.c"
    "    DmConsumerSupplyChoicesClear(consumer);
"
    ""
    "lost driver preparation released under the dependency lock"
    "dependency/consumer/prepare.c"
    "    status = DmConsumerRelease(consumer);
    if (status != OS_EOK) {
        ERROR"
    "    DmDependencyLock();
    status = DmConsumerRelease(consumer);
    DmDependencyUnlock();
    if (status != OS_EOK) {
        ERROR"
    "children keyed by the root of the PCI host"
    "bus/rp1/child.c"
    "    hostId = child->Bus->Parent->DeviceId;"
    "    hostId = PciHostGetRootDeviceId(child->Bus->Parent->Host);"
    "route without the registry ID of the RP1 function"
    "bus/rp1/child.c"
    "    if (hostId == UUID_INVALID) {
        return OS_EBUSY;"
    "    if (0) {
        return OS_EBUSY;"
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
                   librt/libddk/system/include librt/libds/include librt/libgracht/include librt/libacpi/source/include; do
        mutant_includes+=(-I "$root/$include")
    done
    mutant_includes+=(-I "$mutant/services/deviced" -I "$mutant/services/deviced/include")
    clang "${flags[@]}" "${mutant_includes[@]}" "$mutant/testing/firmware/rp1_serial_test.c" \
        "$root/librt/libfdt/parser.c" -o "$temporary/mutant-test" 2>/dev/null
    failed=0
    # The variant tree runs its GPIO line case only ("line").
    for run in "${trees[@]}" "$temporary/pi5-uart-line.dtb line"; do
        # shellcheck disable=SC2086
        if ! output=$("$temporary/mutant-test" $run 2>&1); then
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
