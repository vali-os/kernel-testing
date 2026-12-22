"""Check the brcm-soc module (modules/platform/brcm-soc): its HDMI dvp block
against a model of the dvp registers, the block table that picks a block by
its compatible, and the GPIO block next to it, on a POSIX host with
ASan/UBSan. Also builds every module source with the Vali compiler."""
import argparse

import brcm_soc_runner

# Each mutation must make a CHECK in brcm_soc_dvp_test.c fail. A mutation of
# the "unknown clock" refusal in __CheckClock is not listed: the clock is then
# looked up past the end of the bit table, which the sanitizer reports before
# any CHECK. The "too many clocks" mutation covers the same rule. A failed
# read of the parent rate leaves the rate at 0, which the zero check refuses
# as well, so skipping the status check alone changes nothing.
MUTATIONS = (
    ("reset register offset", "dvp.h",
     "#define DVP_RESET_REGISTER 0x04U", "#define DVP_RESET_REGISTER 0x08U"),
    ("gate register offset", "dvp.h",
     "#define DVP_GATE_REGISTER 0x08U", "#define DVP_GATE_REGISTER 0x04U"),
    ("clock 0 gate bit", "dvp.h",
     "#define DVP_GATE_CLOCK0_BIT 3U", "#define DVP_GATE_CLOCK0_BIT 2U"),
    ("clock 1 gate bit", "dvp.h",
     "#define DVP_GATE_CLOCK1_BIT 4U", "#define DVP_GATE_CLOCK1_BIT 5U"),
    ("too few resets", "dvp.h",
     "#define DVP_RESET_COUNT 6U", "#define DVP_RESET_COUNT 5U"),
    ("too many resets", "dvp.h",
     "#define DVP_RESET_COUNT 6U", "#define DVP_RESET_COUNT 7U"),
    ("too many clocks", "dvp.h",
     "#define DVP_CLOCK_COUNT 2U", "#define DVP_CLOCK_COUNT 3U"),
    ("range length not checked", "dvp.h",
     "#define DVP_MINIMUM_LENGTH (DVP_GATE_REGISTER + 4U)",
     "#define DVP_MINIMUM_LENGTH (DVP_GATE_REGISTER + 0x0cU)"),
    ("short range accepted", "dvp.c",
     "    if (registers->Type != DeviceIoMemoryBased || registers->Access.Memory.Length < DVP_MINIMUM_LENGTH) {",
     "    if (registers->Type != DeviceIoMemoryBased) {"),
    ("run does not clear the bit", "dvp.c",
     "        value &= ~(1U << bit);", "        (void)0;"),
    ("stop does not set the bit", "dvp.c",
     "        value |= 1U << bit;", "        (void)0;"),
    ("polarity inverted", "dvp.c",
     "    if (stop) {\n        value |= 1U << bit;", "    if (!stop) {\n        value |= 1U << bit;"),
    ("other bits dropped", "dvp.c",
     "    value = (uint32_t)DeviceIoRead(block->Registers, reg, sizeof(uint32_t));",
     "    value = (uint32_t)DeviceIoRead(block->Registers, reg, sizeof(uint32_t)) & 0x3fU;"),
    ("write dropped", "dvp.c",
     "    oserr = DeviceIoWrite(block->Registers, reg, value, sizeof(uint32_t));",
     "    (void)value;\n    oserr = OS_EOK;"),
    ("failed write ignored", "dvp.c",
     "block->DeviceId, bit, reg, oserr);\n        return oserr;",
     "block->DeviceId, bit, reg, oserr);\n        return OS_EOK;"),
    ("unknown reset line accepted", "dvp.c",
     "    if (line >= DVP_RESET_COUNT) {", "    if (0) {"),
    ("clock state polarity inverted", "dvp.c",
     "    *enabled = (value & (1U << g_gateBits[clock])) == 0;",
     "    *enabled = (value & (1U << g_gateBits[clock])) != 0;"),
    ("parent not checked", "dvp.c",
     "    if (block->Parent != DvpParentRunning) {", "    if (0) {"),
    ("zero parent rate accepted", "dvp.c",
     "    if (rate == 0) {", "    if (0) {"),
    ("rate not from the parent", "dvp.c",
     "    oserr = __CheckClock(block, clock, \"reading the rate\");\n    if (oserr != OS_EOK) {\n        return oserr;\n    }\n\n"
     "    *rate = block->ParentRate;",
     "    oserr = __CheckClock(block, clock, \"reading the rate\");\n    if (oserr != OS_EOK) {\n        return oserr;\n    }\n\n"
     "    *rate = 0;"),
    ("slower parent accepted for a minimum rate", "dvp.c",
     "    if (block->ParentRate < minimum) {", "    if (0) {"),
    ("fast enough parent refused for a minimum rate", "dvp.c",
     "    if (block->ParentRate < minimum) {", "    if (1) {"),
    ("minimum rate 0 accepted", "dvp.c",
     "    if (minimum == 0) {", "    if (0) {"),
    ("minimum rate answered without the rate", "../common/contract-clock.c",
     "    result = ctt_clock_set_min_rate_response(message, oserr, rateAfter);",
     "    result = ctt_clock_set_min_rate_response(message, oserr, 0);"),
    ("only the first compatible entry is looked at", "../common/controller-host.c",
     "        offset += (uint32_t)strlen(entry) + 1;", "        break;"),
    ("register read at setup", "device.c",
     "    DvpReadParent(block);",
     "    DvpReadParent(block);\n"
     "    (void)DeviceIoRead(block->Registers, DVP_RESET_REGISTER, sizeof(uint32_t));"),
    ("parent rate never read", "device.c",
     "            .Check = __DvpCheck,", "            .Check = NULL,"),
    ("reset-only kinds not narrowed", "device.c",
     "        device->ControllerKinds = DEVICE_CONTROLLER_RESET;", "        (void)0;"),
    ("dvp block without the clock kind", "device.c",
     "        .Clock = &g_dvpClockOperations,\n", ""),
    ("dvp block without the clock contract", "device.c",
     "static const PlatformClockOperations_t g_dvpClockOperations = {\n    PLATFORM_CLOCK_PROTOCOL,",
     "static const PlatformClockOperations_t g_dvpClockOperations = {\n    .Protocol = NULL,"),
    ("dvp compatible not matched", "device.c",
     "        .Compatible = \"brcm,brcm2711-dvp\",", "        .Compatible = \"brcm,bcm2711-dvp\","),
    ("unknown compatible taken as dvp", "../common/controller-host.c",
     "    ERROR(\"%s %u: the device is no %s block this driver knows (first identity %s)\",\n"
     "          host->LogTag, deviceId, host->LogTag, list);\n"
     "    return OS_ENOTSUPPORTED;",
     "    *typeOut = &host->Types[1];\n    return OS_EOK;"),
    ("dvp lookup accepts a GPIO block", "device.c",
     "        .Gpio = &g_gpioOperations\n    },",
     "        .Gpio = &g_gpioOperations,\n        .Clock = &g_dvpClockOperations\n    },"),
    ("GPIO lookup accepts a dvp block", "device.c",
     "        .Clock = &g_dvpClockOperations,\n        .Reset = &g_dvpResetOperations\n",
     "        .Clock = &g_dvpClockOperations,\n        .Reset = &g_dvpResetOperations,\n        .Gpio = &g_gpioOperations\n"),
    ("deassert sets the bit", "device.c",
     "    return DvpResetSet(state, line, asserted ? 1 : 0);", "    return DvpResetSet(state, line, asserted ? 1 : 1);"),
    ("assert clears the bit", "device.c",
     "    return DvpResetSet(state, line, asserted ? 1 : 0);", "    return DvpResetSet(state, line, asserted ? 0 : 0);"),
    ("dvp clock table without its rate", "device.c",
     "    .GetRate = __DvpClockGetRate,\n", ""),
    ("dvp clock table without its gate switch", "device.c",
     "    .SetEnabled = __DvpClockSetEnabled,\n", ""),
    ("dvp reset table without its function", "device.c",
     "    .Set = __DvpResetSet\n", ""),
    ("GPIO table without its direction", "device.c",
     "    .SetDirection = __GpioSetDirection,\n", ""),
)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    brcm_soc_runner.run("brcm-soc dvp test", "brcm_soc_dvp_test.c", "brcm-soc dvp", MUTATIONS, args.mutation_check)


if __name__ == "__main__":
    main()
