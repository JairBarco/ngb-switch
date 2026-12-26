// SPDX-License-Identifier: GPL-3.0-or-later
// ngb-open-prefetch-learn: the offline step of src/kshim/open_prefetch (a host tool, built by src/kshim's Makefile).
//   ngb-open-prefetch-learn <io-trace.txt> <root> [gap_ms] > <list file>
// <io-trace.txt>: a host harness trace (NGB_HOST_IO_TRACE); <root>: the game folder as the trace names it (paths
// outside it are dropped; the list holds paths relative to it). The list is game-derived data: keep it local, never in
// a repository.
#include <cstdio>
#include <cstdlib>
#include <string>

#include "open_prefetch.hpp"

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: %s <io-trace.txt> <root> [gap_ms]\n", argv[0]);
        return 2;
    }
    std::FILE* f = std::fopen(argv[1], "rb");
    if (!f) {
        std::fprintf(stderr, "cannot open %s\n", argv[1]);
        return 1;
    }
    std::string text;
    char buf[65536];
    std::size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) text.append(buf, n);
    std::fclose(f);
    const unsigned long long gap_ms = argc > 3 ? std::strtoull(argv[3], nullptr, 10) : 2000;
    const std::string list = ngb::kshim::OpenPrefetch::learn(text, argv[2], gap_ms * 1000000ull);
    std::fwrite(list.data(), 1, list.size(), stdout);
    return 0;
}
