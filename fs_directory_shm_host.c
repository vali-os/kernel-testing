// Backend service callbacks referenced by ValiFS startup are outside this
// reader fixture. Any call into storage or service dispatch must fail the test.
// The request for the size of an image file is answered in the test itself.
#include <stdlib.h>

void
usched_mtx_lock(void)
{
    abort();
}

void
usched_mtx_unlock(void)
{
    abort();
}

void
OSTransferFileAt(void)
{
    abort();
}

void
sys_file_transfer_absolute_result(void)
{
    abort();
}

void
SHMBuffer(void)
{
    abort();
}

void
FSStorageRead(void)
{
    abort();
}

