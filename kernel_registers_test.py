#!/usr/bin/env python3
"""Check that kernel code and fast interrupt handlers stay away from the floating
point and vector registers.

A thread switch saves these registers for the thread. Nothing saves them when an
interrupt or a system call enters the kernel. Kernel code that uses one of them
destroys data of the interrupted program. The fast interrupt handler of a driver
runs in the kernel's interrupt path, so the same rule holds for it.

  testing/kernel_registers_test.py build/amd64 build/arm64

reads the binaries in the bin directory of each build, together with their linker
maps. It builds nothing there. It checks:

- the kernel: only the routines in KERNEL_ROUTINES may use the registers, and each
  of them must be there,
- every fast handler in HANDLERS: neither the handler nor a function it calls
  directly may use them. The kernel maps no other function of the module, so a
  direct call is a fault as well,
- every binary: a call that registers a fast handler must be in a module that is in
  HANDLERS, and the handler must be on the list of that module.

It always checks the sources as well: each function with the parameters of a fast
handler must be in HANDLERS, and its definition must carry DDK_IRQ_HANDLER
(ddk/interrupts/interrupt.h). The mark tells the compiler to use general registers
only. A binary does not show whether it was there: a handler without it may be clean
today and use a vector register after the next change. The sources also cover modules
that no given build has.

The registers are x87, MMX, XMM, YMM, ZMM and the mask registers on x86, and the
vector and floating point registers with FPCR and FPSR on AArch64.

Needs llvm-objdump. --mutation-check links small binaries with faults and requires
the check to name each fault. It also shows for each architecture that the mark of the
header works, as clang accepts some forms of it and ignores them. It needs the Vali
compiler (VALI_CLANG, by default /usr/local/valicc/bin/clang) and lld-link, and no
build."""
import argparse
import bisect
from collections import namedtuple
import contextlib
import io
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
AMD64, I386, AARCH64 = 'amd64', 'i386', 'aarch64'
MACHINES = {0x8664: AMD64, 0x014C: I386, 0xAA64: AARCH64}

# The kernel routines that may use the registers, and why.
X86_ROUTINES = {
    'save_fpu': 'saves the registers of a thread with FXSAVE',
    'load_fpu': 'loads the registers of a thread with FXRSTOR',
    'save_fpu_extended': 'saves the registers of a thread with XSAVE',
    'load_fpu_extended': 'loads the registers of a thread with XRSTOR',
    'CpuEnableFpu': 'resets the x87 unit when a core starts',
}
KERNEL_ROUTINES = {
    AMD64: X86_ROUTINES,
    I386: X86_ROUTINES,
    AARCH64: {
        'Arm64SaveFp': 'saves the registers of a thread',
        'Arm64RestoreFp': 'loads the registers of a thread',
    },
}

# The modules that register a fast handler, and their handlers. With passed set, one
# function registers a handler that it got from its caller or keeps in a structure,
# so the call itself does not show which handler it is.
Module = namedtuple('Module', 'handlers passed', defaults=(False,))
HANDLERS = {
    'ahci': Module(['OnFastInterrupt']),
    'bcm-display': Module(['BcmDisplayPvFastInterrupt', 'BcmDisplayHotplugFastInterrupt']),
    'designware-i2c': Module(['DesignwareFastInterrupt']),
    'deviced': Module(['AcpiSciFastHandler', '__Rp1CompleteInterrupt'], passed=True),
    'e1000e': Module(['E1000eFastInterrupt']),
    'edu-intx': Module(['__Interrupt']),
    'edu-msi': Module(['__Interrupt']),
    'edu-next': Module(['__Interrupt']),
    'ehci': Module(['OnFastInterrupt'], passed=True),
    'genet': Module(['GenetFastInterrupt']),
    'i2c-hid': Module(['I2CHidFastInterrupt']),
    'nvme': Module(['NvmeInterruptHandler']),
    'ohci': Module(['OnFastInterrupt'], passed=True),
    'pl011': Module(['Pl011FastInterrupt']),
    'ps2': Module(['PS2KeyboardFastInterrupt', 'PS2MouseFastInterrupt'], passed=True),
    'qcom-geni-i2c': Module(['GeniFastInterrupt']),
    'rocker-msix': Module(['__Interrupt']),
    'rp1-gem': Module(['Rp1GemFastInterrupt']),
    'sdhci': Module(['SDHCIFastInterrupt']),
    'uhci': Module(['OnFastInterrupt'], passed=True),
    'v3d': Module(['V3dFastInterrupt']),
    'virtio-blk': Module(['OnFastInterrupt']),
    'virtio-net': Module(['OnFastInterrupt']),
    'xhci': Module(['OnFastInterrupt'], passed=True),
}
# Modules whose handlers depend on the platform. A handler may be missing in a build.
# deviced has the ACPI interrupt on x86 and the one of the RP1 on a Raspberry Pi.
PLATFORM_MODULES = ('deviced',)

# The functions of libddk that hand a fast handler to the kernel. The number is the
# place of the handler among the arguments, or None when a structure holds it.
REGISTRARS = {'DeviceInterruptSetHandler': 2, 'DeviceInterruptBusHandlerBind': None}

# Where drivers live, for the check of the sources.
SOURCE_DIRECTORIES = ('modules', 'services', 'testing/modules')

X86_REGISTER = re.compile(r'%(?:st\b|mm\d|[xyz]mm\d|k[0-7]\b)')
# These use the registers without naming one.
X86_MNEMONIC = re.compile(r'(?:f[a-z0-9]+|wait|emms|v?(?:ld|st)mxcsr|xsave\w*|xrstor\w*|vzero\w+)$')
ARM_REGISTER = re.compile(r'(?<![\w#])(?:[vqdshbz]\d{1,2}(?:\.\w+)?(?!\w)|p\d{1,2}(?:\.[bhsd]|/[mz])?(?!\w)|fpcr|fpsr)',
                          re.I)

Instruction = namedtuple('Instruction', 'address mnemonic operands text')
Finding = namedtuple('Finding', 'binary function address text')


class CheckError(Exception):
    """The check cannot be made, for example because a map does not fit its binary."""


def touches_registers(machine, instruction):
    if machine == AARCH64:
        return ARM_REGISTER.search(instruction.operands) is not None
    return (X86_MNEMONIC.match(instruction.mnemonic) is not None
            or X86_REGISTER.search(instruction.operands) is not None)


class Binary:
    """A linked binary with the functions of its linker map."""

    def __init__(self, path):
        self.path = path
        self.name = path.stem
        self.__read_header(path.read_bytes())
        self.__read_map(path.with_suffix('.map'))
        self.instructions = None

    def __read_header(self, data):
        header = struct.unpack_from('<I', data, 0x3C)[0]
        if data[header:header + 4] != b'PE\0\0':
            raise CheckError(f'{self.path} is no PE file')
        machine, sections = struct.unpack_from('<HH', data, header + 4)
        size = struct.unpack_from('<H', data, header + 20)[0]
        if machine not in MACHINES:
            raise CheckError(f'{self.path} is for an unknown machine {machine:#x}')
        self.machine = MACHINES[machine]
        optional = header + 24
        self.base = struct.unpack_from('<I', data, optional + 28)[0] if self.machine == I386 else \
            struct.unpack_from('<Q', data, optional + 24)[0]
        self.text_size = None
        for i in range(sections):
            section = optional + size + 40 * i
            if data[section:section + 8].rstrip(b'\0') == b'.text':
                self.text_size, self.text_start = struct.unpack_from('<II', data, section + 8)

    def __read_map(self, path):
        """Reads the addresses of all functions, static ones included."""
        if not path.exists():
            raise CheckError(f'{self.path} has no linker map')
        self.functions = {}
        in_text = False
        for line in path.read_text(errors='replace').splitlines():
            match = re.match(r'([0-9a-f]{8}) ([0-9a-f]{8}) +(\d+) (\s*)(\S.*)$', line)
            if match is None:
                continue
            address, size, indent, name = int(match[1], 16), int(match[2], 16), len(match[4]), match[5].strip()
            if indent == 0:
                in_text = name == '.text'
                if in_text and (address, size) != (self.text_start, self.text_size):
                    raise CheckError(f'{path} does not belong to {self.path}: .text differs')
            elif in_text and indent > 8:
                if self.machine == I386 and name.startswith('_'):
                    name = name[1:]
                names = self.functions.setdefault(self.base + address, [])
                if name not in names:
                    names.append(name)
        if not self.functions:
            raise CheckError(f'{path} names no function')
        self.starts = sorted(self.functions)

    def disassemble(self):
        if self.instructions is not None:
            return
        listing = subprocess.run(['llvm-objdump', '-d', '--no-show-raw-insn', '--section=.text', str(self.path)],
                                 check=True, capture_output=True, text=True, timeout=300).stdout
        self.instructions = []
        for line in listing.splitlines():
            match = re.match(r'\s*([0-9a-f]+):\s+(\S+)\s*(.*)$', line)
            if match is None:
                continue
            text = re.sub(r'\s+', ' ', f'{match[2]} {match[3]}').strip()
            # Names and comments of the disassembler are no operands.
            operands = re.sub(r'<[^>]*>|\s(?:#|//|;)\s.*$', '', match[3])
            self.instructions.append(Instruction(int(match[1], 16), match[2], operands.strip(), text))
        self.addresses = [instruction.address for instruction in self.instructions]
        if not self.instructions:
            raise CheckError(f'{self.path} has no code')

    def index(self, address):
        """The index of the instruction at the address, or None."""
        position = bisect.bisect_left(self.addresses, address)
        return position if position < len(self.addresses) and self.addresses[position] == address else None

    def start_of(self, address):
        """The address of the function that holds the address."""
        position = bisect.bisect_right(self.starts, address)
        return self.starts[position - 1] if position else None

    def names_at(self, address):
        return self.functions.get(self.start_of(address), ['?'])

    def address_of(self, name):
        return [address for address, names in self.functions.items() if name in names]

    def body(self, start):
        """The instructions from the start of a function to the next one."""
        first = self.index(start)
        if first is None:
            raise CheckError(f'{self.path}: {self.functions.get(start)} does not start at an instruction')
        position = bisect.bisect_right(self.starts, start)
        end = self.starts[position] if position < len(self.starts) else self.addresses[-1] + 1
        return self.instructions[first:bisect.bisect_left(self.addresses, end)]

    def target(self, instruction):
        """The target of a direct call or jump, or None."""
        branch = r'(?:b(?:\.\w+|l)?|cbn?z|tbn?z)$' if self.machine == AARCH64 else r'(?:call|jmp|j)\w*$'
        if not re.match(branch, instruction.mnemonic):
            return None
        match = re.search(r'(?:^|[ ,])0x([0-9a-f]+)$', instruction.operands.strip())
        return int(match[1], 16) if match else None

    def finding(self, instruction):
        return Finding(self.name, '/'.join(self.names_at(instruction.address)), instruction.address, instruction.text)


def check_kernel(binary):
    """Returns the uses of the registers outside the listed routines, and the missing routines."""
    binary.disassemble()
    allowed = KERNEL_ROUTINES[binary.machine]
    findings = []
    for instruction in binary.instructions:
        if touches_registers(binary.machine, instruction):
            if not set(binary.names_at(instruction.address)) & set(allowed):
                findings.append(binary.finding(instruction))
    missing = [name for name in allowed if not binary.address_of(name)]
    return findings, [f'{binary.name}: the listed routine {name} is missing' for name in missing]


def check_handler(binary, start):
    """Returns the uses of the registers in a handler and in all functions it reaches
    directly, and a problem for each direct call out of the handler."""
    findings, problems, seen, waiting = [], [], set(), [start]
    while waiting:
        function = waiting.pop()
        if function in seen:
            continue
        seen.add(function)
        for instruction in binary.body(function):
            if touches_registers(binary.machine, instruction):
                findings.append(binary.finding(instruction))
            target = binary.target(instruction)
            if target is None or binary.start_of(target) is None:
                continue
            waiting.append(binary.start_of(target))
            if function == start and binary.start_of(target) != start:
                problems.append(f'{binary.name}: the handler {"/".join(binary.functions[start])} calls '
                                f'{"/".join(binary.names_at(target))} directly at {instruction.address:#x}, '
                                'and the kernel does not map it')
    return sorted(findings, key=lambda finding: finding.address), problems


def passed_function(binary, call, argument):
    """Follows a register argument of a call back to the address that was loaded into
    it. Returns the address of a function, or None when it is not visible."""
    function = binary.start_of(call.address)
    before = binary.body(function)
    before = before[:next(i for i, item in enumerate(before) if item.address == call.address)]
    if binary.machine == I386:
        # Arguments are pushed. The address of a function is a constant.
        for instruction in reversed(before[-16:]):
            match = re.match(r'\$0x([0-9a-f]+)$', instruction.operands)
            if instruction.mnemonic == 'pushl' and match and int(match[1], 16) in binary.functions:
                return int(match[1], 16)
        return None

    register = {AMD64: ['%rcx', '%rdx', '%r8', '%r9'], AARCH64: ['x0', 'x1', 'x2', 'x3']}[binary.machine][argument]
    offset = 0
    for instruction in reversed(before):
        operands = [part.strip() for part in instruction.operands.split(',')]
        if binary.machine == AMD64:
            if operands[-1] != register:
                continue
            match = re.search(r'# 0x([0-9a-f]+)', instruction.text)
            if instruction.mnemonic == 'leaq' and match:
                return int(match[1], 16) if int(match[1], 16) in binary.functions else None
            if instruction.mnemonic != 'movq' or not re.match(r'%r\w+$', operands[0]):
                return None
            register = operands[0]
        else:
            if operands[0] != register or instruction.mnemonic.startswith(('st', 'cb', 'tb', 'cmp')):
                continue
            if instruction.mnemonic == 'adrp':
                address = int(operands[1], 16) + offset
                return address if address in binary.functions else None
            if instruction.mnemonic == 'adr':
                address = int(operands[1].lstrip('#'), 16)
                return address if address in binary.functions else None
            if instruction.mnemonic == 'add' and len(operands) == 3 and operands[2].startswith('#'):
                register, offset = operands[1], offset + int(operands[2][1:], 0)
            elif instruction.mnemonic == 'mov' and re.match(r'x\d+$', operands[1]):
                register = operands[1]
            else:
                return None
    return None


def check_registrations(binary):
    """Returns the problems of a binary that hands a fast handler to the kernel."""
    registrars = {address: name for name in REGISTRARS for address in binary.address_of(name)}
    module = HANDLERS.get(binary.name)
    if not registrars:
        expected = module is not None and binary.name not in PLATFORM_MODULES
        return [f'{binary.name}: is on the list of handlers, but registers none'] if expected else []
    binary.disassemble()
    problems, calls = [], 0
    for instruction in binary.instructions:
        name = registrars.get(binary.target(instruction))
        if name is None:
            continue
        calls += 1
        where = f'{binary.name}: {"/".join(binary.names_at(instruction.address))} at {instruction.address:#x}'
        if module is None:
            problems.append(f'{where} calls {name}, and the module is not on the list of handlers')
            continue
        argument = REGISTRARS[name]
        handler = passed_function(binary, instruction, argument) if argument is not None else None
        if handler is None:
            if not module.passed:
                problems.append(f'{where} calls {name} with a handler that the check cannot see')
        elif not set(binary.functions[handler]) & set(module.handlers):
            problems.append(f'{where} registers {"/".join(binary.functions[handler])}, which is not on the list')
    if module and not calls and binary.name not in PLATFORM_MODULES:
        problems.append(f'{binary.name}: is on the list of handlers, but registers none')
    return problems


def check_build(directory):
    """Checks one build. Returns (lines to print, register uses, other problems)."""
    binaries = Path(directory) / 'bin'
    kernel = binaries / 'kernel.mos'
    if not kernel.exists():
        raise CheckError(f'{kernel} does not exist')
    binary = Binary(kernel)
    machine = binary.machine
    findings, problems = check_kernel(binary)
    lines = [f'{directory} ({machine})', f'  kernel: {len(binary.instructions)} instructions, '
             f'{len(findings)} use the registers outside the {len(KERNEL_ROUTINES[machine])} listed routines']
    seen, clean, absent = set(), [], []
    for path in sorted([*binaries.glob('*.dll'), *binaries.glob('*.run'), *binaries.glob('*.mos')]):
        if path == kernel:
            continue
        binary = Binary(path)
        if binary.machine != machine:
            raise CheckError(f'{path} is for {binary.machine}, and the kernel for {machine}')
        problems += check_registrations(binary)
        if binary.name not in HANDLERS:
            continue
        seen.add(binary.name)
        for handler in HANDLERS[binary.name].handlers:
            starts = binary.address_of(handler)
            if not starts and binary.name in PLATFORM_MODULES:
                absent.append(f'{binary.name}:{handler}')
                continue
            if len(starts) != 1:
                problems.append(f'{binary.name}: the handler {handler} is there {len(starts)} times')
                continue
            binary.disassemble()
            used, calls = check_handler(binary, starts[0])
            findings += used
            problems += calls
            if not used and not calls:
                clean.append(f'{binary.name}:{handler}')
    lines.append(f'  fast handlers without such a register: {len(clean)}')
    lines += ['    ' + ', '.join(clean[i:i + 3]) for i in range(0, len(clean), 3)]
    absent = sorted([*absent, *(set(HANDLERS) - seen)])
    if absent:
        lines.append(f'  not in this build: {", ".join(absent)}')
    return lines, findings, problems


MARK = 'DDK_IRQ_HANDLER'
MARK_HEADER = 'librt/libddk/system/include/ddk/interrupts/interrupt.h'


def source_handlers(directory):
    """Every function under the directory that takes the parameters of a fast handler,
    with a (source, marked) pair for each definition."""
    found = {}
    for source in sorted(directory.rglob('*.c')):
        text = re.sub(r'//[^\n]*|/\*.*?\*/', '', source.read_text(errors='replace'), flags=re.S)
        for match in re.finditer(r'(\w+)\s*\(\s*(?:_In_\s+)?InterruptFunctionTable_t\s*\*[^;{]*\)\s*\{', text):
            # The definition starts behind the last statement, function or directive.
            start = re.split(r'[;}]|^\s*#[^\n]*$', text[:match.start()], flags=re.M)[-1]
            found.setdefault(match[1], []).append((source, re.search(rf'\b{MARK}\b', start) is not None))
    return found


def check_sources(root):
    """Returns the handlers in the sources that no module of the list has, and those
    without the mark."""
    listed = {handler for module in HANDLERS.values() for handler in module.handlers}
    problems, names = [], set()
    for directory in SOURCE_DIRECTORIES:
        for name, definitions in source_handlers(root / directory).items():
            names.add(name)
            for source, marked in definitions:
                if name not in listed:
                    problems.append(f'{source.relative_to(root)}: the fast handler {name} is not on the list')
                if not marked:
                    problems.append(f'{source.relative_to(root)}: the fast handler {name} has no {MARK}')
    problems += [f'the fast handler {name} of the list is in no source' for name in sorted(listed - names)]
    return problems


def report(findings, problems):
    """Prints the register uses by function, then the other problems."""
    groups = {}
    for finding in findings:
        groups.setdefault((finding.binary, finding.function), []).append(finding)
    for (binary, function), items in groups.items():
        print(f'  REGISTER USE {binary}: {function}, instructions: {len(items)}')
        for item in items:
            print(f'      {item.address:#x}: {item.text}')
    for problem in problems:
        print(f'  PROBLEM {problem}')


def check_builds(builds):
    """Checks the builds and prints a report for each. Returns whether all passed."""
    passed = True
    for build in builds:
        try:
            lines, findings, problems = check_build(build)
        except CheckError as error:
            lines, findings, problems = [str(build)], [], [str(error)]
        print('\n'.join(lines))
        report(findings, problems)
        passed = passed and not findings and not problems
    return passed


# ---- Mutations ----

# A small kernel and a small driver. Each is linked with a map, as the real ones are.
KERNEL_SOURCE = '''
struct Big { unsigned long long Values[4]; };
volatile int g_value;
struct Big g_from, g_to;
#if defined(__aarch64__)
#define ROUTINE(name) __asm__(".globl " #name "\\n.p2align 2\\n" #name ":\\n stp q0, q1, [x0]\\n ret\\n");
#define RESET_UNIT    __asm__ volatile("msr fpsr, xzr");
#else
#if defined(__i386__)
#define SYMBOL(name) "_" #name
#else
#define SYMBOL(name) #name
#endif
#define ROUTINE(name) __asm__(".globl " SYMBOL(name) "\\n" SYMBOL(name) ":\\n fxsave (%eax)\\n ret\\n");
#define RESET_UNIT    __asm__ volatile("fninit");
#endif
ROUTINES
__attribute__((noinline)) int Clean(int value) { g_value = value; return value * 3; }
#ifdef COPY
__attribute__((noinline)) void CopyStructure(struct Big* to, struct Big* from) { *to = *from; }
#endif
#ifdef FLOAT
__attribute__((noinline)) int UseFloat(int value) { return (int)(value * 1.5); }
#endif
#ifdef RESET
__attribute__((noinline)) void ResetUnit(void) { RESET_UNIT }
#endif
int kentry(void)
{
#ifdef COPY
    CopyStructure(&g_to, &g_from);
#endif
#ifdef FLOAT
    g_value = UseFloat(g_value);
#endif
#ifdef RESET
    ResetUnit();
#endif
    return Clean(g_value);
}
'''
DRIVER_SOURCE = '''
struct Table { unsigned long long (*Read)(void*, unsigned int); void (*Signal)(void*); };
struct Big { unsigned long long Values[4]; };
struct Resources { struct Big* From; struct Big* To; double* Number; void* Event; };
typedef int (*Handler_t)(struct Table*, struct Resources*);
volatile Handler_t g_handler;
volatile int g_state;
__attribute__((noinline)) int DeviceInterruptSetHandler(void* interrupt, unsigned int index, Handler_t handler)
{
    g_handler = handler;
    g_state = (int)index;
    return interrupt != 0;
}
// The handler only calls these when HELPER or CLEAN_HELPER is defined.
__attribute__((noinline)) void Helper(struct Resources* resources) { *resources->To = *resources->From; }
__attribute__((noinline)) void CleanHelper(int value) { g_state = value; }
#ifdef MARKED
DDK_IRQ_HANDLER
#endif
int HANDLER(struct Table* table, struct Resources* resources)
{
    if (table->Read(resources->Event, 4) == 0) {
        return 0;
    }
#ifdef COPY
    *resources->To = *resources->From;
#endif
#ifdef FLOAT
    *resources->Number *= 2.0;
#endif
#ifdef HELPER
    Helper(resources);
#endif
#ifdef CLEAN_HELPER
    CleanHelper(3);
#endif
    table->Signal(resources->Event);
    return 1;
}
int OtherHandler(struct Table* table, struct Resources* resources) { table->Signal(resources); return 2; }
#ifdef OTHER
#define REGISTERED OtherHandler
#else
#define REGISTERED HANDLER
#endif
Handler_t volatile g_choice = REGISTERED;
int DriverEntry(void* module, unsigned int reason)
{
    Helper(module);
#if defined(SILENT)
    return g_state;
#elif defined(PASSED)
    return DeviceInterruptSetHandler(module, reason, g_choice) + 1;
#else
    return DeviceInterruptSetHandler(module, reason, REGISTERED) + 1;
#endif
}
'''
HANDLER_SOURCE = '''
%s
irqstatus_t
%s(
    _In_ InterruptFunctionTable_t* interruptTable,
    _In_ void*                     context)
{
}
'''
# (what the source has, the lines before the definition, name of the handler, the text
# that the check must give, or None when it must pass)
SOURCE_CASES = [
    ('a marked handler', '#include <a.h>\n\n// Text.\nDDK_IRQ_HANDLER', 'E1000eFastInterrupt', None),
    ('a marked static handler', 'static DDK_IRQ_HANDLER', 'E1000eFastInterrupt', None),
    ('a handler that is not on the list', 'DDK_IRQ_HANDLER', 'NewFastInterrupt', 'is not on the list'),
    ('a handler without the mark', '', 'E1000eFastInterrupt', 'has no DDK_IRQ_HANDLER'),
    ('the mark in a comment alone', '// DDK_IRQ_HANDLER', 'E1000eFastInterrupt', 'has no DDK_IRQ_HANDLER'),
    ('the mark on another function', 'DDK_IRQ_HANDLER int Other(void) { return 1; }', 'E1000eFastInterrupt',
     'has no DDK_IRQ_HANDLER'),
    ('the mark on a declaration alone', 'DDK_IRQ_HANDLER int Other(void);', 'E1000eFastInterrupt',
     'has no DDK_IRQ_HANDLER'),
]

# (what is built, module, name of its handler, macros of the kernel, macros of the
# driver, the text that the check must print, or None when it must pass)
NVME = 'NvmeInterruptHandler'
CASES = [
    ('a clean kernel and driver', 'nvme', NVME, [], [], None),
    ('a handler that is passed on, in a module known for it', 'ohci', 'OnFastInterrupt', [], ['PASSED'], None),
    ('a marked handler that copies a structure', 'nvme', NVME, [], ['COPY', 'MARKED'], None),
    ('the kernel copies a structure', 'nvme', NVME, ['COPY'], [], 'REGISTER USE kernel: CopyStructure,'),
    ('the kernel uses a double', 'nvme', NVME, ['FLOAT'], [], 'REGISTER USE kernel: UseFloat,'),
    ('the kernel resets the unit', 'nvme', NVME, ['RESET'], [], 'REGISTER USE kernel: ResetUnit,'),
    ('a routine of the list is missing', 'nvme', NVME, ['MISSING'], [], 'PROBLEM kernel: the listed routine'),
    ('a handler copies a structure', 'nvme', NVME, [], ['COPY'], f'REGISTER USE nvme: {NVME},'),
    ('a handler uses a double', 'nvme', NVME, [], ['FLOAT'], f'REGISTER USE nvme: {NVME},'),
    ('a function called by a handler copies a structure', 'nvme', NVME, [], ['HELPER'], 'REGISTER USE nvme: Helper,'),
    ('a handler calls a clean function', 'nvme', NVME, [], ['CLEAN_HELPER'], 'calls CleanHelper directly'),
    ('a driver that is not on the list', 'newdriver', 'NewHandler', [], [], 'the module is not on the list'),
    ('a module registers a handler that is not on its list', 'nvme', NVME, [], ['OTHER'], 'registers OtherHandler, which'),
    ('a module registers a handler that cannot be seen', 'nvme', NVME, [], ['PASSED'], 'handler that the check cannot see'),
    ('a module of the list registers no handler', 'nvme', NVME, [], ['SILENT'], 'but registers none'),
    ('a handler of the list is gone', 'nvme', 'RenamedHandler', [], [], f'the handler {NVME} is there 0 times'),
    ('the map of another link', 'nvme', NVME, [], ['STALE'], 'does not belong to'),
]
TARGETS = {AMD64: ['--target=amd64-uml-vali'], I386: ['--target=i386-uml-vali'],
           AARCH64: ['--target=aarch64-uml-vali', '-march=armv8-a']}


def run(command):
    result = subprocess.run([str(part) for part in command], capture_output=True, text=True, timeout=120)
    if result.returncode != 0:
        # An error here says nothing about the check, so it never counts as a found fault.
        raise SystemExit(f'cannot build a binary of the mutation check:\n{result.stdout}{result.stderr}')


def link(directory, name, extension, entry, source, macros, machine):
    """Compiles and links one source into the directory, with a map."""
    code = directory / f'{name}.c'
    code.write_text(source)
    run([os.environ.get('VALI_CLANG', '/usr/local/valicc/bin/clang'), *TARGETS[machine], '-O2', '-ffreestanding',
         '-nostdlibinc', '-Wall', '-Werror', *(f'-D{macro}' for macro in macros), '-c', code,
         '-o', code.with_suffix('.obj')])
    run(['lld-link', '/nologo', '/subsystem:native', '/base:0x10000000', f'/entry:{entry}', '/opt:noref,noicf',
         *(['/dll', '/noimplib'] if extension == 'dll' else []), f'/lldmap:{directory / name}.map',
         f'/out:{directory / name}.{extension}', code.with_suffix('.obj')])


def output_of(directory):
    """Checks a build. Returns whether it passed, and the report."""
    output = io.StringIO()
    with contextlib.redirect_stdout(output):
        passed = check_builds([directory])
    return passed, output.getvalue()


def mark_definition():
    """The preprocessor block of the header that defines the mark for each architecture."""
    text = (ROOT / MARK_HEADER).read_text()
    define = text.find(f'#define {MARK}')
    if define < 0:
        raise SystemExit(f'{MARK_HEADER} does not define {MARK}')
    end = '\n#endif\n'
    return text[text.rindex('\n#if', 0, define) + 1:text.index(end, define) + len(end)]


def mutation_check():
    count = 0
    driver_source = mark_definition() + DRIVER_SOURCE
    with tempfile.TemporaryDirectory(prefix='vali-kernel-registers-') as name:
        for machine in TARGETS:
            routines = list(KERNEL_ROUTINES[machine])
            for number, (reason, module, handler, kernel, driver, expected) in enumerate(CASES):
                build = Path(name) / f'{machine}-{number}'
                binaries = build / 'bin'
                binaries.mkdir(parents=True)
                present = routines[1:] if 'MISSING' in kernel else routines
                source = KERNEL_SOURCE.replace('ROUTINES\n', ''.join(f'ROUTINE({item})\n' for item in present))
                link(binaries, 'kernel', 'mos', 'kentry', source, kernel, machine)
                link(binaries, module, 'dll', 'DriverEntry', driver_source, [f'HANDLER={handler}', *driver], machine)
                if 'STALE' in driver:
                    shutil.copy(binaries / 'kernel.map', binaries / f'{module}.map')
                passed, text = output_of(build)
                if expected is None:
                    if not passed:
                        raise SystemExit(f'refused on {machine}: {reason}\n{text}')
                    print(f'Accepted on {machine}: {reason}', flush=True)
                    continue
                lines = [line.strip() for line in text.splitlines() if expected in line]
                if passed or not lines:
                    raise SystemExit(f'fault not found on {machine}: {reason}\n{text}')
                print(f'Rejected on {machine}: {reason} ({lines[0].replace(name, "")})', flush=True)
                count += 1

        for number, (reason, before, handler, expected) in enumerate(SOURCE_CASES):
            sources = Path(name) / f'sources-{number}'
            driver = sources / 'modules/new/main.c'
            driver.parent.mkdir(parents=True)
            driver.write_text(HANDLER_SOURCE % (before, handler))
            problems = [line for line in check_sources(sources) if line.startswith('modules/new/main.c')]
            if expected is None:
                if problems:
                    raise SystemExit(f'refused in the sources: {reason}\n{problems}')
                print(f'Accepted in the sources: {reason}')
                continue
            if len(problems) != 1 or expected not in problems[0]:
                raise SystemExit(f'fault not found in the sources: {reason}\n{problems}')
            print(f'Rejected in the sources: {reason} ({problems[0]})')
            count += 1
    print(f'{count} faults found, from {len(CASES)} cases on {", ".join(TARGETS)} and '
          f'{len(SOURCE_CASES)} of the sources')


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('builds', nargs='*', type=Path, metavar='BUILD', help='a build directory with bin/kernel.mos')
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()
    if shutil.which('llvm-objdump') is None:
        raise SystemExit('llvm-objdump is not installed')

    failed = False
    problems = check_sources(ROOT)
    if problems:
        failed = True
        print('sources')
        report([], problems)
    failed = not check_builds(args.builds) or failed

    # The mutation check does not need a build that passes.
    if args.mutation_check:
        mutation_check()
    if failed:
        print('kernel registers: FAILED')
        raise SystemExit(1)
    print(f'kernel registers: the sources and {len(args.builds)} builds passed')


if __name__ == '__main__':
    main()
