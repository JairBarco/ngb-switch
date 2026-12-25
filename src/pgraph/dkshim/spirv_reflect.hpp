// SPDX-License-Identifier: GPL-3.0-or-later
// The few facts the deko3d stand-in needs from a SPIR-V module: its resource bindings (set 0) and whether it has a
// push-constant block. Reads OpDecorate / OpVariable / OpTypePointer and the pointee's type; nothing else.
#pragma once
#include <cstdint>
#include <map>
#include <vector>

namespace ngb::dkshim {

enum class ResKind : std::uint8_t { Uniform, Storage, Texture };

struct Reflection {
    std::map<std::uint32_t, ResKind> bindings;   // binding -> kind (descriptor set 0)
    bool push_constants = false;
    bool ok = false;                             // false: not a SPIR-V module, or a binding outside set 0
};

inline Reflection reflect_spirv(const std::vector<std::uint32_t>& w) {
    Reflection r;
    if (w.size() < 5 || w[0] != 0x07230203u) return r;
    enum : std::uint32_t {
        OpTypeImage = 25, OpTypeSampledImage = 27, OpTypeStruct = 30, OpTypePointer = 32, OpVariable = 59, OpDecorate = 71,
        DecBlock = 2, DecBufferBlock = 3, DecBinding = 33, DecSet = 34,
        ScUniformConstant = 0, ScUniform = 2, ScPushConstant = 9, ScStorageBuffer = 12,
    };
    std::map<std::uint32_t, std::uint32_t> binding, set, ptr_class, ptr_type, type_op;
    std::map<std::uint32_t, bool> buffer_block;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> vars;   // (pointer type, id)
    std::map<std::uint32_t, std::uint32_t> var_class;
    for (std::size_t i = 5; i < w.size();) {
        const std::uint32_t op = w[i] & 0xFFFFu, n = w[i] >> 16;
        if (n == 0 || i + n > w.size()) return r;
        if (op == OpDecorate && n >= 3) {
            if (w[i + 2] == DecBinding && n >= 4) binding[w[i + 1]] = w[i + 3];
            if (w[i + 2] == DecSet && n >= 4) set[w[i + 1]] = w[i + 3];
            if (w[i + 2] == DecBufferBlock) buffer_block[w[i + 1]] = true;
            if (w[i + 2] == DecBlock) buffer_block.emplace(w[i + 1], false);
        } else if (op == OpTypePointer && n >= 4) {
            ptr_class[w[i + 1]] = w[i + 2];
            ptr_type[w[i + 1]] = w[i + 3];
        } else if ((op == OpTypeSampledImage || op == OpTypeImage || op == OpTypeStruct) && n >= 2) {
            type_op[w[i + 1]] = op;
        } else if (op == OpVariable && n >= 4) {
            vars.emplace_back(w[i + 1], w[i + 2]);
            var_class[w[i + 2]] = w[i + 3];
        }
        i += n;
    }
    for (const auto& v : vars) {
        const std::uint32_t sc = var_class[v.second];
        if (sc == ScPushConstant) {
            r.push_constants = true;
            continue;
        }
        if (sc != ScUniformConstant && sc != ScUniform && sc != ScStorageBuffer) continue;
        auto b = binding.find(v.second);
        if (b == binding.end()) continue;
        if (set.count(v.second) && set[v.second] != 0) return r;
        const std::uint32_t pointee = ptr_type[v.first];
        ResKind k;
        if (sc == ScStorageBuffer || (sc == ScUniform && buffer_block[pointee]))
            k = ResKind::Storage;
        else if (sc == ScUniform)
            k = ResKind::Uniform;
        else if (type_op[pointee] == OpTypeSampledImage)
            k = ResKind::Texture;
        else
            continue;   // separate images / samplers: not used by our shaders
        r.bindings[b->second] = k;
    }
    r.ok = true;
    return r;
}

}  // namespace ngb::dkshim
