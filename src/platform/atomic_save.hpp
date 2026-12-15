// SPDX-License-Identifier: GPL-3.0-or-later
// Atomic save writes with a rolling .bak and crash recovery. Works over an abstract file-ops interface so power
// loss at every step can be simulated in host tests. Design: PLATFORM_LAYER.md section 3 ("write to temp, flush,
// rename; keep one .bak").
//
// Sequence (never relies on rename-over-existing, which the Switch SD devoptab does not guarantee):
//   1. write <path>.tmp, flush+sync, read back and compare
//   2. if <path> exists: delete <path>.bak, rename <path> -> <path>.bak
//   3. rename <path>.tmp -> <path>
// Recovery at boot (recover_save) restores a consistent file from whichever step a crash stopped at.
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace ngb::platform {

class IFileOps {
public:
    virtual ~IFileOps() = default;
    virtual bool make_dirs(const std::string& dir) = 0;
    virtual bool write_file(const std::string& path, const uint8_t* data, size_t n) = 0;  // create/truncate, flush, sync
    virtual bool read_file(const std::string& path, std::vector<uint8_t>& out) = 0;
    virtual bool exists(const std::string& path) = 0;
    virtual bool rename_file(const std::string& from, const std::string& to) = 0;  // `to` must not exist
    virtual bool remove_file(const std::string& path) = 0;
};

enum class SaveResult { Ok, TmpWriteFailed, TmpVerifyFailed, BackupFailed, CommitFailed };
const char* to_string(SaveResult);

inline std::string tmp_name(const std::string& p) { return p + ".tmp"; }
inline std::string bak_name(const std::string& p) { return p + ".bak"; }

SaveResult save_atomic(IFileOps& fs, const std::string& path, const uint8_t* data, size_t n);

enum class RecoverAction { Nothing, RemovedTmp, PromotedTmp, RestoredBackup, Failed };
const char* to_string(RecoverAction);
RecoverAction recover_save(IFileOps& fs, const std::string& path);

// Real implementation on stdio/POSIX (host and libnx/newlib on sdmc:).
class PosixFileOps : public IFileOps {
public:
    bool make_dirs(const std::string& dir) override;
    bool write_file(const std::string& path, const uint8_t* data, size_t n) override;
    bool read_file(const std::string& path, std::vector<uint8_t>& out) override;
    bool exists(const std::string& path) override;
    bool rename_file(const std::string& from, const std::string& to) override;
    bool remove_file(const std::string& path) override;
};

}  // namespace ngb::platform
