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
 * Each rule has a name. A broken rule prints one line, "FAIL <name> ...".
 */

#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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
#define FX_MXCSR   24
#define FX_X87     32
#define FX_XMM     160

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
uint8_t   t_inFx[512] __attribute__((aligned(16)));
uint8_t   t_outFx[512] __attribute__((aligned(16)));
uint8_t   t_junkFx[512] __attribute__((aligned(16)));
uint8_t   t_hostFx[512] __attribute__((aligned(16)));
uint8_t   t_handlerFx[512] __attribute__((aligned(16)));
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

#define STRING(value)  #value
#define EXPAND(value)  STRING(value)

#if defined(__x86_64__)
__asm__ (
    ".text\n"
    ".globl __run_signal\n"
    "__run_signal:\n"
    "    push %rbx\n push %rbp\n push %r12\n push %r13\n push %r14\n push %r15\n"
    "    fxsave64 t_hostFx(%rip)\n"
    "    mov %rsp, t_hostSp(%rip)\n"
    "    fxrstor64 t_inFx(%rip)\n"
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
    "    fxsave64 t_outFx(%rip)\n"
    "    cld\n"
    "    fxrstor64 t_hostFx(%rip)\n"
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
    "    fxsave64 t_handlerFx(%rip)\n"
    "    cld\n"
    "    mov %rdi, %r10\n mov %rsi, %r11\n"
    "    mov %rcx, %rsi\n lea t_context(%rip), %rdi\n mov $" EXPAND(CONTEXT_SIZE) ", %ecx\n rep movsb\n"
    "    lea -8-" EXPAND(BELOW_SIZE) "(%rsp), %rsi\n lea t_below(%rip), %rdi\n"
    "    mov $" EXPAND(BELOW_SIZE) ", %ecx\n rep movsb\n"
    "    mov %r10, %rdi\n mov %r11, %rsi\n"
    // A function may write to the 32 bytes above its return address.
    "    movabs $0x4444444444444444, %rax\n"
    "    mov %rax, 8(%rsp)\n mov %rax, 16(%rsp)\n mov %rax, 24(%rsp)\n mov %rax, 32(%rsp)\n"
    "    fxrstor64 t_junkFx(%rip)\n"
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
    "    fxsave t_hostFx\n"
    "    mov %esp, t_hostSp\n"
    "    fxrstor t_inFx\n"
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
    "    fxsave t_outFx\n"
    "    cld\n"
    "    fxrstor t_hostFx\n"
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
    "    fxsave t_handlerFx\n"
    "    cld\n"
    "    mov %edi, %eax\n mov %esi, %edx\n"
    "    mov t_entry+12, %esi\n mov $t_context, %edi\n mov $" EXPAND(CONTEXT_SIZE) ", %ecx\n rep movsb\n"
    "    lea -4-" EXPAND(BELOW_SIZE) "(%esp), %esi\n mov $t_below, %edi\n"
    "    mov $" EXPAND(BELOW_SIZE) ", %ecx\n rep movsb\n"
    "    mov %eax, %edi\n mov %edx, %esi\n"
    // A function may change its own arguments.
    "    mov $0x44444444, %eax\n"
    "    mov %eax, 4(%esp)\n mov %eax, 8(%esp)\n mov %eax, 12(%esp)\n mov %eax, 16(%esp)\n"
    "    fxrstor t_junkFx\n"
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
};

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
    printf("FAIL %s: seed %u, flags 0x%x, mxcsr 0x%x, control 0x%x, status 0x%x, %s stack, offset %u\n",
           rule, test->Seed, test->Flags, test->Mxcsr, test->Control, test->Status,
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

static void
FillFx(
    uint8_t*     area,
    unsigned int seed,
    unsigned int control,
    unsigned int status,
    unsigned int mxcsr)
{
    uint16_t value;

    memset(area, 0, 512);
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
    }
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

    // What the handler saw.
    memcpy(&handlerControl, &t_handlerFx[FX_CONTROL], sizeof(handlerControl));
    memcpy(&handlerMxcsr, &t_handlerFx[FX_MXCSR], sizeof(handlerMxcsr));
    Expect(handlerControl == CONTROL_NORMAL && t_handlerFx[FX_TAGS] == 0, "handler-x87", test);
    Expect(handlerMxcsr == MXCSR_NORMAL, "handler-mxcsr", test);
    Expect((t_handlerFlags & FLAG_DIRECTION) == 0, "handler-direction", test);
    Expect((t_handlerSp + WORD_SIZE) % 16 == 0, "alignment", test);
    Expect(t_handlerArguments[0] == (uintptr_t)frame &&
           memcmp(&t_handlerArguments[1], &arguments[0], sizeof(arguments)) == 0, "arguments", test);
    Expect(memcmp(&t_context[0], &context[0], CONTEXT_SIZE) == 0, "context", test);
    Expect(t_belowTop == guardWord && IsFilledWith(&t_below[0], BELOW_SIZE, GUARD), "below", test);

    // What the interrupted program has afterwards.
    Expect(memcmp(&t_inFx[FX_XMM], &t_outFx[FX_XMM], XMM_COUNT * 16) == 0, "xmm", test);
    Expect(SameX87Registers(), "x87", test);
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

int
main(void)
{
    static const unsigned int flags[] = { 0x1, 0x4, 0x10, 0x40, 0x80, 0x800, FLAG_DIRECTION };
    static uint8_t            crashStack[0x10000];
    struct TestCase           normal = { 1, 0, MXCSR_NORMAL, CONTROL_NORMAL, 0, 0, 0 };
    struct TestCase           test;
    struct sigaction          action;
    stack_t                   stack;

    memset(&stack, 0, sizeof(stack));
    stack.ss_sp   = &crashStack[0];
    stack.ss_size = sizeof(crashStack);
    memset(&action, 0, sizeof(action));
    action.sa_handler = OnCrash;
    action.sa_flags   = SA_ONSTACK;
    if (sigaltstack(&stack, NULL) != 0 || sigaction(SIGSEGV, &action, NULL) != 0 ||
        sigaction(SIGBUS, &action, NULL) != 0 || sigaction(SIGFPE, &action, NULL) != 0 ||
        sigaction(SIGILL, &action, NULL) != 0) {
        perror("signal_entry_test: setup");
        return 2;
    }
    setvbuf(stdout, NULL, _IONBF, 0);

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
    for (unsigned int i = 0; i < 16; i++) {
        test = normal;
        test.Seed     = 50 + i;
        test.OwnStack = 1;
        test.Offset   = i;
        test.Flags    = 0x41;
        RunCase(&test);
        test.OwnStack = 0;
        RunCase(&test);
    }

    printf("signal_entry_test: %d bits, %d cases, %d failures\n", (int)(WORD_SIZE * 8), g_cases, g_failures);
    return g_failures == 0 ? 0 : 1;
}
