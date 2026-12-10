# jaxe-dualsense-bridge

Event-driven PS5 DualSense adaptive trigger and haptic rumble mod for **jaxe** via SDL3 rumble hooks and direct HID output reports (USB & Bluetooth).

## What It Does

Hooks `SDL_RumbleGamepad` and `SDL_RumbleJoystick` (along with dynamic `GetProcAddress` and XInput fallbacks) inside **jaxe**, translating real in-game rumble intensities into DualSense output reports:

- **Zero Idle / Fake Resistance:** Triggers stay completely released (`0x05`) while idle or during quiet movement—no forced resistance or artificial pull-based effects.
- **Event-Driven Trigger Feedback:** Responds to real SDL3 rumble intensities (`L` low-frequency / `R` high-frequency) using trigger resistance (`0x01`), vibration (`0x06`), and sharp burst snap (`0x02`) during heavy action such as gunfire bursts, burnouts, and impacts.
- **Dynamic Lightbar Sync:** Shifts the DualSense lightbar during active rumble and resets cleanly on exit.
- **Diagnostic Logging:** Records device connection status (`PID`, report length, USB vs. Bluetooth) and rumble events to `DualSenseBridge.log`.

## Install Steps

1. Download `DualSenseBridge.asi` from the [Releases](../../releases) page (or compile `DualSenseBridge.cpp` yourself—see below).
2. Drop `DualSenseBridge.asi` directly into your `jaxe\mods\` folder with your DualSense connected.
3. Close any conflicting controller wrappers (such as DS4Windows, DualSenseX, or Steam Input) if they grab exclusive HID access.
4. Launch **jaxe** and check `DualSenseBridge.log` in the launch working directory to verify `Opened DualSense` and incoming rumble events.

## Building from Source

Open **x64 Native Tools Command Prompt** in the folder containing `DualSenseBridge.cpp` and run:

```bat
cl /O2 /LD /EHsc /std:c++17 DualSenseBridge.cpp /Fe:DualSenseBridge.asi
```

With mingw-w64 (any OS):

```sh
x86_64-w64-mingw32-g++ -std=c++17 -O2 -Wall -Wextra -shared -o DualSenseBridge.asi DualSenseBridge.cpp -lhid -lsetupapi -static-libgcc -static-libstdc++
```

Host-side unit tests for the report builder (Linux/macOS/WSL, no Windows needed): `bash tests/run.sh`.

## Configuration (optional `DualSenseBridge.ini`)

Put `DualSenseBridge.ini` next to `DualSenseBridge.asi` (the path comes from the `.asi`'s own location, not the working directory). Every key is optional; a missing file or key uses the defaults below. The sample `DualSenseBridge.ini` in this repo lists every key with its default.

| Key | Default | Effect |
|---|---|---|
| `[General] WriteRetry` | `1` | A failed HID write closes the handle (cancelling the reader's blocking read), waits 1 s, reopens and resends the current state. `0` = old behaviour (failures ignored until the reader notices). Never changes report bytes. |
| `[General] ConsoleReset` | `1` | `SetConsoleCtrlHandler`: closing the jaxe console (or Ctrl+C/Ctrl+Break, logoff, shutdown) resets triggers and rumble. Returns FALSE so jaxe's own handling still runs. Never changes report bytes. |
| `[Lightbar] Mode` | `legacy` | `off` keeps the lightbar dark (RGB 0,0,0; player LED unchanged). Changes only the three RGB bytes. |
| `[Debug] StateLog` | `0` | `1` writes a throttled one-line state dump (`state t=... L= R= L2= R2= rt= lt= rgb= ok= fail=`, taken from the last report actually written) `StateLogHz` (1-10, default 4) times per second, capped at `StateLogMaxLines` (default 20000) per session. |

## Trigger encoder

`DualSenseCore.h` has our own encoder for the six zone-based adaptive-trigger modes, written from the public DualSense output-report layout: feedback, weapon, vibration, multi-position feedback, slope feedback and multi-position vibration (`0x21` feedback, `0x25` weapon, `0x26` vibration; `0x05` off). Each encoder range-checks its arguments and refuses (returns false and keeps the previous effect) rather than clamping. Hand-computed test vectors are in `tests/core_tests.cpp`. The legacy mapping does not use it; the game-effect hook and the tuned profile do.

## Logs

`DualSenseBridge.log` is written to the launch working directory. On each jaxe launch the previous log is moved to `DualSenseBridge.log.old`; a second process loading the `.asi` during the same launch (e.g. launcher + game) keeps appending instead of rotating. Heavy-rumble/event lines are capped at 200 per session; `[Debug] StateLog` lines have their own cap (`StateLogMaxLines`). On `DLL_PROCESS_DETACH` the bridge sends the trigger/rumble reset directly (try-lock, no waits under the loader lock).

## Bluetooth

Bluetooth output uses report `0x31` (78 bytes): `[0]=0x31`, `[1]=sequence<<4` (0-15, incremented per report, reset on open), `[2]=0x10`, the 47-byte common block at `[3..49]`, CRC-32 over `0xA2` + bytes `0..73` at `[74..77]`, per Linux `hid-playstation.c`. USB output (`0x02`, 48 bytes) is unchanged from the original bridge.
