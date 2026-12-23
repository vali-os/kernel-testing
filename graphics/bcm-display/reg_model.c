/**
 * Copyright 2026, Philip Meulengracht
 *
 * Simulated BCM2711/BCM2712 register banks and platform callbacks.
 */

#include "reg_model.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Returns the register windows of config in a fixed order, so a window fault
// can save, clear and restore their lengths.
static void
__ConfigWindows(
    struct BcmDisplayHwConfig*  config,
    struct BcmDisplayRegSpace** windowsOut)
{
    windowsOut[0] = &config->Scaler;
    windowsOut[1] = &config->PixelValve;
    windowsOut[2] = &config->Hdmi.Hdmi;
    windowsOut[3] = &config->Hdmi.Dvp;
    windowsOut[4] = &config->Hdmi.Phy;
    windowsOut[5] = &config->Hdmi.Rm;
    windowsOut[6] = &config->Hdmi.Packet;
    windowsOut[7] = &config->Hdmi.Csc;
    windowsOut[8] = &config->Hdmi.Hd;
}

// Counts an access for an armed window fault and starts the fault when the
// armed register was accessed the asked number of times.
static void
__CountAccess(
    struct TestRegBank* bank,
    uint32_t            offset)
{
    struct TestWindowFault*    fault = &bank->Model->Fault;
    struct BcmDisplayRegSpace* windows[9];

    if (fault->State != TestFaultArmed || fault->Bank != bank || fault->Offset != offset) {
        return;
    }
    fault->Seen++;
    if (fault->Seen < fault->Occurrence) {
        return;
    }
    __ConfigWindows(fault->Config, windows);
    for (uint32_t i = 0; i < 9U; i++) {
        fault->SavedLengths[i] = windows[i]->Length;
        windows[i]->Length = 0;
    }
    fault->State = TestFaultActive;
}

static uint32_t
__ReadBank(void* context, uint32_t offset)
{
    struct TestRegBank* bank = context;

    if ((offset & 3U) != 0 || offset + 4U > bank->SizeBytes) {
        bank->OutOfBounds = true;
        return 0U;
    }
    bank->ReadCount++;
    __CountAccess(bank, offset);
    return bank->Words[offset / 4U];
}

static void
__WriteBank(void* context, uint32_t offset, uint32_t value)
{
    struct TestRegBank* bank = context;

    if ((offset & 3U) != 0 || offset + 4U > bank->SizeBytes) {
        bank->OutOfBounds = true;
        return;
    }
    bank->WriteCount++;
    __CountAccess(bank, offset);
    bank->Words[offset / 4U] = value;
}

static uint32_t
__PacketConfigOffset(const struct TestRegModel* model)
{
    return model->Soc == BcmDisplaySoCBcm2712 ? 0x0C4U : 0x0BCU;
}

static void
__NoteWrite(struct TestRegBank* bank, uint32_t offset, uint32_t value)
{
    struct TestRegModel* model = bank->Model;

    if (model->WriteCount < TEST_MAX_WRITES) {
        model->Writes[model->WriteCount] = (struct TestWrite) { bank, offset, value };
    }
    model->WriteCount++;
}

static void
__WriteLogged(void* context, uint32_t offset, uint32_t value)
{
    __NoteWrite(context, offset, value);
    __WriteBank(context, offset, value);
}

static void
__WriteHdmi(void* context, uint32_t offset, uint32_t value)
{
    struct TestRegBank*  bank = context;
    struct TestRegModel* model = bank->Model;
    uint32_t             stopped;

    // A slot that is switched off sends on for a while.
    if (offset == __PacketConfigOffset(model)) {
        stopped = bank->Words[offset / 4U] & ~value & 0xFFFFU;
        if (stopped != 0 && model->PacketIdleReads != 0) {
            model->PacketSending |= stopped;
            model->PacketReadsLeft = model->PacketIdleReads;
        }
    }
    __WriteLogged(bank, offset, value);
}

static void
__WritePacket(void* context, uint32_t offset, uint32_t value)
{
    struct TestRegBank*  bank = context;
    struct TestRegModel* model = bank->Model;
    uint32_t             config = model->Hdmi.Words[__PacketConfigOffset(model) / 4U] & 0xFFFFU;
    uint32_t             sending = config | model->PacketSending | model->PacketSlotsStuck;

    if ((sending & (1U << (offset / BCM_DISPLAY_HDMI_PACKET_STRIDE))) != 0) {
        model->PacketWrittenWhileSending = true;
    }
    __WriteLogged(bank, offset, value);
}

static uint32_t
__ReadHdmi(void* context, uint32_t offset)
{
    struct TestRegBank*  bank = context;
    struct TestRegModel* model = bank->Model;
    uint32_t             val = __ReadBank(bank, offset);

    if (model->AutoReady) {
        // HDMI_ACTIVE (bit 1) shows the HDMI mode bit (bit 0) of the same
        // word: 0x0E0 on VC5 and 0x0E8 on VC6.
        if (offset == (model->Soc == BcmDisplaySoCBcm2712 ? 0x0E8U : 0x0E0U)) {
            val = (val & ~(1U << 1)) | ((val & 1U) << 1);
        }
        // Set FIFO RECENTER_DONE for both VC5 (0x074) and VC6 (0x07C).
        if (offset == 0x074U || offset == 0x07CU) {
            val |= (1U << 14);
        }
    }

    // RAM_PACKET_STATUS: 0x0C4 on VC5 with RAM_PACKET_CONFIG at 0x0BC, 0x0CC
    // on VC6 with RAM_PACKET_CONFIG at 0x0C4. The low 16 bits of both words
    // are the packet slots.
    if (offset == (model->Soc == BcmDisplaySoCBcm2712 ? 0x0CCU : 0x0C4U)) {
        if (model->AutoReady) {
            val = bank->Words[__PacketConfigOffset(model) / 4U] & 0xFFFFU;
        }
        val |= model->PacketSlotsStuck | model->PacketSending;
        if (model->PacketReadsLeft != 0 && --model->PacketReadsLeft == 0) {
            model->PacketSending = 0;
        }
    }
    return val;
}

static void
__WriteHd(void* context, uint32_t offset, uint32_t value)
{
    struct TestRegBank*  bank = context;
    struct TestRegModel* model = bank->Model;

    if (offset == 0x044U) {
        uint32_t previous = bank->Words[offset / 4U];
        if ((previous & (1U << 31)) != 0 && (value & (1U << 31)) == 0) {
            model->SawHdVidCtlEnableCleared = true;
        }
        if (model->HdVidCtlWriteCount < TEST_MAX_VID_CTL_WRITES) {
            model->HdVidCtlWrites[model->HdVidCtlWriteCount] = value;
        }
        model->HdVidCtlWriteCount++;
        // The bits that act once are not kept, so they read back as 0.
        value &= ~model->HdVidCtlPulseBits;
    }
    __WriteBank(bank, offset, value);
}

static void
__WritePv(void* context, uint32_t offset, uint32_t value)
{
    struct TestRegBank* bank = context;

    // On W1C PV_INTSTAT (0x28), clear the written bits.
    if (offset == 0x28U) {
        bank->WriteCount++;
        __CountAccess(bank, offset);
        bank->Words[offset / 4U] &= ~value;
        return;
    }
    // A stuck pixel valve keeps PV_VCONTROL_VIDEN (bit 0 at 0x04) set, so a
    // video stop times out.
    if (offset == 0x04U && bank->Model->PvVideoStuck) {
        value |= bank->Words[offset / 4U] & 1U;
    }
    __WriteBank(bank, offset, value);
}

static oserr_t
__SetMinClockRate(
    void*                  context,
    enum BcmDisplayClockId clock,
    uint64_t               hz,
    uint64_t*              actualHzOut)
{
    struct TestRegModel* model = context;

    if (model->FailClock) {
        return model->LastClockError != OS_EOK ? model->LastClockError : OS_EDEVFAULT;
    }
    if (model->ClockCallCount < TEST_MAX_CLOCK_CALLS) {
        model->ClockCalls[model->ClockCallCount].Clock = clock;
        model->ClockCalls[model->ClockCallCount].RequestedHz = hz;
    }
    model->ClockCallCount++;
    if (model->FailClockNumber != 0 && model->ClockCallCount == model->FailClockNumber) {
        return OS_ETIMEOUT;
    }
    if (model->MaxClockHz[clock] != 0 && hz > model->MaxClockHz[clock]) {
        return OS_EDEVFAULT;
    }
    *actualHzOut = hz + model->ClockExtraHz;
    return OS_EOK;
}

static oserr_t
__ResetHdmi(void* context)
{
    struct TestRegModel* model = context;

    if (model->FailReset) {
        return OS_EDEVFAULT;
    }
    model->ResetCount++;
    return OS_EOK;
}

static void
__DelayUs(void* context, uint32_t microseconds)
{
    struct TestRegModel* model = context;

    model->TotalDelayUs += microseconds;
}

static void
__Log(void* context, const char* line)
{
    struct TestRegModel*       model = context;
    struct TestWindowFault*    fault = &model->Fault;
    struct BcmDisplayRegSpace* windows[9];

    if (model->LogCount < TEST_MAX_LOG_LINES) {
        snprintf(model->LogLines[model->LogCount], TEST_LOG_LINE_BYTES, "%s", line);
        model->LogCount++;
    }

    // The first line after a window fault started is the line of the
    // failed step. Give the windows back for the stop that follows.
    if (fault->State == TestFaultActive) {
        __ConfigWindows(fault->Config, windows);
        for (uint32_t i = 0; i < 9U; i++) {
            windows[i]->Length = fault->SavedLengths[i];
        }
        fault->State = TestFaultDone;
    }
}

static void
__InitBank(struct TestRegModel* model, struct TestRegBank* bank, uint32_t sizeBytes)
{
    bank->Model = model;
    bank->Words = calloc(sizeBytes / 4U, sizeof(uint32_t));
    bank->SizeBytes = sizeBytes;
    bank->ReadCount = 0;
    bank->WriteCount = 0;
    bank->OutOfBounds = false;
}

const struct BcmDisplayOutputMode*
TestFixedMode(void)
{
    static struct BcmDisplayOutputMode mode;

    mode = (struct BcmDisplayOutputMode) {
        .Timing = *BcmDisplayFixedMode1080p60(),
        .Signal = BcmDisplaySignalHdmi,
        .VendorPacket = false
    };
    return &mode;
}

void
TestRegModelInit(struct TestRegModel* model, enum BcmDisplaySoC soc)
{
    memset(model, 0, sizeof(*model));
    model->Soc = soc;
    __InitBank(model, &model->Scaler, TEST_SCALER_BYTES);
    __InitBank(model, &model->Pv, TEST_PV_BYTES);
    __InitBank(model, &model->Hdmi, TEST_HDMI_BYTES);
    __InitBank(model, &model->Dvp, TEST_DVP_BYTES);
    __InitBank(model, &model->Phy, TEST_PHY_BYTES);
    __InitBank(model, &model->Rm, TEST_RM_BYTES);
    __InitBank(model, &model->Packet, TEST_PACKET_BYTES);
    __InitBank(model, &model->Csc, TEST_CSC_BYTES);
    __InitBank(model, &model->Hd, TEST_HD_BYTES);
    model->AutoReady = true;
}

void
TestRegModelDestroy(struct TestRegModel* model)
{
    free(model->Scaler.Words);
    free(model->Pv.Words);
    free(model->Hdmi.Words);
    free(model->Dvp.Words);
    free(model->Phy.Words);
    free(model->Rm.Words);
    free(model->Packet.Words);
    free(model->Csc.Words);
    free(model->Hd.Words);
    memset(model, 0, sizeof(*model));
}

void
TestRegModelFillConfig(struct TestRegModel* model, struct BcmDisplayHwConfig* config)
{
    *config = (struct BcmDisplayHwConfig) {
        .Scaler = { __ReadBank, __WriteBank, &model->Scaler, model->Scaler.SizeBytes },
        .PixelValve = { __ReadBank, __WritePv, &model->Pv, model->Pv.SizeBytes },
        .Hdmi = {
            .Hdmi = { __ReadHdmi, __WriteHdmi, &model->Hdmi, model->Hdmi.SizeBytes },
            .Dvp = { __ReadBank, __WriteBank, &model->Dvp, model->Dvp.SizeBytes },
            .Phy = { __ReadBank, __WriteLogged, &model->Phy, model->Phy.SizeBytes },
            .Rm = { __ReadBank, __WriteBank, &model->Rm, model->Rm.SizeBytes },
            .Packet = { __ReadBank, __WritePacket, &model->Packet, model->Packet.SizeBytes },
            .Csc = { __ReadBank, __WriteBank, &model->Csc, model->Csc.SizeBytes },
            .Hd = { __ReadBank, __WriteHd, &model->Hd, model->Hd.SizeBytes }
        },
        .Platform = {
            .SetMinClockRate = __SetMinClockRate,
            .ResetHdmi = __ResetHdmi,
            .DelayUs = __DelayUs,
            .Log = __Log,
            .Context = model
        }
    };
}

void
TestRegModelLatchBcm2711(struct TestRegModel* model, uint32_t channel)
{
    uint32_t listOff = (0x0020U + channel * 4U) / 4U;
    uint32_t lactOff = (0x0030U + channel * 4U) / 4U;

    model->Scaler.Words[lactOff] = model->Scaler.Words[listOff];
}

void
TestRegModelLatchBcm2712(struct TestRegModel* model, bool isD0, uint32_t channel)
{
    uint32_t lptrsBase = isD0 ? 0x0110U : 0x003CU;
    uint32_t dlBase = isD0 ? 0x011CU : 0x0048U;
    uint32_t stride = isD0 ? 0x0040U : 0x0020U;
    uint32_t lptrsOff = (lptrsBase + channel * stride) / 4U;
    uint32_t dlOff = (dlBase + channel * stride) / 4U;

    model->Scaler.Words[dlOff] = model->Scaler.Words[lptrsOff] & 0xFFFU;
}

bool
TestRegModelAnyOutOfBounds(const struct TestRegModel* model)
{
    return model->Scaler.OutOfBounds || model->Pv.OutOfBounds ||
           model->Hdmi.OutOfBounds || model->Dvp.OutOfBounds ||
           model->Phy.OutOfBounds || model->Rm.OutOfBounds ||
           model->Packet.OutOfBounds || model->Csc.OutOfBounds ||
           model->Hd.OutOfBounds;
}

void
TestRegModelArmFault(
    struct TestRegModel* model,
    struct BcmDisplayHw* hw,
    struct TestRegBank*  bank,
    uint32_t             offset,
    uint32_t             occurrence)
{
    model->Fault = (struct TestWindowFault) {
        .State = TestFaultArmed,
        .Bank = bank,
        .Offset = offset,
        .Occurrence = occurrence,
        .Seen = 0,
        .Config = &hw->Config
    };
}

bool
TestRegModelLogContains(const struct TestRegModel* model, const char* text)
{
    for (uint32_t i = 0; i < model->LogCount; i++) {
        if (strstr(model->LogLines[i], text) != NULL) {
            return true;
        }
    }
    return false;
}

void
TestRegModelPrintLog(const struct TestRegModel* model)
{
    for (uint32_t i = 0; i < model->LogCount; i++) {
        printf("  log: %s\n", model->LogLines[i]);
    }
}
