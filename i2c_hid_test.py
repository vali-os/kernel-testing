"""Check the HID over I2C transport (modules/input/hid-i2c) against a model of one HID over I2C device behind the generated ctt_i2c client and server, with the HID core linked: the start, a key press to the button event, reports with and without IDs, two reports behind one edge, bad lengths, short reads, a device that never stops reporting, refused devices, a stop during a read, and a level line that is held until the driver has read."""
import argparse
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DRIVER = ROOT / "modules/input/hid-i2c"
CORE = ROOT / "librt/libddk/hid"
# Driver sources linked into the test. main.c only forwards to device.c.
TEST_SOURCES = ("bus.c", "device.c", "events.c", "interrupt.c", "protocol.c")
# Sources that must also build for every Vali target.
TARGET_SOURCES = TEST_SOURCES + ("main.c",)
HEADERS = ("i2c-hid.h", "interrupt.h")
CORE_SOURCES = ("hid.c", "report_parser.c", "report_handler.c")

# Each mutation must make an assertion in i2c_hid_test.c fail.
MUTATIONS = (
    ("one report per interrupt", "protocol.c",
     "    uint32_t          readLimit = isLevel ? 1U : I2C_HID_READS_PER_INTERRUPT;",
     "    uint32_t          readLimit = 1U;"),
    ("another read limit", "i2c-hid.h",
     "#define I2C_HID_READS_PER_INTERRUPT 64U", "#define I2C_HID_READS_PER_INTERRUPT 65U"),
    ("length 0 does not end the round", "protocol.c",
     "        if (length == 0) {\n            return I2C_HID_READ_EMPTY;",
     "        if (0) {\n            return I2C_HID_READ_EMPTY;"),
    ("long report length accepted", "protocol.c",
     "        if (length < I2C_HID_LENGTH_FIELD || length > readLength) {",
     "        if (length < I2C_HID_LENGTH_FIELD) {"),
    ("every bad report logged", "protocol.c",
     "        device->Faults.BadReportLog = I2C_HID_FAULT_LOGGED;", "        (void)0;"),
    ("every failed read logged", "protocol.c",
     "        device->Faults.FailedReadLog = I2C_HID_FAULT_LOGGED;", "        (void)0;"),
    ("every input stop logged", "device.c",
     "    device->Faults.InputStopLog = I2C_HID_FAULT_LOGGED;", "    (void)0;"),
    ("a failed read ends the round", "protocol.c",
     "            if (failedInARow >= failedLimit) {",
     "            if (1) {"),
    ("lost buffer taken for failed reads", "protocol.c",
     "            if (status == OS_EBUSY) {\n                return I2C_HID_READ_BUFFER_LOST;",
     "            if (0) {\n                return I2C_HID_READ_BUFFER_LOST;"),
    ("no retry round", "device.c",
     "    if (*rounds < I2C_HID_RETRY_ROUNDS) {", "    if (0) {"),
    ("another retry bound", "i2c-hid.h",
     "#define I2C_HID_RETRY_ROUNDS   10U", "#define I2C_HID_RETRY_ROUNDS   11U"),
    ("read count past the request accepted", "bus.c",
     "    if (rpcStatus != 0 || result->Read > readLength) {", "    if (rpcStatus != 0) {"),
    ("a later I2C connection replaces the first", "device.c",
     "        if (answer.Connection.Kind == DeviceConnectionI2c && !i2cFound) {",
     "        if (answer.Connection.Kind == DeviceConnectionI2c) {"),
    ("reserved address accepted", "device.c",
     "    if (connection->Address < I2C_HID_ADDRESS_FIRST || connection->Address > I2C_HID_ADDRESS_LAST) {",
     "    if (0) {"),
    ("shared line accepted", "device.c",
     "    if (line.Sharing == I2C_HID_LINE_SHAREABLE) {", "    if (0) {"),
    ("a second stop tears down too", "device.c",
     "        } else if (device->RunState != I2C_HID_STOPPING_START && device->Teardown != I2C_HID_TEARDOWN_RUNNING) {",
     "        } else if (device->RunState != I2C_HID_STOPPING_START) {"),
    ("a stop does not end the reset wait", "device.c",
     "    if (device->RunState != I2C_HID_STARTING) {\n        status = OS_ECANCELLED;\n    } else if (status == OS_EOK) {",
     "    if (0) {\n        status = OS_ECANCELLED;\n    } else if (status == OS_EOK) {"),
    ("a retired descriptor is passed on", "device.c",
     "    if (__IsRetired(descriptor)) {", "    if (0) {"),
    ("descriptor length not checked", "protocol.c",
     "    if (descriptor->Length != I2C_HID_DESCRIPTOR_LENGTH) {", "    if (0) {"),
    ("descriptor version not checked", "protocol.c",
     "    if (descriptor->Version != I2C_HID_VERSION) {", "    if (0) {"),
    ("input length not checked", "protocol.c",
     "    if (descriptor->MaxInputLength < I2C_HID_LENGTH_FIELD || descriptor->MaxInputLength > CTT_I2C_LIMIT_READ_BYTES) {",
     "    if (0) {"),
    ("no read after the reset timed out", "protocol.c",
     "    switch (I2CHidReadReports(device, I2C_HID_REPORTS_DROP)) {\n        case I2C_HID_READ_STOPPED:\n            *end = I2C_HID_RESET_STOPPED;\n            break;",
     "    switch (I2C_HID_READ_EMPTY) {\n        case I2C_HID_READ_STOPPED:\n            *end = I2C_HID_RESET_STOPPED;\n            break;"),
    ("SET_POWER(ON) not retried", "protocol.c",
     "    if (status != OS_EOK && state == I2C_HID_POWER_ON && result->Call == I2C_HID_CALL_ANSWERED &&",
     "    if (0 &&"),
    ("no first round at start", "device.c",
     "    if (device->Interrupt.Trigger == I2C_HID_LINE_EDGE) {\n        device->Pending++;",
     "    if (0) {\n        device->Pending++;"),
    ("unrouted pin takes another line", "device.c",
     "    if (interrupts != 0) {\n        device->InterruptIndex = 0;",
     "    if (1) {\n        device->InterruptIndex = 0;"),
    ("no SET_POWER(SLEEP) at stop", "device.c",
     "    if (device->Setup == I2C_HID_SETUP_POWERED) {\n        status = I2CHidSetPower(device, I2C_HID_POWER_SLEEP",
     "    if (0) {\n        status = I2CHidSetPower(device, I2C_HID_POWER_SLEEP"),
    ("interrupt kept after a failed start", "device.c",
     "    status = I2CHidInterruptDestroy(&device->Interrupt, device->DeviceId);",
     "    status = OS_EOK;"),
    ("stop does not wait for the worker", "device.c",
     "    usched_cnd_notify_all(&g_changed);\n    while (device->Worker == I2C_HID_WORKER_RUNNING) {\n        usched_cnd_wait(&g_changed, &g_lock);\n    }\n",
     "    usched_cnd_notify_all(&g_changed);\n"),
    ("worker reads on during a stop", "protocol.c",
     "        if (I2CHidDeviceIsStopping(device)) {\n            return I2C_HID_READ_STOPPED;",
     "        if (0) {\n            return I2C_HID_READ_STOPPED;"),
    ("fast handler does not count", "interrupt.c",
     "    atomic_fetch_add(&shared->Interrupts, 1);\n", ""),
    ("interrupt before the RESET answers it", "protocol.c",
     "    if (I2CHidDeviceClearInterrupts(device) && device->Interrupt.Trigger == I2C_HID_LINE_LEVEL) {",
     "    if (0) {"),
    # The level line (M6 of docs/x86-i2c-touchpad-design.md).
    ("a pin is preferred to an Interrupt descriptor", "device.c",
     "    if (interrupts != 0) {\n        device->InterruptIndex = 0;",
     "    if (interrupts != 0 && routedIndex == DEVICE_CONNECTION_NO_INTERRUPT) {\n"
     "        device->InterruptIndex = 0;"),
    ("a level line handled as an edge line", "device.c",
     "    device->Interrupt.Trigger = line.Trigger;", "    device->Interrupt.Trigger = I2C_HID_LINE_EDGE;"),
    ("a level line that is no one-shot line", "interrupt.c",
     "        interrupt->Source.Flags = INTERRUPT_ONESHOT | INTERRUPT_EXCLUSIVE;",
     "        interrupt->Source.Flags = INTERRUPT_EXCLUSIVE;"),
    ("a level line that others can share", "interrupt.c",
     "        interrupt->Source.Flags = INTERRUPT_ONESHOT | INTERRUPT_EXCLUSIVE;",
     "        interrupt->Source.Flags = INTERRUPT_ONESHOT;"),
    ("a shared level line accepted", "device.c",
     "    if (line.Sharing == I2C_HID_LINE_SHAREABLE) {",
     "    if (line.Sharing == I2C_HID_LINE_SHAREABLE && line.Trigger == I2C_HID_LINE_EDGE) {"),
    ("an edge line as a one-shot line", "interrupt.c",
     "    if (interrupt->Trigger == I2C_HID_LINE_LEVEL) {\n        interrupt->Source.Flags",
     "    if (1) {\n        interrupt->Source.Flags"),
    ("a level line read until it is empty", "protocol.c",
     "    uint32_t          readLimit = isLevel ? 1U : I2C_HID_READS_PER_INTERRUPT;",
     "    uint32_t          readLimit = I2C_HID_READS_PER_INTERRUPT;"),
    ("a failed read on a level line is not counted", "protocol.c",
     "    uint32_t          failedLimit = isLevel ? 1U : I2C_HID_FAILED_READS_IN_A_ROW;",
     "    uint32_t          failedLimit = I2C_HID_FAILED_READS_IN_A_ROW;"),
    ("a read on a level line without an interrupt at start", "device.c",
     "    if (device->Interrupt.Trigger == I2C_HID_LINE_EDGE) {\n        device->Pending++;",
     "    if (1) {\n        device->Pending++;"),
    ("a read on a level line without an interrupt after the reset", "protocol.c",
     "    if (device->Interrupt.Trigger == I2C_HID_LINE_LEVEL) {\n        *end = I2C_HID_RESET_TIMED_OUT;",
     "    if (0) {\n        *end = I2C_HID_RESET_TIMED_OUT;"),
    ("done not said by the worker", "device.c",
     "        I2CHidDeviceFinishInterrupt(device, end);\n", ""),
    ("done not said during the reset wait", "protocol.c",
     "        I2CHidDeviceFinishInterrupt(device, readEnd);\n        switch (readEnd) {",
     "        switch (readEnd) {"),
    ("done not said before the RESET", "protocol.c",
     "        I2CHidDeviceFinishInterrupt(device, readEnd);\n    }\n", "    }\n"),
    ("done not said after a failed read", "device.c",
     "device->Interrupt.Hold != I2C_HID_HOLD_ACTIVE || end == I2C_HID_READ_BUFFER_LOST ||",
     "device->Interrupt.Hold != I2C_HID_HOLD_ACTIVE || end == I2C_HID_READ_BUFFER_LOST || "
     "end == I2C_HID_READ_FAILED ||"),
    ("done said after the read buffer was lost", "device.c",
     "device->Interrupt.Hold != I2C_HID_HOLD_ACTIVE || end == I2C_HID_READ_BUFFER_LOST ||",
     "device->Interrupt.Hold != I2C_HID_HOLD_ACTIVE ||"),
    ("done said while the device stops", "device.c",
     "        (device->RunState != I2C_HID_STARTING && device->RunState != I2C_HID_RUNNING)) {\n"
     "        usched_mtx_unlock(&g_lock);\n        return;",
     "        0) {\n        usched_mtx_unlock(&g_lock);\n        return;"),
    ("done said before the read", "device.c",
     "        end = I2CHidReadReports(device, I2C_HID_REPORTS_DELIVER);",
     "        I2CHidDeviceFinishInterrupt(device, I2C_HID_READ_ONE);\n"
     "        end = I2CHidReadReports(device, I2C_HID_REPORTS_DELIVER);"),
    ("the hold is ended after the kernel was told", "device.c",
     "    status = I2CHidInterruptDone(&device->Interrupt);",
     "    status = I2CHidInterruptDone(&device->Interrupt);\n    device->Interrupt.Hold = I2C_HID_HOLD_NONE;"),
    ("the hold is never ended", "device.c",
     "    device->Interrupt.Hold = I2C_HID_HOLD_NONE;\n", ""),
    ("an interrupt ended without a hold", "device.c",
     "    if (device->Interrupt.Hold != I2C_HID_HOLD_ACTIVE ||",
     "    if (device->Interrupt.Trigger != I2C_HID_LINE_LEVEL ||"),
    ("a retry round on a level line", "device.c",
     "        if (device->Interrupt.Trigger == I2C_HID_LINE_LEVEL) {\n            return __WAIT_INTERRUPT;\n        }\n",
     ""),
    ("the hold is not noted", "interrupt.c",
     "        interrupt->Hold = I2C_HID_HOLD_ACTIVE;", "        (void)0;"),
    ("no pause after a failed read", "device.c",
     "    if (end == I2C_HID_READ_FAILED && usched_job_sleep_us(I2C_HID_RETRY_PAUSE_US) != 0) {",
     "    if (0) {"),
    ("a report does not end a row of failed reads", "device.c",
     "        case I2C_HID_READ_ONE:\n            *rounds = 0;", "            *rounds = 0;"),
    ("a done that failed is not noticed", "device.c",
     "    status = I2CHidInterruptDone(&device->Interrupt);\n    if (status != OS_EOK) {",
     "    status = I2CHidInterruptDone(&device->Interrupt);\n    if (0) {"),
    # The _DSM evaluation (stage S6b of the deviced work that reversed I7).
    ("the _DSM answer is not range checked", "device.c",
     "    if (status != OS_EOK || value > UINT16_MAX) {", "    if (status != OS_EOK) {"),
    ("the _DSM answer type is not checked", "device.c",
     "    status = DeviceAcpiValueInteger(&result, &value);\n",
     "    status = OS_EOK;\n    value = result.Length;\n"),
    ("the wrong UUID", "device.c",
     "    0xAD, 0x05, 0xB3, 0x0A, 0x3D, 0x89, 0x38, 0xDE\n};",
     "    0xAD, 0x05, 0xB3, 0x0A, 0x3D, 0x89, 0x38, 0xDF\n};"),
    ("the wrong revision", "device.c",
     "#define __HID_DSM_REVISION 1U", "#define __HID_DSM_REVISION 2U"),
    ("the wrong function", "device.c",
     "#define __HID_DSM_FUNCTION 1U", "#define __HID_DSM_FUNCTION 0U"),
    ("a missing _DSM is not refused", "device.c",
     "            free(call);\n            return OS_ENOTSUPPORTED;\n        case OS_EDEVFAULT:",
     "            free(call);\n            device->DescriptorRegister = 1;\n            return OS_EOK;\n"
     "        case OS_EDEVFAULT:"),
    ("the evaluation comes after the first transfer", "device.c",
     "    if (status == OS_EOK) {\n        status = __ReadReportDescriptor(device);",
     "    if (status == OS_EOK) {\n        status = __ReadDescriptorRegister(device);\n    }\n"
     "    if (status == OS_EOK) {\n        status = __ReadReportDescriptor(device);"),
)


# Each one breaks the fast handler in a way that only its object code shows. The
# object code check must refuse it for every architecture. The first text goes in
# front of the handler, the second to its end.
HANDLER_MUTATIONS = (
    ("the fast handler writes a global",
     "extern volatile unsigned int g_mutant;\n", "    g_mutant++;\n"),
    ("the fast handler calls a function of another file",
     "extern void Mutant(void);\n", "    Mutant();\n"),
    ("the fast handler calls a function of its own file",
     "__attribute__((noinline)) static void Mutant(void) { __asm__ volatile(\"\"); }\n", "    Mutant();\n"),
)


def generate_contracts(output):
    # The bindings are generated the same way the build does. The test links
    # the generated ctt_i2c client and server, so every call travels the wire
    # form. process.gr gives the grant types, driver.gr, device.gr and
    # input.gr what main.c and events.c need.
    generated = output / "generated"
    generated.mkdir()
    for service in ("i2c", "driver", "input"):
        subprocess.run(["python3", str(ROOT / "librt/libgracht/generator/parser.py"),
                        "--service", str(ROOT / "protocols/contracts" / (service + ".gr")),
                        "--out", str(generated), "--lang-c", "--client", "--server"],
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
    flags = [os.environ.get("CC", "clang"), "-std=gnu11", "-DVALI", "-DTESTING", "-pthread",
             "-DSERVICEAPI=static inline", "-DSERVICEABI=",
             # The event descriptor calls are faked. Renaming them keeps the
             # host's own read, close and ioctl, which the sanitizers use.
             "-Dread=I2CHidTestRead", "-Dclose=I2CHidTestClose", "-Dioctl=I2CHidTestIoctl",
             "-Wall", "-Wextra", "-Werror",
             "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g"]
    flags += ["-I" + str(shims), "-isystem", str(generated)]
    flags += ["-I" + str(ROOT / path) for path in
              ("librt/libos/include", "librt/libddk/system/include", "librt/libddk/hid/include", "librt/libds/include", "librt/libgracht/include")]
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


def check_manifest():
    # The manifest binds PNP0C50 and ACPI0C50 (I4) and asks only for the
    # interrupt capability: the driver maps no register.
    text = (DRIVER / "i2c-hid.yaml").read_text()
    ids = re.findall(r"^\s+-\s+(\S+)\s*$", text.split("acpi-ids:")[1], re.MULTILINE)
    capabilities = re.findall(r"^\s+-\s+(\S+)\s*$", text.split("capabilities:")[1].split("acpi-ids:")[0],
                              re.MULTILINE)
    assert ids == ["PNP0C50", "ACPI0C50"], ids
    assert capabilities == ["interrupt-control"], capabilities
    print("Manifest lists PNP0C50 and ACPI0C50 with interrupt-control", flush=True)


def cross_compile(output, generated, mutation_check):
    compiler = os.environ.get("VALI_CLANG", "/usr/local/valicc/bin/clang")
    if not Path(compiler).exists():
        print("Vali compiler not found, cross-compilation skipped:", compiler, flush=True)
        return
    mutants = handler_mutants(output) if mutation_check else []
    includes = ["-isystem", str(generated)]
    includes += ["-I" + str(ROOT / path) for path in (
        "librt/libc/include", "librt/libos/include", "librt/libddk/system/include", "librt/libddk/hid/include",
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
        check_fast_handler(target_flags + includes, DRIVER / "interrupt.c", output, arch)
        print("I2C HID production compilation:", arch, "passed", flush=True)
        for name, source in mutants:
            reason = fast_handler_fault(target_flags + includes, source, output, arch)
            assert reason is not None, "Mutation passed the object code check on " + arch + ": " + name
            print("I2C HID mutation rejected:", name, "on", arch, "(" + reason + ")", flush=True)


def handler_mutants(output):
    # Each mutant gets the driver's layout, as interrupt.c includes its header.
    original = (DRIVER / "interrupt.c").read_text()
    start = "DDK_IRQ_HANDLER\n"
    end = "    return IRQSTATUS_HANDLED;\n"
    assert original.count(start) == 1 and original.count(end) == 1
    mutants = []
    for index, (name, before, inside) in enumerate(HANDLER_MUTATIONS):
        directory = output / ("handler" + str(index))
        shutil.copytree(DRIVER, directory)
        (directory / "interrupt.c").write_text(original.replace(start, before + start).replace(end, inside + end))
        mutants.append((name, directory / "interrupt.c"))
    return mutants


def fast_handler_fault(flags, source, output, arch):
    # The kernel maps one page from the fast handler's entry and nothing of
    # the module. The handler must call nothing but its function table, and
    # must reach no global. Returns what breaks that, or None:
    # - A relocation inside the handler. The Vali compiler writes COFF objects
    #   for every architecture (IMAGE_REL_*). ELF objects have R_*.
    # - A call or a jump to another function of the file. It has a relocation in a
    #   COFF object, but an assembler may leave that out in an ELF object. The
    #   disassembly names the function of every target.
    objdump = shutil.which("llvm-objdump")
    assert objdump is not None, "llvm-objdump is needed to check the fast handler"
    obj = output / "interrupt.o"
    subprocess.run(flags + ["-c", str(source), "-o", str(obj)], check=True)
    # COFF (i386) names C symbols with a leading underscore.
    symbol = "_I2CHidFastInterrupt" if arch == "i386" else "I2CHidFastInterrupt"
    listing = subprocess.run([objdump, "-d", "-r", "--disassemble-symbols=" + symbol, str(obj)],
                             check=True, capture_output=True, text=True).stdout
    body = listing.split("<" + symbol + ">:")[1]
    assert body.strip(), listing
    relocation = re.search(r"^\s+[0-9a-f]+:\s+((?:IMAGE_REL_|R_)\S+\s+\S+)", body, re.MULTILINE)
    if relocation:
        return "relocation " + " ".join(relocation.group(1).split())
    for target in re.findall(r"<([^>+]+)(?:\+0x[0-9a-f]+)?>", body):
        if target != symbol:
            return "direct branch to " + target
    return None


def check_fast_handler(flags, source, output, arch):
    reason = fast_handler_fault(flags, source, output, arch)
    assert reason is None, "the fast handler reaches outside itself on " + arch + ": " + str(reason)


def core_flags():
    # The HID core is built the way testing/hid_core_test.py builds it: with
    # Vali's libc headers first, which give it PRIuIN and the key codes, and
    # with the sanitizers of the test.
    flags = [os.environ.get("CC", "clang"), "-std=gnu11", "-DVALI", "-DTESTING", "-DMOLLENOS",
             "-D__time64_t=int64_t", "-fms-extensions", "-Wno-macro-redefined", "-w",
             "-Werror=implicit-function-declaration",
             "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g"]
    flags += ["-I" + str(ROOT / path) for path in
              ("librt/libc/include", "librt/libos/include", "librt/libds/include", "librt/libddk/system/include", "librt/libddk/hid/include")]
    return flags


def run_test(flags, driver, core, generated, binary, environment):
    sources = [str(ROOT / "testing/i2c_hid_test.c")]
    sources += [str(driver / source) for source in TEST_SOURCES]
    sources.append(str(ROOT / "librt/libds/list.c"))
    # The builders and readers of the _DSM evaluation, used by the driver and
    # by the test's answer.
    sources.append(str(ROOT / "librt/libddk/system/devices/acpi-evaluate.c"))
    for source in CORE_SOURCES:
        objectFile = binary.parent / ("core_" + source + ".o")
        subprocess.run(core_flags() + ["-c", str(core / source), "-o", str(objectFile)], check=True)
        sources.append(str(objectFile))
    # The generated bindings are not held to the driver's warning rules.
    for name in ("ctt_i2c_service_client", "ctt_i2c_service_server"):
        objectFile = binary.parent / (name + ".o")
        subprocess.run(flags + ["-w", "-c", str(generated / (name + ".c")), "-o", str(objectFile)], check=True)
        sources.append(str(objectFile))
    subprocess.run(flags + ["-I" + str(driver), "-Wno-unused-parameter"] + sources + ["-o", str(binary)],
                   check=True)
    # Core files of a crashing test go to the temporary directory, if any.
    return subprocess.run([str(binary)], capture_output=True, env=environment, timeout=300,
                          cwd=str(binary.parent))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-i2c-hid-") as directory:
        output = Path(directory)
        binary = output / "i2c-hid"
        environment = dict(os.environ)
        environment["ASAN_OPTIONS"] = environment.get("ASAN_OPTIONS", "") + ":detect_leaks=0"
        generated = generate_contracts(output)
        flags = host_flags(output, generated)

        check_manifest()
        check_headers(flags, output, DRIVER)
        completed = run_test(flags, DRIVER, CORE, generated, binary, environment)
        print(completed.stdout.decode(), end="", flush=True)
        if completed.returncode != 0:
            raise AssertionError("I2C HID test failed: " + completed.stderr.decode())
        cross_compile(output, generated, args.mutation_check)
        if not args.mutation_check:
            return

        for name, file_name, before, after in MUTATIONS:
            # The driver includes the core's header as ../hid-common/hid.h,
            # so both are copied side by side.
            mutant = output / "mutant"
            if mutant.exists():
                shutil.rmtree(mutant)
            shutil.copytree(DRIVER, mutant / "hid-i2c")
            shutil.copytree(CORE, mutant / "hid-common")
            target = mutant / "hid-i2c" / file_name
            original = target.read_text()
            assert original.count(before) == 1, name
            target.write_text(original.replace(before, after))
            # A mutant may leave a function or variable unused. That is not
            # what the check is about, so warnings do not stop it.
            completed = run_test(flags + ["-Wno-error"], mutant / "hid-i2c", mutant / "hid-common", generated,
                                 binary, environment)
            # A sanitizer crash or an arbitrary nonzero exit is not evidence
            # that a regression assertion detected the changed behavior.
            sanitizer_fault = b"AddressSanitizer" in completed.stderr or b"runtime error:" in completed.stderr
            if completed.returncode != -signal.SIGABRT or b"Assertion" not in completed.stderr or sanitizer_fault:
                raise AssertionError(f"Mutation did not fail an assertion: {name}: {completed.stderr.decode()}")
            print("I2C HID mutation rejected:", name, flush=True)


if __name__ == "__main__":
    main()
