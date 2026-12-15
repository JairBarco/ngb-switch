// SPDX-License-Identifier: GPL-3.0-or-later
#include "atomic_save.hpp"

#include <algorithm>
#include <cstdio>
#include <sys/stat.h>
#include <unistd.h>

namespace ngb::platform {

const char* to_string(SaveResult r) {
    switch (r) {
        case SaveResult::Ok: return "ok";
        case SaveResult::TmpWriteFailed: return "temp write failed";
        case SaveResult::TmpVerifyFailed: return "temp verify failed";
        case SaveResult::BackupFailed: return "backup rename failed";
        case SaveResult::CommitFailed: return "commit rename failed";
    }
    return "?";
}
const char* to_string(RecoverAction r) {
    switch (r) {
        case RecoverAction::Nothing: return "nothing to do";
        case RecoverAction::RemovedTmp: return "removed stale temp";
        case RecoverAction::PromotedTmp: return "promoted temp";
        case RecoverAction::RestoredBackup: return "restored backup";
        case RecoverAction::Failed: return "recovery failed";
    }
    return "?";
}

static std::string parent_of(const std::string& p) {
    const size_t i = p.find_last_of('/');
    return i == std::string::npos ? std::string() : p.substr(0, i);
}

SaveResult save_atomic(IFileOps& fs, const std::string& path, const uint8_t* data, size_t n) {
    const std::string tmp = tmp_name(path), bak = bak_name(path);
    const std::string dir = parent_of(path);
    if (!dir.empty()) fs.make_dirs(dir);
    if (!fs.write_file(tmp, data, n)) {
        fs.remove_file(tmp);
        return SaveResult::TmpWriteFailed;
    }
    std::vector<uint8_t> back;
    if (!fs.read_file(tmp, back) || back.size() != n || (n && !std::equal(back.begin(), back.end(), data))) {
        fs.remove_file(tmp);
        return SaveResult::TmpVerifyFailed;
    }
    const bool had_old = fs.exists(path);
    if (had_old) {
        if (fs.exists(bak) && !fs.remove_file(bak)) {
            fs.remove_file(tmp);
            return SaveResult::BackupFailed;
        }
        if (!fs.rename_file(path, bak)) {
            fs.remove_file(tmp);
            return SaveResult::BackupFailed;
        }
    }
    if (!fs.rename_file(tmp, path)) {
        if (had_old) fs.rename_file(bak, path);  // put the old save back
        fs.remove_file(tmp);
        return SaveResult::CommitFailed;
    }
    return SaveResult::Ok;
}

RecoverAction recover_save(IFileOps& fs, const std::string& path) {
    const std::string tmp = tmp_name(path), bak = bak_name(path);
    if (fs.exists(path)) {
        if (fs.exists(tmp)) return fs.remove_file(tmp) ? RecoverAction::RemovedTmp : RecoverAction::Failed;
        return RecoverAction::Nothing;
    }
    if (fs.exists(bak)) {
        // Crash between "path -> bak" and "tmp -> path". tmp, if present, was fully written and verified before
        // the first rename, so it is the newest consistent version.
        if (fs.exists(tmp)) return fs.rename_file(tmp, path) ? RecoverAction::PromotedTmp : RecoverAction::Failed;
        return fs.rename_file(bak, path) ? RecoverAction::RestoredBackup : RecoverAction::Failed;
    }
    if (fs.exists(tmp)) return fs.remove_file(tmp) ? RecoverAction::RemovedTmp : RecoverAction::Failed;  // first save never committed
    return RecoverAction::Nothing;
}

bool PosixFileOps::make_dirs(const std::string& dir) {
    if (dir.empty()) return true;
    std::string cur;
    size_t i = 0;
    // keep a device prefix like "sdmc:" intact: only create directories after the first '/'
    const size_t colon = dir.find(':');
    if (colon != std::string::npos && colon < dir.find('/')) { cur = dir.substr(0, colon + 1); i = colon + 1; }
    while (i <= dir.size()) {
        if (i == dir.size() || dir[i] == '/') {
            if (!cur.empty() && cur != "/" && cur.back() != ':') {
                struct stat st;
                if (stat(cur.c_str(), &st) != 0) {
                    if (mkdir(cur.c_str(), 0777) != 0) return false;
                } else if (!S_ISDIR(st.st_mode)) {
                    return false;
                }
            }
        }
        if (i < dir.size()) cur += dir[i];
        ++i;
    }
    return true;
}

bool PosixFileOps::write_file(const std::string& path, const uint8_t* data, size_t n) {
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    bool ok = n == 0 || std::fwrite(data, 1, n, f) == n;
    ok = std::fflush(f) == 0 && ok;
#if !defined(_WIN32)
    ok = fsync(fileno(f)) == 0 && ok;
#endif
    ok = std::fclose(f) == 0 && ok;
    return ok;
}

bool PosixFileOps::read_file(const std::string& path, std::vector<uint8_t>& out) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    out.clear();
    uint8_t buf[4096];
    size_t r;
    while ((r = std::fread(buf, 1, sizeof buf, f)) > 0) out.insert(out.end(), buf, buf + r);
    const bool ok = !std::ferror(f);
    std::fclose(f);
    return ok;
}

bool PosixFileOps::exists(const std::string& path) {
    struct stat st;
    return stat(path.c_str(), &st) == 0;
}
bool PosixFileOps::rename_file(const std::string& from, const std::string& to) { return std::rename(from.c_str(), to.c_str()) == 0; }
bool PosixFileOps::remove_file(const std::string& path) { return std::remove(path.c_str()) == 0; }

}  // namespace ngb::platform
