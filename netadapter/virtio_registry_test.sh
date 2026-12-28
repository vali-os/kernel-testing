#!/usr/bin/env bash
# Host test of the module side of the Virtio network driver: main.c and
# interrupt.c of modules/virtio/net. With --mutation-check, every listed change
# to those files must make the test fail the check of its rule.
set -euo pipefail
if [[ $# -gt 1 || ( $# == 1 && ${1:-} != --mutation-check ) ]]; then
    echo "Usage: $0 [--mutation-check]" >&2
    exit 2
fi

root=$(cd "$(dirname "$0")/../.." && pwd)
directory=$(mktemp -d)
trap 'rm -rf "$directory"' EXIT

for protocol in contracts/netadapter contracts/driver device; do
    python3 "$root/librt/libgracht/generator/parser.py" \
        --service "$root/protocols/$protocol.gr" \
        --out "$directory" --lang-c --client --server
done

# testing/ethernet/include has the production headers of the I/O set and of the
# descriptors, which the shared include path replaces with stubs.
includes=(testing/ethernet/include testing/netadapter/include testing/include
          librt/libos/include librt/libgracht/include
          librt/libddk/include librt/libds/include)
flags=()
for include in "${includes[@]}"; do
    flags+=("-I$root/$include")
done

# Builds the test with the modules under $1 and runs it. Its calls into the C
# library are wrapped, so the test controls the event descriptor.
build_and_run() {
    "${CC:-clang}" -std=c11 -D_POSIX_C_SOURCE=200809L -DVALI -DMOLLENOS -DTESTING \
        '-DSERVICEAPI=static inline' -DSERVICEABI= -fms-extensions \
        -Wall -Wextra -Werror -Wno-unused-function -Wno-unused-parameter \
        -Wno-sign-compare -ffunction-sections -fdata-sections -fsanitize=address,undefined -g \
        "-I$1/modules/virtio/net" "-I$1/modules/virtio/common/include" \
        "${flags[@]}" -isystem "$directory" -idirafter "$root/librt/libc/include" \
        "$root/testing/netadapter/virtio_registry_test.c" "$1/modules/virtio/net/interrupt.c" \
        "$root/librt/libds/list.c" \
        -Wl,--gc-sections -Wl,--wrap=ioctl -Wl,--wrap=read -Wl,--wrap=close -o "$directory/test" || return 3
    "$directory/test"
}

build_and_run "$root"
if [[ "${1:-}" != --mutation-check ]]; then
    exit 0
fi

# Each mutation is: name, file of the driver, exact text in it, new text, and a
# part of the check that must fail.
mutations=(
    "event of a device that is gone is used"
    "main.c"
    "        if (device->EventDescriptor >= 0 && device->EventDescriptor == descriptor) {"
    "        if (device->EventDescriptor >= 0) {"
    "__Signal(descriptor, NULL, 0) == OS_ENOENT"
    "event without a descriptor finds a device"
    "main.c"
    "device->EventDescriptor >= 0 && device->EventDescriptor == descriptor"
    "device->EventDescriptor == descriptor"
    "descriptor >= 0 && g_descriptors[descriptor].Open"
    "event names the device by its address"
    "interrupt.c"
    "            .data.iod = device->EventDescriptor,
            .events = IOSETSYN
        }
    );
    if (status) {"
    "            .data.context = device,
            .events = IOSETSYN
        }
    );
    if (status) {"
    "event->data.iod == descriptor"
    "work for a device without an adapter"
    "main.c"
    "    if (EthernetFindDevice(device->BusDevice->Base.Id) != &device->Adapter) {"
    "    if (0) {"
    "test->Published"
    "device that failed is not reported"
    "main.c"
    "    if (state & (VIRTIO_STATUS_DEVICE_NEEDS_RESET | VIRTIO_STATUS_FAILED)) {"
    "    if (0) {"
    "g_test[1].Faults == 1"
    "device registered twice"
    "main.c"
    "    if (list_find(&g_devices, (void*)(uintptr_t)deviceId) != NULL) {"
    "    if (0) {"
    "test->Device == NULL"
    "failed setup is not torn down"
    "main.c"
    "    ERROR(\"virtio-net initialization failed: %u\", status);
    status = VirtioNetDeviceDestroy(device);"
    "    ERROR(\"virtio-net initialization failed: %u\", status);"
    "g_test[3].Teardowns == 1"
    "device lost after a failed teardown"
    "main.c"
    "    status = VirtioNetDeviceDestroy(device);
    if (status == OS_EOK) {
        __ReleaseDevice(device);
    }"
    "    status = VirtioNetDeviceDestroy(device);
    list_remove(&g_devices, &device->Header);"
    "list_count(&g_devices) == 3"
    "unload leaves a device that did not stop on the bus"
    "main.c"
    "        status = VirtioPciTransportDisable(&device->Transport);"
    "        status = OS_EOK;"
    "g_test[i].Disables == (i == 2 || i == 4)"
    "descriptor closed while the interrupt remains"
    "interrupt.c"
    "    status = DeviceInterruptDestroy(&device->Interrupt);
    if (status != OS_EOK) {"
    "    status = DeviceInterruptDestroy(&device->Interrupt);
    if (0) {"
    "g_descriptors[descriptor].Open && g_descriptors[descriptor].Watched"
)

for ((i = 0; i < ${#mutations[@]}; i += 5)); do
    name=${mutations[i]}
    mutant="$directory/mutant"
    rm -rf "$mutant"
    mkdir -p "$mutant/modules/virtio" "$mutant/modules/eth"
    cp -r "$root/modules/virtio/net" "$root/modules/virtio/common" "$mutant/modules/virtio/"
    cp -r "$root/modules/eth/common" "$mutant/modules/eth/"
    MUTANT_FILE="$mutant/modules/virtio/net/${mutations[i + 1]}" BEFORE="${mutations[i + 2]}" AFTER="${mutations[i + 3]}" \
        python3 -c '
import os
path = os.environ["MUTANT_FILE"]
text = open(path).read()
assert text.count(os.environ["BEFORE"]) == 1, os.environ["BEFORE"]
open(path, "w").write(text.replace(os.environ["BEFORE"], os.environ["AFTER"]))
'
    if build_and_run "$mutant" > "$directory/output" 2>&1; then
        echo "Mutation survived: $name" >&2
        exit 1
    fi

    # The failing check must be the one of the rule. A build error or a
    # sanitizer report alone is not evidence.
    failed=$(grep "^virtio_registry_test:" "$directory/output" || true)
    if [[ "$failed" != *"${mutations[i + 4]}"* ]]; then
        echo "Mutation did not fail its check: $name" >&2
        cat "$directory/output" >&2
        exit 1
    fi
    echo "Rejected $name mutation ($failed)"
done
