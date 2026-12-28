/**
 * Runs GetContext of AMD64 or i386 on the host and checks every value that it stores.
 *
 * getcontext_test.py assembles the file of the C library and links it to this one. The call
 * is made in assembly, so the test knows the stack pointer of the caller and the address
 * behind the call.
 */

#include <os/context.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define FILLER 0x5A

#define CHECK(condition) \
    do { \
        if (!(condition)) { \
            printf("check failed: %s\n", #condition); \
            return 1; \
        } \
    } while (0)

int
main(void)
{
    struct {
        Context_t Context;
        uint8_t   Behind[16];
    } area;
    uintptr_t stackPointer;
    uintptr_t next;
    void*     context = &area.Context; // The call may change the register that holds it
    int       result;

    memset(&area, FILLER, sizeof(area));
#if defined(__i386__)
    __asm__ __volatile__(
        "pushl %3\n"
        "movl %%esp, %1\n"
        "movl $0x11, %%ebx\n"
        "call _GetContext\n"
        "1: addl $4, %%esp\n"
        "movl $1b, %2\n"
        : "=&a" (result), "=&S" (stackPointer), "=&D" (next), "+d" (context)
        :
        : "ebx", "ecx", "memory", "cc");
    CHECK(area.Context.Ebx == 0x11);
    CHECK(area.Context.Esi == stackPointer);
    CHECK(area.Context.Edx == (uintptr_t)&area.Context);
#else
    __asm__ __volatile__(
        "movq %%rsp, %1\n"
        "movq $0x11, %%rbx\n"
        "movq $0x12, %%r12\n"
        "movq $0x15, %%r15\n"
        "call GetContext\n"
        "1: leaq 1b(%%rip), %2\n"
        : "=&a" (result), "=&S" (stackPointer), "=&D" (next), "+c" (context)
        :
        : "rbx", "rdx", "r8", "r9", "r10", "r11", "r12", "r15", "memory", "cc");
    CHECK(area.Context.Rbx == 0x11 && area.Context.R12 == 0x12 && area.Context.R15 == 0x15);
    CHECK(area.Context.Rsi == stackPointer);
#endif
    CHECK(result == 0);
    CHECK(CONTEXT_IP(&area.Context) == next);
    CHECK(CONTEXT_SP(&area.Context) == stackPointer);

    // The stack trace of a crash report starts here.
    CHECK(CONTEXT_USERSP(&area.Context) == stackPointer);

    // These say nothing about a context that the program took itself.
    CHECK(area.Context.Irq == 0);
    CHECK(area.Context.ErrorCode == 0);
    CHECK(area.Context.Cs == 0);
    CHECK(area.Context.UserSs == 0);
    for (size_t i = 0; i < sizeof(area.Behind); i++) {
        CHECK(area.Behind[i] == FILLER);
    }
    printf("%d bits: the context has both stack pointers of the caller\n", (int)(sizeof(void*) * 8));
    return 0;
}
