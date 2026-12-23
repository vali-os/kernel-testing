include_directories(${CMAKE_BINARY_DIR}/protocols
    ${CMAKE_SOURCE_DIR}/librt/libgracht/include ${CMAKE_SOURCE_DIR}/librt/libddk/include
    ${CMAKE_SOURCE_DIR}/librt/libds/include ${CMAKE_SOURCE_DIR}/librt/libc/include)
set(IOMMU_TESTDEV_PROTOCOL ${CMAKE_BINARY_DIR}/protocols/ctt_driver_service_server.c)
set_source_files_properties(${IOMMU_TESTDEV_PROTOCOL} PROPERTIES GENERATED TRUE)
add_module_target(iommu-testdev "" main.c device.c cases.c transfer.c ${IOMMU_TESTDEV_PROTOCOL})
add_dependencies(iommu-testdev contract_servers)
deploy_file_to_initrd(iommu-testdev "modules" iommu-testdev.yaml)
