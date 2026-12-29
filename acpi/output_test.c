#include <arch/console.h>
#include <console.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <arm64/memory.h>
#include <arm64/mmio.h>
#include <arm64/platform.h>

// Replace only the CPU yield/barrier instructions in this host build. The
// production polling, register offsets, publication and failure logic run
// unchanged against an array standing in for volatile PL011 registers.
#define __asm__
#define volatile(...)
#include "../../kernel/arch/aarch64/console/output.c"
#include "../../kernel/arch/aarch64/console/uart-pl011.c"
#include "../../kernel/arch/aarch64/console/uart-geni.c"
#undef volatile
#undef __asm__

struct Arm64Platform g_arm64Platform;
static uint32_t g_registers[ARM64_UART_REGION_MINIMUM / 4];
static unsigned int g_maps;
static int g_fail;
uintptr_t Arm64MapDevice(uint64_t physical, uint64_t length)
{
    assert(physical == 0x9000000 && length == ARM64_UART_REGION_MINIMUM);
    g_maps++;
    return g_fail ? 0 : (uintptr_t)g_registers;
}
// A 32 bit GOP mode as the UEFI loader passes it. Masks are shifted down to
// bit zero, and positions give where each channel starts.
static struct VBootVideo
__GopMode(
    unsigned int redPosition,
    unsigned int bluePosition)
{
    return (struct VBootVideo) {
        .FrameBuffer = 0x80000000ULL, .Width = 1280, .Height = 800, .Pitch = 5376,
        .BitsPerPixel = 32, .RedPosition = redPosition, .RedMask = 0xff,
        .GreenPosition = 8, .GreenMask = 0xff, .BluePosition = bluePosition, .BlueMask = 0xff,
        .ReservedPosition = 24, .ReservedMask = 0xff
    };
}

// The shared translation fills the AArch64 terminal, which syslogd reads
// through VideoQuery and maps through FrameBufferAddressPhysical.
static void
__CheckBootFramebuffer(void)
{
    struct VBootVideo       rgb = __GopMode(0, 16);
    struct VBootVideo       bgr = __GopMode(16, 0);
    struct VBootVideo       none = {0};
    OSBootVideoDescriptor_t query;
    BootTerminal_t          untouched;

    assert(ArchConsoleGetTerminal()->Info.Type == OSBOOTVIDEO_NONE);
    assert(VideoSetBootFramebuffer(&rgb, ArchConsoleGetTerminal()) == OS_EOK);
    assert(ArchConsoleGetTerminal()->FrameBufferAddressPhysical == 0x80000000ULL);
    assert(VideoQuery(&query) == OS_EOK);
    assert(query.Type == OSBOOTVIDEO_FRAMEBUFFER && query.Width == 1280 && query.Height == 800);
    assert(query.DepthBits == 32 && query.BytesPerScanline == 5376);
    assert(query.Red.Position == 0 && query.Red.Mask == 0xff);
    assert(query.Green.Position == 8 && query.Green.Mask == 0xff);
    assert(query.Blue.Position == 16 && query.Blue.Mask == 0xff);
    assert(query.Alpha.Position == 24 && query.Alpha.Mask == 0xff);

    // BGR order reaches syslogd unchanged, and the serial output stays on.
    assert(VideoSetBootFramebuffer(&bgr, ArchConsoleGetTerminal()) == OS_EOK);
    assert(VideoQuery(&query) == OS_EOK);
    assert(query.Red.Position == 16 && query.Blue.Position == 0 && query.Green.Position == 8);
    assert(ArchConsoleGetTerminal()->AvailableOutputs & VIDEO_UART);

    // Without a framebuffer the terminal is left as it is.
    memset(&untouched, 0xa5, sizeof(untouched));
    assert(VideoSetBootFramebuffer(&none, &untouched) == OS_ENOENT);
    for (size_t i = 0; i < sizeof(untouched); i++) {
        assert(((unsigned char*)&untouched)[i] == 0xa5);
    }
}

int main(void)
{
    assert(ArchConsoleSerialInitialize() == OS_ENOENT && !g_maps);
#if !defined(VALI_ARM64_GENI_CONSOLE)
    // Without the option there is no GENI backend: the UART is not mapped.
    g_arm64Platform.Uart = 0x894000;
    g_arm64Platform.UartKind = Arm64UartGeni;
    assert(ArchConsoleSerialInitialize() == OS_ENOTSUPPORTED && !g_maps && !g_uart);
    g_arm64Platform.UartKind = Arm64UartPl011;
#endif
    g_arm64Platform.Uart = 0x9000000;
    g_arm64Platform.UartLength = ARM64_UART_REGION_MINIMUM;
    g_fail = 1;
    assert(ArchConsoleSerialInitialize() == OS_EOOM);
    g_fail = 0;
    assert(ArchConsoleSerialInitialize() == OS_EOK);
    assert(ArchConsoleGetTerminal()->AvailableOutputs & VIDEO_UART);
    ArchConsoleSerialPutChar('A');
    assert(g_registers[0] == 'A');
    g_registers[ARM64_UART_FLAGS / 4] = ARM64_UART_TX_FULL;
    ArchConsoleSerialPutChar('\n');
    assert(g_consoleState == ConsoleStalled && g_registers[0] == 'A');
    // Clearing TXFF after a failure must not make later log bytes pay another
    // polling delay or unexpectedly restart a console disabled for this boot.
    g_registers[ARM64_UART_FLAGS / 4] = 0;
    ArchConsoleSerialPutChar('B');
    assert(g_registers[0] == 'A');
    __CheckBootFramebuffer();
    puts("PL011 bounded polling and boot framebuffer description: PASS");
    return 0;
}
