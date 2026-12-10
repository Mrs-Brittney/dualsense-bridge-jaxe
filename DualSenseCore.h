// DualSenseCore.h - platform-independent parts of DualSenseBridge: output
// report layout, trigger effects and the tuned-profile logic. No <windows.h>
// here, so tests/ can build and run these on any host with a C++17 compiler.
//
// The includer must define, before including this header:
//   static void LogMsg(const char* fmt, ...);
//   static bool LogEventAllowed();
#pragma once
#include <cstdint>
#include <cstddef>
#include <cstring>
#include <cstdio>
#include <cwchar>
#include <cmath>
#include <atomic>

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
// DS_MAX_REPORT_LEN is the size of the output buffer, not of a report: the
// largest output length Windows exposes (Bluetooth caps.OutputReportByteLength
// is 547). The reports themselves are DS_USB_REPORT_LEN / DS_BT_REPORT_LEN.
constexpr uint32_t DS_MAX_REPORT_LEN = 547;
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

// Length to hand to WriteFile. USB: the report as built (48), unchanged.
// Bluetooth: Windows expects the device's full output report length
// (caps.OutputReportByteLength, 547), so the 78-byte report is zero-padded
// after the CRC up to min(deviceOutLen, DS_MAX_REPORT_LEN), never below
// reportLen. `report` must hold DS_MAX_REPORT_LEN bytes.
static_assert(DS_MAX_REPORT_LEN >= DS_BT_REPORT_LEN, "buffer holds the BT report");
static uint32_t PadOutputReport(BYTE* report, bool bluetooth, uint32_t reportLen, uint32_t deviceOutLen) {
    if (!bluetooth) return reportLen;
    uint32_t writeLen = deviceOutLen < DS_MAX_REPORT_LEN ? deviceOutLen : DS_MAX_REPORT_LEN;
    if (writeLen < reportLen) writeLen = reportLen;
    memset(report + reportLen, 0, writeLen - reportLen); // FrameOutputReport zeroed it already; keep it so
    return writeLen;
}

// --- Output options (ini) applied on top of a built report ---
// All defaults leave the report exactly as built.

// The game's own effects ([GameHook]); inactive by default.
struct GameOverlay {
    bool active = false;          // false: the report is left exactly as built
    bool rtSet = false, ltSet = false; // the game has set this trigger at least once
    BYTE rt[11] = {}, lt[11] = {}; // what is sent: the rumble level over the adaptive effect
    // The two sources behind rt/lt (see ComposeTriggers): an adaptive effect
    // stays until the game replaces it, a rumble level only while it is > 0.
    bool rtAdaptSet = false, ltAdaptSet = false;
    BYTE rtAdapt[11] = {}, ltAdapt[11] = {};
    bool rtRumOn = false, ltRumOn = false;
    BYTE rtRum[11] = {}, ltRum[11] = {};
    bool lightSet = false;        // the game's own lightbar colour is in effect
    BYTE rgb[3] = {};
    BYTE playerLeds = 0x04;       // player-LED byte sent with the game's colour
};

struct OutputOptions {
    bool lightbarOff = false; // [Lightbar] Mode=off: RGB 0,0,0 instead of the rumble colour
    GameOverlay game;
    bool audioHaptics = false; // [Haptics] stream running: no rumble emulation, motors 0
};

// `c` is the common block (report + offset); `lightReset` is the builder's
// "everything off" case, which already clears the LED bytes.
static void ApplyOutputOptions(BYTE* c, bool lightReset, const OutputOptions* opt) {
    if (!opt) return;
    if (opt->lightbarOff && !lightReset) {
        c[44] = 0; c[45] = 0; c[46] = 0; // lightbar red/green/blue
    }
    if (opt->audioHaptics) {
        // The actuators play the audio stream only while no rumble emulation is
        // requested (valid_flag0 0x01 compatible vibration / 0x02 haptics select).
        c[0] &= BYTE(~0x03u);
        c[2] = 0; c[3] = 0;
    }
    const GameOverlay& g = opt->game;
    if (!g.active) return;
    // The game's trigger blocks replace the rumble-derived ones (valid_flag0
    // bits 0x04 R2 / 0x08 L2 are already set by the builders; OR keeps them).
    if (g.rtSet) { memcpy(c + 10, g.rt, 11); c[0] |= 0x04; }
    if (g.ltSet) { memcpy(c + 21, g.lt, 11); c[0] |= 0x08; }
    if (g.lightSet) {
        c[1] |= 0x04 | 0x10;          // lightbar + player LEDs valid
        c[39] = 0x02; c[41] = 0x02; c[42] = 0x00; // same setup bytes as the legacy colour
        c[43] = g.playerLeds;
        c[44] = g.rgb[0]; c[45] = g.rgb[1]; c[46] = g.rgb[2];
    }
}

// Legacy report: the original bridge's mapping (USB bytes unchanged).
// `report` must hold DS_MAX_REPORT_LEN bytes; returns the length to write.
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

// --- Audio haptics prototype ([Haptics], off by default) ---
// Over USB the DualSense is also a 4-channel 48 kHz audio device: channels
// 1-2 go to the headset/speaker, 3-4 drive the left/right voice-coil
// actuators. Writing low-frequency audio to channels 3-4 is "audio haptics".
// The pad only plays them while output reports leave the rumble-emulation bits
// (valid_flag0 0x01 / 0x02) clear, so while the stream runs the bridge clears
// those bits, renders the game's rumble as actuator audio instead, and keeps
// SDL's rumble packets (which set 0x02) from going out.

// Single-producer / single-consumer ring of float samples; N is a power of two.
template <size_t N>
struct SpscRing {
    static_assert(N >= 2 && (N & (N - 1)) == 0, "N must be a power of two");
    std::atomic<size_t> head{ 0 }; // next write (producer)
    std::atomic<size_t> tail{ 0 }; // next read (consumer)
    float buf[N] = {};
    size_t Size() const { return head.load(std::memory_order_acquire) - tail.load(std::memory_order_acquire); }
    size_t Push(const float* s, size_t n) { // returns how many fitted
        size_t h = head.load(std::memory_order_relaxed), t = tail.load(std::memory_order_acquire);
        size_t room = N - (h - t); if (n > room) n = room;
        for (size_t i = 0; i < n; ++i) buf[(h + i) & (N - 1)] = s[i];
        head.store(h + n, std::memory_order_release);
        return n;
    }
    size_t Pop(float* d, size_t n) { // returns how many were read
        size_t t = tail.load(std::memory_order_relaxed), h = head.load(std::memory_order_acquire);
        size_t have = h - t; if (n > have) n = have;
        for (size_t i = 0; i < n; ++i) d[i] = buf[(t + i) & (N - 1)];
        tail.store(t + n, std::memory_order_release);
        return n;
    }
};

// Second-order low-pass section (RBJ audio-EQ-cookbook formulas).
struct Biquad {
    double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0, z1 = 0, z2 = 0;
    void LowPass(double fs, double fc, double q) {
        const double kPi = 3.14159265358979323846;
        double w0 = 2.0 * kPi * fc / fs, c = std::cos(w0), al = std::sin(w0) / (2.0 * q), a0 = 1.0 + al;
        b0 = (1.0 - c) / 2.0 / a0; b1 = (1.0 - c) / a0; b2 = b0; a1 = -2.0 * c / a0; a2 = (1.0 - al) / a0;
        z1 = z2 = 0;
    }
    double Run(double x) { // transposed direct form II
        double y = b0 * x + z1;
        z1 = b1 * x - a1 * y + z2;
        z2 = b2 * x - a2 * y;
        return y;
    }
};

// 4th-order Butterworth low-pass: two sections with Q 0.5412 and 1.3066.
struct LowPass4 {
    Biquad s1, s2;
    void Set(double fs, double fc) { s1.LowPass(fs, fc, 0.54119610); s2.LowPass(fs, fc, 1.30656296); }
    float Run(float x) { return float(s2.Run(s1.Run(double(x)))); }
};

// Rumble -> actuator audio. Sustained motor levels become two low tones (left
// actuator ~45 Hz for the low-frequency motor, right ~170 Hz for the
// high-frequency one); detected shots and impacts add short decaying bursts to
// both. Amplitudes are smoothed so level changes do not click.
struct HapticSynth {
    struct Burst { double amp = 0, freq = 0, phase = 0, decay = 0; int left = 0; };
    Burst burst[4];
    double phL = 0, phR = 0, ampL = 0, ampR = 0;
    // Events from HapticEventDetector.
    void Shot(double fs)   { Add(0.55, 120.0, 0.060, fs); }
    void Impact(double fs) { Add(0.90, 55.0, 0.160, fs); }
    void Add(double amp, double freq, double seconds, double fs) {
        int k = 0;
        for (int i = 1; i < 4; ++i) if (burst[i].left < burst[k].left) k = i;
        burst[k].amp = amp; burst[k].freq = freq; burst[k].phase = 0;
        burst[k].left = int(seconds * fs);
        burst[k].decay = std::exp(-5.0 / (seconds * fs)); // ~-43 dB at the end
    }
    // Renders `frames` stereo frames (left actuator, right actuator) into `lr`.
    void Render(float* lr, int frames, double fs, int lMot, int rMot, double gain) {
        const double kTwoPi = 6.28318530717958647692;
        double tL = 0.6 * lMot / 255.0, tR = 0.45 * rMot / 255.0, k = 1.0 - std::exp(-1.0 / (0.010 * fs)); // 10 ms smoothing
        for (int i = 0; i < frames; ++i) {
            ampL += (tL - ampL) * k; ampR += (tR - ampR) * k;
            double l = ampL * std::sin(phL), r = ampR * std::sin(phR);
            phL += kTwoPi * 45.0 / fs;  if (phL > kTwoPi) phL -= kTwoPi;
            phR += kTwoPi * 170.0 / fs; if (phR > kTwoPi) phR -= kTwoPi;
            for (Burst& b : burst) {
                if (b.left <= 0) continue;
                double v = b.amp * std::sin(b.phase);
                l += v; r += v;
                b.phase += kTwoPi * b.freq / fs; if (b.phase > kTwoPi) b.phase -= kTwoPi;
                b.amp *= b.decay; --b.left;
            }
            l *= gain; r *= gain;
            lr[2 * i]     = float(l > 1.0 ? 1.0 : (l < -1.0 ? -1.0 : l));
            lr[2 * i + 1] = float(r > 1.0 ? 1.0 : (r < -1.0 ? -1.0 : r));
        }
    }
};

// Shots (rising edges on the high-frequency motor) and impacts (a fast rise of
// the stronger motor) from the rumble levels, sampled every few ms.
struct HapticEventDetector {
    static constexpr int SHOT = 1, IMPACT = 2;
    bool rLow = true;
    int  hist[16] = {}; uint64_t histT[16] = {}; int n = 0;
    uint64_t lastImpact = 0;
    int Feed(uint64_t nowMs, int lMot, int rMot) {
        int ev = 0;
        if (rLow && rMot >= 120) { ev |= SHOT; rLow = false; }
        else if (rMot <= 60) rLow = true;
        int m = lMot > rMot ? lMot : rMot, lo = m;
        for (int i = 0; i < 16 && i < n; ++i) if (nowMs - histT[i] <= 40 && hist[i] < lo) lo = hist[i];
        if (m - lo >= 100 && nowMs - lastImpact >= 150) { ev |= IMPACT; lastImpact = nowMs; }
        hist[n % 16] = m; histT[n % 16] = nowMs; ++n;
        return ev;
    }
};

// Endpoint match: case-insensitive substring of the friendly name (Windows
// names the DualSense "Speakers (DualSense Wireless Controller)" or
// "Wireless Controller").
static inline bool NameContainsNoCase(const wchar_t* name, const wchar_t* part) {
    if (!name || !part || !*part) return false;
    auto low = [](wchar_t c) { return (c >= L'A' && c <= L'Z') ? wchar_t(c - L'A' + L'a') : c; };
    for (const wchar_t* s = name; *s; ++s) {
        const wchar_t *a = s, *b = part;
        while (*a && *b && low(*a) == low(*b)) { ++a; ++b; }
        if (!*b) return true;
    }
    return false;
}

// Interleaves left/right actuator samples into channels 3-4 (index 2, 3) of
// `chans`-channel float frames; the other channels are silent.
static inline void PlaceOnHapticChannels(float* dst, const float* lr, int frames, int chans) {
    for (int i = 0; i < frames; ++i) {
        for (int c = 0; c < chans; ++c) dst[i * chans + c] = 0.0f;
        if (chans >= 4) { dst[i * chans + 2] = lr[2 * i]; dst[i * chans + 3] = lr[2 * i + 1]; }
    }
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

// --- Tuned profile: config, effect types and the engine ---
constexpr int MAX_TRIGGER_FORCE = 215; // hard cap for every force/strength byte

struct TunedConfig {
    int writeIntervalMs     = 16;   // ~60 Hz HID output cap
    int sustainReleaseMs    = 5000; // release triggers if the game sends no rumble update this long (0 = off)
    int honorDuration       = 1;    // treat SDL rumble as 0 after its duration_ms expires
    int impactRiseMin       = 100;  // min jump of max(L,R) ...
    int impactRiseWindowMs  = 40;   // ... within this window to count as an impact
    int impactReleaseMs     = 250;  // impact effect auto-release (150..400)
    int impactLightForce    = 70;   // peak < 150: 0x06 tap strength
    int impactMediumForce   = 140;  // peak 150..219: 0x02 burst force
    int impactHeavyForce    = 200;  // peak >= 220: 0x02 burst force
    int impactJoltForce     = 160;  // peak >= 220: L2 0x01 jolt force
    int impactJoltMs        = 120;  // L2 jolt length (<= impactReleaseMs)
    int gunPulseOn          = 120;  // R motor rising edge threshold
    int gunPulseOff         = 60;   // R motor must fall to this before the next edge
    int gunMinIntervalMs    = 60;
    int gunMaxIntervalMs    = 200;
    int gunMinPulses        = 3;    // edges in a row with valid intervals
    int gunAmplitude        = 32;   // 0x06 strength (low)
    int gunFreqMultiplier   = 2;    // 0x06 frequency = fire rate (Hz) * this
    int gunFreqMin          = 8;
    int gunFreqMax          = 40;
    int aimEnable           = 1;
    int aimEngageDepth      = 10;   // L2 input value (0-255) that counts as "held"
    int aimStart            = 72;   // 0x01 p0; ~30% travel (input 0-255 maps to p0 ~30-172)
    int aimForce            = 40;
    int aimReleaseMs        = 80;
    int driveLowFreqMin     = 40;   // sustained L motor => driving
    int driveSustainMs      = 600;
    int driveHoldMs         = 2000;
    int throttleDepth       = 40;   // R2 held + some L rumble => driving
    int throttleLowFreqMin  = 20;
    int throttleSustainMs   = 1000;
    int burnoutLowFreqMin   = 145;  // same L threshold as the legacy L2 brake effect
    int burnoutSustainMs    = 300;  // sustained => pure legacy mapping (burnouts as today)
    int sonyModes           = 0;    // 1: tuned effects use the 0x21/0x25/0x26 zone encoder
    int notch               = 0;    // 1: R2 throttle notch while driving
    int notchZone           = 7;    // zone 0-9 of the bump (7 = ~70% of travel)
    int notchStrength       = 2;    // bump level 1-8
};
static TunedConfig g_tc;

static int ClampInt(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }
static BYTE CapForce(int v) { return BYTE(ClampInt(v, 0, MAX_TRIGGER_FORCE)); }

struct TunedFx {
    BYTE mode = 0x05, p0 = 0, p1 = 0, p2 = 0;
    bool raw = false;   // true: `b` holds a full encoded 11-byte block (Sony modes)
    BYTE b[11] = {};
    bool operator==(const TunedFx& o) const {
        if (raw != o.raw) return false;
        if (raw) return memcmp(b, o.b, 11) == 0;
        return mode == o.mode && p0 == o.p0 && p1 == o.p1 && p2 == o.p2;
    }
};

struct TunedOut {
    BYTE lMot = 0, rMot = 0;
    TunedFx rt, lt; // R2 (report offset+10), L2 (offset+21)
    bool lightReset = true;
    bool operator==(const TunedOut& o) const {
        return lMot == o.lMot && rMot == o.rMot && rt == o.rt && lt == o.lt && lightReset == o.lightReset;
    }
};

static TunedFx Fx(BYTE mode, BYTE p0 = 0, BYTE p1 = 0, BYTE p2 = 0) { TunedFx f; f.mode = mode; f.p0 = p0; f.p1 = p1; f.p2 = p2; return f; }

// Same mapping as SendDualSenseOutputLocked (legacy), used as the tuned fallback.
static void LegacyTriggerFx(BYTE leftMotor, BYTE rightMotor, TunedFx& rt, TunedFx& lt) {
    int maxRumble = (leftMotor > rightMotor) ? leftMotor : rightMotor;
    rt = Fx(0x05);
    lt = Fx(0x05);
    if (maxRumble < 65) return;
    if (maxRumble >= 150) {
        BYTE force = BYTE(90 + ((maxRumble - 150) * 125) / 105);
        rt = (rightMotor >= 220) ? Fx(0x02, 0x20, 0x90, force) : Fx(0x06, 0x18, force, 0x16);
        if (leftMotor >= 145) {
            lt = Fx(0x01, 0x22, BYTE(60 + ((leftMotor - 145) * 105) / 110));
        }
    } else {
        rt = Fx(0x01, 0x28, BYTE(35 + ((maxRumble - 65) * 70) / 84));
    }
}

// An encoded block as a TunedFx; falls back to `fallback` if encoding failed.
static TunedFx RawFx(bool ok, const BYTE blk[11], const TunedFx& fallback) {
    if (!ok) return fallback;
    TunedFx f; f.raw = true; memcpy(f.b, blk, 11); f.mode = blk[0];
    return f;
}

// Applies the 215 cap to the force/strength byte of each mode (raw blocks are
// already limited by their 1-8 levels).
static TunedFx CapFx(TunedFx f) {
    if (f.raw) return f;
    if (f.mode == 0x01 || f.mode == 0x06) f.p1 = CapForce(f.p1);
    else if (f.mode == 0x02) f.p2 = CapForce(f.p2);
    return f;
}

// Report layout identical to BuildLegacyReport; only the trigger blocks differ.
static uint32_t BuildTunedReport(BYTE* report, bool bluetooth, const TunedOut& o, BYTE btSeq = 0,
                                 const OutputOptions* opt = nullptr) {
    uint32_t reportLen = 0;
    int offset = FrameOutputReport(report, bluetooth, btSeq, &reportLen);

    report[offset + 0] = 0x0F;
    report[offset + 1] = 0x14;
    report[offset + 2] = o.rMot;
    report[offset + 3] = o.lMot;

    TunedFx rt = CapFx(o.rt), lt = CapFx(o.lt);
    if (rt.raw) memcpy(&report[offset + 10], rt.b, 11);
    else WriteTriggerEffect(&report[offset + 10], rt.mode, rt.p0, rt.p1, rt.p2);
    if (lt.raw) memcpy(&report[offset + 21], lt.b, 11);
    else WriteTriggerEffect(&report[offset + 21], lt.mode, lt.p0, lt.p1, lt.p2);

    if (!o.lightReset) {
        int maxRumble = (o.lMot > o.rMot) ? o.lMot : o.rMot;
        report[offset + 39] = 0x02;
        report[offset + 41] = 0x02;
        report[offset + 42] = 0x00;
        report[offset + 43] = 0x04;
        report[offset + 44] = (maxRumble >= 65) ? BYTE(maxRumble) : 0;
        report[offset + 45] = (maxRumble >= 65) ? BYTE(140 - (maxRumble / 2)) : 140;
        report[offset + 46] = (maxRumble >= 65) ? BYTE(255 - (maxRumble / 2)) : 255;
    }

    ApplyOutputOptions(report + offset, o.lightReset, opt);
    SealOutputReport(report, bluetooth);
    return reportLen;
}

struct TunedEngine {
    // max(L,R) history for impact rise detection (2 ms ticks, ~250 ms deep)
    static constexpr int HIST = 128;
    uint64_t histT[HIST]{};
    BYTE     histV[HIST]{};
    int      histHead = 0, histCount = 0;

    bool     impactActive = false;
    uint64_t impactStart = 0;
    int      impactPeak = 0;

    bool     rHigh = false;
    uint64_t lastEdge = 0;
    int      runEdges = 0;          // consecutive edges with valid spacing
    int      intervals[8]{};
    int      intervalCount = 0, intervalHead = 0;
    bool     gunActive = false;
    int      gunIntervalMs = 0;

    bool     lowOn = false;  uint64_t lowStart = 0;
    bool     thrOn = false;  uint64_t thrStart = 0;
    bool     burnOn = false; uint64_t burnStart = 0;
    bool     driveSeen = false; uint64_t lastDrive = 0;

    bool     aimActive = false; uint64_t aimBelowSince = 0;
    bool     notchActive = false;

    int AvgInterval() const {
        if (intervalCount == 0) return 0;
        int sum = 0;
        for (int i = 0; i < intervalCount; ++i) sum += intervals[i];
        return sum / intervalCount;
    }

    void OnREdge(uint64_t now) {
        const TunedConfig& c = g_tc;
        if (runEdges > 0) {
            uint64_t gap = now - lastEdge;
            if (gap >= uint64_t(c.gunMinIntervalMs) && gap <= uint64_t(c.gunMaxIntervalMs)) {
                intervals[intervalHead] = int(gap);
                intervalHead = (intervalHead + 1) % 8;
                if (intervalCount < 8) ++intervalCount;
                ++runEdges;
            } else {
                runEdges = 1; intervalCount = 0; intervalHead = 0;
            }
        } else {
            runEdges = 1; intervalCount = 0; intervalHead = 0;
        }
        lastEdge = now;
        if (runEdges >= c.gunMinPulses) {
            if (!gunActive && LogEventAllowed()) {
                LogMsg("Tuned: gunfire detected, interval=%dms", AvgInterval());
            }
            gunActive = true;
            gunIntervalMs = AvgInterval();
        }
    }

    TunedOut Step(uint64_t now, BYTE l, BYTE r, BYTE l2, BYTE r2, uint64_t rumbleTick, uint32_t durationMs) {
        const TunedConfig& c = g_tc;

        // SDL rumble carries a duration; the bridge ignored it before. Honor it here.
        if (c.honorDuration && durationMs > 0 && rumbleTick != 0 && now - rumbleTick > durationMs) { l = 0; r = 0; }
        int m = (l > r) ? l : r;

        // Impact rise: compare against the minimum within the rise window.
        int minRecent = m;
        for (int i = 0; i < histCount; ++i) {
            int idx = (histHead - 1 - i + HIST) % HIST;
            if (now - histT[idx] > uint64_t(c.impactRiseWindowMs)) break;
            if (histV[idx] < minRecent) minRecent = histV[idx];
        }
        histT[histHead] = now; histV[histHead] = BYTE(m);
        histHead = (histHead + 1) % HIST;
        if (histCount < HIST) ++histCount;

        // Driving / burnout detection.
        if (l >= c.driveLowFreqMin) { if (!lowOn) { lowOn = true; lowStart = now; } }
        else lowOn = false;
        if (r2 >= c.throttleDepth && l >= c.throttleLowFreqMin) { if (!thrOn) { thrOn = true; thrStart = now; } }
        else thrOn = false;
        if (l >= c.burnoutLowFreqMin) { if (!burnOn) { burnOn = true; burnStart = now; } }
        else burnOn = false;
        if ((lowOn && now - lowStart >= uint64_t(c.driveSustainMs)) ||
            (thrOn && now - thrStart >= uint64_t(c.throttleSustainMs))) {
            driveSeen = true; lastDrive = now;
        }
        bool driving = driveSeen && now - lastDrive <= uint64_t(c.driveHoldMs);
        bool burnout = burnOn && now - burnStart >= uint64_t(c.burnoutSustainMs);

        // Gunfire: rising edges on the high-frequency (R) motor, with hysteresis.
        if (!rHigh && r >= c.gunPulseOn) { rHigh = true; OnREdge(now); }
        else if (rHigh && r <= c.gunPulseOff) rHigh = false;
        if (gunActive) {
            int hold = ClampInt(gunIntervalMs * 3 / 2, 150, 300);
            if (now - lastEdge > uint64_t(hold)) gunActive = false;
        }

        // Impact: fast rise, not part of a detected gunfire run.
        if (!impactActive && !gunActive && !burnout && m - minRecent >= c.impactRiseMin) {
            impactActive = true; impactStart = now; impactPeak = m;
        }
        if (impactActive) {
            if (gunActive || burnout) impactActive = false;
            else {
                if (m > impactPeak) impactPeak = m;
                if (now - impactStart >= uint64_t(c.impactReleaseMs)) {
                    impactActive = false;
                    if (LogEventAllowed()) LogMsg("Tuned: impact peak=%d", impactPeak);
                }
            }
        }

        // Fallback: legacy mapping of the current rumble.
        TunedOut o;
        o.lMot = l; o.rMot = r;
        o.lightReset = (l == 0 && r == 0);
        LegacyTriggerFx(l, r, o.rt, o.lt);

        // Burnouts: exactly the legacy mapping (no watchdog, no tuned overrides).
        if (burnout) return o;

        // Safety: don't let rumble-driven resistance stick if the game stops updating.
        if (c.sustainReleaseMs > 0 && now - rumbleTick > uint64_t(c.sustainReleaseMs)) {
            o.rt = Fx(0x05); o.lt = Fx(0x05);
        }

        BYTE blk[11];
        if (gunActive && gunIntervalMs > 0) {
            int hz = ClampInt((1000 / gunIntervalMs) * c.gunFreqMultiplier, c.gunFreqMin, c.gunFreqMax);
            o.rt = Fx(0x06, BYTE(hz), CapForce(c.gunAmplitude), 0x16);
            if (c.sonyModes) o.rt = RawFx(EncodeVibration(blk, 2, LevelFromForce(CapForce(c.gunAmplitude)), hz), blk, o.rt);
        } else if (impactActive) {
            if (impactPeak < 150) {
                o.rt = Fx(0x06, 0x18, CapForce(c.impactLightForce), 0x16);
                if (c.sonyModes) o.rt = RawFx(EncodeVibration(blk, 2, LevelFromForce(CapForce(c.impactLightForce)), 0x18), blk, o.rt);
            } else if (impactPeak < 220) {
                o.rt = Fx(0x02, 0x20, 0x90, CapForce(c.impactMediumForce));
                if (c.sonyModes) o.rt = RawFx(EncodeWeapon(blk, 2, 6, LevelFromForce(CapForce(c.impactMediumForce))), blk, o.rt);
            } else {
                o.rt = Fx(0x02, 0x20, 0x90, CapForce(c.impactHeavyForce));
                if (c.sonyModes) o.rt = RawFx(EncodeWeapon(blk, 2, 6, LevelFromForce(CapForce(c.impactHeavyForce))), blk, o.rt);
                if (now - impactStart < uint64_t(c.impactJoltMs)) {
                    o.lt = Fx(0x01, 0x22, CapForce(c.impactJoltForce));
                    if (c.sonyModes) o.lt = RawFx(EncodeFeedback(blk, ZoneFromPosition(0x22), LevelFromForce(CapForce(c.impactJoltForce))), blk, o.lt);
                }
            }
        }

        // Aim: light L2 resistance on foot while L2 is held.
        bool aimHeld = c.aimEnable && !driving && l2 >= c.aimEngageDepth;
        if (aimHeld) { aimActive = true; aimBelowSince = 0; }
        else if (aimActive) {
            if (driving || !c.aimEnable) aimActive = false;
            else {
                if (aimBelowSince == 0) aimBelowSince = now;
                if (now - aimBelowSince >= uint64_t(c.aimReleaseMs)) aimActive = false;
            }
        }
        // Throttle notch: while driving, R2 gets one resistance bump at NotchZone
        // (~70% travel) instead of the rumble-mapped R2 effect. Gunfire, impacts
        // and burnouts (returned above) keep priority, and so do the game's own
        // R2 effects ([GameHook]), which replace this block in the report.
        if (c.notch && driving && !gunActive && !impactActive) {
            BYTE lv[10] = {};
            lv[ClampInt(c.notchZone, 0, 9)] = BYTE(ClampInt(c.notchStrength, 1, 8));
            o.rt = RawFx(EncodeMultiFeedback(blk, lv), blk, o.rt);
            notchActive = true;
        } else {
            notchActive = false;
        }

        if (aimActive && o.lt.mode == 0x05) {
            o.lt = Fx(0x01, BYTE(c.aimStart), CapForce(c.aimForce));
            if (c.sonyModes) o.lt = RawFx(EncodeFeedback(blk, ZoneFromPosition(c.aimStart), LevelFromForce(CapForce(c.aimForce))), blk, o.lt);
        }
        return o;
    }
};

// --- The game's effect objects -> report blocks ([GameHook]) ---
// The title hands a list `{ object pointer array, u32 count }` to one pad
// "apply" method per frame. Every object starts with a vtable whose entry 1
// returns the effect kind (i32), has a u32 at +8 and parameters from +0x10.
// What the +8 word and the parameters mean is not settled; two readings exist
// and [GameHook] Layout picks one (LogEffects=1 dumps the raw objects so the
// PC run can decide, see README):
//
//  Layout=bytes  +8 = target (2 = L2, 3 = R2, 4 = lightbar); parameters are
//      bytes in the public PS5 trigger-effect parameter order. Trigger kinds:
//      2 off, 3 feedback (position, strength), 4 weapon (start, end,
//      strength), 5 vibration (position, amplitude, frequency), 7 multi-
//      position feedback (10 strengths), 8 slope (start, end, start strength,
//      end strength), 9 multi-position vibration (frequency, 10 amplitudes).
//      Lightbar kinds: 1 set colour (r, g, b), 2 reset.
//  Layout=floats +8 = side (0 = L2, anything else = R2); parameters are three
//      f32 (start, end-or-frequency, strength) on a 0..1 travel/strength
//      scale. Kinds: 2 off, 0 = trigger rumble level (f32 0..1), 10 = the same
//      as a byte (0..255), 3 slope, 4 / 68 vibration, 6 / 59 weapon, any other
//      known kind (1, 7, 8, 9, 11, 79) resistance. No lightbar in this layout.
// Every value goes through our own range-checked encoder; anything out of
// range is refused and the previous effect kept.
constexpr uint32_t GFX_TARGET_L2 = 2, GFX_TARGET_R2 = 3, GFX_TARGET_LIGHT = 4;
constexpr int GFX_LAYOUT_BYTES = 0, GFX_LAYOUT_FLOATS = 1, GFX_LAYOUT_AUTO = 2;

// Rebuilds rt/lt from the two sources: a live rumble level wins, else the
// adaptive effect, else (a rumble level just ended) trigger off so the pad
// stops vibrating. Untouched triggers stay unset.
static inline void ComposeTriggers(GameOverlay& ov) {
    if (ov.rtRumOn)           { memcpy(ov.rt, ov.rtRum, 11);     ov.rtSet = true; }
    else if (ov.rtAdaptSet)   { memcpy(ov.rt, ov.rtAdapt, 11);   ov.rtSet = true; }
    else if (ov.rtSet)        { EncodeOff(ov.rt); }
    if (ov.ltRumOn)           { memcpy(ov.lt, ov.ltRum, 11);     ov.ltSet = true; }
    else if (ov.ltAdaptSet)   { memcpy(ov.lt, ov.ltAdapt, 11);   ov.ltSet = true; }
    else if (ov.ltSet)        { EncodeOff(ov.lt); }
}
static inline void SetAdaptive(GameOverlay& ov, bool right, const BYTE blk[11]) {
    if (right) { memcpy(ov.rtAdapt, blk, 11); ov.rtAdaptSet = true; }
    else       { memcpy(ov.ltAdapt, blk, 11); ov.ltAdaptSet = true; }
    ComposeTriggers(ov);
}
static inline void SetRumble(GameOverlay& ov, bool right, const BYTE* blk) { // blk null = level 0
    bool& on = right ? ov.rtRumOn : ov.ltRumOn;
    if (blk) memcpy(right ? ov.rtRum : ov.ltRum, blk, 11);
    on = blk != nullptr;
    ComposeTriggers(ov);
}

struct GameEffect {
    uint32_t target = 0; // the u32 at +8
    int      kind = 0;   // vtable entry 1
    BYTE     v[16] = {}; // bytes from +0x10
};

enum GameEffectResult { GFX_IGNORED = 0, GFX_TRIGGER = 1, GFX_LIGHT = 2, GFX_REFUSED = -1, GFX_UNKNOWN = -2, GFX_NOT_PARAMS = -3 };

// Field data (GTA6 1.0.2.1 under jaxe): bytes 4-7 of an object's parameters
// can be stale stack padding (0x00007Fxx / 0x000000B1: the high half of an
// address). A float *level* (kind 0) only uses bytes 0-3 so it is unaffected;
// the multi-float kinds of Layout=floats use all three floats, and for those
// such a value is not a parameter.
static inline bool ParamsLookLikePointers(const BYTE* v) {
    uint32_t hi; memcpy(&hi, v + 4, 4);
    return hi >= 0x7000u && hi <= 0x7FFFu;
}

// Layout=bytes: one trigger effect into `out`. False (out untouched) for an
// unknown kind or a parameter the encoder refuses.
static inline bool EncodeGameTrigger(BYTE out[11], int kind, const BYTE* v) {
    switch (kind) {
    case 2: EncodeOff(out); return true;
    case 3: return EncodeFeedback(out, v[0], v[1]);
    case 4: return EncodeWeapon(out, v[0], v[1], v[2]);
    case 5: return EncodeVibration(out, v[0], v[1], v[2]);
    case 7: return EncodeMultiFeedback(out, v);
    case 8: return EncodeSlope(out, v[0], v[1], v[2], v[3]);
    case 9: return EncodeMultiVibration(out, v[0], v + 1);
    default: return false;
    }
}

static inline bool KnownTriggerKind(int k) { return k == 2 || k == 3 || k == 4 || k == 5 || k == 7 || k == 8 || k == 9; }

// Layout=floats helpers: 0..1 travel -> zone 0-9, 0..1 strength -> level 0-8.
static inline bool Unit(float f) { return f == f && f >= -0.001f && f <= 1.001f; } // finite, in 0..1
static inline int ZoneFrom01(float f) { int z = int(f * 10.0f); return z < 0 ? 0 : (z > 9 ? 9 : z); }
static inline int LevelFrom01(float f) { int l = int(f * 8.0f + 0.5f); return l < 0 ? 0 : (l > 8 ? 8 : l); }

static inline bool KnownFloatKind(int k) {
    switch (k) { case 0: case 1: case 2: case 3: case 4: case 6: case 7: case 8: case 9: case 10: case 11: case 59: case 68: case 79: return true; }
    return false;
}

// A rumble level below this is treated as 0 (the title sends 1/256-step noise
// of 0.004-0.07 between its real 0.3-1.0 pulses; one trigger-vibration step
// of that would be a constant faint buzz).
constexpr float RUMBLE_MIN_LEVEL = 0.10f;

// Layout=floats: one trigger effect into `out`. Returns 1 = encoded, 0 = no
// effect to apply (a rumble level that is zero or below RUMBLE_MIN_LEVEL), -1 = refused (out untouched).
static inline int EncodeFloatTrigger(BYTE out[11], int kind, const BYTE* v) {
    float f[3]; memcpy(f, v, sizeof(f));
    if (kind == 2) { EncodeOff(out); return 1; }
    if (kind == 0 || kind == 10) {
        float level = (kind == 10) ? float(v[0]) / 255.0f : f[0];
        if (!Unit(level)) return -1;
        if (level < RUMBLE_MIN_LEVEL) return 0; // field data: 0.004-0.07 jitter between real pulses
        int amp = LevelFrom01(level); if (amp < 1) amp = 1;
        return EncodeVibration(out, 0, amp, 30 + int(level * 40.0f + 0.5f)) ? 1 : -1;
    }
    if (!Unit(f[0]) || !Unit(f[2]) || !(f[1] == f[1]) || f[1] < 0.0f || f[1] > 255.0f) return -1;
    int start = ZoneFrom01(f[0]), level = LevelFrom01(f[2]);
    float endF = (f[1] > 0.0f && f[1] <= 1.001f) ? f[1] : 1.0f;
    int end = ZoneFrom01(endF);
    if (level == 0) { EncodeOff(out); return 1; }
    switch (kind) {
    case 3: { // slope: none before start, ramp 1 -> level up to end
        if (start > 8) start = 8;
        if (end <= start) end = start + 1;
        return EncodeSlope(out, start, end, 1, level) ? 1 : -1;
    }
    case 4: case 68: { // vibration; a frequency rides in the second value when > 1
        int freq = (f[1] > 1.0f) ? int(f[1] + 0.5f) : 40;
        return EncodeVibration(out, start, level, freq) ? 1 : -1;
    }
    case 6: case 59: { // weapon: start 2-7, end start+1..8
        start = start < 2 ? 2 : (start > 7 ? 7 : start);
        end = end <= start ? start + 1 : (end > 8 ? 8 : end);
        return EncodeWeapon(out, start, end, level) ? 1 : -1;
    }
    default:
        if (!KnownFloatKind(kind)) return -1;
        return EncodeFeedback(out, start, level) ? 1 : -1;
    }
}

// Folds one effect into the overlay. `triggers` / `light` gate the two features.
static inline int ApplyGameEffect(GameOverlay& ov, const GameEffect& e, int layout, bool triggers, bool light) {
    // Trigger-rumble levels (kind 0 = float at +0x10, kind 10 = byte) travel on
    // sides 0 (left) / 1 (right) in the auto and floats layouts. Level 0 ends it.
    if (layout != GFX_LAYOUT_BYTES && (e.kind == 0 || e.kind == 10)) {
        if (!triggers) return GFX_IGNORED;
        if (e.target > 1) return GFX_UNKNOWN;
        bool right = e.target != 0;
        BYTE blk[11];
        int r = EncodeFloatTrigger(blk, e.kind, e.v);
        if (r < 0) return GFX_REFUSED;
        bool wasOn = right ? ov.rtRumOn : ov.ltRumOn;
        if (r == 0) { SetRumble(ov, right, nullptr); return wasOn ? GFX_TRIGGER : GFX_IGNORED; }
        SetRumble(ov, right, blk);
        return GFX_TRIGGER;
    }
    if (layout == GFX_LAYOUT_FLOATS) {
        if (!triggers) return GFX_IGNORED;
        if (!KnownFloatKind(e.kind)) return GFX_UNKNOWN;
        if (ParamsLookLikePointers(e.v)) return GFX_NOT_PARAMS;
        BYTE blk[11];
        int r = EncodeFloatTrigger(blk, e.kind, e.v);
        if (r < 0) return GFX_REFUSED;
        if (r == 0) return GFX_IGNORED;
        SetAdaptive(ov, e.target != 0, blk);
        return GFX_TRIGGER;
    }
    // Adaptive-trigger classes (kinds 2, 3, 4, 7, ...): byte parameters, side 2 / 3.
    if (e.target == GFX_TARGET_L2 || e.target == GFX_TARGET_R2) {
        if (!triggers) return GFX_IGNORED;
        if (!KnownTriggerKind(e.kind)) return GFX_UNKNOWN;
        BYTE blk[11];
        if (!EncodeGameTrigger(blk, e.kind, e.v)) return GFX_REFUSED; // keep the previous effect
        SetAdaptive(ov, e.target == GFX_TARGET_R2, blk);
        return GFX_TRIGGER;
    }
    if (e.target == GFX_TARGET_LIGHT) {
        if (!light) return GFX_IGNORED;
        if (e.kind == 1) { ov.rgb[0] = e.v[0]; ov.rgb[1] = e.v[1]; ov.rgb[2] = e.v[2]; ov.lightSet = true; return GFX_LIGHT; }
        if (e.kind == 2) { ov.lightSet = false; return GFX_LIGHT; } // back to the bridge's own colour
        return GFX_UNKNOWN;
    }
    return GFX_UNKNOWN;
}

// SDL_SendGamepadEffect payload for a PS5 pad (SDL's DS5EffectsState_t, i.e.
// the output report's common block without the report id): picks out the
// trigger blocks and the lightbar colour the caller enabled. Returns a bit mask
// of what it found (1 = R2, 2 = L2, 4 = lightbar).
static inline int ApplySdlPs5Effect(GameOverlay& ov, const BYTE* d, size_t n, bool triggers, bool light) {
    if (!d || n < 47) return 0;
    int got = 0;
    if (triggers && (d[0] & 0x04)) { SetAdaptive(ov, true, d + 10); got |= 1; }
    if (triggers && (d[0] & 0x08)) { SetAdaptive(ov, false, d + 21); got |= 2; }
    if (light && (d[1] & 0x04)) { ov.rgb[0] = d[44]; ov.rgb[1] = d[45]; ov.rgb[2] = d[46]; ov.lightSet = true; got |= 4; }
    return got;
}

// --- Byte signatures ("48 8B 05 ?? ?? ?? ??"): parse and search ---
// Returns the number of pattern bytes (0 = empty or malformed); `pat` gets
// 0-255 or -1 for a wildcard (`?` or `??`).
static inline int ParsePattern(const char* s, int16_t* pat, int maxLen) {
    int n = 0;
    auto hex = [](char ch) -> int {
        if (ch >= '0' && ch <= '9') return ch - '0';
        if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
        if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
        return -1;
    };
    while (s && *s) {
        if (*s == ' ' || *s == '\t' || *s == ',') { ++s; continue; }
        if (n >= maxLen) return 0;
        if (*s == '?') { pat[n++] = -1; ++s; if (*s == '?') ++s; continue; }
        int hi = hex(s[0]), lo = hex(s[1]);
        if (hi < 0 || lo < 0) return 0;
        pat[n++] = int16_t(hi * 16 + lo);
        s += 2;
    }
    return n;
}

// Counts matches of `pat` in data[0..n); the first up to `maxOut` offsets go to `out`.
static inline int FindPattern(const BYTE* data, size_t n, const int16_t* pat, int patLen, size_t* out, int maxOut) {
    if (patLen <= 0 || size_t(patLen) > n) return 0;
    int count = 0;
    for (size_t i = 0; i + size_t(patLen) <= n; ++i) {
        int k = 0;
        while (k < patLen && (pat[k] < 0 || data[i + k] == BYTE(pat[k]))) ++k;
        if (k == patLen) { if (count < maxOut) out[count] = i; ++count; }
    }
    return count;
}

// --- In-memory PE32+ headers ---
struct PeView {
    uint32_t sizeOfImage = 0;
    int      nsec = 0;
    bool     dll = false; // IMAGE_FILE_DLL
    struct Sec { uint32_t va = 0, vsize = 0, ch = 0; char name[9] = {}; } sec[48];
    bool Exec(uint64_t rva, uint64_t len = 1) const {
        for (int i = 0; i < nsec; ++i)
            if ((sec[i].ch & 0x20000000u) && rva >= sec[i].va && rva + len <= uint64_t(sec[i].va) + sec[i].vsize) return true;
        return false;
    }
    bool Data(uint64_t rva, uint64_t len = 1) const { // inside a non-executable section
        for (int i = 0; i < nsec; ++i)
            if (!(sec[i].ch & 0x20000000u) && rva >= sec[i].va && rva + len <= uint64_t(sec[i].va) + sec[i].vsize) return true;
        return false;
    }
};

// Parses the headers of a mapped x64 image from its first `avail` bytes.
static inline bool ParsePe64(const BYTE* h, size_t avail, PeView* pe) {
    if (avail < 0x40 || h[0] != 'M' || h[1] != 'Z') return false;
    uint32_t lfanew; memcpy(&lfanew, h + 0x3C, 4);
    if (lfanew < 0x40 || size_t(lfanew) + 24 + 112 > avail) return false;
    const BYTE* nt = h + lfanew;
    if (nt[0] != 'P' || nt[1] != 'E' || nt[2] || nt[3]) return false;
    uint16_t machine, nsec, optSize, magic;
    memcpy(&machine, nt + 4, 2); memcpy(&nsec, nt + 6, 2); memcpy(&optSize, nt + 20, 2);
    memcpy(&magic, nt + 24, 2);
    { uint16_t chr; memcpy(&chr, nt + 22, 2); pe->dll = (chr & 0x2000) != 0; }
    if (machine != 0x8664 || magic != 0x20B || optSize < 112) return false;
    memcpy(&pe->sizeOfImage, nt + 24 + 56, 4);
    size_t secOff = size_t(lfanew) + 24 + optSize;
    if (nsec > 48 || secOff + size_t(nsec) * 40 > avail) return false;
    pe->nsec = nsec;
    for (int i = 0; i < nsec; ++i) {
        const BYTE* s = h + secOff + size_t(i) * 40;
        memcpy(pe->sec[i].name, s, 8); pe->sec[i].name[8] = 0;
        memcpy(&pe->sec[i].vsize, s + 8, 4); memcpy(&pe->sec[i].va, s + 12, 4); memcpy(&pe->sec[i].ch, s + 36, 4);
    }
    return pe->sizeOfImage != 0;
}

// --- Title module selection ([GameHook] Module / ImageSize) ---
// jaxe maps the title with LoadLibraryExW, so it is an ordinary loader module.
// The bridge lists the loaded modules and picks one with SelectTitleModule;
// these helpers are pure so the selection rules have host tests.

// [GameHook] ImageSize: 0 = no check; page-aligned = SizeOfImage must equal it;
// anything else (e.g. 0xB06C200, jaxe's IMAGE_MAX and our old default) =
// SizeOfImage within +-64 KiB of it (the real 1.0.2.1 image is 0xB06D000).
static constexpr uint64_t kImageSizeTolerance = 0x10000;
static inline bool ImageSizeAccepts(uint64_t cfg, uint64_t sizeOfImage) {
    if (cfg == 0) return true;
    if ((cfg & 0xFFFu) == 0) return sizeOfImage == cfg;
    uint64_t d = sizeOfImage > cfg ? sizeOfImage - cfg : cfg - sizeOfImage;
    return d <= kImageSizeTolerance;
}

static inline bool EqualNoCase(const wchar_t* a, const wchar_t* b) {
    if (!a || !b) return false;
    auto low = [](wchar_t c) { return (c >= L'A' && c <= L'Z') ? wchar_t(c - L'A' + L'a') : c; };
    while (*a && *b && low(*a) == low(*b)) { ++a; ++b; }
    return *a == 0 && *b == 0;
}

// File-name part of a path ("C:\x\y.dll" -> "y.dll").
static inline const wchar_t* PathFileName(const wchar_t* p) {
    if (!p) return L"";
    const wchar_t* f = p;
    for (const wchar_t* s = p; *s; ++s) if (*s == L'\\' || *s == L'/') f = s + 1;
    return f;
}

// Is `path` inside directory `dir` (case-insensitive, e.g. C:\Windows)?
static inline bool PathUnderDir(const wchar_t* path, const wchar_t* dir) {
    if (!path || !dir || !*dir) return false;
    auto low = [](wchar_t c) { return (c >= L'A' && c <= L'Z') ? wchar_t(c - L'A' + L'a') : (c == L'/' ? L'\\' : c); };
    size_t i = 0;
    for (; dir[i]; ++i) if (low(path[i]) != low(dir[i])) return false;
    return dir[i - 1] == L'\\' || dir[i - 1] == L'/' || path[i] == L'\\' || path[i] == L'/';
}

// Do the RVA hints fit inside an image of `sizeOfImage` bytes?
static inline bool RvaHintsFit(uint64_t sizeOfImage, uint64_t applyRva, uint64_t slotRva) {
    return applyRva < sizeOfImage && (slotRva == 0 || slotRva + 8 <= sizeOfImage);
}

// Case-insensitive glob over a file name: '*' = any run, '?' = any one char.
static inline bool GlobMatchNoCase(const wchar_t* pat, const wchar_t* s) {
    auto low = [](wchar_t c) { return (c >= L'A' && c <= L'Z') ? wchar_t(c - L'A' + L'a') : c; };
    const wchar_t* star = nullptr; const wchar_t* mark = nullptr;
    while (*s) {
        if (*pat == L'*') { star = pat++; mark = s; }
        else if (*pat == L'?' || (*pat && low(*pat) == low(*s))) { ++pat; ++s; }
        else if (star) { pat = star + 1; s = ++mark; }
        else return false;
    }
    while (*pat == L'*') ++pat;
    return *pat == 0;
}

// Does `name` match any glob in `list` (separated by ',' or ';', blanks trimmed)?
static inline bool NameInList(const wchar_t* name, const wchar_t* list) {
    if (!name || !list) return false;
    wchar_t pat[128];
    const wchar_t* p = list;
    while (*p) {
        while (*p == L' ' || *p == L',' || *p == L';') ++p;
        size_t n = 0;
        while (p[n] && p[n] != L',' && p[n] != L';') ++n;
        size_t e = n; while (e > 0 && p[e - 1] == L' ') --e;
        if (e > 0 && e < 128) {
            for (size_t i = 0; i < e; ++i) pat[i] = p[i];
            pat[e] = 0;
            if (GlobMatchNoCase(pat, name)) return true;
        }
        p += n;
    }
    return false;
}

struct ModuleEntry {
    const wchar_t* name   = L"";  // file name
    uint64_t       base   = 0;
    uint64_t       size   = 0;    // SizeOfImage
    bool           x64    = false; // PE32+ / AMD64 headers parsed
    bool           system = false; // under the Windows directory
    bool           hasExec   = true;  // has an executable section
    bool           exe       = false; // not a DLL (IMAGE_FILE_DLL clear)
    bool           underJaxe = false; // under jaxe.exe's folder (incl. its bin\ subtree)
    bool           jaxeCache = false; // under %LOCALAPPDATA%\jaxe\cache\images (jaxe's mapped title images): never excluded
};

enum { TITLE_BY_NAME = 1, TITLE_BY_SIZE = 2 };
enum TitleReject { REJ_NONE = 0, REJ_NOT_X64, REJ_TOO_SMALL, REJ_EXCLUDED, REJ_IMAGESIZE, REJ_HINTS, REJ_NO_EXEC };
static constexpr uint64_t kTitleMinSize = 64ull << 20;

static inline const char* TitleRejectText(int r) {
    switch (r) {
    case REJ_NOT_X64:    return "not an x64 PE";
    case REJ_TOO_SMALL:  return "under 64 MiB";
    case REJ_EXCLUDED:   return "excluded (jaxe, SDL3, this .asi, system DLL, under the jaxe folder or in FallbackExclude)";
    case REJ_IMAGESIZE:  return "refused by ImageSize";
    case REJ_HINTS:      return "ApplyRva/SlotRva do not fit its SizeOfImage";
    case REJ_NO_EXEC:    return "no executable section";
    default:             return "ok";
    }
}

struct TitleRules {
    const wchar_t* want        = L"";   // [GameHook] Module: ';'/','-separated names, '*' and '?' globs
    const wchar_t* buildHash   = L"";   // [GameHook] BuildHash: a name containing it counts as named, and wins
    uint64_t       imageSize   = 0;     // [GameHook] ImageSize
    const wchar_t* selfName    = L"";   // our own .asi file name
    const wchar_t* excludeList = L"";   // [GameHook] FallbackExclude
    uint64_t       applyRva    = 0;     // hints that must fit SizeOfImage (0 = not needed)
    uint64_t       slotRva     = 0;
    bool           allowFallback = true; // false while the named module is still preferred
};

// Why `m` is not an acceptable fallback title (REJ_NONE = acceptable). A
// fallback must pass every check; the named module is checked more lightly.
static inline int FallbackReject(const ModuleEntry& m, const TitleRules& r) {
    if (!m.x64) return REJ_NOT_X64;
    if (m.size < kTitleMinSize) return REJ_TOO_SMALL;
    if (!m.jaxeCache && (m.system || m.underJaxe || EqualNoCase(m.name, L"jaxe.exe") || EqualNoCase(m.name, L"SDL3.dll") ||
        (r.selfName && *r.selfName && EqualNoCase(m.name, r.selfName)) || NameInList(m.name, r.excludeList)))
        return REJ_EXCLUDED;
    if (!ImageSizeAccepts(r.imageSize, m.size)) return REJ_IMAGESIZE;
    if (!RvaHintsFit(m.size, r.applyRva, r.slotRva)) return REJ_HINTS;
    if (!m.hasExec) return REJ_NO_EXEC;
    return REJ_NONE;
}

// Index of the first pattern in `list` (',' / ';' separated globs) that
// matches `name`, or -1.
static inline int NamePatternIndex(const wchar_t* name, const wchar_t* list) {
    if (!name || !list) return -1;
    wchar_t pat[128];
    const wchar_t* p = list;
    int idx = 0;
    while (*p) {
        while (*p == L' ' || *p == L',' || *p == L';') ++p;
        if (!*p) break;
        size_t n = 0;
        while (p[n] && p[n] != L',' && p[n] != L';') ++n;
        size_t e = n; while (e > 0 && p[e - 1] == L' ') --e;
        if (e > 0 && e < 128) {
            for (size_t i = 0; i < e; ++i) pat[i] = p[i];
            pat[e] = 0;
            if (GlobMatchNoCase(pat, name)) return idx;
        }
        ++idx;
        p += n;
    }
    return -1;
}

// Does the file name contain the BuildHash prefix (case-insensitive)?
static inline bool NameHasBuildHash(const wchar_t* name, const wchar_t* hash) {
    return hash && *hash && NameContainsNoCase(name, hash);
}

// Is `m` a named candidate (Module pattern or BuildHash in its name)?
static inline bool TitleNameMatches(const ModuleEntry& m, const TitleRules& r) {
    return NamePatternIndex(m.name, r.want) >= 0 || NameHasBuildHash(m.name, r.buildHash);
}

// Why a named candidate is not usable (REJ_NONE = usable): x64, code section,
// ImageSize, and the hints must fit. No size floor and no exclusions.
static inline int NamedReject(const ModuleEntry& m, const TitleRules& r) {
    if (!m.x64) return REJ_NOT_X64;
    if (!ImageSizeAccepts(r.imageSize, m.size)) return REJ_IMAGESIZE;
    if (!RvaHintsFit(m.size, r.applyRva, r.slotRva)) return REJ_HINTS;
    if (!m.hasExec) return REJ_NO_EXEC;
    return REJ_NONE;
}

struct TitlePick {
    int  how          = 0;     // TITLE_BY_NAME / TITLE_BY_SIZE / 0
    int  nameRejected = 0;     // named candidates that failed NamedReject
    int  nameMatches  = 0;     // usable named candidates (> 1: the choice is logged)
    bool byHash       = false; // the pick's name contains BuildHash
};

// Picks the title. Named stage first: usable modules matching a Module pattern
// or containing BuildHash; the BuildHash one wins, then the earlier pattern,
// then the larger image. Otherwise, only when r.allowFallback, the best
// acceptable fallback: BuildHash in the name, then .exe over .dll, then the
// largest. Returns the index or -1.
static inline int SelectTitleModule(const ModuleEntry* m, int n, const TitleRules& r, TitlePick* pk) {
    TitlePick t;
    int best = -1, bestPat = 0; bool bestHash = false;
    for (int i = 0; i < n; ++i) {
        int pat = NamePatternIndex(m[i].name, r.want);
        bool hash = NameHasBuildHash(m[i].name, r.buildHash);
        if (pat < 0 && !hash) continue;
        if (NamedReject(m[i], r) != REJ_NONE) { ++t.nameRejected; continue; }
        ++t.nameMatches;
        if (pat < 0) pat = 1 << 20;
        bool better = best < 0 || (hash && !bestHash) ||
                      (hash == bestHash && (pat < bestPat || (pat == bestPat && m[i].size > m[best].size)));
        if (better) { best = i; bestPat = pat; bestHash = hash; }
    }
    if (best >= 0) { t.how = TITLE_BY_NAME; t.byHash = bestHash; if (pk) *pk = t; return best; }
    if (r.allowFallback)
        for (int i = 0; i < n; ++i) {
            if (FallbackReject(m[i], r) != REJ_NONE) continue;
            bool hi = NameHasBuildHash(m[i].name, r.buildHash), hb = best >= 0 && NameHasBuildHash(m[best].name, r.buildHash);
            if (best < 0 || (hi && !hb) ||
                (hi == hb && ((m[i].exe && !m[best].exe) || (m[i].exe == m[best].exe && m[i].size > m[best].size)))) best = i;
        }
    t.how = best >= 0 ? TITLE_BY_SIZE : 0;
    if (best >= 0) t.byHash = NameHasBuildHash(m[best].name, r.buildHash);
    if (pk) *pk = t;
    return best;
}
static inline int SelectTitleModule(const ModuleEntry* m, int n, const TitleRules& r, int* how, int* nameRejected) {
    TitlePick t;
    int i = SelectTitleModule(m, n, r, &t);
    if (how) *how = t.how;
    if (nameRejected) *nameRejected = t.nameRejected;
    return i;
}

// Indices of up to `maxOut` modules larger than `minSize`, largest first (for
// the "not found" status lines). Returns how many were written.
static inline int LargestModules(const ModuleEntry* m, int n, uint64_t minSize, int* out, int maxOut) {
    int k = 0;
    for (int i = 0; i < n; ++i) {
        if (m[i].size <= minSize) continue;
        int pos = k < maxOut ? k++ : maxOut;
        if (pos == maxOut) { if (m[i].size <= m[out[maxOut - 1]].size) continue; pos = maxOut - 1; }
        while (pos > 0 && m[out[pos - 1]].size < m[i].size) { out[pos] = out[pos - 1]; --pos; }
        out[pos] = i;
    }
    return k;
}

// Name of an image from its mapped headers, for logging only: the CodeView
// PDB path from the debug directory (returns 1) or the export directory's DLL
// name (returns 2); 0 = neither readable. `rd` reads `n` bytes at image RVA
// `rva` and returns false when they are not readable.
typedef bool (*ImageReadFn)(void* ctx, uint32_t rva, void* dst, size_t n);
static inline int ImageIdentity(ImageReadFn rd, void* ctx, uint32_t sizeOfImage, char* out, size_t cap) {
    if (!cap) return 0;
    out[0] = 0;
    uint32_t lfanew = 0;
    if (!rd(ctx, 0x3C, &lfanew, 4) || lfanew < 0x40 || lfanew > 0x1000) return 0;
    BYTE sig[4];
    if (!rd(ctx, lfanew, sig, 4) || sig[0] != 'P' || sig[1] != 'E') return 0;
    uint32_t dirs = lfanew + 24 + 112, exp[2] = {}, dbg[2] = {};
    if (!rd(ctx, dirs, exp, 8) || !rd(ctx, dirs + 6 * 8, dbg, 8)) return 0;
    auto copy = [&](const BYTE* s, size_t n) {
        size_t k = 0;
        for (; k < n && s[k] && k + 1 < cap; ++k) out[k] = (s[k] >= 0x20 && s[k] < 0x7F) ? char(s[k]) : '?';
        out[k] = 0;
        return k > 0;
    };
    if (dbg[0] && dbg[0] < sizeOfImage && dbg[1] >= 28) {
        uint32_t cnt = dbg[1] / 28; if (cnt > 16) cnt = 16;
        for (uint32_t i = 0; i < cnt; ++i) {
            BYTE e[28];
            if (!rd(ctx, dbg[0] + 28 * i, e, 28)) break;
            uint32_t type, dsz, raw; memcpy(&type, e + 12, 4); memcpy(&dsz, e + 16, 4); memcpy(&raw, e + 20, 4);
            if (type != 2 || dsz < 25 || !raw || raw >= sizeOfImage) continue;
            BYTE buf[300]; size_t n = dsz < sizeof(buf) ? dsz : sizeof(buf);
            if (!rd(ctx, raw, buf, n) || memcmp(buf, "RSDS", 4) != 0) continue;
            if (copy(buf + 24, n - 24)) return 1;
        }
    }
    if (exp[0] && exp[0] < sizeOfImage && exp[1] >= 40) {
        BYTE ed[40]; uint32_t nameRva;
        if (rd(ctx, exp[0], ed, 40)) {
            memcpy(&nameRva, ed + 12, 4);
            BYTE buf[128];
            if (nameRva && nameRva < sizeOfImage && rd(ctx, nameRva, buf, sizeof(buf)) && copy(buf, sizeof(buf))) return 2;
        }
    }
    return 0;
}

// --- Turning Jaxe's own DualSense handling off ([General] DisableJaxeNative) ---
// Jaxe 2026.12.10.1+ reads the DualSense itself and, by default, hooks the title's
// pad-apply slot, the R2 notch and the rumble curve (JAXE_DS_TRIGGERS), streams
// audio haptics (JAXE_DS_HAPTICS) and, through its launcher, points JAXE_SDL_PATH
// at an empty folder so SDL3 is not the pad source. Those switches are environment
// variables read lazily after the mods are loaded, so the .asi can set them from
// DllMain. Everything here is pure (no WinAPI): the .asi supplies the current values.

// Value of `key` in `section` of INI text `text` (any line ending), `def` when the
// section, key or a number is missing. Like GetPrivateProfileInt: leading digits are
// the number, anything after them is ignored; `;` and `#` start comment lines.
// Section and key names compare case-insensitively. The result is clamped to lo..hi.
static inline int IniLookupInt(const char* text, size_t n, const char* section, const char* key, int def, int lo, int hi) {
    if (!text || !section || !key) return def;
    size_t i = 0;
    if (n >= 3 && (BYTE)text[0] == 0xEF && (BYTE)text[1] == 0xBB && (BYTE)text[2] == 0xBF) i = 3; // UTF-8 BOM
    auto low = [](char c) { return (c >= 'A' && c <= 'Z') ? char(c - 'A' + 'a') : c; };
    auto blank = [](char c) { return c == ' ' || c == '\t'; };
    bool inSection = false;
    while (i < n) {
        size_t s = i;
        while (i < n && text[i] != '\n' && text[i] != '\r') ++i;
        size_t e = i;
        while (i < n && (text[i] == '\n' || text[i] == '\r')) ++i;
        while (s < e && blank(text[s])) ++s;
        while (e > s && blank(text[e - 1])) --e;
        if (s >= e || text[s] == ';' || text[s] == '#') continue;
        if (text[s] == '[') {
            size_t close = s + 1;
            while (close < e && text[close] != ']') ++close;
            size_t len = close - (s + 1);
            inSection = close < e && len == strlen(section);
            for (size_t k = 0; inSection && k < len; ++k) if (low(text[s + 1 + k]) != low(section[k])) inSection = false;
            continue;
        }
        if (!inSection) continue;
        size_t eq = s;
        while (eq < e && text[eq] != '=') ++eq;
        if (eq >= e) continue;
        size_t kend = eq;
        while (kend > s && blank(text[kend - 1])) --kend;
        size_t klen = kend - s;
        if (klen != strlen(key)) continue;
        bool same = true;
        for (size_t k = 0; same && k < klen; ++k) if (low(text[s + k]) != low(key[k])) same = false;
        if (!same) continue;
        size_t v = eq + 1;
        while (v < e && blank(text[v])) ++v;
        bool neg = false;
        if (v < e && (text[v] == '-' || text[v] == '+')) { neg = text[v] == '-'; ++v; }
        if (v >= e || text[v] < '0' || text[v] > '9') return def;
        long long val = 0;
        while (v < e && text[v] >= '0' && text[v] <= '9') { val = val * 10 + (text[v] - '0'); if (val > 1000000) val = 1000000; ++v; }
        if (neg) val = -val;
        return val < lo ? lo : (val > hi ? hi : int(val));
    }
    return def;
}

// An INI file saved as UTF-16 LE (Notepad's "Unicode"): narrow it to ASCII in place so
// IniLookupInt can read it. Returns the new length; text without a UTF-16 BOM is left
// alone. Characters above 0x7F become '?', which never matches a section or key.
static inline size_t IniNarrowUtf16(char* buf, size_t n) {
    if (n < 2 || (BYTE)buf[0] != 0xFF || (BYTE)buf[1] != 0xFE) return n;
    size_t out = 0;
    for (size_t i = 2; i + 1 < n; i += 2) buf[out++] = (buf[i + 1] == 0 && (BYTE)buf[i] < 0x80) ? buf[i] : '?';
    return out;
}

// Jaxe's switch parser: "0", "off", "false" or "no" (any case, trimmed) mean off.
static inline bool JaxeSwitchIsOff(const wchar_t* v) {
    if (!v) return false;
    while (*v == L' ' || *v == L'\t' || *v == L'\r' || *v == L'\n') ++v;
    size_t len = wcslen(v);
    while (len && (v[len - 1] == L' ' || v[len - 1] == L'\t' || v[len - 1] == L'\r' || v[len - 1] == L'\n')) --len;
    auto is = [&](const wchar_t* w) {
        if (wcslen(w) != len) return false;
        for (size_t k = 0; k < len; ++k) {
            wchar_t a = v[k], b = w[k];
            if (a >= L'A' && a <= L'Z') a = wchar_t(a - L'A' + L'a');
            if (a != b) return false;
        }
        return true;
    };
    return is(L"0") || is(L"off") || is(L"false") || is(L"no");
}

// Is `path` the folder the 12.10.x launcher uses to keep SDL out (bin\no-sdl)? Only its
// last component counts (case-insensitive, trailing slashes ignored); any other folder
// is the user's own choice of where SDL3.dll lives and is left alone.
static inline bool JaxeSdlPathIsLauncherStub(const wchar_t* path) {
    if (!path) return false;
    size_t len = wcslen(path);
    while (len && (path[len - 1] == L'\\' || path[len - 1] == L'/' || path[len - 1] == L' ')) --len;
    static const wchar_t kStub[] = L"no-sdl";
    const size_t sl = sizeof(kStub) / sizeof(kStub[0]) - 1;
    if (len < sl) return false;
    if (len > sl && path[len - sl - 1] != L'\\' && path[len - sl - 1] != L'/') return false;
    for (size_t k = 0; k < sl; ++k) {
        wchar_t c = path[len - sl + k];
        if (c >= L'A' && c <= L'Z') c = wchar_t(c - L'A' + L'a');
        if (c != kStub[k]) return false;
    }
    return true;
}

enum JaxeEnvOp { JENV_KEEP = 0, JENV_SET_OFF = 1, JENV_CLEAR = 2 };
struct JaxeNativePlan {
    bool       enabled  = false;     // [General] DisableJaxeNative
    JaxeEnvOp  triggers = JENV_KEEP; // JAXE_DS_TRIGGERS: JENV_SET_OFF writes "0"
    JaxeEnvOp  haptics  = JENV_KEEP; // JAXE_DS_HAPTICS:  JENV_SET_OFF writes "0"
    JaxeEnvOp  sdlPath  = JENV_KEEP; // JAXE_SDL_PATH:    JENV_CLEAR removes it
};

// Which environment changes DisableJaxeNative=1 makes, from the current values
// (nullptr = not set). A switch that is already off stays untouched; JAXE_SDL_PATH is
// cleared only when it names the launcher's no-sdl folder.
static inline JaxeNativePlan PlanJaxeNativeEnv(bool enabled, const wchar_t* triggers, const wchar_t* haptics, const wchar_t* sdlPath) {
    JaxeNativePlan p;
    p.enabled = enabled;
    if (!enabled) return p;
    p.triggers = JaxeSwitchIsOff(triggers) ? JENV_KEEP : JENV_SET_OFF;
    p.haptics  = JaxeSwitchIsOff(haptics)  ? JENV_KEEP : JENV_SET_OFF;
    p.sdlPath  = JaxeSdlPathIsLauncherStub(sdlPath) ? JENV_CLEAR : JENV_KEEP;
    return p;
}

// ASCII copy of a wide string for the log ('?' for anything else), always terminated.
static inline void JaxeAscii(char* out, size_t cap, const wchar_t* w) {
    size_t o = 0;
    for (; w && *w && o + 1 < cap; ++w) out[o++] = (*w >= 0x20 && *w < 0x7F) ? char(*w) : '?';
    if (cap) out[o < cap ? o : cap - 1] = 0;
}

// The one log line that says what DisableJaxeNative did. `prev*` are the values before
// the change (nullptr = was not set); `failed` is a bit set of the steps whose
// SetEnvironmentVariable call failed (1 triggers, 2 haptics, 4 sdl path).
static inline void FormatJaxeNativeLine(char* out, size_t cap, const JaxeNativePlan& p, const wchar_t* prevTrig, const wchar_t* prevHap, const wchar_t* prevSdl, int failed) {
    if (!cap) return;
    if (!p.enabled) { snprintf(out, cap, "JaxeNative: DisableJaxeNative=0, Jaxe's environment left as it is"); return; }
    char t[300], h[300], s[600];
    JaxeAscii(t, sizeof(t), prevTrig);
    JaxeAscii(h, sizeof(h), prevHap);
    JaxeAscii(s, sizeof(s), prevSdl);
    auto step = [&](char* dst, size_t dcap, const char* name, JaxeEnvOp op, const wchar_t* prev, const char* prevTxt, bool failedStep) {
        if (failedStep) snprintf(dst, dcap, "%s could not be changed (Windows error)", name);
        else if (op == JENV_SET_OFF) snprintf(dst, dcap, "%s=0 (was %s%s%s)", name, prev ? "'" : "", prev ? prevTxt : "unset", prev ? "'" : "");
        else snprintf(dst, dcap, "%s=0 (already %s)", name, prevTxt);
    };
    char a[400], b[400], c[700];
    step(a, sizeof(a), "JAXE_DS_TRIGGERS", p.triggers, prevTrig, t, (failed & 1) != 0);
    step(b, sizeof(b), "JAXE_DS_HAPTICS", p.haptics, prevHap, h, (failed & 2) != 0);
    if (failed & 4) snprintf(c, sizeof(c), "JAXE_SDL_PATH could not be cleared (was %s)", s);
    else if (p.sdlPath == JENV_CLEAR) snprintf(c, sizeof(c), "JAXE_SDL_PATH cleared (was %s)", s);
    else if (prevSdl && *prevSdl) snprintf(c, sizeof(c), "JAXE_SDL_PATH left at %s (not the launcher's no-sdl folder)", s);
    else snprintf(c, sizeof(c), "JAXE_SDL_PATH not set");
    const bool sdlOk = !(failed & 4) && (p.sdlPath == JENV_CLEAR || !(prevSdl && *prevSdl));
    snprintf(out, cap, "JaxeNative: DisableJaxeNative=1 %s %s %s%s", a, b, c,
             sdlOk ? "; SDL3 stays the pad source" : "; Jaxe takes SDL3 from JAXE_SDL_PATH");
}
