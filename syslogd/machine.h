/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation ? , either version 3 of the License, or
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
 * The machine that syslogd runs on, on a host:
 * - syslogd is the real service: main.c with its event handlers, the console, the
 *   log reader, the screen output and the serial output. Its jobs run on jobs.c.
 * - The display module is the real display-common with the test backend of
 *   testing/graphics/display, over a real Gracht connection. So every refusal, every
 *   event and its order are the ones of the service.
 * - deviced keeps a list of devices. It answers a question with one event for each
 *   device of the protocol, and sends the same event to its subscribers when a driver
 *   registers later, as services/deviced/core/devices.c does. A client that did not
 *   subscribe hears nothing of a later driver.
 * - The kernel log is a list of lines. What syslogd logs goes into it as well.
 * - A serial port and its driver, which write every byte at once.
 * - The rule of the Vali link for events: a driver knows a client only after its
 *   subscribe. An event before it is not sent.
 * - Every call of syslogd to a driver is checked: it goes to the driver that runs, and
 *   no lock is held while it is sent or awaited.
 */

#ifndef __SYSLOGD_TEST_MACHINE_H__
#define __SYSLOGD_TEST_MACHINE_H__

#include <os/types/syslog.h>
#include <os/types/video.h>
#include "check.h"
#include "fixture.h"
#include "jobs.h"
#include "os_host.h"

#define MACHINE_DISPLAY_DEVICE DISPLAY_TEST_DEVICE_ID
#define MACHINE_DISPLAY_DRIVER 41U
#define MACHINE_SERIAL_DEVICE  60U
#define MACHINE_SERIAL_DRIVER  61U

// The capability that a test gives to a caller of inhibit.
enum MachineCaller {
    MachineCallerDisplayModule,
    MachineCallerOther
};

/**
 * What the machine starts with.
 * BootWidth, BootHeight: The framebuffer of the firmware. Zero for none.
 * KernelSerial: The kernel prints to a serial port itself.
 * DevicedAfter: When deviced comes up, in milliseconds after the start of syslogd.
 * Copies: The display shows a copy of an image, as the one on the framebuffer of the
 *         firmware does. It copies a list when the scaler takes it, and after that
 *         only the rows that syslogd names.
 */
struct MachineOptions {
    uint32_t BootWidth;
    uint32_t BootHeight;
    bool     KernelSerial;
    uint32_t DevicedAfter;
    bool     Copies;
};

/**
 * What the display driver does with the calls of syslogd.
 * Absent: There is no driver. A call to it cannot be sent.
 * Serving: It answers.
 * Hanging: It takes calls and never answers.
 */
enum MachineDriver {
    MachineDriverAbsent,
    MachineDriverServing,
    MachineDriverHanging
};

/**
 * What syslogd sent of update_rows.
 * Sent: The calls that left syslogd. FirstRow and RowCount are those of the last one.
 * Failed: The calls that found no room.
 * NoRoom: While it is set, no call finds room. The other calls are not affected.
 * Hook: Runs once, in the job of syslogd that makes the next call that finds no room.
 */
struct MachineRows {
    uint32_t Sent;
    uint32_t FirstRow;
    uint32_t RowCount;
    uint32_t Failed;
    bool     NoRoom;
    void     (*Hook)(void);
};

/**
 * Display: The display service. Only valid once MachineStartDisplay ran.
 * Driver: What it does.
 * DriverId: The IPC handle of its driver. Another one for each start.
 * Calls: Every call syslogd sent to a display driver, the subscribe included, and
 *        update_rows not included.
 * FailCallAt: The call with this number cannot be sent, 0 for none.
 * LoseAnswerAt: The answer of the call with this number does not arrive in time.
 * CallHook: Runs in the job of syslogd right after the call with the number HookAt was
 *           sent, before its answer.
 * AnswerHook: Runs in the job of syslogd when the answer of the call with the number
 *             AnswerHookAt has arrived, and the events after it are read, before syslogd
 *             sees the answer.
 * ShortImage: The next image that syslogd makes is one byte too short in the answer.
 * RefuseRelease: The next release_image of syslogd is answered with an error.
 * Subscribed: Whether the driver knows syslogd.
 * RefusedEvents: Events the driver could not send, as it did not know syslogd.
 * Rows: The calls of update_rows.
 * Copy: What is on the screen of a display that copies. NULL before its first list.
 * Boot, BootPixels: The framebuffer of the firmware.
 * Wire, WireLength: What the serial port sent.
 * Errors, Warnings: Lines of syslogd and the display service of that level.
 */
struct Machine {
    struct MachineOptions     Options;
    struct DisplayTestFixture Display;
    struct DisplayTestPeer    Syslogd;
    enum MachineDriver        Driver;
    uuid_t                    DriverId;
    uint32_t                  Calls;
    uint32_t                  FailCallAt;
    uint32_t                  LoseAnswerAt;
    void                      (*CallHook)(void);
    uint32_t                  HookAt;
    void                      (*AnswerHook)(void);
    uint32_t                  AnswerHookAt;
    bool                      ShortImage;
    bool                      RefuseRelease;
    bool                      Subscribed;
    uint32_t                  RefusedEvents;
    struct MachineRows        Rows;
    uint8_t*                  Copy;
    OSBootVideoDescriptor_t   Boot;
    uint8_t*                  BootPixels;
    char                      Wire[256 * 1024];
    size_t                    WireLength;
    uint32_t                  Errors;
    uint32_t                  Warnings;
};

extern struct Machine g_machine;

/** @brief Starts the machine and syslogd on it. */
void
MachineStart(
    _In_ const struct MachineOptions* options);

/**
 * @brief Ends every job, the display service and syslogd. Checks that syslogd left no
 * session, no mapping and no handle behind.
 */
void
MachineStop(void);

/**
 * @brief Starts the display service with these modes on output 0 and tells deviced.
 * Limits large enough for a 3840x2160 image.
 * @param count At most DISPLAY_TEST_MODES.
 */
void
MachineStartDisplay(
    _In_ const struct DisplayMode* modes,
    _In_ uint32_t                  count);

/** @brief The same without the message to deviced. */
void
MachineStartDisplayQuietly(
    _In_ const struct DisplayMode* modes,
    _In_ uint32_t                  count);

/** @brief The driver registers with deviced, which tells its subscribers. */
void
MachineAnnounceDisplay(void);

/** @brief The driver registers a serial port with deviced. */
void
MachineAnnounceSerial(void);

/** @brief deviced tells its subscribers that a device was removed. */
void
MachineRemoveDevice(
    _In_ uuid_t deviceId);

/**
 * @brief The display module ends. Its sessions are gone, and a call to it cannot be sent.
 */
void
MachineEndDisplay(void);

/**
 * @brief Replaces the modes of output 0. The list gets another number and every session
 * the event.
 */
void
MachineChangeModes(
    _In_ const struct DisplayMode* modes,
    _In_ uint32_t                  count);

/**
 * @brief Lets the scaler take the newest list of output 0, when one waits, and the
 * worker of the module run.
 */
void
MachineTakeList(void);

/** @brief MachineTakeList. Then the jobs run for 50 ms, two rounds of the log reader. */
void
MachineFrame(void);

/** @brief Calls inhibit of syslogd as the protocol does. Returns the answer. */
oserr_t
MachineInhibit(
    _In_ enum MachineCaller caller);

/**
 * @brief The display module sends inhibit and waits for the answer with its lock held.
 * The event loop of syslogd handles the call. Only a job can do this.
 */
oserr_t
MachineInhibitFromModule(void);

void
MachineUninhibit(
    _In_ enum MachineCaller caller);

/** @brief A program writes a line to the kernel log. */
void
MachineLog(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        text);

/** @brief Drops every line of the kernel log but the last keep. */
void
MachineTrimLog(
    _In_ uint32_t keep);

/** @brief Tells whether a line of the kernel log has this text in it. */
bool
MachineLogged(
    _In_ const char* text);

/**
 * @brief The memory syslogd has mapped for the image that the scaler reads, or NULL when
 * the screen is off or shows an image of another client. A display that copies gives the
 * copy in place of the memory.
 */
const uint8_t*
MachineScreen(void);

/** @brief The memory of the image itself, also for a display that copies. */
const uint8_t*
MachineImage(void);

/** @brief The mode of output 0 that the scaler shows. The screen must be on. */
uint32_t
MachineScreenMode(void);

/** @brief How many mappings of console images syslogd has. */
uint32_t
MachineMappings(void);

/**
 * @brief Tells whether a text row of an image or the boot framebuffer starts with text in
 * the color of a debug line, by comparing every pixel with the font.
 */
bool
MachineRowShows(
    _In_ const uint8_t* pixels,
    _In_ uint32_t       bytesPerScanline,
    _In_ uint32_t       row,
    _In_ const char*    text);

/** @brief The number of the text row of an image that shows a debug line, or -1. */
int
MachineFindLine(
    _In_ const uint8_t* pixels,
    _In_ uint32_t       width,
    _In_ uint32_t       height,
    _In_ const char*    text);

#endif //!__SYSLOGD_TEST_MACHINE_H__
