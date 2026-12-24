// SPDX-License-Identifier: GPL-3.0-or-later
#include "dk_shim_backend.hpp"

#include <cstdio>
#include <cstdlib>

#include "../../src/pgraph/dkshim/dkshim.hpp"
#include "../../src/pgraph/dkshim/pgraph_programs.hpp"
#include "../../src/switch/gfx_dk/dk_renderer.hpp"

namespace ngb::hostboot {

std::unique_ptr<pgraph::GpuBackend> open_dk_shim(std::string* err) {
    dkshim::register_pgraph_programs();
    dkshim::reset_stats();
    auto r = std::make_unique<sw::DkNvRenderer>();
    if (!r->open()) {
        *err = "dk-shim: " + r->error();
        return nullptr;
    }
    if (const char* pack = std::getenv("NGB_DKSHIM_PACK")) {
        const std::size_t n = r->load_combiner_pack(pack);
        std::fprintf(stderr, "[pgraph] dk-shim combiner pack %s: %zu programs\n", pack, n);
    }
    return r;
}

std::string dk_shim_summary() {
    const dkshim::Stats s = dkshim::stats();
    char t[640];
    std::snprintf(t, sizeof t,
                  "dkshim: errors=%llu hazards=%llu descriptor_hazards=%llu uninit_descriptors=%llu submits=%llu draws=%llu "
                  "clears=%llu copies=%llu blits=%llu barriers=%llu pipelines=%llu images=%llu memblocks=%llu "
                  "memblock_mb=%.1f cmd_bytes_peak=%llu last_error=\"%s\"",
                  (unsigned long long)s.errors, (unsigned long long)s.hazards, (unsigned long long)s.descriptor_hazards,
                  (unsigned long long)s.uninit_descriptors, (unsigned long long)s.submits, (unsigned long long)s.draws,
                  (unsigned long long)s.clears, (unsigned long long)s.copies, (unsigned long long)s.blits,
                  (unsigned long long)s.barriers, (unsigned long long)s.pipelines, (unsigned long long)s.images,
                  (unsigned long long)s.memblocks, s.memblock_bytes / 1048576.0, (unsigned long long)s.cmd_bytes_peak,
                  s.last_error.c_str());
    return t;
}

}  // namespace ngb::hostboot
