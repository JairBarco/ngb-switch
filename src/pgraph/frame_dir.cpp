// SPDX-License-Identifier: GPL-3.0-or-later
#include "frame_dir.hpp"

#include <climits>
#include <cstdlib>
#include <sys/stat.h>

namespace ngb::pgraph {

bool inside_git_checkout(const std::string& dir) {
    std::string p = dir;
    while (!p.empty()) {
        struct stat st;
        if (stat((p + "/.git").c_str(), &st) == 0) return true;
        const std::size_t s = p.find_last_of('/');
        if (s == std::string::npos || p == "/") break;
        p = s == 0 ? std::string("/") : p.substr(0, s);
        if (p == "/") return stat("/.git", &st) == 0;
    }
    return false;
}

namespace {
bool mkdirs(const std::string& d) {
    for (std::size_t i = 1; i <= d.size(); ++i)
        if (i == d.size() || d[i] == '/') {
            const std::string p = d.substr(0, i);
            struct stat st;
            if (stat(p.c_str(), &st) != 0 && mkdir(p.c_str(), 0755) != 0) return false;
        }
    return true;
}
bool has_dot_component(const std::string& d) {
    std::size_t i = 0;
    while (i < d.size()) {
        const std::size_t j = d.find('/', i);
        const std::string c = d.substr(i, j == std::string::npos ? std::string::npos : j - i);
        if (c == "." || c == "..") return true;
        if (j == std::string::npos) break;
        i = j + 1;
    }
    return false;
}
bool under(const std::string& path, const std::string& root) {
    return path == root || (path.size() > root.size() && path.compare(0, root.size(), root) == 0 && path[root.size()] == '/');
}
std::string real(const std::string& p) {
    char buf[PATH_MAX];
    return realpath(p.c_str(), buf) ? std::string(buf) : std::string();
}
}  // namespace

bool prepare_frame_dir(const std::string& dir, const std::string& home, std::string* err) {
    if (home.empty() || home[0] != '/') {
        *err = "HOME is not set to an absolute path";
        return false;
    }
    const std::string root = home + (home.back() == '/' ? "" : "/") + "ngb-local";
    if (dir.empty() || dir[0] != '/' || has_dot_component(dir)) {
        *err = "frame directory must be an absolute path without . or .. components";
        return false;
    }
    if (!under(dir, root)) {
        *err = "frame directory must be under " + root + " (frames stay local)";
        return false;
    }
    if (inside_git_checkout(dir)) {
        *err = "refusing a frame directory inside a git checkout (frames stay under ~/ngb-local)";
        return false;
    }
    if (!mkdirs(root)) {
        *err = "cannot create " + root;
        return false;
    }
    const std::string rroot = real(root);
    // Nearest existing ancestor first, so nothing is created through a symlink that leads out of ngb-local.
    std::string anc = dir;
    struct stat st;
    while (anc.size() > root.size() && stat(anc.c_str(), &st) != 0) anc = anc.substr(0, anc.find_last_of('/'));
    const std::string ranc = real(anc);
    if (rroot.empty() || ranc.empty() || !under(ranc, rroot)) {
        *err = "frame directory resolves outside " + root;
        return false;
    }
    if (!mkdirs(dir)) {
        *err = "cannot create " + dir;
        return false;
    }
    const std::string rdir = real(dir);
    if (rdir.empty() || rroot.empty() || !under(rdir, rroot) || inside_git_checkout(rdir)) {
        *err = "frame directory resolves outside " + root + " or into a git checkout";
        return false;
    }
    return true;
}

}  // namespace ngb::pgraph
