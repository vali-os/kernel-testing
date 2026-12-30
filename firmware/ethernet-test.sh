#!/usr/bin/env bash
# Host test of the dependency plans of the Ethernet MACs on the bundled
# Raspberry Pi 4, Pi 5 and Compute Module 5 trees, and of the RP1 Ethernet MAC
# on its bus: prepare and stop through the shared request handler
# (dependency/consumer/requests.c), the reset line of the PHY as a GPIO line
# entry of the MAC's plan, the line requests of its driver, and the wait for
# the line's controller (bus/rp1/waiting.c). With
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
               librt/libddk/system/include librt/libds/include librt/libgracht/include librt/libacpi/source/include; do
    includes+=(-I "$root/$include")
done
for source in services/deviced/dependency/consumer/requests.c \
              services/deviced/bus/rp1/child-resources.c services/deviced/bus/rp1/waiting.c \
              services/deviced/bus/rp1/publish.c librt/libddk/system/devices/resources.c; do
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
    "PHY reset line of the MAC left out of the plan"
    "firmware/bindings/dependencies.c"
    "        if (!__PlatformIsGpioProperty(name)) {"
    "        if (!__PlatformIsGpioProperty(name) || !strcmp(name, \"phy-reset-gpios\")) {"
    "GPIO line request of the MAC not passed on"
    "dependency/consumer/requests.c"
    "            return DmConsumerGpioLine(consumer, deviceId, principal, buffer, length, rules);"
    "            return OS_ENOTSUPPORTED;"
    "GPIO line request while the bus shuts down"
    "dependency/consumer/gpio-line.c"
    "    if (rules->IsShuttingDown != NULL && rules->IsShuttingDown(rules->Bus)) {"
    "    if (0) {"
    "minimum clock rate while the bus shuts down"
    "dependency/consumer/requests.c"
    "    status = __RequireRunningBus(rules, deviceId, \"minimum clock rate request\");"
    "    status = OS_EOK;"
    "device reset while the bus shuts down"
    "dependency/consumer/requests.c"
    "    status = __RequireRunningBus(rules, deviceId, \"device reset\");"
    "    status = OS_EOK;"
    "prepare while the bus shuts down"
    "dependency/consumer/requests.c"
    "        status = __RequireRunningBus(rules, deviceId, \"stage request\");"
    "        status = OS_EOK;"
    "MAC does not wait for its reset line controller"
    "dependency/consumer/waiting.c"
    "        if (DmDependencyFindOwner(&consumer->Plan[i]) != NULL) {"
    "        if (consumer->Plan[i].Kind == FdtPlatformGpio || DmDependencyFindOwner(&consumer->Plan[i]) != NULL) {"
    "users of the GPIO lines not counted as controller users"
    "dependency/controller/controller.c"
    "    uint32_t users = controller->GpioUsers + DmGpioLinesUsers(controller);"
    "    uint32_t users = 0;"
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
