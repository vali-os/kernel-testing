# The UEFI program that replaces the DMAR table of QEMU (main.c). It is one
# freestanding source file, so the compiler of the build makes it alone, with the
# headers of the EDK2 copy that the loader uses. No EDK2 build runs for it.
# testing/virtio_boot.py finds the result in this directory of the build.
include(ExternalProject)
ExternalProject_Get_Property(uefi BINARY_DIR)

add_custom_command(
    OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/dmar-swap.efi
    COMMAND ${CMAKE_COMMAND}
        -DCOMPILER=${CMAKE_C_COMPILER}
        -DLOADER_BUILD=${BINARY_DIR}
        -DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/main.c
        -DOUTPUT=${CMAKE_CURRENT_BINARY_DIR}/dmar-swap.efi
        -P ${CMAKE_CURRENT_SOURCE_DIR}/Build.cmake
    DEPENDS main.c Build.cmake
    VERBATIM
)
add_custom_target(dmar-swap ALL DEPENDS ${CMAKE_CURRENT_BINARY_DIR}/dmar-swap.efi)

# The build of the loader fetches EDK2.
add_dependencies(dmar-swap uefi)
