"""Build the interrupt registration test on the sparse interrupt table and reject mutations of the
table, the groups, the bus callbacks, the cleanup after a process ended, the message controllers
(their identities and their LateWrites value), the cascade controllers and their lines, the reclaim
of retired entries, the capability checks of the interrupt system calls and the one-shot line
(docs/interrupt-oneshot-design.md): its dispatch, the acknowledge, the end of a hold and the
kernel's default handler."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "kernel/interrupts/interrupts.c"
GROUP_SOURCE = ROOT / "kernel/interrupts/group.c"
# 1280 is the Raspberry Pi table: GIC IDs, the Pi 4 messages and the cascade lines.
SIZES = (256, 1280, 2048, 10240)
MUTATION_SIZE = 10240

# Mutations of the one-shot line in interrupts.c (docs/interrupt-oneshot-design.md,
# K2 to K5 and K14). Each breaks one rule that interrupt_oneshot_test.inc checks.
ONESHOT_MUTATIONS = (
    ("one-shot: unmask before the slot is idle",
     "    atomic_store(&slot->HoldState, __HOLD_IDLE);\n    InterruptLineUnmask(&entry->Routing);\n"
     "    SpinlockReleaseIrq(&g_interruptTableLock);",
     "    InterruptLineUnmask(&entry->Routing);\n    atomic_store(&slot->HoldState, __HOLD_IDLE);\n"
     "    SpinlockReleaseIrq(&g_interruptTableLock);"),
    ("one-shot: acknowledge does not wait for a running dispatch",
     "    state = __WaitForDispatch(slot);\n    if (LOWORD(state) != __HoldHeld",
     "    state = atomic_load(&slot->HoldState);\n    if (LOWORD(state) != __HoldHeld"),
    ("one-shot: enable and disable do not wait for a running dispatch",
     "        state = __WaitForDispatch(slot);\n    } while",
     "        state = atomic_load(&slot->HoldState);\n    } while"),
    ("one-shot: enable and disable run beside the dispatch",
     "    holdState = __BeginHoldChange(slot);\n",
     "    holdState = atomic_load(&slot->HoldState);\n"),
    ("one-shot: no end of hold on disable", "    if (status != OS_EOK || !heldByEntry) {", "    if (1) {"),
    ("one-shot: a failed disable ends the hold", "    if (status != OS_EOK || !heldByEntry) {",
     "    if (!heldByEntry) {"),
    ("one-shot: unmask after the last disable",
     "    if (slot->EnabledCount != 0) {\n        InterruptLineUnmask(&entry->Routing);\n    }\n}",
     "    InterruptLineUnmask(&entry->Routing);\n}"),
    ("one-shot: mask after the handlers",
     "    InterruptLineMask(&first->Routing);\n    interruptSource = __RunHandlers(first, &holder);",
     "    interruptSource = __RunHandlers(first, &holder);\n    InterruptLineMask(&first->Routing);"),
    ("one-shot: a held slot runs handlers",
     "    if (!atomic_compare_exchange_strong(&slot->HoldState, &idle, __HOLD_RUNNING)) {\n"
     "        return first->Routing.Source;\n    }",
     "    atomic_store(&slot->HoldState, __HOLD_RUNNING);"),
    ("one-shot: a delivery nobody handled leaves the line masked",
     "    if (slot->EnabledCount != 0) {\n        InterruptLineUnmask(&first->Routing);\n    }\n", ""),
    ("one-shot: a delivery on a switched off line unmasks it",
     "    if (slot->EnabledCount != 0) {\n        InterruptLineUnmask(&first->Routing);",
     "    if (1) {\n        InterruptLineUnmask(&first->Routing);"),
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
     "    if (flags & INTERRUPT_ONESHOT) {\n        status = __CheckOneShotLine(&entry->Routing, flags);",
     "    if (0) {\n        status = __CheckOneShotLine(&entry->Routing, flags);"),
    ("one-shot: kernel reservations accepted",
     "    if (flags & INTERRUPT_KERNEL) {\n        WARNING(\"__CheckOneShotLine", "    if (0) {\n        WARNING(\"__CheckOneShotLine"),
    # Software interrupts, messages and cascade lines are refused by the
    # controller of their routing, which is no native line controller.
    ("one-shot: cascade, software and message lines accepted",
     "routing->Controller == NULL || routing->Controller->Type != SystemInterruptControllerLine) {",
     "routing->Controller == NULL) {"),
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
     "    TRACE(\"__InterruptDefaultHandler: event %u signalled\", resources->HandleResource);\n"
     "    return IRQSTATUS_HANDLED;",
     "    TRACE(\"__InterruptDefaultHandler: event %u signalled\", resources->HandleResource);\n"
     "    return IRQSTATUS_NOT_HANDLED;"),
    ("default handler's code window unmapped", "    if (entry->HandlerKind == InterruptHandlerDefault) {",
     "    if (0) {"),
    ("handler kind not recorded", "    entry->HandlerKind = handlerKind;\n", ""),
    ("handler kind kept after the unbind",
     "    entry->Handler = NULL;\n    entry->HandlerKind = InterruptHandlerDriver;\n", "    entry->Handler = NULL;\n"),
)

# Each mutation breaks one rule of the interrupt table. The test is built
# with the generic AArch64 table size (10240), where leaves past the first
# are allocated, and must fail.
MUTATIONS = (
    ("reserve looks up instead of reserving",
     "    status = __ReserveTableEntry(index, &slot);\n    if (status != OS_EOK) {\n        goto rollback;\n    }\n",
     "    slot = sparse_array_lookup(&g_interruptTable, index);\n    status = OS_EOK;\n"),
    ("reserve after the table lock is taken",
     "    status = __ReserveTableEntry(index, &slot);\n    if (status != OS_EOK) {\n        goto rollback;\n    }\n",
     ""),
    ("penalty increase looks up instead of reserving",
     "        WARNING(\"InterruptIncreasePenalty: invalid source %d\", Source);\n        return INTERRUPT_NONE;\n    }\n\n"
     "    status = __ReserveTableEntry((uuid_t)Source, &slot);",
     "        WARNING(\"InterruptIncreasePenalty: invalid source %d\", Source);\n        return INTERRUPT_NONE;\n    }\n\n"
     "    slot = sparse_array_lookup(&g_interruptTable, (size_t)Source);\n    status = OS_EOK;"),
    ("penalty read treats a missing leaf as present",
     "    if (slot != NULL) {\n        penalty = slot->Penalty;", "    {\n        penalty = slot->Penalty;"),
    ("dispatch treats a missing leaf as present",
     "    slot = sparse_array_lookup(&g_interruptTable, (size_t)tableIndex);\n    if (slot != NULL) {",
     "    slot = sparse_array_lookup(&g_interruptTable, (size_t)tableIndex);\n    if (1) {"),
    ("update lookup treats a missing leaf as present",
     "    slot = sparse_array_lookup(&g_interruptTable, index);\n    if (slot != NULL) {",
     "    slot = sparse_array_lookup(&g_interruptTable, index);\n    if (1) {"),
    ("get treats a missing leaf as present", "    if (Slot != NULL) {", "    if (1) {"),
    ("leaf size", "#define __INTERRUPT_LEAF_ENTRIES 256U", "#define __INTERRUPT_LEAF_ENTRIES 128U"),
    ("leaf count",
     "#define __INTERRUPT_LEAF_COUNT   ((MAX_SUPPORTED_INTERRUPTS + __INTERRUPT_LEAF_ENTRIES - 1U) / __INTERRUPT_LEAF_ENTRIES)",
     "#define __INTERRUPT_LEAF_COUNT   (MAX_SUPPORTED_INTERRUPTS / __INTERRUPT_LEAF_ENTRIES - 1U)"),
    ("static first leaf installed",
     "    if (sparse_array_set(&g_interruptTable, 0, g_interruptTableFirstLeaf) != 0) {",
     "    if (0) {"),
    ("table index bound checked in the reserve helper",
     "    if (index >= MAX_SUPPORTED_INTERRUPTS) {\n        ERROR(\"__ReserveTableEntry: invalid",
     "    if (0) {\n        ERROR(\"__ReserveTableEntry: invalid"),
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
    # A release outside interrupt context returns only after a reclaim ran.
    # The reclaim never waits, and neither do the reservation and InterruptPut.
    ("release reclaims once and returns when it backs off",
     "    do {\n        while (atomic_load(&g_interruptReaders) != 0) {\n            ArchThreadYield();\n        }\n"
     "        status = InterruptReclaimRetired();\n    } while (status == OS_EBUSY);",
     "    while (atomic_load(&g_interruptReaders) != 0) {\n        ArchThreadYield();\n    }\n"
     "    (void)InterruptReclaimRetired();"),
    ("reclaim reports success when a handler is running",
     "        return OS_EBUSY;\n    }\n\n    // A handler can start",
     "        return OS_EOK;\n    }\n\n    // A handler can start"),
    ("reclaim reports success when a handler started under the lock",
     "        SpinlockReleaseIrq(&g_interruptTableLock);\n        return OS_EBUSY;",
     "        SpinlockReleaseIrq(&g_interruptTableLock);\n        return OS_EOK;"),
    ("reservation waits for running handlers",
     "    status = InterruptReclaimRetired();\n    if (status != OS_EOK) {\n        TRACE(\"__ReserveInterrupt:",
     "    while (atomic_load(&g_interruptReaders) != 0) {\n        ArchThreadYield();\n    }\n"
     "    status = InterruptReclaimRetired();\n    if (status != OS_EOK) {\n        TRACE(\"__ReserveInterrupt:"),
    ("InterruptPut waits for running handlers",
     "    status = InterruptReclaimRetired();\n    if (status != OS_EOK) {\n        TRACE(\"InterruptPut:",
     "    while (atomic_load(&g_interruptReaders) != 0) {\n        ArchThreadYield();\n    }\n"
     "    status = InterruptReclaimRetired();\n    if (status != OS_EOK) {\n        TRACE(\"InterruptPut:"),
) + ONESHOT_MUTATIONS

# Mutations of group.c: how a group handle is told apart from an interrupt ID,
# and whether a released message keeps its table slot (the LateWrites value
# of its controller).
GROUP_MUTATIONS = (
    ("group tag in the low 16 bits", "(++g_groupGeneration << 16U) | INTERRUPT_GROUP_TAG",
     "(++g_groupGeneration << 10U) | 1023U"),
    ("group generation limit", "if (g_groupGeneration == (UINT32_MAX >> 16U)) {",
     "if (g_groupGeneration == (UINT32_MAX >> 10U)) {"),
    ("Dropped controller keeps its slots",
     "        group->Kind == InterruptSourceMessage &&\n        group->LateWrites == InterruptMessageLateWritesArrive;",
     "        group->Kind == InterruptSourceMessage;"),
    ("Arrive controller frees its slots", "        group->LateWrites == InterruptMessageLateWritesArrive;",
     "        group->LateWrites == InterruptMessageLateWritesDropped;"),
    ("controller value not recorded", "    group->LateWrites = lateWrites;\n", ""),
    ("controller value not read", "        lateWrites = InterruptMessageControllerLateWrites(controller);\n", ""),
    # A fixed line of a cascade controller is reserved at its system line.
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
    ("exit skips a group that is being changed",
     "        if (status == OS_EBUSY) {\n            ArchThreadYield();\n            continue;\n        }",
     "        if (status == OS_EBUSY) {\n            return;\n        }"),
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
    ("bus detach leaves the attachment open", "    group->Bus.Closed = 1;\n    return status;", "    return status;"),
    ("closed attachment can be enabled", "    if (group->Bus.Closed) {\n        return OS_EPERMISSIONS;\n    }\n", ""),
    # The one-shot group (docs/interrupt-oneshot-design.md, K1 and K5).
    ("one-shot flag refused for a line group",
     "    if ((request->Flags & ~(INTERRUPT_EXCLUSIVE | INTERRUPT_ONESHOT)) != 0) {",
     "    if ((request->Flags & ~INTERRUPT_EXCLUSIVE) != 0) {"),
    ("one-shot flag accepted for a message group",
     "    if (request->Kind == InterruptSourceMessage && (request->Flags & INTERRUPT_ONESHOT)) {", "    if (0) {"),
    ("one-shot not recorded in the group", "    group->OneShot = (request->Flags & INTERRUPT_ONESHOT) != 0;\n", ""),
    ("acknowledge takes the Updating mark",
     "    if (enable && __FindHeldVector(handle, &heldVector)) {\n        return InterruptEndHold(heldVector);\n    }",
     "    if (enable && __FindHeldVector(handle, &heldVector)) {\n        status = __BeginGroup(handle, &group);\n"
     "        if (status != OS_EOK) {\n            return status;\n        }\n        __EndGroup(group);\n"
     "        return InterruptEndHold(heldVector);\n    }"),
    ("acknowledge path for a disabled one-shot group",
     "group->OneShot && atomic_load(&group->Enabled)) {", "group->OneShot) {"),
    ("acknowledge path for a group that is not one-shot",
     "!group->KernelHandlers && group->OneShot && atomic_load(&group->Enabled)) {",
     "!group->KernelHandlers && atomic_load(&group->Enabled)) {"),
    ("acknowledge path for a disable", "    if (enable && __FindHeldVector(handle, &heldVector)) {",
     "    if (__FindHeldVector(handle, &heldVector)) {"),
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
    ("summary for a process that held nothing",
     "    if (groupsReleased == 0 && groupsDetached == 0 && callbacksReleased == 0 && failures == 0) {\n"
     "        return;\n    }\n", ""),
)

# Mutations of chain.c: the release of the bus callbacks of a process that ended.
CHAIN_SOURCE = ROOT / "kernel/interrupts/chain.c"
CHAIN_MUTATIONS = (
    ("exit skips a callback that is being changed",
     "        if (status == OS_EBUSY) {\n            ArchThreadYield();\n            continue;\n        }",
     "        if (status == OS_EBUSY) {\n            break;\n        }"),
    ("exit frees a callback that a group still uses", "    if (handler->References != 0) {\n        handler->Updating = 0;",
     "    if (0) {\n        handler->Updating = 0;"),
    ("exit releases callbacks of other processes",
     "        if (handler->Owner == process && handler->Handle > cursor &&", "        if (handler->Handle > cursor &&"),
)

# Mutations of ic.c: the identity of a message controller. The PciFunction
# kind names one PCI function by segment and requester ID.
IC_SOURCE = ROOT / "kernel/components/ic.c"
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
    # The architecture hook that creates the controller of a PCI function.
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
    ("hook error hidden", "ArchInterruptCreatePciMessageController %u:%04x failed: %u\",\n"
     "              query->FirmwareNode, query->RequesterId, status);\n        return status;",
     "ArchInterruptCreatePciMessageController %u:%04x failed: %u\",\n"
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
     "        return __ResolveGsiv(query, idOut);", "    if (0) {\n        return __ResolveGsiv(query, idOut);"),
    ("version 1 accepts another kind", "(query->Version == 1 && query->Kind != InterruptLineSourceDeviceTree)) {",
     "0) {"),
    ("version 2 refused", "(query->Version != 1 && query->Version != 2) ||", "query->Version != 1 ||"),
    ("unknown kind accepted", "    if (query->Kind != InterruptLineSourceDeviceTree || query->FirmwareController == 0) {",
     "    if (query->FirmwareController == 0) {"),
    ("unknown flag accepted", "(query->AcpiConform & ~__ACPICONFORM_KNOWN) != 0 ||", "0 ||"),
    ("fixed flag not required",
     "#define __ACPICONFORM_REQUIRED (INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_FIXED)",
     "#define __ACPICONFORM_REQUIRED (INTERRUPT_ACPICONFORM_PRESENT)"),
    ("hook refusal changed", "                query->Line, query->AcpiConform, status);\n        return status;",
     "                query->Line, query->AcpiConform, status);\n        return OS_ENOTSUPPORTED;"),
    ("owner of the GSIV line not checked",
     "    status = __ValidateLineControllerLine(controller->Id, line);\n    if (status != OS_EOK) {\n"
     "        return status;\n    }\n\n    *idOut = controller->Id;", "    *idOut = controller->Id;"),
    ("GSIV line without controller accepted", "    controller = GetInterruptControllerByLine(line);\n"
     "    if (controller == NULL) {", "    controller = GetInterruptControllerByLine(line);\n    if (0) {"),
    # The LateWrites value of a message backend.
    ("unknown LateWrites accepted", "    if (backend->LateWrites != InterruptMessageLateWritesArrive &&\n"
     "        backend->LateWrites != InterruptMessageLateWritesDropped) {", "    if (0) {"),
    ("Dropped refused at creation", " &&\n        backend->LateWrites != InterruptMessageLateWritesDropped) {", ") {"),
    ("query answers Arrive", "    return controller->Message.Backend.LateWrites;",
     "    return InterruptMessageLateWritesArrive;"),
    ("query answers Dropped", "    return controller->Message.Backend.LateWrites;",
     "    return InterruptMessageLateWritesDropped;"),
    # Cascade controllers (docs/brcm-l2-interrupts-design.md, L2 and L3).
    ("cascade controller with ID 0 accepted",
     "    if (id == UUID_INVALID) {\n        WARNING(\"CreateInterruptCascadeController",
     "    if (0) {\n        WARNING(\"CreateInterruptCascadeController"),
    ("cascade controller without Resolve accepted", "    if (operations == NULL || operations->Resolve == NULL ||",
     "    if (operations == NULL ||"),
    ("cascade controller without SetEnabled or Release accepted",
     "operations->SetEnabled == NULL || operations->Release == NULL) {", "0) {"),
    ("cascade controller with a taken ID accepted", "        if (controller->Id == cascade->Id) {",
     "        if (0) {"),
    ("cascade controller over taken lines accepted",
     "        if (first <= cascadeLast && cascadeFirst <= first + count - 1) {", "        if (0) {"),
    ("cascade controller over the first taken line accepted",
     "        if (first <= cascadeLast && cascadeFirst <= first + count - 1) {",
     "        if (first < cascadeLast && cascadeFirst <= first + count - 1) {"),
    ("cascade controller next to taken lines refused",
     "        if (first <= cascadeLast && cascadeFirst <= first + count - 1) {",
     "        if (first <= cascadeLast + 1 && cascadeFirst <= first + count) {"),
    ("cascade controller owns no lines",
     "    if (controller->Type == SystemInterruptControllerCascade) {\n        *firstLineOut",
     "    if (0) {\n        *firstLineOut"),
    ("cascade controller not found by its ID", "    cascade = __FindCascadeController(controllerId);",
     "    cascade = NULL;"),
    ("cascade line not counted from the first line",
     "    *systemLineOut = controller->Cascade.InterruptLineBase + line;", "    *systemLineOut = line;"),
    ("cascade line past the count accepted", "line >= controller->Cascade.NumberOfInterruptLines) {",
     "line > controller->Cascade.NumberOfInterruptLines) {"),
    ("negative cascade line accepted",
     "    if (line < 0 || line >= controller->Cascade.NumberOfInterruptLines) {",
     "    if (line >= controller->Cascade.NumberOfInterruptLines) {"),
    ("architecture check runs for cascade lines",
     "    if (cascade != NULL) {\n        return __ValidateCascadeLine(cascade, line, systemLineOut);",
     "    if (cascade != NULL && InterruptValidateFixedLine(line) == OS_EOK) {\n"
     "        return __ValidateCascadeLine(cascade, line, systemLineOut);"),
    ("line controller check accepts a cascade line", "controller->Type != SystemInterruptControllerLine || ", ""),
    ("cascade line resolved by the architecture",
     "        if (controller != NULL && controller->Type == SystemInterruptControllerCascade) {\n"
     "            cascade = controller;", "        if (0) {\n            cascade = controller;"),
    ("software interrupt resolved by a cascade controller", "    if (!(flags & INTERRUPT_SOFT)) {\n"
     "        controller = GetInterruptControllerByLine(descriptor->Line);", "    {\n"
     "        controller = GetInterruptControllerByLine(descriptor->Line);"),
    ("cascade line enabled by the architecture",
     "    if (resource->Controller->Type == SystemInterruptControllerCascade) {\n"
     "        return __SetCascadeLineEnabled(resource, enable);",
     "    if (0) {\n        return __SetCascadeLineEnabled(resource, enable);"),
    ("cascade line never released", "    if (resource->Controller->Type == SystemInterruptControllerCascade) {\n"
     "        return __ReleaseCascadeLine(resource);", "    if (0) {\n        return __ReleaseCascadeLine(resource);"),
    ("cascade operations given the system line",
     "    return resource->Line - resource->Controller->Cascade.InterruptLineBase;", "    return resource->Line;"),
    ("failed cascade enable hidden", "              resource->Controller->Id, __CascadeLine(resource), enable, status);\n"
     "    }\n    return status;", "              resource->Controller->Id, __CascadeLine(resource), enable, status);\n"
     "    }\n    return OS_EOK;"),
    ("failed cascade release hidden", "              resource->Controller->Id, __CascadeLine(resource), status);\n"
     "    }\n    return status;", "              resource->Controller->Id, __CascadeLine(resource), status);\n"
     "    }\n    return OS_EOK;"),
)

# Mutations of priv.c: the capability each interrupt system call checks. Each
# entry names the function, and the change is made inside that function only.
# The resolve calls and the bus calls need interrupt-host and nothing more.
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
    # The acknowledge of a one-shot line goes through the owner check of row
    # 19, and the system call accepts the flag (docs/interrupt-oneshot-design.md).
    + [("ScInterruptEnable skips the owner check", "ScInterruptEnable",
        "    oserr = __CheckInterruptOwner(handle);\n    if (oserr != OS_EOK) {\n        return oserr;\n    }\n", ""),
       ("allocation refuses the one-shot flag", "__CopyAndVerifyGroupRequest",
        "~(INTERRUPT_EXCLUSIVE | INTERRUPT_ONESHOT)", "~INTERRUPT_EXCLUSIVE")]
)

# Mutations of libddk's interrupt.c: the flag and DeviceInterruptAcknowledge.
DDK_SOURCE = ROOT / "librt/libddk/interrupts/interrupt.c"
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
LOCKED_RESERVE = ("    SpinlockAcquireIrq(&g_interruptTableLock);\n    status = __ReserveTableEntry(index, &slot);\n"
                  "    if (status != OS_EOK) {\n        SpinlockReleaseIrq(&g_interruptTableLock);\n"
                  "        goto rollback;\n    }\n    \n    // Retired handlers")


def flags(size):
    result = [os.environ.get("CC", "clang"), "-std=c11", "-fms-extensions", "-DKERNELAPI=", "-DKERNELABI=",
              "-DSERVICEAPI=", "-DSERVICEABI=", "-D__time64_t=int64_t", "-DNDEBUG", "-Wno-macro-redefined",
              "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
              "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g",
              "-DINTERRUPT_TEST_TABLE_SIZE=" + str(size)]
    for include in ("kernel/include", "boot/include", "librt/libc/include", "librt/libos/include",
                    "librt/libddk/include", "librt/libds/include", "librt/libgracht/include",
                    "librt/libacpi/source/include"):
        result += ["-I", str(ROOT / include)]
    return result


def build_and_run(output, name, size, source=None, capture=False, group_source=None, ic_source=None,
                  chain_source=None, priv_source=None, ddk_source=None):
    binary = output / name
    command = flags(size)
    if ddk_source is not None:
        # The copy includes "private.h" from the folder of the original.
        command += ["-I", str(DDK_SOURCE.parent), '-DDDK_INTERRUPT_SOURCE="' + ddk_source.as_posix() + '"']
    if source is not None:
        command.append('-DINTERRUPTS_SOURCE="' + source.as_posix() + '"')
    if group_source is not None:
        command.append('-DGROUP_SOURCE="' + group_source.as_posix() + '"')
    if ic_source is not None:
        command.append('-DIC_SOURCE="' + ic_source.as_posix() + '"')
    if chain_source is not None:
        command.append('-DCHAIN_SOURCE="' + chain_source.as_posix() + '"')
    if priv_source is not None:
        command.append('-DPRIV_SOURCE="' + priv_source.as_posix() + '"')
    subprocess.run(command + [str(ROOT / "testing/interrupt_registration_test.c"), "-o", str(binary)],
                   check=True)
    environment = dict(os.environ)
    environment["ASAN_OPTIONS"] = environment.get("ASAN_OPTIONS", "") + ":detect_leaks=0"
    return subprocess.run([str(binary)], capture_output=capture, text=True, env=environment, timeout=120)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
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
        original = SOURCE.read_text()
        for name, before, after in MUTATIONS:
            assert original.count(before) == 1, name
            mutant = original.replace(before, after, 1)
            if name == "reserve after the table lock is taken":
                assert mutant.count(LOCKED_ANCHOR) == 1, name
                mutant = mutant.replace(LOCKED_ANCHOR, LOCKED_RESERVE, 1)
            path = output / "interrupts_mutant.c"
            path.write_text(mutant)
            result = build_and_run(output, "interrupt-table-mutant", MUTATION_SIZE, path, capture=True)
            if result.returncode == 0:
                raise RuntimeError("Mutation was not detected: " + name)
            print("Interrupt table: " + name + " mutation rejected")
        original = GROUP_SOURCE.read_text()
        for name, before, after in GROUP_MUTATIONS:
            assert original.count(before) == 1, name
            path = output / "group_mutant.c"
            path.write_text(original.replace(before, after, 1))
            result = build_and_run(output, "interrupt-group-mutant", MUTATION_SIZE, capture=True,
                                   group_source=path)
            if result.returncode == 0:
                raise RuntimeError("Mutation was not detected: " + name)
            print("Interrupt groups: " + name + " mutation rejected")
        original = IC_SOURCE.read_text()
        for name, before, after in IC_MUTATIONS:
            assert original.count(before) == 1, name
            path = output / "ic_mutant.c"
            path.write_text(original.replace(before, after, 1))
            result = build_and_run(output, "interrupt-ic-mutant", MUTATION_SIZE, capture=True, ic_source=path)
            if result.returncode == 0:
                raise RuntimeError("Mutation was not detected: " + name)
            print("Interrupt controllers: " + name + " mutation rejected")
        original = CHAIN_SOURCE.read_text()
        for name, before, after in CHAIN_MUTATIONS:
            assert original.count(before) == 1, name
            path = output / "chain_mutant.c"
            path.write_text(original.replace(before, after, 1))
            result = build_and_run(output, "interrupt-chain-mutant", MUTATION_SIZE, capture=True,
                                   chain_source=path)
            if result.returncode == 0:
                raise RuntimeError("Mutation was not detected: " + name)
            print("Bus callbacks: " + name + " mutation rejected")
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
