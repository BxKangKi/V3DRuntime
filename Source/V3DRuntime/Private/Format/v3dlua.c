/*
 * Copyright (c) 2026 BxKangKi. SPDX-License-Identifier: MIT
 *
 * V3D Lua ("v3dlua.c") - Lua 5.5 Script Asset Codec, Metadata TLV Helpers,
 * Standard API Catalog, & Vector Math Implementation (Pure C11).
 */

#ifndef V3D_BUILDING_CORE
#  define V3D_BUILDING_CORE 1
#endif
#include "v3dlua.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void v3dlua_set_err(char* err_buf, size_t err_cap, const char* msg) {
    if (!err_buf || err_cap == 0) return;
    if (!msg) { err_buf[0] = '\0'; return; }
    snprintf(err_buf, err_cap, "%s", msg);
}

static bool v3dlua_fail(char* err_buf, size_t err_cap, const char* msg) {
    v3dlua_set_err(err_buf, err_cap, msg);
    return false;
}

static void v3dlua_put_u32(uint8_t* dst, uint32_t v) {
    dst[0] = (uint8_t)(v & 0xFFu);
    dst[1] = (uint8_t)((v >> 8) & 0xFFu);
    dst[2] = (uint8_t)((v >> 16) & 0xFFu);
    dst[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static uint32_t v3dlua_get_u32(const uint8_t* src) {
    return (uint32_t)src[0] |
           ((uint32_t)src[1] << 8) |
           ((uint32_t)src[2] << 16) |
           ((uint32_t)src[3] << 24);
}

void v3dlua_free_script_asset(v3dlua_script_asset* asset) {
    if (!asset) return;
    v3d_free_str(&asset->name);
    v3d_free_bytes(&asset->bytecode);
    memset(asset, 0, sizeof(*asset));
}

bool v3dlua_is_bytecode_signature(const uint8_t* data, size_t size) {
    return data != NULL && size >= 4u &&
           data[0] == 0x1Bu && data[1] == 'L' && data[2] == 'u' && data[3] == 'a';
}

static bool v3dlua_valid_chunk_header(const uint8_t* data, size_t size) {
    static const uint8_t prefix[] = {0x1b, 'L', 'u', 'a', 0x55, 0, 0x19, 0x93, 13, 10, 26, 10};
    return data && size >= sizeof(prefix) && memcmp(data, prefix, sizeof(prefix)) == 0;
}

static bool v3dlua_valid_chunk_name(const char* data, size_t len) {
    return !len || (len <= V3D_MAX_NAME_BYTES && data && !memchr(data, 0, len) && v3d_utf8_valid(data, len));
}

bool v3dlua_encode_script_asset(const v3dlua_script_asset* asset,
                                v3d_bytes* out,
                                char* err_buf, size_t err_cap) {
    if (!asset || !out) return v3dlua_fail(err_buf, err_cap, "Invalid arguments");
    memset(out, 0, sizeof(*out));

    if (asset->kind != V3DLUA_PAYLOAD_BYTECODE) {
        return v3dlua_fail(err_buf, err_cap, "Lua script asset must contain compiled bytecode");
    }
    if ((asset->flags & ~V3DLUA_FLAG_VALID_MASK) != 0u) {
        return v3dlua_fail(err_buf, err_cap, "Invalid Lua script flags");
    }
    if (!v3dlua_valid_chunk_name(asset->name.data, asset->name.size)) {
        return v3dlua_fail(err_buf, err_cap, "Invalid Lua script name");
    }
    if (!asset->bytecode.data || asset->bytecode.size == 0 || asset->bytecode.size > V3D_MAX_MEMBER_BYTES) {
        return v3dlua_fail(err_buf, err_cap, "Lua script bytecode is empty or exceeds limit");
    }
    if (!v3dlua_valid_chunk_header(asset->bytecode.data, asset->bytecode.size)) {
        return v3dlua_fail(err_buf, err_cap, "Lua script payload does not start with Lua bytecode signature");
    }

    if (asset->lua_version_num != V3DLUA_TARGET_LUA_VERSION_NUM)
        return v3dlua_fail(err_buf, err_cap, "Expected Lua 5.5 bytecode");

    /* Layout:
     *   [0..3]   magic   (V3DLUA_MAGIC_SCRIPT = "LUAC")
     *   [4..7]   version (V3DLUA_SPEC_VERSION = 1)
     *   [8..11]  lua_version_num (505)
     *   [12..15] flags
     *   [16]     kind (V3DLUA_PAYLOAD_BYTECODE)
     *   [17..19] reserved (0)
     *   [20..23] name_len
     *   [24..27] bytecode_len
     *   [28..]   name bytes + bytecode bytes
     */
    const size_t header_size = 28u;
    if (asset->name.size > SIZE_MAX - header_size ||
        asset->bytecode.size > SIZE_MAX - header_size - asset->name.size) {
        return v3dlua_fail(err_buf, err_cap, "Lua script size overflow");
    }
    const size_t total = header_size + asset->name.size + asset->bytecode.size;
    if (total > V3D_LIMIT_MAX_SCRIPT_BYTES)
        return v3dlua_fail(err_buf, err_cap, "LUAC frame exceeds 2 MiB");
    uint8_t* buf = (uint8_t*)malloc(total);
    if (!buf) return v3dlua_fail(err_buf, err_cap, "Out of memory");

    v3dlua_put_u32(buf + 0, V3DLUA_MAGIC_SCRIPT);
    v3dlua_put_u32(buf + 4, V3DLUA_SPEC_VERSION);
    v3dlua_put_u32(buf + 8, V3DLUA_TARGET_LUA_VERSION_NUM);
    v3dlua_put_u32(buf + 12, asset->flags);
    buf[16] = asset->kind;
    buf[17] = 0; buf[18] = 0; buf[19] = 0;
    v3dlua_put_u32(buf + 20, (uint32_t)asset->name.size);
    v3dlua_put_u32(buf + 24, (uint32_t)asset->bytecode.size);
    if (asset->name.size > 0) {
        memcpy(buf + header_size, asset->name.data, asset->name.size);
    }
    memcpy(buf + header_size + asset->name.size, asset->bytecode.data, asset->bytecode.size);

    out->data = buf;
    out->size = total;
    out->capacity = total;
    v3dlua_set_err(err_buf, err_cap, "");
    return true;
}

bool v3dlua_view_script_asset(const uint8_t* data, size_t size,
                               v3dlua_script_view* out, char* err_buf, size_t err_cap) {
    if (!out) return v3dlua_fail(err_buf, err_cap, "Null Lua script view");
    memset(out, 0, sizeof(*out));
    if (!data || size < 28u || size > V3D_LIMIT_MAX_SCRIPT_BYTES)
        return v3dlua_fail(err_buf, err_cap, "Invalid LUAC frame length");

    const uint32_t magic = v3dlua_get_u32(data + 0);
    if (magic != V3DLUA_MAGIC_SCRIPT) {
        return v3dlua_fail(err_buf, err_cap, "Invalid Lua script magic");
    }
    const uint32_t ver = v3dlua_get_u32(data + 4);
    if (ver != V3DLUA_SPEC_VERSION) {
        return v3dlua_fail(err_buf, err_cap, "Unsupported Lua script spec version");
    }
    if (v3dlua_get_u32(data + 8) != V3DLUA_TARGET_LUA_VERSION_NUM)
        return v3dlua_fail(err_buf, err_cap, "Expected Lua version 505");
    const uint32_t flags = v3dlua_get_u32(data + 12);
    if ((flags & ~V3DLUA_FLAG_VALID_MASK) != 0u) {
        return v3dlua_fail(err_buf, err_cap, "Invalid Lua script flags");
    }
    const uint8_t kind = data[16];
    if (kind != V3DLUA_PAYLOAD_BYTECODE) {
        return v3dlua_fail(err_buf, err_cap, "Unsupported Lua script payload kind");
    }
    if (data[17] != 0 || data[18] != 0 || data[19] != 0) {
        return v3dlua_fail(err_buf, err_cap, "Non-zero reserved bytes in Lua script header");
    }
    const uint32_t name_len = v3dlua_get_u32(data + 20);
    const uint32_t bc_len = v3dlua_get_u32(data + 24);
    if (name_len > V3D_MAX_NAME_BYTES || bc_len == 0 || bc_len > V3D_MAX_MEMBER_BYTES) {
        return v3dlua_fail(err_buf, err_cap, "Invalid Lua script name or bytecode length");
    }
    if ((uint64_t)28u + (uint64_t)name_len + (uint64_t)bc_len != (uint64_t)size) {
        return v3dlua_fail(err_buf, err_cap, "Lua script payload size mismatch");
    }

    const uint8_t* name_ptr = data + 28u;
    const uint8_t* bc_ptr = name_ptr + name_len;
    if (!v3dlua_valid_chunk_header(bc_ptr, bc_len) || !v3dlua_valid_chunk_name((const char*)name_ptr, name_len))
        return v3dlua_fail(err_buf, err_cap, "Invalid Lua 5.5 chunk header or name");
    out->name = name_ptr;
    out->name_size = name_len;
    out->bytecode = bc_ptr;
    out->bytecode_size = bc_len;
    out->flags = flags;
    v3dlua_set_err(err_buf, err_cap, "");
    return true;
}

bool v3dlua_decode_script_asset(const uint8_t* data, size_t size, v3dlua_script_asset* out,
                                char* err_buf, size_t err_cap) {
    if (!out) return v3dlua_fail(err_buf, err_cap, "Null Lua script asset");
    memset(out, 0, sizeof(*out));
    v3dlua_script_view view;
    if (!v3dlua_view_script_asset(data, size, &view, err_buf, err_cap)) return false;
    const size_t name_len = view.name_size, bc_len = view.bytecode_size;
    if (name_len > 0) {
        char* s = (char*)malloc((size_t)name_len + 1u);
        if (!s) return v3dlua_fail(err_buf, err_cap, "Out of memory");
        memcpy(s, view.name, name_len);
        s[name_len] = '\0';
        out->name.data = s;
        out->name.size = name_len;
    }

    uint8_t* bc = (uint8_t*)malloc(bc_len);
    if (!bc) {
        v3dlua_free_script_asset(out);
        return v3dlua_fail(err_buf, err_cap, "Out of memory");
    }
    memcpy(bc, view.bytecode, bc_len);
    out->bytecode.data = bc;
    out->bytecode.size = bc_len;
    out->bytecode.capacity = bc_len;
    out->lua_version_num = V3DLUA_TARGET_LUA_VERSION_NUM;
    out->flags = view.flags;
    out->kind = V3DLUA_PAYLOAD_BYTECODE;

    v3dlua_set_err(err_buf, err_cap, "");
    return true;
}

bool v3dlua_make_script_member_name(const char* script_name,
                                    char* out_buf, size_t out_cap) {
    if (!script_name || !out_buf || out_cap == 0) return false;
    const size_t len = strlen(script_name);
    if (!len || len > V3D_MAX_NAME_BYTES) return false;
    char clean[V3D_MAX_NAME_BYTES + 1u];
    size_t n = len;
    for (size_t i = 0; i < len; ++i) clean[i] = script_name[i] == '\\' ? '/' : script_name[i];
    clean[len] = 0;
    if (!v3d_safe_member_name(clean, len)) return false;

    /* Strip optional leading "scripts/" and trailing ".lua" or ".luac". */
    const char* body = clean;
    if (n >= 8u && strncmp(body, "scripts/", 8u) == 0) {
        body += 8u;
        n -= 8u;
    }
    if (n >= 5u && strcmp(body + n - 5u, ".luac") == 0) {
        n -= 5u;
    } else if (n >= 4u && strcmp(body + n - 4u, ".lua") == 0) {
        n -= 4u;
    }
    if (!n || n + 13u >= out_cap || n + 13u > V3D_MAX_NAME_BYTES || !v3d_safe_member_name(body, n))
        return false;
    const int written = snprintf(out_buf, out_cap, "scripts/%.*s.luac", (int)n, body);
    return written > 0 && (size_t)written < out_cap;
}

const v3d_bytes* v3dlua_metadata_find_script(const v3d_model_metadata* meta) {
    if (!meta || !meta->extensions || meta->extension_count == 0) return NULL;
    for (size_t i = 0; i < meta->extension_count; ++i) {
        if (meta->extensions[i].tag == V3DLUA_EXT_TAG_SCRIPT &&
            meta->extensions[i].payload.data && meta->extensions[i].payload.size > 0) {
            return &meta->extensions[i].payload;
        }
    }
    return NULL;
}

void v3dlua_metadata_clear_script(v3d_model_metadata* meta) {
    if (!meta || !meta->extensions || meta->extension_count == 0) return;
    for (size_t i = 0; i < meta->extension_count; ++i) {
        if (meta->extensions[i].tag == V3DLUA_EXT_TAG_SCRIPT) {
            v3d_free_bytes(&meta->extensions[i].payload);
            for (size_t j = i + 1u; j < meta->extension_count; ++j) {
                meta->extensions[j - 1u] = meta->extensions[j];
            }
            if (--meta->extension_count == 0) {
                free(meta->extensions);
                meta->extensions = NULL;
            } else {
                memset(&meta->extensions[meta->extension_count], 0, sizeof(*meta->extensions));
            }
            return;
        }
    }
}

bool v3dlua_metadata_set_script(v3d_model_metadata* meta,
                                const uint8_t* data, size_t size) {
    if (!meta || (meta->extension_count && !meta->extensions) ||
        meta->extension_count > V3D_LIMIT_MAX_EXTENSIONS || (!data && size)) return false;
    if (!size) {
        v3dlua_metadata_clear_script(meta);
        return true;
    }
    v3dlua_script_view view;
    if (!v3dlua_view_script_asset(data, size, &view, NULL, 0)) return false;
    uint8_t* copy = (uint8_t*)malloc(size);
    if (!copy) return false;
    memcpy(copy, data, size);

    for (size_t i = 0; i < meta->extension_count; ++i) {
        if (meta->extensions[i].tag == V3DLUA_EXT_TAG_SCRIPT) {
            v3d_free_bytes(&meta->extensions[i].payload);
            meta->extensions[i].payload.data = copy;
            meta->extensions[i].payload.size = size;
            meta->extensions[i].payload.capacity = size;
            return true;
        }
    }

    if (meta->extension_count == V3D_LIMIT_MAX_EXTENSIONS) { free(copy); return false; }
    const size_t next_count = meta->extension_count + 1u;
    v3d_extension_entry* grown = (v3d_extension_entry*)realloc(
        meta->extensions, next_count * sizeof(v3d_extension_entry));
    if (!grown) {
        free(copy);
        return false;
    }
    meta->extensions = grown;
    meta->extensions[meta->extension_count].tag = V3DLUA_EXT_TAG_SCRIPT;
    meta->extensions[meta->extension_count].payload.data = copy;
    meta->extensions[meta->extension_count].payload.size = size;
    meta->extensions[meta->extension_count].payload.capacity = size;
    meta->extension_count = next_count;
    return true;
}

bool v3dlua_archive_reader_read_script(const v3dx_archive_reader* reader,
                                       const v3d_range* member,
                                       v3dlua_script_asset* out,
                                       char* err_buf, size_t err_cap) {
    if (!reader || !member || !out) return v3dlua_fail(err_buf, err_cap, "Invalid arguments");
    v3d_bytes raw = {0};
    if (!v3dx_archive_reader_read_member(reader, member, &raw, err_buf, err_cap)) {
        return false;
    }
    const bool ok = v3dlua_decode_script_asset(raw.data, raw.size, out, err_buf, err_cap);
    v3d_free_bytes(&raw);
    return ok;
}

bool v3dlua_archive_writer_add_script(v3dx_archive_writer* writer,
                                      const char* member_name,
                                      const v3dlua_script_asset* asset,
                                      v3d_range* out,
                                      char* err_buf, size_t err_cap) {
    if (!writer || !member_name || !asset || !out) return v3dlua_fail(err_buf, err_cap, "Invalid arguments");
    v3d_bytes enc = {0};
    if (!v3dlua_encode_script_asset(asset, &enc, err_buf, err_cap)) return false;
    const bool ok = v3dx_archive_writer_add_member(writer, member_name, enc.data, enc.size,
                                                   out, err_buf, err_cap);
    v3d_free_bytes(&enc);
    return ok;
}

/* ============================================================================
 * Vector Math & Standard API Catalog
 * ============================================================================ */

double v3dlua_vec3_length(v3d_dvec3 v) {
    return sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
}

v3d_dvec3 v3dlua_vec3_normalize(v3d_dvec3 v) {
    const double len = v3dlua_vec3_length(v);
    if (!(len > 1e-12)) {
        const v3d_dvec3 zero = {0.0, 0.0, 0.0};
        return zero;
    }
    const double inv = 1.0 / len;
    const v3d_dvec3 res = {v.x * inv, v.y * inv, v.z * inv};
    return res;
}

double v3dlua_vec3_dot(v3d_dvec3 a, v3d_dvec3 b) {
    return a.x * b.x + a.y * b.y + a.z * b.z;
}

v3d_dvec3 v3dlua_vec3_cross(v3d_dvec3 a, v3d_dvec3 b) {
    const v3d_dvec3 res = {
        a.y * b.z - a.z * b.y,
        a.z * b.x - a.x * b.z,
        a.x * b.y - a.y * b.x
    };
    return res;
}

double v3dlua_vec3_distance(v3d_dvec3 a, v3d_dvec3 b) {
    const double dx = a.x - b.x;
    const double dy = a.y - b.y;
    const double dz = a.z - b.z;
    return sqrt(dx * dx + dy * dy + dz * dz);
}

const v3dlua_api_entry_spec* v3dlua_standard_api_catalog(size_t* out_count) {
    static const v3dlua_api_entry_spec catalog[] = {
        {"", V3DLUA_GLOBAL_MODEL, "model(glbName, meshName) -> Model|nil", "Find or bind a V3D model handle by GLB and mesh name"},
        {"", V3DLUA_GLOBAL_VEC3, "vec3(x, y, z) -> Vec3", "Construct a 3D vector with arithmetic and math methods"},
        {"", V3DLUA_GLOBAL_EXPOSE, "expose(name, fn)", "Expose a Lua function for command or external invocation"},
        {"model", "Start", "function Model:Start()", "Lifecycle method called when a returned model starts"},
        {"model", "Tick", "function Model:Tick(dt)", "Lifecycle method called each frame on a returned model"},
        {"model", "Destroy", "function Model:Destroy()", "Lifecycle method called when a returned model is destroyed"},
        {"model", "dt", "m.dt", "Per-model delta time in seconds for the current frame"},
        {"system", "main", "system.main()", "Returns the main lifecycle controller (awake, start, tick, destroy, exit)"},
        {"system", "dt", "system.dt", "Global game delta time in seconds for the current frame"},
        {"system", "awake", "sys.awake(fn)", "Registers a callback fired when the system controller is created"},
        {"system", "start", "sys.start(fn)", "Registers a callback fired when world loading fully completes"},
        {"system", "tick", "sys.tick(fn)", "Registers a callback fired every tick"},
        {"system", "destroy", "sys.destroy(fn)", "Registers a callback fired before world shutdown begins"},
        {"system", "exit", "sys.exit(fn)", "Registers a callback fired when the world has completely exited"},
        {"system", "quit", "system.quit()", "Requests exiting the active world back to the menu"},
        {"system", "load_world", "system.load_world(name)", "Requests loading another published world"},
        {"tag", "add", "tag.add(model, tag)", "Attaches an instance tag to a runtime model instance"},
        {"tag", "remove", "tag.remove(model, tag)", "Removes an instance tag from a runtime model instance"},
        {"tag", "has", "tag.has(model, tag)", "Checks whether a model has a global or instance tag"},
        {"tag", "list", "tag.list(model)", "Returns all instance and global tags on a model"},
        {"tag", "find", "tag.find(tag)", "Finds all runtime model instances matching a global or instance tag"},
        {"tag", "getSurfaces", "tag.getSurfaces(tag[, nearPos, maxRadius, maxCount])", "Lists world-space surfaces carrying a user-defined tag"},
        {"nav", "moveTo", "nav.moveTo(model, pos[, speed, acceptanceRadius])", "Moves a model along Unreal NavMesh toward a target"},
        {"nav", "stop", "nav.stop(model)", "Stops active NavMesh navigation on a model"},
        {"nav", "isMoving", "nav.isMoving(model)", "Returns whether a model is currently navigating"},
        {"nav", "findPath", "nav.findPath(from, to)", "Computes a NavMesh path as vec3 points"},
        {"ai", "list", "ai.list()", "Lists available neural/AI models embedded in the world"},
        {"ai", "backend", "ai.backend()", "Returns active hardware acceleration backend info"},
        {"ai", "load", "ai.load(name[, accel_hint])", "Loads an embedded AI model with optional hardware acceleration hint"},
        {"ai", "unload", "ai.unload(handle)", "Unloads a loaded AI model handle"},
        {"ai", "infer", "ai.infer(handle, input_array)", "Runs full forward inference on a loaded AI model"},
        {"ai", "encode", "ai.encode(handle, input_array)", "Runs the encoder stage of an encoder-decoder AI model"},
        {"ai", "decode", "ai.decode(handle, latent_array)", "Runs the decoder stage of an encoder-decoder AI model"},
        {"camera", "get_pos", "camera.get_pos()", "Returns active camera world position"},
        {"camera", "get_rot", "camera.get_rot()", "Returns active camera rotation (pitch, yaw, roll)"},
        {"camera", "set_fov", "camera.set_fov(deg)", "Sets active camera field of view"},
        {"camera", "shake", "camera.shake(intensity, duration)", "Triggers camera shake"},
        {"storage", "set", "storage.set(key, value)", "Persists a per-world string value"},
        {"storage", "get", "storage.get(key[, default])", "Reads a persisted per-world string value"},
        {"storage", "has", "storage.has(key)", "Checks whether a persisted key exists"},
        {"storage", "delete", "storage.delete(key)", "Deletes a persisted key"},
        {"physics", "overlap_sphere", "physics.overlap_sphere(center, radius)", "Finds models within a sphere"},
        {"", "require", "require(moduleName)", "Loads and caches a Lua module from the project scripts directory"},
        {"parallel", "forChunks", "parallel.forChunks(source, count, [arg])", "Executes independent Lua worker states in parallel via C++ thread pool"},
        {"parallel", "distanceBatch", "parallel.distanceBatch(positions, origin)", "Computes Euclidean distances in parallel in C++"},
        {"parallel", "raycastBatch", "parallel.raycastBatch(origins, dirs, maxDist)", "Performs batch raycasts using C++ parallel helpers"},
        {"parallel", "threadCount", "parallel.threadCount()", "Returns available C++ worker thread count"},
        {"", V3DLUA_GLOBAL_ON_EVENT, "on_event(name, fn)", "Subscribe to a named custom world event"},
        {"", V3DLUA_GLOBAL_PRINT, "print(...)", "Log formatted output to the host runtime"},
        {"Model.transform", "translate", "m.transform.translate(x, y, z)", "Set absolute world position"},
        {"Model.transform", "move", "m.transform.move(dx, dy, dz)", "Apply relative position offset"},
        {"Model.transform", "getPosition", "m.transform.getPosition() -> x, y, z", "Read world position"},
        {"Model.transform", "setRotation", "m.transform.setRotation(p, y, r)", "Set rotation in degrees"},
        {"Model.transform", "rotate", "m.transform.rotate(dp, dy, dr)", "Apply relative rotation in degrees"},
        {"Model.transform", "getRotation", "m.transform.getRotation() -> p, y, r", "Read rotation in degrees"},
        {"Model.transform", "setScale", "m.transform.setScale(sx, sy, sz)", "Set 3D or uniform scale"},
        {"Model.transform", "getScale", "m.transform.getScale() -> sx, sy, sz", "Read 3D scale"},
        {"Model.transform", "getForward", "m.transform.getForward() -> fx, fy, fz", "Read forward direction vector"},
        {"Model.transform", "lookAt", "m.transform.lookAt(tx, ty, tz)", "Orient model toward a target point"},
        {"Model.physics", "setEnabled", "m.physics.setEnabled(bool)", "Enable or disable physics simulation"},
        {"Model.physics", "addImpulse", "m.physics.addImpulse(ix, iy, iz)", "Apply linear impulse"},
        {"Model.physics", "setVelocity", "m.physics.setVelocity(vx, vy, vz)", "Set linear velocity"},
        {"Model.physics", "getVelocity", "m.physics.getVelocity() -> vx, vy, vz", "Read linear velocity"},
        {"Model.physics", "setCollision", "m.physics.setCollision(bool)", "Toggle collision response"},
        {"Model.physics", "getCollision", "m.physics.getCollision() -> bool", "Query collision state"},
        {"Model.material", "set", "m.material.set(slot, ref)", "Assign material reference to slot"},
        {"Model.material", "setScalar", "m.material.setScalar(slot, param, val)", "Set scalar material parameter"},
        {"Model.material", "setColor", "m.material.setColor(slot, param, r, g, b, a)", "Set RGBA color material parameter"},
        {"Model.anim", "play", "m.anim.play(name, loop, rate)", "Play named animation"},
        {"Model.anim", "stop", "m.anim.stop()", "Stop active animation"},
        {"Model.anim", "setRate", "m.anim.setRate(rate)", "Adjust animation playback rate"},
        {"Model", "exists", "m.exists() -> bool", "Check if model handle is still valid"},
        {"Model", "setVisible", "m.setVisible(bool)", "Toggle model visibility"},
        {"Model", "isVisible", "m.isVisible() -> bool", "Query model visibility"},
        {"Model", "spawn", "m.spawn(pos, rot, scale) -> Model|nil", "Spawn a duplicate model instance"},
        {"Model", "destroy", "m.destroy() -> bool", "Destroy this model instance"},
        {"Model", "onTick", "m.onTick(fn)", "Register per-model tick callback"},
        {"Model", "onInteract", "m.onInteract(fn)", "Register interaction callback"},
        {"Model", "onEnter", "m.onEnter(fn)", "Register overlap enter callback"},
        {"Model", "onExit", "m.onExit(fn)", "Register overlap exit callback"},
        {V3DLUA_MOD_PLAYER, "getPosition", "player.getPosition() -> x, y, z", "Read player world position"},
        {V3DLUA_MOD_PLAYER, "setPosition", "player.setPosition(x, y, z)", "Teleport player to position"},
        {V3DLUA_MOD_PLAYER, "getRotation", "player.getRotation() -> p, y, r", "Read player rotation in degrees"},
        {V3DLUA_MOD_PLAYER, "setRotation", "player.setRotation(p, y, r)", "Set player rotation in degrees"},
        {V3DLUA_MOD_PLAYER, "getForward", "player.getForward() -> fx, fy, fz", "Read player forward vector"},
        {V3DLUA_MOD_PLAYER, "getVelocity", "player.getVelocity() -> vx, vy, vz", "Read player velocity"},
        {V3DLUA_MOD_PLAYER, "addImpulse", "player.addImpulse(ix, iy, iz)", "Apply impulse to player"},
        {V3DLUA_MOD_PLAYER, "getCharacters", "player.getCharacters() -> {{id, name, displayName, isCurrent}, ...}", "List playable player characters"},
        {V3DLUA_MOD_PLAYER, "getCurrentCharacter", "player.getCurrentCharacter() -> id", "Get active player character UUID"},
        {V3DLUA_MOD_PLAYER, "switchCharacter", "player.switchCharacter(idOrName) -> ok", "Switch active player to a playable character"},
        {V3DLUA_MOD_PLAYER, "nextCharacter", "player.nextCharacter() -> ok", "Switch active player to the next playable character"},
        {V3DLUA_MOD_PLAYER, "isSwitchingAllowed", "player.isSwitchingAllowed() -> bool", "Check whether manual player switching is enabled in project settings"},
        {V3DLUA_MOD_WORLD, "getTime", "world.getTime() -> seconds", "Read elapsed world simulation time"},
        {V3DLUA_MOD_WORLD, "getTimeOfDay", "world.getTimeOfDay() -> hours", "Read time of day (0..24)"},
        {V3DLUA_MOD_WORLD, "setTimeOfDay", "world.setTimeOfDay(hours)", "Set time of day (0..24)"},
        {V3DLUA_MOD_WORLD, "setWeather", "world.setWeather(name, intensity)", "Change weather state"},
        {V3DLUA_MOD_WORLD, "setTimeScale", "world.setTimeScale(scale)", "Adjust simulation time dilation"},
        {V3DLUA_MOD_WORLD, "emit", "world.emit(eventName)", "Dispatch a custom world event"},
        {V3DLUA_MOD_WORLD, "raycast", "world.raycast(origin, dir, maxDist) -> Hit|nil", "Cast a ray in the world"},
        {V3DLUA_MOD_WORLD, "spawn", "world.spawn(name, assetRef, pos, rot, scale)", "Spawn a named scripted object"},
        {V3DLUA_MOD_WORLD, "destroy", "world.destroy(name)", "Destroy a named scripted object"},
        {V3DLUA_MOD_SOUND, "play", "sound.play(name, pos)", "Play a 3D spatialized sound"},
        {V3DLUA_MOD_SOUND, "play2D", "sound.play2D(name, volume, pitch)", "Play a 2D non-spatialized sound"},
        {V3DLUA_MOD_INPUT, "isKeyDown", "input.isKeyDown(key) -> bool", "Check whether key is currently held"},
        {V3DLUA_MOD_INPUT, "isKeyPressed", "input.isKeyPressed(key) -> bool", "Check whether key was pressed this frame"},
        {V3DLUA_MOD_HUD, "showMessage", "hud.showMessage(text, duration)", "Show a transient HUD toast"},
        {V3DLUA_MOD_HUD, "setText", "hud.setText(key, text)", "Set a persistent HUD text slot"},
        {V3DLUA_MOD_HUD, "clearText", "hud.clearText(key)", "Clear a HUD text slot"},
        {V3DLUA_MOD_HUD, "setBar", "hud.setBar(key, value, max, label)", "Update a HUD progress bar"},
        {V3DLUA_MOD_CHAT, "send", "chat.send(text)", "Broadcast a message to in-game chat"},
        {V3DLUA_MOD_STATE, "setNumber", "state.setNumber(key, value)", "Store a shared numeric state value"},
        {V3DLUA_MOD_STATE, "getNumber", "state.getNumber(key, default) -> number", "Read a shared numeric state value"},
        {V3DLUA_MOD_STATE, "setString", "state.setString(key, value)", "Store a shared string state value"},
        {V3DLUA_MOD_STATE, "getString", "state.getString(key, default) -> string", "Read a shared string state value"},
        {V3DLUA_MOD_STATE, "setBool", "state.setBool(key, value)", "Store a shared boolean state value"},
        {V3DLUA_MOD_STATE, "getBool", "state.getBool(key, default) -> bool", "Read a shared boolean state value"},
        {V3DLUA_MOD_STATE, "has", "state.has(key) -> bool", "Check if a shared state key exists"},
        {V3DLUA_MOD_STATE, "clear", "state.clear(key)", "Remove a shared state key"},
        {V3DLUA_MOD_STATE, "clearAll", "state.clearAll()", "Clear all shared state keys"},
        {V3DLUA_MOD_TIMER, "after", "timer.after(seconds, fn) -> id", "Schedule a one-shot callback"},
        {V3DLUA_MOD_TIMER, "every", "timer.every(seconds, fn) -> id", "Schedule a repeating callback"},
        {V3DLUA_MOD_TIMER, "cancel", "timer.cancel(id) -> bool", "Cancel a scheduled timer"}
    };
    if (out_count) *out_count = sizeof(catalog) / sizeof(catalog[0]);
    return catalog;
}
