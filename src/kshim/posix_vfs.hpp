// SPDX-License-Identifier: GPL-3.0-or-later
// IVfs on a real filesystem through POSIX calls (open/read/write/lseek/fstat/opendir/mkdir/unlink/rename): the
// backend behind the kernel file layer on a host (the macOS boot harness, ADR 0019 stage B3) and on the Switch, where
// libnx routes the same calls to the SD card ("sdmc:/..." paths). The path mapper (src/platform/path_map.hpp) already
// turned the Xbox path into a host path under the root (D:\ -> <root>/game, read-only); case resolution happens
// there through IDirLister. Single guest CPU: not thread safe, like the rest of the shim.
#pragma once
#include <map>
#include <string>
#include <vector>

#include "vfs.hpp"

namespace ngb::kshim {

class PosixVfs final : public IVfs {
public:
    // Paths starting with one of these (e.g. "<root>/game") refuse writes, creation, removal and renames.
    std::vector<std::string> read_only_prefixes;

    ~PosixVfs() override;

    size_t open_count() const { return fds_.size(); }
    uint64_t opens() const { return opens_; }  // successful open() calls so far (progress reports)

    VfsError stat(const std::string& path, VfsStat& out) override;
    VfsError open(const std::string& path, bool write, bool create, bool truncate, Fd& fd) override;
    VfsError close(Fd fd) override;
    VfsError read(Fd fd, uint64_t off, void* dst, uint32_t len, uint32_t& got) override;
    VfsError write(Fd fd, uint64_t off, const void* src, uint32_t len, uint32_t& put) override;
    VfsError size(Fd fd, uint64_t& out) override;
    VfsError truncate(Fd fd, uint64_t size) override;
    VfsError flush(Fd fd) override;
    VfsError mkdir(const std::string& path) override;
    VfsError remove(const std::string& path) override;
    VfsError rename(const std::string& from, const std::string& to) override;
    VfsError list_dir(const std::string& path, std::vector<VfsEntry>& out) override;
    VfsError list_names(const std::string& path, std::vector<std::string>& out) override;  // readdir only
    // A known regular file: no stat before the open (one host call fewer; several FS IPCs on sdmc).
    VfsError open_known(const std::string& path, bool write, bool create, bool truncate, const VfsStat& known, Fd& fd) override;
    uint64_t free_bytes(const std::string& path) override;
    uint64_t total_bytes(const std::string& path) override;

private:
    struct Open {
        int fd = -1;  // -1 for an opened directory (NtCreateFile on a directory: no host fd needed)
        bool write = false;
    };
    bool ro(const std::string& p) const;
    std::map<Fd, Open> fds_;
    Fd next_ = 1;
    uint64_t opens_ = 0;
};

}  // namespace ngb::kshim
