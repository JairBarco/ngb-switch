// SPDX-License-Identifier: GPL-3.0-or-later
// Submit contexts in flight, decided the same way by every GPU backend (VkNvRenderer, sw::DkNvRenderer): three by
// default (the rc6 default), two with NGB_PGRAPH_CONTEXTS=2. A flip waits for the submit that many flips back.
#pragma once
#include <cstdlib>

namespace ngb::pgraph::submit {

constexpr int kDefaultContexts = 3;
inline int contexts(int requested) { return requested == 2 ? 2 : 3; }
// NGB_PGRAPH_CONTEXTS overrides `current` (read at open).
inline int contexts_from_env(int current) {
    const char* e = std::getenv("NGB_PGRAPH_CONTEXTS");
    return e ? contexts(std::atoi(e)) : current;
}

}  // namespace ngb::pgraph::submit
