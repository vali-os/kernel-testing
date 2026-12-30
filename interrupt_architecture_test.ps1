param([string]$Compiler = "$env:USERPROFILE/ValiCC/bin/clang.exe")
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path "$PSScriptRoot/..").Path
$output = Join-Path $root 'build/interrupt-tests/architecture'
New-Item -ItemType Directory -Force -Path $output | Out-Null
$includes = @()
foreach ($include in @('kernel/include', 'kernel/interrupts/resources/include', 'kernel/interrupts/controller/include',
    'kernel/interrupts/bus_handler/include', 'kernel/interrupts/core/include',
    'kernel/arch/x86/cpu/include', 'kernel/arch/x86/memory/include', 'kernel/arch/x86/descriptors/include',
    'kernel/arch/x86/firmware/mp/include', 'kernel/arch/x86/interrupts/include',
    'kernel/arch/x86/interrupts/lock/include', 'kernel/arch/x86/interrupts/apic/include',
    'kernel/arch/x86/interrupts/pic/include', 'kernel/arch/x86/timer', 'boot/include', 'librt/libc/include',
    'librt/libos/include', 'librt/libddk/system/include', 'librt/libds/include',
    'librt/libgracht/include', 'librt/libfdt/include', 'librt/libacpi/source/include',
    'services/deviced', 'services/deviced/include', 'build/windows/protocols', 'librt/libusb/include')) {
    $includes += @('-I', (Join-Path $root $include))
}
foreach ($arch in @('i386', 'amd64', 'aarch64')) {
    $flags = @("--target=$arch-uml-vali", '-std=gnu11', '-fms-extensions',
        '-ffreestanding', '-nostdlibinc', '-O2', '-Wall', '-Werror',
        '-Wno-unused-function', '-Wno-address-of-packed-member', '-Wno-self-assign',
        '-D__OSCONFIG_ENABLE_MULTIPROCESSORS', '-D__OSCONFIG_HAS_MMIO')
    if ($arch -eq 'aarch64') {
        $flags += @('-march=armv8-a', '-mno-outline-atomics', '-D__OSCONFIG_RPI', '-D__OSCONFIG_DEVICETREE_SUPPORT')
        $sources = @('kernel/arch/aarch64/interrupts/interrupts.c', 'kernel/arch/aarch64/timer/timer.c',
            'kernel/arch/aarch64/boards/rpi/interrupts/interrupts.c',
            'kernel/arch/aarch64/boards/rpi/interrupts/mip.c',
            'kernel/arch/aarch64/boards/rpi/interrupts/mip-firmware.c',
            'kernel/arch/aarch64/boards/rpi/interrupts/bcm2711-msi.c',
            'kernel/arch/aarch64/boards/rpi/interrupts/bcm2711-msi-firmware.c',
            'kernel/arch/aarch64/boards/rpi/interrupts/brcm-l2.c',
            'kernel/arch/aarch64/boards/rpi/interrupts/brcm-l2-firmware.c',
            'kernel/arch/aarch64/firmware/devicetree/gic-interrupt.c',
            'kernel/firmware/devicetree/tree.c',
            'kernel/firmware/devicetree/resources.c')
    } else {
        $flags += @('-D__OSCONFIG_ACPI_SUPPORT', '-D__OSCONFIG_HAS_LEGACY_PCI')
        $sources = @('kernel/arch/x86/interrupts/api.c', 'kernel/arch/x86/interrupts/entry.c',
            'kernel/arch/x86/interrupts/gsiv.c', 'kernel/arch/x86/interrupts/init.c',
            'kernel/arch/x86/interrupts/irqstate.c', 'kernel/arch/x86/interrupts/lines.c',
            'kernel/arch/x86/interrupts/lock/lock.c',
            'kernel/arch/x86/interrupts/apic/apicinit.c', 'kernel/arch/x86/interrupts/apic/apicio.c',
            'kernel/arch/x86/interrupts/apic/apicmsi.c', 'kernel/arch/x86/interrupts/apic/ioapic.c',
            'kernel/arch/x86/smp/smp.c', 'kernel/arch/x86/interrupts/apic/apicipi.c',
            'kernel/arch/x86/timer/pit.c', 'kernel/arch/x86/timer/rtc.c',
            'kernel/arch/x86/timer/timers.c', 'kernel/arch/x86/timer/tsc.c',
            'kernel/arch/x86/interrupts/apic/apictimer.c',
            'kernel/firmware/acpi/hpet/comparators.c')
    }
    $sources += @('kernel/interrupts/resources/resources.c', 'kernel/interrupts/controller/line.c',
        'kernel/interrupts/controller/message.c', 'kernel/interrupts/controller/routing.c',
        'kernel/interrupts/bus_handler/bus_handler.c',
        'kernel/interrupts/core/table.c', 'kernel/interrupts/core/oneshot.c', 'kernel/interrupts/core/select.c',
        'kernel/interrupts/core/lifecycle.c', 'kernel/interrupts/core/dispatch.c',
        'kernel/interrupts/core/fast_table.c',
        'kernel/interrupts/group/group.c', 'kernel/interrupts/group/bus.c',
        'kernel/interrupts/group/reap.c', 'kernel/interrupts/init.c',
        'kernel/components/txu.c', 'kernel/api/priv.c', 'kernel/api/entry.c', 'kernel/deviceio.c',
        'kernel/components/cpu.c', 'kernel/memory/space/ms_create.c', 'kernel/memory/space/ms_struct.c')
    $sources += @('kernel/sync/futex.c', 'kernel/components/timer.c', 'kernel/handles/set.c', 'librt/libds/list.c',
        'kernel/memory/space/ms_sync.c', 'kernel/memory/space/ms_unmap.c', 'kernel/sync/spinlock.c',
        'kernel/memory/heap.c', 'kernel/sync/mutex.c')
    foreach ($source in $sources) {
        $sourceFlags = @()
        if ($source -eq 'kernel/arch/x86/interrupts/apic/apicinit.c') {
            # Existing PIC routing state is recorded but not yet consumed.
            $sourceFlags += '-Wno-unused-but-set-global'
        }
        $object = Join-Path $output "$arch-$($source.Replace('/','_')).obj"
        & $Compiler @flags @sourceFlags @includes -DLIBC_KERNEL -D__LIBDS_KERNEL__ -c (Join-Path $root $source) -o $object
        if ($LASTEXITCODE -ne 0) { throw "Compilation failed: $arch $source" }
    }
    & $Compiler @flags @includes -c "$root/librt/libddk/system/interrupts/interrupt.c" -o "$output/$arch-ddk.obj"
    if ($LASTEXITCODE -ne 0) { throw "DDK compilation failed: $arch" }
    & $Compiler @flags @includes -c "$root/librt/libddk/system/interrupts/pci.c" -o "$output/$arch-ddk-pci.obj"
    if ($LASTEXITCODE -ne 0) { throw "PCI policy compilation failed: $arch" }
    & $Compiler @flags @includes -c "$root/testing/interrupt_contract_compile.c" -o "$output/$arch-contract.obj"
    if ($LASTEXITCODE -ne 0) { throw "Interrupt wire layout failed: $arch" }
    foreach ($source in @('services/deviced/bus/pci/msi.c', 'services/deviced/bus/pci/msix.c',
        'services/deviced/bus/pci/msix-device.c', 'librt/libddk/system/io/deviceio.c', 'services/deviced/bus/pci/device.c',
        'services/deviced/bus/pci/discovery.c', 'services/deviced/bus/pci/host.c',
        'testing/modules/edu/main.c', 'testing/modules/rocker/main.c')) {
        & $Compiler @flags @includes -c "$root/$source" -o "$output/$arch-$($source.Replace('/','_')).obj"
        if ($LASTEXITCODE -ne 0) { throw "PCI MSI compilation failed: $arch $source" }
    }
    Write-Output "Interrupt boundary: $arch compilation passed"
}
