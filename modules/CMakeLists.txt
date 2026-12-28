# Validation-only drivers. These are never part of a normal system image, they
# exist purely to exercise parts of the system under QEMU. They
# are built with the add_module_target macro provided by modules/CMakeLists.txt,
# so this directory must be added after the modules directory.

if (VALI_EDU_SELFTEST)
    add_subdirectory(edu)
    # The driver that uses the EDU line after the EDU driver ended with it held.
    if (VALI_EDU_ONESHOT AND VALI_EDU_END_WITH_INTERRUPTS)
        add_subdirectory(edu-next)
    endif ()
endif ()

if (VALI_ROCKER_SELFTEST)
    add_subdirectory(rocker)
endif ()

# The SMEP self-test is a mode of the EDU INTx driver.
if (VALI_PCI_INTX_SELFTEST OR VALI_X86_SMEP_SELFTEST)
    add_subdirectory(edu-intx)
endif ()

if (VALI_X86_IO_MAP_SELFTEST)
    add_subdirectory(io-map)
endif ()

if (VALI_IOMMU_TESTDEV_SELFTEST)
    add_subdirectory(iommu-testdev)
    # The UEFI program that gives the kernel a DMAR table with a reserved memory entry
    # for the test device. It is no driver and is in no image of the build.
    if (VALI_ARCH STREQUAL "amd64" AND BOOTLOADER_UEFI)
        add_subdirectory(../uefi/dmar-swap dmar-swap)
    endif ()
endif ()

if (VALI_PCI_ACPI_NODE_SELFTEST)
    add_subdirectory(pci-acpi-node)
endif ()
