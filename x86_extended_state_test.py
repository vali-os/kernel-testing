#!/usr/bin/env python3
"""Check how the x86 kernel turns on and saves the x87, SSE and AVX registers.

x86_extended_state_test.c runs the production xstate.c, cpu.c, thread.c and exceptions.c
with the production assembly of boot.s and _thread.s. A made-up CPU answers CPUID and keeps
CR0, CR4 and XCR0 (x86_extended_state_traps.c). It refuses the writes that a real CPU
refuses. FXSAVE and FXRSTOR run on the host. The test covers CPUs without XSAVE,
without AVX, with AVX, with AVX-512 and AMX, and firmware that left CR4.OSXSAVE set.

It also switches between threads with the production ArchThreadLeave and
ArchThreadEnter. A thread with user code is saved when it leaves and loaded when it
comes. A thread without user code causes neither. No switch writes a control register,
and the exception #NM (device not available) loads nothing.

The test runs for AMD64 and for i386. When the host cannot build or run 32-bit
programs, the i386 assembly is only assembled, and the output says so.

The runner also reads the sources. No x86 kernel file may use the OSXSAVE bit of
CPUID. Every Cpu routine of the two boot.s files must have a caller, and so must the
routines for these registers and for the TS bit in the two _thread.s files.

Needs nasm and clang. CC names another clang. --mutation-check breaks each rule in a
copy of the sources and requires the check to fail. The first mutation is the code
from before xstate.c."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
XSTATE = 'kernel/arch/x86/components/xstate.c'
CPU = 'kernel/arch/x86/components/cpu.c'
THREAD = 'kernel/arch/x86/components/thread.c'
EXCEPTIONS = 'kernel/arch/x86/exceptions/exceptions.c'
C_SOURCES = (XSTATE, CPU, THREAD, EXCEPTIONS)
BOOT = {64: 'kernel/arch/x86/x64/boot.s', 32: 'kernel/arch/x86/x32/boot.s'}
SWITCH = {64: 'kernel/arch/x86/x64/_thread.s', 32: 'kernel/arch/x86/x32/_thread.s'}
INCLUDES = ('kernel/include', 'kernel/arch/x86/components', 'kernel/arch/x86/exceptions', 'boot/include', 'librt/libc/include',
            'librt/libos/include', 'librt/libddk/include', 'librt/libds/include', 'librt/libgracht/include',
            'librt/libacpi/source/include')
TIMEOUT = 30

# The code from before xstate.c, in the places where its rules are now.
OLD_ENABLE = '''    extern void CpuEnableXSave(void);
    extern void CpuEnableAvx(void);
    if (CpuHasFeatures(CPUID_FEAT_ECX_XSAVE | CPUID_FEAT_ECX_OSXSAVE, 0) == OS_EOK) {
        CpuEnableXSave();
        if (CpuHasFeatures(CPUID_FEAT_ECX_AVX, 0) == OS_EOK) {
            CpuEnableAvx();
        }
    }
'''
OLD_ROUTINES_64 = '''CpuEnableXSave:
    mov rax, cr4
    bts rax, 18
    mov cr4, rax
    mov rcx, 0
    xgetbv
    or  eax, 6
    mov rcx, 0
    xsetbv
    ret
CpuEnableAvx:
    mov rax, cr4
    bts rax, 14
    mov cr4, rax
    ret
'''
OLD_ROUTINES_32 = '''_CpuEnableXSave:
    mov eax, cr4
    bts eax, 18
    mov cr4, eax
    mov ecx, 0
    xgetbv
    or  eax, 6
    mov ecx, 0
    xsetbv
    ret
_CpuEnableAvx:
    mov eax, cr4
    bts eax, 14
    mov cr4, eax
    ret
'''
GLOBALS_64 = 'global CpuReadControlRegister4\nglobal CpuWriteControlRegister4\n'
GLOBALS_32 = 'global _CpuReadControlRegister4\nglobal _CpuWriteControlRegister4\n'
OLD_GLOBALS_64 = 'global CpuEnableXSave\nglobal CpuEnableAvx\n'
OLD_GLOBALS_32 = 'global _CpuEnableXSave\nglobal _CpuEnableAvx\n'

CLEAR = '    control &= ~((size_t)__CR4_OSXSAVE);\n'
READ = '    control = CpuReadControlRegister4();\n'
METHOD = '    state->Method   = X86_STATE_SAVE_FXSAVE;\n'
GROUPS = '    state->Groups   = X86_STATE_GROUP_X87 | X86_STATE_GROUP_SSE;\n'
SIZE = '    state->AreaSize = __FXSAVE_AREA_SIZE;\n'
CONTROL = '    memcpy(area + __FXSAVE_OFFSET_CONTROL, &x87Control, sizeof(x87Control));\n'
MXCSR = '    memcpy(area + __FXSAVE_OFFSET_MXCSR, &mxcsr, sizeof(mxcsr));\n'
INITIALIZE = '    X86ExtendedStateInitialize(&cpu->PlatformData.ExtendedState);\n'
ENABLE_CALL = '    X86ExtendedStateEnable();\n'
LOAD_TEST = '        if (__GetSaveMethod() == X86_STATE_SAVE_XSAVE) {\n            load'
SAVE_TEST = '        if (__GetSaveMethod() == X86_STATE_SAVE_XSAVE) {\n            save'
OLD_TEST = '        if (CpuHasFeatures(CPUID_FEAT_ECX_XSAVE | CPUID_FEAT_ECX_OSXSAVE, 0) == OS_EOK) {\n            '
CLEAR_AREA = '    memset(area, 0, size);\n'
ALLOCATE = '    area = kmalloc(size);\n'
NO_AREA = '    if (area == NULL) {\n'
ALIGNED = '    if ((uintptr_t)area & (__AREA_ALIGNMENT - 1)) {\n'
FREE_AREA = '        kfree(area);\n'
CREATE = '    oserr = X86ExtendedStateCreateArea(&threadData->MathBuffer);\n'
HAS_USER = '    return THREADING_RUNMODE(ThreadFlags(thread)) == THREADING_USERMODE;\n'
SAVE_BLOCK = '''    if (__HasUserCode(thread)) {
        if (__GetSaveMethod() == X86_STATE_SAVE_XSAVE) {
            save_fpu_extended((uintptr_t*)threadData->MathBuffer);
        }
        else {
            save_fpu((uintptr_t*)threadData->MathBuffer);
        }
    }
'''
LOAD_BLOCK = SAVE_BLOCK.replace('save_', 'load_')
CHECK_USER = '    if (__HasUserCode(thread)) {\n'
IO_MAP = '    TssUpdateIo(coreBlock, (uint8_t*)memorySpace->PlatformData.TssIoMap);\n'
SET_TS_64 = 'global set_ts\nset_ts:\n    mov rax, cr0\n    bts rax, 3\n    mov cr0, rax\n    ret\n'
SET_TS_32 = 'global _set_ts\n_set_ts:\n    mov eax, cr0\n    bts eax, 3\n    mov cr0, eax\n    ret\n'
RDTSC_64 = '; void _rdtsc(uint64_t *value)\n'
TRAP_KERNEL = '    if (IS_KERNEL_CODE(CONTEXT_IP(context))) {\n        DebugPanic(\n'
TRAP_USER = ('    // In user code only the instruction int 7 is left as a cause.\n'
             '    SignalExecuteLocalThreadTrap(context, SIGFPE, 0, NULL, NULL);\n')

# Each mutation breaks one rule: (reason, word sizes, {file: [(text, replacement)]}).
# The text must occur once.
BOTH = (64, 32)
MUTATIONS = [
    ('the code from before xstate.c', BOTH, {
        XSTATE: [(READ + CLEAR + '    CpuWriteControlRegister4(control);\n', OLD_ENABLE), ('    size_t control;\n', ''),
                 (CONTROL, ''), (MXCSR, '')],
        THREAD: [(LOAD_TEST, OLD_TEST + 'load'), (SAVE_TEST, OLD_TEST + 'save')],
        BOOT[64]: [(GLOBALS_64, OLD_GLOBALS_64), ('CpuReadControlRegister4:\n', OLD_ROUTINES_64 + '.read:\n'),
                   ('CpuWriteControlRegister4:\n', '.write:\n')],
        BOOT[32]: [(GLOBALS_32, OLD_GLOBALS_32), ('_CpuReadControlRegister4:\n', OLD_ROUTINES_32 + '.read:\n'),
                   ('_CpuWriteControlRegister4:\n', '.write:\n')]}),
    ('OSXSAVE stays set', (64,), {XSTATE: [(CLEAR, '')]}),
    ('OSXSAVE is set', (64,), {XSTATE: [(CLEAR, '    control |= __CR4_OSXSAVE;\n')]}),
    ('OSXSAVE is only cleared when CPUID shows it', (64,), {
        XSTATE: [(CLEAR, '    if (CpuHasFeatures(CPUID_FEAT_ECX_OSXSAVE, 0) != OS_EOK) {\n        return;\n    }\n' + CLEAR)]}),
    ('CR4 bit 14 is set', (64,), {XSTATE: [(CLEAR, CLEAR + '    control |= 1 << 14;\n')]}),
    ('CR4 bit 14 is set when the CPU has SMX', (64,), {
        XSTATE: [(CLEAR, CLEAR + '    if (CpuHasFeatures(CPUID_FEAT_ECX_SMX, 0) == OS_EOK) {\n'
                                 '        control |= 1 << 14;\n    }\n')]}),
    ('another CR4 bit is cleared with OSXSAVE', (64,), {XSTATE: [(CLEAR, CLEAR + '    control &= ~(size_t)0x40;\n')]}),
    ('CR4 is written without its old value', (64,), {XSTATE: [(READ, '    control = 0x6F0;\n')]}),
    ('the asm write drops the value', BOTH, {
        BOOT[64]: [('\tmov cr4, rcx\n', '\tmov cr4, rdx\n')],
        BOOT[32]: [('\tmov eax, [esp + 4]\n\tmov cr4, eax\n', '\tmov eax, [esp + 8]\n\tmov cr4, eax\n')]}),
    ('no core clears OSXSAVE', (64,), {CPU: [(ENABLE_CALL, '')]}),
    ('only the boot core clears OSXSAVE', (64,), {
        CPU: [(ENABLE_CALL, ''), (INITIALIZE, INITIALIZE + ENABLE_CALL)]}),
    ('every core logs a line', (64,), {
        CPU: [(INITIALIZE, ''), (ENABLE_CALL, '    X86ExtendedStateInitialize(&GetMachine()->Processor.PlatformData.'
                                              'ExtendedState);\n' + ENABLE_CALL)]}),
    ('no core decides', (64,), {CPU: [(INITIALIZE, '')]}),
    ('the record says XSAVE', (64,), {XSTATE: [(METHOD, '    state->Method   = X86_STATE_SAVE_XSAVE;\n')]}),
    ('the record says XSAVE when the CPU has it', (64,), {
        XSTATE: [(METHOD, '    state->Method   = CpuHasFeatures(CPUID_FEAT_ECX_XSAVE, 0) == OS_EOK ?\n'
                          '        X86_STATE_SAVE_XSAVE : X86_STATE_SAVE_FXSAVE;\n')]}),
    ('the record has the AVX group', (64,), {
        XSTATE: [(GROUPS, '    state->Groups   = X86_STATE_GROUP_X87 | X86_STATE_GROUP_SSE;\n'
                          '    if (CpuHasFeatures(CPUID_FEAT_ECX_AVX, 0) == OS_EOK) {\n        state->Groups |= 4;\n    }\n')]}),
    ('the record has the wrong size', (64,), {XSTATE: [(SIZE, '    state->AreaSize = 4096;\n')]}),
    ('the log line names no size', (64,), {
        XSTATE: [('(0x%x), %u bytes",\n          state->Groups, state->AreaSize);', '(0x%x)",\n          state->Groups);')]}),
    ('the log line needs a trace build', (64,), {XSTATE: [('    DEBUG(', '    TRACE(')]}),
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
    ('the load routine loads nothing', BOTH, {
        SWITCH[64]: [('    fxrstor [rcx]\n', '')], SWITCH[32]: [('\tfxrstor [eax]\n', '')]}),
    ('the save routine saves the x87 registers alone', BOTH, {
        SWITCH[64]: [('    fxsave [rcx]\n', '    fnsave [rcx]\n')], SWITCH[32]: [('\tfxsave [eax]\n', '\tfnsave [eax]\n')]}),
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
        # The test answers UD2 as XGETBV, which the host would run by itself.
        run(['nasm', '-f', f'elf{bits}', '--gprefix', prefix, '-dxgetbv=ud2', source, '-o', target], path)
        objects.append(target)
    return objects


def failure_of(directory, bits, texts, defines=()):
    """Builds and runs the test with the texts in place of the files. Returns the failed check or None."""
    directory.mkdir()
    objects = assemble(directory, bits, texts)
    if any('set_ts();' in text for text in texts.values()):
        defines = [*defines, '-DTS_ROUTINE']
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


def replaced(path, replacements, reason):
    text = (ROOT / path).read_text()
    for before, after in replacements:
        if text.count(before) != 1:
            raise SystemExit(f'{reason}: the text of the mutation is {text.count(before)} times in {path}: {before!r}')
        text = text.replace(before, after)
    return text


def check_mutations(directory, sizes):
    count = 0
    for number, (reason, wanted, files) in enumerate(MUTATIONS):
        texts = {path: replaced(path, replacements, reason) for path, replacements in files.items()}
        defines = ['-DOLD_ROUTINES'] if number == 0 else []
        for bits in wanted:
            if bits not in sizes:
                continue
            failure = failure_of(directory / f'mutant-{number}-{bits}', bits, texts, defines)
            if failure is None:
                raise SystemExit(f'mutation not caught ({bits} bits): {reason}')
            print(f'Rejected mutation ({bits} bits): {reason} ({failure})', flush=True)
            count += 1
    for reason, target, before, after in SOURCE_MUTATIONS:
        text = replaced(target, [(before, after)], reason)
        failure = check_sources(lambda path: text if path == target else (ROOT / path).read_text())
        if failure is None:
            raise SystemExit('mutation not caught: ' + reason)
        print(f'Rejected mutation (sources): {reason} ({failure})', flush=True)
        count += 1
    print(f'{count} mutations rejected, of {len(MUTATIONS) + len(SOURCE_MUTATIONS)} kinds')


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
        for bits in sizes:
            failure = failure_of(directory / f'production-{bits}', bits, {})
            if failure is not None:
                raise SystemExit(f'x86 extended state test failed ({bits} bits): {failure}')
        if args.mutation_check:
            check_mutations(directory, sizes)


if __name__ == '__main__':
    main()
