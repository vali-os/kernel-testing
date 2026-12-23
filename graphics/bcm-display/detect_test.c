/**
 * Copyright 2026, Philip Meulengracht
 *
 * Host tests of the monitor detection (module/detect.c) and the EDID read
 * (module/edid_read.c) against the monitor of monitor_host.c: the blocks and
 * the segment writes, the exact numbers of tries, every failure, the limits of
 * the chip, the kept result, and that the output starts in the fixed mode after
 * each of them. The rounds after the start are checked one at a time: what counts
 * as a change, the one event for it, the list number, the second read after a
 * failure, the module lock, the cancel and the log.
 */

#include <assert.h>
#include <ctt_i2c_service_client.h>
#include <gracht/link/vali.h>
#include <os/time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../edid/builder.h"
#include "module_host.h"
#include "monitor_host.h"

#define __COUNT(array) (sizeof(array) / sizeof((array)[0]))
#define __ALWAYS       UINT32_MAX
#define __MAX_BLOCKS   32U
#define __SECOND_NS    UINT64_C(1000000000)

static uint8_t g_blocks[__MAX_BLOCKS * EDID_BLOCK_BYTES];

/////////////////////////////////////////////////////////////////////////////
// The calls that can be made to fail. The linker sends those of the module here
// (--wrap in bcm_display_test.py).

// How many parses fail from now on, and which allocation from now on fails (from 1, 0
// for none).
static uint32_t g_failParses;
static uint32_t g_failAllocation;

oserr_t __real_EdidParse(const uint8_t* blocks, uint32_t blockCount, EdidMonitor_t* monitorOut);
oserr_t __wrap_EdidParse(const uint8_t* blocks, uint32_t blockCount, EdidMonitor_t* monitorOut);
void*   __real_calloc(size_t count, size_t size);
void*   __wrap_calloc(size_t count, size_t size);

oserr_t
__wrap_EdidParse(const uint8_t* blocks, uint32_t blockCount, EdidMonitor_t* monitorOut)
{
    if (g_failParses != 0) {
        g_failParses--;
        return OS_EPROTOCOL;
    }
    return __real_EdidParse(blocks, blockCount, monitorOut);
}

void*
__wrap_calloc(size_t count, size_t size)
{
    if (g_failAllocation != 0) {
        g_failAllocation--;
        if (g_failAllocation == 0) {
            return NULL;
        }
    }
    return __real_calloc(count, size);
}

/////////////////////////////////////////////////////////////////////////////
// Building the cases.

// A monitor named TESTMON with 1920x1080 as its preferred mode. Each later
// block is a CTA block. Block 1 has the HDMI vendor block and video code 4
// (1280x720 at 60 Hz).
static void
__MakeBlocks(uint32_t count)
{
    static const uint8_t name[] = { 'T', 'E', 'S', 'T', 'M', 'O', 'N', '\n' };
    static const uint8_t vendor[] = { 0x03, 0x0C, 0x00, 0x10, 0x00 };
    static const uint8_t codes[] = { 4 };

    assert(count >= 1U && count <= __MAX_BLOCKS);
    memset(g_blocks, 0, sizeof(g_blocks));
    TestBaseBlock(g_blocks, 3);
    TestWriteDetailed(g_blocks, 54, &g_test1080p60);
    TestWriteDescriptor(g_blocks, 72, 0xFC, name, sizeof(name));
    g_blocks[126] = (uint8_t)(count - 1U);
    TestSeal(g_blocks);
    for (uint32_t i = 1; i < count; i++) {
        uint8_t* block = &g_blocks[i * EDID_BLOCK_BYTES];

        TestCtaBlock(block);
        if (i == 1U) {
            TestAddDataBlock(block, 2, codes, sizeof(codes));
            TestAddDataBlock(block, 3, vendor, sizeof(vendor));
        } else {
            // Something that tells the blocks apart.
            block[100] = (uint8_t)i;
        }
        TestSeal(block);
    }
}

static void
__SetUp(struct BcmDisplayDevice* device, uint32_t blockCount)
{
    ModuleHostReset(device);
    ModuleHostRenderReset(device);
    ModuleHostSetClock(100U * __SECOND_NS);
    assert(BcmDisplayPlatformStart(device) == OS_EOK);
    ModuleHostSetHotplug(1U);
    __MakeBlocks(blockCount);
    MonitorHostSetBlocks(g_blocks, blockCount);
}

static void
__TearDown(struct BcmDisplayDevice* device)
{
    BcmDisplayDetectionFree(device);
    assert(device->Detection == NULL);
    assert(BcmDisplayPlatformStop(device) == OS_EOK);
    ModuleHostDestroy(device);
}

static uint32_t
__WritingCalls(void)
{
    return ModuleHostCount(HostHwDisableBootPipeline, false, 0) + ModuleHostCount(HostHwInitScaler, false, 0) +
           ModuleHostCount(HostHwEnableOutput, false, 0) + ModuleHostCount(HostHwPresent, false, 0) +
           ModuleHostCount(HostHwDisableOutput, false, 0);
}

// Runs the detection and checks what must hold after every one of them.
static void
__Detect(struct BcmDisplayDevice* device)
{
    const struct BcmDisplayDetection* old = device->Detection;
    uint32_t                          writes = __WritingCalls();
    uint32_t                          locks = ModuleHostLockCount();

    // The module lock is taken once, for the exchange of the kept result.
    BcmDisplayDetect(device, ModuleHostToken());
    assert(ModuleHostLockCount() == locks + (device->Detection != old ? 1U : 0U));
    assert(__WritingCalls() == writes);
    assert(!ModuleHostLockHeld());
    assert(MonitorHostFaults() == 0U && MonitorHostRefusals() == 0U && !MonitorHostBufferLeft());
}

// Starts the display service and shows every mode of the kept list, one after the
// other. This must work after every detection.
static void
__StartDisplay(struct BcmDisplayDevice* device)
{
    static const enum DisplayOutputState states[] = {
        [BcmDisplayMonitorUnknown] = DisplayOutputUnknown,
        [BcmDisplayMonitorAbsent] = DisplayOutputDisconnected,
        [BcmDisplayMonitorConnected] = DisplayOutputConnected
    };
    const struct BcmDisplayDetection*  kept = device->Detection;
    const struct BcmDisplayOutputMode* started = ModuleHostEnableMode();
    struct BcmDisplayImage             image = { .DeviceAddress = 0x10000000U };
    const struct DisplayBackend*       backend;
    struct DisplayOutputInfo           output;
    struct DisplayMode                 mode;

    usched_mtx_lock(device->ModuleLock);
    assert(BcmDisplayServiceStart(device, 1U) == OS_EOK);
    backend = ModuleHostDisplayBackend();
    assert(backend->Ops->DescribeOutput(backend->Device, 0U, &output) == OS_EOK);
    assert(output.State == states[kept->Hotplug.State]);
    assert(output.ModeCount == kept->ModeCount && output.ListNumber == kept->ListNumber);
    for (uint32_t i = 0; i < output.ModeCount; i++) {
        struct DisplayImageDescription description = { .Format = DisplayFormatXrgb8888 };
        struct DisplayScanout          scanout = { .ModeIndex = i, .Storage = &image, .Description = &description };

        assert(backend->Ops->DescribeMode(backend->Device, 0U, i, &mode) == OS_EOK);
        assert(mode.Flags == (kept->Modes[i].Preferred ? DISPLAY_MODE_PREFERRED : 0U));
        description.Width = mode.Width;
        description.Height = mode.Height;
        description.Stride = mode.Width * 4U;
        assert(backend->Ops->Apply(backend->Device, 0U, &scanout, i + 1U) == OS_EOK);
        assert(started->Timing.HActive == mode.Width && started->Timing.VActive == mode.Height);
        assert(started->Timing.RefreshMillihertz == mode.RefreshRate);
        assert(started->Timing.PixelClockHz == kept->Modes[i].Timing.PixelClockHz);
        assert(started->Signal == kept->Signal && started->VendorPacket == kept->VendorPacket);
        ModuleHostSetActiveList(device->Output.PendingSlotWord);
        BcmDisplayServiceStep(device, i + 1U);
        assert(device->Output.PendingAction == BcmDisplayPendingNone);
    }
    assert(ModuleHostCount(HostHwEnableOutput, false, 0) == kept->ModeCount);
    assert(BcmDisplayServiceStop(device) == OS_EOK);
    usched_mtx_unlock(device->ModuleLock);
}

static void
__CheckFallback(const struct BcmDisplayDevice* device)
{
    const struct BcmDisplayDetection* kept = device->Detection;

    assert(kept != NULL && kept->List == BcmDisplayModeListFallback && kept->Signal == BcmDisplaySignalDvi);
    assert(!kept->VendorPacket && kept->ListNumber == 2U);
    assert(kept->ModeCount == 3U);
    assert(kept->Modes[0].Timing.HActive == 1024U && kept->Modes[0].Timing.VActive == 768U);
    assert(kept->Modes[1].Timing.HActive == 800U && kept->Modes[1].Timing.VActive == 600U);
    assert(kept->Modes[2].Timing.HActive == 640U && kept->Modes[2].Timing.VActive == 480U);
    for (uint32_t i = 0; i < 3U; i++) {
        assert(!kept->Modes[i].Preferred);
    }
    assert(ModuleHostLogContains("keeping the fallback mode list, 3 modes: ") == 1U);
    assert(ModuleHostLogContains("keeping the mode list of the EDID") == 0U);
}

// Checks a list made from the first blockCount blocks of __MakeBlocks.
static void
__CheckEdidListOf(const struct BcmDisplayDevice* device, uint32_t blockCount, uint32_t number)
{
    const struct BcmDisplayDetection* kept = device->Detection;

    assert(kept != NULL && kept->List == BcmDisplayModeListEdid && kept->ListNumber == number);
    assert(kept->BlockCount == blockCount);
    assert(kept->Modes[0].Preferred && kept->Modes[0].Timing.HActive == 1920U);
    assert(kept->Modes[0].Timing.PixelClockHz == 148500000U);
}

static void
__CheckEdidList(const struct BcmDisplayDevice* device, uint32_t blockCount)
{
    __CheckEdidListOf(device, blockCount, 2U);
    assert(device->Detection->Hotplug.State == BcmDisplayMonitorConnected);
    assert(device->Detection->Hotplug.RawValue == 1U);
    assert(ModuleHostLogContains("keeping the mode list of the EDID, ") == 1U);
    assert(ModuleHostLogContains("fallback") == 0U);
}

/////////////////////////////////////////////////////////////////////////////
// Monitors that answer.

static void
__TestBlockCounts(void)
{
    // The blocks of the monitor, and those the module may read of them.
    static const uint32_t counts[][2] = { { 1, 1 }, { 2, 2 }, { 3, 3 }, { 4, 4 }, { 8, 8 }, { 9, 8 }, { 20, 8 } };

    for (size_t i = 0; i < __COUNT(counts); i++) {
        struct BcmDisplayDevice       device;
        const struct MonitorTransfer* transfers;
        uint32_t                      expected = counts[i][1];
        uint32_t                      count;

        __SetUp(&device, counts[i][0]);
        __Detect(&device);
        transfers = MonitorHostTransfers(&count);
        assert(count == expected);

        // The segment is written exactly for the blocks after the second.
        for (uint32_t block = 0; block < count; block++) {
            assert(transfers[block].Block == block);
            assert(transfers[block].SegmentWritten == (block >= 2U));
            assert(transfers[block].Messages == (block >= 2U ? 3U : 2U));
        }
        __CheckEdidList(&device, expected);
        assert(memcmp(device.Detection->Blocks, g_blocks, expected * EDID_BLOCK_BYTES) == 0);
        assert(device.Detection->Signal == (expected > 1U ? BcmDisplaySignalHdmi : BcmDisplaySignalDvi));
        assert(device.Detection->ModeCount == (expected > 1U ? 2U : 1U));

        assert(ModuleHostLogContains(": good, 1 reads, 1 transfers") == expected);
        assert(ModuleHostLogContains("the last failed transfer") == 0U);
        assert(ModuleHostLogContains("the monitor announces") == (counts[i][0] > 8U ? 1U : 0U));
        assert(ModuleHostLogContains("through I2C controller 210, driver 211") == 1U);
        __StartDisplay(&device);
        __TearDown(&device);
    }
}

static void
__TestLogOfAMonitor(void)
{
    struct BcmDisplayDevice device;

    __SetUp(&device, 2U);
    __Detect(&device);
    assert(ModuleHostLogContains("bcm-display: HDMI0 monitor connected (hot plug register 0x00000001)") == 1U);
    assert(ModuleHostLogContains("bcm-display: EDID block 0, 0x00: 00 ff ff ff ff ff ff 00 00 00 00 00 00 00 00 00")
           == 1U);
    assert(ModuleHostLogContains("bcm-display: EDID block 0, ") == 8U);
    assert(ModuleHostLogContains("bcm-display: EDID block 1, ") == 8U);
    assert(ModuleHostLogContains("bcm-display: EDID block 1, 0x00: 02 03") == 1U);
    assert(ModuleHostLogContains("bcm-display: EDID block 1, 0x70: ") == 1U);
    assert(ModuleHostLogContains("monitor \"TESTMON\", HDMI, highest clock 0 kHz (0: not given), 2 modes") == 1U);
    assert(ModuleHostLogContains("mode 0: 1920x1080 @ 60000 mHz, 148500 kHz, detailed timing, preferred: kept")
           == 1U);
    assert(ModuleHostLogContains("mode 1: 1280x720 @ 60000 mHz, 74250 kHz, video code: kept") == 1U);
    assert(ModuleHostLogContains("keeping the mode list of the EDID, 2 of 2 modes") == 1U);
    __TearDown(&device);
}

/////////////////////////////////////////////////////////////////////////////
// Failures of the bus, the monitor and the I2C driver.

/**
 * One case of a fault.
 * Blocks: The blocks of the monitor.
 * First, Count, Fault: The transfers that fail, and how.
 * SecondFirst, SecondCount, SecondFault: A second range, with SecondCount 0 for
 *                                        none.
 * Transfers: The transfers the module must make, exactly.
 * KeptBlocks: The blocks kept with the list of the EDID, or 0 for the fallback
 *             list.
 * Line: A text the log must have once.
 */
struct __FaultCase {
    uint32_t          Blocks;
    uint32_t          First;
    uint32_t          Count;
    enum MonitorFault Fault;
    uint32_t          SecondFirst;
    uint32_t          SecondCount;
    enum MonitorFault SecondFault;
    uint32_t          Transfers;
    uint32_t          KeptBlocks;
    const char*       Line;
};

static const struct __FaultCase g_faultCases[] = {
    // The bus or the monitor fails: 5 transfers, then the whole read ends.
    { 1, 1, __ALWAYS, MonitorNack, 0, 0, 0, 5, 0,
      "every try failed, 0 reads, 5 transfers, last failure: no answer (NACK), status 1, message 1 of 2 to 0x50" },
    { 1, 1, __ALWAYS, MonitorTimeout, 0, 0, 0, 5, 0,
      "last failure: timeout on the bus, status 3, message 2 of 2 to 0x50" },
    { 1, 1, 4, MonitorNack, 0, 0, 0, 5, 1, "EDID block 0: good, 1 reads, 5 transfers" },
    { 1, 1, 1, MonitorTimeout, 0, 0, 0, 2, 1, "EDID block 0: the last failed transfer: timeout on the bus" },
    { 3, 2, __ALWAYS, MonitorNack, 0, 0, 0, 6, 0, "EDID block 1: not read" },
    { 3, 3, __ALWAYS, MonitorNack, 0, 0, 0, 7, 0, "message 1 of 3 to 0x30" },
    { 3, 3, 1, MonitorNack, 0, 0, 0, 4, 3, "EDID block 2: good, 1 reads, 2 transfers" },

    // An answer whose numbers do not fit is a failed transfer.
    { 1, 1, 1, MonitorShortRead, 0, 0, 0, 2, 1, "incomplete, status 0, 2 of 2 messages, 1 of 1 bytes written, 127 of" },
    { 1, 1, __ALWAYS, MonitorShortRead, 0, 0, 0, 5, 0, "127 of 128 read" },
    { 1, 1, 1, MonitorShortCount, 0, 0, 0, 2, 1, "incomplete, status 0, 1 of 2 messages" },
    { 1, 1, __ALWAYS, MonitorShortCount, 0, 0, 0, 5, 0, "1 of 2 messages" },
    { 1, 1, 1, MonitorShortWrite, 0, 0, 0, 2, 1, "0 of 1 bytes written" },
    { 1, 1, __ALWAYS, MonitorNackWithFullCount, 0, 0, 0, 5, 0, "incomplete, status 1, 2 of 2 messages" },

    // A damaged block is read 4 times. Each read has its own 5 transfers.
    { 1, 1, 1, MonitorBadChecksum, 0, 0, 0, 2, 1, "EDID block 0: good, 2 reads, 2 transfers" },
    { 1, 1, 3, MonitorBadChecksum, 0, 0, 0, 4, 1, "EDID block 0: good, 4 reads, 4 transfers" },
    { 1, 1, __ALWAYS, MonitorBadChecksum, 0, 0, 0, 4, 0, "EDID block 0: bad checksum, 4 reads, 4 transfers" },
    { 1, 1, 1, MonitorBadHeader, 0, 0, 0, 2, 1, "EDID block 0: good, 2 reads, 2 transfers" },
    { 1, 1, __ALWAYS, MonitorBadHeader, 0, 0, 0, 4, 0, ", 4 reads, 4 transfers" },
    { 1, 1, 1, MonitorBadChecksum, 2, 4, MonitorNack, 6, 1, "EDID block 0: good, 2 reads, 6 transfers" },
    { 1, 1, 1, MonitorBadChecksum, 2, __ALWAYS, MonitorNack, 6, 0, "every try failed, 1 reads, 6 transfers" },

    // A block 0 of zeros is not read again.
    { 1, 1, 1, MonitorZeros, 0, 0, 0, 1, 0, ", 1 reads, 1 transfers" },
    { 1, 1, 1, MonitorBadChecksum, 2, 1, MonitorZeros, 3, 1, "EDID block 0: good, 3 reads, 3 transfers" },

    // A CTA block that stays damaged is kept, and the parser uses it.
    { 2, 2, 1, MonitorBadChecksum, 0, 0, 0, 3, 2, "EDID block 1: good, 2 reads, 2 transfers" },
    { 2, 2, __ALWAYS, MonitorBadChecksum, 0, 0, 0, 5, 2, "EDID block 1: bad checksum, 4 reads, 4 transfers" },
    { 2, 2, 1, MonitorZeros, 0, 0, 0, 2, 2, "EDID block 1: good, 1 reads, 1 transfers" },

    // The I2C driver fails: the read ends at once.
    { 1, 1, 1, MonitorRefused, 0, 0, 0, 1, 0,
      "the I2C driver failed, 0 reads, 1 transfers, last failure: the I2C driver refused it" },
    { 1, 1, 1, MonitorNoAnswer, 0, 0, 0, 1, 0, "no answer of the I2C driver, the wait of at most 12000 ms" },
    { 1, 1, 1, MonitorNotSent, 0, 0, 0, 1, 0, "the call could not be sent to the I2C driver" },
    { 1, 1, 1, MonitorBrokenAnswer, 0, 0, 0, 1, 0, "the answer of the I2C driver could not be read" },
    { 2, 2, 1, MonitorNoAnswer, 0, 0, 0, 2, 0, "EDID block 1: not read" },
    { 1, 1, 2, MonitorNack, 3, 1, MonitorNoAnswer, 3, 0, "the I2C driver failed, 0 reads, 3 transfers" }
};

static void
__TestFaults(void)
{
    for (size_t i = 0; i < __COUNT(g_faultCases); i++) {
        const struct __FaultCase* test = &g_faultCases[i];
        struct BcmDisplayDevice   device;
        uint32_t                  count;

        __SetUp(&device, test->Blocks);
        MonitorHostSetFault(test->First, test->Count, test->Fault);
        if (test->SecondCount != 0) {
            MonitorHostSetFault(test->SecondFirst, test->SecondCount, test->SecondFault);
        }
        __Detect(&device);
        (void)MonitorHostTransfers(&count);
        if (count != test->Transfers || ModuleHostLogContains(test->Line) != 1U) {
            printf("fault case %zu: %u transfers, expected %u, line \"%s\"\n", i, count, test->Transfers, test->Line);
            ModuleHostPrint();
        }
        assert(count == test->Transfers);
        assert(ModuleHostLogContains(test->Line) == 1U);
        if (test->KeptBlocks != 0) {
            __CheckEdidList(&device, test->KeptBlocks);
        } else {
            __CheckFallback(&device);
            assert(device.Detection->BlockCount == 0U);
            assert(ModuleHostLogContains("3 modes: the monitor has no readable EDID") == 1U);
        }
        __StartDisplay(&device);
        __TearDown(&device);
    }
}

// The bytes of a block that failed its check are logged as they came.
static void
__TestDamagedBytesAreLogged(void)
{
    struct BcmDisplayDevice device;

    __SetUp(&device, 1U);
    MonitorHostSetFault(1U, __ALWAYS, MonitorBadHeader);
    __Detect(&device);
    assert(ModuleHostLogContains("EDID block 0, 0x00: 00 00 00 00 ff ff ff 00") == 1U);
    assert(ModuleHostLogContains("EDID block 0, 0x") == 8U);
    __TearDown(&device);
}

// A call that is not answered costs one wait of 12 seconds, and no other call
// follows it.
static void
__TestTimeOfALostAnswer(void)
{
    struct BcmDisplayDevice device;
    OSTimestamp_t           now;

    __SetUp(&device, 1U);
    MonitorHostSetFault(1U, __ALWAYS, MonitorNoAnswer);
    __Detect(&device);
    assert(OSGetTime(OSTimeSource_MONOTONIC, &now) == OS_EOK);
    assert(now.Seconds == 112);
    assert(ModuleHostCount(HostRequestAbandon, true, MONITOR_DRIVER_ID) == 1U);
    __TearDown(&device);
}

// No transfer starts 5 seconds after the first one or later.
static void
__TestTimeLimit(void)
{
    static const struct {
        uint64_t TransferNs;
        uint32_t Transfers;
    } cases[] = {
        { 2U * __SECOND_NS, 3U }, { __SECOND_NS, 5U }, { 5U * __SECOND_NS, 1U }, { 5U * __SECOND_NS - 1U, 2U }
    };

    for (size_t i = 0; i < __COUNT(cases); i++) {
        struct BcmDisplayDevice device;
        uint32_t                count;

        // The first block always comes damaged, so 20 transfers could follow.
        __SetUp(&device, 1U);
        MonitorHostSetFault(1U, 1U, MonitorBadChecksum);
        MonitorHostSetFault(2U, __ALWAYS, MonitorNack);
        MonitorHostSetTransferTime(cases[i].TransferNs);
        __Detect(&device);
        (void)MonitorHostTransfers(&count);
        assert(count == cases[i].Transfers);
        assert(ModuleHostLogContains("the time limit of the read has passed") == 1U);
        __CheckFallback(&device);
        __StartDisplay(&device);
        __TearDown(&device);
    }
}

/////////////////////////////////////////////////////////////////////////////
// Failures before the first transfer.

static void
__TestConnections(void)
{
    static const struct {
        enum MonitorConnection Connection;
        const char*            Line;
    } cases[] = {
        { MonitorConnectionUnsupported, "deviced names no I2C controller for HDMI0" },
        { MonitorConnectionNone, "HDMI0 has no I2C controller (0 connections)" },
        { MonitorConnectionOther, "HDMI0 has no I2C controller (1 connections)" },
        { MonitorConnectionEnded, "the driver of the I2C controller of HDMI0 has ended" },
        { MonitorConnectionNoController, "the driver of the I2C controller of HDMI0 has ended" },
        { MonitorConnectionNoDriver, "the driver of the I2C controller of HDMI0 has ended" },
        { MonitorConnectionLost, "reading connection 0 of HDMI0 failed" }
    };
    struct BcmDisplayDevice device;
    uint32_t                count;

    for (size_t i = 0; i < __COUNT(cases); i++) {
        __SetUp(&device, 1U);
        MonitorHostSetConnection(cases[i].Connection);
        __Detect(&device);
        (void)MonitorHostTransfers(&count);
        assert(count == 0U && ModuleHostLogContains(cases[i].Line) == 1U);
        __CheckFallback(&device);
        __StartDisplay(&device);
        __TearDown(&device);
    }

    // The I2C connection may come after others.
    __SetUp(&device, 1U);
    MonitorHostSetConnection(MonitorConnectionSecond);
    __Detect(&device);
    __CheckEdidList(&device, 1U);
    __TearDown(&device);
}

// The stand-in counts a call to no program as a broken rule, so the check in
// __Detect sees one.
static void
__TestCallToNobodyIsSeen(void)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(UUID_INVALID);
    struct ctt_i2c_message   message = { 0x50U, CTT_I2C_DIRECTION_WRITE, 1U };
    struct sys_shm_transfer  buffer = { 0 };
    struct BcmDisplayDevice  device;
    uint8_t                  offset = 0;
    uint32_t                 count;

    __SetUp(&device, 1U);
    assert(MonitorHostFaults() == 0U);
    (void)ctt_i2c_transfer_list(NULL, &msg.base, MONITOR_CONTROLLER_ID, &message, 1U, &offset, 1U, &buffer);
    (void)MonitorHostTransfers(&count);
    assert(MonitorHostFaults() == 1U && count == 1U);
    __TearDown(&device);
}

static void
__TestBufferAndClockFailures(void)
{
    struct BcmDisplayDevice device;
    uint32_t                count;

    for (uint32_t step = 0; step < 4U; step++) {
        __SetUp(&device, 1U);
        if (step == 0U) {
            MonitorHostFailBuffer();
        } else if (step == 1U) {
            MonitorHostFailGrant();
        } else {
            // The clock is read at the start of the read and before each
            // transfer.
            ModuleHostFailCall(HostGetTime, step - 1U, OS_EUNKNOWN);
        }
        __Detect(&device);
        (void)MonitorHostTransfers(&count);
        assert(count == 0U);
        assert(ModuleHostLogContains(step < 2U ? "making the EDID buffer failed" : "reading the clock failed") == 1U);
        __CheckFallback(&device);
        __StartDisplay(&device);
        __TearDown(&device);
    }
}

/////////////////////////////////////////////////////////////////////////////
// The hot plug state.

static void
__TestNoMonitor(void)
{
    struct BcmDisplayDevice device;
    uint32_t                count;

    __SetUp(&device, 1U);
    ModuleHostSetHotplug(0xFFFFFFFEU);
    __Detect(&device);
    (void)MonitorHostTransfers(&count);
    assert(count == 0U && ModuleHostCount(HostConnectionsQuery, false, 0) == 0U);
    assert(ModuleHostCount(HostHwReadHotplug, false, 0) == 1U);
    assert(device.Detection->Hotplug.State == BcmDisplayMonitorAbsent);
    assert(ModuleHostLogContains("HDMI0 monitor not connected (hot plug register 0xfffffffe)") == 1U);
    assert(ModuleHostLogContains("3 modes: no monitor is connected") == 1U);
    __CheckFallback(&device);
    __StartDisplay(&device);
    __TearDown(&device);
}

static void
__TestUnknownState(void)
{
    struct BcmDisplayDevice device;
    uint32_t                count;

    __SetUp(&device, 1U);
    ModuleHostFailCall(HostHwReadHotplug, 1U, OS_EDEVFAULT);
    __Detect(&device);
    (void)MonitorHostTransfers(&count);
    assert(count == 0U && device.Detection->Hotplug.State == BcmDisplayMonitorUnknown);
    assert(ModuleHostLogContains("reading the hot plug state of HDMI0 failed") == 1U);
    assert(ModuleHostLogContains("3 modes: the hot plug state is not known") == 1U);
    __CheckFallback(&device);
    __StartDisplay(&device);
    __TearDown(&device);
}

/////////////////////////////////////////////////////////////////////////////
// The modes.

// 3840x2160 at 60 Hz, 594 MHz.
static const struct TestDetailed g_2160p60 = {
    59400U, 3840U, 560U, 176U, 88U, 2160U, 90U, 8U, 10U, 600U, 340U,
    TEST_SYNC_SEPARATE | TEST_SYNC_V_HIGH | TEST_SYNC_H_HIGH
};

// 1920x1080 with an odd front porch, which the Pi 4 cannot send.
static const struct TestDetailed g_oddPorch = {
    14850U, 1920U, 280U, 89U, 44U, 1080U, 45U, 4U, 5U, 531U, 299U, TEST_SYNC_SEPARATE
};

static void
__SetTimings(const struct TestDetailed* first, const struct TestDetailed* second)
{
    TestBaseBlock(g_blocks, 4);
    TestWriteDetailed(g_blocks, 54, first);
    if (second != NULL) {
        TestWriteDetailed(g_blocks, 72, second);
    }
    TestSeal(g_blocks);
    MonitorHostSetBlocks(g_blocks, 1U);
}

static void
__TestLimits(void)
{
    struct BcmDisplayDevice device;

    // The preferred mode is above every limit. The other one stays, without
    // the mark.
    __SetUp(&device, 1U);
    __SetTimings(&g_2160p60, &g_test1440p60);
    __Detect(&device);
    assert(device.Detection->List == BcmDisplayModeListEdid && device.Detection->ModeCount == 1U);
    assert(device.Detection->Modes[0].Timing.HActive == 2560U && !device.Detection->Modes[0].Preferred);
    assert(ModuleHostLogContains("mode 0: 3840x2160 @ 60000 mHz, 594000 kHz, detailed timing, preferred: left out, ")
           == 1U);
    assert(ModuleHostLogContains("keeping the mode list of the EDID, 1 of 2 modes") == 1U);
    __StartDisplay(&device);
    __TearDown(&device);

    // No mode is left. The blocks are kept with the fallback list.
    __SetUp(&device, 1U);
    __SetTimings(&g_2160p60, NULL);
    __Detect(&device);
    __CheckFallback(&device);
    assert(device.Detection->BlockCount == 1U);
    assert(ModuleHostLogContains("3 modes: the chip can show no mode of the EDID") == 1U);
    __StartDisplay(&device);
    __TearDown(&device);

    // The limits are those of the chip.
    for (uint32_t i = 0; i < 2U; i++) {
        __SetUp(&device, 1U);
        device.SoC = i == 0U ? BcmDisplaySoCBcm2711 : BcmDisplaySoCBcm2712;
        __SetTimings(&g_test1440p60, &g_oddPorch);
        __Detect(&device);
        assert(device.Detection->ModeCount == (i == 0U ? 1U : 2U));
        __TearDown(&device);
    }
}

// The highest clock of the monitor counts as well.
static void
__TestMonitorClock(void)
{
    // The vendor block with a highest clock of 33 times 5 MHz.
    static const uint8_t    vendor[] = { 0x03, 0x0C, 0x00, 0x10, 0x00, 0x00, 33 };
    struct BcmDisplayDevice device;

    __SetUp(&device, 1U);
    __MakeBlocks(2U);
    TestWriteDetailed(g_blocks, 90, &g_test1440p60);
    TestSeal(g_blocks);
    TestCtaBlock(&g_blocks[EDID_BLOCK_BYTES]);
    TestAddDataBlock(&g_blocks[EDID_BLOCK_BYTES], 3, vendor, sizeof(vendor));
    TestSeal(&g_blocks[EDID_BLOCK_BYTES]);
    MonitorHostSetBlocks(g_blocks, 2U);
    __Detect(&device);
    assert(ModuleHostLogContains("highest clock 165000 kHz") == 1U);
    assert(device.Detection->ModeCount == 1U && device.Detection->Modes[0].Timing.HActive == 1920U);
    __TearDown(&device);
}

// The vendor packet follows the part about video in the HDMI vendor block, which is
// flag 0x20 of its byte 7.
static void
__TestVendorPacket(void)
{
    static const uint8_t    with[] = { 0x03, 0x0C, 0x00, 0x10, 0x00, 0x00, 60, 0x20, 0x00, 0x20, 0x01 };
    static const uint8_t    without[] = { 0x03, 0x0C, 0x00, 0x10, 0x00, 0x00, 60, 0x00 };
    struct BcmDisplayDevice device;

    for (uint32_t i = 0; i < 2U; i++) {
        __SetUp(&device, 2U);
        TestCtaBlock(&g_blocks[EDID_BLOCK_BYTES]);
        TestAddDataBlock(&g_blocks[EDID_BLOCK_BYTES], 3, i == 0U ? with : without, i == 0U ? sizeof(with) : sizeof(without));
        TestSeal(&g_blocks[EDID_BLOCK_BYTES]);
        MonitorHostSetBlocks(g_blocks, 2U);
        __Detect(&device);
        assert(device.Detection->Signal == BcmDisplaySignalHdmi && device.Detection->VendorPacket == (i == 0U));
        assert(ModuleHostLogContains("HDMI, takes the vendor packet, highest clock 300000 kHz") == (i == 0U ? 1U : 0U));
        __StartDisplay(&device);
        __TearDown(&device);
    }
}

// The EDID of a real screen, from the I2C driver to the output. 22 of its modes pass,
// up to 3840x2160 at 30 Hz.
static void
__TestRealScreen(void)
{
    struct BcmDisplayDevice device;

    __SetUp(&device, 1U);
    MonitorHostSetBlocks(g_testHdmiToUsb, TEST_HDMI_TO_USB_BLOCKS);
    __Detect(&device);
    assert(device.Detection->ModeCount == 22U && device.Detection->Signal == BcmDisplaySignalHdmi);
    assert(device.Detection->Modes[0].Preferred && device.Detection->Modes[0].Timing.Vic == 16U);
    assert(device.Detection->Modes[1].Timing.HActive == 3840U && device.Detection->Modes[1].Timing.Vic == 95U);

    // It does not take the vendor packet, so no mode may need one.
    assert(!device.Detection->VendorPacket);
    for (uint32_t i = 0; i < device.Detection->ModeCount; i++) {
        assert(device.Detection->Modes[i].Timing.HdmiVideoCode == 0U);
    }
    __StartDisplay(&device);
    __TearDown(&device);
}

/////////////////////////////////////////////////////////////////////////////
// The kept result.

static void
__TestResultIsReplaced(void)
{
    struct BcmDisplayDevice device;

    // The address sanitizer sees a result that is not freed.
    __SetUp(&device, 2U);
    __Detect(&device);
    __CheckEdidList(&device, 2U);
    ModuleHostSetHotplug(0U);
    __Detect(&device);
    assert(device.Detection->Hotplug.State == BcmDisplayMonitorAbsent);
    assert(device.Detection->List == BcmDisplayModeListFallback && device.Detection->BlockCount == 0U);

    // Every new list has a number no list had before.
    assert(device.Detection->ListNumber == 3U);
    ModuleHostSetHotplug(1U);
    __Detect(&device);
    assert(device.Detection->ListNumber == 4U);
    __TearDown(&device);
}

static void
__TestCancelledJobKeepsNothing(void)
{
    struct BcmDisplayDevice device;
    uint32_t                count;

    // The cancel comes during the second transfer. No third one follows.
    __SetUp(&device, 1U);
    MonitorHostSetFault(1U, __ALWAYS, MonitorNack);
    ModuleHostCancelDuring(HostI2cAwait, 2U);
    __Detect(&device);
    (void)MonitorHostTransfers(&count);
    assert(count == 2U && device.Detection == NULL);
    assert(device.Hotplug.SecondRead == BcmDisplaySecondReadNone);
    assert(ModuleHostLogContains("the module unloads, 0 reads, 2 transfers") == 1U);
    assert(ModuleHostLogContains("the result of the monitor detection is dropped") == 1U);
    __TearDown(&device);
}

/////////////////////////////////////////////////////////////////////////////
// The rounds after the start.

#define __CONNECTED_ENTRY 4U
#define __REMOVED_ENTRY   5U

// What a client reads when it asks for the output at the event of a round.
static struct DisplayOutputInfo g_seen;

static void
__ReadAtEvent(void* context)
{
    const struct DisplayBackend* backend = ModuleHostDisplayBackend();

    (void)context;
    assert(ModuleHostLockHeld());
    assert(backend->Ops->DescribeOutput(backend->Device, 0U, &g_seen) == OS_EOK);
}

// The kept result at the start of a round, and what it says then.
static struct {
    const struct BcmDisplayDevice*    Device;
    const struct BcmDisplayDetection* Kept;
    enum BcmDisplayMonitorState       State;
} g_before;

// Runs right after a round took the lock to keep a change. Nothing may have changed
// before that.
static void
__CheckUnchanged(void* context)
{
    (void)context;
    assert(g_before.Device->Detection == g_before.Kept && g_before.Kept->Hotplug.State == g_before.State);
}

// Runs right after a round took the lock for the register.
static void
__AwaitSecondLock(void* context)
{
    (void)context;
    ModuleHostDuringLock(__CheckUnchanged, NULL);
}

static uint32_t
__Transfers(void)
{
    uint32_t count;

    (void)MonitorHostTransfers(&count);
    return count;
}

static uint32_t
__Events(void)
{
    return ModuleHostCount(HostOutputChanged, false, 0);
}

static uint64_t
__Clock(void)
{
    OSTimestamp_t now;

    assert(OSGetTime(OSTimeSource_MONOTONIC, &now) == OS_EOK);
    return (uint64_t)now.Seconds * __SECOND_NS + (uint64_t)now.Nanoseconds;
}

// Runs the first look and starts the service. Nobody hears of anything before that.
static void
__StartRounds(struct BcmDisplayDevice* device)
{
    device->Hotplug.LastRoundAt = __Clock();
    __Detect(device);
    usched_mtx_lock(device->ModuleLock);
    assert(BcmDisplayServiceStart(device, 1U) == OS_EOK);
    device->Stage = BcmDisplayDeviceServing;
    usched_mtx_unlock(device->ModuleLock);
    assert(__Events() == 0U);
}

// Detects a monitor with the blocks of g_blocks, or none, and starts the service.
static void
__SetUpRounds(struct BcmDisplayDevice* device, uint32_t blockCount)
{
    __SetUp(device, blockCount == 0U ? 1U : blockCount);
    if (blockCount == 0U) {
        ModuleHostSetHotplug(0U);
    }
    __StartRounds(device);
    assert(device->Hotplug.SecondRead == BcmDisplaySecondReadNone);
}

static void
__TearDownRounds(struct BcmDisplayDevice* device)
{
    usched_mtx_lock(device->ModuleLock);
    assert(BcmDisplayServiceStop(device) == OS_EOK);
    usched_mtx_unlock(device->ModuleLock);
    __TearDown(device);
}

/**
 * Runs one round and checks what holds for each:
 * - It reads the register once, writes none, and leaves the lock and the I2C buffer
 *   free. No line is logged under the lock.
 * - It takes the lock once for the register, and once more only for a change. Nothing is
 *   changed before that.
 * - There is one event exactly when the state or the EDID differs from before. A client
 *   that asks at the event finds the state of the event and the new list number.
 * - Another EDID has the next list number. Without one, the kept result is the same one
 *   and differs in nothing but the state.
 * @return Whether there was an event.
 */
static bool
__Round(struct BcmDisplayDevice* device)
{
    struct BcmDisplayDetection* kept = device->Detection;
    struct BcmDisplayDetection* before = malloc(sizeof(*before));
    uint32_t                    writes = __WritingCalls();
    uint32_t                    reads = ModuleHostCount(HostHwReadHotplug, false, 0);
    uint32_t                    locks = ModuleHostLockCount();
    uint32_t                    lines = ModuleHostLinesUnderLock();
    uint32_t                    events = __Events();
    uint32_t                    round = device->Hotplug.Round;
    uint64_t                    now = __Clock();
    bool                        newEdid;
    bool                        changed;

    assert(before != NULL && kept != NULL);
    *before = *kept;
    g_before.Device = device;
    g_before.Kept = kept;
    g_before.State = kept->Hotplug.State;
    ModuleHostDuringLock(__AwaitSecondLock, NULL);
    ModuleHostDuringCall(HostOutputChanged, __ReadAtEvent, NULL);
    BcmDisplayHotplugRound(device, ModuleHostToken(), now);
    ModuleHostDuringLock(NULL, NULL);

    // The old result is freed when there is a new one, so only its copy is read.
    newEdid = device->Detection->ListNumber != before->ListNumber;
    changed = newEdid || device->Detection->Hotplug.State != before->Hotplug.State;
    if (newEdid) {
        assert(device->Detection->ListNumber == before->ListNumber + 1U);
        assert(device->Detection->BlockCount != before->BlockCount ||
               memcmp(device->Detection->Blocks, before->Blocks, before->BlockCount * EDID_BLOCK_BYTES) != 0);
    } else {
        assert(device->Detection == kept);
        before->Hotplug = kept->Hotplug;
        assert(memcmp(before, kept, sizeof(*before)) == 0);
    }
    free(before);

    assert(__Events() == events + (changed ? 1U : 0U));
    if (changed) {
        assert(ModuleHostCount(HostOutputChanged, true, (uint64_t)g_seen.State) >= 1U);
        assert(ModuleHostEvents(&(uint32_t) { 0 })[ModuleHostFindLast(HostOutputChanged)].Value == g_seen.State);
        assert(g_seen.State == BcmDisplayServiceMonitorState(device->Detection));
        assert(g_seen.ListNumber == device->Detection->ListNumber);
        assert(g_seen.ModeCount == device->Detection->ModeCount);
    }
    assert(device->Hotplug.Round == round + 1U && device->Hotplug.LastRoundAt == now);
    assert(ModuleHostCount(HostHwReadHotplug, false, 0) == reads + 1U && __WritingCalls() == writes);
    assert(ModuleHostLockCount() == locks + (changed ? 2U : 1U) && !ModuleHostLockHeld());
    assert(ModuleHostLockFaults() == 0U && ModuleHostWaitFaults() == 0U && ModuleHostLinesUnderLock() == lines);
    assert(MonitorHostFaults() == 0U && MonitorHostRefusals() == 0U && !MonitorHostBufferLeft());
    return changed;
}

// The cable moved: another state of the register, and the interrupt that belongs to it.
static void
__MoveCable(bool connected)
{
    ModuleHostSetHotplug(connected ? 1U : 0U);
    assert(ModuleHostDeliver(MODULE_HOST_HDMI_ID, connected ? __CONNECTED_ENTRY : __REMOVED_ENTRY));
    ModuleHostAdvanceClock(__SECOND_NS);
}

// Lets the next count transfers fail.
static void
__FailTransfers(uint32_t count)
{
    MonitorHostSetFault(__Transfers() + 1U, count, MonitorNack);
}

// Changes one byte of the EDID that the monitor has, and the checksum of its block.
static void
__ChangeByte(uint32_t blockCount, uint32_t offset)
{
    uint32_t checksum = (offset / EDID_BLOCK_BYTES + 1U) * EDID_BLOCK_BYTES - 1U;

    g_blocks[offset]++;
    g_blocks[checksum]--;
    MonitorHostSetBlocks(g_blocks, blockCount);
}

// Moves the clock to the second read, which must be a second after the last failure.
static void
__PassSecondWait(struct BcmDisplayDevice* device)
{
    assert(device->Hotplug.SecondRead == BcmDisplaySecondReadWaiting);
    assert(device->Hotplug.SecondReadAt == __Clock() + __SECOND_NS);
    ModuleHostAdvanceClock(__SECOND_NS);
}

static void
__TestSameMonitorAgain(void)
{
    struct BcmDisplayDevice device;
    uint32_t                lines;

    __SetUpRounds(&device, 2U);

    // A bounce that ends where it began: both interrupts are in one round.
    ModuleHostSetHotplug(0U);
    assert(ModuleHostDeliver(MODULE_HOST_HDMI_ID, __REMOVED_ENTRY));
    __MoveCable(true);
    lines = ModuleHostLogContains("");
    assert(!__Round(&device));
    assert(__Transfers() == 4U && ModuleHostLogContains("") == lines + 1U);
    assert(ModuleHostLogContains("hot plug round 2: 1 hpd-connected and 1 hpd-removed interrupts, monitor connected, "
                                 "was connected (hot plug register 0x00000001), 1000 ms after the last round") == 1U);

    // No interrupt and the same state: nothing is read and nothing is logged. Another
    // bit of the register is not another state.
    ModuleHostAdvanceClock(2U * __SECOND_NS);
    ModuleHostSetHotplug(0x11U);
    assert(!__Round(&device) && !__Round(&device));
    assert(__Transfers() == 4U && ModuleHostLogContains("") == lines + 1U);
    __TearDownRounds(&device);
}

static void
__TestRemovalAndReturn(void)
{
    struct BcmDisplayDevice device;
    uint32_t                lines;

    __SetUpRounds(&device, 2U);
    lines = ModuleHostLogContains("");

    // The list stays with its number, and the EDID is not read.
    __MoveCable(false);
    assert(__Round(&device) && g_seen.State == DisplayOutputDisconnected);
    __CheckEdidListOf(&device, 2U, 2U);
    assert(__Transfers() == 2U && ModuleHostLogContains("") == lines + 2U);
    assert(ModuleHostLogContains("mode list 2 stays, the clients are told: monitor not connected") == 1U);
    assert(ModuleHostLogContains("without an interrupt") == 0U);

    // Still gone, with an interrupt of each line and without one. Only an interrupt gets
    // a line.
    lines = ModuleHostLogContains("");
    __MoveCable(false);
    assert(!__Round(&device) && ModuleHostLogContains("") == lines + 1U);
    assert(ModuleHostDeliver(MODULE_HOST_HDMI_ID, __CONNECTED_ENTRY));
    assert(!__Round(&device) && ModuleHostLogContains("") == lines + 2U);
    assert(!__Round(&device) && ModuleHostLogContains("") == lines + 2U);

    // The same monitor. The state changes back, and the long log does not come again.
    __MoveCable(true);
    lines = ModuleHostLogContains("");
    assert(__Round(&device) && g_seen.State == DisplayOutputConnected);
    __CheckEdidListOf(&device, 2U, 2U);
    assert(__Transfers() == 4U && ModuleHostLogContains("") == lines + 2U);
    assert(ModuleHostLogContains("mode list 2 stays, the clients are told: monitor connected") == 1U);
    assert(__Events() == 2U);

    // Another one. One event tells of the state and the list.
    __MoveCable(false);
    assert(__Round(&device));
    __ChangeByte(2U, 12U);
    __MoveCable(true);
    assert(__Round(&device) && g_seen.State == DisplayOutputConnected);
    __CheckEdidListOf(&device, 2U, 3U);
    assert(__Events() == 4U);
    __TearDownRounds(&device);
}

// Every byte counts, in each block, and so does the number of blocks.
static void
__TestAnotherMonitor(void)
{
    static const uint32_t   offsets[] = { 8U, 17U, 126U + EDID_BLOCK_BYTES, 2U * EDID_BLOCK_BYTES + 100U };
    struct BcmDisplayDevice device;
    uint32_t                number = 2U;

    __SetUpRounds(&device, 3U);
    for (size_t i = 0; i < __COUNT(offsets); i++) {
        __ChangeByte(3U, offsets[i]);
        __MoveCable(true);
        assert(__Round(&device) && g_seen.State == DisplayOutputConnected);
        __CheckEdidListOf(&device, 3U, ++number);
        assert(memcmp(device.Detection->Blocks, g_blocks, 3U * EDID_BLOCK_BYTES) == 0);
        assert(!__Round(&device));
    }

    // Fewer blocks. The first one differs as well, as it has their number.
    __MakeBlocks(1U);
    MonitorHostSetBlocks(g_blocks, 1U);
    __MoveCable(true);
    assert(__Round(&device));
    __CheckEdidListOf(&device, 1U, ++number);
    assert(device.Detection->Signal == BcmDisplaySignalDvi && device.Detection->ModeCount == 1U);

    // An EDID whose modes the chip cannot show was read well, so there is no second
    // read. The fallback list is taken at once, and the EDID is known the next time.
    __SetTimings(&g_2160p60, NULL);
    __MoveCable(true);
    assert(__Round(&device));
    assert(device.Hotplug.SecondRead == BcmDisplaySecondReadNone);
    assert(device.Detection->List == BcmDisplayModeListFallback && device.Detection->BlockCount == 1U);
    __MoveCable(true);
    assert(!__Round(&device));
    __TearDownRounds(&device);
}

// The log of a new list: the line of the round, how the EDID was read with its bytes,
// the monitor, the modes, the kept list, and the list numbers at the end.
static void
__TestLogOfANewList(void)
{
    static const char* const order[] = {
        "bcm-display: hot plug round 2: 1 hpd-connected",
        "bcm-display: EDID through I2C controller 210, driver 211: 2 blocks arrived",
        "bcm-display: EDID block 0: good, 1 reads, 1 transfers",
        "bcm-display: EDID block 0, 0x70: ",
        "bcm-display: EDID block 1: good, 1 reads, 1 transfers",
        "bcm-display: EDID block 1, 0x70: ",
        "bcm-display: monitor \"TESTMON\", HDMI",
        "bcm-display: mode 0: 1920x1080",
        "bcm-display: mode 1: 1280x720",
        "bcm-display: keeping the mode list of the EDID, 2 of 2 modes",
        "bcm-display: mode list 3 takes the place of list 2, the clients are told: monitor connected"
    };
    struct BcmDisplayDevice device;
    int                     last = -1;

    __SetUpRounds(&device, 2U);
    __ChangeByte(2U, 12U);
    __MoveCable(true);
    assert(__Round(&device));
    for (size_t i = 0; i < __COUNT(order); i++) {
        int line = ModuleHostFindLine(order[i]);

        assert(line > last);
        last = line;
    }
    assert((uint32_t)last + 1U == ModuleHostLogContains(""));
    __TearDownRounds(&device);
}

/////////////////////////////////////////////////////////////////////////////
// A read that fails, and the second one.

static void
__TestSecondReadWorks(void)
{
    struct BcmDisplayDevice device;

    // The second read finds another monitor.
    __SetUpRounds(&device, 2U);
    __ChangeByte(2U, 12U);
    __FailTransfers(5U);
    __MoveCable(true);
    assert(!__Round(&device));
    assert(__Transfers() == 7U && ModuleHostLogContains("no usable EDID, it is read once more in 1000 ms") == 1U);
    __PassSecondWait(&device);
    assert(__Round(&device));
    __CheckEdidListOf(&device, 2U, 3U);
    assert(__Transfers() == 9U && device.Hotplug.SecondRead == BcmDisplaySecondReadNone);
    assert(ModuleHostLogContains("hot plug round 3: 0 hpd-connected and 0 hpd-removed interrupts, monitor connected, "
                                 "was connected (hot plug register 0x00000001), 1000 ms after the last round, "
                                 "the EDID is read once more") == 1U);
    assert(ModuleHostLogContains("without an interrupt") == 0U);

    // The one that was there. Nobody hears of the failure.
    __FailTransfers(5U);
    __MoveCable(true);
    assert(!__Round(&device));
    __PassSecondWait(&device);
    assert(!__Round(&device));
    assert(device.Hotplug.SecondRead == BcmDisplaySecondReadNone && __Events() == 1U);
    __TearDownRounds(&device);
}

static void
__TestSecondReadFails(void)
{
    struct BcmDisplayDevice device;

    __SetUpRounds(&device, 2U);
    assert(device.Detection->Signal == BcmDisplaySignalHdmi);
    __FailTransfers(__ALWAYS);
    __MoveCable(true);
    assert(!__Round(&device));

    // Too early: nothing is read, and the time stays.
    ModuleHostAdvanceClock(__SECOND_NS - 1U);
    assert(!__Round(&device));
    assert(__Transfers() == 7U && device.Hotplug.SecondRead == BcmDisplaySecondReadWaiting);
    ModuleHostAdvanceClock(1U);
    assert(__Round(&device) && g_seen.State == DisplayOutputConnected);
    assert(__Transfers() == 12U && device.Hotplug.SecondRead == BcmDisplaySecondReadNone);
    assert(device.Detection->List == BcmDisplayModeListFallback && device.Detection->ListNumber == 3U);
    assert(device.Detection->Signal == BcmDisplaySignalDvi && !device.Detection->VendorPacket);
    assert(device.Detection->BlockCount == 0U && device.Detection->ModeCount == 3U);
    assert(ModuleHostLogContains("keeping the fallback mode list, 3 modes: the monitor has no readable EDID") == 1U);

    // A monitor that never answers does not change the list again.
    __MoveCable(true);
    assert(!__Round(&device));
    __PassSecondWait(&device);
    assert(!__Round(&device));
    assert(device.Hotplug.SecondRead == BcmDisplaySecondReadNone && __Events() == 1U);
    __TearDownRounds(&device);
}

// The state is not told before the second read, as the list may change with it.
static void
__TestMonitorAppearsWithoutEdid(void)
{
    struct BcmDisplayDevice device;

    // The board started without a monitor, so the fallback list is there already. Only
    // the state changes, and the list keeps its number.
    __SetUpRounds(&device, 0U);
    __FailTransfers(10U);
    __MoveCable(true);
    assert(!__Round(&device) && device.Detection->Hotplug.State == BcmDisplayMonitorAbsent);
    __PassSecondWait(&device);
    assert(__Round(&device) && g_seen.State == DisplayOutputConnected);
    assert(device.Detection->ListNumber == 2U && device.Detection->BlockCount == 0U);

    // The first EDID of a monitor that counts as connected is a change.
    __MoveCable(true);
    assert(__Round(&device) && g_seen.State == DisplayOutputConnected);
    __CheckEdidListOf(&device, 1U, 3U);
    __TearDownRounds(&device);
}

static void
__TestInterruptDuringTheWait(void)
{
    struct BcmDisplayDevice device;

    // The round of the interrupt fails as well, and has its own second read. It comes
    // when the first wait has just ended, so only the interrupt makes the difference.
    __SetUpRounds(&device, 2U);
    __FailTransfers(__ALWAYS);
    __MoveCable(true);
    assert(!__Round(&device));
    __MoveCable(true);
    assert(!__Round(&device) && __Transfers() == 12U);
    __PassSecondWait(&device);
    assert(__Round(&device) && __Transfers() == 17U);
    assert(device.Detection->List == BcmDisplayModeListFallback);
    __TearDownRounds(&device);

    // The cable is pulled during the wait. There is nothing to read any more.
    __SetUpRounds(&device, 2U);
    __FailTransfers(__ALWAYS);
    __MoveCable(true);
    assert(!__Round(&device));
    __MoveCable(false);
    assert(__Round(&device) && g_seen.State == DisplayOutputDisconnected);
    assert(device.Hotplug.SecondRead == BcmDisplaySecondReadNone && __Transfers() == 7U);
    __CheckEdidListOf(&device, 2U, 2U);
    __TearDownRounds(&device);

    // The same with a monitor that nobody heard of: no event for it, and none for its end.
    __SetUpRounds(&device, 0U);
    __FailTransfers(__ALWAYS);
    __MoveCable(true);
    assert(!__Round(&device));
    __MoveCable(false);
    assert(!__Round(&device) && device.Hotplug.SecondRead == BcmDisplaySecondReadNone);
    assert(__Events() == 0U);
    __TearDownRounds(&device);
}

// The second counts from the end of the failed read. Without a clock it counts from the
// start of the round.
static void
__TestTimeOfTheSecondRead(void)
{
    struct BcmDisplayDevice device;
    uint64_t                start;

    __SetUpRounds(&device, 1U);
    __FailTransfers(__ALWAYS);
    MonitorHostSetTransferTime(__SECOND_NS / 2U);
    __MoveCable(true);
    start = __Clock();
    assert(!__Round(&device));
    assert(device.Hotplug.SecondReadAt == start + 7U * __SECOND_NS / 2U);

    // The clock is read by the round's caller in the test, once for the read, before
    // each of the 5 transfers, and last for the wait.
    MonitorHostSetTransferTime(0U);
    __MoveCable(true);
    start = __Clock();
    ModuleHostFailCall(HostGetTime, ModuleHostCount(HostGetTime, false, 0) + 8U, OS_EUNKNOWN);
    assert(!__Round(&device));
    assert(__Transfers() == 11U && device.Hotplug.SecondReadAt == start + __SECOND_NS);
    assert(ModuleHostLogContains("the wait for the second EDID read counts from the start of the round") == 1U);
    __TearDownRounds(&device);
}

// An EDID that arrives and cannot be parsed counts as one that was not read.
static void
__TestParseFails(void)
{
    struct BcmDisplayDevice device;

    __SetUpRounds(&device, 2U);
    __ChangeByte(2U, 12U);
    g_failParses = 1U;
    __MoveCable(true);
    assert(!__Round(&device));
    __PassSecondWait(&device);
    assert(__Round(&device));
    __CheckEdidListOf(&device, 2U, 3U);

    __ChangeByte(2U, 12U);
    g_failParses = 2U;
    __MoveCable(true);
    assert(!__Round(&device));
    __PassSecondWait(&device);
    assert(__Round(&device));
    assert(device.Detection->List == BcmDisplayModeListFallback && device.Detection->ListNumber == 4U);
    assert(ModuleHostLogContains("keeping the fallback mode list, 3 modes: the EDID could not be parsed") == 1U);
    assert(g_failParses == 0U);
    __TearDownRounds(&device);
}

/** How a read of the EDID ends. */
enum __ReadEnd {
    __ReadWorks = 0,
    __ReadNotAnswered,
    __ReadNotParsed,
    __ReadEnds
};

static void
__SetNextRead(enum __ReadEnd end)
{
    if (end == __ReadNotAnswered) {
        __FailTransfers(5U);
    }
    g_failParses = end == __ReadNotParsed ? 1U : 0U;
}

// The first look gets no usable EDID. The fallback list is kept at once, and the read
// is planned again. A good second read is a change, and another failure is none.
static void
__TestSecondReadOfTheStart(void)
{
    struct BcmDisplayDevice device;

    for (uint32_t first = __ReadNotAnswered; first < __ReadEnds; first++) {
        for (uint32_t second = __ReadWorks; second < __ReadEnds; second++) {
            uint32_t transfers;

            __SetUp(&device, 2U);
            __SetNextRead((enum __ReadEnd)first);
            __StartRounds(&device);
            __CheckFallback(&device);
            assert(device.Detection->Hotplug.State == BcmDisplayMonitorConnected);
            assert(device.Detection->BlockCount == 0U);
            assert(ModuleHostLogContains("no usable EDID, it is read once more in 1000 ms") == 1U);

            // Before its time nothing is read.
            transfers = __Transfers();
            assert(!__Round(&device) && __Transfers() == transfers);
            __PassSecondWait(&device);
            __SetNextRead((enum __ReadEnd)second);
            assert(__Round(&device) == (second == __ReadWorks));
            assert(__Transfers() == transfers + (second == __ReadNotAnswered ? 5U : 2U));
            if (second == __ReadWorks) {
                assert(g_seen.State == DisplayOutputConnected);
                __CheckEdidListOf(&device, 2U, 3U);
            } else {
                __CheckFallback(&device);
            }
            assert(ModuleHostLogContains("the EDID is read once more") == 1U);

            // There is no third read.
            assert(device.Hotplug.SecondRead == BcmDisplaySecondReadNone && g_failParses == 0U);
            ModuleHostAdvanceClock(2U * __SECOND_NS);
            transfers = __Transfers();
            assert(!__Round(&device) && __Transfers() == transfers);
            __TearDownRounds(&device);
        }
    }
}

static void
__TestWaitAfterTheStart(void)
{
    struct BcmDisplayDevice device;

    // The second counts from the end of the failed read.
    __SetUp(&device, 2U);
    __FailTransfers(__ALWAYS);
    MonitorHostSetTransferTime(__SECOND_NS / 2U);
    __StartRounds(&device);
    assert(device.Hotplug.SecondReadAt == 100U * __SECOND_NS + 7U * __SECOND_NS / 2U);

    // An interrupt during the wait starts a round with a second read of its own.
    MonitorHostSetTransferTime(0U);
    __MoveCable(true);
    assert(!__Round(&device) && __Transfers() == 10U);
    __PassSecondWait(&device);
    assert(!__Round(&device) && __Transfers() == 15U);
    __CheckFallback(&device);
    assert(device.Hotplug.SecondRead == BcmDisplaySecondReadNone);
    __TearDownRounds(&device);

    // The unload during the second read changes nothing.
    __SetUp(&device, 2U);
    __FailTransfers(5U);
    __StartRounds(&device);
    __PassSecondWait(&device);
    ModuleHostCancelDuring(HostI2cAwait, 6U);
    assert(!__Round(&device) && __Transfers() == 6U);
    __CheckFallback(&device);
    assert(device.Hotplug.SecondRead == BcmDisplaySecondReadNone);
    __TearDownRounds(&device);
}

// Only a monitor that gave no usable EDID is read again after the start.
static void
__TestStartWithoutSecondRead(void)
{
    struct BcmDisplayDevice device;

    for (uint32_t i = 0; i < 3U; i++) {
        __SetUp(&device, 1U);
        switch (i) {
            case 0U: ModuleHostSetHotplug(0U); break;
            case 1U: ModuleHostFailCall(HostHwReadHotplug, 1U, OS_ETIMEOUT); break;
            default: __SetTimings(&g_2160p60, NULL); break;
        }
        __StartRounds(&device);
        __CheckFallback(&device);
        assert(device.Hotplug.SecondRead == BcmDisplaySecondReadNone);
        assert(ModuleHostLogContains("read once more") == 0U);
        __TearDownRounds(&device);
    }
}

// Without memory nothing changes. The second read tries it once more.
static void
__TestNoMemory(void)
{
    struct BcmDisplayDevice device;

    // Each of the two allocations of a look fails.
    for (uint32_t i = 1; i <= 2U; i++) {
        __SetUpRounds(&device, 2U);
        __ChangeByte(2U, 12U);
        g_failAllocation = i;
        __MoveCable(true);
        assert(!__Round(&device) && __Transfers() == 2U);
        assert(ModuleHostLogContains("no memory to read the EDID, the kept mode list stays") == 1U);
        __PassSecondWait(&device);
        assert(__Round(&device));
        __CheckEdidListOf(&device, 2U, 3U);

        // Neither the first nor the second read has memory.
        __ChangeByte(2U, 12U);
        __MoveCable(true);
        g_failAllocation = i;
        assert(!__Round(&device));
        __PassSecondWait(&device);
        g_failAllocation = i;
        assert(!__Round(&device));
        assert(device.Hotplug.SecondRead == BcmDisplaySecondReadNone && g_failAllocation == 0U);
        __TearDownRounds(&device);

        __SetUp(&device, 2U);
        g_failAllocation = i;
        __Detect(&device);
        assert(device.Detection == NULL && __Transfers() == 0U);
        assert(ModuleHostLogContains("no memory for the monitor detection, no mode list is kept") == 1U);
        __TearDown(&device);
    }
}

/////////////////////////////////////////////////////////////////////////////
// The other states.

static void
__FailNextStateRead(void)
{
    ModuleHostFailCall(HostHwReadHotplug, ModuleHostCount(HostHwReadHotplug, false, 0) + 1U, OS_ETIMEOUT);
}

static void
__TestStateNotKnown(void)
{
    struct BcmDisplayDevice device;

    // The event comes once. The list stays with its number.
    __SetUpRounds(&device, 2U);
    __FailNextStateRead();
    assert(ModuleHostDeliver(MODULE_HOST_HDMI_ID, __REMOVED_ENTRY));
    ModuleHostAdvanceClock(__SECOND_NS);
    assert(__Round(&device) && g_seen.State == DisplayOutputUnknown);
    __CheckEdidListOf(&device, 2U, 2U);
    assert(ModuleHostLogContains("hot plug round 2: 0 hpd-connected and 1 hpd-removed interrupts, reading the state "
                                 "failed (") == 1U);
    assert(ModuleHostLogContains("the monitor was connected, 1000 ms after the last round") == 1U);
    assert(ModuleHostLogContains("mode list 2 stays, the clients are told: monitor not known") == 1U);
    __FailNextStateRead();
    assert(!__Round(&device) && ModuleHostLogContains("reading the state failed") == 1U);
    assert(__Transfers() == 2U);

    // It can be read again. The state after a failed read is no lost interrupt.
    ModuleHostAdvanceClock(2U * __SECOND_NS);
    assert(__Round(&device) && g_seen.State == DisplayOutputConnected);
    __CheckEdidListOf(&device, 2U, 2U);
    assert(__Transfers() == 4U);
    assert(ModuleHostLogContains("hot plug round 4: 0 hpd-connected and 0 hpd-removed interrupts, monitor connected, "
                                 "was not known (hot plug register 0x00000001), 2000 ms after the last round, "
                                 "the last round could not read it") == 1U);
    assert(ModuleHostLogContains("without an interrupt") == 0U);

    // During the wait for a second read the state ends the wait.
    __FailTransfers(__ALWAYS);
    __MoveCable(true);
    assert(!__Round(&device));
    __FailNextStateRead();
    assert(__Round(&device) && g_seen.State == DisplayOutputUnknown);
    assert(device.Hotplug.SecondRead == BcmDisplaySecondReadNone);
    __TearDownRounds(&device);
}

// A change that no interrupt told of, as the poll finds it.
static void
__TestChangeWithoutInterrupt(void)
{
    struct BcmDisplayDevice device;

    __SetUpRounds(&device, 2U);
    ModuleHostSetHotplug(0U);
    ModuleHostAdvanceClock(2U * __SECOND_NS);
    assert(__Round(&device));
    assert(ModuleHostLogContains("hot plug round 2: 0 hpd-connected and 0 hpd-removed interrupts, monitor not "
                                 "connected, was connected (hot plug register 0x00000000), 2000 ms after the last "
                                 "round, the state changed without an interrupt") == 1U);
    ModuleHostSetHotplug(1U);
    assert(__Round(&device) && __Transfers() == 4U);
    __TearDownRounds(&device);
}

// Runs a round on a device without a kept result, for which __Round is not made.
static void
__RoundWithoutResult(struct BcmDisplayDevice* device)
{
    BcmDisplayHotplugRound(device, ModuleHostToken(), __Clock());
    assert(ModuleHostLockFaults() == 0U && MonitorHostFaults() == 0U && !ModuleHostLockHeld());
}

// The first look had no memory. The clients have the fixed mode with number 1 and a
// state that is not known, until a monitor is read.
static void
__TestNothingKept(void)
{
    struct BcmDisplayDevice device;

    __SetUpRounds(&device, 2U);
    BcmDisplayDetectionFree(&device);
    ModuleHostSetHotplug(0U);
    __RoundWithoutResult(&device);
    assert(device.Detection == NULL && __Events() == 0U);
    assert(ModuleHostLogContains("monitor not connected, was connected") == 1U);

    __MoveCable(true);
    __RoundWithoutResult(&device);
    assert(__Events() == 1U && ModuleHostCount(HostOutputChanged, true, DisplayOutputConnected) == 1U);
    __CheckEdidListOf(&device, 2U, 2U);
    assert(ModuleHostLogContains("mode list 2 takes the place of list 1") == 1U);

    // The monitor was there all the time, and no interrupt comes.
    BcmDisplayDetectionFree(&device);
    __RoundWithoutResult(&device);
    __CheckEdidListOf(&device, 2U, 2U);
    assert(ModuleHostLogContains("the clients do not have this state yet") == 1U);
    __TearDownRounds(&device);
}

// The unload comes during the read. Nothing changes, whether the read ends well or not,
// and no second read is planned.
static void
__TestCancelledRound(void)
{
    struct BcmDisplayDevice device;

    for (uint32_t i = 0; i < 2U; i++) {
        __SetUpRounds(&device, 1U);
        __ChangeByte(1U, 12U);
        if (i == 0U) {
            __FailTransfers(__ALWAYS);
        }
        ModuleHostCancelDuring(HostI2cAwait, 2U);
        __MoveCable(true);
        assert(!__Round(&device) && __Transfers() == 2U);
        assert(device.Hotplug.SecondRead == BcmDisplaySecondReadNone);
        assert(ModuleHostLogContains("the module unloads, the EDID of this round is dropped") == 1U);
        __TearDownRounds(&device);
    }
}

// An event that display-common refuses is logged, and the result is kept all the same.
static void
__TestEventFails(void)
{
    struct BcmDisplayDevice device;

    __SetUpRounds(&device, 2U);
    ModuleHostFailCall(HostOutputChanged, 1U, OS_ENOENT);
    __MoveCable(false);
    assert(__Round(&device));
    assert(ModuleHostLogContains("telling the clients of the new monitor state failed") == 1U);
    ModuleHostFailCall(HostOutputChanged, 2U, OS_ENOENT);
    __ChangeByte(2U, 12U);
    __MoveCable(true);
    assert(__Round(&device));
    assert(ModuleHostLogContains("telling the clients of the new mode list failed") == 1U);
    __TearDownRounds(&device);
}

// The interrupt counts begin again with every round.
static void
__TestCountsOfARound(void)
{
    struct BcmDisplayDevice device;

    __SetUpRounds(&device, 2U);
    assert(device.Hotplug.Round == 1U && device.Hotplug.Last.State == BcmDisplayMonitorConnected);
    assert(device.Hotplug.Last.RawValue == 1U);
    for (uint32_t i = 0; i < 3U; i++) {
        assert(ModuleHostDeliver(MODULE_HOST_HDMI_ID, __CONNECTED_ENTRY));
    }
    assert(!__Round(&device));
    assert(ModuleHostLogContains("hot plug round 2: 3 hpd-connected and 0 hpd-removed interrupts") == 1U);
    __MoveCable(true);
    assert(!__Round(&device));
    assert(ModuleHostLogContains("hot plug round 3: 1 hpd-connected and 0 hpd-removed interrupts") == 1U);
    assert(ModuleHostDeliver(MODULE_HOST_HDMI_ID, __REMOVED_ENTRY));
    assert(!__Round(&device) && __Transfers() == 8U);
    assert(ModuleHostLogContains("hot plug round 4: 0 hpd-connected and 1 hpd-removed interrupts") == 1U);
    __TearDownRounds(&device);
}

int
main(void)
{
    __TestBlockCounts();
    __TestLogOfAMonitor();
    __TestFaults();
    __TestDamagedBytesAreLogged();
    __TestTimeOfALostAnswer();
    __TestTimeLimit();
    __TestConnections();
    __TestCallToNobodyIsSeen();
    __TestBufferAndClockFailures();
    __TestNoMonitor();
    __TestUnknownState();
    __TestLimits();
    __TestMonitorClock();
    __TestVendorPacket();
    __TestRealScreen();
    __TestResultIsReplaced();
    __TestCancelledJobKeepsNothing();
    __TestSameMonitorAgain();
    __TestRemovalAndReturn();
    __TestAnotherMonitor();
    __TestLogOfANewList();
    __TestSecondReadWorks();
    __TestSecondReadFails();
    __TestMonitorAppearsWithoutEdid();
    __TestInterruptDuringTheWait();
    __TestTimeOfTheSecondRead();
    __TestParseFails();
    __TestSecondReadOfTheStart();
    __TestWaitAfterTheStart();
    __TestStartWithoutSecondRead();
    __TestNoMemory();
    __TestStateNotKnown();
    __TestChangeWithoutInterrupt();
    __TestNothingKept();
    __TestCancelledRound();
    __TestEventFails();
    __TestCountsOfARound();
    printf("detect_test: PASSED\n");
    return 0;
}
