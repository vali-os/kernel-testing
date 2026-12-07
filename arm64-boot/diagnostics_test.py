#!/usr/bin/env python3
"""Check the data decoding of the UEFI loader's diagnostics screen.

Builds diagnostics_test.c, which includes boot/uefi/diagnostics-data.c as it
is, as a freestanding AArch64 program and runs it under qemu-aarch64, the way
test_transition.py does. With --mutation-check it then breaks the decoders and
the Zenbook check one at a time, in a copy of the source, and expects the test
to fail each time.
"""
import argparse
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
SOURCE = 'boot/uefi/diagnostics-data.c'
TEST = 'testing/arm64-boot/diagnostics_test.c'

# Each mutation must make an assertion in diagnostics_test.c fail. The text
# before the change must occur exactly once in diagnostics-data.c.
MUTATIONS = (
    ('gate accepts any MMU-500 address',
     '__Read64(Node->Bytes + IORT_SMMU_BASE) == DIAGNOSTICS_ZENBOOK_MMU500 &&',
     '__Read64(Node->Bytes + IORT_SMMU_BASE) != 0 &&'),
    ('gate accepts any SMMU model',
     '__Read32(Node->Bytes + IORT_SMMU_MODEL) == IORT_MODEL_MMU500;',
     '__Read32(Node->Bytes + IORT_SMMU_MODEL) != 99;'),
    ('gate ignores the stream ID',
     'if (__Read32(mapping + 8) == DIAGNOSTICS_ZENBOOK_USB3_STREAM && __Read32(mapping + 12) == mmu500) {',
     'if (__Read32(mapping + 12) == mmu500) {'),
    ('gate ignores the target unit',
     'if (__Read32(mapping + 8) == DIAGNOSTICS_ZENBOOK_USB3_STREAM && __Read32(mapping + 12) == mmu500) {',
     'if (__Read32(mapping + 8) == DIAGNOSTICS_ZENBOOK_USB3_STREAM) {'),
    ('gate reads only the first mapping',
     '    for (index = 0; index < usb3.MappingCount; index++) {',
     '    for (index = 0; index < 1; index++) {'),
    ('gate accepts a path prefix',
     '        if (!Path[index]) {\n            return TRUE;',
     '        if (!Path[index + 1]) {\n            return TRUE;'),
    ('gate drops the padded path',
     ' || __NamedComponentIs(Node, "\\\\_SB_.USB3");',
     ';'),
    ('gate reads past a cut node',
     '    if (Node->Length < IORT_NODE_HEADER_SIZE || Node->Length > Length - Offset) {',
     '    if (Node->Length < IORT_NODE_HEADER_SIZE) {'),
    ('descriptor lookup off by one at the end',
     'Address - descriptor->PhysicalStart < __Bytes(descriptor)) {\n            Range->Type',
     'Address - descriptor->PhysicalStart <= __Bytes(descriptor)) {\n            Range->Type'),
    ('RUNTIME bit not named',
     '    if (Attributes & EFI_MEMORY_RUNTIME) {',
     '    if (Attributes & (EFI_MEMORY_RUNTIME >> 32)) {'),
    ('MCFG counts a cut-short entry',
     'count = (Length - MCFG_HEADER_SIZE) / MCFG_ENTRY_SIZE;',
     'count = (Length - MCFG_HEADER_SIZE + MCFG_ENTRY_SIZE - 1) / MCFG_ENTRY_SIZE;'),
    ('MCFG segment from the wrong byte',
     'Windows[index].Segment = (UINT16)__ReadBytes(entry + MCFG_ENTRY_SEGMENT, 2);',
     'Windows[index].Segment = (UINT16)__ReadBytes(entry + MCFG_ENTRY_SEGMENT + 1, 2);'),
    ('GCTL direction from the wrong bits',
     '__Append(Text, &used, directions[(Value >> 12) & 3U]);',
     '__Append(Text, &used, directions[(Value >> 11) & 3U]);'),
    ('GSNPSID DWC_usb31 not named',
     '        case DWC3_ID_USB31:\n',
     '        case 0x3330U:\n'),
    ('PORTSC speed from the wrong bits',
     'UINT32 speed = (Value >> 10) & 0xfU;',
     'UINT32 speed = (Value >> 9) & 0xfU;'),
    ('PORTSC power bit ignored',
     "(Value & (1U << 9)) ? L\", powered\" : L\", no power\"",
     "L\", powered\""),
    ('USBSTS halted bit read from bit 1',
     '__Append(Text, &used, (Value & 1U) ? L"halted" : L"running");',
     '__Append(Text, &used, (Value & 2U) ? L"halted" : L"running");'),
    ('xHCI layout accepts an unaligned CAPLENGTH',
     'if (capLength < XHCI_CAPABILITY_MINIMUM || (capLength & 3U) || !(HcsParams1 >> 24)) {',
     'if (capLength < XHCI_CAPABILITY_MINIMUM || !(HcsParams1 >> 24)) {'),
    ('xHCI layout accepts all bits set',
     '    if (Capability == MAX_UINT32 || HcsParams1 == MAX_UINT32) {',
     '    if (Capability == MAX_UINT32) {'),
    ('SMR mask ignored',
     '    UINT32 mask = (Smr >> 16) & idMask;',
     '    UINT32 mask = 0 & (Smr >> 16) & idMask;'),
    ('stream ID bits above the ID field ignored',
     '    return ((StreamId ^ (Smr & idMask)) & ~mask) == 0;',
     '    return ((StreamId ^ (Smr & idMask)) & ~mask & idMask) == 0;'),
    ('SMR valid bit ignored',
     'if (ExtendedIds ? !(S2cr & MMU500_S2CR_EXIDVALID) : !(Smr & MMU500_SMR_VALID)) {',
     'if (ExtendedIds ? !(S2cr & MMU500_S2CR_EXIDVALID) : 0) {'),
    ('extended IDs ignored',
     'BOOLEAN extendedIds = (Scr0 & MMU500_SCR0_EXIDENABLE) && (Sidr0 & MMU500_SIDR0_EXIDS);',
     'BOOLEAN extendedIds = FALSE;'),
    ('CLIENTPD ignored',
     '    if (Scr0 & MMU500_SCR0_CLIENTPD) {\n        Stream->Route = DiagnosticsMmu500ClientsOff;',
     '    if (0) {\n        Stream->Route = DiagnosticsMmu500ClientsOff;'),
    ('slots past NUMSMRG read',
     '    for (slot = 0; slot < Count; slot++) {',
     '    for (slot = 0; slot <= Count; slot++) {'),
    ('conflicts reported as one match',
     '    } else if (Stream->Matches == 1) {',
     '    } else if (Stream->Matches >= 1) {'),
    ('USFCFG read from the wrong bit',
     '#define MMU500_SCR0_USFCFG      (1U << 10)',
     '#define MMU500_SCR0_USFCFG      (1U << 9)'),
    ('S2CR type from the wrong bits',
     '#define MMU500_S2CR_TYPE(value) (((value) >> 16) & 3U)',
     '#define MMU500_S2CR_TYPE(value) (((value) >> 15) & 3U)'),
    ('slot count kept for a unit without matching',
     "    if (Sidr0 == MAX_UINT32 || !(Sidr0 & MMU500_SIDR0_SMS)) {\n        return 0;",
     "    if (Sidr0 == MAX_UINT32) {\n        return 0;"),
)


def build_and_run(args, root, binary):
    """Builds the test program from the tree at root and runs it. Returns the
    exit code of the program, or None when it did not build."""
    build = subprocess.run(
        [args.clang, '--target=aarch64-linux-gnu', '-fuse-ld=lld', '-nostdlib', '-static',
         '-ffreestanding', '-fno-builtin', '-fno-stack-protector', '-fshort-wchar',
         '-mgeneral-regs-only', '-ffunction-sections', '-fdata-sections',
         '-Wl,--gc-sections', '-Wl,-e,_start', '-O2', '-Wall', '-Werror',
         '-I' + str(ROOT / 'boot/include'), '-I' + str(ROOT / 'boot/uefi/include'),
         '-I' + str(args.edk2_source / 'MdePkg/Include'),
         '-I' + str(args.edk2_source / 'MdePkg/Include/AArch64'),
         str(root / TEST), '-o', str(binary)])
    if build.returncode != 0:
        return None
    run = subprocess.run([args.qemu_user, str(binary)], timeout=30)
    return run.returncode


def mutation_check(args):
    source = (ROOT / SOURCE).read_text()
    failures = []
    with tempfile.TemporaryDirectory() as directory:
        tree = Path(directory)
        (tree / 'boot/uefi').mkdir(parents=True)
        (tree / 'testing/arm64-boot').mkdir(parents=True)
        shutil.copy2(ROOT / TEST, tree / TEST)
        for name, before, after in MUTATIONS:
            if source.count(before) != 1:
                failures.append(f'{name}: the text to change occurs {source.count(before)} times')
                continue
            (tree / SOURCE).write_text(source.replace(before, after))
            code = build_and_run(args, tree, tree / 'mutant')
            if code is None:
                failures.append(f'{name}: the mutant does not build')
            elif code == 0:
                failures.append(f'{name}: the test still passes')
            else:
                print(f'mutation caught: {name} (exit {code})', flush=True)
    if failures:
        print('\n'.join(failures), file=sys.stderr)
        raise SystemExit(f'{len(failures)} of {len(MUTATIONS)} mutations not caught')
    print(f'all {len(MUTATIONS)} mutations caught', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--edk2-source', type=Path, required=True,
                        help='EDK2 source tree for the MdePkg headers')
    parser.add_argument('--clang', default='clang')
    parser.add_argument('--qemu-user', default='qemu-aarch64')
    parser.add_argument('--build', type=Path, help='Directory for the test program; a temporary one otherwise')
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()
    args.edk2_source = args.edk2_source.resolve()

    with tempfile.TemporaryDirectory() as directory:
        build = args.build.resolve() if args.build else Path(directory)
        build.mkdir(parents=True, exist_ok=True)
        code = build_and_run(args, ROOT, build / 'diagnostics_test')
        if code != 0:
            raise SystemExit(f'diagnostics_test failed (exit {code}); the exit code is 1 + the failed line % 250')
    if args.mutation_check:
        mutation_check(args)


if __name__ == '__main__':
    main()
