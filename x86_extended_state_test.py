#!/usr/bin/env python3
"""Check how the x86 kernel turns on and saves the x87, SSE and AVX registers.

x86_extended_state_test.c runs the production xstate.c, cpu.c, thread.c and exceptions.c
with the production assembly of boot.s and _thread.s. A made-up CPU answers CPUID and keeps
CR0, CR4 and XCR0 (x86_extended_state_traps.c). It refuses the writes that a real CPU
refuses. The test covers CPUs without XSAVE, without AVX, with AVX, with AVX-512 and AMX,
with a save area that is too large or too small, and firmware that left CR4.OSXSAVE set.
Each kind of CPU is also tried as another core beside a boot core of each kind.

FXSAVE, FXRSTOR, XSAVE and XRSTOR run on the host, with the YMM registers when the host has
AVX. Without it the last line of the test says so, and --mutation-check stops, as some
mutations would not be found.

It also switches between threads with the production ArchThreadLeave and
ArchThreadEnter. A thread with user code is saved when it leaves and loaded when it
comes. A thread without user code causes neither. No switch writes a control register,
and the exception #NM (device not available) loads nothing.

The made-up CPU also checks SMEP (CpuSmepInitialize and CpuSmepEnable of cpu.c), on CPUs with
and without CPUID leaf 7, with firmware that left the bit set, and on cores that differ.
It checks CpuIsAmdZen of cpu.c, which the interrupt code asks before it
changes the lines of the PS/2 controller.

The test runs for AMD64 and for i386. When the host cannot build or run 32-bit
programs, the i386 assembly is only assembled, and the output says so.

The made-up CPU answers CPUID through a function, so the test cannot see that the compiler
joins two reads of CPUID into one. The runner therefore also compiles xstate.c as the kernel
build does and reads the object code. The size of the save area must be read after the write
of XCR0. It uses the compiler of Vali (VALI_CLANG, default /usr/local/valicc/bin/clang), or CC
when there is none, and needs llvm-objdump.

The runner also reads the sources. No x86 kernel file may use the OSXSAVE bit of
CPUID. Every Cpu routine of the two boot.s files must have a caller, and so must the
routines for these registers and for the TS bit in the two _thread.s files.

Needs nasm and clang. CC names another clang. --mutation-check breaks each rule in a
copy of the sources and requires the check to fail."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile

import x86_modules

ROOT = Path(__file__).resolve().parents[1]
XSTATE = x86_modules.source('cpu', 'xstate.c')
CPU = x86_modules.source('cpu', 'cpu.c')
PLATFORM_INIT = x86_modules.source('boot', 'platform-init.c')
THREAD = x86_modules.source('thread', 'thread.c')
EXCEPTIONS = x86_modules.source('exceptions', 'exceptions.c')
C_SOURCES = (XSTATE, CPU, PLATFORM_INIT, THREAD, EXCEPTIONS)
BOOT = {64: x86_modules.source('cpu', 'cpu-x64.s'), 32: x86_modules.source('cpu', 'cpu-x32.s')}
SWITCH = {64: x86_modules.source('thread', 'thread-x64.s'), 32: x86_modules.source('thread', 'thread-x32.s')}
INCLUDES = ('kernel/include', 'kernel/arch/x86/cpu/include', 'kernel/arch/x86/memory/include',
            'kernel/arch/x86/descriptors/include', 'kernel/arch/x86/firmware/smbios/include',
            'kernel/arch/x86/console/include', 'kernel/arch/x86/interrupts/apic/include',
            'kernel/arch/x86/interrupts/pic/include', 'kernel/arch/x86/exceptions',
            'boot/include', 'librt/libc/include',
            'librt/libos/include', 'librt/libddk/system/include', 'librt/libds/include', 'librt/libgracht/include',
            'librt/libacpi/source/include')
TIMEOUT = 30

# What the object code of xstate.c is made with (cmake/*PlatformConfig.cmake, kernel/CMakeLists.txt).
KERNEL_FLAGS = ('-fms-extensions', '-ffreestanding', '-nostdlib', '-nostdlibinc', '-O3', '-mgeneral-regs-only',
                '-DNDEBUG', '-DLIBC_KERNEL', '-D__LIBDS_KERNEL__')
TARGETS = {64: '--target=amd64-uml-vali', 32: '--target=i386-uml-vali'}
CHOOSE_METHOD = 'X86ExtendedStateInitialize'
WRITE_GROUPS, READ_SIZE = 'CpuWriteExtendedControlRegister0', 'CpuReadExtendedStateSize'

GLOBALS_64 = 'global CpuReadControlRegister4\nglobal CpuWriteControlRegister4\n'
GLOBALS_32 = 'global _CpuReadControlRegister4\nglobal _CpuWriteControlRegister4\n'

TURN_ON = ('    CpuWriteControlRegister4(CpuReadControlRegister4() | (size_t)__CR4_OSXSAVE);\n'
           '    CpuWriteExtendedControlRegister0(groups);\n')
TURN_OFF = '    CpuWriteControlRegister4(CpuReadControlRegister4() & ~((size_t)__CR4_OSXSAVE));\n'
HAS_XSAVE = '    if (!(features & CPUID_FEAT_ECX_XSAVE)) {\n'
HAS_LEAF = '    if (eax < __CPUID_LEAF_XSAVE) {\n'
HAS_BASE = '    if (groups != base) {\n'
HAS_AVX = '    if (features & CPUID_FEAT_ECX_AVX) {\n        groups |= eax & X86_STATE_GROUP_AVX;\n    }\n'
SIZE_TEST = '        if (size >= __GetNeededAreaSize(groups) && size <= __AREA_SIZE_MAX) {\n'
SIZE_READ = '        __TurnXsaveOn(groups);\n        size = CpuReadExtendedStateSize();\n'
MACRO_READ = ('static uint32_t\n__ReadSize(void)\n{\n    uint32_t eax, ebx, ecx, edx;\n\n'
              '    __cpuid_count(__CPUID_LEAF_XSAVE, 0, eax, ebx, ecx, edx);\n    return ebx;\n}\n\n')
SMEP_ON = '        CpuWriteControlRegister4(CpuReadControlRegister4() | (size_t)__CR4_SMEP);\n'
SMEP_OFF = '        CpuWriteControlRegister4(CpuReadControlRegister4() & ~((size_t)__CR4_SMEP));\n'
SMEP_LEAF = '    if (cpuRegisters[0] >= __CPUID_LEAF_FEATURES7) {\n'
SMEP_READ = '        __get_cpuid_subleaf(__CPUID_LEAF_FEATURES7, 0, cpuRegisters);\n'
SMEP_TEST = '(cpuRegisters[1] & CPUID_FEAT7_EBX_SMEP) != 0;'
FALL_BACK = '            __TurnXsaveOff();\n'
FOLLOW_OFF = '    if (state->Method == X86_STATE_SAVE_FXSAVE) {\n        __TurnXsaveOff();\n        return OS_EOK;\n    }\n'
CORE_CHECK = '    if ((__GetSupportedGroups() & state->Groups) != state->Groups) {\n'
FOLLOW_ON = '    __TurnXsaveOn(state->Groups);\n'
CONTROL = '    memcpy(area + __FXSAVE_OFFSET_CONTROL, &x87Control, sizeof(x87Control));\n'
MXCSR = '    memcpy(area + __FXSAVE_OFFSET_MXCSR, &mxcsr, sizeof(mxcsr));\n'
INITIALIZE = '    X86ExtendedStateInitialize(&cpu->PlatformData.ExtendedState);\n'
ENABLE_CALL = '    oserr = X86ExtendedStateEnable();\n'
LOAD_TEST = '        if (state->Method == X86_STATE_SAVE_XSAVE) {\n            load'
SAVE_TEST = '        if (state->Method == X86_STATE_SAVE_XSAVE) {\n            save'
OLD_TEST = '        if (CpuHasFeatures(CPUID_FEAT_ECX_XSAVE | CPUID_FEAT_ECX_OSXSAVE, 0) == OS_EOK) {\n            '
CLEAR_AREA = '    memset(area, 0, size);\n'
ALLOCATE = '    area = kmalloc(size);\n'
NO_AREA = '    if (area == NULL) {\n'
ALIGNED = '    if ((uintptr_t)area & (__AREA_ALIGNMENT - 1)) {\n'
FREE_AREA = '        kfree(area);\n'
CREATE = '    oserr = X86ExtendedStateCreateArea(&threadData->MathBuffer);\n'
HAS_USER = '    return THREADING_RUNMODE(ThreadFlags(thread)) == THREADING_USERMODE;\n'
SAVE_BLOCK = '''    if (__HasUserCode(thread)) {
        if (state->Method == X86_STATE_SAVE_XSAVE) {
            save_fpu_extended((uintptr_t*)threadData->MathBuffer, state->Groups);
        }
        else {
            save_fpu((uintptr_t*)threadData->MathBuffer);
        }
    }
'''
SAVE_CALL = 'save_fpu_extended((uintptr_t*)threadData->MathBuffer, state->Groups);'
LOAD_CALL = SAVE_CALL.replace('save_', 'load_')
LOAD_BLOCK = SAVE_BLOCK.replace('save_', 'load_')
CHECK_USER = '    if (__HasUserCode(thread)) {\n'
IO_MAP = '    TssUpdateIo(coreBlock, (uint8_t*)memorySpace->PlatformData.TssIoMap);\n'
SET_TS_64 = 'global set_ts\nset_ts:\n    mov rax, cr0\n    bts rax, 3\n    mov cr0, rax\n    ret\n'
SET_TS_32 = 'global _set_ts\n_set_ts:\n    mov eax, cr0\n    bts eax, 3\n    mov cr0, eax\n    ret\n'
RDTSC_64 = '; void _rdtsc(uint64_t *value)\n'
TRAP_KERNEL = '    if (IS_KERNEL_CODE(CONTEXT_IP(context))) {\n        DebugPanic(\n'
TRAP_USER = ('    // signal is still better than a stopped kernel.\n'
             '    SignalExecuteLocalThreadTrap(context, SIGFPE, 0, NULL, NULL);\n')

ZEN_FAMILY = '#define __AMD_FAMILY_ZEN 0x17U\n'
ZEN_EXTENDED = '    if (family == 0xF) {\n        family += (cpuRegisters[0] >> 20) & 0xFF;\n    }\n'
ZEN_HYGON = '    if (!strncmp(vendor, CPUID_VENDOR_HYGON, 12)) {\n        return 1;\n    }\n'
ZEN_AMD = '    if (strncmp(vendor, CPUID_VENDOR_AMD, 12) != 0) {\n'

FIRST_RECORD = '    state->Method   = X86_STATE_SAVE_FXSAVE;\n'

# Each mutation breaks one rule: (reason, word sizes, {file: [(text, replacement)]}).
# The text must occur once.
BOTH = (64, 32)
MUTATIONS = [
    # The choice (section 5.1 of docs/x86-extended-state-design.md).
    ('XSAVE is only used when CPUID shows OSXSAVE', (64,), {
        XSTATE: [(HAS_XSAVE, '    if ((features & (1u << 26 | 1u << 27)) != (1u << 26 | 1u << 27)) {\n')]}),
    ('XSAVE is used on a CPU without it', (64,), {XSTATE: [(HAS_XSAVE, '    if (0) {\n')]}),
    ('XSAVE is never used', (64,), {XSTATE: [(HAS_XSAVE, '    if (1) {\n')]}),
    ('leaf 0xD is read from a CPU without it', (64,), {XSTATE: [(HAS_LEAF, '    if (0) {\n')]}),
    ('a highest leaf of 0xC is enough', (64,), {
        XSTATE: [(HAS_LEAF, HAS_LEAF.replace('__CPUID_LEAF_XSAVE', '__CPUID_LEAF_XSAVE - 1'))]}),
    ('a highest leaf of 0xD is not enough', (64,), {XSTATE: [(HAS_LEAF, HAS_LEAF.replace('<', '<='))]}),
    ('a CPU whose leaf 0xD lacks the SSE group gets XSAVE', (64,), {XSTATE: [(HAS_BASE, '    if (0) {\n')]}),
    ('AVX is never on', (64,), {XSTATE: [(HAS_AVX, '')]}),
    ('AVX is on without the AVX bit of CPUID', (64,), {XSTATE: [(HAS_AVX, '    groups |= eax & X86_STATE_GROUP_AVX;\n')]}),
    ('AVX is on when leaf 0xD does not list it', (64,), {
        XSTATE: [(HAS_AVX, HAS_AVX.replace('eax & X86_STATE_GROUP_AVX', 'X86_STATE_GROUP_AVX'))]}),
    ('every group of leaf 0xD is on, AVX-512 too', (64,), {
        XSTATE: [(HAS_AVX, HAS_AVX.replace('eax & X86_STATE_GROUP_AVX', 'eax'))]}),
    ('one bit of AVX-512 is on', (64,), {
        XSTATE: [(HAS_AVX, HAS_AVX.replace('eax & X86_STATE_GROUP_AVX', 'eax & (X86_STATE_GROUP_AVX | 0x20)'))]}),
    ('XCR0 is written before CR4', (64,), {
        XSTATE: [(TURN_ON, ''.join(reversed(TURN_ON.splitlines(True))))]}),
    ('XCR0 is not written', (64,), {XSTATE: [(TURN_ON, TURN_ON.splitlines(True)[0])]}),
    ('the groups are added to what firmware left in XCR0', BOTH, {
        BOOT[64]: [('\tmov eax, ecx\n\txor edx, edx\n\txor ecx, ecx\n\txsetbv\n',
                    '\tmov r8d, ecx\n\txor ecx, ecx\n\txgetbv\n\tor eax, r8d\n\txsetbv\n')],
        BOOT[32]: [('\tmov eax, [esp + 4]\n\txor edx, edx\n\txor ecx, ecx\n\txsetbv\n',
                    '\txor ecx, ecx\n\txgetbv\n\tor eax, [esp + 4]\n\txsetbv\n')]}),
    ('XSETBV gets an unknown upper half', BOTH, {
        BOOT[64]: [('\tmov eax, ecx\n\txor edx, edx\n', '\tmov eax, ecx\n\tmov edx, ecx\n')],
        BOOT[32]: [('\tmov eax, [esp + 4]\n\txor edx, edx\n', '\tmov eax, [esp + 4]\n\tmov edx, eax\n')]}),
    ('the routine for the size loses a register of its caller', BOTH, {
        BOOT[64]: [('\tpush rbx\n\tmov eax, 0xD\n', '\tmov eax, 0xD\n'), ('\tpop rbx\n', '')],
        BOOT[32]: [('\tpush ebx\n\tmov eax, 0xD\n', '\tmov eax, 0xD\n'), ('\tpop ebx\n', '')]}),
    ('the routine for the size reads another subleaf', BOTH, {
        path: [('\tmov eax, 0xD\n\txor ecx, ecx\n', '\tmov eax, 0xD\n\tmov ecx, 1\n')] for path in BOOT.values()}),
    ('the routine for the size does not set the subleaf', BOTH, {
        path: [('\tmov eax, 0xD\n\txor ecx, ecx\n', '\tmov eax, 0xD\n')] for path in BOOT.values()}),
    ('the routine for the size does not set the leaf', BOTH, {
        path: [('\tmov eax, 0xD\n\txor ecx, ecx\n', '\txor ecx, ecx\n')] for path in BOOT.values()}),
    ('the routine for the size returns the groups', BOTH, {
        path: [('\tcpuid\n\tmov eax, ebx\n', '\tcpuid\n')] for path in BOOT.values()}),
    ('the size is read before XCR0 is written', (64,), {
        XSTATE: [(SIZE_READ, ''.join(reversed(SIZE_READ.splitlines(True))))]}),
    ('an area that is too large is accepted', (64,), {
        XSTATE: [(SIZE_TEST, SIZE_TEST.replace(' && size <= __AREA_SIZE_MAX', ''))]}),
    ('an area of 4096 bytes is refused', (64,), {XSTATE: [(SIZE_TEST, SIZE_TEST.replace('<=', '<'))]}),
    ('an area that is too small is accepted', (64,), {
        XSTATE: [(SIZE_TEST, SIZE_TEST.replace('size >= __GetNeededAreaSize(groups) && ', ''))]}),
    ('the need does not count AVX', (64,), {XSTATE: [('        size += __XSAVE_AVX_SIZE;\n', '')]}),
    ('the need does not count the header', (64,), {
        XSTATE: [('__FXSAVE_AREA_SIZE + __XSAVE_HEADER_SIZE;', '__FXSAVE_AREA_SIZE;')]}),
    ('a wrong size leaves OSXSAVE set', (64,), {
        XSTATE: [(FALL_BACK, ''), (FOLLOW_OFF, FOLLOW_OFF.replace('        __TurnXsaveOff();\n', ''))]}),
    ('a wrong size gives no error line', (64,), {
        XSTATE: [('            ERROR("X86ExtendedStateInitialize: the CPU', '            TRACE("X86ExtendedStateInitialize: the CPU')]}),
    ('the record has a fixed size', (64,), {XSTATE: [('            state->AreaSize = size;\n', '            state->AreaSize = 832;\n')]}),
    ('OSXSAVE stays set with FXSAVE', (64,), {XSTATE: [(TURN_OFF, '')]}),
    ('OSXSAVE is only cleared when CPUID shows it', (64,), {
        XSTATE: [(TURN_OFF, '    if (CpuHasFeatures(CPUID_FEAT_ECX_OSXSAVE, 0) != OS_EOK) {\n        return;\n    }\n' + TURN_OFF)]}),
    ('CR4 bit 14 is set', (64,), {XSTATE: [('| (size_t)__CR4_OSXSAVE);', '| (size_t)(__CR4_OSXSAVE | 1 << 14));')]}),
    ('CR4 bit 14 is set when the CPU has SMX', (64,), {
        XSTATE: [(TURN_ON, TURN_ON + '    if (CpuHasFeatures(CPUID_FEAT_ECX_SMX, 0) == OS_EOK) {\n'
                                     '        CpuWriteControlRegister4(CpuReadControlRegister4() | 1 << 14);\n    }\n')]}),
    ('another CR4 bit is cleared with OSXSAVE', (64,), {
        XSTATE: [('& ~((size_t)__CR4_OSXSAVE));', '& ~((size_t)(__CR4_OSXSAVE | 0x40)));')]}),
    ('CR4 is written without its old value', (64,), {
        XSTATE: [('CpuReadControlRegister4() | (size_t)', '0x6F0 | (size_t)')]}),
    ('the asm write drops the value', BOTH, {
        BOOT[64]: [('\tmov cr4, rcx\n', '\tmov cr4, rdx\n')],
        BOOT[32]: [('\tmov eax, [esp + 4]\n\tmov cr4, eax\n', '\tmov eax, [esp + 8]\n\tmov cr4, eax\n')]}),
    # Read-only pages count for the kernel (CR0.WP).
    ('the first core of a BIOS boot ignores read-only pages (the code from before)', (64,), {CPU: [('    CpuEnableWriteProtect();\n', '')]}),
    ('the wrong bit of CR0 is set', BOTH, {
        BOOT[64]: [('\tbts rax, 16\t', '\tbts rax, 18\t')], BOOT[32]: [('\tbts eax, 16\t', '\tbts eax, 18\t')]}),
    ('only the first core obeys read-only pages', (64,), {
        CPU: [('    CpuEnableWriteProtect();\n', '    if (ArchProcessorCoreId() == 0) {\n        CpuEnableWriteProtect();\n    }\n')]}),
    ('a second bit of CR0 is set', BOTH, {
        BOOT[64]: [('\tbts rax, 16\t\t; Set Write Protect (Bit 16)\n', '\tbts rax, 16\t\t; Set Write Protect (Bit 16)\n\tbts rax, 29\n')],
        BOOT[32]: [('\tbts eax, 16\t\t; Set Write Protect (Bit 16)\n', '\tbts eax, 16\t\t; Set Write Protect (Bit 16)\n\tbts eax, 29\n')]}),
    ('a bit of CR0 is cleared', BOTH, {
        BOOT[64]: [('\tbts rax, 16\t\t; Set Write Protect (Bit 16)\n', '\tbts rax, 16\t\t; Set Write Protect (Bit 16)\n\tbtr rax, 30\n')],
        BOOT[32]: [('\tbts eax, 16\t\t; Set Write Protect (Bit 16)\n', '\tbts eax, 16\t\t; Set Write Protect (Bit 16)\n\tbtr eax, 30\n')]}),
    ('the write of CR0 is left out', BOTH, {
        BOOT[64]: [('\tmov cr0, rax\n\tret\n', '\tret\n')], BOOT[32]: [('\tmov cr0, eax\n\tret\n', '\tret\n')]}),
    ('the write protection is turned over', BOTH, {
        BOOT[64]: [('\tbts rax, 16\t', '\tbtc rax, 16\t')], BOOT[32]: [('\tbts eax, 16\t', '\tbtc eax, 16\t')]}),
    ('CR0 is written without its old value', BOTH, {
        BOOT[64]: [('\tmov rax, cr0\n\tbts rax, 16', '\tmov eax, 0x80000033\n\tbts rax, 16')],
        BOOT[32]: [('\tmov eax, cr0\n\tbts eax, 16', '\tmov eax, 0x80000033\n\tbts eax, 16')]}),
    # The other cores (M7).
    ('no core follows the record', (64,), {CPU: [(ENABLE_CALL, '    oserr = OS_EOK;\n')]}),
    ('only the boot core clears OSXSAVE', (64,), {XSTATE: [(FOLLOW_OFF, FOLLOW_OFF.replace('        __TurnXsaveOff();\n', '')),
                                                           (FIRST_RECORD, FIRST_RECORD + '    __TurnXsaveOff();\n')]}),
    ('a core does not check its own CPUID', (64,), {XSTATE: [(CORE_CHECK, '    if (0) {\n')]}),
    ('a core checks the CPUID of the boot core', (64,), {
        XSTATE: [(CORE_CHECK, '    if (CpuHasFeatures(CPUID_FEAT_ECX_XSAVE, 0) != OS_EOK) {\n')]}),
    ('one common group is enough for a core', (64,), {
        XSTATE: [(CORE_CHECK, '    if (!(__GetSupportedGroups() & state->Groups)) {\n')]}),
    ('a core with more groups than the boot core is refused', (64,), {
        XSTATE: [(CORE_CHECK, '    if (__GetSupportedGroups() != state->Groups) {\n')]}),
    ('a core turns on what it has and not the record', (64,), {
        XSTATE: [(FOLLOW_ON, '    __TurnXsaveOn(__GetSupportedGroups());\n')]}),
    ('a core writes XCR0 before the check', (64,), {
        XSTATE: [(CORE_CHECK, '    __TurnXsaveOn(state->Groups);\n' + CORE_CHECK)]}),
    ('a core that lacks a group is not reported', (64,), {
        XSTATE: [('        return OS_ENOTSUPPORTED;\n', '        return OS_EOK;\n')]}),
    ('CpuInitializeFeatures hides a missing group', (64,), {CPU: [('    return oserr;\n', '    (void)oserr;\n    return OS_EOK;\n')]}),
    ('every core logs a line', (64,), {
        PLATFORM_INIT: [(INITIALIZE, '')],
        CPU: [(ENABLE_CALL, '    X86ExtendedStateInitialize(&GetMachine()->Processor.PlatformData.'
                            'ExtendedState);\n' + ENABLE_CALL)]}),
    ('no core decides', (64,), {PLATFORM_INIT: [(INITIALIZE, '')]}),
    ('the log line names no size', (64,), {
        XSTATE: [('(0x%x), %u bytes",\n', '(0x%x)",\n'), ('          state->Groups, state->AreaSize);', '          state->Groups);')]}),
    ('the log line always names AVX', (64,), {XSTATE: [('(state->Groups & X86_STATE_GROUP_AVX) ? ', '1 ? ')]}),
    ('the log line always names XSAVE', (64,), {XSTATE: [('state->Method == X86_STATE_SAVE_XSAVE ? ', '1 ? ')]}),
    ('the log line needs a trace build', (64,), {XSTATE: [('    DEBUG(', '    TRACE(')]}),
    # The CPUs with Zen cores.
    ('AMD family 0x16 has Zen cores', (64,), {CPU: [(ZEN_FAMILY, ZEN_FAMILY.replace('0x17', '0x16'))]}),
    ('AMD family 0x17 has no Zen cores', (64,), {CPU: [(ZEN_FAMILY, ZEN_FAMILY.replace('0x17', '0x18'))]}),
    ('the extended family is not added', (64,), {CPU: [(ZEN_EXTENDED, '')]}),
    ('the extended family is always added', (64,), {CPU: [(ZEN_EXTENDED, ZEN_EXTENDED.replace('family == 0xF', '1'))]}),
    ('a Hygon CPU has no Zen cores', (64,), {CPU: [(ZEN_HYGON, '')]}),
    ('every vendor can have Zen cores', (64,), {CPU: [(ZEN_AMD, '    if (0) {\n')]}),
    # The switch with XSAVE.
    ('the save gets all groups', (64,), {THREAD: [(SAVE_CALL, SAVE_CALL.replace('state->Groups', '0xFFFFFFFF'))]}),
    ('the load gets all groups', (64,), {THREAD: [(LOAD_CALL, LOAD_CALL.replace('state->Groups', '0xFFFFFFFF'))]}),
    ('the save routine saves all groups', BOTH, {
        SWITCH[64]: [('    mov eax, edx\n    xor edx, edx\n    xsave64', '    mov eax, -1\n    mov edx, -1\n    xsave64')],
        SWITCH[32]: [('\tmov eax, [esp + 8]\n\txor edx, edx\n\txsave ', '\tmov eax, -1\n\tmov edx, -1\n\txsave ')]}),
    ('the load routine loads all groups', BOTH, {
        SWITCH[64]: [('    mov eax, edx\n    xor edx, edx\n    xrstor64', '    mov eax, -1\n    mov edx, -1\n    xrstor64')],
        SWITCH[32]: [('\tmov eax, [esp + 8]\n\txor edx, edx\n\txrstor ', '\tmov eax, -1\n\tmov edx, -1\n\txrstor ')]}),
    ('the save routine leaves AVX out', BOTH, {
        SWITCH[64]: [('    mov eax, edx\n    xor edx, edx\n    xsave64', '    mov eax, 3\n    xor edx, edx\n    xsave64')],
        SWITCH[32]: [('\tmov eax, [esp + 8]\n\txor edx, edx\n\txsave ', '\tmov eax, 3\n\txor edx, edx\n\txsave ')]}),
    ('the load routine leaves AVX out', BOTH, {
        SWITCH[64]: [('    mov eax, edx\n    xor edx, edx\n    xrstor64', '    mov eax, 3\n    xor edx, edx\n    xrstor64')],
        SWITCH[32]: [('\tmov eax, [esp + 8]\n\txor edx, edx\n\txrstor ', '\tmov eax, 3\n\txor edx, edx\n\txrstor ')]}),
    ('the save routine uses the packed layout', BOTH, {
        SWITCH[64]: [('    xsave64 [rcx]\n', '    xsavec64 [rcx]\n')], SWITCH[32]: [('\txsave [ecx]\n', '\txsavec [ecx]\n')]}),
    ('the save routine cuts the x87 pointers', (64,), {SWITCH[64]: [('    xsave64 [rcx]\n', '    xsave [rcx]\n')]}),
    ('the load routine cuts the x87 pointers', (64,), {SWITCH[64]: [('    xrstor64 [rcx]\n', '    xrstor [rcx]\n')]}),
    # The area.
    ('only the part of FXSAVE is cleared, not the header', (64,), {
        XSTATE: [(CLEAR_AREA, '    memset(area, 0, __FXSAVE_AREA_SIZE);\n')]}),
    ('the header of a new area names a group that is off', (64,), {
        XSTATE: [(CONTROL, CONTROL + '    if (size > 512) {\n        area[513] = 2;\n    }\n')]}),
    ('the header of a new area asks for the packed layout', (64,), {
        XSTATE: [(CONTROL, CONTROL + '    if (size > 512) {\n        area[527] = 0x80;\n    }\n')]}),
    ('a new area is all zeros', (64,), {XSTATE: [(CONTROL, ''), (MXCSR, '')]}),
    ('a new area has no x87 control word', (64,), {XSTATE: [(CONTROL, '')]}),
    ('a new area has no MXCSR', (64,), {XSTATE: [(MXCSR, '')]}),
    ('MXCSR is at the place of its mask', (64,), {
        XSTATE: [('#define __FXSAVE_OFFSET_MXCSR   24', '#define __FXSAVE_OFFSET_MXCSR   28')]}),
    ('MXCSR lets a division by zero stop the program', (64,), {
        XSTATE: [('#define __MXCSR_DEFAULT       0x1F80', '#define __MXCSR_DEFAULT       0x1D80')]}),
    ('a new area is not cleared', (64,), {XSTATE: [(CLEAR_AREA, '')]}),
    ('a fixed length is cleared', (64,), {XSTATE: [(CLEAR_AREA, '    memset(area, 0, 4096);\n')]}),
    ('a thread gets an area without a first state', (64,), {
        THREAD: [(CREATE, '    threadData->MathBuffer = kmalloc(512);\n    oserr = OS_EOK;\n')]}),
    ('the area has a fixed size', (64,), {XSTATE: [(ALLOCATE, '    area = kmalloc(4096);\n')]}),
    ('the size is not the one of the record', (64,), {
        XSTATE: [('GetMachine()->Processor.PlatformData.ExtendedState.AreaSize;', '__FXSAVE_AREA_SIZE;')]}),
    ('a missing block is not noticed', (64,), {XSTATE: [(NO_AREA, '    if (0) {\n')]}),
    ('an area that is not aligned is used', (64,), {XSTATE: [(ALIGNED, '    if (0) {\n')]}),
    ('16 bytes are enough as alignment', (64,), {
        XSTATE: [('#define __AREA_ALIGNMENT 64U\n', '#define __AREA_ALIGNMENT 16U\n')]}),
    ('a refused block is not given back', (64,), {XSTATE: [(FREE_AREA, '')]}),
    ('a failed area does not stop the thread', (64,), {
        THREAD: [('    return oserr;\n}\n\noserr_t\nArchThreadDestroy(', '    return OS_EOK;\n}\n\noserr_t\nArchThreadDestroy(')]}),
    ('the load waits for the first use (the code from before the load at every switch)', BOTH, {
        THREAD: [(LOAD_BLOCK, '    extern void set_ts(void);\n    set_ts();\n')],
        SWITCH[64]: [(RDTSC_64, SET_TS_64 + RDTSC_64)], SWITCH[32]: [(RDTSC_64, SET_TS_32 + RDTSC_64)]}),
    ('the switch loads and sets TS', BOTH, {
        THREAD: [(LOAD_BLOCK, LOAD_BLOCK + '    extern void set_ts(void);\n    set_ts();\n')],
        SWITCH[64]: [(RDTSC_64, SET_TS_64 + RDTSC_64)], SWITCH[32]: [(RDTSC_64, SET_TS_32 + RDTSC_64)]}),
    ('the switch does not save', BOTH, {THREAD: [(SAVE_BLOCK, '')]}),
    ('the switch does not load', BOTH, {THREAD: [(LOAD_BLOCK, '')]}),
    ('a thread without user code is saved', (64,), {THREAD: [(SAVE_BLOCK, SAVE_BLOCK.replace('__HasUserCode(thread)', '1'))]}),
    ('a thread without user code is loaded', (64,), {THREAD: [(LOAD_BLOCK, LOAD_BLOCK.replace('__HasUserCode(thread)', '1'))]}),
    ('only the idle thread counts as one without user code', (64,), {
        THREAD: [(HAS_USER, '    return !(ThreadFlags(thread) & THREADING_IDLE);\n')]}),
    ('a thread that starts in the kernel counts as one without user code', (64,), {
        THREAD: [(HAS_USER, '    return (ThreadFlags(thread) & (THREADING_MODEMASK | THREADING_KERNELENTRY)) == '
                            'THREADING_USERMODE;\n')]}),
    ('a thread counts as one with user code from its transition on', (64,), {
        THREAD: [(HAS_USER, '    return (ThreadFlags(thread) & THREADING_TRANSITION_USERMODE) != 0;\n')]}),
    ('the forked thread of a system call counts as one with user code', (64,), {
        THREAD: [(HAS_USER, '    return (ThreadFlags(thread) & (THREADING_MODEMASK | THREADING_FORKED)) != 0;\n')]}),
    ('the registers of the next thread are loaded into the area of the last one', (64,), {
        THREAD: [(LOAD_BLOCK, LOAD_BLOCK.replace('load_fpu((', 'save_fpu(('))]}),
    ('#NM in user code is ignored', (64,), {EXCEPTIONS: [(TRAP_USER, '')]}),
    ('#NM in user code gives another signal', (64,), {EXCEPTIONS: [(TRAP_USER, TRAP_USER.replace('SIGFPE', 'SIGSEGV'))]}),
    ('#NM in kernel code gives a signal', (64,), {EXCEPTIONS: [(TRAP_KERNEL, TRAP_KERNEL.replace('IS_KERNEL_CODE(CONTEXT_IP(context))', '0'))]}),
    ('#NM in user code is a panic', (64,), {EXCEPTIONS: [(TRAP_KERNEL, TRAP_KERNEL.replace('IS_KERNEL_CODE(CONTEXT_IP(context))', '1'))]}),
    ('#NM loads the registers', (64,), {
        EXCEPTIONS: [(TRAP_USER, '    extern void load_fpu(uintptr_t*);\n    load_fpu(ThreadPlatformBlock('
                                 'CpuCoreCurrentThread(CpuCoreCurrent()))->MathBuffer);\n' + TRAP_USER)]}),
    ('the load asks CPUID', (64,), {THREAD: [(LOAD_TEST, OLD_TEST.replace(' | CPUID_FEAT_ECX_OSXSAVE', '') + 'load')]}),
    ('the save asks CPUID', (64,), {THREAD: [(SAVE_TEST, OLD_TEST.replace(' | CPUID_FEAT_ECX_OSXSAVE', '') + 'save')]}),
    ('the load ignores the record', (64,), {THREAD: [(LOAD_TEST, '        if (0) {\n            load')]}),
    ('the save ignores the record', (64,), {THREAD: [(SAVE_TEST, '        if (0) {\n            save')]}),
    ('SMEP is never turned on', BOTH, {CPU: [(SMEP_ON, SMEP_ON.replace('| (size_t)__CR4_SMEP', '& ~((size_t)__CR4_SMEP)'))]}),
    ('the SMEP of the firmware stays', (64,), {CPU: [(SMEP_OFF, '')]}),
    ('SMEP is turned on without leaf 7', (64,), {CPU: [(SMEP_LEAF, '    if (1) {\n')]}),
    ('SMEP is not turned on with a highest leaf of 7', (64,), {CPU: [(SMEP_LEAF, SMEP_LEAF.replace('>=', '>'))]}),
    ('another bit of leaf 7 counts as SMEP', (64,), {CPU: [(SMEP_TEST, SMEP_TEST.replace('CPUID_FEAT7_EBX_SMEP', '(1U << 8)'))]}),
    ('SMEP is read from another subleaf', (64,), {CPU: [(SMEP_READ, SMEP_READ.replace(', 0,', ', 1,'))]}),
    ('another bit of CR4 is set for SMEP', (64,), {CPU: [('#define __CR4_SMEP (1U << 20)', '#define __CR4_SMEP (1U << 9)')]}),
    ('SMEP is turned on before the kernel has its page tables', (64,), {
        CPU: [('    CpuEnableWriteProtect();\n', '    CpuEnableWriteProtect();\n    CpuSmepEnable();\n')]}),
    ('the boot core does not record SMEP', (64,), {CPU: [('PlatformData.Flags |= X86_CPU_FLAG_SMEP;', 'PlatformData.Flags |= 0;')]}),
    ('another core follows the boot core and not its own CPUID', (64,), {
        CPU: [('    bool isOn = __SetSmep();\n',
               '    bool isOn = (GetMachine()->Processor.PlatformData.Flags & X86_CPU_FLAG_SMEP) != 0;\n    __SetSmep();\n')]}),
    ('a core without SMEP is accepted', (64,), {CPU: [('    if (isOnBootCore && !isOn) {\n', '    if (0) {\n')]}),
    ('a core with SMEP is refused', (64,), {CPU: [('    if (isOnBootCore && !isOn) {\n', '    if (isOnBootCore != isOn) {\n')]}),
    ('nobody hears of a core that differs', (64,), {CPU: [('    if (isOn && !isOnBootCore) {\n', '    if (0) {\n')]}),
    ('the SMAP of the firmware stays', (64,), {CPU: [('(size_t)(__CR4_SMAP | __CR4_PKE)', '(size_t)__CR4_PKE')]}),
    ('the protection keys of the firmware stay', (64,), {CPU: [('(size_t)(__CR4_SMAP | __CR4_PKE)', '(size_t)__CR4_SMAP')]}),
    ('another bit of CR4 is cleared too', (64,), {CPU: [('(size_t)(__CR4_SMAP | __CR4_PKE)', '(size_t)(__CR4_SMAP | __CR4_PKE | 0x40U)')]}),
    ('only the boot core turns SMAP and the keys off', (64,), {CPU: [('    (void)__ClearUnusedProtections();\n', '')]}),
    ('only the other cores turn SMAP and the keys off', (64,), {
        CPU: [('    size_t unused = __ClearUnusedProtections();\n', '    size_t unused = 0;\n')]}),
    ('nobody hears of the SMAP of the firmware', (64,), {
        CPU: [('    size_t unused = __ClearUnusedProtections();\n', '    size_t unused = 0;\n\n    (void)__ClearUnusedProtections();\n')]}),
    ('the load routine loads nothing', BOTH, {
        SWITCH[64]: [('    fxrstor [rcx]\n', '')], SWITCH[32]: [('\tfxrstor [eax]\n', '')]}),
    ('the save routine saves the x87 registers alone', BOTH, {
        SWITCH[64]: [('    fxsave [rcx]\n', '    fnsave [rcx]\n')], SWITCH[32]: [('\tfxsave [eax]\n', '\tfnsave [eax]\n')]}),
]

# Mutations of xstate.c that are only seen in the object code: (reason, replacements).
OBJECT_MUTATIONS = [
    ('the size is read with the macro of the compiler', [
        ('CpuReadExtendedStateSize();', '__ReadSize();'),
        ('static void\n__TurnXsaveOn(', MACRO_READ + 'static void\n__TurnXsaveOn(')]),
    ('the size is read before XCR0 is written', [(SIZE_READ, ''.join(reversed(SIZE_READ.splitlines(True))))]),
]

# Mutations of the rules that the runner reads in the sources: (reason, file, text, replacement).
SOURCE_MUTATIONS = [
    ('the save asks CPUID for OSXSAVE', THREAD, SAVE_TEST, OLD_TEST + 'save'),
    ('a routine of the AMD64 boot.s has no caller', BOOT[64], GLOBALS_64, GLOBALS_64 + 'global CpuEnableAvx\n'),
    ('a routine of the i386 boot.s has no caller', BOOT[32], GLOBALS_32, GLOBALS_32 + 'global _CpuEnableXSave\n'),
    ('a routine for TS of the AMD64 _thread.s has no caller', SWITCH[64], 'global load_fpu\n', 'global load_fpu\nglobal set_ts\n'),
    ('a routine of the i386 _thread.s has no caller', SWITCH[32], 'global _load_fpu\n', 'global _load_fpu\nglobal _init_fpu\n'),
]


def run(command, what):
    """Runs a build step. An error stops the runner, as it says nothing about the kernel."""
    result = subprocess.run([str(part) for part in command], capture_output=True, text=True, timeout=120)
    if result.returncode != 0:
        raise SystemExit(f'cannot build {what}:\n{result.stdout}{result.stderr}')


def can_run_32_bit(directory):
    source = directory / 'probe.c'
    source.write_text('#include <stdio.h>\nint main(void) { return sizeof(void*) == 4 ? 0 : 1; }\n')
    binary = directory / 'probe'
    try:
        subprocess.run([os.environ.get('CC', 'clang'), '-m32', str(source), '-o', str(binary)], check=True,
                       capture_output=True, timeout=60)
        return subprocess.run([str(binary)], timeout=10).returncode == 0
    except (OSError, subprocess.CalledProcessError):
        return False


def assemble(directory, bits, texts):
    """Assembles boot.s and _thread.s. Every symbol gets the prefix asm_."""
    objects = []
    for path in (BOOT[bits], SWITCH[bits]):
        source = directory / f'{Path(path).stem}{bits}.s'
        source.write_text(texts.get(path) or (ROOT / path).read_text())
        target = source.with_suffix('.o')
        # C names start with an underscore on i386, which completes the prefix.
        prefix = 'asm' if bits == 32 else 'asm_'
        # The test answers UD2 as XGETBV and HLT as CPUID. The host would run both by itself.
        run(['nasm', '-f', f'elf{bits}', '--gprefix', prefix, '-dxgetbv=ud2', '-dcpuid=hlt', source, '-o', target],
            path)
        objects.append(target)
    return objects


def failure_of(directory, bits, texts):
    """Builds and runs the test with the texts in place of the files. Returns the failed check or None."""
    directory.mkdir()
    objects = assemble(directory, bits, texts)
    defines = ['-DTS_ROUTINE'] if any('set_ts();' in text for text in texts.values()) else []
    flags = [os.environ.get('CC', 'clang'), f'-m{bits}', '-std=gnu11', '-fms-extensions', '-O1', '-g',
             '-mno-red-zone', '-fno-pie', '-ffunction-sections', '-fdata-sections', '-Werror=implicit-function-declaration',
             '-DMOLLENOS', '-DVALI', '-D__LIBDS_KERNEL__', '-DKERNELAPI=', '-DKERNELABI=', '-DSERVICEAPI=',
             '-DSERVICEABI=', '-D__time64_t=int64_t', '-DNDEBUG', '-Wno-macro-redefined',
             '-fsanitize=undefined', '-fno-sanitize-recover=all', *defines]
    for include in INCLUDES:
        flags += ['-I', ROOT / include]
    for path in C_SOURCES:
        source = directory / Path(path).name
        source.write_text(texts.get(path) or (ROOT / path).read_text())
        target = source.with_suffix('.o')
        # The kernel is built without the floating point and vector registers.
        run(flags + ['-mgeneral-regs-only', '-include', ROOT / 'testing/x86_extended_state_cpu.h', '-c', source,
                     '-o', target], path)
        objects.append(target)
    # The signal headers of the host and the headers of Vali do not go together.
    traps = directory / 'traps.o'
    run([os.environ.get('CC', 'clang'), f'-m{bits}', '-std=gnu11', '-O1', '-fno-pie', '-c',
         ROOT / 'testing/x86_extended_state_traps.c', '-o', traps], 'the trap handler')
    objects.append(traps)
    binary = directory / 'x86-extended-state'
    run(flags + [ROOT / 'testing/x86_extended_state_test.c', *objects, '-no-pie', '-Wl,--gc-sections',
                 '-Wl,-z,noexecstack', '-o', binary], 'the test')
    try:
        result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=TIMEOUT)
    except subprocess.TimeoutExpired:
        raise SystemExit(f'the test hangs in {directory}')
    if result.returncode == 0:
        print(result.stdout, end='', flush=True)
        return None
    match = re.search(r'^check failed: (.*)$', result.stdout, re.M)
    if result.returncode != 1 or match is None:
        raise SystemExit(f'the test ended with {result.returncode} without a failed check:\n'
                         f'{result.stdout}{result.stderr}')
    return match[1]


def check_sources(read):
    """Returns the first rule that the sources break, or None. read gives the text of a file."""
    sources = {}
    for source in sorted((ROOT / 'kernel/arch/x86').rglob('*.c')):
        path = source.relative_to(ROOT).as_posix()
        sources[path] = re.sub(r'//[^\n]*|/\*.*?\*/', '', read(path), flags=re.S)
    for path, text in sources.items():
        if 'CPUID_FEAT_ECX_OSXSAVE' in text:
            return f'{path} uses the OSXSAVE bit of CPUID'
    for path in (*BOOT.values(), *SWITCH.values()):
        for name in re.findall(r'^global _?(Cpu\w+|\w+_fpu\w*|\w+_ts)$', read(path), re.M):
            if not any(re.search(rf'^(?!extern).*\b{name}\(', text, re.M) for text in sources.values()):
                return f'{path}: nothing calls {name}'
    return None


def check_object(directory, bits, texts):
    """Compiles xstate.c as the kernel build does. Returns what is wrong with the read of the size, or None."""
    directory.mkdir()
    source, target = directory / 'xstate.c', directory / 'xstate.o'
    source.write_text(texts.get(XSTATE) or (ROOT / XSTATE).read_text())
    compiler = os.environ.get('VALI_CLANG', '/usr/local/valicc/bin/clang')
    if Path(compiler).is_file():
        command = [compiler, TARGETS[bits]]
    else:
        command = [os.environ.get('CC', 'clang'), f'-m{bits}', '-DMOLLENOS', '-DVALI', '-DKERNELAPI=', '-DKERNELABI=',
                   '-DSERVICEAPI=', '-DSERVICEABI=', '-D__time64_t=__INT64_TYPE__']
    for include in INCLUDES:
        command += ['-I', ROOT / include]
    run([*command, *KERNEL_FLAGS, '-c', source, '-o', target], f'{XSTATE} with the flags of the kernel')
    result = subprocess.run(['llvm-objdump', '-d', '-r', '--no-show-raw-insn', str(target)], capture_output=True,
                            text=True, timeout=TIMEOUT)
    if result.returncode != 0:
        raise SystemExit(f'cannot read the object code of {XSTATE}:\n{result.stderr}')
    body = re.search(rf'^[0-9a-f]+ <_?{CHOOSE_METHOD}>:\n(.*?)(?=^[0-9a-f]+ <|\Z)', result.stdout, re.M | re.S)
    # The steps in the order of the code: a read of CPUID, a jump, or a call of one of the two routines.
    steps = [step.lstrip('_') for step in re.findall(
        rf'\b(cpuid|j[a-z]+)\b|IMAGE_REL_\w+\s+(\w+)|R_\w+\s+(\w+)', body[1] if body else '')
        for step in step if step]
    steps = [step for step in steps if step in ('cpuid', WRITE_GROUPS, READ_SIZE) or re.fullmatch('j[a-z]+', step)]
    if steps.count(WRITE_GROUPS) != 1:
        return f'{CHOOSE_METHOD} writes XCR0 {steps.count(WRITE_GROUPS)} times in the object code, not once'
    behind = steps[steps.index(WRITE_GROUPS) + 1:]
    if behind[:1] != [READ_SIZE]:
        reads = steps.count('cpuid')
        return (f'the object code reads no size right after the write of XCR0 (CPUID {reads} times in the function, '
                f'{behind.count("cpuid")} times after the write)')
    return None


def replaced(path, replacements, reason):
    text = (ROOT / path).read_text()
    for before, after in replacements:
        if text.count(before) != 1:
            raise SystemExit(f'{reason}: the text of the mutation is {text.count(before)} times in {path}: {before!r}')
        text = text.replace(before, after)
    return text


def host_has_avx():
    """Whether the kernel of the host lets programs use AVX. /proc/cpuinfo only lists it then."""
    return re.search(r'^flags\s*:.*\bxsave\b.*\bavx\b', Path('/proc/cpuinfo').read_text(), re.M) is not None


def check_mutations(directory, sizes):
    if not host_has_avx():
        raise SystemExit('--mutation-check needs a host with XSAVE and AVX')
    count = 0
    for number, (reason, wanted, files) in enumerate(MUTATIONS):
        texts = {path: replaced(path, replacements, reason) for path, replacements in files.items()}
        for bits in wanted:
            if bits not in sizes:
                continue
            failure = failure_of(directory / f'mutant-{number}-{bits}', bits, texts)
            if failure is None:
                raise SystemExit(f'mutation not caught ({bits} bits): {reason}')
            print(f'Rejected mutation ({bits} bits): {reason} ({failure})', flush=True)
            count += 1
    for number, (reason, replacements) in enumerate(OBJECT_MUTATIONS):
        for bits in TARGETS:
            failure = check_object(directory / f'object-{number}-{bits}', bits,
                                   {XSTATE: replaced(XSTATE, replacements, reason)})
            if failure is None:
                raise SystemExit(f'mutation not caught ({bits} bits): {reason}')
            print(f'Rejected mutation (object code, {bits} bits): {reason} ({failure})', flush=True)
            count += 1
    for reason, target, before, after in SOURCE_MUTATIONS:
        text = replaced(target, [(before, after)], reason)
        failure = check_sources(lambda path: text if path == target else (ROOT / path).read_text())
        if failure is None:
            raise SystemExit('mutation not caught: ' + reason)
        print(f'Rejected mutation (sources): {reason} ({failure})', flush=True)
        count += 1
    print(f'{count} mutations rejected, of {len(MUTATIONS) + len(OBJECT_MUTATIONS) + len(SOURCE_MUTATIONS)} kinds')


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='vali-x86-extended-state-') as name:
        directory = Path(name)
        sizes = [64]
        if can_run_32_bit(directory):
            sizes.append(32)
        else:
            assemble(directory, 32, {})
            print('32 bits: assembled, but never run, as this host runs no 32-bit programs')
        failure = check_sources(lambda path: (ROOT / path).read_text())
        if failure is not None:
            raise SystemExit('x86 extended state test failed: ' + failure)
        for bits in TARGETS:
            failure = check_object(directory / f'object-{bits}', bits, {})
            if failure is not None:
                raise SystemExit(f'x86 extended state test failed ({bits} bits): {failure}')
        print('object code: the size is read after the write of XCR0, on AMD64 and i386', flush=True)
        for bits in sizes:
            failure = failure_of(directory / f'production-{bits}', bits, {})
            if failure is not None:
                raise SystemExit(f'x86 extended state test failed ({bits} bits): {failure}')
        if args.mutation_check:
            check_mutations(directory, sizes)


if __name__ == '__main__':
    main()
