// Copyright © 2026 BxKangKi. Licensed under the MIT License.
//
// Unreal Engine / V3DRuntime authoring and runtime policies.
// Separated from portable Format/v3d.h so v3d.h remains an engine-agnostic 3D file format specification.

#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "Format/v3d.h"

namespace v3d_runtime {

// ============================================================================
// 1. Unreal Material Slot, Alpha, Two-Sided & Fade Policy
// ============================================================================

// MaterialMode: 0 = Auto, 1 = Opaque, 2 = Masked, 3 = Translucent
// TwoSidedMode: 0 = Auto, 1 = On, 2 = Off
// Alpha domain: 0 = Opaque, 1 = Masked, 2 = Translucent
constexpr std::uint8_t normalize_material_mode(std::uint8_t mode) noexcept {
    return (mode <= 3) ? mode : 0;
}

constexpr std::uint8_t normalize_two_sided_mode(std::uint8_t mode) noexcept {
    return (mode <= 2) ? mode : 0;
}

constexpr bool material_is_two_sided(std::uint8_t type) noexcept {
    return type == 2 || type == 3 || type == 5;
}

constexpr bool material_two_sided_override(std::uint8_t source_type, std::uint8_t /*override_mode*/,
                                           std::uint8_t two_sided_mode = 0) noexcept {
    const auto ts = normalize_two_sided_mode(two_sided_mode);
    if (ts == 1) return true;
    if (ts == 2) return false;
    return material_is_two_sided(source_type);
}

constexpr int material_alpha(std::uint8_t source_type, std::uint8_t override_mode) noexcept {
    const auto mode = normalize_material_mode(override_mode);
    if (mode == 1) return 0; // Opaque
    if (mode == 2) return 1; // Masked
    if (mode == 3) return 2; // Translucent
    // Auto: preserve source glTF blend mode (0/2=Opaque, 4/5=Masked, 1/3=Translucent)
    if (source_type == 1 || source_type == 3) return 2;
    if (source_type == 4 || source_type == 5) return 1;
    return 0;
}

constexpr std::uint8_t runtime_material_type(std::uint8_t source_type) noexcept {
    const int alpha = material_alpha(source_type, 0);
    const bool ts   = material_is_two_sided(source_type);
    if (alpha == 2) return ts ? 3 : 1;
    if (alpha == 1) return ts ? 5 : 4;
    return ts ? 2 : 0;
}

// Slots: 0=Opaque, 1=Masked, 2=Translucent, 3=Toon; +4 for TwoSided variants.
constexpr int material_parent_slot(int family, int alpha, bool two_sided = false) noexcept {
    return (family == 2 ? 3 : alpha == 2 ? 2 : alpha == 1 ? 1 : 0) + (two_sided ? 4 : 0);
}

constexpr bool material_is_dynamic(int dynamic_state, int request_family) noexcept {
    return request_family == 1 || dynamic_state != 0;
}

constexpr float material_fade_distance(bool dynamic) noexcept {
    return dynamic ? 50.0f : -1.0f;
}

// Validates V3DRuntime-specific internal scalar parameter hints on a portable v3d::material.
inline bool validate_unreal_material_params(const v3d::material& m, std::string& error) {
    for (const auto& p : m.scalars) {
        if (p.name == "V3D.Internal.Mode" && p.value != 0.0f && p.value != 1.0f && p.value != 2.0f && p.value != 3.0f) {
            error = "Invalid material alpha policy";
            return false;
        }
        if (p.name == "V3D.Internal.TwoSided" && p.value != 0.0f && p.value != 1.0f && p.value != 2.0f) {
            error = "Invalid material two-sided policy";
            return false;
        }
        if (p.name == "V3D.Internal.Dynamic" && p.value != 0.0f && p.value != 1.0f) {
            error = "Invalid material dynamic flag";
            return false;
        }
        if (p.name == "V3D.Internal.Family" && p.value != 0.0f && p.value != 1.0f && p.value != 2.0f) {
            error = "Invalid material family";
            return false;
        }
    }
    return true;
}

// ============================================================================
// 2. Build Policy (Authoring Defaults & RHI Pixel Channel Swizzle)
// ============================================================================

constexpr int build_texture_resolution         = 1024;
constexpr int build_terrain_texture_resolution = 1024;
constexpr std::uint8_t build_member_codec      = 0; // Stored, deterministic layout; reader still accepts zlib.

constexpr bool valid_build_texture_resolution(int value) noexcept {
    return value >= 64 && value <= 8192;
}

// Same RGBA8 wire layout for Metal's and D3D's CPU texture channel orders.
inline bool bgra_to_rgba(std::uint8_t* pixels, std::size_t byte_count) noexcept {
    if ((!pixels && byte_count) || (byte_count & 3u) != 0) return false;
    for (std::size_t i = 0; i < byte_count; i += 4) {
        std::swap(pixels[i], pixels[i + 2]);
    }
    return true;
}

// ============================================================================
// 3. Instance Capture Plan Policy
// ============================================================================

struct instance_source_node {
    int id = -1, mesh = -1, skin = -1, lod = 0;
    std::string base;
    bool instance = false, explicit_lod0 = false;
};

struct instance_capture_plan {
    std::vector<int> sources;
    std::map<int, int> node_meshes; // node id -> dense baked payload index
};

inline bool build_instance_plan(const std::vector<instance_source_node>& nodes, int mesh_count,
                                bool allow_alias, instance_capture_plan& output, std::string& error) {
    output = {};
    error.clear();
    if (mesh_count < 0 || static_cast<std::uint32_t>(mesh_count) > v3d::limits::max_scene_meshes ||
        nodes.size() > v3d::limits::max_scene_nodes) {
        error = "invalid source mesh or node count";
        return false;
    }

    using key = std::pair<std::string_view, int>;
    std::map<key, const instance_source_node*> canonical;
    const auto score = [](const instance_source_node& n) {
        return std::make_pair((n.instance ? 100 : 0) + std::int64_t(n.lod) * 2 + (n.explicit_lod0 ? 0 : 1), n.mesh);
    };
    for (const auto& n : nodes) {
        if (n.mesh >= mesh_count || n.mesh < -1 || n.id < 0) {
            error = "invalid node/mesh index";
            return false;
        }
        if (n.mesh < 0 || n.base.empty()) continue;
        const key k(n.base, n.skin);
        const auto old = canonical.find(k);
        if (old == canonical.end() || score(n) < score(*old->second)) canonical[k] = &n;
    }

    std::vector<std::uint8_t> seen(static_cast<std::size_t>(mesh_count), 0);
    std::vector<std::uint8_t> needed(static_cast<std::size_t>(mesh_count), 0);
    std::map<int, int> node_sources;
    for (const auto& n : nodes) {
        if (n.mesh >= 0) seen[static_cast<std::size_t>(n.mesh)] = 1;
        int source = n.mesh;
        if (n.instance && (allow_alias || source < 0)) {
            const auto found = canonical.find(key(n.base, n.skin));
            if (found != canonical.end()) source = found->second->mesh;
        }
        if (source < 0) {
            if (n.instance) { error = "instance has no canonical mesh: " + n.base; return false; }
            continue;
        }
        if (!node_sources.emplace(n.id, source).second) { error = "duplicate node id"; return false; }
        needed[static_cast<std::size_t>(source)] = 1;
    }

    std::vector<int> dense(static_cast<std::size_t>(mesh_count), -1);
    output.sources.reserve(static_cast<std::size_t>(mesh_count));
    for (int i = 0; i < mesh_count; ++i) {
        if (needed[static_cast<std::size_t>(i)] || !seen[static_cast<std::size_t>(i)]) {
            dense[static_cast<std::size_t>(i)] = static_cast<int>(output.sources.size());
            output.sources.push_back(i);
        }
    }
    for (const auto& pair : node_sources) {
        output.node_meshes.emplace(pair.first, dense[static_cast<std::size_t>(pair.second)]);
    }
    return true;
}

// ============================================================================
// 4. Exporter Naming Policy
// ============================================================================

template <class Char>
constexpr std::size_t exporter_stem_length(const Char* text, std::size_t size) noexcept {
    std::size_t i = size;
    while (i > 0 && text[i - 1] >= Char('0') && text[i - 1] <= Char('9')) --i;
    return (i > 0 && i < size && text[i - 1] == Char('.')) ? i - 1 : size;
}

template <class Char>
constexpr bool instance_segment(const Char* text, std::size_t size) noexcept {
    constexpr char prefix[] = "INST";
    if (size < 4) return false;
    for (std::size_t i = 0; i < 4; ++i) {
        const Char c = (text[i] >= Char('a') && text[i] <= Char('z'))
            ? static_cast<Char>(text[i] - Char('a') + Char('A')) : text[i];
        if (c != Char(prefix[i])) return false;
    }
    return true; // ;INST followed by ANY characters is an instance directive.
}

} // namespace v3d_runtime
