// SPDX-License-Identifier: GPL-3.0-or-later
#include "vfs.hpp"

#include <algorithm>
#include <cstring>

namespace ngb::kshim {

const char* to_string(VfsError e) {
    switch (e) {
        case VfsError::Ok: return "ok";
        case VfsError::NotFound: return "not found";
        case VfsError::ParentNotFound: return "parent not found";
        case VfsError::Exists: return "exists";
        case VfsError::IsDir: return "is a directory";
        case VfsError::NotDir: return "not a directory";
        case VfsError::NotEmpty: return "directory not empty";
        case VfsError::ReadOnly: return "read-only";
        case VfsError::NoSpace: return "no space";
        case VfsError::Io: return "I/O error";
        case VfsError::BadHandle: return "bad handle";
    }
    return "?";
}

VfsError IVfs::open_known(const std::string& path, bool write, bool create, bool truncate, const VfsStat&, Fd& fd) {
    return open(path, write, create, truncate, fd);
}

VfsError IVfs::list_names(const std::string& path, std::vector<std::string>& out) {
    std::vector<VfsEntry> e;
    const VfsError r = list_dir(path, e);
    if (r != VfsError::Ok) return r;
    out.clear();
    for (auto& x : e) out.push_back(std::move(x.name));
    return VfsError::Ok;
}

bool IVfs::list(const std::string& dir, std::vector<std::string>& names) {
    std::vector<VfsEntry> e;
    if (list_dir(dir, e) != VfsError::Ok) return false;
    names.clear();
    for (auto& x : e) names.push_back(x.name);
    return true;
}

std::string MemVfs::parent(const std::string& p) {
    const size_t s = p.find_last_of('/');
    return s == std::string::npos ? std::string() : p.substr(0, s);
}

bool MemVfs::ro(const std::string& p) const {
    for (const auto& pre : read_only_prefixes)
        if (p.compare(0, pre.size(), pre) == 0 && (p.size() == pre.size() || p[pre.size()] == '/')) return true;
    return false;
}

uint64_t MemVfs::used() const {
    uint64_t u = 0;
    for (const auto& kv : nodes_) u += kv.second.data.size();
    return u;
}

uint64_t MemVfs::free_bytes(const std::string&) {
    const uint64_t u = used();
    return u >= capacity ? 0 : capacity - u;
}

void MemVfs::put_dir(const std::string& path) {
    std::string cur;
    size_t i = 0;
    while (i <= path.size()) {
        const size_t s = path.find('/', i);
        const size_t e = s == std::string::npos ? path.size() : s;
        cur = path.substr(0, e);
        if (!cur.empty()) nodes_[cur].dir = true;
        if (s == std::string::npos) break;
        i = s + 1;
    }
}

void MemVfs::put_file(const std::string& path, const std::string& bytes) {
    put_dir(parent(path));
    Node& n = nodes_[path];
    n.dir = false;
    n.data = bytes;
    n.mtime = clock;
}

bool MemVfs::get_file(const std::string& path, std::string& bytes) const {
    auto it = nodes_.find(path);
    if (it == nodes_.end() || it->second.dir) return false;
    bytes = it->second.data;
    return true;
}

VfsError MemVfs::stat(const std::string& path, VfsStat& out) {
    auto it = nodes_.find(path);
    if (it == nodes_.end()) return nodes_.count(parent(path)) || parent(path).empty() ? VfsError::NotFound : VfsError::ParentNotFound;
    out.is_dir = it->second.dir;
    out.size = it->second.data.size();
    out.mtime = it->second.mtime;
    out.read_only = ro(path);
    return VfsError::Ok;
}

VfsError MemVfs::open(const std::string& path, bool write, bool create, bool truncate, Fd& fd) {
    auto it = nodes_.find(path);
    if (it != nodes_.end() && it->second.dir) {
        if (write) return VfsError::IsDir;
        fd = next_++;
        fds_[fd] = {path, false};
        return VfsError::Ok;
    }
    if ((write || create || truncate) && ro(path)) return VfsError::ReadOnly;
    if (it == nodes_.end()) {
        if (!create) return VfsError::NotFound;
        const std::string par = parent(path);
        auto pit = nodes_.find(par);
        if (!par.empty() && (pit == nodes_.end() || !pit->second.dir)) return VfsError::ParentNotFound;
        nodes_[path] = Node{false, std::string(), clock};
    } else if (truncate) {
        it->second.data.clear();
        it->second.mtime = clock;
    }
    fd = next_++;
    fds_[fd] = {path, write};
    return VfsError::Ok;
}

VfsError MemVfs::close(Fd fd) { return fds_.erase(fd) ? VfsError::Ok : VfsError::BadHandle; }

VfsError MemVfs::read(Fd fd, uint64_t off, void* dst, uint32_t len, uint32_t& got) {
    got = 0;
    auto f = fds_.find(fd);
    if (f == fds_.end()) return VfsError::BadHandle;
    const Node& n = nodes_[f->second.path];
    if (n.dir) return VfsError::IsDir;
    if (off >= n.data.size()) return VfsError::Ok;
    got = static_cast<uint32_t>(std::min<uint64_t>(len, n.data.size() - off));
    std::memcpy(dst, n.data.data() + off, got);
    return VfsError::Ok;
}

VfsError MemVfs::write(Fd fd, uint64_t off, const void* src, uint32_t len, uint32_t& put) {
    put = 0;
    auto f = fds_.find(fd);
    if (f == fds_.end()) return VfsError::BadHandle;
    if (!f->second.write) return VfsError::ReadOnly;
    Node& n = nodes_[f->second.path];
    const uint64_t end = off + len;
    if (end > n.data.size() && used() + (end - n.data.size()) > capacity) return VfsError::NoSpace;
    if (end > n.data.size()) n.data.resize(static_cast<size_t>(end), '\0');
    std::memcpy(&n.data[static_cast<size_t>(off)], src, len);
    n.mtime = clock;
    put = len;
    return VfsError::Ok;
}

VfsError MemVfs::size(Fd fd, uint64_t& out) {
    auto f = fds_.find(fd);
    if (f == fds_.end()) return VfsError::BadHandle;
    out = nodes_[f->second.path].data.size();
    return VfsError::Ok;
}

VfsError MemVfs::truncate(Fd fd, uint64_t sz) {
    auto f = fds_.find(fd);
    if (f == fds_.end()) return VfsError::BadHandle;
    if (!f->second.write) return VfsError::ReadOnly;
    Node& n = nodes_[f->second.path];
    if (sz > n.data.size() && used() + (sz - n.data.size()) > capacity) return VfsError::NoSpace;
    n.data.resize(static_cast<size_t>(sz), '\0');
    n.mtime = clock;
    return VfsError::Ok;
}

VfsError MemVfs::flush(Fd fd) { return fds_.count(fd) ? VfsError::Ok : VfsError::BadHandle; }

VfsError MemVfs::mkdir(const std::string& path) {
    if (ro(path)) return VfsError::ReadOnly;
    if (nodes_.count(path)) return VfsError::Exists;
    const std::string par = parent(path);
    auto pit = nodes_.find(par);
    if (!par.empty() && (pit == nodes_.end() || !pit->second.dir)) return VfsError::ParentNotFound;
    nodes_[path].dir = true;
    return VfsError::Ok;
}

VfsError MemVfs::remove(const std::string& path) {
    auto it = nodes_.find(path);
    if (it == nodes_.end()) return VfsError::NotFound;
    if (ro(path)) return VfsError::ReadOnly;
    if (it->second.dir) {
        const std::string pre = path + "/";
        auto next = nodes_.lower_bound(pre);
        if (next != nodes_.end() && next->first.compare(0, pre.size(), pre) == 0) return VfsError::NotEmpty;
    }
    nodes_.erase(it);
    return VfsError::Ok;
}

VfsError MemVfs::rename(const std::string& from, const std::string& to) {
    auto it = nodes_.find(from);
    if (it == nodes_.end()) return VfsError::NotFound;
    if (ro(from) || ro(to)) return VfsError::ReadOnly;
    if (nodes_.count(to)) return VfsError::Exists;
    if (it->second.dir) return VfsError::IsDir;  // directory rename not needed by the shim
    nodes_[to] = it->second;
    nodes_.erase(from);
    return VfsError::Ok;
}

VfsError MemVfs::list_dir(const std::string& path, std::vector<VfsEntry>& out) {
    auto it = nodes_.find(path);
    if (it == nodes_.end()) return VfsError::NotFound;
    if (!it->second.dir) return VfsError::NotDir;
    out.clear();
    const std::string pre = path + "/";
    for (auto c = nodes_.lower_bound(pre); c != nodes_.end() && c->first.compare(0, pre.size(), pre) == 0; ++c) {
        const std::string rest = c->first.substr(pre.size());
        if (rest.find('/') != std::string::npos) continue;
        VfsEntry e;
        e.name = rest;
        e.st.is_dir = c->second.dir;
        e.st.size = c->second.data.size();
        e.st.mtime = c->second.mtime;
        e.st.read_only = ro(c->first);
        out.push_back(e);
    }
    return VfsError::Ok;
}

}  // namespace ngb::kshim
