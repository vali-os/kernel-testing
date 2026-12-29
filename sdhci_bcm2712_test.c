/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 *
 * Host test for the BCM2712 SDHCI controller variant
 * (variants/bcm2712.c), linked with the real engine sources and the fakes
 * in sdhci_fake_host.inc. Test board hooks stand in for those of a device
 * tree host: they hand out BAR 0 as the host window (0x260 bytes, as in the
 * bundled trees) and BAR 1 as the config window, a scripted input clock, the
 * board values of the case and a scripted signaling voltage, and record card
 * power.
 *
 * The cases check every write to the config window and to the command
 * queueing engine: the presence decision for "broken-cd", a soldered device,
 * a working detect line and a GPIO detect line, the base clock in the
 * command queueing capability, the switch-off of a command queueing engine
 * left on, the delay line clock for a board that allows HS200, the restore
 * after a full reset, the pin selection for each timing and device kind
 * while the card clock is stopped, the capability corrections (no SD UHS-I
 * timing, HS200 kept), and the
 * refusal of a host without the config range or with a host or config
 * window that is too short.
 *
 * The Compute Module 5 cases use the register values its host reported on
 * the board. They check the host limits, and run the bus changes and the
 * tuning request of the MMC setup at HS200 in the order mmc_setup.c makes
 * them. A small interrupt model delivers each tuning block through the real
 * fast handler, as the module's interrupt would. They also run the bus
 * changes of the MMC setup at HS400 with enhanced strobe, and check the
 * strobe bit in SDHCI_VENDOR at each step and after a full reset.
 */

#include "sdhci_fake_host.inc"
#include <ddk/sd/card.h>
#include <ddk/sd/mmc_commands.h>
#include "sdhci/tuning.h"
#include "sdhci/variants/bcm2712.h"

#define CONFIG_BAR_ID  (BAR_ID_BASE + 1)
#define CLOCK_200M     200000000U
#define CLOCK_400K     400000U
#define CLOCK_50M      50000000U

// Capabilities of a version 3.00 host like the BCM2712: a 200 MHz base
// clock, ADMA2 with the 64-bit format, high speed, eight lines and 3.3 V bus
// power. The 1.8 V bus power bit is left clear on purpose: the card supply
// is a fixed 3.3 V regulator, and 1.8 V signaling must work without that
// bit. The register values of a real board are the CM5_* values below.
#define BOARD_CAPABILITIES (CAPS_BASE(200) | SDHCI_CAPS_ADMA2 | SDHCI_CAPS_64BIT_V3 | SDHCI_CAPS_HIGH_SPEED | \
                            SDHCI_CAPS_8BIT | SDHCI_CAPS_VOLTAGE_330)

// The host of a Compute Module 5, as its log of 2026-11-27 reads them:
// "host version 0x1002, capabilities 0x55eec832 0x8000a527". Version 3.00, a
// 200 MHz base clock, eight lines, high speed, ADMA2 and, in capabilities 1,
// SDR50, SDR104 and DDR50.
#define CM5_VERSION        0x1002U
#define CM5_CAPABILITIES   0x55EEC832U
#define CM5_CAPABILITIES1  0x8000A527U

// Other bits in the config registers, which every write must keep.
#define CTRL_OTHER_BITS     0x00000105U
#define PIN_SEL_OTHER_BITS  0x000000F0U
#define MODE_OTHER_BITS     0x00000F00U
// Other bits in CQHCI_CFG (task descriptor size), which the switch-off keeps.
#define CQHCI_OTHER_BITS    0x00000100U

static SDHCIController_t       g_controller;
static uint32_t                g_boardMarker;
static uint32_t                g_inputClockHz;
static SDHCIBoardValues_t       g_boardValues;
static bool                    g_noConfigRange;
static enum SDBusSignal g_boardSignal;
// Set to keep the command queueing enable bit on, whatever is written.
static bool                    g_queueingStuck;

// ---------------------------------------------------------------------------
// Test board hooks
// ---------------------------------------------------------------------------

static oserr_t
__BoardSelectRegisters(
    _In_  SDHCIController_t*            controller,
    _In_  const struct DeviceResources* resources,
    _Out_ DeviceIo_t*                   registersOut)
{
    assert(controller->BoardContext == &g_boardMarker);
    assert(resources->Count >= 1);
    *registersOut = resources->Registers[0];
    return OS_EOK;
}

static oserr_t
__BoardSelectConfigRegisters(
    _In_  SDHCIController_t*            controller,
    _In_  const struct DeviceResources* resources,
    _Out_ DeviceIo_t*                   registersOut)
{
    assert(controller->BoardContext == &g_boardMarker);
    // A board hook logs its own failure (board.h).
    if (g_noConfigRange || resources->Count < 2) {
        ERROR("SDHCI %u: test board has no config range", controller->Device->Id);
        return OS_ENOENT;
    }
    *registersOut = resources->Registers[1];
    return OS_EOK;
}

static oserr_t
__BoardGetInputClock(
    _In_  SDHCIController_t* controller,
    _Out_ uint32_t*          clockHzOut)
{
    assert(controller->BoardContext == &g_boardMarker);
    *clockHzOut = g_inputClockHz;
    return OS_EOK;
}

static oserr_t
__BoardSelectSignalVoltage(
    _In_  SDHCIController_t* controller,
    _Out_ enum SDBusSignal*  signalOut)
{
    assert(controller->BoardContext == &g_boardMarker);
    *signalOut = g_boardSignal;
    return OS_EOK;
}

static oserr_t
__BoardSetCardPower(
    _In_ SDHCIController_t* controller,
    _In_ enum SDBusPower    power)
{
    assert(controller->BoardContext == &g_boardMarker);
    __Record(EventCardPower, 0, 0, (uint32_t)power);
    return OS_EOK;
}

static oserr_t
__BoardDescribe(
    _In_  SDHCIController_t*         controller,
    _In_  const SDHCICapabilities_t* capabilities,
    _Out_ SDHCIBoardValues_t*         valuesOut)
{
    // The board values are applied after the variant has decoded the
    // capabilities. The DMA engine is reported as the host says.
    assert(controller->BoardContext == &g_boardMarker);
    assert(capabilities->DmaEngine == SDHCI_DMA_ENGINE_ADMA2_64);
    *valuesOut = g_boardValues;
    return OS_EOK;
}

// A command queueing engine that ignores the switch-off.
static void
__KeepQueueingOn(
    _In_ uint32_t offset,
    _In_ uint32_t width,
    _In_ uint32_t value)
{
    (void)width;
    if (g_queueingStuck && offset == SDHCI_BCM2712_CQHCI_CFG) {
        __StoreRegister(SDHCI_BCM2712_CQHCI_CFG, 4, value | SDHCI_BCM2712_CQHCI_ENABLE);
    }
}

// The Compute Module 5 slot: eight lines, removable as far as the tree says,
// "broken-cd", the fixed 200 MHz clock and 3.3 V signaling unless a case
// changes it. Firmware left test level, test enable and other bits in
// SDIO_CFG_CTRL, other bits in the pin selection, and the command queueing
// engine on.
static void
__ConfigureHost(
    _In_ uint32_t capabilities)
{
    __Reset();
    __AddBar(0, 0x260, true);
    __AddBar(1, 0x200, true);
    g_configWindowId = CONFIG_BAR_ID;
    g_vendorWriteOffset = SDHCI_BCM2712_VENDOR;
    __SetHost(SDHCI_SPEC_300, capabilities);
    __StoreConfig(SDHCI_BCM2712_CFG_CTRL, CTRL_OTHER_BITS | SDHCI_BCM2712_CFG_CTRL_SDCD_TEST_LEV);
    __StoreConfig(SDHCI_BCM2712_CFG_PIN_SEL, PIN_SEL_OTHER_BITS | SDHCI_BCM2712_CFG_PIN_SEL_MMC);
    __StoreRegister(SDHCI_BCM2712_CQHCI_CFG, 4, CQHCI_OTHER_BITS | SDHCI_BCM2712_CQHCI_ENABLE);

    g_variant = g_sdhciBcm2712Variant;
    g_board = (SDHCIBoard_t) {
        .Name = "test",
        .SelectRegisters = __BoardSelectRegisters,
        .SelectConfigRegisters = __BoardSelectConfigRegisters,
        .GetInputClock = __BoardGetInputClock,
        .SelectSignalVoltage = __BoardSelectSignalVoltage,
        .SetCardPower = __BoardSetCardPower,
        .DescribeBoard = __BoardDescribe
    };
    g_boardValues = (SDHCIBoardValues_t) {
        .WiredBusWidth = SDBusWidth8,
        .Removable = 1,
        .MaximumClockHz = 0,
        .Flags = SDHCI_BOARD_BROKEN_CARD_DETECT
    };
    g_inputClockHz = CLOCK_200M;
    g_noConfigRange = false;
    g_boardSignal = SDBusSignal330;
    g_queueingStuck = false;
    g_onWrite = __KeepQueueingOn;

    memset(&g_controller, 0, sizeof(g_controller));
    g_controller.BoardContext = &g_boardMarker;
}

static oserr_t
__PrepareBoard(void)
{
    // As main.c does, the worker is set up before the controller.
    SDHCIWorkerInitialize(&g_controller.Worker);
    return SDHCIControllerPrepare(&g_controller, &g_device.Base, &g_variant, &g_board);
}

static void
__SetupBoard(void)
{
    __ConfigureHost(BOARD_CAPABILITIES);
    assert(__PrepareBoard() == OS_EOK);
}

static uint32_t
__Count(
    _In_ enum EventKind kind,
    _In_ uint32_t       start)
{
    uint32_t count = 0;
    uint32_t i;

    for (i = start; i < g_eventCount; i++) {
        if (g_events[i].Kind == kind) {
            count++;
        }
    }
    return count;
}

// The shared __Find compares offsets only for host window accesses.
static int
__FindConfigWrite(
    _In_ uint32_t offset,
    _In_ uint32_t start)
{
    uint32_t i;

    for (i = start; i < g_eventCount; i++) {
        if (g_events[i].Kind == EventConfigWrite && g_events[i].Offset == offset) {
            return (int)i;
        }
    }
    return -1;
}

static uint32_t
__CountConfigWrites(
    _In_ uint32_t offset,
    _In_ uint32_t start)
{
    uint32_t count = 0;
    uint32_t i;

    for (i = start; i < g_eventCount; i++) {
        if (g_events[i].Kind == EventConfigWrite && g_events[i].Offset == offset) {
            count++;
        }
    }
    return count;
}

static uint32_t
__QueueCapability(
    _In_ uint32_t frequencyMhz)
{
    return (SDHCI_BCM2712_CQ_UNIT_1MHZ << SDHCI_BCM2712_CQ_UNIT_SHIFT) | frequencyMhz;
}

// ---------------------------------------------------------------------------
// Setup: capabilities, access and the restore
// ---------------------------------------------------------------------------

static void
__TestSetup(void)
{
    int reset;
    int control;
    int capability;
    int queueing;
    int masks;

    __SetupBoard();

    // The host reports 64-bit ADMA2, and the engine still uses the 32-bit
    // format, because the variant leaves SDHCI_VARIANT_ADMA2_64 clear. The
    // base clock is the capability value and matches the input clock, and
    // there is no write delay.
    assert(g_controller.Capabilities.DmaEngine == SDHCI_DMA_ENGINE_ADMA2_64);
    assert(g_controller.Dma.Format == SDHCIAdmaFormat32 && g_openLimit == UINT32_MAX);
    assert((g_sdhciBcm2712Variant.Flags & SDHCI_VARIANT_ADMA2_64) == 0);
    assert(g_controller.Capabilities.BaseClockHz == CLOCK_200M);
    assert(strstr(g_log, "base clock 200000000 Hz in the capabilities, platform input clock 200000000 Hz") != NULL);
    assert(strstr(g_log, "differ") == NULL);
    assert(g_controller.Host.Limits.BusWidths == (SD_HOST_BUS_WIDTH_1 | SD_HOST_BUS_WIDTH_4 | SD_HOST_BUS_WIDTH_8));
    assert((g_controller.Host.Limits.Flags & SD_HOST_FLAG_AUTO_CMD12_REQUIRED) == 0);
    assert(g_variant.WriteDelayUs(&g_controller, 0) == 0 && g_variant.WriteDelayUs(&g_controller, CLOCK_400K) == 0);

    // Registers are accessed at their own width: the 16-bit host version.
    assert(g_events[__Find(EventRead, SDHCI_HOST_VERSION, ANY_VALUE, 0)].Width == 2);

    // After the reset: presence forced, the base clock in MHz with the 1 MHz
    // unit, and the command queueing engine switched off. Then the
    // interrupt enables.
    reset = __Find(EventWrite, SDHCI_SOFTWARE_RESET, SDHCI_RESET_ALL, 0);
    control = __FindConfigWrite(SDHCI_BCM2712_CFG_CTRL, (uint32_t)reset);
    capability = __FindConfigWrite(SDHCI_BCM2712_CFG_CQ_CAPABILITY, (uint32_t)reset);
    queueing = __Find(EventWrite, SDHCI_BCM2712_CQHCI_CFG, ANY_VALUE, (uint32_t)reset);
    masks = __Find(EventWrite, SDHCI_INTERRUPT_ENABLE, ANY_VALUE, (uint32_t)reset);
    assert(reset >= 0 && control > reset && capability > control && queueing > capability && masks > queueing);
    assert(__LoadConfig(SDHCI_BCM2712_CFG_CTRL) == (CTRL_OTHER_BITS | SDHCI_BCM2712_CFG_CTRL_SDCD_TEST_EN));
    assert(__LoadConfig(SDHCI_BCM2712_CFG_CQ_CAPABILITY) == __QueueCapability(200));
    assert(g_events[queueing].Width == 4 && g_events[queueing].Value == CQHCI_OTHER_BITS);
    assert(__LoadRegister(SDHCI_BCM2712_CQHCI_CFG, 4) == CQHCI_OTHER_BITS);
    assert(strstr(g_log, "command queueing engine was left on (CQHCI_CFG 0x00000101), switching it off") != NULL);
    // The pin selection is set by the bus settings restored after the reset.
    assert(__LoadConfig(SDHCI_BCM2712_CFG_PIN_SEL) == (PIN_SEL_OTHER_BITS | SDHCI_BCM2712_CFG_PIN_SEL_SD));
    // The board does not allow HS200, so SDIO_CFG_MAX_50MHZ_MODE is never
    // touched, here and after the resets below.
    assert(__FindConfigWrite(SDHCI_BCM2712_CFG_MAX_50MHZ_MODE, 0) < 0);

    // A full reset writes everything again, here over values changed since,
    // and switches a command queueing engine off that came on again.
    __StoreConfig(SDHCI_BCM2712_CFG_CTRL, CTRL_OTHER_BITS);
    __StoreConfig(SDHCI_BCM2712_CFG_CQ_CAPABILITY, 0);
    __StoreRegister(SDHCI_BCM2712_CQHCI_CFG, 4, CQHCI_OTHER_BITS | SDHCI_BCM2712_CQHCI_ENABLE);
    reset = (int)g_eventCount;
    assert(SDHCIBusReset(&g_controller) == OS_EOK);
    assert(__CountConfigWrites(SDHCI_BCM2712_CFG_CTRL, (uint32_t)reset) == 1);
    assert(__LoadConfig(SDHCI_BCM2712_CFG_CTRL) == (CTRL_OTHER_BITS | SDHCI_BCM2712_CFG_CTRL_SDCD_TEST_EN));
    assert(__LoadConfig(SDHCI_BCM2712_CFG_CQ_CAPABILITY) == __QueueCapability(200));
    assert(__LoadRegister(SDHCI_BCM2712_CQHCI_CFG, 4) == CQHCI_OTHER_BITS);

    // An engine that is already off is only read.
    reset = (int)g_eventCount;
    assert(SDHCIBusReset(&g_controller) == OS_EOK);
    assert(__CountWrites(SDHCI_BCM2712_CQHCI_CFG, (uint32_t)reset) == 0);
    assert(__Find(EventRead, SDHCI_BCM2712_CQHCI_CFG, ANY_VALUE, (uint32_t)reset) >= 0);
    assert(__FindConfigWrite(SDHCI_BCM2712_CFG_MAX_50MHZ_MODE, 0) < 0);
    __DestroyAll(&g_controller);

    // A command queueing engine that stays on fails setup.
    __ConfigureHost(BOARD_CAPABILITIES);
    g_queueingStuck = true;
    assert(__PrepareBoard() == OS_EDEVFAULT);
    assert(strstr(g_log, "command queueing engine stays on") != NULL);
    __DestroyAll(&g_controller);
    printf("BCM2712 setup and restore passed\n");
}

// ---------------------------------------------------------------------------
// Card presence
// ---------------------------------------------------------------------------

static void
__TestPresence(void)
{
    const uint32_t forced = CTRL_OTHER_BITS | SDHCI_BCM2712_CFG_CTRL_SDCD_TEST_EN;

    // "broken-cd" was the setup case. A soldered device ("non-removable")
    // forces presence as well.
    __ConfigureHost(BOARD_CAPABILITIES);
    g_boardValues.Removable = 0;
    g_boardValues.Flags = 0;
    assert(__PrepareBoard() == OS_EOK);
    assert(__LoadConfig(SDHCI_BCM2712_CFG_CTRL) == forced);
    __DestroyAll(&g_controller);

    // A detect line to the host: the test bits are cleared, so the host's
    // own pin decides, even when firmware had forced presence.
    __ConfigureHost(BOARD_CAPABILITIES);
    __StoreConfig(SDHCI_BCM2712_CFG_CTRL, forced | SDHCI_BCM2712_CFG_CTRL_SDCD_TEST_LEV);
    g_boardValues.Flags = SDHCI_BOARD_CARD_DETECT | SDHCI_BOARD_WRITE_PROTECT;
    assert(__PrepareBoard() == OS_EOK);
    assert(__LoadConfig(SDHCI_BCM2712_CFG_CTRL) == CTRL_OTHER_BITS);
    __DestroyAll(&g_controller);

    // A GPIO detect line ("cd-gpios"): the register keeps what firmware set
    // and is never written, as in Linux.
    __ConfigureHost(BOARD_CAPABILITIES);
    __StoreConfig(SDHCI_BCM2712_CFG_CTRL, forced);
    g_boardValues.Flags = 0;
    assert(__PrepareBoard() == OS_EOK);
    assert(__LoadConfig(SDHCI_BCM2712_CFG_CTRL) == forced);
    assert(__CountConfigWrites(SDHCI_BCM2712_CFG_CTRL, 0) == 0);
    __DestroyAll(&g_controller);
    printf("BCM2712 card presence passed\n");
}

// ---------------------------------------------------------------------------
// Command queueing capability
// ---------------------------------------------------------------------------

static void
__TestQueueCapability(void)
{
    // A host without a base clock in its capabilities uses the input clock,
    // and that rate goes into the capability.
    __ConfigureHost(BOARD_CAPABILITIES & ~SDHCI_CAPS_BASE_CLOCK_MASK_V3);
    g_inputClockHz = CLOCK_50M;
    assert(__PrepareBoard() == OS_EOK);
    assert(__LoadConfig(SDHCI_BCM2712_CFG_CQ_CAPABILITY) == __QueueCapability(50));

    // Below 1 MHz the value is 1, as in Linux. Above the 10-bit field it is
    // capped, with a warning.
    g_controller.Capabilities.BaseClockHz = 500000;
    assert(g_variant.RestoreConfiguration(&g_controller) == OS_EOK);
    assert(__LoadConfig(SDHCI_BCM2712_CFG_CQ_CAPABILITY) == __QueueCapability(1));
    g_controller.Capabilities.BaseClockHz = 2000000000U;
    assert(g_variant.RestoreConfiguration(&g_controller) == OS_EOK);
    assert(__LoadConfig(SDHCI_BCM2712_CFG_CQ_CAPABILITY) == __QueueCapability(SDHCI_BCM2712_CQ_FREQUENCY_MASK));
    assert(strstr(g_log, "base clock of 2000 MHz does not fit the command queueing capability") != NULL);
    __DestroyAll(&g_controller);
    printf("BCM2712 command queueing capability passed\n");
}

// ---------------------------------------------------------------------------
// Pin selection
// ---------------------------------------------------------------------------

static void
__ExpectPins(
    _In_ uint32_t         clockHz,
    _In_ enum SDBusTiming timing,
    _In_ enum SDBusDevice device,
    _In_ uint32_t         pins)
{
    SDBusSettings_t settings = __Settings(clockHz, SDBusWidth8, timing, SDBusPowerOn);
    uint32_t        actualHz;
    uint32_t        start = g_eventCount;
    int             stop;
    int             select;
    int             enable;

    settings.Device = device;
    assert(SDHCIBusSet(&g_controller, &settings, &actualHz) == OS_EOK);
    assert(__LoadConfig(SDHCI_BCM2712_CFG_PIN_SEL) == (PIN_SEL_OTHER_BITS | pins));

    // The selection is written once, after the card clock stopped and before
    // the new clock is enabled.
    stop = __Find(EventWrite, SDHCI_CLOCK_CONTROL, 0, start);
    select = __FindConfigWrite(SDHCI_BCM2712_CFG_PIN_SEL, start);
    enable = __Find(EventWrite, SDHCI_CLOCK_CONTROL, ANY_VALUE, (uint32_t)stop + 1);
    assert(stop >= 0 && select > stop);
    assert(__CountConfigWrites(SDHCI_BCM2712_CFG_PIN_SEL, start) == 1);
    if (clockHz != 0) {
        assert(enable > select);
    } else {
        assert(enable < 0);
    }
}

static void
__TestPins(void)
{
    uint32_t start;

    __SetupBoard();
    __ExpectPins(CLOCK_400K, SDBusTimingDefault, SDBusDeviceSd, SDHCI_BCM2712_CFG_PIN_SEL_SD);
    __ExpectPins(CLOCK_50M, SDBusTimingHighSpeed, SDBusDeviceSd, SDHCI_BCM2712_CFG_PIN_SEL_SD);
    __ExpectPins(CLOCK_400K, SDBusTimingDefault, SDBusDeviceMmc, SDHCI_BCM2712_CFG_PIN_SEL_SD);
    __ExpectPins(CLOCK_50M, SDBusTimingHighSpeed, SDBusDeviceMmc, SDHCI_BCM2712_CFG_PIN_SEL_MMC);
    __ExpectPins(0, SDBusTimingHighSpeed, SDBusDeviceMmc, SDHCI_BCM2712_CFG_PIN_SEL_MMC);
    __ExpectPins(0, SDBusTimingDefault, SDBusDeviceMmc, SDHCI_BCM2712_CFG_PIN_SEL_SD);
    // HS200 keeps the MMC selection. This host does not list HS200, so the
    // variant hook is called directly, with the clock stopped as the engine
    // has it.
    {
        SDBusSettings_t settings = __Settings(0, SDBusWidth8, SDBusTimingMmcHs200, SDBusPowerOn);

        settings.Device = SDBusDeviceMmc;
        assert(g_variant.ConfigureBus(&g_controller, &settings) == OS_EOK);
        assert(__LoadConfig(SDHCI_BCM2712_CFG_PIN_SEL) == (PIN_SEL_OTHER_BITS | SDHCI_BCM2712_CFG_PIN_SEL_MMC));
        __ExpectPins(0, SDBusTimingDefault, SDBusDeviceMmc, SDHCI_BCM2712_CFG_PIN_SEL_SD);

        // HS400 with enhanced strobe keeps it too, the same way.
        settings.Timing = SDBusTimingMmcHs400Es;
        assert(g_variant.ConfigureBus(&g_controller, &settings) == OS_EOK);
        assert(__LoadConfig(SDHCI_BCM2712_CFG_PIN_SEL) == (PIN_SEL_OTHER_BITS | SDHCI_BCM2712_CFG_PIN_SEL_MMC));
        __ExpectPins(0, SDBusTimingDefault, SDBusDeviceMmc, SDHCI_BCM2712_CFG_PIN_SEL_SD);
    }

    // A full reset writes the selection of the kept settings again.
    __ExpectPins(CLOCK_50M, SDBusTimingHighSpeed, SDBusDeviceMmc, SDHCI_BCM2712_CFG_PIN_SEL_MMC);
    __StoreConfig(SDHCI_BCM2712_CFG_PIN_SEL, PIN_SEL_OTHER_BITS | SDHCI_BCM2712_CFG_PIN_SEL_SD);
    start = g_eventCount;
    assert(SDHCIBusReset(&g_controller) == OS_EOK);
    assert(__CountConfigWrites(SDHCI_BCM2712_CFG_PIN_SEL, start) == 1);
    assert(__LoadConfig(SDHCI_BCM2712_CFG_PIN_SEL) == (PIN_SEL_OTHER_BITS | SDHCI_BCM2712_CFG_PIN_SEL_MMC));
    __DestroyAll(&g_controller);
    printf("BCM2712 pin selection passed\n");
}

// ---------------------------------------------------------------------------
// Compute Module 5 at HS200
// ---------------------------------------------------------------------------

// Present state of a slot with a device and every line free and high.
#define PRESENT_IDLE (SDHCI_PRESENT_CARD_INSERTED | SDHCI_PRESENT_CARD_STABLE | \
                      SDHCI_PRESENT_WRITE_ENABLED | SDHCI_PRESENT_DAT_LEVEL_MASK | SDHCI_PRESENT_CMD_LEVEL)

// The whole tuning may take as long as the engine's procedure allows: 40
// blocks of 50 ms. mmc_setup.c gives the request the same time
// (__TUNING_TIMEOUT_US, which is local to that file).
#define TUNING_TIMEOUT_US (SDHCI_TUNING_COMMAND_LIMIT * SDHCI_TUNING_BLOCK_TIMEOUT_US)

// Tuning commands the host takes before it has found its sampling point.
#define TUNING_ROUNDS 3U

// Set by a tuning command whose block arrives. The block is latched as
// Buffer Read Ready before the next worker step.
static bool        g_tuningBlockSent;
static uint32_t    g_completions;
static SDResult_t  g_result;

// Bits of SDHCI_VENDOR other than the strobe bit, which every write must
// keep.
#define VENDOR_OTHER_BITS   0x00000100U

// The Compute Module 5 slot: the host values of the board, eight lines,
// "broken-cd", "mmc-hs200-1_8v", "mmc-hs400-1_8v" with
// "mmc-hs400-enhanced-strobe", and a "vqmmc" fixed at 1.8 V. Firmware left
// the 50 MHz mode on in SDIO_CFG_MAX_50MHZ_MODE, next to other bits, and
// other bits in SDHCI_VENDOR with the strobe bit clear.
static void
__ConfigureComputeModule5(void)
{
    __ConfigureHost(CM5_CAPABILITIES);
    __SetHost(CM5_VERSION, CM5_CAPABILITIES);
    __StoreRegister(SDHCI_CAPABILITIES1, 4, CM5_CAPABILITIES1);
    __StoreRegister(SDHCI_BCM2712_VENDOR, 4, VENDOR_OTHER_BITS);
    __StoreConfig(SDHCI_BCM2712_CFG_MAX_50MHZ_MODE, MODE_OTHER_BITS | SDHCI_BCM2712_CFG_MAX_50MHZ_MODE_ENABLE);
    g_boardValues.Flags = SDHCI_BOARD_BROKEN_CARD_DETECT | SDHCI_BOARD_MMC_HS200 | SDHCI_BOARD_MMC_HS400_ES;
    g_boardSignal = SDBusSignal180;
}

static void
__TestComputeModule5Limits(void)
{
    __ConfigureComputeModule5();
    assert(__PrepareBoard() == OS_EOK);

    // HS200 is listed: the host lists SDR104, the board allows HS200 and the
    // slot signals at 1.8 V. HS400 with enhanced strobe is listed too: the
    // variant has the strobe switch, the board allows the timing, and the
    // host has high speed and eight lines at 1.8 V. The card clock may reach
    // the full base clock.
    assert(g_controller.Host.Limits.Timings ==
        (SD_HOST_TIMING_DEFAULT | SD_HOST_TIMING_HIGH_SPEED | SD_HOST_TIMING_MMC_HS200 |
         SD_HOST_TIMING_MMC_HS400_ES));
    assert((g_variant.Flags & SDHCI_VARIANT_ENHANCED_STROBE) != 0);
    assert(g_controller.Host.Limits.SignalVoltages == SD_HOST_SIGNAL_180);
    assert(g_controller.Host.Limits.MaximumClockHz == CLOCK_200M);
    assert(g_controller.Host.Limits.BusWidths == (SD_HOST_BUS_WIDTH_1 | SD_HOST_BUS_WIDTH_4 | SD_HOST_BUS_WIDTH_8));
    assert(strstr(g_log, "host version 0x1002, capabilities 0x55eec832 0x8000a527") != NULL);
    assert(strstr(g_log, "MMC HS200 available") != NULL);
    assert(strstr(g_log, "MMC HS400 with enhanced strobe available") != NULL);
    __DestroyAll(&g_controller);
    printf("BCM2712 Compute Module 5 limits passed\n");
}

static void
__TestDelayLineClock(void)
{
    const uint32_t selected = MODE_OTHER_BITS | SDHCI_BCM2712_CFG_MAX_50MHZ_MODE_STRAP_OVERRIDE;
    int            reset;
    int            mode;
    int            control;
    uint32_t       start;

    // With the board flag, the reset during setup selects the delay line
    // clock first, as sdhci_brcmstb_cfginit_2712 does: the 50 MHz mode bit
    // cleared, the strap override set, the other bits kept. Card presence
    // follows.
    __ConfigureComputeModule5();
    assert(__PrepareBoard() == OS_EOK);
    reset = __Find(EventWrite, SDHCI_SOFTWARE_RESET, SDHCI_RESET_ALL, 0);
    mode = __FindConfigWrite(SDHCI_BCM2712_CFG_MAX_50MHZ_MODE, 0);
    control = __FindConfigWrite(SDHCI_BCM2712_CFG_CTRL, (uint32_t)reset);
    assert(reset >= 0 && mode > reset && control > mode);
    assert(__CountConfigWrites(SDHCI_BCM2712_CFG_MAX_50MHZ_MODE, 0) == 1);
    assert(g_events[mode].Value == selected);
    assert(__LoadConfig(SDHCI_BCM2712_CFG_MAX_50MHZ_MODE) == selected);
    assert(strstr(g_log,
        "delay line clock selected for HS200 or HS400, SDIO_CFG_MAX_50MHZ_MODE 0x80000f00 (was 0x00000f01)") != NULL);

    // A full reset selects it again, here over a value changed since.
    __StoreConfig(SDHCI_BCM2712_CFG_MAX_50MHZ_MODE, MODE_OTHER_BITS | SDHCI_BCM2712_CFG_MAX_50MHZ_MODE_ENABLE);
    start = g_eventCount;
    assert(SDHCIBusReset(&g_controller) == OS_EOK);
    assert(__CountConfigWrites(SDHCI_BCM2712_CFG_MAX_50MHZ_MODE, start) == 1);
    assert(__LoadConfig(SDHCI_BCM2712_CFG_MAX_50MHZ_MODE) == selected);
    __DestroyAll(&g_controller);

    // Either board flag on its own selects it, as Linux's hsemmc_mask
    // covers HS200 and HS400.
    __ConfigureComputeModule5();
    g_boardValues.Flags = SDHCI_BOARD_BROKEN_CARD_DETECT | SDHCI_BOARD_MMC_HS200;
    assert(__PrepareBoard() == OS_EOK);
    assert(__LoadConfig(SDHCI_BCM2712_CFG_MAX_50MHZ_MODE) == selected);
    __DestroyAll(&g_controller);
    __ConfigureComputeModule5();
    g_boardValues.Flags = SDHCI_BOARD_BROKEN_CARD_DETECT | SDHCI_BOARD_MMC_HS400_ES;
    assert(__PrepareBoard() == OS_EOK);
    assert(__LoadConfig(SDHCI_BCM2712_CFG_MAX_50MHZ_MODE) == selected);
    __DestroyAll(&g_controller);

    // The same host on a board without either flag: the register keeps what
    // firmware set, during setup and after a reset.
    __ConfigureComputeModule5();
    g_boardValues.Flags = SDHCI_BOARD_BROKEN_CARD_DETECT;
    assert(__PrepareBoard() == OS_EOK);
    assert(SDHCIBusReset(&g_controller) == OS_EOK);
    assert(__FindConfigWrite(SDHCI_BCM2712_CFG_MAX_50MHZ_MODE, 0) < 0);
    assert(__LoadConfig(SDHCI_BCM2712_CFG_MAX_50MHZ_MODE) == (MODE_OTHER_BITS | SDHCI_BCM2712_CFG_MAX_50MHZ_MODE_ENABLE));
    assert((g_controller.Host.Limits.Timings & SD_HOST_TIMING_MMC_HS200) == 0);
    __DestroyAll(&g_controller);
    printf("BCM2712 delay line clock passed\n");
}

// Fast handler function table. The engine's fast handler reads and clears
// the interrupt status through it, and signals the module's event.
static size_t
__FastRead(
    _In_ DeviceIo_t* ioSpace,
    _In_ size_t      offset,
    _In_ size_t      length)
{
    uint32_t value;

    assert(ioSpace == &g_controller.Registers && length == 4);
    value = __LoadRegister((uint32_t)offset, 4);
    __Record(EventFastRead, (uint32_t)offset, 4, value);
    return value;
}

static oserr_t
__FastWrite(
    _In_ DeviceIo_t* ioSpace,
    _In_ size_t      offset,
    _In_ size_t      value,
    _In_ size_t      length)
{
    assert(ioSpace == &g_controller.Registers && length == 4);
    __Record(EventFastWrite, (uint32_t)offset, 4, (uint32_t)value);
    if (!__StoreStatusWrite((uint32_t)offset, 4, (uint32_t)value)) {
        __StoreRegister((uint32_t)offset, 4, (uint32_t)value);
    }
    return OS_EOK;
}

static oserr_t
__FastSignal(
    _In_ uuid_t handle)
{
    assert(handle == EVENT_DESCRIPTOR);
    __Record(EventSignal, 0, 0, 0);
    return OS_EOK;
}

static void
__FastTrace(
    _In_ const char* format, ...)
{
    (void)format;
}

static InterruptFunctionTable_t g_functionTable = {
    .ReadIoSpace = __FastRead,
    .WriteIoSpace = __FastWrite,
    .EventSignal = __FastSignal,
    .Trace = __FastTrace
};

// A command written while Execute Tuning is set is a tuning command. The
// tuning model of sdhci_fake_host.inc decides whether its block arrives, and
// whether the host has found its sampling point. Other writes go to the
// command queueing model.
static void
__OnHs200Write(
    _In_ uint32_t offset,
    _In_ uint32_t width,
    _In_ uint32_t value)
{
    __KeepQueueingOn(offset, width, value);
    if (!(offset == SDHCI_TRANSFER_MODE_COMMAND && width == 4) && !(offset == SDHCI_COMMAND && width == 2)) {
        return;
    }
    assert((__LoadRegister(SDHCI_HOST_CONTROL2, 2) & SDHCI_HOST_CONTROL2_EXEC_TUNING) != 0);
    if (__TuningCommandWritten()) {
        g_tuningBlockSent = true;
    }
}

// Latches an arrived tuning block, raises the interrupt when its signal is
// enabled, as the host's line would, and runs one worker step.
static SDHCIWake_t
__Step(void)
{
    uint32_t    enabled;
    SDHCIWake_t wake;

    if (g_tuningBlockSent) {
        g_tuningBlockSent = false;
        enabled = __LoadRegister(SDHCI_INTERRUPT_ENABLE, 4);
        __StoreRegister(SDHCI_INTERRUPT_STATUS, 4,
            __LoadRegister(SDHCI_INTERRUPT_STATUS, 4) | (SDHCI_INT_TUNING_BLOCK & enabled));
    }
    if (g_interruptEnabled &&
        (__LoadRegister(SDHCI_INTERRUPT_STATUS, 4) & __LoadRegister(SDHCI_INTERRUPT_SIGNAL, 4)) != 0) {
        assert(g_handlerResources.Handler == SDHCIFastInterrupt);
        if (g_handlerResources.Handler(&g_functionTable, &g_handlerResources) == IRQSTATUS_HANDLED) {
            SDHCIInterruptDeferred(&g_controller);
        }
    }
    SDHCIWorkerRunOnce(&g_controller, &wake);
    return wake;
}

// Runs the worker until the request has completed, moving the fake clock to
// each wake the worker asks for.
static void
__RunUntilComplete(void)
{
    uint64_t    limitUs = g_nowUs + TUNING_TIMEOUT_US;
    SDHCIWake_t wake;

    while (g_completions == 0) {
        wake = __Step();
        if (!g_tuningBlockSent && wake.AtUs != SDHCI_WAKE_NEVER && wake.AtUs > g_nowUs) {
            g_nowUs = wake.AtUs;
        }
        assert(g_nowUs < limitUs);
    }
}

static void
__CompleteRequest(
    _In_ SDRequest_t* request)
{
    g_completions++;
    g_result = request->Result;
}

// The card layer's bus change (SDSetupSetBus) for an MMC device at 1.8 V on
// eight lines, with the card powered.
static uint32_t
__SetMmcBus(
    _In_ uint32_t         clockHz,
    _In_ enum SDBusWidth  width,
    _In_ enum SDBusTiming timing)
{
    SDBusSettings_t settings = __Settings(clockHz, width, timing, SDBusPowerOn);
    uint32_t        actualHz;

    settings.Device = SDBusDeviceMmc;
    settings.Signal = SDBusSignal180;
    assert(g_controller.Host.Operations->SetBus(&g_controller.Host, &settings, &actualHz) == OS_EOK);
    return actualHz;
}

static uint16_t
__ClockDivider(void)
{
    uint16_t clock = (uint16_t)__LoadRegister(SDHCI_CLOCK_CONTROL, 2);

    return (uint16_t)(((clock & SDHCI_CLOCK_DIVIDER_MASK) >> SDHCI_CLOCK_DIVIDER_SHIFT) |
        (((clock & SDHCI_CLOCK_DIVIDER_HIGH_MASK) >> SDHCI_CLOCK_DIVIDER_HIGH_SHIFT) << 8));
}

static void
__TestHs200Sequence(void)
{
    const uint16_t hs200Control2 = SDHCI_HOST_CONTROL2_1V8_ENABLE | SDHCI_HOST_CONTROL2_UHS_SDR104;
    SDRequest_t    request;
    uint32_t       actualHz;
    uint32_t       start;
    uint8_t        control1;

    __ConfigureComputeModule5();
    assert(__PrepareBoard() == OS_EOK);
    assert(SDHCIControllerStart(&g_controller, EVENT_DESCRIPTOR) == OS_EOK);
    __StoreRegister(SDHCI_PRESENT_STATE, 4, PRESENT_IDLE);
    g_onWrite = __OnHs200Write;
    g_tuningBlockSent = false;
    g_tuningCommandsToEnd = TUNING_ROUNDS;
    g_completions = 0;

    // The bus as the width part of the MMC setup leaves it: power on at the
    // setup clock, then eight lines, still at default timing.
    assert(__SetMmcBus(SD_CARD_SETUP_CLOCK_HZ, SDBusWidth1, SDBusTimingDefault) == CLOCK_400K);
    assert(__SetMmcBus(SD_CARD_SETUP_CLOCK_HZ, SDBusWidth8, SDBusTimingDefault) == CLOCK_400K);
    assert(__LoadConfig(SDHCI_BCM2712_CFG_PIN_SEL) == (PIN_SEL_OTHER_BITS | SDHCI_BCM2712_CFG_PIN_SEL_SD));

    // Host HS200 timing row: HS200 at the high speed clock of the device.
    // 52 MHz is asked, and the base clock divided by 4 gives 50 MHz, as
    // the board's log shows at high speed. Host control 1 has the high speed
    // bit and eight lines, host control 2 the 1.8 V bit and SDR104, and the
    // pins take the MMC selection.
    actualHz = __SetMmcBus(SD_CARD_MMC_HIGH_SPEED_CLOCK_HZ, SDBusWidth8, SDBusTimingMmcHs200);
    assert(actualHz == CLOCK_50M);
    assert(__ClockDivider() == 2);
    assert(strstr(g_log, "bus clock 50000000 Hz (asked 52000000), width 8, timing 2, power 1, signal 1.8 V") != NULL);
    control1 = (uint8_t)__LoadRegister(SDHCI_HOST_CONTROL1, 1);
    assert((control1 & SDHCI_HOST_CONTROL1_HIGH_SPEED) != 0);
    assert((control1 & SDHCI_HOST_CONTROL1_8BIT) != 0 && (control1 & SDHCI_HOST_CONTROL1_4BIT) == 0);
    assert(__LoadRegister(SDHCI_HOST_CONTROL2, 2) == hs200Control2);
    assert(__LoadConfig(SDHCI_BCM2712_CFG_PIN_SEL) == (PIN_SEL_OTHER_BITS | SDHCI_BCM2712_CFG_PIN_SEL_MMC));

    // Data clock row: the full HS200 clock, divisor 1, the same registers.
    actualHz = __SetMmcBus(SD_CARD_MMC_HS200_CLOCK_HZ, SDBusWidth8, SDBusTimingMmcHs200);
    assert(actualHz == CLOCK_200M);
    assert(__ClockDivider() == 0);
    assert(strstr(g_log, "bus clock 200000000 Hz (asked 200000000), width 8, timing 2, power 1, signal 1.8 V") != NULL);
    assert((__LoadRegister(SDHCI_HOST_CONTROL1, 1) & SDHCI_HOST_CONTROL1_HIGH_SPEED) != 0);
    assert(__LoadRegister(SDHCI_HOST_CONTROL2, 2) == hs200Control2);
    assert(__LoadConfig(SDHCI_BCM2712_CFG_PIN_SEL) == (PIN_SEL_OTHER_BITS | SDHCI_BCM2712_CFG_PIN_SEL_MMC));

    // Tuning row: one request built as __TuningStart builds it. CMD21 with
    // R1 and the MMC card error mask, the 128-byte block of eight lines, one
    // block, no buffer and no stop.
    memset(&request, 0, sizeof(request));
    request.Opcode = MMC_CMD_SEND_TUNING_BLOCK_HS200;
    request.Argument = 0;
    request.ResponseType = SDResponseR1;
    request.CommandTimeoutUs = SD_CARD_COMMAND_TIMEOUT_US;
    request.CardErrorMask = MMC_R1_ERROR_MASK;
    request.Direction = SDDataTuning;
    request.StopPolicy = SDStopNone;
    request.BlockSize = MMC_TUNING_BLOCK_SIZE_8_LINES;
    request.BlockCount = 1;
    request.DataTimeoutUs = TUNING_TIMEOUT_US;
    request.Complete = __CompleteRequest;
    start = g_eventCount;
    assert(g_controller.Host.Operations->Submit(&g_controller.Host, &request) == OS_EOK);
    __RunUntilComplete();

    // Each block came through the fast handler and the module's event, and
    // the tuning commands asked for one block of 128 bytes.
    assert(__Count(EventSignal, start) == TUNING_ROUNDS);
    assert(__Find(EventWrite, SDHCI_BLOCK_SIZE_COUNT,
        MMC_TUNING_BLOCK_SIZE_8_LINES | (1U << SDHCI_BLOCK_COUNT_WORD_SHIFT), start) >= 0);

    // The host tuned after three blocks. Sampling Clock Select stays set,
    // and nothing else in host control 2 or the config block changed.
    assert(g_completions == 1 && g_result.Status == OS_EOK);
    assert(g_tuningCommands == TUNING_ROUNDS);
    assert(strstr(g_log, "tuned after 3 tuning blocks") != NULL);
    assert(__LoadRegister(SDHCI_HOST_CONTROL2, 2) == (hs200Control2 | SDHCI_HOST_CONTROL2_TUNED_CLOCK));
    assert(__LoadConfig(SDHCI_BCM2712_CFG_PIN_SEL) == (PIN_SEL_OTHER_BITS | SDHCI_BCM2712_CFG_PIN_SEL_MMC));
    assert(__LoadConfig(SDHCI_BCM2712_CFG_MAX_50MHZ_MODE) ==
        (MODE_OTHER_BITS | SDHCI_BCM2712_CFG_MAX_50MHZ_MODE_STRAP_OVERRIDE));

    // HS200 samples at the tuned point. SDHCI_VENDOR was never written.
    assert(__LoadRegister(SDHCI_BCM2712_VENDOR, 4) == VENDOR_OTHER_BITS);
    assert(__CountWrites(SDHCI_BCM2712_VENDOR, 0) == 0);

    g_onWrite = __KeepQueueingOn;
    assert(SDHCIWorkerStop(&g_controller) == OS_EOK);
    __DestroyAll(&g_controller);
    printf("BCM2712 Compute Module 5 HS200 sequence passed\n");
}

static void
__TestHighSpeedFallback(void)
{
    // A failed HS200 part blocks HS200 in the card layer, and the next setup
    // runs at high speed on the same host. The MMC device keeps the MMC
    // selection there, with the high speed bit and without SDR104.
    __ConfigureComputeModule5();
    assert(__PrepareBoard() == OS_EOK);
    assert(__SetMmcBus(SD_CARD_SETUP_CLOCK_HZ, SDBusWidth8, SDBusTimingDefault) == CLOCK_400K);
    assert(__SetMmcBus(SD_CARD_SETUP_CLOCK_HZ, SDBusWidth8, SDBusTimingHighSpeed) == CLOCK_400K);
    assert(__SetMmcBus(SD_CARD_MMC_HIGH_SPEED_CLOCK_HZ, SDBusWidth8, SDBusTimingHighSpeed) == CLOCK_50M);
    assert(__LoadConfig(SDHCI_BCM2712_CFG_PIN_SEL) == (PIN_SEL_OTHER_BITS | SDHCI_BCM2712_CFG_PIN_SEL_MMC));
    assert(__LoadRegister(SDHCI_HOST_CONTROL2, 2) == SDHCI_HOST_CONTROL2_1V8_ENABLE);
    assert((__LoadRegister(SDHCI_HOST_CONTROL1, 1) & SDHCI_HOST_CONTROL1_HIGH_SPEED) != 0);
    __DestroyAll(&g_controller);
    printf("BCM2712 high speed fallback passed\n");
}

// ---------------------------------------------------------------------------
// Compute Module 5 at HS400 with enhanced strobe
// ---------------------------------------------------------------------------

// Host control 1 on eight lines with the 32-bit ADMA2 format, without and
// with the high speed bit.
#define CONTROL1_8_LINES    (SDHCI_HOST_CONTROL1_DMA_ADMA2_32 | SDHCI_HOST_CONTROL1_8BIT)
#define CONTROL1_8_LINES_HS (CONTROL1_8_LINES | SDHCI_HOST_CONTROL1_HIGH_SPEED)
// Host control 2 at 1.8 V at default and high speed timing, and at HS400
// with enhanced strobe.
#define CONTROL2_1V8        SDHCI_HOST_CONTROL2_1V8_ENABLE
#define CONTROL2_HS400_ES   (SDHCI_HOST_CONTROL2_1V8_ENABLE | SDHCI_HOST_CONTROL2_UHS_HS400)
// SDHCI_VENDOR with the strobe bit set.
#define VENDOR_STROBE       (VENDOR_OTHER_BITS | SDHCI_BCM2712_VENDOR_ENHANCED_STROBE)
// Clock control bits of a card clock that runs. The model reports the
// stable bit on a read only, so it is not part of the stored value.
#define CLOCK_RUNNING       (SDHCI_CLOCK_INTERNAL_ENABLE | SDHCI_CLOCK_CARD_ENABLE)
// Divider values N of the clock control register: 400 kHz, 50 MHz and
// 200 MHz from the 200 MHz base clock.
#define DIVIDER_400K        250U
#define DIVIDER_50M         2U
#define DIVIDER_200M        0U

// The registers after one bus change, as the board's log would show them:
// host control 1 and 2, the pin selection, SDHCI_VENDOR and the clock
// divider of a running card clock.
static void
__ExpectBusState(
    _In_ uint8_t  control1,
    _In_ uint16_t control2,
    _In_ uint32_t pins,
    _In_ uint32_t vendor,
    _In_ uint16_t divider)
{
    assert(__LoadRegister(SDHCI_HOST_CONTROL1, 1) == control1);
    assert(__LoadRegister(SDHCI_HOST_CONTROL2, 2) == control2);
    assert(__LoadConfig(SDHCI_BCM2712_CFG_PIN_SEL) == (PIN_SEL_OTHER_BITS | pins));
    assert(__LoadRegister(SDHCI_BCM2712_VENDOR, 4) == vendor);
    assert(__ClockDivider() == divider);
    assert((__LoadRegister(SDHCI_CLOCK_CONTROL, 2) & CLOCK_RUNNING) == CLOCK_RUNNING);
}

// The strobe bit is written once from event clockStop on, the write that
// stopped the card clock: after host control 2 and the pin selection, and
// before the new clock starts.
static void
__ExpectStrobeWrite(
    _In_ int      clockStop,
    _In_ uint32_t value)
{
    int control2;
    int pins;
    int vendor;
    int clockStart;

    assert(clockStop >= 0);
    control2 = __Find(EventWrite, SDHCI_HOST_CONTROL2, ANY_VALUE, (uint32_t)clockStop);
    pins = __FindConfigWrite(SDHCI_BCM2712_CFG_PIN_SEL, (uint32_t)clockStop);
    vendor = __Find(EventWrite, SDHCI_BCM2712_VENDOR, ANY_VALUE, (uint32_t)clockStop);
    clockStart = __Find(EventWrite, SDHCI_CLOCK_CONTROL, ANY_VALUE, (uint32_t)clockStop + 1);
    assert(control2 > clockStop && pins > control2 && vendor > pins && clockStart > vendor);
    assert(g_events[vendor].Width == 4 && g_events[vendor].Value == value);
    assert(__CountWrites(SDHCI_BCM2712_VENDOR, (uint32_t)clockStop) == 1);
}

static void
__TestHs400EsSequence(void)
{
    uint32_t actualHz;
    uint32_t start;
    int      reset;

    __ConfigureComputeModule5();
    assert(__PrepareBoard() == OS_EOK);
    assert((g_controller.Host.Limits.Timings & SD_HOST_TIMING_MMC_HS400_ES) != 0);

    // The bus as the width part of the MMC setup leaves it: power on at the
    // setup clock, then eight lines, still at default timing. SDHCI_VENDOR
    // keeps what firmware set and is not written.
    assert(__SetMmcBus(SD_CARD_SETUP_CLOCK_HZ, SDBusWidth1, SDBusTimingDefault) == CLOCK_400K);
    assert(__SetMmcBus(SD_CARD_SETUP_CLOCK_HZ, SDBusWidth8, SDBusTimingDefault) == CLOCK_400K);
    __ExpectBusState(CONTROL1_8_LINES, CONTROL2_1V8, SDHCI_BCM2712_CFG_PIN_SEL_SD, VENDOR_OTHER_BITS, DIVIDER_400K);

    // Host high speed timing row on the way to HS400: 52 MHz is asked, and
    // the base clock divided by 4 gives 50 MHz. High speed keeps bus speed
    // mode zero (SDR12) at 1.8 V, as Linux's sdhci_set_uhs_signaling does.
    // The pins take the MMC selection, and the strobe bit stays clear.
    start = g_eventCount;
    actualHz = __SetMmcBus(SD_CARD_MMC_HIGH_SPEED_CLOCK_HZ, SDBusWidth8, SDBusTimingHighSpeed);
    assert(actualHz == CLOCK_50M);
    __ExpectBusState(CONTROL1_8_LINES_HS, CONTROL2_1V8, SDHCI_BCM2712_CFG_PIN_SEL_MMC, VENDOR_OTHER_BITS,
        DIVIDER_50M);
    assert(__CountWrites(SDHCI_BCM2712_VENDOR, start) == 0);

    // Host HS400 timing row: the clock of the step before. Host control 2
    // gets the HS400 mode, and the strobe bit is set while the card clock is
    // stopped.
    start = g_eventCount;
    actualHz = __SetMmcBus(actualHz, SDBusWidth8, SDBusTimingMmcHs400Es);
    assert(actualHz == CLOCK_50M);
    __ExpectBusState(CONTROL1_8_LINES_HS, CONTROL2_HS400_ES, SDHCI_BCM2712_CFG_PIN_SEL_MMC, VENDOR_STROBE,
        DIVIDER_50M);
    __ExpectStrobeWrite(__Find(EventWrite, SDHCI_CLOCK_CONTROL, 0, start), VENDOR_STROBE);
    assert(strstr(g_log, "bus clock 50000000 Hz (asked 50000000), width 8, timing 3, power 1, signal 1.8 V") != NULL);
    assert(strstr(g_log, "strobe sampling on, SDHCI_VENDOR 0x00000101 (was 0x00000100)") != NULL);

    // Data clock row: 200 MHz, divisor 1. The bit is already set, so the
    // register is not written again.
    start = g_eventCount;
    actualHz = __SetMmcBus(SD_CARD_MMC_HS400_ES_CLOCK_HZ, SDBusWidth8, SDBusTimingMmcHs400Es);
    assert(actualHz == CLOCK_200M);
    __ExpectBusState(CONTROL1_8_LINES_HS, CONTROL2_HS400_ES, SDHCI_BCM2712_CFG_PIN_SEL_MMC, VENDOR_STROBE,
        DIVIDER_200M);
    assert(__CountWrites(SDHCI_BCM2712_VENDOR, start) == 0);
    assert(strstr(g_log, "bus clock 200000000 Hz (asked 200000000), width 8, timing 3, power 1, signal 1.8 V") !=
        NULL);

    // A full reset stops the card clock and clears SDHCI_VENDOR, as
    // brcmstb_reset in Linux says. The model's reset leaves the register
    // alone, and nothing reads it before the restore, so the test clears it
    // first. The restore applies the kept settings, which set the strobe bit
    // again before the clock starts.
    __StoreRegister(SDHCI_BCM2712_VENDOR, 4, 0);
    start = g_eventCount;
    assert(SDHCIBusReset(&g_controller) == OS_EOK);
    reset = __Find(EventWrite, SDHCI_SOFTWARE_RESET, SDHCI_RESET_ALL, start);
    __ExpectStrobeWrite(reset, SDHCI_BCM2712_VENDOR_ENHANCED_STROBE);
    __ExpectBusState(CONTROL1_8_LINES_HS, CONTROL2_HS400_ES, SDHCI_BCM2712_CFG_PIN_SEL_MMC,
        SDHCI_BCM2712_VENDOR_ENHANCED_STROBE, DIVIDER_200M);

    // A new setup starts with power off and then the setup clock at default
    // timing. Power off clears the strobe bit, and the setup clock leaves
    // it clear without another write.
    __StoreRegister(SDHCI_BCM2712_VENDOR, 4, VENDOR_STROBE);
    start = g_eventCount;
    {
        SDBusSettings_t settings = __Settings(0, SDBusWidth1, SDBusTimingDefault, SDBusPowerOff);

        settings.Device = SDBusDeviceMmc;
        settings.Signal = SDBusSignal180;
        assert(g_controller.Host.Operations->SetBus(&g_controller.Host, &settings, &actualHz) == OS_EOK);
        assert(actualHz == 0);
    }
    assert(__LoadRegister(SDHCI_BCM2712_VENDOR, 4) == VENDOR_OTHER_BITS);
    assert(__CountWrites(SDHCI_BCM2712_VENDOR, start) == 1);
    assert(__Find(EventWrite, SDHCI_BCM2712_VENDOR, VENDOR_OTHER_BITS, start) >
        __Find(EventWrite, SDHCI_CLOCK_CONTROL, 0, start));
    assert(strstr(g_log, "strobe sampling off, SDHCI_VENDOR 0x00000100 (was 0x00000101)") != NULL);
    start = g_eventCount;
    assert(__SetMmcBus(SD_CARD_SETUP_CLOCK_HZ, SDBusWidth1, SDBusTimingDefault) == CLOCK_400K);
    __ExpectBusState(SDHCI_HOST_CONTROL1_DMA_ADMA2_32, CONTROL2_1V8, SDHCI_BCM2712_CFG_PIN_SEL_SD,
        VENDOR_OTHER_BITS, DIVIDER_400K);
    assert(__CountWrites(SDHCI_BCM2712_VENDOR, start) == 0);
    __DestroyAll(&g_controller);
    printf("BCM2712 Compute Module 5 HS400 with enhanced strobe sequence passed\n");
}

static void
__TestHs400EsNotAllowed(void)
{
    uint32_t actualHz;

    // A board without "mmc-hs400-enhanced-strobe": the timing is not
    // listed, the delay line clock is still selected for HS200, and the
    // strobe bit is never set, also at HS200 and after a reset.
    __ConfigureComputeModule5();
    g_boardValues.Flags = SDHCI_BOARD_BROKEN_CARD_DETECT | SDHCI_BOARD_MMC_HS200;
    assert(__PrepareBoard() == OS_EOK);
    assert((g_controller.Host.Limits.Timings & SD_HOST_TIMING_MMC_HS400_ES) == 0);
    assert((g_controller.Host.Limits.Timings & SD_HOST_TIMING_MMC_HS200) != 0);
    assert(strstr(g_log, "no MMC HS400 with enhanced strobe, the test board does not allow it") != NULL);
    assert(__SetMmcBus(SD_CARD_SETUP_CLOCK_HZ, SDBusWidth1, SDBusTimingDefault) == CLOCK_400K);
    assert(__SetMmcBus(SD_CARD_SETUP_CLOCK_HZ, SDBusWidth8, SDBusTimingDefault) == CLOCK_400K);
    assert(__SetMmcBus(SD_CARD_MMC_HIGH_SPEED_CLOCK_HZ, SDBusWidth8, SDBusTimingHighSpeed) == CLOCK_50M);
    assert(__SetMmcBus(SD_CARD_MMC_HS200_CLOCK_HZ, SDBusWidth8, SDBusTimingMmcHs200) == CLOCK_200M);
    assert(SDHCIBusReset(&g_controller) == OS_EOK);

    // A SetBus at the timing is refused before any register write.
    {
        SDBusSettings_t settings = __Settings(CLOCK_50M, SDBusWidth8, SDBusTimingMmcHs400Es, SDBusPowerOn);
        uint32_t        start = g_eventCount;

        settings.Device = SDBusDeviceMmc;
        settings.Signal = SDBusSignal180;
        assert(g_controller.Host.Operations->SetBus(&g_controller.Host, &settings, &actualHz) == OS_ENOTSUPPORTED);
        assert(__CountWrites(SDHCI_HOST_CONTROL2, start) == 0);
    }
    assert(__CountWrites(SDHCI_BCM2712_VENDOR, 0) == 0);
    assert(__LoadRegister(SDHCI_BCM2712_VENDOR, 4) == VENDOR_OTHER_BITS);
    __DestroyAll(&g_controller);
    printf("BCM2712 HS400 with enhanced strobe not allowed passed\n");
}

// ---------------------------------------------------------------------------
// 1.8 V signaling and refusals
// ---------------------------------------------------------------------------

static void
__TestSignaling(void)
{
    SDBusSettings_t settings = __Settings(CLOCK_400K, SDBusWidth1, SDBusTimingDefault, SDBusPowerOn);
    uint32_t        clockHz;

    // The Compute Module 5 slot signals at 1.8 V: the host lists only
    // 1.8 V, the bit is set before the card supply, and kept across a reset.
    __ConfigureHost(BOARD_CAPABILITIES);
    g_boardSignal = SDBusSignal180;
    assert(__PrepareBoard() == OS_EOK);
    assert(g_controller.Host.Limits.SignalVoltages == SD_HOST_SIGNAL_180);
    settings.Signal = SDBusSignal180;
    assert(SDHCIBusSet(&g_controller, &settings, &clockHz) == OS_EOK);
    assert(__Find(EventWrite, SDHCI_HOST_CONTROL2, SDHCI_HOST_CONTROL2_1V8_ENABLE, 0) <
        __Find(EventCardPower, 0, SDBusPowerOn, 0));
    assert(SDHCIBusReset(&g_controller) == OS_EOK);
    assert(__LoadRegister(SDHCI_HOST_CONTROL2, 2) == SDHCI_HOST_CONTROL2_1V8_ENABLE);
    __DestroyAll(&g_controller);
    printf("BCM2712 signaling passed\n");
}

// No SD UHS-I on this host yet (bcm2712.h). A slot that powers up at 3.3 V
// and could switch its lines, with SDR50, SDR104, DDR50 and the SDR50 tuning
// bit in capabilities 1, still lists 3.3 V alone and no SD UHS timing. HS200
// on the 1.8 V slot of the Compute Module 5 keeps the SDR104 bit.
static void
__TestNoSdUhs(void)
{
    __ConfigureComputeModule5();
    g_boardSignal = SDBusSignal330;
    g_boardValues.WiredBusWidth = SDBusWidth4;
    g_boardValues.Flags = SDHCI_BOARD_BROKEN_CARD_DETECT | SDHCI_BOARD_SIGNAL_SWITCH;
    assert(__PrepareBoard() == OS_EOK);
    assert((g_controller.RawCapabilities.Capabilities1 & SDHCI_CAPS1_SDR104) != 0);
    assert((g_controller.Capabilities.Timings & SD_HOST_TIMINGS_SD_UHS) == 0);
    assert(!g_controller.Capabilities.Sdr50NeedsTuning);
    assert(g_controller.Host.Limits.SignalVoltages == SD_HOST_SIGNAL_330);
    assert((g_controller.Host.Limits.Timings & SD_HOST_TIMINGS_SD_UHS) == 0);
    assert(g_controller.Host.Limits.TuningTimings == 0);
    assert(strstr(g_log, "no SD UHS-I, the host lists none of SDR50, SDR104 and DDR50") != NULL);
    __DestroyAll(&g_controller);

    // The Compute Module 5 slot: HS200 is listed as before, from the SDR104
    // bit, and it is the only timing that tunes.
    __ConfigureComputeModule5();
    assert(__PrepareBoard() == OS_EOK);
    assert((g_controller.Capabilities.Timings & SD_HOST_TIMINGS_SD_UHS) == 0);
    assert((g_controller.Capabilities.Timings & SD_HOST_TIMING_MMC_HS200) != 0);
    assert((g_controller.Host.Limits.Timings & SD_HOST_TIMING_MMC_HS200) != 0);
    assert(g_controller.Host.Limits.TuningTimings == SD_HOST_TIMING_MMC_HS200);
    assert(g_controller.Host.Limits.SignalVoltages == SD_HOST_SIGNAL_180);
    __DestroyAll(&g_controller);
    printf("BCM2712 no SD UHS-I passed\n");
}

static void
__TestRefusals(void)
{
    // No config range on the board.
    __ConfigureHost(BOARD_CAPABILITIES);
    g_noConfigRange = true;
    assert(__PrepareBoard() == OS_ENOENT);
    assert(strstr(g_log, "test board has no config range") != NULL);
    assert(strstr(g_log, "needs a config register range") == NULL);
    assert(__Count(EventRead, 0) == 0);
    __DestroyAll(&g_controller);

    // Board hooks that cannot give one at all.
    __ConfigureHost(BOARD_CAPABILITIES);
    g_board.SelectConfigRegisters = NULL;
    assert(__PrepareBoard() == OS_ENOTSUPPORTED);
    assert(strstr(g_log, "the bcm2712 variant needs a config register range and the test slot has none") != NULL);
    __DestroyAll(&g_controller);

    // A host window that ends before the command queueing registers.
    __ConfigureHost(BOARD_CAPABILITIES);
    __AddBar(0, 0x100, true);
    assert(__PrepareBoard() == OS_ENOTSUPPORTED);
    assert(strstr(g_log, "test register window is not a memory window of at least 524 bytes") != NULL);
    __DestroyAll(&g_controller);

    // A config window that ends before the command queueing capability, and
    // one that ends just before SDIO_CFG_MAX_50MHZ_MODE. Both are refused
    // before the first register access. The bundled trees give 0x200 bytes,
    // which every other case uses.
    __ConfigureHost(BOARD_CAPABILITIES);
    __AddBar(1, 0x40, true);
    assert(__PrepareBoard() == OS_ENOTSUPPORTED);
    assert(strstr(g_log, "test config register window is not a memory window of at least 432 bytes") != NULL);
    assert(__Count(EventRead, 0) == 0);
    __DestroyAll(&g_controller);

    __ConfigureHost(BOARD_CAPABILITIES);
    __AddBar(1, SDHCI_BCM2712_CFG_MAX_50MHZ_MODE, true);
    assert(__PrepareBoard() == OS_ENOTSUPPORTED);
    assert(strstr(g_log, "test config register window is not a memory window of at least 432 bytes") != NULL);
    assert(__Count(EventRead, 0) == 0);
    __DestroyAll(&g_controller);
    printf("BCM2712 refusals passed\n");
}

int
main(void)
{
    __TestSetup();
    __TestPresence();
    __TestQueueCapability();
    __TestPins();
    __TestComputeModule5Limits();
    __TestDelayLineClock();
    __TestHs200Sequence();
    __TestHighSpeedFallback();
    __TestHs400EsSequence();
    __TestHs400EsNotAllowed();
    __TestSignaling();
    __TestNoSdUhs();
    __TestRefusals();
    printf("BCM2712 variant tests passed\n");
    return 0;
}
