// Host stand-in for the usched condition wait that the userspace OS layer of
// ACPICA (osvaliuxf.c) and deviced's AML thread (namespace.c) call. On Vali, cnd_t is struct usched_cnd and
// <threads.h> declares usched_cnd_timedwait. On the host, cnd_t is the C
// library's, so osl_user_test.py adds this header to every file built with
// its STRICT flags (-include), and osl_host_usched.c implements the call.
#ifndef __OSL_HOST_USCHED_H__
#define __OSL_HOST_USCHED_H__

#include <threads.h>
#include <time.h>

// The usched header of the condition (os/usched/cond.h) declares the same
// call for struct usched_cnd, which would clash with the one below. deviced
// headers that a host build includes, such as dependency/consumer/consumer.h,
// only pass struct usched_cnd by pointer. So the header is kept out of these
// builds, and the structure is only declared.
#define __OS_USCHED_COND_H__
struct usched_cnd;

// Waits on cond until it is signalled or until the absolute TIME_MONOTONIC
// time until has passed. Returns 0 when signalled, or -1 with errno ETIME
// when the time passed. The mutex is held again in both cases.
int usched_cnd_timedwait(cnd_t* cond, mtx_t* mutex, const struct timespec* until);

#endif //!__OSL_HOST_USCHED_H__
