// DualSenseCore.h - platform-independent parts of DualSenseBridge: output
// report layout and trigger effects. No <windows.h>
// here, so tests/ can build and run these on any host with a C++17 compiler.
#pragma once
#include <cstdint>
#include <cstddef>
#include <cstring>

typedef unsigned char BYTE; // same type as <windows.h>'s BYTE

// --- Output report framing ---
// USB: report 0x02, 48 bytes: [0] = 0x02, [1..47] = the 47-byte common block.
// Bluetooth: report 0x31, 78 bytes, per Linux hid-playstation.c
// (struct dualsense_output_report_bt) and SDL's SDL_hidapi_ps5.c:
//   [0] = 0x31, [1] = seq_tag (sequence number in the upper nibble, tag 0 in
//   the lower), [2] = 0x10 (tag), [3..49] = common block, [50..73] reserved,
//   [74..77] = CRC-32 (little endian) over 0xA2 followed by bytes 0..73.
// Linux increments the sequence on every report (wrapping at 16); SDL sends 0.
// We follow Linux.
constexpr uint32_t DS_MAX_REPORT_LEN = 78; // Bluetooth 0x31 report; USB 0x02 is 48
constexpr uint32_t DS_USB_REPORT_LEN = 48;
constexpr uint32_t DS_BT_REPORT_LEN  = 78;
constexpr BYTE     DS_USB_OUTPUT_ID  = 0x02;
constexpr BYTE     DS_BT_OUTPUT_ID   = 0x31;
constexpr BYTE     DS_BT_OUTPUT_TAG  = 0x10;
constexpr int      DS_BT_CRC_OFFSET  = 74;

static uint32_t ComputeBtCrc32(const BYTE* data, size_t len) {
    uint32_t crc = ~0xEADA2D49u;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int b = 0; b < 8; ++b)
            crc = (crc >> 1) ^ ((crc & 1) ? 0xEDB88320u : 0u);
    }
    return ~crc;
}

static void WriteTriggerEffect(BYTE* dst, BYTE mode, BYTE p0 = 0, BYTE p1 = 0, BYTE p2 = 0, BYTE p3 = 0, BYTE p4 = 0) {
    memset(dst, 0, 11);
    dst[0] = mode;
    dst[1] = p0;
    dst[2] = p1;
    dst[3] = p2;
    dst[4] = p3;
    dst[5] = p4;
}

// Zeroes `report` (DS_MAX_REPORT_LEN bytes), writes the header and returns the
// offset of the common block; *len receives the length to write.
static int FrameOutputReport(BYTE* report, bool bluetooth, BYTE btSeq, uint32_t* len) {
    memset(report, 0, DS_MAX_REPORT_LEN);
    if (bluetooth) {
        report[0] = DS_BT_OUTPUT_ID;
        report[1] = BYTE((btSeq & 0x0F) << 4);
        report[2] = DS_BT_OUTPUT_TAG;
        *len = DS_BT_REPORT_LEN;
        return 3;
    }
    report[0] = DS_USB_OUTPUT_ID;
    *len = DS_USB_REPORT_LEN;
    return 1;
}

// Bluetooth only: CRC-32 of 0xA2 + bytes 0..73 into bytes 74..77.
static void SealOutputReport(BYTE* report, bool bluetooth) {
    if (!bluetooth) return;
    uint32_t crc = ComputeBtCrc32(report, DS_BT_CRC_OFFSET);
    memcpy(&report[DS_BT_CRC_OFFSET], &crc, sizeof(crc));
}

// Legacy report: the original bridge's mapping (USB bytes unchanged).
// `report` must hold DS_MAX_REPORT_LEN bytes; returns the length to write.
// --- Output options (ini) applied on top of a built report ---
// All defaults leave the report exactly as built.
struct OutputOptions {
    bool lightbarOff = false; // [Lightbar] Mode=off: RGB 0,0,0 instead of the rumble colour
};

// `c` is the common block (report + offset); `lightReset` is the builder's
// "everything off" case, which already clears the LED bytes.
static void ApplyOutputOptions(BYTE* c, bool lightReset, const OutputOptions* opt) {
    if (!opt) return;
    if (opt->lightbarOff && !lightReset) {
        c[44] = 0; c[45] = 0; c[46] = 0; // lightbar red/green/blue
    }
}

static uint32_t BuildLegacyReport(BYTE* report, bool bluetooth, BYTE leftMotor, BYTE rightMotor, bool resetAll, BYTE btSeq = 0,
                                  const OutputOptions* opt = nullptr) {
    uint32_t reportLen = 0;
    int offset = FrameOutputReport(report, bluetooth, btSeq, &reportLen);

    report[offset + 0] = 0x0F;
    report[offset + 1] = 0x14;
    report[offset + 2] = rightMotor; // High-freq motor (gunfire / sharp bursts)
    report[offset + 3] = leftMotor;  // Low-freq motor  (burnouts / heavy rumble)

    int maxRumble = (leftMotor > rightMotor) ? leftMotor : rightMotor;

    if (resetAll || maxRumble < 65) {
        WriteTriggerEffect(&report[offset + 10], 0x05);
        WriteTriggerEffect(&report[offset + 21], 0x05);
    } else if (maxRumble >= 150) {
        BYTE force = BYTE(90 + ((maxRumble - 150) * 125) / 105);
        if (rightMotor >= 220) {
            WriteTriggerEffect(&report[offset + 10], 0x02, 0x20, 0x90, force, 0x00, 0x00);
        } else {
            WriteTriggerEffect(&report[offset + 10], 0x06, 0x18, force, 0x16, 0x00, 0x00);
        }

        if (leftMotor >= 145) {
            BYTE brakeForce = BYTE(60 + ((leftMotor - 145) * 105) / 110);
            WriteTriggerEffect(&report[offset + 21], 0x01, 0x22, brakeForce, 0x00, 0x00, 0x00);
        } else {
            WriteTriggerEffect(&report[offset + 21], 0x05);
        }
    } else {
        BYTE medForce = BYTE(35 + ((maxRumble - 65) * 70) / 84);
        WriteTriggerEffect(&report[offset + 10], 0x01, 0x28, medForce, 0x00, 0x00, 0x00);
        WriteTriggerEffect(&report[offset + 21], 0x05);
    }

    if (resetAll) {
        report[offset + 43] = 0x00;
        report[offset + 44] = 0x00;
        report[offset + 45] = 0x00;
        report[offset + 46] = 0x00;
    } else {
        BYTE r = (maxRumble >= 65) ? BYTE(maxRumble) : 0;
        BYTE g = (maxRumble >= 65) ? BYTE(140 - (maxRumble / 2)) : 140;
        BYTE b = (maxRumble >= 65) ? BYTE(255 - (maxRumble / 2)) : 255;
        report[offset + 39] = 0x02;
        report[offset + 41] = 0x02;
        report[offset + 42] = 0x00;
        report[offset + 43] = 0x04;
        report[offset + 44] = r;
        report[offset + 45] = g;
        report[offset + 46] = b;
    }

    ApplyOutputOptions(report + offset, resetAll, opt);
    SealOutputReport(report, bluetooth);
    return reportLen;
}

// --- Throttle for the [Debug] state log: at most `hz` lines per second ---
struct RateGate {
    uint64_t next = 0;
    bool Allow(uint64_t nowMs, int hz) {
        if (hz <= 0 || nowMs < next) return false;
        next = nowMs + uint64_t(1000 / hz);
        return true;
    }
};
