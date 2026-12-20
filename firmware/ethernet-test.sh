#!/usr/bin/env bash
# Host test of the Ethernet MAC descriptions on the bundled Raspberry Pi 4,
# Pi 5 and Compute Module 5 trees, and of the RP1 Ethernet MAC on its bus:
# prepare and stop through the shared request handler
# (dependency/consumer/requests.c), the PHY reset as GPIO requests and the
# wait for the controller of its reset line (dependency/consumer/phy-reset.c,
# bus/rp1/waiting.c). With
# --mutation-check, every listed change to those files must make the test
# fail a check.
set -euo pipefail
if [[ $# -gt 1 || ( $# == 1 && ${1:-} != --mutation-check ) ]]; then
    echo "Usage: $0 [--mutation-check]" >&2
    exit 2
fi
root=$(cd "$(dirname "$0")/../.." && pwd)
temporary=$(mktemp -d -t vali-ethernet-XXXXXX)
trap 'rm -rf "$temporary"' EXIT
flags=(-std=c11 -fms-extensions -DKERNELAPI= -DKERNELABI= '-DSERVICEAPI=static inline' -DSERVICEABI=
       -D__time64_t=int64_t -DNDEBUG -DVALI -Wno-macro-redefined
       -ffunction-sections -fdata-sections -Wl,--gc-sections -fsanitize=address,undefined -g)
includes=()
for include in kernel/include boot/include librt/libc/include librt/libos/include librt/libfdt/include \
               librt/libddk/include librt/libds/include librt/libgracht/include librt/libacpi/source/include; do
    includes+=(-I "$root/$include")
done
for source in services/deviced/firmware/bindings/ethernet.c services/deviced/dependency/consumer/phy-reset.c \
              services/deviced/dependency/consumer/requests.c \
              services/deviced/bus/rp1/child-resources.c services/deviced/bus/rp1/waiting.c \
              librt/libddk/devices/resources.c librt/libddk/devices/ethernet.c; do
    clang "${flags[@]}" "${includes[@]}" -I "$root/services/deviced" -I "$root/services/deviced/include" \
        -Wno-unused-command-line-argument -fsyntax-only "$root/$source"
done

# Builds the test against the deviced sources under $1 into the binary $2,
# and runs it on the three trees. Returns 1 when the build fails, or the exit
# code of the first run that fails, with its output in $temporary/output.
build_and_run() {
    rm -f "$2"
    : > "$temporary/output"
    clang "${flags[@]}" "${includes[@]}" -I "$1/services/deviced" -I "$1/services/deviced/include" \
        "$1/testing/firmware/ethernet_test.c" "$root/librt/libfdt/parser.c" -o "$2" || return 1
    "$2" "$root/boot/rpi/firmware/bcm2711-rpi-4-b.dtb" 0 > "$temporary/output" 2>&1 || return $?
    "$2" "$root/boot/rpi/firmware/bcm2712-rpi-5-b.dtb" 1 >> "$temporary/output" 2>&1 || return $?
    "$2" "$root/boot/rpi/firmware/bcm2712-rpi-cm5-cm5io.dtb" 2 >> "$temporary/output" 2>&1 || return $?
}

if ! build_and_run "$root" "$temporary/ethernet"; then
    cat "$temporary/output"
    exit 1
fi
cat "$temporary/output"

if [[ "${1:-}" != "--mutation-check" ]]; then
    exit 0
fi

# Each mutation is: name, the file under services/deviced, the exact text in
# that file, its replacement.
mutations=(
    "reset line asserted at the released level"
    "dependency/consumer/phy-reset.c"
    "    uint32_t asserted = (reset->Flags & FDT_GPIO_ACTIVE_LOW) ? 0U : 1U;"
    "    uint32_t asserted = (reset->Flags & FDT_GPIO_ACTIVE_LOW) ? 1U : 0U;"
    "reset line never released"
    "dependency/consumer/phy-reset.c"
    "    status = DmGpioSetValue(reset->Controller, reset->Pin, released);"
    "    status = OS_EOK;"
    "assert time not waited"
    "dependency/consumer/phy-reset.c"
    "    status = __PhyResetDelay(consumer, reset->AssertUs);"
    "    status = OS_EOK;"
    "dependency lock held across the assert time"
    "dependency/consumer/phy-reset.c"
    "    status = DmGpioSetDirection(reset->Controller, reset->Pin, DM_GPIO_OUTPUT, asserted);
    DmDependencyUnlock();"
    "    status = DmGpioSetDirection(reset->Controller, reset->Pin, DM_GPIO_OUTPUT, asserted);"
    "GPIO request without the dependency lock"
    "dependency/consumer/phy-reset.c"
    "    DmDependencyLock();
    status = DmGpioSetValue("
    "    status = DmGpioSetValue("
    "failed pulse not marked"
    "dependency/consumer/phy-reset.c"
    "    consumer->PhyReset.State = DmPhyResetFailed;"
    "    (void)0;"
    "MAC not a user of its reset line"
    "dependency/consumer/phy-reset.c"
    "    status = DmGpioAddUser(reset->Controller);"
    "    status = OS_EOK;"
    "user of the reset line kept after stop"
    "dependency/consumer/requests.c"
    "    DmPhyResetRelease(consumer);
    return OS_EOK;"
    "    return OS_EOK;"
    "user of the reset line kept after destroy"
    "bus/rp1/child-resources.c"
    "    DmDependencyLock();
    DmPhyResetRelease(&child->Consumer);
    DmDependencyUnlock();"
    "    (void)0;"
    "MAC after a failed pulse counts as prepared"
    "dependency/consumer/phy-reset.c"
    "    return consumer->PhyReset.State == DmPhyResetFailed;"
    "    return 0;"
    "DMA and interrupts given after a failed pulse"
    "bus/rp1/child-resources.c"
    "        DmPhyResetHasFailed(&child->Consumer)) {"
    "        0) {"
    "start after a failed pulse"
    "dependency/consumer/requests.c"
    "        if (stage == DeviceStart) {
            TRACE(\"__RequestStage"
    "        if (0) {
            TRACE(\"__RequestStage"
    "prepare after a failed pulse keeps the old preparation"
    "dependency/consumer/requests.c"
    "        if (stage == DevicePrepare) {
            status = __RequestStop(consumer, principal, rules);"
    "        if (stage == DevicePrepare) {
            status = OS_EOK;"
    "clock rate after a failed pulse"
    "dependency/consumer/requests.c"
    "    status = __RequireWorkingPhy(consumer, deviceId, \"clock rate request\");"
    "    status = OS_EOK;"
    "minimum clock rate after a failed pulse"
    "dependency/consumer/requests.c"
    "    status = __RequireWorkingPhy(consumer, deviceId, \"minimum clock rate request\");"
    "    status = OS_EOK;"
    "minimum clock rate while the bus shuts down"
    "dependency/consumer/requests.c"
    "    status = __RequireRunningBus(rules, deviceId, \"minimum clock rate request\");"
    "    status = OS_EOK;"
    "device reset while the bus shuts down"
    "dependency/consumer/requests.c"
    "    status = __RequireRunningBus(rules, deviceId, \"device reset\");"
    "    status = OS_EOK;"
    "supply request after a failed pulse"
    "dependency/consumer/requests.c"
    "    status = __RequireWorkingPhy(consumer, deviceId, \"supply request\");"
    "    status = OS_EOK;"
    "device reset after a failed pulse"
    "dependency/consumer/requests.c"
    "    status = __RequireWorkingPhy(consumer, deviceId, \"device reset\");"
    "    status = OS_EOK;"
    "second pulse after a failed one"
    "dependency/consumer/requests.c"
    "    status = __RequireWorkingPhy(consumer, deviceId, \"PHY reset\");"
    "    status = OS_EOK;"
    "PHY reset before prepare"
    "dependency/consumer/requests.c"
    "    status = DmConsumerRequirePreparedBy(consumer, principal, \"PHY reset\");"
    "    status = OS_EOK;"
    "PHY reset while the bus shuts down"
    "dependency/consumer/requests.c"
    "    status = __RequireRunningBus(rules, deviceId, \"PHY reset\");"
    "    status = OS_EOK;"
    "PHY reset argument not checked"
    "dependency/consumer/requests.c"
    "    status = __CheckReservedWord(consumer, \"PHY reset\", buffer, length);"
    "    status = OS_EOK;"
    "PHY reset served for a child that is not the MAC"
    "bus/rp1/child-resources.c"
    "            if (!Rp1ChildIsEthernet(child)) {
                TRACE(\"Rp1ChildResourceControl"
    "            if (0) {
                TRACE(\"Rp1ChildResourceControl"
    "MAC does not wait for its reset line controller"
    "dependency/consumer/phy-reset.c"
    "    if (!configuration.Reset.GpioPresent || DmGpioIsReady(configuration.Reset.Controller)) {"
    "    if (1) {"
    "MAC clock names not checked"
    "bus/rp1/child-resources.c"
    "    if (node->ClockNamesLength != sizeof(names) || memcmp(node->ClockNames, names, sizeof(names))) {"
    "    if (0) {"
    "users of the GPIO lines not counted as controller users"
    "dependency/controller/controller.c"
    "    users = controller->GpioUsers;
    if"
    "    users = 0;
    if"
)
for ((i = 0; i < ${#mutations[@]}; i += 4)); do
    name=${mutations[i]}
    mutant="$temporary/mutant"
    rm -rf "$mutant"
    mkdir -p "$mutant/testing/firmware"
    cp -r "$root/services" "$mutant/"
    cp "$root/testing/firmware/ethernet_test.c" "$mutant/testing/firmware/"
    MUTANT_FILE="$mutant/services/deviced/${mutations[i + 1]}" BEFORE="${mutations[i + 2]}" AFTER="${mutations[i + 3]}" \
        python3 -c '
import os
path = os.environ["MUTANT_FILE"]
text = open(path).read()
assert text.count(os.environ["BEFORE"]) == 1, os.environ["BEFORE"]
open(path, "w").write(text.replace(os.environ["BEFORE"], os.environ["AFTER"]))
'
    if build_and_run "$mutant" "$temporary/mutant-test" 2>/dev/null; then
        echo "Mutation survived: $name" >&2
        exit 1
    fi
    # Only a failed check counts. A sanitizer report is not evidence that a
    # check saw the change.
    if ! grep -q "^line [0-9]*:" "$temporary/output" || grep -q "Sanitizer\|runtime error:" "$temporary/output"; then
        echo "Mutation crashed instead of failing a check: $name" >&2
        cat "$temporary/output" >&2
        exit 1
    fi
    echo "Ethernet mutation rejected: $name"
done
