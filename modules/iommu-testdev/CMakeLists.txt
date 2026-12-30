include_directories(${CMAKE_BINARY_DIR}/protocols
    ${CMAKE_SOURCE_DIR}/librt/libgracht/include ${CMAKE_SOURCE_DIR}/librt/libddk/system/include
    ${CMAKE_SOURCE_DIR}/librt/libds/include ${CMAKE_SOURCE_DIR}/librt/libc/include)
set(IOMMU_TESTDEV_PROTOCOL ${CMAKE_BINARY_DIR}/protocols/ctt_driver_service_server.c)
set_source_files_properties(${IOMMU_TESTDEV_PROTOCOL} PROPERTIES GENERATED TRUE)
add_module_target(iommu-testdev "" main.c device.c cases.c transfer.c ${IOMMU_TESTDEV_PROTOCOL})
add_dependencies(iommu-testdev contract_servers)

# The physical address of one page that the firmware tables name as reserved
# memory of the test device. The driver then runs case 6, which writes to that
# page without a mapping of its own (cases.c). Empty means that the machine has no
# such page, and the driver runs its five cases. Only set it for a machine whose
# table has the entry, as the device writes to that memory.
set(VALI_IOMMU_TESTDEV_RESERVED_ADDRESS "" CACHE STRING
    "Physical address of the reserved page of the iommu-testdev, such as 0x800000 (empty for none)")
if (NOT VALI_IOMMU_TESTDEV_RESERVED_ADDRESS STREQUAL "")
    if (NOT VALI_IOMMU_TESTDEV_RESERVED_ADDRESS MATCHES "^0x[0-9a-fA-F]*[1-9a-fA-F][0-9a-fA-F]*000$")
        message(FATAL_ERROR "VALI_IOMMU_TESTDEV_RESERVED_ADDRESS must be the hexadecimal address of a page")
    endif ()
    target_compile_definitions(iommu-testdev PRIVATE
        TESTDEV_RESERVED_ADDRESS=${VALI_IOMMU_TESTDEV_RESERVED_ADDRESS}ULL)
endif ()

deploy_file_to_initrd(iommu-testdev "modules" iommu-testdev.yaml)
