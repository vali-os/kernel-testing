"""Check the Qualcomm GENI I2C driver against a model of one engine: the line before the first read, 32-bit access below 0x1000, transfers, NACKs, timeouts, refused engines, two callers and stop, through the ctt_i2c wire form."""
import argparse
import os
from pathlib import Path
import shutil
import signal
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DRIVER = ROOT / "modules/serial/i2c/qcom-geni"
# Driver sources linked into the test, main.c for the answer to deviced's
# protocol request.
TEST_SOURCES = ("controller.c", "engine.c", "interrupt.c", "main.c", "service.c", "timing.c")
# Sources that must also build for every Vali target.
TARGET_SOURCES = TEST_SOURCES
HEADERS = ("engine.h", "geni-i2c.h", "interrupt.h", "registers.h")

# Each mutation must make an assertion in qcom_geni_i2c_test.c fail.
MUTATIONS = (
    ("no line before the first read", "controller.c",
     '    DEBUG("geni-i2c: %s registers at 0x%llx, reading them now", controller->Path,',
     '    TRACE("geni-i2c: %s registers at 0x%llx, reading them now", controller->Path,'),
    ("protocol not checked", "engine.c",
     "    if (identity->Protocol != GENI_PROTOCOL_I2C) {", "    if (0) {"),
    ("FIFO interface not checked", "engine.c",
     "    if (identity->InterfaceDisable & GENI_FIFO_IF_DISABLE) {", "    if (0) {"),
    ("no repeated START", "engine.c",
     "        parameters |= GENI_I2C_STOP_STRETCH;", "        (void)0;"),
    ("transmit FIFO overfilled", "engine.c",
     "    for (words = 0; words < engine->TxDepth - used && message->Moved < message->Length; words++) {",
     "    for (words = 0; words <= engine->TxDepth - used && message->Moved < message->Length; words++) {"),
    ("last receive word left behind", "engine.c",
     "    for (i = 0; i < words; i++) {\n        word = __Read(engine, SE_GENI_RX_FIFOn);",
     "    for (i = 0; i + 1 < words; i++) {\n        word = __Read(engine, SE_GENI_RX_FIFOn);"),
    ("receive watermark at full depth", "engine.c",
     "values[i++] = engine->RxDepth - 1;", "values[i++] = engine->RxDepth + 1;"),
    ("fast handler leaves the events on", "interrupt.c",
     "    if (interruptTable->WriteIoSpace(registers, SE_GENI_M_IRQ_EN, 0, GENI_REGISTER_SIZE) != OS_EOK) {",
     "    if (0) {"),
    ("registers not put back", "engine.c",
     "    return __WriteAll(engine, g_savedOffsets, engine->Saved.Values, GENI_SAVED_COUNT);",
     "    return OS_EOK;"),
    ("cancel after a NACK on the address", "controller.c",
     "    return message->Result != GENI_RESULT_SUCCESS && message->Result != GENI_RESULT_ADDRESS_NACK;",
     "    return message->Result != GENI_RESULT_SUCCESS;"),
    ("no cancel after a NACK on data", "controller.c",
     "    return message->Result != GENI_RESULT_SUCCESS && message->Result != GENI_RESULT_ADDRESS_NACK;",
     "    return false;"),
    ("no abort after a hung cancel", "controller.c",
     "    status = GeniEngineAbort(&controller->Engine);", "    status = OS_ETIMEOUT;"),
    ("written count after a data NACK", "controller.c",
     "        transfer->Written = message->BusLength < message->Length ? message->BusLength : message->Length;",
     "        transfer->Written = message->Moved < message->Length ? message->Moved : message->Length;"),
    ("every failure logged", "controller.c",
     "        __FirstTime(controller, GENI_LOGGED_FAILED_TRANSFER)) {",
     "        (__FirstTime(controller, GENI_LOGGED_FAILED_TRANSFER) || 1)) {"),
    ("bus not held by a transfer", "controller.c",
     "        controller->Bus = GENI_BUS_BUSY;", "        (void)0;"),
    ("stop waits for the time limit", "controller.c",
     "    while (message->State == GENI_MESSAGE_RUNNING) {\n        if (controller->State != GENI_CONTROLLER_READY) {\n"
     "            return OS_ECANCELLED;\n        }",
     "    while (message->State == GENI_MESSAGE_RUNNING) {"),
    ("CLKD row ignored", "timing.c",
     "        if (rows[i].BusKhz == __FAST_MODE_KHZ) {", "        if (0) {"),
    ("first CLKD row taken", "timing.c",
     "        if (rows[i].BusKhz == __FAST_MODE_KHZ) {", "        if (1) {"),
    ("unusable CLKD row taken", "timing.c",
     "            if (GeniTimingValid(&candidate)) {", "            if (1) {"),
    ("interrupt setup holds the lock", "controller.c",
     "    status = GeniInterruptEnable(&controller->Interrupt, controller->DeviceId, &controller->Registers);\n\n"
     "    usched_mtx_lock(&g_lock);",
     "    usched_mtx_lock(&g_lock);\n"
     "    status = GeniInterruptEnable(&controller->Interrupt, controller->DeviceId, &controller->Registers);"),
    ("teardown holds the lock", "controller.c",
     "    usched_mtx_unlock(&g_lock);\n    status = __ReleaseResources(controller);\n    usched_mtx_lock(&g_lock);",
     "    status = __ReleaseResources(controller);"),
    ("no time limit on the interrupt setup", "controller.c",
     "        if (__Wait(controller, &deadline) == OS_ETIMEOUT &&\n"
     "            controller->EngineState == GENI_ENGINE_CONNECTING) {",
     "        usched_cnd_wait(&controller->Changed, &g_lock);\n"
     "        if (controller->EngineState == GENI_ENGINE_CONNECTING && 0) {"),
    ("missed interrupt not reported", "controller.c",
     "            __CheckMissedInterrupt(controller, message);\n", ""),
    ("arbitration lost read as a bus error", "engine.c",
     "        message->Result = GENI_RESULT_ARBITRATION_LOST;", "        message->Result = GENI_RESULT_BUS_ERROR;"),
    ("NACK in a read read as a refused written byte", "engine.c",
     "        } else if (message->Kind == GENI_MESSAGE_WRITE) {\n            message->Result = GENI_RESULT_DATA_NACK;",
     "        } else if (1) {\n            message->Result = GENI_RESULT_DATA_NACK;"),
    ("command that ended short is a success", "engine.c",
     "        if (message->Result == GENI_RESULT_SUCCESS && message->Moved != message->Length) {",
     "        if (0) {"),
    ("events of a removed interrupt taken", "controller.c",
     "        if (controller->State == GENI_CONTROLLER_RELEASING) {\n            status = OS_EOK;\n            continue;\n        }",
     ""),
    ("interrupt setup job not an activity", "controller.c",
     "    controller->Activities++;\n    if (usched_job_queue(__ConnectInterrupt, controller) == UUID_INVALID) {",
     "    if (usched_job_queue(__ConnectInterrupt, controller) == UUID_INVALID) {"),
    ("teardown gives the jobs no time", "controller.c",
     "    status = __Deadline(controller, __TEARDOWN_LIMIT_US, &deadline);",
     "    status = __Deadline(controller, 0, &deadline);"),
    ("start not an activity", "controller.c",
     "    controller->Activities = 1;\n    list_append(&g_controllers, &controller->Header);",
     "    list_append(&g_controllers, &controller->Header);"),
    ("two teardowns at once", "controller.c",
     "    if (controller->Teardown == GENI_TEARDOWN_RUNNING) {\n        return OS_EBUSY;\n    }",
     ""),
    ("protocol answer does not wait for the start", "controller.c",
     "    while (controller->State == GENI_CONTROLLER_STARTING) {\n        if (__Wait(controller, &deadline) == OS_ETIMEOUT) {",
     "    while (0) {\n        if (__Wait(controller, &deadline) == OS_ETIMEOUT) {"),
    ("read after a stop not ended on the bus", "controller.c",
     "    if (message->State == GENI_MESSAGE_RUNNING) {\n        return true;\n    }",
     "    if (message->State == GENI_MESSAGE_RUNNING) {\n        return false;\n    }"),
    ("start error lost", "controller.c",
     "        return stopStatus;\n    }\n    if (startStatus != OS_EOK) {\n        return startStatus;\n    }",
     "        return stopStatus;\n    }"),
    # The places are an array of GENI_WAITING_LIMIT entries, so a removed
    # check would write past it, which the sanitizer reports first. A limit
    # far above what the case fills stands for no limit.
    ("no queue bound", "geni-i2c.h",
     "#define GENI_WAITING_LIMIT      8U", "#define GENI_WAITING_LIMIT      64U"),
    ("queue bound one too high", "geni-i2c.h",
     "#define GENI_WAITING_LIMIT      8U", "#define GENI_WAITING_LIMIT      9U"),
    ("no bound per caller", "controller.c",
     "        __CountWaiting(controller, transfer->Caller) >= GENI_WAITING_PER_CALLER) {", "        0) {"),
    ("bound per caller one too high", "geni-i2c.h",
     "#define GENI_WAITING_PER_CALLER 4U", "#define GENI_WAITING_PER_CALLER 5U"),
    ("bound per caller one too low", "geni-i2c.h",
     "#define GENI_WAITING_PER_CALLER 4U", "#define GENI_WAITING_PER_CALLER 3U"),
    ("callers without credentials not counted", "controller.c",
     "        __CountWaiting(controller, transfer->Caller) >= GENI_WAITING_PER_CALLER) {",
     "        (transfer->Caller != 0 && __CountWaiting(controller, transfer->Caller) >= GENI_WAITING_PER_CALLER)) {"),
    ("caller not read from the message", "service.c",
     "    return security->principal;", "    return 0;"),
    ("place not given back when the call gets the bus", "controller.c",
     "    __StopWaiting(controller, caller);\n",
     "    if (status != OS_EOK) {\n        __StopWaiting(controller, caller);\n    }\n"),
    ("place not given back when the wait runs out", "controller.c",
     "    __StopWaiting(controller, caller);\n",
     "    if (status != OS_EBUSY) {\n        __StopWaiting(controller, caller);\n    }\n"),
    ("no time limit on the bus wait", "controller.c",
     "        if (__Wait(controller, &deadline) == OS_ETIMEOUT && controller->Bus == GENI_BUS_BUSY) {",
     "        usched_cnd_wait(&controller->Changed, &g_lock);\n        if (0) {"),
    ("waiting for the setup ignores a stop", "controller.c",
     "    while (controller->EngineState == GENI_ENGINE_CONNECTING) {\n        if (controller->State != GENI_CONTROLLER_READY) {\n            return OS_ECANCELLED;\n        }",
     "    while (controller->EngineState == GENI_ENGINE_CONNECTING) {"),
    ("failed setup write ignored", "engine.c",
     "    return __WriteAll(engine, offsets, values, i);", "    (void)__WriteAll(engine, offsets, values, i);\n    return OS_EOK;"),
    ("watermark events not cleared before they go back on", "engine.c",
     "        if (__Write(engine, SE_GENI_M_IRQ_CLEAR, GENI_M_WATERMARKS) != OS_EOK ||\n            ",
     "        if ("),
    ("failure reasons not gathered", "engine.c",
     "    events |= message->Reasons;\n", ""),
    ("short read buffer accepted", "service.c",
     "    if (__SHMTransferLength(&transfer) < readLength) {", "    if (0) {"),
    ("reserved address accepted", "service.c",
     "    if (address < __ADDRESS_FIRST || address > __ADDRESS_LAST) {", "    if (0) {"),
)

# The CLKD evaluation (stage S6b of the deviced work that reversed I11).
MUTATIONS += (
    ("CLKD fields in the wrong order", "timing.c",
     "#define __CLKD_HIGH        5U\n#define __CLKD_LOW         6U",
     "#define __CLKD_HIGH        6U\n#define __CLKD_LOW         5U"),
    ("CLKD fields counted from 0", "timing.c",
     "#define __CLKD_SOURCE_KHZ  1U\n#define __CLKD_BUS_KHZ     2U",
     "#define __CLKD_SOURCE_KHZ  0U\n#define __CLKD_BUS_KHZ     1U"),
    ("the row of zeroes does not end the table", "timing.c",
     "        if (row.SourceKhz == 0 && row.BusKhz == 0) {\n            break;",
     "        if (row.SourceKhz == 0 && row.BusKhz == 0) {\n            continue;"),
    ("a row of eight integers is read", "timing.c",
     "package->Length != __CLKD_FIELDS) {", "package->Length < __CLKD_FIELDS) {"),
    ("an integer over 32 bits is read", "timing.c",
     "        if (status != OS_EOK || value > UINT32_MAX) {", "        if (status != OS_EOK) {"),
    ("a missing CLKD fails the start", "timing.c",
     "            DEBUG(\"geni-i2c: %s: the device has no CLKD, Linux's row is used\", path);\n"
     "            status = OS_EOK;",
     "            DEBUG(\"geni-i2c: %s: the device has no CLKD, Linux's row is used\", path);"),
    ("a timed out CLKD fails the start", "timing.c",
     "        case OS_ETIMEOUT:\n        case OS_EBUSY:\n", "        case OS_EBUSY:\n"),
    ("a refused request keeps the defaults", "timing.c",
     "        default:\n            break;\n    }\n    free(call);",
     "        default:\n            status = OS_EOK;\n            break;\n    }\n    free(call);"),
    ("the evaluation comes after the first register read", "controller.c",
     "    GeniEngineReadIdentity(&controller->Registers, identity);\n",
     "    GeniEngineReadIdentity(&controller->Registers, identity);\n"
     "    (void)GeniTimingQuery(controller->DeviceId, controller->Path, &controller->Timing);\n"),
)


def generate_contracts(output):
    # The bindings are generated the same way the build does. The test links
    # the generated ctt_i2c client and server, so every call travels the wire
    # form. process.gr gives the grant types, driver.gr and device.gr what
    # main.c needs for the target builds.
    generated = output / "generated"
    generated.mkdir()
    services = [ROOT / "protocols/contracts/i2c.gr", ROOT / "protocols/contracts/driver.gr"]
    for service in services:
        subprocess.run(["python3", str(ROOT / "librt/libgracht/generator/parser.py"),
                        "--service", str(service), "--out", str(generated), "--lang-c", "--client", "--server"],
                       check=True, capture_output=True)
    for service in (ROOT / "protocols/device.gr", ROOT / "protocols/process.gr"):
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
             "-Dread=GeniTestRead", "-Dclose=GeniTestClose", "-Dioctl=GeniTestIoctl",
             "-Wall", "-Wextra", "-Werror",
             "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g"]
    # The generated bindings are not held to the driver's warning rules.
    flags += ["-I" + str(shims), "-isystem", str(generated)]
    flags += ["-I" + str(ROOT / path) for path in
              ("librt/libos/include", "librt/libddk/include", "librt/libds/include", "librt/libgracht/include")]
    flags += ["-idirafter", str(ROOT / "librt/libc/include")]
    return flags


def check_headers(flags, output, driver):
    # Each header must compile on its own, and twice in a row, to prove that it
    # includes what it needs and that its include guard works.
    for header in HEADERS:
        probe = output / "header_probe.c"
        include = '#include "' + str(driver / header) + '"\n'
        probe.write_text(include + include + "int main(void) { return 0; }\n")
        subprocess.run(flags + ["-fsyntax-only", str(probe)], check=True)
        print("Header compiles alone and twice:", header, flush=True)


def check_client_header(flags, output):
    # Client drivers (the I2C HID transport) use the client bindings. gracht
    # adds ctt_i2c_subscribe and ctt_i2c_unsubscribe to every client header,
    # so a contract call with one of those names would not compile.
    probe = output / "client_probe.c"
    probe.write_text("#include <ctt_i2c_service_client.h>\nint main(void) { return 0; }\n")
    subprocess.run(flags + ["-fsyntax-only", str(probe)], check=True)
    print("I2C client bindings compile", flush=True)


def cross_compile(output, generated):
    compiler = os.environ.get("VALI_CLANG", "/usr/local/valicc/bin/clang")
    if not Path(compiler).exists():
        print("Vali compiler not found, cross-compilation skipped:", compiler, flush=True)
        return
    includes = ["-isystem", str(generated)]
    includes += ["-I" + str(ROOT / path) for path in (
        "librt/libc/include", "librt/libos/include", "librt/libddk/include",
        "librt/libds/include", "librt/libgracht/include")]
    for arch in ("i386", "amd64", "aarch64"):
        target_flags = [compiler, "--target=" + arch + "-uml-vali", "-std=gnu11",
                        "-fms-extensions", "-ffreestanding", "-nostdlibinc", "-O2",
                        "-Wall", "-Wextra", "-Werror", "-Wno-address-of-packed-member"]
        if arch == "aarch64":
            target_flags += ["-march=armv8-a", "-mno-outline-atomics"]
        for source in TARGET_SOURCES:
            subprocess.run(target_flags + includes + ["-c", str(DRIVER / source),
                           "-o", str(output / "target.o")], check=True)
        # The contract's bindings build for every target too: the server is
        # part of the driver, the client of every driver that calls it.
        for name in ("ctt_i2c_service_client", "ctt_i2c_service_server"):
            subprocess.run(target_flags + includes + ["-Wno-error", "-c", str(generated / (name + ".c")),
                           "-o", str(output / "target.o")], check=True)
        print("GENI I2C production compilation:", arch, "passed", flush=True)


def run_test(flags, driver, generated, binary, environment):
    sources = [str(ROOT / "testing/qcom_geni_i2c_test.c")]
    sources += [str(driver / source) for source in TEST_SOURCES]
    sources.append(str(ROOT / "librt/libds/list.c"))
    # The builders and readers of the CLKD evaluation, used by the driver and
    # by the test's answer.
    sources.append(str(ROOT / "librt/libddk/devices/acpi-evaluate.c"))
    # The generated bindings are not held to the driver's warning rules.
    for name in ("ctt_i2c_service_client", "ctt_i2c_service_server", "ctt_driver_service_server"):
        objectFile = binary.parent / (name + ".o")
        subprocess.run(flags + ["-w", "-c", str(generated / (name + ".c")), "-o", str(objectFile)], check=True)
        sources.append(str(objectFile))
    subprocess.run(flags + ["-I" + str(driver)] + sources + ["-o", str(binary)], check=True)
    # Core files of a crashing test go to the temporary directory, if any.
    return subprocess.run([str(binary)], capture_output=True, env=environment, timeout=300,
                          cwd=str(binary.parent))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-qcom-geni-i2c-") as directory:
        output = Path(directory)
        binary = output / "qcom-geni-i2c"
        environment = dict(os.environ)
        environment["ASAN_OPTIONS"] = environment.get("ASAN_OPTIONS", "") + ":detect_leaks=0"
        generated = generate_contracts(output)
        flags = host_flags(output, generated)

        check_headers(flags, output, DRIVER)
        check_client_header(flags, output)
        completed = run_test(flags, DRIVER, generated, binary, environment)
        print(completed.stdout.decode(), end="", flush=True)
        if completed.returncode != 0:
            raise AssertionError("GENI I2C test failed: " + completed.stderr.decode())
        cross_compile(output, generated)
        if not args.mutation_check:
            return

        for name, file_name, before, after in MUTATIONS:
            mutant = output / "mutant"
            if mutant.exists():
                shutil.rmtree(mutant)
            shutil.copytree(DRIVER, mutant)
            target = mutant / file_name
            original = target.read_text()
            assert original.count(before) == 1, name
            target.write_text(original.replace(before, after))
            # A mutant may leave a function or parameter unused. That is
            # not what the check is about, so warnings do not stop it.
            completed = run_test(flags + ["-Wno-error"], mutant, generated, binary, environment)
            # A sanitizer crash or an arbitrary nonzero exit is not evidence
            # that a regression assertion detected the changed behavior.
            sanitizer_fault = b"AddressSanitizer" in completed.stderr or b"runtime error:" in completed.stderr
            if completed.returncode != -signal.SIGABRT or b"Assertion" not in completed.stderr or sanitizer_fault:
                raise AssertionError(f"Mutation did not fail an assertion: {name}: {completed.stderr.decode()}")
            print("GENI I2C mutation rejected:", name, flush=True)


if __name__ == "__main__":
    main()
