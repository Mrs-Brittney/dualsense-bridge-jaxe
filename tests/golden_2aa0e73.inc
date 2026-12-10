// Verbatim copies of functions from DualSenseBridge.cpp at commit 2aa0e73
// (main, the original bridge), used as the golden reference that proves the
// refactored/new code reproduces the original output byte for byte.
// Line ranges in that file: 44-62, 65-138
// Included inside `namespace golden` by core_tests.cpp. Do not edit.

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
