#!/usr/bin/env bash
# Host test of the publication of a PCI host in deviced (bus/pci/publish.c),
# with pci_host_test.c in its --publication-only mode. firmware/test.sh runs
# the whole of pci_host_test.c. With --mutation-check, each mutation below is
# applied to a private copy of publish.c, device.c or bar-assignment.c, and
# the test must stop at a CHECK for every one of them. The working tree is never
# changed.
set -euo pipefail
mutation_check=0
if [[ ${1:-} == --mutation-check && $# == 1 ]]; then
    mutation_check=1
elif [[ $# != 0 ]]; then
    echo "Usage: $0 [--mutation-check]" >&2
    exit 2
fi
root=$(cd "$(dirname "$0")/../.." && pwd)
temporary=$(mktemp -d -t vali-pci-publish-XXXXXX)
trap 'rm -rf "$temporary"' EXIT
flags=(-std=c11 -fms-extensions -DKERNELAPI= -DKERNELABI= '-DSERVICEAPI=static inline' -DSERVICEABI=
       -D__time64_t=int64_t -DNDEBUG -DVALI -Wno-macro-redefined
       -ffunction-sections -fdata-sections -Wl,--gc-sections
       -fsanitize=address,undefined -g)
for include in librt/libfdt/include kernel/include boot/include librt/libc/include librt/libos/include \
               librt/libddk/system/include librt/libds/include librt/libgracht/include \
               librt/libacpi/source/include services/deviced services/deviced/include; do
    flags+=(-I "$root/$include")
done
clang "${flags[@]}" "$root/testing/firmware/pci_host_test.c" -o "$temporary/publish"
"$temporary/publish" --publication-only

if [[ $mutation_check == 1 ]]; then
    python3 - "$root" "$temporary" <<'PYTHON'
from pathlib import Path
import sys

root = Path(sys.argv[1])
output = Path(sys.argv[2])
# The message interrupt controllers of the functions, step 5 of the
# publication (__PciPublishResolveController and
# __PciResolveFunctionControllers).
mutations = (
    ("functions-not-resolved",
     "    status = __PciResolveFunctionControllers(device);\n    if (status == OS_ENOENT) {",
     "    status = OS_EOK;\n    if (status == OS_ENOENT) {"),
    ("pending-function-not-retried",
     "    status = __PciResolveFunctionControllers(device);\n    if (status == OS_ENOENT) {",
     "    status = __PciResolveFunctionControllers(device);\n    if (0) {"),
    ("functions-resolved-without-msi",
     "    if (!PciIsMsiAvailable()) {\n        return 1;\n    }\n", ""),
    ("function-failure-ignored",
     "    if (status != OS_EOK) {\n        ERROR(\"__PciPublishResolveController: function interrupt controllers failed",
     "    if (0) {\n        ERROR(\"__PciPublishResolveController: function interrupt controllers failed"),
    ("bridges-resolved",
     "if (PciDeviceAllowsDriverBinding(child) && child->InterruptControllerId == UUID_INVALID) {",
     "if (child->InterruptControllerId == UUID_INVALID) {"),
    ("resolved-function-asked-again",
     "if (PciDeviceAllowsDriverBinding(child) && child->InterruptControllerId == UUID_INVALID) {",
     "if (PciDeviceAllowsDriverBinding(child)) {"),
    ("children-not-walked",
     "        status = __PciResolveFunctionControllers(child);\n        if (status != OS_EOK) {\n"
     "            return status;\n        }\n", ""),
    ("function-failure-not-returned",
     "            status = PciDeviceResolveInterruptController(child);\n            if (status != OS_EOK) {\n"
     "                return status;\n            }\n",
     "            status = PciDeviceResolveInterruptController(child);\n"),
    # The locks around the preparation of shared hardware
    # (__PciPrepareAttachment): the DMA lock, then the PCI critical section.
    ("admission-inside-pci-section",
     "    status = DmDmaBeginHostStart(device->DeviceId);\n    if (status != OS_EOK) {\n",
     "    PciCriticalSectionEnter();\n    status = DmDmaBeginHostStart(device->DeviceId);\n"
     "    PciCriticalSectionLeave();\n    if (status != OS_EOK) {\n"),
    ("failed-preparation-keeps-admission",
     "    DmDmaEndHostStart();\n",
     "    if (result->Outcome == DmStartupComplete) {\n        DmDmaEndHostStart();\n    }\n"),
    ("admission-ended-inside-pci-section",
     "    PciCriticalSectionLeave();\n    DmDmaEndHostStart();\n",
     "    DmDmaEndHostStart();\n    PciCriticalSectionLeave();\n"),
    ("handler-without-preparation-admitted",
     "    if (device->Attachment != NULL && device->Handler->PrepareHardware != NULL) {\n",
     "    if (device->Attachment != NULL && device->Handler->PrepareHardware == NULL &&\n"
     "        DmDmaBeginHostStart(device->DeviceId) == OS_EOK) {\n        DmDmaEndHostStart();\n    }\n"
     "    if (device->Attachment != NULL && device->Handler->PrepareHardware != NULL) {\n"),
    ("refused-admission-ignored",
     "    if (status != OS_EOK) {\n        WARNING(\"__PciPrepareAttachment",
     "    if (0) {\n        WARNING(\"__PciPrepareAttachment"),
    ("admission-of-the-host-root",
     "    status = DmDmaBeginHostStart(device->DeviceId);",
     "    status = DmDmaBeginHostStart(device->Host->RootDevice->DeviceId);"),
    ("preparation-outside-pci-section",
     "    PciCriticalSectionEnter();\n    device->Handler->PrepareHardware(device->Attachment, result);\n"
     "    PciCriticalSectionLeave();\n",
     "    device->Handler->PrepareHardware(device->Attachment, result);\n"),
    # The ACPI nodes of the functions (__PublicationAcpiNodes).
    ("node-not-found", "    PciAcpiNodeFind(pciDevice);\n", ""),
    ("node-found-with-lock", "    PciAcpiNodeFind(pciDevice);\n",
     "    PciCriticalSectionEnter();\n    PciAcpiNodeFind(pciDevice);\n    PciCriticalSectionLeave();\n"),
    ("node-found-after-registration", "    if (status != OS_EOK) {\n        ERROR(\"__PublishPciDevice: DmPublicationAdd failed",
     "    PciAcpiNodeFind(pciDevice);\n    if (status != OS_EOK) {\n        ERROR(\"__PublishPciDevice: DmPublicationAdd failed"),
    # The power step (__PublicationPowerStep).
    ("not-switched-on", "    return PciPowerOn(pciDevice);", "    return OS_EOK;"),
    ("bridge-switched-on", "if (!PciDeviceAllowsDriverBinding(pciDevice) || !__HasMatchingDriver(device)) {", "if (!__HasMatchingDriver(device)) {"),
    ("switched-on-without-driver", "if (!PciDeviceAllowsDriverBinding(pciDevice) || !__HasMatchingDriver(device)) {",
     "if (!PciDeviceAllowsDriverBinding(pciDevice)) {"),
    ("class-not-compared", "        .Class = device->Base.Class,\n", ""),
    ("bound-after-power-failure", "    allowBinding = status == OS_EOK && PciDeviceAllowsDriverBinding(pciDevice);",
     "    allowBinding = PciDeviceAllowsDriverBinding(pciDevice);"),
    ("host-goes-on-after-lost-registers", "    if (status != OS_EOK && pciDevice->Host->Status.State == PciHostConfigurationUnknown) {",
     "    if (0) {"),
    ("switched-on-before-node", "    PciAcpiNodeFind(pciDevice);\n\n    // Keep the I/O", "    (void)__SwitchOnForDriver(pciDevice, device);\n    PciAcpiNodeFind(pciDevice);\n\n    // Keep the I/O"),
    ("nodes-not-removed", "    status = __PciRemoveAcpiNodes(device);\n", "    status = OS_EOK;\n"),
    ("nodes-in-use-ignored", "    status = __PciRemoveAcpiNodes(device);\n    if (status != OS_EOK) {",
     "    status = __PciRemoveAcpiNodes(device);\n    if (0) {"),
    ("nodes-of-children-kept", "        status = __PciRemoveAcpiNodes(element->value);", "        status = OS_EOK;"),
    ("node-failure-of-child-ignored",
     "        status = __PciRemoveAcpiNodes(element->value);\n        if (status != OS_EOK) {",
     "        status = __PciRemoveAcpiNodes(element->value);\n        if (0) {"),
)
# A BAR without an address (__PublicationUnplacedBars), in publish.c, device.c
# and bar-assignment.c.
publish, device, assignment = "PCI_PUBLISH_SOURCE", "PCI_DEVICE_SOURCE", "PCI_ASSIGNMENT_SOURCE"
files = {publish: "publish.c", device: "device.c", assignment: "bar-assignment.c"}
unplaced = (
    ("handler-attached-without-address", publish,
     "result.Outcome == DmStartupRetry && PciFunctionHasUnplacedBar(device->Resources.Bars, 0)", "0"),
    ("memory-decoding-allowed", device,
     "    if ((request->Flags & DEVICEMANAGER_IOCTL_MMIO_ENABLE) &&\n", "    if (0 &&\n"),
    ("io-decoding-allowed", device,
     "    if ((request->Flags & DEVICEMANAGER_IOCTL_IO_ENABLE) &&\n", "    if (0 &&\n"),
    ("stop-refused-without-address", device,
     "if (stage != DeviceStop || !PciFunctionHasUnplacedBar(device->Resources.Bars, 0)) {", "if (1) {"),
    ("msix-offered-without-address", device,
     "if (capabilities.MsixOffset != 0 && !PciFunctionHasUnplacedBar(device->Resources.Bars, 0)) {",
     "if (capabilities.MsixOffset != 0) {"),
    ("msix-reserved-without-address", device,
     "        if (interrupt->Strategy == INTERRUPT_STRATEGY_MSIX &&\n            PciFunctionHasUnplacedBar(device->Resources.Bars, 0)) {",
     "        if (0) {"),
    ("unplaced-bar-tried-again", assignment,
     "(bar->State == PciBarUnassigned || bar->State == PciBarOutsideWindow);\n}",
     "(bar->State == PciBarUnassigned || bar->State == PciBarOutsideWindow);\n}\n\n"
     "// Mutation: a pass starts over with every unplaced BAR.\n"
     "static void\n__StartOver(PciDevice_t* device)\n{\n    for (unsigned int i = 0; i < PCI_BAR_COUNT; i++) {\n"
     "        if (device->Resources.Bars[i].State == PciBarUnplaced) {\n"
     "            device->Resources.Bars[i].State = PciBarUnassigned;\n        }\n    }\n"
     "    foreach (element, &device->Children) {\n        __StartOver(element->value);\n    }\n}"),
)
# A host whose missing BARs are placed (__PublicationFilledHost).
filled = (
    ("filled-host-not-placed", assignment, "        if (host->FirmwareSetup->Placing == PciPlacingPossible) {", "        if (0) {"),
    ("kernel-refusal-ignored", publish, "        PciRefuseUnregisteredBars(pciDevice, device->IoSpaces);\n", ""),
    ("kernel-refusal-of-kept-bar", assignment, "entry->Verdict != PciSetupPlaced || ioSpaces", "entry->Verdict == PciSetupRefused || ioSpaces"),
    ("registered-bar-refused", assignment, " || ioSpaces[i].Type != DeviceIoInvalid) {", ") {"),
    ("kernel-refusal-state-kept", assignment, "        device->Resources.Bars[i].State = PciBarConflict;\n", ""),
    ("kernel-refusal-reason", assignment, "        entry->Failure = PciPlacementNotRegistered;\n", ""),
    ("fixed-host-refused-at-publication", assignment, "        if (isRefused[io]) {", "        if (1) {"),
    ("placed-on-every-pass", assignment, "    if (PciFirmwareSetupRecord(root)) {", "    if (PciFirmwareSetupRecord(root) || host->FirmwareSetup != NULL) {"),
)
names = []
for name, macro, before, after in tuple((n, publish, b, a) for n, b, a in mutations) + unplaced + filled:
    source = (root / "services/deviced/bus/pci" / files[macro]).read_text()
    if source.count(before) != 1:
        raise SystemExit(f"mutation anchor missing: {name}")
    source = source.replace(before, after)
    if name == "unplaced-bar-tried-again":
        source = source.replace("    return __AssignDeviceBars(root);\n", "    __StartOver(root);\n    return __AssignDeviceBars(root);\n")
    (output / f"{name}.c").write_text(source)
    names.append(f"{name} {macro}")
(output / "names").write_text("\n".join(names) + "\n")
PYTHON
    while read -r mutation macro; do
        clang "${flags[@]}" -I "$root/services/deviced/bus/pci" "-D$macro=\"$temporary/$mutation.c\"" \
            "$root/testing/firmware/pci_host_test.c" -o "$temporary/$mutation"
        if "$temporary/$mutation" --publication-only > "$temporary/$mutation.log" 2>&1; then
            echo "Mutation survived: $mutation" >&2
            exit 1
        fi
        # A CHECK failure proves the assertion rejected the mutant. A crash or
        # sanitizer setup failure alone does not count as a passing mutation check.
        if ! grep -Eq '^line [0-9]+:' "$temporary/$mutation.log"; then
            cat "$temporary/$mutation.log" >&2
            echo "Mutation did not reach a test assertion: $mutation" >&2
            exit 1
        fi
        echo "Mutation rejected: $mutation"
    done < "$temporary/names"
fi
