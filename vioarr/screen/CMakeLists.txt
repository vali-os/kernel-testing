cmake_minimum_required(VERSION 3.13.4)
project(vali-vioarr-screen C)
# The EGL screen of the Vioarr server and its display session (vioarr_screen_egl.c and
# vioarr_display_vali.c under core/engine/screen in the Vioarr checkout) on the machine of the
# EGL platform tests. See screen_test.py.
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)

get_filename_component(VALI_ROOT ../../.. ABSOLUTE)
set(VIOARR_ROOT "" CACHE PATH "The Vioarr checkout")
set(PROTOCOL_DIR "" CACHE PATH "The code that was generated from vioarr.gr and device.gr")
# Directories that each have a copy of the two files. Each one gets a program of its own, with the
# name of the directory.
set(SCREEN_DIRS "" CACHE STRING "Directories with a copy of the screen files")

# Mesa's EGL with the platform vali, the display client, display-common and the machine behind
# them. The tests of that directory are not built here.
add_subdirectory(${VALI_ROOT}/testing/egl-window ${CMAKE_CURRENT_BINARY_DIR}/egl-window EXCLUDE_FROM_ALL)

set(ENGINE_DIR ${VIOARR_ROOT}/core/engine)
include_directories(${VALI_ROOT}/testing/include ${VALI_ROOT}/librt/libos/include)
include_directories(${ENGINE_DIR} ${VALI_ROOT}/librt/libgracht/include)
include_directories(SYSTEM ${PROTOCOL_DIR})
add_compile_options(-Wall -Wextra -Werror -Wno-unused-function -UNDEBUG)

add_library(screen-test-parts STATIC screen_test.c ${ENGINE_DIR}/vioarr_region.c)
target_compile_definitions(screen-test-parts PRIVATE VIOARR_SCREEN_EGL VIOARR_GL_ES)
target_link_libraries(screen-test-parts PUBLIC egl-window-machine)

# The calls that screen_test.c puts itself in front of.
set(WRAPPED eglGetDisplay eglInitialize eglGetError eglBindAPI eglChooseConfig eglCreateContext
    eglCreateWindowSurface eglQuerySurface eglMakeCurrent eglSwapBuffers eglDestroySurface
    eglDestroyContext eglTerminate
    ctt_display_open ctt_display_open_result ctt_display_get_output ctt_display_get_output_result
    ctt_display_get_mode ctt_display_get_mode_result ctt_display_close ctt_display_close_result
    ctt_display_subscribe ctt_display_unsubscribe gracht_client_await_timeout)

# The display session waits with the mutex and the condition of usched. The machine has a stand-in
# for its own mutex under the same names, so these get other ones.
set(RENAMED usched_mtx_lock=screen_mtx_lock usched_mtx_unlock=screen_mtx_unlock
    usched_cnd_notify_all=screen_cnd_notify_all usched_cnd_timedwait=screen_cnd_timedwait
    usched_deadline_after_us=screen_deadline_after_us)

foreach(DIR ${SCREEN_DIRS})
    get_filename_component(NAME ${DIR} NAME)
    add_executable(${NAME} ${DIR}/vioarr_screen_egl.c ${DIR}/vioarr_display_vali.c)
    # The files name the headers of the engine from the directory below it.
    target_include_directories(${NAME} PRIVATE ${ENGINE_DIR}/screen)
    target_compile_definitions(${NAME} PRIVATE VIOARR_SCREEN_EGL VIOARR_GL_ES fprintf=screen_log ${RENAMED})
    target_compile_options(${NAME} PRIVATE -include ${VALI_ROOT}/testing/vioarr/engine_host.h)
    target_link_libraries(${NAME} PRIVATE screen-test-parts)
    foreach(FUNCTION ${WRAPPED})
        target_link_options(${NAME} PRIVATE -Wl,--wrap=${FUNCTION})
    endforeach()
endforeach()
