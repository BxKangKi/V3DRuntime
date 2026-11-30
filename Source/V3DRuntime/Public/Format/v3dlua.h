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
 * V3D Lua ("v3dlua.h") - Portable Lua 5.5 Compatibility & Standard Scripting API Contract.
 * Pure C11 core API + optional C++17 inline facade (depends only on v3d.h; optional Lua C API
 * helpers activate automatically when Lua headers are included prior to v3dlua.h).
 */

#ifndef V3DLUA_H_INCLUDED
#define V3DLUA_H_INCLUDED

#include "v3d.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 1. Portable Lua 5.5 Standard API Contract (C11 ABI)
 * ============================================================================ */

#define V3DLUA_SPEC_VERSION           2u
#define V3DLUA_TARGET_LUA_VERSION_NUM 505
#define V3DLUA_INVALID_MODEL_HANDLE   0u
#define V3DLUA_SYSTEM_MODEL_HANDLE    0xFFFFFFFEu

typedef uint32_t v3dlua_model_handle;

typedef enum v3dlua_model_callback_kind {
    V3DLUA_CB_TICK     = 0,
    V3DLUA_CB_INTERACT = 1,
    V3DLUA_CB_ENTER    = 2,
    V3DLUA_CB_EXIT     = 3,
    V3DLUA_CB_START    = 4,
    V3DLUA_CB_DESTROY  = 5
} v3dlua_model_callback_kind;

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

/* Portable double-precision 3D vector math helpers for Lua vec3 bindings. */
V3D_API double v3dlua_vec3_length(v3d_dvec3 v);
V3D_API v3d_dvec3 v3dlua_vec3_normalize(v3d_dvec3 v);
V3D_API double v3dlua_vec3_dot(v3d_dvec3 a, v3d_dvec3 b);
V3D_API v3d_dvec3 v3dlua_vec3_cross(v3d_dvec3 a, v3d_dvec3 b);
V3D_API double v3dlua_vec3_distance(v3d_dvec3 a, v3d_dvec3 b);

/* Machine-readable catalog of the standard V3D Lua API. */
V3D_API const v3dlua_api_entry_spec* v3dlua_standard_api_catalog(size_t* out_count);

/* ============================================================================
 * 2. Optional Lua 5.5 C-API Compatibility Helpers (Active when LUA_VERSION_NUM is defined)
 * ============================================================================ */

#if defined(LUA_VERSION_NUM)

#include <stdlib.h>
#include <string.h>

#if defined(LUA_GLIBK)
static inline void v3dlua_open_safe_libs(lua_State* L) {
    if (!L) return;
#if LUA_VERSION_NUM < 505
#  error "v3dlua.h requires Lua 5.5 or newer"
#endif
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
                                           const v3d_lua_script_asset* asset,
                                           const char* fallback_chunk_name) {
    if (!L || !asset) return LUA_ERRRUN;
    const bool has_bc = asset->bytecode.data && asset->bytecode.size > 0 &&
        asset->kind == V3D_LUA_PAYLOAD_BYTECODE;
    if (!has_bc) {
        lua_pushliteral(L, "v3d_lua_script_asset does not contain compiled Lua 5.5 bytecode");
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
 * 3. Optional C++17 Inline Facade (Delegates to v3dlua.c)
 * ============================================================================ */

namespace v3d {

namespace lua_api {

inline constexpr std::uint32_t spec_version = V3DLUA_SPEC_VERSION;

using model_handle = std::uint32_t;
inline constexpr model_handle invalid_model_handle = V3DLUA_INVALID_MODEL_HANDLE;
inline constexpr model_handle system_model_handle  = V3DLUA_SYSTEM_MODEL_HANDLE;

enum class model_callback_kind : std::uint8_t {
    tick     = V3DLUA_CB_TICK,
    interact = V3DLUA_CB_INTERACT,
    enter    = V3DLUA_CB_ENTER,
    exit     = V3DLUA_CB_EXIT,
    start    = V3DLUA_CB_START,
    destroy  = V3DLUA_CB_DESTROY,
};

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
inline constexpr const char* player = V3DLUA_MOD_PLAYER;
inline constexpr const char* world  = V3DLUA_MOD_WORLD;
inline constexpr const char* sound  = V3DLUA_MOD_SOUND;
inline constexpr const char* input  = V3DLUA_MOD_INPUT;
inline constexpr const char* hud    = V3DLUA_MOD_HUD;
inline constexpr const char* chat   = V3DLUA_MOD_CHAT;
inline constexpr const char* state  = V3DLUA_MOD_STATE;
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
inline constexpr const char* play     = "play";
inline constexpr const char* stop     = "stop";
inline constexpr const char* set_rate = "setRate";
} // namespace anim_methods

namespace player_methods {
inline constexpr const char* get_position = "getPosition";
inline constexpr const char* set_position = "setPosition";
inline constexpr const char* teleport     = "teleport";
inline constexpr const char* get_rotation = "getRotation";
inline constexpr const char* set_rotation = "setRotation";
inline constexpr const char* get_forward  = "getForward";
inline constexpr const char* get_velocity = "getVelocity";
inline constexpr const char* add_impulse  = "addImpulse";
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
                                      float /*rate*/) {
        return false;
    }
    virtual bool stop_model_animation(model_handle /*handle*/) { return false; }
    virtual bool set_model_animation_rate(model_handle /*handle*/, float /*rate*/) { return false; }

    virtual dvec3 get_player_position() const { return dvec3{}; }
    virtual bool set_player_position(const dvec3& /*position*/) { return false; }
    virtual dvec3 get_player_rotation_deg() const { return dvec3{}; }
    virtual bool set_player_rotation_deg(const dvec3& /*pitch_yaw_roll*/) { return false; }
    virtual dvec3 get_player_forward() const { return dvec3{1.0, 0.0, 0.0}; }
    virtual dvec3 get_player_velocity() const { return dvec3{}; }
    virtual bool add_player_impulse(const dvec3& /*impulse*/) { return false; }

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

    // ---- System model (always-alive meshless global model, no transform, non-deletable) ----
    virtual model_handle get_system_model_handle() const { return system_model_handle; }
    virtual bool is_system_model(model_handle handle) const { return handle == system_model_handle; }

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

namespace lua_compat {

inline constexpr int target_lua_version_num = V3DLUA_TARGET_LUA_VERSION_NUM;

#if defined(LUA_VERSION_NUM)

#if defined(LUA_GLIBK)
inline void open_safe_libs(lua_State* L) {
    ::v3dlua_open_safe_libs(L);
}
#endif

inline int load_script_asset(lua_State* L,
                             const lua_script_asset& asset,
                             const char* fallback_chunk_name = "=v3d_script") {
    const v3d_lua_script_asset ca = c_bridge::to_c_lua_asset(asset);
    return ::v3dlua_load_script_asset(L, &ca, fallback_chunk_name);
}

#endif /* defined(LUA_VERSION_NUM) */

} // namespace lua_compat

} // namespace v3d

#endif /* __cplusplus */

#endif /* V3DLUA_H_INCLUDED */
