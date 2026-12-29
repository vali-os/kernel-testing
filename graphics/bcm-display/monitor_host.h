/**
 * Copyright 2026, Philip Meulengracht
 *
 * Stand-in for the monitor on HDMI0 and for what lies between it and the
 * module: deviced's answer about the I2C controller, the I2C driver, and the
 * shared buffer the driver writes into. It behaves as the real ones do for what
 * the module relies on:
 * - DeviceConnectionsQuery answers for the HDMI0 device only. An index past
 *   the last connection gives OS_ENOENT.
 * - The I2C driver refuses what modules/serial/i2c/common and brcmstb refuse.
 *   OS_EINVALPARAMS: no message or more than 8, an address outside 0x08 to
 *   0x77, a message without bytes, an unknown direction, more than 1024 written
 *   or 4096 read bytes, writeData that is not as long as the writes, a read
 *   buffer that is too short or whose grant is gone. OS_ENOTSUPPORTED: a
 *   message over 32 bytes that another one follows. OS_ENOENT: a device it does
 *   not serve.
 * - The answer comes with the await. Only then the buffer holds the bytes. The
 *   driver never answers a call whose fault is MonitorNoAnswer.
 * - A monitor whose cable is out (ModuleHostSetHotplug) does not answer its address.
 * - The monitor keeps its segment for one transfer. A transfer without a
 *   write to 0x30 reads segment 0. A block it does not have is not answered.
 * The first fault that covers a transfer decides how it ends.
 */

#ifndef __BCM_DISPLAY_TEST_MONITOR_HOST_H__
#define __BCM_DISPLAY_TEST_MONITOR_HOST_H__

#include <ddk/devices/connections.h>
#include <ddk/edid/edid.h>
#include <os/types/grants.h>
#include <os/types/handle.h>
#include <stdbool.h>
#include <stdint.h>

// The I2C controller and its driver, as deviced names them.
#define MONITOR_CONTROLLER_ID 210U
#define MONITOR_DRIVER_ID     211U

#define MONITOR_MAX_TRANSFERS 256U

/** What deviced answers about the connections of HDMI0. */
enum MonitorConnection {
    // One I2C connection with a running driver.
    MonitorConnectionReady = 0,
    // The bus of HDMI0 does not know the request.
    MonitorConnectionUnsupported,
    // HDMI0 has no connection.
    MonitorConnectionNone,
    // One connection of another kind.
    MonitorConnectionOther,
    // A connection of another kind, then the I2C connection.
    MonitorConnectionSecond,
    // The driver of the controller has ended. Both IDs are invalid.
    MonitorConnectionEnded,
    // Only the ID of the controller is invalid.
    MonitorConnectionNoController,
    // Only the endpoint of the driver is invalid.
    MonitorConnectionNoDriver,
    // The count is answered, and the connection itself is not.
    MonitorConnectionLost
};

/** How a transfer goes wrong. */
enum MonitorFault {
    // The monitor does not answer the first message.
    MonitorNack = 0,
    // The bus stays held during the last message.
    MonitorTimeout,
    // A refused message, and a count that says that all messages went through.
    MonitorNackWithFullCount,
    // Success with one byte less than asked for.
    MonitorShortRead,
    // Success with one message less than asked for.
    MonitorShortCount,
    // Success with one written byte less than sent.
    MonitorShortWrite,
    // The bytes arrive with one bit changed at the end of the block.
    MonitorBadChecksum,
    // The bytes arrive with three wrong header bytes.
    MonitorBadHeader,
    // The bytes arrive as zeros.
    MonitorZeros,
    // The I2C driver refuses the call with OS_EBUSY.
    MonitorRefused,
    // The I2C driver never answers.
    MonitorNoAnswer,
    // The call cannot be sent.
    MonitorNotSent,
    // The answer cannot be read.
    MonitorBrokenAnswer
};

/**
 * One transfer the driver got.
 * Messages: The number of messages.
 * SegmentWritten: Whether the first message wrote a segment.
 * Block: The block that was read.
 */
struct MonitorTransfer {
    uint32_t Messages;
    bool     SegmentWritten;
    uint32_t Block;
};

/** A monitor without blocks, a ready controller and no faults. */
void MonitorHostReset(void);

/** Gives the monitor blocks to answer with. */
void MonitorHostSetBlocks(const uint8_t* blocks, uint32_t count);

void MonitorHostSetConnection(enum MonitorConnection connection);

/** Lets count transfers end with fault, from transfer number first (from 1). */
void MonitorHostSetFault(uint32_t first, uint32_t count, enum MonitorFault fault);

/** Lets each transfer take this long on the clock of module_host. */
void MonitorHostSetTransferTime(uint64_t nanoseconds);

/** Makes the shared buffer fail to be created. */
void MonitorHostFailBuffer(void);

/** Makes the grant of the shared buffer fail to be created. */
void MonitorHostFailGrant(void);

/** The transfers the driver got, with those it refused, and their count. */
const struct MonitorTransfer* MonitorHostTransfers(uint32_t* countOut);

/**
 * Number of rules broken by the module: a wait that is not asynchronous or
 * shorter than 12 seconds, a call or a wait with the module lock held, a call to
 * another program than the driver, a transfer after one that was not answered,
 * and a buffer released before its grant.
 */
uint32_t MonitorHostFaults(void);

/** Number of calls that the driver refused because of their form. */
uint32_t MonitorHostRefusals(void);

/** Whether the shared buffer or its grant is still there. */
bool MonitorHostBufferLeft(void);

/////////////////////////////////////////////////////////////////////////////
// Used by module_host.c, which has the calls that other parts of the module
// make as well.

bool    MonitorHostIsDriver(uuid_t endpoint);
bool    MonitorHostIsBuffer(uuid_t handleId);
bool    MonitorHostIsGrant(uuid_t handleId);
int     MonitorHostAwait(unsigned int flags, uint32_t timeoutMs);
oserr_t MonitorHostGrantCreate(uuid_t handleId, const GrantTokenOptions_t* options, GrantToken_t* tokenOut);
oserr_t MonitorHostGrantRevoke(void);
void    MonitorHostBufferRelease(OSHandle_t* handle);

#endif //!__BCM_DISPLAY_TEST_MONITOR_HOST_H__
