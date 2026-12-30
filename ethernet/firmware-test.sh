#!/usr/bin/env bash
# Host test of the Ethernet firmware reader and the PHY reset pulse of the
# Ethernet drivers (librt/libddk/eth/firmware.c, firmware-reset.c, and
# their callers in modules/eth/genet/controller.c and
# modules/eth/rp1-gem/controller.c). Runs firmware_test.c on the bundled
# Raspberry Pi 4, Pi 5 and Compute Module 5 trees and on the MACs of
# firmware_fixtures.py, and the GENET lifecycle and RP1 GEM tests, which run
# the real pulse against a fake line request. With --mutation-check, every
# listed change to those files must make a test fail a check.
set -euo pipefail
if [[ $# -gt 1 || ( $# == 1 && ${1:-} != --mutation-check ) ]]; then
    echo "Usage: $0 [--mutation-check]" >&2
    exit 2
fi
root=$(cd "$(dirname "$0")/../.." && pwd)
temporary=$(mktemp -d -t vali-ethernet-firmware-XXXXXX)
trap 'rm -rf "$temporary"' EXIT
python3 "$root/testing/ethernet/firmware_fixtures.py" "$temporary"

# The reader test builds deviced's packing code, as ethernet-test.sh does.
reader_flags=(-std=c11 -fms-extensions -DKERNELAPI= -DKERNELABI= '-DSERVICEAPI=static inline' -DSERVICEABI=
              -D__time64_t=int64_t -DNDEBUG -DVALI -Wno-macro-redefined -Wno-unused-command-line-argument
              -ffunction-sections -fdata-sections -Wl,--gc-sections -fsanitize=address,undefined -g)
for include in kernel/include boot/include librt/libc/include librt/libos/include librt/libfdt/include \
               librt/libddk/system/include librt/libds/include librt/libgracht/include \
               services/deviced services/deviced/include librt; do
    reader_flags+=(-I "$root/$include")
done

# The driver tests build as testing/ethernet/test.sh and rp1-gem-test.sh do.
for protocol in contracts/netadapter contracts/driver device; do
    python3 "$root/librt/libgracht/generator/parser.py" --service "$root/protocols/$protocol.gr" \
        --out "$temporary" --lang-c --client --server >/dev/null
done
driver_flags=(-std=c11 -fms-extensions -DVALI -DMOLLENOS -D_POSIX_C_SOURCE=200809L
              '-DSERVICEAPI=static inline' -DSERVICEABI= -Wall -Wextra -Werror
              -Wno-unused-function -Wno-unused-parameter -Wno-sign-compare -Wno-ignored-attributes
              -ffunction-sections -fdata-sections -fsanitize=address,undefined -g)
for include in testing/netadapter/include testing/include librt/libos/include librt/libgracht/include \
               librt/libddk/system/include librt/libddk/eth/include librt/libds/include librt/libusb/include; do
    driver_flags+=(-I "$root/$include")
done
driver_flags+=(-isystem "$temporary" -idirafter "$root/librt/libc/include")

# Builds the three tests against the modules under $1 and runs them. Returns
# 1 when a build fails, or the exit code of the first run that fails, with
# its output in $temporary/output.
build_and_run() {
    local modules=$1/modules
    local gem=$modules/eth/rp1-gem
    local trees=$root/boot/rpi/firmware

    : > "$temporary/output"
    rm -f "$temporary/reader" "$temporary/lifecycle" "$temporary/rp1-gem"
    clang -I "$1/librt" -I "$1/librt/libddk/eth/include" -I "$modules" "${reader_flags[@]}" "$root/testing/ethernet/firmware_test.c" \
        "$root/librt/libfdt/parser.c" -o "$temporary/reader" >> "$temporary/output" 2>&1 || return 1
    clang "${driver_flags[@]}" "$root/testing/ethernet/lifecycle_test.c" \
        "$modules/eth/genet/controller.c" "$1/librt/libddk/eth/firmware-reset.c" \
        "$root/testing/ethernet/reset_fake.c" \
        -Wl,--gc-sections -o "$temporary/lifecycle" >> "$temporary/output" 2>&1 || return 1
    clang "${driver_flags[@]}" "$root/testing/ethernet/rp1_gem_test.c" "$root/testing/ethernet/logging.c" \
        "$1/librt/libddk/eth/mdio.c" "$gem/axi.c" "$gem/controller.c" "$gem/diagnostics.c" "$gem/link.c" \
        "$gem/mac.c" "$gem/mdio.c" "$gem/process.c" "$gem/queues.c" "$gem/transfer.c" \
        "$1/librt/libddk/eth/firmware-reset.c" "$root/testing/ethernet/reset_fake.c" \
        -Wl,--gc-sections -o "$temporary/rp1-gem" >> "$temporary/output" 2>&1 || return 1
    "$temporary/reader" "$temporary/ethernet.dtb" "$trees/bcm2711-rpi-4-b.dtb" "$trees/bcm2712-rpi-5-b.dtb" \
        "$trees/bcm2712-rpi-cm5-cm5io.dtb" >> "$temporary/output" 2>&1 || return $?
    "$temporary/lifecycle" >> "$temporary/output" 2>&1 || return $?
    "$temporary/rp1-gem" >> "$temporary/output" 2>&1 || return $?
}

if ! build_and_run "$root"; then
    cat "$temporary/output"
    exit 1
fi
cat "$temporary/output"

if [[ "${1:-}" != "--mutation-check" ]]; then
    exit 0
fi

# Each mutation is: name, the file under modules/eth, the exact text in that
# file, its replacement.
mutations=(
    "fixed-link property accepted"
    "common/firmware.c"
    "    if (DeviceFirmwareNodeProperty(&mac->Node, \"fixed-link\", &length) != NULL) {"
    "    if (0) {"
    "managed link accepted"
    "common/firmware.c"
    "    if (DeviceFirmwareNodeProperty(&mac->Node, \"managed\", &length) != NULL) {"
    "    if (0) {"
    "fixed-link child accepted"
    "common/firmware.c"
    "        if (!strcmp(child.Name, \"fixed-link\")) {"
    "        if (0) {"
    "PHY looked up one level below the depth the driver gives"
    "common/firmware.c"
    "    status = DeviceFirmwareTreeRead(device, rules->Depth, &tree);"
    "    status = DeviceFirmwareTreeRead(device, rules->Depth + 1, &tree);"
    "MAC accepted as its own PHY"
    "common/firmware.c"
    "    if (phy->Index == mac->Index) {"
    "    if (0) {"
    "disabled PHY accepted"
    "common/firmware.c"
    "    if (!(phy->Flags & DEVICE_FIRMWARE_NODE_ENABLED)) {"
    "    if (0) {"
    "MDIO bus cells not checked"
    "common/firmware.c"
    "    if (phy->Node.ParentAddressCells != 1 || phy->Node.ParentSizeCells != 0) {"
    "    if (0) {"
    "PHY reg length not checked"
    "common/firmware.c"
    "    if (reg == NULL || length != 4) {"
    "    if (reg == NULL || length < 4) {"
    "PHY address above 31 accepted"
    "common/firmware.c"
    "    if (DDKReadBe32(reg) > __PHY_MAX_ADDRESS) {"
    "    if (0) {"
    "clause 45 PHY accepted"
    "common/firmware.c"
    "    if (clause45) {"
    "    if (0) {"
    "PHY clocks accepted"
    "common/firmware.c"
    "{ \"clocks\", \"resets\", \"power-domains\" };"
    "{ \"resets\", \"power-domains\" };"
    "PHY resets accepted"
    "common/firmware.c"
    "{ \"clocks\", \"resets\", \"power-domains\" };"
    "{ \"clocks\", \"power-domains\" };"
    "PHY power domains accepted"
    "common/firmware.c"
    "{ \"clocks\", \"resets\", \"power-domains\" };"
    "{ \"clocks\", \"resets\" };"
    "PHY supplies accepted"
    "common/firmware.c"
    "        if (__EndsWith(name, \"-supply\")) {"
    "        if (0) {"
    "MDIO node dependencies not checked"
    "common/firmware.c"
    "    status = __CheckNoDependencies(device, &mdio);"
    "    status = OS_EOK;"
    "PHY address not taken from reg"
    "common/firmware.c"
    "    firmware->PhyAddress = DDKReadBe32(reg);"
    "    firmware->PhyAddress = 1;"
    "MDIO node below another node accepted"
    "common/firmware.c"
    "    if (mdio.Parent != mac->Index) {"
    "    if (0) {"
    "MDIO compatible not checked"
    "common/firmware.c"
    "    if (!found) {"
    "    if (0) {"
    "MDIO range outside the MAC accepted"
    "common/firmware.c"
    "    if (!size || base > UINT32_MAX || size > UINT32_MAX || !__InsideRange(macSize, base, size)) {"
    "    if (!size) {"
    "empty MDIO range accepted"
    "common/firmware.c"
    "    if (!size || base > UINT32_MAX"
    "    if (base > UINT32_MAX"
    "MDIO offset not passed on"
    "common/firmware.c"
    "    firmware->MdioOffset = (uint32_t)base;"
    "    firmware->MdioOffset = 0;"
    "differing phy-mode and phy-connection-type accepted"
    "common/firmware.c"
    "    if (alternate != NULL && (length != alternateLength || memcmp(value, alternate, length))) {"
    "    if (0) {"
    "unterminated phy-mode accepted"
    "common/firmware.c"
    "    if (length < 2 || value[length - 1] != 0) {"
    "    if (length < 2) {"
    "phy-mode with a second string accepted"
    "common/firmware.c"
    "        if (length == strlen(g_phyModeNames[i]) + 1 && !memcmp(value, g_phyModeNames[i], length)) {"
    "        if (!strcmp((const char*)value, g_phyModeNames[i])) {"
    "PHY modes off by one"
    "common/firmware.c"
    "            firmware->Mode = (enum EthernetPhyMode)(i + EthernetPhyModeMii);"
    "            firmware->Mode = (enum EthernetPhyMode)(i + EthernetPhyModeGmii);"
    "MAC address length not checked"
    "common/firmware.c"
    "        if (length != sizeof(firmware->Mac)) {"
    "        if (length < sizeof(firmware->Mac)) {"
    "group MAC address accepted"
    "common/firmware.c"
    "        if (nonzero && !(value[0] & 1)) {"
    "        if (nonzero) {"
    "zero MAC address accepted"
    "common/firmware.c"
    "        if (nonzero && !(value[0] & 1)) {"
    "        if (!(value[0] & 1)) {"
    "MAC address properties in another order"
    "common/firmware.c"
    "{ \"mac-address\", \"local-mac-address\", \"address\" };"
    "{ \"address\", \"local-mac-address\", \"mac-address\" };"
    "unsupported max-speed accepted"
    "common/firmware.c"
    "    if (*speed != 0 && *speed != 10 && *speed != 100 && *speed != 1000) {"
    "    if (0) {"
    "higher speed limit taken"
    "common/firmware.c"
    "    if (speed && (!result.MaxSpeed || speed < result.MaxSpeed)) {"
    "    if (speed && (!result.MaxSpeed || speed > result.MaxSpeed)) {"
    "PHY max-speed ignored"
    "common/firmware.c"
    "    status = __Speed(device, &phy.Node, &speed);"
    "    speed = 0; status = OS_EOK;"
    "reset lines on both PHY and MAC accepted"
    "common/firmware.c"
    "    if (line != NULL && legacy != NULL) {"
    "    if (0) {"
    "more than one reset line entry accepted"
    "common/firmware.c"
    "    if (length != __RESET_ENTRY_SIZE) {"
    "    if (length < __RESET_ENTRY_SIZE) {"
    "reset line flags other than active low accepted"
    "common/firmware.c"
    "    if (flags & ~__RESET_ACTIVE_LOW) {"
    "    if (0) {"
    "PHY reset line named on the MAC node"
    "common/firmware.c"
    "        status = __ResetLine(device, tree, phy->Index, \"reset-gpios\", line, length, reset);"
    "        status = __ResetLine(device, tree, mac->Index, \"reset-gpios\", line, length, reset);"
    "legacy reset line named on the PHY node"
    "common/firmware.c"
    "        status = __ResetLine(device, tree, mac->Index, \"phy-reset-gpios\", legacy, legacyLength, reset);"
    "        status = __ResetLine(device, tree, 1, \"phy-reset-gpios\", legacy, legacyLength, reset);"
    "reset line read with depth 0"
    "common/firmware.c"
    "        .Depth = tree->Depth,"
    "        .Depth = 0,"
    "PHY times accepted with the legacy line"
    "common/firmware.c"
    "    if (reset->AssertUs || reset->DeassertUs) {"
    "    if (0) {"
    "PHY assert time read from the release property"
    "common/firmware.c"
    "    status = __ReadOptionalU32(device, &phy->Node, \"reset-assert-us\", &reset->AssertUs);"
    "    status = __ReadOptionalU32(device, &phy->Node, \"reset-deassert-us\", &reset->AssertUs);"
    "legacy duration without its default"
    "common/firmware.c"
    "    duration = __LEGACY_DEFAULT_DURATION_MS;"
    "    duration = 0;"
    "legacy duration left in milliseconds"
    "common/firmware.c"
    "    reset->AssertUs = duration * __US_PER_MS;"
    "    reset->AssertUs = duration;"
    "legacy post delay left in milliseconds"
    "common/firmware.c"
    "    reset->DeassertUs = duration * __US_PER_MS;"
    "    reset->DeassertUs = duration;"
    "legacy duration overflow accepted"
    "common/firmware.c"
    "    if (duration > UINT32_MAX / __US_PER_MS) {
        ERROR(\"Ethernet %u: phy-reset-duration"
    "    if (0) {
        ERROR(\"Ethernet %u: phy-reset-duration"
    "legacy post delay overflow accepted"
    "common/firmware.c"
    "    if (duration > UINT32_MAX / __US_PER_MS) {
        ERROR(\"Ethernet %u: phy-reset-post-delay"
    "    if (0) {
        ERROR(\"Ethernet %u: phy-reset-post-delay"
    "answer written before the reset line is checked"
    "common/firmware.c"
    "    status = __Reset(device, tree, &mac, &phy, &result.Reset);"
    "    *firmware = result;
    status = __Reset(device, tree, &mac, &phy, &result.Reset);"
    "pulse order reversed"
    "common/firmware-reset.c"
    "    status = DeviceGpioLineSetOutput(&reset->Line, DEVICE_GPIO_LINE_ASSERTED);"
    "    status = DeviceGpioLineSetOutput(&reset->Line, DEVICE_GPIO_LINE_RELEASED);"
    "pulse left asserted"
    "common/firmware-reset.c"
    "    status = DeviceGpioLineSet(&reset->Line, DEVICE_GPIO_LINE_RELEASED);"
    "    status = DeviceGpioLineSet(&reset->Line, DEVICE_GPIO_LINE_ASSERTED);"
    "assert wait takes the release time"
    "common/firmware-reset.c"
    "    status = __ResetWait(firmware, reset->AssertUs, \"assert\");"
    "    status = __ResetWait(firmware, reset->DeassertUs, \"assert\");"
    "release wait takes the assert time"
    "common/firmware-reset.c"
    "    return __ResetWait(firmware, reset->DeassertUs, \"release\");"
    "    return __ResetWait(firmware, reset->AssertUs, \"release\");"
    "waits in milliseconds"
    "common/firmware-reset.c"
    "    if (usched_job_sleep_us(microseconds) == 0) {"
    "    if (usched_job_sleep_us(microseconds / 1000) == 0) {"
    "no busy-wait when the job cannot sleep"
    "common/firmware-reset.c"
    "    status = DDKStallUs(microseconds);"
    "    status = OS_EOK;"
    "no pulse with a reset line"
    "common/firmware-reset.c"
    "    if (reset->Source == EthernetResetNone) {"
    "    if (1) {"
    "failed release ignored"
    "common/firmware-reset.c"
    "        ERROR(\"Ethernet %u: releasing the PHY reset line %s failed (%u)\", reset->Line.Device,
              reset->Line.Property, status);
        return status;"
    "        ERROR(\"Ethernet %u: releasing the PHY reset line %s failed (%u)\", reset->Line.Device,
              reset->Line.Property, status);"
    "GENET reads one level"
    "genet/controller.c"
    "    .Depth = 2,"
    "    .Depth = 1,"
    "GENET MDIO compatible not given"
    "genet/controller.c"
    "    .MdioCompatible = GENET_MDIO_COMPATIBLE"
    "    .MdioCompatible = NULL"
    "GENET does not pulse its PHY reset line"
    "genet/controller.c"
    "    status = EthernetFirmwareResetPhy(&controller->Configuration);"
    "    status = OS_EOK;"
    "GENET ignores a failed pulse"
    "genet/controller.c"
    "    status = EthernetFirmwareResetPhy(&controller->Configuration);
    if (status != OS_EOK) {"
    "    status = EthernetFirmwareResetPhy(&controller->Configuration);
    if (0) {"
    "RP1 GEM takes pclk by position"
    "rp1-gem/controller.c"
    "    status = DeviceClockGetRate(deviceId, controller->PclkIndex, &pclkHz);"
    "    status = DeviceClockGetRate(deviceId, 0, &pclkHz);"
    "RP1 GEM accepts a node without pclk"
    "rp1-gem/controller.c"
    "    DeviceFirmwareNodeDestroy(&node);
    if (status != OS_EOK) {
        ERROR(\"RP1 GEM %u: clock-names"
    "    DeviceFirmwareNodeDestroy(&node);
    if (0) {
        ERROR(\"RP1 GEM %u: clock-names"
    "RP1 GEM reads two levels"
    "rp1-gem/controller.c"
    "    .Depth = 1,"
    "    .Depth = 2,"
    "RP1 GEM does not pulse its PHY reset line"
    "rp1-gem/controller.c"
    "    status = EthernetFirmwareResetPhy(&controller->Configuration);"
    "    status = OS_EOK;"
    "RP1 GEM ignores a failed pulse"
    "rp1-gem/controller.c"
    "    status = EthernetFirmwareResetPhy(&controller->Configuration);
    if (status != OS_EOK) {"
    "    status = EthernetFirmwareResetPhy(&controller->Configuration);
    if (0) {"
)

for ((i = 0; i < ${#mutations[@]}; i += 4)); do
    name=${mutations[i]}
    mutant="$temporary/mutant"
    rm -rf "$mutant"
    mkdir -p "$mutant/modules" "$mutant/librt/libddk"
    cp -r "$root/modules/eth" "$mutant/modules/"
    cp -r "$root/librt/libddk/eth" "$mutant/librt/libddk/"
    rel=${mutations[i + 1]}
    if [[ $rel == common/* ]]; then
        mutant_file="$mutant/librt/libddk/eth/${rel#common/}"
    else
        mutant_file="$mutant/modules/eth/$rel"
    fi
    MUTANT_FILE="$mutant_file" BEFORE="${mutations[i + 2]}" AFTER="${mutations[i + 3]}" \
        python3 -c '
import os
path = os.environ["MUTANT_FILE"]
text = open(path).read()
assert text.count(os.environ["BEFORE"]) == 1, os.environ["BEFORE"]
open(path, "w").write(text.replace(os.environ["BEFORE"], os.environ["AFTER"]))
'
    if build_and_run "$mutant" 2>/dev/null; then
        echo "Mutation survived: $name" >&2
        exit 1
    fi
    # Only a failed check counts. A build error or a sanitizer report is not
    # evidence that a check saw the change.
    if ! grep -q "^line [0-9]*:\|^refusal \|Assertion .* failed" "$temporary/output" ||
       grep -q "Sanitizer\|runtime error:\|error:" "$temporary/output"; then
        echo "Mutation did not fail a check: $name" >&2
        cat "$temporary/output" >&2
        exit 1
    fi
    echo "Ethernet firmware mutation rejected: $name"
done
