/*
 * Copyright (c) 2026 BxKangKi. SPDX-License-Identifier: MIT
 *
 * V3DX ("v3dx.c") - Extended Virtual3D Archive Implementation (.v3dx, Pure C11).
 * Layered cleanly on top of v3d.h / v3d.c; zero engine-specific dependencies.
 */

#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#  define _POSIX_C_SOURCE 200809L
#endif
#ifndef V3D_BUILDING_CORE
#  define V3D_BUILDING_CORE 1
#endif
#include "v3dx.h"

#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ============================================================================
 * Internal Byte Reader / Writer Helpers (Self-Contained Pure C11)
 * ============================================================================ */

static void v3dx_set_err(char* err_buf, size_t err_cap, const char* msg) {
    if (!err_buf || err_cap == 0) return;
    if (!msg) { err_buf[0] = '\0'; return; }
    const size_t n = strlen(msg);
    const size_t copy = n < err_cap - 1u ? n : err_cap - 1u;
    memcpy(err_buf, msg, copy);
    err_buf[copy] = '\0';
}

static bool v3dx_fail(char* err_buf, size_t err_cap, const char* msg) {
    v3dx_set_err(err_buf, err_cap, msg);
    return false;
}

typedef struct v3dx_writer {
    v3d_bytes* out;
    size_t max_bytes;
    bool ok;
} v3dx_writer;

static void xw_init(v3dx_writer* w, v3d_bytes* out, size_t max_bytes, size_t reserve) {
    memset(out, 0, sizeof(*out));
    w->out = out;
    w->max_bytes = max_bytes;
    w->ok = true;
    if (reserve > 0 && reserve <= max_bytes) {
        out->data = (uint8_t*)malloc(reserve);
        if (out->data) out->capacity = reserve;
    }
}

static bool xw_grow(v3dx_writer* w, size_t add) {
    if (!w->ok) return false;
    if (add > w->max_bytes || w->out->size > w->max_bytes - add) {
        w->ok = false;
        return false;
    }
    const size_t need = w->out->size + add;
    if (need <= w->out->capacity) return true;
    size_t cap = w->out->capacity ? w->out->capacity : 256u;
    while (cap < need) {
        if (cap > w->max_bytes / 2u) { cap = w->max_bytes; break; }
        cap *= 2u;
    }
    if (cap < need) cap = need;
    uint8_t* p = (uint8_t*)realloc(w->out->data, cap);
    if (!p) { w->ok = false; return false; }
    w->out->data = p;
    w->out->capacity = cap;
    return true;
}

static void xw_raw(v3dx_writer* w, const uint8_t* src, size_t n) {
    if (!src && n) { w->ok = false; return; }
    if (n == 0 || !xw_grow(w, n)) return;
    memcpy(w->out->data + w->out->size, src, n);
    w->out->size += n;
}

static void xw_zeros(v3dx_writer* w, size_t n) {
    if (n == 0 || !xw_grow(w, n)) return;
    memset(w->out->data + w->out->size, 0, n);
    w->out->size += n;
}

static void xw_u8(v3dx_writer* w, uint8_t v) { xw_raw(w, &v, 1u); }

static void xw_u32(v3dx_writer* w, uint32_t v) {
    uint8_t b[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) };
    xw_raw(w, b, 4u);
}

static void xw_i32(v3dx_writer* w, int32_t v) { xw_u32(w, (uint32_t)v); }

static void xw_u64(v3dx_writer* w, uint64_t v) {
    uint8_t b[8] = {
        (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24),
        (uint8_t)(v >> 32), (uint8_t)(v >> 40), (uint8_t)(v >> 48), (uint8_t)(v >> 56)
    };
    xw_raw(w, b, 8u);
}

static void xw_f64(v3dx_writer* w, double v) {
    uint64_t bits = 0;
    memcpy(&bits, &v, sizeof(bits));
    xw_u64(w, bits);
}

static void xw_guid(v3dx_writer* w, v3d_guid g) {
    for (int i = 0; i < 4; ++i) xw_u32(w, g.v[i]);
}

static void xw_count(v3dx_writer* w, size_t n) {
    if (n > (size_t)UINT32_MAX) { w->ok = false; return; }
    xw_u32(w, (uint32_t)n);
}

static void xw_str_view(v3dx_writer* w, const char* data, size_t size, size_t max_len) {
    if (size > max_len || (size > 0 && !data) || !v3d_utf8_valid(data, size)) { w->ok = false; return; }
    xw_count(w, size);
    if (size > 0) xw_raw(w, (const uint8_t*)data, size);
}

static void xw_str(v3dx_writer* w, const v3d_str* s, size_t max_len) {
    if (!s) { w->ok = false; return; }
    xw_str_view(w, s->data, s->size, max_len);
}

static void xw_range(v3dx_writer* w, const v3d_range* r) {
    xw_str(w, &r->name, V3D_MAX_NAME_BYTES);
    xw_u64(w, r->offset);
    xw_u64(w, r->stored_size);
    xw_u64(w, r->uncompressed_size);
    xw_u32(w, r->crc);
    xw_u8(w, r->codec);
    xw_zeros(w, 3u);
}

static void xw_member_header(v3dx_writer* w, uint32_t magic, uint32_t version, uint32_t flags) {
    xw_u32(w, magic);
    xw_u32(w, version);
    xw_u32(w, flags);
}

typedef struct v3dx_reader {
    const uint8_t* data;
    size_t size;
    size_t pos;
    bool ok;
} v3dx_reader;

static void xr_init(v3dx_reader* r, const uint8_t* data, size_t size) {
    r->data = data; r->size = size; r->pos = 0; r->ok = (data != NULL || size == 0);
}

static size_t xr_rem(const v3dx_reader* r) { return r->pos <= r->size ? (r->size - r->pos) : 0u; }
static bool xr_end(const v3dx_reader* r) { return r->ok && r->pos == r->size; }

static bool xr_raw(v3dx_reader* r, uint8_t* dst, size_t n) {
    if (!r->ok || n > xr_rem(r)) { r->ok = false; return false; }
    if (n > 0) memcpy(dst, r->data + r->pos, n);
    r->pos += n;
    return true;
}

static void xr_expect_zeros(v3dx_reader* r, size_t n) {
    uint8_t b[8];
    if (n > sizeof(b) || !xr_raw(r, b, n)) { r->ok = false; return; }
    for (size_t i = 0; i < n; ++i) {
        if (b[i] != 0u) { r->ok = false; return; }
    }
}

static uint8_t xr_u8(v3dx_reader* r) { uint8_t v = 0; xr_raw(r, &v, 1u); return v; }

static uint32_t xr_u32(v3dx_reader* r) {
    uint8_t b[4] = {0};
    if (!xr_raw(r, b, 4u)) return 0;
    return (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}

static int32_t xr_i32(v3dx_reader* r) { return (int32_t)xr_u32(r); }

static uint64_t xr_u64(v3dx_reader* r) {
    uint8_t b[8] = {0};
    if (!xr_raw(r, b, 8u)) return 0;
    return (uint64_t)b[0] | ((uint64_t)b[1] << 8) | ((uint64_t)b[2] << 16) | ((uint64_t)b[3] << 24) |
           ((uint64_t)b[4] << 32) | ((uint64_t)b[5] << 40) | ((uint64_t)b[6] << 48) | ((uint64_t)b[7] << 56);
}

static double xr_f64(v3dx_reader* r) {
    const uint64_t bits = xr_u64(r);
    double v = 0.0;
    memcpy(&v, &bits, sizeof(v));
    if (!isfinite(v)) r->ok = false;
    return v;
}

static v3d_guid xr_guid(v3dx_reader* r) {
    v3d_guid g;
    for (int i = 0; i < 4; ++i) g.v[i] = xr_u32(r);
    return g;
}

static uint32_t xr_count(v3dx_reader* r, uint32_t max_count, size_t min_elem) {
    const uint32_t n = xr_u32(r);
    if (!r->ok || n > max_count) { r->ok = false; return 0; }
    if (min_elem > 0 && (size_t)n > xr_rem(r) / min_elem) { r->ok = false; return 0; }
    return n;
}

static v3d_str xr_str(v3dx_reader* r, size_t max_len) {
    v3d_str s = {NULL, 0};
    const uint32_t len = xr_u32(r);
    if (!r->ok || (size_t)len > max_len || (size_t)len > xr_rem(r)) { r->ok = false; return s; }
    if (!v3d_utf8_valid((const char*)r->data + r->pos, len)) { r->ok = false; return s; }
    s.data = (char*)malloc((size_t)len + 1u);
    if (!s.data) { r->ok = false; return s; }
    if (len > 0) memcpy(s.data, r->data + r->pos, len);
    s.data[len] = '\0';
    s.size = len;
    r->pos += len;
    return s;
}

static v3d_range xr_range(v3dx_reader* r) {
    v3d_range out;
    memset(&out, 0, sizeof(out));
    out.name              = xr_str(r, V3D_MAX_NAME_BYTES);
    out.offset            = xr_u64(r);
    out.stored_size       = xr_u64(r);
    out.uncompressed_size = xr_u64(r);
    out.crc               = xr_u32(r);
    out.codec             = xr_u8(r);
    xr_expect_zeros(r, 3u);
    return out;
}

static bool xr_member_header(v3dx_reader* r, uint32_t exp_magic, uint32_t exp_ver, uint32_t allowed_flags) {
    const uint32_t magic = xr_u32(r);
    const uint32_t ver   = xr_u32(r);
    const uint32_t flags = xr_u32(r);
    if (!r->ok || magic != exp_magic || ver != exp_ver || (flags & ~allowed_flags) != 0u) {
        r->ok = false;
        return false;
    }
    return true;
}

static bool v3dx_valid_guid(v3d_guid g) {
    return (g.v[0] | g.v[1] | g.v[2] | g.v[3]) != 0u;
}

static bool v3dx_guid_eq(v3d_guid a, v3d_guid b) {
    return a.v[0] == b.v[0] && a.v[1] == b.v[1] && a.v[2] == b.v[2] && a.v[3] == b.v[3];
}

static int v3dx_guid_cmp(const void* pa, const void* pb) {
    const v3d_guid* a = (const v3d_guid*)pa;
    const v3d_guid* b = (const v3d_guid*)pb;
    for (int i = 0; i < 4; ++i) {
        if (a->v[i] < b->v[i]) return -1;
        if (a->v[i] > b->v[i]) return 1;
    }
    return 0;
}

static bool v3dx_str_eq_ci(const char* a, size_t alen, const char* b, size_t blen) {
    if (alen != blen) return false;
    for (size_t i = 0; i < alen; ++i) {
        unsigned char ca = (unsigned char)a[i];
        unsigned char cb = (unsigned char)b[i];
        if (ca >= 'A' && ca <= 'Z') ca = (unsigned char)(ca + ('a' - 'A'));
        if (cb >= 'A' && cb <= 'Z') cb = (unsigned char)(cb + ('a' - 'A'));
        if (ca != cb) return false;
    }
    return true;
}

static bool v3dx_ends_with_ci(const char* s, size_t len, const char* suf) {
    const size_t slen = strlen(suf);
    if (len < slen) return false;
    return v3dx_str_eq_ci(s + (len - slen), slen, suf, slen);
}

static bool v3dx_str_eq_cstr(const v3d_str* s, const char* lit) {
    const size_t n = strlen(lit);
    return s && s->size == n && (n == 0 || (s->data && memcmp(s->data, lit, n) == 0));
}

static bool v3dx_valid_name(const v3d_str* s) {
    if (!s || s->size == 0 || s->size > V3D_MAX_NAME_BYTES || !s->data) return false;
    for (size_t i = 0; i < s->size; ++i) {
        if ((unsigned char)s->data[i] < 0x20u) return false;
    }
    return true;
}

static void xw_model_record(v3dx_writer* w, const v3d_model_record* m) {
    xw_guid(w, m->uuid);
    xw_u8(w, m->asset_type);
    xw_u8(w, m->model_type);
    xw_u8(w, m->dynamic_type);
    xw_u8(w, m->item_type);
    xw_u8(w, m->vehicle_type);
    xw_str(w, &m->name, V3D_MAX_NAME_BYTES);
    xw_str(w, &m->display_name, V3D_MAX_NAME_BYTES);
    xw_u8(w, m->gravity.enabled ? 1u : 0u);
    xw_u8(w, m->gravity.falloff);
    xw_i32(w, m->gravity.priority);
    xw_f64(w, m->gravity.radius_cm);
    xw_f64(w, m->gravity.strength_cm_per_second_squared);
    xw_f64(w, m->gravity.local_center.x);
    xw_f64(w, m->gravity.local_center.y);
    xw_f64(w, m->gravity.local_center.z);
    xw_i32(w, m->summary.source_node_count);
    xw_i32(w, m->summary.source_mesh_count);
    xw_i32(w, m->summary.source_material_count);
    xw_i32(w, m->summary.source_texture_count);
    xw_f64(w, m->summary.center.x);
    xw_f64(w, m->summary.center.y);
    xw_f64(w, m->summary.center.z);
    xw_f64(w, m->summary.size.x);
    xw_f64(w, m->summary.size.y);
    xw_f64(w, m->summary.size.z);
    xw_range(w, &m->definition_range);
    xw_range(w, &m->metadata_range);
    xw_range(w, &m->manifest_range);
}

static bool xr_model_record(v3dx_reader* r, v3d_model_record* m) {
    memset(m, 0, sizeof(*m));
    m->uuid         = xr_guid(r);
    m->asset_type   = xr_u8(r);
    m->model_type   = xr_u8(r);
    m->dynamic_type = xr_u8(r);
    m->item_type    = xr_u8(r);
    m->vehicle_type = xr_u8(r);
    m->name         = xr_str(r, V3D_MAX_NAME_BYTES);
    m->display_name = xr_str(r, V3D_MAX_NAME_BYTES);
    const uint8_t ge = xr_u8(r);
    if (ge > 1u) r->ok = false;
    m->gravity.enabled = (ge != 0u);
    m->gravity.falloff = xr_u8(r);
    m->gravity.priority = xr_i32(r);
    m->gravity.radius_cm = xr_f64(r);
    m->gravity.strength_cm_per_second_squared = xr_f64(r);
    m->gravity.local_center.x = xr_f64(r);
    m->gravity.local_center.y = xr_f64(r);
    m->gravity.local_center.z = xr_f64(r);
    m->summary.source_node_count     = xr_i32(r);
    m->summary.source_mesh_count     = xr_i32(r);
    m->summary.source_material_count = xr_i32(r);
    m->summary.source_texture_count  = xr_i32(r);
    m->summary.center.x = xr_f64(r);
    m->summary.center.y = xr_f64(r);
    m->summary.center.z = xr_f64(r);
    m->summary.size.x   = xr_f64(r);
    m->summary.size.y   = xr_f64(r);
    m->summary.size.z   = xr_f64(r);
    m->definition_range = xr_range(r);
    m->metadata_range   = xr_range(r);
    m->manifest_range   = xr_range(r);
    return r->ok;
}

typedef struct v3dx_interval {
    uint64_t offset;
    uint64_t size;
} v3dx_interval;

static int v3dx_iv_cmp(const void* pa, const void* pb) {
    const v3dx_interval* a = (const v3dx_interval*)pa;
    const v3dx_interval* b = (const v3dx_interval*)pb;
    if (a->offset < b->offset) return -1;
    if (a->offset > b->offset) return 1;
    return 0;
}

static bool v3dx_disjoint_intervals(v3dx_interval* arr, size_t count) {
    if (count <= 1u) return true;
    qsort(arr, count, sizeof(v3dx_interval), v3dx_iv_cmp);
    for (size_t i = 1u; i < count; ++i) {
        if (arr[i - 1u].size > arr[i].offset - arr[i - 1u].offset) return false;
    }
    return true;
}

/* ============================================================================
 * 1. Memory Management
 * ============================================================================ */

void v3dx_free_model_definition(v3dx_model_definition* d) {
    if (!d) return;
    for (size_t i = 0; i < d->bone_count; ++i) {
        v3d_free_str(&d->bones[i].key);
        v3d_free_str(&d->bones[i].value);
    }
    free(d->bones);
    v3d_free_str(&d->json);
    memset(d, 0, sizeof(*d));
}

void v3dx_free_archive_directory(v3dx_archive_directory* d) {
    if (!d) return;
    v3d_free_range(&d->config_range);
    for (size_t i = 0; i < d->config_range_count; ++i) v3d_free_range(&d->config_ranges[i]);
    free(d->config_ranges);
    for (size_t i = 0; i < d->model_count; ++i) {
        v3d_free_str(&d->models[i].name);
        v3d_free_str(&d->models[i].display_name);
        v3d_free_range(&d->models[i].definition_range);
        v3d_free_range(&d->models[i].metadata_range);
        v3d_free_range(&d->models[i].manifest_range);
    }
    free(d->models);
    for (size_t i = 0; i < d->sound_count; ++i) {
        v3d_free_str(&d->sounds[i].name);
        v3d_free_str(&d->sounds[i].display_name);
        v3d_free_range(&d->sounds[i].definition_range);
        v3d_free_range(&d->sounds[i].wave_range);
    }
    free(d->sounds);
    for (size_t i = 0; i < d->script_range_count; ++i) v3d_free_range(&d->script_ranges[i]);
    free(d->script_ranges);
    memset(d, 0, sizeof(*d));
}

/* ============================================================================
 * 2. Extension Classification & Project Utilities
 * ============================================================================ */

v3dx_extension_kind v3dx_classify_extension(const char* path, size_t path_len) {
    if (!path || path_len == 0) return V3DX_EXT_UNKNOWN;
    if (v3dx_ends_with_ci(path, path_len, ".v3dx")) return V3DX_EXT_V3DX;
    if (v3dx_ends_with_ci(path, path_len, ".v3d"))  return V3DX_EXT_V3D;
    if (v3dx_ends_with_ci(path, path_len, ".v3k"))  return V3DX_EXT_V3K;
    return V3DX_EXT_UNKNOWN;
}

bool v3dx_is_archive_extension(const char* path, size_t path_len) {
    const v3dx_extension_kind k = v3dx_classify_extension(path, path_len);
    return k == V3DX_EXT_V3D || k == V3DX_EXT_V3DX;
}

bool v3dx_strip_archive_extension(const char* path, size_t path_len, char* out_buf, size_t out_cap) {
    if (!path || !out_buf || out_cap == 0) return false;
    size_t out_len = path_len;
    const v3dx_extension_kind k = v3dx_classify_extension(path, path_len);
    if (k == V3DX_EXT_V3DX) out_len = path_len - 5u;
    else if (k == V3DX_EXT_V3D) out_len = path_len - 4u;
    if (out_len >= out_cap) return false;
    if (out_len > 0) memmove(out_buf, path, out_len);
    out_buf[out_len] = '\0';
    return true;
}

bool v3dx_directory_has_extended_data(const v3dx_archive_directory* d) {
    if (!d || d->model_count > V3D_LIMIT_MAX_ARCHIVE_MODELS || (d->model_count && !d->models)) return false;
    if (d->v3d_type == V3D_TYPE_MODULE) return true;
    if (d->config_range.stored_size > 0 || d->config_range.name.size > 0) return true;
    if (d->config_range_count > 0 || d->sound_count > 0 || d->script_range_count > 0) return true;
    for (size_t i = 0; i < d->model_count; ++i) {
        if (d->models[i].definition_range.stored_size > 0 || d->models[i].definition_range.name.size > 0) {
            return true;
        }
    }
    return false;
}

const char* v3dx_recommended_extension(const v3dx_archive_directory* d) {
    return v3dx_directory_has_extended_data(d) ? ".v3dx" : ".v3d";
}

bool v3dx_is_valid_project_name(const char* name, size_t len) {
    if (!name || len == 0 || len > 128u || !v3d_utf8_valid(name, len)) return false;
    if ((len == 1u && name[0] == '.') || (len == 2u && name[0] == '.' && name[1] == '.')) return false;
    if (name[0] == ' ' || name[0] == '\t' || name[len - 1u] == ' ' ||
        name[len - 1u] == '\t' || name[len - 1u] == '.') {
        return false;
    }
    for (size_t i = 0; i < len; ++i) {
        const unsigned char ch = (unsigned char)name[i];
        if (ch < 0x20u || ch == '/' || ch == '\\' || ch == ':' || ch == '*' ||
            ch == '?' || ch == '"' || ch == '<' || ch == '>' || ch == '|') {
            return false;
        }
    }
    return true;
}

const char* v3dx_config_member_name(size_t index) {
    static const char* names[V3DX_ARCHIVE_AUX_CONFIG_COUNT] = {
        "configs/physmats.json",
        "configs/sounds.json"
    };
    return (index < V3DX_ARCHIVE_AUX_CONFIG_COUNT) ? names[index] : "";
}

bool v3dx_is_project_config_member(const char* path, size_t len) {
    if (!path || len == 0) return false;
    if (v3dx_str_eq_ci(path, len, "project.json", 12u)) return true;
    for (size_t i = 0; i < V3DX_ARCHIVE_AUX_CONFIG_COUNT; ++i) {
        const char* expected = v3dx_config_member_name(i);
        if (v3dx_str_eq_ci(path, len, expected, strlen(expected))) return true;
    }
    return false;
}

bool v3dx_validate_project_directory(const v3dx_archive_directory* d, const v3d_archive_header* h,
                                     char* err_buf, size_t err_cap) {
    if (!v3dx_validate_directory(d, h, err_buf, err_cap)) return false;
    if ((h->flags & V3D_ARCHIVE_FLAG_EXTENDED) == 0u) {
        /* Pure .v3d archives carry only 3D models and no project config/script layout. */
        v3dx_set_err(err_buf, err_cap, "");
        return true;
    }
    if (!v3dx_str_eq_cstr(&d->config_range.name, "project.json")) {
        return v3dx_fail(err_buf, err_cap, "Project archive primary config member must be project.json");
    }
    if (d->config_range_count != V3DX_ARCHIVE_AUX_CONFIG_COUNT) {
        return v3dx_fail(err_buf, err_cap, "Project archive must contain exact canonical config member count");
    }
    for (size_t i = 0; i < V3DX_ARCHIVE_AUX_CONFIG_COUNT; ++i) {
        if (!v3dx_str_eq_cstr(&d->config_ranges[i].name, v3dx_config_member_name(i))) {
            return v3dx_fail(err_buf, err_cap, "Project archive auxiliary config member name mismatch");
        }
    }
    v3dx_set_err(err_buf, err_cap, "");
    return true;
}

bool v3dx_is_riff_wave_header(const uint8_t* data, size_t size) {
    return data != NULL && size >= 12u &&
           memcmp(data, "RIFF", 4u) == 0 &&
           memcmp(data + 8u, "WAVE", 4u) == 0;
}

bool v3dx_format_sound_reference(v3d_guid id, char* out_buf, size_t out_cap) {
    if (!out_buf || out_cap < 45u || !v3dx_valid_guid(id)) return false;
    char digits[33];
    v3d_guid_digits(id, digits);
    const int n = snprintf(out_buf, out_cap, "v3d://sound/%s", digits);
    return n == 44;
}

static int v3dx_hex_nibble(char ch) {
    if (ch >= '0' && ch <= '9') return (int)(ch - '0');
    if (ch >= 'a' && ch <= 'f') return (int)(ch - 'a') + 10;
    if (ch >= 'A' && ch <= 'F') return (int)(ch - 'A') + 10;
    return -1;
}

bool v3dx_parse_sound_reference(const char* ref, size_t ref_len, v3d_guid* out_id) {
    if (!ref || !out_id || ref_len != 44u || memcmp(ref, "v3d://sound/", 12u) != 0) return false;
    const char* hex = ref + 12u;
    for (int p = 0; p < 4; ++p) {
        uint32_t v = 0;
        for (int k = 0; k < 8; ++k) {
            const int nib = v3dx_hex_nibble(hex[p * 8 + k]);
            if (nib < 0) return false;
            v = (v << 4) | (uint32_t)nib;
        }
        out_id->v[p] = v;
    }
    return v3dx_valid_guid(*out_id);
}

/* ============================================================================
 * 3. Extended Header, Member & Directory Codecs
 * ============================================================================ */

/* Unified 12-byte container signature shared by .v3d and .v3dx so .v3d-only readers open .v3dx safely. */
static const uint8_t v3dx_magic_unified[12] = {
    'V', 'i', 'r', 't', 'u', 'a', 'l', '3', 'd', 0, 0, 0
};

static bool v3dx_valid_flags(uint32_t flags, uint64_t crypto_block_size) {
    if ((flags & ~V3DX_ARCHIVE_FLAG_VALID_MASK) != 0u) return false;
    const bool is_ext = (flags & V3D_ARCHIVE_FLAG_EXTENDED) != 0u;
    const bool is_mod = (flags & V3DX_ARCHIVE_FLAG_TYPE_MASK) != 0u;
    if (is_mod && !is_ext) return false;
    const uint32_t perm = flags & V3D_ARCHIVE_FLAG_PERM_MASK;
    const uint32_t auth = (flags & V3D_ARCHIVE_FLAG_AUTH_MASK) >> V3D_ARCHIVE_FLAG_AUTH_SHIFT;
    const bool has_crypto = (flags & V3D_ARCHIVE_FLAG_HAS_CRYPTO_BLOCK) != 0u;
    if (perm > (uint32_t)V3D_PERM_PROTECTED || auth > (uint32_t)V3D_AUTH_ONLINE) return false;
    if (perm == (uint32_t)V3D_PERM_OPEN) {
        return !has_crypto && auth == (uint32_t)V3D_AUTH_NONE && crypto_block_size == 0ull;
    }
    return has_crypto && auth != (uint32_t)V3D_AUTH_NONE && crypto_block_size == (uint64_t)V3D_CRYPTO_BLOCK_BYTES;
}

bool v3dx_encode_header(const v3d_archive_header* h, v3d_bytes* out, char* err_buf, size_t err_cap) {
    if (!out) return v3dx_fail(err_buf, err_cap, "Null output buffer");
    memset(out, 0, sizeof(*out));
    if (!h || h->revision != V3D_ARCHIVE_REVISION ||
        !v3dx_valid_flags(h->flags, h->crypto_block_size) ||
        !v3dx_valid_guid(h->build_id) ||
        h->model_count > V3D_LIMIT_MAX_ARCHIVE_MODELS ||
        h->sound_count > V3DX_LIMIT_MAX_ARCHIVE_SOUNDS ||
        h->directory_offset < (uint64_t)V3D_ARCHIVE_HEADER_BYTES + h->crypto_block_size ||
        !h->directory_size || h->directory_size > V3D_ARCHIVE_MAX_DIRECTORY_BYTES ||
        h->directory_offset > V3D_ARCHIVE_MAX_BYTES - h->directory_size) {
        return v3dx_fail(err_buf, err_cap, "Invalid V3DX header fields");
    }
    v3dx_writer w;
    xw_init(&w, out, V3D_ARCHIVE_HEADER_BYTES, V3D_ARCHIVE_HEADER_BYTES);
    xw_raw(&w, v3dx_magic_unified, 12u);
    xw_u32(&w, V3D_ARCHIVE_HEADER_BYTES);
    xw_u64(&w, h->revision);
    xw_u64(&w, h->directory_offset);
    xw_u64(&w, h->directory_size);
    xw_u32(&w, h->directory_crc);
    xw_u32(&w, h->model_count);
    xw_u32(&w, h->sound_count);
    xw_u32(&w, h->flags);
    xw_guid(&w, h->build_id);
    xw_u64(&w, h->crypto_block_size);
    if (!w.ok || out->size != V3D_ARCHIVE_HEADER_BYTES) {
        v3d_free_bytes(out);
        return v3dx_fail(err_buf, err_cap, "V3DX header size mismatch");
    }
    v3dx_set_err(err_buf, err_cap, "");
    return true;
}

bool v3dx_decode_header(const uint8_t* data, size_t size, uint64_t file_size,
                        v3d_archive_header* out, bool* out_is_extended,
                        char* err_buf, size_t err_cap) {
    if (!out) return v3dx_fail(err_buf, err_cap, "Null output header");
    memset(out, 0, sizeof(*out));
    if (out_is_extended) *out_is_extended = false;
    if (!data || size != V3D_ARCHIVE_HEADER_BYTES ||
        file_size < V3D_ARCHIVE_HEADER_BYTES || file_size > V3D_ARCHIVE_MAX_BYTES) {
        return v3dx_fail(err_buf, err_cap, "Invalid V3D/V3DX header or file size");
    }
    v3dx_reader r;
    xr_init(&r, data, size);
    uint8_t magic[12];
    xr_raw(&r, magic, 12u);
    const bool magic_ok = (memcmp(magic, v3dx_magic_unified, 12u) == 0);
    const uint32_t header_size = xr_u32(&r);
    v3d_archive_header h;
    memset(&h, 0, sizeof(h));
    h.revision          = xr_u64(&r);
    h.directory_offset  = xr_u64(&r);
    h.directory_size    = xr_u64(&r);
    h.directory_crc     = xr_u32(&r);
    h.model_count       = xr_u32(&r);
    h.sound_count       = xr_u32(&r);
    h.flags             = xr_u32(&r);
    h.build_id          = xr_guid(&r);
    h.crypto_block_size = xr_u64(&r);
    const bool is_ext   = (h.flags & V3D_ARCHIVE_FLAG_EXTENDED) != 0u;

    if (!xr_end(&r) || !magic_ok ||
        header_size != V3D_ARCHIVE_HEADER_BYTES ||
        h.revision != V3D_ARCHIVE_REVISION ||
        !v3dx_valid_flags(h.flags, h.crypto_block_size) ||
        !v3dx_valid_guid(h.build_id) ||
        h.model_count > V3D_LIMIT_MAX_ARCHIVE_MODELS ||
        h.sound_count > V3DX_LIMIT_MAX_ARCHIVE_SOUNDS ||
        !h.directory_size || h.directory_size > V3D_ARCHIVE_MAX_DIRECTORY_BYTES ||
        h.directory_offset < (uint64_t)V3D_ARCHIVE_HEADER_BYTES + h.crypto_block_size ||
        h.directory_offset > file_size ||
        h.directory_size != file_size - h.directory_offset) {
        return v3dx_fail(err_buf, err_cap, "Invalid V3D/V3DX signature, revision, flags, counts or directory bounds");
    }
    if (out_is_extended) *out_is_extended = is_ext;
    *out = h;
    v3dx_set_err(err_buf, err_cap, "");
    return true;
}

bool v3dx_probe_archive_type(const uint8_t* header_bytes, size_t size,
                             V3dType* out_type, bool* out_is_extended,
                             char* err_buf, size_t err_cap) {
    if (out_type) *out_type = V3D_TYPE_WORLD;
    if (out_is_extended) *out_is_extended = false;
    if (!header_bytes || size < V3D_ARCHIVE_HEADER_BYTES) {
        return v3dx_fail(err_buf, err_cap, "Header buffer too small for V3D/V3DX type probe");
    }
    v3dx_reader r;
    xr_init(&r, header_bytes, V3D_ARCHIVE_HEADER_BYTES);
    uint8_t magic[12];
    xr_raw(&r, magic, 12u);
    const bool magic_ok = (memcmp(magic, v3dx_magic_unified, 12u) == 0);
    const uint32_t header_size = xr_u32(&r);
    const uint64_t revision    = xr_u64(&r);
    (void)xr_u64(&r); /* directory_offset */
    (void)xr_u64(&r); /* directory_size */
    (void)xr_u32(&r); /* directory_crc */
    (void)xr_u32(&r); /* model_count */
    (void)xr_u32(&r); /* sound_count */
    const uint32_t flags = xr_u32(&r);
    const v3d_guid build_id = xr_guid(&r);
    const uint64_t crypto_block_size = xr_u64(&r);
    const bool is_ext = (flags & V3D_ARCHIVE_FLAG_EXTENDED) != 0u;
    if (!xr_end(&r) || !magic_ok ||
        header_size != V3D_ARCHIVE_HEADER_BYTES ||
        revision != V3D_ARCHIVE_REVISION ||
        !v3dx_valid_flags(flags, crypto_block_size) ||
        !v3dx_valid_guid(build_id)) {
        return v3dx_fail(err_buf, err_cap, "Invalid V3D/V3DX header in type probe");
    }
    if (out_is_extended) *out_is_extended = is_ext;
    if (out_type) {
        *out_type = ((flags & V3DX_ARCHIVE_FLAG_TYPE_MASK) != 0u) ? V3D_TYPE_MODULE : V3D_TYPE_WORLD;
    }
    v3dx_set_err(err_buf, err_cap, "");
    return true;
}

bool v3dx_probe_archive_type_file(const char* path,
                                  V3dType* out_type, bool* out_is_extended,
                                  char* err_buf, size_t err_cap) {
    if (out_type) *out_type = V3D_TYPE_WORLD;
    if (out_is_extended) *out_is_extended = false;
    if (!path || !path[0]) return v3dx_fail(err_buf, err_cap, "Invalid V3DX path for type probe");
    FILE* f = fopen(path, "rb");
    if (!f) return v3dx_fail(err_buf, err_cap, "Could not open V3D/V3DX file for type probe");
    uint8_t hbuf[V3D_ARCHIVE_HEADER_BYTES];
    const size_t n = fread(hbuf, 1u, sizeof(hbuf), f);
    fclose(f);
    if (n != sizeof(hbuf)) return v3dx_fail(err_buf, err_cap, "Truncated V3D/V3DX header");
    return v3dx_probe_archive_type(hbuf, sizeof(hbuf), out_type, out_is_extended, err_buf, err_cap);
}

bool v3dx_encode_model_definition(const v3dx_model_definition* d, v3d_bytes* out,
                                  char* err_buf, size_t err_cap) {
    if (!out) return v3dx_fail(err_buf, err_cap, "Null output buffer");
    memset(out, 0, sizeof(*out));
    if (!d || d->bone_count > V3D_LIMIT_MAX_BONES || d->json.size == 0 || !d->json.data) {
        return v3dx_fail(err_buf, err_cap, "Invalid V3DX model definition");
    }
    v3dx_writer w;
    xw_init(&w, out, V3D_ARCHIVE_MAX_DIRECTORY_BYTES, 32u + d->json.size + d->bone_count * 32u);
    xw_member_header(&w, V3DX_MAGIC_DEFINITION, V3DX_MEMBER_VERSION_DEFINITION, V3D_MEMBER_FLAG_NONE);
    xw_count(&w, d->bone_count);
    for (size_t i = 0; i < d->bone_count; ++i) {
        if (d->bones[i].key.size == 0 || d->bones[i].value.size == 0) {
            v3d_free_bytes(out);
            return v3dx_fail(err_buf, err_cap, "Empty bone mapping in V3DX model definition");
        }
        xw_str(&w, &d->bones[i].key, V3D_MAX_NAME_BYTES);
        xw_str(&w, &d->bones[i].value, V3D_MAX_NAME_BYTES);
    }
    xw_str(&w, &d->json, V3D_MAX_STRING_BYTES);
    if (!w.ok) {
        v3d_free_bytes(out);
        return v3dx_fail(err_buf, err_cap, "V3DX model definition exceeded limits");
    }
    v3dx_set_err(err_buf, err_cap, "");
    return true;
}

bool v3dx_decode_model_definition(const uint8_t* data, size_t size, v3dx_model_definition* out,
                                  char* err_buf, size_t err_cap) {
    if (!out) return v3dx_fail(err_buf, err_cap, "Null output model definition");
    memset(out, 0, sizeof(*out));
    if (!data || size == 0 || size > V3D_ARCHIVE_MAX_DIRECTORY_BYTES) {
        return v3dx_fail(err_buf, err_cap, "Invalid V3DX model definition size");
    }
    v3dx_reader r;
    xr_init(&r, data, size);
    if (!xr_member_header(&r, V3DX_MAGIC_DEFINITION, V3DX_MEMBER_VERSION_DEFINITION, V3D_MEMBER_FLAG_NONE)) {
        return v3dx_fail(err_buf, err_cap, "Invalid V3DX model definition header");
    }
    v3dx_model_definition d;
    memset(&d, 0, sizeof(d));
    const uint32_t bones = xr_count(&r, V3D_LIMIT_MAX_BONES, 8u);
    if (!r.ok) return v3dx_fail(err_buf, err_cap, "Invalid V3DX definition bone count");
    if (bones > 0) {
        d.bones = (v3d_str_str_entry*)calloc(bones, sizeof(v3d_str_str_entry));
        if (!d.bones) return v3dx_fail(err_buf, err_cap, "Out of memory");
        d.bone_count = bones;
        for (uint32_t i = 0; i < bones; ++i) {
            d.bones[i].key   = xr_str(&r, V3D_MAX_NAME_BYTES);
            d.bones[i].value = xr_str(&r, V3D_MAX_NAME_BYTES);
            if (!r.ok || d.bones[i].key.size == 0 || d.bones[i].value.size == 0) {
                v3dx_free_model_definition(&d);
                return v3dx_fail(err_buf, err_cap, "Invalid V3DX bone mapping");
            }
        }
    }
    d.json = xr_str(&r, V3D_MAX_STRING_BYTES);
    if (!xr_end(&r) || d.json.size == 0) {
        v3dx_free_model_definition(&d);
        return v3dx_fail(err_buf, err_cap, "Truncated or invalid V3DX model definition");
    }
    *out = d;
    v3dx_set_err(err_buf, err_cap, "");
    return true;
}

bool v3dx_encode_json(const char* json, size_t json_len, v3d_bytes* out,
                      char* err_buf, size_t err_cap) {
    if (!out) return v3dx_fail(err_buf, err_cap, "Null output buffer");
    memset(out, 0, sizeof(*out));
    if (json_len > V3D_MAX_STRING_BYTES || (json_len > 0 && !json)) {
        return v3dx_fail(err_buf, err_cap, "Invalid V3DX JSON payload");
    }
    v3dx_writer w;
    xw_init(&w, out, V3D_ARCHIVE_MAX_DIRECTORY_BYTES, 16u + json_len);
    xw_member_header(&w, V3DX_MAGIC_JSON, V3DX_MEMBER_VERSION_JSON, V3D_MEMBER_FLAG_NONE);
    xw_str_view(&w, json, json_len, V3D_MAX_STRING_BYTES);
    if (!w.ok) {
        v3d_free_bytes(out);
        return v3dx_fail(err_buf, err_cap, "V3DX JSON exceeded limits");
    }
    v3dx_set_err(err_buf, err_cap, "");
    return true;
}

bool v3dx_decode_json(const uint8_t* data, size_t size, v3d_str* out,
                      char* err_buf, size_t err_cap) {
    if (!out) return v3dx_fail(err_buf, err_cap, "Null output JSON string");
    memset(out, 0, sizeof(*out));
    if (!data || size == 0 || size > V3D_ARCHIVE_MAX_DIRECTORY_BYTES) {
        return v3dx_fail(err_buf, err_cap, "Invalid V3DX JSON member size");
    }
    v3dx_reader r;
    xr_init(&r, data, size);
    if (!xr_member_header(&r, V3DX_MAGIC_JSON, V3DX_MEMBER_VERSION_JSON, V3D_MEMBER_FLAG_NONE)) {
        return v3dx_fail(err_buf, err_cap, "Invalid V3DX JSON header");
    }
    v3d_str s = xr_str(&r, V3D_MAX_STRING_BYTES);
    if (!xr_end(&r)) {
        v3d_free_str(&s);
        return v3dx_fail(err_buf, err_cap, "Truncated or invalid V3DX JSON member");
    }
    *out = s;
    v3dx_set_err(err_buf, err_cap, "");
    return true;
}

static bool v3dx_valid_sound_record(const v3dx_sound_record* s, uint64_t end) {
    char digits[33];
    v3d_guid_digits(s->uuid, digits);
    char def_name[96], wav_name[96];
    snprintf(def_name, sizeof(def_name), "sounds/%s/definition.json", digits);
    snprintf(wav_name, sizeof(wav_name), "sounds/%s/audio.wav", digits);
    return v3dx_valid_guid(s->uuid) &&
           v3dx_valid_name(&s->name) && v3dx_valid_name(&s->display_name) &&
           v3dx_str_eq_cstr(&s->definition_range.name, def_name) &&
           v3dx_str_eq_cstr(&s->wave_range.name, wav_name) &&
           v3d_valid_range(&s->definition_range, end, V3D_ARCHIVE_MAX_DIRECTORY_BYTES) &&
           v3d_valid_range(&s->wave_range, end, V3DX_LIMIT_MAX_WAVE_BYTES);
}

static bool v3dx_valid_model_record_basic(const v3d_model_record* m, uint64_t end) {
    char digits[33];
    v3d_guid_digits(m->uuid, digits);
    char def_name[96], meta_name[96], man_name[96];
    snprintf(def_name,  sizeof(def_name),  "models/%s/definition.dat", digits);
    snprintf(meta_name, sizeof(meta_name), "models/%s/metadata.dat",   digits);
    snprintf(man_name,  sizeof(man_name),  "models/%s/manifest.dat",   digits);
    const bool has_def = (m->definition_range.name.size > 0 || m->definition_range.stored_size > 0);
    return v3dx_valid_guid(m->uuid) &&
           v3dx_valid_name(&m->name) && v3dx_valid_name(&m->display_name) &&
           (!has_def || (v3dx_str_eq_cstr(&m->definition_range.name, def_name) &&
                         v3d_valid_range(&m->definition_range, end, V3D_ARCHIVE_MAX_DIRECTORY_BYTES))) &&
           v3dx_str_eq_cstr(&m->metadata_range.name, meta_name) &&
           v3dx_str_eq_cstr(&m->manifest_range.name, man_name) &&
           v3d_valid_range(&m->metadata_range, end, V3D_ARCHIVE_MAX_DIRECTORY_BYTES) &&
           v3d_valid_range(&m->manifest_range, end, V3D_ARCHIVE_MAX_DIRECTORY_BYTES);
}

bool v3dx_validate_directory(const v3dx_archive_directory* d, const v3d_archive_header* h,
                             char* err_buf, size_t err_cap) {
    if (!d || !h || h->revision != V3D_ARCHIVE_REVISION ||
        d->model_count != h->model_count || d->sound_count != h->sound_count ||
        d->model_count > V3D_LIMIT_MAX_ARCHIVE_MODELS ||
        d->sound_count > V3DX_LIMIT_MAX_ARCHIVE_SOUNDS ||
        (d->model_count > 0 && !d->models) ||
        (d->sound_count > 0 && !d->sounds)) {
        return v3dx_fail(err_buf, err_cap, "V3DX directory header/count mismatch");
    }
    if ((uint32_t)d->v3d_type > (uint32_t)V3D_TYPE_MODULE) {
        return v3dx_fail(err_buf, err_cap, "Invalid V3DX archive V3dType");
    }
    const bool is_ext = (h->flags & V3D_ARCHIVE_FLAG_EXTENDED) != 0u;
    if (!is_ext && (d->v3d_type != V3D_TYPE_WORLD || d->sound_count || d->config_range_count ||
                    d->script_range_count || d->config_range.stored_size || d->config_range.name.size)) {
        return v3dx_fail(err_buf, err_cap, "Extended data requires V3DX");
    }
    if (d->v3d_type != v3dx_header_archive_type(h)) {
        return v3dx_fail(err_buf, err_cap, "V3DX directory V3dType mismatches header flags");
    }
    if (is_ext) {
        const bool has_cfg = d->config_range.stored_size > 0u || d->config_range.name.size > 0u;
        if (has_cfg &&
            (d->config_range.name.size > V3D_MAX_NAME_BYTES || !v3d_suffix(d->config_range.name.data, d->config_range.name.size, ".json", 5u) ||
             !v3d_valid_range(&d->config_range, h->directory_offset, V3D_ARCHIVE_MAX_DIRECTORY_BYTES))) {
            return v3dx_fail(err_buf, err_cap, "V3DX extended directory config range invalid");
        }
        if ((d->config_range_count != 0u && d->config_range_count != V3DX_ARCHIVE_AUX_CONFIG_COUNT) ||
            (d->config_range_count > 0u && !d->config_ranges)) {
            return v3dx_fail(err_buf, err_cap, "V3DX extended directory config ranges invalid");
        }
        for (size_t i = 0; i < d->config_range_count; ++i) {
            if (d->config_ranges[i].name.size > V3D_MAX_NAME_BYTES || !v3d_suffix(d->config_ranges[i].name.data, d->config_ranges[i].name.size, ".json", 5u) ||
                !v3d_valid_range(&d->config_ranges[i], h->directory_offset, V3D_LIMIT_MAX_SCRIPT_BYTES)) {
                return v3dx_fail(err_buf, err_cap, "V3DX auxiliary config range invalid");
            }
        }
        if (d->script_range_count > V3DX_LIMIT_MAX_SCRIPTS ||
            (d->script_range_count > 0 && !d->script_ranges)) {
            return v3dx_fail(err_buf, err_cap, "V3DX script ranges exceed limits");
        }
        for (size_t i = 0; i < d->script_range_count; ++i) {
            const v3d_str* name = &d->script_ranges[i].name;
            if (!v3d_valid_range(&d->script_ranges[i], h->directory_offset, V3D_LIMIT_MAX_SCRIPT_BYTES) ||
                name->size < 14u || memcmp(name->data, "scripts/", 8u) || !v3d_suffix(name->data, name->size, ".luac", 5u))
                return v3dx_fail(err_buf, err_cap, "Invalid V3DX script range");
            for (size_t j = 0; j < i; ++j) {
                const v3d_str* prev = &d->script_ranges[j].name;
                if (v3dx_str_eq_ci(name->data, name->size, prev->data, prev->size))
                    return v3dx_fail(err_buf, err_cap, "Duplicate V3DX script member");
            }
        }
    }

    const size_t total_ids = d->model_count + d->sound_count;
    if (total_ids > 0) {
        v3d_guid* seen = (v3d_guid*)malloc(total_ids * sizeof(v3d_guid));
        if (!seen) return v3dx_fail(err_buf, err_cap, "Out of memory");
        size_t seen_n = 0;
        for (size_t i = 0; i < d->model_count; ++i) {
            if (!v3dx_valid_model_record_basic(&d->models[i], h->directory_offset)) {
                free(seen);
                return v3dx_fail(err_buf, err_cap, "Invalid V3DX model record");
            }
            seen[seen_n++] = d->models[i].uuid;
        }
        for (size_t i = 0; i < d->sound_count; ++i) {
            if (!v3dx_valid_sound_record(&d->sounds[i], h->directory_offset)) {
                free(seen);
                return v3dx_fail(err_buf, err_cap, "Invalid V3DX sound record");
            }
            seen[seen_n++] = d->sounds[i].uuid;
        }
        qsort(seen, seen_n, sizeof(v3d_guid), v3dx_guid_cmp);
        for (size_t i = 1; i < seen_n; ++i) {
            if (v3dx_guid_eq(seen[i - 1], seen[i])) {
                free(seen);
                return v3dx_fail(err_buf, err_cap, "Duplicate V3DX directory UUID");
            }
        }
        free(seen);
    }

    const size_t max_ivs = (is_ext ? (1u + d->config_range_count + d->script_range_count) : 0u) +
                           d->model_count * 3u + d->sound_count * 2u;
    if (max_ivs > 0) {
        v3dx_interval* ivs = (v3dx_interval*)malloc(max_ivs * sizeof(v3dx_interval));
        if (!ivs) return v3dx_fail(err_buf, err_cap, "Out of memory");
        size_t k = 0;
        if (is_ext) {
            if (d->config_range.stored_size > 0u) {
                ivs[k].offset = d->config_range.offset; ivs[k].size = d->config_range.stored_size; ++k;
            }
            for (size_t i = 0; i < d->config_range_count; ++i) {
                ivs[k].offset = d->config_ranges[i].offset; ivs[k].size = d->config_ranges[i].stored_size; ++k;
            }
            for (size_t i = 0; i < d->script_range_count; ++i) {
                ivs[k].offset = d->script_ranges[i].offset; ivs[k].size = d->script_ranges[i].stored_size; ++k;
            }
        }
        for (size_t i = 0; i < d->model_count; ++i) {
            if (d->models[i].definition_range.stored_size > 0) {
                ivs[k].offset = d->models[i].definition_range.offset;
                ivs[k].size   = d->models[i].definition_range.stored_size;
                ++k;
            }
            ivs[k].offset = d->models[i].metadata_range.offset; ivs[k].size = d->models[i].metadata_range.stored_size; ++k;
            ivs[k].offset = d->models[i].manifest_range.offset; ivs[k].size = d->models[i].manifest_range.stored_size; ++k;
        }
        for (size_t i = 0; i < d->sound_count; ++i) {
            ivs[k].offset = d->sounds[i].definition_range.offset; ivs[k].size = d->sounds[i].definition_range.stored_size; ++k;
            ivs[k].offset = d->sounds[i].wave_range.offset;       ivs[k].size = d->sounds[i].wave_range.stored_size; ++k;
        }
        const bool ok = v3dx_disjoint_intervals(ivs, k);
        free(ivs);
        if (!ok) return v3dx_fail(err_buf, err_cap, "Overlapping V3DX directory ranges");
    }
    v3dx_set_err(err_buf, err_cap, "");
    return true;
}

bool v3dx_encode_directory(const v3dx_archive_directory* d, uint64_t revision,
                           bool is_extended, v3d_bytes* out, char* err_buf, size_t err_cap) {
    if (!out) return v3dx_fail(err_buf, err_cap, "Null output buffer");
    memset(out, 0, sizeof(*out));
    if (!d || d->model_count > V3D_LIMIT_MAX_ARCHIVE_MODELS || d->sound_count > V3DX_LIMIT_MAX_ARCHIVE_SOUNDS) {
        return v3dx_fail(err_buf, err_cap, "V3DX directory counts exceed limits");
    }
    if (!is_extended) {
        if (d->v3d_type != V3D_TYPE_WORLD || d->sound_count || d->config_range_count ||
            d->script_range_count || d->config_range.stored_size || d->config_range.name.size)
            return v3dx_fail(err_buf, err_cap, "Extended data requires V3DX");
        v3d_archive_directory pure;
        pure.models = d->models;
        pure.model_count = d->model_count;
        return v3d_encode_directory(&pure, revision, out, err_buf, err_cap);
    }
    v3d_archive_header h;
    memset(&h, 0, sizeof(h));
    h.directory_offset = V3D_ARCHIVE_MAX_BYTES;
    h.revision         = revision;
    h.model_count      = (uint32_t)d->model_count;
    h.sound_count      = (uint32_t)d->sound_count;
    h.flags            = V3D_ARCHIVE_FLAG_EXTENDED |
                         (d->v3d_type == V3D_TYPE_MODULE ? V3DX_ARCHIVE_FLAG_TYPE_MASK : 0u);
    if (!v3dx_validate_directory(d, &h, err_buf, err_cap)) return false;

    const size_t est = 256u + d->model_count * 320u + d->sound_count * 160u;
    v3dx_writer w;
    xw_init(&w, out, V3D_ARCHIVE_MAX_DIRECTORY_BYTES, est);
    /* Pure V3D model directory prefix first so .v3d-only readers load all 3D models safely. */
    xw_count(&w, d->model_count);
    for (size_t i = 0; i < d->model_count; ++i) xw_model_record(&w, &d->models[i]);
    /* V3DX extended directory tail (ignored by pure .v3d readers). */
    xw_u32(&w, V3DX_MAGIC_EXT_DIR);
    xw_u32(&w, (uint32_t)d->v3d_type);
    xw_range(&w, &d->config_range);
    xw_count(&w, d->config_range_count);
    for (size_t i = 0; i < d->config_range_count; ++i) xw_range(&w, &d->config_ranges[i]);
    xw_count(&w, d->sound_count);
    for (size_t i = 0; i < d->sound_count; ++i) {
        const v3dx_sound_record* s = &d->sounds[i];
        xw_guid(&w, s->uuid);
        xw_u8(&w, 1u);
        xw_zeros(&w, 3u);
        xw_str(&w, &s->name, V3D_MAX_NAME_BYTES);
        xw_str(&w, &s->display_name, V3D_MAX_NAME_BYTES);
        xw_range(&w, &s->definition_range);
        xw_range(&w, &s->wave_range);
    }
    xw_count(&w, d->script_range_count);
    for (size_t i = 0; i < d->script_range_count; ++i) xw_range(&w, &d->script_ranges[i]);
    if (!w.ok) {
        v3d_free_bytes(out);
        return v3dx_fail(err_buf, err_cap, "V3DX directory exceeded limits");
    }
    v3dx_set_err(err_buf, err_cap, "");
    return true;
}

bool v3dx_decode_directory(const uint8_t* data, size_t size, const v3d_archive_header* h,
                           v3dx_archive_directory* out, char* err_buf, size_t err_cap) {
    if (!out) return v3dx_fail(err_buf, err_cap, "Null output directory");
    memset(out, 0, sizeof(*out));
    if (!data || !h || size > V3D_ARCHIVE_MAX_DIRECTORY_BYTES || size != h->directory_size) {
        return v3dx_fail(err_buf, err_cap, "V3DX directory data/size mismatch");
    }
    if ((h->flags & V3D_ARCHIVE_FLAG_EXTENDED) == 0u) {
        v3d_archive_directory pure;
        if (!v3d_decode_directory(data, size, h, &pure, err_buf, err_cap)) return false;
        out->models = pure.models;
        out->model_count = pure.model_count;
        return true;
    }
    if (v3d_crc32(data, size) != h->directory_crc) {
        return v3dx_fail(err_buf, err_cap, "V3DX directory CRC mismatch");
    }
    v3dx_reader r;
    xr_init(&r, data, size);
    v3dx_archive_directory d;
    memset(&d, 0, sizeof(d));

    /* Decode pure V3D model directory prefix first. */
    const uint32_t count = xr_count(&r, V3D_LIMIT_MAX_ARCHIVE_MODELS, 200u);
    if (!r.ok || count != h->model_count) {
        v3dx_free_archive_directory(&d);
        return v3dx_fail(err_buf, err_cap, "V3DX directory model count mismatch");
    }
    if (count > 0) {
        d.models = (v3d_model_record*)calloc(count, sizeof(v3d_model_record));
        if (!d.models) { v3dx_free_archive_directory(&d); return v3dx_fail(err_buf, err_cap, "Out of memory"); }
        d.model_count = count;
        for (uint32_t i = 0; i < count; ++i) {
            if (!xr_model_record(&r, &d.models[i])) {
                v3dx_free_archive_directory(&d);
                return v3dx_fail(err_buf, err_cap, "Truncated V3DX model directory row");
            }
        }
    }

    /* Decode V3DX extended directory tail. */
    const uint32_t ext_magic = xr_u32(&r);
    if (!r.ok || ext_magic != V3DX_MAGIC_EXT_DIR) {
        v3dx_free_archive_directory(&d);
        return v3dx_fail(err_buf, err_cap, "Invalid V3DX extended directory signature");
    }
    const uint32_t raw_type = xr_u32(&r);
    if (!r.ok || raw_type > (uint32_t)V3D_TYPE_MODULE) {
        v3dx_free_archive_directory(&d);
        return v3dx_fail(err_buf, err_cap, "Invalid V3DX directory V3dType");
    }
    d.v3d_type = (V3dType)raw_type;
    d.config_range = xr_range(&r);
    const uint32_t cfg_count = xr_count(&r, V3DX_ARCHIVE_AUX_CONFIG_COUNT, 1u);
    if (!r.ok || (cfg_count != 0u && cfg_count != V3DX_ARCHIVE_AUX_CONFIG_COUNT)) {
        v3dx_free_archive_directory(&d);
        return v3dx_fail(err_buf, err_cap, "V3DX directory config count invalid");
    }
    if (cfg_count > 0u) {
        d.config_ranges = (v3d_range*)calloc(cfg_count, sizeof(v3d_range));
        if (!d.config_ranges) { v3dx_free_archive_directory(&d); return v3dx_fail(err_buf, err_cap, "Out of memory"); }
        d.config_range_count = cfg_count;
        for (uint32_t i = 0; i < cfg_count; ++i) d.config_ranges[i] = xr_range(&r);
    }

    const uint32_t sounds = xr_count(&r, V3DX_LIMIT_MAX_ARCHIVE_SOUNDS, 100u);
    if (!r.ok || sounds != h->sound_count) {
        v3dx_free_archive_directory(&d);
        return v3dx_fail(err_buf, err_cap, "V3DX directory sound count mismatch");
    }
    if (sounds > 0) {
        d.sounds = (v3dx_sound_record*)calloc(sounds, sizeof(v3dx_sound_record));
        if (!d.sounds) { v3dx_free_archive_directory(&d); return v3dx_fail(err_buf, err_cap, "Out of memory"); }
        d.sound_count = sounds;
        for (uint32_t i = 0; i < sounds; ++i) {
            v3dx_sound_record* s = &d.sounds[i];
            s->uuid = xr_guid(&r);
            const uint8_t type = xr_u8(&r);
            xr_expect_zeros(&r, 3u);
            s->name             = xr_str(&r, V3D_MAX_NAME_BYTES);
            s->display_name     = xr_str(&r, V3D_MAX_NAME_BYTES);
            s->definition_range = xr_range(&r);
            s->wave_range       = xr_range(&r);
            if (!r.ok || type != 1u) {
                v3dx_free_archive_directory(&d);
                return v3dx_fail(err_buf, err_cap, "Invalid V3DX sound directory row");
            }
        }
    }

    const uint32_t sc = xr_count(&r, V3DX_LIMIT_MAX_SCRIPTS, 16u);
    if (!r.ok) {
        v3dx_free_archive_directory(&d);
        return v3dx_fail(err_buf, err_cap, "Invalid V3DX script count");
    }
    if (sc > 0) {
        d.script_ranges = (v3d_range*)calloc(sc, sizeof(v3d_range));
        if (!d.script_ranges) { v3dx_free_archive_directory(&d); return v3dx_fail(err_buf, err_cap, "Out of memory"); }
        d.script_range_count = sc;
        for (uint32_t i = 0; i < sc; ++i) d.script_ranges[i] = xr_range(&r);
    }
    if (!xr_end(&r) || !v3dx_validate_directory(&d, h, err_buf, err_cap)) {
        v3dx_free_archive_directory(&d);
        return false;
    }
    *out = d;
    v3dx_set_err(err_buf, err_cap, "");
    return true;
}

/* ============================================================================
 * 4. Extended Archive Reader & Writer
 * ============================================================================ */

struct v3dx_archive_reader {
    FILE* file;
    v3d_read_at_fn read_fn;
    void* read_user_data;
    v3d_decompress_fn decompress_fn;
    void* decompress_user_data;
    uint64_t file_size;
    v3d_archive_limits limits;
    v3d_archive_header header;
    v3dx_archive_directory directory;
    size_t* model_hash;
    size_t model_hash_cap;
    size_t* sound_hash;
    size_t sound_hash_cap;
    bool open;
    bool extended;
};

static size_t v3dx_hash_guid(v3d_guid g) {
    uint64_t x = ((uint64_t)g.v[0] << 32) | (uint64_t)g.v[1];
    uint64_t y = ((uint64_t)g.v[2] << 32) | (uint64_t)g.v[3];
    uint64_t h = x ^ (y * UINT64_C(0x9E3779B97F4A7C15));
    h ^= h >> 30;
    h *= UINT64_C(0xBF58476D1CE4E5B9);
    h ^= h >> 27;
    h *= UINT64_C(0x94D049BB133111EB);
    h ^= h >> 31;
    return (size_t)h;
}

static size_t v3dx_next_pow2(size_t n) {
    size_t cap = 16u;
    while (cap < n && cap <= (SIZE_MAX >> 1)) cap <<= 1;
    return cap;
}

static bool v3dx_stdio_read_at(void* user_data, uint64_t offset, uint8_t* dst, size_t size) {
    FILE* f = (FILE*)user_data;
    if (!f) return false;
#if defined(_WIN32)
    if (_fseeki64(f, (__int64)offset, SEEK_SET) != 0) return false;
#else
    if (fseeko(f, (off_t)offset, SEEK_SET) != 0) return false;
#endif
    return size == 0 || fread(dst, 1u, size, f) == size;
}

v3dx_archive_reader* v3dx_archive_reader_create(void) {
    return (v3dx_archive_reader*)calloc(1u, sizeof(v3dx_archive_reader));
}

void v3dx_archive_reader_close(v3dx_archive_reader* reader) {
    if (!reader) return;
    if (reader->file) { fclose(reader->file); reader->file = NULL; }
    v3dx_free_archive_directory(&reader->directory);
    free(reader->model_hash); reader->model_hash = NULL; reader->model_hash_cap = 0;
    free(reader->sound_hash); reader->sound_hash = NULL; reader->sound_hash_cap = 0;
    memset(&reader->header, 0, sizeof(reader->header));
    reader->read_fn = NULL;
    reader->read_user_data = NULL;
    reader->decompress_fn = NULL;
    reader->decompress_user_data = NULL;
    reader->file_size = 0;
    reader->open = false;
    reader->extended = false;
}

void v3dx_archive_reader_destroy(v3dx_archive_reader* reader) {
    if (!reader) return;
    v3dx_archive_reader_close(reader);
    free(reader);
}

bool v3dx_archive_reader_is_open(const v3dx_archive_reader* reader) {
    return reader && reader->open;
}

bool v3dx_archive_reader_is_extended(const v3dx_archive_reader* reader) {
    return reader && reader->open && reader->extended;
}

V3dType v3dx_archive_reader_type(const v3dx_archive_reader* reader) {
    if (!reader || !reader->open) return V3D_TYPE_WORLD;
    return reader->directory.v3d_type;
}

const v3d_archive_header* v3dx_archive_reader_header(const v3dx_archive_reader* reader) {
    return (reader && reader->open) ? &reader->header : NULL;
}

const v3dx_archive_directory* v3dx_archive_reader_directory(const v3dx_archive_reader* reader) {
    return (reader && reader->open) ? &reader->directory : NULL;
}

bool v3dx_archive_reader_open(v3dx_archive_reader* reader,
                              v3d_read_at_fn read_fn, void* read_user_data,
                              uint64_t file_size,
                              v3d_decompress_fn decompress_fn, void* decompress_user_data,
                              const v3d_archive_limits* limits,
                              char* err_buf, size_t err_cap) {
    if (!reader || !read_fn) return v3dx_fail(err_buf, err_cap, "Invalid V3DX reader or callback");
    v3dx_archive_reader_close(reader);

    v3d_archive_limits lim;
    lim.directory_bytes = limits && limits->directory_bytes ? limits->directory_bytes : V3D_ARCHIVE_MAX_DIRECTORY_BYTES;
    lim.member_bytes    = limits && limits->member_bytes    ? limits->member_bytes    : V3D_MAX_MEMBER_BYTES;

    uint8_t hbuf[V3D_ARCHIVE_HEADER_BYTES];
    if (!read_fn(read_user_data, 0u, hbuf, sizeof(hbuf))) {
        return v3dx_fail(err_buf, err_cap, "Failed to read V3D/V3DX header");
    }
    v3d_archive_header h;
    bool is_ext = false;
    if (!v3dx_decode_header(hbuf, sizeof(hbuf), file_size, &h, &is_ext, err_buf, err_cap)) {
        return false;
    }
    if (h.directory_size > lim.directory_bytes) {
        return v3dx_fail(err_buf, err_cap, "V3D/V3DX directory exceeds reader limit");
    }
    uint8_t* dbuf = (uint8_t*)malloc((size_t)h.directory_size);
    if (!dbuf) return v3dx_fail(err_buf, err_cap, "Out of memory");
    if (!read_fn(read_user_data, h.directory_offset, dbuf, (size_t)h.directory_size)) {
        free(dbuf);
        return v3dx_fail(err_buf, err_cap, "Failed to read V3D/V3DX directory");
    }
    v3dx_archive_directory d;
    const bool ok = v3dx_decode_directory(dbuf, (size_t)h.directory_size, &h, &d, err_buf, err_cap);
    free(dbuf);
    if (!ok) return false;

    reader->read_fn = read_fn;
    reader->read_user_data = read_user_data;
    reader->decompress_fn = decompress_fn;
    reader->decompress_user_data = decompress_user_data;
    reader->file_size = file_size;
    reader->limits = lim;
    if (d.model_count > 0) {
        const size_t cap = v3dx_next_pow2(d.model_count * 2u);
        size_t* tbl = (size_t*)calloc(cap, sizeof(size_t));
        if (tbl) {
            const size_t mask = cap - 1u;
            for (size_t i = 0; i < d.model_count; ++i) {
                size_t slot = v3dx_hash_guid(d.models[i].uuid) & mask;
                while (tbl[slot] != 0u) slot = (slot + 1u) & mask;
                tbl[slot] = i + 1u;
            }
            reader->model_hash = tbl;
            reader->model_hash_cap = cap;
        }
    }
    if (d.sound_count > 0) {
        const size_t cap = v3dx_next_pow2(d.sound_count * 2u);
        size_t* tbl = (size_t*)calloc(cap, sizeof(size_t));
        if (tbl) {
            const size_t mask = cap - 1u;
            for (size_t i = 0; i < d.sound_count; ++i) {
                size_t slot = v3dx_hash_guid(d.sounds[i].uuid) & mask;
                while (tbl[slot] != 0u) slot = (slot + 1u) & mask;
                tbl[slot] = i + 1u;
            }
            reader->sound_hash = tbl;
            reader->sound_hash_cap = cap;
        }
    }
    reader->header = h;
    reader->directory = d;
    reader->open = true;
    reader->extended = is_ext;
    v3dx_set_err(err_buf, err_cap, "");
    return true;
}

bool v3dx_archive_reader_open_file(v3dx_archive_reader* reader,
                                   const char* path,
                                   v3d_decompress_fn decompress_fn, void* decompress_user_data,
                                   const v3d_archive_limits* limits,
                                   char* err_buf, size_t err_cap) {
    if (!reader || !path || !path[0]) return v3dx_fail(err_buf, err_cap, "Invalid V3DX path");
    v3dx_archive_reader_close(reader);
    FILE* f = fopen(path, "rb");
    if (!f) return v3dx_fail(err_buf, err_cap, "Could not open V3D/V3DX file");
#if defined(_WIN32)
    if (_fseeki64(f, 0, SEEK_END) != 0) { fclose(f); return v3dx_fail(err_buf, err_cap, "Seek failed"); }
    const __int64 sz = _ftelli64(f);
#else
    if (fseeko(f, 0, SEEK_END) != 0) { fclose(f); return v3dx_fail(err_buf, err_cap, "Seek failed"); }
    const off_t sz = ftello(f);
#endif
    if (sz < 0) { fclose(f); return v3dx_fail(err_buf, err_cap, "Invalid file size"); }
    if (!v3dx_archive_reader_open(reader, v3dx_stdio_read_at, f, (uint64_t)sz,
                                  decompress_fn, decompress_user_data, limits, err_buf, err_cap)) {
        fclose(f);
        return false;
    }
    reader->file = f;
    return true;
}

const v3d_model_record* v3dx_archive_reader_find_model(const v3dx_archive_reader* reader, v3d_guid id) {
    if (!reader || !reader->open || reader->directory.model_count == 0u) return NULL;
    if (reader->model_hash && reader->model_hash_cap > 0u) {
        const size_t mask = reader->model_hash_cap - 1u;
        size_t slot = v3dx_hash_guid(id) & mask;
        for (;;) {
            const size_t entry = reader->model_hash[slot];
            if (entry == 0u) return NULL;
            const v3d_model_record* m = &reader->directory.models[entry - 1u];
            if (v3dx_guid_eq(m->uuid, id)) return m;
            slot = (slot + 1u) & mask;
        }
    }
    for (size_t i = 0; i < reader->directory.model_count; ++i) {
        if (v3dx_guid_eq(reader->directory.models[i].uuid, id)) return &reader->directory.models[i];
    }
    return NULL;
}

const v3dx_sound_record* v3dx_archive_reader_find_sound(const v3dx_archive_reader* reader, v3d_guid id) {
    if (!reader || !reader->open || reader->directory.sound_count == 0u) return NULL;
    if (reader->sound_hash && reader->sound_hash_cap > 0u) {
        const size_t mask = reader->sound_hash_cap - 1u;
        size_t slot = v3dx_hash_guid(id) & mask;
        for (;;) {
            const size_t entry = reader->sound_hash[slot];
            if (entry == 0u) return NULL;
            const v3dx_sound_record* s = &reader->directory.sounds[entry - 1u];
            if (v3dx_guid_eq(s->uuid, id)) return s;
            slot = (slot + 1u) & mask;
        }
    }
    for (size_t i = 0; i < reader->directory.sound_count; ++i) {
        if (v3dx_guid_eq(reader->directory.sounds[i].uuid, id)) return &reader->directory.sounds[i];
    }
    return NULL;
}

bool v3dx_archive_reader_read_member(const v3dx_archive_reader* reader,
                                     const v3d_range* member,
                                     v3d_bytes* out,
                                     char* err_buf, size_t err_cap) {
    if (!out) return v3dx_fail(err_buf, err_cap, "Null output buffer");
    memset(out, 0, sizeof(*out));
    if (!reader || !reader->open || !member) return v3dx_fail(err_buf, err_cap, "Reader not open or null member");
    if (!v3d_valid_range(member, reader->header.directory_offset, reader->limits.member_bytes)) {
        return v3dx_fail(err_buf, err_cap, "V3DX member range out of bounds");
    }
    if (member->stored_size > SIZE_MAX || member->uncompressed_size > SIZE_MAX ||
        (member->codec != V3D_CODEC_STORED && (member->codec != V3D_CODEC_ZLIB || !reader->decompress_fn)))
        return v3dx_fail(err_buf, err_cap, "Unsupported V3DX member codec or size");
    uint8_t* stored = (uint8_t*)malloc((size_t)member->stored_size);
    if (!stored) return v3dx_fail(err_buf, err_cap, "Out of memory");
    if (!reader->read_fn(reader->read_user_data, member->offset, stored, (size_t)member->stored_size)) {
        free(stored);
        return v3dx_fail(err_buf, err_cap, "Failed to read V3DX member bytes");
    }
    if (member->codec == V3D_CODEC_STORED) {
        if (v3d_crc32(stored, (size_t)member->stored_size) != member->crc) {
            free(stored);
            return v3dx_fail(err_buf, err_cap, "V3DX member CRC mismatch");
        }
        out->data = stored;
        out->size = (size_t)member->stored_size;
        out->capacity = (size_t)member->stored_size;
        v3dx_set_err(err_buf, err_cap, "");
        return true;
    }
    if (member->codec == V3D_CODEC_ZLIB && reader->decompress_fn) {
        uint8_t* raw = (uint8_t*)malloc((size_t)member->uncompressed_size);
        if (!raw) { free(stored); return v3dx_fail(err_buf, err_cap, "Out of memory"); }
        const bool ok = reader->decompress_fn(reader->decompress_user_data,
                                              stored, (size_t)member->stored_size,
                                              raw, (size_t)member->uncompressed_size,
                                              err_buf, err_cap);
        free(stored);
        if (!ok || v3d_crc32(raw, (size_t)member->uncompressed_size) != member->crc) {
            free(raw);
            return v3dx_fail(err_buf, err_cap, "V3DX compressed member decode/CRC failed");
        }
        out->data = raw;
        out->size = (size_t)member->uncompressed_size;
        out->capacity = (size_t)member->uncompressed_size;
        v3dx_set_err(err_buf, err_cap, "");
        return true;
    }
    free(stored);
    return v3dx_fail(err_buf, err_cap, "Unsupported V3DX member codec");
}

bool v3dx_archive_reader_read_json(const v3dx_archive_reader* reader,
                                   const v3d_range* member,
                                   v3d_str* out,
                                   char* err_buf, size_t err_cap) {
    v3d_bytes data;
    if (!v3dx_archive_reader_read_member(reader, member, &data, err_buf, err_cap)) return false;
    const bool ok = v3dx_decode_json(data.data, data.size, out, err_buf, err_cap);
    v3d_free_bytes(&data);
    return ok;
}

bool v3dx_archive_reader_read_metadata(const v3dx_archive_reader* reader,
                                       const v3d_model_record* model,
                                       v3d_model_metadata* out,
                                       char* err_buf, size_t err_cap) {
    if (!model || !out) return v3dx_fail(err_buf, err_cap, "Null model or metadata output");
    v3d_bytes raw;
    if (!v3dx_archive_reader_read_member(reader, &model->metadata_range, &raw, err_buf, err_cap)) return false;
    const bool ok = v3d_decode_model_metadata(raw.data, raw.size, out, err_buf, err_cap);
    v3d_free_bytes(&raw);
    return ok;
}

bool v3dx_archive_reader_read_manifest(const v3dx_archive_reader* reader,
                                       const v3d_model_record* model,
                                       v3d_manifest* out,
                                       char* err_buf, size_t err_cap) {
    if (!model || !out) return v3dx_fail(err_buf, err_cap, "Null model or manifest output");
    v3d_bytes raw;
    if (!v3dx_archive_reader_read_member(reader, &model->manifest_range, &raw, err_buf, err_cap)) return false;
    const bool ok = v3d_decode_manifest(raw.data, raw.size, out, err_buf, err_cap);
    v3d_free_bytes(&raw);
    return ok;
}

struct v3dx_archive_writer {
    FILE* file;
    uint64_t cursor;
    bool open;
};

v3dx_archive_writer* v3dx_archive_writer_create(void) {
    return (v3dx_archive_writer*)calloc(1u, sizeof(v3dx_archive_writer));
}

void v3dx_archive_writer_destroy(v3dx_archive_writer* writer) {
    if (!writer) return;
    if (writer->file) fclose(writer->file);
    free(writer);
}

bool v3dx_archive_writer_open_file(v3dx_archive_writer* writer, const char* path,
                                   char* err_buf, size_t err_cap) {
    if (!writer || !path || !path[0]) return v3dx_fail(err_buf, err_cap, "Invalid V3DX writer path");
    if (writer->file) { fclose(writer->file); writer->file = NULL; writer->open = false; }
    FILE* f = fopen(path, "wb");
    if (!f) return v3dx_fail(err_buf, err_cap, "Could not create V3DX output file");
    uint8_t zeros[V3D_ARCHIVE_HEADER_BYTES];
    memset(zeros, 0, sizeof(zeros));
    if (fwrite(zeros, 1u, sizeof(zeros), f) != sizeof(zeros)) {
        fclose(f);
        return v3dx_fail(err_buf, err_cap, "Failed to reserve V3DX header");
    }
    writer->file = f;
    writer->cursor = V3D_ARCHIVE_HEADER_BYTES;
    writer->open = true;
    v3dx_set_err(err_buf, err_cap, "");
    return true;
}

static bool v3dx_writer_align(v3dx_archive_writer* writer, char* err_buf, size_t err_cap) {
    const uint64_t rem = writer->cursor % V3D_ARCHIVE_ALIGNMENT;
    if (rem == 0u) return true;
    const size_t pad = (size_t)(V3D_ARCHIVE_ALIGNMENT - rem);
    if (writer->cursor > V3D_ARCHIVE_MAX_BYTES - (uint64_t)pad) {
        return v3dx_fail(err_buf, err_cap, "V3DX archive size limit exceeded");
    }
    static const uint8_t zeros[V3D_ARCHIVE_ALIGNMENT] = {0};
    if (fwrite(zeros, 1u, pad, writer->file) != pad) {
        return v3dx_fail(err_buf, err_cap, "Failed to write V3DX alignment padding");
    }
    writer->cursor += (uint64_t)pad;
    return true;
}

bool v3dx_archive_writer_add_member(v3dx_archive_writer* writer,
                                    const char* name,
                                    const uint8_t* data, size_t data_size,
                                    v3d_range* out,
                                    char* err_buf, size_t err_cap) {
    if (!writer || !writer->open || !name || !out || data_size == 0 || !data) {
        return v3dx_fail(err_buf, err_cap, "Invalid V3DX writer member arguments");
    }
    memset(out, 0, sizeof(*out));
    const size_t nlen = strlen(name);
    if (!v3d_safe_member_name(name, nlen)) return v3dx_fail(err_buf, err_cap, "Unsafe V3DX member name");
    if (!v3dx_writer_align(writer, err_buf, err_cap)) return false;
    if ((uint64_t)data_size > V3D_ARCHIVE_MAX_BYTES || writer->cursor > V3D_ARCHIVE_MAX_BYTES - (uint64_t)data_size) {
        return v3dx_fail(err_buf, err_cap, "V3DX archive size limit exceeded");
    }
    const uint64_t offset = writer->cursor;
    if (fwrite(data, 1u, data_size, writer->file) != data_size) {
        return v3dx_fail(err_buf, err_cap, "Failed to write V3DX member payload");
    }
    writer->cursor += (uint64_t)data_size;
    out->name.data = (char*)malloc(nlen + 1u);
    if (!out->name.data) return v3dx_fail(err_buf, err_cap, "Out of memory");
    memcpy(out->name.data, name, nlen + 1u);
    out->name.size = nlen;
    out->offset = offset;
    out->stored_size = (uint64_t)data_size;
    out->uncompressed_size = (uint64_t)data_size;
    out->crc = v3d_crc32(data, data_size);
    out->codec = V3D_CODEC_STORED;
    v3dx_set_err(err_buf, err_cap, "");
    return true;
}

bool v3dx_archive_writer_add_json(v3dx_archive_writer* writer,
                                  const char* name,
                                  const char* json, size_t json_len,
                                  v3d_range* out,
                                  char* err_buf, size_t err_cap) {
    v3d_bytes encoded;
    if (!v3dx_encode_json(json, json_len, &encoded, err_buf, err_cap)) return false;
    const bool ok = v3dx_archive_writer_add_member(writer, name, encoded.data, encoded.size, out, err_buf, err_cap);
    v3d_free_bytes(&encoded);
    return ok;
}

bool v3dx_archive_writer_finish(v3dx_archive_writer* writer,
                                const v3dx_archive_directory* directory,
                                v3d_guid build_id,
                                char* err_buf, size_t err_cap) {
    if (!writer || !writer->open || !directory || !v3dx_valid_guid(build_id)) {
        return v3dx_fail(err_buf, err_cap, "Invalid V3DX writer finish arguments");
    }
    const bool is_ext = v3dx_directory_has_extended_data(directory);
    v3d_bytes dir_bytes;
    if (!v3dx_encode_directory(directory, V3D_ARCHIVE_REVISION, is_ext, &dir_bytes, err_buf, err_cap)) {
        return false;
    }
    if (!v3dx_writer_align(writer, err_buf, err_cap)) { v3d_free_bytes(&dir_bytes); return false; }
    const uint64_t dir_offset = writer->cursor;
    v3d_archive_header h;
    memset(&h, 0, sizeof(h));
    h.revision         = V3D_ARCHIVE_REVISION;
    h.directory_offset = dir_offset;
    h.directory_size   = (uint64_t)dir_bytes.size;
    h.directory_crc    = v3d_crc32(dir_bytes.data, dir_bytes.size);
    h.model_count      = (uint32_t)directory->model_count;
    h.sound_count      = (uint32_t)directory->sound_count;
    h.build_id         = build_id;
    h.flags            = is_ext
        ? (V3D_ARCHIVE_FLAG_EXTENDED | (directory->v3d_type == V3D_TYPE_MODULE ? V3DX_ARCHIVE_FLAG_TYPE_MASK : 0u))
        : 0u;
    if (!v3dx_validate_directory(directory, &h, err_buf, err_cap)) {
        v3d_free_bytes(&dir_bytes);
        return false;
    }
    if (fwrite(dir_bytes.data, 1u, dir_bytes.size, writer->file) != dir_bytes.size) {
        v3d_free_bytes(&dir_bytes);
        return v3dx_fail(err_buf, err_cap, "Failed to write V3DX directory");
    }
    v3d_free_bytes(&dir_bytes);

    v3d_bytes hdr_bytes;
    if (!v3dx_encode_header(&h, &hdr_bytes, err_buf, err_cap)) return false;
#if defined(_WIN32)
    const bool seek_ok = (_fseeki64(writer->file, 0, SEEK_SET) == 0);
#else
    const bool seek_ok = (fseeko(writer->file, 0, SEEK_SET) == 0);
#endif
    const bool write_ok = seek_ok && (fwrite(hdr_bytes.data, 1u, hdr_bytes.size, writer->file) == hdr_bytes.size);
    v3d_free_bytes(&hdr_bytes);
    const bool close_ok = (fclose(writer->file) == 0);
    writer->file = NULL;
    writer->open = false;
    if (!write_ok || !close_ok) return v3dx_fail(err_buf, err_cap, "Failed to finalize V3DX header");
    v3dx_set_err(err_buf, err_cap, "");
    return true;
}

/* ============================================================================
 * 4B. Fixed-Key Custom Node Stream ('CSTM', Zero-Copy Skip-By-Length)
 * ============================================================================ */

bool v3dx_custom_node_key_valid(const char* key, size_t len) {
    if (!key || len == 0u || len >= V3DX_CUSTOM_NODE_KEY_BYTES || !v3d_utf8_valid(key, len)) return false;
    for (size_t i = 0; i < len; ++i) {
        const unsigned char ch = (unsigned char)key[i];
        if (ch < 0x20u || ch == 0x7Fu) return false;
    }
    return true;
}

static bool v3dx_validate_fixed_key_slot(const char slot[V3DX_CUSTOM_NODE_KEY_BYTES]) {
    if (slot[0] == '\0' || slot[V3DX_CUSTOM_NODE_KEY_BYTES - 1u] != '\0') return false;
    const size_t length = strnlen(slot, V3DX_CUSTOM_NODE_KEY_BYTES);
    if (!v3dx_custom_node_key_valid(slot, length)) return false;
    for (size_t i = length + 1u; i < V3DX_CUSTOM_NODE_KEY_BYTES; ++i)
        if (slot[i] != 0) return false;
    return true;
}

bool v3dx_encode_custom_nodes(const v3dx_custom_node* nodes, size_t count,
                              v3d_bytes* out, char* err_buf, size_t err_cap) {
    if (!out) return v3dx_fail(err_buf, err_cap, "Null CSTM output buffer");
    memset(out, 0, sizeof(*out));
    if (count > V3DX_LIMIT_MAX_CUSTOM_NODES || (count > 0u && !nodes)) {
        return v3dx_fail(err_buf, err_cap, "Invalid CSTM custom node count");
    }

    size_t total_est = V3DX_CUSTOM_NODE_STREAM_HEADER_BYTES;
    for (size_t i = 0; i < count; ++i) {
        const size_t klen = strnlen(nodes[i].key, V3DX_CUSTOM_NODE_KEY_BYTES);
        if (!v3dx_custom_node_key_valid(nodes[i].key, klen)) {
            return v3dx_fail(err_buf, err_cap, "Invalid CSTM custom node key");
        }
        if ((nodes[i].data.size > 0u && !nodes[i].data.data) ||
            (uint64_t)nodes[i].data.size > V3DX_LIMIT_MAX_CUSTOM_DATA_BYTES) {
            return v3dx_fail(err_buf, err_cap, "Invalid CSTM custom node payload");
        }
        const size_t entry_bytes = V3DX_CUSTOM_NODE_ENTRY_HEADER_BYTES + nodes[i].data.size;
        if (entry_bytes < nodes[i].data.size || total_est > SIZE_MAX - entry_bytes || total_est > V3D_MAX_MEMBER_BYTES - entry_bytes) {
            return v3dx_fail(err_buf, err_cap, "CSTM custom node stream size overflow");
        }
        total_est += entry_bytes;
    }

    v3dx_writer w;
    xw_init(&w, out, V3D_MAX_MEMBER_BYTES, total_est);
    xw_u32(&w, V3DX_MAGIC_CUSTOM);
    xw_u32(&w, V3DX_MEMBER_VERSION_CUSTOM);
    xw_u32(&w, 0u);
    xw_u32(&w, (uint32_t)count);

    for (size_t i = 0; i < count; ++i) {
        char fixed_key[V3DX_CUSTOM_NODE_KEY_BYTES];
        memset(fixed_key, 0, sizeof(fixed_key));
        const size_t klen = strnlen(nodes[i].key, V3DX_CUSTOM_NODE_KEY_BYTES - 1u);
        memcpy(fixed_key, nodes[i].key, klen);
        xw_raw(&w, (const uint8_t*)fixed_key, V3DX_CUSTOM_NODE_KEY_BYTES);
        xw_u32(&w, nodes[i].flags);
        xw_u32(&w, 0u);
        xw_u64(&w, (uint64_t)nodes[i].data.size);
        if (nodes[i].data.size > 0u) {
            xw_raw(&w, nodes[i].data.data, nodes[i].data.size);
        }
    }

    if (!w.ok) {
        v3d_free_bytes(out);
        return v3dx_fail(err_buf, err_cap, "Failed to encode CSTM custom node stream");
    }
    v3dx_set_err(err_buf, err_cap, "");
    return true;
}

bool v3dx_encode_custom_node(const char* key, uint32_t flags,
                             const uint8_t* data, size_t data_len,
                             v3d_bytes* out, char* err_buf, size_t err_cap) {
    if (!out) return v3dx_fail(err_buf, err_cap, "Null CSTM output buffer");
    memset(out, 0, sizeof(*out));
    if (!key) return v3dx_fail(err_buf, err_cap, "Null CSTM custom node key");
    const size_t klen = strnlen(key, V3DX_CUSTOM_NODE_KEY_BYTES);
    if (!v3dx_custom_node_key_valid(key, klen)) {
        return v3dx_fail(err_buf, err_cap, "Invalid CSTM custom node key");
    }
    if (data_len > V3DX_LIMIT_MAX_CUSTOM_DATA_BYTES || (data_len > 0u && !data)) {
        return v3dx_fail(err_buf, err_cap, "Invalid CSTM custom node payload");
    }
    const size_t total_est = V3DX_CUSTOM_NODE_STREAM_HEADER_BYTES + V3DX_CUSTOM_NODE_ENTRY_HEADER_BYTES + data_len;
    if (total_est > V3D_MAX_MEMBER_BYTES) {
        return v3dx_fail(err_buf, err_cap, "CSTM stream exceeds member size limit");
    }
    v3dx_writer w;
    xw_init(&w, out, V3D_MAX_MEMBER_BYTES, total_est);
    xw_u32(&w, V3DX_MAGIC_CUSTOM);
    xw_u32(&w, V3DX_MEMBER_VERSION_CUSTOM);
    xw_u32(&w, 0u);
    xw_u32(&w, 1u);
    char fixed_key[V3DX_CUSTOM_NODE_KEY_BYTES];
    memset(fixed_key, 0, sizeof(fixed_key));
    memcpy(fixed_key, key, klen);
    xw_raw(&w, (const uint8_t*)fixed_key, V3DX_CUSTOM_NODE_KEY_BYTES);
    xw_u32(&w, flags);
    xw_u32(&w, 0u);
    xw_u64(&w, (uint64_t)data_len);
    if (data_len > 0u) {
        xw_raw(&w, data, data_len);
    }
    if (!w.ok) {
        v3d_free_bytes(out);
        return v3dx_fail(err_buf, err_cap, "Failed to encode CSTM custom node stream");
    }
    v3dx_set_err(err_buf, err_cap, "");
    return true;
}

bool v3dx_custom_node_cursor_init(const uint8_t* stream, size_t stream_size,
                                  v3dx_custom_node_cursor* out_cursor,
                                  char* err_buf, size_t err_cap) {
    if (!out_cursor) return v3dx_fail(err_buf, err_cap, "Null CSTM cursor");
    memset(out_cursor, 0, sizeof(*out_cursor));
    if (!stream || stream_size < V3DX_CUSTOM_NODE_STREAM_HEADER_BYTES) {
        return v3dx_fail(err_buf, err_cap, "Truncated CSTM stream header");
    }
    v3dx_reader r;
    xr_init(&r, stream, V3DX_CUSTOM_NODE_STREAM_HEADER_BYTES);
    const uint32_t magic      = xr_u32(&r);
    const uint32_t version    = xr_u32(&r);
    const uint32_t flags      = xr_u32(&r);
    const uint32_t node_count = xr_u32(&r);
    if (!r.ok || magic != V3DX_MAGIC_CUSTOM || version != V3DX_MEMBER_VERSION_CUSTOM ||
        flags != 0u || node_count > V3DX_LIMIT_MAX_CUSTOM_NODES) {
        return v3dx_fail(err_buf, err_cap, "Invalid CSTM stream header or version");
    }
    if ((uint64_t)node_count * (uint64_t)V3DX_CUSTOM_NODE_ENTRY_HEADER_BYTES >
        (uint64_t)(stream_size - V3DX_CUSTOM_NODE_STREAM_HEADER_BYTES)) {
        return v3dx_fail(err_buf, err_cap, "CSTM stream node count exceeds buffer size");
    }
    out_cursor->stream      = stream;
    out_cursor->stream_size = stream_size;
    out_cursor->offset      = V3DX_CUSTOM_NODE_STREAM_HEADER_BYTES;
    out_cursor->total_count = node_count;
    out_cursor->index       = 0u;
    v3dx_set_err(err_buf, err_cap, "");
    return true;
}

bool v3dx_custom_node_cursor_next(v3dx_custom_node_cursor* cursor,
                                  v3dx_custom_node_view* out_view,
                                  bool* out_has_node,
                                  char* err_buf, size_t err_cap) {
    if (out_has_node) *out_has_node = false;
    if (out_view) memset(out_view, 0, sizeof(*out_view));
    if (!cursor || !cursor->stream || !out_view || !out_has_node ||
        cursor->offset < V3DX_CUSTOM_NODE_STREAM_HEADER_BYTES || cursor->offset > cursor->stream_size ||
        cursor->index > cursor->total_count || cursor->total_count > V3DX_LIMIT_MAX_CUSTOM_NODES) {
        return v3dx_fail(err_buf, err_cap, "Invalid CSTM cursor arguments");
    }
    if (cursor->index >= cursor->total_count) {
        if (cursor->offset != cursor->stream_size) {
            return v3dx_fail(err_buf, err_cap, "Trailing bytes in CSTM stream");
        }
        *out_has_node = false;
        v3dx_set_err(err_buf, err_cap, "");
        return true;
    }
    const size_t remaining = cursor->stream_size - cursor->offset;
    if (remaining < V3DX_CUSTOM_NODE_ENTRY_HEADER_BYTES) {
        return v3dx_fail(err_buf, err_cap, "Truncated CSTM entry header");
    }
    v3dx_reader r;
    xr_init(&r, cursor->stream + cursor->offset, V3DX_CUSTOM_NODE_ENTRY_HEADER_BYTES);
    xr_raw(&r, (uint8_t*)out_view->key, V3DX_CUSTOM_NODE_KEY_BYTES);
    const uint32_t entry_flags = xr_u32(&r);
    const uint32_t reserved    = xr_u32(&r);
    const uint64_t data_length = xr_u64(&r);
    if (!r.ok || reserved != 0u || !v3dx_validate_fixed_key_slot(out_view->key)) {
        memset(out_view, 0, sizeof(*out_view));
        return v3dx_fail(err_buf, err_cap, "Corrupt CSTM entry header or key");
    }
    const size_t after_hdr = cursor->offset + V3DX_CUSTOM_NODE_ENTRY_HEADER_BYTES;
    if (data_length > V3DX_LIMIT_MAX_CUSTOM_DATA_BYTES ||
        data_length > (uint64_t)(cursor->stream_size - after_hdr)) {
        memset(out_view, 0, sizeof(*out_view));
        return v3dx_fail(err_buf, err_cap, "CSTM entry data_length out of bounds");
    }
    out_view->flags       = entry_flags;
    out_view->data        = (data_length > 0u) ? (cursor->stream + after_hdr) : NULL;
    out_view->data_length = data_length;
    /* Advance cursor past this entry's payload in O(1); unsupported nodes are skipped automatically. */
    cursor->offset = after_hdr + (size_t)data_length;
    cursor->index += 1u;
    *out_has_node = true;
    v3dx_set_err(err_buf, err_cap, "");
    return true;
}

bool v3dx_custom_node_find(const uint8_t* stream, size_t stream_size,
                           const char* key,
                           v3dx_custom_node_view* out_view,
                           char* err_buf, size_t err_cap) {
    if (out_view) memset(out_view, 0, sizeof(*out_view));
    if (!key || !out_view) return v3dx_fail(err_buf, err_cap, "Invalid CSTM find arguments");
    const size_t klen = strnlen(key, V3DX_CUSTOM_NODE_KEY_BYTES);
    if (!v3dx_custom_node_key_valid(key, klen)) {
        return v3dx_fail(err_buf, err_cap, "Invalid CSTM search key");
    }
    v3dx_custom_node_cursor cur;
    if (!v3dx_custom_node_cursor_init(stream, stream_size, &cur, err_buf, err_cap)) {
        return false;
    }
    char target[V3DX_CUSTOM_NODE_KEY_BYTES];
    memset(target, 0, sizeof(target));
    memcpy(target, key, klen);
    v3dx_custom_node_view match = {0};
    bool found = false;
    for (;;) {
        v3dx_custom_node_view view;
        bool has_node = false;
        if (!v3dx_custom_node_cursor_next(&cur, &view, &has_node, err_buf, err_cap)) {
            return false;
        }
        if (!has_node) {
            if (found) *out_view = match;
            return found;
        }
        if (memcmp(view.key, target, V3DX_CUSTOM_NODE_KEY_BYTES) == 0) {
            if (found) return v3dx_fail(err_buf, err_cap, "Ambiguous CSTM node key");
            match = view;
            found = true;
        }
    }
}

bool v3dx_metadata_find_custom_node(const v3d_model_metadata* meta,
                                    const char* key,
                                    v3dx_custom_node_view* out_view,
                                    char* err_buf, size_t err_cap) {
    if (out_view) memset(out_view, 0, sizeof(*out_view));
    if (!meta || !key || !out_view || (meta->extension_count && !meta->extensions) ||
        meta->extension_count > V3D_LIMIT_MAX_EXTENSIONS) return v3dx_fail(err_buf, err_cap, "Invalid metadata CSTM lookup arguments");
    for (size_t i = 0; i < meta->extension_count; ++i) {
        if (meta->extensions[i].tag == V3DX_EXT_TAG_CUSTOM_NODES &&
            meta->extensions[i].payload.data && meta->extensions[i].payload.size > 0u) {
            return v3dx_custom_node_find(meta->extensions[i].payload.data,
                                         meta->extensions[i].payload.size,
                                         key, out_view, err_buf, err_cap);
        }
    }
    v3dx_set_err(err_buf, err_cap, "");
    return false;
}

/* ============================================================================
 * 5. Portable AI / Neural Model Asset & Encoder-Decoder Inference
 * ============================================================================ */

static float x_f16_to_f32(uint16_t h) {
    const uint32_t sign = ((uint32_t)(h & 0x8000u)) << 16;
    const uint32_t exp = (uint32_t)((h >> 10) & 0x1Fu);
    const uint32_t mant = (uint32_t)(h & 0x03FFu);
    uint32_t bits = 0u;
    if (exp == 0u) {
        if (mant == 0u) {
            bits = sign;
        } else {
            float f = (float)mant / 1024.0f * (1.0f / 16384.0f);
            return sign ? -f : f;
        }
    } else if (exp == 31u) {
        bits = sign | 0x7F800000u | (mant << 13);
    } else {
        bits = sign | ((exp + 112u) << 23) | (mant << 13);
    }
    float out = 0.0f;
    memcpy(&out, &bits, sizeof(out));
    return out;
}

static float x_activate(float v, uint8_t act) {
    switch (act) {
        case V3DX_AI_ACT_RELU:    return v > 0.0f ? v : 0.0f;
        case V3DX_AI_ACT_TANH:    return tanhf(v);
        case V3DX_AI_ACT_SIGMOID: return 1.0f / (1.0f + expf(-v));
        case V3DX_AI_ACT_GELU: {
            const float c = 0.7978845608f * (v + 0.044715f * v * v * v);
            return 0.5f * v * (1.0f + tanhf(c));
        }
        case V3DX_AI_ACT_SILU:    return v / (1.0f + expf(-v));
        default:                  return v;
    }
}

void v3dx_free_ai_model(v3dx_ai_model_asset* model) {
    if (!model) return;
    v3d_free_str(&model->name);
    v3d_free_str(&model->config_json);
    if (model->tensors) {
        for (size_t i = 0; i < model->tensor_count; ++i) {
            v3d_free_str(&model->tensors[i].name);
            v3d_free_bytes(&model->tensors[i].data);
        }
        free(model->tensors);
    }
    v3d_free_bytes(&model->external_blob);
    memset(model, 0, sizeof(*model));
}

size_t v3dx_ai_tensor_element_count(const v3dx_ai_tensor* t) {
    if (!t || t->rank == 0 || t->rank > 4) return 0;
    size_t n = 1;
    for (uint8_t i = 0; i < t->rank; ++i) {
        if (t->shape[i] == 0) return 0;
        if (n > SIZE_MAX / (size_t)t->shape[i]) return 0;
        n *= (size_t)t->shape[i];
    }
    return n;
}

/* Check dimensions against byte counts before any allocation or pointer arithmetic. */
static bool x_valid_tensor(const v3dx_ai_tensor* t) {
    const size_t n = v3dx_ai_tensor_element_count(t);
    if (!n || !t->data.data || !isfinite(t->scale) || t->data.size > V3DX_LIMIT_MAX_CUSTOM_DATA_BYTES) return false;
    switch (t->dtype) {
        case V3DX_AI_DTYPE_FP32: return n <= SIZE_MAX / 4u && t->data.size == n * 4u;
        case V3DX_AI_DTYPE_FP16: return n <= SIZE_MAX / 2u && t->data.size == n * 2u;
        case V3DX_AI_DTYPE_INT8: return t->data.size == n;
        case V3DX_AI_DTYPE_INT4: return t->data.size == n / 2u + n % 2u;
        default: return false;
    }
}

static int x_tensor_cmp(const void* lhs, const void* rhs) {
    const v3d_str* a = &(*(const v3dx_ai_tensor* const*)lhs)->name;
    const v3d_str* b = &(*(const v3dx_ai_tensor* const*)rhs)->name;
    if (a->size != b->size) return a->size < b->size ? -1 : 1;
    return memcmp(a->data, b->data, a->size);
}

static bool x_valid_model(const v3dx_ai_model_asset* m) {
    if (!v3dx_valid_name(&m->name) || m->tensor_count > 4096u || (m->tensor_count && !m->tensors) ||
        m->arch > V3DX_AI_ARCH_CUSTOM || m->activation > V3DX_AI_ACT_SILU || m->accel_hint > V3DX_AI_ACCEL_NPU_NNAPI ||
        m->external_blob.size > V3DX_LIMIT_MAX_CUSTOM_DATA_BYTES || (m->external_blob.size && !m->external_blob.data))
        return false;
    if (!m->tensor_count) return true;
    const v3dx_ai_tensor** index = (const v3dx_ai_tensor**)malloc(m->tensor_count * sizeof(*index));
    if (!index) return false;
    bool ok = true;
    for (size_t i = 0; i < m->tensor_count; ++i) {
        index[i] = &m->tensors[i];
        if (!v3dx_valid_name(&index[i]->name) || !x_valid_tensor(index[i])) { ok = false; break; }
    }
    if (ok) {
        qsort(index, m->tensor_count, sizeof(*index), x_tensor_cmp);
        for (size_t i = 1; i < m->tensor_count; ++i)
            if (!x_tensor_cmp(index+i-1, index+i)) { ok = false; break; }
    }
    free(index);
    return ok;
}

bool v3dx_encode_ai_model(const v3dx_ai_model_asset* model, v3d_bytes* out,
                          char* err_buf, size_t err_cap) {
    if (!out) return v3dx_fail(err_buf, err_cap, "Null AI model output");
    memset(out, 0, sizeof(*out));
    if (!model || !x_valid_model(model)) return v3dx_fail(err_buf, err_cap, "Invalid AI model or tensor data");
    v3d_bytes payload = {NULL, 0, 0};
    v3dx_writer w;
    xw_init(&w, &payload, V3DX_LIMIT_MAX_CUSTOM_DATA_BYTES, 128u + model->external_blob.size);
    xw_u32(&w, V3DX_MAGIC_AI_MODEL);
    xw_u32(&w, V3DX_MEMBER_VERSION_AI_MODEL);
    xw_str(&w, &model->name, V3D_MAX_NAME_BYTES);
    xw_u8(&w, model->arch);
    xw_u8(&w, model->accel_hint);
    xw_u8(&w, model->activation);
    xw_u8(&w, 0u);
    xw_u32(&w, model->input_dim);
    xw_u32(&w, model->latent_dim);
    xw_u32(&w, model->output_dim);
    xw_str(&w, &model->config_json, V3D_LIMIT_MAX_SCRIPT_BYTES);
    xw_count(&w, model->tensor_count);
    for (size_t i = 0; i < model->tensor_count; ++i) {
        const v3dx_ai_tensor* t = &model->tensors[i];
        xw_str(&w, &t->name, V3D_MAX_NAME_BYTES);
        xw_u8(&w, t->dtype);
        xw_u8(&w, t->rank);
        xw_u8(&w, 0u); xw_u8(&w, 0u);
        for (int j = 0; j < 4; ++j) xw_u32(&w, t->shape[j]);
        uint32_t scale_bits = 0u;
        memcpy(&scale_bits, &t->scale, sizeof(scale_bits));
        xw_u32(&w, scale_bits);
        xw_u32(&w, (uint32_t)t->zero_point);
        xw_u64(&w, (uint64_t)t->data.size);
        if (t->data.size > 0) xw_raw(&w, t->data.data, t->data.size);
    }
    xw_u64(&w, (uint64_t)model->external_blob.size);
    if (model->external_blob.size > 0) {
        xw_raw(&w, model->external_blob.data, model->external_blob.size);
    }
    if (!w.ok) {
        v3d_free_bytes(&payload);
        return v3dx_fail(err_buf, err_cap, "Failed to encode AI model payload");
    }
    const bool ok = v3dx_encode_custom_node(V3DX_CUSTOM_NODE_AI_MODEL, 0u,
                                            payload.data, payload.size,
                                            out, err_buf, err_cap);
    v3d_free_bytes(&payload);
    return ok;
}

bool v3dx_decode_ai_model(const uint8_t* data, size_t size,
                          v3dx_ai_model_asset* out,
                          char* err_buf, size_t err_cap) {
    if (!data || !out) return v3dx_fail(err_buf, err_cap, "Invalid AI model decode arguments");
    memset(out, 0, sizeof(*out));
    v3dx_custom_node_view view;
    if (!v3dx_custom_node_find(data, size, V3DX_CUSTOM_NODE_AI_MODEL, &view, err_buf, err_cap)) {
        if (err_buf && err_cap > 0 && err_buf[0] == '\0') {
            return v3dx_fail(err_buf, err_cap, "CSTM stream does not contain v3dx.ai.model");
        }
        return false;
    }
    v3dx_reader r;
    xr_init(&r, view.data, (size_t)view.data_length);
    const uint32_t magic = xr_u32(&r);
    const uint32_t ver = xr_u32(&r);
    if (!r.ok || magic != V3DX_MAGIC_AI_MODEL || ver != V3DX_MEMBER_VERSION_AI_MODEL) {
        return v3dx_fail(err_buf, err_cap, "Invalid AINN header or version");
    }
    v3dx_ai_model_asset m;
    memset(&m, 0, sizeof(m));
    m.name = xr_str(&r, V3D_MAX_NAME_BYTES);
    m.arch = xr_u8(&r);
    m.accel_hint = xr_u8(&r);
    m.activation = xr_u8(&r);
    xr_expect_zeros(&r, 1u);
    m.input_dim = xr_u32(&r);
    m.latent_dim = xr_u32(&r);
    m.output_dim = xr_u32(&r);
    m.config_json = xr_str(&r, V3D_LIMIT_MAX_SCRIPT_BYTES);
    const size_t tc = xr_count(&r, 4096u, 32u);
    if (r.ok && tc > 0) {
        m.tensors = (v3dx_ai_tensor*)calloc(tc, sizeof(v3dx_ai_tensor));
        if (!m.tensors) { r.ok = false; }
        else {
            m.tensor_count = tc;
            for (size_t i = 0; i < tc && r.ok; ++i) {
                v3dx_ai_tensor* t = &m.tensors[i];
                t->name = xr_str(&r, V3D_MAX_NAME_BYTES);
                t->dtype = xr_u8(&r);
                t->rank = xr_u8(&r);
                xr_expect_zeros(&r, 2u);
                for (int j = 0; j < 4; ++j) t->shape[j] = xr_u32(&r);
                const uint32_t scale_bits = xr_u32(&r);
                memcpy(&t->scale, &scale_bits, sizeof(t->scale));
                t->zero_point = (int32_t)xr_u32(&r);
                const uint64_t blen = xr_u64(&r);
                if (!r.ok || blen > V3D_ARCHIVE_MAX_BYTES || blen > (uint64_t)(r.size - r.pos)) {
                    r.ok = false;
                    break;
                }
                if (blen > 0) {
                    t->data.data = (uint8_t*)malloc((size_t)blen);
                    if (!t->data.data) { r.ok = false; break; }
                    memcpy(t->data.data, r.data + r.pos, (size_t)blen);
                    t->data.size = (size_t)blen;
                    t->data.capacity = (size_t)blen;
                    r.pos += (size_t)blen;
                }
            }
        }
    }
    const uint64_t ext_len = xr_u64(&r);
    if (r.ok) {
        if (ext_len > V3D_ARCHIVE_MAX_BYTES || ext_len > (uint64_t)(r.size - r.pos)) {
            r.ok = false;
        } else if (ext_len > 0) {
            m.external_blob.data = (uint8_t*)malloc((size_t)ext_len);
            if (!m.external_blob.data) { r.ok = false; }
            else {
                memcpy(m.external_blob.data, r.data + r.pos, (size_t)ext_len);
                m.external_blob.size = (size_t)ext_len;
                m.external_blob.capacity = (size_t)ext_len;
                r.pos += (size_t)ext_len;
            }
        }
    }
    if (!xr_end(&r) || !x_valid_model(&m)) {
        v3dx_free_ai_model(&m);
        return v3dx_fail(err_buf, err_cap, "Corrupt v3dx.ai.model payload");
    }
    *out = m;
    v3dx_set_err(err_buf, err_cap, "");
    return true;
}

/* The C format stores little-endian values at arbitrary byte alignment. */
static float x_value(const v3dx_ai_tensor* t, size_t i) {
    const uint8_t* p = t->data.data;
    if (t->dtype == V3DX_AI_DTYPE_FP32) {
        p += 4u * i;
        const uint32_t bits = (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
                              ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
        float f;
        memcpy(&f, &bits, sizeof(f));
        return f;
    }
    if (t->dtype == V3DX_AI_DTYPE_FP16) {
        p += 2u * i;
        return x_f16_to_f32((uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8)));
    }
    int q;
    if (t->dtype == V3DX_AI_DTYPE_INT4) {
        q = (p[i / 2u] >> ((i & 1u) * 4u)) & 15u;
        if (q >= 8) q -= 16;
    } else {
        q = p[i];
        if (q >= 128) q -= 256;
    }
    return ((float)q - (float)t->zero_point) * (t->scale != 0.0f ? t->scale : 1.0f);
}

bool v3dx_ai_dequantize_to_f32(const v3dx_ai_tensor* t, float* out, size_t out_count) {
    if (!t || !out || !x_valid_tensor(t)) return false;
    const size_t n = v3dx_ai_tensor_element_count(t);
    if (n > out_count || n > SIZE_MAX / sizeof(float)) return false;
    if (n == 0u) return true;
    const uint16_t one = 1;
    if (t->dtype == V3DX_AI_DTYPE_FP32 && *(const uint8_t*)&one) {
        memmove(out, t->data.data, n * sizeof(float));
        return true;
    }
    for (size_t i = 0; i < n; ++i) out[i] = x_value(t, i);
    return true;
}

static bool x_valid_layer(const v3dx_ai_tensor* weight, const v3dx_ai_tensor* bias, size_t in_dim, size_t out_dim) {
    return weight && weight->rank == 2 && weight->shape[0] == out_dim && weight->shape[1] == in_dim &&
           x_valid_tensor(weight) && (!bias || (x_valid_tensor(bias) && v3dx_ai_tensor_element_count(bias) == out_dim));
}

/* No expanded matrix or bias copy. Hoists dtype and scale/zero-point out of the inner dot product. */
static void x_linear(const v3dx_ai_tensor* weight, const v3dx_ai_tensor* bias, const float* input,
                     size_t in_dim, float* output, size_t out_dim, uint8_t act) {
    const uint8_t* wdata = weight->data.data;
    const uint8_t dtype = weight->dtype;
    const uint16_t one = 1;
    const bool little_endian = (*(const uint8_t*)&one) != 0;

    if (dtype == V3DX_AI_DTYPE_FP32 && little_endian) {
        for (size_t o = 0; o < out_dim; ++o) {
            float acc = bias ? x_value(bias, o) : 0.0f;
            const uint8_t* row = wdata + (o * in_dim) * 4u;
            for (size_t i = 0; i < in_dim; ++i) {
                float wv;
                memcpy(&wv, row + i * 4u, sizeof(wv));
                acc += wv * input[i];
            }
            output[o] = x_activate(acc, act);
        }
        return;
    }
    if (dtype == V3DX_AI_DTYPE_FP16) {
        for (size_t o = 0; o < out_dim; ++o) {
            float acc = bias ? x_value(bias, o) : 0.0f;
            const uint8_t* row = wdata + (o * in_dim) * 2u;
            for (size_t i = 0; i < in_dim; ++i) {
                const uint16_t h = (uint16_t)((uint16_t)row[2u * i] | ((uint16_t)row[2u * i + 1u] << 8));
                acc += x_f16_to_f32(h) * input[i];
            }
            output[o] = x_activate(acc, act);
        }
        return;
    }
    if (dtype == V3DX_AI_DTYPE_INT8) {
        const float scale = weight->scale != 0.0f ? weight->scale : 1.0f;
        const float zp = (float)weight->zero_point;
        for (size_t o = 0; o < out_dim; ++o) {
            float acc = bias ? x_value(bias, o) : 0.0f;
            const uint8_t* row = wdata + o * in_dim;
            float dot = 0.0f;
            for (size_t i = 0; i < in_dim; ++i) {
                const int q = row[i] >= 128u ? (int)row[i] - 256 : (int)row[i];
                dot += ((float)q - zp) * input[i];
            }
            output[o] = x_activate(acc + dot * scale, act);
        }
        return;
    }
    if (dtype == V3DX_AI_DTYPE_INT4) {
        const float scale = weight->scale != 0.0f ? weight->scale : 1.0f;
        const float zp = (float)weight->zero_point;
        for (size_t o = 0; o < out_dim; ++o) {
            float acc = bias ? x_value(bias, o) : 0.0f;
            const size_t start = o * in_dim;
            float dot = 0.0f;
            for (size_t i = 0; i < in_dim; ++i) {
                const size_t idx = start + i;
                int q = (wdata[idx >> 1u] >> ((idx & 1u) * 4u)) & 15u;
                if (q >= 8) q -= 16;
                dot += ((float)q - zp) * input[i];
            }
            output[o] = x_activate(acc + dot * scale, act);
        }
        return;
    }
    for (size_t o = 0; o < out_dim; ++o) {
        float acc = bias ? x_value(bias, o) : 0.0f;
        const size_t start = o * in_dim;
        for (size_t i = 0; i < in_dim; ++i) acc += x_value(weight, start + i) * input[i];
        output[o] = x_activate(acc, act);
    }
}

bool v3dx_ai_linear_forward(const v3dx_ai_tensor* weight, const v3dx_ai_tensor* bias,
                            const float* input, size_t in_dim, float* output, size_t out_dim, uint8_t activation) {
    if (!input || !output || activation > V3DX_AI_ACT_SILU || !x_valid_layer(weight, bias, in_dim, out_dim) ||
        out_dim > SIZE_MAX / sizeof(float)) return false;
    /* The public API permits input and output to overlap. */
    float local[128];
    float* result = out_dim <= 128u ? local : (float*)malloc(out_dim * sizeof(float));
    if (!result) return false;
    x_linear(weight, bias, input, in_dim, result, out_dim, activation);
    memcpy(output, result, out_dim * sizeof(float));
    if (result != local) free(result);
    return true;
}

static const v3dx_ai_tensor* x_find_tensor(const v3dx_ai_model_asset* m, const char* name) {
    if (!m || !m->tensors || m->tensor_count > 4096u) return NULL;
    const size_t nlen = strlen(name);
    for (size_t i = 0; i < m->tensor_count; ++i) {
        if (m->tensors[i].name.data && m->tensors[i].name.size == nlen &&
            memcmp(m->tensors[i].name.data, name, nlen) == 0) {
            return &m->tensors[i];
        }
    }
    return NULL;
}

static bool x_run_layer_chain(const v3dx_ai_model_asset* model, const char* prefix,
                              const float* input, size_t in_dim,
                              float* out_data, size_t out_cap, size_t* out_dim,
                              char* err_buf, size_t err_cap) {
    if (!model || !input || !out_data || in_dim == 0 || out_cap == 0) {
        return v3dx_fail(err_buf, err_cap, "Invalid AI inference arguments");
    }
    if (model->activation > V3DX_AI_ACT_SILU) return v3dx_fail(err_buf, err_cap, "Invalid activation");
    const v3dx_ai_tensor* weights[64];
    const v3dx_ai_tensor* biases[64];
    size_t layer_count = 0, width = in_dim, largest[2] = {0, 0};
    for (; layer_count <= 64u; ++layer_count) {
        char name[64];
        snprintf(name, sizeof(name), "%s.%zu.w", prefix, layer_count);
        const v3dx_ai_tensor* wt = x_find_tensor(model, name);
        if (!wt) break;
        if (layer_count == 64u) return v3dx_fail(err_buf, err_cap, "Too many AI layers");
        snprintf(name, sizeof(name), "%s.%zu.b", prefix, layer_count);
        const v3dx_ai_tensor* bt = x_find_tensor(model, name);
        if (!x_valid_layer(wt, bt, width, wt->shape[0]))
            return v3dx_fail(err_buf, err_cap, "Invalid AI layer shape or data");
        weights[layer_count] = wt;
        biases[layer_count] = bt;
        width = wt->shape[0];
        if (width > largest[layer_count & 1u]) largest[layer_count & 1u] = width;
    }
    if (!layer_count || width > out_cap || largest[0] > SIZE_MAX / sizeof(float) - largest[1])
        return v3dx_fail(err_buf, err_cap, "Missing AI stage or invalid output size");
    float* storage = (float*)malloc((largest[0] + largest[1]) * sizeof(float));
    if (!storage) return v3dx_fail(err_buf, err_cap, "Cannot allocate AI workspace");
    const float* current = input;
    for (size_t i = 0; i < layer_count; ++i) {
        float* next = storage + ((i & 1u) ? largest[0] : 0u);
        const uint8_t act = (i + 1u < layer_count) ? model->activation : V3DX_AI_ACT_NONE;
        x_linear(weights[i], biases[i], current, weights[i]->shape[1], next, weights[i]->shape[0], act);
        current = next;
    }
    memcpy(out_data, current, width * sizeof(float));
    if (out_dim) *out_dim = width;
    free(storage);
    v3dx_set_err(err_buf, err_cap, "");
    return true;
}

bool v3dx_ai_model_encode(const v3dx_ai_model_asset* model,
                          const float* input, size_t in_dim,
                          float* out_latent, size_t latent_cap, size_t* out_latent_dim,
                          char* err_buf, size_t err_cap) {
    return x_run_layer_chain(model, "enc", input, in_dim, out_latent, latent_cap, out_latent_dim, err_buf, err_cap);
}

bool v3dx_ai_model_decode(const v3dx_ai_model_asset* model,
                          const float* latent, size_t latent_dim,
                          float* out_data, size_t out_cap, size_t* out_dim,
                          char* err_buf, size_t err_cap) {
    return x_run_layer_chain(model, "dec", latent, latent_dim, out_data, out_cap, out_dim, err_buf, err_cap);
}

bool v3dx_ai_model_infer(const v3dx_ai_model_asset* model,
                         const float* input, size_t in_dim,
                         float* out_data, size_t out_cap, size_t* out_dim,
                         char* err_buf, size_t err_cap) {
    if (!model) return v3dx_fail(err_buf, err_cap, "AI model is null");
    if (model->arch == V3DX_AI_ARCH_ENCODER_DECODER) {
        const v3dx_ai_tensor* decoder = x_find_tensor(model, "dec.0.w");
        if (!decoder || decoder->rank != 2 || !x_valid_tensor(decoder) ||
            (model->latent_dim && model->latent_dim != decoder->shape[1]))
            return v3dx_fail(err_buf, err_cap, "Invalid AI decoder input shape");
        const size_t lat_cap = decoder->shape[1];
        if (lat_cap == 0u || lat_cap > SIZE_MAX / sizeof(float))
            return v3dx_fail(err_buf, err_cap, "Invalid AI latent capacity");
        float local_latent[128];
        float* latent = lat_cap <= 128u ? local_latent : (float*)malloc(lat_cap * sizeof(float));
        if (!latent) return v3dx_fail(err_buf, err_cap, "Out of memory allocating latent buffer");
        size_t lat_dim = 0;
        const bool ok_enc = v3dx_ai_model_encode(model, input, in_dim, latent, lat_cap, &lat_dim, err_buf, err_cap);
        if (!ok_enc) { if (latent != local_latent) free(latent); return false; }
        const bool ok_dec = v3dx_ai_model_decode(model, latent, lat_dim, out_data, out_cap, out_dim, err_buf, err_cap);
        if (latent != local_latent) free(latent);
        return ok_dec;
    }
    return x_run_layer_chain(model, "layer", input, in_dim, out_data, out_cap, out_dim, err_buf, err_cap);
}

/* ============================================================================
 * 8. Pre-Baked 1024-Grid Quadtree Spatial Index ('QTRG', Spec Version 1)
 * ============================================================================ */

static void xw_f32_qt(v3dx_writer* w, float v) {
    uint32_t bits = 0u;
    memcpy(&bits, &v, sizeof(bits));
    xw_u32(w, bits);
}

static bool xr_u32_qt(v3dx_reader* r, uint32_t* out) {
    uint8_t b[4];
    if (!xr_raw(r, b, 4u)) return false;
    *out = (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
    return true;
}

static bool xr_i32_qt(v3dx_reader* r, int32_t* out) {
    uint32_t u = 0u;
    if (!xr_u32_qt(r, &u)) return false;
    *out = (int32_t)u;
    return true;
}

static bool xr_f32_qt(v3dx_reader* r, float* out) {
    uint32_t bits = 0u;
    if (!xr_u32_qt(r, &bits)) return false;
    float v = 0.0f;
    memcpy(&v, &bits, sizeof(v));
    if (!isfinite(v)) { r->ok = false; return false; }
    *out = v;
    return true;
}

void v3dx_free_quadtree_grid(v3dx_quadtree_grid* grid) {
    if (!grid) return;
    free(grid->nodes);
    free(grid->cells);
    free(grid->node_indices);
    memset(grid, 0, sizeof(*grid));
}

typedef struct v3dx_qt_node_key {
    int32_t  cx;
    int32_t  cy;
    int32_t  cz;
    uint32_t node_idx;
    float    px;
    float    py;
    float    pz;
    uint32_t flags;
} v3dx_qt_node_key;

static int v3dx_qt_key_cmp(const void* a, const void* b) {
    const v3dx_qt_node_key* ka = (const v3dx_qt_node_key*)a;
    const v3dx_qt_node_key* kb = (const v3dx_qt_node_key*)b;
    if (ka->cx != kb->cx) return (ka->cx < kb->cx) ? -1 : 1;
    if (ka->cy != kb->cy) return (ka->cy < kb->cy) ? -1 : 1;
    if (ka->cz != kb->cz) return (ka->cz < kb->cz) ? -1 : 1;
    if (ka->node_idx != kb->node_idx) return (ka->node_idx < kb->node_idx) ? -1 : 1;
    return 0;
}

typedef struct v3dx_qt_builder {
    v3dx_quadtree_node* nodes;
    size_t              node_count;
    size_t              node_cap;
    v3dx_quadtree_cell* cells;
    size_t              cell_count;
    uint32_t            max_depth;
    bool                oom;
} v3dx_qt_builder;

static int32_t v3dx_qt_alloc_node(v3dx_qt_builder* b, float min_x, float min_y, float max_x, float max_y) {
    if (b->oom) return -1;
    if (b->node_count >= V3DX_QUADTREE_LIMIT_MAX_NODES) { b->oom = true; return -1; }
    if (b->node_count == b->node_cap) {
        size_t new_cap = b->node_cap ? (b->node_cap * 2u) : 64u;
        if (new_cap > V3DX_QUADTREE_LIMIT_MAX_NODES) new_cap = V3DX_QUADTREE_LIMIT_MAX_NODES;
        v3dx_quadtree_node* p = (v3dx_quadtree_node*)realloc(b->nodes, new_cap * sizeof(*p));
        if (!p) { b->oom = true; return -1; }
        b->nodes = p;
        b->node_cap = new_cap;
    }
    const int32_t idx = (int32_t)b->node_count++;
    v3dx_quadtree_node* n = &b->nodes[idx];
    n->bounds_min_x = min_x;
    n->bounds_min_y = min_y;
    n->bounds_max_x = max_x;
    n->bounds_max_y = max_y;
    n->children[0] = -1;
    n->children[1] = -1;
    n->children[2] = -1;
    n->children[3] = -1;
    n->first_cell = 0u;
    n->cell_count = 0u;
    return idx;
}

static int32_t v3dx_qt_build_recursive(
    v3dx_qt_builder* b,
    uint32_t first,
    uint32_t count,
    uint32_t depth)
{
    if (b->oom || count == 0u) return -1;
    float min_x = b->cells[first].bounds_min[0];
    float min_y = b->cells[first].bounds_min[1];
    float max_x = b->cells[first].bounds_max[0];
    float max_y = b->cells[first].bounds_max[1];
    for (uint32_t i = 1u; i < count; ++i) {
        const v3dx_quadtree_cell* c = &b->cells[first + i];
        if (c->bounds_min[0] < min_x) min_x = c->bounds_min[0];
        if (c->bounds_min[1] < min_y) min_y = c->bounds_min[1];
        if (c->bounds_max[0] > max_x) max_x = c->bounds_max[0];
        if (c->bounds_max[1] > max_y) max_y = c->bounds_max[1];
    }

    const int32_t node_idx = v3dx_qt_alloc_node(b, min_x, min_y, max_x, max_y);
    if (node_idx < 0) return -1;

    if (count <= 4u || depth >= b->max_depth || (max_x - min_x) <= 1.0f || (max_y - min_y) <= 1.0f) {
        b->nodes[node_idx].first_cell = first;
        b->nodes[node_idx].cell_count = count;
        return node_idx;
    }

    const float mid_x = 0.5f * (min_x + max_x);
    const float mid_y = 0.5f * (min_y + max_y);

    /* Partition [first, first+count) in-place into 4 quadrants: 0=(-,-), 1=(+,-), 2=(-,+), 3=(+,+). */
    v3dx_quadtree_cell* tmp = (v3dx_quadtree_cell*)malloc((size_t)count * sizeof(*tmp));
    if (!tmp) { b->oom = true; return -1; }
    uint32_t q_counts[4] = {0u, 0u, 0u, 0u};
    for (uint32_t i = 0u; i < count; ++i) {
        const v3dx_quadtree_cell* c = &b->cells[first + i];
        const float cx = 0.5f * (c->bounds_min[0] + c->bounds_max[0]);
        const float cy = 0.5f * (c->bounds_min[1] + c->bounds_max[1]);
        const uint32_t q = ((cx >= mid_x) ? 1u : 0u) | ((cy >= mid_y) ? 2u : 0u);
        q_counts[q]++;
    }

    uint32_t non_empty = 0u;
    for (uint32_t q = 0u; q < 4u; ++q) {
        if (q_counts[q] > 0u) non_empty++;
    }
    if (non_empty <= 1u) {
        free(tmp);
        b->nodes[node_idx].first_cell = first;
        b->nodes[node_idx].cell_count = count;
        return node_idx;
    }

    uint32_t q_offsets[4] = {0u, q_counts[0], q_counts[0] + q_counts[1], q_counts[0] + q_counts[1] + q_counts[2]};
    uint32_t q_write[4]   = {q_offsets[0], q_offsets[1], q_offsets[2], q_offsets[3]};
    for (uint32_t i = 0u; i < count; ++i) {
        const v3dx_quadtree_cell* c = &b->cells[first + i];
        const float cx = 0.5f * (c->bounds_min[0] + c->bounds_max[0]);
        const float cy = 0.5f * (c->bounds_min[1] + c->bounds_max[1]);
        const uint32_t q = ((cx >= mid_x) ? 1u : 0u) | ((cy >= mid_y) ? 2u : 0u);
        tmp[q_write[q]++] = *c;
    }
    memcpy(&b->cells[first], tmp, (size_t)count * sizeof(*tmp));
    free(tmp);

    for (uint32_t q = 0u; q < 4u; ++q) {
        if (q_counts[q] > 0u) {
            const int32_t child = v3dx_qt_build_recursive(b, first + q_offsets[q], q_counts[q], depth + 1u);
            if (b->oom) return -1;
            b->nodes[node_idx].children[q] = child;
        }
    }
    return node_idx;
}

V3D_API bool v3dx_build_quadtree_grid_from_metadata(
    const v3d_model_metadata* meta,
    float cell_size,
    uint32_t max_depth,
    v3dx_quadtree_grid* out_grid,
    char* err_buf,
    size_t err_cap)
{
    if (!out_grid) return v3dx_fail(err_buf, err_cap, "v3dx_build_quadtree_grid: null out_grid");
    memset(out_grid, 0, sizeof(*out_grid));
    if (!meta) return v3dx_fail(err_buf, err_cap, "v3dx_build_quadtree_grid: null metadata");
    if (!isfinite(cell_size) || cell_size <= 0.0f) cell_size = V3DX_QUADTREE_DEFAULT_CELL_SIZE;
    if (max_depth == 0u || max_depth > V3DX_QUADTREE_MAX_DEPTH) max_depth = 8u;

    out_grid->cell_size = cell_size;
    out_grid->max_depth = max_depth;
    const bool use_instances = (meta->instance_count > 0u && meta->instances != NULL);
    const size_t total_items = use_instances ? meta->instance_count : (meta->nodes ? meta->node_count : 0u);
    if (total_items == 0u) {
        return true;
    }

    v3dx_qt_node_key* keys = (v3dx_qt_node_key*)malloc(total_items * sizeof(*keys));
    if (!keys) return v3dx_fail(err_buf, err_cap, "v3dx_build_quadtree_grid: out of memory");

    size_t valid_count = 0u;
    const double inv_cell = 1.0 / (double)cell_size;
    for (size_t i = 0u; i < total_items; ++i) {
        float px = 0.0f, py = 0.0f, pz = 0.0f;
        uint32_t item_flags = 0u;
        if (use_instances) {
            const v3d_scene_instance* inst = &meta->instances[i].value;
            px = inst->world_transform.translation.x;
            py = inst->world_transform.translation.y;
            pz = inst->world_transform.translation.z;
            item_flags = inst->always_loaded ? V3DX_QUADTREE_CELL_FLAG_ALWAYS_LOADED : 0u;
        } else {
            const v3d_node_transform* n = &meta->nodes[i];
            px = n->local_transform.translation.x;
            py = n->local_transform.translation.y;
            pz = n->local_transform.translation.z;
        }
        if (!isfinite(px) || !isfinite(py) || !isfinite(pz)) continue;

        double fx = floor((double)px * inv_cell);
        double fy = floor((double)py * inv_cell);
        double fz = floor((double)pz * inv_cell);
        if (fx < (double)INT32_MIN) fx = (double)INT32_MIN;
        if (fx > (double)INT32_MAX) fx = (double)INT32_MAX;
        if (fy < (double)INT32_MIN) fy = (double)INT32_MIN;
        if (fy > (double)INT32_MAX) fy = (double)INT32_MAX;
        if (fz < (double)INT32_MIN) fz = (double)INT32_MIN;
        if (fz > (double)INT32_MAX) fz = (double)INT32_MAX;

        v3dx_qt_node_key* k = &keys[valid_count++];
        k->cx = (int32_t)fx;
        k->cy = (int32_t)fy;
        k->cz = (int32_t)fz;
        k->node_idx = (uint32_t)i;
        k->px = px;
        k->py = py;
        k->pz = pz;
        k->flags = item_flags;
    }

    if (valid_count == 0u) {
        free(keys);
        return true;
    }

    qsort(keys, valid_count, sizeof(*keys), v3dx_qt_key_cmp);

    /* Count unique 1024-grid cells. */
    size_t cell_count = 1u;
    for (size_t i = 1u; i < valid_count; ++i) {
        if (keys[i].cx != keys[i - 1u].cx || keys[i].cy != keys[i - 1u].cy || keys[i].cz != keys[i - 1u].cz) {
            cell_count++;
        }
    }
    if (cell_count > V3DX_QUADTREE_LIMIT_MAX_CELLS) {
        free(keys);
        return v3dx_fail(err_buf, err_cap, "v3dx_build_quadtree_grid: cell count exceeds limit");
    }

    v3dx_quadtree_cell* cells = (v3dx_quadtree_cell*)calloc(cell_count, sizeof(*cells));
    uint32_t* node_indices = (uint32_t*)malloc(valid_count * sizeof(*node_indices));
    if (!cells || !node_indices) {
        free(keys);
        free(cells);
        free(node_indices);
        return v3dx_fail(err_buf, err_cap, "v3dx_build_quadtree_grid: out of memory");
    }

    size_t cell_cursor = 0u;
    size_t idx_cursor = 0u;
    float wmin[3] = { keys[0].px, keys[0].py, keys[0].pz };
    float wmax[3] = { keys[0].px, keys[0].py, keys[0].pz };

    size_t i = 0u;
    while (i < valid_count) {
        v3dx_quadtree_cell* c = &cells[cell_cursor++];
        c->cell_x = keys[i].cx;
        c->cell_y = keys[i].cy;
        c->cell_z = keys[i].cz;
        c->bounds_min[0] = (float)((double)c->cell_x * (double)cell_size);
        c->bounds_min[1] = (float)((double)c->cell_y * (double)cell_size);
        c->bounds_min[2] = (float)((double)c->cell_z * (double)cell_size);
        c->bounds_max[0] = c->bounds_min[0] + cell_size;
        c->bounds_max[1] = c->bounds_min[1] + cell_size;
        c->bounds_max[2] = c->bounds_min[2] + cell_size;
        c->first_node_index = (uint32_t)idx_cursor;
        c->node_count = 0u;
        c->flags = 0u;

        while (i < valid_count && keys[i].cx == c->cell_x && keys[i].cy == c->cell_y && keys[i].cz == c->cell_z) {
            node_indices[idx_cursor++] = keys[i].node_idx;
            c->node_count++;
            c->flags |= keys[i].flags;
            if (keys[i].px < wmin[0]) wmin[0] = keys[i].px;
            if (keys[i].py < wmin[1]) wmin[1] = keys[i].py;
            if (keys[i].pz < wmin[2]) wmin[2] = keys[i].pz;
            if (keys[i].px > wmax[0]) wmax[0] = keys[i].px;
            if (keys[i].py > wmax[1]) wmax[1] = keys[i].py;
            if (keys[i].pz > wmax[2]) wmax[2] = keys[i].pz;
            ++i;
        }
    }
    free(keys);

    v3dx_qt_builder builder;
    memset(&builder, 0, sizeof(builder));
    builder.cells = cells;
    builder.cell_count = cell_count;
    builder.max_depth = max_depth;
    v3dx_qt_build_recursive(&builder, 0u, (uint32_t)cell_count, 0u);
    if (builder.oom) {
        free(builder.nodes);
        free(cells);
        free(node_indices);
        return v3dx_fail(err_buf, err_cap, "v3dx_build_quadtree_grid: quadtree allocation failed");
    }

    out_grid->world_min[0] = wmin[0];
    out_grid->world_min[1] = wmin[1];
    out_grid->world_min[2] = wmin[2];
    out_grid->world_max[0] = wmax[0];
    out_grid->world_max[1] = wmax[1];
    out_grid->world_max[2] = wmax[2];
    out_grid->nodes = builder.nodes;
    out_grid->node_count = builder.node_count;
    out_grid->cells = cells;
    out_grid->cell_count = cell_count;
    out_grid->node_indices = node_indices;
    out_grid->node_index_count = idx_cursor;
    return true;
}

V3D_API bool v3dx_encode_quadtree_grid(
    const v3dx_quadtree_grid* grid,
    v3d_bytes* out,
    char* err_buf,
    size_t err_cap)
{
    if (!grid || !out) return v3dx_fail(err_buf, err_cap, "v3dx_encode_quadtree_grid: null argument");
    if (!isfinite(grid->cell_size) || grid->cell_size <= 0.0f) {
        return v3dx_fail(err_buf, err_cap, "v3dx_encode_quadtree_grid: invalid cell_size");
    }
    if (grid->cell_count > V3DX_QUADTREE_LIMIT_MAX_CELLS || grid->node_count > V3DX_QUADTREE_LIMIT_MAX_NODES) {
        return v3dx_fail(err_buf, err_cap, "v3dx_encode_quadtree_grid: exceeds limits");
    }

    const size_t est = 56u + grid->node_count * 40u + grid->cell_count * 48u + grid->node_index_count * 4u;
    v3dx_writer w;
    xw_init(&w, out, V3DX_LIMIT_MAX_CUSTOM_DATA_BYTES, est);
    xw_u32(&w, V3DX_MAGIC_QUADTREE_GRID);
    xw_u32(&w, V3DX_QUADTREE_GRID_VERSION);
    xw_f32_qt(&w, grid->cell_size);
    xw_u32(&w, grid->max_depth);
    for (int k = 0; k < 3; ++k) xw_f32_qt(&w, grid->world_min[k]);
    for (int k = 0; k < 3; ++k) xw_f32_qt(&w, grid->world_max[k]);
    xw_count(&w, grid->node_count);
    xw_count(&w, grid->cell_count);
    xw_count(&w, grid->node_index_count);

    for (size_t i = 0u; i < grid->node_count; ++i) {
        const v3dx_quadtree_node* n = &grid->nodes[i];
        xw_f32_qt(&w, n->bounds_min_x);
        xw_f32_qt(&w, n->bounds_min_y);
        xw_f32_qt(&w, n->bounds_max_x);
        xw_f32_qt(&w, n->bounds_max_y);
        for (int q = 0; q < 4; ++q) xw_i32(&w, n->children[q]);
        xw_u32(&w, n->first_cell);
        xw_u32(&w, n->cell_count);
    }
    for (size_t i = 0u; i < grid->cell_count; ++i) {
        const v3dx_quadtree_cell* c = &grid->cells[i];
        xw_i32(&w, c->cell_x);
        xw_i32(&w, c->cell_y);
        xw_i32(&w, c->cell_z);
        for (int k = 0; k < 3; ++k) xw_f32_qt(&w, c->bounds_min[k]);
        for (int k = 0; k < 3; ++k) xw_f32_qt(&w, c->bounds_max[k]);
        xw_u32(&w, c->first_node_index);
        xw_u32(&w, c->node_count);
        xw_u32(&w, c->flags);
    }
    for (size_t i = 0u; i < grid->node_index_count; ++i) {
        xw_u32(&w, grid->node_indices[i]);
    }
    if (!w.ok) {
        v3d_free_bytes(out);
        return v3dx_fail(err_buf, err_cap, "v3dx_encode_quadtree_grid: write failed");
    }
    return true;
}

V3D_API bool v3dx_decode_quadtree_grid(
    const uint8_t* data,
    size_t size,
    v3dx_quadtree_grid* out_grid,
    char* err_buf,
    size_t err_cap)
{
    if (!out_grid) return v3dx_fail(err_buf, err_cap, "v3dx_decode_quadtree_grid: null out_grid");
    memset(out_grid, 0, sizeof(*out_grid));
    if (!data || size < 52u) return v3dx_fail(err_buf, err_cap, "v3dx_decode_quadtree_grid: truncated payload");

    v3dx_reader r;
    xr_init(&r, data, size);
    uint32_t magic = 0u, ver = 0u, max_depth = 0u;
    uint32_t n_nodes = 0u, n_cells = 0u, n_indices = 0u;
    float cell_size = 0.0f;
    if (!xr_u32_qt(&r, &magic) || magic != V3DX_MAGIC_QUADTREE_GRID)
        return v3dx_fail(err_buf, err_cap, "v3dx_decode_quadtree_grid: invalid magic");
    if (!xr_u32_qt(&r, &ver) || ver != V3DX_QUADTREE_GRID_VERSION)
        return v3dx_fail(err_buf, err_cap, "v3dx_decode_quadtree_grid: unsupported version");
    if (!xr_f32_qt(&r, &cell_size) || cell_size <= 0.0f)
        return v3dx_fail(err_buf, err_cap, "v3dx_decode_quadtree_grid: invalid cell_size");
    if (!xr_u32_qt(&r, &max_depth) || max_depth > V3DX_QUADTREE_MAX_DEPTH)
        return v3dx_fail(err_buf, err_cap, "v3dx_decode_quadtree_grid: invalid max_depth");

    for (int k = 0; k < 3; ++k) if (!xr_f32_qt(&r, &out_grid->world_min[k])) return v3dx_fail(err_buf, err_cap, "v3dx_decode_quadtree_grid: bad world_min");
    for (int k = 0; k < 3; ++k) if (!xr_f32_qt(&r, &out_grid->world_max[k])) return v3dx_fail(err_buf, err_cap, "v3dx_decode_quadtree_grid: bad world_max");
    if (!xr_u32_qt(&r, &n_nodes) || !xr_u32_qt(&r, &n_cells) || !xr_u32_qt(&r, &n_indices))
        return v3dx_fail(err_buf, err_cap, "v3dx_decode_quadtree_grid: truncated counts");
    if (n_nodes > V3DX_QUADTREE_LIMIT_MAX_NODES || n_cells > V3DX_QUADTREE_LIMIT_MAX_CELLS)
        return v3dx_fail(err_buf, err_cap, "v3dx_decode_quadtree_grid: count exceeds limit");

    const size_t expected_rem = (size_t)n_nodes * 40u + (size_t)n_cells * 48u + (size_t)n_indices * 4u;
    if (xr_rem(&r) != expected_rem)
        return v3dx_fail(err_buf, err_cap, "v3dx_decode_quadtree_grid: payload size mismatch");

    out_grid->cell_size = cell_size;
    out_grid->max_depth = max_depth;
    if (n_nodes > 0u) {
        out_grid->nodes = (v3dx_quadtree_node*)malloc((size_t)n_nodes * sizeof(*out_grid->nodes));
        if (!out_grid->nodes) { v3dx_free_quadtree_grid(out_grid); return v3dx_fail(err_buf, err_cap, "v3dx_decode_quadtree_grid: oom"); }
        out_grid->node_count = (size_t)n_nodes;
        for (uint32_t i = 0u; i < n_nodes; ++i) {
            v3dx_quadtree_node* n = &out_grid->nodes[i];
            if (!xr_f32_qt(&r, &n->bounds_min_x) || !xr_f32_qt(&r, &n->bounds_min_y)
                || !xr_f32_qt(&r, &n->bounds_max_x) || !xr_f32_qt(&r, &n->bounds_max_y)
                || !xr_i32_qt(&r, &n->children[0]) || !xr_i32_qt(&r, &n->children[1])
                || !xr_i32_qt(&r, &n->children[2]) || !xr_i32_qt(&r, &n->children[3])
                || !xr_u32_qt(&r, &n->first_cell) || !xr_u32_qt(&r, &n->cell_count)
                || (uint64_t)n->first_cell + (uint64_t)n->cell_count > (uint64_t)n_cells) {
                v3dx_free_quadtree_grid(out_grid);
                return v3dx_fail(err_buf, err_cap, "v3dx_decode_quadtree_grid: invalid node");
            }
            for (int q = 0; q < 4; ++q) {
                if (n->children[q] < -1 || n->children[q] >= (int32_t)n_nodes) {
                    v3dx_free_quadtree_grid(out_grid);
                    return v3dx_fail(err_buf, err_cap, "v3dx_decode_quadtree_grid: child out of range");
                }
            }
        }
    }
    if (n_cells > 0u) {
        out_grid->cells = (v3dx_quadtree_cell*)malloc((size_t)n_cells * sizeof(*out_grid->cells));
        if (!out_grid->cells) { v3dx_free_quadtree_grid(out_grid); return v3dx_fail(err_buf, err_cap, "v3dx_decode_quadtree_grid: oom"); }
        out_grid->cell_count = (size_t)n_cells;
        for (uint32_t i = 0u; i < n_cells; ++i) {
            v3dx_quadtree_cell* c = &out_grid->cells[i];
            if (!xr_i32_qt(&r, &c->cell_x) || !xr_i32_qt(&r, &c->cell_y) || !xr_i32_qt(&r, &c->cell_z)
                || !xr_f32_qt(&r, &c->bounds_min[0]) || !xr_f32_qt(&r, &c->bounds_min[1]) || !xr_f32_qt(&r, &c->bounds_min[2])
                || !xr_f32_qt(&r, &c->bounds_max[0]) || !xr_f32_qt(&r, &c->bounds_max[1]) || !xr_f32_qt(&r, &c->bounds_max[2])
                || !xr_u32_qt(&r, &c->first_node_index) || !xr_u32_qt(&r, &c->node_count) || !xr_u32_qt(&r, &c->flags)
                || (uint64_t)c->first_node_index + (uint64_t)c->node_count > (uint64_t)n_indices) {
                v3dx_free_quadtree_grid(out_grid);
                return v3dx_fail(err_buf, err_cap, "v3dx_decode_quadtree_grid: invalid cell");
            }
        }
    }
    if (n_indices > 0u) {
        out_grid->node_indices = (uint32_t*)malloc((size_t)n_indices * sizeof(*out_grid->node_indices));
        if (!out_grid->node_indices) { v3dx_free_quadtree_grid(out_grid); return v3dx_fail(err_buf, err_cap, "v3dx_decode_quadtree_grid: oom"); }
        out_grid->node_index_count = (size_t)n_indices;
        for (uint32_t i = 0u; i < n_indices; ++i) {
            if (!xr_u32_qt(&r, &out_grid->node_indices[i])) {
                v3dx_free_quadtree_grid(out_grid);
                return v3dx_fail(err_buf, err_cap, "v3dx_decode_quadtree_grid: invalid node_index");
            }
        }
    }
    return xr_end(&r);
}
