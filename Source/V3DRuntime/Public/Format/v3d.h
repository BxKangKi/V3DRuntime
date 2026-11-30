/*
 * Copyright (c) 2026 BxKangKi. SPDX-License-Identifier: MIT
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 *
 * V3D ("Virtual3d") portable binary file format specification.
 * Pure C11 core API + optional C++17 inline facade when compiled as C++.
 *
 * Scope:
 *   - v3d.h / v3d.c define ONLY the pure .v3d binary file format, wire types,
 *     member codecs, container reader/writer, CRC32, and software texture decoders.
 *   - Lua 5.5 scripting API contracts and VM helpers live in v3dlua.h / v3dlua.c.
 *
 * Wire Contract:
 *   - All integer fields are explicitly little-endian; floats are IEEE-754 binary32/64.
 *   - Strings are u32 length-prefixed UTF-8 without a NUL terminator.
 *   - Geometry uses centimeters, left-handed Z-up (+X forward, +Y right, +Z up).
 *   - Quaternion component order is XYZW; transforms apply scale -> rotate -> translate.
 *   - Archive magic is the 9-byte ASCII signature "Virtual3d" (version-free).
 *   - Every binary member begins with a uniform 12-byte header:
 *       [u32 fourcc_magic (version-free)][u32 version][u32 flags]
 *   - Optional trailing TLV extension blocks are enabled when
 *     (flags & V3D_MEMBER_FLAG_HAS_EXTENSIONS) != 0, allowing forward-compatible
 *     feature additions without breaking existing readers.
 */

#ifndef V3D_H_INCLUDED
#define V3D_H_INCLUDED

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifndef V3D_API
#  if defined(V3D_SHARED) && V3D_SHARED
#    if defined(_WIN32)
#      if defined(V3D_BUILDING_CORE)
#        define V3D_API __declspec(dllexport)
#      else
#        define V3D_API __declspec(dllimport)
#      endif
#    elif defined(__GNUC__) || defined(__clang__)
#      define V3D_API __attribute__((visibility("default")))
#    else
#      define V3D_API
#    endif
#  else
#    define V3D_API
#  endif
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 1. Format Identity, Versioning, Flags & Limits (C11 ABI)
 * ============================================================================ */

#define V3D_MAKE_FOURCC(a, b, c, d) \
    ((uint32_t)(uint8_t)(a) | \
    ((uint32_t)(uint8_t)(b) << 8) | \
    ((uint32_t)(uint8_t)(c) << 16) | \
    ((uint32_t)(uint8_t)(d) << 24))

#define V3D_FORMAT_VERSION_MAJOR        1u
#define V3D_FORMAT_VERSION_MINOR        0u
#define V3D_FORMAT_VERSION_PATCH        0u
#define V3D_FORMAT_VERSION_STRING       "1.0.0"

#define V3D_ARCHIVE_MAGIC_BYTES         9u
#define V3D_ARCHIVE_MAGIC_TEXT          "Virtual3d"
#define V3D_ARCHIVE_HEADER_BYTES        80u
#define V3D_ARCHIVE_REVISION            UINT64_C(1)
#define V3D_ARCHIVE_ALIGNMENT           UINT64_C(4096)
#define V3D_ARCHIVE_MAX_BYTES           (UINT64_C(16) * 1024 * 1024 * 1024 * 1024)
#define V3D_ARCHIVE_MAX_DIRECTORY_BYTES (UINT64_C(256) * 1024 * 1024)
#define V3D_ARCHIVE_AUX_CONFIG_COUNT    2u

/* Member FourCC magics — strictly version-free 4-character identifiers. */
#define V3D_MAGIC_MESH                  V3D_MAKE_FOURCC('M', 'E', 'S', 'H')
#define V3D_MAGIC_SKIN                  V3D_MAKE_FOURCC('S', 'K', 'I', 'N')
#define V3D_MAGIC_MATERIAL              V3D_MAKE_FOURCC('M', 'A', 'T', 'L')
#define V3D_MAGIC_TEXTURE               V3D_MAKE_FOURCC('T', 'E', 'X', 'R')
#define V3D_MAGIC_ANIMATION             V3D_MAKE_FOURCC('A', 'N', 'I', 'M')
#define V3D_MAGIC_MANIFEST              V3D_MAKE_FOURCC('M', 'A', 'N', 'F')
#define V3D_MAGIC_METADATA              V3D_MAKE_FOURCC('M', 'E', 'T', 'A')
#define V3D_MAGIC_DEFINITION            V3D_MAKE_FOURCC('D', 'E', 'F', 'N')
#define V3D_MAGIC_JSON                  V3D_MAKE_FOURCC('J', 'S', 'O', 'N')
#define V3D_MAGIC_LUA_SCRIPT            V3D_MAKE_FOURCC('L', 'U', 'A', 'C')

/* Per-member schema versions — all initialized to 1 (spec 1.0.0). */
#define V3D_MEMBER_VERSION_MESH         1u
#define V3D_MEMBER_VERSION_SKIN         1u
#define V3D_MEMBER_VERSION_MATERIAL     1u
#define V3D_MEMBER_VERSION_TEXTURE      1u
#define V3D_MEMBER_VERSION_ANIMATION    1u
#define V3D_MEMBER_VERSION_MANIFEST     1u
#define V3D_MEMBER_VERSION_METADATA     1u
#define V3D_MEMBER_VERSION_DEFINITION   1u
#define V3D_MEMBER_VERSION_JSON         1u
#define V3D_MEMBER_VERSION_LUA_SCRIPT   1u

/* Common member header flags. */
#define V3D_MEMBER_FLAG_NONE            0u
#define V3D_MEMBER_FLAG_HAS_EXTENSIONS  (1u << 31)

/* Texture-specific member header flags. */
#define V3D_TEXTURE_FLAG_HAS_ALT_MIPS   (1u << 0)

/* TLV extension tags & flags. */
#define V3D_EXT_FLAG_CRITICAL_BIT       (1u << 31)
#define V3D_EXT_FLAG_END_TAG            0u
#define V3D_EXT_TAG_CUSTOM_NODES        V3D_MAKE_FOURCC('C', 'N', 'O', 'D')
#define V3D_EXT_TAG_LUA_SCRIPT          V3D_MAKE_FOURCC('L', 'U', 'A', 'C')

/* Core public size limits. */
#define V3D_MAX_NAME_BYTES              4096u
#define V3D_MAX_STRING_BYTES            (64u * 1024u * 1024u)
#define V3D_MAX_MEMBER_BYTES            UINT64_C(2147483647)
#define V3D_MAX_TEXTURE_LAYERS          2048u

/* Centralized collection & structural limits. */
#define V3D_LIMIT_MAX_PRIMITIVES        65536u
#define V3D_LIMIT_MAX_TRANSFORMS        65536u
#define V3D_LIMIT_MAX_VERTICES          100000000u
#define V3D_LIMIT_MAX_INDICES           300000000u
#define V3D_LIMIT_MAX_UV_SETS           16u
#define V3D_LIMIT_MAX_SKIN_SETS         8u
#define V3D_LIMIT_MAX_MORPH_TARGETS     4096u
#define V3D_LIMIT_MAX_BONES             65536u
#define V3D_LIMIT_MAX_WEIGHT_MAPS       4096u
#define V3D_LIMIT_MAX_MATERIAL_PARAMS   65536u
#define V3D_LIMIT_MAX_TEXTURE_DIM       65536u
#define V3D_LIMIT_MAX_TEXTURE_MIPS      32u
#define V3D_LIMIT_MAX_TEXTURE_MIP_BYTES (UINT64_C(1024) * 1024 * 1024)
#define V3D_LIMIT_MAX_ANIMATION_FRAMES  1000000u
#define V3D_LIMIT_MAX_ANIMATION_TRACKS  65536u
#define V3D_LIMIT_MAX_ANIMATION_CURVES  4096u
#define V3D_LIMIT_MAX_ANIMATION_KEYS    UINT64_C(24000000)
#define V3D_LIMIT_MAX_MANIFEST_ENTRIES  1000000u
#define V3D_LIMIT_MAX_MANIFEST_ANIMS    4096u
#define V3D_LIMIT_MAX_ARCHIVE_MODELS    100000u
#define V3D_LIMIT_MAX_ARCHIVE_SOUNDS    100000u
#define V3D_LIMIT_MAX_SCENE_NODES       2000000u
#define V3D_LIMIT_MAX_SCENE_INSTANCES   2000000u
#define V3D_LIMIT_MAX_SCENE_MESHES      1000000u
#define V3D_LIMIT_MAX_COLLIDERS         65536u
#define V3D_LIMIT_MAX_LIGHTS            65536u
#define V3D_LIMIT_MAX_SCRIPT_BYTES      (UINT64_C(2) * 1024 * 1024)
#define V3D_LIMIT_MAX_WAVE_BYTES        (UINT64_C(512) * 1024 * 1024)
#define V3D_LIMIT_MAX_LUA_SCRIPTS       256u

/* ============================================================================
 * 2. Primitive Math, Buffer & Enum Types (C11 ABI)
 * ============================================================================ */

typedef struct v3d_guid {
    uint32_t v[4];
} v3d_guid;

typedef struct v3d_bytes {
    uint8_t* data;
    size_t size;
    size_t capacity;
} v3d_bytes;

typedef struct v3d_str {
    char* data;
    size_t size;
} v3d_str;

typedef struct v3d_vec2 { float x, y; } v3d_vec2;
typedef struct v3d_vec3 { float x, y, z; } v3d_vec3;
typedef struct v3d_vec4 { float x, y, z, w; } v3d_vec4;
typedef struct v3d_dvec3 { double x, y, z; } v3d_dvec3;
typedef struct v3d_quat { double x, y, z, w; } v3d_quat;
typedef struct v3d_joint4 { uint16_t x, y, z, w; } v3d_joint4;

typedef struct v3d_transform {
    v3d_quat rotation;
    v3d_dvec3 translation;
    v3d_dvec3 scale;
} v3d_transform;

typedef struct v3d_bounds {
    v3d_dvec3 minimum;
    v3d_dvec3 maximum;
    bool valid;
} v3d_bounds;

typedef enum v3d_texture_format {
    V3D_TEXFMT_UNKNOWN          = 0,
    V3D_TEXFMT_RGBA8_UNORM      = 1,
    V3D_TEXFMT_BGRA8_UNORM      = 2,
    V3D_TEXFMT_R8_UNORM         = 3,
    V3D_TEXFMT_RG8_UNORM        = 4,
    V3D_TEXFMT_RGBA16_FLOAT     = 5,
    V3D_TEXFMT_R16_FLOAT        = 6,
    V3D_TEXFMT_R32_FLOAT        = 7,
    V3D_TEXFMT_RGBA32_FLOAT     = 8,
    V3D_TEXFMT_R16_UNORM        = 9,
    V3D_TEXFMT_BC1_UNORM        = 10,
    V3D_TEXFMT_BC2_UNORM        = 11,
    V3D_TEXFMT_BC3_UNORM        = 12,
    V3D_TEXFMT_BC4_UNORM        = 13,
    V3D_TEXFMT_BC5_UNORM        = 14,
    V3D_TEXFMT_BC6H_UFLOAT      = 15,
    V3D_TEXFMT_BC7_UNORM        = 16,
    V3D_TEXFMT_ASTC_4X4_UNORM   = 20,
    V3D_TEXFMT_ASTC_6X6_UNORM   = 21,
    V3D_TEXFMT_ASTC_8X8_UNORM   = 22,
    V3D_TEXFMT_ASTC_10X10_UNORM = 23,
    V3D_TEXFMT_ASTC_12X12_UNORM = 24,
    V3D_TEXFMT_ETC2_RGB8_UNORM  = 30,
    V3D_TEXFMT_ETC2_RGBA8_UNORM = 31
} v3d_texture_format;

typedef enum v3d_address_mode {
    V3D_ADDRESS_WRAP   = 0,
    V3D_ADDRESS_CLAMP  = 1,
    V3D_ADDRESS_MIRROR = 2
} v3d_address_mode;

typedef enum v3d_filter_mode {
    V3D_FILTER_NEAREST   = 0,
    V3D_FILTER_BILINEAR  = 1,
    V3D_FILTER_TRILINEAR = 2,
    V3D_FILTER_DEFAULT   = 3
} v3d_filter_mode;

typedef enum v3d_lua_payload_kind {
    V3D_LUA_PAYLOAD_NONE     = 0,
    V3D_LUA_PAYLOAD_BYTECODE = 2
} v3d_lua_payload_kind;

#define V3D_LUA_FLAG_NONE         0u
#define V3D_LUA_FLAG_STRIPPED     (1u << 0)
#define V3D_LUA_FLAG_WORLD_SCRIPT (1u << 1)
#define V3D_LUA_FLAG_MODEL_SCRIPT (1u << 2)

typedef struct v3d_texture_format_desc {
    uint32_t block_w;
    uint32_t block_h;
    uint32_t block_bytes;
    bool sw_rgba8_decodable;
} v3d_texture_format_desc;

/* ============================================================================
 * 3. Core Asset, Archive & Scene C Data Structures
 * ============================================================================ */

typedef struct v3d_morph_target {
    v3d_str name;
    v3d_vec3* positions;
    size_t position_count;
    v3d_vec3* normals;
    size_t normal_count;
} v3d_morph_target;

typedef struct v3d_uv_set {
    v3d_vec2* data;
    size_t count;
} v3d_uv_set;

typedef struct v3d_joint_set {
    v3d_joint4* data;
    size_t count;
} v3d_joint_set;

typedef struct v3d_weight_set {
    v3d_vec4* data;
    size_t count;
} v3d_weight_set;

typedef struct v3d_i32_str_entry {
    int32_t key;
    v3d_str value;
} v3d_i32_str_entry;

typedef struct v3d_weight_map_entry {
    v3d_str key;
    float* values;
    size_t value_count;
} v3d_weight_map_entry;

typedef struct v3d_primitive {
    v3d_vec3* positions;
    size_t position_count;
    v3d_vec3* normals;
    size_t normal_count;
    v3d_vec4* tangents;
    size_t tangent_count;
    v3d_uv_set* uvs;
    size_t uv_set_count;
    uint32_t* indices;
    size_t index_count;
    v3d_joint_set* joints;
    size_t joint_set_count;
    v3d_weight_set* weights;
    size_t weight_set_count;
    v3d_vec4* colors;
    size_t color_count;
    v3d_morph_target* morph_targets;
    size_t morph_target_count;
    v3d_i32_str_entry* bone_map;
    size_t bone_map_count;
    v3d_weight_map_entry* weight_maps;
    size_t weight_map_count;
    v3d_str material_name;
    int32_t material_id;
    int32_t mode;
    bool has_material;
    bool high_precision_uvs;
    bool high_precision_weights;
    bool disable_shadows;
    bool has_indices;
} v3d_primitive;

typedef struct v3d_mesh {
    int32_t mesh_index;
    v3d_str name;
    v3d_primitive* primitives;
    size_t primitive_count;
    v3d_transform* additional_transforms;
    size_t additional_transform_count;
    bool has_normals;
    bool has_tangents;
    bool has_uv;
    bool has_vertex_colors;
} v3d_mesh;

typedef struct v3d_bone {
    v3d_str name;
    int32_t parent_index;
    v3d_transform local_transform;
} v3d_bone;

typedef struct v3d_skin {
    int32_t skin_index;
    v3d_bone* bones;
    size_t bone_count;
    v3d_i32_str_entry* joint_bone_map;
    size_t joint_bone_map_count;
} v3d_skin;

typedef struct v3d_animation_track {
    v3d_str bone_name;
    v3d_vec3* positions;
    size_t position_count;
    v3d_vec4* rotations;
    size_t rotation_count;
    v3d_vec3* scales;
    size_t scale_count;
} v3d_animation_track;

typedef struct v3d_animation_curve {
    v3d_str name;
    v3d_vec2* keys;
    size_t key_count;
} v3d_animation_curve;

typedef struct v3d_animation {
    int32_t animation_id;
    int32_t skin_index;
    v3d_str name;
    float duration;
    float frames_per_second;
    uint32_t frame_count;
    v3d_animation_track* tracks;
    size_t track_count;
    v3d_animation_curve* morph_curves;
    size_t morph_curve_count;
} v3d_animation;

typedef struct v3d_scalar_parameter {
    v3d_str name;
    float value;
} v3d_scalar_parameter;

typedef struct v3d_vector_parameter {
    v3d_str name;
    v3d_vec4 value;
} v3d_vector_parameter;

typedef struct v3d_texture_parameter {
    v3d_str name;
    int32_t texture_id;
} v3d_texture_parameter;

typedef struct v3d_material {
    int32_t material_id;
    v3d_str name;
    v3d_str base_material_path;
    uint8_t material_type;
    bool unlit;
    v3d_scalar_parameter* scalars;
    size_t scalar_count;
    v3d_vector_parameter* vectors;
    size_t vector_count;
    v3d_texture_parameter* textures;
    size_t texture_count;
} v3d_material;

typedef struct v3d_mip {
    uint32_t width;
    uint32_t height;
    uint32_t layers;
    v3d_bytes bytes;
} v3d_mip;

typedef struct v3d_texture {
    int32_t texture_id;
    v3d_str name;
    uint32_t width;
    uint32_t height;
    uint32_t layers;
    v3d_texture_format pixel_format;
    uint8_t address_x;
    uint8_t address_y;
    uint8_t filter;
    uint8_t lod_group;
    bool srgb;
    bool is_array;
    v3d_mip* mips;
    size_t mip_count;
    v3d_texture_format alt_pixel_format;
    v3d_mip* alt_mips;
    size_t alt_mip_count;
} v3d_texture;

typedef struct v3d_range {
    v3d_str name;
    uint64_t offset;
    uint64_t stored_size;
    uint64_t uncompressed_size;
    uint32_t crc;
    uint8_t codec;
} v3d_range;

typedef struct v3d_i32_range_entry {
    int32_t key;
    v3d_range value;
} v3d_i32_range_entry;

typedef struct v3d_manifest {
    v3d_i32_range_entry* mesh_ranges;
    size_t mesh_range_count;
    v3d_i32_range_entry* skin_ranges;
    size_t skin_range_count;
    v3d_i32_range_entry* material_ranges;
    size_t material_range_count;
    v3d_i32_range_entry* texture_ranges;
    size_t texture_range_count;
    v3d_i32_range_entry* animation_ranges;
    size_t animation_range_count;
    v3d_i32_str_entry* mesh_names;
    size_t mesh_name_count;
} v3d_manifest;

typedef struct v3d_archive_header {
    uint64_t directory_offset;
    uint64_t directory_size;
    uint64_t revision;
    uint32_t directory_crc;
    uint32_t model_count;
    uint32_t sound_count;
    v3d_guid build_id;
    uint32_t flags;
} v3d_archive_header;

typedef struct v3d_model_summary {
    int32_t source_node_count;
    int32_t source_mesh_count;
    int32_t source_material_count;
    int32_t source_texture_count;
    v3d_dvec3 center;
    v3d_dvec3 size;
} v3d_model_summary;

typedef struct v3d_gravity_field {
    bool enabled;
    uint8_t falloff;
    int32_t priority;
    double radius_cm;
    double strength_cm_per_second_squared;
    v3d_dvec3 local_center;
} v3d_gravity_field;

typedef struct v3d_model_record {
    v3d_guid uuid;
    uint8_t asset_type;
    uint8_t model_type;
    uint8_t dynamic_type;
    uint8_t item_type;
    uint8_t vehicle_type;
    v3d_str name;
    v3d_str display_name;
    v3d_gravity_field gravity;
    v3d_model_summary summary;
    v3d_range definition_range;
    v3d_range metadata_range;
    v3d_range manifest_range;
} v3d_model_record;

typedef struct v3d_sound_record {
    v3d_guid uuid;
    v3d_str name;
    v3d_str display_name;
    v3d_range definition_range;
    v3d_range wave_range;
} v3d_sound_record;

typedef struct v3d_lua_script_asset {
    v3d_str name;
    v3d_str entry_point;
    v3d_lua_payload_kind kind;
    uint8_t lua_version_major;
    uint8_t lua_version_minor;
    uint8_t flags;
    v3d_bytes bytecode;
} v3d_lua_script_asset;

typedef struct v3d_archive_directory {
    v3d_range config_range;
    v3d_range* config_ranges;
    size_t config_range_count;
    v3d_model_record* models;
    size_t model_count;
    v3d_sound_record* sounds;
    size_t sound_count;
    v3d_range* lua_script_ranges;
    size_t lua_script_range_count;
} v3d_archive_directory;

typedef struct v3d_node_transform {
    int32_t node_index;
    int32_t parent_index;
    int32_t mesh_index;
    int32_t skin_index;
    v3d_str name;
    v3d_transform local_transform;
} v3d_node_transform;

typedef struct v3d_scene_instance {
    v3d_str mesh_name;
    v3d_transform world_transform;
    int32_t coarse_chunk[3];
    int32_t fine_chunk[3];
    bool always_loaded;
} v3d_scene_instance;

typedef struct v3d_water_instance {
    v3d_transform world_transform;
    float stream_radius;
} v3d_water_instance;

typedef struct v3d_collider {
    uint8_t type;
    v3d_dvec3 center;
    v3d_dvec3 size;
} v3d_collider;

typedef struct v3d_light {
    uint8_t type;
    v3d_dvec3 location;
    v3d_dvec3 rotation;
    float color_r, color_g, color_b;
    float intensity, source_radius, soft_source_radius;
    float attenuation_radius, length;
    float inner_cone_angle, outer_cone_angle;
    float source_width, source_height;
    float barn_door_angle, barn_door_length;
    uint8_t unit;
} v3d_light;

typedef struct v3d_mesh_settings {
    bool complex_collision;
    bool simple_collision;
    bool is_entity;
    v3d_collider* colliders;
    size_t collider_count;
    v3d_light* lights;
    size_t light_count;
} v3d_mesh_settings;

typedef struct v3d_scene_mesh {
    int32_t lods[4];
    v3d_dvec3 extent;
    v3d_dvec3 size;
    v3d_mesh_settings settings;
} v3d_scene_mesh;

typedef struct v3d_str_instance_entry {
    v3d_str key;
    v3d_scene_instance value;
} v3d_str_instance_entry;

typedef struct v3d_str_water_entry {
    v3d_str key;
    v3d_water_instance value;
} v3d_str_water_entry;

typedef struct v3d_str_scene_mesh_entry {
    v3d_str key;
    v3d_scene_mesh value;
} v3d_str_scene_mesh_entry;

typedef struct v3d_str_settings_entry {
    v3d_str key;
    v3d_mesh_settings value;
} v3d_str_settings_entry;

typedef struct v3d_str_bytes_entry {
    v3d_str key;
    v3d_bytes value;
} v3d_str_bytes_entry;

typedef struct v3d_model_metadata {
    v3d_model_summary summary;
    v3d_node_transform* nodes;
    size_t node_count;
    v3d_str_instance_entry* instances;
    size_t instance_count;
    v3d_str_water_entry* waters;
    size_t water_count;
    v3d_str_scene_mesh_entry* meshes;
    size_t mesh_count;
    v3d_str_settings_entry* settings;
    size_t setting_count;
    v3d_str_bytes_entry* custom_nodes;
    size_t custom_node_count;
    v3d_bytes lua_script;
} v3d_model_metadata;

typedef struct v3d_str_str_entry {
    v3d_str key;
    v3d_str value;
} v3d_str_str_entry;

typedef struct v3d_model_definition {
    v3d_str_str_entry* bones;
    size_t bone_count;
    v3d_str json;
} v3d_model_definition;

typedef struct v3d_archive_limits {
    uint64_t directory_bytes;
    uint64_t member_bytes;
} v3d_archive_limits;

typedef bool (*v3d_read_at_fn)(void* user_data, uint64_t offset, uint8_t* dst, size_t size);
typedef bool (*v3d_decompress_fn)(void* user_data,
                                  const uint8_t* src, size_t src_size,
                                  uint8_t* dst, size_t dst_size,
                                  char* err_buf, size_t err_cap);

typedef struct v3d_archive_reader v3d_archive_reader;
typedef struct v3d_archive_writer v3d_archive_writer;

/* ============================================================================
 * 4. Memory Lifecycle & Core Utility Functions (C11 ABI)
 * ============================================================================ */

V3D_API void v3d_free_bytes(v3d_bytes* b);
V3D_API void v3d_free_str(v3d_str* s);
V3D_API void v3d_free_range(v3d_range* r);
V3D_API void v3d_free_mesh(v3d_mesh* m);
V3D_API void v3d_free_skin(v3d_skin* s);
V3D_API void v3d_free_material(v3d_material* m);
V3D_API void v3d_free_texture(v3d_texture* t);
V3D_API void v3d_free_animation(v3d_animation* a);
V3D_API void v3d_free_manifest(v3d_manifest* m);
V3D_API void v3d_free_model_metadata(v3d_model_metadata* m);
V3D_API void v3d_free_model_definition(v3d_model_definition* d);
V3D_API void v3d_free_lua_script_asset(v3d_lua_script_asset* a);
V3D_API void v3d_free_archive_directory(v3d_archive_directory* d);

V3D_API uint32_t v3d_crc32(const uint8_t* data, size_t size);
V3D_API void v3d_guid_digits(v3d_guid value, char out33[33]);
V3D_API v3d_texture_format_desc v3d_get_texture_format_desc(v3d_texture_format format);
V3D_API bool v3d_texture_mip_bytes(v3d_texture_format format, uint32_t w, uint32_t h,
                                   uint32_t layers, uint64_t* out);
V3D_API v3d_bounds v3d_mesh_bounds(const v3d_mesh* value);
V3D_API bool v3d_is_lua_bytecode_signature(const uint8_t* data, size_t size);

V3D_API bool v3d_safe_member_name(const char* s, size_t len);
V3D_API bool v3d_suffix(const char* s, size_t len, const char* end, size_t end_len);
V3D_API bool v3d_valid_range(const v3d_range* r, uint64_t end, uint64_t limit);

/* ============================================================================
 * 5. Member Validation & Codecs (C11 ABI)
 * ============================================================================ */

V3D_API bool v3d_validate_mesh(const v3d_mesh* m, char* err_buf, size_t err_cap);
V3D_API bool v3d_encode_mesh(const v3d_mesh* m, v3d_bytes* out, char* err_buf, size_t err_cap);
V3D_API bool v3d_decode_mesh(const uint8_t* data, size_t size, v3d_mesh* out,
                             bool dependencies_only, char* err_buf, size_t err_cap);

V3D_API bool v3d_validate_skin(const v3d_skin* s, char* err_buf, size_t err_cap);
V3D_API bool v3d_encode_skin(const v3d_skin* s, v3d_bytes* out, char* err_buf, size_t err_cap);
V3D_API bool v3d_decode_skin(const uint8_t* data, size_t size, v3d_skin* out,
                             char* err_buf, size_t err_cap);

V3D_API bool v3d_validate_material(const v3d_material* m, char* err_buf, size_t err_cap);
V3D_API bool v3d_encode_material(const v3d_material* m, v3d_bytes* out, char* err_buf, size_t err_cap);
V3D_API bool v3d_decode_material(const uint8_t* data, size_t size, v3d_material* out,
                                 char* err_buf, size_t err_cap);

V3D_API bool v3d_validate_texture(const v3d_texture* t, char* err_buf, size_t err_cap);
V3D_API bool v3d_encode_texture(const v3d_texture* t, v3d_bytes* out, char* err_buf, size_t err_cap);
V3D_API bool v3d_decode_texture(const uint8_t* data, size_t size, v3d_texture* out,
                                uint32_t max_resolution, char* err_buf, size_t err_cap);

V3D_API bool v3d_validate_animation(const v3d_animation* a, char* err_buf, size_t err_cap);
V3D_API bool v3d_encode_animation(const v3d_animation* a, v3d_bytes* out, char* err_buf, size_t err_cap);
V3D_API bool v3d_decode_animation(const uint8_t* data, size_t size, v3d_animation* out,
                                  char* err_buf, size_t err_cap);

V3D_API bool v3d_validate_manifest(const v3d_manifest* m, char* err_buf, size_t err_cap);
V3D_API bool v3d_encode_manifest(const v3d_manifest* m, v3d_bytes* out, char* err_buf, size_t err_cap);
V3D_API bool v3d_decode_manifest(const uint8_t* data, size_t size, v3d_manifest* out,
                                 char* err_buf, size_t err_cap);

/* ============================================================================
 * 6. Archive Container, Directory & Scene Metadata API (C11 ABI)
 * ============================================================================ */

V3D_API bool v3d_encode_header(const v3d_archive_header* h, v3d_bytes* out, char* err_buf, size_t err_cap);
V3D_API bool v3d_decode_header(const uint8_t* data, size_t size, uint64_t file_size,
                               v3d_archive_header* out, char* err_buf, size_t err_cap);

V3D_API bool v3d_validate_model_metadata(const v3d_model_metadata* m, char* err_buf, size_t err_cap);
V3D_API bool v3d_encode_model_metadata(const v3d_model_metadata* m, v3d_bytes* out,
                                       char* err_buf, size_t err_cap);
V3D_API bool v3d_decode_model_metadata(const uint8_t* data, size_t size, v3d_model_metadata* out,
                                       char* err_buf, size_t err_cap);

V3D_API bool v3d_encode_model_definition(const v3d_model_definition* d, v3d_bytes* out,
                                         char* err_buf, size_t err_cap);
V3D_API bool v3d_decode_model_definition(const uint8_t* data, size_t size, v3d_model_definition* out,
                                         char* err_buf, size_t err_cap);

V3D_API bool v3d_encode_json(const char* json, size_t json_len, v3d_bytes* out,
                             char* err_buf, size_t err_cap);
V3D_API bool v3d_decode_json(const uint8_t* data, size_t size, v3d_str* out,
                             char* err_buf, size_t err_cap);

V3D_API bool v3d_encode_lua_script_asset(const v3d_lua_script_asset* asset, v3d_bytes* out,
                                         char* err_buf, size_t err_cap);
V3D_API bool v3d_decode_lua_script_asset(const uint8_t* data, size_t size, v3d_lua_script_asset* out,
                                         char* err_buf, size_t err_cap);

V3D_API bool v3d_encode_lua_script(const uint8_t* bytecode_or_source, size_t size, v3d_bytes* out,
                                   char* err_buf, size_t err_cap);
V3D_API bool v3d_decode_lua_script(const uint8_t* data, size_t size, v3d_bytes* out,
                                   char* err_buf, size_t err_cap);

V3D_API bool v3d_validate_directory(const v3d_archive_directory* d, const v3d_archive_header* h,
                                    char* err_buf, size_t err_cap);
V3D_API bool v3d_encode_directory(const v3d_archive_directory* d, uint64_t revision, v3d_bytes* out,
                                  char* err_buf, size_t err_cap);
V3D_API bool v3d_decode_directory(const uint8_t* data, size_t size, const v3d_archive_header* h,
                                  v3d_archive_directory* out, char* err_buf, size_t err_cap);

/* Archive Reader (C11) */
V3D_API v3d_archive_reader* v3d_archive_reader_create(void);
V3D_API void v3d_archive_reader_destroy(v3d_archive_reader* reader);
V3D_API void v3d_archive_reader_close(v3d_archive_reader* reader);
V3D_API bool v3d_archive_reader_is_open(const v3d_archive_reader* reader);
V3D_API const v3d_archive_header* v3d_archive_reader_header(const v3d_archive_reader* reader);
V3D_API const v3d_archive_directory* v3d_archive_reader_directory(const v3d_archive_reader* reader);
V3D_API bool v3d_archive_reader_open(v3d_archive_reader* reader,
                                     v3d_read_at_fn read_fn, void* read_user_data,
                                     uint64_t file_size,
                                     v3d_decompress_fn decompress_fn, void* decompress_user_data,
                                     const v3d_archive_limits* limits,
                                     char* err_buf, size_t err_cap);
V3D_API bool v3d_archive_reader_open_file(v3d_archive_reader* reader,
                                          const char* path,
                                          v3d_decompress_fn decompress_fn, void* decompress_user_data,
                                          const v3d_archive_limits* limits,
                                          char* err_buf, size_t err_cap);
V3D_API const v3d_model_record* v3d_archive_reader_find_model(const v3d_archive_reader* reader,
                                                              v3d_guid id);
V3D_API const v3d_sound_record* v3d_archive_reader_find_sound(const v3d_archive_reader* reader,
                                                              v3d_guid id);
V3D_API bool v3d_archive_reader_read_member(const v3d_archive_reader* reader,
                                            const v3d_range* member,
                                            v3d_bytes* out,
                                            char* err_buf, size_t err_cap);
V3D_API bool v3d_archive_reader_read_json(const v3d_archive_reader* reader,
                                          const v3d_range* member,
                                          v3d_str* out,
                                          char* err_buf, size_t err_cap);
V3D_API bool v3d_archive_reader_read_lua_script(const v3d_archive_reader* reader,
                                                const v3d_range* member,
                                                v3d_lua_script_asset* out,
                                                char* err_buf, size_t err_cap);
V3D_API bool v3d_archive_reader_read_metadata(const v3d_archive_reader* reader,
                                              const v3d_model_record* model,
                                              v3d_model_metadata* out,
                                              char* err_buf, size_t err_cap);
V3D_API bool v3d_archive_reader_read_manifest(const v3d_archive_reader* reader,
                                              const v3d_model_record* model,
                                              v3d_manifest* out,
                                              char* err_buf, size_t err_cap);

/* Archive Writer (C11) */
V3D_API v3d_archive_writer* v3d_archive_writer_create(void);
V3D_API void v3d_archive_writer_destroy(v3d_archive_writer* writer);
V3D_API bool v3d_archive_writer_open_file(v3d_archive_writer* writer, const char* path,
                                          char* err_buf, size_t err_cap);
V3D_API bool v3d_archive_writer_add_member(v3d_archive_writer* writer,
                                           const char* name,
                                           const uint8_t* data, size_t data_size,
                                           v3d_range* out,
                                           char* err_buf, size_t err_cap);
V3D_API bool v3d_archive_writer_add_json(v3d_archive_writer* writer,
                                         const char* name,
                                         const char* json, size_t json_len,
                                         v3d_range* out,
                                         char* err_buf, size_t err_cap);
V3D_API bool v3d_archive_writer_add_lua_script(v3d_archive_writer* writer,
                                               const char* name,
                                               const v3d_lua_script_asset* asset,
                                               v3d_range* out,
                                               char* err_buf, size_t err_cap);
V3D_API bool v3d_archive_writer_finish(v3d_archive_writer* writer,
                                       const v3d_archive_directory* directory,
                                       v3d_guid build_id,
                                       char* err_buf, size_t err_cap);

/* ============================================================================
 * 7. Software Texture Block Decoders (BC1, BC3, BC5, ETC2, EAC -> RGBA8)
 * ============================================================================ */

V3D_API bool v3d_decode_mip_to_rgba8(
    v3d_texture_format fmt,
    uint32_t width,
    uint32_t height,
    uint32_t layers,
    const uint8_t* src,
    size_t src_size,
    v3d_bytes* out_rgba8,
    char* err_buf,
    size_t err_cap);

V3D_API bool v3d_decode_texture_to_rgba8(
    const v3d_texture* src,
    v3d_texture* out_rgba8,
    char* err_buf,
    size_t err_cap);

#ifdef __cplusplus
} /* extern "C" */

/* ============================================================================
 * 8. Optional C++17 Inline Facade (Delegates 100% to the C11 Core in v3d.c)
 * ============================================================================ */

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace v3d {

static_assert(sizeof(float) == 4 && sizeof(double) == 8 &&
    std::numeric_limits<float>::is_iec559 && std::numeric_limits<double>::is_iec559,
    "V3D requires IEEE-754 binary32/binary64");

using bytes = std::vector<std::uint8_t>;
using guid  = std::array<std::uint32_t, 4>;

constexpr std::uint32_t make_fourcc(char a, char b, char c, char d) noexcept {
    return V3D_MAKE_FOURCC(a, b, c, d);
}

inline constexpr std::size_t archive_magic_bytes = V3D_ARCHIVE_MAGIC_BYTES;
inline constexpr std::array<std::uint8_t, archive_magic_bytes> archive_magic = {
    'V', 'i', 'r', 't', 'u', 'a', 'l', '3', 'd'
};
inline constexpr char archive_magic_text[] = V3D_ARCHIVE_MAGIC_TEXT;

constexpr std::uint32_t format_version_major        = V3D_FORMAT_VERSION_MAJOR;
constexpr std::uint32_t format_version_minor        = V3D_FORMAT_VERSION_MINOR;
constexpr std::uint32_t format_version_patch        = V3D_FORMAT_VERSION_PATCH;
inline constexpr char   format_version_string[]     = V3D_FORMAT_VERSION_STRING;

constexpr std::uint32_t archive_header_bytes        = V3D_ARCHIVE_HEADER_BYTES;
constexpr std::uint64_t archive_revision            = V3D_ARCHIVE_REVISION;
constexpr std::uint64_t archive_alignment           = V3D_ARCHIVE_ALIGNMENT;
constexpr std::uint64_t archive_max_bytes           = V3D_ARCHIVE_MAX_BYTES;
constexpr std::uint64_t archive_max_directory_bytes = V3D_ARCHIVE_MAX_DIRECTORY_BYTES;
inline constexpr std::size_t archive_aux_config_count = V3D_ARCHIVE_AUX_CONFIG_COUNT;

namespace member_magic {
    constexpr std::uint32_t mesh       = V3D_MAGIC_MESH;
    constexpr std::uint32_t skin       = V3D_MAGIC_SKIN;
    constexpr std::uint32_t material   = V3D_MAGIC_MATERIAL;
    constexpr std::uint32_t texture    = V3D_MAGIC_TEXTURE;
    constexpr std::uint32_t animation  = V3D_MAGIC_ANIMATION;
    constexpr std::uint32_t manifest   = V3D_MAGIC_MANIFEST;
    constexpr std::uint32_t metadata   = V3D_MAGIC_METADATA;
    constexpr std::uint32_t definition = V3D_MAGIC_DEFINITION;
    constexpr std::uint32_t json       = V3D_MAGIC_JSON;
    constexpr std::uint32_t lua_script = V3D_MAGIC_LUA_SCRIPT;
} // namespace member_magic

namespace member_version {
    constexpr std::uint32_t mesh       = V3D_MEMBER_VERSION_MESH;
    constexpr std::uint32_t skin       = V3D_MEMBER_VERSION_SKIN;
    constexpr std::uint32_t material   = V3D_MEMBER_VERSION_MATERIAL;
    constexpr std::uint32_t texture    = V3D_MEMBER_VERSION_TEXTURE;
    constexpr std::uint32_t animation  = V3D_MEMBER_VERSION_ANIMATION;
    constexpr std::uint32_t manifest   = V3D_MEMBER_VERSION_MANIFEST;
    constexpr std::uint32_t metadata   = V3D_MEMBER_VERSION_METADATA;
    constexpr std::uint32_t definition = V3D_MEMBER_VERSION_DEFINITION;
    constexpr std::uint32_t json       = V3D_MEMBER_VERSION_JSON;
    constexpr std::uint32_t lua_script = V3D_MEMBER_VERSION_LUA_SCRIPT;
} // namespace member_version

namespace member_flags {
    constexpr std::uint32_t none           = V3D_MEMBER_FLAG_NONE;
    constexpr std::uint32_t has_extensions = V3D_MEMBER_FLAG_HAS_EXTENSIONS;
} // namespace member_flags

namespace texture_flags {
    constexpr std::uint32_t has_alt_mips = V3D_TEXTURE_FLAG_HAS_ALT_MIPS;
} // namespace texture_flags

namespace extension_flags {
    constexpr std::uint32_t critical_bit = V3D_EXT_FLAG_CRITICAL_BIT;
    constexpr std::uint32_t end_tag      = V3D_EXT_FLAG_END_TAG;
} // namespace extension_flags

namespace extension_tag {
    constexpr std::uint32_t custom_nodes = V3D_EXT_TAG_CUSTOM_NODES;
    constexpr std::uint32_t lua_script   = V3D_EXT_TAG_LUA_SCRIPT;
} // namespace extension_tag

constexpr std::uint32_t max_name_bytes     = V3D_MAX_NAME_BYTES;
constexpr std::uint32_t max_string_bytes   = V3D_MAX_STRING_BYTES;
constexpr std::uint64_t max_member_bytes   = V3D_MAX_MEMBER_BYTES;
constexpr std::uint32_t max_texture_layers = V3D_MAX_TEXTURE_LAYERS;

namespace limits {
    constexpr std::uint32_t max_primitives         = V3D_LIMIT_MAX_PRIMITIVES;
    constexpr std::uint32_t max_transforms         = V3D_LIMIT_MAX_TRANSFORMS;
    constexpr std::uint32_t max_vertices           = V3D_LIMIT_MAX_VERTICES;
    constexpr std::uint32_t max_indices            = V3D_LIMIT_MAX_INDICES;
    constexpr std::uint32_t max_uv_sets            = V3D_LIMIT_MAX_UV_SETS;
    constexpr std::uint32_t max_skin_sets          = V3D_LIMIT_MAX_SKIN_SETS;
    constexpr std::uint32_t max_morph_targets      = V3D_LIMIT_MAX_MORPH_TARGETS;
    constexpr std::uint32_t max_bones              = V3D_LIMIT_MAX_BONES;
    constexpr std::uint32_t max_weight_maps        = V3D_LIMIT_MAX_WEIGHT_MAPS;
    constexpr std::uint32_t max_material_params    = V3D_LIMIT_MAX_MATERIAL_PARAMS;
    constexpr std::uint32_t max_texture_dim        = V3D_LIMIT_MAX_TEXTURE_DIM;
    constexpr std::uint32_t max_texture_mips       = V3D_LIMIT_MAX_TEXTURE_MIPS;
    constexpr std::uint64_t max_texture_mip_bytes  = V3D_LIMIT_MAX_TEXTURE_MIP_BYTES;
    constexpr std::uint32_t max_animation_frames   = V3D_LIMIT_MAX_ANIMATION_FRAMES;
    constexpr std::uint32_t max_animation_tracks   = V3D_LIMIT_MAX_ANIMATION_TRACKS;
    constexpr std::uint32_t max_animation_curves   = V3D_LIMIT_MAX_ANIMATION_CURVES;
    constexpr std::uint64_t max_animation_keys     = V3D_LIMIT_MAX_ANIMATION_KEYS;
    constexpr std::uint32_t max_manifest_entries   = V3D_LIMIT_MAX_MANIFEST_ENTRIES;
    constexpr std::uint32_t max_manifest_anims     = V3D_LIMIT_MAX_MANIFEST_ANIMS;
    constexpr std::uint32_t max_archive_models     = V3D_LIMIT_MAX_ARCHIVE_MODELS;
    constexpr std::uint32_t max_archive_sounds     = V3D_LIMIT_MAX_ARCHIVE_SOUNDS;
    constexpr std::uint32_t max_scene_nodes        = V3D_LIMIT_MAX_SCENE_NODES;
    constexpr std::uint32_t max_scene_instances    = V3D_LIMIT_MAX_SCENE_INSTANCES;
    constexpr std::uint32_t max_scene_meshes       = V3D_LIMIT_MAX_SCENE_MESHES;
    constexpr std::uint32_t max_colliders          = V3D_LIMIT_MAX_COLLIDERS;
    constexpr std::uint32_t max_lights             = V3D_LIMIT_MAX_LIGHTS;
    constexpr std::uint64_t max_script_bytes       = V3D_LIMIT_MAX_SCRIPT_BYTES;
    constexpr std::uint64_t max_wave_bytes         = V3D_LIMIT_MAX_WAVE_BYTES;
    constexpr std::uint32_t max_lua_scripts        = V3D_LIMIT_MAX_LUA_SCRIPTS;
} // namespace limits

struct vec2   { float x = 0, y = 0; };
struct vec3   { float x = 0, y = 0, z = 0; };
struct vec4   { float x = 0, y = 0, z = 0, w = 0; };
struct dvec3  { double x = 0, y = 0, z = 0; };
struct quat   { double x = 0, y = 0, z = 0, w = 1; };
struct joint4 { std::uint16_t x = 0, y = 0, z = 0, w = 0; };

static_assert(sizeof(vec2) == sizeof(v3d_vec2) && std::is_trivially_copyable_v<vec2>, "vec2 layout mismatch");
static_assert(sizeof(vec3) == sizeof(v3d_vec3) && std::is_trivially_copyable_v<vec3>, "vec3 layout mismatch");
static_assert(sizeof(vec4) == sizeof(v3d_vec4) && std::is_trivially_copyable_v<vec4>, "vec4 layout mismatch");
static_assert(sizeof(dvec3) == sizeof(v3d_dvec3) && std::is_trivially_copyable_v<dvec3>, "dvec3 layout mismatch");
static_assert(sizeof(joint4) == sizeof(v3d_joint4) && std::is_trivially_copyable_v<joint4>, "joint4 layout mismatch");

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

struct animation_track {
    std::string bone_name;
    std::vector<vec3> positions, scales;
    std::vector<vec4> rotations;
};

struct animation_curve {
    std::string name;
    std::vector<vec2> keys;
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
    std::string name, base_material_path;
    std::uint8_t material_type = 0;
    bool unlit = false;
    std::vector<scalar_parameter> scalars;
    std::vector<vector_parameter> vectors;
    std::vector<texture_parameter> textures;
};

enum class texture_format : std::uint32_t {
    unknown          = V3D_TEXFMT_UNKNOWN,
    rgba8_unorm      = V3D_TEXFMT_RGBA8_UNORM,
    bgra8_unorm      = V3D_TEXFMT_BGRA8_UNORM,
    r8_unorm         = V3D_TEXFMT_R8_UNORM,
    rg8_unorm        = V3D_TEXFMT_RG8_UNORM,
    rgba16_float     = V3D_TEXFMT_RGBA16_FLOAT,
    r16_float        = V3D_TEXFMT_R16_FLOAT,
    r32_float        = V3D_TEXFMT_R32_FLOAT,
    rgba32_float     = V3D_TEXFMT_RGBA32_FLOAT,
    r16_unorm        = V3D_TEXFMT_R16_UNORM,
    bc1_unorm        = V3D_TEXFMT_BC1_UNORM,
    bc2_unorm        = V3D_TEXFMT_BC2_UNORM,
    bc3_unorm        = V3D_TEXFMT_BC3_UNORM,
    bc4_unorm        = V3D_TEXFMT_BC4_UNORM,
    bc5_unorm        = V3D_TEXFMT_BC5_UNORM,
    bc6h_ufloat      = V3D_TEXFMT_BC6H_UFLOAT,
    bc7_unorm        = V3D_TEXFMT_BC7_UNORM,
    astc_4x4_unorm   = V3D_TEXFMT_ASTC_4X4_UNORM,
    astc_6x6_unorm   = V3D_TEXFMT_ASTC_6X6_UNORM,
    astc_8x8_unorm   = V3D_TEXFMT_ASTC_8X8_UNORM,
    astc_10x10_unorm = V3D_TEXFMT_ASTC_10X10_UNORM,
    astc_12x12_unorm = V3D_TEXFMT_ASTC_12X12_UNORM,
    etc2_rgb8_unorm  = V3D_TEXFMT_ETC2_RGB8_UNORM,
    etc2_rgba8_unorm = V3D_TEXFMT_ETC2_RGBA8_UNORM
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
    std::vector<mip> mips;
    texture_format alt_pixel_format = texture_format::unknown;
    std::vector<mip> alt_mips;
};

struct range {
    std::string name;
    std::uint64_t offset = 0, stored_size = 0, uncompressed_size = 0;
    std::uint32_t crc = 0;
    std::uint8_t codec = 0;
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
    std::uint8_t falloff = 0;
    std::int32_t priority = 0;
    double radius_cm = 1000.0, strength_cm_per_second_squared = 980.0;
    dvec3 local_center{};
};

struct model_record {
    guid uuid{{0, 0, 0, 0}};
    std::uint8_t asset_type   = 0;
    std::uint8_t model_type   = 1;
    std::uint8_t dynamic_type = 0;
    std::uint8_t item_type    = 0;
    std::uint8_t vehicle_type = 0;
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

enum class lua_payload_kind : std::uint8_t {
    none     = V3D_LUA_PAYLOAD_NONE,
    bytecode = V3D_LUA_PAYLOAD_BYTECODE
};

namespace lua_script_flags {
    constexpr std::uint8_t none         = V3D_LUA_FLAG_NONE;
    constexpr std::uint8_t stripped     = V3D_LUA_FLAG_STRIPPED;
    constexpr std::uint8_t world_script = V3D_LUA_FLAG_WORLD_SCRIPT;
    constexpr std::uint8_t model_script = V3D_LUA_FLAG_MODEL_SCRIPT;
}

struct lua_script_asset {
    std::string name;
    std::string entry_point;
    lua_payload_kind kind = lua_payload_kind::none;
    std::uint8_t lua_version_major = 5;
    std::uint8_t lua_version_minor = 5;
    std::uint8_t flags = lua_script_flags::none;
    bytes bytecode;

    bool has_bytecode() const noexcept {
        return !bytecode.empty() && kind == lua_payload_kind::bytecode;
    }
    bool empty() const noexcept { return bytecode.empty(); }

    static bool is_lua_bytecode_signature(const std::uint8_t* data, std::size_t size) noexcept {
        return ::v3d_is_lua_bytecode_signature(data, size);
    }
};

struct archive_directory {
    range config_range;
    std::vector<range> config_ranges;
    std::vector<model_record> models;
    std::vector<sound_record> sounds;
    std::vector<range> lua_script_ranges;
};

struct node_transform {
    std::int32_t node_index = -1, parent_index = -1, mesh_index = -1, skin_index = -1;
    std::string name;
    transform local_transform;
};

struct scene_instance {
    std::string mesh_name;
    transform world_transform;
    std::array<std::int32_t, 3> coarse_chunk{{0, 0, 0}}, fine_chunk{{0, 0, 0}};
    bool always_loaded = true;
};

struct water_instance {
    transform world_transform;
    float stream_radius = 1.0f;
};

struct collider {
    std::uint8_t type = 0;
    dvec3 center{}, size{};
};

struct light {
    std::uint8_t type = 0;
    dvec3 location{};
    dvec3 rotation{};
    float color_r = 1.0f, color_g = 1.0f, color_b = 1.0f;
    float intensity = 0, source_radius = 0, soft_source_radius = 0;
    float attenuation_radius = 0, length = 0;
    float inner_cone_angle = 22.0f, outer_cone_angle = 44.0f;
    float source_width = 64.0f, source_height = 64.0f;
    float barn_door_angle = 88.0f, barn_door_length = 20.0f;
    std::uint8_t unit = 0;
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
    std::map<std::string, bytes> custom_nodes;
    bytes lua_script;
};

struct model_definition {
    std::map<std::string, std::string> bones;
    std::string json;
};

struct texture_format_desc {
    std::uint32_t block_w = 0;
    std::uint32_t block_h = 0;
    std::uint32_t block_bytes = 0;
    bool sw_rgba8_decodable = false;
};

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

/* ---- Internal C <-> C++ marshaling helpers ---- */
namespace c_bridge {

inline v3d_str borrow_str(const std::string& s) noexcept {
    v3d_str r;
    r.data = s.empty() ? nullptr : const_cast<char*>(s.data());
    r.size = s.size();
    return r;
}

inline std::string copy_str(const v3d_str& s) {
    return (s.data && s.size) ? std::string(s.data, s.size) : std::string();
}

inline v3d_bytes borrow_bytes(const bytes& b) noexcept {
    v3d_bytes r;
    r.data = b.empty() ? nullptr : const_cast<uint8_t*>(b.data());
    r.size = b.size();
    r.capacity = b.size();
    return r;
}

inline bytes take_bytes(v3d_bytes& b) {
    bytes out;
    if (b.data && b.size) {
        out.assign(b.data, b.data + b.size);
    }
    ::v3d_free_bytes(&b);
    return out;
}

inline v3d_guid to_c(const guid& g) noexcept {
    v3d_guid r;
    r.v[0] = g[0]; r.v[1] = g[1]; r.v[2] = g[2]; r.v[3] = g[3];
    return r;
}

inline guid from_c(const v3d_guid& g) noexcept {
    return guid{{g.v[0], g.v[1], g.v[2], g.v[3]}};
}

inline v3d_dvec3 to_c(const dvec3& v) noexcept { return {v.x, v.y, v.z}; }
inline dvec3 from_c(const v3d_dvec3& v) noexcept { return {v.x, v.y, v.z}; }

inline v3d_transform to_c(const transform& t) noexcept {
    v3d_transform r;
    r.rotation = {t.rotation.x, t.rotation.y, t.rotation.z, t.rotation.w};
    r.translation = {t.translation.x, t.translation.y, t.translation.z};
    r.scale = {t.scale.x, t.scale.y, t.scale.z};
    return r;
}

inline transform from_c(const v3d_transform& t) noexcept {
    transform r;
    r.rotation = {t.rotation.x, t.rotation.y, t.rotation.z, t.rotation.w};
    r.translation = {t.translation.x, t.translation.y, t.translation.z};
    r.scale = {t.scale.x, t.scale.y, t.scale.z};
    return r;
}

inline v3d_range to_c_range(const range& r) noexcept {
    v3d_range c;
    c.name = borrow_str(r.name);
    c.offset = r.offset;
    c.stored_size = r.stored_size;
    c.uncompressed_size = r.uncompressed_size;
    c.crc = r.crc;
    c.codec = r.codec;
    return c;
}

inline range from_c_range(const v3d_range& c) {
    range r;
    r.name = copy_str(c.name);
    r.offset = c.offset;
    r.stored_size = c.stored_size;
    r.uncompressed_size = c.uncompressed_size;
    r.crc = c.crc;
    r.codec = c.codec;
    return r;
}

inline v3d_archive_header to_c_header(const archive_header& h) noexcept {
    v3d_archive_header c;
    c.directory_offset = h.directory_offset;
    c.directory_size = h.directory_size;
    c.revision = h.revision;
    c.directory_crc = h.directory_crc;
    c.model_count = h.model_count;
    c.sound_count = h.sound_count;
    c.build_id = to_c(h.build_id);
    c.flags = h.flags;
    return c;
}

inline archive_header from_c_header(const v3d_archive_header& c) noexcept {
    archive_header h;
    h.directory_offset = c.directory_offset;
    h.directory_size = c.directory_size;
    h.revision = c.revision;
    h.directory_crc = c.directory_crc;
    h.model_count = c.model_count;
    h.sound_count = c.sound_count;
    h.build_id = from_c(c.build_id);
    h.flags = c.flags;
    return h;
}

inline v3d_model_summary to_c_summary(const model_summary& s) noexcept {
    v3d_model_summary c;
    c.source_node_count = s.source_node_count;
    c.source_mesh_count = s.source_mesh_count;
    c.source_material_count = s.source_material_count;
    c.source_texture_count = s.source_texture_count;
    c.center = to_c(s.center);
    c.size = to_c(s.size);
    return c;
}

inline model_summary from_c_summary(const v3d_model_summary& c) noexcept {
    model_summary s;
    s.source_node_count = c.source_node_count;
    s.source_mesh_count = c.source_mesh_count;
    s.source_material_count = c.source_material_count;
    s.source_texture_count = c.source_texture_count;
    s.center = from_c(c.center);
    s.size = from_c(c.size);
    return s;
}

inline v3d_model_record to_c_model_record(const model_record& m) noexcept {
    v3d_model_record c;
    c.uuid = to_c(m.uuid);
    c.asset_type = m.asset_type;
    c.model_type = m.model_type;
    c.dynamic_type = m.dynamic_type;
    c.item_type = m.item_type;
    c.vehicle_type = m.vehicle_type;
    c.name = borrow_str(m.name);
    c.display_name = borrow_str(m.display_name);
    c.gravity.enabled = m.gravity.enabled;
    c.gravity.falloff = m.gravity.falloff;
    c.gravity.priority = m.gravity.priority;
    c.gravity.radius_cm = m.gravity.radius_cm;
    c.gravity.strength_cm_per_second_squared = m.gravity.strength_cm_per_second_squared;
    c.gravity.local_center = to_c(m.gravity.local_center);
    c.summary = to_c_summary(m.summary);
    c.definition_range = to_c_range(m.definition_range);
    c.metadata_range = to_c_range(m.metadata_range);
    c.manifest_range = to_c_range(m.manifest_range);
    return c;
}

inline model_record from_c_model_record(const v3d_model_record& c) {
    model_record m;
    m.uuid = from_c(c.uuid);
    m.asset_type = c.asset_type;
    m.model_type = c.model_type;
    m.dynamic_type = c.dynamic_type;
    m.item_type = c.item_type;
    m.vehicle_type = c.vehicle_type;
    m.name = copy_str(c.name);
    m.display_name = copy_str(c.display_name);
    m.gravity.enabled = c.gravity.enabled;
    m.gravity.falloff = c.gravity.falloff;
    m.gravity.priority = c.gravity.priority;
    m.gravity.radius_cm = c.gravity.radius_cm;
    m.gravity.strength_cm_per_second_squared = c.gravity.strength_cm_per_second_squared;
    m.gravity.local_center = from_c(c.gravity.local_center);
    m.summary = from_c_summary(c.summary);
    m.definition_range = from_c_range(c.definition_range);
    m.metadata_range = from_c_range(c.metadata_range);
    m.manifest_range = from_c_range(c.manifest_range);
    return m;
}

inline v3d_sound_record to_c_sound_record(const sound_record& s) noexcept {
    v3d_sound_record c;
    c.uuid = to_c(s.uuid);
    c.name = borrow_str(s.name);
    c.display_name = borrow_str(s.display_name);
    c.definition_range = to_c_range(s.definition_range);
    c.wave_range = to_c_range(s.wave_range);
    return c;
}

inline sound_record from_c_sound_record(const v3d_sound_record& c) {
    sound_record s;
    s.uuid = from_c(c.uuid);
    s.name = copy_str(c.name);
    s.display_name = copy_str(c.display_name);
    s.definition_range = from_c_range(c.definition_range);
    s.wave_range = from_c_range(c.wave_range);
    return s;
}

struct directory_view {
    std::vector<v3d_range> config_ranges;
    std::vector<v3d_model_record> models;
    std::vector<v3d_sound_record> sounds;
    std::vector<v3d_range> lua_ranges;
    v3d_archive_directory c{};

    explicit directory_view(const archive_directory& d) {
        c.config_range = to_c_range(d.config_range);
        config_ranges.reserve(d.config_ranges.size());
        for (const auto& r : d.config_ranges) config_ranges.push_back(to_c_range(r));
        models.reserve(d.models.size());
        for (const auto& m : d.models) models.push_back(to_c_model_record(m));
        sounds.reserve(d.sounds.size());
        for (const auto& s : d.sounds) sounds.push_back(to_c_sound_record(s));
        lua_ranges.reserve(d.lua_script_ranges.size());
        for (const auto& r : d.lua_script_ranges) lua_ranges.push_back(to_c_range(r));
        c.config_ranges = config_ranges.empty() ? nullptr : config_ranges.data();
        c.config_range_count = config_ranges.size();
        c.models = models.empty() ? nullptr : models.data();
        c.model_count = models.size();
        c.sounds = sounds.empty() ? nullptr : sounds.data();
        c.sound_count = sounds.size();
        c.lua_script_ranges = lua_ranges.empty() ? nullptr : lua_ranges.data();
        c.lua_script_range_count = lua_ranges.size();
    }
};

inline archive_directory from_c_directory(const v3d_archive_directory& c) {
    archive_directory d;
    d.config_range = from_c_range(c.config_range);
    d.config_ranges.reserve(c.config_range_count);
    for (size_t i = 0; i < c.config_range_count; ++i) d.config_ranges.push_back(from_c_range(c.config_ranges[i]));
    d.models.reserve(c.model_count);
    for (size_t i = 0; i < c.model_count; ++i) d.models.push_back(from_c_model_record(c.models[i]));
    d.sounds.reserve(c.sound_count);
    for (size_t i = 0; i < c.sound_count; ++i) d.sounds.push_back(from_c_sound_record(c.sounds[i]));
    d.lua_script_ranges.reserve(c.lua_script_range_count);
    for (size_t i = 0; i < c.lua_script_range_count; ++i) d.lua_script_ranges.push_back(from_c_range(c.lua_script_ranges[i]));
    return d;
}

struct mesh_view {
    struct prim_storage {
        std::vector<v3d_uv_set> uvs;
        std::vector<v3d_joint_set> joints;
        std::vector<v3d_weight_set> weights;
        std::vector<v3d_morph_target> morphs;
        std::vector<v3d_i32_str_entry> bones;
        std::vector<v3d_weight_map_entry> wmaps;
    };
    std::vector<prim_storage> pstore;
    std::vector<v3d_primitive> prims;
    std::vector<v3d_transform> xforms;
    v3d_mesh c{};

    explicit mesh_view(const mesh& m) {
        c.mesh_index = m.mesh_index;
        c.name = borrow_str(m.name);
        c.has_normals = m.has_normals;
        c.has_tangents = m.has_tangents;
        c.has_uv = m.has_uv;
        c.has_vertex_colors = m.has_vertex_colors;
        xforms.reserve(m.additional_transforms.size());
        for (const auto& t : m.additional_transforms) xforms.push_back(to_c(t));
        c.additional_transforms = xforms.empty() ? nullptr : xforms.data();
        c.additional_transform_count = xforms.size();

        pstore.resize(m.primitives.size());
        prims.resize(m.primitives.size());
        for (size_t i = 0; i < m.primitives.size(); ++i) {
            const auto& p = m.primitives[i];
            auto& st = pstore[i];
            auto& cp = prims[i];
            cp.positions = p.positions.empty() ? nullptr : reinterpret_cast<v3d_vec3*>(const_cast<vec3*>(p.positions.data()));
            cp.position_count = p.positions.size();
            cp.normals = p.normals.empty() ? nullptr : reinterpret_cast<v3d_vec3*>(const_cast<vec3*>(p.normals.data()));
            cp.normal_count = p.normals.size();
            cp.tangents = p.tangents.empty() ? nullptr : reinterpret_cast<v3d_vec4*>(const_cast<vec4*>(p.tangents.data()));
            cp.tangent_count = p.tangents.size();

            st.uvs.reserve(p.uvs.size());
            for (const auto& u : p.uvs) {
                st.uvs.push_back({u.empty() ? nullptr : reinterpret_cast<v3d_vec2*>(const_cast<vec2*>(u.data())), u.size()});
            }
            cp.uvs = st.uvs.empty() ? nullptr : st.uvs.data();
            cp.uv_set_count = st.uvs.size();

            cp.indices = p.indices.empty() ? nullptr : const_cast<uint32_t*>(p.indices.data());
            cp.index_count = p.indices.size();

            st.joints.reserve(p.joints.size());
            for (const auto& j : p.joints) {
                st.joints.push_back({j.empty() ? nullptr : reinterpret_cast<v3d_joint4*>(const_cast<joint4*>(j.data())), j.size()});
            }
            cp.joints = st.joints.empty() ? nullptr : st.joints.data();
            cp.joint_set_count = st.joints.size();

            st.weights.reserve(p.weights.size());
            for (const auto& w : p.weights) {
                st.weights.push_back({w.empty() ? nullptr : reinterpret_cast<v3d_vec4*>(const_cast<vec4*>(w.data())), w.size()});
            }
            cp.weights = st.weights.empty() ? nullptr : st.weights.data();
            cp.weight_set_count = st.weights.size();

            cp.colors = p.colors.empty() ? nullptr : reinterpret_cast<v3d_vec4*>(const_cast<vec4*>(p.colors.data()));
            cp.color_count = p.colors.size();

            st.morphs.reserve(p.morph_targets.size());
            for (const auto& mt : p.morph_targets) {
                v3d_morph_target cmt;
                cmt.name = borrow_str(mt.name);
                cmt.positions = mt.positions.empty() ? nullptr : reinterpret_cast<v3d_vec3*>(const_cast<vec3*>(mt.positions.data()));
                cmt.position_count = mt.positions.size();
                cmt.normals = mt.normals.empty() ? nullptr : reinterpret_cast<v3d_vec3*>(const_cast<vec3*>(mt.normals.data()));
                cmt.normal_count = mt.normals.size();
                st.morphs.push_back(cmt);
            }
            cp.morph_targets = st.morphs.empty() ? nullptr : st.morphs.data();
            cp.morph_target_count = st.morphs.size();

            st.bones.reserve(p.bone_map.size());
            for (const auto& kv : p.bone_map) st.bones.push_back({kv.first, borrow_str(kv.second)});
            cp.bone_map = st.bones.empty() ? nullptr : st.bones.data();
            cp.bone_map_count = st.bones.size();

            st.wmaps.reserve(p.weight_maps.size());
            for (const auto& kv : p.weight_maps) {
                st.wmaps.push_back({borrow_str(kv.first), kv.second.empty() ? nullptr : const_cast<float*>(kv.second.data()), kv.second.size()});
            }
            cp.weight_maps = st.wmaps.empty() ? nullptr : st.wmaps.data();
            cp.weight_map_count = st.wmaps.size();

            cp.material_name = borrow_str(p.material_name);
            cp.material_id = p.material_id;
            cp.mode = p.mode;
            cp.has_material = p.has_material;
            cp.high_precision_uvs = p.high_precision_uvs;
            cp.high_precision_weights = p.high_precision_weights;
            cp.disable_shadows = p.disable_shadows;
            cp.has_indices = p.has_indices;
        }
        c.primitives = prims.empty() ? nullptr : prims.data();
        c.primitive_count = prims.size();
    }
};

inline mesh from_c_mesh(const v3d_mesh& c) {
    mesh m;
    m.mesh_index = c.mesh_index;
    m.name = copy_str(c.name);
    m.has_normals = c.has_normals;
    m.has_tangents = c.has_tangents;
    m.has_uv = c.has_uv;
    m.has_vertex_colors = c.has_vertex_colors;
    m.additional_transforms.reserve(c.additional_transform_count);
    for (size_t i = 0; i < c.additional_transform_count; ++i) {
        m.additional_transforms.push_back(from_c(c.additional_transforms[i]));
    }
    m.primitives.resize(c.primitive_count);
    for (size_t i = 0; i < c.primitive_count; ++i) {
        const auto& cp = c.primitives[i];
        auto& p = m.primitives[i];
        if (cp.position_count) {
            p.positions.resize(cp.position_count);
            std::memcpy(static_cast<void*>(p.positions.data()), cp.positions, cp.position_count * sizeof(vec3));
        }
        if (cp.normal_count) {
            p.normals.resize(cp.normal_count);
            std::memcpy(static_cast<void*>(p.normals.data()), cp.normals, cp.normal_count * sizeof(vec3));
        }
        if (cp.tangent_count) {
            p.tangents.resize(cp.tangent_count);
            std::memcpy(static_cast<void*>(p.tangents.data()), cp.tangents, cp.tangent_count * sizeof(vec4));
        }
        p.uvs.resize(cp.uv_set_count);
        for (size_t u = 0; u < cp.uv_set_count; ++u) {
            if (cp.uvs[u].count) {
                p.uvs[u].resize(cp.uvs[u].count);
                std::memcpy(static_cast<void*>(p.uvs[u].data()), cp.uvs[u].data, cp.uvs[u].count * sizeof(vec2));
            }
        }
        if (cp.index_count) {
            p.indices.assign(cp.indices, cp.indices + cp.index_count);
        }
        p.joints.resize(cp.joint_set_count);
        for (size_t j = 0; j < cp.joint_set_count; ++j) {
            if (cp.joints[j].count) {
                p.joints[j].resize(cp.joints[j].count);
                std::memcpy(static_cast<void*>(p.joints[j].data()), cp.joints[j].data, cp.joints[j].count * sizeof(joint4));
            }
        }
        p.weights.resize(cp.weight_set_count);
        for (size_t w = 0; w < cp.weight_set_count; ++w) {
            if (cp.weights[w].count) {
                p.weights[w].resize(cp.weights[w].count);
                std::memcpy(static_cast<void*>(p.weights[w].data()), cp.weights[w].data, cp.weights[w].count * sizeof(vec4));
            }
        }
        if (cp.color_count) {
            p.colors.resize(cp.color_count);
            std::memcpy(static_cast<void*>(p.colors.data()), cp.colors, cp.color_count * sizeof(vec4));
        }
        p.morph_targets.resize(cp.morph_target_count);
        for (size_t mt = 0; mt < cp.morph_target_count; ++mt) {
            p.morph_targets[mt].name = copy_str(cp.morph_targets[mt].name);
            if (cp.morph_targets[mt].position_count) {
                p.morph_targets[mt].positions.resize(cp.morph_targets[mt].position_count);
                std::memcpy(static_cast<void*>(p.morph_targets[mt].positions.data()), cp.morph_targets[mt].positions,
                            cp.morph_targets[mt].position_count * sizeof(vec3));
            }
            if (cp.morph_targets[mt].normal_count) {
                p.morph_targets[mt].normals.resize(cp.morph_targets[mt].normal_count);
                std::memcpy(static_cast<void*>(p.morph_targets[mt].normals.data()), cp.morph_targets[mt].normals,
                            cp.morph_targets[mt].normal_count * sizeof(vec3));
            }
        }
        for (size_t b = 0; b < cp.bone_map_count; ++b) {
            p.bone_map.emplace(cp.bone_map[b].key, copy_str(cp.bone_map[b].value));
        }
        for (size_t w = 0; w < cp.weight_map_count; ++w) {
            std::vector<float> vals;
            if (cp.weight_maps[w].value_count) {
                vals.assign(cp.weight_maps[w].values, cp.weight_maps[w].values + cp.weight_maps[w].value_count);
            }
            p.weight_maps.emplace(copy_str(cp.weight_maps[w].key), std::move(vals));
        }
        p.material_name = copy_str(cp.material_name);
        p.material_id = cp.material_id;
        p.mode = cp.mode;
        p.has_material = cp.has_material;
        p.high_precision_uvs = cp.high_precision_uvs;
        p.high_precision_weights = cp.high_precision_weights;
        p.disable_shadows = cp.disable_shadows;
        p.has_indices = cp.has_indices;
    }
    return m;
}

struct skin_view {
    std::vector<v3d_bone> bones;
    std::vector<v3d_i32_str_entry> jmap;
    v3d_skin c{};

    explicit skin_view(const skin& s) {
        c.skin_index = s.skin_index;
        bones.reserve(s.bones.size());
        for (const auto& b : s.bones) {
            bones.push_back({borrow_str(b.name), b.parent_index, to_c(b.local_transform)});
        }
        jmap.reserve(s.joint_bone_map.size());
        for (const auto& kv : s.joint_bone_map) jmap.push_back({kv.first, borrow_str(kv.second)});
        c.bones = bones.empty() ? nullptr : bones.data();
        c.bone_count = bones.size();
        c.joint_bone_map = jmap.empty() ? nullptr : jmap.data();
        c.joint_bone_map_count = jmap.size();
    }
};

inline skin from_c_skin(const v3d_skin& c) {
    skin s;
    s.skin_index = c.skin_index;
    s.bones.reserve(c.bone_count);
    for (size_t i = 0; i < c.bone_count; ++i) {
        bone b;
        b.name = copy_str(c.bones[i].name);
        b.parent_index = c.bones[i].parent_index;
        b.local_transform = from_c(c.bones[i].local_transform);
        s.bones.push_back(std::move(b));
    }
    for (size_t i = 0; i < c.joint_bone_map_count; ++i) {
        s.joint_bone_map.emplace(c.joint_bone_map[i].key, copy_str(c.joint_bone_map[i].value));
    }
    return s;
}

struct material_view {
    std::vector<v3d_scalar_parameter> scalars;
    std::vector<v3d_vector_parameter> vectors;
    std::vector<v3d_texture_parameter> textures;
    v3d_material c{};

    explicit material_view(const material& m) {
        c.material_id = m.material_id;
        c.name = borrow_str(m.name);
        c.base_material_path = borrow_str(m.base_material_path);
        c.material_type = m.material_type;
        c.unlit = m.unlit;
        scalars.reserve(m.scalars.size());
        for (const auto& p : m.scalars) scalars.push_back({borrow_str(p.name), p.value});
        vectors.reserve(m.vectors.size());
        for (const auto& p : m.vectors) vectors.push_back({borrow_str(p.name), {p.value.x, p.value.y, p.value.z, p.value.w}});
        textures.reserve(m.textures.size());
        for (const auto& p : m.textures) textures.push_back({borrow_str(p.name), p.texture_id});
        c.scalars = scalars.empty() ? nullptr : scalars.data();
        c.scalar_count = scalars.size();
        c.vectors = vectors.empty() ? nullptr : vectors.data();
        c.vector_count = vectors.size();
        c.textures = textures.empty() ? nullptr : textures.data();
        c.texture_count = textures.size();
    }
};

inline material from_c_material(const v3d_material& c) {
    material m;
    m.material_id = c.material_id;
    m.name = copy_str(c.name);
    m.base_material_path = copy_str(c.base_material_path);
    m.material_type = c.material_type;
    m.unlit = c.unlit;
    m.scalars.reserve(c.scalar_count);
    for (size_t i = 0; i < c.scalar_count; ++i) {
        m.scalars.push_back({copy_str(c.scalars[i].name), c.scalars[i].value});
    }
    m.vectors.reserve(c.vector_count);
    for (size_t i = 0; i < c.vector_count; ++i) {
        const auto& v = c.vectors[i].value;
        m.vectors.push_back({copy_str(c.vectors[i].name), {v.x, v.y, v.z, v.w}});
    }
    m.textures.reserve(c.texture_count);
    for (size_t i = 0; i < c.texture_count; ++i) {
        m.textures.push_back({copy_str(c.textures[i].name), c.textures[i].texture_id});
    }
    return m;
}

struct texture_view {
    std::vector<v3d_mip> mips;
    std::vector<v3d_mip> alt_mips;
    v3d_texture c{};

    explicit texture_view(const texture& t) {
        c.texture_id = t.texture_id;
        c.name = borrow_str(t.name);
        c.width = t.width;
        c.height = t.height;
        c.layers = t.layers;
        c.pixel_format = static_cast<v3d_texture_format>(t.pixel_format);
        c.address_x = t.address_x;
        c.address_y = t.address_y;
        c.filter = t.filter;
        c.lod_group = t.lod_group;
        c.srgb = t.srgb;
        c.is_array = t.is_array;
        mips.reserve(t.mips.size());
        for (const auto& m : t.mips) mips.push_back({m.width, m.height, m.layers, borrow_bytes(m.bytes)});
        c.mips = mips.empty() ? nullptr : mips.data();
        c.mip_count = mips.size();
        c.alt_pixel_format = static_cast<v3d_texture_format>(t.alt_pixel_format);
        alt_mips.reserve(t.alt_mips.size());
        for (const auto& m : t.alt_mips) alt_mips.push_back({m.width, m.height, m.layers, borrow_bytes(m.bytes)});
        c.alt_mips = alt_mips.empty() ? nullptr : alt_mips.data();
        c.alt_mip_count = alt_mips.size();
    }
};

inline texture from_c_texture(const v3d_texture& c) {
    texture t;
    t.texture_id = c.texture_id;
    t.name = copy_str(c.name);
    t.width = c.width;
    t.height = c.height;
    t.layers = c.layers;
    t.pixel_format = static_cast<texture_format>(c.pixel_format);
    t.address_x = c.address_x;
    t.address_y = c.address_y;
    t.filter = c.filter;
    t.lod_group = c.lod_group;
    t.srgb = c.srgb;
    t.is_array = c.is_array;
    t.mips.resize(c.mip_count);
    for (size_t i = 0; i < c.mip_count; ++i) {
        t.mips[i].width = c.mips[i].width;
        t.mips[i].height = c.mips[i].height;
        t.mips[i].layers = c.mips[i].layers;
        if (c.mips[i].bytes.data && c.mips[i].bytes.size) {
            t.mips[i].bytes.assign(c.mips[i].bytes.data, c.mips[i].bytes.data + c.mips[i].bytes.size);
        }
    }
    t.alt_pixel_format = static_cast<texture_format>(c.alt_pixel_format);
    t.alt_mips.resize(c.alt_mip_count);
    for (size_t i = 0; i < c.alt_mip_count; ++i) {
        t.alt_mips[i].width = c.alt_mips[i].width;
        t.alt_mips[i].height = c.alt_mips[i].height;
        t.alt_mips[i].layers = c.alt_mips[i].layers;
        if (c.alt_mips[i].bytes.data && c.alt_mips[i].bytes.size) {
            t.alt_mips[i].bytes.assign(c.alt_mips[i].bytes.data, c.alt_mips[i].bytes.data + c.alt_mips[i].bytes.size);
        }
    }
    return t;
}

struct animation_view {
    std::vector<v3d_animation_track> tracks;
    std::vector<v3d_animation_curve> curves;
    v3d_animation c{};

    explicit animation_view(const animation& a) {
        c.animation_id = a.animation_id;
        c.skin_index = a.skin_index;
        c.name = borrow_str(a.name);
        c.duration = a.duration;
        c.frames_per_second = a.frames_per_second;
        c.frame_count = a.frame_count;
        tracks.reserve(a.tracks.size());
        for (const auto& tr : a.tracks) {
            v3d_animation_track ct;
            ct.bone_name = borrow_str(tr.bone_name);
            ct.positions = tr.positions.empty() ? nullptr : reinterpret_cast<v3d_vec3*>(const_cast<vec3*>(tr.positions.data()));
            ct.position_count = tr.positions.size();
            ct.rotations = tr.rotations.empty() ? nullptr : reinterpret_cast<v3d_vec4*>(const_cast<vec4*>(tr.rotations.data()));
            ct.rotation_count = tr.rotations.size();
            ct.scales = tr.scales.empty() ? nullptr : reinterpret_cast<v3d_vec3*>(const_cast<vec3*>(tr.scales.data()));
            ct.scale_count = tr.scales.size();
            tracks.push_back(ct);
        }
        curves.reserve(a.morph_curves.size());
        for (const auto& mc : a.morph_curves) {
            curves.push_back({borrow_str(mc.name),
                              mc.keys.empty() ? nullptr : reinterpret_cast<v3d_vec2*>(const_cast<vec2*>(mc.keys.data())),
                              mc.keys.size()});
        }
        c.tracks = tracks.empty() ? nullptr : tracks.data();
        c.track_count = tracks.size();
        c.morph_curves = curves.empty() ? nullptr : curves.data();
        c.morph_curve_count = curves.size();
    }
};

inline animation from_c_animation(const v3d_animation& c) {
    animation a;
    a.animation_id = c.animation_id;
    a.skin_index = c.skin_index;
    a.name = copy_str(c.name);
    a.duration = c.duration;
    a.frames_per_second = c.frames_per_second;
    a.frame_count = c.frame_count;
    a.tracks.resize(c.track_count);
    for (size_t i = 0; i < c.track_count; ++i) {
        a.tracks[i].bone_name = copy_str(c.tracks[i].bone_name);
        if (c.tracks[i].position_count) {
            a.tracks[i].positions.resize(c.tracks[i].position_count);
            std::memcpy(static_cast<void*>(a.tracks[i].positions.data()), c.tracks[i].positions, c.tracks[i].position_count * sizeof(vec3));
        }
        if (c.tracks[i].rotation_count) {
            a.tracks[i].rotations.resize(c.tracks[i].rotation_count);
            std::memcpy(static_cast<void*>(a.tracks[i].rotations.data()), c.tracks[i].rotations, c.tracks[i].rotation_count * sizeof(vec4));
        }
        if (c.tracks[i].scale_count) {
            a.tracks[i].scales.resize(c.tracks[i].scale_count);
            std::memcpy(static_cast<void*>(a.tracks[i].scales.data()), c.tracks[i].scales, c.tracks[i].scale_count * sizeof(vec3));
        }
    }
    a.morph_curves.resize(c.morph_curve_count);
    for (size_t i = 0; i < c.morph_curve_count; ++i) {
        a.morph_curves[i].name = copy_str(c.morph_curves[i].name);
        if (c.morph_curves[i].key_count) {
            a.morph_curves[i].keys.resize(c.morph_curves[i].key_count);
            std::memcpy(static_cast<void*>(a.morph_curves[i].keys.data()), c.morph_curves[i].keys, c.morph_curves[i].key_count * sizeof(vec2));
        }
    }
    return a;
}

struct manifest_view {
    std::vector<v3d_i32_range_entry> meshes, skins, mats, texs, anims;
    std::vector<v3d_i32_str_entry> names;
    v3d_manifest c{};

    explicit manifest_view(const manifest& m) {
        meshes.reserve(m.mesh_ranges.size());
        for (const auto& kv : m.mesh_ranges) meshes.push_back({kv.first, to_c_range(kv.second)});
        skins.reserve(m.skin_ranges.size());
        for (const auto& kv : m.skin_ranges) skins.push_back({kv.first, to_c_range(kv.second)});
        mats.reserve(m.material_ranges.size());
        for (const auto& kv : m.material_ranges) mats.push_back({kv.first, to_c_range(kv.second)});
        texs.reserve(m.texture_ranges.size());
        for (const auto& kv : m.texture_ranges) texs.push_back({kv.first, to_c_range(kv.second)});
        anims.reserve(m.animation_ranges.size());
        for (const auto& kv : m.animation_ranges) anims.push_back({kv.first, to_c_range(kv.second)});
        names.reserve(m.mesh_names.size());
        for (const auto& kv : m.mesh_names) names.push_back({kv.first, borrow_str(kv.second)});
        c.mesh_ranges = meshes.empty() ? nullptr : meshes.data(); c.mesh_range_count = meshes.size();
        c.skin_ranges = skins.empty() ? nullptr : skins.data(); c.skin_range_count = skins.size();
        c.material_ranges = mats.empty() ? nullptr : mats.data(); c.material_range_count = mats.size();
        c.texture_ranges = texs.empty() ? nullptr : texs.data(); c.texture_range_count = texs.size();
        c.animation_ranges = anims.empty() ? nullptr : anims.data(); c.animation_range_count = anims.size();
        c.mesh_names = names.empty() ? nullptr : names.data(); c.mesh_name_count = names.size();
    }
};

inline manifest from_c_manifest(const v3d_manifest& c) {
    manifest m;
    for (size_t i = 0; i < c.mesh_range_count; ++i) m.mesh_ranges.emplace(c.mesh_ranges[i].key, from_c_range(c.mesh_ranges[i].value));
    for (size_t i = 0; i < c.skin_range_count; ++i) m.skin_ranges.emplace(c.skin_ranges[i].key, from_c_range(c.skin_ranges[i].value));
    for (size_t i = 0; i < c.material_range_count; ++i) m.material_ranges.emplace(c.material_ranges[i].key, from_c_range(c.material_ranges[i].value));
    for (size_t i = 0; i < c.texture_range_count; ++i) m.texture_ranges.emplace(c.texture_ranges[i].key, from_c_range(c.texture_ranges[i].value));
    for (size_t i = 0; i < c.animation_range_count; ++i) m.animation_ranges.emplace(c.animation_ranges[i].key, from_c_range(c.animation_ranges[i].value));
    for (size_t i = 0; i < c.mesh_name_count; ++i) m.mesh_names.emplace(c.mesh_names[i].key, copy_str(c.mesh_names[i].value));
    return m;
}

struct settings_storage {
    std::vector<v3d_collider> colliders;
    std::vector<v3d_light> lights;

    v3d_mesh_settings build(const mesh_settings& s) {
        colliders.reserve(s.colliders.size());
        for (const auto& col : s.colliders) {
            colliders.push_back({col.type, to_c(col.center), to_c(col.size)});
        }
        lights.reserve(s.lights.size());
        for (const auto& l : s.lights) {
            v3d_light cl;
            cl.type = l.type; cl.location = to_c(l.location); cl.rotation = to_c(l.rotation);
            cl.color_r = l.color_r; cl.color_g = l.color_g; cl.color_b = l.color_b;
            cl.intensity = l.intensity; cl.source_radius = l.source_radius;
            cl.soft_source_radius = l.soft_source_radius; cl.attenuation_radius = l.attenuation_radius;
            cl.length = l.length; cl.inner_cone_angle = l.inner_cone_angle; cl.outer_cone_angle = l.outer_cone_angle;
            cl.source_width = l.source_width; cl.source_height = l.source_height;
            cl.barn_door_angle = l.barn_door_angle; cl.barn_door_length = l.barn_door_length;
            cl.unit = l.unit;
            lights.push_back(cl);
        }
        v3d_mesh_settings cs;
        cs.complex_collision = s.complex_collision;
        cs.simple_collision = s.simple_collision;
        cs.is_entity = s.is_entity;
        cs.colliders = colliders.empty() ? nullptr : colliders.data();
        cs.collider_count = colliders.size();
        cs.lights = lights.empty() ? nullptr : lights.data();
        cs.light_count = lights.size();
        return cs;
    }
};

inline mesh_settings from_c_settings(const v3d_mesh_settings& cs) {
    mesh_settings s;
    s.complex_collision = cs.complex_collision;
    s.simple_collision = cs.simple_collision;
    s.is_entity = cs.is_entity;
    s.colliders.reserve(cs.collider_count);
    for (size_t i = 0; i < cs.collider_count; ++i) {
        s.colliders.push_back({cs.colliders[i].type, from_c(cs.colliders[i].center), from_c(cs.colliders[i].size)});
    }
    s.lights.reserve(cs.light_count);
    for (size_t i = 0; i < cs.light_count; ++i) {
        const auto& cl = cs.lights[i];
        light l;
        l.type = cl.type; l.location = from_c(cl.location); l.rotation = from_c(cl.rotation);
        l.color_r = cl.color_r; l.color_g = cl.color_g; l.color_b = cl.color_b;
        l.intensity = cl.intensity; l.source_radius = cl.source_radius;
        l.soft_source_radius = cl.soft_source_radius; l.attenuation_radius = cl.attenuation_radius;
        l.length = cl.length; l.inner_cone_angle = cl.inner_cone_angle; l.outer_cone_angle = cl.outer_cone_angle;
        l.source_width = cl.source_width; l.source_height = cl.source_height;
        l.barn_door_angle = cl.barn_door_angle; l.barn_door_length = cl.barn_door_length;
        l.unit = cl.unit;
        s.lights.push_back(l);
    }
    return s;
}

struct metadata_view {
    std::vector<v3d_node_transform> nodes;
    std::vector<v3d_str_instance_entry> instances;
    std::vector<v3d_str_water_entry> waters;
    std::vector<settings_storage> mesh_settings_store;
    std::vector<v3d_str_scene_mesh_entry> meshes;
    std::vector<settings_storage> named_settings_store;
    std::vector<v3d_str_settings_entry> settings;
    std::vector<v3d_str_bytes_entry> custom_nodes;
    v3d_model_metadata c{};

    explicit metadata_view(const model_metadata& m) {
        c.summary = to_c_summary(m.summary);
        nodes.reserve(m.nodes.size());
        for (const auto& n : m.nodes) {
            nodes.push_back({n.node_index, n.parent_index, n.mesh_index, n.skin_index, borrow_str(n.name), to_c(n.local_transform)});
        }
        instances.reserve(m.instances.size());
        for (const auto& kv : m.instances) {
            v3d_scene_instance ci;
            ci.mesh_name = borrow_str(kv.second.mesh_name);
            ci.world_transform = to_c(kv.second.world_transform);
            for (int k = 0; k < 3; ++k) { ci.coarse_chunk[k] = kv.second.coarse_chunk[k]; ci.fine_chunk[k] = kv.second.fine_chunk[k]; }
            ci.always_loaded = kv.second.always_loaded;
            instances.push_back({borrow_str(kv.first), ci});
        }
        waters.reserve(m.waters.size());
        for (const auto& kv : m.waters) {
            waters.push_back({borrow_str(kv.first), {to_c(kv.second.world_transform), kv.second.stream_radius}});
        }
        mesh_settings_store.resize(m.meshes.size());
        meshes.reserve(m.meshes.size());
        size_t idx = 0;
        for (const auto& kv : m.meshes) {
            v3d_scene_mesh cm;
            for (int k = 0; k < 4; ++k) cm.lods[k] = kv.second.lods[k];
            cm.extent = to_c(kv.second.extent);
            cm.size = to_c(kv.second.size);
            cm.settings = mesh_settings_store[idx++].build(kv.second.settings);
            meshes.push_back({borrow_str(kv.first), cm});
        }
        named_settings_store.resize(m.settings.size());
        settings.reserve(m.settings.size());
        idx = 0;
        for (const auto& kv : m.settings) {
            settings.push_back({borrow_str(kv.first), named_settings_store[idx++].build(kv.second)});
        }
        custom_nodes.reserve(m.custom_nodes.size());
        for (const auto& kv : m.custom_nodes) {
            custom_nodes.push_back({borrow_str(kv.first), borrow_bytes(kv.second)});
        }
        c.nodes = nodes.empty() ? nullptr : nodes.data(); c.node_count = nodes.size();
        c.instances = instances.empty() ? nullptr : instances.data(); c.instance_count = instances.size();
        c.waters = waters.empty() ? nullptr : waters.data(); c.water_count = waters.size();
        c.meshes = meshes.empty() ? nullptr : meshes.data(); c.mesh_count = meshes.size();
        c.settings = settings.empty() ? nullptr : settings.data(); c.setting_count = settings.size();
        c.custom_nodes = custom_nodes.empty() ? nullptr : custom_nodes.data(); c.custom_node_count = custom_nodes.size();
        c.lua_script = borrow_bytes(m.lua_script);
    }
};

inline model_metadata from_c_metadata(const v3d_model_metadata& c) {
    model_metadata m;
    m.summary = from_c_summary(c.summary);
    m.nodes.reserve(c.node_count);
    for (size_t i = 0; i < c.node_count; ++i) {
        const auto& cn = c.nodes[i];
        m.nodes.push_back({cn.node_index, cn.parent_index, cn.mesh_index, cn.skin_index, copy_str(cn.name), from_c(cn.local_transform)});
    }
    for (size_t i = 0; i < c.instance_count; ++i) {
        scene_instance si;
        si.mesh_name = copy_str(c.instances[i].value.mesh_name);
        si.world_transform = from_c(c.instances[i].value.world_transform);
        for (int k = 0; k < 3; ++k) {
            si.coarse_chunk[k] = c.instances[i].value.coarse_chunk[k];
            si.fine_chunk[k] = c.instances[i].value.fine_chunk[k];
        }
        si.always_loaded = c.instances[i].value.always_loaded;
        m.instances.emplace(copy_str(c.instances[i].key), std::move(si));
    }
    for (size_t i = 0; i < c.water_count; ++i) {
        m.waters.emplace(copy_str(c.waters[i].key),
                         water_instance{from_c(c.waters[i].value.world_transform), c.waters[i].value.stream_radius});
    }
    for (size_t i = 0; i < c.mesh_count; ++i) {
        scene_mesh sm;
        for (int k = 0; k < 4; ++k) sm.lods[k] = c.meshes[i].value.lods[k];
        sm.extent = from_c(c.meshes[i].value.extent);
        sm.size = from_c(c.meshes[i].value.size);
        sm.settings = from_c_settings(c.meshes[i].value.settings);
        m.meshes.emplace(copy_str(c.meshes[i].key), std::move(sm));
    }
    for (size_t i = 0; i < c.setting_count; ++i) {
        m.settings.emplace(copy_str(c.settings[i].key), from_c_settings(c.settings[i].value));
    }
    for (size_t i = 0; i < c.custom_node_count; ++i) {
        bytes val;
        if (c.custom_nodes[i].value.data && c.custom_nodes[i].value.size) {
            val.assign(c.custom_nodes[i].value.data, c.custom_nodes[i].value.data + c.custom_nodes[i].value.size);
        }
        m.custom_nodes.emplace(copy_str(c.custom_nodes[i].key), std::move(val));
    }
    if (c.lua_script.data && c.lua_script.size) {
        m.lua_script.assign(c.lua_script.data, c.lua_script.data + c.lua_script.size);
    }
    return m;
}

inline v3d_lua_script_asset to_c_lua_asset(const lua_script_asset& a) noexcept {
    v3d_lua_script_asset c;
    c.name = borrow_str(a.name);
    c.entry_point = borrow_str(a.entry_point);
    c.kind = static_cast<v3d_lua_payload_kind>(a.kind);
    c.lua_version_major = a.lua_version_major;
    c.lua_version_minor = a.lua_version_minor;
    c.flags = a.flags;
    c.bytecode = borrow_bytes(a.bytecode);
    return c;
}

inline lua_script_asset from_c_lua_asset(const v3d_lua_script_asset& c) {
    lua_script_asset a;
    a.name = copy_str(c.name);
    a.entry_point = copy_str(c.entry_point);
    a.kind = static_cast<lua_payload_kind>(c.kind);
    a.lua_version_major = c.lua_version_major;
    a.lua_version_minor = c.lua_version_minor;
    a.flags = c.flags;
    if (c.bytecode.data && c.bytecode.size) {
        a.bytecode.assign(c.bytecode.data, c.bytecode.data + c.bytecode.size);
    }
    return a;
}

} // namespace c_bridge

/* ---- Public C++17 functions delegating to v3d.c ---- */

inline bounds mesh_bounds(const mesh& value) {
    c_bridge::mesh_view mv(value);
    const v3d_bounds cb = ::v3d_mesh_bounds(&mv.c);
    return bounds{c_bridge::from_c(cb.minimum), c_bridge::from_c(cb.maximum), cb.valid};
}

inline bool texture_mip_bytes(texture_format format, std::uint32_t w, std::uint32_t h,
                              std::uint32_t layers, std::uint64_t& out) {
    return ::v3d_texture_mip_bytes(static_cast<v3d_texture_format>(format), w, h, layers, &out);
}

inline std::uint32_t crc32(const std::uint8_t* data, std::size_t size) {
    return ::v3d_crc32(data, size);
}

inline std::string guid_digits(const guid& value) {
    char buf[33];
    ::v3d_guid_digits(c_bridge::to_c(value), buf);
    return std::string(buf, 32);
}

inline bool validate(const mesh& m, std::string& error) {
    char err[256] = {};
    c_bridge::mesh_view mv(m);
    const bool ok = ::v3d_validate_mesh(&mv.c, err, sizeof(err));
    error = ok ? std::string() : std::string(err);
    return ok;
}

inline bool encode(const mesh& m, bytes& out, std::string& error) {
    char err[256] = {};
    v3d_bytes cb{};
    c_bridge::mesh_view mv(m);
    if (!::v3d_encode_mesh(&mv.c, &cb, err, sizeof(err))) {
        out.clear();
        error = err;
        return false;
    }
    out = c_bridge::take_bytes(cb);
    error.clear();
    return true;
}

inline bool decode(const std::uint8_t* data, std::size_t size, mesh& out, std::string& error,
                   bool dependencies_only = false) {
    char err[256] = {};
    v3d_mesh cm{};
    if (!::v3d_decode_mesh(data, size, &cm, dependencies_only, err, sizeof(err))) {
        error = err;
        return false;
    }
    out = c_bridge::from_c_mesh(cm);
    ::v3d_free_mesh(&cm);
    error.clear();
    return true;
}

inline bool validate(const skin& s, std::string& error) {
    char err[256] = {};
    c_bridge::skin_view sv(s);
    const bool ok = ::v3d_validate_skin(&sv.c, err, sizeof(err));
    error = ok ? std::string() : std::string(err);
    return ok;
}

inline bool encode(const skin& s, bytes& out, std::string& error) {
    char err[256] = {};
    v3d_bytes cb{};
    c_bridge::skin_view sv(s);
    if (!::v3d_encode_skin(&sv.c, &cb, err, sizeof(err))) {
        out.clear();
        error = err;
        return false;
    }
    out = c_bridge::take_bytes(cb);
    error.clear();
    return true;
}

inline bool decode(const std::uint8_t* data, std::size_t size, skin& out, std::string& error) {
    char err[256] = {};
    v3d_skin cs{};
    if (!::v3d_decode_skin(data, size, &cs, err, sizeof(err))) {
        error = err;
        return false;
    }
    out = c_bridge::from_c_skin(cs);
    ::v3d_free_skin(&cs);
    error.clear();
    return true;
}

inline bool validate(const material& m, std::string& error) {
    char err[256] = {};
    c_bridge::material_view mv(m);
    const bool ok = ::v3d_validate_material(&mv.c, err, sizeof(err));
    error = ok ? std::string() : std::string(err);
    return ok;
}

inline bool encode(const material& m, bytes& out, std::string& error) {
    char err[256] = {};
    v3d_bytes cb{};
    c_bridge::material_view mv(m);
    if (!::v3d_encode_material(&mv.c, &cb, err, sizeof(err))) {
        out.clear();
        error = err;
        return false;
    }
    out = c_bridge::take_bytes(cb);
    error.clear();
    return true;
}

inline bool decode(const std::uint8_t* data, std::size_t size, material& out, std::string& error) {
    char err[256] = {};
    v3d_material cm{};
    if (!::v3d_decode_material(data, size, &cm, err, sizeof(err))) {
        error = err;
        return false;
    }
    out = c_bridge::from_c_material(cm);
    ::v3d_free_material(&cm);
    error.clear();
    return true;
}

inline bool validate(const texture& t, std::string& error) {
    char err[256] = {};
    c_bridge::texture_view tv(t);
    const bool ok = ::v3d_validate_texture(&tv.c, err, sizeof(err));
    error = ok ? std::string() : std::string(err);
    return ok;
}

inline bool encode(const texture& t, bytes& out, std::string& error) {
    char err[256] = {};
    v3d_bytes cb{};
    c_bridge::texture_view tv(t);
    if (!::v3d_encode_texture(&tv.c, &cb, err, sizeof(err))) {
        out.clear();
        error = err;
        return false;
    }
    out = c_bridge::take_bytes(cb);
    error.clear();
    return true;
}

inline bool decode(const std::uint8_t* data, std::size_t size, texture& out, std::string& error,
                   std::uint32_t max_resolution = 0) {
    char err[256] = {};
    v3d_texture ct{};
    if (!::v3d_decode_texture(data, size, &ct, max_resolution, err, sizeof(err))) {
        error = err;
        return false;
    }
    out = c_bridge::from_c_texture(ct);
    ::v3d_free_texture(&ct);
    error.clear();
    return true;
}

inline bool validate(const animation& a, std::string& error) {
    char err[256] = {};
    c_bridge::animation_view av(a);
    const bool ok = ::v3d_validate_animation(&av.c, err, sizeof(err));
    error = ok ? std::string() : std::string(err);
    return ok;
}

inline bool encode(const animation& a, bytes& out, std::string& error) {
    char err[256] = {};
    v3d_bytes cb{};
    c_bridge::animation_view av(a);
    if (!::v3d_encode_animation(&av.c, &cb, err, sizeof(err))) {
        out.clear();
        error = err;
        return false;
    }
    out = c_bridge::take_bytes(cb);
    error.clear();
    return true;
}

inline bool decode(const std::uint8_t* data, std::size_t size, animation& out, std::string& error) {
    char err[256] = {};
    v3d_animation ca{};
    if (!::v3d_decode_animation(data, size, &ca, err, sizeof(err))) {
        error = err;
        return false;
    }
    out = c_bridge::from_c_animation(ca);
    ::v3d_free_animation(&ca);
    error.clear();
    return true;
}

inline bool validate(const manifest& m, std::string& error) {
    char err[256] = {};
    c_bridge::manifest_view mv(m);
    const bool ok = ::v3d_validate_manifest(&mv.c, err, sizeof(err));
    error = ok ? std::string() : std::string(err);
    return ok;
}

inline bool encode(const manifest& m, bytes& out, std::string& error) {
    char err[256] = {};
    v3d_bytes cb{};
    c_bridge::manifest_view mv(m);
    if (!::v3d_encode_manifest(&mv.c, &cb, err, sizeof(err))) {
        out.clear();
        error = err;
        return false;
    }
    out = c_bridge::take_bytes(cb);
    error.clear();
    return true;
}

inline bool decode(const std::uint8_t* data, std::size_t size, manifest& out, std::string& error) {
    char err[256] = {};
    v3d_manifest cm{};
    if (!::v3d_decode_manifest(data, size, &cm, err, sizeof(err))) {
        error = err;
        return false;
    }
    out = c_bridge::from_c_manifest(cm);
    ::v3d_free_manifest(&cm);
    error.clear();
    return true;
}

namespace archive_detail {
inline bool safe_member_name(std::string_view s) {
    return ::v3d_safe_member_name(s.data(), s.size());
}
inline bool suffix(std::string_view s, std::string_view end) {
    return ::v3d_suffix(s.data(), s.size(), end.data(), end.size());
}
inline bool valid_range(const range& r, std::uint64_t end, std::uint64_t limit) {
    const v3d_range cr = c_bridge::to_c_range(r);
    return ::v3d_valid_range(&cr, end, limit);
}
} // namespace archive_detail

inline bool encode_header(const archive_header& h, bytes& out, std::string& error) {
    char err[256] = {};
    v3d_bytes cb{};
    const v3d_archive_header ch = c_bridge::to_c_header(h);
    if (!::v3d_encode_header(&ch, &cb, err, sizeof(err))) {
        out.clear();
        error = err;
        return false;
    }
    out = c_bridge::take_bytes(cb);
    error.clear();
    return true;
}

inline bool decode_header(const std::uint8_t* data, std::size_t size, std::uint64_t file_size,
                          archive_header& out, std::string& error) {
    char err[256] = {};
    v3d_archive_header ch{};
    if (!::v3d_decode_header(data, size, file_size, &ch, err, sizeof(err))) {
        error = err;
        return false;
    }
    out = c_bridge::from_c_header(ch);
    error.clear();
    return true;
}

inline bool validate(const model_metadata& m, std::string& error) {
    char err[256] = {};
    c_bridge::metadata_view mv(m);
    const bool ok = ::v3d_validate_model_metadata(&mv.c, err, sizeof(err));
    error = ok ? std::string() : std::string(err);
    return ok;
}

inline bool encode(const model_metadata& m, bytes& out, std::string& error) {
    char err[256] = {};
    v3d_bytes cb{};
    c_bridge::metadata_view mv(m);
    if (!::v3d_encode_model_metadata(&mv.c, &cb, err, sizeof(err))) {
        out.clear();
        error = err;
        return false;
    }
    out = c_bridge::take_bytes(cb);
    error.clear();
    return true;
}

inline bool decode(const std::uint8_t* data, std::size_t size, model_metadata& out, std::string& error) {
    char err[256] = {};
    v3d_model_metadata cm{};
    if (!::v3d_decode_model_metadata(data, size, &cm, err, sizeof(err))) {
        error = err;
        return false;
    }
    out = c_bridge::from_c_metadata(cm);
    ::v3d_free_model_metadata(&cm);
    error.clear();
    return true;
}

inline bool encode(const model_definition& d, bytes& out, std::string& error) {
    char err[256] = {};
    v3d_bytes cb{};
    std::vector<v3d_str_str_entry> bones;
    bones.reserve(d.bones.size());
    for (const auto& kv : d.bones) bones.push_back({c_bridge::borrow_str(kv.first), c_bridge::borrow_str(kv.second)});
    v3d_model_definition cd{};
    cd.bones = bones.empty() ? nullptr : bones.data();
    cd.bone_count = bones.size();
    cd.json = c_bridge::borrow_str(d.json);
    if (!::v3d_encode_model_definition(&cd, &cb, err, sizeof(err))) {
        out.clear();
        error = err;
        return false;
    }
    out = c_bridge::take_bytes(cb);
    error.clear();
    return true;
}

inline bool decode(const std::uint8_t* data, std::size_t size, model_definition& out, std::string& error) {
    char err[256] = {};
    v3d_model_definition cd{};
    if (!::v3d_decode_model_definition(data, size, &cd, err, sizeof(err))) {
        error = err;
        return false;
    }
    model_definition d;
    for (size_t i = 0; i < cd.bone_count; ++i) {
        d.bones.emplace(c_bridge::copy_str(cd.bones[i].key), c_bridge::copy_str(cd.bones[i].value));
    }
    d.json = c_bridge::copy_str(cd.json);
    ::v3d_free_model_definition(&cd);
    out = std::move(d);
    error.clear();
    return true;
}

inline bool encode_json(const std::string& json, bytes& out, std::string& error) {
    char err[256] = {};
    v3d_bytes cb{};
    if (!::v3d_encode_json(json.data(), json.size(), &cb, err, sizeof(err))) {
        out.clear();
        error = err;
        return false;
    }
    out = c_bridge::take_bytes(cb);
    error.clear();
    return true;
}

inline bool decode_json(const std::uint8_t* data, std::size_t size, std::string& out, std::string& error) {
    char err[256] = {};
    v3d_str cs{};
    if (!::v3d_decode_json(data, size, &cs, err, sizeof(err))) {
        error = err;
        return false;
    }
    out = c_bridge::copy_str(cs);
    ::v3d_free_str(&cs);
    error.clear();
    return true;
}

inline bool encode_lua_script_asset(const lua_script_asset& asset, bytes& out, std::string& error) {
    char err[256] = {};
    v3d_bytes cb{};
    const v3d_lua_script_asset ca = c_bridge::to_c_lua_asset(asset);
    if (!::v3d_encode_lua_script_asset(&ca, &cb, err, sizeof(err))) {
        out.clear();
        error = err;
        return false;
    }
    out = c_bridge::take_bytes(cb);
    error.clear();
    return true;
}

inline bool decode_lua_script_asset(const std::uint8_t* data, std::size_t size,
                                    lua_script_asset& out, std::string& error) {
    char err[256] = {};
    v3d_lua_script_asset ca{};
    if (!::v3d_decode_lua_script_asset(data, size, &ca, err, sizeof(err))) {
        error = err;
        return false;
    }
    out = c_bridge::from_c_lua_asset(ca);
    ::v3d_free_lua_script_asset(&ca);
    error.clear();
    return true;
}

inline bool encode_lua_script(const bytes& bytecode_or_source, bytes& out, std::string& error) {
    char err[256] = {};
    v3d_bytes cb{};
    if (!::v3d_encode_lua_script(bytecode_or_source.data(), bytecode_or_source.size(), &cb, err, sizeof(err))) {
        out.clear();
        error = err;
        return false;
    }
    out = c_bridge::take_bytes(cb);
    error.clear();
    return true;
}

inline bool decode_lua_script(const std::uint8_t* data, std::size_t size, bytes& out, std::string& error) {
    char err[256] = {};
    v3d_bytes cb{};
    if (!::v3d_decode_lua_script(data, size, &cb, err, sizeof(err))) {
        error = err;
        return false;
    }
    out = c_bridge::take_bytes(cb);
    error.clear();
    return true;
}

inline bool validate_directory(const archive_directory& d, const archive_header& h, std::string& error) {
    char err[256] = {};
    c_bridge::directory_view dv(d);
    const v3d_archive_header ch = c_bridge::to_c_header(h);
    const bool ok = ::v3d_validate_directory(&dv.c, &ch, err, sizeof(err));
    error = ok ? std::string() : std::string(err);
    return ok;
}

inline bool encode_directory(const archive_directory& d, std::uint64_t revision, bytes& out, std::string& error) {
    char err[256] = {};
    v3d_bytes cb{};
    c_bridge::directory_view dv(d);
    if (!::v3d_encode_directory(&dv.c, revision, &cb, err, sizeof(err))) {
        out.clear();
        error = err;
        return false;
    }
    out = c_bridge::take_bytes(cb);
    error.clear();
    return true;
}

inline bool decode_directory(const std::uint8_t* data, std::size_t size, const archive_header& h,
                             archive_directory& out, std::string& error) {
    char err[256] = {};
    const v3d_archive_header ch = c_bridge::to_c_header(h);
    v3d_archive_directory cd{};
    if (!::v3d_decode_directory(data, size, &ch, &cd, err, sizeof(err))) {
        error = err;
        return false;
    }
    out = c_bridge::from_c_directory(cd);
    ::v3d_free_archive_directory(&cd);
    error.clear();
    return true;
}

template <class T>
inline bool decode(const bytes& data, T& out, std::string& error) {
    return decode(data.data(), data.size(), out, error);
}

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
    struct state {
        v3d_archive_reader* impl = nullptr;
        read_at read_cb;
        decompressor decomp_cb;
        state() : impl(::v3d_archive_reader_create()) {}
        ~state() { if (impl) ::v3d_archive_reader_destroy(impl); }
    };

    std::shared_ptr<state> state_;
    archive_header header_;
    archive_directory directory_;
    std::unordered_map<guid, std::size_t, guid_hash> model_index_;
    std::unordered_map<guid, std::size_t, guid_hash> sound_index_;

    static bool read_trampoline(void* ud, uint64_t offset, uint8_t* dst, size_t size) {
        auto* fn = static_cast<read_at*>(ud);
        return (fn && *fn) ? (*fn)(offset, dst, size) : false;
    }

    static bool decomp_trampoline(void* ud, const uint8_t* src, size_t src_size,
                                  uint8_t* dst, size_t dst_size, char* err_buf, size_t err_cap) {
        auto* fn = static_cast<decompressor*>(ud);
        if (!fn || !*fn) return false;
        std::string err;
        const bool ok = (*fn)(src, src_size, dst, dst_size, err);
        if (!ok && err_buf && err_cap > 0) {
            const size_t n = std::min(err.size(), err_cap - 1);
            std::memcpy(err_buf, err.data(), n);
            err_buf[n] = '\0';
        }
        return ok;
    }

    void sync_cached_metadata() {
        header_ = c_bridge::from_c_header(*::v3d_archive_reader_header(state_->impl));
        directory_ = c_bridge::from_c_directory(*::v3d_archive_reader_directory(state_->impl));
        model_index_.clear();
        model_index_.reserve(directory_.models.size());
        for (std::size_t i = 0; i < directory_.models.size(); ++i) {
            model_index_.emplace(directory_.models[i].uuid, i);
        }
        sound_index_.clear();
        sound_index_.reserve(directory_.sounds.size());
        for (std::size_t i = 0; i < directory_.sounds.size(); ++i) {
            sound_index_.emplace(directory_.sounds[i].uuid, i);
        }
    }

public:
    const archive_header& header() const       { return header_; }
    const archive_directory& directory() const { return directory_; }
    bool is_open() const { return state_ && state_->impl && ::v3d_archive_reader_is_open(state_->impl); }

    void close() {
        if (state_ && state_->impl) ::v3d_archive_reader_close(state_->impl);
        state_.reset();
        header_ = {};
        directory_ = {};
        model_index_.clear();
        sound_index_.clear();
    }

    bool open(read_at source, std::uint64_t file_size, std::string& error,
              decompressor decode_zlib = {}, archive_limits limits = {}) {
        close();
        if (!source) { error = "V3D requires a read_at callback"; return false; }
        auto st = std::make_shared<state>();
        if (!st->impl) { error = "Out of memory"; return false; }
        st->read_cb = std::move(source);
        st->decomp_cb = std::move(decode_zlib);
        v3d_archive_limits clim{limits.directory_bytes, limits.member_bytes};
        char err[256] = {};
        const bool ok = ::v3d_archive_reader_open(
            st->impl, &read_trampoline, &st->read_cb, file_size,
            st->decomp_cb ? &decomp_trampoline : nullptr,
            st->decomp_cb ? &st->decomp_cb : nullptr,
            &clim, err, sizeof(err));
        if (!ok) {
            error = err;
            return false;
        }
        state_ = std::move(st);
        sync_cached_metadata();
        error.clear();
        return true;
    }

    bool open_file(const std::string& path, std::string& error,
                   decompressor decode_zlib = {}, archive_limits limits = {}) {
        close();
        auto st = std::make_shared<state>();
        if (!st->impl) { error = "Out of memory"; return false; }
        st->decomp_cb = std::move(decode_zlib);
        v3d_archive_limits clim{limits.directory_bytes, limits.member_bytes};
        char err[256] = {};
        const bool ok = ::v3d_archive_reader_open_file(
            st->impl, path.c_str(),
            st->decomp_cb ? &decomp_trampoline : nullptr,
            st->decomp_cb ? &st->decomp_cb : nullptr,
            &clim, err, sizeof(err));
        if (!ok) {
            error = err;
            return false;
        }
        state_ = std::move(st);
        sync_cached_metadata();
        error.clear();
        return true;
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
        if (!is_open()) { error = "V3D archive is not open"; return false; }
        char err[256] = {};
        v3d_bytes cb{};
        const v3d_range cr = c_bridge::to_c_range(member);
        if (!::v3d_archive_reader_read_member(state_->impl, &cr, &cb, err, sizeof(err))) {
            error = err;
            return false;
        }
        out = c_bridge::take_bytes(cb);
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
        if (!is_open()) { error = "V3D archive is not open"; return false; }
        char err[256] = {};
        v3d_str cs{};
        const v3d_range cr = c_bridge::to_c_range(member);
        if (!::v3d_archive_reader_read_json(state_->impl, &cr, &cs, err, sizeof(err))) {
            error = err;
            return false;
        }
        out = c_bridge::copy_str(cs);
        ::v3d_free_str(&cs);
        error.clear();
        return true;
    }

    bool read_lua_script(const range& member, lua_script_asset& out, std::string& error) const {
        if (!is_open()) { error = "V3D archive is not open"; return false; }
        char err[256] = {};
        v3d_lua_script_asset ca{};
        const v3d_range cr = c_bridge::to_c_range(member);
        if (!::v3d_archive_reader_read_lua_script(state_->impl, &cr, &ca, err, sizeof(err))) {
            error = err;
            return false;
        }
        out = c_bridge::from_c_lua_asset(ca);
        ::v3d_free_lua_script_asset(&ca);
        error.clear();
        return true;
    }

    bool read_metadata(const model_record& model, model_metadata& out, std::string& error) const {
        if (!is_open()) { error = "V3D archive is not open"; return false; }
        char err[256] = {};
        v3d_model_metadata cm{};
        const v3d_model_record cr = c_bridge::to_c_model_record(model);
        if (!::v3d_archive_reader_read_metadata(state_->impl, &cr, &cm, err, sizeof(err))) {
            error = err;
            return false;
        }
        out = c_bridge::from_c_metadata(cm);
        ::v3d_free_model_metadata(&cm);
        error.clear();
        return true;
    }

    bool read_manifest(const model_record& model, manifest& out, std::string& error) const {
        if (!is_open()) { error = "V3D archive is not open"; return false; }
        char err[256] = {};
        v3d_manifest cm{};
        const v3d_model_record cr = c_bridge::to_c_model_record(model);
        if (!::v3d_archive_reader_read_manifest(state_->impl, &cr, &cm, err, sizeof(err))) {
            error = err;
            return false;
        }
        out = c_bridge::from_c_manifest(cm);
        ::v3d_free_manifest(&cm);
        error.clear();
        return true;
    }
};

class archive_writer {
    struct state {
        v3d_archive_writer* impl = nullptr;
        state() : impl(::v3d_archive_writer_create()) {}
        ~state() { if (impl) ::v3d_archive_writer_destroy(impl); }
    };
    std::shared_ptr<state> state_;

public:
    bool open_file(const std::string& path, std::string& error) {
        state_ = std::make_shared<state>();
        if (!state_->impl) { error = "Out of memory"; return false; }
        char err[256] = {};
        if (!::v3d_archive_writer_open_file(state_->impl, path.c_str(), err, sizeof(err))) {
            error = err;
            return false;
        }
        error.clear();
        return true;
    }

    bool add_member(const std::string& name, const bytes& data, range& out, std::string& error) {
        if (!state_ || !state_->impl) { error = "V3D writer is not active"; return false; }
        char err[256] = {};
        v3d_range cr{};
        if (!::v3d_archive_writer_add_member(state_->impl, name.c_str(), data.data(), data.size(),
                                             &cr, err, sizeof(err))) {
            error = err;
            return false;
        }
        out = c_bridge::from_c_range(cr);
        ::v3d_free_range(&cr);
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
        if (!state_ || !state_->impl) { error = "V3D writer is not active"; return false; }
        char err[256] = {};
        v3d_range cr{};
        if (!::v3d_archive_writer_add_json(state_->impl, name.c_str(), json.data(), json.size(),
                                           &cr, err, sizeof(err))) {
            error = err;
            return false;
        }
        out = c_bridge::from_c_range(cr);
        ::v3d_free_range(&cr);
        error.clear();
        return true;
    }

    bool add_lua_script(const std::string& name, const lua_script_asset& asset, range& out, std::string& error) {
        if (!state_ || !state_->impl) { error = "V3D writer is not active"; return false; }
        char err[256] = {};
        v3d_range cr{};
        const v3d_lua_script_asset ca = c_bridge::to_c_lua_asset(asset);
        if (!::v3d_archive_writer_add_lua_script(state_->impl, name.c_str(), &ca, &cr, err, sizeof(err))) {
            error = err;
            return false;
        }
        out = c_bridge::from_c_range(cr);
        ::v3d_free_range(&cr);
        error.clear();
        return true;
    }

    bool finish(const archive_directory& directory, const guid& build_id, std::string& error) {
        if (!state_ || !state_->impl) { error = "V3D writer is not active"; return false; }
        char err[256] = {};
        c_bridge::directory_view dv(directory);
        if (!::v3d_archive_writer_finish(state_->impl, &dv.c, c_bridge::to_c(build_id), err, sizeof(err))) {
            error = err;
            return false;
        }
        error.clear();
        return true;
    }
};

inline bool decode_mip_to_rgba8(
    texture_format fmt,
    std::uint32_t width,
    std::uint32_t height,
    std::uint32_t layers,
    const std::uint8_t* src,
    std::size_t src_size,
    std::vector<std::uint8_t>& out_rgba8,
    std::string& error) {
    char err[256] = {};
    v3d_bytes cb{};
    if (!::v3d_decode_mip_to_rgba8(static_cast<v3d_texture_format>(fmt), width, height, layers,
                                   src, src_size, &cb, err, sizeof(err))) {
        error = err;
        return false;
    }
    out_rgba8 = c_bridge::take_bytes(cb);
    error.clear();
    return true;
}

inline bool decode_texture_to_rgba8(const texture& src, texture& out_rgba8, std::string& error) {
    char err[256] = {};
    c_bridge::texture_view tv(src);
    v3d_texture ct{};
    if (!::v3d_decode_texture_to_rgba8(&tv.c, &ct, err, sizeof(err))) {
        error = err;
        return false;
    }
    out_rgba8 = c_bridge::from_c_texture(ct);
    ::v3d_free_texture(&ct);
    error.clear();
    return true;
}

} // namespace v3d

#endif /* __cplusplus */

#endif /* V3D_H_INCLUDED */
