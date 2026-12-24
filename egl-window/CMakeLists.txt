cmake_minimum_required(VERSION 3.13.4)
project(vali-egl-window C)
# The EGL platform of Vali (librt/mesa/src/egl/drivers/dri2/platform_vali.c)
# on a Linux host. See README.md.
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
enable_testing()

get_filename_component(VALI_ROOT ../.. ABSOLUTE)
set(DISPLAY_HARNESS ${VALI_ROOT}/testing/graphics/display)
set(PROGRAM_DIR ${VALI_ROOT}/testing/target/gleswindow CACHE PATH "Sources of gleswindow")
set(DISPLAY_CLIENT_DIR ${VALI_ROOT}/testing/target/displayclient CACHE PATH
    "Display session code of the board test programs")

# The harness of display-common: the service with its test backend, the real
# display client of Mesa and the generated contract. Its own tests are not
# built here.
add_subdirectory(${DISPLAY_HARNESS} ${CMAKE_CURRENT_BINARY_DIR}/display EXCLUDE_FROM_ALL)

# The real libos types with the host SAL and CRT definitions of testing/include.
include_directories(${VALI_ROOT}/testing/include ${VALI_ROOT}/librt/libos/include)

set(MESA_ROOT ${VALI_ROOT}/librt/mesa)
# EGL_DIR may point at a copy of src/egl, so the mutation check of
# egl_window_test.py can change the copy and leave the tree alone.
set(EGL_DIR ${MESA_ROOT}/src/egl CACHE PATH "Sources of Mesa's EGL")

# The headers that Mesa's build generates for EGL.
find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(MESA_GENERATED ${CMAKE_CURRENT_BINARY_DIR}/mesa)
set(GLAPI_DIR ${MESA_ROOT}/src/mesa/glapi/glapi/gen)
file(MAKE_DIRECTORY ${MESA_GENERATED}/util/format)
file(WRITE ${MESA_GENERATED}/git_sha1.h "#define MESA_GIT_SHA1 \"\"\n")
add_custom_command(OUTPUT ${MESA_GENERATED}/util/format/u_format_gen.h
    COMMAND ${Python3_EXECUTABLE} -B ${MESA_ROOT}/src/util/format/u_format_table.py
        ${MESA_ROOT}/src/util/format/u_format.yaml --enums > ${MESA_GENERATED}/util/format/u_format_gen.h
    DEPENDS ${MESA_ROOT}/src/util/format/u_format_table.py ${MESA_ROOT}/src/util/format/u_format.yaml)
add_custom_command(OUTPUT ${MESA_GENERATED}/dispatch.h
    COMMAND ${Python3_EXECUTABLE} -B ${GLAPI_DIR}/gl_table.py
        -f ${GLAPI_DIR}/gl_and_es_API.xml -m dispatch > ${MESA_GENERATED}/dispatch.h
    DEPENDS ${GLAPI_DIR}/gl_table.py ${GLAPI_DIR}/gl_and_es_API.xml)
add_custom_target(mesa-headers DEPENDS
    ${MESA_GENERATED}/util/format/u_format_gen.h ${MESA_GENERATED}/dispatch.h)

# Mesa's EGL as the Vali build makes it: the core, the DRI2 driver and the
# platforms vali and surfaceless. The definitions are those of the Vali build
# where the sources ask for them.
add_library(egl-vali STATIC
    ${EGL_DIR}/main/eglapi.c
    ${EGL_DIR}/main/eglarray.c
    ${EGL_DIR}/main/eglconfig.c
    ${EGL_DIR}/main/eglconfigdebug.c
    ${EGL_DIR}/main/eglcontext.c
    ${EGL_DIR}/main/eglcurrent.c
    ${EGL_DIR}/main/egldevice.c
    ${EGL_DIR}/main/egldisplay.c
    ${EGL_DIR}/main/eglglobals.c
    ${EGL_DIR}/main/eglimage.c
    ${EGL_DIR}/main/egllog.c
    ${EGL_DIR}/main/eglsurface.c
    ${EGL_DIR}/main/eglsync.c
    ${EGL_DIR}/drivers/dri2/egl_dri2.c
    ${EGL_DIR}/drivers/dri2/platform_device.c
    ${EGL_DIR}/drivers/dri2/platform_surfaceless.c
    ${EGL_DIR}/drivers/dri2/platform_vali.c
    ${MESA_ROOT}/src/util/rwlock.c
    ${MESA_ROOT}/src/util/simple_mtx.c
    ${MESA_ROOT}/src/util/u_call_once.c
    util_standin.c)
set_target_properties(egl-vali PROPERTIES C_EXTENSIONS ON)
add_dependencies(egl-vali mesa-headers)
target_include_directories(egl-vali SYSTEM PUBLIC
    ${MESA_GENERATED} ${MESA_GENERATED}/util ${EGL_DIR} ${EGL_DIR}/main ${EGL_DIR}/drivers/dri2
    ${MESA_ROOT}/include ${MESA_ROOT}/src ${MESA_ROOT}/src/loader ${MESA_ROOT}/src/gallium/include
    ${MESA_ROOT}/src/gallium/auxiliary ${MESA_ROOT}/src/mesa ${MESA_ROOT}/src/gallium/frontends/dri)
target_compile_definitions(egl-vali PUBLIC
    _GNU_SOURCE DETECT_OS_VALI=1 HAVE_VALI_PLATFORM HAVE_SURFACELESS_PLATFORM
    _EGL_NATIVE_PLATFORM=_EGL_PLATFORM_VALI _GLAPI_DISPATCH_BY_CALL MESA_SYSTEM_HAS_KMS_DRM=0 MESA_DEBUG=0
    HAVE_DRI HAVE_OPENGL=0 HAVE_OPENGL_ES_1=0 HAVE_OPENGL_ES_2=1 USE_LIBGLVND=0 NO_REGEX
    HAVE_DLFCN_H HAVE_ENDIAN_H HAVE_STRTOK_R HAVE_POSIX_MEMALIGN HAVE_FUNC_ATTRIBUTE_PACKED
    HAVE___BUILTIN_FFS USE_GCC_ATOMIC_BUILTINS HAVE_THRD_CREATE)
target_link_libraries(egl-vali PUBLIC display-mesa-client)
set_source_files_properties(${EGL_DIR}/drivers/dri2/platform_vali.c PROPERTIES
    COMPILE_OPTIONS "-Wall;-Wextra;-Werror;-Wno-unused-parameter;-Wno-sign-compare")

# Functions that EGL names and no test reaches. A call stops the test.
foreach(FUNCTION dri2_create_from_texture dri2GalliumConfigQueryi dri2_query_compression_rates
        dri_client_wait_sync dri_create_fence dri_create_fence_fd
        dri_create_image_from_renderbuffer dri_destroy_fence dri_flush_drawable driGetConfigAttrib
        driGetDriInfoXML dri_get_drm_device_info dri_get_fence_fd dri_get_fence_from_cl_event
        dri_interop_export_object dri_interop_flush_objects dri_interop_query_device_info
        dri_query_compatible_render_only_device_fd dri_server_wait_sync dri_set_blob_cache_funcs
        dri_set_damage_region dri_set_tex_buffer2 loader_get_driver_for_fd loader_is_device_render_capable
        _mesa_glapi_get_dispatch _mesa_glapi_get_proc_address os_dupfd_cloexec os_get_page_size
        util_format_description)
    target_link_options(egl-vali INTERFACE -Wl,--defsym=${FUNCTION}=DriFrontendUnreached)
endforeach()

# The machine: the display service, the graphics jobs, the clock, and the
# stand-in of gallium_dri.dll.
add_library(egl-window-machine STATIC machine.c dri_frontend.c
    ${DISPLAY_HARNESS}/mesa_transport.c ${DISPLAY_HARNESS}/os_host.c)
# The transport reads the clock of the machine.
set_source_files_properties(${DISPLAY_HARNESS}/mesa_transport.c PROPERTIES
    COMPILE_OPTIONS "-include;${CMAKE_CURRENT_SOURCE_DIR}/machine_clock.h")
target_include_directories(egl-window-machine PUBLIC ${CMAKE_CURRENT_SOURCE_DIR} ${DISPLAY_HARNESS}
    ${VALI_ROOT}/modules/graphics/display-common)
target_link_libraries(egl-window-machine PUBLIC display-test-fixture egl-vali)
foreach(FUNCTION gracht_control_subscribe_invocation gracht_control_unsubscribe_invocation
        gracht_server_send_event DisplayProtocolDisconnected ctt_display_event_released_single
        vali_clock_now vali_display_read_event vali_display_create_image vali_display_share_image
        vali_display_attach_render_source vali_display_apply_state vali_display_present_rendered
        vali_display_release_image vali_display_close mesa_log)
    target_link_options(egl-window-machine INTERFACE -Wl,--wrap=${FUNCTION})
endforeach()

add_executable(egl-window-platform-test platform_test.c)
target_link_libraries(egl-window-platform-test PRIVATE egl-window-machine)
add_test(NAME egl-window-platform COMMAND egl-window-platform-test)

# The board program on the same machine, with a stand-in for GLES 2. Its display session
# is the real code. display_host.c stands in for deviced and the IPC client.
add_executable(egl-window-program-test program_test.c gl_standin.c display_host.c
    ${PROGRAM_DIR}/gleswindow.c ${PROGRAM_DIR}/window_scene.c ${PROGRAM_DIR}/display_mode.c
    ${DISPLAY_CLIENT_DIR}/display_session.c)
target_include_directories(egl-window-program-test PRIVATE ${PROGRAM_DIR} ${DISPLAY_CLIENT_DIR})
target_link_libraries(egl-window-program-test PRIVATE egl-window-machine m)
# internal/_utils.h declares GetGrachtClient.
target_compile_options(egl-window-program-test PRIVATE -idirafter ${VALI_ROOT}/librt/libc/include)
target_link_options(egl-window-program-test PRIVATE
    -Wl,--wrap=gracht_client_await_timeout -Wl,--wrap=GlesWindowReadMode)
add_test(NAME egl-window-program COMMAND egl-window-program-test)

# Drawing full pictures pixel by pixel takes most of the time of this test.
set_source_files_properties(gl_standin.c PROPERTIES COMPILE_OPTIONS "-O2")

# The program test draws many full pictures and takes over two minutes on a busy host.
set_tests_properties(egl-window-platform egl-window-program PROPERTIES TIMEOUT 600)
foreach(TARGET egl-window-machine egl-window-platform-test egl-window-program-test)
    set_target_properties(${TARGET} PROPERTIES C_EXTENSIONS ON)
    target_compile_options(${TARGET} PRIVATE -Wall -Wextra -Werror -UNDEBUG)
endforeach()
