// Copyright © 2026 BxKangKi. Licensed under the MIT License.

/**
 * @file WorldBakedModelAsset.cpp
 * Role: Defines this source unit's responsibility within V3DSimulator.
 * Key responsibilities: Implements the behavior exposed by this source unit's public API.
 * UObject and Actor access stays on the game thread; worker tasks receive detached native data only.
 */

#include "System/WorldBakedModelAsset.h"
#include "System/WorldGeneratedStaticMeshContext.h"
#include "Format/v3d.h"
#include "System/V3DRuntimePolicy.h"
#include "Model/MaterialDefaultAsset.h"
#include "System/WorldBakedTexture.h"
#include "System/V3DTerrain.h"
#include "System/V3DImpostor.h"
#include "System/V3DTextureCompression.h"
#include "System/V3DMaterialTextureArray.h"
#include "System/V3DStreamingBudget.h"
#include "Misc/App.h"
#include "Misc/ScopeExit.h"

#include "Async/ParallelFor.h"
#include "Animation/Skeleton.h"
#include "Dom/JsonObject.h"
#include "ReferenceSkeleton.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/StaticMesh.h"
#include "Engine/Texture2D.h"
#include "Engine/Texture2DArray.h"
#include "Materials/Material.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Materials/MaterialInterface.h"
#include "PixelFormat.h"
#include "V3DRuntimeServices.h"
#include "System/SafeFileIO.h"
#include "System/SimulatorFileServices.h"
#include "System/V3DRuntimeSafety.h"
#include "UObject/GCObject.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UnrealType.h"
#if WITH_DEV_AUTOMATION_TESTS
#include "Misc/AutomationTest.h"
#include "Model/V3DMaterialOverrideUtils.h"
#include "UObject/GarbageCollection.h"
#endif

/**
 * Request-local GC bridge for transient textures/materials stored in glTFRuntime POD structs.
 * Native stack pointers and non-reflected TMaps are not GC references; this guard keeps every
 * object alive from decoded bundle conversion through the synchronous mesh finalizer call.
 */
struct FWorldBakedBuildReferenceGuard final : public FGCObject
{
    void Add(UObject* Object)
    {
        if (IsValid(Object))
        {
            // Duplicate references are harmless to GC and cheaper than an O(N) AddUnique scan for
            // every material in a large model. The guard exists for one short build request only.
            References.Add(Object);
        }
    }

    void Reserve(const int32 ExpectedReferences)
    {
        References.Reserve(References.Num() + FMath::Max(0, ExpectedReferences));
    }

    virtual void AddReferencedObjects(FReferenceCollector& Collector) override
    {
        for (TObjectPtr<UObject>& Reference : References)
        {
            Collector.AddReferencedObject(Reference);
        }
    }

    virtual FString GetReferencerName() const override
    {
        return TEXT("FWorldBakedBuildReferenceGuard");
    }

    void AppendTo(TArray<TObjectPtr<UObject>>& OutReferences) const
    {
        OutReferences.Append(References);
    }

private:
    TArray<TObjectPtr<UObject>> References;
};

/** Native callback state survives facade collection without retaining a UObject or pixel buffer. */
struct FWorldBakedDependencyReadState
{
    bool bCompleted = false; // Game-thread-only, including rejection/shutdown completion.
    TArray<TFunction<void(bool)>> Waiters;

    void Complete(const bool bReady)
    {
        check(IsInGameThread());
        if (bCompleted) return;
        bCompleted = true;
        TArray<TFunction<void(bool)>> LocalWaiters = MoveTemp(Waiters);
        for (auto& Waiter : LocalWaiters)
            if (Waiter) Waiter(bReady);
    }
};

namespace WorldBakedModelAssetPrivate
{
    FString MeshFailureDetail(const TCHAR* Stage, const TArray<int32>& MeshIndices, const FString& Reason)
    {
        FString Indices;
        for (const int32 Index : MeshIndices)
        {
            if (!Indices.IsEmpty()) Indices += TEXT(",");
            Indices += FString::FromInt(Index);
        }
        return FString::Printf(TEXT("Stage=%s Meshes=[%s] %s"), Stage, *Indices, *Reason);
    }

    constexpr int32 MaxTextureMips = 32;
    constexpr int64 MaxTextureMipBytes = 1024ll * 1024ll * 1024ll;

    FString BuildDependencyReadKey(const TArray<int32>& MeshIndices)
    {
        TSet<int32> UniqueIndices;
        for (const int32 Index : MeshIndices) UniqueIndices.Add(Index);
        TArray<int32> Sorted = UniqueIndices.Array();
        Sorted.Sort();
        FString Key;
        Key.Reserve(Sorted.Num() * 12);
        for (const int32 Index : Sorted) Key += FString::Printf(TEXT("%d,"), Index);
        return Key;
    }

    bool IsRequestOuterUsable(const UObject* Outer)
    {
        check(IsInGameThread());
        if (!Outer) return true;
        if (!IsValid(Outer)) return false;
        const auto* GeneratedContext = Cast<UWorldGeneratedStaticMeshContext>(Outer);
        return !GeneratedContext || !GeneratedContext->IsBuildCancelled();
    }

    int32 ResolveRequestTextureLimit(const FglTFRuntimeMaterialsConfig& Config, const UObject* Context)
    {
        // Gameplay callers already snapshot the user cap. Facades have no world, so repeatedly
        // resolving settings from them would synchronously open settings.json on the game thread.
        const int32 Width = Config.ImagesConfig.MaxWidth;
        const int32 Height = Config.ImagesConfig.MaxHeight;
        const int32 Requested = Width > 0 && Height > 0 ? FMath::Min(Width, Height) : FMath::Max(Width, Height);
        return Requested > 0 ? FMath::Clamp(Requested, 64, 8192)
            : FV3DRuntimeServices::MaxTextureResolution(Context);
    }

    uint32 BuildMaterialConfigSignature(const FglTFRuntimeMaterialsConfig& Config)
    {
        uint32 Hash = 0x9e3779b9u;
        Hash = HashCombineFast(Hash, PointerHash(Config.ForceMaterial));
        Hash = HashCombineFast(Hash, GetTypeHash(Config.ImagesConfig.MaxWidth));
        Hash = HashCombineFast(Hash, GetTypeHash(Config.ImagesConfig.MaxHeight));
        Hash = HashCombineFast(Hash, GetTypeHash(Config.ImagesConfig.bCompressMips));
        Hash = HashCombineFast(Hash, GetTypeHash(Config.ImagesConfig.bStreaming));
        Hash = HashCombineFast(Hash, GetTypeHash(Config.bMaterialsOverrideMapInjectParams));
        Hash = HashCombineFast(Hash, GetTypeHash(Config.bSkipLoad));
        Hash = HashCombineFast(Hash, GetTypeHash(Config.bGeneratesMipMaps));
        Hash = HashCombineFast(Hash, GetTypeHash(Config.bLoadMipMaps));
        Hash = HashCombineFast(Hash, GetTypeHash(Config.SpecularFactor));

        TArray<FString> NamedKeys;
        Config.MaterialsOverrideByNameMap.GenerateKeyArray(NamedKeys);
        NamedKeys.Sort();
        for (const FString& Key : NamedKeys)
        {
            UMaterialInterface* const* Material = Config.MaterialsOverrideByNameMap.Find(Key);
            Hash = HashCombineFast(Hash, GetTypeHash(Key));
            Hash = HashCombineFast(Hash, PointerHash(Material ? *Material : nullptr));
        }

        const auto HashTypedMap = [&Hash](const TMap<EglTFRuntimeMaterialType, UMaterialInterface*>& Map)
        {
            // Include empty-map boundaries: moving the same override between shader families
            // changes material selection and must not reuse the previous family's cached MID.
            Hash = HashCombineFast(Hash, GetTypeHash(Map.Num()));
            TArray<EglTFRuntimeMaterialType> Keys;
            Map.GenerateKeyArray(Keys);
            Keys.Sort([](const EglTFRuntimeMaterialType A, const EglTFRuntimeMaterialType B)
            {
                return static_cast<uint8>(A) < static_cast<uint8>(B);
            });
            for (const EglTFRuntimeMaterialType Key : Keys)
            {
                UMaterialInterface* const* Material = Map.Find(Key);
                Hash = HashCombineFast(Hash, GetTypeHash(static_cast<uint8>(Key)));
                Hash = HashCombineFast(Hash, PointerHash(Material ? *Material : nullptr));
            }
        };
        HashTypedMap(Config.UberMaterialsOverrideMap);
        HashTypedMap(Config.UnlitOverrideMap);
        HashTypedMap(Config.MetallicRoughnessOverrideMap);
        HashTypedMap(Config.SpecularGlossinessOverrideMap);
        HashTypedMap(Config.ClearCoatOverrideMap);
        HashTypedMap(Config.SheenOverrideMap);
        HashTypedMap(Config.TransmissionOverrideMap);

        TArray<FString> ScalarKeys;
        Config.ScalarParamsOverrides.GenerateKeyArray(ScalarKeys);
        ScalarKeys.Sort();
        for (const FString& Key : ScalarKeys)
        {
            const float* Value = Config.ScalarParamsOverrides.Find(Key);
            Hash = HashCombineFast(Hash, GetTypeHash(Key));
            Hash = HashCombineFast(Hash, Value ? GetTypeHash(*Value) : 0u);
        }
        return Hash;
    }

    uint64 BuildMaterialCacheKey(
        const int32 MaterialId,
        const FglTFRuntimeMaterialsConfig& Config)
    {
        return (static_cast<uint64>(static_cast<uint32>(MaterialId)) << 32)
            | static_cast<uint64>(BuildMaterialConfigSignature(Config));
    }

    FString BuildSharedRenderMeshCacheKey(
        const TArray<int32>& MeshIndices,
        const FglTFRuntimeStaticMeshConfig& Config)
    {
        uint32 MeshConfigHash = 0x85ebca6bu;
        MeshConfigHash = HashCombineFast(MeshConfigHash, GetTypeHash(Config.bReverseWinding));
        MeshConfigHash = HashCombineFast(MeshConfigHash,
            GetTypeHash(static_cast<uint8>(Config.NormalsGenerationStrategy)));
        MeshConfigHash = HashCombineFast(MeshConfigHash,
            GetTypeHash(static_cast<uint8>(Config.TangentsGenerationStrategy)));
        MeshConfigHash = HashCombineFast(MeshConfigHash, GetTypeHash(Config.bReverseTangents));
        MeshConfigHash = HashCombineFast(MeshConfigHash, GetTypeHash(Config.bUseHighPrecisionUVs));
        MeshConfigHash = HashCombineFast(MeshConfigHash, GetTypeHash(Config.bUseHighPrecisionTangentBasis));
        MeshConfigHash = HashCombineFast(MeshConfigHash, GetTypeHash(Config.bGenerateStaticMeshDescription));
        MeshConfigHash = HashCombineFast(MeshConfigHash, GetTypeHash(Config.bBuildLumenCards));

        FString Key = FString::Printf(
            TEXT("mat=%08x;mesh=%08x;mul=%08x;lod="),
            BuildMaterialConfigSignature(Config.MaterialsConfig),
            MeshConfigHash,
            GetTypeHash(Config.LODScreenSizeMultiplier));
        Key.Reserve(Key.Len() + MeshIndices.Num() * 16 + Config.LODScreenSize.Num() * 24);
        for (const int32 MeshIndex : MeshIndices)
        {
            Key += FString::Printf(TEXT("%d,"), MeshIndex);
        }
        Key += TEXT(";screen=");
        TArray<int32> ScreenKeys;
        Config.LODScreenSize.GenerateKeyArray(ScreenKeys);
        ScreenKeys.Sort();
        for (const int32 ScreenKey : ScreenKeys)
        {
            const float* ScreenSize = Config.LODScreenSize.Find(ScreenKey);
            Key += FString::Printf(
                TEXT("%d:%08x,"), ScreenKey, ScreenSize ? GetTypeHash(*ScreenSize) : 0u);
        }
        return Key;
    }

    enum class EBakedMaterialFamily : uint8
    {
        Unknown,
        MetallicRoughness,
        SpecularGlossiness,
        Unlit,
        ClearCoat,
        Sheen,
        Transmission
    };

    EBakedMaterialFamily ResolveMaterialFamily(
        const FGWorldBakedMaterial& Baked,
        UMaterialInterface* SourceMaterial)
    {
        const auto HasPositiveScalar = [&Baked](const TCHAR* Name)
        {
            return Baked.Scalars.ContainsByPredicate([Name](const FGWorldBakedScalarParameter& Parameter)
            {
                return Parameter.Name == Name && FMath::IsFinite(Parameter.Value) && Parameter.Value > 0.0f;
            });
        };
        const auto HasPositiveColor = [&Baked](const TCHAR* Name)
        {
            return Baked.Vectors.ContainsByPredicate([Name](const FGWorldBakedVectorParameter& Parameter)
            {
                const FLinearColor& Value = Parameter.Value;
                return Parameter.Name == Name
                    && FMath::IsFinite(Value.R) && FMath::IsFinite(Value.G) && FMath::IsFinite(Value.B)
                    && (Value.R > 0.0f || Value.G > 0.0f || Value.B > 0.0f);
            });
        };

        EBakedMaterialFamily SourceFamily = EBakedMaterialFamily::Unknown;
        UMaterial* SourceBase = IsValid(SourceMaterial) ? SourceMaterial->GetMaterial() : nullptr;
        if (IsValid(SourceBase))
        {
            const FMaterialShadingModelField ShadingModels = SourceBase->GetShadingModels();
            if (ShadingModels.HasShadingModel(MSM_ThinTranslucent))
                SourceFamily = EBakedMaterialFamily::Transmission;
            else if (ShadingModels.HasShadingModel(MSM_Cloth))
                SourceFamily = EBakedMaterialFamily::Sheen;
            else if (ShadingModels.HasShadingModel(MSM_ClearCoat))
                SourceFamily = EBakedMaterialFamily::ClearCoat;
            else if (ShadingModels.HasShadingModel(MSM_Unlit))
                SourceFamily = EBakedMaterialFamily::Unlit;
        }

        // Capturing stores the actual UMaterial master, including for plugin instances. These
        // exact identities distinguish DefaultLit metallic/roughness from specular/glossiness;
        // an arbitrary project DefaultLit shader is not evidence of the glTF parameter contract.
        const FString& Path = Baked.BaseMaterialPath;
        if (SourceFamily == EBakedMaterialFamily::Unknown)
        {
            if (Path == TEXT("/glTFRuntime/M_glTFRuntimeBase.M_glTFRuntimeBase"))
                SourceFamily = EBakedMaterialFamily::MetallicRoughness;
            else if (Path == TEXT("/glTFRuntime/M_glTFRuntime_SG_Base.M_glTFRuntime_SG_Base"))
                SourceFamily = EBakedMaterialFamily::SpecularGlossiness;
            else if (Path == TEXT("/glTFRuntime/M_Transmission_glTFRuntimeBase.M_Transmission_glTFRuntimeBase"))
                SourceFamily = EBakedMaterialFamily::Transmission;
            else if (Path == TEXT("/glTFRuntime/M_ClearCoat_glTFRuntimeBase.M_ClearCoat_glTFRuntimeBase"))
                SourceFamily = EBakedMaterialFamily::ClearCoat;
            else if (Path == TEXT("/glTFRuntime/M_Unlit_glTFRuntimeBase.M_Unlit_glTFRuntimeBase"))
                SourceFamily = EBakedMaterialFamily::Unlit;
        }

        // A bake can retain several extension parameters. Match glTFRuntime's final selection
        // order (transmission wins over sheen and clearcoat), ignoring neutral factor defaults.
        if (SourceFamily == EBakedMaterialFamily::Transmission || HasPositiveScalar(TEXT("transmissionFactor")))
            return EBakedMaterialFamily::Transmission;
        if (SourceFamily == EBakedMaterialFamily::Sheen || HasPositiveColor(TEXT("sheenColorFactor")))
            return EBakedMaterialFamily::Sheen;
        if (SourceFamily == EBakedMaterialFamily::ClearCoat || HasPositiveScalar(TEXT("clearcoatFactor")))
            return EBakedMaterialFamily::ClearCoat;
        if (SourceFamily == EBakedMaterialFamily::Unlit || Baked.bUnlit)
            return EBakedMaterialFamily::Unlit;

        // Custom specular/glossiness masters still have an identifiable glTF parameter pair.
        // A specularFactor alone also occurs in metallic/roughness and cannot select this family.
        const bool bHasGlossiness = Baked.Scalars.ContainsByPredicate([](const FGWorldBakedScalarParameter& Parameter)
        {
            return Parameter.Name == TEXT("glossinessFactor") && FMath::IsFinite(Parameter.Value);
        });
        if (bHasGlossiness && (Baked.Vectors.ContainsByPredicate([](const FGWorldBakedVectorParameter& Parameter)
            { return Parameter.Name == TEXT("specularFactor"); })
            || Baked.Textures.ContainsByPredicate([](const FGWorldBakedTextureParameter& Parameter)
            { return Parameter.Name == TEXT("specularGlossinessTexture"); })))
        {
            return EBakedMaterialFamily::SpecularGlossiness;
        }
        return SourceFamily;
    }

    struct FMaterialSelection
    {
        int32 Family = 0;
        int32 Alpha = 0;
        int32 Slot = 0;
        bool bDynamic = false;
    };
    FMaterialSelection GetMaterialSelection(const FGWorldBakedMaterial& Baked, const FglTFRuntimeMaterialsConfig& Config)
    {
        FMaterialSelection Result;
        int32 RequestFamily = 0;
        if (Config.MaterialsOverrideByNameMap.Contains(TEXT("V3D.DefaultFamily.1"))) RequestFamily = 1;
        if (Config.MaterialsOverrideByNameMap.Contains(TEXT("V3D.DefaultFamily.2"))) RequestFamily = 2;
        Result.Family = RequestFamily;
        int32 DynamicState = 0;
        uint8 Mode = 0;
        uint8 TwoSidedMode = 0;
        for (const auto& Value : Baked.Scalars)
        {
            if (!FMath::IsFinite(Value.Value)) continue;
            if (Value.Name == TEXT("V3D.Internal.Family")) Result.Family = FMath::RoundToInt(FMath::Clamp(Value.Value, 0.f, 2.f));
            if (Value.Name == TEXT("V3D.Internal.Dynamic")) DynamicState = Value.Value >= 0.5f ? 1 : 0;
            if (Value.Name == TEXT("V3D.Internal.Mode")) Mode = v3d_runtime::normalize_material_mode(uint8(FMath::RoundToInt(FMath::Clamp(Value.Value, 0.f, 7.f))));
            if (Value.Name == TEXT("V3D.Internal.TwoSided")) TwoSidedMode = v3d_runtime::normalize_two_sided_mode(uint8(FMath::RoundToInt(FMath::Clamp(Value.Value, 0.f, 2.f))));
        }
        if (Mode == 0)
            for (uint8 Policy : {uint8(1), uint8(2), uint8(3), uint8(4), uint8(5), uint8(6), uint8(7)})
                if (Config.MaterialsOverrideByNameMap.Contains(FString::Printf(TEXT("V3D.Policy.%d"), Policy)))
                { Mode = v3d_runtime::normalize_material_mode(Policy); break; }
        if (TwoSidedMode == 0)
            for (uint8 TS : {uint8(1), uint8(2)})
                if (Config.MaterialsOverrideByNameMap.Contains(FString::Printf(TEXT("V3D.TwoSided.%d"), TS)))
                { TwoSidedMode = TS; break; }
        Result.Alpha = v3d_runtime::material_alpha(Baked.MaterialType, Mode);
        Result.Slot = v3d_runtime::material_parent_slot(Result.Family, Result.Alpha, v3d_runtime::material_two_sided_override(Baked.MaterialType, Mode, TwoSidedMode));
        Result.bDynamic = v3d_runtime::material_is_dynamic(DynamicState, RequestFamily);
        return Result;
    }

    UMaterialInterface* SelectBaseMaterial(
        const FGWorldBakedMaterial& Baked,
        const FglTFRuntimeMaterialsConfig& Config,
        const UObject* Context)
    {
        const FMaterialSelection Selection = GetMaterialSelection(Baked, Config);
        const auto SingleSided = [](UMaterialInterface* Material) -> UMaterialInterface*
        { return IsValid(Material) && !Material->IsTwoSided() ? Material : nullptr; };
        // Terrain uses an array/weight shader contract. Generic glTF material overrides cannot
        // consume these channels. Resolve from the central AssetRegistry or explicit palette override first.
        if (V3DTerrain::IsPaletteMaterial(Baked))
        {
            if (UMaterialInterface* const* Named = Config.MaterialsOverrideByNameMap.Find(Baked.Name))
                if (IsValid(*Named)) return SingleSided(*Named);
            if (UMaterialInterface* const* Palette = Config.MaterialsOverrideByNameMap.Find(TEXT("V3D.TerrainPalette")))
                if (IsValid(*Palette)) return SingleSided(*Palette);
            return SingleSided(V3DTerrain::ResolveMaterial(Context, Baked.BaseMaterialPath));
        }
        if (V3DImpostor::IsImpostorMaterial(Baked))
        {
            if (UMaterialInterface* const* Named = Config.MaterialsOverrideByNameMap.Find(Baked.Name))
                if (IsValid(*Named)) return *Named;
            if (UMaterialInterface* const* Impostor = Config.MaterialsOverrideByNameMap.Find(TEXT("V3D.Impostor")))
                if (IsValid(*Impostor)) return *Impostor;
            if (UMaterialInterface* Resolved = V3DImpostor::ResolveMaterial(Context, Baked.BaseMaterialPath))
                return Resolved;
        }
        const bool bTwoSided = v3d_runtime::material_is_two_sided(Baked.MaterialType);
        const auto OpaqueFallback = [&Config, bTwoSided]() -> UMaterialInterface*
        {
            for (int32 Slot : {bTwoSided ? 4 : 0, 0})
                if (UMaterialInterface* const* Parent = Config.MaterialsOverrideByNameMap.Find(FString::Printf(TEXT("V3D.Slot.%d"), Slot)))
                    if (FV3DMaterialAssetReferences::MatchesSlot(*Parent, Slot)) return *Parent;
            return nullptr;
        };
        const auto Supported = [](UMaterialInterface* Parent) -> UMaterialInterface*
        { return FV3DMaterialAssetReferences::IsSupportedParent(Parent) ? Parent : nullptr; };
        // Explicit overrides and reserved names must precede the generic registry slots.
        if (auto* Forced = Supported(Config.ForceMaterial)) return Forced;
        if (UMaterialInterface* const* Named = Config.MaterialsOverrideByNameMap.Find(Baked.Name))
            return Supported(*Named) ? *Named : OpaqueFallback();
        auto FindReservedEntry = [&](const FString& Normalized) -> UMaterialInterface* const*
        {
            if (Normalized.IsEmpty()) return nullptr;
            if (UMaterialInterface* const* Exact = Config.MaterialsOverrideByNameMap.Find(TEXT("V3D.Reserved.") + Normalized))
            {
                return Exact;
            }
            const FString Underscored = Normalized.Replace(TEXT(" "), TEXT("_")).Replace(TEXT("-"), TEXT("_"));
            if (Underscored != Normalized)
            {
                if (UMaterialInterface* const* Alt = Config.MaterialsOverrideByNameMap.Find(TEXT("V3D.Reserved.") + Underscored))
                {
                    return Alt;
                }
            }
            // Support explicit dot-suffix reserved names (e.g. Window.glass, Car.tinted_glass)
            // without matching arbitrary substrings like glass_opaque or fiberglass.
            int32 DotIndex = INDEX_NONE;
            if (Normalized.FindLastChar(TEXT('.'), DotIndex) && DotIndex + 1 < Normalized.Len())
            {
                const FString Suffix = Normalized.Mid(DotIndex + 1);
                if (UMaterialInterface* const* BySuffix = Config.MaterialsOverrideByNameMap.Find(TEXT("V3D.Reserved.") + Suffix))
                {
                    return BySuffix;
                }
                const FString SuffixUnderscored = Suffix.Replace(TEXT(" "), TEXT("_")).Replace(TEXT("-"), TEXT("_"));
                if (SuffixUnderscored != Suffix)
                {
                    if (UMaterialInterface* const* BySuffixAlt = Config.MaterialsOverrideByNameMap.Find(TEXT("V3D.Reserved.") + SuffixUnderscored))
                    {
                        return BySuffixAlt;
                    }
                }
            }
            return nullptr;
        };
        const FString NormalizedName = FV3DMaterialAssetReferences::NormalizeMaterialName(Baked.Name);
        if (UMaterialInterface* const* Reserved = FindReservedEntry(NormalizedName))
            return FV3DMaterialAssetReferences::IsSupportedReservedParent(*Reserved) ? *Reserved : OpaqueFallback();
        // Any material whose name ends with .foliage (case-insensitive, optional .001 suffix stripped)
        // uses the dedicated AssetRegistry.FoliageMaterial parent (like TerrainMaterial), never exact "foliage".
        if (NormalizedName.EndsWith(TEXT(".foliage")))
        {
            if (UMaterialInterface* const* Foliage = Config.MaterialsOverrideByNameMap.Find(TEXT("V3D.Foliage")))
                if (Supported(*Foliage)) return *Foliage;
        }
        // Any material whose name ends with .decal or .decal.static (case-insensitive, optional .001 suffix stripped)
        // inherits from the dedicated AssetRegistry.DecalMaterial (MD_DeferredDecal) parent.
        if (NormalizedName.EndsWith(TEXT(".decal")) || NormalizedName.EndsWith(TEXT(".decal.static")))
        {
            if (UMaterialInterface* const* Decal = Config.MaterialsOverrideByNameMap.Find(TEXT("V3D.Decal")))
                if (FV3DMaterialAssetReferences::IsSupportedDecalParent(*Decal)) return *Decal;
        }
        if (Config.MaterialsOverrideByNameMap.Contains(TEXT("V3D.Slot.0")))
        {
            UMaterialInterface* const* Slot = Config.MaterialsOverrideByNameMap.Find(FString::Printf(TEXT("V3D.Slot.%d"), Selection.Slot));
            return Slot && FV3DMaterialAssetReferences::MatchesSlot(*Slot, Selection.Slot) ? *Slot : OpaqueFallback();
        }

        UMaterialInterface* SourceMaterial = LoadObject<UMaterialInterface>(nullptr, *Baked.BaseMaterialPath);
        const EBakedMaterialFamily Family = ResolveMaterialFamily(Baked, SourceMaterial);
        const TMap<EglTFRuntimeMaterialType, UMaterialInterface*>* Overrides = nullptr;
        switch (Family)
        {
        case EBakedMaterialFamily::MetallicRoughness: Overrides = &Config.MetallicRoughnessOverrideMap; break;
        case EBakedMaterialFamily::SpecularGlossiness: Overrides = &Config.SpecularGlossinessOverrideMap; break;
        case EBakedMaterialFamily::Unlit: Overrides = &Config.UnlitOverrideMap; break;
        case EBakedMaterialFamily::ClearCoat: Overrides = &Config.ClearCoatOverrideMap; break;
        case EBakedMaterialFamily::Sheen: Overrides = &Config.SheenOverrideMap; break;
        case EBakedMaterialFamily::Transmission: Overrides = &Config.TransmissionOverrideMap; break;
        default: break;
        }
        const EglTFRuntimeMaterialType Type = static_cast<EglTFRuntimeMaterialType>(v3d_runtime::runtime_material_type(Baked.MaterialType));
        if (Overrides)
        {
            if (UMaterialInterface* const* Typed = Overrides->Find(Type))
                if (Supported(*Typed)) return *Typed;
        }
        if (Overrides && Type != static_cast<EglTFRuntimeMaterialType>(Baked.MaterialType))
            if (UMaterialInterface* const* Typed = Overrides->Find(static_cast<EglTFRuntimeMaterialType>(Baked.MaterialType)))
                if (Supported(*Typed)) return *Typed;
        if (Family == EBakedMaterialFamily::MetallicRoughness)
        {
            if (UMaterialInterface* const* Typed = Config.UberMaterialsOverrideMap.Find(Type))
            {
                if (Supported(*Typed)) return *Typed;
            }
        }

        // A generic PBR override cannot reproduce a clearcoat/transmission/cloth shader or an
        // unrecognized custom contract. Preserve the captured master when no matching family
        // override was supplied. Its cooked asset identity already exists in the archive format.
        if (Family == EBakedMaterialFamily::MetallicRoughness)
            if (UMaterialInterface* const* Typed = Config.UberMaterialsOverrideMap.Find(static_cast<EglTFRuntimeMaterialType>(Baked.MaterialType)))
                if (Supported(*Typed)) return *Typed;
        return Supported(SourceMaterial) ? SourceMaterial : OpaqueFallback();
    }

    bool CheckedMultiply(const int64 A, const int64 B, int64& Out)
    {
        if (A <= 0 || B <= 0 || A > MAX_int64 / B)
        {
            Out = 0;
            return false;
        }
        Out = A * B;
        return true;
    }

    /**
     * Validates every field that is consumed by FTexturePlatformData/RHI. A CRC only proves that a
     * member matches its directory entry; it does not make malicious dimensions or enums safe.
     */
    bool ValidateTextureLayout(const FGWorldBakedTexture& Baked, FString& OutError)
    {
        if (Baked.SizeX <= 0 || Baked.SizeY <= 0
            || Baked.NumLayers <= 0 || Baked.NumLayers > 2048
            || (!Baked.bTextureArray && Baked.NumLayers != 1)
            || Baked.PixelFormat <= PF_Unknown || Baked.PixelFormat >= PF_MAX
            || Baked.AddressX >= static_cast<uint8>(TA_MAX)
            || Baked.AddressY >= static_cast<uint8>(TA_MAX)
            || Baked.Filter >= static_cast<uint8>(TF_MAX)
            || Baked.LODGroup >= static_cast<uint8>(TEXTUREGROUP_MAX)
            || Baked.Mips.IsEmpty() || Baked.Mips.Num() > MaxTextureMips)
        {
            OutError = FString::Printf(
                TEXT("Unsupported baked texture metadata: %s"), *Baked.Name);
            return false;
        }

        const bool bPrimarySupported = GPixelFormats[Baked.PixelFormat].Supported;
        const bool bUseAltVariant = !bPrimarySupported
            && Baked.AltPixelFormat > PF_Unknown && Baked.AltPixelFormat < PF_MAX
            && GPixelFormats[Baked.AltPixelFormat].Supported
            && !Baked.AltMips.IsEmpty();
        const int32 ActiveFormat = bUseAltVariant ? Baked.AltPixelFormat : Baked.PixelFormat;
        const TArray<FGWorldBakedTextureMip>& ActiveMips = bUseAltVariant ? Baked.AltMips : Baked.Mips;

        const FPixelFormatInfo& Format = GPixelFormats[ActiveFormat];
        const bool bCanSoftwareDecodeDXT = !Format.Supported
            && (ActiveFormat == PF_DXT1 || ActiveFormat == PF_DXT5)
            && GPixelFormats[PF_B8G8R8A8].Supported;
        const int32 ValBlockSizeX = Format.Supported ? Format.BlockSizeX : (bCanSoftwareDecodeDXT ? 4 : 0);
        const int32 ValBlockSizeY = Format.Supported ? Format.BlockSizeY : (bCanSoftwareDecodeDXT ? 4 : 0);
        const int32 ValBlockSizeZ = Format.Supported ? Format.BlockSizeZ : (bCanSoftwareDecodeDXT ? 1 : 0);
        const int32 ValBlockBytes = Format.Supported ? Format.BlockBytes
            : (ActiveFormat == PF_DXT1 ? 8 : (ActiveFormat == PF_DXT5 ? 16 : 0));

        if ((!Format.Supported && !bCanSoftwareDecodeDXT) || ValBlockSizeX <= 0 || ValBlockSizeY <= 0
            || ValBlockSizeZ != 1 || ValBlockBytes <= 0)
        {
            OutError = FString::Printf(
                TEXT("Baked texture pixel format is unsupported on this platform: %s"),
                *Baked.Name);
            return false;
        }

        int32 ExpectedSizeX = Baked.SizeX;
        int32 ExpectedSizeY = Baked.SizeY;
        for (const FGWorldBakedTextureMip& Mip : ActiveMips)
        {
            if (Mip.SizeX != ExpectedSizeX || Mip.SizeY != ExpectedSizeY
                || Mip.SizeZ != Baked.NumLayers || Mip.Bytes.IsEmpty())
            {
                OutError = FString::Printf(
                    TEXT("Baked texture has an invalid mip chain: %s"), *Baked.Name);
                return false;
            }

            const int64 BlocksX =
                (static_cast<int64>(Mip.SizeX) + ValBlockSizeX - 1) / ValBlockSizeX;
            const int64 BlocksY =
                (static_cast<int64>(Mip.SizeY) + ValBlockSizeY - 1) / ValBlockSizeY;
            const int64 BlocksZ =
                (static_cast<int64>(Mip.SizeZ) + ValBlockSizeZ - 1) / ValBlockSizeZ;
            int64 BlockCountXY = 0;
            int64 BlockCount = 0;
            int64 ExpectedBytes = 0;
            if (!CheckedMultiply(BlocksX, BlocksY, BlockCountXY)
                || !CheckedMultiply(BlockCountXY, BlocksZ, BlockCount)
                || !CheckedMultiply(BlockCount, ValBlockBytes, ExpectedBytes)
                || ExpectedBytes > MaxTextureMipBytes
                || ExpectedBytes != static_cast<int64>(Mip.Bytes.Num()))
            {
                OutError = FString::Printf(
                    TEXT("Baked texture mip byte count is invalid: %s"), *Baked.Name);
                return false;
            }

            ExpectedSizeX = FMath::Max(1, ExpectedSizeX >> 1);
            ExpectedSizeY = FMath::Max(1, ExpectedSizeY >> 1);
        }
        return true;
    }

    /**
     * Attaches the data-free parser required by glTFRuntime's RuntimeLOD finalizers. The caller
     * must already own FV3DRuntimeSafety's synchronous native gate because parser construction and
     * SetParser touch the same third-party mutable state as mesh creation.
     */
    bool InitializeEmptyMeshBuilder(UglTFRuntimeAsset* Builder)
    {
        if (!IsValid(Builder))
        {
            return false;
        }
        const TSharedRef<FJsonObject> EmptyRoot = MakeShared<FJsonObject>();
        const TSharedRef<FglTFRuntimeParser> EmptyParser =
            MakeShared<FglTFRuntimeParser>(EmptyRoot, FMatrix::Identity, 1.0f);
        return Builder->SetParser(EmptyParser);
    }

    /**
     * Keeps USkeleton::BoneTree in lockstep with FReferenceSkeleton::GetRawBoneNum() after adding
     * bones via FReferenceSkeletonModifier so retargeting queries and linkup validation never see
     * a shorter BoneTree than ReferenceSkeleton.
     */
    void SyncSkeletonBoneTreeLength(USkeleton* Skeleton)
    {
        if (!IsValid(Skeleton))
        {
            return;
        }
        const int32 TargetBoneCount = Skeleton->GetReferenceSkeleton().GetRawBoneNum();
        if (TargetBoneCount <= 0)
        {
            return;
        }
        if (FArrayProperty* BoneTreeProp = FindFProperty<FArrayProperty>(USkeleton::StaticClass(), TEXT("BoneTree")))
        {
            FScriptArrayHelper ArrayHelper(BoneTreeProp, BoneTreeProp->ContainerPtrToValuePtr<void>(Skeleton));
            if (ArrayHelper.Num() < TargetBoneCount)
            {
                ArrayHelper.Resize(TargetBoneCount);
            }
        }
    }

    /**
     * Silently pre-merges any missing bones from decoded RuntimeLOD skeletons into the target
     * runtime USkeleton before glTFRuntime invokes USkeleton::MergeAllBonesToBoneTree().
     * This prevents Unreal's per-bone "The Skeleton ... is missing bones that SkeletalMesh ...
     * needs. They will be added now. Please save the Skeleton!" warning spam on transient
     * runtime character skeletons while keeping ReferenceSkeleton and BoneTree synchronized.
     */
    void PreMergeRuntimeSkeletonBones(
        USkeleton* Skeleton,
        const TArray<FglTFRuntimeMeshLOD>& LODs,
        const FglTFRuntimeSkeletalMeshConfig& Config)
    {
        check(IsInGameThread());
        if (!IsValid(Skeleton) || !Config.bMergeAllBonesToBoneTree || Config.bOverwriteRefSkeleton || LODs.IsEmpty())
        {
            return;
        }

        const TArray<FglTFRuntimeBone>* SourceBones = nullptr;
        for (const FglTFRuntimeMeshLOD& LOD : LODs)
        {
            if (!LOD.Skeleton.IsEmpty())
            {
                SourceBones = &LOD.Skeleton;
                break;
            }
        }
        if (!SourceBones || SourceBones->IsEmpty())
        {
            return;
        }

        const TArray<FglTFRuntimeBone>& Bones = *SourceBones;
        const int32 BoneCount = Bones.Num();

        // Fast path: avoid constructing a modifier or rebuilding ref-skeleton when all bones exist.
        const FReferenceSkeleton& ExistingRef = Skeleton->GetReferenceSkeleton();
        bool bHasMissingBone = false;
        for (int32 i = 0; i < BoneCount; ++i)
        {
            if (Bones[i].BoneName.IsEmpty())
            {
                continue;
            }
            const FName BoneName(*Bones[i].BoneName);
            if (BoneName != NAME_None && ExistingRef.FindBoneIndex(BoneName) == INDEX_NONE)
            {
                bHasMissingBone = true;
                break;
            }
        }
        if (!bHasMissingBone)
        {
            return;
        }

        bool bHasRoot = ExistingRef.GetRawBoneNum() > 0;
        int32 AddedCount = 0;
        {
            FReferenceSkeletonModifier SkeletonModifier(Skeleton);
            TArray<uint8> VisitState;
            VisitState.SetNumZeroed(BoneCount); // 0 = unvisited, 1 = visiting, 2 = visited

            auto EnsureBoneAdded = [&](auto& Self, const int32 Index) -> int32
            {
                if (!Bones.IsValidIndex(Index))
                {
                    return INDEX_NONE;
                }
                const FglTFRuntimeBone& Bone = Bones[Index];
                if (Bone.BoneName.IsEmpty())
                {
                    VisitState[Index] = 2;
                    return INDEX_NONE;
                }
                const FName BoneName(*Bone.BoneName);
                if (BoneName == NAME_None)
                {
                    VisitState[Index] = 2;
                    return INDEX_NONE;
                }
                const int32 ExistingIdx = SkeletonModifier.FindBoneIndex(BoneName);
                if (ExistingIdx != INDEX_NONE)
                {
                    VisitState[Index] = 2;
                    return ExistingIdx;
                }
                if (VisitState[Index] != 0)
                {
                    return INDEX_NONE;
                }
                VisitState[Index] = 1;

                int32 NewParentIndex = INDEX_NONE;
                if (Bone.ParentIndex != INDEX_NONE && Bones.IsValidIndex(Bone.ParentIndex) && Bone.ParentIndex != Index)
                {
                    NewParentIndex = Self(Self, Bone.ParentIndex);
                }
                if (NewParentIndex == INDEX_NONE && bHasRoot)
                {
                    // Maintain a single root on the target skeleton; attach extra top-level bones to root 0.
                    NewParentIndex = 0;
                }

                const FTransform SafeTransform = Bone.Transform.ContainsNaN() ? FTransform::Identity : Bone.Transform;
                const FMeshBoneInfo NewBoneInfo(BoneName, Bone.BoneName, NewParentIndex);
                SkeletonModifier.Add(NewBoneInfo, SafeTransform);
                bHasRoot = true;
                ++AddedCount;
                VisitState[Index] = 2;
                return SkeletonModifier.FindBoneIndex(BoneName);
            };

            for (int32 i = 0; i < BoneCount; ++i)
            {
                if (VisitState[i] == 0)
                {
                    EnsureBoneAdded(EnsureBoneAdded, i);
                }
            }
        }

        if (AddedCount > 0)
        {
            SyncSkeletonBoneTreeLength(Skeleton);
        }
    }

    /**
     * Converts archive POD arrays into glTFRuntime RuntimeLODs without touching any UObject.
     * This function is intentionally worker-safe and is the expensive half of reconstruction.
     */
    bool BuildRuntimeLODsDetached(
        FGWorldBakedAssetBundle& Bundle,
        const int32 SkinIndex,
        const bool bLoadMaterials,
        TArray<FglTFRuntimeMeshLOD>& OutLODs,
        TArray<TArray<int32>>& OutMaterialIds,
        FString& OutError,
        TFunctionRef<bool()> ShouldCancel = []() { return false; })
    {
        OutLODs.Reset();
        OutMaterialIds.Reset();
        OutError.Reset();

        const FGWorldBakedSkin* Skin = nullptr;
        if (SkinIndex != INDEX_NONE)
        {
            for (const FGWorldBakedSkin& Candidate : Bundle.Skins)
            {
                if (Candidate.SkinIndex == SkinIndex)
                {
                    Skin = &Candidate;
                    break;
                }
            }
            if (!Skin)
            {
                OutError = TEXT("The requested baked skin is absent");
                return false;
            }
        }

        OutLODs.SetNum(Bundle.Meshes.Num());
        OutMaterialIds.SetNum(Bundle.Meshes.Num());
        TArray<TPair<int32, int32>> PrimitiveTasks;
        for (int32 MeshArrayIndex = 0; MeshArrayIndex < Bundle.Meshes.Num(); ++MeshArrayIndex)
        {
            if (ShouldCancel()) return false;
            FGWorldBakedMesh& BakedMesh = Bundle.Meshes[MeshArrayIndex];
            FglTFRuntimeMeshLOD& LOD = OutLODs[MeshArrayIndex];
            LOD.bHasNormals = BakedMesh.bHasNormals;
            LOD.bHasTangents = BakedMesh.bHasTangents;
            LOD.bHasUV = BakedMesh.bHasUV;
            LOD.bHasVertexColors = BakedMesh.bHasVertexColors;
            LOD.AdditionalTransforms = MoveTemp(BakedMesh.AdditionalTransforms);

            if (Skin)
            {
                LOD.Skeleton.Reserve(Skin->Bones.Num());
                for (const FGWorldBakedBone& BakedBone : Skin->Bones)
                {
                    FglTFRuntimeBone& Bone = LOD.Skeleton.AddDefaulted_GetRef();
                    Bone.BoneName = BakedBone.Name;
                    Bone.ParentIndex = BakedBone.ParentIndex;
                    Bone.Transform = BakedBone.Transform;
                }
            }

            LOD.Primitives.SetNum(BakedMesh.Primitives.Num());
            OutMaterialIds[MeshArrayIndex].SetNum(BakedMesh.Primitives.Num());
            PrimitiveTasks.Reserve(PrimitiveTasks.Num() + BakedMesh.Primitives.Num());
            for (int32 PrimitiveIndex = 0; PrimitiveIndex < BakedMesh.Primitives.Num(); ++PrimitiveIndex)
            {
                PrimitiveTasks.Emplace(MeshArrayIndex, PrimitiveIndex);
            }
        }

        const auto CopyVec3f = [](const TArray<FVector3f>& Src, TArray<FVector>& Dst)
        {
            const int32 Count = Src.Num();
            Dst.SetNumUninitialized(Count);
            const FVector3f* __restrict SrcPtr = Src.GetData();
            FVector* __restrict DstPtr = Dst.GetData();
            for (int32 i = 0; i < Count; ++i) DstPtr[i] = FVector(SrcPtr[i]);
        };
        const auto CopyVec4f = [](const TArray<FVector4f>& Src, TArray<FVector4>& Dst)
        {
            const int32 Count = Src.Num();
            Dst.SetNumUninitialized(Count);
            const FVector4f* __restrict SrcPtr = Src.GetData();
            FVector4* __restrict DstPtr = Dst.GetData();
            for (int32 i = 0; i < Count; ++i) DstPtr[i] = FVector4(SrcPtr[i]);
        };
        const auto CopyVec2f = [](const TArray<FVector2f>& Src, TArray<FVector2D>& Dst)
        {
            const int32 Count = Src.Num();
            Dst.SetNumUninitialized(Count);
            const FVector2f* __restrict SrcPtr = Src.GetData();
            FVector2D* __restrict DstPtr = Dst.GetData();
            for (int32 i = 0; i < Count; ++i) DstPtr[i] = FVector2D(SrcPtr[i]);
        };

        const EParallelForFlags TaskFlags = PrimitiveTasks.Num() <= 1
            ? EParallelForFlags::ForceSingleThread
            : EParallelForFlags::Unbalanced;
        ParallelFor(PrimitiveTasks.Num(),
            [&Bundle, Skin, bLoadMaterials, &OutLODs, &OutMaterialIds, &PrimitiveTasks, &ShouldCancel,
                &CopyVec3f, &CopyVec4f, &CopyVec2f](const int32 TaskIndex)
            {
                if (ShouldCancel()) return;
                const int32 MeshArrayIndex = PrimitiveTasks[TaskIndex].Key;
                const int32 PrimitiveIndex = PrimitiveTasks[TaskIndex].Value;
                FGWorldBakedPrimitive& Baked =
                    Bundle.Meshes[MeshArrayIndex].Primitives[PrimitiveIndex];
                FglTFRuntimePrimitive& Primitive =
                    OutLODs[MeshArrayIndex].Primitives[PrimitiveIndex];

                CopyVec3f(Baked.Positions, Primitive.Positions);
                Baked.Positions.Empty();
                CopyVec3f(Baked.Normals, Primitive.Normals);
                Baked.Normals.Empty();
                CopyVec4f(Baked.Tangents, Primitive.Tangents);
                Baked.Tangents.Empty();

                Primitive.UVs.SetNum(Baked.UVs.Num());
                for (int32 Channel = 0; Channel < Baked.UVs.Num(); ++Channel)
                {
                    CopyVec2f(Baked.UVs[Channel], Primitive.UVs[Channel]);
                    Baked.UVs[Channel].Empty();
                }

                Primitive.Indices = MoveTemp(Baked.Indices);
                Primitive.Joints.SetNum(Baked.Joints.Num());
                for (int32 SetIndex = 0; SetIndex < Baked.Joints.Num(); ++SetIndex)
                {
                    const int32 JointCount = Baked.Joints[SetIndex].Num();
                    Primitive.Joints[SetIndex].SetNumUninitialized(JointCount);
                    const FGWorldBakedJoint4* __restrict SrcJoints = Baked.Joints[SetIndex].GetData();
                    FglTFRuntimeUInt16Vector4* __restrict DstJoints = Primitive.Joints[SetIndex].GetData();
                    for (int32 j = 0; j < JointCount; ++j)
                    {
                        DstJoints[j].X = SrcJoints[j].X;
                        DstJoints[j].Y = SrcJoints[j].Y;
                        DstJoints[j].Z = SrcJoints[j].Z;
                        DstJoints[j].W = SrcJoints[j].W;
                    }
                    Baked.Joints[SetIndex].Empty();
                }

                Primitive.Weights.SetNum(Baked.Weights.Num());
                for (int32 SetIndex = 0; SetIndex < Baked.Weights.Num(); ++SetIndex)
                {
                    CopyVec4f(Baked.Weights[SetIndex], Primitive.Weights[SetIndex]);
                    Baked.Weights[SetIndex].Empty();
                }

                // Colors in the public V3D terrain contract are linear weights, including alpha.
                // Stock glTFRuntime encodes Primitive.Colors via FLinearColor::ToFColor(true)
                // (sRGB on RGB, linear on A). Quantize terrain weights linearly and pre-decode
                // through FLinearColor(FColor) so stock glTFRuntime recovers the exact linear bytes.
                const bool bLinearTerrainWeights = Baked.MaterialName == TEXT("V3D.TerrainPalette");
                const int32 ColorCount = Baked.Colors.Num();
                if (ColorCount > 0)
                {
                    if (bLinearTerrainWeights)
                    {
                        Primitive.Colors.SetNumUninitialized(ColorCount);
                        const FVector4f* __restrict SrcColors = Baked.Colors.GetData();
                        FVector4* __restrict DstColors = Primitive.Colors.GetData();
                        for (int32 c = 0; c < ColorCount; ++c)
                        {
                            const FVector4f& Value = SrcColors[c];
                            const FColor LinearBytes = FLinearColor(Value.X, Value.Y, Value.Z, Value.W).ToFColor(false);
                            const FLinearColor Compensated(LinearBytes);
                            DstColors[c] = FVector4(Compensated.R, Compensated.G, Compensated.B, Compensated.A);
                        }
                    }
                    else
                    {
                        CopyVec4f(Baked.Colors, Primitive.Colors);
                    }
                }
                Baked.Colors.Empty();

                const int32 MorphCount = Baked.MorphTargets.Num();
                Primitive.MorphTargets.SetNum(MorphCount);
                for (int32 m = 0; m < MorphCount; ++m)
                {
                    FGWorldBakedMorphTarget& BakedMorph = Baked.MorphTargets[m];
                    FglTFRuntimeMorphTarget& Morph = Primitive.MorphTargets[m];
                    Morph.Name = BakedMorph.Name;
                    CopyVec3f(BakedMorph.Positions, Morph.Positions);
                    BakedMorph.Positions.Empty();
                    CopyVec3f(BakedMorph.Normals, Morph.Normals);
                    BakedMorph.Normals.Empty();
                }

                Primitive.OverrideBoneMap = !Baked.BoneMap.IsEmpty()
                    ? MoveTemp(Baked.BoneMap)
                    : (Skin ? Skin->JointBoneMap : TMap<int32, FName>());
                Primitive.WeightMaps = MoveTemp(Baked.WeightMaps);
                Primitive.MaterialName = MoveTemp(Baked.MaterialName);
                Primitive.Mode = Baked.Mode;
                Primitive.bHasMaterial = bLoadMaterials && Baked.bHasMaterial;
                Primitive.bHighPrecisionUVs = Baked.bHighPrecisionUVs;
                Primitive.bHighPrecisionWeights = Baked.bHighPrecisionWeights;
                Primitive.bDisableShadows = false;
                Primitive.bHasIndices = Baked.bHasIndices;
                OutMaterialIds[MeshArrayIndex][PrimitiveIndex] = Baked.MaterialId;
                Baked = FGWorldBakedPrimitive(); // Parallel tasks own distinct elements.
            }, TaskFlags);

        if (ShouldCancel()) return false;
        if (OutLODs.IsEmpty())
        {
            OutError = TEXT("The requested baked mesh set is empty");
            return false;
        }
        return true;
    }
}

/**
 * A decoded request keeps its admission permit/config pins until Completion runs. Resource
 * publication is split into small, tracked GT continuations so a parallel decode burst cannot
 * upload every texture/material before Slate gets another frame. The guard spans all slices;
 * a raw native map alone would allow GC to collect resources between frames.
 */
struct FWorldBakedMaterialAttachment final
    : public TSharedFromThis<FWorldBakedMaterialAttachment, ESPMode::ThreadSafe>
{
    using FCompletion = TFunction<void(FWorldBakedMaterialAttachment&, bool)>;

    FWorldBakedMaterialAttachment(UWorldBakedModelAsset* InOwner, UObject* InOuter,
        const uint64 InReadId, FGWorldBakedAssetBundle&& InBundle,
        TArray<FglTFRuntimeMeshLOD>&& InLODs, TArray<TArray<int32>>&& InMaterialIds,
        const FglTFRuntimeMaterialsConfig& InConfig, FCompletion InCompletion,
        TSharedPtr<FThreadSafeCounter, ESPMode::ThreadSafe> InCancellation = nullptr)
        : Owner(InOwner), Outer(InOuter), bHadOuter(InOuter != nullptr), ReadId(InReadId)
        , Bundle(MoveTemp(InBundle)), LODs(MoveTemp(InLODs)), MaterialIds(MoveTemp(InMaterialIds))
        , Config(InConfig), Completion(MoveTemp(InCompletion)), Cancellation(MoveTemp(InCancellation))
    {
        check(IsInGameThread());
        Guard.Add(Owner);
        Guard.Add(InOuter);
    }

    ~FWorldBakedMaterialAttachment()
    {
        check(IsInGameThread());
        if (ReadId != 0) Owner->ReleaseReadReferences(ReadId);
    }

    void Schedule()
    {
        check(IsInGameThread());
        // DispatchTrackedGameThread executes inline on GT. Always queue this continuation to
        // share the normal-frame 2 ms publication budget rather than recursively draining it.
        const auto Self = AsShared();
        if (!FSafeFileIO::DispatchTrackedGameThreadDeferred([Self]() { Self->RunSlice(); }, true))
        {
            bCancelled = true;
            Finish(false);
        }
    }

    void RunSlice()
    {
        AdvanceOneUnit();
        if (!bFinished) Schedule();
    }

    void AdvanceOneUnit()
    {
        check(IsInGameThread());
        if (bFinished) return;
        if (FSafeFileIO::IsShuttingDown() || (Cancellation.IsValid() && Cancellation->GetValue() != 0) || (bHadOuter
            && (!Outer.IsValid() || !WorldBakedModelAssetPrivate::IsRequestOuterUsable(Outer.Get()))))
        {
            bCancelled = true;
            Finish(false);
            return;
        }
        if (!bInitialized)
        {
            bInitialized = true;
            Owner->RememberDependencies(Bundle);
            if (MaterialIds.Num() != LODs.Num())
            {
                Error = TEXT("Prepared RuntimeLOD material layout is inconsistent");
                Finish(false);
                return;
            }
            Guard.Reserve(Bundle.Textures.Num() + Bundle.Materials.Num() * 2 + 16);
            Textures.Reserve(Bundle.Textures.Num());
            Materials.Reserve(Bundle.Materials.Num());
        }
        if (Config.bSkipLoad)
        {
            Finish(true);
            return;
        }

        if (TextureIndex < Bundle.Textures.Num())
        {
            SetStage(TEXT("Textures"), Bundle.Textures.Num());
            auto& Baked = Bundle.Textures[TextureIndex++];
            UTexture* Texture = Owner->CreateTexture(Baked, Guard, Error, Bundle.MaxTextureResolution);
            Baked.Mips.Empty();
            Baked.AltMips.Empty();
            if (!Texture) { Finish(false); return; }
            Textures.Add(Baked.TextureId, Texture);
            return;
        }
        if (MaterialIndex < Bundle.Materials.Num())
        {
            SetStage(TEXT("Materials"), Bundle.Materials.Num());
            const auto& Baked = Bundle.Materials[MaterialIndex++];
            for (const auto& Parameter : Baked.Textures)
            {
                if (Parameter.TextureId == INDEX_NONE || Textures.Contains(Parameter.TextureId)) continue;
                UTexture* Texture = Owner->FindCachedTexture(Parameter.TextureId, Guard, Bundle.MaxTextureResolution);
                if (!IsValid(Texture))
                {
                    Error = FString::Printf(TEXT("Texture %d was omitted from archive I/O but is no longer resident"),
                        Parameter.TextureId);
                    Finish(false);
                    return;
                }
                Textures.Add(Parameter.TextureId, Texture);
            }
            UMaterialInterface* Material = Owner->CreateMaterial(Baked, Textures, Config, Guard, Error);
            if (!Material) { Finish(false); return; }
            Materials.Add(Baked.MaterialId, Material);
            return;
        }

        // Material cache hits can omit material.dat entirely. Resolve those references lazily
        // while binding, and bound large multi-primitive meshes just like the resource stages.
        SetStage(TEXT("MaterialBindings"), LODs.Num());
        int32 BoundPrimitives = 0;
        constexpr int32 MaxPrimitivesPerSlice = 256;
        while (LODIndex < LODs.Num() && BoundPrimitives < MaxPrimitivesPerSlice)
        {
            auto& LOD = LODs[LODIndex];
            if (MaterialIds[LODIndex].Num() != LOD.Primitives.Num())
            {
                Error = TEXT("Prepared RuntimeLOD primitive/material layout is inconsistent");
                Finish(false);
                return;
            }
            if (PrimitiveIndex >= LOD.Primitives.Num())
            {
                ++LODIndex;
                PrimitiveIndex = 0;
                continue;
            }
            const int32 MaterialId = MaterialIds[LODIndex][PrimitiveIndex];
            if (MaterialId != INDEX_NONE)
            {
                UMaterialInterface** Found = Materials.Find(MaterialId);
                if (!Found)
                {
                    UMaterialInterface* Cached = Owner->FindCachedMaterial(MaterialId, Config, Guard);
                    if (IsValid(Cached)) Found = &Materials.Add(MaterialId, Cached);
                }
                if (!Found || !IsValid(*Found))
                {
                    Error = TEXT("A mesh references a missing baked material");
                    Finish(false);
                    return;
                }
                LOD.Primitives[PrimitiveIndex].Material = *Found;
            }
            ++PrimitiveIndex;
            ++BoundPrimitives;
        }
        if (LODIndex >= LODs.Num()) Finish(true);
    }

    void Finish(const bool bReady)
    {
        check(IsInGameThread());
        if (bFinished) return;
        bFinished = true;
        StageCheckpoint.Reset();
        auto Callback = MoveTemp(Completion);
        if (Callback) Callback(*this, bReady);
        if (ReadId != 0)
        {
            Owner->ReleaseReadReferences(ReadId);
            ReadId = 0;
        }
        Bundle.Reset();
        LODs.Reset();
        MaterialIds.Reset();
        Textures.Reset();
        Materials.Reset();
    }

    void SetStage(const TCHAR* Name, const int32 Count)
    {
        if (Stage == Name) return;
        StageCheckpoint.Reset();
        Stage = Name;
        StageCheckpoint = MakeUnique<FScopedSimulatorLoadCheckpoint>(FString::Printf(
            TEXT("BakedResources.%s Source=%s Count=%d"), Name, *Owner->Reference, Count));
    }

    UWorldBakedModelAsset* Owner; // Kept alive by Guard across every queued continuation.
    TWeakObjectPtr<UObject> Outer;
    bool bHadOuter = false;
    uint64 ReadId = 0;
    FGWorldBakedAssetBundle Bundle;
    TArray<FglTFRuntimeMeshLOD> LODs;
    TArray<TArray<int32>> MaterialIds;
    FglTFRuntimeMaterialsConfig Config;
    FWorldBakedBuildReferenceGuard Guard;
    FCompletion Completion;
    TSharedPtr<FThreadSafeCounter, ESPMode::ThreadSafe> Cancellation;
    TMap<int32, UTexture*> Textures;
    TMap<int32, UMaterialInterface*> Materials;
    FString Error;
    FString Stage;
    TUniquePtr<FScopedSimulatorLoadCheckpoint> StageCheckpoint;
    bool bCancelled = false;
    bool bInitialized = false;
    bool bFinished = false;
    int32 TextureIndex = 0;
    int32 MaterialIndex = 0;
    int32 LODIndex = 0;
    int32 PrimitiveIndex = 0;
};

bool UWorldBakedModelAsset::Initialize(const FGuid& ModelId, const FString& ModelReference,
    const TSharedPtr<FGWorldArchiveReader, ESPMode::ThreadSafe>& Archive, FString& OutError)
{
    check(IsInGameThread());
    if (!ModelId.IsValid() || !Archive.IsValid())
    {
        OutError = TEXT("Cannot initialize a baked asset from an invalid model record");
        return false;
    }

    FGWorldModelMetadata Metadata;
    FGWorldModelManifest LoadedManifest;
    if (!Archive->ReadModelMetadata(ModelId, Metadata, OutError)
        || !Archive->ReadModelManifest(ModelId, LoadedManifest, OutError))
    {
        return false;
    }

    return InitializePrepared(
        ModelId,
        ModelReference,
        Archive,
        MoveTemp(Metadata),
        MoveTemp(LoadedManifest),
        OutError);
}

bool UWorldBakedModelAsset::InitializePrepared(
    const FGuid& InUUID,
    const FString& InReference,
    const TSharedPtr<FGWorldArchiveReader, ESPMode::ThreadSafe>& InReader,
    FGWorldModelMetadata&& Metadata,
    FGWorldModelManifest&& InManifest,
    FString& OutError)
{
    check(IsInGameThread());
    OutError.Reset();

    // A facade is immutable after initialization. Reusing it while queued requests capture its
    // old tables/cache keys would violate request pinning even when no native build has started.
    if (Reader.IsValid())
    {
        OutError = TEXT("A baked facade cannot be reinitialized; create a new facade");
        return false;
    }
    UUID.Invalidate();
    Reference.Reset();
    Reader.Reset();
    Manifest.Reset();
    Nodes.Reset();
    WeakTextureCache.Reset();
    WeakMaterialCache.Reset();
    MeshMaterialDependencies.Reset();
    MaterialTextureDependencies.Reset();
    PendingDependencyReads.Reset();
    AsyncBuildReferences.Reset();
    ActiveFinalizeRequests.Reset();
    SharedRenderMeshCache.Reset();
    PendingSharedRenderMeshBuilds.Reset();

    FGuid ParsedUUID;
    if (!InUUID.IsValid()
        || !InReader.IsValid()
        || !FGWorldArchive::ParseModelReference(InReference, ParsedUUID)
        || ParsedUUID != InUUID)
    {
        OutError = TEXT("Cannot initialize a baked asset from invalid prepared archive tables");
        return false;
    }

    FGWorldModelSummary Summary;
    if (!InReader->GetSummary(InUUID, Summary)
        || Metadata.SourceNodeCount != Summary.SourceNodeCount
        || Metadata.SourceMeshCount != Summary.SourceMeshCount
        || Metadata.SourceMaterialCount != Summary.SourceMaterialCount
        || Metadata.SourceTextureCount != Summary.SourceTextureCount
        || Metadata.NodeTransforms.Num() != Summary.SourceNodeCount
        || Metadata.SceneData.ModelData.Center != Summary.Center
        || Metadata.SceneData.ModelData.Size != Summary.Size
        || InManifest.MeshRanges.Num() != Summary.SourceMeshCount
        || InManifest.MaterialRanges.Num() != Summary.SourceMaterialCount
        || InManifest.TextureRanges.Num() != Summary.SourceTextureCount
        || InManifest.MeshNames.Num() != Summary.SourceMeshCount)
    {
        // ReadModelMetadata/ReadModelManifest already performed the expensive structural/range
        // validation on the worker that produced these tables. Repeat only constant-time identity
        // checks here so publication cannot turn that validation into a new game-thread hitch.
        OutError = TEXT("Prepared baked tables do not match their immutable archive summary");
        return false;
    }

    UUID = InUUID;
    Reference = InReference;
    Reader = InReader;
    Manifest = MakeShared<FGWorldModelManifest, ESPMode::ThreadSafe>(
        MoveTemp(InManifest));

    // Build the glTFRuntime-compatible node view from baked metadata only. No parser or GLB bytes
    // participate in this path.
    Nodes.Reserve(Metadata.NodeTransforms.Num());
    TMap<int32, int32> NodeToArray;
    NodeToArray.Reserve(Metadata.NodeTransforms.Num());
    for (const FGWorldNodeTransform& Source : Metadata.NodeTransforms)
    {
        FglTFRuntimeNode& Target = Nodes.AddDefaulted_GetRef();
        Target.Index = Source.NodeIndex;
        Target.ParentIndex = Source.ParentIndex;
        Target.MeshIndex = Source.MeshIndex;
        Target.SkinIndex = Source.SkinIndex;
        Target.Name = Source.Name;
        Target.Transform = Source.LocalTransform;
        NodeToArray.Add(Target.Index, Nodes.Num() - 1);
    }
    for (FglTFRuntimeNode& Node : Nodes)
    {
        if (const int32* ParentArrayIndex = NodeToArray.Find(Node.ParentIndex))
        {
            Nodes[*ParentArrayIndex].ChildrenIndices.Add(Node.Index);
        }
    }

    OutError.Reset();
    return true;
}

FString UWorldBakedModelAsset::GetMeshName(const int32 MeshIndex) const
{
    if (!Manifest.IsValid())
    {
        return FString();
    }
    const FString* Name = Manifest->MeshNames.Find(MeshIndex);
    return Name ? *Name : FString();
}

void UWorldBakedModelAsset::CollectCachedDependencies(
    const TArray<int32>& MeshIndices, const FglTFRuntimeMaterialsConfig& Config,
    TSet<int32>& OutTextureIds, TSet<int32>& OutMaterialIds,
    FWorldBakedBuildReferenceGuard& Guard, const int32 TextureLimit)
{
    check(IsInGameThread());
    OutTextureIds.Reset();
    OutMaterialIds.Reset();
    const uint32 Signature = WorldBakedModelAssetPrivate::BuildMaterialConfigSignature(Config);
    TSet<int32> RequiredMaterials;
    for (const int32 MeshIndex : MeshIndices)
    {
        if (const auto* Ids = MeshMaterialDependencies.Find(MeshIndex))
            for (const int32 Id : *Ids) RequiredMaterials.Add(Id);
    }
    // Unknown meshes read their dependencies normally. Pinning every live cache entry allowed
    // overlapping loads to keep handing off unrelated textures indefinitely while travelling.
    for (const int32 MaterialId : RequiredMaterials)
    {
        const uint64 Key = (uint64(uint32(MaterialId)) << 32) | Signature;
        const auto* Cached = WeakMaterialCache.Find(Key);
        if (Cached && Cached->IsValid())
        {
            Guard.Add(Cached->Get());
            OutMaterialIds.Add(MaterialId); // The MID already retains its own textures.
            continue;
        }
        if (const auto* Ids = MaterialTextureDependencies.Find(MaterialId))
            for (const int32 TextureId : *Ids)
                if (!OutTextureIds.Contains(TextureId) && FindCachedTexture(TextureId, Guard, TextureLimit))
                    OutTextureIds.Add(TextureId);
    }
}

void UWorldBakedModelAsset::RememberDependencies(const FGWorldBakedAssetBundle& Bundle)
{
    check(IsInGameThread());
    for (const auto& Pair : Bundle.MeshMaterialDependencies)
        if (!MeshMaterialDependencies.Contains(Pair.Key)) MeshMaterialDependencies.Add(Pair.Key, Pair.Value);
    for (const auto& Material : Bundle.Materials)
    {
        if (MaterialTextureDependencies.Contains(Material.MaterialId)) continue;
        TSet<int32> Ids;
        for (const auto& Parameter : Material.Textures)
            if (Parameter.TextureId != INDEX_NONE) Ids.Add(Parameter.TextureId);
        MaterialTextureDependencies.FindOrAdd(Material.MaterialId) = Ids.Array();
    }
    // Lookup prunes used keys; also discard dead, unused keys when the cache is large.
    if (WeakTextureCache.Num() > 2048)
        for (auto It = WeakTextureCache.CreateIterator(); It; ++It)
            if (!It.Value().IsValid()) It.RemoveCurrent();
    if (WeakMaterialCache.Num() > 2048)
        for (auto It = WeakMaterialCache.CreateIterator(); It; ++It)
            if (!It.Value().IsValid()) It.RemoveCurrent();
}

void UWorldBakedModelAsset::PrepareDependenciesAsync(
    const TArray<int32>& MeshIndices, TFunction<void(bool)> Completion)
{
    check(IsInGameThread());
    bool bKnown = true;
    for (const int32 Index : MeshIndices)
    {
        const auto* Materials = MeshMaterialDependencies.Find(Index);
        if (!Materials) { bKnown = false; break; }
        for (const int32 Id : *Materials)
            if (!MaterialTextureDependencies.Contains(Id)) { bKnown = false; break; }
        if (!bKnown) break;
    }
    if (bKnown) { Completion(true); return; }

    const FString DependencyKey = WorldBakedModelAssetPrivate::BuildDependencyReadKey(MeshIndices);
    if (auto* Pending = PendingDependencyReads.Find(DependencyKey))
    {
        (*Pending)->Waiters.Add(MoveTemp(Completion));
        return;
    }
    const TSharedPtr<FWorldBakedDependencyReadState, ESPMode::ThreadSafe> State =
        MakeShared<FWorldBakedDependencyReadState, ESPMode::ThreadSafe>();
    State->Waiters.Add(MoveTemp(Completion));
    PendingDependencyReads.Add(DependencyKey, State);
    TWeakObjectPtr<UWorldBakedModelAsset> WeakThis(this);
    const auto Finish = [WeakThis, DependencyKey, State](const bool bReady)
    {
        check(IsInGameThread());
        if (State->bCompleted) return;
        auto* Owner = WeakThis.Get();
        const auto* Current = Owner ? Owner->PendingDependencyReads.Find(DependencyKey) : nullptr;
        const bool bCurrent = Current && *Current == State;
        if (bCurrent) Owner->PendingDependencyReads.Remove(DependencyKey);
        // Remove before callbacks: reentrant callers may begin a fresh probe after a failure.
        State->Complete(bCurrent && bReady && !FSafeFileIO::IsShuttingDown());
    };
    FV3DStreamingBudget::Enqueue(this,
        [WeakThis, MeshIndices]() -> int64
        {
            const auto* Self = WeakThis.Get();
            if (!Self || !Self->Manifest.IsValid()) return 1024 * 1024;
            // Checksum/decompression buffers plus material records; the codec skips vertex arrays.
            const int64 Ceiling = MAX_int64 / 2;
            int64 Bytes = 1024 * 1024;
            for (const int32 Index : MeshIndices)
                if (const auto* Range = Self->Manifest->MeshRanges.Find(Index))
                    Bytes = FMath::Min(Ceiling, Bytes + int64(FMath::Min<uint64>(Range->UncompressedSize, uint64(Ceiling / 3))) * 3);
            for (const auto& Pair : Self->Manifest->MaterialRanges)
                Bytes = FMath::Min(Ceiling, Bytes + int64(FMath::Min<uint64>(Pair.Value.UncompressedSize, uint64(Ceiling / 3))) * 3);
            return Bytes;
        },
        [WeakThis, MeshIndices, Finish, DependencyKey, State](FV3DStreamingBudget::FPermit Permit)
        {
            auto* Self = WeakThis.Get();
            if (!Self || !Self->Reader.IsValid() || !Self->Manifest.IsValid()) { Finish(false); return; }
            const auto LocalReader = Self->Reader;
            const auto LocalManifest = Self->Manifest;
            const FGuid LocalUUID = Self->UUID;
            const bool bQueued = FSafeFileIO::RunTrackedWorker(
                [WeakThis, MeshIndices, Finish, Permit, LocalReader, LocalManifest, LocalUUID, DependencyKey, State]()
                {
                    FGWorldBakedAssetBundle Dependencies;
                    FString Error;
                    const bool bRead = LocalReader->ReadMeshBundle(LocalUUID, *LocalManifest,
                        MeshIndices, INDEX_NONE, true, Dependencies, Error, nullptr, nullptr, 0, true,
                        []() { return FSafeFileIO::IsShuttingDown(); });
                    // No geometry/pixels may wait in the second admission queue. Only IDs and
                    // small material descriptions cross to GT. The lease ends after this callback.
                    Dependencies.Meshes.Empty();
                    Dependencies.Skins.Empty();
                    FSafeFileIO::DispatchTrackedGameThread(
                        [WeakThis, Finish, Permit, bRead, DependencyKey, State, MeshIndices,
                            Error = MoveTemp(Error), Dependencies = MoveTemp(Dependencies)]() mutable
                        {
                            auto* Owner = WeakThis.Get();
                            const auto* Current = Owner ? Owner->PendingDependencyReads.Find(DependencyKey) : nullptr;
                            const bool bReady = Current && *Current == State && bRead && !FSafeFileIO::IsShuttingDown();
                            if (bReady) Owner->RememberDependencies(Dependencies);
                            else if (Owner && !bRead && !FSafeFileIO::IsShuttingDown())
                                FV3DRuntimeSafety::ReportRecoverableFailure(Owner->Reference,
                                    WorldBakedModelAssetPrivate::MeshFailureDetail(TEXT("DependencyRead"), MeshIndices, Error));
                            Dependencies.Reset();
                            Finish(bReady);
                        }, true);
                }, true);
            if (!bQueued) Finish(false);
        },
        [Finish]() { Finish(false); });
}

uint64 UWorldBakedModelAsset::RetainReadReferences(const FWorldBakedBuildReferenceGuard& Guard)
{
    check(IsInGameThread());
    auto& Entry = PendingReadReferences.AddDefaulted_GetRef();
    Entry.Id = NextReadId++;
    Guard.AppendTo(Entry.References);
    return Entry.Id;
}

uint64 UWorldBakedModelAsset::RetainRequestConfig(const FglTFRuntimeStaticMeshConfig& Config)
{
    check(IsInGameThread());
    auto& Entry = PendingReadReferences.AddDefaulted_GetRef();
    Entry.Id = NextReadId++;
    Entry.StaticConfig = Config;
    return Entry.Id;
}

uint64 UWorldBakedModelAsset::RetainRequestConfig(const FglTFRuntimeSkeletalMeshConfig& Config)
{
    check(IsInGameThread());
    auto& Entry = PendingReadReferences.AddDefaulted_GetRef();
    Entry.Id = NextReadId++;
    Entry.SkeletalConfig = Config;
    return Entry.Id;
}

void UWorldBakedModelAsset::ReleaseReadReferences(const uint64 Id)
{
    check(IsInGameThread());
    for (int32 Index = 0; Index < PendingReadReferences.Num(); ++Index)
        if (PendingReadReferences[Index].Id == Id)
        {
            PendingReadReferences.RemoveAtSwap(Index, 1, EAllowShrinking::No);
            if (PendingReadReferences.IsEmpty()) PendingReadReferences.Empty();
            return;
        }
}

int64 UWorldBakedModelAsset::EstimateLoadBytes(
    const TArray<int32>& MeshIndices, const bool bMaterials, const int32 SkinIndex,
    const int32 TextureLimit, const uint32 MaterialSignature) const
{
    check(IsInGameThread());
    if (!Manifest.IsValid()) return 1024 * 1024;
    // A conservative reservation, not a process-RSS cap. Covers decompression, float->double
    // conversion and plugin build copies. Unknown dependencies retain a conservative fallback.
    constexpr uint64 Ceiling = uint64(MAX_int64 / 2);
    uint64 Total = 1024 * 1024;
    const auto Add = [&Total, Ceiling](const FGWorldArchiveRange& Range, const uint64 Copies)
    {
        const uint64 Charge = FMath::Min<uint64>(Range.UncompressedSize, Ceiling / Copies) * Copies;
        Total = FMath::Min<uint64>(Ceiling, Total + Charge);
    };
    for (const int32 Index : MeshIndices)
        if (const auto* Range = Manifest->MeshRanges.Find(Index)) Add(*Range, 8);
    if (const auto* Range = Manifest->SkinRanges.Find(SkinIndex)) Add(*Range, 4);
    if (bMaterials)
    {
        bool bKnown = true;
        TSet<int32> RequiredMaterials;
        TSet<int32> RequiredTextures;
        for (const int32 MeshIndex : MeshIndices)
        {
            if (const auto* Ids = MeshMaterialDependencies.Find(MeshIndex))
            {
                for (const int32 Id : *Ids) RequiredMaterials.Add(Id);
            }
            else bKnown = false;
        }
        for (const int32 MaterialId : RequiredMaterials)
        {
            const uint64 Key = (uint64(uint32(MaterialId)) << 32) | MaterialSignature;
            const auto* Cached = WeakMaterialCache.Find(Key);
            if (Cached && Cached->IsValid()) continue;
            if (const auto* Ids = MaterialTextureDependencies.Find(MaterialId))
            {
                for (const int32 Id : *Ids) RequiredTextures.Add(Id);
            }
            else bKnown = false;
            if (const auto* Range = Manifest->MaterialRanges.Find(MaterialId)) Add(*Range, 3);
        }
        const uint32 Limit = uint32(TextureLimit);
        if (bKnown)
        {
            for (const int32 TextureId : RequiredTextures)
            {
                const uint64 Key = (uint64(uint32(TextureId)) << 32) | Limit;
                const auto* Cached = WeakTextureCache.Find(Key);
                if (Cached && Cached->IsValid()) continue;
                if (const auto* Range = Manifest->TextureRanges.Find(TextureId)) Add(*Range, 3);
            }
        }
        else
        {
            for (const auto& Pair : Manifest->TextureRanges) Add(Pair.Value, 3);
            for (const auto& Pair : Manifest->MaterialRanges) Add(Pair.Value, 3);
        }
    }
    return int64(Total);
}

UMaterialInterface* UWorldBakedModelAsset::FindCachedMaterial(
    const int32 MaterialId,
    const FglTFRuntimeMaterialsConfig& MaterialsConfig,
    FWorldBakedBuildReferenceGuard& ReferenceGuard)
{
    check(IsInGameThread());
    const uint64 CacheKey =
        WorldBakedModelAssetPrivate::BuildMaterialCacheKey(MaterialId, MaterialsConfig);
    if (const TWeakObjectPtr<UMaterialInterface>* Cached = WeakMaterialCache.Find(CacheKey))
    {
        if (UMaterialInterface* Existing = Cached->Get())
        {
            ReferenceGuard.Add(Existing);
            return Existing;
        }
        WeakMaterialCache.Remove(CacheKey);
    }
    return nullptr;
}

namespace
{
    struct FSharedArchiveTextureKey
    {
        FGuid BuildId;
        uint64 Offset = 0;
        uint64 StoredSize = 0;
        uint32 Crc = 0;
        int32 TextureLimit = 0;

        bool operator==(const FSharedArchiveTextureKey& Other) const
        {
            return Offset == Other.Offset
                && StoredSize == Other.StoredSize
                && Crc == Other.Crc
                && TextureLimit == Other.TextureLimit
                && BuildId == Other.BuildId;
        }
    };

    uint32 GetTypeHash(const FSharedArchiveTextureKey& Key)
    {
        uint32 H = ::GetTypeHash(Key.Offset);
        H = HashCombineFast(H, ::GetTypeHash(Key.StoredSize));
        H = HashCombineFast(H, HashCombineFast(::GetTypeHash(Key.Crc), ::GetTypeHash(Key.TextureLimit)));
        return HashCombineFast(H, GetTypeHash(Key.BuildId));
    }

    TMap<FSharedArchiveTextureKey, TWeakObjectPtr<UTexture>>& SharedArchiveTextureCache()
    {
        check(IsInGameThread());
        static TMap<FSharedArchiveTextureKey, TWeakObjectPtr<UTexture>> Cache;
        return Cache;
    }

    void PruneSharedArchiveTextureCacheIfNeeded()
    {
        auto& Cache = SharedArchiveTextureCache();
        // Bound pruning work when thousands of textures are still live.
        static uint32 Insertions = 0;
        if ((++Insertions % 256u) != 0 || Cache.Num() <= 2048) return;
        for (auto It = Cache.CreateIterator(); It; ++It)
        {
            if (!It.Value().IsValid())
            {
                It.RemoveCurrent();
            }
        }
    }
}

UTexture* UWorldBakedModelAsset::FindCachedTexture(
    const int32 TextureId,
    FWorldBakedBuildReferenceGuard& ReferenceGuard, const int32 TextureLimit)
{
    check(IsInGameThread());
    const uint64 TextureCacheKey =
        (static_cast<uint64>(static_cast<uint32>(TextureId)) << 32) | static_cast<uint32>(TextureLimit);
    if (const TWeakObjectPtr<UTexture>* Cached = WeakTextureCache.Find(TextureCacheKey))
    {
        if (UTexture* Existing = Cached->Get())
        {
            ReferenceGuard.Add(Existing);
            return Existing;
        }
        WeakTextureCache.Remove(TextureCacheKey);
    }

    if (Reader.IsValid() && Manifest.IsValid())
    {
        if (const FGWorldArchiveRange* TextureRange = Manifest->TextureRanges.Find(TextureId))
        {
            const FSharedArchiveTextureKey SharedKey{
                Reader->GetBuildId(), TextureRange->Offset, TextureRange->StoredSize, TextureRange->Crc, TextureLimit
            };
            auto& SharedCache = SharedArchiveTextureCache();
            if (const TWeakObjectPtr<UTexture>* Shared = SharedCache.Find(SharedKey))
            {
                if (UTexture* Existing = Shared->Get(); IsValid(Existing))
                {
                    ReferenceGuard.Add(Existing);
                    WeakTextureCache.Add(TextureCacheKey, Existing);
                    return Existing;
                }
                SharedCache.Remove(SharedKey);
            }
        }
    }
    return nullptr;
}

UTexture* UWorldBakedModelAsset::CreateTexture(
    FGWorldBakedTexture& Baked,
    FWorldBakedBuildReferenceGuard& ReferenceGuard,
    FString& OutError, const int32 TextureLimit)
{
    check(IsInGameThread());
    if (!WorldBakedModelAssetPrivate::ValidateTextureLayout(Baked, OutError))
    {
        return nullptr;
    }
    const uint64 TextureCacheKey =
        (static_cast<uint64>(static_cast<uint32>(Baked.TextureId)) << 32)
        | static_cast<uint32>(TextureLimit);
    if (UTexture* Existing = FindCachedTexture(Baked.TextureId, ReferenceGuard, TextureLimit))
    {
        return Existing;
    }
    FScopedSimulatorLoadCheckpoint Checkpoint(FString::Printf(
        TEXT("BakedTexture.Create Source=%s Id=%d Size=%dx%dx%d Mips=%d Limit=%d"),
        *Reference, Baked.TextureId, Baked.SizeX, Baked.SizeY, Baked.NumLayers, Baked.Mips.Num(), TextureLimit));

    // Pick the hardware-native compressed variant for this platform:
    // Desktop (Windows/Mac/Linux) uses BC1/BC3; Mobile (Android/iOS) swaps to ETC2 natively.
    if (GPixelFormats[Baked.PixelFormat].Supported)
    {
        Baked.AltMips.Empty();
    }
    else if (Baked.AltPixelFormat > PF_Unknown && Baked.AltPixelFormat < PF_MAX
        && GPixelFormats[Baked.AltPixelFormat].Supported
        && !Baked.AltMips.IsEmpty())
    {
        Baked.PixelFormat = Baked.AltPixelFormat;
        Baked.Mips = MoveTemp(Baked.AltMips);
        Baked.AltPixelFormat = PF_Unknown;
        Baked.AltMips.Empty();
    }
    else if (Baked.PixelFormat == PF_DXT1 || Baked.PixelFormat == PF_DXT5)
    {
        if (!V3DTextureCompression::DecompressToBGRA(Baked))
        {
            OutError = FString::Printf(TEXT("Failed to decode compressed texture for this platform: %s"), *Baked.Name);
            return nullptr;
        }
    }

    // Existing .v3d archives can contain larger source mips. Select the first stored mip that
    // satisfies the current user cap instead of rebuilding/resampling pixels at load time. This
    // makes the setting effective immediately and avoids allocating/uploading discarded top mips.
    int32 FirstRuntimeMip = 0;
    const FPixelFormatInfo& RuntimeFmtInfo = GPixelFormats[Baked.PixelFormat];
    while (TextureLimit > 0 && FirstRuntimeMip + 1 < Baked.Mips.Num()
        && (Baked.Mips[FirstRuntimeMip].SizeX > TextureLimit
            || Baked.Mips[FirstRuntimeMip].SizeY > TextureLimit))
    {
        const FGWorldBakedTextureMip& NextMip = Baked.Mips[FirstRuntimeMip + 1];
        if (RuntimeFmtInfo.BlockSizeX > 1
            && ((NextMip.SizeX % RuntimeFmtInfo.BlockSizeX) != 0 || (NextMip.SizeY % RuntimeFmtInfo.BlockSizeY) != 0))
        {
            break;
        }
        ++FirstRuntimeMip;
    }
    const int32 TopMipSizeX = Baked.Mips[FirstRuntimeMip].SizeX;
    const int32 TopMipSizeY = Baked.Mips[FirstRuntimeMip].SizeY;
    if (TopMipSizeX <= 0 || TopMipSizeY <= 0 || Baked.NumLayers <= 0)
    {
        OutError = FString::Printf(TEXT("Runtime texture %d has invalid dimensions (%dx%dx%d)"),
            Baked.TextureId, TopMipSizeX, TopMipSizeY, Baked.NumLayers);
        return nullptr;
    }

    if (Baked.bTextureArray)
    {
        UTexture2DArray* Texture = NewObject<UTexture2DArray>(GetTransientPackage(), NAME_None, RF_Transient);
        if (!IsValid(Texture))
        {
            OutError = TEXT("Could not allocate a runtime texture array");
            return nullptr;
        }
        ReferenceGuard.Add(Texture);
        FTexturePlatformData* Data = new FTexturePlatformData();
        Data->SizeX = TopMipSizeX; Data->SizeY = TopMipSizeY;
        Data->PixelFormat = static_cast<EPixelFormat>(Baked.PixelFormat);
        Data->SetNumSlices(Baked.NumLayers);
        for (int32 MipIndex = FirstRuntimeMip; MipIndex < Baked.Mips.Num(); ++MipIndex)
        {
            FGWorldBakedTextureMip& Source = Baked.Mips[MipIndex];
            if (Source.SizeX <= 0 || Source.SizeY <= 0 || Source.Bytes.IsEmpty())
            {
                OutError = FString::Printf(TEXT("Runtime texture array %d mip %d has empty or invalid payload"),
                    Baked.TextureId, MipIndex);
                delete Data;
                return nullptr;
            }
            FTexture2DMipMap* Mip = new FTexture2DMipMap();
            Mip->SizeX = Source.SizeX; Mip->SizeY = Source.SizeY; Mip->SizeZ = Baked.NumLayers;
            Mip->BulkData.Lock(LOCK_READ_WRITE);
            void* Destination = Mip->BulkData.Realloc(Source.Bytes.Num());
            if (Destination)
            {
                FMemory::Memcpy(Destination, Source.Bytes.GetData(), Source.Bytes.Num());
            }
            Mip->BulkData.Unlock();
            if (!Destination)
            {
                delete Mip;
                delete Data;
                OutError = TEXT("Cannot allocate runtime texture-array mip data");
                return nullptr;
            }
            Source.Bytes.Empty(); // BulkData now owns the only CPU copy of this palette mip.
            Data->Mips.Add(Mip);
        }
        Baked.Mips.Empty();
        Baked.AltMips.Empty();
        Texture->SetPlatformData(Data);
        Texture->SRGB = Baked.bSRGB;
        Texture->AddressX = static_cast<TextureAddress>(Baked.AddressX);
        Texture->AddressY = static_cast<TextureAddress>(Baked.AddressY);
        Texture->AddressZ = TA_Clamp; // Palette layer indices must never interpolate across wrapping layers.
        Texture->bNotOfflineProcessed = true; // Archive bytes use ordinary row/block layout, never platform tiling.
        Texture->Filter = static_cast<TextureFilter>(Baked.Filter);
        Texture->LODGroup = static_cast<TextureGroup>(Baked.LODGroup);
        // Arrays are immutable dependency resources. Retain their CPU BulkData for resource
        // recreation; ordinary 2D textures below retain the existing archive-mip provider.
        Texture->NeverStream = true;
        Texture->UpdateResource();
        if (Texture->GetArraySize() != Baked.NumLayers
            || Texture->GetSizeX() != TopMipSizeX
            || Texture->GetSizeY() != TopMipSizeY
            || (FApp::CanEverRender() && !Texture->GetResource()))
        {
            OutError = FString::Printf(TEXT("Runtime texture array %d did not create its %dx%dx%d resource"),
                Baked.TextureId, TopMipSizeX, TopMipSizeY, Baked.NumLayers);
            return nullptr;
        }
        WeakTextureCache.Add(TextureCacheKey, Texture);
        if (Reader.IsValid() && Manifest.IsValid())
        {
            if (const FGWorldArchiveRange* ArrayRange = Manifest->TextureRanges.Find(Baked.TextureId))
            {
                PruneSharedArchiveTextureCacheIfNeeded();
                SharedArchiveTextureCache().Add(
                    FSharedArchiveTextureKey{ Reader->GetBuildId(), ArrayRange->Offset, ArrayRange->StoredSize, ArrayRange->Crc, TextureLimit },
                    Texture);
            }
        }
        return Texture;
    }

    const FGWorldArchiveRange* TextureRange = Manifest.IsValid()
        ? Manifest->TextureRanges.Find(Baked.TextureId) : nullptr;
    if (!Reader.IsValid() || !TextureRange)
    {
        OutError = TEXT("Runtime texture has no immutable backing range");
        return nullptr;
    }
    UTexture2D* Texture = NewObject<UTexture2D>(GetTransientPackage(), NAME_None, RF_Transient);
    if (!IsValid(Texture))
    {
        OutError = TEXT("Could not allocate a runtime texture");
        return nullptr;
    }
    // Register immediately: UpdateResource and later material creation may enter engine code that
    // can collect an otherwise unreflected runtime texture.
    ReferenceGuard.Add(Texture);

    UWorldBakedTextureMipProvider* Provider =
        NewObject<UWorldBakedTextureMipProvider>(Texture, NAME_None, RF_Transient);
    if (!IsValid(Provider))
    {
        OutError = TEXT("Could not allocate the archive mip provider");
        return nullptr;
    }
    ReferenceGuard.Add(Provider);

    if (!Provider->InitializeArchiveSource(Reader, *TextureRange, Baked, FirstRuntimeMip, TextureLimit))
    {
        OutError = TEXT("Could not initialize the archive mip provider");
        return nullptr;
    }

    // PlatformData describes the normal UTexture2D resource but holds no duplicate CPU pixels.
    // The engine requests initial/recreated pixels through its all-mip provider interface.
    FTexturePlatformData* PlatformData = new FTexturePlatformData();
    PlatformData->SizeX = TopMipSizeX;
    PlatformData->SizeY = TopMipSizeY;
    PlatformData->PixelFormat = static_cast<EPixelFormat>(Baked.PixelFormat);
    PlatformData->Mips.Reserve(Baked.Mips.Num() - FirstRuntimeMip);
    for (int32 MipIndex = FirstRuntimeMip; MipIndex < Baked.Mips.Num(); ++MipIndex)
    {
        const FGWorldBakedTextureMip& Source = Baked.Mips[MipIndex];
        FTexture2DMipMap* Mip = new FTexture2DMipMap();
        Mip->SizeX = Source.SizeX;
        Mip->SizeY = Source.SizeY;
        Mip->SizeZ = 0; // Native 2D layout; archive validation uses normalized depth=1.
        PlatformData->Mips.Add(Mip);
    }
    Texture->SetPlatformData(PlatformData);
    Texture->AddAssetUserData(Provider); // Reflected ownership lasts exactly as long as the texture.
    Texture->SRGB = Baked.bSRGB;
    Texture->AddressX = static_cast<TextureAddress>(Baked.AddressX);
    Texture->AddressY = static_cast<TextureAddress>(Baked.AddressY);
    Texture->bNotOfflineProcessed = true;
    Texture->Filter = static_cast<TextureFilter>(Baked.Filter);
    Texture->LODGroup = static_cast<TextureGroup>(Baked.LODGroup);

    // Enable native UE5 texture mipmap streaming for multi-mip V3D textures (> 64px):
    // low-res tail mips stay resident immediately while high-res mips stream on demand from the .v3d archive.
    Texture->NeverStream = !Provider->SupportsMipStreaming();
    Texture->UpdateResource();
    WeakTextureCache.Add(TextureCacheKey, Texture);
    PruneSharedArchiveTextureCacheIfNeeded();
    SharedArchiveTextureCache().Add(
        FSharedArchiveTextureKey{ Reader->GetBuildId(), TextureRange->Offset, TextureRange->StoredSize, TextureRange->Crc, TextureLimit },
        Texture);

    return Texture;
}

UMaterialInterface* UWorldBakedModelAsset::CreateMaterial(
    const FGWorldBakedMaterial& Baked,
    const TMap<int32, UTexture*>& Textures,
    const FglTFRuntimeMaterialsConfig& Config,
    FWorldBakedBuildReferenceGuard& ReferenceGuard,
    FString& OutError)
{
    check(IsInGameThread());
    if (UMaterialInterface* Cached =
            FindCachedMaterial(Baked.MaterialId, Config, ReferenceGuard))
    {
        return Cached;
    }
    FScopedSimulatorLoadCheckpoint Checkpoint(FString::Printf(
        TEXT("BakedMaterial.Create Source=%s Id=%d Name=%s Parent=%s"),
        *Reference, Baked.MaterialId, *Baked.Name, *Baked.BaseMaterialPath));

    UMaterialInterface* Base =
        WorldBakedModelAssetPrivate::SelectBaseMaterial(Baked, Config, this);
    if (!IsValid(Base))
    {
        const auto Selection = WorldBakedModelAssetPrivate::GetMaterialSelection(Baked, Config);
        OutError = V3DTerrain::IsPaletteMaterial(Baked)
            ? TEXT("TerrainMaterial is unavailable or Two Sided is enabled. Assign a single-sided terrain parent.")
            : FString::Printf(TEXT("Material '%s': %s and Opaque (Masked) fallback unavailable. Verify the authored MI_Opaque/MI_Opaque_TwoSided assets and cooked glTFRuntime Masked materials."),
                *Baked.Name, FV3DMaterialAssetReferences::SlotName(Selection.Slot));
        return nullptr;
    }
    ReferenceGuard.Add(Base);
    if (V3DTerrain::IsPaletteMaterial(Baked))
    {
        // Every built-world scene is drawn by an ISM/HISM component. A parent can expose all
        // four array parameters yet still render the engine's fallback material if its instanced
        // vertex-factory permutation was never compiled. Check the prepared usage flag without
        // mutating/compiling materials during world loading: CheckMaterialUsage can synchronously
        // compile shaders on the game thread and freeze PIE's entire editor. Usage is authored
        // on the supplied terrain parent; loading never rewrites or saves that asset.
        UMaterial* RootMaterial = Base->GetMaterial();
        if (FApp::CanEverRender() && (!IsValid(RootMaterial)
            || !RootMaterial->GetUsageByFlag(MATUSAGE_InstancedStaticMeshes)))
        {
            OutError = FString::Printf(
                TEXT("Terrain parent %s has no instanced-static-mesh shader. Assign an existing terrain material authored for instanced static meshes."),
                *GetPathNameSafe(Base));
            return nullptr;
        }
        if (!V3DTerrain::IsCompatibleMaterial(Base))
        {
            OutError = FString::Printf(TEXT("Terrain parent %s needs the four Texture2DArray parameters (V3D_BaseColorArray/Normal/ORM/Emissive); see Docs/V3D_UNREAL_GUIDE.ko.md"),
                *GetPathNameSafe(Base));
            return nullptr;
        }
    }

    const auto Selection = WorldBakedModelAssetPrivate::GetMaterialSelection(Baked, Config);
    UMaterialInstanceDynamic* Material = UMaterialInstanceDynamic::Create(Base, this);
    if (!IsValid(Material))
    {
        OutError = FString::Printf(
            TEXT("Could not create material instance: %s"), *Baked.Name);
        return nullptr;
    }
    ReferenceGuard.Add(Material);

    const FName FadeDistanceName(TEXT("FadeDistance"));
    // Static and dynamic models share the same sided parents. Camera fade is a per-MID scalar:
    // dynamic use (including Toon) enables 50 cm; static use disables it with the shader's -1 sentinel.
    Material->SetScalarParameterValue(FadeDistanceName, v3d_runtime::material_fade_distance(Selection.bDynamic));

    // Decal materials ending in .decal.static receive StaticOnly = 1.0 so the decal shader
    // masks projection strictly to static actors (CustomStencil == 1) and ignores dynamic actors.
    {
        const FString DecalNormName = FV3DMaterialAssetReferences::NormalizeMaterialName(Baked.Name);
        if (DecalNormName.EndsWith(TEXT(".decal")) || DecalNormName.EndsWith(TEXT(".decal.static")))
        {
            const bool bStaticOnlyDecal = DecalNormName.EndsWith(TEXT(".decal.static"));
            Material->SetScalarParameterValue(TEXT("StaticOnly"), bStaticOnlyDecal ? 1.0f : 0.0f);
        }
    }

    // Check if this material resolved to an explicit reserved material override (e.g. glass, tinted_glass).
    // Reserved materials keep their authored Unreal shader parameters instead of being overwritten by
    // placeholder glTF Principled BSDF defaults (opaque roughness/baseColor/alpha mask).
    bool bIsReservedOverride = false;
    {
        const FString NormName = FV3DMaterialAssetReferences::NormalizeMaterialName(Baked.Name);
        auto MatchesReservedPtr = [&](const FString& Key) -> bool
        {
            if (UMaterialInterface* const* Found = Config.MaterialsOverrideByNameMap.Find(TEXT("V3D.Reserved.") + Key))
            {
                return *Found == Base && IsValid(*Found);
            }
            return false;
        };
        const FString Underscored = NormName.Replace(TEXT(" "), TEXT("_")).Replace(TEXT("-"), TEXT("_"));
        bIsReservedOverride = MatchesReservedPtr(NormName) || (Underscored != NormName && MatchesReservedPtr(Underscored));
        if (!bIsReservedOverride)
        {
            int32 DotIndex = INDEX_NONE;
            if (NormName.FindLastChar(TEXT('.'), DotIndex) && DotIndex + 1 < NormName.Len())
            {
                const FString Suffix = NormName.Mid(DotIndex + 1);
                const FString SuffixUnderscored = Suffix.Replace(TEXT(" "), TEXT("_")).Replace(TEXT("-"), TEXT("_"));
                bIsReservedOverride = MatchesReservedPtr(Suffix)
                    || (SuffixUnderscored != Suffix && MatchesReservedPtr(SuffixUnderscored));
            }
        }
    }

    if (!bIsReservedOverride)
    {
        static const FName SpecularFactorName(TEXT("specularFactor"));
        const bool bApplyConfigSpecular = Config.SpecularFactor > KINDA_SMALL_NUMBER && Selection.Family != 2;
        bool bAppliedPositiveSpecular = false;
        Material->SetScalarParameterValue(TEXT("V3D_UseAlphaMask"), Baked.MaterialType == 0 || Baked.MaterialType == 2 ? 0.f : 1.f);
        for (const FGWorldBakedScalarParameter& Parameter : Baked.Scalars)
        {
            const FName ParameterName(*Parameter.Name);
            // Archived parent defaults must not replace the current per-instance fade policy.
            // Explicit request overrides below still take precedence. Compare with FName so
            // mixed-case parameter names follow Unreal's lookup semantics.
            if (ParameterName == FadeDistanceName || Parameter.Name.StartsWith(TEXT("V3D.Internal.")))
            {
                continue;
            }
            if (ParameterName == SpecularFactorName)
            {
                if (Parameter.Value > KINDA_SMALL_NUMBER)
                {
                    bAppliedPositiveSpecular = true;
                    Material->SetScalarParameterValue(ParameterName, Parameter.Value);
                }
                else if (bApplyConfigSpecular)
                {
                    bAppliedPositiveSpecular = true;
                    Material->SetScalarParameterValue(ParameterName, Config.SpecularFactor);
                }
                else
                {
                    Material->SetScalarParameterValue(ParameterName, Parameter.Value);
                }
                continue;
            }
            Material->SetScalarParameterValue(ParameterName, Parameter.Value);
        }
        if (!bAppliedPositiveSpecular && bApplyConfigSpecular)
        {
            Material->SetScalarParameterValue(SpecularFactorName, Config.SpecularFactor);
        }
    }
    for (const TPair<FString, float>& Override : Config.ScalarParamsOverrides)
    {
        Material->SetScalarParameterValue(FName(*Override.Key), Override.Value);
    }
    if (!bIsReservedOverride)
    {
        if (Selection.Family == 2)
        {
            // Keep Toon surfaces matte dielectric so indirect lighting never creates a metallic look,
            // while DefaultLit continues to cast/receive shadows and respond to Directional Light brightness.
            Material->SetScalarParameterValue(TEXT("metallicFactor"), 0.0f);
            Material->SetScalarParameterValue(TEXT("specularFactor"), 0.0f);
            Material->SetScalarParameterValue(TEXT("roughnessFactor"), 1.0f);
        }
        for (const FGWorldBakedVectorParameter& Parameter : Baked.Vectors)
        {
            Material->SetVectorParameterValue(FName(*Parameter.Name), Parameter.Value);
        }
        for (const FGWorldBakedTextureParameter& Parameter : Baked.Textures)
        {
            UTexture* Texture = nullptr;
            if (Parameter.TextureId != INDEX_NONE)
            {
                UTexture* const* Found = Textures.Find(Parameter.TextureId);
                Texture = Found ? *Found : nullptr;
            }

            if (!IsValid(Texture))
            {
                OutError = FString::Printf(
                    TEXT("Material %s has an unavailable texture parameter %s"),
                    *Baked.Name, *Parameter.Name);
                return nullptr;
            }
            // Asset-path parameters do not pass through the baked-texture map, so retain them here
            // before material mutation can enter engine code and expose a collection point.
            ReferenceGuard.Add(Texture);
            Material->SetTextureParameterValue(FName(*Parameter.Name), Texture);
            if (V3DTerrain::IsPaletteMaterial(Baked))
            {
                UTexture* Bound = nullptr;
                UTexture2DArray* Array = Cast<UTexture2DArray>(Texture);
                if (!Array || Array->GetArraySize() != 4
                    || !Material->GetTextureParameterValue(FMaterialParameterInfo(FName(*Parameter.Name)), Bound)
                    || Bound != Texture)
                {
                    OutError = FString::Printf(TEXT("Terrain array binding failed: Material=%s Parameter=%s Texture=%s Layers=%d"),
                        *Baked.Name, *Parameter.Name, *GetPathNameSafe(Texture), Array ? Array->GetArraySize() : 0);
                    return nullptr;
                }
            }
        }
    }

    const uint64 MaterialCacheKey =
        WorldBakedModelAssetPrivate::BuildMaterialCacheKey(Baked.MaterialId, Config);
    WeakMaterialCache.Add(MaterialCacheKey, Material);
    if (V3DTerrain::IsPaletteMaterial(Baked))
    {
        UE_LOG(LogTemp, Display, TEXT("[V3DTerrain] Runtime palette bound. Material=%s Parent=%s Arrays=%d Rendering=%s"),
            *Baked.Name, *GetPathNameSafe(Base), Baked.Textures.Num(), FApp::CanEverRender() ? TEXT("ready") : TEXT("disabled"));
    }
    return Material;
}

bool UWorldBakedModelAsset::AttachRuntimeMaterials(
    FGWorldBakedAssetBundle& Bundle,
    const FglTFRuntimeMaterialsConfig& MaterialsConfig,
    const TArray<TArray<int32>>& MaterialIds,
    FWorldBakedBuildReferenceGuard& ReferenceGuard,
    TArray<FglTFRuntimeMeshLOD>& InOutLODs,
    FString& OutError)
{
    check(IsInGameThread());
    OutError.Reset();
    ReferenceGuard.Add(this);
    RememberDependencies(Bundle);

    if (MaterialIds.Num() != InOutLODs.Num())
    {
        OutError = TEXT("Prepared RuntimeLOD material layout is inconsistent");
        return false;
    }
    if (MaterialsConfig.bSkipLoad)
    {
        return true;
    }

    TMap<int32, UTexture*> Textures;
    TMap<int32, UMaterialInterface*> Materials;
    ReferenceGuard.Reserve(Bundle.Textures.Num() + Bundle.Materials.Num() * 2 + 16);

    // Material.dat can be omitted entirely by the worker when a matching immutable MID is in the
    // request-pinned weak cache. Recover those dependencies before creating any missing entries.
    for (const TArray<int32>& LODMaterialIds : MaterialIds)
    {
        for (const int32 MaterialId : LODMaterialIds)
        {
            if (MaterialId == INDEX_NONE || Materials.Contains(MaterialId)) continue;
            if (UMaterialInterface* Cached =
                    FindCachedMaterial(MaterialId, MaterialsConfig, ReferenceGuard))
            {
                Materials.Add(MaterialId, Cached);
            }
        }
    }
    V3DMaterialTextureArray::PackBundle(Bundle);
    Textures.Reserve(Bundle.Textures.Num());
    for (FGWorldBakedTexture& Baked : Bundle.Textures)
    {
        UTexture* Texture = CreateTexture(Baked, ReferenceGuard, OutError, Bundle.MaxTextureResolution);
        Baked.Mips.Empty(); // Also release decoded bytes when another request populated the cache.
        if (!Texture) return false;
        Textures.Add(Baked.TextureId, Texture);
    }

    for (const FGWorldBakedMaterial& BakedMaterial : Bundle.Materials)
    {
        for (const FGWorldBakedTextureParameter& Parameter : BakedMaterial.Textures)
        {
            if (Parameter.TextureId == INDEX_NONE || Textures.Contains(Parameter.TextureId)) continue;
            UTexture* CachedTexture = FindCachedTexture(Parameter.TextureId, ReferenceGuard, Bundle.MaxTextureResolution);
            if (!IsValid(CachedTexture))
            {
                OutError = FString::Printf(
                    TEXT("Texture %d was omitted from archive I/O but is no longer resident"),
                    Parameter.TextureId);
                return false;
            }
            Textures.Add(Parameter.TextureId, CachedTexture);
        }
    }

    Materials.Reserve(Bundle.Materials.Num());
    for (const FGWorldBakedMaterial& Baked : Bundle.Materials)
    {
        UMaterialInterface* Material =
            CreateMaterial(Baked, Textures, MaterialsConfig, ReferenceGuard, OutError);
        if (!Material) return false;
        Materials.Add(Baked.MaterialId, Material);
    }

    for (int32 MeshArrayIndex = 0; MeshArrayIndex < InOutLODs.Num(); ++MeshArrayIndex)
    {
        FglTFRuntimeMeshLOD& LOD = InOutLODs[MeshArrayIndex];
        if (!MaterialIds.IsValidIndex(MeshArrayIndex)
            || MaterialIds[MeshArrayIndex].Num() != LOD.Primitives.Num())
        {
            OutError = TEXT("Prepared RuntimeLOD primitive/material layout is inconsistent");
            return false;
        }
        for (int32 PrimitiveIndex = 0; PrimitiveIndex < LOD.Primitives.Num(); ++PrimitiveIndex)
        {
            const int32 MaterialId = MaterialIds[MeshArrayIndex][PrimitiveIndex];
            if (MaterialId == INDEX_NONE) continue;
            UMaterialInterface* const* Found = Materials.Find(MaterialId);
            if (!Found || !IsValid(*Found))
            {
                OutError = TEXT("A mesh references a missing baked material");
                return false;
            }
            LOD.Primitives[PrimitiveIndex].Material = *Found;
        }
    }
    return true;
}

bool UWorldBakedModelAsset::BuildRuntimeLODs(
    FGWorldBakedAssetBundle& Bundle,
    const FglTFRuntimeMaterialsConfig& MaterialsConfig,
    const int32 SkinIndex,
    FWorldBakedBuildReferenceGuard& ReferenceGuard,
    TArray<FglTFRuntimeMeshLOD>& OutLODs,
    FString& OutError)
{
    TArray<TArray<int32>> MaterialIds;
    if (!WorldBakedModelAssetPrivate::BuildRuntimeLODsDetached(
            Bundle, SkinIndex, !MaterialsConfig.bSkipLoad, OutLODs, MaterialIds, OutError))
    {
        return false;
    }
    return AttachRuntimeMaterials(
        Bundle, MaterialsConfig, MaterialIds, ReferenceGuard, OutLODs, OutError);
}

UglTFRuntimeAsset* UWorldBakedModelAsset::CreateMeshBuilder(FString& OutError)
{
    check(IsInGameThread());
    UglTFRuntimeAsset* Builder =
        NewObject<UglTFRuntimeAsset>(this, NAME_None, RF_Transient);
    if (!IsValid(Builder))
    {
        OutError = TEXT("Could not allocate the decoded-data mesh finalizer");
        return nullptr;
    }

    // Parser attachment is deferred into the request's native operation. Each request owns a distinct
    // builder/parser, so baked RuntimeLOD finalizers can use the bounded-parallel gate safely.
    return Builder;
}

void UWorldBakedModelAsset::RetainAsyncBuildReferences(
    UglTFRuntimeAsset* Builder,
    const FWorldBakedBuildReferenceGuard& ReferenceGuard)
{
    check(IsInGameThread());
    if (!IsValid(Builder)) return;
    FGWorldBakedAsyncBuildReferences& Entry = AsyncBuildReferences.AddDefaulted_GetRef();
    Entry.Builder = Builder;
    ReferenceGuard.AppendTo(Entry.References);
}

void UWorldBakedModelAsset::ReleaseAsyncBuildReferences(UglTFRuntimeAsset* Builder)
{
    check(IsInGameThread());
    for (int32 Index = AsyncBuildReferences.Num() - 1; Index >= 0; --Index)
    {
        if (AsyncBuildReferences[Index].Builder.Get() == Builder)
        {
            AsyncBuildReferences.RemoveAtSwap(Index, 1, EAllowShrinking::No);
            if (AsyncBuildReferences.IsEmpty()) AsyncBuildReferences.Empty();
            return;
        }
    }
}

void UWorldBakedMeshFinalizeRequest::InitializeStatic(
    UWorldBakedModelAsset* InOwner,
    UglTFRuntimeAsset* InBuilder,
    FString InSourceReference,
    FGWorldBakedStaticMeshNativeCallback InCallback,
    const TArray<int32>& InMeshIndices)
{
    check(IsInGameThread());
    Owner = InOwner;
    Builder = InBuilder;
    SourceReference = MoveTemp(InSourceReference);
    StaticCallback = MoveTemp(InCallback);
    DiagnosticMeshIndices = InMeshIndices;
    SkeletalCallback = FGWorldBakedSkeletalMeshNativeCallback();
}

void UWorldBakedMeshFinalizeRequest::InitializeSkeletal(
    UWorldBakedModelAsset* InOwner,
    UglTFRuntimeAsset* InBuilder,
    FString InSourceReference,
    FGWorldBakedSkeletalMeshNativeCallback InCallback)
{
    check(IsInGameThread());
    Owner = InOwner;
    Builder = InBuilder;
    SourceReference = MoveTemp(InSourceReference);
    SkeletalCallback = MoveTemp(InCallback);
    StaticCallback = FGWorldBakedStaticMeshNativeCallback();
}

void UWorldBakedMeshFinalizeRequest::Cleanup()
{
    check(IsInGameThread());
    FV3DRuntimeSafety::RequestAssetRelease(Builder.Get());
    if (UWorldBakedModelAsset* StrongOwner = Owner.Get())
    {
        StrongOwner->ReleaseAsyncBuildReferences(Builder.Get());
        StrongOwner->RemoveFinalizeRequest(this);
    }
    Builder = nullptr;
    Owner = nullptr;
}

void UWorldBakedMeshFinalizeRequest::FailStarted(const FString& Reason)
{
    check(IsInGameThread());
    const uint64 LocalTicket = Ticket;
    FGWorldBakedStaticMeshNativeCallback LocalStatic = MoveTemp(StaticCallback);
    FGWorldBakedSkeletalMeshNativeCallback LocalSkeletal = MoveTemp(SkeletalCallback);
    Ticket = 0;
    FV3DRuntimeSafety::ReportRecoverableFailure(SourceReference,
        WorldBakedModelAssetPrivate::MeshFailureDetail(TEXT("NativeStart"), DiagnosticMeshIndices, Reason));
    Cleanup();
    if (LocalStatic) LocalStatic(nullptr);
    if (LocalSkeletal) LocalSkeletal(nullptr);
    FV3DRuntimeSafety::CompleteOperation(LocalTicket);
}

void UWorldBakedMeshFinalizeRequest::RejectBeforeStart(const FString& Reason)
{
    check(IsInGameThread());
    FGWorldBakedStaticMeshNativeCallback LocalStatic = MoveTemp(StaticCallback);
    FGWorldBakedSkeletalMeshNativeCallback LocalSkeletal = MoveTemp(SkeletalCallback);
    // Queue cancellation/shutdown is not evidence that the immutable model is corrupt.
    FSimulatorFileServices::WriteLogAsync(TEXT("V3DStreaming"), SourceReference + TEXT(" ")
        + WorldBakedModelAssetPrivate::MeshFailureDetail(TEXT("NativeQueueCancelled"), DiagnosticMeshIndices, Reason));
    Cleanup();
    if (LocalStatic) LocalStatic(nullptr);
    if (LocalSkeletal) LocalSkeletal(nullptr);
}

namespace
{
    TSharedPtr<V3DTerrain::FTerrainWeightMesh> ExtractTerrainWeightMeshFromLODs(const TArray<FglTFRuntimeMeshLOD>& LODs)
    {
        if (LODs.IsEmpty()) return nullptr;
        TSharedPtr<V3DTerrain::FTerrainWeightMesh> WeightMesh;
        for (const FglTFRuntimePrimitive& Prim : LODs[0].Primitives)
        {
            if (Prim.MaterialName != TEXT("V3D.TerrainPalette")) continue;
            if (Prim.Positions.IsEmpty() || Prim.Colors.Num() != Prim.Positions.Num() || Prim.Indices.Num() < 3) continue;
            if (!WeightMesh.IsValid())
            {
                WeightMesh = MakeShared<V3DTerrain::FTerrainWeightMesh>();
            }
            const uint32 BaseVertex = static_cast<uint32>(WeightMesh->Positions.Num());
            WeightMesh->Positions.Reserve(WeightMesh->Positions.Num() + Prim.Positions.Num());
            WeightMesh->LinearWeights.Reserve(WeightMesh->LinearWeights.Num() + Prim.Colors.Num());
            WeightMesh->Indices.Reserve(WeightMesh->Indices.Num() + Prim.Indices.Num());
            for (const FVector& Pos : Prim.Positions)
            {
                WeightMesh->Positions.Add(FVector3f(Pos));
            }
            for (const FVector4& Col : Prim.Colors)
            {
                // Primitive.Colors was pre-compensated through FLinearColor(LinearBytes), so ToFColor(true)
                // recovers the exact linear RGBA terrain layer weights authored in the baked model.
                WeightMesh->LinearWeights.Add(FLinearColor(static_cast<float>(Col.X), static_cast<float>(Col.Y),
                    static_cast<float>(Col.Z), static_cast<float>(Col.W)).ToFColor(true));
            }
            for (const uint32 Idx : Prim.Indices)
            {
                WeightMesh->Indices.Add(BaseVertex + Idx);
            }
        }
        if (WeightMesh.IsValid())
        {
            WeightMesh->BuildGrid();
        }
        return WeightMesh;
    }
}

void UWorldBakedMeshFinalizeRequest::BeginStatic(
    const uint64 InTicket,
    TArray<FglTFRuntimeMeshLOD>&& LODs,
    const FglTFRuntimeStaticMeshConfig& Config)
{
    check(IsInGameThread());
    FScopedSimulatorLoadCheckpoint Checkpoint(FString::Printf(
        TEXT("StaticMeshNativeAsyncLaunch Source=%s LODs=%d"), *SourceReference, LODs.Num()));
    Ticket = InTicket;
    if (!IsValid(Owner.Get()) || !IsValid(Builder.Get()))
    {
        FailStarted(TEXT("The baked model facade or mesh builder expired before static finalization"));
        return;
    }
    if (!WorldBakedModelAssetPrivate::InitializeEmptyMeshBuilder(Builder.Get()))
    {
        FailStarted(TEXT("Could not initialize the decoded-data static mesh finalizer"));
        return;
    }
    PendingTerrainWeights = ExtractTerrainWeightMeshFromLODs(LODs);
    // Keep UStaticMesh's RT support default. glTFRuntime must initialize the RT
    // representation before InitResources; changing the flag after completion is too late.
    FglTFRuntimeStaticMeshAsync NativeCallback;
    NativeCallback.BindDynamic(this, &UWorldBakedMeshFinalizeRequest::HandleStaticMeshFinalized);
    Builder->GetParser()->LoadStaticMeshFromRuntimeLODsAsync(MoveTemp(LODs), NativeCallback, Config);
}

void UWorldBakedMeshFinalizeRequest::BeginSkeletal(
    const uint64 InTicket,
    TArray<FglTFRuntimeMeshLOD>&& LODs,
    const FglTFRuntimeSkeletalMeshConfig& Config)
{
    check(IsInGameThread());
    FScopedSimulatorLoadCheckpoint Checkpoint(FString::Printf(
        TEXT("SkeletalMeshNativeAsyncLaunch Source=%s LODs=%d"), *SourceReference, LODs.Num()));
    Ticket = InTicket;
    if (!IsValid(Owner.Get()) || !IsValid(Builder.Get()))
    {
        FailStarted(TEXT("The baked model facade or mesh builder expired before skeletal finalization"));
        return;
    }
    if (!WorldBakedModelAssetPrivate::InitializeEmptyMeshBuilder(Builder.Get()))
    {
        FailStarted(TEXT("Could not initialize the decoded-data skeletal mesh finalizer"));
        return;
    }
    WorldBakedModelAssetPrivate::PreMergeRuntimeSkeletonBones(Config.Skeleton, LODs, Config);
    FglTFRuntimeSkeletalMeshAsync NativeCallback;
    NativeCallback.BindDynamic(this, &UWorldBakedMeshFinalizeRequest::HandleSkeletalMeshFinalized);
    Builder->GetParser()->LoadSkeletalMeshFromRuntimeLODsAsync(MoveTemp(LODs), INDEX_NONE, NativeCallback, Config);
}

void UWorldBakedMeshFinalizeRequest::HandleStaticMeshFinalized(UStaticMesh* StaticMesh)
{
    check(IsInGameThread());
    const uint64 LocalTicket = Ticket;
    const FString LocalReference = SourceReference;
    FGWorldBakedStaticMeshNativeCallback Callback = MoveTemp(StaticCallback);
    TSharedPtr<V3DTerrain::FTerrainWeightMesh> LocalTerrainWeights = MoveTemp(PendingTerrainWeights);
    Ticket = 0;
    if (IsValid(StaticMesh) && LocalTerrainWeights.IsValid())
    {
        V3DTerrain::RegisterTerrainWeightMesh(StaticMesh, MoveTemp(LocalTerrainWeights));
    }
    if (!IsValid(StaticMesh))
    {
        // Capture parser diagnostics before Cleanup releases the builder and clears its cache.
        TArray<FString> Details;
        if (IsValid(Builder.Get()) && Builder->GetParser().IsValid())
        {
            const auto& Errors = Builder->GetParser()->GetErrors();
            for (int32 Index = FMath::Max(0, Errors.Num() - 4); Index < Errors.Num(); ++Index)
                Details.Add(Errors[Index].Left(384));
        }
        FV3DRuntimeSafety::ReportRecoverableFailure(LocalReference,
            WorldBakedModelAssetPrivate::MeshFailureDetail(TEXT("NativeFinalize"), DiagnosticMeshIndices,
                Details.IsEmpty() ? TEXT("Native static mesh finalizer returned null without a parser error")
                    : FString::Join(Details, TEXT("; "))));
    }
    Cleanup();
    if (Callback) Callback(StaticMesh);
    FV3DRuntimeSafety::CompleteOperationAfterCallback(LocalTicket);
}

void UWorldBakedMeshFinalizeRequest::HandleSkeletalMeshFinalized(USkeletalMesh* SkeletalMesh)
{
    check(IsInGameThread());
    const uint64 LocalTicket = Ticket;
    const FString LocalReference = SourceReference;
    FGWorldBakedSkeletalMeshNativeCallback Callback = MoveTemp(SkeletalCallback);
    Ticket = 0;
    Cleanup();
    if (!IsValid(SkeletalMesh))
    {
        FV3DRuntimeSafety::ReportRecoverableFailure(
            LocalReference, TEXT("Streamed decoded-data skeletal mesh build failed"));
    }
    if (Callback) Callback(SkeletalMesh);
    FV3DRuntimeSafety::CompleteOperationAfterCallback(LocalTicket);
}

void UWorldBakedModelAsset::RemoveFinalizeRequest(UWorldBakedMeshFinalizeRequest* Request)
{
    check(IsInGameThread());
    ActiveFinalizeRequests.RemoveSingleSwap(Request, EAllowShrinking::No);
    if (ActiveFinalizeRequests.IsEmpty()) ActiveFinalizeRequests.Empty();
}

void UWorldBakedModelAsset::QueueStaticRuntimeLODFinalizer(
    TArray<FglTFRuntimeMeshLOD>&& LODs,
    const FglTFRuntimeStaticMeshConfig& Config,
    FGWorldBakedStaticMeshNativeCallback Callback,
    const FString& SourceReference,
    const FWorldBakedBuildReferenceGuard& ReferenceGuard,
    const TArray<int32>& MeshIndices)
{
    check(IsInGameThread());
    FString Error;
    UglTFRuntimeAsset* Builder = CreateMeshBuilder(Error);
    if (!IsValid(Builder))
    {
        FV3DRuntimeSafety::ReportRecoverableFailure(SourceReference, Error);
        if (Callback) Callback(nullptr);
        return;
    }
    RetainAsyncBuildReferences(Builder, ReferenceGuard);

    UWorldBakedMeshFinalizeRequest* Request = NewObject<UWorldBakedMeshFinalizeRequest>(this);
    if (!IsValid(Request))
    {
        ReleaseAsyncBuildReferences(Builder);
        FV3DRuntimeSafety::ReportRecoverableFailure(SourceReference, TEXT("Could not allocate static finalizer request"));
        if (Callback) Callback(nullptr);
        return;
    }
    Request->InitializeStatic(this, Builder, SourceReference, MoveTemp(Callback), MeshIndices);
    ActiveFinalizeRequests.Add(Request);

    TWeakObjectPtr<UWorldBakedMeshFinalizeRequest> WeakRequest(Request);
    FV3DRuntimeSafety::EnqueueOperation(
        this,
        Builder,
        TEXT("Finalize streamed baked static mesh asynchronously"),
        [WeakRequest, LODs = MoveTemp(LODs), Config,
            WeakOuter = TWeakObjectPtr<UObject>(Config.Outer), bHadOuter = Config.Outer != nullptr]
            (const uint64 Ticket) mutable
        {
            if (UWorldBakedMeshFinalizeRequest* StrongRequest = WeakRequest.Get())
            {
                if (bHadOuter && (!WeakOuter.IsValid() || !WorldBakedModelAssetPrivate::IsRequestOuterUsable(WeakOuter.Get())))
                {
                    StrongRequest->RejectBeforeStart(TEXT("Mesh outer was cancelled or expired while queued"));
                    FV3DRuntimeSafety::CompleteOperation(Ticket);
                    return;
                }
                StrongRequest->BeginStatic(Ticket, MoveTemp(LODs), Config);
                return;
            }
            FV3DRuntimeSafety::CompleteOperation(Ticket);
        },
        [WeakRequest](const FString& Reason)
        {
            if (UWorldBakedMeshFinalizeRequest* StrongRequest = WeakRequest.Get())
            {
                StrongRequest->RejectBeforeStart(Reason);
            }
        });
}

void UWorldBakedModelAsset::QueueSkeletalRuntimeLODFinalizer(
    TArray<FglTFRuntimeMeshLOD>&& LODs,
    const FglTFRuntimeSkeletalMeshConfig& Config,
    FGWorldBakedSkeletalMeshNativeCallback Callback,
    const FString& SourceReference,
    const FWorldBakedBuildReferenceGuard& ReferenceGuard,
    TSharedPtr<FThreadSafeCounter, ESPMode::ThreadSafe> Cancellation)
{
    check(IsInGameThread());
    if (Cancellation.IsValid() && Cancellation->GetValue() != 0)
    {
        if (Callback) Callback(nullptr);
        return;
    }
    FString Error;
    UglTFRuntimeAsset* Builder = CreateMeshBuilder(Error);
    if (!IsValid(Builder))
    {
        FV3DRuntimeSafety::ReportRecoverableFailure(SourceReference, Error);
        if (Callback) Callback(nullptr);
        return;
    }
    RetainAsyncBuildReferences(Builder, ReferenceGuard);

    UWorldBakedMeshFinalizeRequest* Request = NewObject<UWorldBakedMeshFinalizeRequest>(this);
    if (!IsValid(Request))
    {
        ReleaseAsyncBuildReferences(Builder);
        FV3DRuntimeSafety::ReportRecoverableFailure(SourceReference, TEXT("Could not allocate skeletal finalizer request"));
        if (Callback) Callback(nullptr);
        return;
    }
    Request->InitializeSkeletal(this, Builder, SourceReference, MoveTemp(Callback));
    ActiveFinalizeRequests.Add(Request);

    TWeakObjectPtr<UWorldBakedMeshFinalizeRequest> WeakRequest(Request);
    FV3DRuntimeSafety::EnqueueOperation(
        this,
        Builder,
        TEXT("Finalize streamed baked skeletal mesh asynchronously"),
        [WeakRequest, LODs = MoveTemp(LODs), Config, Cancellation,
            WeakOuter = TWeakObjectPtr<UObject>(Config.Outer), bHadOuter = Config.Outer != nullptr]
            (const uint64 Ticket) mutable
        {
            if (UWorldBakedMeshFinalizeRequest* StrongRequest = WeakRequest.Get())
            {
                if ((Cancellation.IsValid() && Cancellation->GetValue() != 0)
                    || (bHadOuter && (!WeakOuter.IsValid() || !WorldBakedModelAssetPrivate::IsRequestOuterUsable(WeakOuter.Get()))))
                {
                    StrongRequest->RejectBeforeStart(TEXT("Mesh outer was cancelled or expired while queued"));
                    FV3DRuntimeSafety::CompleteOperation(Ticket);
                    return;
                }
                StrongRequest->BeginSkeletal(Ticket, MoveTemp(LODs), Config);
                return;
            }
            FV3DRuntimeSafety::CompleteOperation(Ticket);
        },
        [WeakRequest](const FString& Reason)
        {
            if (UWorldBakedMeshFinalizeRequest* StrongRequest = WeakRequest.Get())
            {
                StrongRequest->RejectBeforeStart(Reason);
            }
        });
}

bool UWorldBakedModelAsset::TryBeginSharedRenderMeshRequest(
    const TArray<int32>& MeshIndices,
    const FglTFRuntimeStaticMeshConfig& Config,
    FGWorldBakedStaticMeshNativeCallback& InOutCallback,
    FString& OutCacheKey)
{
    check(IsInGameThread());
    OutCacheKey.Reset();

    // Explicit opt-in contract: WorldSceneStreamAction sets this facade as Outer only for visual
    // static geometry. Physics/nav/CPU-access meshes keep their world context and never enter this
    // cache, avoiding accidental cross-world sharing of runtime collision state.
    if (Config.Outer != this
        || Config.bBuildComplexCollision
        || Config.bBuildSimpleCollision
        || Config.bBuildNavCollision
        || Config.bAllowCPUAccess
        || MeshIndices.IsEmpty())
    {
        return false;
    }

    OutCacheKey = WorldBakedModelAssetPrivate::BuildSharedRenderMeshCacheKey(MeshIndices, Config);
    if (TWeakObjectPtr<UStaticMesh>* Cached = SharedRenderMeshCache.Find(OutCacheKey))
    {
        if (UStaticMesh* Existing = Cached->Get(); IsValid(Existing))
        {
            FGWorldBakedStaticMeshNativeCallback Callback = MoveTemp(InOutCallback);
            if (Callback) Callback(Existing);
            return true;
        }
        SharedRenderMeshCache.Remove(OutCacheKey);
    }

    if (TArray<FGWorldBakedStaticMeshNativeCallback>* Waiters =
            PendingSharedRenderMeshBuilds.Find(OutCacheKey))
    {
        Waiters->Add(MoveTemp(InOutCallback));
        return true;
    }

    TArray<FGWorldBakedStaticMeshNativeCallback>& Waiters =
        PendingSharedRenderMeshBuilds.Add(OutCacheKey);
    Waiters.Add(MoveTemp(InOutCallback));

    // The first caller is the build leader. Replace its callback with one fan-out callback that
    // publishes the result to every request that arrived while I/O/native finalization was active.
    TWeakObjectPtr<UWorldBakedModelAsset> WeakThis(this);
    const FString CacheKeyCopy = OutCacheKey;
    InOutCallback = [WeakThis, CacheKeyCopy](UStaticMesh* Mesh)
    {
        if (UWorldBakedModelAsset* Self = WeakThis.Get())
        {
            Self->CompleteSharedRenderMeshRequest(CacheKeyCopy, Mesh);
        }
    };
    return false;
}

void UWorldBakedModelAsset::CompleteSharedRenderMeshRequest(
    const FString& CacheKey,
    UStaticMesh* Mesh)
{
    check(IsInGameThread());
    TArray<FGWorldBakedStaticMeshNativeCallback> Waiters;
    if (TArray<FGWorldBakedStaticMeshNativeCallback>* Pending =
            PendingSharedRenderMeshBuilds.Find(CacheKey))
    {
        Waiters = MoveTemp(*Pending);
        PendingSharedRenderMeshBuilds.Remove(CacheKey);
    }

    if (IsValid(Mesh))
    {
        SharedRenderMeshCache.Add(CacheKey, Mesh);
        // Weak entries cost little but can accumulate during long editor rebuild sessions.
        if (SharedRenderMeshCache.Num() > 2048)
        {
            for (auto It = SharedRenderMeshCache.CreateIterator(); It; ++It)
            {
                if (!It.Value().IsValid()) It.RemoveCurrent();
            }
        }
    }

    for (FGWorldBakedStaticMeshNativeCallback& Callback : Waiters)
    {
        if (Callback) Callback(Mesh);
    }
}

UStaticMesh* UWorldBakedModelAsset::LoadStaticMesh(
    const int32 MeshIndex,
    const FglTFRuntimeStaticMeshConfig& Config,
    FString* OutError)
{
    TArray<int32> MeshIndices;
    MeshIndices.Add(MeshIndex);
    return LoadStaticMeshLODs(MeshIndices, Config, OutError);
}

UStaticMesh* UWorldBakedModelAsset::LoadStaticMeshLODs(
    const TArray<int32>& MeshIndices,
    const FglTFRuntimeStaticMeshConfig& InConfig,
    FString* OutError)
{
    check(IsInGameThread());
    FglTFRuntimeStaticMeshConfig Config = InConfig;
    const int32 TextureLimit = WorldBakedModelAssetPrivate::ResolveRequestTextureLimit(Config.MaterialsConfig, this);
    Config.MaterialsConfig.ImagesConfig.MaxWidth = TextureLimit;
    Config.MaterialsConfig.ImagesConfig.MaxHeight = TextureLimit;
    FString Error;
    FGWorldBakedAssetBundle Bundle;
    FWorldBakedBuildReferenceGuard CacheGuard;
    CacheGuard.Add(this);
    CacheGuard.Add(Config.Outer);
    const uint64 ConfigId = RetainRequestConfig(Config);
    ON_SCOPE_EXIT { ReleaseReadReferences(ConfigId); };
    const int32 TextureResolution = WorldBakedModelAssetPrivate::ResolveRequestTextureLimit(Config.MaterialsConfig, this);
    TSet<int32> CachedTextureIds;
    TSet<int32> CachedMaterialIds;
    if (!Config.MaterialsConfig.bSkipLoad)
    {
        CollectCachedDependencies(MeshIndices, Config.MaterialsConfig,
            CachedTextureIds, CachedMaterialIds, CacheGuard, TextureResolution);
    }
    if (!Reader.IsValid() || !Manifest.IsValid()
        || !Reader->ReadMeshBundle(
            UUID, *Manifest, MeshIndices, INDEX_NONE,
            !Config.MaterialsConfig.bSkipLoad, Bundle, Error,
            &CachedTextureIds, &CachedMaterialIds, TextureResolution))
    {
        if (Error.IsEmpty())
        {
            Error = TEXT("The baked model reader is not initialized");
        }
        if (OutError)
        {
            *OutError = Error;
        }
        return nullptr;
    }

    FWorldBakedBuildReferenceGuard ReferenceGuard;
    TArray<FglTFRuntimeMeshLOD> LODs;
    if (!BuildRuntimeLODs(
            Bundle, Config.MaterialsConfig, INDEX_NONE,
            ReferenceGuard, LODs, Error))
    {
        if (OutError)
        {
            *OutError = Error;
        }
        return nullptr;
    }
    Bundle.Reset(); // Release serialized float/mip arrays before native mesh finalization peaks.

    // NewObject alone is not a stack GC reference. Keep the transient finalizer strongly reachable
    // across any nested engine work performed by glTFRuntime, then release it with this call frame.
    TStrongObjectPtr<UglTFRuntimeAsset> BuilderGuard(CreateMeshBuilder(Error));
    UglTFRuntimeAsset* const Builder = BuilderGuard.Get();
    UStaticMesh* Result = nullptr;
    bool bBuilderInitialized = false;
    const bool bExecuted = Builder
        && FV3DRuntimeSafety::ExecuteSynchronousOperation(
            TEXT("Build baked static mesh"),
            [&Result, &bBuilderInitialized, Builder, &LODs, &Config, &ReferenceGuard]()
            {
                bBuilderInitialized =
                    WorldBakedModelAssetPrivate::InitializeEmptyMeshBuilder(Builder);
                if (bBuilderInitialized)
                {
                    TSharedPtr<V3DTerrain::FTerrainWeightMesh> SyncTerrainWeights = ExtractTerrainWeightMeshFromLODs(LODs);
                    Result = Builder->LoadStaticMeshFromRuntimeLODs(LODs, Config);
                    if (IsValid(Result) && SyncTerrainWeights.IsValid())
                    {
                        V3DTerrain::RegisterTerrainWeightMesh(Result, MoveTemp(SyncTerrainWeights));
                    }
                    // ExecuteSynchronousOperation may pump another queued native job before it
                    // returns, so protect the newly created mesh during that re-entrant window.
                    ReferenceGuard.Add(Result);
                }
            });
    if (!bExecuted && Error.IsEmpty())
    {
        Error = TEXT("The glTFRuntime mesh finalizer is busy or shutting down");
    }
    if (bExecuted && !bBuilderInitialized && Error.IsEmpty())
    {
        Error = TEXT("Could not initialize the decoded-data mesh finalizer");
    }
    if (!Result && Error.IsEmpty())
    {
        Error = TEXT("Decoded-data static mesh finalization failed");
    }
    if (OutError)
    {
        *OutError = Error;
    }
    return Result;
}

void UWorldBakedModelAsset::LoadStaticMeshAsync(
    const int32 MeshIndex,
    const FglTFRuntimeStaticMeshAsync& Callback,
    const FglTFRuntimeStaticMeshConfig& Config)
{
    FglTFRuntimeStaticMeshAsync DynamicCallback = Callback;
    LoadStaticMeshAsyncNative(
        MeshIndex,
        [DynamicCallback](UStaticMesh* Mesh) mutable
        {
            DynamicCallback.ExecuteIfBound(Mesh);
        },
        Config);
}

void UWorldBakedModelAsset::LoadStaticMeshLODsAsync(
    const TArray<int32>& MeshIndices,
    const FglTFRuntimeStaticMeshAsync& Callback,
    const FglTFRuntimeStaticMeshConfig& Config)
{
    FglTFRuntimeStaticMeshAsync DynamicCallback = Callback;
    LoadStaticMeshLODsAsyncNative(
        MeshIndices,
        [DynamicCallback](UStaticMesh* Mesh) mutable
        {
            DynamicCallback.ExecuteIfBound(Mesh);
        },
        Config);
}

void UWorldBakedModelAsset::LoadStaticMeshAsyncNative(
    const int32 MeshIndex,
    FGWorldBakedStaticMeshNativeCallback Callback,
    const FglTFRuntimeStaticMeshConfig& Config)
{
    TArray<int32> MeshIndices;
    MeshIndices.Add(MeshIndex);
    LoadStaticMeshLODsAsyncNative(MeshIndices, MoveTemp(Callback), Config);
}

void UWorldBakedModelAsset::LoadStaticMeshLODsAsyncNative(
    const TArray<int32>& MeshIndices,
    FGWorldBakedStaticMeshNativeCallback Callback,
    const FglTFRuntimeStaticMeshConfig& InConfig)
{
    check(IsInGameThread());
    FglTFRuntimeStaticMeshConfig Config = InConfig;
    const int32 TextureLimit = WorldBakedModelAssetPrivate::ResolveRequestTextureLimit(Config.MaterialsConfig, this);
    Config.MaterialsConfig.ImagesConfig.MaxWidth = TextureLimit;
    Config.MaterialsConfig.ImagesConfig.MaxHeight = TextureLimit;
    FString SharedRenderMeshCacheKey;
    if (TryBeginSharedRenderMeshRequest(
            MeshIndices, Config, Callback, SharedRenderMeshCacheKey))
    {
        return;
    }

    TWeakObjectPtr<UWorldBakedModelAsset> WeakOwner(this);
    // A native lambda capture is invisible to GC. Pin the complete reflected config (including
    // material overrides, skeleton, physics asset and custom objects) before the admission wait.
    const uint64 ConfigId = RetainRequestConfig(Config);
    Callback = [WeakOwner, ConfigId, Completion = MoveTemp(Callback)](UStaticMesh* Mesh)
    {
        ON_SCOPE_EXIT { if (auto* Owner = WeakOwner.Get()) Owner->ReleaseReadReferences(ConfigId); };
        if (Completion) Completion(Mesh);
    };
    const uint32 MaterialSignature = WorldBakedModelAssetPrivate::BuildMaterialConfigSignature(Config.MaterialsConfig);
    const auto SubmitPayload = [WeakOwner, MeshIndices, TextureLimit, MaterialSignature, Config, Callback](const bool bReady)
    {
        UWorldBakedModelAsset* Owner = WeakOwner.Get();
        if (!bReady || !Owner || !WorldBakedModelAssetPrivate::IsRequestOuterUsable(Config.Outer))
        { if (Callback) Callback(nullptr); return; }
        FV3DStreamingBudget::Enqueue(Config.Outer ? Config.Outer : Owner,
            [WeakOwner, MeshIndices, TextureLimit, MaterialSignature, bMaterials = !Config.MaterialsConfig.bSkipLoad]()
            { return WeakOwner.IsValid() ? WeakOwner->EstimateLoadBytes(MeshIndices, bMaterials, INDEX_NONE, TextureLimit, MaterialSignature) : int64(0); },
            [WeakOwner, MeshIndices, Config, Callback,
                WeakOuter = TWeakObjectPtr<UObject>(Config.Outer), bHadOuter = Config.Outer != nullptr]
                (FV3DStreamingBudget::FPermit Permit) mutable
            {
                if (bHadOuter && (!WeakOuter.IsValid() || !WorldBakedModelAssetPrivate::IsRequestOuterUsable(WeakOuter.Get())))
                {
                    if (Callback) Callback(nullptr);
                    return;
                }
                if (auto* Self = WeakOwner.Get())
                    Self->LoadStaticMeshLODsAdmitted(MeshIndices,
                        [Permit, Callback](UStaticMesh* Mesh) { if (Callback) Callback(Mesh); }, Config);
                else if (Callback) Callback(nullptr);
            },
            [Callback]() { if (Callback) Callback(nullptr); },
            [WeakOwner, WeakOuter = TWeakObjectPtr<UObject>(Config.Outer), bHadOuter = Config.Outer != nullptr]()
            {
                return WeakOwner.IsValid() && (!bHadOuter || (WeakOuter.IsValid()
                    && WorldBakedModelAssetPrivate::IsRequestOuterUsable(WeakOuter.Get())));
            });
    };
    if (Config.MaterialsConfig.bSkipLoad) SubmitPayload(true);
    else PrepareDependenciesAsync(MeshIndices, SubmitPayload);
}

void UWorldBakedModelAsset::LoadStaticMeshLODsAdmitted(
    const TArray<int32>& MeshIndices, FGWorldBakedStaticMeshNativeCallback Callback,
    const FglTFRuntimeStaticMeshConfig& Config)
{
    check(IsInGameThread());
    const TSharedPtr<FGWorldArchiveReader, ESPMode::ThreadSafe> LocalReader = Reader;
    const TSharedPtr<FGWorldModelManifest, ESPMode::ThreadSafe> LocalManifest = Manifest;
    const FGuid LocalUUID = UUID;
    const FString LocalReference = Reference;
    TWeakObjectPtr<UWorldBakedModelAsset> WeakThis(this);
    FWorldBakedBuildReferenceGuard CacheGuard;
    CacheGuard.Add(Config.Outer);
    const int32 TextureResolution = WorldBakedModelAssetPrivate::ResolveRequestTextureLimit(Config.MaterialsConfig, this);
    TSet<int32> CachedTextureIds;
    TSet<int32> CachedMaterialIds;
    if (!Config.MaterialsConfig.bSkipLoad)
    {
        CollectCachedDependencies(MeshIndices, Config.MaterialsConfig,
            CachedTextureIds, CachedMaterialIds, CacheGuard, TextureResolution);
    }

    const uint64 ReadId = RetainReadReferences(CacheGuard);
    const TWeakObjectPtr<UObject> WeakOuter(Config.Outer);
    const bool bHadOuter = Config.Outer != nullptr;
    const auto* GeneratedContext = Cast<UWorldGeneratedStaticMeshContext>(Config.Outer);
    const TSharedPtr<FThreadSafeCounter, ESPMode::ThreadSafe> Cancellation = GeneratedContext
        ? GeneratedContext->GetBuildCancellationToken() : nullptr;
    const bool bQueued = LocalReader.IsValid() && LocalManifest.IsValid()
        && FSafeFileIO::RunTrackedWorker(
            [WeakThis, LocalReader, LocalManifest, LocalUUID, LocalReference, WeakOuter, bHadOuter,
                MeshIndices, Callback, Config, CachedTextureIds, CachedMaterialIds, TextureResolution, ReadId, Cancellation]() mutable
            {
                FGWorldBakedAssetBundle Bundle;
                TArray<FglTFRuntimeMeshLOD> LODs;
                TArray<TArray<int32>> MaterialIds;
                FString Error;
                const auto IsCancelled = [Cancellation]()
                {
                    return FSafeFileIO::IsShuttingDown()
                        || (Cancellation.IsValid() && Cancellation->GetValue() != 0);
                };
                const bool bRead = LocalReader->ReadMeshBundle(
                    LocalUUID, *LocalManifest, MeshIndices, INDEX_NONE,
                    !Config.MaterialsConfig.bSkipLoad, Bundle, Error,
                    &CachedTextureIds, &CachedMaterialIds, TextureResolution, false,
                    IsCancelled);
                const bool bPacked = bRead && !IsCancelled() && (Config.MaterialsConfig.bSkipLoad
                    || V3DMaterialTextureArray::PackBundle(Bundle, IsCancelled));
                const bool bPrepared = bPacked && !IsCancelled()
                    && WorldBakedModelAssetPrivate::BuildRuntimeLODsDetached(
                        Bundle, INDEX_NONE, !Config.MaterialsConfig.bSkipLoad,
                        LODs, MaterialIds, Error, IsCancelled);

                // Geometry/joints/morphs are now fully detached in RuntimeLODs. Do not carry the
                // duplicate baked mesh arrays back to GT; only material/texture payloads remain.
                if (bPrepared)
                {
                    Bundle.Meshes.Empty();
                    Bundle.Skins.Empty();
                }
                else
                {
                    // An abandoned or failed conversion only needs a terminal notification.
                    // Destroy large native arrays on this worker before queuing it.
                    Bundle = FGWorldBakedAssetBundle();
                    LODs.Empty();
                    MaterialIds.Empty();
                }

                FSafeFileIO::DispatchTrackedGameThread(
                    [WeakThis, LocalReference, Callback, Config, bPrepared, ReadId, WeakOuter, bHadOuter, MeshIndices, Cancellation,
                        Bundle = MoveTemp(Bundle), LODs = MoveTemp(LODs),
                        MaterialIds = MoveTemp(MaterialIds), Error = MoveTemp(Error)]() mutable
                    {
                        UWorldBakedModelAsset* Self = WeakThis.Get();
                        bool bTransferredReadReferences = false;
                        ON_SCOPE_EXIT
                        {
                            if (!bTransferredReadReferences)
                                if (auto* Owner = WeakThis.Get()) Owner->ReleaseReadReferences(ReadId);
                        };
                        if (!IsValid(Self) || (Cancellation.IsValid() && Cancellation->GetValue() != 0)
                            || (bHadOuter && (!WeakOuter.IsValid() || !WorldBakedModelAssetPrivate::IsRequestOuterUsable(WeakOuter.Get()))) || FSafeFileIO::IsShuttingDown())
                        {
                            if (Callback) Callback(nullptr);
                            return;
                        }
                        if (bPrepared)
                        {
                            auto Attachment = MakeShared<FWorldBakedMaterialAttachment, ESPMode::ThreadSafe>(
                                Self, Config.Outer, ReadId, MoveTemp(Bundle), MoveTemp(LODs), MoveTemp(MaterialIds),
                                Config.MaterialsConfig,
                                [Config, Callback, LocalReference, MeshIndices](FWorldBakedMaterialAttachment& Work, const bool bReady)
                                {
                                    if (bReady)
                                    {
                                        Work.Bundle.Reset();
                                        Work.Owner->QueueStaticRuntimeLODFinalizer(MoveTemp(Work.LODs), Config,
                                            Callback, LocalReference, Work.Guard, MeshIndices);
                                        return;
                                    }
                                    if (!Work.bCancelled)
                                    {
                                        if (Work.Error.IsEmpty()) Work.Error = TEXT("Streamed baked static material preparation failed");
                                        FV3DRuntimeSafety::ReportRecoverableFailure(LocalReference,
                                            WorldBakedModelAssetPrivate::MeshFailureDetail(TEXT("MaterialPreparation"), MeshIndices, Work.Error));
                                    }
                                    if (Callback) Callback(nullptr);
                                }, Cancellation);
                            bTransferredReadReferences = true;
                            Attachment->Schedule();
                            return;
                        }
                        if (Error.IsEmpty()) Error = TEXT("Streamed baked static mesh preparation failed");
                        FV3DRuntimeSafety::ReportRecoverableFailure(LocalReference,
                            WorldBakedModelAssetPrivate::MeshFailureDetail(TEXT("PayloadDecode"), MeshIndices, Error));
                        if (Callback) Callback(nullptr);
                    }, true); // Terminal callback releases pins even during module shutdown.
            }, true);

    if (!bQueued)
    {
        ReleaseReadReferences(ReadId);
        UE_LOG(LogTemp, Verbose, TEXT("Baked mesh I/O was rejected during shutdown"));
        if (Callback) Callback(nullptr);
    }
}

USkeletalMesh* UWorldBakedModelAsset::LoadSkeletalMesh(
    const int32 MeshIndex,
    const int32 SkinIndex,
    const FglTFRuntimeSkeletalMeshConfig& InConfig,
    FString* OutError)
{
    check(IsInGameThread());
    FglTFRuntimeSkeletalMeshConfig Config = InConfig;
    const int32 TextureLimit = WorldBakedModelAssetPrivate::ResolveRequestTextureLimit(Config.MaterialsConfig, this);
    Config.MaterialsConfig.ImagesConfig.MaxWidth = TextureLimit;
    Config.MaterialsConfig.ImagesConfig.MaxHeight = TextureLimit;
    FString Error;
    FGWorldBakedAssetBundle Bundle;
    TArray<int32> MeshIndices;
    MeshIndices.Add(MeshIndex);
    FWorldBakedBuildReferenceGuard CacheGuard;
    CacheGuard.Add(this);
    CacheGuard.Add(Config.Outer);
    const uint64 ConfigId = RetainRequestConfig(Config);
    ON_SCOPE_EXIT { ReleaseReadReferences(ConfigId); };
    const int32 TextureResolution = WorldBakedModelAssetPrivate::ResolveRequestTextureLimit(Config.MaterialsConfig, this);
    TSet<int32> CachedTextureIds;
    TSet<int32> CachedMaterialIds;
    if (!Config.MaterialsConfig.bSkipLoad)
    {
        CollectCachedDependencies(MeshIndices, Config.MaterialsConfig,
            CachedTextureIds, CachedMaterialIds, CacheGuard, TextureResolution);
    }
    if (!Reader.IsValid() || !Manifest.IsValid()
        || !Reader->ReadMeshBundle(
            UUID, *Manifest, MeshIndices, SkinIndex,
            !Config.MaterialsConfig.bSkipLoad, Bundle, Error,
            &CachedTextureIds, &CachedMaterialIds, TextureResolution))
    {
        if (Error.IsEmpty())
        {
            Error = TEXT("The baked model reader is not initialized");
        }
        if (OutError)
        {
            *OutError = Error;
        }
        return nullptr;
    }

    FWorldBakedBuildReferenceGuard ReferenceGuard;
    TArray<FglTFRuntimeMeshLOD> LODs;
    if (!BuildRuntimeLODs(
            Bundle, Config.MaterialsConfig, SkinIndex,
            ReferenceGuard, LODs, Error))
    {
        if (OutError)
        {
            *OutError = Error;
        }
        return nullptr;
    }
    Bundle.Reset();

    // The reference skeleton and joint map are already present in RuntimeLODs. Telling the plugin
    // to ignore parser skins guarantees it never looks for a GLB skin object on the empty parser.
    FglTFRuntimeSkeletalMeshConfig LocalConfig = Config;
    LocalConfig.bIgnoreSkin = true;
    LocalConfig.OverrideSkinIndex = INDEX_NONE;

    // Protect the transient empty-parser finalizer from nested GC during skeletal construction.
    TStrongObjectPtr<UglTFRuntimeAsset> BuilderGuard(CreateMeshBuilder(Error));
    UglTFRuntimeAsset* const Builder = BuilderGuard.Get();
    USkeletalMesh* Result = nullptr;
    bool bBuilderInitialized = false;
    const bool bExecuted = Builder
        && FV3DRuntimeSafety::ExecuteSynchronousOperation(
            TEXT("Build baked skeletal mesh"),
            [&Result, &bBuilderInitialized, Builder, &LODs, &LocalConfig, &ReferenceGuard]()
            {
                bBuilderInitialized =
                    WorldBakedModelAssetPrivate::InitializeEmptyMeshBuilder(Builder);
                if (bBuilderInitialized)
                {
                    WorldBakedModelAssetPrivate::PreMergeRuntimeSkeletonBones(
                        LocalConfig.Skeleton, LODs, LocalConfig);
                    Result = Builder->LoadSkeletalMeshFromRuntimeLODs(
                        LODs, INDEX_NONE, LocalConfig);
                    // Hold the result across the coordinator's post-operation queue pump.
                    ReferenceGuard.Add(Result);
                }
            });
    if (!bExecuted && Error.IsEmpty())
    {
        Error = TEXT("The glTFRuntime skeletal finalizer is busy or shutting down");
    }
    if (bExecuted && !bBuilderInitialized && Error.IsEmpty())
    {
        Error = TEXT("Could not initialize the decoded-data skeletal mesh finalizer");
    }
    if (!Result && Error.IsEmpty())
    {
        Error = TEXT("Decoded-data skeletal mesh finalization failed");
    }
    if (OutError)
    {
        *OutError = Error;
    }
    return Result;
}

void UWorldBakedModelAsset::LoadSkeletalMeshAsync(
    const int32 MeshIndex,
    const int32 SkinIndex,
    const FglTFRuntimeSkeletalMeshAsync& Callback,
    const FglTFRuntimeSkeletalMeshConfig& Config)
{
    FglTFRuntimeSkeletalMeshAsync DynamicCallback = Callback;
    LoadSkeletalMeshAsyncNative(
        MeshIndex, SkinIndex,
        [DynamicCallback](USkeletalMesh* Mesh) mutable
        {
            DynamicCallback.ExecuteIfBound(Mesh);
        },
        Config);
}

void UWorldBakedModelAsset::LoadSkeletalMeshAsyncNative(
    const int32 MeshIndex,
    const int32 SkinIndex,
    FGWorldBakedSkeletalMeshNativeCallback Callback,
    const FglTFRuntimeSkeletalMeshConfig& InConfig,
    TSharedPtr<FThreadSafeCounter, ESPMode::ThreadSafe> Cancellation)
{
    TArray<int32> SingleMesh;
    SingleMesh.Add(MeshIndex);
    LoadSkeletalMeshAsyncNative(SingleMesh, SkinIndex, MoveTemp(Callback), InConfig, MoveTemp(Cancellation));
}

void UWorldBakedModelAsset::LoadSkeletalMeshAsyncNative(
    const TArray<int32>& InMeshIndices,
    const int32 SkinIndex,
    FGWorldBakedSkeletalMeshNativeCallback Callback,
    const FglTFRuntimeSkeletalMeshConfig& InConfig,
    TSharedPtr<FThreadSafeCounter, ESPMode::ThreadSafe> Cancellation)
{
    check(IsInGameThread());
    if (InMeshIndices.IsEmpty() || (Cancellation.IsValid() && Cancellation->GetValue() != 0))
    {
        if (Callback) Callback(nullptr);
        return;
    }
    TArray<int32> MeshIndices = InMeshIndices;
    FglTFRuntimeSkeletalMeshConfig Config = InConfig;
    const int32 TextureLimit = WorldBakedModelAssetPrivate::ResolveRequestTextureLimit(Config.MaterialsConfig, this);
    Config.MaterialsConfig.ImagesConfig.MaxWidth = TextureLimit;
    Config.MaterialsConfig.ImagesConfig.MaxHeight = TextureLimit;
    TWeakObjectPtr<UWorldBakedModelAsset> WeakOwner(this);
    // A native lambda capture is invisible to GC. Pin the complete reflected config (including
    // material overrides, skeleton, physics asset and custom objects) before the admission wait.
    const uint64 ConfigId = RetainRequestConfig(Config);
    Callback = [WeakOwner, ConfigId, Cancellation, Completion = MoveTemp(Callback)](USkeletalMesh* Mesh)
    {
        ON_SCOPE_EXIT { if (auto* Owner = WeakOwner.Get()) Owner->ReleaseReadReferences(ConfigId); };
        if (Completion) Completion(Cancellation.IsValid() && Cancellation->GetValue() != 0 ? nullptr : Mesh);
    };
    const uint32 MaterialSignature = WorldBakedModelAssetPrivate::BuildMaterialConfigSignature(Config.MaterialsConfig);
    const auto SubmitPayload = [WeakOwner, MeshIndices, SkinIndex, TextureLimit, MaterialSignature, Config, Callback, Cancellation](const bool bReady)
    {
        UWorldBakedModelAsset* Owner = WeakOwner.Get();
        if (!bReady || !Owner || (Cancellation.IsValid() && Cancellation->GetValue() != 0)
            || !WorldBakedModelAssetPrivate::IsRequestOuterUsable(Config.Outer))
        { if (Callback) Callback(nullptr); return; }
        FV3DStreamingBudget::Enqueue(Config.Outer ? Config.Outer : Owner,
            [WeakOwner, MeshIndices, SkinIndex, TextureLimit, MaterialSignature, bMaterials = !Config.MaterialsConfig.bSkipLoad]()
            { return WeakOwner.IsValid() ? WeakOwner->EstimateLoadBytes(MeshIndices, bMaterials, SkinIndex, TextureLimit, MaterialSignature) : int64(0); },
            [WeakOwner, MeshIndices, SkinIndex, Config, Callback, Cancellation,
                WeakOuter = TWeakObjectPtr<UObject>(Config.Outer), bHadOuter = Config.Outer != nullptr]
                (FV3DStreamingBudget::FPermit Permit) mutable
            {
                if ((Cancellation.IsValid() && Cancellation->GetValue() != 0)
                    || (bHadOuter && (!WeakOuter.IsValid() || !WorldBakedModelAssetPrivate::IsRequestOuterUsable(WeakOuter.Get()))))
                {
                    if (Callback) Callback(nullptr);
                    return;
                }
                if (auto* Self = WeakOwner.Get())
                    Self->LoadSkeletalMeshAdmitted(MeshIndices, SkinIndex,
                        [Permit, Callback](USkeletalMesh* Mesh) { if (Callback) Callback(Mesh); }, Config, Cancellation);
                else if (Callback) Callback(nullptr);
            },
            [Callback]() { if (Callback) Callback(nullptr); },
            [WeakOwner, Cancellation, WeakOuter = TWeakObjectPtr<UObject>(Config.Outer), bHadOuter = Config.Outer != nullptr]()
            {
                return WeakOwner.IsValid() && (!Cancellation.IsValid() || Cancellation->GetValue() == 0)
                    && (!bHadOuter || (WeakOuter.IsValid()
                    && WorldBakedModelAssetPrivate::IsRequestOuterUsable(WeakOuter.Get())));
            });
    };
    if (Config.MaterialsConfig.bSkipLoad) SubmitPayload(true);
    else PrepareDependenciesAsync(MeshIndices, SubmitPayload);
}

void UWorldBakedModelAsset::LoadSkeletalMeshAdmitted(
    const TArray<int32>& MeshIndices, const int32 SkinIndex, FGWorldBakedSkeletalMeshNativeCallback Callback,
    const FglTFRuntimeSkeletalMeshConfig& Config,
    TSharedPtr<FThreadSafeCounter, ESPMode::ThreadSafe> Cancellation)
{
    check(IsInGameThread());
    const TSharedPtr<FGWorldArchiveReader, ESPMode::ThreadSafe> LocalReader = Reader;
    const TSharedPtr<FGWorldModelManifest, ESPMode::ThreadSafe> LocalManifest = Manifest;
    const FGuid LocalUUID = UUID;
    const FString LocalReference = Reference;
    TWeakObjectPtr<UWorldBakedModelAsset> WeakThis(this);
    FWorldBakedBuildReferenceGuard CacheGuard;
    CacheGuard.Add(Config.Outer);
    const int32 TextureResolution = WorldBakedModelAssetPrivate::ResolveRequestTextureLimit(Config.MaterialsConfig, this);
    TSet<int32> CachedTextureIds;
    TSet<int32> CachedMaterialIds;
    if (!Config.MaterialsConfig.bSkipLoad)
    {
        CollectCachedDependencies(MeshIndices, Config.MaterialsConfig,
            CachedTextureIds, CachedMaterialIds, CacheGuard, TextureResolution);
    }

    const uint64 ReadId = RetainReadReferences(CacheGuard);
    const TWeakObjectPtr<UObject> WeakOuter(Config.Outer);
    const bool bHadOuter = Config.Outer != nullptr;
    const auto* GeneratedContext = Cast<UWorldGeneratedStaticMeshContext>(Config.Outer);
    const TSharedPtr<FThreadSafeCounter, ESPMode::ThreadSafe> OuterCancellation = GeneratedContext
        ? GeneratedContext->GetBuildCancellationToken() : nullptr;
    const bool bQueued = LocalReader.IsValid() && LocalManifest.IsValid()
        && FSafeFileIO::RunTrackedWorker(
            [WeakThis, LocalReader, LocalManifest, LocalUUID, LocalReference, WeakOuter, bHadOuter,
                MeshIndices, SkinIndex, Callback, Config, CachedTextureIds, CachedMaterialIds, TextureResolution, ReadId, Cancellation, OuterCancellation]() mutable
            {
                FGWorldBakedAssetBundle Bundle;
                TArray<FglTFRuntimeMeshLOD> LODs;
                TArray<TArray<int32>> MaterialIds;
                FString Error;
                const auto IsCancelled = [Cancellation, OuterCancellation]()
                {
                    return FSafeFileIO::IsShuttingDown()
                        || (Cancellation.IsValid() && Cancellation->GetValue() != 0)
                        || (OuterCancellation.IsValid() && OuterCancellation->GetValue() != 0);
                };
                const bool bRead = !IsCancelled() && LocalReader->ReadMeshBundle(
                    LocalUUID, *LocalManifest, MeshIndices, SkinIndex,
                    !Config.MaterialsConfig.bSkipLoad, Bundle, Error,
                    &CachedTextureIds, &CachedMaterialIds, TextureResolution, false,
                    IsCancelled);
                const bool bPacked = bRead && !IsCancelled() && (Config.MaterialsConfig.bSkipLoad
                    || V3DMaterialTextureArray::PackBundle(Bundle, IsCancelled));
                const bool bPrepared = bPacked && !IsCancelled()
                    && WorldBakedModelAssetPrivate::BuildRuntimeLODsDetached(
                        Bundle, SkinIndex, !Config.MaterialsConfig.bSkipLoad,
                        LODs, MaterialIds, Error, IsCancelled);
                if (bPrepared)
                {
                    // Multi-mesh skinned characters (e.g., separate Body/Head/Hair/Outfit nodes sharing
                    // one skin) must merge all primitives into LOD 0 rather than treating them as LOD levels.
                    if (SkinIndex != INDEX_NONE && LODs.Num() > 1 && MaterialIds.Num() == LODs.Num())
                    {
                        FglTFRuntimeMeshLOD& MergedLOD = LODs[0];
                        TArray<int32>& MergedMatIds = MaterialIds[0];
                        int32 ExtraPrimitives = 0;
                        for (int32 i = 1; i < LODs.Num(); ++i) ExtraPrimitives += LODs[i].Primitives.Num();
                        MergedLOD.Primitives.Reserve(MergedLOD.Primitives.Num() + ExtraPrimitives);
                        MergedMatIds.Reserve(MergedMatIds.Num() + ExtraPrimitives);
                        for (int32 i = 1; i < LODs.Num(); ++i)
                        {
                            MergedLOD.bHasNormals = MergedLOD.bHasNormals || LODs[i].bHasNormals;
                            MergedLOD.bHasTangents = MergedLOD.bHasTangents || LODs[i].bHasTangents;
                            MergedLOD.bHasUV = MergedLOD.bHasUV || LODs[i].bHasUV;
                            MergedLOD.bHasVertexColors = MergedLOD.bHasVertexColors || LODs[i].bHasVertexColors;
                            for (int32 p = 0; p < LODs[i].Primitives.Num(); ++p)
                            {
                                MergedLOD.Primitives.Add(MoveTemp(LODs[i].Primitives[p]));
                                MergedMatIds.Add(MaterialIds[i].IsValidIndex(p) ? MaterialIds[i][p] : INDEX_NONE);
                            }
                        }
                        LODs.SetNum(1);
                        MaterialIds.SetNum(1);
                    }
                    Bundle.Meshes.Empty();
                    Bundle.Skins.Empty();
                }
                else
                {
                    // An abandoned or failed conversion only needs a terminal notification.
                    // Destroy large native arrays on this worker before queuing it.
                    Bundle = FGWorldBakedAssetBundle();
                    LODs.Empty();
                    MaterialIds.Empty();
                }

                FSafeFileIO::DispatchTrackedGameThread(
                    [WeakThis, LocalReference, Callback, Config, bPrepared, ReadId, WeakOuter, bHadOuter, Cancellation,
                        Bundle = MoveTemp(Bundle), LODs = MoveTemp(LODs),
                        MaterialIds = MoveTemp(MaterialIds), Error = MoveTemp(Error)]() mutable
                    {
                        UWorldBakedModelAsset* Self = WeakThis.Get();
                        bool bTransferredReadReferences = false;
                        ON_SCOPE_EXIT
                        {
                            if (!bTransferredReadReferences)
                                if (auto* Owner = WeakThis.Get()) Owner->ReleaseReadReferences(ReadId);
                        };
                        if (!IsValid(Self) || (Cancellation.IsValid() && Cancellation->GetValue() != 0)
                            || (bHadOuter && (!WeakOuter.IsValid() || !WorldBakedModelAssetPrivate::IsRequestOuterUsable(WeakOuter.Get()))) || FSafeFileIO::IsShuttingDown())
                        {
                            if (Callback) Callback(nullptr);
                            return;
                        }
                        if (bPrepared)
                        {
                            auto Attachment = MakeShared<FWorldBakedMaterialAttachment, ESPMode::ThreadSafe>(
                                Self, Config.Outer, ReadId, MoveTemp(Bundle), MoveTemp(LODs), MoveTemp(MaterialIds),
                                Config.MaterialsConfig,
                                [Config, Callback, LocalReference](FWorldBakedMaterialAttachment& Work, const bool bReady)
                                {
                                    if (bReady)
                                    {
                                        Work.Bundle.Reset();
                                        FglTFRuntimeSkeletalMeshConfig LocalConfig = Config;
                                        // The authoritative skin/joint maps are already in RuntimeLODs.
                                        LocalConfig.bIgnoreSkin = true;
                                        LocalConfig.OverrideSkinIndex = INDEX_NONE;
                                        Work.Owner->QueueSkeletalRuntimeLODFinalizer(MoveTemp(Work.LODs), LocalConfig,
                                            Callback, LocalReference, Work.Guard, Work.Cancellation);
                                        return;
                                    }
                                    if (!Work.bCancelled)
                                    {
                                        if (Work.Error.IsEmpty()) Work.Error = TEXT("Streamed baked skeletal material preparation failed");
                                        FV3DRuntimeSafety::ReportRecoverableFailure(LocalReference, Work.Error);
                                    }
                                    if (Callback) Callback(nullptr);
                                }, Cancellation);
                            bTransferredReadReferences = true;
                            Attachment->Schedule();
                            return;
                        }
                        if (Error.IsEmpty()) Error = TEXT("Streamed baked skeletal mesh preparation failed");
                        FV3DRuntimeSafety::ReportRecoverableFailure(LocalReference, Error);
                        if (Callback) Callback(nullptr);
                    }, true); // Terminal callback releases pins even during module shutdown.
            }, true);

    if (!bQueued)
    {
        ReleaseReadReferences(ReadId);
        UE_LOG(LogTemp, Verbose, TEXT("Baked skeletal I/O was rejected during shutdown"));
        if (Callback) Callback(nullptr);
    }
}

#if WITH_DEV_AUTOMATION_TESTS
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FV3DBakedInvalidRuntimeLODsTest,
    "V3DSimulator.Streaming.Memory.InvalidRuntimeLODsComplete",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FV3DBakedInvalidRuntimeLODsTest::RunTest(const FString&)
{
    // Invalid async input must finish once rather than create zero-LOD render resources or leave
    // the caller's request/config references pinned indefinitely. No render/worker work is needed.
    TStrongObjectPtr<UWorldBakedModelAsset> Owner(NewObject<UWorldBakedModelAsset>());
    for (const bool bEmptySet : {true, false})
    {
        TStrongObjectPtr<UglTFRuntimeAsset> Builder(NewObject<UglTFRuntimeAsset>());
        TStrongObjectPtr<UWorldBakedMeshFinalizeRequest> Request(NewObject<UWorldBakedMeshFinalizeRequest>());
        int32 Completions = 0;
        UStaticMesh* Result = nullptr;
        Request->InitializeStatic(Owner.Get(), Builder.Get(), FString(),
            [&Completions, &Result](UStaticMesh* Mesh) { ++Completions; Result = Mesh; });
        TArray<FglTFRuntimeMeshLOD> LODs;
        if (!bEmptySet) LODs.AddDefaulted(); // A LOD without any primitive is also invalid.
        Request->BeginStatic(0, MoveTemp(LODs), FglTFRuntimeStaticMeshConfig());
        TestEqual(TEXT("Invalid geometry completes exactly once"), Completions, 1);
        TestNull(TEXT("Invalid geometry never publishes a mesh"), Result);
        TestEqual(TEXT("Rejected consuming load releases input storage"), LODs.Num(), 0);
    }
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FV3DBakedMaterialAttachmentSlicesTest,
    "V3DSimulator.Streaming.Materials.AttachmentSlices",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FV3DBakedMaterialAttachmentSlicesTest::RunTest(const FString&)
{
    // Advance actual work units directly, leaving the live editor's ticker/other requests alone.
    // The deferred queue itself has separate SafeFileIO scheduling/shutdown coverage.
    TStrongObjectPtr<UWorldBakedModelAsset> Owner(NewObject<UWorldBakedModelAsset>());
    TStrongObjectPtr<UMaterialInterface> Parent(LoadObject<UMaterialInterface>(nullptr,
        TEXT("/Game/Resources/Materials/V3D/MI_Opaque.MI_Opaque")));
    if (!TestNotNull(TEXT("World shader parent is available"), Parent.Get())) return false;
    FglTFRuntimeMaterialsConfig Config;
    Config.ForceMaterial = Parent.Get();
    const auto MakeMaterial = [&Parent](const int32 Id)
    {
        FGWorldBakedMaterial Material;
        Material.MaterialId = Id;
        Material.Name = FString::Printf(TEXT("Slice test %d"), Id);
        Material.BaseMaterialPath = Parent->GetMaterial()->GetPathName();
        return Material;
    };
    uint64 ReadId = 0;
    TWeakObjectPtr<UMaterialInterface> Cached;
    {
        FWorldBakedBuildReferenceGuard ReadGuard;
        FString Error;
        Cached = Owner->CreateMaterial(MakeMaterial(0), {}, Config, ReadGuard, Error);
        if (!TestTrue(TEXT("Cached fixture material is available"), Cached.IsValid()))
        { AddError(Error); return false; }
        ReadId = Owner->RetainReadReferences(ReadGuard);
    }
    FGWorldBakedAssetBundle Bundle;
    Bundle.Materials.Add(MakeMaterial(1));
    Bundle.Materials.Add(MakeMaterial(2));
    TArray<FglTFRuntimeMeshLOD> LODs;
    LODs.AddDefaulted_GetRef().Primitives.SetNum(513);
    TArray<TArray<int32>> MaterialIds;
    auto& Ids = MaterialIds.AddDefaulted_GetRef();
    for (int32 Index = 0; Index < 513; ++Index) Ids.Add(Index % 3);
    int32 Completions = 0;
    bool bAllBound = false;
    auto Work = MakeShared<FWorldBakedMaterialAttachment, ESPMode::ThreadSafe>(
        Owner.Get(), nullptr, ReadId, MoveTemp(Bundle), MoveTemp(LODs), MoveTemp(MaterialIds), Config,
        [&Completions, &bAllBound](FWorldBakedMaterialAttachment& State, const bool bReady)
        {
            ++Completions;
            bAllBound = bReady && State.LODs.Num() == 1;
            if (bAllBound)
                for (const auto& Primitive : State.LODs[0].Primitives)
                    bAllBound &= IsValid(Primitive.Material);
        });
    Work->AdvanceOneUnit();
    TestEqual(TEXT("One publication unit creates one material"), Work->MaterialIndex, 1);
    TestEqual(TEXT("A partial request has no terminal callback"), Completions, 0);
    CollectGarbage(RF_NoFlags);
    TestTrue(TEXT("Read pin retains a material omitted from the worker payload"), Cached.IsValid());
    TestTrue(TEXT("Publication guard retains a newly created MID between frames"),
        Work->Materials.Contains(1) && IsValid(Work->Materials.FindRef(1)));
    TestEqual(TEXT("The read pin spans publication slices"), Owner->PendingReadReferences.Num(), 1);
    Work->AdvanceOneUnit();
    TestEqual(TEXT("The next publication unit creates the next material"), Work->MaterialIndex, 2);
    Work->AdvanceOneUnit();
    TestEqual(TEXT("One binding unit stops after 256 primitives"), Work->PrimitiveIndex, 256);
    Work->AdvanceOneUnit();
    TestEqual(TEXT("A large mesh keeps yielding during binding"), Work->PrimitiveIndex, 512);
    Work->AdvanceOneUnit();
    TestEqual(TEXT("Successful attachment completes once"), Completions, 1);
    TestTrue(TEXT("Every primitive resolves both cached and new material dependencies"), bAllBound);
    TestEqual(TEXT("Successful publication releases the read pin"), Owner->PendingReadReferences.Num(), 0);
    Work->AdvanceOneUnit();
    TestEqual(TEXT("Completed slices cannot deliver another callback"), Completions, 1);

    TStrongObjectPtr<UWorldGeneratedStaticMeshContext> Context(NewObject<UWorldGeneratedStaticMeshContext>());
    Context->Initialize(nullptr);
    Context->CancelBuild();
    FWorldBakedBuildReferenceGuard CancelGuard;
    CancelGuard.Add(Context.Get());
    const uint64 CancelId = Owner->RetainReadReferences(CancelGuard);
    int32 Cancellations = 0;
    auto Cancelled = MakeShared<FWorldBakedMaterialAttachment, ESPMode::ThreadSafe>(Owner.Get(), Context.Get(),
        CancelId, FGWorldBakedAssetBundle(), TArray<FglTFRuntimeMeshLOD>(), TArray<TArray<int32>>(), Config,
        [&Cancellations, this](FWorldBakedMaterialAttachment& State, const bool bReady)
        {
            ++Cancellations;
            TestFalse(TEXT("Cancelled request never publishes resources"), bReady);
            TestTrue(TEXT("Cancellation is distinct from corrupt content"), State.bCancelled);
        });
    Cancelled->AdvanceOneUnit();
    Cancelled->AdvanceOneUnit();
    TestEqual(TEXT("Cancellation completes exactly once"), Cancellations, 1);
    TestEqual(TEXT("Cancellation releases its read pin"), Owner->PendingReadReferences.Num(), 0);
    TestEqual(TEXT("Cancellation creates no texture resources"), Cancelled->TextureIndex, 0);
    TestEqual(TEXT("Cancellation creates no material resources"), Cancelled->MaterialIndex, 0);

    // Character configs use the transient package as Outer, so request cancellation must also
    // work independently of a generated world context's cancellation flag.
    auto RequestCancellation = MakeShared<FThreadSafeCounter, ESPMode::ThreadSafe>();
    RequestCancellation->Increment();
    int32 TokenCompletions = 0;
    auto TokenCancelled = MakeShared<FWorldBakedMaterialAttachment, ESPMode::ThreadSafe>(Owner.Get(),
        GetTransientPackage(), uint64(0), FGWorldBakedAssetBundle(), TArray<FglTFRuntimeMeshLOD>(),
        TArray<TArray<int32>>(), Config,
        [&TokenCompletions, this](FWorldBakedMaterialAttachment& State, const bool bReady)
        {
            ++TokenCompletions;
            TestFalse(TEXT("A cancelled character request cannot publish"), bReady);
            TestTrue(TEXT("Request token cancels even with a live transient-package outer"), State.bCancelled);
        }, RequestCancellation);
    TokenCancelled->AdvanceOneUnit();
    TokenCancelled->AdvanceOneUnit();
    TestEqual(TEXT("A request token completes once"), TokenCompletions, 1);
    int32 RejectedNativeRequests = 0;
    Owner->LoadSkeletalMeshAsyncNative(INDEX_NONE, INDEX_NONE,
        [&RejectedNativeRequests, this](USkeletalMesh* Mesh)
        {
            ++RejectedNativeRequests;
            TestNull(TEXT("Already-cancelled native requests never read/build a mesh"), Mesh);
        }, FglTFRuntimeSkeletalMeshConfig(), RequestCancellation);
    TestEqual(TEXT("Native cancellation rejects before archive/config allocation"), RejectedNativeRequests, 1);
    TestEqual(TEXT("Native early cancellation retains no config pins"), Owner->PendingReadReferences.Num(), 0);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FV3DBakedFadeDistancePolicyTest,
    "V3DSimulator.Streaming.Materials.CurrentFadeDistancePolicy",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FV3DBakedFadeDistancePolicyTest::RunTest(const FString&)
{
    TStrongObjectPtr<UMaterialInterface> Parent(LoadObject<UMaterialInterface>(nullptr,
        TEXT("/Game/Resources/Materials/V3D/MI_Opaque.MI_Opaque")));
    if (!TestNotNull(TEXT("Existing parent is available"), Parent.Get())) return false;
    const FMaterialParameterInfo FadeInfo(FName(TEXT("FadeDistance")));
    float ParentFade=0;
    if (!TestTrue(TEXT("Parent exposes FadeDistance"),Parent->GetScalarParameterValue(FadeInfo,ParentFade))) return false;
    TStrongObjectPtr<UWorldBakedModelAsset> Owner(NewObject<UWorldBakedModelAsset>());
    FWorldBakedBuildReferenceGuard Guard;Guard.Add(Owner.Get());Guard.Add(Parent.Get());
    FV3DMaterialAssetReferences References;
    References.MI_Opaque=Parent.Get();References.MI_Toon=Parent.Get();
    FGWorldBakedMaterial Baked;Baked.MaterialId=0;Baked.Name=TEXT("Shared parent");
    Baked.BaseMaterialPath=Parent->GetMaterial()->GetPathName();
    Baked.Scalars={{TEXT("fAdEdIsTaNcE"),10000.f},{TEXT("metallicFactor"),0.75f}};
    const TMap<int32,UTexture*> Textures;
    FglTFRuntimeMaterialsConfig Config;
    FString Error;
    const auto ReadFade=[this,&FadeInfo](UMaterialInterface* Material,float Expected,const TCHAR* Description)
    {
        if (!TestNotNull(TEXT("Runtime material exists"),Material)) return;
        float Actual=0;
        if (TestTrue(TEXT("MID exposes fade scalar"),Material->GetScalarParameterValue(FadeInfo,Actual)))
            TestEqual(Description,Actual,Expected);
    };
    V3DMaterialOverrideUtils::ApplyOverrides(References,Config,0);
    UMaterialInterface* StaticMaterial=Owner->CreateMaterial(Baked,Textures,Config,Guard,Error);
    if (!StaticMaterial) { AddError(Error);return false; }
    ReadFade(StaticMaterial,-1.f,TEXT("Static use disables fade regardless of captured fade values"));
    V3DMaterialOverrideUtils::ApplyOverrides(References,Config,1);
    UMaterialInterface* DynamicMaterial=Owner->CreateMaterial(Baked,Textures,Config,Guard,Error);
    if (!DynamicMaterial) { AddError(Error);return false; }
    ReadFade(DynamicMaterial,50.f,TEXT("Dynamic use enables 50 on the same parent's MID"));
    TestTrue(TEXT("Shared-parent static and dynamic requests get different instances"),StaticMaterial!=DynamicMaterial);
    const UMaterialInstanceDynamic* DynamicInstance = Cast<UMaterialInstanceDynamic>(DynamicMaterial);
    if (!TestNotNull(TEXT("Dynamic use creates a MID"), DynamicInstance)) return false;
    TestTrue(TEXT("Dynamic MID uses the same original parent"), DynamicInstance->Parent == Parent.Get());
    ReadFade(StaticMaterial,-1.f,TEXT("Dynamic request cannot change the static instance"));

    V3DMaterialOverrideUtils::ApplyOverrides(References,Config,0);
    Baked.MaterialId=1;Baked.Scalars.Add({TEXT("V3D.Internal.Family"),1.f});
    ReadFade(Owner->CreateMaterial(Baked,Textures,Config,Guard,Error),-1.f,TEXT("Family alone does not enable dynamic fade"));
    Baked.MaterialId=2;Baked.Scalars.Last().Value=2.f;
    Baked.Scalars.Add({TEXT("V3D.Internal.Dynamic"),1.f});
    ReadFade(Owner->CreateMaterial(Baked,Textures,Config,Guard,Error),50.f,TEXT("Baked dynamic Toon enables fade without an actor hint"));
    Baked.MaterialId=3;Baked.Scalars.Last().Value=0.f;
    ReadFade(Owner->CreateMaterial(Baked,Textures,Config,Guard,Error),-1.f,TEXT("Static Toon disables fade on the same Toon parent"));
    Baked.MaterialId=4;Baked.Scalars.Pop();
    V3DMaterialOverrideUtils::ApplyOverrides(References,Config,1);
    ReadFade(Owner->CreateMaterial(Baked,Textures,Config,Guard,Error),50.f,TEXT("Explicit dynamic request enables fade"));
    Config.ScalarParamsOverrides.Add(TEXT("FADEDISTANCE"),250.f);
    ReadFade(Owner->CreateMaterial(Baked,Textures,Config,Guard,Error),250.f,TEXT("Explicit MID scalar config can override the default policy"));
    float Unchanged=0;Parent->GetScalarParameterValue(FadeInfo,Unchanged);
    TestEqual(TEXT("Parent is never modified"),Unchanged,ParentFade);
    TestEqual(TEXT("Portable archived snapshot remains unchanged"),Baked.Scalars[0].Value,10000.f);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FV3DBakedMaterialFamiliesTest,
    "V3DSimulator.Streaming.Materials.OverrideFamilies",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FV3DBakedMaterialFamiliesTest::RunTest(const FString&)
{
    // Transient materials exercise the same LoadObject + shading-model path without modifying
    // project assets or compiling shader resources. Strong pointers isolate the test from GC.
    TStrongObjectPtr<UMaterial> Source(NewObject<UMaterial>());
    TStrongObjectPtr<UMaterial> Generic(NewObject<UMaterial>());
    TStrongObjectPtr<UMaterial> ClearCoat(NewObject<UMaterial>());
    TStrongObjectPtr<UMaterial> Sheen(NewObject<UMaterial>());
    TStrongObjectPtr<UMaterial> Transmission(NewObject<UMaterial>());
    TStrongObjectPtr<UMaterial> SpecularGlossiness(NewObject<UMaterial>());
    TStrongObjectPtr<UMaterial> Unlit(NewObject<UMaterial>());
    TStrongObjectPtr<UMaterial> Named(NewObject<UMaterial>());
    TStrongObjectPtr<UMaterial> Forced(NewObject<UMaterial>());
    TStrongObjectPtr<UMaterial> Palette(NewObject<UMaterial>());

    for (UMaterial* Parent : {Source.Get(), Generic.Get(), ClearCoat.Get(), Sheen.Get(), Transmission.Get(),
        SpecularGlossiness.Get(), Unlit.Get(), Named.Get(), Forced.Get(), Palette.Get()}) Parent->BlendMode = BLEND_Masked;
    FGWorldBakedMaterial Baked;
    Baked.Name = TEXT("AdvancedSurface");
    Baked.BaseMaterialPath = Source->GetPathName();
    Baked.MaterialType = static_cast<uint8>(EglTFRuntimeMaterialType::Opaque);
    FglTFRuntimeMaterialsConfig Config;
    Config.UberMaterialsOverrideMap.Add(EglTFRuntimeMaterialType::Opaque, Generic.Get());
    const auto Select = [&Baked, &Config]()
    {
        return WorldBakedModelAssetPrivate::SelectBaseMaterial(Baked, Config, nullptr);
    };

    Source->SetShadingModel(MSM_ClearCoat);
    TestTrue(TEXT("Clearcoat source survives a generic PBR override"), Select() == Source.Get());
    Config.ClearCoatOverrideMap.Add(EglTFRuntimeMaterialType::Opaque, ClearCoat.Get());
    TestTrue(TEXT("Real ClearCoat shading model selects its family map"), Select() == ClearCoat.Get());
    Source->SetShadingModel(MSM_DefaultLit);
    Baked.Scalars.Add({TEXT("clearcoatFactor"), 0.5f});
    TestTrue(TEXT("Active captured clearcoat survives a custom DefaultLit parent"), Select() == ClearCoat.Get());

    Config.SheenOverrideMap.Add(EglTFRuntimeMaterialType::Opaque, Sheen.Get());
    Baked.Vectors.Add({TEXT("sheenColorFactor"), FLinearColor(0.2f, 0.0f, 0.0f, 1.0f)});
    TestTrue(TEXT("Sheen takes precedence over clearcoat as in glTFRuntime"), Select() == Sheen.Get());
    Config.TransmissionOverrideMap.Add(EglTFRuntimeMaterialType::Opaque, Transmission.Get());
    Baked.Scalars.Add({TEXT("transmissionFactor"), 0.25f});
    TestTrue(TEXT("Transmission takes precedence over sheen and clearcoat"), Select() == Transmission.Get());
    Config.TransmissionOverrideMap.Empty();
    TestTrue(TEXT("Missing transmission override retains the source, without downgrading"), Select() == Source.Get());
    Config.TransmissionOverrideMap.Add(EglTFRuntimeMaterialType::Opaque, Transmission.Get());

    Baked.Scalars.Empty();
    Baked.Vectors.Empty();
    Source->SetShadingModel(MSM_Cloth);
    TestTrue(TEXT("Actual Cloth shading model selects the sheen map"), Select() == Sheen.Get());
    Source->SetShadingModel(MSM_ThinTranslucent);
    TestTrue(TEXT("Actual ThinTranslucent shading model selects transmission"), Select() == Transmission.Get());

    Source->SetShadingModel(MSM_DefaultLit);
    Config.SpecularGlossinessOverrideMap.Add(EglTFRuntimeMaterialType::Opaque, SpecularGlossiness.Get());
    Baked.Scalars.Add({TEXT("glossinessFactor"), 0.75f});
    Baked.Vectors.Add({TEXT("specularFactor"), FLinearColor::White});
    TestTrue(TEXT("Captured glTF specular/glossiness contract selects its own family"), Select() == SpecularGlossiness.Get());
    Baked.Scalars.Empty();
    Baked.Vectors.Empty();
    Baked.Scalars.Add({TEXT("clearcoatFactor"), 0.0f});
    TestTrue(TEXT("An unknown DefaultLit shader with neutral clearcoat keeps its exact parent"), Select() == Source.Get());
    Config.UnlitOverrideMap.Add(EglTFRuntimeMaterialType::Opaque, Unlit.Get());
    Baked.bUnlit = true;
    TestTrue(TEXT("Captured unlit materials keep the unlit override family"), Select() == Unlit.Get());
    Baked.bUnlit = false;

    Config.MaterialsOverrideByNameMap.Add(Baked.Name, Named.Get());
    Config.ForceMaterial = Forced.Get();
    TestTrue(TEXT("Explicit ForceMaterial retains precedence over a named override"), Select() == Forced.Get());
    Config.ForceMaterial = nullptr;
    TestTrue(TEXT("Named override retains precedence over automatic family selection"), Select() == Named.Get());

    // Palette shaders consume texture arrays rather than ordinary glTF texture parameters.
    Baked.Scalars.Add({TEXT("V3D_Terrain"), 1.0f});
    Config.MaterialsOverrideByNameMap.Add(TEXT("V3D.TerrainPalette"), Palette.Get());
    Config.ForceMaterial = Forced.Get();
    TestTrue(TEXT("Authored palette name remains the first terrain override"), Select() == Named.Get());
    Config.MaterialsOverrideByNameMap.Remove(Baked.Name);
    TestTrue(TEXT("Palette override is preserved ahead of ForceMaterial and generic PBR"), Select() == Palette.Get());

    Baked.Scalars.Empty();
    Config.ForceMaterial = nullptr;
    Baked.BaseMaterialPath = TEXT("/glTFRuntime/M_glTFRuntimeBase.M_glTFRuntimeBase");
    TestTrue(TEXT("Ordinary glTF metallic/roughness still accepts the generic override"), Select() == Generic.Get());
    Config.MetallicRoughnessOverrideMap.Add(EglTFRuntimeMaterialType::Opaque, Named.Get());
    TestTrue(TEXT("An explicit metallic/roughness map precedes the generic fallback"), Select() == Named.Get());
    Baked.MaterialType = static_cast<uint8>(EglTFRuntimeMaterialType::TwoSidedTranslucent);
    Generic->BlendMode = BLEND_Translucent; Generic->TwoSided = true;
    Config.UberMaterialsOverrideMap.Add(EglTFRuntimeMaterialType::TwoSidedTranslucent, Generic.Get());
    TestTrue(TEXT("glTF sidedness survives capture and family selection"), Select() == Generic.Get());
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FV3DBakedMaterialFamilySignatureTest,
    "V3DSimulator.Streaming.Materials.FamilyCacheSignature",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FV3DBakedMaterialFamilySignatureTest::RunTest(const FString&)
{
    TStrongObjectPtr<UMaterial> First(NewObject<UMaterial>());
    TStrongObjectPtr<UMaterial> Second(NewObject<UMaterial>());
    const FglTFRuntimeMaterialsConfig Empty;
    const uint32 EmptySignature = WorldBakedModelAssetPrivate::BuildMaterialConfigSignature(Empty);
    using FOverrideMap = TMap<EglTFRuntimeMaterialType, UMaterialInterface*>;
    const auto CheckMap = [this, &First, &Second, EmptySignature](
        const TCHAR* Name, FOverrideMap FglTFRuntimeMaterialsConfig::* Map)
    {
        FglTFRuntimeMaterialsConfig Config;
        (Config.*Map).Add(EglTFRuntimeMaterialType::Opaque, First.Get());
        const uint32 FirstSignature = WorldBakedModelAssetPrivate::BuildMaterialConfigSignature(Config);
        TestTrue(FString::Printf(TEXT("%s participates in the material cache key"), Name), FirstSignature != EmptySignature);
        (Config.*Map).Add(EglTFRuntimeMaterialType::Opaque, Second.Get());
        TestTrue(FString::Printf(TEXT("Changing %s invalidates cached materials"), Name),
            FirstSignature != WorldBakedModelAssetPrivate::BuildMaterialConfigSignature(Config));
    };
    CheckMap(TEXT("Uber"), &FglTFRuntimeMaterialsConfig::UberMaterialsOverrideMap);
    CheckMap(TEXT("Unlit"), &FglTFRuntimeMaterialsConfig::UnlitOverrideMap);
    CheckMap(TEXT("MetallicRoughness"), &FglTFRuntimeMaterialsConfig::MetallicRoughnessOverrideMap);
    CheckMap(TEXT("SpecularGlossiness"), &FglTFRuntimeMaterialsConfig::SpecularGlossinessOverrideMap);
    CheckMap(TEXT("ClearCoat"), &FglTFRuntimeMaterialsConfig::ClearCoatOverrideMap);
    CheckMap(TEXT("Sheen"), &FglTFRuntimeMaterialsConfig::SheenOverrideMap);
    CheckMap(TEXT("Transmission"), &FglTFRuntimeMaterialsConfig::TransmissionOverrideMap);
    FglTFRuntimeMaterialsConfig GenericConfig, ClearCoatConfig;
    GenericConfig.UberMaterialsOverrideMap.Add(EglTFRuntimeMaterialType::Opaque, First.Get());
    ClearCoatConfig.ClearCoatOverrideMap.Add(EglTFRuntimeMaterialType::Opaque, First.Get());
    TestTrue(TEXT("Moving an override between families also invalidates cached materials"),
        WorldBakedModelAssetPrivate::BuildMaterialConfigSignature(GenericConfig)
            != WorldBakedModelAssetPrivate::BuildMaterialConfigSignature(ClearCoatConfig));
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FV3DBakedRequestReferencesTest,
    "V3DSimulator.Streaming.Memory.RequestReferences",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FV3DBakedRequestReferencesTest::RunTest(const FString&)
{
    // This test performs full GC; run in an idle editor alongside the admission/shutdown tests.
    TStrongObjectPtr<UWorldBakedModelAsset> Asset(NewObject<UWorldBakedModelAsset>());
    FglTFRuntimeStaticMeshConfig StaticConfig;
    StaticConfig.Outer = NewObject<UObject>();
    StaticConfig.MaterialsConfig.ForceMaterial = NewObject<UMaterialInstanceDynamic>();
    const TWeakObjectPtr<UObject> Outer(StaticConfig.Outer);
    const TWeakObjectPtr<UMaterialInterface> Override(StaticConfig.MaterialsConfig.ForceMaterial);
    const uint64 StaticId = Asset->RetainRequestConfig(StaticConfig);
    StaticConfig.Outer = nullptr;
    StaticConfig.MaterialsConfig.ForceMaterial = nullptr;
    FglTFRuntimeSkeletalMeshConfig SkeletalConfig;
    SkeletalConfig.Skeleton = NewObject<USkeleton>();
    const TWeakObjectPtr<USkeleton> Skeleton(SkeletalConfig.Skeleton);
    const uint64 SkeletalId = Asset->RetainRequestConfig(SkeletalConfig);
    SkeletalConfig.Skeleton = nullptr;
    CollectGarbage(RF_NoFlags);
    TestTrue(TEXT("Admission wait retains outer"), Outer.IsValid());
    TestTrue(TEXT("Admission wait retains material overrides"), Override.IsValid());
    TestTrue(TEXT("Admission wait retains skeleton"), Skeleton.IsValid());
    Asset->ReleaseReadReferences(StaticId);
    CollectGarbage(RF_NoFlags);
    TestFalse(TEXT("Completed request releases outer"), Outer.IsValid());
    TestFalse(TEXT("Completed request releases overrides"), Override.IsValid());
    TestTrue(TEXT("Another request remains pinned"), Skeleton.IsValid());
    Asset->ReleaseReadReferences(SkeletalId);
    CollectGarbage(RF_NoFlags);
    TestFalse(TEXT("Completed skeletal request releases skeleton"), Skeleton.IsValid());

    constexpr int32 Limit = 512;
    const auto TextureKey = [](const int32 Id) { return (uint64(uint32(Id)) << 32) | uint64(512); };
    TWeakObjectPtr<UTexture2D> Used(NewObject<UTexture2D>());
    TWeakObjectPtr<UTexture2D> Unrelated(NewObject<UTexture2D>());
    Asset->WeakTextureCache.Add(TextureKey(11), Used);
    Asset->WeakTextureCache.Add(TextureKey(22), Unrelated);
    Asset->MeshMaterialDependencies.Add(7, TArray<int32>{3});
    Asset->MaterialTextureDependencies.Add(3, TArray<int32>{11});
    Asset->MaterialTextureDependencies.Add(4, TArray<int32>{22});
    uint64 ReadId = 0;
    {
        FWorldBakedBuildReferenceGuard Guard;
        TSet<int32> TextureIds, MaterialIds;
        Asset->CollectCachedDependencies({7}, StaticConfig.MaterialsConfig,
            TextureIds, MaterialIds, Guard, Limit);
        TestEqual(TEXT("Only requested texture is skipped by I/O"), TextureIds.Num(), 1);
        TestTrue(TEXT("Requested dependency is retained"), TextureIds.Contains(11));
        TestFalse(TEXT("Unrelated cached dependency is excluded"), TextureIds.Contains(22));
        ReadId = Asset->RetainReadReferences(Guard);
    }
    CollectGarbage(RF_NoFlags);
    TestTrue(TEXT("Skipped texture survives while read is pending"), Used.IsValid());
    TestFalse(TEXT("Overlapping reads cannot retain unrelated textures"), Unrelated.IsValid());
    Asset->ReleaseReadReferences(ReadId);
    CollectGarbage(RF_NoFlags);
    TestFalse(TEXT("Texture pin ends with its own read"), Used.IsValid());

    Asset->Manifest = MakeShared<FGWorldModelManifest, ESPMode::ThreadSafe>();
    FGWorldArchiveRange Small, Large;
    Small.UncompressedSize = 1024 * 1024;
    Large.UncompressedSize = 512ull * 1024 * 1024;
    Asset->Manifest->MeshRanges.Add(7, FGWorldArchiveRange());
    Asset->Manifest->MaterialRanges.Add(3, FGWorldArchiveRange());
    Asset->Manifest->TextureRanges.Add(11, Small);
    Asset->Manifest->TextureRanges.Add(22, Large);
    const uint32 Signature = WorldBakedModelAssetPrivate::BuildMaterialConfigSignature(StaticConfig.MaterialsConfig);
    TestTrue(TEXT("Known mesh budget excludes unrelated 512 MiB texture"),
        Asset->EstimateLoadBytes({7}, true, INDEX_NONE, Limit, Signature) < 8ll * 1024 * 1024);
    TestTrue(TEXT("Unknown mesh keeps conservative budget until decoded"),
        Asset->EstimateLoadBytes({8}, true, INDEX_NONE, Limit, Signature) >= 512ll * 1024 * 1024);
    TestEqual(TEXT("All temporary request pins released"), Asset->PendingReadReferences.Num(), 0);
    return true;
}
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FV3DBakedDependencyCompletionTest,
    "V3DSimulator.Streaming.Memory.DependencyCoalescing",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FV3DBakedDependencyCompletionTest::RunTest(const FString&)
{
    TestEqual(TEXT("Equivalent mesh dependency sets share a cold probe"),
        WorldBakedModelAssetPrivate::BuildDependencyReadKey({7, 2, 7}),
        WorldBakedModelAssetPrivate::BuildDependencyReadKey({2, 7}));
    TestTrue(TEXT("Different dependency sets cannot coalesce"),
        WorldBakedModelAssetPrivate::BuildDependencyReadKey({2, 7})
            != WorldBakedModelAssetPrivate::BuildDependencyReadKey({2, 8}));

    FWorldBakedDependencyReadState State;
    int32 Completions = 0;
    int32 Successes = 0;
    TSharedPtr<int32> NativePayload = MakeShared<int32>(1);
    const TWeakPtr<int32> WeakPayload = NativePayload;
    State.Waiters.Add([&State, &Completions, &Successes, NativePayload](const bool bReady)
    {
        ++Completions;
        if (bReady) ++Successes;
        State.Complete(false); // Reentrant cancellation cannot complete another waiter twice.
    });
    State.Waiters.Add([&Completions, &Successes](const bool bReady)
    {
        ++Completions;
        if (bReady) ++Successes;
    });
    NativePayload.Reset();
    State.Complete(true);
    State.Complete(false);
    TestEqual(TEXT("Every joined request receives one terminal result"), Completions, 2);
    TestEqual(TEXT("All waiters receive the same completed result"), Successes, 2);
    TestTrue(TEXT("Completion releases native captures immediately"), !WeakPayload.IsValid());
    TestEqual(TEXT("Completed coalesced state retains no callback storage"), State.Waiters.Num(), 0);

    TStrongObjectPtr<UWorldGeneratedStaticMeshContext> Context(NewObject<UWorldGeneratedStaticMeshContext>());
    Context->Initialize(nullptr);
    TestTrue(TEXT("New request context permits admission"),
        WorldBakedModelAssetPrivate::IsRequestOuterUsable(Context.Get()));
    const auto Token = Context->GetBuildCancellationToken();
    Context->CancelBuild();
    TestFalse(TEXT("Cancelled live context cannot submit late pixel work"),
        WorldBakedModelAssetPrivate::IsRequestOuterUsable(Context.Get()));
    TestTrue(TEXT("Detached worker token observes cancellation"), Token.IsValid() && Token->GetValue() != 0);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FV3DTerrainRuntimeBindingsTest,
    "V3DSimulator.Streaming.Terrain.RuntimeArrayBindings",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FV3DTerrainRuntimeBindingsTest::RunTest(const FString&)
{
    if (!FApp::CanEverRender())
    {
        AddInfo(TEXT("Runtime array resource test requires an editor with a renderer."));
        return true;
    }
    TStrongObjectPtr<UWorldBakedModelAsset> Owner(NewObject<UWorldBakedModelAsset>());
    FWorldBakedBuildReferenceGuard Guard;
    Guard.Add(Owner.Get());
    FGWorldBakedMaterial Palette;
    Palette.MaterialId = 0;
    Palette.Name = TEXT("V3D.TerrainPalette");
    Palette.BaseMaterialPath = V3DTerrain::ResolveMaterialPath(nullptr);
    Palette.Scalars.Add({TEXT("V3D_Terrain"), 1.0f});
    const TCHAR* Names[] = {TEXT("V3D_BaseColorArray"), TEXT("V3D_NormalArray"),
        TEXT("V3D_ORMArray"), TEXT("V3D_EmissiveArray")};
    TMap<int32, UTexture*> Textures;
    FString Error;
    for (int32 Id = 0; Id < 4; ++Id)
    {
        FGWorldBakedTexture Baked;
        Baked.TextureId = Id;
        Baked.Name = Names[Id];
        Baked.SizeX = Baked.SizeY = 2;
        Baked.NumLayers = 4;
        Baked.bTextureArray = true;
        Baked.PixelFormat = PF_B8G8R8A8;
        Baked.bSRGB = Id == 0 || Id == 3;
        Baked.Filter = TF_Trilinear;
        for (int32 Size = 2; Size > 0; Size >>= 1)
        {
            auto& Mip = Baked.Mips.AddDefaulted_GetRef();
            Mip.SizeX = Mip.SizeY = Size;
            Mip.SizeZ = 4;
            Mip.Bytes.Init(uint8(64 + Id * 32), Size * Size * 4 * 4);
        }
        UTexture2DArray* Texture = Cast<UTexture2DArray>(Owner->CreateTexture(Baked, Guard, Error, 2));
        if (!TestNotNull(TEXT("Raw palette array creates an engine resource"), Texture))
        { AddError(Error); return false; }
        TestEqual(TEXT("All palette layers survive resource creation"), Texture->GetArraySize(), 4);
        TestTrue(TEXT("Palette uses the ordinary raw pixel layout"), Texture->bNotOfflineProcessed != 0);
        Textures.Add(Id, Texture);
        Palette.Textures.Add({Names[Id], Id});
    }
    FglTFRuntimeMaterialsConfig Config;
    UMaterialInterface* Material = Owner->CreateMaterial(Palette, Textures, Config, Guard, Error);
    if (!TestNotNull(TEXT("Palette material accepts runtime arrays and HISM usage"), Material))
    { AddError(Error); return false; }
    TestTrue(TEXT("Palette has the instanced-static-mesh shader permutation"),
        Material->CheckMaterialUsage(MATUSAGE_InstancedStaticMeshes));
    for (int32 Id = 0; Id < 4; ++Id)
    {
        UTexture* Bound = nullptr;
        TestTrue(TEXT("MID keeps the decoded array, rather than the template texture"),
            Material->GetTextureParameterValue(FMaterialParameterInfo(FName(Names[Id])), Bound)
                && Bound == Textures.FindChecked(Id));
    }
    return true;
}

#endif

#if WITH_DEV_AUTOMATION_TESTS
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FV3DShaderFamilySelectionTest, "V3DRuntime.Materials.FamilyAndAlphaSelection",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FV3DShaderFamilySelectionTest::RunTest(const FString&)
{
    using namespace WorldBakedModelAssetPrivate;
    FV3DMaterialSoftAssetReferences Soft; Soft.ReservedMaterials.Reset();
    TSoftObjectPtr<UMaterialInterface>* Slots[] = {&Soft.MI_Opaque, &Soft.MI_Opaque, &Soft.MI_Translucent,
        &Soft.MI_Toon, &Soft.MI_OpaqueTwoSided, &Soft.MI_OpaqueTwoSided, &Soft.MI_TranslucentTwoSided, &Soft.MI_ToonTwoSided};
    TArray<TStrongObjectPtr<UMaterial>> Parents;
    for (int32 Slot = 0; Slot < 8; ++Slot)
    {
        Parents.Emplace(NewObject<UMaterial>());
        Parents.Last()->BlendMode = Slot % 4 == 2 ? BLEND_Translucent : BLEND_Masked;
        Parents.Last()->TwoSided = Slot >= 4;
        if (Slot != 1 && Slot != 5) *Slots[Slot] = Parents.Last().Get();
    }
    Soft.ReservedMaterials.Add(TEXT("glass"), Parents[6].Get()); Soft.ReservedMaterials.Add(TEXT("tinted_glass"), Parents[2].Get());
    Soft.ReservedMaterials.Add(TEXT(" Water "), Parents[6].Get());
    FV3DMaterialAssetReferences References; TArray<FString> Failures;
    TestTrue(TEXT("Resident sided parents resolve"), Soft.Resolve(References, Failures, false));
    TestTrue(TEXT("No slot errors"), Failures.IsEmpty());
    FglTFRuntimeMaterialsConfig Config; V3DMaterialOverrideUtils::ApplyOverrides(References, Config);
    FGWorldBakedMaterial Baked; Baked.Name = TEXT("test");
    for (int32 Family = 0; Family < 3; ++Family)
        for (uint8 Source = 0; Source < 6; ++Source)
            for (int32 Mode : {0, 1, 3, 5})
            {
                Baked.MaterialType = Source;
                Baked.Scalars = {{TEXT("V3D.Internal.Family"), float(Family)}, {TEXT("V3D.Internal.Mode"), float(Mode)}};
                const int32 Alpha = Mode == 3 ? 2 : Mode ? 0 : Source == 1 || Source == 3 ? 2 : 0;
                const int32 Slot = (Family == 2 ? 3 : Alpha) + (Source == 2 || Source == 3 || Source == 5 ? 4 : 0);
                auto* Parent = SelectBaseMaterial(Baked, Config, nullptr);
                TestTrue(TEXT("Every mode/family preserves sides and uses Masked for Opaque"), Parent == Parents[Slot].Get());
            }
    Baked.MaterialType = 0; Baked.Scalars.Empty();
    Baked.Name = TEXT("GLASS.032");
    TestTrue(TEXT("Reserved glass precedes Opaque even in an old archive"), SelectBaseMaterial(Baked, Config, nullptr) == Parents[6].Get());
    Baked.Name = TEXT("tinted_glass");
    TestTrue(TEXT("Tinted glass restored"), SelectBaseMaterial(Baked, Config, nullptr) == Parents[2].Get());
    Baked.Name = TEXT("water");
    TestTrue(TEXT("Additional reserved names normalize deterministically"), SelectBaseMaterial(Baked, Config, nullptr) == Parents[6].Get());
    Baked.Name = TEXT("glass_opaque");
    TestTrue(TEXT("Ordinary names do not match glass substrings"), SelectBaseMaterial(Baked, Config, nullptr) == Parents[0].Get());
    References.MI_Translucent = nullptr; Baked.MaterialType = 1;
    V3DMaterialOverrideUtils::ApplyOverrides(References, Config);
    TestTrue(TEXT("Missing Translucent uses Opaque, keeps mesh alive"), SelectBaseMaterial(Baked, Config, nullptr) == Parents[0].Get());
    References.MI_TranslucentTwoSided = Parents[0].Get(); Baked.MaterialType = 3;
    V3DMaterialOverrideUtils::ApplyOverrides(References, Config);
    TestTrue(TEXT("Wrong sided/blend parent uses sided Opaque fallback"), SelectBaseMaterial(Baked, Config, nullptr) == Parents[4].Get());
    References.ReservedMaterials[TEXT("glass")] = nullptr; Baked.Name = TEXT("glass");
    V3DMaterialOverrideUtils::ApplyOverrides(References, Config);
    TestTrue(TEXT("Invalid reserved parent also preserves geometry"), SelectBaseMaterial(Baked, Config, nullptr) == Parents[4].Get());
    const uint64 Before = BuildMaterialCacheKey(0, Config);
    References.ReservedMaterials[TEXT("glass")] = Parents[6].Get();
    V3DMaterialOverrideUtils::ApplyOverrides(References, Config, 1);
    TestTrue(TEXT("Reserved parent and fade policy invalidate material cache"), BuildMaterialCacheKey(0, Config) != Before);
    References.ReservedMaterials.Empty(); V3DMaterialOverrideUtils::ApplyOverrides(References, Config);
    TestFalse(TEXT("Reusing a request removes stale reserved names"), Config.MaterialsOverrideByNameMap.Contains(TEXT("V3D.Reserved.glass")));
    TestFalse(TEXT("Reusing a request removes stale fade policy"), Config.MaterialsOverrideByNameMap.Contains(TEXT("V3D.DefaultFamily.1")));
    return true;
}
#endif

void UWorldBakedModelAsset::GetAnimationIds(TArray<int32>& OutIds) const
{
    OutIds.Reset();
    if (Manifest.IsValid()) Manifest->AnimationRanges.GetKeys(OutIds);
    OutIds.Sort();
}
bool UWorldBakedModelAsset::ReadAnimation(int32 AnimationId, v3d::animation& OutClip, FString& OutError) const
{
    const FGWorldArchiveRange* Range=Manifest.IsValid()?Manifest->AnimationRanges.Find(AnimationId):nullptr;
    if (!Reader.IsValid() || !Range) { OutError=TEXT("Model animation is unavailable");return false; }
    if (!Reader->ReadAnimationRange(*Range,OutClip,OutError)) return false;
    if (OutClip.animation_id!=AnimationId || !Manifest->SkinRanges.Contains(OutClip.skin_index))
    { OutClip={};OutError=TEXT("Animation identity or skin does not match its manifest");return false; }
    return true;
}

bool UWorldBakedModelAsset::PrepareAnimationRead(int32 Id,
    TSharedPtr<FGWorldArchiveReader, ESPMode::ThreadSafe>& OutReader, FGWorldArchiveRange& OutRange) const
{
    const auto* Range=Manifest.IsValid()?Manifest->AnimationRanges.Find(Id):nullptr;
    if (!Reader.IsValid() || !Range) return false;
    OutReader=Reader;OutRange=*Range;return true;
}
