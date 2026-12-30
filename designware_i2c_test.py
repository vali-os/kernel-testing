"""Check the DesignWare I2C driver against a model of one PCI function: the LPSS block, the core with its FIFOs and an I2C device. Start, timing, transfers, failures, time limits, a shared interrupt line and stop, through the ctt_i2c wire form. Time is virtual."""
import argparse
import os
import re
from pathlib import Path
import shutil
import signal
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DRIVER = ROOT / "modules/serial/i2c/designware"
# The shared I2C library, which serves the contract for the driver.
LIBRARY = ROOT / "librt/libddk/i2c"
# Driver sources linked into the test.
TEST_SOURCES = ("controller.c", "engine.c", "interrupt.c", "main.c", "timing.c", "transfer.c")
LIBRARY_SOURCES = ("i2c-controller.c", "i2c-service.c")
# Sources that must also build for every Vali target.
TARGET_SOURCES = TEST_SOURCES
HEADERS = ("designware-i2c.h", "engine.h", "interrupt.h", "registers.h", "timing.h", "transfer.h")
LIBRARY_HEADERS = ("include/ddk/i2c/i2c-controller.h",)

# Each mutation must make an assertion in designware_i2c_test.c fail.
MUTATIONS = (
    # The start.
    ("no line before the first access", "controller.c", '    DEBUG("designware-i2c: %s registers at 0x%llx, first access now"',
     '    TRACE("designware-i2c: %s registers at 0x%llx, first access now"'),
    ("LPSS type not checked", "engine.c", "    if (LPSS_CAPABILITIES_TYPE(engine->Capabilities) != LPSS_TYPE_I2C) {", "    if (0) {"),
    ("dead LPSS block not seen", "engine.c", "    if (engine->Capabilities == DESIGNWARE_NO_ANSWER) {", "    if (0) {"),
    ("block not put in reset", "engine.c", "        { LPSS_RESETS, 0 },\n", ""),
    ("DMA engine left in reset", "registers.h", "#define LPSS_RESETS_RELEASE 0x7U", "#define LPSS_RESETS_RELEASE 0x3U"),
    ("upper half of the address lost", "engine.c", "(uint32_t)(base >> 32)", "0"),
    ("core type not checked", "engine.c", "    if (engine->Type != DW_TYPE_DESIGNWARE) {", "    if (0) {"),
    ("dead core named as another type", "engine.c", "    if (engine->Type == DESIGNWARE_NO_ANSWER) {", "    if (0) {"),
    ("core written before its check", "engine.c", "    status = __IdentifyCore(engine);\n    if (status != OS_EOK) {\n        return status;\n    }\n",
     "    (void)__Write(engine, DW_EVENT_MASK, 0);\n    status = __IdentifyCore(engine);\n    if (status != OS_EOK) {\n        return status;\n    }\n"),
    ("FIFO depth not checked", "engine.c", "engine->TransmitDepth < DW_DEPTH_MINIMUM || engine->ReceiveDepth < DW_DEPTH_MINIMUM", "0"),
    ("FIFO depths swapped", "registers.h", "((((Value) >> 8) & 0xFFU) + 1U)", "((((Value) >> 16) & 0xFFU) + 1U)"),
    ("events on after the setup", "engine.c", "        { DW_CON, mode },\n        { DW_EVENT_MASK, 0 }\n", "        { DW_CON, mode }\n"),
    ("hold register of an old core written", "engine.c", "engine->Version < DW_HOLD_VERSION", "0"),
    ("receive hold time of 0", "engine.c", "        hold |= DW_HOLD_RECEIVE_ONE;", "        (void)0;"),
    ("first resource taken for BAR0", "controller.c", "resources.Registers[i].Id == controller->Device->IoSpaces[0].Id", "i == 0"),
    ("length of BAR0 not checked", "controller.c", "        range->Access.Memory.Length < DESIGNWARE_REGISTERS_END) {", "        0) {"),
    ("deviced told before the controller is served", "controller.c",
     "    controller->State = DESIGNWARE_CONTROLLER_READY;\n    I2CControllerAdd(&controller->Contract, controller->DeviceId, controller->Name, __Transfer, controller);\n    usched_mtx_unlock(&g_lock);\n\n    status = DeviceControllerEnable(controller->DeviceId, DEVICE_CONTROLLER_I2C);\n",
     "    controller->State = DESIGNWARE_CONTROLLER_READY;\n    usched_mtx_unlock(&g_lock);\n\n    status = DeviceControllerEnable(controller->DeviceId, DEVICE_CONTROLLER_I2C);\n    I2CControllerAdd(&controller->Contract, controller->DeviceId, controller->Name, __Transfer, controller);\n"),
    ("failed start not taken down", "controller.c", "    if (status != OS_EOK && (controller->State == DESIGNWARE_CONTROLLER_STARTING ||",
     "    if (0 && (controller->State == DESIGNWARE_CONTROLLER_STARTING ||"),
    ("refused register write not seen", "engine.c", "        status = __Write(engine, writes[i].Offset, writes[i].Value);\n        if (status != OS_EOK) {",
     "        status = __Write(engine, writes[i].Offset, writes[i].Value);\n        if (0) {"),
    # The timing.
    ("fall time left out", "timing.c", "#define __FALL_NS 300U", "#define __FALL_NS 0U"),
    ("other source clock", "timing.c", "#define __SOURCE_KHZ 216000U", "#define __SOURCE_KHZ 120000U"),
    ("cycles cut and not rounded", "timing.c", "nanoseconds + __NS_KHZ / 2U)", "nanoseconds)"),
    ("speeds swapped", "controller.c", "#define __BUS_SPEED DESIGNWARE_SPEED_FAST", "#define __BUS_SPEED DESIGNWARE_SPEED_STANDARD"),
    ("standard counts in the fast registers", "engine.c", "isFast ? DW_FAST_HIGH : DW_STANDARD_HIGH", "DW_FAST_HIGH"),
    ("package of another length read", "timing.c", " || package->Length != __METHOD_VALUES) {", " || package->Length < __METHOD_VALUES) {"),
    ("count over 16 bits taken", "timing.c", "values[0] > __COUNT_MAXIMUM || values[1] > __COUNT_MAXIMUM", "values[1] > __COUNT_MAXIMUM"),
    ("low count over 16 bits taken", "timing.c", "values[0] > __COUNT_MAXIMUM || values[1] > __COUNT_MAXIMUM", "values[0] > __COUNT_MAXIMUM"),
    ("hold time over 24 bits taken", "timing.c", " || values[2] > DW_HOLD_MASK", ""),
    ("integer over 32 bits taken", "timing.c", "status != OS_EOK || value > UINT32_MAX", "status != OS_EOK"),
    ("count of 0 taken", "timing.c", "    if (values[0] != 0 && values[1] != 0) {", "    if (1) {"),
    ("hold time of 0 taken", "timing.c", "    if (values[2] != 0) {", "    if (1) {"),
    ("missing method logged", "timing.c", "        if (status != OS_ENOENT) {", "        if (1) {"),
    # A transfer.
    ("target written while the core is on", "engine.c",
     "        { DW_TARGET, transfer->Messages[0].Address },\n        { DW_EVENT_MASK, 0 },\n        { DW_ENABLE, DW_ENABLE_ON }\n",
     "        { DW_EVENT_MASK, 0 },\n        { DW_ENABLE, DW_ENABLE_ON },\n        { DW_TARGET, transfer->Messages[0].Address }\n"),
    ("bus not checked before a transfer", "engine.c", "    status = __WaitClear(engine, DW_STATUS, DW_STATUS_ACTIVE, __QUIET_PAUSE_US, __QUIET_LOOKS);", "    status = OS_EOK;"),
    ("no STOP on the last byte", "engine.c", "        command |= DW_COMMAND_STOP;", "        (void)0;"),
    ("STOP after every message", "engine.c", " && run->QueueMessage + 1U == run->Transfer->Count) {", ") {"),
    ("no repeated START", "engine.c", "        command |= DW_COMMAND_RESTART;", "        (void)0;"),
    ("transmit FIFO overfilled", "engine.c", "level < engine->TransmitDepth) {", "level <= engine->TransmitDepth) {"),
    ("more bytes asked for than fit", "engine.c", "            if (run->Pending == engine->ReceiveDepth) {\n                break;\n            }\n", ""),
    ("transmit event on while nothing can be added", "engine.c", "        run->Pending == engine->ReceiveDepth) {\n        return __TRANSFER_EVENTS;", "        0) {\n        return __TRANSFER_EVENTS;"),
    ("transmit event on after the last command", "engine.c", "    if (__AllQueued(run)) {\n        return __TRANSFER_EVENTS;\n    }", ""),
    ("events left off", "engine.c", "        status = __Write(engine, DW_EVENT_MASK, __WantedEvents(engine, run));", "        status = OS_EOK;"),
    ("STOP not checked against the queue", "engine.c", "__AllQueued(run) && run->Pending == 0 && __Read(engine, DW_TRANSMIT_LEVEL) == 0 ?", "1 ?"),
    ("commands added after a STOP", "engine.c", "    if (!(__Read(engine, DW_RAW_EVENTS) & (DW_EVENT_STOP | DW_EVENT_ABORT))) {", "    if (1) {"),
    ("abort source read after its clear", "engine.c", "        run->AbortSource = __Read(engine, DW_ABORT_SOURCE);\n        (void)__Read(engine, DW_CLEAR_ABORT);\n",
     "        (void)__Read(engine, DW_CLEAR_ABORT);\n        run->AbortSource = __Read(engine, DW_ABORT_SOURCE);\n"),
    ("refused byte read as a refused address", "engine.c", "        return DESIGNWARE_RESULT_DATA_NACK;", "        return DESIGNWARE_RESULT_ADDRESS_NACK;"),
    ("lost arbitration not named", "engine.c", "        return DESIGNWARE_RESULT_ARBITRATION_LOST;", "        return DESIGNWARE_RESULT_ABORTED;"),
    ("FIFO errors ignored", "engine.c", "    if (events & DW_EVENT_FIFO_ERRORS) {", "    if (0) {"),
    ("FIFO errors not cleared", "engine.c", "        __ClearFifoErrors(engine, events);\n", ""),
    ("core left on after a transfer", "controller.c", "        endStatus = DesignwareEngineEnd(engine);", "        endStatus = OS_EOK;"),
    ("core that holds the clock not aborted", "engine.c", "    if ((__Read(engine, DW_RAW_EVENTS) & DW_EVENT_ON_HOLD) || (__Read(engine, DW_STATUS) & DW_STATUS_HOLDS_CLOCK)) {", "    if (0) {"),
    ("disable not waited for", "engine.c", "    return __WaitClear(engine, DW_ENABLE_STATUS, DW_ENABLE_ON, __DISABLE_PAUSE_US, __DISABLE_LOOKS);", "    return OS_EOK;"),
    ("abort of a core that is off", "engine.c", "    if (!(enable & DW_ENABLE_ON)) {", "    if (0) {"),
    # The three choices that wait for the owner.
    ("list with two addresses taken", "transfer.c", "            return OS_ENOTSUPPORTED;", "            return OS_EOK;"),
    ("only the second address checked", "transfer.c", "    for (uint32_t i = 1; i < transfer->Count; i++) {", "    for (uint32_t i = 1; i < 2 && i < transfer->Count; i++) {"),
    ("every message counted after a failure", "transfer.c", "transfer->Count : __CountEnded(transfer);", "transfer->Count : transfer->Count;"),
    ("no message counted after a failure", "transfer.c", "transfer->Count : __CountEnded(transfer);", "transfer->Count : 0;"),
    ("unfinished read counted", "transfer.c", "message->Moved == message->Length ? i : i - 1U;", "i;"),
    ("limit below the contract", "transfer.c", "        sumUs += messageUs", "        sumUs = messageUs"),
    ("limit below one second", "transfer.c", "    return sumUs < __TRANSFER_MINIMUM_US ? __TRANSFER_MINIMUM_US : sumUs;", "    return sumUs;"),
    # Failures and the time limit.
    ("no time limit", "controller.c", "    status = __Deadline(controller, limitUs, &deadline);", "    status = __Deadline(controller, 100U * limitUs, &deadline);"),
    ("core not set up again after a timeout", "controller.c", "        (void)DesignwareEngineRecover(engine);", "        (void)0;"),
    ("no abort at the time limit", "engine.c", "    status = __Abort(engine);\n    if (status == OS_EOK) {\n        status = __SetUpCore(engine);", "    status = OS_EOK;\n    if (status == OS_EOK) {\n        status = __SetUpCore(engine);"),
    ("stuck core not reset", "engine.c", "    if (status == OS_ETIMEOUT) {\n        status = __ResetBlock(engine);", "    if (0) {\n        status = __ResetBlock(engine);"),
    ("lost core not given up", "engine.c", "        engine->State = DESIGNWARE_ENGINE_FAULTED;", "        (void)0;"),
    ("every failure logged", "controller.c", "!__FirstTime(controller, 1U << run->Result)", "0"),
    ("missing device logged as a problem", "controller.c", '            DEBUG("designware-i2c: %s address 0x%x: %s, later ones', '            WARNING("designware-i2c: %s address 0x%x: %s, later ones'),
    ("stopped transfer reported as done", "controller.c", "        run->Result = DESIGNWARE_RESULT_ABORTED;\n", ""),
    # The interrupt.
    ("events left on in the handler", "interrupt.c", "    if (interruptTable->WriteIoSpace(registers, DW_EVENT_MASK, 0, DESIGNWARE_REGISTER_SIZE) != OS_EOK) {", "    if (0) {"),
    ("raw events taken for ours", "interrupt.c", "ReadIoSpace(registers, DW_EVENTS,", "ReadIoSpace(registers, DW_RAW_EVENTS,"),
    ("interrupts of others taken", "interrupt.c", "    if (events == 0 || events == DESIGNWARE_NO_ANSWER) {", "    if (events == DESIGNWARE_NO_ANSWER) {"),
    ("disabled core takes the line", "interrupt.c", "    if (!(enable & DW_ENABLE_ON)) {", "    if (0 && !(enable & DW_ENABLE_ON)) {"),
    ("dead function takes the line", "interrupt.c", "    if (events == 0 || events == DESIGNWARE_NO_ANSWER) {", "    if (events == 0) {"),
    ("message interrupt allowed", "interrupt.c", "1, 1, INTERRUPT_STRATEGY_INTx, &count", "1, 1, INTERRUPT_STRATEGY_ANY, &count"),
    ("event counter not reset", "interrupt.c", "    return read(interrupt->EventDescriptor, &signal, sizeof(signal)) == sizeof(signal) ? 0 : -1;", "    (void)signal;\n    return 0;"),
    ("event of a teardown handed to gracht", "controller.c", "        status = OS_EOK;\n        if (controller->State != DESIGNWARE_CONTROLLER_READY && controller->State != DESIGNWARE_CONTROLLER_STOPPING) {\n            break;",
     "        if (controller->State != DESIGNWARE_CONTROLLER_READY && controller->State != DESIGNWARE_CONTROLLER_STOPPING) {\n            break;"),
    # The stop.
    ("running transfer not stopped", "controller.c", "        if (controller->State != DESIGNWARE_CONTROLLER_READY) {\n            return OS_ECANCELLED;\n        }\n        if (__Wait", "        if (__Wait"),
    ("core left on at the stop", "controller.c", "    if (controller->Engine.State != DESIGNWARE_ENGINE_UNTOUCHED) {\n        status = DesignwareEngineQuiet(&controller->Engine);", "    if (0) {\n        status = DesignwareEngineQuiet(&controller->Engine);"),
    ("interrupt gone before the controller kind", "controller.c", "    controller->Resources = DESIGNWARE_RESOURCES_CONTROLLER_KIND;\n", ""),
    ("stop does not wait for the start", "controller.c", "    while (status == OS_EOK && controller->Activities != 0) {", "    while (0) {"),
    ("controller of a stopped start served", "controller.c", "    if (controller->State != DESIGNWARE_CONTROLLER_STARTING) {\n        usched_mtx_unlock(&g_lock);\n        return OS_ECANCELLED;\n    }\n", ""),
    ("teardown asks deviced with the lock", "controller.c", "    controller->State = DESIGNWARE_CONTROLLER_RELEASING;\n    usched_mtx_unlock(&g_lock);\n", "    controller->State = DESIGNWARE_CONTROLLER_RELEASING;\n"),
    ("kept controller torn down again", "controller.c", "    if (status != OS_EOK) {\n        controller->State = DESIGNWARE_CONTROLLER_KEPT;\n        return;\n    }\n    list_remove", "    if (status != OS_EOK) {\n        controller->State = DESIGNWARE_CONTROLLER_READY;\n        return;\n    }\n    list_remove"),
)


def generate_contracts(output):
    # The bindings are generated the same way the build does. The test links
    # the generated ctt_i2c client and server, so every call travels the wire
    # form. process.gr gives the grant types, and driver.gr, device.gr and
    # file.gr what main.c needs.
    generated = output / "generated"
    generated.mkdir()
    services = [ROOT / "protocols/contracts/i2c.gr", ROOT / "protocols/contracts/driver.gr"]
    for service in services:
        subprocess.run(["python3", str(ROOT / "librt/libgracht/generator/parser.py"),
                        "--service", str(service), "--out", str(generated), "--lang-c", "--client", "--server"],
                       check=True, capture_output=True)
    for service in (ROOT / "protocols/device.gr", ROOT / "protocols/process.gr", ROOT / "protocols/file.gr",
                    ROOT / "protocols/contracts/filesystem.gr", ROOT / "protocols/contracts/usbhost.gr"):
        subprocess.run(["python3", str(ROOT / "librt/libgracht/generator/parser.py"),
                        "--service", str(service), "--out", str(generated), "--lang-c", "--client"],
                       check=True, capture_output=True)
    return generated


def host_flags(output, generated):
    # The host may have a libevent event.h. A shim points the driver at
    # Vali's own event.h instead.
    shims = output / "shims"
    shims.mkdir(exist_ok=True)
    (shims / "event.h").write_text('#include "' + str(ROOT / "librt/libc/include/event.h") + '"\n')
    # MOLLENOS selects the Vali security context in gracht/types.h, whose
    # principal the driver reads as the caller of a transfer.
    flags = [os.environ.get("CC", "clang"), "-std=gnu11", "-DVALI", "-DMOLLENOS", "-DTESTING", "-pthread",
             "-DSERVICEAPI=static inline", "-DSERVICEABI=",
             # The event descriptor calls are faked. Renaming them keeps the
             # host's own read, close and ioctl, which the sanitizers use.
             "-Dread=DesignwareTestRead", "-Dclose=DesignwareTestClose", "-Dioctl=DesignwareTestIoctl",
             # ddk/convert/device.h, for main.c, does not hold to the last two.
             "-Wall", "-Wextra", "-Werror", "-Wno-sign-compare", "-Wno-unused-function",
             "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g"]
    # The generated bindings are not held to the driver's warning rules.
    flags += ["-I" + str(shims), "-isystem", str(generated)]
    flags += ["-I" + str(ROOT / path) for path in
              ("librt/libos/include", "librt/libddk/system/include", "librt/libds/include", "librt/libgracht/include",
               "librt/libusb/include")]
    flags += ["-idirafter", str(ROOT / "librt/libc/include")]
    return flags


def source_of(tree, file_name):
    # File names are those of the driver, or start with "common/" for the
    # shared library.
    if file_name.startswith("common/"):
        return tree / file_name
    return tree / "designware" / file_name


def check_headers(flags, output):
    # Each header must compile on its own, and twice in a row, to prove that it
    # includes what it needs and that its include guard works.
    headers = [DRIVER / header for header in HEADERS] + [LIBRARY / header for header in LIBRARY_HEADERS]
    for header in headers:
        probe = output / "header_probe.c"
        include = '#include "' + str(header) + '"\n'
        probe.write_text(include + include + "int main(void) { return 0; }\n")
        subprocess.run(flags + ["-I" + str(LIBRARY / "include"), "-fsyntax-only", str(probe)], check=True)
        print("Header compiles alone and twice:", header.name, flush=True)


def check_client_header(flags, output):
    # Client drivers (the I2C HID transport) use the client bindings. gracht
    # adds ctt_i2c_subscribe and ctt_i2c_unsubscribe to every client header,
    # so a contract call with one of those names would not compile.
    probe = output / "client_probe.c"
    probe.write_text("#include <ctt_i2c_service_client.h>\nint main(void) { return 0; }\n")
    subprocess.run(flags + ["-fsyntax-only", str(probe)], check=True)
    print("I2C client bindings compile", flush=True)


def check_fast_handler(flags, source, output, arch):
    # The kernel maps one page from the fast handler's entry and nothing of
    # the module. The handler must call nothing but its function table, and
    # must reach no global: no relocation inside it and no direct call.
    objdump = shutil.which("llvm-objdump")
    if objdump is None:
        raise AssertionError("llvm-objdump is needed to check the fast handler")
    obj = output / "interrupt.o"
    subprocess.run(flags + ["-ffunction-sections", "-c", str(source), "-o", str(obj)], check=True)
    # COFF (i386) names C symbols with a leading underscore.
    symbol = "_DesignwareFastInterrupt" if arch == "i386" else "DesignwareFastInterrupt"
    listing = subprocess.run([objdump, "-d", "-r", "--disassemble-symbols=" + symbol, str(obj)],
                             check=True, capture_output=True, text=True).stdout
    body = listing.split("<" + symbol + ">:")[1]
    assert body.strip(), listing
    # ELF objects have R_*, and COFF objects have IMAGE_REL_*.
    assert "R_" not in body and "IMAGE_REL_" not in body, "the fast handler has a relocation on " + arch + ":\n" + body
    for line in body.splitlines():
        assert not re.search(r"\s(bl|call|calll|callq)\s+[0-9a-f]+ <", line), \
            "the fast handler calls a function directly on " + arch + ":\n" + body


def cross_compile(output, generated):
    compiler = os.environ.get("VALI_CLANG", "/usr/local/valicc/bin/clang")
    if not Path(compiler).exists():
        print("Vali compiler not found, cross-compilation skipped:", compiler, flush=True)
        return
    includes = ["-isystem", str(generated), "-I" + str(LIBRARY / "include")]
    includes += ["-I" + str(ROOT / path) for path in (
        "librt/libc/include", "librt/libos/include", "librt/libddk/system/include",
        "librt/libds/include", "librt/libgracht/include", "librt/libusb/include")]
    for arch in ("i386", "amd64", "aarch64"):
        target_flags = [compiler, "--target=" + arch + "-uml-vali", "-std=gnu11",
                        "-fms-extensions", "-ffreestanding", "-nostdlibinc", "-O2",
                        "-Wall", "-Wextra", "-Werror", "-Wno-address-of-packed-member", "-Wno-sign-compare", "-Wno-unused-function"]
        if arch == "aarch64":
            target_flags += ["-march=armv8-a", "-mno-outline-atomics"]
        for source in [DRIVER / name for name in TARGET_SOURCES] + [LIBRARY / name for name in LIBRARY_SOURCES]:
            subprocess.run(target_flags + includes + ["-c", str(source),
                           "-o", str(output / "target.o")], check=True)
        # The contract's bindings build for every target too: the server is
        # part of the driver, the client of every driver that calls it.
        for name in ("ctt_i2c_service_client", "ctt_i2c_service_server"):
            subprocess.run(target_flags + includes + ["-Wno-error", "-c", str(generated / (name + ".c")),
                           "-o", str(output / "target.o")], check=True)
        check_fast_handler(target_flags + includes, DRIVER / "interrupt.c", output, arch)
        print("DesignWare I2C production compilation:", arch, "passed", flush=True)


# Handlers that the check of the object code must refuse: one that writes a global, and one that
# calls a function of the module.
HANDLER_MUTATIONS = (
    ("handler reaches a global", "    return IRQSTATUS_HANDLED;\n}", "    g_mutant++;\n    return IRQSTATUS_HANDLED;\n}"),
    ("handler calls a function", "    return IRQSTATUS_HANDLED;\n}", "    Mutant();\n    return IRQSTATUS_HANDLED;\n}"),
)


def reject_handler_mutations(output, generated):
    compiler = os.environ.get("VALI_CLANG", "/usr/local/valicc/bin/clang")
    if not Path(compiler).exists():
        print("Vali compiler not found, handler mutations skipped:", compiler, flush=True)
        return
    flags = [compiler, "--target=amd64-uml-vali", "-std=gnu11", "-fms-extensions", "-ffreestanding", "-nostdlibinc", "-O2",
             "-isystem", str(generated), "-I" + str(DRIVER), "-I" + str(LIBRARY / "include")]
    flags += ["-I" + str(ROOT / path) for path in (
        "librt/libc/include", "librt/libos/include", "librt/libddk/system/include", "librt/libds/include",
        "librt/libgracht/include", "librt/libusb/include")]
    source = output / "handler_mutant.c"
    for name, before, after in HANDLER_MUTATIONS:
        text = (DRIVER / "interrupt.c").read_text()
        assert text.count(before) == 1, name
        text = text.replace(before, after).replace("DDK_IRQ_HANDLER\n", "volatile int g_mutant;\nextern void Mutant(void);\nDDK_IRQ_HANDLER\n", 1)
        source.write_text(text)
        try:
            check_fast_handler(flags, source, output, "amd64")
        except AssertionError:
            print("DesignWare I2C mutation rejected:", name, flush=True)
            continue
        raise RuntimeError("The object code check did not refuse: " + name)


def run_test(flags, tree, generated, binary, environment):
    sources = [str(ROOT / "testing/designware_i2c_test.c")]
    sources += [str(tree / "designware" / source) for source in TEST_SOURCES]
    sources += [str((LIBRARY if tree == DRIVER.parent else tree / "common") / source) for source in LIBRARY_SOURCES]
    sources.append(str(ROOT / "librt/libds/list.c"))
    # The builders and readers of an evaluation, used by the driver and by the test's
    # answer.
    sources.append(str(ROOT / "librt/libddk/system/devices/acpi-evaluate.c"))
    # The generated bindings are not held to the driver's warning rules.
    for name in ("ctt_i2c_service_client", "ctt_i2c_service_server", "ctt_driver_service_server"):
        objectFile = binary.parent / (name + ".o")
        subprocess.run(flags + ["-w", "-c", str(generated / (name + ".c")), "-o", str(objectFile)], check=True)
        sources.append(str(objectFile))
    includes = ["-I" + str(tree / "designware"), "-I" + str(LIBRARY / "include" if tree == DRIVER.parent else tree / "common/include")]
    subprocess.run(flags + includes + sources + ["-o", str(binary)], check=True)
    # Core files of a crashing test go to the temporary directory, if any.
    return subprocess.run([str(binary)], capture_output=True, env=environment, timeout=120,
                          cwd=str(binary.parent))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-designware-i2c-") as directory:
        output = Path(directory)
        binary = output / "designware-i2c"
        environment = dict(os.environ)
        environment["ASAN_OPTIONS"] = environment.get("ASAN_OPTIONS", "") + ":detect_leaks=0"
        generated = generate_contracts(output)
        flags = host_flags(output, generated)

        check_headers(flags, output)
        check_client_header(flags, output)
        completed = run_test(flags, DRIVER.parent, generated, binary, environment)
        print(completed.stdout.decode(), end="", flush=True)
        if completed.returncode != 0:
            raise AssertionError("DesignWare I2C test failed: " + completed.stderr.decode())
        cross_compile(output, generated)
        if not args.mutation_check:
            return
        reject_handler_mutations(output, generated)

        for name, file_name, before, after in MUTATIONS:
            mutant = output / "mutant"
            if mutant.exists():
                shutil.rmtree(mutant)
            shutil.copytree(DRIVER, mutant / "designware")
            shutil.copytree(LIBRARY, mutant / "common")
            target = source_of(mutant, file_name)
            original = target.read_text()
            assert original.count(before) == 1, (name, original.count(before))
            target.write_text(original.replace(before, after))
            # A mutant may leave a function or parameter unused. That is
            # not what the check is about, so warnings do not stop it.
            completed = run_test(flags + ["-Wno-error"], mutant, generated, binary, environment)
            # A sanitizer crash or an arbitrary nonzero exit is not evidence
            # that a regression assertion detected the changed behavior.
            sanitizer_fault = b"AddressSanitizer" in completed.stderr or b"runtime error:" in completed.stderr
            if completed.returncode != -signal.SIGABRT or b"Assertion" not in completed.stderr or sanitizer_fault:
                raise AssertionError(f"Mutation did not fail an assertion: {name}: {completed.stderr.decode()}")
            print("DesignWare I2C mutation rejected:", name, flush=True)
        print("DesignWare I2C mutations rejected:", len(MUTATIONS), flush=True)


if __name__ == "__main__":
    main()
