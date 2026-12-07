# V3D job recorder

The triangle test of the V3D board test (`testing/target/v3dtest`) sends a
job that Mesa's V3D driver made, so nobody has to write the binning list,
the shader records and the shaders by hand. This directory holds the tool
that records that job on the host and writes it into the C tables
`triangle_job_v42.c` and `triangle_job_v71.c` of the board test. It is only
needed to record the job again. Everything here runs on the host, and
nothing of it goes into the OS.

| File | What it holds |
| --- | --- |
| `triangle_gles.c` | The GLES program: surfaceless EGL, one triangle into a 64 by 64 RGBA8 texture, and `glFinish`, so exactly one job goes out. |
| `recorder.c` | A device for Mesa's drm-shim. It stands in for the Linux V3D driver and writes down the job. |
| `record.py` | Builds both, records, checks the recordings and writes the tables. |
| `record_test.py` | Checks of `record.py`'s analysis on made up recordings. |

## How the recording works

Mesa has a "drm-shim" (`src/drm-shim` in Mesa): a library loaded with
`LD_PRELOAD` that answers Mesa's calls to a kernel driver, so Mesa runs on a
machine without the GPU. Mesa's own V3D device for it
(`src/broadcom/drm-shim/v3d_noop.c`) answers every request and drops the
jobs. `recorder.c` is a device of our own for the same shim core. `record.py`
compiles it with the compile command Mesa's build used for `v3d_noop.c`
(from `compile_commands.json`) and links it with the link line of Mesa's own
shim (from `build.ninja`), against the shim core and Mesa's util library of
the native build. Mesa's source tree is only read.

The recorder answers like the Vali graphics service does
(`librt/mesa/src/broadcom/vali/v3d_vali_param.c`), so Mesa makes the choices
it makes on Vali. Every `SUPPORTS_*` question answers 0: no texture
formatting, compute, cache flush, performance counter, multisync, CPU or
super page support. `MAX_PERF_COUNTERS` answers 0. The reset counters and
unknown parameters fail with `EINVAL`. Mesa's `v3d_noop.c` answers 1 to six
of the `SUPPORTS_*` questions, 0 to the reset counters, and fails super
pages. The identity registers for 7.1 are those the Compute Module 5 gave on
2026-12-07 for the three registers Mesa reads (CORE0_IDENT0 0x07443356,
CORE0_IDENT1 0x81001431, HUB_IDENT3 0x00020a10). The other three, and all
seven for 4.2, are the values of `v3d_noop.c`, which the register model of
the host harness also uses. Texture formatting, compute, CPU and performance
counter requests fail with `ENOSYS`, as on Vali, and so does
`GET_BO_OFFSET`.

On `SUBMIT_CL` the recorder keeps the submit parameters and every buffer the
job names: its creation index, GPU address, size and bytes. At the end of
the process it writes them to a file, but only when exactly one job was sent.
A second job, or none, writes nothing, and `record.py` stops at the missing
file. Mesa's text dump of the job (`V3D_DEBUG=clif`) is turned on in one of
the runs, for the checks below.

## Finding the addresses

The bytes of a buffer hold GPU addresses here and there: in the binning and
render lists, in the shader record, in the generic tile list. The board test
must replace each one with the address of its own buffer. To find them, each
GPU version is recorded twice, and the recorder hands out GPU addresses from
two layouts:

- First layout: the buffers one after the other from 0x00100000, each at the
  next multiple of 4 KiB.
- Second layout: buffer i lies 0x01001000 times (i + 1) bytes above its place
  in the first layout.

The step between the layouts changes bits 12 to 15 and bits 24 to 31 of an
address by a different amount for each buffer, and leaves bits 0 to 11 alone.
So an address word differs between the two runs in its second and fourth
byte, never in its first, and the change names the buffer. Every 32 bit word
that differs between the runs must be one buffer's address plus the same
offset in both runs, with an offset inside that buffer or just past its end.
Any other difference stops `record.py`. The offset keeps the low bits that
other fields of a packet put next to an address, for example the thread
flags beside a shader address. That works because Mesa's packer adds an
address to its word unshifted (`gen_pack_header.py`), so no address field
needed Mesa's packet decoder.

## The checks

For each GPU version `record.py` stops on the first check that fails:

1. Both runs made the same buffers in the same order with the same sizes, at
   the places the layouts give them, and drew the same thing.
2. Every word that differs is an address, as above.
3. The self-check: the first recording, with every address field set for the
   second layout, equals the second recording byte for byte.
4. The address fields match Mesa's text dump: the same number, in the same
   buffers, in the same order, pointing into the same buffers at the same
   offsets apart from the low bits. Each field then takes Mesa's name
   (packet and field). An address Mesa's dump shows only as numbers, for
   example inside uniforms, would make the counts differ.
5. The submit uses no flags, no extensions and no performance monitor,
   which the Vali service refuses, and its positions are those of the dump's
   `@add_bin` and `@add_render`. The positions of the second run are those
   of the first, moved.
6. The job has exactly one store to memory, in a layout and a format the
   tables know, and each buffer has at most one role.

What the checks prove: every byte that depends on a GPU address is one of
the address fields, every address field is one Mesa's own dump names, and
loading the first recording with other addresses gives exactly what Mesa
makes for those addresses. They do not prove that the job draws a triangle.
Only a board can show that.

`record_test.py` breaks each rule of `find_addresses`, `check_moved`,
`compare_with_dump`, `check_same_buffers` and the reading of a recording on
made up recordings, and expects `record.py` to stop. The harness runs it as
`graphics-v3d-record-analysis`.

## The tables

`record.py` writes one C file for each GPU version into
`testing/target/v3dtest`. Its header names the Mesa version and commit,
whether the Mesa checkout had local changes, the configure options of the
build (from its `meson-log.txt`) and the command that made it. The
structures are documented in `testing/target/v3dtest/triangle_job.h`. For
each buffer the table holds its role (binning list, render list, tile
allocation, tile state, render target or other data), its size and its bytes
up to the last byte that is not zero. Then the address fields, the list
positions and tile ranges of the submit, the target's layout from the dump's
store packet, and the colours and corners the GLES program printed. The
tile state's length is the rest of its buffer, as Mesa's device layer for
Vali sends it.

Two runs on the same Mesa build write the same files. The recordings and
the logs stay in the work directory.

## Recording again

This needs the native Mesa build that BUILDING.md describes under "Mesa on
the host". From the repository root:

```sh
systemd-run --user --scope -q -p MemoryMax=2G -p MemorySwapMax=0 \
    python3 testing/v3drecord/record.py --mesa-build build/v3d-work/mesa-host \
    --work <scratch directory>
```

It prints each job: the buffers with their roles and sizes, every address
field with Mesa's name, the positions and the target layout. With
`--compare` the tables go into the work directory and are compared with the
checked-in ones. The graphics harness runs that as
`graphics-v3d-triangle-record` when it is configured with
`-DV3D_RECORD_MESA_BUILD=<build directory>`. After a change to Mesa, review
the printed jobs and the difference of the tables, and run the host tests of
the board test again.
