// SPDX-License-Identifier: GPL-3.0-or-later
#include "ob.hpp"

namespace ngb::kshim {

const char* to_string(ObType t) {
    switch (t) {
        case ObType::Event: return "Event";
        case ObType::Semaphore: return "Semaphore";
        case ObType::Mutant: return "Mutant";
        case ObType::Timer: return "Timer";
        case ObType::File: return "File";
        case ObType::Directory: return "Directory";
        case ObType::SymbolicLink: return "SymbolicLink";
        case ObType::Thread: return "Thread";
        case ObType::Device: return "Device";
        case ObType::IoCompletion: return "IoCompletion";
    }
    return "?";
}

uint32_t body_size(ObType t) {
    switch (t) {
        case ObType::Event: return 0x10;      // KEVENT
        case ObType::Semaphore: return 0x14;  // KSEMAPHORE
        case ObType::Mutant: return 0x20;     // KMUTANT (header, list entry, owner, abandoned)
        case ObType::Timer: return 0x28;      // KTIMER
        case ObType::Thread: return 0x100;    // opaque; header at 0 is signalled at exit
        default: return 0x40;                 // opaque
    }
}

std::string ObjectManager::fold(const std::string& s) {
    std::string r = s;
    for (char& c : r)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return r;
}

NTSTATUS ObjectManager::create(ObType type, const std::string& name, uint32_t& body, bool permanent) {
    if (!name.empty()) {
        auto it = names_.find(fold(name));
        if (it != names_.end()) {
            body = it->second;
            return st::OBJECT_NAME_COLLISION;
        }
    }
    const uint32_t b = pool_.alloc(body_size(type), 0x6A624F4B);  // tag "KObj"
    if (!b) return st::INSUFFICIENT_RESOURCES;
    Object o;
    o.type = type;
    o.body = b;
    o.pointers = 1;
    o.name = name;
    o.permanent = permanent;
    objects_[b] = std::move(o);
    if (!name.empty()) names_[fold(name)] = b;
    body = b;
    return st::SUCCESS;
}

NTSTATUS ObjectManager::insert_handle(uint32_t body, uint32_t& handle) {
    Object* o = get(body);
    if (!o) return st::INVALID_PARAMETER;
    size_t slot = 0;
    while (slot < handles_.size() && handles_[slot]) ++slot;
    if (slot >= max_handles) {
        diag_.error("handle table full (" + std::to_string(max_handles) + " handles): leaked handles? " +
                    std::to_string(handle_count()) + " open");
        return st::INSUFFICIENT_RESOURCES;
    }
    if (slot == handles_.size()) handles_.push_back(0);
    handles_[slot] = body;
    ++o->handles;
    ++o->pointers;
    handle = static_cast<uint32_t>((slot + 1) * 4);
    return st::SUCCESS;
}

Object* ObjectManager::get(uint32_t body) {
    auto it = objects_.find(body);
    return it == objects_.end() ? nullptr : &it->second;
}

Object* ObjectManager::from_handle(uint32_t h) {
    if (h == 0 || (h & 3)) return nullptr;
    const size_t slot = h / 4 - 1;
    if (slot >= handles_.size() || !handles_[slot]) return nullptr;
    return get(handles_[slot]);
}

NTSTATUS ObjectManager::close(uint32_t h) {
    Object* o = from_handle(h);
    if (!o) return st::INVALID_HANDLE;
    handles_[h / 4 - 1] = 0;
    --o->handles;
    dereference(o->body);
    return st::SUCCESS;
}

NTSTATUS ObjectManager::duplicate(uint32_t src, uint32_t& dst, uint32_t options) {
    Object* o = from_handle(src);
    if (!o) return st::INVALID_HANDLE;
    const uint32_t body = o->body;
    const NTSTATUS s = insert_handle(body, dst);
    if (!nt_success(s)) return s;
    if (options & 1) close(src);  // DUPLICATE_CLOSE_SOURCE
    return st::SUCCESS;
}

NTSTATUS ObjectManager::by_handle(uint32_t h, uint32_t type, uint32_t& body, bool add_ref) {
    Object* o = from_handle(h);
    if (!o) return st::INVALID_HANDLE;
    if (type != kAnyType && static_cast<uint32_t>(o->type) != type) return st::OBJECT_TYPE_MISMATCH;
    body = o->body;
    if (add_ref) ++o->pointers;
    return st::SUCCESS;
}

NTSTATUS ObjectManager::by_name(const std::string& name, uint32_t type, uint32_t& body, bool add_ref) {
    auto it = names_.find(fold(name));
    if (it == names_.end()) return st::OBJECT_NAME_NOT_FOUND;
    Object* o = get(it->second);
    if (type != kAnyType && static_cast<uint32_t>(o->type) != type) return st::OBJECT_TYPE_MISMATCH;
    body = o->body;
    if (add_ref) ++o->pointers;
    return st::SUCCESS;
}

void ObjectManager::reference(uint32_t body) {
    if (Object* o = get(body)) ++o->pointers;
    else diag_.error("ObfReferenceObject: " + hex32(body) + " is not a live object");
}

bool ObjectManager::dereference(uint32_t body) {
    Object* o = get(body);
    if (!o || o->pointers == 0) {
        diag_.error("ObfDereferenceObject: " + hex32(body) + " is not a live object (reference count underflow)");
        return false;
    }
    if (--o->pointers == 0 && !o->permanent) destroy(body);
    return true;
}

void ObjectManager::make_temporary(uint32_t body) {
    Object* o = get(body);
    if (!o) return;
    o->permanent = false;
    if (o->pointers == 0) destroy(body);
}

void ObjectManager::destroy(uint32_t body) {
    auto it = objects_.find(body);
    if (it == objects_.end()) return;
    Object o = std::move(it->second);
    objects_.erase(it);
    if (!o.name.empty()) {
        auto n = names_.find(fold(o.name));
        if (n != names_.end() && n->second == body) names_.erase(n);
    }
    if (o.on_delete) o.on_delete(o);
    pool_.free(body);
}

NTSTATUS ObjectManager::create_symlink(const std::string& link, const std::string& target) {
    if (link.empty() || link[0] != '\\' || target.empty()) return st::OBJECT_NAME_INVALID;
    uint32_t body;
    const NTSTATUS s = create(ObType::SymbolicLink, link, body, true);
    if (!nt_success(s)) return s;
    Object* o = get(body);
    o->link_target = target;
    o->pointers = 0;  // permanent: lives without references until deleted
    return st::SUCCESS;
}

NTSTATUS ObjectManager::delete_symlink(const std::string& link) {
    auto it = names_.find(fold(link));
    if (it == names_.end()) return st::OBJECT_NAME_NOT_FOUND;
    Object* o = get(it->second);
    if (o->type != ObType::SymbolicLink) return st::OBJECT_TYPE_MISMATCH;
    make_temporary(o->body);
    return st::SUCCESS;
}

std::string ObjectManager::resolve_links(const std::string& path) const {
    std::string p = path;
    for (int round = 0; round < 8; ++round) {
        const std::string fp = fold(p);
        size_t best = 0;
        const Object* hit = nullptr;
        for (const auto& kv : names_) {
            const std::string& k = kv.first;
            if (k.size() <= best || fp.compare(0, k.size(), k) != 0) continue;
            if (fp.size() != k.size() && fp[k.size()] != '\\') continue;
            auto oi = objects_.find(kv.second);
            if (oi == objects_.end() || oi->second.type != ObType::SymbolicLink) continue;
            best = k.size();
            hit = &oi->second;
        }
        if (!hit) return p;
        p = hit->link_target + p.substr(best);
    }
    diag_.error("symbolic link loop resolving '" + path + "'");
    return p;
}

size_t ObjectManager::count(ObType t) const {
    size_t n = 0;
    for (const auto& kv : objects_) n += kv.second.type == t;
    return n;
}

size_t ObjectManager::handle_count() const {
    size_t n = 0;
    for (uint32_t b : handles_) n += b != 0;
    return n;
}

size_t ObjectManager::report_leaks(Sev sev) const {
    size_t n = 0;
    for (size_t i = 0; i < handles_.size(); ++i) {
        if (!handles_[i]) continue;
        auto it = objects_.find(handles_[i]);
        diag_.report(sev, "leak: open handle " + hex32(static_cast<uint32_t>((i + 1) * 4)) + " -> " +
                              (it == objects_.end() ? "?" : to_string(it->second.type)) +
                              (it != objects_.end() && !it->second.name.empty() ? " '" + it->second.name + "'" : ""));
        ++n;
    }
    return n;
}

}  // namespace ngb::kshim
