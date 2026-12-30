"""Build the interrupt registration test on the sparse interrupt table and reject mutations of the
table, the groups, the bus handlers, the cleanup after a process ended, the message controllers
(their identities and their LateWrites value), the line controllers and their line numbers, the choice
of a table slot, the reclaim of retired entries, the capability checks of the interrupt system calls and the one-shot line
(docs/interrupt-oneshot-design.md): its dispatch, the acknowledge, the end of a hold and the
kernel's default handler."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
CORE_DIR = ROOT / "kernel/interrupts/core"
CORE_SOURCES = {
    "RESOURCES_SOURCE": ROOT / "kernel/interrupts/resources/resources.c",
    "CORE_TABLE_SOURCE": CORE_DIR / "table.c",
    "CORE_SELECT_SOURCE": CORE_DIR / "select.c",
    "CORE_ONESHOT_SOURCE": CORE_DIR / "oneshot.c",
    "CORE_LIFECYCLE_SOURCE": CORE_DIR / "lifecycle.c",
    "CORE_DISPATCH_SOURCE": CORE_DIR / "dispatch.c",
}
CORE_INTERNAL = CORE_DIR / "internal.h"
GROUP_DIR = ROOT / "kernel/interrupts/group"
GROUP_SOURCES = {
    "GROUP_SOURCE": GROUP_DIR / "group.c",
    "GROUP_BUS_SOURCE": GROUP_DIR / "bus.c",
    "GROUP_REAP_SOURCE": GROUP_DIR / "reap.c",
}
IC_DIR = ROOT / "kernel/interrupts/controller"
IC_SOURCES = {
    "CONTROLLER_LINE_SOURCE": IC_DIR / "line.c",
    "CONTROLLER_MESSAGE_SOURCE": IC_DIR / "message.c",
    "CONTROLLER_ROUTING_SOURCE": IC_DIR / "routing.c",
}
# 1280 is the Raspberry Pi table: GIC IDs, the Pi 4 messages and the cascade lines.
SIZES = (256, 1280, 2048, 10240)
MUTATION_SIZE = 10240

# Mutations of the one-shot line in interrupts.c (docs/interrupt-oneshot-design.md,
# K2 to K5 and K14). Each breaks one rule that interrupt_oneshot_test.inc checks.
ONESHOT_MUTATIONS = (
    ("one-shot: unmask before the slot is idle",
     "    atomic_store(&slot->HoldState, __HOLD_IDLE);\n    InterruptControllerUnmaskLine(&entry->Routing);\n"
     "    SpinlockReleaseIrq(&g_interruptTableLock);",
     "    InterruptControllerUnmaskLine(&entry->Routing);\n    atomic_store(&slot->HoldState, __HOLD_IDLE);\n"
     "    SpinlockReleaseIrq(&g_interruptTableLock);"),
    ("one-shot: acknowledge does not wait for a running dispatch",
     "    state = InterruptWaitForDispatch(slot);\n    if (LOWORD(state) != __HoldHeld",
     "    state = atomic_load(&slot->HoldState);\n    if (LOWORD(state) != __HoldHeld"),
    ("one-shot: enable and disable do not wait for a running dispatch",
     "        state = InterruptWaitForDispatch(slot);\n    } while",
     "        state = atomic_load(&slot->HoldState);\n    } while"),
    ("one-shot: enable and disable run beside the dispatch",
     "    holdState = InterruptBeginHoldChange(slot);\n",
     "    holdState = atomic_load(&slot->HoldState);\n"),
    ("one-shot: no end of hold on disable", "    if (status != OS_EOK || !heldByEntry) {", "    if (1) {"),
    ("one-shot: a failed disable ends the hold", "    if (status != OS_EOK || !heldByEntry) {",
     "    if (!heldByEntry) {"),
    ("one-shot: unmask after the last disable",
     "    if (slot->EnabledCount != 0) {\n        InterruptControllerUnmaskLine(&entry->Routing);\n    }\n}",
     "    InterruptControllerUnmaskLine(&entry->Routing);\n}"),
    ("one-shot: mask after the handlers",
     "    InterruptControllerMaskLine(&first->Routing);\n    holder = InterruptRunHandlers(first);",
     "    holder = InterruptRunHandlers(first);\n    InterruptControllerMaskLine(&first->Routing);"),
    ("one-shot: a held slot runs handlers",
     "    if (!atomic_compare_exchange_strong(&slot->HoldState, &idle, __HOLD_RUNNING)) {\n"
     "        return;\n    }",
     "    atomic_store(&slot->HoldState, __HOLD_RUNNING);"),
    ("one-shot: a delivery nobody handled leaves the line masked",
     "    if (slot->EnabledCount != 0) {\n        InterruptControllerUnmaskLine(&first->Routing);\n    }\n", ""),
    ("one-shot: a delivery on a switched off line unmasks it",
     "    if (slot->EnabledCount != 0) {\n        InterruptControllerUnmaskLine(&first->Routing);",
     "    if (1) {\n        InterruptControllerUnmaskLine(&first->Routing);"),
    ("one-shot: the hold records no holder",
     "        atomic_store(&slot->HoldState, __HOLD_STATE(__HoldHeld, holder->Id));",
     "        atomic_store(&slot->HoldState, __HOLD_STATE(__HoldHeld, 0));"),
    ("one-shot: dispatch never takes the one-shot path",
     "    if (entry != NULL && atomic_load(&slot->OneShot)) {", "    if (0) {"),
    ("one-shot: a mismatch of the users is accepted",
     "    if (slot->Penalty > 0 && atomic_load(&slot->OneShot) != !!(flags & INTERRUPT_ONESHOT)) {",
     "    if (0) {"),
    ("one-shot: the first reservation does not decide",
     "        atomic_store(&slot->OneShot, !!(flags & INTERRUPT_ONESHOT));\n", ""),
    ("one-shot: the choice outlives the last reservation",
     "        atomic_store(&tableEntry->OneShot, 0);\n", ""),
    ("one-shot: the arch check is skipped",
     "    if (flags & INTERRUPT_ONESHOT) {\n        status = InterruptCheckOneShotLine(&entry->Routing, flags);",
     "    if (0) {\n        status = InterruptCheckOneShotLine(&entry->Routing, flags);"),
    ("one-shot: kernel reservations accepted",
     "    if (flags & INTERRUPT_KERNEL) {\n        WARNING(\"InterruptCheckOneShotLine", "    if (0) {\n        WARNING(\"InterruptCheckOneShotLine"),
    ("one-shot: acknowledge skips the owner check",
     "    if ((entry->Flags & INTERRUPT_KERNEL) || entry->Owner != InterruptCurrentOwner()) {", "    if (0) {"),
    ("one-shot: acknowledge of a released reservation fails",
     "        TRACE(\"InterruptEndHold: id %u is gone, nothing is held\", id);\n        return OS_EOK;",
     "        TRACE(\"InterruptEndHold: id %u is gone, nothing is held\", id);\n        return OS_ENOENT;"),
    ("one-shot: acknowledge with nothing held fails",
     "        TRACE(\"InterruptEndHold: id %u holds nothing\", id);\n        return OS_EOK;",
     "        TRACE(\"InterruptEndHold: id %u holds nothing\", id);\n        return OS_ENOENT;"),
    ("one-shot: acknowledge ends the hold of another reservation",
     "    if (LOWORD(state) != __HoldHeld || HIWORD(state) != HIWORD(entry->Id)) {",
     "    if (LOWORD(state) != __HoldHeld) {"),
    ("default handler accepted without the one-shot flag",
     "    if ((entry->Flags & INTERRUPT_KERNEL) || !(entry->Flags & INTERRUPT_ONESHOT)) {",
     "    if (entry->Flags & INTERRUPT_KERNEL) {"),
    ("default handler accepted without the exclusive flag",
     "    if (!(entry->Flags & INTERRUPT_EXCLUSIVE)) {\n        WARNING(\"InterruptBind: id %u has no handler",
     "    if (0) {\n        WARNING(\"InterruptBind: id %u has no handler"),
    ("default handler accepted without an event",
     "    if (resources->HandleResource == UUID_INVALID) {\n        WARNING(\"InterruptBind: id %u has no handler",
     "    if (0) {\n        WARNING(\"InterruptBind: id %u has no handler"),
    ("default handler accepted with an I/O resource",
     "        if (resources->IoResources[i] != NULL) {\n            WARNING(\"InterruptBind: id %u has no handler",
     "        if (0) {\n            WARNING(\"InterruptBind: id %u has no handler"),
    ("default handler accepted with a memory resource",
     "resources->MemoryResources[i].Length != 0 ||", "0 ||"),
    ("default handler takes no event reference",
     "    status = AcquireHandleReference(resources->HandleResource, HandleTypeUserEvent, NULL);\n"
     "    if (status != OS_EOK) {\n        WARNING(\"InterruptBind: id %u can't use event",
     "    status = OS_EOK;\n    if (status != OS_EOK) {\n        WARNING(\"InterruptBind: id %u can't use event"),
    ("default handler signals nothing",
     "    status = table->EventSignal(resources->HandleResource);\n", "    status = OS_EOK;\n"),
    ("default handler answers not handled",
     "    TRACE(\"InterruptDefaultHandler: event %u signalled\", resources->HandleResource);\n"
     "    return IRQSTATUS_HANDLED;",
     "    TRACE(\"InterruptDefaultHandler: event %u signalled\", resources->HandleResource);\n"
     "    return IRQSTATUS_NOT_HANDLED;"),
    ("default handler's code window unmapped", "    if (entry->HandlerKind == InterruptHandlerDefault) {",
     "    if (0) {"),
    ("handler kind not recorded", "    entry->HandlerKind = handlerKind;\n", ""),
    ("handler kind kept after the unbind",
     "    entry->HandlerKind = InterruptHandlerDriver;\n    \n    // The group keeps", "    // The group keeps"),
)

# Mutations of what dispatch calls for an entry (__SetDispatchHandler).
DISPATCH_MUTATIONS = (
    ("a kernel handler gets the resource table",
     "        __SetDispatchHandler(entry, resources->Handler, entry->Context);",
     "        __SetDispatchHandler(entry, resources->Handler, &entry->KernelResources);"),
    ("a driver's handler gets the context of the descriptor",
     "        __SetDispatchHandler(entry, mapped.Handler, &entry->KernelResources);",
     "        __SetDispatchHandler(entry, mapped.Handler, entry->Context);"),
    ("a driver's handler gets the table on the stack of the bind",
     "        __SetDispatchHandler(entry, mapped.Handler, &entry->KernelResources);",
     "        __SetDispatchHandler(entry, mapped.Handler, &mapped);"),
    ("dispatch calls a driver's handler at its own address",
     "        __SetDispatchHandler(entry, mapped.Handler, &entry->KernelResources);",
     "        __SetDispatchHandler(entry, resources->Handler != NULL ? resources->Handler : mapped.Handler, &entry->KernelResources);"),
    ("unbind leaves the handler for dispatch",
     "    __SynchronizeInterrupts();\n    __SetDispatchHandler(entry, NULL, NULL);\n    if", "    __SynchronizeInterrupts();\n    if"),
    ("unbind clears the handler before running walks are over",
     "    __SynchronizeInterrupts();\n    __SetDispatchHandler(entry, NULL, NULL);\n    if",
     "    __SetDispatchHandler(entry, NULL, NULL);\n    __SynchronizeInterrupts();\n    if"),
    ("unbind clears the handler after the cleanup",
     "    __SetDispatchHandler(entry, NULL, NULL);\n    if (entry->BindingState != InterruptBindingUnbound) {",
     "    if (entry->BindingState == InterruptBindingUnbound) {\n        __SetDispatchHandler(entry, NULL, NULL);\n    }\n"
     "    if (entry->BindingState != InterruptBindingUnbound) {"),
    ("release leaves the handler for dispatch",
     "        __SetDispatchHandler(entry, NULL, NULL);\n        entry->BindingState = InterruptBindingCleanupPending;\n",
     "        entry->BindingState = InterruptBindingCleanupPending;\n"),
    ("an interrupt without a reservation gets no EOI", "    ArchInterruptAcknowledge(tableIndex);",
     "    InterruptTableEntry_t* slot = sparse_array_lookup(&g_interruptTable, tableIndex);\n"
     "    if (slot != NULL && atomic_load(&slot->Descriptor) != NULL) {\n        ArchInterruptAcknowledge(tableIndex);\n    }"),
)

# Mutations of select.c: the choice of the table slot for a line of a list and for
# a software interrupt (interrupt_select_test.inc).
SELECT_MUTATIONS = (
    ("select: the last of equal slots picked", "penalty < bestPenalty;", "penalty <= bestPenalty;"),
    ("select: the busiest slot picked", "penalty < bestPenalty;", "penalty > bestPenalty;"),
    ("select: a reserved slot picked", "    if (penalty == INTERRUPT_NONE) {\n        return 0;", "    if (0) {\n        return 0;"),
    ("select: software range counted from 0", "            bestIndex = (int)(firstIndex + i);", "            bestIndex = (int)i;"),
    ("select: last software interrupt not offered", "    for (i = 0; i < count; i++) {", "    for (i = 0; i < count - 1; i++) {"),
    ("select: no warning when every software interrupt is taken", "    if (bestIndex == INTERRUPT_NONE) {", "    if (0) {"),
    ("select: no free software interrupt answered as out of memory",
     "        if (selected.Line == INTERRUPT_NONE) {\n            return OS_EBUSY;",
     "        if (selected.Line == INTERRUPT_NONE) {\n            return OS_EOOM;"),
    ("select: software interrupt with a list accepted",
     "    if (flags & INTERRUPT_VECTOR) {\n        WARNING(\"InterruptSelectRoute", "    if (0) {\n        WARNING(\"InterruptSelectRoute"),
    ("select: fixed software index ignored", "    if (selected.Line == INTERRUPT_NONE) {\n        selected.Line =",
     "    if (1) {\n        selected.Line ="),
    ("select: software index written to the caller", "    return InterruptControllerResolve(&selected, flags, resource);",
     "    ((InterruptDescriptor_t*)descriptor)->Line = selected.Line;\n"
     "    return InterruptControllerResolve(&selected, flags, resource);"),
    ("select: last line of a full list not offered", "    for (i = 0; i < INTERRUPT_MAXVECTORS; i++) {",
     "    for (i = 0; i < INTERRUPT_MAXVECTORS - 1; i++) {"),
    ("select: lines after the end of the list offered",
     "        if (descriptor->Vectors[i] == INTERRUPT_NONE) {\n            break;\n        }\n", ""),
    ("select: load compared before the line is routed", "InterruptGetPenalty(route.TableIndex);",
     "InterruptGetPenalty(route.TableIndex - candidate.Line + descriptor->Vectors[i]);"),
    ("select: a line that can't be used ends the list", "descriptor->Vectors[i], status);\n            continue;",
     "descriptor->Vectors[i], status);\n            break;"),
    ("select: a line that is not picked keeps its resolve", "            __DropCandidate(&route);\n", ""),
    ("select: a line that loses later keeps its resolve", "            __DropCandidate(resource);\n", ""),
    ("select: the caller does not get the picked line", "    descriptor->Line = resource->Line;\n", ""),
    ("select: the caller does not get the flags of the picked line", "    descriptor->AcpiConform = resource->AcpiConform;\n", ""),
    ("select: no usable line answered as a bad line", "can be reserved\", i);\n        return OS_EBUSY;",
     "can be reserved\", i);\n        return OS_EINVALPARAMS;"),
    ("select: message accepted", "    if (flags & INTERRUPT_MSI) {", "    if (0) {"),
    ("select: a list taken as one line", "    if (flags & INTERRUPT_VECTOR) {\n        return __SelectCandidate",
     "    if (0) {\n        return __SelectCandidate"),
    ("select: a software interrupt taken as a line", "    if (flags & INTERRUPT_SOFT) {\n        return __SelectSoftwareInterrupt",
     "    if (0) {\n        return __SelectSoftwareInterrupt"),
)

# Each mutation breaks one rule of the interrupt table. The test is built
# with the generic AArch64 table size (10240), where leaves past the first
# are allocated, and must fail.
MUTATIONS = (
    ("reserve looks up instead of reserving",
     "    status = InterruptReserveTableEntry(index, &slot);\n    if (status != OS_EOK) {\n        goto rollback;\n    }\n",
     "    slot = sparse_array_lookup(&g_interruptTable, index);\n    status = OS_EOK;\n"),
    ("reserve after the table lock is taken",
     "    status = InterruptReserveTableEntry(index, &slot);\n    if (status != OS_EOK) {\n        goto rollback;\n    }\n",
     ""),
    ("penalty increase looks up instead of reserving",
     "        WARNING(\"InterruptIncreasePenalty: invalid table index %d\", tableIndex);\n        return OS_EINVALPARAMS;\n    }\n\n"
     "    status = InterruptReserveTableEntry((uint32_t)tableIndex, &slot);",
     "        WARNING(\"InterruptIncreasePenalty: invalid table index %d\", tableIndex);\n        return OS_EINVALPARAMS;\n    }\n\n"
     "    slot = sparse_array_lookup(&g_interruptTable, (size_t)tableIndex);\n    status = OS_EOK;"),
    ("penalty read treats a missing leaf as present",
     "    if (slot != NULL) {\n        penalty = slot->Penalty;", "    {\n        penalty = slot->Penalty;"),
    ("dispatch treats a missing leaf as present",
     "    InterruptReadEnter();\n    slot = sparse_array_lookup(&g_interruptTable, tableIndex);\n    if (slot != NULL) {",
     "    InterruptReadEnter();\n    slot = sparse_array_lookup(&g_interruptTable, tableIndex);\n    if (1) {"),
    # The one search for a reservation by its ID (InterruptFindLocked).
    ("find treats a missing leaf as present",
     "    if (slot != NULL) {\n        entry = atomic_load(&slot->Descriptor);\n    }\n    while",
     "    if (1) {\n        entry = atomic_load(&slot->Descriptor);\n    }\n    while"),
    ("find takes any reservation of the slot", "    while (entry != NULL && entry->Id != id) {", "    while (0) {"),
    ("find looks at the first reservation of the slot only",
     "    while (entry != NULL && entry->Id != id) {\n        entry = atomic_load(&entry->Link);",
     "    while (entry != NULL && entry->Id != id) {\n        entry = NULL;"),
    ("find gives the wrong slot", "        *slotOut = slot;", "        *slotOut = sparse_array_lookup(&g_interruptTable, 0);"),
    ("leaf size", "#define __INTERRUPT_LEAF_ENTRIES 256U", "#define __INTERRUPT_LEAF_ENTRIES 128U"),
    ("leaf count",
     "#define __INTERRUPT_LEAF_COUNT   ((MAX_SUPPORTED_INTERRUPTS + __INTERRUPT_LEAF_ENTRIES - 1U) / __INTERRUPT_LEAF_ENTRIES)",
     "#define __INTERRUPT_LEAF_COUNT   (MAX_SUPPORTED_INTERRUPTS / __INTERRUPT_LEAF_ENTRIES - 1U)"),
    ("static first leaf installed",
     "    if (sparse_array_set(&g_interruptTable, 0, g_interruptTableFirstLeaf) != 0) {",
     "    if (0) {"),
    ("table index bound checked in the reserve helper",
     "    if (index >= MAX_SUPPORTED_INTERRUPTS) {\n        ERROR(\"InterruptReserveTableEntry: invalid",
     "    if (0) {\n        ERROR(\"InterruptReserveTableEntry: invalid"),
    # The cleanup after a process ended runs in the janitor thread, which holds
    # no reservation, and must stop, wait and detach before the pages go.
    ("exit cleanup checks the caller's process",
     "    if (entry == NULL || (!reap && !(entry->Flags & INTERRUPT_KERNEL) &&",
     "    if (entry == NULL || (!(entry->Flags & INTERRUPT_KERNEL) &&"),
    ("bus detach leaves the controller on",
     "    status = __SetInterruptEnabledLocked(entry, 0);\n    SpinlockReleaseIrq(&g_interruptTableLock);\n\n"
     "    // Wait even if the controller refused.",
     "    status = OS_EOK;\n    SpinlockReleaseIrq(&g_interruptTableLock);\n\n"
     "    // Wait even if the controller refused."),
    ("bus detach does not wait for running handlers", "    __SynchronizeInterrupts();\n    entry->BusHandler = NULL;",
     "    entry->BusHandler = NULL;"),
    ("bus detach keeps the callback pointer",
     "    entry->BusHandler = NULL;\n    *detachedOut = 1;\n    __EndInterruptUpdate(entry);",
     "    *detachedOut = 1;\n    __EndInterruptUpdate(entry);"),
    ("bus detach reports nothing changed after a controller error",
     "    *detachedOut = 1;\n    __EndInterruptUpdate(entry);", "    __EndInterruptUpdate(entry);"),
    # The bus handler is stored by the bind, together with the handler.
    ("bus handler not stored by the bind", "    entry->BusHandler = busHandler;\n", ""),
    ("bus handler stored after the update ended",
     "    entry->BusHandler = busHandler;\n    entry->BindingState = InterruptBindingBound;\n\n"
     "    // Record the whole handler and the bus handler before ending the update.\n"
     "    // Delivery stays disabled until the caller enables the interrupt.\n    __EndInterruptUpdate(entry);\n",
     "    entry->BindingState = InterruptBindingBound;\n    __EndInterruptUpdate(entry);\n"
     "    entry->BusHandler = busHandler;\n"),
    ("bus handler stored before the resources are mapped",
     "        status = InterruptResolveResources(id, resources, &mapped);\n",
     "        entry->BusHandler = busHandler;\n"
     "        status = InterruptResolveResources(id, resources, &mapped);\n"),
    ("bus handler stored when the cleanup is pending",
     "                entry->BindingState = InterruptBindingCleanupPending;\n                WARNING(\"InterruptBind:",
     "                entry->BusHandler = busHandler;\n"
     "                entry->BindingState = InterruptBindingCleanupPending;\n                WARNING(\"InterruptBind:"),
    ("unbind keeps the bus handler",
     "    // A later bind may use the same bus handler.\n    entry->BusHandler = NULL;\n", ""),
    # A release outside interrupt context returns only after its entry was reclaimed.
    # The reclaim never waits, and neither do the reservation and InterruptPut.
    # interrupt_walk_test.py mutates the walk counters and the wait itself.
    ("release leaves its entry when a handler started after the wait",
     "    InterruptReclaimRetiredUpTo(lastRetired);", "    (void)lastRetired;\n    (void)InterruptReclaimRetired();"),
    ("release waits until every core is outside a walk at one time",
     "    while (atomic_load(&walks->Depth) != 0 && atomic_load(&walks->Finished) == finished &&\n"
     "           CpuCoreState(core) != CpuStateShutdown) {",
     "    (void)walks;\n    (void)finished;\n    while (__IsAnyCpuWalking()) {"),
    ("reclaim reports success when a handler is running",
     "        SpinlockReleaseIrq(&g_interruptTableLock);\n        return OS_EBUSY;",
     "        SpinlockReleaseIrq(&g_interruptTableLock);\n        return OS_EOK;"),
    ("reclaim looks at the cores when there is nothing to reclaim",
     "    if (g_retiredInterrupts == NULL) {\n        SpinlockReleaseIrq", "    if (0) {\n        SpinlockReleaseIrq"),
    ("reservation waits for running handlers",
     "    status = InterruptReclaimRetired();\n    if (status != OS_EOK) {\n        TRACE(\"__ReserveInterrupt:",
     "    while (__IsAnyCpuWalking()) {\n        ArchThreadYield();\n    }\n"
     "    status = InterruptReclaimRetired();\n    if (status != OS_EOK) {\n        TRACE(\"__ReserveInterrupt:"),
    ("InterruptPut waits for running handlers",
     "    status = InterruptReclaimRetired();\n    if (status != OS_EOK) {\n        TRACE(\"InterruptPut:",
     "    extern void ArchThreadYield(void);\n"
     "    while (__IsAnyCpuWalking()) {\n        ArchThreadYield();\n    }\n"
     "    status = InterruptReclaimRetired();\n    if (status != OS_EOK) {\n        TRACE(\"InterruptPut:"),
) + ONESHOT_MUTATIONS + DISPATCH_MUTATIONS + SELECT_MUTATIONS

# Mutations of group.c: how a group handle is told apart from an interrupt ID,
# and whether a released message keeps its table slot (the LateWrites value
# of its controller).
GROUP_MUTATIONS = (
    ("group tag in the low 16 bits", "(++g_groupGeneration << 16U) | INTERRUPT_GROUP_TAG",
     "(++g_groupGeneration << 10U) | 1023U"),
    ("group generation limit", "if (g_groupGeneration == (UINT32_MAX >> 16U)) {",
     "if (g_groupGeneration == (UINT32_MAX >> 10U)) {"),
    ("failed release of a discarded group not logged",
     "        if (status != OS_EOK) {\n            ERROR(\"__DiscardReservedGroup", "        if (0) {\n            ERROR(\"__DiscardReservedGroup"),
    ("discard stops at a failed release", "            }\n        }\n    }\n    __FreeGroup(group);",
     "            }\n            break;\n        }\n    }\n    __FreeGroup(group);"),
    ("discarded vector keeps the flag of the freed group",
     "            status = InterruptAttachGroupFlag(group->Vectors[i].Id, NULL);\n",
     "            status = InterruptAttachGroupFlag(group->Vectors[i].Id, &group->Enabled);\n"),
    ("Dropped controller keeps its slots",
     "        group->Kind == InterruptSourceMessage &&\n        group->LateWrites == InterruptMessageLateWritesArrive;",
     "        group->Kind == InterruptSourceMessage;"),
    ("Arrive controller frees its slots", "        group->LateWrites == InterruptMessageLateWritesArrive;",
     "        group->LateWrites == InterruptMessageLateWritesDropped;"),
    ("controller value not recorded", "    group->LateWrites = lateWrites;\n", ""),
    ("controller value not read", "        lateWrites = InterruptMessageControllerLateWrites(controller);\n", ""),
    # A fixed line that its controller counts from 0 is reserved at its system line.
    ("fixed line reserved without its controller's first line", "            descriptor.Line = systemLine;",
     "            descriptor.Line = request->Line.Line;"),
    ("controller lookup failure ignored",
     "        status = InterruptMessageControllerLookup(request->ControllerID, kernelHandlers, &controller);\n"
     "        if (status != OS_EOK) {",
     "        status = InterruptMessageControllerLookup(request->ControllerID, kernelHandlers, &controller);\n"
     "        if (0) {"),
    # The cleanup after a process ended (InterruptReleaseProcess).
    ("exit leaves the groups of the process",
     "    __CleanupProcessGroups(process, __ProcessGroupCreated, &groupsReleased, &failures);\n", ""),
    ("exit leaves the groups attached to the bus",
     "    __CleanupProcessGroups(process, __ProcessGroupAttached, &groupsDetached, &failures);\n", ""),
    ("exit releases the callbacks first",
     "    __CleanupProcessGroups(process, __ProcessGroupCreated, &groupsReleased, &failures);\n"
     "    __CleanupProcessGroups(process, __ProcessGroupAttached, &groupsDetached, &failures);\n"
     "    InterruptBusHandlerReleaseProcess(process, &callbacksReleased, &callbackFailures);\n",
     "    InterruptBusHandlerReleaseProcess(process, &callbacksReleased, &callbackFailures);\n"
     "    __CleanupProcessGroups(process, __ProcessGroupCreated, &groupsReleased, &failures);\n"
     "    __CleanupProcessGroups(process, __ProcessGroupAttached, &groupsDetached, &failures);\n"),
    ("exit releases groups of other processes", "        return group->Owner == process && !group->KernelHandlers;",
     "        return !group->KernelHandlers;"),
    ("exit releases kernel handler groups", "        return group->Owner == process && !group->KernelHandlers;",
     "        return group->Owner == process;"),
    ("exit frees the slots of a group never enabled",
     "            group->EverEnabled = 1;\n            status = __ReleaseGroup(group, 1);",
     "            status = __ReleaseGroup(group, 1);"),
    ("exit does not wait for a group that another thread works on",
     "        status = __WaitForGroup(group);\n", "        status = OS_EOK;\n"),
    ("bus detach leaves the group flag open",
     "    atomic_store(&group->Enabled, 0);\n    for (i = 0; i < group->Count; i++) {",
     "    for (i = 0; i < group->Count; i++) {"),
    ("bus detach keeps the reference after a controller error", "        if (!detached) {\n            continue;",
     "        if (current != OS_EOK) {\n            continue;"),
    ("bus detach drops the reference when nothing changed", "        if (!detached) {\n            continue;",
     "        if (0) {\n            continue;"),
    ("bus detach keeps the callback reference",
     "        InterruptBusHandlerPut(group->Vectors[i].BusHandler);\n        group->Vectors[i].BusHandler = NULL;\n"
     "    }\n\n    // Close the attachment", "    }\n\n    // Close the attachment"),
    ("bus detach leaves the attachment open", "    group->Bus.State = __InterruptBusAttachmentClosed;\n    return status;", "    return status;"),
    ("closed attachment can be enabled", "    if (group->Bus.State == __InterruptBusAttachmentClosed) {\n        return OS_EPERMISSIONS;\n    }\n", ""),
    # The one-shot group (docs/interrupt-oneshot-design.md, K1 and K5).
    ("allocation refuses the one-shot flag",
     "    if ((request->Flags & ~(INTERRUPT_EXCLUSIVE | INTERRUPT_ONESHOT)) != 0) {",
     "    if ((request->Flags & ~INTERRUPT_EXCLUSIVE) != 0) {"),
    ("one-shot flag accepted for a message group",
     "    if (request->Kind == InterruptSourceMessage && (request->Flags & INTERRUPT_ONESHOT)) {", "    if (0) {"),
    ("one-shot not recorded in the group", "    group->OneShot = (request->Flags & INTERRUPT_ONESHOT) != 0;\n", ""),
    ("acknowledge takes the group's mutex",
     "    if (enable && __FindHeldVector(caller, handle, &heldVector)) {\n        return InterruptEndHold(heldVector);\n    }",
     "    if (enable && __FindHeldVector(caller, handle, &heldVector)) {\n        status = __BeginGroup(caller, handle, &group);\n"
     "        if (status != OS_EOK) {\n            return status;\n        }\n        __EndGroup(group);\n"
     "        return InterruptEndHold(heldVector);\n    }"),
    ("acknowledge path for a disabled one-shot group",
     "group->OneShot && atomic_load(&group->Enabled) && ", "group->OneShot && "),
    ("acknowledge path for a group that is not one-shot",
     "        group->OneShot && atomic_load(&group->Enabled) && ", "        atomic_load(&group->Enabled) && "),
    ("acknowledge path for a disable", "    if (enable && __FindHeldVector(caller, handle, &heldVector)) {",
     "    if (__FindHeldVector(caller, handle, &heldVector)) {"),
    # Who may use a group (__CheckGroupCaller), and the order of the answers.
    ("a process may use every group",
     "    if (caller == InterruptGroupCallerKernel) {\n        return OS_EOK;",
     "    if (1) {\n        return OS_EOK;"),
    ("the kernel is held to the owner",
     "    if (caller == InterruptGroupCallerKernel) {\n        return OS_EOK;",
     "    if (0) {\n        return OS_EOK;"),
    ("a process may use its kernel handler groups",
     "    if (group->KernelHandlers || group->Owner != InterruptCurrentOwner()) {",
     "    if (group->Owner != InterruptCurrentOwner()) {"),
    ("a process may use groups of other processes",
     "    if (group->KernelHandlers || group->Owner != InterruptCurrentOwner()) {",
     "    if (group->KernelHandlers) {"),
    # interrupt_group_lock_test.py has the mutations of the wait itself, and of the
    # caller check behind it.
    ("a release that fails leaves the group locked",
     "        if (status != OS_EOK) {\n            __EndGroup(group);\n            return status;\n        }\n\n"
     "        // The acknowledge reads the ID",
     "        if (status != OS_EOK) {\n            return status;\n        }\n\n        // The acknowledge reads the ID"),
    ("another process reaches the acknowledge",
     "    if (group != NULL && __CheckGroupCaller(group, caller) == OS_EOK && !group->KernelHandlers &&",
     "    if (group != NULL && !group->KernelHandlers &&"),
    ("the bus works on groups as a process",
     "    status = __BeginGroup(InterruptGroupCallerKernel, handle, &group);",
     "    status = __BeginGroup(InterruptGroupCallerProcess, handle, &group);"),
    ("bus handler not passed to the bind",
     "            group->Vectors[index].BusHandler\n        );",
     "            NULL\n        );"),
    # The order of __EnableGroup: the flag first for one line, last for the rest.
    ("one line gets its flag after it is on",
     "    if (status == OS_EOK && __IsSingleLineGroup(group)) {\n", "    if (0) {\n"),
    ("only a one-shot line gets its flag before it is on",
     "    if (status == OS_EOK && __IsSingleLineGroup(group)) {\n",
     "    if (status == OS_EOK && group->OneShot) {\n"),
    ("a group of several vectors gets its flag first", "    return group->Kind != InterruptSourceMessage && group->Count == 1;",
     "    return group->Kind != InterruptSourceMessage || group->Count > 1;"),
    ("a message group of one vector gets its flag first",
     "    return group->Kind != InterruptSourceMessage && group->Count == 1;", "    return group->Count == 1;"),
    ("a refused enable leaves the flag set",
     "        (void)__DisableGroup(group);\n        return status;\n    }\n\n    // All vectors are enabled.",
     "        return status;\n    }\n\n    // All vectors are enabled."),
    # The log lines of refused requests (__TestGroupRefusals).
    ("a taken message is logged", "        if (status == OS_EBUSY && request->Kind == InterruptSourceMessage) {\n            continue;",
     "        if (status == OS_EBUSY && request->Kind == InterruptSourceMessage) {\n"
     "            WARNING(\"__ReserveGroup: message %u is taken\", ordinal);\n            continue;"),
    ("a taken line is refused without a log line", "                WARNING(\"__ReserveGroup: reserving line %d",
     "                TRACE(\"__ReserveGroup: reserving line %d"),
    ("a bind of an enabled group is refused without a log line", "        WARNING(\"InterruptGroupBind: group %u is enabled\", handle);\n", ""),
    ("the bus of another process is refused without a log line",
     "        WARNING(\"__BeginBusGroup: group %u was not created by process %u\", handle, principal);\n", ""),
    ("summary for a process that held nothing",
     "    if (groupsReleased == 0 && groupsDetached == 0 && callbacksReleased == 0 && failures == 0) {\n"
     "        return;\n    }\n", ""),
)

# Mutations of bus_handler.c: the release of the bus handlers of a process that ended.
BUS_HANDLER_SOURCE = ROOT / "kernel/interrupts/bus_handler/bus_handler.c"
BUS_HANDLER_MUTATIONS = (
    ("exit skips a callback that is being changed",
     "        if (status == OS_EBUSY) {\n            ArchThreadYield();\n            continue;\n        }",
     "        if (status == OS_EBUSY) {\n            break;\n        }"),
    ("exit frees a callback that a group still uses", "    if (handler->References != 0) {\n        handler->Updating = 0;",
     "    if (0) {\n        handler->Updating = 0;"),
    ("exit releases callbacks of other processes",
     "        if (handler->Owner == process && handler->Handle > cursor &&", "        if (handler->Handle > cursor &&"),
)

# Mutations of controller/*.c: the identity of a message controller. The PciFunction
# kind names one PCI function by segment and requester ID.
IC_MUTATIONS = (
    ("PciFunction kind refused", "    if (query->Kind == InterruptMessageControllerKindPciFunction) {\n"
     "        return query->FirmwareNode <= UINT16_MAX && query->RequesterId <= UINT16_MAX;",
     "    if (query->Kind == InterruptMessageControllerKindPciFunction) {\n        return 0;"),
    ("segment above 16 bits accepted", "return query->FirmwareNode <= UINT16_MAX && query->RequesterId <= UINT16_MAX;",
     "return query->RequesterId <= UINT16_MAX;"),
    ("requester ID above 16 bits accepted",
     "return query->FirmwareNode <= UINT16_MAX && query->RequesterId <= UINT16_MAX;",
     "return query->FirmwareNode <= UINT16_MAX;"),
    ("segment limit one short", "return query->FirmwareNode <= UINT16_MAX && query->RequesterId <= UINT16_MAX;",
     "return query->FirmwareNode < UINT16_MAX && query->RequesterId <= UINT16_MAX;"),
    ("requester ID limit one short",
     "return query->FirmwareNode <= UINT16_MAX && query->RequesterId <= UINT16_MAX;",
     "return query->FirmwareNode <= UINT16_MAX && query->RequesterId < UINT16_MAX;"),
    ("requester ID accepted for the other kinds", "    if (query->RequesterId != 0) {\n        return 0;",
     "    if (0) {\n        return 0;"),
    ("requester ID not compared", " &&\n            controller->Message.Source.RequesterId == identity->RequesterId) {",
     ") {"),
    ("segment not compared", "controller->Message.Source.FirmwareNode == identity->FirmwareNode &&",
     "1 &&"),
    # The platform's calls for PCI functions and their registration. The hook is
    # the CreateController call.
    ("incomplete table without CreateController accepted", "    if (operations == NULL || operations->CreateController == NULL ||",
     "    if (operations == NULL ||"),
    ("incomplete table without GetDoorbellPage accepted", " || operations->GetDoorbellPage == NULL) {", ") {"),
    ("missing table accepted", "    if (operations == NULL || operations->CreateController == NULL || operations->GetDoorbellPage == NULL) {",
     "    if (operations != NULL && (operations->CreateController == NULL || operations->GetDoorbellPage == NULL)) {"),
    ("second registration accepted", "    if (g_pciMessageOperations.CreateController != NULL) {", "    if (0) {"),
    ("second registration answers OS_EOK", "the platform has registered its operations already\");\n        return OS_EEXISTS;",
     "the platform has registered its operations already\");\n        return OS_EOK;"),
    ("registration keeps nothing", "    g_pciMessageOperations = *operations;\n", ""),
    ("controller created without a registration", "    if (g_pciMessageOperations.CreateController == NULL) {", "    if (0) {"),
    ("doorbell asked without a registration", "    if (g_pciMessageOperations.GetDoorbellPage == NULL) {", "    if (0) {"),
    ("no registration answers another error for a controller", "has no controller of its own on this platform\",\n"
     "              query->FirmwareNode, query->RequesterId);\n        return OS_ENOTSUPPORTED;",
     "has no controller of its own on this platform\",\n"
     "              query->FirmwareNode, query->RequesterId);\n        return OS_ENOENT;"),
    ("no registration answers another error for a doorbell", "has no doorbell to map on this platform\",\n"
     "              segment, requesterId);\n        return OS_ENOTSUPPORTED;",
     "has no doorbell to map on this platform\",\n              segment, requesterId);\n        return OS_ENOENT;"),
    ("doorbell of another function", "GetDoorbellPage(segment, requesterId, doorbellPageOut);",
     "GetDoorbellPage(segment, 0, doorbellPageOut);"),
    ("hook never asked", "    if (query->Kind == InterruptMessageControllerKindPciFunction) {\n"
     "        return __CreatePciFunctionController(query, idOut);",
     "    if (0) {\n        return __CreatePciFunctionController(query, idOut);"),
    ("hook asked for every kind", "    if (query->Kind == InterruptMessageControllerKindPciFunction) {\n"
     "        return __CreatePciFunctionController(query, idOut);",
     "    if (1) {\n        return __CreatePciFunctionController(query, idOut);"),
    ("hook asked before the lookup", "    if (__CopyMessageControllerId(query, idOut)) {\n"
     "        TRACE(\"InterruptMessageControllerResolve: controller %u\", *idOut);",
     "    if (query->Kind != InterruptMessageControllerKindPciFunction && __CopyMessageControllerId(query, idOut)) {\n"
     "        TRACE(\"InterruptMessageControllerResolve: controller %u\", *idOut);"),
    ("hook given another segment", "        query->FirmwareNode,\n        (uint16_t)query->RequesterId,",
     "        0,\n        (uint16_t)query->RequesterId,"),
    ("hook given another requester ID", "        query->FirmwareNode,\n        (uint16_t)query->RequesterId,",
     "        query->FirmwareNode,\n        (uint16_t)query->FirmwareNode,"),
    ("hook error hidden", "CreateController for PCI function %u:%04x failed: %u\",\n"
     "              query->FirmwareNode, query->RequesterId, status);\n        return status;",
     "CreateController for PCI function %u:%04x failed: %u\",\n"
     "              query->FirmwareNode, query->RequesterId, status);\n        return OS_ENOTSUPPORTED;"),
    ("race answers OS_EEXISTS", "    if (status != OS_EEXISTS) {", "    if (status != OS_EOK) {"),
    ("race not looked up again", "    if (!__CopyMessageControllerId(query, idOut)) {", "    if (1) {"),
    ("shared hardware ID answers OS_EEXISTS", "with another function, it gets no controller\",\n"
     "                query->FirmwareNode, query->RequesterId);\n        return OS_ENOTSUPPORTED;",
     "with another function, it gets no controller\",\n"
     "                query->FirmwareNode, query->RequesterId);\n        return OS_EEXISTS;"),
    ("lookup copies an ID that it did not find", "    if (controller != NULL) {\n        *idOut = controller->Id;\n"
     "    }\n    SpinlockReleaseIrq(&g_controllerLock);\n    return controller != NULL;",
     "    *idOut = controller != NULL ? controller->Id : 0;\n"
     "    SpinlockReleaseIrq(&g_controllerLock);\n    return controller != NULL;"),
    # The GSIV kind of the line identity (version 2).
    ("GSIV kind not passed to the hook", "    if (query->Kind == InterruptLineSourceGsiv) {\n"
     "        return __ResolveGsiv(query, idOut, acpiConformOut);",
     "    if (0) {\n        return __ResolveGsiv(query, idOut, acpiConformOut);"),
    ("version 1 accepts another kind", "(query->Version == 1 && query->Kind != InterruptLineSourceDeviceTree)) {",
     "0) {"),
    ("version 2 refused", "(query->Version != 1 && query->Version != 2) ||", "query->Version != 1 ||"),
    ("unknown kind accepted", "    if (query->Kind != InterruptLineSourceDeviceTree || query->FirmwareController == 0) {",
     "    if (query->FirmwareController == 0) {"),
    ("unknown flag accepted", "(query->AcpiConform & ~__ACPICONFORM_KNOWN) != 0 ||", "0 ||"),
    ("flag of a legacy descriptor refused", " | INTERRUPT_ACPICONFORM_FIXED | \\\n    INTERRUPT_ACPICONFORM_ISA_IRQ)",
     " | INTERRUPT_ACPICONFORM_FIXED)"),
    ("fixed flag not required",
     "#define __ACPICONFORM_REQUIRED (INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_FIXED)",
     "#define __ACPICONFORM_REQUIRED (INTERRUPT_ACPICONFORM_PRESENT)"),
    ("hook refusal changed", "                query->Line, query->AcpiConform, status);\n        return status;",
     "                query->Line, query->AcpiConform, status);\n        return OS_ENOTSUPPORTED;"),
    ("owner of the GSIV line not checked",
     "    status = __ValidateSystemLine(controller->Id, line);\n    if (status != OS_EOK) {\n"
     "        return status;\n    }\n\n    // Both answers", "    // Both answers"),
    ("GSIV line without controller accepted", "    controller = InterruptControllerLookupByLine(line);\n"
     "    if (controller == NULL) {", "    controller = InterruptControllerLookupByLine(line);\n    if (0) {"),
    # The LateWrites value of a message backend.
    ("unknown LateWrites accepted", "    if (backend->LateWrites != InterruptMessageLateWritesArrive &&\n"
     "        backend->LateWrites != InterruptMessageLateWritesDropped) {", "    if (0) {"),
    ("Dropped refused at creation", " &&\n        backend->LateWrites != InterruptMessageLateWritesDropped) {", ") {"),
    ("query answers Arrive", "    return controller->Message.Backend.LateWrites;",
     "    return InterruptMessageLateWritesArrive;"),
    ("query answers Dropped", "    return controller->Message.Backend.LateWrites;",
     "    return InterruptMessageLateWritesDropped;"),
    # Creation of a line controller: its IDs, its range and its operations.
    ("controller created in interrupt context", "    if (__ControllerInInterruptContext()) {\n        WARNING(\"InterruptControllerCreate:",
     "    if (0) {\n        WARNING(\"InterruptControllerCreate:"),
    ("overflowing range accepted", "        numberOfInterrupts - 1 > INT_MAX - interruptLineBase) {", "        0) {"),
    ("controller with Resolve and ID 0 accepted", "    if (operations->Resolve != NULL && id == UUID_INVALID) {", "    if (0) {"),
    ("controller with the ID of one that is searched by it accepted",
     "        if (controller->Id == newController->Id &&\n", "        if (0 &&\n"),
    ("two controllers without Resolve can't share an ID",
     "(__HasOwnLineNumbers(controller) || __HasOwnLineNumbers(newController))) {", "1) {"),
    ("only the ID of an existing controller with Resolve protected",
     "(__HasOwnLineNumbers(controller) || __HasOwnLineNumbers(newController))) {", "__HasOwnLineNumbers(controller)) {"),
    ("only the ID of a new controller with Resolve protected",
     "(__HasOwnLineNumbers(controller) || __HasOwnLineNumbers(newController))) {", "__HasOwnLineNumbers(newController)) {"),
    ("controller over taken lines accepted", "        } else if (first <= newLast && newFirst <= last) {", "        } else if (0) {"),
    ("controller over the first taken line accepted", "        } else if (first <= newLast && newFirst <= last) {",
     "        } else if (first < newLast && newFirst <= last) {"),
    ("controller over the last taken line accepted", "        } else if (first <= newLast && newFirst <= last) {",
     "        } else if (first <= newLast && newFirst < last) {"),
    ("controller next to taken lines refused", "        } else if (first <= newLast && newFirst <= last) {",
     "        } else if (first <= newLast + 1 && newFirst <= last) {"),
    ("line after the last one computed", "        last = first + (controller->Line.NumberOfInterruptLines - 1);",
     "        last = first + controller->Line.NumberOfInterruptLines - 1;"),
    ("conflict names the wrong controller", "            *conflictIdOut = controller->Id;", "            *conflictIdOut = newController->Id;"),
    ("line controller without SetEnabled accepted", "    if (operations == NULL || operations->SetEnabled == NULL) {",
     "    if (operations == NULL) {"),
    ("line controller without a table accepted", "    if (operations == NULL || operations->SetEnabled == NULL) {",
     "    if (operations != NULL && operations->SetEnabled == NULL) {"),
    ("any part of the one-shot operations accepted", "    if (oneShotCount != 0 && oneShotCount != 3) {", "    if (0) {"),
    ("one of the one-shot operations accepted", "    if (oneShotCount != 0 && oneShotCount != 3) {",
     "    if (oneShotCount == 2) {"),
    ("two of the one-shot operations accepted", "    if (oneShotCount != 0 && oneShotCount != 3) {",
     "    if (oneShotCount == 1) {"),
    ("line controller without one-shot operations refused", "    if (oneShotCount != 0 && oneShotCount != 3) {",
     "    if (oneShotCount != 3) {"),
    ("line controller loses its context", "    controller->Line.Context = context;\n", ""),
    # Line numbers: a controller with a Resolve operation counts its lines from 0
    # in firmware (docs/brcm-l2-interrupts-design.md, L2 and L3).
    ("system line numbers for every controller", "    return controller->Line.Operations.Resolve != NULL;", "    return 0;"),
    ("lines of every controller counted from 0", "    return controller->Line.Operations.Resolve != NULL;", "    return 1;"),
    ("line not counted from the first line",
     "    *systemLineOut = controller->Line.InterruptLineBase + line;", "    *systemLineOut = line;"),
    ("line past the count accepted", "line >= controller->Line.NumberOfInterruptLines) {",
     "line > controller->Line.NumberOfInterruptLines) {"),
    ("negative line accepted", "    if (line < 0 || line >= controller->Line.NumberOfInterruptLines) {",
     "    if (line >= controller->Line.NumberOfInterruptLines) {"),
    ("architecture check runs for every controller",
     "    if (controller != NULL) {\n        return __ValidateControllerLine(controller, line, systemLineOut);",
     "    if (controller != NULL && ArchInterruptValidateFixedLine(line) == OS_EOK) {\n"
     "        return __ValidateControllerLine(controller, line, systemLineOut);"),
    ("architecture check skipped for every controller", "    status = ArchInterruptValidateFixedLine(line);", "    status = OS_EOK;"),
    ("GSIV accepted for a controller with its own line numbers", " || __HasOwnLineNumbers(controller)) {\n        TRACE",
     ") {\n        TRACE"),
    ("line of another controller accepted", "controller == NULL || controller->Id != controllerId ||", "controller == NULL ||"),
    # The flags that a resolve returns.
    ("GSIV resolve gives the flags of the descriptor", "    *acpiConformOut = acpiConform;\n",
     "    *acpiConformOut = query->AcpiConform;\n"),
    ("GSIV resolve does not give the flags", "    *acpiConformOut = acpiConform;\n", ""),
    ("refused GSIV changes the flags", "ArchInterruptResolveGsiv(query->Line, query->AcpiConform, &line, &acpiConform);",
     "ArchInterruptResolveGsiv(query->Line, query->AcpiConform, &line, acpiConformOut);\n    acpiConform = *acpiConformOut;"),
    ("Device Tree line without an answer for the flags", "    *acpiConformOut = 0;\n", ""),
    ("Device Tree line gives its phandle as flags", "    *acpiConformOut = 0;\n",
     "    *acpiConformOut = query->AcpiConform;\n"),
    ("resolve without a place for the flags accepted", "idOut == NULL || acpiConformOut == NULL) {", "idOut == NULL) {"),
    # Routing of a line: its table slot, its number and its release.
    ("Resolve of the controller never called", "    if (controller != NULL && controller->Line.Operations.Resolve != NULL) {",
     "    if (0) {"),
    ("Resolve given the system line", "        controllerLine = __GetControllerLine(controller, line);",
     "        controllerLine = line;"),
    ("Resolve without its context", "Operations.Resolve(controller->Line.Context, controllerLine,",
     "Operations.Resolve(NULL, controllerLine,"),
    ("software interrupt resolved as a line", "    if (flags & INTERRUPT_SOFT) {\n        tableIndex",
     "    if (0) {\n        tableIndex"),
    ("refused line changes the descriptor", "    status = ArchInterruptTranslateLine(&line, &acpiConform, &tableIndex);\n",
     "    status = ArchInterruptTranslateLine(&descriptor->Line, &descriptor->AcpiConform, &tableIndex);\n"
     "        line = descriptor->Line;\n        acpiConform = descriptor->AcpiConform;\n"),
    ("moved line not given to the caller", "    descriptor->Line = line;\n", ""),
    ("flags of a moved line not given to the caller", "    descriptor->AcpiConform = acpiConform;\n", ""),
    ("line of a list that can't be used logged as an error", "        if ((flags) & INTERRUPT_VECTOR) { \\", "        if (0) { \\"),
    ("line that can't be used not logged as an error", "        if ((flags) & INTERRUPT_VECTOR) { \\", "        if (1) { \\"),
    ("controller line is the system line", "    return systemLine - controller->Line.InterruptLineBase;", "    return systemLine;"),
    ("message has a controller line", "    resource->ControllerLine = INTERRUPT_NONE;\n", ""),
    ("software interrupt has a controller line", "        __GetControllerLine(controller, descriptor->Line) : INTERRUPT_NONE;",
     "        __GetControllerLine(controller, descriptor->Line) : 0;"),
    ("line never released", "    if (controller->Operations.Release == NULL) {", "    if (1) {"),
    ("missing Release called", "    if (controller->Operations.Release == NULL) {", "    if (0) {"),
    ("line released twice", "    status = controller->Operations.Release(controller->Context, resource);",
     "    (void)controller->Operations.Release(controller->Context, resource);\n"
     "    status = controller->Operations.Release(controller->Context, resource);"),
    ("Release without its context", "Operations.Release(controller->Context, resource);", "Operations.Release(NULL, resource);"),
    ("failed line release hidden", "              resource->Controller->Id, resource->Line, resource->ControllerLine, status);\n"
     "    }\n    return status;", "              resource->Controller->Id, resource->Line, resource->ControllerLine, status);\n"
     "    }\n    return OS_EOK;"),
    # The other operations, their context, and the interrupts that have no
    # controller.
    ("line without a controller accepted", "        if (controller == NULL) {\n            __LOG_RESOLVE_FAILURE",
     "        if (0) {\n            __LOG_RESOLVE_FAILURE"),
    ("moved line keeps the controller of its old line",
     "        controller = InterruptControllerLookupByLine(line);\n        if", "        if"),
    ("software interrupt gets a line controller", "        tableIndex = (uint32_t)descriptor->Line;\n",
     "        tableIndex = (uint32_t)descriptor->Line;\n        controller = InterruptControllerLookupByLine(descriptor->Line);\n"),
    ("software interrupt can't be enabled", "    // interrupt core only calls its handler while it is enabled.\n"
     "    if (resource->Controller == NULL) {\n        return OS_EOK;",
     "    // interrupt core only calls its handler while it is enabled.\n"
     "    if (resource->Controller == NULL) {\n        return OS_ENOTSUPPORTED;"),
    ("software interrupt released at a controller",
     "    // A software interrupt takes nothing that a release would have to give back.\n"
     "    if (resource->Controller == NULL) {", "    if (0) {"),
    ("one-shot: software interrupt accepted", "    if (resource == NULL || resource->Controller == NULL ||\n",
     "    if (resource != NULL && resource->Controller == NULL) {\n        return OS_EOK;\n    }\n    if (resource == NULL ||\n"),
    ("SetEnabled of a line without its context", "Operations.SetEnabled(controller->Context, resource, enable);",
     "Operations.SetEnabled(NULL, resource, enable);"),
    ("CheckOneShot without its context", "Operations.CheckOneShot(controller->Context, resource);",
     "Operations.CheckOneShot(NULL, resource);"),
    ("Mask without its context", "Operations.Mask(controller->Context, resource);", "Operations.Mask(NULL, resource);"),
    ("Unmask without its context", "Operations.Unmask(controller->Context, resource);", "Operations.Unmask(NULL, resource);"),
    ("failed line enable hidden", "resource->ControllerLine, enable, status);\n    }\n    return status;",
     "resource->ControllerLine, enable, status);\n    }\n    return OS_EOK;"),
    # Software interrupts, messages and the lines of a controller without
    # one-shot operations are refused by the controller layer.
    ("one-shot: controller without the operations asked", "    if (controller->Operations.CheckOneShot == NULL) {", "    if (0) {"),
    ("one-shot: message lines accepted",
     "    if (resource == NULL || resource->Controller == NULL ||\n"
     "        resource->Controller->Type != SystemInterruptControllerLine) {",
     "    if (resource == NULL || resource->Controller == NULL) {"),
)

# Mutations of priv.c: the capability each interrupt system call checks. Each
# entry names the function, and the change is made inside that function only.
# The resolve calls and the bus calls need interrupt-host and nothing more. The last
# entries are for the two answers of ScInterruptLineSourceResolve, which are written
# together or not at all.
PRIV_SOURCE = ROOT / "kernel/api/priv.c"
HOST_CHECK = "    status = CapabilityVerify(CAPABILITY_INTERRUPT_HOST);\n"
CONTROL_CHECK = "    status = CapabilityVerify(CAPABILITY_INTERRUPT_CONTROL);\n"
MANAGEMENT_CHECK = (HOST_CHECK + "    if (status != OS_EOK) {\n        return status;\n    }\n"
                    "    status = CapabilityVerify(CAPABILITY_DEVICEIO_MANAGEMENT);\n")
HOST_CALLS = ("ScInterruptMessageControllerResolve", "ScInterruptLineSourceResolve",
              "ScInterruptBusHandlerCreate", "ScInterruptBusHandlerBind", "ScInterruptBusHandlerRelease",
              "ScInterruptBusAttach", "ScInterruptBusStatus", "ScInterruptBusClose")
BUS_CALLS = HOST_CALLS[2:]
# The calls on a driver's own group need interrupt-control.
GROUP_CALLS = ("ScInterruptAllocate", "ScInterruptGetMessage", "ScInterruptBind", "ScInterruptEnable",
               "ScInterruptDisable", "ScInterruptRelease")
CONTROL_REMOVED = ("    oserr = CapabilityVerify(CAPABILITY_INTERRUPT_CONTROL);\n"
                   "    if (oserr != OS_EOK) {\n        return oserr;\n    }\n")
PRIV_MUTATIONS = tuple(
    [(function + " checks interrupt-control", function, HOST_CHECK, CONTROL_CHECK) for function in HOST_CALLS]
    + [(function + " also checks device management", function, HOST_CHECK, MANAGEMENT_CHECK)
       for function in BUS_CALLS]
    + [(function + " checks interrupt-host", function, "    oserr = CapabilityVerify(CAPABILITY_INTERRUPT_CONTROL);\n",
        "    oserr = CapabilityVerify(CAPABILITY_INTERRUPT_HOST);\n")
       for function in GROUP_CALLS]
    + [(function + " checks no capability", function, CONTROL_REMOVED, "") for function in GROUP_CALLS]
    # Each call on a group must say that a process asks. ScInterruptEnable is also
    # the acknowledge of a one-shot line (docs/interrupt-oneshot-design.md).
    + [(function + " skips the owner check", function, "InterruptGroupCallerProcess", "InterruptGroupCallerKernel")
       for function in GROUP_CALLS[1:]]
    + [(name, "ScInterruptLineSourceResolve", before, after) for name, before, after in (
        ("line source resolve gives no flags",
         "    status = MemorySpaceCopyToUser(userAcpiConform, &acpiConform, sizeof(unsigned int));\n", ""),
        ("line source resolve keeps the flags when the controller can't be written",
         "        restoreStatus = MemorySpaceCopyToUser(userAcpiConform, &previousConform, sizeof(unsigned int));\n",
         "        restoreStatus = OS_EOK;\n"),
        ("line source resolve writes the controller before the flags are checked",
         "    status = MemorySpaceCopyFromUser(&previousConform, userAcpiConform, sizeof(unsigned int));\n",
         "    (void)MemorySpaceCopyToUser(userController, &controller, sizeof(uuid_t));\n"
         "    status = MemorySpaceCopyFromUser(&previousConform, userAcpiConform, sizeof(unsigned int));\n"),
        ("line source resolve keeps half of the flags",
         "        (void)MemorySpaceCopyToUser(userAcpiConform, &previousConform, sizeof(unsigned int));\n", ""),
        ("line source resolve keeps half of the controller",
         "        (void)MemorySpaceCopyToUser(userController, &previousController, sizeof(uuid_t));\n", ""),
        ("line source resolve hides a controller that can't be written", "        }\n    }\n    return status;",
         "        }\n    }\n    return OS_EOK;"),
        ("line source resolve without a place for the flags accepted",
         "    if (userQuery == NULL || userController == NULL || userAcpiConform == NULL) {",
         "    if (userAcpiConform == NULL) {\n        return OS_EOK;\n    }\n"
         "    if (userQuery == NULL || userController == NULL) {"),
    )]
)

# Mutations of libddk's interrupt.c: the flag and DeviceInterruptAcknowledge.
DDK_SOURCE = ROOT / "librt/libddk/system/interrupts/interrupt.c"
DDK_MUTATIONS = (
    ("libddk refuses the one-shot flag", "    if (interrupt->Flags & ~(INTERRUPT_EXCLUSIVE | INTERRUPT_ONESHOT)) {",
     "    if (interrupt->Flags & ~INTERRUPT_EXCLUSIVE) {"),
    ("acknowledge of an object that is not enabled",
     "        interrupt->State->Delivery != InterruptDeliveryEnabled) {", "        0) {"),
    ("acknowledge makes no system call", "    status = Syscall_InterruptEnable(interrupt->State->Handle);\n"
     "    if (status != OS_EOK) {\n        ERROR(\"DeviceInterruptAcknowledge",
     "    status = OS_EOK;\n    if (status != OS_EOK) {\n        ERROR(\"DeviceInterruptAcknowledge"),
    ("missing handler accepted on a shared one-shot object",
     "            (interrupt->Flags & (INTERRUPT_ONESHOT | INTERRUPT_EXCLUSIVE)) !=\n"
     "                (INTERRUPT_ONESHOT | INTERRUPT_EXCLUSIVE)) {",
     "            !(interrupt->Flags & INTERRUPT_ONESHOT)) {"),
    ("missing handler refused on a one-shot exclusive object",
     "(INTERRUPT_ONESHOT | INTERRUPT_EXCLUSIVE)) !=\n                (INTERRUPT_ONESHOT | INTERRUPT_EXCLUSIVE)) {",
     "0) != 1) {"),
)


def mutate_function(source, function, before, after):
    """Replaces before with after once, inside the body of function only."""
    start = source.index("\n" + function + "(\n")
    end = source.index("\n}\n", start)
    body = source[start:end]
    assert body.count(before) == 1, function
    return source[:start] + body.replace(before, after, 1) + source[end:]


# The step that must be moved for "reserve after the table lock is taken".
LOCKED_ANCHOR = "    SpinlockAcquireIrq(&g_interruptTableLock);\n    \n    // Retired handlers"
LOCKED_RESERVE = ("    SpinlockAcquireIrq(&g_interruptTableLock);\n    status = InterruptReserveTableEntry(index, &slot);\n"
                  "    if (status != OS_EOK) {\n        SpinlockReleaseIrq(&g_interruptTableLock);\n"
                  "        goto rollback;\n    }\n    \n    // Retired handlers")


def flags(size):
    result = [os.environ.get("CC", "clang"), "-std=c11", "-fms-extensions", "-DKERNELAPI=", "-DKERNELABI=",
              "-DSERVICEAPI=", "-DSERVICEABI=", "-D__time64_t=int64_t", "-DNDEBUG", "-Wno-macro-redefined",
              "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
              "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g",
              "-DINTERRUPT_TEST_TABLE_SIZE=" + str(size)]
    for include in ("kernel/include",
                    "kernel/interrupts/resources/include",
                    "kernel/interrupts/controller/include",
                    "kernel/interrupts/bus_handler/include",
                    "kernel/interrupts/core/include",
                    "kernel/interrupts/controller",
                    "kernel/interrupts/group",
                    "boot/include",
                    "librt/libc/include", "librt/libos/include",
                    "librt/libddk/system/include", "librt/libds/include", "librt/libgracht/include",
                    "librt/libacpi/source/include"):
        result += ["-I", str(ROOT / include)]
    return result


def build_and_run(output, name, size, source=None, capture=False, group_source=None, ic_source=None,
                  bus_handler_source=None, priv_source=None, ddk_source=None, core_macro=None,
                  extra_include=None, group_macro=None, ic_macro=None):
    binary = output / name
    command = flags(size)
    if extra_include is not None:
        command += ["-I", str(extra_include)]
    command += ["-I", str(CORE_DIR)]
    if ddk_source is not None:
        # The copy includes "private.h" from the folder of the original.
        command += ["-I", str(DDK_SOURCE.parent), '-DDDK_INTERRUPT_SOURCE="' + ddk_source.as_posix() + '"']
    if source is not None and core_macro is not None:
        command.append(f'-D{core_macro}="' + source.as_posix() + '"')
    if group_source is not None:
        command.append(f'-D{group_macro or "GROUP_SOURCE"}="' + group_source.as_posix() + '"')
    if ic_source is not None:
        command.append(f'-D{ic_macro or "CONTROLLER_LINE_SOURCE"}="' + ic_source.as_posix() + '"')
    if bus_handler_source is not None:
        command.append('-DBUS_HANDLER_SOURCE="' + bus_handler_source.as_posix() + '"')
    if priv_source is not None:
        command.append('-DPRIV_SOURCE="' + priv_source.as_posix() + '"')
    subprocess.run(command + [str(ROOT / "testing/interrupt_registration_test.c"), "-o", str(binary)],
                   check=True)
    environment = dict(os.environ)
    environment["ASAN_OPTIONS"] = environment.get("ASAN_OPTIONS", "") + ":detect_leaks=0"
    return subprocess.run([str(binary)], capture_output=capture, text=True, env=environment, timeout=120)


def check_routing(text):
    """Returns the first rule that routing.c breaks, or None. It holds no code of a
    controller: the only architecture call is ArchInterruptTranslateLine, and every
    other hardware step goes through an operations table."""
    code = re.sub(r"//[^\n]*", "", re.sub(r"/\*.*?\*/", "", text, flags=re.S))
    code = re.sub(r'"(?:[^"\\]|\\.)*"', '""', code)
    for name in sorted(set(re.findall(r"\bArch\w+", code)) - {"ArchInterruptTranslateLine"}):
        return "calls " + name
    match = re.search(r"\b(\w*(?:Apic|Pic[A-Z]|Gic|X86|Arm64)\w*)|^#if.*$", code, re.M)
    if match:
        return "holds controller or architecture code: " + match[0]
    return None


# Changes of routing.c that check_routing must refuse.
ROUTING_CHECK_MUTATIONS = (
    ("line enabled by the architecture", "controller->Operations.SetEnabled(controller->Context, resource, enable);",
     "ArchInterruptConfigure(resource, enable);"),
    ("line masked by the GIC code", "controller->Operations.Mask(controller->Context, resource);",
     "Arm64GicMaskLine(resource);"),
    ("architecture condition", "#include \"internal.h\"\n", "#include \"internal.h\"\n#if defined(__aarch64__)\n#endif\n"),
)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    routing = IC_SOURCES["CONTROLLER_ROUTING_SOURCE"].read_text()
    failure = check_routing(routing)
    if failure is not None:
        raise RuntimeError("routing.c " + failure)
    print("Interrupt routing: only the operations of the controllers touch hardware")
    if args.mutation_check:
        for name, before, after in ROUTING_CHECK_MUTATIONS:
            assert routing.count(before) == 1, name
            if check_routing(routing.replace(before, after)) is None:
                raise RuntimeError("Mutation was not detected: " + name)
            print("Interrupt routing: " + name + " mutation rejected")
    with tempfile.TemporaryDirectory(prefix="vali-interrupt-table-") as directory:
        output = Path(directory)
        for size in SIZES:
            result = build_and_run(output, "interrupt-table-" + str(size), size, capture=True)
            if result.returncode != 0:
                raise RuntimeError("Interrupt table test failed with " + str(size) + " entries:\n"
                                   + result.stdout + result.stderr)
            print("Interrupt table: " + str(size) + " entries passed")
        if not args.mutation_check:
            return
        core_texts = {macro: path.read_text() for macro, path in CORE_SOURCES.items()}
        internal_text = CORE_INTERNAL.read_text()
        for name, before, after in MUTATIONS:
            matches = [macro for macro, text in core_texts.items() if text.count(before) == 1]
            if len(matches) == 1:
                macro = matches[0]
                mutant = core_texts[macro].replace(before, after, 1)
                if name == "reserve after the table lock is taken":
                    assert mutant.count(LOCKED_ANCHOR) == 1, name
                    mutant = mutant.replace(LOCKED_ANCHOR, LOCKED_RESERVE, 1)
                path = output / (macro.lower() + "_mutant.c")
                mutant = mutant.replace('#include "internal.h"', f'#include "{(CORE_SOURCES[macro].parent / "internal.h").as_posix()}"')
                path.write_text(mutant)
                result = build_and_run(output, "interrupt-table-mutant", MUTATION_SIZE, path,
                                       capture=True, core_macro=macro)
            elif len(matches) == 0 and internal_text.count(before) == 1:
                inc_dir = output / "internal_mutant"
                inc_dir.mkdir(exist_ok=True)
                mutant_internal = inc_dir / "internal.h"
                mutant_internal.write_text(internal_text.replace(before, after, 1))
                overrides = {}
                for c_macro, c_path in CORE_SOURCES.items():
                    c_mutant = inc_dir / c_path.name
                    c_mutant.write_text(core_texts[c_macro].replace(
                        '#include "internal.h"', f'#include "{mutant_internal.as_posix()}"'))
                    overrides[c_macro] = c_mutant
                binary = output / "interrupt-table-mutant"
                command = flags(MUTATION_SIZE) + ["-I", str(CORE_DIR)]
                for c_macro, c_mutant in overrides.items():
                    command.append(f'-D{c_macro}="{c_mutant.as_posix()}"')
                subprocess.run(command + [str(ROOT / "testing/interrupt_registration_test.c"), "-o", str(binary)],
                               check=True)
                environment = dict(os.environ)
                environment["ASAN_OPTIONS"] = environment.get("ASAN_OPTIONS", "") + ":detect_leaks=0"
                result = subprocess.run([str(binary)], capture_output=True, text=True, env=environment, timeout=120)
            else:
                raise AssertionError(f"Mutation {name!r} matched {matches} core files and internal.h={internal_text.count(before)}")
            if result.returncode == 0:
                raise RuntimeError("Mutation was not detected: " + name)
            print("Interrupt table: " + name + " mutation rejected")
        group_texts = {macro: path.read_text() for macro, path in GROUP_SOURCES.items()}
        for name, before, after in GROUP_MUTATIONS:
            matches = [macro for macro, text in group_texts.items() if text.count(before) == 1]
            assert len(matches) == 1, f"{name}: matched {matches}"
            macro = matches[0]
            path = output / (macro.lower() + "_mutant.c")
            mutant = group_texts[macro].replace(before, after, 1).replace(
                '#include "internal.h"', f'#include "{(GROUP_DIR / "internal.h").as_posix()}"')
            path.write_text(mutant)
            result = build_and_run(output, "interrupt-group-mutant", MUTATION_SIZE, capture=True,
                                   group_source=path, group_macro=macro)
            if result.returncode == 0:
                raise RuntimeError("Mutation was not detected: " + name)
            print("Interrupt groups: " + name + " mutation rejected")
        ic_texts = {macro: path.read_text() for macro, path in IC_SOURCES.items()}
        for name, before, after in IC_MUTATIONS:
            matches = [macro for macro, text in ic_texts.items() if text.count(before) == 1]
            assert len(matches) == 1, f"{name}: matched {matches}"
            macro = matches[0]
            path = output / (macro.lower() + "_mutant.c")
            mutant = ic_texts[macro].replace(before, after, 1).replace(
                '#include "internal.h"', f'#include "{(IC_DIR / "internal.h").as_posix()}"')
            path.write_text(mutant)
            result = build_and_run(output, "interrupt-ic-mutant", MUTATION_SIZE, capture=True,
                                   ic_source=path, ic_macro=macro)
            if result.returncode == 0:
                raise RuntimeError("Mutation was not detected: " + name)
            print("Interrupt controllers: " + name + " mutation rejected")
        original = BUS_HANDLER_SOURCE.read_text()
        for name, before, after in BUS_HANDLER_MUTATIONS:
            assert original.count(before) == 1, name
            path = output / "bus_handler_mutant.c"
            path.write_text(original.replace(before, after, 1))
            result = build_and_run(output, "interrupt-bus-handler-mutant", MUTATION_SIZE, capture=True,
                                   bus_handler_source=path)
            if result.returncode == 0:
                raise RuntimeError("Mutation was not detected: " + name)
            print("Bus handlers: " + name + " mutation rejected")
        original = PRIV_SOURCE.read_text()
        for name, function, before, after in PRIV_MUTATIONS:
            path = output / "priv_mutant.c"
            path.write_text(mutate_function(original, function, before, after))
            result = build_and_run(output, "interrupt-priv-mutant", MUTATION_SIZE, capture=True,
                                   priv_source=path)
            if result.returncode == 0:
                raise RuntimeError("Mutation was not detected: " + name)
            print("Capabilities: " + name + " mutation rejected")
        original = DDK_SOURCE.read_text()
        for name, before, after in DDK_MUTATIONS:
            assert original.count(before) == 1, name
            path = output / "ddk_interrupt_mutant.c"
            path.write_text(original.replace(before, after, 1))
            result = build_and_run(output, "interrupt-ddk-mutant", MUTATION_SIZE, capture=True,
                                   ddk_source=path)
            if result.returncode == 0:
                raise RuntimeError("Mutation was not detected: " + name)
            print("libddk interrupts: " + name + " mutation rejected")


if __name__ == "__main__":
    main()
