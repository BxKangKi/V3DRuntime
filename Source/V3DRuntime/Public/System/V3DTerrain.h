// Copyright © 2026 BxKangKi. Licensed under the MIT License.
#pragma once
#include "CoreMinimal.h"
#include "System/WorldBakedData.h"
class UMaterialInterface;
class UObject;
class UStaticMesh;
class UglTFRuntimeAsset;

/** glTF authoring convention, independent of Unreal's transient material-object names. */
namespace V3DTerrain
{
    V3DRUNTIME_API bool IsTerrainName(const FString& Name);
    V3DRUNTIME_API bool SourceHasTerrain(UglTFRuntimeAsset* Source);
    V3DRUNTIME_API bool IsPaletteMaterial(const FGWorldBakedMaterial& Material);
    /** Checks the four array parameters before accepting a configured palette parent. Game-thread only. */
    V3DRUNTIME_API bool IsCompatibleMaterial(UMaterialInterface* Material);
    /** Resolves the terrain base material path from the central AssetRegistry (with GConfig/default fallback). */
    V3DRUNTIME_API FString ResolveMaterialPath(const UObject* WorldContextObject = nullptr);
    /** Loads the registry, configured or shipped terrain base material on the game thread. */
    V3DRUNTIME_API UMaterialInterface* ResolveMaterial(const UObject* WorldContextObject = nullptr,
        const FString& ArchiveMaterialPath = FString());
    /**
     * Called after source capture and before archive metadata. .terrain explicitly selects
     * opaque, single-sided, default-lit surfaces with linear RGBA layer weights. Clearcoat,
     * other extra lighting lobes and valid alpha/doubleSided flags are ignored after validation.
     * Valid source samplers are normalized to repeat/trilinear arrays with rebuilt mip chains.
     * Unknown shaders and legacy diffuse/glossiness keep the original materials for the whole
     * model and emit a warning. Invalid source factors/references still fail.
     * Required images decode directly from source texture indices into a capped CPU cache;
     * captured material defaults/overrides and platform GPU normal encodings are not sources.
     * A warm texture-cache return is resolved through its source image, rather than treated
     * as an image decode failure or copied back from a platform-encoded GPU texture.
     * Large pure pixel conversions run in parallel; UObject/material resolution stays on the caller.
     */
    V3DRUNTIME_API bool Bake(UglTFRuntimeAsset* Source, FGWorldBakedModel& Model, FString& Error, const UObject* WorldContextObject = nullptr,
        int32 BuildTextureResolution = 1024, bool bFlipNormalGreen = false);

    /** Compact CPU-side terrain weight geometry for O(1) spatial barycentric footstep sampling. */
    struct V3DRUNTIME_API FTerrainWeightMesh
    {
        TArray<FVector3f> Positions;
        TArray<FColor> LinearWeights;
        TArray<uint32> Indices;
        FVector2f GridMin = FVector2f::ZeroVector;
        float InvCellSizeX = 1.0f;
        float InvCellSizeY = 1.0f;
        int32 GridResX = 1;
        int32 GridResY = 1;
        TArray<TArray<int32>> CellTriangles;

        void BuildGrid();
        bool SampleAtLocalPoint(const FVector& LocalPos, float OutWeights[4]) const;
    };

    V3DRUNTIME_API void RegisterTerrainWeightMesh(const UStaticMesh* Mesh, TSharedPtr<FTerrainWeightMesh> WeightMesh);
    V3DRUNTIME_API bool SampleTerrainWeightMesh(const UStaticMesh* Mesh, const FVector& LocalPos, float OutWeights[4]);
}
