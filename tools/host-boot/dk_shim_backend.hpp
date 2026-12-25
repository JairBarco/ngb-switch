// SPDX-License-Identifier: GPL-3.0-or-later
// host-boot --renderer dk-shim: the console's deko3d backend (src/switch/gfx_dk) on the host deko3d stand-in
// (src/pgraph/dkshim, docs/research/DEKO3D-SHIM.md), behind pgraph::GpuBackend. Built only into the harness
// (NGB_HOST_DKSHIM); never in a Switch binary.
#pragma once
#include <memory>
#include <string>

#include "gpu_backend.hpp"

namespace ngb::hostboot {

// Registers the renderer's programs and opens DkNvRenderer on the stand-in; NGB_DKSHIM_PACK=<file> loads a stand-in
// combiner pack. Null with *err when there is no Vulkan 1.3 device or the backend fails to open.
std::unique_ptr<pgraph::GpuBackend> open_dk_shim(std::string* err);
// One "dkshim:" summary line: the stand-in's counters (errors, hazards, ...) and its last error.
std::string dk_shim_summary();

}  // namespace ngb::hostboot
