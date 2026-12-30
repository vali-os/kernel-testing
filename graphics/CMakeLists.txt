cmake_minimum_required(VERSION 3.13.4)
project(vali-graphics-foundation C)
if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "The host transport fixture requires Linux abstract Unix sockets")
endif()
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
enable_testing()
find_package(Python3 REQUIRED COMPONENTS Interpreter)
find_package(Threads REQUIRED)

get_filename_component(VALI_ROOT ../.. ABSOLUTE)
set(GRAPHICS_GENERATED_DIR ${CMAKE_CURRENT_BINARY_DIR}/protocols)
file(MAKE_DIRECTORY ${GRAPHICS_GENERATED_DIR})

# Build the actual local Gracht runtime, including its current credential and
# codec behavior. No downloads or substitute RPC implementation are involved.
set(GRACHT_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(GRACHT_C_BUILD_STATIC ON CACHE BOOL "" FORCE)
set(GRACHT_C_BUILD_SHARED ON CACHE BOOL "" FORCE)
add_subdirectory(${VALI_ROOT}/librt/libgracht ${CMAKE_CURRENT_BINARY_DIR}/gracht)
set(GRAPHICS_GRACHT_TARGET gracht_static)

file(GLOB GRAPHICS_GENERATOR_SOURCES CONFIGURE_DEPENDS
    ${VALI_ROOT}/librt/libgracht/generator/*.py
    ${VALI_ROOT}/librt/libgracht/generator/languages/*.py)
set(GRAPHICS_BINDINGS "")
# The display contract is generated for its protocol ID, which the driver
# search of the display client looks for (v3d_vali_discovery_test.c).
foreach(CONTRACT graphics graphics_v3d graphics_test display)
    set(CONTRACT_INPUT ${VALI_ROOT}/protocols/contracts/${CONTRACT}.gr)
    if(CONTRACT STREQUAL "graphics_test")
        set(CONTRACT_INPUT ${CMAKE_CURRENT_SOURCE_DIR}/graphics_test.gr)
    endif()
    set(OUTPUTS
        ${GRAPHICS_GENERATED_DIR}/ctt_${CONTRACT}_service.h
        ${GRAPHICS_GENERATED_DIR}/ctt_${CONTRACT}_service_client.h
        ${GRAPHICS_GENERATED_DIR}/ctt_${CONTRACT}_service_client.c
        ${GRAPHICS_GENERATED_DIR}/ctt_${CONTRACT}_service_server.h
        ${GRAPHICS_GENERATED_DIR}/ctt_${CONTRACT}_service_server.c)
    add_custom_command(OUTPUT ${OUTPUTS}
        COMMAND ${Python3_EXECUTABLE} ${VALI_ROOT}/librt/libgracht/generator/parser.py
            --service ${CONTRACT_INPUT}
            --out ${GRAPHICS_GENERATED_DIR} --lang-c --client --server
        DEPENDS ${CONTRACT_INPUT}
            ${VALI_ROOT}/protocols/contracts/graphics_types.gr
            ${VALI_ROOT}/protocols/contracts/display_types.gr
            ${VALI_ROOT}/protocols/types.gr ${GRAPHICS_GENERATOR_SOURCES})
    list(APPEND GRAPHICS_BINDINGS ${OUTPUTS})
endforeach()
# os/convert/grants.h includes the generated process service header, which
# defines the wire grant token. Only that header is used here.
set(PROCESS_OUTPUTS
    ${GRAPHICS_GENERATED_DIR}/sys_process_service.h
    ${GRAPHICS_GENERATED_DIR}/sys_process_service_client.h
    ${GRAPHICS_GENERATED_DIR}/sys_process_service_client.c
    ${GRAPHICS_GENERATED_DIR}/sys_process_service_server.h
    ${GRAPHICS_GENERATED_DIR}/sys_process_service_server.c)
add_custom_command(OUTPUT ${PROCESS_OUTPUTS}
    COMMAND ${Python3_EXECUTABLE} ${VALI_ROOT}/librt/libgracht/generator/parser.py
        --service ${VALI_ROOT}/protocols/process.gr
        --out ${GRAPHICS_GENERATED_DIR} --lang-c --client --server
    DEPENDS ${VALI_ROOT}/protocols/process.gr ${VALI_ROOT}/protocols/types.gr ${GRAPHICS_GENERATOR_SOURCES})
list(APPEND GRAPHICS_BINDINGS ${PROCESS_OUTPUTS})
# The device manager's contract, for the driver search of Mesa for Vali
# and the stand-in for the device manager that serves it.
set(DEVICE_OUTPUTS
    ${GRAPHICS_GENERATED_DIR}/sys_device_service.h
    ${GRAPHICS_GENERATED_DIR}/sys_device_service_client.h
    ${GRAPHICS_GENERATED_DIR}/sys_device_service_client.c
    ${GRAPHICS_GENERATED_DIR}/sys_device_service_server.h
    ${GRAPHICS_GENERATED_DIR}/sys_device_service_server.c)
add_custom_command(OUTPUT ${DEVICE_OUTPUTS}
    COMMAND ${Python3_EXECUTABLE} ${VALI_ROOT}/librt/libgracht/generator/parser.py
        --service ${VALI_ROOT}/protocols/device.gr
        --out ${GRAPHICS_GENERATED_DIR} --lang-c --client --server
    DEPENDS ${VALI_ROOT}/protocols/device.gr ${VALI_ROOT}/protocols/types.gr ${GRAPHICS_GENERATOR_SOURCES})
list(APPEND GRAPHICS_BINDINGS ${DEVICE_OUTPUTS})
add_custom_target(contract_servers DEPENDS ${GRAPHICS_BINDINGS})

# Use the real libos types with the project's existing host SAL/CRT definitions.
# Keeping libc headers off this list lets host sockets use their native ABI.
include_directories(${VALI_ROOT}/testing/include ${VALI_ROOT}/librt/libos/include)
# GRAPHICS_COMMON_DIR may point to a copy of the core's sources, so a mutation
# check can change the copy and leave the tree alone. Tests that read private
# state still include the private headers of the tree.
set(GRAPHICS_COMMON_DIR ${VALI_ROOT}/librt/libddk/graphics CACHE PATH "Sources of the graphics core")
add_subdirectory(${GRAPHICS_COMMON_DIR} ${CMAKE_CURRENT_BINARY_DIR}/common)
# Exercise the real libos dependency and fence implementations. OS futex/TLS and
# diagnostics use host shims; clients never receive writable fence storage.
add_library(graphics-host-sync STATIC
    ${VALI_ROOT}/librt/libos/fence_pool.c
    ${VALI_ROOT}/librt/libos/buffer_access.c
    ${VALI_ROOT}/librt/libos/fence_storage.c sync_host.c ../fence_test_logging.c)
target_include_directories(graphics-host-sync PRIVATE ${VALI_ROOT}/librt/libddk/system/include)
target_compile_options(graphics-host-sync PRIVATE
    -idirafter ${VALI_ROOT}/librt/libc/include -Derrno_t=int)
target_compile_definitions(graphics-host-sync PRIVATE TESTING "SERVICEAPI=static inline" SERVICEABI=)
target_link_libraries(ddk-graphics-core PUBLIC graphics-host-sync)
# The layout of the progress record is in ddk-graphics-core's include directory
# (ddk/graphics/progress_record_layout.h).
# The kernel's handle service for the session handles. A core without a
# module gets the calls of GraphicsHandleHostOps.
add_library(graphics-host-handles STATIC handle_host.c)
target_link_libraries(graphics-host-handles PUBLIC ddk-graphics-core)
target_compile_options(graphics-host-handles PRIVATE -Wall -Wextra -Werror -UNDEBUG)
add_library(graphics-test-backend STATIC backend.c storage.c jobs.c gpu_memory.c)
target_link_libraries(graphics-test-backend PUBLIC ddk-graphics-core graphics-host-handles)

add_library(graphics-clients STATIC
    ${GRAPHICS_GENERATED_DIR}/ctt_graphics_service_client.c
    ${GRAPHICS_GENERATED_DIR}/ctt_graphics_v3d_service_client.c
    ${GRAPHICS_GENERATED_DIR}/ctt_graphics_test_service_client.c
    ${GRAPHICS_GENERATED_DIR}/sys_device_service_client.c)
set_source_files_properties(
    ${GRAPHICS_GENERATED_DIR}/ctt_graphics_service_client.c
    ${GRAPHICS_GENERATED_DIR}/ctt_graphics_v3d_service_client.c
    ${GRAPHICS_GENERATED_DIR}/ctt_graphics_test_service_client.c
    ${GRAPHICS_GENERATED_DIR}/ctt_graphics_test_service_server.c
    ${GRAPHICS_GENERATED_DIR}/sys_device_service_client.c
    ${GRAPHICS_GENERATED_DIR}/sys_device_service_server.c
    PROPERTIES COMPILE_OPTIONS "-Wno-unused-function;-Wno-unused-parameter;-Wno-sign-compare")
add_dependencies(graphics-clients contract_servers)
target_include_directories(graphics-clients SYSTEM PUBLIC ${GRAPHICS_GENERATED_DIR})
target_link_libraries(graphics-clients PUBLIC gracht_static Threads::Threads)

add_library(graphics-test-protocol STATIC requests.c
    ${GRAPHICS_GENERATED_DIR}/ctt_graphics_test_service_server.c)
add_dependencies(graphics-test-protocol contract_servers)
target_link_libraries(graphics-test-protocol PUBLIC ddk-graphics graphics-test-backend)

add_library(graphics-host-transport STATIC transport.c)
target_link_libraries(graphics-host-transport PUBLIC ddk-graphics graphics-clients)

add_executable(graphics-core-test core_test.c)
target_link_libraries(graphics-core-test PRIVATE graphics-test-backend)
add_test(NAME graphics-core COMMAND graphics-core-test)

add_executable(graphics-protocol-test protocol_test.c protocol_buffers_test.c protocol_mappings_test.c
    protocol_jobs_test.c)
target_link_libraries(graphics-protocol-test PRIVATE graphics-host-transport graphics-test-backend graphics-test-protocol)
add_test(NAME graphics-protocol COMMAND graphics-protocol-test)

add_executable(graphics-test-server server.c)
target_link_libraries(graphics-test-server PRIVATE graphics-host-transport graphics-test-backend graphics-test-protocol)
add_executable(graphics-test-client client.c)
target_link_libraries(graphics-test-client PRIVATE graphics-host-transport)
add_test(NAME graphics-process-clients
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/process_test.py
        $<TARGET_FILE:graphics-test-server> $<TARGET_FILE:graphics-test-client>)
set_tests_properties(graphics-core graphics-protocol graphics-process-clients PROPERTIES TIMEOUT 20)

foreach(TARGET ddk-graphics-core ddk-graphics graphics-test-backend graphics-clients graphics-test-protocol graphics-host-sync
    graphics-host-transport graphics-core-test graphics-protocol-test graphics-test-server graphics-test-client)
    target_compile_options(${TARGET} PRIVATE -Wall -Wextra -Werror)
endforeach()
# Tests use assertions for both transport results and behavior; Release builds
# must still execute those expressions.
foreach(TARGET graphics-core-test graphics-protocol-test graphics-test-client graphics-test-server graphics-host-transport graphics-host-sync)
    target_compile_options(${TARGET} PRIVATE -UNDEBUG)
endforeach()

add_executable(graphics-buffer-test buffer_test.c)
target_link_libraries(graphics-buffer-test PRIVATE graphics-test-backend)
target_compile_options(graphics-buffer-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
add_test(NAME graphics-buffers COMMAND graphics-buffer-test)
set_tests_properties(graphics-buffers PROPERTIES TIMEOUT 20)

add_library(graphics-job-fixture STATIC job_fixture.c)
target_link_libraries(graphics-job-fixture PUBLIC graphics-test-backend)
target_compile_options(graphics-job-fixture PRIVATE -Wall -Wextra -Werror -UNDEBUG)

add_executable(graphics-job-test job_test.c)
target_link_libraries(graphics-job-test PRIVATE graphics-job-fixture)
target_compile_options(graphics-job-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
add_test(NAME graphics-jobs COMMAND graphics-job-test)
set_tests_properties(graphics-jobs PROPERTIES TIMEOUT 20)

add_executable(graphics-job-lifetime-test job_lifetime_test.c)
target_link_libraries(graphics-job-lifetime-test PRIVATE graphics-job-fixture)
target_compile_options(graphics-job-lifetime-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
add_test(NAME graphics-job-lifetimes COMMAND graphics-job-lifetime-test)
set_tests_properties(graphics-job-lifetimes PROPERTIES TIMEOUT 20)

add_executable(graphics-job-rollback-test job_rollback_test.c)
target_link_libraries(graphics-job-rollback-test PRIVATE graphics-job-fixture)
target_compile_options(graphics-job-rollback-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
add_test(NAME graphics-job-rollback COMMAND graphics-job-rollback-test)
set_tests_properties(graphics-job-rollback PROPERTIES TIMEOUT 20)

add_executable(graphics-mapping-test mapping_test.c)
target_link_libraries(graphics-mapping-test PRIVATE graphics-test-backend)
target_compile_options(graphics-mapping-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
add_test(NAME graphics-mappings COMMAND graphics-mapping-test)
set_tests_properties(graphics-mappings PROPERTIES TIMEOUT 20)

# Compile the native adapter unchanged, including actual libos SHM/access wrappers.
# Host allocations sit below those wrappers at the syscall boundary.
# GRAPHICS_SHM_DIR may point to a copy of the adapter's sources, so a
# mutation check can change the copy and leave the tree alone.
set(GRAPHICS_SHM_DIR ${VALI_ROOT}/librt/libddk/graphics-shm CACHE PATH "Sources of the SHM storage adapter")
add_subdirectory(${GRAPHICS_SHM_DIR} ${CMAKE_CURRENT_BINARY_DIR}/shm)
# memory_host.c stands in for the libos memory calls of the board test
# program's cache tests, and answers memory queries from the SHM model.
# handle_host_os.c holds the libos calls of the session handles.
add_library(graphics-host-shm STATIC shm_host.c shm_host_tokens.c memory_host.c handle_host_os.c
    ${VALI_ROOT}/librt/libos/shm.c
    ${VALI_ROOT}/librt/libos/shm_access.c
    ${VALI_ROOT}/librt/libos/grants.c
    ${VALI_ROOT}/librt/libos/syscalls.c)
set_source_files_properties(handle_host_os.c PROPERTIES
    COMPILE_OPTIONS "-include;${VALI_ROOT}/librt/libc/include/ioset.h")
target_compile_options(graphics-host-shm PRIVATE
    -idirafter ${VALI_ROOT}/librt/libc/include -Derrno_t=int
    -Wall -Wextra -Werror -UNDEBUG)
target_compile_options(ddk-graphics-shm PRIVATE -Wall -Wextra -Werror)
# Device storage (device_storage.c) includes the DDK's DMA header, which needs
# the same host settings as the libos sources above. Its DMACreateStorage
# comes from the host DMA model (dma_host.c) in the programs that create
# device storage.
target_include_directories(ddk-graphics-shm PRIVATE ${VALI_ROOT}/librt/libddk/system/include)
target_compile_definitions(ddk-graphics-shm PRIVATE TESTING "SERVICEAPI=static inline" SERVICEABI=)
target_compile_options(ddk-graphics-shm PRIVATE -idirafter ${VALI_ROOT}/librt/libc/include -Derrno_t=int)
target_link_libraries(graphics-host-shm PUBLIC graphics-host-sync graphics-host-handles)

add_executable(graphics-shm-test shm_test.c)
target_link_libraries(graphics-shm-test PRIVATE
    graphics-test-backend ddk-graphics-shm graphics-host-shm)
target_compile_options(graphics-shm-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
add_test(NAME graphics-shm COMMAND graphics-shm-test)
set_tests_properties(graphics-shm PROPERTIES TIMEOUT 20)

# The same wire/client test also runs with the native SHM storage adapter.
target_link_libraries(graphics-test-server PRIVATE ddk-graphics-shm graphics-host-shm)
add_test(NAME graphics-shm-process-clients
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/process_test.py
        $<TARGET_FILE:graphics-test-server> $<TARGET_FILE:graphics-test-client> --shm)
set_tests_properties(graphics-shm-process-clients PROPERTIES TIMEOUT 20)

# Client views of buffers. The tests act as the client through the real libos
# SHM and grant functions, with the kernel model running as the client's group.
add_library(graphics-view-client STATIC view_client.c)
target_link_libraries(graphics-view-client PUBLIC graphics-host-shm)
target_compile_options(graphics-view-client PRIVATE -Wall -Wextra -Werror -UNDEBUG)

add_executable(graphics-client-view-test client_view_test.c)
target_link_libraries(graphics-client-view-test PRIVATE
    graphics-job-fixture ddk-graphics-shm graphics-view-client graphics-host-shm)
target_compile_options(graphics-client-view-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
add_test(NAME graphics-client-views COMMAND graphics-client-view-test)

add_executable(graphics-client-view-job-test client_view_job_test.c)
target_link_libraries(graphics-client-view-job-test PRIVATE
    graphics-job-fixture ddk-graphics-shm graphics-view-client graphics-host-shm)
target_compile_options(graphics-client-view-job-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
add_test(NAME graphics-client-view-jobs COMMAND graphics-client-view-job-test)

add_executable(graphics-protocol-client-views-test protocol_client_views_test.c)
target_link_libraries(graphics-protocol-client-views-test PRIVATE graphics-host-transport
    graphics-test-backend graphics-test-protocol ddk-graphics-shm graphics-view-client graphics-host-shm)
target_compile_options(graphics-protocol-client-views-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
add_test(NAME graphics-protocol-client-views COMMAND graphics-protocol-client-views-test)
set_tests_properties(graphics-client-views graphics-client-view-jobs graphics-protocol-client-views PROPERTIES TIMEOUT 20)

# Imported buffers (import_buffer). An exporter runs as its own security
# group and shares storage through the real libos SHM and grant functions.
add_executable(graphics-import-test import_test.c)
target_link_libraries(graphics-import-test PRIVATE graphics-job-fixture ddk-graphics-shm graphics-host-shm)
target_compile_options(graphics-import-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
add_test(NAME graphics-import COMMAND graphics-import-test)
set_tests_properties(graphics-import PROPERTIES TIMEOUT 20)

# Progress records and open_progress (feature bit 4), and the rule of one
# live import per token. A reader attaches its record token as its own
# security group and reads the record through that mapping. The wake of the
# readers (stage 5) is checked with a second process that waits on the record
# with the futex calls of the display module (record_futex.c), over Linux
# futexes. BCM_DISPLAY_MODULE_DIR may point to a copy of the module's
# sources, so a mutation check can change the copy and leave the tree alone.
set(BCM_DISPLAY_MODULE_DIR ${VALI_ROOT}/modules/graphics/bcm-display/module CACHE PATH
    "Sources of the bcm-display module")
add_executable(graphics-progress-record-test progress_record_test.c ${BCM_DISPLAY_MODULE_DIR}/record_futex.c)
target_include_directories(graphics-progress-record-test PRIVATE ${BCM_DISPLAY_MODULE_DIR})
target_link_libraries(graphics-progress-record-test PRIVATE graphics-wait-fixture ddk-graphics-shm graphics-host-shm)
target_compile_options(graphics-progress-record-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
add_test(NAME graphics-progress-record COMMAND graphics-progress-record-test)
set_tests_properties(graphics-progress-record PROPERTIES TIMEOUT 20)

# The buffer limits at their upper bounds: full buffer and mapping tables with
# the test backend, and a buffer larger than 16 MiB in native SHM storage.
add_executable(graphics-buffer-limits-test buffer_limits_test.c)
target_link_libraries(graphics-buffer-limits-test PRIVATE
    graphics-job-fixture ddk-graphics-shm graphics-view-client graphics-host-shm)
target_compile_options(graphics-buffer-limits-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
add_test(NAME graphics-buffer-limits COMMAND graphics-buffer-limits-test)
set_tests_properties(graphics-buffer-limits PROPERTIES TIMEOUT 60)

# What the service sets aside at start for a range of limits. The linker sends
# the allocation calls of this program to counting wrappers, so the printed
# table comes from the structure sizes of this build.
add_executable(graphics-table-sizes-test table_sizes_test.c)
target_link_libraries(graphics-table-sizes-test PRIVATE graphics-test-backend)
target_compile_options(graphics-table-sizes-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
target_link_options(graphics-table-sizes-test PRIVATE
    -Wl,--wrap=calloc -Wl,--wrap=malloc -Wl,--wrap=realloc)
add_test(NAME graphics-table-sizes COMMAND graphics-table-sizes-test)
set_tests_properties(graphics-table-sizes PROPERTIES TIMEOUT 60)

# Waits on completions and buffers. The wait fixture reads the private wait
# table to count entries in use.
add_library(graphics-wait-fixture STATIC wait_fixture.c)
target_link_libraries(graphics-wait-fixture PUBLIC graphics-job-fixture)
target_compile_options(graphics-wait-fixture PRIVATE -Wall -Wextra -Werror -UNDEBUG)

add_executable(graphics-wait-test wait_test.c)
target_link_libraries(graphics-wait-test PRIVATE graphics-wait-fixture)
target_compile_options(graphics-wait-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
add_test(NAME graphics-waits COMMAND graphics-wait-test)
set_tests_properties(graphics-waits PROPERTIES TIMEOUT 20)

add_executable(graphics-wait-lifetime-test wait_lifetime_test.c)
target_link_libraries(graphics-wait-lifetime-test PRIVATE graphics-wait-fixture)
target_compile_options(graphics-wait-lifetime-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
add_test(NAME graphics-wait-lifetimes COMMAND graphics-wait-lifetime-test)
set_tests_properties(graphics-wait-lifetimes PROPERTIES TIMEOUT 20)

add_executable(graphics-buffer-wait-test buffer_wait_test.c)
target_link_libraries(graphics-buffer-wait-test PRIVATE graphics-wait-fixture)
target_compile_options(graphics-buffer-wait-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
add_test(NAME graphics-buffer-waits COMMAND graphics-buffer-wait-test)
set_tests_properties(graphics-buffer-waits PROPERTIES TIMEOUT 20)

add_executable(graphics-jobs-wait-test jobs_wait_test.c)
target_link_libraries(graphics-jobs-wait-test PRIVATE graphics-wait-fixture)
target_compile_options(graphics-jobs-wait-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
add_test(NAME graphics-jobs-waits COMMAND graphics-jobs-wait-test)
set_tests_properties(graphics-jobs-waits PROPERTIES TIMEOUT 20)

# Session jobs: jobs that name no buffers and use every live mapping of their
# session. The test reads the session counters, which are private.
add_executable(graphics-session-job-test session_job_test.c)
target_link_libraries(graphics-session-job-test PRIVATE graphics-wait-fixture)
target_compile_options(graphics-session-job-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
add_test(NAME graphics-session-jobs COMMAND graphics-session-job-test)
set_tests_properties(graphics-session-jobs PROPERTIES TIMEOUT 20)

# The session handle of each session, and the end of a session whose client
# closed it (docs/display-session-end-design.md, stage 4).
add_executable(graphics-session-handle-test session_handle_test.c)
target_link_libraries(graphics-session-handle-test PRIVATE graphics-host-transport
    graphics-test-backend graphics-test-protocol graphics-wait-fixture)
target_compile_options(graphics-session-handle-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
add_test(NAME graphics-session-handle COMMAND graphics-session-handle-test)
set_tests_properties(graphics-session-handle PROPERTIES TIMEOUT 20)

add_executable(graphics-protocol-waits-test protocol_waits_test.c)
target_link_libraries(graphics-protocol-waits-test PRIVATE graphics-host-transport
    graphics-test-backend graphics-test-protocol graphics-wait-fixture)
target_compile_options(graphics-protocol-waits-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
# The test runs the work of another job in the middle of a reply's send.
target_link_options(graphics-protocol-waits-test PRIVATE -Wl,--wrap=gracht_server_respond)
add_test(NAME graphics-protocol-waits COMMAND graphics-protocol-waits-test)
set_tests_properties(graphics-protocol-waits PROPERTIES TIMEOUT 20)

# The V3D extension library, driven through a double of V3D hardware. The
# double reports real identity registers, records what Prepare receives and
# ends jobs after device ticks. It runs no command list.
add_subdirectory(${VALI_ROOT}/modules/graphics/v3d ${CMAKE_CURRENT_BINARY_DIR}/v3d)
target_compile_options(graphics-v3d PRIVATE -Wall -Wextra -Werror)
add_library(graphics-v3d-double STATIC v3d_double.c v3d_fixture.c)
target_link_libraries(graphics-v3d-double PUBLIC graphics-v3d graphics-wait-fixture)
target_compile_options(graphics-v3d-double PRIVATE -Wall -Wextra -Werror -UNDEBUG)

foreach(TEST describe command_list job retry session)
    string(REPLACE "_" "-" TEST_NAME ${TEST})
    add_executable(graphics-v3d-extension-${TEST_NAME}-test v3d_extension_${TEST}_test.c)
    target_link_libraries(graphics-v3d-extension-${TEST_NAME}-test PRIVATE graphics-v3d-double)
    target_compile_options(graphics-v3d-extension-${TEST_NAME}-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
    add_test(NAME graphics-v3d-extension-${TEST_NAME} COMMAND graphics-v3d-extension-${TEST_NAME}-test)
    set_tests_properties(graphics-v3d-extension-${TEST_NAME} PROPERTIES TIMEOUT 20)
endforeach()

# These two talk to the service over real connections.
foreach(TEST protocol message_size)
    string(REPLACE "_" "-" TEST_NAME ${TEST})
    add_executable(graphics-v3d-extension-${TEST_NAME}-test v3d_extension_${TEST}_test.c)
    target_link_libraries(graphics-v3d-extension-${TEST_NAME}-test PRIVATE graphics-v3d-double
        graphics-host-transport graphics-test-protocol)
    target_compile_options(graphics-v3d-extension-${TEST_NAME}-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
    add_test(NAME graphics-v3d-extension-${TEST_NAME} COMMAND graphics-v3d-extension-${TEST_NAME}-test)
    set_tests_properties(graphics-v3d-extension-${TEST_NAME} PROPERTIES TIMEOUT 20)
endforeach()

# The V3D hardware library (modules/graphics/v3d/hardware), built unchanged.
# It reaches the hardware only through DeviceIoRead, DeviceIoWrite and the DMA
# calls. Here those come from the register model (v3d_model.c) and the host
# DMA model (dma_host.c), which sits on the host SHM model.
# V3D_HARDWARE_DIR may point to a copy of the library's sources, so a mutation
# check can change the copy and leave the tree alone.
set(V3D_HARDWARE_DIR ${VALI_ROOT}/modules/graphics/v3d/hardware CACHE PATH "Sources of the V3D hardware library")
add_subdirectory(${V3D_HARDWARE_DIR} ${CMAKE_CURRENT_BINARY_DIR}/v3d-hardware)
# The DDK headers need the same host settings as the libos sources above.
target_include_directories(graphics-v3d-hardware PUBLIC ${VALI_ROOT}/librt/libddk/system/include)
target_compile_definitions(graphics-v3d-hardware PUBLIC TESTING "SERVICEAPI=static inline" SERVICEABI=)
target_compile_options(graphics-v3d-hardware PUBLIC -idirafter ${VALI_ROOT}/librt/libc/include -Derrno_t=int)
target_compile_options(graphics-v3d-hardware PRIVATE -Wall -Wextra -Werror)
# The hardware library links graphics-shm. Its libos SHM calls come from the
# host SHM model here, which must follow it on the link line.
target_link_libraries(ddk-graphics-shm PUBLIC graphics-host-shm)
add_library(graphics-v3d-model STATIC v3d_model.c dma_host.c)
target_link_libraries(graphics-v3d-model PUBLIC graphics-v3d-hardware graphics-host-shm)
target_compile_options(graphics-v3d-model PRIVATE -Wall -Wextra -Werror -UNDEBUG)
add_library(graphics-v3d-hardware-fixture STATIC v3d_hardware_fixture.c)
target_link_libraries(graphics-v3d-hardware-fixture PUBLIC graphics-v3d-model graphics-v3d-double ddk-graphics-shm
    graphics-view-client)
target_compile_options(graphics-v3d-hardware-fixture PRIVATE -Wall -Wextra -Werror -UNDEBUG)

foreach(TEST bring_up memory jobs reset dma storage session)
    string(REPLACE "_" "-" TEST_NAME ${TEST})
    add_executable(graphics-v3d-hardware-${TEST_NAME}-test v3d_hardware_${TEST}_test.c)
    target_link_libraries(graphics-v3d-hardware-${TEST_NAME}-test PRIVATE graphics-v3d-hardware-fixture)
    target_compile_options(graphics-v3d-hardware-${TEST_NAME}-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
    add_test(NAME graphics-v3d-hardware-${TEST_NAME} COMMAND graphics-v3d-hardware-${TEST_NAME}-test)
    set_tests_properties(graphics-v3d-hardware-${TEST_NAME} PROPERTIES TIMEOUT 60)
endforeach()

# The V3D module (modules/graphics/v3d/module). Its platform.c, interrupt.c,
# service.c and session_handle.c are built unchanged. The DDK calls the register and DMA
# models do not have come from the stand-ins in v3d_module_host.c. main.c
# needs the module runtime and is not built here. V3D_MODULE_DIR may point to
# a copy of the module's sources, so a mutation check can change the copy.
set(V3D_MODULE_DIR ${VALI_ROOT}/modules/graphics/v3d/module CACHE PATH "Sources of the V3D module")
# The kernel handle service of the session handles, which the bcm-display
# module uses too (modules/graphics/session-handle), built unchanged. Its
# kernel calls come from handle_host_os.c. SESSION_HANDLE_DIR may point to a
# copy of its sources.
set(SESSION_HANDLE_DIR ${VALI_ROOT}/librt/libddk/session-handle CACHE PATH "Sources of the session handle service")
add_subdirectory(${SESSION_HANDLE_DIR} ${CMAKE_CURRENT_BINARY_DIR}/session-handle)
target_include_directories(ddk-session-handle PRIVATE ${VALI_ROOT}/librt/libddk/system/include)
target_compile_definitions(ddk-session-handle PRIVATE TESTING "SERVICEAPI=static inline" SERVICEABI=)
# internal/_tls.h needs struct tm, and the queue wait needs the event flags of
# the Vali ioset.h. testing/include holds a stand-in with the same include
# guard that only declares the structure, so the Vali header comes first.
set(VALI_IOSET_OPTIONS "SHELL:-include time.h" "SHELL:-include ${VALI_ROOT}/librt/libc/include/ioset.h")
target_compile_options(ddk-session-handle PRIVATE -Wall -Wextra -Werror ${VALI_IOSET_OPTIONS}
    -idirafter ${VALI_ROOT}/librt/libc/include -Derrno_t=int)
target_link_libraries(ddk-session-handle PUBLIC graphics-host-shm)

add_library(graphics-v3d-module STATIC
    ${V3D_MODULE_DIR}/interrupt.c
    ${V3D_MODULE_DIR}/platform.c
    ${V3D_MODULE_DIR}/service.c
    ${V3D_MODULE_DIR}/session_handle.c)
target_include_directories(graphics-v3d-module PUBLIC ${V3D_MODULE_DIR})
target_link_libraries(graphics-v3d-module PUBLIC graphics-v3d-hardware ddk-graphics ddk-session-handle)
target_compile_options(graphics-v3d-module PRIVATE -Wall -Wextra -Werror)
add_library(graphics-v3d-module-fixture STATIC v3d_module_host.c v3d_module_fixture.c)
target_link_libraries(graphics-v3d-module-fixture PUBLIC graphics-v3d-module graphics-v3d-model
    graphics-v3d-double ddk-graphics-shm graphics-host-transport)
target_compile_options(graphics-v3d-module-fixture PRIVATE -Wall -Wextra -Werror -UNDEBUG)

foreach(TEST start interrupt service reset session)
    add_executable(graphics-v3d-module-${TEST}-test v3d_module_${TEST}_test.c)
    target_link_libraries(graphics-v3d-module-${TEST}-test PRIVATE graphics-v3d-module-fixture)
    target_compile_options(graphics-v3d-module-${TEST}-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
    add_test(NAME graphics-v3d-module-${TEST} COMMAND graphics-v3d-module-${TEST}-test)
    set_tests_properties(graphics-v3d-module-${TEST} PROPERTIES TIMEOUT 60)
endforeach()
# The service test makes the V3D protocol attach fail once through a wrapper.
target_link_options(graphics-v3d-module-service-test PRIVATE -Wl,--wrap=GraphicsV3dProtocolAttach)

# The V3D device layer of Mesa for Vali (librt/mesa/src/broadcom/vali), built
# for the host and run against this service core over real connections. The
# layer's own sources are compiled unchanged, except the Vali transport, which
# needs the Vali IPC link. The fixture supplies a transport of its own.
# V3D_VALI_DIR may point to a copy of the layer's sources, so a mutation check
# can change the copy and leave the tree alone. The clock and the driver
# search the layer shares with the display client (librt/mesa/src/vali) are
# compiled in as well, without vali_link.c, which needs the Vali IPC link.
# VALI_DIR may point to a copy of those sources.
set(MESA_ROOT ${VALI_ROOT}/librt/mesa)
set(V3D_VALI_DIR ${MESA_ROOT}/src/broadcom/vali CACHE PATH "Sources of Mesa's V3D device layer for Vali")
set(VALI_DIR ${MESA_ROOT}/src/vali CACHE PATH "Sources of Mesa's shared Vali client code")
add_library(graphics-v3d-vali STATIC
    ${V3D_VALI_DIR}/v3d_vali_buffer.c
    ${V3D_VALI_DIR}/v3d_vali_call.c
    ${V3D_VALI_DIR}/v3d_vali_completion.c
    ${V3D_VALI_DIR}/v3d_vali_convert.c
    ${V3D_VALI_DIR}/v3d_vali_device.c
    ${VALI_DIR}/vali_clock.c
    ${VALI_DIR}/vali_driver_search.c
    ${V3D_VALI_DIR}/v3d_vali_handles.c
    ${V3D_VALI_DIR}/v3d_vali_ioctl.c
    ${V3D_VALI_DIR}/v3d_vali_param.c
    ${V3D_VALI_DIR}/v3d_vali_service.c
    ${V3D_VALI_DIR}/v3d_vali_service_v3d.c
    ${V3D_VALI_DIR}/v3d_vali_submit.c
    ${V3D_VALI_DIR}/v3d_vali_sync_file.c
    ${V3D_VALI_DIR}/v3d_vali_syncobj.c)
add_dependencies(graphics-v3d-vali contract_servers)
# Mesa's headers are not held to this harness's warning rules, so they are
# system headers here. The layer's own headers are not.
target_include_directories(graphics-v3d-vali PUBLIC ${V3D_VALI_DIR} ${VALI_DIR})
target_include_directories(graphics-v3d-vali SYSTEM PUBLIC ${MESA_ROOT}/include ${MESA_ROOT}/src)
# Mesa's C11 thread and time functions use pthreads and clock_gettime on Linux.
target_compile_definitions(graphics-v3d-vali PUBLIC HAVE_PTHREAD HAVE_STRUCT_TIMESPEC)
target_link_libraries(graphics-v3d-vali PUBLIC graphics-clients graphics-host-shm graphics-v3d-vali-mesa)
target_compile_options(graphics-v3d-vali PRIVATE -Wall -Wextra -Werror)

# The few Mesa pieces the layer uses: C11 threads and time, and a logging
# stand-in. They are Mesa's code, so the warning rules of this harness do not
# apply to them.
add_library(graphics-v3d-vali-mesa STATIC
    ${MESA_ROOT}/src/c11/impl/threads_posix.c
    ${MESA_ROOT}/src/c11/impl/time.c
    v3d_vali_log.c)
target_include_directories(graphics-v3d-vali-mesa PUBLIC ${MESA_ROOT}/include ${MESA_ROOT}/src)
target_compile_definitions(graphics-v3d-vali-mesa PUBLIC HAVE_PTHREAD HAVE_STRUCT_TIMESPEC)
target_link_libraries(graphics-v3d-vali-mesa PUBLIC Threads::Threads)

add_library(graphics-v3d-vali-fixture STATIC v3d_vali_fixture.c)
target_link_libraries(graphics-v3d-vali-fixture PUBLIC graphics-v3d-vali graphics-host-transport
    graphics-test-backend graphics-test-protocol ddk-graphics-shm graphics-host-shm graphics-v3d-double
    graphics-v3d-model)
target_compile_options(graphics-v3d-vali-fixture PRIVATE -Wall -Wextra -Werror -UNDEBUG)
# The fixture writes wrong answers into five replies of the service, between
# the service and the wire. See V3DTestReplyFault in v3d_vali_fixture.h. It
# can set or clear feature bit 3 in the get_device reply (V3DTestViewsBit). It
# also copies what the layer sends with submit_cl and the completion it gets
# back, on the client side. See V3DTestSubmitRecord.
target_link_options(graphics-v3d-vali-fixture INTERFACE
    -Wl,--wrap=ctt_graphics_get_device_response
    -Wl,--wrap=ctt_graphics_open_response
    -Wl,--wrap=ctt_graphics_create_mapping_response
    -Wl,--wrap=ctt_graphics_export_buffer_view_response
    -Wl,--wrap=ctt_graphics_import_buffer_response
    -Wl,--wrap=ctt_graphics_wait_jobs_response
    -Wl,--wrap=ctt_graphics_wait_completion_response
    -Wl,--wrap=ctt_graphics_v3d_describe_gpu_response
    -Wl,--wrap=ctt_graphics_v3d_submit_cl
    -Wl,--wrap=ctt_graphics_v3d_submit_cl_result)

foreach(TEST device handles buffer sync sync_file param submit submit_lifetime many_buffers session wait
        cpu_access hardware import session_handle time_limit)
    string(REPLACE "_" "-" TEST_NAME ${TEST})
    add_executable(graphics-v3d-vali-${TEST_NAME}-test v3d_vali_${TEST}_test.c)
    target_link_libraries(graphics-v3d-vali-${TEST_NAME}-test PRIVATE graphics-v3d-vali-fixture)
    target_compile_options(graphics-v3d-vali-${TEST_NAME}-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
    add_test(NAME graphics-v3d-vali-${TEST_NAME} COMMAND graphics-v3d-vali-${TEST_NAME}-test)
    set_tests_properties(graphics-v3d-vali-${TEST_NAME} PROPERTIES TIMEOUT 60)
endforeach()

# The same test program once more, with the whole time limit of the layer (10
# seconds) in place of a short wait.
add_test(NAME graphics-v3d-vali-time-limit-full COMMAND graphics-v3d-vali-time-limit-test full)
set_tests_properties(graphics-v3d-vali-time-limit-full PROPERTIES TIMEOUT 60)

# The driver search that the layer and the display client share
# (librt/mesa/src/vali/vali_driver_search.c) against a stand-in for the device
# manager that serves the sys_device contract over a host socket. The test wraps the five sys_device client functions the search
# calls, to record their order and to make one of them fail.
add_library(graphics-v3d-vali-deviced STATIC v3d_vali_deviced.c
    ${GRAPHICS_GENERATED_DIR}/sys_device_service_server.c)
add_dependencies(graphics-v3d-vali-deviced contract_servers)
target_link_libraries(graphics-v3d-vali-deviced PUBLIC graphics-v3d-vali graphics-host-transport)
target_compile_options(graphics-v3d-vali-deviced PRIVATE -Wall -Wextra -Werror -UNDEBUG)
add_executable(graphics-v3d-vali-discovery-test v3d_vali_discovery_test.c)
target_link_libraries(graphics-v3d-vali-discovery-test PRIVATE graphics-v3d-vali-deviced graphics-v3d-vali-fixture)
target_compile_options(graphics-v3d-vali-discovery-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
target_link_options(graphics-v3d-vali-discovery-test PRIVATE
    -Wl,--wrap=sys_device_client_register
    -Wl,--wrap=sys_device_client_unregister
    -Wl,--wrap=sys_device_subscribe
    -Wl,--wrap=sys_device_unsubscribe
    -Wl,--wrap=sys_device_get_devices_by_protocol)
add_test(NAME graphics-v3d-vali-discovery COMMAND graphics-v3d-vali-discovery-test)
set_tests_properties(graphics-v3d-vali-discovery PROPERTIES TIMEOUT 60)

# The V3D driver's own decoder of the GPU parameters, compiled unchanged, so
# the parameter test checks the layer's answers the way the driver reads them.
# Mesa's build sets the byte order for util/u_endian.h, so this does too.
# v3d_vali_page_size.c stands in for util/os_misc.c, which the test does not build.
include(TestBigEndian)
test_big_endian(V3D_VALI_BIG_ENDIAN)
if(V3D_VALI_BIG_ENDIAN)
    set(V3D_VALI_LITTLE_ENDIAN 0)
else()
    set(V3D_VALI_LITTLE_ENDIAN 1)
endif()
add_library(graphics-v3d-vali-device-info STATIC
    ${MESA_ROOT}/src/broadcom/common/v3d_device_info.c
    v3d_vali_page_size.c)
target_include_directories(graphics-v3d-vali-device-info SYSTEM PUBLIC
    ${MESA_ROOT}/include ${MESA_ROOT}/src ${MESA_ROOT}/src/broadcom)
target_compile_definitions(graphics-v3d-vali-device-info PUBLIC
    UTIL_ARCH_LITTLE_ENDIAN=${V3D_VALI_LITTLE_ENDIAN}
    UTIL_ARCH_BIG_ENDIAN=${V3D_VALI_BIG_ENDIAN}
    HAVE_PTHREAD HAVE_STRUCT_TIMESPEC)
target_link_libraries(graphics-v3d-vali-device-info PUBLIC graphics-v3d-vali-mesa)
target_link_libraries(graphics-v3d-vali-param-test PRIVATE graphics-v3d-vali-device-info)

# The V3D board test program (testing/target/v3dtest). Its tests, their
# shared steps, the render lists and the triangle tables are built unchanged
# for the host. Its main file finds the driver through deviced and is not
# built here. V3D_TEST_DIR may point to a copy of the program's sources, so a
# mutation check can change the copy.
set(V3D_TEST_DIR ${VALI_ROOT}/testing/target/v3dtest CACHE PATH "Sources of the V3D board test program")
add_library(graphics-v3d-test-run STATIC
    ${V3D_TEST_DIR}/test_run.c
    ${V3D_TEST_DIR}/test_calls.c
    ${V3D_TEST_DIR}/test_views.c)
add_dependencies(graphics-v3d-test-run contract_servers)
target_include_directories(graphics-v3d-test-run PUBLIC ${V3D_TEST_DIR} ${VALI_ROOT}/librt/libddk/system/include)
target_compile_definitions(graphics-v3d-test-run PUBLIC TESTING "SERVICEAPI=static inline" SERVICEABI=)
target_compile_options(graphics-v3d-test-run PUBLIC -idirafter ${VALI_ROOT}/librt/libc/include -Derrno_t=int)
target_compile_options(graphics-v3d-test-run PRIVATE -Wall -Wextra -Werror)
target_link_libraries(graphics-v3d-test-run PUBLIC graphics-clients graphics-host-shm)

add_library(graphics-v3d-clear STATIC ${V3D_TEST_DIR}/clear.c ${V3D_TEST_DIR}/render_list.c)
target_compile_options(graphics-v3d-clear PRIVATE -Wall -Wextra -Werror)
target_link_libraries(graphics-v3d-clear PUBLIC graphics-v3d-test-run)

# The triangle tables, their loader, the tiled layout and the check of the
# picture. They need neither Gracht nor the driver.
add_library(graphics-v3d-triangle-tables STATIC
    ${V3D_TEST_DIR}/triangle_job_v42.c
    ${V3D_TEST_DIR}/triangle_job_v71.c
    ${V3D_TEST_DIR}/triangle_load.c
    ${V3D_TEST_DIR}/triangle_image.c
    ${V3D_TEST_DIR}/tiling.c)
target_include_directories(graphics-v3d-triangle-tables PUBLIC ${V3D_TEST_DIR})
target_compile_options(graphics-v3d-triangle-tables PRIVATE -Wall -Wextra -Werror)

add_library(graphics-v3d-triangle STATIC ${V3D_TEST_DIR}/triangle.c)
target_compile_options(graphics-v3d-triangle PRIVATE -Wall -Wextra -Werror)
target_link_libraries(graphics-v3d-triangle PUBLIC graphics-v3d-test-run graphics-v3d-triangle-tables)

add_library(graphics-v3d-reset STATIC ${V3D_TEST_DIR}/reset.c)
target_compile_options(graphics-v3d-reset PRIVATE -Wall -Wextra -Werror)
target_link_libraries(graphics-v3d-reset PUBLIC graphics-v3d-clear)

# The cache tests of the board test program: the view cache test and the two
# stale data tests. Their memory calls come from memory_host.c.
add_library(graphics-v3d-cache-tests STATIC ${V3D_TEST_DIR}/view_cache.c ${V3D_TEST_DIR}/stale.c)
target_compile_options(graphics-v3d-cache-tests PRIVATE -Wall -Wextra -Werror)
target_link_libraries(graphics-v3d-cache-tests PUBLIC graphics-v3d-clear)

# The session job tests of the board test program: the session clear test,
# the write-while-busy test and the many-buffers test. The session triangle
# test is the triangle test with another job form.
add_library(graphics-v3d-session-tests STATIC ${V3D_TEST_DIR}/session.c)
target_compile_options(graphics-v3d-session-tests PRIVATE -Wall -Wextra -Werror)
target_link_libraries(graphics-v3d-session-tests PUBLIC graphics-v3d-clear)

# The board test program's last line from the results of its eleven tests.
add_executable(graphics-v3d-test-verdict-test v3d_test_verdict_test.c)
target_link_libraries(graphics-v3d-test-verdict-test PRIVATE graphics-v3d-test-run)
target_compile_options(graphics-v3d-test-verdict-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
add_test(NAME graphics-v3d-test-verdict COMMAND graphics-v3d-test-verdict-test)
set_tests_properties(graphics-v3d-test-verdict PROPERTIES TIMEOUT 20)

# The same render lists packed by Mesa's packer, once for each GPU version.
# The pack headers come from Mesa's own generator and packet description, as
# in Mesa's build (src/broadcom/cle/meson.build).
set(V3D_CLEAR_PACK_DIR ${CMAKE_CURRENT_BINARY_DIR}/mesa-pack)
foreach(VERSION 42 71)
    set(PACK_HEADER ${V3D_CLEAR_PACK_DIR}/cle/v3d_packet_v${VERSION}_pack.h)
    add_custom_command(OUTPUT ${PACK_HEADER}
        COMMAND ${CMAKE_COMMAND} -E make_directory ${V3D_CLEAR_PACK_DIR}/cle
        COMMAND ${Python3_EXECUTABLE} ${MESA_ROOT}/src/broadcom/cle/gen_pack_header.py
            ${MESA_ROOT}/src/broadcom/cle/v3d_packet.xml ${VERSION} > ${PACK_HEADER}
        DEPENDS ${MESA_ROOT}/src/broadcom/cle/gen_pack_header.py ${MESA_ROOT}/src/broadcom/cle/v3d_packet.xml)
    add_library(graphics-v3d-clear-mesa${VERSION} STATIC v3d_clear_mesa.c ${PACK_HEADER})
    target_include_directories(graphics-v3d-clear-mesa${VERSION} SYSTEM PRIVATE
        ${V3D_CLEAR_PACK_DIR} ${MESA_ROOT}/include ${MESA_ROOT}/src ${MESA_ROOT}/src/broadcom)
    target_compile_definitions(graphics-v3d-clear-mesa${VERSION} PRIVATE V3D_VERSION=${VERSION}
        UTIL_ARCH_LITTLE_ENDIAN=${V3D_VALI_LITTLE_ENDIAN}
        UTIL_ARCH_BIG_ENDIAN=${V3D_VALI_BIG_ENDIAN})
    target_compile_options(graphics-v3d-clear-mesa${VERSION} PRIVATE -Wall -Wextra -Werror)
endforeach()

add_executable(graphics-v3d-clear-list-test v3d_clear_list_test.c)
target_link_libraries(graphics-v3d-clear-list-test PRIVATE graphics-v3d-reset graphics-v3d-clear graphics-v3d-clear-mesa42
    graphics-v3d-clear-mesa71)
target_compile_options(graphics-v3d-clear-list-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
add_test(NAME graphics-v3d-clear-list COMMAND graphics-v3d-clear-list-test)

# The board test program against the V3D module on the register model
# (v3d_program_fixture.h). The fixture changes one describe_gpu reply through
# a wrapper, to report an unknown GPU or a driver without session jobs, can
# lower the buffer limit that get_resource_limits answers, can change the GPU
# address of one create_mapping reply, and records the replies of the release
# operations, to check their order. It also records the program's
# create_buffer, submit_cl, wait_completion and export_buffer_view requests,
# the lines the program logs, and the device uses the hardware library begins
# and ends, to check that a job names its buffers with the right modes and
# that their uses cover it. It can clear feature bit 3 in the get_device
# reply, and counts the CPU access calls the program makes on its views.
add_library(graphics-v3d-program-fixture STATIC v3d_program_fixture.c)
target_link_libraries(graphics-v3d-program-fixture PUBLIC graphics-v3d-test-run graphics-v3d-module-fixture)
target_compile_options(graphics-v3d-program-fixture PRIVATE -Wall -Wextra -Werror -UNDEBUG)
target_link_options(graphics-v3d-program-fixture INTERFACE
    -Wl,--wrap=ctt_graphics_v3d_describe_gpu_response
    -Wl,--wrap=ctt_graphics_get_resource_limits_response
    -Wl,--wrap=ctt_graphics_release_completion_response
    -Wl,--wrap=ctt_graphics_release_mapping_response
    -Wl,--wrap=ctt_graphics_release_buffer_response
    -Wl,--wrap=ctt_graphics_release_context_response
    -Wl,--wrap=ctt_graphics_close_response
    -Wl,--wrap=ctt_graphics_create_buffer
    -Wl,--wrap=ctt_graphics_create_buffer_result
    -Wl,--wrap=ctt_graphics_create_mapping_response
    -Wl,--wrap=ctt_graphics_v3d_submit_cl
    -Wl,--wrap=ctt_graphics_wait_completion_result
    -Wl,--wrap=ctt_graphics_wait_completion
    -Wl,--wrap=OSSysLogWrite
    -Wl,--wrap=ctt_graphics_export_buffer_view
    -Wl,--wrap=DMABeginUse
    -Wl,--wrap=DMAEndUse
    -Wl,--wrap=ctt_graphics_get_device_response
    -Wl,--wrap=SHMAccessOpen
    -Wl,--wrap=SHMAccessBeginCpu
    -Wl,--wrap=SHMAccessEndCpu
    -Wl,--wrap=SHMAccessClose)

# The cache tests of the board test program against the V3D module on the
# register model, with the same fixture.
add_executable(graphics-v3d-cache-test v3d_cache_test.c)
target_link_libraries(graphics-v3d-cache-test PRIVATE graphics-v3d-cache-tests graphics-v3d-program-fixture)
target_compile_options(graphics-v3d-cache-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
add_test(NAME graphics-v3d-cache COMMAND graphics-v3d-cache-test)
set_tests_properties(graphics-v3d-cache PROPERTIES TIMEOUT 60)

# The session job tests of the board test program against the V3D module on
# the register model, with the same fixture.
add_executable(graphics-v3d-session-test v3d_session_test.c)
target_link_libraries(graphics-v3d-session-test PRIVATE graphics-v3d-session-tests graphics-v3d-program-fixture)
target_compile_options(graphics-v3d-session-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
add_test(NAME graphics-v3d-session COMMAND graphics-v3d-session-test)
set_tests_properties(graphics-v3d-session PROPERTIES TIMEOUT 60)

add_executable(graphics-v3d-clear-test v3d_clear_test.c)
target_link_libraries(graphics-v3d-clear-test PRIVATE graphics-v3d-clear graphics-v3d-program-fixture)
target_compile_options(graphics-v3d-clear-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
add_test(NAME graphics-v3d-clear COMMAND graphics-v3d-clear-test)

# The GPU part of the gpu-present mode of the display board test
# (testing/target/displaytest/gpu_present.c), built unchanged, against the V3D
# module on the register model with the same fixture. It uses the calls and
# the render list of the V3D board test. DISPLAY_TEST_DIR may point to a copy
# of the display board test's sources, so a mutation check can change it.
set(DISPLAY_TEST_DIR ${VALI_ROOT}/testing/target/displaytest CACHE PATH "Sources of the display board test program")
add_library(graphics-displaytest-gpu STATIC ${DISPLAY_TEST_DIR}/gpu_present.c ${V3D_TEST_DIR}/render_list.c)
target_include_directories(graphics-displaytest-gpu PUBLIC ${DISPLAY_TEST_DIR})
target_compile_options(graphics-displaytest-gpu PRIVATE -Wall -Wextra -Werror)
target_link_libraries(graphics-displaytest-gpu PUBLIC graphics-v3d-test-run)

add_executable(graphics-displaytest-gpu-test displaytest_gpu_test.c)
target_link_libraries(graphics-displaytest-gpu-test PRIVATE graphics-displaytest-gpu graphics-v3d-program-fixture)
target_compile_options(graphics-displaytest-gpu-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
add_test(NAME graphics-displaytest-gpu COMMAND graphics-displaytest-gpu-test)
set_tests_properties(graphics-displaytest-gpu PROPERTIES TIMEOUT 120)

# The steps of the session-end mode of the display board test
# (testing/target/displaytest/session_end.c), built unchanged against a
# script of their calls that stands in for processd, the child and the
# display module. The test supplies the log.
add_library(graphics-displaytest-session-end STATIC ${DISPLAY_TEST_DIR}/session_end.c)
target_include_directories(graphics-displaytest-session-end PUBLIC ${DISPLAY_TEST_DIR}
    ${VALI_ROOT}/librt/libddk/system/include)
target_compile_definitions(graphics-displaytest-session-end PUBLIC TESTING "SERVICEAPI=static inline" SERVICEABI=)
target_compile_options(graphics-displaytest-session-end PUBLIC -idirafter ${VALI_ROOT}/librt/libc/include)
target_compile_options(graphics-displaytest-session-end PRIVATE -Wall -Wextra -Werror)

add_executable(graphics-displaytest-session-end-test displaytest_session_end_test.c)
target_link_libraries(graphics-displaytest-session-end-test PRIVATE graphics-displaytest-session-end)
target_compile_options(graphics-displaytest-session-end-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
add_test(NAME graphics-displaytest-session-end COMMAND graphics-displaytest-session-end-test)
set_tests_properties(graphics-displaytest-session-end PROPERTIES TIMEOUT 20)

# How the display board test applies a state (testing/target/displaytest/apply.c),
# built unchanged against a model of the display module. The test supplies the log.
add_library(graphics-displaytest-apply STATIC ${DISPLAY_TEST_DIR}/apply.c)
target_include_directories(graphics-displaytest-apply PUBLIC ${DISPLAY_TEST_DIR}
    ${VALI_ROOT}/librt/libddk/system/include)
target_compile_definitions(graphics-displaytest-apply PUBLIC TESTING "SERVICEAPI=static inline" SERVICEABI=)
target_compile_options(graphics-displaytest-apply PUBLIC -idirafter ${VALI_ROOT}/librt/libc/include)
target_compile_options(graphics-displaytest-apply PRIVATE -Wall -Wextra -Werror)

add_executable(graphics-displaytest-apply-test displaytest_apply_test.c)
target_link_libraries(graphics-displaytest-apply-test PRIVATE graphics-displaytest-apply)
target_compile_options(graphics-displaytest-apply-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
add_test(NAME graphics-displaytest-apply COMMAND graphics-displaytest-apply-test)
set_tests_properties(graphics-displaytest-apply PROPERTIES TIMEOUT 20)

# The steps of the modes mode of the display board test
# (testing/target/displaytest/modes.c), built unchanged against a model of the
# display module. The test supplies the log.
add_library(graphics-displaytest-modes STATIC ${DISPLAY_TEST_DIR}/modes.c)
target_include_directories(graphics-displaytest-modes PUBLIC ${DISPLAY_TEST_DIR}
    ${VALI_ROOT}/librt/libddk/system/include)
target_compile_definitions(graphics-displaytest-modes PUBLIC TESTING "SERVICEAPI=static inline" SERVICEABI=)
target_compile_options(graphics-displaytest-modes PUBLIC -idirafter ${VALI_ROOT}/librt/libc/include)
target_compile_options(graphics-displaytest-modes PRIVATE -Wall -Wextra -Werror)

add_executable(graphics-displaytest-modes-test displaytest_modes_test.c)
target_link_libraries(graphics-displaytest-modes-test PRIVATE graphics-displaytest-modes)
target_compile_options(graphics-displaytest-modes-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
add_test(NAME graphics-displaytest-modes COMMAND graphics-displaytest-modes-test)
set_tests_properties(graphics-displaytest-modes PROPERTIES TIMEOUT 60)

# The steps of the hotplug mode of the display board test
# (testing/target/displaytest/hotplug.c), built unchanged against a model of the
# display module and of the HDMI cable. It paints with modes.c. The test supplies the
# log.
add_library(graphics-displaytest-hotplug STATIC ${DISPLAY_TEST_DIR}/hotplug.c)
target_compile_options(graphics-displaytest-hotplug PRIVATE -Wall -Wextra -Werror)
target_link_libraries(graphics-displaytest-hotplug PUBLIC graphics-displaytest-modes)

add_executable(graphics-displaytest-hotplug-test displaytest_hotplug_test.c)
target_link_libraries(graphics-displaytest-hotplug-test PRIVATE graphics-displaytest-hotplug)
target_compile_options(graphics-displaytest-hotplug-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
add_test(NAME graphics-displaytest-hotplug COMMAND graphics-displaytest-hotplug-test)
set_tests_properties(graphics-displaytest-hotplug PROPERTIES TIMEOUT 60)

# The steps of the console-back mode of the display board test
# (testing/target/displaytest/console_back.c), built unchanged against a model of the
# display module with a console. It paints with modes.c, and the test applies its states
# with apply.c, as the program does. The test supplies the log.
add_library(graphics-displaytest-console-back STATIC ${DISPLAY_TEST_DIR}/console_back.c)
target_compile_options(graphics-displaytest-console-back PRIVATE -Wall -Wextra -Werror)
target_link_libraries(graphics-displaytest-console-back PUBLIC graphics-displaytest-modes)

add_executable(graphics-displaytest-console-back-test displaytest_console_back_test.c)
target_link_libraries(graphics-displaytest-console-back-test PRIVATE graphics-displaytest-console-back
    graphics-displaytest-apply)
target_compile_options(graphics-displaytest-console-back-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
add_test(NAME graphics-displaytest-console-back COMMAND graphics-displaytest-console-back-test)
set_tests_properties(graphics-displaytest-console-back PROPERTIES TIMEOUT 60)

# The steps of the graphics-end mode of the display board test
# (testing/target/displaytest/graphics_end.c), built unchanged against the
# V3D module on the register model with the same fixture. The test stands in
# for processd and for the end of the child's process.
add_library(graphics-displaytest-graphics-end STATIC ${DISPLAY_TEST_DIR}/graphics_end.c)
target_compile_options(graphics-displaytest-graphics-end PRIVATE -Wall -Wextra -Werror)
target_link_libraries(graphics-displaytest-graphics-end PUBLIC graphics-displaytest-session-end graphics-v3d-test-run)

add_executable(graphics-displaytest-graphics-end-test displaytest_graphics_end_test.c)
target_link_libraries(graphics-displaytest-graphics-end-test PRIVATE graphics-displaytest-graphics-end
    graphics-v3d-program-fixture)
target_compile_options(graphics-displaytest-graphics-end-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
add_test(NAME graphics-displaytest-graphics-end COMMAND graphics-displaytest-graphics-end-test)
set_tests_properties(graphics-displaytest-graphics-end PROPERTIES TIMEOUT 60)

# The reset test of the board test program against the V3D module on the
# register model, with the same fixture.
add_executable(graphics-v3d-reset-test v3d_reset_test.c)
target_link_libraries(graphics-v3d-reset-test PRIVATE graphics-v3d-reset graphics-v3d-program-fixture)
target_compile_options(graphics-v3d-reset-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
add_test(NAME graphics-v3d-reset COMMAND graphics-v3d-reset-test)
set_tests_properties(graphics-v3d-reset PROPERTIES TIMEOUT 120)
set_tests_properties(graphics-v3d-clear-list graphics-v3d-clear PROPERTIES TIMEOUT 60)

# The triangle test of the board test program. graphics-v3d-triangle-tables
# checks the tables as checked in, the rules of a table and the loader, with
# no Mesa build. graphics-v3d-triangle-tiling compares the program's tiled
# layout with Mesa's own v3d_tiling.c, compiled for the host. Mesa's format
# header u_format_gen.h is generated the way Mesa's build makes it
# (src/util/format/meson.build), which needs Python's yaml module.
# graphics-v3d-triangle runs the test's steps against the V3D module on the
# register model, with a GPU stand-in that stores its picture through Mesa's
# tiling code.
add_executable(graphics-v3d-triangle-tables-test v3d_triangle_tables_test.c)
target_link_libraries(graphics-v3d-triangle-tables-test PRIVATE graphics-v3d-triangle-tables graphics-v3d-module)
target_compile_options(graphics-v3d-triangle-tables-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
add_test(NAME graphics-v3d-triangle-tables COMMAND graphics-v3d-triangle-tables-test)

set(V3D_TRIANGLE_FORMAT_DIR ${CMAKE_CURRENT_BINARY_DIR}/mesa-format)
set(V3D_TRIANGLE_FORMAT_HEADER ${V3D_TRIANGLE_FORMAT_DIR}/util/format/u_format_gen.h)
add_custom_command(OUTPUT ${V3D_TRIANGLE_FORMAT_HEADER}
    COMMAND ${CMAKE_COMMAND} -E make_directory ${V3D_TRIANGLE_FORMAT_DIR}/util/format
    COMMAND ${Python3_EXECUTABLE} ${MESA_ROOT}/src/util/format/u_format_table.py
        ${MESA_ROOT}/src/util/format/u_format.yaml --enums > ${V3D_TRIANGLE_FORMAT_HEADER}
    DEPENDS ${MESA_ROOT}/src/util/format/u_format_table.py ${MESA_ROOT}/src/util/format/u_format.yaml
        ${MESA_ROOT}/src/util/format/u_format_pack.py ${MESA_ROOT}/src/util/format/u_format_parse.py)
add_library(graphics-v3d-triangle-mesa STATIC
    v3d_triangle_tiling_mesa.c
    ${MESA_ROOT}/src/broadcom/common/v3d_tiling.c
    ${V3D_TRIANGLE_FORMAT_HEADER})
target_include_directories(graphics-v3d-triangle-mesa SYSTEM PRIVATE ${V3D_TRIANGLE_FORMAT_DIR}
    ${MESA_ROOT}/include ${MESA_ROOT}/src ${MESA_ROOT}/src/gallium/include ${MESA_ROOT}/src/broadcom)
target_compile_definitions(graphics-v3d-triangle-mesa PRIVATE HAVE_PTHREAD HAVE_STRUCT_TIMESPEC
    UTIL_ARCH_LITTLE_ENDIAN=${V3D_VALI_LITTLE_ENDIAN}
    UTIL_ARCH_BIG_ENDIAN=${V3D_VALI_BIG_ENDIAN})
set_source_files_properties(v3d_triangle_tiling_mesa.c PROPERTIES COMPILE_OPTIONS "-Wall;-Wextra;-Werror")

add_executable(graphics-v3d-triangle-tiling-test v3d_triangle_tiling_test.c)
target_link_libraries(graphics-v3d-triangle-tiling-test PRIVATE graphics-v3d-triangle-tables
    graphics-v3d-triangle-mesa)
target_compile_options(graphics-v3d-triangle-tiling-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
add_test(NAME graphics-v3d-triangle-tiling COMMAND graphics-v3d-triangle-tiling-test)

# The import of a grant token in Mesa's V3D driver: v3d_bufmgr.c and
# v3d_resource.c (librt/mesa/src/gallium/drivers/v3d), compiled for the host
# as if for Vali and run on the device layer against the service core. See
# v3d_vali_driver.h. V3D_DRIVER_DIR may point to a copy of the driver's
# sources, so a mutation check can change the copy and leave the tree alone.
# The Mesa pieces the two files use are built as they are. These files are
# Mesa's code, so the warning rules of this harness do not apply to them.
set(V3D_DRIVER_DIR ${MESA_ROOT}/src/gallium/drivers/v3d CACHE PATH "Sources of Mesa's V3D driver")
set(V3D_DRIVER_PACK_HEADER ${V3D_CLEAR_PACK_DIR}/broadcom/cle/v3d_packet_v42_pack.h)
add_custom_command(OUTPUT ${V3D_DRIVER_PACK_HEADER}
    COMMAND ${CMAKE_COMMAND} -E make_directory ${V3D_CLEAR_PACK_DIR}/broadcom/cle
    COMMAND ${Python3_EXECUTABLE} ${MESA_ROOT}/src/broadcom/cle/gen_pack_header.py
        ${MESA_ROOT}/src/broadcom/cle/v3d_packet.xml 42 > ${V3D_DRIVER_PACK_HEADER}
    DEPENDS ${MESA_ROOT}/src/broadcom/cle/gen_pack_header.py ${MESA_ROOT}/src/broadcom/cle/v3d_packet.xml)
add_library(graphics-v3d-vali-driver STATIC
    v3d_vali_driver.c
    ${V3D_DRIVER_PACK_HEADER}
    ${MESA_ROOT}/src/util/hash_table.c
    ${MESA_ROOT}/src/util/ralloc.c
    ${MESA_ROOT}/src/util/simple_mtx.c
    ${MESA_ROOT}/src/util/slab.c
    ${MESA_ROOT}/src/util/u_call_once.c
    ${MESA_ROOT}/src/util/u_hash_table.c
    ${MESA_ROOT}/src/gallium/auxiliary/util/u_resource.c)
# The library with Mesa's tiling code generates the format header.
add_dependencies(graphics-v3d-vali-driver graphics-v3d-triangle-mesa)
set_source_files_properties(v3d_vali_driver.c PROPERTIES
    COMPILE_DEFINITIONS DETECT_OS_VALI=1
    OBJECT_DEPENDS "${V3D_DRIVER_DIR}/v3d_bufmgr.c;${V3D_DRIVER_DIR}/v3d_resource.c")
set_target_properties(graphics-v3d-vali-driver PROPERTIES C_EXTENSIONS ON)
target_include_directories(graphics-v3d-vali-driver SYSTEM PRIVATE ${V3D_DRIVER_DIR}
    ${V3D_CLEAR_PACK_DIR} ${V3D_CLEAR_PACK_DIR}/broadcom ${V3D_TRIANGLE_FORMAT_DIR}
    ${MESA_ROOT}/include ${MESA_ROOT}/src ${MESA_ROOT}/src/gallium/include
    ${MESA_ROOT}/src/gallium/auxiliary ${MESA_ROOT}/src/broadcom)
target_compile_definitions(graphics-v3d-vali-driver PRIVATE USE_V3D_SIMULATOR=0
    UTIL_ARCH_LITTLE_ENDIAN=${V3D_VALI_LITTLE_ENDIAN}
    UTIL_ARCH_BIG_ENDIAN=${V3D_VALI_BIG_ENDIAN})
target_compile_options(graphics-v3d-vali-driver PRIVATE -UNDEBUG)
target_link_libraries(graphics-v3d-vali-driver PUBLIC graphics-v3d-vali PRIVATE graphics-v3d-triangle-mesa)
# Functions the driver code names and the test never reaches.
foreach(FUNCTION debug_describe_reference debug_describe_resource u_default_buffer_subdata
        u_default_texture_subdata u_default_transfer_flush_region u_printf_length
        util_resource_copy_region u_transfer_helper_create u_transfer_helper_resource_create
        u_transfer_helper_resource_destroy u_transfer_helper_transfer_flush_region
        u_transfer_helper_transfer_map u_transfer_helper_transfer_unmap _util_debug_message
        v3d42_create_texture_shader_state_bo v3d71_create_texture_shader_state_bo v3d_blit
        v3d_flag_dirty_sampler_state v3d_flush_jobs_reading_resource v3d_flush_jobs_writing_resource
        v3d_generate_mipmap)
    target_link_options(graphics-v3d-vali-driver INTERFACE -Wl,--defsym=${FUNCTION}=V3DDriverUnreached)
endforeach()

add_executable(graphics-v3d-vali-resource-test v3d_vali_resource_test.c)
target_link_libraries(graphics-v3d-vali-resource-test PRIVATE graphics-v3d-vali-driver graphics-v3d-vali-fixture)
target_compile_options(graphics-v3d-vali-resource-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
# The test makes one request of the driver fail before it reaches the layer.
target_link_options(graphics-v3d-vali-resource-test PRIVATE -Wl,--wrap=v3d_vali_ioctl)
add_test(NAME graphics-v3d-vali-resource COMMAND graphics-v3d-vali-resource-test)
set_tests_properties(graphics-v3d-vali-resource PROPERTIES TIMEOUT 60)

add_executable(graphics-v3d-triangle-test v3d_triangle_test.c)
target_link_libraries(graphics-v3d-triangle-test PRIVATE graphics-v3d-triangle graphics-v3d-program-fixture
    graphics-v3d-triangle-mesa)
target_compile_options(graphics-v3d-triangle-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
add_test(NAME graphics-v3d-triangle COMMAND graphics-v3d-triangle-test)
set_tests_properties(graphics-v3d-triangle-tables graphics-v3d-triangle-tiling graphics-v3d-triangle
    PROPERTIES TIMEOUT 60)

# The analysis of the triangle recorder (testing/v3drecord/record.py) on made
# up recordings, each with one broken rule. Needs no Mesa build.
add_test(NAME graphics-v3d-record-analysis
    COMMAND ${Python3_EXECUTABLE} ${VALI_ROOT}/testing/v3drecord/record_test.py)
set_tests_properties(graphics-v3d-record-analysis PROPERTIES TIMEOUT 60)

# Optional: record the triangle job again from a native Mesa build and
# compare the tables with the checked-in ones (testing/v3drecord/README.md).
# Off unless V3D_RECORD_MESA_BUILD names the build directory.
set(V3D_RECORD_MESA_BUILD "" CACHE PATH "Native Mesa build directory for graphics-v3d-triangle-record")
if(V3D_RECORD_MESA_BUILD)
    add_test(NAME graphics-v3d-triangle-record
        COMMAND ${Python3_EXECUTABLE} ${VALI_ROOT}/testing/v3drecord/record.py
            --mesa-build ${V3D_RECORD_MESA_BUILD} --work ${CMAKE_CURRENT_BINARY_DIR}/v3d-record --compare)
    set_tests_properties(graphics-v3d-triangle-record PROPERTIES TIMEOUT 600)
endif()
