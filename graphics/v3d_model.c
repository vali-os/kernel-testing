/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * The register model of the V3D GPU and the host DeviceIoRead and
 * DeviceIoWrite that reach it. See v3d_model.h.
 */
#include "v3d_model.h"
#include "dma_host.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// How far the current address of an executor moves on each tick.
#define __TICK_BYTES 16U
// Reads of a busy bit before it clears, unless the test chooses.
#define __DEFAULT_BUSY_READS 2U
// MMU_DEBUG_INFO: bus width 35 and GPU width 32 on 4.2, bus width 36 and GPU
// width 33 on 7.1, so the fault address shift shows on one of them.
#define __DEBUG_INFO_42 ((5U << 8) | (2U << 4))
#define __DEBUG_INFO_71 ((6U << 8) | (3U << 4))

static struct V3dModel* g_model;

// Identity values of Mesa's drm-shim for V3D
// (librt/mesa/src/broadcom/drm-shim/v3d_noop.c).
static const uint32_t g_identity42[7] = {
    0x00000045, 0x000e1124, 0x00000100, 0x00000e00, 0x04443356, 0x81001422, 0x40078121
};
static const uint32_t g_identity71[7] = {
    0x00000045, 0x00081117, 0x00001900, 0x00000700, 0x07443356, 0x81001441, 0xc0078101
};

static const uint32_t*
__Identity(
    _In_ const struct V3dModel* model)
{
    return model->Gpu == V3dModelV71 ? g_identity71 : g_identity42;
}

/** @brief Power-on state of everything except the counters and controls. */
static void
__PowerOn(
    _InOut_ struct V3dModel* model)
{
    model->CoreStatus = 0;
    model->CoreMask = 0;
    model->HubStatus = 0;
    model->HubMask = 0;
    model->MmuConfig = 0;
    model->MmuFaults = 0;
    model->MmuCacheEnabled = false;
    model->TableBase = 0;
    model->IllegalAddress = 0;
    model->CacheBusy = 0;
    model->TlbBusy = 0;
    memset(&model->Binning, 0, offsetof(struct V3dModelThread, Starts));
    memset(&model->Render, 0, offsetof(struct V3dModelThread, Starts));
    model->OverflowAddress = 0;
    model->OverflowSize = 0;
    model->RenderUsesCurrent = false;
    model->FaultsLeft = 0;
    model->SmsPowerState = model->Gpu == V3dModelV71 ? MODEL_SMS_STATE_POWER_OFF : 0;
    model->SmsResetState = MODEL_SMS_STATE_IDLE;
    model->SmsReads = 0;
}

void
V3dModelInit(
    _InOut_ struct V3dModel* model)
{
    uint32_t i;

    assert(model->Gpu == V3dModelV42 || model->Gpu == V3dModelV71);
    for (i = 0; i < V3dModelBlockCount; i++) {
        model->Blocks[i].Id = i + 1;
        model->Blocks[i].Type = DeviceIoMemoryBased;
    }
    if (model->FlushBusyReads == 0) {
        model->FlushBusyReads = __DEFAULT_BUSY_READS;
    }
    if (model->SmsBusyReads == 0) {
        model->SmsBusyReads = __DEFAULT_BUSY_READS;
    }
    if (model->DebugInfo == 0) {
        model->DebugInfo = model->Gpu == V3dModelV71 ? __DEBUG_INFO_71 : __DEBUG_INFO_42;
    }
    __PowerOn(model);
    g_model = model;
}

void
V3dModelAddScript(
    _InOut_ struct V3dModel*             model,
    _In_    const struct V3dModelScript* script)
{
    assert(model->ScriptCount < V3D_MODEL_MAX_SCRIPTS);
    assert(script->BinningTicks != 0 && script->RenderTicks != 0);
    model->Scripts[model->ScriptCount++] = *script;
}

/** @brief Take the next script, or the default one. */
static struct V3dModelScript
__NextScript(
    _InOut_ struct V3dModel* model)
{
    struct V3dModelScript script = { .BinningTicks = 2, .RenderTicks = 2 };

    if (model->NextScript < model->ScriptCount) {
        script = model->Scripts[model->NextScript++];
    }
    return script;
}

static enum V3dModelBlock
__Block(
    _In_ const DeviceIo_t* ioSpace)
{
    uint32_t i;

    // A block is known by its ID, so a copy of the DeviceIo_t, such as the
    // one a module keeps in its own device record, reaches it too.
    assert(g_model != NULL);
    for (i = 0; i < V3dModelBlockCount; i++) {
        if (ioSpace->Id == g_model->Blocks[i].Id) {
            return (enum V3dModelBlock)i;
        }
    }
    assert(0 && "an I/O space the model does not have");
    return V3dModelHub;
}

uint32_t
V3dModelEntry(
    _In_    const struct V3dModel* model,
    _In_    uint32_t               address)
{
    uint64_t  table = (uint64_t)model->TableBase << MODEL_PAGE_SHIFT;
    uint32_t* entry;

    assert(model->TableBase != 0);
    entry = GraphicsDmaHostTranslate(table + (uint64_t)(address >> MODEL_PAGE_SHIFT) * sizeof(uint32_t),
        sizeof(uint32_t));
    assert(entry != NULL);
    return *entry;
}

uint8_t*
V3dModelTranslate(
    _In_    const struct V3dModel* model,
    _In_    uint32_t               address)
{
    uint32_t entry = V3dModelEntry(model, address);
    uint64_t bus;

    if ((entry & MODEL_PTE_VALID) == 0) {
        return NULL;
    }
    bus = ((uint64_t)(entry & MODEL_PTE_FRAME_MASK) << MODEL_PAGE_SHIFT) | (address & (MODEL_PAGE_SIZE - 1));
    return GraphicsDmaHostTranslate(bus, 1);
}

/** @brief A GPU write through the MMU. Raises a fault for a bad entry. */
static void
__GpuWrite(
    _InOut_ struct V3dModel* model,
    _In_    uint32_t         address,
    _In_    uint32_t         client)
{
    uint32_t entry = V3dModelEntry(model, address);
    uint32_t width = 30 + ((model->DebugInfo >> 4) & 0xF);
    uint8_t* byte;

    assert(model->MmuConfig & MODEL_MMU_CONTROL_ENABLE);
    if ((entry & MODEL_PTE_VALID) == 0 || (entry & MODEL_PTE_WRITEABLE) == 0) {
        model->MmuFaults |= (entry & MODEL_PTE_VALID) == 0 ?
            MODEL_MMU_CONTROL_PAGE_INVALID : MODEL_MMU_CONTROL_WRITE_VIOLATION;
        model->HubStatus |= (entry & MODEL_PTE_VALID) == 0 ?
            MODEL_HUB_INT_MMU_PAGE_INVALID : MODEL_HUB_INT_MMU_WRITE_VIOLATION;
        model->FaultClient = client << MODEL_MMU_FAULT_CLIENT_SHIFT;
        // The register holds the top 32 bits of a GPU address of width bits.
        model->FaultAddress = (uint32_t)((uint64_t)address >> (width - 32));
        // The access goes to the scratch page instead.
        assert(model->IllegalAddress & MODEL_MMU_ILLEGAL_ADDRESS_ENABLE);
        byte = GraphicsDmaHostTranslate(
            (uint64_t)(model->IllegalAddress & ~MODEL_MMU_ILLEGAL_ADDRESS_ENABLE) << MODEL_PAGE_SHIFT, 1);
        assert(byte != NULL);
        *byte = 0xEE;
        return;
    }
    byte = V3dModelTranslate(model, address);
    assert(byte != NULL);
    *byte = 0xEE;
}

/** @brief Start an executor on the list the library wrote. */
static void
__Start(
    _InOut_ struct V3dModel*       model,
    _InOut_ struct V3dModelThread* thread,
    _In_    uint32_t               ticks,
    _In_    enum V3dModelEnd       ending,
    _In_    enum V3dModelMotion    motion)
{
    // An executor that runs is not started a second time by the library.
    assert(thread->State == V3dModelThreadIdle);
    assert(model->MmuConfig & MODEL_MMU_CONTROL_ENABLE);
    thread->State = V3dModelThreadRunning;
    thread->Current = thread->Start;
    thread->Return = 0;
    thread->TicksLeft = ticks;
    thread->Ending = ending;
    thread->Motion = motion;
    thread->Starts++;
}

static void
__WriteCore(
    _InOut_ struct V3dModel* model,
    _In_    uint32_t         offset,
    _In_    uint32_t         value)
{
    switch (offset) {
        case MODEL_INT_CLEAR: model->CoreStatus &= ~value; break;
        case MODEL_INT_SET: model->CoreStatus |= value; break;
        case MODEL_INT_MASK_SET: model->CoreMask |= value; break;
        case MODEL_INT_MASK_CLEAR: model->CoreMask &= ~value; break;
        case MODEL_CLE_BINNING_START: model->Binning.Start = value; break;
        case MODEL_CLE_RENDER_START: model->Render.Start = value; break;
        case MODEL_CLE_BINNING_END:
            model->Binning.End = value;
            model->Current = __NextScript(model);
            model->RenderUsesCurrent = true;
            model->Binning.MemoryRequests = model->Current.OutOfMemory;
            __Start(model, &model->Binning, model->Current.BinningTicks, model->Current.BinningEnd,
                model->Current.Motion);
            model->FaultsLeft = model->Current.FaultRepeats;
            if (model->Current.FaultAddress != 0) {
                // The client number of the binner (PTB) is 1.
                __GpuWrite(model, model->Current.FaultAddress, 1);
            }
            break;
        case MODEL_CLE_RENDER_END:
            model->Render.End = value;
            // A job without binning has its own script.
            if (!model->RenderUsesCurrent) {
                model->Current = __NextScript(model);
            }
            model->RenderUsesCurrent = false;
            __Start(model, &model->Render, model->Current.RenderTicks, model->Current.RenderEnd,
                model->Current.Motion);
            break;
        case MODEL_PTB_OVERFLOW_ADDRESS: model->OverflowAddress = value; break;
        case MODEL_PTB_OVERFLOW_SIZE:
            model->OverflowSize = value;
            if (value != 0) {
                model->OverflowGiven++;
                if (model->Binning.State == V3dModelThreadWaitingForMemory) {
                    model->Binning.State = V3dModelThreadRunning;
                }
            }
            break;
        default: break;
    }
}

static void
__WriteHub(
    _InOut_ struct V3dModel* model,
    _In_    uint32_t         offset,
    _In_    uint32_t         value)
{
    switch (offset) {
        case MODEL_INT_CLEAR: model->HubStatus &= ~value; break;
        case MODEL_INT_SET: model->HubStatus |= value; break;
        case MODEL_INT_MASK_SET: model->HubMask |= value; break;
        case MODEL_INT_MASK_CLEAR: model->HubMask &= ~value; break;
        case MODEL_MMU_CACHE_CONTROL:
            model->MmuCacheEnabled = (value & MODEL_MMU_CACHE_ENABLE) != 0;
            if (value & MODEL_MMU_CACHE_FLUSH) {
                model->CacheBusy = model->FlushBusyReads;
                model->CacheFlushes++;
            }
            break;
        case MODEL_MMU_CONTROL:
            // The status bits clear when written as 1. TLB_CLEAR starts a
            // clear and is not kept.
            model->MmuFaults &= ~(value & MODEL_MMU_CONTROL_FAULTS);
            model->MmuConfig = value & ~(MODEL_MMU_CONTROL_FAULTS | MODEL_MMU_CONTROL_TLB_CLEAR |
                MODEL_MMU_CONTROL_TLB_CLEARING);
            if (value & MODEL_MMU_CONTROL_TLB_CLEAR) {
                model->TlbBusy = model->FlushBusyReads;
                model->TlbClears++;
            }
            break;
        case MODEL_MMU_TABLE_BASE: model->TableBase = value; break;
        case MODEL_MMU_ILLEGAL_ADDRESS: model->IllegalAddress = value; break;
        default: break;
    }
}

static void
__WriteSms(
    _InOut_ struct V3dModel* model,
    _In_    uint32_t         offset,
    _In_    uint32_t         value)
{
    assert(model->Gpu == V3dModelV71);
    if (offset == MODEL_SMS_POWER_CONTROL && (value & MODEL_SMS_CLEAR_POWER_OFF)) {
        model->SmsReads = model->SmsBusyReads;
    } else if (offset == MODEL_SMS_RESET_CONTROL && MODEL_SMS_STATE(value) == MODEL_SMS_RESET_REQUEST) {
        model->SmsResetState = MODEL_SMS_STATE_ISOLATING_FOR_RESET;
        model->SmsReads = model->SmsBusyReads;
    }
}

oserr_t
DeviceIoWrite(
    _In_ DeviceIo_t* ioSpace,
    _In_ size_t      offset,
    _In_ size_t      value,
    _In_ size_t      length)
{
    enum V3dModelBlock block = __Block(ioSpace);

    assert(length == sizeof(uint32_t));
    g_model->Accesses[block]++;
    if (g_model->FailWrites > 0 && g_model->FailWriteBlock == block && g_model->FailWriteOffset == offset) {
        g_model->FailWrites--;
        return OS_EDEVFAULT;
    }
    assert(g_model->WriteCount < V3D_MODEL_MAX_WRITES);
    g_model->Writes[g_model->WriteCount++] = (struct V3dModelWrite) {
        .Block = block, .Offset = (uint32_t)offset, .Value = (uint32_t)value
    };
    switch (block) {
        case V3dModelHub: __WriteHub(g_model, (uint32_t)offset, (uint32_t)value); break;
        case V3dModelCore: __WriteCore(g_model, (uint32_t)offset, (uint32_t)value); break;
        default: __WriteSms(g_model, (uint32_t)offset, (uint32_t)value); break;
    }
    return OS_EOK;
}

/** @brief Read a busy bit: set while reads are left, then clear. */
static bool
__Busy(
    _InOut_ uint32_t* readsLeft)
{
    if (g_model->MmuStuck) {
        return true;
    }
    if (*readsLeft == 0) {
        return false;
    }
    (*readsLeft)--;
    return true;
}

static uint32_t
__ReadHub(
    _InOut_ struct V3dModel* model,
    _In_    uint32_t         offset)
{
    // Nothing answers at the hub block of QEMU's raspi4b machine.
    if (model->NoGpu) {
        return 0;
    }
    switch (offset) {
        case MODEL_HUB_UIF_CONFIG: return __Identity(model)[0];
        case MODEL_HUB_IDENTITY1: return __Identity(model)[1];
        case MODEL_HUB_IDENTITY2: return __Identity(model)[2];
        case MODEL_HUB_IDENTITY3: return __Identity(model)[3];
        case MODEL_INT_STATUS: return model->HubStatus;
        case MODEL_INT_MASK_STATUS: return model->HubMask;
        case MODEL_MMU_CACHE_CONTROL:
            return (model->MmuCacheEnabled ? MODEL_MMU_CACHE_ENABLE : 0) |
                (__Busy(&model->CacheBusy) ? MODEL_MMU_CACHE_FLUSHING : 0);
        case MODEL_MMU_CONTROL:
            return model->MmuConfig | model->MmuFaults |
                (__Busy(&model->TlbBusy) ? MODEL_MMU_CONTROL_TLB_CLEARING : 0);
        case MODEL_MMU_TABLE_BASE: return model->TableBase;
        case MODEL_MMU_ILLEGAL_ADDRESS: return model->IllegalAddress;
        case MODEL_MMU_FAULT_CLIENT: return model->FaultClient;
        case MODEL_MMU_FAULT_ADDRESS: return model->FaultAddress;
        case MODEL_MMU_DEBUG_INFO: return model->DebugInfo;
        default: return 0;
    }
}

static uint32_t
__ReadCore(
    _InOut_ struct V3dModel* model,
    _In_    uint32_t         offset)
{
    switch (offset) {
        case MODEL_CORE_IDENTITY0: return __Identity(model)[4];
        case MODEL_CORE_IDENTITY1: return __Identity(model)[5];
        case MODEL_CORE_IDENTITY2: return __Identity(model)[6];
        case MODEL_INT_STATUS: return model->CoreStatus;
        case MODEL_INT_MASK_STATUS: return model->CoreMask;
        case MODEL_CLE_BINNING_CURRENT: return model->Binning.Current;
        case MODEL_CLE_RENDER_CURRENT: return model->Render.Current;
        case MODEL_CLE_BINNING_RETURN: return model->Binning.Return;
        case MODEL_CLE_RENDER_RETURN: return model->Render.Return;
        default: return 0;
    }
}

/** @brief Move an sms path to its next state when its reads run out. */
static uint32_t
__ReadSms(
    _InOut_ struct V3dModel* model,
    _In_    uint32_t         offset)
{
    bool moves = !model->SmsStuck && model->SmsReads > 0 && --model->SmsReads == 0;

    if (offset == MODEL_SMS_POWER_CONTROL) {
        if (moves && model->SmsPowerState == MODEL_SMS_STATE_POWER_OFF) {
            model->SmsPowerState = MODEL_SMS_STATE_IDLE;
        }
        return model->SmsPowerState;
    }
    if (moves && model->SmsResetState == MODEL_SMS_STATE_ISOLATING_FOR_RESET) {
        model->SmsResetState = MODEL_SMS_STATE_RESETTING;
        model->SmsReads = model->SmsBusyReads;
    } else if (moves && model->SmsResetState == MODEL_SMS_STATE_RESETTING) {
        // The reset path ends in the state that was asked for, which is not
        // idle. The library must look for "neither isolating nor resetting".
        model->SmsResetState = MODEL_SMS_RESET_REQUEST;
    }
    return model->SmsResetState;
}

size_t
DeviceIoRead(
    _In_ DeviceIo_t* ioSpace,
    _In_ size_t      offset,
    _In_ size_t      length)
{
    enum V3dModelBlock block = __Block(ioSpace);

    assert(length == sizeof(uint32_t));
    g_model->Reads[block]++;
    g_model->Accesses[block]++;
    switch (block) {
        case V3dModelHub: return __ReadHub(g_model, (uint32_t)offset);
        case V3dModelCore: return __ReadCore(g_model, (uint32_t)offset);
        default:
            assert(g_model->Gpu == V3dModelV71);
            return __ReadSms(g_model, (uint32_t)offset);
    }
}

/** @brief One tick of one executor. @return The bit it raises, or 0. */
static uint32_t
__TickThread(
    _InOut_ struct V3dModelThread* thread,
    _In_    uint32_t               doneBit)
{
    if (thread->State != V3dModelThreadRunning) {
        return 0;
    }
    if (thread->MemoryRequests > 0) {
        thread->MemoryRequests--;
        thread->State = V3dModelThreadWaitingForMemory;
        return MODEL_CORE_INT_OUT_OF_MEMORY;
    }
    if (thread->TicksLeft > 0) {
        thread->TicksLeft--;
        if (thread->Motion == V3dModelMovesReturnOnly) {
            thread->Return += __TICK_BYTES;
        } else if (thread->Motion == V3dModelMovesCurrentOnly) {
            thread->Current += __TICK_BYTES;
        } else {
            thread->Current += __TICK_BYTES;
            thread->Return = thread->Current;
        }
        return 0;
    }
    if (thread->Ending == V3dModelHangs) {
        thread->State = V3dModelThreadHung;
        return 0;
    }
    thread->State = V3dModelThreadIdle;
    thread->Current = thread->End;
    return doneBit;
}

void
V3dModelTick(
    _InOut_ struct V3dModel* model)
{
    if (model->FaultsLeft > 0 && model->Binning.State == V3dModelThreadRunning) {
        model->FaultsLeft--;
        __GpuWrite(model, model->Current.FaultAddress, 1);
    }
    model->CoreStatus |= __TickThread(&model->Binning, MODEL_CORE_INT_BINNING_DONE);
    model->CoreStatus |= __TickThread(&model->Render, MODEL_CORE_INT_RENDER_DONE);
}

void
V3dModelCollect(
    _InOut_ struct V3dModel* model,
    _Out_   uint32_t*        coreBitsOut,
    _Out_   uint32_t*        hubBitsOut)
{
    *coreBitsOut = model->CoreStatus;
    *hubBitsOut = model->HubStatus;
    model->CoreStatus = 0;
    model->HubStatus = 0;
}

bool
V3dModelLineRaised(
    _In_    const struct V3dModel* model)
{
    return (model->CoreStatus & ~model->CoreMask) != 0 || (model->HubStatus & ~model->HubMask) != 0;
}

oserr_t
V3dModelPowerCycle(
    _In_    void* context)
{
    struct V3dModel* model = context;

    model->PowerCycles++;
    model->ResetStateAtPowerCycle = model->SmsResetState;
    if (model->FailPowerCycles > 0) {
        model->FailPowerCycles--;
        return OS_EDEVFAULT;
    }
    __PowerOn(model);
    return OS_EOK;
}

uint32_t
V3dModelFindWrite(
    _In_    const struct V3dModel* model,
    _In_    uint32_t               from,
    _In_    enum V3dModelBlock     block,
    _In_    uint32_t               offset)
{
    uint32_t i;

    for (i = from; i < model->WriteCount; i++) {
        if (model->Writes[i].Block == block && model->Writes[i].Offset == offset) {
            return i;
        }
    }
    return model->WriteCount;
}

void
V3dModelExpectWrites(
    _In_    const struct V3dModel*      model,
    _In_    uint32_t                    from,
    _In_    const struct V3dModelWrite* expected,
    _In_    uint32_t                    count)
{
    static const char* const names[] = { "hub", "core", "sms" };
    uint32_t                 i;

    for (i = 0; i < count; i++) {
        const struct V3dModelWrite* actual;

        if (from + i >= model->WriteCount) {
            fprintf(stderr, "v3d model: write %u missing, expected %s 0x%x = 0x%x\n", i,
                names[expected[i].Block], expected[i].Offset, expected[i].Value);
            abort();
        }
        actual = &model->Writes[from + i];
        if (actual->Block != expected[i].Block || actual->Offset != expected[i].Offset ||
            actual->Value != expected[i].Value) {
            fprintf(stderr, "v3d model: write %u is %s 0x%x = 0x%x, expected %s 0x%x = 0x%x\n", i,
                names[actual->Block], actual->Offset, actual->Value,
                names[expected[i].Block], expected[i].Offset, expected[i].Value);
            abort();
        }
    }
    if (from + count != model->WriteCount) {
        fprintf(stderr, "v3d model: %u more writes than expected, the next is %s 0x%x = 0x%x\n",
            model->WriteCount - from - count, names[model->Writes[from + count].Block],
            model->Writes[from + count].Offset, model->Writes[from + count].Value);
        abort();
    }
}
