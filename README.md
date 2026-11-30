# V3DRuntime

An Unreal Engine runtime plugin providing the portable V3D binary format, Unreal archive/mesh/texture loaders, and terrain and impostor material shaders.

- **Version**: `1.0.0`
- **Category**: `Rendering`
- **Module Type**: `Runtime` (`LoadingPhase: PostConfigInit`)
- **Shader Virtual Path**: `/V3D` → `Shaders/`
- **License**: MIT License (Copyright © 2026 BxKangKi)

## Key Features

- **Portable V3D Binary Format (`Public/Format/v3d.h`, Spec `1.0.0`)**
  - Engine-agnostic single-header C++17 format with zero external dependencies beyond the C++ standard library.
  - Uses explicit little-endian integers, IEEE-754 binary32/64 floats, and length-prefixed UTF-8 strings.
  - Coordinate convention: centimeters, left-handed Z-up (`+X` forward, `+Y` right, `+Z` up), `XYZW` quaternion order, and Scale → Rotate → Translate transform composition.
  - Supports meshes, skins, animations, materials, terrain blend & instance chunk streaming storage, layered/mipped textures, manifests, zlib-compressed archives (`archive_reader` / `archive_writer`), and **V3S (Virtual 3D Script)** bytecode (`'V3SC'`).
- **Unreal Runtime Policies (`Public/System/V3DRuntimePolicy.h`)**
  - Encapsulates Unreal-specific material modes, build texture budgets, instance capture plans, and `V3D.Internal.*` parameter validation cleanly separated from `v3d.h`.
- **V3S (Virtual 3D Script) Runtime (`Public/Script/V3DScriptSubsystem.h`, `V3DScriptComponent.h`)**
  - Executes compiled V3S bytecode or source scripts on actors (`UV3DScriptComponent`) and at world scope (`UV3DScriptSubsystem`) with variables, conditionals, loops, vector/axis math, transform control, actor spawn/destroy, material/MID overrides, skeletal animation playback, audio, physics impulses, and custom events.
- **World Archive & Baked Asset Pipeline**
  - Includes glTF/GLB validation (`GlbValidation`) and source import (`SourceModelImport`), archive codecs (`WorldArchive`, `WorldArchiveCodec`), baked model/texture/mip providers (`WorldBakedData`, `WorldBakedModelAsset`, `WorldBakedTexture`), and asynchronous static mesh finalization (`WorldGeneratedStaticMeshContext`).
- **4-Layer Terrain Baking & Shading (`V3DTerrain`, `v3d.ush`)**
  - Follows the glTF `.terrain` authoring convention to bake BaseColor, Normal, ORM (Occlusion/Roughness/Metallic), and Emissive textures into 4-slice `Texture2DArray` assets.
  - Provides `V3D_SampleTerrain` in HLSL to blend all four layers by vertex RGBA weights with consistent UV derivatives (`ddx`/`ddy`).
- **Hemi-Octahedral Impostor System (`V3DImpostor`, `v3d.ush`)**
  - Captures an `N×N` (default `8×8`, `32px` per frame) hemi-octahedral atlas (BaseColor+Alpha, WorldNormal+Roughness) into a 2-slice `Texture2DArray` at build time and attaches a 2-triangle billboard quad to the last LOD slot of eligible static mesh groups.
- **Streaming Budget, Runtime Safety & File I/O (`FV3DStreamingBudget`, `FV3DRuntimeSafety`, `FSafeFileIO`)**
  - Manages admission leases (`FLease` / `FPermit`) across disk reads, decoded payloads, and native finalization, along with per-frame scene work time budgets.
  - Provides safe async file/JSON I/O (`FSafeFileIO`) and clean flush/reset handling on module shutdown, Live Coding, and Hot Reload.
- **Simulator, Character & Gravity Field Schemas**
  - Includes character bone schemas (`CharacterBoneSchema`), gravity field types and math (`GravityFieldTypes`), model/sound JSON definitions (`ModelDefinitionJson`, `SoundDefinitionJson`), project build policies and scripts, surface/footstep configs (`WorldSurfaceConfig`), and simulation command triggers (`SimulationCommandConfig`).

## Requirements & Dependencies

### Plugin Dependencies (`V3DRuntime.uplugin`)
- `glTFRuntime` (Enabled)
- `ShaderLibrary` (Enabled)

### Module Dependencies (`V3DRuntime.Build.cs`)
- **Public**: `Core`, `CoreUObject`, `Engine`, `Json`, `glTFRuntime`
- **Private**: `Projects`, `RenderCore`, `RHI`, `PhysicsCore`, `HTTP`, `JsonUtilities` and the engine-provided `zlib` library

## Installation & Setup

1. Copy the `V3DRuntime` folder into your Unreal project's `Plugins/` directory.
2. Ensure both `glTFRuntime` and `ShaderLibrary` are installed and enabled in your project.
3. Enable **V3D Runtime** in your `.uproject` file or via **Edit → Plugins** in the Unreal Editor.
4. To access the C++ API, add `"V3DRuntime"` to your module's `*.Build.cs`.

> **Note (`Config/DefaultV3DRuntime.ini`)**: Current schema only. Rebuild existing assets and `.v3d` archives against this release.

## Directory Structure

```text
V3DRuntime/
├── V3DRuntime.uplugin
├── Config/
│   └── DefaultV3DRuntime.ini
├── Shaders/
│   └── v3d.ush                        # 4-layer terrain sampling & octahedral impostor HLSL
├── Content/
│   ├── Materials/
│   │   ├── M_V3D_Impostor.uasset
│   │   ├── T_V3D_DefautArray.uasset
│   │   └── Functions/
│   │       ├── MF_V3D_Impostor.uasset
│   │       ├── MF_V3D_PBR.uasset
│   │       └── MF_V3D_Terrain.uasset
│   ├── Meshes/
│   │   └── SM_Impostor.uasset
│   └── Textures/                      # Default normal, constant, and array textures
└── Source/V3DRuntime/
    ├── V3DRuntime.Build.cs
    ├── Public/
    │   ├── V3DRuntimeServices.h       # Optional application policy hooks
    │   ├── Format/v3d.h               # Portable C++17 single-header V3D format
    │   ├── Character/                 # CharacterBoneSchema
    │   ├── Gravity/                   # GravityFieldTypes
    │   ├── Model/                     # ModelData, animation, material defaults & overrides
    │   ├── Script/                    # V3S (Virtual 3D Script) Unreal subsystem & actor component
    │   ├── Simulator/                 # Asset, model, and sound JSON definitions
    │   └── System/                    # Archive, BakedData, Terrain, Impostor, StreamingBudget, SafeFileIO, etc.
    └── Private/
        ├── V3DRuntimeModule.cpp       # /V3D shader mapping registration & lifecycle management
        └── ...
```

## Usage

### 1. Optional Application Policy Hooks
The plugin works independently with safe defaults. On the game thread, you can optionally override the maximum texture resolution (default: `2048`) or terrain base material path via `FV3DRuntimeServices`:

```cpp
#include "V3DRuntimeServices.h"

FV3DRuntimeServices::TextureLimit = [](const UObject* Context) -> int32
{
    return 1024;
};

FV3DRuntimeServices::TerrainPath = [](const UObject* Context) -> FString
{
    return TEXT("/Game/Materials/M_CustomTerrain.M_CustomTerrain");
};
```

### 2. Including HLSL Shaders (`/V3D/v3d.ush`)
On module startup, `Shaders/` is automatically mapped to `/V3D`. Include it in Material Custom nodes or HLSL shaders:

```hlsl
#include "/V3D/v3d.ush"
```

| Function | Purpose |
| :--- | :--- |
| `V3D_SampleTerrain` | Pixel-stage 4-slice `Texture2DArray` terrain sampling (BaseColor, Normal, ORM, Emissive) blended by vertex RGBA weights |
| `V3D_TerrainWeightDebug` | Debug visualization of normalized vertex RGBA terrain weights |
| `V3D_ImpostorWPO_VS` / `V3D_ImpostorBillboardWPO` | Octahedral impostor billboard World Position Offset calculation |
| `V3D_SampleImpostorArray_PS` | Hemi-octahedral impostor atlas array sampling |


## License

MIT License — Copyright © 2026 BxKangKi
