#!/usr/bin/env python3
"""Host regression and mutation tests for the EDID library and the mode limits.

Builds modules/graphics/edid with Clang, AddressSanitizer and
UndefinedBehaviorSanitizer: tables_test.c checks every row of its tables,
parser_test.c parses EDIDs that it builds byte by byte and the EDID of one real
screen, and limits_test.c checks hardware/common/limits.c of bcm-display. Also
compiles the sources for AArch64 when VALICC is available. With
--mutation-check, injects targeted faults into a temporary copy and verifies
that the named test fails for each.
"""

import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
EDID_DIR = ROOT / 'modules/graphics/edid'
HARDWARE_DIR = ROOT / 'modules/graphics/bcm-display/hardware'

# The source directories a mutation can change ('tree'), edid unless it names
# another.
TREES = {'edid': EDID_DIR, 'hardware': HARDWARE_DIR}

FLAGS = [
    '-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-D_DEFAULT_SOURCE',
    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
    '-fno-omit-frame-pointer', '-UNDEBUG',
]

EDID_SOURCES = ['edid.c', 'modes.c', 'tables.c']
HARDWARE_SOURCES = ['common/limits.c', 'common/mode.c']


def mutation(file, old, new, *fails, tree='edid'):
    return {'tree': tree, 'file': file, 'old': old, 'new': new, 'fails': list(fails)}


MUTATIONS = {
    # The tables.
    'table-video-code-porch': mutation(
        'tables.c', '{ 4U, 1U, EdidShape16To9, { 74250U, 1280U, 110U, 40U, 220U,',
        '{ 4U, 1U, EdidShape16To9, { 74250U, 1280U, 40U, 110U, 220U,', 'tables'),
    'table-video-code-shape': mutation(
        'tables.c', '{ 3U, 1U, EdidShape16To9,', '{ 3U, 1U, EdidShape4To3,', 'tables'),
    'table-monitor-mode-polarity': mutation(
        'tables.c', '{ 148500U, 1920U, 88U, 44U, 148U, 1080U, 4U, 5U, 36U, true, true } },\n    { 0x53U',
        '{ 148500U, 1920U, 88U, 44U, 148U, 1080U, 4U, 5U, 36U, false, false } },\n    { 0x53U', 'tables'),
    'table-monitor-mode-blanking': mutation(
        'tables.c', '{ 0x44U, 60U, EdidBlankingReduced,', '{ 0x44U, 60U, EdidBlankingNormal,', 'tables'),
    'table-established-bits-swapped': mutation(
        'tables.c', '0x05U, 0x06U, 0x08U, 0x09U,', '0x06U, 0x05U, 0x08U, 0x09U,', 'tables'),
    'table-established-three-shifted': mutation(
        'tables.c', '0x46U, 0x47U, 0x49U, 0x4AU', '0x47U, 0x46U, 0x49U, 0x4AU', 'tables'),
    'fallback-wrong-mode': mutation(
        'private.h', '#define EDID_MONITOR_MODE_800X600_60  0x09U',
        '#define EDID_MONITOR_MODE_800X600_60  0x08U', 'tables'),
    'fallback-preferred': mutation(
        'edid.c', 'EdidModesAdd(monitorOut, &timing, EdidModeFallback, false);',
        'EdidModesAdd(monitorOut, &timing, EdidModeFallback, i == 0);', 'tables'),
    'refresh-not-rounded': mutation(
        'modes.c', '(rate + pixels / 2U) / pixels', 'rate / pixels', 'tables'),

    # The checks of a block.
    'header-one-wrong-byte-only': mutation(
        'edid.c', '#define __HEADER_MIN_RIGHT      6U', '#define __HEADER_MIN_RIGHT      7U', 'parser'),
    'header-three-wrong-bytes': mutation(
        'edid.c', '#define __HEADER_MIN_RIGHT      6U', '#define __HEADER_MIN_RIGHT      5U', 'parser'),
    'header-damage-in-checksum': mutation(
        'edid.c', 'sum = __SumBytes(g_header, __HEADER_BYTES);', 'sum = __SumBytes(block, __HEADER_BYTES);',
        'parser'),
    'base-checksum-ignored': mutation(
        'edid.c', 'if ((sum & 0xFFU) != 0) {', 'if (false) {', 'parser'),
    'base-version-ignored': mutation(
        'edid.c', 'if (block[__BASE_VERSION] != 1U) {', 'if (false) {', 'parser'),
    'block-count-without-limit': mutation(
        'edid.c', 'if (*blockCountOut > EDID_MAX_BLOCKS) {', 'if (false) {', 'parser'),
    'damaged-cta-block-left-out': mutation(
        'edid.c', 'if (block[0] == __EXTENSION_TAG_CTA) {', 'if (block[0] == __EXTENSION_TAG_CTA && !damaged) {',
        'parser'),
    'damaged-cta-block-not-counted': mutation(
        'edid.c', '                parser->Monitor->DamagedBlocks++;\n', '', 'parser'),
    'damaged-cta-block-not-reported': mutation(
        'edid.c', 'if ((__SumBytes(block, EDID_BLOCK_BYTES) & 0xFFU) != 0) {', 'if (false) {', 'parser'),
    'damaged-other-block-not-counted': mutation(
        'edid.c', '} else if (damaged || block[0]', '} else if (block[0]', 'parser'),
    'damaged-other-block-read': mutation(
        'edid.c', 'if (block[0] == __EXTENSION_TAG_CTA) {', 'if (block[0] == __EXTENSION_TAG_CTA || damaged) {',
        'parser'),
    'unknown-extension-read': mutation(
        'edid.c', 'if (block[0] == __EXTENSION_TAG_CTA) {', 'if (block[0] != __EXTENSION_TAG_MAP) {', 'parser'),
    'map-block-counted': mutation(
        'edid.c', '} else if (damaged || block[0] != __EXTENSION_TAG_MAP) {', '} else {', 'parser'),
    'reads-more-than-announced': mutation(
        'edid.c', 'blockCount < announced ? blockCount : announced', 'blockCount', 'parser'),
    'reads-more-than-given': mutation(
        'edid.c', 'blockCount < announced ? blockCount : announced', 'announced', 'parser'),
    'bad-base-keeps-old-result': mutation(
        'edid.c', '    memset(monitorOut, 0, sizeof(EdidMonitor_t));\n    if (blocks == NULL',
        '    if (blocks == NULL', 'parser'),

    # Data blocks.
    'data-block-past-end': mutation(
        'edid.c', 'if (length > end - offset - 1U) {', 'if (false) {', 'parser'),
    'data-block-one-past-end': mutation(
        'edid.c', 'if (length > end - offset - 1U) {', 'if (length > end - offset) {', 'parser'),
    'data-blocks-end-ignored': mutation(
        'edid.c', '|| end > __CTA_LAST_BYTE) {', ') {', 'parser'),
    'data-blocks-of-old-revision': mutation(
        'edid.c', 'if (block[__CTA_REVISION] < __CTA_DATA_REVISION ||', 'if (', 'parser'),
    'extension-timings-low-offset': mutation(
        'edid.c', 'if (offset < __CTA_DATA_START) {', 'if (false) {', 'parser'),
    'extension-timings-over-checksum': mutation(
        'edid.c', 'offset + __DESCRIPTOR_BYTES <= end;', 'offset < end;', 'parser'),
    'native-mark-kept': mutation(
        'edid.c', 'code &= 0x7FU;', '(void)code;', 'parser'),
    'native-mark-of-high-codes': mutation(
        'edid.c', 'if (code >= 129U && code <= 192U) {', 'if (code >= 129U) {', 'parser'),
    'video-code-skip-not-counted': mutation(
        'edid.c', 'monitor->SkippedVideoCodes++;', '(void)monitor;', 'parser'),
    'extended-block-as-video-codes': mutation(
        'edid.c', 'if (kind == __DATA_KIND_VIDEO) {', 'if (kind == __DATA_KIND_VIDEO || kind == 7U) {', 'parser'),
    'vendor-id-ignored': mutation(
        'edid.c', 'if (vendor == __VENDOR_HDMI && ', 'if (', 'parser'),
    'vendor-short-block': mutation(
        'edid.c', '#define __VENDOR_HDMI_MIN_LENGTH 5U', '#define __VENDOR_HDMI_MIN_LENGTH 3U', 'parser'),
    'vendor-clock-past-block': mutation(
        'edid.c', 'if (length > __VENDOR_HDMI_CLOCK) {', 'if (true) {', 'parser'),
    'vendor-lower-clock-wins': mutation(
        'edid.c', 'if (clockKhz > monitor->MaxTmdsClockKhz) {', 'if (clockKhz != 0) {', 'parser'),
    'forum-clock-ignored': mutation(
        'edid.c', '#define __VENDOR_HDMI_FORUM      0xC45DD8U', '#define __VENDOR_HDMI_FORUM      0xD85DC4U',
        'parser'),

    # HDMI video codes.
    'hdmi-code-wrong-mode': mutation(
        'tables.c', '    95U, // 1:', '    94U, // 1:', 'tables'),
    'hdmi-code-zero': mutation(
        'modes.c', 'if (number == 0 || number > EDID_HDMI_VIDEO_CODE_COUNT) {',
        'if (number > EDID_HDMI_VIDEO_CODE_COUNT) {', 'tables'),
    'hdmi-code-above-last': mutation(
        'modes.c', 'if (number == 0 || number > EDID_HDMI_VIDEO_CODE_COUNT) {', 'if (number == 0) {', 'tables'),
    'hdmi-code-gives-video-code': mutation(
        'modes.c', '    timingOut->VideoCode = 0;\n', '', 'tables'),
    'hdmi-flags-past-block': mutation(
        'edid.c', 'if (length <= __VENDOR_HDMI_FLAGS) {', 'if (false) {', 'parser'),
    'hdmi-video-flag-ignored': mutation(
        'edid.c', 'if ((flags & __HDMI_FLAG_VIDEO) == 0) {', 'if (false) {', 'parser'),
    'hdmi-latency-not-skipped': mutation(
        'edid.c', 'if ((flags & __HDMI_FLAG_LATENCY) != 0) {', 'if (false) {', 'parser'),
    'hdmi-interlaced-latency-not-skipped': mutation(
        'edid.c', 'if ((flags & __HDMI_FLAG_LATENCY_INTERLACED) != 0) {', 'if (false) {', 'parser'),
    'hdmi-interlaced-latency-alone': mutation(
        'edid.c', 'if ((flags & __HDMI_FLAG_LATENCY) != 0) {',
        'if ((flags & (__HDMI_FLAG_LATENCY | __HDMI_FLAG_LATENCY_INTERLACED)) != 0) {', 'parser'),
    'hdmi-count-past-block': mutation(
        'edid.c', 'if (offset >= length) {', 'if (false) {', 'parser'),
    'hdmi-codes-past-block': mutation(
        'edid.c', 'count > 0 && offset < length;', 'count > 0;', 'parser'),
    'hdmi-codes-past-count': mutation(
        'edid.c', 'count > 0 && offset < length;', 'offset < length;', 'parser'),
    'hdmi-code-skip-not-counted': mutation(
        'edid.c', '            parser->Monitor->SkippedVideoCodes++;\n', '', 'parser'),
    'hdmi-code-not-merged': mutation(
        'modes.c', '        timing->HdmiVideoCode = duplicate->HdmiVideoCode;', '        ;', 'parser'),
    'hdmi-code-merged-over-shape': mutation(
        'modes.c', 'if (timing->Shape != duplicate->Shape) {', 'if (false) {', 'parser'),
    'hdmi-code-not-set-by-timing': mutation(
        'modes.c', 'if (hdmiCodes && timing->HdmiVideoCode == 0) {', 'if (false) {', 'parser'),
    'hdmi-code-set-without-support': mutation(
        'modes.c', 'if (hdmiCodes && timing->HdmiVideoCode == 0) {', 'if (timing->HdmiVideoCode == 0) {', 'parser'),
    'hdmi-code-set-over-shape': mutation(
        'modes.c', 'timing->Shape == candidate.Shape && ', '', 'parser'),

    # Detailed timings.
    'detailed-zero-size': mutation(
        'edid.c', '#define __DETAILED_MIN_ACTIVE    64U', '#define __DETAILED_MIN_ACTIVE    0U', 'parser'),
    'detailed-zero-hsync': mutation(
        'edid.c', 'timingOut->HSyncWidth == 0 || ', '', 'parser'),
    'detailed-zero-vsync': mutation(
        'edid.c', '|| timingOut->VSyncWidth == 0 ||', '||', 'parser'),
    'detailed-short-h-pause': mutation(
        'edid.c', 'if (timingOut->HFrontPorch + timingOut->HSyncWidth > hBlank ||', 'if (', 'parser'),
    'detailed-short-v-pause': mutation(
        'edid.c', ' ||\n        timingOut->VFrontPorch + timingOut->VSyncWidth > vBlank) {', ') {', 'parser'),
    'detailed-stereo': mutation(
        'edid.c', '(bytes[__DETAILED_FLAGS] & __DETAILED_STEREO) != 0', 'false', 'parser'),
    'detailed-interlace-not-seen': mutation(
        'edid.c', 'if ((bytes[__DETAILED_FLAGS] & __DETAILED_INTERLACED) != 0) {', 'if (false) {', 'parser'),
    'detailed-interlace-half-line': mutation(
        'edid.c', 'timingOut->VBackPorch * 2U + 1U', 'timingOut->VBackPorch * 2U', 'parser'),
    'detailed-front-porch-high-bits': mutation(
        'edid.c', 'bytes[8] | ((bytes[11] & 0xC0U) << 2)', 'bytes[8]', 'parser'),
    'detailed-vsync-high-bits': mutation(
        'edid.c', '| ((bytes[11] & 0x03U) << 4)', '', 'parser'),
    'detailed-polarity-swapped': mutation(
        'edid.c', '#define __DETAILED_VSYNC_HIGH    0x04U\n#define __DETAILED_HSYNC_HIGH    0x02U',
        '#define __DETAILED_VSYNC_HIGH    0x02U\n#define __DETAILED_HSYNC_HIGH    0x04U', 'parser'),
    'detailed-shape-from-pixels-only': mutation(
        'edid.c', 'timingOut->Shape = EdidShapeFromSize(widthMm, heightMm);', '(void)widthMm; (void)heightMm;',
        'parser'),
    'preferred-in-extension': mutation(
        'edid.c', 'preferred = blockIndex == 0 && ', '(void)blockIndex; preferred = ', 'parser'),
    'preferred-every-timing': mutation(
        'edid.c', '        parser->PreferredWanted = false;\n', '', 'parser'),
    'preferred-not-marked': mutation(
        'edid.c', 'preferred = blockIndex == 0 && parser->PreferredWanted;',
        '(void)blockIndex; preferred = false;', 'parser'),
    'preferred-without-the-bit': mutation(
        'edid.c', '(blocks[__BASE_FEATURES] & __FEATURE_PREFERRED) != 0', 'true', 'parser'),
    'preferred-wrong-bit': mutation(
        'edid.c', '#define __FEATURE_PREFERRED     0x02U', '#define __FEATURE_PREFERRED     0x01U', 'parser'),
    'preferred-bit-from-revision-4': mutation(
        'edid.c', 'parser.PreferredWanted = parser.Revision >= 4U || ', 'parser.PreferredWanted = ', 'parser'),
    'name-not-printable': mutation(
        'edid.c', "(text[length] >= ' ' && text[length] <= '~') ? (char)text[length] : '?'",
        '(char)text[length]', 'parser'),
    'name-reads-past-line-feed': mutation(
        'edid.c', "text[length] != '\\n' && ", '', 'parser'),

    # Standard and established timings.
    'standard-shape-of-old-revision': mutation(
        'edid.c', 'parser->Revision < 3U ? width : width * 10U / 16U', 'width * 10U / 16U', 'parser'),
    'standard-unused-entry': mutation(
        'edid.c', ' || bytes[0] == 0x20U)) {', ')) {', 'parser'),
    'standard-unused-by-first-byte': mutation(
        'edid.c', 'if (bytes[0] == bytes[1] && (bytes[0] == 0x00U', 'if ((bytes[0] == 0x00U', 'parser'),
    'standard-1366-not-known': mutation(
        'edid.c', '        width = 1366U;\n', '', 'parser'),
    'standard-rate-computed': mutation(
        'tables.c', 'row->RefreshHz == refreshHz',
        '(row->Timing.PixelClockKhz * 1000U / (uint32_t)((row->Timing.HActive + row->Timing.HFrontPorch + '
        'row->Timing.HSyncWidth + row->Timing.HBackPorch) * (row->Timing.VActive + row->Timing.VFrontPorch + '
        'row->Timing.VSyncWidth + row->Timing.VBackPorch))) == refreshHz', 'tables'),
    'standard-always-reduced': mutation(
        'edid.c', 'if (parser->ReducedBlanking) {', 'if (true) {', 'parser'),
    'standard-never-reduced': mutation(
        'edid.c', 'if (parser->ReducedBlanking) {', 'if (false) {', 'parser'),
    'standard-own-reduced-left-out': mutation(
        'edid.c', 'row = EdidFindMonitorModeBySize(width, height, refreshHz, EdidBlankingReducedOnly);',
        'row = NULL;', 'parser'),
    'reduced-old-digital': mutation(
        'edid.c', 'parser.ReducedBlanking = parser.Revision < 4U && ', 'parser.ReducedBlanking = ', 'parser'),
    'reduced-old-analog': mutation(
        'edid.c', '(blocks[__BASE_INPUT] & __INPUT_DIGITAL) != 0', 'true', 'parser'),
    'reduced-other-formula': mutation(
        'edid.c', 'descriptor[__LIMITS_FORMULA] == __LIMITS_FORMULA_CVT &&\n        ', '', 'parser'),
    'reduced-old-descriptor': mutation(
        'edid.c', '__HasTag(descriptor, __TAG_LIMITS) && parser->Revision >= 4U &&',
        '__HasTag(descriptor, __TAG_LIMITS) &&', 'parser'),
    'standard-doubles-detailed': mutation(
        'edid.c', 'if (EdidModesHasSize(parser->Monitor, width, height, refreshHz)) {', 'if (false) {', 'parser'),
    'standard-size-of-interlaced': mutation(
        'modes.c', '            timing->Scan == EdidScanProgressive &&\n', '', 'parser'),
    'standard-skip-not-counted': mutation(
        'edid.c', '        parser->Monitor->SkippedMonitorModes++;\n', '', 'parser'),
    'established-skip-not-counted': mutation(
        'edid.c', '            monitor->SkippedMonitorModes++;\n', '', 'parser'),
    'established-bit-order': mutation(
        'edid.c', '(0x80U >> (i % 8U))', '(1U << (i % 8U))', 'parser'),
    'established-three-version-as-bits': mutation(
        'edid.c', '#define __ESTABLISHED_THREE_BITS 6U', '#define __ESTABLISHED_THREE_BITS 5U', 'parser'),
    'standard-descriptor-one-short': mutation(
        'edid.c', '#define __DESCRIPTOR_STANDARD_COUNT 6U', '#define __DESCRIPTOR_STANDARD_COUNT 5U', 'parser'),

    # The list.
    'duplicate-kept': mutation(
        'modes.c', '        mode->Preferred = mode->Preferred || preferred;\n        return;',
        '        continue;', 'parser'),
    'duplicate-loses-preferred': mutation(
        'modes.c', 'mode->Preferred = mode->Preferred || preferred;', 'mode->Preferred = preferred;', 'parser'),
    'duplicate-last-code-wins': mutation(
        'modes.c', '    if (timing->VideoCode == 0 && timing->HdmiVideoCode == 0) {\n        timing->Shape',
        '    if (true) {\n        timing->VideoCode = 0;\n        timing->Shape', 'parser'),
    'duplicate-clock-too-strict': mutation(
        'modes.c', '#define __SAME_CLOCK_KHZ 10U', '#define __SAME_CLOCK_KHZ 1U', 'parser'),
    'duplicate-clock-too-loose': mutation(
        'modes.c', '#define __SAME_CLOCK_KHZ 10U', '#define __SAME_CLOCK_KHZ 16U', 'parser'),
    'duplicate-ignores-polarity': mutation(
        'modes.c', '           left->HSyncPositive == right->HSyncPositive &&\n', '', 'parser'),
    'full-list-overrun': mutation(
        'modes.c', 'if (monitor->ModeCount == EDID_MAX_MODES) {', 'if (false) {', 'parser'),
    'video-codes-not-set': mutation(
        'edid.c', '    __ReadModes(&parser);\n    EdidModesSetVideoCodes(monitorOut, monitorOut->HdmiVideoPart);\n',
        '    __ReadModes(&parser);\n', 'parser'),
    'video-part-not-told': mutation(
        'edid.c', '    parser->Monitor->HdmiVideoPart = true;\n', '', 'parser'),
    'video-part-of-every-hdmi-monitor': mutation(
        'edid.c', '        monitor->Signal = EdidSignalHdmi;\n',
        '        monitor->Signal = EdidSignalHdmi;\n        monitor->HdmiVideoPart = true;\n', 'parser'),
    'video-code-above-64-set': mutation(
        'modes.c', '#define __LAST_OLD_VIDEO_CODE 64U', '#define __LAST_OLD_VIDEO_CODE 255U', 'parser'),
    'video-code-shape-ignored': mutation(
        'modes.c', 'if (row->Shape == timing->Shape) {', 'if (true) {', 'parser'),
    'video-code-one-clock': mutation(
        'modes.c', '__SameClock(timing->PixelClockKhz, __OtherClock(tableMode))', 'false', 'parser'),
    'video-code-other-clock-at-50': mutation(
        'modes.c', 'if (__WholeHz(timing->RefreshMillihertz) % 6U != 0) {', 'if (false) {', 'parser'),
    'video-code-480-lines-slower': mutation(
        'modes.c', 'if (timing->VActive == 240U || timing->VActive == 480U) {', 'if (false) {', 'parser'),
    'sort-preferred-ignored': mutation(
        'modes.c', 'if (left->Preferred != right->Preferred) {', 'if (false) {', 'parser'),
    'sort-small-first': mutation(
        'modes.c', 'return leftPixels > rightPixels;', 'return leftPixels < rightPixels;', 'parser'),
    'sort-slow-first': mutation(
        'modes.c', 'return left->Timing.RefreshMillihertz > right->Timing.RefreshMillihertz;',
        'return left->Timing.RefreshMillihertz < right->Timing.RefreshMillihertz;', 'parser'),
    'sort-clock-ignored': mutation(
        'modes.c', 'return left->Timing.PixelClockKhz > right->Timing.PixelClockKhz;', 'return false;', 'parser'),
    'sort-equal-modes-swapped': mutation(
        'modes.c', 'return left->Timing.PixelClockKhz > right->Timing.PixelClockKhz;',
        'return left->Timing.PixelClockKhz >= right->Timing.PixelClockKhz;', 'parser'),
}


def limit(old, new):
    return mutation('common/limits.c', old, new, 'limits', tree='hardware')


MUTATIONS.update({
    # The limits of the chips.
    'limit-interlaced': limit('if (timing->Scan != EdidScanProgressive) {', 'if (false) {'),
    'limit-pixel-repeat': limit('if (timing->PixelRepeat != 1U) {', 'if (false) {'),
    'limit-low-clock': limit('if (timing->PixelClockKhz < __MIN_CLOCK_KHZ) {', 'if (false) {'),
    'limit-high-clock': limit('#define __MAX_CLOCK_KHZ 297000U', '#define __MAX_CLOCK_KHZ 340000U'),
    'limit-lanes-bcm2711': limit('BcmDisplaySoCBcm2711, 297000U', 'BcmDisplaySoCBcm2711, 296999U'),
    'limit-lanes-bcm2712': limit('BcmDisplaySoCBcm2712, 297000U', 'BcmDisplaySoCBcm2712, 296999U'),
    'limit-unknown-chip': limit('    return NULL;\n}\n\nstatic bool\n__InRange(',
                                '    return &g_chipLimits[0];\n}\n\nstatic bool\n__InRange('),
    'limit-monitor-clock': limit('timing->PixelClockKhz > monitorMaxClockKhz', 'false'),
    'limit-monitor-without-clock': limit('monitorMaxClockKhz != 0 && ', ''),
    'limit-odd-bcm2711': limit('297000U, 4096U, 2U', '297000U, 4096U, 1U'),
    'limit-odd-bcm2712': limit('297000U, 3840U, 1U', '297000U, 3840U, 2U'),
    'limit-odd-back-porch': limit(' &&\n           timing->HBackPorch % step == 0', ''),
    'limit-width-bcm2712': limit('297000U, 3840U, 1U', '297000U, 4096U, 1U'),
    'limit-field-zero': limit('return value != 0 && value <= max;', 'return value <= max;'),
    'limit-vsync-field': limit('#define __MAX_V_SYNC_WIDTH  0x1FU', '#define __MAX_V_SYNC_WIDTH  0x3FU'),
    'limit-image-size': limit('__ImageBytes(timing) > BCM_DISPLAY_MAX_IMAGE_BYTES', 'false'),
    'limit-image-stride': limit('(stride + BCM_DISPLAY_STRIDE_ALIGNMENT - 1U) / BCM_DISPLAY_STRIDE_ALIGNMENT',
                                'stride / BCM_DISPLAY_STRIDE_ALIGNMENT'),
    'convert-clock-unit': limit('(uint64_t)timing->PixelClockKhz * 1000ULL', 'timing->PixelClockKhz'),
    'convert-polarity-swapped': limit('timingOut->HSyncPositive = timing->HSyncPositive;',
                                      'timingOut->HSyncPositive = timing->VSyncPositive;'),
    'convert-interlaced': limit('if (timing->Scan != EdidScanProgressive || timing->PixelRepeat != 1U) {',
                                'if (timing->PixelRepeat != 1U) {'),
    'convert-without-code': limit('timing->HdmiVideoCode != 0 ? 0 : timing->VideoCode', '0'),
    'convert-no-hdmi-code': limit('    timingOut->HdmiVideoCode = timing->HdmiVideoCode;\n', ''),
    'convert-no-shape': limit('    timingOut->Shape = __ShapeFromEdid(timing->Shape);\n', ''),
    'convert-shape-swapped': limit('case EdidShape4To3:\n            return BcmDisplayShape4To3;',
                                   'case EdidShape4To3:\n            return BcmDisplayShape16To9;'),
    'convert-wide-shape': limit('case EdidShape256To135:\n            break;',
                                'case EdidShape256To135:\n            return BcmDisplayShape16To9;'),
    'limit-image-16-mib': mutation('include/bcm_display/hardware.h', '(32ULL * 1024ULL * 1024ULL)',
                                   '(16ULL * 1024ULL * 1024ULL)', 'limits', tree='hardware'),
    'convert-both-codes': limit('timing->HdmiVideoCode != 0 ? 0 : timing->VideoCode', 'timing->VideoCode'),
})


def include_flags(trees: dict[str, Path]) -> list[str]:
    return [
        f'-I{ROOT}/testing/include',
        f'-I{ROOT}/librt/libos/include',
        f'-I{ROOT}/modules/graphics/display-common/include',
        f'-I{trees["edid"]}/include',
        f'-I{trees["edid"]}',
        f'-I{trees["hardware"]}/include',
        f'-I{trees["hardware"]}',
        f'-I{HERE}',
    ]


def build_and_run(trees: dict[str, Path], work: Path, clang: str, only=None) -> dict[str, bool]:
    edid = [str(trees['edid'] / name) for name in EDID_SOURCES]
    hardware = [str(trees['hardware'] / name) for name in HARDWARE_SOURCES]
    targets = {
        'tables': edid + [str(HERE / 'tables_test.c')],
        'parser': edid + [str(HERE / 'builder.c'), str(HERE / 'parser_test.c')],
        'limits': edid + hardware + [str(HERE / 'builder.c'), str(HERE / 'limits_test.c')],
    }
    results = {}
    for name, sources in targets.items():
        if only and name not in only:
            continue
        binary = work / f'{name}_test'
        # A mutation can leave a variable or a function without a use.
        extra = ['-Wno-unused', '-Wno-unused-parameter'] if only else []
        build = subprocess.run([clang, *FLAGS, *extra, *include_flags(trees), *sources, '-o', str(binary)],
                               capture_output=True, text=True)
        if build.returncode != 0:
            raise RuntimeError(f'Compile failed for {name}:\n{build.stderr}')
        try:
            run = subprocess.run([str(binary)], capture_output=True, text=True, timeout=60)
        except subprocess.TimeoutExpired:
            print(f'{name}: no end after 60 seconds')
            results[name] = False
            continue
        results[name] = run.returncode == 0
        if only is None:
            print(run.stdout, end='')
            if run.returncode != 0:
                print(run.stderr)
    return results


def aarch64_compile_check(work: Path) -> None:
    valicc = Path(os.environ.get('VALICC', '/usr/local/valicc'))
    clang = valicc / 'bin/clang'
    if not clang.exists():
        print('aarch64 compile check: skipped (VALICC not found)')
        return
    includes = [f'-I{ROOT}/librt/libc/include'] + include_flags(TREES)[1:-1]
    sources = [EDID_DIR / name for name in EDID_SOURCES] + [HARDWARE_DIR / name for name in HARDWARE_SOURCES]
    for source in sources:
        result = subprocess.run(
            [str(clang), '--target=aarch64-unknown-vali', '-std=c11', '-D_MOLLENOS', '-D__VALI__',
             '-Wall', '-Wextra', '-Werror', '-c', *includes, str(source),
             '-o', str(work / f'{source.stem}.obj')], capture_output=True, text=True)
        if result.returncode != 0:
            raise RuntimeError(f'aarch64 compile failed for {source}:\n{result.stderr}')
    print('aarch64 compile check: passed')


def mutation_check(work: Path, clang: str) -> bool:
    survived = 0
    for name, spec in MUTATIONS.items():
        copy = work / f'mut-{name}'
        shutil.copytree(TREES[spec['tree']], copy)
        target = copy / spec['file']
        text = target.read_text()
        count = text.count(spec['old'])
        if count != 1:
            raise RuntimeError(f'Mutation {name}: expected 1 match in {spec["file"]}, found {count}')
        target.write_text(text.replace(spec['old'], spec['new'], 1))

        results = build_and_run({**TREES, spec['tree']: copy}, copy, clang, only=spec['fails'])
        for test in spec['fails']:
            if results[test]:
                print(f'SURVIVED: {name} (test {test} still passed)')
                survived += 1
            else:
                print(f'Mutation rejected: {name}')
        shutil.rmtree(copy)
    if survived != 0:
        print(f'{survived} mutations survived')
        return False
    print(f'All {len(MUTATIONS)} mutations rejected')
    return True


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()

    clang = shutil.which('clang')
    if not clang:
        raise RuntimeError('clang is required')

    with tempfile.TemporaryDirectory(prefix='edid-test-') as tmp:
        work = Path(tmp)
        for name, passed in build_and_run(TREES, work, clang).items():
            print(f'{"PASS" if passed else "FAIL"}: {name}')
            if not passed:
                return 1
        aarch64_compile_check(work)
        if args.mutation_check and not mutation_check(work, clang):
            return 1
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
