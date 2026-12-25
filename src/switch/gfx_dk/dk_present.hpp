// SPDX-License-Identifier: GPL-3.0-or-later
// Zero-copy present on deko3d (RC13 plan C, L7): the factories the display stack calls when the deko3d renderer is
// active (NGB_GFX_BACKEND=deko3d). They hand out the backend-neutral interfaces only: present::Backend
// (src/present/presenter.hpp) and pgraph::Compositor (src/pgraph/compositor.hpp); no deko3d type crosses this header, so
// nothing in src/present or src/pgraph includes deko3d.
//
// Contract:
//   - make_dk_backend: a display backend on `nwindow` (libnx NWindow*) with its own queue and command buffer on the
//     renderer's device, used only from the presenter thread. submit_gpu() hands a GpuTarget whose `cmd` is that
//     command buffer and `image` the swapchain image (deko3d handles as integers); `generation` changes when the
//     swapchain is made again.
//   - make_dk_compositor: records the renderer's kept frame (GpuFrameHandle with kind == GpuBackendKind::Deko3d) into
//     such a target: scaled, linear or FSR1, then the overlay draw list.
//   - set_dk_consumer_active(r, true) after both are open turns the renderer's snapshot_frame() on (snapshots() true);
//     false, before the backend or compositor is torn down (swapchain recreation, switch back to Vulkan, exit), stops it
//     and waits until no presented image is still being read. Until then snapshots() is false and the owner presents
//     through read() (the framebuffer presenter), as today.
// Null / false: not available (not built yet, or the device refused); the caller keeps the framebuffer presenter.
#pragma once
#include <memory>

#include "../../pgraph/compositor.hpp"
#include "../../present/presenter.hpp"

namespace ngb::sw {

class DkNvRenderer;

std::unique_ptr<present::Backend> make_dk_backend(DkNvRenderer& r, void* nwindow);
std::unique_ptr<pgraph::Compositor> make_dk_compositor(DkNvRenderer& r);
bool set_dk_consumer_active(DkNvRenderer& r, bool on);

}  // namespace ngb::sw
