cmake_minimum_required(VERSION 3.13.4)
project(vali-display-common C)
if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "The host transport fixture requires Linux abstract Unix sockets")
endif()
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
enable_testing()
find_package(Python3 REQUIRED COMPONENTS Interpreter)
find_package(Threads REQUIRED)

get_filename_component(VALI_ROOT ../../.. ABSOLUTE)
set(DISPLAY_GENERATED_DIR ${CMAKE_CURRENT_BINARY_DIR}/protocols)
file(MAKE_DIRECTORY ${DISPLAY_GENERATED_DIR})

# The real Gracht runtime of this tree, with its socket link and codecs.
set(GRACHT_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(GRACHT_C_BUILD_STATIC ON CACHE BOOL "" FORCE)
set(GRACHT_C_BUILD_SHARED ON CACHE BOOL "" FORCE)
add_subdirectory(${VALI_ROOT}/librt/libgracht ${CMAKE_CURRENT_BINARY_DIR}/gracht)
set(DISPLAY_GRACHT_TARGET gracht_static)

# The display contract, generated as the OS build does it. os/convert/grants.h
# includes the generated process service header, which defines the wire grant
# token, so that contract is generated too.
file(GLOB DISPLAY_GENERATOR_SOURCES CONFIGURE_DEPENDS
    ${VALI_ROOT}/librt/libgracht/generator/*.py
    ${VALI_ROOT}/librt/libgracht/generator/languages/*.py)
set(DISPLAY_BINDINGS "")
foreach(CONTRACT display process)
    if(CONTRACT STREQUAL "display")
        set(CONTRACT_INPUT ${VALI_ROOT}/protocols/contracts/display.gr)
        set(CONTRACT_PREFIX ctt_display)
    else()
        set(CONTRACT_INPUT ${VALI_ROOT}/protocols/process.gr)
        set(CONTRACT_PREFIX sys_process)
    endif()
    set(OUTPUTS
        ${DISPLAY_GENERATED_DIR}/${CONTRACT_PREFIX}_service.h
        ${DISPLAY_GENERATED_DIR}/${CONTRACT_PREFIX}_service_client.h
        ${DISPLAY_GENERATED_DIR}/${CONTRACT_PREFIX}_service_client.c
        ${DISPLAY_GENERATED_DIR}/${CONTRACT_PREFIX}_service_server.h
        ${DISPLAY_GENERATED_DIR}/${CONTRACT_PREFIX}_service_server.c)
    add_custom_command(OUTPUT ${OUTPUTS}
        COMMAND ${Python3_EXECUTABLE} ${VALI_ROOT}/librt/libgracht/generator/parser.py
            --service ${CONTRACT_INPUT}
            --out ${DISPLAY_GENERATED_DIR} --lang-c --client --server
        DEPENDS ${CONTRACT_INPUT}
            ${VALI_ROOT}/protocols/contracts/display_types.gr
            ${VALI_ROOT}/protocols/types.gr ${DISPLAY_GENERATOR_SOURCES})
    list(APPEND DISPLAY_BINDINGS ${OUTPUTS})
endforeach()
add_custom_target(contract_servers DEPENDS ${DISPLAY_BINDINGS})

# The real libos types with the host SAL and CRT definitions of testing/include.
include_directories(${VALI_ROOT}/testing/include ${VALI_ROOT}/librt/libos/include)

# DISPLAY_COMMON_DIR may point at a copy of the library's sources, so the
# mutation check of display_test.py can change the copy and leave the tree
# alone.
set(DISPLAY_COMMON_DIR ${VALI_ROOT}/modules/graphics/display-common CACHE PATH "Sources of display-common")
add_subdirectory(${DISPLAY_COMMON_DIR} ${CMAKE_CURRENT_BINARY_DIR}/display-common)

add_library(display-clients STATIC ${DISPLAY_GENERATED_DIR}/ctt_display_service_client.c)
set_source_files_properties(${DISPLAY_GENERATED_DIR}/ctt_display_service_client.c
    PROPERTIES COMPILE_OPTIONS "-Wno-unused-function;-Wno-unused-parameter;-Wno-sign-compare")
add_dependencies(display-clients contract_servers)
target_include_directories(display-clients SYSTEM PUBLIC ${DISPLAY_GENERATED_DIR})
target_link_libraries(display-clients PUBLIC gracht_static Threads::Threads)

# The test backend, the fake session handles, the module lock, the host transport and
# the client side of the tests.
add_library(display-test-fixture STATIC backend.c handles.c lock.c transport.c fixture.c log.c)
target_link_libraries(display-test-fixture PUBLIC display-common display-clients)
# The lock is checked where an answer leaves (lock.c).
target_link_options(display-test-fixture INTERFACE -Wl,--wrap=gracht_server_respond)

set(DISPLAY_TESTS sessions images states lifetime shares renders handles console no-console)
foreach(TEST ${DISPLAY_TESTS})
    string(REPLACE "-" "_" TEST_SOURCE ${TEST})
    add_executable(display-${TEST}-test ${TEST_SOURCE}_test.c)
    target_link_libraries(display-${TEST}-test PRIVATE display-test-fixture)
    add_test(NAME display-${TEST} COMMAND display-${TEST}-test)
    set_tests_properties(display-${TEST} PROPERTIES TIMEOUT 20)
    list(APPEND DISPLAY_TARGETS display-${TEST}-test)
endforeach()

# The display client of Mesa for Vali (librt/mesa/src/vali), built for the
# host and run against display-common over the fixture's socket. Its sources
# are compiled unchanged, except vali_display_link.c and vali_link.c, which
# need the Vali IPC link: mesa_transport.c supplies the transport, and
# os_host.c the libos calls the client makes. VALI_DIR may point at a copy of
# the sources, so the mutation check of display_test.py can change the copy.
set(MESA_ROOT ${VALI_ROOT}/librt/mesa)
set(VALI_DIR ${MESA_ROOT}/src/vali CACHE PATH "Sources of Mesa's shared Vali client code")
add_library(display-mesa-client STATIC
    ${VALI_DIR}/vali_clock.c
    ${VALI_DIR}/vali_display.c
    ${VALI_DIR}/vali_display_event.c
    ${VALI_DIR}/vali_display_service.c)
# Mesa's headers are not held to this harness's warning rules, so they are
# system headers here. The client's own headers are not.
target_include_directories(display-mesa-client PUBLIC ${VALI_DIR})
target_include_directories(display-mesa-client SYSTEM PUBLIC ${MESA_ROOT}/include ${MESA_ROOT}/src)
target_compile_definitions(display-mesa-client PUBLIC HAVE_PTHREAD HAVE_STRUCT_TIMESPEC)
target_link_libraries(display-mesa-client PUBLIC display-clients display-mesa-pieces)

# The Mesa pieces the client uses: its time functions, and the logging
# stand-in of the V3D device layer's tests, which counts the errors. They are
# not held to this harness's warning rules.
add_library(display-mesa-pieces STATIC
    ${MESA_ROOT}/src/c11/impl/time.c
    ${VALI_ROOT}/testing/graphics/v3d_vali_log.c)
target_include_directories(display-mesa-pieces PUBLIC ${MESA_ROOT}/include ${MESA_ROOT}/src)
target_compile_definitions(display-mesa-pieces PUBLIC HAVE_PTHREAD HAVE_STRUCT_TIMESPEC)

add_executable(display-mesa-client-test mesa_client_test.c mesa_transport.c os_host.c)
target_link_libraries(display-mesa-client-test PRIVATE display-test-fixture display-mesa-client)
# The subscribe rule of the Vali link (mesa_transport.h) and the reply of an
# older display module (mesa_client_test.c) sit between Gracht, the service
# and the wire.
target_link_options(display-mesa-client-test PRIVATE
    -Wl,--wrap=gracht_control_subscribe_invocation
    -Wl,--wrap=gracht_control_unsubscribe_invocation
    -Wl,--wrap=gracht_server_send_event
    -Wl,--wrap=DisplayProtocolDisconnected
    -Wl,--wrap=ctt_display_get_device_response)
add_test(NAME display-mesa-client COMMAND display-mesa-client-test)
set_tests_properties(display-mesa-client PROPERTIES TIMEOUT 60)
list(APPEND DISPLAY_TARGETS display-mesa-client-test)

foreach(TARGET display-common display-test-fixture display-mesa-client ${DISPLAY_TARGETS})
    target_compile_options(${TARGET} PRIVATE -Wall -Wextra -Werror)
endforeach()
# The tests check with assert, so Release builds must keep the assertions.
foreach(TARGET display-test-fixture ${DISPLAY_TARGETS})
    target_compile_options(${TARGET} PRIVATE -UNDEBUG)
endforeach()
