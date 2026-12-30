include_directories(${CMAKE_BINARY_DIR}/protocols
    ${CMAKE_SOURCE_DIR}/librt/libgracht/include ${CMAKE_SOURCE_DIR}/librt/libddk/system/include
    ${CMAKE_SOURCE_DIR}/librt/libds/include ${CMAKE_SOURCE_DIR}/librt/libc/include)
set(PCI_ACPI_NODE_PROTOCOL ${CMAKE_BINARY_DIR}/protocols/ctt_driver_service_server.c)
set_source_files_properties(${PCI_ACPI_NODE_PROTOCOL} PROPERTIES GENERATED TRUE)
add_module_target(pci-acpi-node "" main.c ${PCI_ACPI_NODE_PROTOCOL})
add_dependencies(pci-acpi-node contract_servers)
deploy_file_to_initrd(pci-acpi-node "modules" pci-acpi-node.yaml)
