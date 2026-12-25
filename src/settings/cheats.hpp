// SPDX-License-Identifier: GPL-3.0-or-later
// Cheats mechanism (RC13 Cheats tab; design: docs/architecture/CHEATS.md). Two parts, both free of any game data:
//   * the patch table, read from a user-local cheats.toml (next to settings.toml). The repository ships the format and an
//     empty example only; every address and byte in a real table is the player's own, found on their own copy.
//   * the engine: applies a row's patches to the guest through an IGuestPatcher, remembers the original bytes so any row or
//     all of them can be reverted exactly, and keeps the session's "tainted" flag that the save gate reads.
// The master switch is the engine's state only: it starts off and is never written to settings.toml.
#pragma once
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace ngb::cheats {

constexpr std::size_t kMaxRows = 12;        // rows per disc the menu lists
constexpr std::size_t kMaxPatches = 16;     // patches per row
constexpr std::size_t kMaxPatchBytes = 64;  // bytes per patch
constexpr std::size_t kMaxLabelChars = 40;
constexpr std::size_t kMaxHelpChars = 70;   // one help line (menu strip)

struct Patch {
    std::uint32_t addr = 0;            // guest virtual address
    std::vector<std::uint8_t> bytes;   // what to write
};

struct Row {
    std::string id;      // [A-Za-z0-9_-]+, stable: settings remember rows by it
    std::string label;
    std::string help;
    int order = 0;       // list order (then id)
    std::vector<Patch> patches;
};

struct Table {
    // rows per disc, keyed by the lower-case hex hash of the game image (the front end decides which hash; it is opaque here)
    std::map<std::string, std::vector<Row>> by_disc;
    std::vector<std::string> warnings;   // rows or keys that were skipped, with the reason
};

// Parses cheats.toml text. Never throws; a table with errors is skipped with a warning, the rest still loads. Format:
//   [cheat_<disc hash>_<row id>]   label = "..."  help = "..."  order = 1  patch0 = "0xADDRESS=hex bytes"  patch1 = ...
Table parse(const std::string& toml_text);
// Reads the file; a missing file is an empty table without warnings.
Table load_file(const std::string& path);
// Rows for one disc, empty when the table has none.
const std::vector<Row>& rows_for(const Table& t, const std::string& disc_hash);

// What the engine needs from the guest: read and write its memory. Returns false when the range is not mapped.
class IGuestPatcher {
public:
    virtual ~IGuestPatcher() = default;
    virtual bool read(std::uint32_t addr, std::uint8_t* out, std::size_t n) = 0;
    virtual bool write(std::uint32_t addr, const std::uint8_t* in, std::size_t n) = 0;
};

// An IGuestPatcher over a "host pointer for guest [va, va + n)" function (the boot's guest memory; null = not mapped).
class FnPatcher final : public IGuestPatcher {
public:
    using PtrFn = std::function<std::uint8_t*(std::uint32_t va, std::uint32_t len)>;
    explicit FnPatcher(PtrFn f) : ptr_(std::move(f)) {}
    bool read(std::uint32_t addr, std::uint8_t* out, std::size_t n) override {
        const std::uint8_t* p = n ? ptr_(addr, static_cast<std::uint32_t>(n)) : nullptr;
        if (!p) return false;
        std::memcpy(out, p, n);
        return true;
    }
    bool write(std::uint32_t addr, const std::uint8_t* in, std::size_t n) override {
        std::uint8_t* p = n ? ptr_(addr, static_cast<std::uint32_t>(n)) : nullptr;
        if (!p) return false;
        std::memcpy(p, in, n);
        return true;
    }

private:
    PtrFn ptr_;
};

class Engine {
public:
    Engine(IGuestPatcher& guest, std::vector<Row> rows) : guest_(guest), rows_(std::move(rows)), on_(rows_.size(), false), saved_(rows_.size()), applied_(rows_.size(), false) {}
    std::size_t size() const { return rows_.size(); }
    const Row& row(std::size_t i) const { return rows_[i]; }

    // The master switch. Off reverts every active row at once. Rows chosen while it is off wait ("wanted") and apply when it
    // goes on. Returns false when some wanted row could not be applied (it stays off; the others are on).
    bool set_master(bool on);
    bool master() const { return master_; }
    // Choose a row. With the master off it only records the wish. False when applying failed (unmapped address): the row is off.
    bool set_row(std::size_t i, bool on);
    bool row_on(std::size_t i) const { return i < on_.size() && on_[i] && master_; }   // applied now
    bool row_wanted(std::size_t i) const { return i < on_.size() && on_[i]; }
    std::size_t active_count() const;
    // Reverts every row and the master (the chord, a crash or a safe start). The wishes stay.
    void kill();
    // True from the first applied patch of the session and never cleared: the save gate refuses guest save writes while it
    // holds and block_saves is on.
    bool tainted() const { return tainted_; }
    bool save_blocked(bool block_saves) const { return block_saves && tainted_; }

private:
    bool apply(std::size_t i);
    void revert(std::size_t i);        // takes row i out; rows applied after it that overlap it are re-applied on the true originals
    void unwind(std::size_t i);        // restore one row's saved bytes (callers keep stack order)
    std::vector<std::size_t> order_;   // applied rows, oldest first
    IGuestPatcher& guest_;
    std::vector<Row> rows_;
    std::vector<bool> on_;                                   // wished
    std::vector<std::vector<std::vector<std::uint8_t>>> saved_;   // per row, per patch: the bytes found before applying
    std::vector<bool> applied_;                              // patches currently in the guest
    bool master_ = false;
    bool tainted_ = false;
};

}  // namespace ngb::cheats
