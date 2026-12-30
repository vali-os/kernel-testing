include_directories(${CMAKE_BINARY_DIR}/protocols
    ${CMAKE_SOURCE_DIR}/librt/libgracht/include ${CMAKE_SOURCE_DIR}/librt/libddk/system/include
    ${CMAKE_SOURCE_DIR}/librt/libds/include ${CMAKE_SOURCE_DIR}/librt/libc/include)
set(EDU_PROTOCOL ${CMAKE_BINARY_DIR}/protocols/ctt_driver_service_server.c)
set_source_files_properties(${EDU_PROTOCOL} PROPERTIES GENERATED TRUE)

# Checks the one-shot interrupt line on the INTx pin of EDU instead of MSI, for
# testing/interrupt_qemu_test.py --oneshot.
option(VALI_EDU_ONESHOT "Build the EDU self-test driver for the one-shot interrupt line" OFF)
set(EDU_SOURCE main.c)
if (VALI_EDU_ONESHOT)
    set(EDU_SOURCE oneshot.c)
endif ()
add_module_target(edu-msi "" ${EDU_SOURCE} ${EDU_PROTOCOL})
add_dependencies(edu-msi contract_servers)
deploy_file_to_initrd(edu-msi "modules" edu-msi.yaml)

# Ends the driver process at the end with its interrupt group bound and
# enabled, for testing/interrupt_qemu_test.py --end-with-interrupts.
option(VALI_EDU_END_WITH_INTERRUPTS "End the EDU self-test driver with an enabled interrupt" OFF)
if (VALI_EDU_END_WITH_INTERRUPTS)
    target_compile_definitions(edu-msi PRIVATE EDU_END_WITH_INTERRUPTS)
endif ()
