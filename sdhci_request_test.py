"""Check the SDHCI request engine, interrupt handling, polling and worker."""
import argparse
import os
from pathlib import Path
import shutil
import signal
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
STORAGE = ROOT / "modules/storage"
# Sources linked into the test, relative to modules/storage. The time
# helpers of ddk/time.h and usched are replaced by the fake clock in
# sdhci_fake_host.inc.
TEST_SOURCES = ("sdhci/variants/standard.c", "sdhci/pci.c",
                "sdhci/controller.c", "sdhci/access.c", "sdhci/bus.c", "sdhci/capabilities.c", "sdhci/dma.c",
                "sdhci/adma.c", "sdhci/request.c", "sdhci/tuning.c", "sdhci/diagnostics.c", "sdhci/interrupt.c", "sdhci/worker.c",
                "sdhci/event.c")
# Sources and headers that must also build for every Vali target.
TARGET_SOURCES = TEST_SOURCES
HEADERS = ("sdhci/request.h", "sdhci/interrupt.h", "sdhci/worker.h", "sdhci/controller.h", "sdhci/event.h",
           "sdhci/diagnostics.h", "sdhci/tuning.h")

# Each mutation must make an assertion in sdhci_request_test.c fail. The path
# is relative to modules/storage, inside a copy of the source tree.
MUTATIONS = (
    ("tuning command written without data present", "sdhci/request.c",
     "    command->CommandBits = __EncodeCommand(request->Opcode, request->ResponseType, request->Direction != SDDataNone);",
     "    command->CommandBits = __EncodeCommand(request->Opcode, request->ResponseType, command->HasData);"),
    ("tuning block read with DMA", "sdhci/request.c",
     "        return SDHCI_TRANSFER_READ;",
     "        return SDHCI_TRANSFER_READ | SDHCI_TRANSFER_DMA;"),
    ("tuning block size not written", "sdhci/request.c",
     "    if (!command->HasData && !command->IsTuning) {",
     "    if (!command->HasData) {"),
    ("tuning command waits for the DAT lines", "sdhci/request.c",
     "    if (!command->IsStop && (command->HasData || SDResponseHasBusy(command->ResponseType))) {",
     "    if (!command->IsStop && (command->HasData || command->IsTuning ||\n"
     "        SDResponseHasBusy(command->ResponseType))) {"),
    ("tuning begun before the CMD line is free", "sdhci/request.c",
     "    if (!__LinesFree(controller)) {\n        return;\n    }\n\n    // The tuning begins",
     "    if (state->Command.IsTuning && state->Tuning.State == SDHCITuningIdle &&\n"
     "        SDHCITuningBegin(controller) != OS_EOK) {\n        return;\n    }\n"
     "    if (!__LinesFree(controller)) {\n        return;\n    }\n\n    // The tuning begins"),
    ("tuning success without Sampling Clock Select", "sdhci/tuning.c",
     "        if ((value & SDHCI_HOST_CONTROL2_TUNED_CLOCK) != 0) {",
     "        if (true) {"),
    ("tuning sends 41 commands", "sdhci/tuning.h",
     "#define SDHCI_TUNING_COMMAND_LIMIT    40U",
     "#define SDHCI_TUNING_COMMAND_LIMIT    41U"),
    ("tuning bits left set by an abort", "sdhci/tuning.c",
     "    value &= (uint16_t)~(SDHCI_HOST_CONTROL2_EXEC_TUNING | SDHCI_HOST_CONTROL2_TUNED_CLOCK);",
     "    value &= (uint16_t)~SDHCI_HOST_CONTROL2_TUNED_CLOCK;"),
    ("tuning not aborted by the recovery", "sdhci/request.c",
     "    if (controller->Request.Tuning.State == SDHCITuningRunning) {",
     "    if (false) {"),
    ("no CMD12 after a tuning block that did not arrive", "sdhci/request.c",
     "    return state->Command.IsTuning && state->Phase == SDHCIPhaseTuningBlock &&\n"
     "        state->Command.Opcode == SDHCI_TUNING_OPCODE_MMC;",
     "    return false;"),
    ("line reset after a tuning without a sampling point", "sdhci/request.c",
     "    __RecordFailure(controller, OS_EDEVFAULT, 0);\n    request->Result.HardwareStopped = true;\n    __Finish(controller);",
     "    (void)request;\n    __RecordFailure(controller, OS_EDEVFAULT, 0);\n    __Recover(controller);"),
    ("tuning block wait of the command timeout", "sdhci/request.c",
     "    state->DeadlineUs = nowUs + SDHCI_TUNING_BLOCK_TIMEOUT_US;",
     "    state->DeadlineUs = nowUs + state->Active->CommandTimeoutUs;"),
    ("whole tuning not limited by DataTimeoutUs", "sdhci/request.c",
     "    if (state->Command.IsTuning && state->TuningDeadlineUs < state->DeadlineUs) {",
     "    if (false) {"),
    ("tuning block timeout reported as a software deadline", "sdhci/request.c",
     "    if (state->Phase == SDHCIPhaseTuningBlock && state->DeadlineUs < state->TuningDeadlineUs) {",
     "    if (false) {"),
    ("status enable not limited during tuning", "sdhci/interrupt.c",
     "    status = SDHCIWrite32(controller, SDHCI_INTERRUPT_ENABLE, SDHCI_INT_TUNING_BLOCK);",
     "    status = SDHCIWrite32(controller, SDHCI_INTERRUPT_ENABLE, SDHCI_INT_TUNING_BLOCK | SDHCI_INT_HANDLED);"),
    ("card detect signal kept during tuning", "sdhci/interrupt.c",
     "    if (controller->Interrupt.Mode == SDHCIInterruptModeTuning) {\n        return 0;\n    }",
     "    if (false) {\n        return 0;\n    }"),
    ("status enable not restored after tuning", "sdhci/interrupt.c",
     "    return SDHCIWrite32(controller, SDHCI_INTERRUPT_ENABLE, controller->Interrupt.Masks.StatusEnable);\n}",
     "    return OS_EOK;\n}"),
    ("card change during tuning not looked for", "sdhci/tuning.c",
     "    SDHCICardDetectRecheck(controller);\n    return OS_EOK;",
     "    return OS_EOK;"),
    ("card bit latched before tuning dropped", "sdhci/interrupt.c",
     "    atomic_fetch_or(&controller->Interrupt.Shared.Pending, latched);\n",
     ""),
    ("card detect writes the enables during tuning", "sdhci/interrupt.c",
     "    if (controller->Interrupt.Mode == SDHCIInterruptModeTuning) {\n        return OS_EOK;\n    }",
     "    if (false) {\n        return OS_EOK;\n    }"),
    ("removal found by the end of tuning ignored", "sdhci/request.c",
     "    if (!SDHCICardDetectAllowsRequests(controller) &&\n"
     "        (controller->Request.Active->Result.TransportErrors & SD_TRANSPORT_CARD_REMOVED) == 0) {",
     "    if (false) {"),
    ("removal found after a tuned host ignored", "sdhci/request.c",
     "    // present state, and a removal it found ends the request as removed.\n"
     "    if (!SDHCICardDetectAllowsRequests(controller)) {",
     "    // present state, and a removal it found ends the request as removed.\n"
     "    if (false) {"),
    ("diagnostics of a tuning without host control 2", "sdhci/diagnostics.c",
     "    if (request->Direction == SDDataTuning) {\n        ERROR(",
     "    if (false) {\n        ERROR("),
    ("command register written before the argument", "sdhci/request.c",
     "    status = SDHCIWrite32(controller, SDHCI_ARGUMENT, state->Command.Argument);\n"
     "    if (status != OS_EOK) {\n"
     "        return status;\n"
     "    }\n"
     "\n"
     "    // Transfer mode and command in one 32-bit write, which BCM2711 needs.\n"
     "    // The command half is the upper half, so the write that starts the\n"
     "    // command is also the last one.\n"
     "    word = state->Command.TransferMode | ((uint32_t)state->Command.CommandBits << SDHCI_COMMAND_WORD_SHIFT);\n"
     "    return SDHCIWrite32(controller, SDHCI_TRANSFER_MODE_COMMAND, word);",
     "    word = state->Command.TransferMode | ((uint32_t)state->Command.CommandBits << SDHCI_COMMAND_WORD_SHIFT);\n"
     "    status = SDHCIWrite32(controller, SDHCI_TRANSFER_MODE_COMMAND, word);\n"
     "    if (status != OS_EOK) {\n"
     "        return status;\n"
     "    }\n"
     "    return SDHCIWrite32(controller, SDHCI_ARGUMENT, state->Command.Argument);"),
    ("success reported when an error bit is in the same snapshot", "sdhci/request.c",
     "    if ((seen & SDHCI_INT_HANDLED_ERRORS) != 0) {\n"
     "        __OnCommandFailed(controller, seen & SDHCI_INT_HANDLED_ERRORS);\n"
     "        return;\n"
     "    }\n"
     "    if ((seen & SDHCI_INT_TRANSFER_COMPLETE) != 0) {\n"
     "        __OnTransferComplete(controller);\n"
     "    }",
     "    if ((seen & SDHCI_INT_TRANSFER_COMPLETE) != 0) {\n"
     "        __OnTransferComplete(controller);\n"
     "        return;\n"
     "    }\n"
     "    if ((seen & SDHCI_INT_HANDLED_ERRORS) != 0) {\n"
     "        __OnCommandFailed(controller, seen & SDHCI_INT_HANDLED_ERRORS);\n"
     "    }"),
    ("HardwareStopped set without the line reset completing", "sdhci/request.c",
     "    status = SDHCIBusResetLines(controller);\n"
     "    SDHCIDiagnosticsReport(controller, &diagnostics, status == OS_EOK);\n"
     "    if (status != OS_EOK) {",
     "    status = SDHCIBusResetLines(controller);\n"
     "    SDHCIDiagnosticsReport(controller, &diagnostics, status == OS_EOK);\n"
     "    result->HardwareStopped = true;\n"
     "    if (status != OS_EOK) {"),
    ("Complete called from inside Submit", "sdhci/request.c",
     "    __Accept(controller, request);\n"
     "    return OS_EOK;",
     "    __Accept(controller, request);\n"
     "    request->Complete(request);\n"
     "    return OS_EOK;"),
    ("fast handler acknowledges with a read-modify-write of all bits", "sdhci/interrupt.c",
     "    if (interruptTable->WriteIoSpace(registers, SDHCI_INTERRUPT_STATUS, status, sizeof(uint32_t)) != OS_EOK) {",
     "    if (interruptTable->WriteIoSpace(registers, SDHCI_INTERRUPT_STATUS,\n"
     "            interruptTable->ReadIoSpace(registers, SDHCI_INTERRUPT_STATUS, sizeof(uint32_t)),\n"
     "            sizeof(uint32_t)) != OS_EOK) {"),
    ("fence does not wait for running fast handlers", "sdhci/interrupt.c",
     "        if (atomic_load(&controller->Interrupt.Shared.Running) == 0) {",
     "        if (true) {"),
    ("polled wait never slows down after 2 ms", "sdhci/request.c",
     "    return SDHCI_POLL_SLOW_INTERVAL_US;\n}",
     "    return SDHCI_POLL_FAST_INTERVAL_US;\n}"),
    ("engine CMD12 waits for data inhibit", "sdhci/request.c",
     "    if (!command->IsStop && (command->HasData || SDResponseHasBusy(command->ResponseType))) {",
     "    if (command->HasData || SDResponseHasBusy(command->ResponseType) || command->IsStop) {"),
    ("equal due times run out of arrival order", "sdhci/worker.c",
     "while (*link != NULL && (*link)->HostDueUs <= work->HostDueUs) {",
     "while (*link != NULL && (*link)->HostDueUs < work->HostDueUs) {"),
    ("signals armed while a write delay applies", "sdhci/request.c",
     "    if (!state->Polled) {\n"
     "        status = SDHCIInterruptArm(controller);",
     "    if (true) {\n"
     "        status = SDHCIInterruptArm(controller);"),
    ("raised event counter counted as a failed signal", "sdhci/interrupt.c",
     "    if (signalStatus != OS_EOK && signalStatus != OS_EINCOMPLETE) {",
     "    if (signalStatus != OS_EOK) {"),
    ("worker join without a place for the exit code", "sdhci/worker.c",
     "    if (usched_job_join(worker->Job, &exitCode) != 0) {",
     "    (void)exitCode;\n"
     "    if (usched_job_join(worker->Job, NULL) != 0) {"),
    ("fence drops a saved card change", "sdhci/interrupt.c",
     "    (void)SDHCIInterruptTake(controller);\n    return OS_EOK;",
     "    atomic_store(&controller->Interrupt.Shared.Pending, 0);\n    return OS_EOK;"),
    ("card change reported without a debounce", "sdhci/event.c",
     "    if (nowUs - cardDetect->StableSinceUs >= SDHCI_CARD_DEBOUNCE_US) {",
     "    if (true) {"),
    ("event delivered at once from inside the caller", "sdhci/event.c",
     "    events->Count++;\n}",
     "    events->Count++;\n    SDHCIEventDeliver(controller);\n}"),
    ("both card detect directions enabled at once", "sdhci/event.c",
     "    watchBit = present ? SDHCI_INT_CARD_REMOVAL : SDHCI_INT_CARD_INSERTION;",
     "    watchBit = SDHCI_INT_CARD_DETECT;"),
    ("removal followed by insertion merged into nothing", "sdhci/event.c",
     "    if (cardDetect->Present && cardDetect->RemovalSeen) {\n        __Report(controller, false);",
     "    if (false) {\n        __Report(controller, false);"),
    ("card change during a full reset not looked for", "sdhci/bus.c",
     "    SDHCICardDetectRecheck(controller);\n    return OS_EOK;",
     "    return OS_EOK;"),
    ("removal does not end the accepted request", "sdhci/request.c",
     "    // card. A removal wins over anything else in the same snapshot.\n"
     "    if (!SDHCICardDetectAllowsRequests(controller)) {\n        __OnCardRemoved(controller);",
     "    // card. A removal wins over anything else in the same snapshot.\n"
     "    if (false) {\n        __OnCardRemoved(controller);"),
    ("CMD12 started for a removed card", "sdhci/request.c",
     " &&\n        (state->Active->Result.TransportErrors & SD_TRANSPORT_CARD_REMOVED) == 0;",
     ";"),
    ("removal settle not postponed while a request is accepted", "sdhci/event.c",
     "    if (controller->Request.Active != NULL && !SDHCICardDetectAllowsRequests(controller)) {",
     "    if (false) {"),
    ("card bits read only after the status enable write", "sdhci/interrupt.c",
     "    latched = SDHCIRead32(controller, SDHCI_INTERRUPT_STATUS) & SDHCI_INT_CARD_DETECT;\n"
     "    *latchedOut = latched;\n"
     "    status = SDHCIWrite32(controller, SDHCI_INTERRUPT_ENABLE",
     "    latched = 0;\n"
     "    status = SDHCIWrite32(controller, SDHCI_INTERRUPT_ENABLE"),
    ("a command without an answer logged as an error", "sdhci/diagnostics.c",
     "    if (__IsPlainNoAnswer(&request->Result, stopProven)) {",
     "    if (__IsPlainNoAnswer(&request->Result, stopProven) && false) {"),
    ("no answer traced without the stop proof", "sdhci/diagnostics.c",
     "    return stopProven && result->Status == OS_ETIMEOUT &&",
     "    return (stopProven || true) && result->Status == OS_ETIMEOUT &&"),
    ("any timeout traced as a command without an answer", "sdhci/diagnostics.c",
     "           result->TransportErrors == SD_TRANSPORT_COMMAND_TIMEOUT;\n}",
     "           (result->TransportErrors & SD_TRANSPORT_COMMAND_TIMEOUT) != 0;\n}"),
    ("deadline counts without waiting for running fast handlers", "sdhci/request.c",
     "    status = SDHCIInterruptWaitForHandlers(controller);\n"
     "    if (status != OS_EOK) {\n"
     "        ERROR(\"SDHCI %u: waiting for the fast interrupt handler",
     "    status = OS_EOK;\n"
     "    if (status != OS_EOK) {\n"
     "        ERROR(\"SDHCI %u: waiting for the fast interrupt handler"),
    ("deadline counts without taking the saved bits after the wait", "sdhci/request.c",
     "        handlerBits = SDHCIInterruptTake(controller);",
     "        handlerBits = 0;"),
    ("saved bits taken before the wait for running fast handlers", "sdhci/request.c",
     "    status = SDHCIInterruptWaitForHandlers(controller);\n"
     "    if (status != OS_EOK) {\n"
     "        ERROR(\"SDHCI %u: waiting for the fast interrupt handler at the deadline of CMD%u failed: %u\",\n"
     "            controller->Device->Id, opcode, status);\n"
     "    } else {\n"
     "        handlerBits = SDHCIInterruptTake(controller);\n"
     "    }",
     "    handlerBits = SDHCIInterruptTake(controller);\n"
     "    status = SDHCIInterruptWaitForHandlers(controller);\n"
     "    if (status != OS_EOK) {\n"
     "        ERROR(\"SDHCI %u: waiting for the fast interrupt handler at the deadline of CMD%u failed: %u\",\n"
     "            controller->Device->Id, opcode, status);\n"
     "        handlerBits = 0;\n"
     "    }"),
    ("late handler bits logged as a lost interrupt", "sdhci/request.c",
     "    if (lostBits != 0) {",
     "    if ((lostBits | handlerBits) != 0) {"),
    ("bit seen by the register read and by a handler logged as a lost interrupt", "sdhci/request.c",
     "    lostBits = registerBits & ~handlerBits;",
     "    lostBits = registerBits;"),
    ("failed event sent for every failed reset", "sdhci/event.c",
     "    if (controller->Health == SDHCIHealthFailed) {\n        return;\n    }\n    controller->Health = SDHCIHealthFailed;",
     "    controller->Health = SDHCIHealthFailed;"),
    ("wait for fast handlers gives up after 10 ms", "sdhci/interrupt.h",
     "#define SDHCI_HANDLER_DRAIN_TIMEOUT_US 500000U",
     "#define SDHCI_HANDLER_DRAIN_TIMEOUT_US 10000U"),
    ("failed busy wait in the wait for fast handlers not logged", "sdhci/interrupt.c",
     "        if (status != OS_EOK) {\n"
     "            ERROR(\"SDHCI %u: the busy wait for a fast interrupt handler to return failed: %u\",\n"
     "                controller->Device->Id, status);\n"
     "            return status;\n"
     "        }",
     "        if (status != OS_EOK) {\n"
     "            return status;\n"
     "        }"),
    ("next request written in the step that completed the last one", "sdhci/request.c",
     "    return state->Active != NULL && state->RequestNumber == requestNumber;",
     "    (void)requestNumber;\n    return state->Active != NULL;"),
    ("card detect switched off after a failed debounce schedule", "sdhci/event.c",
     "        __EnterFailed(controller);\n    }\n}",
     "        cardDetect->State = SDHCICardDetectOff;\n    }\n}"),
    ("busy line read for the engine's CMD12 at its deadline", "sdhci/request.c",
     "    if (state->Command.IsStop) {\n"
     "        __RecordStopFailure(controller, OS_ETIMEOUT);\n"
     "        __Recover(controller);\n"
     "        return;\n"
     "    }\n"
     "\n"
     "    if (state->Phase == SDHCIPhaseTransfer && __CardHoldsBusy(controller)) {\n"
     "        transport = SD_TRANSPORT_BUSY_TIMEOUT;\n"
     "    }\n",
     "    if (state->Phase == SDHCIPhaseTransfer && __CardHoldsBusy(controller)) {\n"
     "        transport = SD_TRANSPORT_BUSY_TIMEOUT;\n"
     "    }\n"
     "    if (state->Command.IsStop) {\n"
     "        __RecordStopFailure(controller, OS_ETIMEOUT);\n"
     "        __Recover(controller);\n"
     "        return;\n"
     "    }\n"),
    ("failed controller not logged", "sdhci/event.c",
     "    controller->Health = SDHCIHealthFailed;\n    ERROR(",
     "    controller->Health = SDHCIHealthFailed;\n    if (false) ERROR("),
    ("unconfigured controller refused without a log line", "sdhci/request.c",
     "        WARNING(\"SDHCI %u: CMD%u refused, the controller is not set up\", controller->Device->Id,\n"
     "            request->Opcode);\n",
     ""),
    ("deferred path empties the saved bits", "sdhci/interrupt.c",
     "    // The saved bits stay in Pending for the worker, see interrupt.h.\n",
     "    (void)atomic_fetch_and(&interrupt->Shared.Pending, SDHCI_INT_CARD_DETECT);\n"),
    ("start registers the interrupt after DeviceStart", "sdhci/controller.c",
     "    status = SDHCIInterruptSetup(controller, eventDescriptor);\n"
     "    if (status != OS_EOK) {\n"
     "        ERROR(\"SDHCI %u: setting up the interrupt failed: %u\", controller->Device->Id, status);\n"
     "        return status;\n"
     "    }\n"
     "\n"
     "    status = DeviceSetStage(controller->Device->Id, DeviceStart);\n"
     "    if (status != OS_EOK) {\n"
     "        ERROR(\"SDHCI %u: DeviceStart failed: %u\", controller->Device->Id, status);\n"
     "        return status;\n"
     "    }\n",
     "    status = DeviceSetStage(controller->Device->Id, DeviceStart);\n"
     "    if (status != OS_EOK) {\n"
     "        ERROR(\"SDHCI %u: DeviceStart failed: %u\", controller->Device->Id, status);\n"
     "        return status;\n"
     "    }\n"
     "    status = SDHCIInterruptSetup(controller, eventDescriptor);\n"
     "    if (status != OS_EOK) {\n"
     "        ERROR(\"SDHCI %u: setting up the interrupt failed: %u\", controller->Device->Id, status);\n"
     "        return status;\n"
     "    }\n"),
    ("tuning accepted at HS400 with enhanced strobe", "sdhci/request.c",
     "    if ((SDBusTimingBit(controller->Bus.Settings.Timing) & limits->TuningTimings) == 0) {",
     "    if ((SDBusTimingBit(controller->Bus.Settings.Timing) &\n"
     "        (limits->TuningTimings | SD_HOST_TIMING_MMC_HS400_ES)) == 0) {"),
    ("tuning timings left empty", "sdhci/capabilities.c",
     "    limits->TuningTimings = __DeriveTuningTimings(capabilities, limits->Timings);",
     "    limits->TuningTimings = __DeriveTuningTimings(capabilities, 0);"),
    ("HS400 with enhanced strobe in the tuning timings", "sdhci/capabilities.c",
     "    uint32_t tuningTimings = SD_HOST_TIMING_MMC_HS200 | SD_HOST_TIMING_SD_SDR104 | SD_HOST_TIMING_SD_DDR50;",
     "    uint32_t tuningTimings = SD_HOST_TIMING_MMC_HS200 | SD_HOST_TIMING_SD_SDR104 | SD_HOST_TIMING_SD_DDR50 |\n"
     "        SD_HOST_TIMING_MMC_HS400_ES;"),
    ("SD card tuned without CMD19", "sdhci/request.c",
     "    if (request->Opcode != SDHCI_TUNING_OPCODE_SD) {",
     "    if (false) {"),
    ("SD card tuning block of another size", "sdhci/request.c",
     "    if (request->BlockSize != SDHCI_TUNING_BLOCK_SIZE_4BIT) {\n        return \"tuning block size of an SD card",
     "    if (false) {\n        return \"tuning block size of an SD card"),
    ("SD card tuning block of 128 bytes", "sdhci/request.c",
     "    if (request->BlockSize != SDHCI_TUNING_BLOCK_SIZE_4BIT) {\n        return \"tuning block size of an SD card",
     "    if (request->BlockSize != SDHCI_TUNING_BLOCK_SIZE_4BIT &&\n"
     "        request->BlockSize != SDHCI_TUNING_BLOCK_SIZE_8BIT) {\n"
     "        return \"tuning block size of an SD card"),
    ("MMC device tuned without CMD21", "sdhci/request.c",
     "        if (request->Opcode != SDHCI_TUNING_OPCODE_MMC) {",
     "        if (false) {"),
    ("MMC tuning block of another size", "sdhci/request.c",
     "        if (request->BlockSize != SDHCI_TUNING_BLOCK_SIZE_4BIT &&\n"
     "            request->BlockSize != SDHCI_TUNING_BLOCK_SIZE_8BIT) {",
     "        if (false) {"),
    ("tuning command checked without the device kind", "sdhci/request.c",
     "    return __CheckTuningCommand(controller->Bus.Settings.Device, request);",
     "    return __CheckTuningCommand(SDBusDeviceMmc, request);"),
    ("tuning command not checked", "sdhci/request.c",
     "    return __CheckTuningCommand(controller->Bus.Settings.Device, request);",
     "    (void)__CheckTuningCommand;\n    return NULL;"),
    ("SDR104 not in the tuning timings", "sdhci/capabilities.c",
     "SD_HOST_TIMING_MMC_HS200 | SD_HOST_TIMING_SD_SDR104 | SD_HOST_TIMING_SD_DDR50;",
     "SD_HOST_TIMING_MMC_HS200 | SD_HOST_TIMING_SD_DDR50;"),
    ("SDR50 tuned on a host that does not ask for it", "sdhci/capabilities.c",
     "    if (capabilities->Sdr50NeedsTuning) {",
     "    if (capabilities->Sdr50NeedsTuning || true) {"),
    ("CMD12 after a CMD19 block that did not arrive", "sdhci/request.c",
     "    return state->Command.IsTuning && state->Phase == SDHCIPhaseTuningBlock &&\n"
     "        state->Command.Opcode == SDHCI_TUNING_OPCODE_MMC;",
     "    return state->Command.IsTuning && state->Phase == SDHCIPhaseTuningBlock;"),
    ("no CMD12 after a CMD21 block that did not arrive", "sdhci/request.c",
     "        state->Command.Opcode == SDHCI_TUNING_OPCODE_MMC;",
     "        state->Command.Opcode == SDHCI_TUNING_OPCODE_SD;"),
    ("no pause between two CMD19", "sdhci/request.c",
     "    if (state->Command.Opcode == SDHCI_TUNING_OPCODE_SD) {\n        __EnterTuningPause",
     "    if (false) {\n        __EnterTuningPause"),
    ("pause between two CMD21", "sdhci/request.c",
     "    if (state->Command.Opcode == SDHCI_TUNING_OPCODE_SD) {\n        __EnterTuningPause",
     "    if (true) {\n        __EnterTuningPause"),
    ("tuning pause ends at once", "sdhci/request.c",
     "    if (nowUs < state->WaitStartUs + SDHCI_TUNING_PAUSE_US) {",
     "    if (nowUs < state->WaitStartUs) {"),
    ("tuning pause of zero", "sdhci/tuning.h",
     "#define SDHCI_TUNING_PAUSE_US         1000U",
     "#define SDHCI_TUNING_PAUSE_US         0U"),
    ("worker not woken at the end of the tuning pause", "sdhci/request.c",
     "        state->NextCheckUs = state->WaitStartUs + SDHCI_TUNING_PAUSE_US;",
     "        state->NextCheckUs = SDHCI_WAKE_NEVER;"),
    ("whole tuning not limited during the pause", "sdhci/request.c",
     "    state->WaitStartUs = nowUs;\n    state->DeadlineUs = state->TuningDeadlineUs;",
     "    state->WaitStartUs = nowUs;\n    state->DeadlineUs = UINT64_MAX;"),
    ("re-tuning event not watched after a tuning", "sdhci/tuning.c",
     "    if (!controller->Capabilities.RetuneInterrupt) {\n        return OS_EOK;\n    }",
     "    if (true) {\n        return OS_EOK;\n    }"),
    ("re-tuning event watched in polling mode", "sdhci/interrupt.c",
     "    if (interrupt->State == SDHCIInterruptNotSetUp || SDHCIInterruptNeedsPolling(controller)) {",
     "    if (interrupt->State == SDHCIInterruptNotSetUp) {"),
    ("re-tuning watch kept across SetBus", "sdhci/bus.c",
     "    status = SDHCIInterruptStopRetuneWatch(controller);\n"
     "    if (status != OS_EOK) {\n"
     "        return status;\n"
     "    }\n"
     "\n"
     "    status = __ApplyBusSettings(controller, settings, &clockHz);",
     "    status = __ApplyBusSettings(controller, settings, &clockHz);"),
    ("re-tuning watch kept across a full reset", "sdhci/interrupt.c",
     "    controller->Interrupt.Masks.StatusEnable &= ~SDHCI_INT_RETUNING;\n"
     "    controller->Interrupt.Masks.SignalEnable &= ~SDHCI_INT_RETUNING;\n",
     ""),
    ("re-tuning watch kept by a new tuning", "sdhci/tuning.c",
     "    status = SDHCIInterruptStopRetuneWatch(controller);\n"
     "    if (status != OS_EOK) {\n"
     "        return status;\n"
     "    }\n"
     "\n"
     "    // Execute Tuning",
     "    // Execute Tuning"),
    ("re-tuning watch ended after the enables are limited", "sdhci/tuning.c",
     "    status = SDHCIInterruptStopRetuneWatch(controller);\n"
     "    if (status != OS_EOK) {\n"
     "        return status;\n"
     "    }\n"
     "\n"
     "    // Execute Tuning starts the procedure. The 1.8 V enable bit and the bus\n"
     "    // speed mode stay as SetBus wrote them, as in Linux's\n"
     "    // sdhci_start_tuning. In setup Sampling Clock Select is clear, because\n"
     "    // the SetBus that set the timing dropped any earlier result. A new\n"
     "    // tuning while the device runs finds it still set from the last tuning,\n"
     "    // and the write keeps it, as sdhci_start_tuning does.\n"
     "    value = SDHCIRead16(controller, SDHCI_HOST_CONTROL2);\n"
     "    status = SDHCIWrite16(controller, SDHCI_HOST_CONTROL2, value | SDHCI_HOST_CONTROL2_EXEC_TUNING);\n"
     "    if (status != OS_EOK) {\n"
     "        return status;\n"
     "    }\n"
     "    return SDHCIInterruptLimitToTuning(controller);",
     "    value = SDHCIRead16(controller, SDHCI_HOST_CONTROL2);\n"
     "    status = SDHCIWrite16(controller, SDHCI_HOST_CONTROL2, value | SDHCI_HOST_CONTROL2_EXEC_TUNING);\n"
     "    if (status != OS_EOK) {\n"
     "        return status;\n"
     "    }\n"
     "    status = SDHCIInterruptLimitToTuning(controller);\n"
     "    if (status != OS_EOK) {\n"
     "        return status;\n"
     "    }\n"
     "    return SDHCIInterruptStopRetuneWatch(controller);"),
    ("re-tuning watch kept when the worker loop ends", "sdhci/event.c",
     "    status = SDHCIInterruptStopRetuneWatch(controller);\n"
     "    if (status != OS_EOK) {\n"
     "        WARNING(\"SDHCI %u: turning the re-tuning event off failed",
     "    status = OS_EOK;\n"
     "    if (status != OS_EOK) {\n"
     "        WARNING(\"SDHCI %u: turning the re-tuning event off failed"),
    ("saved re-tuning bit dropped by the request's take", "sdhci/interrupt.c",
     "#define __WATCH_BITS (SDHCI_INT_CARD_DETECT | SDHCI_INT_RETUNING)",
     "#define __WATCH_BITS SDHCI_INT_CARD_DETECT"),
    ("card detect change drops the re-tuning watch", "sdhci/interrupt.c",
     "    uint32_t retune = controller->Interrupt.Masks.StatusEnable & SDHCI_INT_RETUNING;",
     "    uint32_t retune = 0;"),
    ("the re-tuning event waits for an idle worker", "sdhci/tuning.c",
     "    if (!SDHCIInterruptTakeRetuneBit(controller)) {",
     "    if (controller->Request.Active != NULL) {\n        return;\n    }\n"
     "    if (!SDHCIInterruptTakeRetuneBit(controller)) {"),
    ("re-tuning step left out of the worker step", "sdhci/worker.c",
     "    SDHCIRequestProcess(controller);\n    SDHCITuningProcessRetune(controller);\n",
     "    SDHCIRequestProcess(controller);\n"),
    ("re-tuning watch ended without the armed request bits", "sdhci/interrupt.c",
     "    interrupt->Masks.SignalEnable &= ~SDHCI_INT_RETUNING;\n"
     "    status = SDHCIWrite32(controller, SDHCI_INTERRUPT_SIGNAL, __SignalBits(controller));",
     "    interrupt->Masks.SignalEnable &= ~SDHCI_INT_RETUNING;\n"
     "    status = SDHCIWrite32(controller, SDHCI_INTERRUPT_SIGNAL, __WatchedSignalBits(controller));"),
    ("re-tuning event after the watch ended", "sdhci/tuning.c",
     "    if (!SDHCIInterruptWatchesRetune(controller)) {\n        TRACE(",
     "    if (false) {\n        TRACE("),
    ("re-tuning watch not ended by its event", "sdhci/tuning.c",
     "    status = SDHCIInterruptStopRetuneWatch(controller);\n"
     "    if (status != OS_EOK) {\n"
     "        SDHCIEventMarkFailed(controller, \"ending the re-tuning watch failed\", status);",
     "    status = OS_EOK;\n"
     "    if (status != OS_EOK) {\n"
     "        SDHCIEventMarkFailed(controller, \"ending the re-tuning watch failed\", status);"),
    ("fast handler leaves the re-tuning signal on", "sdhci/interrupt.c",
     "    if ((status & SDHCI_INT_RETUNING) != 0) {\n        signal =",
     "    if (false) {\n        signal ="),
    ("fast handler masks the re-tuning signal with the first read", "sdhci/interrupt.c",
     "        signal = (uint32_t)interruptTable->ReadIoSpace(registers, SDHCI_INTERRUPT_SIGNAL, sizeof(uint32_t));\n",
     "        signal = status | SDHCI_INT_RETUNING;\n"),
)


def host_flags():
    flags = [os.environ.get("CC", "clang"), "-std=c11", "-DVALI", "-DTESTING",
             "-DSERVICEAPI=static inline", "-DSERVICEABI=",
             "-Wall", "-Wextra", "-Werror",
             "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g"]
    flags += ["-I" + str(ROOT / path) for path in
              ("modules/storage", "testing/include", "librt/libos/include", "librt/libddk/include")]
    flags += ["-idirafter", str(ROOT / "librt/libc/include")]
    return flags


def check_headers(output):
    # Each header must compile on its own, and twice in a row, to prove that it
    # includes what it needs and that its include guard works.
    flags = host_flags()
    for header in HEADERS:
        probe = output / "header_probe.c"
        include = '#include "' + str(STORAGE / header) + '"\n'
        probe.write_text(include + include + "int main(void) { return 0; }\n")
        subprocess.run(flags + ["-fsyntax-only", str(probe)], check=True)
        print("Header compiles alone and twice:", header, flush=True)


def cross_compile(output):
    compiler = os.environ.get("VALI_CLANG", "/usr/local/valicc/bin/clang")
    if not Path(compiler).exists():
        print("Vali compiler not found, cross-compilation skipped:", compiler, flush=True)
        return
    includes = ["-I" + str(ROOT / path) for path in (
        "modules/storage", "librt/libc/include", "librt/libos/include",
        "librt/libddk/include", "librt/libds/include")]
    for arch in ("i386", "amd64", "aarch64"):
        target_flags = [compiler, "--target=" + arch + "-uml-vali", "-std=gnu11",
                        "-fms-extensions", "-ffreestanding", "-nostdlibinc", "-O2",
                        "-Wall", "-Wextra", "-Werror"]
        if arch == "aarch64":
            target_flags += ["-march=armv8-a", "-mno-outline-atomics"]
        for source in TARGET_SOURCES:
            subprocess.run(target_flags + includes + ["-c", str(STORAGE / source),
                           "-o", str(output / "target.o")], check=True)
        for header in HEADERS:
            probe = output / "header_probe.c"
            probe.write_text('#include "' + str(STORAGE / header) + '"\n')
            subprocess.run(target_flags + includes + ["-fsyntax-only", str(probe)], check=True)
        print("SDHCI request production compilation:", arch, "passed", flush=True)


def run_test(flags, source_root, binary, environment):
    test_source = str(ROOT / "testing/sdhci_request_test.c")
    sources = [str(source_root / source) for source in TEST_SOURCES]
    subprocess.run(flags + [test_source] + sources + ["-o", str(binary)], check=True)
    return subprocess.run([str(binary)], capture_output=True, env=environment, timeout=120)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-sdhci-request-") as directory:
        output = Path(directory)
        binary = output / "request"
        environment = dict(os.environ)
        environment["ASAN_OPTIONS"] = environment.get("ASAN_OPTIONS", "") + ":detect_leaks=0"
        flags = host_flags()

        check_headers(output)
        completed = run_test(flags, STORAGE, binary, environment)
        print(completed.stdout.decode(), end="", flush=True)
        if completed.returncode != 0:
            raise AssertionError("SDHCI request test failed: " + completed.stderr.decode())
        cross_compile(output)
        if not args.mutation_check:
            return

        # The mutant sources include their headers by relative path, so the
        # sd and sdhci directories are copied together. The test itself keeps
        # using the original headers.
        for name, file_name, before, after in MUTATIONS:
            mutant_root = output / "mutant"
            if mutant_root.exists():
                shutil.rmtree(mutant_root)
            for directory_name in ("sd", "sdhci"):
                shutil.copytree(STORAGE / directory_name, mutant_root / directory_name)
            target = mutant_root / file_name
            original = target.read_text()
            assert original.count(before) == 1, name
            target.write_text(original.replace(before, after))
            completed = run_test(flags, mutant_root, binary, environment)
            # A sanitizer crash or an arbitrary nonzero exit is not evidence
            # that a regression assertion detected the changed behavior.
            sanitizer_fault = b"AddressSanitizer" in completed.stderr or b"runtime error:" in completed.stderr
            if completed.returncode != -signal.SIGABRT or b"Assertion" not in completed.stderr or sanitizer_fault:
                raise AssertionError(f"Mutation did not fail an assertion: {name}: {completed.stderr.decode()}")
            print("SDHCI request mutation rejected:", name, flush=True)


if __name__ == "__main__":
    main()
