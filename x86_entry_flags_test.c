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
 * Host test of the CPU flags at the entries of the kernel on x86.
 *
 * The production _irq.s runs in this program. The test plays the CPU: it stores the frame of an
 * interrupt on the stack and jumps to the entry, with the direction flag of the program set. The
 * C handlers of the kernel are replaced. Each checks that the flag is clear, copies with a string
 * instruction as compiled code does, and returns. The entry then returns to the test with IRET.
 *
 * Each rule has a name. A broken rule prints one line, "FAIL <name>: ...".
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define FLAG_DIRECTION 0x400
#define FLAG_FIXED     0x2
#define FLAG_CARRY     0x1

#if defined(__i386__)
#define KERNEL_CALL
#else
#define KERNEL_CALL __attribute__((ms_abi))
#endif

enum EntryKind { ENTRY_EXCEPTION, ENTRY_INTERRUPT, ENTRY_SYSCALL };

struct Entry {
    void        (*Address)(void);
    enum EntryKind Kind;
    int            Number;   // of the vector
    int            HasError; // the CPU stores an error code
};

// Made by the runner from the macros at the end of _irq.s.
#include "x86_entry_flags_list.h"

static int            g_calls[3];
static int            g_failures;
static uintptr_t      g_flags;    // of the CPU when the handler was called
static uintptr_t      g_savedFlags;
static uint8_t        g_source[64], g_target[3 * 64];
static const char*    g_kinds[] = { "exception", "interrupt", "system call" };

#define EXPECT(rule, entry, condition) do { \
    if (!(condition)) { \
        g_failures++; \
        if (g_failures < 20) { \
            printf("FAIL %s: %d bits, %s, vector %d: %s\n", rule, (int)sizeof(void*) * 8, g_kinds[(entry)->Kind], \
                   (entry)->Number, #condition); \
        } \
    } \
} while (0)

// What each handler does. The flags are read first, before anything can change them.
static __attribute__((always_inline)) inline void
__Handle(
    enum EntryKind   kind,
    const uintptr_t* context)
{
    void*       target = &g_target[64];
    const void* source = &g_source[0];
    uintptr_t   count = sizeof(g_source) / sizeof(uintptr_t);

#if defined(__i386__)
    __asm__ __volatile__("pushfl\n popl %0\n rep movsl\n" : "=&r" (g_flags), "+D" (target), "+S" (source), "+c" (count) : : "memory");
    g_savedFlags = context[16];
#else
    __asm__ __volatile__("pushfq\n popq %0\n rep movsq\n" : "=&r" (g_flags), "+D" (target), "+S" (source), "+c" (count) : : "memory");
    g_savedFlags = context[20];
#endif
    __asm__ __volatile__("cld");
    g_calls[kind]++;
}

void KERNEL_CALL ExceptionEntry(uintptr_t* context) { __Handle(ENTRY_EXCEPTION, context); }
uintptr_t* KERNEL_CALL X86InterruptHandle(uintptr_t* context, uint32_t vector)
{ (void)vector; __Handle(ENTRY_INTERRUPT, context); return context; }
uintptr_t* KERNEL_CALL SyscallHandle(uintptr_t* context) { __Handle(ENTRY_SYSCALL, context); return context; }

// Enters the kernel as the CPU does. Returns the flags that the program has afterwards.
static __attribute__((noinline)) uintptr_t
__Enter(
    const struct Entry* entry,
    uintptr_t           flags)
{
    uintptr_t result;

#if defined(__i386__)
    __asm__ __volatile__(
        "pushl %[flags]\n"
        "xorl %%eax, %%eax\n movw %%cs, %%ax\n pushl %%eax\n"
        "pushl $1f\n"
        "testl %[error], %[error]\n jz 2f\n pushl $0\n"
        "2: std\n"
        "jmp *%[address]\n"
        "1: pushfl\n popl %%eax\n cld\n"
        : "=&a" (result)
        : [flags] "S" (flags), [error] "D" (entry->HasError), [address] "d" (entry->Address)
        : "ecx", "memory", "cc");
#else
    __asm__ __volatile__(
        "movq %%rsp, %%rax\n"
        "andq $-16, %%rsp\n"
        "xorl %%ecx, %%ecx\n movw %%ss, %%cx\n pushq %%rcx\n"
        "pushq %%rax\n"
        "pushq %[flags]\n"
        "movw %%cs, %%cx\n pushq %%rcx\n"
        "leaq 1f(%%rip), %%rcx\n pushq %%rcx\n"
        "testl %[error], %[error]\n jz 2f\n pushq $0\n"
        "2: std\n"
        "jmp *%[address]\n"
        "1: pushfq\n popq %%rax\n cld\n"
        : "=&a" (result)
        : [flags] "S" (flags), [error] "D" (entry->HasError), [address] "d" (entry->Address)
        : "rcx", "r8", "r9", "r10", "r11", "memory", "cc");
#endif
    return result;
}

static void
__TestEntry(
    const struct Entry* entry,
    uintptr_t           programFlag)
{
    uintptr_t flags = FLAG_FIXED | FLAG_CARRY | programFlag;
    uintptr_t returned;
    int       calls = g_calls[entry->Kind];
    int       isRight = 1;

    memset(g_target, 0xEE, sizeof(g_target));
    returned = __Enter(entry, flags);

    EXPECT("called", entry, g_calls[entry->Kind] == calls + 1);
    EXPECT("flag", entry, !(g_flags & FLAG_DIRECTION));

    // The copy lies where it belongs, and nothing before it was written.
    isRight = memcmp(&g_target[64], g_source, sizeof(g_source)) == 0;
    for (size_t i = 0; i < 64; i++) {
        isRight &= g_target[i] == 0xEE && g_target[128 + i] == 0xEE;
    }
    EXPECT("copy", entry, isRight);

    // The flag belongs to the program, which gets it back.
    EXPECT("program", entry, (g_savedFlags & FLAG_DIRECTION) == programFlag);
    EXPECT("program", entry, (returned & (FLAG_DIRECTION | FLAG_CARRY)) == (programFlag | FLAG_CARRY));
}

int
main(void)
{
    int count = (int)(sizeof(g_entries) / sizeof(g_entries[0]));

    for (size_t i = 0; i < sizeof(g_source); i++) {
        g_source[i] = (uint8_t)(i + 1);
    }
    for (int i = 0; i < count; i++) {
        __TestEntry(&g_entries[i], FLAG_DIRECTION);
        __TestEntry(&g_entries[i], 0);
    }
    printf("%d bits: %d entries, %d exceptions, %d interrupts and %d system calls, %d failures\n", (int)sizeof(void*) * 8,
           count, g_calls[ENTRY_EXCEPTION], g_calls[ENTRY_INTERRUPT], g_calls[ENTRY_SYSCALL], g_failures);
    return g_failures == 0 ? 0 : 1;
}
