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
 * Host test of the interrupt gates on x86.
 *
 * It builds the table with the production IdtInitialize and reads it as the CPU does. Only the
 * vectors in g_open may be called by a program.
 *
 * It also runs the production _irq.s and enters through each vector as the int instruction of a
 * program does. That instruction never stores an error code. An entry that expects one then takes
 * the saved instruction pointer for the error code, and each value behind it is off by one place.
 * The handler does not return in that case, as the entry would load these wrong values. This is
 * the reason why such a vector must be closed.
 *
 * Each rule has a name. A broken rule prints one line, "FAIL <name>: ...".
 */
#include <x86/layout.h>
#include <arch/x86/arch.h>
#include <x86/gdt.h>
#include <x86/idt.h>
#include <x86/idt_stubs.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define VECTORS     256
#define RETURNED    0x5A5A5A5AU
#define SAVED_FLAGS 0x246U

#if defined(__i386__)
#define KERNEL_CALL
#define SAVED_ERROR 13 // Places of the values in the saved registers
#define SAVED_IP    14
#else
#define KERNEL_CALL __attribute__((ms_abi))
#define SAVED_ERROR 17
#define SAVED_IP    18
#endif

struct Entry {
    void (*Address)(void);
    int    HasError; // the entry expects an error code
};

// Made by the runner from the macros at the end of _irq.s.
#include "x86_gate_list.h"

// The vectors that a program may call.
static const int g_open[] = { INTERRUPT_SYSCALL };

idt_stub_t IdtStubs[IDT_DESCRIPTOR_COUNT];

// The table in idt.c. It is in no header.
#if defined(__i386__)
#define g_table Idtptr
#else
#define g_table g_idtTable
#endif
extern IdtObject_t g_table;

static int       g_failures;
static uintptr_t g_saved[4]; // the error code, the instruction pointer, the code segment and the flags
static int       g_handled;
static void*     g_leave[5];

#define EXPECT(rule, vector, condition) do { \
    if (!(condition)) { \
        g_failures++; \
        if (g_failures < 20) { \
            printf("FAIL %s: %d bits, vector %d: %s\n", rule, (int)sizeof(void*) * 8, vector, #condition); \
        } \
    } \
} while (0)

static int
__IsOpen(
    int vector)
{
    for (size_t i = 0; i < sizeof(g_open) / sizeof(g_open[0]); i++) {
        if (g_open[i] == vector) {
            return 1;
        }
    }
    return 0;
}

// ---- The entries ----

// The handlers of the kernel. They keep what the entry has saved and leave the entry, as its
// return may load wrong values.
static void
__Keep(
    const uintptr_t* context)
{
    memcpy(&g_saved[0], &context[SAVED_ERROR], sizeof(g_saved));
    g_handled++;
    __builtin_longjmp(g_leave, 1);
}

void KERNEL_CALL ExceptionEntry(uintptr_t* context) { __Keep(context); }
uintptr_t* KERNEL_CALL X86InterruptHandle(uintptr_t* context, uint32_t vector) { (void)vector; __Keep(context); return context; }
uintptr_t* KERNEL_CALL SyscallHandle(uintptr_t* context) { __Keep(context); return context; }

// Enters as the CPU does for an int instruction: the frame of an interrupt and no error code.
static __attribute__((noinline)) void
__CallVector(
    void (*address)(void))
{
    if (__builtin_setjmp(g_leave) != 0) {
        return;
    }
#if defined(__i386__)
    __asm__ __volatile__(
        "pushl %[stack]\n pushl %[stack]\n pushl %[flags]\n"
        "xorl %%eax, %%eax\n movw %%cs, %%ax\n pushl %%eax\n"
        "pushl %[ip]\n"
        "jmp *%[address]\n"
        : : [stack] "i" (0x77), [flags] "i" (SAVED_FLAGS), [ip] "i" (RETURNED), [address] "d" (address)
        : "eax", "memory");
#else
    __asm__ __volatile__(
        "andq $-16, %%rsp\n"
        "pushq %[stack]\n pushq %[stack]\n pushq %[flags]\n"
        "xorl %%ecx, %%ecx\n movw %%cs, %%cx\n pushq %%rcx\n"
        "pushq %[ip]\n"
        "jmp *%[address]\n"
        : : [stack] "i" (0x77), [flags] "i" (SAVED_FLAGS), [ip] "i" (RETURNED), [address] "d" (address)
        : "rcx", "memory");
#endif
    __builtin_unreachable();
}

// level is the one that the gate of the vector has in the table.
static void
__TestEntry(
    int vector,
    int level)
{
    uint16_t codeSegment;
    int      isShifted;

    __asm__("movw %%cs, %0" : "=r" (codeSegment));
    memset(&g_saved[0], 0, sizeof(g_saved));
    g_handled = 0;
    __CallVector(g_entries[vector].Address);
    EXPECT("entry", vector, g_handled == 1);

    // The return of the entry would load the code segment as instruction pointer, and the flags
    // of the program as code segment.
    isShifted = g_saved[0] == RETURNED && g_saved[1] == codeSegment && g_saved[2] == SAVED_FLAGS;
    EXPECT("shifted", vector, isShifted == g_entries[vector].HasError);
    if (!isShifted) {
        EXPECT("entry", vector, g_saved[0] == 0 && g_saved[1] == RETURNED && g_saved[2] == codeSegment &&
            g_saved[3] == SAVED_FLAGS);
    }

    // A program must never get such an entry to run.
    EXPECT("wrong-frame", vector, !(isShifted && level == 3));
}

// ---- The table ----

// Returns the level of the gate.
static int
__TestGate(
    int            vector,
    const uint8_t* gate)
{
    uintptr_t base;
    uintptr_t wanted = (uintptr_t)IdtStubs[vector];
    int       level = (gate[5] >> 5) & 3;
    int       type = gate[5] & 0x1F;
    int       wantedType = 0xE; // an interrupt gate, which turns interrupts off

#if defined(__i386__)
    base = gate[0] | (uintptr_t)gate[1] << 8 | (uintptr_t)gate[6] << 16 | (uintptr_t)gate[7] << 24;
    if (vector == INTERRUPT_SYSCALL) {
        wantedType = 0xF; // a trap gate, which leaves interrupts on
    }
#else
    uint32_t high;
    memcpy(&high, &gate[8], sizeof(high));
    base = gate[0] | (uintptr_t)gate[1] << 8 | (uintptr_t)gate[6] << 16 | (uintptr_t)gate[7] << 24 | (uintptr_t)high << 32;
#endif
    if (vector == INTERRUPT_SYSCALL) {
        wanted = (uintptr_t)syscall_entry;
    }

    EXPECT(__IsOpen(vector) ? "open" : "closed", vector, level == (__IsOpen(vector) ? 3 : 0));
    EXPECT("present", vector, gate[5] & 0x80);
    EXPECT("type", vector, type == wantedType);
    EXPECT("selector", vector, (gate[2] | gate[3] << 8) == GDT_KCODE_SEGMENT);
    EXPECT("address", vector, base == wanted);
    return level;
}

int
main(void)
{
    for (int i = 0; i < VECTORS; i++) {
        IdtStubs[i] = (idt_stub_t)g_entries[i].Address;
    }
    IdtInitialize();
    EXPECT("table", 0, g_table.Limit == VECTORS * sizeof(void*) * 2 - 1);
    for (int i = 0; i < VECTORS; i++) {
        __TestEntry(i, __TestGate(i, (const uint8_t*)g_table.Base + (size_t)i * sizeof(void*) * 2));
    }
    printf("%d bits: %d gates, %d open to programs, %d failures\n", (int)sizeof(void*) * 8, VECTORS,
           (int)(sizeof(g_open) / sizeof(g_open[0])), g_failures);
    return g_failures == 0 ? 0 : 1;
}

// The test has no table register to load.
void IdtInstall(void) { }
