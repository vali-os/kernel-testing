#!/usr/bin/env python3
"""Check that the x86 page table code survives the no-execute bit.

On AMD64 bit 63 of a page table entry stops the CPU from running the code in that page.
The kernel does not set the bit yet (docs/x86-no-execute-design.md, stage 1). This test
shows that nothing breaks once it does: a reserved page gets the frame it is given, and the
bit never ends up in a frame address.

x86_no_execute_test.c runs the production components/memory.c, vmem_api.c and vmem_boot.c with
a made-up CPU that walks the tables. There are three builds:

- AMD64, the files as they are. The test puts the bit into entries by hand, and it checks
  that the code itself sets it nowhere. It does the same with bits 52 to 62, which are above
  the frame address as well.
- AMD64 with one more line in each of the three places that make attributes. The line adds the
  bit for a mapping that does not ask for execute, as a later stage will. It shows that no
  attribute loses the bit on its way into an entry.
- i386, whose entries have no such bit. All entries must be as they always were.

--mutation-check puts the old lines back, one at a time, and requires that a check of the
rule fails that the line breaks. CC names another clang. A host without 32-bit
libraries leaves the i386 build out, and the output says so."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile

import x86_modules

ROOT = Path(__file__).resolve().parents[1]
HARNESS = ROOT / 'testing/x86_no_execute_test.c'
MEMORY = x86_modules.source('memory', 'memory.c')
API = x86_modules.source('memory', 'vmem-api-x64.c')
BOOT = x86_modules.source('memory', 'vmem-boot-x64.c')
API32 = x86_modules.source('memory', 'vmem-api-x32.c')
BOOT32 = x86_modules.source('memory', 'vmem-boot-x32.c')
ATOMIC = 'librt/compiler-rt/lib/builtins/atomic.c'
PAGING = x86_modules.source('memory', 'include/x86/paging64.h')
PAGING32 = x86_modules.source('memory', 'include/x86/paging32.h')
INCLUDES = ('kernel/include', 'kernel/arch/x86/cpu/include', 'kernel/arch/x86/memory/include',
            'boot/include', 'librt/libc/include', 'librt/libos/include',
            'librt/libddk/system/include', 'librt/libds/include', 'librt/libgracht/include', 'librt/libacpi/source/include')
TIMEOUT = 60

# The added lines of the second build: (file, text, text with the line). Each text is there once.
DECLARE = '    { extern uintptr_t TestNoExecuteBit(unsigned int);'
ADDED_LINES = [
    (MEMORY, '    return nativeFlags;\n', f'{DECLARE} nativeFlags |= TestNoExecuteBit(flags & MAPPING_EXECUTABLE); }}\n'
                                         '    return nativeFlags;\n'),
    (MEMORY, '    return converted;\n', f'{DECLARE} converted |= TestNoExecuteBit(0); }}\n    return converted;\n'),
    (BOOT, '    // APs load this root into CR3', f'{DECLARE} kernelPageFlags |= TestNoExecuteBit(0); }}\n'
                                               '    // APs load this root into CR3'),
]

# The builds: name -> (word size, files, whether the lines are added).
PLAIN, ASKED, I386 = 'amd64', 'amd64-asked', 'i386'
BUILDS = {PLAIN: (64, (MEMORY, API, BOOT), False), ASKED: (64, (MEMORY, API, BOOT), True),
          I386: (32, (MEMORY, API32, BOOT32), False)}

COMMIT = '''            uintptr_t newMapping = (mapping & ~(uintptr_t)PAGE_RESERVED) | PAGE_PRESENT;
'''
COMMIT_TEST = '''            if ((mapping & PAGE_FRAME_MASK) == 0) {
                newMapping |= physicalAddresses[pagesComitted] & PAGE_FRAME_MASK;
            }
'''
OLD_COMMIT = '''            uintptr_t newMapping = ((mapping & PAGE_MASK) != 0) ?
                                   (mapping & ~(PAGE_RESERVED)) | PAGE_PRESENT :
                                   ((physicalAddresses[pagesComitted] & PAGE_MASK) | (mapping & ~(PAGE_RESERVED)) | PAGE_PRESENT);
'''
LOCAL = '    uintptr_t          x86Attributes;\n'
OLD_LOCAL = '    unsigned int       x86Attributes;\n'
DIRECTORY = 'pageDirectory = (PageDirectory_t*)(atomic_load(&directoryTable->pTables[i]) & PAGE_FRAME_MASK);'
DIRECTORY_TABLE = 'pageDirectoryTable = (PageDirectoryTable_t*)(atomic_load(&masterTable->pTables[i]) & PAGE_FRAME_MASK);'


def old_mask(text):
    return text.replace('PAGE_FRAME_MASK', 'PAGE_MASK')


# Each mutation: (reason, build, rule or rules that must fail, [(file, text, replacement)] or with a
# fourth value, the number of the occurrence, when the text is there more than once).
SMEP = '    CpuSmepInitialize();\n'
MUTATIONS = [
    # SMEP on the boot core.
    ('SMEP is set up before the kernel has its page tables', PLAIN, 'smep-start', [
        (MEMORY, SMEP, ''), (MEMORY, '    // Create all the kernel mappings\n', SMEP + '    // Create all the kernel mappings\n')]),
    ('SMEP is not set up on the boot core (the code from before)', PLAIN, 'smep-start', [(MEMORY, SMEP, '')]),
    # The old lines.
    ('the attributes of a page have 32 bits', ASKED, 'map', [
        (MEMORY, 'static uintptr_t\nConvertGenericAttributesToX86(', 'static unsigned int\nConvertGenericAttributesToX86(')]),
    ('the attributes are put together in 32 bits', ASKED, 'map', [
        (MEMORY, '    uintptr_t nativeFlags = 0;\n', '    unsigned int nativeFlags = 0;\n')]),
    ('the query keeps the entry in 32 bits', PLAIN, 'attributes', [(MEMORY, LOCAL, OLD_LOCAL, 0)]),
    ('the change of rights keeps the attributes in 32 bits', ASKED, 'rights', [(MEMORY, LOCAL, OLD_LOCAL, 1)]),
    ('the contiguous mapping keeps the attributes in 32 bits', ASKED, 'contiguous', [(MEMORY, LOCAL, OLD_LOCAL, 2)]),
    ('the reservation keeps the attributes in 32 bits', ASKED, 'reserve', [(MEMORY, LOCAL, OLD_LOCAL, 3)]),
    ('the mapping keeps the attributes in 32 bits', ASKED, 'map', [(MEMORY, LOCAL, OLD_LOCAL, 4)]),
    ('the reported attributes are read from 32 bits', PLAIN, 'attributes', [
        (MEMORY, '    _In_ uintptr_t nativeFlags)\n', '    _In_ unsigned int nativeFlags)\n')]),
    ('the query looks at the lower 12 bits alone', PLAIN, 'attributes', [
        (MEMORY, 'ConvertX86AttributesToGeneric(x86Attributes)', 'ConvertX86AttributesToGeneric(x86Attributes & ATTRIBUTE_MASK)')]),
    ('the change of rights reports the lower 12 bits alone', PLAIN, 'rights-reported', [
        (MEMORY, 'ConvertX86AttributesToGeneric(mapping)', 'ConvertX86AttributesToGeneric(mapping & ATTRIBUTE_MASK)')]),
    ('every page is reported as executable', PLAIN, 'attributes', [
        (MEMORY, '        if (!(nativeFlags & PAGE_NX)) {\n', '        if (1) {\n')]),
    ('the commit is the old one', PLAIN, 'commit', [(MEMORY, COMMIT, OLD_COMMIT), (MEMORY, COMMIT_TEST, '')]),
    ('the commit takes the bit for a frame', PLAIN, 'commit', [
        (MEMORY, 'if ((mapping & PAGE_FRAME_MASK) == 0) {', 'if ((mapping & PAGE_MASK) == 0) {')]),
    ('the commit clears the upper half of the entry', PLAIN, 'commit', [
        (MEMORY, '~(uintptr_t)PAGE_RESERVED', '~(PAGE_RESERVED)')]),
    ('the commit takes the bit from the physical address', PLAIN, 'foreign', [
        (MEMORY, 'physicalAddresses[pagesComitted] & PAGE_FRAME_MASK', 'physicalAddresses[pagesComitted] & PAGE_MASK')]),
    ('the change of rights takes the bit for a part of the frame', PLAIN, 'rights', [
        (MEMORY, '(mapping & PAGE_FRAME_MASK) | x86Attributes', '(mapping & PAGE_MASK) | x86Attributes')]),
    ('the mapping takes the bit from the physical address', PLAIN, 'foreign', [
        (MEMORY, '(physicalAddressValues[pagesUpdated] & PAGE_FRAME_MASK)', '(physicalAddressValues[pagesUpdated] & PAGE_MASK)')]),
    ('the contiguous mapping takes the bit from the physical address', PLAIN, 'foreign', [
        (MEMORY, '(physicalStartAddress & PAGE_FRAME_MASK)', '(physicalStartAddress & PAGE_MASK)')]),
    ('the unmap gives back a frame with the bit', PLAIN, 'unmap', [
        (MEMORY, 'freedAddresses[freedPages++] = mapping & PAGE_FRAME_MASK;', 'freedAddresses[freedPages++] = mapping & PAGE_MASK;')]),
    ('the physical address has the bit', PLAIN, 'physical', [
        (MEMORY, '= mapping & PAGE_FRAME_MASK;\n        }\n    }\n    *pagesRetrievedOut',
         '= mapping & PAGE_MASK;\n        }\n    }\n    *pagesRetrievedOut')]),
    ('the end of a memory space frees a frame with the bit', PLAIN, 'destroy', [
        (API, 'uint64_t address = mapping & PAGE_FRAME_MASK;', 'uint64_t address = mapping & PAGE_MASK;')]),
    ('a boot resource has attributes of 32 bits', ASKED, 'boot', [
        (MEMORY, 'static uintptr_t\n__GetBootMappingAttributes(', 'static unsigned int\n__GetBootMappingAttributes(')]),
    ('the attributes of a boot resource are put together in 32 bits', ASKED, 'boot', [
        (MEMORY, '    uintptr_t converted = ', '    unsigned int converted = ')]),
    ('a boot mapping takes attributes of 32 bits', ASKED, 'boot', [
        (MEMORY, '        _In_  uintptr_t      attributes)\n', '        _In_  unsigned int   attributes)\n')]),
    ('the flags of the kernel image have 32 bits', ASKED, 'boot-image', [
        (BOOT, '    uintptr_t          kernelPageFlags', '    unsigned int       kernelPageFlags')]),
    ('the kernel image is filled with flags of 32 bits', ASKED, 'boot-image', [
        (BOOT, '        _In_ uintptr_t    flags,\n', '        _In_ unsigned int flags,\n')]),
    ('the boot reads the bit into the address of a level 3 table', PLAIN, 'crash', [
        (BOOT, 'PAGE_LEVEL_4_INDEX(address)]) & PAGE_FRAME_MASK)', 'PAGE_LEVEL_4_INDEX(address)]) & PAGE_MASK)')]),
    ('the boot reads the bit into the address of a level 2 table', PLAIN, 'crash', [
        (BOOT, 'PAGE_DIRECTORY_POINTER_INDEX(address)]) & PAGE_FRAME_MASK)', 'PAGE_DIRECTORY_POINTER_INDEX(address)]) & PAGE_MASK)')]),
    ('the boot reads the bit into the address of a page table', PLAIN, 'boot-upper', [
        (BOOT, 'PAGE_DIRECTORY_INDEX(address)]) & PAGE_FRAME_MASK)', 'PAGE_DIRECTORY_INDEX(address)]) & PAGE_MASK)')]),
    ('the boot fills a level 2 table at an address with the bit', PLAIN, 'crash', [(BOOT, DIRECTORY, old_mask(DIRECTORY))]),
    ('the boot fills a level 3 table at an address with the bit', PLAIN, 'crash', [
        (BOOT, DIRECTORY_TABLE, old_mask(DIRECTORY_TABLE))]),

    # Other faults of the same rules.
    ('the frame mask ends at 48 bits', PLAIN, 'map', [(PAGING, '0x000FFFFFFFFFF000ULL', '0x0000FFFFFFFFF000ULL')]),
    ('the frame mask is one bit too wide', PLAIN, ('commit', 'unmap', 'physical', 'rights', 'destroy', 'crash'), [
        (PAGING, '0x000FFFFFFFFFF000ULL', '0x001FFFFFFFFFF000ULL')]),
    ('the frame mask has bit 63', PLAIN, 'crash', [(PAGING, '0x000FFFFFFFFFF000ULL', '0x800FFFFFFFFFF000ULL')]),
    ('the frame mask has bits of the attributes', PLAIN, 'unmap', [(PAGING, '0x000FFFFFFFFFF000ULL', '0x000FFFFFFFFFFE00ULL')]),
    ('a new mapping gets the bit already', PLAIN, 'no-bit', [
        (MEMORY, '    uintptr_t nativeFlags = 0;\n', '    uintptr_t nativeFlags = (flags & MAPPING_EXECUTABLE) ? 0 : PAGE_NX;\n')]),
    ('the commit drops the bit', PLAIN, 'commit', [
        (MEMORY, '~(uintptr_t)PAGE_RESERVED)', '~(uintptr_t)(PAGE_RESERVED | PAGE_NX))')]),
    ('the commit always takes the new frame', PLAIN, 'reserved-frame', [
        (MEMORY, 'if ((mapping & PAGE_FRAME_MASK) == 0) {', 'mapping = mapping;\n            newMapping &= ~PAGE_FRAME_MASK;\n            {')]),
    ('the boot core has no address for zeroing pages', PLAIN, 'zeroing-page', [
        (MEMORY, '    osStatus = X86ZeroingPageCreate(GetMachine()->Processor.Cores);\n', '')]),
    ('a clone gets half of an entry', PLAIN, 'table', [
        (API, '            physicalAddress = atomic_load(&sourceMasterTable->pTables[i]);',
         '            physicalAddress = (unsigned int)atomic_load(&sourceMasterTable->pTables[i]);')]),

    # i386.
    ('i386: the commit does not take the frame', I386, 'commit', [(MEMORY, COMMIT_TEST, '')]),
    ('i386: a page is reported as not executable', I386, 'attributes', [
        (MEMORY, '        if (!(nativeFlags & PAGE_NX)) {\n', '        if (0) {\n')]),
    ('i386: the frame mask lacks the highest bit', I386, 'map', [
        (PAGING32, '#define PAGE_FRAME_MASK         0xFFFFF000', '#define PAGE_FRAME_MASK         0x7FFFF000')]),
]


def run(command, what):
    """Runs a build step. An error stops the runner, as it says nothing about the kernel."""
    result = subprocess.run([str(part) for part in command], capture_output=True, text=True, timeout=120)
    if result.returncode != 0:
        raise SystemExit(f'x86_no_execute_test: cannot build {what}:\n{result.stdout}{result.stderr}')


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


def replace_once(text, before, after, reason, number=None):
    """Replaces the text. It must be there once, or number names one of several."""
    parts = text.split(before)
    if number is None and len(parts) != 2 or number is not None and number >= len(parts) - 1:
        raise SystemExit(f'x86_no_execute_test: "{reason}" does not fit the source, {len(parts) - 1} times: {before!r}')
    number = number or 0
    return before.join(parts[:number + 1]) + after + before.join(parts[number + 1:])


def test(directory, build, edits=(), reason='the test'):
    """Builds and runs the test with these edits. Returns the output and the broken rules."""
    bits, sources, added = BUILDS[build]
    directory.mkdir()
    # A copy of the two headers comes first in the search path.
    texts = {path: (ROOT / path).read_text() for path in (*sources, PAGING, PAGING32)}
    for path, before, after, *number in edits:
        texts[path] = replace_once(texts[path], before, after, reason, *number)
    if added:
        for path, before, after in ADDED_LINES:
            texts[path] = replace_once(texts[path], before, after, 'the added line')
    for path in (PAGING, PAGING32):
        header = directory / 'include' / Path(path).relative_to('kernel/arch/x86/memory/include')
        header.parent.mkdir(parents=True, exist_ok=True)
        header.write_text(texts[path])

    flags = [os.environ.get('CC', 'clang'), f'-m{bits}', '-std=gnu11', '-fms-extensions', '-O1', '-g', '-fno-pie',
             '-ffunction-sections', '-fdata-sections', '-Werror=implicit-function-declaration', '-DMOLLENOS', '-DVALI',
             '-D__LIBDS_KERNEL__', '-DKERNELAPI=', '-DKERNELABI=', '-DSERVICEAPI=', '-DSERVICEABI=',
             '-D__time64_t=int64_t', '-DNDEBUG', '-Wno-macro-redefined', '-Wno-atomic-alignment', '-fsanitize=undefined',
             '-fno-sanitize-recover=all', '-I', directory / 'include', '-I', ROOT / 'testing/include']
    flags += ['-DTEST_SETS_BIT'] if added else []
    for include in INCLUDES:
        flags += ['-I', ROOT / include]
    objects = []
    for path in (*sources, None):
        source = directory / Path(path).name if path else HARNESS
        if path:
            source.write_text(texts[path])
        objects.append(directory / f'{source.stem}.o')
        run([*flags, '-c', source, '-o', objects[-1]], f'{source.name} for {build} ({reason})')
    # The tables are packed structures, so the compiler calls these functions. The kernel
    # links the same file.
    objects.append(directory / 'atomic.o')
    run([flags[0], f'-m{bits}', '-O1', '-fno-pie', '-w', '-c', ROOT / ATOMIC, '-o', objects[-1]], 'atomic.c')
    binary = directory / 'x86-no-execute'
    # Clang keeps every function of a 32-bit sanitizer program without --no-export-dynamic.
    run([*flags, *objects, '-no-pie', '-Wl,--gc-sections', '-Wl,--no-export-dynamic', '-o', binary], f'{build} ({reason})')
    try:
        result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=TIMEOUT)
    except subprocess.TimeoutExpired:
        raise SystemExit(f'x86_no_execute_test: {build} hangs: {reason}')
    failed = re.findall(r'^FAIL ([\w-]+):', result.stdout, re.M)
    if result.returncode != (1 if failed else 0):
        raise SystemExit(f'x86_no_execute_test: {build} ended with {result.returncode}: {reason}\n'
                         f'{result.stdout[-2000:]}{result.stderr[-2000:]}')
    return result.stdout, failed


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='vali-x86-no-execute-') as name:
        directory = Path(name)
        builds = list(BUILDS)
        if not can_run_32_bit(directory):
            print('i386: left out, as this host runs no 32-bit programs')
            builds.remove(I386)
        for build in builds:
            output, failed = test(directory / build, build)
            print(output, end='')
            if failed:
                raise SystemExit(f'x86_no_execute_test: {build} failed')
        if args.mutation_check:
            count = 0
            for number, (reason, build, rule, edits) in enumerate(MUTATIONS):
                if build not in builds:
                    continue
                _, failed = test(directory / f'mutant-{number}', build, edits, reason)
                rules = {rule} if isinstance(rule, str) else set(rule)
                if not rules <= set(failed):
                    raise SystemExit(f'x86_no_execute_test: mutation not caught: {reason}\n'
                                     f'expected {sorted(rules)}, got {sorted(set(failed))}')
                print(f'Rejected mutation ({build}): {reason} ({", ".join(sorted(set(failed)))})', flush=True)
                count += 1
            print(f'{count} mutations rejected')
    print('x86_no_execute_test: PASS')


if __name__ == '__main__':
    main()
