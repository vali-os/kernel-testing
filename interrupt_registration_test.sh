#!/usr/bin/env bash
set -euo pipefail

root=$(cd "$(dirname "$0")/.." && pwd)
temporary=$(mktemp -d -t vali-interrupt-test-XXXXXX)
trap 'rm -rf "$temporary"' EXIT
flags=(-std=c11 -fms-extensions -DKERNELAPI= -DKERNELABI= -DSERVICEAPI= -DSERVICEABI=
    -D__time64_t=int64_t -DNDEBUG -Wno-macro-redefined
       -ffunction-sections -fdata-sections -Wl,--gc-sections
       -fsanitize=address,undefined -fno-sanitize-recover=all -g)
for include in kernel/include \
               kernel/interrupts/resources/include \
               kernel/interrupts/controller/include \
               kernel/interrupts/bus_handler/include \
               kernel/interrupts/core/include \
               kernel/interrupts/core \
               kernel/interrupts/controller \
               kernel/interrupts/group \
               boot/include librt/libc/include librt/libos/include \
               librt/libddk/system/include librt/libds/include librt/libgracht/include \
               librt/libacpi/source/include; do
    flags+=(-I "$root/$include")
done
"${CC:-clang}" "${flags[@]}" "$root/testing/interrupt_registration_test.c" \
    -o "$temporary/interrupt-registration"
ASAN_OPTIONS="${ASAN_OPTIONS:-}:detect_leaks=0" "$temporary/interrupt-registration"
# A 2048-entry table, where indices 256 and up need leaf allocations.
"${CC:-clang}" "${flags[@]}" -DINTERRUPT_TEST_TABLE_SIZE=2048 "$root/testing/interrupt_registration_test.c" \
    -o "$temporary/interrupt-registration-2048"
ASAN_OPTIONS="${ASAN_OPTIONS:-}:detect_leaks=0" "$temporary/interrupt-registration-2048"
# The generic AArch64 table since the index became the GIC ID: 40 leaves.
"${CC:-clang}" "${flags[@]}" -DINTERRUPT_TEST_TABLE_SIZE=10240 "$root/testing/interrupt_registration_test.c" \
    -o "$temporary/interrupt-registration-10240"
ASAN_OPTIONS="${ASAN_OPTIONS:-}:detect_leaks=0" "$temporary/interrupt-registration-10240"
"${CC:-clang}" "${flags[@]}" "$root/testing/deviceio_mapping_test.c" -o "$temporary/deviceio-mapping"
"$temporary/deviceio-mapping"
