// Real pages and page faults for x86_user_copy_test.c. See x86_user_copy_host.h.
#define _GNU_SOURCE
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <ucontext.h>

#include "x86_user_copy_host.h"

#if defined(__i386__)
#define INSTRUCTION_POINTER REG_EIP
#else
#define INSTRUCTION_POINTER REG_RIP
#endif
#define PAGE_BYTES 4096

static void
__OnSignal(
    int        number,
    siginfo_t* information,
    void*      context)
{
    greg_t*          registers = ((ucontext_t*)context)->uc_mcontext.gregs;
    struct HostFault fault = {
        .Address     = (uintptr_t)information->si_addr,
        .Instruction = (uintptr_t)registers[INSTRUCTION_POINTER],
        // The error code of the CPU. Bit 1 is a write.
        .IsWrite     = (registers[REG_ERR] & 2) != 0
    };

    (void)number;
    OnHostFault(&fault);
    registers[INSTRUCTION_POINTER] = (greg_t)fault.Instruction;
}

void
HostInitialize(void)
{
    struct sigaction action = { 0 };

    // The test leaves the handler with a long jump when the kernel stops, so the signal must
    // not stay blocked.
    action.sa_sigaction = __OnSignal;
    action.sa_flags = SA_SIGINFO | SA_NODEFER;
    if (sigaction(SIGSEGV, &action, NULL) != 0) {
        perror("sigaction");
        exit(3);
    }
}

void
HostMap(
    uintptr_t address,
    int       pages)
{
    void* memory = mmap((void*)address, (size_t)pages * PAGE_BYTES, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (memory != (void*)address) {
        perror("mmap");
        exit(3);
    }
}

void
HostSetRights(
    uintptr_t       address,
    enum HostRights rights)
{
    static const int protections[] = { PROT_NONE, PROT_READ, PROT_READ | PROT_WRITE };

    if (mprotect((void*)address, PAGE_BYTES, protections[rights]) != 0) {
        perror("mprotect");
        exit(3);
    }
}
