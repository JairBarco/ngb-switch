// SPDX-License-Identifier: GPL-3.0-or-later
// File I/O over the in-memory VFS and the src/platform path mapper: NtCreateFile, NtOpenFile, IoCreateFile,
// NtReadFile, NtWriteFile, NtQueryInformationFile, NtSetInformationFile, NtQueryDirectoryFile,
// NtQueryFullAttributesFile, NtQueryVolumeInformationFile, NtDeleteFile, NtFlushBuffersFile, NtDeviceIoControlFile,
// NtFsControlFile. Synthetic files only.
#include "kshim_test.hpp"

using namespace kt;

namespace {

struct FileEnv : Env {
    explicit FileEnv(const KernelConfig& c = small_config()) : Env(c) {
        vfs.put_file("sd/game/default.xbe", "XBEH-synthetic");
        vfs.put_file("sd/game/Media/Title.XPR", std::string("0123456789ABCDEF"));
        vfs.put_file("sd/game/Media/Stage1.dat", std::string(5000, 'x'));
        vfs.put_file("sd/game/Media/stage2.dat", "two");
        vfs.put_file("sd/game/Media/readme.txt", "hello");
        vfs.put_dir("sd/game/Media/Sub");
        vfs.read_only_prefixes.push_back("sd/game");
    }
    uint32_t iosb = 0, ph = 0;
    NTSTATUS open(const std::string& path, uint32_t access, uint32_t disposition, uint32_t options, uint32_t& h,
                  uint32_t root = 0) {
        if (!iosb) { iosb = buf(8); ph = buf(4); }
        const NTSTATUS s = k.NtCreateFile(ph, access, oa(path, root), iosb, 0, 0, 0, disposition, options);
        h = nt_success(s) ? k.mem.rd32(ph) : 0;
        return s;
    }
    uint32_t info() { return k.mem.rd32(iosb + 4); }
    std::string read_all(uint32_t h, uint32_t n) {
        const uint32_t b = buf(n), off = buf(8);
        k.mem.wr64(off, 0);
        if (k.NtReadFile(h, 0, 0, 0, iosb, b, n, off) != st::SUCCESS) return "<fail>";
        std::string s(k.mem.rd32(iosb + 4), '\0');
        k.mem.read(b, &s[0], static_cast<uint32_t>(s.size()));
        return s;
    }
};

constexpr uint32_t R = fa::GENERIC_READ | fa::SYNCHRONIZE, W = fa::GENERIC_READ | fa::GENERIC_WRITE | fa::SYNCHRONIZE;

}  // namespace

TEST(NtCreateFile_open_dvd_file_case_insensitive) {
    FileEnv e;
    uint32_t h;
    CHECK(e.open("\\Device\\CdRom0\\media\\title.xpr", R, fa::OPEN, fa::NON_DIRECTORY_FILE, h) == st::SUCCESS);
    CHECK(e.info() == fa::OPENED);
    CHECK(e.read_all(h, 64) == "0123456789ABCDEF");
    CHECK(e.k.NtClose(h) == st::SUCCESS);
    CHECK(e.vfs.open_count() == 0);  // closing the handle closed the host file
    CHECK(e.open("\\??\\D:\\MEDIA\\README.TXT", R, fa::OPEN, 0, h) == st::SUCCESS);  // drive-letter form
    CHECK(e.read_all(h, 64) == "hello");
    e.k.NtClose(h);
}

// The game tree is read-only for the whole run, so each of its folders is listed once for name resolution (every
// NtCreateFile used to list every folder on its path: about 1 s of a boot on an M1). Case rules are unchanged on a hit;
// writable drives are never cached.
TEST(game_tree_listings_are_cached_but_writable_drives_are_not) {
    FileEnv e;
    uint32_t h;
    CHECK(e.open("\\Device\\CdRom0\\media\\title.xpr", R, fa::OPEN, fa::NON_DIRECTORY_FILE, h) == st::SUCCESS);   // lists \ and Media
    e.k.NtClose(h);
    CHECK(e.open("\\Device\\CdRom0\\MEDIA\\Stage2.DAT", R, fa::OPEN, 0, h) == st::SUCCESS);   // a cache hit still folds case
    CHECK(e.read_all(h, 8) == "two");
    e.k.NtClose(h);
    e.vfs.put_file("sd/game/Media/late.bin", "late");   // behind the cache's back: the game tree cannot change at run time
    CHECK(e.open("\\Device\\CdRom0\\Media\\late.bin", R, fa::OPEN, 0, h) == st::SUCCESS);   // exact spelling needs no listing
    e.k.NtClose(h);
    CHECK(e.open("\\Device\\CdRom0\\Media\\LATE.BIN", R, fa::OPEN, 0, h) == st::OBJECT_NAME_NOT_FOUND);   // the stale listing cannot fold it
    // A writable drive lists afresh every time: a file created behind a lookup is found at once.
    const std::string dir = "\\Device\\Harddisk0\\Partition1\\TDATA";
    CHECK(e.open(dir, R, fa::OPEN_IF, fa::DIRECTORY_FILE, h) == st::SUCCESS);
    e.k.NtClose(h);
    CHECK(e.open(dir + "\\a.sav", R, fa::OPEN, 0, h) == st::OBJECT_NAME_NOT_FOUND);
    CHECK(e.open(dir + "\\A.SAV", W, fa::CREATE, 0, h) == st::SUCCESS);
    e.k.NtClose(h);
    CHECK(e.open(dir + "\\a.sav", R, fa::OPEN, 0, h) == st::SUCCESS);   // found case-insensitively
    e.k.NtClose(h);
}

// RC13 Cheats: with saves_blocked the save folders (T:, U:, E:\\TDATA|UDATA) refuse every write, create and delete but still read and
// list; the cache drives are untouched; handles opened earlier keep working; clearing the flag restores everything.
TEST(saves_blocked_makes_the_save_folders_read_only_and_nothing_else) {
    FileEnv e;
    uint32_t h;
    const std::string tdata = "\\Device\\Harddisk0\\Partition1\\TDATA";
    const std::string cache = "\\Device\\Harddisk0\\Partition5";   // Z:
    CHECK(e.open(tdata, R, fa::OPEN_IF, fa::DIRECTORY_FILE, h) == st::SUCCESS);
    e.k.NtClose(h);
    CHECK(e.open(tdata + "\\a.sav", W, fa::CREATE, 0, h) == st::SUCCESS);   // before: saves work
    const uint32_t early = h;   // stays open across the block
    e.k.saves_blocked.store(true);
    CHECK(e.open(tdata + "\\b.sav", W, fa::CREATE, 0, h) == st::ACCESS_DENIED);    // create
    CHECK(e.open(tdata + "\\a.sav", W, fa::OPEN, 0, h) == st::ACCESS_DENIED);      // open for write
    CHECK(e.open(tdata + "\\a.sav", R, fa::OPEN, 0, h) == st::SUCCESS);            // reads still work
    e.k.NtClose(h);
    CHECK(e.open(tdata, R, fa::OPEN, fa::DIRECTORY_FILE, h) == st::SUCCESS);         // listings too
    e.k.NtClose(h);
    CHECK(e.open("\\Device\\Harddisk0\\Partition1\\UDATA\\x.sav", W, fa::CREATE, 0, h) != st::SUCCESS);
    CHECK(e.open(cache + "\\tmp.bin", W, fa::CREATE, 0, h) == st::SUCCESS);        // the cache drive is not a save folder
    e.k.NtClose(h);
    e.k.NtClose(early);
    e.k.saves_blocked.store(false);
    CHECK(e.open(tdata + "\\b.sav", W, fa::CREATE, 0, h) == st::SUCCESS);          // cleared: back to normal
    e.k.NtClose(h);
}

TEST(NtCreateFile_dispositions) {
    FileEnv e;
    uint32_t h;
    CHECK(e.open("\\Device\\CdRom0\\Media\\missing.bin", R, fa::OPEN, 0, h) == st::OBJECT_NAME_NOT_FOUND);
    CHECK(e.open("\\Device\\CdRom0\\NoDir\\x.bin", R, fa::OPEN, 0, h) == st::OBJECT_PATH_NOT_FOUND);
    CHECK(e.open("\\Device\\CdRom0\\Media\\Title.XPR", W, fa::OPEN, 0, h) == st::ACCESS_DENIED);    // DVD is read-only
    CHECK(e.open("\\Device\\CdRom0\\Media\\new.bin", W, fa::CREATE, 0, h) == st::ACCESS_DENIED);
    CHECK(e.open("\\Device\\CdRom0\\Media", R, fa::OPEN, fa::NON_DIRECTORY_FILE, h) == st::FILE_IS_A_DIRECTORY);
    CHECK(e.open("\\Device\\CdRom0\\Media\\readme.txt", R, fa::OPEN, fa::DIRECTORY_FILE, h) == st::NOT_A_DIRECTORY);
    CHECK(e.open("\\Device\\CdRom0\\Media", R, fa::OPEN, fa::DIRECTORY_FILE | fa::NON_DIRECTORY_FILE, h) == st::INVALID_PARAMETER);
    CHECK(e.open("\\Device\\CdRom0\\Media", R, 9, 0, h) == st::INVALID_PARAMETER);

    const std::string dir = "\\Device\\Harddisk0\\Partition1\\TDATA";
    CHECK(e.open(dir, R, fa::OPEN_IF, fa::DIRECTORY_FILE, h) == st::SUCCESS);
    CHECK(e.info() == fa::CREATED);
    e.k.NtClose(h);
    CHECK(e.open(dir, R, fa::OPEN_IF, fa::DIRECTORY_FILE, h) == st::SUCCESS);
    CHECK(e.info() == fa::OPENED);
    e.k.NtClose(h);
    const std::string f = dir + "\\save.dat";
    CHECK(e.open(f, W, fa::CREATE, 0, h) == st::SUCCESS);
    CHECK(e.info() == fa::CREATED);
    e.k.NtClose(h);
    CHECK(e.open(f, W, fa::CREATE, 0, h) == st::OBJECT_NAME_COLLISION);
    CHECK(e.open(f, W, fa::OPEN_IF, 0, h) == st::SUCCESS);
    CHECK(e.info() == fa::OPENED);
    e.k.NtClose(h);
    e.vfs.put_file("sd/saves/TDATA/save.dat", "old contents");
    CHECK(e.open(f, W, fa::OVERWRITE, 0, h) == st::SUCCESS);
    CHECK(e.info() == fa::OVERWRITTEN);
    e.k.NtClose(h);
    std::string got;
    CHECK(e.vfs.get_file("sd/saves/TDATA/save.dat", got) && got.empty());
    CHECK(e.open(f, W, fa::SUPERSEDE, 0, h) == st::SUCCESS);
    CHECK(e.info() == fa::SUPERSEDED);
    e.k.NtClose(h);
    CHECK(e.open(dir + "\\other.dat", W, fa::OVERWRITE_IF, 0, h) == st::SUCCESS);
    CHECK(e.info() == fa::CREATED);
    e.k.NtClose(h);
}

TEST(NtCreateFile_rejects_paths_outside_the_namespace) {
    FileEnv e;
    uint32_t h;
    CHECK(e.open("\\Device\\CdRom0\\..\\..\\etc\\passwd", R, fa::OPEN, 0, h) == st::OBJECT_NAME_INVALID);
    CHECK(e.open("\\Device\\Harddisk0\\Partition9\\x", R, fa::OPEN, 0, h) == st::OBJECT_PATH_NOT_FOUND);
    CHECK(e.open("\\Device\\Floppy0\\x", R, fa::OPEN, 0, h) == st::OBJECT_PATH_NOT_FOUND);
    CHECK(e.saw("outside the mapped Xbox namespace"));
    CHECK(e.open("\\Device\\CdRom0\\bad|name", R, fa::OPEN, 0, h) == st::OBJECT_NAME_INVALID);
    const uint32_t ph = e.buf(4);
    CHECK(e.k.NtCreateFile(ph, R, 0, 0, 0, 0, 0, fa::OPEN, 0) == st::INVALID_PARAMETER);  // no OBJECT_ATTRIBUTES
    CHECK(e.k.NtCreateFile(ph, R, e.oa(""), 0, 0, 0, 0, fa::OPEN, 0) == st::OBJECT_NAME_INVALID);
}

TEST(NtOpenFile_and_IoCreateFile) {
    FileEnv e;
    const uint32_t ph = e.buf(4), iosb = e.buf(8);
    CHECK(e.k.NtOpenFile(ph, R, e.oa("\\Device\\CdRom0\\default.xbe"), iosb, 1, fa::SYNCHRONOUS_IO_NONALERT) == st::SUCCESS);
    CHECK(e.k.mem.rd32(iosb) == st::SUCCESS);
    CHECK(e.k.mem.rd32(iosb + 4) == fa::OPENED);
    e.k.NtClose(e.k.mem.rd32(ph));
    CHECK(e.k.NtOpenFile(ph, R, e.oa("\\Device\\CdRom0\\nothing"), iosb, 1, 0) == st::OBJECT_NAME_NOT_FOUND);
    CHECK(e.k.IoCreateFile(ph, R, e.oa("\\Device\\CdRom0\\default.xbe"), iosb, 0, 0, 1, fa::OPEN, 0, 0) == st::SUCCESS);
    e.k.NtClose(e.k.mem.rd32(ph));
}

TEST(root_directory_relative_open) {
    FileEnv e;
    uint32_t dir, h;
    CHECK(e.open("\\Device\\CdRom0\\Media", R, fa::OPEN, fa::DIRECTORY_FILE, dir) == st::SUCCESS);
    CHECK(e.open("Stage2.DAT", R, fa::OPEN, 0, h, dir) == st::SUCCESS);
    CHECK(e.read_all(h, 16) == "two");
    e.k.NtClose(h);
    CHECK(e.open("\\absolute", R, fa::OPEN, 0, h, dir) == st::OBJECT_NAME_INVALID);
    CHECK(e.open("x", R, fa::OPEN, 0, h, 0x7770) == st::INVALID_HANDLE);
    e.k.NtClose(dir);
}

TEST(NtReadFile_positions_and_end_of_file) {
    FileEnv e;
    Kernel& k = e.k;
    uint32_t h;
    e.open("\\Device\\CdRom0\\Media\\Title.XPR", R, fa::OPEN, 0, h);
    const uint32_t b = e.buf(32), iosb = e.buf(8), off = e.buf(8);
    CHECK(k.NtReadFile(h, 0, 0, 0, iosb, b, 4, 0) == st::SUCCESS);  // current position
    CHECK(k.mem.rd32(iosb + 4) == 4 && k.mem.rd8(b) == '0');
    CHECK(k.NtReadFile(h, 0, 0, 0, iosb, b, 4, 0) == st::SUCCESS);
    CHECK(k.mem.rd8(b) == '4');
    k.mem.wr64(off, 14);
    CHECK(k.NtReadFile(h, 0, 0, 0, iosb, b, 10, off) == st::SUCCESS);  // short read at the tail
    CHECK(k.mem.rd32(iosb + 4) == 2 && k.mem.rd8(b) == 'E');
    CHECK(k.NtReadFile(h, 0, 0, 0, iosb, b, 10, 0) == st::END_OF_FILE);
    CHECK(k.mem.rd32(iosb) == st::END_OF_FILE && k.mem.rd32(iosb + 4) == 0);
    k.mem.wr64(off, 0xFFFFFFFFFFFFFFFEull);  // FILE_USE_FILE_POINTER_POSITION
    CHECK(k.NtReadFile(h, 0, 0, 0, iosb, b, 1, off) == st::END_OF_FILE);
    CHECK(k.NtReadFile(h, 0, 0, 0, iosb, 0x7FFF0000, 4, 0) == st::ACCESS_VIOLATION);  // bad buffer
    CHECK(k.NtReadFile(0x5550, 0, 0, 0, iosb, b, 4, 0) == st::INVALID_HANDLE);
    uint32_t ev;
    const uint32_t pev = e.buf(4);
    k.NtCreateEvent(pev, 0, 0, 0);
    ev = k.mem.rd32(pev);
    CHECK(k.NtReadFile(ev, 0, 0, 0, iosb, b, 4, 0) == st::OBJECT_TYPE_MISMATCH);
    // Completion event is signalled; APC routines are reported, request still completes.
    k.mem.wr64(off, 0);
    CHECK(k.NtReadFile(h, ev, 0x00011111, 0, iosb, b, 4, off) == st::SUCCESS);
    CHECK(k.mem.rd32(k.ob.from_handle(ev)->body + 4) == 1);
    CHECK(e.saw("APC completion routine"));
    uint32_t d;
    e.open("\\Device\\CdRom0\\Media", R, fa::OPEN, 0, d);
    CHECK(k.NtReadFile(d, 0, 0, 0, iosb, b, 4, 0) == st::INVALID_PARAMETER);
}

TEST(NtWriteFile_and_append) {
    FileEnv e;
    Kernel& k = e.k;
    uint32_t h;
    CHECK(e.open("\\Device\\Harddisk0\\Partition1\\UDATA\\4E470001\\..\\note.txt", W, fa::OPEN_IF, 0, h) ==
          st::OBJECT_PATH_NOT_FOUND);  // UDATA does not exist yet
    uint32_t d;
    e.open("\\Device\\Harddisk0\\Partition1\\UDATA", R, fa::OPEN_IF, fa::DIRECTORY_FILE, d);
    e.k.NtClose(d);
    CHECK(e.open("\\Device\\Harddisk0\\Partition1\\UDATA\\note.txt", W, fa::OPEN_IF, 0, h) == st::SUCCESS);
    const uint32_t iosb = e.buf(8), off = e.buf(8);
    CHECK(k.NtWriteFile(h, 0, 0, 0, iosb, e.cstr("hello"), 5, 0) == st::SUCCESS);
    CHECK(k.mem.rd32(iosb + 4) == 5);
    k.mem.wr64(off, 0xFFFFFFFFFFFFFFFFull);  // FILE_WRITE_TO_END_OF_FILE
    CHECK(k.NtWriteFile(h, 0, 0, 0, iosb, e.cstr(" world"), 6, off) == st::SUCCESS);
    k.mem.wr64(off, 0);
    CHECK(k.NtWriteFile(h, 0, 0, 0, iosb, e.cstr("J"), 1, off) == st::SUCCESS);
    std::string got;
    CHECK(e.vfs.get_file("sd/saves/UDATA/note.txt", got) && got == "Jello world");
    CHECK(k.io_stats().writes == 3 && k.io_stats().write_bytes == 12 && k.io_stats().be_writes == 3);  // RC13 counters
    CHECK(k.io_stats().open_writable >= 2);
    CHECK(k.NtFlushBuffersFile(h, iosb) == st::SUCCESS);
    k.NtClose(h);
    // Read-only handle cannot write.
    e.open("\\Device\\Harddisk0\\Partition1\\UDATA\\note.txt", R, fa::OPEN, 0, h);
    CHECK(k.NtWriteFile(h, 0, 0, 0, iosb, e.cstr("x"), 1, 0) == st::ACCESS_DENIED);
    k.NtClose(h);
    // Disk full.
    e.vfs.capacity = 64;
    e.open("\\Device\\Harddisk0\\Partition1\\UDATA\\big.bin", W, fa::CREATE, 0, h);
    CHECK(k.NtWriteFile(h, 0, 0, 0, iosb, e.buf(256), 256, 0) == st::DISK_FULL);
    k.NtClose(h);
}

// XAPI's CreateFile passes ObDosDevicesDirectory() = (HANDLE)-3 as the root with a name such as "d:\x"; the name
// then resolves under \?? (drive letters and their symbolic links). Names must be relative there.
TEST(dos_devices_directory_pseudo_handle) {
    FileEnv e;
    uint32_t h;
    CHECK(e.open("d:\\media\\STAGE2.dat", R, fa::OPEN, 0, h, kObDosDevicesDirectory) == st::SUCCESS);
    CHECK(e.read_all(h, 16) == "two");
    e.k.NtClose(h);
    e.k.IoCreateSymbolicLink(e.ansi("\\??\\T:"), e.ansi("\\Device\\Harddisk0\\Partition1\\TDATA\\4E470001"));
    e.open("\\Device\\Harddisk0\\Partition1\\TDATA", R, fa::OPEN_IF, fa::DIRECTORY_FILE, h);
    e.k.NtClose(h);
    e.open("\\??\\T:", R, fa::OPEN_IF, fa::DIRECTORY_FILE, h);
    e.k.NtClose(h);
    CHECK(e.open("t:\\new.bin", W, fa::CREATE, 0, h, kObDosDevicesDirectory) == st::SUCCESS);
    e.k.NtClose(h);
    std::string got;
    CHECK(e.vfs.get_file("sd/saves/TDATA/4E470001/new.bin", got));
    CHECK(e.open("t:\\missing.bin", R, fa::OPEN, 0, h, kObDosDevicesDirectory) == st::OBJECT_NAME_NOT_FOUND);
    CHECK(e.open("\\d:\\x", R, fa::OPEN, 0, h, kObDosDevicesDirectory) == st::OBJECT_NAME_INVALID);
    CHECK(e.open("x", R, fa::OPEN, 0, h, 0xFFFFFFFBu) == st::INVALID_HANDLE);  // other negative values: not handles
    // No escape from the drive map: a name that climbs out of a drive with "..", that is not a drive or link under
    // \?? , or that sits under \BaseNamedObjects never reaches a file.
    CHECK(e.open("d:\\..\\..\\..\\media\\STAGE2.dat", R, fa::OPEN, 0, h, kObDosDevicesDirectory) != st::SUCCESS);
    CHECK(e.open("x\\..\\d:\\media\\STAGE2.dat", R, fa::OPEN, 0, h, kObDosDevicesDirectory) != st::SUCCESS);
    CHECK(e.open("..\\Device\\CdRom0\\media\\STAGE2.dat", R, fa::OPEN, 0, h, kObDosDevicesDirectory) != st::SUCCESS);
    CHECK(e.open("..\\??\\d:\\media\\STAGE2.dat", R, fa::OPEN, 0, h, kObWin32NamedObjectsDirectory) != st::SUCCESS);
}

TEST(title_save_through_symbolic_link) {
    FileEnv e;
    Kernel& k = e.k;
    uint32_t h;
    k.IoCreateSymbolicLink(e.ansi("\\??\\T:"), e.ansi("\\Device\\Harddisk0\\Partition1\\TDATA\\4E470001"));
    e.open("\\Device\\Harddisk0\\Partition1\\TDATA", R, fa::OPEN_IF, fa::DIRECTORY_FILE, h);
    k.NtClose(h);
    e.open("\\??\\T:", R, fa::OPEN_IF, fa::DIRECTORY_FILE, h);
    k.NtClose(h);
    CHECK(e.open("\\??\\T:\\Profile.sav", W, fa::CREATE, 0, h) == st::SUCCESS);
    k.NtWriteFile(h, 0, 0, 0, e.buf(8), e.cstr("SAVE"), 4, 0);
    k.NtClose(h);
    std::string got;
    CHECK(e.vfs.get_file("sd/saves/TDATA/4E470001/Profile.sav", got) && got == "SAVE");
    CHECK(e.open("\\??\\t:\\PROFILE.SAV", R, fa::OPEN, 0, h) == st::SUCCESS);  // case-insensitive both ways
    CHECK(e.read_all(h, 8) == "SAVE");
    k.NtClose(h);
}

TEST(NtQueryInformationFile_classes) {
    FileEnv e;
    Kernel& k = e.k;
    uint32_t h;
    e.open("\\Device\\CdRom0\\Media\\Stage1.dat", R, fa::OPEN, 0, h);
    const uint32_t iosb = e.buf(8), info = e.buf(64);
    e.read_all(h, 100);
    CHECK(k.NtQueryInformationFile(h, iosb, info, 8, 14) == st::SUCCESS);  // FilePositionInformation
    CHECK(k.mem.rd64(info) == 100);
    CHECK(k.NtQueryInformationFile(h, iosb, info, 24, 5) == st::SUCCESS);  // FileStandardInformation
    CHECK(k.mem.rd64(info + 8) == 5000);
    CHECK(k.mem.rd64(info) == 0x4000);  // allocation rounded to 16 KB clusters
    CHECK(k.mem.rd32(info + 16) == 1);
    CHECK(k.mem.rd8(info + 21) == 0);
    CHECK(k.NtQueryInformationFile(h, iosb, info, 40, 4) == st::SUCCESS);  // FileBasicInformation
    CHECK(k.mem.rd32(info + 32) == fa::ATTRIBUTE_READONLY);                // DVD files are read-only
    CHECK(k.NtQueryInformationFile(h, iosb, info, 56, 34) == st::SUCCESS); // FileNetworkOpenInformation
    CHECK(k.mem.rd64(info + 0x28) == 5000);
    CHECK(k.mem.rd32(iosb + 4) == 56);
    CHECK(k.NtQueryInformationFile(h, iosb, info, 4, 14) == st::INFO_LENGTH_MISMATCH);
    CHECK(k.NtQueryInformationFile(h, iosb, info, 64, 9) == st::INVALID_INFO_CLASS);
    CHECK(e.saw("information class 9 is not supported"));
    k.NtClose(h);
    e.open("\\Device\\CdRom0\\Media", R, fa::OPEN, 0, h);
    CHECK(k.NtQueryInformationFile(h, iosb, info, 24, 5) == st::SUCCESS);
    CHECK(k.mem.rd8(info + 21) == 1);  // Directory
    k.NtClose(h);
}

TEST(NtSetInformationFile_position_size_delete_rename) {
    FileEnv e;
    Kernel& k = e.k;
    uint32_t h, d;
    e.open("\\Device\\Harddisk0\\Partition1\\TDATA", R, fa::OPEN_IF, fa::DIRECTORY_FILE, d);
    e.open("\\Device\\Harddisk0\\Partition1\\TDATA\\a.bin", W, fa::CREATE, 0, h);
    const uint32_t iosb = e.buf(8), info = e.buf(32);
    k.NtWriteFile(h, 0, 0, 0, iosb, e.cstr("abcdefgh"), 8, 0);
    k.mem.wr64(info, 2);
    CHECK(k.NtSetInformationFile(h, iosb, info, 8, 14) == st::SUCCESS);  // position
    CHECK(e.read_all(h, 3) == "abc");  // read_all reads from offset 0 explicitly
    k.mem.wr64(info, 2);
    k.NtSetInformationFile(h, iosb, info, 8, 14);
    const uint32_t b = e.buf(4);
    k.NtReadFile(h, 0, 0, 0, iosb, b, 1, 0);
    CHECK(k.mem.rd8(b) == 'c');
    k.mem.wr64(info, 4);
    CHECK(k.NtSetInformationFile(h, iosb, info, 8, 20) == st::SUCCESS);  // end of file
    std::string got;
    CHECK(e.vfs.get_file("sd/saves/TDATA/a.bin", got) && got == "abcd");
    CHECK(k.NtSetInformationFile(h, iosb, info, 8, 19) == st::SUCCESS);  // allocation: advisory
    CHECK(k.NtSetInformationFile(h, iosb, info, 40, 4) == st::SUCCESS);  // basic: accepted, not stored
    CHECK(k.NtSetInformationFile(h, iosb, info, 4, 14) == st::INFO_LENGTH_MISMATCH);
    CHECK(k.NtSetInformationFile(h, iosb, info, 8, 99) == st::INVALID_INFO_CLASS);

    // Rename (FILE_RENAME_INFORMATION: ReplaceIfExists, RootDirectory, FileName OBJECT_STRING inline).
    const uint32_t ren = e.buf(16), name = e.ansi("\\Device\\Harddisk0\\Partition1\\TDATA\\b.bin");
    k.mem.wr8(ren, 0);
    k.mem.wr32(ren + 4, 0);
    k.mem.write(ren + 8, k.mem.ptr(name, 8), 8);
    CHECK(k.NtSetInformationFile(h, iosb, ren, 16, 10) == st::SUCCESS);
    CHECK(!e.vfs.get_file("sd/saves/TDATA/a.bin", got));
    CHECK(e.vfs.get_file("sd/saves/TDATA/b.bin", got) && got == "abcd");
    k.NtWriteFile(h, 0, 0, 0, iosb, e.cstr("Z"), 1, 0);  // handle still usable after the rename
    CHECK(e.vfs.get_file("sd/saves/TDATA/b.bin", got) && got.back() == 'Z');
    e.vfs.put_file("sd/saves/TDATA/c.bin", "c");
    const uint32_t name2 = e.ansi("c.bin");
    k.mem.wr32(ren + 4, d);  // relative to the directory handle
    k.mem.write(ren + 8, k.mem.ptr(name2, 8), 8);
    CHECK(k.NtSetInformationFile(h, iosb, ren, 16, 10) == st::OBJECT_NAME_COLLISION);
    k.mem.wr8(ren, 1);
    CHECK(k.NtSetInformationFile(h, iosb, ren, 16, 10) == st::SUCCESS);
    CHECK(e.vfs.get_file("sd/saves/TDATA/c.bin", got) && got[0] == 'a');

    // Delete on close (FileDispositionInformation).
    k.mem.wr8(info, 1);
    CHECK(k.NtSetInformationFile(h, iosb, info, 1, 13) == st::SUCCESS);
    CHECK(k.NtQueryInformationFile(h, iosb, info, 24, 5) == st::SUCCESS);
    CHECK(k.mem.rd8(info + 20) == 1);  // DeletePending
    k.NtClose(h);
    CHECK(!e.vfs.get_file("sd/saves/TDATA/c.bin", got));
    k.NtClose(d);
    // DVD files cannot be deleted or truncated.
    e.open("\\Device\\CdRom0\\Media\\readme.txt", R, fa::OPEN, 0, h);
    CHECK(k.NtSetInformationFile(h, iosb, info, 1, 13) == st::CANNOT_DELETE);
    CHECK(k.NtSetInformationFile(h, iosb, info, 8, 20) == st::ACCESS_DENIED);
    k.NtClose(h);
}

TEST(NtCreateFile_delete_on_close_option) {
    FileEnv e;
    uint32_t h;
    e.open("\\Device\\Harddisk0\\Partition1\\TDATA", R, fa::OPEN_IF, fa::DIRECTORY_FILE, h);
    e.k.NtClose(h);
    CHECK(e.open("\\Device\\Harddisk0\\Partition1\\TDATA\\tmp", W, fa::CREATE, fa::DELETE_ON_CLOSE, h) == st::SUCCESS);
    std::string got;
    CHECK(e.vfs.get_file("sd/saves/TDATA/tmp", got));
    e.k.NtClose(h);
    CHECK(!e.vfs.get_file("sd/saves/TDATA/tmp", got));
    CHECK(e.open("\\Device\\CdRom0\\default.xbe", R, fa::OPEN, fa::DELETE_ON_CLOSE, h) == st::CANNOT_DELETE);
}

TEST(NtQueryDirectoryFile_masks_restart_and_buffers) {
    FileEnv e;
    Kernel& k = e.k;
    uint32_t d;
    e.open("\\Device\\CdRom0\\Media", R, fa::OPEN, fa::DIRECTORY_FILE, d);
    const uint32_t iosb = e.buf(8), info = e.buf(0x200);
    std::vector<std::string> names;
    for (;;) {
        const NTSTATUS s = k.NtQueryDirectoryFile(d, 0, 0, 0, iosb, info, 0x200, 1, 0, 0);
        if (s != st::SUCCESS) { CHECK(s == st::NO_MORE_FILES); break; }
        const uint32_t n = k.mem.rd32(info + 0x3C);
        std::string nm(n, '\0');
        k.mem.read(info + 0x40, &nm[0], n);
        names.push_back(nm);
        CHECK(k.mem.rd32(info) == 0);  // one entry per call
        CHECK(k.mem.rd32(iosb + 4) == 0x40 + n);
    }
    CHECK(names.size() == 5);
    CHECK(names[0] == "readme.txt");  // case-insensitive order
    CHECK(names[1] == "Stage1.dat");
    CHECK(names[3] == "Sub");
    CHECK(names[4] == "Title.XPR");

    // Restart with a mask.
    CHECK(k.NtQueryDirectoryFile(d, 0, 0, 0, iosb, info, 0x200, 1, e.ansi("STAGE?.DAT"), 1) == st::SUCCESS);
    CHECK(k.mem.rd64(info + 0x28) == 5000);
    CHECK(k.mem.rd32(info + 0x38) == fa::ATTRIBUTE_READONLY);
    CHECK(k.NtQueryDirectoryFile(d, 0, 0, 0, iosb, info, 0x200, 1, 0, 0) == st::SUCCESS);   // stage2.dat
    CHECK(k.NtQueryDirectoryFile(d, 0, 0, 0, iosb, info, 0x200, 1, 0, 0) == st::NO_MORE_FILES);
    CHECK(k.NtQueryDirectoryFile(d, 0, 0, 0, iosb, info, 0x200, 1, e.ansi("*.none"), 1) == st::NO_SUCH_FILE);
    CHECK(k.NtQueryDirectoryFile(d, 0, 0, 0, iosb, info, 0x200, 1, e.ansi("s*"), 1) == st::SUCCESS);
    CHECK(k.mem.rd32(info + 0x38) & fa::ATTRIBUTE_READONLY);
    // A buffer too small for the entry keeps it for the next call.
    CHECK(k.NtQueryDirectoryFile(d, 0, 0, 0, iosb, info, 0x40, 1, e.ansi("*.*"), 1) == st::BUFFER_OVERFLOW);
    CHECK(k.NtQueryDirectoryFile(d, 0, 0, 0, iosb, info, 0x200, 1, 0, 0) == st::SUCCESS);
    CHECK(k.mem.rd32(info + 0x3C) == 10);  // readme.txt
    CHECK(k.NtQueryDirectoryFile(d, 0, 0, 0, iosb, info, 0x200, 3, 0, 0) == st::INVALID_INFO_CLASS);
    uint32_t f;
    e.open("\\Device\\CdRom0\\default.xbe", R, fa::OPEN, 0, f);
    CHECK(k.NtQueryDirectoryFile(f, 0, 0, 0, iosb, info, 0x200, 1, 0, 0) == st::INVALID_PARAMETER);
}

TEST(NtQueryFullAttributesFile_by_name) {
    FileEnv e;
    const uint32_t info = e.buf(56);
    CHECK(e.k.NtQueryFullAttributesFile(e.oa("\\??\\D:\\media\\stage2.dat"), info) == st::SUCCESS);
    CHECK(e.k.mem.rd64(info + 0x28) == 3);
    CHECK(e.k.mem.rd32(info + 0x30) == fa::ATTRIBUTE_READONLY);
    CHECK(e.k.NtQueryFullAttributesFile(e.oa("\\??\\D:\\media"), info) == st::SUCCESS);
    CHECK(e.k.mem.rd32(info + 0x30) & fa::ATTRIBUTE_DIRECTORY);
    CHECK(e.k.NtQueryFullAttributesFile(e.oa("\\??\\D:\\nope"), info) == st::OBJECT_NAME_NOT_FOUND);
    CHECK(e.k.NtQueryFullAttributesFile(e.oa("\\??\\Q:\\x"), info) == st::OBJECT_PATH_NOT_FOUND);
}

TEST(NtQueryVolumeInformationFile_sizes) {
    FileEnv e;
    Kernel& k = e.k;
    uint32_t dvd, hdd;
    e.open("\\Device\\CdRom0", R, fa::OPEN, 0, dvd);
    e.open("\\Device\\Harddisk0\\Partition1\\TDATA", R, fa::OPEN_IF, fa::DIRECTORY_FILE, hdd);
    const uint32_t iosb = e.buf(8), info = e.buf(32);
    CHECK(k.NtQueryVolumeInformationFile(dvd, iosb, info, 24, 3) == st::SUCCESS);
    CHECK(k.mem.rd64(info + 8) == 0);        // nothing free on the disc
    CHECK(k.mem.rd32(info + 20) == 2048);
    CHECK(k.NtQueryVolumeInformationFile(hdd, iosb, info, 24, 3) == st::SUCCESS);
    CHECK(k.mem.rd32(info + 16) == 32 && k.mem.rd32(info + 20) == 512);
    CHECK(k.mem.rd64(info + 8) * 16384 <= e.vfs.capacity);
    CHECK(k.mem.rd64(info + 8) > 0);
    CHECK(k.NtQueryVolumeInformationFile(hdd, iosb, info, 32, 7) == st::SUCCESS);  // full size
    CHECK(k.NtQueryVolumeInformationFile(dvd, iosb, info, 8, 4) == st::SUCCESS);   // device
    CHECK(k.mem.rd32(info) == 2);
    CHECK(k.NtQueryVolumeInformationFile(dvd, iosb, info, 8, 3) == st::INFO_LENGTH_MISMATCH);
    CHECK(k.NtQueryVolumeInformationFile(dvd, iosb, info, 32, 1) == st::INVALID_INFO_CLASS);
}

TEST(NtDeleteFile_rules) {
    FileEnv e;
    uint32_t h;
    e.open("\\Device\\Harddisk0\\Partition1\\TDATA", R, fa::OPEN_IF, fa::DIRECTORY_FILE, h);
    e.k.NtClose(h);
    e.vfs.put_file("sd/saves/TDATA/x/y.bin", "y");
    CHECK(e.k.NtDeleteFile(e.oa("\\Device\\Harddisk0\\Partition1\\TDATA\\x")) == st::DIRECTORY_NOT_EMPTY);
    CHECK(e.k.NtDeleteFile(e.oa("\\Device\\Harddisk0\\Partition1\\TDATA\\x\\Y.BIN")) == st::SUCCESS);
    CHECK(e.k.NtDeleteFile(e.oa("\\Device\\Harddisk0\\Partition1\\TDATA\\x")) == st::SUCCESS);
    CHECK(e.k.NtDeleteFile(e.oa("\\Device\\Harddisk0\\Partition1\\TDATA\\x")) == st::OBJECT_NAME_NOT_FOUND);
    CHECK(e.k.NtDeleteFile(e.oa("\\Device\\CdRom0\\default.xbe")) == st::CANNOT_DELETE);
}

TEST(NtFlushBuffersFile_and_waits_on_files) {
    FileEnv e;
    uint32_t h;
    e.open("\\Device\\CdRom0\\default.xbe", R, fa::OPEN, 0, h);
    const uint32_t iosb = e.buf(8);
    CHECK(e.k.NtFlushBuffersFile(h, iosb) == st::SUCCESS);
    CHECK(e.k.NtFlushBuffersFile(0x4440, iosb) == st::INVALID_HANDLE);
    CHECK(e.k.NtWaitForSingleObject(h, 0, 0) == st::WAIT_0);  // synchronous I/O: file objects are signalled
    e.k.NtClose(h);
    CHECK(e.k.ob.handle_count() == 0);
    CHECK(e.vfs.open_count() == 0);
}

namespace {
// Names a directory listing returns, in order (one entry per call).
std::vector<std::string> list_names(FileEnv& e, uint32_t d) {
    const uint32_t iosb = e.buf(8), info = e.buf(0x200);
    std::vector<std::string> names;
    for (uint32_t restart = 1;; restart = 0) {
        if (e.k.NtQueryDirectoryFile(d, 0, 0, 0, iosb, info, 0x200, 1, 0, restart) != st::SUCCESS) break;
        const uint32_t n = e.k.mem.rd32(info + 0x3C);
        std::string nm(n, '\0');
        e.k.mem.read(info + 0x40, &nm[0], n);
        names.push_back(nm);
    }
    return names;
}
const std::string kSaveDir = "\\Device\\Harddisk0\\Partition1\\TDATA";
}  // namespace

// Overwriting an existing save keeps the old bytes on disk until the handle closes, then replaces them in one step:
// a run stopped mid-write (killed, power cut, time limit) leaves the old file, never a torn one.
TEST(overwrite_of_existing_save_is_crash_safe) {
    FileEnv e;
    Kernel& k = e.k;
    uint32_t d, h, r;
    e.open(kSaveDir, R, fa::OPEN_IF, fa::DIRECTORY_FILE, d);
    e.vfs.put_file("sd/saves/TDATA/sys.dat", "old-old-old");
    const uint32_t iosb = e.buf(8), info = e.buf(64);
    CHECK(e.open(kSaveDir + "\\sys.dat", W, fa::OVERWRITE_IF, 0, h) == st::SUCCESS);
    CHECK(e.info() == fa::OVERWRITTEN);
    CHECK(k.NtWriteFile(h, 0, 0, 0, iosb, e.cstr("NEW"), 3, 0) == st::SUCCESS);
    CHECK(k.NtQueryInformationFile(h, iosb, info, 24, 5) == st::SUCCESS);
    CHECK(k.mem.rd64(info + 8) == 3);  // the handle sees its own new contents
    CHECK(e.read_all(h, 16) == "NEW");
    std::string got;
    CHECK(e.vfs.get_file("sd/saves/TDATA/sys.dat", got) && got == "old-old-old");  // old bytes intact while open
    CHECK(e.vfs.get_file("sd/saves/TDATA/sys.dat.ngb-tmp", got) && got == "NEW");
    CHECK(list_names(e, d) == std::vector<std::string>{"sys.dat"});  // the shadow is never listed
    CHECK(e.open(kSaveDir + "\\sys.dat", R, fa::OPEN, 0, r) == st::SUCCESS);  // other handles: last committed bytes
    CHECK(e.read_all(r, 16) == "old-old-old");
    k.NtClose(r);
    k.NtClose(h);
    CHECK(e.vfs.get_file("sd/saves/TDATA/sys.dat", got) && got == "NEW");
    CHECK(!e.vfs.get_file("sd/saves/TDATA/sys.dat.ngb-tmp", got));
    CHECK(e.vfs.open_count() == 0);
    // SUPERSEDE and OVERWRITE take the same path; an empty rewrite commits an empty file.
    CHECK(e.open(kSaveDir + "\\sys.dat", W, fa::OVERWRITE, 0, h) == st::SUCCESS);
    k.NtClose(h);
    CHECK(e.vfs.get_file("sd/saves/TDATA/sys.dat", got) && got.empty());
    k.NtClose(d);
}

// A run killed mid-save leaves a stale shadow beside the intact old file: the next run reads the old file, never
// lists the shadow, and the next overwrite reuses (truncates) it.
TEST(stale_shadow_from_a_killed_run_is_ignored) {
    FileEnv e;
    Kernel& k = e.k;
    uint32_t d, h;
    e.open(kSaveDir, R, fa::OPEN_IF, fa::DIRECTORY_FILE, d);
    e.vfs.put_file("sd/saves/TDATA/sys.dat", "complete");
    e.vfs.put_file("sd/saves/TDATA/sys.dat.ngb-tmp", "tor");  // torn write of a killed run
    CHECK(list_names(e, d) == std::vector<std::string>{"sys.dat"});
    CHECK(e.open(kSaveDir + "\\sys.dat", R, fa::OPEN, 0, h) == st::SUCCESS);
    CHECK(e.read_all(h, 16) == "complete");
    k.NtClose(h);
    CHECK(e.open(kSaveDir + "\\sys.dat", W, fa::OVERWRITE_IF, 0, h) == st::SUCCESS);
    k.NtWriteFile(h, 0, 0, 0, e.buf(8), e.cstr("second"), 6, 0);
    k.NtClose(h);
    std::string got;
    CHECK(e.vfs.get_file("sd/saves/TDATA/sys.dat", got) && got == "second");
    CHECK(!e.vfs.get_file("sd/saves/TDATA/sys.dat.ngb-tmp", got));
    k.NtClose(d);
}

// A stop between "remove the old file" and "rename the shadow" (hosts that cannot rename over an existing name, like
// the in-memory VFS and some SD backends) leaves only the complete shadow: open and listing both finish the move.
TEST(interrupted_commit_is_finished_on_next_access) {
    FileEnv e;
    Kernel& k = e.k;
    uint32_t d, h;
    e.open(kSaveDir, R, fa::OPEN_IF, fa::DIRECTORY_FILE, d);
    e.vfs.put_file("sd/saves/TDATA/a.dat.ngb-tmp", "A");
    e.vfs.put_file("sd/saves/TDATA/b.dat.ngb-tmp", "B");
    CHECK(list_names(e, d) == (std::vector<std::string>{"a.dat", "b.dat"}));
    std::string got;
    CHECK(e.vfs.get_file("sd/saves/TDATA/a.dat", got) && got == "A");
    CHECK(!e.vfs.get_file("sd/saves/TDATA/a.dat.ngb-tmp", got));
    e.vfs.put_file("sd/saves/TDATA/c.dat.ngb-tmp", "C");
    CHECK(e.open(kSaveDir + "\\c.dat", R, fa::OPEN, 0, h) == st::SUCCESS);
    CHECK(e.read_all(h, 4) == "C");
    k.NtClose(h);
    CHECK(e.saw("finished an interrupted save"));
    k.NtClose(d);
}

// Delete-on-close and rename on a handle that is overwriting a save.
TEST(shadowed_handle_delete_and_rename) {
    FileEnv e;
    Kernel& k = e.k;
    uint32_t d, h;
    e.open(kSaveDir, R, fa::OPEN_IF, fa::DIRECTORY_FILE, d);
    e.vfs.put_file("sd/saves/TDATA/x.dat", "x-old");
    const uint32_t iosb = e.buf(8), info = e.buf(32);
    e.open(kSaveDir + "\\x.dat", W, fa::OVERWRITE_IF, 0, h);
    k.NtWriteFile(h, 0, 0, 0, iosb, e.cstr("x-new"), 5, 0);
    k.mem.wr8(info, 1);
    CHECK(k.NtSetInformationFile(h, iosb, info, 1, 13) == st::SUCCESS);  // FileDispositionInformation
    k.NtClose(h);
    std::string got;
    CHECK(!e.vfs.get_file("sd/saves/TDATA/x.dat", got));
    CHECK(!e.vfs.get_file("sd/saves/TDATA/x.dat.ngb-tmp", got));

    e.vfs.put_file("sd/saves/TDATA/y.dat", "y-old");
    e.open(kSaveDir + "\\y.dat", W, fa::OVERWRITE_IF, 0, h);
    k.NtWriteFile(h, 0, 0, 0, iosb, e.cstr("y-new"), 5, 0);
    const uint32_t ren = e.buf(16), name = e.ansi("z.dat");
    k.mem.wr8(ren, 0);
    k.mem.wr32(ren + 4, d);
    k.mem.write(ren + 8, k.mem.ptr(name, 8), 8);
    CHECK(k.NtSetInformationFile(h, iosb, ren, 16, 10) == st::SUCCESS);
    CHECK(e.vfs.get_file("sd/saves/TDATA/z.dat", got) && got == "y-new");  // the renamed file has the new bytes
    CHECK(!e.vfs.get_file("sd/saves/TDATA/y.dat", got));
    k.NtWriteFile(h, 0, 0, 0, iosb, e.cstr("!"), 1, 0);  // still writable after the rename
    k.NtClose(h);
    CHECK(e.vfs.get_file("sd/saves/TDATA/z.dat", got) && got == "y-new!");
    CHECK(e.vfs.open_count() == 0);
    k.NtClose(d);
}

// A torn shadow left by a killed run must not come back when the save is later deleted or renamed away.
TEST(stale_shadow_does_not_resurrect_deleted_save) {
    FileEnv e;
    Kernel& k = e.k;
    uint32_t d, h;
    e.open(kSaveDir, R, fa::OPEN_IF, fa::DIRECTORY_FILE, d);
    e.vfs.put_file("sd/saves/TDATA/g.dat", "good");
    e.vfs.put_file("sd/saves/TDATA/g.dat.ngb-tmp", "to");
    const uint32_t iosb = e.buf(8), info = e.buf(32);
    CHECK(e.open(kSaveDir + "\\g.dat", W, fa::OPEN, 0, h) == st::SUCCESS);
    k.mem.wr8(info, 1);
    CHECK(k.NtSetInformationFile(h, iosb, info, 1, 13) == st::SUCCESS);
    k.NtClose(h);
    std::string got;
    CHECK(!e.vfs.get_file("sd/saves/TDATA/g.dat", got));
    CHECK(list_names(e, d).empty());
    CHECK(!e.vfs.get_file("sd/saves/TDATA/g.dat", got));
    k.NtClose(d);
}

TEST(NtDeviceIoControlFile_partition_geometry_and_info) {
    // XAPI asks a fresh cache partition for its geometry before formatting it (first boot, empty config area).
    FileEnv e;
    auto& k = e.k;
    e.vfs.put_dir("sd/cache/Z");
    e.vfs.put_dir("sd/saves/UDATA");
    uint32_t h;
    CHECK(e.open("\\Device\\Harddisk0\\Partition5", R, fa::OPEN, 0, h) == st::SUCCESS);
    const uint32_t out = e.buf(64), iosb = e.buf(8);
    CHECK(k.NtDeviceIoControlFile(h, 0, 0, 0, iosb, 0x00070000, 0, 0, out, 24) == st::SUCCESS);  // GET_DRIVE_GEOMETRY
    CHECK(k.mem.rd64(out) == 0x2EE00000ull / 512 && k.mem.rd32(out + 8) == 12 && k.mem.rd32(out + 12) == 1 &&
          k.mem.rd32(out + 16) == 1 && k.mem.rd32(out + 20) == 512);
    CHECK(k.mem.rd32(iosb) == st::SUCCESS && k.mem.rd32(iosb + 4) == 24);
    CHECK(k.NtDeviceIoControlFile(h, 0, 0, 0, iosb, 0x00074004, 0, 0, out, 32) == st::SUCCESS);  // GET_PARTITION_INFO
    CHECK(k.mem.rd64(out) == 0x5DC80000ull && k.mem.rd64(out + 8) == 0x2EE00000ull && k.mem.rd32(out + 20) == 5);
    CHECK(k.mem.rd32(iosb + 4) == 32);
    CHECK(k.NtDeviceIoControlFile(h, 0, 0, 0, iosb, 0x00070000, 0, 0, out, 23) == st::BUFFER_TOO_SMALL);
    CHECK(k.NtDeviceIoControlFile(h, 0, 0, 0, iosb, 0x0004D004, 0, 0, out, 64) == st::INVALID_DEVICE_REQUEST);
    CHECK(k.NtFsControlFile(h, 0, 0, 0, iosb, 0x00090020, 0, 0, 0, 0) == st::SUCCESS);  // FSCTL_DISMOUNT_VOLUME
    CHECK(k.NtFsControlFile(h, 0, 0, 0, iosb, 0x00090018, 0, 0, 0, 0) == st::INVALID_DEVICE_REQUEST);
    k.NtClose(h);
    // A file below the partition is not a disk: no geometry, no dismount.
    CHECK(e.open("\\Device\\Harddisk0\\Partition1\\UDATA\\f.bin", W, fa::CREATE, 0, h) == st::SUCCESS);
    CHECK(k.NtDeviceIoControlFile(h, 0, 0, 0, iosb, 0x00070000, 0, 0, out, 24) == st::INVALID_DEVICE_REQUEST);
    CHECK(k.NtFsControlFile(h, 0, 0, 0, iosb, 0x00090020, 0, 0, 0, 0) == st::INVALID_DEVICE_REQUEST);
    k.NtClose(h);
    CHECK(k.NtDeviceIoControlFile(0x1234, 0, 0, 0, iosb, 0x00070000, 0, 0, out, 24) == st::INVALID_HANDLE);
    CHECK(k.NtDeviceIoControlFile(h, 0, 0, 0, iosb, 0x00070000, 0, 0, out, 24) == st::INVALID_HANDLE);  // closed
}

// RC13 NGB_IO_WR_CACHE: the cache-drive name cache must not change anything the guest sees. Two kernels, cache off and
// on, run the game's Z: pattern plus every kind of name change (create, overwrite through a shadow, delete, mkdir,
// rename, delete-on-close, a case variant, a missing name) and must produce the same transcript of statuses, IOSB
// information, file bytes and directory listings; the cached one makes fewer backend calls.
namespace {
struct WrEnv : FileEnv {
    static KernelConfig cfg(bool cache) {
        KernelConfig c = small_config();
        c.io_wr_cache = cache;
        c.io_fast_list = false;  // one switch at a time (both are on by default since RC14)
        return c;
    }
    std::string t;  // transcript
    void note(const std::string& what, NTSTATUS s) { t += what + " " + hex32(s) + " " + std::to_string(info()) + "\n"; }
    uint32_t op(const std::string& path, uint32_t access, uint32_t disp, uint32_t opts = 0) {
        uint32_t h = 0;
        note("open " + path + " d" + std::to_string(disp), open(path, access, disp, opts, h));
        return h;
    }
    void write(uint32_t h, const std::string& bytes) {
        const uint32_t b = cstr(bytes), wiosb = buf(8);
        t += "write " + hex32(k.NtWriteFile(h, 0, 0, 0, wiosb, b, static_cast<uint32_t>(bytes.size()), 0)) + "\n";
    }
    void read(const std::string& path) {
        const uint32_t h = op(path, R, fa::OPEN);
        if (h) t += "bytes " + read_all(h, 64) + "\n", k.NtClose(h);
    }
    void list(const std::string& dir) {
        const uint32_t d = op(dir, R, fa::OPEN, fa::DIRECTORY_FILE);
        if (!d) return;
        const uint32_t qiosb = buf(8), qinfo = buf(0x200);
        for (int restart = 1;; restart = 0) {
            const NTSTATUS s = k.NtQueryDirectoryFile(d, 0, 0, 0, qiosb, qinfo, 0x200, 1, 0, restart);
            if (s != st::SUCCESS) { t += "end " + hex32(s) + "\n"; break; }
            std::string nm(k.mem.rd32(qinfo + 0x3C), '\0');
            k.mem.read(qinfo + 0x40, &nm[0], static_cast<uint32_t>(nm.size()));
            t += "entry " + nm + " " + std::to_string(k.mem.rd32(qinfo + 0x28)) + "\n";  // name, end of file
        }
        k.NtClose(d);
    }
    explicit WrEnv(bool cache) : FileEnv(cfg(cache)) {}
    explicit WrEnv(const KernelConfig& c) : FileEnv(c) {}
};

void wr_script(WrEnv& e) {
    Kernel& k = e.k;
    uint32_t h = e.op("\\??\\Z:\\", R, fa::OPEN, fa::DIRECTORY_FILE);  // Z: root created on first use
    if (h) k.NtClose(h);
    e.read("\\??\\Z:\\a.afs");                                  // missing
    h = e.op("\\??\\Z:\\a.afs", W, fa::OVERWRITE_IF);           // the game's cache copy: create
    e.write(h, "AAAA");
    k.NtClose(h);
    for (int i = 0; i < 5; ++i) e.read(i % 2 ? "\\??\\Z:\\A.AFS" : "\\??\\z:\\a.afs");  // hot reopens, a case variant
    h = e.op("\\??\\Z:\\a.afs", W, fa::OVERWRITE_IF);           // overwrite: shadow file, moved over on close
    e.write(h, "new");
    e.read("\\??\\Z:\\a.afs");                                  // old bytes until the close
    e.list("\\??\\Z:\\");                                       // the shadow stays hidden
    k.NtClose(h);
    e.read("\\??\\Z:\\a.afs");
    h = e.op("\\??\\Z:\\b.afs", W, fa::CREATE);
    e.write(h, "bee");
    k.NtClose(h);
    e.op("\\??\\Z:\\B.afs", W, fa::CREATE);                     // collision through a case variant
    e.list("\\??\\Z:\\");
    e.t += "delete " + hex32(k.NtDeleteFile(e.oa("\\??\\Z:\\b.afs"))) + "\n";
    e.read("\\??\\Z:\\b.afs");                                  // gone
    h = e.op("\\??\\Z:\\Sub", R, fa::CREATE, fa::DIRECTORY_FILE);
    if (h) k.NtClose(h);
    h = e.op("\\??\\Z:\\sub\\x.bin", W, fa::OVERWRITE_IF);
    e.write(h, "xx");
    k.NtClose(h);
    e.read("\\??\\Z:\\SUB\\X.BIN");
    // Rename x.bin -> y.bin (FileRenameInformation: ReplaceIfExists, RootDirectory, FileName ANSI_STRING).
    h = e.op("\\??\\Z:\\sub\\x.bin", W | fa::DELETE, fa::OPEN);
    if (h) {
        const uint32_t ri = e.buf(16), riosb = e.buf(8), nm = e.cstr("\\??\\Z:\\sub\\y.bin");
        k.mem.wr8(ri, 0);
        k.mem.wr32(ri + 4, 0);
        k.mem.wr16(ri + 8, 16);
        k.mem.wr16(ri + 10, 17);
        k.mem.wr32(ri + 12, nm);
        e.t += "rename " + hex32(k.NtSetInformationFile(h, riosb, ri, 16, 10)) + "\n";
        k.NtClose(h);
    }
    e.read("\\??\\Z:\\sub\\x.bin");
    e.read("\\??\\Z:\\sub\\Y.bin");
    h = e.op("\\??\\Z:\\tmp.bin", W, fa::OVERWRITE_IF, fa::DELETE_ON_CLOSE);
    if (h) e.write(h, "t"), k.NtClose(h);
    e.read("\\??\\Z:\\tmp.bin");                                // deleted on close
    e.list("\\??\\Z:\\sub");
    e.list("\\??\\Z:\\");
    for (int i = 0; i < 10; ++i) e.read("\\??\\Z:\\a.afs");
    for (int i = 0; i < 3; ++i) e.list("\\??\\Z:\\");    // the game's z:\ checks: same answer each time
    h = e.op("\\??\\Z:\\a.afs", W, fa::OPEN);              // grow a.afs in place: the next listing must see it
    e.write(h, "longer than before");
    e.list("\\??\\Z:\\");                                   // while open, after the write
    k.NtClose(h);
    e.list("\\??\\Z:\\");
}
}  // namespace

TEST(wr_cache_is_invisible_to_the_guest_and_saves_backend_calls) {
    WrEnv off(false), on(true);
    wr_script(off);
    wr_script(on);
    CHECK(!off.t.empty() && off.t == on.t);
    if (off.t != on.t) std::printf("--- off\n%s--- on\n%s", off.t.c_str(), on.t.c_str());
    CHECK(off.t.find("bytes new") != std::string::npos && off.t.find("entry y.bin") != std::string::npos);
    const Kernel::IoStats a = off.k.io_stats(), b = on.k.io_stats();
    CHECK(a.wr_cache_hits == 0 && b.wr_cache_hits > 0);
    CHECK(a.wr_dir_hits == 0 && b.wr_dir_hits >= 2);  // the repeated z:\ listings
    CHECK(a.wr_stat_hits == 0 && b.wr_stat_hits > 0);  // repeated opens of a.afs and of absent names
    CHECK(off.t.find("entry a.afs 18") != std::string::npos);  // the grown size reached the listing
    CHECK(b.be_stats < a.be_stats && b.be_lists < a.be_lists);
    CHECK(b.be_opens == a.be_opens && b.be_reads == a.be_reads && b.be_writes == a.be_writes);
    CHECK(off.k.io_summary().find(" wr_cache=0 ") != std::string::npos && on.k.io_summary().find(" wr_cache=1 ") != std::string::npos);
}

// The cache stays off for the save drives (the front end may change them) and needs nothing from the backend to
// notice a change made through the kernel: a name created by one open is seen by the next.
TEST(wr_cache_leaves_save_drives_alone) {
    WrEnv e(true);
    uint32_t h = e.op("\\??\\T:\\s.dat", W, fa::OVERWRITE_IF);
    e.write(h, "s");
    e.k.NtClose(h);
    const uint64_t hits = e.k.io_stats().wr_cache_hits, misses = e.k.io_stats().wr_cache_misses;
    e.read("\\??\\T:\\s.dat");
    CHECK(e.k.io_stats().wr_cache_hits == hits && e.k.io_stats().wr_cache_misses == misses);
    CHECK(e.t.find("bytes s") != std::string::npos);
}

// The harness turns the cache on through the environment (the console through its config): both must reach it.
TEST(wr_cache_env_flag_turns_it_on) {
    ::setenv("NGB_IO_WR_CACHE", "1", 1);
    WrEnv e(false);
    ::unsetenv("NGB_IO_WR_CACHE");
    CHECK(e.k.io_summary().find(" wr_cache=1 ") != std::string::npos);
    uint32_t h = e.op("\\??\\Z:\\", R, fa::OPEN, fa::DIRECTORY_FILE);
    if (h) e.k.NtClose(h);
    h = e.op("\\??\\Z:\\", R, fa::OPEN, fa::DIRECTORY_FILE);
    if (h) e.k.NtClose(h);
    CHECK(e.k.io_stats().wr_cache_hits > 0);
}

// RC13 NGB_IO_FAST_LIST: name resolution by names only changes nothing the guest sees (the WrEnv script, both
// caches off, plus game-tree opens) and lists without the per-entry data.
TEST(fast_list_is_invisible_to_the_guest) {
    KernelConfig cf = WrEnv::cfg(false);
    cf.io_fast_list = true;
    WrEnv off(false), on(cf);
    for (WrEnv* e : {&off, &on}) {
        wr_script(*e);
        e->read("\\Device\\CdRom0\\media\\STAGE1.DAT");
        e->read("\\Device\\CdRom0\\Media\\nothing.dat");
        e->list("\\Device\\CdRom0\\Media");
    }
    CHECK(!off.t.empty() && off.t == on.t);
    CHECK(off.t.find("bytes xxxx") != std::string::npos);  // the case-variant game file was found and read
    CHECK(off.k.io_stats().be_name_lists == 0 && on.k.io_stats().be_name_lists > 0);
    CHECK(on.k.io_stats().be_list_entries < off.k.io_stats().be_list_entries);
    CHECK(on.k.io_summary().find(" fast_list=1 ") != std::string::npos);
}

// RC14 defaults: the cache-drive cache and name-only listings on, the zpack keep cache at 32, the open-sequence
// prefetch off; NGB_IO_*=0 turns each off; one boot line names every switch's state and source.
TEST(load_cache_defaults_and_their_boot_line) {
    const KernelConfig d;
    CHECK(d.io_wr_cache && d.io_fast_list && d.io_hdr_keep == 32 && !d.io_open_prefetch);
    auto line = [](Kernel& k) {
        for (const auto& m : k.diag.recent())
            if (m.msg.find("IO_CACHES ") != std::string::npos) return m.msg;
        return std::string();
    };
    {
        FileEnv e;
        CHECK(e.k.io_summary().find(" wr_cache=1 ") != std::string::npos && e.k.io_summary().find(" fast_list=1 ") != std::string::npos);
    }
    ::setenv("NGB_IO_WR_CACHE", "0", 1);
    ::setenv("NGB_IO_FAST_LIST", "0", 1);
    ::setenv("NGB_IO_HDR_KEEP", "0", 1);
    FileEnv off;
    ::unsetenv("NGB_IO_WR_CACHE");
    ::unsetenv("NGB_IO_FAST_LIST");
    ::unsetenv("NGB_IO_HDR_KEEP");
    CHECK(off.k.io_summary().find(" wr_cache=0 ") != std::string::npos && off.k.io_summary().find(" fast_list=0 ") != std::string::npos);
    const std::string l = line(off.k);
    CHECK(l.find("wr_cache=0(env)") != std::string::npos && l.find("fast_list=0(env)") != std::string::npos &&
          l.find("hdr_keep=0(env)") != std::string::npos && l.find("open_prefetch=0(config)") != std::string::npos);
}

// RC15 NGB_IO_OPEN_HINT: the hinted open changes nothing the guest sees (the WrEnv transcript, cache on), passes the
// stat on for existing files, and is not used when a name changed between create_file's stat and its open.
namespace {
// A backend that counts hinted opens and, when armed, makes a name change through the kernel's own stack (so the
// backend counter's generation moves) right after the stat of `race_path`: a create between the stat and the open.
struct RaceVfs final : IVfs {
    MemVfs mem;
    IVfs* top = nullptr;  // the kernel's I/O stack (no zpack, no locking in these tests: the counter itself)
    std::string race_path, race_create;
    int race_skip = 0;  // stats of race_path to let through first (the interrupted-save check stats it before create_file)
    uint64_t hinted = 0;
    VfsError stat(const std::string& p, VfsStat& o) override {
        const VfsError e = mem.stat(p, o);
        if (top && p == race_path && race_skip-- <= 0) {
            race_path.clear();
            Fd fd = 0;
            if (top->open(race_create, true, true, false, fd) == VfsError::Ok) top->close(fd);
        }
        return e;
    }
    VfsError open(const std::string& p, bool w, bool c, bool t, Fd& fd) override { return mem.open(p, w, c, t, fd); }
    VfsError open_known(const std::string& p, bool w, bool c, bool t, const VfsStat& k, Fd& fd) override {
        ++hinted;
        return mem.open_known(p, w, c, t, k, fd);
    }
    VfsError close(Fd fd) override { return mem.close(fd); }
    VfsError read(Fd fd, uint64_t off, void* d, uint32_t n, uint32_t& got) override { return mem.read(fd, off, d, n, got); }
    VfsError write(Fd fd, uint64_t off, const void* s, uint32_t n, uint32_t& put) override { return mem.write(fd, off, s, n, put); }
    VfsError size(Fd fd, uint64_t& o) override { return mem.size(fd, o); }
    VfsError truncate(Fd fd, uint64_t n) override { return mem.truncate(fd, n); }
    VfsError flush(Fd fd) override { return mem.flush(fd); }
    VfsError mkdir(const std::string& p) override { return mem.mkdir(p); }
    VfsError remove(const std::string& p) override { return mem.remove(p); }
    VfsError rename(const std::string& a, const std::string& b) override { return mem.rename(a, b); }
    VfsError list_dir(const std::string& p, std::vector<VfsEntry>& o) override { return mem.list_dir(p, o); }
    uint64_t free_bytes(const std::string& p) override { return mem.free_bytes(p); }
    uint64_t total_bytes(const std::string& p) override { return mem.total_bytes(p); }
};
}  // namespace

TEST(open_hint_is_invisible_to_the_guest) {
    KernelConfig on_cfg = WrEnv::cfg(true);
    on_cfg.io_open_hint = true;
    WrEnv off(true), on(on_cfg);
    wr_script(off);
    wr_script(on);
    CHECK(!off.t.empty() && off.t == on.t);
    CHECK(off.k.io_stats().be_hinted_opens == 0 && on.k.io_stats().be_hinted_opens > 0);
    CHECK(on.k.io_stats().be_opens == off.k.io_stats().be_opens);
    CHECK(on.k.io_summary().find(" open_hint=1 ") != std::string::npos);
}

TEST(open_hint_skipped_when_a_name_changes_between_stat_and_open) {
    RaceVfs vfs;
    SchedStub sched;
    KernelConfig c = small_config();
    c.io_open_hint = true;
    c.io_wr_cache = false;  // every stat reaches the backend
    Kernel k(c, vfs, sched);
    k.diag.sink = [](Sev, const std::string&) {};
    vfs.mem.put_file("sd/cache/Z/a.afs", "AAAA");
    vfs.mem.put_file("sd/cache/Z/b.afs", "BBBB");
    const uint32_t scratch = k.mm.alloc_pages(0x10000, MemKind::System, prot::READWRITE, "t");
    auto open = [&](const std::string& path) {
        const uint32_t ph = scratch, iosb = scratch + 8, str = scratch + 0x100, oa = scratch + 0x40;
        k.mem.write(str + 0x10, path.data(), static_cast<uint32_t>(path.size()));
        k.mem.wr16(str, static_cast<uint16_t>(path.size()));
        k.mem.wr16(str + 2, static_cast<uint16_t>(path.size()));
        k.mem.wr32(str + 4, str + 0x10);
        k.mem.wr32(oa, 0);
        k.mem.wr32(oa + 4, str);
        k.mem.wr32(oa + 8, 0);
        const NTSTATUS s = k.NtCreateFile(ph, fa::GENERIC_READ | fa::SYNCHRONIZE, oa, iosb, 0, 0, 0, fa::OPEN, 0);
        if (nt_success(s)) k.NtClose(k.mem.rd32(ph));
        return s;
    };
    CHECK(open("\\??\\Z:\\a.afs") == st::SUCCESS);
    CHECK(vfs.hinted == 1);                       // plain case: the stat is passed on
    vfs.top = &k.vfs;
    vfs.race_path = "sd/cache/Z/b.afs";
    vfs.race_create = "sd/cache/Z/c.afs";        // a create between b.afs's stat and its open
    vfs.race_skip = 1;                            // after recover_shadow's stat, on create_file's
    CHECK(open("\\??\\Z:\\b.afs") == st::SUCCESS);
    CHECK(vfs.hinted == 1);                       // generation moved: the open re-checks as before
    std::string got;
    CHECK(vfs.mem.get_file("sd/cache/Z/c.afs", got));
}
