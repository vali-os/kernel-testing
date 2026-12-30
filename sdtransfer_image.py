"""Build an SD test program and a test image that starts it.

A test program goes into an image, chosen with --program. The ones that need
an explanation:

- sdtransfer (the default): the SD transfer test in testing/target/sdtransfer.
  It writes a large file, reads it back, compares every sector and logs the
  throughput.
- sdtiming: the SD timing test in testing/target/sdtiming. It times the parts
  of a file read (filed, grant tokens, the SD driver, the whole path) one by
  one.
- v3dtest: the V3D board test in testing/target/v3dtest, for a Raspberry Pi
  build. It asks the V3D driver to clear a render target, to draw a triangle
  with a job that Mesa made, to reset the GPU after a job that hangs on
  purpose, and to draw the triangle again, and checks the pixels each time.
  Then it checks that the driver's buffers are uncached and that no stale
  cache line comes back over them. It takes no arguments and writes no
  file. Its README lists the result lines.
- glesreadback: the GLES read-back test in testing/target/glesreadback, for a
  Raspberry Pi build. It draws a triangle through Mesa (surfaceless EGL and
  GLES 2) and checks the pixels glReadPixels returns. This script does not
  compile it: testing/glesreadback_build.py links it with the static
  libraries of a Vali Mesa build, and --prebuilt names the result. The
  program imports DLLs that the normal ramdisk does not hold (the C++
  runtime, m.dll, zlib.dll). The script reads the program's import table
  and adds each missing DLL to the ramdisk's bin directory, from the
  build's bin directory or from the directories given with --runtime-dir
  (the SDK's bin directory).
- gleswindow: the GLES window test in testing/target/gleswindow, for a
  Raspberry Pi build. It draws moving frames with GLES 2 and shows them on
  HDMI0 through Mesa's EGL. testing/gleswindow_build.py links it, and
  --prebuilt names the result, as for glesreadback. It needs Mesa DLLs with
  the EGL platform vali. Its README describes the picture and the lines.
- glescompose: the GLES compose test in testing/target/glescompose, for a
  Raspberry Pi build. It draws scenes like those of a compositor with the
  canvas of the Vioarr server and measures the frames and the uploads.
  testing/glescompose_build.py links it, and --prebuilt names the result, as
  for gleswindow. Its README explains the numbers.
- vioarr: the Vioarr window manager, which testing/vioarr_build.py builds.
  With --vioarr-clients the image also holds the window client test
  (testing/target/vioarrclient), as two more services. Use the server entry of
  vioarr_build.py for it. testing/vioarr_client_boot.py builds and boots such an
  image on QEMU.
- inputtest: the input board test in testing/target/inputtest. For 60 seconds
  it logs every event of the keyboard and the mouse, and then what it saw.
  --arguments "1200 screen" gives another time, and lines for a machine whose
  log is read from the screen. Its README says what the person at the board does.
- hvsprobe: the read-only board check of the display hardware in
  testing/target/hvsprobe, for a Raspberry Pi build. It is a driver module,
  not a service: it goes into the ramdisk's modules directory, and deviced
  starts it for the scaler, the HDMI pixel valves and, on the Pi 5, the
  IOMMU units. It reads their registers and writes none. Its README lists
  the result lines. With --display-overlay the image's config.txt also loads
  the vali-display overlay, which enables the scaler and the pixel valves.
  Without it the board trees leave them disabled, and on the Pi 5 only the
  IOMMU units are read.
- displaytest: the board test of the display module in
  testing/target/displaytest, for a Raspberry Pi build. It shows a red image
  on HDMI0 and flips to a second image. --arguments picks what the second
  image holds: "color-bars" (the default, also for no arguments), painted by
  the CPU, "color-bars-end", which also ends the program 10 seconds later, for
  testing/fb_display_boot.py, or "gpu-present", a square the V3D renders into the image after
  the graphics service imported it. "gpu-render-wait" renders the same
  square, and the display module waits for the GPU jobs before it shows the
  image. "session-end" starts a second process of the program that takes
  the control session and ends without close, and the program must get
  control after it. That mode's image holds displaytest-session-end.yaml as
  the manifest, which also gives grant-control. "graphics-end" starts a
  second process that imports the second image into a graphics session and
  ends without close, and the program must be able to import it after that.
  "modes" shows every mode of the output for a few seconds and goes back to
  mode 0. "hotplug" asks for the HDMI cable to be pulled and put back, and
  checks what the display module reports. "console-back" lets the log of
  syslogd come back to the screen, after its own session and after a second
  process that crashed with a picture on the screen. Its image holds
  displaytest-session-end.yaml as well.
  Its README lists the result lines.
- disktouch: the disk check in testing/target/disktouch. It waits, then
  writes a file to a directory, flushes it, reads it back and compares it.
  testing/interrupt_qemu_test.py --disk-after-exit builds it with its own
  image, next to the EDU self-test driver.
- netthroughput: the network throughput test in testing/target/netthroughput.
  It sends and receives UDP datagrams with testing/net/throughput_peer.py,
  which runs on a Linux machine in the same network and finds the guest by its
  broadcast. It takes no arguments.

The programs are never part of the normal build or install tree. This script
builds the chosen one against a configured and built OS build directory, puts
it into a copy of that build's initial ramdisk as a service, and builds a disk
image from the copy. The build directory itself is only read: the image goes
to --output, and nothing in the build directory changes, build/disk.img
included.

processd starts every service it finds in the initial ramdisk during boot,
so the program runs on every boot of the test image. A module program
(hvsprobe) runs when deviced finds a device its manifest names. It gets no command line
(services only get their API path), so its arguments are built into it as
one text line, --arguments here. The top of the program's main source file
(sdtransfer.c, sdtiming.c or displaytest.c) lists the options and the result
lines.

Images:

- Generic AMD64 or AArch64 build: a system disk without the vali-data
  partition, the same as `testing/sdhci_card.py system-image` builds, with the
  program added. An SD card with a vali-data partition is then mounted at
  /data, and the program writes its file there. testing/sdtransfer_boot.py
  builds and boots these.
- Raspberry Pi 4 build: the card image for the board, with the boot partition
  and a vali-data partition that the system mounts at /data. The program
  writes its file to /data on the same card. The vali-data partition is
  larger than in the normal image (--data-size), so a large test file fits.

Examples:

    python3 testing/sdtransfer_image.py --build build/verify-amd64 \\
        --output build/verify-amd64/sdtransfer-nodata.img
    python3 testing/sdtransfer_image.py --build build \\
        --output build/rpi4-transfer-test.img \\
        --arguments "--file-mib 64 --request-kib 1024,256,1024 --passes 3"
    python3 testing/sdtransfer_image.py --program sdtiming --build build \\
        --output build/rpi4-timing-test.img
    python3 testing/sdtransfer_image.py --program glesreadback --build build \\
        --prebuilt build/glesreadback-vali/glesreadback.run \\
        --runtime-dir build/valisdk/aarch64/bin --output build/rpi4-glesreadback.img
    python3 testing/sdtransfer_image.py --program hvsprobe --display-overlay \\
        --build build/hvsprobe-rpi5 --output build/v3d-work/stage1/cm5-hvsprobe-display.img
    python3 testing/sdtransfer_image.py --program displaytest --build build/rpi4 \\
        --arguments gpu-present --output build/rpi4-displaytest-gpu.img

The script refuses to write build/disk.img or any disk.img directly in a
build directory. Next to the image it writes <image>.json with the program
name, the arguments and the SHA-256 of the program, the ramdisk and the
image, for a prebuilt program the DLLs that were added, and whether
config.txt loads the vali-display overlays.
"""
import argparse
import hashlib
import json
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

import sdhci_card

ROOT = Path(__file__).resolve().parents[1]


# The two kinds of program, the entry point the runtime library gives each,
# and the ramdisk directory each is started from.
SERVICE = 'service'
MODULE = 'module'
ENTRY_POINTS = {SERVICE: '__CrtServiceEntry', MODULE: '__CrtModuleEntry'}
RAMDISK_DIRECTORIES = {SERVICE: 'services', MODULE: 'modules'}


class Program:
    """One test program: its directory under testing/target, its sources,
    and the define that carries its argument line. The program's name is
    also the name of its DLL and of its manifest (<name>.yaml).
    A program without arguments has no define (None), and then gets no
    argument line. protocol_sources are generated sources from the build's
    protocols directory that the program needs and no library holds. A
    prebuilt program has no sources here: it is built elsewhere and given
    with --prebuilt. kind is SERVICE or MODULE: processd starts a service
    from the ramdisk's services directory, deviced starts a module (a
    driver) from its modules directory when a device matches its manifest.
    mode_manifests names, for an argument line, a manifest in the program's
    directory that the image holds in place of <name>.yaml, for a mode that
    needs other capabilities."""

    def __init__(self, name, sources, arguments_define=None, protocol_sources=(), prebuilt=False, kind=SERVICE,
                 mode_manifests=None):
        self.name = name
        self.directory = ROOT / 'testing/target' / name
        self.sources = sources
        self.arguments_define = arguments_define
        self.protocol_sources = protocol_sources
        self.prebuilt = prebuilt
        self.kind = kind
        self.mode_manifests = mode_manifests or {}

    def manifest(self, arguments):
        """The manifest the image holds for this argument line."""
        return self.directory / self.mode_manifests.get(arguments, f'{self.name}.yaml')


PROGRAMS = {
    'sdtransfer': Program('sdtransfer', ('pattern.c', 'sdtransfer.c'), 'TRANSFER_ARGUMENTS'),
    'sdtiming': Program('sdtiming', ('statistics.c', 'sdtiming.c'), 'TIMING_ARGUMENTS',
                        protocol_sources=('sys_file_service_client.c',)),
    # The V3D board test takes no arguments. The graphics clients are in no
    # library of the OS build, so the program compiles them itself.
    'v3dtest': Program('v3dtest', ('test_run.c', 'test_calls.c', 'test_views.c', 'render_list.c', 'clear.c',
                                   'tiling.c', 'triangle_job_v42.c', 'triangle_job_v71.c', 'triangle_load.c',
                                   'triangle_image.c', 'triangle.c', 'reset.c', 'view_cache.c', 'stale.c',
                                   'session.c', 'v3dtest.c'),
                       protocol_sources=('ctt_graphics_service_client.c', 'ctt_graphics_v3d_service_client.c')),
    # The GLES read-back test is linked with Mesa by testing/glesreadback_build.py.
    'glesreadback': Program('glesreadback', (), prebuilt=True),
    # The GLES window test is linked with Mesa by testing/gleswindow_build.py.
    'gleswindow': Program('gleswindow', (), prebuilt=True),
    # The GLES compose test is linked with Mesa and with the canvas of the Vioarr
    # server by testing/glescompose_build.py.
    'glescompose': Program('glescompose', (), prebuilt=True),
    # The Vioarr window manager is built by testing/vioarr_build.py from its own checkout.
    # --vioarr-clients adds the two programs of the window client test next to it.
    'vioarr': Program('vioarr', (), prebuilt=True),
    # The input client is in no library of the OS build, so the program compiles it
    # itself. The arguments are "<seconds> [screen]" (testing/target/inputtest/options.h).
    'inputtest': Program('inputtest', ('key_names.c', 'modifiers.c', 'devices.c', 'summary.c', 'options.c',
                                       'inputtest.c'), 'INPUTTEST_ARGUMENTS',
                         protocol_sources=('ctt_input_service_client.c',)),
    # The read-only board check of the display hardware is a driver module.
    # It takes no arguments and serves the driver contract to deviced.
    'hvsprobe': Program('hvsprobe', ('common.c', 'iommu.c', 'pixelvalve.c', 'scaler.c', 'main_vali.c'),
                        protocol_sources=('ctt_driver_service_server.c',), kind=MODULE),
    # The display board test opens a control session on bcm-display and flips
    # from solid red to SMPTE color bars on HDMI0. Its argument line picks
    # the mode: "color-bars" (also an empty line), "color-bars-end", which
    # ends the program after it, "gpu-present", where the
    # V3D renders into the second image, "gpu-render-wait", where the
    # display module also waits for the GPU jobs, "session-end", where a
    # child process of the program takes control and ends without close,
    # "graphics-end", where a child imports an image into a graphics session
    # and ends without close, "modes", which shows every mode of the output,
    # "hotplug", which asks for the HDMI cable to be pulled and put back, or
    # "console-back", where the log comes back to the screen after a client
    # that closed and after a child process that crashed
    # (testing/target/displaytest/README.md).
    # The GPU part uses the calls and the render list of the V3D board test.
    # The search for the drivers and the display session are shared with
    # gleswindow (testing/target/displayclient).
    # The session-end and the console-back mode get the child_exited event of
    # processd, so the program builds the client of the process contract. They
    # give their child display-control, which needs grant-control, so their
    # images hold displaytest-session-end.yaml. The child of the graphics-end mode needs
    # no capability, so that mode keeps displaytest.yaml.
    'displaytest': Program('displaytest', ('../v3dtest/test_run.c', '../v3dtest/test_calls.c',
                                           '../v3dtest/test_views.c', '../v3dtest/render_list.c',
                                           '../displayclient/device_search.c', '../displayclient/display_session.c',
                                           'gpu_present.c', 'session_end.c', 'graphics_end.c', 'apply.c', 'modes.c',
                                           'hotplug.c', 'console_back.c', 'displaytest.c'),
                           'DISPLAYTEST_ARGUMENTS',
                           protocol_sources=('ctt_display_service_client.c', 'ctt_graphics_service_client.c',
                                             'ctt_graphics_v3d_service_client.c', 'sys_process_service_client.c'),
                           mode_manifests={'session-end': 'displaytest-session-end.yaml',
                                           'console-back': 'displaytest-session-end.yaml'}),
    # The disk check after a driver ended (testing/target/disktouch). Only
    # testing/interrupt_qemu_test.py --disk-after-exit builds it. Its argument
    # line is "<seconds> <mib> <directory>".
    'disktouch': Program('disktouch', ('disktouch.c',), 'DISKTOUCH_ARGUMENTS'),
    # The guest of the network throughput test. It takes no arguments: the peer
    # (testing/net/throughput_peer.py) tells it over the network what to run.
    'netthroughput': Program('netthroughput', ('message.c', 'netthroughput.c')),
}
DEFAULT_PROGRAM = 'sdtransfer'

# The window client test, which testing/vioarr_client_build.py builds. Its two programs
# are services of their own and need the server in the same image.
VIOARR_CLIENTS = ('vioarrclient', 'vioarrclient2')
VIOARR_CLIENT_DIRECTORY = ROOT / 'testing/target/vioarrclient'

# The display overlays (boot/rpi/firmware/overlays) and the config.txt
# section of each. --display-overlay adds them to the image's config.txt.
DISPLAY_OVERLAYS = (('pi4', 'vali-display-pi4'), ('pi5', 'vali-display-pi5'))

# Libraries a service links against, as in the link line of the services
# in the OS build (for example build/<arch>/services/served). ddk-storage.lib
# holds StorageTransfer and StorageFlush.
LINK_LIBRARIES = ('ddk-storage.lib', 'ddk-system.lib', 'libds.lib', 'librt.lib', 'gracht.dll.lib', 'c.dll.lib')

# Seconds mkvafs may take. Compressing the normal ramdisk takes seconds, but
# aplib, the only compression the ramdisk reader knows, is slow on large
# files: the glesreadback program (16 MB, all of Mesa) takes minutes.
MKVAFS_TIMEOUT = 1800

# Defaults of the generic and Raspberry Pi images.
GENERIC_IMAGE_SIZE = '4GB'
RPI_IMAGE_SIZE = '1GB'
RPI_DATA_SIZE = '880MB'


def sha256(path):
    with Path(path).open('rb') as source:
        return hashlib.file_digest(source, 'sha256').hexdigest()


def read_cache(build):
    """The VALI_ARCH and VALI_PLATFORM the build directory was configured with."""
    values = {}
    for line in (build / 'CMakeCache.txt').read_text().splitlines():
        match = re.match(r'(VALI_ARCH|VALI_PLATFORM|VALI_PLATFORM_VARIANT):STRING=(.*)', line)
        if match:
            values[match[1]] = match[2]
    if 'VALI_ARCH' not in values or 'VALI_PLATFORM' not in values:
        raise SystemExit(f'{build}/CMakeCache.txt has no VALI_ARCH or VALI_PLATFORM')
    return values


def service_flags(build):
    """Compiler and target flags of a service in this build.

    They are taken from the compile command of served's main.c in
    compile_commands.json, so the program is built for the same target with
    the same configuration defines as the system it runs on."""
    commands = json.loads((build / 'compile_commands.json').read_text())
    for entry in commands:
        if entry['file'].endswith('services/served/main.c'):
            words = entry['command'].split() if 'command' in entry else entry['arguments']
            compiler = words[0]
            kept = []
            for word in words[1:]:
                if (word.startswith('--target=') or word.startswith('-march=') or word.startswith('-D__OSCONFIG_')
                        or word == '-mno-outline-atomics') and word not in kept:
                    kept.append(word)
            return compiler, kept
    raise SystemExit(f'{build}/compile_commands.json has no compile command for services/served/main.c')


def check_arguments(arguments):
    """The arguments become a C string literal, so they must not contain quotes or backslashes."""
    if '"' in arguments or '\\' in arguments:
        raise SystemExit('--arguments must not contain " or \\')
    if len(arguments) >= 256:
        raise SystemExit('--arguments must be shorter than 256 characters')


def build_program(build, work, arguments, log, program=PROGRAMS[DEFAULT_PROGRAM]):
    """Compile and link the program as a service or module DLL. Returns its path."""
    check_arguments(arguments)
    if program.arguments_define is None and arguments:
        raise SystemExit(f'{program.name} takes no arguments')
    compiler, target = service_flags(build)
    flags = [compiler] + target + [
        '-fms-extensions', '-ffreestanding', '-nostdlib', '-nostdlibinc', '-O2', '-Wall', '-Werror',
        '-Wno-address-of-packed-member', '-Wno-unused-function']
    if program.arguments_define is not None:
        flags.append(f'-D{program.arguments_define}="{arguments}"')
    includes = ['-I' + str(ROOT / path) for path in (
        'librt/libc/include', 'librt/libos/include', 'librt/libddk/system/include', 'librt/libds/include',
        'librt/libgracht/include')] + ['-I' + str(build / 'protocols')]
    objects = []
    sources = [program.directory / source for source in program.sources]
    sources += [build / 'protocols' / source for source in program.protocol_sources]
    with log.open('w') as handle:
        for source in sources:
            output = work / (source.name + '.obj')
            command = flags + includes + ['-c', str(source), '-o', str(output)]
            handle.write(' '.join(command) + '\n')
            handle.flush()
            subprocess.run(command, check=True, stdout=handle, stderr=subprocess.STDOUT, timeout=300)
            objects.append(str(output))
        dll = work / f'{program.name}.dll'
        command = flags + ['-D_DLL', '-shared', '-Xlinker', '-lldmap',
                           '-Xlinker', f'-entry:{ENTRY_POINTS[program.kind]}',
                           '-Xlinker', f'-implib:{work / (program.name + ".dll.lib")}', '-o', str(dll)] + objects
        command += [str(build / 'lib' / library) for library in LINK_LIBRARIES]
        handle.write(' '.join(command) + '\n')
        handle.flush()
        subprocess.run(command, check=True, stdout=handle, stderr=subprocess.STDOUT, timeout=300)
    return dll


def readobj(build, option, path):
    """The output of llvm-readobj from the directory of the build's compiler."""
    compiler, _ = service_flags(build)
    result = subprocess.run([str(Path(compiler).parent / 'llvm-readobj'), option, str(path)], check=True,
                            capture_output=True, text=True, timeout=60)
    return result.stdout


def pe_imports(build, path):
    """The functions a PE file imports, as {DLL name: [function names]}."""
    imports = {}
    current = None
    for line in readobj(build, '--coff-imports', path).splitlines():
        line = line.strip()
        if line.startswith('Name: '):
            current = imports.setdefault(line[len('Name: '):], [])
        elif line.startswith('Symbol: ') and current is not None:
            current.append(line[len('Symbol: '):].split(' ')[0])
        elif line == '}':
            current = None
    return imports


def pe_exports(build, path):
    """The names of the functions a PE file exports."""
    return {line.strip()[len('Name: '):] for line in readobj(build, '--coff-exports', path).splitlines()
            if line.strip().startswith('Name: ')}


def runtime_files(build, program_file, runtime_dirs):
    """The DLLs a prebuilt program needs that the build's ramdisk does not
    hold, as (source, path in the ramdisk) pairs for build_initrd.

    The loader finds DLLs in /initfs/bin, the ramdisk's bin directory. A DLL
    that is already there is kept, so the program uses the system's own c.dll
    and gracht.dll. A missing one is taken from the build's bin directory
    first, then from runtime_dirs in order. The imports of every added DLL
    are followed the same way.

    Every imported function must be exported by the DLL the ramdisk will
    hold. A program linked against a newer SDK than the build can import a
    function the build's DLL does not have yet, and processd's loader then
    fails the start (on 2026-12-07 processd itself crashed after such a
    failure, see testing/target/glesreadback/README.md). The script stops
    with the names instead."""
    ramdisk_bin = build / 'deploy/hdd/system/bin'
    chosen = {path.name.lower(): path for path in ramdisk_bin.iterdir()}
    search = [build / 'bin'] + [Path(directory).resolve() for directory in runtime_dirs]
    pending = [program_file]
    added = []
    missing = []
    unresolved = []
    while pending:
        importer = pending.pop(0)
        for name, functions in pe_imports(build, importer).items():
            if name.lower() not in chosen:
                source = next((directory / name for directory in search if (directory / name).is_file()), None)
                if source is None:
                    missing.append(name)
                    continue
                chosen[name.lower()] = source
                added.append((source, Path('bin') / name))
                pending.append(source)
            exports = pe_exports(build, chosen[name.lower()])
            unresolved += [f'{function} ({importer.name} from {chosen[name.lower()]})' for function in functions
                           if function not in exports]
    if missing:
        raise SystemExit(f'{program_file.name} needs {", ".join(sorted(set(missing)))}, which neither the ramdisk '
                         f'nor {", ".join(str(directory) for directory in search)} hold. Pass the SDK\'s bin '
                         'directory with --runtime-dir.')
    if unresolved:
        raise SystemExit('these imports are not exported by the DLL the image would hold, the build is older or '
                         'newer than the SDK the program was linked against: ' + ', '.join(unresolved))
    return added


def vioarr_client_files(build, work, clients, runtime_dirs):
    """The files that put both programs of the window client test into the ramdisk, as
    (source, path in the ramdisk) pairs for build_initrd: the programs, their manifests and
    the DLLs that the build does not hold. clients is the output directory of
    testing/vioarr_client_build.py."""
    files = []
    for name in VIOARR_CLIENTS:
        program = clients / f'{name}.run'
        if not program.is_file():
            raise SystemExit(f'{clients} has no {name}.run, see testing/vioarr_client_build.py')
        dll = work / f'{name}.dll'
        shutil.copyfile(program, dll)
        services = Path(RAMDISK_DIRECTORIES[SERVICE])
        files += [(dll, services / dll.name), (VIOARR_CLIENT_DIRECTORY / f'{name}.yaml', services / f'{name}.yaml')]
        files += runtime_files(build, dll, runtime_dirs)
    return files


def build_initrd(build, work, dll, ramdisk_arch, log, program=PROGRAMS[DEFAULT_PROGRAM], manifest=None,
                 extra_files=(), compression='aplib'):
    """Copy the build's ramdisk tree, add the program as a service or module,
    and pack it.

    The tree is build/deploy/hdd/system, the same input the build's own
    install_prepare target packs. manifest is the manifest to use, by
    default <name>.yaml in the program's directory. It is always stored as
    <name>.yaml, the name processd and deviced look for next to the DLL. A
    service goes into services, a module into modules. extra_files
    holds (source, path in the ramdisk) pairs of more files to add, for
    example a program the test starts. compression is the one of mkvafs. It
    is "none" for a ramdisk with a file that takes too long to compress."""
    tree = work / 'initrd-root'
    shutil.copytree(build / 'deploy/hdd/system', tree, symlinks=True)
    directory = tree / RAMDISK_DIRECTORIES[program.kind]
    shutil.copyfile(dll, directory / f'{program.name}.dll')
    manifest = manifest or program.directory / f'{program.name}.yaml'
    shutil.copyfile(manifest, directory / f'{program.name}.yaml')
    for source, target in extra_files:
        destination = tree / target
        destination.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source, destination)
    initrd = work / 'initrd.mos'
    with log.open('w') as handle:
        subprocess.run([str(build / 'tools/host/bin/mkvafs'), '--arch', ramdisk_arch, '--compression', compression,
                        '--out', str(initrd), str(tree)],
                       check=True, stdout=handle, stderr=subprocess.STDOUT, timeout=MKVAFS_TIMEOUT)
    return initrd


def rpi_model(model_text, data_size):
    """The Raspberry Pi model with another size for the vali-data partition."""
    head, separator, data = model_text.partition('  - label: vali-data\n')
    if not separator:
        raise SystemExit('the Raspberry Pi model has no vali-data partition')
    data, count = re.subn(r'(\n    size: )\S+', rf'\g<1>{data_size}', '\n' + data, count=1)
    if count != 1:
        raise SystemExit('the vali-data partition of the Raspberry Pi model has no size')
    return head + separator + data[1:]


def stage_generic(build, stage, initrd):
    """The files the generic GPT models read, with the new ramdisk."""
    shutil.copytree(build / 'boot-assets', stage / 'boot-assets', symlinks=True)
    shutil.copytree(build / 'deploy', stage / 'deploy', symlinks=True)
    shutil.copyfile(initrd, stage / 'deploy/hdd/boot/initrd.mos')


def add_display_overlay(stage):
    """Makes the staged config.txt load the display overlay of each board.

    The overlays must be in the staged overlays directory, which the build's
    install_prepare target fills. Each dtoverlay line goes into its own
    [pi4] or [pi5] section, then [all] is opened again, so the lines come
    after everything the build's config.txt sets."""
    config = stage / 'boot-assets/config.txt'
    for _, overlay in DISPLAY_OVERLAYS:
        if not (stage / 'boot-assets/overlays' / f'{overlay}.dtbo').is_file():
            raise SystemExit(f'the build has no overlays/{overlay}.dtbo in boot-assets, run make install_prepare')
    text = config.read_text()
    missing = [(section, overlay) for section, overlay in DISPLAY_OVERLAYS
               if f'dtoverlay={overlay}' not in text.splitlines()]
    if not missing:
        return
    lines = ['', '# Added by testing/sdtransfer_image.py --display-overlay for the read-only',
             '# display check (testing/target/hvsprobe). It enables the scaler and the',
             '# pixel valves that feed HDMI.']
    for section, overlay in missing:
        lines += [f'[{section}]', f'dtoverlay={overlay}']
    lines += ['[all]', '']
    config.write_text(text + '\n'.join(lines))


def stage_rpi(build, stage, initrd, log):
    """The files the Raspberry Pi model reads, with the new ramdisk.

    The firmware loads boot-payload.bin, which holds phoenix and the ramdisk.
    It is packed again with tools/rpi/bundle.py, as the build's
    install_prepare target does."""
    shutil.copytree(build / 'boot-assets', stage / 'boot-assets', symlinks=True)
    shutil.copytree(build / 'deploy/hdd/system', stage / 'deploy/hdd/system', symlinks=True)
    shutil.copyfile(initrd, stage / 'boot-assets/initrd.mos')
    with log.open('w') as handle:
        subprocess.run(['python3', str(ROOT / 'tools/rpi/bundle.py'), '--phoenix', str(build / 'bin/phoenix.mos'),
                        '--ramdisk', str(initrd), '--output', str(stage / 'boot-assets/boot-payload.bin')],
                       check=True, stdout=handle, stderr=subprocess.STDOUT, timeout=300)


def check_output(output, build):
    """Never write build/disk.img or any image the OS build itself makes."""
    resolved = output.resolve()
    for directory in {build.resolve(), (ROOT / 'build').resolve()}:
        if resolved == directory / 'disk.img':
            raise SystemExit(f'refusing to write {resolved}: that is the build\'s own image')
    if resolved.suffix != '.img':
        raise SystemExit('--output must end in .img')


def build_image(build, output, arguments, mkcdk=None, size=None, data_size=RPI_DATA_SIZE, keep_work=None,
                program_name=DEFAULT_PROGRAM, prebuilt=None, runtime_dirs=(), display_overlay=False,
                vioarr_clients=None, compression='aplib', keep_data_partition=False):
    """Build the program and the test image. Returns the manifest that is
    also written to <output>.json. program_name is a key of PROGRAMS. A
    prebuilt program is not compiled here: prebuilt names its file, and
    runtime_dirs the directories to take missing DLLs from (runtime_files).
    display_overlay makes a Raspberry Pi image's config.txt load the
    vali-display overlays (add_display_overlay). vioarr_clients names the
    directory with the window client test, which is added next to vioarr.
    keep_data_partition leaves the vali-data partition in a generic image,
    for a machine without an SD card."""
    program = PROGRAMS[program_name]
    build = build.resolve()
    output = output.resolve()
    check_output(output, build)
    if program.prebuilt != (prebuilt is not None):
        raise SystemExit(f'{program.name} needs --prebuilt' if program.prebuilt
                         else f'{program.name} is built from its sources, --prebuilt is only for prebuilt programs')
    if prebuilt is not None and arguments:
        raise SystemExit(f'{program.name} takes no arguments')
    if vioarr_clients is not None and program.name != 'vioarr':
        raise SystemExit(f'--vioarr-clients is for the program vioarr and not for {program.name}')
    cache = read_cache(build)
    rpi = cache['VALI_PLATFORM'] == 'rpi'
    arch = cache['VALI_ARCH']
    if display_overlay and not rpi:
        raise SystemExit('--display-overlay is only for a Raspberry Pi build')
    ramdisk_arch = 'arm64' if arch == 'aarch64' else arch
    mkcdk = sdhci_card.find_mkcdk(mkcdk)
    if rpi:
        model_source = ROOT / 'cmake/models/vali-rpi-gpt.yaml'
        size = size or RPI_IMAGE_SIZE
    elif arch == 'aarch64':
        model_source = ROOT / 'cmake/models/vali-arm64-gpt.yaml'
        size = size or GENERIC_IMAGE_SIZE
    else:
        model_source = ROOT / 'cmake/models/vali-gpt.yaml'
        size = size or GENERIC_IMAGE_SIZE

    output.parent.mkdir(parents=True, exist_ok=True)
    logs = output.with_suffix('.logs')
    logs.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=f'vali-{program.name}-', dir=keep_work) as directory:
        work = Path(directory)
        extra_files = []
        if prebuilt is not None:
            # processd starts services/<name>.dll, so the program is stored
            # under that name whatever its file is called.
            dll = work / f'{program.name}.dll'
            shutil.copyfile(prebuilt, dll)
            extra_files = runtime_files(build, dll, runtime_dirs)
            if vioarr_clients is not None:
                extra_files += vioarr_client_files(build, work, Path(vioarr_clients).resolve(), runtime_dirs)
        else:
            dll = build_program(build, work, arguments, logs / 'program.log', program)
        initrd = build_initrd(build, work, dll, ramdisk_arch, logs / 'mkvafs.log', program,
                              manifest=program.manifest(arguments), extra_files=extra_files, compression=compression)
        stage = work / 'stage'
        stage.mkdir()
        model = work / 'model.yaml'
        if rpi:
            stage_rpi(build, stage, initrd, logs / 'bundle.log')
            if display_overlay:
                add_display_overlay(stage)
            shutil.copyfile(stage / 'boot-assets/config.txt', logs / 'config.txt')
            model.write_text(rpi_model(model_source.read_text(), data_size))
        else:
            stage_generic(build, stage, initrd)
            model_text = model_source.read_text()
            model.write_text(model_text if keep_data_partition else sdhci_card.strip_data_partition(model_text))
        if output.exists():
            output.unlink()
        sdhci_card.run_mkcdk(stage, output, size, model, logs / 'mkcdk.log', mkcdk)
        # mkcdk can report a partition that does not fit and still exit
        # with 0, leaving an empty image behind.
        if not output.exists() or output.stat().st_size == 0:
            raise SystemExit(f'mkcdk did not build {output}, see {logs / "mkcdk.log"}')
        shutil.copyfile(model, logs / 'model.yaml')
        shutil.copyfile(dll, logs / f'{program.name}.dll')
        manifest = {
            'program': program.name,
            'kind': program.kind,
            'image': str(output),
            'image_bytes': output.stat().st_size,
            'image_sha256': sha256(output),
            'build': str(build),
            'arch': arch,
            'platform': cache['VALI_PLATFORM'] + cache.get('VALI_PLATFORM_VARIANT', ''),
            'arguments': arguments,
            'program_manifest': program.manifest(arguments).name,
            'program_sha256': sha256(dll),
            'prebuilt': str(Path(prebuilt).resolve()) if prebuilt is not None else None,
            'runtime_files': [{'source': str(source), 'ramdisk': '/' + str(target)} for source, target in extra_files],
            'vioarr_clients': [{'name': name, 'manifest': f'{name}.yaml', 'sha256': sha256(work / f'{name}.dll')}
                               for name in VIOARR_CLIENTS] if vioarr_clients is not None else [],
            'initrd_sha256': sha256(initrd),
            'initrd_compression': compression,
            # The kernel of a Raspberry Pi image is in the boot payload of the firmware.
            'kernel_sha256': None if rpi else sha256(stage / 'deploy/hdd/boot/kernel.mos'),
            'display_overlay': display_overlay,
            'model': model_source.name,
            'vali_data': f'vali-data resized to {data_size}' if rpi else
                         'kept' if keep_data_partition else 'removed, the SD card provides /data',
            'mkcdk': mkcdk,
            'mkcdk_version': sdhci_card.mkcdk_version(mkcdk),
        }
    output.with_suffix('.json').write_text(json.dumps(manifest, indent=2) + '\n')
    return manifest


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--build', type=Path, required=True, help='Built OS build directory (make and install_prepare)')
    parser.add_argument('--output', type=Path, required=True, help='Image to write, ending in .img')
    parser.add_argument('--program', choices=sorted(PROGRAMS), default=DEFAULT_PROGRAM,
                        help=f'Test program to build. Default {DEFAULT_PROGRAM}')
    parser.add_argument('--arguments', default='',
                        help='Argument line built into the program (see sdtransfer.c or sdtiming.c)')
    parser.add_argument('--mkcdk', type=Path, help='mkcdk executable. Defaults to mkcdk from PATH')
    parser.add_argument('--size', help=f'Image size. Default {GENERIC_IMAGE_SIZE}, or {RPI_IMAGE_SIZE} for the Pi')
    parser.add_argument('--data-size', default=RPI_DATA_SIZE, help='Size of the Pi image\'s vali-data partition')
    parser.add_argument('--prebuilt', type=Path,
                        help='The program file of a prebuilt program (glesreadback: testing/glesreadback_build.py, '
                             'gleswindow: testing/gleswindow_build.py, glescompose: testing/glescompose_build.py)')
    parser.add_argument('--display-overlay', action='store_true',
                        help='Raspberry Pi only: config.txt also loads the vali-display overlays (for hvsprobe)')
    parser.add_argument('--runtime-dir', type=Path, action='append', default=[],
                        help='Directory with DLLs a prebuilt program imports, for example the SDK\'s bin directory. '
                             'May be given more than once')
    parser.add_argument('--vioarr-clients', type=Path,
                        help='Only for vioarr: output directory of testing/vioarr_client_build.py. The image then '
                             'also starts the two programs of the window client test')
    parser.add_argument('--ramdisk-compression', choices=('aplib', 'none'), default='aplib',
                        help='"none" for a Mesa build with llvmpipe, whose gallium_dri.dll takes too long to '
                             'compress. Default aplib')
    parser.add_argument('--keep-data-partition', action='store_true',
                        help='Generic build only: leave the vali-data partition in, for a machine without an SD card')
    args = parser.parse_args()
    manifest = build_image(args.build, args.output, args.arguments, args.mkcdk, args.size, args.data_size,
                           program_name=args.program, prebuilt=args.prebuilt, runtime_dirs=args.runtime_dir,
                           display_overlay=args.display_overlay, vioarr_clients=args.vioarr_clients,
                           compression=args.ramdisk_compression, keep_data_partition=args.keep_data_partition)
    print(json.dumps(manifest, indent=2))


if __name__ == '__main__':
    main()
