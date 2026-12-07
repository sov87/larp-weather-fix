# larp-weather-fix

Runtime fixes for dynamic weather progression and seasonal scheduling under [`larp`](https://github.com/larp-emu/larp) and `larp`-based forks (targeting build `b99f876b74d4a77f03af5f878223b27bd647b5c35a79d5decd9f716504239e93` / PE timestamp `0x6AF783D4`).

**This repository contains no title files, proprietary code, extracted XML/data tables, or asset strings.** All seasonal weather equivalences and cycle/subseason hashes are discovered dynamically at runtime from the title's own in-memory schedule tables. No title files or save files are modified.

---

## Standalone ReShade Add-on vs. Native Rust `larp` Integration

This repository provides **two independent implementations** of the exact same 7 fixes:

| | Standalone ReShade Add-on (`addon/`) | Native Rust Integration (`rust/`) |
|---|---|---|
| **Who it's for** | End users on any existing `larp` / `larp`-fork build who want a drop-in fix without recompiling `larp.exe` | `larp` and `larp`-fork maintainers merging the fix directly into `larp.exe` |
| **How it hooks** | Runtime MinHook (`v1.3.3`) detours loaded via ReShade 6.8+ (`larp-weather-fix.addon64`) | Native `larp_loader::patch` (3-byte surgical Fix 1) + `larp_loader::detour` installed **before title threads start** |
| **Graphics / D3D12 impact** | Zero D3D12/DXGI hooks inside the add-on itself (compatible with `larp-hdr.addon64`), though it requires ReShade (`dxgi.dll`) | **Zero ReShade / `dxgi.dll` / MinHook dependency** — avoids any D3D12 wrapper overhead or GPU driver conflicts |
| **Diagnostics & toggles** | Live ReShade ImGui **"Weather Fix"** overlay tab, per-fix checkboxes, manual recovery buttons, `larp-weather-fix.ini` | `tracing` diagnostics + `LARP_WEATHER_FIX=0` environment switch (enabled by default on matching builds) |

> **Recommendation for fork authors:** Prefer the native Rust integration in [`rust/`](rust/) so users get the weather fix automatically without needing ReShade (`dxgi.dll`).

---

## How the Dynamic Weather System Actually Works (Why You Might Not See Rain Immediately)

Before assuming the fix isn't working after 30 minutes of sunny skies, it helps to know how the title's dynamic weather engine is designed:

- **Multi-day seasonal schedules, not random rolls:** Weather is driven by pre-authored multi-day schedules split across **4 seasons × 2 subseasons (8 subseasons total)**, with each subseason cycling through dozens of distinct 24-hour day patterns (e.g., ~54 days in Winter 1).
- **Subtle, gradual transitions:** Each in-game day transitions smoothly across several scheduled weather slots (clear → scattered clouds → overcast → showers/storms → clearing). Because one full in-game day takes roughly **48 minutes of real time**, playing for 20–30 minutes in a single stretch often covers only part of one scheduled day.
- **Dry vs. wet seasons are intentional:** Early-game **Winter** subseasons are predominantly sunny, clear, and partly cloudy with occasional light drizzle, showers, or morning mist/fog — you can easily go multiple in-game days in Winter without seeing heavy rain. **Spring** and especially **Summer / Autumn** introduce much more frequent afternoon showers, heavy rain, thunderstorms, and tropical storm patterns as progression advances the season.
- **Scripted missions still override weather on purpose:** Missions and active atmosphere presets intentionally lock weather for specific scenes. The fix stays strictly hands-off while a mission or preset is active, then lets weather return smoothly to the live seasonal cycle afterward instead of getting stuck permanently on one sunny preset.

---

## What the 7 Fixes Address

1. **Overtime `bPersist=0` lock leak:** `SET_WEATHER_TYPE` hardcoded `persist_after_overtime = 1` instead of honoring the caller's `bPersist` flag on timed transitions, permanently leaking forced weather locks.
2. **Seasonal lookup, safe release & mid-overtime clear:** Many callers pass un-suffixed / generic weather types that don't appear in non-default subseasons' `B[]` arrays, causing release handoffs to exit early without clearing the forced lock. Also fixes `CLEAR_WEATHER_TYPE_PERSIST` being a no-op if called mid-overtime transition. Seasonal equivalences are built dynamically in RAM from the loaded `DayPattern` `arrA`/`arrB` pairs.
3. **Overtime Stage-2 release, hold timer & forecast clock-domain alignment:** Stage-2 release probed dynamic weather without `timeOffset` and computed `holdUntilEpochSec` from raw clock time without `dayOffset`/`timeOffset`, causing weather snapping or multi-day stalled holds. Forecast queries also omitted `timeOffset`.
4. **Day-0 unsigned wraparound & pre-1970 offset guard:** `GetPrevDayPattern` computed unsigned `(dayIdx - 1) % numDays`, wrapping on day 0. Schedule offsets are also normalized non-negative to avoid crossing backward across the 1970 epoch boundary.
5. **`_RESET_WEATHER_OVERRIDES` cleanup stub:** Implements the build's no-op lock/unlock stub so script cleanup paths actually release residual locks and freezes.
6. **Monotonic progression-stage season sync:** Reconciles saves whose persisted season fell behind the save's progression flags, moving forward only (never demoting active subseasons) and reading target cycle/season hashes directly from the loaded in-memory season tables.
7. **Free-roam orphaned-lock / freeze watchdog:** Safety net that smoothly releases lingering forced/frozen weather in free roam after configurable grace windows (15s post-mission, 30s post-save, 120s general free roam), strictly hands-off whenever a mission, atmosphere preset, pause menu, or scripted transition is active.

---

## ReShade Diagnostic Panel ("Weather Fix" Tab)

When using the standalone ReShade add-on, press **`Home`** in-game and open the **`Weather Fix`** tab:

- **Top Status Banner:** Shows green **`Active on ... (12/12 hooks)`** once the mapped title image is verified and hooked. On any unsupported build it turns red/yellow and stays safely idle without modifying memory.
- **Live Weather Telemetry:**
  - **State:** `DYNAMIC (Normal)` in normal free roam, `MISSION / PRESET ACTIVE (Watchdog hands-off)` during missions/presets, `RELEASING TO DYNAMIC` during smooth handoffs, or `LOCKED / FORCED` / `FROZEN` if a lock is active.
  - **Season & Stage Min:** Displays the active season/subseason, solar day-of-year (`DOY`), current day in the subseason's multi-day schedule (e.g., `Day 9 / 54`), and whether it is `[IN SYNC]` with the current progression stage.
  - **Weather & Interp Bar:** Displays the live `#index (0xHASH) -> #index (0xHASH)` pair and real-time interpolation progress (`0.000` → `1.000`) read straight from the engine's live state — if the two IDs differ and the bar moves, dynamic weather is actively blending in-engine.
  - **Clock, Offsets, Locks & Context:** Shows in-world clock, `dayOffset` / `timeOffset`, active `Force Lock` / `Frozen` / `Override`, active overtime/hold timers, `OnMission`, `ActivePresets`, and live watchdog countdown (if any).
  - **Manual Controls:** **`Release Stuck Lock Now`** and **`Sync Season to Stage Now`** trigger safe game-thread recovery on demand.
- **Fix Activity Counters:** Live counters showing each time Fixes 1–7 intervene during your session.
- **Fix Toggles & Watchdog Settings:** Every fix (1–7) and grace timer is live-toggleable and saved to `larp-weather-fix.ini`.
- **Recent Weather Events:** Rolling timestamped log of script weather calls, saves/loads, and fix actions.

---

## Installing the Standalone ReShade Add-on (`addon/`)

### Requirements
- Windows 10/11 x64
- **ReShade 6.8.0+ with Full Add-on Support** downloaded directly from [reshade.me](https://reshade.me/) *(not bundled in this repository)*

### Install
1. Install ReShade 6.8+ (Full Add-on Support) onto `larp\bin\larp.exe` (DirectX 10/11/12).
2. In `larp\bin\ReShade.ini`, make sure `AddonPath=.` is set and disable unused heavy built-in add-ons:
   ```ini
   [ADDON]
   AddonPath=.
   DisabledAddons=generic_depth@ReShade,effect_runtime_sync@ReShade
   ```
3. Copy `larp-weather-fix.addon64` (and optionally `addon/larp-weather-fix.ini`) into `larp\bin\` next to `larp.exe`.
4. Launch via `larp`, press **`Home`**, and check the **`Weather Fix`** tab.
   *(Compatible alongside `larp-hdr.addon64` — zero D3D12/DXGI hooks.)*

### Building the Add-on from Source
Requires Visual Studio 2022 (MSVC x64 C++20) and Python 3:
```bat
cd addon
python fetch_deps.py
build.cmd
```
`fetch_deps.py` downloads ReShade `v6.8.0` headers (BSD-3-Clause), Dear ImGui `v1.92.5-docking` headers (MIT), and MinHook `v1.3.3` (BSD-2-Clause), then `build.cmd` compiles `larp-weather-fix.addon64`.

---

## Integrating the Native Rust Module into a `larp` Fork (`rust/`)

See [`rust/INTEGRATION.md`](rust/INTEGRATION.md) for full details. Quick summary:
- Apply [`rust/larp-dilih-weather-fix.patch`](rust/larp-dilih-weather-fix.patch) directly with `git am`, **or**
- Copy [`rust/weather.rs`](rust/weather.rs) to `apps/larp/src/weather.rs`, add the `Weather` hook definitions from [`rust/hooks_snippet.rs`](rust/hooks_snippet.rs) to `crates/larp-game/src/hooks.rs`, and call `crate::weather::install(&hash, image.base());` in `apps/larp/src/run.rs` before title threads start.
- Users can disable it at runtime with `LARP_WEATHER_FIX=0`.

---

## License
Licensed under the **GNU General Public License v3.0 or later (`GPL-3.0-or-later`)** — see [`LICENSE`](LICENSE).
Third-party attributions for optional standalone add-on build dependencies are listed in [`THIRD_PARTY_NOTICES.txt`](THIRD_PARTY_NOTICES.txt).
