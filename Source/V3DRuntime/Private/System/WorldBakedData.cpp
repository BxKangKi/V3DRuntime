// Copyright © 2026 BxKangKi. Licensed under the MIT License.

/**
 * @file WorldBakedData.cpp
 * Role: Defines this source unit's responsibility within V3DSimulator.
 * Key responsibilities: Implements the behavior exposed by this source unit's public API.
 * UObject and Actor access stays on the game thread; worker tasks receive detached native data only.
 */

#include "System/WorldBakedData.h"

#include "Character/CharacterBoneSchema.h"

#include "Animation/Skeleton.h"
#include "Engine/Texture2D.h"
#include "Materials/Material.h"
#include "Materials/MaterialInterface.h"
#include "Misc/ScopeExit.h"
#include "PixelFormat.h"
#include "Format/v3d.h"
#include "System/V3DRuntimePolicy.h"
#include "Serialization/BulkData.h"
#include "glTFRuntimeAsset.h"
#include "glTFRuntimeParser.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"
#if WITH_DEV_AUTOMATION_TESTS
#include "Materials/MaterialInstanceDynamic.h"
#include "Misc/AutomationTest.h"
#include "UObject/StrongObjectPtr.h"
#endif

#include <type_traits>

namespace WorldBakedDataPrivate
{
    constexpr int32 MaxMeshes = v3d::limits::max_scene_meshes;
    constexpr int32 MaxPrimitivesPerMesh = v3d::limits::max_primitives;
    constexpr int32 MaxVerticesPerPrimitive = v3d::limits::max_vertices;
    constexpr int32 MaxIndicesPerPrimitive = v3d::limits::max_indices;
    constexpr int32 MaxUvChannels = v3d::limits::max_uv_sets;
    constexpr int32 MaxJointSets = v3d::limits::max_skin_sets;
    constexpr int32 MaxMorphTargets = v3d::limits::max_morph_targets;
    constexpr int32 MaxBones = v3d::limits::max_bones;
    constexpr int32 MaxMaterials = v3d::limits::max_manifest_entries;
    constexpr int32 MaxTextures = v3d::limits::max_manifest_entries;
    constexpr int32 MaxTextureMips = v3d::limits::max_texture_mips;
    constexpr int32 MaxMaterialParameters = v3d::limits::max_material_params;
    constexpr int32 MaxAdditionalTransforms = v3d::limits::max_transforms;
    constexpr int64 MaxTextureMipBytes = v3d::limits::max_texture_mip_bytes;

    bool IsFiniteVector2f(const FVector2f& Value)
    {
        return FMath::IsFinite(Value.X) && FMath::IsFinite(Value.Y);
    }

    bool IsFiniteVector3f(const FVector3f& Value)
    {
        return FMath::IsFinite(Value.X) && FMath::IsFinite(Value.Y)
            && FMath::IsFinite(Value.Z);
    }

    bool IsFiniteVector4f(const FVector4f& Value)
    {
        return FMath::IsFinite(Value.X) && FMath::IsFinite(Value.Y)
            && FMath::IsFinite(Value.Z) && FMath::IsFinite(Value.W);
    }

    bool IsFiniteColor(const FLinearColor& Value)
    {
        return FMath::IsFinite(Value.R) && FMath::IsFinite(Value.G)
            && FMath::IsFinite(Value.B) && FMath::IsFinite(Value.A);
    }

    bool IsPersistentCookedAsset(const UObject* Object)
    {
        const UPackage* Package = IsValid(Object) ? Object->GetOutermost() : nullptr;
        return Package && Object->IsAsset() && Object != GetTransientPackage()
            && Package != GetTransientPackage()
            // UE 5.8 no longer exposes a PKG_Transient package flag. Transient objects are
            // identified by RF_Transient and/or by living in the transient package itself.
            && !Object->HasAnyFlags(RF_Transient);
    }

    bool IsFiniteTransform(const FTransform& Value)
    {
        const FQuat Rotation = Value.GetRotation();
        return !Value.ContainsNaN() && Rotation.IsNormalized()
            && FMath::IsFinite(Value.GetLocation().X)
            && FMath::IsFinite(Value.GetLocation().Y)
            && FMath::IsFinite(Value.GetLocation().Z)
            && FMath::IsFinite(Value.GetScale3D().X)
            && FMath::IsFinite(Value.GetScale3D().Y)
            && FMath::IsFinite(Value.GetScale3D().Z);
    }

    /** Removes invalid and zero-area triangles before they reach Chaos collision cooking. */
    void SanitizeTriangleIndices(
        const TArray<FVector>& Positions,
        const int32 PrimitiveMode,
        const TArray<uint32>& SourceIndices,
        TArray<uint32>& OutIndices)
    {
        if (PrimitiveMode != 4 || SourceIndices.Num() < 3 || (SourceIndices.Num() % 3) != 0)
        {
            OutIndices = SourceIndices;
            return;
        }

        OutIndices.Reset(SourceIndices.Num());
        const uint32 VertexCount = static_cast<uint32>(Positions.Num());
        for (int32 Index = 0; Index < SourceIndices.Num(); Index += 3)
        {
            const uint32 A = SourceIndices[Index];
            const uint32 B = SourceIndices[Index + 1];
            const uint32 C = SourceIndices[Index + 2];
            if (A >= VertexCount || B >= VertexCount || C >= VertexCount
                || A == B || B == C || C == A)
            {
                continue;
            }

            const FVector EdgeAB = Positions[B] - Positions[A];
            const FVector EdgeAC = Positions[C] - Positions[A];
            if (FVector::CrossProduct(EdgeAB, EdgeAC).SizeSquared() <= UE_SMALL_NUMBER)
            {
                continue;
            }

            OutIndices.Add(A);
            OutIndices.Add(B);
            OutIndices.Add(C);
        }
    }

    template <typename ValueType>
    bool AllFinite(const TArray<ValueType>& Values)
    {
        for (const ValueType& Value : Values)
        {
            // Use the standard trait explicitly. TIsSame is no longer pulled in transitively by
            // CoreMinimal in UE 5.8's explicit/shared-PCH build configuration.
            if constexpr (std::is_same_v<ValueType, FVector3f>)
            {
                if (!IsFiniteVector3f(Value)) return false;
            }
            else if constexpr (std::is_same_v<ValueType, FVector4f>)
            {
                if (!IsFiniteVector4f(Value)) return false;
            }
        }
        return true;
    }

    /**
     * Computes the exact byte count Unreal expects for one platform mip. The multiplication is
     * deliberately checked before it reaches texture bulk-data allocation: archive fields are
     * untrusted even after their container CRC has passed.
     */
    bool GetExpectedMipBytes(
        const int32 PixelFormat,
        const FGWorldBakedTextureMip& Mip,
        int64& OutBytes)
    {
        OutBytes = 0;
        if (PixelFormat <= PF_Unknown || PixelFormat >= PF_MAX
            || Mip.SizeX <= 0 || Mip.SizeY <= 0 || Mip.SizeZ <= 0 || Mip.SizeZ > 2048)
        {
            return false;
        }

        const FPixelFormatInfo& Format = GPixelFormats[PixelFormat];
        if (!Format.Supported || Format.BlockSizeX <= 0 || Format.BlockSizeY <= 0
            || Format.BlockSizeZ != 1 || Format.BlockBytes <= 0)
        {
            return false;
        }

        const int64 BlocksX = (static_cast<int64>(Mip.SizeX) + Format.BlockSizeX - 1)
            / Format.BlockSizeX;
        const int64 BlocksY = (static_cast<int64>(Mip.SizeY) + Format.BlockSizeY - 1)
            / Format.BlockSizeY;
        const int64 BlocksZ = (static_cast<int64>(Mip.SizeZ) + Format.BlockSizeZ - 1)
            / Format.BlockSizeZ;
        if (BlocksX <= 0 || BlocksY <= 0 || BlocksZ <= 0
            || BlocksX > MAX_int64 / BlocksY
            || BlocksX * BlocksY > MAX_int64 / BlocksZ
            || BlocksX * BlocksY * BlocksZ > MAX_int64 / Format.BlockBytes)
        {
            return false;
        }

        OutBytes = BlocksX * BlocksY * BlocksZ * Format.BlockBytes;
        return OutBytes > 0 && OutBytes <= MaxTextureMipBytes;
    }

    bool CaptureTexture(
        UTexture2D* Texture,
        const int32 TextureId,
        FGWorldBakedTexture& OutTexture,
        FString& OutError)
    {
        check(IsInGameThread());
        OutTexture = FGWorldBakedTexture();
        if (!IsValid(Texture))
        {
            OutError = TEXT("A runtime material referenced an invalid texture");
            return false;
        }

        // glTFRuntime's built-in neutral textures are shader defaults, not external file
        // dependencies. Embed their known constant pixels even when cooked CPU bulk is absent.
        const FString ObjectPath = Texture->GetPathName();
        const FString BuiltinName = Texture->GetName();
        if (ObjectPath.StartsWith(TEXT("/glTFRuntime/"))
            && (BuiltinName == TEXT("T_glTFRuntimeOne") || BuiltinName == TEXT("T_glTFRuntimeOne_sRGB")
                || BuiltinName == TEXT("T_glTFRuntimeZero") || BuiltinName == TEXT("T_glTFRuntimeZero_sRGB")
                || BuiltinName == TEXT("T_glTFRuntimeNormal")))
        {
            OutTexture.TextureId = TextureId; OutTexture.Name = BuiltinName;
            OutTexture.SizeX = 1; OutTexture.SizeY = 1; OutTexture.PixelFormat = PF_R8G8B8A8;
            OutTexture.AddressX = static_cast<uint8>(Texture->AddressX.GetValue());
            OutTexture.AddressY = static_cast<uint8>(Texture->AddressY.GetValue());
            OutTexture.Filter = static_cast<uint8>(Texture->Filter.GetValue());
            OutTexture.LODGroup = static_cast<uint8>(Texture->LODGroup.GetValue());
            OutTexture.bSRGB = Texture->SRGB;
            FGWorldBakedTextureMip& Mip = OutTexture.Mips.AddDefaulted_GetRef();
            Mip.SizeX = 1; Mip.SizeY = 1; Mip.SizeZ = 1;
            if (BuiltinName == TEXT("T_glTFRuntimeNormal")) Mip.Bytes = {128,128,255,255};
            else if (BuiltinName.StartsWith(TEXT("T_glTFRuntimeZero"))) Mip.Bytes = {0,0,0,0};
            else Mip.Bytes = {255,255,255,255};
            return true;
        }

        FTexturePlatformData* PlatformData = Texture->GetPlatformData();
        if (!PlatformData || PlatformData->SizeX <= 0 || PlatformData->SizeY <= 0
            || PlatformData->PixelFormat <= PF_Unknown || PlatformData->PixelFormat >= PF_MAX
            || PlatformData->Mips.IsEmpty() || PlatformData->Mips.Num() > MaxTextureMips)
        {
            OutError = FString::Printf(
                TEXT("Texture platform data is unavailable or invalid: %s"),
                *GetNameSafe(Texture));
            return false;
        }

        OutTexture.TextureId = TextureId;
        // UObject allocation suffixes vary with editor sessions, platforms and task completion.
        // The source texture is addressed by its archive ID; a transient object name is not data.
        OutTexture.Name = FString::Printf(TEXT("Texture_%08d"), TextureId);
        OutTexture.SizeX = PlatformData->SizeX;
        OutTexture.SizeY = PlatformData->SizeY;
        OutTexture.PixelFormat = static_cast<int32>(PlatformData->PixelFormat);
        OutTexture.AddressX = static_cast<uint8>(Texture->AddressX.GetValue());
        OutTexture.AddressY = static_cast<uint8>(Texture->AddressY.GetValue());
        OutTexture.Filter = static_cast<uint8>(Texture->Filter.GetValue());
        OutTexture.LODGroup = static_cast<uint8>(Texture->LODGroup.GetValue());
        OutTexture.bSRGB = Texture->SRGB;
        OutTexture.Mips.Reserve(PlatformData->Mips.Num());

        for (int32 MipIndex = 0; MipIndex < PlatformData->Mips.Num(); ++MipIndex)
        {
            FTexture2DMipMap& SourceMip = PlatformData->Mips[MipIndex];
            const int64 BulkSize = SourceMip.BulkData.GetBulkDataSize();
            const bool bBulkResident = SourceMip.BulkData.IsBulkDataLoaded();
            FGWorldBakedTextureMip MipLayout;
            MipLayout.SizeX = SourceMip.SizeX;
            MipLayout.SizeY = SourceMip.SizeY;
            // glTFRuntime's regular UTexture2D builder sets SizeX/SizeY but intentionally leaves
            // FTexture2DMipMap::SizeZ at its default value (0). SizeZ is populated only for
            // volume textures. The .v3d texture format is strictly 2D, so normalize the
            // source representation to a single slice instead of rejecting a valid runtime mip.
            MipLayout.SizeZ = 1;
            int64 ExpectedBytes = 0;

            if (SourceMip.SizeX <= 0 || SourceMip.SizeY <= 0 || SourceMip.SizeZ > 1)
            {
                OutError = FString::Printf(
                    TEXT("Texture mip %d has invalid 2D dimensions: %s (%dx%dx%d)"),
                    MipIndex, *GetNameSafe(Texture),
                    SourceMip.SizeX, SourceMip.SizeY, SourceMip.SizeZ);
                return false;
            }
            if (!GetExpectedMipBytes(OutTexture.PixelFormat, MipLayout, ExpectedBytes))
            {
                OutError = FString::Printf(
                    TEXT("Texture mip %d uses an unsupported/unsafe layout: %s Format=%d Size=%dx%dx%d"),
                    MipIndex, *GetNameSafe(Texture), OutTexture.PixelFormat,
                    SourceMip.SizeX, SourceMip.SizeY, SourceMip.SizeZ);
                return false;
            }
            if (BulkSize <= 0)
            {
                OutError = FString::Printf(
                    TEXT("Texture mip %d CPU payload is unavailable after glTFRuntime UpdateResource: %s ")
                    TEXT("Format=%d Size=%dx%dx%d Resident=%s. The build path captures transient ")
                    TEXT("BulkData directly with glTFRuntime texture streaming disabled."),
                    MipIndex, *GetNameSafe(Texture), OutTexture.PixelFormat,
                    SourceMip.SizeX, SourceMip.SizeY, SourceMip.SizeZ,
                    bBulkResident ? TEXT("true") : TEXT("false"));
                return false;
            }
            if (BulkSize > MaxTextureMipBytes || BulkSize > MAX_int32)
            {
                OutError = FString::Printf(
                    TEXT("Texture mip %d exceeds the archive safety limit: %s Bytes=%lld"),
                    MipIndex, *GetNameSafe(Texture), static_cast<long long>(BulkSize));
                return false;
            }
            if (BulkSize != ExpectedBytes)
            {
                OutError = FString::Printf(
                    TEXT("Texture mip %d byte count does not match its pixel format: %s ")
                    TEXT("Format=%d Size=%dx%dx%d Bytes=%lld Expected=%lld Resident=%s"),
                    MipIndex, *GetNameSafe(Texture), OutTexture.PixelFormat,
                    SourceMip.SizeX, SourceMip.SizeY, SourceMip.SizeZ,
                    static_cast<long long>(BulkSize), static_cast<long long>(ExpectedBytes),
                    bBulkResident ? TEXT("true") : TEXT("false"));
                return false;
            }

            // LockReadOnly may synchronously make a nonresident bulk payload available. Do not
            // reject solely on IsBulkDataLoaded(); the authoritative checks are payload size and
            // whether the lock returns a valid pointer.
            const void* SourceBytes = SourceMip.BulkData.LockReadOnly();
            // A failed data load can still acquire BulkData's logical read lock. Release it on
            // every exit so a failed terrain bake can be retried or destroyed safely.
            ON_SCOPE_EXIT { SourceMip.BulkData.Unlock(); };
            if (!SourceBytes)
            {
                OutError = FString::Printf(
                    TEXT("Texture mip %d could not be locked for CPU capture: %s Bytes=%lld Resident=%s"),
                    MipIndex, *GetNameSafe(Texture), static_cast<long long>(BulkSize),
                    bBulkResident ? TEXT("true") : TEXT("false"));
                return false;
            }

            FGWorldBakedTextureMip& Mip = OutTexture.Mips.AddDefaulted_GetRef();
            Mip.SizeX = SourceMip.SizeX;
            Mip.SizeY = SourceMip.SizeY;
            Mip.SizeZ = 1;
            Mip.Bytes.SetNumUninitialized(static_cast<int32>(BulkSize));
            FMemory::Memcpy(Mip.Bytes.GetData(), SourceBytes, static_cast<SIZE_T>(BulkSize));
            if (PlatformData->PixelFormat == PF_B8G8R8A8)
            {
                v3d_runtime::bgra_to_rgba(Mip.Bytes.GetData(), static_cast<size_t>(Mip.Bytes.Num()));
                OutTexture.PixelFormat = PF_R8G8B8A8;
            }
        }
        return true;
    }

    int32 FindOrCaptureTexture(
        UTexture2D* Texture,
        FGWorldBakedModel& InOutModel,
        TMap<TWeakObjectPtr<UTexture2D>, int32>& InOutTextureIds,
        FString& OutError)
    {
        if (const int32* Existing = InOutTextureIds.Find(Texture))
        {
            return *Existing;
        }
        if (InOutModel.Textures.Num() >= MaxTextures)
        {
            OutError = TEXT("The model exceeds the baked texture-count safety limit");
            return INDEX_NONE;
        }

        const int32 TextureId = InOutModel.Textures.Num();
        FGWorldBakedTexture Captured;
        if (!CaptureTexture(Texture, TextureId, Captured, OutError))
        {
            return INDEX_NONE;
        }
        InOutTextureIds.Add(Texture, TextureId);
        InOutModel.Textures.Add(MoveTemp(Captured));
        return TextureId;
    }

    int32 FindOrCaptureMaterial(
        UMaterialInterface* Material,
        const FString& SourceMaterialName,
        FGWorldBakedModel& InOutModel,
        TMap<TWeakObjectPtr<UMaterialInterface>, int32>& InOutMaterialIds,
        TMap<TWeakObjectPtr<UTexture2D>, int32>& InOutTextureIds,
        FString& OutError)
    {
        if (!IsValid(Material)) return INDEX_NONE;
        if (const int32* Existing = InOutMaterialIds.Find(Material))
        {
            return *Existing;
        }
        if (InOutModel.Materials.Num() >= MaxMaterials)
        {
            OutError = TEXT("The model exceeds the baked material-count safety limit");
            return INDEX_NONE;
        }

        UMaterial* BaseMaterial = Material->GetMaterial();
        if (!IsPersistentCookedAsset(BaseMaterial))
        {
            OutError = FString::Printf(
                TEXT("Runtime material has no persistent shader parent: %s"),
                *GetNameSafe(Material));
            return INDEX_NONE;
        }

        FGWorldBakedMaterial Captured;
        Captured.MaterialId = InOutModel.Materials.Num();
        // Preserve the authored glTF material name. A transient MID name is allocation-order
        // dependent and would make MaterialsOverrideByNameMap stop matching after baking.
        Captured.Name = SourceMaterialName.IsEmpty()
            ? FString::Printf(TEXT("Material_%08d"), Captured.MaterialId)
            : SourceMaterialName;
        Captured.BaseMaterialPath = BaseMaterial->GetPathName();
        Captured.bUnlit = BaseMaterial->GetShadingModels().HasShadingModel(MSM_Unlit);
        const EBlendMode BlendMode = Material->GetBlendMode();
        // Unlit versus uber and the blend family are independent. Keeping both prevents an unlit
        // masked/translucent material from being rebuilt with an opaque override shader.
        if (BlendMode == BLEND_Masked)
        {
            Captured.MaterialType = static_cast<uint8>(EglTFRuntimeMaterialType::Masked);
        }
        else if (IsTranslucentBlendMode(BlendMode))
        {
            Captured.MaterialType = static_cast<uint8>(EglTFRuntimeMaterialType::Translucent);
        }
        else
        {
            Captured.MaterialType = static_cast<uint8>(EglTFRuntimeMaterialType::Opaque);
        }

        // The serialized type retains source sidedness. Opaque conversion happens at parent
        // selection, so legacy archives remain readable and no material data is discarded.
        if (Material->IsTwoSided())
            Captured.MaterialType = Captured.MaterialType == 4 ? 5 : Captured.MaterialType == 1 ? 3 : 2;

        TArray<FMaterialParameterInfo> ParameterInfos;
        TArray<FGuid> ParameterIds;
        Material->GetAllScalarParameterInfo(ParameterInfos, ParameterIds);
        ParameterInfos.Sort([](const FMaterialParameterInfo& A, const FMaterialParameterInfo& B)
        {
            return A.Name.LexicalLess(B.Name);
        });
        for (const FMaterialParameterInfo& Info : ParameterInfos)
        {
            float Value = 0.0f;
            if (Material->GetScalarParameterValue(Info, Value) && FMath::IsFinite(Value))
            {
                // FadeDistance is a shader policy (negative disables the near-camera fade), not
                // glTF surface data. Baking an inherited default turns it into a permanent MID
                // override and prevents later parent edits, such as restoring -1, from taking
                // effect. Keep non-default instance values, including an authored positive fade.
                if (Info.Name == TEXT("FadeDistance"))
                {
                    float ParentDefault = 0.0f;
                    if (BaseMaterial->GetScalarParameterValue(Info, ParentDefault)
                        && Value == ParentDefault)
                    {
                        continue;
                    }
                }
                FGWorldBakedScalarParameter& Parameter = Captured.Scalars.AddDefaulted_GetRef();
                Parameter.Name = Info.Name.ToString();
                Parameter.Value = Value;
            }
        }

        ParameterInfos.Reset();
        ParameterIds.Reset();
        Material->GetAllVectorParameterInfo(ParameterInfos, ParameterIds);
        ParameterInfos.Sort([](const FMaterialParameterInfo& A, const FMaterialParameterInfo& B)
        {
            return A.Name.LexicalLess(B.Name);
        });
        for (const FMaterialParameterInfo& Info : ParameterInfos)
        {
            FLinearColor Value;
            if (Material->GetVectorParameterValue(Info, Value)
                && FMath::IsFinite(Value.R) && FMath::IsFinite(Value.G)
                && FMath::IsFinite(Value.B) && FMath::IsFinite(Value.A))
            {
                FGWorldBakedVectorParameter& Parameter = Captured.Vectors.AddDefaulted_GetRef();
                Parameter.Name = Info.Name.ToString();
                Parameter.Value = Value;
            }
        }

        ParameterInfos.Reset();
        ParameterIds.Reset();
        Material->GetAllTextureParameterInfo(ParameterInfos, ParameterIds);
        ParameterInfos.Sort([](const FMaterialParameterInfo& A, const FMaterialParameterInfo& B)
        {
            return A.Name.LexicalLess(B.Name);
        });
        for (const FMaterialParameterInfo& Info : ParameterInfos)
        {
            UTexture* Texture = nullptr;
            if (!Material->GetTextureParameterValue(Info, Texture) || !IsValid(Texture))
            {
                continue;
            }

            FGWorldBakedTextureParameter& Parameter = Captured.Textures.AddDefaulted_GetRef();
            Parameter.Name = Info.Name.ToString();
            // Embed texture pixels for external readers, including persistent project defaults.
            // Every texture parameter references a checksummed texture member.
            UTexture2D* Texture2D = Cast<UTexture2D>(Texture);
            if (!Texture2D)
            {
                OutError = FString::Printf(
                    TEXT("Unsupported source texture type on material %s parameter %s; expected a readable UTexture2D"),
                    *GetNameSafe(Material), *Parameter.Name);
                return INDEX_NONE;
            }
            Parameter.TextureId = FindOrCaptureTexture(
                Texture2D, InOutModel, InOutTextureIds, OutError);
            if (Parameter.TextureId == INDEX_NONE)
            {
                return INDEX_NONE;
            }
        }

        const int32 MaterialId = Captured.MaterialId;
        InOutMaterialIds.Add(Material, MaterialId);
        InOutModel.Materials.Add(MoveTemp(Captured));
        return MaterialId;
    }
}

void FGWorldBakedModel::Reset()
{
    Animations.Reset();
    Meshes.Reset();
    Skins.Reset();
    Materials.Reset();
    Textures.Reset();
}

void FGWorldBakedAssetBundle::Reset()
{
    MaxTextureResolution = 0;
    MeshMaterialDependencies.Reset();
    Meshes.Reset();
    Skins.Reset();
    Materials.Reset();
    Textures.Reset();
}

bool FGWorldBakedModel::IsSane(FString* OutError) const
{
    if (Animations.Num() > static_cast<int32>(v3d::limits::max_manifest_anims)) { if (OutError) *OutError = TEXT("Too many model animations"); return false; }
    for (int32 Index = 0; Index < Animations.Num(); ++Index)
    {
        std::string Detail;
        const auto& Clip = Animations[Index];
        if (Clip.animation_id != Index || !v3d::validate(Clip, Detail)
            || !Skins.ContainsByPredicate([&](const auto& Skin) { return Skin.SkinIndex == Clip.skin_index; }))
        { if (OutError) *OutError = TEXT("Invalid baked animation or skin reference: ") + FString(UTF8_TO_TCHAR(Detail.c_str())); return false; }
    }

    using namespace WorldBakedDataPrivate;
    auto Fail = [OutError](const TCHAR* Message)
    {
        if (OutError) *OutError = Message;
        return false;
    };
    if (Meshes.Num() > MaxMeshes || Materials.Num() > MaxMaterials
        || Textures.Num() > MaxTextures || Skins.Num() > MaxBones)
    {
        return Fail(TEXT("Baked model collection count exceeds a safety limit"));
    }

    // mesh.dat is also validated independently before its dependency members are read. In that
    // narrow case material ids cannot yet be range-checked; the bundle reader validates them while
    // following the manifest. Complete build inputs always carry their material/texture arrays.
    const bool bStandaloneMeshMember = Meshes.Num() == 1 && Skins.IsEmpty()
        && Materials.IsEmpty() && Textures.IsEmpty();

    TSet<int32> MeshIds;
    for (const FGWorldBakedMesh& Mesh : Meshes)
    {
        if (Mesh.MeshIndex < 0 || MeshIds.Contains(Mesh.MeshIndex)
            || Mesh.Primitives.IsEmpty() || Mesh.Primitives.Num() > MaxPrimitivesPerMesh
            || Mesh.AdditionalTransforms.Num() > MaxAdditionalTransforms)
        {
            return Fail(TEXT("Baked mesh index or primitive count is invalid"));
        }
        MeshIds.Add(Mesh.MeshIndex);
        for (const FTransform& Transform : Mesh.AdditionalTransforms)
        {
            if (!IsFiniteTransform(Transform)) return Fail(TEXT("Baked mesh transform is invalid"));
        }
        for (const FGWorldBakedPrimitive& Primitive : Mesh.Primitives)
        {
            const int32 VertexCount = Primitive.Positions.Num();
            if (VertexCount <= 0 || VertexCount > MaxVerticesPerPrimitive
                || Primitive.Indices.Num() > MaxIndicesPerPrimitive
                || (Primitive.bHasIndices && Primitive.Indices.IsEmpty())
                || Primitive.UVs.Num() > MaxUvChannels || Primitive.Joints.Num() > MaxJointSets
                || Primitive.Weights.Num() > MaxJointSets
                || Primitive.Joints.Num() != Primitive.Weights.Num()
                || Primitive.MorphTargets.Num() > MaxMorphTargets
                || Primitive.Mode < 0 || Primitive.Mode > 6
                || !AllFinite(Primitive.Positions) || !AllFinite(Primitive.Normals)
                || !AllFinite(Primitive.Tangents) || !AllFinite(Primitive.Colors))
            {
                return Fail(TEXT("Baked primitive array is invalid or exceeds a safety limit"));
            }
            // Non-indexed glTF primitives are valid. glTFRuntime records that distinction in
            // bHasIndices and its finalizer generates the native draw order from the vertex stream.
            // If a decoded index stream is present, validate it regardless of the source flag.
            for (const uint32 Index : Primitive.Indices)
            {
                if (Index >= static_cast<uint32>(VertexCount))
                    return Fail(TEXT("Baked primitive contains an out-of-range index"));
            }
            if ((!Primitive.Normals.IsEmpty() && Primitive.Normals.Num() != VertexCount)
                || (!Primitive.Tangents.IsEmpty() && Primitive.Tangents.Num() != VertexCount)
                || (!Primitive.Colors.IsEmpty() && Primitive.Colors.Num() != VertexCount))
            {
                return Fail(TEXT("Baked primitive vertex streams have different lengths"));
            }
            for (const TArray<FVector2f>& Channel : Primitive.UVs)
            {
                if (Channel.Num() != VertexCount)
                    return Fail(TEXT("Baked primitive UV stream length is invalid"));
                for (const FVector2f& UV : Channel)
                    if (!IsFiniteVector2f(UV)) return Fail(TEXT("Baked primitive UV contains NaN/Inf"));
            }
            for (int32 SetIndex = 0; SetIndex < Primitive.Joints.Num(); ++SetIndex)
            {
                if (Primitive.Joints[SetIndex].Num() != VertexCount
                    || Primitive.Weights[SetIndex].Num() != VertexCount
                    || !AllFinite(Primitive.Weights[SetIndex]))
                {
                    return Fail(TEXT("Baked primitive skin streams are invalid"));
                }
            }
            for (const FGWorldBakedMorphTarget& Morph : Primitive.MorphTargets)
            {
                if ((!Morph.Positions.IsEmpty() && Morph.Positions.Num() != VertexCount)
                    || (!Morph.Normals.IsEmpty() && Morph.Normals.Num() != VertexCount)
                    || !AllFinite(Morph.Positions) || !AllFinite(Morph.Normals))
                {
                    return Fail(TEXT("Baked morph-target streams are invalid"));
                }
            }
            for (const TPair<int32, FName>& Bone : Primitive.BoneMap)
            {
                if (Bone.Key < 0 || Bone.Value.IsNone())
                    return Fail(TEXT("Baked primitive bone map is invalid"));
            }
            for (const TPair<FString, TArray<float>>& WeightMap : Primitive.WeightMaps)
            {
                if (WeightMap.Key.IsEmpty() || WeightMap.Value.Num() != VertexCount)
                    return Fail(TEXT("Baked primitive weight map length is invalid"));
                for (const float Value : WeightMap.Value)
                    if (!FMath::IsFinite(Value)) return Fail(TEXT("Baked weight map contains NaN/Inf"));
            }
            if (Primitive.MaterialId < INDEX_NONE
                || (!bStandaloneMeshMember && Primitive.MaterialId != INDEX_NONE
                    && !Materials.IsValidIndex(Primitive.MaterialId))
                || (Primitive.bHasMaterial && Primitive.MaterialId == INDEX_NONE))
            {
                return Fail(TEXT("Baked primitive material reference is invalid"));
            }
        }
    }

    for (int32 Index = 0; Index < Meshes.Num(); ++Index)
    {
        if (!MeshIds.Contains(Index))
            return Fail(TEXT("Baked mesh indices are not contiguous"));
    }

    for (int32 Index = 0; Index < Materials.Num(); ++Index)
    {
        const FGWorldBakedMaterial& Material = Materials[Index];
        if (Material.MaterialId != Index || Material.BaseMaterialPath.IsEmpty()
            || Material.MaterialType > 5
            || Material.Scalars.Num() > MaxMaterialParameters
            || Material.Vectors.Num() > MaxMaterialParameters
            || Material.Textures.Num() > MaxMaterialParameters)
            return Fail(TEXT("Baked material index or shader path is invalid"));
        for (const FGWorldBakedScalarParameter& Parameter : Material.Scalars)
            if (Parameter.Name.IsEmpty() || !FMath::IsFinite(Parameter.Value))
                return Fail(TEXT("Baked scalar material parameter is invalid"));
        for (const FGWorldBakedVectorParameter& Parameter : Material.Vectors)
            if (Parameter.Name.IsEmpty() || !IsFiniteColor(Parameter.Value))
                return Fail(TEXT("Baked vector material parameter is invalid"));
        for (const FGWorldBakedTextureParameter& Parameter : Material.Textures)
        {
            if (Parameter.Name.IsEmpty() || !Textures.IsValidIndex(Parameter.TextureId))
            {
                return Fail(TEXT("Baked texture material parameter is invalid"));
            }
        }
    }
    for (int32 Index = 0; Index < Textures.Num(); ++Index)
    {
        const FGWorldBakedTexture& Texture = Textures[Index];
        if (Texture.TextureId != Index || Texture.SizeX <= 0 || Texture.SizeY <= 0
            || Texture.NumLayers <= 0 || Texture.NumLayers > 2048
            || (!Texture.bTextureArray && Texture.NumLayers != 1)
            || Texture.PixelFormat <= PF_Unknown || Texture.PixelFormat >= PF_MAX
            || Texture.AddressX >= static_cast<uint8>(TA_MAX)
            || Texture.AddressY >= static_cast<uint8>(TA_MAX)
            || Texture.Filter >= static_cast<uint8>(TF_MAX)
            || Texture.LODGroup >= static_cast<uint8>(TEXTUREGROUP_MAX)
            || Texture.Mips.IsEmpty() || Texture.Mips.Num() > MaxTextureMips)
        {
            return Fail(TEXT("Baked texture metadata is invalid"));
        }
        int32 ExpectedSizeX = Texture.SizeX;
        int32 ExpectedSizeY = Texture.SizeY;
        for (const FGWorldBakedTextureMip& Mip : Texture.Mips)
        {
            int64 ExpectedBytes = 0;
            if (Mip.SizeX != ExpectedSizeX || Mip.SizeY != ExpectedSizeY
                || Mip.SizeZ != Texture.NumLayers
                || !GetExpectedMipBytes(Texture.PixelFormat, Mip, ExpectedBytes)
                || Mip.Bytes.Num() != ExpectedBytes)
            {
                return Fail(TEXT("Baked texture mip layout or byte count is invalid"));
            }
            ExpectedSizeX = FMath::Max(1, ExpectedSizeX >> 1);
            ExpectedSizeY = FMath::Max(1, ExpectedSizeY >> 1);
        }
    }
    TSet<int32> SkinIds;
    for (const FGWorldBakedSkin& Skin : Skins)
    {
        if (Skin.SkinIndex < 0 || SkinIds.Contains(Skin.SkinIndex)
            || Skin.Bones.IsEmpty() || Skin.Bones.Num() > MaxBones)
            return Fail(TEXT("Baked skin is invalid"));
        SkinIds.Add(Skin.SkinIndex);
        TSet<FName> BoneNames;
        for (int32 BoneIndex = 0; BoneIndex < Skin.Bones.Num(); ++BoneIndex)
        {
            const FGWorldBakedBone& Bone = Skin.Bones[BoneIndex];
            if (Bone.Name.IsEmpty() || Bone.Name.Len() >= NAME_SIZE || Bone.ParentIndex >= BoneIndex
                || Bone.ParentIndex < INDEX_NONE || !IsFiniteTransform(Bone.Transform)
                || BoneNames.Contains(FName(*Bone.Name)))
            {
                return Fail(TEXT("Baked skeleton hierarchy is invalid"));
            }
            BoneNames.Add(FName(*Bone.Name));
        }
        for (const TPair<int32, FName>& Joint : Skin.JointBoneMap)
        {
            if (Joint.Key < 0 || Joint.Value.IsNone() || !BoneNames.Contains(Joint.Value))
                return Fail(TEXT("Baked skin joint-to-bone map is invalid"));
        }
    }
    if (OutError) OutError->Reset();
    return true;
}

bool FGWorldBakedDataCapture::CaptureMesh(
    const int32 MeshIndex,
    const FString& MeshName,
    const FglTFRuntimeMeshLOD& RuntimeLOD,
    FGWorldBakedModel& InOutModel,
    TMap<TWeakObjectPtr<UMaterialInterface>, int32>& InOutMaterialIds,
    TMap<TWeakObjectPtr<UTexture2D>, int32>& InOutTextureIds,
    FString& OutError)
{
    using namespace WorldBakedDataPrivate;
    check(IsInGameThread());
    OutError.Reset();
    if (MeshIndex < 0 || RuntimeLOD.Primitives.IsEmpty()
        || RuntimeLOD.Primitives.Num() > MaxPrimitivesPerMesh)
    {
        OutError = TEXT("glTFRuntime returned an empty or invalid decoded mesh");
        return false;
    }
    for (const FGWorldBakedMesh& Existing : InOutModel.Meshes)
    {
        if (Existing.MeshIndex == MeshIndex)
        {
            OutError = TEXT("The same source mesh was captured twice");
            return false;
        }
    }

    FGWorldBakedMesh Mesh;
    Mesh.MeshIndex = MeshIndex;
    Mesh.Name = MeshName;
    Mesh.bHasNormals = RuntimeLOD.bHasNormals;
    Mesh.bHasTangents = RuntimeLOD.bHasTangents;
    Mesh.bHasUV = RuntimeLOD.bHasUV;
    Mesh.bHasVertexColors = RuntimeLOD.bHasVertexColors;
    Mesh.AdditionalTransforms = RuntimeLOD.AdditionalTransforms;
    Mesh.Primitives.Reserve(RuntimeLOD.Primitives.Num());

    for (const FglTFRuntimePrimitive& Source : RuntimeLOD.Primitives)
    {
        FGWorldBakedPrimitive& Target = Mesh.Primitives.AddDefaulted_GetRef();
        Target.Positions.Reserve(Source.Positions.Num());
        for (const FVector& Value : Source.Positions) Target.Positions.Add(FVector3f(Value));
        Target.Normals.Reserve(Source.Normals.Num());
        for (const FVector& Value : Source.Normals) Target.Normals.Add(FVector3f(Value));
        Target.Tangents.Reserve(Source.Tangents.Num());
        for (const FVector4& Value : Source.Tangents) Target.Tangents.Add(FVector4f(Value));
        Target.UVs.SetNum(Source.UVs.Num());
        for (int32 Channel = 0; Channel < Source.UVs.Num(); ++Channel)
        {
            Target.UVs[Channel].Reserve(Source.UVs[Channel].Num());
            for (const FVector2D& Value : Source.UVs[Channel])
                Target.UVs[Channel].Add(FVector2f(Value));
        }
        SanitizeTriangleIndices(Source.Positions, Source.Mode, Source.Indices, Target.Indices);
        if (Target.Indices.Num() != Source.Indices.Num())
        {
            UE_LOG(LogTemp, VeryVerbose,
                TEXT("Removed %d degenerate/invalid triangle indices while baking mesh %d (%s)."),
                Source.Indices.Num() - Target.Indices.Num(), MeshIndex, *MeshName);
        }
        Target.Joints.SetNum(Source.Joints.Num());
        for (int32 SetIndex = 0; SetIndex < Source.Joints.Num(); ++SetIndex)
        {
            Target.Joints[SetIndex].Reserve(Source.Joints[SetIndex].Num());
            for (const FglTFRuntimeUInt16Vector4& Value : Source.Joints[SetIndex])
            {
                FGWorldBakedJoint4& Joint = Target.Joints[SetIndex].AddDefaulted_GetRef();
                Joint.X = Value.X; Joint.Y = Value.Y; Joint.Z = Value.Z; Joint.W = Value.W;
            }
        }
        Target.Weights.SetNum(Source.Weights.Num());
        for (int32 SetIndex = 0; SetIndex < Source.Weights.Num(); ++SetIndex)
        {
            Target.Weights[SetIndex].Reserve(Source.Weights[SetIndex].Num());
            for (const FVector4& Value : Source.Weights[SetIndex])
                Target.Weights[SetIndex].Add(FVector4f(Value));
        }
        Target.Colors.Reserve(Source.Colors.Num());
        for (const FVector4& Value : Source.Colors) Target.Colors.Add(FVector4f(Value));
        Target.MorphTargets.Reserve(Source.MorphTargets.Num());
        for (const FglTFRuntimeMorphTarget& SourceMorph : Source.MorphTargets)
        {
            FGWorldBakedMorphTarget& TargetMorph = Target.MorphTargets.AddDefaulted_GetRef();
            TargetMorph.Name = SourceMorph.Name;
            TargetMorph.Positions.Reserve(SourceMorph.Positions.Num());
            for (const FVector& Value : SourceMorph.Positions)
                TargetMorph.Positions.Add(FVector3f(Value));
            TargetMorph.Normals.Reserve(SourceMorph.Normals.Num());
            for (const FVector& Value : SourceMorph.Normals)
                TargetMorph.Normals.Add(FVector3f(Value));
        }
        Target.BoneMap = Source.OverrideBoneMap;
        Target.WeightMaps = Source.WeightMaps;
        Target.MaterialName = Source.MaterialName;
        Target.Mode = Source.Mode;
        Target.bHasMaterial = Source.bHasMaterial;
        Target.bHighPrecisionUVs = Source.bHighPrecisionUVs;
        Target.bHighPrecisionWeights = Source.bHighPrecisionWeights;
        Target.bDisableShadows = false;
        Target.bHasIndices = Source.bHasIndices;
        // A material pointer on a material-less primitive may be glTFRuntime's temporary default.
        // Do not serialize it: dependency streaming must follow only an authored material edge.
        if (Source.bHasMaterial)
        {
            Target.MaterialId = FindOrCaptureMaterial(
                Source.Material,
                Source.MaterialName,
                InOutModel,
                InOutMaterialIds,
                InOutTextureIds,
                OutError);
            if (Target.MaterialId == INDEX_NONE)
            {
                if (OutError.IsEmpty())
                {
                    OutError = TEXT("glTFRuntime returned an invalid material for a material-bearing primitive");
                }
                return false;
            }
        }
    }

    InOutModel.Meshes.Add(MoveTemp(Mesh));
    return true;
}

bool FGWorldBakedDataCapture::CaptureSkin(
    UglTFRuntimeAsset* SourceAsset,
    const int32 SkinIndex,
    const TSet<int32>& MeshIndicesUsingSkin,
    const TMap<FString, FString>& BoneAliases,
    USkeleton* TargetSkeleton,
    FGWorldBakedModel& InOutModel,
    FString& OutError)
{
    using namespace WorldBakedDataPrivate;
    check(IsInGameThread());
    OutError.Reset();
    if (!IsValid(SourceAsset) || SkinIndex < 0)
    {
        OutError = TEXT("Cannot capture an invalid source skin");
        return false;
    }
    for (const FGWorldBakedSkin& Existing : InOutModel.Skins)
    {
        if (Existing.SkinIndex == SkinIndex) return true;
    }

    if (!BoneAliases.IsEmpty())
    {
        FString AliasError;
        if (!CharacterBoneSchema::ValidateSourceToCanonicalMap(BoneAliases, AliasError))
        {
            OutError = FString::Printf(TEXT("Character bone map rejected before skin capture: %s"), *AliasError);
            return false;
        }
    }

    // Match the legacy direct-GLB character loader exactly at build time. The archive stores the
    // final target-compatible reference pose, so runtime reconstruction must not clear/copy the
    // rotations a second time. This also preserves glTFRuntime's parent-aware translation fixup.
    FglTFRuntimeSkeletonConfig Config;
    Config.CacheMode = EglTFRuntimeCacheMode::None;
    Config.BonesNameMap = BoneAliases;
    Config.RootBoneName = TEXT("Root");
    Config.RootNodeIndex = -1;
    Config.MaxNodesTreeDepth = -1;

    if (!BoneAliases.IsEmpty())
    {
        if (!IsValid(TargetSkeleton))
        {
            OutError = TEXT("Character skin capture requires the configured default character skeleton");
            return false;
        }

        // The canonical JSON already identifies exactly one source bone that must become "Root".
        // Force glTFRuntime to start traversal from that source bone. Relying on the glTF
        // skin.skeleton/common-root node can leave an Armature/helper node above the canonical Root;
        // adding a fake Root is worse because it collides after BonesNameMap renames the real root.
        // Either case produces a reference hierarchy that an AnimBP/ControlRig can deform badly.
        FString SourceRootBone;
        for (const TPair<FString, FString>& Alias : BoneAliases)
        {
            if (Alias.Value.Equals(TEXT("Root"), ESearchCase::CaseSensitive))
            {
                SourceRootBone = Alias.Key;
                break;
            }
        }
        if (SourceRootBone.IsEmpty())
        {
            OutError = TEXT("Character bone map has no source bone mapped to canonical Root");
            return false;
        }
        Config.ForceRootNode = SourceRootBone;
        Config.bAddRootBone = false;
        Config.bAddRootNodeIfMissing = false;
        // Keep helper/Armature orientation even though the helper itself is intentionally pruned
        // from the canonical hierarchy. This must match MakeCharacterSkeletonConfig() used while
        // decoding weighted geometry or the baked mesh and baked reference pose diverge.
        Config.bApplyParentNodesTransformsToRoot = true;
        Config.bClearRotations = true;
        Config.CopyRotationsFrom = TargetSkeleton;
    }
    else
    {
        // Non-character skinned assets retain the permissive glTF fallback used previously.
        Config.bAddRootNodeIfMissing = true;
        Config.bAddRootBone = false;
    }

    USkeleton* Skeleton = SourceAsset->LoadSkeleton(SkinIndex, Config);
    if (!IsValid(Skeleton))
    {
        OutError = FString::Printf(TEXT("glTFRuntime could not decode skin %d"), SkinIndex);
        return false;
    }

    const FReferenceSkeleton& ReferenceSkeleton = Skeleton->GetReferenceSkeleton();
    if (ReferenceSkeleton.GetNum() <= 0 || ReferenceSkeleton.GetNum() > MaxBones)
    {
        OutError = TEXT("Decoded skeleton is empty or exceeds the bone safety limit");
        return false;
    }
    if (!BoneAliases.IsEmpty()
        && !CharacterBoneSchema::ValidateCanonicalReferenceSkeleton(ReferenceSkeleton, OutError))
    {
        OutError = FString::Printf(TEXT("Canonical character skeleton validation failed: %s"), *OutError);
        return false;
    }

    FGWorldBakedSkin Skin;
    Skin.SkinIndex = SkinIndex;
    Skin.Bones.Reserve(ReferenceSkeleton.GetNum());
    for (int32 BoneIndex = 0; BoneIndex < ReferenceSkeleton.GetNum(); ++BoneIndex)
    {
        FGWorldBakedBone& Bone = Skin.Bones.AddDefaulted_GetRef();
        Bone.Name = ReferenceSkeleton.GetBoneName(BoneIndex).ToString();
        Bone.ParentIndex = ReferenceSkeleton.GetParentIndex(BoneIndex);
        Bone.Transform = ReferenceSkeleton.GetRefBonePose()[BoneIndex];
    }

    // Do not rebuild joint mappings from raw skin joint names here.  The skin-aware mesh decoder
    // already resolved ForceRootNode, helper-node pruning and BonesNameMap while generating each
    // primitive's OverrideBoneMap.  That per-primitive map is the authoritative index namespace
    // consumed by glTFRuntime's skeletal finalizer.  Re-deriving it can attach weighted vertices to
    // a different bone even when the reference skeleton itself looks valid.
    TSet<FName> ReferenceBoneNames;
    ReferenceBoneNames.Reserve(Skin.Bones.Num());
    for (const FGWorldBakedBone& Bone : Skin.Bones)
    {
        ReferenceBoneNames.Add(FName(*Bone.Name));
    }

    for (const FGWorldBakedMesh& Mesh : InOutModel.Meshes)
    {
        if (!MeshIndicesUsingSkin.Contains(Mesh.MeshIndex)) continue;

        for (int32 PrimitiveIndex = 0; PrimitiveIndex < Mesh.Primitives.Num(); ++PrimitiveIndex)
        {
            const FGWorldBakedPrimitive& Primitive = Mesh.Primitives[PrimitiveIndex];
            if (Primitive.Joints.IsEmpty()) continue;
            if (Primitive.Joints.Num() != Primitive.Weights.Num())
            {
                OutError = FString::Printf(
                    TEXT("Skin %d mesh %d primitive %d has mismatched joint/weight sets"),
                    SkinIndex, Mesh.MeshIndex, PrimitiveIndex);
                return false;
            }

            for (int32 SetIndex = 0; SetIndex < Primitive.Joints.Num(); ++SetIndex)
            {
                const TArray<FGWorldBakedJoint4>& JointSet = Primitive.Joints[SetIndex];
                const TArray<FVector4f>& WeightSet = Primitive.Weights[SetIndex];
                if (JointSet.Num() != WeightSet.Num())
                {
                    OutError = FString::Printf(
                        TEXT("Skin %d mesh %d primitive %d skin stream %d has mismatched lengths"),
                        SkinIndex, Mesh.MeshIndex, PrimitiveIndex, SetIndex);
                    return false;
                }

                for (int32 VertexIndex = 0; VertexIndex < JointSet.Num(); ++VertexIndex)
                {
                    const FGWorldBakedJoint4& Joint = JointSet[VertexIndex];
                    const FVector4f& Weight = WeightSet[VertexIndex];
                    const int32 JointIndices[4] = {
                        static_cast<int32>(Joint.X), static_cast<int32>(Joint.Y),
                        static_cast<int32>(Joint.Z), static_cast<int32>(Joint.W) };
                    const float JointWeights[4] = { Weight.X, Weight.Y, Weight.Z, Weight.W };

                    for (int32 Influence = 0; Influence < 4; ++Influence)
                    {
                        if (FMath::Abs(JointWeights[Influence]) <= UE_SMALL_NUMBER) continue;
                        const int32 JointIndex = JointIndices[Influence];
                        const FName* BoneName = Primitive.BoneMap.Find(JointIndex);
                        if (!BoneName || BoneName->IsNone())
                        {
                            OutError = FString::Printf(
                                TEXT("Skin %d mesh %d primitive %d vertex %d references weighted joint %d without an authoritative bone map"),
                                SkinIndex, Mesh.MeshIndex, PrimitiveIndex, VertexIndex, JointIndex);
                            return false;
                        }
                        if (!ReferenceBoneNames.Contains(*BoneName))
                        {
                            OutError = FString::Printf(
                                TEXT("Skin %d maps weighted joint %d to missing reference bone '%s'"),
                                SkinIndex, JointIndex, *BoneName->ToString());
                            return false;
                        }
                        if (const FName* Existing = Skin.JointBoneMap.Find(JointIndex))
                        {
                            if (*Existing != *BoneName)
                            {
                                OutError = FString::Printf(
                                    TEXT("Skin %d joint %d resolves to conflicting bones '%s' and '%s'"),
                                    SkinIndex, JointIndex, *Existing->ToString(), *BoneName->ToString());
                                return false;
                            }
                        }
                        else
                        {
                            Skin.JointBoneMap.Add(JointIndex, *BoneName);
                        }
                    }
                }
            }
        }
    }

    InOutModel.Skins.Add(MoveTemp(Skin));
    return true;
}

#if WITH_DEV_AUTOMATION_TESTS
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FV3DBakedFadeDistanceInheritanceTest,
    "V3DSimulator.Streaming.Materials.FadeDistanceInheritance",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FV3DBakedFadeDistanceInheritanceTest::RunTest(const FString&)
{
    UMaterialInterface* Parent = LoadObject<UMaterialInterface>(nullptr,
        TEXT("/Game/Resources/Materials/V3D/MI_Opaque.MI_Opaque"));
    if (!TestNotNull(TEXT("World material parent is available"), Parent)) return false;
    TStrongObjectPtr<UMaterialInstanceDynamic> Instance(
        UMaterialInstanceDynamic::Create(Parent, GetTransientPackage()));
    if (!TestNotNull(TEXT("Source material instance is available"), Instance.Get())) return false;
    const FMaterialParameterInfo FadeInfo(FName(TEXT("FadeDistance")));
    float DefaultFade = 0.0f;
    if (!TestTrue(TEXT("World shader exposes FadeDistance"),
        Parent->GetMaterial()->GetScalarParameterValue(FadeInfo, DefaultFade))) return false;
    TestEqual(TEXT("World shader disables camera fade by default"), DefaultFade, -1.0f);

    const auto Capture = [this](UMaterialInterface* Material, FGWorldBakedModel& Model)
    {
        TMap<TWeakObjectPtr<UMaterialInterface>, int32> Materials;
        TMap<TWeakObjectPtr<UTexture2D>, int32> Textures;
        FString Error;
        const int32 Id = WorldBakedDataPrivate::FindOrCaptureMaterial(Material,
            TEXT("Fade inheritance regression"), Model, Materials, Textures, Error);
        if (Id == INDEX_NONE) AddError(Error);
        return Model.Materials.IsValidIndex(Id);
    };
    FGWorldBakedModel Inherited;
    if (!Capture(Instance.Get(), Inherited)) return false;
    TestFalse(TEXT("Inherited shader policy is not frozen into the archive"),
        Inherited.Materials[0].Scalars.ContainsByPredicate([](const auto& Parameter)
        { return Parameter.Name == TEXT("FadeDistance"); }));
    TestTrue(TEXT("Imported surface scalars remain embedded"),
        Inherited.Materials[0].Scalars.ContainsByPredicate([](const auto& Parameter)
        { return Parameter.Name == TEXT("metallicFactor"); }));

    constexpr float AuthoredFade = 250.0f;
    Instance->SetScalarParameterValue(FadeInfo.Name, AuthoredFade);
    FGWorldBakedModel Authored;
    if (!Capture(Instance.Get(), Authored)) return false;
    TestTrue(TEXT("A non-default authored fade remains an explicit archive value"),
        Authored.Materials[0].Scalars.ContainsByPredicate([AuthoredFade](const auto& Parameter)
        { return Parameter.Name == TEXT("FadeDistance") && Parameter.Value == AuthoredFade; }));
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FV3DBakedPortableTextureTest,
    "V3DSimulator.Build.PortableTextureCapture",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FV3DBakedPortableTextureTest::RunTest(const FString&)
{
    const auto Make = [](EPixelFormat Format, FName Name)
    {
        UTexture2D* Texture = NewObject<UTexture2D>(GetTransientPackage(), Name);
        auto* Data = new FTexturePlatformData();
        Data->SizeX = 2; Data->SizeY = 2; Data->PixelFormat = Format;
        auto* Mip = new FTexture2DMipMap();
        Mip->SizeX = 2; Mip->SizeY = 2; Mip->SizeZ = 0; // glTFRuntime 2D convention
        Mip->BulkData.Lock(LOCK_READ_WRITE);
        uint8* Pixels = static_cast<uint8*>(Mip->BulkData.Realloc(16));
        for (int32 Index = 0; Index < 4; ++Index)
        {
            Pixels[Index * 4] = Format == PF_B8G8R8A8 ? 31 : 231;
            Pixels[Index * 4 + 1] = 87;
            Pixels[Index * 4 + 2] = Format == PF_B8G8R8A8 ? 231 : 31;
            Pixels[Index * 4 + 3] = 127;
        }
        Mip->BulkData.Unlock(); Data->Mips.Add(Mip);
        Texture->SetPlatformData(Data);
        return Texture;
    };
    TStrongObjectPtr<UTexture2D> Metal(Make(PF_B8G8R8A8,
        MakeUniqueObjectName(GetTransientPackage(), UTexture2D::StaticClass(), TEXT("Metal_Transient_Texture_Allocation_10000"))));
    TStrongObjectPtr<UTexture2D> D3D(Make(PF_R8G8B8A8,
        MakeUniqueObjectName(GetTransientPackage(), UTexture2D::StaticClass(), TEXT("D3D_1"))));
    FGWorldBakedTexture A, B;
    FString Error;
    if (!TestTrue(TEXT("Capture BGRA host texture"), WorldBakedDataPrivate::CaptureTexture(Metal.Get(), 7, A, Error))
        || !TestTrue(TEXT("Capture RGBA host texture"), WorldBakedDataPrivate::CaptureTexture(D3D.Get(), 7, B, Error))) return false;
    TestEqual(TEXT("Transient allocation names are not serialized"), A.Name, B.Name);
    TestEqual(TEXT("Same portable pixel format"), A.PixelFormat, B.PixelFormat);
    TestEqual(TEXT("2D depth normalized"), A.Mips[0].SizeZ, 1);
    TestTrue(TEXT("RGBA channels and alpha are identical"), A.Mips[0].Bytes == B.Mips[0].Bytes);
    return true;
}
#endif
