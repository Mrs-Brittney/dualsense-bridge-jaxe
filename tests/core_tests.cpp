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

// 1b) Bluetooth (refactor only): identical to 2aa0e73 too.
static void TestLegacyBtIdentical() {
    int mism = 0;
    for (int reset = 0; reset < 2; ++reset)
        for (int l = 0; l < 256; ++l)
            for (int r = 0; r < 256; ++r) {
                golden::g_isBluetooth = true;
                golden::SendDualSenseOutputLocked(BYTE(l), BYTE(r), reset != 0);
                BYTE rep[DS_MAX_REPORT_LEN];
                uint32_t n = BuildLegacyReport(rep, true, BYTE(l), BYTE(r), reset != 0);
                if (Bytes(rep, n) != golden::g_lastWrite) ++mism;
            }
    CHECK(mism == 0, "legacy BT: %d differ", mism);
}

int main() {
    TestLegacyUsbIdentical();
    TestLegacyBtIdentical();
    if (g_fails) { printf("FAILED: %d checks, %d failed\n", g_checks, g_fails); return 1; }
    printf("ALL PASS: %d checks, 0 failed\n", g_checks);
    return 0;
}
