# Compiles and links dmar-swap.efi. This runs at build time, as only the build of
# the loader knows where its EDK2 copy is.

# The path of a local EDK2 copy, or empty when CMake fetched it.
file(STRINGS "${LOADER_BUILD}/CMakeCache.txt" EDK2 REGEX "^FETCHCONTENT_SOURCE_DIR_EDK2:")
string(REGEX REPLACE "^[^=]*=" "" EDK2 "${EDK2}")
if (EDK2 STREQUAL "")
    set(EDK2 "${LOADER_BUILD}/_deps/edk2-src")
endif ()
if (NOT EXISTS "${EDK2}/MdePkg/Include/Uefi.h")
    message(FATAL_ERROR "No UEFI headers in ${EDK2}")
endif ()

execute_process(
    COMMAND "${COMPILER}" --target=x86_64-unknown-windows -std=gnu11 -ffreestanding -fno-stack-protector
        -mno-red-zone -mno-sse -O2 -Wall -Wextra -Werror
        -isystem "${EDK2}/MdePkg/Include" -isystem "${EDK2}/MdePkg/Include/X64"
        -nostdlib -fuse-ld=lld -Wl,-entry:DmarSwapMain -Wl,-subsystem:efi_application
        "${SOURCE}" -o "${OUTPUT}"
    RESULT_VARIABLE result
)
if (NOT "${result}" STREQUAL "0")
    message(FATAL_ERROR "Building ${OUTPUT} failed: ${result}")
endif ()
