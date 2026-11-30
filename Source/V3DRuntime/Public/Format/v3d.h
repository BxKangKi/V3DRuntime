// Copyright (c) 2026 BxKangKi. SPDX-License-Identifier: MIT
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
// The above copyright notice and this permission notice shall be included in
// all copies or substantial portions of the Software.
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
// THE SOFTWARE.
//
// V3D ("Virtual3d") portable single-header file format. C++17, standard library only.
//
// Wire Contract:
//   - All integer fields are explicitly little-endian; floats are IEEE-754 binary32/64.
//   - Strings are u32 length-prefixed UTF-8 without a NUL terminator.
//   - No raw C++ structs are dumped directly unless layout & endianness are verified.
//   - Geometry uses centimeters, left-handed Z-up (+X forward, +Y right, +Z up).
//   - Quaternion component order is XYZW; transforms apply scale -> rotate -> translate.
//   - Archive magic is the 9-byte ASCII signature "Virtual3d" (version-free).
//   - Every binary member begins with a uniform 12-byte header:
//       [u32 fourcc_magic (version-free)][u32 version][u32 flags]
//   - Optional trailing TLV extension blocks are enabled when
//     (flags & member_flags::has_extensions) != 0, allowing forward-compatible
//     feature additions without breaking existing readers.

#ifndef V3D_H_INCLUDED
#define V3D_H_INCLUDED

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace v3d {

static_assert(sizeof(float) == 4 && sizeof(double) == 8 &&
    std::numeric_limits<float>::is_iec559 && std::numeric_limits<double>::is_iec559,
    "V3D requires IEEE-754 binary32/binary64");

using bytes = std::vector<std::uint8_t>;
using guid  = std::array<std::uint32_t, 4>;

// ============================================================================
// 1. Format Identity, Versioning, Flags & Limits
// ============================================================================

constexpr std::uint32_t make_fourcc(char a, char b, char c, char d) noexcept {
    return static_cast<std::uint32_t>(static_cast<std::uint8_t>(a)) |
          (static_cast<std::uint32_t>(static_cast<std::uint8_t>(b)) << 8) |
          (static_cast<std::uint32_t>(static_cast<std::uint8_t>(c)) << 16) |
          (static_cast<std::uint32_t>(static_cast<std::uint8_t>(d)) << 24);
}

// Archive container magic: exact 9-byte ASCII "Virtual3d" (no version embedded).
inline constexpr std::size_t archive_magic_bytes = 9;
inline constexpr std::array<std::uint8_t, archive_magic_bytes> archive_magic = {
    'V', 'i', 'r', 't', 'u', 'a', 'l', '3', 'd'
};
inline constexpr char archive_magic_text[] = "Virtual3d";

// Archive header layout (80 bytes, 16-byte multiple, all fields naturally aligned):
//   [0..8]   u8[9]  magic ("Virtual3d")
//   [9..11]  u8[3]  reserved zero padding
//   [12..15] u32    header_size (80)
//   [16..23] u64    revision (1)
//   [24..31] u64    directory_offset
//   [32..39] u64    directory_size
//   [40..43] u32    directory_crc
//   [44..47] u32    model_count
//   [48..51] u32    sound_count
//   [52..55] u32    flags (reserved = 0)
//   [56..71] u32[4] build_id
//   [72..79] u64    reserved (0)
constexpr std::uint32_t format_version_major        = 1;
constexpr std::uint32_t format_version_minor        = 0;
constexpr std::uint32_t format_version_patch        = 0;
inline constexpr char   format_version_string[]     = "1.0.0";

constexpr std::uint32_t archive_header_bytes        = 80;
constexpr std::uint64_t archive_revision            = 1;
constexpr std::uint64_t archive_alignment           = 4096;
constexpr std::uint64_t archive_max_bytes           = UINT64_C(16) * 1024 * 1024 * 1024 * 1024;
constexpr std::uint64_t archive_max_directory_bytes = UINT64_C(256) * 1024 * 1024;

// Member FourCC magics — strictly version-free 4-character identifiers.
namespace member_magic {
    constexpr std::uint32_t mesh       = make_fourcc('M', 'E', 'S', 'H');
    constexpr std::uint32_t skin       = make_fourcc('S', 'K', 'I', 'N');
    constexpr std::uint32_t material   = make_fourcc('M', 'A', 'T', 'L');
    constexpr std::uint32_t texture    = make_fourcc('T', 'E', 'X', 'R');
    constexpr std::uint32_t animation  = make_fourcc('A', 'N', 'I', 'M');
    constexpr std::uint32_t manifest   = make_fourcc('M', 'A', 'N', 'F');
    constexpr std::uint32_t metadata   = make_fourcc('M', 'E', 'T', 'A');
    constexpr std::uint32_t definition = make_fourcc('D', 'E', 'F', 'N');
    constexpr std::uint32_t json       = make_fourcc('J', 'S', 'O', 'N');
    constexpr std::uint32_t v3s_script = make_fourcc('V', '3', 'S', 'C');
} // namespace member_magic

// Per-member schema versions — all initialized to 1 (spec 1.0.0).
namespace member_version {
    constexpr std::uint32_t mesh       = 1;
    constexpr std::uint32_t skin       = 1;
    constexpr std::uint32_t material   = 1;
    constexpr std::uint32_t texture    = 1;
    constexpr std::uint32_t animation  = 1;
    constexpr std::uint32_t manifest   = 1;
    constexpr std::uint32_t metadata   = 1;
    constexpr std::uint32_t definition = 1;
    constexpr std::uint32_t json       = 1;
    constexpr std::uint32_t v3s_script = 1;
} // namespace member_version

// Common member header flags (stored in the uniform 12-byte member header).
namespace member_flags {
    constexpr std::uint32_t none           = 0u;
    constexpr std::uint32_t has_extensions = 1u << 31; // Trailing TLV extension block follows core payload.
} // namespace member_flags

// Texture-specific member header flags.
namespace texture_flags {
    constexpr std::uint32_t has_alt_mips = 1u << 0;
} // namespace texture_flags

// TLV extension tag convention:
//   - Bit 31 == 0: optional/ignorable extension (older readers skip cleanly).
//   - Bit 31 == 1: critical extension (older readers reject with an error).
namespace extension_flags {
    constexpr std::uint32_t critical_bit = 1u << 31;
    constexpr std::uint32_t end_tag      = 0u;
} // namespace extension_flags

// Standard optional TLV extension tags (bit 31 == 0 so older readers skip cleanly).
namespace extension_tag {
    constexpr std::uint32_t custom_nodes = make_fourcc('C', 'N', 'O', 'D');
    constexpr std::uint32_t v3s_script   = make_fourcc('V', '3', 'S', 'C');
} // namespace extension_tag

// Core public size limits (retained at namespace v3d scope for compatibility).
constexpr std::uint32_t max_name_bytes     = 4096;
constexpr std::uint32_t max_string_bytes   = 64u * 1024u * 1024u;
constexpr std::uint64_t max_member_bytes   = 2147483647ull;
constexpr std::uint32_t max_texture_layers = 2048;

// Centralized collection & structural limits for validation and DoS protection.
namespace limits {
    constexpr std::uint32_t max_primitives         = 65536;
    constexpr std::uint32_t max_transforms         = 65536;
    constexpr std::uint32_t max_vertices           = 100000000;
    constexpr std::uint32_t max_indices            = 300000000;
    constexpr std::uint32_t max_uv_sets            = 16;
    constexpr std::uint32_t max_skin_sets          = 8;
    constexpr std::uint32_t max_morph_targets      = 4096;
    constexpr std::uint32_t max_bones              = 65536;
    constexpr std::uint32_t max_weight_maps        = 4096;
    constexpr std::uint32_t max_material_params    = 65536;
    constexpr std::uint32_t max_texture_dim        = 65536;
    constexpr std::uint32_t max_texture_mips       = 32;
    constexpr std::uint64_t max_texture_mip_bytes  = 1024ull * 1024ull * 1024ull;
    constexpr std::uint32_t max_animation_frames   = 1000000;
    constexpr std::uint32_t max_animation_tracks   = 65536;
    constexpr std::uint32_t max_animation_curves   = 4096;
    constexpr std::uint64_t max_animation_keys     = 24000000ull;
    constexpr std::uint32_t max_manifest_entries   = 1000000;
    constexpr std::uint32_t max_manifest_anims     = 4096;
    constexpr std::uint32_t max_archive_models     = 100000;
    constexpr std::uint32_t max_archive_sounds     = 100000;
    constexpr std::uint32_t max_scene_nodes        = 2000000;
    constexpr std::uint32_t max_scene_instances    = 2000000;
    constexpr std::uint32_t max_scene_meshes       = 1000000;
    constexpr std::uint32_t max_colliders          = 65536;
    constexpr std::uint32_t max_lights             = 65536;
    // JSON members carry a 12-byte member header and a 4-byte UTF-8 length.
    constexpr std::uint64_t max_script_text_bytes  = UINT64_C(2) * 1024 * 1024;
    constexpr std::uint64_t max_script_bytes       = max_script_text_bytes + 16;
    constexpr std::uint64_t max_wave_bytes         = UINT64_C(512) * 1024 * 1024;
} // namespace limits

// ============================================================================
// 2. Primitive Math & Geometry Types
// ============================================================================

struct vec2   { float x = 0, y = 0; };
struct vec3   { float x = 0, y = 0, z = 0; };
struct vec4   { float x = 0, y = 0, z = 0, w = 0; };
struct dvec3  { double x = 0, y = 0, z = 0; };
struct quat   { double x = 0, y = 0, z = 0, w = 1; };
struct joint4 { std::uint16_t x = 0, y = 0, z = 0, w = 0; };

static_assert(sizeof(vec2) == 8 && std::is_trivially_copyable_v<vec2>, "vec2 must be tightly packed");
static_assert(sizeof(vec3) == 12 && std::is_trivially_copyable_v<vec3>, "vec3 must be tightly packed");
static_assert(sizeof(vec4) == 16 && std::is_trivially_copyable_v<vec4>, "vec4 must be tightly packed");
static_assert(sizeof(dvec3) == 24 && std::is_trivially_copyable_v<dvec3>, "dvec3 must be tightly packed");
static_assert(sizeof(joint4) == 8 && std::is_trivially_copyable_v<joint4>, "joint4 must be tightly packed");

struct transform {
    quat rotation;
    dvec3 translation;
    dvec3 scale{1, 1, 1};
};

struct bounds {
    dvec3 minimum, maximum;
    bool valid = false;

    dvec3 size() const {
        return valid
            ? dvec3{maximum.x - minimum.x, maximum.y - minimum.y, maximum.z - minimum.z}
            : dvec3{};
    }
    dvec3 center() const {
        return valid
            ? dvec3{(minimum.x + maximum.x) * 0.5, (minimum.y + maximum.y) * 0.5, (minimum.z + maximum.z) * 0.5}
            : dvec3{};
    }
};

// ============================================================================
// 3. Core Asset, Archive & Scene Data Structures
// ============================================================================

struct morph_target {
    std::string name;
    std::vector<vec3> positions, normals;
};

struct primitive {
    std::vector<vec3> positions, normals;
    std::vector<vec4> tangents;
    std::vector<std::vector<vec2>> uvs;
    std::vector<std::uint32_t> indices;
    std::vector<std::vector<joint4>> joints;
    std::vector<std::vector<vec4>> weights;
    std::vector<vec4> colors;
    std::vector<morph_target> morph_targets;
    std::map<std::int32_t, std::string> bone_map;
    std::map<std::string, std::vector<float>> weight_maps;
    std::string material_name;
    std::int32_t material_id = -1, mode = 4;
    bool has_material = false, high_precision_uvs = false, high_precision_weights = false,
         disable_shadows = false, has_indices = false;
};

struct mesh {
    std::int32_t mesh_index = -1;
    std::string name;
    std::vector<primitive> primitives;
    std::vector<transform> additional_transforms;
    bool has_normals = false, has_tangents = false, has_uv = false, has_vertex_colors = false;
};

struct bone {
    std::string name;
    std::int32_t parent_index = -1;
    transform local_transform;
};

struct skin {
    std::int32_t skin_index = -1;
    std::vector<bone> bones;
    std::map<std::int32_t, std::string> joint_bone_map;
};

// Uniformly sampled, local-space bone tracks in the baked skin's reference basis.
struct animation_track {
    std::string bone_name;
    std::vector<vec3> positions, scales;
    std::vector<vec4> rotations; // unit quaternion XYZW
};

struct animation_curve {
    std::string name;
    std::vector<vec2> keys; // (time_seconds, value)
};

struct animation {
    std::int32_t animation_id = -1, skin_index = -1;
    std::string name;
    float duration = 0, frames_per_second = 30;
    std::uint32_t frame_count = 0;
    std::vector<animation_track> tracks;
    std::vector<animation_curve> morph_curves;
};

struct scalar_parameter  { std::string name; float value = 0; };
struct vector_parameter  { std::string name; vec4 value; };
struct texture_parameter { std::string name; std::int32_t texture_id = -1; };

struct material {
    std::int32_t material_id = -1;
    std::string name, base_material_path; // Engine hint; external readers need not load it.
    std::uint8_t material_type = 0;       // 0 opaque, 1 translucent, 2 two-sided opaque, 3 two-sided translucent, 4 masked, 5 two-sided masked.
    bool unlit = false;
    std::vector<scalar_parameter> scalars;
    std::vector<vector_parameter> vectors;
    std::vector<texture_parameter> textures;
};

// Stable format identifiers belonging to V3D (never an engine's EPixelFormat enum).
enum class texture_format : std::uint32_t {
    unknown          = 0,
    rgba8_unorm      = 1,
    bgra8_unorm      = 2,
    r8_unorm         = 3,
    rg8_unorm        = 4,
    rgba16_float     = 5,
    r16_float        = 6,
    r32_float        = 7,
    rgba32_float     = 8,
    r16_unorm        = 9,
    bc1_unorm        = 10,
    bc2_unorm        = 11,
    bc3_unorm        = 12,
    bc4_unorm        = 13,
    bc5_unorm        = 14,
    bc6h_ufloat      = 15,
    bc7_unorm        = 16,
    astc_4x4_unorm   = 20,
    astc_6x6_unorm   = 21,
    astc_8x8_unorm   = 22,
    astc_10x10_unorm = 23,
    astc_12x12_unorm = 24,
    etc2_rgb8_unorm  = 30,
    etc2_rgba8_unorm = 31
};

enum class address_mode : std::uint8_t { wrap = 0, clamp = 1, mirror = 2 };
enum class filter_mode  : std::uint8_t { nearest = 0, bilinear = 1, trilinear = 2, default_filter = 3 };

struct mip {
    std::uint32_t width = 0, height = 0, layers = 1;
    std::vector<std::uint8_t> bytes;
};

struct texture {
    std::int32_t texture_id = -1;
    std::string name;
    std::uint32_t width = 0, height = 0, layers = 1;
    texture_format pixel_format = texture_format::unknown;
    std::uint8_t address_x = 0, address_y = 0, filter = 3, lod_group = 0;
    bool srgb = false, is_array = false;
    // Each mip contains every layer, with each full layer preceding the next.
    // All layers share dimensions/format/mip count. Layer count never shrinks with mips.
    std::vector<mip> mips;
    texture_format alt_pixel_format = texture_format::unknown;
    std::vector<mip> alt_mips;
};

struct range {
    std::string name;
    std::uint64_t offset = 0, stored_size = 0, uncompressed_size = 0;
    std::uint32_t crc = 0;
    std::uint8_t codec = 0; // 0 stored; 1 zlib. CRC is over uncompressed bytes.
};

struct manifest {
    std::map<std::int32_t, range> mesh_ranges, skin_ranges, material_ranges, texture_ranges, animation_ranges;
    std::map<std::int32_t, std::string> mesh_names;
};

struct archive_header {
    std::uint64_t directory_offset = 0, directory_size = 0, revision = archive_revision;
    std::uint32_t directory_crc = 0, model_count = 0, sound_count = 0;
    guid build_id{{0, 0, 0, 0}};
    std::uint32_t flags = 0;
};

struct model_summary {
    std::int32_t source_node_count = 0, source_mesh_count = 0;
    std::int32_t source_material_count = 0, source_texture_count = 0;
    dvec3 center{}, size{};
};

struct gravity_field {
    bool enabled = false;
    std::uint8_t falloff = 0; // 0 constant, 1 linear.
    std::int32_t priority = 0;
    double radius_cm = 1000.0, strength_cm_per_second_squared = 980.0;
    dvec3 local_center{};
};

struct model_record {
    guid uuid{{0, 0, 0, 0}};
    std::uint8_t asset_type   = 0; // 0 model.
    std::uint8_t model_type   = 1; // 1 static, 2 dynamic.
    std::uint8_t dynamic_type = 0; // 0 none, 1 humanoid, 2 vehicle, 3 prop, 4 creature, 5 item.
    std::uint8_t item_type    = 0; // 0 none, 1 weapon, 2 tool, 3 misc (when dynamic_type == 5).
    std::uint8_t vehicle_type = 0; // 0 none, 1 car, 2 train (when dynamic_type == 2).
    std::string name, display_name;
    gravity_field gravity;
    model_summary summary;
    range definition_range, metadata_range, manifest_range;
};

struct sound_record {
    guid uuid{{0, 0, 0, 0}};
    std::string name, display_name;
    range definition_range, wave_range;
};

struct archive_directory {
    range config_range;
    std::vector<range> script_ranges; // Exactly three JSON script members.
    std::vector<model_record> models;
    std::vector<sound_record> sounds;
    std::vector<range> v3s_script_ranges; // Optional compiled world V3S scripts (scripts/*.v3sc).
};

struct node_transform {
    std::int32_t node_index = -1, parent_index = -1, mesh_index = -1, skin_index = -1;
    std::string name;
    transform local_transform;
};

struct scene_instance {
    std::string mesh_name;
    // Accumulated transform in model/scene space; apply the model actor placement separately.
    transform world_transform;
    std::array<std::int32_t, 3> coarse_chunk{{0, 0, 0}}, fine_chunk{{0, 0, 0}};
    bool always_loaded = true;
};

struct water_instance {
    // Accumulated transform in model/scene space; apply the model actor placement separately.
    transform world_transform;
    float stream_radius = 1.0f;
};

struct collider {
    std::uint8_t type = 0; // 0 none, 1 sphere, 2 capsule, 3 box.
    dvec3 center{}, size{};
};

struct light {
    std::uint8_t type = 0; // 0 point, 1 spot, 2 rect.
    dvec3 location{};
    dvec3 rotation{};      // pitch, yaw, roll in degrees.
    float color_r = 1.0f, color_g = 1.0f, color_b = 1.0f;
    float intensity = 0, source_radius = 0, soft_source_radius = 0;
    float attenuation_radius = 0, length = 0;
    float inner_cone_angle = 22.0f, outer_cone_angle = 44.0f;
    float source_width = 64.0f, source_height = 64.0f;
    float barn_door_angle = 88.0f, barn_door_length = 20.0f;
    std::uint8_t unit = 0; // 0 unitless, 1 candelas, 2 lumens, 3 EV, 4 nits.
};

struct mesh_settings {
    bool complex_collision = false, simple_collision = false, is_entity = false;
    std::vector<collider> colliders;
    std::vector<light> lights;
};

struct scene_mesh {
    std::array<std::int32_t, 4> lods{{-1, -1, -1, -1}};
    dvec3 extent{}, size{};
    mesh_settings settings;
};

struct model_metadata {
    model_summary summary;
    std::vector<node_transform> nodes;
    std::map<std::string, scene_instance> instances;
    std::map<std::string, water_instance> waters;
    std::map<std::string, scene_mesh> meshes;
    std::map<std::string, mesh_settings> settings;
    // Forward-compatible custom nodes stored in optional TLV extension 'CNOD' (e.g. "item_icon_png").
    std::map<std::string, bytes> custom_nodes;
    // Optional compiled V3S script binary stored in optional TLV extension 'V3SC'.
    bytes v3s_script;
};

struct model_definition {
    std::map<std::string, std::string> bones;
    std::string json;
};

// ============================================================================
// 4. Math Helpers, Texture Format Table & Slice-by-4 CRC32
// ============================================================================

inline bool finite(const vec2& v)  { return std::isfinite(v.x) && std::isfinite(v.y); }
inline bool finite(const vec3& v)  { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }
inline bool finite(const vec4& v)  { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z) && std::isfinite(v.w); }
inline bool finite(const dvec3& v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }

inline bool finite(const transform& v) {
    const auto& q = v.rotation;
    return finite(v.translation) && finite(v.scale) &&
        std::isfinite(q.x) && std::isfinite(q.y) && std::isfinite(q.z) && std::isfinite(q.w) &&
        std::abs(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w - 1.0) < 1e-3;
}

inline bounds mesh_bounds(const mesh& value) {
    bounds b;
    for (const auto& p : value.primitives) {
        for (const auto& v : p.positions) {
            if (!finite(v)) continue;
            if (!b.valid) {
                b.minimum = b.maximum = {v.x, v.y, v.z};
                b.valid = true;
            } else {
                b.minimum.x = std::min(b.minimum.x, double(v.x));
                b.minimum.y = std::min(b.minimum.y, double(v.y));
                b.minimum.z = std::min(b.minimum.z, double(v.z));
                b.maximum.x = std::max(b.maximum.x, double(v.x));
                b.maximum.y = std::max(b.maximum.y, double(v.y));
                b.maximum.z = std::max(b.maximum.z, double(v.z));
            }
        }
    }
    return b;
}

// Data-driven texture format descriptor — single source of truth for adding new formats.
struct texture_format_desc {
    std::uint32_t block_w = 0;
    std::uint32_t block_h = 0;
    std::uint32_t block_bytes = 0;
    bool sw_rgba8_decodable = false;
};

constexpr texture_format_desc get_texture_format_desc(texture_format format) noexcept {
    switch (format) {
    case texture_format::rgba8_unorm:      return {1, 1,  4, true};
    case texture_format::bgra8_unorm:      return {1, 1,  4, true};
    case texture_format::r8_unorm:         return {1, 1,  1, true};
    case texture_format::rg8_unorm:        return {1, 1,  2, true};
    case texture_format::r16_unorm:        return {1, 1,  2, false};
    case texture_format::r16_float:        return {1, 1,  2, false};
    case texture_format::r32_float:        return {1, 1,  4, false};
    case texture_format::rgba16_float:     return {1, 1,  8, false};
    case texture_format::rgba32_float:     return {1, 1, 16, false};
    case texture_format::bc1_unorm:        return {4, 4,  8, true};
    case texture_format::bc2_unorm:        return {4, 4, 16, false};
    case texture_format::bc3_unorm:        return {4, 4, 16, true};
    case texture_format::bc4_unorm:        return {4, 4,  8, false};
    case texture_format::bc5_unorm:        return {4, 4, 16, true};
    case texture_format::bc6h_ufloat:      return {4, 4, 16, false};
    case texture_format::bc7_unorm:        return {4, 4, 16, false};
    case texture_format::astc_4x4_unorm:   return {4, 4, 16, false};
    case texture_format::astc_6x6_unorm:   return {6, 6, 16, false};
    case texture_format::astc_8x8_unorm:   return {8, 8, 16, false};
    case texture_format::astc_10x10_unorm: return {10, 10, 16, false};
    case texture_format::astc_12x12_unorm: return {12, 12, 16, false};
    case texture_format::etc2_rgb8_unorm:  return {4, 4,  8, true};
    case texture_format::etc2_rgba8_unorm: return {4, 4, 16, true};
    default:                               return {0, 0,  0, false};
    }
}

inline bool texture_mip_bytes(texture_format format, std::uint32_t w, std::uint32_t h,
                              std::uint32_t layers, std::uint64_t& out) {
    const texture_format_desc desc = get_texture_format_desc(format);
    if (!desc.block_bytes || !w || !h || !layers ||
        w > limits::max_texture_dim || h > limits::max_texture_dim || layers > max_texture_layers) {
        out = 0;
        return false;
    }
    const std::uint64_t blocks_x = (static_cast<std::uint64_t>(w) + desc.block_w - 1) / desc.block_w;
    const std::uint64_t blocks_y = (static_cast<std::uint64_t>(h) + desc.block_h - 1) / desc.block_h;
    out = blocks_x * blocks_y * desc.block_bytes * layers;
    return out <= max_member_bytes;
}

// Slice-by-4 IEEE 802.3 CRC32 (~4x faster than 1-byte table lookup, 100% portable C++17).
inline std::uint32_t crc32(const std::uint8_t* data, std::size_t size) {
    if (!data || size == 0) return 0u;
    static const std::array<std::array<std::uint32_t, 256>, 4> tables = []() {
        std::array<std::array<std::uint32_t, 256>, 4> t{};
        for (std::uint32_t i = 0; i < 256; ++i) {
            std::uint32_t c = i;
            for (unsigned bit = 0; bit < 8; ++bit) {
                c = (c >> 1) ^ ((0u - (c & 1u)) & 0xedb88320u);
            }
            t[0][i] = c;
        }
        for (std::uint32_t i = 0; i < 256; ++i) {
            std::uint32_t c = t[0][i];
            for (unsigned s = 1; s < 4; ++s) {
                c = t[0][c & 0xffu] ^ (c >> 8);
                t[s][i] = c;
            }
        }
        return t;
    }();

    std::uint32_t c = 0xffffffffu;
    std::size_t i = 0;
    for (; i + 4 <= size; i += 4) {
        const std::uint32_t b0 = (c ^ data[i + 0]) & 0xffu;
        const std::uint32_t b1 = ((c >> 8) ^ data[i + 1]) & 0xffu;
        const std::uint32_t b2 = ((c >> 16) ^ data[i + 2]) & 0xffu;
        const std::uint32_t b3 = ((c >> 24) ^ data[i + 3]) & 0xffu;
        c = tables[3][b0] ^ tables[2][b1] ^ tables[1][b2] ^ tables[0][b3];
    }
    for (; i < size; ++i) {
        c = tables[0][(c ^ data[i]) & 0xffu] ^ (c >> 8);
    }
    return c ^ 0xffffffffu;
}

inline std::string guid_digits(const guid& value) {
    static constexpr char digits[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(32);
    for (std::uint32_t word : value) {
        for (int shift = 28; shift >= 0; shift -= 4) {
            out.push_back(digits[(word >> shift) & 15u]);
        }
    }
    return out;
}

inline const char* script_member_name(std::size_t index) {
    static constexpr const char* names[3] = {
        "scripts/physmaterials.json",
        "scripts/sounds.json",
        "scripts/commands.json"
    };
    return index < 3 ? names[index] : "";
}

// ============================================================================
// 5. Internal Binary I/O Engine (Endian-Safe Fast Paths, Bulk POD & TLV)
// ============================================================================

namespace detail {

// Compile-time / runtime little-endian detection for bulk memcpy fast paths.
inline bool host_is_little_endian() noexcept {
#if defined(__BYTE_ORDER__) && defined(__ORDER_LITTLE_ENDIAN__) && (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
    return true;
#elif defined(_WIN32) || defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(__aarch64__) || defined(_M_ARM64)
    return true;
#else
    const std::uint16_t probe = 0x0001u;
    std::uint8_t b = 0;
    std::memcpy(&b, &probe, 1);
    return b == 1u;
#endif
}

// UTF-8 validator with 8-byte ASCII fast path.
inline bool utf8(std::string_view s) {
    const std::uint8_t* p = reinterpret_cast<const std::uint8_t*>(s.data());
    const std::size_t len = s.size();
    std::size_t i = 0;

    while (i < len) {
        // Fast-skip 8 pure ASCII bytes at a time.
        while (i + 8 <= len) {
            std::uint64_t chunk = 0;
            std::memcpy(&chunk, p + i, 8);
            if ((chunk & UINT64_C(0x8080808080808080)) != 0) break;
            i += 8;
        }
        if (i >= len) break;

        const unsigned c = p[i++];
        if (c < 0x80u) continue;
        unsigned n = 0, cp = 0, min_cp = 0;
        if (c >= 0xc2u && c <= 0xdfu)      { n = 1; cp = c & 31u; min_cp = 0x80u; }
        else if (c >= 0xe0u && c <= 0xefu) { n = 2; cp = c & 15u; min_cp = 0x800u; }
        else if (c >= 0xf0u && c <= 0xf4u) { n = 3; cp = c & 7u;  min_cp = 0x10000u; }
        else return false;

        if (n > len - i) return false;
        while (n--) {
            const unsigned d = p[i++];
            if ((d & 0xc0u) != 0x80u) return false;
            cp = (cp << 6) | (d & 63u);
        }
        if (cp < min_cp || cp > 0x10ffffu || (cp >= 0xd800u && cp <= 0xdfffu)) return false;
    }
    return true;
}

inline bool valid_name(std::string_view s) {
    return !s.empty() && s.size() <= max_name_bytes && utf8(s) && s.find('\0') == std::string_view::npos;
}

inline bool failure(std::string& error, const char* message) {
    error = message;
    return false;
}

class writer {
    bytes& data_;
    std::uint64_t limit_;
    bool ok_ = true;

    bool need(std::size_t n) {
        if (!ok_ || n > limit_ || data_.size() > limit_ - n) {
            ok_ = false;
            return false;
        }
        return true;
    }

    template <class T>
    void write_le_scalar(T v) {
        if (!need(sizeof(T))) return;
        const std::size_t pos = data_.size();
        data_.resize(pos + sizeof(T));
        if (host_is_little_endian()) {
            std::memcpy(data_.data() + pos, &v, sizeof(T));
        } else {
            for (std::size_t i = 0; i < sizeof(T); ++i) {
                data_[pos + i] = static_cast<std::uint8_t>(v >> (i * 8));
            }
        }
    }

public:
    explicit writer(bytes& data, std::uint64_t limit = max_member_bytes, std::size_t reserve_hint = 0)
        : data_(data), limit_(limit) {
        data_.clear();
        if (reserve_hint > 0 && reserve_hint <= limit_) {
            data_.reserve(reserve_hint);
        }
    }

    bool ok() const { return ok_; }
    void fail() { ok_ = false; }
    std::size_t size() const { return data_.size(); }

    void u8(std::uint8_t v)  { if (need(1)) data_.push_back(v); }
    void u16(std::uint16_t v) { write_le_scalar(v); }
    void u32(std::uint32_t v) { write_le_scalar(v); }
    void i32(std::int32_t v)  { write_le_scalar(static_cast<std::uint32_t>(v)); }
    void u64(std::uint64_t v) { write_le_scalar(v); }
    void f32(float v)         { std::uint32_t b; std::memcpy(&b, &v, 4); u32(b); }
    void f64(double v)        { std::uint64_t b; std::memcpy(&b, &v, 8); u64(b); }

    void count(std::size_t n) {
        if (n > std::numeric_limits<std::uint32_t>::max()) { fail(); return; }
        u32(static_cast<std::uint32_t>(n));
    }

    void raw(const std::uint8_t* p, std::size_t n) {
        if (!need(n) || (!p && n)) { fail(); return; }
        if (n) {
            const std::size_t pos = data_.size();
            data_.resize(pos + n);
            std::memcpy(data_.data() + pos, p, n);
        }
    }

    void zeros(std::size_t n) {
        if (!need(n)) return;
        data_.resize(data_.size() + n, 0u);
    }

    void string(std::string_view s, std::uint32_t limit = max_string_bytes) {
        if (s.size() > limit || !utf8(s)) { fail(); return; }
        count(s.size());
        raw(reinterpret_cast<const std::uint8_t*>(s.data()), s.size());
    }

    void vec2_value(const vec2& v)   { f32(v.x); f32(v.y); }
    void vec3_value(const vec3& v)   { f32(v.x); f32(v.y); f32(v.z); }
    void vec4_value(const vec4& v)   { f32(v.x); f32(v.y); f32(v.z); f32(v.w); }
    void vector(const dvec3& v)      { f64(v.x); f64(v.y); f64(v.z); }
    void transform_value(const transform& v) {
        f64(v.rotation.x); f64(v.rotation.y); f64(v.rotation.z); f64(v.rotation.w);
        vector(v.translation);
        vector(v.scale);
    }

    // Bulk contiguous write for tightly-packed POD vertex/index/key arrays.
    template <class T, class FallbackFn>
    void pod_array(const std::vector<T>& v, FallbackFn&& fallback_elem) {
        static_assert(std::is_trivially_copyable_v<T>, "pod_array requires trivially copyable T");
        count(v.size());
        if (v.empty() || !ok_) return;
        if (host_is_little_endian()) {
            const std::size_t byte_len = v.size() * sizeof(T);
            raw(reinterpret_cast<const std::uint8_t*>(v.data()), byte_len);
        } else {
            for (const auto& elem : v) fallback_elem(elem);
        }
    }
};

class reader {
    const std::uint8_t* data_;
    std::size_t size_;
    std::size_t offset_ = 0;
    bool ok_;

    bool need(std::size_t n) {
        if (!ok_ || n > size_ - offset_) {
            ok_ = false;
            return false;
        }
        return true;
    }

    template <class T>
    T read_le_scalar() {
        if (!need(sizeof(T))) return 0;
        T v = 0;
        if (host_is_little_endian()) {
            std::memcpy(&v, data_ + offset_, sizeof(T));
        } else {
            for (std::size_t i = 0; i < sizeof(T); ++i) {
                v |= static_cast<T>(data_[offset_ + i]) << (i * 8);
            }
        }
        offset_ += sizeof(T);
        return v;
    }

public:
    reader(const std::uint8_t* data, std::size_t size)
        : data_(data), size_(size), ok_(data != nullptr || size == 0) {}

    bool ok() const { return ok_; }
    bool end() const { return ok_ && offset_ == size_; }
    void fail() { ok_ = false; }
    std::size_t remaining() const { return ok_ ? size_ - offset_ : 0; }
    std::size_t position() const { return offset_; }

    std::uint8_t u8()   { if (!need(1)) return 0; return data_[offset_++]; }
    std::uint16_t u16() { return read_le_scalar<std::uint16_t>(); }
    std::uint32_t u32() { return read_le_scalar<std::uint32_t>(); }
    std::int32_t i32()  { const auto v = u32(); std::int32_t out; std::memcpy(&out, &v, 4); return out; }
    std::uint64_t u64() { return read_le_scalar<std::uint64_t>(); }
    float f32()         { const auto b = u32(); float v; std::memcpy(&v, &b, 4); return v; }
    double f64()        { const auto b = u64(); double v; std::memcpy(&v, &b, 8); return v; }

    bool boolean() {
        const auto b = u8();
        if (b > 1) fail();
        return b != 0;
    }

    std::uint32_t count(std::uint32_t limit, std::size_t min_bytes = 0) {
        const auto n = u32();
        if (!ok_ || n > limit || (min_bytes && n > remaining() / min_bytes)) {
            fail();
            return 0;
        }
        return n;
    }

    bool raw(std::uint8_t* p, std::size_t n) {
        if ((!p && n) || !need(n)) { fail(); return false; }
        if (n) std::memcpy(p, data_ + offset_, n);
        offset_ += n;
        return true;
    }

    // Views borrow the original member for the duration of the extension callback.
    reader subreader(std::size_t n) {
        if (!need(n)) return reader(nullptr, 1);
        reader result(n ? data_ + offset_ : nullptr, n);
        offset_ += n;
        return result;
    }

    bool expect_zeros(std::size_t n) {
        if (!need(n)) return false;
        for (std::size_t i = 0; i < n; ++i) {
            if (data_[offset_ + i] != 0) { fail(); return false; }
        }
        offset_ += n;
        return true;
    }

    bool skip(std::size_t n) {
        if (!need(n)) return false;
        offset_ += n;
        return true;
    }

    std::string string(std::uint32_t limit = max_string_bytes) {
        const auto n = count(limit, 1);
        if (!ok_ || !n) return {};
        const std::string_view sv(reinterpret_cast<const char*>(data_ + offset_), n);
        offset_ += n;
        if (!utf8(sv)) { fail(); return {}; }
        return std::string(sv);
    }

    vec2 vec2_value()   { vec2 v; v.x = f32(); v.y = f32(); return v; }
    vec3 vec3_value()   { vec3 v; v.x = f32(); v.y = f32(); v.z = f32(); return v; }
    vec4 vec4_value()   { vec4 v; v.x = f32(); v.y = f32(); v.z = f32(); v.w = f32(); return v; }
    dvec3 vector()      { dvec3 v; v.x = f64(); v.y = f64(); v.z = f64(); return v; }
    transform transform_value() {
        transform v;
        v.rotation.x = f64(); v.rotation.y = f64(); v.rotation.z = f64(); v.rotation.w = f64();
        v.translation = vector();
        v.scale = vector();
        return v;
    }

    // Bulk contiguous read for tightly-packed POD vertex/index/key arrays.
    template <class T, class FallbackFn>
    bool pod_array(std::vector<T>& out, std::uint32_t limit, FallbackFn&& fallback_elem, bool skip_data = false) {
        static_assert(std::is_trivially_copyable_v<T>, "pod_array requires trivially copyable T");
        const auto n = count(limit, sizeof(T));
        if (!ok_) return false;
        if (skip_data) return skip(static_cast<std::size_t>(n) * sizeof(T));
        if (n == 0) { out.clear(); return true; }
        if (host_is_little_endian()) {
            out.resize(n);
            return raw(reinterpret_cast<std::uint8_t*>(out.data()), static_cast<std::size_t>(n) * sizeof(T));
        }
        out.clear();
        out.reserve(n);
        for (std::uint32_t i = 0; i < n && ok_; ++i) {
            out.push_back(fallback_elem());
        }
        return ok_;
    }
};

// Uniform 12-byte member header: [u32 fourcc][u32 version][u32 flags].
struct member_header {
    std::uint32_t magic   = 0;
    std::uint32_t version = 1;
    std::uint32_t flags   = 0;
};

inline void write_member_header(writer& w, std::uint32_t magic, std::uint32_t version,
                                std::uint32_t flags = member_flags::none) {
    w.u32(magic);
    w.u32(version);
    w.u32(flags);
}

inline bool read_member_header(reader& r, std::uint32_t expected_magic, std::uint32_t expected_version,
                               std::uint32_t allowed_flags, member_header& out) {
    out.magic   = r.u32();
    out.version = r.u32();
    out.flags   = r.u32();
    const std::uint32_t valid_mask = allowed_flags | member_flags::has_extensions;
    if (!r.ok() || out.magic != expected_magic || out.version != expected_version ||
        (out.flags & ~valid_mask) != 0u) {
        r.fail();
        return false;
    }
    return true;
}

// Forward-compatible TLV extension block support.
// When a member has (flags & member_flags::has_extensions) set, trailing blocks have format:
//   repeat: [u32 tag][u32 payload_bytes][u8 payload[payload_bytes]] until end of member.
// Non-critical unknown tags (bit 31 == 0) are safely skipped; critical unknown tags fail.
using extension_handler = std::function<bool(std::uint32_t tag, reader& payload)>;

inline void write_extension(writer& w, std::uint32_t tag, const bytes& payload) {
    w.u32(tag);
    w.count(payload.size());
    w.raw(payload.data(), payload.size());
}

inline bool read_extensions(reader& r, const member_header& hdr, const extension_handler& handler = {}) {
    if ((hdr.flags & member_flags::has_extensions) == 0u) {
        return r.end();
    }
    while (r.ok() && r.remaining() > 0) {
        const std::uint32_t tag = r.u32();
        const std::uint32_t len = r.count(static_cast<std::uint32_t>(max_member_bytes), 1);
        if (!r.ok()) return false;
        if (handler) {
            reader sub_r = r.subreader(len);
            if (!sub_r.ok() || !handler(tag, sub_r)) {
                r.fail();
                return false;
            }
        } else {
            if ((tag & extension_flags::critical_bit) != 0u) {
                r.fail();
                return false;
            }
            if (!r.skip(len)) return false;
        }
    }
    return r.end();
}

inline void write_range(writer& w, const range& r) {
    w.string(r.name, max_name_bytes);
    w.u64(r.offset);
    w.u64(r.stored_size);
    w.u64(r.uncompressed_size);
    w.u32(r.crc);
    w.u8(r.codec);
    w.zeros(3);
}

inline range read_range(reader& r) {
    range v;
    v.name              = r.string(max_name_bytes);
    v.offset            = r.u64();
    v.stored_size       = r.u64();
    v.uncompressed_size = r.u64();
    v.crc               = r.u32();
    v.codec             = r.u8();
    r.expect_zeros(3);
    return v;
}

inline bool finish(writer& w, bytes& data, std::string& error) {
    if (!w.ok()) {
        data.clear();
        return failure(error, "V3D field or member size exceeded, or invalid UTF-8");
    }
    error.clear();
    return true;
}

template <class T, class Fn>
inline void write_array(writer& w, const std::vector<T>& v, Fn&& fn) {
    w.count(v.size());
    for (const auto& x : v) fn(x);
}

template <class T, class Fn>
inline bool read_array(reader& r, std::vector<T>& v, std::uint32_t limit, std::size_t width,
                       Fn&& fn, bool skip = false) {
    const auto n = r.count(limit, width);
    if (!r.ok()) return false;
    if (skip) return r.skip(static_cast<std::size_t>(n) * width);
    v.reserve(n);
    for (std::uint32_t i = 0; i < n && r.ok(); ++i) {
        v.push_back(fn());
    }
    return r.ok();
}

template <class T>
inline bool all_finite(const std::vector<T>& values) {
    for (const auto& v : values) {
        if (!finite(v)) return false;
    }
    return true;
}

inline bool valid_range(const range& r) {
    return valid_name(r.name) && r.codec <= 1 &&
           r.stored_size > 0 && r.uncompressed_size > 0 &&
           r.uncompressed_size <= max_member_bytes &&
           r.stored_size <= max_member_bytes &&
           (r.codec != 0 || r.stored_size == r.uncompressed_size) &&
           r.offset <= std::numeric_limits<std::uint64_t>::max() - r.stored_size;
}

// Reusable mip chain validator/encoder/decoder to avoid duplicating primary & alt mip code.
inline bool validate_mip_chain(const std::vector<mip>& mips, texture_format fmt,
                               std::uint32_t base_w, std::uint32_t base_h, std::uint32_t layers) {
    std::uint32_t w = base_w, h = base_h;
    for (const auto& m : mips) {
        std::uint64_t expected = 0;
        if (m.width != w || m.height != h || m.layers != layers ||
            m.bytes.empty() || m.bytes.size() > limits::max_texture_mip_bytes ||
            !texture_mip_bytes(fmt, w, h, layers, expected) || m.bytes.size() != expected) {
            return false;
        }
        w = std::max(1u, w >> 1);
        h = std::max(1u, h >> 1);
    }
    return true;
}

inline void write_mip_chain(writer& w, const std::vector<mip>& mips) {
    w.count(mips.size());
    for (const auto& m : mips) {
        w.u32(m.width);
        w.u32(m.height);
        w.u32(m.layers);
        w.count(m.bytes.size());
        w.raw(m.bytes.data(), m.bytes.size());
    }
}

inline bool read_mip_chain(reader& r, std::vector<mip>& out_mips, texture_format fmt,
                           std::uint32_t base_w, std::uint32_t base_h, std::uint32_t layers,
                           std::uint32_t nm, std::uint32_t max_resolution) {
    if (!r.ok() || nm == 0) {
        r.fail();
        return false;
    }
    out_mips.reserve(nm);
    std::uint32_t w = base_w, h = base_h;
    for (std::uint32_t i = 0; i < nm && r.ok(); ++i) {
        mip m;
        m.width  = r.u32();
        m.height = r.u32();
        m.layers = r.u32();
        const auto n = r.count(static_cast<std::uint32_t>(limits::max_texture_mip_bytes), 1);
        std::uint64_t expected = 0;
        if (!r.ok() || m.width != w || m.height != h || m.layers != layers || !n ||
            !texture_mip_bytes(fmt, w, h, layers, expected) || n != expected) {
            r.fail();
            return false;
        }
        w = std::max(1u, w >> 1);
        h = std::max(1u, h >> 1);
        if (max_resolution && (m.width > max_resolution || m.height > max_resolution) && i + 1 < nm) {
            r.skip(n);
            continue;
        }
        m.bytes.resize(n);
        r.raw(m.bytes.data(), n);
        out_mips.push_back(std::move(m));
    }
    return r.ok();
}

} // namespace detail

// ============================================================================
// 6. Member Validation & Codecs (Mesh, Skin, Material, Texture, Animation, Manifest)
// ============================================================================

inline bool validate(const mesh& m, std::string& error) {
    if (m.mesh_index < 0 || m.name.size() > max_name_bytes ||
        m.primitives.empty() || m.primitives.size() > limits::max_primitives ||
        m.additional_transforms.size() > limits::max_transforms) {
        return detail::failure(error, "Invalid mesh id, name or collection count");
    }
    if (!detail::all_finite(m.additional_transforms)) {
        return detail::failure(error, "Invalid mesh transform");
    }
    for (const auto& p : m.primitives) {
        const auto n = p.positions.size();
        if (!n || n > limits::max_vertices || p.indices.size() > limits::max_indices ||
            (p.has_indices && p.indices.empty()) ||
            p.uvs.size() > limits::max_uv_sets ||
            p.joints.size() > limits::max_skin_sets ||
            p.weights.size() != p.joints.size() ||
            p.morph_targets.size() > limits::max_morph_targets ||
            p.bone_map.size() > limits::max_bones ||
            p.weight_maps.size() > limits::max_weight_maps ||
            p.mode < 0 || p.mode > 6 || p.material_id < -1 ||
            (p.has_material && p.material_id < 0)) {
            return detail::failure(error, "Invalid primitive counts, mode or material reference");
        }
        if (!detail::all_finite(p.positions) || !detail::all_finite(p.normals) ||
            !detail::all_finite(p.tangents) || !detail::all_finite(p.colors)) {
            return detail::failure(error, "Non-finite vertex data");
        }
        if ((!p.normals.empty() && p.normals.size() != n) ||
            (!p.tangents.empty() && p.tangents.size() != n) ||
            (!p.colors.empty() && p.colors.size() != n)) {
            return detail::failure(error, "Mismatched vertex stream lengths");
        }
        for (auto idx : p.indices) {
            if (idx >= n) return detail::failure(error, "Vertex index is outside the position stream");
        }
        for (const auto& uv : p.uvs) {
            if (uv.size() != n || !detail::all_finite(uv)) {
                return detail::failure(error, "Invalid UV stream");
            }
        }
        for (std::size_t i = 0; i < p.joints.size(); ++i) {
            if (p.joints[i].size() != n || p.weights[i].size() != n || !detail::all_finite(p.weights[i])) {
                return detail::failure(error, "Invalid skin vertex stream");
            }
        }
        for (const auto& mt : p.morph_targets) {
            if ((!mt.positions.empty() && mt.positions.size() != n) ||
                (!mt.normals.empty() && mt.normals.size() != n) ||
                !detail::all_finite(mt.positions) || !detail::all_finite(mt.normals)) {
                return detail::failure(error, "Invalid morph vertex stream");
            }
        }
        for (const auto& b : p.bone_map) {
            if (b.first < 0 || !detail::valid_name(b.second)) {
                return detail::failure(error, "Invalid primitive bone map");
            }
        }
        for (const auto& wm : p.weight_maps) {
            if (!detail::valid_name(wm.first) || wm.second.size() != n) {
                return detail::failure(error, "Invalid weight map");
            }
            for (float f : wm.second) {
                if (!std::isfinite(f)) return detail::failure(error, "Non-finite weight map");
            }
        }
    }
    error.clear();
    return true;
}

inline bool encode(const mesh& m, bytes& out, std::string& error) {
    out.clear();
    if (!validate(m, error)) return false;

    std::size_t est = 64 + m.name.size() + m.additional_transforms.size() * 80;
    for (const auto& p : m.primitives) {
        est += 64 + p.positions.size() * 12 + p.normals.size() * 12 + p.tangents.size() * 16
             + p.indices.size() * 4 + p.colors.size() * 16;
        for (const auto& uv : p.uvs) est += uv.size() * 8;
        for (const auto& j : p.joints) est += j.size() * 8;
        for (const auto& wt : p.weights) est += wt.size() * 16;
    }

    detail::writer w(out, max_member_bytes, est);
    detail::write_member_header(w, member_magic::mesh, member_version::mesh);
    w.i32(m.mesh_index);
    w.string(m.name, max_name_bytes);
    w.u8(m.has_normals);
    w.u8(m.has_tangents);
    w.u8(m.has_uv);
    w.u8(m.has_vertex_colors);
    detail::write_array(w, m.additional_transforms, [&](const transform& t) { w.transform_value(t); });
    w.count(m.primitives.size());
    for (const auto& p : m.primitives) {
        w.pod_array(p.positions, [&](const vec3& v) { w.vec3_value(v); });
        w.pod_array(p.normals,   [&](const vec3& v) { w.vec3_value(v); });
        w.pod_array(p.tangents,  [&](const vec4& v) { w.vec4_value(v); });
        w.count(p.uvs.size());
        for (const auto& uv : p.uvs) w.pod_array(uv, [&](const vec2& v) { w.vec2_value(v); });
        w.pod_array(p.indices, [&](std::uint32_t i) { w.u32(i); });
        w.count(p.joints.size());
        for (const auto& set : p.joints) {
            w.pod_array(set, [&](const joint4& v) { w.u16(v.x); w.u16(v.y); w.u16(v.z); w.u16(v.w); });
        }
        w.count(p.weights.size());
        for (const auto& set : p.weights) {
            w.pod_array(set, [&](const vec4& v) { w.vec4_value(v); });
        }
        w.pod_array(p.colors, [&](const vec4& v) { w.vec4_value(v); });
        w.count(p.morph_targets.size());
        for (const auto& mt : p.morph_targets) {
            w.string(mt.name, max_name_bytes);
            w.pod_array(mt.positions, [&](const vec3& v) { w.vec3_value(v); });
            w.pod_array(mt.normals,   [&](const vec3& v) { w.vec3_value(v); });
        }
        w.count(p.bone_map.size());
        for (const auto& b : p.bone_map) {
            w.i32(b.first);
            w.string(b.second, max_name_bytes);
        }
        w.count(p.weight_maps.size());
        for (const auto& wm : p.weight_maps) {
            w.string(wm.first, max_name_bytes);
            w.pod_array(wm.second, [&](float f) { w.f32(f); });
        }
        w.string(p.material_name, max_name_bytes);
        w.i32(p.material_id);
        w.i32(p.mode);
        w.u8(p.has_material);
        w.u8(p.high_precision_uvs);
        w.u8(p.high_precision_weights);
        w.u8(p.disable_shadows);
        w.u8(p.has_indices);
        w.zeros(3);
    }
    return detail::finish(w, out, error);
}

inline bool decode(const std::uint8_t* data, std::size_t size, mesh& out, std::string& error,
                   bool dependencies_only = false) {
    if (size > max_member_bytes) return detail::failure(error, "Mesh exceeds member limit");
    detail::reader r(data, size);
    detail::member_header hdr;
    if (!detail::read_member_header(r, member_magic::mesh, member_version::mesh, member_flags::none, hdr)) {
        return detail::failure(error, "Unsupported mesh magic/version");
    }
    mesh m;
    m.mesh_index        = r.i32();
    m.name              = r.string(max_name_bytes);
    m.has_normals       = r.boolean();
    m.has_tangents      = r.boolean();
    m.has_uv            = r.boolean();
    m.has_vertex_colors = r.boolean();
    detail::read_array(r, m.additional_transforms, limits::max_transforms, 80,
                       [&]() { return r.transform_value(); }, dependencies_only);
    // An empty primitive still has eleven stream counts and twenty bytes of material/flag fields.
    const auto np = r.count(limits::max_primitives, 64);
    m.primitives.reserve(np);
    for (std::uint32_t i = 0; i < np && r.ok(); ++i) {
        primitive p;
        r.pod_array(p.positions, limits::max_vertices, [&]() { return r.vec3_value(); }, dependencies_only);
        r.pod_array(p.normals,   limits::max_vertices, [&]() { return r.vec3_value(); }, dependencies_only);
        r.pod_array(p.tangents,  limits::max_vertices, [&]() { return r.vec4_value(); }, dependencies_only);
        const auto nuv = r.count(limits::max_uv_sets, 4);
        p.uvs.resize(nuv);
        for (auto& uv : p.uvs) {
            r.pod_array(uv, limits::max_vertices, [&]() { return r.vec2_value(); }, dependencies_only);
        }
        r.pod_array(p.indices, limits::max_indices, [&]() { return r.u32(); }, dependencies_only);
        const auto nj = r.count(limits::max_skin_sets, 4);
        p.joints.resize(nj);
        for (auto& set : p.joints) {
            r.pod_array(set, limits::max_vertices, [&]() {
                joint4 v; v.x = r.u16(); v.y = r.u16(); v.z = r.u16(); v.w = r.u16(); return v;
            }, dependencies_only);
        }
        const auto nw = r.count(limits::max_skin_sets, 4);
        p.weights.resize(nw);
        for (auto& set : p.weights) {
            r.pod_array(set, limits::max_vertices, [&]() { return r.vec4_value(); }, dependencies_only);
        }
        r.pod_array(p.colors, limits::max_vertices, [&]() { return r.vec4_value(); }, dependencies_only);
        const auto nmt = r.count(limits::max_morph_targets, 12);
        p.morph_targets.reserve(nmt);
        for (std::uint32_t j = 0; j < nmt && r.ok(); ++j) {
            morph_target mt;
            mt.name = r.string(max_name_bytes);
            r.pod_array(mt.positions, limits::max_vertices, [&]() { return r.vec3_value(); }, dependencies_only);
            r.pod_array(mt.normals,   limits::max_vertices, [&]() { return r.vec3_value(); }, dependencies_only);
            p.morph_targets.push_back(std::move(mt));
        }
        const auto nb = r.count(limits::max_bones, 8);
        for (std::uint32_t j = 0; j < nb && r.ok(); ++j) {
            const auto key = r.i32();
            auto name = r.string(max_name_bytes);
            if (key < 0 || !detail::valid_name(name) || !p.bone_map.emplace(key, std::move(name)).second) {
                r.fail();
            }
        }
        const auto nwm = r.count(limits::max_weight_maps, 8);
        for (std::uint32_t j = 0; j < nwm && r.ok(); ++j) {
            auto key = r.string(max_name_bytes);
            std::vector<float> values;
            r.pod_array(values, limits::max_vertices, [&]() { return r.f32(); }, dependencies_only);
            if (!detail::valid_name(key) || !p.weight_maps.emplace(std::move(key), std::move(values)).second) {
                r.fail();
            }
        }
        p.material_name          = r.string(max_name_bytes);
        p.material_id            = r.i32();
        p.mode                   = r.i32();
        p.has_material           = r.boolean();
        p.high_precision_uvs     = r.boolean();
        p.high_precision_weights = r.boolean();
        p.disable_shadows        = r.boolean();
        p.has_indices            = r.boolean();
        r.expect_zeros(3);
        if (p.material_id < -1 || (p.has_material && p.material_id < 0) || p.mode < 0 || p.mode > 6 || nj != nw) {
            r.fail();
        }
        m.primitives.push_back(std::move(p));
    }
    if (!detail::read_extensions(r, hdr) || m.mesh_index < 0 || m.primitives.empty()) {
        return detail::failure(error, "Malformed or truncated mesh member");
    }
    if (!dependencies_only && !validate(m, error)) return false;
    out = std::move(m);
    error.clear();
    return true;
}

inline bool validate(const skin& s, std::string& error) {
    if (s.skin_index < 0 || s.bones.empty() ||
        s.bones.size() > limits::max_bones || s.joint_bone_map.size() > limits::max_bones) {
        return detail::failure(error, "Invalid skin id/count");
    }
    std::unordered_set<std::string_view> names;
    names.reserve(s.bones.size());
    for (std::size_t i = 0; i < s.bones.size(); ++i) {
        const auto& b = s.bones[i];
        if (!detail::valid_name(b.name) || b.parent_index < -1 ||
            b.parent_index >= static_cast<std::int64_t>(i) ||
            !finite(b.local_transform) || !names.emplace(b.name).second) {
            return detail::failure(error, "Invalid or duplicate bone/hierarchy/transform");
        }
    }
    for (const auto& j : s.joint_bone_map) {
        if (j.first < 0 || names.find(j.second) == names.end()) {
            return detail::failure(error, "Joint map references unknown bone");
        }
    }
    error.clear();
    return true;
}

inline bool encode(const skin& s, bytes& out, std::string& error) {
    out.clear();
    if (!validate(s, error)) return false;
    const std::size_t est = 32 + s.bones.size() * 100 + s.joint_bone_map.size() * 24;
    detail::writer w(out, max_member_bytes, est);
    detail::write_member_header(w, member_magic::skin, member_version::skin);
    w.i32(s.skin_index);
    w.count(s.bones.size());
    for (const auto& b : s.bones) {
        w.string(b.name, max_name_bytes);
        w.i32(b.parent_index);
        w.transform_value(b.local_transform);
    }
    w.count(s.joint_bone_map.size());
    for (const auto& j : s.joint_bone_map) {
        w.i32(j.first);
        w.string(j.second, max_name_bytes);
    }
    return detail::finish(w, out, error);
}

inline bool decode(const std::uint8_t* data, std::size_t size, skin& out, std::string& error) {
    if (size > max_member_bytes) return detail::failure(error, "Skin exceeds member limit");
    detail::reader r(data, size);
    detail::member_header hdr;
    if (!detail::read_member_header(r, member_magic::skin, member_version::skin, member_flags::none, hdr)) {
        return detail::failure(error, "Unsupported skin magic/version");
    }
    skin s;
    s.skin_index = r.i32();
    const auto nb = r.count(limits::max_bones, 88);
    s.bones.reserve(nb);
    for (std::uint32_t i = 0; i < nb && r.ok(); ++i) {
        bone b;
        b.name            = r.string(max_name_bytes);
        b.parent_index    = r.i32();
        b.local_transform = r.transform_value();
        s.bones.push_back(std::move(b));
    }
    const auto nj = r.count(limits::max_bones, 8);
    for (std::uint32_t i = 0; i < nj && r.ok(); ++i) {
        const auto k = r.i32();
        auto v = r.string(max_name_bytes);
        if (!s.joint_bone_map.emplace(k, std::move(v)).second) r.fail();
    }
    if (!detail::read_extensions(r, hdr)) return detail::failure(error, "Malformed or truncated skin member");
    if (!validate(s, error)) return false;
    out = std::move(s);
    error.clear();
    return true;
}

inline bool validate(const material& m, std::string& error) {
    if (m.material_id < 0 || !detail::valid_name(m.name) || m.material_type > 5 ||
        m.scalars.size() > limits::max_material_params ||
        m.vectors.size() > limits::max_material_params ||
        m.textures.size() > limits::max_material_params) {
        return detail::failure(error, "Invalid material id/name/type/count");
    }
    std::unordered_set<std::string_view> names;
    names.reserve(std::max({m.scalars.size(), m.vectors.size(), m.textures.size()}));
    for (const auto& p : m.scalars) {
        if (!detail::valid_name(p.name) || !std::isfinite(p.value) || !names.emplace(p.name).second) {
            return detail::failure(error, "Invalid or duplicate scalar parameter");
        }
    }
    names.clear();
    for (const auto& p : m.vectors) {
        if (!detail::valid_name(p.name) || !finite(p.value) || !names.emplace(p.name).second) {
            return detail::failure(error, "Invalid or duplicate vector parameter");
        }
    }
    names.clear();
    for (const auto& p : m.textures) {
        if (!detail::valid_name(p.name) || p.texture_id < 0 || !names.emplace(p.name).second) {
            return detail::failure(error, "Invalid or duplicate texture parameter");
        }
    }
    error.clear();
    return true;
}

inline bool encode(const material& m, bytes& out, std::string& error) {
    out.clear();
    if (!validate(m, error)) return false;
    const std::size_t est = 64 + m.name.size() + m.base_material_path.size()
        + m.scalars.size() * 24 + m.vectors.size() * 36 + m.textures.size() * 24;
    detail::writer w(out, max_member_bytes, est);
    detail::write_member_header(w, member_magic::material, member_version::material);
    w.i32(m.material_id);
    w.string(m.name, max_name_bytes);
    w.string(m.base_material_path);
    w.u8(m.material_type);
    w.u8(m.unlit);
    w.zeros(2);
    w.count(m.scalars.size());
    for (const auto& p : m.scalars)  { w.string(p.name, max_name_bytes); w.f32(p.value); }
    w.count(m.vectors.size());
    for (const auto& p : m.vectors)  { w.string(p.name, max_name_bytes); w.vec4_value(p.value); }
    w.count(m.textures.size());
    for (const auto& p : m.textures) { w.string(p.name, max_name_bytes); w.i32(p.texture_id); }
    return detail::finish(w, out, error);
}

inline bool decode(const std::uint8_t* data, std::size_t size, material& out, std::string& error) {
    if (size > max_member_bytes) return detail::failure(error, "Material exceeds member limit");
    detail::reader r(data, size);
    detail::member_header hdr;
    if (!detail::read_member_header(r, member_magic::material, member_version::material, member_flags::none, hdr)) {
        return detail::failure(error, "Unsupported material magic/version");
    }
    material m;
    m.material_id        = r.i32();
    m.name               = r.string(max_name_bytes);
    m.base_material_path = r.string();
    m.material_type      = r.u8();
    m.unlit              = r.boolean();
    r.expect_zeros(2);
    const auto ns = r.count(limits::max_material_params, 8);
    m.scalars.reserve(ns);
    for (std::uint32_t i = 0; i < ns && r.ok(); ++i) {
        scalar_parameter p; p.name = r.string(max_name_bytes); p.value = r.f32();
        m.scalars.push_back(std::move(p));
    }
    const auto nv = r.count(limits::max_material_params, 20);
    m.vectors.reserve(nv);
    for (std::uint32_t i = 0; i < nv && r.ok(); ++i) {
        vector_parameter p; p.name = r.string(max_name_bytes); p.value = r.vec4_value();
        m.vectors.push_back(std::move(p));
    }
    const auto nt = r.count(limits::max_material_params, 8);
    m.textures.reserve(nt);
    for (std::uint32_t i = 0; i < nt && r.ok(); ++i) {
        texture_parameter p; p.name = r.string(max_name_bytes); p.texture_id = r.i32();
        m.textures.push_back(std::move(p));
    }
    if (!detail::read_extensions(r, hdr)) return detail::failure(error, "Malformed or truncated material member");
    if (!validate(m, error)) return false;
    out = std::move(m);
    error.clear();
    return true;
}

inline bool validate(const texture& t, std::string& error) {
    if (t.texture_id < 0 || !detail::valid_name(t.name) ||
        !t.width || !t.height || t.width > limits::max_texture_dim || t.height > limits::max_texture_dim ||
        !t.layers || t.layers > max_texture_layers || (!t.is_array && t.layers != 1) ||
        t.address_x > 2 || t.address_y > 2 || t.filter > 3 ||
        t.mips.empty() || t.mips.size() > limits::max_texture_mips) {
        return detail::failure(error, "Invalid texture id/name/dimensions/sampler/mip count");
    }
    if (!detail::validate_mip_chain(t.mips, t.pixel_format, t.width, t.height, t.layers)) {
        return detail::failure(error, "Invalid texture format or mip byte layout");
    }
    if (t.alt_pixel_format != texture_format::unknown || !t.alt_mips.empty()) {
        if (t.alt_pixel_format == texture_format::unknown || t.alt_mips.size() != t.mips.size()) {
            return detail::failure(error, "Invalid alternate texture format or mip count");
        }
        if (!detail::validate_mip_chain(t.alt_mips, t.alt_pixel_format, t.width, t.height, t.layers)) {
            return detail::failure(error, "Invalid alternate texture format or mip byte layout");
        }
    }
    error.clear();
    return true;
}

inline bool encode(const texture& t, bytes& out, std::string& error) {
    out.clear();
    if (!validate(t, error)) return false;
    const bool has_alt = (t.alt_pixel_format != texture_format::unknown && !t.alt_mips.empty());

    std::size_t est = 64 + t.name.size();
    for (const auto& m : t.mips) est += 16 + m.bytes.size();
    if (has_alt) {
        est += 8;
        for (const auto& m : t.alt_mips) est += 16 + m.bytes.size();
    }

    detail::writer w(out, max_member_bytes, est);
    detail::write_member_header(w, member_magic::texture, member_version::texture,
                                has_alt ? texture_flags::has_alt_mips : member_flags::none);
    w.i32(t.texture_id);
    w.string(t.name, max_name_bytes);
    w.u32(t.width);
    w.u32(t.height);
    w.u32(static_cast<std::uint32_t>(t.pixel_format));
    w.u32(t.layers);
    w.u8(t.address_x);
    w.u8(t.address_y);
    w.u8(t.filter);
    w.u8(t.lod_group);
    w.u8(t.srgb);
    w.u8(t.is_array);
    w.zeros(2);
    detail::write_mip_chain(w, t.mips);
    if (has_alt) {
        w.u32(static_cast<std::uint32_t>(t.alt_pixel_format));
        detail::write_mip_chain(w, t.alt_mips);
    }
    return detail::finish(w, out, error);
}

inline bool decode(const std::uint8_t* data, std::size_t size, texture& out, std::string& error,
                   std::uint32_t max_resolution = 0) {
    if (size > max_member_bytes) return detail::failure(error, "Texture exceeds member limit");
    detail::reader r(data, size);
    detail::member_header hdr;
    if (!detail::read_member_header(r, member_magic::texture, member_version::texture,
                                    texture_flags::has_alt_mips, hdr)) {
        return detail::failure(error, "Unsupported texture magic/version");
    }
    texture t;
    t.texture_id   = r.i32();
    t.name         = r.string(max_name_bytes);
    t.width        = r.u32();
    t.height       = r.u32();
    t.pixel_format = static_cast<texture_format>(r.u32());
    t.layers       = r.u32();
    t.address_x    = r.u8();
    t.address_y    = r.u8();
    t.filter       = r.u8();
    t.lod_group    = r.u8();
    t.srgb         = r.boolean();
    t.is_array     = r.boolean();
    r.expect_zeros(2);
    if (!t.width || !t.height || t.width > limits::max_texture_dim || t.height > limits::max_texture_dim ||
        !t.layers || t.layers > max_texture_layers || (!t.is_array && t.layers != 1)) {
        r.fail();
    }
    const std::uint32_t base_w = t.width, base_h = t.height;
    const auto mip_count = r.count(limits::max_texture_mips, 16);
    if (!detail::read_mip_chain(r, t.mips, t.pixel_format, base_w, base_h,
                                t.layers, mip_count, max_resolution)) {
        return detail::failure(error, "Invalid primary texture mip chain");
    }
    if ((hdr.flags & texture_flags::has_alt_mips) != 0u) {
        t.alt_pixel_format = static_cast<texture_format>(r.u32());
        const auto alt_count = r.count(limits::max_texture_mips, 16);
        if (alt_count != mip_count ||
            !detail::read_mip_chain(r, t.alt_mips, t.alt_pixel_format, base_w, base_h,
                                    t.layers, alt_count, max_resolution)) {
            return detail::failure(error, "Invalid alternate texture mip chain");
        }
    }
    if (!detail::read_extensions(r, hdr) || t.mips.empty()) {
        return detail::failure(error, "Malformed or truncated texture member");
    }
    t.width  = t.mips.front().width;
    t.height = t.mips.front().height;
    if (!validate(t, error)) return false;
    out = std::move(t);
    error.clear();
    return true;
}

inline bool validate(const animation& a, std::string& error) {
    if (a.animation_id < 0 || a.skin_index < 0 || !detail::valid_name(a.name) ||
        !std::isfinite(a.duration) || a.duration <= 0 ||
        !std::isfinite(a.frames_per_second) || a.frames_per_second <= 0 || a.frames_per_second > 240 ||
        !a.frame_count || a.frame_count > limits::max_animation_frames ||
        a.tracks.size() > limits::max_animation_tracks ||
        a.morph_curves.size() > limits::max_animation_curves ||
        (a.tracks.empty() && a.morph_curves.empty())) {
        return detail::failure(error, "Invalid animation identity, timing or track count");
    }
    if (std::abs(double(a.frame_count) - std::max(1.0, std::round(double(a.duration) * a.frames_per_second))) > 1.0) {
        return detail::failure(error, "Animation frame count disagrees with timing");
    }
    std::unordered_set<std::string_view> names;
    names.reserve(std::max(a.tracks.size(), a.morph_curves.size()));
    std::uint64_t total = 0;
    const auto count_ok = [&](std::size_t n) {
        total += n;
        return (n == 1 || n == a.frame_count) && total <= limits::max_animation_keys;
    };
    for (const auto& t : a.tracks) {
        if (!detail::valid_name(t.bone_name) || !names.emplace(t.bone_name).second ||
            !count_ok(t.positions.size()) || !count_ok(t.rotations.size()) || !count_ok(t.scales.size()) ||
            !detail::all_finite(t.positions) || !detail::all_finite(t.rotations) || !detail::all_finite(t.scales)) {
            return detail::failure(error, "Invalid animation bone track");
        }
        for (const auto& q : t.rotations) {
            const double norm = double(q.x) * q.x + double(q.y) * q.y + double(q.z) * q.z + double(q.w) * q.w;
            if (std::abs(norm - 1.0) > 0.02) {
                return detail::failure(error, "Non-unit animation quaternion");
            }
        }
    }
    names.clear();
    for (const auto& c : a.morph_curves) {
        total += c.keys.size();
        if (!detail::valid_name(c.name) || !names.emplace(c.name).second ||
            c.keys.empty() || c.keys.size() > limits::max_animation_frames || total > limits::max_animation_keys) {
            return detail::failure(error, "Invalid animation curve");
        }
        float previous = -1.0f;
        for (const auto& k : c.keys) {
            if (!finite(k) || k.x < 0 || k.x > a.duration + 0.0001f || k.x <= previous) {
                return detail::failure(error, "Invalid animation curve time");
            }
            previous = k.x;
        }
    }
    error.clear();
    return true;
}

inline bool encode(const animation& a, bytes& out, std::string& error) {
    out.clear();
    if (!validate(a, error)) return false;

    std::size_t est = 64 + a.name.size();
    for (const auto& t : a.tracks) {
        est += 24 + t.bone_name.size() + t.positions.size() * 12 + t.rotations.size() * 16 + t.scales.size() * 12;
    }
    for (const auto& c : a.morph_curves) {
        est += 12 + c.name.size() + c.keys.size() * 8;
    }

    detail::writer w(out, max_member_bytes, est);
    detail::write_member_header(w, member_magic::animation, member_version::animation);
    w.i32(a.animation_id);
    w.i32(a.skin_index);
    w.string(a.name, max_name_bytes);
    w.f32(a.duration);
    w.f32(a.frames_per_second);
    w.u32(a.frame_count);
    w.count(a.tracks.size());
    for (const auto& t : a.tracks) {
        w.string(t.bone_name, max_name_bytes);
        w.pod_array(t.positions, [&](const vec3& v) { w.vec3_value(v); });
        w.pod_array(t.rotations, [&](const vec4& v) { w.vec4_value(v); });
        w.pod_array(t.scales,    [&](const vec3& v) { w.vec3_value(v); });
    }
    w.count(a.morph_curves.size());
    for (const auto& c : a.morph_curves) {
        w.string(c.name, max_name_bytes);
        w.pod_array(c.keys, [&](const vec2& v) { w.vec2_value(v); });
    }
    return detail::finish(w, out, error);
}

inline bool decode(const std::uint8_t* data, std::size_t size, animation& out, std::string& error) {
    if (size > max_member_bytes) return detail::failure(error, "Animation exceeds member limit");
    detail::reader r(data, size);
    detail::member_header hdr;
    if (!detail::read_member_header(r, member_magic::animation, member_version::animation, member_flags::none, hdr)) {
        return detail::failure(error, "Unsupported animation magic/version");
    }
    animation a;
    a.animation_id      = r.i32();
    a.skin_index        = r.i32();
    a.name              = r.string(max_name_bytes);
    a.duration          = r.f32();
    a.frames_per_second = r.f32();
    a.frame_count       = r.u32();

    const auto nt = r.count(limits::max_animation_tracks, 16);
    a.tracks.reserve(nt);
    std::uint64_t total = 0;
    const auto read_keys = [&](auto& keys, auto fallback_fn) {
        if (!r.pod_array(keys, limits::max_animation_frames, fallback_fn)) return;
        total += keys.size();
        if (total > limits::max_animation_keys || (keys.size() != 1 && keys.size() != a.frame_count)) {
            r.fail();
        }
    };
    for (std::uint32_t i = 0; i < nt && r.ok(); ++i) {
        animation_track t;
        t.bone_name = r.string(max_name_bytes);
        read_keys(t.positions, [&]() { return r.vec3_value(); });
        read_keys(t.rotations, [&]() { return r.vec4_value(); });
        read_keys(t.scales,    [&]() { return r.vec3_value(); });
        a.tracks.push_back(std::move(t));
    }
    const auto nc = r.count(limits::max_animation_curves, 8);
    a.morph_curves.reserve(nc);
    for (std::uint32_t i = 0; i < nc && r.ok(); ++i) {
        animation_curve c;
        c.name = r.string(max_name_bytes);
        if (!r.pod_array(c.keys, limits::max_animation_frames, [&]() { return r.vec2_value(); })) break;
        total += c.keys.size();
        if (total > limits::max_animation_keys) { r.fail(); break; }
        a.morph_curves.push_back(std::move(c));
    }
    if (!detail::read_extensions(r, hdr)) return detail::failure(error, "Malformed or truncated animation member");
    if (!validate(a, error)) return false;
    out = std::move(a);
    error.clear();
    return true;
}

inline bool validate(const manifest& m, std::string& error) {
    if (m.animation_ranges.size() > limits::max_manifest_anims) {
        return detail::failure(error, "Manifest animation limit exceeded");
    }
    for (const auto* map : {&m.mesh_ranges, &m.skin_ranges, &m.material_ranges, &m.texture_ranges, &m.animation_ranges}) {
        if (map->size() > limits::max_manifest_entries) {
            return detail::failure(error, "Manifest range limit exceeded");
        }
        for (const auto& p : *map) {
            if (p.first < 0 || !detail::valid_range(p.second)) {
                return detail::failure(error, "Invalid manifest range");
            }
        }
    }
    if (m.mesh_names.size() > limits::max_manifest_entries) {
        return detail::failure(error, "Manifest name limit exceeded");
    }
    for (const auto& p : m.mesh_names) {
        if (p.first < 0 || !detail::valid_name(p.second)) {
            return detail::failure(error, "Invalid manifest mesh name");
        }
    }
    error.clear();
    return true;
}

inline bool encode(const manifest& m, bytes& out, std::string& error) {
    out.clear();
    if (!validate(m, error)) return false;
    const std::size_t est = 64
        + (m.mesh_ranges.size() + m.skin_ranges.size() + m.material_ranges.size()
           + m.texture_ranges.size() + m.animation_ranges.size()) * 72
        + m.mesh_names.size() * 32;
    detail::writer w(out, max_member_bytes, est);
    detail::write_member_header(w, member_magic::manifest, member_version::manifest);
    for (const auto* map : {&m.mesh_ranges, &m.skin_ranges, &m.material_ranges, &m.texture_ranges}) {
        w.count(map->size());
        for (const auto& p : *map) {
            w.i32(p.first);
            detail::write_range(w, p.second);
        }
    }
    w.count(m.mesh_names.size());
    for (const auto& p : m.mesh_names) {
        w.i32(p.first);
        w.string(p.second, max_name_bytes);
    }
    w.count(m.animation_ranges.size());
    for (const auto& p : m.animation_ranges) {
        w.i32(p.first);
        detail::write_range(w, p.second);
    }
    return detail::finish(w, out, error);
}

inline bool decode(const std::uint8_t* data, std::size_t size, manifest& out, std::string& error) {
    if (size > max_member_bytes) return detail::failure(error, "Manifest exceeds member limit");
    detail::reader r(data, size);
    detail::member_header hdr;
    if (!detail::read_member_header(r, member_magic::manifest, member_version::manifest, member_flags::none, hdr)) {
        return detail::failure(error, "Unsupported manifest magic/version");
    }
    manifest m;
    for (auto* map : {&m.mesh_ranges, &m.skin_ranges, &m.material_ranges, &m.texture_ranges}) {
        const auto n = r.count(limits::max_manifest_entries, 40);
        for (std::uint32_t i = 0; i < n && r.ok(); ++i) {
            const auto key = r.i32();
            auto value = detail::read_range(r);
            if (!map->emplace(key, std::move(value)).second) r.fail();
        }
    }
    const auto nn = r.count(limits::max_manifest_entries, 8);
    for (std::uint32_t i = 0; i < nn && r.ok(); ++i) {
        const auto key = r.i32();
        auto value = r.string(max_name_bytes);
        if (!m.mesh_names.emplace(key, std::move(value)).second) r.fail();
    }
    const auto na = r.count(limits::max_manifest_anims, 40);
    for (std::uint32_t i = 0; i < na && r.ok(); ++i) {
        const auto key = r.i32();
        auto value = detail::read_range(r);
        if (!m.animation_ranges.emplace(key, std::move(value)).second) r.fail();
    }
    if (!detail::read_extensions(r, hdr)) return detail::failure(error, "Malformed or truncated manifest member");
    if (!validate(m, error)) return false;
    out = std::move(m);
    error.clear();
    return true;
}

// Convenience overload preserving pointer+length API for memory-mapped callers.
template <class T>
inline bool decode(const bytes& data, T& out, std::string& error) {
    return decode(data.data(), data.size(), out, error);
}

// ============================================================================
// 7. Archive Container, Directory & Scene Metadata API
// ============================================================================

namespace archive_detail {

inline bool fail(std::string& error, const char* text) { error = text; return false; }
inline bool finite_vector(const dvec3& v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }
inline bool positive_size(const dvec3& v) { return finite_vector(v) && v.x >= 0 && v.y >= 0 && v.z >= 0; }
inline bool valid_guid(const guid& v)     { return v[0] || v[1] || v[2] || v[3]; }

inline bool valid_transform(const transform& t) {
    const quat& q = t.rotation;
    const double n = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
    return finite_vector(t.translation) && finite_vector(t.scale) &&
           std::isfinite(n) && std::abs(n - 1.0) <= 1e-4;
}

inline void write_guid(detail::writer& w, const guid& g) { for (auto v : g) w.u32(v); }
inline guid read_guid(detail::reader& r) { guid g{}; for (auto& v : g) v = r.u32(); return g; }

inline void write_summary(detail::writer& w, const model_summary& s) {
    w.i32(s.source_node_count);
    w.i32(s.source_mesh_count);
    w.i32(s.source_material_count);
    w.i32(s.source_texture_count);
    w.vector(s.center);
    w.vector(s.size);
}

inline model_summary read_summary(detail::reader& r) {
    model_summary s;
    s.source_node_count     = r.i32();
    s.source_mesh_count     = r.i32();
    s.source_material_count = r.i32();
    s.source_texture_count  = r.i32();
    s.center                = r.vector();
    s.size                  = r.vector();
    return s;
}

inline bool valid_summary(const model_summary& s) {
    return s.source_node_count >= 0 && s.source_node_count <= static_cast<std::int32_t>(limits::max_scene_nodes) &&
           s.source_mesh_count >= 0 && s.source_mesh_count <= static_cast<std::int32_t>(limits::max_scene_meshes) &&
           s.source_material_count >= 0 && s.source_material_count <= static_cast<std::int32_t>(limits::max_scene_meshes) &&
           s.source_texture_count >= 0 && s.source_texture_count <= static_cast<std::int32_t>(limits::max_scene_meshes) &&
           finite_vector(s.center) && positive_size(s.size);
}

inline bool safe_member_name(std::string_view s) {
    return !s.empty() && s.size() <= max_name_bytes && s.front() != '/' &&
           s.find('\\') == std::string_view::npos &&
           s.find("../") == std::string_view::npos &&
           s.find(':') == std::string_view::npos &&
           s.find('\0') == std::string_view::npos;
}

inline bool suffix(std::string_view s, std::string_view end) {
    return s.size() >= end.size() && s.substr(s.size() - end.size()) == end;
}

inline bool valid_range(const range& r, std::uint64_t end, std::uint64_t limit) {
    return safe_member_name(r.name) &&
           (suffix(r.name, ".dat") || suffix(r.name, ".json") || suffix(r.name, ".wav") || suffix(r.name, ".v3s") || suffix(r.name, ".v3sc")) &&
           r.offset >= archive_header_bytes && (r.offset % archive_alignment) == 0 &&
           r.stored_size > 0 && r.stored_size <= limit &&
           r.uncompressed_size > 0 && r.uncompressed_size <= limit &&
           r.offset <= end && r.stored_size <= end - r.offset &&
           ((r.codec == 0 && r.stored_size == r.uncompressed_size) ||
            (r.codec == 1 && r.stored_size < r.uncompressed_size));
}

inline bool valid_settings(const mesh_settings& s) {
    if (s.colliders.size() > limits::max_colliders || s.lights.size() > limits::max_lights) return false;
    for (const auto& c : s.colliders) {
        if (c.type > 3 || !finite_vector(c.center) || !positive_size(c.size)) return false;
    }
    for (const auto& l : s.lights) {
        if (l.type > 2 || !finite_vector(l.location) || !finite_vector(l.rotation) ||
            !std::isfinite(l.color_r) || !std::isfinite(l.color_g) || !std::isfinite(l.color_b) ||
            !std::isfinite(l.intensity) || !std::isfinite(l.source_radius) ||
            !std::isfinite(l.soft_source_radius) || !std::isfinite(l.attenuation_radius) ||
            !std::isfinite(l.length) || !std::isfinite(l.inner_cone_angle) || !std::isfinite(l.outer_cone_angle) ||
            !std::isfinite(l.source_width) || !std::isfinite(l.source_height) ||
            !std::isfinite(l.barn_door_angle) || !std::isfinite(l.barn_door_length) ||
            l.unit > 4 || l.source_radius < 0 || l.soft_source_radius < 0 ||
            l.attenuation_radius < 0 || l.length < 0 || l.source_width < 0 || l.source_height < 0) {
            return false;
        }
    }
    return true;
}

inline void write_settings(detail::writer& w, const mesh_settings& s) {
    w.u8(s.complex_collision);
    w.u8(s.simple_collision);
    w.u8(s.is_entity);
    w.u8(0);
    w.count(s.colliders.size());
    for (const auto& c : s.colliders) {
        w.u8(c.type);
        w.zeros(3);
        w.vector(c.center);
        w.vector(c.size);
    }
    w.count(s.lights.size());
    for (const auto& l : s.lights) {
        w.u8(l.type);
        w.u8(l.unit);
        w.zeros(2);
        w.vector(l.location);
        w.vector(l.rotation);
        w.f32(l.color_r); w.f32(l.color_g); w.f32(l.color_b);
        w.f32(l.intensity);
        w.f32(l.source_radius);
        w.f32(l.soft_source_radius);
        w.f32(l.attenuation_radius);
        w.f32(l.length);
        w.f32(l.inner_cone_angle); w.f32(l.outer_cone_angle);
        w.f32(l.source_width); w.f32(l.source_height);
        w.f32(l.barn_door_angle); w.f32(l.barn_door_length);
    }
}

inline bool read_settings(detail::reader& r, mesh_settings& s) {
    const auto a = r.u8(), b = r.u8(), c = r.u8(), reserved = r.u8();
    if (!r.ok() || a > 1 || b > 1 || c > 1 || reserved != 0) return false;
    s.complex_collision = a != 0;
    s.simple_collision  = b != 0;
    s.is_entity         = c != 0;

    const auto nc = r.count(limits::max_colliders, 52);
    if (!r.ok()) return false;
    s.colliders.reserve(nc);
    for (std::uint32_t i = 0; i < nc && r.ok(); ++i) {
        collider x;
        x.type = r.u8();
        r.expect_zeros(3);
        x.center = r.vector();
        x.size   = r.vector();
        s.colliders.push_back(std::move(x));
    }

    const auto nl = r.count(limits::max_lights, 108);
    if (!r.ok()) return false;
    s.lights.reserve(nl);
    for (std::uint32_t i = 0; i < nl && r.ok(); ++i) {
        light x;
        x.type = r.u8();
        x.unit = r.u8();
        r.expect_zeros(2);
        x.location           = r.vector();
        x.rotation           = r.vector();
        x.color_r            = r.f32();
        x.color_g            = r.f32();
        x.color_b            = r.f32();
        x.intensity          = r.f32();
        x.source_radius      = r.f32();
        x.soft_source_radius = r.f32();
        x.attenuation_radius = r.f32();
        x.length             = r.f32();
        x.inner_cone_angle   = r.f32();
        x.outer_cone_angle   = r.f32();
        x.source_width       = r.f32();
        x.source_height      = r.f32();
        x.barn_door_angle    = r.f32();
        x.barn_door_length   = r.f32();
        s.lights.push_back(std::move(x));
    }
    return r.ok() && valid_settings(s);
}

inline bool valid_gravity(const gravity_field& g) {
    return g.falloff <= 1 &&
           std::isfinite(g.radius_cm) && g.radius_cm >= 1.0 && g.radius_cm <= 1e8 &&
           std::isfinite(g.strength_cm_per_second_squared) &&
           g.strength_cm_per_second_squared >= 0.0 && g.strength_cm_per_second_squared <= 1e6 &&
           finite_vector(g.local_center) &&
           std::abs(g.local_center.x) <= 1e8 &&
           std::abs(g.local_center.y) <= 1e8 &&
           std::abs(g.local_center.z) <= 1e8;
}

inline bool valid_model(const model_record& m, std::uint64_t end) {
    const std::string prefix = "models/" + guid_digits(m.uuid) + "/";
    const bool subtype =
        (m.model_type == 1 && !m.dynamic_type && !m.item_type && !m.vehicle_type) ||
        (m.model_type == 2 && m.dynamic_type <= 5 &&
         (m.dynamic_type == 5 ? (m.item_type <= 3 && !m.vehicle_type) :
          (m.dynamic_type == 2 ? (m.vehicle_type <= 2 && !m.item_type) :
           (!m.item_type && !m.vehicle_type))));
    return valid_guid(m.uuid) && m.asset_type == 0 &&
           m.model_type >= 1 && m.model_type <= 2 &&
           m.dynamic_type <= 5 && m.item_type <= 3 && m.vehicle_type <= 2 && subtype &&
           !m.name.empty() && !m.display_name.empty() &&
           m.name.size() <= max_name_bytes && m.display_name.size() <= max_name_bytes &&
           valid_gravity(m.gravity) && valid_summary(m.summary) &&
           m.definition_range.name == prefix + "definition.dat" &&
           m.metadata_range.name   == prefix + "metadata.dat" &&
           m.manifest_range.name   == prefix + "manifest.dat" &&
           valid_range(m.definition_range, end, archive_max_directory_bytes) &&
           valid_range(m.metadata_range,   end, archive_max_directory_bytes) &&
           valid_range(m.manifest_range,   end, archive_max_directory_bytes);
}

inline bool valid_sound(const sound_record& s, std::uint64_t end) {
    const std::string prefix = "sounds/" + guid_digits(s.uuid) + "/";
    return valid_guid(s.uuid) && !s.name.empty() && !s.display_name.empty() &&
           s.name.size() <= max_name_bytes && s.display_name.size() <= max_name_bytes &&
           s.definition_range.name == prefix + "definition.json" &&
           s.wave_range.name       == prefix + "audio.wav" &&
           valid_range(s.definition_range, end, archive_max_directory_bytes) &&
           valid_range(s.wave_range,       end, limits::max_wave_bytes);
}

inline void write_model(detail::writer& w, const model_record& m) {
    write_guid(w, m.uuid);
    w.u8(m.asset_type);
    w.u8(m.model_type);
    w.u8(m.dynamic_type);
    w.u8(m.item_type);
    w.u8(m.vehicle_type);
    w.string(m.name, max_name_bytes);
    w.string(m.display_name, max_name_bytes);
    w.u8(m.gravity.enabled);
    w.u8(m.gravity.falloff);
    w.i32(m.gravity.priority);
    w.f64(m.gravity.radius_cm);
    w.f64(m.gravity.strength_cm_per_second_squared);
    w.vector(m.gravity.local_center);
    write_summary(w, m.summary);
    detail::write_range(w, m.definition_range);
    detail::write_range(w, m.metadata_range);
    detail::write_range(w, m.manifest_range);
}

inline bool read_model(detail::reader& r, model_record& m) {
    m.uuid         = read_guid(r);
    m.asset_type   = r.u8();
    m.model_type   = r.u8();
    m.dynamic_type = r.u8();
    m.item_type    = r.u8();
    m.vehicle_type = r.u8();
    m.name         = r.string(max_name_bytes);
    m.display_name = r.string(max_name_bytes);
    const auto enabled = r.u8();
    m.gravity.enabled                        = enabled != 0;
    m.gravity.falloff                        = r.u8();
    m.gravity.priority                       = r.i32();
    m.gravity.radius_cm                      = r.f64();
    m.gravity.strength_cm_per_second_squared = r.f64();
    m.gravity.local_center                   = r.vector();
    m.summary          = read_summary(r);
    m.definition_range = detail::read_range(r);
    m.metadata_range   = detail::read_range(r);
    m.manifest_range   = detail::read_range(r);
    return r.ok() && enabled <= 1;
}

using byte_interval = std::pair<std::uint64_t, std::uint64_t>; // (offset, stored_size)

inline std::vector<byte_interval> root_intervals(const archive_directory& d) {
    std::vector<byte_interval> intervals;
    intervals.reserve(1 + d.script_ranges.size() + d.v3s_script_ranges.size() + 3 * d.models.size() + 2 * d.sounds.size());
    intervals.emplace_back(d.config_range.offset, d.config_range.stored_size);
    for (const auto& r : d.script_ranges) intervals.emplace_back(r.offset, r.stored_size);
    for (const auto& r : d.v3s_script_ranges) intervals.emplace_back(r.offset, r.stored_size);
    for (const auto& m : d.models) {
        intervals.emplace_back(m.definition_range.offset, m.definition_range.stored_size);
        intervals.emplace_back(m.metadata_range.offset, m.metadata_range.stored_size);
        intervals.emplace_back(m.manifest_range.offset, m.manifest_range.stored_size);
    }
    for (const auto& s : d.sounds) {
        intervals.emplace_back(s.definition_range.offset, s.definition_range.stored_size);
        intervals.emplace_back(s.wave_range.offset, s.wave_range.stored_size);
    }
    return intervals;
}

inline std::vector<range> root_ranges(const archive_directory& d) {
    std::vector<range> ranges;
    ranges.reserve(1 + d.script_ranges.size() + d.v3s_script_ranges.size() + 3 * d.models.size() + 2 * d.sounds.size());
    ranges.push_back(d.config_range);
    ranges.insert(ranges.end(), d.script_ranges.begin(), d.script_ranges.end());
    ranges.insert(ranges.end(), d.v3s_script_ranges.begin(), d.v3s_script_ranges.end());
    for (const auto& m : d.models) {
        ranges.push_back(m.definition_range);
        ranges.push_back(m.metadata_range);
        ranges.push_back(m.manifest_range);
    }
    for (const auto& s : d.sounds) {
        ranges.push_back(s.definition_range);
        ranges.push_back(s.wave_range);
    }
    return ranges;
}

inline bool disjoint_intervals(std::vector<byte_interval> intervals) {
    std::sort(intervals.begin(), intervals.end(),
              [](const byte_interval& a, const byte_interval& b) { return a.first < b.first; });
    for (std::size_t i = 1; i < intervals.size(); ++i) {
        if (intervals[i - 1].second > intervals[i].first - intervals[i - 1].first) return false;
    }
    return true;
}

inline bool disjoint(std::vector<range> ranges) {
    std::vector<byte_interval> intervals;
    intervals.reserve(ranges.size());
    for (const auto& r : ranges) intervals.emplace_back(r.offset, r.stored_size);
    return disjoint_intervals(std::move(intervals));
}

} // namespace archive_detail

inline bool encode_header(const archive_header& h, bytes& out, std::string& error) {
    if (h.revision != archive_revision || h.flags != 0 ||
        !archive_detail::valid_guid(h.build_id) ||
        h.model_count > limits::max_archive_models || h.sound_count > limits::max_archive_sounds ||
        h.directory_offset < archive_header_bytes || !h.directory_size ||
        h.directory_size > archive_max_directory_bytes ||
        h.directory_offset > archive_max_bytes - h.directory_size) {
        return archive_detail::fail(error, "Invalid V3D header fields");
    }
    detail::writer w(out, archive_header_bytes, archive_header_bytes);
    w.raw(archive_magic.data(), archive_magic.size()); // [0..8]   "Virtual3d"
    w.zeros(3);                                        // [9..11]  padding
    w.u32(archive_header_bytes);                       // [12..15] header_size (80)
    w.u64(h.revision);                                 // [16..23] revision (1)
    w.u64(h.directory_offset);                         // [24..31] directory_offset
    w.u64(h.directory_size);                           // [32..39] directory_size
    w.u32(h.directory_crc);                            // [40..43] directory_crc
    w.u32(h.model_count);                              // [44..47] model_count
    w.u32(h.sound_count);                              // [48..51] sound_count
    w.u32(h.flags);                                    // [52..55] flags
    archive_detail::write_guid(w, h.build_id);         // [56..71] build_id
    w.u64(0);                                          // [72..79] reserved
    if (!w.ok() || out.size() != archive_header_bytes) {
        out.clear();
        return archive_detail::fail(error, "V3D header size mismatch");
    }
    error.clear();
    return true;
}

inline bool decode_header(const std::uint8_t* data, std::size_t size, std::uint64_t file_size,
                          archive_header& out, std::string& error) {
    if (size != archive_header_bytes || file_size < archive_header_bytes || file_size > archive_max_bytes) {
        return archive_detail::fail(error, "Invalid V3D header/file size");
    }
    detail::reader r(data, size);
    std::array<std::uint8_t, archive_magic_bytes> magic{};
    r.raw(magic.data(), magic.size());
    r.expect_zeros(3);
    const auto header_size = r.u32();
    archive_header h;
    h.revision         = r.u64();
    h.directory_offset = r.u64();
    h.directory_size   = r.u64();
    h.directory_crc    = r.u32();
    h.model_count      = r.u32();
    h.sound_count      = r.u32();
    h.flags            = r.u32();
    h.build_id         = archive_detail::read_guid(r);
    const auto reserved = r.u64();

    if (!r.end() || magic != archive_magic || header_size != archive_header_bytes ||
        h.revision != archive_revision || h.flags != 0 || reserved != 0 ||
        !archive_detail::valid_guid(h.build_id) ||
        h.model_count > limits::max_archive_models || h.sound_count > limits::max_archive_sounds ||
        !h.directory_size || h.directory_size > archive_max_directory_bytes ||
        h.directory_offset < archive_header_bytes || h.directory_offset > file_size ||
        h.directory_size != file_size - h.directory_offset) {
        return archive_detail::fail(error, "Invalid V3D signature, revision, counts or directory bounds");
    }
    out = h;
    error.clear();
    return true;
}

inline bool validate(const model_metadata& m, std::string& error) {
    using namespace archive_detail;
    if (!valid_summary(m.summary) ||
        m.nodes.size() != static_cast<std::size_t>(m.summary.source_node_count) ||
        m.instances.size() > limits::max_scene_instances ||
        m.waters.size() > limits::max_scene_instances ||
        m.meshes.size() > limits::max_scene_meshes ||
        m.settings.size() > limits::max_scene_meshes ||
        m.instances.size() + m.waters.size() > m.nodes.size() ||
        m.meshes.size() > std::max(static_cast<std::size_t>(m.summary.source_mesh_count), m.nodes.size())) {
        return fail(error, "Invalid V3D scene counts or bounds");
    }
    std::vector<std::int32_t> parents(m.nodes.size(), -2);
    for (const auto& n : m.nodes) {
        if (n.node_index < 0 || static_cast<std::size_t>(n.node_index) >= m.nodes.size() ||
            parents[n.node_index] != -2 ||
            n.parent_index < -1 || n.parent_index >= m.summary.source_node_count ||
            n.parent_index == n.node_index ||
            n.mesh_index < -1 || n.mesh_index >= m.summary.source_mesh_count ||
            n.skin_index < -1 || n.name.size() > max_name_bytes ||
            !valid_transform(n.local_transform)) {
            return fail(error, "Invalid V3D hierarchy node");
        }
        parents[n.node_index] = n.parent_index;
    }
    std::vector<std::uint8_t> states(m.nodes.size(), 0);
    for (std::size_t start = 0; start < m.nodes.size(); ++start) {
        std::int32_t i = static_cast<std::int32_t>(start);
        while (i != -1 && states[i] == 0) { states[i] = 1; i = parents[i]; }
        if (i != -1 && states[i] == 1) return fail(error, "Cyclic V3D hierarchy");
        i = static_cast<std::int32_t>(start);
        while (i != -1 && states[i] == 1) { states[i] = 2; i = parents[i]; }
    }
    for (const auto& kv : m.instances) {
        const auto& x = kv.second;
        if (kv.first.empty() || kv.first.size() > max_name_bytes ||
            m.meshes.find(x.mesh_name) == m.meshes.end() || !valid_transform(x.world_transform)) {
            return fail(error, "Invalid V3D scene instance");
        }
        for (auto v : x.fine_chunk) {
            if (v < 0 || v >= 16) return fail(error, "Invalid V3D fine chunk");
        }
    }
    for (const auto& kv : m.waters) {
        if (kv.first.empty() || kv.first.size() > max_name_bytes ||
            !valid_transform(kv.second.world_transform) ||
            !std::isfinite(kv.second.stream_radius) || kv.second.stream_radius <= 0) {
            return fail(error, "Invalid V3D water instance");
        }
    }
    for (const auto& kv : m.meshes) {
        const auto& x = kv.second;
        bool has_lod = false;
        if (kv.first.empty() || kv.first.size() > max_name_bytes ||
            !positive_size(x.extent) || !positive_size(x.size) || !valid_settings(x.settings)) {
            return fail(error, "Invalid V3D mesh bounds/settings");
        }
        for (auto lod : x.lods) {
            if (lod < -1 || lod >= m.summary.source_mesh_count) return fail(error, "Invalid V3D LOD reference");
            has_lod |= (lod >= 0);
        }
        if (!has_lod) return fail(error, "V3D scene mesh has no LOD");
    }
    for (const auto& kv : m.settings) {
        if (kv.first.empty() || kv.first.size() > max_name_bytes || !valid_settings(kv.second)) {
            return fail(error, "Invalid V3D named settings");
        }
    }
    error.clear();
    return true;
}

inline bool encode(const model_metadata& m, bytes& out, std::string& error) {
    if (!validate(m, error)) return false;
    std::size_t custom_est = 0;
    for (const auto& kv : m.custom_nodes) {
        custom_est += 16 + kv.first.size() + kv.second.size();
    }
    const std::size_t v3s_est = m.v3s_script.empty() ? 0 : (16 + m.v3s_script.size());
    const std::size_t est = 128 + m.nodes.size() * 112 + m.instances.size() * 128
                          + m.waters.size() * 96 + m.meshes.size() * 96 + custom_est + v3s_est;
    detail::writer w(out, archive_max_directory_bytes, est);
    const bool has_ext = !m.custom_nodes.empty() || !m.v3s_script.empty();
    const std::uint32_t hdr_flags = has_ext
        ? member_flags::has_extensions : member_flags::none;
    detail::write_member_header(w, member_magic::metadata, member_version::metadata, hdr_flags);
    archive_detail::write_summary(w, m.summary);
    w.count(m.nodes.size());
    for (const auto& n : m.nodes) {
        w.i32(n.node_index);
        w.i32(n.parent_index);
        w.i32(n.mesh_index);
        w.i32(n.skin_index);
        w.string(n.name, max_name_bytes);
        w.transform_value(n.local_transform);
    }
    w.count(m.instances.size());
    for (const auto& kv : m.instances) {
        const auto& n = kv.second;
        w.string(kv.first, max_name_bytes);
        w.string(n.mesh_name, max_name_bytes);
        w.transform_value(n.world_transform);
        for (auto i : n.coarse_chunk) w.i32(i);
        for (auto i : n.fine_chunk)   w.i32(i);
        w.u8(n.always_loaded);
        w.zeros(3);
    }
    w.count(m.waters.size());
    for (const auto& kv : m.waters) {
        w.string(kv.first, max_name_bytes);
        w.transform_value(kv.second.world_transform);
        w.f32(kv.second.stream_radius);
    }
    w.count(m.meshes.size());
    for (const auto& kv : m.meshes) {
        w.string(kv.first, max_name_bytes);
        for (auto i : kv.second.lods) w.i32(i);
        w.vector(kv.second.extent);
        w.vector(kv.second.size);
        archive_detail::write_settings(w, kv.second.settings);
    }
    w.count(m.settings.size());
    for (const auto& kv : m.settings) {
        w.string(kv.first, max_name_bytes);
        archive_detail::write_settings(w, kv.second);
    }
    if (!m.custom_nodes.empty()) {
        bytes ext_payload;
        detail::writer ew(ext_payload, archive_max_directory_bytes, custom_est + 16);
        ew.count(m.custom_nodes.size());
        for (const auto& kv : m.custom_nodes) {
            ew.string(kv.first, max_name_bytes);
            ew.count(kv.second.size());
            if (!kv.second.empty()) {
                ew.raw(kv.second.data(), kv.second.size());
            }
        }
        if (!ew.ok()) { out.clear(); return archive_detail::fail(error, "V3D custom nodes exceeded limits"); }
        detail::write_extension(w, extension_tag::custom_nodes, ext_payload);
    }
    if (!m.v3s_script.empty()) {
        if (m.v3s_script.size() > limits::max_script_bytes) {
            out.clear();
            return archive_detail::fail(error, "V3D embedded V3S script exceeded limits");
        }
        detail::write_extension(w, extension_tag::v3s_script, m.v3s_script);
    }
    if (!w.ok()) { out.clear(); return archive_detail::fail(error, "V3D metadata exceeded limits"); }
    error.clear();
    return true;
}

inline bool decode(const std::uint8_t* data, std::size_t size, model_metadata& out, std::string& error) {
    if (size > archive_max_directory_bytes) return archive_detail::fail(error, "V3D metadata exceeds limit");
    detail::reader r(data, size);
    detail::member_header hdr;
    if (!detail::read_member_header(r, member_magic::metadata, member_version::metadata, member_flags::none, hdr)) {
        return archive_detail::fail(error, "Invalid V3D metadata signature or version");
    }
    model_metadata m;
    m.summary = archive_detail::read_summary(r);

    auto count = r.count(limits::max_scene_nodes, 100);
    if (!r.ok()) return archive_detail::fail(error, "Truncated V3D node table");
    m.nodes.reserve(count);
    for (std::uint32_t i = 0; i < count && r.ok(); ++i) {
        node_transform n;
        n.node_index      = r.i32();
        n.parent_index    = r.i32();
        n.mesh_index      = r.i32();
        n.skin_index      = r.i32();
        n.name            = r.string(max_name_bytes);
        n.local_transform = r.transform_value();
        m.nodes.push_back(std::move(n));
    }

    count = r.count(limits::max_scene_instances, 116);
    if (!r.ok()) return archive_detail::fail(error, "Truncated V3D instance table");
    for (std::uint32_t i = 0; i < count && r.ok(); ++i) {
        auto key = r.string(max_name_bytes);
        scene_instance n;
        n.mesh_name       = r.string(max_name_bytes);
        n.world_transform = r.transform_value();
        for (auto& v : n.coarse_chunk) v = r.i32();
        for (auto& v : n.fine_chunk)   v = r.i32();
        n.always_loaded = r.boolean();
        r.expect_zeros(3);
        if (!r.ok() || !m.instances.emplace(std::move(key), std::move(n)).second) {
            return archive_detail::fail(error, "Invalid/duplicate V3D instance");
        }
    }

    count = r.count(limits::max_scene_instances, 88);
    if (!r.ok()) return archive_detail::fail(error, "Truncated V3D water table");
    for (std::uint32_t i = 0; i < count && r.ok(); ++i) {
        auto key = r.string(max_name_bytes);
        water_instance n;
        n.world_transform = r.transform_value();
        n.stream_radius   = r.f32();
        if (!r.ok() || !m.waters.emplace(std::move(key), std::move(n)).second) {
            return archive_detail::fail(error, "Duplicate V3D water instance");
        }
    }

    count = r.count(limits::max_scene_meshes, 80);
    if (!r.ok()) return archive_detail::fail(error, "Truncated V3D scene mesh table");
    for (std::uint32_t i = 0; i < count && r.ok(); ++i) {
        auto key = r.string(max_name_bytes);
        scene_mesh n;
        for (auto& v : n.lods) v = r.i32();
        n.extent = r.vector();
        n.size   = r.vector();
        if (!archive_detail::read_settings(r, n.settings) ||
            !m.meshes.emplace(std::move(key), std::move(n)).second) {
            return archive_detail::fail(error, "Invalid/duplicate V3D scene mesh");
        }
    }

    count = r.count(limits::max_scene_meshes, 16);
    if (!r.ok()) return archive_detail::fail(error, "Truncated V3D settings table");
    for (std::uint32_t i = 0; i < count && r.ok(); ++i) {
        auto key = r.string(max_name_bytes);
        mesh_settings n;
        if (!archive_detail::read_settings(r, n) ||
            !m.settings.emplace(std::move(key), std::move(n)).second) {
            return archive_detail::fail(error, "Invalid/duplicate V3D settings");
        }
    }

    if (!detail::read_extensions(r, hdr, [&](std::uint32_t tag, detail::reader& ext) -> bool {
            if (tag == extension_tag::custom_nodes) {
                const std::uint32_t node_count = ext.count(256, 8);
                if (!ext.ok()) return false;
                for (std::uint32_t ci = 0; ci < node_count && ext.ok(); ++ci) {
                    std::string key = ext.string(max_name_bytes);
                    const std::uint32_t byte_len = ext.count(16u * 1024u * 1024u, 1);
                    bytes payload(byte_len);
                    if (byte_len > 0) {
                        ext.raw(payload.data(), byte_len);
                    }
                    if (!ext.ok() || key.empty()) return false;
                    m.custom_nodes.emplace(std::move(key), std::move(payload));
                }
                return ext.ok() && ext.remaining() == 0;
            }
            if (tag == extension_tag::v3s_script) {
                const std::size_t rem = ext.remaining();
                if (rem == 0 || rem > limits::max_script_bytes) return false;
                m.v3s_script.resize(rem);
                return ext.raw(m.v3s_script.data(), rem) && ext.remaining() == 0;
            }
            return (tag & extension_flags::critical_bit) == 0u;
        })) {
        return archive_detail::fail(error, "V3D metadata is truncated or has trailing bytes");
    }
    if (!validate(m, error)) return false;
    out = std::move(m);
    return true;
}

inline bool encode(const model_definition& d, bytes& out, std::string& error) {
    if (d.bones.size() > limits::max_bones || d.json.empty()) {
        return archive_detail::fail(error, "Invalid V3D definition");
    }
    detail::writer w(out, archive_max_directory_bytes, 32 + d.json.size() + d.bones.size() * 32);
    detail::write_member_header(w, member_magic::definition, member_version::definition);
    w.count(d.bones.size());
    for (const auto& kv : d.bones) {
        if (kv.first.empty() || kv.second.empty()) {
            return archive_detail::fail(error, "Empty V3D bone alias");
        }
        w.string(kv.first, max_name_bytes);
        w.string(kv.second, max_name_bytes);
    }
    w.string(d.json);
    if (!w.ok()) { out.clear(); return archive_detail::fail(error, "V3D definition exceeded limits"); }
    error.clear();
    return true;
}

inline bool decode(const std::uint8_t* data, std::size_t size, model_definition& out, std::string& error) {
    if (size > archive_max_directory_bytes) return archive_detail::fail(error, "V3D definition exceeds limit");
    detail::reader r(data, size);
    detail::member_header hdr;
    if (!detail::read_member_header(r, member_magic::definition, member_version::definition, member_flags::none, hdr)) {
        return archive_detail::fail(error, "Invalid V3D definition signature or version");
    }
    model_definition d;
    const auto n = r.count(limits::max_bones, 8);
    for (std::uint32_t i = 0; i < n && r.ok(); ++i) {
        auto k = r.string(max_name_bytes);
        auto v = r.string(max_name_bytes);
        if (k.empty() || v.empty() || !d.bones.emplace(std::move(k), std::move(v)).second) {
            return archive_detail::fail(error, "Invalid/duplicate V3D bone alias");
        }
    }
    d.json = r.string();
    if (!detail::read_extensions(r, hdr) || d.json.empty()) {
        return archive_detail::fail(error, "Truncated/empty V3D definition");
    }
    out = std::move(d);
    error.clear();
    return true;
}

inline bool encode_json(const std::string& json, bytes& out, std::string& error) {
    if (json.find('\0') != std::string::npos || json.find_first_not_of(" \t\r\n") == std::string::npos) {
        return archive_detail::fail(error, "Empty V3D JSON member");
    }
    detail::writer w(out, archive_max_directory_bytes, 16 + json.size());
    detail::write_member_header(w, member_magic::json, member_version::json);
    w.string(json);
    if (!w.ok()) { out.clear(); return archive_detail::fail(error, "V3D JSON member exceeded limits"); }
    error.clear();
    return true;
}

inline bool decode_json(const std::uint8_t* data, std::size_t size, std::string& out, std::string& error) {
    if (size > archive_max_directory_bytes) return archive_detail::fail(error, "V3D JSON member exceeds limit");
    detail::reader r(data, size);
    detail::member_header hdr;
    if (!detail::read_member_header(r, member_magic::json, member_version::json, member_flags::none, hdr)) {
        return archive_detail::fail(error, "Invalid V3D JSON member signature or version");
    }
    auto json = r.string();
    if (!detail::read_extensions(r, hdr) || json.find('\0') != std::string::npos ||
        json.find_first_not_of(" \t\r\n") == std::string::npos) {
        return archive_detail::fail(error, "Truncated/empty V3D JSON member");
    }
    out = std::move(json);
    error.clear();
    return true;
}

inline bool validate_directory(const archive_directory& d, const archive_header& h, std::string& error) {
    using namespace archive_detail;
    if (h.revision != archive_revision ||
        d.models.size() != h.model_count || d.sounds.size() != h.sound_count ||
        d.models.size() > limits::max_archive_models || d.sounds.size() > limits::max_archive_sounds ||
        d.config_range.name != "config.json" ||
        !valid_range(d.config_range, h.directory_offset, archive_max_directory_bytes) ||
        d.script_ranges.size() != 3u) {
        return fail(error, "Invalid V3D directory counts/config/scripts");
    }
    for (std::size_t i = 0; i < d.script_ranges.size(); ++i) {
        if (d.script_ranges[i].name != script_member_name(i) ||
            !valid_range(d.script_ranges[i], h.directory_offset, limits::max_script_bytes)) {
            return fail(error, "Invalid V3D script range");
        }
    }
    if (d.v3s_script_ranges.size() > 256u) {
        return fail(error, "Too many V3D world V3S scripts");
    }
    for (const auto& r : d.v3s_script_ranges) {
        if (r.name.empty() || !valid_range(r, h.directory_offset, limits::max_script_bytes)) {
            return fail(error, "Invalid V3D world V3S script range");
        }
    }
    std::set<guid> ids;
    for (const auto& m : d.models) {
        if (!valid_model(m, h.directory_offset) || !ids.insert(m.uuid).second) {
            return fail(error, "Invalid/duplicate V3D model row");
        }
    }
    for (const auto& s : d.sounds) {
        if (!valid_sound(s, h.directory_offset) || !ids.insert(s.uuid).second) {
            return fail(error, "Invalid/duplicate V3D sound row");
        }
    }
    if (!disjoint_intervals(root_intervals(d))) return fail(error, "Overlapping V3D root member ranges");
    error.clear();
    return true;
}

inline bool encode_directory(const archive_directory& d, std::uint64_t revision, bytes& out, std::string& error) {
    archive_header h;
    h.directory_offset = archive_max_bytes;
    h.revision         = revision;
    if (d.models.size() > limits::max_archive_models || d.sounds.size() > limits::max_archive_sounds) {
        return archive_detail::fail(error, "V3D directory counts exceed limits");
    }
    h.model_count = static_cast<std::uint32_t>(d.models.size());
    h.sound_count = static_cast<std::uint32_t>(d.sounds.size());
    if (!validate_directory(d, h, error)) return false;

    const std::size_t est = 256 + d.models.size() * 320 + d.sounds.size() * 160;
    detail::writer w(out, archive_max_directory_bytes, est);
    detail::write_range(w, d.config_range);
    for (const auto& r : d.script_ranges) detail::write_range(w, r);
    w.count(d.models.size());
    for (const auto& m : d.models) archive_detail::write_model(w, m);
    w.count(d.sounds.size());
    for (const auto& s : d.sounds) {
        archive_detail::write_guid(w, s.uuid);
        w.u8(1);
        w.zeros(3);
        w.string(s.name, max_name_bytes);
        w.string(s.display_name, max_name_bytes);
        detail::write_range(w, s.definition_range);
        detail::write_range(w, s.wave_range);
    }
    if (!d.v3s_script_ranges.empty()) {
        w.count(d.v3s_script_ranges.size());
        for (const auto& sr : d.v3s_script_ranges) detail::write_range(w, sr);
    }
    if (!w.ok()) { out.clear(); return archive_detail::fail(error, "V3D directory exceeded limits"); }
    error.clear();
    return true;
}

inline bool decode_directory(const std::uint8_t* data, std::size_t size, const archive_header& h,
                             archive_directory& out, std::string& error) {
    if (!data || size > archive_max_directory_bytes || size != h.directory_size) {
        return archive_detail::fail(error, "V3D directory data/size mismatch");
    }
    if (crc32(data, size) != h.directory_crc) {
        return archive_detail::fail(error, "V3D directory CRC mismatch");
    }
    detail::reader r(data, size);
    archive_directory d;
    d.config_range = detail::read_range(r);
    d.script_ranges.reserve(3);
    for (unsigned i = 0; i < 3; ++i) d.script_ranges.push_back(detail::read_range(r));

    const auto count = r.count(limits::max_archive_models, 246);
    if (!r.ok() || count != h.model_count) {
        return archive_detail::fail(error, "V3D directory model count mismatch");
    }
    d.models.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        model_record m;
        if (!archive_detail::read_model(r, m)) {
            return archive_detail::fail(error, "Truncated V3D model directory row");
        }
        d.models.push_back(std::move(m));
    }

    const auto sounds = r.count(limits::max_archive_sounds, 100);
    if (!r.ok() || sounds != h.sound_count) {
        return archive_detail::fail(error, "V3D directory sound count mismatch");
    }
    d.sounds.reserve(sounds);
    for (std::uint32_t i = 0; i < sounds; ++i) {
        sound_record s;
        s.uuid = archive_detail::read_guid(r);
        const auto type = r.u8();
        r.expect_zeros(3);
        s.name             = r.string(max_name_bytes);
        s.display_name     = r.string(max_name_bytes);
        s.definition_range = detail::read_range(r);
        s.wave_range       = detail::read_range(r);
        if (!r.ok() || type != 1) return archive_detail::fail(error, "Invalid V3D sound directory row");
        d.sounds.push_back(std::move(s));
    }

    if (r.ok() && !r.end()) {
        const auto v3s_count = r.count(256u, 16u);
        if (!r.ok()) return archive_detail::fail(error, "Invalid V3D world V3S script count");
        d.v3s_script_ranges.reserve(v3s_count);
        for (std::uint32_t i = 0; i < v3s_count; ++i) {
            d.v3s_script_ranges.push_back(detail::read_range(r));
        }
        if (!r.ok()) return archive_detail::fail(error, "Truncated V3D world V3S script range");
    }

    if (!r.end()) return archive_detail::fail(error, "V3D directory truncated or has trailing bytes");
    if (!validate_directory(d, h, error)) return false;
    out = std::move(d);
    return true;
}

// The codec callback must decode exactly dst_size bytes and reject trailing input.
// Supply zlib's uncompress2/inflate when consuming compressed simulator archives.
// Stored members require no callback or external library.
using decompressor = std::function<bool(const std::uint8_t* src, std::size_t src_size,
                                        std::uint8_t* dst, std::size_t dst_size, std::string& error)>;
using read_at      = std::function<bool(std::uint64_t offset, std::uint8_t* dst, std::size_t size)>;

struct archive_limits {
    std::uint64_t directory_bytes = archive_max_directory_bytes;
    std::uint64_t member_bytes    = max_member_bytes;
};

struct guid_hash {
    std::size_t operator()(const guid& g) const noexcept {
        std::uint64_t h = (static_cast<std::uint64_t>(g[0]) << 32) | g[1];
        std::uint64_t k = (static_cast<std::uint64_t>(g[2]) << 32) | g[3];
        h ^= k + UINT64_C(0x9e3779b97f4a7c15) + (h << 6) + (h >> 2);
        return static_cast<std::size_t>(h);
    }
};

class archive_reader {
    read_at read_;
    decompressor decompress_;
    archive_limits limits_;
    archive_header header_;
    archive_directory directory_;
    std::unordered_map<guid, std::size_t, guid_hash> model_index_;
    std::unordered_map<guid, std::size_t, guid_hash> sound_index_;

public:
    const archive_header& header() const       { return header_; }
    const archive_directory& directory() const { return directory_; }
    bool is_open() const                       { return bool(read_); }

    void close() {
        read_        = {};
        decompress_  = {};
        header_      = {};
        directory_   = {};
        model_index_.clear();
        sound_index_.clear();
    }

    bool open(read_at source, std::uint64_t file_size, std::string& error,
              decompressor decode_zlib = {}, archive_limits limits = {}) {
        close();
        if (!source) return archive_detail::fail(error, "V3D requires a read_at callback");
        std::uint8_t raw[archive_header_bytes];
        archive_header h;
        if (!source(0, raw, sizeof(raw))) return archive_detail::fail(error, "Cannot read V3D header");
        if (!decode_header(raw, sizeof(raw), file_size, h, error)) return false;
        if (h.directory_size > limits.directory_bytes ||
            h.directory_size > std::numeric_limits<std::size_t>::max()) {
            return archive_detail::fail(error, "V3D directory exceeds configured memory limit");
        }
        bytes data(static_cast<std::size_t>(h.directory_size));
        if (!source(h.directory_offset, data.data(), data.size())) {
            return archive_detail::fail(error, "Cannot read V3D directory");
        }
        archive_directory d;
        if (!decode_directory(data.data(), data.size(), h, d, error)) return false;
        read_       = std::move(source);
        decompress_ = std::move(decode_zlib);
        limits_     = limits;
        header_     = h;
        directory_  = std::move(d);
        model_index_.reserve(directory_.models.size());
        for (std::size_t i = 0; i < directory_.models.size(); ++i) {
            model_index_.emplace(directory_.models[i].uuid, i);
        }
        sound_index_.reserve(directory_.sounds.size());
        for (std::size_t i = 0; i < directory_.sounds.size(); ++i) {
            sound_index_.emplace(directory_.sounds[i].uuid, i);
        }
        error.clear();
        return true;
    }

    bool open_file(const std::string& path, std::string& error,
                   decompressor decode_zlib = {}, archive_limits limits = {}) {
        close();
        std::ifstream input(path, std::ios::binary | std::ios::ate);
        if (!input) return archive_detail::fail(error, "Cannot open V3D file");
        const auto end = input.tellg();
        if (end < 0) return archive_detail::fail(error, "Cannot determine V3D file size");
        const auto size = static_cast<std::uint64_t>(end);
        std::array<std::uint8_t, archive_header_bytes> snapshot{};
        input.seekg(0);
        if (!input.read(reinterpret_cast<char*>(snapshot.data()), snapshot.size())) {
            return archive_detail::fail(error, "Cannot read V3D header");
        }
        input.close();
        // A path can be replaced by another build of the same length. Check the
        // original header on the same independent file handle used for the payload.
        read_at source = [path, size, snapshot](std::uint64_t offset, std::uint8_t* dst, std::size_t count) {
            if (offset > size || count > size - offset ||
                offset > static_cast<std::uint64_t>(std::numeric_limits<std::streamoff>::max()) ||
                count > static_cast<std::size_t>(std::numeric_limits<std::streamsize>::max())) {
                return false;
            }
            std::ifstream f(path, std::ios::binary | std::ios::ate);
            if (!f || f.tellg() != static_cast<std::streamoff>(size)) return false;
            std::array<std::uint8_t, archive_header_bytes> current{};
            f.seekg(0);
            if (!f.read(reinterpret_cast<char*>(current.data()), current.size()) || current != snapshot)
                return false;
            if (offset == 0 && count == current.size()) {
                std::memcpy(dst, current.data(), count);
                return true;
            }
            f.seekg(static_cast<std::streamoff>(offset));
            if (!f) return false;
            if (count) f.read(reinterpret_cast<char*>(dst), static_cast<std::streamsize>(count));
            return bool(f);
        };
        return open(std::move(source), size, error, std::move(decode_zlib), limits);
    }

    const model_record* find_model(const guid& id) const {
        const auto it = model_index_.find(id);
        return it != model_index_.end() ? &directory_.models[it->second] : nullptr;
    }

    const sound_record* find_sound(const guid& id) const {
        const auto it = sound_index_.find(id);
        return it != sound_index_.end() ? &directory_.sounds[it->second] : nullptr;
    }

    bool read_member(const range& member, bytes& out, std::string& error) const {
        out.clear();
        if (!read_) return archive_detail::fail(error, "V3D archive is not open");
        const auto limit = std::min(limits_.member_bytes, max_member_bytes);
        if (!archive_detail::valid_range(member, header_.directory_offset, limit) ||
            member.uncompressed_size > std::numeric_limits<std::size_t>::max()) {
            return archive_detail::fail(error, "Invalid V3D member or configured memory limit exceeded");
        }
        if (member.codec == 1 && !decompress_)
            return archive_detail::fail(error, "V3D zlib member requires a decompressor callback");
        bytes compressed;
        // Reuse the caller's capacity for stored payloads instead of allocating a
        // second member-sized vector while the previous output is still reserved.
        bytes& input = member.codec == 0 ? out : compressed;
        input.resize(static_cast<std::size_t>(member.stored_size));
        if (!read_(member.offset, input.data(), input.size())) {
            bytes().swap(out);
            return archive_detail::fail(error, "Cannot read V3D member");
        }
        if (member.codec == 1) {
            out.resize(static_cast<std::size_t>(member.uncompressed_size));
            if (!decompress_(compressed.data(), compressed.size(), out.data(), out.size(), error)) {
                bytes().swap(out);
                if (error.empty()) error = "V3D zlib decompression failed";
                return false;
            }
            bytes().swap(compressed); // Release compressed buffer before CRC/return.
        }
        if (crc32(out.data(), out.size()) != member.crc) {
            bytes().swap(out);
            return archive_detail::fail(error, "V3D member CRC mismatch");
        }
        error.clear();
        return true;
    }

    template <class T>
    bool read(const range& member, T& out, std::string& error) const {
        bytes data;
        if (!read_member(member, data, error)) return false;
        return decode(data.data(), data.size(), out, error);
    }

    bool read_json(const range& member, std::string& out, std::string& error) const {
        bytes data;
        if (!read_member(member, data, error)) return false;
        return decode_json(data.data(), data.size(), out, error);
    }

    bool read_metadata(const model_record& model, model_metadata& out, std::string& error) const {
        model_metadata m;
        if (!read(model.metadata_range, m, error)) return false;
        const auto& a = m.summary;
        const auto& b = model.summary;
        if (a.source_node_count != b.source_node_count || a.source_mesh_count != b.source_mesh_count ||
            a.source_material_count != b.source_material_count || a.source_texture_count != b.source_texture_count ||
            a.center.x != b.center.x || a.center.y != b.center.y || a.center.z != b.center.z ||
            a.size.x != b.size.x || a.size.y != b.size.y || a.size.z != b.size.z) {
            return archive_detail::fail(error, "V3D metadata summary disagrees with directory");
        }
        out = std::move(m);
        return true;
    }

    bool read_manifest(const model_record& model, manifest& out, std::string& error) const {
        manifest m;
        if (!read(model.manifest_range, m, error)) return false;
        if (m.mesh_ranges.size() != static_cast<std::size_t>(model.summary.source_mesh_count) ||
            m.material_ranges.size() != static_cast<std::size_t>(model.summary.source_material_count) ||
            m.texture_ranges.size() != static_cast<std::size_t>(model.summary.source_texture_count) ||
            m.mesh_names.size() != m.mesh_ranges.size() ||
            m.skin_ranges.size() > limits::max_bones) {
            return archive_detail::fail(error, "V3D manifest counts disagree with summary");
        }
        auto intervals = archive_detail::root_intervals(directory_);
        intervals.reserve(intervals.size() + m.mesh_ranges.size() + m.skin_ranges.size()
            + m.material_ranges.size() + m.texture_ranges.size() + m.animation_ranges.size());
        std::unordered_set<std::string_view> names;
        const std::string prefix = "models/" + guid_digits(model.uuid) + "/";
        const auto validate_manifest_ranges = [&](const std::map<std::int32_t, range>& values, bool contiguous) {
            std::int32_t expected = 0;
            for (const auto& kv : values) {
                const auto& r = kv.second;
                if (kv.first < 0 || (contiguous && kv.first != expected++) ||
                    r.name.compare(0, prefix.size(), prefix) != 0 ||
                    !archive_detail::suffix(r.name, ".dat") ||
                    !archive_detail::valid_range(r, header_.directory_offset, max_member_bytes) ||
                    !names.emplace(r.name).second) {
                    return false;
                }
                intervals.emplace_back(r.offset, r.stored_size);
            }
            return true;
        };
        if (!validate_manifest_ranges(m.mesh_ranges, true) ||
            !validate_manifest_ranges(m.skin_ranges, false) ||
            !validate_manifest_ranges(m.material_ranges, true) ||
            !validate_manifest_ranges(m.texture_ranges, true) ||
            !validate_manifest_ranges(m.animation_ranges, true) ||
            !archive_detail::disjoint_intervals(std::move(intervals))) {
            return archive_detail::fail(error, "Invalid/overlapping V3D manifest ranges");
        }
        for (const auto& kv : m.mesh_names) {
            if (kv.second.empty() || m.mesh_ranges.find(kv.first) == m.mesh_ranges.end()) {
                return archive_detail::fail(error, "Invalid V3D manifest mesh name");
            }
        }
        out = std::move(m);
        return true;
    }
};

// Streaming writer for portable files. Writes stored members so output is readable
// without any third-party decompressor. Use a temporary path and rename after finish().
class archive_writer {
    std::ofstream file_;
    std::uint64_t offset_ = 0;
    bool finished_ = false;
    std::map<std::string, range> written_;

    bool pad(std::string& error) {
        const std::uint64_t aligned = (offset_ + archive_alignment - 1) / archive_alignment * archive_alignment;
        if (aligned > archive_max_bytes) return archive_detail::fail(error, "V3D archive size limit exceeded");
        const std::size_t count = static_cast<std::size_t>(aligned - offset_);
        static constexpr std::uint8_t zeros[archive_alignment] = {};
        if (count) file_.write(reinterpret_cast<const char*>(zeros), static_cast<std::streamsize>(count));
        offset_ = aligned;
        return bool(file_) || archive_detail::fail(error, "Cannot write V3D padding");
    }

public:
    bool open_file(const std::string& path, std::string& error) {
        file_.close();
        file_.clear();
        written_.clear();
        offset_   = 0;
        finished_ = false;
        file_.open(path, std::ios::binary | std::ios::trunc);
        if (!file_) return archive_detail::fail(error, "Cannot create V3D file");
        static constexpr char zeros[archive_header_bytes] = {};
        file_.write(zeros, sizeof(zeros));
        offset_ = archive_header_bytes;
        if (!file_) return archive_detail::fail(error, "Cannot reserve V3D header");
        error.clear();
        return true;
    }

    bool add_member(const std::string& name, const bytes& data, range& out, std::string& error) {
        if (!file_ || finished_ || !archive_detail::safe_member_name(name) ||
            data.empty() || data.size() > max_member_bytes ||
            written_.find(name) != written_.end() ||
            !(archive_detail::suffix(name, ".dat") || archive_detail::suffix(name, ".json") ||
              archive_detail::suffix(name, ".wav") || archive_detail::suffix(name, ".v3s"))) {
            return archive_detail::fail(error, "Invalid/duplicate V3D member or inactive writer");
        }
        if (!pad(error)) return false;
        if (data.size() > archive_max_bytes - offset_) {
            return archive_detail::fail(error, "V3D archive size limit exceeded");
        }
        range member;
        member.name              = name;
        member.offset            = offset_;
        member.stored_size       = data.size();
        member.uncompressed_size = data.size();
        member.crc               = crc32(data.data(), data.size());
        member.codec             = 0;
        file_.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
        if (!file_) return archive_detail::fail(error, "Cannot write V3D member");
        offset_ += data.size();
        written_.emplace(name, member);
        out = std::move(member);
        error.clear();
        return true;
    }

    template <class T>
    bool add(const std::string& name, const T& value, range& out, std::string& error) {
        bytes data;
        if (!encode(value, data, error)) return false;
        return add_member(name, data, out, error);
    }

    bool add_json(const std::string& name, const std::string& json, range& out, std::string& error) {
        bytes data;
        if (!encode_json(json, data, error)) return false;
        return add_member(name, data, out, error);
    }

    bool finish(const archive_directory& directory, const guid& build_id, std::string& error) {
        if (!file_ || finished_) return archive_detail::fail(error, "V3D writer is not active");
        if (!pad(error)) return false;
        archive_header h;
        h.directory_offset = offset_;
        h.build_id         = build_id;
        if (directory.models.size() > limits::max_archive_models ||
            directory.sounds.size() > limits::max_archive_sounds) {
            return archive_detail::fail(error, "V3D directory counts exceed limits");
        }
        h.model_count = static_cast<std::uint32_t>(directory.models.size());
        h.sound_count = static_cast<std::uint32_t>(directory.sounds.size());
        if (!validate_directory(directory, h, error)) return false;
        for (const auto& r : archive_detail::root_ranges(directory)) {
            const auto it = written_.find(r.name);
            if (it == written_.end()) {
                return archive_detail::fail(error, "V3D directory references unwritten member");
            }
            const auto& v = it->second;
            if (r.offset != v.offset || r.stored_size != v.stored_size ||
                r.uncompressed_size != v.uncompressed_size || r.crc != v.crc || r.codec != v.codec) {
                return archive_detail::fail(error, "V3D directory range differs from written member");
            }
        }
        bytes dir_data;
        if (!encode_directory(directory, archive_revision, dir_data, error)) return false;
        h.directory_size = dir_data.size();
        h.directory_crc  = crc32(dir_data.data(), dir_data.size());
        bytes hdr_data;
        if (!encode_header(h, hdr_data, error)) return false;
        file_.write(reinterpret_cast<const char*>(dir_data.data()), static_cast<std::streamsize>(dir_data.size()));
        file_.seekp(0);
        file_.write(reinterpret_cast<const char*>(hdr_data.data()), static_cast<std::streamsize>(hdr_data.size()));
        file_.flush();
        if (!file_) return archive_detail::fail(error, "Cannot finalize V3D file");
        file_.close();
        if (file_.fail()) return archive_detail::fail(error, "Cannot close V3D file");
        finished_ = true;
        error.clear();
        return true;
    }
};

// ============================================================================
// 8. V3S (Virtual 3D Script) — Portable Bytecode, Compiler & Zero-Alloc VM
// ============================================================================

namespace v3s {

constexpr std::uint32_t spec_version_major        = 1;
constexpr std::uint32_t spec_version_minor        = 0;
constexpr std::uint32_t spec_version_patch        = 0;
inline constexpr char   spec_version_string[]     = "1.0.0";

namespace program_flags {
    constexpr std::uint32_t none       = 0u;
    constexpr std::uint32_t has_source = 1u << 0;
} // namespace program_flags

namespace script_limits {
    constexpr std::uint32_t max_strings      = 16384;
    constexpr std::uint32_t max_numbers      = 16384;
    constexpr std::uint32_t max_vectors      = 16384;
    constexpr std::uint32_t max_globals      = 1024;
    constexpr std::uint32_t max_locals       = 256;
    constexpr std::uint32_t max_entries      = 1024;
    constexpr std::uint32_t max_instructions = 65536;
    constexpr std::uint32_t max_stack        = 512;
    constexpr std::uint32_t max_call_depth   = 64;
    constexpr std::uint32_t max_runtime_strs = 4096;
    constexpr std::uint32_t max_import_depth = 16;
    constexpr std::uint32_t max_bindings     = 1024;
    constexpr std::uint32_t max_timers       = 256;
} // namespace script_limits

enum class value_type : std::uint8_t {
    null_val   = 0,
    boolean    = 1,
    number     = 2,
    vec3_val   = 3,
    string_val = 4,
    model_val  = 5, // str_id holds 32-bit host model/instance handle (0 = invalid)
    func_val   = 6  // str_id holds entry_point index for callbacks (e.g. cube.tick(fn))
};

inline const char* value_type_name(value_type t) noexcept {
    switch (t) {
    case value_type::null_val:   return "null";
    case value_type::boolean:    return "bool";
    case value_type::number:     return "number";
    case value_type::vec3_val:   return "vec3";
    case value_type::string_val: return "string";
    case value_type::model_val:  return "model";
    case value_type::func_val:   return "function";
    default:                     return "unknown";
    }
}

// Trivially copyable 32-byte tagged value (zero heap allocation on VM stack).
struct value {
    double x = 0.0;
    double y = 0.0;
    double z = 0.0;
    std::uint32_t str_id = 0;
    value_type type = value_type::null_val;
    std::uint8_t pad_[3] = {0, 0, 0};

    static constexpr value make_null() noexcept { return value{}; }
    static constexpr value make_bool(bool b) noexcept {
        value v; v.type = value_type::boolean; v.x = b ? 1.0 : 0.0; return v;
    }
    static constexpr value make_number(double n) noexcept {
        value v; v.type = value_type::number; v.x = n; return v;
    }
    static constexpr value make_vec3(double vx, double vy, double vz) noexcept {
        value v; v.type = value_type::vec3_val; v.x = vx; v.y = vy; v.z = vz; return v;
    }
    static constexpr value make_vec3(const dvec3& d) noexcept {
        return make_vec3(d.x, d.y, d.z);
    }
    static constexpr value make_string(std::uint32_t id) noexcept {
        value v; v.type = value_type::string_val; v.str_id = id; return v;
    }
    static constexpr value make_model(std::uint32_t handle_id) noexcept {
        value v; v.type = value_type::model_val; v.str_id = handle_id; return v;
    }
    static constexpr value make_func(std::uint32_t entry_idx) noexcept {
        value v; v.type = value_type::func_val; v.str_id = entry_idx; return v;
    }

    constexpr bool is_truthy() const noexcept {
        switch (type) {
        case value_type::null_val:   return false;
        case value_type::boolean:    return x != 0.0;
        case value_type::number:     return x != 0.0;
        case value_type::vec3_val:   return (x != 0.0 || y != 0.0 || z != 0.0);
        case value_type::string_val: return true;
        case value_type::model_val:  return str_id != 0;
        case value_type::func_val:   return true;
        default:                     return false;
        }
    }

    constexpr double as_number() const noexcept {
        if (type == value_type::number || type == value_type::boolean) return x;
        return 0.0;
    }

    constexpr dvec3 as_vec3() const noexcept {
        if (type == value_type::vec3_val) return dvec3{x, y, z};
        if (type == value_type::number)   return dvec3{x, x, x};
        return dvec3{0.0, 0.0, 0.0};
    }

    constexpr std::uint32_t as_model() const noexcept {
        return type == value_type::model_val ? str_id : 0u;
    }

    constexpr std::uint32_t as_func() const noexcept {
        return type == value_type::func_val ? str_id : 0xffffffffu;
    }
};

static_assert(sizeof(value) == 32 && std::is_trivially_copyable_v<value>,
              "v3s::value must be 32-byte trivially copyable");

enum class opcode : std::uint8_t {
    nop               = 0,
    push_null         = 1,
    push_bool         = 2,   // arg1 = 0 or 1
    push_num          = 3,   // arg2 = index into program.numbers
    push_vec3         = 4,   // arg2 = index into program.vectors
    push_str          = 5,   // arg2 = index into program.strings
    pop               = 6,
    dup               = 7,
    push_func         = 8,   // arg2 = entry index

    load_global       = 10,  // arg1 = global slot
    store_global      = 11,  // arg1 = global slot (pops value)
    load_local        = 12,  // arg1 = local slot
    store_local       = 13,  // arg1 = local slot (pops value)

    make_vec3         = 20,  // pops z, y, x -> pushes vec3
    vec_get_comp      = 21,  // aux = 0(x), 1(y), 2(z); pops vec3 -> pushes number
    vec_set_global_c  = 22,  // aux = 0(x), 1(y), 2(z), arg1 = global slot; pops number
    vec_set_local_c   = 23,  // aux = 0(x), 1(y), 2(z), arg1 = local slot; pops number

    add               = 30,
    sub               = 31,
    mul               = 32,
    div               = 33,
    mod               = 34,
    neg               = 35,

    eq                = 40,
    neq               = 41,
    lt                = 42,
    lte               = 43,
    gt                = 44,
    gte               = 45,
    logic_not         = 46,

    jmp               = 50,  // arg2 = absolute instruction index
    jmp_if_false      = 51,  // pops cond; jumps if falsy
    jmp_if_true       = 52,  // pops cond; jumps if truthy
    jmp_if_false_keep = 53,  // peeks cond; if falsy jumps (leaves cond), else pops
    jmp_if_true_keep  = 54,  // peeks cond; if truthy jumps (leaves cond), else pops

    call_fn           = 60,  // arg1 = argc, arg2 = entry index
    call_builtin      = 61,  // aux = argc, arg1 = builtin_id
    ret               = 62   // pops return value and returns from frame
};

enum class builtin_id : std::uint16_t {
    // Math & Vector (0..31)
    fn_abs            = 0,
    fn_min            = 1,
    fn_max            = 2,
    fn_clamp          = 3,
    fn_lerp           = 4,
    fn_sin            = 5,
    fn_cos            = 6,
    fn_sqrt           = 7,
    fn_floor          = 8,
    fn_ceil           = 9,
    fn_dot            = 10,
    fn_cross          = 11,
    fn_length         = 12,
    fn_distance       = 13,
    fn_normalize      = 14,
    fn_axis_dist      = 15,
    fn_in_axis_range  = 16,
    fn_tan            = 17,
    fn_asin           = 18,
    fn_acos           = 19,
    fn_atan2          = 20,
    fn_pow            = 21,
    fn_round          = 22,
    fn_sign           = 23,
    fn_rad            = 24,
    fn_deg            = 25,
    fn_random         = 26,
    fn_random_range   = 27,
    fn_smoothstep     = 28,
    fn_reflect        = 29,
    fn_angle          = 30,
    fn_look_at        = 31,

    // World & Legacy Target Queries (32..63)
    fn_get_player_pos = 32,
    fn_get_pos        = 33,
    fn_get_rot        = 34,
    fn_get_scale      = 35,
    fn_get_forward    = 36,
    fn_exists         = 37,
    fn_get_time       = 38,

    // Legacy Transform Commands (64..95)
    fn_set_pos        = 64,
    fn_move           = 65,
    fn_set_rot        = 66,
    fn_rotate         = 67,
    fn_set_scale      = 68,
    fn_move_towards   = 69,

    // Legacy Lifecycle & Visibility (96..127)
    fn_spawn          = 96,
    fn_destroy        = 97,
    fn_set_visible    = 98,
    fn_set_collision  = 99,

    // Legacy Material Commands (128..159)
    fn_set_material        = 128,
    fn_set_material_scalar = 129,
    fn_set_material_color  = 130,

    // Legacy Skeletal Mesh Animation Commands (160..191)
    fn_play_anim      = 160,
    fn_stop_anim      = 161,
    fn_set_anim_rate  = 162,

    // Audio, Physics & Events (192..223)
    fn_play_sound     = 192,
    fn_add_impulse    = 193,
    fn_emit_event     = 194,
    fn_log            = 195,

    // Model-Centric Operations & Event Binding (224..255)
    fn_find_model            = 224, // find(glb_name, mesh_name) -> model
    fn_model_spawn           = 225, // model.spawn(pos, rot, scale) -> model instance
    fn_model_get_pos         = 226,
    fn_model_set_pos         = 227,
    fn_model_move            = 228,
    fn_model_get_rot         = 229,
    fn_model_set_rot         = 230,
    fn_model_rotate          = 231,
    fn_model_get_scale       = 232,
    fn_model_set_scale       = 233,
    fn_model_get_forward     = 234,
    fn_model_set_visible     = 235,
    fn_model_get_visible     = 236,
    fn_model_set_collision   = 237,
    fn_model_get_collision   = 238,
    fn_model_set_material    = 239,
    fn_model_set_mat_scalar  = 240,
    fn_model_set_mat_color   = 241,
    fn_model_play_anim       = 242,
    fn_model_stop_anim       = 243,
    fn_model_set_anim_rate   = 244,
    fn_model_add_impulse     = 245,
    fn_model_destroy         = 246,
    fn_model_exists          = 247,
    fn_model_bind_tick       = 248, // model.tick(fn)
    fn_model_bind_start      = 249, // model.start(fn)
    fn_model_bind_interact   = 250, // model.interact(fn)
    fn_model_bind_enter      = 251, // model.enter(fn)
    fn_model_bind_exit       = 252, // model.exit(fn)
    fn_model_bind_event      = 253, // model.on("name", fn)

    // Independent Game Framework Extensions (256..319)
    // Strings (256..263)
    fn_str                   = 256,
    fn_str_len               = 257,
    fn_str_contains          = 258,

    // Input & Player Control (264..279)
    fn_is_key_down           = 264,
    fn_is_key_pressed        = 265,
    fn_get_player_rot        = 266,
    fn_get_player_forward    = 267,
    fn_get_player_velocity   = 268,
    fn_set_player_pos        = 269,
    fn_set_player_rot        = 270,
    fn_add_player_impulse    = 271,

    // Spatial Raycast Queries (280..287)
    fn_raycast               = 280,
    fn_raycast_point         = 281,
    fn_raycast_normal        = 282,
    fn_raycast_dist          = 283,
    fn_raycast_model         = 284,

    // Model Physics & Spatial Helpers (288..295)
    fn_model_set_physics     = 288,
    fn_model_set_velocity    = 289,
    fn_model_get_velocity    = 290,
    fn_model_look_at         = 291,
    fn_model_distance_to     = 292,

    // Shared Game State (296..303)
    fn_set_state             = 296,
    fn_get_state_num         = 297,
    fn_get_state_str         = 298,
    fn_get_state_bool        = 299,
    fn_has_state             = 300,
    fn_clear_state           = 301,

    // Native VM Timers (304..307)
    fn_after                 = 304,
    fn_every                 = 305,
    fn_cancel_timer          = 306,

    // HUD / UI Feedback (308..313)
    fn_show_message          = 308,
    fn_set_hud_text          = 309,
    fn_clear_hud_text        = 310,
    fn_set_hud_bar           = 311,

    // World / Environment / 2D Audio (314..323)
    fn_play_sound_2d         = 314,
    fn_set_time_of_day       = 315,
    fn_get_time_of_day       = 316,
    fn_set_weather           = 317,
    fn_set_time_scale        = 318
};

enum class event_kind : std::uint8_t {
    function    = 0,
    on_start    = 1,
    on_tick     = 2,
    on_interact = 3,
    on_enter    = 4,
    on_exit     = 5,
    on_event    = 6,
    on_init     = 7  // Top-level model bindings & initialization
};

// Fixed 8-byte POD bytecode instruction (bulk-serializable with pod_array).
struct instruction {
    std::uint8_t  op   = 0;
    std::uint8_t  aux  = 0;
    std::uint16_t arg1 = 0;
    std::int32_t  arg2 = 0;
};
static_assert(sizeof(instruction) == 8 && std::is_trivially_copyable_v<instruction>,
              "v3s::instruction must be 8-byte tightly packed POD");

struct var_decl {
    std::uint32_t name_id = 0;
    value initial;
};

struct entry_point {
    event_kind    kind        = event_kind::function;
    std::uint16_t param_count = 0;
    std::uint16_t local_count = 0;
    std::uint32_t name_id     = 0;
    std::uint32_t code_offset = 0;
    std::uint32_t code_length = 0;
};

struct program {
    std::vector<std::string> strings;
    std::vector<double>      numbers;
    std::vector<dvec3>       vectors;
    std::vector<var_decl>    globals;
    std::vector<entry_point> entries;
    std::vector<instruction> code;
    std::string              source; // Optional original V3S source text.
};

// Host interface implemented by engine runtimes (e.g. V3DRuntime for Unreal Engine).
// Models are first-class units: instances share their prototype model's properties
// (materials, visibility, collision, animations) while owning independent transforms.
struct host_interface {
    virtual ~host_interface() = default;

    // Global queries
    virtual dvec3  get_player_pos() const { return dvec3{}; }
    virtual double get_time() const { return 0.0; }

    // Model-centric handle API (primary V3S execution model)
    virtual std::uint32_t find_model(std::string_view /*glb_name*/, std::string_view /*mesh_name*/) { return 0u; }
    virtual std::uint32_t spawn_model_instance(std::uint32_t /*proto_handle*/,
                                               const dvec3& /*pos*/, const dvec3& /*rot_deg*/, const dvec3& /*scale*/) { return 0u; }
    virtual dvec3 get_model_pos(std::uint32_t /*handle*/) const { return dvec3{}; }
    virtual bool  set_model_pos(std::uint32_t /*handle*/, const dvec3& /*pos*/) { return false; }
    virtual bool  move_model(std::uint32_t /*handle*/, const dvec3& /*delta*/) { return false; }
    virtual dvec3 get_model_rot(std::uint32_t /*handle*/) const { return dvec3{}; }
    virtual bool  set_model_rot(std::uint32_t /*handle*/, const dvec3& /*pyr_deg*/) { return false; }
    virtual bool  rotate_model(std::uint32_t /*handle*/, const dvec3& /*delta_pyr_deg*/) { return false; }
    virtual dvec3 get_model_scale(std::uint32_t /*handle*/) const { return dvec3{1, 1, 1}; }
    virtual bool  set_model_scale(std::uint32_t /*handle*/, const dvec3& /*scale*/) { return false; }
    virtual dvec3 get_model_forward(std::uint32_t /*handle*/) const { return dvec3{1, 0, 0}; }
    virtual bool  get_model_visible(std::uint32_t /*handle*/) const { return false; }
    virtual bool  set_model_visible(std::uint32_t /*handle*/, bool /*visible*/) { return false; }
    virtual bool  get_model_collision(std::uint32_t /*handle*/) const { return false; }
    virtual bool  set_model_collision(std::uint32_t /*handle*/, bool /*enabled*/) { return false; }
    virtual bool  set_model_material(std::uint32_t /*handle*/, std::int32_t /*slot*/, std::string_view /*material_ref*/) { return false; }
    virtual bool  set_model_material_scalar(std::uint32_t /*handle*/, std::int32_t /*slot*/, std::string_view /*param*/, float /*val*/) { return false; }
    virtual bool  set_model_material_color(std::uint32_t /*handle*/, std::int32_t /*slot*/, std::string_view /*param*/, const vec4& /*rgba*/) { return false; }
    virtual bool  play_model_anim(std::uint32_t /*handle*/, std::string_view /*anim_name*/, bool /*loop*/, float /*play_rate*/) { return false; }
    virtual bool  stop_model_anim(std::uint32_t /*handle*/) { return false; }
    virtual bool  set_model_anim_rate(std::uint32_t /*handle*/, float /*play_rate*/) { return false; }
    virtual bool  add_model_impulse(std::uint32_t /*handle*/, const dvec3& /*impulse*/) { return false; }
    virtual bool  destroy_model(std::uint32_t /*handle*/) { return false; }
    virtual bool  model_exists(std::uint32_t /*handle*/) const { return false; }

    // Legacy string-target queries & commands (kept for compatibility)
    virtual dvec3  get_pos(std::string_view /*target*/) const { return dvec3{}; }
    virtual dvec3  get_rot(std::string_view /*target*/) const { return dvec3{}; }
    virtual dvec3  get_scale(std::string_view /*target*/) const { return dvec3{1, 1, 1}; }
    virtual dvec3  get_forward(std::string_view /*target*/) const { return dvec3{1, 0, 0}; }
    virtual bool   exists(std::string_view /*target*/) const { return false; }
    virtual bool   set_pos(std::string_view /*target*/, const dvec3& /*pos*/) { return false; }
    virtual bool   move(std::string_view /*target*/, const dvec3& /*delta*/) { return false; }
    virtual bool   set_rot(std::string_view /*target*/, const dvec3& /*pyr_deg*/) { return false; }
    virtual bool   rotate(std::string_view /*target*/, const dvec3& /*delta_pyr_deg*/) { return false; }
    virtual bool   set_scale(std::string_view /*target*/, const dvec3& /*scale*/) { return false; }
    virtual bool   spawn(std::string_view /*name*/, std::string_view /*asset_ref*/,
                         const dvec3& /*pos*/, const dvec3& /*rot_deg*/, const dvec3& /*scale*/) { return false; }
    virtual bool   destroy(std::string_view /*target*/) { return false; }
    virtual bool   set_visible(std::string_view /*target*/, bool /*visible*/) { return false; }
    virtual bool   set_collision(std::string_view /*target*/, bool /*enabled*/) { return false; }
    virtual bool   set_material(std::string_view /*target*/, std::int32_t /*slot*/, std::string_view /*material_ref*/) { return false; }
    virtual bool   set_material_scalar(std::string_view /*target*/, std::int32_t /*slot*/, std::string_view /*param*/, float /*val*/) { return false; }
    virtual bool   set_material_color(std::string_view /*target*/, std::int32_t /*slot*/, std::string_view /*param*/, const vec4& /*rgba*/) { return false; }
    virtual bool   play_anim(std::string_view /*target*/, std::string_view /*anim_name*/, bool /*loop*/, float /*play_rate*/) { return false; }
    virtual bool   stop_anim(std::string_view /*target*/) { return false; }
    virtual bool   set_anim_rate(std::string_view /*target*/, float /*play_rate*/) { return false; }

    // Audio, Physics, Events & Logging
    virtual bool play_sound(std::string_view /*sound_name*/, const dvec3& /*pos*/) { return false; }
    virtual bool play_sound_2d(std::string_view /*sound_name*/, float /*volume*/, float /*pitch*/) { return false; }
    virtual bool add_impulse(std::string_view /*target*/, const dvec3& /*impulse*/) { return false; }
    virtual bool emit_event(std::string_view /*event_name*/) { return false; }
    virtual void log(std::string_view /*message*/) {}

    // Input & Player Control
    virtual bool  is_key_down(std::string_view /*key_name*/) const { return false; }
    virtual bool  is_key_pressed(std::string_view /*key_name*/) const { return false; }
    virtual dvec3 get_player_rot() const { return dvec3{}; }
    virtual dvec3 get_player_forward() const { return dvec3{1, 0, 0}; }
    virtual dvec3 get_player_velocity() const { return dvec3{}; }
    virtual bool  set_player_pos(const dvec3& /*pos*/) { return false; }
    virtual bool  set_player_rot(const dvec3& /*pyr_deg*/) { return false; }
    virtual bool  add_player_impulse(const dvec3& /*impulse*/) { return false; }

    // Spatial Raycast
    struct raycast_hit {
        bool          hit    = false;
        dvec3         point  = dvec3{};
        dvec3         normal = dvec3{0, 0, 1};
        double        dist   = 0.0;
        std::uint32_t model  = 0u;
    };
    virtual bool raycast(const dvec3& /*origin*/, const dvec3& /*dir*/, double /*max_dist*/, raycast_hit& /*out_hit*/) { return false; }

    // Model Physics
    virtual bool  set_model_physics(std::uint32_t /*handle*/, bool /*enabled*/) { return false; }
    virtual bool  set_model_velocity(std::uint32_t /*handle*/, const dvec3& /*vel*/) { return false; }
    virtual dvec3 get_model_velocity(std::uint32_t /*handle*/) const { return dvec3{}; }

    // Shared Game State (cross-script KV store)
    virtual bool        set_state_num(std::string_view /*key*/, double /*val*/) { return false; }
    virtual bool        set_state_str(std::string_view /*key*/, std::string_view /*val*/) { return false; }
    virtual bool        set_state_bool(std::string_view /*key*/, bool /*val*/) { return false; }
    virtual double      get_state_num(std::string_view /*key*/, double def_val) const { return def_val; }
    virtual std::string get_state_str(std::string_view /*key*/, std::string_view def_val) const { return std::string(def_val); }
    virtual bool        get_state_bool(std::string_view /*key*/, bool def_val) const { return def_val; }
    virtual bool        has_state(std::string_view /*key*/) const { return false; }
    virtual bool        clear_state(std::string_view /*key*/) { return false; }

    // HUD / UI Feedback
    virtual bool show_message(std::string_view /*text*/, float /*duration*/) { return false; }
    virtual bool set_hud_text(std::string_view /*slot*/, std::string_view /*text*/) { return false; }
    virtual bool clear_hud_text(std::string_view /*slot*/) { return false; }
    virtual bool set_hud_bar(std::string_view /*slot*/, float /*value*/, float /*max_value*/, std::string_view /*label*/) { return false; }

    // World / Environment
    virtual bool   set_time_of_day(float /*hour*/) { return false; }
    virtual double get_time_of_day() const { return 12.0; }
    virtual bool   set_weather(std::string_view /*type*/, float /*intensity*/) { return false; }
    virtual bool   set_time_scale(float /*scale*/) { return false; }
};

// ============================================================================
// 8.1 V3S Program Validation & Binary Codec ('V3SC', version 1)
// ============================================================================

inline bool validate(const program& p, std::string& error) {
    if (p.strings.size() > script_limits::max_strings ||
        p.numbers.size() > script_limits::max_numbers ||
        p.vectors.size() > script_limits::max_vectors ||
        p.globals.size() > script_limits::max_globals ||
        p.entries.size() > script_limits::max_entries ||
        p.code.size()    > script_limits::max_instructions) {
        error = "V3S program exceeds table limits"; return false;
    }
    if (p.source.size() > limits::max_script_text_bytes) {
        error = "V3S embedded source exceeds limit"; return false;
    }
    for (const auto& s : p.strings) {
        if (s.size() > limits::max_script_text_bytes) { error = "V3S string exceeds limit"; return false; }
    }
    for (double d : p.numbers) {
        if (!std::isfinite(d)) { error = "V3S number constant is non-finite"; return false; }
    }
    for (const auto& v : p.vectors) {
        if (!finite(v)) { error = "V3S vec3 constant is non-finite"; return false; }
    }
    for (const auto& g : p.globals) {
        if (g.name_id >= p.strings.size()) { error = "V3S global name_id out of range"; return false; }
        if (static_cast<std::uint8_t>(g.initial.type) > static_cast<std::uint8_t>(value_type::func_val)) {
            error = "V3S global has invalid value_type"; return false;
        }
        if (g.initial.type == value_type::string_val && g.initial.str_id >= p.strings.size()) {
            error = "V3S global string initial value out of range"; return false;
        }
    }
    for (const auto& e : p.entries) {
        if (static_cast<std::uint8_t>(e.kind) > static_cast<std::uint8_t>(event_kind::on_init)) {
            error = "V3S entry_point has invalid event_kind"; return false;
        }
        if (e.name_id >= p.strings.size() && !p.strings.empty()) {
            error = "V3S entry_point name_id out of range"; return false;
        }
        if (e.local_count > script_limits::max_locals || e.param_count > e.local_count) {
            error = "V3S entry_point local/param count invalid"; return false;
        }
        if (static_cast<std::uint64_t>(e.code_offset) + e.code_length > p.code.size()) {
            error = "V3S entry_point code range out of bounds"; return false;
        }
    }
    for (const auto& ins : p.code) {
        switch (static_cast<opcode>(ins.op)) {
        case opcode::push_num:
            if (ins.arg2 < 0 || static_cast<std::size_t>(ins.arg2) >= p.numbers.size()) {
                error = "V3S push_num index out of range"; return false;
            }
            break;
        case opcode::push_vec3:
            if (ins.arg2 < 0 || static_cast<std::size_t>(ins.arg2) >= p.vectors.size()) {
                error = "V3S push_vec3 index out of range"; return false;
            }
            break;
        case opcode::push_str:
            if (ins.arg2 < 0 || static_cast<std::size_t>(ins.arg2) >= p.strings.size()) {
                error = "V3S push_str index out of range"; return false;
            }
            break;
        case opcode::push_func:
        case opcode::call_fn:
            if (ins.arg2 < 0 || static_cast<std::size_t>(ins.arg2) >= p.entries.size()) {
                error = "V3S function entry index out of range"; return false;
            }
            break;
        case opcode::load_global:
        case opcode::store_global:
        case opcode::vec_set_global_c:
            if (ins.arg1 >= p.globals.size()) {
                error = "V3S global slot out of range"; return false;
            }
            break;
        case opcode::load_local:
        case opcode::store_local:
        case opcode::vec_set_local_c:
            if (ins.arg1 >= script_limits::max_locals) {
                error = "V3S local slot exceeds max_locals"; return false;
            }
            break;
        case opcode::call_builtin:
            if (ins.aux > 16u) {
                error = "V3S call_builtin argument count out of range"; return false;
            }
            break;
        case opcode::jmp:
        case opcode::jmp_if_false:
        case opcode::jmp_if_true:
        case opcode::jmp_if_false_keep:
        case opcode::jmp_if_true_keep:
            if (ins.arg2 < 0 || static_cast<std::size_t>(ins.arg2) > p.code.size()) {
                error = "V3S jump target out of range"; return false;
            }
            break;
        default: break;
        }
    }
    return true;
}

inline bool encode_program(const program& p, bytes& out, std::string& error) {
    if (!validate(p, error)) return false;
    const std::size_t hint = 64 + p.code.size() * sizeof(instruction) + p.numbers.size() * 8 + p.vectors.size() * 24 + p.source.size();
    v3d::detail::writer w(out, limits::max_script_bytes, hint);
    w.u32(member_magic::v3s_script);
    w.u32(member_version::v3s_script);
    const std::uint32_t flags = p.source.empty() ? program_flags::none : program_flags::has_source;
    w.u32(flags);

    w.count(p.strings.size());
    for (const auto& str : p.strings) w.string(str, limits::max_script_text_bytes);
    w.pod_array(p.numbers, [&](double v) { w.f64(v); });
    w.pod_array(p.vectors, [&](const dvec3& v) { w.vector(v); });

    w.count(p.globals.size());
    for (const auto& g : p.globals) {
        w.u32(g.name_id);
        w.u8(static_cast<std::uint8_t>(g.initial.type));
        w.u32(g.initial.str_id);
        w.f64(g.initial.x);
        w.f64(g.initial.y);
        w.f64(g.initial.z);
    }

    w.count(p.entries.size());
    for (const auto& e : p.entries) {
        w.u8(static_cast<std::uint8_t>(e.kind));
        w.u16(e.param_count);
        w.u16(e.local_count);
        w.u32(e.name_id);
        w.u32(e.code_offset);
        w.u32(e.code_length);
    }

    w.pod_array(p.code, [&](const instruction& ins) {
        w.u8(ins.op);
        w.u8(ins.aux);
        w.u16(ins.arg1);
        w.i32(ins.arg2);
    });
    if (flags & program_flags::has_source) w.string(p.source, limits::max_script_text_bytes);

    if (!w.ok()) { error = "V3S program exceeds binary size limit"; out.clear(); return false; }
    return true;
}

inline bool decode_program(const void* data, std::size_t size, program& out, std::string& error) {
    out = program{};
    v3d::detail::reader r(static_cast<const std::uint8_t*>(data), size);
    if (r.u32() != member_magic::v3s_script || !r.ok()) {
        error = "invalid V3S script magic"; return false;
    }
    if (r.u32() != member_version::v3s_script || !r.ok()) {
        error = "unsupported V3S script version"; return false;
    }
    const std::uint32_t flags = r.u32();
    if (!r.ok()) { error = "truncated V3S flags"; return false; }
    if (flags & ~program_flags::has_source) { error = "unsupported V3S flags"; return false; }

    std::uint32_t n = r.count(script_limits::max_strings);
    if (!r.ok()) { error = "invalid V3S string count"; return false; }
    out.strings.resize(n);
    for (auto& str : out.strings) {
        str = r.string(limits::max_script_text_bytes);
        if (!r.ok()) { error = "truncated V3S string table"; return false; }
    }

    if (!r.pod_array(out.numbers, script_limits::max_numbers, [&]() { return r.f64(); }) ||
        !r.pod_array(out.vectors, script_limits::max_vectors, [&]() { return r.vector(); })) {
        error = "truncated V3S constant tables"; return false;
    }

    n = r.count(script_limits::max_globals);
    if (!r.ok()) { error = "invalid V3S global count"; return false; }
    out.globals.resize(n);
    for (auto& g : out.globals) {
        g.name_id = r.u32();
        const std::uint8_t vt = r.u8();
        g.initial.str_id = r.u32();
        g.initial.x = r.f64();
        g.initial.y = r.f64();
        g.initial.z = r.f64();
        if (!r.ok() || vt > static_cast<std::uint8_t>(value_type::func_val)) {
            error = "invalid V3S global table"; return false;
        }
        g.initial.type = static_cast<value_type>(vt);
    }

    n = r.count(script_limits::max_entries);
    if (!r.ok()) { error = "invalid V3S entry count"; return false; }
    out.entries.resize(n);
    for (auto& e : out.entries) {
        const std::uint8_t ek = r.u8();
        e.param_count = r.u16();
        e.local_count = r.u16();
        e.name_id = r.u32();
        e.code_offset = r.u32();
        e.code_length = r.u32();
        if (!r.ok() || ek > static_cast<std::uint8_t>(event_kind::on_init)) {
            error = "invalid V3S entry table"; return false;
        }
        e.kind = static_cast<event_kind>(ek);
    }

    if (!r.pod_array(out.code, script_limits::max_instructions, [&]() {
            instruction ins;
            ins.op = r.u8();
            ins.aux = r.u8();
            ins.arg1 = r.u16();
            ins.arg2 = r.i32();
            return ins;
        })) {
        error = "truncated V3S bytecode"; return false;
    }
    if (flags & program_flags::has_source) {
        out.source = r.string(limits::max_script_text_bytes);
        if (!r.ok()) { error = "truncated V3S source text"; return false; }
    }
    if (!r.end()) { error = "trailing bytes in V3S script"; return false; }
    return validate(out, error);
}

// ============================================================================
// 8.2 V3S Import Preprocessor (copy-paste expansion for `import "name.v3s"`)
// ============================================================================

using import_resolver_fn = std::function<bool(std::string_view /*name*/, std::string& /*out_source*/)>;

namespace preprocess_detail {

inline bool expand_recursive(std::string_view source, const import_resolver_fn& resolver,
                             std::vector<std::string>& include_stack,
                             std::string& out, std::string& error, std::uint32_t max_depth) {
    if (include_stack.size() > max_depth) {
        error = "V3S import depth exceeded (possible circular import)";
        return false;
    }
    std::size_t pos = 0;
    while (pos < source.size()) {
        std::size_t line_end = source.find('\n', pos);
        const bool has_nl = (line_end != std::string_view::npos);
        std::string_view line = has_nl ? source.substr(pos, line_end - pos) : source.substr(pos);
        pos = has_nl ? line_end + 1 : source.size();

        // Trim leading whitespace to check for `import "..."`
        std::size_t p = 0;
        while (p < line.size() && (line[p] == ' ' || line[p] == '\t' || line[p] == '\r')) ++p;
        std::string_view trimmed = line.substr(p);
        if (trimmed.size() >= 8 && trimmed.compare(0, 6, "import") == 0 &&
            (trimmed[6] == ' ' || trimmed[6] == '\t' || trimmed[6] == '"')) {
            std::size_t q1 = trimmed.find('"', 6);
            std::size_t q2 = (q1 != std::string_view::npos) ? trimmed.find('"', q1 + 1) : std::string_view::npos;
            if (q1 == std::string_view::npos || q2 == std::string_view::npos || q2 == q1 + 1) {
                error = "Invalid V3S import syntax; expected import \"filename.v3s\"";
                return false;
            }
            const std::string target(trimmed.substr(q1 + 1, q2 - q1 - 1));
            for (const auto& active : include_stack) {
                if (active == target) {
                    error = "Circular V3S import detected: " + target;
                    return false;
                }
            }
            if (!resolver) {
                error = "Cannot resolve import \"" + target + "\" without an import resolver";
                return false;
            }
            std::string imported;
            if (!resolver(target, imported)) {
                error = "Imported V3S file not found: " + target;
                return false;
            }
            include_stack.push_back(target);
            const bool ok = expand_recursive(imported, resolver, include_stack, out, error, max_depth);
            include_stack.pop_back();
            if (!ok) return false;
            out.push_back('\n');
            if (out.size() > limits::max_script_text_bytes) {
                error = "Expanded V3S source exceeds size limit";
                return false;
            }
            continue;
        }

        out.append(line.data(), line.size());
        if (has_nl) out.push_back('\n');
        if (out.size() > limits::max_script_text_bytes) {
            error = "Expanded V3S source exceeds size limit";
            return false;
        }
    }
    return true;
}

} // namespace preprocess_detail

inline bool preprocess_imports(std::string_view source, const import_resolver_fn& resolver,
                               std::string& out_expanded, std::string& error,
                               std::uint32_t max_depth = script_limits::max_import_depth) {
    out_expanded.clear();
    out_expanded.reserve(source.size());
    std::vector<std::string> stack;
    return preprocess_detail::expand_recursive(source, resolver, stack, out_expanded, error, max_depth);
}

// ============================================================================
// 8.3 V3S Language Compiler (Model-centric, Static Type Inference, Python-style)
// ============================================================================
//
// Example V3S script:
//   import "helpers.v3s"
//   model cube = find("Kyvosworld", "Cube")
//   origin = cube.pos
//   axis = vec3(1, 0, 0)
//   moved = false
//
//   fn update_cube(dt) {
//       p = get_player_pos()
//       if (in_axis_range(p, origin, axis, 3.0)) {
//           if (!moved) {
//               cube.pos = origin + vec3(0, 3, 0)
//               moved = true
//           }
//       } else {
//           if (moved) {
//               cube.pos = origin
//               moved = false
//           }
//       }
//   }
//
//   cube.tick(update_cube)
// ============================================================================

namespace compiler_detail {

enum class tok_kind : std::uint8_t {
    eof = 0, ident, number, string,
    kw_var, kw_let, kw_model, kw_fn, kw_on, kw_if, kw_else, kw_while, kw_for,
    kw_return, kw_break, kw_continue, kw_true, kw_false, kw_null,
    lparen, rparen, lbrace, rbrace, comma, semi, dot,
    plus, minus, star, slash, percent, bang,
    assign, plus_assign, minus_assign, star_assign, slash_assign,
    eq, neq, lt, lte, gt, gte, and_and, or_or
};

struct token {
    tok_kind kind = tok_kind::eof;
    std::uint32_t line = 1;
    std::string text;
    double num_val = 0.0;
};

struct lexer {
    std::string_view src;
    std::size_t pos = 0;
    std::uint32_t line = 1;

    static bool is_ident_start(char c) noexcept {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
    }
    static bool is_ident_char(char c) noexcept {
        return is_ident_start(c) || (c >= '0' && c <= '9');
    }

    void skip_ws() {
        while (pos < src.size()) {
            const char c = src[pos];
            if (c == ' ' || c == '\t' || c == '\r') { ++pos; }
            else if (c == '\n') { ++pos; ++line; }
            else if (c == '/' && pos + 1 < src.size() && src[pos + 1] == '/') {
                pos += 2;
                while (pos < src.size() && src[pos] != '\n') ++pos;
            } else if (c == '#') {
                ++pos;
                while (pos < src.size() && src[pos] != '\n') ++pos;
            } else if (c == '/' && pos + 1 < src.size() && src[pos + 1] == '*') {
                pos += 2;
                while (pos + 1 < src.size() && !(src[pos] == '*' && src[pos + 1] == '/')) {
                    if (src[pos] == '\n') ++line;
                    ++pos;
                }
                if (pos + 1 < src.size()) pos += 2;
            } else {
                break;
            }
        }
    }

    bool tokenize(std::vector<token>& out, std::string& error) {
        out.clear();
        while (true) {
            skip_ws();
            if (pos >= src.size()) { out.push_back(token{tok_kind::eof, line, {}, 0.0}); return true; }
            const char c = src[pos];
            const std::uint32_t start_line = line;

            if (is_ident_start(c)) {
                const std::size_t start = pos++;
                while (pos < src.size() && is_ident_char(src[pos])) ++pos;
                std::string id(src.substr(start, pos - start));
                tok_kind k = tok_kind::ident;
                if      (id == "var")      k = tok_kind::kw_var;
                else if (id == "let")      k = tok_kind::kw_let;
                else if (id == "model")    k = tok_kind::kw_model;
                else if (id == "fn")       k = tok_kind::kw_fn;
                else if (id == "on")       k = tok_kind::kw_on;
                else if (id == "if")       k = tok_kind::kw_if;
                else if (id == "else")     k = tok_kind::kw_else;
                else if (id == "while")    k = tok_kind::kw_while;
                else if (id == "for")      k = tok_kind::kw_for;
                else if (id == "return")   k = tok_kind::kw_return;
                else if (id == "break")    k = tok_kind::kw_break;
                else if (id == "continue") k = tok_kind::kw_continue;
                else if (id == "true")     k = tok_kind::kw_true;
                else if (id == "false")    k = tok_kind::kw_false;
                else if (id == "null")     k = tok_kind::kw_null;
                out.push_back(token{k, start_line, std::move(id), 0.0});
                continue;
            }

            if ((c >= '0' && c <= '9') || (c == '.' && pos + 1 < src.size() && src[pos + 1] >= '0' && src[pos + 1] <= '9')) {
                const std::size_t start = pos;
                bool seen_dot = false;
                while (pos < src.size()) {
                    const char d = src[pos];
                    if (d >= '0' && d <= '9') { ++pos; }
                    else if (d == '.' && !seen_dot) { seen_dot = true; ++pos; }
                    else break;
                }
                std::string num_s(src.substr(start, pos - start));
                char* endp = nullptr;
                const double val = std::strtod(num_s.c_str(), &endp);
                if (!endp || !std::isfinite(val)) {
                    error = "Invalid number literal at line " + std::to_string(start_line); return false;
                }
                out.push_back(token{tok_kind::number, start_line, std::move(num_s), val});
                continue;
            }

            if (c == '"' || c == '\'') {
                const char quote = c;
                ++pos;
                std::string s;
                bool closed = false;
                while (pos < src.size()) {
                    const char ch = src[pos++];
                    if (ch == quote) { closed = true; break; }
                    if (ch == '\n') ++line;
                    if (ch == '\\' && pos < src.size()) {
                        const char esc = src[pos++];
                        if      (esc == 'n')  s.push_back('\n');
                        else if (esc == 't')  s.push_back('\t');
                        else if (esc == 'r')  s.push_back('\r');
                        else if (esc == '\\') s.push_back('\\');
                        else if (esc == '"')  s.push_back('"');
                        else if (esc == '\'') s.push_back('\'');
                        else s.push_back(esc);
                    } else {
                        s.push_back(ch);
                    }
                }
                if (!closed) { error = "Unterminated string literal at line " + std::to_string(start_line); return false; }
                out.push_back(token{tok_kind::string, start_line, std::move(s), 0.0});
                continue;
            }

            const char next = (pos + 1 < src.size()) ? src[pos + 1] : '\0';
            auto emit1 = [&](tok_kind k) { out.push_back(token{k, start_line, {}, 0.0}); ++pos; };
            auto emit2 = [&](tok_kind k) { out.push_back(token{k, start_line, {}, 0.0}); pos += 2; };

            if      (c == '(') emit1(tok_kind::lparen);
            else if (c == ')') emit1(tok_kind::rparen);
            else if (c == '{') emit1(tok_kind::lbrace);
            else if (c == '}') emit1(tok_kind::rbrace);
            else if (c == ',') emit1(tok_kind::comma);
            else if (c == ';') emit1(tok_kind::semi);
            else if (c == '.') emit1(tok_kind::dot);
            else if (c == '%') emit1(tok_kind::percent);
            else if (c == '+' && next == '=') emit2(tok_kind::plus_assign);
            else if (c == '+') emit1(tok_kind::plus);
            else if (c == '-' && next == '=') emit2(tok_kind::minus_assign);
            else if (c == '-') emit1(tok_kind::minus);
            else if (c == '*' && next == '=') emit2(tok_kind::star_assign);
            else if (c == '*') emit1(tok_kind::star);
            else if (c == '/' && next == '=') emit2(tok_kind::slash_assign);
            else if (c == '/') emit1(tok_kind::slash);
            else if (c == '=' && next == '=') emit2(tok_kind::eq);
            else if (c == '=') emit1(tok_kind::assign);
            else if (c == '!' && next == '=') emit2(tok_kind::neq);
            else if (c == '!') emit1(tok_kind::bang);
            else if (c == '<' && next == '=') emit2(tok_kind::lte);
            else if (c == '<') emit1(tok_kind::lt);
            else if (c == '>' && next == '=') emit2(tok_kind::gte);
            else if (c == '>') emit1(tok_kind::gt);
            else if (c == '&' && next == '&') emit2(tok_kind::and_and);
            else if (c == '|' && next == '|') emit2(tok_kind::or_or);
            else {
                error = "Unexpected character '" + std::string(1, c) + "' at line " + std::to_string(start_line);
                return false;
            }
        }
    }
};

struct builtin_info {
    builtin_id id;
    std::uint8_t min_args;
    std::uint8_t max_args;
    value_type return_type;
};

inline bool lookup_builtin(std::string_view name, builtin_info& out) {
    struct entry { const char* name; builtin_info info; };
    static constexpr entry table[] = {
        {"abs",                 {builtin_id::fn_abs,                 1, 1, value_type::number}},
        {"min",                 {builtin_id::fn_min,                 2, 2, value_type::number}},
        {"max",                 {builtin_id::fn_max,                 2, 2, value_type::number}},
        {"clamp",               {builtin_id::fn_clamp,               3, 3, value_type::number}},
        {"lerp",                {builtin_id::fn_lerp,                3, 3, value_type::null_val}},
        {"sin",                 {builtin_id::fn_sin,                 1, 1, value_type::number}},
        {"cos",                 {builtin_id::fn_cos,                 1, 1, value_type::number}},
        {"tan",                 {builtin_id::fn_tan,                 1, 1, value_type::number}},
        {"asin",                {builtin_id::fn_asin,                1, 1, value_type::number}},
        {"acos",                {builtin_id::fn_acos,                1, 1, value_type::number}},
        {"atan2",               {builtin_id::fn_atan2,               2, 2, value_type::number}},
        {"pow",                 {builtin_id::fn_pow,                 2, 2, value_type::number}},
        {"sqrt",                {builtin_id::fn_sqrt,                1, 1, value_type::number}},
        {"floor",               {builtin_id::fn_floor,               1, 1, value_type::number}},
        {"ceil",                {builtin_id::fn_ceil,                1, 1, value_type::number}},
        {"round",               {builtin_id::fn_round,               1, 1, value_type::number}},
        {"sign",                {builtin_id::fn_sign,                1, 1, value_type::number}},
        {"rad",                 {builtin_id::fn_rad,                 1, 1, value_type::number}},
        {"deg",                 {builtin_id::fn_deg,                 1, 1, value_type::number}},
        {"random",              {builtin_id::fn_random,              0, 0, value_type::number}},
        {"random_range",        {builtin_id::fn_random_range,        2, 2, value_type::number}},
        {"smoothstep",          {builtin_id::fn_smoothstep,          3, 3, value_type::number}},
        {"dot",                 {builtin_id::fn_dot,                 2, 2, value_type::number}},
        {"cross",               {builtin_id::fn_cross,               2, 2, value_type::vec3_val}},
        {"length",              {builtin_id::fn_length,              1, 1, value_type::number}},
        {"distance",            {builtin_id::fn_distance,            2, 2, value_type::number}},
        {"normalize",           {builtin_id::fn_normalize,           1, 1, value_type::vec3_val}},
        {"reflect",             {builtin_id::fn_reflect,             2, 2, value_type::vec3_val}},
        {"angle",               {builtin_id::fn_angle,               2, 2, value_type::number}},
        {"look_at",             {builtin_id::fn_look_at,             2, 2, value_type::vec3_val}},
        {"axis_dist",           {builtin_id::fn_axis_dist,           3, 3, value_type::number}},
        {"in_axis_range",       {builtin_id::fn_in_axis_range,       4, 5, value_type::boolean}},
        // Strings
        {"str",                 {builtin_id::fn_str,                 1, 1, value_type::string_val}},
        {"str_len",             {builtin_id::fn_str_len,             1, 1, value_type::number}},
        {"str_contains",        {builtin_id::fn_str_contains,        2, 2, value_type::boolean}},
        // Input & Player Control
        {"is_key_down",         {builtin_id::fn_is_key_down,         1, 1, value_type::boolean}},
        {"is_key_pressed",      {builtin_id::fn_is_key_pressed,      1, 1, value_type::boolean}},
        {"get_player_rot",      {builtin_id::fn_get_player_rot,      0, 0, value_type::vec3_val}},
        {"get_player_forward",  {builtin_id::fn_get_player_forward,  0, 0, value_type::vec3_val}},
        {"get_player_velocity", {builtin_id::fn_get_player_velocity, 0, 0, value_type::vec3_val}},
        {"set_player_pos",      {builtin_id::fn_set_player_pos,      1, 1, value_type::boolean}},
        {"set_player_rot",      {builtin_id::fn_set_player_rot,      1, 1, value_type::boolean}},
        {"add_player_impulse",  {builtin_id::fn_add_player_impulse,  1, 1, value_type::boolean}},
        // Raycast
        {"raycast",             {builtin_id::fn_raycast,             3, 3, value_type::boolean}},
        {"raycast_point",       {builtin_id::fn_raycast_point,       0, 0, value_type::vec3_val}},
        {"raycast_normal",      {builtin_id::fn_raycast_normal,      0, 0, value_type::vec3_val}},
        {"raycast_dist",        {builtin_id::fn_raycast_dist,        0, 0, value_type::number}},
        {"raycast_model",       {builtin_id::fn_raycast_model,       0, 0, value_type::model_val}},
        // Shared Game State
        {"set_state",           {builtin_id::fn_set_state,           2, 2, value_type::boolean}},
        {"get_state_num",       {builtin_id::fn_get_state_num,       1, 2, value_type::number}},
        {"get_state_str",       {builtin_id::fn_get_state_str,       1, 2, value_type::string_val}},
        {"get_state_bool",      {builtin_id::fn_get_state_bool,      1, 2, value_type::boolean}},
        {"has_state",           {builtin_id::fn_has_state,           1, 1, value_type::boolean}},
        {"clear_state",         {builtin_id::fn_clear_state,         1, 1, value_type::boolean}},
        // Timers
        {"after",               {builtin_id::fn_after,               2, 2, value_type::number}},
        {"every",               {builtin_id::fn_every,               2, 2, value_type::number}},
        {"cancel_timer",        {builtin_id::fn_cancel_timer,        1, 1, value_type::boolean}},
        // HUD / UI
        {"show_message",        {builtin_id::fn_show_message,        1, 2, value_type::boolean}},
        {"set_hud_text",        {builtin_id::fn_set_hud_text,        2, 2, value_type::boolean}},
        {"clear_hud_text",      {builtin_id::fn_clear_hud_text,      1, 1, value_type::boolean}},
        {"set_hud_bar",         {builtin_id::fn_set_hud_bar,         3, 4, value_type::boolean}},
        // World / Environment / 2D Audio
        {"play_sound_2d",       {builtin_id::fn_play_sound_2d,       1, 3, value_type::boolean}},
        {"set_time_of_day",     {builtin_id::fn_set_time_of_day,     1, 1, value_type::boolean}},
        {"get_time_of_day",     {builtin_id::fn_get_time_of_day,     0, 0, value_type::number}},
        {"set_weather",         {builtin_id::fn_set_weather,         1, 2, value_type::boolean}},
        {"set_time_scale",      {builtin_id::fn_set_time_scale,      1, 1, value_type::boolean}},
        {"find",                {builtin_id::fn_find_model,          2, 2, value_type::model_val}},
        {"get_player_pos",      {builtin_id::fn_get_player_pos,      0, 0, value_type::vec3_val}},
        {"get_pos",             {builtin_id::fn_get_pos,             1, 1, value_type::vec3_val}},
        {"get_rot",             {builtin_id::fn_get_rot,             1, 1, value_type::vec3_val}},
        {"get_scale",           {builtin_id::fn_get_scale,           1, 1, value_type::vec3_val}},
        {"get_forward",         {builtin_id::fn_get_forward,         1, 1, value_type::vec3_val}},
        {"exists",              {builtin_id::fn_exists,              1, 1, value_type::boolean}},
        {"get_time",            {builtin_id::fn_get_time,            0, 0, value_type::number}},
        {"set_pos",             {builtin_id::fn_set_pos,             2, 2, value_type::boolean}},
        {"move",                {builtin_id::fn_move,                2, 2, value_type::boolean}},
        {"set_rot",             {builtin_id::fn_set_rot,             2, 2, value_type::boolean}},
        {"rotate",              {builtin_id::fn_rotate,              2, 2, value_type::boolean}},
        {"set_scale",           {builtin_id::fn_set_scale,           2, 2, value_type::boolean}},
        {"move_towards",        {builtin_id::fn_move_towards,        3, 3, value_type::vec3_val}},
        {"spawn",               {builtin_id::fn_spawn,               5, 5, value_type::boolean}},
        {"destroy",             {builtin_id::fn_destroy,             1, 1, value_type::boolean}},
        {"set_visible",         {builtin_id::fn_set_visible,         2, 2, value_type::boolean}},
        {"set_collision",       {builtin_id::fn_set_collision,       2, 2, value_type::boolean}},
        {"set_material",        {builtin_id::fn_set_material,        3, 3, value_type::boolean}},
        {"set_material_scalar", {builtin_id::fn_set_material_scalar, 4, 4, value_type::boolean}},
        {"set_material_color",  {builtin_id::fn_set_material_color,  7, 7, value_type::boolean}},
        {"play_anim",           {builtin_id::fn_play_anim,           2, 4, value_type::boolean}},
        {"stop_anim",           {builtin_id::fn_stop_anim,           1, 1, value_type::boolean}},
        {"set_anim_rate",       {builtin_id::fn_set_anim_rate,       2, 2, value_type::boolean}},
        {"play_sound",          {builtin_id::fn_play_sound,          2, 2, value_type::boolean}},
        {"add_impulse",         {builtin_id::fn_add_impulse,         2, 2, value_type::boolean}},
        {"emit_event",          {builtin_id::fn_emit_event,          1, 1, value_type::boolean}},
        {"log",                 {builtin_id::fn_log,                 1, 1, value_type::null_val}},
    };
    for (const auto& e : table) {
        if (name == e.name) { out = e.info; return true; }
    }
    return false;
}

inline bool lookup_model_method(std::string_view name, builtin_info& out) {
    struct entry { const char* name; builtin_info info; };
    // min_args/max_args exclude the implicit receiver model (1st arg pushed automatically).
    static constexpr entry table[] = {
        {"spawn",               {builtin_id::fn_model_spawn,           3, 3, value_type::model_val}},
        {"set_pos",             {builtin_id::fn_model_set_pos,         1, 1, value_type::boolean}},
        {"move",                {builtin_id::fn_model_move,            1, 1, value_type::boolean}},
        {"set_rot",             {builtin_id::fn_model_set_rot,         1, 1, value_type::boolean}},
        {"rotate",              {builtin_id::fn_model_rotate,          1, 1, value_type::boolean}},
        {"set_scale",           {builtin_id::fn_model_set_scale,       1, 1, value_type::boolean}},
        {"set_visible",         {builtin_id::fn_model_set_visible,     1, 1, value_type::boolean}},
        {"set_collision",       {builtin_id::fn_model_set_collision,   1, 1, value_type::boolean}},
        {"set_material",        {builtin_id::fn_model_set_material,    2, 2, value_type::boolean}},
        {"set_material_scalar", {builtin_id::fn_model_set_mat_scalar,  3, 3, value_type::boolean}},
        {"set_material_color",  {builtin_id::fn_model_set_mat_color,   6, 6, value_type::boolean}},
        {"play_anim",           {builtin_id::fn_model_play_anim,       1, 3, value_type::boolean}},
        {"stop_anim",           {builtin_id::fn_model_stop_anim,       0, 0, value_type::boolean}},
        {"set_anim_rate",       {builtin_id::fn_model_set_anim_rate,   1, 1, value_type::boolean}},
        {"add_impulse",         {builtin_id::fn_model_add_impulse,     1, 1, value_type::boolean}},
        {"set_physics",         {builtin_id::fn_model_set_physics,     1, 1, value_type::boolean}},
        {"set_velocity",        {builtin_id::fn_model_set_velocity,    1, 1, value_type::boolean}},
        {"get_velocity",        {builtin_id::fn_model_get_velocity,    0, 0, value_type::vec3_val}},
        {"look_at",             {builtin_id::fn_model_look_at,         1, 1, value_type::boolean}},
        {"distance_to",         {builtin_id::fn_model_distance_to,     1, 1, value_type::number}},
        {"destroy",             {builtin_id::fn_model_destroy,         0, 0, value_type::boolean}},
        {"exists",              {builtin_id::fn_model_exists,          0, 0, value_type::boolean}},
        {"tick",                {builtin_id::fn_model_bind_tick,       1, 1, value_type::boolean}},
        {"start",               {builtin_id::fn_model_bind_start,      1, 1, value_type::boolean}},
        {"interact",            {builtin_id::fn_model_bind_interact,   1, 1, value_type::boolean}},
        {"enter",               {builtin_id::fn_model_bind_enter,      1, 1, value_type::boolean}},
        {"exit",                {builtin_id::fn_model_bind_exit,       1, 1, value_type::boolean}},
        {"on",                  {builtin_id::fn_model_bind_event,      2, 2, value_type::boolean}},
    };
    for (const auto& e : table) {
        if (name == e.name) { out = e.info; return true; }
    }
    return false;
}

inline bool lookup_model_getter(std::string_view prop, builtin_id& id, value_type& vt) {
    if (prop == "pos" || prop == "position") { id = builtin_id::fn_model_get_pos;       vt = value_type::vec3_val; return true; }
    if (prop == "rot" || prop == "rotation") { id = builtin_id::fn_model_get_rot;       vt = value_type::vec3_val; return true; }
    if (prop == "scale")                     { id = builtin_id::fn_model_get_scale;     vt = value_type::vec3_val; return true; }
    if (prop == "forward")                   { id = builtin_id::fn_model_get_forward;   vt = value_type::vec3_val; return true; }
    if (prop == "visible")                   { id = builtin_id::fn_model_get_visible;   vt = value_type::boolean;  return true; }
    if (prop == "collision")                 { id = builtin_id::fn_model_get_collision; vt = value_type::boolean;  return true; }
    return false;
}

inline bool lookup_model_setter(std::string_view prop, builtin_id& id, value_type& expected_vt) {
    if (prop == "pos" || prop == "position") { id = builtin_id::fn_model_set_pos;       expected_vt = value_type::vec3_val; return true; }
    if (prop == "rot" || prop == "rotation") { id = builtin_id::fn_model_set_rot;       expected_vt = value_type::vec3_val; return true; }
    if (prop == "scale")                     { id = builtin_id::fn_model_set_scale;     expected_vt = value_type::vec3_val; return true; }
    if (prop == "visible")                   { id = builtin_id::fn_model_set_visible;   expected_vt = value_type::boolean;  return true; }
    if (prop == "collision")                 { id = builtin_id::fn_model_set_collision; expected_vt = value_type::boolean;  return true; }
    return false;
}

struct parser {
    const std::vector<token>& toks;
    std::size_t idx = 0;
    program& prog;
    std::string& error;

    struct var_slot {
        std::uint16_t slot = 0;
        value_type type = value_type::null_val; // null_val means untyped/dynamic (e.g. function param)
    };

    std::unordered_map<std::string, std::uint32_t>   str_map;
    std::unordered_map<std::uint64_t, std::uint32_t> num_map;
    std::unordered_map<std::string, var_slot>        global_vars;
    std::unordered_map<std::string, std::uint32_t> fn_map;
    std::unordered_map<std::string, var_slot>      local_vars;
    std::uint16_t next_local = 0;
    bool in_function = false;

    struct loop_ctx {
        std::uint32_t continue_target = 0;
        bool deferred_continue = false;
        std::vector<std::uint32_t> continue_patches;
        std::vector<std::uint32_t> break_patches;
    };
    std::vector<loop_ctx> loops;

    const token& peek(std::size_t ahead = 0) const {
        return (idx + ahead < toks.size()) ? toks[idx + ahead] : toks.back();
    }
    const token& advance() {
        const token& t = peek();
        if (idx + 1 < toks.size()) ++idx;
        return t;
    }
    bool match(tok_kind k) {
        if (peek().kind == k) { advance(); return true; }
        return false;
    }
    void skip_optional_semi() { while (match(tok_kind::semi)) {} }

    bool expect(tok_kind k, const char* what) {
        if (peek().kind == k) { advance(); return true; }
        error = std::string("Expected ") + what + " at line " + std::to_string(peek().line);
        return false;
    }

    std::uint32_t intern_str(const std::string& s) {
        auto it = str_map.find(s);
        if (it != str_map.end()) return it->second;
        const std::uint32_t id = static_cast<std::uint32_t>(prog.strings.size());
        prog.strings.push_back(s);
        str_map.emplace(s, id);
        return id;
    }
    std::uint32_t add_num(double v) {
        std::uint64_t bits = 0;
        std::memcpy(&bits, &v, sizeof(double));
        auto it = num_map.find(bits);
        if (it != num_map.end()) return it->second;
        const std::uint32_t id = static_cast<std::uint32_t>(prog.numbers.size());
        prog.numbers.push_back(v);
        num_map.emplace(bits, id);
        return id;
    }
    std::uint32_t emit(opcode op, std::uint8_t aux = 0, std::uint16_t arg1 = 0, std::int32_t arg2 = 0) {
        const std::uint32_t pos = static_cast<std::uint32_t>(prog.code.size());
        prog.code.push_back(instruction{static_cast<std::uint8_t>(op), aux, arg1, arg2});
        return pos;
    }
    void patch_jmp(std::uint32_t instr_idx, std::uint32_t target) {
        prog.code[instr_idx].arg2 = static_cast<std::int32_t>(target);
    }

    static bool types_compatible(value_type expected, value_type actual) noexcept {
        if (expected == value_type::null_val || actual == value_type::null_val) return true;
        return expected == actual;
    }

    bool declare_global(const std::string& name, value_type vt, std::uint16_t& out_slot) {
        auto it = global_vars.find(name);
        if (it != global_vars.end()) {
            if (!types_compatible(it->second.type, vt)) {
                error = "Type mismatch for '" + name + "': expected " + value_type_name(it->second.type)
                      + ", got " + value_type_name(vt) + " at line " + std::to_string(peek().line);
                return false;
            }
            if (it->second.type == value_type::null_val && vt != value_type::null_val) {
                it->second.type = vt;
                prog.globals[it->second.slot].initial.type = vt;
            }
            out_slot = it->second.slot;
            return true;
        }
        if (prog.globals.size() >= script_limits::max_globals) {
            error = "Too many V3S global variables"; return false;
        }
        out_slot = static_cast<std::uint16_t>(prog.globals.size());
        var_decl gd;
        gd.name_id = intern_str(name);
        gd.initial.type = vt;
        prog.globals.push_back(gd);
        global_vars.emplace(name, var_slot{out_slot, vt});
        return true;
    }

    bool declare_local(const std::string& name, value_type vt, std::uint16_t& out_slot) {
        auto it = local_vars.find(name);
        if (it != local_vars.end()) {
            if (!types_compatible(it->second.type, vt)) {
                error = "Type mismatch for local '" + name + "': expected " + value_type_name(it->second.type)
                      + ", got " + value_type_name(vt) + " at line " + std::to_string(peek().line);
                return false;
            }
            if (it->second.type == value_type::null_val && vt != value_type::null_val) {
                it->second.type = vt;
            }
            out_slot = it->second.slot;
            return true;
        }
        if (next_local >= script_limits::max_locals) {
            error = "Too many local variables in function"; return false;
        }
        out_slot = next_local++;
        local_vars.emplace(name, var_slot{out_slot, vt});
        return true;
    }

    bool compile_program() {
        // Pre-pass: register all `fn name(...)` signatures so top-level `cube.tick(fn)` can reference
        // functions declared before or after it.
        std::vector<std::size_t> fn_positions;
        std::vector<std::size_t> on_positions;
        std::vector<std::size_t> top_stmt_positions;

        // First scan top-level declarations to pre-register function names and indices.
        {
            std::size_t scan = 0;
            int brace_depth = 0;
            while (scan < toks.size() && toks[scan].kind != tok_kind::eof) {
                const tok_kind k = toks[scan].kind;
                if (k == tok_kind::lbrace) { ++brace_depth; ++scan; continue; }
                if (k == tok_kind::rbrace) { if (brace_depth > 0) --brace_depth; ++scan; continue; }
                if (brace_depth == 0 && k == tok_kind::kw_fn && scan + 1 < toks.size() && toks[scan + 1].kind == tok_kind::ident) {
                    const std::string& fname = toks[scan + 1].text;
                    if (fn_map.count(fname)) {
                        error = "Duplicate function '" + fname + "' at line " + std::to_string(toks[scan].line);
                        return false;
                    }
                    std::uint16_t pcount = 0;
                    std::size_t p = scan + 2;
                    if (p < toks.size() && toks[p].kind == tok_kind::lparen) {
                        ++p;
                        if (p < toks.size() && toks[p].kind != tok_kind::rparen) {
                            while (p < toks.size() && toks[p].kind != tok_kind::rparen) {
                                if (toks[p].kind == tok_kind::ident) ++pcount;
                                ++p;
                            }
                        }
                    }
                    entry_point ep;
                    ep.kind = event_kind::function;
                    ep.name_id = intern_str(fname);
                    ep.param_count = pcount;
                    const std::uint32_t eidx = static_cast<std::uint32_t>(prog.entries.size());
                    prog.entries.push_back(ep);
                    fn_map.emplace(fname, eidx);
                }
                ++scan;
            }
        }

        // Reserve an `on_init` entry point for top-level statements (model declarations, globals, cube.tick(fn)).
        const std::uint32_t init_entry_idx = static_cast<std::uint32_t>(prog.entries.size());
        {
            entry_point init_ep;
            init_ep.kind = event_kind::on_init;
            init_ep.name_id = intern_str("__init__");
            prog.entries.push_back(init_ep);
        }

        // We collect top-level statement token ranges vs fn/on blocks so `on_init` has contiguous bytecode!
        // Approach: compile top-level statements into `init_code` first (skipping fn/on bodies and recording their token offsets),
        // then compile all fn/on bodies cleanly.
        struct deferred_block { bool is_fn; std::size_t start_tok; std::size_t end_tok; };
        std::vector<deferred_block> deferred;

        in_function = false;
        const std::uint32_t init_start = static_cast<std::uint32_t>(prog.code.size());
        while (peek().kind != tok_kind::eof) {
            skip_optional_semi();
            if (peek().kind == tok_kind::eof) break;

            if (peek().kind == tok_kind::kw_fn || peek().kind == tok_kind::kw_on) {
                const bool is_fn = (peek().kind == tok_kind::kw_fn);
                const std::size_t b_start = idx;
                // Skip header to '{' and balanced '}'
                while (peek().kind != tok_kind::eof && peek().kind != tok_kind::lbrace) advance();
                if (peek().kind != tok_kind::lbrace) {
                    error = "Expected '{' for function/event block at line " + std::to_string(peek().line);
                    return false;
                }
                int depth = 0;
                do {
                    if (peek().kind == tok_kind::lbrace) ++depth;
                    else if (peek().kind == tok_kind::rbrace) --depth;
                    advance();
                } while (depth > 0 && peek().kind != tok_kind::eof);
                deferred.push_back(deferred_block{is_fn, b_start, idx});
            } else {
                if (!parse_statement()) return false;
            }
        }
        emit(opcode::push_null);
        emit(opcode::ret);
        prog.entries[init_entry_idx].code_offset = init_start;
        prog.entries[init_entry_idx].code_length = static_cast<std::uint32_t>(prog.code.size()) - init_start;

        // Now compile all deferred `fn` and `on` blocks (all globals & models are already declared with static types!).
        for (const auto& blk : deferred) {
            idx = blk.start_tok;
            if (blk.is_fn) {
                if (!parse_fn_decl()) return false;
            } else {
                if (!parse_on_decl()) return false;
            }
        }
        return true;
    }

    bool parse_fn_decl() {
        advance(); // 'fn'
        if (peek().kind != tok_kind::ident) {
            error = "Expected function name at line " + std::to_string(peek().line); return false;
        }
        const std::string fname = advance().text;
        const auto it = fn_map.find(fname);
        if (it == fn_map.end()) { error = "Internal: function not pre-registered: " + fname; return false; }
        const std::uint32_t eidx = it->second;

        if (!expect(tok_kind::lparen, "'('")) return false;
        local_vars.clear();
        next_local = 0;
        in_function = true;

        std::uint16_t params = 0;
        if (peek().kind != tok_kind::rparen) {
            do {
                if (peek().kind != tok_kind::ident) {
                    error = "Expected parameter name at line " + std::to_string(peek().line); return false;
                }
                std::uint16_t slot = 0;
                if (!declare_local(advance().text, value_type::null_val, slot)) return false;
                ++params;
            } while (match(tok_kind::comma));
        }
        if (!expect(tok_kind::rparen, "')'")) return false;
        if (!expect(tok_kind::lbrace, "'{'")) return false;

        const std::uint32_t start_pc = static_cast<std::uint32_t>(prog.code.size());
        while (peek().kind != tok_kind::rbrace && peek().kind != tok_kind::eof) {
            if (!parse_statement()) return false;
        }
        if (!expect(tok_kind::rbrace, "'}'")) return false;
        emit(opcode::push_null);
        emit(opcode::ret);

        prog.entries[eidx].param_count = params;
        prog.entries[eidx].local_count = next_local;
        prog.entries[eidx].code_offset = start_pc;
        prog.entries[eidx].code_length = static_cast<std::uint32_t>(prog.code.size()) - start_pc;
        in_function = false;
        return true;
    }

    bool parse_on_decl() {
        advance(); // 'on'
        if (peek().kind != tok_kind::ident) {
            error = "Expected event name after 'on' at line " + std::to_string(peek().line); return false;
        }
        const std::string ev = advance().text;
        event_kind kind = event_kind::on_start;
        std::string ev_name = ev;

        local_vars.clear();
        next_local = 0;
        in_function = true;
        std::uint16_t params = 0;

        if      (ev == "start")    kind = event_kind::on_start;
        else if (ev == "tick")     kind = event_kind::on_tick;
        else if (ev == "interact") kind = event_kind::on_interact;
        else if (ev == "enter")    kind = event_kind::on_enter;
        else if (ev == "exit")     kind = event_kind::on_exit;
        else if (ev == "event")    kind = event_kind::on_event;
        else { error = "Unknown V3S event '" + ev + "' at line " + std::to_string(peek().line); return false; }

        if (match(tok_kind::lparen)) {
            if (kind == event_kind::on_event) {
                if (peek().kind != tok_kind::string) {
                    error = "Expected string event name in on event(\"...\") at line " + std::to_string(peek().line);
                    return false;
                }
                ev_name = advance().text;
            } else if (peek().kind == tok_kind::ident) {
                std::uint16_t slot = 0;
                if (!declare_local(advance().text, value_type::number, slot)) return false;
                params = 1;
            }
            if (!expect(tok_kind::rparen, "')'")) return false;
        }
        if (!expect(tok_kind::lbrace, "'{'")) return false;

        entry_point ep;
        ep.kind = kind;
        ep.name_id = intern_str(ev_name);
        ep.param_count = params;
        ep.code_offset = static_cast<std::uint32_t>(prog.code.size());

        while (peek().kind != tok_kind::rbrace && peek().kind != tok_kind::eof) {
            if (!parse_statement()) return false;
        }
        if (!expect(tok_kind::rbrace, "'}'")) return false;
        emit(opcode::push_null);
        emit(opcode::ret);

        ep.local_count = next_local;
        ep.code_length = static_cast<std::uint32_t>(prog.code.size()) - ep.code_offset;
        prog.entries.push_back(ep);
        in_function = false;
        return true;
    }

    bool parse_block() {
        if (!expect(tok_kind::lbrace, "'{'")) return false;
        while (peek().kind != tok_kind::rbrace && peek().kind != tok_kind::eof) {
            if (!parse_statement()) return false;
        }
        return expect(tok_kind::rbrace, "'}'");
    }

    bool parse_statement() {
        skip_optional_semi();
        const tok_kind k = peek().kind;
        if (k == tok_kind::rbrace || k == tok_kind::eof) return true;
        if (k == tok_kind::lbrace) return parse_block();

        // Explicit `model <name> = <expr>`
        if (k == tok_kind::kw_model) {
            advance();
            if (peek().kind != tok_kind::ident) {
                error = "Expected model variable name after 'model' at line " + std::to_string(peek().line);
                return false;
            }
            const std::string name = advance().text;
            if (!expect(tok_kind::assign, "'=' after model name")) return false;
            value_type rhs_vt = value_type::null_val;
            if (!parse_expr(rhs_vt)) return false;
            if (rhs_vt != value_type::null_val && rhs_vt != value_type::model_val) {
                error = "Type mismatch for model '" + name + "': expected model, got " + value_type_name(rhs_vt)
                      + " at line " + std::to_string(peek().line);
                return false;
            }
            std::uint16_t slot = 0;
            if (in_function) {
                if (!declare_local(name, value_type::model_val, slot)) return false;
                emit(opcode::store_local, 0, slot);
            } else {
                if (!declare_global(name, value_type::model_val, slot)) return false;
                emit(opcode::store_global, 0, slot);
            }
            skip_optional_semi();
            return true;
        }

        // Optional `var` / `let` declaration
        if (k == tok_kind::kw_var || k == tok_kind::kw_let) {
            advance();
            if (peek().kind != tok_kind::ident) {
                error = "Expected variable name at line " + std::to_string(peek().line); return false;
            }
            const std::string name = advance().text;
            value_type rhs_vt = value_type::null_val;
            if (match(tok_kind::assign)) {
                if (!parse_expr(rhs_vt)) return false;
            } else {
                emit(opcode::push_null);
            }
            std::uint16_t slot = 0;
            if (in_function) {
                if (!declare_local(name, rhs_vt, slot)) return false;
                emit(opcode::store_local, 0, slot);
            } else {
                if (!declare_global(name, rhs_vt, slot)) return false;
                emit(opcode::store_global, 0, slot);
            }
            skip_optional_semi();
            return true;
        }

        if (k == tok_kind::kw_if) {
            advance();
            const bool has_paren = match(tok_kind::lparen);
            value_type cond_vt = value_type::null_val;
            if (!parse_expr(cond_vt)) return false;
            if (has_paren && !expect(tok_kind::rparen, "')'")) return false;
            const std::uint32_t j_else = emit(opcode::jmp_if_false);
            if (!parse_block()) return false;
            if (match(tok_kind::kw_else)) {
                const std::uint32_t j_end = emit(opcode::jmp);
                patch_jmp(j_else, static_cast<std::uint32_t>(prog.code.size()));
                if (peek().kind == tok_kind::kw_if) {
                    if (!parse_statement()) return false;
                } else {
                    if (!parse_block()) return false;
                }
                patch_jmp(j_end, static_cast<std::uint32_t>(prog.code.size()));
            } else {
                patch_jmp(j_else, static_cast<std::uint32_t>(prog.code.size()));
            }
            return true;
        }

        if (k == tok_kind::kw_while) {
            advance();
            const std::uint32_t loop_start = static_cast<std::uint32_t>(prog.code.size());
            const bool has_paren = match(tok_kind::lparen);
            value_type cond_vt = value_type::null_val;
            if (!parse_expr(cond_vt)) return false;
            if (has_paren && !expect(tok_kind::rparen, "')'")) return false;
            const std::uint32_t j_exit = emit(opcode::jmp_if_false);
            loops.push_back(loop_ctx{loop_start, false, {}, {}});
            if (!parse_block()) return false;
            emit(opcode::jmp, 0, 0, static_cast<std::int32_t>(loop_start));
            const std::uint32_t end_pc = static_cast<std::uint32_t>(prog.code.size());
            patch_jmp(j_exit, end_pc);
            for (std::uint32_t bp : loops.back().break_patches) patch_jmp(bp, end_pc);
            loops.pop_back();
            return true;
        }

        if (k == tok_kind::kw_for) {
            advance();
            const bool has_paren = match(tok_kind::lparen);
            // Init statement (optional)
            if (peek().kind != tok_kind::semi) {
                if (!parse_statement()) return false;
            } else {
                advance();
            }
            const std::uint32_t cond_pc = static_cast<std::uint32_t>(prog.code.size());
            std::uint32_t j_exit = 0xffffffffu;
            if (peek().kind != tok_kind::semi) {
                value_type cond_vt = value_type::null_val;
                if (!parse_expr(cond_vt)) return false;
                j_exit = emit(opcode::jmp_if_false);
            }
            if (!expect(tok_kind::semi, "';' in for-loop")) return false;
            // Jump over step to body
            const std::uint32_t j_body = emit(opcode::jmp);
            const std::uint32_t step_pc = static_cast<std::uint32_t>(prog.code.size());
            if ((has_paren && peek().kind != tok_kind::rparen) || (!has_paren && peek().kind != tok_kind::lbrace)) {
                // Parse step assignment/expression without consuming trailing '}'
                if (!parse_statement()) return false;
            }
            emit(opcode::jmp, 0, 0, static_cast<std::int32_t>(cond_pc));
            if (has_paren && !expect(tok_kind::rparen, "')'")) return false;
            patch_jmp(j_body, static_cast<std::uint32_t>(prog.code.size()));
            loops.push_back(loop_ctx{step_pc, false, {}, {}});
            if (!parse_block()) return false;
            emit(opcode::jmp, 0, 0, static_cast<std::int32_t>(step_pc));
            const std::uint32_t end_pc = static_cast<std::uint32_t>(prog.code.size());
            if (j_exit != 0xffffffffu) patch_jmp(j_exit, end_pc);
            for (std::uint32_t bp : loops.back().break_patches) patch_jmp(bp, end_pc);
            loops.pop_back();
            return true;
        }

        if (k == tok_kind::kw_break) {
            advance();
            if (loops.empty()) { error = "'break' outside loop at line " + std::to_string(peek().line); return false; }
            loops.back().break_patches.push_back(emit(opcode::jmp));
            skip_optional_semi();
            return true;
        }

        if (k == tok_kind::kw_continue) {
            advance();
            if (loops.empty()) { error = "'continue' outside loop at line " + std::to_string(peek().line); return false; }
            emit(opcode::jmp, 0, 0, static_cast<std::int32_t>(loops.back().continue_target));
            skip_optional_semi();
            return true;
        }

        if (k == tok_kind::kw_return) {
            advance();
            if (peek().kind != tok_kind::semi && peek().kind != tok_kind::rbrace && peek().kind != tok_kind::eof) {
                value_type rv = value_type::null_val;
                if (!parse_expr(rv)) return false;
            } else {
                emit(opcode::push_null);
            }
            emit(opcode::ret);
            skip_optional_semi();
            return true;
        }

        // Python-style assignment / declaration or model property assignment or vec3 component assignment
        if (k == tok_kind::ident) {
            const tok_kind k1 = peek(1).kind;
            // Case 1: `name = expr` or `name += expr` (auto-declares with static type inference if new!)
            if (k1 == tok_kind::assign || k1 == tok_kind::plus_assign || k1 == tok_kind::minus_assign ||
                k1 == tok_kind::star_assign || k1 == tok_kind::slash_assign) {
                const std::string name = advance().text;
                const tok_kind opk = advance().kind;

                bool is_local = false;
                bool exists = false;
                var_slot vs;
                if (in_function) {
                    auto lit = local_vars.find(name);
                    if (lit != local_vars.end()) { is_local = true; exists = true; vs = lit->second; }
                }
                if (!exists) {
                    auto git = global_vars.find(name);
                    if (git != global_vars.end()) { is_local = false; exists = true; vs = git->second; }
                }

                if (opk == tok_kind::assign) {
                    value_type rhs_vt = value_type::null_val;
                    if (!parse_expr(rhs_vt)) return false;
                    if (!exists) {
                        std::uint16_t slot = 0;
                        if (in_function) {
                            if (!declare_local(name, rhs_vt, slot)) return false;
                            emit(opcode::store_local, 0, slot);
                        } else {
                            if (!declare_global(name, rhs_vt, slot)) return false;
                            emit(opcode::store_global, 0, slot);
                        }
                    } else {
                        if (!types_compatible(vs.type, rhs_vt)) {
                            error = "Type mismatch for '" + name + "': expected " + value_type_name(vs.type)
                                  + ", got " + value_type_name(rhs_vt) + " at line " + std::to_string(peek().line);
                            return false;
                        }
                        if (vs.type == value_type::null_val && rhs_vt != value_type::null_val) {
                            if (is_local) local_vars[name].type = rhs_vt;
                            else { global_vars[name].type = rhs_vt; prog.globals[vs.slot].initial.type = rhs_vt; }
                        }
                        emit(is_local ? opcode::store_local : opcode::store_global, 0, vs.slot);
                    }
                } else {
                    if (!exists) {
                        error = "Undeclared variable '" + name + "' in compound assignment at line " + std::to_string(peek().line);
                        return false;
                    }
                    emit(is_local ? opcode::load_local : opcode::load_global, 0, vs.slot);
                    value_type rhs_vt = value_type::null_val;
                    if (!parse_expr(rhs_vt)) return false;
                    if      (opk == tok_kind::plus_assign)  emit(opcode::add);
                    else if (opk == tok_kind::minus_assign) emit(opcode::sub);
                    else if (opk == tok_kind::star_assign)  emit(opcode::mul);
                    else if (opk == tok_kind::slash_assign) emit(opcode::div);
                    emit(is_local ? opcode::store_local : opcode::store_global, 0, vs.slot);
                }
                skip_optional_semi();
                return true;
            }

            // Case 2: `name.prop = expr` (either model property like `cube.pos = ...` or vec3 component like `v.y = ...`)
            if (k1 == tok_kind::dot && peek(2).kind == tok_kind::ident) {
                const tok_kind k3 = peek(3).kind;
                if (k3 == tok_kind::assign || k3 == tok_kind::plus_assign || k3 == tok_kind::minus_assign ||
                    k3 == tok_kind::star_assign || k3 == tok_kind::slash_assign) {
                    const std::string name = advance().text;
                    advance(); // '.'
                    const std::string prop = advance().text;
                    const tok_kind opk = advance().kind;

                    bool is_local = false;
                    var_slot vs;
                    bool found = false;
                    if (in_function) {
                        auto lit = local_vars.find(name);
                        if (lit != local_vars.end()) { is_local = true; vs = lit->second; found = true; }
                    }
                    if (!found) {
                        auto git = global_vars.find(name);
                        if (git != global_vars.end()) { is_local = false; vs = git->second; found = true; }
                    }
                    if (!found) {
                        error = "Undeclared variable '" + name + "' at line " + std::to_string(peek().line);
                        return false;
                    }

                    // Model property assignment (cube.pos = ..., cube.rot = ..., cube.visible = ...)
                    if (vs.type == value_type::model_val) {
                        builtin_id set_id{};
                        value_type expected_vt = value_type::null_val;
                        if (!lookup_model_setter(prop, set_id, expected_vt)) {
                            error = "Unknown writable model property '." + prop + "' at line " + std::to_string(peek().line);
                            return false;
                        }
                        emit(is_local ? opcode::load_local : opcode::load_global, 0, vs.slot);
                        if (opk != tok_kind::assign) {
                            builtin_id get_id{};
                            value_type get_vt = value_type::null_val;
                            if (!lookup_model_getter(prop, get_id, get_vt)) {
                                error = "Cannot compound-assign model property '." + prop + "'"; return false;
                            }
                            emit(is_local ? opcode::load_local : opcode::load_global, 0, vs.slot);
                            emit(opcode::call_builtin, 1, static_cast<std::uint16_t>(get_id));
                        }
                        value_type rhs_vt = value_type::null_val;
                        if (!parse_expr(rhs_vt)) return false;
                        if (!types_compatible(expected_vt, rhs_vt)) {
                            error = "Type mismatch assigning '" + name + "." + prop + "': expected "
                                  + value_type_name(expected_vt) + ", got " + value_type_name(rhs_vt);
                            return false;
                        }
                        if (opk != tok_kind::assign) {
                            if      (opk == tok_kind::plus_assign)  emit(opcode::add);
                            else if (opk == tok_kind::minus_assign) emit(opcode::sub);
                            else if (opk == tok_kind::star_assign)  emit(opcode::mul);
                            else if (opk == tok_kind::slash_assign) emit(opcode::div);
                        }
                        emit(opcode::call_builtin, 2, static_cast<std::uint16_t>(set_id));
                        emit(opcode::pop);
                        skip_optional_semi();
                        return true;
                    }

                    // Vec3 component assignment (`v.x = ...`)
                    std::uint8_t comp = 255;
                    if      (prop == "x") comp = 0;
                    else if (prop == "y") comp = 1;
                    else if (prop == "z") comp = 2;
                    if (comp > 2) {
                        error = "Invalid property '." + prop + "' on '" + name + "' at line " + std::to_string(peek().line);
                        return false;
                    }
                    if (opk != tok_kind::assign) {
                        emit(is_local ? opcode::load_local : opcode::load_global, 0, vs.slot);
                        emit(opcode::vec_get_comp, comp);
                    }
                    value_type rhs_vt = value_type::null_val;
                    if (!parse_expr(rhs_vt)) return false;
                    if (opk != tok_kind::assign) {
                        if      (opk == tok_kind::plus_assign)  emit(opcode::add);
                        else if (opk == tok_kind::minus_assign) emit(opcode::sub);
                        else if (opk == tok_kind::star_assign)  emit(opcode::mul);
                        else if (opk == tok_kind::slash_assign) emit(opcode::div);
                    }
                    emit(is_local ? opcode::vec_set_local_c : opcode::vec_set_global_c, comp, vs.slot);
                    skip_optional_semi();
                    return true;
                }
            }
        }

        // Expression statement
        value_type expr_vt = value_type::null_val;
        if (!parse_expr(expr_vt)) return false;
        emit(opcode::pop);
        skip_optional_semi();
        return true;
    }

    bool parse_expr(value_type& out_vt) { return parse_or(out_vt); }

    bool parse_or(value_type& out_vt) {
        if (!parse_and(out_vt)) return false;
        while (match(tok_kind::or_or)) {
            const std::uint32_t j = emit(opcode::jmp_if_true_keep);
            value_type rhs = value_type::null_val;
            if (!parse_and(rhs)) return false;
            patch_jmp(j, static_cast<std::uint32_t>(prog.code.size()));
            out_vt = value_type::boolean;
        }
        return true;
    }

    bool parse_and(value_type& out_vt) {
        if (!parse_equality(out_vt)) return false;
        while (match(tok_kind::and_and)) {
            const std::uint32_t j = emit(opcode::jmp_if_false_keep);
            value_type rhs = value_type::null_val;
            if (!parse_equality(rhs)) return false;
            patch_jmp(j, static_cast<std::uint32_t>(prog.code.size()));
            out_vt = value_type::boolean;
        }
        return true;
    }

    bool parse_equality(value_type& out_vt) {
        if (!parse_comparison(out_vt)) return false;
        while (peek().kind == tok_kind::eq || peek().kind == tok_kind::neq) {
            const tok_kind op = advance().kind;
            value_type rhs = value_type::null_val;
            if (!parse_comparison(rhs)) return false;
            emit(op == tok_kind::eq ? opcode::eq : opcode::neq);
            out_vt = value_type::boolean;
        }
        return true;
    }

    bool parse_comparison(value_type& out_vt) {
        if (!parse_term(out_vt)) return false;
        while (peek().kind == tok_kind::lt || peek().kind == tok_kind::lte ||
               peek().kind == tok_kind::gt || peek().kind == tok_kind::gte) {
            const tok_kind op = advance().kind;
            value_type rhs = value_type::null_val;
            if (!parse_term(rhs)) return false;
            if      (op == tok_kind::lt)  emit(opcode::lt);
            else if (op == tok_kind::lte) emit(opcode::lte);
            else if (op == tok_kind::gt)  emit(opcode::gt);
            else                          emit(opcode::gte);
            out_vt = value_type::boolean;
        }
        return true;
    }

    bool parse_term(value_type& out_vt) {
        if (!parse_factor(out_vt)) return false;
        while (peek().kind == tok_kind::plus || peek().kind == tok_kind::minus) {
            const tok_kind op = advance().kind;
            value_type rhs = value_type::null_val;
            if (!parse_factor(rhs)) return false;
            emit(op == tok_kind::plus ? opcode::add : opcode::sub);
            if (out_vt == value_type::vec3_val || rhs == value_type::vec3_val) out_vt = value_type::vec3_val;
            else if (out_vt == value_type::string_val && op == tok_kind::plus) out_vt = value_type::string_val;
            else out_vt = value_type::number;
        }
        return true;
    }

    bool parse_factor(value_type& out_vt) {
        if (!parse_unary(out_vt)) return false;
        while (peek().kind == tok_kind::star || peek().kind == tok_kind::slash || peek().kind == tok_kind::percent) {
            const tok_kind op = advance().kind;
            value_type rhs = value_type::null_val;
            if (!parse_unary(rhs)) return false;
            if      (op == tok_kind::star)  emit(opcode::mul);
            else if (op == tok_kind::slash) emit(opcode::div);
            else                            emit(opcode::mod);
            if (out_vt == value_type::vec3_val || rhs == value_type::vec3_val) out_vt = value_type::vec3_val;
            else out_vt = value_type::number;
        }
        return true;
    }

    bool parse_unary(value_type& out_vt) {
        if (match(tok_kind::minus)) {
            if (!parse_unary(out_vt)) return false;
            emit(opcode::neg);
            return true;
        }
        if (match(tok_kind::bang)) {
            if (!parse_unary(out_vt)) return false;
            emit(opcode::logic_not);
            out_vt = value_type::boolean;
            return true;
        }
        return parse_postfix(out_vt);
    }

    bool parse_postfix(value_type& out_vt) {
        if (!parse_primary(out_vt)) return false;
        while (match(tok_kind::dot)) {
            if (peek().kind != tok_kind::ident) {
                error = "Expected property or method name after '.' at line " + std::to_string(peek().line);
                return false;
            }
            const std::string member = advance().text;

            // Method call: `cube.move(...)`, `cube.tick(my_fn)`, `cube.spawn(...)`
            if (match(tok_kind::lparen)) {
                if (out_vt != value_type::model_val && out_vt != value_type::null_val) {
                    error = "Method '." + member + "()' is only valid on model values at line " + std::to_string(peek().line);
                    return false;
                }
                builtin_info mbi{};
                if (!lookup_model_method(member, mbi)) {
                    error = "Unknown model method '." + member + "()' at line " + std::to_string(peek().line);
                    return false;
                }
                std::uint8_t argc = 0;
                if (peek().kind != tok_kind::rparen) {
                    do {
                        value_type arg_vt = value_type::null_val;
                        if (!parse_expr(arg_vt)) return false;
                        ++argc;
                    } while (match(tok_kind::comma));
                }
                if (!expect(tok_kind::rparen, "')'")) return false;
                if (argc < mbi.min_args || argc > mbi.max_args) {
                    error = "Model method '." + member + "()' expects " + std::to_string(mbi.min_args)
                          + ".." + std::to_string(mbi.max_args) + " argument(s), got " + std::to_string(argc);
                    return false;
                }
                // Receiver model is already on stack -> total args = argc + 1
                emit(opcode::call_builtin, static_cast<std::uint8_t>(argc + 1), static_cast<std::uint16_t>(mbi.id));
                out_vt = mbi.return_type;
                continue;
            }

            // Property getter on model: `cube.pos`, `cube.rot`, `cube.scale`, `cube.visible`, `cube.collision`, `cube.forward`
            if (out_vt == value_type::model_val) {
                builtin_id get_id{};
                value_type prop_vt = value_type::null_val;
                if (!lookup_model_getter(member, get_id, prop_vt)) {
                    error = "Unknown model property '." + member + "' at line " + std::to_string(peek().line);
                    return false;
                }
                emit(opcode::call_builtin, 1, static_cast<std::uint16_t>(get_id));
                out_vt = prop_vt;
                continue;
            }

            // Vec3 component access: `.x`, `.y`, `.z`
            if      (member == "x") { emit(opcode::vec_get_comp, 0); out_vt = value_type::number; }
            else if (member == "y") { emit(opcode::vec_get_comp, 1); out_vt = value_type::number; }
            else if (member == "z") { emit(opcode::vec_get_comp, 2); out_vt = value_type::number; }
            else {
                error = "Unknown property '." + member + "' at line " + std::to_string(peek().line);
                return false;
            }
        }
        return true;
    }

    bool parse_primary(value_type& out_vt) {
        const token& t = peek();
        if (t.kind == tok_kind::number) {
            advance();
            emit(opcode::push_num, 0, 0, static_cast<std::int32_t>(add_num(t.num_val)));
            out_vt = value_type::number;
            return true;
        }
        if (t.kind == tok_kind::string) {
            advance();
            emit(opcode::push_str, 0, 0, static_cast<std::int32_t>(intern_str(t.text)));
            out_vt = value_type::string_val;
            return true;
        }
        if (t.kind == tok_kind::kw_true)  { advance(); emit(opcode::push_bool, 0, 1); out_vt = value_type::boolean;  return true; }
        if (t.kind == tok_kind::kw_false) { advance(); emit(opcode::push_bool, 0, 0); out_vt = value_type::boolean;  return true; }
        if (t.kind == tok_kind::kw_null)  { advance(); emit(opcode::push_null);       out_vt = value_type::null_val; return true; }
        if (match(tok_kind::lparen)) {
            if (!parse_expr(out_vt)) return false;
            return expect(tok_kind::rparen, "')'");
        }
        if (t.kind == tok_kind::ident) {
            const std::string name = advance().text;
            if (match(tok_kind::lparen)) {
                std::uint8_t argc = 0;
                if (peek().kind != tok_kind::rparen) {
                    do {
                        value_type av = value_type::null_val;
                        if (!parse_expr(av)) return false;
                        ++argc;
                    } while (match(tok_kind::comma));
                }
                if (!expect(tok_kind::rparen, "')'")) return false;

                if (name == "vec3") {
                    if (argc != 3) { error = "vec3() requires exactly 3 arguments"; return false; }
                    emit(opcode::make_vec3);
                    out_vt = value_type::vec3_val;
                    return true;
                }
                builtin_info bi{};
                if (lookup_builtin(name, bi)) {
                    if (argc < bi.min_args || argc > bi.max_args) {
                        error = "Builtin '" + name + "' expects " + std::to_string(bi.min_args)
                              + ".." + std::to_string(bi.max_args) + " arguments, got " + std::to_string(argc);
                        return false;
                    }
                    emit(opcode::call_builtin, argc, static_cast<std::uint16_t>(bi.id));
                    out_vt = bi.return_type;
                    return true;
                }
                auto fit = fn_map.find(name);
                if (fit != fn_map.end()) {
                    if (argc != prog.entries[fit->second].param_count) {
                        error = "Function '" + name + "' expects " + std::to_string(prog.entries[fit->second].param_count)
                              + " arguments, got " + std::to_string(argc);
                        return false;
                    }
                    emit(opcode::call_fn, 0, argc, static_cast<std::int32_t>(fit->second));
                    out_vt = value_type::null_val;
                    return true;
                }
                error = "Unknown function '" + name + "' at line " + std::to_string(t.line);
                return false;
            }

            // Variable or function reference (for `cube.tick(my_fn)`)
            if (in_function) {
                auto lit = local_vars.find(name);
                if (lit != local_vars.end()) {
                    emit(opcode::load_local, 0, lit->second.slot);
                    out_vt = lit->second.type;
                    return true;
                }
            }
            auto git = global_vars.find(name);
            if (git != global_vars.end()) {
                emit(opcode::load_global, 0, git->second.slot);
                out_vt = git->second.type;
                return true;
            }
            auto fit = fn_map.find(name);
            if (fit != fn_map.end()) {
                emit(opcode::push_func, 0, 0, static_cast<std::int32_t>(fit->second));
                out_vt = value_type::func_val;
                return true;
            }
            error = "Undeclared identifier '" + name + "' at line " + std::to_string(t.line);
            return false;
        }

        error = "Unexpected token at line " + std::to_string(t.line);
        return false;
    }
};

} // namespace compiler_detail

inline bool compile(std::string_view source, program& out, std::string& error,
                    bool keep_source = false, const import_resolver_fn& resolver = nullptr) {
    out = program{};
    std::string expanded;
    if (!preprocess_imports(source, resolver, expanded, error)) return false;

    compiler_detail::lexer lex{expanded, 0, 1};
    std::vector<compiler_detail::token> toks;
    if (!lex.tokenize(toks, error)) return false;

    compiler_detail::parser p{toks, 0, out, error, {}, {}, {}, {}, {}, 0, false, {}};
    if (!p.compile_program()) return false;
    if (keep_source) out.source.assign(source.data(), source.size());
    return validate(out, error);
}

// ============================================================================
// 8.4 Zero-Allocation V3S Virtual Machine with Explicit Model Callback Bindings
// ============================================================================

class vm {
public:
    struct model_binding {
        std::uint32_t model_handle = 0;
        std::uint32_t entry_index  = 0;
        event_kind    kind         = event_kind::on_tick;
        std::string   event_name;
    };

    struct timer_entry {
        std::uint32_t id          = 0;
        std::uint32_t entry_index = 0;
        double        remaining   = 0.0;
        double        interval    = 0.0;
        bool          repeating   = false;
        bool          active      = false;
    };

    bool load(std::shared_ptr<const program> prog, std::string* error = nullptr) {
        reset();
        if (!prog) { if (error) *error = "Null V3S program"; return false; }
        std::string err;
        if (!validate(*prog, err)) { if (error) *error = std::move(err); return false; }
        prog_ = std::move(prog);
        globals_.resize(prog_->globals.size());
        for (std::size_t i = 0; i < prog_->globals.size(); ++i) globals_[i] = prog_->globals[i].initial;
        stack_.resize(script_limits::max_stack);
        locals_.resize(script_limits::max_call_depth * script_limits::max_locals);
        return true;
    }

    void reset() {
        prog_.reset();
        globals_.clear();
        bindings_.clear();
        timers_.clear();
        next_timer_id_ = 1;
        last_hit_ = host_interface::raycast_hit{};
        runtime_strings_.clear();
        initialized_ = false;
    }

    bool is_loaded() const noexcept { return static_cast<bool>(prog_); }
    bool is_initialized() const noexcept { return initialized_; }
    const program* get_program() const noexcept { return prog_.get(); }

    bool has_active_timers() const noexcept {
        for (const auto& t : timers_) if (t.active) return true;
        return false;
    }

    bool has_tick_work() const noexcept {
        if (!prog_) return false;
        if (has_active_timers()) return true;
        for (const auto& b : bindings_) if (b.kind == event_kind::on_tick) return true;
        return has_event(event_kind::on_tick);
    }

    bool has_event(event_kind kind, std::string_view event_name = {}) const noexcept {
        if (!prog_) return false;
        for (const auto& b : bindings_) {
            if (b.kind == kind && (kind != event_kind::on_event || b.event_name == event_name)) return true;
        }
        for (const auto& e : prog_->entries) {
            if (e.kind != kind) continue;
            if (kind == event_kind::on_event && !event_name.empty()) {
                if (e.name_id >= prog_->strings.size() || prog_->strings[e.name_id] != event_name) continue;
            }
            return true;
        }
        return false;
    }

    // Runs top-level initialization (`on_init`: model find, globals, cube.tick(fn) bindings)
    // and then invokes any `cube.start(fn)` or `on start()` handlers once.
    bool initialize(host_interface& host, std::uint32_t max_steps = 32768, std::string* error = nullptr) {
        if (!prog_) { if (error) *error = "V3S VM not loaded"; return false; }
        bindings_.clear();
        timers_.clear();
        next_timer_id_ = 1;
        initialized_ = true;
        for (std::size_t i = 0; i < prog_->entries.size(); ++i) {
            if (prog_->entries[i].kind == event_kind::on_init) {
                if (!execute_entry(static_cast<std::uint32_t>(i), host, nullptr, 0, max_steps, error)) return false;
            }
        }
        return invoke_event(event_kind::on_start, host, nullptr, 0, {}, max_steps, error);
    }

    bool tick_timers(double dt, host_interface& host, std::uint32_t max_steps = 16384, std::string* error = nullptr) {
        if (!prog_ || timers_.empty() || !std::isfinite(dt) || dt <= 0.0) return true;
        // Collect due timers first so callbacks mutating timers_ never invalidate iteration.
        std::vector<std::uint32_t> due_entries;
        for (auto& t : timers_) {
            if (!t.active) continue;
            t.remaining -= dt;
            if (t.remaining <= 0.0) {
                due_entries.push_back(t.entry_index);
                if (t.repeating && t.interval > 1e-6) {
                    t.remaining += t.interval;
                    if (t.remaining <= 0.0) t.remaining = t.interval;
                } else {
                    t.active = false;
                }
            }
        }
        bool ok = true;
        for (std::uint32_t eidx : due_entries) {
            if (!execute_entry(eidx, host, nullptr, 0, max_steps, error)) ok = false;
        }
        // Compact inactive timers
        timers_.erase(std::remove_if(timers_.begin(), timers_.end(),
                                     [](const timer_entry& t) { return !t.active; }),
                      timers_.end());
        return ok;
    }

    bool invoke_model_event(std::uint32_t target_model_handle, event_kind kind, host_interface& host,
                            const value* args = nullptr, std::size_t arg_count = 0,
                            std::string_view event_name = {},
                            std::uint32_t max_steps = 16384, std::string* error = nullptr) {
        if (!prog_) { if (error) *error = "V3S VM not loaded"; return false; }
        if (!initialized_ && kind != event_kind::on_init) {
            if (!initialize(host, max_steps, error)) return false;
        }
        const std::size_t bind_count = bindings_.size();
        for (std::size_t bi = 0; bi < bind_count && bi < bindings_.size(); ++bi) {
            const model_binding b = bindings_[bi]; // copy: callback may append to bindings_
            if (b.kind != kind) continue;
            if (target_model_handle != 0 && b.model_handle != target_model_handle) continue;
            if (kind == event_kind::on_event && b.event_name != event_name) continue;
            if (b.model_handle != 0 && !host.model_exists(b.model_handle)) continue;
            if (!execute_entry(b.entry_index, host, args, arg_count, max_steps, error)) return false;
        }
        return true;
    }

    bool invoke_event(event_kind kind, host_interface& host,
                      const value* args = nullptr, std::size_t arg_count = 0,
                      std::string_view event_name = {},
                      std::uint32_t max_steps = 16384, std::string* error = nullptr) {
        if (!prog_) { if (error) *error = "V3S VM not loaded"; return false; }
        if (!initialized_ && kind != event_kind::on_init) {
            if (!initialize(host, max_steps, error)) return false;
            if (kind == event_kind::on_start) return true; // already invoked by initialize()
        }

        // 1. Run explicitly bound model callbacks (`cube.tick(fn)`, `cube.interact(fn)`, etc.)
        const std::size_t bind_count = bindings_.size();
        for (std::size_t bi = 0; bi < bind_count && bi < bindings_.size(); ++bi) {
            const model_binding b = bindings_[bi]; // value copy prevents dangling ref on push_back
            if (b.kind != kind) continue;
            if (kind == event_kind::on_event && b.event_name != event_name) continue;
            if (b.model_handle != 0 && !host.model_exists(b.model_handle)) continue;
            if (!execute_entry(b.entry_index, host, args, arg_count, max_steps, error)) return false;
        }

        // 2. Run legacy `on <event>` blocks if present
        for (std::size_t i = 0; i < prog_->entries.size(); ++i) {
            const auto& e = prog_->entries[i];
            if (e.kind != kind) continue;
            if (kind == event_kind::on_event) {
                if (e.name_id >= prog_->strings.size() || prog_->strings[e.name_id] != event_name) continue;
            }
            if (!execute_entry(static_cast<std::uint32_t>(i), host, args, arg_count, max_steps, error)) return false;
        }
        return true;
    }

    bool get_global(std::string_view name, value& out) const noexcept {
        if (!prog_) return false;
        for (std::size_t i = 0; i < prog_->globals.size(); ++i) {
            const std::uint32_t nid = prog_->globals[i].name_id;
            if (nid < prog_->strings.size() && prog_->strings[nid] == name) {
                out = globals_[i];
                return true;
            }
        }
        return false;
    }

    bool set_global(std::string_view name, const value& val) noexcept {
        if (!prog_) return false;
        for (std::size_t i = 0; i < prog_->globals.size(); ++i) {
            const std::uint32_t nid = prog_->globals[i].name_id;
            if (nid < prog_->strings.size() && prog_->strings[nid] == name) {
                globals_[i] = val;
                return true;
            }
        }
        return false;
    }

    void set_rng_seed(std::uint64_t seed) noexcept {
        rng_state_ = seed ? seed : 0x9e3779b97f4a7c15ULL;
    }

private:
    struct frame {
        std::uint32_t entry_idx = 0;
        std::uint32_t pc = 0;
        std::uint32_t pc_end = 0;
        std::uint32_t local_base = 0;
        std::uint16_t local_count = 0;
    };

    double next_random_01() noexcept {
        std::uint64_t x = rng_state_;
        x ^= x >> 12;
        x ^= x << 25;
        x ^= x >> 27;
        rng_state_ = x;
        const std::uint64_t r = x * 0x2545F4914F6CDD1DULL;
        return static_cast<double>(r >> 11) * (1.0 / 9007199254740992.0);
    }

    static std::string format_number(double v) {
        if (!std::isfinite(v)) return "0";
        if (std::abs(v - std::round(v)) < 1e-9 && std::abs(v) < 1e15) {
            return std::to_string(static_cast<std::int64_t>(std::llround(v)));
        }
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%.6g", v);
        return std::string(buf);
    }

    std::string value_to_string(const value& v) const {
        switch (v.type) {
        case value_type::string_val: return std::string(resolve_str(v));
        case value_type::number:     return format_number(v.x);
        case value_type::boolean:    return v.x != 0.0 ? "true" : "false";
        case value_type::model_val:  return "model#" + std::to_string(v.str_id);
        case value_type::vec3_val:
            return "(" + format_number(v.x) + ", " + format_number(v.y) + ", " + format_number(v.z) + ")";
        case value_type::func_val:   return "fn#" + std::to_string(v.str_id);
        default:                     return "null";
        }
    }

    std::string_view resolve_str(const value& v) const noexcept {
        if (v.type != value_type::string_val || !prog_) return {};
        const std::uint32_t id = v.str_id;
        if (id < prog_->strings.size()) return prog_->strings[id];
        const std::size_t ridx = static_cast<std::size_t>(id - prog_->strings.size());
        if (ridx < runtime_strings_.size()) return runtime_strings_[ridx];
        return {};
    }

    // Mark-and-sweep compaction of runtime_strings_ so long-running games never exhaust the pool.
    void compact_runtime_strings(std::uint32_t active_sp, const frame* frames, std::uint32_t fp) {
        if (!prog_ || runtime_strings_.empty()) return;
        const std::uint32_t base = static_cast<std::uint32_t>(prog_->strings.size());
        const std::size_t rcount = runtime_strings_.size();
        std::vector<std::uint8_t> used(rcount, 0);
        auto mark = [&](const value& v) {
            if (v.type == value_type::string_val && v.str_id >= base) {
                const std::size_t idx = static_cast<std::size_t>(v.str_id - base);
                if (idx < rcount) used[idx] = 1;
            }
        };
        for (const auto& g : globals_) mark(g);
        for (std::uint32_t i = 0; i < active_sp && i < stack_.size(); ++i) mark(stack_[i]);
        if (frames) {
            for (std::uint32_t fi = 0; fi < fp; ++fi) {
                const std::uint32_t lb = frames[fi].local_base;
                for (std::uint16_t li = 0; li < frames[fi].local_count; ++li) {
                    if (lb + li < locals_.size()) mark(locals_[lb + li]);
                }
            }
        }
        std::vector<std::uint32_t> remap(rcount, 0xffffffffu);
        std::vector<std::string> compacted;
        compacted.reserve(rcount / 2 + 16);
        for (std::size_t i = 0; i < rcount; ++i) {
            if (used[i]) {
                remap[i] = base + static_cast<std::uint32_t>(compacted.size());
                compacted.push_back(std::move(runtime_strings_[i]));
            }
        }
        auto rewrite = [&](value& v) {
            if (v.type == value_type::string_val && v.str_id >= base) {
                const std::size_t idx = static_cast<std::size_t>(v.str_id - base);
                if (idx < rcount && remap[idx] != 0xffffffffu) v.str_id = remap[idx];
            }
        };
        for (auto& g : globals_) rewrite(g);
        for (std::uint32_t i = 0; i < active_sp && i < stack_.size(); ++i) rewrite(stack_[i]);
        if (frames) {
            for (std::uint32_t fi = 0; fi < fp; ++fi) {
                const std::uint32_t lb = frames[fi].local_base;
                for (std::uint16_t li = 0; li < frames[fi].local_count; ++li) {
                    if (lb + li < locals_.size()) rewrite(locals_[lb + li]);
                }
            }
        }
        runtime_strings_ = std::move(compacted);
    }

    value make_runtime_str(std::string s, std::uint32_t active_sp = 0, const frame* frames = nullptr, std::uint32_t fp = 0) {
        if (!prog_) return value::make_null();
        // Fast dedup against program constants and recent runtime strings
        for (std::size_t i = 0; i < prog_->strings.size(); ++i) {
            if (prog_->strings[i] == s) return value::make_string(static_cast<std::uint32_t>(i));
        }
        for (std::size_t i = 0; i < runtime_strings_.size(); ++i) {
            if (runtime_strings_[i] == s) {
                return value::make_string(static_cast<std::uint32_t>(prog_->strings.size() + i));
            }
        }
        if (runtime_strings_.size() >= script_limits::max_runtime_strs) {
            compact_runtime_strings(active_sp, frames, fp);
            if (runtime_strings_.size() >= script_limits::max_runtime_strs) return value::make_null();
        }
        const std::uint32_t id = static_cast<std::uint32_t>(prog_->strings.size() + runtime_strings_.size());
        runtime_strings_.push_back(std::move(s));
        return value::make_string(id);
    }

    void add_binding(std::uint32_t model_handle, std::uint32_t entry_idx, event_kind kind, std::string ev_name = {}) {
        if (bindings_.size() >= script_limits::max_bindings || entry_idx >= prog_->entries.size()) return;
        for (auto& b : bindings_) {
            if (b.model_handle == model_handle && b.entry_index == entry_idx && b.kind == kind && b.event_name == ev_name) {
                return; // deduplicate
            }
        }
        bindings_.push_back(model_binding{model_handle, entry_idx, kind, std::move(ev_name)});
    }

    std::uint32_t add_timer(double delay_sec, std::uint32_t entry_idx, bool repeating) {
        if (!prog_ || entry_idx >= prog_->entries.size() || !std::isfinite(delay_sec) || delay_sec < 0.0) return 0u;
        if (timers_.size() >= script_limits::max_timers) return 0u;
        const std::uint32_t tid = next_timer_id_++;
        if (next_timer_id_ == 0u) next_timer_id_ = 1u;
        const double clamped = repeating ? std::max(delay_sec, 0.001) : delay_sec;
        timers_.push_back(timer_entry{tid, entry_idx, clamped, clamped, repeating, true});
        return tid;
    }

    bool cancel_timer(std::uint32_t tid) {
        for (auto& t : timers_) {
            if (t.id == tid && t.active) { t.active = false; return true; }
        }
        return false;
    }

    static dvec3 compute_look_at_deg(const dvec3& from, const dvec3& to) noexcept {
        const double dx = to.x - from.x, dy = to.y - from.y, dz = to.z - from.z;
        const double horiz = std::sqrt(dx * dx + dy * dy);
        constexpr double rad_to_deg = 180.0 / 3.14159265358979323846;
        const double yaw   = (horiz > 1e-12 || std::abs(dx) > 1e-12 || std::abs(dy) > 1e-12) ? std::atan2(dy, dx) * rad_to_deg : 0.0;
        const double pitch = (horiz > 1e-12 || std::abs(dz) > 1e-12) ? std::atan2(dz, horiz) * rad_to_deg : 0.0;
        return dvec3{pitch, yaw, 0.0};
    }

    bool execute_entry(std::uint32_t entry_idx, host_interface& host,
                       const value* args, std::size_t arg_count,
                       std::uint32_t max_steps, std::string* error) {
        if (entry_idx >= prog_->entries.size()) return false;
        const auto& code = prog_->code;
        std::uint32_t sp = 0;
        frame frames[script_limits::max_call_depth];
        std::uint32_t fp = 0;

        auto push_frame = [&](std::uint32_t eidx, const value* fargs, std::size_t fargc) -> bool {
            if (fp >= script_limits::max_call_depth) {
                if (error) { *error = "V3S call stack overflow"; }
                return false;
            }
            const auto& ep = prog_->entries[eidx];
            const std::uint32_t lbase = fp * script_limits::max_locals;
            for (std::uint16_t i = 0; i < ep.local_count; ++i) {
                locals_[lbase + i] = (i < ep.param_count && i < fargc && fargs) ? fargs[i] : value::make_null();
            }
            frames[fp++] = frame{eidx, ep.code_offset, ep.code_offset + ep.code_length, lbase, ep.local_count};
            return true;
        };

        if (!push_frame(entry_idx, args, arg_count)) return false;

        std::uint32_t steps = 0;
        while (fp > 0) {
            frame& f = frames[fp - 1];
            if (f.pc >= f.pc_end) { --fp; continue; }
            if (++steps > max_steps) {
                if (error) *error = "V3S instruction budget exceeded (possible infinite loop)";
                return false;
            }
            const instruction ins = code[f.pc++];
            auto push = [&](const value& v) -> bool {
                if (sp >= script_limits::max_stack) { if (error) *error = "V3S operand stack overflow"; return false; }
                stack_[sp++] = v; return true;
            };
            auto pop = [&](value& v) -> bool {
                if (sp == 0) { if (error) *error = "V3S operand stack underflow"; return false; }
                v = stack_[--sp]; return true;
            };

            switch (static_cast<opcode>(ins.op)) {
            case opcode::nop: break;
            case opcode::push_null: if (!push(value::make_null())) return false; break;
            case opcode::push_bool: if (!push(value::make_bool(ins.arg1 != 0))) return false; break;
            case opcode::push_num:  if (!push(value::make_number(prog_->numbers[static_cast<std::size_t>(ins.arg2)]))) return false; break;
            case opcode::push_vec3: if (!push(value::make_vec3(prog_->vectors[static_cast<std::size_t>(ins.arg2)]))) return false; break;
            case opcode::push_str:  if (!push(value::make_string(static_cast<std::uint32_t>(ins.arg2)))) return false; break;
            case opcode::push_func: if (!push(value::make_func(static_cast<std::uint32_t>(ins.arg2)))) return false; break;
            case opcode::pop:       if (sp > 0) --sp; break;
            case opcode::dup: {
                if (sp == 0 || !push(stack_[sp - 1])) return false;
                break;
            }
            case opcode::load_global:  if (!push(globals_[ins.arg1])) return false; break;
            case opcode::store_global: { value v; if (!pop(v)) return false; globals_[ins.arg1] = v; break; }
            case opcode::load_local: {
                if (ins.arg1 >= f.local_count) { if (error) *error = "V3S local slot out of range"; return false; }
                if (!push(locals_[f.local_base + ins.arg1])) return false;
                break;
            }
            case opcode::store_local: {
                if (ins.arg1 >= f.local_count) { if (error) *error = "V3S local slot out of range"; return false; }
                value v; if (!pop(v)) return false;
                locals_[f.local_base + ins.arg1] = v;
                break;
            }
            case opcode::make_vec3: {
                value vz, vy, vx;
                if (!pop(vz) || !pop(vy) || !pop(vx)) return false;
                if (!push(value::make_vec3(vx.as_number(), vy.as_number(), vz.as_number()))) return false;
                break;
            }
            case opcode::vec_get_comp: {
                value v; if (!pop(v)) return false;
                const dvec3 d = v.as_vec3();
                const double c = (ins.aux == 0) ? d.x : (ins.aux == 1 ? d.y : d.z);
                if (!push(value::make_number(c))) return false;
                break;
            }
            case opcode::vec_set_global_c: {
                value v; if (!pop(v)) return false;
                value& dst = globals_[ins.arg1];
                if (dst.type != value_type::vec3_val) dst = value::make_vec3(0, 0, 0);
                if      (ins.aux == 0) dst.x = v.as_number();
                else if (ins.aux == 1) dst.y = v.as_number();
                else                   dst.z = v.as_number();
                break;
            }
            case opcode::vec_set_local_c: {
                if (ins.arg1 >= f.local_count) { if (error) *error = "V3S local slot out of range"; return false; }
                value v; if (!pop(v)) return false;
                value& dst = locals_[f.local_base + ins.arg1];
                if (dst.type != value_type::vec3_val) dst = value::make_vec3(0, 0, 0);
                if      (ins.aux == 0) dst.x = v.as_number();
                else if (ins.aux == 1) dst.y = v.as_number();
                else                   dst.z = v.as_number();
                break;
            }
            case opcode::add: {
                value b, a; if (!pop(b) || !pop(a)) return false;
                if (a.type == value_type::string_val || b.type == value_type::string_val) {
                    std::string s = value_to_string(a);
                    s.append(value_to_string(b));
                    if (!push(make_runtime_str(std::move(s), sp, frames, fp))) return false;
                } else if (a.type == value_type::vec3_val || b.type == value_type::vec3_val) {
                    const dvec3 va = a.as_vec3(), vb = b.as_vec3();
                    if (!push(value::make_vec3(va.x + vb.x, va.y + vb.y, va.z + vb.z))) return false;
                } else {
                    if (!push(value::make_number(a.as_number() + b.as_number()))) return false;
                }
                break;
            }
            case opcode::sub: {
                value b, a; if (!pop(b) || !pop(a)) return false;
                if (a.type == value_type::vec3_val || b.type == value_type::vec3_val) {
                    const dvec3 va = a.as_vec3(), vb = b.as_vec3();
                    if (!push(value::make_vec3(va.x - vb.x, va.y - vb.y, va.z - vb.z))) return false;
                } else {
                    if (!push(value::make_number(a.as_number() - b.as_number()))) return false;
                }
                break;
            }
            case opcode::mul: {
                value b, a; if (!pop(b) || !pop(a)) return false;
                if (a.type == value_type::vec3_val || b.type == value_type::vec3_val) {
                    const dvec3 va = a.as_vec3(), vb = b.as_vec3();
                    if (!push(value::make_vec3(va.x * vb.x, va.y * vb.y, va.z * vb.z))) return false;
                } else {
                    if (!push(value::make_number(a.as_number() * b.as_number()))) return false;
                }
                break;
            }
            case opcode::div: {
                value b, a; if (!pop(b) || !pop(a)) return false;
                if (a.type == value_type::vec3_val) {
                    const dvec3 va = a.as_vec3(), vb = b.as_vec3();
                    if (!push(value::make_vec3(
                            std::abs(vb.x) > 1e-12 ? va.x / vb.x : 0.0,
                            std::abs(vb.y) > 1e-12 ? va.y / vb.y : 0.0,
                            std::abs(vb.z) > 1e-12 ? va.z / vb.z : 0.0))) return false;
                } else {
                    const double d = b.as_number();
                    if (!push(value::make_number(std::abs(d) > 1e-12 ? a.as_number() / d : 0.0))) return false;
                }
                break;
            }
            case opcode::mod: {
                value b, a; if (!pop(b) || !pop(a)) return false;
                const double d = b.as_number();
                if (!push(value::make_number(std::abs(d) > 1e-12 ? std::fmod(a.as_number(), d) : 0.0))) return false;
                break;
            }
            case opcode::neg: {
                value a; if (!pop(a)) return false;
                if (a.type == value_type::vec3_val) {
                    if (!push(value::make_vec3(-a.x, -a.y, -a.z))) return false;
                } else {
                    if (!push(value::make_number(-a.as_number()))) return false;
                }
                break;
            }
            case opcode::eq:
            case opcode::neq: {
                value b, a; if (!pop(b) || !pop(a)) return false;
                bool eqv = false;
                if (a.type == value_type::string_val && b.type == value_type::string_val) eqv = (resolve_str(a) == resolve_str(b));
                else if (a.type == value_type::vec3_val && b.type == value_type::vec3_val) eqv = (a.x == b.x && a.y == b.y && a.z == b.z);
                else if (a.type == value_type::model_val && b.type == value_type::model_val) eqv = (a.str_id == b.str_id);
                else if (a.type == value_type::null_val && b.type == value_type::null_val) eqv = true;
                else eqv = (a.as_number() == b.as_number() && a.type != value_type::null_val && b.type != value_type::null_val);
                if (!push(value::make_bool(static_cast<opcode>(ins.op) == opcode::eq ? eqv : !eqv))) return false;
                break;
            }
            case opcode::lt:  { value b, a; if (!pop(b) || !pop(a) || !push(value::make_bool(a.as_number() <  b.as_number()))) return false; break; }
            case opcode::lte: { value b, a; if (!pop(b) || !pop(a) || !push(value::make_bool(a.as_number() <= b.as_number()))) return false; break; }
            case opcode::gt:  { value b, a; if (!pop(b) || !pop(a) || !push(value::make_bool(a.as_number() >  b.as_number()))) return false; break; }
            case opcode::gte: { value b, a; if (!pop(b) || !pop(a) || !push(value::make_bool(a.as_number() >= b.as_number()))) return false; break; }
            case opcode::logic_not: { value a; if (!pop(a) || !push(value::make_bool(!a.is_truthy()))) return false; break; }
            case opcode::jmp: f.pc = static_cast<std::uint32_t>(ins.arg2); break;
            case opcode::jmp_if_false: { value c; if (!pop(c)) return false; if (!c.is_truthy()) f.pc = static_cast<std::uint32_t>(ins.arg2); break; }
            case opcode::jmp_if_true:  { value c; if (!pop(c)) return false; if (c.is_truthy())  f.pc = static_cast<std::uint32_t>(ins.arg2); break; }
            case opcode::jmp_if_false_keep: {
                if (sp == 0) return false;
                if (!stack_[sp - 1].is_truthy()) f.pc = static_cast<std::uint32_t>(ins.arg2);
                else --sp;
                break;
            }
            case opcode::jmp_if_true_keep: {
                if (sp == 0) return false;
                if (stack_[sp - 1].is_truthy()) f.pc = static_cast<std::uint32_t>(ins.arg2);
                else --sp;
                break;
            }
            case opcode::call_fn: {
                const std::uint16_t argc = ins.arg1;
                if (sp < argc) { if (error) *error = "V3S call_fn stack underflow"; return false; }
                const value* fargs = &stack_[sp - argc];
                sp -= argc;
                if (!push_frame(static_cast<std::uint32_t>(ins.arg2), fargs, argc)) return false;
                break;
            }
            case opcode::call_builtin: {
                const std::uint8_t argc = ins.aux;
                if (sp < argc) { if (error) *error = "V3S call_builtin stack underflow"; return false; }
                const value* a = &stack_[sp - argc];
                sp -= argc;
                const value res = exec_builtin(static_cast<builtin_id>(ins.arg1), a, argc, host, sp, frames, fp);
                if (!push(res)) return false;
                break;
            }
            case opcode::ret: {
                value rv = value::make_null();
                if (sp > 0) rv = stack_[--sp];
                --fp;
                if (fp > 0) { if (!push(rv)) return false; }
                break;
            }
            default:
                if (error) { *error = "Unknown V3S opcode"; }
                return false;
            }
        }
        return true;
    }

    value exec_builtin(builtin_id id, const value* a, std::uint8_t argc, host_interface& host,
                       std::uint32_t sp, const frame* frames, std::uint32_t fp) {
        auto safe_d = [](double v) noexcept { return std::isfinite(v) ? v : 0.0; };
        auto arg = [&](std::uint8_t idx) noexcept -> value { return (idx < argc && a) ? a[idx] : value::make_null(); };
        constexpr double pi = 3.14159265358979323846;

        switch (id) {
        // Math & Vector
        case builtin_id::fn_abs:   return value::make_number(std::abs(arg(0).as_number()));
        case builtin_id::fn_min:   return value::make_number(std::min(arg(0).as_number(), arg(1).as_number()));
        case builtin_id::fn_max:   return value::make_number(std::max(arg(0).as_number(), arg(1).as_number()));
        case builtin_id::fn_clamp: return value::make_number(std::clamp(arg(0).as_number(), arg(1).as_number(), arg(2).as_number()));
        case builtin_id::fn_lerp: {
            const double t = arg(2).as_number();
            if (arg(0).type == value_type::vec3_val || arg(1).type == value_type::vec3_val) {
                const dvec3 p = arg(0).as_vec3(), q = arg(1).as_vec3();
                return value::make_vec3(p.x + (q.x - p.x) * t, p.y + (q.y - p.y) * t, p.z + (q.z - p.z) * t);
            }
            return value::make_number(arg(0).as_number() + (arg(1).as_number() - arg(0).as_number()) * t);
        }
        case builtin_id::fn_sin:   return value::make_number(std::sin(arg(0).as_number()));
        case builtin_id::fn_cos:   return value::make_number(std::cos(arg(0).as_number()));
        case builtin_id::fn_tan:   return value::make_number(safe_d(std::tan(arg(0).as_number())));
        case builtin_id::fn_asin:  return value::make_number(std::asin(std::clamp(arg(0).as_number(), -1.0, 1.0)));
        case builtin_id::fn_acos:  return value::make_number(std::acos(std::clamp(arg(0).as_number(), -1.0, 1.0)));
        case builtin_id::fn_atan2: return value::make_number(safe_d(std::atan2(arg(0).as_number(), arg(1).as_number())));
        case builtin_id::fn_pow:   return value::make_number(safe_d(std::pow(arg(0).as_number(), arg(1).as_number())));
        case builtin_id::fn_sqrt:  return value::make_number(arg(0).as_number() > 0.0 ? std::sqrt(arg(0).as_number()) : 0.0);
        case builtin_id::fn_floor: return value::make_number(std::floor(arg(0).as_number()));
        case builtin_id::fn_ceil:  return value::make_number(std::ceil(arg(0).as_number()));
        case builtin_id::fn_round: return value::make_number(std::round(arg(0).as_number()));
        case builtin_id::fn_sign: {
            const double v = arg(0).as_number();
            return value::make_number(v > 0.0 ? 1.0 : (v < 0.0 ? -1.0 : 0.0));
        }
        case builtin_id::fn_rad:          return value::make_number(arg(0).as_number() * (pi / 180.0));
        case builtin_id::fn_deg:          return value::make_number(arg(0).as_number() * (180.0 / pi));
        case builtin_id::fn_random:       return value::make_number(next_random_01());
        case builtin_id::fn_random_range: {
            const double lo = arg(0).as_number(), hi = arg(1).as_number();
            return value::make_number(lo + (hi - lo) * next_random_01());
        }
        case builtin_id::fn_smoothstep: {
            const double e0 = arg(0).as_number(), e1 = arg(1).as_number(), x = arg(2).as_number();
            const double denom = e1 - e0;
            const double t = std::abs(denom) > 1e-12 ? std::clamp((x - e0) / denom, 0.0, 1.0) : 0.0;
            return value::make_number(t * t * (3.0 - 2.0 * t));
        }
        case builtin_id::fn_dot: {
            const dvec3 u = arg(0).as_vec3(), v = arg(1).as_vec3();
            return value::make_number(u.x * v.x + u.y * v.y + u.z * v.z);
        }
        case builtin_id::fn_cross: {
            const dvec3 u = arg(0).as_vec3(), v = arg(1).as_vec3();
            return value::make_vec3(u.y * v.z - u.z * v.y, u.z * v.x - u.x * v.z, u.x * v.y - u.y * v.x);
        }
        case builtin_id::fn_length: {
            const dvec3 u = arg(0).as_vec3();
            return value::make_number(std::sqrt(u.x * u.x + u.y * u.y + u.z * u.z));
        }
        case builtin_id::fn_distance: {
            const dvec3 u = arg(0).as_vec3(), v = arg(1).as_vec3();
            const double dx = u.x - v.x, dy = u.y - v.y, dz = u.z - v.z;
            return value::make_number(std::sqrt(dx * dx + dy * dy + dz * dz));
        }
        case builtin_id::fn_normalize: {
            const dvec3 u = arg(0).as_vec3();
            const double len = std::sqrt(u.x * u.x + u.y * u.y + u.z * u.z);
            return len > 1e-12 ? value::make_vec3(u.x / len, u.y / len, u.z / len) : value::make_vec3(0, 0, 0);
        }
        case builtin_id::fn_reflect: {
            const dvec3 v = arg(0).as_vec3(), n = arg(1).as_vec3();
            const double d = 2.0 * (v.x * n.x + v.y * n.y + v.z * n.z);
            return value::make_vec3(v.x - d * n.x, v.y - d * n.y, v.z - d * n.z);
        }
        case builtin_id::fn_angle: {
            const dvec3 u = arg(0).as_vec3(), v = arg(1).as_vec3();
            const double lu = std::sqrt(u.x * u.x + u.y * u.y + u.z * u.z);
            const double lv = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
            if (lu <= 1e-12 || lv <= 1e-12) return value::make_number(0.0);
            const double c = std::clamp((u.x * v.x + u.y * v.y + u.z * v.z) / (lu * lv), -1.0, 1.0);
            return value::make_number(std::acos(c) * (180.0 / pi));
        }
        case builtin_id::fn_look_at:
            return value::make_vec3(compute_look_at_deg(arg(0).as_vec3(), arg(1).as_vec3()));
        case builtin_id::fn_axis_dist: {
            const dvec3 pt = arg(0).as_vec3(), org = arg(1).as_vec3(), ax = arg(2).as_vec3();
            const double len = std::sqrt(ax.x * ax.x + ax.y * ax.y + ax.z * ax.z);
            if (len <= 1e-12) return value::make_number(0.0);
            const double d = ((pt.x - org.x) * ax.x + (pt.y - org.y) * ax.y + (pt.z - org.z) * ax.z) / len;
            return value::make_number(safe_d(d));
        }
        case builtin_id::fn_in_axis_range: {
            const dvec3 pt = arg(0).as_vec3(), org = arg(1).as_vec3(), ax = arg(2).as_vec3();
            const double len = std::sqrt(ax.x * ax.x + ax.y * ax.y + ax.z * ax.z);
            if (len <= 1e-12) return value::make_bool(false);
            const double proj = ((pt.x - org.x) * ax.x + (pt.y - org.y) * ax.y + (pt.z - org.z) * ax.z) / len;
            if (argc == 4) {
                const double half = std::abs(arg(3).as_number());
                return value::make_bool(proj >= -half && proj <= half);
            }
            const double lo = std::min(arg(3).as_number(), arg(4).as_number());
            const double hi = std::max(arg(3).as_number(), arg(4).as_number());
            return value::make_bool(proj >= lo && proj <= hi);
        }

        // Strings
        case builtin_id::fn_str:
            return make_runtime_str(value_to_string(arg(0)), sp, frames, fp);
        case builtin_id::fn_str_len:
            return value::make_number(static_cast<double>(resolve_str(arg(0)).size()));
        case builtin_id::fn_str_contains: {
            const std::string_view hay = resolve_str(arg(0)), needle = resolve_str(arg(1));
            return value::make_bool(hay.find(needle) != std::string_view::npos);
        }

        // Input & Player Control
        case builtin_id::fn_is_key_down:         return value::make_bool(host.is_key_down(resolve_str(arg(0))));
        case builtin_id::fn_is_key_pressed:      return value::make_bool(host.is_key_pressed(resolve_str(arg(0))));
        case builtin_id::fn_get_player_rot:      return value::make_vec3(host.get_player_rot());
        case builtin_id::fn_get_player_forward:  return value::make_vec3(host.get_player_forward());
        case builtin_id::fn_get_player_velocity: return value::make_vec3(host.get_player_velocity());
        case builtin_id::fn_set_player_pos:      return value::make_bool(host.set_player_pos(arg(0).as_vec3()));
        case builtin_id::fn_set_player_rot:      return value::make_bool(host.set_player_rot(arg(0).as_vec3()));
        case builtin_id::fn_add_player_impulse:  return value::make_bool(host.add_player_impulse(arg(0).as_vec3()));

        // Spatial Raycast
        case builtin_id::fn_raycast: {
            host_interface::raycast_hit h{};
            const bool ok = host.raycast(arg(0).as_vec3(), arg(1).as_vec3(), arg(2).as_number(), h);
            last_hit_ = ok ? h : host_interface::raycast_hit{};
            return value::make_bool(ok);
        }
        case builtin_id::fn_raycast_point:  return value::make_vec3(last_hit_.point);
        case builtin_id::fn_raycast_normal: return value::make_vec3(last_hit_.normal);
        case builtin_id::fn_raycast_dist:   return value::make_number(last_hit_.dist);
        case builtin_id::fn_raycast_model:  return value::make_model(last_hit_.model);

        // Model-Centric Operations & Bindings
        case builtin_id::fn_find_model:
            return value::make_model(host.find_model(resolve_str(arg(0)), resolve_str(arg(1))));
        case builtin_id::fn_model_spawn:
            return value::make_model(host.spawn_model_instance(arg(0).as_model(), arg(1).as_vec3(), arg(2).as_vec3(), arg(3).as_vec3()));
        case builtin_id::fn_model_get_pos:       return value::make_vec3(host.get_model_pos(arg(0).as_model()));
        case builtin_id::fn_model_set_pos:       return value::make_bool(host.set_model_pos(arg(0).as_model(), arg(1).as_vec3()));
        case builtin_id::fn_model_move:          return value::make_bool(host.move_model(arg(0).as_model(), arg(1).as_vec3()));
        case builtin_id::fn_model_get_rot:       return value::make_vec3(host.get_model_rot(arg(0).as_model()));
        case builtin_id::fn_model_set_rot:       return value::make_bool(host.set_model_rot(arg(0).as_model(), arg(1).as_vec3()));
        case builtin_id::fn_model_rotate:        return value::make_bool(host.rotate_model(arg(0).as_model(), arg(1).as_vec3()));
        case builtin_id::fn_model_get_scale:     return value::make_vec3(host.get_model_scale(arg(0).as_model()));
        case builtin_id::fn_model_set_scale:     return value::make_bool(host.set_model_scale(arg(0).as_model(), arg(1).as_vec3()));
        case builtin_id::fn_model_get_forward:   return value::make_vec3(host.get_model_forward(arg(0).as_model()));
        case builtin_id::fn_model_set_visible:   return value::make_bool(host.set_model_visible(arg(0).as_model(), arg(1).is_truthy()));
        case builtin_id::fn_model_get_visible:   return value::make_bool(host.get_model_visible(arg(0).as_model()));
        case builtin_id::fn_model_set_collision: return value::make_bool(host.set_model_collision(arg(0).as_model(), arg(1).is_truthy()));
        case builtin_id::fn_model_get_collision: return value::make_bool(host.get_model_collision(arg(0).as_model()));
        case builtin_id::fn_model_set_material:
            return value::make_bool(host.set_model_material(arg(0).as_model(), static_cast<std::int32_t>(arg(1).as_number()), resolve_str(arg(2))));
        case builtin_id::fn_model_set_mat_scalar:
            return value::make_bool(host.set_model_material_scalar(arg(0).as_model(), static_cast<std::int32_t>(arg(1).as_number()), resolve_str(arg(2)), static_cast<float>(arg(3).as_number())));
        case builtin_id::fn_model_set_mat_color:
            return value::make_bool(host.set_model_material_color(arg(0).as_model(), static_cast<std::int32_t>(arg(1).as_number()), resolve_str(arg(2)),
                vec4{static_cast<float>(arg(3).as_number()), static_cast<float>(arg(4).as_number()),
                     static_cast<float>(arg(5).as_number()), static_cast<float>(arg(6).as_number())}));
        case builtin_id::fn_model_play_anim: {
            const bool loop = (argc >= 3) ? arg(2).is_truthy() : true;
            const float rate = (argc >= 4) ? static_cast<float>(arg(3).as_number()) : 1.0f;
            return value::make_bool(host.play_model_anim(arg(0).as_model(), resolve_str(arg(1)), loop, rate));
        }
        case builtin_id::fn_model_stop_anim:     return value::make_bool(host.stop_model_anim(arg(0).as_model()));
        case builtin_id::fn_model_set_anim_rate: return value::make_bool(host.set_model_anim_rate(arg(0).as_model(), static_cast<float>(arg(1).as_number())));
        case builtin_id::fn_model_add_impulse:   return value::make_bool(host.add_model_impulse(arg(0).as_model(), arg(1).as_vec3()));
        case builtin_id::fn_model_set_physics:   return value::make_bool(host.set_model_physics(arg(0).as_model(), arg(1).is_truthy()));
        case builtin_id::fn_model_set_velocity:  return value::make_bool(host.set_model_velocity(arg(0).as_model(), arg(1).as_vec3()));
        case builtin_id::fn_model_get_velocity:  return value::make_vec3(host.get_model_velocity(arg(0).as_model()));
        case builtin_id::fn_model_look_at: {
            const std::uint32_t mh = arg(0).as_model();
            const dvec3 from = host.get_model_pos(mh);
            const dvec3 to = (arg(1).type == value_type::model_val) ? host.get_model_pos(arg(1).as_model()) : arg(1).as_vec3();
            return value::make_bool(host.set_model_rot(mh, compute_look_at_deg(from, to)));
        }
        case builtin_id::fn_model_distance_to: {
            const dvec3 p0 = host.get_model_pos(arg(0).as_model());
            const dvec3 p1 = (arg(1).type == value_type::model_val) ? host.get_model_pos(arg(1).as_model()) : arg(1).as_vec3();
            const double dx = p0.x - p1.x, dy = p0.y - p1.y, dz = p0.z - p1.z;
            return value::make_number(std::sqrt(dx * dx + dy * dy + dz * dz));
        }
        case builtin_id::fn_model_destroy:       return value::make_bool(host.destroy_model(arg(0).as_model()));
        case builtin_id::fn_model_exists:        return value::make_bool(host.model_exists(arg(0).as_model()));
        case builtin_id::fn_model_bind_tick: {
            if (arg(1).type != value_type::func_val) return value::make_bool(false);
            add_binding(arg(0).as_model(), arg(1).as_func(), event_kind::on_tick);
            return value::make_bool(true);
        }
        case builtin_id::fn_model_bind_start: {
            if (arg(1).type != value_type::func_val) return value::make_bool(false);
            add_binding(arg(0).as_model(), arg(1).as_func(), event_kind::on_start);
            return value::make_bool(true);
        }
        case builtin_id::fn_model_bind_interact: {
            if (arg(1).type != value_type::func_val) return value::make_bool(false);
            add_binding(arg(0).as_model(), arg(1).as_func(), event_kind::on_interact);
            return value::make_bool(true);
        }
        case builtin_id::fn_model_bind_enter: {
            if (arg(1).type != value_type::func_val) return value::make_bool(false);
            add_binding(arg(0).as_model(), arg(1).as_func(), event_kind::on_enter);
            return value::make_bool(true);
        }
        case builtin_id::fn_model_bind_exit: {
            if (arg(1).type != value_type::func_val) return value::make_bool(false);
            add_binding(arg(0).as_model(), arg(1).as_func(), event_kind::on_exit);
            return value::make_bool(true);
        }
        case builtin_id::fn_model_bind_event: {
            if (arg(2).type != value_type::func_val) return value::make_bool(false);
            add_binding(arg(0).as_model(), arg(2).as_func(), event_kind::on_event, std::string(resolve_str(arg(1))));
            return value::make_bool(true);
        }

        // Shared Game State
        case builtin_id::fn_set_state: {
            const std::string_view k = resolve_str(arg(0));
            const value v = arg(1);
            if (v.type == value_type::string_val) return value::make_bool(host.set_state_str(k, resolve_str(v)));
            if (v.type == value_type::boolean)    return value::make_bool(host.set_state_bool(k, v.is_truthy()));
            return value::make_bool(host.set_state_num(k, v.as_number()));
        }
        case builtin_id::fn_get_state_num:
            return value::make_number(host.get_state_num(resolve_str(arg(0)), argc >= 2 ? arg(1).as_number() : 0.0));
        case builtin_id::fn_get_state_str:
            return make_runtime_str(host.get_state_str(resolve_str(arg(0)), argc >= 2 ? resolve_str(arg(1)) : std::string_view{}), sp, frames, fp);
        case builtin_id::fn_get_state_bool:
            return value::make_bool(host.get_state_bool(resolve_str(arg(0)), argc >= 2 ? arg(1).is_truthy() : false));
        case builtin_id::fn_has_state:
            return value::make_bool(host.has_state(resolve_str(arg(0))));
        case builtin_id::fn_clear_state:
            return value::make_bool(host.clear_state(resolve_str(arg(0))));

        // Timers
        case builtin_id::fn_after: {
            if (arg(1).type != value_type::func_val) return value::make_number(0.0);
            return value::make_number(static_cast<double>(add_timer(arg(0).as_number(), arg(1).as_func(), false)));
        }
        case builtin_id::fn_every: {
            if (arg(1).type != value_type::func_val) return value::make_number(0.0);
            return value::make_number(static_cast<double>(add_timer(arg(0).as_number(), arg(1).as_func(), true)));
        }
        case builtin_id::fn_cancel_timer:
            return value::make_bool(cancel_timer(static_cast<std::uint32_t>(std::max(0.0, arg(0).as_number()))));

        // HUD / UI Feedback
        case builtin_id::fn_show_message:
            return value::make_bool(host.show_message(resolve_str(arg(0)), argc >= 2 ? static_cast<float>(arg(1).as_number()) : 3.0f));
        case builtin_id::fn_set_hud_text:
            return value::make_bool(host.set_hud_text(resolve_str(arg(0)), resolve_str(arg(1))));
        case builtin_id::fn_clear_hud_text:
            return value::make_bool(host.clear_hud_text(resolve_str(arg(0))));
        case builtin_id::fn_set_hud_bar:
            return value::make_bool(host.set_hud_bar(resolve_str(arg(0)), static_cast<float>(arg(1).as_number()),
                static_cast<float>(arg(2).as_number()), argc >= 4 ? resolve_str(arg(3)) : std::string_view{}));

        // World / Environment / 2D Audio
        case builtin_id::fn_play_sound_2d:
            return value::make_bool(host.play_sound_2d(resolve_str(arg(0)),
                argc >= 2 ? static_cast<float>(arg(1).as_number()) : 1.0f,
                argc >= 3 ? static_cast<float>(arg(2).as_number()) : 1.0f));
        case builtin_id::fn_set_time_of_day: return value::make_bool(host.set_time_of_day(static_cast<float>(arg(0).as_number())));
        case builtin_id::fn_get_time_of_day: return value::make_number(host.get_time_of_day());
        case builtin_id::fn_set_weather:
            return value::make_bool(host.set_weather(resolve_str(arg(0)), argc >= 2 ? static_cast<float>(arg(1).as_number()) : 1.0f));
        case builtin_id::fn_set_time_scale:  return value::make_bool(host.set_time_scale(static_cast<float>(arg(0).as_number())));

        // Global & Legacy String-Target Queries / Commands
        case builtin_id::fn_get_player_pos: return value::make_vec3(host.get_player_pos());
        case builtin_id::fn_get_pos:        return value::make_vec3(host.get_pos(resolve_str(arg(0))));
        case builtin_id::fn_get_rot:        return value::make_vec3(host.get_rot(resolve_str(arg(0))));
        case builtin_id::fn_get_scale:      return value::make_vec3(host.get_scale(resolve_str(arg(0))));
        case builtin_id::fn_get_forward:    return value::make_vec3(host.get_forward(resolve_str(arg(0))));
        case builtin_id::fn_exists:         return value::make_bool(host.exists(resolve_str(arg(0))));
        case builtin_id::fn_get_time:       return value::make_number(host.get_time());
        case builtin_id::fn_set_pos:        return value::make_bool(host.set_pos(resolve_str(arg(0)), arg(1).as_vec3()));
        case builtin_id::fn_move:           return value::make_bool(host.move(resolve_str(arg(0)), arg(1).as_vec3()));
        case builtin_id::fn_set_rot:        return value::make_bool(host.set_rot(resolve_str(arg(0)), arg(1).as_vec3()));
        case builtin_id::fn_rotate:         return value::make_bool(host.rotate(resolve_str(arg(0)), arg(1).as_vec3()));
        case builtin_id::fn_set_scale:      return value::make_bool(host.set_scale(resolve_str(arg(0)), arg(1).as_vec3()));
        case builtin_id::fn_move_towards: {
            const dvec3 cur = arg(0).as_vec3(), dst = arg(1).as_vec3();
            const double max_d = std::max(0.0, arg(2).as_number());
            const double dx = dst.x - cur.x, dy = dst.y - cur.y, dz = dst.z - cur.z;
            const double dist = std::sqrt(dx * dx + dy * dy + dz * dz);
            if (dist <= max_d || dist <= 1e-12) return value::make_vec3(dst);
            const double s = max_d / dist;
            return value::make_vec3(cur.x + dx * s, cur.y + dy * s, cur.z + dz * s);
        }
        case builtin_id::fn_spawn:
            return value::make_bool(host.spawn(resolve_str(arg(0)), resolve_str(arg(1)), arg(2).as_vec3(), arg(3).as_vec3(), arg(4).as_vec3()));
        case builtin_id::fn_destroy:       return value::make_bool(host.destroy(resolve_str(arg(0))));
        case builtin_id::fn_set_visible:   return value::make_bool(host.set_visible(resolve_str(arg(0)), arg(1).is_truthy()));
        case builtin_id::fn_set_collision: return value::make_bool(host.set_collision(resolve_str(arg(0)), arg(1).is_truthy()));
        case builtin_id::fn_set_material:
            return value::make_bool(host.set_material(resolve_str(arg(0)), static_cast<std::int32_t>(arg(1).as_number()), resolve_str(arg(2))));
        case builtin_id::fn_set_material_scalar:
            return value::make_bool(host.set_material_scalar(resolve_str(arg(0)), static_cast<std::int32_t>(arg(1).as_number()), resolve_str(arg(2)), static_cast<float>(arg(3).as_number())));
        case builtin_id::fn_set_material_color:
            return value::make_bool(host.set_material_color(resolve_str(arg(0)), static_cast<std::int32_t>(arg(1).as_number()), resolve_str(arg(2)),
                vec4{static_cast<float>(arg(3).as_number()), static_cast<float>(arg(4).as_number()),
                     static_cast<float>(arg(5).as_number()), static_cast<float>(arg(6).as_number())}));
        case builtin_id::fn_play_anim: {
            const bool loop = (argc >= 3) ? arg(2).is_truthy() : true;
            const float rate = (argc >= 4) ? static_cast<float>(arg(3).as_number()) : 1.0f;
            return value::make_bool(host.play_anim(resolve_str(arg(0)), resolve_str(arg(1)), loop, rate));
        }
        case builtin_id::fn_stop_anim:     return value::make_bool(host.stop_anim(resolve_str(arg(0))));
        case builtin_id::fn_set_anim_rate: return value::make_bool(host.set_anim_rate(resolve_str(arg(0)), static_cast<float>(arg(1).as_number())));
        case builtin_id::fn_play_sound:    return value::make_bool(host.play_sound(resolve_str(arg(0)), arg(1).as_vec3()));
        case builtin_id::fn_add_impulse:   return value::make_bool(host.add_impulse(resolve_str(arg(0)), arg(1).as_vec3()));
        case builtin_id::fn_emit_event:    return value::make_bool(host.emit_event(resolve_str(arg(0))));
        case builtin_id::fn_log: {
            host.log(value_to_string(arg(0)));
            return value::make_null();
        }
        default: return value::make_null();
        }
    }

    std::shared_ptr<const program> prog_;
    std::vector<value>             globals_;
    std::vector<model_binding>     bindings_;
    std::vector<timer_entry>       timers_;
    std::uint32_t                  next_timer_id_ = 1;
    std::uint64_t                  rng_state_ = 0x9e3779b97f4a7c15ULL;
    host_interface::raycast_hit    last_hit_{};
    std::vector<value>             stack_;
    std::vector<value>             locals_;
    std::vector<std::string>       runtime_strings_;
    bool                           initialized_ = false;
};

} // namespace v3s

// Bring v3s::program codec into namespace v3d for uniform v3d::encode / v3d::decode usage.
inline bool validate(const v3s::program& p, std::string& error) { return v3s::validate(p, error); }
inline bool encode(const v3s::program& p, bytes& out, std::string& error) { return v3s::encode_program(p, out, error); }
inline bool decode(const std::uint8_t* data, std::size_t size, v3s::program& out, std::string& error) {
    return v3s::decode_program(data, size, out, error);
}

// ============================================================================
// 9. Software Texture Block Decoders (BC1, BC3, ETC2, EAC -> RGBA8)
// ============================================================================

namespace detail {

constexpr std::uint8_t clamp_u8(int v) noexcept {
    return static_cast<std::uint8_t>(v < 0 ? 0 : (v > 255 ? 255 : v));
}
constexpr int extend_4to8(int v) noexcept { return (v << 4) | v; }
constexpr int extend_5to8(int v) noexcept { return (v << 3) | (v >> 2); }
constexpr int extend_6to8(int v) noexcept { return (v << 2) | (v >> 4); }
constexpr int extend_7to8(int v) noexcept { return (v << 1) | (v >> 6); }

inline void decode_bc_color_block_rgba8(const std::uint8_t* src, bool is_bc1, std::uint8_t* out_rgba) {
    const std::uint16_t c0 = static_cast<std::uint16_t>(src[0]) | (static_cast<std::uint16_t>(src[1]) << 8);
    const std::uint16_t c1 = static_cast<std::uint16_t>(src[2]) | (static_cast<std::uint16_t>(src[3]) << 8);
    int r[4], g[4], b[4], a[4];
    r[0] = extend_5to8((c0 >> 11) & 31); g[0] = extend_6to8((c0 >> 5) & 63); b[0] = extend_5to8(c0 & 31); a[0] = 255;
    r[1] = extend_5to8((c1 >> 11) & 31); g[1] = extend_6to8((c1 >> 5) & 63); b[1] = extend_5to8(c1 & 31); a[1] = 255;
    if (!is_bc1 || c0 > c1) {
        r[2] = (2 * r[0] + r[1] + 1) / 3; g[2] = (2 * g[0] + g[1] + 1) / 3; b[2] = (2 * b[0] + b[1] + 1) / 3; a[2] = 255;
        r[3] = (r[0] + 2 * r[1] + 1) / 3; g[3] = (g[0] + 2 * g[1] + 1) / 3; b[3] = (b[0] + 2 * b[1] + 1) / 3; a[3] = 255;
    } else {
        r[2] = (r[0] + r[1]) >> 1; g[2] = (g[0] + g[1]) >> 1; b[2] = (b[0] + b[1]) >> 1; a[2] = 255;
        r[3] = 0; g[3] = 0; b[3] = 0; a[3] = 0;
    }
    const std::uint32_t idx_bits = static_cast<std::uint32_t>(src[4])
        | (static_cast<std::uint32_t>(src[5]) << 8)
        | (static_cast<std::uint32_t>(src[6]) << 16)
        | (static_cast<std::uint32_t>(src[7]) << 24);
    for (int i = 0; i < 16; ++i) {
        const std::uint32_t idx = (idx_bits >> (i * 2)) & 3u;
        out_rgba[i * 4 + 0] = static_cast<std::uint8_t>(r[idx]);
        out_rgba[i * 4 + 1] = static_cast<std::uint8_t>(g[idx]);
        out_rgba[i * 4 + 2] = static_cast<std::uint8_t>(b[idx]);
        out_rgba[i * 4 + 3] = static_cast<std::uint8_t>(a[idx]);
    }
}

inline void decode_bc3_alpha_block_rgba8(const std::uint8_t* src, std::uint8_t* out_rgba) {
    const int a0 = src[0], a1 = src[1];
    std::uint8_t pal[8];
    pal[0] = static_cast<std::uint8_t>(a0);
    pal[1] = static_cast<std::uint8_t>(a1);
    if (a0 > a1) {
        for (int k = 1; k <= 6; ++k) pal[k + 1] = static_cast<std::uint8_t>(((7 - k) * a0 + k * a1 + 3) / 7);
    } else {
        for (int k = 1; k <= 4; ++k) pal[k + 1] = static_cast<std::uint8_t>(((5 - k) * a0 + k * a1 + 2) / 5);
        pal[6] = 0;
        pal[7] = 255;
    }
    std::uint64_t bits = 0;
    for (int b = 0; b < 6; ++b) bits |= static_cast<std::uint64_t>(src[2 + b]) << (b * 8);
    for (int i = 0; i < 16; ++i) {
        out_rgba[i * 4 + 3] = pal[(bits >> (i * 3)) & 7ull];
    }
}

inline void decode_bc4_channel(const std::uint8_t* src, std::uint8_t out16[16]) {
    const int a0 = src[0], a1 = src[1];
    std::uint8_t pal[8];
    pal[0] = static_cast<std::uint8_t>(a0);
    pal[1] = static_cast<std::uint8_t>(a1);
    if (a0 > a1) {
        for (int k = 1; k <= 6; ++k) pal[k + 1] = static_cast<std::uint8_t>(((7 - k) * a0 + k * a1 + 3) / 7);
    } else {
        for (int k = 1; k <= 4; ++k) pal[k + 1] = static_cast<std::uint8_t>(((5 - k) * a0 + k * a1 + 2) / 5);
        pal[6] = 0;
        pal[7] = 255;
    }
    std::uint64_t bits = 0;
    for (int b = 0; b < 6; ++b) bits |= static_cast<std::uint64_t>(src[2 + b]) << (b * 8);
    for (int i = 0; i < 16; ++i) {
        out16[i] = pal[(bits >> (i * 3)) & 7ull];
    }
}

inline void decode_bc5_block_rgba8(const std::uint8_t* src, std::uint8_t* out_rgba) {
    std::uint8_t rx[16], gy[16];
    decode_bc4_channel(src, rx);
    decode_bc4_channel(src + 8, gy);
    for (int i = 0; i < 16; ++i) {
        const float nx = (static_cast<float>(rx[i]) / 255.0f) * 2.0f - 1.0f;
        const float ny = (static_cast<float>(gy[i]) / 255.0f) * 2.0f - 1.0f;
        const float nz_sq = 1.0f - nx * nx - ny * ny;
        const float nz = nz_sq > 0.0f ? std::sqrt(nz_sq) : 0.0f;
        out_rgba[i * 4 + 0] = rx[i];
        out_rgba[i * 4 + 1] = gy[i];
        out_rgba[i * 4 + 2] = clamp_u8(static_cast<int>(std::lround((nz * 0.5f + 0.5f) * 255.0f)));
        out_rgba[i * 4 + 3] = 255;
    }
}

inline void decode_etc2_rgb_block_rgba8(const std::uint8_t* src, std::uint8_t* out_rgba) {
    static constexpr int etc1_mod[8][4] = {
        {2, 8, -2, -8}, {5, 17, -5, -17}, {9, 29, -9, -29}, {13, 42, -13, -42},
        {18, 60, -18, -60}, {24, 80, -24, -80}, {33, 106, -33, -106}, {47, 183, -47, -183}
    };
    static constexpr int etc2_dist[8] = {3, 6, 11, 16, 23, 32, 41, 64};

    const bool diff = (src[3] & 0x02u) != 0;
    const bool flip = (src[3] & 0x01u) != 0;
    const auto s3 = [](int v) noexcept -> int { return (v & 4) ? (v - 8) : v; };

    const std::uint16_t msb_word = static_cast<std::uint16_t>((static_cast<std::uint16_t>(src[4]) << 8) | src[5]);
    const std::uint16_t lsb_word = static_cast<std::uint16_t>((static_cast<std::uint16_t>(src[6]) << 8) | src[7]);

    auto write_px = [&](int x, int y, int r, int g, int b) {
        const int dst = (y * 4 + x) * 4;
        out_rgba[dst + 0] = clamp_u8(r);
        out_rgba[dst + 1] = clamp_u8(g);
        out_rgba[dst + 2] = clamp_u8(b);
        out_rgba[dst + 3] = 255;
    };

    if (diff) {
        const int r5 = (src[0] >> 3) & 31, dr = s3(src[0] & 7);
        const int g5 = (src[1] >> 3) & 31, dg = s3(src[1] & 7);
        const int b5 = (src[2] >> 3) & 31, db = s3(src[2] & 7);
        const int r2 = r5 + dr, g2 = g5 + dg, b2 = b5 + db;

        if (r2 < 0 || r2 > 31) {
            // T-mode
            const int r1t = extend_4to8(((src[0] >> 3) & 0x0Cu) | (src[0] & 0x03u));
            const int g1t = extend_4to8((src[1] >> 4) & 0x0Fu);
            const int b1t = extend_4to8(src[1] & 0x0Fu);
            const int r2t = extend_4to8((src[2] >> 4) & 0x0Fu);
            const int g2t = extend_4to8(src[2] & 0x0Fu);
            const int b2t = extend_4to8((src[3] >> 4) & 0x0Fu);
            const int d   = etc2_dist[((src[3] >> 1) & 0x06u) | (src[3] & 0x01u)];
            const int pal[4][3] = {
                {r1t, g1t, b1t},
                {clamp_u8(r2t + d), clamp_u8(g2t + d), clamp_u8(b2t + d)},
                {r2t, g2t, b2t},
                {clamp_u8(r2t - d), clamp_u8(g2t - d), clamp_u8(b2t - d)}
            };
            for (int x = 0; x < 4; ++x) for (int y = 0; y < 4; ++y) {
                const int bit = x * 4 + y;
                const int idx = (((msb_word >> bit) & 1) << 1) | ((lsb_word >> bit) & 1);
                write_px(x, y, pal[idx][0], pal[idx][1], pal[idx][2]);
            }
            return;
        }
        if (g2 < 0 || g2 > 31) {
            // H-mode
            const int r1h = extend_4to8((src[0] >> 3) & 0x0Fu);
            const int g1h = extend_4to8(((src[0] & 0x07u) << 1) | ((src[1] >> 4) & 0x01u));
            const int b1h = extend_4to8((src[1] & 0x08u) | ((src[1] & 0x03u) << 1) | ((src[2] >> 7) & 0x01u));
            const int r2h = extend_4to8((src[2] >> 3) & 0x0Fu);
            const int g2h = extend_4to8(((src[2] & 0x07u) << 1) | ((src[3] >> 7) & 0x01u));
            const int b2h = extend_4to8((src[3] >> 3) & 0x0Fu);
            const int c1  = (r1h << 16) | (g1h << 8) | b1h;
            const int c2  = (r2h << 16) | (g2h << 8) | b2h;
            const int d   = etc2_dist[((src[3] & 0x04u) | (src[3] & 0x01u)) | ((c1 >= c2) ? 2 : 0)];
            const int pal[4][3] = {
                {clamp_u8(r1h + d), clamp_u8(g1h + d), clamp_u8(b1h + d)},
                {clamp_u8(r1h - d), clamp_u8(g1h - d), clamp_u8(b1h - d)},
                {clamp_u8(r2h + d), clamp_u8(g2h + d), clamp_u8(b2h + d)},
                {clamp_u8(r2h - d), clamp_u8(g2h - d), clamp_u8(b2h - d)}
            };
            for (int x = 0; x < 4; ++x) for (int y = 0; y < 4; ++y) {
                const int bit = x * 4 + y;
                const int idx = (((msb_word >> bit) & 1) << 1) | ((lsb_word >> bit) & 1);
                write_px(x, y, pal[idx][0], pal[idx][1], pal[idx][2]);
            }
            return;
        }
        if (b2 < 0 || b2 > 31) {
            // Planar mode
            const int ro = extend_6to8((src[0] >> 1) & 0x3Fu);
            const int go = extend_7to8(((src[0] & 0x01u) << 6) | ((src[1] >> 1) & 0x3Fu));
            const int bo = extend_6to8(((src[1] & 0x01u) << 5) | ((src[2] >> 3) & 0x18u) | (src[2] & 0x07u));
            const int rh = extend_6to8(((src[3] >> 2) & 0x3Eu) | ((src[3] >> 1) & 0x01u));
            const int gh = extend_7to8(src[4] >> 1);
            const int bh = extend_6to8(((src[4] & 0x01u) << 5) | ((src[5] >> 3) & 0x1Fu));
            const int rv = extend_6to8(((src[5] & 0x07u) << 3) | ((src[6] >> 5) & 0x07u));
            const int gv = extend_7to8(((src[6] & 0x1Fu) << 2) | ((src[7] >> 6) & 0x03u));
            const int bv = extend_6to8(src[7] & 0x3Fu);
            for (int y = 0; y < 4; ++y) for (int x = 0; x < 4; ++x) {
                write_px(x, y, (x * (rh - ro) + y * (rv - ro) + 4 * ro + 2) >> 2,
                               (x * (gh - go) + y * (gv - go) + 4 * go + 2) >> 2,
                               (x * (bh - bo) + y * (bv - bo) + 4 * bo + 2) >> 2);
            }
            return;
        }
        // Differential mode
        const int base[2][3] = {
            {extend_5to8(r5), extend_5to8(g5), extend_5to8(b5)},
            {extend_5to8(r2), extend_5to8(g2), extend_5to8(b2)}
        };
        const int tbl[2] = {(src[3] >> 5) & 7, (src[3] >> 2) & 7};
        for (int x = 0; x < 4; ++x) for (int y = 0; y < 4; ++y) {
            const int sub   = flip ? (y >= 2 ? 1 : 0) : (x >= 2 ? 1 : 0);
            const int bit   = x * 4 + y;
            const int sel   = (((msb_word >> bit) & 1) << 1) | ((lsb_word >> bit) & 1);
            const int delta = etc1_mod[tbl[sub]][sel];
            write_px(x, y, base[sub][0] + delta, base[sub][1] + delta, base[sub][2] + delta);
        }
    } else {
        // Individual mode
        const int base[2][3] = {
            {extend_4to8(src[0] >> 4),    extend_4to8(src[1] >> 4),    extend_4to8(src[2] >> 4)},
            {extend_4to8(src[0] & 0x0Fu), extend_4to8(src[1] & 0x0Fu), extend_4to8(src[2] & 0x0Fu)}
        };
        const int tbl[2] = {(src[3] >> 5) & 7, (src[3] >> 2) & 7};
        for (int x = 0; x < 4; ++x) for (int y = 0; y < 4; ++y) {
            const int sub   = flip ? (y >= 2 ? 1 : 0) : (x >= 2 ? 1 : 0);
            const int bit   = x * 4 + y;
            const int sel   = (((msb_word >> bit) & 1) << 1) | ((lsb_word >> bit) & 1);
            const int delta = etc1_mod[tbl[sub]][sel];
            write_px(x, y, base[sub][0] + delta, base[sub][1] + delta, base[sub][2] + delta);
        }
    }
}

inline void decode_eac_alpha_block_rgba8(const std::uint8_t* src, std::uint8_t* out_rgba) {
    static constexpr int eac_mod[16][8] = {
        {-3,-6,-9,-15,2,5,8,14}, {-3,-7,-10,-13,2,6,9,12}, {-2,-5,-8,-13,1,4,7,12}, {-2,-4,-6,-13,1,3,5,12},
        {-3,-6,-8,-12,2,5,7,11}, {-3,-7,-9,-11,2,6,8,10}, {-4,-7,-8,-11,3,6,7,10}, {-3,-5,-8,-11,2,4,7,10},
        {-2,-6,-8,-10,1,5,7,9},  {-2,-5,-8,-10,1,4,7,9},  {-2,-4,-8,-10,1,3,7,9},  {-2,-5,-7,-10,1,4,6,9},
        {-3,-4,-7,-10,2,3,6,9},  {-1,-2,-3,-10,0,1,2,9},  {-4,-6,-8,-9,3,5,7,8},   {-3,-5,-7,-9,2,4,6,8}
    };
    const int base = src[0];
    const int mult = (src[1] >> 4) & 0x0Fu;
    const int tbl  = src[1] & 0x0Fu;
    std::uint64_t bits = 0;
    for (int i = 0; i < 6; ++i) bits = (bits << 8) | src[2 + i];
    for (int x = 0; x < 4; ++x) for (int y = 0; y < 4; ++y) {
        const int p   = x * 4 + y;
        const int idx = static_cast<int>((bits >> (45 - p * 3)) & 7ull);
        out_rgba[(y * 4 + x) * 4 + 3] = clamp_u8(base + eac_mod[tbl][idx] * mult);
    }
}

} // namespace detail

/**
 * Decodes one mip (all layers) from any software-decodable V3D texture format
 * into tightly packed RGBA8 pixels.
 */
inline bool decode_mip_to_rgba8(
    const texture_format fmt,
    const std::uint32_t width,
    const std::uint32_t height,
    const std::uint32_t layers,
    const std::uint8_t* src,
    const std::size_t src_size,
    std::vector<std::uint8_t>& out_rgba8,
    std::string& error) {
    if (!width || !height || !layers || !src) {
        return detail::failure(error, "Invalid mip dimensions or source buffer");
    }
    std::uint64_t expected = 0;
    if (!texture_mip_bytes(fmt, width, height, layers, expected) || src_size != expected) {
        return detail::failure(error, "Source mip byte size does not match format");
    }
    const texture_format_desc desc = get_texture_format_desc(fmt);
    if (!desc.sw_rgba8_decodable) {
        return detail::failure(error, "Texture format is not decodable to RGBA8");
    }
    const std::uint64_t dst_layer_bytes = static_cast<std::uint64_t>(width) * height * 4ull;
    const std::uint64_t total_dst       = dst_layer_bytes * layers;
    if (total_dst > limits::max_texture_mip_bytes) {
        return detail::failure(error, "Decoded RGBA8 mip exceeds 1 GiB");
    }
    // Keep aliased input alive until conversion finishes, including channel expansion.
    const auto before = std::less<const std::uint8_t*>{};
    if (!out_rgba8.empty() && !before(src, out_rgba8.data()) &&
        before(src, out_rgba8.data() + out_rgba8.size())) {
        const auto available = static_cast<std::size_t>(out_rgba8.data() + out_rgba8.size() - src);
        if (src_size > available) return detail::failure(error, "Input exceeds aliased mip buffer");
        bytes converted;
        if (!decode_mip_to_rgba8(fmt, width, height, layers, src, src_size, converted, error)) return false;
        out_rgba8.swap(converted);
        return true;
    }
    out_rgba8.resize(static_cast<std::size_t>(total_dst));

    const std::size_t npx = static_cast<std::size_t>(width) * height * layers;
    if (fmt == texture_format::rgba8_unorm) {
        std::memcpy(out_rgba8.data(), src, static_cast<std::size_t>(total_dst));
        error.clear();
        return true;
    }
    if (fmt == texture_format::bgra8_unorm) {
        std::uint8_t* dst = out_rgba8.data();
        for (std::size_t i = 0; i < npx; ++i) {
            dst[i * 4 + 0] = src[i * 4 + 2];
            dst[i * 4 + 1] = src[i * 4 + 1];
            dst[i * 4 + 2] = src[i * 4 + 0];
            dst[i * 4 + 3] = src[i * 4 + 3];
        }
        error.clear();
        return true;
    }
    if (fmt == texture_format::r8_unorm) {
        std::uint8_t* dst = out_rgba8.data();
        for (std::size_t i = 0; i < npx; ++i) {
            const std::uint8_t v = src[i];
            dst[i * 4 + 0] = v; dst[i * 4 + 1] = v; dst[i * 4 + 2] = v; dst[i * 4 + 3] = 255;
        }
        error.clear();
        return true;
    }
    if (fmt == texture_format::rg8_unorm) {
        std::uint8_t* dst = out_rgba8.data();
        for (std::size_t i = 0; i < npx; ++i) {
            dst[i * 4 + 0] = src[i * 2 + 0];
            dst[i * 4 + 1] = src[i * 2 + 1];
            dst[i * 4 + 2] = 0;
            dst[i * 4 + 3] = 255;
        }
        error.clear();
        return true;
    }

    const std::size_t bx_count        = (width + 3u) / 4u;
    const std::size_t by_count        = (height + 3u) / 4u;
    const std::size_t block_bytes     = desc.block_bytes;
    const std::size_t src_layer_bytes = bx_count * by_count * block_bytes;

    for (std::uint32_t layer = 0; layer < layers; ++layer) {
        const std::uint8_t* src_layer = src + static_cast<std::size_t>(layer) * src_layer_bytes;
        std::uint8_t* dst_layer       = out_rgba8.data() + static_cast<std::size_t>(layer) * static_cast<std::size_t>(dst_layer_bytes);
        std::uint8_t block[64];
        for (std::size_t by = 0; by < by_count; ++by) {
            const std::uint32_t y0    = static_cast<std::uint32_t>(by * 4u);
            const std::uint32_t rows  = std::min<std::uint32_t>(4u, height - y0);
            for (std::size_t bx = 0; bx < bx_count; ++bx) {
                const std::uint8_t* sb = src_layer + (by * bx_count + bx) * block_bytes;
                switch (fmt) {
                case texture_format::bc1_unorm:
                    detail::decode_bc_color_block_rgba8(sb, true, block);
                    break;
                case texture_format::bc3_unorm:
                    detail::decode_bc_color_block_rgba8(sb + 8, false, block);
                    detail::decode_bc3_alpha_block_rgba8(sb, block);
                    break;
                case texture_format::bc5_unorm:
                    detail::decode_bc5_block_rgba8(sb, block);
                    break;
                case texture_format::etc2_rgb8_unorm:
                    detail::decode_etc2_rgb_block_rgba8(sb, block);
                    break;
                case texture_format::etc2_rgba8_unorm:
                    detail::decode_etc2_rgb_block_rgba8(sb + 8, block);
                    detail::decode_eac_alpha_block_rgba8(sb, block);
                    break;
                default:
                    return detail::failure(error, "Unsupported compressed texture format");
                }
                const std::uint32_t x0        = static_cast<std::uint32_t>(bx * 4u);
                const std::size_t copy_bytes  = static_cast<std::size_t>(std::min<std::uint32_t>(4u, width - x0)) * 4u;
                for (std::uint32_t py = 0; py < rows; ++py) {
                    std::uint8_t* dst_row = dst_layer + (static_cast<std::size_t>(y0 + py) * width + x0) * 4u;
                    std::memcpy(dst_row, block + py * 16u, copy_bytes);
                }
            }
        }
    }
    error.clear();
    return true;
}

/**
 * Decodes an entire v3d::texture (all mips and layers) into an uncompressed rgba8_unorm texture.
 * Automatically selects src.mips or src.alt_mips if one of them is software-decodable.
 */
inline bool decode_texture_to_rgba8(const texture& src, texture& out_rgba8, std::string& error) {
    texture_format fmt = src.pixel_format;
    const std::vector<mip>* mips_ptr = &src.mips;
    if (!get_texture_format_desc(fmt).sw_rgba8_decodable &&
        get_texture_format_desc(src.alt_pixel_format).sw_rgba8_decodable &&
        !src.alt_mips.empty()) {
        fmt      = src.alt_pixel_format;
        mips_ptr = &src.alt_mips;
    }
    // Build into detached storage. A caller may convert in place, and copying the
    // source mip chains first would double peak memory even for a separate target.
    if (mips_ptr->empty()) return detail::failure(error, "Texture has no mip levels");
    texture result;
    result.texture_id = src.texture_id;
    result.name = src.name;
    result.width = src.width;
    result.height = src.height;
    result.layers = src.layers;
    result.pixel_format = texture_format::rgba8_unorm;
    result.address_x = src.address_x;
    result.address_y = src.address_y;
    result.filter = src.filter;
    result.lod_group = src.lod_group;
    result.srgb = src.srgb;
    result.is_array = src.is_array;
    result.mips.reserve(mips_ptr->size());
    for (const mip& m : *mips_ptr) {
        mip decoded;
        decoded.width  = m.width;
        decoded.height = m.height;
        decoded.layers = m.layers;
        if (!decode_mip_to_rgba8(fmt, m.width, m.height, m.layers,
                                 m.bytes.data(), m.bytes.size(), decoded.bytes, error)) {
            return false;
        }
        result.mips.push_back(std::move(decoded));
    }
    out_rgba8 = std::move(result);
    error.clear();
    return true;
}

} // namespace v3d
#endif // V3D_H_INCLUDED