// SPDX-License-Identifier: GPL-3.0-or-later
#include "cache_fs.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

namespace ngb::gfx {

std::string join_path(const std::string& a, const std::string& b) {
    if (a.empty()) return b;
    if (a.back() == '/') return a + b;
    return a + "/" + b;
}

bool write_file_atomic(FileSystem& fs, const std::string& path, const std::vector<std::uint8_t>& data) {
    const std::string tmp = path + ".tmp";
    if (!fs.write_file(tmp, data)) {
        fs.remove(tmp);
        return false;
    }
    if (!fs.rename(tmp, path)) {
        fs.remove(tmp);
        return false;
    }
    return true;
}

// ---- POSIX ----------------------------------------------------------------------------------------------

bool PosixFileSystem::read_file(const std::string& path, std::vector<std::uint8_t>* out, std::uint64_t max_bytes) {
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    out->clear();
    std::uint8_t buf[65536];
    std::size_t n;
    bool ok = true;
    while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) {
        if (out->size() + n > max_bytes) { ok = false; break; }
        out->insert(out->end(), buf, buf + n);
    }
    if (std::ferror(f)) ok = false;
    std::fclose(f);
    return ok;
}

std::int64_t PosixFileSystem::file_size(const std::string& path) {
    struct stat st;
    if (::stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return -1;
    return static_cast<std::int64_t>(st.st_size);
}

bool PosixFileSystem::write_file(const std::string& path, const std::vector<std::uint8_t>& data) {
    std::FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    bool ok = data.empty() || std::fwrite(data.data(), 1, data.size(), f) == data.size();
    ok = ok && std::fflush(f) == 0;
    ok = ok && ::fsync(fileno(f)) == 0;
    ok = (std::fclose(f) == 0) && ok;
    return ok;
}

bool PosixFileSystem::rename(const std::string& from, const std::string& to) {
    return std::rename(from.c_str(), to.c_str()) == 0;
}

bool PosixFileSystem::remove(const std::string& path) { return ::unlink(path.c_str()) == 0; }

bool PosixFileSystem::make_dirs(const std::string& path) {
    std::string cur;
    for (std::size_t i = 0; i <= path.size(); ++i) {
        if (i == path.size() || path[i] == '/') {
            if (!cur.empty() && cur.back() != ':') {
                if (::mkdir(cur.c_str(), 0755) != 0 && errno != EEXIST) return false;
            }
        }
        if (i < path.size()) cur.push_back(path[i]);
    }
    return true;
}

bool PosixFileSystem::remove_dir(const std::string& path) { return ::rmdir(path.c_str()) == 0; }

std::vector<std::string> PosixFileSystem::list_dir(const std::string& path) {
    std::vector<std::string> out;
    DIR* d = ::opendir(path.c_str());
    if (!d) return out;
    while (struct dirent* e = ::readdir(d)) {
        std::string n = e->d_name;
        if (n != "." && n != "..") out.push_back(n);
    }
    ::closedir(d);
    return out;
}

bool PosixFileSystem::exists(const std::string& path) {
    struct stat st;
    return ::stat(path.c_str(), &st) == 0;
}

// ---- In-memory ------------------------------------------------------------------------------------------

bool MemFileSystem::read_file(const std::string& path, std::vector<std::uint8_t>* out, std::uint64_t max_bytes) {
    auto it = files_.find(path);
    if (it == files_.end() || it->second.size() > max_bytes) return false;
    *out = it->second;
    return true;
}

std::int64_t MemFileSystem::file_size(const std::string& path) {
    auto it = files_.find(path);
    return it == files_.end() ? -1 : static_cast<std::int64_t>(it->second.size());
}

bool MemFileSystem::write_file(const std::string& path, const std::vector<std::uint8_t>& data) {
    ++writes_;
    if (cut_after_ >= 0) {
        std::size_t n = std::min<std::size_t>(static_cast<std::size_t>(cut_after_), data.size());
        files_[path] = std::vector<std::uint8_t>(data.begin(), data.begin() + static_cast<std::ptrdiff_t>(n));
        cut_after_ = -1;
        return false;
    }
    files_[path] = data;
    return true;
}

bool MemFileSystem::rename(const std::string& from, const std::string& to) {
    if (fail_rename_) {
        fail_rename_ = false;
        return false;
    }
    auto it = files_.find(from);
    if (it == files_.end()) return false;
    files_[to] = std::move(it->second);
    files_.erase(from);
    return true;
}

bool MemFileSystem::remove(const std::string& path) { return files_.erase(path) > 0; }

bool MemFileSystem::make_dirs(const std::string& path) {
    dirs_[path] = true;
    return true;
}

bool MemFileSystem::remove_dir(const std::string& path) {
    const std::string prefix = path + "/";
    for (const auto& f : files_)
        if (f.first.compare(0, prefix.size(), prefix) == 0) return false;
    for (const auto& d : dirs_)
        if (d.first.compare(0, prefix.size(), prefix) == 0) return false;
    return dirs_.erase(path) > 0;
}

std::vector<std::string> MemFileSystem::list_dir(const std::string& path) {
    std::vector<std::string> out;
    const std::string prefix = path + "/";
    auto add = [&](const std::string& full) {
        if (full.compare(0, prefix.size(), prefix) != 0) return;
        std::string rest = full.substr(prefix.size());
        std::string name = rest.substr(0, rest.find('/'));
        if (!name.empty() && std::find(out.begin(), out.end(), name) == out.end()) out.push_back(name);
    };
    for (const auto& f : files_) add(f.first);
    for (const auto& d : dirs_) add(d.first);
    return out;
}

bool MemFileSystem::exists(const std::string& path) { return files_.count(path) || dirs_.count(path); }

}  // namespace ngb::gfx
