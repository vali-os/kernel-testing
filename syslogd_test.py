"""Check the syslog service in services/syslogd on a POSIX host with ASan,
UBSan and the leak checker: the text grid, drawing on a framebuffer in
memory, the console, the answer to inhibit (main.c), the reader that walks
the records returned by OSKernelLogRead, the serial output that prints
the log through a serial port driver (syslogd_serial_test.c), and the whole
service with a display driver, which is the real display-common with a test
backend (testing/syslogd).

Set CC to the host compiler. --mutation-check builds changed copies of the
sources and fails if the test does not catch each change. When the Vali
compiler exists (VALI_CLANG, default /usr/local/valicc/bin/clang), the
sources are also compiled for i386, AMD64 and AArch64.
"""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SYSLOGD = ROOT / 'services/syslogd'
DISPLAY_HARNESS = ROOT / 'testing/syslogd'

# Sources linked into each of the three test binaries. The console binary
# replaces the usched mutex with a pthread mutex, and everything else main.c
# calls with fakes. The reader binary replaces the console and
# OSKernelLogRead with stubs. The serial binary replaces the kernel log,
# deviced, the port driver and usched with fakes.
CONSOLE_SOURCES = ('console/text.c', 'console/fb.c', 'console/font.c', 'console/console.c', 'main.c')
READER_SOURCES = ('reader.c',)
SERIAL_SOURCES = ('serial.c', 'reader.c')
# Only built into the display harness, which has every source of the service.
SCREEN_SOURCES = ('screen.c', 'screen_session.c')

# Contracts whose generated client headers the sources include. The wire form of a
# grant token is defined in the header of the process contract.
CONTRACTS = (ROOT / 'protocols/contracts/serial.gr', ROOT / 'protocols/contracts/display.gr',
             ROOT / 'protocols/device.gr', ROOT / 'protocols/process.gr')
# The contract main.c serves. Its generated server header is included.
SERVED_CONTRACTS = (ROOT / 'protocols/syslog.gr',)

# The text grid decodes UTF-8 with mstr_next from libds. These libds sources,
# relative to librt/libds, are linked into the console binary. The generated
# tables are only needed by mstr_unicode.c and are built without -Werror, the
# same way testing/libds_utf8_test.py builds them. mstr_next itself is tested
# there.
LIBDS = ROOT / 'librt/libds'
LIBDS_SOURCE = 'mstring/unicode/mstr_unicode.c'
LIBDS_TABLE_SOURCES = (
    'mstring/unicode/mstr_conv.c',
    'mstring/unicode/mstr_digits.c',
    'mstring/unicode/mstr_props.c',
)

# Each mutation must make a check in syslogd_test.c fail or make a sanitizer
# stop the test.
MUTATIONS = (
    ('console/text.c',
     '    if (grid->CursorColumn == grid->Columns) {\n        __NewLine(grid);\n    }\n',
     '',
     'text past the right edge is written outside the row'),
    ('console/text.c',
     '    grid->FirstRow = (grid->FirstRow + 1) % grid->Rows;\n',
     '',
     'scrolling does not move the rows up'),
    ('console/text.c',
     '    __ClearRow(grid, grid->Rows - 1);\n    TextGridMarkAllDirty(grid);',
     '    __ClearRow(grid, grid->Rows - 1);',
     'scrolling does not redraw the moved rows'),
    ('console/text.c',
     '    __MarkDirty(grid, grid->CursorRow);\n',
     '    if (false) {\n        __MarkDirty(grid, grid->CursorRow);\n    }\n',
     'a written row is not redrawn'),
    ('console/fb.c',
     '        if (g_fontIndices[middle] < character) {',
     '        if (g_fontIndices[middle] > character) {',
     'the glyph search looks in the wrong half'),
    ('console/fb.c',
     '    return ((value * component->Mask) / 0xFF) << component->Position;',
     '    return value << component->Position;',
     'a color component is not scaled to its mask'),
    ('console/fb.c',
     '    if (video->Type != OSBOOTVIDEO_FRAMEBUFFER || __BytesPerPixel(video->DepthBits) == 0 ||',
     '    if (video->Type != OSBOOTVIDEO_FRAMEBUFFER ||',
     'modes that are not 16 or 32 bit are accepted'),
    ('console/fb.c',
     '        video->BytesPerScanline < video->Width * __BytesPerPixel(video->DepthBits)) {',
     '        video->BytesPerScanline < video->Width * 2) {',
     'a 32 bit mode with a scanline of 2 bytes per pixel is accepted'),
    ('console/fb.c',
     '    if (framebuffer->BytesPerPixel == sizeof(uint16_t)) {',
     '    if (false) {',
     '16 bit pixels are written as 32 bit pixels'),
    ('console/fb.c',
     '    if (top < framebuffer->Height) {',
     '    if (false) {',
     'clearing leaves the rows below the last text row'),
    ('console/fb.c',
     '        uint32_t          top   = FRAMEBUFFER_MARGIN + row * g_fontHeight;',
     '        uint32_t          top   = row * g_fontHeight;',
     'text is drawn over the top margin'),
    ('console/console.c',
     '    status = FramebufferCheckMode(&video);\n    if (status != OS_EOK) {\n        return status;\n    }\n',
     '',
     'a framebuffer is mapped in a mode that cannot be drawn on'),
    ('console/console.c',
     '    if (record->Level == OSSYSLOGLEVEL_TRACE ||',
     '    if (false ||',
     'trace messages are shown'),
    ('console/console.c',
     '    if (g_console.State == __CONSOLE_STATE_INHIBITED || g_console.Target != __CONSOLE_TARGET_READY) {',
     '    if (g_console.Target != __CONSOLE_TARGET_READY) {',
     'an inhibited console still draws'),
    ('console/console.c',
     '    usched_mtx_lock(&g_console.DrawLock);\n    g_console.State = __CONSOLE_STATE_INHIBITED;\n'
     '    usched_mtx_unlock(&g_console.DrawLock);',
     '    g_console.State = __CONSOLE_STATE_INHIBITED;',
     'an inhibit does not wait for a running draw'),
    ('console/console.c',
     '    change.Rows = FramebufferDrawGrid(&g_console.Framebuffer, &g_console.Grid);\n',
     '    usched_mtx_unlock(&g_console.DrawLock);\n'
     '    change.Rows = FramebufferDrawGrid(&g_console.Framebuffer, &g_console.Grid);\n'
     '    usched_mtx_lock(&g_console.DrawLock);\n',
     'a draw lets go of the lock before it draws'),
    ('console/console.c',
     '    if (g_console.State != __CONSOLE_STATE_INHIBITED) {\n'
     '        FramebufferClear(&g_console.Framebuffer);\n    }',
     '    FramebufferClear(&g_console.Framebuffer);',
     'setting up the console clears a screen that an inhibit gave away'),
    ('console/console.c',
     '    usched_mtx_init(&g_console.DrawLock, USCHED_MUTEX_PLAIN);\n    g_console.State = __CONSOLE_STATE_SHOWING;',
     '    g_console.State = __CONSOLE_STATE_SHOWING;',
     'the lock of the console is never prepared'),
    ('main.c',
     '    if (status == OS_EOK) {\n        ConsoleInhibit();\n    }\n'
     '    result = sys_log_inhibit_response(message, status);',
     '    result = sys_log_inhibit_response(message, status);\n'
     '    if (status == OS_EOK) {\n        ConsoleInhibit();\n    }',
     'inhibit is answered before the running draw ended'),
    ('main.c',
     '    ConsoleStartup();\n    ScreenOutputInitialize();\n\n    result = gracht_server_register_protocol(',
     '    ScreenOutputInitialize();\n\n    result = gracht_server_register_protocol(',
     'the protocol is served before the console lock is ready'),
    ('console/console.c',
     '        FramebufferClear(&g_console.Framebuffer);\n        TextGridMarkAllDirty(&g_console.Grid);',
     '        TextGridMarkAllDirty(&g_console.Grid);',
     'an uninhibit keeps what others drew on the screen'),
    ('reader.c',
     '    status = MemoryAllocate(\n        NULL,\n        LOG_READER_BUFFER_SIZE,\n'
     '        MEMORY_COMMIT | MEMORY_READ | MEMORY_WRITE,\n        &reader->Buffer\n    );\n',
     '    reader->Buffer = malloc(LOG_READER_BUFFER_SIZE);\n'
     '    status = reader->Buffer != NULL ? OS_EOK : OS_EOOM;\n',
     'the read buffer comes from malloc'),
    ('reader.c',
     '    status = MemoryFree(reader->Buffer, LOG_READER_BUFFER_SIZE);\n',
     '    status = OS_EOK;\n',
     'the read buffer is not freed'),
    ('reader.c',
     '    if (reader == NULL || reader->Buffer == NULL) {\n        return;\n    }\n\n    status = MemoryFree(',
     '    if (reader == NULL) {\n        return;\n    }\n\n    status = MemoryFree(',
     'a reader without a buffer is freed'),
    ('reader.c',
     '    reader->NextSequence = result.NextSequence;\n',
     '',
     'the reader reads the same messages again'),
    ('reader.c',
     '    if (result.Dropped != 0 && reader->Pass != LOG_READER_STARTS_AGAIN) {\n'
     '        ConsoleShowDropped(result.Dropped);\n    }',
     '',
     'dropped messages are not reported'),
    ('reader.c',
     '    if (result.Dropped != 0 && reader->Pass != LOG_READER_STARTS_AGAIN) {',
     '    if (result.Dropped != 0) {',
     'messages that may have been shown are reported as never shown'),
    ('reader.c',
     '    reader->Pass = LOG_READER_GOES_ON;\n\n',
     '\n',
     'a gap after the log was read again is not reported'),
    ('reader.c',
     '    if (reader->NextSequence != 0) {',
     '    if (true) {',
     'a console that starts late does not report what it missed'),
    ('reader.c',
     '        record->Size < sizeof(OSKernelLogRecord_t) + record->Length ||',
     '',
     'a record shorter than its text is accepted'),
    ('reader.c',
     "        text[record->Length] = '\\0';",
     '',
     'the padding after a message is shown as text'),
    ('reader.c',
     '        if (recordCount != 0) {',
     '        if (false) {',
     'the reader sleeps while a backlog is waiting'),
    ('reader.c',
     '    LogReaderDestroy(reader);\n    free(reader);\n}',
     '}',
     'the job leaks its reader'),
    ('serial.c',
     '    if (protocolId != SERVICE_CTT_SERIAL_ID) {\n        return;\n    }\n',
     '',
     'a device of another protocol is taken as a serial port'),
    ('serial.c',
     '    if (protocolId != SERVICE_CTT_SERIAL_ID) {',
     '    if ((uint8_t)protocolId != (uint8_t)SERVICE_CTT_SERIAL_ID) {',
     'only the low byte of the protocol ID is compared'),
    ('serial.c',
     '    if (kernelPrints) {',
     '    if (false) {',
     'the log is printed twice when the kernel has a serial console'),
    ('serial.c',
     '        DEBUG("syslogd: the kernel prints the log on its own serial port, the serial output is not used");\n'
     '        __SetState(SERIAL_OUTPUT_KERNEL_CONSOLE);\n        LogReaderDestroy(&g_output.Reader);',
     '        DEBUG("syslogd: the kernel prints the log on its own serial port, the serial output is not used");\n'
     '        __SetState(SERIAL_OUTPUT_KERNEL_CONSOLE);',
     'the read buffer leaks when the kernel has a serial console'),
    ('serial.c',
     '    if (state == SERIAL_OUTPUT_WAITING) {\n        g_output.State          = SERIAL_OUTPUT_PRINTING;',
     '    if (state != SERIAL_OUTPUT_PRINTING) {\n        g_output.State          = SERIAL_OUTPUT_PRINTING;',
     'a port is taken before the job waits for one'),
    ('serial.c',
     '    if (g_output.State == SERIAL_OUTPUT_PRINTING && g_output.DeviceId == deviceId) {\n'
     '        g_output.State    = SERIAL_OUTPUT_WAITING;',
     '    if (g_output.State == SERIAL_OUTPUT_PRINTING) {\n'
     '        g_output.State    = SERIAL_OUTPUT_WAITING;',
     'removing any device drops the port in use'),
    ('serial.c',
     "            line[length++] = '\\r';",
     '',
     'lines end without CR'),
    ('serial.c',
     '        offset += written;',
     '        offset += chunk;',
     'the bytes a driver did not take are lost'),
    ('serial.c',
     '    if (written > length) {',
     '    if (false) {',
     'a driver that claims too many bytes is trusted'),
    ('serial.c',
     '    if (result->Dropped != 0) {',
     '    if (false) {',
     'dropped messages are not reported on serial'),
    ('serial.c',
     '        g_output.Reader.NextSequence = record->Sequence + 1;\n',
     '',
     'a message is printed again on the next port after it was sent'),
    ('serial.c',
     '        status = __WriteText(port, &line[0], length, cancellationToken);\n        if (status != OS_EOK) {\n'
     '            return status;\n        }\n\n        g_output.Reader.NextSequence',
     '        (void)__WriteText(port, &line[0], length, cancellationToken);\n'
     '        g_output.Reader.NextSequence',
     'a failed write is not noticed'),
    ('serial.c',
     '    if (status == OS_EOK && !__PortInUse(port)) {\n        status = OS_ENOENT;\n    }',
     '',
     'a write keeps waiting on a removed port'),
    ('serial.c',
     '    status = __SubscribeToDevices();\n    if (status != OS_EOK) {\n        return status;\n    }',
     '    (void)__SubscribeToDevices();',
     'a failed device subscription is not noticed'),
    ('serial.c',
     '        if (!LogReaderRecordIsValid(offset, result->BytesRead, record)) {\n            break;\n        }',
     '',
     'a malformed record is printed'),
    ('serial.c',
     '    g_output.Reader.NextSequence = result->NextSequence;\n    return OS_EOK;',
     '    return OS_EOK;',
     'a read with a malformed record is read again'),
    ('serial.c',
     '        } else if (status != OS_EOK) {\n            __DropPort(&port, status);',
     '        } else if (false) {\n            __DropPort(&port, status);',
     'a port whose write failed is kept'),
    ('console/console.c',
     '    if (g_console.State == __CONSOLE_STATE_INHIBITED || g_console.Target != __CONSOLE_TARGET_READY) {',
     '    if (g_console.State == __CONSOLE_STATE_INHIBITED) {',
     'a console without a target still draws'),
    ('console/console.c',
     '    g_console.State      = __CONSOLE_STATE_REDRAW;\n',
     '',
     'a new target does not end the inhibit from before it'),
    ('console/console.c',
     '    if (target != NULL && target == pixels) {',
     '    if (target != NULL) {',
     'released of an old image stops the drawing on the new one'),
    ('console/console.c',
     '    if (g_console.Target == __CONSOLE_TARGET_NEW) {\n        target = g_console.NextPixels;\n    } else if',
     '    if',
     'a target that the reader has not taken yet cannot be dropped'),
    ('console/console.c',
     '    if (g_console.Grid.Cells != NULL && g_console.Grid.Columns == framebuffer.Columns &&\n'
     '        g_console.Grid.Rows == framebuffer.Rows) {',
     '    if (g_console.Grid.Cells != NULL) {',
     'a target of another size keeps the old text grid'),
    ('console/console.c',
     '    if (g_console.Grid.Cells != NULL && g_console.Grid.Columns == framebuffer.Columns &&\n'
     '        g_console.Grid.Rows == framebuffer.Rows) {',
     '    if (false) {',
     'a target of the same size loses the text'),
    ('console/console.c',
     '    g_console.Target = status == OS_EOK ? __CONSOLE_TARGET_READY : __CONSOLE_TARGET_NONE;',
     '    g_console.Target = __CONSOLE_TARGET_READY;',
     'a target that could not be set up is drawn on'),
    ('console/console.c',
     '    FramebufferDestroy(&g_console.Framebuffer);\n    g_console.Framebuffer = framebuffer;',
     '    g_console.Framebuffer = framebuffer;',
     'the scratch row of the old target leaks'),
    ('console/console.c',
     '        g_console.Target = __CONSOLE_TARGET_NONE;\n    }\n    usched_mtx_unlock(&g_console.DrawLock);\n}',
     '        g_console.Target = __CONSOLE_TARGET_NONE;\n        return;\n    }\n'
     '    usched_mtx_unlock(&g_console.DrawLock);\n}',
     'the drawing lock is still held when the display is called'),
    ('main.c',
     '    status = __CheckInhibitCaller(message, "inhibit");',
     '    status = OS_EOK;',
     'any process can stop the console'),
    ('main.c',
     '    if (__CheckInhibitCaller(message, "uninhibit") != OS_EOK) {\n        return;\n    }\n',
     '',
     'any process can start the console again'),
    ('main.c',
     '            CAPABILITY_CONSOLE_INHIBIT)) {',
     '            CAPABILITY_DISPLAY_CONSOLE)) {',
     'inhibit asks for another capability'),
    ('main.c',
     '    __StartBootConsole();\n\n    status = __StartScreenOutput();\n    if (status != OS_EOK) {\n'
     '        ERROR("syslogd: failed to start the screen output: %u", status);\n    }\n',
     '    __StartBootConsole();\n    (void)__StartScreenOutput;\n',
     'the screen output is never started'),
    ('main.c',
     '    ScreenOutputReleased(image);\n',
     '    _CRT_UNUSED(image);\n',
     'the released event is not passed on'),
    ('main.c',
     '        ScreenOutputDeviceRemoved(deviceId);\n',
     '',
     'the removal of a display is not noticed'),
    ('reader.c',
     '        if (ConsoleUpdateTarget() == CONSOLE_TEXT_EMPTY) {\n            __StartAgain(reader);\n        }\n',
     '        (void)ConsoleUpdateTarget();\n        (void)__StartAgain;\n',
     'the text is not read again for a new size'),
    ('reader.c',
     '    if (g_readerState == __READER_STARTED) {\n        return OS_EOK;\n    }\n',
     '    (void)g_readerState;\n',
     'every target starts another reader'),
    ('reader.c',
     '    g_readerState = __READER_STARTED;\n    return OS_EOK;',
     '    g_readerState = __READER_NOT_STARTED;\n    return OS_EOK;',
     'the start of the reader is not remembered'),
    ('screen.c',
     '    if (protocolId != SERVICE_CTT_DISPLAY_ID) {\n        return;\n    }\n',
     '',
     'a device of another protocol is taken as a display'),
    ('screen.c',
     '    if (sys_device_subscribe(GetGrachtClient(), &subscribe.base) != 0) {',
     '    if ((void)subscribe, false) {',
     'syslogd does not hear of a display that registers late'),
    ('screen.c',
     '    if (sys_device_get_devices_by_protocol(GetGrachtClient(), &query.base, SERVICE_CTT_DISPLAY_ID) != 0) {',
     '    if ((void)query, false) {',
     'syslogd does not ask for the displays that are there'),
    ('screen.c',
     '(state == SCREEN_OUTPUT_CONNECTED && deviceInUse == deviceId)) {',
     'false) {',
     'a new driver of the display does not replace the old one'),
    ('screen.c',
     'if (state == SCREEN_OUTPUT_WAITING || (state == SCREEN_OUTPUT_CONNECTED && deviceInUse == deviceId)) {',
     'if (state == SCREEN_OUTPUT_WAITING || state == SCREEN_OUTPUT_CONNECTED) {',
     'another display takes the console away'),
    ('screen.c',
     '    if (g_output.State == SCREEN_OUTPUT_CONNECTED && g_output.DeviceId == deviceId) {',
     '    if (g_output.State == SCREEN_OUTPUT_CONNECTED) {',
     'removing any device drops the display in use'),
    ('screen.c',
     '    ConsoleSetTarget(&shown->Video, shown->Pixels);\n',
     '',
     'the console does not draw on its image'),
    ('screen.c',
     '    status = LogReaderStart();\n',
     '    status = OS_EOK;\n',
     'the console does not start without a framebuffer of the firmware'),
    ('screen.c',
     '    ConsoleDropTarget(hidden->Pixels);\n',
     '',
     'the console draws after released'),
    ('screen.c',
     '    shown->State = __SCREEN_IMAGE_SHOWN;\n',
     '',
     'the old image is released while it is on the screen'),
    ('screen.c',
     '    usched_mtx_lock(&g_output.Lock);\n    g_output.Update = __SCREEN_UPDATE_NEEDED;\n'
     '    usched_cnd_notify_all(&g_output.Changed);\n',
     '    usched_mtx_lock(&g_output.Lock);\n',
     'a new list of modes is ignored'),
    ('screen.c',
     '    if (output != SCREEN_SESSION_OUTPUT) {\n        return;\n    }\n\n    usched_mtx_lock(&g_output.Lock);\n'
     '    g_output.Update',
     '    usched_mtx_lock(&g_output.Lock);\n    g_output.Update',
     'a change of another output is taken as one of the console'),
    ('screen.c',
     '        g_output.Update = __SCREEN_UPDATE_NEEDED;\n    }\n    usched_cnd_notify_all(&g_output.Changed);\n',
     '    }\n    usched_cnd_notify_all(&g_output.Changed);\n',
     'a list that waits for an event is never applied'),
    ('screen.c',
     '    return left->Slot == right->Slot && left->Generation == right->Generation && left->Type == right->Type;',
     '    return left->Slot == right->Slot;',
     'an event of an image that is gone is taken for one of the console'),
    ('screen.c',
     '        if (g_output.Images[i].State == __SCREEN_IMAGE_HIDDEN && i != g_output.Current) {',
     '        if (g_output.Images[i].State == __SCREEN_IMAGE_HIDDEN) {',
     'the console image is given up while a client has the screen'),
    ('screen.c',
     '        if (state == __SCREEN_IMAGE_HIDDEN) {\n            __ReleaseImage(session, i);',
     '        if (state == __SCREEN_IMAGE_HIDDEN && i != g_output.Current) {\n'
     '            __ReleaseImage(session, i);',
     'an image of an old list keeps the place of the new one'),
    ('screen.c',
     '        if (state != __SCREEN_IMAGE_SHOWN) {\n            *indexOut = i;\n        }\n',
     '        *indexOut = i;\n',
     'a new image takes the place of the one on the screen'),
    ('screen.c',
     '        *imageOut = __FindUnusedImage();\n',
     '        (void)__FindUnusedImage;\n        *imageOut = __SCREEN_NO_IMAGE;\n',
     'the old image is never released'),
    ('screen.c',
     '    ConsoleDropTarget(image.Pixels);\n',
     '',
     'an image is unmapped while the console draws on it'),
    ('screen.c',
     '    status = SHMRelease(&image.Mapping);\n',
     '    status = OS_EOK;\n',
     'the old image stays mapped'),
    ('screen.c',
     '    return mode->Width <= __SCREEN_MAX_WIDTH && mode->Height <= __SCREEN_MAX_HEIGHT;',
     '    return mode->Width <= __SCREEN_MAX_WIDTH;',
     'the height of the preferred mode is not checked'),
    ('screen.c',
     '    return mode->Width <= __SCREEN_MAX_WIDTH && mode->Height <= __SCREEN_MAX_HEIGHT;',
     '    return mode->Height <= __SCREEN_MAX_HEIGHT;',
     'the width of the preferred mode is not checked'),
    ('screen.c',
     '(mode->RefreshRate + 500U) / 1000U == __SCREEN_REFRESH_HZ;',
     'mode->RefreshRate == __SCREEN_REFRESH_HZ * 1000U;',
     '1920x1080 at 59.94 Hz is not taken'),
    ('screen.c',
     ' &&\n           (mode->RefreshRate + 500U) / 1000U == __SCREEN_REFRESH_HZ;',
     ';',
     '1920x1080 at another rate is taken'),
    ('screen.c',
     '        if (i == 0 || (mode.Flags & __SCREEN_MODE_PREFERRED) != 0) {',
     '        if (i == 0) {',
     'the preferred mark is ignored'),
    ('screen.c',
     '    if (!__FitsConsole(&preferred.Mode) && largest.Index != UINT32_MAX) {',
     '    if ((__FitsConsole(&preferred.Mode) || true) && largest.Index != UINT32_MAX) {',
     'a small preferred mode is not used'),
    ('screen.c',
     '    if (!__FitsConsole(&preferred.Mode) && largest.Index != UINT32_MAX) {',
     '    if (false && !__FitsConsole(&preferred.Mode)) {',
     'a 4K monitor gets a 4K console'),
    ('screen.c',
     '    stride = ((stride + session->StrideAlignment - 1) / session->StrideAlignment) * session->StrideAlignment;\n',
     '',
     'the stride of the image is not aligned'),
    ('screen.c',
     '            g_output.Images[index].Video.Width == video->Width &&\n',
     '',
     'an image of another width is used for a mode'),
    ('screen.c',
     '        if (g_output.Images[index].State != __SCREEN_IMAGE_FREE &&\n'
     '            g_output.Images[index].Video.Width',
     '        if (false &&\n            g_output.Images[index].Video.Width',
     'every new list of modes makes a new image'),
    ('screen.c',
     '    if (g_output.EventCount != eventCount) {\n        g_output.Update = __SCREEN_UPDATE_NEEDED;\n    } else if',
     '    if',
     'an event during the calls is missed'),
    ('screen.c',
     'trying again when the display changes", status);\n        return OS_EOK;\n',
     'trying again when the display changes", status);\n'
     '        session->Link = SCREEN_SESSION_LOST;\n        return status;\n',
     'an error that the driver answers ends the session'),
    ('screen.c',
     'trying again when the display changes", status);\n        return OS_EOK;\n',
     'trying again when the display changes", status);\n'
     '        usched_job_sleep_us(__SCREEN_WAIT_US);\n'
     '        g_output.Update = __SCREEN_UPDATE_NEEDED;\n        return OS_EOK;\n',
     'a refused console is tried again without a change of the output'),
    ('screen.c',
     '    if (session->Link == SCREEN_SESSION_LOST) {\n        return status;\n    } else if (status != OS_EOK) {',
     '    if (status != OS_EOK) {',
     'a call without an answer is logged as a refusal'),
    ('screen.c',
     '        if (session->Link == SCREEN_SESSION_LOST) {\n            status = OS_EPROTOCOL;\n        }\n',
     '',
     'a lost session is kept when the call that failed has no result'),
    ('screen.c',
     'attempt < __SCREEN_APPLY_ATTEMPTS && status == OS_ENOENT; attempt++) {',
     'attempt < 1 && status == OS_ENOENT; attempt++) {',
     'a list that changed meanwhile is not read again'),
    ('screen.c',
     'attempt < __SCREEN_APPLY_ATTEMPTS && status == OS_ENOENT; attempt++) {',
     'attempt >= 0 && status == OS_ENOENT; attempt++) {',
     'a list that always changes is tried for ever'),
    ('screen.c',
     '    g_output.Current = image;\n',
     '',
     'the applied image is not remembered'),
    ('screen.c',
     '        g_output.State    = SCREEN_OUTPUT_WAITING;\n        g_output.DeviceId = UUID_INVALID;\n'
     '        g_output.DriverId = UUID_INVALID;\n    }\n    usched_mtx_unlock(&g_output.Lock);\n\n'
     '    if (reason',
     '    }\n    usched_mtx_unlock(&g_output.Lock);\n\n    if (reason',
     'a driver whose call failed is kept'),
    ('screen.c',
     '    for (image = 0; image < __SCREEN_IMAGES; image++) {\n        __UnmapImage(image, &reference);\n    }\n',
     '    (void)reference;\n',
     'the images stay mapped after the session'),
    ('screen.c',
     '    ScreenSessionClose(session);\n',
     '',
     'the session is not closed'),
    ('screen.c',
     '            reference = g_output.Images[image].Reference;\n            usched_mtx_unlock(&g_output.Lock);\n'
     '            status = ScreenSessionApply(session, choice.Index, choice.ListNumber, &reference);\n',
     '            reference = g_output.Images[image].Reference;\n'
     '            status = ScreenSessionApply(session, choice.Index, choice.ListNumber, &reference);\n'
     '            usched_mtx_unlock(&g_output.Lock);\n',
     'the display is called with a lock held'),
    ('screen_session.c',
     '    status = __SubscribeToDriver(session);\n    if (status != OS_EOK) {\n        return status;\n    }\n',
     '    (void)__SubscribeToDriver;\n',
     'the driver does not know where to send its events'),
    ('screen_session.c',
     '        closeStatus = __CloseReference(session);\n',
     '        closeStatus = OS_EOK;\n',
     'a session without a handle stays open'),
    ('screen_session.c',
     '    status = OSHandleRelease(&session->Handle);\n',
     '    status = OS_EOK;\n',
     'the session handle leaks'),
    ('screen_session.c',
     '#define __DISPLAY_OPEN_CONSOLE 2U',
     '#define __DISPLAY_OPEN_CONSOLE 1U',
     'syslogd takes control of the display'),
    ('screen_session.c',
     '        if (gracht_client_abandon(GetGrachtClient(), &message->base) != 0) {',
     '        if (false) {',
     'a call without an answer is not dropped'),
    ('screen_session.c',
     '        ERROR("syslogd: sending %s to the display driver failed: errno %i", name, errno);\n'
     '        session->Link = SCREEN_SESSION_LOST;\n',
     '        ERROR("syslogd: sending %s to the display driver failed: errno %i", name, errno);\n',
     'a call that cannot be sent keeps the session'),
    ('screen_session.c',
     '        }\n        session->Link = SCREEN_SESSION_LOST;\n',
     '        }\n',
     'a call without an answer keeps the session'),
    ('screen_session.c',
     '    if (size < needed) {',
     '    if (false) {',
     'an image with too little memory is drawn on'),
    ('screen_session.c',
     '    releaseStatus = ScreenSessionReleaseImage(session, imageOut);\n',
     '    releaseStatus = OS_EOK;\n',
     'an image that cannot be mapped is not given back'),
    # The changed rows of a display that shows a copy.
    ('console/console.c',
     '        change.Rows.First = 0;\n        change.Rows.Count = g_console.Framebuffer.Height;\n',
     '',
     'the first draw reports only the text rows as changed rows'),
    ('console/fb.c',
     '        if (drawn.Count == 0) {\n            drawn.First = top;\n        }\n',
     '        drawn.First = top;\n',
     'the changed rows begin at the last text row'),
    ('console/fb.c',
     '        drawn.Count += g_fontHeight;\n',
     '        drawn.Count = g_fontHeight;\n',
     'the changed rows are one text row at most'),
    ('reader.c',
     '        ScreenOutputRowsDrawn(&change);\n',
     '        if (change.Rows.Count != 0) {\n            ScreenOutputRowsDrawn(&change);\n        }\n',
     'changed rows without room wait for the next draw'),
    ('screen_session.c',
     '    if ((info.Features & __DISPLAY_FEATURE_UPDATE_ROWS) != 0) {',
     '    if (true) {',
     'changed rows are named without the feature bit'),
    ('screen_session.c',
     '#define __DISPLAY_FEATURE_UPDATE_ROWS (1ULL << 1)',
     '#define __DISPLAY_FEATURE_UPDATE_ROWS (1ULL << 0)',
     'changed rows are named by the wrong feature bit'),
    ('screen.c',
     '    image.RowCalls = session->Rows;\n',
     '',
     'no changed rows are named at all'),
    ('screen.c',
     '    if (rows->First < changed->First) {\n        changed->First = rows->First;\n    }\n',
     '',
     'the kept changed rows lose the ones above'),
    ('screen.c',
     '    if (rows->First + rows->Count > end) {\n        end = rows->First + rows->Count;\n    }\n',
     '',
     'the kept changed rows lose the ones below'),
    ('screen.c',
     '        __AddChangedRows(image, &sent->ChangedRows);\n',
     '',
     'changed rows without room are lost'),
    ('screen.c',
     '    g_output.Images[index].ChangedRows.Count = 0;\n',
     '',
     'changed rows are sent again and again'),
    ('screen.c',
     '    hidden->ChangedRows.Count = 0;\n',
     '',
     'changed rows are sent for an image off the screen'),
    ('screen.c',
     '        if (image->State == __SCREEN_IMAGE_SHOWN && image->Pixels == change->Pixels &&\n',
     '        if (image->State == __SCREEN_IMAGE_SHOWN &&\n',
     'changed rows are named for every image on the screen'),
    ('screen.c',
     '    } else if (image != NULL && image->State == __SCREEN_IMAGE_SHOWN) {\n        __AddChangedRows(',
     '    } else if (image != NULL) {\n        __AddChangedRows(',
     'changed rows are kept for an image that left the screen during the send'),
    ('screen.c',
     '        isLineNeeded      = image->RowsReport == __SCREEN_ROWS_REPORT_NONE;\n',
     '        isLineNeeded      = 1;\n',
     'every failed call for changed rows is logged'),
    ('screen.c',
     '        image->RowsReport = __SCREEN_ROWS_REPORT_NONE;\n    } else',
     '    } else',
     'only the first failed call for changed rows is ever logged'),
    ('screen.c',
     '        status = ScreenSessionUpdateRows(\n            image.DriverId,\n            &image.Session,\n'
     '            &image.Reference,\n            image.ChangedRows.First,\n            image.ChangedRows.Count\n        );\n',
     '        usched_mtx_lock(&g_output.Lock);\n'
     '        status = ScreenSessionUpdateRows(\n            image.DriverId,\n            &image.Session,\n'
     '            &image.Reference,\n            image.ChangedRows.First,\n            image.ChangedRows.Count\n        );\n'
     '        usched_mtx_unlock(&g_output.Lock);\n',
     'changed rows are sent with the lock held'),
)


def generate_contracts(output):
    # Generated the same way the build does. Only the headers are used: the
    # test fakes the calls the generated client and server sources would make.
    generated = output / 'generated'
    generated.mkdir(exist_ok=True)
    for contract in CONTRACTS:
        subprocess.run(['python3', str(ROOT / 'librt/libgracht/generator/parser.py'),
                        '--service', str(contract), '--out', str(generated),
                        '--lang-c', '--client'], check=True, capture_output=True)
    for contract in SERVED_CONTRACTS:
        subprocess.run(['python3', str(ROOT / 'librt/libgracht/generator/parser.py'),
                        '--service', str(contract), '--out', str(generated),
                        '--lang-c', '--server'], check=True, capture_output=True)
    return generated


def host_flags():
    command = [os.environ.get('CC', 'clang'), '-std=c11', '-DVALI', '-DTESTING',
               '-DSERVICEAPI=static inline', '-DSERVICEABI=',
               '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
               '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-g']
    for include in ('testing/include', 'librt/libos/include', 'librt/libddk/system/include',
                    'librt/libds/include'):
        command += ['-I', str(ROOT / include)]
    command += ['-idirafter', str(ROOT / 'librt/libc/include')]
    return command


def build_libds(output):
    compiler = [os.environ.get('CC', 'clang'), '-std=gnu11',
                '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-g',
                '-I', str(LIBDS / 'include')]
    objects = []
    for source in (LIBDS_SOURCE,) + LIBDS_TABLE_SOURCES:
        warnings = ['-Wall', '-Wextra', '-Werror'] if source == LIBDS_SOURCE else ['-w']
        target = output / (Path(source).stem + '.o')
        subprocess.run(compiler + warnings + ['-c', str(LIBDS / source), '-o', str(target)],
                       check=True)
        objects.append(str(target))
    return objects


def build(source_directory, output, libds, generated):
    flags = host_flags()
    flags += ['-I', str(source_directory), '-I', str(source_directory / 'console')]
    test_source = str(ROOT / 'testing/syslogd_test.c')
    console = output / 'syslogd_console'
    reader = output / 'syslogd_reader'
    serial = output / 'syslogd_serial'
    # The generated headers are not held to the warning rules of syslogd.
    # main.c reads the capabilities of a caller, which only an identity of Vali has.
    subprocess.run(flags + ['-pthread', '-DMOLLENOS', '-I', str(ROOT / 'librt/libgracht/include'),
                            '-isystem', str(generated), test_source] +
                   [str(source_directory / source) for source in CONSOLE_SOURCES] +
                   libds + ['-o', str(console)], check=True)
    subprocess.run(flags + ['-DSYSLOGD_TEST_READER', '-I', str(ROOT / 'librt/libgracht/include'),
                            '-isystem', str(generated), test_source] +
                   [str(source_directory / source) for source in READER_SOURCES] +
                   ['-o', str(reader)], check=True)
    # The generated headers are not held to the warning rules of syslogd.
    subprocess.run(flags + ['-I', str(ROOT / 'librt/libgracht/include'), '-isystem', str(generated),
                            str(ROOT / 'testing/syslogd_serial_test.c')] +
                   [str(source_directory / source) for source in SERIAL_SOURCES] +
                   ['-o', str(serial)], check=True)
    return console, reader, serial


def configure_display(source_directory, build_directory):
    """Prepares the build of the service with a display driver (testing/syslogd). The
    function type check of UBSan is left out, because the Gracht runtime calls its link
    functions through a pointer of another type."""
    sanitizers = ('-fsanitize=address,undefined -fno-sanitize=function '
                  '-fno-sanitize-recover=all -fno-omit-frame-pointer')
    subprocess.run(['cmake', '-S', str(DISPLAY_HARNESS), '-B', str(build_directory),
                    '-DCMAKE_BUILD_TYPE=Debug', '-DCMAKE_C_COMPILER=' + os.environ.get('CC', 'clang'),
                    '-DCMAKE_C_FLAGS=' + sanitizers, '-DSYSLOGD_DIR=' + str(source_directory)],
                   check=True, stdout=subprocess.DEVNULL)


def build_display(build_directory):
    subprocess.run(['cmake', '--build', str(build_directory), '--target', 'syslogd-display-test', '-j4'],
                   check=True, stdout=subprocess.DEVNULL)
    return build_directory / 'syslogd-display-test'


def run(binaries, capture):
    for binary in binaries:
        try:
            result = subprocess.run([str(binary)], capture_output=capture, timeout=60)
        except subprocess.TimeoutExpired:
            # A lock that is never given back shows as a binary that never ends.
            return False
        if result.returncode != 0:
            return False
    return True


def cross_compile(output, generated):
    compiler = os.environ.get('VALI_CLANG', '/usr/local/valicc/bin/clang')
    if not Path(compiler).exists():
        print('Vali compiler not found, cross-compilation skipped:', compiler, flush=True)
        return
    includes = ['-isystem', str(generated)]
    for include in ('librt/libc/include', 'librt/libos/include', 'librt/libddk/system/include',
                    'librt/libds/include', 'librt/libgracht/include', 'services/syslogd',
                    'services/syslogd/console'):
        includes += ['-I', str(ROOT / include)]
    for arch in ('i386', 'amd64', 'aarch64'):
        flags = [compiler, '--target=' + arch + '-uml-vali', '-std=gnu11', '-fms-extensions',
                 '-ffreestanding', '-nostdlibinc', '-DMOLLENOS', '-O2', '-Wall', '-Wextra', '-Werror']
        if arch == 'aarch64':
            flags += ['-march=armv8-a', '-mno-outline-atomics']
        for source in CONSOLE_SOURCES + SERIAL_SOURCES + SCREEN_SOURCES:
            subprocess.run(flags + includes + ['-c', str(SYSLOGD / source),
                           '-o', str(output / (Path(source).stem + '.o'))], check=True)
        print('syslogd production compilation:', arch, 'passed', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='vali-syslogd-') as directory:
        output = Path(directory)
        generated = generate_contracts(output)
        cross_compile(output, generated)
        libds = build_libds(output)
        display = output / 'display'
        configure_display(SYSLOGD, display)
        binaries = build(SYSLOGD, output, libds, generated) + (build_display(display),)
        if not run(binaries, capture=False):
            raise RuntimeError('syslogd tests failed')
        if not args.mutation_check:
            return
        mutant = output / 'mutant'
        shutil.copytree(SYSLOGD, mutant)
        display = output / 'mutant-display'
        configure_display(mutant, display)
        for name, before, after, reason in MUTATIONS:
            text = (SYSLOGD / name).read_text()
            assert text.count(before) == 1, before
            # The file is put back after each mutation, so the build only compiles what
            # changed. The service with a display is only built for what the other
            # binaries do not see.
            (mutant / name).write_text(text.replace(before, after))
            if (run(build(mutant, output, libds, generated), capture=True) and
                    run((build_display(display),), capture=True)):
                raise RuntimeError('Undetected regression: ' + reason)
            (mutant / name).write_text(text)
            print('Rejected mutation: ' + reason, flush=True)


if __name__ == '__main__':
    main()
