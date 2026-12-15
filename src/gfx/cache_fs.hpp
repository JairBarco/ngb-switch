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
    // `to` must not exist: the Switch SD devoptab does not guarantee rename-over-existing (src/platform/atomic_save.hpp),
    // so callers remove `to` first. MemFileSystem refuses a rename onto an existing file to catch any caller that relies
    // on replacing it; PosixFileSystem keeps the host behaviour.
    virtual bool rename(const std::string& from, const std::string& to) = 0;
    virtual bool remove(const std::string& path) = 0;
    virtual bool make_dirs(const std::string& path) = 0;
    virtual bool remove_dir(const std::string& path) = 0;  // must be empty
    virtual std::vector<std::string> list_dir(const std::string& path) = 0;  // entry names, no "." / ".."
    virtual bool exists(const std::string& path) = 0;
};

// SD-safe replace, the same sequence as platform::save_atomic (never renames over an existing file):
//   1. write <path>.tmp (write_file flushes and fsyncs)
//   2. if <path> exists: remove <path>.bak, rename <path> -> <path>.bak
//   3. rename <path>.tmp -> <path> (on failure the .bak is renamed back)
//   4. remove <path>.bak (cache files are large; one committed copy is enough)
// A power cut at any step leaves a state recover_atomic() turns into the old or the new file, never half of one.
bool write_file_atomic(FileSystem& fs, const std::string& path, const std::vector<std::uint8_t>& data);

enum class Recovery { Nothing, RemovedLeftovers, PromotedTmp, RestoredBackup, Failed };
const char* to_string(Recovery r);
// Run before reading <path>. <path> present: stale .tmp/.bak are removed. <path> missing but .bak present (cut between
// steps 2 and 3): the .tmp, complete before step 2 began, is promoted, else the .bak is restored. Otherwise a lone .tmp
// (cut during step 1 of a first write) is removed.
Recovery recover_atomic(FileSystem& fs, const std::string& path);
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
    // Power cut: after `ops` more mutating calls (write_file, rename, remove), every mutating call fails without effect
    // until restore_power(). Reads keep working so the test can inspect what survived.
    void power_cut_after(std::size_t ops) { cut_in_ = static_cast<std::int64_t>(ops); }
    void restore_power() { cut_in_ = -1; }
    bool powered_off() const { return cut_in_ == 0; }
    std::map<std::string, std::vector<std::uint8_t>>& files() { return files_; }
    std::size_t writes() const { return writes_; }

private:
    std::map<std::string, std::vector<std::uint8_t>> files_;
    std::map<std::string, bool> dirs_;
    std::int64_t cut_after_ = -1;
    bool fail_rename_ = false;
    std::int64_t cut_in_ = -1;
    bool mutate_ok();  // counts one mutating call against power_cut_after()
    std::size_t writes_ = 0;
};

}  // namespace ngb::gfx
