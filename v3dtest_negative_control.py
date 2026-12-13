"""Build the negative control image of the V3D board test's handover test.

The handover test of testing/target/v3dtest ("v3d-stale-handover") looks for
stale bytes in new graphics buffers. A buffer of the V3D driver is uncached
storage, and the kernel cleans and invalidates its pages before the first
uncached access (SHMCreateStorage in kernel/memory/shm/shm.c, the handover in
docs/dma-design.md). Without that, a dirty cache line that the earlier user
of a page left behind is written back over the buffer when the cache evicts
it, and the buffer holds old bytes in lines of 64 bytes.

This script builds a Raspberry Pi card image whose kernel has the handover
removed, so a run on a board shows whether the test can see the fault:

1. It copies the source tree into a private directory (--source) with rsync,
   without build/ at the top, .git anywhere and .claude. The working tree is
   only read.
2. It removes the one call __CleanInvalidatePages(buffer) before the mapping
   in SHMCreateStorage of the copy. The cache work at release stays. It
   checks that the call was there exactly once, and writes the change to
   <image>.logs/patch.diff.
3. It configures a build directory for the copy (--build), with the options
   AGENTS.md gives for the Pi ("DMA and SHM validation"), and runs make and
   make install_prepare there.
4. It builds the card image with the copy's testing/sdtransfer_image.py
   --program v3dtest, so the program, the kernel and the ramdisk all come
   from the copy.

Next to the image it writes <image>.negative.json with what was removed and
what a run on a board must show.

How to read a run of this image on a board:
- v3d-stale-handover must FAIL at compare, with lines of 64 bytes that are
  wrong in every byte, and 0xa5 as the first wrong byte (the byte the test
  filled its memory with). That shows the test sees a missing handover.
- A PASS of v3d-stale-handover on this image means the test is too weak and
  must be reworked: whether the buffers get the pages the test filled, and
  whether the cache evicts their dirty lines before the read, are matters of
  chance, and the test did not make them happen. Run the image a few times
  before deciding.
- The other tests may pass or fail on this image. Their results say nothing
  about the normal kernel.

The normal image comes from testing/sdtransfer_image.py --program v3dtest
on a normal build directory, and there every test must pass.

Run it in a memory limited scope, because it runs make -j:

    systemd-run --user --scope -q -p MemoryMax=24G -p MemorySwapMax=0 \\
        python3 testing/v3dtest_negative_control.py --variant 4 \\
        --source build/v3d-negative-rpi4-src --build build/v3d-negative-rpi4 \\
        --output build/v3d-negative-rpi4-image/rpi4-v3dtest-no-handover.img

--variant 4 builds for the Raspberry Pi 4, --variant 5 for the Compute
Module 5 and the Pi 5. VALICC must name the Vali compiler root, as for every
OS build. A second run reuses the copy and the build directory, so only what
changed is built again.
"""
import argparse
import difflib
import json
import os
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]

# The file and the text the script changes in the copy. The block is the
# handover of SHMCreateStorage: the call is removed, the uncached mapping
# flag stays.
KERNEL_FILE = Path('kernel/memory/shm/shm.c')
HANDOVER = ('    if (cpuCache == SHMCpuCacheUncached) {\n'
            '        __CleanInvalidatePages(buffer);\n'
            '        flags |= MAPPING_NOCACHE;\n')
WITHOUT_HANDOVER = ('    if (cpuCache == SHMCpuCacheUncached) {\n'
                    '        // Negative control of the V3D board test: the handover clean and\n'
                    '        // invalidate is removed (testing/v3dtest_negative_control.py).\n'
                    '        flags |= MAPPING_NOCACHE;\n')

# Seconds each step may take.
COPY_TIMEOUT = 1800
CONFIGURE_TIMEOUT = 600
MAKE_TIMEOUT = 7200
IMAGE_TIMEOUT = 3600


def run(command, log, timeout, cwd=None):
    """Run a command with its output in log. Stops the script when it fails."""
    with log.open('w') as handle:
        handle.write(' '.join(str(word) for word in command) + '\n')
        handle.flush()
        result = subprocess.run([str(word) for word in command], stdout=handle, stderr=subprocess.STDOUT,
                                timeout=timeout, cwd=cwd)
    if result.returncode != 0:
        raise SystemExit(f'{command[0]} failed with exit code {result.returncode}, see {log}')


def check_paths(source, build):
    """The copy and its build directory must be private: neither may be the
    working tree, lie above it, or hold a build of another source tree."""
    for path in (source, build):
        if path == ROOT or ROOT.is_relative_to(path):
            raise SystemExit(f'{path} is the working tree or holds it, refusing to use it')
    if build.is_relative_to(source):
        raise SystemExit(f'{build} lies inside the copy, and copying the tree again would delete it')
    if source.is_relative_to(ROOT) and not source.is_relative_to(ROOT / 'build'):
        raise SystemExit(f'{source} lies inside the source tree outside build/, so the copy would copy itself')
    cache = build / 'CMakeCache.txt'
    if cache.exists():
        for line in cache.read_text().splitlines():
            if line.startswith('CMAKE_HOME_DIRECTORY:INTERNAL='):
                home = Path(line.split('=', 1)[1]).resolve()
                if home != source:
                    raise SystemExit(f'{build} is configured for {home}, not for the copy {source}')


def copy_tree(source, log):
    """Copy the working tree into source, leaving out the build directory,
    every .git and .claude. --delete keeps the copy equal to the tree, so a
    second run starts again from the unchanged file."""
    source.mkdir(parents=True, exist_ok=True)
    run(['rsync', '-a', '--delete', '--exclude=/build/', '--exclude=.git', '--exclude=/.claude/',
         f'{ROOT}/', f'{source}/'], log, COPY_TIMEOUT)


def remove_handover(source, diff_path):
    """Remove the handover call from the copy's SHMCreateStorage and write
    the change as a diff."""
    path = source / KERNEL_FILE
    text = path.read_text()
    if text.count(HANDOVER) != 1:
        raise SystemExit(f'the handover block was found {text.count(HANDOVER)} times in {path}, expected once. '
                         'SHMCreateStorage changed, update HANDOVER in this script.')
    changed = text.replace(HANDOVER, WITHOUT_HANDOVER)
    path.write_text(changed)
    diff = difflib.unified_diff(text.splitlines(keepends=True), changed.splitlines(keepends=True),
                                fromfile=f'a/{KERNEL_FILE}', tofile=f'b/{KERNEL_FILE}')
    diff_path.write_text(''.join(diff))
    # The cache work at release must stay: only the handover goes.
    if changed.count('__CleanInvalidatePages(shmBuffer);') != 1:
        raise SystemExit(f'the release of uncached storage in {path} no longer cleans its pages, stopping')


def build_tree(source, build, variant, jobs, logs):
    """Configure the build directory for the copy once, then make and
    install_prepare."""
    if not (build / 'CMakeCache.txt').exists():
        run(['cmake', '-S', source, '-B', build, '-DVALI_ARCH=aarch64', '-DVALI_PLATFORM=rpi',
             f'-DVALI_PLATFORM_VARIANT={variant}', '-DCMAKE_BUILD_TYPE=Release', '-DVALI_ENABLE_SMP=ON',
             '-DVALI_ENABLE_KERNEL_TRACE=ON'], logs / 'configure.log', CONFIGURE_TIMEOUT)
    run(['make', '-C', build, f'-j{jobs}'], logs / 'make.log', MAKE_TIMEOUT)
    run(['make', '-C', build, 'install_prepare'], logs / 'install_prepare.log', MAKE_TIMEOUT)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--variant', choices=('4', '5'), required=True,
                        help='4 for the Raspberry Pi 4, 5 for the Compute Module 5 and the Pi 5')
    parser.add_argument('--source', type=Path, required=True, help='Directory for the private copy of the tree')
    parser.add_argument('--build', type=Path, required=True, help='Build directory for the copy')
    parser.add_argument('--output', type=Path, required=True, help='Card image to write, ending in .img')
    parser.add_argument('--jobs', type=int, default=8, help='Jobs for make. Default 8')
    args = parser.parse_args()

    if 'VALICC' not in os.environ:
        raise SystemExit('VALICC must name the Vali compiler root, for example /usr/local/valicc')
    source = args.source.resolve()
    build = args.build.resolve()
    output = args.output.resolve()
    if output.suffix != '.img':
        raise SystemExit('--output must end in .img')
    check_paths(source, build)
    logs = output.with_suffix('.logs')
    logs.mkdir(parents=True, exist_ok=True)

    copy_tree(source, logs / 'rsync.log')
    remove_handover(source, logs / 'patch.diff')
    build_tree(source, build, args.variant, args.jobs, logs)
    run([sys.executable, source / 'testing/sdtransfer_image.py', '--program', 'v3dtest', '--build', build,
         '--output', output], logs / 'image.log', IMAGE_TIMEOUT)

    record = {
        'image': str(output),
        'variant': args.variant,
        'source_copy': str(source),
        'build': str(build),
        'removed': f'__CleanInvalidatePages(buffer) in SHMCreateStorage, {KERNEL_FILE}',
        'patch': str(logs / 'patch.diff'),
        'expected': 'v3d-stale-handover: FAIL at compare, lines of 64 bytes wrong in every byte, first wrong '
                    'byte 0xa5',
        'a_pass_means': 'the handover test is too weak and must be reworked',
    }
    output.with_suffix('.negative.json').write_text(json.dumps(record, indent=2) + '\n')
    print(json.dumps(record, indent=2))


if __name__ == '__main__':
    main()
