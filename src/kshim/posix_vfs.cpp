// SPDX-License-Identifier: GPL-3.0-or-later
#include "posix_vfs.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>

namespace ngb::kshim {

namespace {
VfsError from_errno(int e) {
    switch (e) {
        case ENOENT: return VfsError::NotFound;
        case EEXIST: return VfsError::Exists;
        case EISDIR: return VfsError::IsDir;
        case ENOTDIR: return VfsError::NotDir;
        case ENOTEMPTY: return VfsError::NotEmpty;
        case EROFS:
        case EACCES:
        case EPERM: return VfsError::ReadOnly;
        case ENOSPC: return VfsError::NoSpace;
        default: return VfsError::Io;
    }
}

// NT time (100 ns since 1601-01-01) from a Unix time in seconds.
uint64_t nt_time(time_t t) { return (static_cast<uint64_t>(t) + 11644473600ull) * 10000000ull; }

std::string parent_of(const std::string& p) {
    const size_t s = p.find_last_of('/');
    return s == std::string::npos ? std::string() : p.substr(0, s);
}

void fill(const struct stat& s, bool ro, VfsStat& out) {
    out.is_dir = S_ISDIR(s.st_mode);
    out.size = out.is_dir ? 0 : static_cast<uint64_t>(s.st_size);
    out.mtime = nt_time(s.st_mtime);
    out.read_only = ro;
}
}  // namespace

PosixVfs::~PosixVfs() {
    for (auto& f : fds_)
        if (f.second.fd >= 0) ::close(f.second.fd);
}

bool PosixVfs::ro(const std::string& p) const {
    for (const auto& pre : read_only_prefixes)
        if (p.compare(0, pre.size(), pre) == 0 && (p.size() == pre.size() || p[pre.size()] == '/')) return true;
    return false;
}

VfsError PosixVfs::stat(const std::string& path, VfsStat& out) {
    struct stat s;
    if (::stat(path.c_str(), &s) != 0) {
        if (errno == ENOENT) {
            struct stat ps;
            const std::string par = parent_of(path);
            if (!par.empty() && ::stat(par.c_str(), &ps) != 0) return VfsError::ParentNotFound;
        }
        return from_errno(errno);
    }
    fill(s, ro(path), out);
    return VfsError::Ok;
}

VfsError PosixVfs::open(const std::string& path, bool write, bool create, bool truncate, Fd& fd) {
    struct stat s;
    const bool exists = ::stat(path.c_str(), &s) == 0;
    if (exists && S_ISDIR(s.st_mode)) {
        if (write) return VfsError::IsDir;
        fd = next_++;
        fds_[fd] = Open{-1, false};
        ++opens_;
        return VfsError::Ok;
    }
    if ((write || create || truncate) && ro(path)) return VfsError::ReadOnly;
    if (!exists && !create) {
        struct stat ps;
        const std::string par = parent_of(path);
        return (!par.empty() && ::stat(par.c_str(), &ps) != 0) ? VfsError::ParentNotFound : VfsError::NotFound;
    }
    int flags = (write || truncate) ? O_RDWR : O_RDONLY;
    if (create) flags |= O_CREAT;
    if (truncate) flags |= O_TRUNC;
    const int h = ::open(path.c_str(), flags, 0644);
    if (h < 0) return errno == ENOENT ? VfsError::ParentNotFound : from_errno(errno);
    fd = next_++;
    fds_[fd] = Open{h, write || truncate};
    ++opens_;
    return VfsError::Ok;
}

VfsError PosixVfs::open_known(const std::string& path, bool write, bool create, bool truncate, const VfsStat& known,
                              Fd& fd) {
    if (known.is_dir) return open(path, write, create, truncate, fd);
    // open() for an existing regular file: the read-only check, then the host open.
    if ((write || create || truncate) && ro(path)) return VfsError::ReadOnly;
    int flags = (write || truncate) ? O_RDWR : O_RDONLY;
    if (create) flags |= O_CREAT;
    if (truncate) flags |= O_TRUNC;
    const int h = ::open(path.c_str(), flags, 0644);
    if (h < 0) return open(path, write, create, truncate, fd);  // it changed after all: open() answers as before
    fd = next_++;
    fds_[fd] = Open{h, write || truncate};
    ++opens_;
    return VfsError::Ok;
}

VfsError PosixVfs::close(Fd fd) {
    auto it = fds_.find(fd);
    if (it == fds_.end()) return VfsError::BadHandle;
    if (it->second.fd >= 0) ::close(it->second.fd);
    fds_.erase(it);
    return VfsError::Ok;
}

VfsError PosixVfs::read(Fd fd, uint64_t off, void* dst, uint32_t len, uint32_t& got) {
    got = 0;
    auto it = fds_.find(fd);
    if (it == fds_.end()) return VfsError::BadHandle;
    if (it->second.fd < 0) return VfsError::IsDir;
    if (::lseek(it->second.fd, static_cast<off_t>(off), SEEK_SET) < 0) return from_errno(errno);
    uint8_t* p = static_cast<uint8_t*>(dst);
    while (got < len) {
        const ssize_t n = ::read(it->second.fd, p + got, len - got);
        if (n < 0) {
            if (errno == EINTR) continue;
            return from_errno(errno);
        }
        if (n == 0) break;
        got += static_cast<uint32_t>(n);
    }
    return VfsError::Ok;
}

VfsError PosixVfs::write(Fd fd, uint64_t off, const void* src, uint32_t len, uint32_t& put) {
    put = 0;
    auto it = fds_.find(fd);
    if (it == fds_.end()) return VfsError::BadHandle;
    if (it->second.fd < 0) return VfsError::IsDir;
    if (!it->second.write) return VfsError::ReadOnly;
    if (::lseek(it->second.fd, static_cast<off_t>(off), SEEK_SET) < 0) return from_errno(errno);
    const uint8_t* p = static_cast<const uint8_t*>(src);
    while (put < len) {
        const ssize_t n = ::write(it->second.fd, p + put, len - put);
        if (n < 0) {
            if (errno == EINTR) continue;
            return from_errno(errno);
        }
        put += static_cast<uint32_t>(n);
    }
    return VfsError::Ok;
}

VfsError PosixVfs::size(Fd fd, uint64_t& out) {
    auto it = fds_.find(fd);
    if (it == fds_.end()) return VfsError::BadHandle;
    if (it->second.fd < 0) {
        out = 0;
        return VfsError::Ok;
    }
    struct stat s;
    if (::fstat(it->second.fd, &s) != 0) return from_errno(errno);
    out = static_cast<uint64_t>(s.st_size);
    return VfsError::Ok;
}

VfsError PosixVfs::truncate(Fd fd, uint64_t size) {
    auto it = fds_.find(fd);
    if (it == fds_.end()) return VfsError::BadHandle;
    if (it->second.fd < 0) return VfsError::IsDir;
    if (!it->second.write) return VfsError::ReadOnly;
    return ::ftruncate(it->second.fd, static_cast<off_t>(size)) == 0 ? VfsError::Ok : from_errno(errno);
}

VfsError PosixVfs::flush(Fd fd) {
    auto it = fds_.find(fd);
    if (it == fds_.end()) return VfsError::BadHandle;
    if (it->second.fd >= 0 && it->second.write) ::fsync(it->second.fd);
    return VfsError::Ok;
}

VfsError PosixVfs::mkdir(const std::string& path) {
    if (ro(path)) return VfsError::ReadOnly;
    if (::mkdir(path.c_str(), 0755) == 0) return VfsError::Ok;
    return errno == ENOENT ? VfsError::ParentNotFound : from_errno(errno);
}

VfsError PosixVfs::remove(const std::string& path) {
    if (ro(path)) return VfsError::ReadOnly;
    struct stat s;
    if (::stat(path.c_str(), &s) != 0) return from_errno(errno);
    const int r = S_ISDIR(s.st_mode) ? ::rmdir(path.c_str()) : ::unlink(path.c_str());
    return r == 0 ? VfsError::Ok : from_errno(errno);
}

VfsError PosixVfs::rename(const std::string& from, const std::string& to) {
    if (ro(from) || ro(to)) return VfsError::ReadOnly;
    return ::rename(from.c_str(), to.c_str()) == 0 ? VfsError::Ok : from_errno(errno);
}

VfsError PosixVfs::list_dir(const std::string& path, std::vector<VfsEntry>& out) {
    DIR* d = ::opendir(path.c_str());
    if (!d) return from_errno(errno);
    out.clear();
    const bool r = ro(path);
    while (const dirent* e = ::readdir(d)) {
        const std::string n = e->d_name;
        if (n == "." || n == "..") continue;
        VfsEntry v;
        v.name = n;
        struct stat s;
        if (::stat((path + "/" + n).c_str(), &s) == 0) fill(s, r, v.st);
        out.push_back(v);
    }
    ::closedir(d);
    return VfsError::Ok;
}

VfsError PosixVfs::list_names(const std::string& path, std::vector<std::string>& out) {
    DIR* d = ::opendir(path.c_str());
    if (!d) return from_errno(errno);
    out.clear();
    while (const dirent* e = ::readdir(d)) {
        const std::string n = e->d_name;
        if (n == "." || n == "..") continue;
        out.push_back(n);
    }
    ::closedir(d);
    return VfsError::Ok;
}

uint64_t PosixVfs::free_bytes(const std::string& path) {
    struct statvfs v;
    if (::statvfs(path.c_str(), &v) != 0) return 0;
    return static_cast<uint64_t>(v.f_bavail) * v.f_frsize;
}

uint64_t PosixVfs::total_bytes(const std::string& path) {
    struct statvfs v;
    if (::statvfs(path.c_str(), &v) != 0) return 0;
    return static_cast<uint64_t>(v.f_blocks) * v.f_frsize;
}

}  // namespace ngb::kshim
