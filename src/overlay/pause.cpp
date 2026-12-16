// SPDX-License-Identifier: GPL-3.0-or-later
#include "pause.hpp"

#include <chrono>

namespace ngb::overlay {

void PauseGate::set_paused(bool p) {
    {
        std::lock_guard<std::mutex> g(m_);
        want_ = p;
    }
    cv_.notify_all();
}

bool PauseGate::paused() const {
    std::lock_guard<std::mutex> g(m_);
    return want_;
}

bool PauseGate::parked() const {
    std::lock_guard<std::mutex> g(m_);
    return parked_;
}

void PauseGate::service_point() {
    std::unique_lock<std::mutex> g(m_);
    if (!want_) return;
    parked_ = true;
    ++parks_;
    cv_.notify_all();
    cv_.wait(g, [this] { return !want_; });
    parked_ = false;
    cv_.notify_all();
}

std::uint64_t PauseGate::parks() const {
    std::lock_guard<std::mutex> g(m_);
    return parks_;
}

bool PauseGate::wait_parked(int timeout_ms) const {
    std::unique_lock<std::mutex> g(m_);
    return cv_.wait_for(g, std::chrono::milliseconds(timeout_ms), [this] { return parked_; });
}

}  // namespace ngb::overlay
