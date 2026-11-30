# V3DRuntime

An Unreal Engine 5 runtime plugin providing the pure C11 portable V3D/V3DX binary formats, Lua 5.5 scripting runtime, on-device AI & road-graph navigation subsystems, world archive/mesh/texture loaders, streaming budget controls, and terrain/impostor material shaders.

- **Version**: `1.0.0` (Format Spec Revision `1`)
- **Category**: `Rendering`
- **Module Type**: `Runtime` (`LoadingPhase: PostConfigInit`)
- **Shader Virtual Path**: `/V3D` → `Shaders/`
- **License**: MIT License (Copyright © 2026 BxKangKi)

## Key Features

- **Pure 3D Binary Format (`Public/Format/v3d.h`, `Private/Format/v3d.c`)**
  - Engine-agnostic pure C11 `.v3d` specification (Spec `1` / `1.0.0`) with zero external dependencies beyond the C standard library, plus an optional C++17 inline facade (`v3d::*`).
  - Version-free magic identifiers (`Virtual3d`, `V3DC`, `V3DK`), explicit little-endian integers, IEEE-754 binary32/64 floats, and length-prefixed UTF-8 strings.
  - Coordinate convention: centimeters, left-handed Z-up (`+X` forward, `+Y` right, `+Z` up), `XYZW` quaternion order, and Scale → Rotate → Translate transform composition.
  - Supports meshes, skins, animations, materials, terrain blend & instance streaming chunks, layered/mipped textures (BC1/BC3/BC5/ETC2/EAC decoders and byte-layout helpers), manifests, TLV metadata extensions, ChaCha20-Poly1305 / PBKDF2-HMAC-SHA256 / `.v3k` crypto, and zlib-compressed archives.
- **Extended Archive & AI Model Format (`Public/Format/v3dx.h`, `Private/Format/v3dx.c`)**
  - Layers on `v3d.h` to package project data (`V3dType` `0` = World, `1` = Module), fixed-key skip-by-length custom node streams (`CSTM`/`CNOD`), JSON configs, model/sound definitions, RIFF WAVE audio, and quantized AI models (`FP32`/`FP16`/`INT8`/`INT4` tensors & linear/MLP inference) into `.v3dx` archives (`Virtual3dx`), while also reading pure `.v3d`.
  - Paired with `V3DRuntimeCustomNodes` for Unreal-side custom node dispatch and `V3DProjectSpec` for project naming, directory, and archive member validation.
- **Embedded Lua 5.5 Scripting Runtime (`Public/Format/v3dlua.h`, `Public/Script/*`)**
  - Compiles the embedded Lua 5.5 C runtime (`Public/Format/lua/`, `Private/Format/lua/`) via UBT and packages scripts as `LUAC` v1 members under `scripts/<name>.luac`.
  - `FV3DLuaVM`, `UV3DScriptSubsystem`, and `UV3DScriptComponent` implement `v3d::lua_api::host_interface` to bind `model()`, `m.transform.*`, `m.physics.*`, `m.material.*`, `m.anim.*`, `player`, `world`, `sound`, `input`, `hud`, `chat`, `state`, `timer`, `vec3`, `expose()`, and worker-partitioned parallel execution (`parallel.for_chunks`) with per-invocation instruction-budget guards.
- **On-Device AI, Tagging & Road Navigation (`V3DAISubsystem`, `V3DAINavigationSubsystem`, `V3DTagSubsystem`)**
  - `UV3DAISubsystem` loads and runs `.v3dx` quantized AI models directly on CPU without external ML frameworks.
  - `UV3DTagSubsystem` indexes models, materials, and scene primitives by user-defined tags with automatic weak-pointer pruning across streaming sessions and exposes spatial surface queries (`tag.getSurfaces`).
  - `UV3DAINavigationSubsystem` provides clean Unreal `NavigationSystem` (NavMesh) pathfinding and actor movement (`nav.moveTo`, `nav.stop`, `nav.isMoving`, `nav.findPath`).
- **World Archive, Baked Assets & Texture Pipeline**
  - Includes glTF/GLB validation (`GlbValidation`) and source import (`SourceModelImport`), archive codecs (`WorldArchive`, `WorldArchiveCodec`), baked model/texture/mip providers (`WorldBakedData`, `WorldBakedModelAsset`, `WorldBakedTexture`), texture compression/array/layout utilities (`V3DTextureCompression`, `V3DMaterialTextureArray`, `V3DTextureByteLayout`), and asynchronous static mesh finalization (`WorldGeneratedStaticMeshContext`).
- **4-Layer Terrain & Hemi-Octahedral Impostors (`V3DTerrain`, `V3DImpostor`, `Shaders/v3d.ush`)**
  - Bakes 4-layer splat terrain palettes and hemi-octahedral impostors onto the final LOD slot while preserving all authored `;LOD0`–`;LOD3` geometry.
  - Bakes `.terrain` glTF layers (BaseColor, Normal, ORM, Emissive) into 4-slice `Texture2DArray` assets sampled in HLSL via `V3D_SampleTerrain` using vertex RGBA weights and explicit UV derivatives (`ddx`/`ddy`).
  - Captures `N×N` (default `8×8`, `32px` per frame) hemi-octahedral impostor atlases into 2-slice `Texture2DArray` assets attached as 2-triangle billboard LODs.
- **Streaming Budget, Runtime Safety, Auth & File I/O**
  - `FV3DStreamingBudget` manages memory and per-frame scene-work leases (`FLease`/`FPermit`) across disk reads, decoded payloads, and mesh/texture finalization.
  - `FV3DRuntimeSafety`, `FSafeFileIO`, `FV3DRuntimePolicy`, and `V3DOnlineAuth` provide atomic file/JSON I/O, lifecycle flush on shutdown/Hot Reload/Live Coding, and online authentication helpers.
- **Character, Gravity & Simulator Schemas**
  - `CharacterBoneSchema`, `GravityFieldTypes`, `ModelDefinitionJson`, `SoundDefinitionJson`, `SimulationCommandConfig`, `ProjectScripts`, `ProjectTypes`, and `WorldSurfaceConfig`.

## Format Synchronization

`V3DRuntime` uses Spec Revision `1` and version `1.0.0`. The portable format sources (`v3d.c`, `v3dx.c`, `v3dlua.c`), headers (`v3d.h`, `v3dx.h`, `v3dlua.h`), embedded Lua 5.5 sources, and `Shaders/v3d.ush` stay synchronized with the standalone `v3d-format` package.

## Requirements & Dependencies

### Plugin Dependencies (`V3DRuntime.uplugin`)
- `glTFRuntime` (Enabled)
- `ShaderLibrary` (Enabled)

### Module Dependencies (`V3DRuntime.Build.cs`)
- **Public**: `Core`, `CoreUObject`, `Engine`, `Json`, `glTFRuntime`
- **Private**: `Projects`, `RenderCore`, `RHI`, `PhysicsCore`, `HTTP`, `JsonUtilities`, `InputCore`, `NavigationSystem`, and engine-provided `zlib`

## Directory Structure

```text
V3DRuntime/
├── V3DRuntime.uplugin
├── Config/
│   └── DefaultV3DRuntime.ini
├── Shaders/
│   └── v3d.ush                        # 4-layer terrain sampling & octahedral impostor HLSL
├── Content/
│   ├── Materials/                     # M_V3D_Impostor, MF_V3D_Impostor, MF_V3D_PBR, MF_V3D_Terrain
│   ├── Meshes/                        # SM_Impostor
│   └── Textures/                      # Default normal, constant, and array textures
└── Source/V3DRuntime/
    ├── V3DRuntime.Build.cs
    ├── Public/
    │   ├── V3DRuntimeServices.h       # Optional application policy hooks
    │   ├── Format/                    # Pure C11 v3d.h, v3dx.h, v3dlua.h + embedded Lua 5.5 headers
    │   ├── Character/                 # CharacterBoneSchema
    │   ├── Gravity/                   # GravityFieldTypes
    │   ├── Model/                     # ModelData, animation, material defaults & overrides
    │   ├── Script/                    # Lua 5.5 VM, Unreal host bridge, subsystem & component
    │   ├── Simulator/                 # Asset, model, and sound JSON definitions
    │   └── System/                    # Archive, BakedData, AI, Navigation, Tags, Terrain, Impostor, StreamingBudget, SafeFileIO, etc.
    └── Private/
        ├── Format/                    # Pure C11 v3d.c, v3dx.c, v3dlua.c + embedded Lua 5.5 C sources
        ├── V3DRuntimeModule.cpp       # /V3D shader mapping registration & lifecycle management
        └── ...
```

## Usage

### 1. Application Policy Hooks
Override runtime limits or default materials on the game thread via `FV3DRuntimeServices`:

```cpp
#include "V3DRuntimeServices.h"

FV3DRuntimeServices::TextureLimit = [](const UObject* Context) -> int32 { return 1024; };
FV3DRuntimeServices::TerrainPath  = [](const UObject* Context) -> FString
{
    return TEXT("/Game/Materials/M_CustomTerrain.M_CustomTerrain");
};
```

### 2. HLSL Shaders (`/V3D/v3d.ush`)
`Shaders/` is automatically mapped to `/V3D` at module startup:

```hlsl
#include "/V3D/v3d.ush"
```

| Function | Purpose |
| :--- | :--- |
| `V3D_SampleTerrain` | Pixel-stage 4-slice `Texture2DArray` terrain sampling blended by vertex RGBA weights |
| `V3D_TerrainWeightDebug` | Debug visualization of normalized vertex RGBA terrain weights |
| `V3D_ImpostorWPO_VS` / `V3D_ImpostorBillboardWPO` | Octahedral impostor billboard World Position Offset calculation |

## License

MIT License. Copyright © 2026 BxKangKi.
