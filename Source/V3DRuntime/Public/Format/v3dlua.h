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
 * V3D Lua ("v3dlua.h") - Portable Lua 5.5 Script Asset Codec, Metadata Extension,
 * & Standard Scripting API Contract (Specification Version 1 / Module 1.0.0).
 *
 * Layered cleanly on top of v3dx.h (which layers on v3d.h):
 *   - Pure C11 core API + optional C++17 inline facade.
 *   - Optional Lua 5.5 C API helpers activate automatically when Lua headers
 *     are included prior to v3dlua.h.
 *   - Zero engine-specific dependencies.
 */

#ifndef V3DLUA_H_INCLUDED
#define V3DLUA_H_INCLUDED

#include "v3dx.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 1. V3D Lua Specification Constants & Versionless FourCC Magic (C11 ABI)
 * ============================================================================ */

#define V3DLUA_SPEC_VERSION           1u
#define V3DLUA_MODULE_VERSION_MAJOR   1u
#define V3DLUA_MODULE_VERSION_MINOR   0u
#define V3DLUA_MODULE_VERSION_PATCH   0u
#define V3DLUA_MODULE_VERSION_STRING  "1.0.0"

#define V3DLUA_TARGET_LUA_VERSION_NUM 505
#define V3DLUA_INVALID_MODEL_HANDLE   0u

/* Version-free FourCC magic for compiled Lua script members inside .v3dx. */
#define V3DLUA_MAGIC_SCRIPT           V3D_MAKE_FOURCC('L','U','A','C')

/* Model metadata TLV extension tag for embedded per-model Lua script payloads. */
#define V3DLUA_EXT_TAG_SCRIPT         0x0001u

/* Lua script asset flags. */
#define V3DLUA_FLAG_DEBUG_STRIPPED    (1u << 0)
#define V3DLUA_FLAG_REQUIRED_ON_LOAD  (1u << 1)
#define V3DLUA_FLAG_VALID_MASK        (V3DLUA_FLAG_DEBUG_STRIPPED | V3DLUA_FLAG_REQUIRED_ON_LOAD)

typedef enum v3dlua_payload_kind {
    V3DLUA_PAYLOAD_BYTECODE = 1
} v3dlua_payload_kind;

typedef struct v3dlua_script_asset {
    v3d_str  name;
    uint32_t lua_version_num;
    uint32_t flags;
    uint8_t  kind;           /* v3dlua_payload_kind */
    v3d_bytes bytecode;      /* compiled Lua 5.5 bytecode */
} v3dlua_script_asset;

typedef uint32_t v3dlua_model_handle;

typedef enum v3dlua_model_callback_kind {
    V3DLUA_CB_TICK     = 0,
    V3DLUA_CB_INTERACT = 1,
    V3DLUA_CB_ENTER    = 2,
    V3DLUA_CB_EXIT     = 3,
    V3DLUA_CB_START    = 4,
    V3DLUA_CB_DESTROY  = 5
} v3dlua_model_callback_kind;

typedef enum v3dlua_system_callback_kind {
    V3DLUA_SYS_CB_AWAKE   = 0,
    V3DLUA_SYS_CB_START   = 1,
    V3DLUA_SYS_CB_TICK    = 2,
    V3DLUA_SYS_CB_DESTROY = 3,
    V3DLUA_SYS_CB_EXIT    = 4
} v3dlua_system_callback_kind;

typedef struct v3dlua_color_rgba {
    float r, g, b, a;
} v3dlua_color_rgba;

typedef struct v3dlua_raycast_hit {
    bool hit;
    v3d_dvec3 position;
    v3d_dvec3 normal;
    double distance;
    v3dlua_model_handle model;
} v3dlua_raycast_hit;

typedef struct v3dlua_api_entry_spec {
    const char* module_name;
    const char* name;
    const char* signature;
    const char* summary;
} v3dlua_api_entry_spec;

/* Canonical Lua symbol name constants. */
#define V3DLUA_GLOBAL_MODEL             "model"
#define V3DLUA_GLOBAL_FIND_MODEL        "find_model"
#define V3DLUA_GLOBAL_VEC3              "vec3"
#define V3DLUA_GLOBAL_EXPOSE            "expose"
#define V3DLUA_GLOBAL_REGISTER_FUNCTION "registerFunction"
#define V3DLUA_GLOBAL_ON_EVENT          "on_event"
#define V3DLUA_GLOBAL_ON_INTERACT       "on_interact"
#define V3DLUA_GLOBAL_ON_ENTER          "on_enter"
#define V3DLUA_GLOBAL_ON_EXIT           "on_exit"
#define V3DLUA_GLOBAL_PRINT             "print"
#define V3DLUA_GLOBAL_LOG               "log"

#define V3DLUA_MOD_PLAYER               "player"
#define V3DLUA_MOD_WORLD                "world"
#define V3DLUA_MOD_SOUND                "sound"
#define V3DLUA_MOD_INPUT                "input"
#define V3DLUA_MOD_HUD                  "hud"
#define V3DLUA_MOD_CHAT                 "chat"
#define V3DLUA_MOD_STATE                "state"
#define V3DLUA_MOD_TIMER                "timer"
#define V3DLUA_MOD_PARALLEL             "parallel"
#define V3DLUA_GLOBAL_SYSTEM            "system"

#define V3DLUA_VEC3_METATABLE           "V3D.Vec3"

/* ============================================================================
 * 2. Lua Script Asset Codec, Metadata TLV & Archive Helpers (C11 ABI)
 * ============================================================================ */

V3D_API void v3dlua_free_script_asset(v3dlua_script_asset* asset);

/* Returns true if data starts with the 4-byte Lua binary chunk signature (\x1bLua). */
V3D_API bool v3dlua_is_bytecode_signature(const uint8_t* data, size_t size);

/* Borrowed spans into a validated LUAC frame. Keep the input alive and unchanged
 * while using the view. Neither pointer is owned or guaranteed NUL-terminated. */
typedef struct v3dlua_script_view {
    const uint8_t* name;
    size_t name_size;
    const uint8_t* bytecode;
    size_t bytecode_size;
    uint32_t flags;
} v3dlua_script_view;

V3D_API bool v3dlua_view_script_asset(const uint8_t* data, size_t size,
                                      v3dlua_script_view* out, char* err_buf, size_t err_cap);

/* Encode / decode a LUAC script asset payload. */
V3D_API bool v3dlua_encode_script_asset(const v3dlua_script_asset* asset,
                                        v3d_bytes* out,
                                        char* err_buf, size_t err_cap);
V3D_API bool v3dlua_decode_script_asset(const uint8_t* data, size_t size,
                                        v3dlua_script_asset* out,
                                        char* err_buf, size_t err_cap);

/* Build canonical archive member name "scripts/<sanitized>.luac". Returns false if empty/truncated. */
V3D_API bool v3dlua_make_script_member_name(const char* script_name,
                                            char* out_buf, size_t out_cap);

/* Read / write / clear the V3DLUA_EXT_TAG_SCRIPT TLV entry on a v3d_model_metadata struct. */
V3D_API const v3d_bytes* v3dlua_metadata_find_script(const v3d_model_metadata* meta);
V3D_API bool v3dlua_metadata_set_script(v3d_model_metadata* meta,
                                        const uint8_t* data, size_t size);
V3D_API void v3dlua_metadata_clear_script(v3d_model_metadata* meta);

/* Archive reader / writer convenience wrappers for LUAC script members in .v3dx. */
V3D_API bool v3dlua_archive_reader_read_script(const v3dx_archive_reader* reader,
                                               const v3d_range* member,
                                               v3dlua_script_asset* out,
                                               char* err_buf, size_t err_cap);
V3D_API bool v3dlua_archive_writer_add_script(v3dx_archive_writer* writer,
                                              const char* member_name,
                                              const v3dlua_script_asset* asset,
                                              v3d_range* out,
                                              char* err_buf, size_t err_cap);

/* Portable double-precision 3D vector math helpers for Lua vec3 bindings. */
V3D_API double v3dlua_vec3_length(v3d_dvec3 v);
V3D_API v3d_dvec3 v3dlua_vec3_normalize(v3d_dvec3 v);
V3D_API double v3dlua_vec3_dot(v3d_dvec3 a, v3d_dvec3 b);
V3D_API v3d_dvec3 v3dlua_vec3_cross(v3d_dvec3 a, v3d_dvec3 b);
V3D_API double v3dlua_vec3_distance(v3d_dvec3 a, v3d_dvec3 b);

/* Machine-readable catalog of the standard V3D Lua API. */
V3D_API const v3dlua_api_entry_spec* v3dlua_standard_api_catalog(size_t* out_count);

/* ============================================================================
 * 3. Optional Lua 5.5 C-API Helpers (Active when LUA_VERSION_NUM is defined)
 * ============================================================================ */

#if defined(LUA_VERSION_NUM)
#if LUA_VERSION_NUM != V3DLUA_TARGET_LUA_VERSION_NUM
#  error "v3dlua.h requires Lua 5.5"
#endif

#include <stdlib.h>
#include <string.h>

#if defined(LUA_GLIBK)
static inline void v3dlua_open_safe_libs(lua_State* L) {
    if (!L) return;
    const int safe_libs = LUA_GLIBK | LUA_LOADLIBK | LUA_COLIBK | LUA_MATHLIBK | LUA_STRLIBK | LUA_TABLIBK | LUA_UTF8LIBK;
    luaL_openselectedlibs(L, safe_libs, 0);
    lua_pushnil(L);
    lua_setglobal(L, "dofile");
    lua_pushnil(L);
    lua_setglobal(L, "loadfile");
    /* Strip native DLL/C-module loaders from package so require() only uses V3D script searchers. */
    lua_getglobal(L, "package");
    if (lua_istable(L, -1)) {
        lua_pushnil(L);
        lua_setfield(L, -2, "loadlib");
        lua_pushliteral(L, "");
        lua_setfield(L, -2, "cpath");
        lua_pushliteral(L, "");
        lua_setfield(L, -2, "path");
    }
    lua_pop(L, 1);
}
#endif

static inline int v3dlua_load_script_asset(lua_State* L,
                                           const v3dlua_script_asset* asset,
                                           const char* fallback_chunk_name) {
    if (!L || !asset) return LUA_ERRRUN;
    const bool has_bc = asset->bytecode.data && asset->bytecode.size > 0 &&
        asset->kind == V3DLUA_PAYLOAD_BYTECODE && asset->lua_version_num == V3DLUA_TARGET_LUA_VERSION_NUM;
    if (!has_bc) {
        lua_pushliteral(L, "v3dlua_script_asset does not contain compiled Lua 5.5 bytecode");
        return LUA_ERRSYNTAX;
    }

    char stack_buf[256];
    char* heap_buf = NULL;
    const char* chunk_name = fallback_chunk_name ? fallback_chunk_name : "=v3d_script";

    if (asset->name.data && asset->name.size > 0 && asset->name.size <= SIZE_MAX - 2u) {
        if (asset->name.size <= sizeof(stack_buf) - 2u) {
            stack_buf[0] = '@';
            memcpy(stack_buf + 1, asset->name.data, asset->name.size);
            stack_buf[asset->name.size + 1u] = '\0';
            chunk_name = stack_buf;
        } else if (asset->name.size <= V3D_MAX_NAME_BYTES) {
            heap_buf = (char*)malloc(asset->name.size + 2u);
            if (heap_buf) {
                heap_buf[0] = '@';
                memcpy(heap_buf + 1, asset->name.data, asset->name.size);
                heap_buf[asset->name.size + 1u] = '\0';
                chunk_name = heap_buf;
            }
        }
    }

    const int status = luaL_loadbufferx(
        L, (const char*)asset->bytecode.data, asset->bytecode.size, chunk_name, "b");
    free(heap_buf);
    return status;
}

#endif /* defined(LUA_VERSION_NUM) */

#ifdef __cplusplus
} /* extern "C" */

/* ============================================================================
 * 4. Optional C++17 Inline Facades (namespace v3dlua & namespace v3d::lua_api)
 * ============================================================================ */

namespace v3dlua {

inline constexpr std::uint32_t spec_version           = V3DLUA_SPEC_VERSION;
inline constexpr int           target_lua_version_num = V3DLUA_TARGET_LUA_VERSION_NUM;
inline constexpr std::uint32_t magic_script           = V3DLUA_MAGIC_SCRIPT;
inline constexpr std::uint32_t ext_tag_script         = V3DLUA_EXT_TAG_SCRIPT;

namespace script_flags {
inline constexpr std::uint32_t debug_stripped   = V3DLUA_FLAG_DEBUG_STRIPPED;
inline constexpr std::uint32_t required_on_load = V3DLUA_FLAG_REQUIRED_ON_LOAD;
inline constexpr std::uint32_t valid_mask       = V3DLUA_FLAG_VALID_MASK;
} // namespace script_flags

enum class payload_kind : std::uint8_t {
    bytecode = V3DLUA_PAYLOAD_BYTECODE,
};

struct script_asset {
    std::string   name;
    std::uint32_t lua_version_num = static_cast<std::uint32_t>(V3DLUA_TARGET_LUA_VERSION_NUM);
    std::uint32_t flags           = 0;
    payload_kind  kind            = payload_kind::bytecode;
    v3d::bytes    bytecode;
};

inline bool is_bytecode_signature(const std::uint8_t* data, std::size_t size) noexcept {
    return ::v3dlua_is_bytecode_signature(data, size);
}

inline bool is_bytecode_signature(const v3d::bytes& data) noexcept {
    return ::v3dlua_is_bytecode_signature(data.data(), data.size());
}

inline v3dlua_script_asset to_c_script_asset(const script_asset& a) noexcept {
    v3dlua_script_asset out{};
    out.name.data       = a.name.empty() ? nullptr : const_cast<char*>(a.name.data());
    out.name.size       = a.name.size();
    out.lua_version_num = a.lua_version_num;
    out.flags           = a.flags;
    out.kind            = static_cast<uint8_t>(a.kind);
    out.bytecode.data   = a.bytecode.empty() ? nullptr : const_cast<uint8_t*>(a.bytecode.data());
    out.bytecode.size   = a.bytecode.size();
    out.bytecode.capacity = a.bytecode.size();
    return out;
}

inline script_asset from_c_script_asset(const v3dlua_script_asset& a) {
    script_asset out;
    if (a.name.data && a.name.size > 0) out.name.assign(a.name.data, a.name.size);
    out.lua_version_num = a.lua_version_num;
    out.flags           = a.flags;
    out.kind            = static_cast<payload_kind>(a.kind);
    if (a.bytecode.data && a.bytecode.size > 0) {
        out.bytecode.assign(a.bytecode.data, a.bytecode.data + a.bytecode.size);
    }
    return out;
}

inline bool encode_script_asset(const script_asset& a, v3d::bytes& out, std::string& error) {
    out.clear();
    const v3dlua_script_asset ca = to_c_script_asset(a);
    v3d_bytes raw{};
    char err[256] = {0};
    if (!::v3dlua_encode_script_asset(&ca, &raw, err, sizeof(err))) {
        error = err[0] ? err : "Failed to encode Lua script asset";
        return false;
    }
    if (raw.data && raw.size > 0) out.assign(raw.data, raw.data + raw.size);
    ::v3d_free_bytes(&raw);
    error.clear();
    return true;
}

inline bool decode_script_asset(const std::uint8_t* data, std::size_t size, script_asset& out, std::string& error) {
    v3dlua_script_asset ca{};
    char err[256] = {0};
    if (!::v3dlua_decode_script_asset(data, size, &ca, err, sizeof(err))) {
        error = err[0] ? err : "Failed to decode Lua script asset";
        return false;
    }
    out = from_c_script_asset(ca);
    ::v3dlua_free_script_asset(&ca);
    error.clear();
    return true;
}

inline bool decode_script_asset(const v3d::bytes& data, script_asset& out, std::string& error) {
    return decode_script_asset(data.data(), data.size(), out, error);
}

inline std::string make_script_member_name(std::string_view script_name) {
    if (script_name.size() > V3D_MAX_NAME_BYTES || script_name.find('\0') != std::string_view::npos) return {};
    std::string tmp(script_name);
    char buf[V3D_MAX_NAME_BYTES + 1u] = {0};
    if (!::v3dlua_make_script_member_name(tmp.c_str(), buf, sizeof(buf))) {
        return {};
    }
    return std::string(buf);
}

inline const v3d::bytes* metadata_find_script(const v3d::model_metadata& meta) noexcept {
    auto it = meta.extensions.find(ext_tag_script);
    if (it == meta.extensions.end() || it->second.empty()) return nullptr;
    return &it->second;
}

inline bool metadata_set_script(v3d::model_metadata& meta, v3d::bytes payload) {
    if (payload.empty()) {
        meta.extensions.erase(ext_tag_script);
        return true;
    }
    v3dlua_script_view view{};
    if (!::v3dlua_view_script_asset(payload.data(), payload.size(), &view, nullptr, 0)
        || (meta.extensions.size() >= V3D_LIMIT_MAX_EXTENSIONS && !meta.extensions.count(ext_tag_script))) return false;
    meta.extensions[ext_tag_script] = std::move(payload);
    return true;
}

#if defined(LUA_VERSION_NUM)

#if defined(LUA_GLIBK)
inline void open_safe_libs(lua_State* L) {
    ::v3dlua_open_safe_libs(L);
}
#endif

inline int load_script_asset(lua_State* L,
                             const script_asset& asset,
                             const char* fallback_chunk_name = "=v3d_script") {
    const v3dlua_script_asset ca = to_c_script_asset(asset);
    return ::v3dlua_load_script_asset(L, &ca, fallback_chunk_name);
}

#endif /* defined(LUA_VERSION_NUM) */

} // namespace v3dlua

namespace v3d {

namespace lua_api {

inline constexpr std::uint32_t spec_version = V3DLUA_SPEC_VERSION;

using model_handle = std::uint32_t;
inline constexpr model_handle invalid_model_handle = V3DLUA_INVALID_MODEL_HANDLE;

enum class model_callback_kind : std::uint8_t {
    tick     = V3DLUA_CB_TICK,
    interact = V3DLUA_CB_INTERACT,
    enter    = V3DLUA_CB_ENTER,
    exit     = V3DLUA_CB_EXIT,
    start    = V3DLUA_CB_START,
    destroy  = V3DLUA_CB_DESTROY,
};

enum class system_callback_kind : std::uint8_t {
    awake   = V3DLUA_SYS_CB_AWAKE,
    start   = V3DLUA_SYS_CB_START,
    tick    = V3DLUA_SYS_CB_TICK,
    destroy = V3DLUA_SYS_CB_DESTROY,
    exit    = V3DLUA_SYS_CB_EXIT,
};

using ai_model_handle = std::uint32_t;
inline constexpr ai_model_handle invalid_ai_model_handle = 0;

struct color_rgba {
    float r = 1.0f;
    float g = 1.0f;
    float b = 1.0f;
    float a = 1.0f;
};

struct raycast_hit {
    bool hit = false;
    dvec3 position{};
    dvec3 normal{};
    double distance = 0.0;
    model_handle model = invalid_model_handle;
    std::string material;
    std::vector<std::string> tags;
    std::string physical_material;
    std::vector<std::string> physical_material_tags;
};

struct tagged_surface_info {
    dvec3 center{};
    dvec3 extent{};
    dvec3 forward{};
    dvec3 right{};
    std::string material;
    std::vector<std::string> tags;
};

struct player_character_info {
    std::string id;
    std::string name;
    std::string display_name;
    bool is_current = false;
};

struct api_entry_spec {
    const char* module_name;
    const char* name;
    const char* signature;
    const char* summary;
};

inline double vec3_length(const dvec3& v) noexcept {
    return ::v3dlua_vec3_length(c_bridge::to_c(v));
}

inline dvec3 vec3_normalize(const dvec3& v) noexcept {
    return c_bridge::from_c(::v3dlua_vec3_normalize(c_bridge::to_c(v)));
}

inline double vec3_dot(const dvec3& a, const dvec3& b) noexcept {
    return ::v3dlua_vec3_dot(c_bridge::to_c(a), c_bridge::to_c(b));
}

inline dvec3 vec3_cross(const dvec3& a, const dvec3& b) noexcept {
    return c_bridge::from_c(::v3dlua_vec3_cross(c_bridge::to_c(a), c_bridge::to_c(b)));
}

inline double vec3_distance(const dvec3& a, const dvec3& b) noexcept {
    return ::v3dlua_vec3_distance(c_bridge::to_c(a), c_bridge::to_c(b));
}

namespace globals {
inline constexpr const char* model             = V3DLUA_GLOBAL_MODEL;
inline constexpr const char* find_model        = V3DLUA_GLOBAL_FIND_MODEL;
inline constexpr const char* vec3              = V3DLUA_GLOBAL_VEC3;
inline constexpr const char* expose            = V3DLUA_GLOBAL_EXPOSE;
inline constexpr const char* register_function = V3DLUA_GLOBAL_REGISTER_FUNCTION;
inline constexpr const char* on_event          = V3DLUA_GLOBAL_ON_EVENT;
inline constexpr const char* on_interact       = V3DLUA_GLOBAL_ON_INTERACT;
inline constexpr const char* on_enter          = V3DLUA_GLOBAL_ON_ENTER;
inline constexpr const char* on_exit           = V3DLUA_GLOBAL_ON_EXIT;
inline constexpr const char* print             = V3DLUA_GLOBAL_PRINT;
inline constexpr const char* log               = V3DLUA_GLOBAL_LOG;
} // namespace globals

namespace modules {
inline constexpr const char* player   = V3DLUA_MOD_PLAYER;
inline constexpr const char* world    = V3DLUA_MOD_WORLD;
inline constexpr const char* sound    = V3DLUA_MOD_SOUND;
inline constexpr const char* input    = V3DLUA_MOD_INPUT;
inline constexpr const char* hud      = V3DLUA_MOD_HUD;
inline constexpr const char* chat     = V3DLUA_MOD_CHAT;
inline constexpr const char* state    = V3DLUA_MOD_STATE;
inline constexpr const char* timer    = V3DLUA_MOD_TIMER;
inline constexpr const char* parallel = V3DLUA_MOD_PARALLEL;
} // namespace modules

namespace vec3_fields {
inline constexpr const char* metatable = V3DLUA_VEC3_METATABLE;
inline constexpr const char* x         = "x";
inline constexpr const char* y         = "y";
inline constexpr const char* z         = "z";
inline constexpr const char* length    = "length";
inline constexpr const char* normalize = "normalize";
inline constexpr const char* dot       = "dot";
inline constexpr const char* cross     = "cross";
inline constexpr const char* distance  = "distance";
} // namespace vec3_fields

namespace model_fields {
inline constexpr const char* handle      = "handle";
inline constexpr const char* transform   = "transform";
inline constexpr const char* physics     = "physics";
inline constexpr const char* material    = "material";
inline constexpr const char* anim        = "anim";
inline constexpr const char* exists      = "exists";
inline constexpr const char* set_visible = "setVisible";
inline constexpr const char* is_visible  = "isVisible";
inline constexpr const char* spawn       = "spawn";
inline constexpr const char* destroy     = "destroy";
inline constexpr const char* kill        = "kill";
inline constexpr const char* on_tick     = "onTick";
inline constexpr const char* on_interact = "onInteract";
inline constexpr const char* on_enter    = "onEnter";
inline constexpr const char* on_exit     = "onExit";
} // namespace model_fields

namespace transform_methods {
inline constexpr const char* translate    = "translate";
inline constexpr const char* set_position = "setPosition";
inline constexpr const char* get_position = "getPosition";
inline constexpr const char* move         = "move";
inline constexpr const char* rotate       = "rotate";
inline constexpr const char* set_rotation = "setRotation";
inline constexpr const char* get_rotation = "getRotation";
inline constexpr const char* scale        = "scale";
inline constexpr const char* set_scale    = "setScale";
inline constexpr const char* get_scale    = "getScale";
inline constexpr const char* get_forward  = "getForward";
inline constexpr const char* look_at      = "lookAt";
} // namespace transform_methods

namespace physics_methods {
inline constexpr const char* set_enabled   = "setEnabled";
inline constexpr const char* set_simulate  = "setSimulate";
inline constexpr const char* add_impulse   = "addImpulse";
inline constexpr const char* set_velocity  = "setVelocity";
inline constexpr const char* get_velocity  = "getVelocity";
inline constexpr const char* set_collision = "setCollision";
inline constexpr const char* get_collision = "getCollision";
} // namespace physics_methods

namespace material_methods {
inline constexpr const char* set        = "set";
inline constexpr const char* set_scalar = "setScalar";
inline constexpr const char* set_color  = "setColor";
} // namespace material_methods

namespace anim_methods {
inline constexpr const char* play       = "play";
inline constexpr const char* blend      = "blend";
inline constexpr const char* stop       = "stop";
inline constexpr const char* set_rate   = "setRate";
inline constexpr const char* set_weight = "setWeight";
} // namespace anim_methods

namespace player_methods {
inline constexpr const char* get_position          = "getPosition";
inline constexpr const char* set_position          = "setPosition";
inline constexpr const char* teleport              = "teleport";
inline constexpr const char* get_rotation          = "getRotation";
inline constexpr const char* set_rotation          = "setRotation";
inline constexpr const char* get_forward           = "getForward";
inline constexpr const char* get_velocity          = "getVelocity";
inline constexpr const char* add_impulse           = "addImpulse";
inline constexpr const char* get_characters        = "getCharacters";
inline constexpr const char* get_current_character = "getCurrentCharacter";
inline constexpr const char* switch_character      = "switchCharacter";
inline constexpr const char* next_character        = "nextCharacter";
inline constexpr const char* is_switching_allowed  = "isSwitchingAllowed";
} // namespace player_methods

namespace world_methods {
inline constexpr const char* get_time        = "getTime";
inline constexpr const char* get_time_of_day = "getTimeOfDay";
inline constexpr const char* set_time_of_day = "setTimeOfDay";
inline constexpr const char* set_weather     = "setWeather";
inline constexpr const char* set_time_scale  = "setTimeScale";
inline constexpr const char* emit            = "emit";
inline constexpr const char* raycast         = "raycast";
inline constexpr const char* spawn           = "spawn";
inline constexpr const char* destroy         = "destroy";
} // namespace world_methods

namespace raycast_fields {
inline constexpr const char* hit      = "hit";
inline constexpr const char* x        = "x";
inline constexpr const char* y        = "y";
inline constexpr const char* z        = "z";
inline constexpr const char* nx       = "nx";
inline constexpr const char* ny       = "ny";
inline constexpr const char* nz       = "nz";
inline constexpr const char* distance = "distance";
inline constexpr const char* model    = "model";
} // namespace raycast_fields

namespace sound_methods {
inline constexpr const char* play    = "play";
inline constexpr const char* play_2d = "play2D";
} // namespace sound_methods

namespace input_methods {
inline constexpr const char* is_key_down    = "isKeyDown";
inline constexpr const char* is_key_pressed = "isKeyPressed";
} // namespace input_methods

namespace hud_methods {
inline constexpr const char* show_message = "showMessage";
inline constexpr const char* set_text     = "setText";
inline constexpr const char* clear_text   = "clearText";
inline constexpr const char* set_bar      = "setBar";
} // namespace hud_methods

namespace chat_methods {
inline constexpr const char* send      = "send";
inline constexpr const char* broadcast = "broadcast";
} // namespace chat_methods

namespace state_methods {
inline constexpr const char* set_number = "setNumber";
inline constexpr const char* get_number = "getNumber";
inline constexpr const char* set_string = "setString";
inline constexpr const char* get_string = "getString";
inline constexpr const char* set_bool   = "setBool";
inline constexpr const char* get_bool   = "getBool";
inline constexpr const char* has        = "has";
inline constexpr const char* clear      = "clear";
inline constexpr const char* clear_all  = "clearAll";
} // namespace state_methods

namespace timer_methods {
inline constexpr const char* after  = "after";
inline constexpr const char* every  = "every";
inline constexpr const char* cancel = "cancel";
} // namespace timer_methods

class host_interface {
public:
    virtual ~host_interface() = default;

    virtual model_handle find_or_create_model(std::string_view /*glb_name*/, std::string_view /*mesh_name*/) {
        return invalid_model_handle;
    }
    virtual bool model_exists(model_handle /*handle*/) const { return false; }
    virtual bool set_model_visible(model_handle /*handle*/, bool /*visible*/) { return false; }
    virtual bool is_model_visible(model_handle /*handle*/) const { return false; }
    virtual model_handle spawn_model_instance(model_handle /*template_handle*/,
                                              const dvec3& /*position*/,
                                              const dvec3& /*rotation_deg*/,
                                              const dvec3& /*scale*/) {
        return invalid_model_handle;
    }
    virtual bool destroy_model(model_handle /*handle*/) { return false; }

    virtual bool set_model_position(model_handle /*handle*/, const dvec3& /*position*/) { return false; }
    virtual bool move_model(model_handle /*handle*/, const dvec3& /*delta*/) { return false; }
    virtual dvec3 get_model_position(model_handle /*handle*/) const { return dvec3{}; }
    virtual bool set_model_rotation_deg(model_handle /*handle*/, const dvec3& /*pitch_yaw_roll*/) { return false; }
    virtual bool rotate_model_deg(model_handle /*handle*/, const dvec3& /*delta_deg*/) { return false; }
    virtual dvec3 get_model_rotation_deg(model_handle /*handle*/) const { return dvec3{}; }
    virtual bool set_model_scale(model_handle /*handle*/, const dvec3& /*scale*/) { return false; }
    virtual dvec3 get_model_scale(model_handle /*handle*/) const { return dvec3{1.0, 1.0, 1.0}; }
    virtual dvec3 get_model_forward(model_handle /*handle*/) const { return dvec3{1.0, 0.0, 0.0}; }
    virtual bool look_at_model(model_handle /*handle*/, const dvec3& /*target_position*/) { return false; }

    virtual bool set_model_physics(model_handle /*handle*/, bool /*enabled*/) { return false; }
    virtual bool add_model_impulse(model_handle /*handle*/, const dvec3& /*impulse*/) { return false; }
    virtual bool set_model_velocity(model_handle /*handle*/, const dvec3& /*velocity*/) { return false; }
    virtual dvec3 get_model_velocity(model_handle /*handle*/) const { return dvec3{}; }
    virtual bool set_model_collision(model_handle /*handle*/, bool /*enabled*/) { return false; }
    virtual bool get_model_collision(model_handle /*handle*/) const { return false; }

    virtual bool set_model_material(model_handle /*handle*/, std::int32_t /*slot*/, std::string_view /*material_ref*/) {
        return false;
    }
    virtual bool set_model_material_scalar(model_handle /*handle*/,
                                           std::int32_t /*slot*/,
                                           std::string_view /*param_name*/,
                                           float /*value*/) {
        return false;
    }
    virtual bool set_model_material_color(model_handle /*handle*/,
                                          std::int32_t /*slot*/,
                                          std::string_view /*param_name*/,
                                          const color_rgba& /*color*/) {
        return false;
    }

    virtual bool play_model_animation(model_handle /*handle*/,
                                      std::string_view /*anim_name*/,
                                      bool /*loop*/,
                                      float /*rate*/,
                                      float /*blend_time*/ = 0.25f,
                                      float /*weight*/ = 1.0f,
                                      std::int32_t /*layer*/ = 0) {
        return false;
    }
    virtual bool blend_model_animation(model_handle /*handle*/,
                                       std::string_view /*anim_name*/,
                                       float /*weight*/,
                                       float /*blend_time*/,
                                       bool /*loop*/,
                                       float /*rate*/,
                                       std::int32_t /*layer*/) {
        return false;
    }
    virtual bool stop_model_animation(model_handle /*handle*/,
                                      float /*blend_out_time*/ = 0.25f,
                                      std::int32_t /*layer*/ = -1) {
        return false;
    }
    virtual bool set_model_animation_rate(model_handle /*handle*/,
                                          float /*rate*/,
                                          std::int32_t /*layer*/ = 0) {
        return false;
    }
    virtual bool set_model_animation_weight(model_handle /*handle*/,
                                            float /*weight*/,
                                            float /*blend_time*/,
                                            std::int32_t /*layer*/) {
        return false;
    }

    virtual dvec3 get_player_position() const { return dvec3{}; }
    virtual bool set_player_position(const dvec3& /*position*/) { return false; }
    virtual dvec3 get_player_rotation_deg() const { return dvec3{}; }
    virtual bool set_player_rotation_deg(const dvec3& /*pitch_yaw_roll*/) { return false; }
    virtual dvec3 get_player_forward() const { return dvec3{1.0, 0.0, 0.0}; }
    virtual dvec3 get_player_velocity() const { return dvec3{}; }
    virtual bool add_player_impulse(const dvec3& /*impulse*/) { return false; }
    virtual std::vector<player_character_info> get_player_characters() const { return {}; }
    virtual std::string get_current_player_character() const { return {}; }
    virtual bool switch_player_character(std::string_view /*selector*/) { return false; }
    virtual bool switch_next_player_character() { return false; }
    virtual bool is_player_switching_allowed() const { return true; }

    virtual double get_world_time() const { return 0.0; }
    virtual double get_time_of_day() const { return 12.0; }
    virtual bool set_time_of_day(float /*hours*/) { return false; }
    virtual bool set_weather(std::string_view /*weather_name*/, float /*intensity*/) { return false; }
    virtual bool set_time_scale(float /*scale*/) { return false; }
    virtual void emit_event(std::string_view /*event_name*/) {}
    virtual bool raycast(const dvec3& /*origin*/,
                         const dvec3& /*direction*/,
                         double /*max_distance*/,
                         raycast_hit& /*out_hit*/) const {
        return false;
    }
    virtual bool spawn_object(std::string_view /*name*/,
                              std::string_view /*asset_ref*/,
                              const dvec3& /*position*/,
                              const dvec3& /*rotation_deg*/,
                              const dvec3& /*scale*/) {
        return false;
    }
    virtual bool destroy_object(std::string_view /*name*/) { return false; }

    virtual bool play_sound_at(std::string_view /*sound_name*/, const dvec3& /*position*/) { return false; }
    virtual bool play_sound_2d(std::string_view /*sound_name*/, float /*volume*/, float /*pitch*/) { return false; }

    virtual bool is_key_down(std::string_view /*key_name*/) const { return false; }
    virtual bool is_key_pressed(std::string_view /*key_name*/) const { return false; }

    virtual bool show_hud_message(std::string_view /*text*/, float /*duration_seconds*/) { return false; }
    virtual bool set_hud_text(std::string_view /*key*/, std::string_view /*text*/) { return false; }
    virtual bool clear_hud_text(std::string_view /*key*/) { return false; }
    virtual bool set_hud_bar(std::string_view /*key*/, float /*value*/, float /*max_value*/, std::string_view /*label*/) {
        return false;
    }
    virtual bool send_chat_message(std::string_view /*text*/) { return false; }

    virtual bool set_state_number(std::string_view /*key*/, double /*value*/) { return false; }
    virtual double get_state_number(std::string_view /*key*/, double default_value) const { return default_value; }
    virtual bool set_state_string(std::string_view /*key*/, std::string_view /*value*/) { return false; }
    virtual std::string get_state_string(std::string_view /*key*/, std::string_view default_value) const {
        return std::string(default_value);
    }
    virtual bool set_state_bool(std::string_view /*key*/, bool /*value*/) { return false; }
    virtual bool get_state_bool(std::string_view /*key*/, bool default_value) const { return default_value; }
    virtual bool has_state_key(std::string_view /*key*/) const { return false; }
    virtual bool clear_state_key(std::string_view /*key*/) { return false; }
    virtual void clear_all_state() {}

    virtual void log_message(std::string_view /*message*/) {}
    virtual bool is_print_to_chat_enabled() const { return true; }
    virtual bool set_print_to_chat_enabled(bool /*enabled*/) { return false; }


    // ---- Safe module loader for require() ----
    virtual bool load_module_source(std::string_view /*module_name*/,
                                    std::string& /*out_bytes*/,
                                    bool& /*out_is_bytecode*/,
                                    std::string& /*out_chunk_name*/) const {
        return false;
    }

    // ---- Extended Player APIs ----
    virtual bool is_player_paused() const { return false; }
    virtual bool set_player_paused(bool /*paused*/) { return false; }
    virtual float get_player_health() const { return 100.0f; }
    virtual bool set_player_health(float /*health*/) { return false; }
    virtual float get_player_max_health() const { return 100.0f; }
    virtual bool set_player_max_health(float /*max_health*/) { return false; }
    virtual bool heal_player(float /*amount*/) { return false; }
    virtual bool damage_player(float /*amount*/) { return false; }
    virtual bool kill_player() { return false; }
    virtual bool respawn_player() { return false; }
    virtual float get_player_mass() const { return 80.0f; }
    virtual bool set_player_mass(float /*mass_kg*/) { return false; }
    virtual float get_player_strength() const { return 1.0f; }
    virtual bool set_player_strength(float /*strength*/) { return false; }
    virtual float get_player_speed() const { return 0.0f; }
    virtual bool is_player_crouching() const { return false; }
    virtual bool is_player_sprinting() const { return false; }
    virtual bool is_player_swimming() const { return false; }
    virtual bool is_player_grounded() const { return true; }
    virtual bool is_player_in_vehicle() const { return false; }
    virtual bool is_player_ragdoll() const { return false; }
    virtual bool is_player_flying() const { return false; }
    virtual std::string get_player_game_mode() const { return "Default"; }
    virtual bool set_player_game_mode(std::string_view /*mode*/) { return false; }
    virtual double get_player_status(std::string_view /*key*/, double default_value) const { return default_value; }
    virtual bool set_player_status(std::string_view /*key*/, double /*value*/) { return false; }
    virtual bool has_player_status(std::string_view /*key*/) const { return false; }
    virtual bool remove_player_status(std::string_view /*key*/) { return false; }

    // ---- Extended World APIs ----
    virtual bool is_world_paused() const { return false; }
    virtual bool set_world_paused(bool /*paused*/) { return false; }
    virtual std::string get_world_name() const { return {}; }
    virtual double get_world_gravity() const { return -980.0; }
    virtual bool is_ocean_enabled() const { return false; }
    virtual double get_ocean_height() const { return 0.0; }
    virtual std::string get_weather_name() const { return "Clear"; }
    virtual float get_weather_intensity() const { return 0.0f; }
    virtual float get_time_scale() const { return 1.0f; }
    virtual double get_delta_time() const { return 0.0; }
    virtual double get_fps() const { return 0.0; }
    virtual bool is_multiplayer() const { return false; }
    virtual std::int32_t get_player_count() const { return 1; }
    virtual std::vector<model_handle> get_all_model_handles() const { return {}; }

    // ---- Parallel batch APIs ----
    virtual std::int32_t get_parallel_thread_count() const { return 1; }
    virtual void raycast_batch(const std::vector<dvec3>& /*origins*/,
                               const std::vector<dvec3>& /*directions*/,
                               double /*max_distance*/,
                               std::vector<raycast_hit>& out_hits) const {
        out_hits.clear();
    }
    virtual void distance_batch(const std::vector<dvec3>& /*positions*/,
                                const dvec3& /*origin*/,
                                std::vector<double>& out_distances) const {
        out_distances.clear();
    }

    // ---- Per-model delta time (`model.dt`) ----
    virtual double get_model_delta_time(model_handle /*handle*/) const { return get_delta_time(); }

    // ---- Global & Instance Tags ----
    virtual bool add_instance_tag(model_handle /*handle*/, std::string_view /*tag*/) { return false; }
    virtual bool remove_instance_tag(model_handle /*handle*/, std::string_view /*tag*/) { return false; }
    virtual bool has_instance_tag(model_handle /*handle*/, std::string_view /*tag*/) const { return false; }
    virtual std::vector<std::string> get_instance_tags(model_handle /*handle*/) const { return {}; }
    virtual std::vector<model_handle> find_models_by_instance_tag(std::string_view /*tag*/) const { return {}; }
    virtual bool has_global_tag(model_handle /*handle*/, std::string_view /*tag*/) const { return false; }
    virtual std::vector<std::string> get_global_tags(model_handle /*handle*/) const { return {}; }
    virtual std::vector<model_handle> find_models_by_global_tag(std::string_view /*tag*/) const { return {}; }
    virtual std::vector<model_handle> find_models_by_tag(std::string_view /*tag*/) const { return {}; }

    virtual std::vector<tagged_surface_info> tag_get_surfaces(std::string_view /*tag*/,
                                                              const dvec3& /*near_pos*/,
                                                              double /*max_radius_cm*/,
                                                              std::size_t /*max_count*/) const {
        return {};
    }

    // ---- AI Navigation (NavMesh) ----
    virtual bool nav_move_to(model_handle /*handle*/, const dvec3& /*target*/, float /*speed_cm_s*/,
                             float /*acceptance_radius_cm*/) { return false; }
    virtual bool nav_stop(model_handle /*handle*/) { return false; }
    virtual bool nav_is_moving(model_handle /*handle*/) const { return false; }
    virtual bool nav_find_path(const dvec3& /*from*/, const dvec3& /*to*/,
                               std::vector<dvec3>& out_points) const {
        out_points.clear();
        return false;
    }

    // ---- AI / Neural Inference (Weights, Encoder/Decoder, Hardware Acceleration) ----
    virtual std::vector<std::string> ai_list_models() const { return {}; }
    virtual std::string ai_backend_info() const { return "CPU_SIMD"; }
    virtual ai_model_handle ai_load_model(std::string_view /*model_name*/, std::string_view /*accel_hint*/) {
        return invalid_ai_model_handle;
    }
    virtual bool ai_unload_model(ai_model_handle /*handle*/) { return false; }
    virtual bool ai_infer(ai_model_handle /*handle*/, const std::vector<float>& /*input*/,
                          std::vector<float>& out_output) {
        out_output.clear();
        return false;
    }
    virtual bool ai_encode(ai_model_handle /*handle*/, const std::vector<float>& /*input*/,
                           std::vector<float>& out_latent) {
        out_latent.clear();
        return false;
    }
    virtual bool ai_decode(ai_model_handle /*handle*/, const std::vector<float>& /*latent*/,
                           std::vector<float>& out_output) {
        out_output.clear();
        return false;
    }

    // ---- Standalone Game APIs (Camera, Storage, Physics Overlap, System Control) ----
    virtual dvec3 camera_get_position() const { return {}; }
    virtual dvec3 camera_get_rotation_deg() const { return {}; }
    virtual float camera_get_fov() const { return 90.0f; }
    virtual bool camera_set_fov(float /*fov_deg*/) { return false; }
    virtual bool camera_shake(float /*intensity*/, float /*duration_sec*/) { return false; }
    virtual bool storage_set_string(std::string_view /*key*/, std::string_view /*value*/) { return false; }
    virtual std::string storage_get_string(std::string_view /*key*/, std::string_view default_value) const {
        return std::string(default_value);
    }
    virtual bool storage_has_key(std::string_view /*key*/) const { return false; }
    virtual bool storage_delete_key(std::string_view /*key*/) { return false; }
    virtual std::vector<model_handle> physics_overlap_sphere(const dvec3& /*center*/, double /*radius_cm*/) const {
        return {};
    }
    virtual bool system_quit_world() { return false; }
    virtual bool system_load_world(std::string_view /*world_name*/) { return false; }

    // ---- Blend shape / morph target (expression) controls ----
    virtual bool set_model_blend_shape(model_handle /*handle*/, std::string_view /*morph_name*/, float /*weight*/, float /*duration_sec*/) { return false; }
    virtual float get_model_blend_shape(model_handle /*handle*/, std::string_view /*morph_name*/) const { return 0.0f; }
    virtual std::vector<std::string> list_model_blend_shapes(model_handle /*handle*/) const { return {}; }
    virtual bool clear_model_blend_shapes(model_handle /*handle*/, float /*duration_sec*/) { return false; }
    virtual bool trigger_model_blend_shape_event(model_handle /*handle*/, std::string_view /*event_name*/, float /*duration_sec*/) { return false; }
    virtual bool set_player_blend_shape(std::string_view /*morph_name*/, float /*weight*/, float /*duration_sec*/) { return false; }
    virtual float get_player_blend_shape(std::string_view /*morph_name*/) const { return 0.0f; }
    virtual std::vector<std::string> list_player_blend_shapes() const { return {}; }
    virtual bool clear_player_blend_shapes(float /*duration_sec*/) { return false; }
    virtual bool trigger_player_blend_shape_event(std::string_view /*event_name*/, float /*duration_sec*/) { return false; }
};

inline const std::vector<api_entry_spec>& standard_api_catalog() {
    static const std::vector<api_entry_spec> catalog = []() {
        size_t count = 0;
        const v3dlua_api_entry_spec* entries = ::v3dlua_standard_api_catalog(&count);
        std::vector<api_entry_spec> out;
        out.reserve(count);
        for (size_t i = 0; i < count; ++i) {
            out.push_back({entries[i].module_name, entries[i].name, entries[i].signature, entries[i].summary});
        }
        return out;
    }();
    return catalog;
}

} // namespace lua_api

} // namespace v3d

#endif /* __cplusplus */

#endif /* V3DLUA_H_INCLUDED */
