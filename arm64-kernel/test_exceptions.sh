#!/usr/bin/env bash
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
temporary=$(mktemp -d -t vali-arm-exceptions-XXXXXX)
trap 'rm -rf "$temporary"' EXIT
compiler=${ARM64_CLANG:-/usr/local/valicc/bin/clang}
flags=(--target=aarch64-linux-gnu -fuse-ld=lld -nostdlib -static
       -ffreestanding -fno-builtin -fno-stack-protector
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
"$compiler" "${flags[@]}" "$root/testing/arm64-kernel/exceptions_test.c" -o "$temporary/exceptions"
timeout 10s qemu-aarch64 "$temporary/exceptions"
printf 'ARM64 fault and signal-frame checks passed\n'

# With --mutation-check each rule for a page that is committed by now is broken in a copy of
# the handler. The program must end with the number of the check that is about the rule.
[[ "${1:-}" == --mutation-check ]] || exit 0
source="$root/kernel/arch/aarch64/exceptions/exceptions.c"
mutate() {
    local name=$1 expected=$2 old=$3 new=$4 status=0
    python3 - "$source" "$temporary/exceptions.c" "$old" "$new" "$name" <<'PYTHON'
import sys
source, target, old, new, name = sys.argv[1:]
text = open(source).read()
if text.count(old) != 1:
    raise SystemExit(f'the mutation does not fit the source: {name}')
open(target, 'w').write(text.replace(old, new))
PYTHON
    "$compiler" "${flags[@]}" -w -DEXCEPTIONS_SOURCE="\"$temporary/exceptions.c\"" \
        "$root/testing/arm64-kernel/exceptions_test.c" -o "$temporary/mutant"
    timeout 10s qemu-aarch64 "$temporary/mutant" || status=$?
    if [[ $status != "$expected" ]]; then
        printf 'Mutation not caught: %s (status %s, not %s)\n' "$name" "$status" "$expected"
        exit 1
    fi
    printf 'Rejected mutation: %s (check %s)\n' "$name" "$status"
}
committed='        if (attributes & MAPPING_COMMIT) {'
mutate 'a page that is committed by now is committed again' 52 "$committed" '        if (0) {'
mutate 'a committed page allows every access' 53 \
    '        if (!instruction && (syndrome & ARM64_ABORT_WRITE) && (attributes & MAPPING_READONLY)) {' \
    '        if (!(attributes & MAPPING_COMMIT) && !instruction && (syndrome & ARM64_ABORT_WRITE) && (attributes & MAPPING_READONLY)) {'
mutate 'a committed page can always be executed' 54 \
    '        if (instruction && !(attributes & MAPPING_EXECUTABLE)) {' \
    '        if (!(attributes & MAPPING_COMMIT) && instruction && !(attributes & MAPPING_EXECUTABLE)) {'
mutate 'a program may use a committed page of the kernel' 56 \
    'if (status != OS_EOK || !(attributes & MAPPING_USERSPACE)) {' \
    'if (status != OS_EOK || !(attributes & (MAPPING_USERSPACE | MAPPING_COMMIT))) {'
mutate 'a reserved page is taken for a committed one' 13 "$committed" '        if (attributes != 0) {'
printf '5 mutations rejected\n'
