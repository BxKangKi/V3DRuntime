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
 * V3DX ("v3dx.h") - Extended Virtual3D Archive Specification (.v3dx).
 *
 * Architectural layering:
 *   - v3d.h / v3d.c define ONLY pure 3D data (.v3d: meshes, skins, materials,
 *     textures, animations, manifests, metadata, crypto).
 *   - v3dx.h / v3dx.c extend v3d.h for containers that also carry non-3D data
 *     (V3dType world/module classification, fixed-key skip-by-length custom node
 *     streams, JSON configs, model definitions, audio/WAV records, script member
 *     ranges, and AI model assets).
 *   - v3dlua.h / v3dlua.c provide Lua 5.5 scripting support layered on v3dx.h.
 *   - Zero engine-specific dependencies; strictly version-free magic numbers;
 *     spec version 1 (1.0.0).
 */

#ifndef V3DX_H_INCLUDED
#define V3DX_H_INCLUDED

#include "v3d.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 1. Extended Format Constants & Version-Free Magics (Spec 1.0.0)
 * ============================================================================ */

#define V3DX_FORMAT_VERSION_MAJOR       1u
#define V3DX_FORMAT_VERSION_MINOR       0u
#define V3DX_FORMAT_VERSION_PATCH       0u
#define V3DX_FORMAT_VERSION_STRING      "1.0.0"

/* Unified 9-byte V3D container signature so pure .v3d readers safely load 3D models from .v3dx. */
#define V3DX_ARCHIVE_MAGIC_BYTES        V3D_ARCHIVE_MAGIC_BYTES
#define V3DX_ARCHIVE_MAGIC_TEXT         V3D_ARCHIVE_MAGIC_TEXT
/* 4-byte delimiter separating the pure V3D model table prefix from the V3DX extended directory tail. */
#define V3DX_MAGIC_EXT_DIR              V3D_MAKE_FOURCC('V', '3', 'D', 'X')

#define V3DX_ARCHIVE_AUX_CONFIG_COUNT   2u

/* Extended non-3D member FourCC magics (strictly version-free). */
#define V3DX_MAGIC_DEFINITION           V3D_MAKE_FOURCC('D', 'E', 'F', 'N')
#define V3DX_MAGIC_JSON                 V3D_MAKE_FOURCC('J', 'S', 'O', 'N')
#define V3DX_MAGIC_CUSTOM               V3D_MAKE_FOURCC('C', 'S', 'T', 'M')
#define V3DX_MAGIC_AI_MODEL             V3D_MAKE_FOURCC('A', 'I', 'N', 'N')

#define V3DX_MEMBER_VERSION_DEFINITION  1u
#define V3DX_MEMBER_VERSION_JSON        1u
#define V3DX_MEMBER_VERSION_CUSTOM      1u
#define V3DX_MEMBER_VERSION_AI_MODEL    1u

/* Metadata TLV extension tag carrying a V3DX 'CSTM' custom node stream. */
#define V3DX_EXT_TAG_CUSTOM_NODES       V3D_MAKE_FOURCC('C', 'N', 'O', 'D')

/* Fixed-length custom node key slot (max 63 UTF-8 bytes + guaranteed NUL terminator). */
#define V3DX_CUSTOM_NODE_KEY_BYTES            64u
#define V3DX_CUSTOM_NODE_STREAM_HEADER_BYTES  16u
#define V3DX_CUSTOM_NODE_ENTRY_HEADER_BYTES   80u /* key[64] + flags[4] + reserved[4] + data_length[8] */
#define V3DX_LIMIT_MAX_CUSTOM_NODES           256u
#define V3DX_LIMIT_MAX_CUSTOM_DATA_BYTES      (UINT64_C(16) * 1024 * 1024)

#define V3DX_CUSTOM_NODE_AI_MODEL       "v3dx.ai.model"
#define V3DX_CUSTOM_NODE_QUADTREE_GRID  "v3dx.spatial.quadtree"
#define V3DX_MAGIC_QUADTREE_GRID        V3D_MAKE_FOURCC('Q', 'T', 'R', 'G')
#define V3DX_QUADTREE_GRID_VERSION      1u
#define V3DX_QUADTREE_DEFAULT_CELL_SIZE 1024.0f
#define V3DX_QUADTREE_MAX_DEPTH         12u
#define V3DX_QUADTREE_LIMIT_MAX_CELLS   262144u
#define V3DX_QUADTREE_LIMIT_MAX_NODES   524288u
#define V3DX_QUADTREE_CELL_FLAG_ALWAYS_LOADED 1u

/* Extended archive header flag bits (bit 6 encodes V3dType: 0 = World, 1 = Module). */
#define V3DX_ARCHIVE_FLAG_TYPE_SHIFT    6u
#define V3DX_ARCHIVE_FLAG_TYPE_MASK     V3D_ARCHIVE_FLAG_EXTENDED_TYPE
#define V3DX_ARCHIVE_FLAG_VALID_MASK    V3D_ARCHIVE_FLAG_VALID_MASK

#define V3DX_LIMIT_MAX_ARCHIVE_SOUNDS   100000u
#define V3DX_LIMIT_MAX_WAVE_BYTES       (UINT64_C(512) * 1024 * 1024)
#define V3DX_LIMIT_MAX_SCRIPTS          256u

/* ============================================================================
 * 2. Extended Wire Types (C11 ABI)
 * ============================================================================ */

/* Archive role stored inside .v3dx header flags and extended directory. */
typedef enum V3dType {
    V3D_TYPE_WORLD  = 0, /* World / scene container (.v3dx / .v3d). */
    V3D_TYPE_MODULE = 1  /* Reusable module container (.v3dx). */
} V3dType;

static inline uint32_t v3dx_pack_archive_flags(v3d_permission_mode perm, v3d_auth_method auth,
                                               bool has_crypto, bool is_extended, V3dType type) {
    uint32_t flags = v3d_archive_flags_pack(perm, auth, has_crypto);
    if (is_extended || type == V3D_TYPE_MODULE) {
        flags |= V3D_ARCHIVE_FLAG_EXTENDED;
    }
    if (type == V3D_TYPE_MODULE) {
        flags |= V3DX_ARCHIVE_FLAG_TYPE_MASK;
    }
    return flags;
}

static inline V3dType v3dx_header_archive_type(const v3d_archive_header* h) {
    if (!h) return V3D_TYPE_WORLD;
    return ((h->flags & V3DX_ARCHIVE_FLAG_TYPE_MASK) != 0u) ? V3D_TYPE_MODULE : V3D_TYPE_WORLD;
}

typedef enum v3dx_extension_kind {
    V3DX_EXT_UNKNOWN = 0,
    V3DX_EXT_V3D     = 1, /* Pure 3D data archive (.v3d). */
    V3DX_EXT_V3DX    = 2, /* Extended world or module archive (.v3dx). */
    V3DX_EXT_V3K     = 3  /* Companion decryption keyfile (.v3k). */
} v3dx_extension_kind;

typedef struct v3dx_sound_record {
    v3d_guid uuid;
    v3d_str name;
    v3d_str display_name;
    v3d_range definition_range;
    v3d_range wave_range;
} v3dx_sound_record;

typedef struct v3dx_model_definition {
    v3d_str_str_entry* bones;
    size_t bone_count;
    v3d_str json;
} v3dx_model_definition;

typedef struct v3dx_archive_directory {
    V3dType v3d_type;
    v3d_range config_range;
    v3d_range* config_ranges;
    size_t config_range_count;
    v3d_model_record* models;
    size_t model_count;
    v3dx_sound_record* sounds;
    size_t sound_count;
    v3d_range* script_ranges;
    size_t script_range_count;
} v3dx_archive_directory;

typedef struct v3dx_archive_reader v3dx_archive_reader;
typedef struct v3dx_archive_writer v3dx_archive_writer;

/* ============================================================================
 * 3. Memory Management & Pure Utilities (C11)
 * ============================================================================ */

V3D_API void v3dx_free_model_definition(v3dx_model_definition* d);
V3D_API void v3dx_free_archive_directory(v3dx_archive_directory* d);

V3D_API v3dx_extension_kind v3dx_classify_extension(const char* path, size_t path_len);
V3D_API bool v3dx_is_archive_extension(const char* path, size_t path_len);
V3D_API bool v3dx_strip_archive_extension(const char* path, size_t path_len,
                                          char* out_buf, size_t out_cap);

V3D_API bool v3dx_directory_has_extended_data(const v3dx_archive_directory* d);
V3D_API const char* v3dx_recommended_extension(const v3dx_archive_directory* d);

/* Fast O(1) 80-byte header probe returning V3dType (0=World, 1=Module) without loading directory. */
V3D_API bool v3dx_probe_archive_type(const uint8_t* header_bytes, size_t size,
                                     V3dType* out_type, bool* out_is_extended,
                                     char* err_buf, size_t err_cap);
V3D_API bool v3dx_probe_archive_type_file(const char* path,
                                          V3dType* out_type, bool* out_is_extended,
                                          char* err_buf, size_t err_cap);

V3D_API bool v3dx_is_valid_project_name(const char* name, size_t len);
V3D_API const char* v3dx_config_member_name(size_t index);
V3D_API bool v3dx_is_project_config_member(const char* path, size_t len);
V3D_API bool v3dx_validate_project_directory(const v3dx_archive_directory* d,
                                             const v3d_archive_header* h,
                                             char* err_buf, size_t err_cap);

V3D_API bool v3dx_is_riff_wave_header(const uint8_t* data, size_t size);
V3D_API bool v3dx_format_sound_reference(v3d_guid id, char* out_buf, size_t out_cap);
V3D_API bool v3dx_parse_sound_reference(const char* ref, size_t ref_len, v3d_guid* out_id);

/* ============================================================================
 * 4. Extended Header, Directory & Member Codecs (C11)
 * ============================================================================ */

/* Encodes either "Virtual3dx" (when V3D_ARCHIVE_FLAG_EXTENDED is set) or "Virtual3d". */
V3D_API bool v3dx_encode_header(const v3d_archive_header* h, v3d_bytes* out,
                                char* err_buf, size_t err_cap);

/* Decodes both pure .v3d ("Virtual3d") and extended .v3dx ("Virtual3dx") headers. */
V3D_API bool v3dx_decode_header(const uint8_t* data, size_t size, uint64_t file_size,
                                v3d_archive_header* out, bool* out_is_extended,
                                char* err_buf, size_t err_cap);

V3D_API bool v3dx_encode_model_definition(const v3dx_model_definition* d, v3d_bytes* out,
                                          char* err_buf, size_t err_cap);
V3D_API bool v3dx_decode_model_definition(const uint8_t* data, size_t size,
                                          v3dx_model_definition* out,
                                          char* err_buf, size_t err_cap);

V3D_API bool v3dx_encode_json(const char* json, size_t json_len, v3d_bytes* out,
                              char* err_buf, size_t err_cap);
V3D_API bool v3dx_decode_json(const uint8_t* data, size_t size, v3d_str* out,
                              char* err_buf, size_t err_cap);

V3D_API bool v3dx_validate_directory(const v3dx_archive_directory* d, const v3d_archive_header* h,
                                     char* err_buf, size_t err_cap);
V3D_API bool v3dx_encode_directory(const v3dx_archive_directory* d, uint64_t revision,
                                   bool is_extended, v3d_bytes* out,
                                   char* err_buf, size_t err_cap);
V3D_API bool v3dx_decode_directory(const uint8_t* data, size_t size, const v3d_archive_header* h,
                                   v3dx_archive_directory* out, char* err_buf, size_t err_cap);

/* ============================================================================
 * 5. Extended Archive Reader & Writer (Reads .v3d and .v3dx)
 * ============================================================================ */

V3D_API v3dx_archive_reader* v3dx_archive_reader_create(void);
V3D_API void v3dx_archive_reader_destroy(v3dx_archive_reader* reader);
V3D_API void v3dx_archive_reader_close(v3dx_archive_reader* reader);
V3D_API bool v3dx_archive_reader_is_open(const v3dx_archive_reader* reader);
V3D_API bool v3dx_archive_reader_is_extended(const v3dx_archive_reader* reader);
V3D_API V3dType v3dx_archive_reader_type(const v3dx_archive_reader* reader);
V3D_API const v3d_archive_header* v3dx_archive_reader_header(const v3dx_archive_reader* reader);
V3D_API const v3dx_archive_directory* v3dx_archive_reader_directory(const v3dx_archive_reader* reader);
V3D_API bool v3dx_archive_reader_open(v3dx_archive_reader* reader,
                                      v3d_read_at_fn read_fn, void* read_user_data,
                                      uint64_t file_size,
                                      v3d_decompress_fn decompress_fn, void* decompress_user_data,
                                      const v3d_archive_limits* limits,
                                      char* err_buf, size_t err_cap);
V3D_API bool v3dx_archive_reader_open_file(v3dx_archive_reader* reader,
                                           const char* path,
                                           v3d_decompress_fn decompress_fn, void* decompress_user_data,
                                           const v3d_archive_limits* limits,
                                           char* err_buf, size_t err_cap);
V3D_API const v3d_model_record* v3dx_archive_reader_find_model(const v3dx_archive_reader* reader,
                                                               v3d_guid id);
V3D_API const v3dx_sound_record* v3dx_archive_reader_find_sound(const v3dx_archive_reader* reader,
                                                                v3d_guid id);
V3D_API bool v3dx_archive_reader_read_member(const v3dx_archive_reader* reader,
                                             const v3d_range* member,
                                             v3d_bytes* out,
                                             char* err_buf, size_t err_cap);
V3D_API bool v3dx_archive_reader_read_json(const v3dx_archive_reader* reader,
                                           const v3d_range* member,
                                           v3d_str* out,
                                           char* err_buf, size_t err_cap);
V3D_API bool v3dx_archive_reader_read_metadata(const v3dx_archive_reader* reader,
                                               const v3d_model_record* model,
                                               v3d_model_metadata* out,
                                               char* err_buf, size_t err_cap);
V3D_API bool v3dx_archive_reader_read_manifest(const v3dx_archive_reader* reader,
                                               const v3d_model_record* model,
                                               v3d_manifest* out,
                                               char* err_buf, size_t err_cap);

V3D_API v3dx_archive_writer* v3dx_archive_writer_create(void);
V3D_API void v3dx_archive_writer_destroy(v3dx_archive_writer* writer);
V3D_API bool v3dx_archive_writer_open_file(v3dx_archive_writer* writer, const char* path,
                                           char* err_buf, size_t err_cap);
V3D_API bool v3dx_archive_writer_add_member(v3dx_archive_writer* writer,
                                            const char* name,
                                            const uint8_t* data, size_t data_size,
                                            v3d_range* out,
                                            char* err_buf, size_t err_cap);
V3D_API bool v3dx_archive_writer_add_json(v3dx_archive_writer* writer,
                                          const char* name,
                                          const char* json, size_t json_len,
                                          v3d_range* out,
                                          char* err_buf, size_t err_cap);
V3D_API bool v3dx_archive_writer_finish(v3dx_archive_writer* writer,
                                        const v3dx_archive_directory* directory,
                                        v3d_guid build_id,
                                        char* err_buf, size_t err_cap);


/* ============================================================================
 * 5A. Fixed-Key Custom Node Stream ('CSTM', Zero-Copy Skip-By-Length, C11 ABI)
 * ============================================================================
 *
 * Wire layout:
 *   Stream Header (16 bytes):
 *     [u32 'CSTM'][u32 version=1][u32 flags=0][u32 node_count]
 *   Repeated node_count times:
 *     Entry Header (80 bytes, 8-byte aligned):
 *       [char key[64] (UTF-8, NUL-padded, key[63] == '\0')]
 *       [u32 entry_flags]
 *       [u32 reserved == 0]
 *       [u64 data_length]
 *     Entry Payload:
 *       [u8 data[data_length]]
 *
 * Readers iterate sequentially with v3dx_custom_node_cursor; unsupported keys
 * are skipped in O(1) by advancing offset += data_length without allocating.
 */

typedef struct v3dx_custom_node {
    char key[V3DX_CUSTOM_NODE_KEY_BYTES];
    uint32_t flags;
    v3d_bytes data;
} v3dx_custom_node;

typedef struct v3dx_custom_node_view {
    char key[V3DX_CUSTOM_NODE_KEY_BYTES];
    uint32_t flags;
    const uint8_t* data;
    uint64_t data_length;
} v3dx_custom_node_view;

typedef struct v3dx_custom_node_cursor {
    const uint8_t* stream;
    size_t stream_size;
    size_t offset;
    uint32_t total_count;
    uint32_t index;
} v3dx_custom_node_cursor;

V3D_API bool v3dx_custom_node_key_valid(const char* key, size_t len);
V3D_API bool v3dx_encode_custom_nodes(const v3dx_custom_node* nodes, size_t count,
                                      v3d_bytes* out, char* err_buf, size_t err_cap);
V3D_API bool v3dx_encode_custom_node(const char* key, uint32_t flags,
                                     const uint8_t* data, size_t data_len,
                                     v3d_bytes* out, char* err_buf, size_t err_cap);

V3D_API bool v3dx_custom_node_cursor_init(const uint8_t* stream, size_t stream_size,
                                          v3dx_custom_node_cursor* out_cursor,
                                          char* err_buf, size_t err_cap);
V3D_API bool v3dx_custom_node_cursor_next(v3dx_custom_node_cursor* cursor,
                                          v3dx_custom_node_view* out_view,
                                          bool* out_has_node,
                                          char* err_buf, size_t err_cap);
V3D_API bool v3dx_custom_node_find(const uint8_t* stream, size_t stream_size,
                                   const char* key,
                                   v3dx_custom_node_view* out_view,
                                   char* err_buf, size_t err_cap);

/* Looks up a custom node inside a v3d_model_metadata's 'CNOD' TLV extension (zero-copy). */
V3D_API bool v3dx_metadata_find_custom_node(const v3d_model_metadata* meta,
                                            const char* key,
                                            v3dx_custom_node_view* out_view,
                                            char* err_buf, size_t err_cap);

/* ============================================================================
 * 5B. Portable AI / Neural Model Asset & Encoder-Decoder Inference (C11 ABI)
 * ============================================================================ */

typedef enum v3dx_ai_dtype {
    V3DX_AI_DTYPE_FP32 = 0,
    V3DX_AI_DTYPE_FP16 = 1,
    V3DX_AI_DTYPE_INT8 = 2,
    V3DX_AI_DTYPE_INT4 = 3
} v3dx_ai_dtype;

typedef enum v3dx_ai_arch {
    V3DX_AI_ARCH_MLP             = 0,
    V3DX_AI_ARCH_ENCODER_DECODER = 1,
    V3DX_AI_ARCH_TRANSFORMER     = 2,
    V3DX_AI_ARCH_CONV1D          = 3,
    V3DX_AI_ARCH_ONNX_BLOB       = 4,
    V3DX_AI_ARCH_CUSTOM          = 5
} v3dx_ai_arch;

typedef enum v3dx_ai_accel_hint {
    V3DX_AI_ACCEL_AUTO         = 0,
    V3DX_AI_ACCEL_CPU_SIMD     = 1,
    V3DX_AI_ACCEL_GPU_DIRECTML = 2,
    V3DX_AI_ACCEL_GPU_VULKAN   = 3,
    V3DX_AI_ACCEL_GPU_METAL    = 4,
    V3DX_AI_ACCEL_NPU_COREML   = 5,
    V3DX_AI_ACCEL_NPU_NNAPI    = 6
} v3dx_ai_accel_hint;

typedef enum v3dx_ai_activation {
    V3DX_AI_ACT_NONE    = 0,
    V3DX_AI_ACT_RELU    = 1,
    V3DX_AI_ACT_TANH    = 2,
    V3DX_AI_ACT_SIGMOID = 3,
    V3DX_AI_ACT_GELU    = 4,
    V3DX_AI_ACT_SILU    = 5
} v3dx_ai_activation;

typedef struct v3dx_ai_tensor {
    v3d_str name;
    uint8_t dtype;      /* v3dx_ai_dtype */
    uint8_t rank;       /* 1..4 */
    uint32_t shape[4];
    float scale;        /* quantization scale (default 1.0f) */
    int32_t zero_point; /* quantization zero point (default 0) */
    v3d_bytes data;
} v3dx_ai_tensor;

typedef struct v3dx_ai_model_asset {
    v3d_str name;
    uint8_t arch;       /* v3dx_ai_arch */
    uint8_t accel_hint; /* v3dx_ai_accel_hint */
    uint8_t activation; /* v3dx_ai_activation for hidden layers */
    uint32_t input_dim;
    uint32_t latent_dim;
    uint32_t output_dim;
    v3d_str config_json;
    v3dx_ai_tensor* tensors;
    size_t tensor_count;
    v3d_bytes external_blob; /* optional ONNX / external runtime weights */
} v3dx_ai_model_asset;

V3D_API void v3dx_free_ai_model(v3dx_ai_model_asset* model);
V3D_API bool v3dx_encode_ai_model(const v3dx_ai_model_asset* model, v3d_bytes* out,
                                  char* err_buf, size_t err_cap);
V3D_API bool v3dx_decode_ai_model(const uint8_t* data, size_t size,
                                  v3dx_ai_model_asset* out,
                                  char* err_buf, size_t err_cap);

V3D_API size_t v3dx_ai_tensor_element_count(const v3dx_ai_tensor* t);
V3D_API bool v3dx_ai_dequantize_to_f32(const v3dx_ai_tensor* t, float* out, size_t out_count);
V3D_API bool v3dx_ai_linear_forward(const v3dx_ai_tensor* weight, const v3dx_ai_tensor* bias,
                                    const float* input, size_t in_dim,
                                    float* output, size_t out_dim,
                                    uint8_t activation);
V3D_API bool v3dx_ai_model_encode(const v3dx_ai_model_asset* model,
                                  const float* input, size_t in_dim,
                                  float* out_latent, size_t latent_cap, size_t* out_latent_dim,
                                  char* err_buf, size_t err_cap);
V3D_API bool v3dx_ai_model_decode(const v3dx_ai_model_asset* model,
                                  const float* latent, size_t latent_dim,
                                  float* out_data, size_t out_cap, size_t* out_dim,
                                  char* err_buf, size_t err_cap);
V3D_API bool v3dx_ai_model_infer(const v3dx_ai_model_asset* model,
                                 const float* input, size_t in_dim,
                                 float* out_data, size_t out_cap, size_t* out_dim,
                                 char* err_buf, size_t err_cap);

/* ============================================================================
 * 8. Pre-Baked 1024-Grid Quadtree Spatial Index ('QTRG', Spec Version 1)
 * ============================================================================ */

typedef struct v3dx_quadtree_cell {
    int32_t  cell_x;
    int32_t  cell_y;
    int32_t  cell_z;
    float    bounds_min[3];
    float    bounds_max[3];
    uint32_t first_node_index;
    uint32_t node_count;
    uint32_t flags;
} v3dx_quadtree_cell;

typedef struct v3dx_quadtree_node {
    float    bounds_min_x;
    float    bounds_min_y;
    float    bounds_max_x;
    float    bounds_max_y;
    int32_t  children[4];
    uint32_t first_cell;
    uint32_t cell_count;
} v3dx_quadtree_node;

typedef struct v3dx_quadtree_grid {
    float               cell_size;
    uint32_t            max_depth;
    float               world_min[3];
    float               world_max[3];
    v3dx_quadtree_node* nodes;
    size_t              node_count;
    v3dx_quadtree_cell* cells;
    size_t              cell_count;
    uint32_t*           node_indices;
    size_t              node_index_count;
} v3dx_quadtree_grid;

V3D_API void v3dx_free_quadtree_grid(v3dx_quadtree_grid* grid);

/* Builds a deterministic 2D quadtree over cell_size (default 1024) spatial cells from model metadata nodes. */
V3D_API bool v3dx_build_quadtree_grid_from_metadata(
    const v3d_model_metadata* meta,
    float cell_size,
    uint32_t max_depth,
    v3dx_quadtree_grid* out_grid,
    char* err_buf,
    size_t err_cap);

V3D_API bool v3dx_encode_quadtree_grid(
    const v3dx_quadtree_grid* grid,
    v3d_bytes* out,
    char* err_buf,
    size_t err_cap);

V3D_API bool v3dx_decode_quadtree_grid(
    const uint8_t* data,
    size_t size,
    v3dx_quadtree_grid* out_grid,
    char* err_buf,
    size_t err_cap);

#ifdef __cplusplus
} /* extern "C" */
#endif

/* ============================================================================
 * 6. Optional C++17 Inline Facade (namespace v3dx)
 * ============================================================================ */

#ifdef __cplusplus

#include <array>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

namespace v3dx {

inline constexpr std::uint32_t format_version_major = V3DX_FORMAT_VERSION_MAJOR;
inline constexpr std::uint32_t format_version_minor = V3DX_FORMAT_VERSION_MINOR;
inline constexpr std::uint32_t format_version_patch = V3DX_FORMAT_VERSION_PATCH;
inline constexpr char format_version_string[] = V3DX_FORMAT_VERSION_STRING;
inline constexpr std::size_t archive_aux_config_count = V3DX_ARCHIVE_AUX_CONFIG_COUNT;
inline constexpr std::size_t archive_magic_bytes = V3DX_ARCHIVE_MAGIC_BYTES;
inline constexpr char archive_magic_text[] = V3DX_ARCHIVE_MAGIC_TEXT;
inline constexpr std::array<std::uint8_t, archive_magic_bytes> archive_magic{{
    'V', 'i', 'r', 't', 'u', 'a', 'l', '3', 'd'
}};

namespace member_magic {
    constexpr std::uint32_t definition = V3DX_MAGIC_DEFINITION;
    constexpr std::uint32_t json       = V3DX_MAGIC_JSON;
    constexpr std::uint32_t custom     = V3DX_MAGIC_CUSTOM;
    constexpr std::uint32_t ai_model   = V3DX_MAGIC_AI_MODEL;
}

namespace ext_tag {
    constexpr std::uint32_t custom_nodes = V3DX_EXT_TAG_CUSTOM_NODES;
}

using archive_type = ::V3dType;

namespace limits {
    constexpr std::uint32_t max_archive_sounds = V3DX_LIMIT_MAX_ARCHIVE_SOUNDS;
    constexpr std::uint64_t max_wave_bytes     = V3DX_LIMIT_MAX_WAVE_BYTES;
    constexpr std::uint32_t max_scripts        = V3DX_LIMIT_MAX_SCRIPTS;
}

struct sound_record {
    v3d::guid uuid{{0, 0, 0, 0}};
    std::string name, display_name;
    v3d::range definition_range, wave_range;
};

struct model_definition {
    std::map<std::string, std::string> bones;
    std::string json;
};

struct archive_directory {
    ::V3dType v3d_type = V3D_TYPE_WORLD;
    v3d::range config_range;
    std::vector<v3d::range> config_ranges;
    std::vector<v3d::model_record> models;
    std::vector<sound_record> sounds;
    std::vector<v3d::range> script_ranges;
};

namespace c_bridge {

inline v3dx_sound_record to_c_sound_record(const sound_record& s) noexcept {
    v3dx_sound_record c{};
    c.uuid = v3d::c_bridge::to_c(s.uuid);
    c.name = v3d::c_bridge::borrow_str(s.name);
    c.display_name = v3d::c_bridge::borrow_str(s.display_name);
    c.definition_range = v3d::c_bridge::to_c_range(s.definition_range);
    c.wave_range = v3d::c_bridge::to_c_range(s.wave_range);
    return c;
}

inline sound_record from_c_sound_record(const v3dx_sound_record& c) {
    sound_record s;
    s.uuid = v3d::c_bridge::from_c(c.uuid);
    s.name = v3d::c_bridge::copy_str(c.name);
    s.display_name = v3d::c_bridge::copy_str(c.display_name);
    s.definition_range = v3d::c_bridge::from_c_range(c.definition_range);
    s.wave_range = v3d::c_bridge::from_c_range(c.wave_range);
    return s;
}

struct directory_view {
    std::vector<v3d_range> config_ranges;
    std::vector<v3d_model_record> models;
    std::vector<v3dx_sound_record> sounds;
    std::vector<v3d_range> script_ranges;
    v3dx_archive_directory c{};

    explicit directory_view(const archive_directory& d) {
        c.v3d_type = d.v3d_type;
        c.config_range = v3d::c_bridge::to_c_range(d.config_range);
        config_ranges.reserve(d.config_ranges.size());
        for (const auto& r : d.config_ranges) config_ranges.push_back(v3d::c_bridge::to_c_range(r));
        models.reserve(d.models.size());
        for (const auto& m : d.models) models.push_back(v3d::c_bridge::to_c_model_record(m));
        sounds.reserve(d.sounds.size());
        for (const auto& s : d.sounds) sounds.push_back(to_c_sound_record(s));
        script_ranges.reserve(d.script_ranges.size());
        for (const auto& r : d.script_ranges) script_ranges.push_back(v3d::c_bridge::to_c_range(r));
        c.config_ranges = config_ranges.empty() ? nullptr : config_ranges.data();
        c.config_range_count = config_ranges.size();
        c.models = models.empty() ? nullptr : models.data();
        c.model_count = models.size();
        c.sounds = sounds.empty() ? nullptr : sounds.data();
        c.sound_count = sounds.size();
        c.script_ranges = script_ranges.empty() ? nullptr : script_ranges.data();
        c.script_range_count = script_ranges.size();
    }
};

inline archive_directory from_c_directory(const v3dx_archive_directory& c) {
    archive_directory d;
    d.v3d_type = c.v3d_type;
    d.config_range = v3d::c_bridge::from_c_range(c.config_range);
    d.config_ranges.reserve(c.config_range_count);
    for (size_t i = 0; i < c.config_range_count; ++i) d.config_ranges.push_back(v3d::c_bridge::from_c_range(c.config_ranges[i]));
    d.models.reserve(c.model_count);
    for (size_t i = 0; i < c.model_count; ++i) d.models.push_back(v3d::c_bridge::from_c_model_record(c.models[i]));
    d.sounds.reserve(c.sound_count);
    for (size_t i = 0; i < c.sound_count; ++i) d.sounds.push_back(from_c_sound_record(c.sounds[i]));
    d.script_ranges.reserve(c.script_range_count);
    for (size_t i = 0; i < c.script_range_count; ++i) d.script_ranges.push_back(v3d::c_bridge::from_c_range(c.script_ranges[i]));
    return d;
}

} // namespace c_bridge

inline bool encode_header(const v3d::archive_header& h, v3d::bytes& out, std::string& error) {
    char err[256] = {};
    v3d_bytes cb{};
    const v3d_archive_header ch = v3d::c_bridge::to_c_header(h);
    if (!::v3dx_encode_header(&ch, &cb, err, sizeof(err))) { error = err; return false; }
    out.assign(cb.data, cb.data + cb.size);
    ::v3d_free_bytes(&cb);
    error.clear();
    return true;
}

inline bool decode_header(const std::uint8_t* data, std::size_t size, std::uint64_t file_size,
                          v3d::archive_header& out, std::string& error, bool* out_is_extended = nullptr) {
    char err[256] = {};
    v3d_archive_header ch{};
    if (!::v3dx_decode_header(data, size, file_size, &ch, out_is_extended, err, sizeof(err))) {
        error = err;
        return false;
    }
    out = v3d::c_bridge::from_c_header(ch);
    error.clear();
    return true;
}

inline bool encode(const model_definition& d, v3d::bytes& out, std::string& error) {
    char err[256] = {};
    std::vector<v3d_str_str_entry> bones;
    bones.reserve(d.bones.size());
    for (const auto& kv : d.bones) {
        bones.push_back({v3d::c_bridge::borrow_str(kv.first), v3d::c_bridge::borrow_str(kv.second)});
    }
    v3dx_model_definition cd{};
    cd.bones = bones.empty() ? nullptr : bones.data();
    cd.bone_count = bones.size();
    cd.json = v3d::c_bridge::borrow_str(d.json);
    v3d_bytes cb{};
    if (!::v3dx_encode_model_definition(&cd, &cb, err, sizeof(err))) { error = err; return false; }
    out.assign(cb.data, cb.data + cb.size);
    ::v3d_free_bytes(&cb);
    error.clear();
    return true;
}

inline bool decode(const std::uint8_t* data, std::size_t size, model_definition& out, std::string& error) {
    char err[256] = {};
    v3dx_model_definition cd{};
    if (!::v3dx_decode_model_definition(data, size, &cd, err, sizeof(err))) { error = err; return false; }
    model_definition d;
    for (size_t i = 0; i < cd.bone_count; ++i) {
        d.bones.emplace(v3d::c_bridge::copy_str(cd.bones[i].key), v3d::c_bridge::copy_str(cd.bones[i].value));
    }
    d.json = v3d::c_bridge::copy_str(cd.json);
    ::v3dx_free_model_definition(&cd);
    out = std::move(d);
    error.clear();
    return true;
}

inline bool encode_model_definition(const model_definition& d, v3d::bytes& out, std::string& error) {
    return encode(d, out, error);
}

inline bool decode_model_definition(const std::uint8_t* data, std::size_t size, model_definition& out, std::string& error) {
    return decode(data, size, out, error);
}

inline bool encode_json(const std::string& json, v3d::bytes& out, std::string& error) {
    char err[256] = {};
    v3d_bytes cb{};
    if (!::v3dx_encode_json(json.data(), json.size(), &cb, err, sizeof(err))) { error = err; return false; }
    out.assign(cb.data, cb.data + cb.size);
    ::v3d_free_bytes(&cb);
    error.clear();
    return true;
}

inline bool decode_json(const std::uint8_t* data, std::size_t size, std::string& out, std::string& error) {
    char err[256] = {};
    v3d_str cs{};
    if (!::v3dx_decode_json(data, size, &cs, err, sizeof(err))) { error = err; return false; }
    out = v3d::c_bridge::copy_str(cs);
    ::v3d_free_str(&cs);
    error.clear();
    return true;
}

inline bool validate_directory(const archive_directory& d, const v3d::archive_header& h, std::string& error) {
    char err[256] = {};
    c_bridge::directory_view dv(d);
    const v3d_archive_header ch = v3d::c_bridge::to_c_header(h);
    if (!::v3dx_validate_directory(&dv.c, &ch, err, sizeof(err))) { error = err; return false; }
    error.clear();
    return true;
}

inline bool validate_project_directory(const archive_directory& d, const v3d::archive_header& h, std::string& error) {
    char err[256] = {};
    c_bridge::directory_view dv(d);
    const v3d_archive_header ch = v3d::c_bridge::to_c_header(h);
    if (!::v3dx_validate_project_directory(&dv.c, &ch, err, sizeof(err))) { error = err; return false; }
    error.clear();
    return true;
}

inline bool encode_directory(const archive_directory& d, std::uint64_t revision,
                             v3d::bytes& out, std::string& error, bool is_extended = true) {
    char err[256] = {};
    c_bridge::directory_view dv(d);
    v3d_bytes cb{};
    if (!::v3dx_encode_directory(&dv.c, revision, is_extended, &cb, err, sizeof(err))) { error = err; return false; }
    out.assign(cb.data, cb.data + cb.size);
    ::v3d_free_bytes(&cb);
    error.clear();
    return true;
}

inline bool decode_directory(const std::uint8_t* data, std::size_t size,
                             const v3d::archive_header& h, archive_directory& out, std::string& error) {
    char err[256] = {};
    const v3d_archive_header ch = v3d::c_bridge::to_c_header(h);
    v3dx_archive_directory cd{};
    if (!::v3dx_decode_directory(data, size, &ch, &cd, err, sizeof(err))) { error = err; return false; }
    out = c_bridge::from_c_directory(cd);
    ::v3dx_free_archive_directory(&cd);
    error.clear();
    return true;
}

class archive_reader {
public:
    archive_reader() : impl_(::v3dx_archive_reader_create()) {}
    ~archive_reader() { ::v3dx_archive_reader_destroy(impl_); }
    archive_reader(const archive_reader&) = delete;
    archive_reader& operator=(const archive_reader&) = delete;

    bool is_open() const noexcept { return ::v3dx_archive_reader_is_open(impl_); }
    bool is_extended() const noexcept { return ::v3dx_archive_reader_is_extended(impl_); }
    ::V3dType type() const noexcept { return ::v3dx_archive_reader_type(impl_); }
    const v3d::archive_header& header() const noexcept { return header_; }
    const archive_directory& directory() const noexcept { return directory_; }

    using read_callback = std::function<bool(std::uint64_t, std::uint8_t*, std::size_t)>;

    void close() {
        ::v3dx_archive_reader_close(impl_);
        read_callback_ = {};
        header_ = {};
        directory_ = {};
        model_index_.clear();
        sound_index_.clear();
    }

    bool open(read_callback read_fn, std::uint64_t file_size, std::string& error,
              v3d_decompress_fn decompress_fn = nullptr, void* decompress_user_data = nullptr,
              const v3d_archive_limits* limits = nullptr) {
        close();
        if (!read_fn) { error = "V3DX archive reader callback is empty"; return false; }
        read_callback_ = std::move(read_fn);
        char err[256] = {};
        if (!::v3dx_archive_reader_open(impl_, &invoke_read_callback, this, file_size,
                                        decompress_fn, decompress_user_data,
                                        limits, err, sizeof(err))) {
            read_callback_ = {};
            error = err;
            return false;
        }
        sync_cache();
        error.clear();
        return true;
    }

    bool open_file(const std::string& path, std::string& error,
                   v3d_decompress_fn decompress_fn = nullptr, void* decompress_user_data = nullptr,
                   const v3d_archive_limits* limits = nullptr) {
        close();
        char err[256] = {};
        if (!::v3dx_archive_reader_open_file(impl_, path.c_str(), decompress_fn, decompress_user_data,
                                             limits, err, sizeof(err))) {
            error = err;
            return false;
        }
        sync_cache();
        error.clear();
        return true;
    }

    const v3d::model_record* find_model(const v3d::guid& id) const {
        const auto it = model_index_.find(id);
        return (it != model_index_.end()) ? &directory_.models[it->second] : nullptr;
    }

    const sound_record* find_sound(const v3d::guid& id) const {
        const auto it = sound_index_.find(id);
        return (it != sound_index_.end()) ? &directory_.sounds[it->second] : nullptr;
    }

    bool read_member(const v3d::range& member, v3d::bytes& out, std::string& error) const {
        char err[256] = {};
        const v3d_range cr = v3d::c_bridge::to_c_range(member);
        v3d_bytes cb{};
        if (!::v3dx_archive_reader_read_member(impl_, &cr, &cb, err, sizeof(err))) {
            error = err;
            return false;
        }
        out.assign(cb.data, cb.data + cb.size);
        ::v3d_free_bytes(&cb);
        error.clear();
        return true;
    }

    bool read_json(const v3d::range& member, std::string& out, std::string& error) const {
        char err[256] = {};
        const v3d_range cr = v3d::c_bridge::to_c_range(member);
        v3d_str cs{};
        if (!::v3dx_archive_reader_read_json(impl_, &cr, &cs, err, sizeof(err))) {
            error = err;
            return false;
        }
        out = v3d::c_bridge::copy_str(cs);
        ::v3d_free_str(&cs);
        error.clear();
        return true;
    }

    bool read_metadata(const v3d::model_record& model, v3d::model_metadata& out, std::string& error) const {
        char err[256] = {};
        const v3d_model_record cm = v3d::c_bridge::to_c_model_record(model);
        v3d_model_metadata cmeta{};
        if (!::v3dx_archive_reader_read_metadata(impl_, &cm, &cmeta, err, sizeof(err))) {
            error = err;
            return false;
        }
        out = v3d::c_bridge::from_c_metadata(cmeta);
        ::v3d_free_model_metadata(&cmeta);
        error.clear();
        return true;
    }

    bool read_manifest(const v3d::model_record& model, v3d::manifest& out, std::string& error) const {
        char err[256] = {};
        const v3d_model_record cm = v3d::c_bridge::to_c_model_record(model);
        v3d_manifest cman{};
        if (!::v3dx_archive_reader_read_manifest(impl_, &cm, &cman, err, sizeof(err))) {
            error = err;
            return false;
        }
        out = v3d::c_bridge::from_c_manifest(cman);
        ::v3d_free_manifest(&cman);
        error.clear();
        return true;
    }

    v3dx_archive_reader* native_handle() const noexcept { return impl_; }

private:
    static bool invoke_read_callback(void* user_data, uint64_t offset, uint8_t* dst, size_t count) {
        auto* self = static_cast<archive_reader*>(user_data);
        return (self && self->read_callback_) ? self->read_callback_(offset, dst, count) : false;
    }

    void sync_cache() {
        const v3d_archive_header* ch = ::v3dx_archive_reader_header(impl_);
        const v3dx_archive_directory* cd = ::v3dx_archive_reader_directory(impl_);
        if (ch) header_ = v3d::c_bridge::from_c_header(*ch);
        if (cd) directory_ = c_bridge::from_c_directory(*cd);
        model_index_.clear();
        sound_index_.clear();
        model_index_.reserve(directory_.models.size());
        for (std::size_t i = 0; i < directory_.models.size(); ++i) {
            model_index_.emplace(directory_.models[i].uuid, i);
        }
        sound_index_.reserve(directory_.sounds.size());
        for (std::size_t i = 0; i < directory_.sounds.size(); ++i) {
            sound_index_.emplace(directory_.sounds[i].uuid, i);
        }
    }

    v3dx_archive_reader* impl_ = nullptr;
    read_callback read_callback_;
    v3d::archive_header header_{};
    archive_directory directory_{};
    std::unordered_map<v3d::guid, std::size_t, v3d::guid_hash> model_index_;
    std::unordered_map<v3d::guid, std::size_t, v3d::guid_hash> sound_index_;
};

class archive_writer {
public:
    archive_writer() : impl_(::v3dx_archive_writer_create()) {}
    ~archive_writer() { ::v3dx_archive_writer_destroy(impl_); }
    archive_writer(const archive_writer&) = delete;
    archive_writer& operator=(const archive_writer&) = delete;

    bool open_file(const std::string& path, std::string& error) {
        char err[256] = {};
        if (!::v3dx_archive_writer_open_file(impl_, path.c_str(), err, sizeof(err))) {
            error = err;
            return false;
        }
        error.clear();
        return true;
    }

    bool add_member(const std::string& name, const v3d::bytes& data, v3d::range& out, std::string& error) {
        char err[256] = {};
        v3d_range cr{};
        if (!::v3dx_archive_writer_add_member(impl_, name.c_str(), data.data(), data.size(), &cr, err, sizeof(err))) {
            error = err;
            return false;
        }
        out = v3d::c_bridge::from_c_range(cr);
        ::v3d_free_range(&cr);
        error.clear();
        return true;
    }

    bool add_json(const std::string& name, const std::string& json, v3d::range& out, std::string& error) {
        char err[256] = {};
        v3d_range cr{};
        if (!::v3dx_archive_writer_add_json(impl_, name.c_str(), json.data(), json.size(), &cr, err, sizeof(err))) {
            error = err;
            return false;
        }
        out = v3d::c_bridge::from_c_range(cr);
        ::v3d_free_range(&cr);
        error.clear();
        return true;
    }

    bool finish(const archive_directory& directory, const v3d::guid& build_id, std::string& error) {
        char err[256] = {};
        c_bridge::directory_view dv(directory);
        if (!::v3dx_archive_writer_finish(impl_, &dv.c, v3d::c_bridge::to_c(build_id), err, sizeof(err))) {
            error = err;
            return false;
        }
        error.clear();
        return true;
    }

    v3dx_archive_writer* native_handle() const noexcept { return impl_; }

private:
    v3dx_archive_writer* impl_ = nullptr;
};


struct custom_node_entry {
    std::string key;
    std::uint32_t flags = 0;
    v3d::bytes data;
};

struct custom_node_view {
    std::string key;
    std::uint32_t flags = 0;
    const std::uint8_t* data = nullptr;
    std::uint64_t data_length = 0;
};

inline bool probe_archive_type(const std::uint8_t* header_bytes, std::size_t size,
                               ::V3dType& out_type, std::string& error,
                               bool* out_is_extended = nullptr) {
    char err[256] = {};
    if (!::v3dx_probe_archive_type(header_bytes, size, &out_type, out_is_extended, err, sizeof(err))) {
        error = err;
        return false;
    }
    error.clear();
    return true;
}

inline bool probe_archive_type_file(const std::string& path, ::V3dType& out_type,
                                    std::string& error, bool* out_is_extended = nullptr) {
    char err[256] = {};
    if (!::v3dx_probe_archive_type_file(path.c_str(), &out_type, out_is_extended, err, sizeof(err))) {
        error = err;
        return false;
    }
    error.clear();
    return true;
}

inline bool encode_custom_nodes(const std::vector<custom_node_entry>& nodes,
                                v3d::bytes& out, std::string& error) {
    char err[256] = {};
    std::vector<v3dx_custom_node> cn;
    cn.reserve(nodes.size());
    for (const auto& n : nodes) {
        if (!::v3dx_custom_node_key_valid(n.key.data(), n.key.size())) {
            error = "V3DX custom node key is empty or exceeds 63 bytes";
            return false;
        }
        v3dx_custom_node entry{};
        std::memcpy(entry.key, n.key.data(), n.key.size());
        entry.flags = n.flags;
        entry.data.data = const_cast<std::uint8_t*>(n.data.empty() ? nullptr : n.data.data());
        entry.data.size = n.data.size();
        entry.data.capacity = n.data.size();
        cn.push_back(entry);
    }
    v3d_bytes cb{};
    if (!::v3dx_encode_custom_nodes(cn.empty() ? nullptr : cn.data(), cn.size(), &cb, err, sizeof(err))) {
        error = err;
        return false;
    }
    out.assign(cb.data, cb.data + cb.size);
    ::v3d_free_bytes(&cb);
    error.clear();
    return true;
}

inline bool encode_custom_node(const std::string& key, std::uint32_t flags,
                               const std::uint8_t* data, std::size_t data_len,
                               v3d::bytes& out, std::string& error) {
    char err[256] = {};
    v3d_bytes cb{};
    if (!::v3dx_custom_node_key_valid(key.data(), key.size())) {
        error = "Invalid V3DX custom node key";
        return false;
    }
    if (!::v3dx_encode_custom_node(key.c_str(), flags, data, data_len, &cb, err, sizeof(err))) {
        error = err;
        return false;
    }
    out.assign(cb.data, cb.data + cb.size);
    ::v3d_free_bytes(&cb);
    error.clear();
    return true;
}

inline bool find_custom_node(const std::uint8_t* stream, std::size_t stream_size,
                             const std::string& key, custom_node_view& out_view,
                             std::string& error) {
    char err[256] = {};
    v3dx_custom_node_view cv{};
    if (!::v3dx_custom_node_find(stream, stream_size, key.c_str(), &cv, err, sizeof(err))) {
        error = err;
        return false;
    }
    out_view.key = cv.key;
    out_view.flags = cv.flags;
    out_view.data = cv.data;
    out_view.data_length = cv.data_length;
    error.clear();
    return true;
}

template <typename Fn>
inline bool for_each_custom_node(const std::uint8_t* stream, std::size_t stream_size,
                                 Fn&& fn, std::string& error) {
    char err[256] = {};
    v3dx_custom_node_cursor cur{};
    if (!::v3dx_custom_node_cursor_init(stream, stream_size, &cur, err, sizeof(err))) {
        error = err;
        return false;
    }
    for (;;) {
        v3dx_custom_node_view cv{};
        bool has_node = false;
        if (!::v3dx_custom_node_cursor_next(&cur, &cv, &has_node, err, sizeof(err))) {
            error = err;
            return false;
        }
        if (!has_node) break;
        custom_node_view view;
        view.key = cv.key;
        view.flags = cv.flags;
        view.data = cv.data;
        view.data_length = cv.data_length;
        if (!fn(view)) break;
    }
    error.clear();
    return true;
}

/* Attaches or replaces the 'CNOD' custom-node stream on a v3d::model_metadata object. */
inline bool set_metadata_custom_nodes(v3d::model_metadata& meta,
                                      const std::vector<custom_node_entry>& nodes,
                                      std::string& error) {
    if (nodes.empty()) {
        meta.extensions.erase(V3DX_EXT_TAG_CUSTOM_NODES);
        error.clear();
        return true;
    }
    if (meta.extensions.size() >= V3D_LIMIT_MAX_EXTENSIONS && !meta.extensions.count(V3DX_EXT_TAG_CUSTOM_NODES)) {
        error = "V3D metadata extension limit exceeded";
        return false;
    }
    v3d::bytes encoded;
    if (!encode_custom_nodes(nodes, encoded, error)) return false;
    meta.extensions[V3DX_EXT_TAG_CUSTOM_NODES] = std::move(encoded);
    error.clear();
    return true;
}

/* Zero-copy lookup of a custom node inside v3d::model_metadata's 'CNOD' TLV extension. */
inline bool find_metadata_custom_node(const v3d::model_metadata& meta,
                                      const std::string& key,
                                      custom_node_view& out_view,
                                      std::string& error) {
    const auto it = meta.extensions.find(V3DX_EXT_TAG_CUSTOM_NODES);
    if (it != meta.extensions.end() && !it->second.empty()) {
        return find_custom_node(it->second.data(), it->second.size(), key, out_view, error);
    }
    error.clear();
    return false;
}

struct ai_tensor {
    std::string name;
    std::uint8_t dtype = V3DX_AI_DTYPE_FP32;
    std::uint8_t rank = 1;
    std::array<std::uint32_t, 4> shape{{0, 0, 0, 0}};
    float scale = 1.0f;
    std::int32_t zero_point = 0;
    v3d::bytes data;
};

struct ai_model_asset {
    std::string name;
    std::uint8_t arch = V3DX_AI_ARCH_MLP;
    std::uint8_t accel_hint = V3DX_AI_ACCEL_AUTO;
    std::uint8_t activation = V3DX_AI_ACT_RELU;
    std::uint32_t input_dim = 0;
    std::uint32_t latent_dim = 0;
    std::uint32_t output_dim = 0;
    std::string config_json;
    std::vector<ai_tensor> tensors;
    v3d::bytes external_blob;
};

inline bool encode_ai_model(const ai_model_asset& m, v3d::bytes& out, std::string& error) {
    char err[256] = {};
    std::vector<v3dx_ai_tensor> ct;
    ct.reserve(m.tensors.size());
    for (const auto& t : m.tensors) {
        v3dx_ai_tensor x{};
        x.name = v3d::c_bridge::borrow_str(t.name);
        x.dtype = t.dtype;
        x.rank = t.rank;
        for (int i = 0; i < 4; ++i) x.shape[i] = t.shape[i];
        x.scale = t.scale;
        x.zero_point = t.zero_point;
        x.data.data = const_cast<uint8_t*>(t.data.empty() ? nullptr : t.data.data());
        x.data.size = t.data.size();
        ct.push_back(x);
    }
    v3dx_ai_model_asset cm{};
    cm.name = v3d::c_bridge::borrow_str(m.name);
    cm.arch = m.arch;
    cm.accel_hint = m.accel_hint;
    cm.activation = m.activation;
    cm.input_dim = m.input_dim;
    cm.latent_dim = m.latent_dim;
    cm.output_dim = m.output_dim;
    cm.config_json = v3d::c_bridge::borrow_str(m.config_json);
    cm.tensors = ct.empty() ? nullptr : ct.data();
    cm.tensor_count = ct.size();
    cm.external_blob.data = const_cast<uint8_t*>(m.external_blob.empty() ? nullptr : m.external_blob.data());
    cm.external_blob.size = m.external_blob.size();
    v3d_bytes cb{};
    if (!::v3dx_encode_ai_model(&cm, &cb, err, sizeof(err))) { error = err; return false; }
    out.assign(cb.data, cb.data + cb.size);
    ::v3d_free_bytes(&cb);
    error.clear();
    return true;
}

inline bool decode_ai_model(const std::uint8_t* data, std::size_t size, ai_model_asset& out, std::string& error) {
    char err[256] = {};
    v3dx_ai_model_asset cm{};
    if (!::v3dx_decode_ai_model(data, size, &cm, err, sizeof(err))) { error = err; return false; }
    ai_model_asset res;
    res.name = v3d::c_bridge::copy_str(cm.name);
    res.arch = cm.arch;
    res.accel_hint = cm.accel_hint;
    res.activation = cm.activation;
    res.input_dim = cm.input_dim;
    res.latent_dim = cm.latent_dim;
    res.output_dim = cm.output_dim;
    res.config_json = v3d::c_bridge::copy_str(cm.config_json);
    res.tensors.reserve(cm.tensor_count);
    for (size_t i = 0; i < cm.tensor_count; ++i) {
        ai_tensor t;
        t.name = v3d::c_bridge::copy_str(cm.tensors[i].name);
        t.dtype = cm.tensors[i].dtype;
        t.rank = cm.tensors[i].rank;
        for (int j = 0; j < 4; ++j) t.shape[j] = cm.tensors[i].shape[j];
        t.scale = cm.tensors[i].scale;
        t.zero_point = cm.tensors[i].zero_point;
        if (cm.tensors[i].data.data && cm.tensors[i].data.size > 0) {
            t.data.assign(cm.tensors[i].data.data, cm.tensors[i].data.data + cm.tensors[i].data.size);
        }
        res.tensors.push_back(std::move(t));
    }
    if (cm.external_blob.data && cm.external_blob.size > 0) {
        res.external_blob.assign(cm.external_blob.data, cm.external_blob.data + cm.external_blob.size);
    }
    ::v3dx_free_ai_model(&cm);
    out = std::move(res);
    error.clear();
    return true;
}

} // namespace v3dx

#endif /* __cplusplus */

#endif /* V3DX_H_INCLUDED */
