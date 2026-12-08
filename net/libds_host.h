/**
 * The counter of libds_host.c: how many times a streambuffer call woke a
 * thread that sleeps on a pipe.
 */

#ifndef __NET_TEST_LIBDS_HOST_H__
#define __NET_TEST_LIBDS_HOST_H__

#include <stdatomic.h>

extern atomic_uint NetTestDsWakes;

#endif //!__NET_TEST_LIBDS_HOST_H__
