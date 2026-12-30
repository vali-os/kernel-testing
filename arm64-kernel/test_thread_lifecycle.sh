#!/usr/bin/env bash
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
temporary=$(mktemp -d -t vali-arm-thread_lifecycle-XXXXXX)
trap 'rm -rf "$temporary"' EXIT
compiler=${ARM64_CLANG:-/usr/local/valicc/bin/clang}
flags=(--target=aarch64-linux-gnu -fuse-ld=lld -nostdlib -static
       -ffreestanding -fno-builtin -fno-stack-protector -mno-outline-atomics
       -ffunction-sections -fdata-sections -Wl,--gc-sections -Wl,-e,_start
       -O2 -fms-extensions -DMOLLENOS -D_INTEGRAL_MAX_BITS=64
       -DLIBC_KERNEL -D__LIBDS_KERNEL__)
for include in librt/libfdt/include kernel/include boot/include librt/libc/include librt/libos/include \
               librt/libddk/system/include librt/libds/include librt/libgracht/include \
               librt/libacpi/source/include; do
    flags+=(-I "$root/$include")
done
while IFS= read -r flag; do
    [[ -n "$flag" ]] && flags+=("$flag")
done < <(python3 "$root/testing/arm64_modules.py" include-flags)
for test in thread_lifecycle thread_context thread_identifier cpu_finish signal_delivery; do
    "$compiler" "${flags[@]}" "$root/testing/arm64-kernel/${test}_test.c" \
        "$root/librt/libc/arch/aarch64/_setjmp.S" -o "$temporary/$test"
    timeout 10s qemu-aarch64 "$temporary/$test"
done
printf 'ARM64 thread identifiers, exit paths, deferred finish, stack and signal delivery checks passed\n'
