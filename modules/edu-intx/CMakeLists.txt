include_directories(${CMAKE_BINARY_DIR}/protocols
    ${CMAKE_SOURCE_DIR}/librt/libgracht/include ${CMAKE_SOURCE_DIR}/librt/libddk/system/include
    ${CMAKE_SOURCE_DIR}/librt/libds/include ${CMAKE_SOURCE_DIR}/librt/libc/include)
set(EDU_INTX_PROTOCOL ${CMAKE_BINARY_DIR}/protocols/ctt_driver_service_server.c)
set_source_files_properties(${EDU_INTX_PROTOCOL} PROPERTIES GENERATED TRUE)
set(EDU_INTX_SOURCES main.c)
set(EDU_INTX_FLAGS "")
if (VALI_X86_SMEP_SELFTEST)
    # The way in which the kernel uses the memory of the driver (program-access.h).
    list(APPEND EDU_INTX_SOURCES program-access.c)
    set(EDU_INTX_FLAGS "-DEDU_PROGRAM_ACCESS=EDU_PROGRAM_ACCESS_CALL")
endif ()
add_module_target(edu-intx "${EDU_INTX_FLAGS}" ${EDU_INTX_SOURCES} ${EDU_INTX_PROTOCOL})
add_dependencies(edu-intx contract_servers)
deploy_file_to_initrd(edu-intx "modules" edu-intx.yaml)
