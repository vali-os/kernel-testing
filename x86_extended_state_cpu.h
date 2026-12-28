// The made-up x86 CPU of x86_extended_state_test.c.
//
// The runner includes this file before kernel/arch/x86/cpu/cpu.c and boot/platform-init.c. The macros
// for the CPUID instruction lead to the made-up CPU, and the two guards keep the
// cpuid.h of clang and gcc out.
#ifndef __X86_EXTENDED_STATE_CPU_H__
#define __X86_EXTENDED_STATE_CPU_H__

#define __CPUID_H
#define _CPUID_H_INCLUDED

#include <stdint.h>

enum ModelRegister { MODEL_CR0, MODEL_CR4, MODEL_XCR0 };

// Implemented by x86_extended_state_test.c. An access that a real CPU refuses ends
// the test.
void ModelCpuid(uint32_t leaf, uint32_t subleaf, uint32_t* eax, uint32_t* ebx, uint32_t* ecx, uint32_t* edx);
void     ModelRefuse(const char* what);
uint64_t ModelReadRegister(enum ModelRegister source);
void     ModelWriteRegister(enum ModelRegister target, uint64_t value);

// Implemented by x86_extended_state_traps.c. Afterwards the instructions that access
// CR0, CR4 and XCR0 work on the made-up CPU.
void ModelInstallTraps(void);

#define __cpuid(leaf, a, b, c, d)                ModelCpuid(leaf, 0, &(a), &(b), &(c), &(d))
#define __cpuid_count(leaf, subleaf, a, b, c, d) ModelCpuid(leaf, subleaf, &(a), &(b), &(c), &(d))

#endif // !__X86_EXTENDED_STATE_CPU_H__
