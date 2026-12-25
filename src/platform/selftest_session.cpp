// SPDX-License-Identifier: GPL-3.0-or-later
#include "selftest_session.hpp"

#include <algorithm>

namespace ngb::platform::selftest {

namespace {
constexpr int kExportTile = 32;   // the SELFTEST_TILES grid: 40 x 23 tiles at 720p, about 3 KB a line
}  // namespace

Session::Session(Config cfg, std::vector<ModeSpec> modes, const SelfTestHost& host, SessionIo& io, std::string dir)
    : cfg_(std::move(cfg)), modes_(std::move(modes)), host_(host), io_(io), dir_(std::move(dir)),
      checkpoints_(cfg_.checkpoints), watchdog_(cfg_.watchdog_ms) {}

void Session::log(const std::string& line) { io_.append(dir_ + "/selftest.log", line); }

bool Session::begin(std::int64_t now_ms) {
    if (!cfg_.enabled) return false;
    std::string text;
    if (io_.read(dir_ + "/state.txt", &text) && !ChainState::parse(text, &state_)) {
        log("SELFTEST state=reset reason=unreadable");
        state_ = ChainState{};
    }
    if (!cfg_.error.empty()) log("SELFTEST config_error=\"" + cfg_.error + "\"");
    mode_ = next_mode(cfg_, modes_, host_, &state_);
    if (mode_ < 0) {
        std::string r;
        for (const auto& kv : state_.results) r += (r.empty() ? "" : ",") + kv.first + "=" + kv.second;
        done_ = true;
        log("SELFTEST chain=done results=" + r);
        io_.write(dir_ + "/state.txt", state_.serialize());
        return false;
    }
    const ModeSpec& m = modes_[static_cast<std::size_t>(mode_)];
    id_ = m.id;
    if (!m.backend.empty()) io_.set_env("NGB_GFX_BACKEND", m.backend);
    for (const auto& kv : m.env) io_.set_env(kv.first, kv.second);
    std::string route, err;
    const bool have_route = io_.read(dir_ + "/route.txt", &route) || (!route_fallback_.empty() && io_.read(route_fallback_, &route));
    if (have_route && !route_.parse(route, err)) log("SELFTEST mode=" + id_ + " route_error=\"" + err + "\"");
    start_ms_ = now_ms;
    watchdog_.flip(now_ms);   // the boot counts as progress until the first flip
    {   // Written before the mode runs: a crash or a hard hang leaves this result, and the next start goes on with the
        // next mode instead of retrying this one for ever (end() replaces it with the real result).
        ChainState pending = state_;
        pending.results.emplace_back(id_, "fail:crash-or-hang");
        ++pending.next;
        io_.write(dir_ + "/state.txt", pending.serialize());
    }
    log("SELFTEST mode=" + id_ + " start backend=" + (m.backend.empty() ? "default" : m.backend) + " route=" +
        std::to_string(route_.size()) + " checkpoints=" + std::to_string(cfg_.checkpoints.size()));
    return true;
}

XboxPad Session::pad(unsigned port, std::int64_t guest_ms) const {
    if (!active() || !route_.connected(port)) return XboxPad{};
    return route_.state(port, guest_ms);
}

void Session::on_backend(const std::string& line) {
    std::lock_guard<std::mutex> lk(mu_);
    backend_line_ = line;
    if (active()) log("SELFTEST mode=" + id_ + " gfx_backend=\"" + line + "\"");
}

void Session::on_flip(std::uint64_t flip, std::int64_t now_ms, const FrameReader& read) {
    if (!active()) return;
    bool due;
    {
        std::lock_guard<std::mutex> lk(mu_);
        watchdog_.flip(now_ms);
        due = checkpoints_.due(flip);
    }
    if (!due) return;
    std::vector<std::uint8_t> px;
    int w = 0, h = 0;
    const bool ok = read && read(&px, &w, &h) && w > 0 && h > 0 && px.size() >= static_cast<std::size_t>(w) * h * 4;
    {
        std::lock_guard<std::mutex> lk(mu_);
        ++(ok ? read_ok_ : read_fail_);
    }
    if (ok) {
        log(selftest_line(id_, flip, tile_stats(px.data(), w, h)));
        log(tiles_line(id_, flip, tile_stats(px.data(), w, h, kExportTile)));
    }
    else log("SELFTEST mode=" + id_ + " flip=" + std::to_string(flip) + " read=fail");
}

std::string Session::should_end(std::int64_t now_ms) const {
    if (!active() || ended_) return "";
    std::lock_guard<std::mutex> lk(mu_);
    if (!cfg_.checkpoints.empty() && checkpoints_.done()) return "checkpoints";
    if (watchdog_.expired(now_ms)) return "watchdog";
    if (now_ms - start_ms_ > cfg_.mode_ms) return "time";
    return "";
}

std::string Session::verdict(const std::string& why) const {
    std::lock_guard<std::mutex> lk(mu_);
    if (id_ == "M0")   // forced deko3d failure: the switch must log the fallback and Vulkan must run
        return backend_line_.find("open=fail") != std::string::npos && backend_line_.find("active=vulkan") != std::string::npos &&
                       why != "watchdog"
                   ? "pass"
                   : "fail:no-fallback";
    if (why == "watchdog") return "fail:watchdog";
    if (read_fail_) return "fail:read";
    if (!cfg_.checkpoints.empty() && read_ok_ < cfg_.checkpoints.size()) return "fail:checkpoints=" + std::to_string(read_ok_);
    return "pass";
}

bool Session::end(const std::string& result) {
    if (!active() || ended_) return false;
    ended_ = true;
    state_.results.emplace_back(id_, result);
    ++state_.next;
    io_.write(dir_ + "/state.txt", state_.serialize());
    log("SELFTEST mode=" + id_ + " end result=" + result + " reads=" + std::to_string(read_ok_));
    return state_.next < cfg_.modes.size();
}

}  // namespace ngb::platform::selftest
