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
 * Host test of the interrupt table of AMD64 (kernel/arch/x86/descriptors/idt-x64.c).
 *
 * An entry of the table can name a stack for its handler, by a number from 1 to 7. The
 * CPU then loads the stack pointer from that place in the TSS, which belongs to the core.
 * It does so at every fault, also when the last one has not returned yet. A handler that
 * waits for a lock lets other threads run, and the next fault on the core would overwrite
 * its saved registers. So the page fault must have no such number.
 *
 * The test builds the table with the real IdtInitialize and reads it byte by byte, as the
 * CPU does. Each broken rule prints one line, "FAIL <name>: ...".
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <x86/layout.h>
#include <arch/x86/arch.h>
#include <x86/idt.h>
#include <x86/idt_stubs.h>

// The vectors that can meet a stack that is not usable. The numbers are from the manual.
#define VECTOR_DEBUG         1
#define VECTOR_NMI           2
#define VECTOR_DOUBLE_FAULT  8
#define VECTOR_PAGE_FAULT    14
#define VECTOR_MACHINE_CHECK 18

// An entry has 16 bytes: the address of the handler in bytes 0-1, 6-7 and 8-11, the segment
// in 2-3, the number of the stack in the lower three bits of byte 4, and the kind in byte 5.
#define ENTRY_SIZE      16
#define ENTRY_STACK     4
#define ENTRY_KIND      5
#define KIND_INTERRUPT  0x8E // present, interrupt gate
#define KIND_LEVEL      0x60 // who may call the gate, which x86_gate_test.c checks

extern IdtObject_t g_idtTable;

idt_stub_t IdtStubs[IDT_DESCRIPTOR_COUNT];

static int g_installs;
static int g_failures;

void IdtInstall(void) { g_installs++; }
void syscall_entry(void) { }

#define EXPECT(rule, condition, vector) do { \
    if (!(condition)) { \
        g_failures++; \
        printf("FAIL %s: vector %d: %s\n", rule, vector, #condition); \
    } \
} while (0)

static uint64_t
__HandlerOf(
    const uint8_t* entry)
{
    uint64_t address = 0;

    memcpy(&address, &entry[0], 2);
    memcpy((uint8_t*)&address + 2, &entry[6], 2);
    memcpy((uint8_t*)&address + 4, &entry[8], 4);
    return address;
}

int
main(void)
{
    static const int own[] = { VECTOR_DEBUG, VECTOR_NMI, VECTOR_DOUBLE_FAULT, VECTOR_MACHINE_CHECK };
    const uint8_t*   table;
    int              users[8] = { 0 };

    // Handler addresses that use all parts of an entry.
    for (int i = 0; i < IDT_DESCRIPTOR_COUNT; i++) {
        IdtStubs[i] = (idt_stub_t)(uintptr_t)(0xFFFF80C0DE001000ULL + (uint64_t)i * 0x10010ULL);
    }

    IdtInitialize();
    table = (const uint8_t*)g_idtTable.Base;
    EXPECT("table", g_installs == 1 && g_idtTable.Limit == IDT_DESCRIPTOR_COUNT * ENTRY_SIZE - 1, 0);

    for (int i = 0; i < IDT_DESCRIPTOR_COUNT; i++) {
        const uint8_t* entry = &table[i * ENTRY_SIZE];
        int            stack = entry[ENTRY_STACK];
        uint64_t       handler = i == INTERRUPT_SYSCALL ? (uint64_t)&syscall_entry : (uint64_t)IdtStubs[i];
        int            hasOwn = 0;

        for (int j = 0; j < 4; j++) {
            hasOwn |= own[j] == i;
        }
        EXPECT("table", __HandlerOf(entry) == handler && (entry[ENTRY_KIND] & ~KIND_LEVEL) == KIND_INTERRUPT, i);
        if (i == VECTOR_PAGE_FAULT) {
            EXPECT("page-fault", stack == 0, i);
        } else if (hasOwn) {
            // The CPU ignores the upper five bits, which must be zero.
            EXPECT("own-stack", stack >= 1 && stack <= 7, i);
        } else {
            EXPECT("thread-stack", stack == 0, i);
        }
        users[stack & 7]++;
    }

    // Two of these can happen inside each other, so none may share its stack.
    for (int i = 1; i < 8; i++) {
        EXPECT("shared-stack", users[i] <= 1, i);
    }

    printf("interrupt table of AMD64: %d vectors, %d failures\n", IDT_DESCRIPTOR_COUNT, g_failures);
    return g_failures == 0 ? 0 : 1;
}
