#!/usr/bin/env bash
# Host test of the RP1 UART setup in deviced on the bundled Raspberry Pi 5 and
# Compute Module 5 trees: the clock owner, the pin state owner and the stage
# requests of an RP1 child (clocks.c, pins.c, steps.c, serial.c and
# child-resources.c in services/deviced/bus/rp1). With --mutation-check,
# every listed change to those files must make the test fail.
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

for source in clocks pins steps serial ethernet child-resources; do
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
# that before any check, so it is not listed here.
mutations=(
    "read-only bits checked after a step"
    "bus/rp1/steps.c"
    "    if ((readback & owned) != (value & owned)) {"
    "    if (readback != value) {"
    "clock not stopped before its input changes"
    "bus/rp1/clocks.c"
    "    __ClockAddStep(clocks, clock, RP1_CLK_UART_CTRL, RP1_CLK_CTRL_ENABLE, 0);"
    ""
    "clock left on the old input"
    "bus/rp1/clocks.c"
    "RP1_CLK_UART_CTRL, RP1_CLK_CTRL_AUXSRC_MASK, RP1_CLK_UART_AUXSRC_XOSC);"
    "RP1_CLK_UART_CTRL, 0, 0);"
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
    "clock rate for every clock"
    "bus/rp1/clocks.c"
    "    if (clock == &clocks->Clocks[Rp1ClockUart]) {"
    "    if (1) {"
    "another process accepted"
    "dependency/consumer/prepare.c"
    "    if (consumer->Preparation != NULL && consumer->Preparation->Principal != principal) {"
    "    if (0) {"
    "clock restored under another UART"
    "bus/rp1/clocks.c"
    "    if (clock->Users == 1) {"
    "    if (1) {"
    "second UART restarts the running clock"
    "bus/rp1/clocks.c"
    "    if (clock->Users == 0) {"
    "    if (1) {"
    "stopped clock not reported"
    "bus/rp1/clocks.c"
    "    if (!(control & RP1_CLK_CTRL_ENABLED)) {"
    "    if (0) {"
    "chip ID not checked"
    "bus/rp1/child-resources.c"
    "    if (child->Bus->ChipId != RP1_CHIP_ID_C0) {
        WARNING(\"__StageCheckPrepare"
    "    if (0) {
        WARNING(\"__StageCheckPrepare"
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
