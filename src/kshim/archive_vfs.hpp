// SPDX-License-Identifier: GPL-3.0-or-later
// ArchiveVfs: read-only IVfs decorator that serves the game root from an NGBA v1 multi-part archive (game.zpk.001..N
// next to the NRO). Format: 64-byte header ("NGBA", v1, CRC-checked), 4096-aligned entries, trailing index with CRC-32. Paths under `game_prefix`
// ("<root>/game") are answered from the archive's index, each entry a read-only virtual file with case-insensitive
// lookup; everything else (saves/, cache/, settings) passes to the inner backend. Reads that span part boundaries are
// split over the part files with pread. Stack: PosixVfs -> ArchiveVfs -> ZpackVfs -> Kernel, so zpack containers
// stored in the archive decode as they do from a game/ tree.
#pragma once
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "vfs.hpp"

namespace ngb::kshim {

namespace ngba {
constexpr uint32_t kHeaderSize = 64;
constexpr uint16_t kVersion = 1;
constexpr uint16_t kFlagZpack = 1;

enum class Layout { None, Tree, Archive };
// game/ directory -> Tree; else game.zpk.001 in `root` -> Archive; else None.
Layout detect_layout(const std::string& root, const std::string& game_dir = std::string());
std::string part_name(unsigned one_based);  // "game.zpk.001"
std::string with_commas(uint64_t n);        // 2147483648 -> "2,147,483,648"
uint32_t crc32(const void* data, size_t len, uint32_t crc = 0);
}  // namespace ngba

class ArchiveVfs final : public IVfs {
public:
    // `inner` must outlive this object. `game_prefix` is the host path of the virtual game folder (no trailing slash).
    ArchiveVfs(IVfs& inner, std::string game_prefix);
    ~ArchiveVfs() override;

    // First-boot checks and index load for the archive in directory `dir`. Returns "" on success, else one line naming
    // the file with its size on the card and the expected size ("... upload it again").
    std::string open_archive(const std::string& dir);
    size_t entry_count() const { return files_.size(); }
    uint64_t total_size() const { return total_; }
    uint64_t part_size() const { return part_size_; }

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
    VfsError list_names(const std::string& path, std::vector<std::string>& out) override;
    VfsError open_known(const std::string& path, bool write, bool create, bool truncate, const VfsStat& known, Fd& fd) override;
    uint64_t free_bytes(const std::string& path) override { return inner_.free_bytes(path); }
    uint64_t total_bytes(const std::string& path) override { return inner_.total_bytes(path); }

private:
    struct File {
        std::string name;  // original-case path relative to the game root
        uint64_t offset = 0, length = 0;
        uint16_t flags = 0;
    };
    struct Node {  // a directory: lower-case path -> children (lower-case name -> display name, is_dir, file index)
        struct Child {
            std::string display;
            bool dir = false;
            size_t file = 0;
        };
        std::map<std::string, Child> kids;
    };
    static constexpr Fd kBit = 0x80000000u;
    // Relative lower-case path below the game folder; false when `path` is outside it.
    bool rel_of(const std::string& path, std::string& rel) const;
    void add_file(size_t idx);
    bool read_stream(uint64_t off, void* dst, uint64_t len);  // whole-range pread over the parts
    void close_parts();

    IVfs& inner_;
    std::string prefix_;
    std::vector<int> part_fds_;
    uint64_t part_size_ = 0, total_ = 0;
    std::vector<File> files_;
    std::map<std::string, Node> dirs_;                 // lower-case dir path ("" = root) -> children
    std::map<std::string, size_t> by_path_;            // lower-case file path -> files_ index
    std::map<Fd, std::pair<bool, size_t>> open_;       // archive fd -> (is_dir, file index)
    Fd next_ = 1;
    std::mutex mu_;
    std::mutex io_mu_;  // lseek+read fallback where pread is missing
};

}  // namespace ngb::kshim
