// SPDX-License-Identifier: GPL-3.0-or-later
#include "menu.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>

#include "../platform/overclock.hpp"

namespace ngb::overlay {
namespace {

using namespace ngb::settings;

const int kAniso[5] = {1, 2, 4, 8, 16};

struct Meta { ItemKind kind; int min, max, step; };

// CheatRow0..11 -> 0..11, else -1
int cheat_index(Field f) {
    const int i = static_cast<int>(f) - static_cast<int>(Field::CheatRow0);
    return i >= 0 && i < static_cast<int>(kMaxCheatRows) ? i : -1;
}
// The rows list in [cheats] rows: ids joined by commas.
bool rows_has(const std::string& list, const std::string& id) {
    std::size_t pos = 0;
    while (pos <= list.size()) {
        std::size_t e = list.find(',', pos);
        if (e == std::string::npos) e = list.size();
        if (list.compare(pos, e - pos, id) == 0 && e - pos == id.size()) return true;
        pos = e + 1;
    }
    return false;
}
std::string rows_set(const std::string& list, const std::string& id, bool on) {
    std::string out;
    std::size_t pos = 0;
    while (pos <= list.size()) {
        std::size_t e = list.find(',', pos);
        if (e == std::string::npos) e = list.size();
        const std::string one = list.substr(pos, e - pos);
        if (!one.empty() && one != id) out += (out.empty() ? "" : ",") + one;
        pos = e + 1;
    }
    if (on) out += (out.empty() ? "" : ",") + id;
    return out;
}

// Per-field data as a table (audit R15): kind and range, label, help, cost chip. Fields not listed are Info rows with the title as
// label, no help and no chip. tests/overlay/golden/fields.txt pins the resulting values. Rows with their own data (the Lab rows
// from experiments(), the cheat rows, the Map rows' shared help) are special-cased in the accessors below.
struct FieldRow {
    Field f;
    ItemKind kind;
    int min, max, step;
    Str label, help;
    const char* chip;
};
const FieldRow kFieldRows[] = {
    {Field::Language, ItemKind::Choice, 0, 0, 1, Str::Language, Str::HelpLanguage, "="},
    {Field::GameLanguage, ItemKind::Choice, 0, 9, 1, Str::GameLanguage, Str::HelpGameLanguage, "="},
    {Field::ProfileSelect, ItemKind::Choice, 0, 2, 1, Str::ProfileSelect, Str::HelpProfileSelect, "="},
    {Field::PerfOverlay, ItemKind::Toggle, 0, 1, 1, Str::PerfOverlay, Str::HelpPerfOverlay, "="},
    {Field::LargeText, ItemKind::Toggle, 0, 1, 1, Str::LargeText, Str::HelpLargeText, "="},
    {Field::HighContrast, ItemKind::Toggle, 0, 1, 1, Str::HighContrast, Str::HelpHighContrast, "="},
    {Field::Layout, ItemKind::Choice, 0, 3, 1, Str::Layout, Str::HelpLayout, "="},
    {Field::DeadzoneLeft, ItemKind::Number, 0, 90, 5, Str::DeadzoneLeft, Str::HelpDeadzone, "="},
    {Field::DeadzoneRight, ItemKind::Number, 0, 90, 5, Str::DeadzoneRight, Str::HelpDeadzone, "="},
    {Field::Rumble, ItemKind::Number, 0, 100, 10, Str::Rumble, Str::HelpRumble, "="},
    {Field::Hud, ItemKind::Toggle, 0, 1, 1, Str::Hud, Str::Count, ""},
    {Field::MasterVolume, ItemKind::Number, 0, 100, 5, Str::MasterVolume, Str::HelpMasterVolume, "="},
    {Field::RoomReverb, ItemKind::Toggle, 0, 1, 1, Str::RoomReverb, Str::HelpRoomReverb, "-CPU"},
    {Field::CameraSens, ItemKind::Number, 25, 200, 5, Str::CameraSens, Str::HelpCameraSens, "="},
    {Field::InvertY, ItemKind::Toggle, 0, 1, 1, Str::InvertY, Str::HelpInvertY, "="},
    {Field::FrameHud, ItemKind::Toggle, 0, 1, 1, Str::FrameHud, Str::HelpFrameHud, "="},
    {Field::Renderer, ItemKind::Choice, 0, 1, 1, Str::Renderer, Str::HelpRenderer, "EXP"},
    {Field::CheatsMaster, ItemKind::Toggle, 0, 1, 1, Str::CheatsMaster, Str::HelpCheatsMaster, ""},
    {Field::CheatsBlockSaves, ItemKind::Toggle, 0, 1, 1, Str::CheatsBlockSaves, Str::HelpCheatsBlockSaves, ""},
    {Field::Profiler, ItemKind::Toggle, 0, 1, 1, Str::Profiler, Str::HelpProfiler, "-CPU"},
    {Field::Overclock, ItemKind::Choice, 0, 3, 1, Str::Overclock, Str::HelpOverclock, "+FPS"},
    {Field::OverclockRemember, ItemKind::Toggle, 0, 1, 1, Str::OcRemember, Str::HelpOcRemember, "="},
    {Field::OverclockStored, ItemKind::Info, 0, 3, 1, Str::Title, Str::Count, ""},
    {Field::MapA, ItemKind::Choice, 0, 11, 1, Str::Title, Str::Count, ""},
    {Field::MapB, ItemKind::Choice, 0, 11, 1, Str::Title, Str::Count, ""},
    {Field::MapX, ItemKind::Choice, 0, 11, 1, Str::Title, Str::Count, ""},
    {Field::MapY, ItemKind::Choice, 0, 11, 1, Str::Title, Str::Count, ""},
    {Field::MapBlack, ItemKind::Choice, 0, 11, 1, Str::Title, Str::Count, ""},
    {Field::MapWhite, ItemKind::Choice, 0, 11, 1, Str::Title, Str::Count, ""},
    {Field::MapStart, ItemKind::Choice, 0, 11, 1, Str::Title, Str::Count, ""},
    {Field::MapBack, ItemKind::Choice, 0, 11, 1, Str::Title, Str::Count, ""},
    {Field::MapLT, ItemKind::Choice, 0, 11, 1, Str::Title, Str::Count, ""},
    {Field::MapRT, ItemKind::Choice, 0, 11, 1, Str::Title, Str::Count, ""},
    {Field::MapLThumb, ItemKind::Choice, 0, 11, 1, Str::Title, Str::Count, ""},
    {Field::MapRThumb, ItemKind::Choice, 0, 11, 1, Str::Title, Str::Count, ""},
    {Field::ResPreset, ItemKind::Choice, 0, 4, 1, Str::ResPreset, Str::HelpResPreset, "-GPU"},
    {Field::ResScale, ItemKind::Number, 50, 450, 25, Str::ResScale, Str::HelpResScale, "-GPU"},
    {Field::Aniso, ItemKind::Choice, 0, 4, 1, Str::Aniso, Str::HelpAniso, "Q"},
    {Field::Shadows, ItemKind::Toggle, 0, 1, 1, Str::Shadows, Str::HelpShadows, "-GPU"},
    {Field::Bloom, ItemKind::Toggle, 0, 1, 1, Str::Bloom, Str::Count, ""},
    {Field::PostProcessing, ItemKind::Toggle, 0, 1, 1, Str::PostProcessing, Str::Count, ""},
    {Field::Widescreen, ItemKind::Toggle, 0, 1, 1, Str::Widescreen, Str::HelpWidescreen, "="},
    {Field::FpsMode, ItemKind::Choice, 0, 2, 1, Str::FpsMode, Str::HelpFpsMode, "+FPS"},
    {Field::VSync, ItemKind::Toggle, 0, 1, 1, Str::VSync, Str::Count, ""},
    {Field::Msaa, ItemKind::Choice, 0, 2, 1, Str::Msaa, Str::HelpMsaa, "-GPU"},
    {Field::Upscaling, ItemKind::Toggle, 0, 1, 1, Str::Upscaling, Str::HelpUpscaling, "+FPS"},
    {Field::MovieUpscaling, ItemKind::Toggle, 0, 1, 1, Str::MovieUpscaling, Str::HelpMovieUpscaling, "Q"},
    {Field::Stable30, ItemKind::Toggle, 0, 1, 1, Str::Stable30, Str::HelpStable30, "EXP"},
    {Field::Even30, ItemKind::Toggle, 0, 1, 1, Str::Even30, Str::HelpEven30, "EXP"},
    {Field::LowerDetail, ItemKind::Toggle, 0, 1, 1, Str::LowerDetail, Str::Count, ""},
    {Field::Exp0, ItemKind::Choice, 0, 0, 1, Str::Title, Str::Count, ""},
    {Field::Exp1, ItemKind::Choice, 0, 0, 1, Str::Title, Str::Count, ""},
    {Field::Exp2, ItemKind::Choice, 0, 0, 1, Str::Title, Str::Count, ""},
    {Field::Exp3, ItemKind::Choice, 0, 0, 1, Str::Title, Str::Count, ""},
    {Field::Exp4, ItemKind::Choice, 0, 0, 1, Str::Title, Str::Count, ""},
    {Field::Exp5, ItemKind::Choice, 0, 0, 1, Str::Title, Str::Count, ""},
    {Field::Exp6, ItemKind::Choice, 0, 0, 1, Str::Title, Str::Count, ""},
    {Field::Exp7, ItemKind::Choice, 0, 0, 1, Str::Title, Str::Count, ""},
    {Field::Exp8, ItemKind::Choice, 0, 0, 1, Str::Title, Str::Count, ""},
    {Field::Exp9, ItemKind::Choice, 0, 0, 1, Str::Title, Str::Count, ""},
    {Field::Exp10, ItemKind::Choice, 0, 0, 1, Str::Title, Str::Count, ""},
    {Field::Exp11, ItemKind::Choice, 0, 0, 1, Str::Title, Str::Count, ""},
    {Field::Exp12, ItemKind::Choice, 0, 0, 1, Str::Title, Str::Count, ""},
    {Field::Exp13, ItemKind::Choice, 0, 0, 1, Str::Title, Str::Count, ""},
    {Field::Exp14, ItemKind::Choice, 0, 0, 1, Str::Title, Str::Count, ""},
    {Field::Exp15, ItemKind::Choice, 0, 0, 1, Str::Title, Str::Count, ""},
    {Field::Exp16, ItemKind::Choice, 0, 0, 1, Str::Title, Str::Count, ""},
    {Field::Exp17, ItemKind::Choice, 0, 0, 1, Str::Title, Str::Count, ""},
    {Field::Exp18, ItemKind::Choice, 0, 0, 1, Str::Title, Str::Count, ""},
    {Field::Exp19, ItemKind::Choice, 0, 0, 1, Str::Title, Str::Count, ""},
    {Field::ActCaptureFrame, ItemKind::Action, 0, 0, 1, Str::ActCaptureFrame, Str::HelpActCapture, ""},
    {Field::ActExportLogs, ItemKind::Action, 0, 0, 1, Str::ActExportLogs, Str::HelpActExport, ""},
    {Field::ActReplayCheck, ItemKind::Action, 0, 0, 1, Str::ActReplayCheck, Str::HelpActReplayCheck, ""},
    {Field::ActProbeCheck, ItemKind::Action, 0, 0, 1, Str::ActProbeCheck, Str::HelpActProbeCheck, ""},
    {Field::EditProfile, ItemKind::Choice, 0, 1, 1, Str::EditingProfile, Str::HelpEditProfile, ""},
    {Field::Quality, ItemKind::Choice, 0, 4, 1, Str::Quality, Str::HelpQuality, ""},
    {Field::ActResetCustom, ItemKind::Action, 0, 0, 1, Str::ActResetCustom, Str::HelpResetCustom, ""},
    {Field::ActSave, ItemKind::Action, 0, 0, 1, Str::SaveFile, Str::HelpSave, ""},
    {Field::ActApply, ItemKind::Action, 0, 0, 1, Str::ApplyPending, Str::HelpApply, ""},
    {Field::ActDiscard, ItemKind::Action, 0, 0, 1, Str::DiscardChanges, Str::HelpDiscard, ""},
    {Field::ActResetPage, ItemKind::Action, 0, 0, 1, Str::ResetPage, Str::HelpResetPage, ""},
    {Field::ActResetAll, ItemKind::Action, 0, 0, 1, Str::ResetAll, Str::HelpResetAll, ""},
    {Field::ActOverwrite, ItemKind::Action, 0, 0, 1, Str::OverwriteNewer, Str::HelpOverwrite, ""},
    {Field::ActExit, ItemKind::Action, 0, 0, 1, Str::ExitHomebrew, Str::HelpExit, ""},
    {Field::ActRestart, ItemKind::Action, 0, 0, 1, Str::RestartNow, Str::HelpRestart, ""},
    {Field::CheatsNote1, ItemKind::Info, 0, 0, 1, Str::CheatsNote1, Str::Count, ""},
    {Field::CheatsNote2, ItemKind::Info, 0, 0, 1, Str::CheatsNote2, Str::Count, ""},
    {Field::CheatsNote3, ItemKind::Info, 0, 0, 1, Str::CheatsNote3, Str::Count, ""},
    {Field::CheatsAck, ItemKind::Action, 0, 0, 1, Str::CheatsContinue, Str::HelpCheatsContinue, ""},
    {Field::CheatsNone, ItemKind::Info, 0, 0, 1, Str::CheatsNone, Str::Count, ""},
};
const FieldRow& field_row(Field f) {
    static const std::vector<FieldRow> by_field = [] {
        std::vector<FieldRow> v(static_cast<std::size_t>(Field::Count));
        for (std::size_t i = 0; i < v.size(); ++i) v[i] = FieldRow{static_cast<Field>(i), ItemKind::Info, 0, 0, 1, Str::Title, Str::Count, ""};
        for (const FieldRow& r : kFieldRows) v[static_cast<std::size_t>(r.f)] = r;
        return v;
    }();
    return by_field[static_cast<std::size_t>(f)];
}

Meta meta_of(Field f) {
    if (cheat_index(f) >= 0) return {ItemKind::Toggle, 0, 1, 1};
    const FieldRow& r = field_row(f);
    return {r.kind, r.min, r.max, r.step};
}

XboxInput map_input(Field f) { return static_cast<XboxInput>(static_cast<int>(f) - static_cast<int>(Field::MapA)); }
const char* const kXboxLabel[kControlCount] = {"Xbox A", "Xbox B", "Xbox X", "Xbox Y", "Black", "White", "Start", "Back", "LT", "RT", "L3 (stick)", "R3 (stick)"};
const char* const kSwitchLabel[kControlCount] = {"A", "B", "X", "Y", "L", "R", "ZL", "ZR", "+", "-", "L stick", "R stick"};

bool is_profile_field(Field f) { return f >= Field::ResPreset && f <= Field::LowerDetail; }
int exp_index(Field f) { return f >= Field::Exp0 && f <= Field::Exp19 ? static_cast<int>(f) - static_cast<int>(Field::Exp0) : -1; }
int choice_index(const Experiment& e, const std::string& v) {
    for (std::size_t i = 0; i < e.choices.size(); ++i)
        if (v == e.choices[i]) return static_cast<int>(i);
    return -1;   // a value written by hand that is not in the list: shown as written
}

Str label_of(Field f) {
    return field_row(f).label;
}

// The help line of a focused row (loc.hpp Help*). Str::Count: the row has none (info rows, notes, unwired options).
Str help_of(Field f) {
    if (f >= Field::MapA && f <= Field::MapRThumb) return Str::HelpMap;
    if (exp_index(f) >= 0) return experiments()[static_cast<std::size_t>(exp_index(f))].help;
    return field_row(f).help;
}

// Cost chip, plain ASCII so it reads in high contrast without colour: +FPS faster, -GPU / -CPU costs that, Q quality only,
// = neutral, EXP experimental. Costs are estimates (SETTINGS_GFX_MATRIX.md), nothing is console-measured.
const char* chip_of(Field f) {
    if (exp_index(f) >= 0) return "EXP";
    return field_row(f).chip;
}

int round100(double x) { return static_cast<int>(std::lround(x * 100.0)); }

}  // namespace

// The A/B switches the console reads from ngb-env.txt (docs: tools/ngbtool/templates TEST-CHECKLIST.txt). Every key here
// is read by this build. Only Room reverb has a live path (the audio engine re-reads it on apply); the others are read
// once at launch (renderer open, kernel I/O config, audio setup), so they apply after a restart.
const std::vector<Experiment>& experiments() {
    static const std::vector<Experiment> v = {
        {"NGB_PGRAPH_STAGING_KEEP", Str::ExpStagingKeep, Str::HelpExpStagingKeep, {"", "1", "0"}, false},
        {"NGB_IO_SCENE", Str::ExpIoScene, Str::HelpExpIoScene, {"", "64", "0"}, false},
        {"NGB_IO_NONBLOCK", Str::ExpIoNonblock, Str::HelpExpIoNonblock, {"", "1", "0"}, false},
        {"NGB_PGRAPH_FSR_MOVIE", Str::ExpFsrMovie, Str::HelpExpFsrMovie, {"", "0", "1"}, false},
        {"NGB_PGRAPH_BUMPMAP", Str::ExpBumpmap, Str::HelpExpBumpmap, {"", "0", "1"}, false},
        {"NGB_PGRAPH_SHADOWS", Str::ExpShadows, Str::HelpExpShadows, {"", "map", "lit", "legacy"}, false},
        {"NGB_PGRAPH_DRAW_WAIT", Str::ExpDrawWait, Str::HelpExpDrawWait, {"", "all", "critical", "skip"}, false},
        {"NGB_RENDER_SPLIT", Str::ExpRenderSplit, Str::HelpExpRenderSplit, {"", "0", "1"}, false},
        {"NGB_APU_REVERB", Str::ExpReverb, Str::HelpExpReverb, {"", "1", "0"}, true},
        {"NGB_APU_SRC", Str::ExpSrc, Str::HelpExpSrc, {"", "sinc", "cubic", "linear"}, false},
        // F4 (#338): grace window in ms, 1..8 (above 8 clamps, 0/unset = off); configured once at launch.
        {"NGB_PACE_GRACE_MS", Str::ExpPaceGrace, Str::HelpExpPaceGrace, {"", "2", "4", "6", "8"}, false},
        // #339: adaptive spin-then-park for the device lock and the idle pusher; only "1" turns it on; read at boot (rt_boot.cpp).
        {"NGB_PUSHER_PARK", Str::ExpPusherPark, Str::HelpExpPusherPark, {"", "1"}, false},
        // RC13: the renderer for a test run, same key as the Renderer row's override. It wins over Settings > Graphics > Renderer
        // and skips the crash-loop guard; "Default" removes the line and the setting decides again. Read at launch.
        {"NGB_GFX_BACKEND", Str::ExpGfxBackend, Str::HelpExpGfxBackend, {"", "vulkan", "deko3d"}, false},
        // RC13 Ryu A/B (console visit): Off removes the lines; Guard clip = NGB_PGRAPH_GUARD_CLIP=8 (guard-band clip on the CPU);
        // CPU path control = NGB_PGRAPH_CPU_FF=1 + NGB_PGRAPH_GPU_VP=0 (every draw transformed on the CPU, no clip). Read at launch.
        {"GUARD_CLIP / CPU_FF+GPU_VP", Str::ExpRyuAb, Str::HelpExpRyuAb, {"", "Guard clip", "CPU path control"}, false},
        // RC13 console visit, everything from the menu: the self-test chain (the keys the chain reads). Off removes them; the chain also
        // removes them itself when it is done (main.cpp). Read at launch.
        {"NGB_SELFTEST", Str::ExpSelfTest, Str::HelpExpSelfTest, {"", "M0-M3", "M0-M1"}, false},
        // The forced deko3d fallback test: deko3d requested and its open forced to fail, so the next start must come up on Vulkan.
        // One launch only: main.cpp removes both lines once the open was attempted.
        {"NGB_GFX_DEKO3D_FAIL", Str::ExpDkFail, Str::HelpExpDkFail, {"", "One launch"}, false},
        // G5a shadow PCF shed (opt-in, read once at launch): a shadow draw smaller than 4096 pixels goes out with one compare instead of
        // the 2x2 PCF. Shown as Off / 4096 (the row is "grouped" only for that wording: one key).
        {"NGB_PGRAPH_SHADOW_PCF_MIN_PX", Str::ExpShadowPcf, Str::HelpExpShadowPcf, {"", "4096"}, false},
        // The scheduler's device-hold cap in ms (read at launch): Default = the build's own (5 ms); 2 ms and 0 ms (no hold) for the test.
        {"NGB_SCHED_DEVICE_HOLD_MS", Str::ExpDeviceHold, Str::HelpExpDeviceHold, {"", "2 ms", "0 ms"}, false},
        // Dyn-res cadence test (the flag is implemented by the dyn-res change; read at launch). Off removes the line, On writes 1.
        {"NGB_DYN_RES_CADENCE", Str::ExpDynResCadence, Str::HelpExpDynResCadence, {"", "1"}, false},
        // The founder's kill switch for the load caches that RC14 turns on by default (writable-folder cache, name-only listings,
        // container header keep): Off writes the three switches to 0, Default removes the lines so the build's defaults apply again.
        {"NGB_IO_WR_CACHE / FAST_LIST / HDR_KEEP", Str::ExpLoadCaches, Str::HelpExpLoadCaches, {"", "Off"}, false},
    };
    return v;
}

const std::vector<EnvSet>* grouped_sets(const Experiment& e) {
    static const std::vector<EnvSet> ryu = {
        {{"NGB_PGRAPH_GUARD_CLIP", ""}, {"NGB_PGRAPH_CPU_FF", ""}, {"NGB_PGRAPH_GPU_VP", ""}},
        {{"NGB_PGRAPH_GUARD_CLIP", "8"}, {"NGB_PGRAPH_CPU_FF", ""}, {"NGB_PGRAPH_GPU_VP", ""}},
        {{"NGB_PGRAPH_GUARD_CLIP", ""}, {"NGB_PGRAPH_CPU_FF", "1"}, {"NGB_PGRAPH_GPU_VP", "0"}}};
    static const std::vector<EnvSet> selftest = {
        {{"NGB_SELFTEST", ""}, {"NGB_SELFTEST_MODES", ""}, {"NGB_SELFTEST_FLIPS", ""}, {"NGB_SELFTEST_MODE_MS", ""}},
        {{"NGB_SELFTEST", "1"}, {"NGB_SELFTEST_MODES", "M0,M1,M2,M3"}, {"NGB_SELFTEST_FLIPS", "600,1500,3000,7000,12720,19440,21000"}, {"NGB_SELFTEST_MODE_MS", "480000"}},
        {{"NGB_SELFTEST", "1"}, {"NGB_SELFTEST_MODES", "M0,M1"}, {"NGB_SELFTEST_FLIPS", "600,1500,3000,7000,12720,19440,21000"}, {"NGB_SELFTEST_MODE_MS", "480000"}}};
    static const std::vector<EnvSet> dkfail = {
        {{"NGB_GFX_DEKO3D_FAIL", ""}},   // Off clears only the fail switch: a renderer override of the user's own stays
        {{"NGB_GFX_BACKEND", "deko3d"}, {"NGB_GFX_DEKO3D_FAIL", "1"}}};
    static const std::vector<EnvSet> pcf = {{{"NGB_PGRAPH_SHADOW_PCF_MIN_PX", ""}}, {{"NGB_PGRAPH_SHADOW_PCF_MIN_PX", "4096"}}};
    static const std::vector<EnvSet> hold = {{{"NGB_SCHED_DEVICE_HOLD_MS", ""}}, {{"NGB_SCHED_DEVICE_HOLD_MS", "2"}}, {{"NGB_SCHED_DEVICE_HOLD_MS", "0"}}};
    static const std::vector<EnvSet> caches = {
        {{"NGB_IO_WR_CACHE", ""}, {"NGB_IO_FAST_LIST", ""}, {"NGB_IO_HDR_KEEP", ""}},
        {{"NGB_IO_WR_CACHE", "0"}, {"NGB_IO_FAST_LIST", "0"}, {"NGB_IO_HDR_KEEP", "0"}}};
    static const std::vector<EnvSet> cadence = {{{"NGB_DYN_RES_CADENCE", ""}}, {{"NGB_DYN_RES_CADENCE", "1"}}};
    const std::string k = e.key;
    if (k == "NGB_DYN_RES_CADENCE") return &cadence;
    if (k == "NGB_IO_WR_CACHE / FAST_LIST / HDR_KEEP") return &caches;
    if (k == "NGB_SCHED_DEVICE_HOLD_MS") return &hold;
    if (k == "NGB_PGRAPH_SHADOW_PCF_MIN_PX") return &pcf;
    if (k == "GUARD_CLIP / CPU_FF+GPU_VP") return &ryu;
    if (k == "NGB_SELFTEST") return &selftest;
    if (k == "NGB_GFX_DEKO3D_FAIL") return &dkfail;
    return nullptr;
}

std::vector<std::pair<std::string, std::string>> experiment_writes(const Experiment& e, int choice) {
    std::vector<std::pair<std::string, std::string>> out;
    if (choice < 0 || choice >= static_cast<int>(e.choices.size())) return out;
    const std::vector<EnvSet>* g = grouped_sets(e);
    if (!g) {
        out.emplace_back(e.key, e.choices[static_cast<std::size_t>(choice)]);
        return out;
    }
    if (choice >= static_cast<int>(g->size())) return out;
    for (const auto& kv : (*g)[static_cast<std::size_t>(choice)]) out.emplace_back(kv.first, kv.second);
    return out;
}

std::string experiment_launch_value(const Experiment& e, const std::function<const char*(const char*)>& get) {
    const std::vector<EnvSet>* g = grouped_sets(e);
    if (!g) {
        const char* v = get(e.key);
        return v ? v : "";
    }
    for (std::size_t i = 1; i < g->size() && i < e.choices.size(); ++i) {
        bool all = true;
        for (const auto& kv : (*g)[i]) {
            if (!*kv.second) continue;   // a removal line says nothing about what must be set
            const char* v = get(kv.first);
            all = all && v && std::string(v) == kv.second;
        }
        if (all) return e.choices[i];
    }
    return std::string();
}

const char* page_name(Lang l, Page p) {
    static const Str ids[kPageCount] = {Str::PageGraphics, Str::PagePerformance, Str::PageInput,
                                        Str::PageGeneral, Str::PageCheats, Str::PageExperiments, Str::PageInfo, Str::PageSave};
    return tr(l, ids[static_cast<int>(p)]);
}

const std::vector<Menu::Slot>& Menu::slots() {
    static const std::vector<Slot> v = [] {
        std::vector<Slot> r;
        for (Field f : {Field::Language, Field::GameLanguage, Field::ProfileSelect, Field::PerfOverlay, Field::LargeText, Field::HighContrast,
                        Field::Layout, Field::DeadzoneLeft, Field::DeadzoneRight, Field::Rumble, Field::Hud,
                        Field::MasterVolume, Field::RoomReverb, Field::CameraSens, Field::InvertY, Field::FrameHud,
                        Field::Profiler, Field::OverclockRemember, Field::OverclockStored, Field::Renderer, Field::CheatsBlockSaves})
            r.push_back({f, 0});
        for (int i = 0; i < static_cast<int>(kMaxCheatRows); ++i) r.push_back({static_cast<Field>(static_cast<int>(Field::CheatRow0) + i), 0});
        for (int i = 0; i < kControlCount; ++i) r.push_back({static_cast<Field>(static_cast<int>(Field::MapA) + i), 0});
        for (int p = 0; p < 2; ++p)
            for (Field f : {Field::ResPreset, Field::ResScale, Field::Aniso, Field::Shadows, Field::Bloom,
                            Field::PostProcessing, Field::Widescreen, Field::FpsMode, Field::VSync, Field::Msaa,
                            Field::Upscaling, Field::MovieUpscaling, Field::Stable30, Field::Even30, Field::LowerDetail})
                r.push_back({f, p});
        return r;
    }();
    return v;
}

// One line per Field: kind min max step, the English label and help text, the cost chip. The golden of tests/overlay/golden/fields.txt
// pins what the per-field data is; the data may move between code and tables (audit R15) but never change by accident.
std::string describe_fields() {
    std::string out;
    for (int i = 0; i < static_cast<int>(Field::Count); ++i) {
        const Field f = static_cast<Field>(i);
        const Meta m = meta_of(f);
        const Str l = label_of(f), h = help_of(f);
        char b[64];
        std::snprintf(b, sizeof b, "%d k=%d %d..%d/%d |", i, static_cast<int>(m.kind), m.min, m.max, m.step);
        out += b;
        out += l == Str::Count ? "-" : tr(Lang::En, l);
        out += "|";
        out += h == Str::Count ? "-" : tr(Lang::En, h);
        out += "|";
        out += chip_of(f);
        out += "\n";
    }
    return out;
}

Menu::Menu(const Settings& loaded, OperationMode mode, Lang sys)
    : saved_(loaded), working_(loaded), applied_(loaded), mode_(mode), system_lang_(sys) {
    editing_ = active_profile();
    launch_renderer_ = loaded.general.renderer;
}

int Menu::active_profile() const { return &profile_for(applied_, mode_) == &applied_.docked ? 0 : 1; }
Lang Menu::lang() const { return lang_from_code(working_.general.language, system_lang_); }

int Menu::language_index() const {
    for (std::size_t i = 0; i < caps.languages.size(); ++i)
        if (caps.languages[i] == working_.general.language) return static_cast<int>(i);
    return -1;
}

int Menu::get(const Settings& s, Slot sl) const {
    if (const int ci = cheat_index(sl.f); ci >= 0)
        return ci < static_cast<int>(cheat_rows_.size()) && rows_has(s.cheats.rows, cheat_rows_[static_cast<std::size_t>(ci)].id) ? 1 : 0;
    const GraphicsProfile& g = sl.prof == 0 ? s.docked : s.handheld;
    switch (sl.f) {
        case Field::Language: {
            for (std::size_t i = 0; i < caps.languages.size(); ++i)
                if (caps.languages[i] == s.general.language) return static_cast<int>(i);
            return -1;
        }
        case Field::GameLanguage: return static_cast<int>(s.general.game_language);
        case Field::Renderer: return static_cast<int>(s.general.renderer);
        case Field::CheatsBlockSaves: return s.cheats.block_saves ? 1 : 0;
        case Field::ProfileSelect: return static_cast<int>(s.general.profile_select);
        case Field::PerfOverlay: return s.general.performance_overlay;
        case Field::LargeText: return s.general.overlay_large_text;
        case Field::HighContrast: return s.general.overlay_high_contrast;
        case Field::Layout: return static_cast<int>(s.input.layout_preset);
        case Field::FrameHud: return s.general.frame_time_hud;
        case Field::Profiler: return s.general.profile;
        case Field::OverclockRemember: return s.overclock.remember;
        case Field::OverclockStored: return static_cast<int>(s.overclock.profile);
        case Field::DeadzoneLeft: return round100(s.input.deadzone_left);
        case Field::DeadzoneRight: return round100(s.input.deadzone_right);
        case Field::Rumble: return s.input.rumble_strength;
        case Field::Hud: return s.general.hud;
        case Field::MasterVolume: return s.audio.master_volume;
        case Field::RoomReverb: return s.audio.room_reverb ? 1 : 0;
        case Field::CameraSens: return s.input.camera_sensitivity;
        case Field::InvertY: return s.input.invert_camera_y;
        case Field::MapA: case Field::MapB: case Field::MapX: case Field::MapY: case Field::MapBlack: case Field::MapWhite:
        case Field::MapStart: case Field::MapBack: case Field::MapLT: case Field::MapRT: case Field::MapLThumb: case Field::MapRThumb:
            return static_cast<int>(s.input.custom[map_input(sl.f)]);
        case Field::ResPreset: return static_cast<int>(g.resolution_preset);
        case Field::ResScale: return round100(g.resolution_scale);
        case Field::Aniso: {
            for (int i = 0; i < 5; ++i) if (kAniso[i] == g.anisotropic) return i;
            return 2;
        }
        case Field::Shadows: return g.shadow_quality != ShadowQuality::Off;   // on: real shadow maps (one level today)
        case Field::Bloom: return g.bloom;
        case Field::PostProcessing: return g.post_processing;
        case Field::Widescreen: return g.widescreen;
        case Field::FpsMode: return static_cast<int>(g.fps_mode);
        case Field::VSync: return g.vsync;
        case Field::Msaa: return static_cast<int>(g.msaa);
        case Field::Upscaling: return g.upscaling;
        case Field::MovieUpscaling: return g.movie_upscaling;
        case Field::Stable30: return g.stable30;
        case Field::Even30: return g.even30;
        case Field::LowerDetail: return g.lower_detail;
        default: return 0;
    }
}

void Menu::put(Settings& s, Slot sl, int v) const {
    if (const int ci = cheat_index(sl.f); ci >= 0) {
        if (ci < static_cast<int>(cheat_rows_.size())) s.cheats.rows = rows_set(s.cheats.rows, cheat_rows_[static_cast<std::size_t>(ci)].id, v != 0);
        return;
    }
    GraphicsProfile& g = sl.prof == 0 ? s.docked : s.handheld;
    switch (sl.f) {
        case Field::Language:
            if (v >= 0 && v < static_cast<int>(caps.languages.size())) s.general.language = caps.languages[v];
            break;
        case Field::GameLanguage: s.general.game_language = static_cast<ngb::settings::GameLanguage>(v); break;
        case Field::Renderer: s.general.renderer = static_cast<ngb::settings::RendererBackend>(v); break;
        case Field::CheatsBlockSaves: s.cheats.block_saves = v != 0; break;
        case Field::ProfileSelect: s.general.profile_select = static_cast<ProfileSelect>(v); break;
        case Field::PerfOverlay: s.general.performance_overlay = v != 0; break;
        case Field::LargeText: s.general.overlay_large_text = v != 0; break;
        case Field::HighContrast: s.general.overlay_high_contrast = v != 0; break;
        case Field::Layout:
            s.input.layout_preset = static_cast<ControllerPreset>(std::clamp(v, 0, 3));
            s.input.layout = s.input.layout_preset == ControllerPreset::Switch ? ControllerLayout::NintendoLabel : ControllerLayout::XboxPosition;
            break;
        case Field::FrameHud: s.general.frame_time_hud = v != 0; break;
        case Field::Profiler: s.general.profile = v != 0; break;
        case Field::OverclockRemember: s.overclock.remember = v != 0; if (!s.overclock.remember) s.overclock.profile = OverclockProfile::Off; break;
        case Field::OverclockStored: s.overclock.profile = static_cast<OverclockProfile>(std::clamp(v, 0, 3)); break;
        case Field::MapA: case Field::MapB: case Field::MapX: case Field::MapY: case Field::MapBlack: case Field::MapWhite:
        case Field::MapStart: case Field::MapBack: case Field::MapLT: case Field::MapRT: case Field::MapLThumb: case Field::MapRThumb:
            assign_control(s.input.custom, map_input(sl.f), static_cast<SwitchButton>(std::clamp(v, 0, kControlCount - 1)));
            break;
        case Field::DeadzoneLeft: s.input.deadzone_left = v / 100.0; break;
        case Field::DeadzoneRight: s.input.deadzone_right = v / 100.0; break;
        case Field::Rumble: s.input.rumble_strength = v; break;
        case Field::Hud: s.general.hud = v != 0; break;
        case Field::MasterVolume: s.audio.master_volume = v; break;
        case Field::RoomReverb: s.audio.room_reverb = v != 0; break;
        case Field::CameraSens: s.input.camera_sensitivity = v; break;
        case Field::InvertY: s.input.invert_camera_y = v != 0; break;
        case Field::ResPreset: g.resolution_preset = static_cast<ResolutionPreset>(v); break;
        case Field::ResScale: g.resolution_scale = v / 100.0; break;
        case Field::Aniso: g.anisotropic = kAniso[std::clamp(v, 0, 4)]; break;
        case Field::Shadows:
            // Off, or on at the level the Balanced preset stores for the profile (a level already on is kept).
            if (v == 0) g.shadow_quality = ShadowQuality::Off;
            else if (g.shadow_quality == ShadowQuality::Off) g.shadow_quality = sl.prof == 0 ? ShadowQuality::Medium : ShadowQuality::Low;
            break;
        case Field::Bloom: g.bloom = v != 0; break;
        case Field::PostProcessing: g.post_processing = v != 0; break;
        case Field::Widescreen: g.widescreen = v != 0; break;
        case Field::FpsMode: g.fps_mode = static_cast<FpsMode>(std::clamp(v, 0, 2)); break;
        case Field::VSync: g.vsync = v != 0; break;
        case Field::Msaa: g.msaa = static_cast<MsaaMode>(std::clamp(v, 0, 2)); break;
        case Field::Upscaling: g.upscaling = v != 0; break;
        case Field::MovieUpscaling: g.movie_upscaling = v != 0; break;
        case Field::Stable30: g.stable30 = v != 0; break;
        case Field::Even30: g.even30 = v != 0; break;
        case Field::LowerDetail: g.lower_detail = v != 0; break;
        default: break;
    }
}

bool Menu::is_unwired(Field f) {
    switch (f) {
        case Field::VSync: case Field::Bloom: case Field::PostProcessing: case Field::LowerDetail: case Field::Hud:
            return true;
        default: return false;
    }
}

ApplyPolicy Menu::policy_of(Slot sl) const {
    if (is_profile_field(sl.f) && sl.prof != active_profile()) return ApplyPolicy::Inactive;
    switch (sl.f) {
        case Field::GameLanguage: return ApplyPolicy::Later;  // the game reads XC_LANGUAGE once at boot
        case Field::Renderer: return ApplyPolicy::Later;      // the backend opens once at launch
        case Field::Language: return ApplyPolicy::Later;  // the game's own text; the overlay itself follows at once
        case Field::Profiler: return ApplyPolicy::Later;  // the sampler starts at launch (switch/boot/main.cpp)
        case Field::Aniso: return caps.aniso_live ? ApplyPolicy::Immediate : ApplyPolicy::Later;
        case Field::Shadows: return caps.shadows_live ? ApplyPolicy::Immediate : ApplyPolicy::Later;
        case Field::Widescreen: return caps.widescreen_live ? ApplyPolicy::Immediate : ApplyPolicy::Later;
        case Field::Msaa: return caps.msaa_live ? ApplyPolicy::Immediate : ApplyPolicy::Later;
        default: return ApplyPolicy::Immediate;
    }
}

bool Menu::is_risky(Field f) const {
    return f == Field::ResPreset || f == Field::ResScale || f == Field::FpsMode || f == Field::VSync;
}

void Menu::say(Str id, const std::string& arg) {
    status_ = tr_fmt(lang(), id, {arg});
    status_left_ms_ = 4000;
}

void Menu::commit(const Snapshot& before) {
    bool applied_changed = false, risky = false;
    for (const Slot& sl : slots()) {
        int w = get(working_, sl);
        if (w == get(before.working, sl)) continue;
        ApplyPolicy p = policy_of(sl);
        if (p != ApplyPolicy::Later) {
            if (get(applied_, sl) != w) {
                put(applied_, sl, w);
                applied_changed = true;
            }
            if (p == ApplyPolicy::Immediate && is_risky(sl.f)) {
                // a scale step only asks when it raises the internal height above 1080 (a heavy load), so walking the
                // scale up through 0.5-2.25 does not pop the dialog on every press
                const int prev = get(before.working, sl);
                if (sl.f != Field::ResScale || (w > prev && w * 480 > 108000)) risky = true;
            }
        }
    }
    if (applied_changed && hooks.apply) hooks.apply(applied_);
    if (risky && !confirm_active_) {
        confirm_active_ = true;
        confirm_left_ms_ = confirm_ms;
        confirm_before_ = before;
    } else if (risky) {
        confirm_left_ms_ = confirm_ms;  // another risky edit: restart the timer, keep the first snapshot
    }
}

void Menu::revert_confirm() {
    working_ = confirm_before_.working;
    applied_ = confirm_before_.applied;
    confirm_active_ = false;
    if (hooks.apply) hooks.apply(applied_);
    say(Str::StatusReverted);
}

QualityPreset Menu::quality_preset(int profile) const {
    return detect_quality_preset(profile == 0 ? working_.docked : working_.handheld, profile == 0, caps.two_tick);
}

void Menu::set_value(Field f, int v) {
    Meta m = meta_of(f);
    if (m.kind == ItemKind::Action || m.kind == ItemKind::Info) return;
    if (f == Field::Quality) {
        if (v < 0 || v >= kQualityPresetCount - 1) return;   // Custom is only ever detected, never chosen
        if (v == static_cast<int>(QualityPreset::Enhanced) && !headroom_) { say(Str::StatusEnhancedLocked); return; }
        Snapshot before = snap();
        apply_quality_preset(editing_ == 0 ? working_.docked : working_.handheld, static_cast<QualityPreset>(v), editing_ == 0, caps.two_tick);
        commit(before);
        return;
    }
    if (f == Field::Overclock) { select_overclock(v); return; }
    if (f == Field::CheatsMaster) {
        if (!hooks.cheat_master) { say(Str::StatusCheatsUnavailable); return; }
        const bool want = v != 0;
        if (want == cheats_master_) return;
        const bool all = hooks.cheat_master(want);
        cheats_master_ = want;
        if (!all) say(Str::StatusCheatFailed);
        return;
    }
    if (exp_index(f) >= 0) {
        const int i = exp_index(f);
        if (i >= static_cast<int>(experiments().size()) || v < 0 || v >= static_cast<int>(experiments()[i].choices.size())) return;
        if (v != choice_index(experiments()[i], experiment_value(i))) choose_experiment(i, v);
        return;
    }
    if (f == Field::OverclockRemember) {
        // Remember on: the file keeps the profile in force now (Off if none); off: the file keeps nothing.
        Snapshot before = snap();
        working_.overclock.remember = v != 0;
        working_.overclock.profile = v != 0 ? oc_active_ : OverclockProfile::Off;
        commit(before);
        return;
    }
    if (f == Field::EditProfile) {
        editing_ = v ? 1 : 0;
        editing_follows_mode_ = false;
        return;
    }
    if (f == Field::Language) {
        v = std::clamp(v, 0, std::max(0, static_cast<int>(caps.languages.size()) - 1));
    } else {
        v = std::clamp(v, m.min, m.max);
    }
    if (f == Field::FpsMode && !fps_choice_available(v)) return;
    // FSR1 is a Performance-preset option (supervisor, rc11): the row is greyed out on every other preset.
    if (f == Field::Upscaling && quality_preset(editing_) != QualityPreset::Performance) return;
    Snapshot before = snap();
    put(working_, Slot{f, is_profile_field(f) ? editing_ : 0}, v);
    commit(before);
    if (const int ci = cheat_index(f); ci >= 0 && cheats_master_ && hooks.cheat_row) {   // a row changes the game at once
        if (!hooks.cheat_row(ci, v != 0)) {
            put(working_, Slot{f, 0}, 0);   // it could not apply: back to off, with a note
            say(Str::StatusCheatFailed);
        }
    } else if (ci >= 0 && !cheats_master_ && hooks.cheat_row) {
        hooks.cheat_row(ci, v != 0);   // recorded as a wish only
    }
    if (f == Field::Renderer) say(Str::StatusRendererRestart);   // the backend opens once at launch: save, then restart the game
}

int Menu::value_of(Field f) const {
    if (f == Field::Overclock) return static_cast<int>(oc_active_);
    if (f == Field::CheatsMaster) return cheats_master_ ? 1 : 0;
    if (exp_index(f) >= 0)
        return exp_index(f) < static_cast<int>(experiments().size()) ? choice_index(experiments()[exp_index(f)], experiment_value(exp_index(f))) : -1;
    if (f == Field::EditProfile) return editing_;
    if (f == Field::Quality) return static_cast<int>(quality_preset(editing_));
    return get(working_, Slot{f, is_profile_field(f) ? editing_ : 0});
}

void Menu::select_overclock(int v) {
    const OverclockProfile p = static_cast<OverclockProfile>(std::clamp(v, 0, 3));
    if (p == oc_active_) return;
    if (!hooks.overclock) {
        if (p == OverclockProfile::Off) { oc_active_ = p; return; }
        say(Str::StatusUnavailable);
        return;
    }
    std::string err;
    if (!hooks.overclock(p, &err)) {
        say(Str::StatusOcFailed, err);
        return;
    }
    oc_active_ = p;
    if (working_.overclock.remember) {
        Snapshot before = snap();
        working_.overclock.profile = p;
        commit(before);
    }
    if (p == OverclockProfile::Off) say(Str::StatusOcOff);
    else if (!oc_status_.empty()) { status_ = oc_status_; status_left_ms_ = 6000; }   // "overclock active: CPU x MHz, GPU y MHz" from the read-back
    else say(Str::StatusOcApplied, tr(lang(), p == OverclockProfile::Mild ? Str::OcMild : p == OverclockProfile::Boosted ? Str::OcBoosted : Str::OcHigh));
}

void Menu::overclock_released() {
    if (oc_active_ == OverclockProfile::Off) return;
    oc_active_ = OverclockProfile::Off;
    say(Str::StatusOcReleased);
}

FpsChoice Menu::fps_choice(int profile) const {
    return static_cast<FpsChoice>(get(working_, Slot{Field::FpsMode, profile}));
}

bool Menu::fps_choice_available(int c) const { return c != static_cast<int>(FpsChoice::TwoTick30) || caps.two_tick; }

void Menu::set_experiment_values(const std::vector<std::string>& v) {
    exp_launch_.assign(experiments().size(), std::string());
    for (std::size_t i = 0; i < exp_launch_.size() && i < v.size(); ++i) exp_launch_[i] = v[i];
    exp_value_ = exp_launch_;
}

const std::string& Menu::experiment_value(int i) const {
    static const std::string none;
    return i >= 0 && i < static_cast<int>(exp_value_.size()) ? exp_value_[static_cast<std::size_t>(i)] : none;
}

int Menu::experiments_restart_count() const {
    int n = 0;
    for (std::size_t i = 0; i < exp_value_.size() && i < experiments().size(); ++i)
        if (!experiments()[i].live && exp_value_[i] != exp_launch_[i]) ++n;
    return n;
}

void Menu::step_experiment(int i, int dir) {
    if (i < 0 || i >= static_cast<int>(experiments().size())) return;
    const Experiment& e = experiments()[static_cast<std::size_t>(i)];
    const int n = static_cast<int>(e.choices.size());
    const int cur = choice_index(e, experiment_value(i));
    choose_experiment(i, cur < 0 ? (dir > 0 ? 0 : n - 1) : ((cur + dir) % n + n) % n);
}

void Menu::choose_experiment(int i, int next) {
    if (i < 0 || i >= static_cast<int>(experiments().size()) || !hooks.experiment) return;
    if (exp_value_.size() != experiments().size()) set_experiment_values({});
    const Experiment& e = experiments()[static_cast<std::size_t>(i)];
    if (next < 0 || next >= static_cast<int>(e.choices.size())) return;
    const std::string value = e.choices[static_cast<std::size_t>(next)];
    std::string err;
    for (const auto& kv : experiment_writes(e, next)) {   // one line, or every line of a grouped row
        if (!hooks.experiment(kv.first, kv.second, e.live, &err)) {
            say(Str::StatusExpFailed, err);
            return;
        }
    }
    exp_value_[static_cast<std::size_t>(i)] = value;
    say(e.live ? Str::StatusExpLive : Str::StatusExpLater);
}

void Menu::step(Field f, int dir) {
    if (exp_index(f) >= 0) { step_experiment(exp_index(f), dir); return; }
    Meta m = meta_of(f);
    int cur = value_of(f);
    if (f == Field::Quality) {
        // Performance..Enhanced in a ring; Custom is skipped, Enhanced is skipped (with a note) until headroom is proven.
        int v = cur == static_cast<int>(QualityPreset::Custom) ? (dir > 0 ? -1 : 4) : cur;
        for (int tries = 0; tries < 4; ++tries) {
            v = ((v + dir) % 4 + 4) % 4;
            if (v != static_cast<int>(QualityPreset::Enhanced) || headroom_) break;
        }
        if (v == static_cast<int>(QualityPreset::Enhanced) && !headroom_) { say(Str::StatusEnhancedLocked); return; }
        set_value(f, v);
        return;
    }
    if (m.kind == ItemKind::Toggle) {
        set_value(f, cur ? 0 : 1);
    } else if (m.kind == ItemKind::Choice) {
        int count = f == Field::Language ? static_cast<int>(caps.languages.size()) : m.max + 1;
        if (count <= 0) return;
        int v = cur;
        for (int tries = 0; tries < count; ++tries) {
            v = ((v + dir) % count + count) % count;
            if (f != Field::FpsMode || fps_choice_available(v)) break;
        }
        set_value(f, v);
    } else if (m.kind == ItemKind::Number) {
        // all numeric ranges are non-negative; off-grid values (hand-edited file) snap to the next grid point
        int v = dir > 0 ? (cur / m.step + 1) * m.step : (cur % m.step == 0 ? cur - m.step : (cur / m.step) * m.step);
        set_value(f, std::clamp(v, m.min, m.max));
    }
}

void Menu::reset_field(Field f) {
    if (f == Field::EditProfile) { editing_ = active_profile(); editing_follows_mode_ = true; return; }
    if (f == Field::Quality) { set_value(f, static_cast<int>(QualityPreset::Balanced)); return; }
    if (f == Field::Overclock) { set_value(f, 0); return; }
    if (exp_index(f) >= 0) { set_value(f, 0); return; }   // Default: the key leaves ngb-env.txt
    Meta m = meta_of(f);
    if (m.kind == ItemKind::Action || m.kind == ItemKind::Info) return;
    Settings d;
    int prof = is_profile_field(f) ? editing_ : 0;
    Snapshot before = snap();
    put(working_, Slot{f, prof}, get(d, Slot{f, prof}));
    commit(before);
}

std::vector<Field> Menu::page_fields(Page p) const {
    std::vector<Field> all = page_fields_all(p);
    if (caps.show_unwired_options) return all;
    all.erase(std::remove_if(all.begin(), all.end(), [](Field f) { return is_unwired(f); }), all.end());
    return all;
}

std::vector<Field> Menu::page_fields_all(Page p) const {
    switch (p) {
        case Page::Graphics:
        {
            std::vector<Field> v = {Field::EditProfile, Field::Quality};
            const QualityPreset q = quality_preset(editing_);
            if (q == QualityPreset::Enhanced || (q == QualityPreset::Performance && !caps.two_tick)) v.push_back(Field::QualityNote);
            for (Field f : {Field::ResPreset, Field::ResScale, Field::Aniso, Field::Shadows, Field::Bloom, Field::PostProcessing,
                            Field::Widescreen, Field::Msaa, Field::Upscaling, Field::MovieUpscaling, Field::Stable30, Field::Even30, Field::LowerDetail,
                            Field::Hud})
                v.push_back(f);
            if (caps.renderer_choice) v.push_back(Field::Renderer);
            // the row that applies it: only while the choice differs from what this launch opened
            if (caps.renderer_choice && hooks.restart_request && working_.general.renderer != launch_renderer_) v.push_back(Field::ActRestart);
            return v;
        }
        case Page::Performance: {
            std::vector<Field> v = {Field::EditProfile, Field::FpsMode, Field::VSync, Field::PerfOverlay, Field::FrameHud,
                                    Field::Overclock, Field::OcDesc, Field::OcWarn1, Field::OcWarn2, Field::OverclockRemember};
            if (working_.overclock.remember && working_.overclock.profile != OverclockProfile::Off) v.push_back(Field::OcNote);
            return v;
        }
        case Page::Input: {
            std::vector<Field> v = {Field::Layout, Field::Diagram0, Field::Diagram1, Field::Diagram2};
            if (working_.input.layout_preset == ControllerPreset::Custom) {
                for (int i = 0; i < kControlCount; ++i) v.push_back(static_cast<Field>(static_cast<int>(Field::MapA) + i));
                v.push_back(Field::ActResetCustom);
            }
            for (Field f : {Field::DeadzoneLeft, Field::DeadzoneRight, Field::Rumble, Field::CameraSens, Field::InvertY}) v.push_back(f);
            return v;
        }
        case Page::General:
            return {Field::Language, Field::GameLanguage, Field::ProfileSelect, Field::MasterVolume, Field::RoomReverb,
                    Field::LargeText, Field::HighContrast, Field::Profiler};
        case Page::Cheats: {
            if (!cheats_ack_) return {Field::CheatsNote1, Field::CheatsNote2, Field::CheatsNote3, Field::CheatsAck};
            std::vector<Field> v = {Field::CheatsMaster, Field::CheatsBlockSaves};
            if (cheat_rows_.empty()) v.push_back(Field::CheatsNone);
            for (std::size_t i = 0; i < cheat_rows_.size(); ++i) v.push_back(static_cast<Field>(static_cast<int>(Field::CheatRow0) + static_cast<int>(i)));
            return v;
        }
        case Page::Experiments: {
            std::vector<Field> v = {Field::ExpIntro};
            for (int i = 0; i < static_cast<int>(experiments().size()) && i < kMaxExperiments; ++i)
                v.push_back(static_cast<Field>(static_cast<int>(Field::Exp0) + i));
            if (experiments_restart_count() > 0) v.push_back(Field::ExpRestart);
            if (hooks.capture_frame) v.push_back(Field::ActCaptureFrame);
            if (hooks.export_logs) v.push_back(Field::ActExportLogs);
            if (hooks.replay_check) v.push_back(Field::ActReplayCheck);
            if (hooks.probe_check) v.push_back(Field::ActProbeCheck);
            return v;
        }
        case Page::Save: {
            std::vector<Field> v = {Field::ActSave, Field::ActApply, Field::ActDiscard, Field::ActResetPage, Field::ActResetAll};
            if (diag_.newer_than_supported) v.insert(v.begin() + 1, Field::ActOverwrite);
            if (hooks.exit_request) v.push_back(Field::ActExit);
            return v;
        }
        default: return {};
    }
}

bool Menu::field_changed(Field f) const {
    if (exp_index(f) >= 0) return experiment_value(exp_index(f)) != (exp_index(f) < static_cast<int>(exp_launch_.size()) ? exp_launch_[static_cast<std::size_t>(exp_index(f))] : std::string());
    if (f == Field::EditProfile || f == Field::Overclock || meta_of(f).kind == ItemKind::Action || meta_of(f).kind == ItemKind::Info) return false;
    Slot sl{f, is_profile_field(f) ? editing_ : 0};
    return get(working_, sl) != get(saved_, sl);
}

bool Menu::dirty() const {
    for (const Slot& sl : slots())
        if (get(working_, sl) != get(saved_, sl)) return true;
    return false;
}

bool Menu::page_dirty(Page p) const {
    if (p == Page::Performance && get(working_, Slot{Field::OverclockStored, 0}) != get(saved_, Slot{Field::OverclockStored, 0})) return true;
    for (Field f : page_fields(p)) {
        Meta m = meta_of(f);
        if (m.kind == ItemKind::Action || m.kind == ItemKind::Info || f == Field::EditProfile) continue;
        for (int prof = 0; prof < (is_profile_field(f) ? 2 : 1); ++prof) {
            Slot sl{f, prof};
            if (get(working_, sl) != get(saved_, sl)) return true;
        }
    }
    return false;
}

int Menu::pending_count() const {
    int n = 0;
    for (const Slot& sl : slots())
        if (get(working_, sl) != get(applied_, sl)) ++n;
    return n;
}

std::vector<ItemView> Menu::items(Page p) const {
    std::vector<ItemView> out;
    const Lang L = lang();
    if (p == Page::Info) {
        auto row = [&](const std::string& label, const std::string& value) {
            ItemView v;
            v.field = Field::Info; v.kind = ItemKind::Info; v.policy = ApplyPolicy::ReadOnly;
            v.label = label; v.value = value;
            out.push_back(v);
        };
        ResolvedGraphics r = resolve(applied_, mode_);
        row(tr(L, Str::InfoMode), tr(L, mode_ == OperationMode::Docked ? Str::InfoDocked : Str::InfoHandheld));
        if (eff_rows_.empty()) {
            row(tr(L, Str::InfoRender), std::to_string(r.render_width) + "x" + std::to_string(r.render_height));
            row(tr(L, Str::InfoOutput), std::to_string(r.output_width) + "x" + std::to_string(r.output_height));
        } else {
            for (const auto& e : eff_rows_) row(e.first, e.second);
        }
        // rc10.1: the game logic runs at 60 Hz; the game-speed controller (ADR 0040) holds 60 where the scene is light enough and
        // drops to the exact 30 lock (two ticks a frame, still full speed) where it is not. The 2-tick option always locks 30.
        // The explanation goes on a row of its own: the label column has room for it, the value column does not.
        // "30 (no CPU saving)" (Present30) shows every second frame (swap interval 2) while the controller still runs the game
        // logic as at 60: the screen never goes above 30, so the 60 / 30 text would be wrong there.
        const FpsMode fm = profile_for(applied_, mode_).fps_mode;
        const Str speed = fm == FpsMode::TwoTick30 ? Str::InfoGameSpeedLock : fm == FpsMode::Present30 ? Str::InfoGameSpeedCap : Str::InfoGameSpeedAuto;
        const Str why = fm == FpsMode::TwoTick30 ? Str::InfoGameSpeedLockWhy
                      : fm == FpsMode::Present30 ? Str::InfoGameSpeedCapWhy : Str::InfoGameSpeedAutoWhy;
        row(tr(L, Str::InfoGameSpeed), tr(L, speed));
        row(tr(L, why), "");
        row(tr(L, Str::InfoClocks), !oc_status_.empty() ? oc_status_
                                    : oc_active_ == OverclockProfile::Off ? std::string(tr(L, Str::InfoStock))
                                                                          : tr_fmt(L, Str::InfoOverclockOn, {to_string(oc_active_)}));
        if (!ext_held_.empty()) row(tr(L, Str::InfoClockMgr), tr_fmt(L, Str::InfoClockMgrHeld, {ext_who_, ext_held_}));
        row(tr(L, Str::InfoAudioOut), tr(L, Str::InfoStereo));
        row(tr(L, Str::InfoPending), std::to_string(pending_count()));
        row(tr(L, Str::InfoUnsaved), tr(L, dirty() ? Str::On : Str::Off));
        if (!diag_.error.empty()) row(tr(L, Str::InfoError), diag_.error);
        row(tr(L, Str::InfoWarnings), diag_.warnings.empty() ? tr(L, Str::InfoNone) : std::to_string(diag_.warnings.size()));
        for (std::size_t i = 0; i < diag_.warnings.size(); ++i) {
            row(diag_.warnings[i], "");
            out.back().info_index = static_cast<int>(i);
        }
        return out;
    }
    for (Field f : page_fields(p)) {
        ItemView v;
        Meta m = meta_of(f);
        v.field = f; v.kind = m.kind;
        v.label = tr(L, f == Field::ActExit && exit_armed_ ? Str::ExitConfirm : label_of(f));
        if (const Str hs = help_of(f); hs != Str::Count) v.help = tr(L, hs);
        v.chip = chip_of(f);
        const bool pf = is_profile_field(f);
        Slot sl{f, pf ? editing_ : 0};
        v.policy = (m.kind == ItemKind::Action || f == Field::EditProfile) ? ApplyPolicy::Local : policy_of(sl);
        if (f == Field::Quality) v.policy = editing_ != active_profile() ? ApplyPolicy::Inactive : ApplyPolicy::Immediate;
        v.changed = field_changed(f);
        const int cur = value_of(f);
        auto onoff = [&](int x) { return std::string(tr(L, x ? Str::On : Str::Off)); };
        switch (f) {
            case Field::EditProfile:
                v.value = tr(L, editing_ == 0 ? Str::ProfileDocked : Str::ProfileHandheld);
                v.can_dec = v.can_inc = true;
                break;
            case Field::Language: {
                const std::string code = cur >= 0 ? caps.languages[cur] : working_.general.language;
                v.value = code == "auto" ? tr(L, Str::LangAuto) : code == "en" ? tr(L, Str::LangEn)
                        : code == "es" ? tr(L, Str::LangEs) : code;
                v.can_dec = v.can_inc = caps.languages.size() > 1;
                break;
            }
            case Field::Renderer:
                v.value = tr(L, cur == 1 ? Str::RendererDeko3d : Str::RendererVulkan);
                v.can_dec = v.can_inc = true;
                break;
            case Field::GameLanguage:
                v.value = tr(L, static_cast<Str>(static_cast<int>(Str::GameLangAuto) + cur));
                v.can_dec = v.can_inc = true;
                break;
            case Field::ProfileSelect:
                v.value = cur == 0 ? tr(L, Str::ProfileAuto) : cur == 1 ? tr(L, Str::ProfileHandheld) : tr(L, Str::ProfileDocked);
                v.can_dec = v.can_inc = true;
                break;
            case Field::Layout: {
                static const Str ids[4] = {Str::LayoutNintendo, Str::LayoutXbox, Str::LayoutClassic, Str::LayoutCustom};
                v.value = tr(L, ids[std::clamp(cur, 0, 3)]);
                v.can_dec = v.can_inc = true;
                break;
            }
            case Field::Diagram0: case Field::Diagram1: case Field::Diagram2: {
                const int k = static_cast<int>(f) - static_cast<int>(Field::Diagram0);
                static const Str ids[3] = {Str::DiagFace, Str::DiagShoulder, Str::DiagSystem};
                v.label = tr(L, ids[k]);
                v.value = control_diagram(effective_control_map(working_.input))[static_cast<std::size_t>(k)];
                v.kind = ItemKind::Info; v.policy = ApplyPolicy::ReadOnly; v.focusable = false;
                break;
            }
            case Field::MapA: case Field::MapB: case Field::MapX: case Field::MapY: case Field::MapBlack: case Field::MapWhite:
            case Field::MapStart: case Field::MapBack: case Field::MapLT: case Field::MapRT: case Field::MapLThumb: case Field::MapRThumb: {
                v.label = tr_fmt(L, Str::MapLabel, {kXboxLabel[static_cast<int>(map_input(f))]});
                v.value = kSwitchLabel[std::clamp(cur, 0, kControlCount - 1)];
                v.can_dec = v.can_inc = true;
                break;
            }
            case Field::Quality: {
                static const Str ids[5] = {Str::QualityPerformance, Str::QualityBalanced, Str::QualityQuality, Str::QualityEnhanced, Str::QualityCustom};
                v.value = tr(L, ids[std::clamp(cur, 0, 4)]);
                v.can_dec = v.can_inc = true;
                break;
            }
            case Field::Overclock: {
                static const Str ids[4] = {Str::OcOff, Str::OcMild, Str::OcBoosted, Str::OcHigh};
                v.value = tr(L, ids[std::clamp(cur, 0, 3)]);
                v.can_dec = v.can_inc = true;
                v.policy = ApplyPolicy::Immediate;
                v.changed = false;
                break;
            }
            case Field::OcDesc:   // what the profile in force (or the one a press would pick next) does, from the table
                v.label = ngb::platform::overclock_description(oc_active_, mode_ == OperationMode::Docked);
                v.kind = ItemKind::Info; v.policy = ApplyPolicy::ReadOnly; v.focusable = false;
                break;
            case Field::OcWarn1: case Field::OcWarn2:
                v.label = tr(L, f == Field::OcWarn1 ? Str::OcWarn1 : Str::OcWarn2);
                v.kind = ItemKind::Info; v.policy = ApplyPolicy::ReadOnly; v.focusable = false;
                break;
            case Field::OcNote:
                v.label = tr_fmt(L, Str::OcRemembered, {to_string(working_.overclock.profile)});
                v.kind = ItemKind::Info; v.policy = ApplyPolicy::ReadOnly; v.focusable = false;
                break;
            case Field::Exp0: case Field::Exp1: case Field::Exp2: case Field::Exp3: case Field::Exp4: case Field::Exp5:
            case Field::Exp6: case Field::Exp7: case Field::Exp8: case Field::Exp9: case Field::Exp10: case Field::Exp11: case Field::Exp12: case Field::Exp13: case Field::Exp14: case Field::Exp15: case Field::Exp16: case Field::Exp17: case Field::Exp18: case Field::Exp19: {
                const Experiment& e = experiments()[static_cast<std::size_t>(exp_index(f))];
                const std::string& val = experiment_value(exp_index(f));
                v.label = std::string(tr(L, e.label)) + " (" + e.key + ")";
                v.value = val.empty() ? tr(L, grouped_sets(e) && std::string(e.key) != "NGB_SCHED_DEVICE_HOLD_MS" && std::string(e.key) != "NGB_IO_WR_CACHE / FAST_LIST / HDR_KEEP" ? Str::Off : Str::ExpDefault) : val == "1" ? tr(L, Str::On) : val == "0" ? tr(L, Str::Off) : val;
                v.policy = !hooks.experiment ? ApplyPolicy::ReadOnly : e.live ? ApplyPolicy::Immediate : ApplyPolicy::Later;
                v.focusable = static_cast<bool>(hooks.experiment);
                v.can_dec = v.can_inc = v.focusable;
                break;
            }
            case Field::ExpIntro:
                v.label = tr(L, Str::ExpIntro);
                v.kind = ItemKind::Info; v.policy = ApplyPolicy::ReadOnly; v.focusable = false;
                break;
            case Field::ExpRestart:
                v.label = tr_fmt(L, Str::ExpRestart, {std::to_string(experiments_restart_count())});
                v.kind = ItemKind::Info; v.policy = ApplyPolicy::Later; v.focusable = false;
                break;
            case Field::ActReplayCheck:
                if (!check_result_[0].empty()) v.label = std::string(tr(L, Str::ActReplayCheck)) + ": " + check_result_[0];
                break;
            case Field::ActProbeCheck:
                if (!check_result_[1].empty()) v.label = std::string(tr(L, Str::ActProbeCheck)) + ": " + check_result_[1];
                break;
            case Field::ActExportLogs:
                // after a success the path stays on the row (the status line clears after a few seconds)
                if (!exported_.empty()) v.label = tr_fmt(L, Str::StatusExported, {exported_});
                break;
            case Field::QualityNote:
                v.label = tr(L, quality_preset(editing_) == QualityPreset::Enhanced ? Str::NoteEnhanced : Str::NotePerf30);
                v.kind = ItemKind::Info; v.policy = ApplyPolicy::ReadOnly; v.focusable = false;
                break;
            case Field::ResPreset: {
                static const Str ids[5] = {Str::ResAuto, Str::Res480, Str::Res720, Str::Res1080, Str::ResScaleMode};
                v.value = tr(L, ids[cur]);
                v.can_dec = v.can_inc = true;
                break;
            }
            case Field::ResScale: {
                int height = static_cast<int>(std::lround(cur * 4.80));
                char b[48];
                std::snprintf(b, sizeof b, "%d.%02dx (%dp)", cur / 100, cur % 100, height);
                v.value = b;
                v.can_dec = cur > m.min; v.can_inc = cur < m.max;
                v.focusable = value_of(Field::ResPreset) == static_cast<int>(ResolutionPreset::Scale);
                if (!v.focusable) v.policy = ApplyPolicy::ReadOnly;
                break;
            }
            case Field::Aniso:
                // Texture filtering (v15): Off (the game's own sampler, plus its per-texture max), 2x .. 16x anisotropic.
                v.value = kAniso[cur] == 1 ? tr(L, Str::Off) : tr_fmt(L, Str::AnisoValue, {std::to_string(kAniso[cur])});
                v.can_dec = v.can_inc = true;
                break;
            case Field::Msaa: {
                static const Str ids[3] = {Str::Off, Str::Msaa2x, Str::Msaa4x};
                v.value = tr(L, ids[cur]);
                v.can_dec = v.can_inc = true;
                break;
            }
            case Field::Upscaling:
                // Live, Performance preset only: elsewhere greyed out and labelled so (the stored value is kept).
                v.focusable = quality_preset(editing_) == QualityPreset::Performance;
                v.value = v.focusable ? onoff(cur) : tr(L, Str::UpscalingPerfOnly);
                if (!v.focusable) v.policy = ApplyPolicy::ReadOnly;
                break;
            case Field::FpsMode: {
                static const Str ids[3] = {Str::Fps60, Str::Fps30Cap, Str::Fps30TwoTick};
                v.value = tr(L, ids[cur]);
                v.can_dec = v.can_inc = true;
                break;
            }
            case Field::DeadzoneLeft: case Field::DeadzoneRight: case Field::Rumble: case Field::MasterVolume:
            case Field::CameraSens:
                v.value = tr_fmt(L, Str::Percent, {std::to_string(cur)});
                v.can_dec = cur > m.min; v.can_inc = cur < m.max;
                break;
            case Field::ActResetPage:
                v.value = page_name(L, last_edit_page_);
                break;
            case Field::ActApply:
                v.value = pending_count() ? std::to_string(pending_count()) : "";
                break;
            case Field::ActSave:
                v.value = dirty() ? tr(L, Str::UnsavedBanner) : "";
                break;
            default:
                if (m.kind == ItemKind::Toggle) v.value = onoff(cur);
                break;
        }
        // RC13 Cheats page
        if (const int ci = cheat_index(f); ci >= 0) {   // a row of the table for this disc: its own label and help, greyed while the master is off
            const CheatText& c = cheat_rows_[static_cast<std::size_t>(ci)];
            v.label = c.label;
            v.help = c.help.empty() ? std::string(tr(L, Str::HelpCheatRow)) : c.help;
            v.policy = ApplyPolicy::Immediate;
            v.focusable = cheats_master_;
        }
        if (f == Field::CheatsMaster) { v.policy = ApplyPolicy::Immediate; v.changed = false; }
        if (f == Field::CheatsBlockSaves) v.policy = ApplyPolicy::Immediate;
        if (f == Field::CheatsNote1 || f == Field::CheatsNote2 || f == Field::CheatsNote3 || f == Field::CheatsNone) {
            v.policy = ApplyPolicy::ReadOnly;
            v.focusable = false;
        }
        out.push_back(v);
    }
    return out;
}

void Menu::set_focus(int index) {
    std::vector<ItemView> it = items();
    if (it.empty()) { focus_[static_cast<int>(page_)] = 0; return; }
    index = std::clamp(index, 0, static_cast<int>(it.size()) - 1);
    for (int d = 0; d < static_cast<int>(it.size()); ++d) {
        for (int s : {1, -1}) {
            int j = index + s * d;
            if (j >= 0 && j < static_cast<int>(it.size()) && it[j].focusable) { focus_[static_cast<int>(page_)] = j; return; }
        }
    }
    focus_[static_cast<int>(page_)] = index;
}

void Menu::set_page(Page p) {
    page_ = p;
    if (p != Page::Info && p != Page::Save && p != Page::Experiments) last_edit_page_ = p;
    set_focus(focus_[static_cast<int>(p)]);
}

int Menu::first_visible(int visible) const {
    int n = static_cast<int>(items().size());
    int& s = scroll_[static_cast<int>(page_)];
    int f = focus();
    if (visible < 1) visible = 1;
    if (f < s) s = f;
    if (f >= s + visible) s = f - visible + 1;
    s = std::clamp(s, 0, std::max(0, n - visible));
    return s;
}

void Menu::open() {
    open_ = true;
    exit_armed_ = false;
    set_focus(focus());
}

bool Menu::close() {
    if (confirm_active_) return false;
    open_ = false;
    exit_armed_ = false;
    return true;
}

void Menu::set_console_mode(OperationMode m) {
    mode_ = m;
    if (editing_follows_mode_) editing_ = active_profile();
}

void Menu::notice(Str id, const std::string& arg) {
    notice_ = tr_fmt(lang(), id, {arg});
    notice_left_ms_ = 8000;
}

void Menu::update(int dt) {
    if (dt < 0) dt = 0;
    if (notice_left_ms_ > 0) {
        notice_left_ms_ -= dt;
        if (notice_left_ms_ <= 0) { notice_left_ms_ = 0; notice_.clear(); }
    }
    if (confirm_active_) {
        confirm_left_ms_ -= dt;
        if (confirm_left_ms_ <= 0) { confirm_left_ms_ = 0; revert_confirm(); }
    }
    if (status_left_ms_ > 0) {
        status_left_ms_ -= dt;
        if (status_left_ms_ <= 0) { status_left_ms_ = 0; status_.clear(); }
    }
}

void Menu::do_save(bool overwrite) {
    if (diag_.newer_than_supported && !overwrite) { say(Str::StatusNewer); return; }
    if (!hooks.save) { say(Str::StatusUnavailable); return; }
    std::string err;
    if (hooks.save(working_, &err)) {
        saved_ = working_;
        say(Str::StatusSaved);
    } else {
        say(Str::StatusSaveFailed, err);
    }
}

void Menu::do_action(Field f) {
    switch (f) {
        case Field::CheatsAck:
            cheats_ack_ = true;
            set_focus(0);
            break;
        case Field::ActSave: do_save(false); break;
        case Field::ActOverwrite: do_save(true); break;
        case Field::ActApply: {
            bool any = false;
            for (const Slot& sl : slots()) {
                int w = get(working_, sl);
                if (w != get(applied_, sl)) { put(applied_, sl, w); any = true; }
            }
            if (any) { if (hooks.apply) hooks.apply(applied_); say(Str::StatusApplied); }
            else say(Str::StatusNothingPending);
            break;
        }
        case Field::ActDiscard: {
            Snapshot before = snap();
            working_ = saved_;
            commit(before);
            say(Str::StatusDiscarded);
            break;
        }
        case Field::ActResetCustom: {
            Snapshot before = snap();
            working_.input.custom = ControlMap();
            commit(before);
            say(Str::StatusCustomReset);
            break;
        }
        case Field::ActResetPage: {
            Snapshot before = snap();
            Settings d;
            for (Field pf : page_fields(last_edit_page_)) {
                if (pf == Field::EditProfile) continue;
                int prof = is_profile_field(pf) ? editing_ : 0;
                put(working_, Slot{pf, prof}, get(d, Slot{pf, prof}));
            }
            commit(before);
            say(Str::StatusReset);
            break;
        }
        case Field::ActCaptureFrame: {
            if (!hooks.capture_frame) break;
            std::string r;
            if (hooks.capture_frame(&r)) {
                say(Str::StatusCaptureArmed, r);
                status_left_ms_ = 8000;
            } else {
                say(Str::StatusCaptureFailed, r);
            }
            break;
        }
        case Field::ActReplayCheck: case Field::ActProbeCheck: {
            const bool replay = f == Field::ActReplayCheck;
            const auto& hook = replay ? hooks.replay_check : hooks.probe_check;
            if (!hook) break;
            std::string d;
            const bool pass = hook(&d);
            const Str name = replay ? Str::ActReplayCheck : Str::ActProbeCheck;
            check_result_[replay ? 0 : 1] = std::string(pass ? "PASS" : "FAIL") + (d.empty() ? "" : " (" + d + ")");
            say(pass ? Str::StatusCheckPass : Str::StatusCheckFail, std::string(tr(lang(), name)) + (d.empty() ? "" : " (" + d + ")"));
            status_left_ms_ = 8000;
            break;
        }
        case Field::ActExportLogs: {
            if (!hooks.export_logs) break;
            std::string r;
            if (hooks.export_logs(&r)) {
                exported_ = r;
                say(Str::StatusExported, r);
                status_left_ms_ = 8000;
            } else {
                say(Str::StatusExportFailed, r);
            }
            break;
        }
        case Field::ActRestart: {
            if (!hooks.restart_request) break;
            do_save(false);
            if (saved_.general.renderer != working_.general.renderer) break;   // the save failed: stay (the status says why)
            const bool chained = hooks.restart_request();
            say(chained ? Str::StatusRestarting : Str::StatusReopenGame);
            break;
        }
        case Field::ActExit:
            if (!hooks.exit_request) break;
            if (!exit_armed_) { exit_armed_ = true; break; }   // first A: the row asks for a second one
            exit_armed_ = false;
            hooks.exit_request();
            break;
        case Field::ActResetAll: {
            Snapshot before = snap();
            const std::string chord = working_.general.overlay_chord;  // not a menu row: Reset all keeps it
            working_ = Settings();
            working_.general.overlay_chord = chord;
            commit(before);
            say(Str::StatusReset);
            break;
        }
        default: break;
    }
}

void Menu::handle(Nav n) {
    if (confirm_active_) {
        if (n == Nav::Accept) { confirm_active_ = false; }
        else if (n == Nav::Back) { revert_confirm(); }
        return;
    }
    if (!open_) return;
    std::vector<ItemView> it = items();
    const int cnt = static_cast<int>(it.size());
    int& fo = focus_[static_cast<int>(page_)];
    auto move = [&](int dir) {
        for (int k = 1; k <= cnt; ++k) {
            int j = ((fo + dir * k) % cnt + cnt) % cnt;
            if (it[j].focusable) { fo = j; return; }
        }
    };
    if (exit_armed_ && !(n == Nav::Accept && fo < cnt && it[fo].field == Field::ActExit)) exit_armed_ = false;
    switch (n) {
        case Nav::Up: if (cnt) move(-1); break;
        case Nav::Down: if (cnt) move(1); break;
        case Nav::Left: case Nav::Right:
            if (fo < cnt && it[fo].kind != ItemKind::Action && it[fo].kind != ItemKind::Info)
                step(it[fo].field, n == Nav::Left ? -1 : 1);
            break;
        case Nav::Accept:
            if (fo < cnt) {
                if (it[fo].kind == ItemKind::Action) do_action(it[fo].field);
                else if (it[fo].kind == ItemKind::Toggle || it[fo].kind == ItemKind::Choice) step(it[fo].field, 1);
            }
            break;
        case Nav::Back: close(); break;
        case Nav::PagePrev: set_page(static_cast<Page>((static_cast<int>(page_) + kPageCount - 1) % kPageCount)); break;
        case Nav::PageNext: set_page(static_cast<Page>((static_cast<int>(page_) + 1) % kPageCount)); break;
        case Nav::Reset: if (fo < cnt) reset_field(it[fo].field); break;
        case Nav::SwitchProfile: editing_ ^= 1; editing_follows_mode_ = false; break;
    }
    set_focus(focus());
}

}  // namespace ngb::overlay
