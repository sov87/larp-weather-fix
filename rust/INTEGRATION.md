# Native Rust Integration Guide for `larp` Forks

This folder contains a clean-room, zero-ReShade, zero-MinHook Rust implementation of all 7 weather and season fixes designed to integrate directly into `larp` and `larp`-based forks.

## Files
- [`weather.rs`](weather.rs) — Drop-in module for `apps/larp/src/weather.rs`.
- [`hooks_snippet.rs`](hooks_snippet.rs) — Struct definitions (`Weather`, `WeatherCalls`, `WeatherGlobals`), build `b99f876b...` hook table, and unit test for `crates/larp-game/src/hooks.rs`.
- [`larp-dilih-weather-fix.patch`](larp-dilih-weather-fix.patch) — Ready-to-apply `git format-patch` against `larp` / `larp-dilih` `rel/1.2.2`.

## Quick Apply (Git Patch)
```powershell
git am larp-dilih-weather-fix.patch
cargo test -p larp-game weather_hook_table_is_consistent
cargo check --release -p larp
```

## Manual Integration Steps
1. Add `pub weather: Option<Weather>,` to `Hooks` in `crates/larp-game/src/hooks.rs`, and append the structs, retail build table, and unit test from [`hooks_snippet.rs`](hooks_snippet.rs).
2. Copy [`weather.rs`](weather.rs) to `apps/larp/src/weather.rs`.
3. In `apps/larp/src/main.rs`, add:
   ```rust
   mod weather;
   ```
4. In `apps/larp/src/run.rs`, call before title threads spawn (e.g., alongside `crate::hooks::rain_height_range`):
   ```rust
   crate::weather::install(&hash, image.base());
   ```

## Design Notes
- **Installed before title threads run:** Uses `larp_loader::patch` (a 3-byte rewrite for Fix 1: `mov r8b, 1` -> `mov r8b, bl`) and `larp_loader::detour` (10 detours with 5–9 byte exact whole-instruction `entry` + `rip_relative` verification).
- **Zero embedded title data tables:** Seasonal weather equivalences (`arr_a <-> arr_b`) and cycle/subseason hashes are discovered dynamically at runtime from the loaded `SetEntry` / `CycleEntry` / `DayPattern` memory tables.
- **Runtime toggle:** Enabled by default when the build BLAKE3 hash matches; set `LARP_WEATHER_FIX=0` (or `off` / `false` / `no`) to disable.
- **Zero D3D12/DXGI involvement:** Does not require ReShade (`dxgi.dll`), avoiding any D3D12 wrapper interaction or pipeline cache side effects.
