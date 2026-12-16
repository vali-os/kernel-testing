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

# The test backend, the host transport and the client side of the tests.
add_library(display-test-fixture STATIC backend.c transport.c fixture.c log.c)
target_link_libraries(display-test-fixture PUBLIC display-common display-clients)

set(DISPLAY_TESTS sessions images states lifetime)
foreach(TEST ${DISPLAY_TESTS})
    add_executable(display-${TEST}-test ${TEST}_test.c)
    target_link_libraries(display-${TEST}-test PRIVATE display-test-fixture)
    add_test(NAME display-${TEST} COMMAND display-${TEST}-test)
    set_tests_properties(display-${TEST} PROPERTIES TIMEOUT 20)
    list(APPEND DISPLAY_TARGETS display-${TEST}-test)
endforeach()

foreach(TARGET display-common display-test-fixture ${DISPLAY_TARGETS})
    target_compile_options(${TARGET} PRIVATE -Wall -Wextra -Werror)
endforeach()
# The tests check with assert, so Release builds must keep the assertions.
foreach(TARGET display-test-fixture ${DISPLAY_TARGETS})
    target_compile_options(${TARGET} PRIVATE -UNDEBUG)
endforeach()
