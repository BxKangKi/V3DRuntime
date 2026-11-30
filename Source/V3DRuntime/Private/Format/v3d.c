/*
 * Copyright (c) 2026 BxKangKi. SPDX-License-Identifier: MIT
 *
 * V3D ("Virtual3d") portable binary file format implementation (Pure C11).
 */

#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#  define _POSIX_C_SOURCE 200809L
#endif
#if !defined(_WIN32) && !defined(_FILE_OFFSET_BITS)
#  define _FILE_OFFSET_BITS 64
#endif

#ifndef V3D_BUILDING_CORE
#  define V3D_BUILDING_CORE 1
#endif
#include "v3d.h"

#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !defined(_WIN32)
#  include <errno.h>
#  include <fcntl.h>
#  include <sys/stat.h>
#  include <unistd.h>
#endif

static bool v3d_mul_overflow(size_t a, size_t b, size_t* out) {
    if (a != 0u && b > SIZE_MAX / a) return true;
    *out = a * b;
    return false;
}

static void* v3d_malloc_array(size_t count, size_t elem_size) {
    size_t total = 0;
    if (count == 0u || elem_size == 0u || v3d_mul_overflow(count, elem_size, &total)) return NULL;
    return malloc(total);
}

/* ============================================================================
 * 1. Internal Utilities, Memory & Validation Helpers
 * ============================================================================ */

static void v3d_set_err(char* buf, size_t cap, const char* msg) {
    if (!buf || cap == 0) return;
    if (!msg) { buf[0] = '\0'; return; }
    size_t n = strlen(msg);
    if (n >= cap) n = cap - 1;
    memcpy(buf, msg, n);
    buf[n] = '\0';
}

static bool v3d_fail(char* buf, size_t cap, const char* msg) {
    v3d_set_err(buf, cap, msg);
    return false;
}

static bool v3d_host_is_little_endian(void) {
#if defined(__BYTE_ORDER__) && defined(__ORDER_LITTLE_ENDIAN__) && (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
    return true;
#elif defined(_WIN32) || defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(__aarch64__) || defined(_M_ARM64)
    return true;
#else
    const uint16_t probe = 0x0001u;
    uint8_t b = 0;
    memcpy(&b, &probe, 1);
    return b == 1u;
#endif
}

bool v3d_utf8_valid(const char* data, size_t len) {
    if (len == 0) return true;
    if (!data) return false;
    const uint8_t* p = (const uint8_t*)data;
    size_t i = 0;
    while (i < len) {
        while (len - i >= 8u) {
            uint64_t chunk = 0;
            memcpy(&chunk, p + i, 8u);
            if ((chunk & UINT64_C(0x8080808080808080)) != 0) break;
            i += 8u;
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

static bool v3d_valid_name_str(const v3d_str* s) {
    if (!s || !s->data || s->size == 0 || s->size > V3D_MAX_NAME_BYTES) return false;
    if (!v3d_utf8_valid(s->data, s->size)) return false;
    return memchr(s->data, '\0', s->size) == NULL;
}

static bool v3d_str_eq(const v3d_str* a, const v3d_str* b) {
    if (a->size != b->size) return false;
    if (a->size == 0) return true;
    return a->data && b->data && memcmp(a->data, b->data, a->size) == 0;
}

/* Keyed arrays keep their wire order. Only borrowed key pointers are sorted.
 * Name and integer keys are the first field in the records passed below. */
static int v3d_name_cmp(const void* lhs, const void* rhs) {
    const v3d_str* a = *(const v3d_str* const*)lhs;
    const v3d_str* b = *(const v3d_str* const*)rhs;
    if (a->size != b->size) return a->size < b->size ? -1 : 1;
    return memcmp(a->data, b->data, a->size);
}

static bool v3d_sort_unique_names(const v3d_str** names, size_t count) {
    if (count < 2u) return true;
    qsort(names, count, sizeof(*names), v3d_name_cmp);
    for (size_t i = 1; i < count; ++i)
        if (v3d_str_eq(names[i-1], names[i])) return false;
    return true;
}

static bool v3d_check_names(const void* records, size_t count, size_t stride,
                            const void* refs, size_t ref_count, size_t ref_stride, size_t ref_offset) {
    if (!count) return !ref_count;
    const v3d_str* local[32];
    const v3d_str** names = count <= 32u ? local :
        (const v3d_str**)v3d_malloc_array(count, sizeof(*names));
    if (!names) return false;
    bool ok = true;
    for (size_t i = 0; i < count; ++i)
        names[i] = (const v3d_str*)((const unsigned char*)records + i * stride);
    ok = v3d_sort_unique_names(names, count);
    for (size_t i = 0; ok && i < ref_count; ++i) {
        const v3d_str* key = (const v3d_str*)((const unsigned char*)refs + i * ref_stride + ref_offset);
        ok = v3d_valid_name_str(key) && bsearch(&key, names, count, sizeof(*names), v3d_name_cmp) != NULL;
    }
    if (names != local) free(names);
    return ok;
}

#define V3D_UNIQUE_NAMES(rows, count) v3d_check_names((rows), (count), sizeof(*(rows)), NULL, 0, 0, 0)

static int v3d_key_cmp(const void* a, const void* b) {
    const int32_t x = *(const int32_t*)a, y = *(const int32_t*)b;
    return (x > y) - (x < y);
}

static bool v3d_unique_keys(const void* rows, size_t count, size_t stride) {
    if (count < 2u) return true;
    const unsigned char* data = (const unsigned char*)rows;
    /* Most manifest tables are already ascending, with no scratch allocation. */
    size_t i = 1;
    while (i < count && v3d_key_cmp(data + (i-1u)*stride, data + i*stride) < 0) ++i;
    if (i == count) return true;
    int32_t* keys = (int32_t*)v3d_malloc_array(count, sizeof(int32_t));
    if (!keys) return false;
    for (i = 0; i < count; ++i) keys[i] = *(const int32_t*)(data + i*stride);
    qsort(keys, count, sizeof(*keys), v3d_key_cmp);
    for (i = 1; i < count && keys[i] != keys[i-1]; ++i) {}
    free(keys);
    return i == count;
}

static bool v3d_str_dup(v3d_str* dst, const char* src, size_t len) {
    dst->data = NULL;
    dst->size = 0;
    if (len == 0) return true;
    if (!src || len == SIZE_MAX) return false;
    char* p = (char*)malloc(len + 1u);
    if (!p) return false;
    memcpy(p, src, len);
    p[len] = '\0';
    dst->data = p;
    dst->size = len;
    return true;
}

static bool v3d_finite_vec2(v3d_vec2 v) { return isfinite(v.x) && isfinite(v.y); }
static bool v3d_finite_vec3(v3d_vec3 v) { return isfinite(v.x) && isfinite(v.y) && isfinite(v.z); }
static bool v3d_finite_vec4(v3d_vec4 v) { return isfinite(v.x) && isfinite(v.y) && isfinite(v.z) && isfinite(v.w); }
static bool v3d_finite_dvec3(v3d_dvec3 v) { return isfinite(v.x) && isfinite(v.y) && isfinite(v.z); }
static bool v3d_positive_size(v3d_dvec3 v) { return v3d_finite_dvec3(v) && v.x >= 0.0 && v.y >= 0.0 && v.z >= 0.0; }

static bool v3d_finite_transform(v3d_transform v) {
    const v3d_quat q = v.rotation;
    return v3d_finite_dvec3(v.translation) && v3d_finite_dvec3(v.scale) &&
           isfinite(q.x) && isfinite(q.y) && isfinite(q.z) && isfinite(q.w) &&
           fabs(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w - 1.0) < 1e-3;
}

static bool v3d_valid_archive_transform(v3d_transform t) {
    const v3d_quat q = t.rotation;
    const double n = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
    return v3d_finite_dvec3(t.translation) && v3d_finite_dvec3(t.scale) &&
           isfinite(n) && fabs(n - 1.0) <= 1e-4;
}

static bool v3d_valid_guid(v3d_guid g) {
    return (g.v[0] | g.v[1] | g.v[2] | g.v[3]) != 0u;
}

static bool v3d_guid_eq(v3d_guid a, v3d_guid b) {
    return a.v[0] == b.v[0] && a.v[1] == b.v[1] && a.v[2] == b.v[2] && a.v[3] == b.v[3];
}

/* ============================================================================
 * 2. Memory Lifecycle Functions
 * ============================================================================ */

void v3d_free_bytes(v3d_bytes* b) {
    if (!b) return;
    free(b->data);
    b->data = NULL;
    b->size = 0;
    b->capacity = 0;
}

void v3d_free_str(v3d_str* s) {
    if (!s) return;
    free(s->data);
    s->data = NULL;
    s->size = 0;
}

void v3d_free_range(v3d_range* r) {
    if (!r) return;
    v3d_free_str(&r->name);
    memset(r, 0, sizeof(*r));
}

static void v3d_free_primitive(v3d_primitive* p) {
    if (!p) return;
    free(p->positions);
    free(p->normals);
    free(p->tangents);
    for (size_t i = 0; i < p->uv_set_count; ++i) free(p->uvs[i].data);
    free(p->uvs);
    free(p->indices);
    for (size_t i = 0; i < p->joint_set_count; ++i) free(p->joints[i].data);
    free(p->joints);
    for (size_t i = 0; i < p->weight_set_count; ++i) free(p->weights[i].data);
    free(p->weights);
    free(p->colors);
    for (size_t i = 0; i < p->morph_target_count; ++i) {
        v3d_free_str(&p->morph_targets[i].name);
        free(p->morph_targets[i].positions);
        free(p->morph_targets[i].normals);
    }
    free(p->morph_targets);
    for (size_t i = 0; i < p->bone_map_count; ++i) v3d_free_str(&p->bone_map[i].value);
    free(p->bone_map);
    for (size_t i = 0; i < p->weight_map_count; ++i) {
        v3d_free_str(&p->weight_maps[i].key);
        free(p->weight_maps[i].values);
    }
    free(p->weight_maps);
    v3d_free_str(&p->material_name);
    memset(p, 0, sizeof(*p));
}

void v3d_free_mesh(v3d_mesh* m) {
    if (!m) return;
    v3d_free_str(&m->name);
    for (size_t i = 0; i < m->primitive_count; ++i) v3d_free_primitive(&m->primitives[i]);
    free(m->primitives);
    free(m->additional_transforms);
    memset(m, 0, sizeof(*m));
}

void v3d_free_skin(v3d_skin* s) {
    if (!s) return;
    for (size_t i = 0; i < s->bone_count; ++i) v3d_free_str(&s->bones[i].name);
    free(s->bones);
    for (size_t i = 0; i < s->joint_bone_map_count; ++i) v3d_free_str(&s->joint_bone_map[i].value);
    free(s->joint_bone_map);
    memset(s, 0, sizeof(*s));
}

void v3d_free_material(v3d_material* m) {
    if (!m) return;
    v3d_free_str(&m->name);
    v3d_free_str(&m->base_material_path);
    for (size_t i = 0; i < m->scalar_count; ++i) v3d_free_str(&m->scalars[i].name);
    free(m->scalars);
    for (size_t i = 0; i < m->vector_count; ++i) v3d_free_str(&m->vectors[i].name);
    free(m->vectors);
    for (size_t i = 0; i < m->texture_count; ++i) v3d_free_str(&m->textures[i].name);
    free(m->textures);
    memset(m, 0, sizeof(*m));
}

void v3d_free_texture(v3d_texture* t) {
    if (!t) return;
    v3d_free_str(&t->name);
    for (size_t i = 0; i < t->mip_count; ++i) v3d_free_bytes(&t->mips[i].bytes);
    free(t->mips);
    for (size_t i = 0; i < t->alt_mip_count; ++i) v3d_free_bytes(&t->alt_mips[i].bytes);
    free(t->alt_mips);
    memset(t, 0, sizeof(*t));
}

void v3d_free_animation(v3d_animation* a) {
    if (!a) return;
    v3d_free_str(&a->name);
    for (size_t i = 0; i < a->track_count; ++i) {
        v3d_free_str(&a->tracks[i].bone_name);
        free(a->tracks[i].positions);
        free(a->tracks[i].rotations);
        free(a->tracks[i].scales);
    }
    free(a->tracks);
    for (size_t i = 0; i < a->morph_curve_count; ++i) {
        v3d_free_str(&a->morph_curves[i].name);
        free(a->morph_curves[i].keys);
    }
    free(a->morph_curves);
    memset(a, 0, sizeof(*a));
}

void v3d_free_manifest(v3d_manifest* m) {
    if (!m) return;
    for (size_t i = 0; i < m->mesh_range_count; ++i) v3d_free_range(&m->mesh_ranges[i].value);
    free(m->mesh_ranges);
    for (size_t i = 0; i < m->skin_range_count; ++i) v3d_free_range(&m->skin_ranges[i].value);
    free(m->skin_ranges);
    for (size_t i = 0; i < m->material_range_count; ++i) v3d_free_range(&m->material_ranges[i].value);
    free(m->material_ranges);
    for (size_t i = 0; i < m->texture_range_count; ++i) v3d_free_range(&m->texture_ranges[i].value);
    free(m->texture_ranges);
    for (size_t i = 0; i < m->animation_range_count; ++i) v3d_free_range(&m->animation_ranges[i].value);
    free(m->animation_ranges);
    for (size_t i = 0; i < m->mesh_name_count; ++i) v3d_free_str(&m->mesh_names[i].value);
    free(m->mesh_names);
    memset(m, 0, sizeof(*m));
}

static void v3d_free_mesh_settings(v3d_mesh_settings* s) {
    if (!s) return;
    free(s->colliders);
    free(s->lights);
    memset(s, 0, sizeof(*s));
}

void v3d_free_model_metadata(v3d_model_metadata* m) {
    if (!m) return;
    for (size_t i = 0; i < m->node_count; ++i) v3d_free_str(&m->nodes[i].name);
    free(m->nodes);
    for (size_t i = 0; i < m->instance_count; ++i) {
        v3d_free_str(&m->instances[i].key);
        v3d_free_str(&m->instances[i].value.mesh_name);
    }
    free(m->instances);
    for (size_t i = 0; i < m->water_count; ++i) v3d_free_str(&m->waters[i].key);
    free(m->waters);
    for (size_t i = 0; i < m->mesh_count; ++i) {
        v3d_free_str(&m->meshes[i].key);
        v3d_free_mesh_settings(&m->meshes[i].value.settings);
    }
    free(m->meshes);
    for (size_t i = 0; i < m->setting_count; ++i) {
        v3d_free_str(&m->settings[i].key);
        v3d_free_mesh_settings(&m->settings[i].value);
    }
    free(m->settings);
    for (size_t i = 0; i < m->extension_count; ++i) v3d_free_bytes(&m->extensions[i].payload);
    free(m->extensions);
    memset(m, 0, sizeof(*m));
}


void v3d_free_archive_directory(v3d_archive_directory* d) {
    if (!d) return;
    for (size_t i = 0; i < d->model_count; ++i) {
        v3d_free_str(&d->models[i].name);
        v3d_free_str(&d->models[i].display_name);
        v3d_free_range(&d->models[i].definition_range);
        v3d_free_range(&d->models[i].metadata_range);
        v3d_free_range(&d->models[i].manifest_range);
    }
    free(d->models);
    memset(d, 0, sizeof(*d));
}

/* ============================================================================
 * 3. Core Utilities: IEEE 802.3 CRC32, GUID, Texture Format & Mesh Bounds
 * ============================================================================ */

static const uint32_t v3d_crc32_slice4[4][256] = {
    {
        0x00000000u,0x77073096u,0xee0e612cu,0x990951bau,0x076dc419u,0x706af48fu,0xe963a535u,0x9e6495a3u,
        0x0edb8832u,0x79dcb8a4u,0xe0d5e91eu,0x97d2d988u,0x09b64c2bu,0x7eb17cbdu,0xe7b82d07u,0x90bf1d91u,
        0x1db71064u,0x6ab020f2u,0xf3b97148u,0x84be41deu,0x1adad47du,0x6ddde4ebu,0xf4d4b551u,0x83d385c7u,
        0x136c9856u,0x646ba8c0u,0xfd62f97au,0x8a65c9ecu,0x14015c4fu,0x63066cd9u,0xfa0f3d63u,0x8d080df5u,
        0x3b6e20c8u,0x4c69105eu,0xd56041e4u,0xa2677172u,0x3c03e4d1u,0x4b04d447u,0xd20d85fdu,0xa50ab56bu,
        0x35b5a8fau,0x42b2986cu,0xdbbbc9d6u,0xacbcf940u,0x32d86ce3u,0x45df5c75u,0xdcd60dcfu,0xabd13d59u,
        0x26d930acu,0x51de003au,0xc8d75180u,0xbfd06116u,0x21b4f4b5u,0x56b3c423u,0xcfba9599u,0xb8bda50fu,
        0x2802b89eu,0x5f058808u,0xc60cd9b2u,0xb10be924u,0x2f6f7c87u,0x58684c11u,0xc1611dabu,0xb6662d3du,
        0x76dc4190u,0x01db7106u,0x98d220bcu,0xefd5102au,0x71b18589u,0x06b6b51fu,0x9fbfe4a5u,0xe8b8d433u,
        0x7807c9a2u,0x0f00f934u,0x9609a88eu,0xe10e9818u,0x7f6a0dbbu,0x086d3d2du,0x91646c97u,0xe6635c01u,
        0x6b6b51f4u,0x1c6c6162u,0x856530d8u,0xf262004eu,0x6c0695edu,0x1b01a57bu,0x8208f4c1u,0xf50fc457u,
        0x65b0d9c6u,0x12b7e950u,0x8bbeb8eau,0xfcb9887cu,0x62dd1ddfu,0x15da2d49u,0x8cd37cf3u,0xfbd44c65u,
        0x4db26158u,0x3ab551ceu,0xa3bc0074u,0xd4bb30e2u,0x4adfa541u,0x3dd895d7u,0xa4d1c46du,0xd3d6f4fbu,
        0x4369e96au,0x346ed9fcu,0xad678846u,0xda60b8d0u,0x44042d73u,0x33031de5u,0xaa0a4c5fu,0xdd0d7cc9u,
        0x5005713cu,0x270241aau,0xbe0b1010u,0xc90c2086u,0x5768b525u,0x206f85b3u,0xb966d409u,0xce61e49fu,
        0x5edef90eu,0x29d9c998u,0xb0d09822u,0xc7d7a8b4u,0x59b33d17u,0x2eb40d81u,0xb7bd5c3bu,0xc0ba6cadu,
        0xedb88320u,0x9abfb3b6u,0x03b6e20cu,0x74b1d29au,0xead54739u,0x9dd277afu,0x04db2615u,0x73dc1683u,
        0xe3630b12u,0x94643b84u,0x0d6d6a3eu,0x7a6a5aa8u,0xe40ecf0bu,0x9309ff9du,0x0a00ae27u,0x7d079eb1u,
        0xf00f9344u,0x8708a3d2u,0x1e01f268u,0x6906c2feu,0xf762575du,0x806567cbu,0x196c3671u,0x6e6b06e7u,
        0xfed41b76u,0x89d32be0u,0x10da7a5au,0x67dd4accu,0xf9b9df6fu,0x8ebeeff9u,0x17b7be43u,0x60b08ed5u,
        0xd6d6a3e8u,0xa1d1937eu,0x38d8c2c4u,0x4fdff252u,0xd1bb67f1u,0xa6bc5767u,0x3fb506ddu,0x48b2364bu,
        0xd80d2bdau,0xaf0a1b4cu,0x36034af6u,0x41047a60u,0xdf60efc3u,0xa867df55u,0x316e8eefu,0x4669be79u,
        0xcb61b38cu,0xbc66831au,0x256fd2a0u,0x5268e236u,0xcc0c7795u,0xbb0b4703u,0x220216b9u,0x5505262fu,
        0xc5ba3bbeu,0xb2bd0b28u,0x2bb45a92u,0x5cb36a04u,0xc2d7ffa7u,0xb5d0cf31u,0x2cd99e8bu,0x5bdeae1du,
        0x9b64c2b0u,0xec63f226u,0x756aa39cu,0x026d930au,0x9c0906a9u,0xeb0e363fu,0x72076785u,0x05005713u,
        0x95bf4a82u,0xe2b87a14u,0x7bb12baeu,0x0cb61b38u,0x92d28e9bu,0xe5d5be0du,0x7cdcefb7u,0x0bdbdf21u,
        0x86d3d2d4u,0xf1d4e242u,0x68ddb3f8u,0x1fda836eu,0x81be16cdu,0xf6b9265bu,0x6fb077e1u,0x18b74777u,
        0x88085ae6u,0xff0f6a70u,0x66063bcau,0x11010b5cu,0x8f659effu,0xf862ae69u,0x616bffd3u,0x166ccf45u,
        0xa00ae278u,0xd70dd2eeu,0x4e048354u,0x3903b3c2u,0xa7672661u,0xd06016f7u,0x4969474du,0x3e6e77dbu,
        0xaed16a4au,0xd9d65adcu,0x40df0b66u,0x37d83bf0u,0xa9bcae53u,0xdebb9ec5u,0x47b2cf7fu,0x30b5ffe9u,
        0xbdbdf21cu,0xcabac28au,0x53b39330u,0x24b4a3a6u,0xbad03605u,0xcdd70693u,0x54de5729u,0x23d967bfu,
        0xb3667a2eu,0xc4614ab8u,0x5d681b02u,0x2a6f2b94u,0xb40bbe37u,0xc30c8ea1u,0x5a05df1bu,0x2d02ef8du
    },
    {
        0x00000000u,0x191b3141u,0x32366282u,0x2b2d53c3u,0x646cc504u,0x7d77f445u,0x565aa786u,0x4f4196c7u,
        0xc8d98a08u,0xd1c2bb49u,0xfaefe88au,0xe3f4d9cbu,0xacb54f0cu,0xb5ae7e4du,0x9e832d8eu,0x87981ccfu,
        0x4ac21251u,0x53d92310u,0x78f470d3u,0x61ef4192u,0x2eaed755u,0x37b5e614u,0x1c98b5d7u,0x05838496u,
        0x821b9859u,0x9b00a918u,0xb02dfadbu,0xa936cb9au,0xe6775d5du,0xff6c6c1cu,0xd4413fdfu,0xcd5a0e9eu,
        0x958424a2u,0x8c9f15e3u,0xa7b24620u,0xbea97761u,0xf1e8e1a6u,0xe8f3d0e7u,0xc3de8324u,0xdac5b265u,
        0x5d5daeaau,0x44469febu,0x6f6bcc28u,0x7670fd69u,0x39316baeu,0x202a5aefu,0x0b07092cu,0x121c386du,
        0xdf4636f3u,0xc65d07b2u,0xed705471u,0xf46b6530u,0xbb2af3f7u,0xa231c2b6u,0x891c9175u,0x9007a034u,
        0x179fbcfbu,0x0e848dbau,0x25a9de79u,0x3cb2ef38u,0x73f379ffu,0x6ae848beu,0x41c51b7du,0x58de2a3cu,
        0xf0794f05u,0xe9627e44u,0xc24f2d87u,0xdb541cc6u,0x94158a01u,0x8d0ebb40u,0xa623e883u,0xbf38d9c2u,
        0x38a0c50du,0x21bbf44cu,0x0a96a78fu,0x138d96ceu,0x5ccc0009u,0x45d73148u,0x6efa628bu,0x77e153cau,
        0xbabb5d54u,0xa3a06c15u,0x888d3fd6u,0x91960e97u,0xded79850u,0xc7cca911u,0xece1fad2u,0xf5facb93u,
        0x7262d75cu,0x6b79e61du,0x4054b5deu,0x594f849fu,0x160e1258u,0x0f152319u,0x243870dau,0x3d23419bu,
        0x65fd6ba7u,0x7ce65ae6u,0x57cb0925u,0x4ed03864u,0x0191aea3u,0x188a9fe2u,0x33a7cc21u,0x2abcfd60u,
        0xad24e1afu,0xb43fd0eeu,0x9f12832du,0x8609b26cu,0xc94824abu,0xd05315eau,0xfb7e4629u,0xe2657768u,
        0x2f3f79f6u,0x362448b7u,0x1d091b74u,0x04122a35u,0x4b53bcf2u,0x52488db3u,0x7965de70u,0x607eef31u,
        0xe7e6f3feu,0xfefdc2bfu,0xd5d0917cu,0xcccba03du,0x838a36fau,0x9a9107bbu,0xb1bc5478u,0xa8a76539u,
        0x3b83984bu,0x2298a90au,0x09b5fac9u,0x10aecb88u,0x5fef5d4fu,0x46f46c0eu,0x6dd93fcdu,0x74c20e8cu,
        0xf35a1243u,0xea412302u,0xc16c70c1u,0xd8774180u,0x9736d747u,0x8e2de606u,0xa500b5c5u,0xbc1b8484u,
        0x71418a1au,0x685abb5bu,0x4377e898u,0x5a6cd9d9u,0x152d4f1eu,0x0c367e5fu,0x271b2d9cu,0x3e001cddu,
        0xb9980012u,0xa0833153u,0x8bae6290u,0x92b553d1u,0xddf4c516u,0xc4eff457u,0xefc2a794u,0xf6d996d5u,
        0xae07bce9u,0xb71c8da8u,0x9c31de6bu,0x852aef2au,0xca6b79edu,0xd37048acu,0xf85d1b6fu,0xe1462a2eu,
        0x66de36e1u,0x7fc507a0u,0x54e85463u,0x4df36522u,0x02b2f3e5u,0x1ba9c2a4u,0x30849167u,0x299fa026u,
        0xe4c5aeb8u,0xfdde9ff9u,0xd6f3cc3au,0xcfe8fd7bu,0x80a96bbcu,0x99b25afdu,0xb29f093eu,0xab84387fu,
        0x2c1c24b0u,0x350715f1u,0x1e2a4632u,0x07317773u,0x4870e1b4u,0x516bd0f5u,0x7a468336u,0x635db277u,
        0xcbfad74eu,0xd2e1e60fu,0xf9ccb5ccu,0xe0d7848du,0xaf96124au,0xb68d230bu,0x9da070c8u,0x84bb4189u,
        0x03235d46u,0x1a386c07u,0x31153fc4u,0x280e0e85u,0x674f9842u,0x7e54a903u,0x5579fac0u,0x4c62cb81u,
        0x8138c51fu,0x9823f45eu,0xb30ea79du,0xaa1596dcu,0xe554001bu,0xfc4f315au,0xd7626299u,0xce7953d8u,
        0x49e14f17u,0x50fa7e56u,0x7bd72d95u,0x62cc1cd4u,0x2d8d8a13u,0x3496bb52u,0x1fbbe891u,0x06a0d9d0u,
        0x5e7ef3ecu,0x4765c2adu,0x6c48916eu,0x7553a02fu,0x3a1236e8u,0x230907a9u,0x0824546au,0x113f652bu,
        0x96a779e4u,0x8fbc48a5u,0xa4911b66u,0xbd8a2a27u,0xf2cbbce0u,0xebd08da1u,0xc0fdde62u,0xd9e6ef23u,
        0x14bce1bdu,0x0da7d0fcu,0x268a833fu,0x3f91b27eu,0x70d024b9u,0x69cb15f8u,0x42e6463bu,0x5bfd777au,
        0xdc656bb5u,0xc57e5af4u,0xee530937u,0xf7483876u,0xb809aeb1u,0xa1129ff0u,0x8a3fcc33u,0x9324fd72u
    },
    {
        0x00000000u,0x01c26a37u,0x0384d46eu,0x0246be59u,0x0709a8dcu,0x06cbc2ebu,0x048d7cb2u,0x054f1685u,
        0x0e1351b8u,0x0fd13b8fu,0x0d9785d6u,0x0c55efe1u,0x091af964u,0x08d89353u,0x0a9e2d0au,0x0b5c473du,
        0x1c26a370u,0x1de4c947u,0x1fa2771eu,0x1e601d29u,0x1b2f0bacu,0x1aed619bu,0x18abdfc2u,0x1969b5f5u,
        0x1235f2c8u,0x13f798ffu,0x11b126a6u,0x10734c91u,0x153c5a14u,0x14fe3023u,0x16b88e7au,0x177ae44du,
        0x384d46e0u,0x398f2cd7u,0x3bc9928eu,0x3a0bf8b9u,0x3f44ee3cu,0x3e86840bu,0x3cc03a52u,0x3d025065u,
        0x365e1758u,0x379c7d6fu,0x35dac336u,0x3418a901u,0x3157bf84u,0x3095d5b3u,0x32d36beau,0x331101ddu,
        0x246be590u,0x25a98fa7u,0x27ef31feu,0x262d5bc9u,0x23624d4cu,0x22a0277bu,0x20e69922u,0x2124f315u,
        0x2a78b428u,0x2bbade1fu,0x29fc6046u,0x283e0a71u,0x2d711cf4u,0x2cb376c3u,0x2ef5c89au,0x2f37a2adu,
        0x709a8dc0u,0x7158e7f7u,0x731e59aeu,0x72dc3399u,0x7793251cu,0x76514f2bu,0x7417f172u,0x75d59b45u,
        0x7e89dc78u,0x7f4bb64fu,0x7d0d0816u,0x7ccf6221u,0x798074a4u,0x78421e93u,0x7a04a0cau,0x7bc6cafdu,
        0x6cbc2eb0u,0x6d7e4487u,0x6f38fadeu,0x6efa90e9u,0x6bb5866cu,0x6a77ec5bu,0x68315202u,0x69f33835u,
        0x62af7f08u,0x636d153fu,0x612bab66u,0x60e9c151u,0x65a6d7d4u,0x6464bde3u,0x662203bau,0x67e0698du,
        0x48d7cb20u,0x4915a117u,0x4b531f4eu,0x4a917579u,0x4fde63fcu,0x4e1c09cbu,0x4c5ab792u,0x4d98dda5u,
        0x46c49a98u,0x4706f0afu,0x45404ef6u,0x448224c1u,0x41cd3244u,0x400f5873u,0x4249e62au,0x438b8c1du,
        0x54f16850u,0x55330267u,0x5775bc3eu,0x56b7d609u,0x53f8c08cu,0x523aaabbu,0x507c14e2u,0x51be7ed5u,
        0x5ae239e8u,0x5b2053dfu,0x5966ed86u,0x58a487b1u,0x5deb9134u,0x5c29fb03u,0x5e6f455au,0x5fad2f6du,
        0xe1351b80u,0xe0f771b7u,0xe2b1cfeeu,0xe373a5d9u,0xe63cb35cu,0xe7fed96bu,0xe5b86732u,0xe47a0d05u,
        0xef264a38u,0xeee4200fu,0xeca29e56u,0xed60f461u,0xe82fe2e4u,0xe9ed88d3u,0xebab368au,0xea695cbdu,
        0xfd13b8f0u,0xfcd1d2c7u,0xfe976c9eu,0xff5506a9u,0xfa1a102cu,0xfbd87a1bu,0xf99ec442u,0xf85cae75u,
        0xf300e948u,0xf2c2837fu,0xf0843d26u,0xf1465711u,0xf4094194u,0xf5cb2ba3u,0xf78d95fau,0xf64fffcdu,
        0xd9785d60u,0xd8ba3757u,0xdafc890eu,0xdb3ee339u,0xde71f5bcu,0xdfb39f8bu,0xddf521d2u,0xdc374be5u,
        0xd76b0cd8u,0xd6a966efu,0xd4efd8b6u,0xd52db281u,0xd062a404u,0xd1a0ce33u,0xd3e6706au,0xd2241a5du,
        0xc55efe10u,0xc49c9427u,0xc6da2a7eu,0xc7184049u,0xc25756ccu,0xc3953cfbu,0xc1d382a2u,0xc011e895u,
        0xcb4dafa8u,0xca8fc59fu,0xc8c97bc6u,0xc90b11f1u,0xcc440774u,0xcd866d43u,0xcfc0d31au,0xce02b92du,
        0x91af9640u,0x906dfc77u,0x922b422eu,0x93e92819u,0x96a63e9cu,0x976454abu,0x9522eaf2u,0x94e080c5u,
        0x9fbcc7f8u,0x9e7eadcfu,0x9c381396u,0x9dfa79a1u,0x98b56f24u,0x99770513u,0x9b31bb4au,0x9af3d17du,
        0x8d893530u,0x8c4b5f07u,0x8e0de15eu,0x8fcf8b69u,0x8a809decu,0x8b42f7dbu,0x89044982u,0x88c623b5u,
        0x839a6488u,0x82580ebfu,0x801eb0e6u,0x81dcdad1u,0x8493cc54u,0x8551a663u,0x8717183au,0x86d5720du,
        0xa9e2d0a0u,0xa820ba97u,0xaa6604ceu,0xaba46ef9u,0xaeeb787cu,0xaf29124bu,0xad6fac12u,0xacadc625u,
        0xa7f18118u,0xa633eb2fu,0xa4755576u,0xa5b73f41u,0xa0f829c4u,0xa13a43f3u,0xa37cfdaau,0xa2be979du,
        0xb5c473d0u,0xb40619e7u,0xb640a7beu,0xb782cd89u,0xb2cddb0cu,0xb30fb13bu,0xb1490f62u,0xb08b6555u,
        0xbbd72268u,0xba15485fu,0xb853f606u,0xb9919c31u,0xbcde8ab4u,0xbd1ce083u,0xbf5a5edau,0xbe9834edu
    },
    {
        0x00000000u,0xb8bc6765u,0xaa09c88bu,0x12b5afeeu,0x8f629757u,0x37def032u,0x256b5fdcu,0x9dd738b9u,
        0xc5b428efu,0x7d084f8au,0x6fbde064u,0xd7018701u,0x4ad6bfb8u,0xf26ad8ddu,0xe0df7733u,0x58631056u,
        0x5019579fu,0xe8a530fau,0xfa109f14u,0x42acf871u,0xdf7bc0c8u,0x67c7a7adu,0x75720843u,0xcdce6f26u,
        0x95ad7f70u,0x2d111815u,0x3fa4b7fbu,0x8718d09eu,0x1acfe827u,0xa2738f42u,0xb0c620acu,0x087a47c9u,
        0xa032af3eu,0x188ec85bu,0x0a3b67b5u,0xb28700d0u,0x2f503869u,0x97ec5f0cu,0x8559f0e2u,0x3de59787u,
        0x658687d1u,0xdd3ae0b4u,0xcf8f4f5au,0x7733283fu,0xeae41086u,0x525877e3u,0x40edd80du,0xf851bf68u,
        0xf02bf8a1u,0x48979fc4u,0x5a22302au,0xe29e574fu,0x7f496ff6u,0xc7f50893u,0xd540a77du,0x6dfcc018u,
        0x359fd04eu,0x8d23b72bu,0x9f9618c5u,0x272a7fa0u,0xbafd4719u,0x0241207cu,0x10f48f92u,0xa848e8f7u,
        0x9b14583du,0x23a83f58u,0x311d90b6u,0x89a1f7d3u,0x1476cf6au,0xaccaa80fu,0xbe7f07e1u,0x06c36084u,
        0x5ea070d2u,0xe61c17b7u,0xf4a9b859u,0x4c15df3cu,0xd1c2e785u,0x697e80e0u,0x7bcb2f0eu,0xc377486bu,
        0xcb0d0fa2u,0x73b168c7u,0x6104c729u,0xd9b8a04cu,0x446f98f5u,0xfcd3ff90u,0xee66507eu,0x56da371bu,
        0x0eb9274du,0xb6054028u,0xa4b0efc6u,0x1c0c88a3u,0x81dbb01au,0x3967d77fu,0x2bd27891u,0x936e1ff4u,
        0x3b26f703u,0x839a9066u,0x912f3f88u,0x299358edu,0xb4446054u,0x0cf80731u,0x1e4da8dfu,0xa6f1cfbau,
        0xfe92dfecu,0x462eb889u,0x549b1767u,0xec277002u,0x71f048bbu,0xc94c2fdeu,0xdbf98030u,0x6345e755u,
        0x6b3fa09cu,0xd383c7f9u,0xc1366817u,0x798a0f72u,0xe45d37cbu,0x5ce150aeu,0x4e54ff40u,0xf6e89825u,
        0xae8b8873u,0x1637ef16u,0x048240f8u,0xbc3e279du,0x21e91f24u,0x99557841u,0x8be0d7afu,0x335cb0cau,
        0xed59b63bu,0x55e5d15eu,0x47507eb0u,0xffec19d5u,0x623b216cu,0xda874609u,0xc832e9e7u,0x708e8e82u,
        0x28ed9ed4u,0x9051f9b1u,0x82e4565fu,0x3a58313au,0xa78f0983u,0x1f336ee6u,0x0d86c108u,0xb53aa66du,
        0xbd40e1a4u,0x05fc86c1u,0x1749292fu,0xaff54e4au,0x322276f3u,0x8a9e1196u,0x982bbe78u,0x2097d91du,
        0x78f4c94bu,0xc048ae2eu,0xd2fd01c0u,0x6a4166a5u,0xf7965e1cu,0x4f2a3979u,0x5d9f9697u,0xe523f1f2u,
        0x4d6b1905u,0xf5d77e60u,0xe762d18eu,0x5fdeb6ebu,0xc2098e52u,0x7ab5e937u,0x680046d9u,0xd0bc21bcu,
        0x88df31eau,0x3063568fu,0x22d6f961u,0x9a6a9e04u,0x07bda6bdu,0xbf01c1d8u,0xadb46e36u,0x15080953u,
        0x1d724e9au,0xa5ce29ffu,0xb77b8611u,0x0fc7e174u,0x9210d9cdu,0x2aacbea8u,0x38191146u,0x80a57623u,
        0xd8c66675u,0x607a0110u,0x72cfaefeu,0xca73c99bu,0x57a4f122u,0xef189647u,0xfdad39a9u,0x45115eccu,
        0x764dee06u,0xcef18963u,0xdc44268du,0x64f841e8u,0xf92f7951u,0x41931e34u,0x5326b1dau,0xeb9ad6bfu,
        0xb3f9c6e9u,0x0b45a18cu,0x19f00e62u,0xa14c6907u,0x3c9b51beu,0x842736dbu,0x96929935u,0x2e2efe50u,
        0x2654b999u,0x9ee8defcu,0x8c5d7112u,0x34e11677u,0xa9362eceu,0x118a49abu,0x033fe645u,0xbb838120u,
        0xe3e09176u,0x5b5cf613u,0x49e959fdu,0xf1553e98u,0x6c820621u,0xd43e6144u,0xc68bceaau,0x7e37a9cfu,
        0xd67f4138u,0x6ec3265du,0x7c7689b3u,0xc4caeed6u,0x591dd66fu,0xe1a1b10au,0xf3141ee4u,0x4ba87981u,
        0x13cb69d7u,0xab770eb2u,0xb9c2a15cu,0x017ec639u,0x9ca9fe80u,0x241599e5u,0x36a0360bu,0x8e1c516eu,
        0x866616a7u,0x3eda71c2u,0x2c6fde2cu,0x94d3b949u,0x090481f0u,0xb1b8e695u,0xa30d497bu,0x1bb12e1eu,
        0x43d23e48u,0xfb6e592du,0xe9dbf6c3u,0x516791a6u,0xccb0a91fu,0x740cce7au,0x66b96194u,0xde0506f1u
    }
};

uint32_t v3d_crc32(const uint8_t* data, size_t size) {
    if (!data || size == 0u) return 0u;
    uint32_t crc = 0xffffffffu;
    size_t i = 0u;
    while (i + 4u <= size) {
        uint32_t word = 0u;
        if (v3d_host_is_little_endian()) {
            memcpy(&word, data + i, 4u);
        } else {
            word = (uint32_t)data[i] |
                   ((uint32_t)data[i + 1u] << 8) |
                   ((uint32_t)data[i + 2u] << 16) |
                   ((uint32_t)data[i + 3u] << 24);
        }
        crc ^= word;
        crc = v3d_crc32_slice4[3][crc & 0xffu] ^
              v3d_crc32_slice4[2][(crc >> 8) & 0xffu] ^
              v3d_crc32_slice4[1][(crc >> 16) & 0xffu] ^
              v3d_crc32_slice4[0][(crc >> 24) & 0xffu];
        i += 4u;
    }
    while (i < size) {
        crc = v3d_crc32_slice4[0][(crc ^ data[i++]) & 0xffu] ^ (crc >> 8);
    }
    return crc ^ 0xffffffffu;
}

void v3d_guid_digits(v3d_guid value, char out33[33]) {
    static const char digits[] = "0123456789ABCDEF";
    size_t pos = 0;
    for (int w = 0; w < 4; ++w) {
        const uint32_t word = value.v[w];
        for (int shift = 28; shift >= 0; shift -= 4) {
            out33[pos++] = digits[(word >> shift) & 15u];
        }
    }
    out33[32] = '\0';
}

v3d_texture_format_desc v3d_get_texture_format_desc(v3d_texture_format format) {
    v3d_texture_format_desc d = {0, 0, 0, false};
    switch (format) {
    case V3D_TEXFMT_RGBA8_UNORM:      d.block_w = 1; d.block_h = 1; d.block_bytes = 4;  d.sw_rgba8_decodable = true;  break;
    case V3D_TEXFMT_BGRA8_UNORM:      d.block_w = 1; d.block_h = 1; d.block_bytes = 4;  d.sw_rgba8_decodable = true;  break;
    case V3D_TEXFMT_R8_UNORM:         d.block_w = 1; d.block_h = 1; d.block_bytes = 1;  d.sw_rgba8_decodable = true;  break;
    case V3D_TEXFMT_RG8_UNORM:        d.block_w = 1; d.block_h = 1; d.block_bytes = 2;  d.sw_rgba8_decodable = true;  break;
    case V3D_TEXFMT_R16_UNORM:        d.block_w = 1; d.block_h = 1; d.block_bytes = 2;  d.sw_rgba8_decodable = false; break;
    case V3D_TEXFMT_R16_FLOAT:        d.block_w = 1; d.block_h = 1; d.block_bytes = 2;  d.sw_rgba8_decodable = false; break;
    case V3D_TEXFMT_R32_FLOAT:        d.block_w = 1; d.block_h = 1; d.block_bytes = 4;  d.sw_rgba8_decodable = false; break;
    case V3D_TEXFMT_RGBA16_FLOAT:     d.block_w = 1; d.block_h = 1; d.block_bytes = 8;  d.sw_rgba8_decodable = false; break;
    case V3D_TEXFMT_RGBA32_FLOAT:     d.block_w = 1; d.block_h = 1; d.block_bytes = 16; d.sw_rgba8_decodable = false; break;
    case V3D_TEXFMT_BC1_UNORM:        d.block_w = 4; d.block_h = 4; d.block_bytes = 8;  d.sw_rgba8_decodable = true;  break;
    case V3D_TEXFMT_BC2_UNORM:        d.block_w = 4; d.block_h = 4; d.block_bytes = 16; d.sw_rgba8_decodable = false; break;
    case V3D_TEXFMT_BC3_UNORM:        d.block_w = 4; d.block_h = 4; d.block_bytes = 16; d.sw_rgba8_decodable = true;  break;
    case V3D_TEXFMT_BC4_UNORM:        d.block_w = 4; d.block_h = 4; d.block_bytes = 8;  d.sw_rgba8_decodable = false; break;
    case V3D_TEXFMT_BC5_UNORM:        d.block_w = 4; d.block_h = 4; d.block_bytes = 16; d.sw_rgba8_decodable = true;  break;
    case V3D_TEXFMT_BC6H_UFLOAT:      d.block_w = 4; d.block_h = 4; d.block_bytes = 16; d.sw_rgba8_decodable = false; break;
    case V3D_TEXFMT_BC7_UNORM:        d.block_w = 4; d.block_h = 4; d.block_bytes = 16; d.sw_rgba8_decodable = false; break;
    case V3D_TEXFMT_ASTC_4X4_UNORM:   d.block_w = 4; d.block_h = 4; d.block_bytes = 16; d.sw_rgba8_decodable = false; break;
    case V3D_TEXFMT_ASTC_6X6_UNORM:   d.block_w = 6; d.block_h = 6; d.block_bytes = 16; d.sw_rgba8_decodable = false; break;
    case V3D_TEXFMT_ASTC_8X8_UNORM:   d.block_w = 8; d.block_h = 8; d.block_bytes = 16; d.sw_rgba8_decodable = false; break;
    case V3D_TEXFMT_ASTC_10X10_UNORM: d.block_w = 10; d.block_h = 10; d.block_bytes = 16; d.sw_rgba8_decodable = false; break;
    case V3D_TEXFMT_ASTC_12X12_UNORM: d.block_w = 12; d.block_h = 12; d.block_bytes = 16; d.sw_rgba8_decodable = false; break;
    case V3D_TEXFMT_ETC2_RGB8_UNORM:  d.block_w = 4; d.block_h = 4; d.block_bytes = 8;  d.sw_rgba8_decodable = true;  break;
    case V3D_TEXFMT_ETC2_RGBA8_UNORM: d.block_w = 4; d.block_h = 4; d.block_bytes = 16; d.sw_rgba8_decodable = true;  break;
    default: break;
    }
    return d;
}

bool v3d_texture_mip_bytes(v3d_texture_format format, uint32_t w, uint32_t h,
                           uint32_t layers, uint64_t* out) {
    if (!out) return false;
    const v3d_texture_format_desc desc = v3d_get_texture_format_desc(format);
    if (!desc.block_bytes || !w || !h || !layers ||
        w > V3D_LIMIT_MAX_TEXTURE_DIM || h > V3D_LIMIT_MAX_TEXTURE_DIM || layers > V3D_MAX_TEXTURE_LAYERS) {
        *out = 0;
        return false;
    }
    const uint64_t bx = ((uint64_t)w + desc.block_w - 1u) / desc.block_w;
    const uint64_t by = ((uint64_t)h + desc.block_h - 1u) / desc.block_h;
    *out = bx * by * desc.block_bytes * layers;
    return *out <= V3D_MAX_MEMBER_BYTES;
}

v3d_bounds v3d_mesh_bounds(const v3d_mesh* value) {
    v3d_bounds b;
    memset(&b, 0, sizeof(b));
    if (!value || (value->primitive_count > 0 && !value->primitives)) return b;
    for (size_t pi = 0; pi < value->primitive_count; ++pi) {
        const v3d_primitive* p = &value->primitives[pi];
        if (p->position_count > 0 && !p->positions) continue;
        for (size_t vi = 0; vi < p->position_count; ++vi) {
            const v3d_vec3 v = p->positions[vi];
            if (!v3d_finite_vec3(v)) continue;
            if (!b.valid) {
                b.minimum.x = b.maximum.x = (double)v.x;
                b.minimum.y = b.maximum.y = (double)v.y;
                b.minimum.z = b.maximum.z = (double)v.z;
                b.valid = true;
            } else {
                if ((double)v.x < b.minimum.x) b.minimum.x = (double)v.x;
                if ((double)v.y < b.minimum.y) b.minimum.y = (double)v.y;
                if ((double)v.z < b.minimum.z) b.minimum.z = (double)v.z;
                if ((double)v.x > b.maximum.x) b.maximum.x = (double)v.x;
                if ((double)v.y > b.maximum.y) b.maximum.y = (double)v.y;
                if ((double)v.z > b.maximum.z) b.maximum.z = (double)v.z;
            }
        }
    }
    return b;
}


bool v3d_safe_member_name(const char* s, size_t len) {
    if (!s || len == 0 || len > V3D_MAX_NAME_BYTES || !v3d_utf8_valid(s, len)) return false;
    size_t start = 0;
    for (size_t i = 0; i <= len; ++i) {
        if (i == len || s[i] == '/') {
            const size_t n = i - start;
            if (!n || (s[start] == '.' && (n == 1u || (n == 2u && s[start+1] == '.')))) return false;
            start = i + 1u;
        } else if (s[i] == '\\' || s[i] == ':' || (unsigned char)s[i] < 32u || s[i] == 127) return false;
    }
    return true;
}

bool v3d_suffix(const char* s, size_t len, const char* end, size_t end_len) {
    if (!s || !end || len < end_len) return false;
    return memcmp(s + (len - end_len), end, end_len) == 0;
}

bool v3d_valid_range(const v3d_range* r, uint64_t end, uint64_t limit) {
    if (!r) return false;
    const char* n = r->name.data;
    const size_t nl = r->name.size;
    if (!v3d_safe_member_name(n, nl)) return false;
    const bool valid_ext = v3d_suffix(n, nl, ".dat", 4) || v3d_suffix(n, nl, ".json", 5) ||
                           v3d_suffix(n, nl, ".wav", 4) ||
                           v3d_suffix(n, nl, ".luac", 5);
    return valid_ext &&
           r->offset >= V3D_ARCHIVE_HEADER_BYTES && (r->offset % V3D_ARCHIVE_ALIGNMENT) == 0 &&
           r->stored_size > 0 && r->uncompressed_size > 0 && r->uncompressed_size <= limit &&
           r->offset <= end && r->stored_size <= end - r->offset &&
           ((r->codec == V3D_CODEC_STORED && r->stored_size == r->uncompressed_size && r->stored_size <= limit) ||
            (r->codec == V3D_CODEC_ZLIB && r->stored_size < r->uncompressed_size && r->stored_size <= limit) ||
            (r->codec == V3D_CODEC_ENCRYPTED_STORED && r->stored_size == r->uncompressed_size + V3D_CRYPTO_TAG_BYTES && r->stored_size <= limit + V3D_CRYPTO_TAG_BYTES));
}

static bool v3d_valid_manifest_range(const v3d_range* r) {
    if (!r) return false;
    return v3d_valid_name_str(&r->name) && r->codec <= V3D_CODEC_ENCRYPTED_STORED &&
           r->stored_size > 0 && r->uncompressed_size > 0 &&
           r->uncompressed_size <= V3D_MAX_MEMBER_BYTES &&
           ((r->codec == V3D_CODEC_STORED && r->stored_size == r->uncompressed_size) ||
            (r->codec == V3D_CODEC_ZLIB && r->stored_size <= V3D_MAX_MEMBER_BYTES) ||
            (r->codec == V3D_CODEC_ENCRYPTED_STORED && r->stored_size == r->uncompressed_size + V3D_CRYPTO_TAG_BYTES)) &&
           r->offset <= UINT64_MAX - r->stored_size;
}

/* ============================================================================
 * 4. Internal Binary Writer & Reader (Endian-Safe, Bulk POD & TLV)
 * ============================================================================ */

typedef struct v3d_writer {
    v3d_bytes* buf;
    uint64_t limit;
    bool ok;
} v3d_writer;

static void w_init(v3d_writer* w, v3d_bytes* out, uint64_t limit, size_t reserve_hint) {
    w->buf = out;
    w->limit = limit;
    w->ok = (out != NULL);
    if (!out) return;
    out->data = NULL;
    out->size = 0;
    out->capacity = 0;
    if (reserve_hint > 0 && reserve_hint <= limit) {
        uint8_t* p = (uint8_t*)malloc(reserve_hint);
        if (p) {
            out->data = p;
            out->capacity = reserve_hint;
        }
    }
}

static bool w_need(v3d_writer* w, size_t n) {
    if (!w->ok || (uint64_t)n > w->limit || (uint64_t)w->buf->size > w->limit - (uint64_t)n) {
        w->ok = false;
        return false;
    }
    const size_t required = w->buf->size + n;
    if (required > w->buf->capacity) {
        size_t new_cap = w->buf->capacity ? w->buf->capacity : 256u;
        while (new_cap < required) {
            if (new_cap > (size_t)w->limit / 2u) { new_cap = required; break; }
            new_cap *= 2u;
        }
        uint8_t* np = (uint8_t*)realloc(w->buf->data, new_cap);
        if (!np) {
            w->ok = false;
            return false;
        }
        w->buf->data = np;
        w->buf->capacity = new_cap;
    }
    return true;
}

static void w_u8(v3d_writer* w, uint8_t v) {
    if (w_need(w, 1u)) w->buf->data[w->buf->size++] = v;
}

static void w_u16(v3d_writer* w, uint16_t v) {
    if (!w_need(w, 2u)) return;
    uint8_t* p = w->buf->data + w->buf->size;
    if (v3d_host_is_little_endian()) { memcpy(p, &v, 2u); }
    else { p[0] = (uint8_t)(v & 0xffu); p[1] = (uint8_t)((v >> 8) & 0xffu); }
    w->buf->size += 2u;
}

static void w_u32(v3d_writer* w, uint32_t v) {
    if (!w_need(w, 4u)) return;
    uint8_t* p = w->buf->data + w->buf->size;
    if (v3d_host_is_little_endian()) { memcpy(p, &v, 4u); }
    else {
        for (size_t i = 0; i < 4u; ++i) p[i] = (uint8_t)((v >> (i * 8u)) & 0xffu);
    }
    w->buf->size += 4u;
}

static void w_i32(v3d_writer* w, int32_t v) {
    uint32_t u = 0;
    memcpy(&u, &v, 4u);
    w_u32(w, u);
}

static void w_u64(v3d_writer* w, uint64_t v) {
    if (!w_need(w, 8u)) return;
    uint8_t* p = w->buf->data + w->buf->size;
    if (v3d_host_is_little_endian()) { memcpy(p, &v, 8u); }
    else {
        for (size_t i = 0; i < 8u; ++i) p[i] = (uint8_t)((v >> (i * 8u)) & 0xffu);
    }
    w->buf->size += 8u;
}

static void w_f32(v3d_writer* w, float v) {
    uint32_t u = 0;
    memcpy(&u, &v, 4u);
    w_u32(w, u);
}

static void w_f64(v3d_writer* w, double v) {
    uint64_t u = 0;
    memcpy(&u, &v, 8u);
    w_u64(w, u);
}

static void w_count(v3d_writer* w, size_t n) {
    if (n > UINT32_MAX) { w->ok = false; return; }
    w_u32(w, (uint32_t)n);
}

static void w_raw(v3d_writer* w, const uint8_t* p, size_t n) {
    if (n == 0) return;
    if (!p || !w_need(w, n)) { w->ok = false; return; }
    memcpy(w->buf->data + w->buf->size, p, n);
    w->buf->size += n;
}

static void w_zeros(v3d_writer* w, size_t n) {
    if (n == 0 || !w_need(w, n)) return;
    memset(w->buf->data + w->buf->size, 0, n);
    w->buf->size += n;
}

static void w_str_raw(v3d_writer* w, const char* s, size_t len, uint32_t limit) {
    if (len > limit || !v3d_utf8_valid(s, len)) { w->ok = false; return; }
    w_count(w, len);
    w_raw(w, (const uint8_t*)s, len);
}

static void w_str(v3d_writer* w, const v3d_str* s, uint32_t limit) {
    w_str_raw(w, s ? s->data : NULL, s ? s->size : 0u, limit);
}

static void w_vec2(v3d_writer* w, v3d_vec2 v) { w_f32(w, v.x); w_f32(w, v.y); }
static void w_vec3(v3d_writer* w, v3d_vec3 v) { w_f32(w, v.x); w_f32(w, v.y); w_f32(w, v.z); }
static void w_vec4(v3d_writer* w, v3d_vec4 v) { w_f32(w, v.x); w_f32(w, v.y); w_f32(w, v.z); w_f32(w, v.w); }
static void w_dvec3(v3d_writer* w, v3d_dvec3 v) { w_f64(w, v.x); w_f64(w, v.y); w_f64(w, v.z); }
static void w_transform(v3d_writer* w, v3d_transform v) {
    w_f64(w, v.rotation.x); w_f64(w, v.rotation.y); w_f64(w, v.rotation.z); w_f64(w, v.rotation.w);
    w_dvec3(w, v.translation);
    w_dvec3(w, v.scale);
}

static void w_guid(v3d_writer* w, v3d_guid g) {
    for (int i = 0; i < 4; ++i) w_u32(w, g.v[i]);
}

static void w_member_header(v3d_writer* w, uint32_t magic, uint32_t version, uint32_t flags) {
    w_u32(w, magic);
    w_u32(w, version);
    w_u32(w, flags);
}

static void w_extension(v3d_writer* w, uint32_t tag, const uint8_t* payload, size_t len) {
    w_u32(w, tag);
    w_count(w, len);
    w_raw(w, payload, len);
}

static void w_range(v3d_writer* w, const v3d_range* r) {
    w_str(w, &r->name, V3D_MAX_NAME_BYTES);
    w_u64(w, r->offset);
    w_u64(w, r->stored_size);
    w_u64(w, r->uncompressed_size);
    w_u32(w, r->crc);
    w_u8(w, r->codec);
    w_zeros(w, 3u);
}

static bool w_finish(v3d_writer* w, char* err_buf, size_t err_cap) {
    if (!w->ok) {
        v3d_free_bytes(w->buf);
        return v3d_fail(err_buf, err_cap, "V3D field or member size exceeded, or invalid UTF-8");
    }
    v3d_set_err(err_buf, err_cap, "");
    return true;
}

static void w_vec2_array(v3d_writer* w, const v3d_vec2* v, size_t n) {
    w_count(w, n);
    if (n == 0 || !w->ok) return;
    if (v3d_host_is_little_endian()) w_raw(w, (const uint8_t*)v, n * sizeof(v3d_vec2));
    else for (size_t i = 0; i < n; ++i) w_vec2(w, v[i]);
}

static void w_vec3_array(v3d_writer* w, const v3d_vec3* v, size_t n) {
    w_count(w, n);
    if (n == 0 || !w->ok) return;
    if (v3d_host_is_little_endian()) w_raw(w, (const uint8_t*)v, n * sizeof(v3d_vec3));
    else for (size_t i = 0; i < n; ++i) w_vec3(w, v[i]);
}

static void w_vec4_array(v3d_writer* w, const v3d_vec4* v, size_t n) {
    w_count(w, n);
    if (n == 0 || !w->ok) return;
    if (v3d_host_is_little_endian()) w_raw(w, (const uint8_t*)v, n * sizeof(v3d_vec4));
    else for (size_t i = 0; i < n; ++i) w_vec4(w, v[i]);
}

static void w_u32_array(v3d_writer* w, const uint32_t* v, size_t n) {
    w_count(w, n);
    if (n == 0 || !w->ok) return;
    if (v3d_host_is_little_endian()) w_raw(w, (const uint8_t*)v, n * sizeof(uint32_t));
    else for (size_t i = 0; i < n; ++i) w_u32(w, v[i]);
}

static void w_f32_array(v3d_writer* w, const float* v, size_t n) {
    w_count(w, n);
    if (n == 0 || !w->ok) return;
    if (v3d_host_is_little_endian()) w_raw(w, (const uint8_t*)v, n * sizeof(float));
    else for (size_t i = 0; i < n; ++i) w_f32(w, v[i]);
}

static void w_joint4_array(v3d_writer* w, const v3d_joint4* v, size_t n) {
    w_count(w, n);
    if (n == 0 || !w->ok) return;
    if (v3d_host_is_little_endian()) w_raw(w, (const uint8_t*)v, n * sizeof(v3d_joint4));
    else for (size_t i = 0; i < n; ++i) { w_u16(w, v[i].x); w_u16(w, v[i].y); w_u16(w, v[i].z); w_u16(w, v[i].w); }
}

typedef struct v3d_reader {
    const uint8_t* data;
    size_t size;
    size_t offset;
    bool ok;
} v3d_reader;

typedef struct v3d_member_header {
    uint32_t magic;
    uint32_t version;
    uint32_t flags;
} v3d_member_header;

static void r_init(v3d_reader* r, const uint8_t* data, size_t size) {
    r->data = data;
    r->size = size;
    r->offset = 0;
    r->ok = (data != NULL || size == 0);
}

static bool r_end(const v3d_reader* r) { return r->ok && r->offset == r->size; }
static size_t r_remaining(const v3d_reader* r) { return r->ok ? (r->size - r->offset) : 0u; }

static bool r_need(v3d_reader* r, size_t n) {
    if (!r->ok || n > r->size - r->offset) { r->ok = false; return false; }
    return true;
}

static uint8_t r_u8(v3d_reader* r) {
    if (!r_need(r, 1u)) return 0;
    return r->data[r->offset++];
}

static uint16_t r_u16(v3d_reader* r) {
    if (!r_need(r, 2u)) return 0;
    uint16_t v = 0;
    if (v3d_host_is_little_endian()) memcpy(&v, r->data + r->offset, 2u);
    else v = (uint16_t)r->data[r->offset] | ((uint16_t)r->data[r->offset + 1u] << 8);
    r->offset += 2u;
    return v;
}

static uint32_t r_u32(v3d_reader* r) {
    if (!r_need(r, 4u)) return 0;
    uint32_t v = 0;
    if (v3d_host_is_little_endian()) memcpy(&v, r->data + r->offset, 4u);
    else {
        for (size_t i = 0; i < 4u; ++i) v |= (uint32_t)r->data[r->offset + i] << (i * 8u);
    }
    r->offset += 4u;
    return v;
}

static int32_t r_i32(v3d_reader* r) {
    const uint32_t u = r_u32(r);
    int32_t out = 0;
    memcpy(&out, &u, 4u);
    return out;
}

static uint64_t r_u64(v3d_reader* r) {
    if (!r_need(r, 8u)) return 0;
    uint64_t v = 0;
    if (v3d_host_is_little_endian()) memcpy(&v, r->data + r->offset, 8u);
    else {
        for (size_t i = 0; i < 8u; ++i) v |= (uint64_t)r->data[r->offset + i] << (i * 8u);
    }
    r->offset += 8u;
    return v;
}

static float r_f32(v3d_reader* r) {
    const uint32_t u = r_u32(r);
    float v = 0.0f;
    memcpy(&v, &u, 4u);
    return v;
}

static double r_f64(v3d_reader* r) {
    const uint64_t u = r_u64(r);
    double v = 0.0;
    memcpy(&v, &u, 8u);
    return v;
}

static bool r_bool(v3d_reader* r) {
    const uint8_t b = r_u8(r);
    if (b > 1u) r->ok = false;
    return b != 0u;
}

static uint32_t r_count(v3d_reader* r, uint32_t limit, size_t min_bytes) {
    const uint32_t n = r_u32(r);
    if (!r->ok || n > limit || (min_bytes && n > r_remaining(r) / min_bytes)) {
        r->ok = false;
        return 0;
    }
    return n;
}

static bool r_raw(v3d_reader* r, uint8_t* p, size_t n) {
    if (n == 0) return r->ok;
    if (!p || !r_need(r, n)) { r->ok = false; return false; }
    memcpy(p, r->data + r->offset, n);
    r->offset += n;
    return true;
}

static bool r_expect_zeros(v3d_reader* r, size_t n) {
    if (!r_need(r, n)) return false;
    for (size_t i = 0; i < n; ++i) {
        if (r->data[r->offset + i] != 0) { r->ok = false; return false; }
    }
    r->offset += n;
    return true;
}

static bool r_skip(v3d_reader* r, size_t n) {
    if (!r_need(r, n)) return false;
    r->offset += n;
    return true;
}

static v3d_str r_str(v3d_reader* r, uint32_t limit) {
    v3d_str out = {NULL, 0};
    const uint32_t n = r_count(r, limit, 1u);
    if (!r->ok || n == 0) return out;
    const char* src = (const char*)(r->data + r->offset);
    r->offset += n;
    if (!v3d_utf8_valid(src, n) || !v3d_str_dup(&out, src, n)) {
        r->ok = false;
        v3d_free_str(&out);
    }
    return out;
}

static v3d_vec2 r_vec2(v3d_reader* r) { v3d_vec2 v; v.x = r_f32(r); v.y = r_f32(r); return v; }
static v3d_vec3 r_vec3(v3d_reader* r) { v3d_vec3 v; v.x = r_f32(r); v.y = r_f32(r); v.z = r_f32(r); return v; }
static v3d_vec4 r_vec4(v3d_reader* r) { v3d_vec4 v; v.x = r_f32(r); v.y = r_f32(r); v.z = r_f32(r); v.w = r_f32(r); return v; }
static v3d_dvec3 r_dvec3(v3d_reader* r) { v3d_dvec3 v; v.x = r_f64(r); v.y = r_f64(r); v.z = r_f64(r); return v; }
static v3d_transform r_transform(v3d_reader* r) {
    v3d_transform t;
    t.rotation.x = r_f64(r); t.rotation.y = r_f64(r); t.rotation.z = r_f64(r); t.rotation.w = r_f64(r);
    t.translation = r_dvec3(r);
    t.scale = r_dvec3(r);
    return t;
}

static v3d_guid r_guid(v3d_reader* r) {
    v3d_guid g;
    for (int i = 0; i < 4; ++i) g.v[i] = r_u32(r);
    return g;
}

static bool r_member_header(v3d_reader* r, uint32_t expected_magic, uint32_t expected_version,
                            uint32_t allowed_flags, v3d_member_header* out) {
    out->magic = r_u32(r);
    out->version = r_u32(r);
    out->flags = r_u32(r);
    const uint32_t valid_mask = allowed_flags | V3D_MEMBER_FLAG_HAS_EXTENSIONS;
    if (!r->ok || out->magic != expected_magic || out->version != expected_version ||
        (out->flags & ~valid_mask) != 0u) {
        r->ok = false;
        return false;
    }
    return true;
}

typedef bool (*v3d_ext_cb)(void* ctx, uint32_t tag, v3d_reader* payload);

static bool r_extensions(v3d_reader* r, const v3d_member_header* hdr, v3d_ext_cb cb, void* ctx) {
    if ((hdr->flags & V3D_MEMBER_FLAG_HAS_EXTENSIONS) == 0u) {
        return r_end(r);
    }
    if (!r_remaining(r)) return false;
    size_t count = 0;
    while (r->ok && r_remaining(r) > 0) {
        const uint32_t tag = r_u32(r);
        const uint32_t len = r_count(r, (uint32_t)V3D_MAX_MEMBER_BYTES, 1u);
        if (!r->ok || tag == V3D_EXT_FLAG_END_TAG || ++count > V3D_LIMIT_MAX_EXTENSIONS) return false;
        if (cb) {
            if (!r_need(r, len)) return false;
            v3d_reader sub;
            r_init(&sub, len ? (r->data + r->offset) : NULL, len);
            r->offset += len;
            if (!cb(ctx, tag, &sub)) {
                r->ok = false;
                return false;
            }
        } else {
            if ((tag & V3D_EXT_FLAG_CRITICAL_BIT) != 0u) {
                r->ok = false;
                return false;
            }
            if (!r_skip(r, len)) return false;
        }
    }
    return r_end(r);
}

static v3d_range r_range(v3d_reader* r) {
    v3d_range v;
    memset(&v, 0, sizeof(v));
    v.name = r_str(r, V3D_MAX_NAME_BYTES);
    v.offset = r_u64(r);
    v.stored_size = r_u64(r);
    v.uncompressed_size = r_u64(r);
    v.crc = r_u32(r);
    v.codec = r_u8(r);
    r_expect_zeros(r, 3u);
    return v;
}

static bool r_vec2_array(v3d_reader* r, v3d_vec2** out, size_t* out_n, uint32_t limit, bool skip_data) {
    *out = NULL; *out_n = 0;
    const uint32_t n = r_count(r, limit, sizeof(v3d_vec2));
    if (!r->ok) return false;
    if (skip_data) return r_skip(r, (size_t)n * sizeof(v3d_vec2));
    if (n == 0) return true;
    v3d_vec2* arr = (v3d_vec2*)malloc((size_t)n * sizeof(v3d_vec2));
    if (!arr) { r->ok = false; return false; }
    if (v3d_host_is_little_endian()) {
        if (!r_raw(r, (uint8_t*)arr, (size_t)n * sizeof(v3d_vec2))) { free(arr); return false; }
    } else {
        for (uint32_t i = 0; i < n && r->ok; ++i) arr[i] = r_vec2(r);
        if (!r->ok) { free(arr); return false; }
    }
    *out = arr; *out_n = n;
    return true;
}

static bool r_vec3_array(v3d_reader* r, v3d_vec3** out, size_t* out_n, uint32_t limit, bool skip_data) {
    *out = NULL; *out_n = 0;
    const uint32_t n = r_count(r, limit, sizeof(v3d_vec3));
    if (!r->ok) return false;
    if (skip_data) return r_skip(r, (size_t)n * sizeof(v3d_vec3));
    if (n == 0) return true;
    v3d_vec3* arr = (v3d_vec3*)malloc((size_t)n * sizeof(v3d_vec3));
    if (!arr) { r->ok = false; return false; }
    if (v3d_host_is_little_endian()) {
        if (!r_raw(r, (uint8_t*)arr, (size_t)n * sizeof(v3d_vec3))) { free(arr); return false; }
    } else {
        for (uint32_t i = 0; i < n && r->ok; ++i) arr[i] = r_vec3(r);
        if (!r->ok) { free(arr); return false; }
    }
    *out = arr; *out_n = n;
    return true;
}

static bool r_vec4_array(v3d_reader* r, v3d_vec4** out, size_t* out_n, uint32_t limit, bool skip_data) {
    *out = NULL; *out_n = 0;
    const uint32_t n = r_count(r, limit, sizeof(v3d_vec4));
    if (!r->ok) return false;
    if (skip_data) return r_skip(r, (size_t)n * sizeof(v3d_vec4));
    if (n == 0) return true;
    v3d_vec4* arr = (v3d_vec4*)malloc((size_t)n * sizeof(v3d_vec4));
    if (!arr) { r->ok = false; return false; }
    if (v3d_host_is_little_endian()) {
        if (!r_raw(r, (uint8_t*)arr, (size_t)n * sizeof(v3d_vec4))) { free(arr); return false; }
    } else {
        for (uint32_t i = 0; i < n && r->ok; ++i) arr[i] = r_vec4(r);
        if (!r->ok) { free(arr); return false; }
    }
    *out = arr; *out_n = n;
    return true;
}

static bool r_u32_array(v3d_reader* r, uint32_t** out, size_t* out_n, uint32_t limit, bool skip_data) {
    *out = NULL; *out_n = 0;
    const uint32_t n = r_count(r, limit, sizeof(uint32_t));
    if (!r->ok) return false;
    if (skip_data) return r_skip(r, (size_t)n * sizeof(uint32_t));
    if (n == 0) return true;
    uint32_t* arr = (uint32_t*)malloc((size_t)n * sizeof(uint32_t));
    if (!arr) { r->ok = false; return false; }
    if (v3d_host_is_little_endian()) {
        if (!r_raw(r, (uint8_t*)arr, (size_t)n * sizeof(uint32_t))) { free(arr); return false; }
    } else {
        for (uint32_t i = 0; i < n && r->ok; ++i) arr[i] = r_u32(r);
        if (!r->ok) { free(arr); return false; }
    }
    *out = arr; *out_n = n;
    return true;
}

static bool r_f32_array(v3d_reader* r, float** out, size_t* out_n, uint32_t limit, bool skip_data) {
    *out = NULL; *out_n = 0;
    const uint32_t n = r_count(r, limit, sizeof(float));
    if (!r->ok) return false;
    if (skip_data) return r_skip(r, (size_t)n * sizeof(float));
    if (n == 0) return true;
    float* arr = (float*)malloc((size_t)n * sizeof(float));
    if (!arr) { r->ok = false; return false; }
    if (v3d_host_is_little_endian()) {
        if (!r_raw(r, (uint8_t*)arr, (size_t)n * sizeof(float))) { free(arr); return false; }
    } else {
        for (uint32_t i = 0; i < n && r->ok; ++i) arr[i] = r_f32(r);
        if (!r->ok) { free(arr); return false; }
    }
    *out = arr; *out_n = n;
    return true;
}

static bool r_joint4_array(v3d_reader* r, v3d_joint4** out, size_t* out_n, uint32_t limit, bool skip_data) {
    *out = NULL; *out_n = 0;
    const uint32_t n = r_count(r, limit, sizeof(v3d_joint4));
    if (!r->ok) return false;
    if (skip_data) return r_skip(r, (size_t)n * sizeof(v3d_joint4));
    if (n == 0) return true;
    v3d_joint4* arr = (v3d_joint4*)malloc((size_t)n * sizeof(v3d_joint4));
    if (!arr) { r->ok = false; return false; }
    if (v3d_host_is_little_endian()) {
        if (!r_raw(r, (uint8_t*)arr, (size_t)n * sizeof(v3d_joint4))) { free(arr); return false; }
    } else {
        for (uint32_t i = 0; i < n && r->ok; ++i) {
            arr[i].x = r_u16(r); arr[i].y = r_u16(r); arr[i].z = r_u16(r); arr[i].w = r_u16(r);
        }
        if (!r->ok) { free(arr); return false; }
    }
    *out = arr; *out_n = n;
    return true;
}

/* ============================================================================
 * 5. Member Validation & Codecs (Mesh, Skin, Material, Texture, Animation, Manifest)
 * ============================================================================ */

bool v3d_validate_mesh(const v3d_mesh* m, char* err_buf, size_t err_cap) {
    if (!m || m->mesh_index < 0 || m->name.size > V3D_MAX_NAME_BYTES ||
        (m->name.size > 0 && !m->name.data) ||
        m->primitive_count == 0 || m->primitive_count > V3D_LIMIT_MAX_PRIMITIVES || !m->primitives ||
        m->additional_transform_count > V3D_LIMIT_MAX_TRANSFORMS ||
        (m->additional_transform_count > 0 && !m->additional_transforms)) {
        return v3d_fail(err_buf, err_cap, "Invalid mesh id, name or collection count");
    }
    for (size_t i = 0; i < m->additional_transform_count; ++i) {
        if (!v3d_finite_transform(m->additional_transforms[i])) {
            return v3d_fail(err_buf, err_cap, "Invalid mesh transform");
        }
    }
    for (size_t pi = 0; pi < m->primitive_count; ++pi) {
        const v3d_primitive* p = &m->primitives[pi];
        const size_t n = p->position_count;
        if (n == 0 || n > V3D_LIMIT_MAX_VERTICES || !p->positions ||
            p->index_count > V3D_LIMIT_MAX_INDICES ||
            (p->index_count > 0 && !p->indices) ||
            (p->has_indices && p->index_count == 0) ||
            p->uv_set_count > V3D_LIMIT_MAX_UV_SETS ||
            (p->uv_set_count > 0 && !p->uvs) ||
            p->joint_set_count > V3D_LIMIT_MAX_SKIN_SETS ||
            p->weight_set_count != p->joint_set_count ||
            (p->joint_set_count > 0 && (!p->joints || !p->weights)) ||
            p->morph_target_count > V3D_LIMIT_MAX_MORPH_TARGETS ||
            (p->morph_target_count > 0 && !p->morph_targets) ||
            p->bone_map_count > V3D_LIMIT_MAX_BONES ||
            (p->bone_map_count > 0 && !p->bone_map) ||
            p->weight_map_count > V3D_LIMIT_MAX_WEIGHT_MAPS ||
            (p->weight_map_count > 0 && !p->weight_maps) ||
            p->mode < 0 || p->mode > 6 || p->material_id < -1 ||
            (p->has_material && p->material_id < 0)) {
            return v3d_fail(err_buf, err_cap, "Invalid primitive counts, mode or material reference");
        }
        for (size_t i = 0; i < n; ++i) {
            if (!v3d_finite_vec3(p->positions[i])) return v3d_fail(err_buf, err_cap, "Non-finite vertex data");
        }
        if (p->normal_count != 0 && (p->normal_count != n || !p->normals)) return v3d_fail(err_buf, err_cap, "Mismatched vertex stream lengths");
        for (size_t i = 0; i < p->normal_count; ++i) {
            if (!v3d_finite_vec3(p->normals[i])) return v3d_fail(err_buf, err_cap, "Non-finite vertex data");
        }
        if (p->tangent_count != 0 && (p->tangent_count != n || !p->tangents)) return v3d_fail(err_buf, err_cap, "Mismatched vertex stream lengths");
        for (size_t i = 0; i < p->tangent_count; ++i) {
            if (!v3d_finite_vec4(p->tangents[i])) return v3d_fail(err_buf, err_cap, "Non-finite vertex data");
        }
        if (p->color_count != 0 && (p->color_count != n || !p->colors)) return v3d_fail(err_buf, err_cap, "Mismatched vertex stream lengths");
        for (size_t i = 0; i < p->color_count; ++i) {
            if (!v3d_finite_vec4(p->colors[i])) return v3d_fail(err_buf, err_cap, "Non-finite vertex data");
        }
        for (size_t i = 0; i < p->index_count; ++i) {
            if (p->indices[i] >= n) return v3d_fail(err_buf, err_cap, "Vertex index is outside the position stream");
        }
        for (size_t u = 0; u < p->uv_set_count; ++u) {
            if (p->uvs[u].count != n || !p->uvs[u].data) return v3d_fail(err_buf, err_cap, "Invalid UV stream");
            for (size_t i = 0; i < n; ++i) {
                if (!v3d_finite_vec2(p->uvs[u].data[i])) return v3d_fail(err_buf, err_cap, "Invalid UV stream");
            }
        }
        for (size_t s = 0; s < p->joint_set_count; ++s) {
            if (p->joints[s].count != n || !p->joints[s].data ||
                p->weights[s].count != n || !p->weights[s].data) {
                return v3d_fail(err_buf, err_cap, "Invalid skin vertex stream");
            }
            for (size_t i = 0; i < n; ++i) {
                if (!v3d_finite_vec4(p->weights[s].data[i])) return v3d_fail(err_buf, err_cap, "Invalid skin vertex stream");
            }
        }
        for (size_t mt = 0; mt < p->morph_target_count; ++mt) {
            const v3d_morph_target* t = &p->morph_targets[mt];
            if ((t->position_count != 0 && (t->position_count != n || !t->positions)) ||
                (t->normal_count != 0 && (t->normal_count != n || !t->normals))) {
                return v3d_fail(err_buf, err_cap, "Invalid morph vertex stream");
            }
            for (size_t i = 0; i < t->position_count; ++i) {
                if (!v3d_finite_vec3(t->positions[i])) return v3d_fail(err_buf, err_cap, "Invalid morph vertex stream");
            }
            for (size_t i = 0; i < t->normal_count; ++i) {
                if (!v3d_finite_vec3(t->normals[i])) return v3d_fail(err_buf, err_cap, "Invalid morph vertex stream");
            }
        }
        if (!v3d_unique_keys(p->bone_map, p->bone_map_count, sizeof(*p->bone_map)))
            return v3d_fail(err_buf, err_cap, "Invalid or duplicate bone key");
        for (size_t b = 0; b < p->bone_map_count; ++b) {
            if (p->bone_map[b].key < 0 || !v3d_valid_name_str(&p->bone_map[b].value)) {
                return v3d_fail(err_buf, err_cap, "Invalid primitive bone map");
            }
        }
        for (size_t wm = 0; wm < p->weight_map_count; ++wm) {
            if (!v3d_valid_name_str(&p->weight_maps[wm].key) || p->weight_maps[wm].value_count != n ||
                !p->weight_maps[wm].values) {
                return v3d_fail(err_buf, err_cap, "Invalid weight map");
            }
            for (size_t i = 0; i < n; ++i) {
                if (!isfinite(p->weight_maps[wm].values[i])) return v3d_fail(err_buf, err_cap, "Non-finite weight map");
            }
        }
        if (!V3D_UNIQUE_NAMES(p->weight_maps, p->weight_map_count))
            return v3d_fail(err_buf, err_cap, "Invalid or duplicate weight key");
    }
    v3d_set_err(err_buf, err_cap, "");
    return true;
}

bool v3d_encode_mesh(const v3d_mesh* m, v3d_bytes* out, char* err_buf, size_t err_cap) {
    if (!out) return v3d_fail(err_buf, err_cap, "Null output buffer");
    memset(out, 0, sizeof(*out));
    if (!v3d_validate_mesh(m, err_buf, err_cap)) return false;

    size_t est = 64u + m->name.size + m->additional_transform_count * 80u;
    for (size_t pi = 0; pi < m->primitive_count; ++pi) {
        const v3d_primitive* p = &m->primitives[pi];
        est += 64u + p->position_count * 12u + p->normal_count * 12u + p->tangent_count * 16u
             + p->index_count * 4u + p->color_count * 16u;
        for (size_t u = 0; u < p->uv_set_count; ++u) est += p->uvs[u].count * 8u;
        for (size_t j = 0; j < p->joint_set_count; ++j) est += p->joints[j].count * 8u;
        for (size_t wt = 0; wt < p->weight_set_count; ++wt) est += p->weights[wt].count * 16u;
    }

    v3d_writer w;
    w_init(&w, out, V3D_MAX_MEMBER_BYTES, est);
    w_member_header(&w, V3D_MAGIC_MESH, V3D_MEMBER_VERSION_MESH, V3D_MEMBER_FLAG_NONE);
    w_i32(&w, m->mesh_index);
    w_str(&w, &m->name, V3D_MAX_NAME_BYTES);
    w_u8(&w, m->has_normals ? 1u : 0u);
    w_u8(&w, m->has_tangents ? 1u : 0u);
    w_u8(&w, m->has_uv ? 1u : 0u);
    w_u8(&w, m->has_vertex_colors ? 1u : 0u);
    w_count(&w, m->additional_transform_count);
    for (size_t i = 0; i < m->additional_transform_count; ++i) w_transform(&w, m->additional_transforms[i]);
    w_count(&w, m->primitive_count);
    for (size_t pi = 0; pi < m->primitive_count; ++pi) {
        const v3d_primitive* p = &m->primitives[pi];
        w_vec3_array(&w, p->positions, p->position_count);
        w_vec3_array(&w, p->normals, p->normal_count);
        w_vec4_array(&w, p->tangents, p->tangent_count);
        w_count(&w, p->uv_set_count);
        for (size_t u = 0; u < p->uv_set_count; ++u) w_vec2_array(&w, p->uvs[u].data, p->uvs[u].count);
        w_u32_array(&w, p->indices, p->index_count);
        w_count(&w, p->joint_set_count);
        for (size_t j = 0; j < p->joint_set_count; ++j) w_joint4_array(&w, p->joints[j].data, p->joints[j].count);
        w_count(&w, p->weight_set_count);
        for (size_t wt = 0; wt < p->weight_set_count; ++wt) w_vec4_array(&w, p->weights[wt].data, p->weights[wt].count);
        w_vec4_array(&w, p->colors, p->color_count);
        w_count(&w, p->morph_target_count);
        for (size_t mt = 0; mt < p->morph_target_count; ++mt) {
            w_str(&w, &p->morph_targets[mt].name, V3D_MAX_NAME_BYTES);
            w_vec3_array(&w, p->morph_targets[mt].positions, p->morph_targets[mt].position_count);
            w_vec3_array(&w, p->morph_targets[mt].normals, p->morph_targets[mt].normal_count);
        }
        w_count(&w, p->bone_map_count);
        for (size_t b = 0; b < p->bone_map_count; ++b) {
            w_i32(&w, p->bone_map[b].key);
            w_str(&w, &p->bone_map[b].value, V3D_MAX_NAME_BYTES);
        }
        w_count(&w, p->weight_map_count);
        for (size_t wm = 0; wm < p->weight_map_count; ++wm) {
            w_str(&w, &p->weight_maps[wm].key, V3D_MAX_NAME_BYTES);
            w_f32_array(&w, p->weight_maps[wm].values, p->weight_maps[wm].value_count);
        }
        w_str(&w, &p->material_name, V3D_MAX_NAME_BYTES);
        w_i32(&w, p->material_id);
        w_i32(&w, p->mode);
        w_u8(&w, p->has_material ? 1u : 0u);
        w_u8(&w, p->high_precision_uvs ? 1u : 0u);
        w_u8(&w, p->high_precision_weights ? 1u : 0u);
        w_u8(&w, p->disable_shadows ? 1u : 0u);
        w_u8(&w, p->has_indices ? 1u : 0u);
        w_zeros(&w, 3u);
    }
    return w_finish(&w, err_buf, err_cap);
}

bool v3d_decode_mesh(const uint8_t* data, size_t size, v3d_mesh* out,
                     bool dependencies_only, char* err_buf, size_t err_cap) {
    if (!out) return v3d_fail(err_buf, err_cap, "Null output mesh");
    memset(out, 0, sizeof(*out));
    if (size > V3D_MAX_MEMBER_BYTES) return v3d_fail(err_buf, err_cap, "Mesh exceeds member limit");
    v3d_reader r;
    r_init(&r, data, size);
    v3d_member_header hdr;
    if (!r_member_header(&r, V3D_MAGIC_MESH, V3D_MEMBER_VERSION_MESH, V3D_MEMBER_FLAG_NONE, &hdr)) {
        return v3d_fail(err_buf, err_cap, "Unsupported mesh magic/version");
    }
    v3d_mesh m;
    memset(&m, 0, sizeof(m));
    m.mesh_index = r_i32(&r);
    m.name = r_str(&r, V3D_MAX_NAME_BYTES);
    m.has_normals = r_bool(&r);
    m.has_tangents = r_bool(&r);
    m.has_uv = r_bool(&r);
    m.has_vertex_colors = r_bool(&r);

    const uint32_t nt = r_count(&r, V3D_LIMIT_MAX_TRANSFORMS, 80u);
    if (r.ok && nt > 0) {
        if (dependencies_only) {
            r_skip(&r, (size_t)nt * 80u);
        } else {
            m.additional_transforms = (v3d_transform*)malloc((size_t)nt * sizeof(v3d_transform));
            if (!m.additional_transforms) { r.ok = false; }
            else {
                m.additional_transform_count = nt;
                for (uint32_t i = 0; i < nt && r.ok; ++i) m.additional_transforms[i] = r_transform(&r);
            }
        }
    }

    const uint32_t np = r_count(&r, V3D_LIMIT_MAX_PRIMITIVES, 64u);
    if (r.ok && np > 0) {
        m.primitives = (v3d_primitive*)calloc(np, sizeof(v3d_primitive));
        if (!m.primitives) { r.ok = false; }
        else m.primitive_count = np;
    }

    for (uint32_t i = 0; i < np && r.ok; ++i) {
        v3d_primitive* p = &m.primitives[i];
        r_vec3_array(&r, &p->positions, &p->position_count, V3D_LIMIT_MAX_VERTICES, dependencies_only);
        r_vec3_array(&r, &p->normals, &p->normal_count, V3D_LIMIT_MAX_VERTICES, dependencies_only);
        r_vec4_array(&r, &p->tangents, &p->tangent_count, V3D_LIMIT_MAX_VERTICES, dependencies_only);

        const uint32_t nuv = r_count(&r, V3D_LIMIT_MAX_UV_SETS, 4u);
        if (r.ok && nuv > 0) {
            p->uvs = (v3d_uv_set*)calloc(nuv, sizeof(v3d_uv_set));
            if (!p->uvs) r.ok = false;
            else p->uv_set_count = nuv;
            for (uint32_t u = 0; u < nuv && r.ok; ++u) {
                r_vec2_array(&r, &p->uvs[u].data, &p->uvs[u].count, V3D_LIMIT_MAX_VERTICES, dependencies_only);
            }
        }
        r_u32_array(&r, &p->indices, &p->index_count, V3D_LIMIT_MAX_INDICES, dependencies_only);

        const uint32_t nj = r_count(&r, V3D_LIMIT_MAX_SKIN_SETS, 4u);
        if (r.ok && nj > 0) {
            p->joints = (v3d_joint_set*)calloc(nj, sizeof(v3d_joint_set));
            if (!p->joints) r.ok = false;
            else p->joint_set_count = nj;
            for (uint32_t j = 0; j < nj && r.ok; ++j) {
                r_joint4_array(&r, &p->joints[j].data, &p->joints[j].count, V3D_LIMIT_MAX_VERTICES, dependencies_only);
            }
        }
        const uint32_t nw = r_count(&r, V3D_LIMIT_MAX_SKIN_SETS, 4u);
        if (r.ok && nw > 0) {
            p->weights = (v3d_weight_set*)calloc(nw, sizeof(v3d_weight_set));
            if (!p->weights) r.ok = false;
            else p->weight_set_count = nw;
            for (uint32_t wt = 0; wt < nw && r.ok; ++wt) {
                r_vec4_array(&r, &p->weights[wt].data, &p->weights[wt].count, V3D_LIMIT_MAX_VERTICES, dependencies_only);
            }
        }
        r_vec4_array(&r, &p->colors, &p->color_count, V3D_LIMIT_MAX_VERTICES, dependencies_only);

        const uint32_t nmt = r_count(&r, V3D_LIMIT_MAX_MORPH_TARGETS, 12u);
        if (r.ok && nmt > 0) {
            p->morph_targets = (v3d_morph_target*)calloc(nmt, sizeof(v3d_morph_target));
            if (!p->morph_targets) r.ok = false;
            else p->morph_target_count = nmt;
            for (uint32_t j = 0; j < nmt && r.ok; ++j) {
                p->morph_targets[j].name = r_str(&r, V3D_MAX_NAME_BYTES);
                r_vec3_array(&r, &p->morph_targets[j].positions, &p->morph_targets[j].position_count,
                             V3D_LIMIT_MAX_VERTICES, dependencies_only);
                r_vec3_array(&r, &p->morph_targets[j].normals, &p->morph_targets[j].normal_count,
                             V3D_LIMIT_MAX_VERTICES, dependencies_only);
            }
        }

        const uint32_t nb = r_count(&r, V3D_LIMIT_MAX_BONES, 8u);
        if (r.ok && nb > 0) {
            p->bone_map = (v3d_i32_str_entry*)calloc(nb, sizeof(v3d_i32_str_entry));
            if (!p->bone_map) r.ok = false;
            else p->bone_map_count = nb;
            for (uint32_t j = 0; j < nb && r.ok; ++j) {
                p->bone_map[j].key = r_i32(&r);
                p->bone_map[j].value = r_str(&r, V3D_MAX_NAME_BYTES);
                if (p->bone_map[j].key < 0 || !v3d_valid_name_str(&p->bone_map[j].value)) r.ok = false;
            }
        }

        const uint32_t nwm = r_count(&r, V3D_LIMIT_MAX_WEIGHT_MAPS, 8u);
        if (r.ok && nwm > 0) {
            p->weight_maps = (v3d_weight_map_entry*)calloc(nwm, sizeof(v3d_weight_map_entry));
            if (!p->weight_maps) r.ok = false;
            else p->weight_map_count = nwm;
            for (uint32_t j = 0; j < nwm && r.ok; ++j) {
                p->weight_maps[j].key = r_str(&r, V3D_MAX_NAME_BYTES);
                r_f32_array(&r, &p->weight_maps[j].values, &p->weight_maps[j].value_count,
                            V3D_LIMIT_MAX_VERTICES, dependencies_only);
                if (!v3d_valid_name_str(&p->weight_maps[j].key)) r.ok = false;
            }
        }

        p->material_name = r_str(&r, V3D_MAX_NAME_BYTES);
        p->material_id = r_i32(&r);
        p->mode = r_i32(&r);
        p->has_material = r_bool(&r);
        p->high_precision_uvs = r_bool(&r);
        p->high_precision_weights = r_bool(&r);
        p->disable_shadows = r_bool(&r);
        p->has_indices = r_bool(&r);
        r_expect_zeros(&r, 3u);
        if (p->material_id < -1 || (p->has_material && p->material_id < 0) ||
            p->mode < 0 || p->mode > 6 || nj != nw) {
            r.ok = false;
        }
    }

    if (!r_extensions(&r, &hdr, NULL, NULL) || m.mesh_index < 0 || m.primitive_count == 0) {
        v3d_free_mesh(&m);
        return v3d_fail(err_buf, err_cap, "Malformed or truncated mesh member");
    }
    if (!dependencies_only && !v3d_validate_mesh(&m, err_buf, err_cap)) {
        v3d_free_mesh(&m);
        return false;
    }
    *out = m;
    v3d_set_err(err_buf, err_cap, "");
    return true;
}

bool v3d_validate_skin(const v3d_skin* s, char* err_buf, size_t err_cap) {
    if (!s || s->skin_index < 0 || s->bone_count == 0 || !s->bones ||
        s->bone_count > V3D_LIMIT_MAX_BONES || s->joint_bone_map_count > V3D_LIMIT_MAX_BONES ||
        (s->joint_bone_map_count > 0 && !s->joint_bone_map)) {
        return v3d_fail(err_buf, err_cap, "Invalid skin id/count");
    }
    for (size_t i = 0; i < s->bone_count; ++i) {
        const v3d_bone* b = &s->bones[i];
        if (!v3d_valid_name_str(&b->name) || b->parent_index < -1 ||
            (int64_t)b->parent_index >= (int64_t)i || !v3d_finite_transform(b->local_transform)) {
            return v3d_fail(err_buf, err_cap, "Invalid or duplicate bone/hierarchy/transform");
        }
    }
    for (size_t j = 0; j < s->joint_bone_map_count; ++j)
        if (s->joint_bone_map[j].key < 0) return v3d_fail(err_buf, err_cap, "Negative joint key");
    if (!v3d_unique_keys(s->joint_bone_map, s->joint_bone_map_count, sizeof(*s->joint_bone_map)) ||
        !v3d_check_names(s->bones, s->bone_count, sizeof(*s->bones),
                         s->joint_bone_map, s->joint_bone_map_count, sizeof(*s->joint_bone_map),
                         offsetof(v3d_i32_str_entry, value)))
        return v3d_fail(err_buf, err_cap, "Invalid or duplicate bone or joint reference");
    v3d_set_err(err_buf, err_cap, "");
    return true;
}

bool v3d_encode_skin(const v3d_skin* s, v3d_bytes* out, char* err_buf, size_t err_cap) {
    if (!out) return v3d_fail(err_buf, err_cap, "Null output buffer");
    memset(out, 0, sizeof(*out));
    if (!v3d_validate_skin(s, err_buf, err_cap)) return false;
    const size_t est = 32u + s->bone_count * 100u + s->joint_bone_map_count * 24u;
    v3d_writer w;
    w_init(&w, out, V3D_MAX_MEMBER_BYTES, est);
    w_member_header(&w, V3D_MAGIC_SKIN, V3D_MEMBER_VERSION_SKIN, V3D_MEMBER_FLAG_NONE);
    w_i32(&w, s->skin_index);
    w_count(&w, s->bone_count);
    for (size_t i = 0; i < s->bone_count; ++i) {
        w_str(&w, &s->bones[i].name, V3D_MAX_NAME_BYTES);
        w_i32(&w, s->bones[i].parent_index);
        w_transform(&w, s->bones[i].local_transform);
    }
    w_count(&w, s->joint_bone_map_count);
    for (size_t i = 0; i < s->joint_bone_map_count; ++i) {
        w_i32(&w, s->joint_bone_map[i].key);
        w_str(&w, &s->joint_bone_map[i].value, V3D_MAX_NAME_BYTES);
    }
    return w_finish(&w, err_buf, err_cap);
}

bool v3d_decode_skin(const uint8_t* data, size_t size, v3d_skin* out, char* err_buf, size_t err_cap) {
    if (!out) return v3d_fail(err_buf, err_cap, "Null output skin");
    memset(out, 0, sizeof(*out));
    if (size > V3D_MAX_MEMBER_BYTES) return v3d_fail(err_buf, err_cap, "Skin exceeds member limit");
    v3d_reader r;
    r_init(&r, data, size);
    v3d_member_header hdr;
    if (!r_member_header(&r, V3D_MAGIC_SKIN, V3D_MEMBER_VERSION_SKIN, V3D_MEMBER_FLAG_NONE, &hdr)) {
        return v3d_fail(err_buf, err_cap, "Unsupported skin magic/version");
    }
    v3d_skin s;
    memset(&s, 0, sizeof(s));
    s.skin_index = r_i32(&r);
    const uint32_t nb = r_count(&r, V3D_LIMIT_MAX_BONES, 88u);
    if (r.ok && nb > 0) {
        s.bones = (v3d_bone*)calloc(nb, sizeof(v3d_bone));
        if (!s.bones) r.ok = false;
        else s.bone_count = nb;
        for (uint32_t i = 0; i < nb && r.ok; ++i) {
            s.bones[i].name = r_str(&r, V3D_MAX_NAME_BYTES);
            s.bones[i].parent_index = r_i32(&r);
            s.bones[i].local_transform = r_transform(&r);
        }
    }
    const uint32_t nj = r_count(&r, V3D_LIMIT_MAX_BONES, 8u);
    if (r.ok && nj > 0) {
        s.joint_bone_map = (v3d_i32_str_entry*)calloc(nj, sizeof(v3d_i32_str_entry));
        if (!s.joint_bone_map) r.ok = false;
        else s.joint_bone_map_count = nj;
        for (uint32_t i = 0; i < nj && r.ok; ++i) {
            s.joint_bone_map[i].key = r_i32(&r);
            s.joint_bone_map[i].value = r_str(&r, V3D_MAX_NAME_BYTES);
        }
    }
    if (!r_extensions(&r, &hdr, NULL, NULL)) {
        v3d_free_skin(&s);
        return v3d_fail(err_buf, err_cap, "Malformed or truncated skin member");
    }
    if (!v3d_validate_skin(&s, err_buf, err_cap)) {
        v3d_free_skin(&s);
        return false;
    }
    *out = s;
    v3d_set_err(err_buf, err_cap, "");
    return true;
}

bool v3d_validate_material(const v3d_material* m, char* err_buf, size_t err_cap) {
    if (!m || m->material_id < 0 || !v3d_valid_name_str(&m->name) || m->material_type > 5u ||
        m->scalar_count > V3D_LIMIT_MAX_MATERIAL_PARAMS ||
        (m->scalar_count > 0 && !m->scalars) ||
        m->vector_count > V3D_LIMIT_MAX_MATERIAL_PARAMS ||
        (m->vector_count > 0 && !m->vectors) ||
        m->texture_count > V3D_LIMIT_MAX_MATERIAL_PARAMS ||
        (m->texture_count > 0 && !m->textures)) {
        return v3d_fail(err_buf, err_cap, "Invalid material id/name/type/count");
    }
    for (size_t i = 0; i < m->scalar_count; ++i) {
        if (!v3d_valid_name_str(&m->scalars[i].name) || !isfinite(m->scalars[i].value)) {
            return v3d_fail(err_buf, err_cap, "Invalid or duplicate scalar parameter");
        }
    }
    for (size_t i = 0; i < m->vector_count; ++i) {
        if (!v3d_valid_name_str(&m->vectors[i].name) || !v3d_finite_vec4(m->vectors[i].value)) {
            return v3d_fail(err_buf, err_cap, "Invalid or duplicate vector parameter");
        }
    }
    for (size_t i = 0; i < m->texture_count; ++i) {
        if (!v3d_valid_name_str(&m->textures[i].name) || m->textures[i].texture_id < 0) {
            return v3d_fail(err_buf, err_cap, "Invalid or duplicate texture parameter");
        }
    }
    if (!V3D_UNIQUE_NAMES(m->scalars, m->scalar_count) || !V3D_UNIQUE_NAMES(m->vectors, m->vector_count) ||
        !V3D_UNIQUE_NAMES(m->textures, m->texture_count))
        return v3d_fail(err_buf, err_cap, "Duplicate material parameter or index allocation failure");
    v3d_set_err(err_buf, err_cap, "");
    return true;
}

bool v3d_encode_material(const v3d_material* m, v3d_bytes* out, char* err_buf, size_t err_cap) {
    if (!out) return v3d_fail(err_buf, err_cap, "Null output buffer");
    memset(out, 0, sizeof(*out));
    if (!v3d_validate_material(m, err_buf, err_cap)) return false;
    const size_t est = 64u + m->name.size + m->base_material_path.size
                     + m->scalar_count * 24u + m->vector_count * 36u + m->texture_count * 24u;
    v3d_writer w;
    w_init(&w, out, V3D_MAX_MEMBER_BYTES, est);
    w_member_header(&w, V3D_MAGIC_MATERIAL, V3D_MEMBER_VERSION_MATERIAL, V3D_MEMBER_FLAG_NONE);
    w_i32(&w, m->material_id);
    w_str(&w, &m->name, V3D_MAX_NAME_BYTES);
    w_str(&w, &m->base_material_path, V3D_MAX_STRING_BYTES);
    w_u8(&w, m->material_type);
    w_u8(&w, m->unlit ? 1u : 0u);
    w_zeros(&w, 2u);
    w_count(&w, m->scalar_count);
    for (size_t i = 0; i < m->scalar_count; ++i) { w_str(&w, &m->scalars[i].name, V3D_MAX_NAME_BYTES); w_f32(&w, m->scalars[i].value); }
    w_count(&w, m->vector_count);
    for (size_t i = 0; i < m->vector_count; ++i) { w_str(&w, &m->vectors[i].name, V3D_MAX_NAME_BYTES); w_vec4(&w, m->vectors[i].value); }
    w_count(&w, m->texture_count);
    for (size_t i = 0; i < m->texture_count; ++i) { w_str(&w, &m->textures[i].name, V3D_MAX_NAME_BYTES); w_i32(&w, m->textures[i].texture_id); }
    return w_finish(&w, err_buf, err_cap);
}

bool v3d_decode_material(const uint8_t* data, size_t size, v3d_material* out, char* err_buf, size_t err_cap) {
    if (!out) return v3d_fail(err_buf, err_cap, "Null output material");
    memset(out, 0, sizeof(*out));
    if (size > V3D_MAX_MEMBER_BYTES) return v3d_fail(err_buf, err_cap, "Material exceeds member limit");
    v3d_reader r;
    r_init(&r, data, size);
    v3d_member_header hdr;
    if (!r_member_header(&r, V3D_MAGIC_MATERIAL, V3D_MEMBER_VERSION_MATERIAL, V3D_MEMBER_FLAG_NONE, &hdr)) {
        return v3d_fail(err_buf, err_cap, "Unsupported material magic/version");
    }
    v3d_material m;
    memset(&m, 0, sizeof(m));
    m.material_id = r_i32(&r);
    m.name = r_str(&r, V3D_MAX_NAME_BYTES);
    m.base_material_path = r_str(&r, V3D_MAX_STRING_BYTES);
    m.material_type = r_u8(&r);
    m.unlit = r_bool(&r);
    r_expect_zeros(&r, 2u);

    const uint32_t ns = r_count(&r, V3D_LIMIT_MAX_MATERIAL_PARAMS, 8u);
    if (r.ok && ns > 0) {
        m.scalars = (v3d_scalar_parameter*)calloc(ns, sizeof(v3d_scalar_parameter));
        if (!m.scalars) r.ok = false;
        else m.scalar_count = ns;
        for (uint32_t i = 0; i < ns && r.ok; ++i) {
            m.scalars[i].name = r_str(&r, V3D_MAX_NAME_BYTES);
            m.scalars[i].value = r_f32(&r);
        }
    }
    const uint32_t nv = r_count(&r, V3D_LIMIT_MAX_MATERIAL_PARAMS, 20u);
    if (r.ok && nv > 0) {
        m.vectors = (v3d_vector_parameter*)calloc(nv, sizeof(v3d_vector_parameter));
        if (!m.vectors) r.ok = false;
        else m.vector_count = nv;
        for (uint32_t i = 0; i < nv && r.ok; ++i) {
            m.vectors[i].name = r_str(&r, V3D_MAX_NAME_BYTES);
            m.vectors[i].value = r_vec4(&r);
        }
    }
    const uint32_t nt = r_count(&r, V3D_LIMIT_MAX_MATERIAL_PARAMS, 8u);
    if (r.ok && nt > 0) {
        m.textures = (v3d_texture_parameter*)calloc(nt, sizeof(v3d_texture_parameter));
        if (!m.textures) r.ok = false;
        else m.texture_count = nt;
        for (uint32_t i = 0; i < nt && r.ok; ++i) {
            m.textures[i].name = r_str(&r, V3D_MAX_NAME_BYTES);
            m.textures[i].texture_id = r_i32(&r);
        }
    }
    if (!r_extensions(&r, &hdr, NULL, NULL)) {
        v3d_free_material(&m);
        return v3d_fail(err_buf, err_cap, "Malformed or truncated material member");
    }
    if (!v3d_validate_material(&m, err_buf, err_cap)) {
        v3d_free_material(&m);
        return false;
    }
    *out = m;
    v3d_set_err(err_buf, err_cap, "");
    return true;
}

static bool v3d_validate_mip_chain(const v3d_mip* mips, size_t mip_count, v3d_texture_format fmt,
                                   uint32_t base_w, uint32_t base_h, uint32_t layers) {
    if (mip_count > 0 && !mips) return false;
    uint32_t w = base_w, h = base_h;
    for (size_t i = 0; i < mip_count; ++i) {
        uint64_t expected = 0;
        if (mips[i].width != w || mips[i].height != h || mips[i].layers != layers ||
            !mips[i].bytes.data || mips[i].bytes.size == 0 || mips[i].bytes.size > V3D_LIMIT_MAX_TEXTURE_MIP_BYTES ||
            !v3d_texture_mip_bytes(fmt, w, h, layers, &expected) || mips[i].bytes.size != expected) {
            return false;
        }
        w = (w >> 1) > 1u ? (w >> 1) : 1u;
        h = (h >> 1) > 1u ? (h >> 1) : 1u;
    }
    return true;
}

static void v3d_write_mip_chain(v3d_writer* w, const v3d_mip* mips, size_t count) {
    w_count(w, count);
    for (size_t i = 0; i < count; ++i) {
        w_u32(w, mips[i].width);
        w_u32(w, mips[i].height);
        w_u32(w, mips[i].layers);
        w_count(w, mips[i].bytes.size);
        w_raw(w, mips[i].bytes.data, mips[i].bytes.size);
    }
}

static bool v3d_read_mip_chain(v3d_reader* r, v3d_mip** out_mips, size_t* out_count,
                               v3d_texture_format fmt, uint32_t base_w, uint32_t base_h,
                               uint32_t layers, uint32_t nm, uint32_t max_resolution) {
    *out_mips = NULL; *out_count = 0;
    if (!r->ok || nm == 0) { r->ok = false; return false; }
    v3d_mip* arr = (v3d_mip*)calloc(nm, sizeof(v3d_mip));
    if (!arr) { r->ok = false; return false; }
    size_t kept = 0;
    uint32_t w = base_w, h = base_h;
    for (uint32_t i = 0; i < nm && r->ok; ++i) {
        const uint32_t mw = r_u32(r);
        const uint32_t mh = r_u32(r);
        const uint32_t ml = r_u32(r);
        const uint32_t n = r_count(r, (uint32_t)V3D_LIMIT_MAX_TEXTURE_MIP_BYTES, 1u);
        uint64_t expected = 0;
        if (!r->ok || mw != w || mh != h || ml != layers || n == 0 ||
            !v3d_texture_mip_bytes(fmt, w, h, layers, &expected) || n != expected) {
            r->ok = false;
            break;
        }
        w = (w >> 1) > 1u ? (w >> 1) : 1u;
        h = (h >> 1) > 1u ? (h >> 1) : 1u;
        if (max_resolution && (mw > max_resolution || mh > max_resolution) && i + 1u < nm) {
            r_skip(r, n);
            continue;
        }
        uint8_t* buf = (uint8_t*)malloc(n);
        if (!buf || !r_raw(r, buf, n)) {
            free(buf);
            r->ok = false;
            break;
        }
        arr[kept].width = mw;
        arr[kept].height = mh;
        arr[kept].layers = ml;
        arr[kept].bytes.data = buf;
        arr[kept].bytes.size = n;
        arr[kept].bytes.capacity = n;
        ++kept;
    }
    if (!r->ok) {
        for (size_t i = 0; i < kept; ++i) v3d_free_bytes(&arr[i].bytes);
        free(arr);
        return false;
    }
    *out_mips = arr;
    *out_count = kept;
    return true;
}

bool v3d_validate_texture(const v3d_texture* t, char* err_buf, size_t err_cap) {
    if (!t || t->texture_id < 0 || !v3d_valid_name_str(&t->name) ||
        !t->width || !t->height || t->width > V3D_LIMIT_MAX_TEXTURE_DIM || t->height > V3D_LIMIT_MAX_TEXTURE_DIM ||
        !t->layers || t->layers > V3D_MAX_TEXTURE_LAYERS || (!t->is_array && t->layers != 1u) ||
        t->address_x > 2u || t->address_y > 2u || t->filter > 3u ||
        t->mip_count == 0 || t->mip_count > V3D_LIMIT_MAX_TEXTURE_MIPS) {
        return v3d_fail(err_buf, err_cap, "Invalid texture id/name/dimensions/sampler/mip count");
    }
    if (!v3d_validate_mip_chain(t->mips, t->mip_count, t->pixel_format, t->width, t->height, t->layers)) {
        return v3d_fail(err_buf, err_cap, "Invalid texture format or mip byte layout");
    }
    if (t->alt_pixel_format != V3D_TEXFMT_UNKNOWN || t->alt_mip_count > 0) {
        if (t->alt_pixel_format == V3D_TEXFMT_UNKNOWN || t->alt_mip_count != t->mip_count) {
            return v3d_fail(err_buf, err_cap, "Invalid alternate texture format or mip count");
        }
        if (!v3d_validate_mip_chain(t->alt_mips, t->alt_mip_count, t->alt_pixel_format, t->width, t->height, t->layers)) {
            return v3d_fail(err_buf, err_cap, "Invalid alternate texture format or mip byte layout");
        }
    }
    v3d_set_err(err_buf, err_cap, "");
    return true;
}

bool v3d_encode_texture(const v3d_texture* t, v3d_bytes* out, char* err_buf, size_t err_cap) {
    if (!out) return v3d_fail(err_buf, err_cap, "Null output buffer");
    memset(out, 0, sizeof(*out));
    if (!v3d_validate_texture(t, err_buf, err_cap)) return false;
    const bool has_alt = (t->alt_pixel_format != V3D_TEXFMT_UNKNOWN && t->alt_mip_count > 0);
    size_t est = 64u + t->name.size;
    for (size_t i = 0; i < t->mip_count; ++i) est += 16u + t->mips[i].bytes.size;
    if (has_alt) {
        est += 8u;
        for (size_t i = 0; i < t->alt_mip_count; ++i) est += 16u + t->alt_mips[i].bytes.size;
    }
    v3d_writer w;
    w_init(&w, out, V3D_MAX_MEMBER_BYTES, est);
    w_member_header(&w, V3D_MAGIC_TEXTURE, V3D_MEMBER_VERSION_TEXTURE,
                    has_alt ? V3D_TEXTURE_FLAG_HAS_ALT_MIPS : V3D_MEMBER_FLAG_NONE);
    w_i32(&w, t->texture_id);
    w_str(&w, &t->name, V3D_MAX_NAME_BYTES);
    w_u32(&w, t->width);
    w_u32(&w, t->height);
    w_u32(&w, (uint32_t)t->pixel_format);
    w_u32(&w, t->layers);
    w_u8(&w, t->address_x);
    w_u8(&w, t->address_y);
    w_u8(&w, t->filter);
    w_u8(&w, t->lod_group);
    w_u8(&w, t->srgb ? 1u : 0u);
    w_u8(&w, t->is_array ? 1u : 0u);
    w_zeros(&w, 2u);
    v3d_write_mip_chain(&w, t->mips, t->mip_count);
    if (has_alt) {
        w_u32(&w, (uint32_t)t->alt_pixel_format);
        v3d_write_mip_chain(&w, t->alt_mips, t->alt_mip_count);
    }
    return w_finish(&w, err_buf, err_cap);
}

bool v3d_decode_texture(const uint8_t* data, size_t size, v3d_texture* out,
                        uint32_t max_resolution, char* err_buf, size_t err_cap) {
    if (!out) return v3d_fail(err_buf, err_cap, "Null output texture");
    memset(out, 0, sizeof(*out));
    if (size > V3D_MAX_MEMBER_BYTES) return v3d_fail(err_buf, err_cap, "Texture exceeds member limit");
    v3d_reader r;
    r_init(&r, data, size);
    v3d_member_header hdr;
    if (!r_member_header(&r, V3D_MAGIC_TEXTURE, V3D_MEMBER_VERSION_TEXTURE,
                         V3D_TEXTURE_FLAG_HAS_ALT_MIPS, &hdr)) {
        return v3d_fail(err_buf, err_cap, "Unsupported texture magic/version");
    }
    v3d_texture t;
    memset(&t, 0, sizeof(t));
    t.texture_id = r_i32(&r);
    t.name = r_str(&r, V3D_MAX_NAME_BYTES);
    t.width = r_u32(&r);
    t.height = r_u32(&r);
    t.pixel_format = (v3d_texture_format)r_u32(&r);
    t.layers = r_u32(&r);
    t.address_x = r_u8(&r);
    t.address_y = r_u8(&r);
    t.filter = r_u8(&r);
    t.lod_group = r_u8(&r);
    t.srgb = r_bool(&r);
    t.is_array = r_bool(&r);
    r_expect_zeros(&r, 2u);
    if (!t.width || !t.height || t.width > V3D_LIMIT_MAX_TEXTURE_DIM || t.height > V3D_LIMIT_MAX_TEXTURE_DIM ||
        !t.layers || t.layers > V3D_MAX_TEXTURE_LAYERS || (!t.is_array && t.layers != 1u)) {
        r.ok = false;
    }
    const uint32_t base_w = t.width, base_h = t.height;
    const uint32_t mip_count = r_count(&r, V3D_LIMIT_MAX_TEXTURE_MIPS, 16u);
    if (!v3d_read_mip_chain(&r, &t.mips, &t.mip_count, t.pixel_format, base_w, base_h,
                            t.layers, mip_count, max_resolution)) {
        v3d_free_texture(&t);
        return v3d_fail(err_buf, err_cap, "Invalid primary texture mip chain");
    }
    if ((hdr.flags & V3D_TEXTURE_FLAG_HAS_ALT_MIPS) != 0u) {
        t.alt_pixel_format = (v3d_texture_format)r_u32(&r);
        const uint32_t alt_count = r_count(&r, V3D_LIMIT_MAX_TEXTURE_MIPS, 16u);
        if (alt_count != mip_count ||
            !v3d_read_mip_chain(&r, &t.alt_mips, &t.alt_mip_count, t.alt_pixel_format, base_w, base_h,
                                t.layers, alt_count, max_resolution)) {
            v3d_free_texture(&t);
            return v3d_fail(err_buf, err_cap, "Invalid alternate texture mip chain");
        }
    }
    if (!r_extensions(&r, &hdr, NULL, NULL) || t.mip_count == 0) {
        v3d_free_texture(&t);
        return v3d_fail(err_buf, err_cap, "Malformed or truncated texture member");
    }
    t.width = t.mips[0].width;
    t.height = t.mips[0].height;
    if (!v3d_validate_texture(&t, err_buf, err_cap)) {
        v3d_free_texture(&t);
        return false;
    }
    *out = t;
    v3d_set_err(err_buf, err_cap, "");
    return true;
}

bool v3d_validate_animation(const v3d_animation* a, char* err_buf, size_t err_cap) {
    if (!a || a->animation_id < 0 || a->skin_index < 0 || !v3d_valid_name_str(&a->name) ||
        !isfinite(a->duration) || a->duration <= 0.0f ||
        !isfinite(a->frames_per_second) || a->frames_per_second <= 0.0f || a->frames_per_second > 240.0f ||
        a->frame_count == 0 || a->frame_count > V3D_LIMIT_MAX_ANIMATION_FRAMES ||
        a->track_count > V3D_LIMIT_MAX_ANIMATION_TRACKS ||
        (a->track_count > 0 && !a->tracks) ||
        a->morph_curve_count > V3D_LIMIT_MAX_ANIMATION_CURVES ||
        (a->morph_curve_count > 0 && !a->morph_curves) ||
        (a->track_count == 0 && a->morph_curve_count == 0)) {
        return v3d_fail(err_buf, err_cap, "Invalid animation identity, timing or track count");
    }
    double expected_frames = floor((double)a->duration * (double)a->frames_per_second + 0.5);
    if (expected_frames < 1.0) expected_frames = 1.0;
    if (fabs((double)a->frame_count - expected_frames) > 1.0) {
        return v3d_fail(err_buf, err_cap, "Animation frame count disagrees with timing");
    }
    uint64_t total = 0;
    for (size_t i = 0; i < a->track_count; ++i) {
        const v3d_animation_track* t = &a->tracks[i];
        if (!v3d_valid_name_str(&t->bone_name)) return v3d_fail(err_buf, err_cap, "Invalid animation bone track");
        if (!t->positions || !t->rotations || !t->scales) {
            return v3d_fail(err_buf, err_cap, "Invalid animation bone track");
        }
        const size_t counts[3] = {t->position_count, t->rotation_count, t->scale_count};
        for (int c = 0; c < 3; ++c) {
            if (counts[c] != 1u && counts[c] != a->frame_count) {
                return v3d_fail(err_buf, err_cap, "Invalid animation bone track");
            }
            total += counts[c];
            if (total > V3D_LIMIT_MAX_ANIMATION_KEYS) {
                return v3d_fail(err_buf, err_cap, "Invalid animation bone track");
            }
        }
        for (size_t j = 0; j < t->position_count; ++j)
            if (!v3d_finite_vec3(t->positions[j])) return v3d_fail(err_buf, err_cap, "Invalid animation bone track");
        for (size_t j = 0; j < t->scale_count; ++j)
            if (!v3d_finite_vec3(t->scales[j])) return v3d_fail(err_buf, err_cap, "Invalid animation bone track");
        for (size_t j = 0; j < t->rotation_count; ++j) {
            const v3d_vec4 q = t->rotations[j];
            if (!v3d_finite_vec4(q)) return v3d_fail(err_buf, err_cap, "Invalid animation bone track");
            const double norm = (double)q.x * (double)q.x + (double)q.y * (double)q.y +
                                (double)q.z * (double)q.z + (double)q.w * (double)q.w;
            if (fabs(norm - 1.0) > 0.02) return v3d_fail(err_buf, err_cap, "Non-unit animation quaternion");
        }
    }
    for (size_t i = 0; i < a->morph_curve_count; ++i) {
        const v3d_animation_curve* c = &a->morph_curves[i];
        if (!v3d_valid_name_str(&c->name) || c->key_count == 0 || !c->keys ||
            c->key_count > V3D_LIMIT_MAX_ANIMATION_FRAMES) {
            return v3d_fail(err_buf, err_cap, "Invalid animation curve");
        }
        total += c->key_count;
        if (total > V3D_LIMIT_MAX_ANIMATION_KEYS) {
            return v3d_fail(err_buf, err_cap, "Invalid animation curve");
        }
        float prev = -1.0f;
        for (size_t j = 0; j < c->key_count; ++j) {
            const v3d_vec2 k = c->keys[j];
            if (!v3d_finite_vec2(k) || k.x < 0.0f || k.x > a->duration + 0.0001f || k.x <= prev) {
                return v3d_fail(err_buf, err_cap, "Invalid animation curve time");
            }
            prev = k.x;
        }
    }
    if (!V3D_UNIQUE_NAMES(a->tracks, a->track_count) || !V3D_UNIQUE_NAMES(a->morph_curves, a->morph_curve_count))
        return v3d_fail(err_buf, err_cap, "Duplicate animation channel or index allocation failure");
    v3d_set_err(err_buf, err_cap, "");
    return true;
}

bool v3d_encode_animation(const v3d_animation* a, v3d_bytes* out, char* err_buf, size_t err_cap) {
    if (!out) return v3d_fail(err_buf, err_cap, "Null output buffer");
    memset(out, 0, sizeof(*out));
    if (!v3d_validate_animation(a, err_buf, err_cap)) return false;
    size_t est = 64u + a->name.size;
    for (size_t i = 0; i < a->track_count; ++i) {
        est += 24u + a->tracks[i].bone_name.size + a->tracks[i].position_count * 12u
             + a->tracks[i].rotation_count * 16u + a->tracks[i].scale_count * 12u;
    }
    for (size_t i = 0; i < a->morph_curve_count; ++i) {
        est += 12u + a->morph_curves[i].name.size + a->morph_curves[i].key_count * 8u;
    }
    v3d_writer w;
    w_init(&w, out, V3D_MAX_MEMBER_BYTES, est);
    w_member_header(&w, V3D_MAGIC_ANIMATION, V3D_MEMBER_VERSION_ANIMATION, V3D_MEMBER_FLAG_NONE);
    w_i32(&w, a->animation_id);
    w_i32(&w, a->skin_index);
    w_str(&w, &a->name, V3D_MAX_NAME_BYTES);
    w_f32(&w, a->duration);
    w_f32(&w, a->frames_per_second);
    w_u32(&w, a->frame_count);
    w_count(&w, a->track_count);
    for (size_t i = 0; i < a->track_count; ++i) {
        w_str(&w, &a->tracks[i].bone_name, V3D_MAX_NAME_BYTES);
        w_vec3_array(&w, a->tracks[i].positions, a->tracks[i].position_count);
        w_vec4_array(&w, a->tracks[i].rotations, a->tracks[i].rotation_count);
        w_vec3_array(&w, a->tracks[i].scales, a->tracks[i].scale_count);
    }
    w_count(&w, a->morph_curve_count);
    for (size_t i = 0; i < a->morph_curve_count; ++i) {
        w_str(&w, &a->morph_curves[i].name, V3D_MAX_NAME_BYTES);
        w_vec2_array(&w, a->morph_curves[i].keys, a->morph_curves[i].key_count);
    }
    return w_finish(&w, err_buf, err_cap);
}

bool v3d_decode_animation(const uint8_t* data, size_t size, v3d_animation* out, char* err_buf, size_t err_cap) {
    if (!out) return v3d_fail(err_buf, err_cap, "Null output animation");
    memset(out, 0, sizeof(*out));
    if (size > V3D_MAX_MEMBER_BYTES) return v3d_fail(err_buf, err_cap, "Animation exceeds member limit");
    v3d_reader r;
    r_init(&r, data, size);
    v3d_member_header hdr;
    if (!r_member_header(&r, V3D_MAGIC_ANIMATION, V3D_MEMBER_VERSION_ANIMATION, V3D_MEMBER_FLAG_NONE, &hdr)) {
        return v3d_fail(err_buf, err_cap, "Unsupported animation magic/version");
    }
    v3d_animation a;
    memset(&a, 0, sizeof(a));
    a.animation_id = r_i32(&r);
    a.skin_index = r_i32(&r);
    a.name = r_str(&r, V3D_MAX_NAME_BYTES);
    a.duration = r_f32(&r);
    a.frames_per_second = r_f32(&r);
    a.frame_count = r_u32(&r);

    const uint32_t nt = r_count(&r, V3D_LIMIT_MAX_ANIMATION_TRACKS, 16u);
    uint64_t total = 0;
    if (r.ok && nt > 0) {
        a.tracks = (v3d_animation_track*)calloc(nt, sizeof(v3d_animation_track));
        if (!a.tracks) r.ok = false;
        else a.track_count = nt;
        for (uint32_t i = 0; i < nt && r.ok; ++i) {
            v3d_animation_track* t = &a.tracks[i];
            t->bone_name = r_str(&r, V3D_MAX_NAME_BYTES);
            r_vec3_array(&r, &t->positions, &t->position_count, V3D_LIMIT_MAX_ANIMATION_FRAMES, false);
            total += t->position_count;
            if (total > V3D_LIMIT_MAX_ANIMATION_KEYS || (t->position_count != 1u && t->position_count != a.frame_count)) r.ok = false;
            r_vec4_array(&r, &t->rotations, &t->rotation_count, V3D_LIMIT_MAX_ANIMATION_FRAMES, false);
            total += t->rotation_count;
            if (total > V3D_LIMIT_MAX_ANIMATION_KEYS || (t->rotation_count != 1u && t->rotation_count != a.frame_count)) r.ok = false;
            r_vec3_array(&r, &t->scales, &t->scale_count, V3D_LIMIT_MAX_ANIMATION_FRAMES, false);
            total += t->scale_count;
            if (total > V3D_LIMIT_MAX_ANIMATION_KEYS || (t->scale_count != 1u && t->scale_count != a.frame_count)) r.ok = false;
        }
    }
    const uint32_t nc = r_count(&r, V3D_LIMIT_MAX_ANIMATION_CURVES, 8u);
    if (r.ok && nc > 0) {
        a.morph_curves = (v3d_animation_curve*)calloc(nc, sizeof(v3d_animation_curve));
        if (!a.morph_curves) r.ok = false;
        else a.morph_curve_count = nc;
        for (uint32_t i = 0; i < nc && r.ok; ++i) {
            a.morph_curves[i].name = r_str(&r, V3D_MAX_NAME_BYTES);
            r_vec2_array(&r, &a.morph_curves[i].keys, &a.morph_curves[i].key_count, V3D_LIMIT_MAX_ANIMATION_FRAMES, false);
            total += a.morph_curves[i].key_count;
            if (total > V3D_LIMIT_MAX_ANIMATION_KEYS) r.ok = false;
        }
    }
    if (!r_extensions(&r, &hdr, NULL, NULL)) {
        v3d_free_animation(&a);
        return v3d_fail(err_buf, err_cap, "Malformed or truncated animation member");
    }
    if (!v3d_validate_animation(&a, err_buf, err_cap)) {
        v3d_free_animation(&a);
        return false;
    }
    *out = a;
    v3d_set_err(err_buf, err_cap, "");
    return true;
}

static bool v3d_validate_range_entries(const v3d_i32_range_entry* entries, size_t count,
                                       char* err_buf, size_t err_cap) {
    if (count > V3D_LIMIT_MAX_MANIFEST_ENTRIES || (count > 0 && !entries)) {
        return v3d_fail(err_buf, err_cap, "Manifest range limit exceeded");
    }
    if (!v3d_unique_keys(entries, count, sizeof(*entries)))
        return v3d_fail(err_buf, err_cap, "Invalid or duplicate manifest key");
    for (size_t i = 0; i < count; ++i) {
        if (entries[i].key < 0 || !v3d_valid_manifest_range(&entries[i].value)) {
            return v3d_fail(err_buf, err_cap, "Invalid manifest range");
        }
    }
    return true;
}

bool v3d_validate_manifest(const v3d_manifest* m, char* err_buf, size_t err_cap) {
    if (!m) return v3d_fail(err_buf, err_cap, "Null manifest");
    if (m->animation_range_count > V3D_LIMIT_MAX_MANIFEST_ANIMS) {
        return v3d_fail(err_buf, err_cap, "Manifest animation limit exceeded");
    }
    if (!v3d_validate_range_entries(m->mesh_ranges, m->mesh_range_count, err_buf, err_cap) ||
        !v3d_validate_range_entries(m->skin_ranges, m->skin_range_count, err_buf, err_cap) ||
        !v3d_validate_range_entries(m->material_ranges, m->material_range_count, err_buf, err_cap) ||
        !v3d_validate_range_entries(m->texture_ranges, m->texture_range_count, err_buf, err_cap) ||
        !v3d_validate_range_entries(m->animation_ranges, m->animation_range_count, err_buf, err_cap)) {
        return false;
    }
    if (m->mesh_name_count > V3D_LIMIT_MAX_MANIFEST_ENTRIES || (m->mesh_name_count > 0 && !m->mesh_names)) {
        return v3d_fail(err_buf, err_cap, "Manifest name limit exceeded");
    }
    for (size_t i = 0; i < m->mesh_name_count; ++i) {
        if (m->mesh_names[i].key < 0 || !v3d_valid_name_str(&m->mesh_names[i].value)) {
            return v3d_fail(err_buf, err_cap, "Invalid manifest mesh name");
        }
    }
    if (!v3d_unique_keys(m->mesh_names, m->mesh_name_count, sizeof(*m->mesh_names)))
        return v3d_fail(err_buf, err_cap, "Invalid or duplicate manifest name key");
    v3d_set_err(err_buf, err_cap, "");
    return true;
}

static void w_range_entries(v3d_writer* w, const v3d_i32_range_entry* entries, size_t count) {
    w_count(w, count);
    for (size_t i = 0; i < count; ++i) {
        w_i32(w, entries[i].key);
        w_range(w, &entries[i].value);
    }
}

static void r_range_entries(v3d_reader* r, v3d_i32_range_entry** out, size_t* out_n, uint32_t limit) {
    *out = NULL; *out_n = 0;
    const uint32_t n = r_count(r, limit, 40u);
    if (!r->ok || n == 0) return;
    v3d_i32_range_entry* arr = (v3d_i32_range_entry*)calloc(n, sizeof(v3d_i32_range_entry));
    if (!arr) { r->ok = false; return; }
    *out = arr; *out_n = n;
    for (uint32_t i = 0; i < n && r->ok; ++i) {
        arr[i].key = r_i32(r);
        arr[i].value = r_range(r);
    }
}

bool v3d_encode_manifest(const v3d_manifest* m, v3d_bytes* out, char* err_buf, size_t err_cap) {
    if (!out) return v3d_fail(err_buf, err_cap, "Null output buffer");
    memset(out, 0, sizeof(*out));
    if (!v3d_validate_manifest(m, err_buf, err_cap)) return false;
    const size_t est = 64u + (m->mesh_range_count + m->skin_range_count + m->material_range_count
                              + m->texture_range_count + m->animation_range_count) * 72u
                           + m->mesh_name_count * 32u;
    v3d_writer w;
    w_init(&w, out, V3D_MAX_MEMBER_BYTES, est);
    w_member_header(&w, V3D_MAGIC_MANIFEST, V3D_MEMBER_VERSION_MANIFEST, V3D_MEMBER_FLAG_NONE);
    w_range_entries(&w, m->mesh_ranges, m->mesh_range_count);
    w_range_entries(&w, m->skin_ranges, m->skin_range_count);
    w_range_entries(&w, m->material_ranges, m->material_range_count);
    w_range_entries(&w, m->texture_ranges, m->texture_range_count);
    w_count(&w, m->mesh_name_count);
    for (size_t i = 0; i < m->mesh_name_count; ++i) {
        w_i32(&w, m->mesh_names[i].key);
        w_str(&w, &m->mesh_names[i].value, V3D_MAX_NAME_BYTES);
    }
    w_range_entries(&w, m->animation_ranges, m->animation_range_count);
    return w_finish(&w, err_buf, err_cap);
}

bool v3d_decode_manifest(const uint8_t* data, size_t size, v3d_manifest* out, char* err_buf, size_t err_cap) {
    if (!out) return v3d_fail(err_buf, err_cap, "Null output manifest");
    memset(out, 0, sizeof(*out));
    if (size > V3D_MAX_MEMBER_BYTES) return v3d_fail(err_buf, err_cap, "Manifest exceeds member limit");
    v3d_reader r;
    r_init(&r, data, size);
    v3d_member_header hdr;
    if (!r_member_header(&r, V3D_MAGIC_MANIFEST, V3D_MEMBER_VERSION_MANIFEST, V3D_MEMBER_FLAG_NONE, &hdr)) {
        return v3d_fail(err_buf, err_cap, "Unsupported manifest magic/version");
    }
    v3d_manifest m;
    memset(&m, 0, sizeof(m));
    r_range_entries(&r, &m.mesh_ranges, &m.mesh_range_count, V3D_LIMIT_MAX_MANIFEST_ENTRIES);
    r_range_entries(&r, &m.skin_ranges, &m.skin_range_count, V3D_LIMIT_MAX_MANIFEST_ENTRIES);
    r_range_entries(&r, &m.material_ranges, &m.material_range_count, V3D_LIMIT_MAX_MANIFEST_ENTRIES);
    r_range_entries(&r, &m.texture_ranges, &m.texture_range_count, V3D_LIMIT_MAX_MANIFEST_ENTRIES);
    const uint32_t nn = r_count(&r, V3D_LIMIT_MAX_MANIFEST_ENTRIES, 8u);
    if (r.ok && nn > 0) {
        m.mesh_names = (v3d_i32_str_entry*)calloc(nn, sizeof(v3d_i32_str_entry));
        if (!m.mesh_names) r.ok = false;
        else m.mesh_name_count = nn;
        for (uint32_t i = 0; i < nn && r.ok; ++i) {
            m.mesh_names[i].key = r_i32(&r);
            m.mesh_names[i].value = r_str(&r, V3D_MAX_NAME_BYTES);
        }
    }
    r_range_entries(&r, &m.animation_ranges, &m.animation_range_count, V3D_LIMIT_MAX_MANIFEST_ANIMS);
    if (!r_extensions(&r, &hdr, NULL, NULL)) {
        v3d_free_manifest(&m);
        return v3d_fail(err_buf, err_cap, "Malformed or truncated manifest member");
    }
    if (!v3d_validate_manifest(&m, err_buf, err_cap)) {
        v3d_free_manifest(&m);
        return false;
    }
    *out = m;
    v3d_set_err(err_buf, err_cap, "");
    return true;
}

/* ============================================================================
 * 6. Archive Container, Directory & Scene Metadata Helpers & Codecs
 * ============================================================================ */

static bool v3d_valid_summary(const v3d_model_summary* s) {
    return s &&
           s->source_node_count >= 0 && (uint32_t)s->source_node_count <= V3D_LIMIT_MAX_SCENE_NODES &&
           s->source_mesh_count >= 0 && (uint32_t)s->source_mesh_count <= V3D_LIMIT_MAX_SCENE_MESHES &&
           s->source_material_count >= 0 && (uint32_t)s->source_material_count <= V3D_LIMIT_MAX_MANIFEST_ENTRIES &&
           s->source_texture_count >= 0 && (uint32_t)s->source_texture_count <= V3D_LIMIT_MAX_MANIFEST_ENTRIES &&
           v3d_finite_dvec3(s->center) && v3d_positive_size(s->size);
}

static void w_summary(v3d_writer* w, const v3d_model_summary* s) {
    w_i32(w, s->source_node_count);
    w_i32(w, s->source_mesh_count);
    w_i32(w, s->source_material_count);
    w_i32(w, s->source_texture_count);
    w_dvec3(w, s->center);
    w_dvec3(w, s->size);
}

static v3d_model_summary r_summary(v3d_reader* r) {
    v3d_model_summary s;
    s.source_node_count = r_i32(r);
    s.source_mesh_count = r_i32(r);
    s.source_material_count = r_i32(r);
    s.source_texture_count = r_i32(r);
    s.center = r_dvec3(r);
    s.size = r_dvec3(r);
    return s;
}

static bool v3d_valid_settings(const v3d_mesh_settings* s) {
    if (!s || s->collider_count > V3D_LIMIT_MAX_COLLIDERS || s->light_count > V3D_LIMIT_MAX_LIGHTS ||
        (s->collider_count && !s->colliders) || (s->light_count && !s->lights)) {
        return false;
    }
    for (size_t i = 0; i < s->collider_count; ++i) {
        const v3d_collider* c = &s->colliders[i];
        if (c->type > 3u || !v3d_finite_dvec3(c->center) || !v3d_positive_size(c->size)) return false;
    }
    for (size_t i = 0; i < s->light_count; ++i) {
        const v3d_light* l = &s->lights[i];
        if (l->type > 2u || !v3d_finite_dvec3(l->location) || !v3d_finite_dvec3(l->rotation) ||
            !isfinite(l->color_r) || !isfinite(l->color_g) || !isfinite(l->color_b) ||
            !isfinite(l->intensity) || !isfinite(l->source_radius) ||
            !isfinite(l->soft_source_radius) || !isfinite(l->attenuation_radius) ||
            !isfinite(l->length) || !isfinite(l->inner_cone_angle) || !isfinite(l->outer_cone_angle) ||
            !isfinite(l->source_width) || !isfinite(l->source_height) ||
            !isfinite(l->barn_door_angle) || !isfinite(l->barn_door_length) ||
            l->unit > 4u || l->source_radius < 0.0f || l->soft_source_radius < 0.0f ||
            l->attenuation_radius < 0.0f || l->length < 0.0f ||
            l->source_width < 0.0f || l->source_height < 0.0f) {
            return false;
        }
    }
    return true;
}

static void w_settings(v3d_writer* w, const v3d_mesh_settings* s) {
    w_u8(w, s->complex_collision ? 1u : 0u);
    w_u8(w, s->simple_collision ? 1u : 0u);
    w_u8(w, s->is_entity ? 1u : 0u);
    w_u8(w, 0u);
    w_count(w, s->collider_count);
    for (size_t i = 0; i < s->collider_count; ++i) {
        w_u8(w, s->colliders[i].type);
        w_zeros(w, 3u);
        w_dvec3(w, s->colliders[i].center);
        w_dvec3(w, s->colliders[i].size);
    }
    w_count(w, s->light_count);
    for (size_t i = 0; i < s->light_count; ++i) {
        const v3d_light* l = &s->lights[i];
        w_u8(w, l->type);
        w_u8(w, l->unit);
        w_zeros(w, 2u);
        w_dvec3(w, l->location);
        w_dvec3(w, l->rotation);
        w_f32(w, l->color_r); w_f32(w, l->color_g); w_f32(w, l->color_b);
        w_f32(w, l->intensity);
        w_f32(w, l->source_radius);
        w_f32(w, l->soft_source_radius);
        w_f32(w, l->attenuation_radius);
        w_f32(w, l->length);
        w_f32(w, l->inner_cone_angle); w_f32(w, l->outer_cone_angle);
        w_f32(w, l->source_width); w_f32(w, l->source_height);
        w_f32(w, l->barn_door_angle); w_f32(w, l->barn_door_length);
    }
}

static bool r_settings(v3d_reader* r, v3d_mesh_settings* s) {
    memset(s, 0, sizeof(*s));
    const uint8_t a = r_u8(r), b = r_u8(r), c = r_u8(r), res = r_u8(r);
    if (!r->ok || a > 1u || b > 1u || c > 1u || res != 0u) { r->ok = false; return false; }
    s->complex_collision = (a != 0u);
    s->simple_collision  = (b != 0u);
    s->is_entity         = (c != 0u);

    const uint32_t nc = r_count(r, V3D_LIMIT_MAX_COLLIDERS, 52u);
    if (!r->ok) return false;
    if (nc > 0) {
        s->colliders = (v3d_collider*)calloc(nc, sizeof(v3d_collider));
        if (!s->colliders) { r->ok = false; return false; }
        s->collider_count = nc;
        for (uint32_t i = 0; i < nc && r->ok; ++i) {
            s->colliders[i].type = r_u8(r);
            r_expect_zeros(r, 3u);
            s->colliders[i].center = r_dvec3(r);
            s->colliders[i].size   = r_dvec3(r);
        }
    }

    const uint32_t nl = r_count(r, V3D_LIMIT_MAX_LIGHTS, 108u);
    if (!r->ok) return false;
    if (nl > 0) {
        s->lights = (v3d_light*)calloc(nl, sizeof(v3d_light));
        if (!s->lights) { r->ok = false; return false; }
        s->light_count = nl;
        for (uint32_t i = 0; i < nl && r->ok; ++i) {
            v3d_light* l = &s->lights[i];
            l->type = r_u8(r);
            l->unit = r_u8(r);
            r_expect_zeros(r, 2u);
            l->location           = r_dvec3(r);
            l->rotation           = r_dvec3(r);
            l->color_r            = r_f32(r);
            l->color_g            = r_f32(r);
            l->color_b            = r_f32(r);
            l->intensity          = r_f32(r);
            l->source_radius      = r_f32(r);
            l->soft_source_radius = r_f32(r);
            l->attenuation_radius = r_f32(r);
            l->length             = r_f32(r);
            l->inner_cone_angle   = r_f32(r);
            l->outer_cone_angle   = r_f32(r);
            l->source_width       = r_f32(r);
            l->source_height      = r_f32(r);
            l->barn_door_angle    = r_f32(r);
            l->barn_door_length   = r_f32(r);
        }
    }
    return r->ok && v3d_valid_settings(s);
}

static bool v3d_valid_gravity(const v3d_gravity_field* g) {
    return g->falloff <= 1u &&
           isfinite(g->radius_cm) && g->radius_cm >= 1.0 && g->radius_cm <= 1e8 &&
           isfinite(g->strength_cm_per_second_squared) &&
           g->strength_cm_per_second_squared >= 0.0 && g->strength_cm_per_second_squared <= 1e6 &&
           v3d_finite_dvec3(g->local_center) &&
           fabs(g->local_center.x) <= 1e8 &&
           fabs(g->local_center.y) <= 1e8 &&
           fabs(g->local_center.z) <= 1e8;
}

static bool v3d_str_eq_cstr(const v3d_str* s, const char* cstr) {
    const size_t n = strlen(cstr);
    return s->size == n && (n == 0 || (s->data && memcmp(s->data, cstr, n) == 0));
}

static bool v3d_valid_model_record(const v3d_model_record* m, uint64_t end) {
    char digits[33];
    v3d_guid_digits(m->uuid, digits);
    char def_name[64], meta_name[64], man_name[64];
    snprintf(def_name, sizeof(def_name), "models/%s/definition.dat", digits);
    snprintf(meta_name, sizeof(meta_name), "models/%s/metadata.dat", digits);
    snprintf(man_name, sizeof(man_name), "models/%s/manifest.dat", digits);

    const bool subtype =
        (m->model_type == 1u && !m->dynamic_type && !m->item_type && !m->vehicle_type) ||
        (m->model_type == 2u && m->dynamic_type <= 5u &&
         (m->dynamic_type == 5u ? (m->item_type <= 3u && !m->vehicle_type) :
          (m->dynamic_type == 2u ? (m->vehicle_type <= 2u && !m->item_type) :
           (!m->item_type && !m->vehicle_type))));

    return v3d_valid_guid(m->uuid) && m->asset_type == 0u &&
           m->model_type >= 1u && m->model_type <= 2u &&
           m->dynamic_type <= 5u && m->item_type <= 3u && m->vehicle_type <= 2u && subtype &&
           v3d_valid_name_str(&m->name) && v3d_valid_name_str(&m->display_name) &&
           v3d_valid_gravity(&m->gravity) && v3d_valid_summary(&m->summary) &&
           ((m->definition_range.stored_size == 0u && m->definition_range.uncompressed_size == 0u &&
             m->definition_range.offset == 0u && m->definition_range.name.size == 0u) ||
            (v3d_str_eq_cstr(&m->definition_range.name, def_name) &&
             v3d_valid_range(&m->definition_range, end, V3D_ARCHIVE_MAX_DIRECTORY_BYTES))) &&
           v3d_str_eq_cstr(&m->metadata_range.name, meta_name) &&
           v3d_str_eq_cstr(&m->manifest_range.name, man_name) &&
           v3d_valid_range(&m->metadata_range,   end, V3D_ARCHIVE_MAX_DIRECTORY_BYTES) &&
           v3d_valid_range(&m->manifest_range,   end, V3D_ARCHIVE_MAX_DIRECTORY_BYTES);
}


static void w_model_record(v3d_writer* w, const v3d_model_record* m) {
    w_guid(w, m->uuid);
    w_u8(w, m->asset_type);
    w_u8(w, m->model_type);
    w_u8(w, m->dynamic_type);
    w_u8(w, m->item_type);
    w_u8(w, m->vehicle_type);
    w_str(w, &m->name, V3D_MAX_NAME_BYTES);
    w_str(w, &m->display_name, V3D_MAX_NAME_BYTES);
    w_u8(w, m->gravity.enabled ? 1u : 0u);
    w_u8(w, m->gravity.falloff);
    w_i32(w, m->gravity.priority);
    w_f64(w, m->gravity.radius_cm);
    w_f64(w, m->gravity.strength_cm_per_second_squared);
    w_dvec3(w, m->gravity.local_center);
    w_summary(w, &m->summary);
    w_range(w, &m->definition_range);
    w_range(w, &m->metadata_range);
    w_range(w, &m->manifest_range);
}

static bool r_model_record(v3d_reader* r, v3d_model_record* m) {
    memset(m, 0, sizeof(*m));
    m->uuid         = r_guid(r);
    m->asset_type   = r_u8(r);
    m->model_type   = r_u8(r);
    m->dynamic_type = r_u8(r);
    m->item_type    = r_u8(r);
    m->vehicle_type = r_u8(r);
    m->name         = r_str(r, V3D_MAX_NAME_BYTES);
    m->display_name = r_str(r, V3D_MAX_NAME_BYTES);
    const uint8_t enabled = r_u8(r);
    m->gravity.enabled                        = (enabled != 0u);
    m->gravity.falloff                        = r_u8(r);
    m->gravity.priority                       = r_i32(r);
    m->gravity.radius_cm                      = r_f64(r);
    m->gravity.strength_cm_per_second_squared = r_f64(r);
    m->gravity.local_center                   = r_dvec3(r);
    m->summary          = r_summary(r);
    m->definition_range = r_range(r);
    m->metadata_range   = r_range(r);
    m->manifest_range   = r_range(r);
    return r->ok && enabled <= 1u;
}

typedef struct v3d_interval {
    uint64_t offset;
    uint64_t size;
} v3d_interval;

static int v3d_cmp_interval(const void* a, const void* b) {
    const v3d_interval* ia = (const v3d_interval*)a;
    const v3d_interval* ib = (const v3d_interval*)b;
    if (ia->offset < ib->offset) return -1;
    if (ia->offset > ib->offset) return 1;
    return 0;
}

static bool v3d_disjoint_intervals(v3d_interval* arr, size_t count) {
    if (count <= 1u) return true;
    qsort(arr, count, sizeof(v3d_interval), v3d_cmp_interval);
    for (size_t i = 1u; i < count; ++i) {
        if (arr[i - 1u].size > arr[i].offset - arr[i - 1u].offset) return false;
    }
    return true;
}

static size_t v3d_count_root_intervals(const v3d_archive_directory* d) {
    return d->model_count * 3u;
}

static size_t v3d_fill_root_intervals(const v3d_archive_directory* d, v3d_interval* out) {
    size_t k = 0;
    for (size_t i = 0; i < d->model_count; ++i) {
        if (d->models[i].definition_range.stored_size > 0) {
            out[k].offset = d->models[i].definition_range.offset;
            out[k].size   = d->models[i].definition_range.stored_size;
            ++k;
        }
        out[k].offset = d->models[i].metadata_range.offset; out[k].size = d->models[i].metadata_range.stored_size; ++k;
        out[k].offset = d->models[i].manifest_range.offset; out[k].size = d->models[i].manifest_range.stored_size; ++k;
    }
    return k;
}

static const uint8_t v3d_archive_magic_sig[V3D_ARCHIVE_MAGIC_BYTES] = {
    'V', 'i', 'r', 't', 'u', 'a', 'l', '3', 'd'
};

static bool v3d_valid_archive_flags(uint32_t flags, uint64_t crypto_block_size) {
    if ((flags & ~V3D_ARCHIVE_FLAG_VALID_MASK) != 0u) return false;
    if ((flags & V3D_ARCHIVE_FLAG_EXTENDED_TYPE) != 0u && (flags & V3D_ARCHIVE_FLAG_EXTENDED) == 0u) return false;
    const uint32_t perm = flags & V3D_ARCHIVE_FLAG_PERM_MASK;
    const uint32_t auth = (flags & V3D_ARCHIVE_FLAG_AUTH_MASK) >> V3D_ARCHIVE_FLAG_AUTH_SHIFT;
    const bool has_crypto = (flags & V3D_ARCHIVE_FLAG_HAS_CRYPTO_BLOCK) != 0u;
    if (perm > (uint32_t)V3D_PERM_PROTECTED || auth > (uint32_t)V3D_AUTH_ONLINE) return false;
    if (perm == (uint32_t)V3D_PERM_OPEN) {
        return !has_crypto && auth == (uint32_t)V3D_AUTH_NONE && crypto_block_size == 0ull;
    }
    if (!has_crypto || auth == (uint32_t)V3D_AUTH_NONE || crypto_block_size != (uint64_t)V3D_CRYPTO_BLOCK_BYTES) {
        return false;
    }
    return true;
}

bool v3d_encode_header(const v3d_archive_header* h, v3d_bytes* out, char* err_buf, size_t err_cap) {
    if (!out) return v3d_fail(err_buf, err_cap, "Null output buffer");
    memset(out, 0, sizeof(*out));
    if (!h || h->revision != V3D_ARCHIVE_REVISION ||
        !v3d_valid_archive_flags(h->flags, h->crypto_block_size) ||
        !v3d_valid_guid(h->build_id) ||
        h->model_count > V3D_LIMIT_MAX_ARCHIVE_MODELS || h->sound_count > 100000u ||
        h->directory_offset < (uint64_t)V3D_ARCHIVE_HEADER_BYTES + h->crypto_block_size || !h->directory_size ||
        h->directory_size > V3D_ARCHIVE_MAX_DIRECTORY_BYTES ||
        h->directory_offset > V3D_ARCHIVE_MAX_BYTES - h->directory_size) {
        return v3d_fail(err_buf, err_cap, "Invalid V3D header fields");
    }
    v3d_writer w;
    w_init(&w, out, V3D_ARCHIVE_HEADER_BYTES, V3D_ARCHIVE_HEADER_BYTES);
    w_raw(&w, v3d_archive_magic_sig, V3D_ARCHIVE_MAGIC_BYTES);
    w_zeros(&w, 3u);
    w_u32(&w, V3D_ARCHIVE_HEADER_BYTES);
    w_u64(&w, h->revision);
    w_u64(&w, h->directory_offset);
    w_u64(&w, h->directory_size);
    w_u32(&w, h->directory_crc);
    w_u32(&w, h->model_count);
    w_u32(&w, h->sound_count);
    w_u32(&w, h->flags);
    w_guid(&w, h->build_id);
    w_u64(&w, h->crypto_block_size);
    if (!w.ok || out->size != V3D_ARCHIVE_HEADER_BYTES) {
        v3d_free_bytes(out);
        return v3d_fail(err_buf, err_cap, "V3D header size mismatch");
    }
    v3d_set_err(err_buf, err_cap, "");
    return true;
}

bool v3d_decode_header(const uint8_t* data, size_t size, uint64_t file_size,
                       v3d_archive_header* out, char* err_buf, size_t err_cap) {
    if (!out) return v3d_fail(err_buf, err_cap, "Null output header");
    memset(out, 0, sizeof(*out));
    if (!data || size != V3D_ARCHIVE_HEADER_BYTES ||
        file_size < V3D_ARCHIVE_HEADER_BYTES || file_size > V3D_ARCHIVE_MAX_BYTES) {
        return v3d_fail(err_buf, err_cap, "Invalid V3D header/file size");
    }
    v3d_reader r;
    r_init(&r, data, size);
    uint8_t magic[V3D_ARCHIVE_MAGIC_BYTES];
    r_raw(&r, magic, sizeof(magic));
    r_expect_zeros(&r, 3u);
    const uint32_t header_size = r_u32(&r);
    v3d_archive_header h;
    memset(&h, 0, sizeof(h));
    h.revision         = r_u64(&r);
    h.directory_offset = r_u64(&r);
    h.directory_size   = r_u64(&r);
    h.directory_crc    = r_u32(&r);
    h.model_count      = r_u32(&r);
    h.sound_count      = r_u32(&r);
    h.flags            = r_u32(&r);
    h.build_id          = r_guid(&r);
    h.crypto_block_size = r_u64(&r);

    if (!r_end(&r) || memcmp(magic, v3d_archive_magic_sig, sizeof(magic)) != 0 ||
        header_size != V3D_ARCHIVE_HEADER_BYTES ||
        h.revision != V3D_ARCHIVE_REVISION ||
        !v3d_valid_archive_flags(h.flags, h.crypto_block_size) ||
        !v3d_valid_guid(h.build_id) ||
        h.model_count > V3D_LIMIT_MAX_ARCHIVE_MODELS || h.sound_count > 100000u ||
        !h.directory_size || h.directory_size > V3D_ARCHIVE_MAX_DIRECTORY_BYTES ||
        h.directory_offset < (uint64_t)V3D_ARCHIVE_HEADER_BYTES + h.crypto_block_size ||
        h.directory_offset > file_size ||
        h.directory_size != file_size - h.directory_offset) {
        return v3d_fail(err_buf, err_cap, "Invalid V3D signature, revision, counts or directory bounds");
    }
    *out = h;
    v3d_set_err(err_buf, err_cap, "");
    return true;
}

bool v3d_validate_model_metadata(const v3d_model_metadata* m, char* err_buf, size_t err_cap) {
    if (!m || !v3d_valid_summary(&m->summary) ||
        m->node_count != (size_t)m->summary.source_node_count ||
        m->node_count > (size_t)INT32_MAX ||
        m->instance_count > V3D_LIMIT_MAX_SCENE_INSTANCES ||
        m->water_count > V3D_LIMIT_MAX_SCENE_INSTANCES ||
        m->mesh_count > V3D_LIMIT_MAX_SCENE_MESHES ||
        m->setting_count > V3D_LIMIT_MAX_SCENE_MESHES ||
        m->instance_count + m->water_count > m->node_count ||
        (m->node_count > 0 && !m->nodes) ||
        (m->instance_count > 0 && !m->instances) ||
        (m->water_count > 0 && !m->waters) ||
        (m->mesh_count > 0 && !m->meshes) ||
        (m->setting_count > 0 && !m->settings) ||
        m->extension_count > V3D_LIMIT_MAX_EXTENSIONS || (m->extension_count && !m->extensions)) {
        return v3d_fail(err_buf, err_cap, "Invalid V3D scene counts or bounds");
    }
    const size_t max_meshes = ((size_t)m->summary.source_mesh_count > m->node_count)
                              ? (size_t)m->summary.source_mesh_count : m->node_count;
    if (m->mesh_count > max_meshes) {
        return v3d_fail(err_buf, err_cap, "Invalid V3D scene counts or bounds");
    }

    if (m->node_count > 0) {
        int32_t* parents = (int32_t*)v3d_malloc_array(m->node_count, sizeof(int32_t));
        uint8_t* states  = (uint8_t*)calloc(m->node_count, sizeof(uint8_t));
        if (!parents || !states) {
            free(parents); free(states);
            return v3d_fail(err_buf, err_cap, "Out of memory validating V3D hierarchy");
        }
        for (size_t i = 0; i < m->node_count; ++i) parents[i] = -2;
        for (size_t i = 0; i < m->node_count; ++i) {
            const v3d_node_transform* n = &m->nodes[i];
            if (n->node_index < 0 || (size_t)n->node_index >= m->node_count ||
                parents[n->node_index] != -2 ||
                n->parent_index < -1 || n->parent_index >= m->summary.source_node_count ||
                n->parent_index == n->node_index ||
                n->mesh_index < -1 || n->mesh_index >= m->summary.source_mesh_count ||
                n->skin_index < -1 || n->name.size > V3D_MAX_NAME_BYTES || (n->name.size && !v3d_valid_name_str(&n->name)) ||
                !v3d_valid_archive_transform(n->local_transform)) {
                free(parents); free(states);
                return v3d_fail(err_buf, err_cap, "Invalid V3D hierarchy node");
            }
            parents[n->node_index] = n->parent_index;
        }
        for (size_t start = 0; start < m->node_count; ++start) {
            int32_t cur = (int32_t)start;
            while (cur >= 0 && (size_t)cur < m->node_count && states[cur] == 0u) { states[cur] = 1u; cur = parents[cur]; }
            if (cur >= 0 && (size_t)cur < m->node_count && states[cur] == 1u) {
                free(parents); free(states);
                return v3d_fail(err_buf, err_cap, "Cyclic V3D hierarchy");
            }
            cur = (int32_t)start;
            while (cur >= 0 && (size_t)cur < m->node_count && states[cur] == 1u) { states[cur] = 2u; cur = parents[cur]; }
        }
        free(parents);
        free(states);
    }

    for (size_t i = 0; i < m->instance_count; ++i) {
        const v3d_str_instance_entry* kv = &m->instances[i];
        if (!v3d_valid_name_str(&kv->key) || !v3d_valid_archive_transform(kv->value.world_transform)) {
            return v3d_fail(err_buf, err_cap, "Invalid V3D scene instance");
        }
        for (int c = 0; c < 3; ++c) {
            if (kv->value.fine_chunk[c] < 0 || kv->value.fine_chunk[c] >= 16) {
                return v3d_fail(err_buf, err_cap, "Invalid V3D fine chunk");
            }
        }
    }

    for (size_t i = 0; i < m->water_count; ++i) {
        const v3d_str_water_entry* kv = &m->waters[i];
        if (!v3d_valid_name_str(&kv->key) || !v3d_valid_archive_transform(kv->value.world_transform) ||
            !isfinite(kv->value.stream_radius) || kv->value.stream_radius <= 0.0f) {
            return v3d_fail(err_buf, err_cap, "Invalid V3D water instance");
        }
    }

    for (size_t i = 0; i < m->mesh_count; ++i) {
        const v3d_str_scene_mesh_entry* kv = &m->meshes[i];
        bool has_lod = false;
        if (!v3d_valid_name_str(&kv->key) ||
            !v3d_positive_size(kv->value.extent) || !v3d_positive_size(kv->value.size) ||
            !v3d_valid_settings(&kv->value.settings)) {
            return v3d_fail(err_buf, err_cap, "Invalid V3D mesh bounds/settings");
        }
        for (int l = 0; l < 4; ++l) {
            const int32_t lod = kv->value.lods[l];
            if (lod < -1 || lod >= m->summary.source_mesh_count) {
                return v3d_fail(err_buf, err_cap, "Invalid V3D LOD reference");
            }
            if (lod >= 0) has_lod = true;
        }
        if (!has_lod) return v3d_fail(err_buf, err_cap, "V3D scene mesh has no LOD");
    }

    for (size_t i = 0; i < m->setting_count; ++i) {
        if (!v3d_valid_name_str(&m->settings[i].key) || !v3d_valid_settings(&m->settings[i].value)) {
            return v3d_fail(err_buf, err_cap, "Invalid V3D named settings");
        }
    }

    if (!V3D_UNIQUE_NAMES(m->instances, m->instance_count) ||
        !V3D_UNIQUE_NAMES(m->waters, m->water_count) ||
        !V3D_UNIQUE_NAMES(m->settings, m->setting_count) ||
        !v3d_check_names(m->meshes, m->mesh_count, sizeof(*m->meshes),
                         m->instances, m->instance_count, sizeof(*m->instances),
                         offsetof(v3d_str_instance_entry, value.mesh_name))) {
        return v3d_fail(err_buf, err_cap, "Duplicate scene key, invalid mesh reference or index allocation failure");
    }
    size_t ext_bytes = 0;
    for (size_t i = 0; i < m->extension_count; ++i) {
        const v3d_extension_entry* e = &m->extensions[i];
        if (e->tag == V3D_EXT_FLAG_END_TAG || (e->tag & V3D_EXT_FLAG_CRITICAL_BIT) ||
            !e->payload.size || !e->payload.data || e->payload.size > V3D_LIMIT_MAX_EXTENSION_BYTES ||
            ext_bytes > V3D_ARCHIVE_MAX_DIRECTORY_BYTES - 8u - e->payload.size)
            return v3d_fail(err_buf, err_cap, "Invalid V3D metadata extension");
        ext_bytes += 8u + e->payload.size;
        for (size_t j = 0; j < i; ++j)
            if (m->extensions[j].tag == e->tag)
                return v3d_fail(err_buf, err_cap, "Duplicate V3D metadata tag");
    }
    v3d_set_err(err_buf, err_cap, "");
    return true;
}

bool v3d_encode_model_metadata(const v3d_model_metadata* m, v3d_bytes* out,
                               char* err_buf, size_t err_cap) {
    if (!out) return v3d_fail(err_buf, err_cap, "Null output buffer");
    memset(out, 0, sizeof(*out));
    if (!v3d_validate_model_metadata(m, err_buf, err_cap)) return false;

    size_t ext_est = 0;
    for (size_t i = 0; i < m->extension_count; ++i) {
        ext_est += 8u + m->extensions[i].payload.size;
    }
    const size_t est = 128u + m->node_count * 112u + m->instance_count * 128u
                     + m->water_count * 96u + m->mesh_count * 96u + ext_est;

    v3d_writer w;
    w_init(&w, out, V3D_ARCHIVE_MAX_DIRECTORY_BYTES, est);
    const bool has_ext = (m->extension_count > 0);
    w_member_header(&w, V3D_MAGIC_METADATA, V3D_MEMBER_VERSION_METADATA,
                    has_ext ? V3D_MEMBER_FLAG_HAS_EXTENSIONS : V3D_MEMBER_FLAG_NONE);
    w_summary(&w, &m->summary);

    w_count(&w, m->node_count);
    for (size_t i = 0; i < m->node_count; ++i) {
        const v3d_node_transform* n = &m->nodes[i];
        w_i32(&w, n->node_index);
        w_i32(&w, n->parent_index);
        w_i32(&w, n->mesh_index);
        w_i32(&w, n->skin_index);
        w_str(&w, &n->name, V3D_MAX_NAME_BYTES);
        w_transform(&w, n->local_transform);
    }

    w_count(&w, m->instance_count);
    for (size_t i = 0; i < m->instance_count; ++i) {
        const v3d_str_instance_entry* kv = &m->instances[i];
        w_str(&w, &kv->key, V3D_MAX_NAME_BYTES);
        w_str(&w, &kv->value.mesh_name, V3D_MAX_NAME_BYTES);
        w_transform(&w, kv->value.world_transform);
        for (int c = 0; c < 3; ++c) w_i32(&w, kv->value.coarse_chunk[c]);
        for (int c = 0; c < 3; ++c) w_i32(&w, kv->value.fine_chunk[c]);
        w_u8(&w, kv->value.always_loaded ? 1u : 0u);
        w_zeros(&w, 3u);
    }

    w_count(&w, m->water_count);
    for (size_t i = 0; i < m->water_count; ++i) {
        w_str(&w, &m->waters[i].key, V3D_MAX_NAME_BYTES);
        w_transform(&w, m->waters[i].value.world_transform);
        w_f32(&w, m->waters[i].value.stream_radius);
    }

    w_count(&w, m->mesh_count);
    for (size_t i = 0; i < m->mesh_count; ++i) {
        w_str(&w, &m->meshes[i].key, V3D_MAX_NAME_BYTES);
        for (int l = 0; l < 4; ++l) w_i32(&w, m->meshes[i].value.lods[l]);
        w_dvec3(&w, m->meshes[i].value.extent);
        w_dvec3(&w, m->meshes[i].value.size);
        w_settings(&w, &m->meshes[i].value.settings);
    }

    w_count(&w, m->setting_count);
    for (size_t i = 0; i < m->setting_count; ++i) {
        w_str(&w, &m->settings[i].key, V3D_MAX_NAME_BYTES);
        w_settings(&w, &m->settings[i].value);
    }

    for (size_t i = 0; i < m->extension_count; ++i) {
        const v3d_extension_entry* entry = &m->extensions[i];
        w_extension(&w, entry->tag, entry->payload.data, entry->payload.size);
    }

    if (!w.ok) {
        v3d_free_bytes(out);
        return v3d_fail(err_buf, err_cap, "V3D metadata exceeded limits");
    }
    v3d_set_err(err_buf, err_cap, "");
    return true;
}

static bool v3d_meta_ext_cb(void* ctx, uint32_t tag, v3d_reader* ext) {
    v3d_model_metadata* m = (v3d_model_metadata*)ctx;
    if ((tag & V3D_EXT_FLAG_CRITICAL_BIT) != 0u) {
        return false;
    }
    const size_t rem = r_remaining(ext);
    if (!rem || !tag || rem > V3D_LIMIT_MAX_EXTENSION_BYTES || m->extension_count >= V3D_LIMIT_MAX_EXTENSIONS)
        return false;
    if (rem > 0u) {
        v3d_extension_entry* grown = (v3d_extension_entry*)realloc(
            m->extensions, (m->extension_count + 1u) * sizeof(v3d_extension_entry));
        if (!grown) return false;
        m->extensions = grown;
        v3d_extension_entry* entry = &m->extensions[m->extension_count];
        memset(entry, 0, sizeof(*entry));
        entry->tag = tag;
        entry->payload.data = (uint8_t*)malloc(rem);
        if (!entry->payload.data) return false;
        if (!r_raw(ext, entry->payload.data, rem) || r_remaining(ext) != 0u) {
            v3d_free_bytes(&entry->payload);
            return false;
        }
        entry->payload.size = rem;
        entry->payload.capacity = rem;
        m->extension_count++;
    }
    return true;
}

bool v3d_decode_model_metadata(const uint8_t* data, size_t size, v3d_model_metadata* out,
                               char* err_buf, size_t err_cap) {
    if (!out) return v3d_fail(err_buf, err_cap, "Null output metadata");
    memset(out, 0, sizeof(*out));
    if (size > V3D_ARCHIVE_MAX_DIRECTORY_BYTES) {
        return v3d_fail(err_buf, err_cap, "V3D metadata exceeds limit");
    }
    v3d_reader r;
    r_init(&r, data, size);
    v3d_member_header hdr;
    if (!r_member_header(&r, V3D_MAGIC_METADATA, V3D_MEMBER_VERSION_METADATA, V3D_MEMBER_FLAG_NONE, &hdr)) {
        return v3d_fail(err_buf, err_cap, "Invalid V3D metadata signature or version");
    }
    v3d_model_metadata m;
    memset(&m, 0, sizeof(m));
    m.summary = r_summary(&r);

    uint32_t count = r_count(&r, V3D_LIMIT_MAX_SCENE_NODES, 100u);
    if (!r.ok) { v3d_free_model_metadata(&m); return v3d_fail(err_buf, err_cap, "Truncated V3D node table"); }
    if (count > 0) {
        m.nodes = (v3d_node_transform*)calloc(count, sizeof(v3d_node_transform));
        if (!m.nodes) { v3d_free_model_metadata(&m); return v3d_fail(err_buf, err_cap, "Out of memory"); }
        m.node_count = count;
        for (uint32_t i = 0; i < count && r.ok; ++i) {
            m.nodes[i].node_index      = r_i32(&r);
            m.nodes[i].parent_index    = r_i32(&r);
            m.nodes[i].mesh_index      = r_i32(&r);
            m.nodes[i].skin_index      = r_i32(&r);
            m.nodes[i].name            = r_str(&r, V3D_MAX_NAME_BYTES);
            m.nodes[i].local_transform = r_transform(&r);
        }
    }

    count = r_count(&r, V3D_LIMIT_MAX_SCENE_INSTANCES, 116u);
    if (!r.ok) { v3d_free_model_metadata(&m); return v3d_fail(err_buf, err_cap, "Truncated V3D instance table"); }
    if (count > 0) {
        m.instances = (v3d_str_instance_entry*)calloc(count, sizeof(v3d_str_instance_entry));
        if (!m.instances) { v3d_free_model_metadata(&m); return v3d_fail(err_buf, err_cap, "Out of memory"); }
        m.instance_count = count;
        for (uint32_t i = 0; i < count && r.ok; ++i) {
            m.instances[i].key                   = r_str(&r, V3D_MAX_NAME_BYTES);
            m.instances[i].value.mesh_name       = r_str(&r, V3D_MAX_NAME_BYTES);
            m.instances[i].value.world_transform = r_transform(&r);
            for (int c = 0; c < 3; ++c) m.instances[i].value.coarse_chunk[c] = r_i32(&r);
            for (int c = 0; c < 3; ++c) m.instances[i].value.fine_chunk[c]   = r_i32(&r);
            m.instances[i].value.always_loaded   = r_bool(&r);
            r_expect_zeros(&r, 3u);
            if (!r.ok) { v3d_free_model_metadata(&m); return v3d_fail(err_buf, err_cap, "Invalid/duplicate V3D instance"); }
        }
    }

    count = r_count(&r, V3D_LIMIT_MAX_SCENE_INSTANCES, 88u);
    if (!r.ok) { v3d_free_model_metadata(&m); return v3d_fail(err_buf, err_cap, "Truncated V3D water table"); }
    if (count > 0) {
        m.waters = (v3d_str_water_entry*)calloc(count, sizeof(v3d_str_water_entry));
        if (!m.waters) { v3d_free_model_metadata(&m); return v3d_fail(err_buf, err_cap, "Out of memory"); }
        m.water_count = count;
        for (uint32_t i = 0; i < count && r.ok; ++i) {
            m.waters[i].key                   = r_str(&r, V3D_MAX_NAME_BYTES);
            m.waters[i].value.world_transform = r_transform(&r);
            m.waters[i].value.stream_radius   = r_f32(&r);
            if (!r.ok) { v3d_free_model_metadata(&m); return v3d_fail(err_buf, err_cap, "Duplicate V3D water instance"); }
        }
    }

    count = r_count(&r, V3D_LIMIT_MAX_SCENE_MESHES, 80u);
    if (!r.ok) { v3d_free_model_metadata(&m); return v3d_fail(err_buf, err_cap, "Truncated V3D scene mesh table"); }
    if (count > 0) {
        m.meshes = (v3d_str_scene_mesh_entry*)calloc(count, sizeof(v3d_str_scene_mesh_entry));
        if (!m.meshes) { v3d_free_model_metadata(&m); return v3d_fail(err_buf, err_cap, "Out of memory"); }
        m.mesh_count = count;
        for (uint32_t i = 0; i < count && r.ok; ++i) {
            m.meshes[i].key = r_str(&r, V3D_MAX_NAME_BYTES);
            for (int l = 0; l < 4; ++l) m.meshes[i].value.lods[l] = r_i32(&r);
            m.meshes[i].value.extent = r_dvec3(&r);
            m.meshes[i].value.size   = r_dvec3(&r);
            if (!r_settings(&r, &m.meshes[i].value.settings)) r.ok = false;
            if (!r.ok) { v3d_free_model_metadata(&m); return v3d_fail(err_buf, err_cap, "Invalid/duplicate V3D scene mesh"); }
        }
    }

    count = r_count(&r, V3D_LIMIT_MAX_SCENE_MESHES, 16u);
    if (!r.ok) { v3d_free_model_metadata(&m); return v3d_fail(err_buf, err_cap, "Truncated V3D settings table"); }
    if (count > 0) {
        m.settings = (v3d_str_settings_entry*)calloc(count, sizeof(v3d_str_settings_entry));
        if (!m.settings) { v3d_free_model_metadata(&m); return v3d_fail(err_buf, err_cap, "Out of memory"); }
        m.setting_count = count;
        for (uint32_t i = 0; i < count && r.ok; ++i) {
            m.settings[i].key = r_str(&r, V3D_MAX_NAME_BYTES);
            if (!r_settings(&r, &m.settings[i].value)) r.ok = false;
            if (!r.ok) { v3d_free_model_metadata(&m); return v3d_fail(err_buf, err_cap, "Invalid/duplicate V3D settings"); }
        }
    }

    if (!r_extensions(&r, &hdr, v3d_meta_ext_cb, &m)) {
        v3d_free_model_metadata(&m);
        return v3d_fail(err_buf, err_cap, "V3D metadata is truncated or has trailing bytes");
    }
    if (!v3d_validate_model_metadata(&m, err_buf, err_cap)) {
        v3d_free_model_metadata(&m);
        return false;
    }
    *out = m;
    v3d_set_err(err_buf, err_cap, "");
    return true;
}


static int v3d_guid_cmp_qsort(const void* pa, const void* pb) {
    const v3d_guid* a = (const v3d_guid*)pa;
    const v3d_guid* b = (const v3d_guid*)pb;
    for (int i = 0; i < 4; ++i) {
        if (a->v[i] < b->v[i]) return -1;
        if (a->v[i] > b->v[i]) return 1;
    }
    return 0;
}

bool v3d_validate_directory(const v3d_archive_directory* d, const v3d_archive_header* h,
                            char* err_buf, size_t err_cap) {
    if (!d || !h || h->revision != V3D_ARCHIVE_REVISION ||
        d->model_count != h->model_count ||
        d->model_count > V3D_LIMIT_MAX_ARCHIVE_MODELS ||
        (d->model_count > 0 && !d->models)) {
        return v3d_fail(err_buf, err_cap, "V3D directory header/model count mismatch");
    }
    v3d_guid* seen = NULL;
    size_t seen_n = 0;
    if (d->model_count > 0) {
        seen = (v3d_guid*)malloc(d->model_count * sizeof(v3d_guid));
        if (!seen) return v3d_fail(err_buf, err_cap, "Out of memory");
        for (size_t i = 0; i < d->model_count; ++i) {
            if (!v3d_valid_model_record(&d->models[i], h->directory_offset)) {
                free(seen);
                return v3d_fail(err_buf, err_cap, "Invalid V3D model directory record");
            }
            seen[seen_n++] = d->models[i].uuid;
        }
        qsort(seen, seen_n, sizeof(v3d_guid), v3d_guid_cmp_qsort);
        for (size_t i = 1; i < seen_n; ++i) {
            if (v3d_guid_eq(seen[i - 1], seen[i])) {
                free(seen);
                return v3d_fail(err_buf, err_cap, "Duplicate V3D directory UUID");
            }
        }
        free(seen);
    }
    const size_t n = v3d_count_root_intervals(d);
    if (n > 0) {
        v3d_interval* ivs = (v3d_interval*)malloc(n * sizeof(v3d_interval));
        if (!ivs) return v3d_fail(err_buf, err_cap, "Out of memory");
        const size_t filled = v3d_fill_root_intervals(d, ivs);
        const bool ok = v3d_disjoint_intervals(ivs, filled);
        free(ivs);
        if (!ok) return v3d_fail(err_buf, err_cap, "Overlapping or out-of-bounds V3D directory ranges");
    }
    v3d_set_err(err_buf, err_cap, "");
    return true;
}

bool v3d_encode_directory(const v3d_archive_directory* d, uint64_t revision, v3d_bytes* out,
                          char* err_buf, size_t err_cap) {
    if (!out) return v3d_fail(err_buf, err_cap, "Null output buffer");
    memset(out, 0, sizeof(*out));
    if (!d || d->model_count > V3D_LIMIT_MAX_ARCHIVE_MODELS) {
        return v3d_fail(err_buf, err_cap, "V3D directory counts exceed limits");
    }
    v3d_archive_header h;
    memset(&h, 0, sizeof(h));
    h.directory_offset = V3D_ARCHIVE_MAX_BYTES;
    h.revision         = revision;
    h.model_count      = (uint32_t)d->model_count;
    h.sound_count      = 0u;
    if (!v3d_validate_directory(d, &h, err_buf, err_cap)) return false;

    const size_t est = 64u + d->model_count * 320u;
    v3d_writer w;
    w_init(&w, out, V3D_ARCHIVE_MAX_DIRECTORY_BYTES, est);
    w_count(&w, d->model_count);
    for (size_t i = 0; i < d->model_count; ++i) w_model_record(&w, &d->models[i]);
    if (!w.ok) {
        v3d_free_bytes(out);
        return v3d_fail(err_buf, err_cap, "V3D directory exceeded limits");
    }
    v3d_set_err(err_buf, err_cap, "");
    return true;
}

bool v3d_decode_directory(const uint8_t* data, size_t size, const v3d_archive_header* h,
                          v3d_archive_directory* out, char* err_buf, size_t err_cap) {
    if (!out) return v3d_fail(err_buf, err_cap, "Null output directory");
    memset(out, 0, sizeof(*out));
    if (!data || !h || size > V3D_ARCHIVE_MAX_DIRECTORY_BYTES || size != h->directory_size) {
        return v3d_fail(err_buf, err_cap, "V3D directory data/size mismatch");
    }
    if (v3d_crc32(data, size) != h->directory_crc) {
        return v3d_fail(err_buf, err_cap, "V3D directory CRC mismatch");
    }
    v3d_reader r;
    r_init(&r, data, size);
    v3d_archive_directory d;
    memset(&d, 0, sizeof(d));
    const uint32_t count = r_count(&r, V3D_LIMIT_MAX_ARCHIVE_MODELS, 200u);
    if (!r.ok || count != h->model_count) {
        v3d_free_archive_directory(&d);
        return v3d_fail(err_buf, err_cap, "V3D directory model count mismatch");
    }
    if (count > 0) {
        d.models = (v3d_model_record*)calloc(count, sizeof(v3d_model_record));
        if (!d.models) { v3d_free_archive_directory(&d); return v3d_fail(err_buf, err_cap, "Out of memory"); }
        d.model_count = count;
        for (uint32_t i = 0; i < count; ++i) {
            if (!r_model_record(&r, &d.models[i])) {
                v3d_free_archive_directory(&d);
                return v3d_fail(err_buf, err_cap, "Truncated V3D model directory row");
            }
        }
    }
    const bool is_ext = (h->flags & V3D_ARCHIVE_FLAG_EXTENDED) != 0u;
    if ((!is_ext && !r_end(&r)) || !r.ok || !v3d_validate_directory(&d, h, err_buf, err_cap)) {
        v3d_free_archive_directory(&d);
        return false;
    }
    *out = d;
    v3d_set_err(err_buf, err_cap, "");
    return true;
}

/* ============================================================================
 * 7. Archive Reader & Writer (C11 Implementation)
 * ============================================================================ */

static int v3d_fseek64(FILE* f, uint64_t offset, int origin) {
#if defined(_WIN32)
    return _fseeki64(f, (int64_t)offset, origin);
#else
    return fseek(f, (long)offset, origin);
#endif
}

#if defined(_WIN32)
static int64_t v3d_ftell64(FILE* f) {
    return (int64_t)_ftelli64(f);
}
#endif

typedef struct v3d_file_source {
    char* path;
#if !defined(_WIN32)
    int fd;
#endif
    uint64_t size;
    uint8_t snapshot[V3D_ARCHIVE_HEADER_BYTES];
} v3d_file_source;

static void v3d_file_source_destroy(v3d_file_source* fs) {
    if (!fs) return;
#if !defined(_WIN32)
    if (fs->fd >= 0) {
        close(fs->fd);
        fs->fd = -1;
    }
#endif
    free(fs->path);
    free(fs);
}

#if !defined(_WIN32)
static bool v3d_pread_all(int fd, uint8_t* dst, size_t count, uint64_t offset) {
    size_t done = 0u;
    while (done < count) {
        const ssize_t n = pread(fd, dst + done, count - done, (off_t)(offset + (uint64_t)done));
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        done += (size_t)n;
    }
    return true;
}
#endif

static bool v3d_file_source_read_at(void* user_data, uint64_t offset, uint8_t* dst, size_t count) {
    const v3d_file_source* fs = (const v3d_file_source*)user_data;
    if (!fs || offset > fs->size || count > fs->size - offset) return false;
#if !defined(_WIN32)
    if (fs->fd < 0) return false;
    struct stat st;
    if (fstat(fs->fd, &st) != 0 || st.st_size < 0 || (uint64_t)st.st_size != fs->size) return false;
    uint8_t current[V3D_ARCHIVE_HEADER_BYTES];
    if (!v3d_pread_all(fs->fd, current, sizeof(current), 0u) ||
        memcmp(current, fs->snapshot, sizeof(current)) != 0) {
        return false;
    }
    if (offset == 0u && count == sizeof(current)) {
        memcpy(dst, current, count);
        return true;
    }
    return (count == 0u) || v3d_pread_all(fs->fd, dst, count, offset);
#else
    if (!fs->path) return false;
    FILE* f = fopen(fs->path, "rb");
    if (!f) return false;
    if (v3d_fseek64(f, 0, SEEK_END) != 0) { fclose(f); return false; }
    const int64_t sz = v3d_ftell64(f);
    if (sz < 0 || (uint64_t)sz != fs->size) { fclose(f); return false; }
    uint8_t current[V3D_ARCHIVE_HEADER_BYTES];
    if (v3d_fseek64(f, 0, SEEK_SET) != 0 ||
        fread(current, 1u, sizeof(current), f) != sizeof(current) ||
        memcmp(current, fs->snapshot, sizeof(current)) != 0) {
        fclose(f);
        return false;
    }
    if (offset == 0u && count == sizeof(current)) {
        memcpy(dst, current, count);
        fclose(f);
        return true;
    }
    if (v3d_fseek64(f, offset, SEEK_SET) != 0) { fclose(f); return false; }
    const bool ok = (count == 0u) || (fread(dst, 1u, count, f) == count);
    fclose(f);
    return ok;
#endif
}

static size_t v3d_hash_guid(v3d_guid id) {
    uint64_t h = ((uint64_t)id.v[0] << 32) | (uint64_t)id.v[1];
    h ^= (((uint64_t)id.v[2] << 32) | (uint64_t)id.v[3]) * 0x9e3779b97f4a7c15ull;
    h ^= h >> 30;
    h *= 0xbf58476d1ce4e5b9ull;
    h ^= h >> 27;
    h *= 0x94d049bb133111ebull;
    h ^= h >> 31;
    return (size_t)h;
}

static size_t v3d_hash_bytes(const char* data, size_t len) {
    uint64_t h = 14695981039346656037ull;
    for (size_t i = 0; i < len; ++i) {
        h ^= (uint8_t)data[i];
        h *= 1099511628211ull;
    }
    return (size_t)h;
}

static size_t v3d_next_pow2(size_t n) {
    size_t cap = 16u;
    while (cap < n && cap <= SIZE_MAX / 2u) cap <<= 1u;
    return cap;
}

struct v3d_archive_reader {
    v3d_read_at_fn read_fn;
    void* read_user_data;
    v3d_file_source* owned_file_source;
    v3d_decompress_fn decompress_fn;
    void* decompress_user_data;
    v3d_archive_limits limits;
    v3d_archive_header header;
    v3d_archive_directory directory;
    size_t* model_hash; /* 1-based indices into directory.models, 0 = empty */
    size_t model_hash_mask;
    size_t sound_hash_mask;
};

v3d_archive_reader* v3d_archive_reader_create(void) {
    return (v3d_archive_reader*)calloc(1u, sizeof(v3d_archive_reader));
}

void v3d_archive_reader_close(v3d_archive_reader* reader) {
    if (!reader) return;
    if (reader->owned_file_source) {
        v3d_file_source_destroy(reader->owned_file_source);
        reader->owned_file_source = NULL;
    }
    free(reader->model_hash);
    reader->model_hash = NULL;
    reader->model_hash_mask = 0u;
    reader->sound_hash_mask = 0u;
    v3d_free_archive_directory(&reader->directory);
    memset(&reader->header, 0, sizeof(reader->header));
    reader->read_fn = NULL;
    reader->read_user_data = NULL;
    reader->decompress_fn = NULL;
    reader->decompress_user_data = NULL;
}

void v3d_archive_reader_destroy(v3d_archive_reader* reader) {
    if (!reader) return;
    v3d_archive_reader_close(reader);
    free(reader);
}

bool v3d_archive_reader_is_open(const v3d_archive_reader* reader) {
    return reader && reader->read_fn != NULL;
}

const v3d_archive_header* v3d_archive_reader_header(const v3d_archive_reader* reader) {
    return reader ? &reader->header : NULL;
}

const v3d_archive_directory* v3d_archive_reader_directory(const v3d_archive_reader* reader) {
    return reader ? &reader->directory : NULL;
}

static bool v3d_archive_reader_open_internal(v3d_archive_reader* reader,
                                             v3d_read_at_fn read_fn, void* read_user_data,
                                             v3d_file_source* owned_fs,
                                             uint64_t file_size,
                                             v3d_decompress_fn decompress_fn, void* decompress_user_data,
                                             const v3d_archive_limits* limits,
                                             char* err_buf, size_t err_cap) {
    if (!reader) return v3d_fail(err_buf, err_cap, "Null archive reader");
    v3d_archive_reader_close(reader);
    if (!read_fn) {
        v3d_file_source_destroy(owned_fs);
        return v3d_fail(err_buf, err_cap, "V3D requires a read_at callback");
    }
    v3d_archive_limits lim;
    if (limits) {
        lim = *limits;
    } else {
        lim.directory_bytes = V3D_ARCHIVE_MAX_DIRECTORY_BYTES;
        lim.member_bytes = V3D_MAX_MEMBER_BYTES;
    }
    uint8_t raw[V3D_ARCHIVE_HEADER_BYTES];
    v3d_archive_header h;
    if (!read_fn(read_user_data, 0u, raw, sizeof(raw))) {
        v3d_file_source_destroy(owned_fs);
        return v3d_fail(err_buf, err_cap, "Cannot read V3D header");
    }
    if (!v3d_decode_header(raw, sizeof(raw), file_size, &h, err_buf, err_cap)) {
        v3d_file_source_destroy(owned_fs);
        return false;
    }
    if (h.directory_size > lim.directory_bytes || h.directory_size > (uint64_t)SIZE_MAX) {
        v3d_file_source_destroy(owned_fs);
        return v3d_fail(err_buf, err_cap, "V3D directory exceeds configured memory limit");
    }
    uint8_t* dir_buf = (uint8_t*)malloc((size_t)h.directory_size);
    if (!dir_buf) {
        v3d_file_source_destroy(owned_fs);
        return v3d_fail(err_buf, err_cap, "Out of memory reading V3D directory");
    }
    if (!read_fn(read_user_data, h.directory_offset, dir_buf, (size_t)h.directory_size)) {
        free(dir_buf);
        v3d_file_source_destroy(owned_fs);
        return v3d_fail(err_buf, err_cap, "Cannot read V3D directory");
    }
    v3d_archive_directory d;
    const bool ok = v3d_decode_directory(dir_buf, (size_t)h.directory_size, &h, &d, err_buf, err_cap);
    free(dir_buf);
    if (!ok) {
        v3d_file_source_destroy(owned_fs);
        return false;
    }
    reader->read_fn = read_fn;
    reader->read_user_data = read_user_data;
    reader->owned_file_source = owned_fs;
    reader->decompress_fn = decompress_fn;
    reader->decompress_user_data = decompress_user_data;
    reader->limits = lim;
    reader->header = h;
    reader->directory = d;
    if (d.model_count > 8u && d.model_count <= SIZE_MAX / 4u) {
        const size_t cap = v3d_next_pow2(d.model_count * 2u);
        size_t* tbl = (size_t*)calloc(cap, sizeof(size_t));
        if (tbl) {
            const size_t mask = cap - 1u;
            for (size_t i = 0; i < d.model_count; ++i) {
                size_t slot = v3d_hash_guid(d.models[i].uuid) & mask;
                while (tbl[slot] != 0u) slot = (slot + 1u) & mask;
                tbl[slot] = i + 1u;
            }
            reader->model_hash = tbl;
            reader->model_hash_mask = mask;
        }
    }
    v3d_set_err(err_buf, err_cap, "");
    return true;
}

bool v3d_archive_reader_open(v3d_archive_reader* reader,
                             v3d_read_at_fn read_fn, void* read_user_data,
                             uint64_t file_size,
                             v3d_decompress_fn decompress_fn, void* decompress_user_data,
                             const v3d_archive_limits* limits,
                             char* err_buf, size_t err_cap) {
    return v3d_archive_reader_open_internal(reader, read_fn, read_user_data, NULL, file_size,
                                            decompress_fn, decompress_user_data, limits, err_buf, err_cap);
}

bool v3d_archive_reader_open_file(v3d_archive_reader* reader,
                                  const char* path,
                                  v3d_decompress_fn decompress_fn, void* decompress_user_data,
                                  const v3d_archive_limits* limits,
                                  char* err_buf, size_t err_cap) {
    if (!reader || !path || !path[0]) return v3d_fail(err_buf, err_cap, "Cannot open V3D file");
    v3d_archive_reader_close(reader);
    v3d_file_source* fs = (v3d_file_source*)calloc(1u, sizeof(v3d_file_source));
    if (!fs) return v3d_fail(err_buf, err_cap, "Out of memory");
#if !defined(_WIN32)
    fs->fd = open(path, O_RDONLY);
    if (fs->fd < 0) { free(fs); return v3d_fail(err_buf, err_cap, "Cannot open V3D file"); }
    struct stat st;
    if (fstat(fs->fd, &st) != 0 || st.st_size < 0) {
        v3d_file_source_destroy(fs);
        return v3d_fail(err_buf, err_cap, "Cannot determine V3D file size");
    }
    const uint64_t size = (uint64_t)st.st_size;
    if (!v3d_pread_all(fs->fd, fs->snapshot, sizeof(fs->snapshot), 0u)) {
        v3d_file_source_destroy(fs);
        return v3d_fail(err_buf, err_cap, "Cannot read V3D header");
    }
#else
    FILE* f = fopen(path, "rb");
    if (!f) { free(fs); return v3d_fail(err_buf, err_cap, "Cannot open V3D file"); }
    if (v3d_fseek64(f, 0, SEEK_END) != 0) { fclose(f); free(fs); return v3d_fail(err_buf, err_cap, "Cannot determine V3D file size"); }
    const int64_t end = v3d_ftell64(f);
    if (end < 0) { fclose(f); free(fs); return v3d_fail(err_buf, err_cap, "Cannot determine V3D file size"); }
    const uint64_t size = (uint64_t)end;
    if (v3d_fseek64(f, 0, SEEK_SET) != 0 ||
        fread(fs->snapshot, 1u, sizeof(fs->snapshot), f) != sizeof(fs->snapshot)) {
        fclose(f);
        free(fs);
        return v3d_fail(err_buf, err_cap, "Cannot read V3D header");
    }
    fclose(f);
#endif
    const size_t plen = strlen(path);
    fs->path = (char*)malloc(plen + 1u);
    if (!fs->path) { v3d_file_source_destroy(fs); return v3d_fail(err_buf, err_cap, "Out of memory"); }
    memcpy(fs->path, path, plen + 1u);
    fs->size = size;
    return v3d_archive_reader_open_internal(reader, v3d_file_source_read_at, fs, fs, size,
                                            decompress_fn, decompress_user_data, limits, err_buf, err_cap);
}

const v3d_model_record* v3d_archive_reader_find_model(const v3d_archive_reader* reader, v3d_guid id) {
    if (!reader || reader->directory.model_count == 0u) return NULL;
    if (reader->model_hash) {
        size_t slot = v3d_hash_guid(id) & reader->model_hash_mask;
        for (;;) {
            const size_t entry = reader->model_hash[slot];
            if (entry == 0u) return NULL;
            const v3d_model_record* rec = &reader->directory.models[entry - 1u];
            if (v3d_guid_eq(rec->uuid, id)) return rec;
            slot = (slot + 1u) & reader->model_hash_mask;
        }
    }
    for (size_t i = 0; i < reader->directory.model_count; ++i) {
        if (v3d_guid_eq(reader->directory.models[i].uuid, id)) return &reader->directory.models[i];
    }
    return NULL;
}


bool v3d_archive_reader_read_member(const v3d_archive_reader* reader,
                                    const v3d_range* member,
                                    v3d_bytes* out,
                                    char* err_buf, size_t err_cap) {
    if (!out) return v3d_fail(err_buf, err_cap, "Null output buffer");
    memset(out, 0, sizeof(*out));
    if (!reader || !reader->read_fn) return v3d_fail(err_buf, err_cap, "V3D archive is not open");
    if (!member) return v3d_fail(err_buf, err_cap, "Null member range");
    const uint64_t limit = (reader->limits.member_bytes < V3D_MAX_MEMBER_BYTES)
                           ? reader->limits.member_bytes : V3D_MAX_MEMBER_BYTES;
    if (!v3d_valid_range(member, reader->header.directory_offset, limit) ||
        member->uncompressed_size > (uint64_t)SIZE_MAX) {
        return v3d_fail(err_buf, err_cap, "Invalid V3D member or configured memory limit exceeded");
    }
    if (member->codec == 1u && !reader->decompress_fn) {
        return v3d_fail(err_buf, err_cap, "V3D zlib member requires a decompressor callback");
    }
    if (member->codec == 0u) {
        if (member->stored_size > 0) {
            out->data = (uint8_t*)malloc((size_t)member->stored_size);
            if (!out->data) return v3d_fail(err_buf, err_cap, "Out of memory");
            if (!reader->read_fn(reader->read_user_data, member->offset, out->data, (size_t)member->stored_size)) {
                v3d_free_bytes(out);
                return v3d_fail(err_buf, err_cap, "Cannot read V3D member");
            }
            out->size = (size_t)member->stored_size;
            out->capacity = (size_t)member->stored_size;
        }
    } else {
        uint8_t* compressed = (uint8_t*)malloc((size_t)member->stored_size);
        if (!compressed) return v3d_fail(err_buf, err_cap, "Out of memory");
        if (!reader->read_fn(reader->read_user_data, member->offset, compressed, (size_t)member->stored_size)) {
            free(compressed);
            return v3d_fail(err_buf, err_cap, "Cannot read V3D member");
        }
        out->data = (uint8_t*)malloc((size_t)member->uncompressed_size);
        if (!out->data) {
            free(compressed);
            return v3d_fail(err_buf, err_cap, "Out of memory");
        }
        v3d_set_err(err_buf, err_cap, "");
        const bool ok = reader->decompress_fn(reader->decompress_user_data,
                                              compressed, (size_t)member->stored_size,
                                              out->data, (size_t)member->uncompressed_size,
                                              err_buf, err_cap);
        free(compressed);
        if (!ok) {
            v3d_free_bytes(out);
            if (!err_buf || err_cap == 0 || err_buf[0] == '\0') {
                v3d_set_err(err_buf, err_cap, "V3D zlib decompression failed");
            }
            return false;
        }
        out->size = (size_t)member->uncompressed_size;
        out->capacity = (size_t)member->uncompressed_size;
    }
    if (v3d_crc32(out->data, out->size) != member->crc) {
        v3d_free_bytes(out);
        return v3d_fail(err_buf, err_cap, "V3D member CRC mismatch");
    }
    v3d_set_err(err_buf, err_cap, "");
    return true;
}


bool v3d_archive_reader_read_metadata(const v3d_archive_reader* reader,
                                      const v3d_model_record* model,
                                      v3d_model_metadata* out,
                                      char* err_buf, size_t err_cap) {
    if (!model || !out) return v3d_fail(err_buf, err_cap, "Null model or metadata output");
    memset(out, 0, sizeof(*out));
    v3d_bytes raw;
    if (!v3d_archive_reader_read_member(reader, &model->metadata_range, &raw, err_buf, err_cap)) return false;
    v3d_model_metadata m;
    const bool ok = v3d_decode_model_metadata(raw.data, raw.size, &m, err_buf, err_cap);
    v3d_free_bytes(&raw);
    if (!ok) return false;

    const v3d_model_summary* a = &m.summary;
    const v3d_model_summary* b = &model->summary;
    if (a->source_node_count != b->source_node_count || a->source_mesh_count != b->source_mesh_count ||
        a->source_material_count != b->source_material_count || a->source_texture_count != b->source_texture_count ||
        a->center.x != b->center.x || a->center.y != b->center.y || a->center.z != b->center.z ||
        a->size.x != b->size.x || a->size.y != b->size.y || a->size.z != b->size.z) {
        v3d_free_model_metadata(&m);
        return v3d_fail(err_buf, err_cap, "V3D metadata summary disagrees with directory");
    }
    *out = m;
    v3d_set_err(err_buf, err_cap, "");
    return true;
}

static bool v3d_validate_manifest_range_set(const v3d_i32_range_entry* entries, size_t count,
                                            bool contiguous, const char* prefix, size_t prefix_len,
                                            uint64_t dir_offset,
                                            const v3d_str** seen_names, size_t* seen_count,
                                            v3d_interval* intervals, size_t* interval_count) {
    int32_t expected = 0;
    for (size_t i = 0; i < count; ++i) {
        const v3d_range* r = &entries[i].value;
        if (entries[i].key < 0 || (contiguous && entries[i].key != expected++) ||
            r->name.size < prefix_len || !r->name.data ||
            memcmp(r->name.data, prefix, prefix_len) != 0 ||
            !v3d_suffix(r->name.data, r->name.size, ".dat", 4u) ||
            !v3d_valid_range(r, dir_offset, V3D_MAX_MEMBER_BYTES)) {
            return false;
        }
        seen_names[(*seen_count)++] = &r->name;
        intervals[*interval_count].offset = r->offset;
        intervals[*interval_count].size   = r->stored_size;
        (*interval_count)++;
    }
    return true;
}

bool v3d_archive_reader_read_manifest(const v3d_archive_reader* reader,
                                      const v3d_model_record* model,
                                      v3d_manifest* out,
                                      char* err_buf, size_t err_cap) {
    if (!reader || !model || !out) return v3d_fail(err_buf, err_cap, "Null reader, model, or manifest output");
    memset(out, 0, sizeof(*out));
    v3d_bytes raw;
    if (!v3d_archive_reader_read_member(reader, &model->manifest_range, &raw, err_buf, err_cap)) return false;
    v3d_manifest m;
    const bool dec_ok = v3d_decode_manifest(raw.data, raw.size, &m, err_buf, err_cap);
    v3d_free_bytes(&raw);
    if (!dec_ok) return false;

    if (m.mesh_range_count != (size_t)model->summary.source_mesh_count ||
        m.material_range_count != (size_t)model->summary.source_material_count ||
        m.texture_range_count != (size_t)model->summary.source_texture_count ||
        m.mesh_name_count != m.mesh_range_count ||
        m.skin_range_count > V3D_LIMIT_MAX_BONES) {
        v3d_free_manifest(&m);
        return v3d_fail(err_buf, err_cap, "V3D manifest counts disagree with summary");
    }

    const size_t root_n = v3d_count_root_intervals(&reader->directory);
    const size_t man_n = m.mesh_range_count + m.skin_range_count + m.material_range_count
                       + m.texture_range_count + m.animation_range_count;
    const size_t total_iv = root_n + man_n;
    v3d_interval* intervals = total_iv ? (v3d_interval*)v3d_malloc_array(total_iv, sizeof(v3d_interval)) : NULL;
    const v3d_str** seen = man_n ? (const v3d_str**)v3d_malloc_array(man_n, sizeof(const v3d_str*)) : NULL;
    if ((total_iv && !intervals) || (man_n && !seen)) {
        free(intervals); free(seen); v3d_free_manifest(&m);
        return v3d_fail(err_buf, err_cap, "Out of memory");
    }
    size_t interval_count = v3d_fill_root_intervals(&reader->directory, intervals);
    size_t seen_count = 0;

    char digits[33];
    v3d_guid_digits(model->uuid, digits);
    char prefix[48];
    const int plen_i = snprintf(prefix, sizeof(prefix), "models/%s/", digits);
    const size_t prefix_len = (plen_i > 0) ? (size_t)plen_i : 0u;

    const bool ranges_ok =
        v3d_validate_manifest_range_set(m.mesh_ranges, m.mesh_range_count, true, prefix, prefix_len,
                                        reader->header.directory_offset, seen, &seen_count, intervals, &interval_count) &&
        v3d_validate_manifest_range_set(m.skin_ranges, m.skin_range_count, false, prefix, prefix_len,
                                        reader->header.directory_offset, seen, &seen_count, intervals, &interval_count) &&
        v3d_validate_manifest_range_set(m.material_ranges, m.material_range_count, true, prefix, prefix_len,
                                        reader->header.directory_offset, seen, &seen_count, intervals, &interval_count) &&
        v3d_validate_manifest_range_set(m.texture_ranges, m.texture_range_count, true, prefix, prefix_len,
                                        reader->header.directory_offset, seen, &seen_count, intervals, &interval_count) &&
        v3d_validate_manifest_range_set(m.animation_ranges, m.animation_range_count, true, prefix, prefix_len,
                                        reader->header.directory_offset, seen, &seen_count, intervals, &interval_count) &&
        v3d_sort_unique_names(seen, seen_count) && v3d_disjoint_intervals(intervals, interval_count);
    free(intervals);
    free(seen);
    if (!ranges_ok) {
        v3d_free_manifest(&m);
        return v3d_fail(err_buf, err_cap, "Invalid/overlapping V3D manifest ranges");
    }
    for (size_t i = 0; i < m.mesh_name_count; ++i) {
        // Mesh range keys were verified contiguous above.
        if ((size_t)m.mesh_names[i].key >= m.mesh_range_count) {
            v3d_free_manifest(&m);
            return v3d_fail(err_buf, err_cap, "Invalid V3D manifest mesh name");
        }
    }
    *out = m;
    v3d_set_err(err_buf, err_cap, "");
    return true;
}

/* Archive Writer */

struct v3d_archive_writer {
    FILE* file;
    uint64_t offset;
    bool finished;
    v3d_range* written;
    size_t written_count;
    size_t written_cap;
    size_t* name_hash; /* 1-based indices into written, 0 = empty */
    size_t name_hash_cap;
};

static void v3d_archive_writer_reset(v3d_archive_writer* w) {
    if (!w) return;
    if (w->file) { fclose(w->file); w->file = NULL; }
    for (size_t i = 0; i < w->written_count; ++i) v3d_free_range(&w->written[i]);
    free(w->written);
    free(w->name_hash);
    w->written = NULL;
    w->written_count = 0;
    w->written_cap = 0;
    w->name_hash = NULL;
    w->name_hash_cap = 0;
    w->offset = 0;
    w->finished = false;
}

static bool v3d_archive_writer_rehash(v3d_archive_writer* w, size_t min_entries) {
    if (min_entries > SIZE_MAX / 4u) return false;
    const size_t new_cap = v3d_next_pow2(min_entries * 2u);
    size_t* tbl = (size_t*)calloc(new_cap, sizeof(size_t));
    if (!tbl) return false;
    const size_t mask = new_cap - 1u;
    for (size_t i = 0; i < w->written_count; ++i) {
        size_t slot = v3d_hash_bytes(w->written[i].name.data, w->written[i].name.size) & mask;
        while (tbl[slot] != 0u) slot = (slot + 1u) & mask;
        tbl[slot] = i + 1u;
    }
    free(w->name_hash);
    w->name_hash = tbl;
    w->name_hash_cap = new_cap;
    return true;
}

v3d_archive_writer* v3d_archive_writer_create(void) {
    return (v3d_archive_writer*)calloc(1u, sizeof(v3d_archive_writer));
}

void v3d_archive_writer_destroy(v3d_archive_writer* writer) {
    if (!writer) return;
    v3d_archive_writer_reset(writer);
    free(writer);
}

static bool v3d_archive_writer_pad(v3d_archive_writer* w, char* err_buf, size_t err_cap) {
    const uint64_t aligned = ((w->offset + V3D_ARCHIVE_ALIGNMENT - 1u) / V3D_ARCHIVE_ALIGNMENT) * V3D_ARCHIVE_ALIGNMENT;
    if (aligned > V3D_ARCHIVE_MAX_BYTES) return v3d_fail(err_buf, err_cap, "V3D archive size limit exceeded");
    const size_t count = (size_t)(aligned - w->offset);
    static const uint8_t zeros[V3D_ARCHIVE_ALIGNMENT] = {0};
    if (count > 0 && fwrite(zeros, 1u, count, w->file) != count) {
        return v3d_fail(err_buf, err_cap, "Cannot write V3D padding");
    }
    w->offset = aligned;
    return true;
}

bool v3d_archive_writer_open_file(v3d_archive_writer* writer, const char* path,
                                  char* err_buf, size_t err_cap) {
    if (!writer || !path || !path[0]) return v3d_fail(err_buf, err_cap, "Cannot create V3D file");
    v3d_archive_writer_reset(writer);
    writer->file = fopen(path, "wb");
    if (!writer->file) return v3d_fail(err_buf, err_cap, "Cannot create V3D file");
    static const uint8_t zeros[V3D_ARCHIVE_HEADER_BYTES] = {0};
    if (fwrite(zeros, 1u, sizeof(zeros), writer->file) != sizeof(zeros)) {
        v3d_archive_writer_reset(writer);
        return v3d_fail(err_buf, err_cap, "Cannot reserve V3D header");
    }
    writer->offset = V3D_ARCHIVE_HEADER_BYTES;
    v3d_set_err(err_buf, err_cap, "");
    return true;
}

static const v3d_range* v3d_archive_writer_find(const v3d_archive_writer* w, const char* name, size_t len) {
    if (!w || w->written_count == 0u || (len > 0u && !name)) return NULL;
    if (w->name_hash && w->name_hash_cap > 0u) {
        const size_t mask = w->name_hash_cap - 1u;
        size_t slot = v3d_hash_bytes(name, len) & mask;
        for (;;) {
            const size_t entry = w->name_hash[slot];
            if (entry == 0u) return NULL;
            const v3d_range* r = &w->written[entry - 1u];
            if (r->name.size == len && (len == 0u || memcmp(r->name.data, name, len) == 0)) {
                return r;
            }
            slot = (slot + 1u) & mask;
        }
    }
    for (size_t i = 0; i < w->written_count; ++i) {
        if (w->written[i].name.size == len &&
            (len == 0u || memcmp(w->written[i].name.data, name, len) == 0)) {
            return &w->written[i];
        }
    }
    return NULL;
}

bool v3d_archive_writer_add_member(v3d_archive_writer* writer,
                                   const char* name,
                                   const uint8_t* data, size_t data_size,
                                   v3d_range* out,
                                   char* err_buf, size_t err_cap) {
    if (out) memset(out, 0, sizeof(*out));
    const size_t nlen = name ? strlen(name) : 0u;
    if (!writer || !writer->file || writer->finished || !name ||
        !v3d_safe_member_name(name, nlen) ||
        !data || data_size == 0 || data_size > V3D_MAX_MEMBER_BYTES ||
        v3d_archive_writer_find(writer, name, nlen) != NULL ||
        !v3d_suffix(name, nlen, ".dat", 4u)) {
        return v3d_fail(err_buf, err_cap, "Invalid/duplicate V3D member or inactive writer");
    }
    /* Pre-allocate metadata & hash capacity before writing bytes so OOM leaves file/state consistent. */
    if (writer->written_count == writer->written_cap) {
        if (writer->written_cap > SIZE_MAX / 2u) {
            return v3d_fail(err_buf, err_cap, "Out of memory");
        }
        const size_t new_cap = writer->written_cap ? writer->written_cap * 2u : 16u;
        size_t alloc_bytes = 0u;
        if (v3d_mul_overflow(new_cap, sizeof(v3d_range), &alloc_bytes)) {
            return v3d_fail(err_buf, err_cap, "Out of memory");
        }
        v3d_range* next = (v3d_range*)realloc(writer->written, alloc_bytes);
        if (!next) {
            return v3d_fail(err_buf, err_cap, "Out of memory");
        }
        writer->written = next;
        writer->written_cap = new_cap;
    }
    if ((writer->written_count + 1u) * 2u >= writer->name_hash_cap) {
        if (!v3d_archive_writer_rehash(writer, writer->written_count + 1u)) {
            return v3d_fail(err_buf, err_cap, "Out of memory");
        }
    }
    v3d_range member;
    memset(&member, 0, sizeof(member));
    if (!v3d_str_dup(&member.name, name, nlen)) {
        return v3d_fail(err_buf, err_cap, "Out of memory");
    }
    if (!v3d_archive_writer_pad(writer, err_buf, err_cap)) {
        v3d_free_range(&member);
        return false;
    }
    if ((uint64_t)data_size > V3D_ARCHIVE_MAX_BYTES - writer->offset) {
        v3d_free_range(&member);
        return v3d_fail(err_buf, err_cap, "V3D archive size limit exceeded");
    }
    if (fwrite(data, 1u, data_size, writer->file) != data_size) {
        v3d_free_range(&member);
        return v3d_fail(err_buf, err_cap, "Cannot write V3D member");
    }

    member.offset            = writer->offset;
    member.stored_size       = data_size;
    member.uncompressed_size = data_size;
    member.crc               = v3d_crc32(data, data_size);
    member.codec             = 0u;
    writer->offset += data_size;

    const size_t idx = writer->written_count++;
    writer->written[idx] = member;
    if (writer->name_hash && writer->name_hash_cap > 0u) {
        const size_t mask = writer->name_hash_cap - 1u;
        size_t slot = v3d_hash_bytes(member.name.data, member.name.size) & mask;
        while (writer->name_hash[slot] != 0u) slot = (slot + 1u) & mask;
        writer->name_hash[slot] = idx + 1u;
    }

    if (out) {
        *out = member;
        out->name.data = NULL;
        out->name.size = 0;
        if (!v3d_str_dup(&out->name, name, nlen)) {
            return v3d_fail(err_buf, err_cap, "Out of memory");
        }
    }
    v3d_set_err(err_buf, err_cap, "");
    return true;
}


static bool v3d_check_written_range(const v3d_archive_writer* w, const v3d_range* r,
                                    char* err_buf, size_t err_cap) {
    const v3d_range* v = v3d_archive_writer_find(w, r->name.data, r->name.size);
    if (!v) return v3d_fail(err_buf, err_cap, "V3D directory references unwritten member");
    if (r->offset != v->offset || r->stored_size != v->stored_size ||
        r->uncompressed_size != v->uncompressed_size || r->crc != v->crc || r->codec != v->codec) {
        return v3d_fail(err_buf, err_cap, "V3D directory range differs from written member");
    }
    return true;
}

bool v3d_archive_writer_finish(v3d_archive_writer* writer,
                               const v3d_archive_directory* directory,
                               v3d_guid build_id,
                               char* err_buf, size_t err_cap) {
    if (!writer || !writer->file || writer->finished) {
        return v3d_fail(err_buf, err_cap, "V3D writer is not active");
    }
    if (!directory) return v3d_fail(err_buf, err_cap, "Null V3D directory");
    if (!v3d_archive_writer_pad(writer, err_buf, err_cap)) return false;

    v3d_archive_header h;
    memset(&h, 0, sizeof(h));
    h.revision         = V3D_ARCHIVE_REVISION;
    h.directory_offset = writer->offset;
    h.build_id         = build_id;
    if (directory->model_count > V3D_LIMIT_MAX_ARCHIVE_MODELS) {
        return v3d_fail(err_buf, err_cap, "V3D directory counts exceed limits");
    }
    h.model_count = (uint32_t)directory->model_count;
    h.sound_count = 0u;
    if (!v3d_validate_directory(directory, &h, err_buf, err_cap)) return false;

    for (size_t i = 0; i < directory->model_count; ++i) {
        if ((directory->models[i].definition_range.stored_size > 0 &&
             !v3d_check_written_range(writer, &directory->models[i].definition_range, err_buf, err_cap)) ||
            !v3d_check_written_range(writer, &directory->models[i].metadata_range, err_buf, err_cap) ||
            !v3d_check_written_range(writer, &directory->models[i].manifest_range, err_buf, err_cap)) {
            return false;
        }
    }

    v3d_bytes dir_data;
    if (!v3d_encode_directory(directory, V3D_ARCHIVE_REVISION, &dir_data, err_buf, err_cap)) return false;
    if ((uint64_t)dir_data.size > V3D_ARCHIVE_MAX_BYTES - writer->offset) {
        v3d_free_bytes(&dir_data);
        return v3d_fail(err_buf, err_cap, "V3D archive size limit exceeded");
    }
    h.directory_size = dir_data.size;
    h.directory_crc  = v3d_crc32(dir_data.data, dir_data.size);

    v3d_bytes hdr_data;
    if (!v3d_encode_header(&h, &hdr_data, err_buf, err_cap)) {
        v3d_free_bytes(&dir_data);
        return false;
    }
    const bool write_ok =
        (fwrite(dir_data.data, 1u, dir_data.size, writer->file) == dir_data.size) &&
        (v3d_fseek64(writer->file, 0u, SEEK_SET) == 0) &&
        (fwrite(hdr_data.data, 1u, hdr_data.size, writer->file) == hdr_data.size) &&
        (fflush(writer->file) == 0);
    v3d_free_bytes(&dir_data);
    v3d_free_bytes(&hdr_data);
    if (!write_ok) return v3d_fail(err_buf, err_cap, "Cannot finalize V3D file");
    if (fclose(writer->file) != 0) {
        writer->file = NULL;
        return v3d_fail(err_buf, err_cap, "Cannot close V3D file");
    }
    writer->file = NULL;
    writer->finished = true;
    v3d_set_err(err_buf, err_cap, "");
    return true;
}

/* ============================================================================
 * 8. Software Texture Block Decoders (BC1, BC3, BC5, ETC2, EAC -> RGBA8)
 * ============================================================================ */

static uint8_t v3d_clamp_u8(int v) {
    return (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
}
static int v3d_extend_4to8(int v) { return (v << 4) | v; }
static int v3d_extend_5to8(int v) { return (v << 3) | (v >> 2); }
static int v3d_extend_6to8(int v) { return (v << 2) | (v >> 4); }
static int v3d_extend_7to8(int v) { return (v << 1) | (v >> 6); }

static void v3d_decode_bc_color_block_rgba8(const uint8_t* src, bool is_bc1, uint8_t* out_rgba) {
    const uint16_t c0 = (uint16_t)src[0] | ((uint16_t)src[1] << 8);
    const uint16_t c1 = (uint16_t)src[2] | ((uint16_t)src[3] << 8);
    int r[4], g[4], b[4], a[4];
    r[0] = v3d_extend_5to8((c0 >> 11) & 31); g[0] = v3d_extend_6to8((c0 >> 5) & 63); b[0] = v3d_extend_5to8(c0 & 31); a[0] = 255;
    r[1] = v3d_extend_5to8((c1 >> 11) & 31); g[1] = v3d_extend_6to8((c1 >> 5) & 63); b[1] = v3d_extend_5to8(c1 & 31); a[1] = 255;
    if (!is_bc1 || c0 > c1) {
        r[2] = (2 * r[0] + r[1] + 1) / 3; g[2] = (2 * g[0] + g[1] + 1) / 3; b[2] = (2 * b[0] + b[1] + 1) / 3; a[2] = 255;
        r[3] = (r[0] + 2 * r[1] + 1) / 3; g[3] = (g[0] + 2 * g[1] + 1) / 3; b[3] = (b[0] + 2 * b[1] + 1) / 3; a[3] = 255;
    } else {
        r[2] = (r[0] + r[1]) >> 1; g[2] = (g[0] + g[1]) >> 1; b[2] = (b[0] + b[1]) >> 1; a[2] = 255;
        r[3] = 0; g[3] = 0; b[3] = 0; a[3] = 0;
    }
    const uint32_t idx_bits = (uint32_t)src[4]
        | ((uint32_t)src[5] << 8)
        | ((uint32_t)src[6] << 16)
        | ((uint32_t)src[7] << 24);
    for (int i = 0; i < 16; ++i) {
        const uint32_t idx = (idx_bits >> (i * 2)) & 3u;
        out_rgba[i * 4 + 0] = (uint8_t)r[idx];
        out_rgba[i * 4 + 1] = (uint8_t)g[idx];
        out_rgba[i * 4 + 2] = (uint8_t)b[idx];
        out_rgba[i * 4 + 3] = (uint8_t)a[idx];
    }
}

static void v3d_decode_bc3_alpha_block_rgba8(const uint8_t* src, uint8_t* out_rgba) {
    const int a0 = src[0], a1 = src[1];
    uint8_t pal[8];
    pal[0] = (uint8_t)a0;
    pal[1] = (uint8_t)a1;
    if (a0 > a1) {
        for (int k = 1; k <= 6; ++k) pal[k + 1] = (uint8_t)(((7 - k) * a0 + k * a1 + 3) / 7);
    } else {
        for (int k = 1; k <= 4; ++k) pal[k + 1] = (uint8_t)(((5 - k) * a0 + k * a1 + 2) / 5);
        pal[6] = 0;
        pal[7] = 255;
    }
    uint64_t bits = 0;
    for (int b = 0; b < 6; ++b) bits |= (uint64_t)src[2 + b] << (b * 8);
    for (int i = 0; i < 16; ++i) {
        out_rgba[i * 4 + 3] = pal[(bits >> (i * 3)) & 7ull];
    }
}

static void v3d_decode_bc4_channel(const uint8_t* src, uint8_t out16[16]) {
    const int a0 = src[0], a1 = src[1];
    uint8_t pal[8];
    pal[0] = (uint8_t)a0;
    pal[1] = (uint8_t)a1;
    if (a0 > a1) {
        for (int k = 1; k <= 6; ++k) pal[k + 1] = (uint8_t)(((7 - k) * a0 + k * a1 + 3) / 7);
    } else {
        for (int k = 1; k <= 4; ++k) pal[k + 1] = (uint8_t)(((5 - k) * a0 + k * a1 + 2) / 5);
        pal[6] = 0;
        pal[7] = 255;
    }
    uint64_t bits = 0;
    for (int b = 0; b < 6; ++b) bits |= (uint64_t)src[2 + b] << (b * 8);
    for (int i = 0; i < 16; ++i) {
        out16[i] = pal[(bits >> (i * 3)) & 7ull];
    }
}

static void v3d_decode_bc5_block_rgba8(const uint8_t* src, uint8_t* out_rgba) {
    uint8_t rx[16], gy[16];
    v3d_decode_bc4_channel(src, rx);
    v3d_decode_bc4_channel(src + 8, gy);
    for (int i = 0; i < 16; ++i) {
        const float nx = ((float)rx[i] / 255.0f) * 2.0f - 1.0f;
        const float ny = ((float)gy[i] / 255.0f) * 2.0f - 1.0f;
        const float nz_sq = 1.0f - nx * nx - ny * ny;
        const float nz = nz_sq > 0.0f ? sqrtf(nz_sq) : 0.0f;
        out_rgba[i * 4 + 0] = rx[i];
        out_rgba[i * 4 + 1] = gy[i];
        out_rgba[i * 4 + 2] = v3d_clamp_u8((int)lroundf((nz * 0.5f + 0.5f) * 255.0f));
        out_rgba[i * 4 + 3] = 255;
    }
}

static void v3d_etc_write_px(uint8_t* out_rgba, int x, int y, int r, int g, int b) {
    const int dst = (y * 4 + x) * 4;
    out_rgba[dst + 0] = v3d_clamp_u8(r);
    out_rgba[dst + 1] = v3d_clamp_u8(g);
    out_rgba[dst + 2] = v3d_clamp_u8(b);
    out_rgba[dst + 3] = 255;
}

static void v3d_decode_etc2_rgb_block_rgba8(const uint8_t* src, uint8_t* out_rgba) {
    static const int etc1_mod[8][4] = {
        {2, 8, -2, -8}, {5, 17, -5, -17}, {9, 29, -9, -29}, {13, 42, -13, -42},
        {18, 60, -18, -60}, {24, 80, -24, -80}, {33, 106, -33, -106}, {47, 183, -47, -183}
    };
    static const int etc2_dist[8] = {3, 6, 11, 16, 23, 32, 41, 64};

    const bool diff = (src[3] & 0x02u) != 0;
    const bool flip = (src[3] & 0x01u) != 0;
    const uint16_t msb_word = (uint16_t)(((uint16_t)src[4] << 8) | src[5]);
    const uint16_t lsb_word = (uint16_t)(((uint16_t)src[6] << 8) | src[7]);

    if (diff) {
        const int r5 = (src[0] >> 3) & 31;
        const int dr_raw = src[0] & 7;
        const int dr = (dr_raw & 4) ? (dr_raw - 8) : dr_raw;
        const int g5 = (src[1] >> 3) & 31;
        const int dg_raw = src[1] & 7;
        const int dg = (dg_raw & 4) ? (dg_raw - 8) : dg_raw;
        const int b5 = (src[2] >> 3) & 31;
        const int db_raw = src[2] & 7;
        const int db = (db_raw & 4) ? (db_raw - 8) : db_raw;
        const int r2 = r5 + dr, g2 = g5 + dg, b2 = b5 + db;

        if (r2 < 0 || r2 > 31) {
            const int r1t = v3d_extend_4to8(((src[0] >> 3) & 0x0Cu) | (src[0] & 0x03u));
            const int g1t = v3d_extend_4to8((src[1] >> 4) & 0x0Fu);
            const int b1t = v3d_extend_4to8(src[1] & 0x0Fu);
            const int r2t = v3d_extend_4to8((src[2] >> 4) & 0x0Fu);
            const int g2t = v3d_extend_4to8(src[2] & 0x0Fu);
            const int b2t = v3d_extend_4to8((src[3] >> 4) & 0x0Fu);
            const int d   = etc2_dist[((src[3] >> 1) & 0x06u) | (src[3] & 0x01u)];
            const int pal[4][3] = {
                {r1t, g1t, b1t},
                {v3d_clamp_u8(r2t + d), v3d_clamp_u8(g2t + d), v3d_clamp_u8(b2t + d)},
                {r2t, g2t, b2t},
                {v3d_clamp_u8(r2t - d), v3d_clamp_u8(g2t - d), v3d_clamp_u8(b2t - d)}
            };
            for (int x = 0; x < 4; ++x) for (int y = 0; y < 4; ++y) {
                const int bit = x * 4 + y;
                const int idx = (((msb_word >> bit) & 1) << 1) | ((lsb_word >> bit) & 1);
                v3d_etc_write_px(out_rgba, x, y, pal[idx][0], pal[idx][1], pal[idx][2]);
            }
            return;
        }
        if (g2 < 0 || g2 > 31) {
            const int r1h = v3d_extend_4to8((src[0] >> 3) & 0x0Fu);
            const int g1h = v3d_extend_4to8(((src[0] & 0x07u) << 1) | ((src[1] >> 4) & 0x01u));
            const int b1h = v3d_extend_4to8((src[1] & 0x08u) | ((src[1] & 0x03u) << 1) | ((src[2] >> 7) & 0x01u));
            const int r2h = v3d_extend_4to8((src[2] >> 3) & 0x0Fu);
            const int g2h = v3d_extend_4to8(((src[2] & 0x07u) << 1) | ((src[3] >> 7) & 0x01u));
            const int b2h = v3d_extend_4to8((src[3] >> 3) & 0x0Fu);
            const int c1  = (r1h << 16) | (g1h << 8) | b1h;
            const int c2  = (r2h << 16) | (g2h << 8) | b2h;
            const int d   = etc2_dist[((src[3] & 0x04u) | (src[3] & 0x01u)) | ((c1 >= c2) ? 2 : 0)];
            const int pal[4][3] = {
                {v3d_clamp_u8(r1h + d), v3d_clamp_u8(g1h + d), v3d_clamp_u8(b1h + d)},
                {v3d_clamp_u8(r1h - d), v3d_clamp_u8(g1h - d), v3d_clamp_u8(b1h - d)},
                {v3d_clamp_u8(r2h + d), v3d_clamp_u8(g2h + d), v3d_clamp_u8(b2h + d)},
                {v3d_clamp_u8(r2h - d), v3d_clamp_u8(g2h - d), v3d_clamp_u8(b2h - d)}
            };
            for (int x = 0; x < 4; ++x) for (int y = 0; y < 4; ++y) {
                const int bit = x * 4 + y;
                const int idx = (((msb_word >> bit) & 1) << 1) | ((lsb_word >> bit) & 1);
                v3d_etc_write_px(out_rgba, x, y, pal[idx][0], pal[idx][1], pal[idx][2]);
            }
            return;
        }
        if (b2 < 0 || b2 > 31) {
            const int ro = v3d_extend_6to8((src[0] >> 1) & 0x3Fu);
            const int go = v3d_extend_7to8(((src[0] & 0x01u) << 6) | ((src[1] >> 1) & 0x3Fu));
            const int bo = v3d_extend_6to8(((src[1] & 0x01u) << 5) | ((src[2] >> 3) & 0x18u) | (src[2] & 0x07u));
            const int rh = v3d_extend_6to8(((src[3] >> 2) & 0x3Eu) | ((src[3] >> 1) & 0x01u));
            const int gh = v3d_extend_7to8(src[4] >> 1);
            const int bh = v3d_extend_6to8(((src[4] & 0x01u) << 5) | ((src[5] >> 3) & 0x1Fu));
            const int rv = v3d_extend_6to8(((src[5] & 0x07u) << 3) | ((src[6] >> 5) & 0x07u));
            const int gv = v3d_extend_7to8(((src[6] & 0x1Fu) << 2) | ((src[7] >> 6) & 0x03u));
            const int bv = v3d_extend_6to8(src[7] & 0x3Fu);
            for (int y = 0; y < 4; ++y) for (int x = 0; x < 4; ++x) {
                v3d_etc_write_px(out_rgba, x, y,
                    (x * (rh - ro) + y * (rv - ro) + 4 * ro + 2) >> 2,
                    (x * (gh - go) + y * (gv - go) + 4 * go + 2) >> 2,
                    (x * (bh - bo) + y * (bv - bo) + 4 * bo + 2) >> 2);
            }
            return;
        }
        const int base[2][3] = {
            {v3d_extend_5to8(r5), v3d_extend_5to8(g5), v3d_extend_5to8(b5)},
            {v3d_extend_5to8(r2), v3d_extend_5to8(g2), v3d_extend_5to8(b2)}
        };
        const int tbl[2] = {(src[3] >> 5) & 7, (src[3] >> 2) & 7};
        for (int x = 0; x < 4; ++x) for (int y = 0; y < 4; ++y) {
            const int sub   = flip ? (y >= 2 ? 1 : 0) : (x >= 2 ? 1 : 0);
            const int bit   = x * 4 + y;
            const int sel   = (((msb_word >> bit) & 1) << 1) | ((lsb_word >> bit) & 1);
            const int delta = etc1_mod[tbl[sub]][sel];
            v3d_etc_write_px(out_rgba, x, y, base[sub][0] + delta, base[sub][1] + delta, base[sub][2] + delta);
        }
    } else {
        const int base[2][3] = {
            {v3d_extend_4to8(src[0] >> 4),    v3d_extend_4to8(src[1] >> 4),    v3d_extend_4to8(src[2] >> 4)},
            {v3d_extend_4to8(src[0] & 0x0Fu), v3d_extend_4to8(src[1] & 0x0Fu), v3d_extend_4to8(src[2] & 0x0Fu)}
        };
        const int tbl[2] = {(src[3] >> 5) & 7, (src[3] >> 2) & 7};
        for (int x = 0; x < 4; ++x) for (int y = 0; y < 4; ++y) {
            const int sub   = flip ? (y >= 2 ? 1 : 0) : (x >= 2 ? 1 : 0);
            const int bit   = x * 4 + y;
            const int sel   = (((msb_word >> bit) & 1) << 1) | ((lsb_word >> bit) & 1);
            const int delta = etc1_mod[tbl[sub]][sel];
            v3d_etc_write_px(out_rgba, x, y, base[sub][0] + delta, base[sub][1] + delta, base[sub][2] + delta);
        }
    }
}

static void v3d_decode_eac_alpha_block_rgba8(const uint8_t* src, uint8_t* out_rgba) {
    static const int eac_mod[16][8] = {
        {-3,-6,-9,-15,2,5,8,14}, {-3,-7,-10,-13,2,6,9,12}, {-2,-5,-8,-13,1,4,7,12}, {-2,-4,-6,-13,1,3,5,12},
        {-3,-6,-8,-12,2,5,7,11}, {-3,-7,-9,-11,2,6,8,10}, {-4,-7,-8,-11,3,6,7,10}, {-3,-5,-8,-11,2,4,7,10},
        {-2,-6,-8,-10,1,5,7,9},  {-2,-5,-8,-10,1,4,7,9},  {-2,-4,-8,-10,1,3,7,9},  {-2,-5,-7,-10,1,4,6,9},
        {-3,-4,-7,-10,2,3,6,9},  {-1,-2,-3,-10,0,1,2,9},  {-4,-6,-8,-9,3,5,7,8},   {-3,-5,-7,-9,2,4,6,8}
    };
    const int base = src[0];
    const int mult = (src[1] >> 4) & 0x0Fu;
    const int tbl  = src[1] & 0x0Fu;
    uint64_t bits = 0;
    for (int i = 0; i < 6; ++i) bits = (bits << 8) | src[2 + i];
    for (int x = 0; x < 4; ++x) for (int y = 0; y < 4; ++y) {
        const int p   = x * 4 + y;
        const int idx = (int)((bits >> (45 - p * 3)) & 7ull);
        out_rgba[(y * 4 + x) * 4 + 3] = v3d_clamp_u8(base + eac_mod[tbl][idx] * mult);
    }
}

bool v3d_decode_mip_to_rgba8(
    v3d_texture_format fmt,
    uint32_t width,
    uint32_t height,
    uint32_t layers,
    const uint8_t* src,
    size_t src_size,
    v3d_bytes* out_rgba8,
    char* err_buf,
    size_t err_cap) {
    if (!out_rgba8) return v3d_fail(err_buf, err_cap, "Null output buffer");
    memset(out_rgba8, 0, sizeof(*out_rgba8));
    if (!width || !height || !layers || !src) {
        return v3d_fail(err_buf, err_cap, "Invalid mip dimensions or source buffer");
    }
    uint64_t expected = 0;
    if (!v3d_texture_mip_bytes(fmt, width, height, layers, &expected) || src_size != expected) {
        return v3d_fail(err_buf, err_cap, "Source mip byte size does not match format");
    }
    const v3d_texture_format_desc desc = v3d_get_texture_format_desc(fmt);
    if (!desc.sw_rgba8_decodable) {
        return v3d_fail(err_buf, err_cap, "Texture format is not decodable to RGBA8");
    }
    const uint64_t dst_layer_bytes = (uint64_t)width * (uint64_t)height * 4ull;
    const uint64_t total_dst       = dst_layer_bytes * (uint64_t)layers;
    if (total_dst > V3D_LIMIT_MAX_TEXTURE_MIP_BYTES || total_dst > (uint64_t)SIZE_MAX) {
        return v3d_fail(err_buf, err_cap, "Decoded RGBA8 mip exceeds 1 GiB");
    }

    uint8_t* dst = (uint8_t*)malloc((size_t)total_dst);
    if (!dst) return v3d_fail(err_buf, err_cap, "Out of memory decoding texture mip");

    const size_t npx = (size_t)width * (size_t)height * (size_t)layers;
    if (fmt == V3D_TEXFMT_RGBA8_UNORM) {
        memcpy(dst, src, (size_t)total_dst);
    } else if (fmt == V3D_TEXFMT_BGRA8_UNORM) {
        for (size_t i = 0; i < npx; ++i) {
            dst[i * 4 + 0] = src[i * 4 + 2];
            dst[i * 4 + 1] = src[i * 4 + 1];
            dst[i * 4 + 2] = src[i * 4 + 0];
            dst[i * 4 + 3] = src[i * 4 + 3];
        }
    } else if (fmt == V3D_TEXFMT_R8_UNORM) {
        for (size_t i = 0; i < npx; ++i) {
            const uint8_t v = src[i];
            dst[i * 4 + 0] = v; dst[i * 4 + 1] = v; dst[i * 4 + 2] = v; dst[i * 4 + 3] = 255;
        }
    } else if (fmt == V3D_TEXFMT_RG8_UNORM) {
        for (size_t i = 0; i < npx; ++i) {
            dst[i * 4 + 0] = src[i * 2 + 0];
            dst[i * 4 + 1] = src[i * 2 + 1];
            dst[i * 4 + 2] = 0;
            dst[i * 4 + 3] = 255;
        }
    } else {
        const size_t bx_count        = ((size_t)width + 3u) / 4u;
        const size_t by_count        = ((size_t)height + 3u) / 4u;
        const size_t block_bytes     = desc.block_bytes;
        const size_t src_layer_bytes = bx_count * by_count * block_bytes;

        for (uint32_t layer = 0; layer < layers; ++layer) {
            const uint8_t* src_layer = src + (size_t)layer * src_layer_bytes;
            uint8_t* dst_layer       = dst + (size_t)layer * (size_t)dst_layer_bytes;
            uint8_t block[64];
            for (size_t by = 0; by < by_count; ++by) {
                const uint32_t y0   = (uint32_t)(by * 4u);
                const uint32_t rows = (height - y0 < 4u) ? (height - y0) : 4u;
                for (size_t bx = 0; bx < bx_count; ++bx) {
                    const uint8_t* sb = src_layer + (by * bx_count + bx) * block_bytes;
                    switch (fmt) {
                    case V3D_TEXFMT_BC1_UNORM:
                        v3d_decode_bc_color_block_rgba8(sb, true, block);
                        break;
                    case V3D_TEXFMT_BC3_UNORM:
                        v3d_decode_bc_color_block_rgba8(sb + 8, false, block);
                        v3d_decode_bc3_alpha_block_rgba8(sb, block);
                        break;
                    case V3D_TEXFMT_BC5_UNORM:
                        v3d_decode_bc5_block_rgba8(sb, block);
                        break;
                    case V3D_TEXFMT_ETC2_RGB8_UNORM:
                        v3d_decode_etc2_rgb_block_rgba8(sb, block);
                        break;
                    case V3D_TEXFMT_ETC2_RGBA8_UNORM:
                        v3d_decode_etc2_rgb_block_rgba8(sb + 8, block);
                        v3d_decode_eac_alpha_block_rgba8(sb, block);
                        break;
                    default:
                        free(dst);
                        return v3d_fail(err_buf, err_cap, "Unsupported compressed texture format");
                    }
                    const uint32_t x0       = (uint32_t)(bx * 4u);
                    const uint32_t cols     = (width - x0 < 4u) ? (width - x0) : 4u;
                    const size_t copy_bytes = (size_t)cols * 4u;
                    for (uint32_t py = 0; py < rows; ++py) {
                        uint8_t* dst_row = dst_layer + ((size_t)(y0 + py) * (size_t)width + (size_t)x0) * 4u;
                        memcpy(dst_row, block + (size_t)py * 16u, copy_bytes);
                    }
                }
            }
        }
    }

    out_rgba8->data = dst;
    out_rgba8->size = (size_t)total_dst;
    out_rgba8->capacity = (size_t)total_dst;
    v3d_set_err(err_buf, err_cap, "");
    return true;
}

bool v3d_decode_texture_to_rgba8(
    const v3d_texture* src,
    v3d_texture* out_rgba8,
    char* err_buf,
    size_t err_cap) {
    if (!src || !out_rgba8) return v3d_fail(err_buf, err_cap, "Null texture argument");
    v3d_texture_format fmt = src->pixel_format;
    const v3d_mip* mips = src->mips;
    size_t mip_count = src->mip_count;
    if (!v3d_get_texture_format_desc(fmt).sw_rgba8_decodable &&
        v3d_get_texture_format_desc(src->alt_pixel_format).sw_rgba8_decodable &&
        src->alt_mip_count > 0) {
        fmt = src->alt_pixel_format;
        mips = src->alt_mips;
        mip_count = src->alt_mip_count;
    }
    if (mip_count == 0 || !mips) {
        return v3d_fail(err_buf, err_cap, "Texture has no mip levels");
    }

    v3d_texture result;
    memset(&result, 0, sizeof(result));
    result.texture_id   = src->texture_id;
    result.width        = src->width;
    result.height       = src->height;
    result.layers       = src->layers;
    result.pixel_format = V3D_TEXFMT_RGBA8_UNORM;
    result.address_x    = src->address_x;
    result.address_y    = src->address_y;
    result.filter       = src->filter;
    result.lod_group    = src->lod_group;
    result.srgb         = src->srgb;
    result.is_array     = src->is_array;
    if (src->name.size > 0 && !v3d_str_dup(&result.name, src->name.data, src->name.size)) {
        return v3d_fail(err_buf, err_cap, "Out of memory");
    }
    result.mips = (v3d_mip*)calloc(mip_count, sizeof(v3d_mip));
    if (!result.mips) {
        v3d_free_texture(&result);
        return v3d_fail(err_buf, err_cap, "Out of memory");
    }
    result.mip_count = mip_count;
    for (size_t i = 0; i < mip_count; ++i) {
        result.mips[i].width  = mips[i].width;
        result.mips[i].height = mips[i].height;
        result.mips[i].layers = mips[i].layers;
        if (!v3d_decode_mip_to_rgba8(fmt, mips[i].width, mips[i].height, mips[i].layers,
                                     mips[i].bytes.data, mips[i].bytes.size,
                                     &result.mips[i].bytes, err_buf, err_cap)) {
            v3d_free_texture(&result);
            return false;
        }
    }
    if (out_rgba8 == src) {
        v3d_free_texture(out_rgba8);
    } else {
        memset(out_rgba8, 0, sizeof(*out_rgba8));
    }
    *out_rgba8 = result;
    v3d_set_err(err_buf, err_cap, "");
    return true;
}


/* ============================================================================
 * 16. Pure C11 Cryptography, Permission Modes & .v3k Key File Codec
 *     (SHA-256, HMAC-SHA256, PBKDF2-HMAC-SHA256, HKDF-SHA256, ChaCha20-Poly1305)
 * ============================================================================ */

#if defined(_WIN32)
#  include <windows.h>
#  include <bcrypt.h>
#  ifdef _MSC_VER
#    pragma comment(lib, "bcrypt.lib")
#  endif
#else
#  include <time.h>
#endif

void v3d_secure_zero(void* ptr, size_t size) {
    if (!ptr || size == 0u) return;
    volatile uint8_t* p = (volatile uint8_t*)ptr;
    while (size--) *p++ = 0u;
}

bool v3d_ct_equal(const uint8_t* a, const uint8_t* b, size_t size) {
    if (!a || !b) return false;
    uint8_t diff = 0u;
    for (size_t i = 0; i < size; ++i) {
        diff |= (uint8_t)(a[i] ^ b[i]);
    }
    return diff == 0u;
}

bool v3d_random_bytes(uint8_t* out, size_t size) {
    if (!out && size > 0u) return false;
    if (size == 0u) return true;
#if defined(_WIN32)
    if (BCryptGenRandom(NULL, out, (ULONG)size, BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0) {
        return true;
    }
    return false;
#else
    FILE* f = fopen("/dev/urandom", "rb");
    if (f) {
        const size_t n = fread(out, 1u, size, f);
        fclose(f);
        if (n == size) return true;
    }
    /* Portable fallback if /dev/urandom is unavailable (e.g. restricted sandbox). */
    uint8_t seed[32];
    const uint64_t t = (uint64_t)time(NULL);
    const uintptr_t addr = (uintptr_t)out;
    for (size_t i = 0; i < 8u; ++i) {
        seed[i] = (uint8_t)(t >> (i * 8u));
        seed[8u + i] = (uint8_t)(addr >> (i * 8u));
        seed[16u + i] = (uint8_t)((t ^ (uint64_t)clock()) >> (i * 8u));
        seed[24u + i] = (uint8_t)((uint64_t)(size + i * 2654435761ull) >> (i * 8u));
    }
    uint8_t block[32];
    size_t pos = 0u;
    uint32_t ctr = 1u;
    while (pos < size) {
        uint8_t msg[36];
        memcpy(msg, seed, 32u);
        msg[32] = (uint8_t)(ctr & 0xFFu);
        msg[33] = (uint8_t)((ctr >> 8u) & 0xFFu);
        msg[34] = (uint8_t)((ctr >> 16u) & 0xFFu);
        msg[35] = (uint8_t)((ctr >> 24u) & 0xFFu);
        v3d_sha256(msg, sizeof(msg), block);
        const size_t take = (size - pos < 32u) ? (size - pos) : 32u;
        memcpy(out + pos, block, take);
        pos += take;
        ++ctr;
    }
    v3d_secure_zero(seed, sizeof(seed));
    v3d_secure_zero(block, sizeof(block));
    return true;
#endif
}

/* --- SHA-256 (FIPS 180-4) --- */

static inline uint32_t v3d_rotr32(uint32_t x, unsigned n) {
    return (x >> n) | (x << (32u - n));
}
static inline uint32_t v3d_rotl32(uint32_t x, unsigned n) {
    return (x << n) | (x >> (32u - n));
}
static inline uint32_t v3d_load_be32(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}
static inline void v3d_store_be32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)(v);
}
static inline uint32_t v3d_load_le32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline void v3d_store_le32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)(v);
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}
static inline void v3d_store_le64(uint8_t* p, uint64_t v) {
    for (unsigned i = 0; i < 8u; ++i) p[i] = (uint8_t)(v >> (i * 8u));
}

typedef struct v3d_sha256_ctx {
    uint32_t state[8];
    uint64_t total_len;
    uint8_t buf[64];
    size_t buf_len;
} v3d_sha256_ctx;

static const uint32_t v3d_sha256_k[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

static void v3d_sha256_init(v3d_sha256_ctx* ctx) {
    ctx->state[0] = 0x6a09e667u; ctx->state[1] = 0xbb67ae85u;
    ctx->state[2] = 0x3c6ef372u; ctx->state[3] = 0xa54ff53au;
    ctx->state[4] = 0x510e527fu; ctx->state[5] = 0x9b05688cu;
    ctx->state[6] = 0x1f83d9abu; ctx->state[7] = 0x5be0cd19u;
    ctx->total_len = 0ull;
    ctx->buf_len = 0u;
}

static void v3d_sha256_compress(uint32_t state[8], const uint8_t block[64]) {
    uint32_t w[64] = {0};
    for (int i = 0; i < 16; ++i) w[i] = v3d_load_be32(block + (size_t)i * 4u);
    for (int i = 16; i < 64; ++i) {
        const uint32_t s0 = v3d_rotr32(w[i - 15], 7u) ^ v3d_rotr32(w[i - 15], 18u) ^ (w[i - 15] >> 3u);
        const uint32_t s1 = v3d_rotr32(w[i - 2], 17u) ^ v3d_rotr32(w[i - 2], 19u) ^ (w[i - 2] >> 10u);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
    uint32_t e = state[4], f = state[5], g = state[6], h = state[7];
    for (int i = 0; i < 64; ++i) {
        const uint32_t S1 = v3d_rotr32(e, 6u) ^ v3d_rotr32(e, 11u) ^ v3d_rotr32(e, 25u);
        const uint32_t ch = (e & f) ^ ((~e) & g);
        const uint32_t t1 = h + S1 + ch + v3d_sha256_k[i] + w[i];
        const uint32_t S0 = v3d_rotr32(a, 2u) ^ v3d_rotr32(a, 13u) ^ v3d_rotr32(a, 22u);
        const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        const uint32_t t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    state[0] += a; state[1] += b; state[2] += c; state[3] += d;
    state[4] += e; state[5] += f; state[6] += g; state[7] += h;
}

static void v3d_sha256_update(v3d_sha256_ctx* ctx, const uint8_t* data, size_t len) {
    if (!data || len == 0u) return;
    ctx->total_len += (uint64_t)len;
    if (ctx->buf_len > 0u) {
        const size_t need = 64u - ctx->buf_len;
        const size_t take = len < need ? len : need;
        memcpy(ctx->buf + ctx->buf_len, data, take);
        ctx->buf_len += take;
        data += take;
        len -= take;
        if (ctx->buf_len == 64u) {
            v3d_sha256_compress(ctx->state, ctx->buf);
            ctx->buf_len = 0u;
        }
    }
    while (len >= 64u) {
        v3d_sha256_compress(ctx->state, data);
        data += 64u;
        len -= 64u;
    }
    if (len > 0u) {
        memcpy(ctx->buf, data, len);
        ctx->buf_len = len;
    }
}

static void v3d_sha256_final(v3d_sha256_ctx* ctx, uint8_t out[32]) {
    const uint64_t bits = ctx->total_len * 8ull;
    ctx->buf[ctx->buf_len++] = 0x80u;
    if (ctx->buf_len > 56u) {
        memset(ctx->buf + ctx->buf_len, 0, 64u - ctx->buf_len);
        v3d_sha256_compress(ctx->state, ctx->buf);
        ctx->buf_len = 0u;
    }
    memset(ctx->buf + ctx->buf_len, 0, 56u - ctx->buf_len);
    for (int i = 0; i < 8; ++i) {
        ctx->buf[56 + i] = (uint8_t)(bits >> ((7 - i) * 8));
    }
    v3d_sha256_compress(ctx->state, ctx->buf);
    for (int i = 0; i < 8; ++i) {
        v3d_store_be32(out + (size_t)i * 4u, ctx->state[i]);
    }
    v3d_secure_zero(ctx, sizeof(*ctx));
}

void v3d_sha256(const uint8_t* data, size_t size, uint8_t out_hash[32]) {
    if (!out_hash) return;
    v3d_sha256_ctx ctx;
    v3d_sha256_init(&ctx);
    if (data && size > 0u) v3d_sha256_update(&ctx, data, size);
    v3d_sha256_final(&ctx, out_hash);
}

/* --- HMAC-SHA256 (RFC 2104) --- */

void v3d_hmac_sha256(const uint8_t* key, size_t key_len,
                     const uint8_t* data, size_t data_len,
                     uint8_t out_mac[32]) {
    if (!out_mac) return;
    uint8_t k_pad[64];
    memset(k_pad, 0, sizeof(k_pad));
    if (key && key_len > 64u) {
        v3d_sha256(key, key_len, k_pad);
    } else if (key && key_len > 0u) {
        memcpy(k_pad, key, key_len);
    }
    uint8_t ipad[64], opad[64];
    for (size_t i = 0; i < 64u; ++i) {
        ipad[i] = (uint8_t)(k_pad[i] ^ 0x36u);
        opad[i] = (uint8_t)(k_pad[i] ^ 0x5cu);
    }
    uint8_t inner[32];
    v3d_sha256_ctx ctx;
    v3d_sha256_init(&ctx);
    v3d_sha256_update(&ctx, ipad, 64u);
    if (data && data_len > 0u) v3d_sha256_update(&ctx, data, data_len);
    v3d_sha256_final(&ctx, inner);

    v3d_sha256_init(&ctx);
    v3d_sha256_update(&ctx, opad, 64u);
    v3d_sha256_update(&ctx, inner, 32u);
    v3d_sha256_final(&ctx, out_mac);

    v3d_secure_zero(k_pad, sizeof(k_pad));
    v3d_secure_zero(ipad, sizeof(ipad));
    v3d_secure_zero(opad, sizeof(opad));
    v3d_secure_zero(inner, sizeof(inner));
}

/* --- PBKDF2-HMAC-SHA256 (RFC 2898) --- */

bool v3d_pbkdf2_hmac_sha256(const uint8_t* password, size_t password_len,
                            const uint8_t* salt, size_t salt_len,
                            uint32_t iterations,
                            uint8_t* out_key, size_t out_key_len) {
    if (!out_key || out_key_len == 0u || iterations == 0u ||
        (password_len > 0u && !password) || (salt_len > 0u && !salt) ||
        salt_len > 1024u || out_key_len > 4096u) {
        return false;
    }
    uint8_t salt_blk[1028];
    if (salt_len > 0u) memcpy(salt_blk, salt, salt_len);
    uint8_t u[32], t[32];
    size_t pos = 0u;
    uint32_t block_idx = 1u;
    while (pos < out_key_len) {
        v3d_store_be32(salt_blk + salt_len, block_idx);
        v3d_hmac_sha256(password, password_len, salt_blk, salt_len + 4u, u);
        memcpy(t, u, 32u);
        for (uint32_t iter = 1u; iter < iterations; ++iter) {
            v3d_hmac_sha256(password, password_len, u, 32u, u);
            for (size_t j = 0; j < 32u; ++j) t[j] ^= u[j];
        }
        const size_t take = (out_key_len - pos < 32u) ? (out_key_len - pos) : 32u;
        memcpy(out_key + pos, t, take);
        pos += take;
        ++block_idx;
    }
    v3d_secure_zero(salt_blk, sizeof(salt_blk));
    v3d_secure_zero(u, sizeof(u));
    v3d_secure_zero(t, sizeof(t));
    return true;
}

/* --- HKDF-SHA256 (RFC 5869) --- */

bool v3d_hkdf_sha256(const uint8_t* ikm, size_t ikm_len,
                     const uint8_t* salt, size_t salt_len,
                     const uint8_t* info, size_t info_len,
                     uint8_t* out_key, size_t out_key_len) {
    if (!out_key || out_key_len == 0u || out_key_len > 255u * 32u ||
        (ikm_len > 0u && !ikm) || (salt_len > 0u && !salt) || (info_len > 0u && !info)) {
        return false;
    }
    uint8_t zero_salt[32];
    memset(zero_salt, 0, sizeof(zero_salt));
    uint8_t prk[32];
    v3d_hmac_sha256(salt && salt_len > 0u ? salt : zero_salt,
                    salt && salt_len > 0u ? salt_len : 32u,
                    ikm, ikm_len, prk);
    uint8_t prev[32];
    size_t prev_len = 0u;
    size_t pos = 0u;
    uint8_t ctr = 1u;
    uint8_t* msg = (uint8_t*)malloc(32u + info_len + 1u);
    if (!msg) {
        v3d_secure_zero(prk, sizeof(prk));
        return false;
    }
    while (pos < out_key_len) {
        size_t mlen = 0u;
        if (prev_len > 0u) { memcpy(msg, prev, prev_len); mlen += prev_len; }
        if (info && info_len > 0u) { memcpy(msg + mlen, info, info_len); mlen += info_len; }
        msg[mlen++] = ctr++;
        v3d_hmac_sha256(prk, 32u, msg, mlen, prev);
        prev_len = 32u;
        const size_t take = (out_key_len - pos < 32u) ? (out_key_len - pos) : 32u;
        memcpy(out_key + pos, prev, take);
        pos += take;
    }
    v3d_secure_zero(msg, 32u + info_len + 1u);
    free(msg);
    v3d_secure_zero(prk, sizeof(prk));
    v3d_secure_zero(prev, sizeof(prev));
    return true;
}

/* --- ChaCha20-Poly1305 AEAD (RFC 8439) --- */

static void v3d_chacha20_quarter(uint32_t s[16], int a, int b, int c, int d) {
    s[a] += s[b]; s[d] = v3d_rotl32(s[d] ^ s[a], 16u);
    s[c] += s[d]; s[b] = v3d_rotl32(s[b] ^ s[c], 12u);
    s[a] += s[b]; s[d] = v3d_rotl32(s[d] ^ s[a], 8u);
    s[c] += s[d]; s[b] = v3d_rotl32(s[b] ^ s[c], 7u);
}

static void v3d_chacha20_block(const uint8_t key[32], uint32_t counter, const uint8_t nonce[12], uint8_t out[64]) {
    uint32_t state[16];
    state[0] = 0x61707865u; state[1] = 0x3320646eu;
    state[2] = 0x79622d32u; state[3] = 0x6b206574u;
    for (int i = 0; i < 8; ++i) state[4 + i] = v3d_load_le32(key + (size_t)i * 4u);
    state[12] = counter;
    state[13] = v3d_load_le32(nonce + 0u);
    state[14] = v3d_load_le32(nonce + 4u);
    state[15] = v3d_load_le32(nonce + 8u);

    uint32_t x[16];
    memcpy(x, state, sizeof(x));
    for (int i = 0; i < 10; ++i) {
        v3d_chacha20_quarter(x, 0, 4, 8, 12);
        v3d_chacha20_quarter(x, 1, 5, 9, 13);
        v3d_chacha20_quarter(x, 2, 6, 10, 14);
        v3d_chacha20_quarter(x, 3, 7, 11, 15);
        v3d_chacha20_quarter(x, 0, 5, 10, 15);
        v3d_chacha20_quarter(x, 1, 6, 11, 12);
        v3d_chacha20_quarter(x, 2, 7, 8, 13);
        v3d_chacha20_quarter(x, 3, 4, 9, 14);
    }
    for (int i = 0; i < 16; ++i) {
        v3d_store_le32(out + (size_t)i * 4u, x[i] + state[i]);
    }
}

static void v3d_chacha20_xor(const uint8_t key[32], uint32_t counter, const uint8_t nonce[12],
                             const uint8_t* in, uint8_t* out, size_t len) {
    uint8_t ks[64];
    size_t pos = 0u;
    while (pos < len) {
        v3d_chacha20_block(key, counter++, nonce, ks);
        const size_t n = (len - pos < 64u) ? (len - pos) : 64u;
        for (size_t i = 0; i < n; ++i) out[pos + i] = (uint8_t)(in[pos + i] ^ ks[i]);
        pos += n;
    }
    v3d_secure_zero(ks, sizeof(ks));
}

typedef struct v3d_poly1305_ctx {
    uint32_t r[5];
    uint32_t h[5];
    uint32_t pad[4];
    uint8_t buf[16];
    size_t buf_len;
} v3d_poly1305_ctx;

static void v3d_poly1305_init(v3d_poly1305_ctx* st, const uint8_t key[32]) {
    st->r[0] = (v3d_load_le32(key + 0u)) & 0x3ffffffu;
    st->r[1] = (v3d_load_le32(key + 3u) >> 2u) & 0x3ffff03u;
    st->r[2] = (v3d_load_le32(key + 6u) >> 4u) & 0x3ffc0ffu;
    st->r[3] = (v3d_load_le32(key + 9u) >> 6u) & 0x3f03fffu;
    st->r[4] = (v3d_load_le32(key + 12u) >> 8u) & 0x00fffffu;
    st->h[0] = st->h[1] = st->h[2] = st->h[3] = st->h[4] = 0u;
    st->pad[0] = v3d_load_le32(key + 16u);
    st->pad[1] = v3d_load_le32(key + 20u);
    st->pad[2] = v3d_load_le32(key + 24u);
    st->pad[3] = v3d_load_le32(key + 28u);
    st->buf_len = 0u;
}

static void v3d_poly1305_block(v3d_poly1305_ctx* st, const uint8_t m[16], uint32_t hibit) {
    const uint32_t r0 = st->r[0], r1 = st->r[1], r2 = st->r[2], r3 = st->r[3], r4 = st->r[4];
    const uint32_t s1 = r1 * 5u, s2 = r2 * 5u, s3 = r3 * 5u, s4 = r4 * 5u;
    uint32_t h0 = st->h[0] + (v3d_load_le32(m + 0u) & 0x3ffffffu);
    uint32_t h1 = st->h[1] + ((v3d_load_le32(m + 3u) >> 2u) & 0x3ffffffu);
    uint32_t h2 = st->h[2] + ((v3d_load_le32(m + 6u) >> 4u) & 0x3ffffffu);
    uint32_t h3 = st->h[3] + ((v3d_load_le32(m + 9u) >> 6u) & 0x3ffffffu);
    uint32_t h4 = st->h[4] + ((v3d_load_le32(m + 12u) >> 8u) | hibit);

    uint64_t d0 = (uint64_t)h0 * r0 + (uint64_t)h1 * s4 + (uint64_t)h2 * s3 + (uint64_t)h3 * s2 + (uint64_t)h4 * s1;
    uint64_t d1 = (uint64_t)h0 * r1 + (uint64_t)h1 * r0 + (uint64_t)h2 * s4 + (uint64_t)h3 * s3 + (uint64_t)h4 * s2;
    uint64_t d2 = (uint64_t)h0 * r2 + (uint64_t)h1 * r1 + (uint64_t)h2 * r0 + (uint64_t)h3 * s4 + (uint64_t)h4 * s3;
    uint64_t d3 = (uint64_t)h0 * r3 + (uint64_t)h1 * r2 + (uint64_t)h2 * r1 + (uint64_t)h3 * r0 + (uint64_t)h4 * s4;
    uint64_t d4 = (uint64_t)h0 * r4 + (uint64_t)h1 * r3 + (uint64_t)h2 * r2 + (uint64_t)h3 * r1 + (uint64_t)h4 * r0;

    uint32_t c = (uint32_t)(d0 >> 26u); h0 = (uint32_t)d0 & 0x3ffffffu;
    d1 += c; c = (uint32_t)(d1 >> 26u); h1 = (uint32_t)d1 & 0x3ffffffu;
    d2 += c; c = (uint32_t)(d2 >> 26u); h2 = (uint32_t)d2 & 0x3ffffffu;
    d3 += c; c = (uint32_t)(d3 >> 26u); h3 = (uint32_t)d3 & 0x3ffffffu;
    d4 += c; c = (uint32_t)(d4 >> 26u); h4 = (uint32_t)d4 & 0x3ffffffu;
    h0 += c * 5u; c = h0 >> 26u; h0 &= 0x3ffffffu;
    h1 += c;

    st->h[0] = h0; st->h[1] = h1; st->h[2] = h2; st->h[3] = h3; st->h[4] = h4;
}

static void v3d_poly1305_update(v3d_poly1305_ctx* st, const uint8_t* m, size_t len) {
    if (!m || len == 0u) return;
    if (st->buf_len > 0u) {
        const size_t need = 16u - st->buf_len;
        const size_t take = len < need ? len : need;
        memcpy(st->buf + st->buf_len, m, take);
        st->buf_len += take;
        m += take;
        len -= take;
        if (st->buf_len == 16u) {
            v3d_poly1305_block(st, st->buf, 1u << 24u);
            st->buf_len = 0u;
        }
    }
    while (len >= 16u) {
        v3d_poly1305_block(st, m, 1u << 24u);
        m += 16u;
        len -= 16u;
    }
    if (len > 0u) {
        memcpy(st->buf, m, len);
        st->buf_len = len;
    }
}

static void v3d_poly1305_finish(v3d_poly1305_ctx* st, uint8_t mac[16]) {
    if (st->buf_len > 0u) {
        st->buf[st->buf_len] = 1u;
        for (size_t i = st->buf_len + 1u; i < 16u; ++i) st->buf[i] = 0u;
        v3d_poly1305_block(st, st->buf, 0u);
    }
    uint32_t h0 = st->h[0], h1 = st->h[1], h2 = st->h[2], h3 = st->h[3], h4 = st->h[4];
    uint32_t c = h1 >> 26u; h1 &= 0x3ffffffu;
    h2 += c; c = h2 >> 26u; h2 &= 0x3ffffffu;
    h3 += c; c = h3 >> 26u; h3 &= 0x3ffffffu;
    h4 += c; c = h4 >> 26u; h4 &= 0x3ffffffu;
    h0 += c * 5u; c = h0 >> 26u; h0 &= 0x3ffffffu;
    h1 += c;

    uint32_t g0 = h0 + 5u; c = g0 >> 26u; g0 &= 0x3ffffffu;
    uint32_t g1 = h1 + c; c = g1 >> 26u; g1 &= 0x3ffffffu;
    uint32_t g2 = h2 + c; c = g2 >> 26u; g2 &= 0x3ffffffu;
    uint32_t g3 = h3 + c; c = g3 >> 26u; g3 &= 0x3ffffffu;
    uint32_t g4 = h4 + c - (1u << 26u);

    uint32_t mask = (g4 >> 31u) - 1u;
    g0 &= mask; g1 &= mask; g2 &= mask; g3 &= mask; g4 &= mask;
    mask = ~mask;
    h0 = (h0 & mask) | g0; h1 = (h1 & mask) | g1;
    h2 = (h2 & mask) | g2; h3 = (h3 & mask) | g3; h4 = (h4 & mask) | g4;

    h0 = (h0) | (h1 << 26u);
    h1 = (h1 >> 6u) | (h2 << 20u);
    h2 = (h2 >> 12u) | (h3 << 14u);
    h3 = (h3 >> 18u) | (h4 << 8u);

    uint64_t f = (uint64_t)h0 + st->pad[0]; h0 = (uint32_t)f;
    f = (uint64_t)h1 + st->pad[1] + (f >> 32u); h1 = (uint32_t)f;
    f = (uint64_t)h2 + st->pad[2] + (f >> 32u); h2 = (uint32_t)f;
    f = (uint64_t)h3 + st->pad[3] + (f >> 32u); h3 = (uint32_t)f;

    v3d_store_le32(mac + 0u, h0);
    v3d_store_le32(mac + 4u, h1);
    v3d_store_le32(mac + 8u, h2);
    v3d_store_le32(mac + 12u, h3);
    v3d_secure_zero(st, sizeof(*st));
}

static void v3d_poly1305_aead_tag(const uint8_t key[32], const uint8_t nonce[12],
                                  const uint8_t* aad, size_t aad_len,
                                  const uint8_t* ciphertext, size_t ct_len,
                                  uint8_t out_tag[16]) {
    static const uint8_t zeros[16] = {0};
    uint8_t otk[64];
    v3d_chacha20_block(key, 0u, nonce, otk);
    v3d_poly1305_ctx poly;
    v3d_poly1305_init(&poly, otk);
    v3d_secure_zero(otk, sizeof(otk));

    if (aad && aad_len > 0u) {
        v3d_poly1305_update(&poly, aad, aad_len);
        const size_t pad = (16u - (aad_len % 16u)) % 16u;
        if (pad > 0u) v3d_poly1305_update(&poly, zeros, pad);
    }
    if (ciphertext && ct_len > 0u) {
        v3d_poly1305_update(&poly, ciphertext, ct_len);
        const size_t pad = (16u - (ct_len % 16u)) % 16u;
        if (pad > 0u) v3d_poly1305_update(&poly, zeros, pad);
    }
    uint8_t lens[16];
    v3d_store_le64(lens, (uint64_t)aad_len);
    v3d_store_le64(lens + 8u, (uint64_t)ct_len);
    v3d_poly1305_update(&poly, lens, 16u);
    v3d_poly1305_finish(&poly, out_tag);
}

bool v3d_chacha20_poly1305_encrypt(
    const uint8_t key[V3D_CRYPTO_KEY_BYTES],
    const uint8_t nonce[V3D_CRYPTO_NONCE_BYTES],
    const uint8_t* aad, size_t aad_len,
    const uint8_t* plaintext, size_t len,
    uint8_t* ciphertext,
    uint8_t out_tag[V3D_CRYPTO_TAG_BYTES]) {
    if (!key || !nonce || !out_tag || (len > 0u && (!plaintext || !ciphertext)) || (aad_len > 0u && !aad)) {
        return false;
    }
    if (len > 0u) {
        v3d_chacha20_xor(key, 1u, nonce, plaintext, ciphertext, len);
    }
    v3d_poly1305_aead_tag(key, nonce, aad, aad_len, ciphertext, len, out_tag);
    return true;
}

bool v3d_chacha20_poly1305_decrypt(
    const uint8_t key[V3D_CRYPTO_KEY_BYTES],
    const uint8_t nonce[V3D_CRYPTO_NONCE_BYTES],
    const uint8_t* aad, size_t aad_len,
    const uint8_t* ciphertext, size_t len,
    const uint8_t tag[V3D_CRYPTO_TAG_BYTES],
    uint8_t* plaintext) {
    if (!key || !nonce || !tag || (len > 0u && (!ciphertext || !plaintext)) || (aad_len > 0u && !aad)) {
        return false;
    }
    uint8_t expected[16];
    v3d_poly1305_aead_tag(key, nonce, aad, aad_len, ciphertext, len, expected);
    const bool ok = v3d_ct_equal(expected, tag, 16u);
    v3d_secure_zero(expected, sizeof(expected));
    if (!ok) {
        if (plaintext && len > 0u) v3d_secure_zero(plaintext, len);
        return false;
    }
    if (len > 0u) {
        v3d_chacha20_xor(key, 1u, nonce, ciphertext, plaintext, len);
    }
    return true;
}

/* --- V3D Archive Key Verification & Per-Member AEAD --- */

bool v3d_crypto_compute_verifier(
    const uint8_t master_key[V3D_CRYPTO_KEY_BYTES],
    v3d_guid build_id,
    const v3d_crypto_block* blk,
    uint8_t out_verifier[V3D_CRYPTO_VERIFIER_BYTES]) {
    if (!master_key || !blk || !out_verifier) return false;
    uint8_t msg[17u + 16u + 2u + V3D_CRYPTO_SALT_BYTES];
    memcpy(msg, "V3D-KEY-VERIFY-V1", 17u);
    v3d_store_le32(msg + 17u, build_id.v[0]);
    v3d_store_le32(msg + 21u, build_id.v[1]);
    v3d_store_le32(msg + 25u, build_id.v[2]);
    v3d_store_le32(msg + 29u, build_id.v[3]);
    msg[33] = blk->permission_mode;
    msg[34] = blk->auth_method;
    memcpy(msg + 35u, blk->salt, V3D_CRYPTO_SALT_BYTES);
    v3d_hmac_sha256(master_key, V3D_CRYPTO_KEY_BYTES, msg, sizeof(msg), out_verifier);
    return true;
}

bool v3d_crypto_verify_key(
    const uint8_t master_key[V3D_CRYPTO_KEY_BYTES],
    v3d_guid build_id,
    const v3d_crypto_block* blk) {
    if (!master_key || !blk) return false;
    uint8_t computed[V3D_CRYPTO_VERIFIER_BYTES];
    if (!v3d_crypto_compute_verifier(master_key, build_id, blk, computed)) return false;
    const bool ok = v3d_ct_equal(computed, blk->key_verifier, V3D_CRYPTO_VERIFIER_BYTES);
    v3d_secure_zero(computed, sizeof(computed));
    return ok;
}

bool v3d_crypto_derive_member_key_nonce(
    const uint8_t master_key[V3D_CRYPTO_KEY_BYTES],
    v3d_guid build_id,
    uint64_t member_offset,
    uint32_t member_crc,
    uint8_t out_key[V3D_CRYPTO_KEY_BYTES],
    uint8_t out_nonce[V3D_CRYPTO_NONCE_BYTES]) {
    if (!master_key || !out_key || !out_nonce) return false;
    uint8_t salt[16];
    v3d_store_le32(salt + 0u, build_id.v[0]);
    v3d_store_le32(salt + 4u, build_id.v[1]);
    v3d_store_le32(salt + 8u, build_id.v[2]);
    v3d_store_le32(salt + 12u, build_id.v[3]);

    uint8_t info[14u + 8u + 4u];
    memcpy(info, "V3D-MEMBER-V1:", 14u);
    v3d_store_le64(info + 14u, member_offset);
    v3d_store_le32(info + 22u, member_crc);

    uint8_t derived[V3D_CRYPTO_KEY_BYTES + V3D_CRYPTO_NONCE_BYTES];
    const bool ok = v3d_hkdf_sha256(master_key, V3D_CRYPTO_KEY_BYTES,
                                    salt, sizeof(salt),
                                    info, sizeof(info),
                                    derived, sizeof(derived));
    if (!ok) return false;
    memcpy(out_key, derived, V3D_CRYPTO_KEY_BYTES);
    memcpy(out_nonce, derived + V3D_CRYPTO_KEY_BYTES, V3D_CRYPTO_NONCE_BYTES);
    v3d_secure_zero(derived, sizeof(derived));
    return true;
}

bool v3d_crypto_encrypt_member(
    const uint8_t master_key[V3D_CRYPTO_KEY_BYTES],
    v3d_guid build_id,
    uint64_t member_offset,
    uint32_t member_crc,
    const uint8_t* plaintext, size_t plaintext_size,
    v3d_bytes* out_ciphertext_with_tag,
    char* err_buf, size_t err_cap) {
    if (!out_ciphertext_with_tag) return v3d_fail(err_buf, err_cap, "Null output buffer");
    memset(out_ciphertext_with_tag, 0, sizeof(*out_ciphertext_with_tag));
    if (!master_key || (plaintext_size > 0u && !plaintext) ||
        plaintext_size > (size_t)V3D_MAX_MEMBER_BYTES - V3D_CRYPTO_TAG_BYTES) {
        return v3d_fail(err_buf, err_cap, "Invalid member encryption parameters");
    }
    uint8_t key[V3D_CRYPTO_KEY_BYTES];
    uint8_t nonce[V3D_CRYPTO_NONCE_BYTES];
    if (!v3d_crypto_derive_member_key_nonce(master_key, build_id, member_offset, member_crc, key, nonce)) {
        return v3d_fail(err_buf, err_cap, "Failed to derive member encryption key");
    }
    const size_t total = plaintext_size + V3D_CRYPTO_TAG_BYTES;
    uint8_t* buf = (uint8_t*)malloc(total);
    if (!buf) {
        v3d_secure_zero(key, sizeof(key));
        v3d_secure_zero(nonce, sizeof(nonce));
        return v3d_fail(err_buf, err_cap, "Out of memory");
    }
    uint8_t aad[12];
    v3d_store_le64(aad, member_offset);
    v3d_store_le32(aad + 8u, member_crc);
    const bool ok = v3d_chacha20_poly1305_encrypt(key, nonce, aad, sizeof(aad),
                                                  plaintext, plaintext_size,
                                                  buf, buf + plaintext_size);
    v3d_secure_zero(key, sizeof(key));
    v3d_secure_zero(nonce, sizeof(nonce));
    if (!ok) {
        free(buf);
        return v3d_fail(err_buf, err_cap, "Member AEAD encryption failed");
    }
    out_ciphertext_with_tag->data = buf;
    out_ciphertext_with_tag->size = total;
    out_ciphertext_with_tag->capacity = total;
    v3d_set_err(err_buf, err_cap, "");
    return true;
}

bool v3d_crypto_decrypt_member(
    const uint8_t master_key[V3D_CRYPTO_KEY_BYTES],
    v3d_guid build_id,
    uint64_t member_offset,
    uint32_t member_crc,
    const uint8_t* ciphertext_with_tag, size_t ciphertext_with_tag_size,
    v3d_bytes* out_plaintext,
    char* err_buf, size_t err_cap) {
    if (!out_plaintext) return v3d_fail(err_buf, err_cap, "Null output buffer");
    memset(out_plaintext, 0, sizeof(*out_plaintext));
    if (!master_key || !ciphertext_with_tag || ciphertext_with_tag_size < V3D_CRYPTO_TAG_BYTES) {
        return v3d_fail(err_buf, err_cap, "Invalid member decryption parameters");
    }
    const size_t plain_size = ciphertext_with_tag_size - V3D_CRYPTO_TAG_BYTES;
    uint8_t key[V3D_CRYPTO_KEY_BYTES];
    uint8_t nonce[V3D_CRYPTO_NONCE_BYTES];
    if (!v3d_crypto_derive_member_key_nonce(master_key, build_id, member_offset, member_crc, key, nonce)) {
        return v3d_fail(err_buf, err_cap, "Failed to derive member decryption key");
    }
    uint8_t* buf = plain_size > 0u ? (uint8_t*)malloc(plain_size) : NULL;
    if (plain_size > 0u && !buf) {
        v3d_secure_zero(key, sizeof(key));
        v3d_secure_zero(nonce, sizeof(nonce));
        return v3d_fail(err_buf, err_cap, "Out of memory");
    }
    uint8_t aad[12];
    v3d_store_le64(aad, member_offset);
    v3d_store_le32(aad + 8u, member_crc);
    const bool ok = v3d_chacha20_poly1305_decrypt(key, nonce, aad, sizeof(aad),
                                                  ciphertext_with_tag, plain_size,
                                                  ciphertext_with_tag + plain_size,
                                                  buf);
    v3d_secure_zero(key, sizeof(key));
    v3d_secure_zero(nonce, sizeof(nonce));
    if (!ok) {
        free(buf);
        return v3d_fail(err_buf, err_cap, "Member authentication/decryption failed (wrong key or tampered data)");
    }
    out_plaintext->data = buf;
    out_plaintext->size = plain_size;
    out_plaintext->capacity = plain_size;
    v3d_set_err(err_buf, err_cap, "");
    return true;
}

/* --- V3D Crypto Metadata Block Codec (384 bytes) --- */

bool v3d_encode_crypto_block(const v3d_crypto_block* blk, v3d_bytes* out, char* err_buf, size_t err_cap) {
    if (!out) return v3d_fail(err_buf, err_cap, "Null output buffer");
    memset(out, 0, sizeof(*out));
    if (!blk || blk->version != V3D_CRYPTO_BLOCK_VERSION ||
        blk->permission_mode > (uint8_t)V3D_PERM_PROTECTED ||
        blk->auth_method > (uint8_t)V3D_AUTH_ONLINE) {
        return v3d_fail(err_buf, err_cap, "Invalid V3D crypto block");
    }
    if (blk->auth_method == (uint8_t)V3D_AUTH_PASSWORD &&
        (blk->kdf_iterations < V3D_CRYPTO_MIN_KDF_ITERATIONS || blk->kdf_iterations > V3D_CRYPTO_MAX_KDF_ITERATIONS)) {
        return v3d_fail(err_buf, err_cap, "Invalid PBKDF2 iteration count in crypto block");
    }
    v3d_writer w;
    w_init(&w, out, V3D_CRYPTO_BLOCK_BYTES, V3D_CRYPTO_BLOCK_BYTES);
    w_raw(&w, (const uint8_t*)V3D_CRYPTO_BLOCK_MAGIC_TEXT, 4u);
    w_u16(&w, blk->version);
    w_u8(&w, blk->permission_mode);
    w_u8(&w, blk->auth_method);
    w_u32(&w, blk->kdf_iterations);
    w_u32(&w, blk->reserved_flags);
    w_raw(&w, blk->salt, V3D_CRYPTO_SALT_BYTES);
    w_raw(&w, blk->key_verifier, V3D_CRYPTO_VERIFIER_BYTES);
    w_raw(&w, blk->dir_nonce, V3D_CRYPTO_NONCE_BYTES);
    w_raw(&w, blk->dir_tag, V3D_CRYPTO_TAG_BYTES);
    uint8_t key_id_buf[V3D_CRYPTO_KEY_ID_MAX_BYTES];
    memset(key_id_buf, 0, sizeof(key_id_buf));
    for (size_t i = 0; i + 1u < sizeof(key_id_buf) && blk->key_id[i] != '\0'; ++i) key_id_buf[i] = (uint8_t)blk->key_id[i];
    w_raw(&w, key_id_buf, sizeof(key_id_buf));
    uint8_t url_buf[V3D_CRYPTO_AUTH_URL_MAX_BYTES];
    memset(url_buf, 0, sizeof(url_buf));
    for (size_t i = 0; i + 1u < sizeof(url_buf) && blk->auth_server_url[i] != '\0'; ++i) url_buf[i] = (uint8_t)blk->auth_server_url[i];
    w_raw(&w, url_buf, sizeof(url_buf));
    if (!w.ok || out->size != V3D_CRYPTO_BLOCK_BYTES) {
        v3d_free_bytes(out);
        return v3d_fail(err_buf, err_cap, "Crypto block encode size mismatch");
    }
    v3d_set_err(err_buf, err_cap, "");
    return true;
}

bool v3d_decode_crypto_block(const uint8_t* data, size_t size, v3d_crypto_block* out, char* err_buf, size_t err_cap) {
    if (!out) return v3d_fail(err_buf, err_cap, "Null output crypto block");
    memset(out, 0, sizeof(*out));
    if (!data || size != V3D_CRYPTO_BLOCK_BYTES) {
        return v3d_fail(err_buf, err_cap, "Invalid V3D crypto block size");
    }
    v3d_reader r;
    r_init(&r, data, size);
    uint8_t magic[4];
    r_raw(&r, magic, 4u);
    v3d_crypto_block blk;
    memset(&blk, 0, sizeof(blk));
    blk.version = r_u16(&r);
    blk.permission_mode = r_u8(&r);
    blk.auth_method = r_u8(&r);
    blk.kdf_iterations = r_u32(&r);
    blk.reserved_flags = r_u32(&r);
    r_raw(&r, blk.salt, V3D_CRYPTO_SALT_BYTES);
    r_raw(&r, blk.key_verifier, V3D_CRYPTO_VERIFIER_BYTES);
    r_raw(&r, blk.dir_nonce, V3D_CRYPTO_NONCE_BYTES);
    r_raw(&r, blk.dir_tag, V3D_CRYPTO_TAG_BYTES);
    r_raw(&r, (uint8_t*)blk.key_id, V3D_CRYPTO_KEY_ID_MAX_BYTES);
    blk.key_id[V3D_CRYPTO_KEY_ID_MAX_BYTES - 1u] = '\0';
    r_raw(&r, (uint8_t*)blk.auth_server_url, V3D_CRYPTO_AUTH_URL_MAX_BYTES);
    blk.auth_server_url[V3D_CRYPTO_AUTH_URL_MAX_BYTES - 1u] = '\0';

    if (!r_end(&r) || memcmp(magic, V3D_CRYPTO_BLOCK_MAGIC_TEXT, 4u) != 0 ||
        blk.version != V3D_CRYPTO_BLOCK_VERSION ||
        blk.permission_mode > (uint8_t)V3D_PERM_PROTECTED ||
        blk.auth_method > (uint8_t)V3D_AUTH_ONLINE ||
        blk.reserved_flags != 0u) {
        return v3d_fail(err_buf, err_cap, "Invalid V3D crypto block header or fields");
    }
    if (blk.auth_method == (uint8_t)V3D_AUTH_PASSWORD &&
        (blk.kdf_iterations < V3D_CRYPTO_MIN_KDF_ITERATIONS || blk.kdf_iterations > V3D_CRYPTO_MAX_KDF_ITERATIONS)) {
        return v3d_fail(err_buf, err_cap, "Invalid PBKDF2 iteration count in crypto block");
    }
    *out = blk;
    v3d_set_err(err_buf, err_cap, "");
    return true;
}

/* --- Companion .v3k Key File Codec (128 bytes) --- */

bool v3d_keyfile_encode(const v3d_keyfile* kf, v3d_bytes* out, char* err_buf, size_t err_cap) {
    if (!out) return v3d_fail(err_buf, err_cap, "Null output buffer");
    memset(out, 0, sizeof(*out));
    if (!kf || kf->version != V3D_KEYFILE_VERSION || kf->permission_mode > (uint8_t)V3D_PERM_PROTECTED) {
        return v3d_fail(err_buf, err_cap, "Invalid .v3k keyfile fields");
    }
    uint8_t raw[V3D_KEYFILE_BYTES];
    memset(raw, 0, sizeof(raw));
    memcpy(raw, V3D_KEYFILE_MAGIC_TEXT, 4u);
    raw[4] = (uint8_t)(kf->version & 0xFFu);
    raw[5] = (uint8_t)((kf->version >> 8u) & 0xFFu);
    raw[6] = kf->permission_mode;
    raw[7] = 0u;
    v3d_store_le32(raw + 8u, kf->build_id.v[0]);
    v3d_store_le32(raw + 12u, kf->build_id.v[1]);
    v3d_store_le32(raw + 16u, kf->build_id.v[2]);
    v3d_store_le32(raw + 20u, kf->build_id.v[3]);
    for (size_t i = 0; i + 1u < 32u && kf->key_id[i] != '\0'; ++i) raw[24u + i] = (uint8_t)kf->key_id[i];
    memcpy(raw + 56u, kf->master_key, V3D_CRYPTO_KEY_BYTES);

    uint8_t mac_msg[14u + 96u];
    memcpy(mac_msg, "V3D-KEYFILE-V1", 14u);
    memcpy(mac_msg + 14u, raw, 96u);
    v3d_hmac_sha256(kf->master_key, V3D_CRYPTO_KEY_BYTES, mac_msg, sizeof(mac_msg), raw + 96u);
    v3d_secure_zero(mac_msg, sizeof(mac_msg));

    out->data = (uint8_t*)malloc(V3D_KEYFILE_BYTES);
    if (!out->data) {
        v3d_secure_zero(raw, sizeof(raw));
        return v3d_fail(err_buf, err_cap, "Out of memory");
    }
    memcpy(out->data, raw, V3D_KEYFILE_BYTES);
    out->size = V3D_KEYFILE_BYTES;
    out->capacity = V3D_KEYFILE_BYTES;
    v3d_secure_zero(raw, sizeof(raw));
    v3d_set_err(err_buf, err_cap, "");
    return true;
}

bool v3d_keyfile_decode(const uint8_t* data, size_t size, v3d_keyfile* out, char* err_buf, size_t err_cap) {
    if (!out) return v3d_fail(err_buf, err_cap, "Null output keyfile");
    memset(out, 0, sizeof(*out));
    if (!data || size != V3D_KEYFILE_BYTES) {
        return v3d_fail(err_buf, err_cap, "Invalid .v3k keyfile size");
    }
    if (memcmp(data, V3D_KEYFILE_MAGIC_TEXT, 4u) != 0) {
        return v3d_fail(err_buf, err_cap, "Invalid .v3k keyfile magic");
    }
    const uint16_t version = (uint16_t)((uint16_t)data[4] | ((uint16_t)data[5] << 8u));
    const uint8_t perm = data[6];
    if (version != V3D_KEYFILE_VERSION || perm > (uint8_t)V3D_PERM_PROTECTED || data[7] != 0u) {
        return v3d_fail(err_buf, err_cap, "Unsupported .v3k keyfile version or mode");
    }
    uint8_t mac_msg[14u + 96u];
    memcpy(mac_msg, "V3D-KEYFILE-V1", 14u);
    memcpy(mac_msg + 14u, data, 96u);
    uint8_t expected_mac[32];
    v3d_hmac_sha256(data + 56u, V3D_CRYPTO_KEY_BYTES, mac_msg, sizeof(mac_msg), expected_mac);
    v3d_secure_zero(mac_msg, sizeof(mac_msg));
    const bool mac_ok = v3d_ct_equal(expected_mac, data + 96u, 32u);
    v3d_secure_zero(expected_mac, sizeof(expected_mac));
    if (!mac_ok) {
        return v3d_fail(err_buf, err_cap, "Corrupted or tampered .v3k keyfile (MAC mismatch)");
    }
    out->version = version;
    out->permission_mode = perm;
    out->build_id.v[0] = v3d_load_le32(data + 8u);
    out->build_id.v[1] = v3d_load_le32(data + 12u);
    out->build_id.v[2] = v3d_load_le32(data + 16u);
    out->build_id.v[3] = v3d_load_le32(data + 20u);
    memcpy(out->key_id, data + 24u, 32u);
    out->key_id[31] = '\0';
    memcpy(out->master_key, data + 56u, V3D_CRYPTO_KEY_BYTES);
    v3d_set_err(err_buf, err_cap, "");
    return true;
}

bool v3d_keyfile_save_file(const char* path, const v3d_keyfile* kf, char* err_buf, size_t err_cap) {
    if (!path || !kf) return v3d_fail(err_buf, err_cap, "Null path or keyfile");
    v3d_bytes encoded;
    if (!v3d_keyfile_encode(kf, &encoded, err_buf, err_cap)) return false;
    FILE* f = fopen(path, "wb");
    if (!f) {
        v3d_secure_zero(encoded.data, encoded.size);
        v3d_free_bytes(&encoded);
        return v3d_fail(err_buf, err_cap, "Cannot open .v3k keyfile for writing");
    }
    const bool ok = fwrite(encoded.data, 1u, encoded.size, f) == encoded.size && fclose(f) == 0;
    v3d_secure_zero(encoded.data, encoded.size);
    v3d_free_bytes(&encoded);
    if (!ok) return v3d_fail(err_buf, err_cap, "Failed writing .v3k keyfile");
    v3d_set_err(err_buf, err_cap, "");
    return true;
}

bool v3d_keyfile_load_file(const char* path, v3d_keyfile* out, char* err_buf, size_t err_cap) {
    if (!path || !out) return v3d_fail(err_buf, err_cap, "Null path or output keyfile");
    memset(out, 0, sizeof(*out));
    FILE* f = fopen(path, "rb");
    if (!f) return v3d_fail(err_buf, err_cap, "Cannot open .v3k keyfile");
    uint8_t buf[V3D_KEYFILE_BYTES + 1u];
    const size_t n = fread(buf, 1u, sizeof(buf), f);
    fclose(f);
    if (n != V3D_KEYFILE_BYTES) {
        v3d_secure_zero(buf, sizeof(buf));
        return v3d_fail(err_buf, err_cap, "Invalid .v3k keyfile length");
    }
    const bool ok = v3d_keyfile_decode(buf, V3D_KEYFILE_BYTES, out, err_buf, err_cap);
    v3d_secure_zero(buf, sizeof(buf));
    return ok;
}


/* ============================================================================
 * Pure-C Utility APIs (Texture Layout, Hex/Key/URL, Password Hash, Model Ref)
 * ============================================================================ */

bool v3d_compute_texture_byte_layout(int32_t width, int32_t height,
                                     int32_t layers, int32_t bytes_per_block,
                                     v3d_texture_byte_layout* out) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    if (width <= 0 || height <= 0 || layers <= 0 ||
        (bytes_per_block != 8 && bytes_per_block != 16)) {
        return false;
    }
    const int64_t limit = (int64_t)INT32_MAX;
    if ((int64_t)width > limit / 4 / (int64_t)height) return false;
    const int64_t layer_rgba = (int64_t)width * (int64_t)height * 4;
    if ((int64_t)layers > limit / layer_rgba) return false;

    const int64_t bx = (int64_t)(width / 4) + ((width % 4) != 0 ? 1 : 0);
    const int64_t by = (int64_t)(height / 4) + ((height % 4) != 0 ? 1 : 0);
    if (bx > limit / (int64_t)bytes_per_block / by) return false;
    const int64_t layer_blk = bx * by * (int64_t)bytes_per_block;
    if ((int64_t)layers > limit / layer_blk) return false;
    if (by > limit / (int64_t)layers) return false;

    out->blocks_x          = (int32_t)bx;
    out->blocks_y          = (int32_t)by;
    out->block_rows        = (int32_t)(by * (int64_t)layers);
    out->layer_rgba_bytes  = (int32_t)layer_rgba;
    out->layer_block_bytes = (int32_t)layer_blk;
    out->rgba_bytes        = (int32_t)(layer_rgba * (int64_t)layers);
    out->block_bytes       = (int32_t)(layer_blk * (int64_t)layers);
    return true;
}

static int v3d_hex_nibble(char ch) {
    if (ch >= '0' && ch <= '9') return (int)(ch - '0');
    if (ch >= 'a' && ch <= 'f') return (int)(ch - 'a') + 10;
    if (ch >= 'A' && ch <= 'F') return (int)(ch - 'A') + 10;
    return -1;
}

bool v3d_bytes_to_hex(const uint8_t* data, size_t size, char* out_hex, size_t out_cap) {
    if (!out_hex || out_cap < size * 2u + 1u || (size > 0 && !data)) return false;
    static const char digits[16] = {
        '0','1','2','3','4','5','6','7','8','9','a','b','c','d','e','f'
    };
    for (size_t i = 0; i < size; ++i) {
        out_hex[i * 2u]      = digits[(data[i] >> 4) & 0x0Fu];
        out_hex[i * 2u + 1u] = digits[data[i] & 0x0Fu];
    }
    out_hex[size * 2u] = '\0';
    return true;
}

bool v3d_hex_to_bytes(const char* hex, size_t hex_len, uint8_t* out_bytes, size_t out_size) {
    if (!hex || !out_bytes || (hex_len & 1u) != 0u || (hex_len / 2u) != out_size) return false;
    for (size_t i = 0; i < out_size; ++i) {
        const int hi = v3d_hex_nibble(hex[i * 2u]);
        const int lo = v3d_hex_nibble(hex[i * 2u + 1u]);
        if (hi < 0 || lo < 0) return false;
        out_bytes[i] = (uint8_t)((hi << 4) | lo);
    }
    return true;
}

static int v3d_b64_val(unsigned char ch) {
    if (ch >= 'A' && ch <= 'Z') return (int)(ch - 'A');
    if (ch >= 'a' && ch <= 'z') return (int)(ch - 'a') + 26;
    if (ch >= '0' && ch <= '9') return (int)(ch - '0') + 52;
    if (ch == '+' || ch == '-') return 62;
    if (ch == '/' || ch == '_') return 63;
    return -1;
}

bool v3d_crypto_decode_key_text(const char* text, size_t text_len,
                                uint8_t out_key[V3D_CRYPTO_KEY_BYTES]) {
    if (!text || !out_key) return false;
    while (text_len > 0 && (text[0] == ' ' || text[0] == '\t' || text[0] == '\r' || text[0] == '\n')) {
        ++text; --text_len;
    }
    while (text_len > 0 && (text[text_len - 1] == ' ' || text[text_len - 1] == '\t' ||
                            text[text_len - 1] == '\r' || text[text_len - 1] == '\n')) {
        --text_len;
    }
    if (text_len == 0) return false;
    if (text_len == V3D_CRYPTO_KEY_BYTES * 2u) {
        uint8_t tmp[V3D_CRYPTO_KEY_BYTES];
        if (v3d_hex_to_bytes(text, text_len, tmp, V3D_CRYPTO_KEY_BYTES)) {
            memcpy(out_key, tmp, V3D_CRYPTO_KEY_BYTES);
            v3d_secure_zero(tmp, sizeof(tmp));
            return true;
        }
        v3d_secure_zero(tmp, sizeof(tmp));
    }
    uint8_t tmp[V3D_CRYPTO_KEY_BYTES + 4u];
    size_t out_n = 0;
    uint32_t acc = 0;
    int bits = 0;
    for (size_t i = 0; i < text_len; ++i) {
        const unsigned char ch = (unsigned char)text[i];
        if (ch == '=') break;
        const int v = v3d_b64_val(ch);
        if (v < 0) {
            v3d_secure_zero(tmp, sizeof(tmp));
            return false;
        }
        acc = (acc << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (out_n >= sizeof(tmp)) {
                v3d_secure_zero(tmp, sizeof(tmp));
                return false;
            }
            tmp[out_n++] = (uint8_t)((acc >> bits) & 0xFFu);
        }
    }
    if (out_n == V3D_CRYPTO_KEY_BYTES) {
        memcpy(out_key, tmp, V3D_CRYPTO_KEY_BYTES);
        v3d_secure_zero(tmp, sizeof(tmp));
        return true;
    }
    v3d_secure_zero(tmp, sizeof(tmp));
    return false;
}

static bool v3d_ascii_starts_with_ci(const char* s, size_t len, const char* prefix) {
    const size_t plen = strlen(prefix);
    if (len < plen) return false;
    for (size_t i = 0; i < plen; ++i) {
        unsigned char a = (unsigned char)s[i];
        unsigned char b = (unsigned char)prefix[i];
        if (a >= 'A' && a <= 'Z') a = (unsigned char)(a + ('a' - 'A'));
        if (b >= 'A' && b <= 'Z') b = (unsigned char)(b + ('a' - 'A'));
        if (a != b) return false;
    }
    return true;
}

bool v3d_crypto_is_allowed_auth_url(const char* url, size_t url_len,
                                    char* err_buf, size_t err_cap) {
    if (!url) return v3d_fail(err_buf, err_cap, "Online auth server URL is empty.");
    while (url_len > 0 && (url[0] == ' ' || url[0] == '\t' || url[0] == '\r' || url[0] == '\n')) {
        ++url; --url_len;
    }
    while (url_len > 0 && (url[url_len - 1] == ' ' || url[url_len - 1] == '\t' ||
                           url[url_len - 1] == '\r' || url[url_len - 1] == '\n')) {
        --url_len;
    }
    if (url_len == 0) return v3d_fail(err_buf, err_cap, "Online auth server URL is empty.");
    if (v3d_ascii_starts_with_ci(url, url_len, "https://") ||
        v3d_ascii_starts_with_ci(url, url_len, "http://localhost") ||
        v3d_ascii_starts_with_ci(url, url_len, "http://127.0.0.1") ||
        v3d_ascii_starts_with_ci(url, url_len, "http://[::1]")) {
        v3d_set_err(err_buf, err_cap, "");
        return true;
    }
    return v3d_fail(err_buf, err_cap,
                    "Online authentication requires HTTPS (only localhost/127.0.0.1 may use HTTP for local testing).");
}

bool v3d_password_hash_compute(const char* password, size_t password_len,
                               char* out_buf, size_t out_cap) {
    if (!password || password_len == 0 || !out_buf || out_cap < 128u) return false;
    uint8_t salt[V3D_CRYPTO_SALT_BYTES];
    uint8_t dk[V3D_CRYPTO_KEY_BYTES];
    if (!v3d_random_bytes(salt, sizeof(salt))) return false;
    const uint32_t iters = V3D_CRYPTO_DEFAULT_KDF_ITERATIONS;
    if (!v3d_pbkdf2_hmac_sha256((const uint8_t*)password, password_len,
                                salt, sizeof(salt), iters, dk, sizeof(dk))) {
        v3d_secure_zero(salt, sizeof(salt));
        v3d_secure_zero(dk, sizeof(dk));
        return false;
    }
    char salt_hex[V3D_CRYPTO_SALT_BYTES * 2u + 1u];
    char dk_hex[V3D_CRYPTO_KEY_BYTES * 2u + 1u];
    v3d_bytes_to_hex(salt, sizeof(salt), salt_hex, sizeof(salt_hex));
    v3d_bytes_to_hex(dk, sizeof(dk), dk_hex, sizeof(dk_hex));
    const int n = snprintf(out_buf, out_cap, "pbkdf2_sha256$%u$%s$%s", iters, salt_hex, dk_hex);
    v3d_secure_zero(salt, sizeof(salt));
    v3d_secure_zero(dk, sizeof(dk));
    v3d_secure_zero(salt_hex, sizeof(salt_hex));
    v3d_secure_zero(dk_hex, sizeof(dk_hex));
    return n > 0 && (size_t)n < out_cap;
}

bool v3d_password_hash_verify(const char* stored_hash, size_t hash_len,
                              const char* candidate, size_t candidate_len) {
    if (!stored_hash || !candidate || candidate_len == 0) return false;
    const char* prefix = "pbkdf2_sha256$";
    const size_t plen = 14u;
    if (hash_len <= plen || memcmp(stored_hash, prefix, plen) != 0) return false;
    const char* p = stored_hash + plen;
    const char* end = stored_hash + hash_len;

    uint32_t iters = 0;
    const char* d1 = (const char*)memchr(p, '$', (size_t)(end - p));
    if (!d1 || d1 == p) return false;
    for (const char* q = p; q < d1; ++q) {
        if (*q < '0' || *q > '9') return false;
        if (iters > (V3D_CRYPTO_MAX_KDF_ITERATIONS / 10u)) return false;
        iters = iters * 10u + (uint32_t)(*q - '0');
    }
    if (iters < V3D_CRYPTO_MIN_KDF_ITERATIONS || iters > V3D_CRYPTO_MAX_KDF_ITERATIONS) return false;

    const char* salt_p = d1 + 1;
    const char* d2 = (const char*)memchr(salt_p, '$', (size_t)(end - salt_p));
    if (!d2 || (size_t)(d2 - salt_p) != V3D_CRYPTO_SALT_BYTES * 2u) return false;

    const char* dk_p = d2 + 1;
    if ((size_t)(end - dk_p) != V3D_CRYPTO_KEY_BYTES * 2u) return false;

    uint8_t salt[V3D_CRYPTO_SALT_BYTES];
    uint8_t expected[V3D_CRYPTO_KEY_BYTES];
    uint8_t actual[V3D_CRYPTO_KEY_BYTES];
    if (!v3d_hex_to_bytes(salt_p, (size_t)(d2 - salt_p), salt, sizeof(salt)) ||
        !v3d_hex_to_bytes(dk_p, (size_t)(end - dk_p), expected, sizeof(expected))) {
        v3d_secure_zero(salt, sizeof(salt));
        v3d_secure_zero(expected, sizeof(expected));
        return false;
    }
    bool ok = false;
    if (v3d_pbkdf2_hmac_sha256((const uint8_t*)candidate, candidate_len,
                               salt, sizeof(salt), iters, actual, sizeof(actual))) {
        ok = v3d_ct_equal(actual, expected, sizeof(expected));
    }
    v3d_secure_zero(salt, sizeof(salt));
    v3d_secure_zero(expected, sizeof(expected));
    v3d_secure_zero(actual, sizeof(actual));
    return ok;
}

static bool v3d_parse_guid_hex32(const char* hex32, v3d_guid* out_id) {
    if (!hex32 || !out_id) return false;
    uint32_t parts[4] = {0, 0, 0, 0};
    for (int p = 0; p < 4; ++p) {
        uint32_t v = 0;
        for (int k = 0; k < 8; ++k) {
            const int nib = v3d_hex_nibble(hex32[p * 8 + k]);
            if (nib < 0) return false;
            v = (v << 4) | (uint32_t)nib;
        }
        parts[p] = v;
    }
    out_id->v[0] = parts[0]; out_id->v[1] = parts[1];
    out_id->v[2] = parts[2]; out_id->v[3] = parts[3];
    return v3d_valid_guid(*out_id);
}

bool v3d_format_model_reference(v3d_guid id, char* out_buf, size_t out_cap) {
    if (!out_buf || out_cap < 45u || !v3d_valid_guid(id)) return false;
    char digits[33];
    v3d_guid_digits(id, digits);
    const int n = snprintf(out_buf, out_cap, "v3d://model/%s", digits);
    return n == 44;
}

bool v3d_parse_model_reference(const char* ref, size_t ref_len, v3d_guid* out_id) {
    if (!ref || !out_id || ref_len != 44u) return false;
    if (memcmp(ref, "v3d://model/", 12u) != 0) return false;
    return v3d_parse_guid_hex32(ref + 12u, out_id);
}

bool v3d_make_sibling_keyfile_path(const char* archive_path, char* out_buf, size_t out_cap) {
    if (!archive_path || !out_buf || out_cap == 0) return false;
    const size_t len = strlen(archive_path);
    if (len == 0) return false;
    size_t stem_len = len;
    if (len >= 5u && v3d_ascii_starts_with_ci(archive_path + len - 5u, 5u, ".v3dx")) {
        stem_len = len - 5u;
    } else if (len >= 4u && v3d_ascii_starts_with_ci(archive_path + len - 4u, 4u, ".v3d")) {
        stem_len = len - 4u;
    }
    if (stem_len + 5u > out_cap) return false;
    memcpy(out_buf, archive_path, stem_len);
    memcpy(out_buf + stem_len, ".v3k", 5u);
    return true;
}

