# GLES read-back test

This program checks Mesa on Vali on a Raspberry Pi board. It draws one
triangle through Mesa's own APIs, surfaceless EGL and GLES 2, reads the
pixels back with `glReadPixels` and checks them. It prints its results on
the serial console.

The scene is the one of the V3D board test's triangle test
(`testing/target/v3dtest`) and of the recorder's GLES program
(`testing/v3drecord/triangle_gles.c`): a 64 by 64 RGBA8 texture in a
framebuffer object, cleared to 0x00FFFF00, and a triangle in 0xFF0000FF with
its corners at (16,16), (48,16) and (32,48). The check and the picture are
the triangle test's code (`triangle_image.c` there). Where the V3D board test
sends a job that Mesa made on the host, this program lets Mesa make the job
on the board, through the V3D device layer of the Mesa branch
(`librt/mesa/src/broadcom/vali`).

The program never goes into a normal system image. Test scripts put it into
an image of their own.

## Files

| File | What it holds |
| --- | --- |
| `glesreadback.c` | The steps: EGL, the context, the target, the vertices, the shaders, the draw, `glFinish`, `glReadPixels`, the release and the summary line. |
| `readback_check.c`, `readback_check.h` | The scene, the record of a failed step, and the picture and check of the read pixels. Nothing in them calls EGL or GLES. |
| `glesreadback.h` | What the steps share with the two entry files. |
| `main_vali.c` | The Vali entry: a service, its lines go to the system log. |
| `main_host.c` | The Linux entry for the host test: lines go to stdout. |
| `glesreadback.yaml` | The service manifest, with the path `/service/glesreadback`. |

`triangle_image.c` and `tiling.c` come from `testing/target/v3dtest`.

## How it runs

processd starts every service it finds in the initial ramdisk. A service is
a file `services/<name>.dll` next to `services/<name>.yaml`. The program is
an executable. Meson cannot link a Vali DLL, so Mesa's EGL,
GLESv2 and gallium libraries are static libraries on Vali, and the program
is one executable with all of Mesa in it (about 16 MB). It is linked with
the service entry of the C runtime (`-entry:__CrtServiceEntry`), which sets
up the C runtime, its TLS and the C++ constructors the same way for an
executable as for a DLL, and then calls `ServiceInitialize`. The image
stores it as `services/glesreadback.dll`. processd's loader does not look at
the file's DLL flag. No change in the OS is needed.

The program imports `c.dll`, `m.dll`, `c++.dll`, `unwind.dll`, `zlib.dll`
and `gracht.dll`. The normal ramdisk holds only `c.dll` and `gracht.dll`,
so the image tools add the others to the ramdisk's `bin` directory, from
the OS build's `bin` directory (`m.dll`) and the SDK's (`c++.dll`,
`unwind.dll`, `zlib.dll`).

`ServiceInitialize` starts the test in a job with an 8 MiB stack. A job gets
16 KiB by default, and its stack is plain heap memory without a guard page,
so an overflow would write into the heap. Mesa's shader compiler is written
for the 8 MiB a Linux program's main thread gets. The process stays alive
after the last line.

## Output

Every line starts with `gles-readback:` and is at most 255 bytes long, the
most the system log keeps of a message. Each step logs one line with what
it saw, or a failure line with the EGL or GL error. The last line is the
summary:

```
gles-readback: PASS
gles-readback: FAIL at <step>: <reason>
```

The steps, in order: `display`, `initialize`, `bind-api`, `choose-config`,
`create-context`, `make-current`, `renderer`, `create-target`,
`create-vertices`, `build-program`, `draw`, `finish`, `read-back`,
`compare`, `release`. The summary names the first step that failed. The
release runs after a failed step too, and fails the test only when
everything before it passed.

Lines worth reading:

- `initialize: ok, EGL 1.5, vendor Mesa Project, version 1.5, after <n> ms`.
  On Vali, eglInitialize opens the V3D device and looks for the graphics
  driver for up to 2 seconds.
- `renderer: ok, V3D 4.2..., OpenGL ES ... Mesa 26.2.6` names the GPU
  version Mesa found.
- `finish: ok, after <n> ms` is the time of the job, the first one Mesa
  sends on Vali.
- `read-back: ok, corners (0,0) 0x... (63,0) 0x... (0,63) 0x... (63,63) 0x...,
  <n> pixels still hold the fill 0xa5a5a5a5`. The buffer is filled with
  0xA5 before `glReadPixels`, so the count shows pixels it did not write.
- `picture:` comes 16 times, the top of the image first. `#` is the triangle
  colour, `.` the clear colour, `?` anything else, one character for each
  4 by 4 pixel block. A pass looks like the picture in the V3D board test's
  README.
- `compare: ... (red and blue swapped)` means the colour channels came back
  in another order.

Mesa's own lines go to the system log as well, with Mesa's tag in front
(`MESA:` for the driver and the device layer, `MESA-EGL:` for EGL). A Mesa
message longer than one log entry is split into numbered parts, for example
`MESA (2/3):`, and cut after 8 parts (`librt/mesa/src/util/log.c`).

## Building it and putting it on a board

The program is built against a Vali Mesa build directory, configured and
built as `docs/graphics-mesa-build.md` describes, the step that builds the
named archives included:

```sh
python3 testing/glesreadback_build.py --mesa-build <vali mesa build> \
    --output <new directory>
```

This writes `glesreadback.run`, its linker map and `glesreadback.json`.
A card image for the board:

```sh
python3 testing/sdtransfer_image.py --program glesreadback \
    --build build/<rpi build> --prebuilt <directory>/glesreadback.run \
    --runtime-dir build/valisdk/aarch64/bin --output <new directory>/rpi-glesreadback.img
```

A run on QEMU's `raspi4b` machine, which has no V3D:

```sh
python3 testing/glesreadback_boot.py --build build/<rpi4 build> \
    --program <directory>/glesreadback.run --output <new directory>
```

On QEMU no graphics device appears, so eglInitialize fails after the 2 s
driver search, and the last line is
`gles-readback: FAIL at initialize: eglInitialize failed after <n> ms, EGL error 0x3001 (EGL_NOT_INITIALIZED)`.

### What the QEMU runs found on 2026-12-07

The program does not start yet. Two problems in processd stop it, and
both need a change in the OS:

1. processd's loader refuses the program's runtime pseudo relocations.
   Mesa's C++ objects hold 101 pointers to the type_info vtables of
   `c++.dll` (`__si_class_type_info`, `__class_type_info`,
   `__vmi_class_type_info`) in `.rdata`. lld writes them as 64 bit runtime
   pseudo relocations. `services/processd/pe/rtrelocs.c` accepts the 64 bit
   size only when processd is built for amd64, so on AArch64 it logs
   `__HandleRelocationsV2 invalid relocation size 64` and fails the load.
   The 32 bit sign extension in the same file has the same amd64 only
   condition.
2. After a failed load processd itself crashes with signal 8. In
   `PEImageLoad` (`services/processd/pe/loader.c`) a failed
   `__PostProcessImage` deletes `resolvedPath`, which the module map entry
   still holds. `PEImageLoadContextDelete` then deletes it a second time
   through `PEImageUnload`. With processd gone, no later service starts.

An earlier run with `build/v3d-rpi4` failed one step before that: its
`gracht.dll` predates `gracht_client_configuration_set_context`, which the
device layer imports from the newer SDK. `testing/sdtransfer_image.py` now
checks every import against the DLLs the image will hold and stops with
the missing names.

## Host test

`python3 testing/glesreadback_test.py --mesa-build build/v3d-work/mesa-host`
compiles the program for Linux. It runs it against a stand-in for EGL and
GLES (`testing/glesreadback_fake_gl.c`) to check the flow, a failure of
every step and the check on made up pixels, and against Mesa's V3D driver on
the drm-shim of a native Mesa build. The drm-shim has no GPU: the job is
dropped and `glReadPixels` returns zeros, so that run ends with
`FAIL at compare`.

## Known limits

The V3D device layer does no cache work for the CPU reads and writes Mesa
makes (R08 in `docs/graphics-mesa-build.md`). The program does not work
around that. On a board it can show as wrong pixels in the picture, most
likely as the clear colour or zero where the triangle should be.
