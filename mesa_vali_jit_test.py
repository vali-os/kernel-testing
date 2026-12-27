"""Host test of the settings that Mesa gives LLVM's JIT on Vali (librt/mesa).

llvmpipe compiles shaders to machine code at run time. For Vali,
src/gallium/auxiliary/gallivm/lp_bld_misc.cpp makes three choices, and a
wrong one shows only in some shaders, as a wrong picture or a crash:

- The generated objects are ELF. LLVM's loader for PE objects on AArch64
  reads the wrong constant from a constant section.
- The code model is small on AArch64. With the large one LLVM cannot encode
  the stack probe there, and a function with a frame of a page or more gives
  no object. AMD64 keeps the large one, which is LLVM's own choice for a JIT.
  Every address in the code then has 64 bits, so it does not matter how far
  apart the memory of the code, of its constants and of a C function is.
- The C functions that LLVM can call from generated code are given to it by
  name. Vali's dlsym() does not find them. AMD64 needs more of them.

The test reads the three from the source file. For each architecture it
compiles the operations of gallivm that end in a call, and a function with a
large frame, with llc of the Vali compiler. The object must be ELF, and it may
call only the functions of the list. AMD64 is compiled once for a CPU without
SSE4.1 and once for one with F16C, because Mesa uses 16-bit floats only with
F16C.

Mesa has a second code generator, for x86 vertex data
(src/gallium/auxiliary/translate/translate_sse.c). It has no Vali version, so
translate.c must not use it. The test compiles translate.c for AMD64 and looks
at what it calls.

Nothing is run. The boot test for that is
testing/glesreadback_software_boot.py.

--mutation-check repeats the check with copies of the sources that each break
one choice, and expects every one to fail.

Example:

    python3 testing/mesa_vali_jit_test.py --mutation-check
"""
import argparse
from dataclasses import dataclass
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
MESA = ROOT / 'librt/mesa'
SOURCE = MESA / 'src/gallium/auxiliary/gallivm/lp_bld_misc.cpp'
TRANSLATE = MESA / 'src/gallium/auxiliary/translate/translate.c'

# What the generated code of gallivm does on every CPU that LLVM can turn into
# a call: the float remainder, and copies and fills of memory. large_frame
# needs the stack probe.
PROGRAM = """
declare void @llvm.memcpy.p0.p0.i64(ptr, ptr, i64, i1)
declare void @llvm.memmove.p0.p0.i64(ptr, ptr, i64, i1)
declare void @llvm.memset.p0.i64(ptr, i8, i64, i1)

define void @copies(ptr %a, ptr %b, i64 %n) {
  call void @llvm.memcpy.p0.p0.i64(ptr %a, ptr %b, i64 %n, i1 false)
  call void @llvm.memmove.p0.p0.i64(ptr %a, ptr %b, i64 %n, i1 false)
  call void @llvm.memset.p0.i64(ptr %a, i8 0, i64 %n, i1 false)
  ret void
}

define <4 x float> @remainder(<4 x float> %x, <4 x float> %y) {
  %r = frem <4 x float> %x, %y
  ret <4 x float> %r
}

define <2 x double> @remainder_double(<2 x double> %x, <2 x double> %y) {
  %r = frem <2 x double> %x, %y
  ret <2 x double> %r
}

define void @large_frame(i64 %i, i32 %v) {
  %a = alloca [4096 x i32], align 16
  %p = getelementptr [4096 x i32], ptr %a, i64 0, i64 %i
  store volatile i32 %v, ptr %p
  ret void
}
"""

# Math with 16-bit floats. LLVM makes the ldexp from an exp2 of an integer.
HALF_PROGRAM = ''.join(f"""
declare <4 x half> @llvm.{name}.v4f16(<4 x half>)
define <4 x half> @half_{name}(<4 x half> %x) {{
  %r = call <4 x half> @llvm.{name}.v4f16(<4 x half> %x)
  ret <4 x half> %r
}}
""" for name in ('sin', 'cos', 'exp2', 'log2')) + """
declare <4 x half> @llvm.ldexp.v4f16.v4i32(<4 x half>, <4 x i32>)
define <4 x half> @half_exp2_of_integer(<4 x i32> %i) {
  %r = call <4 x half> @llvm.ldexp.v4f16.v4i32(<4 x half> splat (half 1.0), <4 x i32> %i)
  ret <4 x half> %r
}
"""

# A conversion to 16-bit floats that is a call on AMD64 only.
AMD64_HALF_PROGRAM = """
define <2 x half> @half_from_double(<2 x double> %x) {
  %r = fptrunc <2 x double> %x to <2 x half>
  ret <2 x half> %r
}
"""

# The rounding that gallivm leaves to LLVM on a CPU without SSE4.1.
ROUNDING_PROGRAM = ''.join(f"""
declare {kind} @llvm.{name}({kind})
define {kind} @round_{number}({kind} %x) {{
  %r = call {kind} @llvm.{name}({kind} %x)
  ret {kind} %r
}}
""" for number, (name, kind) in enumerate((('floor.v2f64', '<2 x double>'), ('ceil.v2f64', '<2 x double>'),
                                           ('rint.v4f32', '<4 x float>'))))


@dataclass(frozen=True)
class Target:
    """An architecture that the source has settings for.
    name: Its name in the DETECT_ARCH macros of Mesa.
    code_model: The code model that LLVM takes for a JIT when Mesa names none.
    programs: What to compile, each with the features of the CPU.
    address: The only relocation that the code may have, or None for any."""
    name: str
    code_model: str
    programs: tuple
    address: str = None


TARGETS = (
    Target('AARCH64', 'large', (('', PROGRAM + HALF_PROGRAM),)),
    Target('X86_64', 'large', (('', PROGRAM + ROUNDING_PROGRAM),
                               ('+avx,+f16c', PROGRAM + HALF_PROGRAM + AMD64_HALF_PROGRAM)), 'R_X86_64_64'),
)

# The part of translate.h that translate.c needs.
TRANSLATE_HEADER = """
#include <stdbool.h>
#include <stddef.h>
enum pipe_format { PIPE_FORMAT_NONE };
struct translate_key;
struct translate *translate_sse2_create(const struct translate_key *key);
struct translate *translate_generic_create(const struct translate_key *key);
bool translate_generic_is_output_format_supported(enum pipe_format format);
"""

TRIPLES = re.compile(r'#if DETECT_OS_VALI\n((?:(?!#endif).)*?LLVMSetTarget\((?:(?!#endif).)*)#endif', re.DOTALL)
TRIPLE = r'DETECT_ARCH_{}\n    LLVMSetTarget\(M, "([^"]+)"\);'
CODE_MODEL = re.compile(r'#if DETECT_OS_VALI(?: && DETECT_ARCH_(\w+))?\n(?:(?!#endif).)*?'
                        r'builder\.setCodeModel\(CodeModel::(\w+)\);', re.DOTALL)
SYMBOLS = re.compile(r'^lp_add_runtime_symbols\(void\)\n{\n(.*?)^}', re.DOTALL | re.MULTILINE)
ARCH_BLOCK = re.compile(r'#if DETECT_ARCH_(\w+)\n(.*?)#endif', re.DOTALL)
SYMBOL = re.compile(r'LLVMAddSymbol\("(\w+)", \(void \*\)(?:\([^;]*\))?(\w+)\);')


def settings(text, target):
    """The triple, the code model and the symbols of the source for one
    architecture. The triple is None and the list is empty when it has none."""
    triples = TRIPLES.search(text)
    triple = triples and re.search(TRIPLE.format(target.name), triples[1])
    model = CODE_MODEL.search(text)
    named = model is not None and model[1] in (None, target.name)
    body = SYMBOLS.search(text)
    # The blocks of the other architectures do not count.
    listed = ARCH_BLOCK.sub(lambda block: block[2] if block[1] == target.name else '', body[1] if body else '')
    return triple and triple[1], model[2].lower() if named else target.code_model, SYMBOL.findall(listed)


def check_target(text, target, compiler_dir, work):
    """Compile the programs of one architecture with the settings in the source.
    Returns what is wrong."""
    triple, model, symbols = settings(text, target)
    if triple is None or not symbols:
        return ['the source has no triple or no symbol list for Vali']
    problems = [f'the name {name} stands for the function {function}' for name, function in symbols if name != function]

    source = work / 'program.ll'
    compiled_file = work / 'program.o'
    for features, program in target.programs:
        source.write_text(program)
        compiled_file.unlink(missing_ok=True)
        compiled = subprocess.run([str(compiler_dir / 'llc'), f'-mtriple={triple}', f'-code-model={model}',
                                   f'-mattr={features}', '-relocation-model=static', '-filetype=obj',
                                   '-o', str(compiled_file), str(source)],
                                  capture_output=True, text=True, timeout=120)
        if compiled.returncode != 0:
            problems.append(f'LLVM gives no object: {compiled.stderr.strip()}')
            continue
        if compiled_file.read_bytes()[:4] != b'\x7fELF':
            problems.append('the object is not ELF')
        listed = subprocess.run([str(compiler_dir / 'llvm-nm'), '--undefined-only', '--format=just-symbols',
                                 str(compiled_file)], capture_output=True, text=True, timeout=60, check=True)
        called = set(listed.stdout.split())
        if '__chkstk' not in called:
            problems.append('the large frame has no stack probe, so the program does not test it')
        problems += [f'{name} is called and not in the list'
                     for name in sorted(called - {name for name, _ in symbols})]
        if target.address is not None:
            problems += code_relocations(compiler_dir, compiled_file, target.address)
    return problems


def code_relocations(compiler_dir, compiled_file, allowed):
    """One line for each kind of relocation in the code that is not the allowed one."""
    listed = subprocess.run([str(compiler_dir / 'llvm-readobj'), '-r', '--elf-output-style=GNU', str(compiled_file)],
                            capture_output=True, text=True, timeout=60, check=True)
    found = set()
    section = ''
    for line in listed.stdout.splitlines():
        if line.startswith('Relocation section'):
            section = line.split("'")[1]
        elif 'text' in section:
            found.update(re.findall(r'\bR_\w+', line))
    if not found:
        return ['the code has no relocation, so the program does not test the addresses']
    return [f'the code has an address of the kind {kind}' for kind in sorted(found - {allowed})]


def check_translate(text, compiler_dir, work):
    """Compile translate.c for AMD64. Returns what is wrong. Its own headers
    need files that Mesa's build generates, so stand-ins declare what it uses."""
    source = work / 'translate.c'
    compiled_file = work / 'translate.o'
    source.write_text(text)
    (work / 'translate.h').write_text(TRANSLATE_HEADER)
    (work / 'pipe').mkdir(exist_ok=True)
    (work / 'pipe/p_state.h').write_text('')
    compiled = subprocess.run([str(compiler_dir / 'clang'), '--target=amd64-uml-vali', '-fms-extensions',
                               '-nostdlibinc', '-DUTIL_ARCH_LITTLE_ENDIAN=1', '-DUTIL_ARCH_BIG_ENDIAN=0',
                               '-iquote', str(work), '-iquote', str(MESA / 'src'),
                               '-isystem', str(ROOT / 'librt/libc/include'), '-c', str(source),
                               '-o', str(compiled_file)], capture_output=True, text=True, timeout=120)
    if compiled.returncode != 0:
        return [f'translate.c does not compile: {compiled.stderr.strip()}']
    listed = subprocess.run([str(compiler_dir / 'llvm-nm'), '--undefined-only', '--format=just-symbols',
                             str(compiled_file)], capture_output=True, text=True, timeout=60, check=True)
    called = set(listed.stdout.split())
    problems = []
    if 'translate_generic_create' not in called:
        problems.append('translate.c does not use the generic code')
    if 'translate_sse2_create' in called:
        problems.append('translate.c uses the code generator that has no Vali version')
    return problems


def check(text, translate, compiler_dir, work):
    """Everything that is wrong in the two sources."""
    problems = [f'{target.name}: {problem}' for target in TARGETS
                for problem in check_target(text, target, compiler_dir, work)]
    return problems + check_translate(translate, compiler_dir, work)


def mutations(text, translate):
    """Copies of the sources that each break one choice, as (name, lp_bld_misc.cpp, translate.c)."""
    def changed(old, new):
        return text.replace(old, new), translate
    yield 'PE objects', *changed('"aarch64-uml-vali-elf"', '"aarch64-uml-vali"')
    yield 'PE objects on AMD64', *changed('"x86_64-uml-vali-elf"', '"x86_64-uml-vali"')
    yield 'large code model', *changed('builder.setCodeModel(CodeModel::Small);',
                                       'builder.setCodeModel(CodeModel::Large);')
    yield 'small code model on AMD64', *changed('#if DETECT_OS_VALI && DETECT_ARCH_AARCH64', '#if DETECT_OS_VALI')
    for match in SYMBOL.finditer(text):
        yield f'{match[1]} not in the list', *changed(match[0], '')
    yield 'sinf stands for cosf', *changed('sinf);', 'cosf);')
    yield 'x86 code generator', text, translate.replace(' && !DETECT_OS_VALI', '')


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--mutation-check', action='store_true', help='Also check broken copies of the source')
    parser.add_argument('--work', type=Path, help='Directory for the temporary files')
    args = parser.parse_args()

    compiler_dir = Path(os.environ.get('VALI_CLANG', '/usr/local/valicc/bin/clang')).parent
    text = SOURCE.read_text()
    translate = TRANSLATE.read_text()
    with tempfile.TemporaryDirectory(prefix='mesa-vali-jit-', dir=args.work) as directory:
        work = Path(directory)
        problems = check(text, translate, compiler_dir, work)
        for problem in problems:
            print(problem)
        if problems:
            raise SystemExit('mesa_vali_jit_test: FAIL')
        if args.mutation_check:
            for name, broken, broken_translate in mutations(text, translate):
                if (broken, broken_translate) == (text, translate):
                    raise SystemExit(f'mutation "{name}": the text to replace is not in the source')
                if not check(broken, broken_translate, compiler_dir, work):
                    raise SystemExit(f'mutation "{name}": the check passed')
                print(f'mutation "{name}": caught')
    print('mesa_vali_jit_test.py: PASS')


if __name__ == '__main__':
    sys.exit(main())
