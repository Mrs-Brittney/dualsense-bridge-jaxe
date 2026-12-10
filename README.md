# jaxe-dualsense-bridge

Event-driven PS5 DualSense adaptive trigger and haptic rumble mod for **jaxe** via SDL3 rumble hooks and direct HID output reports (USB & Bluetooth).

## Why use this instead of jaxe's own DualSense support?

Since 2026.12.10.1 jaxe has DualSense support built in, and to be fair it's good. It also forwards the game's trigger effects, and its code tries to follow the game's light bar too. So why keep this mod? This is what you get with it right now:

- **Police chase lights.** When the cops are after you the light bar flashes red and blue, the same way GTA does it on a PS5. The colour comes straight from the game, nothing is guessed from rumble. When I tested jaxe 2026.12.10.2, native never showed the police red and blue, while this mod did.
- **Health light.** When your health drops low the light bar goes red. Again that's the game asking for it, we just pass it to the pad.
- **Haptics.** Over USB the voice coil actuators play a signal built from the game's rumble: a low tone for the heavy motor, a higher one for the light motor, and a short kick for every shot and hit. While that plays our reports keep the rumble bits off, so the pad doesn't switch back to old style rumble. On Bluetooth there's no audio path, so it falls back to normal rumble on its own.
- **Triggers that feel like PS5.** The resistance comes from the game's own PS5 trigger effects (per weapon, per zone), sent through our own encoder that checks every value and keeps the last good effect instead of sending garbage. When the game sends nothing you still get rumble based feedback, and the `tuned` profile can add gunfire, impact and aim resistance on top if you want more.
- **The small stuff.** The middle player LED is lit, the last trigger and light bar state comes back when you replug the pad, and closing the jaxe console resets the triggers so they don't stay stiff.
- **One ini file.** Every setting lives in a commented `DualSenseBridge.ini` next to the `.asi`, and the log shows what was loaded.
- **Works on older jaxe too.** Builds before 2026.12.10.1 have no native support at all. The mod was tested on those (GTA6 1.0.2.1 over USB).

Native does a few things this mod doesn't: it plays the PS5 version's actual haptic sounds over USB, supports the DualShock 4, has touchpad gestures and the PS5 R2 notch in cars. If those matter more to you, use native instead. Just don't run both, see [Turning off jaxe's native DualSense support](#turning-off-jaxes-native-dualsense-support).

## This mod vs jaxe native (2026.12.10.x)

The jaxe column is taken from its source at v2026.12.10.1 and v2026.12.10.2 (`playstation.rs`, `ps5_trigger.rs`, `haptics.rs`, `vehicle_notch.rs`, `ps5_rumble.rs`, the launcher's `jaxe.ps1`) and the 2026.12.10.1 release notes.

| | This mod | jaxe native |
|---|---|---|
| Adaptive triggers that feel like PS5 GTA (per weapon resistance etc.) | Yes. Uses the game's own PS5 trigger effects (weapon, feedback, per zone resistance, vibration) through our own encoder, which refuses bad values instead of clamping them. Rumble based fallback when the game sends nothing, plus an optional `tuned` profile (gunfire, impacts, aim resistance, driving notch). Tested on GTA6 1.0.2.1 over USB. | Yes. Also forwards the game's own PS5 trigger effects, decoded the same way. Adds a strength setting (strong, medium, weak, off) and the PS5 version's R2 notch in cars. |
| Light bar driven by the game (red at low health, red and blue in police chases) | Yes, it shows whatever colour the game asks for. When the game hasn't set one, the colour follows rumble strength, or stays dark with `[Lightbar] Mode=off`. | Not in my testing. On 2026.12.10.2 the police chase red and blue never showed up. Its code does read the game's light bar colour and send it to the pad, so the source doesn't show a clear reason. One difference we found: every light bar update it sends also switches on the pad's light bar fade out ("light out") setting, which this mod never does. That may be it, but it isn't confirmed. A colour set with `JAXE_DS_LIGHTBAR` replaces the game's. |
| Haptics | Synthetic voice coil haptics over USB: two tones from the game's rumble plus short bursts for shots and impacts, with gain, low pass and latency in the ini. Bluetooth falls back to rumble by itself. | Plays the PS5 version's own haptic sounds on the actuators over USB (gain with `JAXE_HAPTICS_GAIN_DB`). Over Bluetooth there's no haptics audio, the pad gets normal rumble. |
| Player LEDs | Middle LED on. `[GameHook] PlayerLeds` takes any pattern (0 to 31). | Not set. Its reports never write the player LED bytes. |
| Bluetooth | Yes. Report `0x31` with CRC and a rolling sequence number, padded to the length Windows asks for. Triggers, light bar and rumble work; haptics fall back to rumble. Less tested than USB so far. | Yes. Reads and writes the pad over Bluetooth with CRC, padded the same way. |
| Auto disabling the other one so they don't fight | Yes. `DisableJaxeNative=1` (the default) switches jaxe's native triggers and haptics off at load and keeps SDL3 as the pad source, with one line in the log saying what changed. | No. Its launcher hides SDL3 whenever a DualSense is connected, unless the advanced switches turn native off. |
| Configuration | One commented `DualSenseBridge.ini` next to the `.asi`. Every key is optional and the values are logged at start. | Environment switches in the launcher under System > Advanced switches (`JAXE_DS_TRIGGERS`, `JAXE_DS_HAPTICS`, `JAXE_DS_LIGHTBAR`, `JAXE_DS_TRIGGER_STRENGTH`, `JAXE_HAPTICS_GAIN_DB` and more). |
| jaxe builds before 2026.12.10.1 | Works. That's where it was tested. | Not there yet. |
| Other pads and extras | DualSense and DualSense Edge only. No touchpad or button handling: buttons and sticks come through SDL3 like before. | Also DualShock 4, touchpad gestures (`JAXE_DS_TOUCHPAD`) and the PS5 version's rumble curve. |

## Turning off jaxe's native DualSense support

Running both at the same time is a bad idea. They write to the same pad and take turns, so the triggers and lights jump back and forth. The mod takes care of this for you.

**`DisableJaxeNative` (in `[General]`, on by default).** You don't have to do anything. It's `1` even when the ini or the key is missing, so a plain drop in works. Set `DisableJaxeNative=0` only if you want to keep jaxe's native handling or manage the switches yourself.

**If the log shows a warning.** Open the jaxe launcher, go to System > Advanced switches, put exactly this in the box and restart:

```
JAXE_DS_TRIGGERS=0;JAXE_DS_HAPTICS=0
```

The launcher then keeps SDL3 too. As a last resort set `[GameHook] ChainJaxeHook=1` to call through jaxe's hook; jaxe then keeps writing its own reports beside ours.

How it works:

jaxe 2026.12.10.1 added its own DualSense handling: it reads the pad over HID, redirects the title's pad-apply slot (the same slot the bridge's title hook uses), adds an R2 notch and a rumble curve, streams audio haptics, and its launcher sets `JAXE_SDL_PATH` to `bin\no-sdl` so SDL3 is not loaded. That duplicates what the bridge does and the two write to the pad in turns. All three are environment variables jaxe reads lazily, after it has loaded the mods (`apps/jaxe/src/main.rs`: `load_mods()`, then `run.rs`: `install_dualsense_triggers()`, and SDL starts with the title's input), so the `.asi` can still change them from `DllMain`, before anything else it does:

| Variable | Change | Effect in jaxe |
|---|---|---|
| `JAXE_DS_TRIGGERS` | set to `0` (unless already off) | no apply-slot hook, R2 notch, rumble curve or title lightbar |
| `JAXE_DS_HAPTICS` | set to `0` (unless already off) | no audio-haptics stream to the pad |
| `JAXE_SDL_PATH` | cleared when it names a folder called `no-sdl` (the launcher's) | jaxe loads `SDL3.dll` from its own `bin` folder and SDL is the pad source again. Any other folder is the user's choice and is left alone. |

The previous values are kept in the log: `JaxeNative: DisableJaxeNative=1 JAXE_DS_TRIGGERS=0 (was '1') JAXE_DS_HAPTICS=0 (was unset) JAXE_SDL_PATH cleared (was C:\...\bin\no-sdl); SDL3 stays the pad source`. A switch that is already off is reported as `(already 0)`. Later, about 15-45 s in, `JaxeNative: SDL3.dll is loaded in jaxe; SDL is the pad source ...` confirms SDL3 is in use.

Older jaxe builds (for example 2026.12.06.13) do not read these variables, so setting them is harmless, but they may have their own hook or no SDL3 at all. The bridge then warns instead of pretending it worked:

- `GameHook: slot holds ... (code in jaxe.exe); not hooking. DisableJaxeNative=1 came too late: jaxe had already redirected the apply slot ...`: jaxe read its switches before the `.asi` loaded, or the build ignores them.
- `JaxeNative: WARNING SDL3.dll exists (...) but jaxe did not load it ...` or `... no SDL3.dll next to jaxe ...`, logged once a pad is open and SDL3 is still missing after 45 s.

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

`cl` picks up `hid.lib`, `setupapi.lib` and `ole32.lib` from `#pragma comment(lib, ...)` lines in the source (if your setup ignores them, append `hid.lib setupapi.lib ole32.lib`).

With mingw-w64 (any OS):

```sh
x86_64-w64-mingw32-g++ -std=c++17 -O2 -Wall -Wextra -shared -DDSB_BUILD=\"$(git rev-parse --short HEAD)\" -o DualSenseBridge.asi DualSenseBridge.cpp -lhid -lsetupapi -lole32 -static-libgcc -static-libstdc++
```

`-DDSB_BUILD=...` is optional: it puts the commit in the first log line (`DualSenseBridge loaded (build <sha>)`); without it the line says `build dev`.

Host-side unit tests for the report builder (Linux/macOS/WSL, no Windows needed): `bash tests/run.sh`.

## Configuration (optional `DualSenseBridge.ini`)

Put `DualSenseBridge.ini` next to `DualSenseBridge.asi` (the path comes from the `.asi`'s own location, not the working directory). Every key is optional; a missing file or key uses the defaults below. The sample `DualSenseBridge.ini` in this repo lists every key with its default.

| Key | Default | Effect |
|---|---|---|
| `[General] WriteRetry` | `1` | A failed HID write closes the handle (cancelling the reader's blocking read), waits 1 s, reopens and resends the current state. `0` = old behaviour (failures ignored until the reader notices). Never changes report bytes. |
| `[General] ConsoleReset` | `1` | `SetConsoleCtrlHandler`: closing the jaxe console (or Ctrl+C/Ctrl+Break, logoff, shutdown) resets triggers and rumble. Returns FALSE so jaxe's own handling still runs. Never changes report bytes. |
| `[General] DisableJaxeNative` | `1` | Switches off jaxe's own DualSense handling (jaxe 2026.12.10.1+; see "Turning off jaxe's native DualSense support" above). At load the `.asi` sets `JAXE_DS_TRIGGERS=0` and `JAXE_DS_HAPTICS=0` and clears `JAXE_SDL_PATH` when it names the launcher's `no-sdl` folder. Default `1` when the key or the file is missing, so a plain drop-in works; set `0` to leave jaxe's environment alone. |
| `[Lightbar] Mode` | `legacy` | `off` keeps the lightbar dark (RGB 0,0,0; player LED unchanged). Changes only the three RGB bytes. |
| `[Debug] Verbose` | `0` | `1` = detailed one-off lines: title candidates skipped, the RVA-hint note, the `Coexistence:` report, SDL first calls, heavy-rumble events, the haptics format and SDL hold-back notes, and the full `[GameHook]` config line. Warnings and errors are logged either way. |
| `[Debug] StateLog` | `0` | `1` writes a throttled one-line state dump (`state t=... L= R= L2= R2= rt= lt= rgb= ok= fail=`, taken from the last report actually written) `StateLogHz` (1-10, default 4) times per second, capped at `StateLogMaxLines` (default 20000) per session. |

## Profiles (`[General] profile`)

An optional `DualSenseBridge.ini` placed **next to `DualSenseBridge.asi`** (the bridge finds it from the `.asi`'s own path, not the working directory) selects the profile. A commented sample ships in this repo.

```ini
[General]
; legacy (default) or tuned. Keep comments on their own line.
profile=legacy
```

- With `[GameHook]` on, the game's own trigger blocks and colour replace the profile's per trigger / for the lightbar wherever the game sent them; the profile below is the fallback layer for everything else.
- **legacy** (default; also used when the ini is missing or `profile` is invalid): the original mapping, byte-for-byte the same output reports and write cadence (with `[GameHook] Triggers=0`, `Lightbar=0` and `[Haptics] Mode=off`; by default the game's effects and the haptics stream are layered on top).
- **tuned**: built on the legacy mapping, with these additions (all values are `[Tuned]` ini keys; defaults in code):
  - **Impacts** (fast rise of `max(L,R)` by `ImpactRiseMin` within `ImpactRiseWindowMs`), scaled by peak and auto-released after `ImpactReleaseMs` (150-400 ms):
    peak < 150 = light R2 tap (`0x06`, `ImpactLightForce`); 150-219 = R2 burst (`0x02`, `ImpactMediumForce`); 220+ = heavy R2 burst (`ImpactHeavyForce`) plus a short L2 jolt (`0x01`, `ImpactJoltForce` for `ImpactJoltMs`).
  - **Automatic fire**: `GunMinPulses` rising edges on the high-frequency (R) motor spaced `GunMinIntervalMs`-`GunMaxIntervalMs` apart switch R2 to a low-strength vibration (`0x06`, `GunAmplitude`) whose frequency follows the measured fire rate (`GunFreqMultiplier`, clamped to `GunFreqMin`-`GunFreqMax` Hz). Released 150-300 ms after the last shot.
  - **Aim resistance**: on foot, while L2 is held (`AimEngageDepth`), light rigid L2 resistance from ~30% travel (`AimStart`, `AimForce`). Disabled while a driving pattern is detected (sustained low-frequency rumble, or R2 throttle with engine rumble; `Drive*`/`Throttle*` keys).
  - **Burnouts**: sustained `L >= 145` (`BurnoutLowFreqMin`, `BurnoutSustainMs`) uses exactly the legacy mapping.
  - Anything not recognised falls back to the legacy mapping.
  - `SonyModes=1` (default `0`) expresses the tuned effects with the zone trigger modes from our own encoder (`DualSenseCore.h`): gunfire and light impacts as `0x26` vibration, medium/heavy impacts as `0x25` weapon (zones 2-6), the L2 jolt and aim as `0x21` feedback; forces map to levels 1-8 (215 -> 7). The encoder covers all six modes (feedback, weapon, vibration, multi-position feedback, slope, multi-position vibration), range-checks every argument and refuses (keeps the previous effect) rather than clamping.
  - `Notch=1` (default `0`) gives R2 a single resistance bump while driving, at `NotchZone` (0-9, default `7` = about 70% of travel) with `NotchStrength` (1-8, default `2`). It replaces the rumble-mapped R2 effect only while the driving detector above is on and no gunfire or impact effect is running; burnouts keep the legacy mapping, and a game R2 effect from `[GameHook]` replaces it. Driving state comes from the rumble-based detector (the game's effect objects carry no driving flag). Built with the multi-position feedback mode of our encoder.
  - HID output limited to ~60 Hz with de-duplication (`WriteIntervalMs`); every force is capped at 215; rumble-driven resistance is released if the game sends no rumble update for `SustainReleaseMs` (burnouts exempt); SDL rumble `duration_ms` is honoured (`HonorDuration`).

The `Tuned:` lines in the log show the values that were loaded.

## The game's own effects (`[GameHook]`, on by default)

With `[GameHook] Triggers=1` and/or `Lightbar=1` (both the default, confirmed on hardware with GTA6 1.0.2.1 over USB: trigger resistance while shooting, red lightbar at low health, red/blue flashing with police) the bridge uses the effects the game itself asks for instead of guessing from rumble. Set both to `0` (and `[Haptics] Mode=off`) for the original bridge's reports. The game's last trigger and lightbar state is kept and sent again after the pad is unplugged and plugged back in (the writer resends on every reopen). Two routes, both feeding the same writer and our own encoder:

1. **SDL calls** (`Sdl=1`): `SDL_SendGamepadEffect` / `SDL_SendJoystickEffect` (47-byte PS5 effect block: trigger blocks if its enable bits `0x04`/`0x08` are set, colour if `0x04` in the second byte) and `SDL_SetGamepadLED` / `SDL_SetJoystickLED`, hooked through `GetProcAddress` and the import tables like `SDL_RumbleGamepad`. jaxe v2026.12.09.3 does not call any of them (of the SDL output functions its SDL layer resolves only `SDL_RumbleGamepad`), so this route is for other hosts or later jaxe builds.
2. **Title hook** (`TitleHook=1`), the route that works with jaxe today. A worker thread finds the title module. jaxe maps the game exe with `LoadLibraryExW` from its cache, as `%LOCALAPPDATA%\jaxe\cache\images\jaxe-image-<first 16 hex digits of the exe's blake3>.dll` (for 1.0.2.1: `jaxe-image-b99f876b74d4a77f.dll`, SizeOfImage `0xB06D000`), next to smaller `jaxe-image-*.dll` files for the DLLs the title ships. The bridge lists modules with a toolhelp snapshot (every poll, 2x per second). Named candidates are modules whose file name matches a pattern in `Module` (default `jaxe-image-*.dll;game_scarlett_master.exe`, `;` separated, `*`/`?` globs, case-insensitive) or contains `BuildHash` (default `b99f876b74d4a77f`); a named candidate must be x64 with a code section, pass `ImageSize`, and have `ApplyRva`/`SlotRva` inside its SizeOfImage (so the small jaxe-image DLLs drop out). The one containing `BuildHash` wins; otherwise the earlier pattern, then the larger image, and the choice is logged when several qualify. For the first `PreferNameSec` (default 20) seconds only named candidates count. After that it also accepts a fallback, but only one that passes every check: x64 PE, has an executable section, at least 64 MiB, `ImageSize` accepts it, `ApplyRva`/`SlotRva` fit inside its `SizeOfImage`, and it is not `jaxe.exe`, `SDL3.dll`, the bridge's own `.asi`, a DLL under the Windows directory, anything under jaxe's folder (the directory of the host exe and its `bin\` subtree) or a name in `FallbackExclude` (default `libxess*,amd_fidelityfx*,nvngx*,sl.*,dstorage*,d3d12*`). Modules in `%LOCALAPPDATA%\jaxe\cache\images` are never excluded. Among acceptable fallbacks a name containing `BuildHash` wins, then an `.exe` image over a `.dll`, then the largest. Last, a memory sweep (every 5 s) looks for x64 PE images that are *not* in the loader list (a manually mapped title) with the same size/hint checks; each is logged once with its PDB or export name if readable. A candidate that fails a check is logged once with the reason and the search keeps polling until the named module or an acceptable candidate appears, or `ScanTimeoutSec` (default 120) passes. Logs: `GameHook: looking for the title module ...` at start; with `ListModules=1` (default `0`) the full module list (name, path, base, `SizeOfImage`) once, then every new module as it appears; every 30 s while not found a status line (up to 8 modules over 16 MiB) plus the full list again (the first 10 times), and both again at the timeout; the module path, base and `SizeOfImage` when found. If the module is found but the vtable slot does not hold the apply pointer yet, it is checked again every second for up to 60 s. It then locates the pad-apply method by `ApplySignature` (exactly one match required) or, without one, the `ApplyRva` hint for GTA6 Xbox 1.0.2.1, checks that the vtable slot (`SlotRva`, or the only data slot holding that pointer) really holds it, and swaps that one pointer with `InterlockedCompareExchangePointer`. The hook calls the original, then reads the effect list `{objects, count}`: every pointer is checked with `VirtualQuery`, the vtable must be data in the image and the kind getter (vtable entry 1) code in the image. The slot is the only game memory the bridge writes; it is put back on `FreeLibrary`. Nothing runs under the loader lock.

How the effect objects are read is set by `Layout`: `auto` (default), `floats` or `bytes`. Field data from GTA6 1.0.2.1 under jaxe (`run-7de9b87.log`, USB) shows **two families of effect classes** in the same list; the vtable and the type getter (vtable entry 1) tell them apart:

- **Trigger-rumble levels**: type 0 (vtable RVA `0x65F0A90`, getter `0x4810`), side `0`/`1` at `+8` (0 = left, 1 = right), one `f32` level at `+0x10`. Matches jaxe's own reading (type 0 = a trigger-rumble level from the first `f32`, type 10 = a byte level). Bytes `+0x14..` are not parameters: on a right-side object they hold stack padding (`0x00007FFA`, the high half of an address, then the next object's vtable pointer), on a left-side object small integers or `0xB1`; the level is still the float at `+0x10` and tracks the left level (same pulse timing). They were never a different class, only objects built on the stack next to each other. Levels are 1/256 steps; the title also sends `0.004-0.07` jitter between real `0.3-1.0` pulses, so a level under `0.10` ends the pulse.
- **Adaptive-trigger classes** with side **2 = L2 / 3 = R2** and **byte** parameters (the `bytes` layout): type 7 (vtable `0x65F0B70`, getter `0x5747940`) = ten per-zone strengths at `+0x10..+0x19`, a flag byte (`0x50`/`0x51`) after them; type 4 (vtable `0x65F0B10`, getter `0x4500A0`) = weapon start, end, strength; type 3 (vtable `0x65F0AF0`, getter `0x552F00`) = feedback position, strength (then a `0x50`/`0x51` byte); type 2 (vtable `0x65F0AD0`, getter `0x493A20`) = off, its parameter bytes are stack garbage. The type 7 arrays (`1 1 1 1 1 1 1 2 2 1`-like, `0 0 0 0 0 0 2 3 2 2`) resemble per-zone resistance presets; whether the game's own Xbox build intends them for the pad is unknown, the decode just follows the bytes.

`auto` decodes type 0 and 10 as levels and everything else as the `bytes` layout. `floats` (the old default) reads every type as floats and so cannot decode the adaptive classes; `bytes` reads only sides 2/3/4. Types 6, 59, 68 and 79 of jaxe's adaptive mapping, and any other new type, have still never been seen.

A rumble level sits **over** the adaptive effect on that trigger and gives it back when the level ends; a pulse that ends with no adaptive effect under it sends trigger-off so the pad stops vibrating.

`LogEffects=1` logs one line per changed object (at most every 100 ms per kind/side/class, the first of each always): `fx t=<ms since attach> kind= w8= vt=<vtable RVA> get=<vtable[1] RVA> v=<16 bytes from +0x10> [level=<f32>] in=L<L2 input>/R<R2 input> -> <result> dry=<decode result> out=<the 11 trigger bytes it would send>`. `LogEffects` also writes `input t=<ms> L2|R2 down (<depth>)` / `up (peak <depth>)` lines (down at >= 40, up at <= 10 of 255), so an effect can be matched to the button that caused it without a stopwatch. `dry` shows what the decode does even with `Triggers=0`, so a run with no output change already validates the decode. It also logs `GameHook: apply called ...` once per distinct pad vtable (the pad class and the raw r8/r9 values). `LogEffects=2` adds `diag` groups: rcx, rdx, r8 and r9 as the hook received them (any readable pointer: 0x80 bytes, plus 0x40 bytes behind up to 4 pointers into the title image or heap, and annotations for pointers into other DLLs), and the effect objects (0x40 bytes with their vtable RVAs, one key per class); a group is only written when its bytes changed, at most every 200 ms per group and at most `DiagPerKeyMax` (default 8) groups per argument or class. All times are ms since the `.asi` loaded. `EffectLogMax` (default 2000) caps the fx/input lines per session; the dumps have a budget of their own, `DiagLogMax` (default 1500), so they cannot use up the fx lines (in the first field run they were 94% of a 6000-line cap, which ended at t=118 s).

Game trigger blocks replace the rumble-derived ones per trigger once the game has sent one; the game's colour replaces ours until it resets it (then the `[Lightbar] Mode` behaviour applies). If nothing is found, everything falls back to the rumble-derived output and the log says why (`GameHook: ...`). A rumble-pattern fallback for the wanted-level flashing was left out: rumble carries no police or wanted information, and the flashing has no rumble signature that could be told apart from sirens, engines or gunfire.

Signature for a new exe build: dump the title module (e.g. with x64dbg's *Scylla* or `procdump -ma` of `jaxe.exe`, then cut the image range from the `GameHook: title module found (...): <path> at 0x... SizeOfImage 0x...` log line), find the apply method (the old RVA in the 1.0.2.1 image is `0xC16250`), take 24-32 bytes from its start, wildcard (`??`) every RIP-relative displacement and immediate address, check it matches exactly once in the new image, and put it in `ApplySignature` (with `ApplySignatureOffset` if the pattern does not start at the function).

**Coexistence with jaxe.** With SDL3.dll loaded in jaxe, SDL owns the pad and sends rumble packets (`SDL_RumbleGamepad`, every change and again every second while rumbling); those set only the motor bits (plus SDL's "disable audio haptics" bit), not the trigger or lightbar bits, so our trigger and lightbar bytes stay in effect. jaxe's own HID writer (which is what `JAXE_DS_TRIGGERS=1` / `JAXE_DS_LIGHTBAR` feed) only runs when SDL3 is not the pad source; then it writes rumble, triggers and lightbar on every change and our reports alternate with it, and our rumble hooks see no rumble. jaxe 2026.12.10.1+ turns its native DualSense handling on by default and its launcher hides SDL3 when a DualSense is connected, so the bridge switches it off itself: see "Turning off jaxe's native DualSense support" near the top. The bridge logs a `Coexistence:` line 15 s after start (`Verbose=1`) with what it found. `JAXE_DS_TRIGGERS=1` swaps the same vtable slot as the title hook, which then refuses it (or set `ChainJaxeHook=1` to call through jaxe's hook). `[General] ExclusiveOutput=1` makes the bridge the only writer by not forwarding SDL's rumble (and, with `Sdl=1`, effect/LED) calls.

| Key | Default | Effect |
|---|---|---|
| `[General] ExclusiveOutput` | `0` | `1` = SDL's rumble packets are not sent (the bridge reports success to jaxe and writes the motors itself). |
| `[GameHook] Triggers` / `Lightbar` | `1` / `1` | Use the game's trigger effects / lightbar colour. |
| `[GameHook] PlayerLeds` | `4` | Player-LED byte sent with the game's colour. |
| `[GameHook] Sdl` / `TitleHook` | `1` / `1` | The two routes above (only active when `Triggers`, `Lightbar` or `LogEffects` is on). |
| `[GameHook] LogEffects` | `0` | `1` = log changed effect objects with a dry-run decode; `2` = also dump the apply call's arguments and objects (see above). Works with `Triggers=0`. |
| `[GameHook] EffectLogMax` | `2000` | Line cap for the fx and input log lines per session. |
| `[GameHook] DiagLogMax` / `DiagPerKeyMax` | `1500` / `8` | `LogEffects=2` dump budget (lines per session, separate from `EffectLogMax`) and groups per argument or effect class. |
| `[GameHook] Layout` | `auto` | `auto` (levels as floats, adaptive classes as bytes), `floats` or `bytes`, see above. |
| `[GameHook] ApplySignature` / `ApplySignatureOffset` | empty / `0` | Byte pattern for the apply method. |
| `[GameHook] Module` | `jaxe-image-*.dll;game_scarlett_master.exe` | `;`-separated file names or globs for the title module (case-insensitive). Matches must still fit the RVA hints. |
| `[GameHook] BuildHash` | `b99f876b74d4a77f` | Prefix of the exe's blake3. A module whose name contains it counts as named and wins over other matches (jaxe names its cached title image `jaxe-image-<hash prefix>.dll`). Empty = off. |
| `[GameHook] PreferNameSec` | `20` | Seconds during which only `Module` is accepted; then fallbacks that pass every check. `0` = fallbacks at once. |
| `[GameHook] FallbackExclude` | `libxess*,amd_fidelityfx*,nvngx*,sl.*,dstorage*,d3d12*` | Comma/semicolon separated file-name globs (`*`, `?`) never taken as a fallback title. A module named by `Module` is never excluded. |
| `[GameHook] ListModules` | `0` | `1` = log every loaded module (name, path, base, SizeOfImage), new modules as they appear, and the list again every 30 s while searching and at the timeout. |
| `[GameHook] ImageSize` | `0` | `0` = no SizeOfImage check. A page-aligned value must equal SizeOfImage. Any other value means SizeOfImage within ±64 KiB of it: the old shipped default `0xB06C200` (jaxe's `IMAGE_MAX`, a pointer-validation bound) therefore still accepts the real `0xB06D000`, and the log suggests `ImageSize=0`. |
| `[GameHook] UseRvaHints`, `ApplyRva`, `SlotRva` | `1`, `0xC16250`, `0x65F1CF0` | Hints for GTA6 Xbox 1.0.2.1 (exe blake3 `b99f876b74d4a77f03af5f878223b27bd647b5c35a79d5decd9f716504239e93`); skipped when they do not fit the module's SizeOfImage. |
| `[GameHook] ChainJaxeHook` | `0` | Accept and call through a slot `JAXE_DS_TRIGGERS=1` already redirected. A last resort: jaxe keeps writing its own reports beside ours. Prefer `[General] DisableJaxeNative=1`. |
| `[GameHook] ScanTimeoutSec` | `120` | Stop looking for the title module after this (the module list is logged then). |

## Audio haptics (`[Haptics]`, `Mode=synthetic` by default)

Over USB the DualSense is also a 4-channel 48 kHz audio device: channels 1-2 go to the headset/speaker, channels 3-4 drive the left/right actuators. The pad plays channels 3-4 on the actuators only while output reports leave the rumble-emulation bits clear (common block byte 0, `0x01` compatible vibration and `0x02`; SDL documents `0x02` as "disable audio haptics" and sets it in every rumble packet). So with `Mode=synthetic` or `Mode=game`, once the stream is running:

* our reports clear those two bits and send motors 0 (the trigger, lightbar and LED bytes are unchanged);
* SDL's rumble calls still feed the bridge, but after one zero-rumble call (to end SDL's held rumble) they are not passed to SDL, as with `ExclusiveOutput=1`;
* the game's rumble levels are rendered as actuator audio: the low-frequency motor as a ~45 Hz tone on the left actuator, the high-frequency motor as ~170 Hz on the right, plus short decaying bursts for detected shots (rising edges on the high-frequency motor) and impacts (a fast rise of the stronger motor), through a 4th-order Butterworth low-pass at `CutoffHz`.

The endpoint is found by friendly name (`Endpoint`, default `Wireless Controller`; on the test PC it matched `Speakers (6- DualSense Wireless Controller)`, 4 ch 48 kHz float, shared mode) or exact `EndpointId`; the log names the endpoint chosen in one line (`Haptics: streaming to '...' (...)`), and `ListEndpoints=1` also lists every active render endpoint once. Shared mode uses the Windows mix format (must be 4 channels, float32 or 16-bit); `Exclusive=1` asks for 4 ch / 48 kHz / 16-bit and falls back to shared. On Bluetooth (no audio over this path), with no matching endpoint, an unexpected format or a lost device, the stream stops, the bits come back, and the normal rumble path continues; this is logged once and the endpoint is retried quietly every 5 s. While no pad is open (before it is plugged in, or after it is unplugged mid-game) the haptics thread waits for the HID reader to reopen it, then checks the transport again.

`Mode=game` additionally logs where the title's haptics mixer is (`MixerSignature`, or the first bytes at `MixerRva`, default `0x4E59960`, from the hint VA `0x144E59960` with image base `0x140000000`). Nothing is patched; the game-audio ring has no producer yet, so it renders the synthetic signal.

Coexistence: jaxe's own HID writer (only used when SDL3.dll is absent) sends `0x03` in byte 0 with every report and would switch the actuators back to rumble; keep SDL3.dll present when using haptics. Confirmed on hardware over USB (GTA6 1.0.2.1).

| Key | Default | Effect |
|---|---|---|
| `[Haptics] Mode` | `synthetic` | `off`, `synthetic` or `game`. |
| `[Haptics] Endpoint` / `EndpointId` | `Wireless Controller` / empty | Which render endpoint. |
| `[Haptics] ListEndpoints` | `0` | `1` = log every active render endpoint (name, id) once per run. |
| `[Haptics] Exclusive` | `0` | WASAPI exclusive mode. |
| `[Haptics] Gain` | `100` | Percent, 0-200. |
| `[Haptics] CutoffHz` | `1500` | Low-pass, 100-4000 Hz. |
| `[Haptics] LatencyMs` | `20` | Target buffer, 10-100 ms. |
| `[Haptics] MixerSignature` / `MixerRva` | empty / `0x4E59960` | `Mode=game` locate-and-log only. |

## Trigger encoder

`DualSenseCore.h` has our own encoder for the six zone-based adaptive-trigger modes, written from the public DualSense output-report layout: feedback, weapon, vibration, multi-position feedback, slope feedback and multi-position vibration (`0x21` feedback, `0x25` weapon, `0x26` vibration; `0x05` off). Each encoder range-checks its arguments and refuses (returns false and keeps the previous effect) rather than clamping. Hand-computed test vectors are in `tests/core_tests.cpp`. The legacy mapping does not use it; the game-effect hook and the tuned profile (`SonyModes=1`) do.

## Logs

`DualSenseBridge.log` is written to the launch working directory.

Logging is light by default. A default run writes only: `DualSenseBridge loaded (build <sha>)`; the config summary (`Config: ini=...`, `Config: WriteRetry=...`, a short `Config: GameHook ...` line, `Config: [Haptics] ...`); `Opened DualSense ...` on each (re)connect; `GameHook: looking for the title module ...`, `GameHook: title module found ...` and `GameHook: title pad-apply hooked ...` (or the reason it did not hook, and a status line every 30 s while not found); `Haptics: streaming to '<endpoint>' (...)` or one fallback line (Bluetooth / no endpoint), plus `Haptics: stream stopped` after an unplug; and warnings/errors (failed HID writes, invalid ini values, coexistence problems). Detailed categories are opt-in: `[Debug] StateLog=1` (state lines), `[Debug] Verbose=1` (one-off details), `[GameHook] LogEffects=1`/`2` (fx and L2/R2 input lines, argument dumps), `[GameHook] ListModules=1` (module lists), `[Haptics] ListEndpoints=1` (render endpoints). On each jaxe launch the previous log is moved to `DualSenseBridge.log.old`; a second process loading the `.asi` during the same launch (e.g. launcher + game) keeps appending instead of rotating. Heavy-rumble/event lines (`[Debug] Verbose=1`) are capped at 200 per session; `[Debug] StateLog` lines have their own cap (`StateLogMaxLines`). On `DLL_PROCESS_DETACH` the bridge sends the trigger/rumble reset directly (try-lock, no waits under the loader lock).

## Bluetooth

Bluetooth output uses report `0x31` (78 bytes): `[0]=0x31`, `[1]=sequence<<4` (0-15, incremented per report, reset on open), `[2]=0x10`, the 47-byte common block at `[3..49]`, CRC-32 over `0xA2` + bytes `0..73` at `[74..77]`, per Linux `hid-playstation.c`. USB output (`0x02`, 48 bytes) is unchanged from the original bridge.
