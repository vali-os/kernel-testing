#!/usr/bin/env bash
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
temporary=$(mktemp -d -t vali-genet-XXXXXX)
trap 'rm -rf "$temporary"' EXIT
for protocol in contracts/netadapter contracts/driver device file process contracts/filesystem contracts/usbhost; do
    python3 "$root/librt/libgracht/generator/parser.py" --service "$root/protocols/$protocol.gr" \
        --out "$temporary" --lang-c --client --server >/dev/null
done
flags=(-std=c11 -fms-extensions -DVALI -DMOLLENOS -D_POSIX_C_SOURCE=200809L
       '-DSERVICEAPI=static inline' -DSERVICEABI= -Wall -Wextra -Werror
       -Wno-unused-function -Wno-unused-parameter -Wno-sign-compare -Wno-ignored-attributes
       -ffunction-sections -fdata-sections -fsanitize=address,undefined -g)
for include in testing/netadapter/include testing/include librt/libos/include librt/libgracht/include \
               librt/libddk/system/include librt/libddk/eth/include librt/libds/include librt/libusb/include; do
    flags+=(-I "$root/$include")
done
if [[ ${ETHERNET_DIAGNOSTICS:-0} == 1 ]]; then
    flags+=(-DVALI_ETHERNET_DIAGNOSTICS=1)
fi
flags+=(-isystem "$temporary" -idirafter "$root/librt/libc/include")
clang "${flags[@]}" "$root/testing/ethernet/phy_test.c" "$root/testing/ethernet/logging.c" \
    "$root/librt/libddk/eth/mdio.c" "$root/librt/libddk/eth/phy.c" \
    "$root/librt/libddk/eth/phy-broadcom.c" -Wl,--gc-sections -o "$temporary/phy"
"$temporary/phy"
clang "${flags[@]}" "$root/testing/ethernet/genet_test.c" "$root/testing/ethernet/logging.c" \
    "$root/librt/libddk/eth/mdio.c" "$root/modules/eth/genet/mdio.c" \
    "$root/modules/eth/genet/wrapper.c" "$root/modules/eth/genet/mac.c" \
    "$root/modules/eth/genet/link.c" "$root/modules/eth/genet/queues.c" \
    "$root/modules/eth/genet/transfer.c" "$root/modules/eth/genet/registers.c" \
    "$root/modules/eth/genet/diagnostics.c" "$root/modules/eth/genet/thresholds.c" \
    -Wl,--gc-sections -o "$temporary/genet"
"$temporary/genet"
# The interrupt module reads the real I/O set and descriptor headers, which
# the shared include path replaces with stubs. Its calls into the C library are
# wrapped, so the test controls the event descriptor. The service code is
# built in too, because it is what empties the rings after an interrupt.
clang -I "$root/testing/ethernet/include" "${flags[@]}" "$root/testing/ethernet/interrupt_test.c" \
    "$root/testing/ethernet/logging.c" "$root/modules/eth/genet/interrupt.c" \
    "$root/modules/eth/genet/process.c" \
    -Wl,--gc-sections -Wl,--wrap=ioctl -Wl,--wrap=close -Wl,--wrap=read -o "$temporary/interrupt"
"$temporary/interrupt"
clang "${flags[@]}" "$root/testing/ethernet/session_test.c" "$root/testing/ethernet/logging.c" \
    "$root/librt/libddk/eth/netadapter.c" "$root/librt/libddk/eth/session.c" \
    "$root/librt/libddk/eth/pools.c" "$root/librt/libddk/eth/requests.c" \
    "$root/librt/libddk/eth/events.c" "$root/librt/libds/list.c" \
    -Wl,--gc-sections -Wl,--wrap=calloc -Wl,--wrap=free -o "$temporary/session"
"$temporary/session"
clang "${flags[@]}" "$root/testing/ethernet/lifecycle_test.c" \
    "$root/modules/eth/genet/controller.c" "$root/librt/libddk/eth/firmware-reset.c" \
    "$root/testing/ethernet/reset_fake.c" \
    -Wl,--gc-sections -o "$temporary/lifecycle"
"$temporary/lifecycle"
# main.c and service.c run against stubs for the controller, the adapter, the
# scheduler and the time helpers. calloc is wrapped, so the test controls
# allocation.
clang -I "$root/testing/ethernet/include" "${flags[@]}" "$root/testing/ethernet/main_test.c" \
    "$root/testing/ethernet/logging.c" "$root/modules/eth/genet/main.c" \
    "$root/modules/eth/genet/process.c" \
    -Wl,--gc-sections -Wl,--wrap=calloc -o "$temporary/main"
"$temporary/main"
clang "${flags[@]}" -I "$root/services/netd" \
    "$root/testing/ethernet/hardware_test.c" "$root/testing/ethernet/logging.c" \
    -Wl,--gc-sections -o "$temporary/hardware"
"$temporary/hardware"
