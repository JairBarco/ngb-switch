// SPDX-License-Identifier: GPL-3.0-or-later
// Rtl* runtime helpers on guest memory: counted strings (ANSI_STRING / UNICODE_STRING: Length u16, MaximumLength
// u16, Buffer u32), conversions, memory helpers, critical sections, time fields, status mapping and the printf
// family used by DbgPrint/RtlSprintf. Character conversions treat the ANSI code page as Latin-1 (code points
// 0x00-0xFF map 1:1; others become '?'); the real kernel's code page tables are not reproduced.
#include <cstdio>
#include <cstring>

#include "kernel.hpp"

namespace ngb::kshim {

namespace {

constexpr uint32_t kStrTag = 0x67727453;  // "Strg"

uint16_t up16(uint16_t c) {
    if (c >= 'a' && c <= 'z') return static_cast<uint16_t>(c - 32);
    if ((c >= 0xE0 && c <= 0xFE && c != 0xF7)) return static_cast<uint16_t>(c - 32);
    if (c == 0xFF) return 0x178;
    return c;
}
uint16_t down16(uint16_t c) {
    if (c >= 'A' && c <= 'Z') return static_cast<uint16_t>(c + 32);
    if ((c >= 0xC0 && c <= 0xDE && c != 0xD7)) return static_cast<uint16_t>(c + 32);
    if (c == 0x178) return 0xFF;
    return c;
}
uint8_t up8(uint8_t c) { return static_cast<uint8_t>(up16(c) > 0xFF ? c : up16(c)); }
uint8_t down8(uint8_t c) { return static_cast<uint8_t>(down16(c)); }

struct Str {  // a counted string header in guest memory
    uint16_t len, max;
    uint32_t buf;
};
Str rd_str(GuestMemory& m, uint32_t va) { return {m.rd16(va), m.rd16(va + 2), m.rd32(va + 4)}; }
void wr_str(GuestMemory& m, uint32_t va, uint16_t len, uint16_t max, uint32_t buf) {
    m.wr16(va, len);
    m.wr16(va + 2, max);
    m.wr32(va + 4, buf);
}

// Days since 1601-01-01 <-> civil date (proleptic Gregorian). Algorithm written from the 400-year cycle structure.
void civil_from_days(int64_t days, int& y, int& m, int& d) {
    days -= 134774;            // -> days since 1970-01-01
    days += 719468;            // -> days since 0000-03-01
    const int64_t era = (days >= 0 ? days : days - 146096) / 146097;
    const int64_t doe = days - era * 146097;
    const int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const int64_t mp = (5 * doy + 2) / 153;
    d = static_cast<int>(doy - (153 * mp + 2) / 5 + 1);
    m = static_cast<int>(mp < 10 ? mp + 3 : mp - 9);
    y = static_cast<int>(yoe + era * 400 + (m <= 2 ? 1 : 0));
}
int64_t days_from_civil(int y, int m, int d) {
    y -= m <= 2 ? 1 : 0;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const int64_t yoe = y - era * 400;
    const int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468 + 134774;
}
bool leap(int y) { return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0; }
int month_days(int y, int m) {
    static const int d[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    return m == 2 && leap(y) ? 29 : d[m - 1];
}

int digit_value(uint32_t c) {
    if (c >= '0' && c <= '9') return static_cast<int>(c - '0');
    if (c >= 'a' && c <= 'z') return static_cast<int>(c - 'a' + 10);
    if (c >= 'A' && c <= 'Z') return static_cast<int>(c - 'A' + 10);
    return 99;
}

// NT RtlCharToInteger rules: leading whitespace, optional sign, base 0 = 10 unless a 0x/0o/0b prefix.
NTSTATUS parse_int(const std::u16string& s, uint32_t base, uint32_t& out) {
    if (base != 0 && base != 2 && base != 8 && base != 10 && base != 16) return st::INVALID_PARAMETER;
    size_t i = 0;
    while (i < s.size() && s[i] <= ' ') ++i;
    bool neg = false;
    if (i < s.size() && (s[i] == '+' || s[i] == '-')) neg = s[i++] == '-';
    if (base == 0) {
        base = 10;
        if (i + 1 < s.size() && s[i] == '0') {
            if (s[i + 1] == 'x') { base = 16; i += 2; }
            else if (s[i + 1] == 'o') { base = 8; i += 2; }
            else if (s[i + 1] == 'b') { base = 2; i += 2; }
        }
    }
    uint32_t v = 0;
    for (; i < s.size(); ++i) {
        const int dv = digit_value(s[i]);
        if (dv >= static_cast<int>(base)) break;
        v = v * base + static_cast<uint32_t>(dv);
    }
    out = neg ? 0u - v : v;
    return st::SUCCESS;
}

std::string to_base(uint32_t v, uint32_t base) {
    std::string s;
    do {
        const uint32_t dv = v % base;
        s.insert(s.begin(), static_cast<char>(dv < 10 ? '0' + dv : 'A' + dv - 10));
        v /= base;
    } while (v);
    return s;
}

}  // namespace

// ---- strings ----

void Kernel::RtlInitAnsiString(uint32_t dst, uint32_t src) {
    if (!src) { wr_str(mem, dst, 0, 0, 0); return; }
    const std::string s = mem.read_cstr(src, 0xFFFE);
    wr_str(mem, dst, static_cast<uint16_t>(s.size()), static_cast<uint16_t>(s.size() + 1), src);
}

void Kernel::RtlInitUnicodeString(uint32_t dst, uint32_t src) {
    if (!src) { wr_str(mem, dst, 0, 0, 0); return; }
    const std::u16string s = mem.read_wstr(src, 0x7FFE);
    wr_str(mem, dst, static_cast<uint16_t>(s.size() * 2), static_cast<uint16_t>(s.size() * 2 + 2), src);
}

NTSTATUS Kernel::RtlAnsiStringToUnicodeString(uint32_t dst, uint32_t src, uint32_t allocate) {
    const Str a = rd_str(mem, src);
    const uint32_t ulen = uint32_t(a.len) * 2;
    if (ulen > 0xFFFC) return st::INVALID_PARAMETER;
    Str d = rd_str(mem, dst);
    if (allocate & 0xFF) {
        d.buf = pool.alloc(ulen + 2, kStrTag);
        if (!d.buf) return st::NO_MEMORY;
        d.max = static_cast<uint16_t>(ulen + 2);
    } else if (d.max < ulen) {
        return st::BUFFER_OVERFLOW;
    }
    for (uint32_t i = 0; i < a.len; ++i) mem.wr16(d.buf + 2 * i, mem.rd8(a.buf + i));
    if (d.max >= ulen + 2) mem.wr16(d.buf + ulen, 0);
    wr_str(mem, dst, static_cast<uint16_t>(ulen), d.max, d.buf);
    return st::SUCCESS;
}

NTSTATUS Kernel::RtlUnicodeStringToAnsiString(uint32_t dst, uint32_t src, uint32_t allocate) {
    const Str u = rd_str(mem, src);
    const uint32_t alen = u.len / 2u;
    Str d = rd_str(mem, dst);
    if (allocate & 0xFF) {
        d.buf = pool.alloc(alen + 1, kStrTag);
        if (!d.buf) return st::NO_MEMORY;
        d.max = static_cast<uint16_t>(alen + 1);
    } else if (d.max < alen) {
        return st::BUFFER_OVERFLOW;
    }
    for (uint32_t i = 0; i < alen; ++i) {
        const uint16_t c = mem.rd16(u.buf + 2 * i);
        mem.wr8(d.buf + i, static_cast<uint8_t>(c > 0xFF ? '?' : c));
    }
    if (d.max > alen) mem.wr8(d.buf + alen, 0);
    wr_str(mem, dst, static_cast<uint16_t>(alen), d.max, d.buf);
    return st::SUCCESS;
}

NTSTATUS Kernel::RtlAppendStringToString(uint32_t dst, uint32_t src) {
    const Str d = rd_str(mem, dst), s = rd_str(mem, src);
    if (uint32_t(d.len) + s.len > d.max) return st::BUFFER_TOO_SMALL;
    mem.move(d.buf + d.len, s.buf, s.len);
    mem.wr16(dst, static_cast<uint16_t>(d.len + s.len));
    return st::SUCCESS;
}

NTSTATUS Kernel::RtlAppendUnicodeStringToString(uint32_t dst, uint32_t src) {
    const Str d = rd_str(mem, dst), s = rd_str(mem, src);
    const uint32_t n = uint32_t(d.len) + s.len;
    if (n > d.max) return st::BUFFER_TOO_SMALL;
    mem.move(d.buf + d.len, s.buf, s.len);
    if (n + 2 <= d.max) mem.wr16(d.buf + n, 0);
    mem.wr16(dst, static_cast<uint16_t>(n));
    return st::SUCCESS;
}

NTSTATUS Kernel::RtlAppendUnicodeToString(uint32_t dst, uint32_t wsz) {
    if (!wsz) return st::SUCCESS;
    const std::u16string w = mem.read_wstr(wsz, 0x7FFE);
    const Str d = rd_str(mem, dst);
    const uint32_t n = uint32_t(d.len) + uint32_t(w.size()) * 2;
    if (n > d.max) return st::BUFFER_TOO_SMALL;
    for (size_t i = 0; i < w.size(); ++i) mem.wr16(d.buf + d.len + 2 * static_cast<uint32_t>(i), w[i]);
    if (n + 2 <= d.max) mem.wr16(d.buf + n, 0);
    mem.wr16(dst, static_cast<uint16_t>(n));
    return st::SUCCESS;
}

NTSTATUS Kernel::RtlCharToInteger(uint32_t str, uint32_t base, uint32_t value_va) {
    const std::string a = mem.read_cstr(str, 256);
    uint32_t v = 0;
    const NTSTATUS s = parse_int(std::u16string(a.begin(), a.end()), base, v);
    if (nt_success(s)) mem.wr32(value_va, v);
    return s;
}

NTSTATUS Kernel::RtlUnicodeStringToInteger(uint32_t str, uint32_t base, uint32_t value_va) {
    uint32_t v = 0;
    const NTSTATUS s = parse_int(read_unicode(str), base, v);
    if (nt_success(s)) mem.wr32(value_va, v);
    return s;
}

NTSTATUS Kernel::RtlIntegerToChar(uint32_t value, uint32_t base, int32_t length, uint32_t out) {
    if (base == 0) base = 10;
    if (base != 2 && base != 8 && base != 10 && base != 16) return st::INVALID_PARAMETER;
    const std::string s = to_base(value, base);
    if (length < static_cast<int32_t>(s.size())) return st::BUFFER_OVERFLOW;
    mem.write(out, s.data(), static_cast<uint32_t>(s.size()));
    if (length > static_cast<int32_t>(s.size())) mem.wr8(out + static_cast<uint32_t>(s.size()), 0);
    return st::SUCCESS;
}

NTSTATUS Kernel::RtlIntegerToUnicodeString(uint32_t value, uint32_t base, uint32_t ustr) {
    if (base == 0) base = 10;
    if (base != 2 && base != 8 && base != 10 && base != 16) return st::INVALID_PARAMETER;
    const std::string s = to_base(value, base);
    const Str d = rd_str(mem, ustr);
    const uint32_t n = static_cast<uint32_t>(s.size()) * 2;
    if (n > d.max) return st::BUFFER_OVERFLOW;
    for (size_t i = 0; i < s.size(); ++i) mem.wr16(d.buf + 2 * static_cast<uint32_t>(i), static_cast<uint8_t>(s[i]));
    if (n + 2 <= d.max) mem.wr16(d.buf + n, 0);
    mem.wr16(ustr, static_cast<uint16_t>(n));
    return st::SUCCESS;
}

uint32_t Kernel::RtlCompareMemory(uint32_t a, uint32_t b, uint32_t len) {
    const uint8_t* pa = mem.ptr(a, len);
    const uint8_t* pb = mem.ptr(b, len);
    if (!pa || !pb) return 0;
    uint32_t i = 0;
    while (i < len && pa[i] == pb[i]) ++i;
    return i;
}

uint32_t Kernel::RtlCompareMemoryUlong(uint32_t src, uint32_t len, uint32_t pattern) {
    uint32_t i = 0;
    for (; i + 4 <= len; i += 4)
        if (mem.rd32(src + i) != pattern) break;
    return i;
}

int32_t Kernel::RtlCompareString(uint32_t a, uint32_t b, uint32_t ci) {
    const Str x = rd_str(mem, a), y = rd_str(mem, b);
    const uint32_t n = x.len < y.len ? x.len : y.len;
    for (uint32_t i = 0; i < n; ++i) {
        uint8_t c1 = mem.rd8(x.buf + i), c2 = mem.rd8(y.buf + i);
        if (ci & 0xFF) { c1 = up8(c1); c2 = up8(c2); }
        if (c1 != c2) return int32_t(c1) - int32_t(c2);
    }
    return int32_t(x.len) - int32_t(y.len);
}

int32_t Kernel::RtlCompareUnicodeString(uint32_t a, uint32_t b, uint32_t ci) {
    const Str x = rd_str(mem, a), y = rd_str(mem, b);
    const uint32_t n = (x.len < y.len ? x.len : y.len) / 2u;
    for (uint32_t i = 0; i < n; ++i) {
        uint16_t c1 = mem.rd16(x.buf + 2 * i), c2 = mem.rd16(y.buf + 2 * i);
        if (ci & 0xFF) { c1 = up16(c1); c2 = up16(c2); }
        if (c1 != c2) return int32_t(c1) - int32_t(c2);
    }
    return int32_t(x.len) - int32_t(y.len);
}

uint32_t Kernel::RtlEqualString(uint32_t a, uint32_t b, uint32_t ci) {
    return mem.rd16(a) == mem.rd16(b) && RtlCompareString(a, b, ci) == 0 ? 1 : 0;
}

uint32_t Kernel::RtlEqualUnicodeString(uint32_t a, uint32_t b, uint32_t ci) {
    return mem.rd16(a) == mem.rd16(b) && RtlCompareUnicodeString(a, b, ci) == 0 ? 1 : 0;
}

void Kernel::RtlCopyString(uint32_t dst, uint32_t src) {
    if (!src) { mem.wr16(dst, 0); return; }
    const Str d = rd_str(mem, dst), s = rd_str(mem, src);
    const uint16_t n = s.len < d.max ? s.len : d.max;
    mem.move(d.buf, s.buf, n);
    mem.wr16(dst, n);
}

void Kernel::RtlCopyUnicodeString(uint32_t dst, uint32_t src) {
    if (!src) { mem.wr16(dst, 0); return; }
    const Str d = rd_str(mem, dst), s = rd_str(mem, src);
    const uint16_t n = static_cast<uint16_t>((s.len < d.max ? s.len : d.max) & ~1u);
    mem.move(d.buf, s.buf, n);
    if (n + 2u <= d.max) mem.wr16(d.buf + n, 0);
    mem.wr16(dst, n);
}

uint32_t Kernel::RtlCreateUnicodeString(uint32_t dst, uint32_t wsz) {
    const std::u16string w = mem.read_wstr(wsz, 0x7FFE);
    const uint32_t bytes = static_cast<uint32_t>(w.size()) * 2 + 2;
    const uint32_t buf = pool.alloc(bytes, kStrTag);
    if (!buf) return 0;
    for (size_t i = 0; i < w.size(); ++i) mem.wr16(buf + 2 * static_cast<uint32_t>(i), w[i]);
    mem.wr16(buf + bytes - 2, 0);
    wr_str(mem, dst, static_cast<uint16_t>(bytes - 2), static_cast<uint16_t>(bytes), buf);
    return 1;
}

uint16_t Kernel::RtlDowncaseUnicodeChar(uint16_t c) { return down16(c); }
uint16_t Kernel::RtlUpcaseUnicodeChar(uint16_t c) { return up16(c); }

namespace {
NTSTATUS case_unicode(Kernel& k, uint32_t dst, uint32_t src, uint32_t allocate, bool upper) {
    const Str s = rd_str(k.mem, src);
    Str d = rd_str(k.mem, dst);
    if (allocate & 0xFF) {
        d.buf = k.pool.alloc(s.len + 2u, kStrTag);
        if (!d.buf) return st::NO_MEMORY;
        d.max = static_cast<uint16_t>(s.len + 2);
    } else if (d.max < s.len) {
        return st::BUFFER_OVERFLOW;
    }
    for (uint32_t i = 0; i < s.len / 2u; ++i) {
        const uint16_t c = k.mem.rd16(s.buf + 2 * i);
        k.mem.wr16(d.buf + 2 * i, upper ? up16(c) : down16(c));
    }
    wr_str(k.mem, dst, s.len, d.max, d.buf);
    return st::SUCCESS;
}
}  // namespace

NTSTATUS Kernel::RtlDowncaseUnicodeString(uint32_t dst, uint32_t src, uint32_t a) { return case_unicode(*this, dst, src, a, false); }
NTSTATUS Kernel::RtlUpcaseUnicodeString(uint32_t dst, uint32_t src, uint32_t a) { return case_unicode(*this, dst, src, a, true); }
uint8_t Kernel::RtlLowerChar(uint8_t c) { return down8(c); }
uint8_t Kernel::RtlUpperChar(uint8_t c) { return up8(c); }

void Kernel::RtlUpperString(uint32_t dst, uint32_t src) {
    const Str d = rd_str(mem, dst), s = rd_str(mem, src);
    const uint16_t n = s.len < d.max ? s.len : d.max;
    for (uint32_t i = 0; i < n; ++i) mem.wr8(d.buf + i, up8(mem.rd8(s.buf + i)));
    mem.wr16(dst, n);
}

void Kernel::RtlFreeAnsiString(uint32_t s) {
    const uint32_t buf = mem.rd32(s + 4);
    if (buf) pool.free(buf);
    wr_str(mem, s, 0, 0, 0);
}
void Kernel::RtlFreeUnicodeString(uint32_t s) { RtlFreeAnsiString(s); }

// ---- memory ----

void Kernel::RtlFillMemory(uint32_t dst, uint32_t len, uint8_t fill) { mem.fill(dst, fill, len); }
void Kernel::RtlFillMemoryUlong(uint32_t dst, uint32_t len, uint32_t pattern) {
    for (uint32_t i = 0; i + 4 <= len; i += 4) mem.wr32(dst + i, pattern);
}
void Kernel::RtlMoveMemory(uint32_t dst, uint32_t src, uint32_t len) { mem.move(dst, src, len); }
void Kernel::RtlZeroMemory(uint32_t dst, uint32_t len) { mem.fill(dst, 0, len); }
uint32_t Kernel::RtlUlongByteSwap(uint32_t v) const {
    return (v >> 24) | ((v >> 8) & 0xFF00) | ((v << 8) & 0xFF0000) | (v << 24);
}
uint16_t Kernel::RtlUshortByteSwap(uint16_t v) const { return static_cast<uint16_t>((v >> 8) | (v << 8)); }

NTSTATUS Kernel::RtlMultiByteToUnicodeN(uint32_t ustr, uint32_t max_bytes, uint32_t out_va, uint32_t mb, uint32_t mb_bytes) {
    const uint32_t n = mb_bytes < max_bytes / 2 ? mb_bytes : max_bytes / 2;
    for (uint32_t i = 0; i < n; ++i) mem.wr16(ustr + 2 * i, mem.rd8(mb + i));
    if (out_va) mem.wr32(out_va, n * 2);
    return st::SUCCESS;
}
NTSTATUS Kernel::RtlMultiByteToUnicodeSize(uint32_t out_va, uint32_t, uint32_t mb_bytes) {
    mem.wr32(out_va, mb_bytes * 2);
    return st::SUCCESS;
}
namespace {
NTSTATUS to_mb(Kernel& k, uint32_t mb, uint32_t max, uint32_t out_va, uint32_t u, uint32_t ub, bool upper) {
    const uint32_t n = ub / 2 < max ? ub / 2 : max;
    for (uint32_t i = 0; i < n; ++i) {
        uint16_t c = k.mem.rd16(u + 2 * i);
        if (upper) c = up16(c);
        k.mem.wr8(mb + i, static_cast<uint8_t>(c > 0xFF ? '?' : c));
    }
    if (out_va) k.mem.wr32(out_va, n);
    return st::SUCCESS;
}
}  // namespace
NTSTATUS Kernel::RtlUnicodeToMultiByteN(uint32_t mb, uint32_t max, uint32_t out_va, uint32_t u, uint32_t ub) {
    return to_mb(*this, mb, max, out_va, u, ub, false);
}
NTSTATUS Kernel::RtlUpcaseUnicodeToMultiByteN(uint32_t mb, uint32_t max, uint32_t out_va, uint32_t u, uint32_t ub) {
    return to_mb(*this, mb, max, out_va, u, ub, true);
}
NTSTATUS Kernel::RtlUnicodeToMultiByteSize(uint32_t out_va, uint32_t, uint32_t ub) {
    mem.wr32(out_va, ub / 2);
    return st::SUCCESS;
}

// ---- large integers ----

uint64_t Kernel::RtlExtendedIntegerMultiply(int64_t a, int32_t b) { return static_cast<uint64_t>(a) * static_cast<uint64_t>(int64_t(b)); }

uint64_t Kernel::RtlExtendedLargeIntegerDivide(uint64_t dividend, uint32_t divisor, uint32_t rem_va) {
    if (!divisor) {
        diag.error("RtlExtendedLargeIntegerDivide: division by zero (STATUS_INTEGER_DIVIDE_BY_ZERO)");
        return 0;
    }
    if (rem_va) mem.wr32(rem_va, static_cast<uint32_t>(dividend % divisor));
    return dividend / divisor;
}

uint64_t Kernel::RtlExtendedMagicDivide(int64_t dividend, uint64_t magic, uint8_t shift) {
    const bool neg = dividend < 0;
    const uint64_t a = neg ? 0 - static_cast<uint64_t>(dividend) : static_cast<uint64_t>(dividend);
    // High 64 bits of the 128-bit product, computed with 32-bit halves (portable, no __int128).
    const uint64_t al = a & 0xFFFFFFFFu, ah = a >> 32, bl = magic & 0xFFFFFFFFu, bh = magic >> 32;
    const uint64_t ll = al * bl, lh = al * bh, hl = ah * bl, hh = ah * bh;
    const uint64_t mid = (ll >> 32) + (lh & 0xFFFFFFFFu) + (hl & 0xFFFFFFFFu);
    const uint64_t hi = hh + (lh >> 32) + (hl >> 32) + (mid >> 32);
    const uint64_t q = shift >= 64 ? 0 : hi >> shift;
    return neg ? 0 - q : q;
}

// ---- critical sections (RTL_CRITICAL_SECTION: sync event @0, LockCount @0x10, RecursionCount @0x14,
//      OwningThread @0x18). LockCount starts at -1; each enter increments it. ----

namespace {
uint32_t owner_id(ISched& s) {
    const uint32_t o = s.current_thread_object();
    return o ? o : s.current_thread();
}
}  // namespace

void Kernel::RtlInitializeCriticalSection(uint32_t cs) {
    KeInitializeEvent(cs, 1, 0);
    mem.wr32(cs + 0x10, 0xFFFFFFFFu);
    mem.wr32(cs + 0x14, 0);
    mem.wr32(cs + 0x18, 0);
}

void Kernel::RtlEnterCriticalSection(uint32_t cs) {
    const uint32_t me = owner_id(sched);
    const int32_t lc = static_cast<int32_t>(mem.rd32(cs + 0x10)) + 1;
    mem.wr32(cs + 0x10, static_cast<uint32_t>(lc));
    if (lc == 0) {
        mem.wr32(cs + 0x18, me);
        mem.wr32(cs + 0x14, 1);
        return;
    }
    if (mem.rd32(cs + 0x18) == me) {
        mem.wr32(cs + 0x14, mem.rd32(cs + 0x14) + 1);
        return;
    }
    do_wait(&cs, 1, false, false, 0, "RtlEnterCriticalSection");
    mem.wr32(cs + 0x18, me);
    mem.wr32(cs + 0x14, 1);
}

void Kernel::RtlEnterCriticalSectionAndRegion(uint32_t cs) { RtlEnterCriticalSection(cs); }

// The uncontended cases of RtlEnterCriticalSection / RtlLeaveCriticalSection, without the export lookup and the
// bridge (declared in kernel.hpp). The guest writes are the ones the full functions above make, in the same order;
// eax, ecx and edx are left alone, as the bridges leave them (both exports return nothing).
bool Kernel::fast_call(uint32_t ordinal, CpuRegs& r) {
    static constexpr uint32_t kEnter = 277, kLeave = 294;  // exports.def
    if (ordinal != kEnter && ordinal != kLeave) return false;
    // valid() first: ptr() would report a fault for a bad address, which is the full path's business.
    if (!mem.valid(r.esp, 8)) return false;
    uint32_t cs;
    std::memcpy(&cs, mem.ptr(r.esp + 4, 4), 4);
    if (!mem.valid(cs, 0x1C)) return false;
    uint8_t* p = mem.ptr(cs, 0x1C);
    auto get = [p](unsigned o) { uint32_t v; std::memcpy(&v, p + o, 4); return v; };
    auto put = [p](unsigned o, uint32_t v) { std::memcpy(p + o, &v, 4); };
    const uint32_t me = owner_id(sched);
    const uint32_t lock = get(0x10), owner = get(0x18), rec = get(0x14);
    if (ordinal == kEnter) {
        const int32_t lc = static_cast<int32_t>(lock) + 1;
        if (lc != 0 && owner != me) return false;  // held by another thread: the full path waits
        tick();
        put(0x10, static_cast<uint32_t>(lc));
        if (lc == 0) {
            put(0x18, me);
            put(0x14, 1);
        } else {
            put(0x14, rec + 1);
        }
    } else {
        if (owner != me) return false;  // the full path reports the error
        const int32_t lc = static_cast<int32_t>(lock) - 1;
        if (rec - 1 == 0 && lc >= 0) return false;  // a waiter to wake: the full path sets the event
        tick();
        put(0x14, rec - 1);
        put(0x10, static_cast<uint32_t>(lc));
        if (rec - 1 == 0) put(0x18, 0);
    }
    r.esp += 8;  // return address and the one stdcall argument
    return true;
}

void Kernel::RtlLeaveCriticalSection(uint32_t cs) {
    if (mem.rd32(cs + 0x18) != owner_id(sched)) {
        diag.error("RtlLeaveCriticalSection: " + hex32(cs) + " is not owned by the current thread");
        return;
    }
    const uint32_t rec = mem.rd32(cs + 0x14) - 1;
    mem.wr32(cs + 0x14, rec);
    const int32_t lc = static_cast<int32_t>(mem.rd32(cs + 0x10)) - 1;
    mem.wr32(cs + 0x10, static_cast<uint32_t>(lc));
    if (rec) return;
    mem.wr32(cs + 0x18, 0);
    if (lc >= 0) KeSetEvent(cs, 0, 0);  // someone is waiting: hand over
}

void Kernel::RtlLeaveCriticalSectionAndRegion(uint32_t cs) { RtlLeaveCriticalSection(cs); }

uint32_t Kernel::RtlTryEnterCriticalSection(uint32_t cs) {
    const uint32_t me = owner_id(sched);
    if (mem.rd32(cs + 0x10) == 0xFFFFFFFFu) {
        mem.wr32(cs + 0x10, 0);
        mem.wr32(cs + 0x18, me);
        mem.wr32(cs + 0x14, 1);
        return 1;
    }
    if (mem.rd32(cs + 0x18) == me) {
        mem.wr32(cs + 0x10, mem.rd32(cs + 0x10) + 1);
        mem.wr32(cs + 0x14, mem.rd32(cs + 0x14) + 1);
        return 1;
    }
    return 0;
}

// ---- status mapping ----

uint32_t Kernel::RtlNtStatusToDosError(NTSTATUS s) const {
    if ((s & 0xFFFF0000u) == 0xC0070000u || (s & 0xFFFF0000u) == 0x80070000u) return s & 0xFFFF;  // FACILITY_WIN32
    struct M { NTSTATUS s; uint32_t e; };
    static const M map[] = {
        {st::SUCCESS, 0},           {st::TIMEOUT, 258},           {st::PENDING, 997},          {st::BUFFER_OVERFLOW, 234},
        {st::NO_MORE_FILES, 18},    {st::UNSUCCESSFUL, 31},       {st::NOT_IMPLEMENTED, 1},    {st::INVALID_INFO_CLASS, 87},
        {st::INFO_LENGTH_MISMATCH, 24}, {st::ACCESS_VIOLATION, 998}, {st::INVALID_HANDLE, 6},  {st::INVALID_PARAMETER, 87},
        {st::NO_SUCH_FILE, 2},      {st::END_OF_FILE, 38},        {st::NO_MEMORY, 8},          {st::CONFLICTING_ADDRESSES, 487},
        {st::ACCESS_DENIED, 5},     {st::BUFFER_TOO_SMALL, 122},  {st::OBJECT_TYPE_MISMATCH, 6}, {st::OBJECT_NAME_INVALID, 123},
        {st::OBJECT_NAME_NOT_FOUND, 2}, {st::OBJECT_NAME_COLLISION, 183}, {st::OBJECT_PATH_NOT_FOUND, 3},
        {st::SEMAPHORE_LIMIT_EXCEEDED, 298}, {st::MUTANT_NOT_OWNED, 288}, {st::DELETE_PENDING, 5},
        {st::INSUFFICIENT_RESOURCES, 1450}, {st::MEDIA_WRITE_PROTECTED, 19}, {st::FILE_IS_A_DIRECTORY, 5},
        {st::NOT_SUPPORTED, 50},    {st::NOT_A_DIRECTORY, 267},   {st::DIRECTORY_NOT_EMPTY, 145}, {st::DISK_FULL, 112},
        {st::CANNOT_DELETE, 5},     {st::OBJECT_NAME_EXISTS, 183}, {st::INVALID_PAGE_PROTECTION, 1009},
        {st::MEMORY_NOT_ALLOCATED, 487},
    };
    for (const auto& m : map)
        if (m.s == s) return m.e;
    return 317;  // ERROR_MR_MID_NOT_FOUND, what NT returns for an unmapped status
}

// ---- time fields (TIME_FIELDS: Year, Month, Day, Hour, Minute, Second, Milliseconds, Weekday as SHORT) ----

void Kernel::RtlTimeToTimeFields(uint32_t time_va, uint32_t fields_va) {
    const uint64_t t = mem.rd64(time_va);
    const uint64_t ms_total = t / 10000;
    const int64_t days = static_cast<int64_t>(ms_total / 86400000ull);
    uint64_t rem = ms_total % 86400000ull;
    int y, m, d;
    civil_from_days(days, y, m, d);
    const uint16_t v[8] = {static_cast<uint16_t>(y), static_cast<uint16_t>(m), static_cast<uint16_t>(d),
                           static_cast<uint16_t>(rem / 3600000), static_cast<uint16_t>(rem / 60000 % 60),
                           static_cast<uint16_t>(rem / 1000 % 60), static_cast<uint16_t>(rem % 1000),
                           static_cast<uint16_t>((days + 1) % 7)};  // 1601-01-01 was a Monday (1)
    for (int i = 0; i < 8; ++i) mem.wr16(fields_va + 2 * i, v[i]);
}

uint32_t Kernel::RtlTimeFieldsToTime(uint32_t fields_va, uint32_t time_va) {
    int16_t f[7];
    for (int i = 0; i < 7; ++i) f[i] = static_cast<int16_t>(mem.rd16(fields_va + 2 * i));
    const int y = f[0], mo = f[1], d = f[2], h = f[3], mi = f[4], s = f[5], ms = f[6];
    if (y < 1601 || mo < 1 || mo > 12 || d < 1 || d > month_days(y, mo) || h < 0 || h > 23 || mi < 0 || mi > 59 ||
        s < 0 || s > 59 || ms < 0 || ms > 999)
        return 0;
    const int64_t days = days_from_civil(y, mo, d);
    const uint64_t t = ((uint64_t(days) * 86400ull + uint64_t(h) * 3600 + uint64_t(mi) * 60 + uint64_t(s)) * 1000 +
                        uint64_t(ms)) * 10000ull;
    mem.wr64(time_va, t);
    return 1;
}

void Kernel::RtlMapGenericMask(uint32_t mask_va, uint32_t mapping_va) {
    uint32_t m = mem.rd32(mask_va);
    const uint32_t bits[4] = {fa::GENERIC_READ, fa::GENERIC_WRITE, fa::GENERIC_EXECUTE, fa::GENERIC_ALL};
    for (int i = 0; i < 4; ++i) {
        if (m & bits[i]) {
            m &= ~bits[i];
            m |= mem.rd32(mapping_va + 4 * i);
        }
    }
    mem.wr32(mask_va, m);
}

void Kernel::RtlAssert(uint32_t assertion, uint32_t file, uint32_t line, uint32_t message) {
    diag.error("RtlAssert: '" + mem.read_cstr(assertion, 512) + "' failed at " + mem.read_cstr(file, 512) + ":" +
               std::to_string(line) + (message ? " " + mem.read_cstr(message, 512) : std::string()));
}

void Kernel::RtlRip(uint32_t api, uint32_t expression, uint32_t message) {
    diag.fatal("RtlRip: " + (api ? mem.read_cstr(api, 256) : std::string("?")) + ": " +
               (expression ? mem.read_cstr(expression, 512) : std::string()) + " " +
               (message ? mem.read_cstr(message, 512) : std::string()));
}

// ---- printf family ----

std::string Kernel::format(uint32_t fmt_va, uint32_t args) {
    const std::string f = mem.read_cstr(fmt_va, 4096);
    std::string out;
    auto next32 = [&]() { const uint32_t v = mem.rd32(args); args += 4; return v; };
    auto next64 = [&]() { const uint64_t v = mem.rd64(args); args += 8; return v; };
    for (size_t i = 0; i < f.size(); ++i) {
        if (f[i] != '%') { out.push_back(f[i]); continue; }
        std::string spec = "%";
        size_t j = i + 1;
        while (j < f.size() && std::string("-+ #0").find(f[j]) != std::string::npos) spec.push_back(f[j++]);
        if (j < f.size() && f[j] == '*') { spec += std::to_string(static_cast<int32_t>(next32())); ++j; }
        while (j < f.size() && f[j] >= '0' && f[j] <= '9') spec.push_back(f[j++]);
        if (j < f.size() && f[j] == '.') {
            spec.push_back(f[j++]);
            if (j < f.size() && f[j] == '*') { spec += std::to_string(static_cast<int32_t>(next32())); ++j; }
            while (j < f.size() && f[j] >= '0' && f[j] <= '9') spec.push_back(f[j++]);
        }
        bool wide = false, big = false;
        if (j < f.size() && f[j] == 'h') ++j;
        else if (j + 1 < f.size() && f[j] == 'l' && f[j + 1] == 'l') { big = true; j += 2; }
        else if (j + 2 < f.size() && f.compare(j, 3, "I64") == 0) { big = true; j += 3; }
        else if (j < f.size() && (f[j] == 'l' || f[j] == 'w')) { wide = true; ++j; }
        if (j >= f.size()) { out += f.substr(i); break; }
        const char c = f[j];
        char buf[128];
        switch (c) {
            case 'd': case 'i':
                if (big) std::snprintf(buf, sizeof buf, (spec + "lld").c_str(), static_cast<long long>(next64()));
                else std::snprintf(buf, sizeof buf, (spec + "d").c_str(), static_cast<int32_t>(next32()));
                out += buf;
                break;
            case 'u': case 'x': case 'X': case 'o':
                if (big) std::snprintf(buf, sizeof buf, (spec + "ll" + c).c_str(), static_cast<unsigned long long>(next64()));
                else std::snprintf(buf, sizeof buf, (spec + c).c_str(), next32());
                out += buf;
                break;
            case 'p':
                std::snprintf(buf, sizeof buf, "%08X", next32());
                out += buf;
                break;
            case 'c': out.push_back(static_cast<char>(next32())); break;
            case 'C': {
                const uint32_t ch = next32();
                out.push_back(static_cast<char>(ch > 0xFF ? '?' : ch));
                break;
            }
            case 's': case 'S': {
                const uint32_t p = next32();
                std::string s;
                if (!p) s = "(null)";
                else if (wide || c == 'S') {
                    for (char16_t ch : mem.read_wstr(p, 1024)) s.push_back(static_cast<char>(ch > 0xFF ? '?' : ch));
                } else s = mem.read_cstr(p, 4096);
                if (spec.size() > 1) {
                    std::vector<char> tmp(s.size() + 256);
                    std::snprintf(tmp.data(), tmp.size(), (spec + "s").c_str(), s.c_str());
                    out += tmp.data();
                } else {
                    out += s;
                }
                break;
            }
            case 'Z': {  // NT: %Z = ANSI_STRING*, %wZ = UNICODE_STRING*
                const uint32_t p = next32();
                if (!p) out += "(null)";
                else if (wide) for (char16_t ch : read_unicode(p)) out.push_back(static_cast<char>(ch > 0xFF ? '?' : ch));
                else out += read_ansi(p);
                break;
            }
            case '%': out.push_back('%'); break;
            default:
                out += spec;
                out.push_back(c);
                break;
        }
        i = j;
    }
    return out;
}

uint32_t Kernel::DbgPrintFrom(uint32_t fmt, uint32_t args) {
    std::string s = format(fmt, args);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
    diag.info("DbgPrint: " + s);
    return st::SUCCESS;
}

int32_t Kernel::RtlSnprintfFrom(uint32_t buf, uint32_t count, uint32_t fmt, uint32_t args) {
    const std::string s = format(fmt, args);
    const uint32_t n = static_cast<uint32_t>(s.size());
    if (n < count) {
        mem.write(buf, s.data(), n);
        mem.wr8(buf + n, 0);
        return static_cast<int32_t>(n);
    }
    mem.write(buf, s.data(), count);  // _snprintf: truncated, not terminated
    return n == count ? static_cast<int32_t>(n) : -1;
}

int32_t Kernel::RtlSprintfFrom(uint32_t buf, uint32_t fmt, uint32_t args) {
    const std::string s = format(fmt, args);
    const uint32_t n = static_cast<uint32_t>(s.size());
    if (!mem.valid(buf, n + 1)) {
        diag.error("RtlSprintf: output of " + std::to_string(n + 1) + " bytes does not fit at " + hex32(buf));
        return -1;
    }
    mem.write(buf, s.data(), n);
    mem.wr8(buf + n, 0);
    return static_cast<int32_t>(n);
}

}  // namespace ngb::kshim
