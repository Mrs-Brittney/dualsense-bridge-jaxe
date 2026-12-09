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
