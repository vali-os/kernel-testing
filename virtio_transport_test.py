"""Check ACCESS_PLATFORM negotiation and the bus mastering order of the Virtio PCI transport.

Compiles the real librt/libddk/virtio/pci.c against a model of one PCI
function and runs it on the host. With --mutation-check, each mutation of pci.c
must be rejected by a failed test check. A compile error, a sanitizer report or
a crash does not count as a rejection.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "librt/libddk/virtio/pci.c"

# Bus mastering is requested in VirtioPciFinishInitialization. The mutations
# below move or drop that request, or change the ACCESS_PLATFORM rules.
FINISH_BUS_MASTER = """    oserr = OSDeviceIOCtl(
        transport->Device->Base.Id,
        OSIOCTLREQUEST_BUS_CONTROL,
        &(struct OSIOCtlBusControl) {
            .Flags = transport->BusControlFlags | DEVICEMANAGER_IOCTL_BUSMASTER_ENABLE
        },
        sizeof(struct OSIOCtlBusControl)
    );
    if (oserr != OS_EOK) {
        ERROR("VirtioPciFinishInitialization: bus mastering enable failed: %u", oserr);
        return oserr;
    }
"""
FINISH_END = """        ERROR("VirtioPciFinishInitialization: device needs reset or failed");
        return OS_EDEVFAULT;
    }
"""

MUTATIONS = (
    ("ACCESS_PLATFORM not required for a translated context",
     ((
         "        requiredFeatures |= VIRTIO_F_ACCESS_PLATFORM;\n",
         "        requiredFeatures |= 0;\n",
     ),)),
    ("ACCESS_PLATFORM never offered",
     ((
         "    supportedFeatures |= VIRTIO_F_ACCESS_PLATFORM;\n",
         "    supportedFeatures |= 0;\n",
     ),)),
    ("bus mastering enabled in initialize",
     ((
         "            .Flags = transport->BusControlFlags\n",
         "            .Flags = transport->BusControlFlags | DEVICEMANAGER_IOCTL_BUSMASTER_ENABLE\n",
     ),)),
    ("bus mastering not enabled in finish",
     ((
         "            .Flags = transport->BusControlFlags | DEVICEMANAGER_IOCTL_BUSMASTER_ENABLE\n",
         "            .Flags = transport->BusControlFlags\n",
     ),)),
    ("bus mastering enabled after DRIVER_OK",
     ((FINISH_BUS_MASTER, ""), (FINISH_END, FINISH_END + FINISH_BUS_MASTER))),
    ("register decoding dropped when bus mastering is enabled",
     ((
         "            .Flags = transport->BusControlFlags | DEVICEMANAGER_IOCTL_BUSMASTER_ENABLE\n",
         "            .Flags = DEVICEMANAGER_IOCTL_ENABLE | DEVICEMANAGER_IOCTL_BUSMASTER_ENABLE\n",
     ),)),
    ("DMA context flags error ignored",
     ((
         "        ERROR(\"VirtioPciTransportInitialize: reading the DMA context flags failed: %u\", oserr);\n"
         "        goto error;\n",
         "        ERROR(\"VirtioPciTransportInitialize: reading the DMA context flags failed: %u\", oserr);\n",
     ),)),
)


def compile_test(flags, output, source=None):
    command = list(flags)
    if source is not None:
        command.append('-DVIRTIO_PCI_SOURCE="' + str(source) + '"')
    command += [str(ROOT / "testing/virtio_transport_test.c"), "-o", str(output)]
    subprocess.run(command, check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    mutation_check = parser.parse_args().mutation_check
    flags = [os.environ.get("CC", "clang"), "-std=c11", "-D_POSIX_C_SOURCE=200809L", "-DVALI", "-DTESTING",
             "-DSERVICEAPI=static inline", "-DSERVICEABI=", "-fms-extensions",
             "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-Wno-unused-parameter",
             "-Wno-sign-compare", "-Wno-macro-redefined",
             "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g"]
    flags += ["-I" + str(ROOT / path) for path in (
        "testing/include", "librt/libddk/virtio/include", "librt/libos/include",
        "librt/libddk/system/include", "librt/libds/include", "librt/libgracht/include")]
    # pci.c reaches Vali-only headers such as <os/device.h> through the C
    # library include path. It goes last, so host headers win.
    flags += ["-idirafter", str(ROOT / "librt/libc/include")]
    environment = dict(os.environ)
    environment["ASAN_OPTIONS"] = environment.get("ASAN_OPTIONS", "") + ":detect_leaks=0"

    with tempfile.TemporaryDirectory(prefix="vali-virtio-transport-") as directory:
        output = Path(directory)
        binary = output / "virtio-transport-test"
        compile_test(flags, binary)
        subprocess.run([str(binary)], check=True, env=environment)
        if not mutation_check:
            return

        original = SOURCE.read_text()
        rejected = 0
        for name, replacements in MUTATIONS:
            mutated = original
            for old, new in replacements:
                assert mutated.count(old) == 1, name
                mutated = mutated.replace(old, new)
            mutant = output / "pci-mutant.c"
            mutant.write_text(mutated)
            mutant_binary = output / "virtio-transport-mutant"
            # A mutant that does not compile stops the run instead of counting.
            compile_test(flags, mutant_binary, mutant)
            result = subprocess.run([str(mutant_binary)], env=environment, capture_output=True, timeout=60)
            # Only a failed CHECK counts. It prints "line N: ..." and exits
            # with 1. A sanitizer report or any other crash is not a rejection.
            test_assert = result.returncode == 1 and (
                result.stdout.startswith(b"line ") or b"\nline " in result.stdout)
            sanitizer_fault = b"AddressSanitizer" in result.stderr or b"runtime error:" in result.stderr
            if not test_assert or sanitizer_fault:
                raise AssertionError("Undetected mutation: " + name + ": " + str(result))
            rejected += 1
            print("Rejected mutation:", name, "(" + result.stdout.decode().strip() + ")", flush=True)
        print("Rejected", rejected, "of", len(MUTATIONS), "mutations", flush=True)


if __name__ == "__main__":
    main()
