// Verbatim copies of functions from the tuned-profile bridge that was reviewed
// before this history was rebuilt: DualSenseBridge.cpp as shipped in
// gta6-trigger-tuning/ready/c4.cpp (sha1 693e90bea4ba..., the old commit
// 27afbfc). Used as the golden reference for the tuned report builder and the
// TunedEngine. Line ranges in that file: 105-113, 115-123, 164-237, 476-516,
// 574-588, 591-605, 608-612, 615-660, 662-820.
// Included inside `namespace goldenc4` by core_tests.cpp. Do not edit.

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

static void SendDualSenseOutputLocked(BYTE leftMotor, BYTE rightMotor, bool resetAll = false) {
    if (g_hDevice == INVALID_HANDLE_VALUE) return;

    BYTE report[78]{};
    int offset = 0;
    DWORD reportLen = 48;

    if (g_isBluetooth) {
        report[0] = 0x31;
        report[1] = 0x02;
        offset = 2;
        reportLen = 78;
    } else {
        report[0] = 0x02;
        offset = 1;
        reportLen = 48;
    }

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

    if (g_isBluetooth) {
        uint32_t crc = ComputeBtCrc32(report, 74);
        memcpy(&report[74], &crc, sizeof(crc));
    }

    DWORD written = 0;
    WriteFile(g_hDevice, report, reportLen, &written, nullptr);
}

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
};
static TunedConfig g_tc;

static int ClampInt(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }
static BYTE CapForce(int v) { return BYTE(ClampInt(v, 0, MAX_TRIGGER_FORCE)); }

struct TunedFx {
    BYTE mode = 0x05, p0 = 0, p1 = 0, p2 = 0;
    bool operator==(const TunedFx& o) const { return mode == o.mode && p0 == o.p0 && p1 == o.p1 && p2 == o.p2; }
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

static TunedFx CapFx(TunedFx f) {
    if (f.mode == 0x01 || f.mode == 0x06) f.p1 = CapForce(f.p1);
    else if (f.mode == 0x02) f.p2 = CapForce(f.p2);
    return f;
}

static bool SendTunedOutputLocked(const TunedOut& o) {
    if (g_hDevice == INVALID_HANDLE_VALUE) return false;

    BYTE report[78]{};
    int offset = 0;
    DWORD reportLen = 48;
    if (g_isBluetooth) {
        report[0] = 0x31;
        report[1] = 0x02;
        offset = 2;
        reportLen = 78;
    } else {
        report[0] = 0x02;
        offset = 1;
        reportLen = 48;
    }

    report[offset + 0] = 0x0F;
    report[offset + 1] = 0x14;
    report[offset + 2] = o.rMot;
    report[offset + 3] = o.lMot;

    TunedFx rt = CapFx(o.rt), lt = CapFx(o.lt);
    WriteTriggerEffect(&report[offset + 10], rt.mode, rt.p0, rt.p1, rt.p2);
    WriteTriggerEffect(&report[offset + 21], lt.mode, lt.p0, lt.p1, lt.p2);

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

    if (g_isBluetooth) {
        uint32_t crc = ComputeBtCrc32(report, 74);
        memcpy(&report[74], &crc, sizeof(crc));
    }

    DWORD written = 0;
    WriteFile(g_hDevice, report, reportLen, &written, nullptr);
    return true;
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

        if (gunActive && gunIntervalMs > 0) {
            int hz = ClampInt((1000 / gunIntervalMs) * c.gunFreqMultiplier, c.gunFreqMin, c.gunFreqMax);
            o.rt = Fx(0x06, BYTE(hz), CapForce(c.gunAmplitude), 0x16);
        } else if (impactActive) {
            if (impactPeak < 150) {
                o.rt = Fx(0x06, 0x18, CapForce(c.impactLightForce), 0x16);
            } else if (impactPeak < 220) {
                o.rt = Fx(0x02, 0x20, 0x90, CapForce(c.impactMediumForce));
            } else {
                o.rt = Fx(0x02, 0x20, 0x90, CapForce(c.impactHeavyForce));
                if (now - impactStart < uint64_t(c.impactJoltMs)) {
                    o.lt = Fx(0x01, 0x22, CapForce(c.impactJoltForce));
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
        if (aimActive && o.lt.mode == 0x05) {
            o.lt = Fx(0x01, BYTE(c.aimStart), CapForce(c.aimForce));
        }
        return o;
    }
};
