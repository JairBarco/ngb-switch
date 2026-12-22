// SPDX-License-Identifier: GPL-3.0-or-later
// ngb-switch pgraph: unique shader stage modules vs pipelines (rc11 R3, the PIPELINES diag line).
//
// NVK compiles each stage of a pipeline on its own and caches the result per stage, so what drives compile time is the
// number of distinct stages (a SPIR-V module with its specialisation constants applied), not the number of pipelines:
// two pipelines that differ only in blend or depth state share both compiled stages. Every successful pipeline build
// notes its vertex and fragment stage identity here; the counts per scene class are the stages first seen while scenes
// of that class ran (attributed when the profiler closes a scene, as GpuPassTable does). Pure bookkeeping: no Vulkan.
#pragma once
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <unordered_set>

namespace ngb::pgraph {

struct StageModuleCounts {
    std::uint64_t pipelines = 0, vs = 0, fs = 0;   // pipelines built; distinct vertex / fragment stages among them
};

// Thread safe: the compile workers and the render thread build pipelines.
class StageModules {
public:
    void note(std::uint64_t vs_id, std::uint64_t fs_id) {
        std::lock_guard<std::mutex> g(mu_);
        ++pipelines_;
        vs_.insert(vs_id);
        fs_.insert(fs_id);
    }
    StageModuleCounts counts() const {
        std::lock_guard<std::mutex> g(mu_);
        return StageModuleCounts{pipelines_, vs_.size(), fs_.size()};
    }

private:
    mutable std::mutex mu_;
    std::uint64_t pipelines_ = 0;
    std::unordered_set<std::uint64_t> vs_, fs_;
};

// The counts since the previous profiler scene close go to the closed scene's class (prof::SceneClass order).
class StageModulesByClass {
public:
    static constexpr int kClasses = 4;
    void close_scene(int cls, const StageModuleCounts& now) {
        if (cls >= 0 && cls < kClasses) {
            StageModuleCounts& c = cls_[cls];
            c.pipelines += now.pipelines - last_.pipelines;
            c.vs += now.vs - last_.vs;
            c.fs += now.fs - last_.fs;
        }
        last_ = now;
    }
    // "menu:P/V/F,gameplay:P/V/F" (pipelines / new vertex stages / new fragment stages), classes with builds only;
    // "none" when no scene closed with a build in it (profiler off, or nothing built yet).
    std::string format() const {
        static const char* const n[kClasses] = {"menu", "movie", "loading", "gameplay"};
        std::string out;
        char t[96];
        for (int i = 0; i < kClasses; ++i) {
            const StageModuleCounts& c = cls_[i];
            if (!c.pipelines && !c.vs && !c.fs) continue;
            std::snprintf(t, sizeof t, "%s%s:%llu/%llu/%llu", out.empty() ? "" : ",", n[i],
                          static_cast<unsigned long long>(c.pipelines), static_cast<unsigned long long>(c.vs),
                          static_cast<unsigned long long>(c.fs));
            out += t;
        }
        return out.empty() ? "none" : out;
    }

private:
    StageModuleCounts cls_[kClasses], last_;
};

}  // namespace ngb::pgraph
