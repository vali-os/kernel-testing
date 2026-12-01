// Check the x86 boot terminal: the framebuffer goes through the shared
// translation in kernel/output/console.c, and the legacy text mode and the
// headless case stay as before. The production x86 output.c runs unchanged.
#include <arch/output.h>
#include <console.h>
#include <machine.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../../kernel/arch/x86/components/output.c"

static SystemMachine_t g_machine;

SystemMachine_t*
GetMachine(void)
{
    return &g_machine;
}

oserr_t
ReadDirectIo(
    _In_  DeviceIoType_t type,
    _In_  uintptr_t      address,
    _In_  size_t         width,
    _Out_ size_t*        valueOut)
{
    (void)type;
    (void)address;
    (void)width;
    *valueOut = 0x20;
    return OS_EOK;
}

oserr_t
WriteDirectIo(
    _In_ DeviceIoType_t type,
    _In_ uintptr_t      address,
    _In_ size_t         width,
    _In_ size_t         value)
{
    (void)type;
    (void)address;
    (void)width;
    (void)value;
    return OS_EOK;
}

int
main(void)
{
    struct VBootVideo* video = &g_machine.BootInformation.Video;

    // Headless: no framebuffer and no text mode.
    OutputInitialize();
    assert(VideoGetTerminal()->Info.Type == OSBOOTVIDEO_NONE && !VideoGetTerminal()->FrameBufferAddressPhysical);

    // Legacy text mode: the loader gives no framebuffer, but a pitch.
    video->Width = 80;
    video->Height = 25;
    video->Pitch = 160;
    OutputInitialize();
    assert(VideoGetTerminal()->Info.Type == OSBOOTVIDEO_TTY);
    assert(VideoGetTerminal()->Info.Width == 80 && VideoGetTerminal()->Info.Height == 25);
    assert(VideoGetTerminal()->Info.DepthBits == 16 && VideoGetTerminal()->Info.BytesPerScanline == 160);
    assert(VideoGetTerminal()->FrameBufferAddressPhysical == STD_VIDEO_MEMORY);

    // A framebuffer is described by the shared translation.
    *video = (struct VBootVideo) {
        .FrameBuffer = 0xfd000000ULL, .Width = 1024, .Height = 768, .Pitch = 4096,
        .BitsPerPixel = 32, .RedPosition = 16, .RedMask = 0xff, .GreenPosition = 8,
        .GreenMask = 0xff, .BluePosition = 0, .BlueMask = 0xff,
        .ReservedPosition = 24, .ReservedMask = 0xff
    };
    OutputInitialize();
    assert(VideoGetTerminal()->Info.Type == OSBOOTVIDEO_FRAMEBUFFER);
    assert(VideoGetTerminal()->FrameBufferAddressPhysical == 0xfd000000ULL);
    assert(VideoGetTerminal()->Info.BytesPerScanline == 4096 && VideoGetTerminal()->Info.DepthBits == 32);
    assert(VideoGetTerminal()->Info.Red.Position == 16 && VideoGetTerminal()->Info.Blue.Position == 0);
    puts("x86 boot terminal: framebuffer, text mode and headless: PASS");
    return 0;
}
