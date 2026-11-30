// Copyright © 2026 BxKangKi. Licensed under the MIT License.
#pragma once
#include "CoreMinimal.h"

class AActor;
class UMaterialInterface;
class UObject;
class UWorld;
class FJsonObject;
struct FHitResult;

struct FV3DPlayerCharacterInfo
{
    FString Id;
    FString Name;
    FString DisplayName;
    bool bIsCurrent = false;
};

struct FV3DRuntimeModuleSummary
{
    FString UUID;
    FString Name;
    FString DisplayName;
    bool bIsWorld = false;
    bool bIsRequired = false;
    TArray<FString> RequiredModules;
    int32 ModelCount = 0;
    int32 SoundCount = 0;
};

struct FV3DRuntimeAssetSummary
{
    FString UUID;
    FString Ref;
    FString Name;
    FString DisplayName;
    FString ModuleUUID;
    FString ModuleName;
    FString AssetType;
    FString ModelType;
    FString DynamicType;
    FString VehicleType;
    bool bIsWorldAsset = false;
    bool bIsPlayer = false;
};

struct FV3DAudioAcousticsSnapshot
{
    bool bIndoors = false;
    bool bUnderwater = false;
    FString EnclosureState = TEXT("Outdoor");
    float EnclosureRatio = 0.0f;
    float CeilingRatio = 0.0f;
    float WallRatio = 0.0f;
    float OutdoorGain = 1.0f;
    float ReverbSend = 0.0f;
    int32 ReverbPreset = INDEX_NONE;
    float PortalStrength = 0.0f;
    FVector PortalDirection = FVector::UpVector;
};

struct FV3DEffectSpawnRequest
{
    /** Optional Niagara system asset path override; empty uses AssetRegistry EffectDefaults.VFXSystem (NS_V3D_VFX). */
    FString SystemPath;
    /** Optional VFX material asset path override; empty uses AssetRegistry EffectDefaults.VFXMaterial (M_V3D_VFX). */
    FString MaterialPath;
    FVector Location = FVector::ZeroVector;
    FRotator Rotation = FRotator::ZeroRotator;
    FString TextureRef;

    // Niagara simulation parameters (burst & continuous loop)
    float Size = 18.0f;
    float SizeEnd = -1.0f;       // <0 inherits Size
    float Duration = 0.6f;
    int32 Count = 24;
    float SpawnRate = 0.0f;      // >0 for continuous emission (particles/sec)
    float SpawnRadius = 0.0f;
    FLinearColor Color = FLinearColor::White;
    FLinearColor ColorEnd = FLinearColor::White;
    bool bHasColorEnd = false;
    FVector Velocity = FVector::ZeroVector;
    float Speed = 240.0f;
    float Gravity = 0.0f;
    float Scale = 1.0f;
    float Spread = 45.0f;
    float Drag = 0.5f;
    float RotationRate = 0.0f;
    bool bLoop = false;

    // M_V3D_VFX material customization parameters
    float Emissive = 1.5f;
    float Opacity = 1.0f;
    float Softness = 2.0f;
    float Shape = 0.0f;      // 0=radial, 1=flare/spark, 2=ring, 3=disc
    float DepthFade = 24.0f;
    float ScrollU = 0.0f;
    float ScrollV = 0.0f;
    float UVScaleU = 1.0f;
    float UVScaleV = 1.0f;

    // Arbitrary custom M_V3D_VFX material parameters from Lua/JSON
    TMap<FName, float> ScalarParams;
    TMap<FName, FLinearColor> VectorParams;
};

/** Optional application policy. The plugin works independently with safe defaults. Game-thread only. */
struct V3DRUNTIME_API FV3DRuntimeServices
{
    /** Start a new runtime session after initial load or game-module reload. */
    static void StartSession();
    /** Stop accepting work and drain services while their callback code is still loaded. */
    static void EndSession();

    static TFunction<int32(const UObject*)> TextureLimit;
    static TFunction<FString(const UObject*)> TerrainPath;
    static TFunction<FString(const UObject*)> ImpostorPath;

    // Optional Lua 5.5 script runtime hooks (allows host games to resolve/spawn baked .v3d models or play custom assets).
    static TFunction<AActor*(UWorld*, const FString& GlbName, const FString& MeshName)> FindModelActor;
    static TFunction<AActor*(UWorld*, const FString& AssetRef, const FTransform& Transform)> SpawnAssetActor;
    static TFunction<bool(AActor*, const FString& AnimName, bool bLoop, float PlayRate, float BlendTime, float Weight, int32 Layer)> PlayActorAnimation;
    static TFunction<bool(AActor*, const FString& AnimName, float Weight, float BlendTime, bool bLoop, float PlayRate, int32 Layer)> BlendActorAnimation;
    static TFunction<bool(AActor*, float BlendOutTime, int32 Layer)> StopActorAnimation;
    static TFunction<bool(AActor*, float PlayRate, int32 Layer)> SetActorAnimationRate;
    static TFunction<bool(AActor*, float Weight, float BlendTime, int32 Layer)> SetActorAnimationWeight;
    static TFunction<bool(AActor*, const FString& AnimName, float TriggerTime, const FString& NotifyType, const FString& Payload, bool bNormalized, float Volume, float Pitch)> AddActorAnimationNotify;
    static TFunction<bool(AActor*, const FString& AnimName)> ClearActorAnimationNotifies;
    static TFunction<int32(AActor*, const FString& AnimName)> GetActorAnimationNotifyCount;
    static TFunction<UMaterialInterface*(const UObject*, const FString& MaterialRef)> ResolveMaterialAsset;
    static TFunction<bool(UWorld*, const FString& SoundName, const FVector& Location)> PlaySoundAsset;
    static TFunction<bool(UWorld*, const FString& SoundName, float Volume, float Pitch)> PlaySound2D;
    static TFunction<float(UWorld*)> GetSunElevation;
    static TFunction<FVector(UWorld*)> GetSunDirection;
    static TFunction<FV3DAudioAcousticsSnapshot(UWorld*)> GetAudioAcoustics;
    static TFunction<bool(UWorld*, const FString& Channel, const FString& SoundRef, float Volume, float FadeSeconds, bool bLoop, bool bExterior, bool bUnderwaterExempt, float Pitch)> SetAmbientChannel;
    static TFunction<bool(UWorld*, const FString& Channel, float FadeSeconds)> StopAmbientChannel;
    static TFunction<bool(UWorld*, int32 PresetIndex, float WetLevel, float FadeSeconds)> SetReverbOverride;

    // Optional Lua 5.5 independent game framework hooks (HUD, Environment, Input).
    static TFunction<bool(UWorld*, const FString& Message, float Duration)> ShowHudMessage;
    static TFunction<bool(UWorld*, const FString& Slot, const FString& Text)> SetHudText;
    static TFunction<bool(UWorld*, const FString& Slot)> ClearHudText;
    static TFunction<bool(UWorld*, const FString& Slot, float Value, float MaxValue, const FString& Label)> SetHudBar;
    static TFunction<bool(UWorld*, float Hour)> SetTimeOfDay;
    static TFunction<double(UWorld*)> GetTimeOfDay;
    static TFunction<bool(UWorld*, const FString& WeatherType, float Intensity)> SetWeather;
    static TFunction<bool(UWorld*, const FString& KeyName)> IsKeyDown;
    static TFunction<bool(UWorld*, const FString& KeyName)> IsKeyPressed;

    // Optional Lua 5.5 player character management hooks.
    static TFunction<TArray<FV3DPlayerCharacterInfo>(UWorld*)> GetPlayerCharacters;
    static TFunction<FString(UWorld*)> GetCurrentPlayerCharacter;
    static TFunction<bool(UWorld*, const FString& Selector)> SwitchPlayerCharacter;
    static TFunction<bool(UWorld*)> SwitchNextPlayerCharacter;
    static TFunction<bool(UWorld*)> IsPlayerSwitchingAllowed;
    static TFunction<float(UWorld*)> GetPlayerStrength;
    static TFunction<bool(UWorld*, float)> SetPlayerStrength;

    // Optional Lua 5.5 reflection hooks for inspecting and modifying all exposed Data UObjects.
    static TFunction<TMap<FString, UObject*>(UWorld*)> GetExposedDataObjects;
    static TFunction<void(UWorld*, const FString& ObjectName, UObject* Object, const FString& PropertyPath)> NotifyDataObjectModified;

    // Optional Lua 5.5 hooks for querying the loaded world and mounted/dependent .v3dx module data.
    static TFunction<TArray<FV3DRuntimeModuleSummary>(UWorld*)> GetMountedModules;
    static TFunction<TArray<FV3DRuntimeAssetSummary>(UWorld*, const FString& ModuleUuidFilter, const FString& CategoryFilter)> GetMountedModuleAssets;
    static TFunction<FString(UWorld*, const FString& TargetUuid)> GetMountedModuleJson;

    // Optional Lua 5.5 hooks for reading and live-applying project.json configuration.
    static TFunction<FString(UWorld*)> GetProjectJsonString;
    static TFunction<bool(UWorld*, const TSharedPtr<FJsonObject>& ProjectJson, FString& OutError)> ApplyProjectJsonConfig;

    // Optional Lua 5.5 hooks for actor/player blend shape (morph target / expression) control.
    static TFunction<bool(AActor*, const FString& MorphName, float Weight, float DurationSec)> SetActorBlendShape;
    static TFunction<float(AActor*, const FString& MorphName)> GetActorBlendShape;
    static TFunction<TArray<FString>(AActor*)> ListActorBlendShapes;
    static TFunction<bool(AActor*, float DurationSec)> ClearActorBlendShapes;
    static TFunction<bool(AActor*, const FString& EventName, float DurationSec)> TriggerActorBlendShapeEvent;

    // Optional Lua 5.5 hooks for unified M_V3D_VFX / NS_V3D_VFX spawning, live updates, lifecycle control, and surface hit queries.
    static TFunction<int32(UWorld*, const FV3DEffectSpawnRequest& Request)> SpawnEffect;
    static TFunction<bool(UWorld*, int32 EffectId, const FV3DEffectSpawnRequest& Request, bool bUpdateLocation, bool bUpdateRotation)> UpdateEffect;
    static TFunction<bool(UWorld*, int32 EffectId, bool bImmediate)> StopEffect;
    static TFunction<bool(UWorld*, int32 EffectId)> IsEffectActive;
    static TFunction<void(UWorld*)> StopAllEffects;
    static TFunction<void(UWorld*, const FHitResult& Hit, FString& OutPhysMatName, TArray<FString>& OutTags)> ResolveHitPhysicalMaterial;

    static int32 MaxTextureResolution(const UObject* Context) { return TextureLimit ? TextureLimit(Context) : 2048; }
    static FString TerrainMaterialPath(const UObject* Context) { return TerrainPath ? TerrainPath(Context) : FString(); }
    static FString ImpostorMaterialPath(const UObject* Context) { return ImpostorPath ? ImpostorPath(Context) : FString(); }
};
