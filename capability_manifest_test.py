"""Exercise the production YAML parsers and audited driver capability masks.

Set CC to a host Clang compiler. On Windows, --target selects the host ABI.
--mutation-check proves the service transition, missing driver grant and missing
capability name regressions are detected, using temporary copies without changing
repository sources.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
# I/O plus interrupts for controllers. The polled platform drivers (the GPIO
# blocks and the firmware mailbox) only need I/O. Their DMA pages come from
# the device's DMA context, which needs no capability.
# USB class drivers and filesystems delegate hardware access over RPC.
MASKS = {
    "input/ps2/ps2.yaml": 0x28,
    "virtio/blk/virtio-blk.yaml": 0x28,
    "virtio/net/virtio-net.yaml": 0x28,
    "storage/ahci/ahci.yaml": 0x28,
    "storage/nvme/nvme.yaml": 0x28,
    "storage/sdhci/sdhci.yaml": 0x28,
    "eth/e1000e/e1000e.yaml": 0x28,
    "eth/genet/genet.yaml": 0x28,
    "eth/rp1-gem/rp1-gem.yaml": 0x28,
    "serial/uart/pl011/pl011.yaml": 0x28,
    "graphics/v3d/module/v3d.yaml": 0x28,
    # The display drivers stop the system log from drawing on the firmware's framebuffer
    # (0x2000). fb-display maps that framebuffer (0x100) and has no registers and no
    # interrupt.
    "graphics/bcm-display/module/bcm-display.yaml": 0x2028,
    "graphics/fb-display/fb-display.yaml": 0x2100,
    "platform/brcm-soc/brcm-soc.yaml": 0x08,
    "platform/rpi-firmware/rpi-firmware.yaml": 0x08,
    # The TLMM driver maps the PDC, which it writes, and installs no interrupt.
    "platform/qcom-tlmm/qcom-tlmm.yaml": 0x08,
    "platform/rp1/rp1.yaml": 0x08,
    "serial/usb/ehci/ehci.yaml": 0x28,
    "serial/usb/ohci/ohci.yaml": 0x28,
    "serial/usb/uhci/uhci.yaml": 0x28,
    "serial/usb/xhci/xhci.yaml": 0x28,
    "serial/i2c/qcom-geni/qcom-geni-i2c.yaml": 0x28,
    "serial/i2c/designware/designware-i2c.yaml": 0x28,
    # The BSC driver polls and takes no interrupt.
    "serial/i2c/brcmstb/brcmstb-i2c.yaml": 0x08,
    # The I2C HID driver reaches its device through the I2C controller's
    # driver and only installs the handler of its interrupt line.
    "input/hid-i2c/i2c-hid.yaml": 0x20,
    "serial/usb/hub/usbhub.yaml": 0,
    "input/hid-usb/hid.yaml": 0,
    # The USB Ethernet driver has no hardware of its own. The USB host
    # controller driver moves its frames.
    "eth/usb-cdc/usb-cdc.yaml": 0,
    "storage/msd/msd.yaml": 0,
    "filesystems/mfs/mfs.yaml": 0,
    "filesystems/valifs/valifs.yaml": 0,
}
# Service manifests whose capabilities are audited. deviced holds grant-control,
# firmware-access, ramdisk-access, deviceio-management (0x18) and interrupt-host
# (0x420). interrupt-host lets it resolve interrupt sources and run the bus calls.
# syslogd reads the kernel log (0x80), draws it on the firmware's framebuffer
# (0x100) and opens the console session of a display module (0x1000). It must not
# hold display-control.
SERVICE_MASKS = {
    "services/syslogd/syslogd.yaml": 0x1180,
    "services/deviced/deviced.yaml": 0x43F,
}
# Service manifests of test programs. powertest is the only program with
# power-control (0x200). Its refused mode runs without it.
TEST_SERVICE_MASKS = {
    "target/powertest/powertest.yaml": 0x200,
    "target/powertest/powertest-nocap.yaml": 0,
}
TEST_MASKS = {
    "edu/edu-msi.yaml": 0x28,
    "edu-intx/edu-intx.yaml": 0x28,
    "io-map/io-map.yaml": 0x08,
    "pci-acpi-node/pci-acpi-node.yaml": 0x08,
    "rocker/rocker-msix.yaml": 0x28,
}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--target")
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    actual = {p.relative_to(ROOT / "modules").as_posix()
              for p in (ROOT / "modules").rglob("*.yaml")}
    if actual != set(MASKS):
        raise RuntimeError(f"Driver audit inventory changed: {actual ^ set(MASKS)}")
    actual_tests = {p.relative_to(ROOT / "testing/modules").as_posix()
                    for p in (ROOT / "testing/modules").rglob("*.yaml")}
    if actual_tests != set(TEST_MASKS):
        raise RuntimeError(f"Test driver audit inventory changed: {actual_tests ^ set(TEST_MASKS)}")

    # Windows may keep a just-executed image locked briefly after process exit.
    with tempfile.TemporaryDirectory(prefix="vali-capability-manifests-",
                                     ignore_cleanup_errors=os.name == "nt") as directory:
        out = Path(directory)
        flags = [os.environ.get("CC", "clang"), "-std=c11", "-fms-extensions",
                 "-DMOLLENOS", "-DSERVICEAPI=static inline", "-DSERVICEABI=", "-DYAML_DECLARE_STATIC",
                 "-D__time64_t=int64_t", "-DNDEBUG", "-O2", "-Wno-macro-redefined",
                 "-ffunction-sections", "-fdata-sections"]
        if args.target:
            flags += [f"--target={args.target}"]
        for include in ("librt/libc/include", "librt/libos/include", "librt/libddk/system/include",
                        "librt/libds/include", "librt/libgracht/include", "librt/libyaml/include"):
            flags += ["-I", str(ROOT / include)]
        sources = [
            "testing/capability_manifest_test.c",
            "services/processd/services/parser.c",
            "services/deviced/core/configparser.c",
            "librt/libddk/system/core/capabilities.c",
            "librt/libds/list.c",
            "librt/libds/mstring/core/mstr_new.c",
            "librt/libds/mstring/core/mstr_delete.c",
            "librt/libds/mstring/unicode/mstr_unicode.c",
            "librt/libds/mstring/unicode/mstr_conv.c",
            "librt/libds/mstring/unicode/mstr_digits.c",
            "librt/libds/mstring/unicode/mstr_props.c",
        ] + [f"librt/libyaml/{name}.c" for name in ("api", "parser", "reader", "scanner")]
        objects = []
        service_command = None
        for index, source in enumerate(sources):
            obj = out / f"{index}.obj"
            command = flags.copy()
            if source.startswith("services/processd/"):
                command += ["-I", str(ROOT / "services/processd/include")]
            # The test includes deviced's drivers.h, which includes its
            # neighbours with angle brackets.
            if source.startswith("services/deviced/") or source == "testing/capability_manifest_test.c":
                command += ["-I", str(ROOT / "services/deviced/include")]
            command += ["-c", str(ROOT / source), "-o", str(obj)]
            subprocess.run(command, check=True)
            if source == "services/processd/services/parser.c":
                service_command = command
            objects.append(str(obj))
        binary = out / ("test.exe" if os.name == "nt" else "test")
        link = flags + ["-fuse-ld=lld"] + objects + ["-o", str(binary)]
        link += (["-Wl,/opt:ref", "-llegacy_stdio_definitions"] if os.name == "nt"
                 else ["-Wl,--gc-sections"])
        subprocess.run(link, check=True)
        subprocess.run([str(binary)], check=True)
        for name, mask in MASKS.items():
            subprocess.run([str(binary), str(ROOT / "modules" / name), hex(mask)], check=True)
        for name, mask in TEST_MASKS.items():
            subprocess.run([str(binary), str(ROOT / "testing/modules" / name), hex(mask)], check=True)
        for name, mask in TEST_SERVICE_MASKS.items():
            subprocess.run([str(binary), "--service", str(ROOT / "testing" / name), hex(mask)], check=True)
        for name, mask in SERVICE_MASKS.items():
            subprocess.run([str(binary), "--service", str(ROOT / name), hex(mask)], check=True)

        if args.mutation_check:
            source = (ROOT / "services/processd/services/parser.c").read_text()
            start = source.index("        case STATE_CAPS_LIST:")
            end = source.index("        case STATE_SERVICEDEPS:", start)
            changed = source[start:end].replace("STATE_SERVICEKEY", "STATE_SERVICEDEPS")
            assert changed != source[start:end]
            mutant = out / "service-mutant.c"
            mutant.write_text(source[:start] + changed + source[end:])
            command = service_command.copy()
            command[command.index("-c") + 1] = str(mutant)
            subprocess.run(command, check=True)
            subprocess.run(link, check=True)
            result = subprocess.run([str(binary)])
            if result.returncode == 0:
                raise RuntimeError("Service parser regression escaped detection")
            print("Service transition mutation rejected")

            manifest = (ROOT / "modules/virtio/blk/virtio-blk.yaml").read_text()
            mutant_manifest = out / "virtio-blk.yaml"
            mutant_manifest.write_text(manifest.replace("    - deviceio-access\n", ""))
            result = subprocess.run([str(binary), str(mutant_manifest), "0x28"])
            if result.returncode == 0:
                raise RuntimeError("Missing driver capability escaped detection")
            print("Missing driver capability mutation rejected")

            # Without its entry in the name table, power-control is not
            # granted. The service parser is built again first, as the first
            # mutation left its object changed.
            subprocess.run(service_command[:service_command.index("-c") + 1]
                           + [str(ROOT / "services/processd/services/parser.c")]
                           + service_command[service_command.index("-c") + 2:], check=True)
            source = (ROOT / "librt/libddk/system/core/capabilities.c").read_text()
            entry = '    { "power-control",           CAPABILITY_POWER_CONTROL },\n'
            assert source.count(entry) == 1
            mutant = out / "capabilities-mutant.c"
            mutant.write_text(source.replace(entry, ""))
            index = sources.index("librt/libddk/system/core/capabilities.c")
            command = flags + ["-c", str(mutant), "-o", objects[index]]
            subprocess.run(command, check=True)
            subprocess.run(link, check=True)
            result = subprocess.run([str(binary), "--service", str(ROOT / "testing/target/powertest/powertest.yaml"),
                                     "0x200"])
            if result.returncode == 0:
                raise RuntimeError("Missing power-control name escaped detection")
            print("Missing power-control name mutation rejected")

            # Without its entry in the name table, deviced loses interrupt-host.
            entry = '    { "interrupt-host",          CAPABILITY_INTERRUPT_HOST },\n'
            assert source.count(entry) == 1
            mutant.write_text(source.replace(entry, ""))
            subprocess.run(command, check=True)
            subprocess.run(link, check=True)
            result = subprocess.run([str(binary), "--service", str(ROOT / "services/deviced/deviced.yaml"),
                                     hex(SERVICE_MASKS["services/deviced/deviced.yaml"])])
            if result.returncode == 0:
                raise RuntimeError("Missing interrupt-host name escaped detection")
            print("Missing interrupt-host name mutation rejected")

            # Without its entry in the name table, a manifest that names
            # display-control gets nothing. No manifest names it yet, so the
            # service cases check it.
            entry = '    { "display-control",         CAPABILITY_DISPLAY_CONTROL },\n'
            assert source.count(entry) == 1
            mutant.write_text(source.replace(entry, ""))
            subprocess.run(command, check=True)
            subprocess.run(link, check=True)
            result = subprocess.run([str(binary)])
            if result.returncode == 0:
                raise RuntimeError("Missing display-control name escaped detection")
            print("Missing display-control name mutation rejected")

            # The same for display-console. The service cases find it first.
            entry = '    { "display-console",         CAPABILITY_DISPLAY_CONSOLE },\n'
            assert source.count(entry) == 1
            mutant.write_text(source.replace(entry, ""))
            subprocess.run(command, check=True)
            subprocess.run(link, check=True)
            result = subprocess.run([str(binary)])
            if result.returncode == 0:
                raise RuntimeError("Missing display-console name escaped detection")
            print("Missing display-console name mutation rejected")

            # And for console-inhibit, which the display module needs to start.
            entry = '    { "console-inhibit",         CAPABILITY_CONSOLE_INHIBIT },\n'
            assert source.count(entry) == 1
            mutant.write_text(source.replace(entry, ""))
            subprocess.run(command, check=True)
            subprocess.run(link, check=True)
            result = subprocess.run([str(binary)])
            if result.returncode == 0:
                raise RuntimeError("Missing console-inhibit name escaped detection")
            print("Missing console-inhibit name mutation rejected")


if __name__ == "__main__":
    main()
