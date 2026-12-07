/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef __GRAPHICS_V3D_MODULE_HOST_H__
#define __GRAPHICS_V3D_MODULE_HOST_H__

/**
 * Host stand-ins for the DDK calls of the V3D module
 * (modules/graphics/v3d/module) that the register model (v3d_model.h) and
 * the host DMA model (dma_host.h) do not have: the device stages, the
 * register ranges and their mapping, DeviceReset, DMAOpen and DMAClose, and
 * the interrupt calls. They behave as deviced and libddk do for what the
 * module relies on:
 * - DevicePrepare on a prepared device changes nothing. DeviceStart needs
 *   an open DMA context, as deviced's core checks it, and answers
 *   OS_ECANCELLED without one. It also needs a prepared device. DeviceStop and DevicePrepare are refused with OS_EBUSY
 *   while a DMA context is open or an interrupt line is reserved, as
 *   deviced's stage request does (PlatformDeviceSetStage). IdleCheck turns
 *   that check off. No module test needs that. A DevicePrepare after a
 *   DeviceStop power cycles the register model.
 * - DeviceReset, as deviced's DmConsumerReset: refused with OS_EBUSY before
 *   DevicePrepare, no check of DMA or interrupt lines, and the register
 *   model power cycled on success. A reset that fails leaves the device
 *   resetting. Only another DeviceReset or DeviceStop is accepted then:
 *   DeviceStart answers OS_EBUSY, and DevicePrepare is a stop and a prepare
 *   with the stop's check. A later reset that succeeds returns the device
 *   to the stage it had before.
 * - DeviceGetResources lists the model's blocks, in the order hub, core0,
 *   sms, with the window sizes of the firmware trees.
 * - DMAOpen opens the host DMA model and keeps its fault controls. DMAClose
 *   answers OS_EBUSY while a buffer, a mapping or a device use is left.
 * - The interrupt calls record what the module sets up on each line, so a
 *   test can run the handler the way the kernel would (V3dModuleHostFire).
 * Every call is logged in order (Events), and any call can be made to fail
 * once (Fail).
 */
#include "v3d_model.h"
#include <ddk/devices/resources.h>
#include <ddk/interrupts/interrupt.h>

/** The calls the stand-ins log. */
enum V3dHostCall {
    V3dHostSetStage,
    V3dHostGetResources,
    V3dHostIoAcquire,
    V3dHostIoRelease,
    V3dHostDmaOpen,
    V3dHostDmaClose,
    V3dHostInterruptInitialize,
    V3dHostInterruptSelect,
    V3dHostInterruptAllocate,
    V3dHostInterruptSetDescriptor,
    V3dHostInterruptSetHandler,
    V3dHostInterruptAddIo,
    V3dHostInterruptAddMemory,
    V3dHostInterruptEnable,
    V3dHostInterruptDestroy,
    V3dHostDeviceReset,
    V3dHostCallKinds
};

/**
 * One logged call.
 * Call: Which call.
 * Value: The stage of V3dHostSetStage, the model block (enum V3dModelBlock)
 *        of the register calls and of V3dHostInterruptAddIo, the line of the
 *        other interrupt calls, and 0 otherwise.
 */
struct V3dHostEvent {
    enum V3dHostCall Call;
    uint32_t         Value;
};

/** How far an interrupt line is set up. */
enum V3dHostLineState {
    V3dHostLineUnused,
    V3dHostLineInitialized,
    V3dHostLineReserved,
    V3dHostLineEnabled
};

// Resources one line keeps, lines the stand-in keeps, logged calls, and
// failures that can wait at once.
#define V3D_HOST_LINE_IO     4U
#define V3D_HOST_LINES       2U
#define V3D_HOST_MAX_EVENTS  256U
#define V3D_HOST_FAULTS      4U

/**
 * One failure that waits for its call.
 * Call, At: The At-th call (counted from 1) of kind Call fails. 0 in At
 *           means the entry is used up.
 * Status: What that call returns.
 */
struct V3dHostFault {
    enum V3dHostCall Call;
    uint32_t         At;
    oserr_t          Status;
};

/**
 * What the module set up on one interrupt line.
 * Object: The module's interrupt object. Lines are found by it.
 * Source: The source index the module selected.
 * Descriptor, Handler: The event and the fast handler.
 * Io, IoCount: The I/O resources in the order they were added.
 * Memory, MemoryLength, MemoryCount: The memory resource, and how many were
 *                                    added.
 */
struct V3dHostLine {
    DeviceInterrupt_t*    Object;
    enum V3dHostLineState State;
    uint32_t              Source;
    int                   Descriptor;
    InterruptHandler_t    Handler;
    DeviceIo_t*           Io[V3D_HOST_LINE_IO];
    uint32_t              IoCount;
    uintptr_t             Memory;
    size_t                MemoryLength;
    uint32_t              MemoryCount;
};

/**
 * @brief Called at the start of every DeviceSetStage and DeviceReset, before
 *        the stand-in acts on it. A test uses it to run work while the module
 *        waits for deviced, as a request job would run on Vali.
 * @param call V3dHostSetStage or V3dHostDeviceReset.
 * @param stage The stage asked for, for V3dHostSetStage.
 * @param context StageHookContext.
 */
typedef void (*V3dHostStageHook)(
    _In_ enum V3dHostCall call,
    _In_ enum DeviceStage stage,
    _In_ void*            context);

/**
 * Where the device stands in the stand-in of deviced.
 * Resetting: A DeviceReset failed part way, and the GPU may be held in reset.
 */
enum V3dHostStage {
    V3dHostStopped,
    V3dHostPrepared,
    V3dHostStarted,
    V3dHostResetting
};

/**
 * The stand-ins' state. V3dModuleHostReset sets the defaults.
 * Model: The register model the blocks belong to.
 * Events, EventCount: Every call, in order.
 * Calls: Calls of each kind.
 * Faults: Failures that wait for their call.
 * Stage: Where the device stands. Prepares: Successful DevicePrepare calls.
 * IdleCheck: Refuse DeviceStop and DevicePrepare while DMA or an interrupt
 *            line is held, as deviced does. Set by default. DeviceReset has
 *            no such check.
 * StageBeforeReset: The stage a resetting device returns to.
 * Resets: Successful DeviceReset calls.
 * StageHook, StageHookContext: Called at the start of every DeviceSetStage
 *            and DeviceReset.
 * ResourceCount, WindowBytes, Types: The register ranges DeviceGetResources
 *            lists, with their window sizes and types (memory by default).
 * Mapped: Whether each block is mapped.
 * Dma: The open DMA context, or NULL. AddressLimit: The limit DMAOpen got.
 * CleanupContext: A failing DMAOpen still returns a context for cleanup.
 * Lines: The interrupt lines.
 * SignalStatus, Signals: What EventSignal answers, and its calls.
 */
struct V3dModuleHost {
    struct V3dModel*    Model;
    struct V3dHostEvent Events[V3D_HOST_MAX_EVENTS];
    uint32_t            EventCount;
    uint32_t            Calls[V3dHostCallKinds];
    struct V3dHostFault Faults[V3D_HOST_FAULTS];
    enum V3dHostStage   Stage;
    uint32_t            Prepares;
    bool                IdleCheck;
    enum V3dHostStage   StageBeforeReset;
    uint32_t            Resets;
    V3dHostStageHook    StageHook;
    void*               StageHookContext;
    uint32_t            ResourceCount;
    size_t              WindowBytes[V3dModelBlockCount];
    enum DeviceIoType   Types[V3dModelBlockCount];
    bool                Mapped[V3dModelBlockCount];
    struct DMAContext*  Dma;
    uint64_t            AddressLimit;
    bool                CleanupContext;
    struct V3dHostLine  Lines[V3D_HOST_LINES];
    oserr_t             SignalStatus;
    uint32_t            Signals;
};

extern struct V3dModuleHost g_v3dModuleHost;

/**
 * @brief Set the defaults: the resources of the firmware tree of the model's
 *        GPU, the idle check on, nothing logged and nothing failing.
 */
void
V3dModuleHostReset(
    _In_    struct V3dModel* model);

/**
 * @brief Make a call fail once with a status.
 * @param occurrence Which call of the kind fails, counted from 1 over all
 *                   calls since the reset.
 */
void
V3dModuleHostFailAt(
    _In_    enum V3dHostCall call,
    _In_    uint32_t         occurrence,
    _In_    oserr_t          status);

/** @brief Make the next call of a kind fail once with a status. */
void
V3dModuleHostFailNext(
    _In_    enum V3dHostCall call,
    _In_    oserr_t          status);

/**
 * @brief Run the fast handler of a line as the kernel would: with a resource
 *        table of what the module added, and a function table that reaches
 *        the register model. EventSignal answers SignalStatus.
 * @return What the handler returned.
 */
irqstatus_t
V3dModuleHostFire(
    _In_    uint32_t line);

/** @brief Whether a line is reserved or enabled. */
bool
V3dModuleHostLineHeld(
    _In_    uint32_t line);

/** @brief Position of the first logged call of a kind with a value, or EventCount. */
uint32_t
V3dModuleHostFind(
    _In_    enum V3dHostCall call,
    _In_    uint32_t         value);

/**
 * @brief Check that the calls from a position on are exactly these, in order.
 *        Aborts with a message naming the first difference.
 */
void
V3dModuleHostExpect(
    _In_    uint32_t                   from,
    _In_    const struct V3dHostEvent* expected,
    _In_    uint32_t                   count);

#endif
