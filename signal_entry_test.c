/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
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
 * Host test of the signal entry code of x86 (librt/libc/arch/<arch>/_signal.s).
 * testing/signal_entry_test.py assembles that file for the host and links it
 * with this one, for 64 bits and for 32 bits.
 *
 * The test does the work of the kernel (ArchThreadContextPushInterceptor in
 * kernel/arch/x86/<x64|x32>/context.c). It builds the context of an interrupted
 * program on a stack, puts the return address on the stack of that program, loads
 * the registers and jumps to the entry code. The entry code calls the stand-in for
 * StdInvokeSignal below. It notes what a handler would see and then destroys the
 * registers. The entry code returns to __after_signal, which stores all registers.
 *
 * The entry code saves with XSAVE when CPUID shows that the kernel has turned it on, and
 * with FXSAVE otherwise. The runner assembles CPUID and XGETBV as instructions that raise
 * SIGILL, and OnTrap below answers them. So one host can play each kind of machine. The
 * YMM registers are only checked on a host with AVX.
 *
 * Each rule has a name. A broken rule prints one line, "FAIL <name> ...".
 */

#define _GNU_SOURCE
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ucontext.h>
#include <unistd.h>

#if defined(__x86_64__)
#define WORDS           16
#define XMM_COUNT       16
#define CONTEXT_SIZE    224
#define CONTEXT_IP      144
#define CONTEXT_FLAGS   160
#define CONTEXT_USERSP  168
#elif defined(__i386__)
#define WORDS           8
#define XMM_COUNT       8
#define CONTEXT_SIZE    96
#define CONTEXT_IP      56
#define CONTEXT_FLAGS   64
#define CONTEXT_USERSP  68
#else
#error "the test runs on x86 only"
#endif

// The general registers in the order of the context. The names of the 32-bit
// registers are the same without the first letter.
enum { DI, SI, BP, SP, BX, DX, CX, AX, R8, R9 };

// Offsets in the 512 bytes of FXSAVE.
#define FX_CONTROL 0
#define FX_STATUS  2
#define FX_TAGS    4
#define FX_POINTERS 8 // the addresses of the last x87 instruction and its operand
#define FX_MXCSR   24
#define FX_X87     32
#define FX_XMM     160
#define FX_SIZE    512

// Offsets in the area of XSAVE, which starts with the same 512 bytes. The first byte of
// the header has a bit for each register group that the area holds.
#define X_HEADER   512
#define X_YMM      576 // the upper halves of the ymm registers
#define X_SSE_SIZE 576
#define X_AVX_SIZE 832

#define GROUP_X87 0x1U
#define GROUP_SSE 0x2U
#define GROUP_AVX 0x4U

// The runner puts one of these bytes behind an UD2, in place of the instruction.
#define TRAP_CPUID  0xA2
#define TRAP_XGETBV 0xD0

#define CONTROL_NORMAL 0x037F
#define MXCSR_NORMAL   0x1F80U

#define FLAG_FIXED     0x202U // Bit 1 is always set, and interrupts are on.
#define FLAG_DIRECTION 0x400U
#define FLAGS_TESTED   (0x8D5U | FLAG_DIRECTION)

#define STACK_SIZE  0x4000
#define BELOW_SIZE  2048
#define GUARD       0xA5
#define WORD_SIZE   sizeof(uintptr_t)

// What the assembly loads and stores. The names are used there.
uint8_t   t_inFx[X_AVX_SIZE] __attribute__((aligned(64)));
uint8_t   t_outFx[X_AVX_SIZE] __attribute__((aligned(64)));
uint8_t   t_junkFx[X_AVX_SIZE] __attribute__((aligned(64)));
uint8_t   t_hostFx[X_AVX_SIZE] __attribute__((aligned(64)));
uint8_t   t_handlerFx[X_AVX_SIZE] __attribute__((aligned(64)));
uint32_t  t_hostGroups; // the groups that the host saves with XSAVE, or 0 without it
uintptr_t t_entry[WORDS];
uintptr_t t_out[WORDS];
uintptr_t t_inFlags;
uintptr_t t_outFlags;
uintptr_t t_junkFlags;
uintptr_t t_hostSp;
uintptr_t t_handlerSp;
uintptr_t t_handlerFlags;
uintptr_t t_handlerArguments[4];
uintptr_t t_belowTop;
uint8_t   t_below[BELOW_SIZE];
uint8_t   t_context[CONTEXT_SIZE];

extern void __run_signal(void);
extern void __after_signal(void);

// The variable of the entry code that keeps the answer of CPUID. The entry code from before
// the repair has none.
extern uint32_t signal_area_size __attribute__((weak));

#define STRING(value)  #value
#define EXPAND(value)  STRING(value)

// Store and load all registers, with XSAVE when the host has it. They change eax, edx and
// the flags.
#if defined(__x86_64__)
#define AREA(name) #name "(%rip)"
#define WIDE       "64"
#else
#define AREA(name) #name
#define WIDE       ""
#endif
#define WITH_ALL(area, instruction, fxInstruction) \
    "    mov " AREA(t_hostGroups) ", %eax\n xor %edx, %edx\n test %eax, %eax\n jz 1f\n" \
    "    " instruction WIDE " " area "\n jmp 2f\n" \
    "1:  " fxInstruction WIDE " " area "\n" \
    "2:\n"
#define SAVE_ALL(name) WITH_ALL(AREA(name), "xsave", "fxsave")
#define LOAD_ALL(name) WITH_ALL(AREA(name), "xrstor", "fxrstor")

#if defined(__x86_64__)
__asm__ (
    ".text\n"
    ".globl __run_signal\n"
    "__run_signal:\n"
    "    push %rbx\n push %rbp\n push %r12\n push %r13\n push %r14\n push %r15\n"
    SAVE_ALL(t_hostFx)
    "    mov %rsp, t_hostSp(%rip)\n"
    LOAD_ALL(t_inFx)
    "    pushq t_inFlags(%rip)\n popfq\n"
    // No instruction from here on changes a flag.
    "    mov t_entry+0(%rip), %rdi\n   mov t_entry+8(%rip), %rsi\n"
    "    mov t_entry+16(%rip), %rbp\n  mov t_entry+24(%rip), %rsp\n"
    "    mov t_entry+32(%rip), %rbx\n  mov t_entry+40(%rip), %rdx\n"
    "    mov t_entry+48(%rip), %rcx\n  mov t_entry+56(%rip), %rax\n"
    "    mov t_entry+64(%rip), %r8\n   mov t_entry+72(%rip), %r9\n"
    "    mov t_entry+80(%rip), %r10\n  mov t_entry+88(%rip), %r11\n"
    "    mov t_entry+96(%rip), %r12\n  mov t_entry+104(%rip), %r13\n"
    "    mov t_entry+112(%rip), %r14\n mov t_entry+120(%rip), %r15\n"
    "    jmp __signalentry\n"

    ".globl __after_signal\n"
    "__after_signal:\n"
    "    mov %rdi, t_out+0(%rip)\n   mov %rsi, t_out+8(%rip)\n"
    "    mov %rbp, t_out+16(%rip)\n  mov %rsp, t_out+24(%rip)\n"
    "    mov %rbx, t_out+32(%rip)\n  mov %rdx, t_out+40(%rip)\n"
    "    mov %rcx, t_out+48(%rip)\n  mov %rax, t_out+56(%rip)\n"
    "    mov %r8, t_out+64(%rip)\n   mov %r9, t_out+72(%rip)\n"
    "    mov %r10, t_out+80(%rip)\n  mov %r11, t_out+88(%rip)\n"
    "    mov %r12, t_out+96(%rip)\n  mov %r13, t_out+104(%rip)\n"
    "    mov %r14, t_out+112(%rip)\n mov %r15, t_out+120(%rip)\n"
    "    mov t_hostSp(%rip), %rsp\n"
    "    pushfq\n popq t_outFlags(%rip)\n"
    SAVE_ALL(t_outFx)
    "    cld\n"
    LOAD_ALL(t_hostFx)
    "    pop %r15\n pop %r14\n pop %r13\n pop %r12\n pop %rbp\n pop %rbx\n"
    "    ret\n"

    // The stand-in. The word below the stack pointer is read before the push.
    ".globl StdInvokeSignal\n"
    "StdInvokeSignal:\n"
    "    mov %rsp, t_handlerSp(%rip)\n"
    "    mov -8(%rsp), %rax\n mov %rax, t_belowTop(%rip)\n"
    "    pushfq\n popq t_handlerFlags(%rip)\n"
    "    mov %rcx, t_handlerArguments+0(%rip)\n mov %rdx, t_handlerArguments+8(%rip)\n"
    "    mov %r8, t_handlerArguments+16(%rip)\n mov %r9, t_handlerArguments+24(%rip)\n"
    SAVE_ALL(t_handlerFx)
    "    cld\n"
    "    mov %rdi, %r10\n mov %rsi, %r11\n"
    "    mov %rcx, %rsi\n lea t_context(%rip), %rdi\n mov $" EXPAND(CONTEXT_SIZE) ", %ecx\n rep movsb\n"
    "    lea -8-" EXPAND(BELOW_SIZE) "(%rsp), %rsi\n lea t_below(%rip), %rdi\n"
    "    mov $" EXPAND(BELOW_SIZE) ", %ecx\n rep movsb\n"
    "    mov %r10, %rdi\n mov %r11, %rsi\n"
    // A function may write to the 32 bytes above its return address.
    "    movabs $0x4444444444444444, %rax\n"
    "    mov %rax, 8(%rsp)\n mov %rax, 16(%rsp)\n mov %rax, 24(%rsp)\n mov %rax, 32(%rsp)\n"
    LOAD_ALL(t_junkFx)
    "    movabs $0x4444444444444444, %rax\n"
    "    mov %rax, %rcx\n mov %rax, %rdx\n mov %rax, %r8\n mov %rax, %r9\n mov %rax, %r10\n mov %rax, %r11\n"
    "    pushq t_junkFlags(%rip)\n popfq\n"
    "    ret\n"
);
#else
__asm__ (
    ".text\n"
    ".globl __run_signal\n"
    "__run_signal:\n"
    "    push %ebx\n push %ebp\n push %esi\n push %edi\n"
    SAVE_ALL(t_hostFx)
    "    mov %esp, t_hostSp\n"
    LOAD_ALL(t_inFx)
    "    pushl t_inFlags\n popfl\n"
    // No instruction from here on changes a flag.
    "    mov t_entry+0, %edi\n  mov t_entry+4, %esi\n  mov t_entry+8, %ebp\n  mov t_entry+12, %esp\n"
    "    mov t_entry+16, %ebx\n mov t_entry+20, %edx\n mov t_entry+24, %ecx\n mov t_entry+28, %eax\n"
    "    jmp ___signalentry\n"

    ".globl __after_signal\n"
    "__after_signal:\n"
    "    mov %edi, t_out+0\n  mov %esi, t_out+4\n  mov %ebp, t_out+8\n  mov %esp, t_out+12\n"
    "    mov %ebx, t_out+16\n mov %edx, t_out+20\n mov %ecx, t_out+24\n mov %eax, t_out+28\n"
    "    mov t_hostSp, %esp\n"
    "    pushfl\n popl t_outFlags\n"
    SAVE_ALL(t_outFx)
    "    cld\n"
    LOAD_ALL(t_hostFx)
    "    pop %edi\n pop %esi\n pop %ebp\n pop %ebx\n"
    "    ret\n"

    // The stand-in. The word below the stack pointer is read before the push.
    ".globl _StdInvokeSignal\n"
    "_StdInvokeSignal:\n"
    "    mov %esp, t_handlerSp\n"
    "    mov -4(%esp), %eax\n mov %eax, t_belowTop\n"
    "    pushfl\n popl t_handlerFlags\n"
    "    mov 4(%esp), %eax\n  mov %eax, t_handlerArguments+0\n"
    "    mov 8(%esp), %eax\n  mov %eax, t_handlerArguments+4\n"
    "    mov 12(%esp), %eax\n mov %eax, t_handlerArguments+8\n"
    "    mov 16(%esp), %eax\n mov %eax, t_handlerArguments+12\n"
    SAVE_ALL(t_handlerFx)
    "    cld\n"
    "    mov %edi, %eax\n mov %esi, %edx\n"
    "    mov t_entry+12, %esi\n mov $t_context, %edi\n mov $" EXPAND(CONTEXT_SIZE) ", %ecx\n rep movsb\n"
    "    lea -4-" EXPAND(BELOW_SIZE) "(%esp), %esi\n mov $t_below, %edi\n"
    "    mov $" EXPAND(BELOW_SIZE) ", %ecx\n rep movsb\n"
    "    mov %eax, %edi\n mov %edx, %esi\n"
    // A function may change its own arguments.
    "    mov $0x44444444, %eax\n"
    "    mov %eax, 4(%esp)\n mov %eax, 8(%esp)\n mov %eax, 12(%esp)\n mov %eax, 16(%esp)\n"
    LOAD_ALL(t_junkFx)
    "    mov $0x44444444, %eax\n"
    "    mov %eax, %ecx\n mov %eax, %edx\n"
    "    pushl t_junkFlags\n popfl\n"
    "    ret\n"
);
#endif

struct TestCase {
    unsigned int Seed;
    unsigned int Flags;     // The flags of the interrupted code, of FLAGS_TESTED.
    unsigned int Mxcsr;
    unsigned int Control;
    unsigned int Status;
    int          OwnStack;  // The signal uses the stack of the interrupted code.
    unsigned int Offset;    // Added to the stack pointer of the interrupted code.
    int          Zero;      // All extended registers have their start values.
};

// What CPUID and XGETBV answer to the entry code.
struct Machine {
    const char*  Name;
    unsigned int Groups; // XCR0, or 0 when the kernel has not turned XSAVE on
    unsigned int Size;   // the size of the area in leaf 0xD
};
static const struct Machine* g_machine;
static volatile int          g_cpuidCount;

static uint8_t g_signalStack[STACK_SIZE] __attribute__((aligned(16)));
static uint8_t g_userStack[STACK_SIZE] __attribute__((aligned(16)));
static uint8_t g_signalBefore[STACK_SIZE];
static uint8_t g_userBefore[STACK_SIZE];
static int     g_failures;
static int     g_cases;

static void
Expect(
    int                    condition,
    const char*            rule,
    const struct TestCase* test)
{
    if (condition) {
        return;
    }
    g_failures++;
    printf("FAIL %s: %s, seed %u, flags 0x%x, mxcsr 0x%x, control 0x%x, status 0x%x, %s stack, offset %u\n",
           rule, g_machine->Name, test->Seed, test->Flags, test->Mxcsr, test->Control, test->Status,
           test->OwnStack ? "own" : "signal", test->Offset);
}

// A crash in the entry code is a failed rule like the others, and ends the test.
static void
OnCrash(
    int signal)
{
    static const char message[] = "FAIL crash: the entry code raised an exception\n";
    (void)signal;
    (void)!write(STDOUT_FILENO, message, sizeof(message) - 1);
    _exit(1);
}

// Answers the instructions that the runner has replaced. It runs on a stack of its own, and
// the host puts all registers back afterwards.
static void
OnTrap(
    int        signal,
    siginfo_t* information,
    void*      context)
{
    greg_t* registers = ((ucontext_t*)context)->uc_mcontext.gregs;
#if defined(__x86_64__)
    greg_t *ip = &registers[REG_RIP], *ax = &registers[REG_RAX], *bx = &registers[REG_RBX];
    greg_t *cx = &registers[REG_RCX], *dx = &registers[REG_RDX];
#else
    greg_t *ip = &registers[REG_EIP], *ax = &registers[REG_EAX], *bx = &registers[REG_EBX];
    greg_t *cx = &registers[REG_ECX], *dx = &registers[REG_EDX];
#endif
    const uint8_t* code = (const uint8_t*)(uintptr_t)*ip;
    unsigned int   leaf = (unsigned int)*ax;
    unsigned int   subleaf = (unsigned int)*cx;

    (void)information;
    if (code[0] != 0x0F || code[1] != 0x0B) {
        OnCrash(signal);
    }
    if (code[2] == TRAP_CPUID) {
        // Registers without a meaning get a value that no code can use by accident.
        *ax = *bx = *cx = *dx = 0x5B5B5B5B;
        if (leaf == 1) {
            *cx = g_machine->Groups != 0 ? 0x5B5B5B5B | (1U << 27) : 0x5B5B5B5B & ~(1U << 27);
        } else if (leaf == 0xD && subleaf == 0 && g_machine->Groups != 0) {
            *bx = (greg_t)g_machine->Size;
        } else {
            OnCrash(signal);
        }
        g_cpuidCount++;
    } else if (code[2] == TRAP_XGETBV && subleaf == 0 && g_machine->Groups != 0) {
        *ax = (greg_t)g_machine->Groups;
        *dx = 0;
    } else {
        OnCrash(signal);
    }
    *ip += 3;
}

// XSAVE leaves the bit of a group clear when the group has its start values. This writes
// them into the area, so that all areas can be compared.
static void
WriteStartValues(
    uint8_t* area)
{
    static const uint16_t control = CONTROL_NORMAL;

    if (t_hostGroups == 0) {
        return;
    }
    if (!(area[X_HEADER] & GROUP_X87)) {
        memset(&area[0], 0, FX_MXCSR);
        memcpy(&area[FX_CONTROL], &control, sizeof(control));
        memset(&area[FX_X87], 0, 8 * 16);
    }
    if (!(area[X_HEADER] & GROUP_SSE)) {
        memset(&area[FX_XMM], 0, XMM_COUNT * 16);
    }
    if (!(area[X_HEADER] & GROUP_AVX)) {
        memset(&area[X_YMM], 0, XMM_COUNT * 16);
    }
}

static void
FillFx(
    uint8_t*     area,
    unsigned int seed,
    unsigned int control,
    unsigned int status,
    unsigned int mxcsr)
{
    uint16_t value;

    memset(area, 0, X_AVX_SIZE);
    value = (uint16_t)control;
    memcpy(&area[FX_CONTROL], &value, sizeof(value));
    value = (uint16_t)status;
    memcpy(&area[FX_STATUS], &value, sizeof(value));
    area[FX_TAGS] = 0xFF;
    memcpy(&area[FX_MXCSR], &mxcsr, sizeof(mxcsr));
    for (int i = 0; i < 8; i++) {
        for (int j = 0; j < 8; j++) {
            area[FX_X87 + i * 16 + j] = (uint8_t)(seed + i * 8 + j);
        }
        area[FX_X87 + i * 16 + 7] |= 0x80;
        area[FX_X87 + i * 16 + 8] = (uint8_t)i;
        area[FX_X87 + i * 16 + 9] = 0x40;
    }
    for (int i = 0; i < XMM_COUNT * 16; i++) {
        area[FX_XMM + i] = (uint8_t)(seed * 3 + i + 1);
        // These run downwards, so that no upper half is equal to a lower one.
        area[X_YMM + i]  = (uint8_t)~(seed * 5 + i + 7);
    }
    area[X_HEADER] = (uint8_t)t_hostGroups;
}

static int
SameX87Registers(void)
{
    for (int i = 0; i < 8; i++) {
        if (memcmp(&t_inFx[FX_X87 + i * 16], &t_outFx[FX_X87 + i * 16], 10) != 0) {
            return 0;
        }
    }
    return t_inFx[FX_TAGS] == t_outFx[FX_TAGS] && memcmp(&t_inFx[FX_STATUS], &t_outFx[FX_STATUS], 2) == 0;
}

#if defined(__x86_64__)
// The x87 unit keeps the addresses of its last instruction and operand. Only the 64-bit forms of
// the save and the load keep all 8 bytes of each.
static const uint64_t g_x87Pointers[2] = { 0x0000234567890040ULL, 0x0000123456789ABCULL };
#endif

static int
IsFilledWith(
    const uint8_t* area,
    size_t         length,
    uint8_t        value)
{
    for (size_t i = 0; i < length; i++) {
        if (area[i] != value) {
            return 0;
        }
    }
    return 1;
}

static void
RunCase(
    const struct TestCase* test)
{
    uintptr_t registers[WORDS];
    uintptr_t context[CONTEXT_SIZE / sizeof(uintptr_t)];
    uintptr_t arguments[3];
    uintptr_t returnAddress = (uintptr_t)&__after_signal;
    uintptr_t guardWord;
    uintptr_t userSp = (uintptr_t)&g_userStack[STACK_SIZE - 512] + test->Offset;
    uint8_t*  frame;
    uint8_t*  frameEnd;
    uint16_t  handlerControl;
    uint32_t  handlerMxcsr;
    int       cpuidCount = g_cpuidCount;
    int       cpuidWanted = g_machine->Groups != 0 ? 2 : 1;
    size_t    areaSize = g_machine->Groups != 0 ? g_machine->Size : FX_SIZE;

    g_cases++;
    memset(&g_signalStack[0], GUARD, STACK_SIZE);
    memset(&g_userStack[0], GUARD, STACK_SIZE);
    memset(&guardWord, GUARD, sizeof(guardWord));
    memset(&t_out[0], 0, sizeof(t_out));

    // The interrupted program.
    for (int i = 0; i < WORDS; i++) {
        registers[i] = (uintptr_t)0x01010101U * (uintptr_t)(i + 1) + test->Seed;
    }
    registers[SP] = userSp;
    t_inFlags = FLAG_FIXED | test->Flags;
    FillFx(&t_inFx[0], test->Seed, test->Control, test->Status, test->Mxcsr);
    if (test->Zero) {
        t_inFx[FX_TAGS]  = 0;
        t_inFx[X_HEADER] = 0;
        memset(&t_inFx[FX_X87], 0, X_HEADER - FX_X87);
        memset(&t_inFx[X_YMM], 0, XMM_COUNT * 16);
    }

#if defined(__x86_64__)
    // An AMD CPU only stores the pointers while an x87 error waits.
    if (test->Status != 0) {
        memcpy(&t_inFx[FX_POINTERS], &g_x87Pointers[0], sizeof(g_x87Pointers));
    }
#endif

    // The work of ArchThreadContextPushInterceptor. The saved stack pointer already
    // has the return address on it.
    memset(&context[0], 0x5C, sizeof(context));
    memcpy(&context[0], &registers[0], sizeof(registers));
    context[SP] = 0x66666666U;
    context[CONTEXT_IP / WORD_SIZE]     = returnAddress;
    context[CONTEXT_FLAGS / WORD_SIZE]  = t_inFlags;
    context[CONTEXT_USERSP / WORD_SIZE] = userSp - WORD_SIZE;
    memcpy((void*)(userSp - WORD_SIZE), &returnAddress, WORD_SIZE);

    // The end of the signal stack has room for one more context, as in the kernel.
    frameEnd = test->OwnStack ? (uint8_t*)(userSp - WORD_SIZE) : &g_signalStack[STACK_SIZE - CONTEXT_SIZE];
    frame    = frameEnd - CONTEXT_SIZE;
    memcpy(frame, &context[0], CONTEXT_SIZE);
    memcpy(&g_signalBefore[0], &g_signalStack[0], STACK_SIZE);
    memcpy(&g_userBefore[0], &g_userStack[0], STACK_SIZE);

    // The registers that the kernel gives the entry code.
    arguments[0] = 0x0A000002U;
    arguments[1] = 0x1234567U + test->Seed;
    arguments[2] = 0x7654321U + test->Seed;
    memcpy(&t_entry[0], &registers[0], sizeof(registers));
    t_entry[SP] = (uintptr_t)frame;
#if defined(__x86_64__)
    t_entry[CX] = (uintptr_t)frame;
    t_entry[DX] = arguments[0];
    t_entry[R8] = arguments[1];
    t_entry[R9] = arguments[2];
#else
    t_entry[AX] = (uintptr_t)frame;
    t_entry[BX] = arguments[0];
    t_entry[CX] = arguments[1];
    t_entry[DX] = arguments[2];
#endif

    // What the handler leaves behind: other registers, every tested flag turned
    // around, and other control values. The direction flag is clear after a call.
    FillFx(&t_junkFx[0], test->Seed + 101, 0x0B7F, 0, 0x5F80);
    t_junkFlags = FLAG_FIXED | ((test->Flags ^ FLAGS_TESTED) & ~FLAG_DIRECTION);

    __run_signal();
    WriteStartValues(&t_handlerFx[0]);
    WriteStartValues(&t_outFx[0]);

    // CPUID is asked at the first signal of a program and never again.
    Expect(g_cpuidCount == (cpuidCount == 0 ? cpuidWanted : cpuidCount), "cpuid", test);
    Expect((uintptr_t)frame - t_handlerSp >= areaSize, "room", test);

    // What the handler saw.
    memcpy(&handlerControl, &t_handlerFx[FX_CONTROL], sizeof(handlerControl));
    memcpy(&handlerMxcsr, &t_handlerFx[FX_MXCSR], sizeof(handlerMxcsr));
    Expect(handlerControl == CONTROL_NORMAL && t_handlerFx[FX_TAGS] == 0, "handler-x87", test);
    Expect(handlerMxcsr == MXCSR_NORMAL, "handler-mxcsr", test);
    if (g_machine->Groups & GROUP_AVX) {
        Expect(IsFilledWith(&t_handlerFx[X_YMM], XMM_COUNT * 16, 0), "handler-ymm", test);
    } else if (t_hostGroups & GROUP_AVX) {
        // Without AVX the entry code must run no AVX instruction, as it would fault.
        Expect(memcmp(&t_inFx[X_YMM], &t_handlerFx[X_YMM], XMM_COUNT * 16) == 0, "no-avx", test);
    }
    Expect((t_handlerFlags & FLAG_DIRECTION) == 0, "handler-direction", test);
    Expect((t_handlerSp + WORD_SIZE) % 16 == 0, "alignment", test);
    Expect(t_handlerArguments[0] == (uintptr_t)frame &&
           memcmp(&t_handlerArguments[1], &arguments[0], sizeof(arguments)) == 0, "arguments", test);
    Expect(memcmp(&t_context[0], &context[0], CONTEXT_SIZE) == 0, "context", test);
    Expect(t_belowTop == guardWord && IsFilledWith(&t_below[0], BELOW_SIZE, GUARD), "below", test);

    // What the interrupted program has afterwards.
    Expect(memcmp(&t_inFx[FX_XMM], &t_outFx[FX_XMM], XMM_COUNT * 16) == 0, "xmm", test);
    if (g_machine->Groups & GROUP_AVX) {
        Expect(memcmp(&t_inFx[X_YMM], &t_outFx[X_YMM], XMM_COUNT * 16) == 0, "ymm", test);
    }
    Expect(SameX87Registers(), "x87", test);
#if defined(__x86_64__)
    Expect(test->Status == 0 || memcmp(&g_x87Pointers[0], &t_outFx[FX_POINTERS], sizeof(g_x87Pointers)) == 0,
           "x87-pointers", test);
#endif
    Expect(memcmp(&t_inFx[FX_CONTROL], &t_outFx[FX_CONTROL], 2) == 0, "x87-control", test);
    Expect(memcmp(&t_inFx[FX_MXCSR], &t_outFx[FX_MXCSR], 4) == 0, "mxcsr", test);
    Expect((t_outFlags & FLAGS_TESTED) == test->Flags, "flags", test);
    Expect(t_out[SP] == userSp, "stack-pointer", test);
    t_out[SP] = registers[SP];
    Expect(memcmp(&t_out[0], &registers[0], sizeof(registers)) == 0, "general", test);

    // Nothing above the frame may change, on either stack.
    if (test->OwnStack) {
        Expect(memcmp(frameEnd, &g_userBefore[frameEnd - g_userStack],
                      (size_t)(&g_userStack[STACK_SIZE] - frameEnd)) == 0, "above", test);
        Expect(memcmp(&g_signalStack[0], &g_signalBefore[0], STACK_SIZE) == 0, "above", test);
    } else {
        Expect(memcmp(frameEnd, &g_signalBefore[frameEnd - g_signalStack],
                      (size_t)(&g_signalStack[STACK_SIZE] - frameEnd)) == 0, "above", test);
        Expect(memcmp(&g_userStack[0], &g_userBefore[0], STACK_SIZE) == 0, "above", test);
    }
}

// Reads which groups the kernel of the host has turned on. CPUID leaf 1 shows in bit 27 of ecx
// whether XGETBV is allowed.
static unsigned int
GetHostGroups(void)
{
    unsigned int eax = 1, ebx, ecx = 0, edx;

    __asm__ __volatile__ ("cpuid" : "+a" (eax), "=b" (ebx), "+c" (ecx), "=d" (edx));
    if (!(ecx & (1U << 27))) {
        return 0;
    }
    __asm__ __volatile__ ("xgetbv" : "=a" (eax), "=d" (edx) : "c" (0));
    return eax & (GROUP_X87 | GROUP_SSE | GROUP_AVX);
}

// Runs all cases on one kind of machine, as one program that gets many signals.
static void
RunMachine(
    const struct Machine* machine)
{
    static const unsigned int flags[] = { 0x1, 0x4, 0x10, 0x40, 0x80, 0x800, FLAG_DIRECTION };
    struct TestCase           normal = { 1, 0, MXCSR_NORMAL, CONTROL_NORMAL, 0, 0, 0, 0 };
    struct TestCase           test;

    g_machine    = machine;
    g_cpuidCount = 0;
    if (&signal_area_size != NULL) {
        signal_area_size = 0;
    }

    RunCase(&normal);

    // Every flag alone, every flag missing alone, none and all.
    for (size_t i = 0; i < sizeof(flags) / sizeof(flags[0]); i++) {
        test = normal;
        test.Seed  = 10 + (unsigned int)i;
        test.Flags = flags[i];
        RunCase(&test);
        test.Flags = FLAGS_TESTED & ~flags[i];
        RunCase(&test);
    }
    test.Flags = FLAGS_TESTED;
    RunCase(&test);

    // Control values that a program has changed: rounding, precision, shown errors,
    // flushed small numbers and recorded errors.
    test = normal;
    test.Seed    = 30;
    test.Mxcsr   = 0x3F80;
    test.Control = 0x067F;
    RunCase(&test);
    test.Mxcsr   = 0xE03F;
    test.Control = 0x0C40;
    RunCase(&test);

    // An x87 error that is shown and waits for the next x87 instruction. The entry
    // code must not trip over it, and it must still wait afterwards.
    test = normal;
    test.Seed    = 40;
    test.Control = 0x037E;
    test.Status  = 0x8081;
    RunCase(&test);

    // The kernel puts the frame of a signal that another thread sent on the stack of
    // the program, wherever its stack pointer is.
    for (unsigned int i = 0; i < 64; i++) {
        test = normal;
        test.Seed     = 50 + i;
        test.OwnStack = 1;
        test.Offset   = i;
        test.Flags    = 0x41;
        RunCase(&test);
        test.OwnStack = 0;
        RunCase(&test);
    }

    // Registers that are zero, with the normal control values. XSAVE may leave them out of
    // the area then, and they must be zero again.
    test = normal;
    test.Zero = 1;
    RunCase(&test);
}

int
main(void)
{
    static const struct Machine machines[] = {
        { "FXSAVE", 0, 0 },
        { "XSAVE without AVX", GROUP_X87 | GROUP_SSE, X_SSE_SIZE },
        { "XSAVE with AVX", GROUP_X87 | GROUP_SSE | GROUP_AVX, X_AVX_SIZE },
        { "XSAVE with a larger area", GROUP_X87 | GROUP_SSE | GROUP_AVX, 2496 },
    };
    static uint8_t   crashStack[0x10000];
    int              machineCount = 0;
    struct sigaction action;
    struct sigaction trap;
    stack_t          stack;

    memset(&stack, 0, sizeof(stack));
    stack.ss_sp   = &crashStack[0];
    stack.ss_size = sizeof(crashStack);
    memset(&action, 0, sizeof(action));
    action.sa_handler = OnCrash;
    action.sa_flags   = SA_ONSTACK;
    memset(&trap, 0, sizeof(trap));
    trap.sa_sigaction = OnTrap;
    trap.sa_flags     = SA_ONSTACK | SA_SIGINFO;
    if (sigaltstack(&stack, NULL) != 0 || sigaction(SIGSEGV, &action, NULL) != 0 ||
        sigaction(SIGBUS, &action, NULL) != 0 || sigaction(SIGFPE, &action, NULL) != 0 ||
        sigaction(SIGILL, &trap, NULL) != 0) {
        perror("signal_entry_test: setup");
        return 2;
    }
    setvbuf(stdout, NULL, _IONBF, 0);

    t_hostGroups = GetHostGroups();
    for (size_t i = 0; i < sizeof(machines) / sizeof(machines[0]); i++) {
        // The host runs the instructions of the machine, so it needs all of its groups.
        if ((machines[i].Groups & ~t_hostGroups) == 0) {
            RunMachine(&machines[i]);
            machineCount++;
        } else {
            printf("left out, as the host lacks the registers: %s\n", machines[i].Name);
        }
    }

    printf("signal_entry_test: %d bits, %d kinds of machine, %d cases, %d failures\n", (int)(WORD_SIZE * 8),
           machineCount, g_cases, g_failures);
    return g_failures == 0 ? 0 : 1;
}
