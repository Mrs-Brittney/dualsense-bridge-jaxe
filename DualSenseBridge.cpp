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
static SRWLOCK g_ioLock     = SRWLOCK_INIT;
static SRWLOCK g_stateLock  = SRWLOCK_INIT;

static std::atomic<bool>     g_running{ true };
static std::atomic<uint32_t> g_pendingRumble{ 0 }; // high 16 = L, low 16 = R
static std::atomic<bool>     g_hasPendingRumble{ false };
static std::atomic<int>      g_eventLogCount{ 0 };

static XINPUT_STATE g_dsState{};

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

// --- 1. Send Real Rumble & Event-Driven Trigger Effects (Worker Thread Only) ---
static void SendDualSenseOutputLocked(BYTE leftMotor, BYTE rightMotor, bool resetAll = false) {
    if (g_hDevice == INVALID_HANDLE_VALUE) return;

    BYTE report[DS_MAX_REPORT_LEN];
    DWORD reportLen = BuildLegacyReport(report, g_isBluetooth, leftMotor, rightMotor, resetAll,
                                        g_isBluetooth ? NextBtSeqLocked() : 0);

    DWORD written = 0;
    WriteFile(g_hDevice, report, reportLen, &written, nullptr);
}

// Fast, non-blocking hook entry: stores latest rumble values only
static void QueueGameRumble16(uint16_t lowFreq, uint16_t highFreq) {
    uint32_t packed = (uint32_t(lowFreq) << 16) | uint32_t(highFreq);
    g_pendingRumble.store(packed, std::memory_order_release);
    g_hasPendingRumble.store(true, std::memory_order_release);
}

// --- 2. Open DualSense HID Handle ---
static bool OpenDualSenseLocked() {
    if (g_hDevice != INVALID_HANDLE_VALUE) return true;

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
                        g_btSeq = 0;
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

static bool WINAPI Hook_SDL_RumbleGamepad(void* gamepad, uint16_t low_frequency_rumble, uint16_t high_frequency_rumble, uint32_t duration_ms) {
    QueueGameRumble16(low_frequency_rumble, high_frequency_rumble);
    return Orig_SDL_RumbleGamepad ? Orig_SDL_RumbleGamepad(gamepad, low_frequency_rumble, high_frequency_rumble, duration_ms) : true;
}

static bool WINAPI Hook_SDL_RumbleJoystick(void* joystick, uint16_t low_frequency_rumble, uint16_t high_frequency_rumble, uint32_t duration_ms) {
    QueueGameRumble16(low_frequency_rumble, high_frequency_rumble);
    return Orig_SDL_RumbleJoystick ? Orig_SDL_RumbleJoystick(joystick, low_frequency_rumble, high_frequency_rumble, duration_ms) : true;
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
            PatchIAT(me.hModule, "xinput1_4.dll",   "XInputGetState",     (void*)Hook_XInputGetState,     (void**)&Orig_XInputGetState);
            PatchIAT(me.hModule, "xinput1_4.dll",   "XInputSetState",     (void*)Hook_XInputSetState,     (void**)&Orig_XInputSetState);
        } while (Module32NextW(snap, &me));
    }
    CloseHandle(snap);
}

// Dedicated output/rumble writer thread so game/input threads never block on HID writes or file I/O
static DWORD WINAPI RumbleWriterThread(LPVOID) {
    uint32_t lastPacked = 0xFFFFFFFFu;
    while (g_running.load()) {
        if (!g_hasPendingRumble.exchange(false, std::memory_order_acq_rel)) {
            Sleep(2);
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

        if (lMot >= 150 || rMot >= 150) {
            int n = g_eventLogCount.fetch_add(1) + 1;
            if ((n % 10) == 1 && LogEventAllowed()) {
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
        SendDualSenseOutputLocked(0, 0, true);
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
        SendDualSenseOutputLocked(0, 0, true);
    }
    ReleaseSRWLockExclusive(&g_ioLock);
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hModule);
        RotateLogOnLaunch();
        LogMsg("DualSenseBridge loaded");
        PatchAllModules();
        CreateThread(nullptr, 0, HidPollThread, nullptr, 0, nullptr);
        CreateThread(nullptr, 0, RumbleWriterThread, nullptr, 0, nullptr);
    } else if (reason == DLL_PROCESS_DETACH) {
        g_running.store(false);
        ResetTriggersOnDetach();
    }
    return TRUE;
}
