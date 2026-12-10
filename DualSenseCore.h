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

// --- Adaptive trigger effects: the six zone-based modes ---
// An 11-byte trigger block is [mode, p0..p9]. The zone modes split the trigger
// travel into 10 zones (0 = rest position, 9 = fully pressed) and, per the public
// DualSense output-report documentation, pack:
//   [1..2] active-zone bitmask, little-endian u16 (bit n = zone n)
//   [3..6] per-zone level minus 1, 3 bits each (zone n at bit 3n), little-endian u32
//   0x21 feedback (resistance), 0x26 vibration with [9] = frequency in Hz,
//   0x25 weapon: [1..2] has only the start and end zone bits, [3] = strength - 1.
//   0x05 is the release ("off") block with all parameters zero.
// Levels and strengths are 1-8; 0 means "no effect" and encodes as off.
// Each encoder range-checks its arguments and returns false, leaving `out`
// untouched, when one is out of range (the caller keeps what it had).
constexpr BYTE TRIG_OFF = 0x05, TRIG_FEEDBACK = 0x21, TRIG_WEAPON = 0x25, TRIG_VIBRATION = 0x26;

static inline void EncodeOff(BYTE out[11]) { memset(out, 0, 11); out[0] = TRIG_OFF; }

// Zone block from 10 levels (0-8). All-zero levels give off.
static inline bool EncodeZones(BYTE out[11], BYTE mode, const BYTE levels[10], int frequency) {
    uint32_t active = 0, packed = 0;
    for (int z = 0; z < 10; ++z) {
        if (levels[z] > 8) return false;
        if (levels[z] == 0) continue;
        active |= 1u << z;
        packed |= uint32_t(levels[z] - 1) << (3 * z);
    }
    if (active == 0) { EncodeOff(out); return true; }
    memset(out, 0, 11);
    out[0] = mode;
    out[1] = BYTE(active & 0xFF); out[2] = BYTE(active >> 8);
    out[3] = BYTE(packed); out[4] = BYTE(packed >> 8); out[5] = BYTE(packed >> 16); out[6] = BYTE(packed >> 24);
    if (mode == TRIG_VIBRATION) out[9] = BYTE(frequency);
    return true;
}

// Feedback: resistance `strength` (0-8) from zone `position` (0-9) to the end.
static inline bool EncodeFeedback(BYTE out[11], int position, int strength) {
    if (position < 0 || position > 9 || strength < 0 || strength > 8) return false;
    BYTE lv[10] = {};
    for (int z = position; z < 10; ++z) lv[z] = BYTE(strength);
    return EncodeZones(out, TRIG_FEEDBACK, lv, 0);
}

// Weapon: resistance between zone `start` (2-7) and `end` (start+1..8) that
// gives way past `end`; strength 0-8.
static inline bool EncodeWeapon(BYTE out[11], int start, int end, int strength) {
    if (start < 2 || start > 7 || end <= start || end > 8 || strength < 0 || strength > 8) return false;
    if (strength == 0) { EncodeOff(out); return true; }
    uint32_t zones = (1u << start) | (1u << end);
    memset(out, 0, 11);
    out[0] = TRIG_WEAPON;
    out[1] = BYTE(zones & 0xFF); out[2] = BYTE(zones >> 8);
    out[3] = BYTE(strength - 1);
    return true;
}

// Vibration: `amplitude` (0-8) at `frequency` Hz (0-255) from zone `position` (0-9) on.
static inline bool EncodeVibration(BYTE out[11], int position, int amplitude, int frequency) {
    if (position < 0 || position > 9 || amplitude < 0 || amplitude > 8 || frequency < 0 || frequency > 255) return false;
    if (amplitude == 0 || frequency == 0) { EncodeOff(out); return true; }
    BYTE lv[10] = {};
    for (int z = position; z < 10; ++z) lv[z] = BYTE(amplitude);
    return EncodeZones(out, TRIG_VIBRATION, lv, frequency);
}

// Multiple-position feedback: a resistance level (0-8) per zone.
static inline bool EncodeMultiFeedback(BYTE out[11], const BYTE strengths[10]) {
    return EncodeZones(out, TRIG_FEEDBACK, strengths, 0);
}

// Round n/d (d > 0) to the nearest integer, halves to even.
static inline int RoundHalfEven(int n, int d) {
    int q = n / d, r = n % d;
    if (r < 0) { r += d; --q; }
    if (2 * r > d || (2 * r == d && (q & 1))) ++q;
    return q;
}

// Slope feedback: resistance ramping linearly from `startStrength` at zone
// `startPos` (0-8) to `endStrength` at zone `endPos` (startPos+1..9), held at
// `endStrength` after it; strengths 1-8. Zones before startPos get none.
static inline bool EncodeSlope(BYTE out[11], int startPos, int endPos, int startStrength, int endStrength) {
    if (startPos < 0 || startPos > 8 || endPos <= startPos || endPos > 9) return false;
    if (startStrength < 1 || startStrength > 8 || endStrength < 1 || endStrength > 8) return false;
    BYTE lv[10] = {};
    int span = endPos - startPos;
    for (int z = startPos; z < 10; ++z) {
        lv[z] = (z <= endPos)
            ? BYTE(RoundHalfEven(startStrength * span + (endStrength - startStrength) * (z - startPos), span))
            : BYTE(endStrength);
    }
    return EncodeZones(out, TRIG_FEEDBACK, lv, 0);
}

// Multiple-position vibration: an amplitude (0-8) per zone at `frequency` Hz.
static inline bool EncodeMultiVibration(BYTE out[11], int frequency, const BYTE amplitudes[10]) {
    if (frequency < 0 || frequency > 255) return false;
    for (int z = 0; z < 10; ++z) if (amplitudes[z] > 8) return false;
    if (frequency == 0) { EncodeOff(out); return true; }
    return EncodeZones(out, TRIG_VIBRATION, amplitudes, frequency);
}

// 0-255 force/travel scales -> encoder scales.
static inline int LevelFromForce(int force) { // 0-255 force byte -> level 0-8 (0 only for 0)
    if (force <= 0) return 0;
    int lv = (force * 8 + 127) / 255;
    return lv < 1 ? 1 : (lv > 8 ? 8 : lv);
}
static inline int ZoneFromPosition(int pos) { // 0-255 travel byte -> zone 0-9
    int z = pos * 10 / 256;
    return z < 0 ? 0 : (z > 9 ? 9 : z);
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
