"""Check the Broadcom BSC I2C driver of the Raspberry Pi 4 and 5 against a
model of the controller with an EDID device behind it: the enable and the log
line before the first access, the release from the automatic reader, the steps
of 32 bytes, joined messages, NACKs, both time limits, a failed setup, and the
I2C contract through its generated client and server."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
MODULE = ROOT / "modules/serial/i2c/brcmstb"
COMMON = ROOT / "librt/libddk/platform"
# The shared I2C library, which serves the contract for the driver.
LIBRARY = ROOT / "librt/libddk/i2c"
SOURCES = ("device.c", "engine.c")
COMMON_SOURCES = ("controller-host.c", "controller-module.c")
LIBRARY_SOURCES = ("i2c-controller.c", "i2c-service.c")
HEADERS = ("device.h", "engine.h", "registers.h")
CHECK_EXIT = 1
SANITIZER_EXIT = 86

# Each mutation must make a CHECK in brcmstb_i2c_test.c fail.
MUTATIONS = (
    # The start and the first access.
    ("no line before the first access", "engine.c",
     "    __AnnounceFirstAccess(engine);\n", "    (void)__AnnounceFirstAccess;\n"),
    ("line after the first access", "engine.c",
     "    __AnnounceFirstAccess(engine);\n    status = __SetUpRegisters(engine);\n",
     "    status = __SetUpRegisters(engine);\n    __AnnounceFirstAccess(engine);\n"),
    ("setup before the enable", "device.c",
     "    device->ControllerKinds = DEVICE_CONTROLLER_I2C;\n",
     "    uint8_t       byte;\n"
     "    BscMessage_t  message = { .Address = 0x50, .Direction = BSC_READ, .Target = &byte, .Length = 1 };\n"
     "    BscTransfer_t transfer = { .Messages = &message, .Count = 1 };\n"
     "    device->ControllerKinds = DEVICE_CONTROLLER_I2C;\n"
     "    (void)BscEngineTransfer(&((__BscDevice_t*)device->State)->Engine, &transfer);\n"),
    ("kind not enabled", "device.c",
     "    device->ControllerKinds = DEVICE_CONTROLLER_I2C;\n", "    (void)device;\n"),
    ("not taken from the automatic reader", "engine.c",
     "        status = __TakeFromAutoReader(engine);", "        (void)__TakeFromAutoReader;\n        status = OS_EOK;"),
    ("released at every transfer", "engine.c",
     "    if (engine->State == BSC_ENGINE_READY) {\n        return OS_EOK;",
     "    if (engine->State == BSC_ENGINE_READY) {\n        return __SetUpRegisters(engine);"),
    ("no reset after the release", "engine.c",
     "    return __Write(engine, BSC_ENABLE, 0);\n}", "    return OS_EOK;\n}"),
    ("reset before the release", "engine.c",
     "    status = __WriteRange(engine, engine->AutoReader, BSC_AUTO_CONTROL, BSC_AUTO_CONTROL_RELEASE);\n",
     "    (void)__Write(engine, BSC_ENABLE, 0);\n"
     "    status = __WriteRange(engine, engine->AutoReader, BSC_AUTO_CONTROL, BSC_AUTO_CONTROL_RELEASE);\n"),
    ("release bit", "registers.h",
     "#define BSC_AUTO_CONTROL_RELEASE 0x02U", "#define BSC_AUTO_CONTROL_RELEASE 0x01U"),
    ("failed setup tried again", "engine.c",
     "        engine->State = BSC_ENGINE_FAULTED;\n", ""),
    ("failed setup ignored", "engine.c",
     "        engine->State = BSC_ENGINE_FAULTED;\n        return OS_EDEVFAULT;", "        return OS_EOK;"),
    ("failed setup ends the kind", "device.c",
     "    PlatformControllerModuleUnlock(device);\n    return status;",
     "    if (status == OS_EDEVFAULT) {\n        (void)DeviceControllerDisable(deviceId, DEVICE_CONTROLLER_I2C);\n    }\n"
     "    PlatformControllerModuleUnlock(device);\n    return status;"),
    ("ranges taken by position", "device.c",
     '"bsc", &state->RegistersIndex);', '"auto-i2c", &state->RegistersIndex);\n    state->RegistersIndex = 0;'),
    ("range length not checked", "engine.c",
     "    if (range->Type != DeviceIoMemoryBased || range->Access.Memory.Length < needed) {",
     "    if (range->Type != DeviceIoMemoryBased) {"),
    # The speed.
    ("speed of another row", "engine.c",
     "    { 97500U,  1U, BSC_CONTROL_DIVIDE_CLOCK },", "    { 97500U,  0U, BSC_CONTROL_DIVIDE_CLOCK },"),
    ("unknown speed accepted", "engine.c",
     "        if (g_busSpeeds[i].Hz == busHz) {", "        if (g_busSpeeds[i].Hz == busHz || i == 5) {"),
    ("node without a speed accepted", "device.c",
     '"clock-frequency", &busHz);\n    if (status != OS_EOK) {',
     '"clock-frequency", &busHz);\n    if (status == OS_ENOENT) {\n        busHz = 97500;\n'
     '        status = OS_EOK;\n    }\n    if (status != OS_EOK) {'),
    ("step without the speed", "engine.c",
     "    uint32_t control = engine->SpeedBits | BSC_CONTROL_INTERRUPT_ENABLE;",
     "    uint32_t control = BSC_CONTROL_INTERRUPT_ENABLE;"),
    ("narrow data registers", "engine.c",
     "    status = __Write(engine, BSC_CONTROL_HIGH, BSC_CONTROL_HIGH_WIDE_DATA);",
     "    status = __Write(engine, BSC_CONTROL_HIGH, 0);"),
    # Steps and messages.
    ("step of 64 bytes", "registers.h",
     "#define BSC_STEP_BYTES          32U", "#define BSC_STEP_BYTES          64U"),
    ("no repeated START", "engine.c",
     "        conditions |= BSC_ENABLE_NO_STOP | BSC_ENABLE_RESTART;", "        conditions |= BSC_ENABLE_NO_STOP;"),
    ("STOP between messages", "engine.c",
     "        conditions |= BSC_ENABLE_NO_STOP | BSC_ENABLE_RESTART;", "        (void)0;"),
    ("STOP between steps", "engine.c",
     "    if (message->Moved + length < message->Length) {\n        conditions |= BSC_ENABLE_NO_STOP;",
     "    if (message->Moved + length < message->Length) {\n        conditions |= 0;"),
    ("START before every step", "engine.c",
     "        conditions |= BSC_ENABLE_NO_START;", "        conditions |= 0;"),
    ("no STOP at the end", "engine.c",
     "    } else if (!lastMessage) {", "    } else {"),
    ("address of the first message for all", "engine.c",
     "        BscMessage_t* message = &transfer->Messages[i];\n",
     "        BscMessage_t* message = &transfer->Messages[i];\n\n"
     "        message->Address = transfer->Messages[0].Address;\n"),
    ("read bytes at the start of the buffer", "engine.c",
     "message->Target + message->Moved, length);", "message->Target, length);"),
    ("written bytes from the start of the message", "engine.c",
     "message->Source + message->Moved, length);", "message->Source, length);"),
    ("bytes of a register in reverse", "engine.c",
     "            word |= (uint32_t)data[i + j] << (j * 8U);",
     "            word |= (uint32_t)data[i + j] << ((3U - j) * 8U);"),
    ("long message before another accepted", "engine.c",
     "        if (i + 1 < transfer->Count && message->Length > BSC_STEP_BYTES) {", "        if (0) {"),
    ("address above 0x7F accepted", "engine.c",
     "        if (message->Address > __ADDRESS_LAST || ", "        if ("),
    ("empty message accepted", "engine.c",
     " || message->Length == 0 || data == NULL) {", " || data == NULL) {"),
    # Failures.
    ("NACK ignored", "engine.c",
     "    if (enable & BSC_ENABLE_NACK) {", "    if (0) {"),
    ("transfer goes on after a failed message", "engine.c",
     "                      __ResultName(transfer->Result), message->Moved, message->Length);\n            }\n"
     "            return OS_EOK;",
     "                      __ResultName(transfer->Result), message->Moved, message->Length);\n            }\n"
     "            continue;"),
    ("every failure logged", "engine.c",
     "            if (__FirstTime(engine, 1U << transfer->Result)) {",
     "            if (__FirstTime(engine, 1U << transfer->Result) || 1) {"),
    ("no check for a busy controller", "engine.c",
     "    status = __PollDone(engine, 0, messageEndUs);", "    status = OS_EOK;"),
    ("step limit", "engine.h",
     "#define BSC_STEP_LIMIT_US 100000U", "#define BSC_STEP_LIMIT_US 200000U"),
    ("no limit for a message", "engine.c",
     "    if (endUs > messageEndUs) {\n        endUs = messageEndUs;\n    }\n", "    (void)messageEndUs;\n"),
    ("message limit by 400 kHz", "engine.c",
     "BscMessageLimitUs(message->Length, engine->BusHz);", "BscMessageLimitUs(message->Length, 400000U);"),
    ("no minimum for a message", "engine.c",
     "    return limitUs < __MESSAGE_MINIMUM_US ? __MESSAGE_MINIMUM_US : limitUs;", "    return limitUs;"),
    ("no last look after a long sleep", "engine.c",
     "        nowUs = DDKGetTimeUs(OSTimeSource_MONOTONIC);\n"
     "        if ((__Read(engine, BSC_ENABLE) & BSC_ENABLE_DONE) == wanted) {\n"
     "            return OS_EOK;\n        }\n"
     "        if (nowUs >= endUs) {\n            return OS_ETIMEOUT;\n        }\n",
     "        nowUs = DDKGetTimeUs(OSTimeSource_MONOTONIC);\n"
     "        if (nowUs >= endUs) {\n            return OS_ETIMEOUT;\n        }\n"
     "        if ((__Read(engine, BSC_ENABLE) & BSC_ENABLE_DONE) == wanted) {\n"
     "            return OS_EOK;\n        }\n"),
    ("driver spins", "engine.c",
     "        if (usched_job_sleep_us(__POLL_PAUSE_US) != 0) {", "        if (0) {"),
    ("failed sleep ignored", "engine.c",
     "                      engine->Name, errno);\n            }\n            return OS_EUNKNOWN;",
     "                      engine->Name, errno);\n            }"),
    ("step not ended after its limit", "engine.c",
     "    endStatus = __EndStep(engine);", "    endStatus = status == OS_ETIMEOUT ? OS_EOK : __EndStep(engine);"),
    ("interrupt left on", "engine.c",
     "    controlStatus = __Write(engine, BSC_CONTROL, engine->SpeedBits);", "    controlStatus = OS_EOK;"),
    # The contract. "common/" is the shared I2C library.
    ("controller not given to the library", "device.c",
     "    I2CControllerAdd(&state->Contract, device->DeviceId, state->Engine.Name, __Transfer, device);\n",
     "    (void)__Transfer;\n"),
    ("contract not registered", "device.c",
     '    status = I2CServiceRegister("brcmstb-i2c");', "    status = OS_EOK;"),
    ("NACK in a later step taken for the address", "device.c",
     "            if (message->Moved == 0) {", "            if (1) {"),
    ("NACK in the first step taken for a byte", "device.c",
     "            if (message->Moved == 0) {", "            if (0) {"),
    ("NACK in a later step of a read taken for a refused byte", "device.c",
     "            return message->Direction == BSC_WRITE ? CTT_I2C_STATUS_DATA_NACK : CTT_I2C_STATUS_BUS_ERROR;",
     "            return CTT_I2C_STATUS_DATA_NACK;"),
    ("library keeps a stopped device", "device.c",
     "    status = I2CControllerRemove(&state->Contract, &deadline);", "    status = OS_EOK;"),
    ("busy controller read as a bus error", "device.c",
     "        case BSC_RESULT_BUSY:\n            return CTT_I2C_STATUS_TIMEOUT;",
     "            return CTT_I2C_STATUS_TIMEOUT;"),
    ("bytes of an unfinished write counted", "device.c",
     "        return message->Moved;\n    }\n    return 0;", "        return message->Moved;\n    }\n    return message->Moved;"),
    ("bytes before a refused one not counted", "device.c",
     " || status == CTT_I2C_STATUS_DATA_NACK) {", ") {"),
    ("completed not handed on", "device.c",
     "    transfer->Completed = engineTransfer.Completed;\n", ""),
    ("status not handed on", "device.c",
     "    if (engineTransfer.Completed < transfer->Count) {", "    if (0) {"),
    ("address of the first message for the whole list", "device.c",
     "        messages[i].Address = transfer->Messages[i].Address;",
     "        messages[i].Address = transfer->Messages[0].Address;"),
    ("a ninth waiting call", "common/include/ddk/i2c/i2c-controller.h",
     "#define I2C_WAITING_LIMIT      8U", "#define I2C_WAITING_LIMIT      9U"),
    ("a fifth waiting call of one caller", "common/include/ddk/i2c/i2c-controller.h",
     "#define I2C_WAITING_PER_CALLER 4U", "#define I2C_WAITING_PER_CALLER 5U"),
    ("longer wait for the bus", "common/i2c-controller.c",
     "#define __BUS_WAIT_LIMIT_US 4000000U", "#define __BUS_WAIT_LIMIT_US 5000000U"),
    ("a second call beside the running one", "common/i2c-controller.c",
     "        controller->Bus = I2C_BUS_BUSY;", "        (void)0;"),
    ("unreadable clock ignored by the library", "common/i2c-controller.c",
     "        return OS_EUNKNOWN;\n", ""),
)


def generate_protocols(output):
    for contract, sides in (("driver.gr", ["--server"]), ("i2c.gr", ["--client", "--server"])):
        subprocess.run(["python3", str(ROOT / "librt/libgracht/generator/parser.py"),
                        "--service", str(ROOT / "protocols/contracts" / contract),
                        "--out", str(output), "--lang-c"] + sides, check=True, stdout=subprocess.DEVNULL)
    # process.gr has the grant types of the read buffer.
    subprocess.run(["python3", str(ROOT / "librt/libgracht/generator/parser.py"),
                    "--service", str(ROOT / "protocols/process.gr"),
                    "--out", str(output), "--lang-c", "--client"], check=True, stdout=subprocess.DEVNULL)


def host_flags(output, tree):
    flags = [os.environ.get("CC", "clang"), "-std=gnu11", "-DVALI", "-DMOLLENOS", "-DTESTING",
             "-DSERVICEAPI=static inline", "-DSERVICEABI=", "-fms-extensions",
             "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-Wno-sign-compare",
             "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g",
             "-isystem", str(output), "-I" + str(tree / "brcmstb"), "-I" + str(LIBRARY / "include" if tree == MODULE.parent else tree / "common/include"), "-I" + str(COMMON / "include")]
    flags += ["-I" + str(ROOT / path) for path in
              ("testing/include", "librt/libos/include", "librt/libddk/system/include",
               "librt/libds/include", "librt/libgracht/include")]
    flags += ["-idirafter", str(ROOT / "librt/libc/include")]
    return flags


def check_headers(output):
    for header in HEADERS:
        probe = output / "header_probe.c"
        include = '#include "' + str(MODULE / header) + '"\n'
        probe.write_text(include + include + "int main(void) { return 0; }\n")
        subprocess.run(host_flags(output, MODULE.parent) + ["-fsyntax-only", str(probe)], check=True)
        print("Header compiles alone and twice:", header, flush=True)


def cross_compile(output):
    compiler = os.environ.get("VALI_CLANG", "/usr/local/valicc/bin/clang")
    if not Path(compiler).exists():
        print("Vali compiler not found, cross-compilation skipped:", compiler, flush=True)
        return
    includes = ["-isystem", str(output), "-I" + str(MODULE), "-I" + str(LIBRARY / "include"), "-I" + str(COMMON / "include")]
    includes += ["-I" + str(ROOT / path) for path in (
        "librt/libc/include", "librt/libos/include", "librt/libddk/system/include",
        "librt/libds/include", "librt/libgracht/include")]
    for arch in ("i386", "amd64", "aarch64"):
        flags = [compiler, "--target=" + arch + "-uml-vali", "-std=gnu11",
                 "-fms-extensions", "-ffreestanding", "-nostdlibinc", "-O2",
                 "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-Wno-sign-compare"]
        if arch == "aarch64":
            flags += ["-march=armv8-a", "-mno-outline-atomics"]
        for source in SOURCES:
            subprocess.run(flags + includes + ["-c", str(MODULE / source),
                           "-o", str(output / "target.o")], check=True)
        print("BSC I2C production compilation:", arch, "passed", flush=True)


def run_test(output, tree, binary, environment, extra=()):
    flags = host_flags(output, tree) + list(extra)
    sources = [str(tree / "brcmstb" / source) for source in SOURCES]
    sources += [str((LIBRARY if tree == MODULE.parent else tree / "common") / source) for source in LIBRARY_SOURCES]
    sources += [str(COMMON / source) for source in COMMON_SOURCES]
    sources += [str(ROOT / "testing/brcmstb_i2c_test.c"),
                str(ROOT / "librt/libds/list.c"),
                str(ROOT / "librt/libddk/system/devices/firmware-node.c")]
    # The generated bindings are not held to the driver's warning rules.
    for name in ("ctt_i2c_service_client", "ctt_i2c_service_server"):
        object_file = output / (name + ".o")
        subprocess.run(flags + ["-w", "-c", str(output / (name + ".c")), "-o", str(object_file)], check=True)
        sources.append(str(object_file))
    subprocess.run(flags + sources + ["-o", str(binary)], check=True)
    return subprocess.run([str(binary)], capture_output=True, env=environment, timeout=60)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-brcmstb-i2c-") as directory:
        output = Path(directory)
        binary = output / "brcmstb_i2c_test"
        environment = dict(os.environ)
        sanitizer = f":exitcode={SANITIZER_EXIT}:halt_on_error=1"
        environment["ASAN_OPTIONS"] = environment.get("ASAN_OPTIONS", "") + ":detect_leaks=1" + sanitizer
        environment["UBSAN_OPTIONS"] = environment.get("UBSAN_OPTIONS", "") + ":print_stacktrace=1" + sanitizer

        generate_protocols(output)
        check_headers(output)
        completed = run_test(output, MODULE.parent, binary, environment)
        print(completed.stdout.decode(), end="", flush=True)
        if completed.returncode != 0:
            raise AssertionError("BSC I2C test failed: " + completed.stderr.decode())
        cross_compile(output)
        if not args.mutation_check:
            return

        for name, file_name, before, after in MUTATIONS:
            mutant = output / "mutant"
            if mutant.exists():
                shutil.rmtree(mutant)
            shutil.copytree(MODULE, mutant / "brcmstb")
            shutil.copytree(LIBRARY, mutant / "common")
            target = mutant / file_name if file_name.startswith("common/") else mutant / "brcmstb" / file_name
            original = target.read_text()
            assert original.count(before) == 1, name
            target.write_text(original.replace(before, after))
            # A mutant may leave a variable or parameter unused.
            try:
                completed = run_test(output, mutant, binary, environment, ("-Wno-error",))
            except subprocess.TimeoutExpired:
                raise AssertionError(f"Mutation hung instead of failing a CHECK: {name}")
            # A sanitizer fault or another exit code is no proof that a CHECK
            # saw the change.
            stderr = completed.stderr
            sanitizer_fault = b"Sanitizer" in stderr or b"runtime error:" in stderr
            if completed.returncode != CHECK_EXIT or b"CHECK failed" not in completed.stdout or sanitizer_fault:
                raise AssertionError(f"Mutation did not fail a CHECK: {name}: exit {completed.returncode}: "
                                     f"{completed.stdout.decode()[-400:]} {stderr.decode()[-400:]}")
            print("BSC I2C mutation rejected:", name, "|",
                  completed.stdout.decode().strip().splitlines()[-1], flush=True)
        print("BSC I2C mutations rejected:", len(MUTATIONS), flush=True)


if __name__ == "__main__":
    main()
