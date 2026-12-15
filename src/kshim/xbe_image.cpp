// SPDX-License-Identifier: GPL-3.0-or-later
#include "xbe_image.hpp"

#include <cstdio>
#include <cstring>

#include "kernel.hpp"

namespace ngb::kshim {

namespace {
constexpr uint32_t kEntryRetail = 0xA8FC57AB, kEntryDebug = 0x94859D4B;  // format facts (xbe.py, xboxdevwiki)
constexpr uint32_t kThunkRetail = 0x5B6D40B6, kThunkDebug = 0xEFB1F152;
constexpr uint32_t kSectionHeaderSize = 56;
constexpr uint32_t kMaxSections = 256;

uint32_t u32(const std::vector<uint8_t>& b, size_t off) {
    uint32_t v;
    std::memcpy(&v, b.data() + off, 4);  // XBE is little-endian, as are both hosts (arm64, x86_64)
    return v;
}

std::string hx(uint32_t v) {
    char s[16];
    std::snprintf(s, sizeof s, "0x%08X", v);
    return s;
}
}  // namespace

bool parse_xbe(const std::vector<uint8_t>& x, XbeInfo& o, std::string& err) {
    o = XbeInfo{};
    if (x.size() < 0x178 || std::memcmp(x.data(), "XBEH", 4) != 0) {
        err = "not an XBE (no XBEH magic or shorter than the image header)";
        return false;
    }
    o.base = u32(x, 0x104);
    o.headers_size = u32(x, 0x108);
    o.image_size = u32(x, 0x10C);
    o.cert_va = u32(x, 0x118);
    const uint32_t nsect = u32(x, 0x11C), sect_va = u32(x, 0x120);
    const uint32_t entry_raw = u32(x, 0x128), thunk_raw = u32(x, 0x158);
    o.tls = u32(x, 0x12C);
    if (o.headers_size > x.size() || o.headers_size < 0x178) {
        err = "header size " + hx(o.headers_size) + " is outside the file";
        return false;
    }
    // The image span must fit the 32-bit address space and hold the headers (they are copied to the base).
    if (uint64_t(o.base) + o.image_size > 0x100000000ull || o.headers_size > o.image_size) {
        err = "image span " + hx(o.base) + " (+" + hx(o.image_size) + ") is not a valid 32-bit range holding the headers";
        return false;
    }
    if (nsect == 0 || nsect > kMaxSections) {
        err = "implausible section count " + std::to_string(nsect);
        return false;
    }
    auto in_image = [&](uint32_t va) { return va >= o.base && uint64_t(va) < uint64_t(o.base) + o.image_size; };
    const uint32_t er = entry_raw ^ kEntryRetail, ed = entry_raw ^ kEntryDebug;
    if (in_image(er)) {
        o.entry = er;
    } else if (in_image(ed)) {
        o.entry = ed;
        o.debug_keys = true;
    } else {
        err = "entry point decodes outside the image with both keys";
        return false;
    }
    o.thunk = thunk_raw ^ (o.debug_keys ? kThunkDebug : kThunkRetail);
    auto hdr_off = [&](uint32_t va, uint32_t len, size_t& off) {
        if (va < o.base || uint64_t(va - o.base) + len > o.headers_size) return false;
        off = va - o.base;
        return true;
    };
    size_t co;
    if (hdr_off(o.cert_va, 0x0C, co)) o.title_id = u32(x, co + 8);
    size_t so;
    if (!hdr_off(sect_va, nsect * kSectionHeaderSize, so)) {
        err = "section table is outside the headers";
        return false;
    }
    for (uint32_t i = 0; i < nsect; ++i) {
        const size_t p = so + size_t(i) * kSectionHeaderSize;
        XbeSection s;
        s.flags = u32(x, p);
        s.va = u32(x, p + 4);
        s.vsize = u32(x, p + 8);
        s.raw = u32(x, p + 0xC);
        s.rsize = u32(x, p + 0x10);
        s.header_va = sect_va + i * kSectionHeaderSize;
        if (uint64_t(s.raw) + s.rsize > x.size()) {
            err = "section " + std::to_string(i) + " raw data is outside the file";
            return false;
        }
        // Sections live inside the image span the loader claims: otherwise a crafted header could load over kernel
        // data or the alias window (the span check above makes va + vsize overflow-free).
        if (s.va < o.base || uint64_t(s.va) + s.vsize > uint64_t(o.base) + o.image_size) {
            err = "section " + std::to_string(i) + " at " + hx(s.va) + " (+" + hx(s.vsize) + ") is outside the image";
            return false;
        }
        if (s.executable() && s.vsize) {
            if (!o.code_lo || s.va < o.code_lo) o.code_lo = s.va;
            if (s.va + s.vsize > o.code_hi) o.code_hi = s.va + s.vsize;
        }
        o.sections.push_back(s);
    }
    return true;
}

bool load_xbe(Kernel& k, const std::vector<uint8_t>& x, XbeInfo& o, std::string& err) {
    if (!parse_xbe(x, o, err)) return false;
    // The whole image span belongs to the title: no allocation may land in it (PAGE_EXECUTE_READWRITE, 0x40).
    if (!k.mm.claim_fixed(o.base, o.image_size, MemKind::Image, 0x40, "XBE image")) {
        err = "image span " + hx(o.base) + " (+" + hx(o.image_size) + ") is not free guest memory";
        return false;
    }
    if (!k.mem.write(o.base, x.data(), o.headers_size)) {
        err = "headers do not fit guest memory at " + hx(o.base);
        return false;
    }
    const std::vector<uint8_t>* src = &x;
    k.section_reader = [src](uint32_t raw, uint32_t size, uint8_t* dst) {
        if (uint64_t(raw) + size > src->size()) return false;
        std::memcpy(dst, src->data() + raw, size);
        return true;
    };
    for (const XbeSection& s : o.sections) {
        if (!k.mem.valid(s.va, s.vsize)) {
            err = "section at " + hx(s.va) + " (+" + hx(s.vsize) + ") is outside guest memory";
            return false;
        }
        if (!s.preload()) continue;
        if (k.XeLoadSection(s.header_va) != st::SUCCESS) {
            err = "loading the preload section at " + hx(s.va) + " failed";
            return false;
        }
    }
    if (o.title_id) {
        char t[16];
        std::snprintf(t, sizeof t, "%08X", o.title_id);
        k.cfg.roots.title_id = t;
    }
    return true;
}

}  // namespace ngb::kshim
