// SPDX-License-Identifier: GPL-3.0-or-later
#include "nv_capture.hpp"

#include <cstring>

namespace ngb::gfx {

namespace {

constexpr char kMagic[8] = {'N', 'G', 'B', 'C', 'A', 'P', '0', '1'};
constexpr std::uint32_t tag(const char (&t)[5]) {
    return static_cast<std::uint32_t>(static_cast<unsigned char>(t[0])) |
           static_cast<std::uint32_t>(static_cast<unsigned char>(t[1])) << 8 |
           static_cast<std::uint32_t>(static_cast<unsigned char>(t[2])) << 16 |
           static_cast<std::uint32_t>(static_cast<unsigned char>(t[3])) << 24;
}
constexpr std::uint32_t kMeta = tag("META"), kPre = tag("PRE0"), kMthd = tag("MTHD"), kRamin = tag("RAMI"),
                        kRam = tag("RAM0");

void put32(std::vector<std::uint8_t>* o, std::uint32_t v) {
    for (int i = 0; i < 4; ++i) o->push_back(static_cast<std::uint8_t>(v >> (8 * i)));
}
void put64(std::vector<std::uint8_t>* o, std::uint64_t v) {
    for (int i = 0; i < 8; ++i) o->push_back(static_cast<std::uint8_t>(v >> (8 * i)));
}
std::uint32_t get32(const std::uint8_t* p) {
    return static_cast<std::uint32_t>(p[0]) | static_cast<std::uint32_t>(p[1]) << 8 | static_cast<std::uint32_t>(p[2]) << 16 |
           static_cast<std::uint32_t>(p[3]) << 24;
}
std::uint64_t get64(const std::uint8_t* p) { return get32(p) | static_cast<std::uint64_t>(get32(p + 4)) << 32; }

void section(std::vector<std::uint8_t>* o, std::uint32_t t, const void* data, std::size_t n) {
    put32(o, t);
    put64(o, n);
    const auto* b = static_cast<const std::uint8_t*>(data);
    o->insert(o->end(), b, b + n);
}

}  // namespace

void nv_capture_write_prefix(const NvCapture& c, std::uint64_t ram_size, std::vector<std::uint8_t>* out) {
    out->clear();
    out->insert(out->end(), kMagic, kMagic + 8);
    section(out, kMeta, c.meta.data(), c.meta.size());
    std::vector<std::uint8_t> b;
    b.reserve(c.preamble.size() * 8);
    for (const auto& mp : c.preamble) {
        put32(&b, mp.first);
        put32(&b, mp.second);
    }
    section(out, kPre, b.data(), b.size());
    b.clear();
    b.reserve(c.methods.size() * 12);
    for (const NvCaptureMethod& m : c.methods) {
        put32(&b, m.cls);
        put32(&b, m.method);
        put32(&b, m.param);
    }
    section(out, kMthd, b.data(), b.size());
    section(out, kRamin, c.ramin.data(), c.ramin.size());
    put32(out, kRam);   // the RAM section's header; its bytes follow
    put64(out, ram_size);
}

void nv_capture_write(const NvCapture& c, std::vector<std::uint8_t>* out) {
    nv_capture_write_prefix(c, c.ram.size(), out);
    out->insert(out->end(), c.ram.begin(), c.ram.end());
}

bool nv_capture_read(const std::uint8_t* p, std::size_t n, NvCapture* out, std::string* err) {
    auto fail = [err](const char* why) {
        if (err) *err = why;
        return false;
    };
    *out = NvCapture{};
    if (!p || n < 8 || std::memcmp(p, kMagic, 8) != 0) return fail("not a frame capture (bad magic)");
    std::size_t at = 8;
    while (at < n) {
        if (n - at < 12) return fail("truncated section header");
        const std::uint32_t t = get32(p + at);
        const std::uint64_t size = get64(p + at + 4);
        at += 12;
        if (size > n - at) return fail("truncated section");
        const std::uint8_t* d = p + at;
        const auto sz = static_cast<std::size_t>(size);
        if (t == kMeta) {
            out->meta.assign(reinterpret_cast<const char*>(d), sz);
        } else if (t == kPre) {
            if (sz % 8) return fail("malformed preamble");
            out->preamble.reserve(sz / 8);
            for (std::size_t i = 0; i < sz; i += 8) out->preamble.emplace_back(get32(d + i), get32(d + i + 4));
        } else if (t == kMthd) {
            if (sz % 12) return fail("malformed method list");
            out->methods.reserve(sz / 12);
            for (std::size_t i = 0; i < sz; i += 12) out->methods.push_back({get32(d + i), get32(d + i + 4), get32(d + i + 8)});
        } else if (t == kRamin) {
            out->ramin.assign(d, d + sz);
        } else if (t == kRam) {
            out->ram.assign(d, d + sz);
        }
        at += sz;
    }
    return true;
}

const std::uint8_t* NvCaptureMemory::map(std::uint32_t inst, std::uint32_t offset, std::uint32_t len) {
    const auto& ri = c_->ramin;
    if ((inst & 3) || static_cast<std::size_t>(inst) + 12 > ri.size() || len == 0) return nullptr;
    const std::uint32_t flags = get32(&ri[inst]), limit = get32(&ri[inst + 4]), frame = get32(&ri[inst + 8]);
    const std::uint32_t base = ((frame & 0xFFFFF000u) | (flags >> 20)) & 0x07FFFFFFu;
    if (offset > limit || len - 1 > limit - offset) return nullptr;
    const std::uint64_t phys = static_cast<std::uint64_t>(base) + offset;
    if (phys + len > c_->ram.size()) return nullptr;
    return c_->ram.data() + phys;
}

std::uint64_t nv_capture_replay(const NvCapture& c, NvRenderer& r, int passes, Kelvin::ShadowPolicy shadows,
                                const std::function<void(const NvSurface&)>& present, KelvinStats* stats) {
    NvCaptureMemory mem(c);
    Kelvin k(r, &mem);
    k.set_shadow_policy(shadows);
    std::uint64_t flips = 0;
    k.set_present([&](const NvSurface& s) {
        ++flips;
        if (present) present(s);
    });
    for (int pass = 0; pass < (passes < 1 ? 1 : passes); ++pass) {   // each pass starts from the frame's state
        for (const auto& mp : c.preamble) k.method(0x97, mp.first, mp.second);
        for (const NvCaptureMethod& m : c.methods) k.method(m.cls, m.method, m.param);
    }
    if (stats) *stats = k.stats();
    return flips;
}

}  // namespace ngb::gfx
