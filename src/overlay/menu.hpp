// SPDX-License-Identifier: GPL-3.0-or-later
// Retained-mode overlay menu model: pages, items, focus, value editing (steps and limits from the settings schema),
// change tracking, apply-now vs restart-needed flags, the keep-or-revert confirmation timer and accessibility flags.
// No drawing and no platform calls here (see menu_view.hpp, overlay.hpp). Design: docs/architecture/OVERLAY_MENU.md.
#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "../settings/settings.hpp"
#include "loc.hpp"

namespace ngb::overlay {

using ngb::settings::OperationMode;
using ngb::settings::Settings;

// Experiments ("Lab" tab): the A/B switches of ngb-env.txt and the Export logs action (src/platform/env_edit.hpp, log_bundle.hpp).
enum class Page : int { Graphics, Performance, Input, General, Cheats, Experiments, Info, Save, Count };
constexpr int kPageCount = static_cast<int>(Page::Count);
constexpr std::size_t kMaxCheatRows = 12;   // cheat rows the page lists (= the CheatRow0..11 fields)

// Frame-rate choice shown in the menu: the schema's per-profile fps_mode (settings v3). Present30 is labelled as a
// present cap that does not reduce CPU load (ADR 0004); TwoTick30 is offered only when the build supports it.
using FpsChoice = ngb::settings::FpsMode;

// What this build can honour. The renderer / runtime fills it in; defaults describe the host test setup.
struct Capabilities {
    bool two_tick = false;          // TickModeController::supports_forced_two_tick()
    bool shadows_live = true;       // Shadows on/off applies from the next frame (renderer quality)
    // The renderer applies anisotropy and MSAA at the next flip (F2, ADR 0025 amendment 7): live, not "scene change".
    bool aniso_live = true;
    bool widescreen_live = false;
    // Options with no consumer in this build (V-Sync, Shadows, Bloom, Post-processing, Lower detail, the game's HUD; SETTINGS.md
    // section 11) are not listed: every option in the menu works. The keys stay in the file and parse. Host tests of the
    // menu's mechanics (which use those rows as examples) and a front end that wires them set this true.
    bool show_unwired_options = false;
    // RC13 Renderer row: this build has a second renderer to choose (deko3d built in). False hides the row.
    bool renderer_choice = true;
    bool msaa_live = true;          // sample-count changes apply at the next frame (new pipelines on the first change)
    std::vector<std::string> languages = {"auto", "en", "es"};  // values accepted by general.language
};

enum class Field : int {
    // global
    Language, GameLanguage, ProfileSelect, PerfOverlay, LargeText, HighContrast, Layout, DeadzoneLeft, DeadzoneRight, Rumble,
    Hud, MasterVolume, RoomReverb, CameraSens, InvertY, FrameHud,
    // RC13: the GPU backend (settings general.renderer), on the Graphics page; read once at launch
    Renderer,
    // RC13 Cheats page: the master switch (session only, never stored), the save-block preference, one row per cheat of the
    // table for this disc (kMaxCheatRows slots)
    CheatsMaster, CheatsBlockSaves, CheatRow0, CheatRow1, CheatRow2, CheatRow3, CheatRow4, CheatRow5, CheatRow6, CheatRow7, CheatRow8, CheatRow9, CheatRow10, CheatRow11,
    // [general] profile: the sampling profiler's PROF/HOT lines in the diag log (read at launch)
    Profiler,
    // optional overclock (ADR2-Q6): the profile for this session, whether the file remembers it, the remembered profile (hidden)
    Overclock, OverclockRemember, OverclockStored,
    // custom controls: the Switch button that drives each Xbox input (settings::XboxInput order), shown only for layout Custom
    MapA, MapB, MapX, MapY, MapBlack, MapWhite, MapStart, MapBack, MapLT, MapRT, MapLThumb, MapRThumb,
    // per profile
    ResPreset, ResScale, Aniso, Shadows, Bloom, PostProcessing, Widescreen, FpsMode, VSync, Msaa, Upscaling, MovieUpscaling, Stable30, Even30, LowerDetail,
    // view-only / actions / info
    // Experiments page: one row per entry of experiments() (kMaxExperiments slots), the intro and restart notes, Export logs
    Exp0, Exp1, Exp2, Exp3, Exp4, Exp5, Exp6, Exp7, Exp8, Exp9, Exp10, Exp11, Exp12, Exp13, Exp14, Exp15, Exp16, Exp17, Exp18, Exp19, ExpIntro, ExpRestart, ActCaptureFrame, ActExportLogs, ActReplayCheck, ActProbeCheck,
    EditProfile, Quality, QualityNote, OcWarn1, OcWarn2, OcDesc, OcNote, Diagram0, Diagram1, Diagram2, ActResetCustom, ActSave, ActApply, ActDiscard, ActResetPage, ActResetAll, ActOverwrite, ActExit, ActRestart, CheatsNote1, CheatsNote2, CheatsNote3, CheatsAck, CheatsNone, Info,
    Count
};

// An A/B switch of ngb-env.txt shown on the Experiments page. choices[0] is "" (Default: the key is not in the file, the
// build's default applies). live: the front end applies a change at once (hooks.experiment), else it needs a restart.
// The keys are our own runtime switches only (NGB_*); values "0"/"1" are shown as Off/On, others as written.
struct Experiment {
    const char* key;
    Str label;
    Str help;
    std::vector<const char*> choices;
    bool live;
};
// Several keys behind one row (RC13 "Ryu A/B"): the row's `key` is then only the text shown after the label, and grouped_sets()
// gives, per choice, every (key, value) written when it is picked (an empty value removes the key). Null: a single-key row that
// writes `key` = the choice.
using EnvSet = std::vector<std::pair<const char*, const char*>>;
const std::vector<EnvSet>* grouped_sets(const Experiment& e);
// The (key, value) lines ngb-env.txt gets when choice `choice` of `e` is picked.
std::vector<std::pair<std::string, std::string>> experiment_writes(const Experiment& e, int choice);
// The choice value of `e` that the environment `get` (getenv-like; null = unset) currently shows: for a grouped row the first
// non-default choice whose non-empty (key, value) lines all match, else "".
std::string experiment_launch_value(const Experiment& e, const std::function<const char*(const char*)>& get);
constexpr int kMaxExperiments = 20;
const std::vector<Experiment>& experiments();
// One line per Field with its kind, range, English label and help and cost chip (tests pin it: tests/overlay/golden/fields.txt).
std::string describe_fields();

enum class ItemKind { Toggle, Choice, Number, Action, Info };
// Colour scheme of nfsmw-nx adopted: Immediate green, Later yellow, ReadOnly grey. Inactive: the edited profile is not the
// one in use, so the change cannot show yet (yellow, own legend). Local: view state of the menu itself (no marker).
enum class ApplyPolicy { Immediate, Later, Inactive, ReadOnly, Local };

struct ItemView {
    Field field = Field::Info;
    ItemKind kind = ItemKind::Info;
    ApplyPolicy policy = ApplyPolicy::Local;
    std::string label;
    std::string value;
    std::string help;   // one line for the fixed help strip (empty: none)
    std::string chip;   // cost tag, plain ASCII, not localised: +FPS -GPU -CPU = Q EXP (empty: none)
    bool focusable = true;   // false: greyed out / skipped by navigation
    bool changed = false;    // working copy differs from the saved file
    bool can_dec = false, can_inc = false;  // arrows shown when focused
    int info_index = -1;     // Info rows: index of the warning (for tests)
};

enum class Nav { Up, Down, Left, Right, Accept, Back, PagePrev, PageNext, Reset, SwitchProfile };


// One cheat as the menu shows it (text only: the patches stay in the cheats engine).
struct CheatText {
    std::string id, label, help;
};

struct Hooks {
    // The applied (in-effect) settings changed. Called synchronously from the menu.
    std::function<void(const Settings&)> apply;
    // Persist the working copy (e.g. ngb::settings::save_to_file). Fill *err on failure.
    std::function<bool(const Settings&, std::string* err)> save;
    // The user picked an overclock profile (Off included). Return true when the clocks now match it; on false fill *err.
    // Absent: the build has no clock backend and every profile except Off is refused. Never called on launch.
    std::function<bool(ngb::settings::OverclockProfile, std::string* err)> overclock;
    // The user confirmed "Exit to homebrew menu". Absent: the entry is not shown (hosts without a way to quit).
    std::function<void()> exit_request;
    // RC13 Cheats page. The master switch: returns whether the engine is now in that state (false: it could not apply some
    // wanted row, which stays off). A row: returns whether it is now applied (or recorded while the master is off).
    std::function<bool(bool)> cheat_master;
    std::function<bool(int, bool)> cheat_row;
    // RC13: save-and-restart for the Renderer row. Returns whether the front end can start the game again by itself (NRO
    // chain-load); false means it only exits and the player opens the game again. Null = no restart row.
    std::function<bool()> restart_request;
    // Experiments page: write `key`=`value` into ngb-env.txt (empty value: remove the line) keeping every other line, and,
    // when `live`, apply it now. Return false and fill *err when the file could not be written. Absent: rows are read-only.
    std::function<bool(const std::string& key, const std::string& value, bool live, std::string* err)> experiment;
    // "Export logs": bundle the logs into one file; fill *path_or_err with the path written (true) or the reason (false).
    // Absent: the entry is not shown.
    std::function<bool(std::string* path_or_err)> export_logs;
    // "Capture next frame" (developer diagnostic, src/pgraph/frame_capture.hpp): arm a capture of the frame after the
    // menu closes; fill *path_or_err with the file it will write (true) or the reason (false). The file holds game data
    // and stays on the SD card. Absent: the entry is not shown.
    std::function<bool(std::string* path_or_err)> capture_frame;
    // Lab checks of the deko3d backend (RC13 console visit): run the check, write its log, return true for PASS; *detail is a short
    // summary for the status line ("12 frames", "ts_unit ok"). Null hook: the row is not shown.
    std::function<bool(std::string* detail)> replay_check;
    std::function<bool(std::string* detail)> probe_check;
};

struct Snapshot {
    Settings working, applied;
};

class Menu {
public:
    Menu(const Settings& loaded, OperationMode console_mode, Lang system_lang = Lang::En);

    Hooks hooks;
    Capabilities caps;
    int confirm_ms = 10000;  // SETTINGS.md section 6: 10 s

    void set_diagnostics(const ngb::settings::Diagnostics& d) { diag_ = d; }
    void set_console_mode(OperationMode m);  // docked <-> handheld change while running
    void set_system_lang(Lang l) { system_lang_ = l; }
    // ADR 0029: Enhanced can be chosen only while the frame-time readout has proven headroom (OverlayController feeds this).
    // Nothing here ever changes a setting by itself (ADR 0004 Q3).
    void set_headroom(bool proven) { headroom_ = proven; }
    bool headroom() const { return headroom_; }
    ngb::settings::QualityPreset quality_preset(int profile) const;   // detected from the working copy
    // Overclock profile in force right now. Always Off at launch; only a user choice (or the same choice remembered by the
    // file, which is merely offered) changes it. The session calls overclock_released() when the clocks went back to stock
    // on their own (sleep, HOME, exit, a failed dock-change re-apply).
    ngb::settings::OverclockProfile overclock_active() const { return oc_active_; }
    void overclock_released();

    // ---- open / close
    bool is_open() const { return open_; }
    void open();
    bool close();              // false (refused) while the confirmation dialog is up
    // ---- input
    void handle(Nav n);
    void update(int dt_ms);    // confirmation timer, status message timer
    // ---- pages and items
    Page page() const { return page_; }
    void set_page(Page p);
    int focus() const { return focus_[static_cast<int>(page_)]; }
    void set_focus(int index);
    std::vector<ItemView> items() const { return items(page_); }
    std::vector<ItemView> items(Page p) const;
    // scroll window: index of the first visible item so that the focus is visible
    int first_visible(int visible_rows) const;
    // ---- state
    const Settings& working() const { return working_; }
    const Settings& applied() const { return applied_; }
    const Settings& saved() const { return saved_; }
    bool dirty() const;                   // working copy differs from the saved file
    bool page_dirty(Page p) const;
    int pending_count() const;            // changes waiting for a scene change or restart
    // "Effective values" for the Info page: label/value pairs the front end builds from the real renderer, swapchain, pacer and
    // perf metrics (src/gfx/effective_state.hpp, the game fps / ms numbers). Technical text, not localised. Empty (host tests,
    // before the first update): the Info page shows the nominal render and output sizes instead.
    using InfoRows = std::vector<std::pair<std::string, std::string>>;
    void set_effective_rows(InfoRows rows) { eff_rows_ = std::move(rows); }
    // OC-2: the overclock line for the Info page, from the controller's read-back ("overclock active: CPU 1428 MHz, GPU 614 MHz",
    // "overclock failed rc=..."). Technical text, not localised; empty = the nominal "stock" / "overclock <profile>" text.
    void set_overclock_status(std::string s) { oc_status_ = std::move(s); }
    // RC15: an external clock manager (sys-clk) holds clocks ngb's overclock can't raise: its name and "GPU 614 MHz, CPU 1785 MHz".
    // Empty `held` = no note. The Info page shows one extra row.
    void set_ext_clocks(std::string who, std::string held) { ext_who_ = std::move(who); ext_held_ = std::move(held); }
    const std::string& ext_clocks_held() const { return ext_held_; }
    // The cheats of the detected disc (empty: none for this version). The front end calls it once the disc is known.
    void set_cheat_rows(std::vector<CheatText> rows) { cheat_rows_ = std::move(rows); if (cheat_rows_.size() > kMaxCheatRows) cheat_rows_.resize(kMaxCheatRows); }
    bool cheats_master() const { return cheats_master_; }
    // The engine was reverted from outside (chord, crash, safe start): the master reads off again.
    void cheats_killed() { cheats_master_ = false; }
    const std::string& overclock_status() const { return oc_status_; }
    int editing_profile() const { return editing_; }  // 0 docked, 1 handheld
    int active_profile() const;
    Lang lang() const;
    bool large_text() const { return working_.general.overlay_large_text; }
    bool high_contrast() const { return working_.general.overlay_high_contrast; }
    // ---- confirmation dialog
    bool confirming() const { return confirm_active_; }
    int confirm_remaining_ms() const { return confirm_left_ms_; }
    // ---- status line
    const std::string& status() const { return status_; }
    // A notice that outlives the status line (about 8 s): shown in the menu footer and, with the menu closed, as a strip at the
    // bottom of the screen. Used for the remembered-overclock messages at launch (OC-1).
    void notice(Str id, const std::string& arg = std::string());
    const std::string& notice_text() const { return notice_; }
    // ---- footer build identity (empty = not drawn; the Switch front ends pass NGB_BUILD_ID)
    void set_build_id(const std::string& s) { build_id_ = s; }
    const std::string& build_id() const { return build_id_; }
    // ---- direct access used by tests and the preview tool
    FpsChoice fps_choice(int profile) const;
    int value_of(Field f) const;                       // current working value for the edited profile
    void set_value(Field f, int v);                    // clamps, tracks, applies, may start the confirmation
    const ngb::settings::Diagnostics& diagnostics() const { return diag_; }
    // ---- Experiments page: the value of each experiments() key at launch (the front end passes getenv(key), "" = unset).
    // A change goes through hooks.experiment; restart-required ones that differ from the launch value are counted.
    void set_experiment_values(const std::vector<std::string>& values_at_launch);
    const std::string& experiment_value(int i) const;
    int experiments_restart_count() const;
    // The last Export logs result path (empty before the first success).
    const std::string& exported_path() const { return exported_; }

private:
    struct Slot { Field f; int prof; };
    static const std::vector<Slot>& slots();
    int get(const Settings& s, Slot sl) const;
    void put(Settings& s, Slot sl, int v) const;
    ApplyPolicy policy_of(Slot sl) const;
    static bool is_unwired(Field f);   // no consumer in this build: not listed unless caps.show_unwired_options
    bool is_risky(Field f) const;
    Snapshot snap() const { return Snapshot{working_, applied_}; }
    void commit(const Snapshot& before);
    void do_action(Field f);
    void do_save(bool overwrite);
    void reset_field(Field f);
    void step(Field f, int dir);
    void say(Str id, const std::string& arg = std::string());
    void revert_confirm();
    std::vector<Field> page_fields(Page p) const;
    std::vector<Field> page_fields_all(Page p) const;
    int language_index() const;
    bool field_changed(Field f) const;
    bool fps_choice_available(int c) const;
    void after_mode_change();

    Settings saved_, working_, applied_;
    Page last_edit_page_ = Page::Graphics;
    OperationMode mode_;
    Lang system_lang_;
    ngb::settings::Diagnostics diag_;
    bool open_ = false;
    Page page_ = Page::Graphics;
    int focus_[kPageCount] = {};
    mutable int scroll_[kPageCount] = {};
    int editing_ = 0;
    bool editing_follows_mode_ = true;
    bool overwrite_newer_ = false;
    bool headroom_ = false;
    InfoRows eff_rows_;
    ngb::settings::OverclockProfile oc_active_ = ngb::settings::OverclockProfile::Off;
    void select_overclock(int v);
    bool confirm_active_ = false;
    ngb::settings::RendererBackend launch_renderer_ = ngb::settings::RendererBackend::Vulkan;   // what this launch opened
    std::vector<CheatText> cheat_rows_;
    bool cheats_master_ = false;   // session only: off at every launch, never in Settings
    bool cheats_ack_ = false;      // the one-time notice was accepted this session
    bool exit_armed_ = false;   // the Exit entry was pressed once; the next A confirms, anything else cancels
    int confirm_left_ms_ = 0;
    Snapshot confirm_before_;
    std::string status_;
    std::string notice_;
    std::string oc_status_;
    std::string ext_who_, ext_held_;
    int notice_left_ms_ = 0;
    std::string build_id_;
    int status_left_ms_ = 0;
    std::vector<std::string> exp_launch_, exp_value_;
    std::string exported_;
    std::string check_result_[2];   // last Replay / Probe check: "PASS (...)" or "FAIL (...)", shown on the row
    void step_experiment(int i, int dir);
    void choose_experiment(int i, int choice);
};

const char* page_name(Lang l, Page p);

}  // namespace ngb::overlay
