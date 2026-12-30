#!/usr/bin/env bash
set -euo pipefail
mutation_check=0
if [[ ${1:-} == --mutation-check && $# == 1 ]]; then
    mutation_check=1
elif [[ $# != 0 ]]; then
    echo "Usage: $0 [--mutation-check]" >&2
    exit 2
fi
root=$(cd "$(dirname "$0")/../.." && pwd)
temporary=$(mktemp -d -t vali-pins-ctrl-XXXXXX)
trap 'rm -rf "$temporary"' EXIT

cat > "$temporary/synth.dts" <<'EOF'
/dts-v1/;
/ {
    #address-cells = <1>;
    #size-cells = <1>;
    pinctrl@1000 {
        compatible = "test,pinctrl";
        state_uart: state_uart {
            tx {
                pins = "gpio14";
                function = "uart0";
                bias-disable;
            };
            rx {
                pins = "gpio15";
                function = "uart0";
                bias-pull-up;
            };
        };
        state_conflict: state_conflict {
            pins = "gpio14";
            function = "gpio";
        };
        good_nofunc: good_nofunc {
            pins = "gpio10";
            bias-pull-down;
        };
        bad_prop: bad_prop {
            pins = "gpio1";
            drive-strength = <4>;
        };
        bad_group_prop: bad_group_prop {
            drive-strength = <4>;
            child {
                pins = "gpio1";
            };
        };
        bad_bias: bad_bias {
            pins = "gpio1";
            bias-pull-up;
            bias-pull-down;
        };
        bad_dup: bad_dup {
            pins = "gpio1", "gpio1";
        };
        bad_nested: bad_nested {
            child {
                pins = "gpio1";
                grandchild {
                    pins = "gpio2";
                };
            };
        };
        bad_empty: bad_empty {
        };
    };
};
EOF
dtc -q -I dts -O dtb -o "$temporary/synth.dtb" "$temporary/synth.dts"

flags=(-std=c11 -fms-extensions -DKERNELAPI= -DKERNELABI= '-DSERVICEAPI=static inline' -DSERVICEABI=
       -D__time64_t=int64_t -DNDEBUG -DVALI -Wno-macro-redefined
       -ffunction-sections -fdata-sections -Wl,--gc-sections -fsanitize=address,undefined -g)
includes=()
for include in kernel/include boot/include librt/libc/include librt/libos/include librt/libfdt/include \
               librt/libddk/system/include librt/libds/include librt/libgracht/include librt/libacpi/source/include \
               services/deviced services/deviced/include; do
    includes+=(-I "$root/$include")
done

build_and_run() {
    local inc_root="$1"
    local local_flags=("${flags[@]}")
    for include in kernel/include boot/include librt/libos/include librt/libfdt/include \
                   librt/libddk/system/include librt/libds/include librt/libgracht/include librt/libacpi/source/include; do
        local_flags+=(-I "$root/$include")
    done
    local_flags+=(-idirafter "$root/librt/libc/include")
    local_flags+=(-I "$inc_root/services/deviced" -I "$inc_root/services/deviced/include")
    clang "${local_flags[@]}" \
        "$inc_root/testing/firmware/pins_controller_test.c" \
        "$root/librt/libfdt/parser.c" \
        -o "$temporary/pins-ctrl"
    "$temporary/pins-ctrl" \
        "$root/boot/rpi/firmware/bcm2712-rpi-5-b.dtb" \
        "$root/boot/rpi/firmware/bcm2712-rpi-cm5-cm5io.dtb" \
        "$temporary/synth.dtb"
}

build_and_run "$root"

if [[ $mutation_check -eq 0 ]]; then
    exit 0
fi

python3 - "$root" "$temporary" <<'PY'
import os, pathlib, shutil, subprocess, sys
root = pathlib.Path(sys.argv[1])
temp = pathlib.Path(sys.argv[2])
mutations = [
    ("unsupported entry property accepted", "services/deviced/firmware/bindings/pins.c",
     "        if (!__IsSupportedEntryProperty(name)) {",
     "        if (0) {"),
    ("unsupported group property accepted", "services/deviced/firmware/bindings/pins.c",
     "        if (!__IsMetadataProperty(name)) {",
     "        if (0) {"),
    ("multiple bias properties accepted", "services/deviced/firmware/bindings/pins.c",
     "        if (bias != FdtPinBiasUnchanged) {",
     "        if (0) {"),
    ("duplicate pin name accepted", "services/deviced/firmware/bindings/pins.c",
     "            if (strcmp(walk->State->Pins[i].Pin, pinName) == 0) {",
     "            if (0) {"),
    ("nested pin subnode accepted", "services/deviced/firmware/bindings/pins.c",
     "    if (depth != walk->GroupDepth + 1) {",
     "    if (0) {"),
    ("empty pin state accepted", "services/deviced/firmware/bindings/pins.c",
     "    if (decoded.Count == 0) {",
     "    if (0) {"),
    ("leaf node accepted as pin controller", "services/deviced/firmware/bindings/controllers.c",
     "    if (!search.HasChild) {",
     "    if (0) {"),
    ("pin conflict check skipped", "services/deviced/dependency/controller/pins-owner.c",
     "    if (__HasPinConflict(controller, &decoded)) {",
     "    if (0) {"),
    ("partial apply rollback skipped", "services/deviced/dependency/controller/pins-owner.c",
     "            cleanup = __RestoreApplied(controller, state);",
     "            cleanup = OS_EOK;"),
    ("pins restored forward instead of reverse", "services/deviced/dependency/controller/pins-owner.c",
     "        const struct FdtPinSetting* setting = &state->State.Pins[state->AppliedCount - 1U];",
     "        const struct FdtPinSetting* setting = &state->State.Pins[0];"),
    ("second user reapplies pins", "services/deviced/dependency/controller/pins-owner.c",
     "    if (state != NULL && state->Users != 0) {",
     "    if (0) {"),
    ("ended controller hands out a pin token", "services/deviced/dependency/controller/pins-owner.c",
     "    if (!DmControllerIsWorking(controller)) {\n        return OS_ENOTCONNECTED;\n    }\n\n    if (dependency->Kind",
     "    if (0) {\n        return OS_ENOTCONNECTED;\n    }\n\n    if (dependency->Kind"),
    # Stage 3 of the deviced lock rework: the pin restore of a disable runs
    # without the dependency lock and counts as a call in flight.
    ("pin restore of a disable not counted", "services/deviced/dependency/controller/controller.c",
     "    status = DmControllerCallBegin(controller);\n    if (status != OS_EOK) {\n        return status;\n    }\n\n    DmDependencyUnlock();",
     "    DmDependencyUnlock();"),
    ("pin restore count not lowered on a failure path", "services/deviced/dependency/controller/controller.c",
     "    DmDependencyLock();\n    DmControllerCallEnd(controller);\n    return status;",
     "    DmDependencyLock();\n    if (status == OS_EOK) {\n        DmControllerCallEnd(controller);\n    }\n    return status;"),
    ("collect ignores the calls in flight", "services/deviced/dependency/controller/controller.c",
     "    return controller->State == DmControllerEnded && __ControllerUsers(controller) == 0 &&\n           controller->CallsInFlight == 0;",
     "    return controller->State == DmControllerEnded && __ControllerUsers(controller) == 0;"),
    ("pin restore with the dependency lock held", "services/deviced/dependency/controller/controller.c",
     "    DmDependencyUnlock();\n    usched_mtx_lock(&controller->OperationLock);\n    status = DmControllerPinsRestorePending(controller);\n    usched_mtx_unlock(&controller->OperationLock);\n    DmDependencyLock();",
     "    status = DmControllerPinsRestorePending(controller);"),
    ("pending pins not restored before the disable", "services/deviced/dependency/controller/controller.c",
     "    if ((kinds & DEVICE_CONTROLLER_PINS) && DmControllerPinsHasPending(controller)) {",
     "    if (0) {"),
    ("pin acquire without the operation lock", "services/deviced/dependency/controller/pins-owner.c",
     "    usched_mtx_lock(&controller->OperationLock);\n    status = __PinsAcquireLocked(controller, dependency, token);\n    usched_mtx_unlock(&controller->OperationLock);",
     "    status = __PinsAcquireLocked(controller, dependency, token);"),
]

flags = ["-std=c11", "-fms-extensions", "-DKERNELAPI=", "-DKERNELABI=",
         "-DSERVICEAPI=static inline", "-DSERVICEABI=", "-D__time64_t=int64_t",
         "-DNDEBUG", "-DVALI", "-Wno-macro-redefined", "-ffunction-sections",
         "-fdata-sections", "-Wl,--gc-sections", "-fsanitize=address,undefined", "-g"]
base_includes = []
for inc in ("kernel/include", "boot/include", "librt/libos/include",
            "librt/libfdt/include", "librt/libddk/system/include", "librt/libds/include",
            "librt/libgracht/include", "librt/libacpi/source/include"):
    base_includes += ["-I", str(root / inc)]
base_includes += ["-idirafter", str(root / "librt/libc/include")]

for name, rel, before, after in mutations:
    mroot = temp / "mutant"
    if mroot.exists():
        shutil.rmtree(mroot)
    shutil.copytree(root / "services/deviced", mroot / "services/deviced")
    target = mroot / rel
    text = target.read_text()
    assert text.count(before) == 1, name
    target.write_text(text.replace(before, after))
    # Point test file includes at mutated services/deviced copy.
    tfile = mroot / "pins_controller_test.c"
    ttext = (root / "testing/firmware/pins_controller_test.c").read_text()
    ttext = ttext.replace("../../services/deviced/", str(mroot / "services/deviced") + "/")
    tfile.write_text(ttext)
    bin_path = temp / "pins-ctrl-mut"
    subprocess.run(["clang"] + flags + base_includes +
                   ["-I", str(mroot / "services/deviced"),
                    "-I", str(mroot / "services/deviced/include"),
                    str(tfile), str(root / "librt/libfdt/parser.c"),
                    "-o", str(bin_path)], check=True)
    res = subprocess.run([str(bin_path),
                          str(root / "boot/rpi/firmware/bcm2712-rpi-5-b.dtb"),
                          str(root / "boot/rpi/firmware/bcm2712-rpi-cm5-cm5io.dtb"),
                          str(temp / "synth.dtb")], capture_output=True)
    if res.returncode != 1 or b"CHECK failed" not in res.stdout:
        raise AssertionError(f"Mutation did not fail CHECK: {name}: exit {res.returncode}\n"
                             f"{res.stdout.decode()[-400:]}\n{res.stderr.decode()[-400:]}")
    print("pins controller mutation rejected:", name, "|",
          res.stdout.decode().strip().splitlines()[-1], flush=True)
print("pins controller mutations rejected:", len(mutations), flush=True)
PY
