#!/usr/bin/env bash
# Host test of the RP1 UART setup in deviced on the bundled Raspberry Pi 5 and
# Compute Module 5 trees: the clock block as a clock controller served by a
# fake rp1 driver, the pin state owner, the stage and controller requests of
# an RP1 child, the children that wait for an owner, and the removal of the
# bus (pins.c, steps.c, serial.c, child-resources.c, child.c, publish.c,
# waiting.c, runtime.c and rp1.c in services/deviced/bus/rp1, with the clock
# owner and the controller code of services/deviced/dependency). The register
# order of the clock block is tested by testing/rp1_clocks_test.py. With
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

for source in pins steps serial ethernet child-resources child publish waiting runtime rp1; do
    clang "${flags[@]}" "${includes[@]}" -Wall -Wextra -Wno-unused-parameter -Werror -Wno-unused-command-line-argument \
        -fsyntax-only "$root/services/deviced/bus/rp1/$source.c"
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
# that before any check, so it is not listed here. The check of only the
# owned bits after a step (steps.c) is not listed either: it was reached
# through the read-only ENABLED bit of a clock register, which deviced no
# longer writes, and no pin register has a read-only bit. The refusal of a
# disable while a clock has users is made twice, by the controller's clock
# owner and by the owner list (owners.c), so a change to one of them alone
# changes nothing and is not listed.
mutations=(
    "clock rate not asked from the driver"
    "bus/rp1/child-resources.c"
    "            if (__Rp1ChildHasPlan(child)) {
                return __Rp1ChildClockRateRequest("
    "            if (0) {
                return __Rp1ChildClockRateRequest("
    "pad output driver left off"
    "bus/rp1/pins.c"
    "        uint32_t             clear = RP1_PADS_OUTPUT_DISABLE;"
    "        uint32_t             clear = 0;"
    "bias not applied"
    "bus/rp1/pins.c"
    "            set |= pulls[pin->Bias];"
    "            (void)pulls;"
    "output override kept"
    "bus/rp1/pins.c"
    "            RP1_GPIO_CTRL_FUNCSEL_MASK | RP1_GPIO_CTRL_OUTOVER_MASK | RP1_GPIO_CTRL_OEOVER_MASK,"
    "            RP1_GPIO_CTRL_FUNCSEL_MASK,"
    "restore does not walk back"
    "bus/rp1/steps.c"
    "        i = *changed - 1;"
    "        i = 0;"
    "failed step not restored"
    "bus/rp1/steps.c"
    "        *changed = i + 1;"
    "        *changed = i;"
    "stop with an interrupt source held"
    "bus/rp1/child-resources.c"
    "    if (__Rp1ChildInUse(child)) {
        WARNING(\"__StageCheckIdle"
    "    if (0) {
        WARNING(\"__StageCheckIdle"
    "other functions accepted"
    "bus/rp1/pins.c"
    "    } else if (strcmp(function, \"gpio\") == 0) {"
    "    } else if (1) {"
    "lines outside UART0 accepted"
    "bus/rp1/pins.c"
    "    if (function == RP1_GPIO_CTRL_FUNCSEL_UART0 &&"
    "    if (function == RP1_GPIO_CTRL_FUNCSEL_UART0 && 0 &&"
    "lines past GPIO 53 accepted"
    "bus/rp1/pins.c"
    "    if (number >= RP1_GPIO_COUNT) {"
    "    if (0) {"
    "every line in bank 0"
    "bus/rp1/pins.c"
    "        __PinBank(pin->Gpio, &bank, &line);"
    "        bank = 0;
        line = pin->Gpio;"
    "every line gets the UART function"
    "bus/rp1/pins.c"
    "            pin->Function
        );"
    "            RP1_GPIO_CTRL_FUNCSEL_UART0
        );"
    "repeated line accepted"
    "bus/rp1/pins.c"
    "            if (walk->Pins[i].Gpio == gpio) {"
    "            if (0) {"
    "line of another pin state accepted"
    "bus/rp1/pins.c"
    "                if (state->Lines[i] == walk->Pins[j].Gpio) {"
    "                if (0) {"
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
    "controller kinds other than clock accepted"
    "bus/rp1/child-resources.c"
    "    if ((body->Kinds & ~DEVICE_CONTROLLER_CLOCK) != 0) {"
    "    if (0) {"
    "controller enable while the bus shuts down"
    "bus/rp1/child-resources.c"
    "    if (request == OSIOCTLREQUEST_CONTROLLER_ENABLE && Rp1BusIsShuttingDown(child->Bus)) {"
    "    if (0) {"
    "controller request without the dependency lock"
    "bus/rp1/child-resources.c"
    "    DmDependencyLock();
    status = DmControllerControl("
    "    status = DmControllerControl("
    "controller enable before prepare"
    "dependency/controller/controller.c"
    "    status = DmConsumerRequirePreparedBy(consumer, principal, \"controller enable\");"
    "    status = OS_EOK;"
    "waiting children bound inside the enable request"
    "bus/rp1/waiting.c"
    "        job = usched_job_queue(__Rp1BindWaiting, (void*)(uintptr_t)child->DeviceId);"
    "        __Rp1BindWaiting((void*)(uintptr_t)child->DeviceId, NULL);
        job = 1;"
    "waiting children not released after an enable"
    "bus/rp1/child-resources.c"
    "        Rp1WaitingRelease(child->Bus);"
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
    "bus/rp1/child-resources.c"
    "    status = DmControllerControl(&child->Consumer, child->DeviceId, principal, request, buffer, length);"
    "    status = DmControllerControl(&child->Consumer, child->DeviceId, principal,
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
    "bus/rp1/child-resources.c"
    "            users += DmDependencyUsers(controller->ClockNodes[i].Node);"
    "            users += 0;"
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
