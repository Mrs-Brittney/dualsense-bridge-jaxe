// Host-side unit tests for DualSenseCore.h (no Windows needed).
// Build and run: bash tests/run.sh
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cmath>
#include <initializer_list>
#include <vector>

static int g_logLines = 0;
static void LogMsg(const char* fmt, ...) { (void)fmt; ++g_logLines; }
static bool LogEventAllowed() { return true; }

#include "../DualSenseCore.h"

// --- golden reference: the 2aa0e73 functions, with a capturing WriteFile ---
typedef uint32_t DWORD;
typedef void* HANDLE;
#define INVALID_HANDLE_VALUE ((HANDLE)(intptr_t)-1)
namespace golden {
static HANDLE g_hDevice = (HANDLE)1;
static bool g_isBluetooth = false;
static std::vector<BYTE> g_lastWrite;
static int WriteFile(HANDLE, const BYTE* b, DWORD n, DWORD* w, void*) { g_lastWrite.assign(b, b + n); *w = n; return 1; }
#include "golden_2aa0e73.inc"
}
// --- golden reference for the tuned profile: the reviewed c4 code ---
namespace goldenc4 {
static HANDLE g_hDevice = (HANDLE)1;
static bool g_isBluetooth = false;
static std::vector<BYTE> g_lastWrite;
static int WriteFile(HANDLE, const BYTE* b, DWORD n, DWORD* w, void*) { g_lastWrite.assign(b, b + n); *w = n; return 1; }
#include "golden_c4.inc"
}

static int g_fails = 0, g_checks = 0;
#define CHECK(c, ...) do { ++g_checks; if (!(c)) { ++g_fails; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static std::vector<BYTE> Bytes(const BYTE* p, uint32_t n) { return std::vector<BYTE>(p, p + n); }

static uint32_t g_rng = 0x12345678u;
static uint32_t Rand() { g_rng ^= g_rng << 13; g_rng ^= g_rng >> 17; g_rng ^= g_rng << 5; return g_rng; }

// 1) Legacy USB report: every (L, R) pair, reset on and off, byte-identical to 2aa0e73.
static void TestLegacyUsbIdentical() {
    int mism = 0;
    for (int reset = 0; reset < 2; ++reset)
        for (int l = 0; l < 256; ++l)
            for (int r = 0; r < 256; ++r) {
                golden::g_isBluetooth = false;
                golden::SendDualSenseOutputLocked(BYTE(l), BYTE(r), reset != 0);
                BYTE rep[DS_MAX_REPORT_LEN];
                uint32_t n = BuildLegacyReport(rep, false, BYTE(l), BYTE(r), reset != 0);
                if (Bytes(rep, n) != golden::g_lastWrite) ++mism;
            }
    CHECK(mism == 0, "legacy USB: %d of 131072 reports differ from 2aa0e73", mism);
    printf("legacy USB sweep: 131072 reports (65536 L/R pairs x reset on/off) compared, %d differ\n", mism);
}

// 1b) Bluetooth framing against the public layout (Linux hid-playstation.c
// struct dualsense_output_report_bt; SDL_hidapi_ps5.c): exact bytes, with the
// CRC computed independently (python3 zlib.crc32(b"\xa2" + report[:74])).
static const BYTE kBtResetSeq0[78] = {
    0x31, 0x00, 0x10, 0x0F, 0x14, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x05, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x05, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x05, 0x82, 0x62, 0xAF };
// L=200 R=230, sequence 5: R2 0x02 burst force 185, L2 0x01 brake 112, lightbar 230/25/140.
static const BYTE kBtHeavySeq5[78] = {
    0x31, 0x50, 0x10, 0x0F, 0x14, 0xE6, 0xC8, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x20, 0x90,
    0xB9, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x22, 0x70, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x02, 0x00, 0x04, 0xE6,
    0x19, 0x8C, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0B, 0x24, 0x97, 0x2F };

static uint32_t RefCrc32(const BYTE* p, size_t n, uint32_t crc = 0xFFFFFFFFu) { // plain reflected CRC-32
    for (size_t i = 0; i < n; ++i) { crc ^= p[i]; for (int b = 0; b < 8; ++b) crc = (crc & 1) ? (crc >> 1) ^ 0xEDB88320u : crc >> 1; }
    return crc;
}

static void TestBluetoothFraming() {
    BYTE rep[DS_MAX_REPORT_LEN];
    uint32_t n = BuildLegacyReport(rep, true, 0, 0, true, 0);
    CHECK(n == 78 && memcmp(rep, kBtResetSeq0, 78) == 0, "BT reset report (seq 0) bytes");
    n = BuildLegacyReport(rep, true, 200, 230, false, 5);
    CHECK(n == 78 && memcmp(rep, kBtHeavySeq5, 78) == 0, "BT heavy report (seq 5) bytes");
    // CRC seed: 0xA2 then bytes 0..73, standard CRC-32 (check value "123456789" -> CBF43926).
    const BYTE a2 = 0xA2;
    uint32_t ref = ~RefCrc32(rep, 74, RefCrc32(&a2, 1));
    uint32_t got; memcpy(&got, rep + 74, 4);
    CHECK(ref == got, "BT CRC seeded with 0xA2 over bytes 0..73");
    const BYTE nine[] = { '1','2','3','4','5','6','7','8','9' };
    CHECK(~RefCrc32(nine, 9) == 0xCBF43926u, "reference CRC-32 check value");
    // Every L/R: the BT common block (bytes 3..49) equals the USB one (bytes 1..47),
    // the header is 0x31 / seq<<4 / 0x10, bytes 50..73 stay zero, and the CRC is valid.
    int bad = 0;
    for (int l = 0; l < 256; ++l)
        for (int r = 0; r < 256; ++r) {
            BYTE u[DS_MAX_REPORT_LEN], b[DS_MAX_REPORT_LEN];
            bool reset = (l == 0 && r == 0);
            BYTE seq = BYTE((l + r) & 0x0F);
            BuildLegacyReport(u, false, BYTE(l), BYTE(r), reset);
            BuildLegacyReport(b, true, BYTE(l), BYTE(r), reset, seq);
            bool ok = b[0] == 0x31 && b[1] == BYTE(seq << 4) && b[2] == 0x10 && memcmp(b + 3, u + 1, 47) == 0;
            for (int k = 50; k < 74; ++k) ok = ok && b[k] == 0;
            uint32_t c; memcpy(&c, b + 74, 4);
            ok = ok && c == ~RefCrc32(b, 74, RefCrc32(&a2, 1));
            if (!ok) ++bad;
        }
    CHECK(bad == 0, "BT framing over all L/R: %d bad", bad);
    printf("bluetooth framing: exact-byte vectors + 65536 L/R structural checks, %d bad\n", bad);
    // Write length: BT pads with zeros to the device's output length (clamped to
    // the buffer, never below the report); USB writes the 48 bytes as built.
    BYTE p[DS_MAX_REPORT_LEN], ref78[DS_BT_REPORT_LEN];
    BuildLegacyReport(p, true, 200, 230, false, 5); memcpy(ref78, p, sizeof(ref78));
    bool tailZero = true;
    for (uint32_t k = DS_BT_REPORT_LEN; k < DS_MAX_REPORT_LEN; ++k) tailZero = tailZero && p[k] == 0;
    CHECK(tailZero, "BT report buffer is zero past byte 77");
    memset(p + DS_BT_REPORT_LEN, 0xEE, DS_MAX_REPORT_LEN - DS_BT_REPORT_LEN);
    CHECK(PadOutputReport(p, true, 78, 547) == 547 && memcmp(p, ref78, 78) == 0, "BT write length 547, report bytes kept");
    tailZero = true;
    for (uint32_t k = DS_BT_REPORT_LEN; k < DS_MAX_REPORT_LEN; ++k) tailZero = tailZero && p[k] == 0;
    CHECK(tailZero, "BT padding is zeros");
    CHECK(PadOutputReport(p, true, 78, 4096) == DS_MAX_REPORT_LEN, "BT write length clamped to the buffer");
    CHECK(PadOutputReport(p, true, 78, 78) == 78 && PadOutputReport(p, true, 78, 0) == 78, "BT write length never below the report");
    BYTE uu[DS_MAX_REPORT_LEN]; BuildLegacyReport(uu, false, 200, 230, false);
    std::vector<BYTE> before = Bytes(uu, DS_MAX_REPORT_LEN);
    CHECK(PadOutputReport(uu, false, 48, 547) == 48 && Bytes(uu, DS_MAX_REPORT_LEN) == before, "USB write length 48, buffer untouched");
}


// 3) Output options: defaults change nothing; Lightbar=off only clears RGB.
static void TestOutputOptions() {
    OutputOptions def, off; off.lightbarOff = true;
    int defBad = 0, offBad = 0;
    for (int bt = 0; bt < 2; ++bt)
        for (int l = 0; l < 256; ++l)
            for (int r = 0; r < 256; ++r) {
                bool reset = (l == 0 && r == 0);
                BYTE a[DS_MAX_REPORT_LEN], b[DS_MAX_REPORT_LEN], c[DS_MAX_REPORT_LEN];
                uint32_t na = BuildLegacyReport(a, bt, BYTE(l), BYTE(r), reset, 3);
                uint32_t nb = BuildLegacyReport(b, bt, BYTE(l), BYTE(r), reset, 3, &def);
                BuildLegacyReport(c, bt, BYTE(l), BYTE(r), reset, 3, &off);
                if (na != nb || memcmp(a, b, na) != 0) ++defBad;
                int o = bt ? 3 : 1;
                for (uint32_t k = 0; k < na; ++k) {
                    bool rgb = (int(k) >= o + 44 && int(k) <= o + 46);
                    bool crc = bt && k >= 74;
                    if (rgb && c[k] != 0) { ++offBad; break; }
                    if (!rgb && !crc && c[k] != a[k]) { ++offBad; break; }
                }
            }
    CHECK(defBad == 0, "default OutputOptions changed %d reports", defBad);
    CHECK(offBad == 0, "Lightbar=off touched more than RGB in %d reports", offBad);
    printf("output options: default == plain build, Lightbar=off clears only RGB (bad %d/%d)\n", defBad, offBad);
}

static void TestRateGate() {
    RateGate g; int n = 0;
    for (uint64_t t = 1000; t < 11000; t += 2) if (g.Allow(t, 4)) ++n;
    CHECK(n == 40, "4 Hz over 10 s gave %d lines", n);
    RateGate z; CHECK(!z.Allow(5000, 0), "0 Hz never logs");
}

// 4) Six-mode trigger encoder. Expected blocks were worked out by hand from the
// public layout described in DualSenseCore.h (zone bitmask u16 LE at [1..2],
// 3-bit level-1 per zone u32 LE at [3..6], vibration frequency at [9], weapon
// start/end bits + strength-1 at [3]) and re-checked with a separate script.
static bool Eq(const BYTE* a, std::initializer_list<int> b) {
    int i = 0; for (int v : b) { if (a[i++] != BYTE(v)) return false; } return i == 11;
}
static void TestEncoder() {
    BYTE o[11];
    const BYTE kSentinel[11] = { 0xEE, 0xEE, 0xEE, 0xEE, 0xEE, 0xEE, 0xEE, 0xEE, 0xEE, 0xEE, 0xEE };
    auto untouched = [&]() { return memcmp(o, kSentinel, 11) == 0; };
    auto reset = [&]() { memcpy(o, kSentinel, 11); };
    // feedback
    CHECK(EncodeFeedback(o, 0, 8) && Eq(o, { 0x21, 0xFF, 0x03, 0xFF, 0xFF, 0xFF, 0x3F, 0, 0, 0, 0 }), "feedback 0/8");
    CHECK(EncodeFeedback(o, 5, 3) && Eq(o, { 0x21, 0xE0, 0x03, 0x00, 0x00, 0x49, 0x12, 0, 0, 0, 0 }), "feedback 5/3");
    CHECK(EncodeFeedback(o, 3, 0) && Eq(o, { 0x05, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 }), "feedback strength 0 = off");
    reset(); CHECK(!EncodeFeedback(o, 10, 3) && untouched(), "feedback position 10 rejected");
    reset(); CHECK(!EncodeFeedback(o, 3, 9) && untouched(), "feedback strength 9 rejected");
    reset(); CHECK(!EncodeFeedback(o, -1, 3) && untouched(), "feedback position -1 rejected");
    // weapon
    CHECK(EncodeWeapon(o, 2, 6, 8) && Eq(o, { 0x25, 0x44, 0x00, 0x07, 0, 0, 0, 0, 0, 0, 0 }), "weapon 2-6/8");
    CHECK(EncodeWeapon(o, 3, 8, 1) && Eq(o, { 0x25, 0x08, 0x01, 0x00, 0, 0, 0, 0, 0, 0, 0 }), "weapon 3-8/1");
    CHECK(EncodeWeapon(o, 2, 6, 0) && o[0] == 0x05, "weapon strength 0 = off");
    reset(); CHECK(!EncodeWeapon(o, 1, 6, 8) && untouched(), "weapon start 1 rejected");
    reset(); CHECK(!EncodeWeapon(o, 2, 9, 8) && untouched(), "weapon end 9 rejected");
    reset(); CHECK(!EncodeWeapon(o, 5, 5, 8) && untouched(), "weapon end == start rejected");
    reset(); CHECK(!EncodeWeapon(o, 2, 6, 9) && untouched(), "weapon strength 9 rejected");
    // vibration
    CHECK(EncodeVibration(o, 4, 8, 30) && Eq(o, { 0x26, 0xF0, 0x03, 0x00, 0xF0, 0xFF, 0x3F, 0, 0, 0x1E, 0 }), "vibration 4/8/30Hz");
    CHECK(EncodeVibration(o, 0, 4, 0) && o[0] == 0x05, "vibration 0 Hz = off");
    CHECK(EncodeVibration(o, 0, 0, 30) && o[0] == 0x05, "vibration amplitude 0 = off");
    reset(); CHECK(!EncodeVibration(o, 0, 9, 30) && untouched(), "vibration amplitude 9 rejected");
    reset(); CHECK(!EncodeVibration(o, 10, 4, 30) && untouched(), "vibration position 10 rejected");
    reset(); CHECK(!EncodeVibration(o, 0, 4, 256) && untouched(), "vibration 256 Hz rejected");
    // multiple-position feedback
    const BYTE mf[10] = { 0, 0, 0, 0, 0, 0, 2, 3, 2, 2 };
    CHECK(EncodeMultiFeedback(o, mf) && Eq(o, { 0x21, 0xC0, 0x03, 0x00, 0x00, 0x44, 0x09, 0, 0, 0, 0 }), "multi-feedback");
    const BYTE mz[10] = {};
    CHECK(EncodeMultiFeedback(o, mz) && o[0] == 0x05, "multi-feedback all zero = off");
    const BYTE m9[10] = { 9 };
    reset(); CHECK(!EncodeMultiFeedback(o, m9) && untouched(), "multi-feedback level 9 rejected");
    const BYTE notch[10] = { 0, 0, 0, 0, 0, 0, 0, 1, 0, 0 };
    CHECK(EncodeMultiFeedback(o, notch) && Eq(o, { 0x21, 0x80, 0x00, 0, 0, 0, 0, 0, 0, 0, 0 }), "single zone 7 at level 1");
    // slope (halves round to even: 1 -> 4 over zones 0-2 gives 1, 2.5 -> 2, 4)
    CHECK(EncodeSlope(o, 0, 2, 1, 4) && Eq(o, { 0x21, 0xFF, 0x03, 0xC8, 0xB6, 0x6D, 0x1B, 0, 0, 0, 0 }), "slope 0-2 1->4");
    CHECK(EncodeSlope(o, 0, 7, 1, 8) && Eq(o, { 0x21, 0xFF, 0x03, 0x88, 0xC6, 0xFA, 0x3F, 0, 0, 0, 0 }), "slope 0-7 1->8");
    CHECK(EncodeSlope(o, 3, 6, 8, 1) && Eq(o, { 0x21, 0xF8, 0x03, 0x00, 0x5E, 0x01, 0x00, 0, 0, 0, 0 }), "slope 3-6 8->1 (falling)");
    reset(); CHECK(!EncodeSlope(o, 0, 7, 0, 8) && untouched(), "slope strength 0 rejected");
    reset(); CHECK(!EncodeSlope(o, 9, 9, 1, 8) && untouched(), "slope start 9 rejected");
    reset(); CHECK(!EncodeSlope(o, 4, 3, 1, 8) && untouched(), "slope end < start rejected");
    // multiple-position vibration
    const BYTE mv[10] = { 0, 0, 0, 0, 0, 0, 0, 2, 8, 0 };
    CHECK(EncodeMultiVibration(o, 40, mv) && Eq(o, { 0x26, 0x80, 0x01, 0x00, 0x00, 0x20, 0x07, 0, 0, 0x28, 0 }), "multi-vibration 40Hz");
    const BYTE m8[10] = { 8, 8, 8, 8, 8, 8, 8, 8, 8, 8 };
    CHECK(EncodeMultiVibration(o, 0, m8) && o[0] == 0x05, "multi-vibration 0 Hz = off");
    reset(); CHECK(!EncodeMultiVibration(o, 300, m8) && untouched(), "multi-vibration 300 Hz rejected");
    // scale helpers
    CHECK(LevelFromForce(0) == 0 && LevelFromForce(1) == 1 && LevelFromForce(215) == 7 && LevelFromForce(255) == 8, "LevelFromForce");
    CHECK(ZoneFromPosition(0) == 0 && ZoneFromPosition(72) == 2 && ZoneFromPosition(255) == 9, "ZoneFromPosition");
    // exhaustive: every in-range feedback/vibration/weapon encodes, levels decode back
    int bad = 0;
    for (int p = 0; p < 10; ++p) for (int s = 1; s <= 8; ++s) {
        if (!EncodeFeedback(o, p, s)) { ++bad; continue; }
        uint16_t act = uint16_t(o[1] | (o[2] << 8)); uint32_t pk = uint32_t(o[3] | (o[4] << 8) | (o[5] << 16) | (uint32_t(o[6]) << 24));
        for (int z = 0; z < 10; ++z) {
            bool on = z >= p;
            if (((act >> z) & 1) != (on ? 1 : 0)) ++bad;
            if (on && int((pk >> (3 * z)) & 7) != s - 1) ++bad;
        }
    }
    CHECK(bad == 0, "feedback round-trip: %d bad", bad);
    printf("trigger encoder: hand-computed vectors, range checks and round-trips\n");
}

// 5) [GameHook]: game effect decoding, overlay application, signatures, PE headers.
static GameEffect GE(uint32_t target, int kind, std::initializer_list<int> v) {
    GameEffect e; e.target = target; e.kind = kind; int i = 0; for (int x : v) e.v[i++] = BYTE(x); return e;
}
static void TestGameEffects() {
    GameOverlay ov;
    BYTE ref[11];
    CHECK(ApplyGameEffect(ov, GE(3, 3, { 4, 6 }), GFX_LAYOUT_BYTES, true, true) == GFX_TRIGGER && ov.rtSet && !ov.ltSet, "R2 feedback accepted");
    EncodeFeedback(ref, 4, 6); CHECK(memcmp(ov.rt, ref, 11) == 0, "R2 feedback = our encoder");
    CHECK(ApplyGameEffect(ov, GE(2, 4, { 2, 6, 8 }), GFX_LAYOUT_BYTES, true, true) == GFX_TRIGGER && ov.ltSet, "L2 weapon accepted");
    EncodeWeapon(ref, 2, 6, 8); CHECK(memcmp(ov.lt, ref, 11) == 0, "L2 weapon = our encoder");
    CHECK(Eq(ov.lt, { 0x25, 0x44, 0x00, 0x07, 0, 0, 0, 0, 0, 0, 0 }), "L2 weapon bytes");
    BYTE before[11]; memcpy(before, ov.lt, 11);
    CHECK(ApplyGameEffect(ov, GE(2, 4, { 1, 6, 8 }), GFX_LAYOUT_BYTES, true, true) == GFX_REFUSED && memcmp(ov.lt, before, 11) == 0, "refused weapon keeps previous");
    CHECK(ApplyGameEffect(ov, GE(2, 6, {}), GFX_LAYOUT_BYTES, true, true) == GFX_UNKNOWN, "unknown kind");
    CHECK(ApplyGameEffect(ov, GE(3, 5, { 3, 5, 40 }), GFX_LAYOUT_BYTES, true, true) == GFX_TRIGGER && ov.rt[0] == 0x26 && ov.rt[9] == 40, "R2 vibration");
    CHECK(ApplyGameEffect(ov, GE(3, 8, { 1, 7, 2, 8 }), GFX_LAYOUT_BYTES, true, true) == GFX_TRIGGER, "slope");
    EncodeSlope(ref, 1, 7, 2, 8); CHECK(memcmp(ov.rt, ref, 11) == 0, "slope = our encoder");
    CHECK(ApplyGameEffect(ov, GE(3, 7, { 0, 1, 2, 3, 4, 5, 6, 7, 8, 8 }), GFX_LAYOUT_BYTES, true, true) == GFX_TRIGGER, "multi feedback");
    CHECK(ApplyGameEffect(ov, GE(3, 9, { 30, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5 }), GFX_LAYOUT_BYTES, true, true) == GFX_TRIGGER && ov.rt[9] == 30, "multi vibration");
    CHECK(ApplyGameEffect(ov, GE(3, 2, {}), GFX_LAYOUT_BYTES, true, true) == GFX_TRIGGER && Eq(ov.rt, { 0x05, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 }), "off");
    CHECK(ApplyGameEffect(ov, GE(4, 1, { 200, 10, 30 }), GFX_LAYOUT_BYTES, true, true) == GFX_LIGHT && ov.lightSet && ov.rgb[0] == 200 && ov.rgb[2] == 30, "light set");
    CHECK(ApplyGameEffect(ov, GE(4, 2, {}), GFX_LAYOUT_BYTES, true, true) == GFX_LIGHT && !ov.lightSet, "light reset");
    GameOverlay off;
    CHECK(ApplyGameEffect(off, GE(3, 3, { 4, 6 }), GFX_LAYOUT_BYTES, false, true) == GFX_IGNORED && !off.rtSet, "triggers flag off -> ignored");
    CHECK(ApplyGameEffect(off, GE(4, 1, { 1, 2, 3 }), GFX_LAYOUT_BYTES, true, false) == GFX_IGNORED && !off.lightSet, "light flag off -> ignored");
    CHECK(ApplyGameEffect(off, GE(9, 1, {}), GFX_LAYOUT_BYTES, true, true) == GFX_UNKNOWN, "unknown target");

    // Layout=floats: side at +8 (0 = L2), three f32 parameters.
    auto GF = [](uint32_t side, int kind, float a, float b, float c) {
        GameEffect e; e.target = side; e.kind = kind; float f[3] = { a, b, c }; memcpy(e.v, f, 12); return e;
    };
    GameOverlay fl;
    CHECK(ApplyGameEffect(fl, GF(1, 7, 0.3f, 0.0f, 1.0f), GFX_LAYOUT_FLOATS, true, true) == GFX_TRIGGER && fl.rtSet && !fl.ltSet, "floats: feedback on R2");
    EncodeFeedback(ref, 3, 8); CHECK(memcmp(fl.rt, ref, 11) == 0, "floats: feedback zone 3 level 8");
    CHECK(ApplyGameEffect(fl, GF(0, 6, 0.25f, 0.6f, 0.5f), GFX_LAYOUT_FLOATS, true, true) == GFX_TRIGGER && fl.ltSet, "floats: weapon on L2");
    EncodeWeapon(ref, 2, 6, 4); CHECK(memcmp(fl.lt, ref, 11) == 0, "floats: weapon 2-6 level 4");
    CHECK(ApplyGameEffect(fl, GF(1, 4, 0.0f, 30.0f, 0.75f), GFX_LAYOUT_FLOATS, true, true) == GFX_TRIGGER && fl.rt[0] == 0x26 && fl.rt[9] == 30, "floats: vibration 30 Hz");
    CHECK(ApplyGameEffect(fl, GF(1, 3, 0.2f, 0.8f, 1.0f), GFX_LAYOUT_FLOATS, true, true) == GFX_TRIGGER, "floats: slope");
    EncodeSlope(ref, 2, 8, 1, 8); CHECK(memcmp(fl.rt, ref, 11) == 0, "floats: slope 2-8 1->8");
    CHECK(ApplyGameEffect(fl, GF(1, 0, 0.5f, 0, 0), GFX_LAYOUT_FLOATS, true, true) == GFX_TRIGGER && fl.rt[0] == 0x26, "floats: rumble level");
    CHECK(ApplyGameEffect(fl, GF(1, 0, 0.0f, 0, 0), GFX_LAYOUT_FLOATS, true, true) == GFX_TRIGGER && memcmp(fl.rt, ref, 11) == 0, "floats: zero level ends the rumble and the slope effect under it is back");
    CHECK(ApplyGameEffect(fl, GF(1, 0, 0.0f, 0, 0), GFX_LAYOUT_FLOATS, true, true) == GFX_IGNORED, "floats: a second zero level is no change");
    memcpy(before, fl.rt, 11);
    CHECK(ApplyGameEffect(fl, GF(1, 7, 2.0f, 0, 1.0f), GFX_LAYOUT_FLOATS, true, true) == GFX_REFUSED && memcmp(fl.rt, before, 11) == 0, "floats: out-of-range refused");
    float nan = __builtin_nanf("");
    CHECK(ApplyGameEffect(fl, GF(1, 7, nan, 0, 1.0f), GFX_LAYOUT_FLOATS, true, true) == GFX_REFUSED, "floats: NaN refused");
    CHECK(ApplyGameEffect(fl, GF(1, 2, 0, 0, 0), GFX_LAYOUT_FLOATS, true, true) == GFX_TRIGGER && fl.rt[0] == 0x05, "floats: off");
    CHECK(ApplyGameEffect(fl, GF(1, 99, 0, 0, 0), GFX_LAYOUT_FLOATS, true, true) == GFX_UNKNOWN, "floats: unknown kind");
    CHECK(ApplyGameEffect(fl, GF(1, 7, 0.3f, 0, 1.0f), GFX_LAYOUT_FLOATS, false, true) == GFX_IGNORED, "floats: triggers flag off");

    // Overlay inactive: byte-identical legacy report (USB) for every motor pair sampled.
    OutputOptions o0; o0.game = ov; o0.game.active = false;
    int diffs = 0;
    for (int l = 0; l < 256; l += 3) for (int r = 0; r < 256; r += 5) {
        BYTE a[DS_MAX_REPORT_LEN], b[DS_MAX_REPORT_LEN];
        BuildLegacyReport(a, false, BYTE(l), BYTE(r), l == 0 && r == 0, 0, nullptr);
        BuildLegacyReport(b, false, BYTE(l), BYTE(r), l == 0 && r == 0, 0, &o0);
        if (memcmp(a, b, DS_USB_REPORT_LEN) != 0) ++diffs;
    }
    CHECK(diffs == 0, "inactive overlay leaves legacy bytes alone");

    // Active overlay: game blocks and colour land at the documented offsets; motors untouched.
    OutputOptions o1; o1.game = GameOverlay(); o1.game.active = true;
    EncodeFeedback(o1.game.rt, 2, 5); o1.game.rtSet = true;
    o1.game.lightSet = true; o1.game.rgb[0] = 9; o1.game.rgb[1] = 8; o1.game.rgb[2] = 7; o1.game.playerLeds = 0x1F;
    BYTE rep[DS_MAX_REPORT_LEN];
    BuildLegacyReport(rep, false, 30, 200, false, 0, &o1);
    CHECK(rep[3] == 200 && rep[4] == 30 && memcmp(rep + 11, o1.game.rt, 11) == 0, "game R2 block at offset 11, motors kept");
    BYTE legacyLt[DS_MAX_REPORT_LEN]; BuildLegacyReport(legacyLt, false, 30, 200, false);
    CHECK(memcmp(rep + 22, legacyLt + 22, 11) == 0, "L2 not set by game -> legacy L2 block");
    CHECK(rep[2] == 0x14 && rep[44] == 0x1F && rep[45] == 9 && rep[46] == 8 && rep[47] == 7, "game colour + player LEDs");
    // Idle rumble (reset build) still carries the game's state.
    BuildLegacyReport(rep, false, 0, 0, true, 0, &o1);
    CHECK(memcmp(rep + 11, o1.game.rt, 11) == 0 && rep[45] == 9 && rep[40] == 0x02, "game state survives the idle reset build");
    // Bluetooth: same common block at offset 3, CRC valid.
    BYTE bt[DS_MAX_REPORT_LEN]; BuildLegacyReport(bt, true, 30, 200, false, 3, &o1);
    BYTE usb[DS_MAX_REPORT_LEN]; BuildLegacyReport(usb, false, 30, 200, false, 0, &o1);
    uint32_t crc; memcpy(&crc, bt + 74, 4);
    CHECK(memcmp(bt + 3, usb + 1, 47) == 0 && crc == ComputeBtCrc32(bt, 74), "BT overlay block + CRC");

    // SDL_SendGamepadEffect PS5 payload.
    BYTE d[47] = {}; d[0] = 0x04; d[1] = 0x04; EncodeVibration(d + 10, 2, 6, 25); d[44] = 1; d[45] = 2; d[46] = 3;
    GameOverlay s;
    CHECK(ApplySdlPs5Effect(s, d, 47, true, true) == 5 && s.rtSet && !s.ltSet && memcmp(s.rt, d + 10, 11) == 0 && s.rgb[2] == 3, "SDL PS5 payload");
    CHECK(ApplySdlPs5Effect(s, d, 46, true, true) == 0, "short SDL payload ignored");

    // Signatures.
    int16_t pat[64];
    CHECK(ParsePattern("48 8B ?? 05 ? C3", pat, 64) == 6 && pat[2] == -1 && pat[4] == -1 && pat[5] == 0xC3, "pattern parse");
    CHECK(ParsePattern("48 8G", pat, 64) == 0 && ParsePattern("", pat, 64) == 0, "bad pattern rejected");
    BYTE mem[] = { 0x90, 0x48, 0x8B, 0x11, 0x05, 0x00, 0xC3, 0x48, 0x8B, 0x22, 0x05, 0x01, 0xC3, 0x48 };
    size_t offs[4]; ParsePattern("48 8B ?? 05 ? C3", pat, 64);
    CHECK(FindPattern(mem, sizeof(mem), pat, 6, offs, 4) == 2 && offs[0] == 1 && offs[1] == 7, "pattern find (2 matches)");

    // PE32+ headers.
    std::vector<BYTE> img(0x400, 0);
    img[0] = 'M'; img[1] = 'Z'; uint32_t lf = 0x80; memcpy(&img[0x3C], &lf, 4);
    memcpy(&img[0x80], "PE\0\0", 4); uint16_t m = 0x8664, ns = 2, os = 240, mg = 0x20B;
    memcpy(&img[0x84], &m, 2); memcpy(&img[0x86], &ns, 2); memcpy(&img[0x94], &os, 2); memcpy(&img[0x98], &mg, 2);
    uint32_t soi = 0xB06C200; memcpy(&img[0x98 + 56], &soi, 4);
    size_t so = 0x98 + 240;
    auto sec = [&](int i, const char* nm, uint32_t va, uint32_t vs, uint32_t ch) {
        memcpy(&img[so + i * 40], nm, strlen(nm)); memcpy(&img[so + i * 40 + 8], &vs, 4); memcpy(&img[so + i * 40 + 12], &va, 4); memcpy(&img[so + i * 40 + 36], &ch, 4);
    };
    sec(0, ".text", 0x1000, 0x2000000, 0x60000020); sec(1, ".rdata", 0x3000000, 0x4000000, 0x40000040);
    PeView pe;
    CHECK(ParsePe64(img.data(), img.size(), &pe) && pe.sizeOfImage == 0xB06C200 && pe.nsec == 2, "PE parse");
    CHECK(pe.Exec(0xC16250) && !pe.Exec(0x65F1CF0) && pe.Data(0x65F1CF0, 8) && !pe.Data(0xC16250), "PE section checks");
    img[0x84] = 0x4C; CHECK(!ParsePe64(img.data(), img.size(), &pe), "non-x64 rejected");
}

// --- Tuned profile (fallback layer) ---
// The reviewed c4 code's legacy sender is the 2aa0e73 one (USB), so both
// goldens agree on the default path.
static void TestGoldensAgree() {
    int mism = 0;
    for (int l = 0; l < 256; ++l) for (int r = 0; r < 256; ++r) {
        golden::g_isBluetooth = goldenc4::g_isBluetooth = false;
        golden::SendDualSenseOutputLocked(BYTE(l), BYTE(r), l == 0 && r == 0);
        goldenc4::SendDualSenseOutputLocked(BYTE(l), BYTE(r), l == 0 && r == 0);
        if (golden::g_lastWrite != goldenc4::g_lastWrite) ++mism;
    }
    CHECK(mism == 0, "c4 legacy sender differs from 2aa0e73 in %d reports", mism);
}

// Tuned reports with Lightbar=off and with the game's effects on top.
static void TestTunedOverlay() {
    OutputOptions off; off.lightbarOff = true;
    TunedOut o; o.lMot = 120; o.rMot = 90; o.lightReset = false; LegacyTriggerFx(120, 90, o.rt, o.lt);
    BYTE x[DS_MAX_REPORT_LEN], y[DS_MAX_REPORT_LEN];
    BuildTunedReport(x, false, o); BuildTunedReport(y, false, o, 0, &off);
    CHECK(x[45] != 0 && y[45] == 0 && y[46] == 0 && y[47] == 0 && memcmp(x, y, 45) == 0, "tuned Lightbar=off");
    OutputOptions g; g.game.active = true; g.game.ltSet = true; EncodeWeapon(g.game.lt, 3, 6, 5);
    BuildTunedReport(y, false, o, 0, &g);
    CHECK(memcmp(y + 22, g.game.lt, 11) == 0 && memcmp(y + 11, x + 11, 11) == 0 && memcmp(y + 33, x + 33, 15) == 0,
          "game L2 replaces tuned L2; tuned R2 (fallback) stays");
}

// 2) Tuned USB report builder: identical to the reviewed c4 code for random outputs.
static void TestTunedReportUsbIdentical() {
    int mism = 0;
    const BYTE modes[] = { 0x01, 0x02, 0x05, 0x06 };
    for (int i = 0; i < 200000; ++i) {
        TunedOut o; goldenc4::TunedOut g;
        o.lMot = g.lMot = BYTE(Rand()); o.rMot = g.rMot = BYTE(Rand());
        o.lightReset = g.lightReset = (Rand() & 1) != 0;
        BYTE m1 = modes[Rand() & 3], m2 = modes[Rand() & 3];
        BYTE a = BYTE(Rand()), b = BYTE(Rand()), c = BYTE(Rand()), d = BYTE(Rand()), e = BYTE(Rand()), f = BYTE(Rand());
        o.rt = Fx(m1, a, b, c); g.rt = goldenc4::Fx(m1, a, b, c);
        o.lt = Fx(m2, d, e, f); g.lt = goldenc4::Fx(m2, d, e, f);
        goldenc4::g_isBluetooth = false;
        goldenc4::SendTunedOutputLocked(g);
        BYTE rep[DS_MAX_REPORT_LEN];
        uint32_t n = BuildTunedReport(rep, false, o);
        if (Bytes(rep, n) != goldenc4::g_lastWrite) ++mism;
    }
    CHECK(mism == 0, "tuned USB report: %d of 200000 differ", mism);
    printf("tuned USB report: 200000 random outputs compared, %d differ\n", mism);
}

// 3) Tuned engine: same outputs as the reviewed c4 code for long random input sequences.
static bool SameOut(const TunedOut& a, const goldenc4::TunedOut& b) {
    return !a.rt.raw && !a.lt.raw && a.lMot == b.lMot && a.rMot == b.rMot && a.lightReset == b.lightReset &&
           a.rt.mode == b.rt.mode && a.rt.p0 == b.rt.p0 && a.rt.p1 == b.rt.p1 && a.rt.p2 == b.rt.p2 &&
           a.lt.mode == b.lt.mode && a.lt.p0 == b.lt.p0 && a.lt.p1 == b.lt.p1 && a.lt.p2 == b.lt.p2;
}
static void TestTunedEngineIdentical() {
    int mism = 0; long steps = 0;
    for (int run = 0; run < 40; ++run) {
        static TunedEngine e; static goldenc4::TunedEngine g;
        e = TunedEngine(); g = goldenc4::TunedEngine();
        uint64_t t = 10000, tick = t; uint32_t dur = 0;
        BYTE l = 0, r = 0, l2 = 0, r2 = 0;
        for (int i = 0; i < 20000; ++i, t += 2, ++steps) {
            uint32_t k = Rand() % 1000;
            if (k < 30) { l = BYTE(Rand()); tick = t; dur = (Rand() & 1) ? 0 : Rand() % 800; }
            else if (k < 60) { r = BYTE(Rand()); tick = t; }
            else if (k < 70) { l = r = 0; tick = t; }
            else if (k < 85) l2 = BYTE(Rand());
            else if (k < 100) r2 = BYTE(Rand());
            else if (k < 140 && (run & 1)) { r = (r >= 120) ? 0 : 200; tick = t; } // pulse trains
            TunedOut a = e.Step(t, l, r, l2, r2, tick, dur);
            goldenc4::TunedOut b = g.Step(t, l, r, l2, r2, tick, dur);
            if (!SameOut(a, b)) ++mism;
        }
    }
    CHECK(mism == 0, "tuned engine: %d of %ld steps differ", mism, steps);
    printf("tuned engine: %ld random steps compared, %d differ\n", steps, mism);
}

// SonyModes wiring: off = byte-identical (engine test above); on = encoded blocks.
static void TestSonyModesWiring() {
    TunedConfig saved = g_tc; g_tc.sonyModes = 1;
    static TunedEngine e; e = TunedEngine();
    uint64_t t = 10000; TunedOut o; bool gun = false;
    for (int ms = 0; ms < 1000; ms += 2) {
        BYTE r = (ms % 100) < 30 ? 200 : 0;
        o = e.Step(t + ms, 0, r, 0, 0, t + ms, 0);
        if (e.gunActive && o.rt.raw && o.rt.b[0] == 0x26 && o.rt.b[9] >= 8) gun = true;
    }
    CHECK(gun, "gunfire uses 0x26 vibration block");
    e = TunedEngine();
    o = e.Step(t, 0, 0, 100, 0, t, 0);
    CHECK(o.lt.raw && o.lt.b[0] == 0x21 && o.lt.b[1] == 0xFC && o.lt.b[2] == 0x03, "aim uses 0x21 from zone 2");
    BYTE rep[DS_MAX_REPORT_LEN];
    BuildTunedReport(rep, false, o);
    CHECK(memcmp(rep + 1 + 21, o.lt.b, 11) == 0, "raw block lands at L2 offset");
    g_tc = saved;
}

// Throttle notch: only while driving, only with Notch=1, never over gunfire.
static void TestNotch() {
    TunedConfig saved = g_tc;
    static TunedEngine e;
    uint64_t t = 10000; TunedOut o;
    // Notch=0: sustained engine rumble (driving) leaves R2 as the legacy mapping.
    e = TunedEngine();
    for (int ms = 0; ms < 1500; ms += 2) o = e.Step(t + ms, 60, 0, 0, 120, t + ms, 0);
    CHECK(!o.rt.raw, "Notch=0: no notch");
    // Notch=1: after DriveSustainMs of L>=40, R2 = single bump at zone 7, level 2.
    g_tc.notch = 1;
    e = TunedEngine();
    bool early = false;
    for (int ms = 0; ms < 1500; ms += 2) {
        o = e.Step(t + ms, 60, 0, 0, 120, t + ms, 0);
        if (ms < 500 && o.rt.raw) early = true;
    }
    CHECK(!early, "no notch before driving is detected");
    CHECK(o.rt.raw && Eq(o.rt.b, { 0x21, 0x80, 0x00, 0x00, 0x00, 0x20, 0x00, 0, 0, 0, 0 }), "notch zone 7 level 2");
    BYTE rep[DS_MAX_REPORT_LEN]; BuildTunedReport(rep, false, o);
    CHECK(memcmp(rep + 1 + 10, o.rt.b, 11) == 0, "notch lands at R2 offset");
    // Driving ends (no L rumble for > DriveHoldMs) -> notch goes.
    for (int ms = 1500; ms < 4000; ms += 2) o = e.Step(t + ms, 0, 0, 0, 0, t + ms, 0);
    CHECK(!o.rt.raw && o.rt.mode == 0x05, "notch released after driving");
    // On foot (no driving) with Notch=1: nothing.
    e = TunedEngine();
    o = e.Step(t, 0, 0, 0, 200, t, 0);
    CHECK(!o.rt.raw, "no notch on foot");
    // Custom zone/strength.
    g_tc.notchZone = 6; g_tc.notchStrength = 8; e = TunedEngine();
    for (int ms = 0; ms < 1500; ms += 2) o = e.Step(t + ms, 60, 0, 0, 120, t + ms, 0);
    CHECK(o.rt.raw && o.rt.b[1] == 0x40 && o.rt.b[2] == 0x00 && (((o.rt.b[3] | (o.rt.b[4] << 8) | (o.rt.b[5] << 16)) >> 18) & 7) == 7, "notch zone 6 level 8");
    g_tc = saved;
}

// Audio haptics prototype: ring, low-pass, synth, detector, channel placement.
static double ToneGain(double fs, double fc, double f) {
    LowPass4 lp; lp.Set(fs, fc);
    double peak = 0;
    for (int i = 0; i < int(fs); ++i) {
        float y = lp.Run(float(std::sin(6.28318530717958647692 * f * i / fs)));
        if (i > int(fs) / 2 && std::fabs(y) > peak) peak = std::fabs(y);
    }
    return 20.0 * std::log10(peak);
}
static void TestHaptics() {
    static SpscRing<8> ring;
    float in[10] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10 }, out[10] = {};
    CHECK(ring.Push(in, 10) == 8 && ring.Size() == 8, "ring holds N");
    CHECK(ring.Pop(out, 3) == 3 && out[0] == 1 && out[2] == 3, "ring pops in order");
    CHECK(ring.Push(in + 8, 2) == 2 && ring.Size() == 7, "ring wraps");
    CHECK(ring.Pop(out, 10) == 7 && out[4] == 8 && out[5] == 9 && out[6] == 10, "ring order across wrap");
    CHECK(ring.Pop(out, 1) == 0, "empty ring");

    double g100 = ToneGain(48000, 1500, 100), g1500 = ToneGain(48000, 1500, 1500), g6k = ToneGain(48000, 1500, 6000);
    CHECK(std::fabs(g100) < 0.2, "LPF passes 100 Hz (%.2f dB)", g100);
    CHECK(g1500 < -2.0 && g1500 > -4.0, "LPF -3 dB at the cutoff (%.2f dB)", g1500);
    CHECK(g6k < -40.0, "LPF cuts 6 kHz (%.2f dB)", g6k);

    HapticSynth s; float lr[2 * 480];
    s.Render(lr, 480, 48000, 0, 0, 1.0);
    double e0 = 0; for (float v : lr) e0 += v * v;
    CHECK(e0 == 0.0, "synth silent at rest");
    for (int k = 0; k < 10; ++k) s.Render(lr, 480, 48000, 200, 0, 1.0);
    double eL = 0, eR = 0; for (int i = 0; i < 480; ++i) { eL += lr[2 * i] * lr[2 * i]; eR += lr[2 * i + 1] * lr[2 * i + 1]; }
    CHECK(eL > 10.0 && eR == 0.0, "low-frequency motor -> left actuator only");
    HapticSynth b; b.Impact(48000);
    b.Render(lr, 480, 48000, 0, 0, 1.0);
    double first = 0; for (float v : lr) first += v * v;
    for (int k = 0; k < 20; ++k) b.Render(lr, 480, 48000, 0, 0, 1.0);
    double later = 0; for (float v : lr) later += v * v;
    CHECK(first > 1.0 && later < first * 0.001, "impact burst decays (%.3f -> %.6f)", first, later);
    bool bounded = true; HapticSynth z; z.Impact(48000); z.Shot(48000);
    for (int k = 0; k < 5; ++k) { z.Render(lr, 480, 48000, 255, 255, 4.0); for (float v : lr) if (v > 1.0f || v < -1.0f) bounded = false; }
    CHECK(bounded, "synth output clipped to +-1");

    HapticEventDetector d; int shots = 0, impacts = 0;
    for (int t = 0; t < 1000; t += 5) {
        int r = (t % 100) < 30 ? 200 : 0;
        int ev = d.Feed(uint64_t(t), 0, r);
        if (ev & HapticEventDetector::SHOT) ++shots;
        if (ev & HapticEventDetector::IMPACT) ++impacts;
    }
    CHECK(shots == 10, "10 shots in 1 s at 10 Hz (%d)", shots);
    HapticEventDetector d2; int imp = 0;
    for (int t = 0; t < 400; t += 5) imp += (d2.Feed(uint64_t(t), t < 200 ? 20 : 220, 0) & HapticEventDetector::IMPACT) ? 1 : 0;
    CHECK(imp == 1, "one impact for one fast rise (%d)", imp);

    CHECK(NameContainsNoCase(L"Speakers (DualSense Wireless Controller)", L"wireless controller") &&
          !NameContainsNoCase(L"Realtek Speakers", L"Wireless Controller") && !NameContainsNoCase(L"x", L""), "endpoint name match");
    float fr[3 * 4], lr2[6] = { 0.1f, 0.2f, 0.3f, 0.4f, 0.5f, 0.6f };
    PlaceOnHapticChannels(fr, lr2, 3, 4);
    CHECK(fr[0] == 0 && fr[1] == 0 && fr[2] == 0.1f && fr[3] == 0.2f && fr[10] == 0.5f && fr[11] == 0.6f, "channels 3-4 carry the actuators");

    // Report side: audioHaptics clears only the rumble-emulation bits and the motors.
    OutputOptions ah; ah.audioHaptics = true;
    BYTE a[DS_MAX_REPORT_LEN], h[DS_MAX_REPORT_LEN];
    BuildLegacyReport(a, false, 200, 180, false); BuildLegacyReport(h, false, 200, 180, false, 0, &ah);
    CHECK(h[1] == (a[1] & ~0x03) && h[3] == 0 && h[4] == 0 && memcmp(h + 5, a + 5, 43) == 0 && h[2] == a[2], "audioHaptics report bytes");
}

// The 038eb11 field run: jaxe maps the title as a jaxe-image-<hash>.dll in its
// cache folder, next to small jaxe-image DLLs the title ships, plus libxess.
static void TestFieldJaxeImage() {
    const wchar_t* kExcl = L"libxess*,amd_fidelityfx*,nvngx*,sl.*,dstorage*,d3d12*";
    const wchar_t* cache = L"C:\\Users\\123\\AppData\\Local\\jaxe\\cache\\images";
    const wchar_t* title = L"C:\\Users\\123\\AppData\\Local\\jaxe\\cache\\images\\jaxe-image-b99f876b74d4a77f.dll";
    CHECK(PathUnderDir(title, cache), "the title path is under the jaxe cache folder");
    //                name                                base               size        x64  sys   exec  exe    underJaxe jaxeCache
    ModuleEntry f[7] = {
        { L"jaxe.exe",                         0x7FF6E4A30000ull, 0x30BA000ull, true, false, true, true,  true,  false },
        { L"jaxe-image-2d3fbea0ca5034e7.dll",  0x7FFAE7360000ull, 0xDE000ull,   true, false, true, false, false, true  },
        { L"jaxe-image-45d7eba75627fecc.dll",  0x7FFAE1190000ull, 0xF4000ull,   true, false, true, false, false, true  },
        { L"jaxe-image-b99f876b74d4a77f.dll",  0x7FF9FF4A0000ull, 0xB06D000ull, true, false, true, false, false, true  },
        { L"amdxc64.dll",                      0x7FFA23210000ull, 0x878C000ull, true, true,  true, false, false, false },
        { L"libxess.dll",                      0x7FF9F8E10000ull, 0x4A3B000ull, true, false, true, false, true,  false },
        { L"amd_fidelityfx_upscaler_dx12.dll", 0x7FFA0D3B0000ull, 0x36FF000ull, true, false, true, false, true,  false },
    };
    TitleRules o; // the old ini: Module=game_scarlett_master.exe, ImageSize=0xB06C200, no BuildHash key (default)
    o.want = L"game_scarlett_master.exe"; o.imageSize = 0xB06C200; o.selfName = L"DualSenseBridge.asi";
    o.excludeList = kExcl; o.applyRva = 0xC16250; o.slotRva = 0x65F1CF0; o.buildHash = L"b99f876b74d4a77f";
    o.allowFallback = false;
    TitlePick pk;
    int i = SelectTitleModule(f, 7, o, &pk);
    CHECK(i == 3 && pk.how == TITLE_BY_NAME && pk.byHash, "old ini: the jaxe-image dll is chosen at once via the default BuildHash (i=%d)", i);
    o.buildHash = L""; // even with no BuildHash at all
    i = SelectTitleModule(f, 7, o, &pk);
    CHECK(i == -1, "old ini, no BuildHash: nothing during the prefer-name window (i=%d)", i);
    o.allowFallback = true;
    i = SelectTitleModule(f, 7, o, &pk);
    CHECK(i == 3 && pk.how == TITLE_BY_SIZE, "old ini, no BuildHash: chosen by fallback after the window (i=%d how=%d)", i, pk.how);
    CHECK(FallbackReject(f[3], o) == REJ_NONE && FallbackReject(f[5], o) == REJ_EXCLUDED && FallbackReject(f[4], o) == REJ_EXCLUDED,
          "fallback: jaxe-image accepted, libxess and the system amdxc64 rejected");
    ModuleEntry c = f[3]; c.underJaxe = true; c.system = true; c.name = L"libxess_cached.dll";
    CHECK(FallbackReject(c, o) == REJ_NONE, "a module in jaxe's cache folder is never excluded (jaxe folder, system, FallbackExclude)");
    c.jaxeCache = false;
    CHECK(FallbackReject(c, o) == REJ_EXCLUDED, "...the same module outside the cache would be");

    TitleRules d; // the new defaults
    d.want = L"jaxe-image-*.dll;game_scarlett_master.exe"; d.buildHash = L"b99f876b74d4a77f"; d.imageSize = 0;
    d.selfName = L"DualSenseBridge.asi"; d.excludeList = kExcl; d.applyRva = 0xC16250; d.slotRva = 0x65F1CF0; d.allowFallback = false;
    i = SelectTitleModule(f, 7, d, &pk);
    CHECK(i == 3 && pk.how == TITLE_BY_NAME && pk.byHash && pk.nameMatches == 1 && pk.nameRejected == 2,
          "new defaults: chosen by name at once; the small jaxe-image DLLs fail the hint fit (i=%d m=%d r=%d)", i, pk.nameMatches, pk.nameRejected);
    CHECK(NamedReject(f[1], d) == REJ_HINTS, "a glob match is still subject to the hint fit");
    d.buildHash = L"0000000000000000"; // another build: no name has the prefix
    ModuleEntry g[8]; for (int k = 0; k < 7; ++k) g[k] = f[k];
    g[7] = { L"jaxe-image-aaaaaaaaaaaaaaaa.dll", 0x7FF900000000ull, 0x7000000ull, true, false, true, false, false, true };
    i = SelectTitleModule(g, 8, d, &pk);
    CHECK(i == 3 && pk.nameMatches == 2 && !pk.byHash, "several fitting jaxe-images, no hash: the larger fitting one, count reported (i=%d m=%d)", i, pk.nameMatches);
    g[7].size = 0xC000000;
    i = SelectTitleModule(g, 8, d, &pk);
    CHECK(i == 7, "...the larger fitting image wins (i=%d)", i);
    d.buildHash = L"B99F876B74D4A77F";
    i = SelectTitleModule(g, 8, d, &pk);
    CHECK(i == 3 && pk.byHash, "BuildHash (case-insensitive) beats a larger match (i=%d)", i);
    d.want = L"game_scarlett_master.exe;jaxe-image-*.dll"; d.buildHash = L"";
    g[7].name = L"Game_Scarlett_Master.exe";
    i = SelectTitleModule(g, 8, d, &pk);
    CHECK(i == 7, "without a hash, the earlier pattern wins (i=%d)", i);
    CHECK(NamePatternIndex(L"jaxe-image-x.dll", L"a.exe; jaxe-image-*.dll") == 1 && NamePatternIndex(L"b.exe", L"a.exe;jaxe-image-*.dll") == -1 &&
          NamePatternIndex(L"A.EXE", L"a.exe") == 0, "pattern index");
}

// Title-module selection: Module name first, then the largest big x64 module.
static void TestTitleSelection() {
    CHECK(ImageSizeAccepts(0, 0x1234) && ImageSizeAccepts(0xB06C000, 0xB06C000) && !ImageSizeAccepts(0xB06C000, 0xB06B000) &&
          ImageSizeAccepts(0xB06C200, 0xB06C000) && ImageSizeAccepts(0xB06C200, 0xB06D000) && ImageSizeAccepts(0xB06C200, 0xB07C200) &&
          !ImageSizeAccepts(0xB06C200, 0xB07D000) && ImageSizeAccepts(0xB06C200, 0xB05C200) && !ImageSizeAccepts(0xB06C200, 0xB05B000) &&
          !ImageSizeAccepts(0xB06C200, 0x4000000),
          "ImageSize: 0 = any, page-aligned = exact, otherwise +-64 KiB (old default 0xB06C200 accepts the real 0xB06D000)");
    CHECK(EqualNoCase(L"GAME_Scarlett_Master.EXE", L"game_scarlett_master.exe") && !EqualNoCase(L"game.exe", L"game.ex"),
          "case-insensitive name match");
    CHECK(EqualNoCase(PathFileName(L"D:\\jaxe\\data\\game_scarlett_master.exe"), L"game_scarlett_master.exe") &&
          EqualNoCase(PathFileName(L"plain.dll"), L"plain.dll"), "file name from path");
    CHECK(PathUnderDir(L"C:\\WINDOWS\\System32\\ntdll.dll", L"C:\\Windows") && PathUnderDir(L"c:/windows/x.dll", L"C:\\Windows\\") &&
          !PathUnderDir(L"C:\\WindowsApps\\x.dll", L"C:\\Windows") && !PathUnderDir(L"D:\\jaxe\\x.dll", L"C:\\Windows"),
          "system directory test");

    const wchar_t* kExcl = L"libxess*,amd_fidelityfx*,nvngx*,sl.*,dstorage*,d3d12*";
    TitleRules R; R.want = L"game_scarlett_master.exe"; R.selfName = L"DualSenseBridge.asi"; R.excludeList = kExcl;
    ModuleEntry m[6];
    m[0] = { L"jaxe.exe",                 0x7FF600000000ull, 0x09000000ull, true, false }; // big, but jaxe
    m[1] = { L"ntdll.dll",                0x7FFA00000000ull, 0x0C000000ull, true, true  }; // big, but system
    m[2] = { L"SDL3.dll",                 0x7FF900000000ull, 0x05000000ull, true, false };
    m[3] = { L"DualSenseBridge.asi",      0x7FF800000000ull, 0x05000000ull, true, false };
    m[4] = { L"Game_Scarlett_Master.exe", 0x140000000ull,    0x0B06C000ull, true, false, true, true };
    m[5] = { L"bigother.dll",             0x180000000ull,    0x06000000ull, true, false };
    int how = -1, rej = -1;
    int i = SelectTitleModule(m, 6, R, &how, &rej);
    CHECK(i == 4 && how == TITLE_BY_NAME && rej == 0, "Module name wins (i=%d how=%d)", i, how);
    R.imageSize = 0xB06C200;
    i = SelectTitleModule(m, 6, R, &how, &rej);
    CHECK(i == 4 && how == TITLE_BY_NAME, "jaxe's IMAGE_MAX as ImageSize is an upper bound and still matches");
    R.imageSize = 0x6000100;
    i = SelectTitleModule(m, 6, R, &how, &rej);
    CHECK(i == 5 && how == TITLE_BY_SIZE && rej == 1, "name rejected by the ImageSize tolerance falls back (i=%d rej=%d)", i, rej);
    R.imageSize = 0; R.want = L"other.exe";
    i = SelectTitleModule(m, 6, R, &how, &rej);
    CHECK(i == 4 && how == TITLE_BY_SIZE, "no name match: .exe over the larger-or-equal dll (i=%d)", i);
    R.want = L"game_scarlett_master.exe";
    m[4].x64 = false;
    i = SelectTitleModule(m, 6, R, &how, &rej);
    CHECK(i == 5 && rej == 1, "non-x64 module never picked (i=%d)", i);
    m[5].size = 0x3FFF000;
    i = SelectTitleModule(m, 6, R, &how, &rej);
    CHECK(i == -1 && how == 0, "excluded / small modules only: none (i=%d)", i);
    m[4].x64 = true; m[5].size = 0x06000000ull; m[3].size = 0x0F000000ull;
    R.want = L""; R.selfName = L"dualsensebridge.ASI";
    i = SelectTitleModule(m, 6, R, &how, &rej);
    CHECK(i == 4, "our own .asi is excluded case-insensitively (i=%d)", i);
    R.want = L"jaxe.exe";
    i = SelectTitleModule(m, 6, R, &how, &rej);
    CHECK(i == 0 && how == TITLE_BY_NAME, "an explicit Module name may name an excluded module");

    // Fallback rules. The field case: libxess.dll, 0x4A3B000, under bin\xess.
    R = TitleRules(); R.want = L"game_scarlett_master.exe"; R.selfName = L"DualSenseBridge.asi"; R.excludeList = kExcl;
    R.imageSize = 0xB06C200; R.applyRva = 0xC16250; R.slotRva = 0x65F1CF0;
    ModuleEntry xe = { L"libxess.dll", 0x7FF9F8E10000ull, 0x4A3B000ull, true, false, true, false, true };
    CHECK(FallbackReject(xe, R) == REJ_EXCLUDED, "field case: libxess under bin\\xess is rejected as excluded");
    xe.underJaxe = false; R.excludeList = L"";
    CHECK(FallbackReject(xe, R) == REJ_IMAGESIZE, "libxess, not under jaxe and not on the list: refused by the old ImageSize");
    R.imageSize = 0;
    CHECK(FallbackReject(xe, R) == REJ_HINTS, "libxess, not under jaxe and not on the list: still rejected, hints do not fit");
    R.applyRva = 0; R.slotRva = 0;
    CHECK(FallbackReject(xe, R) == REJ_NONE, "libxess would pass with no checks at all (proves each check does the work)");
    R.excludeList = kExcl;
    CHECK(FallbackReject(xe, R) == REJ_EXCLUDED, "...and the middleware list alone rejects it");
    xe.underJaxe = true; R.excludeList = L"";
    CHECK(FallbackReject(xe, R) == REJ_EXCLUDED, "...and so does the jaxe folder alone");
    ModuleEntry t = { L"title.exe", 0x140000000ull, 0xB06C000ull, true, false, true, true, false };
    R.applyRva = 0xC16250; R.slotRva = 0x65F1CF0;
    CHECK(FallbackReject(t, R) == REJ_NONE, "a real-looking title passes every check");
    t.hasExec = false; CHECK(FallbackReject(t, R) == REJ_NO_EXEC, "no executable section: rejected"); t.hasExec = true;
    t.x64 = false; CHECK(FallbackReject(t, R) == REJ_NOT_X64, "not x64: rejected"); t.x64 = true;
    t.size = 0x3000000; CHECK(FallbackReject(t, R) == REJ_TOO_SMALL, "under 64 MiB: rejected"); t.size = 0xB06C000;
    R.imageSize = 0xA000000; CHECK(FallbackReject(t, R) == REJ_IMAGESIZE, "exact page-aligned ImageSize mismatch: rejected"); R.imageSize = 0;
    // A fallback never wins while the named module is still preferred.
    ModuleEntry list[3] = { xe, t, { L"other.dll", 0x180000000ull, 0xB06D000ull, true, false, true, false, false } };
    R.allowFallback = false;
    CHECK(SelectTitleModule(list, 3, R, &how, &rej) == -1, "no fallback during the prefer-name window");
    R.allowFallback = true;
    i = SelectTitleModule(list, 3, R, &how, &rej);
    CHECK(i == 1 && how == TITLE_BY_SIZE, ".exe preferred over a larger .dll (i=%d)", i);
    R.excludeList = kExcl; list[1].name = L"nvngx_dlss.dll"; // middleware name
    i = SelectTitleModule(list, 3, R, &how, &rej);
    CHECK(i == 2, "list-excluded title skipped, next valid one chosen (i=%d)", i);
    list[2].size = 0x5000000; // too big for the hints? no: fits, but check the hint boundary
    R.slotRva = 0x6000000;
    i = SelectTitleModule(list, 3, R, &how, &rej);
    CHECK(i == -1, "hints that do not fit reject every candidate (i=%d)", i);
    CHECK(GlobMatchNoCase(L"libxess*", L"LibXess.dll") && GlobMatchNoCase(L"sl.*", L"sl.interposer.dll") &&
          !GlobMatchNoCase(L"sl.*", L"slx.dll") && GlobMatchNoCase(L"d3d12*", L"D3D12Core.dll") && GlobMatchNoCase(L"a?c", L"abc") &&
          !GlobMatchNoCase(L"a?c", L"ac") && GlobMatchNoCase(L"*", L"x") && !GlobMatchNoCase(L"abc", L"abcd"), "glob matching");
    TestFieldJaxeImage();
    CHECK(NameInList(L"nvngx_dlssg.dll", L"libxess*, nvngx* ;dstorage*") && !NameInList(L"game.exe", L"libxess*,nvngx*") &&
          !NameInList(L"game.exe", L"") && NameInList(L"dstorage.dll", L" dstorage* "), "exclude list parsing");

    int out[8];
    int k = LargestModules(m, 6, 16ull << 20, out, 3);
    CHECK(k == 3 && out[0] == 3 && out[1] == 1 && out[2] == 4, "largest modules listed in order (%d %d %d)", out[0], out[1], out[2]);
    k = LargestModules(m, 6, 16ull << 20, out, 8);
    CHECK(k == 6 && m[out[5]].size <= m[out[4]].size, "all big modules listed when room");
    CHECK(RvaHintsFit(0xB06C000, 0xC16250, 0x65F1CF0) && !RvaHintsFit(0x5000000, 0xC16250, 0x65F1CF0) &&
          !RvaHintsFit(0x100000, 0xC16250, 0) && RvaHintsFit(0x65F1CF8, 0xC16250, 0x65F1CF0) && !RvaHintsFit(0x65F1CF4, 0xC16250, 0x65F1CF0),
          "RVA hints must fit SizeOfImage");
}

// ImageIdentity over a synthetic mapped image.
struct FakeImg { std::vector<unsigned char> b; };
static bool FakeRead(void* ctx, uint32_t rva, void* dst, size_t n) {
    FakeImg* f = static_cast<FakeImg*>(ctx);
    if (uint64_t(rva) + n > f->b.size()) return false;
    memcpy(dst, f->b.data() + rva, n); return true;
}
static void TestImageIdentity() {
    FakeImg f; f.b.assign(0x2000, 0);
    auto w32 = [&](size_t o, uint32_t v) { memcpy(&f.b[o], &v, 4); };
    w32(0x3C, 0x80); f.b[0x80] = 'P'; f.b[0x81] = 'E';
    size_t dirs = 0x80 + 24 + 112;
    w32(dirs + 6 * 8, 0x1000); w32(dirs + 6 * 8 + 4, 28);          // debug dir
    w32(0x1000 + 12, 2); w32(0x1000 + 16, 64); w32(0x1000 + 20, 0x1100);
    memcpy(&f.b[0x1100], "RSDS", 4); strcpy(reinterpret_cast<char*>(&f.b[0x1100 + 24]), "D:\\x\\game_scarlett_master.pdb");
    char out[64];
    CHECK(ImageIdentity(FakeRead, &f, 0x2000, out, sizeof(out)) == 1 && strcmp(out, "D:\\x\\game_scarlett_master.pdb") == 0, "PDB name from the debug directory (%s)", out);
    w32(dirs + 6 * 8, 0); w32(dirs, 0x1200); w32(dirs + 4, 40);    // export dir only
    w32(0x1200 + 12, 0x1300); strcpy(reinterpret_cast<char*>(&f.b[0x1300]), "title.dll");
    CHECK(ImageIdentity(FakeRead, &f, 0x2000, out, sizeof(out)) == 2 && strcmp(out, "title.dll") == 0, "export name fallback (%s)", out);
    w32(dirs, 0);
    CHECK(ImageIdentity(FakeRead, &f, 0x2000, out, sizeof(out)) == 0 && out[0] == 0, "no names: 0");
    w32(0x3C, 0x5000);
    CHECK(ImageIdentity(FakeRead, &f, 0x2000, out, sizeof(out)) == 0, "bad e_lfanew: 0, no crash");
    CHECK(ImageIdentity(FakeRead, &f, 0x2000, out, 0) == 0, "zero capacity: 0");
}

// The 038eb11 field samples (GTA6 1.0.2.1 under jaxe): every object reported kind 0,
// side (+8) 0 or 1, and two shapes of the 16 bytes at +0x10.
static GameEffect FieldFx(uint32_t side, int kind, std::initializer_list<unsigned> bytes) {
    GameEffect e; e.target = side; e.kind = kind; int i = 0;
    for (unsigned b : bytes) e.v[i++] = BYTE(b);
    return e;
}
static void TestFieldEffects() {
    // Shape 1: v=00 00 XX 3E/3F 72 00 00 00 02 00 00 00 02 00 00 00: a float level (0.3-0.86) then small ints.
    GameEffect a = FieldFx(0, 0, { 0x00, 0x00, 0x99, 0x3E, 0x72, 0, 0, 0, 0x02, 0, 0, 0, 0x02, 0, 0, 0 });
    GameEffect b = FieldFx(0, 0, { 0x00, 0x00, 0x58, 0x3F, 0x72, 0, 0, 0, 0x02, 0, 0, 0, 0x02, 0, 0, 0 });
    // The first logged line: all-zero level, +0x14 = 0x0201.
    GameEffect z = FieldFx(0, 0, { 0, 0, 0, 0, 0x01, 0x02, 0, 0, 0x02, 0, 0, 0, 0x02, 0, 0, 0 });
    // Shape 2: v=00 00 XX 3C/3D/3E FA 7F 00 00 90 0A A9 05 FA 7F 00 00 with side 1: two DLL pointers, not floats.
    GameEffect p = FieldFx(1, 0, { 0x00, 0x00, 0xA0, 0x3C, 0xFA, 0x7F, 0, 0, 0x90, 0x0A, 0xA9, 0x05, 0xFA, 0x7F, 0, 0 });
    float fa, fb; memcpy(&fa, a.v, 4); memcpy(&fb, b.v, 4);
    CHECK(fa > 0.29f && fa < 0.31f && fb > 0.83f && fb < 0.87f, "bytes 2-3 are the top half of a full f32 at +0x10 (%.3f, %.3f)", double(fa), double(fb));
    CHECK(!ParamsLookLikePointers(a.v) && !ParamsLookLikePointers(b.v) && !ParamsLookLikePointers(z.v) && ParamsLookLikePointers(p.v),
          "bytes 4-7 of shape 2 hold an address half, those of shape 1 and the first line do not");
    GameOverlay ov; BYTE ref[11];
    CHECK(ApplyGameEffect(ov, a, GFX_LAYOUT_FLOATS, true, true) == GFX_TRIGGER && ov.ltSet && !ov.rtSet, "floats: shape 1 side 0 -> a left-trigger vibration");
    EncodeVibration(ref, 0, LevelFrom01(fa), 30 + int(fa * 40.0f + 0.5f)); CHECK(memcmp(ov.lt, ref, 11) == 0 && ov.lt[0] == 0x26, "floats: level %.3f -> vibration bytes", double(fa));
    CHECK(ApplyGameEffect(ov, b, GFX_LAYOUT_FLOATS, true, true) == GFX_TRIGGER, "floats: the 0.86 level decodes");
    // Shape 2 is a level object too: its +0x14.. bytes are stack padding. The 0.0195 level here is under the rumble floor.
    CHECK(ApplyGameEffect(ov, p, GFX_LAYOUT_FLOATS, true, true) == GFX_IGNORED && !ov.rtSet, "floats: shape 2 with a 0.02 level is below the floor");
    CHECK(ApplyGameEffect(ov, z, GFX_LAYOUT_FLOATS, true, true) == GFX_TRIGGER && ov.lt[0] == 0x05, "floats: a zero level after a left pulse ends it");
    // The old default: Layout=bytes only knows sides 2/3/4, so every field object was unknown/ignored.
    GameOverlay ob;
    CHECK(ApplyGameEffect(ob, a, GFX_LAYOUT_BYTES, true, true) == GFX_UNKNOWN && ApplyGameEffect(ob, p, GFX_LAYOUT_BYTES, true, true) == GFX_UNKNOWN &&
          !ob.ltSet && !ob.rtSet, "bytes layout: the field samples (side 0/1) decode to nothing");
    CHECK(ApplyGameEffect(ob, a, GFX_LAYOUT_FLOATS, false, true) == GFX_IGNORED, "Triggers=0 still ignores everything");
}

// The 7de9b87 field run (run-7de9b87.log, USB, GTA6 1.0.2.1 under jaxe): the adaptive
// classes carry byte parameters on sides 2 / 3, and the rumble levels (kind 0, sides
// 0 / 1) have stale-stack padding at +0x14.. on the right side. Line numbers are the log's.
static GameEffect FieldFx16(uint32_t side, int kind, const char* hex) {
    GameEffect e; e.target = side; e.kind = kind;
    for (int i = 0; i < 16; ++i) { unsigned b = 0; sscanf(hex + i * 3, "%2x", &b); e.v[i] = BYTE(b); }
    return e;
}
static void TestFieldAuto() {
    GameOverlay ov; BYTE ref[11];
    auto Apply = [&](const GameEffect& e) { return ApplyGameEffect(ov, e, GFX_LAYOUT_AUTO, true, true); };
    // line 161: kind 7 on L2, ten zone strengths 1 1 1 1 1 1 1 1 2 1 (+ 0x50 trailing flag)
    CHECK(Apply(FieldFx16(2, 7, "01 01 01 01 01 01 01 01 02 01 50 00 00 00 00 00")) == GFX_TRIGGER && ov.ltSet && !ov.rtSet, "line 161: kind 7 on L2 is a multi-position feedback");
    { BYTE s[10] = { 1, 1, 1, 1, 1, 1, 1, 1, 2, 1 }; EncodeMultiFeedback(ref, s); }
    CHECK(memcmp(ov.lt, ref, 11) == 0 && ov.lt[0] == 0x21, "line 161: feedback bytes (mode 0x21, 10 zones)");
    // line 162: kind 4 on R2, 02 03 02 then stack garbage: weapon zones 2-3 strength 2
    CHECK(Apply(FieldFx16(3, 4, "02 03 02 FF F9 7F 00 00 18 E9 0F 9B B1 00 00 00")) == GFX_TRIGGER && ov.rtSet, "line 162: kind 4 on R2 decodes");
    EncodeWeapon(ref, 2, 3, 2); CHECK(memcmp(ov.rt, ref, 11) == 0 && ov.rt[0] == 0x25, "line 162: weapon 2-3 strength 2 (mode 0x25)");
    // lines 1453/1454: kind 2 with pointer garbage in the parameters = off
    CHECK(Apply(FieldFx16(2, 2, "E8 ED 1F 9B B1 00 00 00 00 00 00 00 00 00 00 00")) == GFX_TRIGGER && ov.lt[0] == 0x05, "line 1453: kind 2 on L2 = off");
    CHECK(Apply(FieldFx16(3, 2, "E8 ED 1F 9B B1 00 00 00 00 00 00 00 00 00 00 00")) == GFX_TRIGGER && ov.rt[0] == 0x05, "line 1454: kind 2 on R2 = off");
    // lines 3498 / 2540: kind 7 with the lower zones off
    CHECK(Apply(FieldFx16(2, 7, "00 00 00 00 00 00 02 03 02 02 50 00 00 00 00 00")) == GFX_TRIGGER, "line 3498: kind 7 zones 6-9 = 2 3 2 2");
    { BYTE s[10] = { 0, 0, 0, 0, 0, 0, 2, 3, 2, 2 }; EncodeMultiFeedback(ref, s); } CHECK(memcmp(ov.lt, ref, 11) == 0 && ov.lt[1] == 0xC0 && ov.lt[2] == 0x03, "line 3498: zone mask 0x03C0");
    // line 4687: kind 3 on R2: feedback from zone 0, strength 1; line 5665: strength 0 = off
    CHECK(Apply(FieldFx16(3, 3, "00 01 50 00 00 00 00 00 98 EE DF 9A B1 00 00 00")) == GFX_TRIGGER, "line 4687: kind 3 on R2");
    EncodeFeedback(ref, 0, 1); CHECK(memcmp(ov.rt, ref, 11) == 0 && ov.rt[0] == 0x21 && ov.rt[1] == 0xFF && ov.rt[2] == 0x03, "line 4687: feedback from zone 0, strength 1");
    CHECK(Apply(FieldFx16(3, 3, "00 00 51 00 00 00 00 00 98 EE DF 9A B1 00 00 00")) == GFX_TRIGGER && ov.rt[0] == 0x05, "line 5665: kind 3 strength 0 = off");
    // Rumble levels: line 348 (left 0.402) and 349 (right 0.391, shape 2 with the padding 7FFA).
    GameOverlay rv;
    auto ApplyR = [&](const GameEffect& e) { return ApplyGameEffect(rv, e, GFX_LAYOUT_AUTO, true, true); };
    CHECK(ApplyR(FieldFx16(0, 0, "00 00 CE 3E B1 00 00 00 02 00 00 00 02 00 00 00")) == GFX_TRIGGER && rv.ltSet && !rv.rtSet, "line 348: left level 0.402");
    { BYTE s[10]; for (auto& x : s) x = 3; EncodeZones(ref, TRIG_VIBRATION, s, 46); }
    CHECK(memcmp(rv.lt, ref, 11) == 0 && Eq(rv.lt, { 0x26, 0xFF, 0x03, 0x92, 0x24, 0x49, 0x12, 0x00, 0x00, 0x2E, 0x00 }), "line 348: out=26 FF 03 92 24 49 12 00 00 2E 00 as the dry run logged");
    CHECK(ApplyR(FieldFx16(1, 0, "00 00 C8 3E FA 7F 00 00 90 0A A9 05 FA 7F 00 00")) == GFX_TRIGGER && rv.rtSet && rv.rt[0] == 0x26, "line 349: right level 0.391 (shape 2) decodes");
    CHECK(ApplyR(FieldFx16(0, 0, "00 00 00 00 B1 00 00 00 02 00 00 00 02 00 00 00")) == GFX_TRIGGER && rv.lt[0] == 0x05, "line 350: left level 0 ends the pulse");
    CHECK(ApplyR(FieldFx16(1, 0, "00 00 30 3D FA 7F 00 00 90 0A A9 05 FA 7F 00 00")) == GFX_TRIGGER && rv.rt[0] == 0x05, "line 351: right level 0.043 is under the floor, ends the pulse");
    // A rumble pulse sits over the adaptive effect and gives it back afterwards.
    GameOverlay mix;
    ApplyGameEffect(mix, FieldFx16(3, 4, "02 03 02 FF F9 7F 00 00 18 E9 0F 9B B1 00 00 00"), GFX_LAYOUT_AUTO, true, true);
    BYTE weapon[11]; memcpy(weapon, mix.rt, 11);
    ApplyGameEffect(mix, FieldFx16(1, 0, "00 00 C8 3E FA 7F 00 00 90 0A A9 05 FA 7F 00 00"), GFX_LAYOUT_AUTO, true, true);
    CHECK(mix.rt[0] == 0x26, "a rumble pulse overrides the weapon effect");
    ApplyGameEffect(mix, FieldFx16(1, 0, "00 00 00 00 FA 7F 00 00 90 0A A9 05 FA 7F 00 00"), GFX_LAYOUT_AUTO, true, true);
    CHECK(memcmp(mix.rt, weapon, 11) == 0, "after the pulse the weapon effect is back");
    // Auto layout knows nothing of floats for the adaptive kinds, and side 0/1 of other kinds is unknown.
    GameOverlay un;
    CHECK(ApplyGameEffect(un, FieldFx16(1, 7, "00 00 C8 3E 00 00 00 00 00 00 00 00 00 00 00 00"), GFX_LAYOUT_AUTO, true, true) == GFX_UNKNOWN && !un.rtSet, "auto: kind 7 on side 1 is unknown");
    CHECK(ApplyGameEffect(un, FieldFx16(2, 0, "00 00 C8 3E 00 00 00 00 00 00 00 00 00 00 00 00"), GFX_LAYOUT_AUTO, true, true) == GFX_UNKNOWN, "auto: a level on side 2 is unknown");
    CHECK(ApplyGameEffect(un, FieldFx16(0, 0, "00 00 C8 3E 00 00 00 00 00 00 00 00 00 00 00 00"), GFX_LAYOUT_AUTO, false, true) == GFX_IGNORED && !un.ltSet, "auto: Triggers=0 ignores");
    // A level of exactly the floor is applied, just under is not; NaN and > 1 refused.
    GameOverlay lv; float f = RUMBLE_MIN_LEVEL; GameEffect e; e.kind = 0; e.target = 0; memcpy(e.v, &f, 4);
    CHECK(ApplyGameEffect(lv, e, GFX_LAYOUT_AUTO, true, true) == GFX_TRIGGER, "level at the floor is applied");
    f = 0.099f; memcpy(e.v, &f, 4);
    CHECK(ApplyGameEffect(lv, e, GFX_LAYOUT_AUTO, true, true) == GFX_TRIGGER && lv.lt[0] == 0x05, "level just under the floor ends it");
    f = 1.5f; memcpy(e.v, &f, 4);
    CHECK(ApplyGameEffect(lv, e, GFX_LAYOUT_AUTO, true, true) == GFX_REFUSED, "level above 1 refused");
}

// 18) DisableJaxeNative: ini lookup, the pure env plan and the one log line.
static int IniInt(const char* text, const char* sec, const char* key, int def = 1) { return IniLookupInt(text, strlen(text), sec, key, def, 0, 1); }
static void TestJaxeNative() {
    // INI lookup: default when the file, section, key or a number is missing.
    CHECK(IniInt("", "General", "DisableJaxeNative") == 1, "empty ini: default 1");
    CHECK(IniInt("", "General", "DisableJaxeNative", 0) == 0, "empty ini: caller's default");
    CHECK(IniInt("[General]\nDisableJaxeNative=0\n", "General", "DisableJaxeNative") == 0, "explicit 0");
    CHECK(IniInt("[General]\r\nDisableJaxeNative=0\r\n", "General", "DisableJaxeNative") == 0, "CRLF");
    CHECK(IniInt("[General]\rDisableJaxeNative=0\r", "General", "DisableJaxeNative") == 0, "bare CR");
    CHECK(IniInt("[General]\nDisableJaxeNative=1", "General", "DisableJaxeNative", 0) == 1, "no final newline");
    CHECK(IniInt("[general]\n  disablejaxenative  =  0 \n", "General", "DisableJaxeNative") == 0, "case and spaces");
    CHECK(IniInt("\xEF\xBB\xBF[General]\nDisableJaxeNative=0\n", "General", "DisableJaxeNative") == 0, "UTF-8 BOM");
    CHECK(IniInt("[General]\n; DisableJaxeNative=0\n# DisableJaxeNative=0\n", "General", "DisableJaxeNative") == 1, "commented key is ignored");
    CHECK(IniInt("[Debug]\nDisableJaxeNative=0\n[General]\nWriteRetry=1\n", "General", "DisableJaxeNative") == 1, "same key in another section is ignored");
    CHECK(IniInt("[General]\nWriteRetry=1\n[Debug]\nDisableJaxeNative=0\n", "General", "DisableJaxeNative") == 1, "key after the section ended is ignored");
    CHECK(IniInt("[Gen]\nDisableJaxeNative=0\n", "General", "DisableJaxeNative") == 1, "section name must match whole");
    CHECK(IniInt("[General]\nDisableJaxeNativeX=0\n", "General", "DisableJaxeNative") == 1, "key must match whole");
    CHECK(IniInt("[General]\nXDisableJaxeNative=0\n", "General", "DisableJaxeNative") == 1, "key prefix does not match");
    CHECK(IniInt("[General]\nDisableJaxeNative=\n", "General", "DisableJaxeNative") == 1, "empty value: default");
    CHECK(IniInt("[General]\nDisableJaxeNative=yes\n", "General", "DisableJaxeNative") == 1, "not a number: default");
    CHECK(IniInt("[General]\nDisableJaxeNative=0 ; off\n", "General", "DisableJaxeNative") == 0, "digits then junk: like GetPrivateProfileInt");
    CHECK(IniInt("[General]\nDisableJaxeNative=7\n", "General", "DisableJaxeNative") == 1, "clamped to hi");
    CHECK(IniInt("[General]\nDisableJaxeNative=-3\n", "General", "DisableJaxeNative") == 0, "clamped to lo");
    CHECK(IniInt("[General]\nDisableJaxeNative=0\nDisableJaxeNative=1\n", "General", "DisableJaxeNative") == 0, "first one wins");
    CHECK(IniLookupInt(nullptr, 0, "General", "k", 5, 0, 9) == 5, "null text: default");
    // The shipped ini says 1 and parses as 1.
    {
        const char* shipped = "; c\r\n[General]\r\nprofile=legacy\r\nDisableJaxeNative=1\r\n\r\n[Lightbar]\r\nMode=legacy\r\n";
        CHECK(IniInt(shipped, "General", "DisableJaxeNative", 0) == 1, "shipped ini value");
    }
    // UTF-16 LE ini (Notepad "Unicode"): narrowed in place, then read.
    {
        const char* ascii = "[General]\r\nDisableJaxeNative=0\r\n";
        std::vector<char> w; w.push_back(char(0xFF)); w.push_back(char(0xFE));
        for (const char* c = ascii; *c; ++c) { w.push_back(*c); w.push_back(0); }
        w.push_back(char(0xE9)); w.push_back(0x00); // a non-ASCII character is '?'
        size_t n = IniNarrowUtf16(w.data(), w.size());
        CHECK(n == strlen(ascii) + 1 && w[n - 1] == '?', "UTF-16 narrowed (%zu)", n);
        CHECK(IniLookupInt(w.data(), n, "General", "DisableJaxeNative", 1, 0, 1) == 0, "UTF-16 ini read");
        char plain[] = "[General]\n";
        CHECK(IniNarrowUtf16(plain, strlen(plain)) == strlen(plain), "plain text is left alone");
    }

    // Jaxe's own parse of an off switch.
    CHECK(JaxeSwitchIsOff(L"0") && JaxeSwitchIsOff(L" off ") && JaxeSwitchIsOff(L"FALSE") && JaxeSwitchIsOff(L"No") && JaxeSwitchIsOff(L"0\r"), "off spellings");
    CHECK(!JaxeSwitchIsOff(nullptr) && !JaxeSwitchIsOff(L"") && !JaxeSwitchIsOff(L"1") && !JaxeSwitchIsOff(L"2") && !JaxeSwitchIsOff(L"on") && !JaxeSwitchIsOff(L"00"), "not off");

    // JAXE_SDL_PATH: only the launcher's no-sdl folder is cleared.
    CHECK(JaxeSdlPathIsLauncherStub(L"C:\\jaxe\\bin\\no-sdl"), "launcher stub");
    CHECK(JaxeSdlPathIsLauncherStub(L"C:\\jaxe\\bin\\No-SDL\\"), "case and trailing slash");
    CHECK(JaxeSdlPathIsLauncherStub(L"C:/jaxe/bin/no-sdl"), "forward slashes");
    CHECK(JaxeSdlPathIsLauncherStub(L"no-sdl"), "bare name");
    CHECK(!JaxeSdlPathIsLauncherStub(L"C:\\jaxe\\bin"), "jaxe's own bin folder is not the stub");
    CHECK(!JaxeSdlPathIsLauncherStub(L"D:\\tools\\sdl3"), "a custom SDL folder is not the stub");
    CHECK(!JaxeSdlPathIsLauncherStub(L"C:\\x\\my-no-sdl"), "name must be exactly no-sdl");
    CHECK(!JaxeSdlPathIsLauncherStub(L"C:\\x\\no-sdl\\sub"), "only the last component counts");
    CHECK(!JaxeSdlPathIsLauncherStub(L"") && !JaxeSdlPathIsLauncherStub(nullptr), "empty and null");

    // The plan.
    JaxeNativePlan p = PlanJaxeNativeEnv(false, nullptr, nullptr, L"C:\\jaxe\\bin\\no-sdl");
    CHECK(!p.enabled && p.triggers == JENV_KEEP && p.haptics == JENV_KEEP && p.sdlPath == JENV_KEEP, "disabled: nothing changes");
    p = PlanJaxeNativeEnv(true, nullptr, nullptr, nullptr);
    CHECK(p.enabled && p.triggers == JENV_SET_OFF && p.haptics == JENV_SET_OFF && p.sdlPath == JENV_KEEP, "all unset: both switches set, nothing to clear");
    p = PlanJaxeNativeEnv(true, L"1", nullptr, L"C:\\jaxe\\bin\\no-sdl");
    CHECK(p.triggers == JENV_SET_OFF && p.haptics == JENV_SET_OFF && p.sdlPath == JENV_CLEAR, "12.10.x launcher with a DualSense: set, set, clear");
    p = PlanJaxeNativeEnv(true, L"0", L"off", nullptr);
    CHECK(p.triggers == JENV_KEEP && p.haptics == JENV_KEEP && p.sdlPath == JENV_KEEP, "already off: left as they are");
    p = PlanJaxeNativeEnv(true, L"2", L"3", L"D:\\my\\sdl");
    CHECK(p.triggers == JENV_SET_OFF && p.haptics == JENV_SET_OFF && p.sdlPath == JENV_KEEP, "test modes are overridden, a custom SDL folder is kept");
    p = PlanJaxeNativeEnv(true, L"", L"", L"");
    CHECK(p.triggers == JENV_SET_OFF && p.haptics == JENV_SET_OFF && p.sdlPath == JENV_KEEP, "empty values are not off; empty SDL path means jaxe's own folder");

    // The one log line.
    char line[1800];
    p = PlanJaxeNativeEnv(true, L"1", nullptr, L"C:\\jaxe\\bin\\no-sdl");
    FormatJaxeNativeLine(line, sizeof(line), p, L"1", nullptr, L"C:\\jaxe\\bin\\no-sdl", 0);
    CHECK(strcmp(line, "JaxeNative: DisableJaxeNative=1 JAXE_DS_TRIGGERS=0 (was '1') JAXE_DS_HAPTICS=0 (was unset) JAXE_SDL_PATH cleared (was C:\\jaxe\\bin\\no-sdl); SDL3 stays the pad source") == 0, "success line: %s", line);
    p = PlanJaxeNativeEnv(true, L"off", L"0", nullptr);
    FormatJaxeNativeLine(line, sizeof(line), p, L"off", L"0", nullptr, 0);
    CHECK(strcmp(line, "JaxeNative: DisableJaxeNative=1 JAXE_DS_TRIGGERS=0 (already off) JAXE_DS_HAPTICS=0 (already 0) JAXE_SDL_PATH not set; SDL3 stays the pad source") == 0, "already-off line: %s", line);
    p = PlanJaxeNativeEnv(true, nullptr, nullptr, L"D:\\my\\sdl");
    FormatJaxeNativeLine(line, sizeof(line), p, nullptr, nullptr, L"D:\\my\\sdl", 0);
    CHECK(strstr(line, "JAXE_SDL_PATH left at D:\\my\\sdl (not the launcher's no-sdl folder); Jaxe takes SDL3 from JAXE_SDL_PATH") != nullptr, "custom path line: %s", line);
    p = PlanJaxeNativeEnv(true, L"1", L"1", L"C:\\b\\no-sdl");
    FormatJaxeNativeLine(line, sizeof(line), p, L"1", L"1", L"C:\\b\\no-sdl", 1 | 4);
    CHECK(strstr(line, "JAXE_DS_TRIGGERS could not be changed") && strstr(line, "JAXE_DS_HAPTICS=0 (was '1')") && strstr(line, "JAXE_SDL_PATH could not be cleared") && strstr(line, "Jaxe takes SDL3 from JAXE_SDL_PATH"), "failure line: %s", line);
    p = PlanJaxeNativeEnv(false, L"1", nullptr, nullptr);
    FormatJaxeNativeLine(line, sizeof(line), p, L"1", nullptr, nullptr, 0);
    CHECK(strcmp(line, "JaxeNative: DisableJaxeNative=0, Jaxe's environment left as it is") == 0, "disabled line: %s", line);
    // Non-ASCII values are logged with '?', and a tiny buffer never overruns.
    p = PlanJaxeNativeEnv(true, L"\u00e9", nullptr, nullptr);
    FormatJaxeNativeLine(line, sizeof(line), p, L"\u00e9", nullptr, nullptr, 0);
    CHECK(strstr(line, "(was '?')") != nullptr, "non-ASCII: %s", line);
    char tiny[16];
    FormatJaxeNativeLine(tiny, sizeof(tiny), p, L"1", nullptr, nullptr, 0);
    CHECK(strlen(tiny) < sizeof(tiny), "truncated safely");
}

int main() {
    TestLegacyUsbIdentical();
    TestBluetoothFraming();
    TestOutputOptions();
    TestRateGate();
    TestEncoder();
    TestGameEffects();
    TestTunedReportUsbIdentical();
    TestTunedEngineIdentical();
    TestSonyModesWiring();
    TestTunedOverlay();
    TestGoldensAgree();
    TestNotch();
    TestHaptics();
    TestTitleSelection();
    TestFieldEffects();
    TestFieldAuto();
    TestImageIdentity();
    TestJaxeNative();
    if (g_fails) { printf("FAILED: %d checks, %d failed\n", g_checks, g_fails); return 1; }
    printf("ALL PASS: %d checks, 0 failed\n", g_checks);
    return 0;
}
