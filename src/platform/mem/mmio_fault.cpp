// SPDX-License-Identifier: GPL-3.0-or-later
#include "mmio_fault.hpp"

namespace ngb::mem {
namespace {

uint64_t xreg(const FaultContext& c, uint8_t r) { return r == 31 ? 0 : c.x[r]; }       // XZR
uint64_t& base_ref(FaultContext& c, uint8_t r) { return r == 31 ? c.sp : c.x[r]; }   // SP
uint64_t base_val(const FaultContext& c, uint8_t r) { return r == 31 ? c.sp : c.x[r]; }

uint64_t extend_value(uint64_t raw, const LdSt& d) {
    if (d.sign_extend) {
        const unsigned w = d.size * 8u;
        const uint64_t m = uint64_t(1) << (w - 1);
        raw = (raw ^ m) - m;
    }
    return d.dest64 ? raw : (raw & 0xFFFFFFFFull);
}

}  // namespace

const char* to_string(FaultResult r) {
    switch (r) {
    case FaultResult::Handled: return "handled";
    case FaultResult::Undecodable: return "undecodable instruction";
    case FaultResult::OutsideWindow: return "address outside the guest window";
    case FaultResult::AddressMismatch: return "fault address does not match the decoded access";
    case FaultResult::NotMmio: return "no MMIO device at this guest address";
    case FaultResult::DeviceRejected: return "device rejected the access";
    }
    return "?";
}

uint64_t effective_address(const LdSt& d, const FaultContext& ctx) {
    const uint64_t base = base_val(ctx, d.rn);
    if (d.reg_offset) {
        uint64_t idx = xreg(ctx, d.rm);
        switch (d.extend) {
        case Extend::Uxtw: idx = uint32_t(idx); break;
        case Extend::Sxtw: idx = uint64_t(int64_t(int32_t(uint32_t(idx)))); break;
        default: break;
        }
        return base + (idx << d.shift);
    }
    if (d.mode == AddrMode::PostIndex) return base;
    return base + uint64_t(d.imm);
}

FaultResult handle_mmio_fault(MmioBus& bus, const GuestWindow& window, FaultContext& ctx, uint32_t insn,
                              uint64_t fault_addr, FaultLog* log) {
    struct Scope {  // the devices called below run in fault-handler context (async-signal rules, ADR 0033 section 2)
        bool prev = detail::t_in_fault;
        Scope() { detail::t_in_fault = true; }
        ~Scope() { detail::t_in_fault = prev; }
    } scope;
    LdSt d;
    FaultRecord rec{ctx.pc, 0, insn, 0, 0, FaultResult::Undecodable};
    auto done = [&](FaultResult r) {
        rec.result = r;
        if (log) log->record(rec);
        return r;
    };
    if (!decode_ldst(insn, d)) return done(FaultResult::Undecodable);

    const uint64_t ea = effective_address(d, ctx);
    const uint32_t total = access_bytes(d);
    rec.size = uint8_t(total);
    rec.write = d.load ? 0 : 1;
    // window.size < total would underflow the subtraction below, so reject it first.
    if (window.size < total || ea < window.host_base || ea - window.host_base > window.size - total)
        return done(FaultResult::OutsideWindow);
    if (fault_addr != 0 && (fault_addr < ea || fault_addr - ea >= total)) return done(FaultResult::AddressMismatch);
    const uint32_t guest = uint32_t(ea - window.host_base);
    rec.guest_addr = guest;
    if (bus.find(guest, total) < 0) return done(FaultResult::NotMmio);

    // Split into bus accesses of at most 8 bytes: element i, part p.
    const unsigned parts = d.size == 16 ? 2 : 1;
    const unsigned part_size = d.size == 16 ? 8 : d.size;
    uint64_t val[4] = {};  // [element * parts + part]

    if (d.load) {
        // Read everything first: registers change only if every read succeeded.
        for (unsigned e = 0; e < d.count; ++e)
            for (unsigned p = 0; p < parts; ++p)
                if (!bus.read(guest + e * d.size + p * 8, part_size, val[e * parts + p]))
                    return done(FaultResult::DeviceRejected);
        const uint8_t regs[2] = {d.rt, d.rt2};
        for (unsigned e = 0; e < d.count; ++e) {
            const uint8_t r = regs[e];
            if (d.simd) {
                ctx.v[r].lo = val[e * parts];
                ctx.v[r].hi = parts == 2 ? val[e * parts + 1] : 0;  // a scalar load clears the rest of Vt
            } else if (r != 31) {
                ctx.x[r] = extend_value(val[e], d);
            }
        }
    } else {
        const uint8_t regs[2] = {d.rt, d.rt2};
        for (unsigned e = 0; e < d.count; ++e) {
            const uint8_t r = regs[e];
            if (d.simd) {
                val[e * parts] = ctx.v[r].lo;
                if (parts == 2) val[e * parts + 1] = ctx.v[r].hi;
            } else {
                val[e] = xreg(ctx, r);
            }
        }
        for (unsigned e = 0; e < d.count; ++e)
            for (unsigned p = 0; p < parts; ++p)
                if (!bus.write(guest + e * d.size + p * 8, part_size, val[e * parts + p]))
                    return done(FaultResult::DeviceRejected);
    }

    if (d.mode != AddrMode::Offset) base_ref(ctx, d.rn) += uint64_t(d.imm);
    ctx.pc += 4;
    return done(FaultResult::Handled);
}

void FaultLog::record(const FaultRecord& r) {
    const uint64_t i = total_.fetch_add(1, std::memory_order_acq_rel);
    ring_[i % kEntries] = r;
    if (r.pc == 0) return;
    unsigned h = unsigned((r.pc >> 2) * 0x9E3779B97F4A7C15ull >> 54) % kSites;  // 10-bit Fibonacci hash
    for (unsigned probe = 0; probe < kSites; ++probe, h = (h + 1) % kSites) {
        uint64_t cur = site_pc_[h].load(std::memory_order_acquire);
        if (cur == 0 && site_pc_[h].compare_exchange_strong(cur, r.pc, std::memory_order_acq_rel)) cur = r.pc;
        if (cur != r.pc) continue;
        site_addr_[h] = r.guest_addr;
        site_w_[h] = r.write;
        site_n_[h].fetch_add(1, std::memory_order_relaxed);
        return;
    }
    sites_dropped_.fetch_add(1, std::memory_order_relaxed);
}

unsigned FaultLog::sites(FaultSite* out, unsigned n) const {
    unsigned k = 0;
    for (unsigned i = 0; i < kSites && k < n; ++i) {
        const uint64_t pc = site_pc_[i].load(std::memory_order_acquire);
        if (pc) out[k++] = FaultSite{pc, site_n_[i].load(std::memory_order_relaxed), site_addr_[i], site_w_[i]};
    }
    return k;
}

unsigned FaultLog::snapshot(FaultRecord* out, unsigned n) const {
    const uint64_t t = total();
    unsigned k = 0;
    for (uint64_t i = t; i > 0 && k < n && k < kEntries; --i) out[k++] = ring_[(i - 1) % kEntries];
    return k;
}

ExceptionSlotPool::ExceptionSlotPool(unsigned slots, size_t stack_bytes)
    : n_(slots > kMaxSlots ? kMaxSlots : slots), stack_bytes_((stack_bytes + 15) & ~size_t(15)) {
    slot_ = new Slot[n_ ? n_ : 1];
    stacks_ = new uint8_t[n_ * stack_bytes_ + 16];
    uint8_t* aligned = reinterpret_cast<uint8_t*>((reinterpret_cast<uintptr_t>(stacks_) + 15) & ~uintptr_t(15));
    for (unsigned i = 0; i < n_; ++i) {
        slot_[i].stack = aligned + i * stack_bytes_;
        slot_[i].index = i;
    }
    free_.store(n_ == 64 ? ~uint64_t(0) : (uint64_t(1) << n_) - 1, std::memory_order_release);
}

ExceptionSlotPool::~ExceptionSlotPool() {
    delete[] slot_;
    delete[] stacks_;
}

ExceptionSlotPool::Slot* ExceptionSlotPool::acquire() {
    uint64_t f = free_.load(std::memory_order_acquire);
    for (;;) {
        if (f == 0) {
            exhausted_.fetch_add(1, std::memory_order_relaxed);
            return nullptr;
        }
        const unsigned i = unsigned(__builtin_ctzll(f));
        if (free_.compare_exchange_weak(f, f & ~(uint64_t(1) << i), std::memory_order_acq_rel)) {
            const unsigned used = in_use();
            unsigned p = peak_.load(std::memory_order_relaxed);
            while (used > p && !peak_.compare_exchange_weak(p, used, std::memory_order_relaxed)) {}
            slot_[i].ctx = FaultContext{};
            return &slot_[i];
        }
    }
}

void ExceptionSlotPool::release(Slot* s) {
    if (!s || s < slot_ || s >= slot_ + n_) {
        bad_release_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const uint64_t bit = uint64_t(1) << s->index;
    if (free_.fetch_or(bit, std::memory_order_acq_rel) & bit) bad_release_.fetch_add(1, std::memory_order_relaxed);
}

unsigned ExceptionSlotPool::in_use() const {
    const uint64_t all = n_ == 64 ? ~uint64_t(0) : (uint64_t(1) << n_) - 1;
    return unsigned(__builtin_popcountll(all & ~free_.load(std::memory_order_acquire)));
}

}  // namespace ngb::mem
