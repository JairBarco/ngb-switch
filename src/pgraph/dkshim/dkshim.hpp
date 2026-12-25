// SPDX-License-Identifier: GPL-3.0-or-later
// Control side of the host deko3d stand-in (deko3d.h in this folder; docs/research/DEKO3D-SHIM.md). Host test and
// harness builds only.
//
// DKSH cannot run off the console, so a program is a stand-in DKSH (standin_dksh(): the DKSH header deko3d checks,
// then a name and optional specialisation constants) and the shim binds the SPIR-V registered under that name,
// built from the same GLSL. The shim knows nothing about the renderer that uses it: the caller registers its own
// programs (pgraph_programs.hpp registers the NV2A renderer's).
#pragma once
#include <cstdint>
#include <string>
#include <vector>

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

namespace ngb::dkshim {

enum class Stage : std::uint32_t { Vertex = 0, Fragment = 1 };

// A program the stand-in DKSH names. `push_slot`: the uniform-buffer slot deko3d binds for what the SPIR-V declares as
// push constants (glsl_vk_to_dk.py --pc-binding); its bytes are pushed at draw time. -1: none.
struct Program {
    std::string name;
    Stage stage = Stage::Vertex;
    std::vector<std::uint32_t> spirv;
    int push_slot = -1;
};
void register_program(Program p);
void clear_programs();

// The stand-in DKSH for a registered program (and specialisation constants, ids 0..n-1, as i32). Layout: deko3d's
// DkshHeader and program header, the name in the control section, the constants in the code section.
std::vector<std::uint8_t> standin_dksh(const std::string& name, Stage stage, const std::vector<std::int32_t>& spec = {});

// The Vulkan loader the next dkDeviceCreate uses (null: pgraph::load_vulkan_loader()). VK_LAYER_KHRONOS_validation is
// enabled when NGB_DKSHIM_VALIDATION=1 and the layer exists.
void set_loader(PFN_vkGetInstanceProcAddr gipa);

// What the shim saw since the device was created (or reset_stats()). errors: every report it made through cbDebug.
// hazards: draws that sampled an image written earlier in the same submit with no barrier invalidating images since;
// descriptor_hazards: descriptors that changed in memory since the GPU's descriptor cache read them, with no
// DkInvalidateFlags_Descriptors barrier between (the draw then sees the stale one, as the GPU would).
struct Stats {
    std::uint64_t errors = 0, hazards = 0, descriptor_hazards = 0;
    std::uint64_t uninit_descriptors = 0;   // texture handles naming a descriptor nothing wrote (not an error)
    std::uint64_t submits = 0, draws = 0, clears = 0, copies = 0, blits = 0, barriers = 0;
    std::uint64_t pipelines = 0, memblocks = 0, memblock_bytes = 0, images = 0, cmd_bytes_peak = 0;
    std::string last_error;
};
Stats stats();
void reset_stats();

}  // namespace ngb::dkshim
