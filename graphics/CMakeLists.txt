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
foreach(CONTRACT graphics graphics_v3d graphics_test)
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
add_custom_target(contract_servers DEPENDS ${GRAPHICS_BINDINGS})

# Use the real libos types with the project's existing host SAL/CRT definitions.
# Keeping libc headers off this list lets host sockets use their native ABI.
include_directories(${VALI_ROOT}/testing/include ${VALI_ROOT}/librt/libos/include)
add_subdirectory(${VALI_ROOT}/modules/graphics/common ${CMAKE_CURRENT_BINARY_DIR}/common)
# Exercise the real libos dependency and fence implementations. OS futex/TLS and
# diagnostics use host shims; clients never receive writable fence storage.
add_library(graphics-host-sync STATIC
    ${VALI_ROOT}/librt/libos/fence_pool.c
    ${VALI_ROOT}/librt/libos/buffer_access.c
    ${VALI_ROOT}/librt/libos/fence_storage.c sync_host.c ../fence_test_logging.c)
target_include_directories(graphics-host-sync PRIVATE ${VALI_ROOT}/librt/libddk/include)
target_compile_options(graphics-host-sync PRIVATE
    -idirafter ${VALI_ROOT}/librt/libc/include -Derrno_t=int)
target_compile_definitions(graphics-host-sync PRIVATE TESTING "SERVICEAPI=static inline" SERVICEABI=)
target_link_libraries(graphics-core PUBLIC graphics-host-sync)
add_library(graphics-test-backend STATIC backend.c storage.c jobs.c gpu_memory.c)
target_link_libraries(graphics-test-backend PUBLIC graphics-core)

add_library(graphics-clients STATIC
    ${GRAPHICS_GENERATED_DIR}/ctt_graphics_service_client.c
    ${GRAPHICS_GENERATED_DIR}/ctt_graphics_v3d_service_client.c
    ${GRAPHICS_GENERATED_DIR}/ctt_graphics_test_service_client.c)
set_source_files_properties(
    ${GRAPHICS_GENERATED_DIR}/ctt_graphics_service_client.c
    ${GRAPHICS_GENERATED_DIR}/ctt_graphics_v3d_service_client.c
    ${GRAPHICS_GENERATED_DIR}/ctt_graphics_test_service_client.c
    ${GRAPHICS_GENERATED_DIR}/ctt_graphics_test_service_server.c
    PROPERTIES COMPILE_OPTIONS "-Wno-unused-function;-Wno-unused-parameter;-Wno-sign-compare")
add_dependencies(graphics-clients contract_servers)
target_include_directories(graphics-clients SYSTEM PUBLIC ${GRAPHICS_GENERATED_DIR})
target_link_libraries(graphics-clients PUBLIC gracht_static Threads::Threads)

add_library(graphics-test-protocol STATIC requests.c
    ${GRAPHICS_GENERATED_DIR}/ctt_graphics_test_service_server.c)
add_dependencies(graphics-test-protocol contract_servers)
target_link_libraries(graphics-test-protocol PUBLIC graphics-common graphics-test-backend)

add_library(graphics-host-transport STATIC transport.c)
target_link_libraries(graphics-host-transport PUBLIC graphics-common graphics-clients)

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

foreach(TARGET graphics-core graphics-common graphics-test-backend graphics-clients graphics-test-protocol graphics-host-sync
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
add_subdirectory(${VALI_ROOT}/modules/graphics/shm ${CMAKE_CURRENT_BINARY_DIR}/shm)
add_library(graphics-host-shm STATIC shm_host.c shm_host_tokens.c
    ${VALI_ROOT}/librt/libos/shm.c
    ${VALI_ROOT}/librt/libos/shm_access.c
    ${VALI_ROOT}/librt/libos/grants.c
    ${VALI_ROOT}/librt/libos/syscalls.c)
target_compile_options(graphics-host-shm PRIVATE
    -idirafter ${VALI_ROOT}/librt/libc/include -Derrno_t=int
    -Wall -Wextra -Werror -UNDEBUG)
target_compile_options(graphics-shm PRIVATE -Wall -Wextra -Werror)
target_link_libraries(graphics-host-shm PUBLIC graphics-host-sync)

add_executable(graphics-shm-test shm_test.c)
target_link_libraries(graphics-shm-test PRIVATE
    graphics-test-backend graphics-shm graphics-host-shm)
target_compile_options(graphics-shm-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
add_test(NAME graphics-shm COMMAND graphics-shm-test)
set_tests_properties(graphics-shm PROPERTIES TIMEOUT 20)

# The same wire/client test also runs with the native SHM storage adapter.
target_link_libraries(graphics-test-server PRIVATE graphics-shm graphics-host-shm)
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
    graphics-job-fixture graphics-shm graphics-view-client graphics-host-shm)
target_compile_options(graphics-client-view-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
add_test(NAME graphics-client-views COMMAND graphics-client-view-test)

add_executable(graphics-client-view-job-test client_view_job_test.c)
target_link_libraries(graphics-client-view-job-test PRIVATE
    graphics-job-fixture graphics-shm graphics-view-client graphics-host-shm)
target_compile_options(graphics-client-view-job-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
add_test(NAME graphics-client-view-jobs COMMAND graphics-client-view-job-test)

add_executable(graphics-protocol-client-views-test protocol_client_views_test.c)
target_link_libraries(graphics-protocol-client-views-test PRIVATE graphics-host-transport
    graphics-test-backend graphics-test-protocol graphics-shm graphics-view-client graphics-host-shm)
target_compile_options(graphics-protocol-client-views-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
add_test(NAME graphics-protocol-client-views COMMAND graphics-protocol-client-views-test)
set_tests_properties(graphics-client-views graphics-client-view-jobs graphics-protocol-client-views PROPERTIES TIMEOUT 20)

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

add_executable(graphics-protocol-waits-test protocol_waits_test.c)
target_link_libraries(graphics-protocol-waits-test PRIVATE graphics-host-transport
    graphics-test-backend graphics-test-protocol graphics-wait-fixture)
target_compile_options(graphics-protocol-waits-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
add_test(NAME graphics-protocol-waits COMMAND graphics-protocol-waits-test)
set_tests_properties(graphics-protocol-waits PROPERTIES TIMEOUT 20)

# The V3D device layer of Mesa for Vali (librt/mesa/src/broadcom/vali), built
# for the host and run against this service core over real connections. The
# layer's own sources are compiled unchanged, except the Vali transport, which
# needs the Vali IPC link. The fixture supplies a transport of its own.
set(MESA_ROOT ${VALI_ROOT}/librt/mesa)
set(V3D_VALI_DIR ${MESA_ROOT}/src/broadcom/vali)
add_library(graphics-v3d-vali STATIC
    ${V3D_VALI_DIR}/v3d_vali_buffer.c
    ${V3D_VALI_DIR}/v3d_vali_call.c
    ${V3D_VALI_DIR}/v3d_vali_completion.c
    ${V3D_VALI_DIR}/v3d_vali_convert.c
    ${V3D_VALI_DIR}/v3d_vali_device.c
    ${V3D_VALI_DIR}/v3d_vali_handles.c
    ${V3D_VALI_DIR}/v3d_vali_ioctl.c
    ${V3D_VALI_DIR}/v3d_vali_service.c
    ${V3D_VALI_DIR}/v3d_vali_sync_file.c
    ${V3D_VALI_DIR}/v3d_vali_syncobj.c)
add_dependencies(graphics-v3d-vali contract_servers)
# Mesa's headers are not held to this harness's warning rules, so they are
# system headers here. The layer's own headers are not.
target_include_directories(graphics-v3d-vali PUBLIC ${V3D_VALI_DIR})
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
    graphics-test-backend graphics-test-protocol graphics-shm graphics-host-shm)
target_compile_options(graphics-v3d-vali-fixture PRIVATE -Wall -Wextra -Werror -UNDEBUG)
# The fixture writes wrong answers into two replies of the service, between the
# service and the wire. See V3DTestReplyFault in v3d_vali_fixture.h.
target_link_options(graphics-v3d-vali-fixture INTERFACE
    -Wl,--wrap=ctt_graphics_create_mapping_response
    -Wl,--wrap=ctt_graphics_export_buffer_view_response)

foreach(TEST device handles buffer sync sync_file)
    string(REPLACE "_" "-" TEST_NAME ${TEST})
    add_executable(graphics-v3d-vali-${TEST_NAME}-test v3d_vali_${TEST}_test.c)
    target_link_libraries(graphics-v3d-vali-${TEST_NAME}-test PRIVATE graphics-v3d-vali-fixture)
    target_compile_options(graphics-v3d-vali-${TEST_NAME}-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
    add_test(NAME graphics-v3d-vali-${TEST_NAME} COMMAND graphics-v3d-vali-${TEST_NAME}-test)
    set_tests_properties(graphics-v3d-vali-${TEST_NAME} PROPERTIES TIMEOUT 60)
endforeach()
