cmake_minimum_required(VERSION 3.13.4)
project(vali-syslogd-display C)
# syslogd with a display driver on a Linux host, see machine.h. syslogd_test.py builds and
# runs it.
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)
find_package(Python3 REQUIRED COMPONENTS Interpreter)

get_filename_component(VALI_ROOT ../.. ABSOLUTE)
set(DISPLAY_HARNESS ${VALI_ROOT}/testing/graphics/display)
# SYSLOGD_DIR may point at a copy of the sources, so the mutation check of syslogd_test.py
# can change the copy and leave the tree alone.
set(SYSLOGD_DIR ${VALI_ROOT}/services/syslogd CACHE PATH "Sources of syslogd")

# The harness of display-common: the service with its test backend and the generated
# contract. Its own tests are not built here.
add_subdirectory(${DISPLAY_HARNESS} ${CMAKE_CURRENT_BINARY_DIR}/display EXCLUDE_FROM_ALL)

# The headers of the other contracts syslogd uses. The machine stands in for their calls.
set(CONTRACT_HEADERS ${CMAKE_CURRENT_BINARY_DIR}/contracts)
file(MAKE_DIRECTORY ${CONTRACT_HEADERS})
foreach(CONTRACT device contracts/serial syslog)
    set(SIDE --client)
    if(CONTRACT STREQUAL "syslog")
        set(SIDE --server)
    endif()
    execute_process(COMMAND ${Python3_EXECUTABLE} ${VALI_ROOT}/librt/libgracht/generator/parser.py
        --service ${VALI_ROOT}/protocols/${CONTRACT}.gr --out ${CONTRACT_HEADERS} --lang-c ${SIDE}
        RESULT_VARIABLE GENERATED OUTPUT_QUIET)
    if(NOT GENERATED EQUAL 0)
        message(FATAL_ERROR "generating the contract ${CONTRACT} failed")
    endif()
endforeach()

set(SYSLOGD_SOURCES console/console.c console/fb.c console/font.c console/text.c
    main.c reader.c screen.c screen_session.c serial.c)
list(TRANSFORM SYSLOGD_SOURCES PREPEND ${SYSLOGD_DIR}/)

# The text grid decodes UTF-8 with libds. Its generated tables are not held to the
# warning rules.
set(LIBDS_UNICODE ${VALI_ROOT}/librt/libds/mstring/unicode)
add_library(syslogd-libds OBJECT ${LIBDS_UNICODE}/mstr_unicode.c ${LIBDS_UNICODE}/mstr_conv.c
    ${LIBDS_UNICODE}/mstr_digits.c ${LIBDS_UNICODE}/mstr_props.c)
target_include_directories(syslogd-libds PRIVATE ${VALI_ROOT}/librt/libds/include)
target_compile_options(syslogd-libds PRIVATE -w)

add_executable(syslogd-display-test display_test.c machine.c caller.c jobs.c
    ${DISPLAY_HARNESS}/os_host.c ${SYSLOGD_SOURCES} $<TARGET_OBJECTS:syslogd-libds>)
target_include_directories(syslogd-display-test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR} ${DISPLAY_HARNESS} ${SYSLOGD_DIR}
    ${VALI_ROOT}/testing/include ${VALI_ROOT}/librt/libos/include
    ${VALI_ROOT}/librt/libddk/system/include ${VALI_ROOT}/librt/libds/include)
target_include_directories(syslogd-display-test SYSTEM PRIVATE ${CONTRACT_HEADERS})
target_compile_definitions(syslogd-display-test PRIVATE VALI TESTING)
target_compile_options(syslogd-display-test PRIVATE "-DSERVICEAPI=static inline" "-DSERVICEABI="
    -Wall -Wextra -Werror -Wno-unused-parameter -UNDEBUG -idirafter ${VALI_ROOT}/librt/libc/include)
# main.c reads the capabilities of a caller, which only an identity of Vali has.
set_source_files_properties(caller.c ${SYSLOGD_DIR}/main.c PROPERTIES COMPILE_DEFINITIONS MOLLENOS)
target_link_libraries(syslogd-display-test PRIVATE display-test-fixture)
foreach(FUNCTION usched_mtx_lock ctt_display_client_register gracht_control_subscribe_invocation
        gracht_server_send_event gracht_client_invoke gracht_client_await_timeout gracht_client_await
        gracht_client_get_status gracht_server_register_protocol gracht_server_get_security_context
        OSHandleRelease ctt_display_create_image_result
        ctt_display_release_image_result ctt_display_update_rows)
    target_link_options(syslogd-display-test PRIVATE -Wl,--wrap=${FUNCTION})
endforeach()
