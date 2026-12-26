// SPDX-License-Identifier: GPL-3.0-or-later
// Abstract host filesystem under the kernel file I/O layer. Paths are the host paths produced by the platform path
// mapper (src/platform/path_map.hpp), "/"-separated. Implementations: MemVfs (tests, in memory, case-SENSITIVE like
// a Linux host so case resolution is exercised) and, later, a POSIX/libnx one in the backend.
#pragma once
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "../platform/path_map.hpp"

namespace ngb::kshim {

enum class VfsError : uint8_t { Ok, NotFound, ParentNotFound, Exists, IsDir, NotDir, NotEmpty, ReadOnly, NoSpace, Io, BadHandle };
const char* to_string(VfsError);

struct VfsStat {
    bool is_dir = false;
    uint64_t size = 0;
    uint64_t mtime = 0;  // NT time (100 ns since 1601); 0 = unknown
    bool read_only = false;
};

struct VfsEntry {
    std::string name;
    VfsStat st;
};

class IVfs : public platform::IDirLister {
public:
    using Fd = uint32_t;  // 0 is never a valid fd
    ~IVfs() override = default;
    virtual VfsError stat(const std::string& path, VfsStat& out) = 0;
    virtual VfsError open(const std::string& path, bool write, bool create, bool truncate, Fd& fd) = 0;
    virtual VfsError close(Fd fd) = 0;
    virtual VfsError read(Fd fd, uint64_t off, void* dst, uint32_t len, uint32_t& got) = 0;
    virtual VfsError write(Fd fd, uint64_t off, const void* src, uint32_t len, uint32_t& put) = 0;
    virtual VfsError size(Fd fd, uint64_t& out) = 0;
    virtual VfsError truncate(Fd fd, uint64_t size) = 0;
    virtual VfsError flush(Fd fd) = 0;
    virtual VfsError mkdir(const std::string& path) = 0;
    virtual VfsError remove(const std::string& path) = 0;  // file or empty directory
    virtual VfsError rename(const std::string& from, const std::string& to) = 0;
    virtual VfsError list_dir(const std::string& path, std::vector<VfsEntry>& out) = 0;
    // The names list_dir would return, same order, without what the entries carry (no stat per entry, no container
    // probe). Default: list_dir. RC13 (NGB_IO_FAST_LIST): name resolution only needs names.
    virtual VfsError list_names(const std::string& path, std::vector<std::string>& out);
    // open() for a caller that has just stat'd `path` (result Ok, `known`) with nothing changed since (RC15
    // NGB_IO_OPEN_HINT): a backend may skip its own existence check. Same results as open(). Default: open().
    virtual VfsError open_known(const std::string& path, bool write, bool create, bool truncate, const VfsStat& known, Fd& fd);
    virtual uint64_t free_bytes(const std::string& path) = 0;
    virtual uint64_t total_bytes(const std::string& path) = 0;
    // IDirLister (path_map::resolve_case)
    bool list(const std::string& dir, std::vector<std::string>& names) override;
};

class MemVfs final : public IVfs {
public:
    uint64_t capacity = 64ull << 20;  // reported total; writes beyond it fail with NoSpace
    std::vector<std::string> read_only_prefixes;  // e.g. the game/ tree
    uint64_t clock = 0;  // mtime stamped on writes

    // Test helpers: create parents as needed.
    void put_file(const std::string& path, const std::string& bytes);
    bool get_file(const std::string& path, std::string& bytes) const;
    void put_dir(const std::string& path);
    size_t open_count() const { return fds_.size(); }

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
    uint64_t free_bytes(const std::string&) override;
    uint64_t total_bytes(const std::string&) override { return capacity; }

private:
    struct Node {
        bool dir = false;
        std::string data;
        uint64_t mtime = 0;
    };
    struct Open {
        std::string path;
        bool write;
    };
    static std::string parent(const std::string& p);
    bool ro(const std::string& p) const;
    uint64_t used() const;
    std::map<std::string, Node> nodes_;
    std::map<Fd, Open> fds_;
    Fd next_ = 1;
};

}  // namespace ngb::kshim
