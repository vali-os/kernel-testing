/**
 * Copyright 2026, Philip Meulengracht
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
 * The host side of x86_zero_frame_test.c, see x86_zero_frame_host.h.
 *
 * An address without a translation is memory that cannot be accessed. The first access gives
 * a signal, and the handler maps the page of RAM that the page table entry names. The mapping
 * stays until HostUnmap, whatever happens to the entry.
 */
#define _GNU_SOURCE
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

#include "x86_zero_frame_host.h"

#define PAGE 4096

static int            g_ram;
static unsigned char* g_frames;
static unsigned char* g_pages;
static volatile int   g_mapped[HOST_PAGES];

static void
__Check(
    int         condition,
    const char* what)
{
    if (!condition) {
        perror(what);
        exit(3);
    }
}

void* HostFrame(int frame) { return g_frames + frame * PAGE; }
uintptr_t HostAddress(int page) { return (uintptr_t)g_pages + (uintptr_t)page * PAGE; }
int HostIsMapped(int page) { return g_mapped[page]; }

void
HostUnmap(
    int page)
{
    void* address = (void*)HostAddress(page);
    __Check(mmap(address, PAGE, PROT_NONE, MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) == address, "mmap");
    g_mapped[page] = 0;
}

static void
__OnFault(
    int        number,
    siginfo_t* info,
    void*      context)
{
    uintptr_t address = (uintptr_t)info->si_addr;
    int       page;
    int       frame;

    (void)number;
    (void)context;
    if (address < HostAddress(0) || address >= HostAddress(HOST_PAGES)) {
        printf("FAIL crash: an access to 0x%llx\n", (unsigned long long)address);
        fflush(NULL);
        _exit(1);
    }

    page = (int)((address - HostAddress(0)) / PAGE);
    frame = CoreReadsEntry(page);
    if (frame < 0 || g_mapped[page]) {
        _exit(1);
    }
    __Check(mmap((void*)HostAddress(page), PAGE, PROT_READ | PROT_WRITE, MAP_FIXED | MAP_SHARED, g_ram,
                 (off_t)frame * PAGE) != MAP_FAILED, "mmap");
    g_mapped[page] = 1;
}

void
HostStart(void)
{
    struct sigaction action = { 0 };

    g_ram = memfd_create("ram", 0);
    __Check(g_ram >= 0 && ftruncate(g_ram, HOST_FRAMES * PAGE) == 0, "memfd_create");
    g_frames = mmap(NULL, HOST_FRAMES * PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, g_ram, 0);
    g_pages = mmap(NULL, HOST_PAGES * PAGE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    __Check(g_frames != MAP_FAILED && g_pages != MAP_FAILED, "mmap");

    action.sa_sigaction = __OnFault;
    action.sa_flags = SA_SIGINFO;
    __Check(sigaction(SIGSEGV, &action, NULL) == 0, "sigaction");
}
