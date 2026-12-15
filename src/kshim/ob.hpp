// SPDX-License-Identifier: GPL-3.0-or-later
// Object manager: kernel objects with a body in guest memory (pool), NT-style reference counting (each handle holds
// one pointer reference), a handle table, a case-insensitive name space and symbolic links (\??\D: and friends).
// Object pointers handed to guest code (ObReferenceObjectByHandle, KeGetCurrentThread...) are body VAs, so a
// KEVENT inside an event object is a real guest structure the scheduler can wait on.
#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "diag.hpp"
#include "guest_mem.hpp"
#include "pool.hpp"
#include "status.hpp"

namespace ngb::kshim {

enum class ObType : uint8_t { Event, Semaphore, Mutant, Timer, File, Directory, SymbolicLink, Thread, Device, IoCompletion };
const char* to_string(ObType);
// Guest body sizes: dispatcher objects use the NT KEVENT/KSEMAPHORE/KMUTANT/KTIMER sizes; the others are opaque
// zeroed blocks (FILE_OBJECT/ETHREAD layouts are not reproduced; guest code is not expected to read them).
uint32_t body_size(ObType);

struct Object {
    ObType type{};
    uint32_t body = 0;           // guest VA of the body
    uint32_t pointers = 0;       // pointer count (handles included)
    uint32_t handles = 0;
    std::string name;            // full name as created ("" = unnamed)
    bool permanent = false;
    std::string link_target;     // SymbolicLink
    uint32_t thread_id = 0;      // Thread
    std::shared_ptr<void> ext;   // per-type host state (open file, ...)
    std::function<void(Object&)> on_delete;
};

class ObjectManager {
public:
    ObjectManager(Pool& pool, Diag& diag) : pool_(pool), diag_(diag) {}

    static constexpr uint32_t kAnyType = 0xFF;
    uint32_t max_handles = 4096;  // overflow -> STATUS_INSUFFICIENT_RESOURCES and a loud error

    // Creates an object (pointer count 1, owned by the caller). A non-empty name must be unique
    // (STATUS_OBJECT_NAME_COLLISION, returning the existing body in `body`).
    NTSTATUS create(ObType type, const std::string& name, uint32_t& body, bool permanent = false);
    NTSTATUS insert_handle(uint32_t body, uint32_t& handle);  // +1 handle, +1 pointer
    NTSTATUS close(uint32_t handle);                          // NtClose
    NTSTATUS duplicate(uint32_t src, uint32_t& dst, uint32_t options);  // NtDuplicateObject (DUPLICATE_CLOSE_SOURCE=1)
    // Handle/name -> body. `type` kAnyType or an ObType value. add_ref takes a pointer reference.
    NTSTATUS by_handle(uint32_t handle, uint32_t type, uint32_t& body, bool add_ref);
    NTSTATUS by_name(const std::string& name, uint32_t type, uint32_t& body, bool add_ref);
    void reference(uint32_t body);
    bool dereference(uint32_t body);  // false + loud error if body is not a live object
    void make_temporary(uint32_t body);

    Object* get(uint32_t body);
    Object* from_handle(uint32_t handle);

    // Symbolic links (permanent until deleted, as IoCreateSymbolicLink makes them).
    NTSTATUS create_symlink(const std::string& link, const std::string& target);
    NTSTATUS delete_symlink(const std::string& link);
    // Rewrites the longest symbolic-link prefix (component boundary, case-insensitive) until none applies (max 8).
    std::string resolve_links(const std::string& path) const;

    size_t object_count() const { return objects_.size(); }
    size_t count(ObType t) const;
    size_t handle_count() const;
    size_t report_leaks(Sev sev = Sev::Warn) const;  // open handles

    static std::string fold(const std::string& s);   // ASCII lower-case key

private:
    void destroy(uint32_t body);
    Pool& pool_;
    Diag& diag_;
    std::map<uint32_t, Object> objects_;     // by body
    std::map<std::string, uint32_t> names_;  // folded name -> body
    std::vector<uint32_t> handles_;          // slot -> body (0 = free); handle = (slot + 1) * 4
};

}  // namespace ngb::kshim
