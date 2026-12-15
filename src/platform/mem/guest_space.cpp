// SPDX-License-Identifier: GPL-3.0-or-later
#include "guest_space.hpp"

#if (defined(__APPLE__) || defined(__linux__)) && !defined(__SWITCH__)
#define NGB_GUEST_SPACE_POSIX 1
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cstdio>
#endif

namespace ngb::mem {

#if NGB_GUEST_SPACE_POSIX
namespace {
uint32_t round_up(uint32_t v, uint64_t page) {
    return static_cast<uint32_t>((uint64_t(v) + page - 1) & ~(page - 1));
}

// An anonymous shared-memory object: shm_open with a unique name, unlinked at once (portable across macOS and Linux,
// unlike memfd_create).
int anon_shm(uint64_t size) {
    char name[64];
    static unsigned seq = 0;
    std::snprintf(name, sizeof name, "/ngb-guest-%d-%u", static_cast<int>(getpid()), seq++);
    const int fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd < 0) return -1;
    shm_unlink(name);
    if (ftruncate(fd, static_cast<off_t>(size)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}
}  // namespace

bool GuestSpace::supported() { return sizeof(void*) == 8; }

bool GuestSpace::reserve(uint32_t window, uint32_t ram) {
    release();
    const uint64_t page = static_cast<uint64_t>(sysconf(_SC_PAGESIZE));
    window = round_up(window, page);
    ram = round_up(ram, page);
    if (!window || ram > window || window > kAlias) {
        err_ = "bad window/ram sizes";
        return false;
    }
    void* r = mmap(nullptr, kSpan, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if (r == MAP_FAILED) {
        err_ = "could not reserve 4 GiB of address space";
        return false;
    }
    base_ = static_cast<uint8_t*>(r);
    fd_ = anon_shm(window);
    if (fd_ < 0) {
        err_ = "shm_open/ftruncate failed";
        release();
        return false;
    }
    // The first 64 KiB of the VA window stay unmapped (the NULL guard, kshim kNullGuard): a NULL-based access faults
    // as on the console, while the same physical pages stay reachable through the alias (titles use low physical
    // memory through 0x8000xxxx).
    if (window <= kNullGuard ||
        mmap(base_ + kNullGuard, window - kNullGuard, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd_, kNullGuard) ==
            MAP_FAILED ||
        (ram && mmap(base_ + kAlias, ram, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd_, 0) == MAP_FAILED)) {
        err_ = "mapping the RAM window or its alias failed";
        release();
        return false;
    }
    if (mmap(base_ + kKernelImage, kKernelImageSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1,
             0) == MAP_FAILED) {
        err_ = "mapping the kernel image range failed";
        release();
        return false;
    }
    window_ = window;
    ram_ = ram;
    return true;
}

void GuestSpace::release() {
    if (base_) munmap(base_, kSpan);
    if (fd_ >= 0) close(fd_);
    base_ = nullptr;
    fd_ = -1;
    window_ = ram_ = 0;
}
#else
bool GuestSpace::supported() { return false; }
bool GuestSpace::reserve(uint32_t, uint32_t) {
    err_ = "no reserved guest space on this platform yet";
    return false;
}
void GuestSpace::release() {}
#endif

GuestSpace::~GuestSpace() { release(); }

}  // namespace ngb::mem
