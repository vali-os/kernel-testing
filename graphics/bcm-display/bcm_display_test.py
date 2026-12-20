#!/usr/bin/env python3
"""Host regression and mutation tests for bcm-display hardware and module code.

Compiles the BCM2711 backend, BCM2712 backend, AVI/mode helpers and module
storage.c directly with Clang, AddressSanitizer and UndefinedBehaviorSanitizer.
The module's platform.c, service.c and interrupt.c are built unchanged against
the stand-ins of module_host.c. Their syslog client header is made by the local
gracht generator from protocols/syslog.gr. Also checks AArch64 cross-compilation
of the hardware sources and of those module files when VALICC is available.
With --mutation-check, injects targeted faults into a temporary copy and
verifies that the named test fails for each fault.
"""

import argparse
import os
import sys
from pathlib import Path
import shutil
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
BCM_DIR = ROOT / 'modules/graphics/bcm-display'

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
        'old': 'frameOut[3] = (uint8_t)((0U - sum) & 0xFFU);',
        'new': 'frameOut[3] = (uint8_t)((1U - sum) & 0xFFU);',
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
        'old': 'if ((sched & HDMI5_SCHED_HDMI_ACTIVE) == 0) {',
        'new': 'if (false && (sched & HDMI5_SCHED_HDMI_ACTIVE) == 0) {',
        'fails': ['bcm2711'],
    },
    'hdmi5-skip-avi-enable': {
        'file': 'hardware/bcm2711/hdmi5.c',
        'old': 'config |= (1U << BCM_DISPLAY_AVI_PACKET_ID);',
        'new': '(void)config;',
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
    'storage-skip-revoke-on-destroy': {
        'file': 'module/storage.c',
        'old': 'if (image->ReleaseStep < BcmDisplayImageTokenRevoked) {',
        'new': 'if (false && image->ReleaseStep < BcmDisplayImageTokenRevoked) {',
        'fails': ['storage'],
    },
    # Fix 1: a failed EnableOutput stops what it started.
    'bcm2711-failed-start-not-stopped': {
        'file': 'hardware/bcm2711/backend.c',
        'old': 'stopStatus = __StopFailedStart(hw);',
        'new': '(void)__StopFailedStart; stopStatus = OS_EOK; hw->OutputState = BcmDisplayOutputOff;',
        'fails': ['bcm2711'],
    },
    'bcm2711-failed-start-keeps-channel': {
        'file': 'hardware/bcm2711/backend.c',
        'old': '    status = Bcm2711HvsStopChannel(hw, 0U);\n    if (status != OS_EOK) {\n        result = status;',
        'new': '    status = OS_EOK;\n    if (status != OS_EOK) {\n        result = status;',
        'fails': ['bcm2711'],
    },
    'bcm2711-failed-start-keeps-pv': {
        'file': 'hardware/bcm2711/backend.c',
        'old': '    status = Bcm2711Pv2Reset(hw);\n    if (status != OS_EOK) {\n        result = status;',
        'new': '    status = OS_EOK;\n    if (status != OS_EOK) {\n        result = status;',
        'fails': ['bcm2711'],
    },
    'bcm2711-failed-start-keeps-hdmi-video': {
        'file': 'hardware/bcm2711/backend.c',
        'old': '    status = Bcm2711HdmiDisableVideo(hw);\n    if (status != OS_EOK) {\n        result = status;\n    }\n'
               '    status = Bcm2711Pv2Reset(hw);\n    if (status != OS_EOK) {\n        result = status;',
        'new': '    status = Bcm2711Pv2Reset(hw);\n    if (status != OS_EOK) {\n        result = status;',
        'fails': ['bcm2711'],
    },
    'bcm2711-failed-start-keeps-phy': {
        'file': 'hardware/bcm2711/backend.c',
        'old': '    status = Bcm2711HdmiPowerdown(hw);\n    if (status != OS_EOK) {\n        result = status;',
        'new': '    status = OS_EOK;\n    if (status != OS_EOK) {\n        result = status;',
        'fails': ['bcm2711'],
    },
    'bcm2711-failed-stop-ends-early': {
        'file': 'hardware/bcm2711/backend.c',
        'old': '    status = Bcm2711Pv2StopVideo(hw);\n    if (status != OS_EOK) {\n        result = status;\n    }',
        'new': '    status = Bcm2711Pv2StopVideo(hw);\n    if (status != OS_EOK) {\n        return status;\n    }',
        'fails': ['bcm2711'],
    },
    'bcm2711-no-starting-state': {
        'file': 'hardware/bcm2711/backend.c',
        'old': '    hw->OutputState = BcmDisplayOutputStarting;\n',
        'new': '',
        'fails': ['bcm2711'],
    },
    'bcm2712-failed-start-not-stopped': {
        'file': 'hardware/bcm2712/backend.c',
        'old': 'stopStatus = __StopFailedStart(hw);',
        'new': '(void)__StopFailedStart; stopStatus = OS_EOK; hw->OutputState = BcmDisplayOutputOff;',
        'fails': ['bcm2712'],
    },
    'bcm2712-failed-start-keeps-channel': {
        'file': 'hardware/bcm2712/backend.c',
        'old': '    status = Bcm2712HvsStopChannel(hw, 0U);\n    if (status != OS_EOK) {\n        result = status;',
        'new': '    status = OS_EOK;\n    if (status != OS_EOK) {\n        result = status;',
        'fails': ['bcm2712'],
    },
    'bcm2712-failed-start-keeps-hdmi-video': {
        'file': 'hardware/bcm2712/backend.c',
        'old': '    status = Bcm2712HdmiDisableVideo(hw);\n    if (status != OS_EOK) {\n        result = status;\n    }\n'
               '    status = Bcm2712Pv0Reset(hw);\n    if (status != OS_EOK) {\n        result = status;',
        'new': '    status = Bcm2712Pv0Reset(hw);\n    if (status != OS_EOK) {\n        result = status;',
        'fails': ['bcm2712'],
    },
    'bcm2712-failed-start-keeps-phy': {
        'file': 'hardware/bcm2712/backend.c',
        'old': '    status = Bcm2712HdmiPowerdown(hw);\n    if (status != OS_EOK) {\n        result = status;',
        'new': '    status = OS_EOK;\n    if (status != OS_EOK) {\n        result = status;',
        'fails': ['bcm2712'],
    },
    'bcm2712-failed-stop-ends-early': {
        'file': 'hardware/bcm2712/backend.c',
        'old': '    status = Bcm2712Pv0StopVideo(hw);\n    if (status != OS_EOK) {\n        result = status;\n    }',
        'new': '    status = Bcm2712Pv0StopVideo(hw);\n    if (status != OS_EOK) {\n        return status;\n    }',
        'fails': ['bcm2712'],
    },
    # Fix 2: the two HDMI waits warn and go on.
    'hdmi5-active-timeout-fails': {
        'file': 'hardware/bcm2711/hdmi5.c',
        'old': '                      __HDMI5_ACTIVE_TIMEOUT_MS);\n    }',
        'new': '                      __HDMI5_ACTIVE_TIMEOUT_MS);\n        return OS_ETIMEOUT;\n    }',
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
        'old': '                      __HDMI6_ACTIVE_TIMEOUT_MS);\n    }',
        'new': '                      __HDMI6_ACTIVE_TIMEOUT_MS);\n        return OS_ETIMEOUT;\n    }',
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
        'old': 'if ((sched & HDMI6_SCHED_HDMI_ACTIVE) == 0) {',
        'new': 'if (false && (sched & HDMI6_SCHED_HDMI_ACTIVE) == 0) {',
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
        'old': 'now - outState->PendingSince >= BCM_DISPLAY_LIST_TAKE_TIMEOUT_NS) {',
        'new': 'now - outState->PendingSince >= BCM_DISPLAY_LIST_TAKE_TIMEOUT_NS / 4U) {',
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
        'old': 'now - outState->FirstSampleAt >= BCM_DISPLAY_SECOND_SAMPLE_DELAY_NS) {',
        'new': 'now - outState->FirstSampleAt >= BCM_DISPLAY_SECOND_SAMPLE_DELAY_NS / 4U) {',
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
        'old': '        __NoteOutputStart(device);\n',
        'new': '        (void)__NoteOutputStart;\n',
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
        'old': '    outState->FrameWatch = BcmDisplayFramesOff;\n    outState->PendingAction = BcmDisplayPendingDisable;',
        'new': '    outState->PendingAction = BcmDisplayPendingDisable;',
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
}


def generate_syslog_client(work_dir: Path) -> Path:
    """Generates sys_log_service_client.h with the local gracht generator."""
    gen_dir = work_dir / 'gen'
    gen_dir.mkdir(exist_ok=True)
    cmd = [sys.executable, str(ROOT / 'librt/libgracht/generator/parser.py'),
           '--service', str(ROOT / 'protocols/syslog.gr'),
           '--out', str(gen_dir), '--lang-c', '--client']
    res = subprocess.run(cmd, capture_output=True, text=True)
    if res.returncode != 0:
        raise RuntimeError(f'gracht generator failed:\n{res.stdout}\n{res.stderr}')
    return gen_dir


def include_flags(bcm_dir: Path) -> list[str]:
    return [
        f'-I{ROOT}/testing/include',
        f'-I{ROOT}/librt/libos/include',
        f'-I{ROOT}/librt/libddk/include',
        f'-I{ROOT}/modules/graphics/display-common/include',
        f'-I{bcm_dir}/hardware/include',
        f'-I{bcm_dir}/hardware',
        f'-I{bcm_dir}/module',
    ]


def module_flags(gen_dir: Path) -> list[str]:
    """Extra flags for the module files: gracht, the generated syslog client
    and the libc headers the host lacks (internal/_utils.h)."""
    return [
        '-D_DEFAULT_SOURCE', '-Derrno_t=int',
        f'-I{ROOT}/librt/libgracht/include',
        '-isystem', str(gen_dir),
        '-idirafter', f'{ROOT}/librt/libc/include',
    ]


def build_and_run(bcm_dir: Path, work_dir: Path, clang: str, gen_dir: Path,
                  only_tests=None) -> dict[str, bool]:
    incs = include_flags(bcm_dir)
    hw_srcs = [str(bcm_dir / s) for s in HW_SOURCES]
    targets = {
        'bcm2711': hw_srcs + [str(HERE / 'reg_model.c'), str(HERE / 'bcm2711_test.c')],
        'bcm2712': hw_srcs + [str(HERE / 'reg_model.c'), str(HERE / 'bcm2712_test.c')],
        'storage': [str(bcm_dir / 'module/storage.c'), str(HERE / 'storage_test.c')],
        'module': [str(bcm_dir / s) for s in MODULE_SOURCES] +
                  [str(HERE / 'module_host.c'), str(HERE / 'module_test.c')],
    }
    results = {}
    for name, srcs in targets.items():
        if only_tests and name not in only_tests:
            continue
        binary = work_dir / f'{name}_test'
        extra = module_flags(gen_dir) if name == 'module' else []
        cmd = [clang, *COMMON_FLAGS, *incs, *extra, *srcs, '-o', str(binary)]
        build = subprocess.run(cmd, capture_output=True, text=True)
        if build.returncode != 0:
            raise RuntimeError(f'Compile failed for {name}:\n{build.stderr}')
        run = subprocess.run([str(binary)], capture_output=True, text=True, timeout=15)
        results[name] = run.returncode == 0
        if only_tests is None and run.returncode != 0:
            print(run.stdout)
            print(run.stderr)
    return results


def aarch64_compile_check(work_dir: Path, gen_dir: Path) -> None:
    valicc = Path(os.environ.get('VALICC', '/usr/local/valicc'))
    clang = valicc / 'bin/clang'
    if not clang.exists():
        print('aarch64 compile check: skipped (VALICC not found)')
        return
    incs = [
        f'-I{ROOT}/librt/libc/include',
        f'-I{ROOT}/librt/libos/include',
        f'-I{ROOT}/librt/libddk/include',
        f'-I{ROOT}/modules/graphics/display-common/include',
        f'-I{BCM_DIR}/hardware/include',
        f'-I{BCM_DIR}/hardware',
    ]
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
    module_incs = incs + [
        f'-I{ROOT}/librt/libgracht/include',
        '-isystem', str(gen_dir),
        f'-I{BCM_DIR}/module',
    ]
    for src in MODULE_SOURCES:
        cmd = [
            str(clang), '--target=aarch64-unknown-vali', '-std=c11',
            '-D_MOLLENOS', '-D__VALI__',
            '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
            '-fsyntax-only', *module_incs, str(BCM_DIR / src),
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
        gen_dir = generate_syslog_client(work)
        results = build_and_run(BCM_DIR, work, clang, gen_dir)
        for name, ok in results.items():
            if not ok:
                print(f'FAIL: {name}')
                return 1
            print(f'PASS: {name}')

        aarch64_compile_check(work, gen_dir)

        if args.mutation_check:
            for mut_name, spec in MUTATIONS.items():
                mut_dir = work / f'mut-{mut_name}'
                shutil.copytree(BCM_DIR, mut_dir)
                target_file = mut_dir / spec['file']
                text = target_file.read_text()
                count = text.count(spec['old'])
                if count != 1:
                    raise RuntimeError(f'Mutation {mut_name}: expected 1 match in {spec["file"]}, found {count}')
                target_file.write_text(text.replace(spec['old'], spec['new'], 1))

                mut_work = work / f'build-{mut_name}'
                mut_work.mkdir()
                mut_results = build_and_run(mut_dir, mut_work, clang, gen_dir, only_tests=spec['fails'])
                for t in spec['fails']:
                    if mut_results.get(t, True):
                        print(f'SURVIVED: {mut_name} (test {t} still passed)')
                        return 1
                print(f'Mutation rejected: {mut_name}')
            print(f'All {len(MUTATIONS)} mutations rejected')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
