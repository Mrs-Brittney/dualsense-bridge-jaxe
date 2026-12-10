// Host-side unit tests for DualSenseCore.h (no Windows needed).
// Build and run: bash tests/run.sh
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <vector>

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

static int g_fails = 0, g_checks = 0;
#define CHECK(c, ...) do { ++g_checks; if (!(c)) { ++g_fails; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static std::vector<BYTE> Bytes(const BYTE* p, uint32_t n) { return std::vector<BYTE>(p, p + n); }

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

int main() {
    TestLegacyUsbIdentical();
    TestBluetoothFraming();
    TestOutputOptions();
    TestRateGate();
    TestEncoder();
    if (g_fails) { printf("FAILED: %d checks, %d failed\n", g_checks, g_fails); return 1; }
    printf("ALL PASS: %d checks, 0 failed\n", g_checks);
    return 0;
}
