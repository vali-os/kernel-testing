include_directories(${CMAKE_BINARY_DIR}/protocols
    ${CMAKE_SOURCE_DIR}/librt/libgracht/include ${CMAKE_SOURCE_DIR}/librt/libddk/system/include
    ${CMAKE_SOURCE_DIR}/librt/libds/include ${CMAKE_SOURCE_DIR}/librt/libc/include)
set(EDU_NEXT_PROTOCOL ${CMAKE_BINARY_DIR}/protocols/ctt_driver_service_server.c)
set_source_files_properties(${EDU_NEXT_PROTOCOL} PROPERTIES GENERATED TRUE)
add_module_target(edu-next "" main.c ${EDU_NEXT_PROTOCOL})
add_dependencies(edu-next contract_servers)
deploy_file_to_initrd(edu-next "modules" edu-next.yaml)
