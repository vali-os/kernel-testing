#!/usr/bin/env bash
# Host test of the ACPI node of a PCI function in deviced (bus/pci/acpi-node.c).
# With --mutation-check, each mutation below is applied to a private copy of the
# source, and the test must stop at a CHECK for every one of them.
set -euo pipefail
mutation_check=0
if [[ ${1:-} == --mutation-check && $# == 1 ]]; then
    mutation_check=1
elif [[ $# != 0 ]]; then
    echo "Usage: $0 [--mutation-check]" >&2
    exit 2
fi
root=$(cd "$(dirname "$0")/../.." && pwd)
temporary=$(mktemp -d -t vali-pci-acpi-node-XXXXXX)
trap 'rm -rf "$temporary"' EXIT
flags=(-std=c11 -fms-extensions -DKERNELAPI= -DKERNELABI= '-DSERVICEAPI=static inline' -DSERVICEABI=
       -D__time64_t=int64_t -DNDEBUG -DVALI -Wno-macro-redefined -Wno-unused-command-line-argument
       -ffunction-sections -fdata-sections -Wl,--gc-sections
       -fsanitize=address,undefined -g)
for include in services/deviced services/deviced/include \
               librt/libfdt/include kernel/include boot/include librt/libc/include librt/libos/include \
               librt/libddk/system/include librt/libds/include librt/libgracht/include \
               librt/libacpi/source/include; do
    flags+=(-I "$root/$include")
done
# The source must build on its own, for a build with ACPI and for one without.
for acpi in "" -D__OSCONFIG_ACPI_SUPPORT; do
    for source in acpi-node acpi-query interrupts; do
        clang "${flags[@]}" $acpi -Wall -Werror -c "$root/services/deviced/bus/pci/$source.c" -o "$temporary/$source.o"
    done
done
flags+=(-D__OSCONFIG_ACPI_SUPPORT)
clang "${flags[@]}" "$root/testing/firmware/pci_acpi_node_test.c" -o "$temporary/test"
"$temporary/test"

if [[ $mutation_check == 0 ]]; then
    exit 0
fi

python3 - "$root" "$temporary" <<'PYTHON'
from pathlib import Path
import sys

root = Path(sys.argv[1])
output = Path(sys.argv[2])
source = (root / "services/deviced/bus/pci/acpi-node.c").read_text()
mutations = (
    ("looked-up-again", "device->AcpiNode != NULL || device->Host", "device->Host"),
    ("host-without-root-asked", "device->Host->AcpiRootId == 0 || ", ""),
    ("bridge-asked", " || !PciDeviceAllowsDriverBinding(device)) {", ") {"),
    ("broken-path-asked", "    status = PciAcpiQuerySetFunction(device, &query);\n    if (status != OS_EOK) {",
     "    status = PciAcpiQuerySetFunction(device, &query);\n    if (0) {"),
    ("missing-node-warned", "    if (status == OS_ENOENT) {\n        return;\n    }\n", ""),
    ("failed-lookup-silent", "    if (status == OS_ENOENT) {", "    if (status != OS_EOK) {"),
    ("node-not-logged", "    NOTICE(\"PCI: %u:%u:%u.%u has the ACPI node %s\", device->Host->Identification.Segment,\n"
     "        device->Bus, device->Slot, device->Function, node->Path);\n", ""),
    ("prepare-not-recorded", "    device->AcpiNode->Stage = __PciAcpiNodePrepared;\n", ""),
    ("prepare-without-lock", "    DmDependencyLock();\n    device->AcpiNode->Stage = __PciAcpiNodePrepared;",
     "    device->AcpiNode->Stage = __PciAcpiNodePrepared;"),
    ("controller-stopped", "    if (node->Consumer.Controller != NULL) {", "    if (0) {"),
    ("stop-not-recorded", "    node->Stage = __PciAcpiNodeStopped;\n    DmDependencyUnlock();\n    return OS_EOK;",
     "    DmDependencyUnlock();\n    return OS_EOK;"),
    ("enable-unprepared", " && node->Stage == __PciAcpiNodeStopped) {", " && 0) {"),
    ("disable-needs-prepare", "request == OSIOCTLREQUEST_CONTROLLER_ENABLE && node->Stage", "node->Stage"),
    ("gpio-accepted", "        (body->Kinds & DEVICE_CONTROLLER_GPIO) != 0) {", "        0) {"),
    ("gpio-with-i2c-accepted", "(body->Kinds & DEVICE_CONTROLLER_GPIO) != 0", "body->Kinds == DEVICE_CONTROLLER_GPIO"),
    ("missing-buffer-read", "buffer != NULL && length == sizeof(struct DeviceControllerRequest)", "buffer != NULL"),
    ("records-not-collected", "    DmControllerCollect();\n", ""),
    ("release-with-lock", "    DmControllerCollect();\n    DmDependencyUnlock();\n",
     "    DmControllerCollect();\n    if (status == OS_EOK && request == OSIOCTLREQUEST_CONTROLLER_ENABLE) {\n"
     "        __ReleaseWaiting(node);\n    }\n    DmDependencyUnlock();\n"),
    ("release-after-failure", "    if (status != OS_EOK) {\n        return status;\n    }\n\n    if (request ==",
     "    if (request =="),
    ("release-missing", "        __ReleaseWaiting(node);\n", ""),
    ("controller-not-on-screen", "        DEBUG(\"PCI %u:%u:%u.%u works as", "        NOTICE(\"PCI %u:%u:%u.%u works as"),
    ("release-after-disable", "    if (request == OSIOCTLREQUEST_CONTROLLER_ENABLE) {\n        // At debug", "    if (1) {\n        // At debug"),
    ("two-evaluations", "    if (node->Evaluation == __PciAcpiNodeEvaluationIdle) {", "    if (1) {"),
    ("evaluation-stays-marked", "    __EndEvaluation(node);\n    return status;", "    if (status == OS_EOK) {\n        __EndEvaluation(node);\n    }\n    return status;"),
    ("evaluation-with-lock", "    status = PciAcpiEvaluate(node->Handle, node->Path, buffer);",
     "    PciCriticalSectionEnter();\n    status = PciAcpiEvaluate(node->Handle, node->Path, buffer);\n    PciCriticalSectionLeave();"),
    ("evaluation-buffer-unchecked", "buffer == NULL || length != sizeof(struct DeviceAcpiEvaluateRequest)", "buffer == NULL"),
    ("power-on-without-node", "    if (device->AcpiNode == NULL) {\n        return OS_ENOENT;\n    }\n    return PciAcpiPowerOn(device->AcpiNode->Handle, device->AcpiNode->Path);",
     "    if (device->AcpiNode == NULL) {\n        return OS_EOK;\n    }\n    return PciAcpiPowerOn(device->AcpiNode->Handle, device->AcpiNode->Path);"),
    ("power-on-not-run", "    return PciAcpiPowerOn(device->AcpiNode->Handle, device->AcpiNode->Path);", "    return OS_EOK;"),
    ("lost-controller-kept", "    DmDependencyLock();\n    DmControllerEnd(&node->Consumer);\n    node->Stage", "    DmDependencyLock();\n    node->Stage"),
    ("lost-stays-prepared", "    DmControllerEnd(&node->Consumer);\n    node->Stage = __PciAcpiNodeStopped;\n", "    DmControllerEnd(&node->Consumer);\n"),
    ("removed-while-in-use", "    if (inUse) {", "    if (0) {"),
    ("removed-controller-kept", "    DmControllerEnd(&node->Consumer);\n    inUse", "    inUse"),
    ("removed-node-kept", "    device->AcpiNode = NULL;\n", ""),
    ("removed-node-not-freed", "    free(node);\n", ""),
)
names = []
for name, before, after in mutations:
    if source.count(before) != 1:
        raise SystemExit(f"mutation anchor found {source.count(before)} times: {name}")
    (output / f"{name}.c").write_text(source.replace(before, after))
    names.append(name)
(output / "names").write_text("\n".join(names) + "\n")
PYTHON
while read -r mutation; do
    clang "${flags[@]}" "-DPCI_ACPI_NODE_SOURCE=\"$temporary/$mutation.c\"" \
        "$root/testing/firmware/pci_acpi_node_test.c" -o "$temporary/$mutation"
    if "$temporary/$mutation" > "$temporary/$mutation.log" 2>&1; then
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
