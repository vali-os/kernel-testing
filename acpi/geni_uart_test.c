// Check the early console on the Qualcomm GENI UART against a register model.
// There is no QEMU model of this UART. The production output.c and uart-geni.c
// run unchanged. Their "yield" and "dsb" instructions are replaced by calls to
// __ModelStep, which plays the hardware: it consumes commands and FIFO words,
// and reports a finished transfer. Register values are taken from the Linux
// GENI driver headers, written out here independently of the kernel code.
#include <arch/console.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <arm64/memory.h>
#include <arm64/mmio.h>
#include <arm64/platform.h>

#define MODEL_FW_REVISION   0x068U
#define MODEL_STATUS        0x040U
#define MODEL_DMA_MODE      0x258U
#define MODEL_TX_LENGTH     0x270U
#define MODEL_COMMAND       0x600U
#define MODEL_IRQ_STATUS    0x610U
#define MODEL_IRQ_CLEAR     0x618U
#define MODEL_TX_FIFO       0x700U
#define MODEL_FIFO_STATUS   0x800U
#define MODEL_DONE          (1U << 0)
#define MODEL_WATERMARK     (1U << 30)
#define MODEL_START_TX      (1U << 27)

static void __ModelStep(void);

#define __asm__ __ModelStep
#define volatile(...) ()
#include "../../kernel/arch/aarch64/console/output.c"
#include "../../kernel/arch/aarch64/console/uart-pl011.c"
#include "../../kernel/arch/aarch64/console/uart-geni.c"
#undef volatile
#undef __asm__

struct Arm64Platform g_arm64Platform;

static uint32_t     g_registers[0x1000 / 4];
static char         g_sent[64];
static unsigned int g_sentCount;
static unsigned int g_commands;
static unsigned int g_badWords;
static unsigned int g_maps;
static int          g_fifoStuck;
static int          g_noDone;
static int          g_wordPending;
static uint32_t     g_lastWord;

#define REG(offset) g_registers[(offset) / 4]

uintptr_t
Arm64MapDevice(
    uint64_t physical,
    uint64_t length)
{
    assert(physical == 0x894000 && length >= MODEL_FIFO_STATUS + 4);
    g_maps++;
    return (uintptr_t)g_registers;
}

// One step of the modelled engine. A write to the clear register clears those
// status bits. A command start is recorded with its transfer length, and a
// FIFO word with its contents. Once both are in, the character goes out and
// the transfer reports done, unless the test holds it back.
static void
__ModelStep(void)
{
    uint32_t word;

    if (REG(MODEL_IRQ_CLEAR)) {
        REG(MODEL_IRQ_STATUS) &= ~REG(MODEL_IRQ_CLEAR);
        REG(MODEL_IRQ_CLEAR) = 0;
    }
    if (REG(MODEL_COMMAND)) {
        assert(REG(MODEL_COMMAND) == MODEL_START_TX && REG(MODEL_TX_LENGTH) == 1);
        // A new command must not start while the old "done" is still set.
        assert(!(REG(MODEL_IRQ_STATUS) & MODEL_DONE));
        REG(MODEL_COMMAND) = 0;
        REG(MODEL_STATUS) |= 1;
        g_commands++;
    }
    if (REG(MODEL_TX_FIFO)) {
        word = REG(MODEL_TX_FIFO);
        assert(REG(MODEL_STATUS) & 1); // Data only after the command started.
        assert(!g_fifoStuck);           // Nothing written into a full FIFO.
        if ((word & 0xff) * 0x01010101U != word) {
            g_badWords++;
        }
        REG(MODEL_TX_FIFO) = 0;
        g_lastWord = word;
        g_wordPending = 1;
    }
    REG(MODEL_FIFO_STATUS) = g_fifoStuck ? 16 : (uint32_t)g_wordPending;
    if (g_wordPending && !g_noDone) {
        g_sent[g_sentCount++] = (char)(g_lastWord & 0xff);
        g_wordPending = 0;
        REG(MODEL_STATUS) &= ~1U;
        REG(MODEL_IRQ_STATUS) |= MODEL_DONE | MODEL_WATERMARK;
    }
}

static void
__Reset(void)
{
    memset(g_registers, 0, sizeof(g_registers));
    memset(g_sent, 0, sizeof(g_sent));
    g_sentCount = g_commands = g_badWords = 0;
    g_fifoStuck = g_noDone = g_wordPending = 0;
    g_lastWord = 0;
    REG(MODEL_FW_REVISION) = 2U << 8; // The engine runs the UART protocol.
    g_uart = NULL;
    g_uartOperations = NULL;
    g_consoleState = ConsoleUnavailable;
    g_terminal.AvailableOutputs = 0;
    g_arm64Platform.Uart = 0x894000;
    g_arm64Platform.UartLength = ARM64_GENI_REGION_MINIMUM;
    g_arm64Platform.UartKind = Arm64UartGeni;
}

static void
__Print(
    const char* text)
{
    while (*text) {
        ArchConsoleSerialPutChar(*text++);
    }
}

int
main(void)
{
    uint32_t snapshot[0x1000 / 4];

    // A string with a newline goes out as one transfer per character, with
    // the newline as "\r\n", every FIFO word holding its character in all
    // four bytes, and the status cleared after each transfer.
    __Reset();
    assert(ArchConsoleSerialInitialize() == OS_EOK && g_maps == 1);
    assert(ArchConsoleGetTerminal()->AvailableOutputs & VIDEO_UART);
    __Print("Hi\nV");
    assert(g_sentCount == 5 && g_commands == 5 && !g_badWords);
    assert(!memcmp(g_sent, "Hi\r\nV", 5));
    __ModelStep(); // Let the engine apply the last status clear.
    assert(!(REG(MODEL_IRQ_STATUS) & (MODEL_DONE | MODEL_WATERMARK)));
    assert(g_consoleState == ConsoleReady);

    // The engine must run the UART protocol, and must not be in DMA mode.
    __Reset();
    REG(MODEL_FW_REVISION) = 1U << 8;
    assert(ArchConsoleSerialInitialize() == OS_ENOTSUPPORTED && g_consoleState == ConsoleUnavailable);
    REG(MODEL_FW_REVISION) = 2U << 8;
    REG(MODEL_DMA_MODE) = 1;
    assert(ArchConsoleSerialInitialize() == OS_ENOTSUPPORTED);
    __Print("x");
    assert(!g_commands && !g_sentCount);

    // A command firmware left running is waited for. One that never ends
    // means no console.
    __Reset();
    REG(MODEL_STATUS) = 1;
    g_wordPending = 1;
    assert(ArchConsoleSerialInitialize() == OS_EOK && g_sentCount == 1);
    __Reset();
    REG(MODEL_STATUS) = 1;
    assert(ArchConsoleSerialInitialize() == OS_ETIMEOUT && g_consoleState == ConsoleUnavailable);

    // A FIFO that never drains: nothing is written, and the console stops.
    __Reset();
    assert(ArchConsoleSerialInitialize() == OS_EOK);
    g_fifoStuck = 1;
    REG(MODEL_FIFO_STATUS) = 16;
    __Print("A");
    assert(!g_commands && g_consoleState == ConsoleStalled);

    // A transfer that never reports done stops the console. After that no
    // register is written again.
    __Reset();
    assert(ArchConsoleSerialInitialize() == OS_EOK);
    g_noDone = 1;
    __Print("B");
    assert(g_commands == 1 && g_consoleState == ConsoleStalled);
    memcpy(snapshot, g_registers, sizeof(snapshot));
    __Print("CD\n");
    assert(!memcmp(snapshot, g_registers, sizeof(snapshot)) && g_commands == 1);
    puts("GENI UART console: transfers, newline, status clears, DMA/protocol refusal and stalls: PASS");
    return 0;
}
