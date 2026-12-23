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
 * linked with the real controller.c, engine.c, interrupt.c, main.c,
 * service.c and timing.c, and with the generated ctt_i2c client and server
 * and ctt_driver server code, so every transfer travels the contract's wire
 * form and the protocol request goes through main.c.
 *
 * No QEMU machine has a GENI engine, so the engine is a model, based on
 * Linux's i2c-qcom-geni.c and qcom-geni-se.c (the register layout, the
 * packing, the order of the events) and on what the laptop's engines read
 * in the loader (I2C firmware 0x304, FIFO on, 32 words of 32 bits):
 * - A 16 KiB register range. Every access must be 32 bits wide, aligned and
 *   below GENI_REGISTERS_END (the driver promises no access above it), and
 *   reads of the engine count from the first one.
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
 * - A monitor with an EDID at two more addresses: a write to 0x30 sets the
 *   segment, a write to 0x50 the offset, and a read from 0x50 returns the
 *   bytes. A STOP sets the segment back to 0. One of its addresses can stay
 *   unanswered, for reads and writes or for reads only.
 * - It can also report a protocol error, a lost arbitration or an overrun
 *   at one byte (the reason event first, CMD_FAILURE and CMD_DONE one tick
 *   later), end a read short with CMD_DONE alone, or NACK inside a read.
 * - The bus is written down as tokens: S (START), Sr (repeated START),
 *   A15w/A15r (address and direction), N (NACK), E (an error), w<n> and r<n>
 *   (bytes), P (STOP).
 * - A second controller, which is only started and stopped, has its own
 *   register range and event descriptor, so events go by descriptor.
 *
 * Where the model is easier than the hardware, or shares the driver's
 * guesses:
 * - The watermark events are set again on every tick while their level
 *   holds, which is how the driver reads them too. Whether the hardware
 *   latches them on the level or on the change is not known.
 * - SE_GENI_M_GP_LENGTH after a NACK on data counts the refused byte. That
 *   is a guess, and the case that checks written after a NACK pins it.
 * - The RFR watermark is only checked to be set to the FIFO depth. The model
 *   does not use it to stop the engine.
 * - The order of the reason event before CMD_FAILURE is chosen so that a
 *   driver which loses a reason taken with an earlier event fails. The
 *   hardware may set them together.
 * - Bytes move up to eight per tick of 20 us, far faster than 400 kHz, so
 *   time limits are reached only where a case holds the clock.
 *
 * The module's event loop is one thread. It hands interrupt events and
 * deviced's answers to the driver in order, and before every answer it
 * hands over an event of another descriptor, so a driver that holds its
 * lock while it waits for deviced hangs, as it did on the laptop. Jobs of
 * usched are threads.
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

#include <ddk/devices/acpi-evaluate.h>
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
#include <os/device.h>
#include <os/shm.h>
#include <os/usched/cond.h>
#include <os/usched/job.h>
#include <os/usched/mutex.h>
#include <os/usched/usched.h>

#include <ctt_driver_service_server.h>
#include <ctt_i2c_service_client.h>
#include <ctt_i2c_service_server.h>

#include "geni-i2c.h"
#include "registers.h"

#define DEVICE_ID     41U
#define RANGE_ID      7U
#define RANGE_BASE    0x88C000U
#define RANGE_LENGTH  0x4000U
#define EVENT_FD      77
#define EVENT_FD_2    78
#define OTHER_FD      99
#define DEVICE_ID_2   42U
#define RANGE_ID_2    8U
#define DEVICE_PATH_2 "\\_SB_.I2C1"
#define NO_FAILURE    0xFFFFFFFFU
#define AIO_HANDLE    5
#define EVENT_HANDLE  0x4242U
#define DEVICE_PATH   "\\_SB_.IC20"
#define TARGET        0x15U
// The two addresses of a monitor on the same bus.
#define EDID_SEGMENT  0x30U
#define EDID_DATA     0x50U
#define EDID_BYTES    1024U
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
    // With NackAt: only writes to this address are refused. 0 is any.
    uint32_t NackAddress;
    int      StretchAfter;
    int      Fault;
    int      FaultOpcode;
    uint32_t FaultAt;

    // The monitor.
    uint32_t Segment;
    uint32_t Offset;
    uint32_t AbsentAddress;
    int      AbsentForReads;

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

// A fault the engine reports at one data byte of one kind of command. The
// reason event (GP_IRQ_3, GP_IRQ_4 or CMD_OVERRUN) is set first, then
// CMD_FAILURE and CMD_DONE with a STOP one tick later, as for a NACK.
// FaultShortDone ends a read with CMD_DONE and no error before its last byte.
// FaultReadNack is a NACK in a read after data (GP_IRQ_1 with GP_LENGTH not
// 0), which only a broken target or engine gives.
enum ModelFault {
    FaultNone,
    FaultProtocol,
    FaultArbitration,
    FaultOverrun,
    FaultShortDone,
    FaultReadNack
};

// What deviced answers when the driver has it evaluate the controller's
// CLKD (OSIOCTLREQUEST_ACPI_EVALUATE), and so the SCL timing the engine must
// then get. Only ClkdIc20 gives the CLKD row. ClkdFails fails the start.
// Every other answer gives Linux's row.
enum ClkdAnswer {
    ClkdIc20,          // the rows of \_SB.IC20 and the row of zeroes
    ClkdWithout400,    // no 400 kHz row
    ClkdBadRow,        // a 400 kHz row with divider 0, which the engine can't take
    ClkdMissing,       // the device has no CLKD: OS_ENOENT
    ClkdRefused,       // deviced refuses the object or its result: OS_ENOTSUPPORTED
    ClkdNineRows,      // nine rows do not fit the request: OS_ENOTSUPPORTED
    ClkdMalformedRow,  // a 400 kHz row of eight integers
    ClkdRowAfterEnd,   // a good 400 kHz row after the row of zeroes
    ClkdWideValue,     // a 400 kHz row whose high count has bit 32 set
    ClkdAmlFails,      // the AML of CLKD fails: OS_EDEVFAULT
    ClkdTimeout,       // the AML thread did not answer in time: OS_ETIMEOUT
    ClkdBusy,          // another evaluation of the device runs: OS_EBUSY
    ClkdFails          // the request is not transported: OS_EPROTOCOL
};

static enum ClkdAnswer g_clkd = ClkdIc20;
static int             g_clkdEvaluations;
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
    g_model.Fault = FaultNone;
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
    assert(__Reg(SE_GENI_RX_RFR_WATERMARK_REG) == FIFO_WORDS);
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
    g_model.Segment = 0;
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
    // The driver promises nothing above GENI_REGISTERS_END, which is
    // stricter than the 16 KiB of the engine.
    assert(length == GENI_REGISTER_SIZE);
    assert(offset % 4 == 0 && offset + 4 <= GENI_REGISTERS_END);
}

static uint8_t
__EdidByte(
    _In_ uint32_t index)
{
    return (uint8_t)((index % EDID_BYTES) * 7U + (index % EDID_BYTES) / 256U + 3U);
}

// Tells whether a device answers the address of the running command.
static int
__AddressAnswers(void)
{
    if (g_model.Address == TARGET) {
        return !g_model.Absent;
    }
    if (g_model.Address != EDID_SEGMENT && g_model.Address != EDID_DATA) {
        return 0;
    }
    return g_model.Address != g_model.AbsentAddress ||
           (g_model.AbsentForReads && g_model.Opcode == GENI_I2C_WRITE);
}

// A written byte that the addressed device takes.
static void
__DeviceTakesByte(
    _In_ uint8_t byte)
{
    if (g_model.Address == EDID_SEGMENT) {
        g_model.Segment = byte;
    } else if (g_model.Address == EDID_DATA) {
        g_model.Offset = byte;
    } else if (g_model.WriteIndex < 2) {
        g_model.Pointer = g_model.WriteIndex == 0 ? byte : (g_model.Pointer | ((uint32_t)byte << 8));
    } else {
        g_model.Memory[g_model.Pointer++ % TARGET_MEMORY] = byte;
    }
    g_model.WriteIndex++;
}

static uint8_t
__DeviceGivesByte(void)
{
    if (g_model.Address == EDID_DATA) {
        return __EdidByte(g_model.Segment * 256U + g_model.Offset++);
    }
    return g_model.Memory[g_model.Pointer++ % TARGET_MEMORY];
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
        if (!__AddressAnswers()) {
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

        if (g_model.Fault != FaultNone && (uint32_t)g_model.FaultOpcode == g_model.Opcode &&
            g_model.Done == g_model.FaultAt) {
            if (g_model.Fault == FaultShortDone) {
                if (g_model.RxWordBytes != 0) {
                    g_model.RxFifo[g_model.RxCount++] = g_model.RxWord;
                    g_model.RxWord = 0;
                    g_model.RxWordBytes = 0;
                }
                __Stop(GENI_M_CMD_DONE);
                return;
            }
            __Bus("E");
            if (g_model.Fault == FaultReadNack) {
                g_model.GpLength = g_model.Done;
                g_model.MStatus |= GENI_M_GP_IRQ_1;
            } else {
                g_model.MStatus |= g_model.Fault == FaultProtocol ? GENI_M_GP_IRQ_3 :
                                   g_model.Fault == FaultArbitration ? GENI_M_GP_IRQ_4 : GENI_M_CMD_OVERRUN;
            }
            g_model.Phase = PhaseNackEnd;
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
            if (g_model.NackAt >= 0 && g_model.Done == (uint32_t)g_model.NackAt &&
                (g_model.NackAddress == 0 || g_model.NackAddress == g_model.Address)) {
                __Bus("N");
                g_model.GpLength = g_model.Done + 1;
                g_model.MStatus |= GENI_M_GP_IRQ_1;
                g_model.Phase = PhaseNackEnd;
                return;
            }
            __DeviceTakesByte((uint8_t)byte);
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
            byte = __DeviceGivesByte();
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
static int               g_enabledFd = -1;
static uint32_t          g_failWriteOffset = NO_FAILURE;
static unsigned          g_failedWrites;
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
    if (offset == g_failWriteOffset) {
        // A write the DDK refuses changes nothing.
        g_failedWrites++;
        pthread_mutex_unlock(&g_model.Lock);
        return OS_EINVALPARAMS;
    }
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
// before it. Before every answer this thread handles an event of another
// descriptor (OTHER_FD), as the event loop of a module with more than one
// controller does, and the driver takes its lock for it. A driver that holds
// its lock while it waits for deviced therefore hangs here, as it did on the
// laptop.

enum ItemKind {
    ItemInterrupt,
    ItemDriverRequest,
    ItemAnswer
};

#define MAX_ITEMS 256

static pthread_mutex_t g_loopLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_loopChanged = PTHREAD_COND_INITIALIZER;
static enum ItemKind   g_items[MAX_ITEMS];
static int             g_itemFds[MAX_ITEMS];
static unsigned        g_itemHead;
static unsigned        g_itemTail;
static unsigned        g_answersPosted;
static unsigned        g_answersDone;
static int             g_interruptLost;

static void
__PostEvent(
    _In_ enum ItemKind kind,
    _In_ int           descriptor)
{
    pthread_mutex_lock(&g_loopLock);
    assert(g_itemTail - g_itemHead < MAX_ITEMS);
    g_itemFds[g_itemTail % MAX_ITEMS] = descriptor;
    g_items[g_itemTail++ % MAX_ITEMS] = kind;
    pthread_cond_broadcast(&g_loopChanged);
    pthread_mutex_unlock(&g_loopLock);
}

static void
__Post(
    _In_ enum ItemKind kind)
{
    __PostEvent(kind, kind == ItemDriverRequest ? OTHER_FD : g_enabledFd);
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
    int           descriptor;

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
        descriptor = g_itemFds[g_itemHead % MAX_ITEMS];
        kind = g_items[g_itemHead++ % MAX_ITEMS];
        pthread_mutex_unlock(&g_loopLock);

        if (kind == ItemInterrupt) {
            (void)GeniControllersHandleEvent(descriptor);
        } else if (kind == ItemDriverRequest) {
            assert(GeniControllersHandleEvent(descriptor) == OS_ENOENT);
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

// The second controller is only started and stopped. It never gets a
// transfer, so its registers are never mapped for access by the model, and
// its interrupt is never turned on.
struct SecondDevice {
    int      Mapped;
    int      Reserved;
    unsigned Stops;
    unsigned Enables;
    unsigned Disables;
};

static struct SecondDevice g_second;
static DeviceIo_t*         g_secondRange;
static int                 g_fdOpen[2];
static atomic_int          g_holdResources;
static atomic_int          g_resourcesHeld;
static atomic_int          g_destroyInside;
static atomic_int          g_gateDestroy;
static atomic_int          g_startReturned;

// The resources of the first controller go only after its start has
// finished. A teardown that comes while the start still asks deviced would
// free what the start writes.
static void
__CheckTeardownAfterStart(void)
{
    assert(!atomic_load(&g_resourcesHeld) && "a teardown gave resources back while the start ran");
}
static atomic_int          g_enableInProgress;
static oserr_t             g_interruptEnableStatus = OS_EOK;
static atomic_int          g_interruptReleasing;

static int
__IsSecond(
    _In_ uuid_t device)
{
    assert(device == DEVICE_ID || device == DEVICE_ID_2);
    return device == DEVICE_ID_2;
}

oserr_t
DeviceIoAcquire(
    _InOut_ DeviceIo_t* ioSpace)
{
    if (ioSpace->Id == RANGE_ID_2) {
        assert(!g_second.Mapped);
        g_secondRange = ioSpace;
        g_second.Mapped = 1;
        return OS_EOK;
    }
    assert(ioSpace->Id == RANGE_ID && !g_mapped);
    g_range = ioSpace;
    g_mapped = 1;
    return OS_EOK;
}

oserr_t
DeviceIoRelease(
    _InOut_ DeviceIo_t* ioSpace)
{
    if (ioSpace->Id == RANGE_ID_2) {
        assert(ioSpace == g_secondRange && g_second.Mapped && !g_second.Reserved);
        g_second.Mapped = 0;
        return OS_EOK;
    }
    assert(ioSpace == g_range && g_mapped);
    __CheckTeardownAfterStart();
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
    int second = __IsSecond(device);

    __AskDeviced();
    // No DMA, so never DeviceStart.
    assert(stage != DeviceStart);
    if (stage == DeviceStop) {
        if (second) {
            assert(!g_second.Reserved);
            g_second.Stops++;
        } else {
            __CheckTeardownAfterStart();
            assert(!g_irqReserved);
            g_stops++;
        }
    }
    return OS_EOK;
}

oserr_t
DeviceGetResources(
    _In_  uuid_t                  device,
    _Out_ struct DeviceResources* resources)
{
    int second = __IsSecond(device);

    __AskDeviced();
    // deviced may take its time. A teardown that comes meanwhile must wait.
    if (!second && atomic_load(&g_holdResources)) {
        atomic_store(&g_resourcesHeld, 1);
        while (atomic_load(&g_holdResources)) {
            __Sleep(1000);
        }
        atomic_store(&g_resourcesHeld, 0);
    }
    memset(resources, 0, sizeof(*resources));
    resources->Count = 1;
    resources->Registers[0].Id = second ? RANGE_ID_2 : RANGE_ID;
    resources->Registers[0].Type = DeviceIoMemoryBased;
    resources->Registers[0].Access.Memory.PhysicalBase = second ? 0xB80000U : RANGE_BASE;
    resources->Registers[0].Access.Memory.Length = RANGE_LENGTH;
    return OS_EOK;
}

// Adds one CLKD row of seven integers: 0, then the six values.
static oserr_t
__AddClkdRow(
    _InOut_ DeviceAcpiCall_t* answer,
    _In_    const uint32_t*   values,
    _In_    uint32_t          count)
{
    oserr_t status;

    status = DeviceAcpiCallAddPackage(answer, count + 1);
    if (status != OS_EOK) {
        return status;
    }
    status = DeviceAcpiCallAddInteger(answer, 0);
    for (uint32_t i = 0; status == OS_EOK && i < count; i++) {
        status = DeviceAcpiCallAddInteger(answer, values[i]);
    }
    return status;
}

// The CLKD of \\_SB.IC20 as the decision table of docs/acpi-input-design.md
// gives it: source 19200 kHz, rows for 100, 400 and 1000 kHz, then the row
// of zeroes. Only the 400 kHz row is from the tables (divider 2, cycle 24,
// high 5, low 12). The other rows are made up so that a wrong pick shows.
// The answer is built with the builders of libddk, in the packed form
// deviced writes, and deviced refuses an answer that does not fit
// (OS_ENOTSUPPORTED). The evaluation must come before any register read.
static oserr_t
__AnswerClkd(
    _In_    uuid_t                            device,
    _InOut_ struct DeviceAcpiEvaluateRequest* request,
    _In_    size_t                            length)
{
    static const uint32_t rows[3][6] = {
        { 19200, 100, 7, 26, 10, 12 },
        { 19200, 400, 2, 24, 5, 12 },
        { 19200, 1000, 1, 18, 2, 8 }
    };
    static const uint32_t zeroes[6] = { 0 };
    DeviceAcpiCall_t      answer;
    uint32_t              row[7];
    uint32_t              count;
    oserr_t               status = OS_EOK;
    int                   second = __IsSecond(device);

    assert(length == sizeof(*request));
    assert(request->Version == DEVICE_ACPI_EVALUATE_VERSION && !memcmp(request->Name, "CLKD", 4));
    assert(request->Count == 0 && request->Length == 0);
    // The model is the engine of the first device. The second device starts
    // while the first may already run transfers.
    if (!second) {
        pthread_mutex_lock(&g_model.Lock);
        assert(g_model.Reads == 0 && g_model.Writes == 0);
        pthread_mutex_unlock(&g_model.Lock);
    }
    __AskDeviced();
    if (!second) {
        g_clkdEvaluations++;
    }

    switch (second ? ClkdIc20 : g_clkd) {
        case ClkdMissing:  return OS_ENOENT;
        case ClkdRefused:  return OS_ENOTSUPPORTED;
        case ClkdAmlFails: return OS_EDEVFAULT;
        case ClkdTimeout:  return OS_ETIMEOUT;
        case ClkdBusy:     return OS_EBUSY;
        case ClkdFails:    return OS_EPROTOCOL;
        default:           break;
    }

    assert(DeviceAcpiCallInitialize(&answer, "CLKD") == OS_EOK);
    count = second || g_clkd != ClkdNineRows ? 4 : 9;
    status = DeviceAcpiCallAddPackage(&answer, count);
    for (uint32_t i = 0; status == OS_EOK && i < count; i++) {
        if (i + 1 == count) {
            status = __AddClkdRow(&answer, zeroes, 6);
            break;
        }
        memcpy(row, rows[i % 3], sizeof(rows[0]));
        if (!second && g_clkd == ClkdWithout400 && row[1] == 400) {
            row[1] = 1000;
        }
        if (!second && g_clkd == ClkdBadRow && row[1] == 400) {
            row[2] = 0;
        }
        if (!second && g_clkd == ClkdRowAfterEnd && i == 1) {
            // The 400 kHz row comes after the row of zeroes.
            status = __AddClkdRow(&answer, zeroes, 6);
            if (status == OS_EOK) {
                status = __AddClkdRow(&answer, row, 6);
            }
            i++;
            continue;
        }
        if (!second && g_clkd == ClkdWideValue && i == 1) {
            // Cut to 32 bits, the row would read as a good 400 kHz row.
            status = DeviceAcpiCallAddPackage(&answer, 7);
            for (uint32_t j = 0; status == OS_EOK && j < 7; j++) {
                status = DeviceAcpiCallAddInteger(&answer, j == 0 ? 0 : j == 5 ? 0x100000005ULL : row[j - 1]);
            }
            continue;
        }
        // A row with one integer too many, after which the values would
        // still read as a good 400 kHz row.
        row[6] = 0;
        status = __AddClkdRow(&answer, row, !second && g_clkd == ClkdMalformedRow && i == 1 ? 7 : 6);
    }
    if (status == OS_EBUFFER) {
        return OS_ENOTSUPPORTED;
    }
    assert(status == OS_EOK && answer.OpenCount == 0);
    request->Count = answer.Request.Count;
    request->Length = answer.Request.Length;
    memcpy(request->Data, answer.Request.Data, answer.Request.Length);
    return OS_EOK;
}

oserr_t
OSDeviceIOCtl(
    _In_ uuid_t              deviceID,
    _In_ enum OSIOCtlRequest request,
    _In_ void*               buffer,
    _In_ size_t              length)
{
    assert(request == OSIOCTLREQUEST_ACPI_EVALUATE);
    return __AnswerClkd(deviceID, buffer, length);
}

oserr_t
DeviceControllerEnable(
    _In_ uuid_t   device,
    _In_ uint32_t kinds)
{
    int second = __IsSecond(device);

    assert(kinds == DEVICE_CONTROLLER_I2C);
    __AskDeviced();
    if (second) {
        g_second.Enables++;
        return OS_EOK;
    }
    g_controllerEnables++;
    return g_enableStatus;
}

oserr_t
DeviceControllerDisable(
    _In_ uuid_t   device,
    _In_ uint32_t kinds)
{
    int second = __IsSecond(device);

    assert(kinds == DEVICE_CONTROLLER_I2C);
    __AskDeviced();
    if (second) {
        assert(g_second.Disables < g_second.Enables);
        g_second.Disables++;
        return OS_EOK;
    }
    // The kind is let go only after it was taken.
    __CheckTeardownAfterStart();
    assert(g_controllerDisables < g_controllerEnables);
    g_controllerDisables++;
    return OS_EOK;
}

void
DeviceInterruptInitialize(
    _Out_ DeviceInterrupt_t* interrupt,
    _In_  Device_t*          device)
{
    (void)__IsSecond(device->Id);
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
    assert(min == 1 && optimal == 1);
    __AskDeviced();
    if (__IsSecond(interrupt->DeviceId)) {
        assert(!g_second.Reserved);
        g_second.Reserved = 1;
    } else {
        assert(!g_irqReserved);
        g_irqReserved = 1;
    }
    interrupt->Count = 1;
    *countOut = 1;
    return OS_EOK;
}

oserr_t
DeviceInterruptSetDescriptor(
    _InOut_ DeviceInterrupt_t* interrupt,
    _In_    uint32_t           index,
    _In_    int                descriptor)
{
    assert(!__IsSecond(interrupt->DeviceId));
    assert(g_irqReserved && index == 0 && (descriptor == EVENT_FD || descriptor == EVENT_FD_2));
    g_enabledFd = descriptor;
    atomic_store(&g_eventCounter, 0);
    return OS_EOK;
}

oserr_t
DeviceInterruptSetHandler(
    _InOut_ DeviceInterrupt_t* interrupt,
    _In_    uint32_t           index,
    _In_    InterruptHandler_t handler)
{
    assert(!__IsSecond(interrupt->DeviceId));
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
    assert(!__IsSecond(interrupt->DeviceId));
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
    assert(!__IsSecond(interrupt->DeviceId));
    assert(index == 0 && address != 0 && length == sizeof(GeniInterruptShared_t) && flags == 0);
    g_handlerMemory = address;
    return OS_EOK;
}

oserr_t
DeviceInterruptEnable(
    _InOut_ DeviceInterrupt_t* interrupt)
{
    assert(!__IsSecond(interrupt->DeviceId));
    assert(g_irqReserved && g_handler != NULL && g_handlerIo != NULL && g_handlerMemory != 0);
    // The bus may not answer at all for a while. The cases let it answer
    // after at most about 10 s. A driver that keeps its client waiting for
    // the answer is caught here.
    atomic_store(&g_enableInProgress, 1);
    for (int waited = 0; atomic_load(&g_holdEnable); waited++) {
        assert(waited < 20000 && "a client waited for the bus without a time limit");
        __Sleep(1000);
    }
    if (g_interruptEnableStatus != OS_EOK) {
        atomic_store(&g_enableInProgress, 0);
        return g_interruptEnableStatus;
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
    atomic_store(&g_enableInProgress, 0);
    return OS_EOK;
}

oserr_t
DeviceInterruptDestroy(
    _InOut_ DeviceInterrupt_t* interrupt)
{
    if (__IsSecond(interrupt->DeviceId)) {
        __AskDeviced();
        g_second.Reserved = 0;
        interrupt->Count = 0;
        return OS_EOK;
    }

    // Removing an interrupt that another job still turns on frees what that
    // job uses.
    assert(!atomic_load(&g_enableInProgress) && "the interrupt was removed while its setup ran");
    __CheckTeardownAfterStart();

    // One teardown of a controller at a time. When a case gates it, the
    // first teardown stays here until the start's job has returned, so a
    // second teardown of the same controller always meets it here, before
    // the first can free the record.
    assert(atomic_fetch_add(&g_destroyInside, 1) == 0 && "two teardowns of one controller at once");
    for (int waited = 0; atomic_load(&g_gateDestroy) && !atomic_load(&g_startReturned); waited++) {
        assert(waited < 20000 && "the start never returned");
        __Sleep(1000);
    }

    // An event of the interrupt comes while it is removed. The event work
    // must leave its descriptor alone from now on.
    atomic_store(&g_interruptReleasing, 1);
    if (g_enabledFd >= 0) {
        __PostEvent(ItemInterrupt, g_enabledFd);
    }

    // Waits for a running handler, as the kernel does, then the bus releases
    // the line.
    __AskDeviced();
    pthread_mutex_lock(&g_irqLock);
    g_irqEnabled = 0;
    g_irqReserved = 0;
    g_handler = NULL;
    g_handlerIo = NULL;
    g_handlerMemory = 0;
    g_enabledFd = -1;
    pthread_mutex_unlock(&g_irqLock);
    atomic_store(&g_interruptReleasing, 0);
    atomic_fetch_sub(&g_destroyInside, 1);
    interrupt->Count = 0;
    return OS_EOK;
}

// Event descriptors: the lowest of EVENT_FD and EVENT_FD_2 that is free.
// Only the descriptor of the turned-on interrupt gets signals.
int
eventd(
    _In_ unsigned int initialValue,
    _In_ unsigned int flags)
{
    assert(initialValue == 0 && flags == EVT_RESET_EVENT);
    if (!g_fdOpen[0]) {
        g_fdOpen[0] = 1;
        return EVENT_FD;
    }
    assert(!g_fdOpen[1]);
    g_fdOpen[1] = 1;
    return EVENT_FD_2;
}

static void
__CheckDescriptor(
    _In_ int descriptor)
{
    assert(descriptor == EVENT_FD || descriptor == EVENT_FD_2);
    assert(g_fdOpen[descriptor - EVENT_FD]);
}

int
GeniTestIoctl(
    _In_ int           iod,
    _In_ unsigned long request,
    ...)
{
    va_list arguments;
    int*    value;

    __CheckDescriptor(iod);
    assert(!(iod == g_enabledFd && atomic_load(&g_interruptReleasing)) && "event work while the interrupt goes");
    va_start(arguments, request);
    value = va_arg(arguments, int*);
    va_end(arguments);
    if (request == FIONREAD) {
        *value = iod == g_enabledFd ? atomic_load(&g_eventCounter) : 0;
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
    __CheckDescriptor(fd);
    assert(fd == g_enabledFd && length == sizeof(unsigned int));
    *(unsigned int*)buffer = (unsigned int)atomic_exchange(&g_eventCounter, 0);
    return (int)length;
}

int
GeniTestClose(
    _In_ int fd)
{
    __CheckDescriptor(fd);
    g_fdOpen[fd - EVENT_FD] = 0;
    return 0;
}

int
ioset_ctrl(
    _In_ int                 setIod,
    _In_ int                 op,
    _In_ int                 iod,
    _In_ struct ioset_event* event)
{
    assert(setIod == AIO_HANDLE && event->data.iod == iod && event->events == IOSETSYN);
    __CheckDescriptor(iod);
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

// The driver and the shared I2C library have one lock each. Each usched mutex
// gets a mutex of its own here, found by its address, so a transfer or a stop
// that takes them in the wrong order hangs, as it would on Vali.
#define MAX_MUTEXES 8

static pthread_mutex_t g_mutexes[MAX_MUTEXES];
static void*           g_mutexOwners[MAX_MUTEXES];
static int             g_mutexCount;
static __thread int    t_slowWakeups;
// A thread that marks its waits tells the cases that it waits on the
// driver's condition, for example a teardown that waits for the start.
static __thread int    t_markWaits;
static atomic_int      g_markedWait;
// A call on a thread of its own may point this at a flag of its own. The
// flag is set when the call first waits on the driver's condition.
static __thread atomic_int* t_seenWaiting;
static atomic_int      g_jobWoken;
static atomic_int      g_jobGo;
// A controller has two: its own and that of its record in the I2C library.
#define MAX_CONDITIONS 256

static pthread_cond_t  g_conditions[MAX_CONDITIONS];
static void*           g_conditionOwners[MAX_CONDITIONS];
static int             g_conditionCount;

void
usched_mtx_init(
    _In_ struct usched_mtx* mutex,
    _In_ int                type)
{
    assert(type == USCHED_MUTEX_PLAIN && g_mutexCount < MAX_MUTEXES);
    pthread_mutex_init(&g_mutexes[g_mutexCount], NULL);
    g_mutexOwners[g_mutexCount++] = mutex;
}

static pthread_mutex_t*
__Mutex(
    _In_ struct usched_mtx* mutex)
{
    int i;

    for (i = 0; i < g_mutexCount; i++) {
        if (g_mutexOwners[i] == mutex) {
            return &g_mutexes[i];
        }
    }
    assert(!"a mutex that was not initialized");
    return NULL;
}

void
usched_mtx_lock(
    _In_ struct usched_mtx* mutex)
{
    assert(pthread_mutex_lock(__Mutex(mutex)) == 0);
}

void
usched_mtx_unlock(
    _In_ struct usched_mtx* mutex)
{
    assert(pthread_mutex_unlock(__Mutex(mutex)) == 0);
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
    assert(g_conditionCount < MAX_CONDITIONS);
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
    if (t_markWaits) {
        atomic_store(&g_markedWait, 1);
    }
    if (t_seenWaiting != NULL) {
        atomic_store(t_seenWaiting, 1);
    }
    pthread_cond_wait(__Condition(condition), __Mutex(mutex));
}

int
usched_cnd_timedwait(
    _In_ struct usched_cnd*     condition,
    _In_ struct usched_mtx*     mutex,
    _In_ const struct timespec* until)
{
    int result;

    if (t_markWaits) {
        atomic_store(&g_markedWait, 1);
    }
    if (t_seenWaiting != NULL) {
        atomic_store(t_seenWaiting, 1);
    }
    result = pthread_cond_timedwait(__Condition(condition), __Mutex(mutex), until);
    if (result == ETIMEDOUT) {
        errno = ETIME;
        return -1;
    }
    assert(result == 0);

    // A job that is woken but runs only later, as usched may do: others take
    // the lock meanwhile. Wake-up number t_slowWakeups of such a job waits
    // until the case lets it go on.
    if (t_slowWakeups != 0 && --t_slowWakeups == 0) {
        pthread_mutex_unlock(__Mutex(mutex));
        atomic_store(&g_jobWoken, 1);
        while (!atomic_load(&g_jobGo)) {
            __Sleep(1000);
        }
        pthread_mutex_lock(__Mutex(mutex));
    }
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
// The credentials the kernel puts on the calls of this thread. All zero is a
// message without credentials.
static __thread struct gracht_security_context t_security;

// As Vali's gracht runtime: no context for a message without credentials.
const struct gracht_security_context*
gracht_server_get_security_context(
    _In_ const struct gracht_message* request)
{
    if (request == NULL || request->security.source == GRACHT_SECURITY_NONE ||
        request->security.principal == 0) {
        return NULL;
    }
    return &request->security;
}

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

// The answers to deviced's protocol request (main.c) go out as events.
static atomic_int g_protocolEvents;

int
gracht_server_send_event(
    _In_ gracht_server_t* server,
    _In_ gracht_conn_t    client,
    _In_ gracht_buffer_t* buffer,
    _In_ unsigned int     flags)
{
    (void)client;
    (void)flags;
    assert(server == (gracht_server_t*)&g_serverMarker && buffer->error == 0);
    assert(memmem(buffer->data, buffer->index, "i2c", 3) != NULL);
    atomic_fetch_add(&g_protocolEvents, 1);
    return 0;
}

int
gracht_server_broadcast_event(
    _In_ gracht_server_t* server,
    _In_ gracht_buffer_t* buffer,
    _In_ unsigned int     flags)
{
    (void)server;
    (void)buffer;
    (void)flags;
    assert(!"the driver answers the protocol request of one client");
    return -1;
}

// The module runtime answers the stop and remove_device requests of the driver
// contract.
void
ctt_driver_stop_invocation(
    _In_ struct gracht_message* message)
{
    (void)message;
    assert(!"not used");
}

void
ctt_driver_remove_device_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const unsigned int     reason)
{
    (void)message;
    (void)deviceId;
    (void)reason;
    assert(!"not used");
}

// ---------------------------------------------------------------------------
// Calls
// ---------------------------------------------------------------------------

struct Answer {
    oserr_t             Result;
    enum ctt_i2c_status Status;
    uint32_t            Completed;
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

// Describes the first bytes of this thread's client buffer for a call.
static void
__DescribeBuffer(
    _In_  uint32_t                 length,
    _Out_ struct sys_shm_transfer* wire)
{
    SHMTransfer_t transfer = {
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
        .RequestedLength = length
    };

    memset(wire, 0, sizeof(*wire));
    if (length != 0) {
        assert(__ToSysSHMTransfer(&transfer, wire) == OS_EOK);
    }
}

// Sends the encoded request of this thread through the generated server to
// the driver, and decodes the answer. function is the number of the call.
static struct Answer
__Dispatch(
    _In_ uint8_t function)
{
    struct gracht_message message = { .server = (gracht_server_t*)&g_serverMarker, .security = t_security };
    gracht_buffer_t       buffer;
    struct Answer         answer = { 0 };
    double                start;
    uint32_t              i;
    void (*dispatch)(struct gracht_message*, gracht_buffer_t*) = NULL;

    assert(t_requestLength <= GRACHT_DEFAULT_MESSAGE_SIZE);
    for (i = 0; i < ctt_i2c_server_protocol.num_functions; i++) {
        if (ctt_i2c_server_protocol.functions[i].id == function) {
            dispatch = ctt_i2c_server_protocol.functions[i].address;
        }
    }
    assert(dispatch != NULL);

    start = __Now();
    t_responseLength = 0;
    buffer = (gracht_buffer_t) { .data = t_request, .index = GRACHT_MESSAGE_HEADER_SIZE, .limit = t_requestLength };
    dispatch(&message, &buffer);
    answer.Seconds = __Now() - start;

    // The answer: the header, then result, status, completed (only for a
    // list), written and read.
    assert(t_responseLength == GRACHT_MESSAGE_HEADER_SIZE + (function == SERVICE_CTT_I2C_TRANSFER_LIST_ID ? 20U : 16U));
    buffer = (gracht_buffer_t) { .data = t_response, .index = GRACHT_MESSAGE_HEADER_SIZE, .limit = t_responseLength };
    answer.Result = deserialize_oserr_t(&buffer);
    answer.Status = (enum ctt_i2c_status)deserialize_int(&buffer);
    if (function == SERVICE_CTT_I2C_TRANSFER_LIST_ID) {
        answer.Completed = deserialize_uint32(&buffer);
    }
    answer.Written = deserialize_uint32(&buffer);
    answer.Read = deserialize_uint32(&buffer);
    assert(buffer.error == 0);
    // Every mapping of the read buffer is gone when the answer is sent.
    assert(t_mappings == 0);
    return answer;
}

// One transfer call, through the generated client and server.
static struct Answer
__Call(
    _In_ uint16_t       address,
    _In_ const uint8_t* writeData,
    _In_ uint32_t       writeLength,
    _In_ uint32_t       readLength,
    _In_ uint32_t       bufferLength)
{
    struct gracht_message_context context;
    struct sys_shm_transfer       wire;

    __DescribeBuffer(bufferLength, &wire);
    memset(t_client, 0xEE, sizeof(t_client));
    assert(ctt_i2c_transfer(NULL, &context, DEVICE_ID, address, writeData, writeLength,
                            readLength, &wire) == 0);
    return __Dispatch(SERVICE_CTT_I2C_TRANSFER_ID);
}

#define WRITE_TO(a, n)  { .address = (a), .direction = CTT_I2C_DIRECTION_WRITE, .length = (n) }
#define READ_FROM(a, n) { .address = (a), .direction = CTT_I2C_DIRECTION_READ, .length = (n) }

// One transfer_list call to a device.
static struct Answer
__CallListOn(
    _In_ uuid_t                        device,
    _In_ const struct ctt_i2c_message* messages,
    _In_ uint32_t                      count,
    _In_ const uint8_t*                writeData,
    _In_ uint32_t                      writeLength,
    _In_ uint32_t                      bufferLength)
{
    struct gracht_message_context context;
    struct sys_shm_transfer       wire;

    __DescribeBuffer(bufferLength, &wire);
    memset(t_client, 0xEE, sizeof(t_client));
    assert(ctt_i2c_transfer_list(NULL, &context, device, messages, count, writeData, writeLength, &wire) == 0);
    return __Dispatch(SERVICE_CTT_I2C_TRANSFER_LIST_ID);
}

static struct Answer
__CallList(
    _In_ const struct ctt_i2c_message* messages,
    _In_ uint32_t                      count,
    _In_ const uint8_t*                writeData,
    _In_ uint32_t                      writeLength,
    _In_ uint32_t                      bufferLength)
{
    return __CallListOn(DEVICE_ID, messages, count, writeData, writeLength, bufferLength);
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
    assert(GeniControllerWaitReady(DEVICE_ID));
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
    assert(!GeniControllerWaitReady(DEVICE_ID) && !g_mapped && !g_irqReserved && g_stops == 1);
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
    unsigned      calls;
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
    calls = g_handlerCalls;
    answer = __Call(TARGET, data, sizeof(data), 0, 0);
    calls = g_handlerCalls - calls;
    // 256 words in fills of up to 32, then CMD_DONE: about 9 interrupts. A
    // watermark event that was set before a fill and not cleared after it
    // would raise one more interrupt for every fill.
    printf("  interrupts of the 1024-byte write: %u\n", calls);
    assert(calls <= 13);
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

// The bus speed: the 400 kHz row of CLKD, Linux's row for every answer
// without a usable one, and a request that is not transported. The
// evaluation runs once, in the start (__AnswerClkd checks that no register
// was read before it).
static void
__TestTiming(void)
{
    static const uint8_t reg[2] = { 0x01, 0x00 };
    static const struct {
        enum ClkdAnswer Answer;
        const char*     Line;
    } answers[] = {
        { ClkdWithout400, "CLKD has no row for 400 kHz (3 rows), Linux's row is used" },
        { ClkdBadRow, "the CLKD row for 400 kHz does not fit the engine (divider 0, cycle 24, high 5, low 12)" },
        { ClkdMissing, "the device has no CLKD, Linux's row is used" },
        { ClkdRefused, "evaluating CLKD gave no table (8), Linux's row is used" },
        { ClkdNineRows, "evaluating CLKD gave no table (8), Linux's row is used" },
        { ClkdMalformedRow, "CLKD is no table of rows of seven integers, Linux's row is used" },
        { ClkdRowAfterEnd, "CLKD has no row for 400 kHz (1 rows), Linux's row is used" },
        { ClkdWideValue, "CLKD is no table of rows of seven integers, Linux's row is used" },
        { ClkdAmlFails, "evaluating CLKD gave no table (24), Linux's row is used" },
        { ClkdTimeout, "evaluating CLKD gave no table (6), Linux's row is used" },
        { ClkdBusy, "evaluating CLKD gave no table (10), Linux's row is used" }
    };
    size_t               i;

    for (i = 0; i < sizeof(answers) / sizeof(answers[0]); i++) {
        g_clkd = answers[i].Answer;
        g_clkdEvaluations = 0;
        g_expectLow = 11;
        g_expectCycle = 22;
        __Start();
        assert(GeniControllerWaitReady(DEVICE_ID));
        assert(g_clkdEvaluations == 1);
        assert(__CountLines(OSSYSLOGLEVEL_DEBUG, answers[i].Line) == 1);
        assert(__Call(TARGET, reg, 2, 4, 4).Result == OS_EOK);
        assert(__CountLines(OSSYSLOGLEVEL_DEBUG, "400 kHz from System's table") == 1);
        assert(g_clkdEvaluations == 1);
        __Finish();
    }

    // The row of \\_SB.IC20, from the one evaluation in the start.
    g_clkd = ClkdIc20;
    g_clkdEvaluations = 0;
    g_expectLow = 12;
    g_expectCycle = 24;
    __Start();
    assert(__Call(TARGET, reg, 2, 4, 4).Result == OS_EOK);
    assert(__CountLines(OSSYSLOGLEVEL_DEBUG, "400 kHz from CLKD") == 1);
    assert(g_clkdEvaluations == 1);
    __Finish();

    g_clkd = ClkdFails;
    __ResetModel();
    g_stops = 0;
    GeniControllerRegister(DEVICE_ID, DEVICE_PATH);
    assert(!GeniControllerWaitReady(DEVICE_ID) && !g_mapped && g_stops == 1);
    assert(__CountLines(OSSYSLOGLEVEL_ERROR, "start failed, reading the bus speed") == 1);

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
    assert(__CountLines(OSSYSLOGLEVEL_ERROR, "although events wait (M_IRQ_STATUS 0x") == 1);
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


// The read of block 2 of an EDID: segment 1, offset 0, 128 bytes.
static const struct ctt_i2c_message g_edidRead[3] = {
    WRITE_TO(EDID_SEGMENT, 1), WRITE_TO(EDID_DATA, 1), READ_FROM(EDID_DATA, 128)
};
static const uint8_t g_edidWrites[2] = { 0x01, 0x00 };

// A thread that runs one call and keeps its answer. The call is made with
// the credentials of the thread that starts it. Waited is set when the call
// first waits on the driver's condition, Done when it has its answer.
struct Background {
    pthread_t                      Thread;
    // Reads block 2 of the EDID with a list instead of a register.
    int                            ReadsEdid;
    uint8_t                        Register[2];
    uint32_t                       ReadLength;
    int                            SlowWakeups;
    struct gracht_security_context Security;
    atomic_int                     Waited;
    atomic_int                     Done;
    struct Answer                  Answer;
};

static void*
__BackgroundCall(
    _In_ void* argument)
{
    struct Background* call = argument;

    t_slowWakeups = call->SlowWakeups;
    t_security = call->Security;
    t_seenWaiting = &call->Waited;
    if (call->ReadsEdid) {
        call->Answer = __CallList(g_edidRead, 3, g_edidWrites, 2, 128);
    } else {
        call->Answer = __Call(TARGET, call->Register, 2, call->ReadLength, call->ReadLength);
    }
    atomic_store(&call->Done, 1);
    return NULL;
}

static void
__StartBackground(
    _InOut_ struct Background* call,
    _In_    uint32_t           readLength)
{
    call->Register[0] = 0x01;
    call->Register[1] = 0x00;
    call->ReadLength = readLength;
    call->ReadsEdid = 0;
    call->SlowWakeups = 0;
    call->Security = t_security;
    atomic_store(&call->Waited, 0);
    atomic_store(&call->Done, 0);
    assert(pthread_create(&call->Thread, NULL, __BackgroundCall, call) == 0);
}

// Item 1: a stop while the bus never answers the interrupt setup. The client
// that waits for the setup is answered at once, the teardown waits its limit
// and keeps the controller with one line, and a later teardown finishes once
// the setup job has ended.
static void
__TestStopWhileSetupStuck(void)
{
    struct Background call;
    double            start;
    oserr_t           status;

    __Start();
    atomic_store(&g_holdEnable, 1);
    __StartBackground(&call, 4);
    __Sleep(300000);

    start = __Now();
    status = GeniControllerUnregister(DEVICE_ID);
    assert(status == OS_ETIMEOUT);
    assert(__Now() - start >= 5.9 && __Now() - start < 7.0);
    assert(pthread_join(call.Thread, NULL) == 0);
    assert(call.Answer.Result == OS_ECANCELLED && call.Answer.Seconds < 1.0);
    assert(__CountLines(OSSYSLOGLEVEL_ERROR,
           "teardown waited 6000 ms for the interrupt setup through the bus, the controller is kept") == 1);
    assert(g_mapped && g_irqReserved && g_stops == 0);

    // A transfer is refused while the controller stops.
    assert(__Call(TARGET, call.Register, 2, 4, 4).Result == OS_ENOENT);

    atomic_store(&g_holdEnable, 0);
    for (int i = 0; i < 100 && atomic_load(&g_enableInProgress); i++) {
        __Sleep(10000);
    }
    __Sleep(50000);
    __Finish();
    puts("Stop while the interrupt setup hangs: client answered at once, controller kept with one line, "
         "freed by the next teardown");
}

// The module's unload: every controller goes, also one in use, and one whose
// setup hangs is kept with one line and does not hold up the others.
static void
__TestReleaseAll(void)
{
    static const uint8_t reg[2] = { 0x01, 0x00 };
    struct Background    call;

    __Start();
    assert(__Call(TARGET, reg, 2, 4, 4).Result == OS_EOK);
    GeniControllersReleaseAll();
    assert(!g_mapped && !g_irqReserved && g_stops == 1 && g_controllerDisables == 1);
    assert(GeniControllerUnregister(DEVICE_ID) == OS_ENOENT);

    __Start();
    memset(&g_second, 0, sizeof(g_second));
    GeniControllerRegister(DEVICE_ID_2, DEVICE_PATH_2);
    atomic_store(&g_holdEnable, 1);
    __StartBackground(&call, 4);
    __Sleep(300000);
    GeniControllersReleaseAll();
    assert(!g_second.Mapped && g_second.Stops == 1);
    assert(g_mapped && __CountLines(OSSYSLOGLEVEL_ERROR, "teardown waited 6000 ms") == 1);
    assert(pthread_join(call.Thread, NULL) == 0);
    atomic_store(&g_holdEnable, 0);
    for (int i = 0; i < 100 && atomic_load(&g_enableInProgress); i++) {
        __Sleep(10000);
    }
    __Sleep(50000);
    GeniControllersReleaseAll();
    assert(!g_mapped && !g_irqReserved && g_stops == 1);
    puts("Release of every controller: one in use goes, one whose setup hangs is kept, the next pass frees it");
}

// Lets deviced answer the resource request again once the main thread
// waits on the driver's condition (a teardown that waits for the start, or
// the protocol answer that waits for it). A driver that does not wait meets
// the held start in a fake first, which fails an assertion.
static void*
__ReleaseResourcesLater(
    _In_ void* argument)
{
    (void)argument;
    for (int waited = 0; !atomic_load(&g_markedWait); waited++) {
        assert(waited < 20000 && "the main thread never waited for the start");
        __Sleep(1000);
    }
    __Sleep(20000);
    atomic_store(&g_holdResources, 0);
    return NULL;
}

struct Starter {
    pthread_t Thread;
    uuid_t    Device;
};

static void*
__StartThread(
    _In_ void* argument)
{
    struct Starter* starter = argument;

    GeniControllerRegister(starter->Device, DEVICE_PATH);
    atomic_store(&g_startReturned, 1);
    return NULL;
}

// Item 2: a stop during the start waits for the start, so no record is
// freed while the start writes it, and the kind is let go only after it was
// taken. A start that fails meanwhile does not tear down a second time.
static void
__TestStartRacesStop(void)
{
    struct Starter starter = { .Device = DEVICE_ID };
    int            failing;

    for (failing = 0; failing < 2; failing++) {
        __ResetModel();
        g_controllerEnables = 0;
        g_controllerDisables = 0;
        g_stops = 0;
        g_enableStatus = failing ? OS_EINVALPARAMS : OS_EOK;
        atomic_store(&g_holdResources, 1);
        atomic_store(&g_startReturned, 0);
        atomic_store(&g_markedWait, 0);
        atomic_store(&g_gateDestroy, 1);
        assert(pthread_create(&starter.Thread, NULL, __StartThread, &starter) == 0);
        while (!atomic_load(&g_resourcesHeld)) {
            __Sleep(1000);
        }

        // The release of deviced's answer comes from another thread once
        // the teardown waits.
        {
            pthread_t releaser;
            assert(pthread_create(&releaser, NULL, __ReleaseResourcesLater, NULL) == 0);
            t_markWaits = 1;
            assert(GeniControllerUnregister(DEVICE_ID) == OS_EOK);
            t_markWaits = 0;
            assert(pthread_join(releaser, NULL) == 0);
        }
        assert(pthread_join(starter.Thread, NULL) == 0);
        atomic_store(&g_gateDestroy, 0);
        assert(!g_mapped && !g_irqReserved && g_stops == 1);
        assert(g_controllerDisables == (failing ? 0U : 1U));
        assert(GeniControllerUnregister(DEVICE_ID) == OS_ENOENT);
    }
    g_enableStatus = OS_EOK;
    puts("Start racing a stop: the stop waits for the start, one teardown only, also when the start fails");
}

// Item 9: deviced asks for the protocols right after it gives the device,
// while the start still runs. The answer comes once the start has finished.
static void
__TestProtocolAnnouncement(void)
{
    struct Starter        starter = { .Device = DEVICE_ID };
    struct gracht_message message = { .server = (gracht_server_t*)&g_serverMarker };

    __ResetModel();
    g_stops = 0;
    atomic_store(&g_protocolEvents, 0);
    atomic_store(&g_holdResources, 1);
    atomic_store(&g_markedWait, 0);
    assert(pthread_create(&starter.Thread, NULL, __StartThread, &starter) == 0);
    while (!atomic_load(&g_resourcesHeld)) {
        __Sleep(1000);
    }
    {
        pthread_t releaser;
        assert(pthread_create(&releaser, NULL, __ReleaseResourcesLater, NULL) == 0);
        t_markWaits = 1;
        ctt_driver_get_device_protocols_invocation(&message, DEVICE_ID);
        t_markWaits = 0;
        assert(pthread_join(releaser, NULL) == 0);
    }
    assert(pthread_join(starter.Thread, NULL) == 0);
    assert(atomic_load(&g_protocolEvents) == 1);

    // A device the driver does not serve gets no answer.
    ctt_driver_get_device_protocols_invocation(&message, DEVICE_ID_2);
    assert(atomic_load(&g_protocolEvents) == 1);
    __Finish();
    puts("Protocol request during the start: answered once the start has finished");
}

// Events go by descriptor. The second controller, listed first, has its own
// descriptor and never touches the engine of the first.
static void
__TestSecondController(void)
{
    static const uint8_t reg[2] = { 0x01, 0x00 };
    struct Answer        answer;

    memset(&g_second, 0, sizeof(g_second));
    GeniControllerRegister(DEVICE_ID_2, DEVICE_PATH_2);
    assert(g_second.Mapped && g_second.Reserved && g_second.Enables == 1);
    __Start();
    answer = __Call(TARGET, reg, 2, 30, 30);
    assert(answer.Result == OS_EOK && answer.Status == CTT_I2C_STATUS_SUCCESS);
    __CheckRead(0x0001, 30);
    assert(g_enabledFd == EVENT_FD_2);

    // An event of the second controller's descriptor is its own.
    assert(GeniControllersHandleEvent(EVENT_FD) == OS_EOK);
    assert(GeniControllersHandleEvent(OTHER_FD) == OS_ENOENT);
    __Finish();
    assert(GeniControllerUnregister(DEVICE_ID_2) == OS_EOK);
    assert(!g_second.Mapped && !g_second.Reserved && g_second.Stops == 1 && g_second.Disables == 1);
    puts("Second controller: events go by descriptor, each controller keeps to its own");
}

// Register writes the DDK refuses: the setup, the start of a command and
// putting the registers back at stop. Each failure gives one line.
static void
__TestWriteFailures(void)
{
    static const uint8_t reg[2] = { 0x01, 0x00 };
    struct Answer        answer;

    __Start();
    g_failedWrites = 0;
    g_failWriteOffset = SE_GENI_BYTE_GRAN;
    answer = __Call(TARGET, reg, 2, 4, 4);
    assert(answer.Result == OS_EDEVFAULT && g_failedWrites == 1);
    assert(__CountLines(OSSYSLOGLEVEL_ERROR, "setting the engine up failed") == 1);
    g_failWriteOffset = NO_FAILURE;
    assert(__Call(TARGET, reg, 2, 4, 4).Result == OS_EDEVFAULT);
    assert(__CountLines(OSSYSLOGLEVEL_ERROR, "") == 1);
    __Finish();

    // Item 8: the error of the start reaches the client, once logged.
    __Start();
    assert(__Call(TARGET, reg, 2, 4, 4).Result == OS_EOK);
    g_failWriteOffset = SE_I2C_TX_TRANS_LEN;
    answer = __Call(TARGET, reg, 2, 4, 4);
    assert(answer.Result == OS_EINVALPARAMS && answer.Status == CTT_I2C_STATUS_BUS_ERROR);
    answer = __Call(TARGET, reg, 2, 4, 4);
    assert(answer.Result == OS_EINVALPARAMS);
    assert(__CountLines(OSSYSLOGLEVEL_ERROR, "starting a command failed (") == 1);
    assert(__CountLines(OSSYSLOGLEVEL_ERROR, "") == 1);
    g_failWriteOffset = NO_FAILURE;
    assert(__Call(TARGET, reg, 2, 4, 4).Result == OS_EOK);

    // Putting the registers back fails: one warning, the teardown goes on.
    g_failWriteOffset = SE_GENI_TX_PACKING_CFG0;
    __Finish();
    g_failWriteOffset = NO_FAILURE;
    assert(__CountLines(OSSYSLOGLEVEL_WARNING, "putting the engine's registers back failed") == 1);
    puts("Refused register writes: setup, command start and restore, one line each");
}

// The bus refuses to turn on the interrupt: the engine is refused with one
// line.
static void
__TestInterruptEnableRefused(void)
{
    static const uint8_t reg[2] = { 0x01, 0x00 };

    __Start();
    g_interruptEnableStatus = OS_ETIMEOUT;
    assert(__Call(TARGET, reg, 2, 4, 4).Result == OS_EDEVFAULT);
    g_interruptEnableStatus = OS_EOK;
    assert(__CountLines(OSSYSLOGLEVEL_ERROR, "turning on the interrupt through the bus failed") == 1);
    assert(__Call(TARGET, reg, 2, 4, 4).Result == OS_EDEVFAULT);
    __Finish();
    puts("Interrupt refused by the bus: the engine is refused with one line");
}

// Items 4 to 6 and the counts: the reason of a failed command, a command
// that ends short, a NACK in a read, and what written says after a good
// write and a failed read.
static void
__TestFaults(void)
{
    static const struct {
        int                 Fault;
        int                 Opcode;
        enum ctt_i2c_status Status;
        const char*         Bus;
    } cases[] = {
        { FaultProtocol, GENI_I2C_WRITE, CTT_I2C_STATUS_BUS_ERROR, "S A15w w2 E P" },
        { FaultArbitration, GENI_I2C_WRITE, CTT_I2C_STATUS_ARBITRATION_LOST, "S A15w w2 E P" },
        { FaultOverrun, GENI_I2C_WRITE, CTT_I2C_STATUS_BUS_ERROR, "S A15w w2 E P" },
        { FaultProtocol, GENI_I2C_READ, CTT_I2C_STATUS_BUS_ERROR, "S A15w w2 Sr A15r r4 E P" },
        { FaultReadNack, GENI_I2C_READ, CTT_I2C_STATUS_BUS_ERROR, "S A15w w2 Sr A15r r4 E P" },
        { FaultShortDone, GENI_I2C_READ, CTT_I2C_STATUS_BUS_ERROR, "S A15w w2 Sr A15r r4 P" }
    };
    static const uint8_t data[6] = { 0x00, 0x01, 1, 2, 3, 4 };
    struct Answer        answer;
    size_t               i;

    __Start();
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        g_model.Fault = cases[i].Fault;
        g_model.FaultOpcode = cases[i].Opcode;
        g_model.FaultAt = cases[i].Opcode == GENI_I2C_WRITE ? 2 : 4;
        answer = __Call(TARGET, data, cases[i].Opcode == GENI_I2C_WRITE ? 6 : 2,
                        cases[i].Opcode == GENI_I2C_READ ? 10 : 0, 10);
        assert(answer.Result == OS_EOK && answer.Status == cases[i].Status);
        if (cases[i].Opcode == GENI_I2C_READ) {
            // The write went through, and four bytes came back.
            assert(answer.Written == 2 && answer.Read == 4);
        } else {
            assert(answer.Written == 0 && answer.Read == 0);
        }
        __ExpectBus(cases[i].Bus);
    }
    g_model.Fault = FaultNone;
    answer = __Call(TARGET, data, 2, 10, 10);
    assert(answer.Result == OS_EOK && answer.Status == CTT_I2C_STATUS_SUCCESS && answer.Written == 2);
    __Finish();
    puts("Faults: protocol error, arbitration, overrun, a short read and a NACK in a read, written after a good write");
}

// A stop from its own thread, as deviced's request comes on its own job.
static void*
__UnregisterThread(
    _In_ void* argument)
{
    (void)argument;
    assert(GeniControllerUnregister(DEVICE_ID) == OS_EOK);
    return NULL;
}

// Item 7: a stop during the write of a write and read starts no read, and
// the client hears OS_ECANCELLED with what reached the bus.
static void
__TestStopBetweenMessages(void)
{
    struct Background call;

    __Start();
    g_model.StretchAfter = 1;
    __StartBackground(&call, 10);
    __Sleep(80000);
    assert(GeniControllerUnregister(DEVICE_ID) == OS_EOK);
    assert(pthread_join(call.Thread, NULL) == 0);
    assert(call.Answer.Result == OS_ECANCELLED && call.Answer.Written == 0 && call.Answer.Read == 0);
    assert(g_model.Commands == 1);
    assert(__CountLines(OSSYSLOGLEVEL_ERROR, "") == 0);

    // The stop comes after the write ended, while the transfer's job has not
    // run yet. The write kept the bus, so the read is started and cancelled
    // at once, which sends the STOP. No timeout and no missed interrupt.
    __Start();
    assert(__Call(TARGET, call.Register, 2, 4, 4).Result == OS_EOK);
    (void)__BusText();
    call.Register[0] = 0x01;
    call.Register[1] = 0x00;
    call.ReadLength = 4096;
    call.ReadsEdid = 0;
    call.SlowWakeups = 1;
    atomic_store(&g_jobWoken, 0);
    atomic_store(&g_jobGo, 0);
    assert(pthread_create(&call.Thread, NULL, __BackgroundCall, &call) == 0);
    while (!atomic_load(&g_jobWoken)) {
        __Sleep(1000);
    }
    {
        pthread_t stopper;
        assert(pthread_create(&stopper, NULL, __UnregisterThread, NULL) == 0);
        __Sleep(100000);
        atomic_store(&g_jobGo, 1);
        assert(pthread_join(stopper, NULL) == 0);
    }
    assert(pthread_join(call.Thread, NULL) == 0);
    assert(call.Answer.Result == OS_ECANCELLED && call.Answer.Written == 2);
    assert(call.Answer.Status != CTT_I2C_STATUS_TIMEOUT && call.Answer.Read < 4096);
    {
        const char* bus = __BusText();
        size_t      length = strlen(bus);

        // The cancel may come before the engine has sent the repeated START.
        // Either way the transaction ends with a STOP.
        assert(strncmp(bus, "S A15w w2", 9) == 0 && length > 0 && bus[length - 1] == 'P');
    }
    assert(g_model.Commands == 4 && g_model.Cancels == 1);
    assert(__CountLines(OSSYSLOGLEVEL_ERROR, "") == 0);
    puts("Stop during the write: no read is started. Stop after it: the read is cancelled with a STOP");
}

// The bytes of the EDID at a place of the client's buffer.
static void
__CheckEdid(
    _In_ uint32_t place,
    _In_ uint32_t index,
    _In_ uint32_t length)
{
    uint32_t i;

    for (i = 0; i < length; i++) {
        assert(t_client[place + i] == __EdidByte(index + i));
    }
}

// Lists that work: the EDID read, one message, and eight messages with reads
// and writes in any order, each with its bytes in the right place.
static void
__TestLists(void)
{
    static const struct ctt_i2c_message eight[8] = {
        WRITE_TO(EDID_DATA, 1), READ_FROM(EDID_DATA, 3), WRITE_TO(TARGET, 2), READ_FROM(TARGET, 40),
        READ_FROM(TARGET, 5), WRITE_TO(EDID_SEGMENT, 1), WRITE_TO(EDID_DATA, 1), READ_FROM(EDID_DATA, 9)
    };
    static const uint8_t         eightWrites[5] = { 0x10, 0x00, 0x02, 0x02, 0x20 };
    static const struct ctt_i2c_message one = READ_FROM(EDID_DATA, 4);
    static const struct ctt_i2c_message full[8] = {
        WRITE_TO(TARGET, 1017), WRITE_TO(EDID_DATA, 1), WRITE_TO(EDID_DATA, 1), WRITE_TO(EDID_DATA, 1),
        WRITE_TO(EDID_DATA, 1), WRITE_TO(EDID_DATA, 1), WRITE_TO(EDID_DATA, 1), WRITE_TO(EDID_DATA, 1)
    };
    uint8_t       fullWrites[1024] = { 0 };
    struct Answer answer;
    uint32_t      i;

    __Start();
    answer = __CallList(g_edidRead, 3, g_edidWrites, 2, 128);
    assert(answer.Result == OS_EOK && answer.Status == CTT_I2C_STATUS_SUCCESS);
    assert(answer.Completed == 3 && answer.Written == 2 && answer.Read == 128);
    __CheckEdid(0, 256, 128);
    assert(t_client[128] == 0xEE);
    __ExpectBus("S A30w w1 Sr A50w w1 Sr A50r r128 P");

    answer = __CallList(&one, 1, NULL, 0, 4);
    assert(answer.Result == OS_EOK && answer.Completed == 1 && answer.Written == 0 && answer.Read == 4);
    // The STOP has set the segment back, and the offset goes on.
    __CheckEdid(0, 128, 4);
    __ExpectBus("S A50r r4 P");

    answer = __CallList(eight, 8, eightWrites, 5, 57);
    assert(answer.Result == OS_EOK && answer.Status == CTT_I2C_STATUS_SUCCESS);
    assert(answer.Completed == 8 && answer.Written == 5 && answer.Read == 57);
    __ExpectBus("S A50w w1 Sr A50r r3 Sr A15w w2 Sr A15r r40 Sr A15r r5 Sr A30w w1 Sr A50w w1 Sr A50r r9 P");
    __CheckEdid(0, 0x10, 3);
    for (i = 0; i < 45; i++) {
        assert(t_client[3 + i] == (uint8_t)((0x0200U + i) * 13U + 7U));
    }
    __CheckEdid(48, 2U * 256U + 0x20U, 9);
    assert(t_client[57] == 0xEE);

    // The largest call that the contract allows.
    fullWrites[1] = 0x04;
    fullWrites[1023] = 0x55;
    answer = __CallList(full, 8, fullWrites, 1024, 0);
    assert(t_requestLength == 1192);
    assert(answer.Result == OS_EOK && answer.Completed == 8 && answer.Written == 1024 && answer.Read == 0);
    assert(g_model.Offset == 0x55);
    assert(g_model.Cancels == 0 && g_model.Aborts == 0);
    __Finish();
    puts("Lists: the EDID read, one message, eight messages in mixed order, the largest call");
}

// A list ends at the message that fails. completed names it, and nothing after
// it is sent.
static void
__TestListFailures(void)
{
    static const struct ctt_i2c_message readFirst[3] = {
        READ_FROM(EDID_DATA, 64), WRITE_TO(TARGET, 2), READ_FROM(TARGET, 8)
    };
    struct Answer answer;

    __Start();
    g_model.AbsentAddress = EDID_SEGMENT;
    answer = __CallList(g_edidRead, 3, g_edidWrites, 2, 128);
    assert(answer.Result == OS_EOK && answer.Status == CTT_I2C_STATUS_ADDRESS_NACK);
    assert(answer.Completed == 0 && answer.Written == 0 && answer.Read == 0);
    __ExpectBus("S A30w N P");

    g_model.AbsentAddress = EDID_DATA;
    answer = __CallList(g_edidRead, 3, g_edidWrites, 2, 128);
    assert(answer.Result == OS_EOK && answer.Status == CTT_I2C_STATUS_ADDRESS_NACK);
    assert(answer.Completed == 1 && answer.Written == 1 && answer.Read == 0);
    __ExpectBus("S A30w w1 Sr A50w N P");

    g_model.AbsentForReads = 1;
    answer = __CallList(g_edidRead, 3, g_edidWrites, 2, 128);
    assert(answer.Result == OS_EOK && answer.Status == CTT_I2C_STATUS_ADDRESS_NACK);
    assert(answer.Completed == 2 && answer.Written == 2 && answer.Read == 0);
    assert(t_client[0] == 0xEE);
    __ExpectBus("S A30w w1 Sr A50w w1 Sr A50r N P");
    g_model.AbsentAddress = 0;
    assert(g_model.Cancels == 0);
    // The one line names the address that failed first.
    assert(__CountLines(OSSYSLOGLEVEL_DEBUG, "address 0x30: no answer to the address (NACK) (the first failed") == 1);

    // The second write refuses its byte, which counts as sent.
    g_model.NackAt = 0;
    g_model.NackAddress = EDID_DATA;
    answer = __CallList(g_edidRead, 3, g_edidWrites, 2, 128);
    assert(answer.Result == OS_EOK && answer.Status == CTT_I2C_STATUS_DATA_NACK);
    assert(answer.Completed == 1 && answer.Written == 2 && answer.Read == 0);
    __ExpectBus("S A30w w1 Sr A50w w1 N P");
    assert(g_model.Cancels == 1);
    g_model.NackAt = -1;

    // A device holds the clock in the last read.
    g_model.StretchAfter = 40;
    answer = __CallList(g_edidRead, 3, g_edidWrites, 2, 128);
    assert(answer.Result == OS_EOK && answer.Status == CTT_I2C_STATUS_TIMEOUT);
    assert(answer.Completed == 2 && answer.Written == 2 && answer.Read <= 40);
    assert(answer.Seconds >= 0.29 && answer.Seconds < 1.0);
    __CheckEdid(0, 256, answer.Read);
    (void)__BusText();

    // The same in the first message: the two after it are not sent.
    answer = __CallList(readFirst, 3, g_edidWrites, 2, 72);
    assert(answer.Result == OS_EOK && answer.Status == CTT_I2C_STATUS_TIMEOUT);
    assert(answer.Completed == 0 && answer.Written == 0 && answer.Read <= 40);
    assert(strstr(__BusText(), "A15") == NULL);
    g_model.StretchAfter = -1;

    answer = __CallList(g_edidRead, 3, g_edidWrites, 2, 128);
    assert(answer.Result == OS_EOK && answer.Status == CTT_I2C_STATUS_SUCCESS && answer.Completed == 3);
    __Finish();
    puts("Lists that fail: each address, a refused byte, a time limit, nothing sent after it, the next list works");
}

// A stop after the second message of three: the third is started and
// cancelled at once, which sends the STOP.
static void
__TestStopInsideList(void)
{
    struct Background call = { .ReadsEdid = 1, .SlowWakeups = 2 };
    pthread_t         stopper;
    const char*       bus;

    __Start();
    assert(__CallList(g_edidRead, 3, g_edidWrites, 2, 128).Result == OS_EOK);
    (void)__BusText();
    atomic_store(&g_jobWoken, 0);
    atomic_store(&g_jobGo, 0);
    assert(pthread_create(&call.Thread, NULL, __BackgroundCall, &call) == 0);
    while (!atomic_load(&g_jobWoken)) {
        __Sleep(1000);
    }
    assert(pthread_create(&stopper, NULL, __UnregisterThread, NULL) == 0);
    __Sleep(100000);
    atomic_store(&g_jobGo, 1);
    assert(pthread_join(stopper, NULL) == 0);
    assert(pthread_join(call.Thread, NULL) == 0);
    assert(call.Answer.Result == OS_ECANCELLED && call.Answer.Completed == 2 && call.Answer.Written == 2);
    assert(call.Answer.Read < 128);
    bus = __BusText();
    assert(strncmp(bus, "S A30w w1 Sr A50w w1", 20) == 0 && bus[strlen(bus) - 1] == 'P');
    assert(g_model.Commands == 6 && g_model.Cancels == 1);
    puts("Stop between the second and the third message: the third is cancelled with a STOP");
}

// Lists that never reach a register.
static void
__TestRefusedLists(void)
{
    static uint8_t         data[1200];
    struct ctt_i2c_message messages[9];
    uint32_t               i;

    __Start();
    for (i = 0; i < 9; i++) {
        messages[i] = (struct ctt_i2c_message)READ_FROM(EDID_DATA, 1);
    }
    assert(__CallList(NULL, 0, NULL, 0, 16).Result == OS_EINVALPARAMS);
    assert(__CallList(messages, 9, NULL, 0, 16).Result == OS_EINVALPARAMS);

    messages[1].address = 0x07;
    assert(__CallList(messages, 2, NULL, 0, 16).Result == OS_EINVALPARAMS);
    messages[1].address = 0x78;
    assert(__CallList(messages, 2, NULL, 0, 16).Result == OS_EINVALPARAMS);
    messages[1].address = EDID_DATA;
    messages[1].direction = (enum ctt_i2c_direction)2;
    assert(__CallList(messages, 2, NULL, 0, 16).Result == OS_EINVALPARAMS);
    messages[1].direction = CTT_I2C_DIRECTION_READ;
    messages[1].length = 0;
    assert(__CallList(messages, 2, NULL, 0, 16).Result == OS_EINVALPARAMS);

    // The reads together: over the buffer, over the limit, past 32 bits.
    messages[0].length = 40;
    messages[1].length = 40;
    assert(__CallList(messages, 2, NULL, 0, 64).Result == OS_EINVALPARAMS);
    messages[0].length = 3000;
    messages[1].length = 3000;
    assert(__CallList(messages, 2, NULL, 0, CLIENT_BUFFER).Result == OS_EINVALPARAMS);
    messages[1].length = UINT32_MAX;
    assert(__CallList(messages, 2, NULL, 0, CLIENT_BUFFER).Result == OS_EINVALPARAMS);

    // The writes together: writeData that is too long, too short, or over
    // the limit.
    messages[0] = (struct ctt_i2c_message)WRITE_TO(TARGET, 2);
    messages[1] = (struct ctt_i2c_message)WRITE_TO(TARGET, 2);
    assert(__CallList(messages, 2, data, 5, 0).Result == OS_EINVALPARAMS);
    assert(__CallList(messages, 2, data, 3, 0).Result == OS_EINVALPARAMS);
    messages[0].length = 600;
    messages[1].length = 600;
    assert(__CallList(messages, 2, data, 1200, 0).Result == OS_EINVALPARAMS);

    assert(__CallListOn(DEVICE_ID_2, g_edidRead, 3, g_edidWrites, 2, 128).Result == OS_ENOENT);
    assert(g_model.Reads == 0 && g_model.Writes == 0);
    __Finish();
    puts("Refused lists: no message, nine, an address, a direction, no bytes, the sums, an unknown device");
}

// A controller of the I2C library without a driver behind it. Its transfer
// takes as long as the case wants.
struct Bare {
    I2CController_t Contract;
    atomic_int      Entered;
    atomic_int      Go;
};

static oserr_t
__BareTransfer(
    _In_    void*          context,
    _InOut_ I2CTransfer_t* transfer)
{
    struct Bare* bare = context;

    assert(transfer->Count == 1 && transfer->Completed == 0);
    atomic_fetch_add(&bare->Entered, 1);
    while (!atomic_load(&bare->Go)) {
        __Sleep(1000);
    }
    transfer->Completed = 1;
    return OS_EOK;
}

struct BareCall {
    pthread_t     Thread;
    atomic_int    Waited;
    atomic_int    Done;
    struct Answer Answer;
};

static void*
__BareCallThread(
    _In_ void* argument)
{
    static const struct ctt_i2c_message read = READ_FROM(EDID_DATA, 1);
    struct BareCall*                    call = argument;

    t_seenWaiting = &call->Waited;
    call->Answer = __CallListOn(DEVICE_ID_2, &read, 1, NULL, 0, 1);
    atomic_store(&call->Done, 1);
    return NULL;
}

static void
__WaitForFlag(
    _In_ atomic_int* flag)
{
    int waited;

    for (waited = 0; !atomic_load(flag); waited++) {
        assert(waited < 2000 && "nothing happened in 2 seconds");
        __Sleep(1000);
    }
}

// The removal of a controller from the library while one call runs and one
// waits: the waiting call is answered at once, new calls are refused, and the
// removal succeeds only once the running call has returned.
static void
__TestRemoveWhileBusy(void)
{
    static struct Bare bare;
    struct BareCall    running = { 0 };
    struct BareCall    waiting = { 0 };
    struct timespec    deadline;

    assert(usched_deadline_after_us(0, &deadline) == 0);
    assert(I2CControllerRemove(&bare.Contract, &deadline) == OS_EOK);
    I2CControllerAdd(&bare.Contract, DEVICE_ID_2, "bare", __BareTransfer, &bare);
    assert(pthread_create(&running.Thread, NULL, __BareCallThread, &running) == 0);
    __WaitForFlag(&bare.Entered);
    assert(pthread_create(&waiting.Thread, NULL, __BareCallThread, &waiting) == 0);
    __WaitForFlag(&waiting.Waited);

    assert(usched_deadline_after_us(300000, &deadline) == 0);
    assert(I2CControllerRemove(&bare.Contract, &deadline) == OS_ETIMEOUT);
    __WaitForFlag(&waiting.Done);
    assert(waiting.Answer.Result == OS_ECANCELLED && waiting.Answer.Seconds < 1.0);
    assert(__CallListOn(DEVICE_ID_2, g_edidRead, 3, g_edidWrites, 2, 128).Result == OS_ENOENT);

    atomic_store(&bare.Go, 1);
    assert(usched_deadline_after_us(2000000, &deadline) == 0);
    assert(I2CControllerRemove(&bare.Contract, &deadline) == OS_EOK);
    assert(pthread_join(running.Thread, NULL) == 0 && pthread_join(waiting.Thread, NULL) == 0);
    assert(running.Answer.Result == OS_EOK && running.Answer.Completed == 1);
    assert(atomic_load(&bare.Entered) == 1);

    // The record can be used again.
    I2CControllerAdd(&bare.Contract, DEVICE_ID_2, "bare", __BareTransfer, &bare);
    assert(pthread_create(&running.Thread, NULL, __BareCallThread, &running) == 0);
    assert(pthread_join(running.Thread, NULL) == 0 && running.Answer.Result == OS_EOK);
    assert(I2CControllerRemove(&bare.Contract, &deadline) == OS_EOK);
    puts("Removal from the library: a waiting call is answered at once, a running one is waited for");
}

// Principals of the callers in the queue case.
#define CALLER_HOLDER 0x101U
#define CALLER_A      0x102U
#define CALLER_B      0x103U
#define CALLER_C      0x104U

// Sets the credentials the kernel puts on the calls of this thread, and on
// the background calls it starts.
static void
__SetCaller(
    _In_ enum gracht_security_source source,
    _In_ uint64_t                    principal)
{
    t_security = (struct gracht_security_context) { .source = source, .principal = principal };
}

// Starts a call of the current caller and returns once the driver has it
// waiting on its condition. A call that is answered at once fails the case.
static void
__StartWaiting(
    _InOut_ struct Background* call)
{
    int waited;

    __StartBackground(call, 4);
    for (waited = 0; !atomic_load(&call->Waited); waited++) {
        assert((atomic_load(&call->Waited) || !atomic_load(&call->Done)) && "the call was answered at once");
        assert(waited < 5000 && "the call never waited");
        __Sleep(1000);
    }
}

// A call of the current caller that must be refused at once.
static void
__ExpectRefused(void)
{
    static const uint8_t reg[2] = { 0x01, 0x00 };
    struct Answer        answer;

    answer = __Call(TARGET, reg, 2, 4, 4);
    assert(answer.Result == OS_EBUSY && answer.Seconds < 0.1);
}

// The queue: at most 8 calls wait for the bus of a controller, at most 4 of
// them from one caller, and callers without credentials count as one. A call
// waits at most 4 s. A caller gets its place back when its call stops
// waiting, whether the call got the bus or ran out of time. Each answer comes
// within its bound. The bus is held by a call that waits for the interrupt
// setup, which the bus does not answer, and each step goes on only once the
// driver has the call before it waiting.
static void
__TestQueueBound(void)
{
    static const uint8_t reg[2] = { 0x01, 0x00 };
    struct Background    holder;
    struct Background    waiters[8];
    int                  tookBus = 0;
    int                  refusedByTime = 0;
    int                  i;

    __Start();
    atomic_store(&g_holdEnable, 1);
    __SetCaller(GRACHT_SECURITY_KERNEL, CALLER_HOLDER);
    __StartWaiting(&holder);

    // A fills its 4 places. Its fifth call is refused while 4 places are free.
    __SetCaller(GRACHT_SECURITY_KERNEL, CALLER_A);
    for (i = 0; i < 4; i++) {
        __StartWaiting(&waiters[i]);
    }
    __ExpectRefused();

    // B still gets places, up to 8 in all. Then a new caller is refused too.
    __SetCaller(GRACHT_SECURITY_KERNEL, CALLER_B);
    for (i = 4; i < 8; i++) {
        __StartWaiting(&waiters[i]);
    }
    __SetCaller(GRACHT_SECURITY_KERNEL, CALLER_C);
    __ExpectRefused();

    // The holder runs out of time on the setup after 2 s. A waiting call
    // gets the bus and waits for the setup in turn, the others run out of
    // time on the bus after 4 s.
    assert(pthread_join(holder.Thread, NULL) == 0);
    assert(holder.Answer.Result == OS_ETIMEOUT);
    for (i = 0; i < 8; i++) {
        assert(pthread_join(waiters[i].Thread, NULL) == 0);
        assert(waiters[i].Answer.Result == OS_ETIMEOUT || waiters[i].Answer.Result == OS_EBUSY);
        assert(waiters[i].Answer.Seconds < 6.5);
        if (waiters[i].Answer.Result == OS_EBUSY) {
            assert(waiters[i].Answer.Seconds >= 3.9);
            refusedByTime++;
        } else {
            tookBus++;
        }
    }
    assert(tookBus > 0 && refusedByTime > 0);

    // Every place came back. Callers without credentials share one count:
    // no source, the kernel's source without a principal, and a principal
    // without the kernel's source.
    __SetCaller(GRACHT_SECURITY_KERNEL, CALLER_HOLDER);
    __StartWaiting(&holder);
    __SetCaller(GRACHT_SECURITY_NONE, 0);
    __StartWaiting(&waiters[0]);
    __StartWaiting(&waiters[1]);
    __SetCaller(GRACHT_SECURITY_KERNEL, 0);
    __StartWaiting(&waiters[2]);
    __SetCaller(GRACHT_SECURITY_NONE, CALLER_C);
    __StartWaiting(&waiters[3]);
    __SetCaller(GRACHT_SECURITY_NONE, 0);
    __ExpectRefused();
    __SetCaller(GRACHT_SECURITY_KERNEL, CALLER_A);
    for (i = 4; i < 8; i++) {
        __StartWaiting(&waiters[i]);
    }
    __SetCaller(GRACHT_SECURITY_KERNEL, CALLER_B);
    __ExpectRefused();
    __SetCaller(GRACHT_SECURITY_NONE, 0);

    // The bus answers the setup, and every call runs.
    atomic_store(&g_holdEnable, 0);
    assert(pthread_join(holder.Thread, NULL) == 0);
    assert(holder.Answer.Result == OS_EOK);
    for (i = 0; i < 8; i++) {
        assert(pthread_join(waiters[i].Thread, NULL) == 0);
        assert(waiters[i].Answer.Result == OS_EOK);
    }
    for (i = 0; i < 100 && atomic_load(&g_enableInProgress); i++) {
        __Sleep(10000);
    }
    assert(__Call(TARGET, reg, 2, 4, 4).Result == OS_EOK);
    __Finish();
    puts("Queue: 8 waiting calls, 4 per caller, callers without credentials as one, "
         "places come back after the bus or the time limit, a call waits at most 4 s");
}

int
main(void)
{
    pthread_t hardware;
    pthread_t loop;

    setvbuf(stdout, NULL, _IONBF, 0);
    pthread_mutex_init(&g_model.Lock, NULL);
    GeniControllersInitialize();
    assert(I2CServiceRegister("geni-i2c") == OS_EOK);
    assert(pthread_create(&hardware, NULL, __Hardware, NULL) == 0);
    assert(pthread_create(&loop, NULL, __EventLoop, NULL) == 0);

    // The library on its own first: a fault in its waits must show here, before
    // a driver frees a record that a call still uses.
    __TestRemoveWhileBusy();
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
    __TestStopBetweenMessages();
    __TestFaults();
    __TestWriteFailures();
    __TestInterruptEnableRefused();
    __TestSecondController();
    __TestProtocolAnnouncement();
    __TestStartRacesStop();
    __TestStopWhileSetupStuck();
    __TestReleaseAll();
    __TestQueueBound();
    __TestLists();
    __TestListFailures();
    __TestStopInsideList();
    __TestRefusedLists();

    atomic_store(&g_running, 0);
    assert(pthread_join(hardware, NULL) == 0);
    __Post(ItemAnswer);
    assert(pthread_join(loop, NULL) == 0);
    assert(g_handlerCalls > 0);
    puts("Qualcomm GENI I2C driver: all cases passed");
    return 0;
}
