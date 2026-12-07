/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef __GRAPHICS_V3D_MODEL_H__
#define __GRAPHICS_V3D_MODEL_H__

/**
 * A register model of the V3D GPU behind DeviceIoRead and DeviceIoWrite, for
 * the host tests of the V3D hardware library. It is not a GPU: it runs no
 * command list. It models what the library sees of the hardware:
 * - The identity registers of V3D 4.2 and 7.1 (values of Mesa's drm-shim).
 * - The MMU: the cache flush and the TLB clear with their busy bits, which
 *   stay busy for FlushBusyReads reads, or for ever while MmuStuck is set.
 *   The page table is read back through the bus address the library wrote,
 *   with the host DMA model (dma_host.h). A GPU access through it raises
 *   the MMU fault bits, the sticky status and the fault registers.
 * - Both command list executors. Writing the end register starts one. It
 *   runs for the ticks its script says, moving its current address on each
 *   tick, then raises its done bit. The binner raises OUT_OF_MEMORY first, as
 *   often as the script says, and waits each time until the library writes a
 *   nonzero overflow size. A script can also make an executor hang, or make
 *   the binner touch a GPU address on its first tick.
 * - Interrupt status and masks of the hub and the core, with the
 *   acknowledge rule: INT_CLEAR clears the bits written as 1.
 * - On 7.1 the sms block: its power path leaves the power off state
 *   SmsBusyReads reads after the library asks, its reset path goes through
 *   isolating and resetting. SmsStuck keeps both where they are.
 * - The power cycle the module would run, with failures.
 *
 * The model records every register write in order (Writes), and counts the
 * reads and writes of each block, so tests can check sequences register by
 * register and see which blocks were touched. Time moves only with
 * V3dModelTick.
 */
#include <ddk/io.h>
#include "v3d_model_registers.h"

enum V3dModelBlock {
    V3dModelHub,
    V3dModelCore,
    V3dModelSms,
    V3dModelBlockCount
};

/** Which GPU the model is. */
enum V3dModelGpu {
    V3dModelV42 = 42,
    V3dModelV71 = 71
};

/** One register write of the library. */
struct V3dModelWrite {
    enum V3dModelBlock Block;
    uint32_t           Offset;
    uint32_t           Value;
};

/** How an executor ends. */
enum V3dModelEnd {
    // It raises its done bit after its ticks.
    V3dModelEndsNormally,
    // It stops moving after its ticks and raises nothing.
    V3dModelHangs
};

/** How an executor shows that it moves. */
enum V3dModelMotion {
    // The current address moves on each tick, and the return address with it.
    V3dModelMovesCurrent,
    // Only the return address moves, as in a list that keeps calling the
    // same sublist.
    V3dModelMovesReturnOnly,
    // Only the current address moves. The return address stays.
    V3dModelMovesCurrentOnly
};

/**
 * What the executors do for one job. Scripts are taken in order: a binning
 * start takes the next script, and a render start uses the script of the
 * binning before it, or takes the next one for a job without binning.
 * Without a script, both executors run 2 ticks and end normally.
 * BinningTicks, RenderTicks: Ticks each executor runs, at least 1.
 * OutOfMemory: How often the binner asks for overflow memory first.
 * BinningEnd, RenderEnd: How each executor ends.
 * FaultAddress: When nonzero, the binner writes this GPU address on its first
 *               tick, through the page table.
 * FaultRepeats: The binner writes FaultAddress again on this many later
 *               ticks, one write each tick.
 * Motion: How both executors move.
 */
struct V3dModelScript {
    uint32_t            BinningTicks;
    uint32_t            RenderTicks;
    uint32_t            OutOfMemory;
    enum V3dModelEnd    BinningEnd;
    enum V3dModelEnd    RenderEnd;
    uint32_t            FaultAddress;
    uint32_t            FaultRepeats;
    enum V3dModelMotion Motion;
};

/** State of one executor. */
enum V3dModelThreadState {
    V3dModelThreadIdle,
    V3dModelThreadRunning,
    // The binner asked for overflow memory and waits for it.
    V3dModelThreadWaitingForMemory,
    V3dModelThreadHung
};

/**
 * One executor.
 * Start, End: The list the library gave it.
 * Current, Return: The addresses the hang check reads.
 * TicksLeft: Ticks until it ends.
 * MemoryRequests: OUT_OF_MEMORY requests still to come.
 * Starts: How often it was started.
 */
struct V3dModelThread {
    enum V3dModelThreadState State;
    uint32_t                 Start;
    uint32_t                 End;
    uint32_t                 Current;
    uint32_t                 Return;
    uint32_t                 TicksLeft;
    uint32_t                 MemoryRequests;
    enum V3dModelEnd         Ending;
    enum V3dModelMotion      Motion;
    uint32_t                 Starts;
};

// Register writes the model keeps.
#define V3D_MODEL_MAX_WRITES 16384U
// Scripts the model holds at once.
#define V3D_MODEL_MAX_SCRIPTS 64U

/**
 * The model. Zero it, set Gpu, and call V3dModelInit.
 * Blocks: The DeviceIo_t of each block. Pass their addresses, or copies of
 *         them, to the library. A block is known by its Id.
 * CoreStatus, CoreMask, HubStatus, HubMask: Interrupt registers. A set mask
 *               bit is masked.
 * MmuConfig: The bits of MODEL_MMU_CONTROL the library wrote, without status.
 * MmuFaults: The sticky fault status bits.
 * MmuCacheEnabled: Whether MODEL_MMU_CACHE_ENABLE is set.
 * TableBase, IllegalAddress: MODEL_MMU_TABLE_BASE and MODEL_MMU_ILLEGAL_ADDRESS.
 * FaultClient, FaultAddress: The fault registers.
 * CacheBusy, TlbBusy: Reads left before each busy bit clears.
 * FlushBusyReads: Reads each busy bit stays set after its step starts.
 * MmuStuck: The busy bits never clear.
 * CacheFlushes, TlbClears: Steps started.
 * SmsPowerState, SmsResetState, SmsReads: The sms states, and the reads left
 *               before the next state change.
 * SmsBusyReads, SmsStuck: Controls of the sms block.
 * Binning, Render: The executors.
 * OverflowAddress, OverflowSize: The last values written to the binner.
 * OverflowGiven: Nonzero overflow sizes written.
 * Scripts, ScriptCount, NextScript: The scripts.
 * Current, RenderUsesCurrent: The script of the running job, and whether the
 *               next render start belongs to it.
 * FaultsLeft: Fault writes the binner still makes, one each tick.
 * Writes, WriteCount: Every register write, in order.
 * Reads, Accesses: Reads, and reads plus writes, of each block.
 * FailWriteBlock, FailWriteOffset, FailWrites: The next FailWrites writes
 *               to that register fail with OS_EDEVFAULT.
 * PowerCycles: Calls of V3dModelPowerCycle. FailPowerCycles: The next calls
 *               fail with OS_EDEVFAULT.
 * ResetStateAtPowerCycle: The state of the sms reset path at the last power
 *               cycle (7.1), so a test can see that the isolation had ended.
 * DebugInfo: The value of MMU_DEBUG_INFO. V3dModelInit sets a bus width of
 *               35 bits and a GPU width of 32 on 4.2, and 36 and 33 on 7.1,
 *               unless the test set a value before.
 * NoGpu: No GPU answers, as on QEMU's raspi4b machine: every hub read gives
 *               0. Reads and writes of core0 are still counted, so a test can
 *               see that nothing touched it.
 */
struct V3dModel {
    enum V3dModelGpu      Gpu;
    DeviceIo_t            Blocks[V3dModelBlockCount];
    uint32_t              CoreStatus;
    uint32_t              CoreMask;
    uint32_t              HubStatus;
    uint32_t              HubMask;
    uint32_t              MmuConfig;
    uint32_t              MmuFaults;
    bool                  MmuCacheEnabled;
    uint32_t              TableBase;
    uint32_t              IllegalAddress;
    uint32_t              FaultClient;
    uint32_t              FaultAddress;
    uint32_t              CacheBusy;
    uint32_t              TlbBusy;
    uint32_t              FlushBusyReads;
    bool                  MmuStuck;
    uint32_t              CacheFlushes;
    uint32_t              TlbClears;
    uint32_t              SmsPowerState;
    uint32_t              SmsResetState;
    uint32_t              SmsReads;
    uint32_t              SmsBusyReads;
    bool                  SmsStuck;
    struct V3dModelThread Binning;
    struct V3dModelThread Render;
    uint32_t              OverflowAddress;
    uint32_t              OverflowSize;
    uint32_t              OverflowGiven;
    struct V3dModelScript Scripts[V3D_MODEL_MAX_SCRIPTS];
    uint32_t              ScriptCount;
    uint32_t              NextScript;
    struct V3dModelScript Current;
    bool                  RenderUsesCurrent;
    uint32_t              FaultsLeft;
    struct V3dModelWrite  Writes[V3D_MODEL_MAX_WRITES];
    uint32_t              WriteCount;
    uint32_t              Reads[V3dModelBlockCount];
    uint32_t              Accesses[V3dModelBlockCount];
    enum V3dModelBlock    FailWriteBlock;
    uint32_t              FailWriteOffset;
    uint32_t              FailWrites;
    uint32_t              PowerCycles;
    uint32_t              FailPowerCycles;
    uint32_t              ResetStateAtPowerCycle;
    uint32_t              DebugInfo;
    bool                  NoGpu;
};

/**
 * @brief Make the model the one DeviceIoRead and DeviceIoWrite reach, with
 *        the state of a GPU that the module has just powered: interrupts
 *        unmasked, the MMU off, and on 7.1 the sms power path in power off.
 */
void
V3dModelInit(
    _InOut_ struct V3dModel* model);

/** @brief Append a script for a later job. */
void
V3dModelAddScript(
    _InOut_ struct V3dModel*             model,
    _In_    const struct V3dModelScript* script);

/** @brief Move both executors one tick. */
void
V3dModelTick(
    _InOut_ struct V3dModel* model);

/**
 * @brief Do what the module's interrupt handler does: read the status of the
 *        core and of the hub, acknowledge exactly those bits, and hand them
 *        back. Not recorded as writes of the library.
 */
void
V3dModelCollect(
    _InOut_ struct V3dModel* model,
    _Out_   uint32_t*        coreBitsOut,
    _Out_   uint32_t*        hubBitsOut);

/** @brief Whether an unmasked interrupt bit is raised in either block. */
bool
V3dModelLineRaised(
    _In_    const struct V3dModel* model);

/**
 * @brief The power cycle function of the module, for
 *        GraphicsV3dBackendSetup.PowerCycle. context is the model.
 */
oserr_t
V3dModelPowerCycle(
    _In_    void* context);

/**
 * @brief Read the page table entry of a GPU address, through the bus address
 *        the library programmed.
 */
uint32_t
V3dModelEntry(
    _In_    const struct V3dModel* model,
    _In_    uint32_t               address);

/**
 * @brief Translate a GPU address the way the GPU would and give a CPU pointer
 *        to the byte, or NULL when the entry is not valid. Raises no fault.
 */
uint8_t*
V3dModelTranslate(
    _In_    const struct V3dModel* model,
    _In_    uint32_t               address);

/**
 * @brief Find the next write to a register, at or after a position of the
 *        write log.
 * @return Its position, or WriteCount when there is none.
 */
uint32_t
V3dModelFindWrite(
    _In_    const struct V3dModel* model,
    _In_    uint32_t               from,
    _In_    enum V3dModelBlock     block,
    _In_    uint32_t               offset);

/**
 * @brief Check that the writes from a position on are exactly these, in
 *        order. Aborts with a message naming the first difference.
 */
void
V3dModelExpectWrites(
    _In_    const struct V3dModel*      model,
    _In_    uint32_t                    from,
    _In_    const struct V3dModelWrite* expected,
    _In_    uint32_t                    count);

#endif
