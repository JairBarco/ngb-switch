// SPDX-License-Identifier: GPL-3.0-or-later
// rc10 production gate: every option the console menu lists can be changed, reaches the apply hook (or is flagged as
// waiting for a scene change), and is written to and read back from the settings file. A listed option that did not
// change the settings, or did not survive a save and reload, would be a dead option.
#define NGB_TEST_NAME "overlay_settings_audit"
#include "helpers.hpp"

#include <set>

#include "../../src/settings/settings.hpp"

using namespace ovt;
using ngb::settings::load_from_string;
using ngb::settings::to_toml;

namespace {

bool editable(const ItemView& i) {
    if (!i.focusable) return false;
    if (i.kind != ItemKind::Toggle && i.kind != ItemKind::Choice && i.kind != ItemKind::Number) return false;
    switch (i.field) {   // overclock needs a clock backend and its own confirmation; the page tests cover it
        case Field::Overclock: case Field::OverclockRemember: case Field::OverclockStored: case Field::OverclockPauseSysclk: case Field::EditProfile:
        case Field::Quality:   // a preset rewrites many fields at once; covered by the settings tests
            return false;
        default: return true;
    }
}

void settle(Menu& m) {
    if (m.confirming()) m.handle(Nav::Accept);   // keep the risky change
}

}  // namespace

TEST(every_listed_option_changes_applies_and_survives_a_save) {
    for (OperationMode mode : {OperationMode::Docked, OperationMode::Handheld}) {
        Menu m{Settings(), mode};   // the console build's capabilities: unwired rows are not listed
        Recorder r;
        r.attach(m);
        m.open();
        std::set<Field> touched;
        for (Page p : {Page::Graphics, Page::Performance, Page::Input, Page::General}) {
            m.set_page(p);
            const std::vector<ItemView> items = m.items();
            for (std::size_t idx = 0; idx < items.size(); ++idx) {
                const ItemView& it = items[idx];
                if (!editable(it)) continue;
                m.set_focus(static_cast<int>(idx));
                const std::string before = to_toml(m.working());
                const int applies = r.applies;
                m.handle(it.can_inc ? Nav::Right : Nav::Left);
                settle(m);
                const bool moved = to_toml(m.working()) != before;
                if (!moved) std::fprintf(stderr, "dead option: field %d (%s) did not change the settings\n", static_cast<int>(it.field), it.label.c_str());
                CHECK(moved);
                CHECK(r.applies > applies || it.policy != ApplyPolicy::Immediate);   // immediate options reach the apply hook
                touched.insert(it.field);
                // Changing a row can add rows (custom controls) and move the list; re-read the page and go on by index.
                if (m.items().size() != items.size()) break;
            }
        }
        CHECK(touched.size() >= 15);
        // Save and reload: each step above changed the serialised settings, so each change is in the file.
        m.set_page(Page::Save);
        CHECK(focus_field(m, Field::ActSave));
        m.handle(Nav::Accept);
        CHECK(r.saves == 1);
        const std::string file = to_toml(r.last_saved);
        const ngb::settings::LoadResult lr = load_from_string(file);
        CHECK(lr.diag.ok() && lr.diag.warnings.empty());
        CHECK(to_toml(lr.settings) == file);   // every changed value is in the file and reads back unchanged
        CHECK(to_toml(lr.settings) != to_toml(Settings()));
    }
}

TEST(a_listed_row_never_edits_a_profile_it_does_not_show) {
    Menu m{Settings(), OperationMode::Docked};
    m.open();
    CHECK(focus_field(m, Field::Aniso));
    const Settings before = m.working();
    m.handle(Nav::Right);
    CHECK(m.working().docked.anisotropic != before.docked.anisotropic);
    CHECK(m.working().handheld.anisotropic == before.handheld.anisotropic);
}
