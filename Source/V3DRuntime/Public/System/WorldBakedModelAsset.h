// Copyright © 2026 BxKangKi. Licensed under the MIT License.

/**
 * @file WorldBakedModelAsset.h
 * Role: Defines this source unit's responsibility within V3DSimulator.
 * Key responsibilities: Implements the behavior exposed by this source unit's public API.
 * Declares interface, lifetime, and data-ownership contracts; see the matching implementation for behavior.
 */

#pragma once

#include "CoreMinimal.h"
#include "HAL/ThreadSafeCounter.h"
#include "glTFRuntimeAsset.h"
#include "System/WorldArchive.h"
#include "WorldBakedModelAsset.generated.h"

struct FWorldBakedBuildReferenceGuard;
struct FWorldBakedMaterialAttachment;
struct FWorldBakedDependencyReadState;
class UWorldBakedModelAsset;
namespace V3DTerrain { struct FTerrainWeightMesh; }

using FGWorldBakedStaticMeshNativeCallback = TFunction<void(UStaticMesh*)>;
using FGWorldBakedSkeletalMeshNativeCallback = TFunction<void(USkeletalMesh*)>;

/**
 * One independent glTFRuntime finalization request. Keeping callback state per request allows a
 * single baked-model facade to finalize several already-decoded meshes concurrently instead of
 * serializing every mesh behind one ActiveAsyncTicket.
 */
UCLASS(Transient)
class V3DRUNTIME_API UWorldBakedMeshFinalizeRequest final : public UObject
{
    GENERATED_BODY()

public:
    void InitializeStatic(
        UWorldBakedModelAsset* InOwner,
        UglTFRuntimeAsset* InBuilder,
        FString InSourceReference,
        FGWorldBakedStaticMeshNativeCallback InCallback,
        const TArray<int32>& InMeshIndices = TArray<int32>());
    void InitializeSkeletal(
        UWorldBakedModelAsset* InOwner,
        UglTFRuntimeAsset* InBuilder,
        FString InSourceReference,
        FGWorldBakedSkeletalMeshNativeCallback InCallback);
    void BeginStatic(
        uint64 InTicket,
        TArray<FglTFRuntimeMeshLOD>&& LODs,
        const FglTFRuntimeStaticMeshConfig& Config);
    void BeginSkeletal(
        uint64 InTicket,
        TArray<FglTFRuntimeMeshLOD>&& LODs,
        const FglTFRuntimeSkeletalMeshConfig& Config);
    void RejectBeforeStart(const FString& Reason);

private:
    UPROPERTY(Transient)
    TObjectPtr<UWorldBakedModelAsset> Owner = nullptr;

    UPROPERTY(Transient)
    TObjectPtr<UglTFRuntimeAsset> Builder = nullptr;

    uint64 Ticket = 0;
    FString SourceReference;
    TArray<int32> DiagnosticMeshIndices;
    TSharedPtr<V3DTerrain::FTerrainWeightMesh> PendingTerrainWeights;
    FGWorldBakedStaticMeshNativeCallback StaticCallback;
    FGWorldBakedSkeletalMeshNativeCallback SkeletalCallback;

    void FailStarted(const FString& Reason);
    void Cleanup();

    UFUNCTION()
    void HandleStaticMeshFinalized(UStaticMesh* StaticMesh);

    UFUNCTION()
    void HandleSkeletalMeshFinalized(USkeletalMesh* SkeletalMesh);
};

USTRUCT()
struct V3DRUNTIME_API FGWorldBakedAsyncBuildReferences
{
    GENERATED_BODY()

    UPROPERTY(Transient)
    TObjectPtr<UglTFRuntimeAsset> Builder = nullptr;

    UPROPERTY(Transient)
    TArray<TObjectPtr<UObject>> References;
};

/** Request-scoped pins; config references also survive admission/native queue waits. */
USTRUCT()
struct V3DRUNTIME_API FGWorldBakedReadReferences
{
    GENERATED_BODY()
    uint64 Id = 0;
    UPROPERTY(Transient)
    TArray<TObjectPtr<UObject>> References;

    UPROPERTY(Transient)
    FglTFRuntimeStaticMeshConfig StaticConfig;

    UPROPERTY(Transient)
    FglTFRuntimeSkeletalMeshConfig SkeletalConfig;
};

/**
 * Runtime facade over one baked model.
 *
 * It deliberately owns no GLB bytes and never calls LoadFromData/LoadFromFilename. The small node
 * and range tables stay resident; decoded mesh/material/texture .dat members are loaded only for a
 * requested mesh and discarded after Unreal's render objects have copied/retained their data.
 */
UCLASS(Transient)
class V3DRUNTIME_API UWorldBakedModelAsset final : public UObject
{
    GENERATED_BODY()

public:
    bool Initialize(const FGuid& ModelId, const FString& ModelReference,
        const TSharedPtr<FGWorldArchiveReader, ESPMode::ThreadSafe>& Archive, FString& OutError);

    /**
     * Initializes the runtime facade from tables that were already range-read on a worker thread.
     * This is the fast world-streaming path: no archive I/O is allowed here, so the game thread
     * only publishes the immutable tables and creates the lightweight node view.
     */
    bool InitializePrepared(
        const FGuid& InUUID,
        const FString& InReference,
        const TSharedPtr<FGWorldArchiveReader, ESPMode::ThreadSafe>& InReader,
        FGWorldModelMetadata&& Metadata,
        FGWorldModelManifest&& InManifest,
        FString& OutError);

    const TArray<FglTFRuntimeNode>& GetNodes() const { return Nodes; }
    int32 GetNumMeshes() const { return Manifest.IsValid() ? Manifest->MeshRanges.Num() : 0; }
    bool HasMesh(int32 MeshIndex) const
    {
        return Manifest.IsValid() && Manifest->MeshRanges.Contains(MeshIndex);
    }
    void GetMeshIndices(TArray<int32>& OutMeshIds) const
    {
        OutMeshIds.Reset();
        if (Manifest.IsValid())
        {
            Manifest->MeshRanges.GetKeys(OutMeshIds);
            OutMeshIds.Sort();
        }
    }
    void GetSkinIndices(TArray<int32>& OutSkinIds) const
    {
        OutSkinIds.Reset();
        if (Manifest.IsValid())
        {
            Manifest->SkinRanges.GetKeys(OutSkinIds);
            OutSkinIds.Sort();
        }
    }
    FString GetMeshName(int32 MeshIndex) const;
    void GetAnimationIds(TArray<int32>& OutIds) const;
    bool PrepareAnimationRead(int32 Id, TSharedPtr<FGWorldArchiveReader, ESPMode::ThreadSafe>& OutReader,
        FGWorldArchiveRange& OutRange) const;
    bool ReadAnimation(int32 AnimationId, v3d::animation& OutClip, FString& OutError) const;
    bool HasSkin(int32 SkinIndex) const
    {
        return Manifest.IsValid() && Manifest->SkinRanges.Contains(SkinIndex);
    }

    UStaticMesh* LoadStaticMesh(
        int32 MeshIndex,
        const FglTFRuntimeStaticMeshConfig& Config,
        FString* OutError = nullptr);
    UStaticMesh* LoadStaticMeshLODs(
        const TArray<int32>& MeshIndices,
        const FglTFRuntimeStaticMeshConfig& Config,
        FString* OutError = nullptr);
    void LoadStaticMeshAsync(
        int32 MeshIndex,
        const FglTFRuntimeStaticMeshAsync& Callback,
        const FglTFRuntimeStaticMeshConfig& Config);
    void LoadStaticMeshLODsAsync(
        const TArray<int32>& MeshIndices,
        const FglTFRuntimeStaticMeshAsync& Callback,
        const FglTFRuntimeStaticMeshConfig& Config);
    /** Native async overloads allow callers to retain request context such as mesh index. */
    void LoadStaticMeshAsyncNative(
        int32 MeshIndex,
        FGWorldBakedStaticMeshNativeCallback Callback,
        const FglTFRuntimeStaticMeshConfig& Config);
    void LoadStaticMeshLODsAsyncNative(
        const TArray<int32>& MeshIndices,
        FGWorldBakedStaticMeshNativeCallback Callback,
        const FglTFRuntimeStaticMeshConfig& Config);

    USkeletalMesh* LoadSkeletalMesh(
        int32 MeshIndex,
        int32 SkinIndex,
        const FglTFRuntimeSkeletalMeshConfig& Config,
        FString* OutError = nullptr);
    void LoadSkeletalMeshAsync(
        int32 MeshIndex,
        int32 SkinIndex,
        const FglTFRuntimeSkeletalMeshAsync& Callback,
        const FglTFRuntimeSkeletalMeshConfig& Config);
    void LoadSkeletalMeshAsyncNative(
        int32 MeshIndex,
        int32 SkinIndex,
        FGWorldBakedSkeletalMeshNativeCallback Callback,
        const FglTFRuntimeSkeletalMeshConfig& Config,
        TSharedPtr<FThreadSafeCounter, ESPMode::ThreadSafe> Cancellation = nullptr);
    void LoadSkeletalMeshAsyncNative(
        const TArray<int32>& MeshIndices,
        int32 SkinIndex,
        FGWorldBakedSkeletalMeshNativeCallback Callback,
        const FglTFRuntimeSkeletalMeshConfig& Config,
        TSharedPtr<FThreadSafeCounter, ESPMode::ThreadSafe> Cancellation = nullptr);

private:
    friend class UWorldBakedMeshFinalizeRequest;
    friend class FV3DBakedRequestReferencesTest;
    friend class FV3DTerrainRuntimeBindingsTest;
    friend class FV3DBakedFadeDistancePolicyTest;
    friend class FV3DBakedMaterialAttachmentSlicesTest;
    friend struct FWorldBakedMaterialAttachment;

    FGuid UUID;
    FString Reference;
    TSharedPtr<FGWorldArchiveReader, ESPMode::ThreadSafe> Reader;
    /** Shared because every async range request must retain the table without copying all rows. */
    TSharedPtr<FGWorldModelManifest, ESPMode::ThreadSafe> Manifest;

    /** Reflected storage keeps the node view attached to this facade for Blueprint/native users. */
    UPROPERTY(Transient)
    TArray<FglTFRuntimeNode> Nodes;

    // Weak-only reuse: unloading the last mesh/material permits normal GC immediately.
    TMap<uint64, TWeakObjectPtr<UTexture>> WeakTextureCache;
    TMap<uint64, TWeakObjectPtr<UMaterialInterface>> WeakMaterialCache;
    // Learned from verified archive members. No mesh/pixel arrays or UObject references here.
    TMap<int32, TArray<int32>> MeshMaterialDependencies;
    TMap<int32, TArray<int32>> MaterialTextureDependencies;
    // Coalesce cold dependency probes before geometry/pixel memory admission.
    TMap<FString, TSharedPtr<FWorldBakedDependencyReadState, ESPMode::ThreadSafe>> PendingDependencyReads;
    UPROPERTY(Transient)
    TArray<FGWorldBakedReadReferences> PendingReadReferences;
    uint64 NextReadId = 1;

    uint64 RetainReadReferences(const FWorldBakedBuildReferenceGuard& Guard);
    uint64 RetainRequestConfig(const FglTFRuntimeStaticMeshConfig& Config);
    uint64 RetainRequestConfig(const FglTFRuntimeSkeletalMeshConfig& Config);
    void ReleaseReadReferences(uint64 Id);
    int64 EstimateLoadBytes(const TArray<int32>& MeshIndices, bool bMaterials, int32 SkinIndex,
        int32 TextureLimit, uint32 MaterialSignature) const;
    void RememberDependencies(const FGWorldBakedAssetBundle& Bundle);
    void PrepareDependenciesAsync(const TArray<int32>& MeshIndices, TFunction<void(bool)> Completion);
    void LoadStaticMeshLODsAdmitted(const TArray<int32>& MeshIndices,
        FGWorldBakedStaticMeshNativeCallback Callback, const FglTFRuntimeStaticMeshConfig& Config);
    void LoadSkeletalMeshAdmitted(const TArray<int32>& MeshIndices, int32 SkinIndex,
        FGWorldBakedSkeletalMeshNativeCallback Callback, const FglTFRuntimeSkeletalMeshConfig& Config,
        TSharedPtr<FThreadSafeCounter, ESPMode::ThreadSafe> Cancellation);

    /**
     * Pending/active decoded-data finalizers. Archive I/O and RuntimeLOD conversion are completed
     * before these entries reach glTFRuntime; only UObject resource attachment and the plugin's
     * asynchronous finalizer cross the game thread. Strong reflected references keep transient
     * MIDs/textures/builders alive while the bounded native queue is waiting.
     */
    UPROPERTY(Transient)
    TArray<FGWorldBakedAsyncBuildReferences> AsyncBuildReferences;

    /** Independent request UObjects remove the former one-finalizer-per-facade bottleneck. */
    UPROPERTY(Transient)
    TArray<TObjectPtr<UWorldBakedMeshFinalizeRequest>> ActiveFinalizeRequests;

    /**
     * Weak completed-mesh cache plus in-flight coalescing for render-only world geometry. Static
     * actors use this facade as Outer when collision/CPU access are disabled, so identical LOD
     * requests across chunks build once and all waiters receive the same immutable UStaticMesh.
     * Weak storage preserves normal streaming GC when no component references the mesh anymore.
     */
    TMap<FString, TWeakObjectPtr<UStaticMesh>> SharedRenderMeshCache;
    TMap<FString, TArray<FGWorldBakedStaticMeshNativeCallback>> PendingSharedRenderMeshBuilds;

    bool TryBeginSharedRenderMeshRequest(
        const TArray<int32>& MeshIndices,
        const FglTFRuntimeStaticMeshConfig& Config,
        FGWorldBakedStaticMeshNativeCallback& InOutCallback,
        FString& OutCacheKey);
    void CompleteSharedRenderMeshRequest(const FString& CacheKey, UStaticMesh* Mesh);

    bool BuildRuntimeLODs(
        FGWorldBakedAssetBundle& Bundle,
        const FglTFRuntimeMaterialsConfig& MaterialsConfig,
        int32 SkinIndex,
        FWorldBakedBuildReferenceGuard& ReferenceGuard,
        TArray<FglTFRuntimeMeshLOD>& OutLODs,
        FString& OutError);
    bool AttachRuntimeMaterials(
        FGWorldBakedAssetBundle& Bundle,
        const FglTFRuntimeMaterialsConfig& MaterialsConfig,
        const TArray<TArray<int32>>& MaterialIds,
        FWorldBakedBuildReferenceGuard& ReferenceGuard,
        TArray<FglTFRuntimeMeshLOD>& InOutLODs,
        FString& OutError);
    void QueueStaticRuntimeLODFinalizer(
        TArray<FglTFRuntimeMeshLOD>&& LODs,
        const FglTFRuntimeStaticMeshConfig& Config,
        FGWorldBakedStaticMeshNativeCallback Callback,
        const FString& SourceReference,
        const FWorldBakedBuildReferenceGuard& ReferenceGuard,
        const TArray<int32>& MeshIndices);
    void QueueSkeletalRuntimeLODFinalizer(
        TArray<FglTFRuntimeMeshLOD>&& LODs,
        const FglTFRuntimeSkeletalMeshConfig& Config,
        FGWorldBakedSkeletalMeshNativeCallback Callback,
        const FString& SourceReference,
        const FWorldBakedBuildReferenceGuard& ReferenceGuard,
        TSharedPtr<FThreadSafeCounter, ESPMode::ThreadSafe> Cancellation = nullptr);
    void RetainAsyncBuildReferences(
        UglTFRuntimeAsset* Builder,
        const FWorldBakedBuildReferenceGuard& ReferenceGuard);
    void ReleaseAsyncBuildReferences(UglTFRuntimeAsset* Builder);
    void RemoveFinalizeRequest(UWorldBakedMeshFinalizeRequest* Request);

    UglTFRuntimeAsset* CreateMeshBuilder(FString& OutError);
    void CollectCachedDependencies(const TArray<int32>& MeshIndices,
        const FglTFRuntimeMaterialsConfig& Config, TSet<int32>& OutTextureIds,
        TSet<int32>& OutMaterialIds, FWorldBakedBuildReferenceGuard& Guard, int32 TextureLimit);
    UMaterialInterface* FindCachedMaterial(
        int32 MaterialId,
        const FglTFRuntimeMaterialsConfig& MaterialsConfig,
        FWorldBakedBuildReferenceGuard& ReferenceGuard);
    UTexture* FindCachedTexture(
        int32 TextureId,
        FWorldBakedBuildReferenceGuard& ReferenceGuard, int32 TextureLimit);
    UTexture* CreateTexture(
        FGWorldBakedTexture& Baked,
        FWorldBakedBuildReferenceGuard& ReferenceGuard,
        FString& OutError, int32 TextureLimit);
    UMaterialInterface* CreateMaterial(
        const FGWorldBakedMaterial& Baked,
        const TMap<int32, UTexture*>& Textures,
        const FglTFRuntimeMaterialsConfig& Config,
        FWorldBakedBuildReferenceGuard& ReferenceGuard,
        FString& OutError);
};
