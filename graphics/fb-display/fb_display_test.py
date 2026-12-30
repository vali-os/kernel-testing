#!/usr/bin/env python3
"""Host regression and mutation tests of modules/graphics/fb-display, the display on the
framebuffer that the firmware set up.

Builds the sources of the module unchanged with Clang, AddressSanitizer and
UndefinedBehaviorSanitizer:

- framebuffer: framebuffer.c, the modes the module takes and the copy of pixels.
- storage: storage.c, the images and their tokens.
- module: the whole module with its worker, the handle service it shares with the other
  graphics modules (modules/graphics/session-handle) and the real display-common, except
  the part that serves the contract on a Gracht server. The jobs and the clock are those
  of testing/syslogd/jobs.c, so no test depends on the time of the host.
- images: which images get the module. modules/graphics/CMakeLists.txt runs in CMake's
  script mode, once for each platform. Only one of the two display modules may be in an
  image, and the images of the Raspberry Pi have bcm-display.

When the Vali compiler exists (VALICC, default /usr/local/valicc), the sources are also
compiled for i386, AMD64 and AArch64.

--mutation-check puts each fault below into a copy of the sources and checks that the
test named for it fails. The tree is only read. Set FB_DISPLAY_TEST_VERBOSE to see the
log lines of the module.
"""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
GRAPHICS = ROOT / 'modules/graphics'
MODULE = GRAPHICS / 'fb-display'
JOBS = ROOT / 'testing/syslogd'

MODULE_SOURCES = ('framebuffer.c', 'storage.c', 'service.c', 'session_handle.c')
# protocol.c and requests.c serve the contract. module_host.c stands in for them.
DISPLAY_SOURCES = ('service.c', 'session.c', 'image.c', 'state.c', 'console.c', 'render.c')

# The calls of module_host.c that go on to the real one.
WRAPPED = ('BootVideoQuery', 'BootVideoMapFramebuffer', 'FbDisplayFramebufferWrite', 'usched_job_queue')

CLIENT_PROTOCOLS = ('syslog.gr', 'device.gr', 'process.gr', 'file.gr', 'contracts/filesystem.gr',
                    'contracts/usbhost.gr')
SERVER_PROTOCOLS = ('contracts/driver.gr', 'contracts/display.gr')

TESTS = ('framebuffer', 'storage', 'module', 'images')

# Each fault: the file, the text to replace (found exactly once), the new text, and the
# test that must fail. The file CMakeLists.txt is the one of modules/graphics.
MUTATIONS = {
    'text-mode-accepted': {
        'file': 'framebuffer.c',
        'old': 'if (video->Type != OSBOOTVIDEO_FRAMEBUFFER) {',
        'new': 'if (video->Type == OSBOOTVIDEO_NONE) {',
        'fails': 'framebuffer',
    },
    'no-framebuffer-accepted': {
        'file': 'framebuffer.c',
        'old': 'if (video->Type != OSBOOTVIDEO_FRAMEBUFFER) {',
        'new': 'if (video->Type == OSBOOTVIDEO_TTY) {',
        'fails': 'framebuffer',
    },
    '16-bits-accepted': {
        'file': 'framebuffer.c',
        'old': 'if (video->DepthBits != __BITS_PER_PIXEL) {',
        'new': 'if (video->DepthBits > __BITS_PER_PIXEL) {',
        'fails': 'framebuffer',
    },
    'any-color-size-accepted': {
        'file': 'framebuffer.c',
        'old': ' && (color->Mask == __COLOR_MASK || color->Mask == __COLOR_BITS);',
        'new': ';',
        'fails': 'framebuffer',
    },
    'bios-masks-refused': {
        'file': 'framebuffer.c',
        'old': '(color->Mask == __COLOR_MASK || color->Mask == __COLOR_BITS)',
        'new': 'color->Mask == __COLOR_MASK',
        'fails': 'framebuffer',
    },
    'green-place-ignored': {
        'file': 'framebuffer.c',
        'old': '    if (!__IsColorAt(&video->Green, __GREEN_POSITION)) {\n        return false;\n    }\n',
        'new': '    (void)__GREEN_POSITION;\n',
        'fails': 'framebuffer',
    },
    'other-order-refused': {
        'file': 'framebuffer.c',
        'old': '        *pixelsOut = FbDisplayPixelsXbgr;\n        return true;\n',
        'new': '        return false;\n',
        'fails': 'framebuffer',
    },
    'orders-mixed-up': {
        'file': 'framebuffer.c',
        'old': '        *pixelsOut = FbDisplayPixelsXbgr;\n',
        'new': '        *pixelsOut = FbDisplayPixelsXrgb;\n',
        'fails': 'framebuffer',
    },
    'empty-width-accepted': {
        'file': 'framebuffer.c',
        'old': '    if (video->Width == 0 || video->Height == 0 ||\n',
        'new': '    if (video->Height == 0 ||\n',
        'fails': 'framebuffer',
    },
    'empty-height-accepted': {
        'file': 'framebuffer.c',
        'old': '    if (video->Width == 0 || video->Height == 0 ||\n',
        'new': '    if (video->Width == 0 ||\n',
        'fails': 'framebuffer',
    },
    'width-past-32-bits-accepted': {
        'file': 'framebuffer.c',
        'old': '        video->Width > FB_DISPLAY_MAX_IMAGE_BYTES / DISPLAY_BYTES_PER_PIXEL ||\n',
        'new': '        (uint32_t)video->Width > FB_DISPLAY_MAX_IMAGE_BYTES / DISPLAY_BYTES_PER_PIXEL ||\n',
        'fails': 'framebuffer',
    },
    'mode-larger-than-an-image-accepted': {
        'file': 'framebuffer.c',
        'old': '        video->Height > FB_DISPLAY_MAX_IMAGE_BYTES / (video->Width * DISPLAY_BYTES_PER_PIXEL) ||\n',
        'new': '',
        'fails': 'framebuffer',
    },
    'short-rows-accepted': {
        'file': 'framebuffer.c',
        'old': '        video->BytesPerScanline < video->Width * DISPLAY_BYTES_PER_PIXEL ||\n',
        'new': '',
        'fails': 'framebuffer',
    },
    'other-order-logged': {
        'file': 'main.c',
        'old': 'g_device.Framebuffer.Pixels == FbDisplayPixelsXrgb ?',
        'new': 'g_device.Framebuffer.Pixels != FbDisplayPixelsXrgb ?',
        'fails': 'module',
    },
    'long-rows-accepted': {
        'file': 'framebuffer.c',
        'old': ' ||\n        video->BytesPerScanline > FB_DISPLAY_MAX_FRAMEBUFFER_BYTES / video->Height) {',
        'new': ') {',
        'fails': 'framebuffer',
    },
    'long-rows-checked-with-an-overflow': {
        'file': 'framebuffer.c',
        'old': 'video->BytesPerScanline > FB_DISPLAY_MAX_FRAMEBUFFER_BYTES / video->Height) {',
        'new': 'video->BytesPerScanline * video->Height > FB_DISPLAY_MAX_FRAMEBUFFER_BYTES) {',
        'fails': 'framebuffer',
    },
    'padded-rows-refused': {
        'file': 'framebuffer.c',
        'old': 'video->BytesPerScanline > FB_DISPLAY_MAX_FRAMEBUFFER_BYTES / video->Height) {',
        'new': 'video->BytesPerScanline > FB_DISPLAY_MAX_IMAGE_BYTES / video->Height) {',
        'fails': 'framebuffer',
    },
    'colors-never-exchanged': {
        'file': 'framebuffer.c',
        'old': 'if (framebuffer->Pixels == FbDisplayPixelsXrgb) {',
        'new': 'if (framebuffer->Pixels == FbDisplayPixelsXrgb || true) {',
        'fails': 'framebuffer',
    },
    'colors-always-exchanged': {
        'file': 'framebuffer.c',
        'old': 'if (framebuffer->Pixels == FbDisplayPixelsXrgb) {',
        'new': 'if (false) {',
        'fails': 'framebuffer',
    },
    'high-byte-lost': {
        'file': 'framebuffer.c',
        'old': 'pixel & 0xFF00FF00U',
        'new': 'pixel & 0x0000FF00U',
        'fails': 'framebuffer',
    },
    'framebuffer-stride-ignored': {
        'file': 'framebuffer.c',
        'old': 'framebuffer->Address + row * framebuffer->Stride;',
        'new': 'framebuffer->Address + row * rowBytes;',
        'fails': 'framebuffer',
    },
    'image-stride-ignored': {
        'file': 'framebuffer.c',
        'old': '(size_t)row * picture->Stride;',
        'new': '(size_t)row * rowBytes;',
        'fails': 'framebuffer',
    },
    'bytes-past-the-pixels-written': {
        'file': 'framebuffer.c',
        'old': '            memset(target, 0, rowBytes);\n',
        'new': '            memset(target, 0, framebuffer->Stride);\n',
        'fails': 'framebuffer',
    },
    'rows-from-the-top': {
        'file': 'framebuffer.c',
        'old': 'for (row = firstRow; row <',
        'new': 'for (row = 0; row <',
        'fails': 'framebuffer',
    },
    'last-row-missing': {
        'file': 'framebuffer.c',
        'old': 'row < firstRow + rowCount; row++) {',
        'new': 'row + 1U < firstRow + rowCount; row++) {',
        'fails': 'framebuffer',
    },
    # storage.c
    'image-not-in-whole-pages': {
        'file': 'storage.c',
        'old': 'image->Size = ((size + pageSize - 1U) / pageSize) * pageSize;',
        'new': 'image->Size = size + (pageSize & 0U);',
        'fails': 'storage',
    },
    'image-not-cleared': {
        'file': 'storage.c',
        'old': 'SHM_COMMIT | SHM_CLEAN,',
        'new': 'SHM_COMMIT,',
        'fails': 'storage',
    },
    'wide-receiver-cut-off': {
        'file': 'storage.c',
        'old': 'if (receiver == UUID_INVALID || receiver > UINT32_MAX) {',
        'new': 'if (receiver == UUID_INVALID) {',
        'fails': 'storage',
    },
    'client-token-for-everybody': {
        'file': 'storage.c',
        'old': 'GrantTokenTargetTypeSpecific, (uuid_t)receiver, &image->Token);',
        'new': 'GrantTokenTargetTypeAny, UUID_INVALID, &image->Token);',
        'fails': 'storage',
    },
    'part-of-a-token-given': {
        'file': 'storage.c',
        'old': '    status = OSGrantTokenCreate(image->Memory.ID, &options, &token);\n',
        'new': '    status = OSGrantTokenCreate(image->Memory.ID, &options, tokenOut);\n    token = *tokenOut;\n',
        'fails': 'storage',
    },
    'memory-kept-without-a-token': {
        'file': 'storage.c',
        'old': '        undoStatus = SHMRelease(&image->Memory);\n',
        'new': '        undoStatus = OS_EOK;\n',
        'fails': 'storage',
    },
    'token-kept-with-the-image-gone': {
        'file': 'storage.c',
        'old': '    if (image->State == FbDisplayImageLive) {\n',
        'new': '    if (false) {\n',
        'fails': 'storage',
    },
    'token-revoked-twice': {
        'file': 'storage.c',
        'old': '        image->State = FbDisplayImageTokenRevoked;\n',
        'new': '',
        'fails': 'storage',
    },
    'image-gone-with-a-failed-release': {
        'file': 'storage.c',
        'old': ('freeing an image of %llu bytes failed: %u", (unsigned long long)image->Size, status);\n'
                '        return status;\n'),
        'new': 'freeing an image of %llu bytes failed: %u", (unsigned long long)image->Size, status);\n',
        'fails': 'storage',
    },
    # service.c: when a list is shown.
    'list-shown-at-once': {
        'file': 'service.c',
        'old': 'state->ListState == FbDisplayListTimed && now >= state->ShowAt) {',
        'new': 'state->ListState != FbDisplayListNone) {',
        'fails': 'module',
    },
    'list-at-a-frame-shown-at-once': {
        'file': 'service.c',
        'old': '(now - device->StartedAt) * FB_DISPLAY_REFRESH_HZ / NSEC_PER_SEC;',
        'new': '((now - device->StartedAt) * FB_DISPLAY_REFRESH_HZ - 1U) / NSEC_PER_SEC;',
        'fails': 'module',
    },
    'frames-counted-from-the-request': {
        'file': 'service.c',
        'old': '        state->ShowAt = __NextFrame(device, now);\n',
        'new': '        (void)__NextFrame;\n        state->ShowAt = now + NSEC_PER_SEC / FB_DISPLAY_REFRESH_HZ;\n',
        'fails': 'module',
    },
    'frames-rounded': {
        'file': 'service.c',
        'old': 'device->StartedAt + (frame + 1U) * NSEC_PER_SEC / FB_DISPLAY_REFRESH_HZ;',
        'new': 'device->StartedAt + (frame + 1U) * (NSEC_PER_SEC / 1000U / FB_DISPLAY_REFRESH_HZ * 1000U);',
        'fails': 'module',
    },
    'second-list-replaces-the-first': {
        'file': 'service.c',
        'old': '    if (state->ListState != FbDisplayListNone) {\n        return OS_EBUSY;\n    }\n',
        'new': '',
        'fails': 'module',
    },
    'next-list-timed-from-before-the-copy': {
        'file': 'service.c',
        'old': '        now = __ShowList(device, now);\n',
        'new': '        (void)__ShowList(device, now);\n',
        'fails': 'module',
    },
    'time-from-before-the-copy': {
        'file': 'service.c',
        'old': 'state->Sequence, shownAt);',
        'new': 'state->Sequence, now);',
        'fails': 'module',
    },
    'no-time-after-a-failed-clock': {
        'file': 'service.c',
        'old': '        shownAt = now;\n',
        'new': '        shownAt = 0;\n',
        'fails': 'module',
    },
    'reported-without-a-copy': {
        'file': 'service.c',
        'old': ('    FbDisplayFramebufferWrite(&device->Framebuffer, &state->Next, 0U, '
                'device->Framebuffer.Height);\n'),
        'new': '',
        'fails': 'module',
    },
    'list-shown-twice': {
        'file': 'service.c',
        'old': '    state->ListState = FbDisplayListNone;\n\n    status = FbDisplayReadClock',
        'new': '\n    status = FbDisplayReadClock',
        'fails': 'module',
    },
    'worker-not-woken-for-a-list': {
        'file': 'service.c',
        'old': '    state->ListState = FbDisplayListGiven;\n    device->WakeWorker();\n',
        'new': '    state->ListState = FbDisplayListGiven;\n',
        'fails': 'module',
    },
    'nothing-goes-on-after-a-list': {
        'file': 'service.c',
        'old': '    status = DisplayServiceCollect(device->Display);\n',
        'new': '    status = OS_EOK;\n',
        'fails': 'module',
    },
    'image-offset-ignored': {
        'file': 'service.c',
        'old': 'SHMBuffer(&image->Memory) + scanout->Description->Offset;',
        'new': 'SHMBuffer(&image->Memory);',
        'fails': 'module',
    },
    'timer-without-a-list': {
        'file': 'service.c',
        'old': ('    if (device->Output.ListState != FbDisplayListTimed) {\n        return false;\n    }\n'
                '    *untilOut = device->Output.ShowAt;\n'),
        'new': '    *untilOut = device->Output.ShowAt;\n',
        'fails': 'module',
    },
    'wait-for-the-list-without-a-timer': {
        'file': 'service.c',
        'old': '    *untilOut = device->Output.ShowAt;\n    return true;\n',
        'new': '    *untilOut = device->Output.ShowAt;\n    return false;\n',
        'fails': 'module',
    },
    # service.c: the named rows.
    'named-rows-not-copied': {
        'file': 'service.c',
        'old': '    if (state->ChangedCount != 0) {\n        FbDisplayFramebufferWrite(',
        'new': '    if (false) {\n        FbDisplayFramebufferWrite(',
        'fails': 'module',
    },
    'named-rows-copy-everything': {
        'file': 'service.c',
        'old': '&state->Shown, state->ChangedFirst, state->ChangedCount);',
        'new': '&state->Shown, 0U, device->Framebuffer.Height);',
        'fails': 'module',
    },
    'named-rows-copied-again': {
        'file': 'service.c',
        'old': 'state->ChangedFirst, state->ChangedCount);\n        state->ChangedCount = 0;\n',
        'new': 'state->ChangedFirst, state->ChangedCount);\n',
        'fails': 'module',
    },
    'named-rows-land-on-the-next-list': {
        'file': 'service.c',
        'old': '    state->Shown = state->Next;\n    state->ChangedCount = 0;\n',
        'new': '    state->Shown = state->Next;\n',
        'fails': 'module',
    },
    'named-rows-of-the-old-picture': {
        'file': 'service.c',
        'old': '    state->Shown = state->Next;\n',
        'new': '    if (state->Shown.Pixels == NULL) {\n        state->Shown = state->Next;\n    }\n',
        'fails': 'module',
    },
    'named-rows-lose-the-ones-below': {
        'file': 'service.c',
        'old': ('        if (state->ChangedFirst + state->ChangedCount > end) {\n'
                '            end = state->ChangedFirst + state->ChangedCount;\n        }\n'),
        'new': '',
        'fails': 'module',
    },
    'named-rows-lose-the-ones-above': {
        'file': 'service.c',
        'old': ('        if (state->ChangedFirst < firstRow) {\n            firstRow = state->ChangedFirst;\n'
                '        }\n'),
        'new': '',
        'fails': 'module',
    },
    'worker-not-woken-for-rows': {
        'file': 'service.c',
        'old': '    state->ChangedCount = end - firstRow;\n    device->WakeWorker();\n',
        'new': '    state->ChangedCount = end - firstRow;\n',
        'fails': 'module',
    },
    'named-rows-wait-for-the-list': {
        'file': 'service.c',
        'old': '    if (state->ChangedCount != 0) {\n        FbDisplayFramebufferWrite(',
        'new': ('    if (state->ChangedCount != 0 && state->ListState == FbDisplayListNone) {\n'
                '        FbDisplayFramebufferWrite('),
        'fails': 'module',
    },
    # service.c: what the clients are told.
    'another-backend-kind': {
        'file': 'service.c',
        'old': '.Backend = DisplayBackendFirmware,',
        'new': '.Backend = DisplayBackendTest,',
        'fails': 'module',
    },
    'rows-call-not-offered': {
        'file': 'service.c',
        'old': '    .Present = __Present,\n    .UpdateRows = __UpdateRows\n',
        'new': '    .Present = __Present,\n    .UpdateRows = (void*)__UpdateRows == NULL ? __UpdateRows : NULL\n',
        'fails': 'module',
    },
    'rate-in-hertz': {
        'file': 'service.c',
        'old': '.RefreshRate = FB_DISPLAY_REFRESH_HZ * 1000U,',
        'new': '.RefreshRate = FB_DISPLAY_REFRESH_HZ,',
        'fails': 'module',
    },
    # session_handle.c
    'dead-client-keeps-its-session': {
        'file': 'session_handle.c',
        'old': '    status = DisplayServiceSessionHandleClosed(device->Display, resourceId);\n',
        'new': '    (void)resourceId;\n    status = OS_EOK;\n',
        'fails': 'module',
    },
    # main.c: the start.
    'syslogd-stopped-before-the-service': {
        'file': 'main.c',
        'old': ('    status = FbDisplayServiceStart(&g_device);\n'
                '    if (status != OS_EOK) {\n        return status;\n    }\n'
                '    status = __InhibitSysLog();\n'),
        'new': ('    status = __InhibitSysLog();\n    if (status != OS_EOK) {\n        return status;\n    }\n'
                '    status = FbDisplayServiceStart(&g_device);\n'),
        'fails': 'module',
    },
    'syslogd-not-stopped': {
        'file': 'main.c',
        'old': '    status = __InhibitSysLog();\n',
        'new': '    (void)__InhibitSysLog;\n',
        'fails': 'module',
    },
    'syslogd-stays-stopped-after-a-failed-start': {
        'file': 'main.c',
        'old': '    g_stage = __StageStopped;\n    __UninhibitSysLog();\n',
        'new': '    g_stage = __StageStopped;\n',
        'fails': 'module',
    },
    'syslogd-stays-stopped-after-a-lost-answer': {
        'file': 'main.c',
        'old': ('    g_sysLog = __SysLogAsked;\n'
                '    status = __GrachtAwaitCompleted(GetGrachtClient(), &message.base, GRACHT_AWAIT_ASYNC);\n'
                '    if (status != OS_EOK) {\n'),
        'new': ('    status = __GrachtAwaitCompleted(GetGrachtClient(), &message.base, GRACHT_AWAIT_ASYNC);\n'
                '    if (status == OS_EOK) {\n        g_sysLog = __SysLogAsked;\n    }\n'
                '    if (status != OS_EOK) {\n'),
        'fails': 'module',
    },
    'syslogd-stays-stopped-after-the-unload': {
        'file': 'main.c',
        'old': '    __StopService();\n    __UninhibitSysLog();\n',
        'new': '    __StopService();\n',
        'fails': 'module',
    },
    'syslogd-started-without-a-stop': {
        'file': 'main.c',
        'old': '    if (g_sysLog != __SysLogAsked) {\n        return;\n    }\n',
        'new': '',
        'fails': 'module',
    },
    'refusal-of-syslogd-ignored': {
        'file': 'main.c',
        'old': '    return answer;\n',
        'new': '    return OS_EOK;\n',
        'fails': 'module',
    },
    'failed-call-to-syslogd-ignored': {
        'file': 'main.c',
        'old': '    status = __GrachtAwaitCompleted(GetGrachtClient(), &message.base, GRACHT_AWAIT_ASYNC);\n',
        'new': ('    status = gracht_client_await(GetGrachtClient(), &message.base, GRACHT_AWAIT_ASYNC) == '
                '0 ? OS_EOK : OS_EUNKNOWN;\n'),
        'fails': 'module',
    },
    'failed-announcement-ignored': {
        'file': 'main.c',
        'old': '    return __AnnounceProtocol();\n',
        'new': '    (void)__AnnounceProtocol();\n    return OS_EOK;\n',
        'fails': 'module',
    },
    'missing-mapping-ignored': {
        'file': 'main.c',
        'old': '    if (g_device.Framebuffer.Address == NULL) {\n',
        'new': '    if (false) {\n',
        'fails': 'module',
    },
    'mapped-before-the-check': {
        'file': 'main.c',
        'old': '    status = FbDisplayFramebufferCheck(&video, &g_device.Framebuffer);\n',
        'new': ('    (void)BootVideoMapFramebuffer();\n'
                '    status = FbDisplayFramebufferCheck(&video, &g_device.Framebuffer);\n'),
        'fails': 'module',
    },
    'second-device-starts-again': {
        'file': 'main.c',
        'old': '    if (g_stage != __StageWaiting) {\n',
        'new': '    if (g_stage == __StageStopped) {\n',
        'fails': 'module',
    },
    'start-after-the-unload': {
        'file': 'main.c',
        'old': '    usched_mtx_lock(&g_lock);\n    g_stage = __StageStopped;\n',
        'new': '    usched_mtx_lock(&g_lock);\n    g_stage = __StageWaiting;\n',
        'fails': 'module',
    },
    'protocol-told-before-the-start': {
        'file': 'main.c',
        'old': 'serving = g_stage == __StageServing && g_device.DeviceId == deviceId;',
        'new': 'serving = g_device.DeviceId == deviceId || deviceId != 0;',
        'fails': 'module',
    },
    # main.c: the worker and the unload.
    'worker-gives-up-after-a-failed-clock': {
        'file': 'main.c',
        'old': '            __SleepForRetry();\n            __WakeWorker();\n',
        'new': '            __SleepForRetry();\n            timed = false;\n',
        'fails': 'module',
    },
    'worker-never-sleeps': {
        'file': 'main.c',
        'old': '    g_signal.WakeRequested = false;\n',
        'new': '',
        'fails': 'module',
    },
    'wake-before-the-wait-lost': {
        'file': 'main.c',
        'old': '    while (!g_signal.WakeRequested) {\n',
        'new': '    g_signal.WakeRequested = false;\n    while (!g_signal.WakeRequested) {\n',
        'fails': 'module',
    },
    'unload-gives-up-while-a-list-waits': {
        'file': 'main.c',
        'old': '            FbDisplayServiceStep(&g_device, now);\n        } else {',
        'new': '            (void)now;\n        } else {',
        'fails': 'module',
    },
    'worker-not-joined': {
        'file': 'main.c',
        'old': '    if (__JoinJob(&g_worker, "worker") != OS_EOK ||\n        __JoinJob',
        'new': '    if (__JoinJob',
        'fails': 'module',
    },
    'worker-not-cancelled': {
        'file': 'main.c',
        'old': 'if (g_worker != UUID_INVALID && usched_job_cancel(g_worker) != 0) {',
        'new': 'if (false) {',
        'fails': 'module',
    },
    'registration-kept-after-the-unload': {
        'file': 'main.c',
        'old': '    SessionHandleServiceClose(&g_device.SessionHandles);\n',
        'new': '',
        'fails': 'module',
    },
    # modules/graphics/CMakeLists.txt.
    'module-in-every-image': {
        'file': 'CMakeLists.txt',
        'old': 'else ()\n    add_subdirectory(fb-display)\nendif ()',
        'new': 'endif ()\nadd_subdirectory(fb-display)',
        'fails': 'images',
    },
    'module-in-no-image': {
        'file': 'CMakeLists.txt',
        'old': 'else ()\n    add_subdirectory(fb-display)\nendif ()',
        'new': 'endif ()',
        'fails': 'images',
    },
}


def generate(output):
    """Generates the contract headers with the generator of the tree."""
    generated = output / 'generated'
    generated.mkdir()
    for names, side in ((CLIENT_PROTOCOLS, '--client'), (SERVER_PROTOCOLS, '--server')):
        for name in names:
            subprocess.run([sys.executable, str(ROOT / 'librt/libgracht/generator/parser.py'),
                            '--service', str(ROOT / 'protocols' / name), '--out', str(generated),
                            '--lang-c', side], check=True, capture_output=True)
    return generated


def host_flags(module, generated):
    flags = [os.environ.get('CC', 'clang'), '-std=c11', '-g', '-O1', '-fms-extensions', '-D_DEFAULT_SOURCE',
             '-Derrno_t=int', '-DSERVICEAPI=static inline', '-DSERVICEABI=', '-UNDEBUG',
             '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
             '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-fno-omit-frame-pointer',
             # The Vali headers of these names come before the host's own and before the
             # stand-in in testing/include.
             '-include', 'time.h', '-include', str(ROOT / 'librt/libc/include/ioset.h')]
    # testing/graphics comes last, as its directory display would hide display/backend.h.
    for include in (HERE, JOBS, ROOT / 'testing/include', module,
                    ROOT / 'librt/libddk/display/include', ROOT / 'librt/libddk/session-handle/include',
                    ROOT / 'librt/libddk/graphics/include', ROOT / 'librt/libos/include', ROOT / 'librt/libddk/system/include',
                    ROOT / 'librt/libgracht/include', HERE.parent):
        flags += ['-I', str(include)]
    return flags + ['-isystem', str(generated), '-idirafter', str(ROOT / 'librt/libc/include')]


def sources_of(test, module):
    """The sources of a test, and its extra flags."""
    memory = [HERE / 'memory_host.c', HERE / (test + '_test.c')]
    if test != 'module':
        return memory + [module / (test + '.c')], []
    return (memory + [HERE / 'module_host.c', HERE.parent / 'handle_host.c', JOBS / 'jobs.c',
                      ROOT / 'librt/libddk/session-handle/service.c'] +
            [module / name for name in MODULE_SOURCES] +
            [ROOT / 'librt/libddk/display' / name for name in DISPLAY_SOURCES],
            # ddk/convert/device.h, which main.c includes, needs libusb and libds, compares an
            # int with a count and has functions that main.c does not use.
            ['-pthread', '-Wno-sign-compare', '-Wno-unused-function',
             '-I', str(ROOT / 'librt/libusb/include'), '-I', str(ROOT / 'librt/libds/include')] +
            ['-Wl,--wrap=' + name for name in WRAPPED])


def run_binary(test, module, generated, output):
    sources, extra = sources_of(test, module)
    binary = output / (test + '_test')
    build = subprocess.run(host_flags(module, generated) + extra + [str(source) for source in sources] +
                           ['-o', str(binary)], capture_output=True, text=True)
    if build.returncode != 0:
        raise RuntimeError('building ' + test + ' failed:\n' + build.stderr)
    try:
        # Only a hang ends here. The tests themselves take less than a second.
        return subprocess.run([str(binary)], capture_output=True, text=True, timeout=120)
    except subprocess.TimeoutExpired:
        return subprocess.CompletedProcess([str(binary)], 1, '', 'the test did not end')


def modules_of(platform, cmake_file, output):
    """The directories that modules/graphics/CMakeLists.txt adds for a platform."""
    script = output / 'list_modules.cmake'
    script.write_text('function(add_subdirectory NAME)\n    message(STATUS "module:${NAME}")\nendfunction()\n'
                      'include("' + str(cmake_file) + '")\n')
    listing = subprocess.run(['cmake', '-DVALI_PLATFORM=' + platform, '-P', str(script)],
                             check=True, capture_output=True, text=True).stdout
    return [line.split('module:')[1] for line in listing.splitlines() if 'module:' in line]


def check_images(cmake_file, output):
    """Every image has exactly one display module, and only the Raspberry Pi bcm-display."""
    raspberry = modules_of('rpi', cmake_file, output)
    generic = modules_of('generic', cmake_file, output)
    deploys = (MODULE / 'CMakeLists.txt').read_text()
    if raspberry.count('bcm-display') != 1 or 'fb-display' in raspberry:
        return 'the Raspberry Pi image has the modules ' + ', '.join(raspberry)
    if generic.count('fb-display') != 1 or 'bcm-display' in generic:
        return 'the other images have the modules ' + ', '.join(generic)
    if 'deploy_file_to_initrd(fb-display "modules" fb-display.yaml)' not in deploys:
        return 'the manifest is not in the image'

    # Nothing else in the build may bring the module into an image.
    listing = subprocess.run(['git', '-C', str(ROOT), 'grep', '--untracked', '-l', 'fb-display', '--',
                              '*CMakeLists.txt', '*.cmake', 'cmake/*', 'boot/*'],
                             capture_output=True, text=True).stdout.split()
    others = set(listing) - {'modules/graphics/CMakeLists.txt', 'modules/graphics/fb-display/CMakeLists.txt'}
    return 'fb-display is named in ' + ', '.join(sorted(others)) if others else None


def run_test(test, module, cmake_file, generated, output):
    """Returns None when the test passes, otherwise what it said."""
    if test == 'images':
        return check_images(cmake_file, output)
    result = run_binary(test, module, generated, output)
    return None if result.returncode == 0 else result.stdout + result.stderr


def cross_compile(generated, output):
    compiler = Path(os.environ.get('VALICC', '/usr/local/valicc')) / 'bin/clang'
    if not compiler.exists():
        print('Vali compiler not found, cross-compilation skipped:', compiler, flush=True)
        return
    includes = ['-isystem', str(generated)]
    for include in ('librt/libc/include', 'librt/libos/include', 'librt/libddk/system/include', 'librt/libds/include',
                    'librt/libusb/include', 'librt/libgracht/include', 'librt/libddk/display/include',
                    'librt/libddk/session-handle/include', 'modules/graphics/fb-display'):
        includes += ['-I', str(ROOT / include)]
    for arch in ('i386', 'amd64', 'aarch64'):
        flags = [str(compiler), '--target=' + arch + '-uml-vali', '-std=gnu11', '-fms-extensions',
                 '-ffreestanding', '-nostdlibinc', '-DMOLLENOS', '-O2', '-Wall', '-Wextra', '-Werror']
        if arch == 'aarch64':
            flags += ['-march=armv8-a', '-mno-outline-atomics']
        for source in MODULE_SOURCES + ('main.c',):
            # ddk/convert/device.h is not held to the warnings of the module.
            extra = []
            if source == 'main.c':
                extra = ['-Wno-sign-compare', '-Wno-unused-function', '-Wno-unused-parameter']
            subprocess.run(flags + includes + extra + ['-c', str(MODULE / source), '-o', str(output / 'cross.o')],
                           check=True)
        print('fb-display production compilation:', arch, 'passed', flush=True)


def mutation_check(generated, work):
    for name, mutation in MUTATIONS.items():
        is_list = mutation['file'] == 'CMakeLists.txt'
        copy = work / ('mutant-' + name)
        shutil.copytree(MODULE, copy)
        cmake_file = copy / 'graphics.cmake'
        shutil.copyfile(GRAPHICS / 'CMakeLists.txt', cmake_file)
        target = cmake_file if is_list else copy / mutation['file']
        text = target.read_text()
        if text.count(mutation['old']) != 1:
            raise RuntimeError(name + ': the text is not there exactly once')
        target.write_text(text.replace(mutation['old'], mutation['new']))
        if run_test(mutation['fails'], copy, cmake_file, generated, copy) is None:
            raise RuntimeError('Undetected regression: ' + name)
        print('Rejected mutation:', name, '(' + mutation['fails'] + ')', flush=True)
        shutil.rmtree(copy)
    print('All', len(MUTATIONS), 'mutations rejected', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='vali-fb-display-') as directory:
        work = Path(directory)
        generated = generate(work)
        cross_compile(generated, work)
        for test in TESTS:
            failure = run_test(test, MODULE, GRAPHICS / 'CMakeLists.txt', generated, work)
            if failure is not None:
                raise RuntimeError('fb-display ' + test + ' test failed:\n' + failure)
            print('fb-display', test, 'test passed', flush=True)
        if args.mutation_check:
            mutation_check(generated, work)


if __name__ == '__main__':
    main()
