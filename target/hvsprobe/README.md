# hvsprobe: read-only board check of the display hardware

Stage 1 of [the display driver design](../../../docs/display-driver-design.md)
(mechanisms N1 and N2) and of [the BCM2712 IOMMU design](../../../docs/bcm2712-iommu-design.md)
(mechanism M1). The check reads registers of the display hardware as the
firmware left them and logs them. It writes no device register.

What it reads:

- **The scaler (HVS).** The scaler reads images from memory and builds the
  picture from them. What it shows is described by a display list: a list of
  words in the scaler's own memory, one entry per image (a "plane"), ended
  by an end word. Each of the scaler's three channels builds one picture
  from its own list. The check logs the scaler and each channel, walks the
  list of every running channel, and decodes each plane: its format, its
  size, its pitch (bytes per row) and the address it reads the image from.
- **The pixel valves that feed HDMI.** A pixel valve takes the picture of
  one channel and sends it out with the display's timing. The check logs
  their control registers and their timing. Pi 4: pixel valves 2 and 4.
  Pi 5 and CM5: pixel valves 0 and 1.
- **The IOMMU units of the BCM2712** (Pi 5 and CM5 only). An IOMMU unit
  translates the addresses a device uses into memory addresses. `iommu4`
  sits in front of the scaler, `iommu2` and `iommu5` serve other devices,
  and `iommuc` is a cache the three units share. The check logs every
  register Linux names (section 3.1 of the IOMMU design) and register 0 of
  the cache unit.

It then compares each plane with the boot framebuffer's mode (size, pitch,
bits per pixel), which the kernel tells every program. The kernel gives
programs no address of the boot framebuffer, so the probe logs the plane
addresses and does not compare them. The kernel writes the address at the
start of its own log, and the reader compares the two (see "Comparing the
plane address").

## How it is built and run

hvsprobe is a driver module. deviced starts one process for it and hands
it every node its manifest (`hvsprobe.yaml`) names. It is never part of a
normal image: `testing/sdtransfer_image.py --program hvsprobe` builds it
against a configured and built Raspberry Pi build directory and adds it to
the `modules` directory of a copy of that build's ramdisk.

The board trees ship the scaler and the pixel valves disabled, and deviced
publishes no disabled node. The overlays
`boot/rpi/firmware/overlays/vali-display-pi4.dts` and `vali-display-pi5.dts`
set them to `okay` and change nothing else. The build compiles both into
`overlays/` of the boot partition, but the normal `config.txt` loads
neither, so a normal image does not change. `--display-overlay` adds the
lines to the probe image's `config.txt`:

```text
[pi4]
dtoverlay=vali-display-pi4
[pi5]
dtoverlay=vali-display-pi5
[all]
```

Each board family has its own overlay. The Pi 5 board trees have no
`pixelvalve2` and `pixelvalve4` labels. `fdtoverlay` refuses an overlay
with a label the tree lacks, and the firmware is expected to do the same
(not checked on a board).

The IOMMU units are enabled in the Pi 5 board trees already. So a Pi 5
image without `--display-overlay` reads the IOMMU units as the stock tree
leaves them, and one with it also reads the scaler and the pixel valves.
Comparing the two shows whether enabling the scaler node changes what the
firmware does.

Build directories and images (`VALICC=/usr/local/valicc`):

```sh
cmake -S . -B build/hvsprobe-rpi4 -DVALI_ARCH=aarch64 -DVALI_PLATFORM=rpi \
    -DVALI_PLATFORM_VARIANT=4 -DCMAKE_BUILD_TYPE=Release -DVALI_ENABLE_SMP=ON \
    -DVALI_ENABLE_KERNEL_TRACE=ON
cmake -S . -B build/hvsprobe-rpi5 -DVALI_ARCH=aarch64 -DVALI_PLATFORM=rpi \
    -DVALI_PLATFORM_VARIANT=5 -DCMAKE_BUILD_TYPE=Release -DVALI_ENABLE_SMP=ON \
    -DVALI_ENABLE_KERNEL_TRACE=ON
make -C build/hvsprobe-rpi4 -j8
make -C build/hvsprobe-rpi4 rpi-image rpi-firmware-overlays install_prepare
make -C build/hvsprobe-rpi5 -j8
make -C build/hvsprobe-rpi5 rpi-image rpi-firmware-overlays install_prepare

python3 testing/sdtransfer_image.py --program hvsprobe --display-overlay \
    --build build/hvsprobe-rpi5 --output <directory>/cm5-hvsprobe-display.img
python3 testing/sdtransfer_image.py --program hvsprobe \
    --build build/hvsprobe-rpi5 --output <directory>/cm5-hvsprobe-stock.img
python3 testing/sdtransfer_image.py --program hvsprobe --display-overlay \
    --build build/hvsprobe-rpi4 --output <directory>/rpi4-hvsprobe-display.img
```

A Pi 4 image without `--display-overlay` gives the probe no node at all, so
it is not needed. Next to `<name>.img`, `<name>.logs/config.txt` holds the
`config.txt` the image boots with.

Write the image to an SD card, or to the eMMC of a Compute Module, and boot
with the serial console on GPIO 14 and 15. The probe's lines come a few
seconds after deviced starts. The closing line comes 10 seconds after the
last node arrived.

## What deviced does to each node before the probe reads it

The probe never asks deviced to prepare a node, so deviced switches on no
clock, power domain or reset for it. References are to `services/deviced`
on 2026-12-13.

| Step | What happens | Where |
| --- | --- | --- |
| Collect | A disabled node is skipped. The scaler, the pixel valves, the IOMMU units and the cache unit are not on the managed list, so each enabled one becomes a platform device. | `bus/platform/lifecycle/collect.c:54`, `:83`, `bus/platform/lifecycle/managed-nodes.c` |
| Interrupts | The node's interrupts are only described. The Pi 5 scaler's lines sit behind `disp_intr`, a Broadcom L2 controller that the board trees mark as disabled. deviced does not publish a node whose interrupt controller is disabled (log line `uses interrupt controller ..., which is disabled`). Until 2026-12-14 it published no platform device at all in that case, which is what the first CM5 run with the overlay showed. So the Pi 5 overlay enables `disp_intr` too. No driver binds to it and nothing is programmed. | `__ReadPlatformInterrupts` in `firmware/bindings/platform.c`, `FdtPhandleIsDisabled` in `firmware/tree/resources.c` |
| Dependency plan | The plan is read from the tree. The scaler names firmware clocks (Pi 4: clock 4, Pi 5: clocks 4 and 16). The pixel valves and the IOMMU nodes name none. | `bus/platform/lifecycle/collect.c:159` |
| Waiting | The scaler is published but not given to a driver until the firmware clock driver (rpi-firmware) has registered as the owner of those clocks. This only asks whether an owner exists. The serial log shows `Platform: hvs@... waits for clock clocks 4` and later `has every dependency owner, binding its driver`. | `bus/platform/lifecycle/bus.c:194`, `dependency/consumer/waiting.c` |
| DMA | The Pi 5 scaler has `iommus`, so its DMA description is refused with OS_ENOTSUPPORTED (log line `node ... is translated by an IOMMU`). deviced then records the device without a DMA route and publishes it. The probe uses no DMA. | `firmware/bindings/dma.c:351`, `core/dma.c:457`, `:470` |
| Bind | deviced starts the module and sends `register_device`. | `core/drivers.c:312`, `core/devices.c:200` |
| Resources | The probe asks for the node's register windows. deviced registers the ranges with the kernel and hands them over. No stage is needed for this. | `bus/platform/requests/device.c:94`, `:117`, `:306` |
| Map | The kernel maps the window into the probe as device memory (`MAPPING_DEVICE`). No register is touched. | `kernel/deviceio.c:364` |
| Release | When the module ends, deviced ends the preparation of a prepared device. The probe never prepared one, so nothing happens. | `bus/platform/requests/device.c:82`, `bus/platform/requests/prepare.c:123` |

The clock, power and reset steps run only on `OSIOCTLREQUEST_DEVICE_SET_STAGE`
(`bus/platform/requests/device.c:276`), which the probe never sends.

## What the probe reads

Every read goes through `HvsProbeWindowRead` (`common.c`), which checks
that all 4 bytes of the register lie in the node's window. The probe reads
only registers that Linux names. An offset whose meaning is unknown is
never read, because a read can change the state of some hardware.

| Block | Offsets read | Source |
| --- | --- | --- |
| IOMMU unit | 0x00 CTRL, 0x04 PT_PA_BASE, 0x08 HIT, 0x0C MISS, 0x10 STALL, 0x14 ADDR_CAP, 0x18 SHOOT_DOWN, 0x1C BYPASS_START, 0x20 BYPASS_END, 0x24 MISC, 0x30 ILLEGAL_ADR, 0x34 VIO_ADDR, 0x38 DEBUG_INFO. Not 0x28, 0x2C, 0x3C to 0x7C. | `bcm2712-iommu.c` of the Raspberry Pi tree (`rpi-6.12.y`) and of mainline, local copies, read twice. HIT, MISS, STALL and VIO_ADDR only in the Raspberry Pi tree, read once. |
| Cache unit | 0x00 (ENABLE bit 0, FLUSH bit 1, FLUSHING bit 2) | `bcm2712-iommu-cache.c`, both trees, local copies, read twice |
| Scaler, Pi 4 (generation 5) | 0x00 DISPCTRL, 0x08 DISPID, 0x20 to 0x28 DISPLIST0 to 2, 0x30 to 0x38 DISPLACT0 to 2, 0x40, 0x50, 0x60 DISPCTRL0 to 2, 0x48, 0x58, 0x68 DISPSTAT0 to 2, and the list memory | `vc4_regs.h` (offsets), read twice (Raspberry Pi tree and mainline). The registers are in Linux's register dump `vc4_hvs_regs` of `vc4_hvs.c`, local copies of both trees. |
| Scaler, Pi 5 (generation 6) | 0x00 SCALER6_VERSION, 0x04 SCALER6_CXM_SIZE, 0x20 SCALER6_CONTROL, and per channel CTRL0, LPTRS, STATUS and DL at the offsets of the C0 or D0 stepping, and the list memory | `vc4_regs.h`, read twice. In `vc6_hvs_regs` and `vc6_d_hvs_regs` of `vc4_hvs.c`, local copies. |
| Pixel valve | 0x00 PV_CONTROL, 0x04 PV_V_CONTROL, 0x0C PV_HORZA, 0x10 PV_HORZB, 0x14 PV_VERTA, 0x18 PV_VERTB, 0x24 PV_INTEN, 0x2C PV_STAT, 0x30 PV_HACT_ACT | Offsets and bits: `vc4_regs.h`, read twice. That Linux's register dump of a pixel valve (`crtc_regs` in `vc4_crtc.c`) reads them: read once, through a summarising fetch. |

The display list memory starts at offset 0x4000 of the scaler's window in
both generations (`SCALER5_DLIST_START`, read twice, and `vc4_hvs.c`, read
twice). Generation 5 has 0x4000 bytes of it (`SCALER_DLIST_SIZE`, read
twice). Generation 6 reports its size in words in `SCALER6_CXM_SIZE`, as
Linux uses it (`vc4_hvs.c`, read twice). The probe also cuts it to what the
node's window holds.

The walk follows Linux's own list dump (`vc4_hvs_debugfs_dlist` and
`vc6_hvs_debugfs_dlist`, local copies): it only walks a channel whose mode
is neither disabled nor end of frame, starts at `DISPLISTx` (generation 5)
or at the active list of `DISPx_DL` (generation 6), and reads one control
word per entry. Bit 31 of a control word marks the end, bits 29:24 give the
entry's length in words. The probe stops at an end word, at the end of the
list memory, at an entry of length 0, at an entry that runs past the list
memory, and after 16 entries. It reads only words inside the list memory
and inside each entry's length.

The layout of a plane entry comes from `vc4_plane_mode_set` and
`vc6_plane_mode_set` of `vc4_plane.c` (`rpi-6.12.y`), read once:

| Word | Generation 5 | Generation 6 |
| --- | --- | --- |
| 0 | control word 0: bit 31 end, 30 valid, 29:24 length, 21:20 layout, 15 unity (not scaled), 14:13 pixel order, 4:0 format | the same, but 22:20 layout |
| 1 | position 0: x in 13:0, y in 27:16 | position 0: x in 12:0, y in 28:16 |
| 2 | control word 2 (alpha) | control word 2 (alpha) |
| 3 | position 1 (size on screen), only when the unity bit is clear | the same |
| next | position 2: source width in 12:0, height in 28:16 | position 2: width minus 1 in 12:0, height minus 1 in 28:16 |
| next | position 3 (context the scaler uses) | the same |
| next | pointer (32-bit bus address) | bits 39:32 of the address in 7:0 |
| next | pointer context | bits 31:0 of the address |
| next | pitch in 15:0 | pitch in 16:0 |

The field positions are from `vc4_regs.h`, read twice. Both generations
keep the format in bits 4:0 (`SCALER5_CTL0_PIXEL_FORMAT_MASK` and
`SCALER6_CTL0_PIXEL_FORMAT_MASK`, both `VC4_MASK(4, 0)`). The 4-bit
`SCALER_CTL0_PIXEL_FORMAT_MASK` (bits 3:0) is generation 4, the BCM2835
to BCM2837, whose bit 4 is the unity bit. The probe decodes formats with
one color plane (0 to 7, and 16). The bits per pixel of each
come from the format's name in `enum hvs_pixel_format` (for example
`RGBA8888` is 32) and were not checked against a datasheet
**(not verified)**. Other formats are logged with their raw words only.

## The log lines

Every line starts with `hvsprobe: `. The kernel log shows them as
`[trace-...] hvsprobe: ...` lines. Values are hexadecimal where they start
with `0x`.

| Line | Meaning |
| --- | --- |
| `started, reads registers and writes none` | The module loaded. |
| `iommu4 at 0x1000005200: control 0x..., enable E, stats S, tlb clear T, stats clear C, tlb clearing L, bypass bit B, invalid entry check I, other bits 0x...` | `MMMU_CTRL` and its bits. `enable 1` means the unit translates. `other bits` are bits Linux does not name. |
| `iommu4 faults (flag/exception/interrupt/abort): write violation a/b/c/d, invalid entry ..., cap exceeded ...` | For each kind of fault: the sticky flag the unit sets on such a fault, then the exception, interrupt and abort enables. A flag of 1 means that fault happened since the flags were last cleared. |
| `iommu4 table base 0x... (page address 0x...), address cap 0x... (on C, end 0x...)` | The page number of the top-level table and the address it gives when the translated window starts at 0. The address cap: highest address in units of 256 MiB, and the end of the window it gives. |
| `iommu4 bypass start 0x... (on, invert), bypass end 0x... (on, value), misc 0x... (single table)` | The bypass range, in which addresses pass the unit unchanged, and `MMMU_MISC`. |
| `iommu4 default page 0x... (on, page address 0x...), violation address 0x..., shoot down 0x... (busy)` | The page refused accesses go to, `MMMU_VIO_ADDR`, and whether a TLB shoot down is running. |
| `iommu4 debug info 0x...: version, va width, pa width, big page width, super page width, bypass 4M, bypass` | `MMMU_DEBUG_INFO`, a read-only description of the unit. |
| `iommu4 counters: hits, misses, stalls` | The unit's counters. They only count when stats is on. |
| `iommuc at 0x1000005b00: control 0x..., enable, flush, flushing, other bits` | Register 0 of the cache unit. |
| `pixel valve at 0x...: control 0x... (enabled, clock select N, format), vcontrol 0x... (video, continuous, interlace), interrupts 0x..., status 0x...` | `PV_CONTROL` and `PV_V_CONTROL`. Linux treats a pixel valve as running when `enabled 1` and `video 1`. What a clock select value means differs from one pixel valve to the next. On the four HDMI pixel valves this check reads, Linux maps value 0 to the HDMI encoder (`vc4_crtc.c`). Images built before 2026-12-14 print `clock 0 dsi` there, a name that only fits the older BCM2835 pixel valves. |
| `pixel valve at 0x...: horizontal active A front F sync S back B, vertical active ..., hact_act N` | The display timing: active pixels and lines, front porch, sync and back porch, as the registers hold them. A pixel valve can count two pixels for each clock, and the horizontal values are then half the mode's. The firmware did so on the CM5 (960 for a 1920 wide mode, read on 2026-12-14). |
| `scaler hvs5 at 0x7e400000: control 0x... (enabled), id 0x..., list memory N words` | Pi 4 scaler: `DISPCTRL` (bit 31: the scaler runs), `DISPID`, size of the list memory. |
| `scaler hvs6 c0` or `hvs6 d0 at 0x107c580000: version 0x..., control 0x... (enabled), list memory N words` | Pi 5 scaler: the stepping from `SCALER6_VERSION`, `SCALER6_CONTROL`, `SCALER6_CXM_SIZE`. |
| `scaler channel N: control 0x... (enabled, WxH), status 0x... (mode M), list start S, active entry A` | Pi 4 channel: `DISPCTRLx` with the size, `DISPSTATx` with the mode (disabled, init, run, end of frame), `DISPLISTx` and `DISPLACTx`. |
| `scaler channel N: control 0x... (enabled, width field W, lines field L), status 0x... (mode M), active list S, list head H` | Pi 5 channel: `DISPx_CTRL0`, `DISPx_STATUS`, the active list of `DISPx_DL` and the head of `DISPx_LPTRS`. Whether the width and lines fields hold the size or the size minus one is **(not verified)**. |
| `channel N list not walked, the channel is not running` | Its mode is disabled or end of frame. |
| `boot framebuffer mode WxH, pitch P, B bits` | What the kernel tells programs about the boot framebuffer. |
| `channel N entry E at word I: L words, control 0x..., format F (name), order O, layout Y, unity U` | One decoded plane entry. Layout 0 is linear. |
| `channel N entry E: position X,Y, source WxH, pitch P, pointer 0x... (bits 31:30 A, bits 29:0 0x...)` | Pi 4 plane: where it is on the screen, the source size, the pitch in bytes, and the 32-bit bus address it reads from. Bits 31:30 select an alias of the VideoCore bus. The Pi loader clears them in the address it hands the kernel, so `bits 29:0` is the value to compare with the framebuffer's physical address. |
| `channel N entry E: position X,Y, source WxH, pitch P, pointer 0x..........` | Pi 5 plane: the same with the 40-bit address. |
| `channel N entry E at word I: ..., not decoded` / `too short to decode` / `valid bit clear` | An entry the probe could not decode, with the reason. |
| `channel N entry E words: ...` | The first 12 raw words of every entry, ` ...` when there are more. |
| `channel N list: K entries, <end> at word I` | Why the walk stopped: `ended by an end word` is the normal end. The other ends say `malformed` or `walk stopped`. |
| `channel N entry E matches the boot framebuffer mode (WxH, pitch P, B bits)` | The plane has the boot framebuffer's size, pitch and bits per pixel. |
| `channel N entry E differs from the boot framebuffer mode in size/pitch/depth: ...` | The first field that differs, and both values. |
| `no scaler answers at 0x... (first word 0x...), it is not read further` | Pi 5: the version is neither C0 (0x53) nor D0 (0x54). Pi 4: `DISPCTRL` and `DISPID` both read 0. Which value tells a present Pi 4 scaler from an empty address is **(not verified)**. |
| `the probe gets no boot framebuffer address, compare the plane pointers with the kernel's Video.FrameBuffer line at the start of the log` | Always written just before the closing line. See "Comparing the plane address". |
| `done, N nodes, U IOMMU units, C cache units, S scalers, V pixel valves, P planes, M planes match the boot framebuffer mode, F failures` | The closing line. A full Pi 5 run with the overlay: 7 nodes, 3 IOMMU units, 1 cache unit, 1 scaler, 2 pixel valves. Without the overlay: 4 nodes. A Pi 4 run: 3 nodes. |

Failures are error lines that start with `hvsprobe: ` and name the step
(reading the resources, mapping or unmapping a window, a window too small).

The same abort as on QEMU (`ARM64 crash: ESR=0x92000010` followed by
`hvsprobe.dll: Crashed in module hvsprobe.dll`) on a board means the block
the probe was reading did not answer, for example because its clock is
off. The probe process ends there. The nodes that arrive after it are not
read, and no closing line comes. The lines before the abort show which
node it was reading. The stock image (no overlay) reads only the IOMMU
units, so it still records them in that case.

## What to send back

The whole serial log of each run (the CM5 with and without the overlay,
and the Pi 4 with the overlay), from the firmware's first line to some
seconds after the closing line, and a note whether the screen showed the
log the whole time. The lines that matter most:

- the kernel's `Video.FrameBuffer` and `Video.Mode` lines,
- every `hvsprobe:` line,
- the `Platform: hvs@...` lines and any line with `translated by an IOMMU`,
- any `Crashed in module` or `Received signal` line.

## Comparing the plane address

The kernel writes what the loader told it about the boot framebuffer among
the first lines of its log, in a build with `VALI_ENABLE_KERNEL_TRACE=ON`:

```text
Video.FrameBuffer 0x3f800000
Video.Mode        1920x1080, 16 bits, pitch 3840
```

`Video.FrameBuffer` is the physical address the Pi loader got from the
firmware, with bits 31:30 cleared. Compare it with the `pointer` value of
each plane line:

- On the Pi 4, compare it with the `bits 29:0` value of the plane line.
- On the Pi 5, compare it with the whole pointer. An equal value means the
  scaler reads that memory address as it is. A different value is the case
  the IOMMU design asks about, so read it together with the `iommu4`
  lines (enabled or not, and the bypass range).

`Video.FrameBuffer 0x0` means the loader got no framebuffer, for example
because no screen was connected at power-on. Then the scaler has no boot
plane to compare, and the run should be repeated with a screen connected.

## QEMU

QEMU's `raspi4b` machine models no scaler and no pixel valve. QEMU 11.1.4
maps nothing at their addresses: its monitor answers "Cannot access memory"
at 0xfe400000 and 0xfe20a000, and a bare-metal read of 0xfe400000 on
`raspi4b` takes a data abort (checked on 2026-12-13). The probe can't learn
that before the read. So on QEMU the probe reads no register at all. It
crashes at its first register read, and that is the expected end of the
run:

```text
ARM64 crash: ESR=0x92000010 FAR=0x... PSTATE=... SP=...
hvsprobe.dll: Crashed in module hvsprobe.dll, at offset 0x... with reason 8
Received signal 8 (Invalid memory access (segmentation fault)). Terminating application
```

ESR 0x92000010 is a data abort from user space with the fault status of a
synchronous external abort: the bus refused the read.

`testing/hvsprobe_boot.py` checks this: the cores and services come up,
deviced binds the scaler node and starts the probe, the probe logs its
start line, then exactly this abort follows in `hvsprobe.dll`, and nothing
else crashes. The run proves that the image boots, that the binding works
and that a faulting probe is contained. It proves nothing about the
registers. The runner fails when the abort is missing, because then QEMU
models the block and the expectation needs a new look. The normal Pi 4
image boots unchanged (`testing/hvsprobe_boot.py --plain`).

The "no scaler answers" line is for a board whose scaler reads as silent.
QEMU never reaches it.

## Host test

```sh
python3 testing/hvsprobe_test.py --mutation-check
```

It runs the decoding and the list walk against register images in memory,
malformed lists included, checks that only the named offsets are read,
compiles every source for AArch64 with the Vali clang, and applies both
overlays to every bundled Pi 4 and Pi 5 board tree.

## What is missing

- **A compare of the plane address by the probe.** The kernel keeps the
  boot framebuffer address
  (`BootTerminal_t.FrameBufferAddressPhysical`, `kernel/output/console.c`)
  but gives programs only the mode (`BootVideoQuery`). The kernel logs the
  address (`__DumpVBoot` in `kernel/machine.c`), so the reader compares it
  by hand. See "Comparing the plane address".
- **Register reads on QEMU.** QEMU models none of these blocks, so only
  a board run reads them. See "QEMU" above.

## Facts not verified

- The bits per pixel of each scaler format (taken from the format names).
- Whether the generation 6 channel width and lines fields hold the size or
  the size minus one on stepping C0. On D0 they hold the size minus one
  (1919 and 1079 for 1920x1080, Compute Module 5, 2026-12-14).
- Which register value tells a present Pi 4 scaler from an empty address
  on every board. One Pi 4 read `DISPID` 0x64647276 (2026-12-14).
- How wide the value below the enable bit of ADDR_CAP, BYPASS_END and
  ILLEGAL_ADR is. The probe takes bits 30:0.
- That the firmware writes every kind of plane in the layout Linux
  writes. It does for the one plane each board shows at boot (Compute
  Module 5 and Pi 4, 2026-12-14): the decoded size, pitch, format and
  address all match the boot framebuffer. The probe logs the raw words of
  every entry so the reader can check.
- The meaning of the plane bits the probe does not decode: bits 19:18 of
  the control word and the fifth word on the Compute Module 5, bits 12:11
  of the control word and the third word on the Pi 4.
- That reading the registers above has no effect on the hardware. Linux
  reads each of them in its own register dumps.
