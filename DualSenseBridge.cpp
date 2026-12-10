// DualSenseBridge.cpp - Drop compiled .asi into jaxe's mods\ folder
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <tlhelp32.h>
#include <hidsdi.h>
#include <setupapi.h>
#include <xinput.h>
#include <cstdint>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <cstring>
#include <atomic>

#ifdef _MSC_VER
#pragma comment(lib, "hid.lib")
#pragma comment(lib, "setupapi.lib")
#endif

constexpr USHORT SONY_VID        = 0x054C;
constexpr USHORT DS_PID_STANDARD = 0x0CE6;
constexpr USHORT DS_PID_EDGE     = 0x0DF2;

static HANDLE g_hDevice     = INVALID_HANDLE_VALUE;
static bool   g_isBluetooth = false;
static BYTE   g_btSeq       = 0;     // Bluetooth output sequence (0-15), under g_ioLock
static DWORD  g_outReportLen = 0;    // caps.OutputReportByteLength of the open device, under g_ioLock
static SRWLOCK g_ioLock     = SRWLOCK_INIT;
static SRWLOCK g_stateLock  = SRWLOCK_INIT;

static std::atomic<bool>     g_running{ true };
static std::atomic<uint32_t> g_pendingRumble{ 0 }; // high 16 = L, low 16 = R
static std::atomic<bool>     g_hasPendingRumble{ false };
static std::atomic<int>      g_eventLogCount{ 0 };

static XINPUT_STATE g_dsState{};

static HMODULE g_hModule = nullptr;        // this .asi, set in DllMain
static HANDLE  g_hReaderThread = nullptr;  // HidPollThread, for cancelling its blocking ReadFile
static std::atomic<uint32_t> g_openCount{ 0 }; // incremented on every device open
static std::atomic<uint64_t> g_lastRumbleTick{ 0 };     // NowMs() of the last rumble call (tuned)
static std::atomic<uint32_t> g_lastRumbleDuration{ 0 }; // SDL duration_ms of that call (0 = none)
static std::atomic<int>      g_logEffectsNow{ 0 };       // g_gh.logEffects once the config is loaded
static void LogInputEdges(uint8_t l2, uint8_t r2); // LogEffects: L2 / R2 press and release lines
static std::atomic<uint8_t>  g_l2Depth{ 0 };            // latest L2 input value (0-255)
static std::atomic<uint8_t>  g_r2Depth{ 0 };            // latest R2 input value (0-255)
static std::atomic<bool>     g_profileTuned{ false };   // [General] profile=tuned; default legacy

static LARGE_INTEGER g_qpf{};
static uint64_t NowMs() {
    LARGE_INTEGER freq = g_qpf;
    if (!freq.QuadPart) { QueryPerformanceFrequency(&freq); g_qpf = freq; } // same value from every thread
    LARGE_INTEGER c{};
    QueryPerformanceCounter(&c);
    return uint64_t(c.QuadPart / freq.QuadPart) * 1000ull + uint64_t(c.QuadPart % freq.QuadPart) * 1000ull / uint64_t(freq.QuadPart);
}

#ifndef DSB_BUILD
#define DSB_BUILD "dev" // the build passes -DDSB_BUILD=\"<git short sha>\"
#endif

// [Debug] Verbose: detailed one-off lines (candidate modules, hook details,
// coexistence report, SDL first calls, heavy-rumble events, haptics format).
// Off by default; warnings and errors are always logged.
static std::atomic<int> g_verbose{ 0 };
static bool Verbose() { return g_verbose.load(std::memory_order_relaxed) != 0; }

static void LogMsg(const char* fmt, ...) {
    FILE* f = nullptr;
    if (fopen_s(&f, "DualSenseBridge.log", "a") == 0 && f) {
        va_list args;
        va_start(args, fmt);
        vfprintf(f, fmt, args);
        va_end(args);
        fprintf(f, "\n");
        fclose(f);
    }
}

// Event lines (heavy rumble, tuned-profile events) are capped per process so the
// log cannot grow without bound during a long session. Startup/connection lines
// are not capped.
constexpr int LOG_EVENT_LINE_CAP = 200;
static std::atomic<int> g_eventLinesLogged{ 0 };

static bool LogEventAllowed() {
    if (g_eventLinesLogged.load(std::memory_order_relaxed) > LOG_EVENT_LINE_CAP) return false;
    int n = g_eventLinesLogged.fetch_add(1, std::memory_order_relaxed);
    if (n < LOG_EVENT_LINE_CAP) return true;
    if (n == LOG_EVENT_LINE_CAP) {
        LogMsg("Event log cap reached (%d lines); further event lines suppressed this session", LOG_EVENT_LINE_CAP);
    }
    return false;
}

// Rotate DualSenseBridge.log -> DualSenseBridge.log.old once per jaxe launch.
// Called from DllMain before the first log line. Only kernel32 calls (no CRT,
// no thread waits), so it is safe under the loader lock.
//
// Scheme: a session-wide named mutex (Local\ = this logon session). The first
// process that creates it rotates; any process that loads the .asi while another
// holder is still alive (e.g. launcher + game) just appends to the same log.
// The handle is intentionally kept open for the life of the process. If the
// launcher has already exited when the game loads, the mutex is gone, so a
// freshness check also skips rotation when the log was written in the last
// LOG_ROTATE_FRESH_SECONDS (i.e. the same launch is still in progress).
constexpr ULONGLONG LOG_ROTATE_FRESH_SECONDS = 10;

static void RotateLogOnLaunch() {
    HANDLE mtx = CreateMutexW(nullptr, FALSE, L"Local\\DualSenseBridge.LogRotate");
    if (!mtx) return;                                  // can't coordinate: append as before
    if (GetLastError() == ERROR_ALREADY_EXISTS) return; // another loader in this launch owns rotation

    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(L"DualSenseBridge.log", GetFileExInfoStandard, &fad)) return; // nothing to rotate

    FILETIME nowFt{};
    GetSystemTimeAsFileTime(&nowFt);
    ULARGE_INTEGER now{}, last{};
    now.LowPart  = nowFt.dwLowDateTime;  now.HighPart  = nowFt.dwHighDateTime;
    last.LowPart = fad.ftLastWriteTime.dwLowDateTime; last.HighPart = fad.ftLastWriteTime.dwHighDateTime;
    if (now.QuadPart > last.QuadPart &&
        (now.QuadPart - last.QuadPart) < LOG_ROTATE_FRESH_SECONDS * 10000000ULL) {
        return; // written moments ago by an earlier loader of this same launch
    }

    MoveFileExW(L"DualSenseBridge.log", L"DualSenseBridge.log.old", MOVEFILE_REPLACE_EXISTING);
}

#include "DualSenseCore.h"

// Next Bluetooth output sequence number (caller holds g_ioLock). USB ignores it.
static BYTE NextBtSeqLocked() {
    BYTE s = g_btSeq;
    g_btSeq = BYTE((g_btSeq + 1) & 0x0F);
    return s;
}

// --- 0. Optional DualSenseBridge.ini next to the .asi ---
// The path comes from this module's own file name (not the working directory).
// A missing file or key keeps the defaults below. Read on the writer thread,
// never under the loader lock.
static wchar_t g_iniPath[MAX_PATH * 4] = L"";
static bool    g_iniFound = false;

static bool ResolveIniPath() {
    if (!g_hModule) return false;
    DWORD n = GetModuleFileNameW(g_hModule, g_iniPath, DWORD(sizeof(g_iniPath) / sizeof(g_iniPath[0])));
    if (n == 0 || n >= DWORD(sizeof(g_iniPath) / sizeof(g_iniPath[0]))) { g_iniPath[0] = 0; return false; }
    wchar_t* slash = nullptr;
    for (wchar_t* c = g_iniPath; *c; ++c) {
        if (*c == L'\\' || *c == L'/') slash = c;
    }
    const wchar_t name[] = L"DualSenseBridge.ini";
    size_t dirLen = slash ? size_t(slash - g_iniPath) + 1 : 0;
    if (dirLen + (sizeof(name) / sizeof(name[0])) > sizeof(g_iniPath) / sizeof(g_iniPath[0])) { g_iniPath[0] = 0; return false; }
    memcpy(g_iniPath + dirLen, name, sizeof(name));
    return true;
}

// Bridge-wide options. Defaults keep the original output; see DualSenseBridge.ini.
struct BridgeConfig {
    int writeRetry       = 1;     // [General] WriteRetry: close + reopen after 1 s when a HID write fails
    int consoleReset     = 1;     // [General] ConsoleReset: reset triggers when the console window closes
    int lightbarOff      = 0;     // [Lightbar] Mode=off
    int stateLog         = 0;     // [Debug] StateLog: periodic one-line state dump
    int stateLogHz       = 4;     // [Debug] StateLogHz (1-10)
    int stateLogMaxLines = 20000; // [Debug] StateLogMaxLines per session
    int verbose          = 0;     // [Debug] Verbose: detailed one-off log lines
};
static BridgeConfig  g_cfg;
static OutputOptions g_outOpt; // built from g_cfg in LoadConfig; written by the writer thread under g_ioLock

static int ReadIniInt(const wchar_t* section, const wchar_t* key, int def, int lo, int hi) {
    if (!g_iniFound) return def;
    int v = int(GetPrivateProfileIntW(section, key, def, g_iniPath));
    return v < lo ? lo : (v > hi ? hi : v);
}

// [General] DisableJaxeNative (default 1): jaxe 2026.12.10.1+ reads the DualSense itself and
// hooks the title's pad-apply slot (JAXE_DS_TRIGGERS), streams audio haptics (JAXE_DS_HAPTICS)
// and, from its launcher, hides SDL3 from the process (JAXE_SDL_PATH = bin\no-sdl). All three
// are environment variables jaxe reads lazily after it has loaded the mods (apps/jaxe main.rs:
// load_mods(), then run.rs: install_dualsense_triggers() / gameinput's SDL start), so this .asi
// sets them from DllMain, before anything else here. Only kernel32 calls: loader-lock safe.
static std::atomic<int> g_jaxeNativeOn{ 0 };   // DisableJaxeNative=1: the env changes were attempted at load
static char g_jaxeNativeLine[1800] = "";       // the one "JaxeNative:" log line, written once logging has started

static int ReadDisableJaxeNative() {
    if (!ResolveIniPath()) return 1;
    HANDLE f = CreateFileW(g_iniPath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return 1; // no ini: the default
    static char buf[65536];                 // [General] is at the top; the first 64 KiB are plenty
    DWORD got = 0;
    BOOL ok = ReadFile(f, buf, DWORD(sizeof(buf)), &got, nullptr);
    CloseHandle(f);
    if (!ok) return 1;
    return IniLookupInt(buf, IniNarrowUtf16(buf, got), "General", "DisableJaxeNative", 1, 0, 1);
}

// Current value of an environment variable, nullptr when it is not set.
static const wchar_t* GetEnvW(const wchar_t* name, wchar_t* buf, DWORD cap) {
    SetLastError(0);
    DWORD n = GetEnvironmentVariableW(name, buf, cap);
    if (n == 0) { if (GetLastError() == ERROR_ENVVAR_NOT_FOUND) return nullptr; buf[0] = 0; return buf; }
    if (n >= cap) buf[cap - 1] = 0; // longer than the buffer: truncated, still "set"
    return buf;
}

static void ApplyJaxeNativeOff() {
    const bool enabled = ReadDisableJaxeNative() != 0;
    wchar_t t[1024], h[1024], p[1024];
    const wchar_t* prevTrig = GetEnvW(L"JAXE_DS_TRIGGERS", t, 1024);
    const wchar_t* prevHap  = GetEnvW(L"JAXE_DS_HAPTICS",  h, 1024);
    const wchar_t* prevSdl  = GetEnvW(L"JAXE_SDL_PATH",    p, 1024);
    const JaxeNativePlan plan = PlanJaxeNativeEnv(enabled, prevTrig, prevHap, prevSdl);
    int failed = 0;
    if (plan.triggers == JENV_SET_OFF && !SetEnvironmentVariableW(L"JAXE_DS_TRIGGERS", L"0")) failed |= 1;
    if (plan.haptics  == JENV_SET_OFF && !SetEnvironmentVariableW(L"JAXE_DS_HAPTICS",  L"0")) failed |= 2;
    if (plan.sdlPath  == JENV_CLEAR   && !SetEnvironmentVariableW(L"JAXE_SDL_PATH", nullptr)) failed |= 4;
    FormatJaxeNativeLine(g_jaxeNativeLine, sizeof(g_jaxeNativeLine), plan, prevTrig, prevHap, prevSdl, failed);
    g_jaxeNativeOn.store(enabled ? 1 : 0, std::memory_order_relaxed);
}

// [GameHook]: the game's own trigger effects and lightbar. On by default (Triggers=1,
// Lightbar=1, confirmed on hardware with GTA6 1.0.2.1); LogEffects stays off.
struct GameHookConfig {
    int      triggers     = 1;          // Triggers: game trigger effects replace the rumble-derived ones
    int      lightbar     = 1;          // Lightbar: game lightbar colour (+ PlayerLeds) replaces ours
    int      playerLeds   = 0x04;       // PlayerLeds: player-LED byte sent with the game's colour (0-31)
    int      sdl          = 1;          // Sdl: read SDL_SendGamepadEffect / SDL_SetGamepadLED calls
    int      titleHook    = 1;          // TitleHook: hook the title's pad-apply method (fallback route)
    int      logEffects   = 0;          // LogEffects: log the raw effect objects (calibration; works with Triggers=0)
    int      layout       = GFX_LAYOUT_AUTO; // Layout: auto (default: floats for the rumble levels, bytes for the adaptive classes) | floats | bytes
    int      effectLogMax = 2000;       // EffectLogMax: effect (fx / input) log lines per session
    int      diagLogMax   = 1500;       // DiagLogMax: LogEffects=2 dump lines per session (a budget of its own)
    int      diagPerKeyMax = 8;         // DiagPerKeyMax: dump groups per argument / effect class
    int      chainJaxe    = 0;          // ChainJaxeHook: accept a slot already redirected by JAXE_DS_TRIGGERS=1
    int      useRvaHints  = 1;          // UseRvaHints: fall back to ApplyRva / SlotRva for this exe build
    int      scanTimeout  = 120;        // ScanTimeoutSec: give up looking for the title module after this
    int      sigOffset    = 0;          // ApplySignatureOffset: function start = match + this
    uint64_t applyRva     = 0xC16250;   // ApplyRva (hint, GTA6 Xbox 1.0.2.1)
    uint64_t slotRva      = 0x65F1CF0;  // SlotRva (hint)
    uint64_t imageSize    = 0;          // ImageSize: 0 = no check; page-aligned = exact SizeOfImage; else upper bound
    int      preferNameSec = 20;        // PreferNameSec: only the named module counts for this long, then fallbacks
    int      listModules  = 0;          // ListModules: log every loaded module (default 0)
    wchar_t  fallbackExclude[512] = L"libxess*,amd_fidelityfx*,nvngx*,sl.*,dstorage*,d3d12*"; // FallbackExclude: file-name globs
    wchar_t  module[256]  = L"jaxe-image-*.dll;game_scarlett_master.exe"; // Module: ';' list of file names / globs (case-insensitive)
    wchar_t  buildHash[80] = L"b99f876b74d4a77f"; // BuildHash: prefix of the exe blake3; a module name containing it wins
    char     sig[512]     = "";         // ApplySignature: byte pattern, "48 8B ?? ..." (empty = hints only)
    bool Wanted() const { return triggers || lightbar || logEffects; }
};
static GameHookConfig g_gh;
static std::atomic<bool> g_ghLoaded{ false };    // g_gh is final (hooks may be called before)
static std::atomic<int>  g_exclusiveOutput{ 0 }; // [General] ExclusiveOutput

static uint64_t ReadIniU64(const wchar_t* section, const wchar_t* key, uint64_t def) {
    if (!g_iniFound) return def;
    wchar_t buf[64] = L"";
    GetPrivateProfileStringW(section, key, L"", buf, 64, g_iniPath);
    if (!buf[0]) return def;
    wchar_t* end = nullptr;
    unsigned long long v = wcstoull(buf, &end, 0); // decimal or 0x hex
    if (end == buf) { LogMsg("Config: [%ls] %ls='%ls' is not a number; using default", section, key, buf); return def; }
    return uint64_t(v);
}

static void LoadGameHookConfig() {
    GameHookConfig d;
    const wchar_t* S = L"GameHook";
    g_gh.triggers    = ReadIniInt(S, L"Triggers",       d.triggers,    0, 1);
    g_gh.lightbar    = ReadIniInt(S, L"Lightbar",       d.lightbar,    0, 1);
    g_gh.playerLeds  = ReadIniInt(S, L"PlayerLeds",     d.playerLeds,  0, 31);
    g_gh.sdl         = ReadIniInt(S, L"Sdl",            d.sdl,         0, 1);
    g_gh.titleHook   = ReadIniInt(S, L"TitleHook",      d.titleHook,   0, 1);
    g_gh.logEffects  = ReadIniInt(S, L"LogEffects",     d.logEffects,  0, 2);
    g_gh.effectLogMax = ReadIniInt(S, L"EffectLogMax",  d.effectLogMax, 10, 100000);
    g_gh.diagLogMax   = ReadIniInt(S, L"DiagLogMax",    d.diagLogMax,   0, 100000);
    g_gh.diagPerKeyMax = ReadIniInt(S, L"DiagPerKeyMax", d.diagPerKeyMax, 1, 1000);
    g_gh.chainJaxe   = ReadIniInt(S, L"ChainJaxeHook",  d.chainJaxe,   0, 1);
    g_gh.useRvaHints = ReadIniInt(S, L"UseRvaHints",    d.useRvaHints, 0, 1);
    g_gh.scanTimeout = ReadIniInt(S, L"ScanTimeoutSec", d.scanTimeout, 10, 3600);
    g_gh.sigOffset   = ReadIniInt(S, L"ApplySignatureOffset", d.sigOffset, -4096, 4096);
    g_gh.applyRva    = ReadIniU64(S, L"ApplyRva",  d.applyRva);
    g_gh.slotRva     = ReadIniU64(S, L"SlotRva",   d.slotRva);
    g_gh.imageSize   = ReadIniU64(S, L"ImageSize", d.imageSize);
    if (g_iniFound) GetPrivateProfileStringW(S, L"Module", d.module, g_gh.module, 256, g_iniPath);
    if (g_iniFound) GetPrivateProfileStringW(S, L"BuildHash", d.buildHash, g_gh.buildHash, 80, g_iniPath);
    if (g_iniFound) GetPrivateProfileStringW(S, L"FallbackExclude", d.fallbackExclude, g_gh.fallbackExclude, 512, g_iniPath);
    g_gh.preferNameSec = ReadIniInt(S, L"PreferNameSec", d.preferNameSec, 0, 600);
    g_gh.listModules   = ReadIniInt(S, L"ListModules", d.listModules, 0, 1);
    wchar_t buf[512] = L"";
    if (g_iniFound) GetPrivateProfileStringW(S, L"ApplySignature", L"", buf, 512, g_iniPath);
    for (int i = 0; i < 511; ++i) { g_gh.sig[i] = char(buf[i] < 128 ? buf[i] : '!'); if (!buf[i]) break; }
    g_gh.sig[511] = 0;
    wchar_t lay[16] = L"auto";
    if (g_iniFound) GetPrivateProfileStringW(S, L"Layout", L"auto", lay, 16, g_iniPath);
    if (_wcsicmp(lay, L"bytes") == 0) g_gh.layout = GFX_LAYOUT_BYTES;
    else if (_wcsicmp(lay, L"floats") == 0) g_gh.layout = GFX_LAYOUT_FLOATS;
    else if (_wcsicmp(lay, L"auto") != 0) LogMsg("Config: invalid [GameHook] Layout '%ls'; using auto", lay);
    g_exclusiveOutput = ReadIniInt(L"General", L"ExclusiveOutput", 0, 0, 1);
    g_outOpt.game.playerLeds = BYTE(g_gh.playerLeds);
    g_logEffectsNow.store(g_gh.logEffects, std::memory_order_relaxed);
    g_ghLoaded.store(true, std::memory_order_release);
    if (!Verbose())
        LogMsg("Config: GameHook Triggers=%d Lightbar=%d PlayerLeds=0x%02X TitleHook=%d Sdl=%d Layout=%s LogEffects=%d ListModules=%d ExclusiveOutput=%d",
               g_gh.triggers, g_gh.lightbar, g_gh.playerLeds, g_gh.titleHook, g_gh.sdl,
               g_gh.layout == GFX_LAYOUT_AUTO ? "auto" : (g_gh.layout == GFX_LAYOUT_FLOATS ? "floats" : "bytes"),
               g_gh.logEffects, g_gh.listModules, g_exclusiveOutput.load());
    else LogMsg("Config: GameHook Triggers=%d Lightbar=%d PlayerLeds=0x%02X Sdl=%d TitleHook=%d LogEffects=%d EffectLogMax=%d DiagLogMax=%d DiagPerKeyMax=%d Layout=%s "
           "ChainJaxeHook=%d UseRvaHints=%d ApplyRva=0x%llX SlotRva=0x%llX Module=%ls BuildHash=%ls ImageSize=0x%llX PreferNameSec=%d ListModules=%d FallbackExclude=%ls Signature=%s ExclusiveOutput=%d",
           g_gh.triggers, g_gh.lightbar, g_gh.playerLeds, g_gh.sdl, g_gh.titleHook, g_gh.logEffects, g_gh.effectLogMax,
           g_gh.diagLogMax, g_gh.diagPerKeyMax, g_gh.layout == GFX_LAYOUT_AUTO ? "auto" : (g_gh.layout == GFX_LAYOUT_FLOATS ? "floats" : "bytes"), g_gh.chainJaxe, g_gh.useRvaHints,
           (unsigned long long)g_gh.applyRva, (unsigned long long)g_gh.slotRva, g_gh.module, g_gh.buildHash, (unsigned long long)g_gh.imageSize,
           g_gh.preferNameSec, g_gh.listModules, g_gh.fallbackExclude, g_gh.sig[0] ? "set" : "none", g_exclusiveOutput.load());
    if (g_gh.imageSize & 0xFFF)
        LogMsg("Config: [GameHook] ImageSize=0x%llX is not page-aligned, so it means SizeOfImage within +-64 KiB of it%s",
               (unsigned long long)g_gh.imageSize,
               g_gh.imageSize == 0xB06C200 ? " (0xB06C200 is the old shipped default, jaxe's IMAGE_MAX; set ImageSize=0 in DualSenseBridge.ini)" : "");
}

static void LoadBridgeConfig() {
    BridgeConfig d;
    g_cfg.writeRetry       = ReadIniInt(L"General", L"WriteRetry",       d.writeRetry,       0, 1);
    g_cfg.consoleReset     = ReadIniInt(L"General", L"ConsoleReset",     d.consoleReset,     0, 1);
    wchar_t mode[16] = L"legacy";
    if (g_iniFound) GetPrivateProfileStringW(L"Lightbar", L"Mode", L"legacy", mode, 16, g_iniPath);
    if (_wcsicmp(mode, L"off") == 0) g_cfg.lightbarOff = 1;
    else if (_wcsicmp(mode, L"legacy") != 0) LogMsg("Config: invalid [Lightbar] Mode '%ls'; using legacy", mode);
    g_cfg.stateLog         = ReadIniInt(L"Debug",   L"StateLog",         d.stateLog,         0, 1);
    g_cfg.stateLogHz       = ReadIniInt(L"Debug",   L"StateLogHz",       d.stateLogHz,       1, 10);
    g_cfg.stateLogMaxLines = ReadIniInt(L"Debug",   L"StateLogMaxLines", d.stateLogMaxLines, 0, 1000000);
    g_cfg.verbose          = ReadIniInt(L"Debug",   L"Verbose",          d.verbose,          0, 1);
    g_verbose.store(g_cfg.verbose, std::memory_order_relaxed);
    LogMsg("Config: WriteRetry=%d ConsoleReset=%d Lightbar=%s StateLog=%d (%d Hz, max %d lines) Verbose=%d",
           g_cfg.writeRetry, g_cfg.consoleReset, g_cfg.lightbarOff ? "off" : "legacy",
           g_cfg.stateLog, g_cfg.stateLogHz, g_cfg.stateLogMaxLines, g_cfg.verbose);
    g_outOpt.lightbarOff = g_cfg.lightbarOff != 0;
    LoadGameHookConfig();
}

static void LoadConfig() {
    g_profileTuned = false;
    g_iniFound = ResolveIniPath() && GetFileAttributesW(g_iniPath) != INVALID_FILE_ATTRIBUTES;
    if (g_iniFound) {
        wchar_t profile[32] = L"";
        GetPrivateProfileStringW(L"General", L"profile", L"legacy", profile, 32, g_iniPath);
        if (_wcsicmp(profile, L"tuned") == 0) g_profileTuned = true;
        else if (_wcsicmp(profile, L"legacy") != 0) LogMsg("Config: invalid profile value '%ls'; using legacy", profile);
        LogMsg("Config: ini=%ls profile=%s", g_iniPath, g_profileTuned ? "tuned" : "legacy");
    } else {
        LogMsg("Config: no DualSenseBridge.ini next to the .asi; profile=legacy, defaults");
    }
    LoadBridgeConfig();
}

// --- 0b. HID writes with close + reopen on failure ---
static uint64_t              g_reopenNotBefore = 0; // NowMs(); OpenDualSenseLocked waits until then (under g_ioLock)
static std::atomic<uint32_t> g_writesOk{ 0 };
static std::atomic<uint32_t> g_writeFails{ 0 };

// Writes one output report (caller holds g_ioLock). On failure, with WriteRetry=1
// and `allowReopen`, closes the handle (cancelling the reader's blocking
// ReadFile) and lets the reader reopen it no sooner than 1 s later.
static bool WriteReportLocked(const BYTE* report, DWORD len, bool allowReopen = true) {
    DWORD written = 0;
    BOOL ok = WriteFile(g_hDevice, report, len, &written, nullptr);
    if (ok && written == len) { g_writesOk.fetch_add(1, std::memory_order_relaxed); return true; }
    DWORD err = ok ? ERROR_WRITE_FAULT : GetLastError();
    uint32_t n = g_writeFails.fetch_add(1, std::memory_order_relaxed) + 1;
    if (!g_cfg.writeRetry || !allowReopen) return false;
    if (n <= 20 || (n % 100) == 0) {
        LogMsg("HID write failed #%u (err=%lu, wrote %lu/%lu); closing, reopen in 1 s", n, err, written, len);
    }
    HANDLE h = g_hDevice;
    g_hDevice = INVALID_HANDLE_VALUE;
    CancelIoEx(h, nullptr);
    if (g_hReaderThread && GetThreadId(g_hReaderThread) != GetCurrentThreadId()) CancelSynchronousIo(g_hReaderThread);
    CloseHandle(h);
    g_reopenNotBefore = NowMs() + 1000;
    return false;
}

// --- 0c. [Debug] StateLog: throttled one-line state dump ---
static RateGate         g_stateGate;
static std::atomic<int> g_stateLines{ 0 };
static BYTE             g_sentBlock[47] = {}; // common block of the last report written (diagnostics only)

// Caller holds g_ioLock (it reads g_sentBlock).
static void NoteSentLocked(const BYTE* report) {
    memcpy(g_sentBlock, report + (g_isBluetooth ? 3 : 1), sizeof(g_sentBlock));
}

static void MaybeLogState(uint64_t now, const char* profile) {
    if (!g_cfg.stateLog || !g_stateGate.Allow(now, g_cfg.stateLogHz)) return;
    int n = g_stateLines.fetch_add(1, std::memory_order_relaxed);
    if (n > g_cfg.stateLogMaxLines) return;
    if (n == g_cfg.stateLogMaxLines) { LogMsg("State log cap reached (%d lines)", n); return; }
    BYTE c[47];
    AcquireSRWLockShared(&g_ioLock);
    memcpy(c, g_sentBlock, sizeof(c));
    bool open = g_hDevice != INVALID_HANDLE_VALUE, bt = g_isBluetooth;
    ReleaseSRWLockShared(&g_ioLock);
    AcquireSRWLockShared(&g_stateLock);
    BYTE l2 = g_dsState.Gamepad.bLeftTrigger, r2 = g_dsState.Gamepad.bRightTrigger;
    ReleaseSRWLockShared(&g_stateLock);
    LogMsg("state t=%llu prof=%s open=%d bt=%d L=%u R=%u L2=%u R2=%u rt=%02X:%02X,%02X,%02X lt=%02X:%02X,%02X,%02X rgb=%u,%u,%u ok=%u fail=%u",
           (unsigned long long)now, profile, open ? 1 : 0, bt ? 1 : 0, c[3], c[2], l2, r2,
           c[10], c[11], c[12], c[13], c[21], c[22], c[23], c[24], c[44], c[45], c[46],
           g_writesOk.load(std::memory_order_relaxed), g_writeFails.load(std::memory_order_relaxed));
}

// --- 1. Send Real Rumble & Event-Driven Trigger Effects (Worker Thread Only) ---
static void SendDualSenseOutputLocked(BYTE leftMotor, BYTE rightMotor, bool resetAll = false, bool allowReopen = true) {
    if (g_hDevice == INVALID_HANDLE_VALUE) return;

    BYTE report[DS_MAX_REPORT_LEN];
    DWORD reportLen = BuildLegacyReport(report, g_isBluetooth, leftMotor, rightMotor, resetAll,
                                        g_isBluetooth ? NextBtSeqLocked() : 0,
                                        allowReopen ? &g_outOpt : nullptr); // shutdown resets: plain reset, no game effects
    DWORD writeLen = PadOutputReport(report, g_isBluetooth, reportLen, g_outReportLen);
    if (WriteReportLocked(report, writeLen, allowReopen)) NoteSentLocked(report);
}

// Fast, non-blocking hook entry: stores latest rumble values only
static void QueueGameRumble16(uint16_t lowFreq, uint16_t highFreq, uint32_t durationMs = 0) {
    if (g_profileTuned) {
        g_lastRumbleDuration.store(durationMs, std::memory_order_relaxed);
        g_lastRumbleTick.store(NowMs(), std::memory_order_relaxed);
    }
    uint32_t packed = (uint32_t(lowFreq) << 16) | uint32_t(highFreq);
    g_pendingRumble.store(packed, std::memory_order_release);
    g_hasPendingRumble.store(true, std::memory_order_release);
}

// --- 2. Open DualSense HID Handle ---
static bool OpenDualSenseLocked() {
    if (g_hDevice != INVALID_HANDLE_VALUE) return true;
    if (NowMs() < g_reopenNotBefore) return false; // back-off after a failed write

    GUID hidGuid;
    HidD_GetHidGuid(&hidGuid);
    HDEVINFO devInfo = SetupDiGetClassDevsW(&hidGuid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (devInfo == INVALID_HANDLE_VALUE) return false;

    SP_DEVICE_INTERFACE_DATA ifData{};
    ifData.cbSize = sizeof(ifData);

    for (DWORD i = 0; SetupDiEnumDeviceInterfaces(devInfo, nullptr, &hidGuid, i, &ifData); ++i) {
        DWORD reqSize = 0;
        SetupDiGetDeviceInterfaceDetailW(devInfo, &ifData, nullptr, 0, &reqSize, nullptr);
        auto* detail = (PSP_DEVICE_INTERFACE_DETAIL_DATA_W)HeapAlloc(GetProcessHeap(), 0, reqSize);
        if (!detail) continue;
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);

        if (SetupDiGetDeviceInterfaceDetailW(devInfo, &ifData, detail, reqSize, nullptr, nullptr)) {
            HANDLE h = CreateFileW(detail->DevicePath, GENERIC_READ | GENERIC_WRITE,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
            if (h != INVALID_HANDLE_VALUE) {
                HIDD_ATTRIBUTES attr{};
                attr.Size = sizeof(attr);
                if (HidD_GetAttributes(h, &attr) && attr.VendorID == SONY_VID &&
                    (attr.ProductID == DS_PID_STANDARD || attr.ProductID == DS_PID_EDGE)) {
                    PHIDP_PREPARSED_DATA preparsed = nullptr;
                    HIDP_CAPS caps{};
                    if (HidD_GetPreparsedData(h, &preparsed)) {
                        HidP_GetCaps(preparsed, &caps);
                        HidD_FreePreparsedData(preparsed);
                    }
                    if (caps.InputReportByteLength == 64 || caps.InputReportByteLength == 78) {
                        g_hDevice = h;
                        g_isBluetooth = (caps.InputReportByteLength == 78);
                        g_outReportLen = caps.OutputReportByteLength;
                        g_btSeq = 0;
                        g_openCount.fetch_add(1, std::memory_order_relaxed);
                        LogMsg("Opened DualSense PID=0x%04X InputLen=%u BT=%d",
                               attr.ProductID, caps.InputReportByteLength, g_isBluetooth ? 1 : 0);
                        HeapFree(GetProcessHeap(), 0, detail);
                        SetupDiDestroyDeviceInfoList(devInfo);
                        SendDualSenseOutputLocked(0, 0, true);
                        return true;
                    }
                }
                CloseHandle(h);
            }
        }
        HeapFree(GetProcessHeap(), 0, detail);
    }
    SetupDiDestroyDeviceInfoList(devInfo);
    return false;
}

// --- 3. Parse DualSense Input Report ---
static void ParseDualSenseReport(const BYTE* buf) {
    const BYTE* p = g_isBluetooth ? (buf + 2) : (buf + 1);

    XINPUT_GAMEPAD pad{};
    pad.sThumbLX = (SHORT)((int(p[0]) - 128) * 256);
    pad.sThumbLY = (SHORT)((127 - int(p[1])) * 256);
    pad.sThumbRX = (SHORT)((int(p[2]) - 128) * 256);
    pad.sThumbRY = (SHORT)((127 - int(p[3])) * 256);

    pad.bLeftTrigger  = p[4];
    pad.bRightTrigger = p[5];
    g_l2Depth.store(p[4], std::memory_order_relaxed);
    g_r2Depth.store(p[5], std::memory_order_relaxed);
    if (g_logEffectsNow.load(std::memory_order_relaxed)) LogInputEdges(p[4], p[5]);

    switch (p[7] & 0x0F) {
        case 0: pad.wButtons |= XINPUT_GAMEPAD_DPAD_UP; break;
        case 1: pad.wButtons |= XINPUT_GAMEPAD_DPAD_UP | XINPUT_GAMEPAD_DPAD_RIGHT; break;
        case 2: pad.wButtons |= XINPUT_GAMEPAD_DPAD_RIGHT; break;
        case 3: pad.wButtons |= XINPUT_GAMEPAD_DPAD_DOWN | XINPUT_GAMEPAD_DPAD_RIGHT; break;
        case 4: pad.wButtons |= XINPUT_GAMEPAD_DPAD_DOWN; break;
        case 5: pad.wButtons |= XINPUT_GAMEPAD_DPAD_DOWN | XINPUT_GAMEPAD_DPAD_LEFT; break;
        case 6: pad.wButtons |= XINPUT_GAMEPAD_DPAD_LEFT; break;
        case 7: pad.wButtons |= XINPUT_GAMEPAD_DPAD_UP | XINPUT_GAMEPAD_DPAD_LEFT; break;
    }

    if (p[7] & 0x10) pad.wButtons |= XINPUT_GAMEPAD_X;
    if (p[7] & 0x20) pad.wButtons |= XINPUT_GAMEPAD_A;
    if (p[7] & 0x40) pad.wButtons |= XINPUT_GAMEPAD_B;
    if (p[7] & 0x80) pad.wButtons |= XINPUT_GAMEPAD_Y;

    if (p[8] & 0x01) pad.wButtons |= XINPUT_GAMEPAD_LEFT_SHOULDER;
    if (p[8] & 0x02) pad.wButtons |= XINPUT_GAMEPAD_RIGHT_SHOULDER;
    if (p[8] & 0x10) pad.wButtons |= XINPUT_GAMEPAD_BACK;
    if (p[8] & 0x20) pad.wButtons |= XINPUT_GAMEPAD_START;
    if (p[8] & 0x40) pad.wButtons |= XINPUT_GAMEPAD_LEFT_THUMB;
    if (p[8] & 0x80) pad.wButtons |= XINPUT_GAMEPAD_RIGHT_THUMB;

    if (p[9] & 0x02) pad.wButtons |= XINPUT_GAMEPAD_BACK;

    AcquireSRWLockExclusive(&g_stateLock);
    g_dsState.dwPacketNumber++;
    g_dsState.Gamepad = pad;
    ReleaseSRWLockExclusive(&g_stateLock);
}

// --- 4. SDL3 & XInput Rumble Hooks ---
using PFN_SDL_RumbleGamepad  = bool(WINAPI*)(void* gamepad, uint16_t low_frequency_rumble, uint16_t high_frequency_rumble, uint32_t duration_ms);
using PFN_SDL_RumbleJoystick = bool(WINAPI*)(void* joystick, uint16_t low_frequency_rumble, uint16_t high_frequency_rumble, uint32_t duration_ms);
using PFN_XInputGetState     = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);
using PFN_XInputSetState     = DWORD(WINAPI*)(DWORD, XINPUT_VIBRATION*);
using PFN_GetProcAddress     = FARPROC(WINAPI*)(HMODULE, LPCSTR);

static PFN_SDL_RumbleGamepad  Orig_SDL_RumbleGamepad  = nullptr;
static PFN_SDL_RumbleJoystick Orig_SDL_RumbleJoystick = nullptr;
static PFN_XInputGetState     Orig_XInputGetState     = nullptr;
static PFN_XInputSetState     Orig_XInputSetState     = nullptr;
static PFN_GetProcAddress     Orig_GetProcAddress     = nullptr;

// [General] ExclusiveOutput=1: SDL's own rumble packets are not sent (we report
// success), so the bridge is the only writer of output reports. Off by default.
// [Haptics] stream running: SDL's rumble packets would switch the actuators back
// to rumble, so they are held back too (one zero-rumble call goes through first
// to end SDL's held rumble).
static std::atomic<bool> g_hapticsRunning{ false };
static std::atomic<bool> g_sdlZeroSent{ false };
static bool Exclusive() {
    if (g_hapticsRunning.load(std::memory_order_acquire)) return true;
    return g_ghLoaded.load(std::memory_order_acquire) && g_exclusiveOutput.load(std::memory_order_relaxed) != 0;
}
static bool HapticsHoldBack() { // true once the zero-rumble call was sent (reset when the stream starts)
    return g_sdlZeroSent.exchange(true, std::memory_order_acq_rel);
}

static bool WINAPI Hook_SDL_RumbleGamepad(void* gamepad, uint16_t low_frequency_rumble, uint16_t high_frequency_rumble, uint32_t duration_ms) {
    QueueGameRumble16(low_frequency_rumble, high_frequency_rumble, duration_ms);
    if (g_hapticsRunning.load(std::memory_order_acquire) && !HapticsHoldBack() && Orig_SDL_RumbleGamepad) return Orig_SDL_RumbleGamepad(gamepad, 0, 0, 0);
    if (Exclusive()) return true;
    return Orig_SDL_RumbleGamepad ? Orig_SDL_RumbleGamepad(gamepad, low_frequency_rumble, high_frequency_rumble, duration_ms) : true;
}

static bool WINAPI Hook_SDL_RumbleJoystick(void* joystick, uint16_t low_frequency_rumble, uint16_t high_frequency_rumble, uint32_t duration_ms) {
    QueueGameRumble16(low_frequency_rumble, high_frequency_rumble, duration_ms);
    if (g_hapticsRunning.load(std::memory_order_acquire) && !HapticsHoldBack() && Orig_SDL_RumbleJoystick) return Orig_SDL_RumbleJoystick(joystick, 0, 0, 0);
    if (Exclusive()) return true;
    return Orig_SDL_RumbleJoystick ? Orig_SDL_RumbleJoystick(joystick, low_frequency_rumble, high_frequency_rumble, duration_ms) : true;
}

// --- 4b. The game's effects: shared state + SDL effect/LED interception ---
// Producers (SDL hooks, the title hook) fold effects into g_gameOv under
// g_gameLock and bump g_gameSeq; the writer copies it into g_outOpt.game.
static SRWLOCK               g_gameLock = SRWLOCK_INIT;
static GameOverlay           g_gameOv;        // under g_gameLock
static std::atomic<uint32_t> g_gameSeq{ 0 };
static std::atomic<int>      g_sdlCalls[4]{};  // first-call log: effect, joystick effect, LED, joystick LED

static void NoteSdlCall(int which, const char* name, int size) {
    if (g_sdlCalls[which].fetch_add(1, std::memory_order_relaxed) == 0 && Verbose())
        LogMsg("SDL: first %s call (size=%d)", name, size);
}

static bool SdlFxWanted() { return g_ghLoaded.load(std::memory_order_acquire) && g_gh.sdl && (g_gh.triggers || g_gh.lightbar); }

using PFN_SDL_SendGamepadEffect  = bool(WINAPI*)(void* gamepad, const void* data, int size);
using PFN_SDL_SendJoystickEffect = bool(WINAPI*)(void* joystick, const void* data, int size);
using PFN_SDL_SetGamepadLED      = bool(WINAPI*)(void* gamepad, uint8_t red, uint8_t green, uint8_t blue);
using PFN_SDL_SetJoystickLED     = bool(WINAPI*)(void* joystick, uint8_t red, uint8_t green, uint8_t blue);
using PFN_SDL_GetGamepadType     = int(WINAPI*)(void* gamepad);
static PFN_SDL_SendGamepadEffect  Orig_SDL_SendGamepadEffect  = nullptr;
static PFN_SDL_SendJoystickEffect Orig_SDL_SendJoystickEffect = nullptr;
static PFN_SDL_SetGamepadLED      Orig_SDL_SetGamepadLED      = nullptr;
static PFN_SDL_SetJoystickLED     Orig_SDL_SetJoystickLED     = nullptr;
static PFN_SDL_GetGamepadType     g_sdlGetGamepadType         = nullptr;
constexpr int SDL_GAMEPAD_TYPE_PS5_VALUE = 6; // SDL3 SDL_GamepadType: UNKNOWN, STANDARD, XBOX360, XBOXONE, PS3, PS4, PS5

static void FoldSdlEffect(const void* data, int size) {
    if (!data || size != 47) return; // DS5EffectsState_t
    AcquireSRWLockExclusive(&g_gameLock);
    int got = ApplySdlPs5Effect(g_gameOv, static_cast<const BYTE*>(data), size_t(size), g_gh.triggers != 0, g_gh.lightbar != 0);
    ReleaseSRWLockExclusive(&g_gameLock);
    if (got) g_gameSeq.fetch_add(1, std::memory_order_release);
}

static void FoldSdlLed(uint8_t r, uint8_t g, uint8_t b) {
    if (!g_gh.lightbar) return;
    AcquireSRWLockExclusive(&g_gameLock);
    g_gameOv.rgb[0] = r; g_gameOv.rgb[1] = g; g_gameOv.rgb[2] = b; g_gameOv.lightSet = true;
    ReleaseSRWLockExclusive(&g_gameLock);
    g_gameSeq.fetch_add(1, std::memory_order_release);
}

static bool WINAPI Hook_SDL_SendGamepadEffect(void* gamepad, const void* data, int size) {
    NoteSdlCall(0, "SDL_SendGamepadEffect", size);
    if (SdlFxWanted() && (!g_sdlGetGamepadType || g_sdlGetGamepadType(gamepad) == SDL_GAMEPAD_TYPE_PS5_VALUE)) {
        FoldSdlEffect(data, size);
        if (Exclusive()) return true;
    }
    return Orig_SDL_SendGamepadEffect ? Orig_SDL_SendGamepadEffect(gamepad, data, size) : false;
}

static bool WINAPI Hook_SDL_SendJoystickEffect(void* joystick, const void* data, int size) {
    NoteSdlCall(1, "SDL_SendJoystickEffect", size);
    if (SdlFxWanted()) {
        FoldSdlEffect(data, size);
        if (Exclusive()) return true;
    }
    return Orig_SDL_SendJoystickEffect ? Orig_SDL_SendJoystickEffect(joystick, data, size) : false;
}

static bool WINAPI Hook_SDL_SetGamepadLED(void* gamepad, uint8_t red, uint8_t green, uint8_t blue) {
    NoteSdlCall(2, "SDL_SetGamepadLED", 3);
    if (SdlFxWanted()) {
        FoldSdlLed(red, green, blue);
        if (Exclusive()) return true;
    }
    return Orig_SDL_SetGamepadLED ? Orig_SDL_SetGamepadLED(gamepad, red, green, blue) : false;
}

static bool WINAPI Hook_SDL_SetJoystickLED(void* joystick, uint8_t red, uint8_t green, uint8_t blue) {
    NoteSdlCall(3, "SDL_SetJoystickLED", 3);
    if (SdlFxWanted()) {
        FoldSdlLed(red, green, blue);
        if (Exclusive()) return true;
    }
    return Orig_SDL_SetJoystickLED ? Orig_SDL_SetJoystickLED(joystick, red, green, blue) : false;
}

static DWORD WINAPI Hook_XInputGetState(DWORD dwUserIndex, XINPUT_STATE* pState) {
    if (dwUserIndex == 0 && pState) {
        AcquireSRWLockExclusive(&g_ioLock);
        bool connected = (g_hDevice != INVALID_HANDLE_VALUE);
        ReleaseSRWLockExclusive(&g_ioLock);
        if (connected) {
            AcquireSRWLockShared(&g_stateLock);
            *pState = g_dsState;
            ReleaseSRWLockShared(&g_stateLock);
            return ERROR_SUCCESS;
        }
    }
    return Orig_XInputGetState ? Orig_XInputGetState(dwUserIndex, pState) : ERROR_DEVICE_NOT_CONNECTED;
}

static DWORD WINAPI Hook_XInputSetState(DWORD dwUserIndex, XINPUT_VIBRATION* pVibration) {
    if (dwUserIndex == 0 && pVibration) {
        QueueGameRumble16(pVibration->wLeftMotorSpeed, pVibration->wRightMotorSpeed);
        return ERROR_SUCCESS;
    }
    return Orig_XInputSetState ? Orig_XInputSetState(dwUserIndex, pVibration) : ERROR_DEVICE_NOT_CONNECTED;
}

// Function-pointer casts go through a generic function type so they are explicit
// (and -Wcast-function-type clean on mingw-w64); the bits are unchanged.
template <class To, class From>
static To FnCast(From f) { return reinterpret_cast<To>(reinterpret_cast<void (*)(void)>(f)); }

static FARPROC WINAPI Hook_GetProcAddress(HMODULE hModule, LPCSTR lpProcName) {
    FARPROC proc = Orig_GetProcAddress ? Orig_GetProcAddress(hModule, lpProcName) : nullptr;
    if (proc && HIWORD(lpProcName) != 0) {
        if (strcmp(lpProcName, "SDL_RumbleGamepad") == 0) {
            if (!Orig_SDL_RumbleGamepad) Orig_SDL_RumbleGamepad = FnCast<PFN_SDL_RumbleGamepad>(proc);
            return FnCast<FARPROC>(Hook_SDL_RumbleGamepad);
        }
        if (strcmp(lpProcName, "SDL_RumbleJoystick") == 0) {
            if (!Orig_SDL_RumbleJoystick) Orig_SDL_RumbleJoystick = FnCast<PFN_SDL_RumbleJoystick>(proc);
            return FnCast<FARPROC>(Hook_SDL_RumbleJoystick);
        }
        if (strcmp(lpProcName, "SDL_SendGamepadEffect") == 0) {
            if (!Orig_SDL_SendGamepadEffect) Orig_SDL_SendGamepadEffect = FnCast<PFN_SDL_SendGamepadEffect>(proc);
            if (!g_sdlGetGamepadType && Orig_GetProcAddress)
                g_sdlGetGamepadType = FnCast<PFN_SDL_GetGamepadType>(Orig_GetProcAddress(hModule, "SDL_GetGamepadType"));
            return FnCast<FARPROC>(Hook_SDL_SendGamepadEffect);
        }
        if (strcmp(lpProcName, "SDL_SendJoystickEffect") == 0) {
            if (!Orig_SDL_SendJoystickEffect) Orig_SDL_SendJoystickEffect = FnCast<PFN_SDL_SendJoystickEffect>(proc);
            return FnCast<FARPROC>(Hook_SDL_SendJoystickEffect);
        }
        if (strcmp(lpProcName, "SDL_SetGamepadLED") == 0) {
            if (!Orig_SDL_SetGamepadLED) Orig_SDL_SetGamepadLED = FnCast<PFN_SDL_SetGamepadLED>(proc);
            return FnCast<FARPROC>(Hook_SDL_SetGamepadLED);
        }
        if (strcmp(lpProcName, "SDL_SetJoystickLED") == 0) {
            if (!Orig_SDL_SetJoystickLED) Orig_SDL_SetJoystickLED = FnCast<PFN_SDL_SetJoystickLED>(proc);
            return FnCast<FARPROC>(Hook_SDL_SetJoystickLED);
        }
        if (strcmp(lpProcName, "XInputGetState") == 0) {
            if (!Orig_XInputGetState) Orig_XInputGetState = FnCast<PFN_XInputGetState>(proc);
            return FnCast<FARPROC>(Hook_XInputGetState);
        }
        if (strcmp(lpProcName, "XInputSetState") == 0) {
            if (!Orig_XInputSetState) Orig_XInputSetState = FnCast<PFN_XInputSetState>(proc);
            return FnCast<FARPROC>(Hook_XInputSetState);
        }
    }
    return proc;
}

// --- 5. IAT Patch Helper ---
static void PatchIAT(HMODULE hMod, const char* dllName, const char* funcName, void* newFunc, void** oldFunc) {
    if (!hMod || hMod == GetModuleHandleW(L"DualSenseBridge.asi")) return;
    auto* dos = (PIMAGE_DOS_HEADER)hMod;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return;
    auto* nt  = (PIMAGE_NT_HEADERS)((BYTE*)hMod + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return;
    auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return;

    auto* imp = (PIMAGE_IMPORT_DESCRIPTOR)((BYTE*)hMod + dir.VirtualAddress);
    for (; imp->Name; ++imp) {
        if (_stricmp((char*)hMod + imp->Name, dllName) != 0) continue;
        auto* thunk = (PIMAGE_THUNK_DATA)((BYTE*)hMod + imp->FirstThunk);
        auto* orig  = (PIMAGE_THUNK_DATA)((BYTE*)hMod + (imp->OriginalFirstThunk ? imp->OriginalFirstThunk : imp->FirstThunk));
        for (; orig->u1.AddressOfData; ++orig, ++thunk) {
            if (IMAGE_SNAP_BY_ORDINAL(orig->u1.Ordinal)) continue;
            auto* byName = (PIMAGE_IMPORT_BY_NAME)((BYTE*)hMod + orig->u1.AddressOfData);
            if (strcmp(byName->Name, funcName) == 0) {
                DWORD oldProt = 0;
                VirtualProtect(&thunk->u1.Function, sizeof(void*), PAGE_READWRITE, &oldProt);
                if (oldFunc && !(*oldFunc)) *oldFunc = (void*)thunk->u1.Function;
                thunk->u1.Function = (ULONG_PTR)newFunc;
                VirtualProtect(&thunk->u1.Function, sizeof(void*), oldProt, &oldProt);
                return;
            }
        }
    }
}

static void PatchAllModules() {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
    if (snap == INVALID_HANDLE_VALUE) return;

    MODULEENTRY32W me{};
    me.dwSize = sizeof(me);
    if (Module32FirstW(snap, &me)) {
        do {
            PatchIAT(me.hModule, "kernel32.dll",    "GetProcAddress",     (void*)Hook_GetProcAddress,     (void**)&Orig_GetProcAddress);
            PatchIAT(me.hModule, "SDL3.dll",        "SDL_RumbleGamepad",  (void*)Hook_SDL_RumbleGamepad,  (void**)&Orig_SDL_RumbleGamepad);
            PatchIAT(me.hModule, "SDL3.dll",        "SDL_RumbleJoystick", (void*)Hook_SDL_RumbleJoystick, (void**)&Orig_SDL_RumbleJoystick);
            PatchIAT(me.hModule, "SDL3.dll",        "SDL_SendGamepadEffect",  (void*)Hook_SDL_SendGamepadEffect,  (void**)&Orig_SDL_SendGamepadEffect);
            PatchIAT(me.hModule, "SDL3.dll",        "SDL_SendJoystickEffect", (void*)Hook_SDL_SendJoystickEffect, (void**)&Orig_SDL_SendJoystickEffect);
            PatchIAT(me.hModule, "SDL3.dll",        "SDL_SetGamepadLED",      (void*)Hook_SDL_SetGamepadLED,      (void**)&Orig_SDL_SetGamepadLED);
            PatchIAT(me.hModule, "SDL3.dll",        "SDL_SetJoystickLED",     (void*)Hook_SDL_SetJoystickLED,     (void**)&Orig_SDL_SetJoystickLED);
            PatchIAT(me.hModule, "xinput1_4.dll",   "XInputGetState",     (void*)Hook_XInputGetState,     (void**)&Orig_XInputGetState);
            PatchIAT(me.hModule, "xinput1_4.dll",   "XInputSetState",     (void*)Hook_XInputSetState,     (void**)&Orig_XInputSetState);
        } while (Module32NextW(snap, &me));
    }
    CloseHandle(snap);
}

// --- 7. Console close: reset triggers ---
// Closing jaxe's console window (or Ctrl+C/Ctrl+Break, logoff, shutdown) can end
// the process without DLL_PROCESS_DETACH reaching our reset in time. The handler
// runs on its own thread, waits up to 250 ms for g_ioLock, sends the reset once
// and returns FALSE so jaxe's own handlers (and the default one) still run.
static std::atomic<bool> g_consoleResetDone{ false };

static BOOL WINAPI ConsoleResetHandler(DWORD type) {
    switch (type) {
    case CTRL_C_EVENT: case CTRL_BREAK_EVENT: case CTRL_CLOSE_EVENT:
    case CTRL_LOGOFF_EVENT: case CTRL_SHUTDOWN_EVENT:
        break;
    default:
        return FALSE;
    }
    if (g_consoleResetDone.exchange(true)) return FALSE;
    for (int i = 0; i < 50; ++i) {
        if (TryAcquireSRWLockExclusive(&g_ioLock)) {
            if (g_hDevice != INVALID_HANDLE_VALUE) SendDualSenseOutputLocked(0, 0, true, false);
            ReleaseSRWLockExclusive(&g_ioLock);
            LogMsg("Console event %lu: triggers reset", type);
            break;
        }
        Sleep(5);
    }
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT) g_consoleResetDone.store(false); // may not end the process
    return FALSE;
}

static void InstallConsoleResetHandler() {
    if (!SetConsoleCtrlHandler(ConsoleResetHandler, TRUE)) {
        LogMsg("ConsoleReset: SetConsoleCtrlHandler failed (err=%lu)", GetLastError());
    }
}

// --- 8. The title's pad-apply hook (fallback route for the game's effects) ---
// jaxe (as of v2026.12.09.3) never calls SDL's effect or LED functions, so the
// SDL interception above sees nothing there; with JAXE_DS_TRIGGERS=1 jaxe
// itself reads the title's effects but only hands them to its own HID writer,
// which runs only when SDL3.dll is missing. This hook reads the same effect
// list in our process and feeds our writer.
//
// Everything runs on GameHookThread (never under the loader lock): find the
// title module (jaxe loads it with LoadLibraryExW; see FindTitleImage), locate the apply method
// (byte signature, else the RVA hint for the known build), validate the vtable
// slot, then swap that one pointer with an interlocked compare-exchange. That
// slot is the only game memory the bridge ever writes; it is restored on
// FreeLibrary.
using PFN_TitleApply = uint8_t(*)(void* pad, const void* list, uintptr_t a3, uintptr_t a4); // a3/a4: r8/r9, passed through untouched
using PFN_TitleKind  = int(*)(const void* object);

static std::atomic<PFN_TitleApply> g_origApply{ nullptr };
static void* volatile*  g_applySlot = nullptr;
static uintptr_t        g_imgBase = 0, g_imgEnd = 0;
static PeView           g_pe;
static std::atomic<bool> g_titleHooked{ false };
static std::atomic<int>  g_fxLogLines{ 0 }, g_diagLogLines{ 0 };
static uint64_t g_attachMs = 0; // NowMs() at DLL_PROCESS_ATTACH: effect log times are ms since then
static uint64_t SinceAttachMs();

// Memory readability via VirtualQuery, with a one-region cache per capture.
struct ReadableCache {
    uintptr_t lo = 0, hi = 0;
    bool Check(const void* p, size_t n) {
        uintptr_t a = uintptr_t(p);
        if (a < 0x10000 || a + n < a || (a & 7) != 0) return false;
        if (a >= lo && a + n <= hi) return true;
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery(p, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT) return false;
        DWORD pr = mbi.Protect & 0xFF;
        if ((mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) || pr == PAGE_EXECUTE) return false;
        lo = uintptr_t(mbi.BaseAddress); hi = lo + mbi.RegionSize;
        return a + n <= hi;
    }
};

static bool InImageExec(uintptr_t p) { return p >= g_imgBase && p < g_imgEnd && g_pe.Exec(p - g_imgBase); }
static bool InImageData(uintptr_t p, size_t n) { return p >= g_imgBase && p + n <= g_imgEnd && g_pe.Data(p - g_imgBase, n); }

static uint64_t SinceAttachMs() { return NowMs() - g_attachMs; }

// Budgets for the effect log (EffectLogMax lines per session: fx and input
// lines) and, separately, the LogEffects=2 dumps (DiagLogMax), so the dumps
// can never use up the lines the effect timeline needs.
static bool FxBudget(int lines) {
    int n = g_fxLogLines.fetch_add(lines, std::memory_order_relaxed);
    if (n + lines > g_gh.effectLogMax) {
        if (n <= g_gh.effectLogMax) LogMsg("GameHook: effect log cap reached (EffectLogMax=%d lines)", g_gh.effectLogMax);
        return false;
    }
    return true;
}
static bool DiagBudget(int lines) {
    int n = g_diagLogLines.fetch_add(lines, std::memory_order_relaxed);
    if (n + lines > g_gh.diagLogMax) {
        if (n <= g_gh.diagLogMax) LogMsg("GameHook: diagnostic dump cap reached (DiagLogMax=%d lines); fx lines continue", g_gh.diagLogMax);
        return false;
    }
    return true;
}

// LogEffects: one line per L2 / R2 press and release, so an effect can be
// matched to what was pressed without relying on a stopwatch. Hysteresis:
// down at >= 40, up at <= 10 (raw 0-255).
static void LogInputEdges(uint8_t l2, uint8_t r2) {
    static bool down[2] = {}; static uint8_t peak[2] = {};
    const uint8_t v[2] = { l2, r2 };
    for (int i = 0; i < 2; ++i) {
        if (v[i] > peak[i]) peak[i] = v[i];
        if (!down[i] && v[i] >= 40) { down[i] = true; peak[i] = v[i]; if (FxBudget(1)) LogMsg("input t=%llu %s down (%u)", (unsigned long long)SinceAttachMs(), i ? "R2" : "L2", unsigned(v[i])); }
        else if (down[i] && v[i] <= 10) { down[i] = false; if (FxBudget(1)) LogMsg("input t=%llu %s up (peak %u)", (unsigned long long)SinceAttachMs(), i ? "R2" : "L2", unsigned(peak[i])); }
    }
}

static void LogRawEffect(const GameEffect& e, int result, int dry, const BYTE* out, uintptr_t vt, uintptr_t getter) {
    if (!FxBudget(1)) return;
    float f[3]; memcpy(f, e.v, sizeof(f));
    char lvl[24] = "";
    if (e.kind == 0) snprintf(lvl, sizeof(lvl), " level=%.3f", double(f[0]));
    char dec[48] = "";
    if (out) snprintf(dec, sizeof(dec), " dry=%d out=%02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X", dry,
                      out[0], out[1], out[2], out[3], out[4], out[5], out[6], out[7], out[8], out[9], out[10]);
    else snprintf(dec, sizeof(dec), " dry=%d", dry);
    LogMsg("fx t=%llu kind=%d w8=%u vt=0x%llX get=0x%llX v=%02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X%s in=L%u/R%u -> %d%s",
           (unsigned long long)SinceAttachMs(), e.kind, e.target, (unsigned long long)(vt - g_imgBase), (unsigned long long)(getter - g_imgBase),
           e.v[0], e.v[1], e.v[2], e.v[3], e.v[4], e.v[5], e.v[6], e.v[7],
           e.v[8], e.v[9], e.v[10], e.v[11], e.v[12], e.v[13], e.v[14], e.v[15],
           lvl, unsigned(g_l2Depth.load(std::memory_order_relaxed)), unsigned(g_r2Depth.load(std::memory_order_relaxed)), result, dec);
}

// --- LogEffects=2: raw dump of the apply call's arguments ---
// All reads go through ReadProcessMemory on ourselves (a failed or partial
// read just returns fewer bytes), so a bad pointer cannot fault.
static size_t SafeCopy(uintptr_t a, void* dst, size_t n) {
    if (a < 0x10000 || a > 0x7FFFFFFFFFFFull) return 0;
    SIZE_T got = 0;
    ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<LPCVOID>(a), dst, n, &got);
    return size_t(got);
}

// 1 = inside the title image, 2 = readable private memory (heap), 3 = inside
// another loaded image (annotated, not dumped), 0 = not a usable pointer.
static int ClassifyPtr(uint64_t q, wchar_t* mod, size_t modCch, uintptr_t* modBase) {
    if (q < 0x10000 || q > 0x7FFFFFFFFFFFull) return 0;
    if (q >= g_imgBase && q < g_imgEnd) return 1;
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(reinterpret_cast<LPCVOID>(q), &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT) return 0;
    if (mbi.Type == MEM_IMAGE) {
        HMODULE m = nullptr;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                reinterpret_cast<LPCWSTR>(q), &m) || !m) return 0;
        wchar_t full[MAX_PATH] = L"";
        GetModuleFileNameW(m, full, MAX_PATH);
        wcsncpy_s(mod, modCch, PathFileName(full), _TRUNCATE);
        *modBase = uintptr_t(m);
        return 3;
    }
    if (mbi.Type != MEM_PRIVATE || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) || (mbi.Protect & 0xFF) == PAGE_EXECUTE) return 0;
    return 2;
}

static char   g_grp[24576]; // one dump group (lines separated by '\n'), diagnostics thread only (the game's apply thread)
static size_t g_grpLen = 0;
static uint64_t g_grpHash = 0;
static int    g_grpLines = 0;

static void GrpAdd(const char* fmt, ...) {
    if (g_grpLen + 700 >= sizeof(g_grp)) return;
    va_list ap; va_start(ap, fmt);
    int w = vsnprintf(g_grp + g_grpLen, sizeof(g_grp) - g_grpLen, fmt, ap);
    va_end(ap);
    if (w > 0) { g_grpLen += size_t(w); g_grp[g_grpLen++] = '\n'; ++g_grpLines; }
    g_grp[g_grpLen] = 0;
}

static void DumpBlock(const char* what, uintptr_t addr, size_t n, int depth, int* follows) {
    BYTE b[0x80];
    if (n > sizeof(b)) n = sizeof(b);
    size_t got = SafeCopy(addr, b, n);
    char hex[0x80 * 3 + 1]; size_t k = 0;
    for (size_t i = 0; i < got; ++i) k += size_t(snprintf(hex + k, 4, "%02X ", b[i]));
    hex[k] = 0;
    for (size_t i = 0; i < got; ++i) g_grpHash = (g_grpHash ^ b[i]) * 0x100000001B3ull;
    g_grpHash = (g_grpHash ^ got) * 0x100000001B3ull;
    char where[64] = "";
    if (addr >= g_imgBase && addr < g_imgEnd) snprintf(where, sizeof(where), " (title RVA 0x%llX)", (unsigned long long)(addr - g_imgBase));
    GrpAdd("%s%s addr=0x%llX%s +0x%llX bytes: %s%s", depth ? "    " : "  ", what, (unsigned long long)addr, where, (unsigned long long)got, hex, got < n ? "(short read)" : "");
    // Qwords that point somewhere interesting.
    char note[512]; size_t nl = 0; note[0] = 0;
    for (size_t o = 0; o + 8 <= got; o += 8) {
        uint64_t q; memcpy(&q, b + o, 8);
        wchar_t mod[64] = L""; uintptr_t mb = 0;
        int cls = ClassifyPtr(q, mod, 64, &mb);
        if (!cls) continue;
        if (cls == 3 && nl + 120 < sizeof(note))
            nl += size_t(snprintf(note + nl, sizeof(note) - nl, " +0x%llX->%ls+0x%llX", (unsigned long long)o, mod, (unsigned long long)(q - mb)));
        else if (cls == 1 && nl + 80 < sizeof(note))
            nl += size_t(snprintf(note + nl, sizeof(note) - nl, " +0x%llX->title+0x%llX", (unsigned long long)o, (unsigned long long)(q - g_imgBase)));
        else if (cls == 2 && nl + 60 < sizeof(note))
            nl += size_t(snprintf(note + nl, sizeof(note) - nl, " +0x%llX->heap", (unsigned long long)o));
        if (depth == 0 && follows && *follows > 0 && (cls == 1 || cls == 2)) {
            --*follows;
            char tag[48]; snprintf(tag, sizeof(tag), "follow +0x%llX", (unsigned long long)o);
            DumpBlock(tag, uintptr_t(q), 0x40, 1, nullptr);
        }
    }
    if (nl) GrpAdd("%s  pointers:%s", depth ? "    " : "  ", note);
}

// Logs one group when its bytes changed and its key has not logged for 200 ms.
// Each key (an argument, or an effect class) stops after DiagPerKeyMax groups.
struct DiagKey { uint64_t hash = 0, lastMs = 0; bool any = false; int emitted = 0; };
static void EmitGroup(DiagKey& k, const char* title) {
    uint64_t now = SinceAttachMs();
    bool changed = !k.any || k.hash != g_grpHash;
    if (!changed || (k.any && now - k.lastMs < 200) || k.emitted >= g_gh.diagPerKeyMax) return;
    if (!DiagBudget(g_grpLines + 1)) return;
    ++k.emitted;
    k.any = true; k.hash = g_grpHash; k.lastMs = now;
    LogMsg("diag t=%llu %s", (unsigned long long)now, title);
    for (char* p = g_grp; *p;) {
        char* e = strchr(p, '\n'); if (!e) break;
        *e = 0; LogMsg("%s", p); p = e + 1;
    }
}
static void GrpReset() { g_grpLen = 0; g_grp[0] = 0; g_grpHash = 0xCBF29CE484222325ull; g_grpLines = 0; }

// Dumps rcx/rdx/r8/r9 as the apply hook received them, and each effect object.
static void DiagApplyCall(void* pad, const void* list, uintptr_t a3, uintptr_t a4) {
    static SRWLOCK diagLock = SRWLOCK_INIT; // the dump buffers are shared; skip the call if another thread is dumping
    if (!TryAcquireSRWLockExclusive(&diagLock)) return;
    static DiagKey keys[4 + 8];
    const uintptr_t args[4] = { uintptr_t(pad), uintptr_t(list), a3, a4 };
    static const char* names[4] = { "rcx(pad)", "rdx(list)", "r8", "r9" };
    for (int i = 0; i < 4; ++i) {
        GrpReset();
        BYTE probe[8];
        if (SafeCopy(args[i], probe, 8) == 8) {
            int follows = 4;
            DumpBlock(names[i], args[i], 0x80, 0, &follows);
        } else {
            g_grpHash = (g_grpHash ^ args[i]) * 0x100000001B3ull;
            GrpAdd("  %s = 0x%llX (not a readable pointer)", names[i], (unsigned long long)args[i]);
        }
        char title[64]; snprintf(title, sizeof(title), "arg %s", names[i]);
        EmitGroup(keys[i], title);
    }
    ReadableCache rc;
    const void* const* objs = nullptr; uint32_t count = 0;
    if (!list || !rc.Check(list, 16)) { ReleaseSRWLockExclusive(&diagLock); return; }
    memcpy(&objs, list, sizeof(objs)); memcpy(&count, static_cast<const BYTE*>(list) + 8, sizeof(count));
    if (!objs || count == 0 || count > 64) { ReleaseSRWLockExclusive(&diagLock); return; }
    for (uint32_t i = 0; i < count && i < 8; ++i) {
        uintptr_t op = 0;
        if (SafeCopy(uintptr_t(objs) + i * 8, &op, 8) != 8 || !op) continue;
        GrpReset();
        uintptr_t vt = 0, g1 = 0;
        SafeCopy(op, &vt, 8);
        if (vt) SafeCopy(vt + 8, &g1, 8);
        char title[160];
        snprintf(title, sizeof(title), "effect object #%u of %u: vtable RVA 0x%llX, vtable[1] RVA 0x%llX", i, count,
                 (unsigned long long)(vt >= g_imgBase ? vt - g_imgBase : 0), (unsigned long long)(g1 >= g_imgBase ? g1 - g_imgBase : 0));
        int follows = 2;
        DumpBlock("object", op, 0x40, 0, &follows);
        // One key per effect class (vtable), not per list position.
        static uintptr_t clsVt[8]; static int clsN = 0;
        int ci = -1;
        for (int c = 0; c < clsN; ++c) if (clsVt[c] == vt) ci = c;
        if (ci < 0 && clsN < 8) { clsVt[clsN] = vt; ci = clsN++; }
        if (ci >= 0) EmitGroup(keys[4 + ci], title);
    }
    ReleaseSRWLockExclusive(&diagLock);
}

// Reads the effect list the title passed to apply. Every pointer is checked
// before it is read; the kind getter must be code inside the title image.
static void CaptureTitleEffects(const void* list) {
    ReadableCache rc;
    if (!list || !rc.Check(list, 16)) return;
    const void* const* objs = nullptr; uint32_t count = 0;
    memcpy(&objs, list, sizeof(objs));
    memcpy(&count, static_cast<const BYTE*>(list) + 8, sizeof(count));
    if (!objs || count == 0 || count > 64 || !rc.Check(objs, size_t(count) * sizeof(void*))) return;
    bool changed = false;
    // LogEffects: one log line per changed object, at most every 100 ms per (kind, side, vtable), but always the first.
    struct Seen { uint64_t sig = 0, ms = 0; uint32_t key = 0; };
    static Seen seen[64]; static int seenN = 0; // game thread only
    static bool sideNote = false;
    for (uint32_t i = 0; i < count; ++i) {
        const BYTE* obj = static_cast<const BYTE*>(objs[i]);
        if (!obj || !rc.Check(obj, 0x20)) continue;
        uintptr_t vt = 0; memcpy(&vt, obj, sizeof(vt));
        if (!InImageData(vt, 16)) continue;
        uintptr_t getter = 0; memcpy(&getter, reinterpret_cast<const void*>(vt + 8), sizeof(getter));
        if (!InImageExec(getter)) continue;
        GameEffect e;
        e.kind = reinterpret_cast<PFN_TitleKind>(getter)(obj);
        memcpy(&e.target, obj + 8, 4);
        memcpy(e.v, obj + 0x10, 16);
        int r = GFX_IGNORED;
        if (g_gh.triggers || g_gh.lightbar) {
            AcquireSRWLockExclusive(&g_gameLock);
            GameOverlay before = g_gameOv;
            r = ApplyGameEffect(g_gameOv, e, g_gh.layout, g_gh.triggers != 0, g_gh.lightbar != 0);
            if (memcmp(&before, &g_gameOv, sizeof(before)) != 0) changed = true;
            ReleaseSRWLockExclusive(&g_gameLock);
        }
        if (g_gh.logEffects) {
            if (!sideNote && g_gh.layout == GFX_LAYOUT_BYTES && e.target <= 1) {
                sideNote = true;
                LogMsg("GameHook: note: effect objects carry side %u at +8 (0/1), not 2/3/4 as Layout=bytes expects; this looks like Layout=floats", e.target);
            }
            // What the decode would do, without touching the live overlay.
            GameOverlay scratch;
            int dry = ApplyGameEffect(scratch, e, g_gh.layout, true, true);
            const BYTE* out = scratch.ltSet ? scratch.lt : (scratch.rtSet ? scratch.rt : nullptr);
            if (e.kind == 0 || e.kind == 10) out = (e.target != 0 ? scratch.rtRumOn : scratch.ltRumOn) ? out : nullptr;
            uint64_t sig = uint64_t(uint32_t(e.kind)) * 0x9E3779B97F4A7C15ull ^ (uint64_t(e.target) << 40);
            for (int k = 0; k < 16; ++k) sig = (sig ^ e.v[k]) * 0x100000001B3ull;
            uint32_t key = uint32_t(e.kind) * 31u + e.target * 7u + uint32_t(vt >> 4);
            Seen* s = nullptr;
            for (int k = 0; k < seenN; ++k) if (seen[k].key == key) { s = &seen[k]; break; }
            uint64_t now = SinceAttachMs();
            if (!s && seenN < 64) { s = &seen[seenN++]; s->key = key; s->sig = 0; s->ms = 0; }
            if (s && (s->ms == 0 || (s->sig != sig && now - s->ms >= 100))) {
                s->sig = sig; s->ms = now ? now : 1;
                LogRawEffect(e, r, dry, out, vt, getter);
            }
        }
    }
    if (changed) g_gameSeq.fetch_add(1, std::memory_order_release);
}

static uint8_t TitleApplyHook(void* pad, const void* list, uintptr_t a3, uintptr_t a4) {
    PFN_TitleApply orig = g_origApply.load(std::memory_order_acquire);
    uint8_t result = orig ? orig(pad, list, a3, a4) : 0;
    if (g_gh.logEffects) {
        static uintptr_t seenVt[8]; static int seenVtN = 0;
        uintptr_t pv = 0; SafeCopy(uintptr_t(pad), &pv, 8);
        bool known = false;
        for (int i = 0; i < seenVtN; ++i) if (seenVt[i] == pv) known = true;
        if (!known && seenVtN < 8 && FxBudget(1)) {
            seenVt[seenVtN++] = pv;
            LogMsg("GameHook: apply called t=%llu pad=0x%llX pad vtable RVA 0x%llX list=0x%llX r8=0x%llX r9=0x%llX", (unsigned long long)SinceAttachMs(),
                   (unsigned long long)uintptr_t(pad), (unsigned long long)(pv >= g_imgBase ? pv - g_imgBase : 0), (unsigned long long)uintptr_t(list),
                   (unsigned long long)a3, (unsigned long long)a4);
        }
        if (g_gh.logEffects >= 2) DiagApplyCall(pad, list, a3, a4);
    }
    CaptureTitleEffects(list);
    return result;
}

// Is `p` code in a module the loader knows (jaxe.exe, a DLL)? Fills its name.
static bool InLoaderModule(uintptr_t p, wchar_t* name, DWORD cch) {
    HMODULE m = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(p), &m) || !m) return false;
    if (name && cch) { name[0] = 0; GetModuleFileNameW(m, name, cch); }
    return true;
}

// Finding the title. jaxe maps it with LoadLibraryExW, so it is a loader
// module: list the modules with a toolhelp snapshot (kernel32, no psapi) and
// let SelectTitleModule pick ([GameHook] Module by name; after PreferNameSec,
// an acceptable fallback: x64, executable section, hints fit, not jaxe/SDL3/
// this .asi/system/under the jaxe folder/in FallbackExclude; .exe over .dll,
// then the largest). Last, a memory scan for images outside the loader list.
struct ModuleList {
    ModuleEntry e[512];
    wchar_t     name[512][MAX_PATH];
    wchar_t     path[512][MAX_PATH];
    int         n = 0;
};
static ModuleList g_mods; // GameHookThread / HapticsThread, one at a time (g_modsLock)
static SRWLOCK    g_modsLock = SRWLOCK_INIT;
static wchar_t    g_jaxeRoots[2][MAX_PATH];
static int        g_jaxeRootCount = 0;
static wchar_t    g_jaxeCache[MAX_PATH] = L""; // %LOCALAPPDATA%\jaxe\cache\images: jaxe's mapped title images

// jaxe's folder: the directory of the host exe, and its bin\ subtree.
static void InitJaxeRoots() {
    if (g_jaxeRootCount) return;
    wchar_t lad[MAX_PATH] = L"";
    DWORD ln = GetEnvironmentVariableW(L"LOCALAPPDATA", lad, MAX_PATH);
    if (ln && ln < MAX_PATH - 32) swprintf(g_jaxeCache, MAX_PATH, L"%ls\\jaxe\\cache\\images", lad);
    wchar_t exe[MAX_PATH] = L"";
    DWORD len = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    if (!len || len >= MAX_PATH) return;
    wchar_t* slash = nullptr;
    for (wchar_t* c = exe; *c; ++c) if (*c == L'\\' || *c == L'/') slash = c;
    if (!slash) return;
    *slash = 0;
    wcsncpy_s(g_jaxeRoots[0], exe, _TRUNCATE);
    swprintf(g_jaxeRoots[1], MAX_PATH, L"%ls\\bin", exe);
    g_jaxeRootCount = 2;
}

static bool HeaderReadable(uintptr_t p) {
    MEMORY_BASIC_INFORMATION mbi{};
    return VirtualQuery(reinterpret_cast<void*>(p), &mbi, sizeof(mbi)) && mbi.State == MEM_COMMIT &&
           !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) && (mbi.Protect & 0xFF) != PAGE_EXECUTE &&
           uintptr_t(mbi.BaseAddress) + mbi.RegionSize >= p + 0x1000;
}

static bool PeHasExecSection(const PeView& v) {
    for (int i = 0; i < v.nsec; ++i) if (v.sec[i].ch & 0x20000000u) return true;
    return false;
}

static bool SnapshotModules(ModuleList* L) {
    L->n = 0;
    InitJaxeRoots();
    HANDLE snap = INVALID_HANDLE_VALUE;
    for (int tries = 0; tries < 5 && snap == INVALID_HANDLE_VALUE; ++tries) {
        snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
        if (snap == INVALID_HANDLE_VALUE && GetLastError() != ERROR_BAD_LENGTH) break;
    }
    if (snap == INVALID_HANDLE_VALUE) return false;
    wchar_t winDir[MAX_PATH] = L"";
    GetSystemWindowsDirectoryW(winDir, MAX_PATH);
    MODULEENTRY32W me{}; me.dwSize = sizeof(me);
    for (BOOL ok = Module32FirstW(snap, &me); ok && L->n < 512; ok = Module32NextW(snap, &me)) {
        int i = L->n++;
        wcsncpy_s(L->name[i], me.szModule, _TRUNCATE);
        wcsncpy_s(L->path[i], me.szExePath, _TRUNCATE);
        ModuleEntry& m = L->e[i];
        m = ModuleEntry();
        m.name = L->name[i];
        m.base = uint64_t(uintptr_t(me.modBaseAddr));
        m.size = me.modBaseSize;
        m.system = PathUnderDir(L->path[i], winDir);
        for (int r = 0; r < g_jaxeRootCount; ++r) if (PathUnderDir(L->path[i], g_jaxeRoots[r])) m.underJaxe = true;
        m.jaxeCache = g_jaxeCache[0] && PathUnderDir(L->path[i], g_jaxeCache);
        PeView v;
        if (HeaderReadable(uintptr_t(me.modBaseAddr)) && ParsePe64(me.modBaseAddr, 0x1000, &v)) {
            m.x64 = true; m.size = v.sizeOfImage; m.exe = !v.dll; m.hasExec = PeHasExecSection(v);
        }
    }
    CloseHandle(snap);
    return true;
}

static const wchar_t* SelfModuleName() {
    static wchar_t self[MAX_PATH] = L"";
    if (!self[0]) {
        wchar_t full[MAX_PATH] = L"";
        GetModuleFileNameW(g_hModule, full, MAX_PATH);
        wcsncpy_s(self, PathFileName(full), _TRUNCATE);
    }
    return self;
}

// "name@0xBASE/0xSIZE, ..." for up to 8 modules over 16 MiB (caller holds g_modsLock).
static void FormatBigModules(const ModuleList& L, char* out, size_t cap) {
    int idx[8];
    int k = LargestModules(L.e, L.n, 16ull << 20, idx, 8);
    size_t used = 0; out[0] = 0;
    for (int j = 0; j < k && used + 1 < cap; ++j) {
        int w = snprintf(out + used, cap - used, "%s%ls@0x%llX/0x%llX", j ? ", " : "", L.name[idx[j]],
                         (unsigned long long)L.e[idx[j]].base, (unsigned long long)L.e[idx[j]].size);
        if (w < 0) break;
        used += size_t(w) < cap - used ? size_t(w) : cap - used - 1;
    }
    if (!k) snprintf(out, cap, "none");
}

// [GameHook] ListModules: every loaded module (name, full path, base, SizeOfImage).
static void LogModuleListLocked(const ModuleList& L, const char* why) {
    LogMsg("GameHook: module list (%s), %d modules:", why, L.n);
    for (int i = 0; i < L.n; ++i)
        LogMsg("GameHook:   module %ls  path=%ls  base=0x%llX  SizeOfImage=0x%llX", L.name[i], L.path[i],
               (unsigned long long)L.e[i].base, (unsigned long long)L.e[i].size);
}

// Status for "not found yet" / timeout: the 8 biggest modules, plus the full
// list with ListModules=1 (the periodic full lists stop after 10 per session).
static void LogTitleSearchStatus(const char* what, bool timeout) {
    static char list[2048];
    static int fullLists = 0;
    AcquireSRWLockExclusive(&g_modsLock);
    bool ok = SnapshotModules(&g_mods);
    DWORD err = ok ? 0 : GetLastError();
    if (ok) FormatBigModules(g_mods, list, sizeof(list));
    int n = g_mods.n;
    if (ok) {
        LogMsg("GameHook: title module %s; %d modules loaded, over 16 MiB: %s", what, n, list);
        if (g_gh.listModules && (timeout || fullLists < 10)) { ++fullLists; LogModuleListLocked(g_mods, timeout ? "at timeout" : "periodic"); }
    } else {
        LogMsg("GameHook: title module %s; module snapshot failed (err=%lu)", what, err);
    }
    ReleaseSRWLockExclusive(&g_modsLock);
}

static bool ImgRead(void* ctx, uint32_t rva, void* dst, size_t n) {
    SIZE_T got = 0;
    return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(uintptr_t(ctx) + rva), dst, n, &got) && got == n;
}

// Log-once helper keyed by an address (or address ^ tag).
static bool FirstTime(uintptr_t key) {
    static uintptr_t seen[256]; static int cnt = 0;
    for (int i = 0; i < cnt; ++i) if (seen[i] == key) return false;
    if (cnt < 256) seen[cnt++] = key;
    return true;
}

// Last fallback: committed image allocations that are not in the loader list
// (a manually mapped title would be one): x64 PE, >= 64 MiB, ImageSize and the
// hints fit, executable section. Each is logged once with a name if readable.
static int ScanMemoryForTitle(const uint64_t* loaderBases, int nBases, const TitleRules& r, uintptr_t* base, PeView* pe, bool diag) {
    int found = 0;
    uintptr_t a = 0x10000;
    MEMORY_BASIC_INFORMATION mbi{};
    while (a < 0x7FFFFFFF0000ull && VirtualQuery(reinterpret_cast<void*>(a), &mbi, sizeof(mbi))) {
        uintptr_t rb = uintptr_t(mbi.BaseAddress), next = rb + mbi.RegionSize;
        if (next <= a) break;
        if (mbi.State == MEM_COMMIT && mbi.BaseAddress == mbi.AllocationBase && mbi.RegionSize >= 0x1000 &&
            !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) && (mbi.Protect & 0xFF) != PAGE_EXECUTE) {
            bool inList = false;
            for (int i = 0; i < nBases; ++i) if (loaderBases[i] == rb) { inList = true; break; }
            const BYTE* h = reinterpret_cast<const BYTE*>(rb);
            PeView v;
            if (!inList && h[0] == 'M' && h[1] == 'Z' && ParsePe64(h, 0x1000, &v) && v.sizeOfImage >= kTitleMinSize &&
                ImageSizeAccepts(r.imageSize, v.sizeOfImage) && RvaHintsFit(v.sizeOfImage, r.applyRva, r.slotRva) && PeHasExecSection(v)) {
                if (diag && FirstTime(rb ^ 0x5CA9)) {
                    char nm[260] = "";
                    int k = ImageIdentity(ImgRead, reinterpret_cast<void*>(rb), v.sizeOfImage, nm, sizeof(nm));
                    LogMsg("GameHook: PE image outside the loader list at 0x%llX SizeOfImage 0x%X (%s%s%s)", (unsigned long long)rb,
                           v.sizeOfImage, v.dll ? "dll" : "exe", k ? (k == 1 ? ", pdb " : ", export ") : "", k ? nm : "");
                }
                if (found == 0) { *base = rb; *pe = v; }
                ++found;
            }
        }
        a = next;
    }
    return found;
}

struct TitleSearch {
    bool allowFallback = true;  // false while the named module is still preferred
    bool hintsNeeded   = false; // fallbacks must fit ApplyRva/SlotRva
    bool diag          = false; // GameHookThread: module list, diff and skip logs
};

// Finds the title image. Returns the number of candidates (only 1 is usable);
// the first goes to *base / *pe, its path (if a module) to `path`, and how it
// was found to *how (TITLE_BY_NAME, TITLE_BY_SIZE, 3 = memory scan).
static int FindTitleImage(uintptr_t* base, PeView* pe, wchar_t* path = nullptr, int* how = nullptr, const TitleSearch* tsIn = nullptr) {
    TitleSearch ts; if (tsIn) ts = *tsIn;
    TitleRules r;
    r.want = g_gh.module; r.buildHash = g_gh.buildHash; r.imageSize = g_gh.imageSize; r.selfName = SelfModuleName(); r.excludeList = g_gh.fallbackExclude;
    r.allowFallback = ts.allowFallback;
    if (ts.hintsNeeded) { r.applyRva = g_gh.sig[0] ? 0 : g_gh.applyRva; r.slotRva = g_gh.slotRva; }
    static uint64_t prev[512]; static int prevN = 0; static bool listed = false;
    uint64_t bases[512]; int nBases = 0;
    int sel = -1;
    TitlePick pk;
    uintptr_t b = 0;
    wchar_t p[MAX_PATH] = L"";
    AcquireSRWLockExclusive(&g_modsLock);
    if (SnapshotModules(&g_mods)) {
        if (ts.diag && g_gh.listModules) {
            if (!listed) { LogModuleListLocked(g_mods, "first look"); listed = true; }
            else for (int i = 0; i < g_mods.n; ++i) {
                bool old = false;
                for (int k = 0; k < prevN; ++k) if (prev[k] == g_mods.e[i].base) { old = true; break; }
                if (!old) LogMsg("GameHook: new module %ls  path=%ls  base=0x%llX  SizeOfImage=0x%llX", g_mods.name[i], g_mods.path[i],
                                 (unsigned long long)g_mods.e[i].base, (unsigned long long)g_mods.e[i].size);
            }
            prevN = g_mods.n;
            for (int i = 0; i < g_mods.n; ++i) prev[i] = g_mods.e[i].base;
        }
        if (ts.diag) {
            TitleRules full = r; full.allowFallback = true; // the reason a big module is not a candidate
            for (int i = 0; i < g_mods.n; ++i) {
                const ModuleEntry& me = g_mods.e[i];
                if (TitleNameMatches(me, r)) {
                    int why = NamedReject(me, r);
                    if (why != REJ_NONE && Verbose() && FirstTime(uintptr_t(me.base) ^ 0x11))
                        LogMsg("GameHook: skipping %ls at 0x%llX SizeOfImage 0x%llX as a named title (Module/BuildHash match): %s", g_mods.name[i],
                               (unsigned long long)me.base, (unsigned long long)me.size, TitleRejectText(why));
                    continue;
                }
                int why = FallbackReject(me, full);
                if (why != REJ_NONE && why != REJ_TOO_SMALL && why != REJ_NOT_X64 && Verbose() && FirstTime(uintptr_t(me.base)))
                    LogMsg("GameHook: skipping %ls at 0x%llX SizeOfImage 0x%llX as a fallback title: %s", g_mods.name[i],
                           (unsigned long long)me.base, (unsigned long long)me.size, TitleRejectText(why));
            }
        }
        sel = SelectTitleModule(g_mods.e, g_mods.n, r, &pk);
        if (sel >= 0) { b = uintptr_t(g_mods.e[sel].base); wcsncpy_s(p, g_mods.path[sel], _TRUNCATE); }
        static bool choiceLogged = false;
        if (sel >= 0 && pk.how == TITLE_BY_NAME && pk.nameMatches > 1 && !pk.byHash && !choiceLogged) {
            choiceLogged = true;
            LogMsg("GameHook: %d modules match Module=%ls and fit the hints, none contains BuildHash %ls; picked %ls (earlier pattern, then largest)",
                   pk.nameMatches, g_gh.module, g_gh.buildHash, g_mods.name[sel]);
        }
        for (int i = 0; i < g_mods.n; ++i) bases[nBases++] = g_mods.e[i].base;
    }
    ReleaseSRWLockExclusive(&g_modsLock);
    if (sel >= 0 && HeaderReadable(b) && ParsePe64(reinterpret_cast<const BYTE*>(b), 0x1000, pe)) {
        *base = b;
        if (path) wcsncpy_s(path, MAX_PATH, p, _TRUNCATE);
        if (how) *how = pk.how | (pk.byHash ? 0x10 : 0);
        return 1;
    }
    if (!ts.allowFallback) return 0;
    static uint64_t lastScan = 0;
    uint64_t now = NowMs();
    if (ts.diag && lastScan && now - lastScan < 5000) return 0; // the sweep is not free: every 5 s
    lastScan = now;
    int n = ScanMemoryForTitle(bases, nBases, r, base, pe, ts.diag);
    if (n && path) path[0] = 0;
    if (n && how) *how = 3;
    return n;
}

// Searches the readable parts of the image's executable sections.
static int ScanExecForSignature(uintptr_t base, const PeView& pe, const int16_t* pat, int patLen, uintptr_t* hit) {
    int total = 0;
    for (int s = 0; s < pe.nsec; ++s) {
        if (!(pe.sec[s].ch & 0x20000000u)) continue;
        uintptr_t p = base + pe.sec[s].va, end = p + pe.sec[s].vsize;
        while (p < end) {
            MEMORY_BASIC_INFORMATION mbi{};
            if (!VirtualQuery(reinterpret_cast<void*>(p), &mbi, sizeof(mbi))) break;
            uintptr_t re = uintptr_t(mbi.BaseAddress) + mbi.RegionSize; if (re > end) re = end;
            bool readable = mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) && (mbi.Protect & 0xFF) != PAGE_EXECUTE;
            if (readable && re > p) {
                size_t offs[2];
                int n = FindPattern(reinterpret_cast<const BYTE*>(p), size_t(re - p), pat, patLen, offs, 2);
                if (n > 0 && total == 0) *hit = p + offs[0];
                total += n;
            }
            p = re;
        }
    }
    return total;
}

// Finds the vtable slot that holds `fn` in the non-executable sections.
static int ScanDataForPointer(uintptr_t base, const PeView& pe, uintptr_t fn, uintptr_t* slot) {
    int total = 0;
    for (int s = 0; s < pe.nsec; ++s) {
        if (pe.sec[s].ch & 0x20000000u) continue;
        uintptr_t p = base + pe.sec[s].va, end = p + (pe.sec[s].vsize & ~uintptr_t(7));
        while (p < end) {
            MEMORY_BASIC_INFORMATION mbi{};
            if (!VirtualQuery(reinterpret_cast<void*>(p), &mbi, sizeof(mbi))) break;
            uintptr_t re = uintptr_t(mbi.BaseAddress) + mbi.RegionSize; if (re > end) re = end;
            bool readable = mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) && (mbi.Protect & 0xFF) != PAGE_EXECUTE;
            if (readable)
                for (uintptr_t q = (p + 7) & ~uintptr_t(7); q + 8 <= re; q += 8)
                    if (*reinterpret_cast<const uintptr_t*>(q) == fn) { if (total == 0) *slot = q; ++total; }
            p = re > p ? re : p + 0x1000;
        }
    }
    return total;
}

// 0 = title not found (keep searching), 1 = finished (hooked, or a definite
// failure that was logged), 2 = title found but its slot does not hold the
// apply pointer yet (retry every 1 s; slotElapsedMs is the time since the first
// such try, and 60 s ends it).
enum { HOOK_SEARCH = 0, HOOK_DONE = 1, HOOK_RETRY_SLOT = 2 };
static int InstallTitleHook(bool allowFallback, uint64_t slotElapsedMs) {
    uintptr_t base = 0; PeView pe;
    wchar_t path[MAX_PATH] = L""; int how = 0;
    TitleSearch ts; ts.allowFallback = allowFallback; ts.hintsNeeded = g_gh.useRvaHints != 0; ts.diag = true;
    int images = FindTitleImage(&base, &pe, path, &how, &ts);
    if (images == 0) return HOOK_SEARCH; // the caller retries and logs status every 30 s
    if (images > 1) {
        static bool logged = false;
        if (!logged) LogMsg("GameHook: %d title-image candidates in memory; set [GameHook] Module (or ImageSize) to pick one", images);
        logged = true;
        return HOOK_SEARCH;
    }
    g_imgBase = base; g_imgEnd = base + pe.sizeOfImage; g_pe = pe;
    static uintptr_t foundLogged = 0;
    if (foundLogged != base) {
        foundLogged = base;
        LogMsg("GameHook: title module found (%s): %ls at 0x%llX SizeOfImage 0x%X, %d sections",
               (how & 0xF) == TITLE_BY_NAME ? ((how & 0x10) ? "Module/BuildHash name, BuildHash matched" : "Module name")
                   : ((how & 0xF) == TITLE_BY_SIZE ? ((how & 0x10) ? "fallback: best acceptable module, BuildHash matched" : "fallback: best acceptable module") : "memory scan"),
               path[0] ? path : L"(not a loader module)", (unsigned long long)base, pe.sizeOfImage, pe.nsec);
    }

    uintptr_t fn = 0;
    if (g_gh.sig[0]) {
        static int16_t pat[256];
        int patLen = ParsePattern(g_gh.sig, pat, 256);
        if (patLen < 8) { LogMsg("GameHook: ApplySignature unusable (%d bytes; need >= 8)", patLen); return HOOK_DONE; }
        uintptr_t hit = 0;
        int n = ScanExecForSignature(base, pe, pat, patLen, &hit);
        if (n != 1) { LogMsg("GameHook: ApplySignature matched %d times (need exactly 1); not hooking", n); return HOOK_DONE; }
        fn = hit + intptr_t(g_gh.sigOffset);
        LogMsg("GameHook: signature hit at RVA 0x%llX (apply RVA 0x%llX)", (unsigned long long)(hit - base), (unsigned long long)(fn - base));
    } else if (g_gh.useRvaHints) {
        if (!RvaHintsFit(pe.sizeOfImage, g_gh.applyRva, g_gh.slotRva)) {
            LogMsg("GameHook: ApplyRva 0x%llX / SlotRva 0x%llX do not fit SizeOfImage 0x%X (another exe build?); not hooking",
                   (unsigned long long)g_gh.applyRva, (unsigned long long)g_gh.slotRva, pe.sizeOfImage);
            return HOOK_DONE;
        }
        fn = base + uintptr_t(g_gh.applyRva);
        static uintptr_t hintLogged = 0;
        if (hintLogged != base && Verbose()) { hintLogged = base; LogMsg("GameHook: no signature; using the ApplyRva hint 0x%llX", (unsigned long long)g_gh.applyRva); }
    } else {
        LogMsg("GameHook: no ApplySignature and UseRvaHints=0; not hooking");
        return HOOK_DONE;
    }
    if (!InImageExec(fn)) { LogMsg("GameHook: apply 0x%llX is not code in the image; not hooking", (unsigned long long)fn); return HOOK_DONE; }

    uintptr_t slot = 0;
    if (g_gh.useRvaHints && g_gh.slotRva) {
        if (!RvaHintsFit(pe.sizeOfImage, 0, g_gh.slotRva)) {
            LogMsg("GameHook: SlotRva 0x%llX does not fit SizeOfImage 0x%X; not hooking", (unsigned long long)g_gh.slotRva, pe.sizeOfImage);
            return HOOK_DONE;
        }
        slot = base + uintptr_t(g_gh.slotRva);
    } else {
        int n = ScanDataForPointer(base, pe, fn, &slot);
        if (n != 1) { LogMsg("GameHook: %d data slots hold the apply pointer (need exactly 1); not hooking", n); return HOOK_DONE; }
    }
    ReadableCache rc;
    if (!InImageData(slot, 8) || !rc.Check(reinterpret_cast<void*>(slot), 8)) {
        if (slotElapsedMs < 60000) {
            static uintptr_t unreadLogged = 0;
            if (unreadLogged != slot) { unreadLogged = slot; LogMsg("GameHook: slot RVA 0x%llX is not readable data in the image (yet); retrying every 1 s for up to 60 s", (unsigned long long)(slot - base)); }
            return HOOK_RETRY_SLOT;
        }
        LogMsg("GameHook: slot RVA 0x%llX is still not readable data in the image after 60 s; not hooking", (unsigned long long)(slot - base));
        return HOOK_DONE;
    }
    uintptr_t cur = *reinterpret_cast<const volatile uintptr_t*>(slot);
    if (cur != fn) {
        wchar_t mod[MAX_PATH] = L"";
        // Code in another loader module (jaxe's own hook). The title itself is a
        // loader module too, so a pointer inside it does not count.
        bool jaxeOwned = !(cur >= g_imgBase && cur < g_imgEnd) && InLoaderModule(cur, mod, MAX_PATH);
        if (!jaxeOwned) {
            // Nothing recognisable yet (the vtable may be filled in later): look again every second.
            if (slotElapsedMs >= 60000) {
                LogMsg("GameHook: slot RVA 0x%llX still holds 0x%llX, not the apply method 0x%llX, after 60 s; not hooking",
                       (unsigned long long)(slot - base), (unsigned long long)cur, (unsigned long long)fn);
                return HOOK_DONE;
            }
            static uintptr_t retryLogged = 0;
            if (retryLogged != slot) {
                retryLogged = slot;
                LogMsg("GameHook: slot RVA 0x%llX holds 0x%llX, not the apply method 0x%llX (yet); retrying every 1 s for up to 60 s",
                       (unsigned long long)(slot - base), (unsigned long long)cur, (unsigned long long)fn);
            }
            return HOOK_RETRY_SLOT;
        }
        if (!(jaxeOwned && g_gh.chainJaxe)) {
            if (g_jaxeNativeOn.load(std::memory_order_relaxed))
                LogMsg("GameHook: slot holds 0x%llX, not the apply method 0x%llX (code in %ls); not hooking. "
                       "DisableJaxeNative=1 came too late: jaxe had already redirected the apply slot, so it read its switches before this .asi loaded "
                       "(or this jaxe build does not honour JAXE_DS_TRIGGERS), and its own DualSense writes will alternate with ours. "
                       "Fix: put JAXE_DS_TRIGGERS=0;JAXE_DS_HAPTICS=0 in the launcher under System > Advanced switches; "
                       "as a last resort set [GameHook] ChainJaxeHook=1 (jaxe then keeps writing its own reports)",
                       (unsigned long long)cur, (unsigned long long)fn, mod);
            else
                LogMsg("GameHook: slot holds 0x%llX, not the apply method 0x%llX (code in %ls); not hooking. "
                       "jaxe's JAXE_DS_TRIGGERS swaps this slot itself. Set [General] DisableJaxeNative=1 (the default), "
                       "or put JAXE_DS_TRIGGERS=0;JAXE_DS_HAPTICS=0 in the launcher under System > Advanced switches, "
                       "or as a last resort set [GameHook] ChainJaxeHook=1",
                       (unsigned long long)cur, (unsigned long long)fn, mod);
            return HOOK_DONE;
        }
        LogMsg("GameHook: slot already redirected into %ls; chaining (ChainJaxeHook=1)%s", mod,
               g_jaxeNativeOn.load(std::memory_order_relaxed)
                   ? "; DisableJaxeNative=1 came too late for this jaxe, so its own DualSense writes continue beside ours" : "");
    }
    DWORD oldProt = 0;
    if (!VirtualProtect(reinterpret_cast<void*>(slot), 8, PAGE_READWRITE, &oldProt)) {
        LogMsg("GameHook: VirtualProtect failed (err=%lu); not hooking", GetLastError());
        return HOOK_DONE;
    }
    g_origApply.store(reinterpret_cast<PFN_TitleApply>(cur), std::memory_order_release);
    void* prev = InterlockedCompareExchangePointer(reinterpret_cast<void* volatile*>(slot),
                                                   reinterpret_cast<void*>(&TitleApplyHook), reinterpret_cast<void*>(cur));
    DWORD tmp = 0;
    VirtualProtect(reinterpret_cast<void*>(slot), 8, oldProt, &tmp);
    if (prev != reinterpret_cast<void*>(cur)) {
        LogMsg("GameHook: slot changed while hooking; retrying");
        return HOOK_RETRY_SLOT;
    }
    g_applySlot = reinterpret_cast<void* volatile*>(slot);
    g_titleHooked.store(true, std::memory_order_release);
    LogMsg("GameHook: title pad-apply hooked (slot RVA 0x%llX, original 0x%llX)", (unsigned long long)(slot - base), (unsigned long long)cur);
    return HOOK_DONE;
}

// FreeLibrary only (not process exit): put the original pointer back.
static void RemoveTitleHook() {
    if (!g_titleHooked.load(std::memory_order_acquire) || !g_applySlot) return;
    DWORD oldProt = 0;
    if (!VirtualProtect((void*)g_applySlot, 8, PAGE_READWRITE, &oldProt)) return;
    InterlockedCompareExchangePointer(g_applySlot, reinterpret_cast<void*>(g_origApply.load()), reinterpret_cast<void*>(&TitleApplyHook));
    DWORD tmp = 0;
    VirtualProtect((void*)g_applySlot, 8, oldProt, &tmp);
    g_titleHooked.store(false);
}

static bool SdlLoaded() { return GetModuleHandleW(L"SDL3.dll") != nullptr; }

static void LogCoexistence() {
    char trig[16] = "", light[32] = "", ds[16] = "";
    GetEnvironmentVariableA("JAXE_DS_TRIGGERS", trig, sizeof(trig));
    GetEnvironmentVariableA("JAXE_DS_LIGHTBAR", light, sizeof(light));
    GetEnvironmentVariableA("JAXE_DUALSENSE", ds, sizeof(ds));
    bool sdl = SdlLoaded();
    if (Verbose()) LogMsg("Coexistence: SDL3.dll loaded=%d JAXE_DS_TRIGGERS='%s' JAXE_DS_LIGHTBAR='%s' JAXE_DUALSENSE='%s' ExclusiveOutput=%d DisableJaxeNative=%d",
           sdl ? 1 : 0, trig, light, ds, g_exclusiveOutput.load(), g_jaxeNativeOn.load());
    if (trig[0] == '1' && !g_gh.chainJaxe && g_gh.titleHook && g_gh.Wanted())
        LogMsg("Coexistence: JAXE_DS_TRIGGERS=1 redirects the same slot; our title hook will refuse it "
               "(set [General] DisableJaxeNative=1, or ChainJaxeHook=1 as a last resort)");
}

// Where jaxe looks for SDL3.dll: the folder JAXE_SDL_PATH names, else the host exe's folder.
static bool SdlFileExists(wchar_t* path, size_t cap) {
    wchar_t dir[MAX_PATH * 2] = L"";
    DWORD n = GetEnvironmentVariableW(L"JAXE_SDL_PATH", dir, DWORD(sizeof(dir) / sizeof(dir[0])));
    if (n == 0 || n >= sizeof(dir) / sizeof(dir[0])) {
        n = GetModuleFileNameW(nullptr, dir, DWORD(sizeof(dir) / sizeof(dir[0])));
        if (n == 0 || n >= sizeof(dir) / sizeof(dir[0])) { path[0] = 0; return false; }
        wchar_t* slash = nullptr;
        for (wchar_t* c = dir; *c; ++c) if (*c == L'\\' || *c == L'/') slash = c;
        if (slash) *slash = 0;
    }
    swprintf(path, cap, L"%ls\\SDL3.dll", dir);
    return GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES;
}

// Once a pad is open (or SDL3 shows up): is SDL3 the pad source, as our SDL hooks need?
static void ReportSdlPadSource(bool loaded) {
    if (loaded) { LogMsg("JaxeNative: SDL3.dll is loaded in jaxe; SDL is the pad source, so our rumble and effect hooks see jaxe's calls"); return; }
    wchar_t where[MAX_PATH * 2 + 16] = L"";
    const bool there = SdlFileExists(where, sizeof(where) / sizeof(where[0]));
    const char* fix = "Fix: put JAXE_DS_TRIGGERS=0;JAXE_DS_HAPTICS=0 in the launcher under System > Advanced switches (the launcher then keeps SDL), "
                      "or as a last resort set [GameHook] ChainJaxeHook=1 (jaxe keeps writing its own reports)";
    if (there)
        LogMsg("JaxeNative: WARNING SDL3.dll exists (%ls) but jaxe did not load it, so jaxe reads the pad itself: its rumble writes alternate with ours and our SDL hooks see nothing. %s. %s",
               where,
               g_jaxeNativeOn.load() ? "DisableJaxeNative=1 was too late: jaxe read JAXE_SDL_PATH before this .asi loaded"
                                     : "DisableJaxeNative=0, so JAXE_SDL_PATH was left alone (set [General] DisableJaxeNative=1 to let this .asi clear the launcher's no-sdl)",
               fix);
    else
        LogMsg("JaxeNative: WARNING no SDL3.dll next to jaxe (looked for %ls): this jaxe build has no SDL pad source (older builds read the pad over XInput/HID themselves), "
               "so our SDL rumble hooks see nothing, jaxe's own writes alternate with ours, and only the title hook can carry effects. %s", where, fix);
}

static DWORD WINAPI GameHookThread(LPVOID) {
    uint64_t start = NowMs();
    bool coexLogged = false, done = !(g_gh.titleHook && g_gh.Wanted()), lostLogged = false, sdlChecked = false;
    uint64_t nextStatus = start + 30000, slotSince = 0;
    if (!done)
        LogMsg("GameHook: looking for the title module (Module=%ls, BuildHash=%ls, ImageSize=%s0x%llX, fallback after %d s, timeout %d s)", g_gh.module, g_gh.buildHash,
               g_gh.imageSize == 0 ? "any " : ((g_gh.imageSize & 0xFFF) ? "~" : "== "),
               (unsigned long long)g_gh.imageSize, g_gh.preferNameSec, g_gh.scanTimeout);
    while (g_running.load()) {
        uint64_t now = NowMs();
        if (!coexLogged && now - start >= 15000) { LogCoexistence(); coexLogged = true; }
        if (!sdlChecked) {
            // SDL3 starts with the title's input, after the .asi: report it once a pad is open (or SDL shows up).
            if (SdlLoaded()) { ReportSdlPadSource(true); sdlChecked = true; }
            else if (now - start >= 45000 && g_openCount.load(std::memory_order_relaxed) > 0) { ReportSdlPadSource(false); sdlChecked = true; }
            else if (now - start >= 600000) sdlChecked = true; // no pad ever opened: nothing to say
        }
        if (!done) {
            bool allowFallback = now - start >= uint64_t(g_gh.preferNameSec) * 1000;
            int r = InstallTitleHook(allowFallback, slotSince ? now - slotSince : 0);
            if (r == HOOK_DONE) done = true;
            else if (r == HOOK_RETRY_SLOT) { if (!slotSince) slotSince = now; }
            else if (now - start >= uint64_t(g_gh.scanTimeout) * 1000) {
                char what[96];
                snprintf(what, sizeof(what), "not found in %d s, giving up (title effects off, rumble-derived output continues)", g_gh.scanTimeout);
                LogTitleSearchStatus(what, true);
                done = true;
            } else if (now >= nextStatus) {
                char what[64];
                snprintf(what, sizeof(what), "not found yet (%llu s)", (unsigned long long)((now - start) / 1000));
                LogTitleSearchStatus(what, false);
                nextStatus += 30000;
            }
        }
        if (g_titleHooked.load() && !lostLogged && g_applySlot && *g_applySlot != reinterpret_cast<void*>(&TitleApplyHook)) {
            LogMsg("GameHook: the slot no longer points at our hook (someone else changed it); title effects stop");
            lostLogged = true;
        }
        if (done && coexLogged && sdlChecked && (!g_titleHooked.load() || lostLogged)) break;
        Sleep(done ? 2000 : (slotSince ? 1000 : 500));
    }
    return 0;
}

// --- 9. [Haptics] audio haptics (Mode=synthetic by default) ---
// USB only. Finds the DualSense render endpoint (friendly name match, or an
// exact EndpointId), opens it with WASAPI and streams actuator audio on
// channels 3-4. While the stream runs, our output reports clear the rumble-
// emulation bits (OutputOptions::audioHaptics) and SDL's rumble packets are
// held back, because either would switch the actuators back to rumble.
// Mode=synthetic renders the game's rumble (SDL_RumbleGamepad levels) as
// actuator audio plus short bursts for detected shots and impacts.
// Mode=game also locates the title's haptics mixer and logs it (no patch); its
// output would feed g_hapticsRing, which has no producer yet, so it renders the
// synthetic signal too. Any failure (Bluetooth, no endpoint, unexpected
// format, device lost) stops the stream and the normal rumble path continues.
#include <mmdeviceapi.h>
#include <audioclient.h>
#ifdef _MSC_VER
#pragma comment(lib, "ole32.lib")
#endif

struct HapticsConfig {
    int      mode       = 1;      // Mode: off (0) | synthetic (1, default) | game (2)
    wchar_t  endpoint[128]   = L"Wireless Controller"; // Endpoint: friendly-name substring
    wchar_t  endpointId[512] = L"";                    // EndpointId: exact id (wins over Endpoint)
    int      exclusive  = 0;      // Exclusive: WASAPI exclusive mode (4 ch, 48 kHz, 16-bit)
    int      gainPct    = 100;    // Gain: percent (0-200)
    int      cutoffHz   = 1500;   // CutoffHz: low-pass on the actuator signal (100-4000)
    int      latencyMs  = 20;     // LatencyMs: target buffer (10-100)
    uint64_t mixerRva   = 0x4E59960; // MixerRva: hint for Mode=game (logged only)
    char     mixerSig[512] = "";  // MixerSignature: byte pattern for Mode=game (logged only)
    int      listEndpoints = 0;   // ListEndpoints: log every render endpoint once (default 0)
};
static HapticsConfig     g_hc;
static SpscRing<16384>   g_hapticsRing; // stereo-interleaved actuator samples from a game source (none yet)

static void LoadHapticsConfig() {
    HapticsConfig d;
    const wchar_t* S = L"Haptics";
    wchar_t mode[16] = L"synthetic";
    if (g_iniFound) GetPrivateProfileStringW(S, L"Mode", L"synthetic", mode, 16, g_iniPath);
    if (_wcsicmp(mode, L"synthetic") == 0) g_hc.mode = 1;
    else if (_wcsicmp(mode, L"game") == 0) g_hc.mode = 2;
    else { g_hc.mode = 0; if (_wcsicmp(mode, L"off") != 0) LogMsg("Config: invalid [Haptics] Mode '%ls'; using off", mode); }
    if (g_iniFound) {
        GetPrivateProfileStringW(S, L"Endpoint", d.endpoint, g_hc.endpoint, 128, g_iniPath);
        GetPrivateProfileStringW(S, L"EndpointId", L"", g_hc.endpointId, 512, g_iniPath);
        wchar_t sig[512] = L"";
        GetPrivateProfileStringW(S, L"MixerSignature", L"", sig, 512, g_iniPath);
        WideCharToMultiByte(CP_ACP, 0, sig, -1, g_hc.mixerSig, int(sizeof(g_hc.mixerSig)), nullptr, nullptr);
    }
    g_hc.exclusive = ReadIniInt(S, L"Exclusive", d.exclusive, 0, 1);
    g_hc.gainPct   = ReadIniInt(S, L"Gain",      d.gainPct,   0, 200);
    g_hc.cutoffHz  = ReadIniInt(S, L"CutoffHz",  d.cutoffHz,  100, 4000);
    g_hc.latencyMs = ReadIniInt(S, L"LatencyMs", d.latencyMs, 10, 100);
    g_hc.mixerRva  = ReadIniU64(S, L"MixerRva",  d.mixerRva);
    g_hc.listEndpoints = ReadIniInt(S, L"ListEndpoints", d.listEndpoints, 0, 1);
    if (g_hc.mode)
        LogMsg("Config: [Haptics] Mode=%s Endpoint='%ls'%s Exclusive=%d Gain=%d%% CutoffHz=%d LatencyMs=%d ListEndpoints=%d",
               g_hc.mode == 1 ? "synthetic" : "game", g_hc.endpoint, g_hc.endpointId[0] ? " (EndpointId set)" : "",
               g_hc.exclusive, g_hc.gainPct, g_hc.cutoffHz, g_hc.latencyMs, g_hc.listEndpoints);
    else LogMsg("Config: [Haptics] Mode=off");
}

// Public, documented COM identifiers (mmdeviceapi.h / audioclient.h /
// functiondiscoverykeys_devpkey.h / ksmedia.h), defined here so no uuid lib is needed.
static const GUID kClsidMMDeviceEnumerator = { 0xBCDE0395, 0xE52F, 0x467C, { 0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E } };
static const GUID kIidMMDeviceEnumerator   = { 0xA95664D2, 0x9614, 0x4F35, { 0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6 } };
static const GUID kIidAudioClient          = { 0x1CB9AD4C, 0xDBFA, 0x4C32, { 0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2 } };
static const GUID kIidAudioRenderClient    = { 0xF294ACFC, 0x3146, 0x4483, { 0xA7, 0xBF, 0xAD, 0xDC, 0xA7, 0xC2, 0x60, 0xE2 } };
static const GUID kSubtypeFloat            = { 0x00000003, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71 } };
static const GUID kSubtypePcm              = { 0x00000001, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71 } };
static const PROPERTYKEY kPkeyFriendlyName = { { 0xA45C254E, 0xDF1C, 0x4EFD, { 0x80, 0x20, 0x67, 0xD1, 0x46, 0xA8, 0x50, 0xE0 } }, 14 };

template <class T> static void SafeRelease(T*& p) { if (p) { p->Release(); p = nullptr; } }

// Returns the render endpoint to use (its friendly name in `picked`); lists
// every active one when `logAll` ([Haptics] ListEndpoints=1, once per run).
static IMMDevice* FindHapticsEndpoint(IMMDeviceEnumerator* en, bool logAll, wchar_t* picked, size_t pickedCap) {
    IMMDeviceCollection* col = nullptr;
    if (FAILED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &col))) return nullptr;
    UINT count = 0; col->GetCount(&count);
    IMMDevice* pick = nullptr; int matches = 0;
    for (UINT i = 0; i < count; ++i) {
        IMMDevice* dev = nullptr;
        if (FAILED(col->Item(i, &dev))) continue;
        LPWSTR id = nullptr; dev->GetId(&id);
        wchar_t name[256] = L"?";
        IPropertyStore* ps = nullptr;
        if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &ps))) {
            PROPVARIANT v; PropVariantInit(&v);
            if (SUCCEEDED(ps->GetValue(kPkeyFriendlyName, &v)) && v.vt == VT_LPWSTR && v.pwszVal) wcsncpy_s(name, v.pwszVal, _TRUNCATE);
            PropVariantClear(&v);
            ps->Release();
        }
        bool match = g_hc.endpointId[0] ? (id && wcscmp(id, g_hc.endpointId) == 0) : NameContainsNoCase(name, g_hc.endpoint);
        if (logAll) LogMsg("Haptics: render endpoint '%ls' id=%ls%s", name, id ? id : L"?", match ? "  <- match" : "");
        if (match && ++matches == 1) { pick = dev; dev = nullptr; wcsncpy_s(picked, pickedCap, name, _TRUNCATE); }
        if (id) CoTaskMemFree(id);
        SafeRelease(dev);
    }
    col->Release();
    static bool multiLogged = false;
    if (matches > 1 && !multiLogged) {
        multiLogged = true;
        LogMsg("Haptics: %d endpoints match; using the first (set [Haptics] EndpointId to choose)", matches);
    }
    return pick;
}

static bool BluetoothNow() {
    AcquireSRWLockShared(&g_ioLock);
    bool bt = g_hDevice != INVALID_HANDLE_VALUE && g_isBluetooth;
    ReleaseSRWLockShared(&g_ioLock);
    return bt;
}

// Mode=game: locate the title's haptics mixer and log it. Read-only.
static void LocateHapticsMixer() {
    uintptr_t base = 0; PeView pe;
    if (FindTitleImage(&base, &pe) != 1) { LogMsg("Haptics: mixer locate: title image not found uniquely"); return; }
    if (g_hc.mixerSig[0]) {
        static int16_t pat[256];
        int len = ParsePattern(g_hc.mixerSig, pat, 256);
        uintptr_t hit = 0;
        int n = len >= 8 ? ScanExecForSignature(base, pe, pat, len, &hit) : -1;
        if (n == 1) LogMsg("Haptics: MixerSignature hit at RVA 0x%llX", (unsigned long long)(hit - base));
        else        LogMsg("Haptics: MixerSignature matched %d times (pattern %d bytes)", n, len);
        return;
    }
    uintptr_t p = base + uintptr_t(g_hc.mixerRva);
    MEMORY_BASIC_INFORMATION mbi{};
    bool exec = g_hc.mixerRva + 16 <= pe.sizeOfImage && VirtualQuery(reinterpret_cast<void*>(p), &mbi, sizeof(mbi)) &&
                mbi.State == MEM_COMMIT && (mbi.Protect & (PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE));
    if (!exec) { LogMsg("Haptics: MixerRva 0x%llX is not readable code in this image", (unsigned long long)g_hc.mixerRva); return; }
    const BYTE* b = reinterpret_cast<const BYTE*>(p);
    char hex[16 * 3 + 1]; for (int i = 0; i < 16; ++i) snprintf(hex + 3 * i, 4, "%02X ", b[i]);
    LogMsg("Haptics: MixerRva 0x%llX (image 0x%llX) starts: %s(logged only; not patched)",
           (unsigned long long)g_hc.mixerRva, (unsigned long long)base, hex);
}

static DWORD WINAPI HapticsThread(LPVOID) {
    LoadHapticsConfig();
    if (!g_hc.mode) return 0;
    if (!g_exclusiveOutput.load() && Verbose())
        LogMsg("Haptics: while the stream runs SDL's rumble packets are held back (they set 'disable audio haptics'), as with ExclusiveOutput=1");
    HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool listed = false, btLogged = false, mixerLogged = false, missLogged = false;
    uint64_t start = NowMs();
    static float lr[2 * 9600], frame[8 * 9600];
    while (g_running.load()) {
        if (g_hc.mode == 2 && !mixerLogged && NowMs() - start >= 20000) { LocateHapticsMixer(); mixerLogged = true; }
        if (BluetoothNow()) {
            if (!btLogged) { LogMsg("Haptics: controller is on Bluetooth; audio haptics need USB (off, rumble path continues)"); btLogged = true; }
            Sleep(2000); continue;
        }
        IMMDeviceEnumerator* en = nullptr; IMMDevice* dev = nullptr; IAudioClient* ac = nullptr; IAudioRenderClient* rc = nullptr;
        WAVEFORMATEX* mix = nullptr; WAVEFORMATEXTENSIBLE ex{};
        const WAVEFORMATEX* fmt = nullptr; bool isFloat = false; UINT32 bufFrames = 0; int chans = 0; double fs = 48000;
        bool ok = SUCCEEDED(CoCreateInstance(kClsidMMDeviceEnumerator, nullptr, CLSCTX_ALL, kIidMMDeviceEnumerator, reinterpret_cast<void**>(&en)));
        wchar_t picked[256] = L"";
        if (ok) { dev = FindHapticsEndpoint(en, g_hc.listEndpoints && !listed, picked, 256); listed = true; ok = dev != nullptr; }
        if (ok) ok = SUCCEEDED(dev->Activate(kIidAudioClient, CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&ac)));
        REFERENCE_TIME dur = REFERENCE_TIME(g_hc.latencyMs) * 10000;
        if (ok && g_hc.exclusive) {
            ex.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE; ex.Format.nChannels = 4; ex.Format.nSamplesPerSec = 48000;
            ex.Format.wBitsPerSample = 16; ex.Format.nBlockAlign = 8; ex.Format.nAvgBytesPerSec = 48000 * 8;
            ex.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
            ex.Samples.wValidBitsPerSample = 16; ex.dwChannelMask = 0x33; // FL FR BL BR (quad)
            ex.SubFormat = kSubtypePcm;
            if (SUCCEEDED(ac->Initialize(AUDCLNT_SHAREMODE_EXCLUSIVE, 0, dur, dur, &ex.Format, nullptr))) fmt = &ex.Format;
            else {
                LogMsg("Haptics: exclusive 4ch/48k/16-bit refused; trying shared mode");
                SafeRelease(ac);
                ok = SUCCEEDED(dev->Activate(kIidAudioClient, CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&ac)));
            }
        }
        if (ok && !fmt) {
            ok = SUCCEEDED(ac->GetMixFormat(&mix));
            if (ok) ok = SUCCEEDED(ac->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, dur * 2, 0, mix, nullptr));
            if (ok) fmt = mix;
        }
        if (ok) {
            const GUID* sub = fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE ? &reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(fmt)->SubFormat : nullptr;
            isFloat = (fmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT || (sub && IsEqualGUID(*sub, kSubtypeFloat))) && fmt->wBitsPerSample == 32;
            bool isPcm16 = (fmt->wFormatTag == WAVE_FORMAT_PCM || (sub && IsEqualGUID(*sub, kSubtypePcm))) && fmt->wBitsPerSample == 16;
            chans = fmt->nChannels; fs = double(fmt->nSamplesPerSec);
            if (Verbose()) LogMsg("Haptics: format %d ch, %lu Hz, %d-bit %s, %s mode", chans, (unsigned long)fmt->nSamplesPerSec, fmt->wBitsPerSample,
                   isFloat ? "float" : (isPcm16 ? "PCM" : "other"), fmt == mix ? "shared" : "exclusive");
            if (chans != 4 || !(isFloat || isPcm16) || fs < 8000 || fs > 192000) {
                LogMsg("Haptics: need a 4-channel float32 or 16-bit endpoint; not streaming");
                ok = false;
            }
        }
        if (ok) ok = SUCCEEDED(ac->GetBufferSize(&bufFrames)) && SUCCEEDED(ac->GetService(kIidAudioRenderClient, reinterpret_cast<void**>(&rc)));
        if (ok) ok = SUCCEEDED(ac->Start());
        if (ok) {
            LogMsg("Haptics: streaming to '%ls' (%d ch, %lu Hz, %d-bit %s, %s, buffer %u frames); rumble-emulation bits off while running",
                   picked, chans, (unsigned long)fmt->nSamplesPerSec, fmt->wBitsPerSample, isFloat ? "float" : "PCM",
                   fmt == mix ? "shared" : "exclusive", bufFrames);
            g_sdlZeroSent.store(false);
            g_hapticsRunning.store(true);
            missLogged = false; // a later failure (e.g. after an unplug) is logged once again
            HapticSynth syn; HapticEventDetector det; LowPass4 lpL, lpR;
            lpL.Set(fs, g_hc.cutoffHz); lpR.Set(fs, g_hc.cutoffHz);
            double gain = g_hc.gainPct / 100.0;
            UINT32 target = UINT32(fs * g_hc.latencyMs / 1000.0); if (target > bufFrames) target = bufFrames;
            if (target > 9600) target = 9600;
            int sleepMs = g_hc.latencyMs / 4 > 1 ? g_hc.latencyMs / 4 : 1;
            while (g_running.load() && !BluetoothNow()) {
                UINT32 pad = 0;
                if (FAILED(ac->GetCurrentPadding(&pad))) { LogMsg("Haptics: device lost; stopping"); break; }
                UINT32 n = pad < target ? target - pad : 0;
                if (n) {
                    uint32_t packed = g_pendingRumble.load(std::memory_order_acquire);
                    int lMot = int(uint16_t(packed >> 16) >> 8), rMot = int(uint16_t(packed & 0xFFFFu) >> 8);
                    int ev = det.Feed(NowMs(), lMot, rMot);
                    if (ev & HapticEventDetector::SHOT) syn.Shot(fs);
                    if (ev & HapticEventDetector::IMPACT) syn.Impact(fs);
                    if (g_hc.mode == 2 && g_hapticsRing.Size() >= size_t(2 * n)) g_hapticsRing.Pop(lr, size_t(2 * n));
                    else syn.Render(lr, int(n), fs, lMot, rMot, gain);
                    for (UINT32 i = 0; i < n; ++i) { lr[2 * i] = lpL.Run(lr[2 * i]); lr[2 * i + 1] = lpR.Run(lr[2 * i + 1]); }
                    BYTE* out = nullptr;
                    if (FAILED(rc->GetBuffer(n, &out))) { LogMsg("Haptics: GetBuffer failed; stopping"); break; }
                    if (isFloat) PlaceOnHapticChannels(reinterpret_cast<float*>(out), lr, int(n), 4);
                    else {
                        PlaceOnHapticChannels(frame, lr, int(n), 4);
                        int16_t* o = reinterpret_cast<int16_t*>(out);
                        for (UINT32 i = 0; i < n * 4; ++i) o[i] = int16_t(frame[i] * 32767.0f);
                    }
                    rc->ReleaseBuffer(n, 0);
                }
                Sleep(DWORD(sleepMs));
            }
            g_hapticsRunning.store(false);
            ac->Stop();
            LogMsg("Haptics: stream stopped; normal rumble output");
        }
        SafeRelease(rc); SafeRelease(ac); SafeRelease(dev); SafeRelease(en);
        if (mix) CoTaskMemFree(mix);
        if (!ok && !missLogged) {
            LogMsg("Haptics: no usable DualSense endpoint ('%ls'); rumble path continues, retrying quietly every 5 s", g_hc.endpointId[0] ? g_hc.endpointId : g_hc.endpoint);
            missLogged = true;
        }
        btLogged = false;
        for (int i = 0; i < 50 && g_running.load(); ++i) Sleep(100);
    }
    if (SUCCEEDED(hrCo)) CoUninitialize();
    return 0;
}

// Mirrors g_hapticsRunning into the report options. True when it changed.
static bool SyncHapticsFlag() {
    bool on = g_hapticsRunning.load(std::memory_order_acquire);
    if (on == g_outOpt.audioHaptics) return false;
    AcquireSRWLockExclusive(&g_ioLock);
    g_outOpt.audioHaptics = on;
    ReleaseSRWLockExclusive(&g_ioLock);
    return true;
}

// Writer thread only: copies the game's effects into g_outOpt when they
// changed. Returns true when the next report differs because of it.
static uint32_t g_gameSeqApplied = 0;
static bool SyncGameOverlay() {
    if (!(g_gh.triggers || g_gh.lightbar)) return false;
    uint32_t seq = g_gameSeq.load(std::memory_order_acquire);
    if (seq == g_gameSeqApplied) return false;
    g_gameSeqApplied = seq;
    AcquireSRWLockShared(&g_gameLock);
    GameOverlay ov = g_gameOv;
    ReleaseSRWLockShared(&g_gameLock);
    ov.active = true;
    ov.playerLeds = BYTE(g_gh.playerLeds);
    AcquireSRWLockExclusive(&g_ioLock); // the reader's open-time reset also builds with g_outOpt
    g_outOpt.game = ov;
    ReleaseSRWLockExclusive(&g_ioLock);
    return true;
}

static int ReadTunedInt(const wchar_t* key, int def, int lo, int hi) {
    if (!g_iniFound) return def;
    int v = int(GetPrivateProfileIntW(L"Tuned", key, def, g_iniPath));
    return ClampInt(v, lo, hi);
}

static void LoadTunedConfig() {
    TunedConfig d;
    TunedConfig& c = g_tc;
    c.writeIntervalMs    = ReadTunedInt(L"WriteIntervalMs",    d.writeIntervalMs,    8, 100);
    c.sustainReleaseMs   = ReadTunedInt(L"SustainReleaseMs",   d.sustainReleaseMs,   0, 60000);
    if (c.sustainReleaseMs > 0 && c.sustainReleaseMs < 500) c.sustainReleaseMs = 500;
    c.honorDuration      = ReadTunedInt(L"HonorDuration",      d.honorDuration,      0, 1);
    c.impactRiseMin      = ReadTunedInt(L"ImpactRiseMin",      d.impactRiseMin,      20, 255);
    c.impactRiseWindowMs = ReadTunedInt(L"ImpactRiseWindowMs", d.impactRiseWindowMs, 10, 150);
    c.impactReleaseMs    = ReadTunedInt(L"ImpactReleaseMs",    d.impactReleaseMs,    150, 400);
    c.impactLightForce   = ReadTunedInt(L"ImpactLightForce",   d.impactLightForce,   0, MAX_TRIGGER_FORCE);
    c.impactMediumForce  = ReadTunedInt(L"ImpactMediumForce",  d.impactMediumForce,  0, MAX_TRIGGER_FORCE);
    c.impactHeavyForce   = ReadTunedInt(L"ImpactHeavyForce",   d.impactHeavyForce,   0, MAX_TRIGGER_FORCE);
    c.impactJoltForce    = ReadTunedInt(L"ImpactJoltForce",    d.impactJoltForce,    0, MAX_TRIGGER_FORCE);
    c.impactJoltMs       = ReadTunedInt(L"ImpactJoltMs",       d.impactJoltMs,       0, c.impactReleaseMs);
    c.gunPulseOn         = ReadTunedInt(L"GunPulseOn",         d.gunPulseOn,         2, 255);
    c.gunPulseOff        = ReadTunedInt(L"GunPulseOff",        d.gunPulseOff,        0, c.gunPulseOn - 1);
    c.gunMinIntervalMs   = ReadTunedInt(L"GunMinIntervalMs",   d.gunMinIntervalMs,   20, 1000);
    c.gunMaxIntervalMs   = ReadTunedInt(L"GunMaxIntervalMs",   d.gunMaxIntervalMs,   c.gunMinIntervalMs, 1000);
    c.gunMinPulses       = ReadTunedInt(L"GunMinPulses",       d.gunMinPulses,       2, 8);
    c.gunAmplitude       = ReadTunedInt(L"GunAmplitude",       d.gunAmplitude,       0, MAX_TRIGGER_FORCE);
    c.gunFreqMultiplier  = ReadTunedInt(L"GunFreqMultiplier",  d.gunFreqMultiplier,  1, 10);
    c.gunFreqMin         = ReadTunedInt(L"GunFreqMin",         d.gunFreqMin,         1, 255);
    c.gunFreqMax         = ReadTunedInt(L"GunFreqMax",         d.gunFreqMax,         c.gunFreqMin, 255);
    c.aimEnable          = ReadTunedInt(L"AimEnable",          d.aimEnable,          0, 1);
    c.aimEngageDepth     = ReadTunedInt(L"AimEngageDepth",     d.aimEngageDepth,     1, 255);
    c.aimStart           = ReadTunedInt(L"AimStart",           d.aimStart,           0, 238);
    c.aimForce           = ReadTunedInt(L"AimForce",           d.aimForce,           0, MAX_TRIGGER_FORCE);
    c.aimReleaseMs       = ReadTunedInt(L"AimReleaseMs",       d.aimReleaseMs,       0, 1000);
    c.driveLowFreqMin    = ReadTunedInt(L"DriveLowFreqMin",    d.driveLowFreqMin,    1, 255);
    c.driveSustainMs     = ReadTunedInt(L"DriveSustainMs",     d.driveSustainMs,     50, 10000);
    c.driveHoldMs        = ReadTunedInt(L"DriveHoldMs",        d.driveHoldMs,        0, 30000);
    c.throttleDepth      = ReadTunedInt(L"ThrottleDepth",      d.throttleDepth,      1, 255);
    c.throttleLowFreqMin = ReadTunedInt(L"ThrottleLowFreqMin", d.throttleLowFreqMin, 0, 255);
    c.throttleSustainMs  = ReadTunedInt(L"ThrottleSustainMs",  d.throttleSustainMs,  50, 10000);
    c.burnoutLowFreqMin  = ReadTunedInt(L"BurnoutLowFreqMin",  d.burnoutLowFreqMin,  1, 255);
    c.burnoutSustainMs   = ReadTunedInt(L"BurnoutSustainMs",   d.burnoutSustainMs,   0, 5000);
    c.sonyModes          = ReadTunedInt(L"SonyModes",          d.sonyModes,          0, 1);
    c.notch              = ReadTunedInt(L"Notch",              d.notch,              0, 1);
    c.notchZone          = ReadTunedInt(L"NotchZone",          d.notchZone,          0, 9);
    c.notchStrength      = ReadTunedInt(L"NotchStrength",      d.notchStrength,      1, 8);
    LogMsg("Tuned: write=%dms impact rise>=%d/%dms release=%dms forces L/M/H/jolt=%d/%d/%d/%d gun %d-%dms x%d amp=%d aim=%d start=%d force=%d",
           c.writeIntervalMs, c.impactRiseMin, c.impactRiseWindowMs, c.impactReleaseMs,
           c.impactLightForce, c.impactMediumForce, c.impactHeavyForce, c.impactJoltForce,
           c.gunMinIntervalMs, c.gunMaxIntervalMs, c.gunMinPulses, c.gunAmplitude,
           c.aimEnable, c.aimStart, c.aimForce);
    if (c.sonyModes) LogMsg("Tuned: SonyModes=1 (tuned effects use the 0x21/0x25/0x26 zone encoder)");
    if (c.notch) LogMsg("Tuned: Notch=1 zone=%d strength=%d (R2 bump while driving)", c.notchZone, c.notchStrength);
}

static bool SendTunedOutputLocked(const TunedOut& o) {
    if (g_hDevice == INVALID_HANDLE_VALUE) return false;

    BYTE report[DS_MAX_REPORT_LEN];
    DWORD reportLen = BuildTunedReport(report, g_isBluetooth, o, g_isBluetooth ? NextBtSeqLocked() : 0, &g_outOpt);
    DWORD writeLen = PadOutputReport(report, g_isBluetooth, reportLen, g_outReportLen);
    if (!WriteReportLocked(report, writeLen)) return false;
    NoteSentLocked(report);
    return true;
}

// Tuned writer: samples the latest rumble + trigger input every ~2 ms and writes
// at most every writeIntervalMs, only when the output state (or the game's
// effects on top of it) changed. g_ioLock is only taken for an actual write.
// The game's own effects ([GameHook]) replace the rumble-derived trigger and
// lightbar bytes where it sent any; the tuned output is the fallback layer.
static void TunedWriterLoop() {
    LoadTunedConfig();
    static TunedEngine eng; // large-ish; keep off the thread stack
    TunedOut last;
    bool haveLast = false, gameDirty = false;
    uint32_t lastOpen = 0;
    uint64_t lastWrite = 0;

    while (g_running.load()) {
        bool updated = g_hasPendingRumble.exchange(false, std::memory_order_acq_rel);
        uint32_t packed = g_pendingRumble.load(std::memory_order_acquire);
        BYTE lMot = BYTE(uint16_t(packed >> 16) >> 8);
        BYTE rMot = BYTE(uint16_t(packed & 0xFFFFu) >> 8);

        if (updated && (lMot >= 150 || rMot >= 150)) {
            int n = g_eventLogCount.fetch_add(1) + 1;
            if ((n % 10) == 1 && Verbose() && LogEventAllowed()) {
                LogMsg("SDL_RumbleGamepad heavy #%d: L=%u R=%u", n, lMot, rMot);
            }
        }

        uint64_t now = NowMs();
        TunedOut out = eng.Step(now, lMot, rMot,
                                g_l2Depth.load(std::memory_order_relaxed),
                                g_r2Depth.load(std::memory_order_relaxed),
                                g_lastRumbleTick.load(std::memory_order_relaxed),
                                g_lastRumbleDuration.load(std::memory_order_relaxed));
        if (SyncGameOverlay()) gameDirty = true;
        if (SyncHapticsFlag()) gameDirty = true;

        bool changed = !haveLast || gameDirty || !(out == last) || g_openCount.load(std::memory_order_relaxed) != lastOpen;
        if (changed && now - lastWrite >= uint64_t(g_tc.writeIntervalMs)) {
            AcquireSRWLockExclusive(&g_ioLock);
            uint32_t openNow = g_openCount.load(std::memory_order_relaxed);
            bool sent = SendTunedOutputLocked(out);
            ReleaseSRWLockExclusive(&g_ioLock);
            lastWrite = now; // also throttles retries while disconnected
            if (sent) { last = out; haveLast = true; lastOpen = openNow; gameDirty = false; }
        }
        if (g_cfg.stateLog) MaybeLogState(now, "tuned");
        Sleep(2);
    }
}

// Dedicated output/rumble writer thread so game/input threads never block on HID writes or file I/O
static DWORD WINAPI RumbleWriterThread(LPVOID) {
    LoadConfig();
    if (g_cfg.consoleReset) InstallConsoleResetHandler();
    if (HANDLE t = CreateThread(nullptr, 0, GameHookThread, nullptr, 0, nullptr)) CloseHandle(t);
    if (HANDLE t = CreateThread(nullptr, 0, HapticsThread, nullptr, 0, nullptr)) CloseHandle(t); // returns at once with Mode=off
    if (g_profileTuned) TunedWriterLoop(); // returns at shutdown; the legacy loop below then exits immediately
    uint32_t lastPacked = 0xFFFFFFFFu;
    uint32_t lastOpen = g_openCount.load(std::memory_order_relaxed);
    BYTE lastL = 0, lastR = 0;
    bool gameDue = false;
    uint64_t lastGameSend = 0;
    while (g_running.load()) {
        bool pending = g_hasPendingRumble.exchange(false, std::memory_order_acq_rel);
        uint64_t now = NowMs();
        if (g_cfg.stateLog) MaybeLogState(now, "legacy");
        // The game's effects changed: resend the current rumble with them, at most every 8 ms.
        if (SyncGameOverlay()) gameDue = true;
        if (SyncHapticsFlag()) gameDue = true;
        bool gameSend = gameDue && now - lastGameSend >= 8;
        // After a reopen (WriteRetry), resend the last state once: the open only sent a reset.
        bool reopened = g_cfg.writeRetry && (lastPacked != 0xFFFFFFFFu || g_outOpt.game.active || g_outOpt.audioHaptics) &&
                        g_openCount.load(std::memory_order_relaxed) != lastOpen;
        if (!pending && !reopened && !gameSend) {
            Sleep(2);
            continue;
        }
        if (gameSend || pending) { gameDue = false; lastGameSend = now; }
        lastOpen = g_openCount.load(std::memory_order_relaxed);
        if (!pending) {
            AcquireSRWLockExclusive(&g_ioLock);
            if (g_hDevice != INVALID_HANDLE_VALUE) SendDualSenseOutputLocked(lastL, lastR, (lastL == 0 && lastR == 0));
            ReleaseSRWLockExclusive(&g_ioLock);
            continue;
        }

        uint32_t packed = g_pendingRumble.load(std::memory_order_acquire);
        uint16_t lowFreq  = uint16_t(packed >> 16);
        uint16_t highFreq = uint16_t(packed & 0xFFFFu);
        BYTE lMot = BYTE(lowFreq >> 8);
        BYTE rMot = BYTE(highFreq >> 8);

        if (packed == lastPacked && lMot < 65 && rMot < 65) {
            continue;
        }
        lastPacked = packed;
        lastL = lMot; lastR = rMot;

        if (lMot >= 150 || rMot >= 150) {
            int n = g_eventLogCount.fetch_add(1) + 1;
            if ((n % 10) == 1 && Verbose() && LogEventAllowed()) {
                LogMsg("SDL_RumbleGamepad heavy #%d: L=%u R=%u", n, lMot, rMot);
            }
        }

        AcquireSRWLockExclusive(&g_ioLock);
        if (g_hDevice != INVALID_HANDLE_VALUE) {
            SendDualSenseOutputLocked(lMot, rMot, (lMot == 0 && rMot == 0));
        }
        ReleaseSRWLockExclusive(&g_ioLock);
    }
    return 0;
}

static DWORD WINAPI HidPollThread(LPVOID) {
    BYTE buf[78]{};
    while (g_running.load()) {
        AcquireSRWLockExclusive(&g_ioLock);
        bool opened = OpenDualSenseLocked();
        HANDLE hLocal = g_hDevice;
        bool btLocal = g_isBluetooth;
        ReleaseSRWLockExclusive(&g_ioLock);

        if (!opened || hLocal == INVALID_HANDLE_VALUE) {
            Sleep(1000);
            continue;
        }

        DWORD bytesRead = 0;
        DWORD expected = btLocal ? 78 : 64;
        BOOL ok = ReadFile(hLocal, buf, expected, &bytesRead, nullptr);

        if (ok && bytesRead > 0) {
            if ((!btLocal && buf[0] == 0x01) || (btLocal && buf[0] == 0x31)) {
                ParseDualSenseReport(buf);
            }
        } else {
            AcquireSRWLockExclusive(&g_ioLock);
            if (g_hDevice != INVALID_HANDLE_VALUE) {
                CloseHandle(g_hDevice);
                g_hDevice = INVALID_HANDLE_VALUE;
            }
            ReleaseSRWLockExclusive(&g_ioLock);
            Sleep(500);
        }
    }

    AcquireSRWLockExclusive(&g_ioLock);
    if (g_hDevice != INVALID_HANDLE_VALUE) {
        SendDualSenseOutputLocked(0, 0, true, false);
        CloseHandle(g_hDevice);
        g_hDevice = INVALID_HANDLE_VALUE;
    }
    ReleaseSRWLockExclusive(&g_ioLock);
    return 0;
}

// Synchronous trigger/rumble reset from DLL_PROCESS_DETACH. At process exit the
// worker threads are already terminated, so the reset at the end of
// RumbleWriterThread never runs and the last trigger effect could stay applied.
// Loader-lock safe: no thread joins, and a try-lock instead of a blocking
// acquire (a thread killed while holding g_ioLock would otherwise hang exit).
// The handle is left open; the OS closes it at exit, and on FreeLibrary the
// writer thread still does its own reset + close.
static void ResetTriggersOnDetach() {
    if (!TryAcquireSRWLockExclusive(&g_ioLock)) return;
    if (g_hDevice != INVALID_HANDLE_VALUE) {
        SendDualSenseOutputLocked(0, 0, true, false);
    }
    ReleaseSRWLockExclusive(&g_ioLock);
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID lpReserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hModule);
        g_hModule = hModule;
        g_attachMs = NowMs();
        ApplyJaxeNativeOff(); // first: jaxe reads these switches right after it has loaded the mods
        RotateLogOnLaunch();
        LogMsg("DualSenseBridge loaded (build %s)", DSB_BUILD);
        LogMsg("%s", g_jaxeNativeLine);
        PatchAllModules();
        g_hReaderThread = CreateThread(nullptr, 0, HidPollThread, nullptr, 0, nullptr);
        CreateThread(nullptr, 0, RumbleWriterThread, nullptr, 0, nullptr);
    } else if (reason == DLL_PROCESS_DETACH) {
        g_running.store(false);
        if (!lpReserved) RemoveTitleHook(); // FreeLibrary: the game must not call into unloaded code
        ResetTriggersOnDetach();
    }
    return TRUE;
}
