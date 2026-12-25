// SPDX-License-Identifier: GPL-3.0-or-later
// SHA-1 of a byte range as 40 lower-case hex digits (the kernel's own XcSHA code, xcrypt.cpp). Used to name the running game
// image for the cheats table (settings/cheats.hpp keys rows by it); never written to the repository or a log of game data.
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>

namespace ngb::kshim {
std::string sha1_hex(const uint8_t* p, std::size_t n);
}  // namespace ngb::kshim
