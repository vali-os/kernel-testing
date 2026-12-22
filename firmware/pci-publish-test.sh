#!/usr/bin/env bash
# Host test of the publication of a PCI host in deviced (bus/pci/publish.c),
# with pci_host_test.c in its --publication-only mode. firmware/test.sh runs
# the whole of pci_host_test.c. With --mutation-check, each mutation below is
# applied to a private copy of publish.c, and the test must stop at a CHECK
# for every one of them. The working tree is never changed.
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
               librt/libddk/include librt/libds/include librt/libgracht/include \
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
source = (root / "services/deviced/bus/pci/publish.c").read_text()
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
)
for name, before, after in mutations:
    if source.count(before) != 1:
        raise SystemExit(f"mutation anchor missing: {name}")
    (output / f"{name}.c").write_text(source.replace(before, after))
(output / "names").write_text("\n".join(name for name, _, _ in mutations) + "\n")
PYTHON
    while read -r mutation; do
        clang "${flags[@]}" "-DPCI_PUBLISH_SOURCE=\"$temporary/$mutation.c\"" \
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
