#!/usr/bin/env bash
# Host tests for the RP1 GEM Ethernet driver (modules/eth/rp1-gem).
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
temporary=$(mktemp -d -t vali-rp1-gem-XXXXXX)
trap 'rm -rf "$temporary"' EXIT
for protocol in contracts/netadapter contracts/driver device; do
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
driver="$root/modules/eth/rp1-gem"
clang "${flags[@]}" "$root/testing/ethernet/rp1_gem_test.c" "$root/testing/ethernet/logging.c" \
    "$root/librt/libddk/eth/mdio.c" "$driver/axi.c" "$driver/controller.c" "$driver/diagnostics.c" "$driver/link.c" \
    "$driver/mac.c" "$driver/mdio.c" "$driver/process.c" "$driver/queues.c" "$driver/transfer.c" \
    "$root/librt/libddk/eth/firmware-reset.c" "$root/testing/ethernet/reset_fake.c" \
    -Wl,--gc-sections -o "$temporary/rp1-gem"
"$temporary/rp1-gem"
# The interrupt code reads the real I/O set and descriptor headers, which the
# shared include path replaces with stubs. Its calls into the C library are
# wrapped, so the test controls the event descriptor. The service code is
# built in too, because it is what empties the rings after an interrupt.
clang -I "$root/testing/ethernet/include" "${flags[@]}" "$root/testing/ethernet/rp1_gem_interrupt_test.c" \
    "$root/testing/ethernet/logging.c" "$driver/interrupt.c" "$driver/process.c" "$driver/diagnostics.c" \
    -Wl,--gc-sections -Wl,--wrap=ioctl -Wl,--wrap=close -Wl,--wrap=read -o "$temporary/rp1-gem-interrupt"
"$temporary/rp1-gem-interrupt"
