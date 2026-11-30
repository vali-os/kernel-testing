#include <arch/output.h>
#include <assert.h>
#include <stdio.h>
#include "../../kernel/arch/aarch64/common/private.h"
#include "../../kernel/arch/aarch64/common/device.h"

// Replace only the CPU yield/barrier instructions in this host build. The
// production polling, register offsets, publication and failure logic run
// unchanged against an array standing in for volatile PL011 registers.
#define __asm__
#define volatile(...)
#include "../../kernel/arch/aarch64/common/output.c"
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

#define REG(offset) g_registers[(offset) / ARM64_MMIO_REGISTER_SIZE]

// Settings the firmware left, and other settings a driver may leave.
#define BOOT_IBRD   26U
#define BOOT_FBRD   3U
#define BOOT_LCRH   0x70U
#define BOOT_CR     (ARM64_UART_ENABLE | ARM64_UART_TX_ENABLE | (1U << 9))
#define DRIVER_IBRD 13U
#define DRIVER_FBRD 1U
#define DRIVER_LCRH 0x60U

static void
__SetSettings(uint32_t ibrd, uint32_t fbrd, uint32_t lcrh, uint32_t cr)
{
    REG(ARM64_UART_INTEGER_BAUD) = ibrd;
    REG(ARM64_UART_FRACTIONAL_BAUD) = fbrd;
    REG(ARM64_UART_LINE_CONTROL) = lcrh;
    REG(ARM64_UART_CONTROL) = cr;
}

// Release and resume against the register model. The register array cannot
// change while the code polls it, so a FIFO that is not empty or a port that
// is busy can only show the limited wait.
static void
__TestHandover(void)
{
    paddr_t address = 0;
    size_t  length = 0;

    assert(SerialPortGetRegisters(&address, &length) == OS_EOK);
    assert(address == 0x9000000 && length == ARM64_UART_REGION_MINIMUM);

    // Off, and no settings were ever saved: nothing to write back.
    __SetSettings(0, 0, 0, 0);
    REG(ARM64_UART_INTERRUPT_MASK) = 0x7ff;
    assert(SerialPortResume() == OS_ENOENT);
    assert(REG(ARM64_UART_INTERRUPT_MASK) == 0 && REG(ARM64_UART_CONTROL) == 0);

    // The FIFO holds bytes, or the last byte is still on the wire.
    __SetSettings(BOOT_IBRD, BOOT_FBRD, BOOT_LCRH, BOOT_CR);
    REG(ARM64_UART_FLAGS) = 0;
    assert(SerialPortRelease() == OS_ETIMEOUT);
    REG(ARM64_UART_FLAGS) = ARM64_UART_TX_EMPTY | ARM64_UART_BUSY;
    assert(SerialPortRelease() == OS_ETIMEOUT);
    assert(g_uartSettings.State == __UART_SETTINGS_EMPTY);

    // Drained: the settings are saved and the port is left as it is.
    REG(ARM64_UART_FLAGS) = ARM64_UART_TX_EMPTY;
    assert(SerialPortRelease() == OS_EOK);
    assert(g_uartSettings.State == __UART_SETTINGS_SAVED);
    assert(REG(ARM64_UART_CONTROL) == BOOT_CR && REG(ARM64_UART_LINE_CONTROL) == BOOT_LCRH);

    // The driver left the port on with other settings. They are kept, and
    // only the interrupts are masked. A stall from before is forgotten.
    __SetSettings(DRIVER_IBRD, DRIVER_FBRD, DRIVER_LCRH, ARM64_UART_ENABLE | ARM64_UART_TX_ENABLE);
    REG(ARM64_UART_INTERRUPT_MASK) = 0x50;
    g_uartStalled = 1;
    assert(SerialPortResume() == OS_EOK);
    assert(REG(ARM64_UART_INTERRUPT_MASK) == 0 && !g_uartStalled);
    assert(REG(ARM64_UART_INTEGER_BAUD) == DRIVER_IBRD && REG(ARM64_UART_FRACTIONAL_BAUD) == DRIVER_FBRD);
    assert(REG(ARM64_UART_LINE_CONTROL) == DRIVER_LCRH);
    assert(REG(ARM64_UART_CONTROL) == (ARM64_UART_ENABLE | ARM64_UART_TX_ENABLE));

    // Enabled with the transmitter off, or off entirely: the saved settings
    // are written back and the transmitter is on.
    __SetSettings(DRIVER_IBRD, DRIVER_FBRD, DRIVER_LCRH, ARM64_UART_ENABLE);
    REG(ARM64_UART_INTERRUPT_MASK) = 0x50;
    g_uartStalled = 1;
    assert(SerialPortResume() == OS_EOK);
    assert(REG(ARM64_UART_INTERRUPT_MASK) == 0 && !g_uartStalled);
    assert(REG(ARM64_UART_INTEGER_BAUD) == BOOT_IBRD && REG(ARM64_UART_FRACTIONAL_BAUD) == BOOT_FBRD);
    assert(REG(ARM64_UART_LINE_CONTROL) == BOOT_LCRH && REG(ARM64_UART_CONTROL) == BOOT_CR);

    __SetSettings(DRIVER_IBRD, DRIVER_FBRD, DRIVER_LCRH, 0);
    assert(SerialPortResume() == OS_EOK);
    assert(REG(ARM64_UART_INTEGER_BAUD) == BOOT_IBRD && REG(ARM64_UART_LINE_CONTROL) == BOOT_LCRH);
    assert(REG(ARM64_UART_CONTROL) == BOOT_CR);

    // The saved control value had the transmitter off. It is turned on.
    REG(ARM64_UART_FLAGS) = ARM64_UART_TX_EMPTY;
    __SetSettings(BOOT_IBRD, BOOT_FBRD, BOOT_LCRH, ARM64_UART_ENABLE);
    assert(SerialPortRelease() == OS_EOK);
    REG(ARM64_UART_CONTROL) = 0;
    assert(SerialPortResume() == OS_EOK);
    assert(REG(ARM64_UART_CONTROL) == (ARM64_UART_ENABLE | ARM64_UART_TX_ENABLE));

    // The kernel prints on the resumed port.
    REG(ARM64_UART_FLAGS) = 0;
    SerialPutCharacter('C');
    assert(REG(ARM64_UART_DATA) == 'C');
    puts("PL011 release and resume: PASS");
}
int main(void)
{
    paddr_t address;
    size_t  length;

    // Nothing mapped: no registers, and nothing to release or resume.
    assert(SerialPortGetRegisters(&address, &length) == OS_ENOENT);
    assert(SerialPortRelease() == OS_ENOTSUPPORTED);
    assert(SerialPortResume() == OS_ENOTSUPPORTED);
    assert(SerialPortInitialize() == OS_ENOENT && !g_maps);
    g_arm64Platform.Uart = 0x9000000;
    g_arm64Platform.UartLength = ARM64_UART_REGION_MINIMUM;
    g_fail = 1;
    assert(SerialPortInitialize() == OS_EOOM);
    g_fail = 0;
    assert(SerialPortInitialize() == OS_EOK);
    assert(VideoGetTerminal()->AvailableOutputs & VIDEO_UART);
    SerialPutCharacter('A');
    assert(g_registers[0] == 'A');
    g_registers[ARM64_UART_FLAGS / 4] = ARM64_UART_TX_FULL;
    SerialPutCharacter('\n');
    assert(g_uartStalled && g_registers[0] == 'A');
    // Clearing TXFF after a failure must not make later log bytes pay another
    // polling delay or unexpectedly restart a console disabled for this boot.
    g_registers[ARM64_UART_FLAGS / 4] = 0;
    SerialPutCharacter('B');
    assert(g_registers[0] == 'A');
    puts("PL011 bounded polling: PASS");
    __TestHandover();
    return 0;
}
