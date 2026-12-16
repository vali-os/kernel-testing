/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 *
 * Host test for the Qualcomm GENI I2C driver (modules/serial/i2c/qcom-geni),
 * linked with the real controller.c, engine.c, interrupt.c, service.c and
 * timing.c, and with the generated ctt_i2c client and server code, so every
 * transfer travels the contract's wire form. main.c only forwards to
 * controller.c and is not linked.
 *
 * No QEMU machine has a GENI engine, so the engine is a model, based on
 * Linux's i2c-qcom-geni.c and qcom-geni-se.c (the register layout, the
 * packing, the order of the events) and on what the laptop's engines read
 * in the loader (I2C firmware 0x304, FIFO on, 32 words of 32 bits):
 * - A 16 KiB register range. Every access must be 32 bits wide, aligned and
 *   inside it, and reads of the engine count from the first one.
 * - The primary sequencer runs one command at a time. A new command while
 *   one runs fails the test. A command checks that the driver set up the
 *   packing, the byte granularity, FIFO mode, the engine's line routing and
 *   the serial clock first.
 * - Bytes move one at a time on a "hardware" thread. A write takes bytes
 *   from the 32-word transmit FIFO, byte 0 of a word first, and stretches
 *   the clock while the FIFO is empty. A read packs bytes into words the
 *   same way and stretches the clock while the 32-word receive FIFO is full.
 *   A word written to a full transmit FIFO, or read from an empty receive
 *   FIFO, fails the test.
 * - Events latch in M_IRQ_STATUS in the engine's order: RX_FIFO_LAST before
 *   CMD_DONE, a NACK (GP_IRQ_1) before CMD_FAILURE and CMD_DONE. The
 *   watermark events latch again as long as their FIFO level holds. The line
 *   is high while an event is pending in M_IRQ_EN and SE_IRQ_EN routes the
 *   primary sequencer. The hardware thread calls the driver's fast handler
 *   while the line is high, and fails the test when the line stays high
 *   after it.
 * - A cancel or an abort stops the command with a STOP and leaves words in
 *   the receive FIFO, which the driver must empty before the next read.
 *   Either can be made to hang.
 * - One target device at address 0x15: the first two bytes of a write set
 *   its register pointer, later bytes are stored, and a read returns the
 *   bytes at the pointer. It can refuse its address, refuse a written byte
 *   or hold the clock low.
 * - The bus is written down as tokens: S (START), Sr (repeated START),
 *   A15w/A15r (address and direction), N (NACK), w<n> and r<n> (bytes),
 *   P (STOP).
 * deviced, the register mapping, the DeviceInterrupt calls, the event
 * descriptor, the shared memory calls, the log and the usched lock and
 * condition (backed by pthreads, so transfers really run at the same time)
 * are fakes.
 */

#ifdef NDEBUG
#undef NDEBUG
#endif

#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <ddk/devices/connections.h>
#include <ddk/devices/controller.h>
#include <ddk/devices/resources.h>
#include <ddk/interrupts/interrupt.h>
#include <ddk/utils.h>
#include <event.h>
#include <gracht/server.h>
#include <io.h>
#include <ioctl.h>
#include <ioset.h>
#include <os/convert/grants.h>
#include <os/shm.h>
#include <os/usched/cond.h>
#include <os/usched/job.h>
#include <os/usched/mutex.h>
#include <os/usched/usched.h>

#include <ctt_i2c_service_client.h>
#include <ctt_i2c_service_server.h>

#include "geni-i2c.h"
#include "registers.h"

#define DEVICE_ID     41U
#define RANGE_ID      7U
#define RANGE_BASE    0x88C000U
#define RANGE_LENGTH  0x4000U
#define EVENT_FD      77
#define AIO_HANDLE    5
#define EVENT_HANDLE  0x4242U
#define DEVICE_PATH   "\\_SB_.IC20"
#define TARGET        0x15U
#define FIFO_WORDS    32U
#define TARGET_MEMORY 8192U
#define CLIENT_BUFFER 8192U

// What the laptop's engines read in the loader.
#define FW_REVISION_I2C 0x00000304U
#define HW_PARAM_0      0x20202A68U
#define HW_PARAM_1      0x20204802U

// Values firmware might leave in the configuration registers. The driver
// must put them back when it stops.
#define FIRMWARE_M_IRQ_EN  0x0C000001U
#define FIRMWARE_S_IRQ_EN  0x00000004U
#define FIRMWARE_SE_IRQ_EN 0x0000000FU
#define FIRMWARE_CLK_CFG   0x00000021U
#define FIRMWARE_SCL       0x0050300AU

static int g_serverMarker;

// ---------------------------------------------------------------------------
// The log
// ---------------------------------------------------------------------------

#define MAX_LINES 256

static pthread_mutex_t g_logLock = PTHREAD_MUTEX_INITIALIZER;
static char            g_lines[MAX_LINES][512];
static int             g_lineLevels[MAX_LINES];
static int             g_lineCount;
static atomic_uint     g_sequence;
static unsigned int    g_announceSequence;

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format,
    ...)
{
    va_list arguments;

    if (level == OSSYSLOGLEVEL_TRACE) {
        return;
    }

    pthread_mutex_lock(&g_logLock);
    assert(g_lineCount < MAX_LINES);
    va_start(arguments, format);
    vsnprintf(g_lines[g_lineCount], sizeof(g_lines[0]), format, arguments);
    va_end(arguments);
    g_lineLevels[g_lineCount] = (int)level;
    if (strstr(g_lines[g_lineCount], "reading them now") != NULL && g_announceSequence == 0) {
        g_announceSequence = atomic_fetch_add(&g_sequence, 1) + 1;
    }
    printf("  log %d: %s\n", (int)level, g_lines[g_lineCount]);
    g_lineCount++;
    pthread_mutex_unlock(&g_logLock);
}

static int
__CountLines(
    _In_ int         level,
    _In_ const char* text)
{
    int count = 0;
    int i;

    pthread_mutex_lock(&g_logLock);
    for (i = 0; i < g_lineCount; i++) {
        if ((level < 0 || g_lineLevels[i] == level) && strstr(g_lines[i], text) != NULL) {
            count++;
        }
    }
    pthread_mutex_unlock(&g_logLock);
    return count;
}

// ---------------------------------------------------------------------------
// The engine model
// ---------------------------------------------------------------------------

enum Phase {
    PhaseIdle,
    PhaseAddress,
    PhaseData,
    PhaseReadFinish,
    PhaseNackEnd
};

struct Model {
    pthread_mutex_t Lock;
    uint32_t        Registers[RANGE_LENGTH / 4];

    // Identity.
    uint32_t FirmwareRevision;
    uint32_t InterfaceDisable;

    // Events.
    uint32_t MStatus;
    uint32_t SStatus;

    // FIFOs.
    uint32_t TxFifo[FIFO_WORDS];
    uint32_t TxCount;
    uint32_t TxWord;
    uint32_t TxWordBytes;
    uint32_t RxFifo[FIFO_WORDS];
    uint32_t RxCount;
    uint32_t RxWord;
    uint32_t RxWordBytes;
    int      RxLast;
    uint32_t RxLastValid;

    // The command.
    enum Phase Phase;
    uint32_t   Opcode;
    uint32_t   Address;
    int        StopStretch;
    uint32_t   Length;
    uint32_t   Done;
    uint32_t   GpLength;
    int        BusHeld;
    unsigned   Commands;
    unsigned   Cancels;
    unsigned   Aborts;

    // The target device.
    uint8_t  Memory[TARGET_MEMORY];
    uint32_t Pointer;
    uint32_t WriteIndex;
    int      Absent;
    int      NackAt;
    int      StretchAfter;
    int      CancelHangs;
    int      AbortHangs;

    // The bus.
    char Bus[4096];

    // Accesses.
    unsigned Reads;
    unsigned Writes;
    unsigned FirstReadSequence;
};

static struct Model g_model;

// What the bus hands over as the controller's CLKD, and the SCL timing the
// engine must then get.
enum ClkdAnswer {
    ClkdIc20,
    ClkdWithout400,
    ClkdBadRow,
    ClkdMissing,
    ClkdNoConnections,
    ClkdFails
};

static enum ClkdAnswer g_clkd = ClkdIc20;
static uint32_t        g_expectDivider = 2;
static uint32_t        g_expectHigh = 5;
static uint32_t        g_expectLow = 12;
static uint32_t        g_expectCycle = 24;

static void
__Bus(
    _In_ const char* token)
{
    size_t length = strlen(g_model.Bus);

    assert(length + strlen(token) + 2 < sizeof(g_model.Bus));
    if (length != 0) {
        strcat(g_model.Bus, " ");
    }
    strcat(g_model.Bus, token);
}

// Counts a data byte into the last token when it has the same kind.
static void
__BusByte(
    _In_ char kind)
{
    char*    last = strrchr(g_model.Bus, ' ');
    char     token[16];
    unsigned count;

    last = last != NULL ? last + 1 : g_model.Bus;
    if (last[0] == kind && sscanf(last + 1, "%u", &count) == 1) {
        *last = '\0';
        if (last != g_model.Bus) {
            last[-1] = '\0';
        }
        snprintf(token, sizeof(token), "%c%u", kind, count + 1);
    } else {
        snprintf(token, sizeof(token), "%c1", kind);
    }
    __Bus(token);
}

static void
__ResetModel(void)
{
    uint32_t i;

    pthread_mutex_lock(&g_model.Lock);
    memset((char*)&g_model + sizeof(pthread_mutex_t), 0, sizeof(g_model) - sizeof(pthread_mutex_t));
    g_model.FirmwareRevision = FW_REVISION_I2C;
    g_model.Registers[SE_HW_PARAM_0 / 4] = HW_PARAM_0;
    g_model.Registers[SE_HW_PARAM_1 / 4] = HW_PARAM_1;
    g_model.Registers[SE_GENI_M_IRQ_EN / 4] = FIRMWARE_M_IRQ_EN;
    g_model.Registers[SE_GENI_S_IRQ_EN / 4] = FIRMWARE_S_IRQ_EN;
    g_model.Registers[SE_IRQ_EN / 4] = FIRMWARE_SE_IRQ_EN;
    g_model.Registers[GENI_SER_M_CLK_CFG / 4] = FIRMWARE_CLK_CFG;
    g_model.Registers[SE_I2C_SCL_COUNTERS / 4] = FIRMWARE_SCL;
    g_model.Registers[SE_GENI_DMA_MODE_EN / 4] = GENI_DMA_MODE_EN;
    g_model.Registers[SE_GENI_CLK_SEL / 4] = 0x1;
    // A command of firmware ended before Vali, and its event is still there.
    g_model.MStatus = GENI_M_CMD_DONE;
    g_model.NackAt = -1;
    g_model.StretchAfter = -1;
    for (i = 0; i < TARGET_MEMORY; i++) {
        g_model.Memory[i] = (uint8_t)(i * 13U + 7U);
    }
    pthread_mutex_unlock(&g_model.Lock);
    pthread_mutex_lock(&g_logLock);
    g_lineCount = 0;
    g_announceSequence = 0;
    pthread_mutex_unlock(&g_logLock);
}

static uint32_t
__Reg(
    _In_ uint32_t offset)
{
    return g_model.Registers[offset / 4];
}

static int
__LineHigh(void)
{
    uint32_t route = __Reg(SE_IRQ_EN);
    int      high = 0;

    if ((route & GENI_SE_M_IRQ_EN) && (g_model.MStatus & __Reg(SE_GENI_M_IRQ_EN))) {
        high = 1;
    }
    if ((route & 0x8U) && (g_model.SStatus & __Reg(SE_GENI_S_IRQ_EN))) {
        high = 1;
    }
    return high;
}

// The watermark events latch while their level holds.
static void
__Watermarks(void)
{
    uint32_t tx = __Reg(SE_GENI_TX_WATERMARK_REG);
    uint32_t rx = __Reg(SE_GENI_RX_WATERMARK_REG);

    if (tx != 0 && g_model.TxCount <= tx) {
        g_model.MStatus |= GENI_M_TX_FIFO_WATERMARK;
    }
    if (rx != 0 && g_model.RxCount >= rx) {
        g_model.MStatus |= GENI_M_RX_FIFO_WATERMARK;
    }
}

static void
__StartCommand(
    _In_ uint32_t value)
{
    uint32_t parameters = value & GENI_M_PARAMS_MASK;

    // One command at a time, set up as Linux sets the engine up for FIFO
    // transfers.
    assert(g_model.Phase == PhaseIdle);
    assert(__Reg(SE_GENI_TX_PACKING_CFG0) == 0x7F8FEU && __Reg(SE_GENI_TX_PACKING_CFG1) == 0xFFEFEU);
    assert(__Reg(SE_GENI_RX_PACKING_CFG0) == 0x7F8FEU && __Reg(SE_GENI_RX_PACKING_CFG1) == 0xFFEFEU);
    assert(__Reg(SE_GENI_BYTE_GRAN) == 0);
    assert((__Reg(SE_GENI_DMA_MODE_EN) & GENI_DMA_MODE_EN) == 0);
    assert(__Reg(SE_GSI_EVENT_EN) == 0);
    assert(__Reg(SE_IRQ_EN) == GENI_SE_M_IRQ_EN);
    assert(__Reg(GENI_SER_M_CLK_CFG) == ((g_expectDivider << 4) | 1U));
    assert(__Reg(SE_I2C_SCL_COUNTERS) == ((g_expectHigh << 20) | (g_expectLow << 10) | g_expectCycle));
    assert(__Reg(SE_GENI_RX_WATERMARK_REG) >= 1 && __Reg(SE_GENI_RX_WATERMARK_REG) < FIFO_WORDS);
    assert((parameters & ~(GENI_I2C_STOP_STRETCH | (GENI_I2C_ADDRESS_MASK << GENI_I2C_ADDRESS_SHIFT))) == 0);

    g_model.Opcode = value >> GENI_M_OPCODE_SHIFT;
    assert(g_model.Opcode == GENI_I2C_WRITE || g_model.Opcode == GENI_I2C_READ);
    g_model.Address = (parameters >> GENI_I2C_ADDRESS_SHIFT) & GENI_I2C_ADDRESS_MASK;
    g_model.StopStretch = (parameters & GENI_I2C_STOP_STRETCH) != 0;
    g_model.Length = g_model.Opcode == GENI_I2C_READ ? __Reg(SE_I2C_RX_TRANS_LEN) : __Reg(SE_I2C_TX_TRANS_LEN);
    assert(g_model.Length != 0);
    // A read must start with an empty receive FIFO, or its first bytes
    // would be those of an earlier read.
    if (g_model.Opcode == GENI_I2C_READ) {
        assert(g_model.RxCount == 0);
    }
    g_model.Done = 0;
    g_model.GpLength = 0;
    g_model.TxWordBytes = 0;
    g_model.RxWordBytes = 0;
    g_model.RxLast = 0;
    g_model.WriteIndex = 0;
    g_model.Phase = PhaseAddress;
    g_model.Commands++;
}

static void
__Stop(
    _In_ uint32_t event)
{
    if (g_model.Phase != PhaseIdle || g_model.BusHeld) {
        __Bus("P");
    }
    g_model.Phase = PhaseIdle;
    g_model.BusHeld = 0;
    g_model.TxCount = 0;
    g_model.TxWordBytes = 0;
    g_model.MStatus |= event;
}

static uint32_t
__ModelRead(
    _In_ uint32_t offset)
{
    uint32_t value;
    uint32_t i;

    switch (offset) {
        case GENI_FW_REVISION_RO: return g_model.FirmwareRevision;
        case GENI_IF_DISABLE_RO: return g_model.InterfaceDisable;
        case SE_GENI_M_IRQ_STATUS: return g_model.MStatus;
        case SE_GENI_S_IRQ_STATUS: return g_model.SStatus;
        case SE_GENI_M_GP_LENGTH: return g_model.GpLength;
        case SE_GENI_TX_FIFO_STATUS: return g_model.TxCount;
        case SE_GENI_RX_FIFO_STATUS:
            value = g_model.RxCount;
            if (g_model.RxLast) {
                value |= (1U << 31) | (g_model.RxLastValid << 28);
            }
            return value;
        case SE_GENI_RX_FIFOn:
            assert(g_model.RxCount > 0);
            value = g_model.RxFifo[0];
            for (i = 1; i < g_model.RxCount; i++) {
                g_model.RxFifo[i - 1] = g_model.RxFifo[i];
            }
            g_model.RxCount--;
            if (g_model.RxCount == 0) {
                g_model.RxLast = 0;
            }
            return value;
        case SE_GENI_TX_FIFOn:
            assert(!"the transmit FIFO is write only");
            return 0;
        default:
            return g_model.Registers[offset / 4];
    }
}

static void
__ModelWrite(
    _In_ uint32_t offset,
    _In_ uint32_t value)
{
    switch (offset) {
        case GENI_FW_REVISION_RO:
        case GENI_IF_DISABLE_RO:
        case SE_HW_PARAM_0:
        case SE_HW_PARAM_1:
        case SE_GENI_RX_FIFO_STATUS:
        case SE_GENI_TX_FIFO_STATUS:
        case SE_GENI_M_GP_LENGTH:
        case SE_GENI_RX_FIFOn:
            assert(!"write to a read-only register");
            break;
        case SE_GENI_CLK_SEL:
            assert(!"the source clock level belongs to firmware");
            break;
        case SE_GENI_M_IRQ_CLEAR:
            // A watermark event is set again at once while its level holds.
            g_model.MStatus &= ~value;
            __Watermarks();
            break;
        case SE_GENI_S_IRQ_CLEAR:
            g_model.SStatus &= ~value;
            break;
        case SE_GENI_M_CMD0:
            g_model.Registers[offset / 4] = value;
            __StartCommand(value);
            break;
        case SE_GENI_M_CMD_CTRL_REG:
            if (value & GENI_M_CMD_CANCEL) {
                g_model.Cancels++;
                if (!g_model.CancelHangs) {
                    __Stop(GENI_M_CMD_CANCEL_DONE);
                }
            }
            if (value & GENI_M_CMD_ABORT) {
                g_model.Aborts++;
                if (!g_model.AbortHangs) {
                    __Stop(GENI_M_CMD_ABORT_DONE);
                }
            }
            break;
        case SE_GENI_TX_FIFOn:
            assert(g_model.TxCount < FIFO_WORDS);
            g_model.TxFifo[g_model.TxCount++] = value;
            break;
        default:
            g_model.Registers[offset / 4] = value;
            break;
    }
}

static void
__Access(
    _In_ size_t offset,
    _In_ size_t length)
{
    assert(length == GENI_REGISTER_SIZE);
    assert(offset % 4 == 0 && offset + 4 <= RANGE_LENGTH);
}

// Moves up to a few bytes, as the engine would in the time of one tick.
static void
__Step(void)
{
    char     token[16];
    uint32_t byte;
    int      i;

    __Watermarks();
    if (g_model.Phase == PhaseIdle) {
        return;
    }

    if (g_model.Phase == PhaseNackEnd) {
        __Stop(GENI_M_CMD_FAILURE | GENI_M_CMD_DONE);
        return;
    }

    if (g_model.Phase == PhaseReadFinish) {
        if (g_model.StopStretch) {
            g_model.Phase = PhaseIdle;
            g_model.BusHeld = 1;
            g_model.MStatus |= GENI_M_CMD_DONE;
        } else {
            __Stop(GENI_M_CMD_DONE);
        }
        return;
    }

    if (g_model.Phase == PhaseAddress) {
        __Bus(g_model.BusHeld ? "Sr" : "S");
        snprintf(token, sizeof(token), "A%02x%c", g_model.Address, g_model.Opcode == GENI_I2C_READ ? 'r' : 'w');
        __Bus(token);
        if (g_model.Absent || g_model.Address != TARGET) {
            __Bus("N");
            g_model.GpLength = 0;
            g_model.MStatus |= GENI_M_GP_IRQ_1;
            g_model.Phase = PhaseNackEnd;
            return;
        }
        g_model.Phase = PhaseData;
        return;
    }

    for (i = 0; i < 8; i++) {
        if (g_model.StretchAfter >= 0 && g_model.Done >= (uint32_t)g_model.StretchAfter) {
            // The target holds the clock low.
            return;
        }

        if (g_model.Opcode == GENI_I2C_WRITE) {
            if (g_model.TxWordBytes == 0) {
                if (g_model.TxCount == 0) {
                    break;
                }
                g_model.TxWord = g_model.TxFifo[0];
                memmove(&g_model.TxFifo[0], &g_model.TxFifo[1], (g_model.TxCount - 1) * sizeof(uint32_t));
                g_model.TxCount--;
                g_model.TxWordBytes = 4;
            }
            byte = g_model.TxWord & 0xFFU;
            g_model.TxWord >>= 8;
            g_model.TxWordBytes--;
            // The last word of a write holds only the bytes left.
            if (g_model.Done + 1 == g_model.Length) {
                g_model.TxWordBytes = 0;
            }
            __BusByte('w');
            if (g_model.NackAt >= 0 && g_model.Done == (uint32_t)g_model.NackAt) {
                __Bus("N");
                g_model.GpLength = g_model.Done + 1;
                g_model.MStatus |= GENI_M_GP_IRQ_1;
                g_model.Phase = PhaseNackEnd;
                return;
            }
            if (g_model.WriteIndex < 2) {
                g_model.Pointer = g_model.WriteIndex == 0 ? byte : (g_model.Pointer | (byte << 8));
            } else {
                g_model.Memory[g_model.Pointer++ % TARGET_MEMORY] = (uint8_t)byte;
            }
            g_model.WriteIndex++;
            g_model.Done++;
            if (g_model.Done == g_model.Length) {
                if (g_model.StopStretch) {
                    g_model.Phase = PhaseIdle;
                    g_model.BusHeld = 1;
                    g_model.MStatus |= GENI_M_CMD_DONE;
                } else {
                    __Stop(GENI_M_CMD_DONE);
                }
                break;
            }
        } else {
            if (g_model.RxCount == FIFO_WORDS) {
                break;
            }
            byte = g_model.Memory[g_model.Pointer++ % TARGET_MEMORY];
            __BusByte('r');
            g_model.RxWord |= byte << (g_model.RxWordBytes * 8U);
            g_model.RxWordBytes++;
            g_model.Done++;
            if (g_model.RxWordBytes == 4 || g_model.Done == g_model.Length) {
                g_model.RxFifo[g_model.RxCount++] = g_model.RxWord;
                if (g_model.Done == g_model.Length) {
                    g_model.RxLast = 1;
                    g_model.RxLastValid = g_model.RxWordBytes == 4 ? 0 : g_model.RxWordBytes;
                    g_model.MStatus |= GENI_M_RX_FIFO_LAST;
                    g_model.Phase = PhaseReadFinish;
                }
                g_model.RxWord = 0;
                g_model.RxWordBytes = 0;
            }
            if (g_model.Phase == PhaseReadFinish) {
                break;
            }
        }
    }
    __Watermarks();
}

// ---------------------------------------------------------------------------
// Register access, the interrupt and the hardware thread
// ---------------------------------------------------------------------------

static void
__Sleep(
    _In_ long microseconds)
{
    struct timespec delay = { .tv_sec = microseconds / 1000000L, .tv_nsec = (microseconds % 1000000L) * 1000L };

    nanosleep(&delay, NULL);
}

static DeviceIo_t*       g_range;
static int               g_mapped;
static pthread_mutex_t   g_irqLock = PTHREAD_MUTEX_INITIALIZER;
static InterruptHandler_t g_handler;
static DeviceIo_t*       g_handlerIo;
static uintptr_t         g_handlerMemory;
static int               g_irqReserved;
static int               g_irqEnabled;
static atomic_int        g_eventCounter;
static atomic_int        g_signaled;
static atomic_int        g_running = 1;
static unsigned          g_handlerCalls;

size_t
DeviceIoRead(
    _In_ DeviceIo_t* ioSpace,
    _In_ size_t      offset,
    _In_ size_t      length)
{
    uint32_t value;

    assert(ioSpace == g_range && g_mapped);
    __Access(offset, length);
    pthread_mutex_lock(&g_model.Lock);
    if (g_model.Reads == 0) {
        g_model.FirstReadSequence = atomic_fetch_add(&g_sequence, 1) + 1;
    }
    g_model.Reads++;
    value = __ModelRead((uint32_t)offset);
    pthread_mutex_unlock(&g_model.Lock);
    return value;
}

oserr_t
DeviceIoWrite(
    _In_ DeviceIo_t* ioSpace,
    _In_ size_t      offset,
    _In_ size_t      value,
    _In_ size_t      length)
{
    assert(ioSpace == g_range && g_mapped);
    __Access(offset, length);
    pthread_mutex_lock(&g_model.Lock);
    // Nothing is written before the engine has been read.
    assert(g_model.Reads != 0);
    g_model.Writes++;
    __ModelWrite((uint32_t)offset, (uint32_t)value);
    pthread_mutex_unlock(&g_model.Lock);
    return OS_EOK;
}

static size_t
__HandlerRead(
    _In_ DeviceIo_t* ioSpace,
    _In_ size_t      offset,
    _In_ size_t      length)
{
    assert(ioSpace == g_handlerIo);
    return DeviceIoRead(ioSpace, offset, length);
}

static oserr_t
__HandlerWrite(
    _In_ DeviceIo_t* ioSpace,
    _In_ size_t      offset,
    _In_ size_t      value,
    _In_ size_t      length)
{
    assert(ioSpace == g_handlerIo);
    return DeviceIoWrite(ioSpace, offset, value, length);
}

static oserr_t
__HandlerSignal(
    _In_ uuid_t handle)
{
    assert(handle == EVENT_HANDLE);
    atomic_fetch_add(&g_eventCounter, 1);
    atomic_store(&g_signaled, 1);
    return OS_EINCOMPLETE;
}

// ---------------------------------------------------------------------------
// The module's event loop
// ---------------------------------------------------------------------------
//
// One thread stands for the job of librt/libcrt/module.c that waits on the
// module's I/O set. It hands interrupt events to the driver (OnEvent) and it
// reads the answers of deviced to the module's gracht client. A call of the
// driver to deviced (DeviceSetStage, DeviceInterruptEnable and so on) is
// answered only when this thread gets to the answer, after every item queued
// before it. Before it answers, deviced asks the driver for its protocols
// (ctt_driver), as a request from deviced to the driver's endpoint that this
// thread serves. A driver that holds its lock while it
// waits for deviced therefore hangs here, as it did on the laptop.

enum ItemKind {
    ItemInterrupt,
    ItemDriverRequest,
    ItemAnswer
};

#define MAX_ITEMS 256

static pthread_mutex_t g_loopLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_loopChanged = PTHREAD_COND_INITIALIZER;
static enum ItemKind   g_items[MAX_ITEMS];
static unsigned        g_itemHead;
static unsigned        g_itemTail;
static unsigned        g_answersPosted;
static unsigned        g_answersDone;
static int             g_interruptLost;

static void
__Post(
    _In_ enum ItemKind kind)
{
    pthread_mutex_lock(&g_loopLock);
    assert(g_itemTail - g_itemHead < MAX_ITEMS);
    g_items[g_itemTail++ % MAX_ITEMS] = kind;
    pthread_cond_broadcast(&g_loopChanged);
    pthread_mutex_unlock(&g_loopLock);
}

// A call to deviced: the answer is queued behind everything the event loop
// has not handled yet, and the caller waits for it. Five seconds without the
// answer means the event loop is stuck, which fails the test.
static void
__AskDeviced(void)
{
    struct timespec deadline;
    unsigned        ticket;
    int             result = 0;

    __Post(ItemDriverRequest);
    pthread_mutex_lock(&g_loopLock);
    ticket = ++g_answersPosted;
    pthread_mutex_unlock(&g_loopLock);
    __Post(ItemAnswer);

    // g_loopChanged waits on the wall clock, the default of a condition.
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += 5;
    pthread_mutex_lock(&g_loopLock);
    while (g_answersDone < ticket && result == 0) {
        result = pthread_cond_timedwait(&g_loopChanged, &g_loopLock, &deadline);
    }
    pthread_mutex_unlock(&g_loopLock);
    assert(result == 0 && "the module's event loop never read deviced's answer");
}

static void*
__EventLoop(
    _In_ void* argument)
{
    enum ItemKind kind;

    (void)argument;
    for (;;) {
        pthread_mutex_lock(&g_loopLock);
        while (g_itemHead == g_itemTail && atomic_load(&g_running)) {
            pthread_cond_wait(&g_loopChanged, &g_loopLock);
        }
        if (g_itemHead == g_itemTail) {
            pthread_mutex_unlock(&g_loopLock);
            return NULL;
        }
        kind = g_items[g_itemHead++ % MAX_ITEMS];
        pthread_mutex_unlock(&g_loopLock);

        if (kind == ItemInterrupt) {
            (void)GeniControllersHandleEvent(EVENT_FD);
        } else if (kind == ItemDriverRequest) {
            (void)GeniControllerServes(DEVICE_ID);
        } else {
            pthread_mutex_lock(&g_loopLock);
            g_answersDone++;
            pthread_cond_broadcast(&g_loopChanged);
            pthread_mutex_unlock(&g_loopLock);
        }
    }
}

static void*
__Hardware(
    _In_ void* argument)
{
    InterruptFunctionTable_t functions = {
        .ReadIoSpace = __HandlerRead,
        .WriteIoSpace = __HandlerWrite,
        .EventSignal = __HandlerSignal
    };
    InterruptResourceTable_t resources;
    irqstatus_t              status;
    int                      high;

    (void)argument;
    while (atomic_load(&g_running)) {
        pthread_mutex_lock(&g_model.Lock);
        __Step();
        high = __LineHigh();
        pthread_mutex_unlock(&g_model.Lock);

        pthread_mutex_lock(&g_irqLock);
        // A lost interrupt: the line is high, but no handler runs.
        if (high && g_irqEnabled && !g_interruptLost) {
            memset(&resources, 0, sizeof(resources));
            resources.Handler = g_handler;
            resources.HandleResource = EVENT_HANDLE;
            resources.IoResources[0] = g_handlerIo;
            resources.MemoryResources[0].Address = g_handlerMemory;
            resources.MemoryResources[0].Length = 8;
            status = g_handler(&functions, &resources);
            g_handlerCalls++;
            assert(status == IRQSTATUS_HANDLED);
            pthread_mutex_lock(&g_model.Lock);
            // A level line that stays high after its handler would fire
            // without end.
            assert(!__LineHigh());
            pthread_mutex_unlock(&g_model.Lock);
        }
        pthread_mutex_unlock(&g_irqLock);

        // The module's event loop picks up the signaled descriptor.
        if (atomic_exchange(&g_signaled, 0)) {
            __Post(ItemInterrupt);
        }
        __Sleep(20);
    }
    return NULL;
}

// ---------------------------------------------------------------------------
// deviced, libddk and libc fakes
// ---------------------------------------------------------------------------

static unsigned g_controllerEnables;
static unsigned g_controllerDisables;
static unsigned g_stops;
static oserr_t  g_enableStatus = OS_EOK;
static atomic_int g_holdEnable;

// A job of usched is a thread here.
struct JobStart {
    usched_task_fn Entry;
    void*          Argument;
};

static void*
__JobThread(
    _In_ void* argument)
{
    struct JobStart start = *(struct JobStart*)argument;

    free(argument);
    start.Entry(start.Argument, NULL);
    return NULL;
}

uuid_t
usched_job_queue(
    _In_ usched_task_fn entry,
    _In_ void*          argument)
{
    struct JobStart* start = malloc(sizeof(*start));
    pthread_t        thread;

    assert(start != NULL);
    start->Entry = entry;
    start->Argument = argument;
    assert(pthread_create(&thread, NULL, __JobThread, start) == 0);
    assert(pthread_detach(thread) == 0);
    return 1;
}

oserr_t
DeviceIoAcquire(
    _InOut_ DeviceIo_t* ioSpace)
{
    assert(ioSpace->Id == RANGE_ID && !g_mapped);
    g_range = ioSpace;
    g_mapped = 1;
    return OS_EOK;
}

oserr_t
DeviceIoRelease(
    _InOut_ DeviceIo_t* ioSpace)
{
    assert(ioSpace == g_range && g_mapped);
    // The interrupt is gone before the range.
    assert(!g_irqReserved);
    g_mapped = 0;
    return OS_EOK;
}

oserr_t
DeviceSetStage(
    _In_ uuid_t           device,
    _In_ enum DeviceStage stage)
{
    assert(device == DEVICE_ID);
    __AskDeviced();
    // No DMA, so never DeviceStart.
    assert(stage != DeviceStart);
    if (stage == DeviceStop) {
        assert(!g_irqReserved);
        g_stops++;
    }
    return OS_EOK;
}

oserr_t
DeviceGetResources(
    _In_  uuid_t                  device,
    _Out_ struct DeviceResources* resources)
{
    assert(device == DEVICE_ID);
    __AskDeviced();
    memset(resources, 0, sizeof(*resources));
    resources->Count = 1;
    resources->Registers[0].Id = RANGE_ID;
    resources->Registers[0].Type = DeviceIoMemoryBased;
    resources->Registers[0].Access.Memory.PhysicalBase = RANGE_BASE;
    resources->Registers[0].Access.Memory.Length = RANGE_LENGTH;
    return OS_EOK;
}

// The CLKD of \\_SB.IC20 as the decision table of docs/acpi-input-design.md
// gives it: source 19200 kHz, rows for 100, 400 and 1000 kHz. Only the
// 400 kHz row is from the tables (divider 2, cycle 24, high 5, low 12). The
// other rows are made up so that a wrong pick shows.
oserr_t
DeviceConnectionsQuery(
    _In_  uuid_t                           device,
    _In_  uint32_t                         index,
    _Out_ struct DeviceConnectionsRequest* answer)
{
    static const struct DeviceI2cClock rows[3] = {
        { 19200, 100, 7, 26, 10, 12 },
        { 19200, 400, 2, 24, 5, 12 },
        { 19200, 1000, 1, 18, 2, 8 }
    };

    assert(device == DEVICE_ID && index == DEVICE_CONNECTIONS_DEVICE);
    __AskDeviced();
    if (g_clkd == ClkdNoConnections) {
        return OS_ENOTSUPPORTED;
    }
    if (g_clkd == ClkdFails) {
        return OS_ETIMEOUT;
    }
    memset(answer, 0, sizeof(*answer));
    answer->Version = DEVICE_CONNECTIONS_VERSION;
    answer->Index = index;
    answer->InterruptCount = 1;
    if (g_clkd == ClkdMissing) {
        return OS_EOK;
    }
    answer->Flags = DEVICE_CONNECTIONS_I2C_CLOCKS;
    answer->I2cClockCount = 3;
    memcpy(answer->I2cClocks, rows, sizeof(rows));
    if (g_clkd == ClkdWithout400) {
        answer->I2cClocks[1].BusKhz = 1000;
    }
    if (g_clkd == ClkdBadRow) {
        answer->I2cClocks[1].Divider = 0;
    }
    return OS_EOK;
}

oserr_t
DeviceControllerEnable(
    _In_ uuid_t   device,
    _In_ uint32_t kinds)
{
    assert(device == DEVICE_ID && kinds == DEVICE_CONTROLLER_I2C);
    __AskDeviced();
    g_controllerEnables++;
    return g_enableStatus;
}

oserr_t
DeviceControllerDisable(
    _In_ uuid_t   device,
    _In_ uint32_t kinds)
{
    assert(device == DEVICE_ID && kinds == DEVICE_CONTROLLER_I2C);
    __AskDeviced();
    g_controllerDisables++;
    return OS_EOK;
}

void
DeviceInterruptInitialize(
    _Out_ DeviceInterrupt_t* interrupt,
    _In_  Device_t*          device)
{
    assert(device->Id == DEVICE_ID);
    memset(interrupt, 0, sizeof(*interrupt));
    interrupt->DeviceId = device->Id;
}

oserr_t
DeviceInterruptSelectSource(
    _InOut_ DeviceInterrupt_t* interrupt,
    _In_    uint32_t           index)
{
    assert(index == 0);
    interrupt->SourceIndex = index;
    return OS_EOK;
}

oserr_t
DeviceInterruptAllocate(
    _InOut_ DeviceInterrupt_t* interrupt,
    _In_    uint32_t           min,
    _In_    uint32_t           optimal,
    _Out_   uint32_t*          countOut)
{
    assert(min == 1 && optimal == 1 && !g_irqReserved);
    __AskDeviced();
    interrupt->Count = 1;
    g_irqReserved = 1;
    *countOut = 1;
    return OS_EOK;
}

oserr_t
DeviceInterruptSetDescriptor(
    _InOut_ DeviceInterrupt_t* interrupt,
    _In_    uint32_t           index,
    _In_    int                descriptor)
{
    (void)interrupt;
    assert(g_irqReserved && index == 0 && descriptor == EVENT_FD);
    return OS_EOK;
}

oserr_t
DeviceInterruptSetHandler(
    _InOut_ DeviceInterrupt_t* interrupt,
    _In_    uint32_t           index,
    _In_    InterruptHandler_t handler)
{
    (void)interrupt;
    assert(g_irqReserved && index == 0);
    g_handler = handler;
    return OS_EOK;
}

oserr_t
DeviceInterruptAddIoResource(
    _InOut_ DeviceInterrupt_t* interrupt,
    _In_    uint32_t           index,
    _In_    DeviceIo_t*        ioSpace)
{
    (void)interrupt;
    assert(index == 0 && ioSpace == g_range);
    g_handlerIo = ioSpace;
    return OS_EOK;
}

oserr_t
DeviceInterruptAddMemoryResource(
    _InOut_ DeviceInterrupt_t* interrupt,
    _In_    uint32_t           index,
    _In_    uintptr_t          address,
    _In_    size_t             length,
    _In_    unsigned int       flags)
{
    (void)interrupt;
    assert(index == 0 && address != 0 && length == sizeof(GeniInterruptShared_t) && flags == 0);
    g_handlerMemory = address;
    return OS_EOK;
}

oserr_t
DeviceInterruptEnable(
    _InOut_ DeviceInterrupt_t* interrupt)
{
    (void)interrupt;
    assert(g_irqReserved && g_handler != NULL && g_handlerIo != NULL && g_handlerMemory != 0);
    // The bus may not answer at all for a while. The case lets it answer
    // after two calls of 2 s each. A driver that keeps its client waiting
    // for the answer is caught here.
    for (int waited = 0; atomic_load(&g_holdEnable); waited++) {
        assert(waited < 8000 && "a client waited for the bus without a time limit");
        __Sleep(1000);
    }
    pthread_mutex_lock(&g_model.Lock);
    // The engine's events must be off and cleared before delivery starts.
    assert(!__LineHigh());
    pthread_mutex_unlock(&g_model.Lock);
    pthread_mutex_lock(&g_irqLock);
    g_irqEnabled = 1;
    pthread_mutex_unlock(&g_irqLock);
    // The kernel delivers from here on, then the bus is asked to enable the
    // line.
    __AskDeviced();
    return OS_EOK;
}

oserr_t
DeviceInterruptDestroy(
    _InOut_ DeviceInterrupt_t* interrupt)
{
    // Waits for a running handler, as the kernel does, then the bus releases
    // the line.
    __AskDeviced();
    pthread_mutex_lock(&g_irqLock);
    g_irqEnabled = 0;
    g_irqReserved = 0;
    g_handler = NULL;
    g_handlerIo = NULL;
    g_handlerMemory = 0;
    pthread_mutex_unlock(&g_irqLock);
    interrupt->Count = 0;
    return OS_EOK;
}

int
eventd(
    _In_ unsigned int initialValue,
    _In_ unsigned int flags)
{
    assert(initialValue == 0 && flags == EVT_RESET_EVENT);
    atomic_store(&g_eventCounter, 0);
    return EVENT_FD;
}

int
GeniTestIoctl(
    _In_ int           iod,
    _In_ unsigned long request,
    ...)
{
    va_list arguments;
    int*    value;

    assert(iod == EVENT_FD);
    va_start(arguments, request);
    value = va_arg(arguments, int*);
    va_end(arguments);
    if (request == FIONREAD) {
        *value = atomic_load(&g_eventCounter);
    } else {
        assert(request == FIONBIO && *value == 1);
    }
    return 0;
}

int
GeniTestRead(
    _In_ int          fd,
    _In_ void*        buffer,
    _In_ unsigned int length)
{
    assert(fd == EVENT_FD && length == sizeof(unsigned int));
    *(unsigned int*)buffer = (unsigned int)atomic_exchange(&g_eventCounter, 0);
    return (int)length;
}

int
GeniTestClose(
    _In_ int fd)
{
    assert(fd == EVENT_FD);
    return 0;
}

int
ioset_ctrl(
    _In_ int                 setIod,
    _In_ int                 op,
    _In_ int                 iod,
    _In_ struct ioset_event* event)
{
    assert(setIod == AIO_HANDLE && iod == EVENT_FD && event->data.iod == EVENT_FD && event->events == IOSETSYN);
    (void)op;
    return 0;
}

gracht_server_t*
__crt_get_module_server(void)
{
    return (gracht_server_t*)&g_serverMarker;
}

gracht_handle_t
gracht_server_get_aio_handle(
    _In_ gracht_server_t* server)
{
    assert(server == (gracht_server_t*)&g_serverMarker);
    return AIO_HANDLE;
}

int
gracht_server_register_protocol(
    _In_ gracht_server_t*   server,
    _In_ gracht_protocol_t* protocol)
{
    assert(server == (gracht_server_t*)&g_serverMarker && protocol == &ctt_i2c_server_protocol);
    return 0;
}

void
spinlock_init(
    _In_ spinlock_t* lock)
{
    (void)lock;
}

void
spinlock_acquire(
    _In_ spinlock_t* lock)
{
    (void)lock;
}

void
spinlock_release(
    _In_ spinlock_t* lock)
{
    (void)lock;
}

// ---------------------------------------------------------------------------
// usched on pthreads
// ---------------------------------------------------------------------------

static pthread_mutex_t g_driverLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_conditions[64];
static void*           g_conditionOwners[64];
static int             g_conditionCount;

void
usched_mtx_init(
    _In_ struct usched_mtx* mutex,
    _In_ int                type)
{
    (void)mutex;
    assert(type == USCHED_MUTEX_PLAIN);
}

void
usched_mtx_lock(
    _In_ struct usched_mtx* mutex)
{
    (void)mutex;
    assert(pthread_mutex_lock(&g_driverLock) == 0);
}

void
usched_mtx_unlock(
    _In_ struct usched_mtx* mutex)
{
    (void)mutex;
    assert(pthread_mutex_unlock(&g_driverLock) == 0);
}

static pthread_cond_t*
__Condition(
    _In_ struct usched_cnd* condition)
{
    int i;

    for (i = 0; i < g_conditionCount; i++) {
        if (g_conditionOwners[i] == condition) {
            return &g_conditions[i];
        }
    }
    assert(!"unknown condition");
    return NULL;
}

void
usched_cnd_init(
    _In_ struct usched_cnd* condition)
{
    pthread_condattr_t attributes;
    int                i;

    // A freed controller's slot is taken again by the next one.
    for (i = 0; i < g_conditionCount; i++) {
        if (g_conditionOwners[i] == condition) {
            return;
        }
    }
    assert(g_conditionCount < 64);
    pthread_condattr_init(&attributes);
    pthread_condattr_setclock(&attributes, CLOCK_MONOTONIC);
    pthread_cond_init(&g_conditions[g_conditionCount], &attributes);
    g_conditionOwners[g_conditionCount++] = condition;
}

void
usched_cnd_wait(
    _In_ struct usched_cnd* condition,
    _In_ struct usched_mtx* mutex)
{
    (void)mutex;
    pthread_cond_wait(__Condition(condition), &g_driverLock);
}

int
usched_cnd_timedwait(
    _In_ struct usched_cnd*     condition,
    _In_ struct usched_mtx*     mutex,
    _In_ const struct timespec* until)
{
    int result;

    (void)mutex;
    result = pthread_cond_timedwait(__Condition(condition), &g_driverLock, until);
    if (result == ETIMEDOUT) {
        errno = ETIME;
        return -1;
    }
    assert(result == 0);
    return 0;
}

void
usched_cnd_notify_all(
    _In_ struct usched_cnd* condition)
{
    pthread_cond_broadcast(__Condition(condition));
}

void
usched_cnd_notify_one(
    _In_ struct usched_cnd* condition)
{
    pthread_cond_signal(__Condition(condition));
}

int
usched_deadline_after_us(
    _In_  uint64_t         microseconds,
    _Out_ struct timespec* until)
{
    struct timespec now;

    clock_gettime(CLOCK_MONOTONIC, &now);
    now.tv_sec += (time_t)(microseconds / 1000000U);
    now.tv_nsec += (long)(microseconds % 1000000U) * 1000L;
    if (now.tv_nsec >= 1000000000L) {
        now.tv_sec++;
        now.tv_nsec -= 1000000000L;
    }
    *until = now;
    return 0;
}

// ---------------------------------------------------------------------------
// Shared memory fakes: the client's buffer is per thread
// ---------------------------------------------------------------------------

static __thread uint8_t t_client[CLIENT_BUFFER];
static __thread int     t_mappings;

oserr_t
SHMAttachToken(
    _In_  const GrantToken_t* token,
    _Out_ OSHandle_t*         handleOut)
{
    assert(token->Options.ResourceType == GrantTokenResourceTypeSHM);
    memset(handleOut, 0, sizeof(*handleOut));
    handleOut->ID = 0x5150;
    return OS_EOK;
}

oserr_t
SHMMap(
    _In_ OSHandle_t*  handle,
    _In_ size_t       offset,
    _In_ size_t       length,
    _In_ unsigned int flags)
{
    assert(handle->ID == 0x5150 && offset + length <= CLIENT_BUFFER);
    assert(flags == (SHM_ACCESS_READ | SHM_ACCESS_WRITE));
    handle->Payload = &t_client[offset];
    t_mappings++;
    return OS_EOK;
}

void*
SHMBuffer(
    _In_ OSHandle_t* handle)
{
    assert(handle->Payload != NULL);
    return handle->Payload;
}

void
OSHandleDestroy(
    _In_ struct OSHandle* handle)
{
    assert(handle->ID == 0x5150 && handle->Payload != NULL);
    t_mappings--;
    memset(handle, 0, sizeof(*handle));
}

// ---------------------------------------------------------------------------
// The gracht client and server, per thread
// ---------------------------------------------------------------------------

static __thread char     t_request[GRACHT_DEFAULT_MESSAGE_SIZE];
static __thread uint32_t t_requestLength;
static __thread char     t_response[GRACHT_DEFAULT_MESSAGE_SIZE];
static __thread uint32_t t_responseLength;

int
gracht_client_get_buffer(
    _In_  gracht_client_t* client,
    _Out_ gracht_buffer_t* buffer)
{
    (void)client;
    memset(t_request, 0, sizeof(t_request));
    // A client's message, header included, is at most this long.
    *buffer = (gracht_buffer_t) { .data = t_request, .limit = sizeof(t_request) };
    return 0;
}

int
gracht_client_invoke(
    _In_ gracht_client_t*               client,
    _In_ struct gracht_message_context* context,
    _In_ gracht_buffer_t*               buffer)
{
    (void)client;
    (void)context;
    if (buffer->error) {
        return -1;
    }
    t_requestLength = buffer->index;
    return 0;
}

int
gracht_client_get_status_buffer(
    _In_ gracht_client_t*               client,
    _In_ struct gracht_message_context* context,
    _In_ gracht_buffer_t*               buffer)
{
    (void)client;
    (void)context;
    (void)buffer;
    assert(!"not used");
    return -1;
}

int
gracht_client_status_finalize(
    _In_ gracht_client_t*      client,
    _In_ struct gracht_buffer* buffer)
{
    (void)client;
    (void)buffer;
    assert(!"not used");
    return -1;
}

int
gracht_server_get_buffer(
    _In_  gracht_server_t* server,
    _Out_ gracht_buffer_t* buffer)
{
    (void)server;
    memset(t_response, 0, sizeof(t_response));
    *buffer = (gracht_buffer_t) { .data = t_response, .limit = sizeof(t_response) };
    return 0;
}

int
gracht_server_respond(
    _In_ struct gracht_message* message,
    _In_ gracht_buffer_t*       buffer)
{
    (void)message;
    assert(buffer->error == 0);
    t_responseLength = buffer->index;
    return 0;
}

// ---------------------------------------------------------------------------
// Calls
// ---------------------------------------------------------------------------

struct Answer {
    oserr_t             Result;
    enum ctt_i2c_status Status;
    uint32_t            Written;
    uint32_t            Read;
    double              Seconds;
};

static double
__Now(void)
{
    struct timespec now;

    clock_gettime(CLOCK_MONOTONIC, &now);
    return (double)now.tv_sec + (double)now.tv_nsec / 1e9;
}

// Encodes a call with the generated client, dispatches it through the
// generated server to the driver, and decodes the answer.
static struct Answer
__Call(
    _In_ uint16_t       address,
    _In_ const uint8_t* writeData,
    _In_ uint32_t       writeLength,
    _In_ uint32_t       readLength,
    _In_ uint32_t       bufferLength)
{
    struct gracht_message_context context;
    struct gracht_message         message = { .server = (gracht_server_t*)&g_serverMarker };
    struct sys_shm_transfer       wire = { 0 };
    SHMTransfer_t                 transfer = {
        .Token = {
            .Version = GRANT_TOKEN_VERSION,
            .ControlHandleID = 0x1234,
            .ExportGlobalHandleID = 0x1234,
            .Options = {
                .ResourceType = GrantTokenResourceTypeSHM,
                .Data.SHM.Length = CLIENT_BUFFER,
                .TargetGlobalHandleID = UUID_INVALID,
                .Scope = GrantTokenScopeRead | GrantTokenScopeWrite,
                .TargetType = GrantTokenTargetTypeAny
            }
        },
        .RangeMode = SHMTransferRangeSubrange,
        .RelativeOffset = 0,
        .RequestedLength = bufferLength
    };
    gracht_buffer_t buffer;
    struct Answer   answer;
    double          start;
    void (*dispatch)(struct gracht_message*, gracht_buffer_t*);

    if (bufferLength != 0) {
        assert(__ToSysSHMTransfer(&transfer, &wire) == OS_EOK);
    }
    memset(t_client, 0xEE, sizeof(t_client));
    assert(ctt_i2c_transfer(NULL, &context, DEVICE_ID, address, writeData, writeLength,
                            readLength, &wire) == 0);
    assert(t_requestLength <= GRACHT_DEFAULT_MESSAGE_SIZE);

    start = __Now();
    t_responseLength = 0;
    dispatch = ctt_i2c_server_protocol.functions[0].address;
    buffer = (gracht_buffer_t) { .data = t_request, .index = GRACHT_MESSAGE_HEADER_SIZE, .limit = t_requestLength };
    dispatch(&message, &buffer);
    answer.Seconds = __Now() - start;

    // The answer: the header, then result, status, written and read.
    assert(t_responseLength == GRACHT_MESSAGE_HEADER_SIZE + 16);
    buffer = (gracht_buffer_t) { .data = t_response, .index = GRACHT_MESSAGE_HEADER_SIZE, .limit = t_responseLength };
    answer.Result = deserialize_oserr_t(&buffer);
    answer.Status = (enum ctt_i2c_status)deserialize_int(&buffer);
    answer.Written = deserialize_uint32(&buffer);
    answer.Read = deserialize_uint32(&buffer);
    assert(buffer.error == 0);
    // Every mapping of the read buffer is gone when the answer is sent.
    assert(t_mappings == 0);
    return answer;
}

// The bytes the target returns from a register.
static void
__CheckRead(
    _In_ uint32_t pointer,
    _In_ uint32_t length)
{
    uint32_t i;

    for (i = 0; i < length; i++) {
        assert(t_client[i] == (uint8_t)(((pointer + i) % TARGET_MEMORY) * 13U + 7U));
    }
    // Nothing is written past the read.
    assert(t_client[length] == 0xEE);
}

static void
__Start(void)
{
    __ResetModel();
    g_controllerEnables = 0;
    g_controllerDisables = 0;
    g_stops = 0;
    GeniControllerRegister(DEVICE_ID, DEVICE_PATH);
}

static void
__Finish(void)
{
    assert(GeniControllerUnregister(DEVICE_ID) == OS_EOK);
    assert(!g_mapped && !g_irqReserved && g_stops == 1);
}

static const char*
__BusText(void)
{
    static char copy[sizeof(g_model.Bus)];

    pthread_mutex_lock(&g_model.Lock);
    strcpy(copy, g_model.Bus);
    g_model.Bus[0] = '\0';
    pthread_mutex_unlock(&g_model.Lock);
    return copy;
}

static void
__ExpectBus(
    _In_ const char* expected)
{
    const char* bus = __BusText();

    if (strcmp(bus, expected) != 0) {
        printf("  bus:      %s\n  expected: %s\n", bus, expected);
        assert(!"bus differs");
    }
}

// ---------------------------------------------------------------------------
// Cases
// ---------------------------------------------------------------------------

// A controller starts, and stops again, without one access to the engine.
static void
__TestStartReadsNothing(void)
{
    __Start();
    assert(g_mapped && g_irqReserved && !g_irqEnabled && g_controllerEnables == 1);
    assert(g_model.Reads == 0 && g_model.Writes == 0);
    assert(g_lineCount == 0);
    assert(GeniControllerServes(DEVICE_ID));
    __Finish();
    assert(g_controllerDisables == 1);
    assert(g_model.Reads == 0 && g_model.Writes == 0 && g_lineCount == 0);
    puts("Start and stop: no register access, no line, controller kind enabled and disabled");
}

// deviced refuses the controller kind: the start fails with one line.
static void
__TestEnableRefused(void)
{
    __ResetModel();
    g_enableStatus = OS_EINVALPARAMS;
    g_stops = 0;
    GeniControllerRegister(DEVICE_ID, DEVICE_PATH);
    g_enableStatus = OS_EOK;
    assert(!GeniControllerServes(DEVICE_ID) && !g_mapped && !g_irqReserved && g_stops == 1);
    assert(__CountLines(OSSYSLOGLEVEL_ERROR, "deviced did not accept the I2C controller") == 1);
    assert(GeniControllerUnregister(DEVICE_ID) == OS_ENOENT);
    assert(g_model.Reads == 0);
    puts("Controller kind refused: start fails with one line, nothing read");
}

// The first transfer: the line, the identity, then a register read as HID
// over I2C does it.
static void
__TestFirstTransfer(void)
{
    static const uint8_t reg[2] = { 0x01, 0x00 };
    struct Answer        answer;

    __Start();
    answer = __Call(TARGET, reg, 2, 30, 30);
    assert(answer.Result == OS_EOK && answer.Status == CTT_I2C_STATUS_SUCCESS);
    assert(answer.Written == 2 && answer.Read == 30);
    __CheckRead(0x0001, 30);
    __ExpectBus("S A15w w2 Sr A15r r30 P");

    // The line comes before the first read, and names the path and base.
    assert(g_announceSequence != 0 && g_announceSequence < g_model.FirstReadSequence);
    assert(__CountLines(OSSYSLOGLEVEL_DEBUG, "geni-i2c: \\_SB_.IC20 registers at 0x88c000, reading them now") == 1);
    assert(__CountLines(OSSYSLOGLEVEL_DEBUG,
           "geni-i2c: \\_SB_.IC20 I2C firmware 0x4, FIFO on, TX FIFO 32 words, RX FIFO 32 words, 400 kHz from CLKD")
           == 1);
    assert(g_lineCount == 2);

    // A second transfer reads no identity and logs nothing.
    answer = __Call(TARGET, reg, 2, 4, 4);
    assert(answer.Result == OS_EOK && answer.Status == CTT_I2C_STATUS_SUCCESS);
    __CheckRead(0x0001, 4);
    __ExpectBus("S A15w w2 Sr A15r r4 P");
    assert(g_lineCount == 2);
    assert(g_model.Cancels == 0 && g_model.Aborts == 0);
    __Finish();

    // The registers the driver changed are as firmware left them.
    assert(__Reg(SE_GENI_M_IRQ_EN) == FIRMWARE_M_IRQ_EN && __Reg(SE_GENI_S_IRQ_EN) == FIRMWARE_S_IRQ_EN);
    assert(__Reg(SE_IRQ_EN) == FIRMWARE_SE_IRQ_EN && __Reg(GENI_SER_M_CLK_CFG) == FIRMWARE_CLK_CFG);
    assert(__Reg(SE_I2C_SCL_COUNTERS) == FIRMWARE_SCL && __Reg(SE_GENI_DMA_MODE_EN) == GENI_DMA_MODE_EN);
    assert(__Reg(SE_GENI_TX_PACKING_CFG0) == 0 && __Reg(SE_GENI_RX_WATERMARK_REG) == 0);
    puts("First transfer: line before the first read, identity line, write then read with a repeated START, "
         "registers put back at stop");
}

// A plain read, a read longer than the FIFO and a write longer than it.
static void
__TestLongMessages(void)
{
    uint8_t       data[1024];
    struct Answer answer;
    uint32_t      i;

    __Start();
    data[0] = 0x00;
    data[1] = 0x02;
    answer = __Call(TARGET, data, 2, 0, 0);
    assert(answer.Result == OS_EOK && answer.Status == CTT_I2C_STATUS_SUCCESS && answer.Written == 2);
    __ExpectBus("S A15w w2 P");

    // A plain read goes on at the pointer.
    answer = __Call(TARGET, NULL, 0, 7, 7);
    assert(answer.Result == OS_EOK && answer.Status == CTT_I2C_STATUS_SUCCESS && answer.Read == 7);
    __CheckRead(0x0200, 7);
    __ExpectBus("S A15r r7 P");

    // 4096 bytes, 32 FIFO fills, as a HID report descriptor is read.
    data[0] = 0x10;
    data[1] = 0x00;
    answer = __Call(TARGET, data, 2, CTT_I2C_LIMIT_READ_BYTES, CTT_I2C_LIMIT_READ_BYTES);
    assert(answer.Result == OS_EOK && answer.Status == CTT_I2C_STATUS_SUCCESS);
    assert(answer.Read == CTT_I2C_LIMIT_READ_BYTES);
    __CheckRead(0x0010, CTT_I2C_LIMIT_READ_BYTES);
    __ExpectBus("S A15w w2 Sr A15r r4096 P");

    // An odd length leaves a partial last word.
    data[0] = 0x33;
    data[1] = 0x01;
    answer = __Call(TARGET, data, 2, 133, 200);
    assert(answer.Result == OS_EOK && answer.Read == 133);
    __CheckRead(0x0133, 133);
    __ExpectBus("S A15w w2 Sr A15r r133 P");

    // 1024 bytes written: the register, then 1022 data bytes.
    data[0] = 0x00;
    data[1] = 0x04;
    for (i = 2; i < sizeof(data); i++) {
        data[i] = (uint8_t)(0xA5U ^ i);
    }
    answer = __Call(TARGET, data, sizeof(data), 0, 0);
    assert(answer.Result == OS_EOK && answer.Status == CTT_I2C_STATUS_SUCCESS && answer.Written == 1024);
    __ExpectBus("S A15w w1024 P");
    for (i = 2; i < sizeof(data); i++) {
        assert(g_model.Memory[0x0400 + i - 2] == (uint8_t)(0xA5U ^ i));
    }
    assert(g_model.Cancels == 0 && g_model.Aborts == 0);
    __Finish();
    puts("Plain write, plain read, 4096-byte read, odd read, 1024-byte write");
}

// Refused calls never reach the bus.
static void
__TestRefusedCalls(void)
{
    static uint8_t data[GRACHT_DEFAULT_MESSAGE_SIZE];
    struct Answer  answer;

    __Start();
    assert(__Call(0x07, data, 2, 0, 0).Result == OS_EINVALPARAMS);
    assert(__Call(0x78, data, 2, 0, 0).Result == OS_EINVALPARAMS);
    assert(__Call(TARGET, NULL, 0, 0, 0).Result == OS_EINVALPARAMS);
    assert(__Call(TARGET, NULL, 0, CTT_I2C_LIMIT_READ_BYTES + 1, CLIENT_BUFFER).Result == OS_EINVALPARAMS);
    assert(__Call(TARGET, NULL, 0, 64, 32).Result == OS_EINVALPARAMS);
    // A write over the limit does not even fit one message.
    assert(ctt_i2c_transfer(NULL, &(struct gracht_message_context) { 0 }, DEVICE_ID, TARGET, data,
                            sizeof(data), 0, &(struct sys_shm_transfer) { 0 }) != 0);
    assert(__Call(TARGET, data, CTT_I2C_LIMIT_WRITE_BYTES + 1, 0, 0).Result == OS_EINVALPARAMS);
    answer = __Call(TARGET, data, CTT_I2C_LIMIT_WRITE_BYTES, 0, 0);
    assert(answer.Result == OS_EOK);
    (void)__BusText();
    assert(__Call(0x77, data, 2, 0, 0).Status == CTT_I2C_STATUS_ADDRESS_NACK);
    __Finish();
    assert(__Call(TARGET, data, 2, 0, 0).Result == OS_ENOENT);
    puts("Refused calls: bad address, no message, read over the limit, short buffer, unknown device");
}

// NACK on the address and on a written byte.
static void
__TestNack(void)
{
    static const uint8_t data[6] = { 0x00, 0x01, 1, 2, 3, 4 };
    struct Answer        answer;

    __Start();
    g_model.Absent = 1;
    answer = __Call(TARGET, data, 2, 30, 30);
    assert(answer.Result == OS_EOK && answer.Status == CTT_I2C_STATUS_ADDRESS_NACK);
    assert(answer.Written == 0 && answer.Read == 0);
    __ExpectBus("S A15w N P");
    // The engine is idle after a NACK on the address. Linux cancels nothing.
    assert(g_model.Cancels == 0);
    assert(__CountLines(OSSYSLOGLEVEL_DEBUG, "address 0x15: no answer to the address (NACK) (the first failed") == 1);

    g_model.Absent = 0;
    g_model.NackAt = 3;
    answer = __Call(TARGET, data, sizeof(data), 0, 0);
    assert(answer.Result == OS_EOK && answer.Status == CTT_I2C_STATUS_DATA_NACK);
    assert(answer.Written == 4);
    __ExpectBus("S A15w w4 N P");
    assert(g_model.Cancels == 1);
    // Only the first failure of a controller is logged.
    assert(__CountLines(-1, "first failed") == 1);

    // The refused write stored one byte at 0x0100, so the check reads 0x0200.
    g_model.NackAt = -1;
    answer = __Call(TARGET, (const uint8_t[]) { 0x00, 0x02 }, 2, 10, 10);
    assert(answer.Result == OS_EOK && answer.Status == CTT_I2C_STATUS_SUCCESS);
    __CheckRead(0x0200, 10);
    __Finish();
    puts("NACK on the address (no cancel) and on data (cancel), the next transfer works");
}

// A target that holds the clock: the time limit, the cancel, then the abort.
static void
__TestTimeouts(void)
{
    static const uint8_t reg[2] = { 0x20, 0x00 };
    struct Answer        answer;

    __Start();
    g_model.StretchAfter = 40;
    answer = __Call(TARGET, reg, 2, 100, 100);
    assert(answer.Result == OS_EOK && answer.Status == CTT_I2C_STATUS_TIMEOUT);
    assert(answer.Seconds >= 0.29 && answer.Seconds < 1.0);
    // The bytes that came before the clock stopped are in the buffer.
    assert(answer.Read == 40);
    __CheckRead(0x0020, 40);
    assert(g_model.Cancels == 1 && g_model.Aborts == 0);

    // The cancelled read left words in the FIFO. The next read starts clean.
    g_model.StretchAfter = -1;
    answer = __Call(TARGET, reg, 2, 64, 64);
    assert(answer.Result == OS_EOK && answer.Status == CTT_I2C_STATUS_SUCCESS);
    __CheckRead(0x0020, 64);

    // A cancel that never finishes: the abort follows a second later.
    g_model.StretchAfter = 0;
    g_model.CancelHangs = 1;
    answer = __Call(TARGET, reg, 2, 0, 0);
    assert(answer.Result == OS_EOK && answer.Status == CTT_I2C_STATUS_TIMEOUT);
    assert(answer.Seconds >= 1.29 && answer.Seconds < 2.0);
    assert(g_model.Cancels == 2 && g_model.Aborts == 1);
    assert(__CountLines(OSSYSLOGLEVEL_ERROR, "") == 0);

    // Neither finishes: the engine is refused from then on, with one line.
    g_model.AbortHangs = 1;
    answer = __Call(TARGET, reg, 2, 0, 0);
    assert(answer.Result == OS_EDEVFAULT);
    assert(answer.Seconds >= 2.29 && answer.Seconds < 3.0);
    assert(__CountLines(OSSYSLOGLEVEL_ERROR, "did not stop its command after a cancel and an abort") == 1);
    answer = __Call(TARGET, reg, 2, 0, 0);
    assert(answer.Result == OS_EDEVFAULT && answer.Seconds < 0.1);
    assert(__CountLines(OSSYSLOGLEVEL_ERROR, "") == 1);
    g_model.CancelHangs = 0;
    g_model.AbortHangs = 0;
    __Finish();
    puts("Timeouts: the limit, cancel, abort, and an engine that stops neither is refused once");
}

// Engines the driver can't use.
static void
__TestRefusedEngines(void)
{
    static const uint8_t reg[2] = { 0x01, 0x00 };
    struct Answer        answer;
    unsigned             reads;

    __Start();
    g_model.FirmwareRevision = 0x00000204U;
    answer = __Call(TARGET, reg, 2, 30, 30);
    assert(answer.Result == OS_ENOTSUPPORTED);
    assert(__CountLines(OSSYSLOGLEVEL_ERROR, "geni-i2c: \\_SB_.IC20 runs protocol 2, not I2C (3)") == 1);
    assert(g_model.Reads == 4 && g_model.Writes == 0 && !g_irqEnabled);
    reads = g_model.Reads;
    answer = __Call(TARGET, reg, 2, 30, 30);
    assert(answer.Result == OS_ENOTSUPPORTED && g_model.Reads == reads);
    assert(g_lineCount == 2);
    __ExpectBus("");
    __Finish();
    // Nothing was changed, so nothing is written at stop.
    assert(g_model.Writes == 0);

    __Start();
    g_model.InterfaceDisable = GENI_FIFO_IF_DISABLE;
    answer = __Call(TARGET, reg, 2, 30, 30);
    assert(answer.Result == OS_ENOTSUPPORTED);
    assert(__CountLines(OSSYSLOGLEVEL_ERROR, "has its FIFO interface off (GENI_IF_DISABLE_RO 0x1)") == 1);
    assert(g_model.Writes == 0);
    __Finish();

    __Start();
    g_model.Registers[SE_HW_PARAM_1 / 4] = 0x20014802U;
    answer = __Call(TARGET, reg, 2, 30, 30);
    assert(answer.Result == OS_ENOTSUPPORTED);
    assert(__CountLines(OSSYSLOGLEVEL_ERROR, "has FIFOs the driver can't use") == 1);
    __Finish();
    puts("Refused engines: other protocol, FIFO interface off, unusable FIFO, one line each");
}

static int
__CountText(
    _In_ const char* text,
    _In_ const char* part)
{
    int count = 0;

    for (text = strstr(text, part); text != NULL; text = strstr(text + 1, part)) {
        count++;
    }
    return count;
}

// The bus speed: the 400 kHz row of CLKD, Linux's row without one, and a
// failed connections request.
static void
__TestTiming(void)
{
    static const uint8_t reg[2] = { 0x01, 0x00 };
    enum ClkdAnswer      answers[4] = { ClkdWithout400, ClkdBadRow, ClkdMissing, ClkdNoConnections };
    int                  i;

    for (i = 0; i < 4; i++) {
        g_clkd = answers[i];
        g_expectLow = 11;
        g_expectCycle = 22;
        __Start();
        assert(__Call(TARGET, reg, 2, 4, 4).Result == OS_EOK);
        assert(__CountLines(OSSYSLOGLEVEL_DEBUG, "400 kHz from Linux's table") == 1);
        __Finish();
    }

    g_clkd = ClkdFails;
    __ResetModel();
    g_stops = 0;
    GeniControllerRegister(DEVICE_ID, DEVICE_PATH);
    assert(!GeniControllerServes(DEVICE_ID) && !g_mapped && g_stops == 1);
    assert(__CountLines(OSSYSLOGLEVEL_ERROR, "reading the bus speed failed") == 1);

    g_clkd = ClkdIc20;
    g_expectLow = 12;
    g_expectCycle = 24;
    puts("Bus speed: the 400 kHz row of CLKD, Linux's row without a usable one, a failed request fails the start");
}

// The engine's interrupt never reaches the driver (a wrong GSIV): the time
// limit, one line with the waiting events, then cancel and abort without
// their events, and the engine is refused.
static void
__TestLostInterrupt(void)
{
    static const uint8_t reg[2] = { 0x01, 0x00 };
    struct Answer        answer;

    __Start();
    g_interruptLost = 1;
    answer = __Call(TARGET, reg, 2, 4, 4);
    assert(answer.Result == OS_EDEVFAULT);
    assert(answer.Seconds >= 2.29 && answer.Seconds < 3.0);
    assert(__CountLines(OSSYSLOGLEVEL_ERROR, "no interrupt arrived although events wait (M_IRQ_STATUS 0x") == 1);
    assert(__CountLines(OSSYSLOGLEVEL_ERROR, "did not stop its command after a cancel and an abort") == 1);
    assert(__CountLines(OSSYSLOGLEVEL_ERROR, "") == 2);
    g_interruptLost = 0;
    __Finish();
    puts("Lost interrupt: one line with the waiting events, then the engine is refused, answered in time");
}

// The bus does not answer the interrupt setup of the first transfer: the
// client gets OS_ETIMEOUT after the limit, with one line, and the transfers
// go on once the bus has answered.
static void
__TestSlowInterruptSetup(void)
{
    static const uint8_t reg[2] = { 0x01, 0x00 };
    struct Answer        answer;
    int                  i;

    __Start();
    atomic_store(&g_holdEnable, 1);
    answer = __Call(TARGET, reg, 2, 4, 4);
    assert(answer.Result == OS_ETIMEOUT);
    assert(answer.Seconds >= 1.9 && answer.Seconds < 2.6);
    assert(__CountLines(OSSYSLOGLEVEL_ERROR, "the bus did not answer the interrupt setup within 2000 ms") == 1);
    answer = __Call(TARGET, reg, 2, 4, 4);
    assert(answer.Result == OS_ETIMEOUT);
    assert(__CountLines(OSSYSLOGLEVEL_ERROR, "") == 1);
    __ExpectBus("");

    atomic_store(&g_holdEnable, 0);
    for (i = 0; i < 50 && __CountLines(OSSYSLOGLEVEL_DEBUG, "the interrupt setup finished late") == 0; i++) {
        __Sleep(20000);
    }
    assert(__CountLines(OSSYSLOGLEVEL_DEBUG, "the interrupt setup finished late, transfers go on") == 1);
    answer = __Call(TARGET, reg, 2, 4, 4);
    assert(answer.Result == OS_EOK && answer.Status == CTT_I2C_STATUS_SUCCESS);
    __CheckRead(0x0001, 4);
    __Finish();
    puts("Slow interrupt setup: OS_ETIMEOUT with one line, transfers go on once the bus answers");
}

struct Caller {
    uint16_t      Register;
    uint32_t      Length;
    int           Rounds;
    struct Answer Answer;
};

static void*
__CallerThread(
    _In_ void* argument)
{
    struct Caller* caller = argument;
    uint8_t        reg[2] = { (uint8_t)caller->Register, (uint8_t)(caller->Register >> 8) };
    int            i;

    for (i = 0; i < caller->Rounds; i++) {
        caller->Answer = __Call(TARGET, reg, 2, caller->Length, caller->Length);
        assert(caller->Answer.Result == OS_EOK && caller->Answer.Status == CTT_I2C_STATUS_SUCCESS);
        __CheckRead(caller->Register, caller->Length);
    }
    return NULL;
}

// Two callers at once: each transaction keeps the bus from its START to its
// STOP, so each read starts at its own register.
static void
__TestTwoCallers(void)
{
    struct Caller first = { .Register = 0x0100, .Length = 200, .Rounds = 5 };
    struct Caller second = { .Register = 0x0800, .Length = 150, .Rounds = 5 };
    pthread_t     threads[2];
    const char*   bus;

    __Start();
    assert(pthread_create(&threads[0], NULL, __CallerThread, &first) == 0);
    assert(pthread_create(&threads[1], NULL, __CallerThread, &second) == 0);
    assert(pthread_join(threads[0], NULL) == 0);
    assert(pthread_join(threads[1], NULL) == 0);
    bus = __BusText();
    assert(g_model.Commands == 20);
    // Every transaction is whole, from its START to its STOP, never mixed.
    assert(__CountText(bus, "S A15w w2 Sr A15r r200 P") == 5);
    assert(__CountText(bus, "S A15w w2 Sr A15r r150 P") == 5);
    assert(__CountText(bus, "S ") == 10 && __CountText(bus, "Sr ") == 10 && __CountText(bus, "P") == 10);
    __Finish();
    puts("Two callers at once: ten whole transactions, each read at its own register");
}

struct Stopper {
    struct Answer Answer;
};

static void*
__StuckCaller(
    _In_ void* argument)
{
    struct Stopper*      stopper = argument;
    static const uint8_t reg[2] = { 0x00, 0x00 };

    stopper->Answer = __Call(TARGET, reg, 2, 10, 10);
    return NULL;
}

// Stop during a transfer: the transfer is stopped on the bus and answered,
// the interrupt goes, and the engine is left as found.
static void
__TestStopDuringTransfer(void)
{
    struct Stopper stopper;
    pthread_t      thread;
    double         start;

    __Start();
    g_model.StretchAfter = 3;
    assert(pthread_create(&thread, NULL, __StuckCaller, &stopper) == 0);
    __Sleep(80000);
    start = __Now();
    assert(GeniControllerUnregister(DEVICE_ID) == OS_EOK);
    assert(__Now() - start < 0.2);
    assert(pthread_join(thread, NULL) == 0);
    assert(stopper.Answer.Result == OS_ECANCELLED);
    assert(g_model.Cancels == 1 && g_model.Phase == PhaseIdle);
    assert(g_controllerDisables == 1 && g_stops == 1 && !g_mapped && !g_irqReserved);
    assert(__Reg(SE_GENI_M_IRQ_EN) == FIRMWARE_M_IRQ_EN && __Reg(SE_IRQ_EN) == FIRMWARE_SE_IRQ_EN);
    assert(__CountLines(OSSYSLOGLEVEL_ERROR, "") == 0 && __CountLines(OSSYSLOGLEVEL_WARNING, "") == 0);
    puts("Stop during a transfer: cancelled on the bus, answered, interrupt gone, registers put back");
}

int
main(void)
{
    pthread_t hardware;
    pthread_t loop;

    setvbuf(stdout, NULL, _IONBF, 0);
    pthread_mutex_init(&g_model.Lock, NULL);
    GeniControllersInitialize();
    assert(GeniServiceRegister() == OS_EOK);
    assert(pthread_create(&hardware, NULL, __Hardware, NULL) == 0);
    assert(pthread_create(&loop, NULL, __EventLoop, NULL) == 0);

    __TestStartReadsNothing();
    __TestEnableRefused();
    __TestFirstTransfer();
    __TestLongMessages();
    __TestRefusedCalls();
    __TestNack();
    __TestTimeouts();
    __TestRefusedEngines();
    __TestTiming();
    __TestLostInterrupt();
    __TestSlowInterruptSetup();
    __TestTwoCallers();
    __TestStopDuringTransfer();

    atomic_store(&g_running, 0);
    assert(pthread_join(hardware, NULL) == 0);
    __Post(ItemAnswer);
    assert(pthread_join(loop, NULL) == 0);
    assert(g_handlerCalls > 0);
    puts("Qualcomm GENI I2C driver: all cases passed");
    return 0;
}
