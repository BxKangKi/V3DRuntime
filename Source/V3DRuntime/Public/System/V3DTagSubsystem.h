// Copyright © 2026 BxKangKi. Licensed under the MIT License.

#pragma once

#include "CoreMinimal.h"
#include "Subsystems/WorldSubsystem.h"
#include "V3DTagSubsystem.generated.h"

class AActor;
class UPrimitiveComponent;

/**
 * World-scoped registry for user-defined Global Tags (on models, meshes, and materials)
 * and Instance Tags (runtime per-instance tags manipulated from Lua scripts).
 */
UCLASS()
class V3DRUNTIME_API UV3DTagSubsystem final : public UWorldSubsystem
{
    GENERATED_BODY()

public:
    virtual void Deinitialize() override;

    // ---- Validation ----
    UFUNCTION(BlueprintPure, Category="V3D|Tag")
    static bool IsValidTag(const FString& Tag);

    // ---- Global Tags (Model / Mesh / Material authored in Editor or CSTM v3d.tags) ----
    void RegisterGlobalModelTag(uint32 ModelHandle, const FString& Tag);

    UFUNCTION(BlueprintCallable, Category="V3D|Tag")
    void RegisterGlobalComponentTag(UPrimitiveComponent* Component, const FString& Tag);

    UFUNCTION(BlueprintCallable, Category="V3D|Tag")
    void UnregisterComponent(UPrimitiveComponent* Component);

    UFUNCTION(BlueprintCallable, Category="V3D|Tag")
    void RegisterGlobalMaterialTag(const FString& MaterialName, const FString& Tag);

    UFUNCTION(BlueprintPure, Category="V3D|Tag")
    bool HasGlobalMaterialTag(const FString& MaterialName, const FString& Tag) const;

    void GetGlobalMaterialTags(const FString& MaterialName, TArray<FString>& OutTags) const;

    bool HasGlobalTag(uint32 ModelHandle, const FString& Tag) const;

    TArray<FString> GetGlobalTags(uint32 ModelHandle) const;

    TArray<uint32> FindModelsByGlobalTag(const FString& Tag) const;

    // ---- Instance Tags (Runtime per-instance Lua tags) ----
    bool AddInstanceTag(uint32 ModelHandle, const FString& Tag);

    bool RemoveInstanceTag(uint32 ModelHandle, const FString& Tag);

    bool HasInstanceTag(uint32 ModelHandle, const FString& Tag) const;

    TArray<FString> GetInstanceTags(uint32 ModelHandle) const;

    TArray<uint32> FindModelsByInstanceTag(const FString& Tag) const;

    // ---- Unified Queries (Global + Instance) ----
    bool HasAnyTag(uint32 ModelHandle, const FString& Tag) const;

    TArray<uint32> FindModelsByTag(const FString& Tag) const;

    void UnregisterModelHandle(uint32 ModelHandle);

    // ---- Fast Component Lookup by Tag ----
    void GetComponentsWithTag(const FString& Tag, TArray<UPrimitiveComponent*>& OutComponents) const;
    bool IsComponentTagged(const UPrimitiveComponent* Component, const FString& Tag) const;
    void GetComponentTags(const UPrimitiveComponent* Component, TArray<FString>& OutTags) const;
    uint32 GetTaggedGeometryVersion() const { return TaggedGeometryVersion; }

private:
    static FName NormalizeTag(const FString& Tag);
    void PruneStaleComponents();

    // ModelHandle -> Tags & Tag -> ModelHandles (O(1) lookup, zero per-frame scan)
    TMap<uint32, TSet<FName>> GlobalTagsByModel;
    TMap<FName, TSet<uint32>> ModelsByGlobalTag;

    TMap<uint32, TSet<FName>> InstanceTagsByModel;
    TMap<FName, TSet<uint32>> ModelsByInstanceTag;

    // Component-level global tags
    TMap<TWeakObjectPtr<UPrimitiveComponent>, TSet<FName>> TagsByComponent;
    TMap<FName, TSet<TWeakObjectPtr<UPrimitiveComponent>>> ComponentsByTag;

    // Material-level global tags (normalized material name -> tag set)
    TMap<FName, TSet<FName>> GlobalTagsByMaterial;
    static FString NormalizeMaterialKey(const FString& MaterialName);

    uint32 TaggedGeometryVersion = 1;
};
