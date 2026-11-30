// Build os/tls.h in its TESTING form and check the host stand-ins for the
// reserved slot table. tls_host_header_test.py compiles this with -Werror.
#include <os/tls.h>

int main(void)
{
    // There is no slot table on the host. A read gives the byte offset of
    // the slot, so slot 3 reads as 3 * sizeof(TLS_VALUE).
    if (__get_reserved(3) != 3 * sizeof(TLS_VALUE)) {
        return 1;
    }

    // A write is dropped and must not change what a later read returns.
    __set_reserved(3, 77);
    if (__get_reserved(3) != 3 * sizeof(TLS_VALUE)) {
        return 2;
    }
    return 0;
}
