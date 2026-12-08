/**
 * Host versions of the functions that libds takes from the C library of Vali
 * (ds/ds.h), for the tests that link librt/libds/streambuffer.c. The stack
 * worker never blocks on a pipe, so a wait is a failure. A wake is counted,
 * so a test can tell when the worker woke a client that sleeps on a pipe.
 */

#include "net_test.h"
#include "libds_host.h"
#include <ds/ds.h>
#include <stdatomic.h>

atomic_uint NetTestDsWakes;

void*
dsalloc(size_t size)
{
    return malloc(size);
}

void
dsfree(void* pointer)
{
    free(pointer);
}

void
dswarning(const char* fmt, ...)
{
    (void)fmt;
}

void
dserror(const char* fmt, ...)
{
    (void)fmt;
}

oserr_t
dswait(OSFutexParameters_t* parameters, OSAsyncContext_t* context)
{
    (void)parameters;
    (void)context;
    fprintf(stderr, "a streambuffer call tried to block in a host test\n");
    abort();
}

void
dswake(OSFutexParameters_t* parameters)
{
    (void)parameters;
    atomic_fetch_add(&NetTestDsWakes, 1);
}
