#!/usr/bin/env bash
# Compile the real interrupt boundary for every supported CPU architecture.
# Host mocks cannot catch pointer-width or architecture-header regressions.
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
temporary=$(mktemp -d -t vali-interrupt-arch-XXXXXX)
trap 'rm -rf "$temporary"' EXIT
compiler=${VALI_CLANG:-/usr/local/valicc/bin/clang}
includes=()
for include in kernel/include \
               kernel/interrupts/resources/include \
               kernel/interrupts/controller/include \
               kernel/interrupts/bus_handler/include \
               kernel/interrupts/core/include \
               boot/include librt/libc/include librt/libos/include \
               librt/libddk/system/include librt/libds/include librt/libgracht/include \
               librt/libfdt/include librt/libacpi/source/include; do
    includes+=(-I "$root/$include")
done
for arch in i386 amd64 aarch64; do
    flags=(--target="$arch-uml-vali" -std=gnu11 -fms-extensions -ffreestanding
           -nostdlibinc -O2 -Wall -Werror -Wno-unused-function
           -Wno-address-of-packed-member -Wno-self-assign
           -D__OSCONFIG_ENABLE_MULTIPROCESSORS -D__OSCONFIG_HAS_MMIO)
    if [[ "$arch" == aarch64 ]]; then
        while IFS= read -r flag; do
            [[ -n "$flag" ]] && includes+=("$flag")
        done < <(python3 "$root/testing/arm64_modules.py" include-flags)
        flags+=(-march=armv8-a -mno-outline-atomics -D__OSCONFIG_RPI -D__OSCONFIG_DEVICETREE_SUPPORT)
        sources=()
        while IFS= read -r src; do
            [[ -n "$src" ]] && sources+=("$src")
        done < <(python3 "$root/testing/arm64_modules.py" sources \
            interrupts:interrupts.c interrupts:interrupt-gsiv.c \
            gic:gicv2.c gic:gicv3.c gic:gicv3-redistributor.c \
            interrupts:gic-table.c timer:timer.c \
            board-rpi:board.c board-rpi-interrupts:interrupts.c \
            board-rpi-interrupts:mip.c board-rpi-interrupts:mip-firmware.c \
            board-rpi-interrupts:bcm2711-msi.c board-rpi-interrupts:bcm2711-msi-firmware.c \
            board-rpi-interrupts:brcm-l2.c board-rpi-interrupts:brcm-l2-firmware.c \
            firmware-devicetree:gic-interrupt.c)
        sources+=(kernel/firmware/devicetree/tree.c kernel/firmware/devicetree/resources.c)
    else
        flags+=(-D__OSCONFIG_ACPI_SUPPORT -D__OSCONFIG_HAS_LEGACY_PCI)
        while IFS= read -r flag; do
            [[ -n "$flag" ]] && includes+=("$flag")
        done < <(python3 "$root/testing/x86_modules.py" include-flags)
        sources=()
        while IFS= read -r src; do
            [[ -n "$src" ]] && sources+=("$src")
        done < <(python3 "$root/testing/x86_modules.py" sources \
            interrupts:api.c interrupts:entry.c interrupts:gsiv.c interrupts:init.c \
            interrupts:irqstate.c interrupts:lines.c \
            interrupt-lock:lock.c \
            apic:apicinit.c apic:apicio.c apic:apichelpers.c apic:apicmsi.c apic:ioapic.c \
            pic:pic.c \
            smp:smp.c apic:apicipi.c \
            timer:pit.c timer:rtc.c timer:timers.c timer:tsc.c \
            apic:apictimer.c)
        sources+=(kernel/firmware/acpi/hpet/comparators.c)
    fi
    for source in kernel/interrupts/resources/resources.c \
                  kernel/interrupts/controller/line.c \
                  kernel/interrupts/controller/message.c \
                  kernel/interrupts/controller/routing.c \
                  kernel/interrupts/bus_handler/bus_handler.c \
                  kernel/interrupts/core/table.c kernel/interrupts/core/oneshot.c \
                  kernel/interrupts/core/select.c \
                  kernel/interrupts/core/lifecycle.c kernel/interrupts/core/dispatch.c \
                  kernel/interrupts/core/fast_table.c \
                  kernel/interrupts/group/group.c kernel/interrupts/group/bus.c \
                  kernel/interrupts/group/reap.c \
                  kernel/interrupts/init.c \
                  kernel/components/txu.c kernel/api/priv.c \
                  kernel/api/entry.c kernel/deviceio.c kernel/components/cpu.c kernel/components/timer.c \
                  kernel/memory/space/create.c kernel/memory/space/struct.c kernel/memory/space/sync.c \
                  kernel/memory/space/unmap.c kernel/sync/futex.c kernel/sync/spinlock.c \
                  kernel/memory/heap.c kernel/sync/mutex.c \
                  kernel/handles/set.c librt/libds/list.c librt/libds/sparse_array.c "${sources[@]}"; do
        "$compiler" "${flags[@]}" "${includes[@]}" -DLIBC_KERNEL -D__LIBDS_KERNEL__ \
            -c "$root/$source" -o "$temporary/$arch-${source//\//_}.o"
    done
    "$compiler" "${flags[@]}" "${includes[@]}" -c "$root/librt/libddk/system/interrupts/interrupt.c" \
        -o "$temporary/$arch-ddk.o"
    "$compiler" "${flags[@]}" "${includes[@]}" -c "$root/librt/libddk/system/interrupts/pci.c" \
        -o "$temporary/$arch-ddk-pci.o"
    "$compiler" "${flags[@]}" "${includes[@]}" -c "$root/testing/interrupt_contract_compile.c" \
        -o "$temporary/$arch-contract.o"
    for source in services/deviced/bus/pci/msi.c services/deviced/bus/pci/msix.c \
                  services/deviced/bus/pci/msix-device.c librt/libddk/system/io/deviceio.c; do
        "$compiler" "${flags[@]}" "${includes[@]}" -I "$root/services/deviced" \
            -I "$root/services/deviced/include" -I "$root/librt/libusb/include" \
            -c "$root/$source" -o "$temporary/$arch-${source//\//_}.o"
    done
    for header in ddk/interrupts/interrupt.h os/types/interrupt.h interrupts/group.h; do
        printf '#include <%s>\n' "$header" > "$temporary/header.c"
        "$compiler" "${flags[@]}" "${includes[@]}" -fsyntax-only "$temporary/header.c"
    done
    printf 'Interrupt boundary: %s compilation passed\n' "$arch"
done
