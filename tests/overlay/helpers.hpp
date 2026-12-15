// SPDX-License-Identifier: GPL-3.0-or-later
// Shared helpers for the overlay tests. Include after defining NGB_TEST_NAME and before any other test code.
#pragma once
#include "../platform/check.hpp"

#include <string>
#include <vector>

#include "../../src/overlay/menu.hpp"
#include "../../src/overlay/menu_view.hpp"

namespace ovt {

using namespace ngb::overlay;
using ngb::settings::OperationMode;
using ngb::settings::Settings;

inline const ItemView* find_item(const std::vector<ItemView>& v, Field f) {
    for (const ItemView& i : v) if (i.field == f) return &i;
    return nullptr;
}

// Moves focus to a field on the current page (fails the test if it is not there).
inline bool focus_field(Menu& m, Field f) {
    std::vector<ItemView> v = m.items();
    for (std::size_t i = 0; i < v.size(); ++i)
        if (v[i].field == f) { m.set_focus(static_cast<int>(i)); return m.focus() == static_cast<int>(i); }
    return false;
}

struct Recorder {
    int applies = 0, saves = 0;
    Settings last_applied;
    Extras last_extras;
    bool save_ok = true;
    std::string save_err = "disk full";
    Settings last_saved;
    void attach(Menu& m) {
        m.hooks.apply = [this](const Settings& s, const Extras& e) { ++applies; last_applied = s; last_extras = e; };
        m.hooks.save = [this](const Settings& s, std::string* err) {
            ++saves;
            last_saved = s;
            if (!save_ok && err) *err = save_err;
            return save_ok;
        };
    }
};

}  // namespace ovt
