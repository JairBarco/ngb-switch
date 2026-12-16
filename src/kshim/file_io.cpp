// SPDX-License-Identifier: GPL-3.0-or-later
// NT file I/O over IVfs: object name -> symbolic links -> Xbox device path -> platform path mapper -> case-resolved
// host path -> IVfs. Synchronous: every request completes before returning (STATUS_SUCCESS, never STATUS_PENDING);
// a completion event is signalled; APC completion routines are not run (reported loudly).
// Layouts: FILE_* information classes per nxdk lib/xboxkrnl/xboxkrnl.h (CC0-1.0) offsets, written out here.
#include <algorithm>

#include "kernel.hpp"

namespace ngb::kshim {

struct Kernel::FileState {
    std::string xbox_path;  // device path after link resolution (for relative opens and diagnostics)
    std::string host_path;
    // Crash-safe overwrite (shadow): an existing file on a writable drive opened with truncation is written to
    // host_path + kShadowSuffix and moved over host_path when the handle closes; until then the old bytes stay intact,
    // so a run killed mid-save leaves the old file, never a torn one. Empty = writes go to host_path directly.
    std::string shadow_path;
    bool is_dir = false, can_read = false, can_write = false, writable_drive = false, delete_on_close = false;
    bool dvd = false;
    IVfs::Fd fd = 0;
    uint64_t pos = 0;
    bool listed = false;
    std::vector<VfsEntry> entries;
    size_t cursor = 0;
    bool returned_any = false;
    std::string mask = "*";
};

namespace {

constexpr uint32_t kClass_Directory = 1, kClass_Basic = 4, kClass_Standard = 5, kClass_Rename = 10,
                   kClass_Disposition = 13, kClass_Position = 14, kClass_Allocation = 19, kClass_EndOfFile = 20,
                   kClass_NetworkOpen = 34;
constexpr uint32_t kFs_Volume = 1, kFs_Size = 3, kFs_Device = 4, kFs_Attribute = 5, kFs_FullSize = 7;

NTSTATUS from_vfs(VfsError e) {
    switch (e) {
        case VfsError::Ok: return st::SUCCESS;
        case VfsError::NotFound: return st::OBJECT_NAME_NOT_FOUND;
        case VfsError::ParentNotFound: return st::OBJECT_PATH_NOT_FOUND;
        case VfsError::Exists: return st::OBJECT_NAME_COLLISION;
        case VfsError::IsDir: return st::FILE_IS_A_DIRECTORY;
        case VfsError::NotDir: return st::NOT_A_DIRECTORY;
        case VfsError::NotEmpty: return st::DIRECTORY_NOT_EMPTY;
        case VfsError::ReadOnly: return st::ACCESS_DENIED;
        case VfsError::NoSpace: return st::DISK_FULL;
        case VfsError::BadHandle: return st::INVALID_HANDLE;
        case VfsError::Io: return st::UNSUCCESSFUL;
    }
    return st::UNSUCCESSFUL;
}

char lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }

// DOS-style, case-insensitive: '*' any run, '?' one char; "*.*" also matches names without a dot.
bool wild_match(const std::string& pat, const std::string& name) {
    if (pat == "*" || pat == "*.*") return true;
    size_t p = 0, n = 0, star = std::string::npos, mark = 0;
    while (n < name.size()) {
        if (p < pat.size() && (pat[p] == '?' || lower(pat[p]) == lower(name[n]))) { ++p; ++n; }
        else if (p < pat.size() && pat[p] == '*') { star = p++; mark = n; }
        else if (star != std::string::npos) { p = star + 1; n = ++mark; }
        else return false;
    }
    while (p < pat.size() && pat[p] == '*') ++p;
    return p == pat.size();
}

// Suffix of a shadow file (see FileState::shadow_path). Hidden from directory listings.
const char kShadowSuffix[] = ".ngb-tmp";
bool is_shadow_name(const std::string& n) {
    const size_t k = sizeof kShadowSuffix - 1;
    return n.size() > k && n.compare(n.size() - k, k, kShadowSuffix) == 0;
}

// Raw hard disk partitions (\Device\Harddisk0\PartitionN, the bare device): the retail layout, offsets and lengths
// in bytes, per xboxdevwiki "Hard Drive" (https://xboxdevwiki.net/Hard_Drive, unverified against a console). 0 is
// the config area, 1 E:, 2 C:, 3-5 the X/Y/Z title caches. XAPI asks a cache partition for its geometry before it
// formats it (a fresh disk: the config area holds no cache table yet).
struct HddPartition { uint64_t start, length; };
constexpr HddPartition kHddPartitions[] = {
    {0x00000000ull, 0x00080000ull}, {0xABE80000ull, 0x1312D6000ull}, {0x8CA80000ull, 0x1F400000ull},
    {0x00080000ull, 0x2EE00000ull}, {0x2EE80000ull, 0x2EE00000ull}, {0x5DC80000ull, 0x2EE00000ull},
};
constexpr uint32_t kHddSector = 512;
// CTL_CODE(IOCTL_DISK_BASE = 7, function, METHOD_BUFFERED, access), the public NT disk control codes (Microsoft
// winioctl.h documentation, docs/ATTRIBUTION.md; the Xbox kernel is assumed to use the same values, unverified).
constexpr uint32_t kIoctlDiskGetDriveGeometry = 0x00070000, kIoctlDiskGetPartitionInfo = 0x00074004;
// CTL_CODE(FILE_DEVICE_FILE_SYSTEM = 9, 8, METHOD_BUFFERED, FILE_ANY_ACCESS).
constexpr uint32_t kFsctlDismountVolume = 0x00090020;

// Partition number of a bare "\Device\Harddisk0\PartitionN" device path (an optional trailing '\'), else -1.
int hdd_partition(const std::string& path) {
    static const char kPrefix[] = "\\device\\harddisk0\\partition";
    const size_t n = sizeof kPrefix - 1;
    if (path.size() <= n) return -1;
    for (size_t i = 0; i < n; ++i)
        if (lower(path[i]) != kPrefix[i]) return -1;
    std::string rest = path.substr(n);
    if (!rest.empty() && rest.back() == '\\') rest.pop_back();
    if (rest.size() != 1 || rest[0] < '0' || rest[0] > '5') return -1;
    return rest[0] - '0';
}

uint64_t alloc_size(uint64_t size) { return (size + 0x3FFF) & ~uint64_t(0x3FFF); }  // 16 KB clusters (FATX; unverified for DVD)

}  // namespace

bool Kernel::object_name(uint32_t oa_va, std::string& out, NTSTATUS& err) {
    if (!oa_va || !mem.valid(oa_va, 12)) { err = st::INVALID_PARAMETER; return false; }
    const uint32_t root = mem.rd32(oa_va), name_va = mem.rd32(oa_va + 4);
    const std::string name = read_ansi(name_va);
    // Pseudo-handles for the two well-known object directories: ObDosDevicesDirectory() = (HANDLE)-3 (\??) and
    // ObWin32NamedObjectsDirectory() = (HANDLE)-4 (\BaseNamedObjects). XAPI's CreateFile passes -3 with a name such as
    // "d:\x". Values from nxdk lib/xboxkrnl/xboxkrnl.h (MIT, read only) and Cxbx-Reloaded EmuKrnlOb.cpp (read only).
    if (root == kObDosDevicesDirectory || root == kObWin32NamedObjectsDirectory) {
        if (name.empty() || name[0] == '\\') { err = st::OBJECT_NAME_INVALID; return false; }
        out = (root == kObDosDevicesDirectory ? "\\??\\" : "\\BaseNamedObjects\\") + name;
        err = st::SUCCESS;
        return true;
    }
    if (root) {
        Object* r = ob.from_handle(root);
        if (!r) {
            diag.warn("object name: unknown root directory handle " + hex32(root) + " for '" + name + "'");
            err = st::INVALID_HANDLE;
            return false;
        }
        std::string prefix = r->name;
        if (r->type == ObType::File && r->ext) prefix = static_cast<FileState*>(r->ext.get())->xbox_path;
        if (prefix.empty() || (!name.empty() && name[0] == '\\')) { err = st::OBJECT_NAME_INVALID; return false; }
        out = name.empty() ? prefix : prefix + "\\" + name;
    } else {
        out = name;
    }
    if (out.empty()) { err = st::OBJECT_NAME_INVALID; return false; }
    err = st::SUCCESS;
    return true;
}

namespace {
struct Resolved {
    NTSTATUS status = st::SUCCESS;
    std::string device_path, host_path, drive_root;
    bool writable = false, dvd = false;
};
}  // namespace

struct FileOps {
    static Resolved resolve(Kernel& k, const std::string& name, const char* who) {
        Resolved r;
        r.device_path = k.ob.resolve_links(name);
        const platform::MappedPath m = platform::map_xbox_path(k.cfg.roots, r.device_path);
        if (!m.ok()) {
            switch (m.error) {
                case platform::PathError::NoDrive: case platform::PathError::UnknownDrive:
                case platform::PathError::NotMapped:
                    k.diag.warn(std::string(who) + ": '" + name + "' (-> '" + r.device_path + "') is outside the mapped Xbox namespace: " +
                                platform::to_string(m.error));
                    r.status = st::OBJECT_PATH_NOT_FOUND;
                    break;
                default:
                    k.diag.warn(std::string(who) + ": rejected path '" + name + "': " + platform::to_string(m.error));
                    r.status = st::OBJECT_NAME_INVALID;
                    break;
            }
            return r;
        }
        std::string root = k.cfg.roots.root;
        while (!root.empty() && root.back() == '/') root.pop_back();
        r.drive_root = root + "/" + m.host_dir_prefix;
        const platform::CaseResolved cr = platform::resolve_case(r.drive_root, m.components, k.vfs);
        if (cr.ambiguous) k.diag.warn(std::string(who) + ": several case variants of '" + name + "'; using " + cr.path);
        r.host_path = cr.path;
        r.writable = m.writable;
        r.dvd = m.drive == platform::Drive::D;
        return r;
    }

    // mkdir -p for the drive's directory under the root (writable drives exist on a real Xbox before any file does).
    static void ensure_drive_root(Kernel& k, const std::string& dir) {
        std::string root = k.cfg.roots.root;
        while (!root.empty() && root.back() == '/') root.pop_back();
        std::string cur = root;
        VfsStat s;
        if (k.vfs.stat(cur, s) != VfsError::Ok) k.vfs.mkdir(cur);
        const std::string rest = dir.size() > root.size() ? dir.substr(root.size() + 1) : std::string();
        size_t i = 0;
        while (i < rest.size()) {
            size_t j = rest.find('/', i);
            if (j == std::string::npos) j = rest.size();
            cur += "/" + rest.substr(i, j - i);
            if (k.vfs.stat(cur, s) != VfsError::Ok) k.vfs.mkdir(cur);
            i = j + 1;
        }
    }

    // A shadow file whose target is gone is a finished overwrite cut between "remove target" and "rename shadow"
    // (commit_shadow removes the target only after the shadow is complete and flushed): finish the move. A shadow next
    // to an existing target is an unfinished write and is ignored (the next shadowed open truncates it).
    static void recover_shadow(Kernel& k, const std::string& host_path) {
        VfsStat s;
        const std::string tmp = host_path + kShadowSuffix;
        if (k.vfs.stat(host_path, s) == VfsError::NotFound && k.vfs.stat(tmp, s) == VfsError::Ok && !s.is_dir &&
            k.vfs.rename(tmp, host_path) == VfsError::Ok)
            k.diag.warn("file: finished an interrupted save of '" + host_path + "'");
    }

    // Moves the finished shadow over its target: flush, close, rename (atomic where the host allows replacing an
    // existing name), otherwise remove the target and rename (recover_shadow covers a stop in between).
    static VfsError commit_shadow(IVfs& v, Kernel::FileState& f) {
        if (f.fd) {
            v.flush(f.fd);
            v.close(f.fd);
            f.fd = 0;
        }
        const std::string tmp = f.shadow_path;
        f.shadow_path.clear();
        if (v.rename(tmp, f.host_path) == VfsError::Ok) return VfsError::Ok;
        VfsStat s;
        if (v.stat(f.host_path, s) == VfsError::Ok) {
            const VfsError re = v.remove(f.host_path);
            if (re != VfsError::Ok) return re;
        }
        return v.rename(tmp, f.host_path);
    }

    // A stale shadow beside a name that is being deleted or renamed away must go first, or recover_shadow would bring a
    // torn file back under that name. (Shadow first: a stop in between leaves the target, never a torn file.)
    static void drop_stale_shadow(IVfs& v, const std::string& host_path) { v.remove(host_path + kShadowSuffix); }

    static void write_times(Kernel& k, uint32_t va, uint64_t t) {
        for (int i = 0; i < 4; ++i) k.mem.wr64(va + 8 * i, t);
    }

    static uint32_t attributes(const VfsStat& s, bool dvd) {
        if (s.is_dir) return fa::ATTRIBUTE_DIRECTORY | ((s.read_only || dvd) ? fa::ATTRIBUTE_READONLY : 0);
        return (s.read_only || dvd) ? fa::ATTRIBUTE_READONLY : fa::ATTRIBUTE_NORMAL;
    }

    static void network_open(Kernel& k, uint32_t va, const VfsStat& s, bool dvd) {
        write_times(k, va, s.mtime);
        k.mem.wr64(va + 0x20, alloc_size(s.size));
        k.mem.wr64(va + 0x28, s.size);
        k.mem.wr32(va + 0x30, attributes(s, dvd));
        k.mem.wr32(va + 0x34, 0);
    }
};

NTSTATUS Kernel::create_file(uint32_t handle_va, uint32_t access, uint32_t oa_va, uint32_t iosb_va,
                             uint32_t disposition, uint32_t options, const char* who) {
    if (!mem.valid(handle_va, 4)) return st::ACCESS_VIOLATION;
    if (disposition > fa::OVERWRITE_IF) return st::INVALID_PARAMETER;
    if ((options & fa::DIRECTORY_FILE) && (options & fa::NON_DIRECTORY_FILE)) return st::INVALID_PARAMETER;
    std::string name;
    NTSTATUS err;
    if (!object_name(oa_va, name, err)) return err;
    if (diag.wants(Sev::Debug)) diag.debug(std::string(who) + ": '" + name + "' disposition " + std::to_string(disposition));
    Resolved r = FileOps::resolve(*this, name, who);
    if (!nt_success(r.status)) return r.status;

    const bool want_write = (access & (fa::GENERIC_WRITE | fa::GENERIC_ALL | fa::WRITE_DATA | fa::APPEND_DATA)) != 0;
    const bool creating = disposition != fa::OPEN && disposition != fa::OVERWRITE;
    if ((want_write || (creating && disposition != fa::OPEN_IF)) && !r.writable) return st::ACCESS_DENIED;
    if (r.writable) FileOps::ensure_drive_root(*this, r.drive_root);

    auto fs = std::make_shared<FileState>();
    fs->xbox_path = r.device_path;
    fs->host_path = r.host_path;
    fs->writable_drive = r.writable;
    fs->dvd = r.dvd;
    fs->can_read = true;
    fs->can_write = want_write;
    fs->delete_on_close = (options & fa::DELETE_ON_CLOSE) != 0;
    if (fs->delete_on_close && !r.writable) return st::CANNOT_DELETE;

    uint32_t info = fa::OPENED;
    if (r.writable) FileOps::recover_shadow(*this, r.host_path);
    VfsStat s;
    const VfsError se = vfs.stat(r.host_path, s);
    if (se == VfsError::Ok) {
        if (s.is_dir) {
            if (options & fa::NON_DIRECTORY_FILE) return st::FILE_IS_A_DIRECTORY;
            if (disposition == fa::CREATE) return st::OBJECT_NAME_COLLISION;
            if (disposition != fa::OPEN && disposition != fa::OPEN_IF) return st::FILE_IS_A_DIRECTORY;
            fs->is_dir = true;
            fs->can_write = false;
        } else {
            if (options & fa::DIRECTORY_FILE) return st::NOT_A_DIRECTORY;
            if (disposition == fa::CREATE) return st::OBJECT_NAME_COLLISION;
            const bool trunc = disposition == fa::OVERWRITE || disposition == fa::OVERWRITE_IF || disposition == fa::SUPERSEDE;
            if (trunc && !r.writable) return st::ACCESS_DENIED;
            if (trunc && !fs->delete_on_close) fs->shadow_path = r.host_path + kShadowSuffix;
            const VfsError oe = fs->shadow_path.empty() ? vfs.open(r.host_path, want_write || trunc, false, trunc, fs->fd)
                                                        : vfs.open(fs->shadow_path, true, true, true, fs->fd);
            if (oe != VfsError::Ok) return from_vfs(oe);
            info = disposition == fa::SUPERSEDE ? fa::SUPERSEDED : trunc ? fa::OVERWRITTEN : fa::OPENED;
        }
    } else {
        if (se != VfsError::NotFound && se != VfsError::ParentNotFound) return from_vfs(se);
        if (disposition == fa::OPEN || disposition == fa::OVERWRITE)
            return se == VfsError::ParentNotFound ? st::OBJECT_PATH_NOT_FOUND : st::OBJECT_NAME_NOT_FOUND;
        if (!r.writable) return st::ACCESS_DENIED;
        if (options & fa::DIRECTORY_FILE) {
            const VfsError me = vfs.mkdir(r.host_path);
            if (me != VfsError::Ok) return from_vfs(me);
            fs->is_dir = true;
            fs->can_write = false;
        } else {
            const VfsError oe = vfs.open(r.host_path, true, true, true, fs->fd);
            if (oe != VfsError::Ok) return from_vfs(oe);
        }
        info = fa::CREATED;
    }

    uint32_t body = 0, h = 0;
    NTSTATUS s2 = ob.create(ObType::File, "", body);
    if (!nt_success(s2)) {
        if (fs->fd) vfs.close(fs->fd);
        return s2;
    }
    Object* o = ob.get(body);
    o->ext = fs;
    IVfs* v = &vfs;
    Diag* dg = &diag;
    o->on_delete = [v, dg](Object& obj) {
        auto* f = static_cast<FileState*>(obj.ext.get());
        if (!f->shadow_path.empty() && !f->delete_on_close) {
            const VfsError e = FileOps::commit_shadow(*v, *f);
            if (e != VfsError::Ok) dg->error("file: could not replace '" + f->host_path + "' with its new contents (" + to_string(e) + ")");
        }
        if (f->fd) v->close(f->fd);
        f->fd = 0;
        if (!f->shadow_path.empty()) v->remove(f->shadow_path);  // deleted before commit: drop the new bytes
        if (f->delete_on_close) {
            FileOps::drop_stale_shadow(*v, f->host_path);
            v->remove(f->host_path);
        }
    };
    s2 = ob.insert_handle(body, h);
    ob.dereference(body);  // the handle now holds the only reference
    if (!nt_success(s2)) return s2;
    mem.wr32(handle_va, h);
    if (diag.wants(Sev::Debug)) diag.debug(std::string(who) + ": handle " + hex32(h) + " for '" + name + "'");
    if (iosb_va) {
        mem.wr32(iosb_va, st::SUCCESS);
        mem.wr32(iosb_va + 4, info);
    }
    return st::SUCCESS;
}

Kernel::FileState* Kernel::file_of(uint32_t handle, NTSTATUS& err) {
    Object* o = ob.from_handle(handle);
    if (!o) { err = st::INVALID_HANDLE; return nullptr; }
    if (o->type != ObType::File || !o->ext) { err = st::OBJECT_TYPE_MISMATCH; return nullptr; }
    err = st::SUCCESS;
    return static_cast<FileState*>(o->ext.get());
}

NTSTATUS Kernel::NtCreateFile(uint32_t handle_va, uint32_t access, uint32_t oa_va, uint32_t iosb_va, uint32_t,
                              uint32_t, uint32_t, uint32_t disposition, uint32_t options) {
    return create_file(handle_va, access, oa_va, iosb_va, disposition, options, "NtCreateFile");
}

NTSTATUS Kernel::IoCreateFile(uint32_t handle_va, uint32_t access, uint32_t oa_va, uint32_t iosb_va, uint32_t,
                              uint32_t, uint32_t, uint32_t disposition, uint32_t create_options, uint32_t) {
    return create_file(handle_va, access, oa_va, iosb_va, disposition, create_options, "IoCreateFile");
}

NTSTATUS Kernel::NtOpenFile(uint32_t handle_va, uint32_t access, uint32_t oa_va, uint32_t iosb_va, uint32_t,
                            uint32_t options) {
    return create_file(handle_va, access, oa_va, iosb_va, fa::OPEN, options, "NtOpenFile");
}

NTSTATUS Kernel::NtReadFile(uint32_t h, uint32_t event, uint32_t apc, uint32_t, uint32_t iosb_va, uint32_t buf,
                            uint32_t len, uint32_t offset_va) {
    NTSTATUS err;
    FileState* f = file_of(h, err);
    if (!f) return err;
    if (f->is_dir) return st::INVALID_PARAMETER;
    if (!f->can_read) return st::ACCESS_DENIED;
    uint64_t off = f->pos;
    if (offset_va) {
        const uint64_t o = mem.rd64(offset_va);
        if (o != 0xFFFFFFFFFFFFFFFEull) off = o;  // FILE_USE_FILE_POINTER_POSITION
    }
    uint8_t* dst = len ? mem.ptr(buf, len) : nullptr;
    if (len && !dst) return st::ACCESS_VIOLATION;
    uint64_t size = 0;
    vfs.size(f->fd, size);
    uint32_t got = 0;
    NTSTATUS result = st::SUCCESS;
    if (len && off >= size) {
        result = st::END_OF_FILE;
    } else {
        const VfsError e = vfs.read(f->fd, off, dst, len, got);
        if (e != VfsError::Ok) return from_vfs(e);
        f->pos = off + got;
    }
    if (iosb_va) {
        mem.wr32(iosb_va, result);
        mem.wr32(iosb_va + 4, got);
    }
    if (apc) diag.error("NtReadFile: APC completion routine " + hex32(apc) + " is not supported (request completed synchronously)");
    if (event) NtSetEvent(event, 0);
    return result;
}

NTSTATUS Kernel::NtWriteFile(uint32_t h, uint32_t event, uint32_t apc, uint32_t, uint32_t iosb_va, uint32_t buf,
                             uint32_t len, uint32_t offset_va) {
    NTSTATUS err;
    FileState* f = file_of(h, err);
    if (!f) return err;
    if (f->is_dir) return st::INVALID_PARAMETER;
    if (!f->can_write) return st::ACCESS_DENIED;
    uint64_t off = f->pos;
    if (offset_va) {
        const uint64_t o = mem.rd64(offset_va);
        if (o == 0xFFFFFFFFFFFFFFFFull) vfs.size(f->fd, off);  // FILE_WRITE_TO_END_OF_FILE
        else if (o != 0xFFFFFFFFFFFFFFFEull) off = o;
    }
    const uint8_t* src = len ? mem.ptr(buf, len) : nullptr;
    if (len && !src) return st::ACCESS_VIOLATION;
    uint32_t put = 0;
    const VfsError e = vfs.write(f->fd, off, src, len, put);
    if (e != VfsError::Ok) return from_vfs(e);
    f->pos = off + put;
    if (iosb_va) {
        mem.wr32(iosb_va, st::SUCCESS);
        mem.wr32(iosb_va + 4, put);
    }
    if (apc) diag.error("NtWriteFile: APC completion routine " + hex32(apc) + " is not supported (request completed synchronously)");
    if (event) NtSetEvent(event, 0);
    return st::SUCCESS;
}

NTSTATUS Kernel::NtQueryInformationFile(uint32_t h, uint32_t iosb_va, uint32_t info, uint32_t len, uint32_t cls) {
    NTSTATUS err;
    FileState* f = file_of(h, err);
    if (!f) return err;
    VfsStat s;
    if (f->fd) {
        s.is_dir = false;
        vfs.size(f->fd, s.size);
        VfsStat full;
        if (vfs.stat(f->host_path, full) == VfsError::Ok) s.mtime = full.mtime, s.read_only = full.read_only;
    } else if (vfs.stat(f->host_path, s) != VfsError::Ok) {
        s = VfsStat{};
        s.is_dir = f->is_dir;
    }
    uint32_t need = 0;
    switch (cls) {
        case kClass_Position: need = 8; break;
        case kClass_Standard: need = 24; break;
        case kClass_Basic: need = 40; break;
        case kClass_NetworkOpen: need = 56; break;
        default:
            diag.warn("NtQueryInformationFile: information class " + std::to_string(cls) + " is not supported");
            return st::INVALID_INFO_CLASS;
    }
    if (len < need) return st::INFO_LENGTH_MISMATCH;
    switch (cls) {
        case kClass_Position: mem.wr64(info, f->pos); break;
        case kClass_Standard:
            mem.wr64(info, alloc_size(s.size));
            mem.wr64(info + 8, s.size);
            mem.wr32(info + 16, 1);
            mem.wr8(info + 20, f->delete_on_close ? 1 : 0);
            mem.wr8(info + 21, f->is_dir ? 1 : 0);
            mem.wr16(info + 22, 0);
            break;
        case kClass_Basic:
            FileOps::write_times(*this, info, s.mtime);
            mem.wr32(info + 32, FileOps::attributes(s, f->dvd));
            mem.wr32(info + 36, 0);
            break;
        case kClass_NetworkOpen: FileOps::network_open(*this, info, s, f->dvd); break;
    }
    if (iosb_va) {
        mem.wr32(iosb_va, st::SUCCESS);
        mem.wr32(iosb_va + 4, need);
    }
    return st::SUCCESS;
}

NTSTATUS Kernel::NtSetInformationFile(uint32_t h, uint32_t iosb_va, uint32_t info, uint32_t len, uint32_t cls) {
    NTSTATUS err;
    FileState* f = file_of(h, err);
    if (!f) return err;
    NTSTATUS result = st::SUCCESS;
    switch (cls) {
        case kClass_Position:
            if (len < 8) return st::INFO_LENGTH_MISMATCH;
            f->pos = mem.rd64(info);
            break;
        case kClass_EndOfFile:
        case kClass_Allocation: {
            if (len < 8) return st::INFO_LENGTH_MISMATCH;
            if (cls == kClass_Allocation) break;  // allocation size is advisory here
            if (!f->can_write || !f->fd) return st::ACCESS_DENIED;
            const VfsError e = vfs.truncate(f->fd, mem.rd64(info));
            if (e != VfsError::Ok) return from_vfs(e);
            break;
        }
        case kClass_Disposition:
            if (len < 1) return st::INFO_LENGTH_MISMATCH;
            if (!f->writable_drive) return st::CANNOT_DELETE;
            f->delete_on_close = mem.rd8(info) != 0;
            break;
        case kClass_Basic:
            if (len < 36) return st::INFO_LENGTH_MISMATCH;
            diag.debug("NtSetInformationFile: FileBasicInformation ignored (times/attributes are not stored)");
            break;
        case kClass_Rename: {
            if (len < 16) return st::INFO_LENGTH_MISMATCH;
            if (!f->writable_drive || f->is_dir) return st::ACCESS_DENIED;
            const bool replace = mem.rd8(info) != 0;
            const uint32_t root = mem.rd32(info + 4);
            std::string target = read_ansi(info + 8);
            if (root) {
                Object* r = ob.from_handle(root);
                if (!r || r->type != ObType::File) return st::INVALID_HANDLE;
                target = static_cast<FileState*>(r->ext.get())->xbox_path + "\\" + target;
            }
            Resolved r = FileOps::resolve(*this, target, "NtSetInformationFile(rename)");
            if (!nt_success(r.status)) return r.status;
            if (!r.writable) return st::ACCESS_DENIED;
            VfsStat ts;
            if (vfs.stat(r.host_path, ts) == VfsError::Ok) {
                if (!replace) return st::OBJECT_NAME_COLLISION;
                if (ts.is_dir) return st::ACCESS_DENIED;
                FileOps::drop_stale_shadow(vfs, r.host_path);
                vfs.remove(r.host_path);
            }
            if (!f->shadow_path.empty()) {
                const VfsError ce = FileOps::commit_shadow(vfs, *f);  // the renamed file carries the new contents
                if (ce != VfsError::Ok) return from_vfs(ce);
            }
            const bool w = f->can_write;
            if (f->fd) vfs.close(f->fd);
            f->fd = 0;
            FileOps::drop_stale_shadow(vfs, f->host_path);
            const VfsError e = vfs.rename(f->host_path, r.host_path);
            const std::string reopen = e == VfsError::Ok ? r.host_path : f->host_path;
            vfs.open(reopen, w, false, false, f->fd);
            if (e != VfsError::Ok) return from_vfs(e);
            f->host_path = r.host_path;
            f->xbox_path = r.device_path;
            break;
        }
        default:
            diag.warn("NtSetInformationFile: information class " + std::to_string(cls) + " is not supported");
            return st::INVALID_INFO_CLASS;
    }
    if (iosb_va) {
        mem.wr32(iosb_va, result);
        mem.wr32(iosb_va + 4, 0);
    }
    return result;
}

NTSTATUS Kernel::NtQueryDirectoryFile(uint32_t h, uint32_t event, uint32_t apc, uint32_t, uint32_t iosb_va,
                                      uint32_t info, uint32_t len, uint32_t cls, uint32_t mask_va, uint32_t restart) {
    NTSTATUS err;
    FileState* f = file_of(h, err);
    if (!f) return err;
    if (!f->is_dir) return st::INVALID_PARAMETER;
    if (cls != kClass_Directory) {
        diag.warn("NtQueryDirectoryFile: information class " + std::to_string(cls) + " is not supported");
        return st::INVALID_INFO_CLASS;
    }
    if (apc) diag.error("NtQueryDirectoryFile: APC completion routine is not supported");
    if (!f->listed || (restart & 0xFF)) {
        f->entries.clear();
        const VfsError e = vfs.list_dir(f->host_path, f->entries);
        if (e != VfsError::Ok && e != VfsError::NotFound) return from_vfs(e);
        // Shadow files are ours: finish an interrupted save whose target is gone, then hide them all.
        bool recovered = false;
        for (const VfsEntry& en : f->entries)
            if (is_shadow_name(en.name)) {
                const std::string target = f->host_path + "/" + en.name.substr(0, en.name.size() - (sizeof kShadowSuffix - 1));
                VfsStat ts;
                if (vfs.stat(target, ts) == VfsError::NotFound) {
                    FileOps::recover_shadow(*this, target);
                    recovered = true;
                }
            }
        if (recovered) vfs.list_dir(f->host_path, f->entries);
        f->entries.erase(std::remove_if(f->entries.begin(), f->entries.end(),
                                        [](const VfsEntry& en) { return is_shadow_name(en.name); }),
                         f->entries.end());
        // Deterministic order (case-insensitive name). The real FATX/XDVDFS order is on-disk order: unverified.
        std::sort(f->entries.begin(), f->entries.end(), [](const VfsEntry& a, const VfsEntry& b) {
            return ObjectManager::fold(a.name) < ObjectManager::fold(b.name);
        });
        f->cursor = 0;
        f->returned_any = false;
        if (mask_va) {
            const std::string m = read_ansi(mask_va);
            f->mask = m.empty() ? "*" : m;
        } else if (!f->listed) {
            f->mask = "*";
        }
        f->listed = true;
    }
    while (f->cursor < f->entries.size() && !wild_match(f->mask, f->entries[f->cursor].name)) ++f->cursor;
    if (f->cursor >= f->entries.size()) {
        const NTSTATUS s = f->returned_any ? st::NO_MORE_FILES : st::NO_SUCH_FILE;
        if (iosb_va) {
            mem.wr32(iosb_va, s);
            mem.wr32(iosb_va + 4, 0);
        }
        return s;
    }
    const VfsEntry& e = f->entries[f->cursor];
    const uint32_t need = 0x40 + static_cast<uint32_t>(e.name.size());
    if (len < need) return st::BUFFER_OVERFLOW;  // entry stays queued for the next call
    mem.wr32(info, 0);                           // NextEntryOffset: one entry per call
    mem.wr32(info + 4, static_cast<uint32_t>(f->cursor));
    FileOps::write_times(*this, info + 8, e.st.mtime);
    mem.wr64(info + 0x28, e.st.size);
    mem.wr64(info + 0x30, alloc_size(e.st.size));
    mem.wr32(info + 0x38, FileOps::attributes(e.st, f->dvd));
    mem.wr32(info + 0x3C, static_cast<uint32_t>(e.name.size()));
    mem.write(info + 0x40, e.name.data(), static_cast<uint32_t>(e.name.size()));
    ++f->cursor;
    f->returned_any = true;
    if (iosb_va) {
        mem.wr32(iosb_va, st::SUCCESS);
        mem.wr32(iosb_va + 4, need);
    }
    if (event) NtSetEvent(event, 0);
    return st::SUCCESS;
}

NTSTATUS Kernel::NtQueryFullAttributesFile(uint32_t oa_va, uint32_t info_va) {
    std::string name;
    NTSTATUS err;
    if (!object_name(oa_va, name, err)) return err;
    Resolved r = FileOps::resolve(*this, name, "NtQueryFullAttributesFile");
    if (!nt_success(r.status)) return r.status;
    VfsStat s;
    const VfsError e = vfs.stat(r.host_path, s);
    if (e != VfsError::Ok) return from_vfs(e);
    FileOps::network_open(*this, info_va, s, r.dvd);
    return st::SUCCESS;
}

NTSTATUS Kernel::NtQueryVolumeInformationFile(uint32_t h, uint32_t iosb_va, uint32_t info, uint32_t len, uint32_t cls) {
    NTSTATUS err;
    FileState* f = file_of(h, err);
    if (!f) return err;
    // DVD: 2048-byte sectors, 1 per unit, nothing free. HDD (FATX): 512-byte sectors, 32 per 16 KB cluster.
    const uint32_t bps = f->dvd ? 2048 : 512, spu = f->dvd ? 1 : 32, unit = bps * spu;
    const uint64_t total = vfs.total_bytes(f->host_path) / unit;
    const uint64_t avail = f->dvd ? 0 : vfs.free_bytes(f->host_path) / unit;
    uint32_t need = 0;
    switch (cls) {
        case kFs_Size:
            need = 24;
            if (len < need) return st::INFO_LENGTH_MISMATCH;
            mem.wr64(info, total);
            mem.wr64(info + 8, avail);
            mem.wr32(info + 16, spu);
            mem.wr32(info + 20, bps);
            break;
        case kFs_FullSize:
            need = 32;
            if (len < need) return st::INFO_LENGTH_MISMATCH;
            mem.wr64(info, total);
            mem.wr64(info + 8, avail);
            mem.wr64(info + 16, avail);
            mem.wr32(info + 24, spu);
            mem.wr32(info + 28, bps);
            break;
        case kFs_Device:
            need = 8;
            if (len < need) return st::INFO_LENGTH_MISMATCH;
            mem.wr32(info, f->dvd ? 0x02 : 0x07);  // FILE_DEVICE_CD_ROM / FILE_DEVICE_DISK
            mem.wr32(info + 4, f->dvd ? 0x1 : 0);  // FILE_REMOVABLE_MEDIA for the DVD
            break;
        case kFs_Volume:
        case kFs_Attribute:
        default:
            diag.warn("NtQueryVolumeInformationFile: information class " + std::to_string(cls) + " is not supported");
            return st::INVALID_INFO_CLASS;
    }
    if (iosb_va) {
        mem.wr32(iosb_va, st::SUCCESS);
        mem.wr32(iosb_va + 4, need);
    }
    return st::SUCCESS;
}

NTSTATUS Kernel::NtDeleteFile(uint32_t oa_va) {
    std::string name;
    NTSTATUS err;
    if (!object_name(oa_va, name, err)) return err;
    Resolved r = FileOps::resolve(*this, name, "NtDeleteFile");
    if (!nt_success(r.status)) return r.status;
    if (!r.writable) return st::CANNOT_DELETE;
    FileOps::drop_stale_shadow(vfs, r.host_path);
    return from_vfs(vfs.remove(r.host_path));
}

NTSTATUS Kernel::NtFlushBuffersFile(uint32_t h, uint32_t iosb_va) {
    NTSTATUS err;
    FileState* f = file_of(h, err);
    if (!f) return err;
    if (f->fd) {
        const VfsError e = vfs.flush(f->fd);
        if (e != VfsError::Ok) return from_vfs(e);
    }
    if (iosb_va) {
        mem.wr32(iosb_va, st::SUCCESS);
        mem.wr32(iosb_va + 4, 0);
    }
    return st::SUCCESS;
}

NTSTATUS Kernel::NtDeviceIoControlFile(uint32_t h, uint32_t event, uint32_t apc, uint32_t, uint32_t iosb_va,
                                       uint32_t code, uint32_t, uint32_t, uint32_t out, uint32_t out_len) {
    NTSTATUS err;
    FileState* f = file_of(h, err);
    if (!f) return err;
    if (apc) diag.error("NtDeviceIoControlFile: APC completion routine " + hex32(apc) + " is not supported");
    const int part = hdd_partition(f->xbox_path);
    const HddPartition* p = part >= 0 ? &kHddPartitions[part] : nullptr;
    uint32_t got = 0;
    NTSTATUS result = st::SUCCESS;
    switch (code) {
        case kIoctlDiskGetDriveGeometry:
            // DISK_GEOMETRY: Cylinders (i64), MediaType, TracksPerCylinder, SectorsPerTrack, BytesPerSector. A partition
            // reports itself as one track per cylinder, one sector per track, so Cylinders is its sector count.
            if (!p) { result = st::INVALID_DEVICE_REQUEST; break; }
            if (out_len < 24) { result = st::BUFFER_TOO_SMALL; break; }
            if (!mem.valid(out, 24)) return st::ACCESS_VIOLATION;
            mem.wr64(out, p->length / kHddSector);
            mem.wr32(out + 8, 12);  // FixedMedia
            mem.wr32(out + 12, 1);
            mem.wr32(out + 16, 1);
            mem.wr32(out + 20, kHddSector);
            got = 24;
            break;
        case kIoctlDiskGetPartitionInfo:
            // PARTITION_INFORMATION: StartingOffset, PartitionLength (i64), HiddenSectors, PartitionNumber, then the
            // PartitionType, BootIndicator, RecognizedPartition and RewritePartition bytes.
            if (!p) { result = st::INVALID_DEVICE_REQUEST; break; }
            if (out_len < 32) { result = st::BUFFER_TOO_SMALL; break; }
            if (!mem.valid(out, 32)) return st::ACCESS_VIOLATION;
            mem.wr64(out, p->start);
            mem.wr64(out + 8, p->length);
            mem.wr32(out + 16, 0);
            mem.wr32(out + 20, static_cast<uint32_t>(part));
            mem.wr32(out + 24, part ? 0x00000100u : 0);  // type 0, not bootable, recognized (data partitions), no rewrite
            mem.wr32(out + 28, 0);
            got = 32;
            break;
        default:
            diag.warn("NtDeviceIoControlFile: control code " + hex32(code) + " on '" + f->xbox_path + "' is not supported");
            result = st::INVALID_DEVICE_REQUEST;
            break;
    }
    if (iosb_va && nt_success(result)) {
        mem.wr32(iosb_va, result);
        mem.wr32(iosb_va + 4, got);
    }
    if (event && nt_success(result)) NtSetEvent(event, 0);
    return result;
}

NTSTATUS Kernel::NtFsControlFile(uint32_t h, uint32_t event, uint32_t apc, uint32_t, uint32_t iosb_va, uint32_t code,
                                 uint32_t, uint32_t, uint32_t, uint32_t) {
    NTSTATUS err;
    FileState* f = file_of(h, err);
    if (!f) return err;
    if (apc) diag.error("NtFsControlFile: APC completion routine " + hex32(apc) + " is not supported");
    NTSTATUS result = st::SUCCESS;
    switch (code) {
        case kFsctlDismountVolume:
            // A host folder backs the volume: nothing is mounted to drop. Only the bare partition device takes it.
            if (hdd_partition(f->xbox_path) < 0) result = st::INVALID_DEVICE_REQUEST;
            break;
        default:
            diag.warn("NtFsControlFile: control code " + hex32(code) + " on '" + f->xbox_path + "' is not supported");
            result = st::INVALID_DEVICE_REQUEST;
            break;
    }
    if (iosb_va && nt_success(result)) {
        mem.wr32(iosb_va, result);
        mem.wr32(iosb_va + 4, 0);
    }
    if (event && nt_success(result)) NtSetEvent(event, 0);
    return result;
}

NTSTATUS Kernel::IoCreateSymbolicLink(uint32_t link_va, uint32_t target_va) {
    const std::string link = read_ansi(link_va), target = read_ansi(target_va);
    const NTSTATUS s = ob.create_symlink(link, target);
    if (nt_success(s)) diag.debug("IoCreateSymbolicLink " + link + " -> " + target);
    return s;
}

NTSTATUS Kernel::IoDeleteSymbolicLink(uint32_t link_va) { return ob.delete_symlink(read_ansi(link_va)); }

NTSTATUS Kernel::NtOpenSymbolicLinkObject(uint32_t handle_va, uint32_t oa_va) {
    std::string name;
    NTSTATUS err;
    if (!object_name(oa_va, name, err)) return err;
    uint32_t body = 0, h = 0;
    NTSTATUS s = ob.by_name(name, static_cast<uint32_t>(ObType::SymbolicLink), body, false);
    if (!nt_success(s)) return s;
    s = ob.insert_handle(body, h);
    if (nt_success(s)) mem.wr32(handle_va, h);
    return s;
}

NTSTATUS Kernel::NtQuerySymbolicLinkObject(uint32_t h, uint32_t target_va, uint32_t returned_len_va) {
    Object* o = ob.from_handle(h);
    if (!o) return st::INVALID_HANDLE;
    if (o->type != ObType::SymbolicLink) return st::OBJECT_TYPE_MISMATCH;
    const std::string& t = o->link_target;
    if (returned_len_va) mem.wr32(returned_len_va, static_cast<uint32_t>(t.size()));
    const uint16_t max = mem.rd16(target_va + 2);
    if (t.size() > max) return st::BUFFER_TOO_SMALL;
    mem.write(mem.rd32(target_va + 4), t.data(), static_cast<uint32_t>(t.size()));
    mem.wr16(target_va, static_cast<uint16_t>(t.size()));
    return st::SUCCESS;
}

}  // namespace ngb::kshim
