// SPDX-License-Identifier: GPL-3.0-or-later
// Per-scene open-sequence prefetch (open_prefetch.hpp).
#include "open_prefetch.hpp"

#include <cstdio>
#include <cstdlib>
#include <sstream>
#include <unordered_set>

namespace ngb::kshim {

namespace {
constexpr const char* kHeader = "# ngb open-prefetch v1";
// A pause this long in guest time forgets what was suggested (a scene loaded again warms again).
constexpr std::uint64_t kRecentResetNs = 10'000'000'000ull;
}  // namespace

OpenPrefetch::OpenPrefetch(std::string root, std::size_t ahead)
    : root_(normalize_path(root)), ahead_(ahead > kMaxAhead ? kMaxAhead : ahead) {
    while (!root_.empty() && root_.back() == '/') root_.pop_back();
}

std::string OpenPrefetch::normalize_path(const std::string& path, const std::string& root) {
    std::string out;
    out.reserve(path.size());
    for (char c : path) {
        if (c == '\\') c = '/';
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        if (c == '/' && !out.empty() && out.back() == '/') continue;
        out.push_back(c);
    }
    if (!root.empty() && out.size() > root.size() && out.compare(0, root.size(), root) == 0 &&
        (root.back() == '/' || out[root.size()] == '/' || root.back() == ':')) {
        std::size_t at = root.size();
        while (at < out.size() && out[at] == '/') ++at;
        out.erase(0, at);
    }
    return out;
}

bool OpenPrefetch::enabled_from_env() {
    const char* e = std::getenv("NGB_IO_OPEN_PREFETCH");
    return e && *e && *e != '0';
}

bool OpenPrefetch::load_text(const std::string& text) {
    std::lock_guard<std::mutex> lk(mu_);
    active_.store(false, std::memory_order_release);
    entries_.clear();
    seq_end_.clear();
    index_.clear();
    seqs_ = 0;
    recent_.assign(kRecent, std::string());
    recent_at_ = 0;
    std::istringstream in(text);
    std::string line;
    if (!std::getline(in, line) || line.rfind(kHeader, 0) != 0) return false;
    bool open_seq = false;
    auto close_seq = [&] {
        if (open_seq && (seq_end_.empty() ? !entries_.empty() : seq_end_.back() < entries_.size())) {
            seq_end_.push_back(static_cast<std::uint32_t>(entries_.size()));
            ++seqs_;
        }
        open_seq = false;
    };
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        if (line == "seq") {
            close_seq();
            open_seq = true;
            continue;
        }
        if (!open_seq || line.size() > kMaxPathLen) continue;
        if (entries_.size() >= kMaxEntries) break;
        const std::string p = normalize_path(line);
        index_[p].push_back({static_cast<std::uint32_t>(seqs_), static_cast<std::uint32_t>(entries_.size())});
        entries_.push_back(p);
    }
    close_seq();
    if (entries_.empty()) {
        index_.clear();
        return false;
    }
    active_.store(true, std::memory_order_release);
    return true;
}

bool OpenPrefetch::load_file(const std::string& path) {
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    std::string text;
    char buf[4096];
    std::size_t n;
    // Bounded read: a list larger than kMaxEntries full-length paths is cut there anyway.
    const std::size_t cap = kMaxEntries * (kMaxPathLen + 1) + 64;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0 && text.size() < cap) text.append(buf, n);
    std::fclose(f);
    return load_text(text);
}

bool OpenPrefetch::was_recent(const std::string& p) const {
    for (const std::string& r : recent_)
        if (r == p) return true;
    return false;
}

void OpenPrefetch::remember(const std::string& p) {
    if (recent_.empty()) return;
    recent_[recent_at_] = p;
    recent_at_ = (recent_at_ + 1) % recent_.size();
}

std::vector<std::string> OpenPrefetch::on_open(const std::string& path, std::uint64_t guest_ns) {
    std::vector<std::string> out;
    if (!active_.load(std::memory_order_acquire) || ahead_ == 0) return out;   // no list: no-op
    std::unique_lock<std::mutex> lk(mu_, std::try_to_lock);
    if (!lk.owns_lock()) {   // never waits
        contended_.fetch_add(1, std::memory_order_relaxed);
        return out;
    }
    if (entries_.empty()) return out;
    ++st_.opens;
    if (guest_ns > last_ns_ + kRecentResetNs) {
        for (std::string& r : recent_) r.clear();
    }
    last_ns_ = guest_ns;
    const std::string p = normalize_path(path, root_);
    const auto it = index_.find(p);
    if (it == index_.end()) return out;
    ++st_.matched;
    remember(p);
    // The first sequence holding the path that still has unsuggested successors.
    for (const Pos& pos : it->second) {
        const std::uint32_t end = seq_end_[pos.seq];
        for (std::uint32_t k = pos.at + 1; k < end && out.size() < ahead_; ++k) {
            const std::string& next = entries_[k];
            if (next == p || was_recent(next)) continue;
            out.push_back(next);
        }
        if (!out.empty()) break;
    }
    for (const std::string& s : out) remember(s);
    st_.suggested += out.size();
    return out;
}

OpenPrefetch::Stats OpenPrefetch::stats() const {
    std::lock_guard<std::mutex> lk(mu_);
    Stats s = st_;
    s.contended = contended_.load(std::memory_order_relaxed);
    return s;
}

std::string OpenPrefetch::learn(const std::string& trace_text, const std::string& root_in, std::uint64_t gap_ns,
                                std::size_t min_len) {
    std::string root = normalize_path(root_in);
    while (!root.empty() && root.back() == '/') root.pop_back();
    std::vector<std::vector<std::string>> seqs;
    std::vector<std::string> cur;
    std::unordered_set<std::string> in_cur;
    std::uint64_t last = 0;
    bool have_last = false;
    std::size_t total = 0;
    auto flush = [&] {
        if (cur.size() >= min_len && total + cur.size() <= kMaxEntries) {
            total += cur.size();
            seqs.push_back(cur);
        }
        cur.clear();
        in_cur.clear();
    };
    std::istringstream in(trace_text);
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#') continue;
        // <guest_ns> <wall_ms> <op> <tid> <dur_us> <offset> <len> <got> <err> <path...>
        std::istringstream ls(line);
        std::string gns, wall, op, tid, dur, off, len, got, err;
        if (!(ls >> gns >> wall >> op >> tid >> dur >> off >> len >> got >> err)) continue;
        if (op != "open" || err != "ok") continue;
        std::string path;
        std::getline(ls, path);
        const std::size_t b = path.find_first_not_of(' ');
        if (b == std::string::npos) continue;
        path.erase(0, b);
        const std::uint64_t t = std::strtoull(gns.c_str(), nullptr, 10);
        const std::string n = normalize_path(path);
        if (!root.empty() && !(n.size() > root.size() && n.compare(0, root.size(), root) == 0 && n[root.size()] == '/'))
            continue;
        const std::string rel = normalize_path(n, root);
        if (rel.empty() || rel.size() > kMaxPathLen) continue;
        if (have_last && t > last + gap_ns) flush();
        last = t;
        have_last = true;
        if (in_cur.insert(rel).second) cur.push_back(rel);
    }
    flush();
    std::string out = std::string(kHeader) + "\n";
    for (const auto& s : seqs) {
        out += "seq\n";
        for (const std::string& p : s) out += p + "\n";
    }
    return out;
}

}  // namespace ngb::kshim
