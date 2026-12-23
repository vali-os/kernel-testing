/**
 * Copyright 2026, Philip Meulengracht
 *
 * Simulated BCM2711/BCM2712 register banks and platform callbacks for
 * bcm-display host unit tests.
 */

#ifndef __BCM_DISPLAY_TEST_REG_MODEL_H__
#define __BCM_DISPLAY_TEST_REG_MODEL_H__

#include <bcm_display/hardware.h>
#include <stdbool.h>
#include <stdint.h>

#define TEST_SCALER_BYTES 0x20000U
#define TEST_PV_BYTES     0x100U
#define TEST_HDMI_BYTES   0x200U
#define TEST_DVP_BYTES    0x100U
#define TEST_PHY_BYTES    0x200U
#define TEST_RM_BYTES     0x40U
#define TEST_PACKET_BYTES 0x100U
#define TEST_CSC_BYTES    0x40U
#define TEST_HD_BYTES     0x80U

#define TEST_MAX_CLOCK_CALLS   16U
#define TEST_MAX_VID_CTL_WRITES 8U
#define TEST_MAX_LOG_LINES     64U
#define TEST_LOG_LINE_BYTES    200U
#define TEST_MAX_WRITES        512U
#define TEST_CLOCK_COUNT       3U

struct TestRegModel;

struct TestRegBank {
    struct TestRegModel* Model;
    uint32_t*            Words;
    uint32_t             SizeBytes;
    uint32_t             ReadCount;
    uint32_t             WriteCount;
    bool                 OutOfBounds;
};

/** One write to the HDMI, packet or PHY block, in the order they came. */
struct TestWrite {
    const struct TestRegBank* Bank;
    uint32_t                  Offset;
    uint32_t                  Value;
};

struct TestClockCall {
    enum BcmDisplayClockId Clock;
    uint64_t               RequestedHz;
};

/**
 * A window fault makes one step of the backend fail. Once the armed register
 * has been accessed Occurrence times, every register window of the backend
 * reports out of range, so the next access fails. The windows come back at
 * the next log line, which is the line of the failed step, so the stop that
 * follows a failed start can still reach the hardware.
 */
enum TestFaultState {
    TestFaultIdle = 0,
    TestFaultArmed,
    TestFaultActive,
    TestFaultDone
};

struct TestWindowFault {
    enum TestFaultState        State;
    struct TestRegBank*        Bank;
    uint32_t                   Offset;
    uint32_t                   Occurrence;
    uint32_t                   Seen;
    struct BcmDisplayHwConfig* Config;
    uint64_t                   SavedLengths[9];
};

struct TestRegModel {
    struct TestRegBank   Scaler;
    struct TestRegBank   Pv;
    struct TestRegBank   Hdmi;
    struct TestRegBank   Dvp;
    struct TestRegBank   Phy;
    struct TestRegBank   Rm;
    struct TestRegBank   Packet;
    struct TestRegBank   Csc;
    struct TestRegBank   Hd;

    struct TestClockCall ClockCalls[TEST_MAX_CLOCK_CALLS];
    uint32_t             ClockCallCount;
    uint32_t             ResetCount;
    uint64_t             TotalDelayUs;
    bool                 AutoReady;
    bool                 SawHdVidCtlEnableCleared;
    bool                 FailClock;
    bool                 FailReset;
    oserr_t              LastClockError;
    uint32_t             FailClockNumber;
    uint64_t             ClockExtraHz;

    // The highest rate the firmware grants for each clock, indexed by enum
    // BcmDisplayClockId, or 0 for no limit. A higher request is refused as the
    // firmware driver refuses it (modules/platform/rpi-firmware/clock.c).
    uint64_t             MaxClockHz[TEST_CLOCK_COUNT];
    bool                 PvVideoStuck;

    // The SoC whose register layout the model follows (TestRegModelInit).
    // The packet word and the packet status word of the HDMI block sit at
    // different offsets on the two SoCs. With AutoReady the status word
    // shows the slots the packet word switched on, so a wait for a packet
    // slot ends at once. PacketSlotsStuck has a bit for each slot that reads
    // as still sending, whatever the packet word says, so the wait for an
    // idle slot runs out. After PacketIdleReads reads of the status word a
    // slot that was switched off stops sending. PacketSending and
    // PacketReadsLeft keep track of that.
    // PacketWrittenWhileSending is set when the memory of a slot is written
    // while its packet is still sent, which the hardware does not allow.
    //
    // With AutoReady the HDMI active bit follows the HDMI mode bit.
    enum BcmDisplaySoC   Soc;
    uint32_t             PacketSlotsStuck;
    uint32_t             PacketIdleReads;
    uint32_t             PacketSending;
    uint32_t             PacketReadsLeft;
    bool                 PacketWrittenWhileSending;

    // The first TEST_MAX_WRITES writes to the HDMI, packet and PHY blocks.
    struct TestWrite     Writes[TEST_MAX_WRITES];
    uint32_t             WriteCount;

    // HD_VID_CTL (offset 0x44 of the HD block). HdVidCtlPulseBits holds the
    // bits that act once when written and read back as 0, as the colour
    // clear bit and the frame counter reset do on the BCM2711. With 0 the
    // word keeps every written bit. HdVidCtlWrites holds the first
    // TEST_MAX_VID_CTL_WRITES values written to the word, in order, and
    // HdVidCtlWriteCount counts every write.
    uint32_t             HdVidCtlPulseBits;
    uint32_t             HdVidCtlWrites[TEST_MAX_VID_CTL_WRITES];
    uint32_t             HdVidCtlWriteCount;

    struct TestWindowFault Fault;
    char                   LogLines[TEST_MAX_LOG_LINES][TEST_LOG_LINE_BYTES];
    uint32_t               LogCount;
};

/** The 1920x1080 mode the module uses, as an HDMI monitor without a vendor packet. */
const struct BcmDisplayOutputMode* TestFixedMode(void);

void TestRegModelInit(struct TestRegModel* model, enum BcmDisplaySoC soc);
void TestRegModelDestroy(struct TestRegModel* model);
void TestRegModelFillConfig(struct TestRegModel* model, struct BcmDisplayHwConfig* config);
void TestRegModelLatchBcm2711(struct TestRegModel* model, uint32_t channel);
void TestRegModelLatchBcm2712(struct TestRegModel* model, bool isD0, uint32_t channel);
bool TestRegModelAnyOutOfBounds(const struct TestRegModel* model);

/**
 * Arms a window fault on the backend hw (see struct TestWindowFault). bank is
 * one of the banks of model, offset the byte offset of the armed register.
 */
void TestRegModelArmFault(
    struct TestRegModel* model,
    struct BcmDisplayHw* hw,
    struct TestRegBank*  bank,
    uint32_t             offset,
    uint32_t             occurrence);

/** Returns true when a logged line contains text. */
bool TestRegModelLogContains(const struct TestRegModel* model, const char* text);

/** Prints every logged line to stdout. */
void TestRegModelPrintLog(const struct TestRegModel* model);

#endif //!__BCM_DISPLAY_TEST_REG_MODEL_H__
