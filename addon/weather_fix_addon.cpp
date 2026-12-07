// larp-weather-fix.addon64 — Runtime Dynamic Weather & Season Fix for larp
// Standalone ReShade 6.8+ add-on (zero D3D12/DXGI hooks — compatible with larp-hdr.addon64).
// Zero modifications to title files, saves, or larp.exe. Zero embedded title data tables or asset strings.
// Licensed under GPL-3.0-or-later.

#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <psapi.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>

#define ImTextureID ImU64
#include <imgui.h>
#include <reshade.hpp>

#include "MinHook.h"

extern "C" __declspec(dllexport) const char* NAME = "Larp Weather Fix";
extern "C" __declspec(dllexport) const char* DESCRIPTION =
    "Fixes dynamic weather progression, seasonal lookup lock leaks, overtime/hold clock-domain "
    "snapping, day-0 wraparound, progression-season desync, and orphaned free-roam weather locks "
    "under larp with live ReShade diagnostics (zero D3D/DXGI hooks, compatible with larp-hdr).";

namespace {

// ---------------------------------------------------------------------------
// Target build identification (PE TimeDateStamp 0x6AF783D4 / build b99f876b)
// ---------------------------------------------------------------------------
constexpr uint32_t kExpectedTimestamp = 0x6AF783D4u;
constexpr uint32_t kMinImageSize      = 0x0AC00000u;
constexpr int      kMaxWeatherTypes   = 256;
constexpr int      kMaxSubseasons     = 8;

namespace rva {
// Runtime state globals
constexpr uintptr_t kStoryCondSlots      = 0x09DF7A28; // u32 pow2 slot count
constexpr uintptr_t kStoryCondTablePtr   = 0x09DF7A30; // table pointer
constexpr uintptr_t kScriptMutex         = 0x0AAD44E0; // script weather lock
constexpr uintptr_t kAtmosPresetMgrPtr   = 0x0856E340; // ptr -> +4 = active preset count
constexpr uintptr_t kOnMissionFlag       = 0x09E40E38; // u8 active mission flag
constexpr uintptr_t kClockPausedFlag     = 0x07F028B3; // u8 clock pause flag
constexpr uintptr_t kClock               = 0x0AB5CDC0; // 32-byte DateTime
constexpr uintptr_t kFrameDt             = 0x0ABBEF4C; // f32 frame delta seconds
constexpr uintptr_t kClockTimeScale      = 0x0AB49E78; // f32 clock time scale
constexpr uintptr_t kWeatherTimeScale    = 0x09E6FFDC; // f32 weather time scale

// Weather subsystem globals
constexpr uintptr_t kWeatherTypeCount    = 0x0AB45E80; // u32 weather type count
constexpr uintptr_t kWeatherTypesPtr     = 0x0AB45EB8; // ptr to 0x38-stride entries (+0 = u32 hash)
constexpr uintptr_t kDayOffset           = 0x0AB46140; // i32 schedule day offset
constexpr uintptr_t kTimeOffset          = 0x0AB46144; // f32 schedule time-of-day offset
constexpr uintptr_t kPrevTypeIdx         = 0x0AB46190; // i32
constexpr uintptr_t kNextTypeIdx         = 0x0AB46194; // i32
constexpr uintptr_t kInterp              = 0x0AB46198; // f32
constexpr uintptr_t kOverTypeIdx         = 0x0AB461B0; // i32 (-1 = none)
constexpr uintptr_t kOverDurMs           = 0x0AB461B4; // f32 total overtime ms
constexpr uintptr_t kOverRemMs           = 0x0AB461B8; // f32 remaining overtime ms
constexpr uintptr_t kOverInterp          = 0x0AB461BC; // f32 [0..1]
constexpr uintptr_t kReleaseDur          = 0x0AB461C0; // f32 seconds
constexpr uintptr_t kPersistAfterOver    = 0x0AB461C5; // u8 (1 = persist after overtime)
constexpr uintptr_t kReleasePending      = 0x0AB461C6; // u8 (1 = stage-2 release queued)
constexpr uintptr_t kHoldUntilEpochSec   = 0x0AB461C8; // i32 epoch sec since 1970 (0 = none)
constexpr uintptr_t kForceTypeIdx        = 0x0AB461CC; // i32 (-1 = none, persistent forced weather)
constexpr uintptr_t kFreezeWeather       = 0x0AB461D0; // u8 (1 = frozen)
constexpr uintptr_t kScriptTransPrev     = 0x0AB461E8; // i32 (-1 = none)
constexpr uintptr_t kScriptTransNext     = 0x0AB461EC; // i32 (-1 = none)
constexpr uintptr_t kRainAccum1          = 0x0AB46220; // f32
constexpr uintptr_t kRainAccum2          = 0x0AB4622C; // f32
constexpr uintptr_t kOverrideTypeIdx     = 0x0AB46418; // i32 (-1 = none)
constexpr uintptr_t kTransitionFrac      = 0x0AB4651C; // f32
constexpr uintptr_t kDayPatternsPtr      = 0x0AB46528; // DayPattern* (stride 80)
constexpr uintptr_t kDayPatternsCount    = 0x0AB46530; // u16
constexpr uintptr_t kWeatherSetsPtr      = 0x0AB46538; // SetEntry* (stride 24)
constexpr uintptr_t kWeatherSetCount     = 0x0AB46540; // u16
constexpr uintptr_t kActiveCycleIdx      = 0x0AB46548; // u32 (0..3)
constexpr uintptr_t kActiveSeasonIdx     = 0x0AB4654C; // u32 (0..1)
constexpr uintptr_t kActiveDayIdx        = 0x0AB46550; // u32 (0..numDays-1)

// Hooked functions
constexpr uintptr_t kFnSetWeatherType          = 0x03E950F0;
constexpr uintptr_t kFnSetWeatherOvertimeRel   = 0x03E92070; // native thunk (non-AVX prologue)
constexpr uintptr_t kFnClearWeatherPersist     = 0x03EB8510;
constexpr uintptr_t kFnResetWeatherOverrides   = 0x03E8FC40;
constexpr uintptr_t kFnFindWeatherInSeason     = 0x02370A60;
constexpr uintptr_t kFnHandoffToDynamic        = 0x02370C10;
constexpr uintptr_t kFnEvalOffsetHoursWrapper  = 0x02370E40;
constexpr uintptr_t kFnGetPrevDayPattern       = 0x02370F00;
constexpr uintptr_t kFnUpdateDynamic           = 0x02370F50;
constexpr uintptr_t kFnUpdateOvertime          = 0x02371B40;
constexpr uintptr_t kFnWeatherClockSave        = 0x02880CB0;
constexpr uintptr_t kFnWeatherClockLoad        = 0x02880D50;

// Direct-called functions
constexpr uintptr_t kFnLockMutex               = 0x00004B40;
constexpr uintptr_t kFnUnlockMutex             = 0x04D9DAB0;
constexpr uintptr_t kFnConditionIsActive       = 0x000FCE80;
constexpr uintptr_t kFnGetMsPerGameMin         = 0x003639B0;
constexpr uintptr_t kFnResolveWeatherHash      = 0x01CD5210;
constexpr uintptr_t kFnEvalDynamicAtDate       = 0x015812E0;
constexpr uintptr_t kFnSetWeatherCycleSeason   = 0x02370890;
constexpr uintptr_t kFnClearReleaseState       = 0x02370E20;
constexpr uintptr_t kFnClearForcedWeather      = 0x02370E70;
constexpr uintptr_t kFnStartOvertimeWeather    = 0x02370EB0;
constexpr uintptr_t kFnSetForcedWeatherImm     = 0x02371E60;
constexpr uintptr_t kFnFindSegmentEndTime      = 0x02371ED0;
constexpr uintptr_t kFnFindSegmentStartTime    = 0x02371F30;
constexpr uintptr_t kFnSetForcedWeatherOnly    = 0x02371FA0;
constexpr uintptr_t kFnGetTimeScaleForToD      = 0x04345340;
constexpr uintptr_t kFnFracDayToHMS            = 0x04EBB950;
constexpr uintptr_t kFnDiffSeconds             = 0x051ACF50;
constexpr uintptr_t kFnAddSeconds              = 0x051ACFB0;
constexpr uintptr_t kFnAddDays                 = 0x051AD0A0;
constexpr uintptr_t kFnEpochSeconds            = 0x05351DC0;
constexpr uintptr_t kFnDaysSinceYear           = 0x05351DF0;
} // namespace rva

// Opaque progression condition hashes -> minimum subseason rank (0..7), highest first.
struct StageRule {
    uint32_t condHash;
    uint32_t minRank;
};

static constexpr StageRule kStageRules[] = {
    { 0x98175B29u, 6 },
    { 0x47B03A5Cu, 4 },
    { 0x35C1167Eu, 3 },
    { 0x63F7F2EBu, 2 },
    { 0x01612DBBu, 1 },
};

static constexpr const char* kCycleNames[4] = { "Winter", "Spring", "Summer", "Autumn" };

// ---------------------------------------------------------------------------
// In-memory binary layouts (interoperability interfaces)
// ---------------------------------------------------------------------------
struct DateTime {
    int32_t weekday;
    int32_t day;    // 1..31
    int32_t month;  // 0..11
    int32_t year;   // >= 1970
    int32_t hour;   // 0..23
    int32_t minute; // 0..59
    int32_t second; // 0..59
    int32_t ms;     // 0..999
};
static_assert(sizeof(DateTime) == 32, "DateTime must be 32 bytes");

struct SeasonDayState {
    uint32_t cycleIdx;
    uint32_t seasonIdx;
    uint32_t dayIdx;
};

struct WeatherEvalOut {
    uint32_t prevType;
    uint32_t nextType;
    float    interp;
};

struct CycleEntry {
    uint32_t  hash;
    int32_t   dayOfYear;
    uint32_t* days;
    uint16_t  count;
    uint16_t  capacity;
    uint8_t   pad[16];
};
static_assert(sizeof(CycleEntry) == 40, "CycleEntry must be 40 bytes");

struct SetEntry {
    uint32_t    hash;
    uint32_t    pad0;
    CycleEntry* cycles;
    uint16_t    count;
    uint16_t    capacity;
    uint32_t    pad1;
};
static_assert(sizeof(SetEntry) == 24, "SetEntry must be 24 bytes");

struct DayPattern {
    uint8_t   header[16];
    uint32_t* arrA;
    uint16_t  countA;
    uint16_t  capA;
    uint32_t  padA;
    uint32_t* arrB;
    uint16_t  countB;
    uint16_t  capB;
    uint32_t  padB;
    float*    cumTimes;
    uint16_t  countT;
    uint16_t  capT;
    uint32_t  padT;
    uint8_t   tail[16];
};
static_assert(sizeof(DayPattern) == 80, "DayPattern must be 80 bytes");

// Function pointer types
using FnSetWeatherType         = void     (__fastcall*)(uint32_t hash, uint8_t bImm, uint8_t bPersist, uint8_t bOvertime, float fDur, uint8_t arg6, uint8_t bClearRain);
using FnSetWeatherOvertimeRel  = int64_t  (__fastcall*)(void* ctx);
using FnClearWeatherPersist    = void     (__fastcall*)();
using FnResetWeatherOverrides  = int64_t  (__fastcall*)(void* ctx);
using FnFindWeatherInSeason    = uint8_t  (__fastcall*)(int32_t typeIdx, int32_t* outDayOff, float* outTimeOff);
using FnHandoffToDynamic       = void     (__fastcall*)(int32_t typeIdx, uint8_t allowFallback);
using FnEvalOffsetHoursWrapper = void     (__fastcall*)(float hoursAhead, WeatherEvalOut* out);
using FnGetPrevDayPattern      = void*    (__fastcall*)(const SeasonDayState* state);
using FnUpdateDynamic          = void     (__fastcall*)();
using FnUpdateOvertime         = uint8_t  (__fastcall*)(uint8_t allowComplete);
using FnWeatherClockSave       = int64_t  (__fastcall*)(void* saveBuf);
using FnWeatherClockLoad       = uint64_t (__fastcall*)(void* saveBuf);

using FnLockMutex              = void     (__fastcall*)(void* mutex);
using FnUnlockMutex            = void     (__fastcall*)(void* mutex);
using FnConditionIsActive      = uint8_t  (__fastcall*)(uint32_t condHash);
using FnGetMsPerGameMin        = int32_t  (__fastcall*)();
using FnResolveWeatherHash     = uint32_t (__fastcall*)(uint32_t hash);
using FnEvalDynamicAtDate      = uint64_t (__fastcall*)(DateTime* dt, SeasonDayState* outState, WeatherEvalOut* outEval);
using FnSetWeatherCycleSeason  = void     (__fastcall*)(uint32_t cycleHash, uint32_t seasonHash);
using FnClearReleaseState      = uint64_t (__fastcall*)(uint8_t clearHold);
using FnClearForcedWeather     = uint64_t (__fastcall*)();
using FnStartOvertimeWeather   = void     (__fastcall*)(uint32_t typeIdx, float durSec, uint8_t bPersistAfter);
using FnSetForcedWeatherImm    = void     (__fastcall*)(uint32_t typeIdx, uint8_t flags);
using FnFindSegmentEndTime     = float    (__fastcall*)(const SeasonDayState* state, float fracDay);
using FnFindSegmentStartTime   = float    (__fastcall*)(const SeasonDayState* state, float fracDay);
using FnSetForcedWeatherOnly   = void     (__fastcall*)(uint32_t typeIdx);
using FnGetTimeScaleForToD     = float    (__fastcall*)(float fracDay);
using FnFracDayToHMS           = void     (__fastcall*)(float fracDay, uint32_t* h, uint32_t* m, uint32_t* s);
using FnAddSeconds             = uint64_t (__fastcall*)(DateTime* dt, int32_t seconds);
using FnDiffSeconds            = int32_t  (__fastcall*)(const DateTime* a, const DateTime* b);
using FnAddDays                = uint64_t (__fastcall*)(DateTime* dt, int32_t days);
using FnEpochSeconds           = int32_t  (__fastcall*)(const DateTime* dt, uint32_t epochYear);
using FnDaysSinceYear          = int32_t  (__fastcall*)(const DateTime* dt, uint32_t epochYear);

// ---------------------------------------------------------------------------
// Configuration & telemetry
// ---------------------------------------------------------------------------
struct Config {
    bool master_enable            = true;
    bool fix_overtime_bpersist    = true; // Fix 1
    bool fix_season_lookup        = true; // Fix 2a/2b/2c
    bool fix_overtime_release     = true; // Fix 3a/3b
    bool fix_forecast_offset      = true; // Fix 3c
    bool fix_day0_wrap            = true; // Fix 4
    bool fix_reset_stub           = true; // Fix 5
    bool fix_story_season_sync    = true; // Fix 6
    bool fix_freeroam_watchdog    = true; // Fix 7
    float post_mission_grace_sec  = 15.0f;
    float post_save_grace_sec     = 30.0f;
    float freeroam_timeout_sec    = 120.0f;
    bool verbose_log              = false;
};

struct Stats {
    std::atomic<uint32_t> bpersist_leaks_prevented{0};
    std::atomic<uint32_t> season_remaps{0};
    std::atomic<uint32_t> unmapped_handoffs_fixed{0};
    std::atomic<uint32_t> mid_overtime_clears{0};
    std::atomic<uint32_t> release_syncs{0};
    std::atomic<uint32_t> stale_holds_cleared{0};
    std::atomic<uint32_t> day0_wraps_fixed{0};
    std::atomic<uint32_t> stub_resets{0};
    std::atomic<uint32_t> season_syncs{0};
    std::atomic<uint32_t> watchdog_releases{0};
    std::atomic<uint32_t> manual_actions{0};
};

struct RuntimeSeasonMap {
    int16_t bToA[kMaxWeatherTypes];
    int16_t aToB[kMaxWeatherTypes][kMaxSubseasons];
    int32_t subseasonDoy[kMaxSubseasons];
};

struct LiveSnapshot {
    bool     valid = false;
    DateTime clock{};
    int32_t  dayOffset = 0;
    float    timeOffset = 0.0f;
    int32_t  prevType = -1;
    uint32_t prevHash = 0;
    int32_t  nextType = -1;
    uint32_t nextHash = 0;
    float    interp = 0.0f;
    int32_t  forceType = -1;
    uint32_t forceHash = 0;
    int32_t  overType = -1;
    uint32_t overHash = 0;
    float    overDurMs = 0.0f;
    float    overRemMs = 0.0f;
    float    overInterp = 0.0f;
    uint8_t  persistAfterOver = 0;
    uint8_t  releasePending = 0;
    float    releaseDur = 0.0f;
    int32_t  holdUntilEpoch = 0;
    int32_t  shiftedNowEpoch = 0;
    int32_t  overrideType = -1;
    uint32_t overrideHash = 0;
    uint8_t  frozen = 0;
    int32_t  scriptPrev = -1;
    int32_t  scriptNext = -1;
    uint32_t activeCycle = 0;
    uint32_t activeSeason = 0;
    uint32_t activeDay = 0;
    uint32_t numDaysInSeason = 0;
    int32_t  activeDoy = 0;
    int32_t  storyMinRank = -1;
    int32_t  storyMinDoy = 0;
    uint8_t  onMission = 0;
    uint32_t activePresets = 0;
    uint8_t  clockPaused = 0;
    float    weatherTimeScale = 1.0f;
    float    watchdogAccumSec = 0.0f;
    float    watchdogTargetSec = 0.0f;
    int      watchdogMode = 0;
};

struct EventEntry {
    uint64_t tickMs;
    char     text[140];
};

// ---------------------------------------------------------------------------
// Globals
// ---------------------------------------------------------------------------
HINSTANCE g_hinst = nullptr;
std::wstring g_ini_path;
std::wstring g_log_path;
std::mutex g_log_mutex;
std::mutex g_cfg_mutex;
Config g_cfg;
Stats g_stats;

std::atomic<uintptr_t> g_base{0};
std::atomic<int>       g_status{0}; // 0=waiting, 1=active, 2=mismatch, 3=hook error
std::atomic<int>       g_hooks_installed{0};
std::atomic<int>       g_hooks_total{12};
std::mutex             g_status_mutex;
std::string            g_status_detail = "Waiting for title image...";

std::atomic<bool>      g_stop_thread{false};
HANDLE                 g_init_thread = nullptr;

std::mutex   g_snap_mutex;
LiveSnapshot g_snap;

constexpr int kMaxEvents = 40;
std::mutex g_event_mutex;
EventEntry g_events[kMaxEvents]{};
int        g_event_head = 0;
int        g_event_count = 0;

std::atomic<bool> g_season_map_ready{false};
std::mutex        g_season_map_mutex;
RuntimeSeasonMap  g_season_map{};

std::atomic<bool>     g_pending_season_sync{true};
std::atomic<bool>     g_reset_watchdog{false};
std::atomic<bool>     g_verbose_log{false};
std::atomic<uint64_t> g_last_save_tick_ms{0};
std::atomic<bool>     g_req_release_lock{false};
std::atomic<bool>     g_req_sync_season{false};

int32_t  g_last_story_rank     = -2;
uint8_t  g_prev_on_mission     = 0;
uint32_t g_prev_active_presets = 0;
uint64_t g_mission_ended_ms    = 0;
int32_t  g_last_clock_sec_key  = -1;
uint64_t g_last_clock_adv_ms   = 0;
uint64_t g_last_tick_ms        = 0;
float    g_lock_accum_sec      = 0.0f;
int32_t  g_tracked_lock_type   = -2;
uint8_t  g_tracked_frozen      = 0;
uint64_t g_last_snap_ms        = 0;

FnSetWeatherType         orig_set_weather_type         = nullptr;
FnSetWeatherOvertimeRel  orig_set_weather_overtime_rel = nullptr;
FnClearWeatherPersist    orig_clear_weather_persist    = nullptr;
FnResetWeatherOverrides  orig_reset_weather_overrides  = nullptr;
FnFindWeatherInSeason    orig_find_weather_in_season   = nullptr;
FnHandoffToDynamic       orig_handoff_to_dynamic       = nullptr;
FnEvalOffsetHoursWrapper orig_eval_offset_hours        = nullptr;
FnGetPrevDayPattern      orig_get_prev_day_pattern     = nullptr;
FnUpdateDynamic          orig_update_dynamic           = nullptr;
FnUpdateOvertime         orig_update_overtime          = nullptr;
FnWeatherClockSave       orig_weather_clock_save       = nullptr;
FnWeatherClockLoad       orig_weather_clock_load       = nullptr;

template <typename T>
inline T* ptr_at(uintptr_t offset) {
    return reinterpret_cast<T*>(g_base.load(std::memory_order_acquire) + offset);
}
template <typename Fn>
inline Fn fn_at(uintptr_t offset) {
    return reinterpret_cast<Fn>(g_base.load(std::memory_order_acquire) + offset);
}

// ---------------------------------------------------------------------------
// Runtime label formatting (zero embedded title strings)
// ---------------------------------------------------------------------------
uint32_t runtime_weather_hash(int32_t idx) {
    if (idx < 0 || g_base.load(std::memory_order_acquire) == 0) return 0;
    uint32_t count = *ptr_at<uint32_t>(rva::kWeatherTypeCount);
    if (static_cast<uint32_t>(idx) >= count) return 0;
    const uint8_t* table = *ptr_at<const uint8_t*>(rva::kWeatherTypesPtr);
    if (!table) return 0;
    return *reinterpret_cast<const uint32_t*>(table + static_cast<size_t>(idx) * 0x38u);
}

void format_weather_id(int32_t idx, uint32_t hash, char* buf, size_t len) {
    if (idx < 0) {
        if (hash != 0) snprintf(buf, len, "Hash 0x%08X", hash);
        else snprintf(buf, len, "None [-1]");
        return;
    }
    if (hash == 0) hash = runtime_weather_hash(idx);
    if (hash != 0) snprintf(buf, len, "#%d (0x%08X)", idx, hash);
    else snprintf(buf, len, "#%d", idx);
}

void format_subseason(uint32_t ci, uint32_t si, int32_t doy, char* buf, size_t len) {
    const char* name = (ci < 4u) ? kCycleNames[ci] : "Cycle";
    if (doy > 0) snprintf(buf, len, "%s %u (DOY %d)", name, si, doy);
    else snprintf(buf, len, "%s %u", name, si);
}

// ---------------------------------------------------------------------------
// Logging & Event Ring
// ---------------------------------------------------------------------------
void init_paths(HINSTANCE hinst) {
    wchar_t buf[MAX_PATH]{};
    DWORD n = GetModuleFileNameW(hinst, buf, MAX_PATH);
    std::wstring dir(buf, n);
    size_t slash = dir.find_last_of(L"\\/");
    if (slash != std::wstring::npos) dir.resize(slash + 1);
    g_ini_path = dir + L"larp-weather-fix.ini";
    g_log_path = dir + L"larp-weather-fix.log";
}

void log_line(const char* fmt, ...) {
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    reshade::log::message(reshade::log::level::info, msg);

    std::lock_guard<std::mutex> lk(g_log_mutex);
    if (g_log_path.empty()) return;
    FILE* f = _wfopen(g_log_path.c_str(), L"a");
    if (!f) return;
    SYSTEMTIME st{};
    GetLocalTime(&st);
    fprintf(f, "[%02u:%02u:%02u.%03u] %s\n", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, msg);
    fclose(f);
}

void push_event(const char* fmt, ...) {
    char msg[140];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    {
        std::lock_guard<std::mutex> lk(g_event_mutex);
        EventEntry& e = g_events[g_event_head];
        e.tickMs = GetTickCount64();
        std::memcpy(e.text, msg, sizeof(e.text));
        e.text[sizeof(e.text) - 1] = '\0';
        g_event_head = (g_event_head + 1) % kMaxEvents;
        if (g_event_count < kMaxEvents) ++g_event_count;
    }

    if (g_verbose_log.load(std::memory_order_relaxed)) {
        log_line("[Event] %s", msg);
    }
}

void set_status(int code, const std::string& detail) {
    {
        std::lock_guard<std::mutex> lk(g_status_mutex);
        g_status_detail = detail;
    }
    g_status.store(code, std::memory_order_release);
}

// ---------------------------------------------------------------------------
// INI Persistence
// ---------------------------------------------------------------------------
static int read_ini_int(const wchar_t* key, int def_val) {
    return GetPrivateProfileIntW(L"WeatherFix", key, def_val, g_ini_path.c_str());
}
static float read_ini_float(const wchar_t* key, float def_val) {
    wchar_t buf[64]{};
    GetPrivateProfileStringW(L"WeatherFix", key, L"", buf, 64, g_ini_path.c_str());
    if (!buf[0]) return def_val;
    return static_cast<float>(_wtof(buf));
}
static void write_ini_int(const wchar_t* key, int v) {
    wchar_t buf[32];
    swprintf_s(buf, L"%d", v);
    WritePrivateProfileStringW(L"WeatherFix", key, buf, g_ini_path.c_str());
}
static void write_ini_float(const wchar_t* key, float v) {
    wchar_t buf[32];
    swprintf_s(buf, L"%.1f", static_cast<double>(v));
    WritePrivateProfileStringW(L"WeatherFix", key, buf, g_ini_path.c_str());
}

void load_config() {
    std::lock_guard<std::mutex> lk(g_cfg_mutex);
    g_cfg.master_enable          = read_ini_int(L"MasterEnable", 1) != 0;
    g_cfg.fix_overtime_bpersist  = read_ini_int(L"FixOvertimeBPersist", 1) != 0;
    g_cfg.fix_season_lookup      = read_ini_int(L"FixSeasonLookup", 1) != 0;
    g_cfg.fix_overtime_release   = read_ini_int(L"FixOvertimeRelease", 1) != 0;
    g_cfg.fix_forecast_offset    = read_ini_int(L"FixForecastOffset", 1) != 0;
    g_cfg.fix_day0_wrap          = read_ini_int(L"FixDay0Wrap", 1) != 0;
    g_cfg.fix_reset_stub         = read_ini_int(L"FixResetStub", 1) != 0;
    g_cfg.fix_story_season_sync  = read_ini_int(L"FixStorySeasonSync", 1) != 0;
    g_cfg.fix_freeroam_watchdog  = read_ini_int(L"FixFreeroamWatchdog", 1) != 0;
    g_cfg.post_mission_grace_sec = std::clamp(read_ini_float(L"PostMissionGraceSec", 15.0f), 3.0f, 300.0f);
    g_cfg.post_save_grace_sec    = std::clamp(read_ini_float(L"PostSaveGraceSec", 30.0f), 5.0f, 300.0f);
    g_cfg.freeroam_timeout_sec   = std::clamp(read_ini_float(L"FreeroamTimeoutSec", 120.0f), 15.0f, 3600.0f);
    g_cfg.verbose_log            = read_ini_int(L"VerboseLog", 0) != 0;
    g_verbose_log.store(g_cfg.verbose_log, std::memory_order_relaxed);
}

void save_config(const Config& c) {
    write_ini_int(L"MasterEnable", c.master_enable ? 1 : 0);
    write_ini_int(L"FixOvertimeBPersist", c.fix_overtime_bpersist ? 1 : 0);
    write_ini_int(L"FixSeasonLookup", c.fix_season_lookup ? 1 : 0);
    write_ini_int(L"FixOvertimeRelease", c.fix_overtime_release ? 1 : 0);
    write_ini_int(L"FixForecastOffset", c.fix_forecast_offset ? 1 : 0);
    write_ini_int(L"FixDay0Wrap", c.fix_day0_wrap ? 1 : 0);
    write_ini_int(L"FixResetStub", c.fix_reset_stub ? 1 : 0);
    write_ini_int(L"FixStorySeasonSync", c.fix_story_season_sync ? 1 : 0);
    write_ini_int(L"FixFreeroamWatchdog", c.fix_freeroam_watchdog ? 1 : 0);
    write_ini_float(L"PostMissionGraceSec", c.post_mission_grace_sec);
    write_ini_float(L"PostSaveGraceSec", c.post_save_grace_sec);
    write_ini_float(L"FreeroamTimeoutSec", c.freeroam_timeout_sec);
    write_ini_int(L"VerboseLog", c.verbose_log ? 1 : 0);
}

Config copy_config() {
    std::lock_guard<std::mutex> lk(g_cfg_mutex);
    return g_cfg;
}

// ---------------------------------------------------------------------------
// Clock & in-memory schedule helpers
// ---------------------------------------------------------------------------
inline float time_of_day_fraction(const DateTime& dt) {
    float h = static_cast<float>(dt.hour)
            + static_cast<float>(dt.minute) / 60.0f
            + static_cast<float>(dt.second) / 3600.0f
            + static_cast<float>(dt.ms)     / 3600000.0f;
    return h / 24.0f;
}

inline bool clock_is_valid(const DateTime& c) {
    return c.year >= 1970 && c.year < 2600 &&
           c.month >= 0 && c.month < 12 &&
           c.day >= 1 && c.day <= 31 &&
           c.hour >= 0 && c.hour < 24 &&
           c.minute >= 0 && c.minute < 60 &&
           c.second >= 0 && c.second < 60;
}

inline bool weather_tables_ready() {
    uint16_t setCount = *ptr_at<uint16_t>(rva::kWeatherSetCount);
    uint16_t patCount = *ptr_at<uint16_t>(rva::kDayPatternsCount);
    SetEntry* sets    = *ptr_at<SetEntry*>(rva::kWeatherSetsPtr);
    DayPattern* pats  = *ptr_at<DayPattern*>(rva::kDayPatternsPtr);
    if (setCount < 4 || patCount == 0 || !sets || !pats) return false;
    uint32_t ci = *ptr_at<uint32_t>(rva::kActiveCycleIdx);
    uint32_t si = *ptr_at<uint32_t>(rva::kActiveSeasonIdx);
    if (ci >= setCount) return false;
    if (!sets[ci].cycles || si >= sets[ci].count) return false;
    if (!sets[ci].cycles[si].days || sets[ci].cycles[si].count == 0) return false;
    return true;
}

inline uint32_t get_active_preset_count() {
    uintptr_t mgr = *ptr_at<uintptr_t>(rva::kAtmosPresetMgrPtr);
    if (!mgr) return 0;
    return *reinterpret_cast<const uint32_t*>(mgr + 4);
}

// Build generic <-> seasonal weather equivalence map once from loaded RAM tables.
void ensure_runtime_season_map() {
    if (g_season_map_ready.load(std::memory_order_acquire)) return;
    if (!weather_tables_ready()) return;

    std::lock_guard<std::mutex> lk(g_season_map_mutex);
    if (g_season_map_ready.load(std::memory_order_relaxed)) return;

    for (int i = 0; i < kMaxWeatherTypes; ++i) {
        g_season_map.bToA[i] = -1;
        for (int r = 0; r < kMaxSubseasons; ++r) {
            g_season_map.aToB[i][r] = -1;
        }
    }
    for (int r = 0; r < kMaxSubseasons; ++r) {
        g_season_map.subseasonDoy[r] = 0;
    }

    uint16_t setCount     = std::min<uint16_t>(*ptr_at<uint16_t>(rva::kWeatherSetCount), 4);
    uint16_t patCount     = *ptr_at<uint16_t>(rva::kDayPatternsCount);
    const SetEntry* sets  = *ptr_at<SetEntry*>(rva::kWeatherSetsPtr);
    const DayPattern* pats= *ptr_at<DayPattern*>(rva::kDayPatternsPtr);
    if (!sets || !pats || patCount == 0) return;

    for (uint16_t ci = 0; ci < setCount; ++ci) {
        if (!sets[ci].cycles) continue;
        uint16_t subCount = std::min<uint16_t>(sets[ci].count, 2);
        for (uint16_t si = 0; si < subCount; ++si) {
            int rank = static_cast<int>(ci * 2u + si);
            if (rank >= kMaxSubseasons) continue;
            const CycleEntry& cyc = sets[ci].cycles[si];
            g_season_map.subseasonDoy[rank] = cyc.dayOfYear;
            if (!cyc.days) continue;
            for (uint16_t d = 0; d < cyc.count; ++d) {
                uint32_t patIdx = cyc.days[d];
                if (patIdx >= patCount) continue;
                const DayPattern& pat = pats[patIdx];
                if (!pat.arrA || !pat.arrB) continue;
                uint16_t n = std::min(pat.countA, pat.countB);
                for (uint16_t j = 0; j < n; ++j) {
                    uint32_t a = pat.arrA[j];
                    uint32_t b = pat.arrB[j];
                    if (a < static_cast<uint32_t>(kMaxWeatherTypes) &&
                        b < static_cast<uint32_t>(kMaxWeatherTypes))
                    {
                        if (g_season_map.bToA[b] < 0) {
                            g_season_map.bToA[b] = static_cast<int16_t>(a);
                        }
                        if (g_season_map.aToB[a][rank] < 0) {
                            g_season_map.aToB[a][rank] = static_cast<int16_t>(b);
                        }
                    }
                }
            }
        }
    }
    g_season_map_ready.store(true, std::memory_order_release);
}

inline int32_t get_subseason_doy(uint32_t ci, uint32_t si) {
    uint32_t rank = ci * 2u + si;
    if (rank < static_cast<uint32_t>(kMaxSubseasons) &&
        g_season_map_ready.load(std::memory_order_acquire))
    {
        return g_season_map.subseasonDoy[rank];
    }
    if (!weather_tables_ready()) return 0;
    const SetEntry* sets = *ptr_at<SetEntry*>(rva::kWeatherSetsPtr);
    uint16_t setCount = *ptr_at<uint16_t>(rva::kWeatherSetCount);
    if (ci < setCount && sets[ci].cycles && si < sets[ci].count) {
        return sets[ci].cycles[si].dayOfYear;
    }
    return 0;
}

inline int32_t query_story_min_rank() {
    uint32_t slots = *ptr_at<uint32_t>(rva::kStoryCondSlots);
    uintptr_t tbl  = *ptr_at<uintptr_t>(rva::kStoryCondTablePtr);
    if (slots == 0 || tbl == 0) return 0;
    auto condIsActive = fn_at<FnConditionIsActive>(rva::kFnConditionIsActive);
    for (const auto& rule : kStageRules) {
        if (condIsActive(rule.condHash) != 0) {
            return static_cast<int32_t>(rule.minRank);
        }
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Hook Implementations
// ---------------------------------------------------------------------------

// Fix 1: Honor bPersist on overtime SET_WEATHER_TYPE transitions
void __fastcall hook_set_weather_type(
    uint32_t hash, uint8_t bImm, uint8_t bPersist, uint8_t bOvertime,
    float fDur, uint8_t arg6, uint8_t bClearRain)
{
    Config cfg = copy_config();
    uint32_t resolved = fn_at<FnResolveWeatherHash>(rva::kFnResolveWeatherHash)(hash);
    uint32_t typeCount = *ptr_at<uint32_t>(rva::kWeatherTypeCount);

    char wLbl[32];
    format_weather_id(resolved < typeCount ? static_cast<int32_t>(resolved) : -1, hash, wLbl, sizeof(wLbl));
    push_event("SET_WEATHER_TYPE(%s, imm=%u, pers=%u, ovt=%u, dur=%.1f)",
               wLbl, bImm, bPersist, bOvertime, static_cast<double>(fDur));

    if (!cfg.master_enable || !cfg.fix_overtime_bpersist) {
        orig_set_weather_type(hash, bImm, bPersist, bOvertime, fDur, arg6, bClearRain);
        return;
    }

    fn_at<FnClearReleaseState>(rva::kFnClearReleaseState)(1);
    if (resolved < typeCount) {
        if (bOvertime != 0 && fDur != 0.0f) {
            if (bPersist == 0) {
                g_stats.bpersist_leaks_prevented.fetch_add(1, std::memory_order_relaxed);
                push_event("[Fix1] Prevented overtime persist leak for %s (dur=%.1fs)",
                           wLbl, static_cast<double>(fDur));
            }
            fn_at<FnStartOvertimeWeather>(rva::kFnStartOvertimeWeather)(resolved, fDur, static_cast<uint8_t>(bPersist ? 1u : 0u));
        } else {
            if (bImm != 0) {
                if (bPersist != 0) {
                    fn_at<FnSetForcedWeatherImm>(rva::kFnSetForcedWeatherImm)(resolved, arg6);
                } else {
                    fn_at<FnHandoffToDynamic>(rva::kFnHandoffToDynamic)(static_cast<int32_t>(resolved), 0);
                }
            } else if (bPersist != 0) {
                fn_at<FnSetForcedWeatherOnly>(rva::kFnSetForcedWeatherOnly)(resolved);
            }
        }
        if (bClearRain != 0) {
            *ptr_at<uint32_t>(rva::kRainAccum2) = 0;
            *ptr_at<uint32_t>(rva::kRainAccum1) = 0;
        }
    }
}

// Observer: SET_WEATHER_OVERTIME_RELEASE native thunk
int64_t __fastcall hook_set_weather_overtime_rel(void* ctx) {
    if (ctx) {
        int32_t argCount = *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(ctx) + 16);
        if (argCount >= 0) {
            const uint8_t* args = *reinterpret_cast<const uint8_t* const*>(ctx);
            if (args) {
                uint32_t hash = *reinterpret_cast<const uint32_t*>(args + 0);
                float fDur1   = *reinterpret_cast<const float*>(args + 8);
                float fRelDur = *reinterpret_cast<const float*>(args + 16);
                uint32_t resolved  = fn_at<FnResolveWeatherHash>(rva::kFnResolveWeatherHash)(hash);
                uint32_t typeCount = *ptr_at<uint32_t>(rva::kWeatherTypeCount);
                char wLbl[32];
                format_weather_id(resolved < typeCount ? static_cast<int32_t>(resolved) : -1, hash, wLbl, sizeof(wLbl));
                push_event("SET_WEATHER_OVERTIME_RELEASE(%s, d1=%.1f, rel=%.1f)",
                           wLbl, static_cast<double>(fDur1), static_cast<double>(fRelDur));
            }
        }
    }
    return orig_set_weather_overtime_rel(ctx);
}

// Direct scan of generic array A (+0x10) inside active subseason
bool find_in_season_array_a(int32_t typeIdx, int32_t* outDayOff, float* outTimeOff) {
    if (typeIdx < 0 || !outDayOff || !outTimeOff || !weather_tables_ready()) return false;
    uint32_t ci = *ptr_at<uint32_t>(rva::kActiveCycleIdx);
    uint32_t si = *ptr_at<uint32_t>(rva::kActiveSeasonIdx);
    const SetEntry* sets   = *ptr_at<SetEntry*>(rva::kWeatherSetsPtr);
    const CycleEntry& cyc  = sets[ci].cycles[si];
    const DayPattern* pats = *ptr_at<DayPattern*>(rva::kDayPatternsPtr);
    uint16_t patCount      = *ptr_at<uint16_t>(rva::kDayPatternsCount);
    uint32_t numDays       = cyc.count;
    if (numDays == 0) return false;

    const DateTime& clk = *ptr_at<DateTime>(rva::kClock);
    if (!clock_is_valid(clk)) return false;
    int32_t rawDays = fn_at<FnDaysSinceYear>(rva::kFnDaysSinceYear)(&clk, 1970);
    if (rawDays < 0) rawDays = 0;
    uint32_t baseIdx = static_cast<uint32_t>(rawDays) % numDays;
    float curFrac = time_of_day_fraction(clk);

    for (uint32_t d = 0; d < numDays; ++d) {
        uint32_t idx = (baseIdx + d) % numDays;
        uint32_t patIdx = cyc.days[idx];
        if (patIdx >= patCount) continue;
        const DayPattern& pat = pats[patIdx];
        if (!pat.arrA || !pat.cumTimes || pat.countA == 0 || pat.countT < pat.countA) continue;
        bool found = false;
        float bestTime = 0.0f;
        float bestDist = 2.0f;
        for (uint16_t j = 0; j < pat.countA; ++j) {
            if (static_cast<int32_t>(pat.arrA[j]) == typeIdx) {
                float t = pat.cumTimes[j];
                float dist = std::fabs(t - curFrac);
                if (dist < bestDist) {
                    bestDist = dist;
                    bestTime = t;
                    found = true;
                }
            }
        }
        if (found) {
            float diff = bestTime - curFrac;
            if (std::fabs(diff) < 0.01f) diff = 0.0f;
            *outDayOff  = static_cast<int32_t>(d);
            *outTimeOff = diff;
            return true;
        }
    }
    return false;
}

// Fix 2a: Runtime seasonal lookup + non-negative dayOffset normalization
uint8_t __fastcall hook_find_weather_in_season(int32_t typeIdx, int32_t* outDayOff, float* outTimeOff) {
    Config cfg = copy_config();
    uint8_t ok = orig_find_weather_in_season(typeIdx, outDayOff, outTimeOff);
    if (!cfg.master_enable || !cfg.fix_season_lookup) return ok;

    if (!ok && weather_tables_ready()) {
        uint32_t ci = *ptr_at<uint32_t>(rva::kActiveCycleIdx);
        uint32_t si = *ptr_at<uint32_t>(rva::kActiveSeasonIdx);
        uint32_t rank = ci * 2u + si;

        if (find_in_season_array_a(typeIdx, outDayOff, outTimeOff)) {
            ok = 1;
            g_stats.season_remaps.fetch_add(1, std::memory_order_relaxed);
            push_event("[Fix2a] Matched #%d via generic A[] (cycle=%u, sub=%u)", typeIdx, ci, si);
        }

        if (!ok && typeIdx >= 0 && typeIdx < kMaxWeatherTypes && rank < static_cast<uint32_t>(kMaxSubseasons)) {
            ensure_runtime_season_map();
            if (g_season_map_ready.load(std::memory_order_acquire)) {
                int32_t candidate = g_season_map.aToB[typeIdx][rank];
                if (candidate < 0) {
                    int16_t canon = g_season_map.bToA[typeIdx];
                    if (canon >= 0 && canon < kMaxWeatherTypes) {
                        candidate = g_season_map.aToB[canon][rank];
                        if (candidate < 0 && find_in_season_array_a(canon, outDayOff, outTimeOff)) {
                            ok = 1;
                            g_stats.season_remaps.fetch_add(1, std::memory_order_relaxed);
                            push_event("[Fix2a] Remapped #%d via canon #%d in A[]", typeIdx, static_cast<int>(canon));
                        }
                    }
                }
                if (!ok && candidate >= 0 && candidate != typeIdx) {
                    ok = orig_find_weather_in_season(candidate, outDayOff, outTimeOff);
                    if (ok) {
                        g_stats.season_remaps.fetch_add(1, std::memory_order_relaxed);
                        push_event("[Fix2a] Remapped #%d -> #%d (cycle=%u, sub=%u)", typeIdx, candidate, ci, si);
                    }
                }
            }
        }
    }

    if (ok && outDayOff && outTimeOff && weather_tables_ready()) {
        uint32_t ci = *ptr_at<uint32_t>(rva::kActiveCycleIdx);
        uint32_t si = *ptr_at<uint32_t>(rva::kActiveSeasonIdx);
        const SetEntry* sets = *ptr_at<SetEntry*>(rva::kWeatherSetsPtr);
        int32_t numDays = static_cast<int32_t>(sets[ci].cycles[si].count);
        if (numDays > 0) {
            while (*outDayOff < 0) {
                *outDayOff += numDays;
            }
            const DateTime& clk = *ptr_at<DateTime>(rva::kClock);
            int32_t rawDays = fn_at<FnDaysSinceYear>(rva::kFnDaysSinceYear)(&clk, 1970);
            if (rawDays + *outDayOff <= 0 && *outTimeOff < 0.0f) {
                *outDayOff += numDays;
            }
        }
    }
    return ok;
}

// Fix 2b: Never leave forced weather stuck when allowFallback == 0 fails lookup
void __fastcall hook_handoff_to_dynamic(int32_t typeIdx, uint8_t allowFallback) {
    Config cfg = copy_config();
    orig_handoff_to_dynamic(typeIdx, allowFallback);

    if (!cfg.master_enable || !cfg.fix_season_lookup) return;

    int32_t* pForce = ptr_at<int32_t>(rva::kForceTypeIdx);
    int32_t* pOver  = ptr_at<int32_t>(rva::kOverTypeIdx);
    if (allowFallback == 0 && *pForce >= 0 && *pOver == -1) {
        g_stats.unmapped_handoffs_fixed.fetch_add(1, std::memory_order_relaxed);
        push_event("[Fix2b] Unmapped handoff #%d -> smooth dynamic fallback", typeIdx);
        orig_handoff_to_dynamic(typeIdx, 1);
        if (*pForce >= 0 && *pOver == -1) {
            fn_at<FnClearForcedWeather>(rva::kFnClearForcedWeather)();
        }
    }
}

// Fix 2c: Clear mid-overtime persist flag on CLEAR_WEATHER_TYPE_PERSIST
void __fastcall hook_clear_weather_persist() {
    Config cfg = copy_config();
    int32_t forceIdx = *ptr_at<int32_t>(rva::kForceTypeIdx);
    int32_t overIdx  = *ptr_at<int32_t>(rva::kOverTypeIdx);
    uint8_t* pPersAfter = ptr_at<uint8_t>(rva::kPersistAfterOver);

    push_event("CLEAR_WEATHER_TYPE_PERSIST(force=#%d, over=#%d, persAfter=%u)",
               forceIdx, overIdx, *pPersAfter);

    if (cfg.master_enable && cfg.fix_season_lookup) {
        if (forceIdx < 0 && overIdx != -1 && *pPersAfter == 1) {
            *pPersAfter = 0;
            g_stats.mid_overtime_clears.fetch_add(1, std::memory_order_relaxed);
            push_event("[Fix2c] Cleared mid-overtime persist flag for #%d", overIdx);
        }
    }
    orig_clear_weather_persist();
}

// Fix 5: Implement _RESET_WEATHER_OVERRIDES cleanup stub
int64_t __fastcall hook_reset_weather_overrides(void* ctx) {
    int64_t ret = orig_reset_weather_overrides(ctx);
    Config cfg = copy_config();
    if (!cfg.master_enable || !cfg.fix_reset_stub || !ctx) return ret;

    int32_t argCount = *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(ctx) + 16);
    if (argCount < 0) return ret;

    void* mtx = ptr_at<void>(rva::kScriptMutex);
    fn_at<FnLockMutex>(rva::kFnLockMutex)(mtx);

    int32_t* pForce     = ptr_at<int32_t>(rva::kForceTypeIdx);
    int32_t* pOver      = ptr_at<int32_t>(rva::kOverTypeIdx);
    uint8_t* pFreeze    = ptr_at<uint8_t>(rva::kFreezeWeather);
    uint8_t* pPersAfter = ptr_at<uint8_t>(rva::kPersistAfterOver);

    bool didWork = (*pForce >= 0) || (*pFreeze != 0) || (*pOver != -1 && *pPersAfter == 1);
    if (didWork) {
        *pFreeze = 0;
        if (*pOver != -1 && *pPersAfter == 1) {
            *pPersAfter = 0;
        }
        hook_clear_weather_persist();
        if (*pForce >= 0 && *pOver == -1) {
            fn_at<FnClearForcedWeather>(rva::kFnClearForcedWeather)();
        }
        g_stats.stub_resets.fetch_add(1, std::memory_order_relaxed);
        push_event("[Fix5] _RESET_WEATHER_OVERRIDES cleared residual lock/freeze");
    }

    fn_at<FnUnlockMutex>(rva::kFnUnlockMutex)(mtx);
    return ret;
}

// Fix 4: Fix unsigned (dayIdx - 1) % numDays wraparound on day 0
void* __fastcall hook_get_prev_day_pattern(const SeasonDayState* state) {
    Config cfg = copy_config();
    if (!cfg.master_enable || !cfg.fix_day0_wrap || !state || !weather_tables_ready()) {
        return orig_get_prev_day_pattern(state);
    }
    const SetEntry* sets = *ptr_at<SetEntry*>(rva::kWeatherSetsPtr);
    uint16_t setCount    = *ptr_at<uint16_t>(rva::kWeatherSetCount);
    if (state->cycleIdx >= setCount) return orig_get_prev_day_pattern(state);
    const SetEntry& set = sets[state->cycleIdx];
    if (!set.cycles || state->seasonIdx >= set.count) return orig_get_prev_day_pattern(state);
    const CycleEntry& cyc = set.cycles[state->seasonIdx];
    uint32_t numDays = cyc.count;
    if (!cyc.days || numDays == 0) return orig_get_prev_day_pattern(state);

    if (state->dayIdx == 0) {
        g_stats.day0_wraps_fixed.fetch_add(1, std::memory_order_relaxed);
    }
    uint32_t prevIdx  = (state->dayIdx + numDays - 1u) % numDays;
    uint32_t patIdx   = cyc.days[prevIdx];
    uint16_t patCount = *ptr_at<uint16_t>(rva::kDayPatternsCount);
    if (patIdx >= patCount) return orig_get_prev_day_pattern(state);
    uint8_t* patBase  = *ptr_at<uint8_t*>(rva::kDayPatternsPtr);
    return patBase + sizeof(DayPattern) * patIdx;
}

// Fix 3c: Align forecast/check queries with timeOffset
void __fastcall hook_eval_offset_hours(float hoursAhead, WeatherEvalOut* out) {
    Config cfg = copy_config();
    if (cfg.master_enable && cfg.fix_forecast_offset) {
        float timeOffHours = (*ptr_at<float>(rva::kTimeOffset)) * 24.0f;
        orig_eval_offset_hours(hoursAhead + timeOffHours, out);
        return;
    }
    orig_eval_offset_hours(hoursAhead, out);
}

// Fix 3a: Align Stage-2 overtime release & holdUntil to shifted clock domain
uint8_t __fastcall hook_update_overtime(uint8_t allowComplete) {
    Config cfg = copy_config();
    if (!cfg.master_enable || !cfg.fix_overtime_release) {
        return orig_update_overtime(allowComplete);
    }

    int32_t overBefore = *ptr_at<int32_t>(rva::kOverTypeIdx);
    if (overBefore == -1) return 0;

    float* pDurMs = ptr_at<float>(rva::kOverDurMs);
    float* pRemMs = ptr_at<float>(rva::kOverRemMs);
    if (!(*pDurMs > 0.0f)) {
        *pDurMs = 1.0f;
        *pRemMs = 0.0f;
    }

    uint8_t* pReleasePending = ptr_at<uint8_t>(rva::kReleasePending);
    uint8_t  persBefore      = *ptr_at<uint8_t>(rva::kPersistAfterOver);
    uint8_t  relPendBefore   = *pReleasePending;
    if (allowComplete == 0 || relPendBefore != 1) {
        uint8_t done = orig_update_overtime(allowComplete);
        if (done && allowComplete != 0 && relPendBefore == 0 && persBefore == 0 &&
            cfg.fix_season_lookup &&
            *ptr_at<int32_t>(rva::kForceTypeIdx) >= 0 &&
            *ptr_at<int32_t>(rva::kOverTypeIdx) == -1)
        {
            g_stats.unmapped_handoffs_fixed.fetch_add(1, std::memory_order_relaxed);
            push_event("[Fix2b] Unmapped overtime handoff #%d -> smooth dynamic fallback", overBefore);
            orig_handoff_to_dynamic(overBefore, 1);
            if (*ptr_at<int32_t>(rva::kForceTypeIdx) >= 0 && *ptr_at<int32_t>(rva::kOverTypeIdx) == -1) {
                fn_at<FnClearForcedWeather>(rva::kFnClearForcedWeather)();
            }
        }
        return done;
    }

    float dt = *ptr_at<float>(rva::kFrameDt);
    float nextRem = *pRemMs - 1000.0f * dt;
    if ((1.0f - std::min(1.0f, nextRem / *pDurMs)) < 1.0f) {
        return orig_update_overtime(allowComplete);
    }

    float relDur = *ptr_at<float>(rva::kReleaseDur);
    *pReleasePending = 0;
    uint8_t done = orig_update_overtime(allowComplete);
    if (!done) {
        *pReleasePending = 1;
        return 0;
    }

    const DateTime curClock = *ptr_at<DateTime>(rva::kClock);
    if (!clock_is_valid(curClock)) return 1;

    int32_t msPerMin = fn_at<FnGetMsPerGameMin>(rva::kFnGetMsPerGameMin)();
    if (msPerMin <= 0) msPerMin = 5000;
    float baseGameSec = (relDur * 60000.0f) / static_cast<float>(msPerMin);
    float curScale    = *ptr_at<float>(rva::kClockTimeScale);
    if (curScale <= 0.0f) curScale = 1.0f;

    int32_t dayOff     = *ptr_at<int32_t>(rva::kDayOffset);
    float   timeOff    = *ptr_at<float>(rva::kTimeOffset);
    int32_t timeOffSec = static_cast<int32_t>(timeOff * 86400.0f);

    auto addSec  = fn_at<FnAddSeconds>(rva::kFnAddSeconds);
    auto addDays = fn_at<FnAddDays>(rva::kFnAddDays);

    DateTime probe = curClock;
    addSec(&probe, static_cast<int32_t>(curScale * baseGameSec));
    float futureScale = fn_at<FnGetTimeScaleForToD>(rva::kFnGetTimeScaleForToD)(time_of_day_fraction(probe));
    if (futureScale > curScale) {
        probe = curClock;
        addSec(&probe, static_cast<int32_t>(futureScale * baseGameSec));
    }

    addSec(&probe, timeOffSec);
    DateTime probeCopy = probe;
    SeasonDayState sdState{};
    WeatherEvalOut evalOut{};
    fn_at<FnEvalDynamicAtDate>(rva::kFnEvalDynamicAtDate)(&probeCopy, &sdState, &evalOut);

    fn_at<FnStartOvertimeWeather>(rva::kFnStartOvertimeWeather)(evalOut.nextType, relDur, 0);
    *pReleasePending = 0;
    *ptr_at<int32_t>(rva::kHoldUntilEpochSec) = 0;

    if (evalOut.interp < 1.0f) {
        float shiftedFrac = time_of_day_fraction(probeCopy);
        float segEnd   = fn_at<FnFindSegmentEndTime>(rva::kFnFindSegmentEndTime)(&sdState, shiftedFrac);
        float segStart = fn_at<FnFindSegmentStartTime>(rva::kFnFindSegmentStartTime)(&sdState, shiftedFrac);
        float transFrac = *ptr_at<float>(rva::kTransitionFrac);
        float holdFrac  = std::clamp(segStart + transFrac * (segEnd - segStart), 0.0f, 0.9999f);

        uint32_t h = 0, m = 0, s = 0;
        fn_at<FnFracDayToHMS>(rva::kFnFracDayToHMS)(holdFrac, &h, &m, &s);

        DateTime shiftedNow = curClock;
        addDays(&shiftedNow, dayOff);
        addSec(&shiftedNow, timeOffSec);

        DateTime holdDate = shiftedNow;
        holdDate.hour   = static_cast<int32_t>(std::min(h, 23u));
        holdDate.minute = static_cast<int32_t>(std::min(m, 59u));
        holdDate.second = static_cast<int32_t>(std::min(s, 59u));
        holdDate.ms     = 0;

        if (fn_at<FnDiffSeconds>(rva::kFnDiffSeconds)(&shiftedNow, &holdDate) < 0) {
            addDays(&holdDate, 1);
        }
        *ptr_at<int32_t>(rva::kHoldUntilEpochSec) = fn_at<FnEpochSeconds>(rva::kFnEpochSeconds)(&holdDate, 1970);
    }

    g_stats.release_syncs.fetch_add(1, std::memory_order_relaxed);
    push_event("[Fix3a] Stage-2 release -> #%u (rel=%.0fs, hold=%d)",
               evalOut.nextType, static_cast<double>(relDur),
               *ptr_at<int32_t>(rva::kHoldUntilEpochSec));
    return 1;
}

int64_t __fastcall hook_weather_clock_save(void* saveBuf) {
    int64_t ret = orig_weather_clock_save(saveBuf);
    g_last_save_tick_ms.store(GetTickCount64(), std::memory_order_release);
    push_event("Save written (cycle=%u, sub=%u, force=#%d)",
               *ptr_at<uint32_t>(rva::kActiveCycleIdx),
               *ptr_at<uint32_t>(rva::kActiveSeasonIdx),
               *ptr_at<int32_t>(rva::kForceTypeIdx));
    return ret;
}

uint64_t __fastcall hook_weather_clock_load(void* saveBuf) {
    uint64_t ret = orig_weather_clock_load(saveBuf);
    g_pending_season_sync.store(true, std::memory_order_release);
    g_reset_watchdog.store(true, std::memory_order_release);
    uint32_t ci = *ptr_at<uint32_t>(rva::kActiveCycleIdx);
    uint32_t si = *ptr_at<uint32_t>(rva::kActiveSeasonIdx);
    char sLbl[32];
    format_subseason(ci, si, get_subseason_doy(ci, si), sLbl, sizeof(sLbl));
    push_event("Save loaded (%s, dayOff=%d, timeOff=%.2fh)",
               sLbl, *ptr_at<int32_t>(rva::kDayOffset),
               static_cast<double>(*ptr_at<float>(rva::kTimeOffset) * 24.0f));
    return ret;
}

void release_weather_lock_on_game_thread(const char* reason, bool isManual) {
    void* mtx = ptr_at<void>(rva::kScriptMutex);
    fn_at<FnLockMutex>(rva::kFnLockMutex)(mtx);

    int32_t* pForce     = ptr_at<int32_t>(rva::kForceTypeIdx);
    int32_t* pOver      = ptr_at<int32_t>(rva::kOverTypeIdx);
    int32_t* pOverride  = ptr_at<int32_t>(rva::kOverrideTypeIdx);
    uint8_t* pFreeze    = ptr_at<uint8_t>(rva::kFreezeWeather);
    uint8_t* pPersAfter = ptr_at<uint8_t>(rva::kPersistAfterOver);
    uint8_t* pRelPend   = ptr_at<uint8_t>(rva::kReleasePending);
    int32_t* pHold      = ptr_at<int32_t>(rva::kHoldUntilEpochSec);

    int32_t oldForce = *pForce;
    uint8_t oldFreeze = *pFreeze;

    *pFreeze = 0;
    *pOverride = -1;
    *pRelPend = 0;
    if (*pOver != -1 && *pPersAfter == 1) {
        *pPersAfter = 0;
    }
    if (*pForce >= 0) {
        hook_clear_weather_persist();
        if (*pForce >= 0 && *pOver == -1) {
            fn_at<FnClearForcedWeather>(rva::kFnClearForcedWeather)();
        }
    }
    if (isManual) {
        *pHold = 0;
        g_stats.manual_actions.fetch_add(1, std::memory_order_relaxed);
    } else {
        g_stats.watchdog_releases.fetch_add(1, std::memory_order_relaxed);
    }

    fn_at<FnUnlockMutex>(rva::kFnUnlockMutex)(mtx);

    g_lock_accum_sec = 0.0f;
    g_tracked_lock_type = -2;
    g_tracked_frozen = 0;
    push_event("[Fix7] Released lock (force=#%d, frozen=%u) — %s", oldForce, oldFreeze, reason);
    log_line("Released weather lock (force=#%d, frozen=%u): %s", oldForce, oldFreeze, reason);
}

void sync_season_on_game_thread(int32_t targetRank, const char* reason, bool isManual) {
    if (targetRank < 0 || targetRank >= kMaxSubseasons || !weather_tables_ready()) return;
    uint32_t dstCi = static_cast<uint32_t>(targetRank) / 2u;
    uint32_t dstSi = static_cast<uint32_t>(targetRank) % 2u;
    uint16_t setCount = *ptr_at<uint16_t>(rva::kWeatherSetCount);
    const SetEntry* sets = *ptr_at<SetEntry*>(rva::kWeatherSetsPtr);
    if (!sets || dstCi >= setCount || !sets[dstCi].cycles || dstSi >= sets[dstCi].count) return;

    uint32_t curCi = *ptr_at<uint32_t>(rva::kActiveCycleIdx);
    uint32_t curSi = *ptr_at<uint32_t>(rva::kActiveSeasonIdx);
    uint32_t dstCycleHash  = sets[dstCi].hash;
    uint32_t dstSeasonHash = sets[dstCi].cycles[dstSi].hash;
    int32_t  dstDoy        = sets[dstCi].cycles[dstSi].dayOfYear;

    void* mtx = ptr_at<void>(rva::kScriptMutex);
    fn_at<FnLockMutex>(rva::kFnLockMutex)(mtx);
    fn_at<FnSetWeatherCycleSeason>(rva::kFnSetWeatherCycleSeason)(dstCycleHash, dstSeasonHash);
    fn_at<FnUnlockMutex>(rva::kFnUnlockMutex)(mtx);

    if (isManual) g_stats.manual_actions.fetch_add(1, std::memory_order_relaxed);
    else          g_stats.season_syncs.fetch_add(1, std::memory_order_relaxed);

    char fromLbl[32], toLbl[32];
    format_subseason(curCi, curSi, get_subseason_doy(curCi, curSi), fromLbl, sizeof(fromLbl));
    format_subseason(dstCi, dstSi, dstDoy, toLbl, sizeof(toLbl));
    push_event("[Fix6] Season %s -> %s (%s)", fromLbl, toLbl, reason);
    log_line("Synced season %s -> %s (%s)", fromLbl, toLbl, reason);
}

// Fix 3b, Fix 6, Fix 7 & Telemetry
void __fastcall hook_update_dynamic() {
    Config cfg = copy_config();

    if (cfg.master_enable && cfg.fix_overtime_release) {
        int32_t* pHold = ptr_at<int32_t>(rva::kHoldUntilEpochSec);
        if (*pHold > 0) {
            const DateTime preClk = *ptr_at<DateTime>(rva::kClock);
            if (clock_is_valid(preClk)) {
                DateTime shifted = preClk;
                int32_t dayOff = *ptr_at<int32_t>(rva::kDayOffset);
                float timeOff  = *ptr_at<float>(rva::kTimeOffset);
                fn_at<FnAddDays>(rva::kFnAddDays)(&shifted, dayOff);
                fn_at<FnAddSeconds>(rva::kFnAddSeconds)(&shifted, static_cast<int32_t>(timeOff * 86400.0f));
                int64_t nowSec = static_cast<int64_t>(fn_at<FnEpochSeconds>(rva::kFnEpochSeconds)(&shifted, 1970));
                int64_t hold64 = static_cast<int64_t>(*pHold);
                if (hold64 < nowSec || hold64 > nowSec + 86400LL) {
                    int32_t diffH = static_cast<int32_t>((hold64 - nowSec) / 3600LL);
                    *pHold = 0;
                    g_stats.stale_holds_cleared.fetch_add(1, std::memory_order_relaxed);
                    push_event("[Fix3b] Cleared stale/mismatched holdUntil (%+dh)", diffH);
                }
            }
        }
    }

    orig_update_dynamic();

    if (g_reset_watchdog.exchange(false, std::memory_order_acq_rel)) {
        g_lock_accum_sec   = 0.0f;
        g_mission_ended_ms = 0;
    }

    if (!weather_tables_ready()) return;
    const DateTime clk = *ptr_at<DateTime>(rva::kClock);
    if (!clock_is_valid(clk)) return;
    ensure_runtime_season_map();

    uint64_t nowMs = GetTickCount64();
    float frameElapsedSec = (g_last_tick_ms != 0 && nowMs > g_last_tick_ms)
                            ? std::min(static_cast<float>(nowMs - g_last_tick_ms) * 0.001f, 0.25f)
                            : 0.0f;
    g_last_tick_ms = nowMs;

    uint8_t  onMission     = *ptr_at<uint8_t>(rva::kOnMissionFlag);
    uint32_t activePresets = get_active_preset_count();
    uint8_t  clockPaused   = *ptr_at<uint8_t>(rva::kClockPausedFlag);
    int32_t  forceType     = *ptr_at<int32_t>(rva::kForceTypeIdx);
    int32_t  overType      = *ptr_at<int32_t>(rva::kOverTypeIdx);
    uint8_t  persAfter     = *ptr_at<uint8_t>(rva::kPersistAfterOver);
    uint8_t  relPending    = *ptr_at<uint8_t>(rva::kReleasePending);
    uint8_t  frozen        = *ptr_at<uint8_t>(rva::kFreezeWeather);
    int32_t  scriptPrev    = *ptr_at<int32_t>(rva::kScriptTransPrev);
    int32_t  scriptNext    = *ptr_at<int32_t>(rva::kScriptTransNext);
    uint32_t curCi         = *ptr_at<uint32_t>(rva::kActiveCycleIdx);
    uint32_t curSi         = *ptr_at<uint32_t>(rva::kActiveSeasonIdx);
    int32_t  curRank       = static_cast<int32_t>(curCi * 2u + curSi);
    int32_t  storyMinRank  = query_story_min_rank();

    int32_t secKey = clk.hour * 3600 + clk.minute * 60 + clk.second;
    if (secKey != g_last_clock_sec_key) {
        g_last_clock_sec_key = secKey;
        g_last_clock_adv_ms  = nowMs;
    }
    bool clockRunning = (clockPaused == 0) && (g_last_clock_adv_ms != 0) && ((nowMs - g_last_clock_adv_ms) < 5000);

    if ((g_prev_on_mission != 0 && onMission == 0) ||
        (g_prev_active_presets > 0 && activePresets == 0)) {
        g_mission_ended_ms = nowMs;
        g_lock_accum_sec   = 0.0f;
    }
    g_prev_on_mission     = onMission;
    g_prev_active_presets = activePresets;

    if (g_req_release_lock.exchange(false, std::memory_order_acq_rel)) {
        release_weather_lock_on_game_thread("manual release", true);
        forceType = *ptr_at<int32_t>(rva::kForceTypeIdx);
        frozen    = *ptr_at<uint8_t>(rva::kFreezeWeather);
        overType  = *ptr_at<int32_t>(rva::kOverTypeIdx);
    }
    if (g_req_sync_season.exchange(false, std::memory_order_acq_rel)) {
        if (storyMinRank > curRank) {
            sync_season_on_game_thread(storyMinRank, "manual sync", true);
        } else {
            char curLbl[32];
            format_subseason(curCi, curSi, get_subseason_doy(curCi, curSi), curLbl, sizeof(curLbl));
            push_event("Season already at or ahead of stage (%s)", curLbl);
        }
        curCi   = *ptr_at<uint32_t>(rva::kActiveCycleIdx);
        curSi   = *ptr_at<uint32_t>(rva::kActiveSeasonIdx);
        curRank = static_cast<int32_t>(curCi * 2u + curSi);
    }

    if (storyMinRank != g_last_story_rank) {
        if (g_last_story_rank >= 0 && storyMinRank > g_last_story_rank) {
            g_pending_season_sync.store(true, std::memory_order_release);
        }
        g_last_story_rank = storyMinRank;
    }

    bool releaseInFlight   = (relPending != 0) || (overType != -1 && persAfter == 0);
    bool scriptTransActive = (scriptPrev != -1 && scriptNext != -1);

    // Fix 6: Monotonic progression-stage season sync
    if (cfg.master_enable && cfg.fix_story_season_sync &&
        g_pending_season_sync.load(std::memory_order_acquire))
    {
        if (storyMinRank <= curRank) {
            g_pending_season_sync.store(false, std::memory_order_release);
        } else if (onMission == 0 && activePresets == 0 &&
                   forceType < 0 && frozen == 0 &&
                   overType == -1 && !scriptTransActive)
        {
            sync_season_on_game_thread(storyMinRank, "stage sync", false);
            g_pending_season_sync.store(false, std::memory_order_release);
            curCi = *ptr_at<uint32_t>(rva::kActiveCycleIdx);
            curSi = *ptr_at<uint32_t>(rva::kActiveSeasonIdx);
        }
    }

    // Fix 7: Free-roam orphaned-lock & freeze watchdog
    int   wdMode   = 0;
    float wdTarget = 0.0f;
    bool hasLock   = (forceType >= 0) || (frozen != 0);
    bool inFreeRoam = (onMission == 0) && (activePresets == 0) && !releaseInFlight && !scriptTransActive;

    if (cfg.master_enable && cfg.fix_freeroam_watchdog && hasLock && inFreeRoam) {
        if (forceType != g_tracked_lock_type || frozen != g_tracked_frozen) {
            g_tracked_lock_type = forceType;
            g_tracked_frozen    = frozen;
            g_lock_accum_sec    = 0.0f;
        }

        uint64_t lastSaveMs = g_last_save_tick_ms.load(std::memory_order_acquire);
        bool recentMissionEnd = (g_mission_ended_ms != 0) && ((nowMs - g_mission_ended_ms) < 600000);
        bool recentSave       = (lastSaveMs != 0) && ((nowMs - lastSaveMs) < 600000);

        if (recentMissionEnd) {
            wdMode   = 1;
            wdTarget = cfg.post_mission_grace_sec;
        } else if (recentSave) {
            wdMode   = 2;
            wdTarget = cfg.post_save_grace_sec;
        } else {
            wdMode   = 3;
            wdTarget = cfg.freeroam_timeout_sec;
        }

        if (clockRunning) {
            g_lock_accum_sec += frameElapsedSec;
            if (g_lock_accum_sec >= wdTarget) {
                const char* why = (wdMode == 1) ? "post-mission grace elapsed"
                                : (wdMode == 2) ? "post-save grace elapsed"
                                                : "free-roam timeout elapsed";
                release_weather_lock_on_game_thread(why, false);
                g_mission_ended_ms = 0;
            }
        }
    } else {
        g_lock_accum_sec    = 0.0f;
        g_tracked_lock_type = -2;
        g_tracked_frozen    = 0;
    }

    if (nowMs - g_last_snap_ms >= 100) {
        g_last_snap_ms = nowMs;
        LiveSnapshot s{};
        s.valid            = true;
        s.clock            = clk;
        s.dayOffset        = *ptr_at<int32_t>(rva::kDayOffset);
        s.timeOffset       = *ptr_at<float>(rva::kTimeOffset);
        s.prevType         = *ptr_at<int32_t>(rva::kPrevTypeIdx);
        s.prevHash         = runtime_weather_hash(s.prevType);
        s.nextType         = *ptr_at<int32_t>(rva::kNextTypeIdx);
        s.nextHash         = runtime_weather_hash(s.nextType);
        s.interp           = *ptr_at<float>(rva::kInterp);
        s.forceType        = *ptr_at<int32_t>(rva::kForceTypeIdx);
        s.forceHash        = runtime_weather_hash(s.forceType);
        s.overType         = *ptr_at<int32_t>(rva::kOverTypeIdx);
        s.overHash         = runtime_weather_hash(s.overType);
        s.overDurMs        = *ptr_at<float>(rva::kOverDurMs);
        s.overRemMs        = *ptr_at<float>(rva::kOverRemMs);
        s.overInterp       = *ptr_at<float>(rva::kOverInterp);
        s.persistAfterOver = *ptr_at<uint8_t>(rva::kPersistAfterOver);
        s.releasePending   = *ptr_at<uint8_t>(rva::kReleasePending);
        s.releaseDur       = *ptr_at<float>(rva::kReleaseDur);
        s.holdUntilEpoch   = *ptr_at<int32_t>(rva::kHoldUntilEpochSec);
        s.overrideType     = *ptr_at<int32_t>(rva::kOverrideTypeIdx);
        s.overrideHash     = runtime_weather_hash(s.overrideType);
        s.frozen           = *ptr_at<uint8_t>(rva::kFreezeWeather);
        s.scriptPrev       = *ptr_at<int32_t>(rva::kScriptTransPrev);
        s.scriptNext       = *ptr_at<int32_t>(rva::kScriptTransNext);
        s.activeCycle      = curCi;
        s.activeSeason     = curSi;
        s.activeDay        = *ptr_at<uint32_t>(rva::kActiveDayIdx);
        const SetEntry* sets = *ptr_at<SetEntry*>(rva::kWeatherSetsPtr);
        s.numDaysInSeason  = sets[curCi].cycles[curSi].count;
        s.activeDoy        = get_subseason_doy(curCi, curSi);
        s.storyMinRank     = storyMinRank;
        s.storyMinDoy      = (storyMinRank >= 0 && storyMinRank < kMaxSubseasons)
                             ? get_subseason_doy(static_cast<uint32_t>(storyMinRank) / 2u,
                                                 static_cast<uint32_t>(storyMinRank) % 2u)
                             : 0;
        s.onMission        = onMission;
        s.activePresets    = activePresets;
        s.clockPaused      = clockPaused;
        s.weatherTimeScale = *ptr_at<float>(rva::kWeatherTimeScale);
        s.watchdogAccumSec = g_lock_accum_sec;
        s.watchdogTargetSec= wdTarget;
        s.watchdogMode     = wdMode;

        DateTime shifted = clk;
        fn_at<FnAddDays>(rva::kFnAddDays)(&shifted, s.dayOffset);
        fn_at<FnAddSeconds>(rva::kFnAddSeconds)(&shifted, static_cast<int32_t>(s.timeOffset * 86400.0f));
        s.shiftedNowEpoch = fn_at<FnEpochSeconds>(rva::kFnEpochSeconds)(&shifted, 1970);

        std::lock_guard<std::mutex> lk(g_snap_mutex);
        g_snap = s;
    }
}

// ---------------------------------------------------------------------------
// Module Discovery & Hook Installation
// ---------------------------------------------------------------------------
struct HookSpec {
    const char* name;
    uintptr_t   rva;
    const uint8_t* expected;
    size_t      expectedLen;
    void*       detour;
    void**      original;
};

static const uint8_t kSigSetWeatherType[]        = { 0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x28 };
static const uint8_t kSigSetWeatherOvertimeRel[] = { 0x56, 0x57, 0x48, 0x83, 0xEC, 0x28, 0x83, 0x79, 0x10, 0x00 };
static const uint8_t kSigClearWeatherPersist[]   = { 0x8B, 0x0D, 0xB6, 0xDC, 0xC8, 0x06 };
static const uint8_t kSigResetWeatherOverrides[] = { 0x56, 0x48, 0x83, 0xEC, 0x20 };
static const uint8_t kSigFindWeatherInSeason[]   = { 0x41, 0x57, 0x41, 0x56, 0x41, 0x55 };
static const uint8_t kSigHandoffToDynamic[]      = { 0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x40 };
static const uint8_t kSigEvalOffsetHours[]       = { 0x48, 0x83, 0xEC, 0x38, 0x49, 0x89, 0xD0 };
static const uint8_t kSigGetPrevDayPattern[]     = { 0x8B, 0x11, 0x48, 0x8B, 0x05, 0x2F, 0x56, 0x7D, 0x08 };
static const uint8_t kSigUpdateDynamic[]         = { 0x56, 0x48, 0x83, 0xEC, 0x50 };
static const uint8_t kSigUpdateOvertime[]        = { 0x41, 0x56, 0x56, 0x57, 0x53 };
static const uint8_t kSigWeatherClockSave[]      = { 0x56, 0x57, 0x48, 0x83, 0xEC, 0x28 };
static const uint8_t kSigWeatherClockLoad[]      = { 0x56, 0x48, 0x83, 0xEC, 0x20 };

const HookSpec kHooks[] = {
    { "SET_WEATHER_TYPE",           rva::kFnSetWeatherType,         kSigSetWeatherType,        sizeof(kSigSetWeatherType),        reinterpret_cast<void*>(&hook_set_weather_type),         reinterpret_cast<void**>(&orig_set_weather_type) },
    { "SET_WEATHER_OVERTIME_REL",   rva::kFnSetWeatherOvertimeRel,  kSigSetWeatherOvertimeRel, sizeof(kSigSetWeatherOvertimeRel), reinterpret_cast<void*>(&hook_set_weather_overtime_rel), reinterpret_cast<void**>(&orig_set_weather_overtime_rel) },
    { "CLEAR_WEATHER_TYPE_PERSIST", rva::kFnClearWeatherPersist,    kSigClearWeatherPersist,   sizeof(kSigClearWeatherPersist),   reinterpret_cast<void*>(&hook_clear_weather_persist),    reinterpret_cast<void**>(&orig_clear_weather_persist) },
    { "_RESET_WEATHER_OVERRIDES",   rva::kFnResetWeatherOverrides,  kSigResetWeatherOverrides, sizeof(kSigResetWeatherOverrides), reinterpret_cast<void*>(&hook_reset_weather_overrides),  reinterpret_cast<void**>(&orig_reset_weather_overrides) },
    { "FindWeatherInCurrentSeason", rva::kFnFindWeatherInSeason,    kSigFindWeatherInSeason,   sizeof(kSigFindWeatherInSeason),   reinterpret_cast<void*>(&hook_find_weather_in_season),   reinterpret_cast<void**>(&orig_find_weather_in_season) },
    { "HandoffToDynamic",           rva::kFnHandoffToDynamic,       kSigHandoffToDynamic,      sizeof(kSigHandoffToDynamic),      reinterpret_cast<void*>(&hook_handoff_to_dynamic),       reinterpret_cast<void**>(&orig_handoff_to_dynamic) },
    { "EvalOffsetHoursWrapper",     rva::kFnEvalOffsetHoursWrapper, kSigEvalOffsetHours,       sizeof(kSigEvalOffsetHours),       reinterpret_cast<void*>(&hook_eval_offset_hours),        reinterpret_cast<void**>(&orig_eval_offset_hours) },
    { "GetPrevDayPattern",          rva::kFnGetPrevDayPattern,      kSigGetPrevDayPattern,     sizeof(kSigGetPrevDayPattern),     reinterpret_cast<void*>(&hook_get_prev_day_pattern),     reinterpret_cast<void**>(&orig_get_prev_day_pattern) },
    { "UpdateDynamic",              rva::kFnUpdateDynamic,          kSigUpdateDynamic,         sizeof(kSigUpdateDynamic),         reinterpret_cast<void*>(&hook_update_dynamic),           reinterpret_cast<void**>(&orig_update_dynamic) },
    { "UpdateOvertime",             rva::kFnUpdateOvertime,         kSigUpdateOvertime,        sizeof(kSigUpdateOvertime),        reinterpret_cast<void*>(&hook_update_overtime),          reinterpret_cast<void**>(&orig_update_overtime) },
    { "WeatherClockSave",           rva::kFnWeatherClockSave,       kSigWeatherClockSave,      sizeof(kSigWeatherClockSave),      reinterpret_cast<void*>(&hook_weather_clock_save),       reinterpret_cast<void**>(&orig_weather_clock_save) },
    { "WeatherClockLoad",           rva::kFnWeatherClockLoad,       kSigWeatherClockLoad,      sizeof(kSigWeatherClockLoad),      reinterpret_cast<void*>(&hook_weather_clock_load),       reinterpret_cast<void**>(&orig_weather_clock_load) },
};

bool module_matches_title_seh(const uint8_t* base, uint32_t* outTimestamp, uint32_t* outSize) {
    __try {
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
        if (dos->e_lfanew < 0x40 || dos->e_lfanew > 0x1000) return false;
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
        if (nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return false;
        uint32_t imgSize = nt->OptionalHeader.SizeOfImage;
        if (imgSize < kMinImageSize) return false;
        *outTimestamp = nt->FileHeader.TimeDateStamp;
        *outSize      = imgSize;
        return (*outTimestamp == kExpectedTimestamp);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

uintptr_t find_title_module(uint32_t* outTimestamp, std::string* outModName) {
    HMODULE mods[1024]{};
    DWORD needed = 0;
    if (!EnumProcessModules(GetCurrentProcess(), mods, sizeof(mods), &needed)) return 0;
    DWORD count = std::min<DWORD>(needed / sizeof(HMODULE), 1024);
    for (DWORD i = 0; i < count; ++i) {
        const auto* base = reinterpret_cast<const uint8_t*>(mods[i]);
        uint32_t ts = 0, sz = 0;
        if (module_matches_title_seh(base, &ts, &sz)) {
            *outTimestamp = ts;
            char nm[MAX_PATH]{};
            GetModuleBaseNameA(GetCurrentProcess(), mods[i], nm, MAX_PATH);
            *outModName = nm;
            return reinterpret_cast<uintptr_t>(base);
        }
    }
    return 0;
}

bool verify_all_prologues_seh(uintptr_t base, char* failBuf, size_t failBufLen) {
    __try {
        for (const auto& h : kHooks) {
            const uint8_t* p = reinterpret_cast<const uint8_t*>(base + h.rva);
            if (std::memcmp(p, h.expected, h.expectedLen) != 0) {
                snprintf(failBuf, failBufLen,
                         "Prologue mismatch at %s (RVA 0x%llX): got %02X %02X %02X %02X",
                         h.name, static_cast<unsigned long long>(h.rva),
                         p[0], p[1], p[2], p[3]);
                return false;
            }
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        snprintf(failBuf, failBufLen, "Access violation reading hook targets");
        return false;
    }
}

DWORD WINAPI install_hooks_worker(LPVOID) {
    g_hooks_total.store(static_cast<int>(sizeof(kHooks) / sizeof(kHooks[0])), std::memory_order_relaxed);
    log_line("Weather Fix watcher started; waiting for mapped title image (timestamp 0x%08X)...", kExpectedTimestamp);

    uintptr_t base = 0;
    uint32_t ts = 0;
    std::string modName;

    while (!g_stop_thread.load(std::memory_order_acquire)) {
        base = find_title_module(&ts, &modName);
        if (base != 0) break;
        Sleep(200);
    }

    if (g_stop_thread.load(std::memory_order_acquire) || base == 0) return 0;

    char failBuf[256]{};
    if (!verify_all_prologues_seh(base, failBuf, sizeof(failBuf))) {
        set_status(2, failBuf);
        log_line("ERROR: %s", failBuf);
        return 0;
    }

    g_base.store(base, std::memory_order_release);

    MH_STATUS mh = MH_Initialize();
    if (mh != MH_OK && mh != MH_ERROR_ALREADY_INITIALIZED) {
        char buf[128];
        snprintf(buf, sizeof(buf), "MH_Initialize failed (%d)", static_cast<int>(mh));
        set_status(3, buf);
        log_line("ERROR: %s", buf);
        return 0;
    }

    int installed = 0;
    for (const auto& h : kHooks) {
        void* target = reinterpret_cast<void*>(base + h.rva);
        mh = MH_CreateHook(target, h.detour, h.original);
        if (mh != MH_OK) {
            char buf[192];
            snprintf(buf, sizeof(buf), "MH_CreateHook failed on %s (RVA 0x%llX, err=%d)",
                     h.name, static_cast<unsigned long long>(h.rva), static_cast<int>(mh));
            set_status(3, buf);
            log_line("ERROR: %s", buf);
            MH_DisableHook(MH_ALL_HOOKS);
            MH_Uninitialize();
            return 0;
        }
        ++installed;
    }

    mh = MH_EnableHook(MH_ALL_HOOKS);
    if (mh != MH_OK) {
        char buf[128];
        snprintf(buf, sizeof(buf), "MH_EnableHook failed (%d)", static_cast<int>(mh));
        set_status(3, buf);
        log_line("ERROR: %s", buf);
        return 0;
    }

    g_hooks_installed.store(installed, std::memory_order_release);
    char okBuf[192];
    snprintf(okBuf, sizeof(okBuf), "Active on %s @ 0x%016llX (%d/%d hooks)",
             modName.c_str(), static_cast<unsigned long long>(base), installed, installed);
    set_status(1, okBuf);
    log_line("%s", okBuf);
    push_event("Hooks active (%d/%d) on %s", installed, installed, modName.c_str());
    return 0;
}

// ---------------------------------------------------------------------------
// ReShade ImGui Overlay ("Weather Fix" Tab)
// ---------------------------------------------------------------------------
void draw_weather_overlay(reshade::api::effect_runtime*) {
    int status = g_status.load(std::memory_order_acquire);
    std::string detail;
    {
        std::lock_guard<std::mutex> lk(g_status_mutex);
        detail = g_status_detail;
    }

    ImVec4 statusCol = (status == 1) ? ImVec4(0.25f, 0.90f, 0.45f, 1.0f)
                     : (status == 0) ? ImVec4(0.95f, 0.80f, 0.25f, 1.0f)
                                     : ImVec4(0.95f, 0.30f, 0.30f, 1.0f);
    ImGui::TextColored(statusCol, "Status: %s", detail.c_str());

    LiveSnapshot s{};
    {
        std::lock_guard<std::mutex> lk(g_snap_mutex);
        s = g_snap;
    }

    if (ImGui::CollapsingHeader("Live Weather Telemetry", ImGuiTreeNodeFlags_DefaultOpen)) {
        if (!s.valid) {
            ImGui::TextDisabled("Waiting for in-world weather tick...");
        } else {
            const char* modeStr = "DYNAMIC (Normal)";
            ImVec4 modeCol(0.25f, 0.90f, 0.45f, 1.0f);
            if (s.onMission || s.activePresets > 0) {
                modeStr = "MISSION / PRESET ACTIVE (Watchdog hands-off)";
                modeCol = ImVec4(0.35f, 0.75f, 1.0f, 1.0f);
            } else if (s.frozen) {
                modeStr = "FROZEN";
                modeCol = ImVec4(1.0f, 0.40f, 0.35f, 1.0f);
            } else if (s.releasePending || (s.overType != -1 && s.persistAfterOver == 0)) {
                modeStr = "RELEASING TO DYNAMIC";
                modeCol = ImVec4(0.50f, 0.90f, 0.85f, 1.0f);
            } else if (s.forceType >= 0) {
                modeStr = "LOCKED / FORCED";
                modeCol = ImVec4(1.0f, 0.65f, 0.20f, 1.0f);
            } else if (s.overType != -1) {
                modeStr = "OVERTIME TRANSITION";
                modeCol = ImVec4(0.85f, 0.85f, 0.30f, 1.0f);
            }
            ImGui::TextColored(modeCol, "State: %s", modeStr);

            char curSeasonLbl[32], minSeasonLbl[32];
            format_subseason(s.activeCycle, s.activeSeason, s.activeDoy, curSeasonLbl, sizeof(curSeasonLbl));
            uint32_t minRank = (s.storyMinRank >= 0 && s.storyMinRank < kMaxSubseasons)
                             ? static_cast<uint32_t>(s.storyMinRank) : 0u;
            format_subseason(minRank / 2u, minRank % 2u, s.storyMinDoy, minSeasonLbl, sizeof(minSeasonLbl));

            ImGui::Text("Season:     %s   (Day %u / %u)", curSeasonLbl, s.activeDay + 1, s.numDaysInSeason);
            int32_t curRank = static_cast<int32_t>(s.activeCycle * 2u + s.activeSeason);
            ImGui::Text("Stage Min:  %s   %s", minSeasonLbl,
                        (curRank < s.storyMinRank) ? "[BEHIND - WILL SYNC]" : "[IN SYNC]");

            char prevLbl[32], nextLbl[32], forceLbl[32], ovrLbl[32], overLbl[32];
            format_weather_id(s.prevType, s.prevHash, prevLbl, sizeof(prevLbl));
            format_weather_id(s.nextType, s.nextHash, nextLbl, sizeof(nextLbl));
            format_weather_id(s.forceType, s.forceHash, forceLbl, sizeof(forceLbl));
            format_weather_id(s.overrideType, s.overrideHash, ovrLbl, sizeof(ovrLbl));
            format_weather_id(s.overType, s.overHash, overLbl, sizeof(overLbl));

            ImGui::Text("Weather:    %s  ->  %s", prevLbl, nextLbl);
            char progBuf[48];
            snprintf(progBuf, sizeof(progBuf), "Interp: %.3f", static_cast<double>(s.interp));
            ImGui::ProgressBar(std::clamp(s.interp, 0.0f, 1.0f), ImVec2(-1.0f, 0.0f), progBuf);

            ImGui::Text("Clock:      %04d-%02d-%02d %02d:%02d:%02d%s",
                        s.clock.year, s.clock.month + 1, s.clock.day,
                        s.clock.hour, s.clock.minute, s.clock.second,
                        s.clockPaused ? "  [PAUSED]" : "");
            ImGui::Text("Offsets:    dayOffset = %d   timeOffset = %+.2f h   weatherScale = %.2f",
                        s.dayOffset, static_cast<double>(s.timeOffset * 24.0f),
                        static_cast<double>(s.weatherTimeScale));

            ImGui::Separator();
            ImGui::Text("Force Lock: %s    Frozen: %u    Override: %s", forceLbl, s.frozen, ovrLbl);

            if (s.overType != -1) {
                ImGui::Text("Overtime:   %s  rem=%.1fs/%.1fs (%.0f%%)  persistAfter=%u  relPending=%u (%.0fs)",
                            overLbl,
                            static_cast<double>(s.overRemMs * 0.001f),
                            static_cast<double>(s.overDurMs * 0.001f),
                            static_cast<double>(s.overInterp * 100.0f),
                            s.persistAfterOver, s.releasePending, static_cast<double>(s.releaseDur));
            } else {
                ImGui::Text("Overtime:   None   relPending=%u", s.releasePending);
            }

            if (s.holdUntilEpoch > 0) {
                int32_t remSec = s.holdUntilEpoch - s.shiftedNowEpoch;
                ImGui::Text("Hold Timer: active (%+d game-sec remaining, %.1f game-min)",
                            remSec, static_cast<double>(remSec) / 60.0);
            } else {
                ImGui::Text("Hold Timer: inactive (0)");
            }

            ImGui::Text("Context:    OnMission=%u   ActivePresets=%u   ScriptTrans=(%d -> %d)",
                        s.onMission, s.activePresets, s.scriptPrev, s.scriptNext);

            if (s.watchdogMode != 0 && s.watchdogTargetSec > 0.0f) {
                const char* wdLbl = (s.watchdogMode == 1) ? "Post-Mission Grace"
                                  : (s.watchdogMode == 2) ? "Post-Save Grace"
                                                          : "Free-Roam Timeout";
                ImGui::TextColored(ImVec4(1.0f, 0.80f, 0.30f, 1.0f),
                                   "Watchdog:   %s (%.1fs / %.1fs)",
                                   wdLbl, static_cast<double>(s.watchdogAccumSec),
                                   static_cast<double>(s.watchdogTargetSec));
            }

            ImGui::Spacing();
            if (ImGui::Button("Release Stuck Lock Now")) {
                g_req_release_lock.store(true, std::memory_order_release);
            }
            ImGui::SameLine();
            if (ImGui::Button("Sync Season to Stage Now")) {
                g_req_sync_season.store(true, std::memory_order_release);
            }
        }
    }

    if (ImGui::CollapsingHeader("Fix Activity Counters", ImGuiTreeNodeFlags_DefaultOpen)) {
        ImGui::Text("bPersist=0 overtime leaks prevented:  %u", g_stats.bpersist_leaks_prevented.load());
        ImGui::Text("Runtime seasonal weather remaps:      %u", g_stats.season_remaps.load());
        ImGui::Text("Unmapped handoff locks prevented:     %u", g_stats.unmapped_handoffs_fixed.load());
        ImGui::Text("Mid-overtime persist clears fixed:    %u", g_stats.mid_overtime_clears.load());
        ImGui::Text("Stage-2 release clock syncs:          %u", g_stats.release_syncs.load());
        ImGui::Text("Stale/mismatched hold timers cleared: %u", g_stats.stale_holds_cleared.load());
        ImGui::Text("Day-0 wraparound fixes:               %u", g_stats.day0_wraps_fixed.load());
        ImGui::Text("_RESET_WEATHER_OVERRIDES rescues:     %u", g_stats.stub_resets.load());
        ImGui::Text("Stage season syncs applied:           %u", g_stats.season_syncs.load());
        ImGui::Text("Watchdog orphaned locks released:     %u", g_stats.watchdog_releases.load());
    }

    if (ImGui::CollapsingHeader("Fix Toggles & Watchdog Settings")) {
        Config cfgCopy{};
        bool saveIni = false;
        {
            std::lock_guard<std::mutex> lk(g_cfg_mutex);
            if (ImGui::Checkbox("Master Enable", &g_cfg.master_enable)) saveIni = true;
            ImGui::Separator();
            if (ImGui::Checkbox("Fix 1: Honor bPersist=0 on Overtime SET_WEATHER_TYPE", &g_cfg.fix_overtime_bpersist)) saveIni = true;
            if (ImGui::Checkbox("Fix 2: Seasonal Lookup & Safe Release / Mid-Overtime Clear", &g_cfg.fix_season_lookup)) saveIni = true;
            if (ImGui::Checkbox("Fix 3a/3b: Overtime Release & Hold Timer Clock-Domain Sync", &g_cfg.fix_overtime_release)) saveIni = true;
            if (ImGui::Checkbox("Fix 3c: Align Forecast & Check to Time Offset", &g_cfg.fix_forecast_offset)) saveIni = true;
            if (ImGui::Checkbox("Fix 4: Day-0 Unsigned Previous-Day Wraparound", &g_cfg.fix_day0_wrap)) saveIni = true;
            if (ImGui::Checkbox("Fix 5: Implement _RESET_WEATHER_OVERRIDES Cleanup Stub", &g_cfg.fix_reset_stub)) saveIni = true;
            if (ImGui::Checkbox("Fix 6: Monotonic Stage Season Sync (Preserves Subseasons)", &g_cfg.fix_story_season_sync)) saveIni = true;
            if (ImGui::Checkbox("Fix 7: Free-Roam Orphaned-Lock / Freeze Watchdog", &g_cfg.fix_freeroam_watchdog)) saveIni = true;

            ImGui::Separator();
            if (ImGui::SliderFloat("Post-Mission Grace (sec)", &g_cfg.post_mission_grace_sec, 3.0f, 120.0f, "%.0f s")) {}
            if (ImGui::IsItemDeactivatedAfterEdit()) saveIni = true;
            if (ImGui::SliderFloat("Post-Save Grace (sec)", &g_cfg.post_save_grace_sec, 5.0f, 180.0f, "%.0f s")) {}
            if (ImGui::IsItemDeactivatedAfterEdit()) saveIni = true;
            if (ImGui::SliderFloat("Free-Roam Lock Timeout (sec)", &g_cfg.freeroam_timeout_sec, 15.0f, 600.0f, "%.0f s")) {}
            if (ImGui::IsItemDeactivatedAfterEdit()) saveIni = true;

            if (ImGui::Checkbox("Verbose File Logging (larp-weather-fix.log)", &g_cfg.verbose_log)) {
                g_verbose_log.store(g_cfg.verbose_log, std::memory_order_relaxed);
                saveIni = true;
            }
            if (ImGui::Button("Reset Defaults")) {
                g_cfg = Config{};
                g_verbose_log.store(g_cfg.verbose_log, std::memory_order_relaxed);
                saveIni = true;
            }
            if (saveIni) cfgCopy = g_cfg;
        }
        if (saveIni) save_config(cfgCopy);
    }

    if (ImGui::CollapsingHeader("Recent Weather Events", ImGuiTreeNodeFlags_DefaultOpen)) {
        if (ImGui::Button("Clear Log")) {
            std::lock_guard<std::mutex> lk(g_event_mutex);
            g_event_head = 0;
            g_event_count = 0;
        }
        ImGui::BeginChild("WeatherEventScroll", ImVec2(0.0f, 170.0f), true);
        std::lock_guard<std::mutex> lk(g_event_mutex);
        uint64_t nowMs = GetTickCount64();
        int start = (g_event_head - g_event_count + kMaxEvents) % kMaxEvents;
        for (int i = g_event_count - 1; i >= 0; --i) {
            const EventEntry& e = g_events[(start + i) % kMaxEvents];
            double age = static_cast<double>(nowMs - e.tickMs) * 0.001;
            char line[180];
            snprintf(line, sizeof(line), "[-%6.1fs] %s", age, e.text);
            ImGui::TextUnformatted(line);
        }
        ImGui::EndChild();
    }
}

} // namespace

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID lpReserved) {
    switch (reason) {
        case DLL_PROCESS_ATTACH:
            g_hinst = hinst;
            DisableThreadLibraryCalls(hinst);
            init_paths(hinst);
            if (!reshade::register_addon(hinst)) return FALSE;
            load_config();
            log_line("Loaded larp-weather-fix.addon64 (zero D3D/DXGI hooks, compatible with larp-hdr)");
            reshade::register_overlay("Weather Fix", draw_weather_overlay);
            reshade::register_overlay(nullptr, draw_weather_overlay);
            g_stop_thread.store(false, std::memory_order_relaxed);
            g_init_thread = CreateThread(nullptr, 0, install_hooks_worker, nullptr, 0, nullptr);
            break;

        case DLL_PROCESS_DETACH:
            g_stop_thread.store(true, std::memory_order_release);
            if (lpReserved == nullptr) {
                if (g_init_thread) {
                    WaitForSingleObject(g_init_thread, 2000);
                    CloseHandle(g_init_thread);
                    g_init_thread = nullptr;
                }
                if (g_hooks_installed.load(std::memory_order_acquire) > 0) {
                    MH_DisableHook(MH_ALL_HOOKS);
                    MH_Uninitialize();
                }
                reshade::unregister_overlay("Weather Fix", draw_weather_overlay);
                reshade::unregister_overlay(nullptr, draw_weather_overlay);
                reshade::unregister_addon(hinst);
            }
            break;
    }
    return TRUE;
}
