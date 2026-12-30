param([string]$Compiler = "$env:USERPROFILE/ValiCC/bin/clang.exe")
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path "$PSScriptRoot/../..").Path
$includes = @()
foreach ($include in @('kernel/include', 'kernel/interrupts/resources/include', 'kernel/interrupts/controller/include',
    'kernel/interrupts/bus_handler/include', 'kernel/interrupts/core/include', 'boot/include', 'librt/libc/include',
    'librt/libos/include', 'librt/libddk/system/include', 'librt/libds/include',
    'librt/libgracht/include', 'librt/libfdt/include', 'librt/libacpi/source/include', 'librt/libusb/include',
    'services/deviced', 'services/deviced/include', 'build/windows/protocols')) {
    $includes += @('-I', (Join-Path $root $include))
}
foreach ($arch in @('i386', 'amd64', 'aarch64')) {
    $flags = @("--target=$arch-uml-vali", '-std=gnu11', '-fms-extensions',
        '-ffreestanding', '-nostdlibinc', '-O2', '-Wall', '-Werror',
        '-Wno-unused-function', '-Wno-address-of-packed-member',
        '-D__OSCONFIG_ENABLE_MULTIPROCESSORS', '-D__OSCONFIG_HAS_MMIO')
    if ($arch -eq 'aarch64') {
        $flags += @('-march=armv8-a', '-mno-outline-atomics', '-D__OSCONFIG_DEVICETREE_SUPPORT')
    } else {
        $flags += @('-D__OSCONFIG_ACPI_SUPPORT', '-D__OSCONFIG_HAS_LEGACY_PCI')
    }
    foreach ($source in @('kernel/interrupts/group/group.c', 'kernel/interrupts/group/bus.c',
        'kernel/interrupts/group/reap.c', 'kernel/interrupts/controller/line.c',
        'kernel/interrupts/controller/message.c', 'kernel/interrupts/controller/routing.c', 'kernel/api/priv.c',
        'librt/libddk/system/interrupts/interrupt.c', 'librt/libddk/system/interrupts/pci.c', 'librt/libddk/system/interrupts/bus.c',
        'services/deviced/firmware/bindings/dependencies.c', 'services/deviced/firmware/tree/decode-log.c',
        'services/deviced/firmware/tree/reader.c', 'services/deviced/firmware/tree/tree.c',
        'services/deviced/firmware/bindings/pci.c', 'services/deviced/firmware/boards/bcm.c', 'services/deviced/firmware/bindings/board-dma.c',
        'services/deviced/firmware/tree/shared-tree.c', 'services/deviced/bus/platform/lifecycle/startup.c',
        'services/deviced/bus/pci/function-handlers.c', 'services/deviced/bus/rp1/rp1.c',
        'services/deviced/dependency/owners.c', 'services/deviced/dependency/consumer/prepare.c',
        'services/deviced/dependency/consumer/requests.c',
        'services/deviced/dependency/consumer/connections.c',
        'services/deviced/dependency/controller/i2c-owner.c',
        'services/deviced/bus/platform/requests/prepare.c',
        'services/deviced/bus/platform/requests/dma.c',
        'services/deviced/bus/platform/requests/interrupts.c', 'services/deviced/bus/platform/requests/device.c',
        'services/deviced/bus/platform/lifecycle/bus.c',
        'services/deviced/bus/rp1/child-resources.c',
        'services/deviced/bus/rp1/waiting.c',
        'services/deviced/bus/rp1/child.c',
        'services/deviced/bus/rp1/publish.c',
        'services/deviced/bus/pci/device.c', 'services/deviced/bus/pci/publish.c',
        'librt/libddk/system/devices/resources.c',
        'services/deviced/core/io.c', 'services/deviced/core/interrupt-leases.c', 'services/deviced/main.c',
        'services/deviced/bus/pci/discovery.c', 'services/deviced/bus/pci/discovery-acpi.c',
        'services/deviced/bus/pci/discovery-dt.c', 'services/deviced/bus/pci/discovery-ecam.c',
        'services/deviced/bus/pci/discovery-legacy.c', 'services/deviced/bus/pci/scan.c',
        'services/deviced/bus/pci/host.c', 'services/deviced/bus/pci/hosts/ecam.c',
        'services/deviced/bus/pci/hosts/legacy.c',
        'services/deviced/bus/pci/bar-resources.c', 'services/deviced/bus/pci/hosts/broadcom/bcm.c',
        'services/deviced/bus/pci/hosts/broadcom/host.c',
        'services/deviced/bus/pci/hosts/broadcom/bcm2711.c',
        'services/deviced/bus/pci/hosts/broadcom/bcm2712.c',
        'services/deviced/core/devices.c', 'services/deviced/core/dma-device.c', 'services/deviced/core/dma.c', 'services/deviced/core/dma-recovery.c',
        'services/deviced/core/requests.c', 'librt/libddk/system/dma/context.c', 'librt/libddk/system/devices/device.c',
        'testing/interrupt_contract_compile.c')) {
        & $Compiler @flags @includes -fsyntax-only (Join-Path $root $source)
        if ($LASTEXITCODE -ne 0) { throw "Compilation failed: $arch $source" }
    }
    Write-Output "$arch native platform sources and wire layouts passed"
}
