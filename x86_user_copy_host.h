// The host side of x86_user_copy_test.c: real pages, and page faults of the CPU.
//
// This is a file of its own because it needs the signal headers of the host, and the test
// uses the headers of Vali.
#ifndef __X86_USER_COPY_HOST_H__
#define __X86_USER_COPY_HOST_H__

#include <stdint.h>

enum HostRights { HOST_NONE, HOST_READ, HOST_WRITE };

// What the CPU reports about a fault. The test changes Instruction to continue elsewhere.
struct HostFault {
    uintptr_t Address;
    uintptr_t Instruction;
    int       IsWrite;
};

// Implemented by x86_user_copy_test.c.
void OnHostFault(struct HostFault* fault);

// Implemented by x86_user_copy_host.c.
void HostInitialize(void);
void HostMap(uintptr_t address, int pages);
void HostSetRights(uintptr_t address, enum HostRights rights);

#endif // !__X86_USER_COPY_HOST_H__
