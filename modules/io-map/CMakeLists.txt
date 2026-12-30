include_directories(${CMAKE_BINARY_DIR}/protocols
    ${CMAKE_SOURCE_DIR}/librt/libgracht/include ${CMAKE_SOURCE_DIR}/librt/libddk/system/include
    ${CMAKE_SOURCE_DIR}/librt/libds/include ${CMAKE_SOURCE_DIR}/librt/libc/include)
set(IO_MAP_PROTOCOL ${CMAKE_BINARY_DIR}/protocols/ctt_driver_service_server.c)
set_source_files_properties(${IO_MAP_PROTOCOL} PROPERTIES GENERATED TRUE)
add_module_target(io-map "" main.c ${IO_MAP_PROTOCOL})
add_dependencies(io-map contract_servers)
deploy_file_to_initrd(io-map "modules" io-map.yaml)
