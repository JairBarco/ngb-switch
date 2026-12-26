// SPDX-License-Identifier: GPL-3.0-or-later
#include "archive_vfs.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "../platform/path_map.hpp"

namespace ngb::kshim {

namespace ngba {

std::string part_name(unsigned n) {
    char b[32];
    std::snprintf(b, sizeof b, "game.zpk.%03u", n);
    return b;
}

std::string with_commas(uint64_t n) {
    std::string s = std::to_string(n), out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (i && (s.size() - i) % 3 == 0) out += ',';
        out += s[i];
    }
    return out;
}

uint32_t crc32(const void* data, size_t len, uint32_t crc) {
    static uint32_t table[256];
    static bool init = false;
    if (!init) {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
        init = true;
    }
    const uint8_t* p = static_cast<const uint8_t*>(data);
    crc = ~crc;
    for (size_t i = 0; i < len; ++i) crc = table[(crc ^ p[i]) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

Layout detect_layout(const std::string& root, const std::string& game_dir) {
    struct stat sb;
    if (::stat((game_dir.empty() ? root + "/game" : game_dir).c_str(), &sb) == 0 && S_ISDIR(sb.st_mode)) return Layout::Tree;
    if (::stat((root + "/" + part_name(1)).c_str(), &sb) == 0 && S_ISREG(sb.st_mode)) return Layout::Archive;
    return Layout::None;
}

}  // namespace ngba

namespace {
uint16_t rd16(const uint8_t* p) { return uint16_t(p[0] | p[1] << 8); }
uint32_t rd32(const uint8_t* p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }
uint64_t rd64(const uint8_t* p) { return uint64_t(rd32(p)) | uint64_t(rd32(p + 4)) << 32; }

bool pread_all(int fd, uint64_t off, void* dst, uint64_t len, std::mutex& io_mu) {
    uint8_t* d = static_cast<uint8_t*>(dst);
    while (len) {
        const size_t n = size_t(std::min<uint64_t>(len, 1u << 30));
        ssize_t r;
#if defined(__SWITCH__)
        {
            std::lock_guard<std::mutex> g(io_mu);
            r = ::lseek(fd, off_t(off), SEEK_SET) < 0 ? -1 : ::read(fd, d, n);
        }
#else
        (void)io_mu;
        r = ::pread(fd, d, n, off_t(off));
#endif
        if (r <= 0) return false;
        d += r;
        off += uint64_t(r);
        len -= uint64_t(r);
    }
    return true;
}

std::string low(const std::string& s) { return platform::ascii_lower(s); }
}  // namespace

ArchiveVfs::ArchiveVfs(IVfs& inner, std::string game_prefix) : inner_(inner), prefix_(std::move(game_prefix)) {
    while (prefix_.size() > 1 && prefix_.back() == '/') prefix_.pop_back();
}
ArchiveVfs::~ArchiveVfs() { close_parts(); }

void ArchiveVfs::close_parts() {
    for (int fd : part_fds_)
        if (fd >= 0) ::close(fd);
    part_fds_.clear();
}

bool ArchiveVfs::read_stream(uint64_t off, void* dst, uint64_t len) {
    if (off > total_ || len > total_ - off) return false;
    uint8_t* d = static_cast<uint8_t*>(dst);
    while (len) {
        const uint64_t part = off / part_size_, in = off % part_size_;
        if (part >= part_fds_.size()) return false;
        const uint64_t n = std::min(len, part_size_ - in);
        if (!pread_all(part_fds_[part], in, d, n, io_mu_)) return false;
        d += n;
        off += n;
        len -= n;
    }
    return true;
}

std::string ArchiveVfs::open_archive(const std::string& dir) {
    close_parts();
    files_.clear();
    dirs_.clear();
    by_path_.clear();
    const std::string again = ": upload it again";
    const std::string p1 = dir + "/" + ngba::part_name(1);
    int fd1 = ::open(p1.c_str(), O_RDONLY);
    if (fd1 < 0) return ngba::part_name(1) + " is missing" + again;
    struct stat sb;
    if (::fstat(fd1, &sb) != 0 || uint64_t(sb.st_size) < ngba::kHeaderSize) {
        ::close(fd1);
        return ngba::part_name(1) + " is " + ngba::with_commas(uint64_t(sb.st_size)) +
               " bytes, too small for the " + std::to_string(ngba::kHeaderSize) + "-byte archive header" + again;
    }
    uint8_t h[ngba::kHeaderSize];
    const bool got = pread_all(fd1, 0, h, sizeof h, io_mu_);
    ::close(fd1);
    const std::string bad = ngba::part_name(1) + " has a bad header (";
    if (!got) return bad + "unreadable)" + again;
    if (std::memcmp(h, "NGBA", 4) != 0) return bad + "wrong magic)" + again;
    if (rd32(h + 60) != ngba::crc32(h, 60)) return bad + "checksum mismatch)" + again;
    if (rd16(h + 4) != ngba::kVersion) return bad + "unsupported version " + std::to_string(rd16(h + 4)) + ")" + again;
    if (rd16(h + 6) != ngba::kHeaderSize) return bad + "wrong header size)" + again;
    const uint32_t count = rd32(h + 8), index_size = rd32(h + 28), index_crc = rd32(h + 32);
    const uint64_t total = rd64(h + 12), index_off = rd64(h + 20), part_size = rd64(h + 36);
    if (part_size == 0 || total < ngba::kHeaderSize || index_off < ngba::kHeaderSize || index_off > total ||
        index_size > total - index_off || index_size > (1u << 30) || uint64_t(count) * 24 > index_size)
        return bad + "inconsistent sizes)" + again;
    const uint64_t nparts = (total + part_size - 1) / part_size;
    if (nparts > 999) return bad + "too many parts)" + again;
    std::vector<uint64_t> expect(nparts);
    for (uint64_t i = 0; i < nparts; ++i) {
        expect[i] = std::min(part_size, total - i * part_size);
        const std::string name = ngba::part_name(unsigned(i + 1));
        struct stat ps;
        if (::stat((dir + "/" + name).c_str(), &ps) != 0)
            return name + " is missing (expected " + ngba::with_commas(expect[i]) + " bytes)" + again;
        if (uint64_t(ps.st_size) != expect[i])
            return name + " is " + ngba::with_commas(uint64_t(ps.st_size)) + " bytes, expected " +
                   ngba::with_commas(expect[i]) + again;
    }
    for (uint64_t i = 0; i < nparts; ++i) {
        const int fd = ::open((dir + "/" + ngba::part_name(unsigned(i + 1))).c_str(), O_RDONLY);
        if (fd < 0) {
            close_parts();
            return ngba::part_name(unsigned(i + 1)) + " cannot be opened" + again;
        }
        part_fds_.push_back(fd);
    }
    part_size_ = part_size;
    total_ = total;
    const std::string idx_part = ngba::part_name(unsigned(index_off / part_size + 1));
    std::vector<uint8_t> idx(index_size);
    if (index_size && !read_stream(index_off, idx.data(), index_size)) {
        close_parts();
        return idx_part + " index cannot be read" + again;
    }
    if (ngba::crc32(idx.data(), idx.size()) != index_crc) {
        close_parts();
        return idx_part + " holds a bad index (checksum mismatch)" + again;
    }
    size_t pos = 0;
    for (uint32_t i = 0; i < count; ++i) {
        if (idx.size() - pos < 24) { pos = SIZE_MAX; break; }
        File f;
        f.offset = rd64(&idx[pos]);
        f.length = rd64(&idx[pos + 8]);
        const uint16_t plen = rd16(&idx[pos + 16]);
        f.flags = rd16(&idx[pos + 18]);
        pos += 24;
        if (idx.size() - pos < plen || plen == 0 || f.offset > total || f.length > total - f.offset) { pos = SIZE_MAX; break; }
        f.name.assign(reinterpret_cast<const char*>(&idx[pos]), plen);
        pos += plen;
        bool okp = f.name.front() != '/' && f.name.back() != '/' && f.name.find('\\') == std::string::npos;
        size_t s = 0;
        while (okp && s <= f.name.size()) {
            size_t e = f.name.find('/', s);
            if (e == std::string::npos) e = f.name.size();
            const std::string c = f.name.substr(s, e - s);
            if (c.empty() || c == "." || c == "..") okp = false;
            s = e + 1;
        }
        if (!okp || by_path_.count(low(f.name))) { pos = SIZE_MAX; break; }
        files_.push_back(std::move(f));
        add_file(files_.size() - 1);
    }
    if (pos == SIZE_MAX) {
        close_parts();
        files_.clear();
        dirs_.clear();
        by_path_.clear();
        return idx_part + " holds a bad index (invalid entry)" + again;
    }
    return {};
}

void ArchiveVfs::add_file(size_t idx) {
    const std::string& name = files_[idx].name;
    by_path_[low(name)] = idx;
    dirs_[""];
    std::string dir;  // lower-case path of the directory being filled
    size_t s = 0;
    while (true) {
        const size_t e = name.find('/', s);
        const std::string comp = name.substr(s, e == std::string::npos ? std::string::npos : e - s);
        auto& kid = dirs_[dir].kids[low(comp)];
        if (e == std::string::npos) {
            kid.display = comp;
            kid.dir = false;
            kid.file = idx;
            return;
        }
        if (kid.display.empty()) kid.display = comp;
        kid.dir = true;
        dir += (dir.empty() ? "" : "/") + low(comp);
        dirs_[dir];
        s = e + 1;
    }
}

bool ArchiveVfs::rel_of(const std::string& path, std::string& rel) const {
    if (path.compare(0, prefix_.size(), prefix_) != 0) return false;
    if (path.size() == prefix_.size()) { rel.clear(); return true; }
    if (path[prefix_.size()] != '/') return false;
    rel = low(path.substr(prefix_.size() + 1));
    while (!rel.empty() && rel.back() == '/') rel.pop_back();
    return true;
}

VfsError ArchiveVfs::stat(const std::string& path, VfsStat& out) {
    std::string rel;
    if (!rel_of(path, rel)) return inner_.stat(path, out);
    out = VfsStat();
    out.read_only = true;
    if (dirs_.count(rel)) { out.is_dir = true; return VfsError::Ok; }
    auto it = by_path_.find(rel);
    if (it == by_path_.end()) return VfsError::NotFound;
    out.size = files_[it->second].length;
    return VfsError::Ok;
}

VfsError ArchiveVfs::open(const std::string& path, bool write, bool create, bool truncate, Fd& fd) {
    std::string rel;
    if (!rel_of(path, rel)) return inner_.open(path, write, create, truncate, fd);
    if (write || create || truncate) return VfsError::ReadOnly;
    std::lock_guard<std::mutex> g(mu_);
    std::pair<bool, size_t> v{false, 0};
    if (dirs_.count(rel)) {
        v.first = true;
    } else {
        auto it = by_path_.find(rel);
        if (it == by_path_.end()) return VfsError::NotFound;
        v.second = it->second;
    }
    fd = kBit | next_++;
    open_[fd] = v;
    return VfsError::Ok;
}

VfsError ArchiveVfs::close(Fd fd) {
    if (!(fd & kBit)) return inner_.close(fd);
    std::lock_guard<std::mutex> g(mu_);
    return open_.erase(fd) ? VfsError::Ok : VfsError::BadHandle;
}

VfsError ArchiveVfs::read(Fd fd, uint64_t off, void* dst, uint32_t len, uint32_t& got) {
    if (!(fd & kBit)) return inner_.read(fd, off, dst, len, got);
    std::pair<bool, size_t> v;
    {
        std::lock_guard<std::mutex> g(mu_);
        auto it = open_.find(fd);
        if (it == open_.end()) return VfsError::BadHandle;
        v = it->second;
    }
    got = 0;
    if (v.first) return VfsError::IsDir;
    const File& f = files_[v.second];
    if (off >= f.length) return VfsError::Ok;
    const uint32_t n = uint32_t(std::min<uint64_t>(len, f.length - off));
    if (!read_stream(f.offset + off, dst, n)) return VfsError::Io;
    got = n;
    return VfsError::Ok;
}

VfsError ArchiveVfs::write(Fd fd, uint64_t off, const void* src, uint32_t len, uint32_t& put) {
    if (!(fd & kBit)) return inner_.write(fd, off, src, len, put);
    put = 0;
    return VfsError::ReadOnly;
}

VfsError ArchiveVfs::size(Fd fd, uint64_t& out) {
    if (!(fd & kBit)) return inner_.size(fd, out);
    std::lock_guard<std::mutex> g(mu_);
    auto it = open_.find(fd);
    if (it == open_.end()) return VfsError::BadHandle;
    out = it->second.first ? 0 : files_[it->second.second].length;
    return VfsError::Ok;
}

VfsError ArchiveVfs::truncate(Fd fd, uint64_t n) {
    return (fd & kBit) ? VfsError::ReadOnly : inner_.truncate(fd, n);
}
VfsError ArchiveVfs::flush(Fd fd) { return (fd & kBit) ? VfsError::Ok : inner_.flush(fd); }

VfsError ArchiveVfs::mkdir(const std::string& path) {
    std::string rel;
    return rel_of(path, rel) ? VfsError::ReadOnly : inner_.mkdir(path);
}
VfsError ArchiveVfs::remove(const std::string& path) {
    std::string rel;
    return rel_of(path, rel) ? VfsError::ReadOnly : inner_.remove(path);
}
VfsError ArchiveVfs::rename(const std::string& from, const std::string& to) {
    std::string a, b;
    return (rel_of(from, a) || rel_of(to, b)) ? VfsError::ReadOnly : inner_.rename(from, to);
}

VfsError ArchiveVfs::open_known(const std::string& path, bool write, bool create, bool truncate, const VfsStat& known,
                                Fd& fd) {
    std::string rel;
    if (!rel_of(path, rel)) return inner_.open_known(path, write, create, truncate, known, fd);
    return open(path, write, create, truncate, fd);  // the archive's own files: open() is in memory already
}

VfsError ArchiveVfs::list_names(const std::string& path, std::vector<std::string>& out) {
    std::string rel;
    if (!rel_of(path, rel)) return inner_.list_names(path, out);
    return IVfs::list_names(path, out);  // the archive's own folders: list_dir is in memory already
}

VfsError ArchiveVfs::list_dir(const std::string& path, std::vector<VfsEntry>& out) {
    std::string rel;
    if (!rel_of(path, rel)) return inner_.list_dir(path, out);
    auto it = dirs_.find(rel);
    if (it == dirs_.end()) return by_path_.count(rel) ? VfsError::NotDir : VfsError::NotFound;
    out.clear();
    for (const auto& kv : it->second.kids) {
        VfsEntry e;
        e.name = kv.second.display;
        e.st.read_only = true;
        e.st.is_dir = kv.second.dir;
        if (!kv.second.dir) e.st.size = files_[kv.second.file].length;
        out.push_back(std::move(e));
    }
    return VfsError::Ok;
}

}  // namespace ngb::kshim
