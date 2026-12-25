// SPDX-License-Identifier: GPL-3.0-or-later
// The backend switch (NGB_GFX_BACKEND, src/pgraph/gpu_backend.hpp): Vulkan unless deko3d is asked for and built in.
#include "../../src/pgraph/gpu_backend.hpp"
#include "../../src/pgraph/picture_scale.hpp"

#include <cstdio>
#include <cstring>
#include <memory>
#include <string>

namespace {
int failures = 0;
void check(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++failures;
    }
}
}  // namespace

int main() {
    using ngb::pgraph::choose_gpu_backend;
    using ngb::pgraph::GpuBackendKind;
    for (const bool built : {false, true}) {
        const auto ex = choose_gpu_backend("vulkan", built);
        check(ex.kind == GpuBackendKind::Vulkan && !ex.requested_deko3d && !ex.note, "NGB_GFX_BACKEND=vulkan: vulkan, silently");
        for (const char* v : {static_cast<const char*>(nullptr), ""}) {
            const auto c = choose_gpu_backend(v, built);
            const bool dk = ngb::pgraph::kDeko3dByDefault && built;
            check(c.kind == (dk ? GpuBackendKind::Deko3d : GpuBackendKind::Vulkan) && c.requested_deko3d == dk && !c.note,
                  "default: deko3d where built in (kDeko3dByDefault), else vulkan, silently");
        }
        const auto bad = choose_gpu_backend("opengl", built);
        check(bad.kind == GpuBackendKind::Vulkan && !bad.requested_deko3d && bad.note, "unknown value: vulkan with a note");
    }
    const auto missing = choose_gpu_backend("deko3d", false);
    check(missing.kind == GpuBackendKind::Vulkan && missing.requested_deko3d && missing.note,
          "deko3d without the backend: vulkan with a note");
    const auto native = choose_gpu_backend("deko3d", true);
    check(native.kind == GpuBackendKind::Deko3d && native.requested_deko3d && !native.note, "deko3d when built in");
    check(std::strcmp(ngb::pgraph::gpu_backend_name(GpuBackendKind::Vulkan), "vulkan") == 0, "name vulkan");
    {   // The compositors' scale rule (picture_scale.hpp), shared by Vulkan and deko3d.
        namespace ps = ngb::pgraph::picture_scale;
        using F = ngb::pgraph::Compositor::Filter;
        check(ps::upscale(640, 480, 1280, 720) && !ps::upscale(1280, 720, 1280, 720) && !ps::upscale(1920, 1080, 1280, 720) &&
                  !ps::upscale(640, 800, 1280, 720),
              "upscale: no axis larger, one smaller");
        check(!ps::linear_blit(F::Linear, 1280, 720, 1280, 720) && !ps::linear_blit(F::Fsr, 1280, 720, 1280, 720),
              "a frame at the picture size is copied texel for texel");
        check(ps::linear_blit(F::Linear, 640, 480, 1280, 720) && ps::linear_blit(F::Fsr, 1920, 1080, 1280, 720) &&
                  !ps::linear_blit(F::Nearest, 640, 480, 1280, 720),
              "scaled: linear unless nearest was asked for");
    }
    check(std::strcmp(ngb::pgraph::gpu_backend_name(GpuBackendKind::Deko3d), "deko3d") == 0, "name deko3d");
    // The counters cross the interface by value: a default block is all zeros / "none".
    const ngb::pgraph::GpuPipelineStats ps;
    check(ps.spec_requested == 0 && std::strcmp(ps.recipes_status, "none") == 0, "default pipeline stats");
    // Start-up fallback (spec 7.4): a deko3d that does not open, or is forced to fail, leaves Vulkan to start.
    {
        using ngb::pgraph::open_native_backend;
        int calls = 0;
        const auto failing = [&](std::string* err) -> std::unique_ptr<ngb::pgraph::GpuBackend> {
            ++calls;
            *err = "dkDeviceCreate";
            return nullptr;
        };
        std::string line;
        check(!open_native_backend(native, false, failing, &line) && calls == 1, "a failed open returns no backend");
        check(line == "requested=deko3d open=fail error=\"dkDeviceCreate\" fallback=vulkan active=vulkan", "the failed open is logged");
        line.clear();
        check(!open_native_backend(native, true, failing, &line) && calls == 1, "forced failure never calls the open");
        check(line.find("forced by NGB_GFX_DEKO3D_FAIL") != std::string::npos && line.find("active=vulkan") != std::string::npos,
              "the forced failure is logged");
        line = "x";
        line.clear();
        check(!open_native_backend(choose_gpu_backend("vulkan", true), false, failing, &line) && calls == 1 && line.empty(),
              "NGB_GFX_BACKEND=vulkan: nothing opened, nothing logged");
        if (ngb::pgraph::kDeko3dByDefault) {   // unset in a deko3d build: tried first, Vulkan when it fails, logged
            check(!open_native_backend(choose_gpu_backend(nullptr, true), false, failing, &line) && calls == 2 &&
                      line.find("fallback=vulkan active=vulkan") != std::string::npos,
                  "unset: deko3d tried by default, falls back to vulkan, logged");
            --calls;
            line.clear();
        } else {
            check(!open_native_backend(choose_gpu_backend(nullptr, true), false, failing, &line) && calls == 1 && line.empty(),
                  "unset: nothing opened, nothing logged");
        }
        check(!open_native_backend(missing, false, failing, &line) && calls == 1 && line.find("not built in") != std::string::npos,
              "deko3d asked for in a build without it: vulkan, with the note");
    }
    if (failures) return 1;
    std::puts("test_gpu_backend: ok");
    return 0;
}
