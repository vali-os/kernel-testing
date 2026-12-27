/**
 * Copyright, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation ? , either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 *
 *
 * Host pages for libc_malloc_unmap_test.c. The test is built with Vali's
 * headers, so the calls that need the headers of the host live here.
 */

#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>

static void
__OnFault(
    int        signalNumber,
    siginfo_t* information,
    void*      context)
{
    (void)signalNumber;
    (void)context;
    printf("access to a page that is not mapped: %p\n", information->si_addr);
    fflush(stdout);
    abort();
}

// Reserves an address range without access. An access to a page of it stops the
// test until HostSetAccess allows it.
void*
HostReserve(
    size_t length)
{
    struct sigaction action = { .sa_sigaction = __OnFault, .sa_flags = SA_SIGINFO };
    void*            base;

    if (sigemptyset(&action.sa_mask) || sigaction(SIGSEGV, &action, NULL)) {
        perror("sigaction");
        abort();
    }

    base = mmap(NULL, length, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (base == MAP_FAILED) {
        perror("mmap");
        abort();
    }
    return base;
}

void
HostSetAccess(
    void*  address,
    size_t length,
    int    accessible)
{
    if (mprotect(address, length, accessible ? PROT_READ | PROT_WRITE : PROT_NONE)) {
        perror("mprotect");
        abort();
    }
}
