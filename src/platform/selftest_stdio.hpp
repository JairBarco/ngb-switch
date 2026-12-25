// SPDX-License-Identifier: GPL-3.0-or-later
// The self-test session's files and env on a real file system (console SD, host): stdio and setenv. The front end
// creates <root>/selftest first (or the session's files are simply not written). Header only; no libnx.
#pragma once
#include <cstdio>
#include <cstdlib>
#include <string>

#include "selftest_session.hpp"

namespace ngb::platform::selftest {

class StdioSessionIo final : public SessionIo {
public:
    bool read(const std::string& path, std::string* out) override {
        std::FILE* f = std::fopen(path.c_str(), "rb");
        if (!f) return false;
        out->clear();
        char buf[4096];
        for (std::size_t n; (n = std::fread(buf, 1, sizeof buf, f)) > 0;) out->append(buf, n);
        std::fclose(f);
        return true;
    }
    bool write(const std::string& path, const std::string& text) override {
        const std::string tmp = path + ".tmp";   // replace whole, so a power cut never leaves half a state file
        std::FILE* f = std::fopen(tmp.c_str(), "wb");
        if (!f) return false;
        const bool ok = std::fwrite(text.data(), 1, text.size(), f) == text.size();
        if (std::fclose(f) != 0 || !ok) return false;
        std::remove(path.c_str());
        return std::rename(tmp.c_str(), path.c_str()) == 0;
    }
    bool append(const std::string& path, const std::string& line) override {
        std::FILE* f = std::fopen(path.c_str(), "ab");
        if (!f) return false;
        const bool ok = std::fprintf(f, "%s\n", line.c_str()) > 0;
        return std::fclose(f) == 0 && ok;
    }
    void set_env(const std::string& name, const std::string& value) override { setenv(name.c_str(), value.c_str(), 1); }
};

// Modes need their renderer built into the package: deko3d modes only when the build has the deko3d backend.
class BuildHost final : public SelfTestHost {
public:
    explicit BuildHost(bool deko3d_built) : deko3d_(deko3d_built) {}
    bool mode_available(const ModeSpec& m) const override { return m.backend != "deko3d" || deko3d_; }

private:
    bool deko3d_;
};

}  // namespace ngb::platform::selftest
