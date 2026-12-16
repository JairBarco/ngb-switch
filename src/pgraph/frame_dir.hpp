// SPDX-License-Identifier: GPL-3.0-or-later
// Where the host harness may write frames of the title (ADR 0025): frames are game-derived and stay local, so the
// directory must lie under <home>/ngb-local (after resolving symlinks) and outside any git checkout.
#pragma once
#include <string>

namespace ngb::pgraph {

// True when `dir` (or its nearest existing ancestor) lies inside a directory holding ".git" (a checkout).
bool inside_git_checkout(const std::string& dir);

// Checks `dir` before anything is created: absolute, no "." or ".." components, under <home>/ngb-local, not inside a
// checkout. On success creates it and checks again with symlinks resolved. Returns false with *err otherwise.
bool prepare_frame_dir(const std::string& dir, const std::string& home, std::string* err);

}  // namespace ngb::pgraph
