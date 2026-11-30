/**
 * @file ModelDefinitionJson.h
 * Role: Defines this source unit's responsibility within V3DSimulator.
 * Key responsibilities: Implements the behavior exposed by this source unit's public API.
 * Declares interface, lifetime, and data-ownership contracts; see the matching implementation for behavior.
 */

#pragma once

#include "CoreMinimal.h"
class FJsonObject;
#include "Gravity/GravityFieldTypes.h"
#include "Simulator/AssetDefinitionTypes.h"
#include "Simulator/ModelDefinitionTypes.h"
#include "System/ProjectTypes.h"
#include "Format/v3d.h"
#include "System/V3DRuntimePolicy.h"

/** Strict, immutable view of one author-owned model JSON document. */
struct V3DRUNTIME_API FModelDefinition
{
    EAssetDefinitionType AssetType = EAssetDefinitionType::Model;
    FGuid UUID;
    FString Name;
    FString DisplayName;
    /** Stores the source GLB or glTF path. */
    FString GlbPath;
    FString JsonPath;
    EModelDefinitionType ModelType = EModelDefinitionType::Invalid;
    EModelDynamicType DynamicType = EModelDynamicType::None;
    EModelItemType ItemType = EModelItemType::None;
    EModelVehicleType VehicleType = EModelVehicleType::None;
    bool bToon = false;
    /** Per-material override authored in the model JSON ("Materials" object). */
    struct FMaterialOverride
    {
        uint8 MaterialMode = 0; // 0=Auto, 1=Opaque, 2=Masked, 3=Translucent
        uint8 TwoSided = 0;     // 0=Auto, 1=On, 2=Off
        FString PhysicalMaterial;
        TArray<FString> Tags;
    };
    uint8 MaterialMode = 0; // 0=Auto, 1=Opaque, 2=Masked, 3=Translucent
    uint8 TwoSided = 0;     // 0=Auto, 1=On, 2=Off
    TMap<FString, FMaterialOverride> Materials;
    // These authoring values travel with the model JSON, never with settings.json or the GPU.
    int32 BuildTextureResolution = v3d_runtime::build_texture_resolution;
    int32 BuildTerrainTextureResolution = v3d_runtime::build_terrain_texture_resolution;
    bool bBuildTerrainFlipNormalGreen = false;
    bool bShowInItemList = true;
    FString IconPath;
    TMap<FString, FString> Bones;
    FGravityFieldSettings GravityField;
    /** Global tags authored in Editor: reserved `#...` tags (e.g. `#vehicle`, `#road`) and user-defined tags. */
    TArray<FString> GlobalTags;
    TMap<FString, TArray<FString>> MeshTags;
    TMap<FString, TArray<FString>> MaterialTags;

    bool IsHumanoid() const
    {
        return ModelType == EModelDefinitionType::Dynamic && DynamicType == EModelDynamicType::Humanoid;
    }

    bool IsCreature() const
    {
        return ModelType == EModelDefinitionType::Dynamic && DynamicType == EModelDynamicType::Creature;
    }

    bool IsVehicle() const
    {
        return ModelType == EModelDefinitionType::Dynamic && DynamicType == EModelDynamicType::Vehicle;
    }

    bool IsCar() const
    {
        return IsVehicle() && (VehicleType == EModelVehicleType::Car || VehicleType == EModelVehicleType::None);
    }

    bool IsTrain() const
    {
        return IsVehicle() && VehicleType == EModelVehicleType::Train;
    }

    bool IsProp() const
    {
        return ModelType == EModelDefinitionType::Dynamic && DynamicType == EModelDynamicType::Prop;
    }

    bool IsItem() const
    {
        return ModelType == EModelDefinitionType::Dynamic && DynamicType == EModelDynamicType::Item;
    }

    bool IsWeapon() const
    {
        return IsItem() && ItemType == EModelItemType::Weapon;
    }

    bool IsLoadable() const
    {
        return AssetType == EAssetDefinitionType::Model
            && (ModelType == EModelDefinitionType::Static || ModelType == EModelDefinitionType::Dynamic);
    }
};

/**
 * Disk-side helpers for model definition JSON files.
 *
 * The model directory is intentionally category-free. Every subdirectory is
 * scanned recursively, and a source model is paired only with the JSON that has the
 * same base filename in the same directory.
 */
namespace ModelDefinitionJson
{
    V3DRUNTIME_API bool EnsureDefinitions(
        const FString& ModelRootDirectory,
        EV3DSimulatorProjectType ProjectType,
        TArray<FString>* OutUpdatedJsonFiles = nullptr,
        TArray<FString>* OutDiscoveredModelFiles = nullptr);

    V3DRUNTIME_API bool ValidateDefinition(const TSharedPtr<FJsonObject>& Root,
        const FString& JsonPath, const FString& ExpectedSourcePath, FModelDefinition& OutDefinition,
        FString& OutError, FString* OutCanonicalJson = nullptr);

    V3DRUNTIME_API bool LoadDefinition(
        const FString& JsonPath,
        const FString& ExpectedSourcePath,
        FModelDefinition& OutDefinition,
        FString& OutError,
        FString* OutCanonicalJson = nullptr);
}
