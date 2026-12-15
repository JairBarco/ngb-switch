// SPDX-License-Identifier: GPL-3.0-or-later
// XBE image loader: parses the header of an XBE file held in host memory and maps it into guest memory the way the
// Xbox kernel does before it starts a title: the headers at the base address, every preload section at its
// virtual address (raw bytes, the rest of the virtual size zeroed). Sections without the preload flag are left for
// XeLoadSection, which reads them through Kernel::section_reader (installed by load()).
// Header field offsets follow the public XBE layout (xboxdevwiki "Xbe"; the same offsets tools/ngbtool/xbe.py reads
// and tools/tests/synthetic_xbe.py writes). The entry point and kernel thunk address are XOR-obfuscated with a retail
// or a debug key; the decode that lands inside the image wins (as xbe.py does).
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace ngb::kshim {

class Kernel;

struct XbeSection {
    uint32_t flags = 0, va = 0, vsize = 0, raw = 0, rsize = 0, header_va = 0;
    bool writable() const { return flags & 0x1; }
    bool preload() const { return flags & 0x2; }
    bool executable() const { return flags & 0x4; }
};

struct XbeInfo {
    uint32_t base = 0, headers_size = 0, image_size = 0;
    uint32_t entry = 0, thunk = 0, tls = 0, cert_va = 0;
    uint32_t title_id = 0;
    bool debug_keys = false;
    std::vector<XbeSection> sections;
    uint32_t code_lo = 0, code_hi = 0;  // span of the executable sections (lifted code's indirect-call range)
};

// Parses `xbe`. On failure returns false and sets err.
bool parse_xbe(const std::vector<uint8_t>& xbe, XbeInfo& out, std::string& err);

// Parses and maps `xbe` into k.mem, and installs k.section_reader (it keeps a reference to `xbe`, which must outlive
// the kernel's use of it). Returns false on a bad image or a section outside guest memory.
bool load_xbe(Kernel& k, const std::vector<uint8_t>& xbe, XbeInfo& out, std::string& err);

}  // namespace ngb::kshim
