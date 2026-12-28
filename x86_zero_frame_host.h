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
 * What x86_zero_frame_test.c needs from the host (x86_zero_frame_host.c): the RAM, and a
 * core that remembers the translation of an address. The headers of the kernel and the ones
 * of the host do not fit into one file.
 */
#ifndef __X86_ZERO_FRAME_HOST_H__
#define __X86_ZERO_FRAME_HOST_H__

#include <stdint.h>

#define HOST_FRAMES 4
#define HOST_PAGES  2

// Prepares the RAM and the addresses. Ends the test on an error.
void HostStart(void);

// The address where the test looks at a page of RAM.
void* HostFrame(int frame);

// The kernel address with this number, and whether the core has a translation for it.
uintptr_t HostAddress(int page);
int       HostIsMapped(int page);

// The core forgets the translation of the address.
void HostUnmap(int page);

// The test reads the page table entry for an address. Returns the page of RAM, or -1.
int CoreReadsEntry(int page);

#endif //!__X86_ZERO_FRAME_HOST_H__
