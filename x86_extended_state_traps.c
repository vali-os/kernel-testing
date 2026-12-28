// Carry out the instructions that only a kernel may use, for x86_extended_state_test.c.
//
// The assembly routines of the kernel access CR0, CR4 and XCR0. In a normal program
// each such instruction raises SIGSEGV. The handler here reads the instruction, does
// the access on the made-up CPU and continues behind it. CPUID would run on the host, so
// the runner assembles it as HLT, which raises SIGSEGV too.
//
// This is a file of its own because it needs the signal headers of the host, and the
// test uses the headers of Vali.
#define _GNU_SOURCE
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <ucontext.h>

#include "x86_extended_state_cpu.h"

#define CR0_TS (1u << 3)

#if defined(__i386__)
#define INSTRUCTION_POINTER REG_EIP
static const int g_registerOrder[] = {
    REG_EAX, REG_ECX, REG_EDX, REG_EBX, REG_ESP, REG_EBP, REG_ESI, REG_EDI
};
#else
#define INSTRUCTION_POINTER REG_RIP
static const int g_registerOrder[] = {
    REG_RAX, REG_RCX, REG_RDX, REG_RBX, REG_RSP, REG_RBP, REG_RSI, REG_RDI
};
#endif

static void
__OnTrap(
    int        signal,
    siginfo_t* information,
    void*      context)
{
    greg_t*  registers = ((ucontext_t*)context)->uc_mcontext.gregs;
    uint8_t* code = (uint8_t*)registers[INSTRUCTION_POINTER];
    greg_t*  eax = &registers[g_registerOrder[0]];
    greg_t*  ecx = &registers[g_registerOrder[1]];
    greg_t*  edx = &registers[g_registerOrder[2]];
    greg_t*  ebx = &registers[g_registerOrder[3]];
    uint8_t* bare = code; // the instruction without a REX prefix
    uint64_t value;

#if !defined(__i386__)
    if ((code[0] & 0xF0) == 0x40) {
        bare++;
    }
#endif

    if (signal == SIGSEGV && information->si_code == SEGV_MAPERR && (uintptr_t)information->si_addr < 0x1000) {
        ModelRefuse("an access through a null pointer");
    }
    if (signal == SIGILL && code[0] == 0x0F && code[1] == 0x0B) {
        // UD2. The runner assembles XGETBV, the read of XCR0, as this instruction,
        // because the host would answer XGETBV with a register of its own.
        value = ModelReadRegister(MODEL_XCR0);
        *eax = (greg_t)(uint32_t)value;
        *edx = (greg_t)(value >> 32);
        registers[INSTRUCTION_POINTER] += 2;
    } else if (signal == SIGSEGV && code[0] == 0xF4) {
        // HLT, in place of CPUID.
        uint32_t answer[4];

        ModelCpuid((uint32_t)*eax, (uint32_t)*ecx, &answer[0], &answer[1], &answer[2], &answer[3]);
        *eax = (greg_t)answer[0];
        *ebx = (greg_t)answer[1];
        *ecx = (greg_t)answer[2];
        *edx = (greg_t)answer[3];
        registers[INSTRUCTION_POINTER] += 1;
    } else if (signal == SIGSEGV && code[0] == 0x0F && code[1] == 0x01 && code[2] == 0xD1) {
        // XSETBV, the write of XCR0.
        ModelWriteRegister(MODEL_XCR0, ((uint64_t)(uint32_t)*edx << 32) | (uint32_t)*eax);
        registers[INSTRUCTION_POINTER] += 3;
    } else if (signal == SIGSEGV && code[0] == 0x0F && code[1] == 0x06) {
        // CLTS clears the TS bit of CR0.
        ModelWriteRegister(MODEL_CR0, ModelReadRegister(MODEL_CR0) & ~(uint64_t)CR0_TS);
        registers[INSTRUCTION_POINTER] += 2;
    } else if (signal == SIGSEGV && code[0] == 0x0F && (code[1] == 0x20 || code[1] == 0x22) &&
               (((code[2] >> 3) & 7) == 0 || ((code[2] >> 3) & 7) == 4)) {
        // MOV from (0x20) and to (0x22) a control register. The third byte has the
        // number of the control register in bits 3 to 5 and the number of the general
        // register in bits 0 to 2.
        enum ModelRegister control = ((code[2] >> 3) & 7) == 0 ? MODEL_CR0 : MODEL_CR4;
        greg_t*            general = &registers[g_registerOrder[code[2] & 7]];

        if (code[1] == 0x20) {
            *general = (greg_t)ModelReadRegister(control);
        } else {
            ModelWriteRegister(control, (uint64_t)(uintptr_t)*general);
        }
        registers[INSTRUCTION_POINTER] += 3;
    } else if (signal == SIGSEGV && bare[0] == 0x0F && bare[1] == 0xAE &&
               (((bare[2] >> 3) & 7) == 1 || ((bare[2] >> 3) & 7) == 5)) {
        // FXRSTOR (1) and XRSTOR (5) run on the host. They fault when the area is not aligned or
        // when it has an invalid MXCSR, as they would in the kernel. XRSTOR also faults on a
        // wrong header.
        ModelRefuse("the load of a save area");
    } else {
        // An error of the test itself. The runner stops here, also for a mutation.
        printf("unexpected signal %d at the instruction %02x %02x %02x\n", signal, code[0], code[1], code[2]);
        fflush(stdout);
        _Exit(3);
    }
}

void
ModelInstallTraps(void)
{
    struct sigaction action = { 0 };

    action.sa_sigaction = __OnTrap;
    action.sa_flags = SA_SIGINFO;
    if (sigaction(SIGSEGV, &action, NULL) != 0 || sigaction(SIGILL, &action, NULL) != 0) {
        perror("sigaction");
        _Exit(3);
    }
}
