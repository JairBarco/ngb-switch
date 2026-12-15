// SPDX-License-Identifier: GPL-3.0-or-later
// ngb-switch gfx: the file-system seam used by the shader/pipeline cache. PosixFileSystem works on the host and on
// Horizon through libnx's newlib/devoptab ("sdmc:/..."), unverified on the console until the platform layer
// lands. MemFileSystem is a test double with fault injection (power loss in the middle of a write).
#pragma once
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace ngb::gfx {

class FileSystem {
public:
    virtual ~FileSystem() = default;
    virtual bool read_file(const std::string& path, std::vector<std::uint8_t>* out, std::uint64_t max_bytes) = 0;
    virtual std::int64_t file_size(const std::string& path) = 0;  // -1 if missing
    // Writes all bytes to `path` and flushes them to storage. Not atomic by itself.
    virtual bool write_file(const std::string& path, const std::vector<std::uint8_t>& data) = 0;
    virtual bool rename(const std::string& from, const std::string& to) = 0;  // replaces `to`
    virtual bool remove(const std::string& path) = 0;
    virtual bool make_dirs(const std::string& path) = 0;
    virtual bool remove_dir(const std::string& path) = 0;  // must be empty
    virtual std::vector<std::string> list_dir(const std::string& path) = 0;  // entry names, no "." / ".."
    virtual bool exists(const std::string& path) = 0;
};

// tmp + flush + rename, so power loss leaves either the old file or the new one, never half of one.
bool write_file_atomic(FileSystem& fs, const std::string& path, const std::vector<std::uint8_t>& data);
std::string join_path(const std::string& a, const std::string& b);

class PosixFileSystem final : public FileSystem {
public:
    bool read_file(const std::string& path, std::vector<std::uint8_t>* out, std::uint64_t max_bytes) override;
    std::int64_t file_size(const std::string& path) override;
    bool write_file(const std::string& path, const std::vector<std::uint8_t>& data) override;
    bool rename(const std::string& from, const std::string& to) override;
    bool remove(const std::string& path) override;
    bool make_dirs(const std::string& path) override;
    bool remove_dir(const std::string& path) override;
    std::vector<std::string> list_dir(const std::string& path) override;
    bool exists(const std::string& path) override;
};

class MemFileSystem final : public FileSystem {
public:
    bool read_file(const std::string& path, std::vector<std::uint8_t>* out, std::uint64_t max_bytes) override;
    std::int64_t file_size(const std::string& path) override;
    bool write_file(const std::string& path, const std::vector<std::uint8_t>& data) override;
    bool rename(const std::string& from, const std::string& to) override;
    bool remove(const std::string& path) override;
    bool make_dirs(const std::string& path) override;
    bool remove_dir(const std::string& path) override;
    std::vector<std::string> list_dir(const std::string& path) override;
    bool exists(const std::string& path) override;

    // Fault injection: the next write stores only the first n bytes and then fails ("power loss").
    void power_loss_on_next_write(std::size_t n) { cut_after_ = static_cast<std::int64_t>(n); }
    void fail_next_rename() { fail_rename_ = true; }
    std::map<std::string, std::vector<std::uint8_t>>& files() { return files_; }
    std::size_t writes() const { return writes_; }

private:
    std::map<std::string, std::vector<std::uint8_t>> files_;
    std::map<std::string, bool> dirs_;
    std::int64_t cut_after_ = -1;
    bool fail_rename_ = false;
    std::size_t writes_ = 0;
};

}  // namespace ngb::gfx
