#!/usr/bin/env python3
"""Host regression and mutation tests for bcm-display hardware and module code.

Compiles the BCM2711 backend, BCM2712 backend, AVI/mode helpers and module
storage.c directly with Clang, AddressSanitizer and UndefinedBehaviorSanitizer.
The module's platform.c, service.c, interrupt.c, render.c, render_wait.c,
record_futex.c and session_handle.c, and the handle service it shares with
the V3D module (modules/graphics/session-handle), are built unchanged against
the stand-ins of module_host.c, once with module_test.c, once with
render_test.c and once with session_handle_test.c. modes_test.c starts the
output of both backends in modes from 640x480 to 3840x2160. hotplug_test.c reads
the hot plug state of both backends. detect_test.c runs the module's detect.c and
edid_read.c with the EDID library and the limits against the monitor and the I2C
driver of monitor_host.c. start_test.c includes the module's main.c and checks the
start and the unload around the detection job, and the rounds in which that job looks
for a change of the monitor. switch_test.c runs the module with the
real display-common, goes from one mode to another, and lets a monitor come and go.
console_test.c runs the same with a console client next to the control client.
Their client headers (syslog,
deviced, the graphics and the I2C contract, the process service that
os/convert/grants.h needs and the services that ddk/convert.h needs) and the
server headers of main.c are made by the local gracht generator. Also checks AArch64 cross-compilation of the
hardware sources and of those module files when VALICC is available, and with llvm-objdump that the fast
handlers of interrupt.c reach nothing outside their page.
With --mutation-check, injects targeted faults into a temporary copy and
verifies that the named test fails for each fault.
"""

import argparse
import os
import re
import sys
from pathlib import Path
import shutil
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
BCM_DIR = ROOT / 'modules/graphics/bcm-display'
HANDLE_DIR = ROOT / 'modules/graphics/session-handle'
EDID_DIR = ROOT / 'modules/graphics/edid'
DISPLAY_DIR = ROOT / 'modules/graphics/display-common'

# The source directories a mutation can change ('tree'), bcm-display unless it
# names another.
TREES = {'bcm-display': BCM_DIR, 'session-handle': HANDLE_DIR, 'display-common': DISPLAY_DIR}

COMMON_FLAGS = [
    '-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
    '-fno-omit-frame-pointer', '-UNDEBUG',
    '-Wno-unused-parameter', '-fms-extensions',
    '-DSERVICEAPI=static inline', '-DSERVICEABI=',
]

MODULE_SOURCES = [
    'module/platform.c',
    'module/service.c',
    'module/interrupt.c',
    'module/render.c',
    'module/render_wait.c',
    'module/record_futex.c',
    'module/session_handle.c',
]

# The module's detection, with the files it needs of the hardware library and of
# the EDID library.
DETECT_SOURCES = [
    'module/detect.c',
    'module/edid_read.c',
]
EDID_SOURCES = ['edid.c', 'modes.c', 'tables.c']

# The files of display-common that switch_test.c and console_test.c link. The others
# serve the contract on a Gracht server, which those tests do not have.
DISPLAY_SOURCES = ['service.c', 'session.c', 'image.c', 'state.c', 'console.c', 'render.c']

# The tests that link the real display-common.
DISPLAY_TESTS = ('switch', 'console')

# The tests that build module files.
MODULE_TESTS = ('module', 'render', 'handles', 'detect', 'start', *DISPLAY_TESTS)

# The protocols whose client headers the module files include.
CLIENT_PROTOCOLS = [
    'protocols/syslog.gr',
    'protocols/device.gr',
    'protocols/process.gr',
    'protocols/contracts/graphics.gr',
    'protocols/contracts/i2c.gr',
    'protocols/file.gr',
    'protocols/contracts/filesystem.gr',
    'protocols/contracts/usbhost.gr',
]

# The protocols whose server headers main.c includes.
SERVER_PROTOCOLS = [
    'protocols/contracts/driver.gr',
    'protocols/contracts/display.gr',
]

HW_SOURCES = [
    'hardware/common/avi.c',
    'hardware/common/mode.c',
    'hardware/bcm2711/hvs5.c',
    'hardware/bcm2711/pv2.c',
    'hardware/bcm2711/hdmi5.c',
    'hardware/bcm2711/backend.c',
    'hardware/bcm2712/hvs6.c',
    'hardware/bcm2712/pv0.c',
    'hardware/bcm2712/hdmi6.c',
    'hardware/bcm2712/backend.c',
]

MUTATIONS = {
    'avi-bad-checksum': {
        'file': 'hardware/common/avi.c',
        'old': 'frame[3] = (uint8_t)((0U - sum) & 0xFFU);',
        'new': 'frame[3] = (uint8_t)((1U - sum) & 0xFFU);',
        'fails': ['bcm2711'],
    },
    'avi-wrong-type': {
        'file': 'hardware/common/avi.c',
        'old': 'frameOut[0] = BCM_DISPLAY_AVI_INFOFRAME_TYPE;',
        'new': 'frameOut[0] = 0x83U;',
        'fails': ['bcm2711'],
    },
    'hvs5-accept-zero-id': {
        'file': 'hardware/bcm2711/hvs5.c',
        'old': 'if (ctrl == 0 && id == 0) {',
        'new': 'if (false && ctrl == 0 && id == 0) {',
        'fails': ['bcm2711'],
    },
    'hvs5-skip-short-window-check': {
        'file': 'hardware/bcm2711/hvs5.c',
        'old': '    if (hw->Config.Scaler.Length < BCM_DISPLAY_SCALER_DLIST_OFFSET +\n'
               '        (BCM_DISPLAY_DLIST_SLOT_1 + BCM_DISPLAY_DLIST_WORDS) * sizeof(uint32_t)) {',
        'new': '    if (false) {',
        'fails': ['bcm2711'],
    },
    'hvs5-wrong-dlist-end': {
        'file': 'hardware/bcm2711/hvs5.c',
        'old': 'words[8] = BCM_DISPLAY_CTL0_END;',
        'new': 'words[8] = 0U;',
        'fails': ['bcm2711'],
    },
    'hvs5-allow-high-address': {
        'file': 'hardware/bcm2711/hvs5.c',
        'old': 'if (plane->DeviceAddress > UINT32_MAX) {',
        'new': 'if (false && plane->DeviceAddress > UINT32_MAX) {',
        'fails': ['bcm2711'],
    },
    'hvs5-no-slot-toggle': {
        'file': 'hardware/bcm2711/hvs5.c',
        'old': 'hw->NextSlotIndex ^= 1U;',
        'new': 'hw->NextSlotIndex = 0U;',
        'fails': ['bcm2711'],
    },
    'hvs5-wrong-cob-base': {
        'file': 'hardware/bcm2711/hvs5.c',
        'old': 'top = HVS5_COB_SIZE;',
        'new': 'top = HVS5_COB_SIZE - 16U;',
        'fails': ['bcm2711'],
    },
    'hvs5-wrong-alpha-premult': {
        'file': 'hardware/bcm2711/hvs5.c',
        'old': 'alphaMode = (HVS5_CTL2_ALPHA_MODE_PIPELINE << HVS5_CTL2_ALPHA_MODE_SHIFT) | HVS5_CTL2_ALPHA_PREMULT;',
        'new': 'alphaMode = (HVS5_CTL2_ALPHA_MODE_PIPELINE << HVS5_CTL2_ALPHA_MODE_SHIFT);',
        'fails': ['bcm2711'],
    },
    'pv2-wrong-ppc': {
        'file': 'hardware/bcm2711/pv2.c',
        'old': 'horzb = ((mode->HFrontPorch / PV2_PIXELS_PER_CLOCK) << 16) |\n'
               '            (mode->HActive / PV2_PIXELS_PER_CLOCK);',
        'new': 'horzb = (mode->HFrontPorch << 16) | mode->HActive;',
        'fails': ['bcm2711'],
    },
    'pv2-no-irq-enable': {
        'file': 'hardware/bcm2711/pv2.c',
        'old': '(void)BcmDisplayRegWrite(&hw->Config.PixelValve, PV2_INTEN, enabled ? PV2_INT_VFP_START : 0U);',
        'new': '(void)enabled;',
        'fails': ['bcm2711'],
    },
    'pv2-no-irq-ack': {
        'file': 'hardware/bcm2711/pv2.c',
        'old': 'void\nBcm2711Pv2AckFrameInterrupt(\n    _In_ struct BcmDisplayHw* hw)\n{\n'
               '    (void)BcmDisplayRegWrite(&hw->Config.PixelValve, PV2_INTSTAT, PV2_INT_VFP_START);\n}',
        'new': 'void\nBcm2711Pv2AckFrameInterrupt(\n    _In_ struct BcmDisplayHw* hw)\n{\n    (void)hw;\n}',
        'fails': ['bcm2711'],
    },
    'hdmi5-vertb-odd-zero': {
        'file': 'hardware/bcm2711/hdmi5.c',
        'old': 'vertbOdd = ((htotal >> 1) << HDMI5_VERTB_VSPO_SHIFT) | vertbEven;',
        'new': '(void)htotal; vertbOdd = vertbEven;',
        'fails': ['bcm2711'],
    },
    'hdmi5-active-timeout-silent': {
        'file': 'hardware/bcm2711/hdmi5.c',
        'old': '    BcmDisplayLog(\n        &hw->Config.Platform,\n        "bcm2711: HDMI0 scheduler did',
        'new': '    if (false) BcmDisplayLog(\n        &hw->Config.Platform,\n        "bcm2711: HDMI0 scheduler did',
        'fails': ['bcm2711'],
    },
    'hdmi5-skip-avi-enable': {
        'file': 'hardware/bcm2711/hdmi5.c',
        'old': 'HDMI5_RAM_PACKET_CONFIG, config | slotBit)',
        'new': 'HDMI5_RAM_PACKET_CONFIG, config)',
        'fails': ['bcm2711'],
    },
    'hvs6-accept-unknown-version': {
        'file': 'hardware/bcm2712/hvs6.c',
        'old': '    } else {\n'
               '        BcmDisplayLog(&hw->Config.Platform, "bcm2712: unsupported HVS6 version 0x%08x", version);\n'
               '        return OS_ENOTSUPPORTED;',
        'new': '    } else {\n'
               '        hw->Stepping = BcmDisplaySteppingHvs6C0;\n'
               '        return OS_EOK;',
        'fails': ['bcm2712'],
    },
    'hvs6-d0-wrong-alpha': {
        'file': 'hardware/bcm2712/hvs6.c',
        'old': 'if (hw->Stepping == BcmDisplaySteppingHvs6D0) {',
        'new': 'if (false && hw->Stepping == BcmDisplaySteppingHvs6D0) {',
        'fails': ['bcm2712'],
    },
    'hvs6-wrong-addr-shift': {
        'file': 'hardware/bcm2712/hvs6.c',
        'old': 'words[5] = (uint32_t)((plane->DeviceAddress >> 32) & 0xFFU);',
        'new': 'words[5] = 0U;',
        'fails': ['bcm2712'],
    },
    'hvs6-missing-minus-one': {
        'file': 'hardware/bcm2712/hvs6.c',
        'old': 'words[3] = ((plane->Height - 1U) << 16) | ((plane->Width - 1U) & 0x1FFFU);',
        'new': 'words[3] = (plane->Height << 16) | (plane->Width & 0x1FFFU);',
        'fails': ['bcm2712'],
    },
    'hvs6-wrong-d0-csc': {
        'file': 'hardware/bcm2712/hvs6.c',
        'old': '!BcmDisplayRegWrite(&hw->Config.Scaler, HVS6D_CSC_CFG(i), 1U) ||',
        'new': '!BcmDisplayRegWrite(&hw->Config.Scaler, HVS6D_CSC_CFG(i), 0U) ||',
        'fails': ['bcm2712'],
    },
    'pv0-missing-odd-timing': {
        'file': 'hardware/bcm2712/pv0.c',
        'old': 'PV0_VCONTROL_CONTINUOUS | PV0_VCONTROL_ODD_TIMING)',
        'new': 'PV0_VCONTROL_CONTINUOUS)',
        'fails': ['bcm2712'],
    },
    'pv0-missing-pipe-init': {
        'file': 'hardware/bcm2712/pv0.c',
        'old': 'PV0_PIPE_INIT_EN;',
        'new': '0U;',
        'fails': ['bcm2712'],
    },
    'hdmi5-second-vid-ctl-write-not-read-again': {
        'file': 'hardware/bcm2711/hdmi5.c',
        'old': '    if (!BcmDisplayRegRead(&hw->Config.Hdmi.Hd, HDMI5_HD_VID_CTL, &vidctl)) {\n'
               '        return __Failed(hw, "video start", OS_EDEVFAULT);\n'
               '    }\n'
               '    vidctl &= ~HDMI5_HD_VID_CTL_BLANKPIX;\n',
        'new': '    vidctl &= ~HDMI5_HD_VID_CTL_BLANKPIX;\n',
        'fails': ['bcm2711'],
    },
    'hdmi6-second-vid-ctl-write-not-read-again': {
        'file': 'hardware/bcm2712/hdmi6.c',
        'old': '    if (!BcmDisplayRegRead(&hw->Config.Hdmi.Hd, HDMI6_HD_VID_CTL, &vidctl)) {\n'
               '        return __Failed(hw, "video start", OS_EDEVFAULT);\n'
               '    }\n'
               '    vidctl &= ~HDMI6_HD_VID_CTL_BLANKPIX;\n',
        'new': '    vidctl &= ~HDMI6_HD_VID_CTL_BLANKPIX;\n',
        'fails': ['bcm2712'],
    },
    'hdmi5-avi-written-while-slot-sends': {
        'file': 'hardware/bcm2711/hdmi5.c',
        'old': '            name, __HDMI5_PACKET_TIMEOUT_MS\n        );\n        return OS_EOK;\n    }',
        'new': '            name, __HDMI5_PACKET_TIMEOUT_MS\n        );\n    }',
        'fails': ['bcm2711'],
    },
    'hdmi5-avi-busy-slot-fails-start': {
        'file': 'hardware/bcm2711/hdmi5.c',
        'old': '            name, __HDMI5_PACKET_TIMEOUT_MS\n        );\n        return OS_EOK;\n    }',
        'new': '            name, __HDMI5_PACKET_TIMEOUT_MS\n        );\n        return OS_ETIMEOUT;\n    }',
        'fails': ['bcm2711'],
    },
    'hdmi5-avi-not-sent-fails-start': {
        'file': 'hardware/bcm2711/hdmi5.c',
        'old': 'did not send the %s packet within %u ms, going on",\n'
               '            name, __HDMI5_PACKET_TIMEOUT_MS\n        );\n    }',
        'new': 'did not send the %s packet within %u ms, going on",\n'
               '            name, __HDMI5_PACKET_TIMEOUT_MS\n        );\n        return OS_ETIMEOUT;\n    }',
        'fails': ['bcm2711'],
    },
    'hdmi5-avi-wait-reads-packet-word': {
        'file': 'hardware/bcm2711/hdmi5.c',
        'old': 'HDMI5_RAM_PACKET_STATUS, &status)',
        'new': 'HDMI5_RAM_PACKET_CONFIG, &status)',
        'fails': ['bcm2711'],
    },
    'hdmi6-avi-written-while-slot-sends': {
        'file': 'hardware/bcm2712/hdmi6.c',
        'old': '            name, __HDMI6_PACKET_TIMEOUT_MS\n        );\n        return OS_EOK;\n    }',
        'new': '            name, __HDMI6_PACKET_TIMEOUT_MS\n        );\n    }',
        'fails': ['bcm2712'],
    },
    'hdmi6-avi-busy-slot-fails-start': {
        'file': 'hardware/bcm2712/hdmi6.c',
        'old': '            name, __HDMI6_PACKET_TIMEOUT_MS\n        );\n        return OS_EOK;\n    }',
        'new': '            name, __HDMI6_PACKET_TIMEOUT_MS\n        );\n        return OS_ETIMEOUT;\n    }',
        'fails': ['bcm2712'],
    },
    'hdmi6-avi-not-sent-fails-start': {
        'file': 'hardware/bcm2712/hdmi6.c',
        'old': 'did not send the %s packet within %u ms, going on",\n'
               '            name, __HDMI6_PACKET_TIMEOUT_MS\n        );\n    }',
        'new': 'did not send the %s packet within %u ms, going on",\n'
               '            name, __HDMI6_PACKET_TIMEOUT_MS\n        );\n        return OS_ETIMEOUT;\n    }',
        'fails': ['bcm2712'],
    },
    'hdmi6-avi-wait-reads-packet-word': {
        'file': 'hardware/bcm2712/hdmi6.c',
        'old': 'HDMI6_RAM_PACKET_STATUS, &status)',
        'new': 'HDMI6_RAM_PACKET_CONFIG, &status)',
        'fails': ['bcm2712'],
    },
    'hdmi6-clears-enable-hang-bug': {
        'file': 'hardware/bcm2712/hdmi6.c',
        'old': 'vidctl | HDMI6_HD_VID_CTL_CLRRGB | HDMI6_HD_VID_CTL_BLANKPIX)) {',
        'new': '(vidctl & ~HDMI6_HD_VID_CTL_ENABLE) | HDMI6_HD_VID_CTL_CLRRGB | HDMI6_HD_VID_CTL_BLANKPIX)) {',
        'fails': ['bcm2712'],
    },
    'hdmi6-vertb-odd-zero': {
        'file': 'hardware/bcm2712/hdmi6.c',
        'old': 'vertbOdd = ((htotal >> 1) << HDMI6_VERTB_VSPO_SHIFT) | vertbEven;',
        'new': '(void)htotal; vertbOdd = vertbEven;',
        'fails': ['bcm2712'],
    },
    'storage-ignore-translated-flag': {
        'file': 'module/storage.c',
        'old': 'if ((flags & DMA_CONTEXT_TRANSLATED) != 0) {',
        'new': 'if (false && (flags & DMA_CONTEXT_TRANSLATED) != 0) {',
        'fails': ['storage'],
    },
    'storage-allow-any-target': {
        'file': 'module/storage.c',
        'old': '.TargetType = GrantTokenTargetTypeSpecific,',
        'new': '.TargetType = GrantTokenTargetTypeAny,',
        'fails': ['storage'],
    },
    'storage-skip-multi-segment-reject': {
        'file': 'module/storage.c',
        'old': 'if (segments == NULL || segmentCount != 1U || segments[0].Length < alignedSize) {',
        'new': 'if (segments == NULL || segments[0].Length < alignedSize) {',
        'fails': ['storage'],
    },
    'storage-allow-invalid-receiver': {
        'file': 'module/storage.c',
        'old': 'if (receiver == UUID_INVALID || receiver > UINT32_MAX) {',
        'new': 'if (receiver > UINT32_MAX) {',
        'fails': ['storage'],
    },
    'storage-share-specific-target': {
        'file': 'module/storage.c',
        'old': '.TargetType = GrantTokenTargetTypeAny,',
        'new': '.TargetType = GrantTokenTargetTypeSpecific,',
        'fails': ['storage'],
    },
    'storage-share-read-only': {
        'file': 'module/storage.c',
        'old': ('        .TargetGlobalHandleID = UUID_INVALID,\n'
                '        .Scope = GrantTokenScopeRead | GrantTokenScopeWrite,'),
        'new': '        .TargetGlobalHandleID = UUID_INVALID,\n        .Scope = GrantTokenScopeRead,',
        'fails': ['storage'],
    },
    'storage-share-wrong-storage': {
        'file': 'module/storage.c',
        'old': '    return DMABufferStorageId(image->Buffer);\n}',
        'new': '    return image->ShmHandle.ID;\n}',
        'fails': ['storage'],
    },
    'storage-share-after-release': {
        'file': 'module/storage.c',
        'old': 'if (image == NULL || tokenOut == NULL || image->ReleaseStep != BcmDisplayImageLive) {',
        'new': 'if (image == NULL || tokenOut == NULL) {',
        'fails': ['storage'],
    },
    'storage-unshare-hides-failure': {
        'file': 'module/storage.c',
        'old': ('              token->ExportGlobalHandleID, status);\n'
                '        return status;'),
        'new': '              token->ExportGlobalHandleID, status);',
        'fails': ['storage'],
    },
    'module-share-skips-check': {
        'file': 'module/service.c',
        'old': ('    if (storage == NULL || storage->Storage == NULL) {\n        return OS_EINVALPARAMS;\n    }\n'
                '    return BcmDisplayStorageShare('),
        'new': '    return BcmDisplayStorageShare(',
        'fails': ['module'],
    },
    'storage-skip-revoke-on-destroy': {
        'file': 'module/storage.c',
        'old': 'if (image->ReleaseStep < BcmDisplayImageTokenRevoked) {',
        'new': 'if (false && image->ReleaseStep < BcmDisplayImageTokenRevoked) {',
        'fails': ['storage'],
    },
    # Fix 1: a failed EnableOutput stops what it started.
    'bcm2711-failed-start-not-stopped': {
        'file': 'hardware/bcm2711/backend.c',
        'old': 'stopStatus = __StopOutput(hw);',
        'new': '(void)__StopOutput; stopStatus = OS_EOK; hw->OutputState = BcmDisplayOutputOff;',
        'fails': ['bcm2711'],
    },
    'bcm2711-failed-start-keeps-channel': {
        'file': 'hardware/bcm2711/backend.c',
        'old': '    status = Bcm2711HvsStopChannel(hw, 0U);\n    if (status != OS_EOK && result == OS_EOK) {\n        result = status;',
        'new': '    status = OS_EOK;\n    if (status != OS_EOK && result == OS_EOK) {\n        result = status;',
        'fails': ['bcm2711'],
    },
    'bcm2711-failed-start-keeps-pv': {
        'file': 'hardware/bcm2711/backend.c',
        'old': '    status = Bcm2711Pv2Reset(hw);\n    if (status != OS_EOK && result == OS_EOK) {\n        result = status;',
        'new': '    status = OS_EOK;\n    if (status != OS_EOK && result == OS_EOK) {\n        result = status;',
        'fails': ['bcm2711'],
    },
    'bcm2711-failed-start-keeps-hdmi-video': {
        'file': 'hardware/bcm2711/backend.c',
        'old': '    status = Bcm2711HdmiDisableVideo(hw);\n    if (status != OS_EOK && result == OS_EOK) {\n        result = status;\n    }\n'
               '    status = Bcm2711Pv2Reset(hw);\n    if (status != OS_EOK && result == OS_EOK) {\n        result = status;',
        'new': '    status = Bcm2711Pv2Reset(hw);\n    if (status != OS_EOK && result == OS_EOK) {\n        result = status;',
        'fails': ['bcm2711'],
    },
    'bcm2711-failed-start-keeps-phy': {
        'file': 'hardware/bcm2711/backend.c',
        'old': '    status = Bcm2711HdmiPowerdown(hw);\n    if (status != OS_EOK && result == OS_EOK) {\n        result = status;',
        'new': '    status = OS_EOK;\n    if (status != OS_EOK && result == OS_EOK) {\n        result = status;',
        'fails': ['bcm2711'],
    },
    'bcm2711-failed-stop-ends-early': {
        'file': 'hardware/bcm2711/backend.c',
        'old': '    status = Bcm2711Pv2StopVideo(hw);\n    if (status != OS_EOK && result == OS_EOK) {\n        result = status;\n    }',
        'new': '    status = Bcm2711Pv2StopVideo(hw);\n    if (status != OS_EOK && result == OS_EOK) {\n        return status;\n    }',
        'fails': ['bcm2711'],
    },
    'bcm2711-failed-stop-not-kept': {
        'file': 'hardware/bcm2711/backend.c',
        'old': '        hw->OutputState = BcmDisplayOutputStopFailed;\n',
        'new': '',
        'fails': ['bcm2711', 'modes'],
    },
    'bcm2711-failed-stop-gives-last-error': {
        'file': 'hardware/bcm2711/backend.c',
        'old': '    status = Bcm2711HdmiPowerdown(hw);\n    if (status != OS_EOK && result == OS_EOK) {',
        'new': '    status = Bcm2711HdmiPowerdown(hw);\n    if (status != OS_EOK) {',
        'fails': ['modes'],
    },
    'bcm2711-disable-ignores-failed-stop': {
        'file': 'hardware/bcm2711/backend.c',
        'old': '    if (hw->OutputState == BcmDisplayOutputOff) {\n        Bcm2711Pv2SetFrameInterrupt(hw, false);',
        'new': '    if (hw->OutputState != BcmDisplayOutputOn) {\n        Bcm2711Pv2SetFrameInterrupt(hw, false);',
        'fails': ['bcm2711', 'modes'],
    },
    'bcm2712-failed-start-not-stopped': {
        'file': 'hardware/bcm2712/backend.c',
        'old': 'stopStatus = __StopOutput(hw);',
        'new': '(void)__StopOutput; stopStatus = OS_EOK; hw->OutputState = BcmDisplayOutputOff;',
        'fails': ['bcm2712'],
    },
    'bcm2712-failed-start-keeps-channel': {
        'file': 'hardware/bcm2712/backend.c',
        'old': '    status = Bcm2712HvsStopChannel(hw, 0U);\n    if (status != OS_EOK && result == OS_EOK) {\n        result = status;',
        'new': '    status = OS_EOK;\n    if (status != OS_EOK && result == OS_EOK) {\n        result = status;',
        'fails': ['bcm2712'],
    },
    'bcm2712-failed-start-keeps-hdmi-video': {
        'file': 'hardware/bcm2712/backend.c',
        'old': '    status = Bcm2712HdmiDisableVideo(hw);\n    if (status != OS_EOK && result == OS_EOK) {\n        result = status;\n    }\n'
               '    status = Bcm2712Pv0Reset(hw);\n    if (status != OS_EOK && result == OS_EOK) {\n        result = status;',
        'new': '    status = Bcm2712Pv0Reset(hw);\n    if (status != OS_EOK && result == OS_EOK) {\n        result = status;',
        'fails': ['bcm2712'],
    },
    'bcm2712-failed-start-keeps-phy': {
        'file': 'hardware/bcm2712/backend.c',
        'old': '    status = Bcm2712HdmiPowerdown(hw);\n    if (status != OS_EOK && result == OS_EOK) {\n        result = status;',
        'new': '    status = OS_EOK;\n    if (status != OS_EOK && result == OS_EOK) {\n        result = status;',
        'fails': ['bcm2712'],
    },
    'bcm2712-failed-stop-ends-early': {
        'file': 'hardware/bcm2712/backend.c',
        'old': '    status = Bcm2712Pv0StopVideo(hw);\n    if (status != OS_EOK && result == OS_EOK) {\n        result = status;\n    }',
        'new': '    status = Bcm2712Pv0StopVideo(hw);\n    if (status != OS_EOK && result == OS_EOK) {\n        return status;\n    }',
        'fails': ['bcm2712'],
    },
    'bcm2712-failed-stop-not-kept': {
        'file': 'hardware/bcm2712/backend.c',
        'old': '        hw->OutputState = BcmDisplayOutputStopFailed;\n',
        'new': '',
        'fails': ['bcm2712', 'modes'],
    },
    'bcm2712-failed-stop-gives-last-error': {
        'file': 'hardware/bcm2712/backend.c',
        'old': '    status = Bcm2712HdmiPowerdown(hw);\n    if (status != OS_EOK && result == OS_EOK) {',
        'new': '    status = Bcm2712HdmiPowerdown(hw);\n    if (status != OS_EOK) {',
        'fails': ['modes'],
    },
    'bcm2712-disable-ignores-failed-stop': {
        'file': 'hardware/bcm2712/backend.c',
        'old': '    if (hw->OutputState == BcmDisplayOutputOff) {\n        Bcm2712Pv0SetFrameInterrupt(hw, false);',
        'new': '    if (hw->OutputState != BcmDisplayOutputOn) {\n        Bcm2712Pv0SetFrameInterrupt(hw, false);',
        'fails': ['bcm2712', 'modes'],
    },
    # Fix 2: the two HDMI waits warn and go on.
    'hdmi5-active-timeout-fails': {
        'file': 'hardware/bcm2711/hdmi5.c',
        'old': '"HDMI as off", __HDMI5_ACTIVE_TIMEOUT_MS\n    );\n    return OS_EOK;',
        'new': '"HDMI as off", __HDMI5_ACTIVE_TIMEOUT_MS\n    );\n    return OS_ETIMEOUT;',
        'fails': ['bcm2711'],
    },
    'hdmi5-recenter-timeout-fails': {
        'file': 'hardware/bcm2711/hdmi5.c',
        'old': '                  __HDMI5_RECENTER_TIMEOUT_US);\n    return OS_EOK;',
        'new': '                  __HDMI5_RECENTER_TIMEOUT_US);\n    return OS_ETIMEOUT;',
        'fails': ['bcm2711'],
    },
    'hdmi6-active-timeout-fails': {
        'file': 'hardware/bcm2712/hdmi6.c',
        'old': '"HDMI as off", __HDMI6_ACTIVE_TIMEOUT_MS\n    );\n    return OS_EOK;',
        'new': '"HDMI as off", __HDMI6_ACTIVE_TIMEOUT_MS\n    );\n    return OS_ETIMEOUT;',
        'fails': ['bcm2712'],
    },
    'hdmi6-recenter-timeout-fails': {
        'file': 'hardware/bcm2712/hdmi6.c',
        'old': '                  __HDMI6_RECENTER_TIMEOUT_US);\n    return OS_EOK;',
        'new': '                  __HDMI6_RECENTER_TIMEOUT_US);\n    return OS_ETIMEOUT;',
        'fails': ['bcm2712'],
    },
    'hdmi6-active-timeout-silent': {
        'file': 'hardware/bcm2712/hdmi6.c',
        'old': '    BcmDisplayLog(\n        &hw->Config.Platform,\n        "bcm2712: HDMI0 scheduler did',
        'new': '    if (false) BcmDisplayLog(\n        &hw->Config.Platform,\n        "bcm2712: HDMI0 scheduler did',
        'fails': ['bcm2712'],
    },
    # Fix 5: the state dump reads the right registers and writes nothing.
    'hvs5-dump-wrong-status': {
        'file': 'hardware/bcm2711/hvs5.c',
        'old': 'HVS5_DISPSTATX(channel), &stateOut->ScalerChannelStatus)',
        'new': 'HVS5_DISPCTRLX(channel), &stateOut->ScalerChannelStatus)',
        'fails': ['bcm2711'],
    },
    'pv2-dump-acks-interrupt': {
        'file': 'hardware/bcm2711/pv2.c',
        'old': '!BcmDisplayRegRead(&hw->Config.PixelValve, PV2_STAT, &pvStatus)) {',
        'new': '!BcmDisplayRegRead(&hw->Config.PixelValve, PV2_STAT, &pvStatus) ||\n'
               '        !BcmDisplayRegWrite(&hw->Config.PixelValve, PV2_INTSTAT, PV2_INT_VFP_START)) {',
        'fails': ['bcm2711'],
    },
    'hvs6-dump-raw-active-list': {
        'file': 'hardware/bcm2712/hvs6.c',
        'old': 'stateOut->ScalerActiveList = dl & HVS6_DISP_DL_LACT_MASK;',
        'new': 'stateOut->ScalerActiveList = dl;',
        'fails': ['bcm2712'],
    },
    # Fix 7: failed steps are named and granted clock rates are logged.
    'hdmi5-steps-unnamed': {
        'file': 'hardware/bcm2711/hdmi5.c',
        'old': '    return BcmDisplayStepFailed(hw, "HDMI0", step, status);',
        'new': '    (void)step;\n    return status;',
        'fails': ['bcm2711'],
    },
    'pv0-steps-unnamed': {
        'file': 'hardware/bcm2712/pv0.c',
        'old': '    return BcmDisplayStepFailed(hw, "PV0", step, status);',
        'new': '    (void)step;\n    return status;',
        'fails': ['bcm2712'],
    },
    'bcm2711-granted-rate-dropped': {
        'file': 'hardware/bcm2711/backend.c',
        'old': 'name, (unsigned long long)minimumHz, (unsigned long long)actualHz);',
        'new': 'name, (unsigned long long)minimumHz, (unsigned long long)minimumHz);',
        'fails': ['bcm2711'],
    },
    # Fixes 3, 4 and 6: the start and stop order of platform.c.
    'platform-firmware-stop-before-dma': {
        'file': 'module/platform.c',
        'old': '    dmaLimit = device->SoC == BcmDisplaySoCBcm2711\n',
        'new': '    (void)DeviceDisplayStopFirmware(hvsId);\n    dmaLimit = device->SoC == BcmDisplaySoCBcm2711\n',
        'fails': ['module'],
    },
    'platform-interrupt-enabled-early': {
        'file': 'module/platform.c',
        'old': '    device->StartStep = BcmDisplayStartInterruptsReserved;\n',
        'new': '    (void)BcmDisplayInterruptEnable(device);\n    device->StartStep = BcmDisplayStartInterruptsReserved;\n',
        'fails': ['module'],
    },
    'platform-inhibit-failure-ignored': {
        'file': 'module/platform.c',
        'old': '            ERROR("bcm-display %u: syslogd could not be inhibited (%u), leaving the display to the firmware",\n'
               '                  hvsId, status);\n            return status;',
        'new': '            ERROR("bcm-display %u: syslogd could not be inhibited (%u), leaving the display to the firmware",\n'
               '                  hvsId, status);',
        'fails': ['module'],
    },
    'platform-uninhibit-after-firmware-stop': {
        'file': 'module/platform.c',
        'old': '            if (device->SysLogState != BcmDisplaySysLogInhibited) {\n                return OS_EOK;\n            }',
        'new': '            if (device->SysLogState == BcmDisplaySysLogActive) {\n                return OS_EOK;\n            }',
        'fails': ['module'],
    },
    'platform-no-dark-screen-line': {
        'file': 'module/platform.c',
        'old': '    if (device->StartStep >= BcmDisplayStartFirmwareStopped) {\n        ERROR(',
        'new': '    if (false) {\n        ERROR(',
        'fails': ['module'],
    },
    'platform-stop-before-dma-close': {
        'file': 'module/platform.c',
        'old': '        case BcmDisplayStartStarted:\n            // DeviceStart has no undo of its own. DeviceStop, the undo of\n'
               '            // Prepared, ends it.\n            return OS_EOK;',
        'new': '        case BcmDisplayStartStarted:\n            return __StopPreparedNodes(device);',
        'fails': ['module'],
    },
    'platform-stop-retry-repeats-nodes': {
        'file': 'module/platform.c',
        'old': '    while (device->PreparedNodeCount > 0) {\n'
               '        uuid_t nodeId = __NodeId(device, (enum BcmDisplayNodeSlot)(device->PreparedNodeCount - 1U));\n'
               '\n'
               '        status = DeviceSetStage(nodeId, DeviceStop);\n'
               '        if (status != OS_EOK) {\n'
               '            ERROR("bcm-display %u: DeviceStop failed: %u", nodeId, status);\n'
               '            return status;\n'
               '        }\n'
               '        device->PreparedNodeCount--;\n'
               '    }\n',
        'new': '    for (uint32_t left = device->PreparedNodeCount; left > 0; left--) {\n'
               '        uuid_t nodeId = __NodeId(device, (enum BcmDisplayNodeSlot)(left - 1U));\n'
               '\n'
               '        status = DeviceSetStage(nodeId, DeviceStop);\n'
               '        if (status != OS_EOK) {\n'
               '            ERROR("bcm-display %u: DeviceStop failed: %u", nodeId, status);\n'
               '            return status;\n'
               '        }\n'
               '    }\n'
               '    device->PreparedNodeCount = 0;\n',
        'fails': ['module'],
    },
    'interrupt-enable-in-register': {
        'file': 'module/interrupt.c',
        'old': '        ERROR("bcm-display %u: adding shared interrupt memory failed: %u", pvId, status);\n        goto fail;\n    }\n',
        'new': '        ERROR("bcm-display %u: adding shared interrupt memory failed: %u", pvId, status);\n        goto fail;\n    }\n'
               '    (void)DeviceInterruptEnable(interrupt);\n',
        'fails': ['module'],
    },
    # Fix 5: the report of a list the scaler does not take.
    'service-no-pending-report': {
        'file': 'module/service.c',
        'old': '            __CheckPendingList(device, now);\n',
        'new': '            (void)__CheckPendingList;\n',
        'fails': ['module'],
    },
    'service-report-every-step': {
        'file': 'module/service.c',
        'old': '    outState->FirstSampleAt = now;\n    outState->PendingCheck = BcmDisplayPendingFirstSampleLogged;\n',
        'new': '    outState->PendingCheck = BcmDisplayPendingTiming;\n',
        'fails': ['module'],
    },
    'service-report-too-early': {
        'file': 'module/service.c',
        'old': 'BcmDisplayServiceFramesNs(device, BCM_DISPLAY_LIST_TAKE_FRAMES)) {',
        'new': 'BcmDisplayServiceFramesNs(device, BCM_DISPLAY_LIST_TAKE_FRAMES) / 4U) {',
        'fails': ['module'],
    },
    'service-report-drops-list': {
        'file': 'module/service.c',
        'old': '    outState->PendingCheck = BcmDisplayPendingFirstSampleLogged;\n',
        'new': '    outState->PendingCheck = BcmDisplayPendingFirstSampleLogged;\n'
               '    outState->PendingAction = BcmDisplayPendingNone;\n',
        'fails': ['module'],
    },
    # The second register reading of an untaken list.
    'service-no-second-sample': {
        'file': 'module/service.c',
        'old': '                __ReportSecondSample(device, now);\n',
        'new': '                (void)__ReportSecondSample;\n',
        'fails': ['module'],
    },
    'service-second-sample-too-early': {
        'file': 'module/service.c',
        'old': 'BcmDisplayServiceFramesNs(device, BCM_DISPLAY_SECOND_SAMPLE_FRAMES)) {',
        'new': 'BcmDisplayServiceFramesNs(device, BCM_DISPLAY_SECOND_SAMPLE_FRAMES) / 4U) {',
        'fails': ['module'],
    },
    'service-second-sample-repeats': {
        'file': 'module/service.c',
        'old': '    outState->PendingCheck = BcmDisplayPendingReported;\n    afterMs =',
        'new': '    afterMs =',
        'fails': ['module'],
    },
    'service-second-sample-after-failed-first': {
        'file': 'module/service.c',
        'old': '    // A failed reading ends the report, so no second sample follows it.\n'
               '    outState->PendingCheck = BcmDisplayPendingReported;\n',
        'new': '    outState->FirstSampleAt = now;\n    outState->PendingCheck = BcmDisplayPendingFirstSampleLogged;\n',
        'fails': ['module'],
    },
    'service-report-without-backend-text': {
        'file': 'module/service.c',
        'old': '    ERROR("bcm-display: list %u (sequence %llu) HDMI: %s", list, sequence, state.Encoder);\n',
        'new': '',
        'fails': ['module'],
    },
    # The count of frame interrupts since the output start.
    'service-no-frame-count': {
        'file': 'module/service.c',
        'old': '    outState->FramesSinceStart += frames;\n',
        'new': '',
        'fails': ['module'],
    },
    'service-frames-kept-across-starts': {
        'file': 'module/service.c',
        'old': '    outState->FramesSinceStart = 0;\n',
        'new': '',
        'fails': ['module'],
    },
    'service-start-not-noted': {
        'file': 'module/service.c',
        'old': '    __NoteOutputStart(device);\n',
        'new': '    (void)__NoteOutputStart;\n',
        'fails': ['module'],
    },
    'service-no-first-frame-line': {
        'file': 'module/service.c',
        'old': 'if (outState->FrameWatch == BcmDisplayFramesWaiting && frames != 0) {',
        'new': 'if (false && outState->FrameWatch == BcmDisplayFramesWaiting && frames != 0) {',
        'fails': ['module'],
    },
    'service-first-frame-line-repeats': {
        'file': 'module/service.c',
        'old': '        outState->FrameWatch = BcmDisplayFramesArriving;\n',
        'new': '',
        'fails': ['module'],
    },
    'service-untimed-start-keeps-old-time': {
        'file': 'module/service.c',
        'old': '        outState->OutputStartedAt = now;\n',
        'new': '',
        'fails': ['module'],
    },
    'service-frames-counted-after-disable': {
        'file': 'module/service.c',
        'old': '    outState->FrameWatch = BcmDisplayFramesOff;\n    outState->ActiveMode',
        'new': '    outState->ActiveMode',
        'fails': ['module'],
    },
    # The BCM2711 start leaves the HDMI0 reset line alone, BCM2712 keeps it.
    'bcm2711-reset-line-pulsed': {
        'file': 'hardware/bcm2711/hdmi5.c',
        'old': '    uint32_t clkStop = 0;\n\n    if (!BcmDisplayRegWrite(&hw->Config.Hdmi.Hd, HDMI5_HD_DVP_CTL, 0U) ||',
        'new': '    uint32_t clkStop = 0;\n\n'
               '    if (hw->Config.Platform.ResetHdmi(hw->Config.Platform.Context) != OS_EOK) {\n'
               '        return __Failed(hw, "reset (dvp reset line)", OS_EDEVFAULT);\n    }\n'
               '    if (!BcmDisplayRegWrite(&hw->Config.Hdmi.Hd, HDMI5_HD_DVP_CTL, 0U) ||',
        'fails': ['bcm2711'],
    },
    'bcm2712-reset-line-dropped': {
        'file': 'hardware/bcm2712/hdmi6.c',
        'old': 'status = hw->Config.Platform.ResetHdmi(hw->Config.Platform.Context);',
        'new': 'status = OS_EOK;',
        'fails': ['bcm2712'],
    },
    # The line for a boot pixel valve that is already off.
    'bcm2711-boot-idle-silent': {
        'file': 'hardware/bcm2711/backend.c',
        'old': '        BcmDisplayLog(&hw->Config.Platform, "bcm2711: boot pixel valve is off, nothing to stop");\n',
        'new': '',
        'fails': ['bcm2711'],
    },
    'bcm2712-boot-idle-silent': {
        'file': 'hardware/bcm2712/backend.c',
        'old': '        BcmDisplayLog(&hw->Config.Platform, "bcm2712: boot pixel valve is off, nothing to stop");\n',
        'new': '',
        'fails': ['bcm2712'],
    },
    # The text parts of the state dump.
    'hvs5-dump-wrong-frame-count': {
        'file': 'hardware/bcm2711/hvs5.c',
        'old': '(dispStat1 >> HVS5_DISPSTAT1_FRCNT0_SHIFT)',
        'new': '(dispStat1 >> HVS5_DISPSTAT1_FRCNT1_SHIFT)',
        'fails': ['bcm2711'],
    },
    'hvs5-dump-line-unmasked': {
        'file': 'hardware/bcm2711/hvs5.c',
        'old': 'stateOut->ScalerChannelStatus & HVS5_DISPSTATX_LINE_MASK,',
        'new': 'stateOut->ScalerChannelStatus,',
        'fails': ['bcm2711'],
    },
    'hvs5-dump-mux-always-connected': {
        'file': 'hardware/bcm2711/hvs5.c',
        'old': 'if (pv2Mux < HVS5_CHANNELS) {',
        'new': 'if (true) {',
        'fails': ['bcm2711'],
    },
    'hvs5-dump-mux-wrong-bits': {
        'file': 'hardware/bcm2711/hvs5.c',
        'old': 'pv2Mux = (dispEoln & HVS5_DISPEOLN_DSP4_MUX_MASK) >> HVS5_DISPEOLN_DSP4_MUX_SHIFT;',
        'new': 'pv2Mux = (dispEoln & HVS5_DISPEOLN_DSP4_MUX_MASK) >> (HVS5_DISPEOLN_DSP4_MUX_SHIFT - 2U);',
        'fails': ['bcm2711'],
    },
    'hvs5-dump-text-not-cleared': {
        'file': 'hardware/bcm2711/backend.c',
        'old': "    stateOut->Moving[0] = '\\0';\n",
        'new': '',
        'fails': ['bcm2711'],
    },
    'pv2-dump-no-stat': {
        'file': 'hardware/bcm2711/pv2.c',
        'old': 'PV2_STAT, &pvStatus)',
        'new': 'PV2_INTSTAT, &pvStatus)',
        'fails': ['bcm2711'],
    },
    'hdmi5-dump-hotplug-wrong-bit': {
        'file': 'hardware/bcm2711/hdmi5.c',
        'old': '(hotplug & HDMI5_HOTPLUG_CONNECTED) != 0',
        'new': '(hotplug & 2U) != 0',
        'fails': ['bcm2711'],
    },
    'hdmi5-dump-wrong-phy': {
        'file': 'hardware/bcm2711/hdmi5.c',
        'old': 'HDMI5_PHY_POWERDOWN_CTL, &phyPowerdown)',
        'new': 'HDMI5_PHY_RESET_CTL, &phyPowerdown)',
        'fails': ['bcm2711'],
    },
    'hvs6-dump-wrong-frame-count': {
        'file': 'hardware/bcm2712/hvs6.c',
        'old': '(stateOut->ScalerChannelStatus & HVS6_DISP_STATUS_FRCNT_MASK) >>',
        'new': '(stateOut->ScalerChannelStatus) >>',
        'fails': ['bcm2712'],
    },
    'pv0-dump-no-stat': {
        'file': 'hardware/bcm2712/pv0.c',
        'old': 'PV0_STAT, &pvStatus)',
        'new': 'PV0_INTSTAT, &pvStatus)',
        'fails': ['bcm2712'],
    },
    'state-append-overflows': {
        'file': 'hardware/common/mode.c',
        'old': 'vsnprintf(text + used, size - used, format, args);',
        'new': 'vsnprintf(text + used, size, format, args);',
        'fails': ['bcm2711'],
    },
    # Stage 4 of the render wait design: the render sources of render.c.
    'render-attach-calls-graphics': {
        'file': 'module/render.c',
        'old': ('    usched_cnd_notify_all(&device->Render.Changed);\n'
                '    usched_mtx_unlock(&device->Render.Lock);\n    return OS_EOK;\n}'),
        'new': ('    usched_cnd_notify_all(&device->Render.Changed);\n'
                '    usched_mtx_unlock(&device->Render.Lock);\n'
                '    (void)BcmDisplayRenderSetupNext(device);\n    return OS_EOK;\n}'),
        'fails': ['render'],
    },
    'render-attach-after-stop': {
        'file': 'module/render.c',
        'old': ('    if (device->Render.State != BcmDisplaySetupRunning) {\n'
                '        usched_mtx_unlock(&device->Render.Lock);\n'
                '        WARNING(__SOURCE_FORMAT "the module unloads, the render source is refused"'),
        'new': ('    if (false) {\n'
                '        usched_mtx_unlock(&device->Render.Lock);\n'
                '        WARNING(__SOURCE_FORMAT "the module unloads, the render source is refused"'),
        'fails': ['render'],
    },
    'render-report-without-module-lock': {
        'file': 'module/render.c',
        'old': '    usched_mtx_lock(device->ModuleLock);\n    if (device->Display == NULL) {',
        'new': '    if (device->Display == NULL) {',
        'fails': ['render'],
    },
    'render-failure-not-reported': {
        'file': 'module/render.c',
        'old': '        result = DisplayServiceRenderSourceDone(device->Display, &key, NULL, 0, status);',
        'new': '        result = OS_EOK;',
        'fails': ['render'],
    },
    'render-report-without-generation': {
        'file': 'module/render.c',
        'old': 'result = DisplayServiceRenderSourceDone(device->Display, &key, source, generation, OS_EOK);',
        'new': 'result = DisplayServiceRenderSourceDone(device->Display, &key, source, 0, OS_EOK);',
        'fails': ['render'],
    },
    'render-device-events-not-asked': {
        'file': 'module/render.c',
        'old': '    status = __AskForDeviceEvents(device, source);\n',
        'new': '    (void)__AskForDeviceEvents;\n    status = OS_EOK;\n',
        'fails': ['render'],
    },
    'render-device-events-asked-each-time': {
        'file': 'module/render.c',
        'old': ('    if (device->Render.DeviceEvents == BcmDisplayDeviceEventsAsked) {\n'
                '        return OS_EOK;\n'
                '    }\n'),
        'new': '',
        'fails': ['render'],
    },
    'render-device-events-failure-remembered-as-asked': {
        'file': 'module/render.c',
        'old': ('    result = sys_device_subscribe(GetGrachtClient(), &msg.base);\n'
                '    if (result != 0) {\n'),
        'new': ('    result = sys_device_subscribe(GetGrachtClient(), &msg.base);\n'
                '    device->Render.DeviceEvents = BcmDisplayDeviceEventsAsked;\n'
                '    if (result != 0) {\n'),
        'fails': ['render'],
    },
    'render-device-events-failure-ignored': {
        'file': 'module/render.c',
        'old': ('        ERROR(__SOURCE_FORMAT "asking deviced for its device events failed: %i", '
                '__SOURCE_ARGS(source), result);\n'
                '        return OS_EPROTOCOL;\n'),
        'new': ('        ERROR(__SOURCE_FORMAT "asking deviced for its device events failed: %i", '
                '__SOURCE_ARGS(source), result);\n'
                '        return OS_EOK;\n'),
        'fails': ['render'],
    },
    'render-search-noted-after-send': {
        'file': 'module/render.c',
        'old': ('    usched_mtx_lock(&device->Render.Lock);\n'
                '    device->Render.Search = BcmDisplaySearchWaiting;\n'
                '    device->Render.SearchDeviceId = source->GraphicsDeviceId;\n'
                '    device->Render.FoundDriverId = UUID_INVALID;\n'
                '    usched_mtx_unlock(&device->Render.Lock);\n\n'
                '    result = sys_device_get_devices_by_protocol(GetGrachtClient(), &msg.base, SERVICE_CTT_GRAPHICS_ID);\n'),
        'new': ('    result = sys_device_get_devices_by_protocol(GetGrachtClient(), &msg.base, SERVICE_CTT_GRAPHICS_ID);\n'
                '    usched_mtx_lock(&device->Render.Lock);\n'
                '    device->Render.Search = BcmDisplaySearchWaiting;\n'
                '    device->Render.SearchDeviceId = source->GraphicsDeviceId;\n'
                '    device->Render.FoundDriverId = UUID_INVALID;\n'
                '    usched_mtx_unlock(&device->Render.Lock);\n'),
        'fails': ['render'],
    },
    'render-event-any-device': {
        'file': 'module/render.c',
        'old': 'if (device->Render.Search == BcmDisplaySearchWaiting && device->Render.SearchDeviceId == deviceId) {',
        'new': 'if (device->Render.Search == BcmDisplaySearchWaiting) {',
        'fails': ['render'],
    },
    'render-late-event-taken': {
        'file': 'module/render.c',
        'old': 'if (device->Render.Search == BcmDisplaySearchWaiting && device->Render.SearchDeviceId == deviceId) {',
        'new': 'if (device->Render.SearchDeviceId == deviceId) {',
        'fails': ['render'],
    },
    'render-other-protocol-taken': {
        'file': 'module/render.c',
        'old': '    if (protocolId != SERVICE_CTT_GRAPHICS_ID) {\n        return;\n    }\n',
        'new': '',
        'fails': ['render'],
    },
    'render-await-without-limit': {
        'file': 'module/render.c',
        'old': '                                         BCM_DISPLAY_GRAPHICS_CALL_TIMEOUT_MS);',
        'new': '                                         0);',
        'fails': ['render'],
    },
    'render-late-answer-kept': {
        'file': 'module/render.c',
        'old': '    RequestAbandon(context, request);\n',
        'new': '    (void)request;\n',
        'fails': ['render'],
    },
    'render-new-session-each-attach': {
        'file': 'module/render.c',
        'old': ('        if (session->State == BcmDisplayGraphicsSessionOpen && session->DeviceId == graphicsDeviceId) {\n'
                '            return session;\n        }\n'),
        'new': '',
        'fails': ['render'],
    },
    'render-session-never-closed': {
        'file': 'module/render.c',
        'old': '        if (session->State != BcmDisplayGraphicsSessionOpen) {\n            continue;\n        }\n',
        'new': '        if (true) {\n            continue;\n        }\n',
        'fails': ['render'],
    },
    'render-zero-generation-accepted': {
        'file': 'module/render.c',
        'old': '    if (generation == 0) {',
        'new': '    if (false) {',
        'fails': ['render'],
    },
    'render-short-token-accepted': {
        'file': 'module/render.c',
        'old': '    if (token.Options.Data.SHM.Length < sizeof(GraphicsProgressRecord_t)) {',
        'new': '    if (false) {',
        'fails': ['render'],
    },
    'render-record-mapped-writable': {
        'file': 'module/render.c',
        'old': 'sizeof(GraphicsProgressRecord_t), SHM_ACCESS_READ);',
        'new': 'sizeof(GraphicsProgressRecord_t), SHM_ACCESS_READ | SHM_ACCESS_WRITE);',
        'fails': ['render'],
    },
    'render-map-failure-keeps-attachment': {
        'file': 'module/render.c',
        'old': ('        ERROR(__SOURCE_FORMAT "mapping the progress record failed: %u", __SOURCE_ARGS(source), status);\n'
                '        __ReleaseRecord(device, source);\n'),
        'new': '        ERROR(__SOURCE_FORMAT "mapping the progress record failed: %u", __SOURCE_ARGS(source), status);\n',
        'fails': ['render'],
    },
    'render-stopped-display-keeps-record': {
        'file': 'module/render.c',
        'old': '        if (source->Record != NULL) {\n            __ReleaseRecord(device, source);\n        }\n',
        'new': '',
        'fails': ['render'],
    },
    'render-no-address-keeps-attachment': {
        'file': 'module/render.c',
        'old': ('after the mapping", __SOURCE_ARGS(source));\n'
                '        __ReleaseRecord(device, source);\n'),
        'new': 'after the mapping", __SOURCE_ARGS(source));\n',
        'fails': ['render'],
    },
    'render-wrong-version-keeps-attachment': {
        'file': 'module/render.c',
        'old': ('              __SOURCE_ARGS(source), record->Version, GRAPHICS_PROGRESS_RECORD_VERSION);\n'
                '        __ReleaseRecord(device, source);\n'),
        'new': '              __SOURCE_ARGS(source), record->Version, GRAPHICS_PROGRESS_RECORD_VERSION);\n',
        'fails': ['render'],
    },
    'render-wrong-generation-keeps-attachment': {
        'file': 'module/render.c',
        'old': ('(unsigned long long)record->SessionGeneration, (unsigned long long)generation);\n'
                '        __ReleaseRecord(device, source);\n'),
        'new': '(unsigned long long)record->SessionGeneration, (unsigned long long)generation);\n',
        'fails': ['render'],
    },
    'render-stopped-display-releases-twice': {
        'file': 'module/render.c',
        'old': '        if (source->Record != NULL) {\n            __ReleaseRecord(device, source);\n        }\n',
        'new': ('        if (source->Record != NULL) {\n            __ReleaseRecord(device, source);\n'
                '            __ReleaseRecord(device, source);\n        }\n'),
        'fails': ['render'],
    },
    'render-version-unchecked': {
        'file': 'module/render.c',
        'old': '    if (record->Version != GRAPHICS_PROGRESS_RECORD_VERSION) {\n        ERROR(__SOURCE_FORMAT "the progress record has layout',
        'new': '    if (false) {\n        ERROR(__SOURCE_FORMAT "the progress record has layout',
        'fails': ['render'],
    },
    'render-generation-unchecked': {
        'file': 'module/render.c',
        'old': '    if (record->SessionGeneration != generation) {',
        'new': '    if (false) {',
        'fails': ['render'],
    },
    'render-read-ignores-version': {
        'file': 'module/render.c',
        'old': '    if (record->Version != GRAPHICS_PROGRESS_RECORD_VERSION) {\n        ERROR(__SOURCE_FORMAT "the progress record changed',
        'new': '    if (false) {\n        ERROR(__SOURCE_FORMAT "the progress record changed',
        'fails': ['render'],
    },
    'render-read-wrong-field': {
        'file': 'module/render.c',
        'old': 'progressOut->EndedThrough = atomic_load_explicit(&record->EndedThrough, memory_order_acquire);',
        'new': 'progressOut->EndedThrough = atomic_load_explicit(&record->AcceptedThrough, memory_order_acquire);',
        'fails': ['render'],
    },
    'render-destroy-keeps-record': {
        'file': 'module/render.c',
        'old': '    __ReleaseRecord(device, source);\n    free(source);\n}',
        'new': '    (void)device;\n    free(source);\n}',
        'fails': ['render'],
    },
    'render-stop-not-checked': {
        'file': 'module/render.c',
        'old': '    if (!__Stopping(device)) {\n        return OS_EOK;\n    }',
        'new': '    if (true || !__Stopping(device)) {\n        return OS_EOK;\n    }',
        'fails': ['render'],
    },
    'render-stop-leaves-queue': {
        'file': 'module/render.c',
        'old': '        done = device->Render.QueueHead == NULL;',
        'new': '        done = device->Render.State != BcmDisplaySetupRunning;',
        'fails': ['render'],
    },
    'render-search-ignores-stop': {
        'file': 'module/render.c',
        'old': 'while (device->Render.Search == BcmDisplaySearchWaiting && device->Render.State == BcmDisplaySetupRunning) {',
        'new': 'while (device->Render.Search == BcmDisplaySearchWaiting) {',
        'fails': ['render'],
    },
    'render-held-no-wake': {
        'file': 'module/render.c',
        'old': '    if (device->WakeWorker != NULL) {\n        device->WakeWorker();\n    }\n}\n\nstatic const',
        'new': '    (void)device;\n}\n\nstatic const',
        'fails': ['render'],
    },
    # Stage 4: the worker report of service.c.
    'service-no-render-sources': {
        'file': 'module/service.c',
        'old': '        .RenderSources = BcmDisplayRenderSourceOps(),\n',
        'new': '',
        'fails': ['render'],
    },
    'service-no-render-progress': {
        'file': 'module/service.c',
        'old': '    status = DisplayServiceRenderProgress(device->Display, now);\n',
        'new': '    status = OS_EOK;\n',
        'fails': ['render'],
    },
    'service-render-progress-wrong-time': {
        'file': 'module/service.c',
        'old': '    status = DisplayServiceRenderProgress(device->Display, now);\n',
        'new': '    status = DisplayServiceRenderProgress(device->Display, now - UINT64_C(16000000));\n',
        'fails': ['render'],
    },
    'service-render-progress-before-list-report': {
        'file': 'module/service.c',
        'old': '    __CountFrames(device, frames, now);\n',
        'new': '    __CountFrames(device, frames, now);\n    (void)DisplayServiceRenderProgress(device->Display, now);\n',
        'fails': ['render'],
    },
    # Stage 5 changed these two: the worker polls a held present only when
    # the render wait job does not work.
    'service-no-poll-while-held': {
        'file': 'module/service.c',
        'old': '    return !BcmDisplayRenderWaitWorks(device);',
        'new': '    return false;',
        'fails': ['render'],
    },
    'service-poll-always': {
        'file': 'module/service.c',
        'old': ('    if (!DisplayServiceRenderWaiting(device->Display, &wait)) {\n'
                '        return false;\n'
                '    }\n'
                '    return !BcmDisplayRenderWaitWorks(device);'),
        'new': '    (void)DisplayServiceRenderWaiting(device->Display, &wait);\n    return true;',
        'fails': ['render'],
    },
    # Stage 5 of the render wait design: the render wait job (render_wait.c)
    # and the futex calls on the record (record_futex.c).
    'futex-wait-private': {
        'file': 'module/record_futex.c',
        'old': '    parameters.Flags = FUTEX_FLAG_WAIT;',
        'new': '    parameters.Flags = FUTEX_FLAG_WAIT | FUTEX_FLAG_PRIVATE;',
        'fails': ['render'],
    },
    'futex-wait-reads-again': {
        'file': 'module/record_futex.c',
        'old': '    parameters.Expected0 = (int)seen;',
        'new': '    parameters.Expected0 = (int)atomic_load(&record->Changes);\n    (void)seen;',
        'fails': ['render'],
    },
    'futex-wait-without-deadline': {
        'file': 'module/record_futex.c',
        'old': '    parameters.Deadline = &until;',
        'new': '    parameters.Deadline = NULL;\n    (void)until;',
        'fails': ['render'],
    },
    'futex-wake-private': {
        'file': 'module/record_futex.c',
        'old': '    parameters.Flags = FUTEX_FLAG_WAKE;',
        'new': '    parameters.Flags = FUTEX_FLAG_WAKE | FUTEX_FLAG_PRIVATE;',
        'fails': ['render'],
    },
    'wait-blocks-unit': {
        'file': 'module/render_wait.c',
        'old': 'wait.Changes, wait.Deadline, __tls_current()->async_context);',
        'new': 'wait.Changes, wait.Deadline, NULL);',
        'fails': ['render'],
    },
    'wait-stale-value': {
        'file': 'module/render_wait.c',
        'old': 'status = BcmDisplayRecordWait(record, wait.Changes, wait.Deadline,',
        'new': 'status = BcmDisplayRecordWait(record, wait.Changes - 1U, wait.Deadline,',
        'fails': ['render'],
    },
    'wait-wrong-deadline': {
        'file': 'module/render_wait.c',
        'old': 'status = BcmDisplayRecordWait(record, wait.Changes, wait.Deadline,',
        'new': 'status = BcmDisplayRecordWait(record, wait.Changes, wait.Deadline + UINT64_C(16000000),',
        'fails': ['render'],
    },
    'wait-holds-module-lock': {
        'file': 'module/render_wait.c',
        'old': ('    usched_mtx_unlock(device->ModuleLock);\n\n'
                '    // No lock is held while the job waits'),
        'new': '\n    // No lock is held while the job waits',
        'fails': ['render'],
    },
    'wait-no-worker-wake': {
        'file': 'module/render_wait.c',
        'old': '    job->State = BcmDisplayRenderWaitIdle;\n    __WakeWorker(device);\n}',
        'new': '    job->State = BcmDisplayRenderWaitIdle;\n}',
        'fails': ['render'],
    },
    'wait-unseen-present-no-worker-wake': {
        'file': 'module/render_wait.c',
        'old': '        job->State = BcmDisplayRenderWaitIdle;\n        __WakeWorker(device);\n',
        'new': '        job->State = BcmDisplayRenderWaitIdle;\n',
        'fails': ['render'],
    },
    'wait-failure-keeps-futex': {
        'file': 'module/render_wait.c',
        'old': '        device->RenderWait.State = BcmDisplayRenderWaitFailed;\n',
        'new': '',
        'fails': ['render'],
    },
    'wait-failure-logged-twice': {
        'file': 'module/render_wait.c',
        'old': ('    if (device->RenderWait.State == BcmDisplayRenderWaitFailed) {\n'
                '        return;\n'
                '    }\n'
                '    ERROR('),
        'new': '    ERROR(',
        'fails': ['render'],
    },
    'wait-failure-no-worker-wake': {
        'file': 'module/render_wait.c',
        'old': ('    if (job->State == BcmDisplayRenderWaitFailed) {\n'
                '        __WakeWorker(device);\n'
                '        return;\n'
                '    }\n'),
        'new': ('    if (job->State == BcmDisplayRenderWaitFailed) {\n'
                '        return;\n'
                '    }\n'),
        'fails': ['render'],
    },
    'wait-ended-ignores-stop': {
        'file': 'module/render_wait.c',
        'old': ('    // The unload ended the wait.\n'
                '    if (job->State == BcmDisplayRenderWaitStopping) {\n'
                '        return;\n'
                '    }\n'),
        'new': '',
        'fails': ['render'],
    },
    'wait-new-look-wakes-worker': {
        'file': 'module/render_wait.c',
        'old': '    if (job->State == BcmDisplayRenderWaitLooking) {\n        return;\n    }\n',
        'new': '',
        'fails': ['render'],
    },
    'wait-released-source-wakes-worker': {
        'file': 'module/render_wait.c',
        'old': ('    if (job->Source == NULL) {\n'
                '        if (job->State == BcmDisplayRenderWaitFailed) {\n'
                '            __WakeWorker(device);\n'
                '        } else {\n'
                '            job->State = BcmDisplayRenderWaitLooking;\n'
                '        }\n'
                '        return;\n'
                '    }\n'),
        'new': '',
        'fails': ['render'],
    },
    'wait-error-before-released-source': {
        'file': 'module/render_wait.c',
        'old': ('    if (job->Source == NULL) {\n'
                '        if (job->State == BcmDisplayRenderWaitFailed) {\n'
                '            __WakeWorker(device);\n'
                '        } else {\n'
                '            job->State = BcmDisplayRenderWaitLooking;\n'
                '        }\n'
                '        return;\n'
                '    }\n'
                '    if (status != OS_EOK && status != OS_EINTERRUPTED && status != OS_ETIMEOUT) {\n'
                '        __Fail(device, name, "waiting on the progress record", status);\n'
                '    }\n'),
        'new': ('    if (status != OS_EOK && status != OS_EINTERRUPTED && status != OS_ETIMEOUT) {\n'
                '        __Fail(device, name, "waiting on the progress record", status);\n'
                '    }\n'
                '    if (job->Source == NULL) {\n'
                '        if (job->State == BcmDisplayRenderWaitFailed) {\n'
                '            __WakeWorker(device);\n'
                '        } else {\n'
                '            job->State = BcmDisplayRenderWaitLooking;\n'
                '        }\n'
                '        return;\n'
                '    }\n'),
        'fails': ['render'],
    },
    'wait-released-failed-no-worker-wake': {
        'file': 'module/render_wait.c',
        'old': ('        if (job->State == BcmDisplayRenderWaitFailed) {\n'
                '            __WakeWorker(device);\n'
                '        } else {\n'),
        'new': ('        if (job->State == BcmDisplayRenderWaitFailed) {\n'
                '        } else {\n'),
        'fails': ['render'],
    },
    'wait-fail-leaves-stopping': {
        'file': 'module/render_wait.c',
        'old': ('    if (device->RenderWait.State != BcmDisplayRenderWaitStopping) {\n'
                '        device->RenderWait.State = BcmDisplayRenderWaitFailed;\n'
                '    }\n'),
        'new': '    device->RenderWait.State = BcmDisplayRenderWaitFailed;\n',
        'fails': ['render'],
    },
    'wait-wake-without-waiter-fails': {
        'file': 'module/render_wait.c',
        'old': '    if (status != OS_EOK && status != OS_ENOENT) {\n        __Fail(device, &name, call, status);',
        'new': '    if (status != OS_EOK) {\n        __Fail(device, &name, call, status);',
        'fails': ['render'],
    },
    'wait-stepped-ignores-source': {
        'file': 'module/render_wait.c',
        'old': 'if (held && wait.Source == job->Source && wait.Deadline == job->Deadline) {',
        'new': 'if (held && wait.Deadline == job->Deadline) {',
        'fails': ['render'],
    },
    'wait-note-every-wake': {
        'file': 'module/render_wait.c',
        'old': '        job->WakeNote = BcmDisplayRecordWakeLogged;\n',
        'new': '',
        'fails': ['render'],
    },
    'wait-no-note': {
        'file': 'module/render_wait.c',
        'old': '    if (status == OS_EOK && job->WakeNote == BcmDisplayRecordWakeNotLogged) {',
        'new': '    if (false && job->WakeNote == BcmDisplayRecordWakeNotLogged) {',
        'fails': ['render'],
    },
    'wait-stepped-no-look': {
        'file': 'module/render_wait.c',
        'old': '            job->State = BcmDisplayRenderWaitLooking;\n            usched_cnd_notify_one(&job->Changed);\n',
        'new': '',
        'fails': ['render'],
    },
    'wait-stepped-no-wake': {
        'file': 'module/render_wait.c',
        'old': '    __WakeJob(device, job->Source, "waking the job for a new look");\n',
        'new': '',
        'fails': ['render'],
    },
    'wait-stepped-wakes-same-present': {
        'file': 'module/render_wait.c',
        'old': '    if (held && wait.Source == job->Source && wait.Deadline == job->Deadline) {',
        'new': '    if (false) {',
        'fails': ['render'],
    },
    'wait-forget-no-wake': {
        'file': 'module/render_wait.c',
        'old': '    __WakeJob(device, source, "waking the job before the record is released");\n',
        'new': '',
        'fails': ['render'],
    },
    'wait-forget-keeps-source': {
        'file': 'module/render_wait.c',
        'old': '    __WakeJob(device, source, "waking the job before the record is released");\n    job->Source = NULL;\n',
        'new': '    __WakeJob(device, source, "waking the job before the record is released");\n',
        'fails': ['render'],
    },
    'wait-forget-any-record': {
        'file': 'module/render_wait.c',
        'old': '    if (job->Source != source) {\n        return;\n    }',
        'new': '    if (job->Source == NULL) {\n        return;\n    }',
        'fails': ['render'],
    },
    'wait-stop-no-wake': {
        'file': 'module/render_wait.c',
        'old': '        status = BcmDisplayRecordWake(job->Source->Record);\n',
        'new': '        status = OS_EOK;\n',
        'fails': ['render'],
    },
    'wait-stop-not-noted': {
        'file': 'module/render_wait.c',
        'old': '    job->State = BcmDisplayRenderWaitStopping;\n',
        'new': '',
        'fails': ['render'],
    },
    'wait-works-after-failure': {
        'file': 'module/render_wait.c',
        'old': ('    return device->RenderWait.State != BcmDisplayRenderWaitFailed &&\n'
                '           device->RenderWait.State != BcmDisplayRenderWaitStopping;'),
        'new': '    return device->RenderWait.State != BcmDisplayRenderWaitStopping;',
        'fails': ['render'],
    },
    'render-release-before-forget': {
        'file': 'module/render.c',
        'old': ('    if (source->Record != NULL) {\n'
                '        BcmDisplayRenderWaitForget(device, source);\n'
                '    }\n'
                '    source->Record = NULL;\n'
                '    status = SHMRelease(&source->RecordHandle);\n'),
        'new': ('    status = SHMRelease(&source->RecordHandle);\n'
                '    if (source->Record != NULL) {\n'
                '        BcmDisplayRenderWaitForget(device, source);\n'
                '    }\n'
                '    source->Record = NULL;\n'),
        'fails': ['render'],
    },
    'service-no-stepped': {
        'file': 'module/service.c',
        'old': '    BcmDisplayRenderWaitStepped(device);\n',
        'new': '',
        'fails': ['render'],
    },
    # The session handles (docs/display-session-end-design.md, stages 2 and 4). The queue, the
    # registration and the job are in modules/graphics/session-handle ('tree').
    'handles-token-after-release': {
        'tree': 'session-handle',
        'file': 'service.c',
        'old': '    status = OSGrantTokenCreate(resourceId, &options, &token);',
        'new': ('    (void)OSHandleRelease(&firstReference);\n'
                '    status = OSGrantTokenCreate(resourceId, &options, &token);'),
        'fails': ['handles'],
    },
    'handles-first-reference-kept': {
        'tree': 'session-handle',
        'file': 'service.c',
        'old': '    status = OSHandleRelease(&firstReference);',
        'new': '    status = OS_EOK;',
        'fails': ['handles'],
    },
    'handles-token-reusable': {
        'tree': 'session-handle',
        'file': 'service.c',
        'old': '    options.Flags = GrantTokenFlagsSingleUse;',
        'new': '    options.Flags = 0;',
        'fails': ['handles'],
    },
    'handles-token-any-group': {
        'tree': 'session-handle',
        'file': 'service.c',
        'old': '    options.TargetGlobalHandleID = (uuid_t)principal;',
        'new': '    options.TargetGlobalHandleID = (uuid_t)principal + 1U;',
        'fails': ['handles'],
    },
    'handles-wide-principal': {
        'tree': 'session-handle',
        'file': 'service.c',
        'old': '    if (principal == 0 || principal > UINT32_MAX) {',
        'new': '    if (principal == 0) {',
        'fails': ['handles'],
    },
    'handles-failed-token-keeps-reference': {
        'tree': 'session-handle',
        'file': 'service.c',
        'old': '        undoStatus = OSHandleRelease(&firstReference);',
        'new': '        undoStatus = OS_EOK;',
        'fails': ['handles'],
    },
    'handles-failed-release-keeps-token': {
        'tree': 'session-handle',
        'file': 'service.c',
        'old': '        undoStatus = OSGrantTokenRevoke(token.ControlHandleID);',
        'new': '        undoStatus = OS_EOK;',
        'fails': ['handles'],
    },
    'handles-made-after-stop': {
        'tree': 'session-handle',
        'file': 'service.c',
        'old': ('    if (service->State != SessionHandleServiceRunning) {\n'
                '        return OS_EBUSY;\n'
                '    }'),
        'new': '    (void)service;',
        'fails': ['handles'],
    },
    'handles-revoke-nothing': {
        'tree': 'session-handle',
        'file': 'service.c',
        'old': '    return OSGrantTokenRevoke(token->ControlHandleID);',
        'new': '    (void)token;\n    return OS_EOK;',
        'fails': ['handles'],
    },
    'handles-calls-without-device': {
        'file': 'module/session_handle.c',
        'old': '        .Revoke = __RevokeSessionHandle,\n        .Context = device',
        'new': '        .Revoke = __RevokeSessionHandle,\n        .Context = NULL',
        'fails': ['handles'],
    },
    'handles-end-without-device': {
        'file': 'module/session_handle.c',
        'old': '        .EndSession = __EndSession,\n        .Context = device',
        'new': '        .EndSession = __EndSession,\n        .Context = NULL',
        'fails': ['handles'],
    },
    'start-keeps-queue': {
        'tree': 'session-handle',
        'file': 'service.c',
        'old': ('        OSHandleDestroy(&service->CleanupQueue);\n'
                '        return status;'),
        'new': '        return status;',
        'fails': ['handles'],
    },
    'start-keeps-registration': {
        'tree': 'session-handle',
        'file': 'service.c',
        'old': ('        OSHandleDestroy(&service->Registration);\n'
                '        OSHandleDestroy(&service->CleanupQueue);\n'
                '        return OS_EOOM;'),
        'new': ('        OSHandleDestroy(&service->CleanupQueue);\n'
                '        return OS_EOOM;'),
        'fails': ['handles'],
    },
    'start-keeps-running': {
        'tree': 'session-handle',
        'file': 'service.c',
        'old': '        service->State = SessionHandleServiceNone;\n',
        'new': '',
        'fails': ['handles'],
    },
    'cleanup-one-read': {
        'tree': 'session-handle',
        'file': 'service.c',
        'old': '    } while (count != 0);',
        'new': '    } while (false);',
        'fails': ['handles'],
    },
    'cleanup-waits-with-lock': {
        'tree': 'session-handle',
        'file': 'service.c',
        'old': '    status = OSNotificationQueueWait(&service->CleanupQueue, &event, 1, 0, NULL, &eventCount, asyncContext);',
        'new': ('    usched_mtx_lock(service->Config.Lock);\n'
                '    status = OSNotificationQueueWait(&service->CleanupQueue, &event, 1, 0, NULL, &eventCount, asyncContext);\n'
                '    usched_mtx_unlock(service->Config.Lock);'),
        'fails': ['handles'],
    },
    'cleanup-blocking-wait': {
        'tree': 'session-handle',
        'file': 'service.c',
        'old': '&eventCount, asyncContext);',
        'new': '&eventCount, NULL);',
        'fails': ['handles'],
    },
    'cleanup-without-lock': {
        'tree': 'session-handle',
        'file': 'service.c',
        'old': ('    usched_mtx_lock(config->Lock);\n'
                '    if (service->State != SessionHandleServiceRunning) {\n'
                '        usched_mtx_unlock(config->Lock);\n'
                '        return false;\n'
                '    }\n'
                '    for (i = 0; i < count; i++) {'),
        'new': ('    usched_mtx_lock(config->Lock);\n'
                '    if (service->State != SessionHandleServiceRunning) {\n'
                '        usched_mtx_unlock(config->Lock);\n'
                '        return false;\n'
                '    }\n'
                '    usched_mtx_unlock(config->Lock);\n'
                '    for (i = 0; i < count; i++) {'),
        'fails': ['handles'],
    },
    'cleanup-read-failure-ends-job': {
        'tree': 'session-handle',
        'file': 'service.c',
        'old': ('            ERROR("%s: reading the closed session handles failed: %u", name, status);\n'
                '            return true;'),
        'new': ('            ERROR("%s: reading the closed session handles failed: %u", name, status);\n'
                '            return false;'),
        'fails': ['handles'],
    },
    'cleanup-wait-failure-ends-job': {
        'tree': 'session-handle',
        'file': 'service.c',
        'old': ('        }\n'
                '        return true;\n'
                '    }\n'
                '\n'
                '    // A wakeup only says'),
        'new': ('        }\n'
                '        return false;\n'
                '    }\n'
                '\n'
                '    // A wakeup only says'),
        'fails': ['handles'],
    },
    'cleanup-no-pause-after-failed-wait': {
        'tree': 'session-handle',
        'file': 'service.c',
        'old': '            if (usched_job_sleep_us(SESSION_HANDLE_FAILED_WAIT_PAUSE_US) != 0) {',
        'new': '            if (false) {',
        'fails': ['handles'],
    },
    'cleanup-interrupt-is-failure': {
        'tree': 'session-handle',
        'file': 'service.c',
        'old': '        if (status != OS_EINTERRUPTED) {',
        'new': '        if (true) {',
        'fails': ['handles'],
    },
    'cleanup-logs-unknown-id': {
        'file': 'module/session_handle.c',
        'old': '    } else if (status != OS_EOK && status != OS_ENOENT) {',
        'new': '    } else if (status != OS_EOK) {',
        'fails': ['handles'],
    },
    'cleanup-ignores-errors': {
        'file': 'module/session_handle.c',
        'old': '    } else if (status != OS_EOK && status != OS_ENOENT) {',
        'new': '    } else if (false) {',
        'fails': ['handles'],
    },
    'cleanup-ends-sessions-after-stop': {
        'tree': 'session-handle',
        'file': 'service.c',
        'old': ('    if (service->State != SessionHandleServiceRunning) {\n'
                '        usched_mtx_unlock(config->Lock);\n'
                '        return false;'),
        'new': ('    if (false) {\n'
                '        usched_mtx_unlock(config->Lock);\n'
                '        return false;'),
        'fails': ['handles'],
    },
    'cleanup-reads-after-stop': {
        'tree': 'session-handle',
        'file': 'service.c',
        'old': '    if (__Stopping(service)) {\n        return false;\n    }',
        'new': '    (void)__Stopping;',
        'fails': ['handles'],
    },
    'cleanup-no-display-guard': {
        'file': 'module/session_handle.c',
        'old': ('    if (device->Display == NULL) {\n'
                '        return;\n'
                '    }'),
        'new': '',
        'fails': ['handles'],
    },
    'stop-no-wake': {
        'tree': 'session-handle',
        'file': 'service.c',
        'old': '    status = OSNotificationQueuePost(&service->Registration, IOSETIN);',
        'new': '    status = OS_EOK;',
        'fails': ['handles'],
    },
    'stop-no-state': {
        'tree': 'session-handle',
        'file': 'service.c',
        'old': '    service->State = SessionHandleServiceStopping;\n',
        'new': '',
        'fails': ['handles'],
    },
    'close-queue-first': {
        'tree': 'session-handle',
        'file': 'service.c',
        'old': ('    OSHandleDestroy(&service->Registration);\n'
                '    OSHandleDestroy(&service->CleanupQueue);'),
        'new': ('    OSHandleDestroy(&service->CleanupQueue);\n'
                '    OSHandleDestroy(&service->Registration);'),
        'fails': ['handles'],
    },
    'cleanup-busy-is-error': {
        'file': 'module/session_handle.c',
        'old': '    if (status == OS_EBUSY) {',
        'new': '    if (false) {',
        'fails': ['handles'],
    },
    'close-while-job-runs': {
        'tree': 'session-handle',
        'file': 'service.c',
        'old': ('    if (service->State != SessionHandleServiceStopping) {\n'
                '        return;\n'
                '    }\n\n'
                '    // The registration goes first.'),
        'new': ('    if (service->State == SessionHandleServiceNone) {\n'
                '        return;\n'
                '    }\n\n'
                '    // The registration goes first.'),
        'fails': ['handles'],
    },
    'close-while-running': {
        'tree': 'session-handle',
        'file': 'service.c',
        'old': ('    if (service->State != SessionHandleServiceStopping) {\n'
                '        return;\n'
                '    }\n'
                '\n'
                '    // The registration goes first.'),
        'new': '    // The registration goes first.',
        'fails': ['handles'],
    },
    # The module as a client of the graphics service (stage 4).
    'render-token-imported-again': {
        'file': 'module/render.c',
        'old': '    if (__SameSession(session, driverId, &reference)) {',
        'new': '    if (false && __SameSession(session, driverId, &reference)) {',
        'fails': ['render'],
    },
    'render-new-session-not-seen': {
        'file': 'module/render.c',
        'old': '           session->Generation == reference->Generation;',
        'new': '           reference->Generation != 0;',
        'fails': ['render'],
    },
    'render-old-handle-kept': {
        'file': 'module/render.c',
        'old': '    __CloseSessionHandle(session);\n    status = __ImportSessionHandle(',
        'new': '    status = __ImportSessionHandle(',
        'fails': ['render'],
    },
    'render-session-without-handle': {
        'file': 'module/render.c',
        'old': ('    status = OSHandleImport(&token, handleOut);\n'
                '    if (status != OS_EOK) {'),
        'new': ('    status = OSHandleImport(&token, handleOut);\n'
                '    if (false) {'),
        'fails': ['render'],
    },
    'render-failed-import-keeps-session': {
        'file': 'module/render.c',
        'old': ('              __SOURCE_ARGS(source), token.ExportGlobalHandleID, driverId, status);\n'
                '        __CloseSession(driverId, source->GraphicsDeviceId, reference);\n'),
        'new': '              __SOURCE_ARGS(source), token.ExportGlobalHandleID, driverId, status);\n',
        'fails': ['render'],
    },
    'render-invalid-token-keeps-session': {
        'file': 'module/render.c',
        'old': ('              __SOURCE_ARGS(source), wireToken->export_id, driverId, status);\n'
                '        __CloseSession(driverId, source->GraphicsDeviceId, reference);\n'),
        'new': '              __SOURCE_ARGS(source), wireToken->export_id, driverId, status);\n',
        'fails': ['render'],
    },
    'render-close-keeps-handle': {
        'file': 'module/render.c',
        'old': '        __CloseSessionHandle(session);\n    }\n}',
        'new': '        session->State = BcmDisplayGraphicsSessionFree;\n    }\n}',
        'fails': ['render'],
    },
    'render-handle-before-close': {
        'file': 'module/render.c',
        'old': ('        __CloseSession(session->DriverId, session->DeviceId, &reference);\n'
                '        __CloseSessionHandle(session);\n'),
        'new': ('        __CloseSessionHandle(session);\n'
                '        __CloseSession(session->DriverId, session->DeviceId, &reference);\n'),
        'fails': ['render'],
    },
    # Stage 3a of docs/display-mode-setting-design.md: a mode as an argument.
    'avi-no-underscan': {
        'file': 'hardware/common/avi.c',
        'old': '__AVI_BYTE1_ACTIVE_FORMAT | __AVI_BYTE1_UNDERSCAN;',
        'new': '__AVI_BYTE1_ACTIVE_FORMAT;',
        'fails': ['modes'],
    },
    'avi-limited-range': {
        'file': 'hardware/common/avi.c',
        'old': '__AVI_BYTE3_FULL_RANGE    (2U << 2)',
        'new': '__AVI_BYTE3_FULL_RANGE    (1U << 2)',
        'fails': ['modes'],
    },
    'avi-4-3-as-16-9': {
        'file': 'hardware/common/avi.c',
        'old': '            return __AVI_BYTE2_4_3;',
        'new': '            return __AVI_BYTE2_16_9;',
        'fails': ['modes'],
    },
    'avi-shape-always-16-9': {
        'file': 'hardware/common/avi.c',
        'old': '__AspectField(timing->Shape) |',
        'new': '__AspectField(BcmDisplayShape16To9) |',
        'fails': ['modes'],
    },
    'avi-no-active-shape': {
        'file': 'hardware/common/avi.c',
        'old': '__AspectField(timing->Shape) | __AVI_BYTE2_SAME;',
        'new': '__AspectField(timing->Shape);',
        'fails': ['modes'],
    },
    'avi-code-beside-hdmi-code': {
        'file': 'hardware/common/avi.c',
        'old': 'timing->HdmiVideoCode != 0 ? 0 : (timing->Vic & 0x7FU)',
        'new': 'timing->Vic & 0x7FU',
        'fails': ['modes'],
    },
    'vendor-short-length': {
        'file': 'hardware/common/avi.c',
        'old': 'frameOut[2] = __VENDOR_PAYLOAD_BYTES + 1U;',
        'new': 'frameOut[2] = __VENDOR_PAYLOAD_BYTES;',
        'fails': ['modes'],
    },
    'vendor-long-length-without-code': {
        'file': 'hardware/common/avi.c',
        'old': 'frameOut[2] = __VENDOR_PAYLOAD_BYTES;\n',
        'new': 'frameOut[2] = __VENDOR_PAYLOAD_BYTES + 1U;\n',
        'fails': ['modes'],
    },
    'vendor-ieee-bytes-swapped': {
        'file': 'hardware/common/avi.c',
        'old': 'frameOut[4] = __VENDOR_IEEE_BYTE0;\n    frameOut[5] = __VENDOR_IEEE_BYTE1;',
        'new': 'frameOut[4] = __VENDOR_IEEE_BYTE1;\n    frameOut[5] = __VENDOR_IEEE_BYTE0;',
        'fails': ['modes'],
    },
    'vendor-no-format': {
        'file': 'hardware/common/avi.c',
        'old': '        frameOut[7] = __VENDOR_FORMAT_CODE;\n',
        'new': '',
        'fails': ['modes'],
    },
    'vendor-code-always-one': {
        'file': 'hardware/common/avi.c',
        'old': 'frameOut[8] = timing->HdmiVideoCode;',
        'new': 'frameOut[8] = 1U;',
        'fails': ['modes'],
    },
    'packet-word-bytes-shifted': {
        'file': 'hardware/common/avi.c',
        'old': '&bytes[(word / 2U) * 7U]',
        'new': '&bytes[(word / 2U) * 8U]',
        'fails': ['modes'],
    },
    'hsm-without-margin': {
        'file': 'hardware/common/mode.c',
        'old': '(tmdsRateHz / 100ULL) * 101ULL',
        'new': 'tmdsRateHz',
        'fails': ['modes'],
    },
    'bvb-faster-at-297-mhz': {
        'file': 'hardware/common/mode.c',
        'old': 'tmdsRateHz > 297000000ULL',
        'new': 'tmdsRateHz >= 297000000ULL',
        'fails': ['modes'],
    },
    'bvb-slow-above-148-mhz': {
        'file': 'hardware/common/mode.c',
        'old': 'tmdsRateHz > 148500000ULL',
        'new': 'tmdsRateHz > 297000000ULL',
        'fails': ['modes'],
    },
    'stop-two-frames': {
        'file': 'hardware/common/mode.c',
        'old': '__VIDEO_STOP_FRAMES 3U',
        'new': '__VIDEO_STOP_FRAMES 2U',
        'fails': ['modes'],
    },
    'stop-without-minimum': {
        'file': 'hardware/common/mode.c',
        'old': 'return timeout > __VIDEO_STOP_MIN_US ? (uint32_t)timeout : __VIDEO_STOP_MIN_US;',
        'new': 'return (uint32_t)timeout;',
        'fails': ['modes'],
    },
    'stop-minimum-only': {
        'file': 'hardware/common/mode.c',
        'old': 'return timeout > __VIDEO_STOP_MIN_US ? (uint32_t)timeout : __VIDEO_STOP_MIN_US;',
        'new': '(void)timeout;\n    return __VIDEO_STOP_MIN_US;',
        'fails': ['modes'],
    },
    'frames-no-default-rate': {
        'file': 'hardware/common/mode.c',
        'old': 'refreshMillihertz = __DEFAULT_REFRESH_MILLIHERTZ;',
        'new': 'refreshMillihertz = 30000U;',
        'fails': ['modes'],
    },
    'hdmi5-row-end-exclusive': {
        'file': 'hardware/bcm2711/hdmi5.c',
        'old': 'tmdsHz <= g_laneRows[i].MaxHz',
        'new': 'tmdsHz < g_laneRows[i].MaxHz',
        'fails': ['modes'],
    },
    'hdmi5-last-row-for-all': {
        'file': 'hardware/bcm2711/hdmi5.c',
        'old': '    return NULL;\n}',
        'new': '    return &g_laneRows[sizeof(g_laneRows) / sizeof(g_laneRows[0]) - 1U];\n}',
        'fails': ['modes'],
    },
    'hdmi5-packets-off-for-each': {
        'file': 'hardware/bcm2711/hdmi5.c',
        'old': 'config & ~slotBit)',
        'new': 'HDMI5_RAM_PACKET_ENABLE)',
        'fails': ['modes'],
    },
    'hdmi5-own-bit-not-cleared': {
        'file': 'hardware/bcm2711/hdmi5.c',
        'old': '!BcmDisplayRegWrite(&hw->Config.Hdmi.Hdmi, HDMI5_RAM_PACKET_CONFIG, config & ~slotBit)',
        'new': 'false',
        'fails': ['modes'],
    },
    'hdmi5-packets-not-switched-off': {
        'file': 'hardware/bcm2711/hdmi5.c',
        'old': '!BcmDisplayRegWrite(&hw->Config.Hdmi.Hdmi, HDMI5_RAM_PACKET_CONFIG, HDMI5_RAM_PACKET_ENABLE)) {\n        return __Failed(hw, "packet switch off"',
        'new': 'false) {\n        return __Failed(hw, "packet switch off"',
        'fails': ['modes'],
    },
    'hdmi5-rest-of-slot-kept': {
        'file': 'hardware/bcm2711/hdmi5.c',
        'old': 'word < BCM_DISPLAY_HDMI_PACKET_STRIDE / sizeof(uint32_t)',
        'new': 'word < 6U',
        'fails': ['modes'],
    },
    'hdmi5-packet-in-avi-slot': {
        'file': 'hardware/bcm2711/hdmi5.c',
        'old': 'offset = slot * BCM_DISPLAY_HDMI_PACKET_STRIDE',
        'new': 'offset = BCM_DISPLAY_AVI_PACKET_ID * BCM_DISPLAY_HDMI_PACKET_STRIDE',
        'fails': ['modes'],
    },
    'hdmi5-wait-for-avi-bit': {
        'file': 'hardware/bcm2711/hdmi5.c',
        'old': '(status & slotBit) != 0',
        'new': '(status & (1U << BCM_DISPLAY_AVI_PACKET_ID)) != 0',
        'fails': ['modes'],
    },
    'hdmi5-no-idle-wait': {
        'file': 'hardware/bcm2711/hdmi5.c',
        'old': '    status = __WaitForPacket(hw, name, slotBit, false, &reached);',
        'new': '    reached = true;\n    status = OS_EOK;',
        'fails': ['modes'],
    },
    'hdmi5-vendor-not-asked': {
        'file': 'hardware/bcm2711/hdmi5.c',
        'old': ' || !mode->VendorPacket) {',
        'new': ') {',
        'fails': ['modes'],
    },
    'hdmi5-vendor-never': {
        'file': 'hardware/bcm2711/hdmi5.c',
        'old': '!mode->VendorPacket) {',
        'new': 'true) {',
        'fails': ['modes'],
    },
    'hdmi5-dvi-gets-packets': {
        'file': 'hardware/bcm2711/hdmi5.c',
        'old': 'mode->Signal != BcmDisplaySignalHdmi',
        'new': 'false',
        'fails': ['modes'],
    },
    'hdmi5-dvi-keeps-mode-bit': {
        'file': 'hardware/bcm2711/hdmi5.c',
        'old': 'sched &= ~HDMI5_SCHED_MODE_HDMI;',
        'new': '(void)sched;',
        'fails': ['modes'],
    },
    'hdmi5-dvi-waits-for-active': {
        'file': 'hardware/bcm2711/hdmi5.c',
        'old': '((sched & HDMI5_SCHED_HDMI_ACTIVE) != 0) == hdmi',
        'new': '(sched & HDMI5_SCHED_HDMI_ACTIVE) != 0',
        'fails': ['modes'],
    },
    'hdmi5-sync-polarity-swapped': {
        'file': 'hardware/bcm2711/hdmi5.c',
        'old': '!mode->Timing.VSyncPositive',
        'new': '!mode->Timing.HSyncPositive',
        'fails': ['modes'],
    },
    'bcm2711-refresh-not-kept': {
        'file': 'hardware/bcm2711/backend.c',
        'old': '    hw->RefreshMillihertz = timing->RefreshMillihertz;\n',
        'new': '',
        'fails': ['modes'],
    },
    'bcm2711-refused-clock-ignored': {
        'file': 'hardware/bcm2711/backend.c',
        'old': '    status = __RaiseClocks(hw, timing);\n    if (status != OS_EOK) {',
        'new': '    status = __RaiseClocks(hw, timing);\n    if (false) {',
        'fails': ['modes'],
    },
    'pv2-fixed-stop-time': {
        'file': 'hardware/bcm2711/pv2.c',
        'old': 'BcmDisplayVideoStopTimeoutUs(hw->RefreshMillihertz)',
        'new': '50000U',
        'fails': ['modes'],
    },
    'hdmi6-row-end-exclusive': {
        'file': 'hardware/bcm2712/hdmi6.c',
        'old': 'tmdsHz <= g_laneRows[i].MaxHz',
        'new': 'tmdsHz < g_laneRows[i].MaxHz',
        'fails': ['modes'],
    },
    'hdmi6-last-row-for-all': {
        'file': 'hardware/bcm2712/hdmi6.c',
        'old': '    return NULL;\n}',
        'new': '    return &g_laneRows[sizeof(g_laneRows) / sizeof(g_laneRows[0]) - 1U];\n}',
        'fails': ['modes'],
    },
    'hdmi6-packets-off-for-each': {
        'file': 'hardware/bcm2712/hdmi6.c',
        'old': 'config & ~slotBit)',
        'new': 'HDMI6_RAM_PACKET_ENABLE)',
        'fails': ['modes'],
    },
    'hdmi6-own-bit-not-cleared': {
        'file': 'hardware/bcm2712/hdmi6.c',
        'old': '!BcmDisplayRegWrite(&hw->Config.Hdmi.Hdmi, HDMI6_RAM_PACKET_CONFIG, config & ~slotBit)',
        'new': 'false',
        'fails': ['modes'],
    },
    'hdmi6-packets-not-switched-off': {
        'file': 'hardware/bcm2712/hdmi6.c',
        'old': '!BcmDisplayRegWrite(&hw->Config.Hdmi.Hdmi, HDMI6_RAM_PACKET_CONFIG, HDMI6_RAM_PACKET_ENABLE)) {\n        return __Failed(hw, "packet switch off"',
        'new': 'false) {\n        return __Failed(hw, "packet switch off"',
        'fails': ['modes'],
    },
    'hdmi6-rest-of-slot-kept': {
        'file': 'hardware/bcm2712/hdmi6.c',
        'old': 'word < BCM_DISPLAY_HDMI_PACKET_STRIDE / sizeof(uint32_t)',
        'new': 'word < 6U',
        'fails': ['modes'],
    },
    'hdmi6-packet-in-avi-slot': {
        'file': 'hardware/bcm2712/hdmi6.c',
        'old': 'offset = slot * BCM_DISPLAY_HDMI_PACKET_STRIDE',
        'new': 'offset = BCM_DISPLAY_AVI_PACKET_ID * BCM_DISPLAY_HDMI_PACKET_STRIDE',
        'fails': ['modes'],
    },
    'hdmi6-wait-for-avi-bit': {
        'file': 'hardware/bcm2712/hdmi6.c',
        'old': '(status & slotBit) != 0',
        'new': '(status & (1U << BCM_DISPLAY_AVI_PACKET_ID)) != 0',
        'fails': ['modes'],
    },
    'hdmi6-no-idle-wait': {
        'file': 'hardware/bcm2712/hdmi6.c',
        'old': '    status = __WaitForPacket(hw, name, slotBit, false, &reached);',
        'new': '    reached = true;\n    status = OS_EOK;',
        'fails': ['modes'],
    },
    'hdmi6-vendor-not-asked': {
        'file': 'hardware/bcm2712/hdmi6.c',
        'old': ' || !mode->VendorPacket) {',
        'new': ') {',
        'fails': ['modes'],
    },
    'hdmi6-vendor-never': {
        'file': 'hardware/bcm2712/hdmi6.c',
        'old': '!mode->VendorPacket) {',
        'new': 'true) {',
        'fails': ['modes'],
    },
    'hdmi6-dvi-gets-packets': {
        'file': 'hardware/bcm2712/hdmi6.c',
        'old': 'mode->Signal != BcmDisplaySignalHdmi',
        'new': 'false',
        'fails': ['modes'],
    },
    'hdmi6-dvi-keeps-mode-bit': {
        'file': 'hardware/bcm2712/hdmi6.c',
        'old': 'sched &= ~HDMI6_SCHED_MODE_HDMI;',
        'new': '(void)sched;',
        'fails': ['modes'],
    },
    'hdmi6-dvi-waits-for-active': {
        'file': 'hardware/bcm2712/hdmi6.c',
        'old': '((sched & HDMI6_SCHED_HDMI_ACTIVE) != 0) == hdmi',
        'new': '(sched & HDMI6_SCHED_HDMI_ACTIVE) != 0',
        'fails': ['modes'],
    },
    'hdmi6-sync-polarity-swapped': {
        'file': 'hardware/bcm2712/hdmi6.c',
        'old': '!mode->Timing.VSyncPositive',
        'new': '!mode->Timing.HSyncPositive',
        'fails': ['modes'],
    },
    'bcm2712-refresh-not-kept': {
        'file': 'hardware/bcm2712/backend.c',
        'old': '    hw->RefreshMillihertz = timing->RefreshMillihertz;\n',
        'new': '',
        'fails': ['modes'],
    },
    'bcm2712-refused-clock-ignored': {
        'file': 'hardware/bcm2712/backend.c',
        'old': '    status = __RaiseClocks(hw, timing);\n    if (status != OS_EOK) {',
        'new': '    status = __RaiseClocks(hw, timing);\n    if (false) {',
        'fails': ['modes'],
    },
    'pv0-fixed-stop-time': {
        'file': 'hardware/bcm2712/pv0.c',
        'old': 'BcmDisplayVideoStopTimeoutUs(hw->RefreshMillihertz)',
        'new': '50000U',
        'fails': ['modes'],
    },
    'hdmi5-297-mhz-data-lanes': {
        'file': 'hardware/bcm2711/hdmi5.c',
        'old': '{ 0x2U, 0x0DU, 0x12U, 0x1U }',
        'new': '{ 0x0U, 0x0FU, 0x12U, 0x1U }',
        'fails': ['modes'],
    },
    'hdmi5-297-mhz-clock-lane': {
        'file': 'hardware/bcm2711/hdmi5.c',
        'old': '{ 0x0U, 0x0CU, 0x18U, 0xFU }',
        'new': '{ 0x0U, 0x0CU, 0x18U, 0x3U }',
        'fails': ['modes'],
    },
    'hdmi5-250-mhz-data-lanes': {
        'file': 'hardware/bcm2711/hdmi5.c',
        'old': '{ 0x0U, 0x0FU, 0x12U, 0x1U }',
        'new': '{ 0x0U, 0x09U, 0x12U, 0x0U }',
        'fails': ['modes'],
    },
    'hdmi5-vco-select': {
        'file': 'hardware/bcm2711/hdmi5.c',
        'old': 'vco > 4500000000ULL',
        'new': 'vco > 5000000000ULL',
        'fails': ['modes'],
    },
    'hdmi5-charge-pump': {
        'file': 'hardware/bcm2711/hdmi5.c',
        'old': 'vcoFreq < 3700000000ULL ? 0x1CU',
        'new': 'vcoFreq < 3800000000ULL ? 0x1CU',
        'fails': ['modes'],
    },
    'hdmi5-pll-reset-early': {
        'file': 'hardware/bcm2711/hdmi5.c',
        'old': '    reg |= HDMI5_PHY_RST_PLL_RESETB | HDMI5_PHY_RST_PLLDIV_RESETB;',
        'new': '    reg |= HDMI5_PHY_RST_PLL_RESETB;',
        'fails': ['modes'],
    },
    'hdmi6-297-mhz-term': {
        'file': 'hardware/bcm2712/hdmi6.c',
        'old': '            .TermCtl = 1U,\n            .ExtCurrentSrcEn = 1U,\n            .IntCurrentSrcEn = 1U\n',
        'new': '            .ExtCurrentSrcEn = 1U,\n            .IntCurrentSrcEn = 1U\n',
        'fails': ['modes'],
    },
    'hdmi6-297-mhz-clock-lane-half-swing': {
        'file': 'hardware/bcm2712/hdmi6.c',
        'old': '            .IntCurrentSrcEn = 1U,\n            .IntCurrentSrcHsEn = 1U\n',
        'new': '            .IntCurrentSrcEn = 1U\n',
        'fails': ['modes'],
    },
    'hdmi6-clock-lane-as-data': {
        'file': 'hardware/bcm2712/hdmi6.c',
        'old': 'HDMI6_PHY_CTL_CK, __LaneWord(&lanes->Clock)',
        'new': 'HDMI6_PHY_CTL_CK, __LaneWord(&lanes->Data)',
        'fails': ['modes'],
    },
    'hdmi6-lane-field-shift': {
        'file': 'hardware/bcm2712/hdmi6.c',
        'old': 'lane->IntCurrentSrcEn << HDMI6_PHY_LANE_INT_CURRENT_SRC_EN_SHIFT',
        'new': 'lane->IntCurrentSrcEn << HDMI6_PHY_LANE_EXT_CURRENT_SRC_HS_EN_SHIFT',
        'fails': ['modes'],
    },
    'hdmi6-lowest-divider': {
        'file': 'hardware/bcm2712/hdmi6.c',
        'old': 'div = minDiv + (maxDiv - minDiv) / 2U;',
        'new': '(void)maxDiv;\n    div = minDiv;',
        'fails': ['modes'],
    },
    'pv2-full-back-porch': {
        'file': 'hardware/bcm2711/pv2.c',
        'old': '(mode->HBackPorch / PV2_PIXELS_PER_CLOCK) << 16',
        'new': 'mode->HBackPorch << 16',
        'fails': ['modes'],
    },
    'service-active-mode-not-kept': {
        'file': 'module/service.c',
        'old': '    device->Output.ActiveMode = *mode;\n',
        'new': '',
        'fails': ['module'],
    },
    'service-active-mode-not-cleared': {
        'file': 'module/service.c',
        'old': '    outState->ActiveMode = (struct BcmDisplayOutputMode) { 0 };\n',
        'new': '',
        'fails': ['module'],
    },
    'service-start-keeps-old-mode': {
        'file': 'module/service.c',
        'old': '    device->Output.ActiveMode = (struct BcmDisplayOutputMode) { 0 };\n',
        'new': '',
        'fails': ['module'],
    },
    'service-mode-as-dvi': {
        'file': 'module/service.c',
        'old': 'modeOut->Signal = BcmDisplaySignalHdmi;',
        'new': 'modeOut->Signal = BcmDisplaySignalDvi;',
        'fails': ['module'],
    },
    'service-mode-vendor-packet': {
        'file': 'module/service.c',
        'old': 'modeOut->VendorPacket = false;',
        'new': 'modeOut->VendorPacket = true;',
        'fails': ['module'],
    },
    'service-times-of-60-hz': {
        'file': 'module/service.c',
        'old': 'BcmDisplayFramesToUs(device->Output.ActiveMode.Timing.RefreshMillihertz, frames)',
        'new': 'BcmDisplayFramesToUs(60000U, frames)',
        'fails': ['module'],
    },
    'image-limit-16-mib': {
        'file': 'hardware/include/bcm_display/hardware.h',
        'old': '(32ULL * 1024ULL * 1024ULL)',
        'new': '(16ULL * 1024ULL * 1024ULL)',
        'fails': ['storage'],
    },
    'image-limit-64-mib': {
        'file': 'hardware/include/bcm_display/hardware.h',
        'old': '(32ULL * 1024ULL * 1024ULL)',
        'new': '(64ULL * 1024ULL * 1024ULL)',
        'fails': ['storage'],
    },
    'hdmi5-hotplug-other-offset': {
        'file': 'hardware/bcm2711/registers.h',
        'old': 'HDMI5_HOTPLUG                  0x1A8U',
        'new': 'HDMI5_HOTPLUG                  0x1C8U',
        'fails': ['hotplug'],
    },
    'hdmi5-hotplug-wrong-bit': {
        'file': 'hardware/bcm2711/hdmi5.c',
        'old': '(value & HDMI5_HOTPLUG_CONNECTED) != 0',
        'new': '(value & 2U) != 0',
        'fails': ['hotplug'],
    },
    'hdmi5-hotplug-written-back': {
        'file': 'hardware/bcm2711/hdmi5.c',
        'old': '    hotplugOut->RawValue = value;\n',
        'new': '    hotplugOut->RawValue = value;\n'
               '    (void)BcmDisplayRegWrite(&hw->Config.Hdmi.Hdmi, HDMI5_HOTPLUG, value);\n',
        'fails': ['hotplug'],
    },
    'bcm2711-hotplug-read-without-clock': {
        'file': 'hardware/bcm2711/backend.c',
        'old': '"HDMI HSM", BCM_DISPLAY_HDMI_HSM_FLOOR_HZ);\n'
               '    if (status != OS_EOK) {',
        'new': '"HDMI HSM", BCM_DISPLAY_HDMI_HSM_FLOOR_HZ);\n'
               '    if (false) {',
        'fails': ['hotplug'],
    },
    'bcm2711-hotplug-other-clock': {
        'file': 'hardware/bcm2711/backend.c',
        'old': '__RaiseClock(hw, BcmDisplayClockHdmiHsm, "HDMI HSM", BCM_DISPLAY_HDMI_HSM_FLOOR_HZ)',
        'new': '__RaiseClock(hw, BcmDisplayClockHdmiBvb, "HDMI HSM", BCM_DISPLAY_HDMI_HSM_FLOOR_HZ)',
        'fails': ['hotplug'],
    },
    'bcm2711-hotplug-no-clock-call': {
        'file': 'hardware/bcm2711/backend.c',
        'old': '    if (hw->Config.Platform.SetMinClockRate == NULL) {\n'
               '        BcmDisplayLog',
        'new': '    if (false) {\n'
               '        BcmDisplayLog',
        'fails': ['hotplug'],
    },
    'hdmi6-hotplug-other-offset': {
        'file': 'hardware/bcm2712/registers.h',
        'old': 'HDMI6_HOTPLUG                  0x1C8U',
        'new': 'HDMI6_HOTPLUG                  0x1A8U',
        'fails': ['hotplug'],
    },
    'hdmi6-hotplug-wrong-bit': {
        'file': 'hardware/bcm2712/hdmi6.c',
        'old': '(value & HDMI6_HOTPLUG_CONNECTED) != 0',
        'new': '(value & 2U) != 0',
        'fails': ['hotplug'],
    },
    'hdmi6-hotplug-written-back': {
        'file': 'hardware/bcm2712/hdmi6.c',
        'old': '    hotplugOut->RawValue = value;\n',
        'new': '    hotplugOut->RawValue = value;\n'
               '    (void)BcmDisplayRegWrite(&hw->Config.Hdmi.Hdmi, HDMI6_HOTPLUG, value);\n',
        'fails': ['hotplug'],
    },
    'bcm2712-hotplug-read-without-clock': {
        'file': 'hardware/bcm2712/backend.c',
        'old': '"HDMI HSM", BCM_DISPLAY_HDMI_HSM_FLOOR_HZ);\n'
               '    if (status != OS_EOK) {',
        'new': '"HDMI HSM", BCM_DISPLAY_HDMI_HSM_FLOOR_HZ);\n'
               '    if (false) {',
        'fails': ['hotplug'],
    },
    'bcm2712-hotplug-other-clock': {
        'file': 'hardware/bcm2712/backend.c',
        'old': '__RaiseClock(hw, BcmDisplayClockHdmiHsm, "HDMI HSM", BCM_DISPLAY_HDMI_HSM_FLOOR_HZ)',
        'new': '__RaiseClock(hw, BcmDisplayClockHdmiBvb, "HDMI HSM", BCM_DISPLAY_HDMI_HSM_FLOOR_HZ)',
        'fails': ['hotplug'],
    },
    'bcm2712-hotplug-no-clock-call': {
        'file': 'hardware/bcm2712/backend.c',
        'old': '    if (hw->Config.Platform.SetMinClockRate == NULL) {\n'
               '        BcmDisplayLog',
        'new': '    if (false) {\n'
               '        BcmDisplayLog',
        'fails': ['hotplug'],
    },
    'edid-four-transfer-tries': {
        'file': 'module/edid_read.c',
        'old': '__TRANSFER_TRIES 5U',
        'new': '__TRANSFER_TRIES 4U',
        'fails': ['detect'],
    },
    'edid-six-transfer-tries': {
        'file': 'module/edid_read.c',
        'old': '__TRANSFER_TRIES 5U',
        'new': '__TRANSFER_TRIES 6U',
        'fails': ['detect'],
    },
    'edid-three-block-reads': {
        'file': 'module/edid_read.c',
        'old': '__BLOCK_READS    4U',
        'new': '__BLOCK_READS    3U',
        'fails': ['detect'],
    },
    'edid-five-block-reads': {
        'file': 'module/edid_read.c',
        'old': '__BLOCK_READS    4U',
        'new': '__BLOCK_READS    5U',
        'fails': ['detect'],
    },
    'edid-short-wait': {
        'file': 'module/edid_read.c',
        'old': '__ANSWER_LIMIT_MS 12000U',
        'new': '__ANSWER_LIMIT_MS 10000U',
        'fails': ['detect'],
    },
    'edid-long-wait': {
        'file': 'module/edid_read.c',
        'old': '__ANSWER_LIMIT_MS 12000U',
        'new': '__ANSWER_LIMIT_MS 13000U',
        'fails': ['detect'],
    },
    'edid-longer-time-limit': {
        'file': 'module/edid_read.c',
        'old': '__READ_LIMIT_MS 5000U',
        'new': '__READ_LIMIT_MS 6000U',
        'fails': ['detect'],
    },
    'edid-shorter-time-limit': {
        'file': 'module/edid_read.c',
        'old': '__READ_LIMIT_MS 5000U',
        'new': '__READ_LIMIT_MS 4000U',
        'fails': ['detect'],
    },
    'edid-time-limit-late': {
        'file': 'module/edid_read.c',
        'old': 'now >= reader->Deadline',
        'new': 'now > reader->Deadline',
        'fails': ['detect'],
    },
    'edid-segment-always': {
        'file': 'module/edid_read.c',
        'old': '    if (segment != 0) {',
        'new': '    if (true) {',
        'fails': ['detect'],
    },
    'edid-segment-never': {
        'file': 'module/edid_read.c',
        'old': '    if (segment != 0) {',
        'new': '    if (false) {',
        'fails': ['detect'],
    },
    'edid-segment-is-block': {
        'file': 'module/edid_read.c',
        'old': '(uint8_t)segment;',
        'new': '(uint8_t)block;',
        'fails': ['detect'],
    },
    'edid-offset-in-first-half': {
        'file': 'module/edid_read.c',
        'old': '(uint8_t)((block % __BLOCKS_PER_SEGMENT) * EDID_BLOCK_BYTES)',
        'new': '0U',
        'fails': ['detect'],
    },
    'edid-segment-to-wrong-address': {
        'file': 'module/edid_read.c',
        'old': '__SEGMENT_ADDRESS    0x30U',
        'new': '__SEGMENT_ADDRESS    0x31U',
        'fails': ['detect'],
    },
    'edid-driver-failure-tried-again': {
        'file': 'module/edid_read.c',
        'old': '        if (end == __TransferDriverFailed) {',
        'new': '        if (false) {',
        'fails': ['detect'],
    },
    'edid-refusal-tried-again': {
        'file': 'module/edid_read.c',
        'old': '"the I2C driver refused it (%u)", answer);\n'
               '        return __TransferDriverFailed;',
        'new': '"the I2C driver refused it (%u)", answer);\n'
               '        return __TransferBusFailed;',
        'fails': ['detect'],
    },
    'edid-refusal-ignored': {
        'file': 'module/edid_read.c',
        'old': '    if (answer != OS_EOK) {',
        'new': '    if (false) {',
        'fails': ['detect'],
    },
    'edid-status-ignored': {
        'file': 'module/edid_read.c',
        'old': '    if (status != CTT_I2C_STATUS_SUCCESS || completed != messageCount ||',
        'new': '    if (completed != messageCount ||',
        'fails': ['detect'],
    },
    'edid-count-past-the-messages': {
        'file': 'module/edid_read.c',
        'old': 'status != CTT_I2C_STATUS_SUCCESS && completed < messageCount',
        'new': 'status != CTT_I2C_STATUS_SUCCESS',
        'fails': ['detect'],
    },
    'edid-completed-not-checked': {
        'file': 'module/edid_read.c',
        'old': '|| completed != messageCount ||',
        'new': '||',
        'fails': ['detect'],
    },
    'edid-written-not-checked': {
        'file': 'module/edid_read.c',
        'old': '|| written != writeLength ||',
        'new': '||',
        'fails': ['detect'],
    },
    'edid-read-not-checked': {
        'file': 'module/edid_read.c',
        'old': '        read != EDID_BLOCK_BYTES) {',
        'new': '        false) {',
        'fails': ['detect'],
    },
    'edid-broken-answer-ignored': {
        'file': 'module/edid_read.c',
        'old': '"the answer of the I2C driver could not be read (%i)", result);\n'
               '        return __TransferDriverFailed;',
        'new': '"the answer of the I2C driver could not be read (%i)", result);\n'
               '        return __TransferDone;',
        'fails': ['detect'],
    },
    'edid-zeros-read-again': {
        'file': 'module/edid_read.c',
        'old': 'if (block == 0 && tries->Reads == 1U && __AllZero(bytes))',
        'new': 'if (false && __AllZero(bytes))',
        'fails': ['detect'],
    },
    'edid-zeros-end-later-reads': {
        'file': 'module/edid_read.c',
        'old': 'if (block == 0 && tries->Reads == 1U && __AllZero(bytes))',
        'new': 'if (block == 0 && __AllZero(bytes))',
        'fails': ['detect'],
    },
    'edid-block-not-checked': {
        'file': 'module/edid_read.c',
        'old': '(check != EdidBlockOk && tries->Reads < __BLOCK_READS)',
        'new': '(false && tries->Reads < __BLOCK_READS)',
        'fails': ['detect'],
    },
    'edid-bad-base-block-used': {
        'file': 'module/edid_read.c',
        'old': '    if (report->Blocks[0].Check != EdidBlockOk) {\n'
               '        return OS_EPROTOCOL;',
        'new': '    if (false) {\n'
               '        return OS_EPROTOCOL;',
        'fails': ['detect'],
    },
    'edid-lost-block-skipped': {
        'file': 'module/edid_read.c',
        'old': 'NULL, report);\n'
               '        if (status != OS_EOK) {',
        'new': 'NULL, report);\n'
               '        if (false) {',
        'fails': ['detect'],
    },
    'edid-damaged-block-ends-read': {
        'file': 'module/edid_read.c',
        'old': 'NULL, report);\n'
               '        if (status != OS_EOK) {\n'
               '            return status;',
        'new': 'NULL, report);\n'
               '        if (status != OS_EOK || report->Blocks[block].Check != EdidBlockOk) {\n'
               '            return OS_EPROTOCOL;',
        'fails': ['detect'],
    },
    'edid-only-good-bytes-logged': {
        'file': 'module/edid_read.c',
        'old': '    __LogBytes(block, bytes);\n'
               '}',
        'new': '    if (tries->Check == EdidBlockOk) {\n'
               '        __LogBytes(block, bytes);\n'
               '    }\n'
               '}',
        'fails': ['detect'],
    },
    'edid-block-limit-not-logged': {
        'file': 'module/edid_read.c',
        'old': '    if (report->AnnouncedBlocks > EDID_MAX_BLOCKS) {',
        'new': '    if (false) {',
        'fails': ['detect'],
    },
    'edid-ended-driver-called': {
        'file': 'module/edid_read.c',
        'old': 'if (answer.Connection.ControllerId == UUID_INVALID || answer.Connection.ControllerDriver == UUID_INVALID)',
        'new': 'if (false)',
        'fails': ['detect'],
    },
    'edid-one-invalid-id-taken': {
        'file': 'module/edid_read.c',
        'old': 'if (answer.Connection.ControllerId == UUID_INVALID || '
               'answer.Connection.ControllerDriver == UUID_INVALID)',
        'new': 'if (answer.Connection.ControllerId == UUID_INVALID && answer.Connection.ControllerDriver == UUID_INVALID)',
        'fails': ['detect'],
    },
    'edid-invalid-controller-taken': {
        'file': 'module/edid_read.c',
        'old': 'if (answer.Connection.ControllerId == UUID_INVALID || '
               'answer.Connection.ControllerDriver == UUID_INVALID)',
        'new': 'if (answer.Connection.ControllerDriver == UUID_INVALID)',
        'fails': ['detect'],
    },
    'edid-invalid-driver-called': {
        'file': 'module/edid_read.c',
        'old': 'if (answer.Connection.ControllerId == UUID_INVALID || '
               'answer.Connection.ControllerDriver == UUID_INVALID)',
        'new': 'if (answer.Connection.ControllerId == UUID_INVALID)',
        'fails': ['detect'],
    },
    'edid-any-connection-taken': {
        'file': 'module/edid_read.c',
        'old': '        if (answer.Connection.Kind != DeviceConnectionI2c) {',
        'new': '        if (false) {',
        'fails': ['detect'],
    },
    'edid-first-connection-only': {
        'file': 'module/edid_read.c',
        'old': '            continue;\n'
               '        }\n'
               '        if (answer.Connection.ControllerId',
        'new': '            break;\n'
               '        }\n'
               '        if (answer.Connection.ControllerId',
        'fails': ['detect'],
    },
    'edid-lost-connection-ignored': {
        'file': 'module/edid_read.c',
        'old': '        status = DeviceConnectionsQuery(hdmiId, i, &answer);\n'
               '        if (status != OS_EOK) {',
        'new': '        status = DeviceConnectionsQuery(hdmiId, i, &answer);\n'
               '        if (false) {',
        'fails': ['detect'],
    },
    'edid-buffer-left': {
        'file': 'module/edid_read.c',
        'old': '    __CloseBuffer(&reader);\n'
               '    if (status',
        'new': '    if (status',
        'fails': ['detect'],
    },
    'edid-failed-read-not-logged': {
        'file': 'module/edid_read.c',
        'old': '        BcmDisplayEdidLog(reportOut, blocks);\n',
        'new': '',
        'fails': ['detect'],
    },
    'edid-good-read-logged-at-once': {
        'file': 'module/edid_read.c',
        'old': ('    if (status != OS_EOK) {\n'
                '        // The blocks'),
        'new': ('    if (true) {\n'
                '        // The blocks'),
        'fails': ['detect'],
    },
    'edid-failure-of-a-block-lost': {
        'file': 'module/edid_read.c',
        'old': '    memcpy(tries->LastFailure, reader->LastFailure, sizeof(tries->LastFailure));\n',
        'new': '',
        'fails': ['detect'],
    },
    'edid-grant-left': {
        'file': 'module/edid_read.c',
        'old': '    status = OSGrantTokenRevoke(reader->Transfer.Token.ControlHandleID);',
        'new': '    status = OS_EOK;',
        'fails': ['detect'],
    },
    'edid-late-answer-kept': {
        'file': 'module/edid_read.c',
        'old': '        RequestAbandon(&msg.base, "EDID transfer");\n',
        'new': '',
        'fails': ['detect'],
    },
    'edid-blocking-wait': {
        'file': 'module/edid_read.c',
        'old': '&msg.base, GRACHT_AWAIT_ASYNC, __ANSWER_LIMIT_MS',
        'new': '&msg.base, 0, __ANSWER_LIMIT_MS',
        'fails': ['detect'],
    },
    'edid-cancel-ignored': {
        'file': 'module/edid_read.c',
        'old': '    if (usched_is_cancelled(reader->CancellationToken)) {',
        'new': '    if (false) {',
        'fails': ['detect'],
    },
    'edid-clock-failure-ignored': {
        'file': 'module/edid_read.c',
        'old': '        reader->EndReason = "reading the clock failed";\n'
               '        return status;',
        'new': '        return OS_EOK;',
        'fails': ['detect'],
    },
    'detect-no-monitor-read-anyway': {
        'file': 'module/detect.c',
        'old': '    if (result->Hotplug.State == BcmDisplayMonitorConnected) {',
        'new': '    if (result->Hotplug.State != BcmDisplayMonitorUnknown) {',
        'fails': ['detect'],
    },
    'detect-unknown-state-read-anyway': {
        'file': 'module/detect.c',
        'old': '    if (result->Hotplug.State == BcmDisplayMonitorConnected) {',
        'new': '    if (result->Hotplug.State != BcmDisplayMonitorAbsent) {',
        'fails': ['detect'],
    },
    'detect-empty-list-kept': {
        'file': 'module/detect.c',
        'old': '    if (result->ModeCount == 0) {',
        'new': '    if (false) {',
        'fails': ['detect'],
    },
    'detect-limits-ignored': {
        'file': 'module/detect.c',
        'old': '        if (limit != BcmDisplayLimitNone) {\n'
               '            continue;',
        'new': '        if (false) {\n'
               '            continue;',
        'fails': ['detect'],
    },
    'detect-monitor-clock-ignored': {
        'file': 'module/detect.c',
        'old': '&mode->Timing, monitor->MaxTmdsClockKhz);',
        'new': '&mode->Timing, 0U);',
        'fails': ['detect'],
    },
    'detect-limits-of-one-chip': {
        'file': 'module/detect.c',
        'old': 'BcmDisplayCheckTiming(device->SoC,',
        'new': 'BcmDisplayCheckTiming(BcmDisplaySoCBcm2712,',
        'fails': ['detect'],
    },
    'detect-preferred-lost': {
        'file': 'module/detect.c',
        'old': 'offered->Preferred = mode->Preferred;',
        'new': 'offered->Preferred = false;',
        'fails': ['detect'],
    },
    'detect-signal-lost': {
        'file': 'module/detect.c',
        'old': 'monitor->Signal == EdidSignalHdmi ? BcmDisplaySignalHdmi : BcmDisplaySignalDvi',
        'new': 'BcmDisplaySignalDvi',
        'fails': ['detect'],
    },
    'detect-list-not-marked': {
        'file': 'module/detect.c',
        'old': '    result->List = BcmDisplayModeListEdid;\n',
        'new': '',
        'fails': ['detect'],
    },
    'detect-fallback-left-out': {
        'file': 'module/detect.c',
        'old': '    __UseFallback(device, look);\n',
        'new': '    (void)__UseFallback;\n',
        'fails': ['detect'],
    },
    'detect-old-result-left': {
        'file': 'module/detect.c',
        'old': ('    free(old);\n'
                '    __LookDestroy(look);\n'),
        'new': ('    (void)old;\n'
                '    __LookDestroy(look);\n'),
        'fails': ['detect'],
    },
    'detect-look-left': {
        'file': 'module/detect.c',
        'old': ('    free(old);\n'
                '    __LookDestroy(look);\n'),
        'new': '    free(old);\n',
        'fails': ['detect'],
    },
    'detect-look-left-without-result': {
        'file': 'module/detect.c',
        'old': ('    if (look->Result == NULL) {\n'
                '        free(look);\n'),
        'new': '    if (look->Result == NULL) {\n',
        'fails': ['detect'],
    },
    'detect-replaced-without-lock': {
        'file': 'module/detect.c',
        'old': ('    usched_mtx_lock(device->ModuleLock);\n'
                '    old = __Exchange(device, look);\n'
                '    usched_mtx_unlock(device->ModuleLock);\n'),
        'new': '    old = __Exchange(device, look);\n',
        'fails': ['detect'],
    },
    'detect-cancelled-result-kept': {
        'file': 'module/detect.c',
        'old': ('    if (usched_is_cancelled(cancellationToken)) {\n'
                '        NOTICE("bcm-display: the module unloads, the result'),
        'new': ('    if (false) {\n'
                '        NOTICE("bcm-display: the module unloads, the result'),
        'fails': ['detect'],
    },
    'detect-under-the-lock': {
        'file': 'module/main.c',
        'old': '    BcmDisplayDetect(&g_device, cancellationToken);\n',
        'new': '    usched_mtx_lock(&g_lock);\n'
               '    BcmDisplayDetect(&g_device, cancellationToken);\n'
               '    usched_mtx_unlock(&g_lock);\n',
        'fails': ['start'],
    },
    'main-detects-in-the-request': {
        'file': 'module/main.c',
        'old': '    g_detect = usched_job_queue(__DetectionJob, NULL);\n',
        'new': '    __DetectionJob(NULL, NULL);\n',
        'fails': ['start'],
    },
    'main-service-needs-a-monitor': {
        'file': 'module/main.c',
        'old': '    usched_mtx_lock(&g_lock);\n'
               '    __StartService();\n',
        'new': '    usched_mtx_lock(&g_lock);\n'
               '    if (g_device.Detection->Hotplug.State == BcmDisplayMonitorConnected)\n'
               '    __StartService();\n',
        'fails': ['start'],
    },
    'main-service-needs-an-edid': {
        'file': 'module/main.c',
        'old': '    usched_mtx_lock(&g_lock);\n'
               '    __StartService();\n',
        'new': '    usched_mtx_lock(&g_lock);\n'
               '    if (g_device.Detection->BlockCount != 0)\n'
               '    __StartService();\n',
        'fails': ['start'],
    },
    'main-no-service-without-job': {
        'file': 'module/main.c',
        'old': '        BcmDisplayHotplugLinesDisable(&g_device);\n'
               '        __StartService();\n',
        'new': '        BcmDisplayHotplugLinesDisable(&g_device);\n',
        'fails': ['start'],
    },
    'main-service-after-cancel': {
        'file': 'module/main.c',
        'old': '    // The unload cancels the job before it stops the platform.\n'
               '    if (usched_is_cancelled(cancellationToken)) {',
        'new': '    // The unload cancels the job before it stops the platform.\n'
               '    if (false) {',
        'fails': ['start'],
    },
    'main-detection-not-cancelled': {
        'file': 'module/main.c',
        'old': '        if (usched_job_cancel(g_detect) != 0 && errno != ENOENT) {',
        'new': '        if (false) {',
        'fails': ['start'],
    },
    'main-ended-detection-stops-unload': {
        'file': 'module/main.c',
        'old': 'usched_job_cancel(g_detect) != 0 && errno != ENOENT',
        'new': 'usched_job_cancel(g_detect) != 0',
        'fails': ['start'],
    },
    'main-detection-result-left': {
        'file': 'module/main.c',
        'old': '    BcmDisplayDetectionFree(&g_device);\n',
        'new': '',
        'fails': ['start'],
    },
    'main-start-during-unload': {
        'file': 'module/main.c',
        'old': '    if (g_device.Stage == BcmDisplayDeviceCollecting) {\n'
               '        g_device.Stage',
        'new': '    if (false) {\n'
               '        g_device.Stage',
        'fails': ['start'],
    },
    'main-other-generation': {
        'file': 'module/main.c',
        'old': 'BcmDisplayServiceStart(&g_device, g_startedAt)',
        'new': 'BcmDisplayServiceStart(&g_device, 0)',
        'fails': ['start'],
    },
    # The list of modes, the switch and the module lock (S2, S4 and S10 of
    # docs/display-mode-setting-design.md).
    'service-list-ignores-detection': {
        'file': 'module/service.c',
        'old': ('    if (detection == NULL) {\n'
                '        if (index != 0) {'),
        'new': ('    if (true) {\n'
                '        if (index != 0) {'),
        'fails': ['module', 'detect'],
    },
    'service-index-not-checked': {
        'file': 'module/service.c',
        'old': '    if (index >= detection->ModeCount) {\n',
        'new': '    if (index >= EDID_MAX_MODES) {\n',
        'fails': ['module'],
    },
    'service-index-one-too-many': {
        'file': 'module/service.c',
        'old': '    if (index >= detection->ModeCount) {\n',
        'new': '    if (index > detection->ModeCount) {\n',
        'fails': ['module'],
    },
    'service-fixed-list-has-more': {
        'file': 'module/service.c',
        'old': ('        if (index != 0) {\n'
                '            return false;\n'
                '        }\n'),
        'new': '',
        'fails': ['module'],
    },
    'service-mode-count-of-list-one': {
        'file': 'module/service.c',
        'old': 'detection != NULL ? detection->ModeCount : 1U',
        'new': '1U',
        'fails': ['module', 'detect'],
    },
    'service-list-number-fixed': {
        'file': 'module/service.c',
        'old': 'detection != NULL ? detection->ListNumber : BCM_DISPLAY_FIXED_LIST_NUMBER',
        'new': 'BCM_DISPLAY_FIXED_LIST_NUMBER',
        'fails': ['module', 'detect', 'switch'],
    },
    'service-state-always-connected': {
        'file': 'module/service.c',
        'old': 'infoOut->State = BcmDisplayServiceMonitorState(detection);',
        'new': 'infoOut->State = DisplayOutputConnected;',
        'fails': ['module', 'detect'],
    },
    'service-preferred-not-marked': {
        'file': 'module/service.c',
        'old': '        modeOut->Flags = DISPLAY_MODE_PREFERRED;\n',
        'new': '        modeOut->Flags = 0U;\n',
        'fails': ['module', 'detect'],
    },
    'service-signal-always-hdmi': {
        'file': 'module/service.c',
        'old': 'modeOut->Signal = detection->Signal;',
        'new': 'modeOut->Signal = BcmDisplaySignalHdmi;',
        'fails': ['module', 'detect'],
    },
    'service-vendor-packet-left-out': {
        'file': 'module/service.c',
        'old': 'modeOut->VendorPacket = detection->VendorPacket;',
        'new': 'modeOut->VendorPacket = false;',
        'fails': ['module', 'detect'],
    },
    'service-switch-compares-size-only': {
        'file': 'module/service.c',
        'old': '__SameMode(&mode, &device->Output.ActiveMode)',
        'new': ('((void)__SameMode, mode.Timing.HActive == device->Output.ActiveMode.Timing.HActive &&\n'
                '        mode.Timing.VActive == device->Output.ActiveMode.Timing.VActive)'),
        'fails': ['module', 'switch'],
    },
    'service-same-timing-ignores-hactive': {
        'file': 'module/service.c',
        'old': 'a->HActive == b->HActive',
        'new': 'true',
        'fails': ['module'],
    },
    'service-same-timing-ignores-h-front-porch': {
        'file': 'module/service.c',
        'old': 'a->HFrontPorch == b->HFrontPorch',
        'new': 'true',
        'fails': ['module'],
    },
    'service-same-timing-ignores-hsync-width': {
        'file': 'module/service.c',
        'old': 'a->HSyncWidth == b->HSyncWidth',
        'new': 'true',
        'fails': ['module'],
    },
    'service-same-timing-ignores-h-back-porch': {
        'file': 'module/service.c',
        'old': 'a->HBackPorch == b->HBackPorch',
        'new': 'true',
        'fails': ['module'],
    },
    'service-same-timing-ignores-vactive': {
        'file': 'module/service.c',
        'old': 'a->VActive == b->VActive',
        'new': 'true',
        'fails': ['module'],
    },
    'service-same-timing-ignores-v-front-porch': {
        'file': 'module/service.c',
        'old': 'a->VFrontPorch == b->VFrontPorch',
        'new': 'true',
        'fails': ['module'],
    },
    'service-same-timing-ignores-vsync-width': {
        'file': 'module/service.c',
        'old': 'a->VSyncWidth == b->VSyncWidth',
        'new': 'true',
        'fails': ['module'],
    },
    'service-same-timing-ignores-v-back-porch': {
        'file': 'module/service.c',
        'old': 'a->VBackPorch == b->VBackPorch',
        'new': 'true',
        'fails': ['module'],
    },
    'service-same-timing-ignores-pixel-clock-hz': {
        'file': 'module/service.c',
        'old': 'a->PixelClockHz == b->PixelClockHz',
        'new': 'true',
        'fails': ['module'],
    },
    'service-same-timing-ignores-refresh-millihertz': {
        'file': 'module/service.c',
        'old': 'a->RefreshMillihertz == b->RefreshMillihertz',
        'new': 'true',
        'fails': ['module'],
    },
    'service-same-timing-ignores-vic': {
        'file': 'module/service.c',
        'old': 'a->Vic == b->Vic',
        'new': 'true',
        'fails': ['module'],
    },
    'service-same-timing-ignores-hdmi-video-code': {
        'file': 'module/service.c',
        'old': 'a->HdmiVideoCode == b->HdmiVideoCode',
        'new': 'true',
        'fails': ['module'],
    },
    'service-same-timing-ignores-shape': {
        'file': 'module/service.c',
        'old': 'a->Shape == b->Shape',
        'new': 'true',
        'fails': ['module'],
    },
    'service-same-timing-ignores-hsync-positive': {
        'file': 'module/service.c',
        'old': 'a->HSyncPositive == b->HSyncPositive',
        'new': 'true',
        'fails': ['module'],
    },
    'service-same-timing-ignores-vsync-positive': {
        'file': 'module/service.c',
        'old': 'a->VSyncPositive == b->VSyncPositive',
        'new': 'true',
        'fails': ['module'],
    },
    'service-same-timing-ignores-clock-and-refresh': {
        'file': 'module/service.c',
        'old': '           a->PixelClockHz == b->PixelClockHz && a->RefreshMillihertz == b->RefreshMillihertz &&\n',
        'new': '',
        'fails': ['module'],
    },
    'service-same-mode-restarts': {
        'file': 'module/service.c',
        'old': 'device->Hw->OutputState == BcmDisplayOutputOn && __SameMode(',
        'new': 'false && __SameMode(',
        'fails': ['module'],
    },
    'service-never-switches': {
        'file': 'module/service.c',
        'old': 'device->Hw->OutputState == BcmDisplayOutputOn && __SameMode(&mode, &device->Output.ActiveMode)',
        'new': '((void)__SameMode, device->Hw->OutputState == BcmDisplayOutputOn)',
        'fails': ['module', 'switch', 'detect'],
    },
    'service-same-mode-ignores-timing': {
        'file': 'module/service.c',
        'old': 'return __SameTiming(&a->Timing, &b->Timing) && a->Signal == b->Signal && a->VendorPacket == b->VendorPacket;',
        'new': 'return ((void)__SameTiming, a->Signal == b->Signal && a->VendorPacket == b->VendorPacket);',
        'fails': ['module', 'switch', 'detect'],
    },
    'service-same-mode-ignores-signal': {
        'file': 'module/service.c',
        'old': ' && a->Signal == b->Signal',
        'new': '',
        'fails': ['module', 'switch'],
    },
    'service-same-mode-ignores-vendor-packet': {
        'file': 'module/service.c',
        'old': ' && a->VendorPacket == b->VendorPacket',
        'new': '',
        'fails': ['module'],
    },
    'service-signal-not-kept': {
        'file': 'module/service.c',
        'old': '    device->Output.ActiveMode = *mode;\n',
        'new': '    device->Output.ActiveMode.Timing = mode->Timing;\n',
        'fails': ['module', 'switch'],
    },
    'service-same-mode-after-failed-stop': {
        'file': 'module/service.c',
        'old': 'device->Hw->OutputState == BcmDisplayOutputOn && __SameMode(',
        'new': '__SameMode(',
        'fails': ['module'],
    },
    'service-switch-without-stop': {
        'file': 'module/service.c',
        'old': '    if (device->Hw->OutputState != BcmDisplayOutputOff) {\n',
        'new': '    if (false) {\n',
        'fails': ['module', 'switch', 'detect'],
    },
    'service-failed-stop-ends-switch': {
        'file': 'module/service.c',
        'old': 'failed: %u, the start is tried", status);\n',
        'new': ('failed: %u, the start is tried", status);\n'
                '            return status;\n'),
        'fails': ['module'],
    },
    'service-old-frames-counted': {
        'file': 'module/service.c',
        'old': '    (void)BcmDisplayInterruptTake(device);\n',
        'new': '',
        'fails': ['module'],
    },
    'service-switch-keeps-old-mode': {
        'file': 'module/service.c',
        'old': '    device->Output.ActiveMode = *mode;\n',
        'new': ('    if (device->Output.ActiveMode.Timing.HActive == 0) {\n'
                '        device->Output.ActiveMode = *mode;\n'
                '    }\n'),
        'fails': ['module'],
    },
    'service-failed-start-not-told': {
        'file': 'module/service.c',
        'old': '    status = DisplayServiceOutputStopped(device->Display, 0U);\n',
        'new': '    status = OS_EOK;\n',
        'fails': ['module', 'switch'],
    },
    'service-failed-start-keeps-state': {
        'file': 'module/service.c',
        'old': ('    // The uses end first, as display-common frees released images in the call.\n'
                '    BcmDisplayServiceOutputOff(device);\n'),
        'new': '',
        'fails': ['module', 'switch'],
    },
    'service-failed-start-told-before-uses-end': {
        'file': 'module/service.c',
        'old': ('    BcmDisplayServiceOutputOff(device);\n'
                '    status = DisplayServiceOutputStopped(device->Display, 0U);\n'),
        'new': ('    status = DisplayServiceOutputStopped(device->Display, 0U);\n'
                '    BcmDisplayServiceOutputOff(device);\n'),
        'fails': ['module', 'switch'],
    },
    'service-failed-start-answers-ok': {
        'file': 'module/service.c',
        'old': ('            __NoteFailedStart(device);\n'
                '            return status;\n'),
        'new': ('            __NoteFailedStart(device);\n'
                '            return OS_EOK;\n'),
        'fails': ['module', 'switch'],
    },
    'service-old-use-ends-in-switch': {
        'file': 'module/service.c',
        'old': '    device->Output.ActiveMode = *mode;\n',
        'new': ('    if (device->Output.ActiveSlotIdx >= 0) {\n'
                '        __EndSlotUse(device, device->Output.ActiveSlotIdx);\n'
                '    }\n'
                '    device->Output.ActiveMode = *mode;\n'),
        'fails': ['module'],
    },
    'service-off-keeps-one-use': {
        'file': 'module/service.c',
        'old': ('    __EndSlotUse(device, 0);\n'
                '    __EndSlotUse(device, 1);\n'),
        'new': '    __EndSlotUse(device, 0);\n',
        'fails': ['module', 'switch'],
    },
    'service-present-while-off': {
        'file': 'module/service.c',
        'old': 'device->Hw->OutputState != BcmDisplayOutputOn || device->Output.PendingAction',
        'new': 'device->Output.PendingAction',
        'fails': ['module'],
    },
    'service-present-reads-mode-index': {
        'file': 'module/service.c',
        'old': ('    if (scanout == NULL) {\n'
                '        return OS_EINVALPARAMS;\n'
                '    }\n'
                '    if (device->Hw->OutputState'),
        'new': ('    if (scanout == NULL) {\n'
                '        return OS_EINVALPARAMS;\n'
                '    }\n'
                '    if (!__FindMode(device, scanout->ModeIndex, &(struct BcmDisplayOutputMode) { 0 })) {\n'
                '        return OS_ENOENT;\n'
                '    }\n'
                '    if (device->Hw->OutputState'),
        'fails': ['switch'],
    },
    'service-missing-list-silent': {
        'file': 'module/service.c',
        'old': 'the only mode is 1920x1080 @ 60 Hz");',
        'new': 'the mode list is missing");',
        'fails': ['module', 'start'],
    },
    'service-requests-without-lock': {
        'file': 'module/service.c',
        'old': 'device->Authenticate, device->ModuleLock);',
        'new': 'device->Authenticate, NULL);',
        'fails': ['module', 'start', 'switch'],
    },
    'platform-stop-keeps-mode': {
        'file': 'module/platform.c',
        'old': '            BcmDisplayServiceOutputOff(device);\n',
        'new': '',
        'fails': ['module'],
    },
    'detect-list-number-not-raised': {
        'file': 'module/detect.c',
        'old': '(old != NULL ? old->ListNumber : BCM_DISPLAY_FIXED_LIST_NUMBER) + 1U',
        'new': 'BCM_DISPLAY_FIXED_LIST_NUMBER + 1U',
        'fails': ['detect'],
    },
    'detect-list-number-of-the-fixed-mode': {
        'file': 'module/detect.c',
        'old': '(old != NULL ? old->ListNumber : BCM_DISPLAY_FIXED_LIST_NUMBER) + 1U',
        'new': '(old != NULL ? old->ListNumber + 1U : BCM_DISPLAY_FIXED_LIST_NUMBER)',
        'fails': ['detect'],
    },
    'detect-vendor-packet-not-kept': {
        'file': 'module/detect.c',
        'old': '    detection->VendorPacket = monitor->HdmiVideoPart;\n',
        'new': '',
        'fails': ['detect'],
    },
    'detect-vendor-packet-for-every-hdmi': {
        'file': 'module/detect.c',
        'old': 'detection->VendorPacket = monitor->HdmiVideoPart;',
        'new': 'detection->VendorPacket = monitor->Signal == EdidSignalHdmi;',
        'fails': ['detect'],
    },
    'main-worker-time-before-lock': {
        'file': 'module/main.c',
        'old': ('        usched_mtx_lock(&g_lock);\n'
                '        if (__Now(&now) != OS_EOK) {\n'
                '            usched_mtx_unlock(&g_lock);\n'),
        'new': ('        oserr_t clock = __Now(&now);\n'
                '\n'
                '        usched_mtx_lock(&g_lock);\n'
                '        if (clock != OS_EOK) {\n'
                '            usched_mtx_unlock(&g_lock);\n'),
        'fails': ['start'],
    },
    'main-worker-keeps-lock-without-time': {
        'file': 'module/main.c',
        'old': ('            usched_mtx_unlock(&g_lock);\n'
                '            WARNING_ONCE(bcm_display_worker_clock'),
        'new': '            WARNING_ONCE(bcm_display_worker_clock',
        'fails': ['start'],
    },
    # The hot plug lines and the rounds of the detection job (stages 4a and 4b of
    # docs/display-hotplug-design.md).
    'hotplug-fixed-entries': {
        'file': 'module/interrupt.c',
        'old': '    status = DeviceInterruptSelectSource(interrupt, entry);\n',
        'new': '    status = DeviceInterruptSelectSource(interrupt, 4U + (uint32_t)line);\n',
        'fails': ['module'],
    },
    'hotplug-names-swapped': {
        'file': 'module/interrupt.c',
        'old': ('    [BcmDisplayHotplugLineConnected] = "hpd-connected",\n'
                '    [BcmDisplayHotplugLineRemoved] = "hpd-removed"\n'),
        'new': ('    [BcmDisplayHotplugLineConnected] = "hpd-removed",\n'
                '    [BcmDisplayHotplugLineRemoved] = "hpd-connected"\n'),
        'fails': ['module'],
    },
    'hotplug-missing-name-ignored': {
        'file': 'module/interrupt.c',
        'old': ('node, "interrupt-names", name, &entry, &count);\n'
                '    if (status != OS_EOK) {'),
        'new': ('node, "interrupt-names", name, &entry, &count);\n'
                '    if (status != OS_EOK && status != OS_ENOENT) {'),
        'fails': ['module'],
    },
    'hotplug-node-error-ignored': {
        'file': 'module/interrupt.c',
        'old': ('            hdmi->Id, status);\n'
                '        return;\n'
                '    }\n'),
        'new': ('            hdmi->Id, status);\n'
                '        memset(&node, 0, sizeof(node));\n'
                '    }\n'),
        'fails': ['start'],
    },
    'hotplug-node-left': {
        'file': 'module/interrupt.c',
        'old': '    DeviceFirmwareNodeDestroy(&node);\n',
        'new': '',
        'fails': ['module'],
    },
    'hotplug-one-line-is-enough': {
        'file': 'module/interrupt.c',
        'old': '    if (taken == BcmDisplayHotplugLineCount) {',
        'new': '    if (taken != 0) {',
        'fails': ['module', 'start'],
    },
    'hotplug-second-line-given-up': {
        'file': 'module/interrupt.c',
        'old': ('__TakeHotplugLine(device, &node, (enum BcmDisplayHotplugLineSlot)i) == OS_EOK) {\n'
                '            taken++;\n'
                '        }'),
        'new': ('__TakeHotplugLine(device, &node, (enum BcmDisplayHotplugLineSlot)i) != OS_EOK) {\n'
                '            break;\n'
                '        }\n'
                '        taken++;'),
        'fails': ['module'],
    },
    'hotplug-failed-line-kept': {
        'file': 'module/interrupt.c',
        'old': ('    undoStatus = DeviceInterruptDestroy(interrupt);\n'
                '    if (undoStatus != OS_EOK) {\n'
                '        ERROR("bcm-display: giving'),
        'new': ('    undoStatus = OS_EOK;\n'
                '    if (undoStatus != OS_EOK) {\n'
                '        ERROR("bcm-display: giving'),
        'fails': ['module'],
    },
    'hotplug-descriptor-failure-ignored': {
        'file': 'module/interrupt.c',
        'old': ('    status = DeviceInterruptSetDescriptor(interrupt, 0U, watch->Descriptor);\n'
                '    if (status != OS_EOK) {'),
        'new': ('    status = DeviceInterruptSetDescriptor(interrupt, 0U, watch->Descriptor);\n'
                '    if (false) {'),
        'fails': ['module'],
    },
    'hotplug-handler-failure-ignored': {
        'file': 'module/interrupt.c',
        'old': ('    status = DeviceInterruptSetHandler(interrupt, 0U, BcmDisplayHotplugFastInterrupt);\n'
                '    if (status != OS_EOK) {'),
        'new': ('    status = DeviceInterruptSetHandler(interrupt, 0U, BcmDisplayHotplugFastInterrupt);\n'
                '    if (false) {'),
        'fails': ['module'],
    },
    'hotplug-counter-failure-ignored': {
        'file': 'module/interrupt.c',
        'old': ('        sizeof(watch->Shared[line]),\n'
                '        0U\n'
                '    );\n'
                '    if (status != OS_EOK) {'),
        'new': ('        sizeof(watch->Shared[line]),\n'
                '        0U\n'
                '    );\n'
                '    if (false) {'),
        'fails': ['module'],
    },
    'hotplug-enable-failure-ignored': {
        'file': 'module/interrupt.c',
        'old': '        WARNING("bcm-display: enabling hot plug line %s failed (%u), the state is polled", name, status);\n',
        'new': ('        WARNING("bcm-display: enabling hot plug line %s failed (%u), the state is polled", name, status);\n'
                '        status = OS_EOK;\n'),
        'fails': ['module', 'start'],
    },
    'hotplug-lines-not-enabled': {
        'file': 'module/interrupt.c',
        'old': ('    status = DeviceInterruptEnable(interrupt);\n'
                '    if (status != OS_EOK) {\n'
                '        WARNING("bcm-display: enabling hot'),
        'new': ('    status = OS_EOK;\n'
                '    if (status != OS_EOK) {\n'
                '        WARNING("bcm-display: enabling hot'),
        'fails': ['module', 'start'],
    },
    'hotplug-one-counter-for-both': {
        'file': 'module/interrupt.c',
        'old': '(uintptr_t)&watch->Shared[line],',
        'new': '(uintptr_t)&watch->Shared[0],',
        'fails': ['module', 'start'],
    },
    'hotplug-signals-the-frame-event': {
        'file': 'module/interrupt.c',
        'old': 'DeviceInterruptSetDescriptor(interrupt, 0U, watch->Descriptor)',
        'new': 'DeviceInterruptSetDescriptor(interrupt, 0U, device->EventDescriptor)',
        'fails': ['module'],
    },
    'hotplug-lines-without-an-event': {
        'file': 'module/interrupt.c',
        'old': '    if (watch->Descriptor < 0) {',
        'new': '    if (false) {',
        'fails': ['start'],
    },
    'hotplug-handler-no-count': {
        'file': 'module/interrupt.c',
        'old': '    atomic_fetch_add(&shared->Deliveries, 1U);\n',
        'new': '',
        'fails': ['module', 'start'],
    },
    'hotplug-handler-counts-twice': {
        'file': 'module/interrupt.c',
        'old': '    atomic_fetch_add(&shared->Deliveries, 1U);\n',
        'new': '    atomic_fetch_add(&shared->Deliveries, 2U);\n',
        'fails': ['module', 'start'],
    },
    'hotplug-handler-no-signal': {
        'file': 'module/interrupt.c',
        'old': ('    status = table->EventSignal(resources->HandleResource);\n'
                '    if (status'),
        'new': ('    status = OS_EOK;\n'
                '    if (status'),
        'fails': ['module'],
    },
    'hotplug-handler-not-handled': {
        'file': 'module/interrupt.c',
        'old': ('        atomic_fetch_add(&shared->Failures, 1U);\n'
                '    }\n'
                '    return IRQSTATUS_HANDLED;'),
        'new': ('        atomic_fetch_add(&shared->Failures, 1U);\n'
                '    }\n'
                '    return IRQSTATUS_NOT_HANDLED;'),
        'fails': ['module'],
    },
    'hotplug-handler-failure-lost': {
        'file': 'module/interrupt.c',
        'old': '        atomic_fetch_add(&shared->Failures, 1U);\n',
        'new': '        (void)shared;\n',
        'fails': ['module'],
    },
    'hotplug-handler-old-signal-is-failure': {
        'file': 'module/interrupt.c',
        'old': ('    if (status != OS_EOK && status != OS_EINCOMPLETE) {\n'
                '        atomic_fetch_add(&shared->Failures, 1U);'),
        'new': ('    if (status != OS_EOK) {\n'
                '        atomic_fetch_add(&shared->Failures, 1U);'),
        'fails': ['module'],
    },
    'hotplug-handler-reads-a-register': {
        'file': 'module/interrupt.c',
        'old': '    atomic_fetch_add(&shared->Deliveries, 1U);\n',
        'new': ('    (void)table->ReadIoSpace(resources->IoResources[0], 0, sizeof(uint32_t));\n'
                '    atomic_fetch_add(&shared->Deliveries, 1U);\n'),
        'fails': ['module'],
    },
    'hotplug-handler-writes-a-register': {
        'file': 'module/interrupt.c',
        'old': '    atomic_fetch_add(&shared->Deliveries, 1U);\n',
        'new': ('    (void)table->WriteIoSpace(resources->IoResources[0], 0, 0, sizeof(uint32_t));\n'
                '    atomic_fetch_add(&shared->Deliveries, 1U);\n'),
        'fails': ['module'],
    },
    'hotplug-handler-traces': {
        'file': 'module/interrupt.c',
        'old': '    atomic_fetch_add(&shared->Deliveries, 1U);\n',
        'new': ('    table->Trace("hot plug");\n'
                '    atomic_fetch_add(&shared->Deliveries, 1U);\n'),
        'fails': ['module', 'fast-handlers'],
    },
    'hotplug-handler-uses-a-global': {
        'file': 'module/interrupt.c',
        'old': '    atomic_fetch_add(&shared->Deliveries, 1U);\n',
        'new': ('    atomic_fetch_add(&shared->Deliveries, g_hotplugLineNames[0] != NULL ? 1U : 0U);\n'
                '    __asm__ volatile("" : : "r"(g_hotplugLineNames));\n'),
        'fails': ['fast-handlers'],
    },
    'hotplug-handler-calls-a-function': {
        'file': 'module/interrupt.c',
        'old': '    atomic_fetch_add(&shared->Deliveries, 1U);\n',
        'new': ('    atomic_fetch_add(&shared->Deliveries, 1U);\n'
                '    DeviceInterruptDisable(NULL);\n'),
        'fails': ['fast-handlers'],
    },
    'hotplug-counter-not-reset': {
        'file': 'module/interrupt.c',
        'old': '    deliveries = atomic_exchange(&shared->Deliveries, 0U);',
        'new': '    deliveries = atomic_load(&shared->Deliveries);',
        'fails': ['module', 'start', 'detect'],
    },
    'hotplug-failures-not-reset': {
        'file': 'module/interrupt.c',
        'old': ('    failures = atomic_exchange(&shared->Failures, 0U);\n'
                '    if (failures != 0) {\n'
                '        ERROR("bcm-display: the fast'),
        'new': ('    failures = atomic_load(&shared->Failures);\n'
                '    if (failures != 0) {\n'
                '        ERROR("bcm-display: the fast'),
        'fails': ['module'],
    },
    'hotplug-free-ends-at-failure': {
        'file': 'module/interrupt.c',
        'old': ('            if (result == OS_EOK) {\n'
                '                result = status;\n'
                '            }\n'),
        'new': '            return status;\n',
        'fails': ['module'],
    },
    'hotplug-free-failure-lost': {
        'file': 'module/interrupt.c',
        'old': ('            if (result == OS_EOK) {\n'
                '                result = status;\n'
                '            }\n'),
        'new': '            (void)result;\n',
        'fails': ['module'],
    },
    'hotplug-frees-one-line': {
        'file': 'module/interrupt.c',
        'old': ('    for (uint32_t i = 0; i < BcmDisplayHotplugLineCount; i++) {\n'
                '        status = DeviceInterruptDestroy('),
        'new': ('    for (uint32_t i = 0; i < 1U; i++) {\n'
                '        status = DeviceInterruptDestroy('),
        'fails': ['module', 'start'],
    },
    'platform-hotplug-lines-not-freed': {
        'file': 'module/platform.c',
        'old': '            return BcmDisplayHotplugLinesFree(device);\n',
        'new': '            return OS_EOK;\n',
        'fails': ['module', 'start'],
    },
    'platform-hotplug-lines-after-the-pipeline': {
        'file': 'module/platform.c',
        'old': ('    BcmDisplayHotplugLinesTake(device);\n'
                '    device->StartStep = BcmDisplayStartHotplugLines;\n'
                '\n'
                '    status = device->Hw->Ops->DisableBootPipeline(device->Hw);\n'),
        'new': ('    device->StartStep = BcmDisplayStartHotplugLines;\n'
                '\n'
                '    status = device->Hw->Ops->DisableBootPipeline(device->Hw);\n'
                '    BcmDisplayHotplugLinesTake(device);\n'),
        'fails': ['module'],
    },
    'platform-hotplug-step-not-noted': {
        'file': 'module/platform.c',
        'old': ('    BcmDisplayHotplugLinesTake(device);\n'
                '    device->StartStep = BcmDisplayStartHotplugLines;\n'),
        'new': '    BcmDisplayHotplugLinesTake(device);\n',
        'fails': ['module', 'start'],
    },
    'platform-missing-line-ends-start': {
        'file': 'module/platform.c',
        'old': '    device->StartStep = BcmDisplayStartHotplugLines;\n',
        'new': ('    device->StartStep = BcmDisplayStartHotplugLines;\n'
                '    if (device->Hotplug.Lines != BcmDisplayHotplugLinesTaken) {\n'
                '        return OS_ENOENT;\n'
                '    }\n'),
        'fails': ['module', 'start'],
    },
    'round-reads-without-lock': {
        'file': 'module/detect.c',
        'old': ('    usched_mtx_lock(device->ModuleLock);\n'
                '    status = device->Hw->Ops->ReadHotplug(device->Hw, &hotplug);\n'
                '    usched_mtx_unlock(device->ModuleLock);\n'),
        'new': '    status = device->Hw->Ops->ReadHotplug(device->Hw, &hotplug);\n',
        'fails': ['start', 'detect'],
    },
    'round-logs-under-the-lock': {
        'file': 'module/detect.c',
        'old': ('    usched_mtx_unlock(device->ModuleLock);\n'
                '    watch->Last = hotplug;\n'
                '\n'
                '    work = '),
        'new': ('    watch->Last = hotplug;\n'
                '    if (connected != 0) {\n'
                '        NOTICE("bcm-display: early line");\n'
                '    }\n'
                '    usched_mtx_unlock(device->ModuleLock);\n'
                '\n'
                '    work = '),
        'fails': ['detect'],
    },
    'round-delivery-not-logged': {
        'file': 'module/detect.c',
        'old': '    if (work == __RoundNothing && connected == 0 && removed == 0 && hotplug.State == last.State) {',
        'new': '    if (work == __RoundNothing && hotplug.State == last.State) {',
        'fails': ['detect'],
    },
    'round-connected-not-logged': {
        'file': 'module/detect.c',
        'old': '    if (work == __RoundNothing && connected == 0 && removed == 0 && hotplug.State == last.State) {',
        'new': '    if (work == __RoundNothing && removed == 0 && hotplug.State == last.State) {',
        'fails': ['detect'],
    },
    'round-removed-not-logged': {
        'file': 'module/detect.c',
        'old': '    if (work == __RoundNothing && connected == 0 && removed == 0 && hotplug.State == last.State) {',
        'new': '    if (work == __RoundNothing && connected == 0 && hotplug.State == last.State) {',
        'fails': ['detect'],
    },
    'round-change-not-logged': {
        'file': 'module/detect.c',
        'old': '    if (work == __RoundNothing && connected == 0 && removed == 0 && hotplug.State == last.State) {',
        'new': '    if (work == __RoundNothing && connected == 0 && removed == 0) {',
        'fails': ['detect'],
    },
    'round-always-logged': {
        'file': 'module/detect.c',
        'old': '    if (work == __RoundNothing && connected == 0 && removed == 0 && hotplug.State == last.State) {',
        'new': '    if (false) {',
        'fails': ['start', 'detect'],
    },
    'round-compares-the-word': {
        'file': 'module/detect.c',
        'old': '    if (work == __RoundNothing && connected == 0 && removed == 0 && hotplug.State == last.State) {',
        'new': '    if (work == __RoundNothing && connected == 0 && removed == 0 && hotplug.RawValue == last.RawValue) {',
        'fails': ['detect'],
    },
    'round-second-read-not-logged': {
        'file': 'module/detect.c',
        'old': '    if (work == __RoundNothing && connected == 0 && removed == 0 && hotplug.State == last.State) {',
        'new': '    if (connected == 0 && removed == 0 && hotplug.State == last.State) {',
        'fails': ['detect'],
    },
    'round-lost-interrupt-not-said': {
        'file': 'module/detect.c',
        'old': '    return ", the state changed without an interrupt";',
        'new': '    return "";',
        'fails': ['start', 'detect'],
    },
    'round-lost-interrupt-always-said': {
        'file': 'module/detect.c',
        'old': ('    if (deliveries != 0) {\n'
                '        return "";'),
        'new': ('    if (false) {\n'
                '        return "";'),
        'fails': ['start', 'detect'],
    },
    'round-unknown-is-a-lost-interrupt': {
        'file': 'module/detect.c',
        'old': ('    if (last == BcmDisplayMonitorUnknown) {\n'
                '        return ", the'),
        'new': ('    if (false) {\n'
                '        return ", the'),
        'fails': ['detect'],
    },
    'round-last-state-not-kept': {
        'file': 'module/detect.c',
        'old': '    watch->Last = hotplug;\n',
        'new': '',
        'fails': ['start', 'detect'],
    },
    'round-failed-read-keeps-state': {
        'file': 'module/detect.c',
        'old': '    watch->Last = hotplug;\n',
        'new': ('    if (status == OS_EOK) {\n'
                '        watch->Last = hotplug;\n'
                '    }\n'),
        'fails': ['detect'],
    },
    'round-time-not-kept': {
        'file': 'module/detect.c',
        'old': '    watch->LastRoundAt = now;\n',
        'new': '',
        'fails': ['start', 'detect'],
    },
    'round-number-not-raised': {
        'file': 'module/detect.c',
        'old': '    watch->Round++;\n',
        'new': '',
        'fails': ['start', 'detect'],
    },
    'round-first-state-not-kept': {
        'file': 'module/detect.c',
        'old': '    device->Hotplug.Last = result->Hotplug;\n',
        'new': '',
        'fails': ['start', 'detect'],
    },
    'round-lines-swapped': {
        'file': 'module/detect.c',
        'old': ('    connected = BcmDisplayHotplugDeliveries(device, BcmDisplayHotplugLineConnected);\n'
                '    removed = BcmDisplayHotplugDeliveries(device, BcmDisplayHotplugLineRemoved);\n'),
        'new': ('    connected = BcmDisplayHotplugDeliveries(device, BcmDisplayHotplugLineRemoved);\n'
                '    removed = BcmDisplayHotplugDeliveries(device, BcmDisplayHotplugLineConnected);\n'),
        'fails': ['start', 'detect'],
    },
    'lines-off-one-line-only': {
        'file': 'module/interrupt.c',
        'old': ('    for (uint32_t i = 0; i < BcmDisplayHotplugLineCount; i++) {\n'
                '        status = DeviceInterruptDisable('),
        'new': ('    for (uint32_t i = 0; i < 1U; i++) {\n'
                '        status = DeviceInterruptDisable('),
        'fails': ['start'],
    },
    'lines-off-ends-at-failure': {
        'file': 'module/interrupt.c',
        'old': '            ERROR("bcm-display: turning off hot plug line %s failed: %u", g_hotplugLineNames[i], status);\n',
        'new': ('            ERROR("bcm-display: turning off hot plug line %s failed: %u", g_hotplugLineNames[i], status);\n'
                '            return;\n'),
        'fails': ['start'],
    },
    'lines-off-still-taken': {
        'file': 'module/interrupt.c',
        'old': '    device->Hotplug.Lines = BcmDisplayHotplugLinesMissing;\n',
        'new': '',
        'fails': ['start'],
    },
    'poll-not-without-a-line': {
        'file': 'module/detect.c',
        'old': '        case BcmDisplayHotplugLinesMissing: return true;',
        'new': '        case BcmDisplayHotplugLinesMissing: return false;',
        'fails': ['start'],
    },
    'poll-beside-working-lines': {
        'file': 'module/detect.c',
        'old': '        case BcmDisplayHotplugLinesTaken: return false;',
        'new': '        case BcmDisplayHotplugLinesTaken: return true;',
        'fails': ['start'],
    },
    'poll-every-20-seconds': {
        'file': 'module/device.h',
        'old': '#define BCM_DISPLAY_HOTPLUG_POLL_NS UINT64_C(2000000000)',
        'new': '#define BCM_DISPLAY_HOTPLUG_POLL_NS UINT64_C(20000000000)',
        'fails': ['start'],
    },
    'main-one-round-only': {
        'file': 'module/main.c',
        'old': ('    while (!usched_is_cancelled(cancellationToken)) {\n'
                '        __RunNextHotplugRound('),
        'new': ('    if (!usched_is_cancelled(cancellationToken)) {\n'
                '        __RunNextHotplugRound('),
        'fails': ['start'],
    },
    'main-rounds-without-service': {
        'file': 'module/main.c',
        'old': '    if (stage != BcmDisplayDeviceServing) {',
        'new': '    if (stage == BcmDisplayDeviceCollecting) {',
        'fails': ['start'],
    },
    'main-round-after-cancel': {
        'file': 'module/main.c',
        'old': ('__WaitForWork(&g_hotplugEvent, timed, nextRound);\n'
                '    if (usched_is_cancelled(cancellationToken)) {'),
        'new': ('__WaitForWork(&g_hotplugEvent, timed, nextRound);\n'
                '    if (false) {'),
        'fails': ['start'],
    },
    'main-unload-does-not-wake': {
        'file': 'module/main.c',
        'old': ('        __Wake(&g_hotplugEvent);\n'
                '        if (usched_job_join('),
        'new': '        if (usched_job_join(',
        'fails': ['start'],
    },
    'main-wake-lost-without-clock': {
        'file': 'module/main.c',
        'old': ('        // The wake may have been an interrupt, so the next try must not wait.\n'
                '        __Wake(&g_hotplugEvent);\n'),
        'new': '',
        'fails': ['start'],
    },
    'main-hotplug-wakes-the-worker': {
        'file': 'module/main.c',
        'old': ('    if (__TakeSignal(&g_event, event->data.iod) || __TakeSignal(&g_hotplugEvent, event->data.iod)) {\n'
                '        return'),
        'new': ('    if (__TakeSignal(&g_event, event->data.iod) || __TakeSignal(&g_hotplugEvent, event->data.iod)) {\n'
                '        __WakeWorker();\n'
                '        return'),
        'fails': ['start'],
    },
    'main-frame-wakes-the-detection': {
        'file': 'module/main.c',
        'old': ('    if (__TakeSignal(&g_event, event->data.iod) || __TakeSignal(&g_hotplugEvent, event->data.iod)) {\n'
                '        return'),
        'new': ('    if (__TakeSignal(&g_event, event->data.iod) || __TakeSignal(&g_hotplugEvent, event->data.iod)) {\n'
                '        __Wake(&g_hotplugEvent);\n'
                '        return'),
        'fails': ['start'],
    },
    'main-hotplug-event-not-heard': {
        'file': 'module/main.c',
        'old': ' || __TakeSignal(&g_hotplugEvent, event->data.iod)',
        'new': '',
        'fails': ['start'],
    },
    'main-hotplug-event-ends-start': {
        'file': 'module/main.c',
        'old': ('the hot plug state is polled", status);\n'
                '        __CloseEvent(&g_hotplugEvent);\n'),
        'new': ('the hot plug state is polled", status);\n'
                '        __CloseEvents();\n'
                '        g_device.Stage = BcmDisplayDeviceStopped;\n'
                '        return;\n'),
        'fails': ['start'],
    },
    'main-hotplug-event-left-open': {
        'file': 'module/main.c',
        'old': ('    __CloseEvent(&g_hotplugEvent);\n'
                '    g_device.Hotplug.Descriptor = -1;\n'),
        'new': '    g_device.Hotplug.Descriptor = -1;\n',
        'fails': ['start'],
    },
    'main-lines-on-without-job': {
        'file': 'module/main.c',
        'old': '        BcmDisplayHotplugLinesDisable(&g_device);\n',
        'new': '',
        'fails': ['start'],
    },
    'main-first-time-not-noted': {
        'file': 'module/main.c',
        'old': '    status = __Now(&g_device.Hotplug.LastRoundAt);\n',
        'new': '    status = OS_EOK;\n',
        'fails': ['start'],
    },
    # What a round does after it read the register (stage 4b).
    'change-ignores-the-bytes': {
        'file': 'module/detect.c',
        'old': (' &&\n'
                '           memcmp(kept->Blocks, result->Blocks, (size_t)result->BlockCount * EDID_BLOCK_BYTES) == 0;'),
        'new': ';',
        'fails': ['detect'],
    },
    'change-compares-block-0-only': {
        'file': 'module/detect.c',
        'old': 'memcmp(kept->Blocks, result->Blocks, (size_t)result->BlockCount * EDID_BLOCK_BYTES)',
        'new': 'memcmp(kept->Blocks, result->Blocks, EDID_BLOCK_BYTES)',
        'fails': ['detect'],
    },
    'change-forgets-the-last-byte': {
        'file': 'module/detect.c',
        'old': 'memcmp(kept->Blocks, result->Blocks, (size_t)result->BlockCount * EDID_BLOCK_BYTES)',
        'new': 'memcmp(kept->Blocks, result->Blocks, (size_t)result->BlockCount * EDID_BLOCK_BYTES - (result->BlockCount != 0 ? 28U : 0U))',
        'fails': ['detect'],
    },
    'change-ignores-the-block-count': {
        'file': 'module/detect.c',
        'old': 'kept != NULL && kept->BlockCount == result->BlockCount &&',
        'new': 'kept != NULL &&',
        'fails': ['detect'],
    },
    'change-always': {
        'file': 'module/detect.c',
        'old': '    if (status == OS_EOK && __SameEdid(device->Detection, result)) {\n',
        'new': '    if (false && status == OS_EOK && __SameEdid(device->Detection, result)) {\n',
        'fails': ['detect', 'start', 'switch'],
    },
    'change-first-edid-does-not-count': {
        'file': 'module/detect.c',
        'old': '    if (status == OS_EOK && __SameEdid(device->Detection, result)) {\n',
        'new': ('    if (status == OS_EOK && (__SameEdid(device->Detection, result) ||\n'
                '        (device->Detection != NULL && device->Detection->BlockCount == 0U))) {\n'),
        'fails': ['detect', 'start', 'switch'],
    },
    'event-without-a-change': {
        'file': 'module/detect.c',
        'old': ('    if (kept->Hotplug.State == hotplug->State) {\n'
                '        return;\n'
                '    }\n'),
        'new': '',
        'fails': ['detect', 'start'],
    },
    'event-of-a-state-missing': {
        'file': 'module/detect.c',
        'old': ('    usched_mtx_lock(device->ModuleLock);\n'
                '    kept->Hotplug = *hotplug;\n'
                '    status = __TellClients(device);\n'
                '    usched_mtx_unlock(device->ModuleLock);\n'),
        'new': ('    usched_mtx_lock(device->ModuleLock);\n'
                '    kept->Hotplug = *hotplug;\n'
                '    status = OS_EOK;\n'
                '    usched_mtx_unlock(device->ModuleLock);\n'),
        'fails': ['detect', 'start', 'switch'],
    },
    'event-of-a-list-missing': {
        'file': 'module/detect.c',
        'old': ('    usched_mtx_lock(device->ModuleLock);\n'
                '    old = __Exchange(device, look);\n'
                '    status = __TellClients(device);\n'
                '    usched_mtx_unlock(device->ModuleLock);\n'),
        'new': ('    usched_mtx_lock(device->ModuleLock);\n'
                '    old = __Exchange(device, look);\n'
                '    status = OS_EOK;\n'
                '    usched_mtx_unlock(device->ModuleLock);\n'),
        'fails': ['detect', 'start', 'switch'],
    },
    'event-of-a-list-sent-twice': {
        'file': 'module/detect.c',
        'old': ('    usched_mtx_lock(device->ModuleLock);\n'
                '    old = __Exchange(device, look);\n'
                '    status = __TellClients(device);\n'
                '    usched_mtx_unlock(device->ModuleLock);\n'),
        'new': ('    usched_mtx_lock(device->ModuleLock);\n'
                '    old = __Exchange(device, look);\n'
                '    (void)__TellClients(device);\n'
                '    status = __TellClients(device);\n'
                '    usched_mtx_unlock(device->ModuleLock);\n'),
        'fails': ['detect', 'start', 'switch'],
    },
    'event-before-the-state': {
        'file': 'module/detect.c',
        'old': ('    usched_mtx_lock(device->ModuleLock);\n'
                '    kept->Hotplug = *hotplug;\n'
                '    status = __TellClients(device);\n'
                '    usched_mtx_unlock(device->ModuleLock);\n'),
        'new': ('    usched_mtx_lock(device->ModuleLock);\n'
                '    status = __TellClients(device);\n'
                '    kept->Hotplug = *hotplug;\n'
                '    usched_mtx_unlock(device->ModuleLock);\n'),
        'fails': ['detect', 'start', 'switch'],
    },
    'event-before-the-list': {
        'file': 'module/detect.c',
        'old': ('    usched_mtx_lock(device->ModuleLock);\n'
                '    old = __Exchange(device, look);\n'
                '    status = __TellClients(device);\n'
                '    usched_mtx_unlock(device->ModuleLock);\n'),
        'new': ('    usched_mtx_lock(device->ModuleLock);\n'
                '    status = __TellClients(device);\n'
                '    old = __Exchange(device, look);\n'
                '    usched_mtx_unlock(device->ModuleLock);\n'),
        'fails': ['detect'],
    },
    'state-changed-without-lock': {
        'file': 'module/detect.c',
        'old': ('    usched_mtx_lock(device->ModuleLock);\n'
                '    kept->Hotplug = *hotplug;\n'),
        'new': ('    kept->Hotplug = *hotplug;\n'
                '    usched_mtx_lock(device->ModuleLock);\n'),
        'fails': ['detect'],
    },
    'list-exchanged-without-lock': {
        'file': 'module/detect.c',
        'old': ('    usched_mtx_lock(device->ModuleLock);\n'
                '    old = __Exchange(device, look);\n'
                '    status = __TellClients(device);\n'),
        'new': ('    old = __Exchange(device, look);\n'
                '    usched_mtx_lock(device->ModuleLock);\n'
                '    status = __TellClients(device);\n'),
        'fails': ['detect'],
    },
    'event-of-a-state-after-the-lock': {
        'file': 'module/detect.c',
        'old': ('    usched_mtx_lock(device->ModuleLock);\n'
                '    kept->Hotplug = *hotplug;\n'
                '    status = __TellClients(device);\n'
                '    usched_mtx_unlock(device->ModuleLock);\n'),
        'new': ('    usched_mtx_lock(device->ModuleLock);\n'
                '    kept->Hotplug = *hotplug;\n'
                '    usched_mtx_unlock(device->ModuleLock);\n'
                '    status = __TellClients(device);\n'),
        'fails': ['detect', 'start', 'switch'],
    },
    'event-of-a-list-after-the-lock': {
        'file': 'module/detect.c',
        'old': ('    usched_mtx_lock(device->ModuleLock);\n'
                '    old = __Exchange(device, look);\n'
                '    status = __TellClients(device);\n'
                '    usched_mtx_unlock(device->ModuleLock);\n'),
        'new': ('    usched_mtx_lock(device->ModuleLock);\n'
                '    old = __Exchange(device, look);\n'
                '    usched_mtx_unlock(device->ModuleLock);\n'
                '    status = __TellClients(device);\n'),
        'fails': ['detect', 'start', 'switch'],
    },
    'event-of-another-output': {
        'file': 'module/detect.c',
        'old': 'DisplayServiceOutputChanged(device->Display, 0U,',
        'new': 'DisplayServiceOutputChanged(device->Display, 1U,',
        'fails': ['detect', 'start', 'switch'],
    },
    'event-always-connected': {
        'file': 'module/detect.c',
        'old': 'BcmDisplayServiceMonitorState(device->Detection));',
        'new': 'DisplayOutputConnected);',
        'fails': ['detect', 'start', 'switch'],
    },
    'event-failure-of-a-state-silent': {
        'file': 'module/detect.c',
        'old': '        ERROR("bcm-display: telling the clients of the new monitor state failed: %u", status);\n',
        'new': '',
        'fails': ['detect'],
    },
    'event-failure-of-a-list-silent': {
        'file': 'module/detect.c',
        'old': '        ERROR("bcm-display: telling the clients of the new mode list failed: %u", status);\n',
        'new': '',
        'fails': ['detect'],
    },
    'state-raises-the-list-number': {
        'file': 'module/detect.c',
        'old': '    kept->Hotplug = *hotplug;\n',
        'new': ('    kept->Hotplug = *hotplug;\n'
                '    kept->ListNumber++;\n'),
        'fails': ['detect', 'start', 'switch'],
    },
    'round-old-result-left': {
        'file': 'module/detect.c',
        'old': ('           __StateText(device->Detection->Hotplug.State));\n'
                '    free(old);\n'),
        'new': '           __StateText(device->Detection->Hotplug.State));\n',
        'fails': ['detect'],
    },
    'removal-takes-the-fallback': {
        'file': 'module/detect.c',
        'old': ('        case __RoundNewState:\n'
                '            __KeepState(device, &hotplug);\n'
                '            break;\n'),
        'new': '        case __RoundNewState:\n',
        'fails': ['detect', 'start', 'switch'],
    },
    'removal-not-kept': {
        'file': 'module/detect.c',
        'old': ('        case __RoundNewState:\n'
                '            __KeepState(device, &hotplug);\n'),
        'new': '        case __RoundNewState:\n',
        'fails': ['detect', 'start', 'switch'],
    },
    'unknown-state-not-kept': {
        'file': 'module/detect.c',
        'old': 'return kept != NULL && kept->Hotplug.State != state ? __RoundNewState',
        'new': 'return kept != NULL && state == BcmDisplayMonitorAbsent && kept->Hotplug.State != state ? __RoundNewState',
        'fails': ['detect'],
    },
    'unknown-state-is-read': {
        'file': 'module/detect.c',
        'old': ('    if (state != BcmDisplayMonitorConnected) {\n'
                '        return kept'),
        'new': ('    if (state == BcmDisplayMonitorAbsent) {\n'
                '        return kept'),
        'fails': ['detect'],
    },
    'state-without-a-result': {
        'file': 'module/detect.c',
        'old': 'return kept != NULL && kept->Hotplug.State != state ? __RoundNewState',
        'new': 'return kept == NULL || kept->Hotplug.State != state ? __RoundNewState',
        'fails': ['detect'],
    },
    'read-not-after-an-interrupt': {
        'file': 'module/detect.c',
        'old': ('    if (deliveries != 0) {\n'
                '        return __RoundFirstRead;\n'
                '    }\n'),
        'new': '',
        'fails': ['detect', 'start'],
    },
    'read-not-after-a-change': {
        'file': 'module/detect.c',
        'old': 'return kept == NULL || kept->Hotplug.State != state ? __RoundFirstRead : __RoundNothing;',
        'new': 'return kept == NULL ? __RoundFirstRead : __RoundNothing;',
        'fails': ['detect', 'start'],
    },
    'read-in-a-silent-round': {
        'file': 'module/detect.c',
        'old': 'return kept == NULL || kept->Hotplug.State != state ? __RoundFirstRead : __RoundNothing;',
        'new': 'return __RoundFirstRead;',
        'fails': ['detect', 'start'],
    },
    'read-never-without-a-result': {
        'file': 'module/detect.c',
        'old': 'return kept == NULL || kept->Hotplug.State != state',
        'new': 'return kept != NULL && kept->Hotplug.State != state',
        'fails': ['detect'],
    },
    'read-under-the-lock': {
        'file': 'module/detect.c',
        'old': ('    status = BcmDisplayEdidRead(device, cancellationToken, result->Blocks, &result->BlockCount, &look->Report);\n'
                '    if (usched_is_cancelled('),
        'new': ('    usched_mtx_lock(device->ModuleLock);\n'
                '    status = BcmDisplayEdidRead(device, cancellationToken, result->Blocks, &result->BlockCount, &look->Report);\n'
                '    usched_mtx_unlock(device->ModuleLock);\n'
                '    if (usched_is_cancelled('),
        'fails': ['detect', 'start'],
    },
    'failed-read-reported-at-once': {
        'file': 'module/detect.c',
        'old': '    if (__EdidFailed(reason) && work == __RoundFirstRead) {\n',
        'new': '    if (reason == __ListEdidNotParsed && work == __RoundFirstRead) {\n',
        'fails': ['detect', 'start'],
    },
    'failed-parse-reported-at-once': {
        'file': 'module/detect.c',
        'old': '    if (__EdidFailed(reason) && work == __RoundFirstRead) {\n',
        'new': '    if (reason == __ListEdidNotRead && work == __RoundFirstRead) {\n',
        'fails': ['detect'],
    },
    'empty-list-is-read-again': {
        'file': 'module/detect.c',
        'old': '    if (__EdidFailed(reason) && work == __RoundFirstRead) {\n',
        'new': '    if (reason != __ListEdidUsed && work == __RoundFirstRead) {\n',
        'fails': ['detect'],
    },
    'second-read-not-planned': {
        'file': 'module/detect.c',
        'old': '    if (!done && work == __RoundFirstRead) {\n',
        'new': '    if (false && !done) {\n',
        'fails': ['detect', 'start'],
    },
    'third-read': {
        'file': 'module/detect.c',
        'old': ('    if (__EdidFailed(reason) && work == __RoundFirstRead) {\n'
                '        return false;\n'),
        'new': ('    if (__EdidFailed(reason)) {\n'
                '        __PlanSecondRead(&device->Hotplug);\n'
                '        return false;\n'),
        'fails': ['detect', 'start'],
    },
    'third-read-without-memory': {
        'file': 'module/detect.c',
        'old': '    if (!done && work == __RoundFirstRead) {\n',
        'new': '    if (!done) {\n',
        'fails': ['detect'],
    },
    'second-read-keeps-the-list': {
        'file': 'module/detect.c',
        'old': '    if (__EdidFailed(reason) && __SameEdid(device->Detection, result)) {\n',
        'new': '    if (__EdidFailed(reason)) {\n',
        'fails': ['detect', 'start'],
    },
    'second-failure-makes-a-new-list': {
        'file': 'module/detect.c',
        'old': '    if (__EdidFailed(reason) && __SameEdid(device->Detection, result)) {\n',
        'new': '    if (false) {\n',
        'fails': ['detect', 'start'],
    },
    'unparsed-edid-is-kept': {
        'file': 'module/detect.c',
        'old': ('        result->BlockCount = 0;\n'
                '        return'),
        'new': '        return',
        'fails': ['detect'],
    },
    'start-second-read-not-planned': {
        'file': 'module/detect.c',
        'old': ('    if (__EdidFailed(reason)) {\n'
                '        __PlanSecondRead(&device->Hotplug);\n'
                '    }\n'),
        'new': '',
        'fails': ['detect', 'start', 'switch'],
    },
    'start-second-read-only-without-an-answer': {
        'file': 'module/detect.c',
        'old': ('    if (__EdidFailed(reason)) {\n'
                '        __PlanSecondRead(&device->Hotplug);\n'
                '    }\n'),
        'new': ('    if (reason == __ListEdidNotRead) {\n'
                '        __PlanSecondRead(&device->Hotplug);\n'
                '    }\n'),
        'fails': ['detect'],
    },
    'start-second-read-of-an-empty-list': {
        'file': 'module/detect.c',
        'old': ('    if (__EdidFailed(reason)) {\n'
                '        __PlanSecondRead(&device->Hotplug);\n'
                '    }\n'),
        'new': ('    if (__EdidFailed(reason) || reason == __ListNoModeLeft) {\n'
                '        __PlanSecondRead(&device->Hotplug);\n'
                '    }\n'),
        'fails': ['detect'],
    },
    'start-second-read-without-a-monitor': {
        'file': 'module/detect.c',
        'old': ('    if (__EdidFailed(reason)) {\n'
                '        __PlanSecondRead(&device->Hotplug);\n'
                '    }\n'),
        'new': ('    if (__EdidFailed(reason) || reason == __ListNoMonitor) {\n'
                '        __PlanSecondRead(&device->Hotplug);\n'
                '    }\n'),
        'fails': ['detect'],
    },
    'start-second-read-of-an-unknown-state': {
        'file': 'module/detect.c',
        'old': ('    if (__EdidFailed(reason)) {\n'
                '        __PlanSecondRead(&device->Hotplug);\n'
                '    }\n'),
        'new': ('    if (__EdidFailed(reason) || reason == __ListStateUnknown) {\n'
                '        __PlanSecondRead(&device->Hotplug);\n'
                '    }\n'),
        'fails': ['detect'],
    },
    'start-cancelled-look-plans-a-read': {
        'file': 'module/detect.c',
        'old': ('    if (usched_is_cancelled(cancellationToken)) {\n'
                '        NOTICE("bcm-display: the module unloads, the result'),
        'new': ('    if (__EdidFailed(reason)) {\n'
                '        __PlanSecondRead(&device->Hotplug);\n'
                '    }\n'
                '    if (usched_is_cancelled(cancellationToken)) {\n'
                '        NOTICE("bcm-display: the module unloads, the result'),
        'fails': ['detect'],
    },
    'start-waits-for-the-second-read': {
        'file': 'module/main.c',
        'old': '    BcmDisplayDetect(&g_device, cancellationToken);\n',
        'new': ('    BcmDisplayDetect(&g_device, cancellationToken);\n'
                '    if (g_device.Hotplug.SecondRead == BcmDisplaySecondReadWaiting) {\n'
                '        __WaitForWork(&g_hotplugEvent, true, g_device.Hotplug.SecondReadAt);\n'
                '    }\n'),
        'fails': ['start'],
    },
    'second-read-too-early': {
        'file': 'module/detect.c',
        'old': 'now >= watch->SecondReadAt ? __RoundSecondRead : __RoundNothing',
        'new': '((void)now, __RoundSecondRead)',
        'fails': ['detect', 'start'],
    },
    'second-read-one-tick-late': {
        'file': 'module/detect.c',
        'old': 'now >= watch->SecondReadAt',
        'new': 'now > watch->SecondReadAt',
        'fails': ['detect', 'start'],
    },
    'second-read-is-a-first-one': {
        'file': 'module/detect.c',
        'old': 'now >= watch->SecondReadAt ? __RoundSecondRead',
        'new': 'now >= watch->SecondReadAt ? __RoundFirstRead',
        'fails': ['detect', 'start'],
    },
    'interrupt-is-the-second-read': {
        'file': 'module/detect.c',
        'old': ('    if (deliveries != 0) {\n'
                '        return __RoundFirstRead;\n'
                '    }\n'),
        'new': ('    if (deliveries != 0) {\n'
                '        return watch->SecondRead == BcmDisplaySecondReadWaiting ? __RoundSecondRead : __RoundFirstRead;\n'
                '    }\n'),
        'fails': ['detect', 'start'],
    },
    'interrupt-waits-for-the-second-read': {
        'file': 'module/detect.c',
        'old': ('    if (deliveries != 0) {\n'
                '        return __RoundFirstRead;\n'),
        'new': ('    if (deliveries != 0 && watch->SecondRead != BcmDisplaySecondReadWaiting) {\n'
                '        return __RoundFirstRead;\n'),
        'fails': ['detect', 'start'],
    },
    'second-read-stays-planned': {
        'file': 'module/detect.c',
        'old': '    device->Hotplug.SecondRead = BcmDisplaySecondReadNone;\n',
        'new': '',
        'fails': ['detect', 'start'],
    },
    'second-read-planned-after-removal': {
        'file': 'module/detect.c',
        'old': ('        watch->SecondRead = BcmDisplaySecondReadNone;\n'
                '    }\n'
                '    switch'),
        'new': ('    }\n'
                '    switch'),
        'fails': ['detect'],
    },
    'second-read-from-the-round-start': {
        'file': 'module/detect.c',
        'old': '        failedAt = (uint64_t)time.Seconds * NSEC_PER_SEC + (uint64_t)time.Nanoseconds;\n',
        'new': '',
        'fails': ['detect', 'start'],
    },
    'second-read-clock-failure-silent': {
        'file': 'module/detect.c',
        'old': '        WARNING("bcm-display: reading the clock failed (%u), the wait for',
        'new': '        if (false) WARNING("bcm-display: reading the clock failed (%u), the wait for',
        'fails': ['detect'],
    },
    'second-read-not-announced': {
        'file': 'module/detect.c',
        'old': '    NOTICE("bcm-display: no usable EDID, it',
        'new': '    if (false) NOTICE("bcm-display: no usable EDID, it',
        'fails': ['detect'],
    },
    'second-read-after-5-seconds': {
        'file': 'module/device.h',
        'old': '#define BCM_DISPLAY_SECOND_READ_NS UINT64_C(1000000000)',
        'new': '#define BCM_DISPLAY_SECOND_READ_NS UINT64_C(5000000000)',
        'fails': ['detect', 'start'],
    },
    'second-read-not-waited-for': {
        'file': 'module/main.c',
        'old': ('        timed = true;\n'
                '        nextRound = watch->SecondReadAt;\n'),
        'new': '        nextRound = watch->SecondReadAt;\n',
        'fails': ['start'],
    },
    'second-read-at-the-poll': {
        'file': 'module/main.c',
        'old': '        nextRound = watch->SecondReadAt;\n',
        'new': '',
        'fails': ['start'],
    },
    'cancelled-round-keeps-the-edid': {
        'file': 'module/detect.c',
        'old': ('    if (usched_is_cancelled(cancellationToken)) {\n'
                '        NOTICE("bcm-display: the module unloads, the EDID'),
        'new': ('    if (false) {\n'
                '        NOTICE("bcm-display: the module unloads, the EDID'),
        'fails': ['detect', 'start'],
    },
    'cancelled-round-plans-a-read': {
        'file': 'module/detect.c',
        'old': ('the EDID of this round is dropped");\n'
                '        return true;'),
        'new': ('the EDID of this round is dropped");\n'
                '        return false;'),
        'fails': ['detect'],
    },
    'main-round-cannot-be-cancelled': {
        'file': 'module/main.c',
        'old': 'BcmDisplayHotplugRound(&g_device, cancellationToken, now);',
        'new': 'BcmDisplayHotplugRound(&g_device, NULL, now);',
        'fails': ['start'],
    },
    'new-list-not-logged': {
        'file': 'module/detect.c',
        'old': '    BcmDisplayEdidLog(&look->Report, result->Blocks);\n',
        'new': '',
        'fails': ['detect'],
    },
    'same-edid-logged': {
        'file': 'module/detect.c',
        'old': '    if (status == OS_EOK && __SameEdid(device->Detection, result)) {\n',
        'new': ('    if (status == OS_EOK && __SameEdid(device->Detection, result)) {\n'
                '        BcmDisplayEdidLog(&look->Report, result->Blocks);\n'),
        'fails': ['detect'],
    },
    'new-list-number-not-logged': {
        'file': 'module/detect.c',
        'old': '    NOTICE("bcm-display: mode list %u takes the place',
        'new': '    if (false) NOTICE("bcm-display: mode list %u takes the place',
        'fails': ['detect'],
    },
    'kept-list-number-not-logged': {
        'file': 'module/detect.c',
        'old': '    NOTICE("bcm-display: mode list %u stays',
        'new': '    if (false) NOTICE("bcm-display: mode list %u stays',
        'fails': ['detect'],
    },
    'second-read-looks-like-a-lost-interrupt': {
        'file': 'module/detect.c',
        'old': ('    if (work == __RoundSecondRead) {\n'
                '        return ", the EDID is read once more";\n'
                '    }\n'),
        'new': '',
        'fails': ['detect'],
    },
    # The HSM clock.
    'bcm2711-hsm-asked-every-time': {
        'file': 'hardware/bcm2711/backend.c',
        'old': '    hw->HsmRequest = BcmDisplayHsmAsked;\n',
        'new': '',
        'fails': ['hotplug'],
    },
    'bcm2711-hsm-failure-remembered': {
        'file': 'hardware/bcm2711/backend.c',
        'old': '    status = __RaiseClock(hw, BcmDisplayClockHdmiHsm, "HDMI HSM", BCM_DISPLAY_HDMI_HSM_FLOOR_HZ);\n',
        'new': ('    hw->HsmRequest = BcmDisplayHsmAsked;\n'
                '    status = __RaiseClock(hw, BcmDisplayClockHdmiHsm, "HDMI HSM", BCM_DISPLAY_HDMI_HSM_FLOOR_HZ);\n'),
        'fails': ['hotplug'],
    },
    'bcm2711-hsm-never-asked': {
        'file': 'hardware/bcm2711/backend.c',
        'old': '    if (hw->HsmRequest == BcmDisplayHsmAsked) {',
        'new': '    if (true) {',
        'fails': ['hotplug'],
    },
    'bcm2712-hsm-asked-every-time': {
        'file': 'hardware/bcm2712/backend.c',
        'old': '    hw->HsmRequest = BcmDisplayHsmAsked;\n',
        'new': '',
        'fails': ['hotplug'],
    },
    'bcm2712-hsm-failure-remembered': {
        'file': 'hardware/bcm2712/backend.c',
        'old': '    status = __RaiseClock(hw, BcmDisplayClockHdmiHsm, "HDMI HSM", BCM_DISPLAY_HDMI_HSM_FLOOR_HZ);\n',
        'new': ('    hw->HsmRequest = BcmDisplayHsmAsked;\n'
                '    status = __RaiseClock(hw, BcmDisplayClockHdmiHsm, "HDMI HSM", BCM_DISPLAY_HDMI_HSM_FLOOR_HZ);\n'),
        'fails': ['hotplug'],
    },
    'bcm2712-hsm-never-asked': {
        'file': 'hardware/bcm2712/backend.c',
        'old': '    if (hw->HsmRequest == BcmDisplayHsmAsked) {',
        'new': '    if (true) {',
        'fails': ['hotplug'],
    },
    # Faults of display-common that the real module shows: a stop and a start of the output
    # that must not happen, or one that is missing (docs/display-console-design.md).
    'console-returns-through-off': {
        'tree': 'display-common',
        'file': 'state.c',
        'old': '    if (DisplayConsoleIsDue(slot)) {\n        status = DisplayConsoleGive(',
        'new': '    if (false) {\n        status = DisplayConsoleGive(',
        'fails': ['console'],
    },
    'console-not-shown-after-pending-list': {
        'tree': 'display-common',
        'file': 'service.c',
        'old': 'status = DisplayConsoleShow(service, i);',
        'new': 'status = OS_EOK;',
        'fails': ['console'],
    },
    'console-failed-start-tried-by-worker': {
        'tree': 'display-common',
        'file': 'console.c',
        'old': ('    if (status != OS_EOK) {\n'
                '        console->State = DisplayConsoleFailed;\n'
                '        return status;\n'
                '    }\n'
                '    console->State = DisplayConsoleGiven;'),
        'new': ('    if (status != OS_EOK) {\n'
                '        return status;\n'
                '    }\n'
                '    console->State = DisplayConsoleGiven;'),
        'fails': ['console'],
    },
    'console-started-from-old-list': {
        'tree': 'display-common',
        'file': 'console.c',
        'old': 'if (console->ListNumber != info.ListNumber) {',
        'new': 'if (false) {',
        'fails': ['console'],
    },
    'console-started-after-failed-client': {
        'tree': 'display-common',
        'file': 'state.c',
        'old': 'if (status != OS_EOK && service->Outputs[output].ListCount != 0) {',
        'new': 'if (status != OS_EOK) {',
        'fails': ['console'],
    },
}


def generate_clients(work_dir: Path) -> Path:
    """Generates the headers of CLIENT_PROTOCOLS and SERVER_PROTOCOLS with the
    local gracht generator."""
    gen_dir = work_dir / 'gen'
    gen_dir.mkdir(exist_ok=True)
    protocols = [(name, '--client') for name in CLIENT_PROTOCOLS]
    protocols += [(name, '--server') for name in SERVER_PROTOCOLS]
    for protocol, side in protocols:
        cmd = [sys.executable, str(ROOT / 'librt/libgracht/generator/parser.py'),
               '--service', str(ROOT / protocol),
               '--out', str(gen_dir), '--lang-c', side]
        res = subprocess.run(cmd, capture_output=True, text=True)
        if res.returncode != 0:
            raise RuntimeError(f'gracht generator failed for {protocol}:\n{res.stdout}\n{res.stderr}')
    return gen_dir


def include_flags(bcm_dir: Path, handle_dir: Path) -> list[str]:
    return [
        f'-I{ROOT}/testing/include',
        f'-I{ROOT}/librt/libos/include',
        f'-I{ROOT}/librt/libddk/include',
        f'-I{ROOT}/modules/graphics/display-common/include',
        f'-I{EDID_DIR}/include',
        f'-I{handle_dir}/include',
        f'-I{bcm_dir}/hardware/include',
        f'-I{bcm_dir}/hardware',
        f'-I{bcm_dir}/module',
    ]


def module_flags(gen_dir: Path) -> list[str]:
    """Extra flags for the module files: gracht, the generated client headers
    and the libc headers the host lacks (internal/_utils.h, internal/_tls.h).
    internal/_tls.h keeps a struct tm. The Vali build compiles it without
    time.h, as services/deviced/core/dma-recovery.c does, while the host's
    wchar.h only declares struct tm, so time.h comes first here.
    The handle service waits on a notification queue, which needs the event
    flags and struct ioset_event of the Vali ioset.h. testing/include holds a
    stand-in with the same include guard that only declares the structure,
    so the Vali header is included first."""
    return [
        '-D_DEFAULT_SOURCE', '-Derrno_t=int', '-include', 'time.h',
        '-include', f'{ROOT}/librt/libc/include/ioset.h',
        f'-I{ROOT}/librt/libgracht/include',
        '-isystem', str(gen_dir),
        '-idirafter', f'{ROOT}/librt/libc/include',
    ]


def start_flags() -> list[str]:
    """Extra flags of start_test.c, which includes main.c. ddk/convert.h needs
    the headers of libusb and libds, compares an int with a count, and holds
    static functions that main.c does not use. The host's own event.h belongs to
    another library, so that of Vali comes first."""
    return [
        '-Wno-sign-compare', '-Wno-unused-function',
        '-include', f'{ROOT}/librt/libc/include/event.h',
        f'-I{ROOT}/librt/libusb/include',
        f'-I{ROOT}/librt/libds/include',
    ]


def build_and_run(trees: dict[str, Path], work_dir: Path, clang: str, gen_dir: Path,
                  only_tests=None) -> dict[str, bool]:
    bcm_dir = trees['bcm-display']
    handle_dir = trees['session-handle']
    display_srcs = [str(trees['display-common'] / s) for s in DISPLAY_SOURCES]
    incs = include_flags(bcm_dir, handle_dir)
    module_srcs = [str(bcm_dir / s) for s in MODULE_SOURCES] + [
        str(bcm_dir / 'hardware/common/mode.c'), str(handle_dir / 'service.c'),
        str(ROOT / 'librt/libddk/devices/firmware-node.c')]
    hw_srcs = [str(bcm_dir / s) for s in HW_SOURCES]
    host_srcs = [str(HERE / 'module_host.c'), str(HERE / 'monitor_host.c')]
    detect_srcs = [str(bcm_dir / s) for s in DETECT_SOURCES] + [
        str(bcm_dir / 'hardware/common/limits.c')] + [str(EDID_DIR / s) for s in EDID_SOURCES]
    targets = {
        'bcm2711': hw_srcs + [str(HERE / 'reg_model.c'), str(HERE / 'bcm2711_test.c')],
        'bcm2712': hw_srcs + [str(HERE / 'reg_model.c'), str(HERE / 'bcm2712_test.c')],
        'modes': hw_srcs + [str(HERE / 'reg_model.c'), str(HERE / 'modes_test.c')],
        'hotplug': hw_srcs + [str(HERE / 'reg_model.c'), str(HERE / 'hotplug_test.c')],
        'storage': [str(bcm_dir / 'module/storage.c'), str(HERE / 'storage_test.c')],
        'module': module_srcs + host_srcs + [str(HERE / 'module_test.c')],
        'render': module_srcs + host_srcs + [str(HERE / 'render_test.c')],
        'handles': module_srcs + host_srcs + [str(HERE / 'session_handle_test.c')],
        'detect': module_srcs + detect_srcs + host_srcs + [
            str(HERE.parent / 'edid/builder.c'), str(HERE / 'detect_test.c')],
        'start': module_srcs + detect_srcs + host_srcs + [str(HERE / 'start_test.c')],
        'switch': module_srcs + detect_srcs + host_srcs + display_srcs + [
            str(HERE.parent / 'edid/builder.c'), str(HERE / 'switch_test.c')],
        'console': module_srcs + detect_srcs + host_srcs + display_srcs + [str(HERE / 'console_test.c')],
    }
    results = {}
    for name, srcs in targets.items():
        if only_tests and name not in only_tests:
            continue
        binary = work_dir / f'{name}_test'
        extra = module_flags(gen_dir) if name in MODULE_TESTS else []
        if name == 'start':
            extra += start_flags()
        if name == 'detect':
            # detect_test.c makes these two fail.
            extra += ['-Wl,--wrap=EdidParse', '-Wl,--wrap=calloc']
        if name in DISPLAY_TESTS:
            extra += ['-DMODULE_HOST_REAL_DISPLAY', '-pthread']
        cmd = [clang, *COMMON_FLAGS, *incs, *extra, *srcs, '-o', str(binary)]
        build = subprocess.run(cmd, capture_output=True, text=True)
        if build.returncode != 0:
            raise RuntimeError(f'Compile failed for {name}:\n{build.stderr}')
        run = subprocess.run([str(binary)], capture_output=True, text=True, timeout=15)
        results[name] = run.returncode == 0
        if only_tests is None and run.returncode != 0:
            print(run.stdout)
            print(run.stderr)
    if only_tests is None or 'fast-handlers' in only_tests:
        if can_check_fast_handlers():
            results['fast-handlers'] = fast_handlers_stay_inside(bcm_dir, work_dir, gen_dir)
        else:
            print('fast handler check: skipped (VALICC or llvm-objdump not found)')
    return results


def valicc_clang() -> Path:
    return Path(os.environ.get('VALICC', '/usr/local/valicc')) / 'bin/clang'


def can_check_fast_handlers() -> bool:
    return valicc_clang().exists() and shutil.which('llvm-objdump') is not None


def fast_handlers_stay_inside(bcm_dir: Path, work_dir: Path, gen_dir: Path) -> bool:
    """Checks the object code of the fast handlers of interrupt.c. The kernel maps
    one page from the entry of a handler and nothing else of the module. So the
    handler may have no relocation and no direct call, must fit the page, and may
    call nothing but its function table. It is built with the flags of
    cmake/aarch64PlatformConfig.cmake."""
    obj = work_dir / 'interrupt.handlers.obj'
    cmd = [
        str(valicc_clang()), '--target=aarch64-unknown-vali', '-std=c11', '-D_MOLLENOS', '-D__VALI__',
        '-fms-extensions', '-ffreestanding', '-march=armv8-a', '-mno-outline-atomics', '-O3',
        '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-ffunction-sections',
        *vali_include_flags(bcm_dir, gen_dir),
        '-c', str(bcm_dir / 'module/interrupt.c'), '-o', str(obj),
    ]
    res = subprocess.run(cmd, capture_output=True, text=True)
    if res.returncode != 0:
        raise RuntimeError(f'aarch64 compile of the fast handlers failed:\n{res.stderr}')

    # The indirect calls each handler makes: the pixel valve handler reads, writes and
    # signals, the hot plug handler only signals.
    for symbol, calls in (('BcmDisplayPvFastInterrupt', 3), ('BcmDisplayHotplugFastInterrupt', 1)):
        listing = subprocess.run(['llvm-objdump', '-d', '-r', f'--disassemble-symbols={symbol}', str(obj)],
                                 capture_output=True, text=True, check=True).stdout
        parts = listing.split(f'<{symbol}>:')
        if len(parts) != 2:
            raise RuntimeError(f'{symbol} was not found in the object code')
        body = parts[1]
        code = re.findall(r'^\s*[0-9a-f]+: [0-9a-f]{8}\s+(\S+)', body, re.MULTILINE)
        if len(code) * 4 >= 4096 or re.search(r'IMAGE_REL|R_AARCH64', body) or 'bl' in code or \
                code.count('blr') + code.count('br') != calls:
            print(f'{symbol} reaches outside its page or makes another number of calls than {calls}:\n{body}')
            return False
    return True


def vali_include_flags(bcm_dir: Path, gen_dir: Path) -> list[str]:
    """The include directories of a module file in an AArch64 build."""
    return [
        f'-I{ROOT}/librt/libc/include',
        f'-I{ROOT}/librt/libos/include',
        f'-I{ROOT}/librt/libddk/include',
        f'-I{ROOT}/modules/graphics/display-common/include',
        f'-I{EDID_DIR}/include',
        f'-I{HANDLE_DIR}/include',
        f'-I{bcm_dir}/hardware/include',
        f'-I{bcm_dir}/hardware',
        f'-I{ROOT}/librt/libgracht/include',
        '-isystem', str(gen_dir),
        f'-I{bcm_dir}/module',
    ]


def aarch64_compile_check(work_dir: Path, gen_dir: Path) -> None:
    clang = valicc_clang()
    if not clang.exists():
        print('aarch64 compile check: skipped (VALICC not found)')
        return
    incs = vali_include_flags(BCM_DIR, gen_dir)
    for src in HW_SOURCES:
        obj = work_dir / (Path(src).stem + '.aarch64.obj')
        cmd = [
            str(clang), '--target=aarch64-unknown-vali', '-std=c11',
            '-D_MOLLENOS', '-D__VALI__',
            '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
            '-c', *incs, str(BCM_DIR / src), '-o', str(obj),
        ]
        res = subprocess.run(cmd, capture_output=True, text=True)
        if res.returncode != 0:
            raise RuntimeError(f'aarch64 compile failed for {src}:\n{res.stderr}')
    for src in [BCM_DIR / s for s in MODULE_SOURCES + DETECT_SOURCES] + [HANDLE_DIR / 'service.c']:
        cmd = [
            str(clang), '--target=aarch64-unknown-vali', '-std=c11',
            '-D_MOLLENOS', '-D__VALI__',
            '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
            '-fsyntax-only', *incs, str(src),
        ]
        res = subprocess.run(cmd, capture_output=True, text=True)
        if res.returncode != 0:
            raise RuntimeError(f'aarch64 compile failed for {src}:\n{res.stderr}')
    print('aarch64 compile check: passed')


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()

    clang = shutil.which('clang')
    if not clang:
        raise RuntimeError('clang is required')

    with tempfile.TemporaryDirectory(prefix='bcm-display-test-') as tmp:
        work = Path(tmp)
        gen_dir = generate_clients(work)
        results = build_and_run(TREES, work, clang, gen_dir)
        for name, ok in results.items():
            if not ok:
                print(f'FAIL: {name}')
                return 1
            print(f'PASS: {name}')

        aarch64_compile_check(work, gen_dir)

        if args.mutation_check:
            for mut_name, spec in MUTATIONS.items():
                tree = spec.get('tree', 'bcm-display')
                mut_dir = work / f'mut-{mut_name}'
                shutil.copytree(TREES[tree], mut_dir)
                target_file = mut_dir / spec['file']
                text = target_file.read_text()
                count = text.count(spec['old'])
                if count != 1:
                    raise RuntimeError(f'Mutation {mut_name}: expected 1 match in {spec["file"]}, found {count}')
                target_file.write_text(text.replace(spec['old'], spec['new'], 1))

                mut_work = work / f'build-{mut_name}'
                mut_work.mkdir()
                mut_results = build_and_run({**TREES, tree: mut_dir}, mut_work, clang, gen_dir,
                                            only_tests=spec['fails'])
                for t in spec['fails']:
                    if t == 'fast-handlers' and not can_check_fast_handlers():
                        continue
                    if mut_results.get(t, True):
                        print(f'SURVIVED: {mut_name} (test {t} still passed)')
                        return 1
                print(f'Mutation rejected: {mut_name}')
            print(f'All {len(MUTATIONS)} mutations rejected')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
