"""Host test of how Mesa on Vali chooses its driver (librt/mesa).

The rule: the V3D driver when a graphics device is found, the software
renderer llvmpipe when none is found, and an error when a device was found
but gave no screen. EGL tries the software renderer last. The Vali pipe
loader refuses it when the V3D layer has found a graphics driver before
(pipe_loader_vali_probe_sw and v3d_vali_driver_was_found).

mesa_vali_driver_choice_test.c includes both source files, compiled for the
Linux host as if for Vali. It also includes the lines of llvmpipe's
lp_screen.c that set the number of worker threads, which must be 0 on Vali:
a thread is a job with a stack of 16 KiB there.

--mutation-check also runs the test against copies of the sources that each
break one rule, and expects every copy to fail in the test itself.

Example:

    python3 testing/mesa_vali_driver_choice_test.py --mutation-check
"""
import argparse
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
MESA = ROOT / 'librt/mesa'
TEST_SOURCE = Path(__file__).resolve().parent / 'mesa_vali_driver_choice_test.c'
GENERATOR = ROOT / 'librt/libgracht/generator/parser.py'
CONTRACT = ROOT / 'protocols/contracts/graphics.gr'

# The files under test, by the macro that names each one in the C file.
SOURCES = {
    'TRANSPORT_SOURCE': MESA / 'src/broadcom/vali/v3d_vali_transport.c',
    'LOADER_SOURCE': MESA / 'src/gallium/auxiliary/pipe-loader/pipe_loader_vali.c',
    'THREAD_SOURCE': MESA / 'src/gallium/drivers/llvmpipe/lp_screen.c',
}

# Only this part of lp_screen.c is compiled. It ends before the line that
# reads LP_NUM_THREADS.
THREADS_BEGIN = '#if DETECT_OS_VALI\n   /* A thread on Vali is a job'
THREADS_END = '   screen->num_threads = debug_get_num_option("LP_NUM_THREADS",'

# Compiled as if for Vali, as in mesa_vali_log_test.py.
FLAGS = ['-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-sign-compare',
         '-U__linux__', '-U__linux', '-Ulinux', '-U__gnu_linux__', '-U__unix__', '-U__unix', '-Uunix',
         '-D__VALI__', '-DHAVE_THRD_CREATE', '-DHAVE_STRUCT_TIMESPEC', '-DUTIL_ARCH_LITTLE_ENDIAN=1',
         '-DUTIL_ARCH_BIG_ENDIAN=0', '-D_GNU_SOURCE', '-Derrno_t=int',
         '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
         '-isystem', str(MESA / 'include'), '-isystem', str(MESA / 'src'), '-isystem', str(MESA / 'src/gallium/include'),
         '-isystem', str(MESA / 'src/gallium/auxiliary'), '-isystem', str(MESA / 'src/broadcom/vali'),
         '-isystem', str(MESA / 'src/gallium/auxiliary/pipe-loader'),
         '-isystem', str(ROOT / 'librt/libgracht/include'),
         '-idirafter', str(ROOT / 'librt/libos/include'), '-idirafter', str(ROOT / 'librt/libc/include')]

# Each mutation breaks one rule: (name, macro of the file, text, replacement).
MUTATIONS = (
    ('a device that was found is forgotten', 'TRANSPORT_SOURCE',
     'p_atomic_set(&v3d_vali_driver_found, 1);', ''),
    ('a search without a device counts as found', 'TRANSPORT_SOURCE',
     '                        driver) != 0)\n      return -1;',
     '                        driver) != 0) {\n      p_atomic_set(&v3d_vali_driver_found, 1);\n      return -1;\n   }'),
    ('software rendering next to a device', 'LOADER_SOURCE',
     'if (v3d_vali_driver_was_found()) {', 'if (false) {'),
    ('software rendering never', 'LOADER_SOURCE',
     'if (v3d_vali_driver_was_found()) {', 'if (true) {'),
    ('one worker thread for each core', 'THREAD_SOURCE',
     'screen->num_threads = 0;', 'screen->num_threads = util_get_cpu_caps()->nr_cpus;'),
)


def generate_client(work):
    """The header of the graphics contract, which the V3D layer includes."""
    output = work / 'generated'
    output.mkdir()
    subprocess.run([sys.executable, '-B', str(GENERATOR), '--service', str(CONTRACT), '--out', str(output),
                    '--lang-c', '--client'], check=True, stdout=subprocess.DEVNULL, timeout=60)
    return output


def cut_threads(text):
    """The lines of lp_screen.c that choose the number of threads."""
    if text.count(THREADS_BEGIN) != 1 or text.count(THREADS_END) != 1:
        raise SystemExit('lp_screen.c does not hold the thread count for Vali where the test looks for it')
    return text[text.index(THREADS_BEGIN):text.index(THREADS_END)]


def build_and_run(texts, generated, work, name):
    """Compile the test against one set of sources and run it. Returns the
    result of the compiler when it failed, or else of the test."""
    directory = work / name
    directory.mkdir()
    flags = []
    for macro, text in texts.items():
        source = directory / SOURCES[macro].name
        source.write_text(cut_threads(text) if macro == 'THREAD_SOURCE' else text)
        flags.append(f'-D{macro}="{source}"')
    program = directory / 'test'
    compiled = subprocess.run(['cc'] + FLAGS + ['-isystem', str(generated)] + flags +
                              [str(TEST_SOURCE), '-o', str(program)], capture_output=True, text=True, timeout=300)
    if compiled.returncode != 0:
        raise SystemExit(f'{name}: the test does not compile\n{compiled.stderr}')
    return subprocess.run([str(program)], capture_output=True, text=True, timeout=60)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--mutation-check', action='store_true', help='Also run against broken copies of the sources')
    parser.add_argument('--work', type=Path, help='Directory for the temporary build directory')
    args = parser.parse_args()

    texts = {macro: path.read_text() for macro, path in SOURCES.items()}
    with tempfile.TemporaryDirectory(prefix='mesa-vali-choice-', dir=args.work) as directory:
        work = Path(directory)
        generated = generate_client(work)
        result = build_and_run(texts, generated, work, 'sources')
        print(result.stdout + result.stderr, end='')
        if result.returncode != 0:
            raise SystemExit('mesa_vali_driver_choice_test: FAIL')

        if args.mutation_check:
            for index, (name, macro, old, new) in enumerate(MUTATIONS):
                if texts[macro].count(old) != 1:
                    raise SystemExit(f'mutation "{name}": the text to replace is not in the source exactly once')
                broken = {**texts, macro: texts[macro].replace(old, new)}
                if build_and_run(broken, generated, work, f'mutation{index}').returncode == 0:
                    raise SystemExit(f'mutation "{name}": the test passed against the broken copy')
                print(f'mutation "{name}": caught')
    print('mesa_vali_driver_choice_test.py: PASS')


if __name__ == '__main__':
    sys.exit(main())
