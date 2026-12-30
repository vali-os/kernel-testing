#!/usr/bin/env bash
# Host test of the power step of a PCI function in deviced (bus/pci/power.c, and
# PciRestoreBars in bus/pci/bar-assignment.c). With --mutation-check, each mutation below
# is applied to a private copy of one of the two, and the test must stop at a CHECK for
# every one of them.
set -euo pipefail
mutation_check=0
if [[ ${1:-} == --mutation-check && $# == 1 ]]; then
    mutation_check=1
elif [[ $# != 0 ]]; then
    echo "Usage: $0 [--mutation-check]" >&2
    exit 2
fi
root=$(cd "$(dirname "$0")/../.." && pwd)
temporary=$(mktemp -d -t vali-pci-power-XXXXXX)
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
# The sources must build on their own.
for source in power bar-assignment; do
    clang "${flags[@]}" -Wall -Werror -c "$root/services/deviced/bus/pci/$source.c" -o "$temporary/$source.o"
done
clang "${flags[@]}" "$root/testing/firmware/pci_power_test.c" -o "$temporary/test"
"$temporary/test"

if [[ $mutation_check == 0 ]]; then
    exit 0
fi

python3 - "$root" "$temporary" <<'PYTHON'
from pathlib import Path
import sys

root = Path(sys.argv[1])
output = Path(sys.argv[2])
power, bars = "PCI_POWER_SOURCE", "PCI_ASSIGNMENT_SOURCE"
sources = {power: (root / "services/deviced/bus/pci/power.c").read_text(),
           bars: (root / "services/deviced/bus/pci/bar-assignment.c").read_text()}
mutations = (
    ("other-capability", power, "device->Function, PCI_CAPABILITY_ID_POWER)", "device->Function, PCI_CAPABILITY_ID_MSI)"),
    ("d0-switched-on", power, "    if (oldState == 0) {\n        return OS_EOK;\n    }\n", ""),
    ("method-skipped", power, "    method = __RunMethod(device);", "    method = __PowerMethodMissing;"),
    ("method-with-lock", power, "    status = PciAcpiNodePowerOn(device);",
     "    PciCriticalSectionEnter();\n    status = PciAcpiNodePowerOn(device);\n    PciCriticalSectionLeave();"),
    ("missing-method-warned", power, "    if (status == OS_ENOENT) {", "    if (0) {"),
    ("failed-method-ends-step", power, "    method = __RunMethod(device);\n",
     "    method = __RunMethod(device);\n    if (method == __PowerMethodFailed) {\n        return OS_EDEVFAULT;\n    }\n"),
    ("state-not-read-after-method", power, "    method = __RunMethod(device);\n    power = __ReadPower(device, offset);\n",
     "    method = __RunMethod(device);\n"),
    ("dead-function-written", power, "power != __NO_ANSWER && ", ""),
    ("state-kept-in-write", power, "PCI_POWER_CONTROL_OFFSET : 0;", "PCI_POWER_CONTROL_OFFSET + 1 : 0;"),
    ("wake-events-kept", power, "device->Function, offset, 0);", "device->Function, offset, 0x0100);"),
    ("wake-status-cleared-value", power, "device->Function, offset, 0);", "device->Function, offset, 0x8000);"),
    ("no-wait", power, "    status = usched_job_sleep_us(__POWER_ON_DELAY_US);", "    status = 0;"),
    ("short-wait", power, "(10U * 1000U)", "(200U)"),
    ("failed-wait-ignored", power, "    if (status != 0) {\n        ERROR(\"PciPowerOn: the wait", "    if (0) {\n        ERROR(\"PciPowerOn: the wait"),
    ("wait-with-lock", power, "offset, 0);\n    PciCriticalSectionLeave();\n\n    // The function must not be accessed before the time is over.\n    status = usched_job_sleep_us(__POWER_ON_DELAY_US);",
     "offset, 0);\n\n    status = usched_job_sleep_us(__POWER_ON_DELAY_US);\n    PciCriticalSectionLeave();"),
    ("state-not-read-after-write", power, "        written = \"was written\";\n        power = __ReadPower(device, offset);",
     "        written = \"was written\";\n        power = 0;"),
    ("wrong-state-accepted", power, "    if ((power & PCI_POWER_STATE_MASK) != 0) {\n        ERROR", "    if (0) {\n        ERROR"),
    ("bars-not-written", power, "    status = PciRestoreBars(device, &restored);", "    status = OS_EOK;\n    restored = 0x2D;"),
    ("bar-failure-ignored", power, "    if (status != OS_EOK) {\n        ERROR(\"PCI %u:%u:%u.%u gets no driver", "    if (0) {\n        ERROR(\"PCI %u:%u:%u.%u gets no driver"),
    ("line-is-a-trace", power, "    DEBUG(\"PCI %u", "    NOTICE(\"PCI %u"),
    ("refused-bar-written", bars, "bar->State == PciBarAssigned || bar->State == PciBarConflict ||\n",
     "bar->State == PciBarAssigned || bar->State == PciBarConflict || bar->State == PciBarUnplaced ||\n"),
    ("missing-bar-written", bars, "bar->State == PciBarAssigned || bar->State == PciBarConflict ||\n",
     "bar->State == PciBarAssigned || bar->State == PciBarConflict || bar->State == PciBarUnassigned ||\n"),
    ("bar-in-conflict-lost", bars, "(bar->State == PciBarAssigned || bar->State == PciBarConflict ||\n", "(bar->State == PciBarAssigned ||\n"),
    ("bar-outside-window-lost", bars, "bar->State == PciBarConflict ||\n        bar->State == PciBarOutsideWindow);", "bar->State == PciBarConflict);"),
    ("restore-without-lock", bars, "        PciCriticalSectionEnter();\n        // Logs its own failure.\n        status = __WriteBar(device, i, &description);\n        PciCriticalSectionLeave();",
     "        status = __WriteBar(device, i, &description);"),
    ("restore-goes-on-after-failure", bars, "        PciCriticalSectionLeave();\n        if (status != OS_EOK) {\n            return status;\n        }\n        written |=",
     "        PciCriticalSectionLeave();\n        written |="),
    ("written-while-decoding", bars, "    disabled = command & ~(PCI_COMMAND_MMIO | PCI_COMMAND_PORTIO | PCI_COMMAND_BUSMASTER);", "    disabled = command;"),
)
names = []
for name, macro, before, after in mutations:
    if sources[macro].count(before) != 1:
        raise SystemExit(f"mutation anchor found {sources[macro].count(before)} times: {name}")
    (output / f"{name}.c").write_text(sources[macro].replace(before, after))
    names.append(f"{name} {macro}")
(output / "names").write_text("\n".join(names) + "\n")
PYTHON
while read -r mutation macro; do
    clang "${flags[@]}" -I "$root/services/deviced/bus/pci" "-D$macro=\"$temporary/$mutation.c\"" \
        "$root/testing/firmware/pci_power_test.c" -o "$temporary/$mutation"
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
