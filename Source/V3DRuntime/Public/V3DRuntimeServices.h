// Copyright © 2026 BxKangKi. Licensed under the MIT License.
#pragma once
#include "CoreMinimal.h"

class AActor;
class UMaterialInterface;
class UObject;
class UWorld;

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
    static TFunction<bool(AActor*, const FString& AnimName, bool bLoop, float PlayRate)> PlayActorAnimation;
    static TFunction<UMaterialInterface*(const UObject*, const FString& MaterialRef)> ResolveMaterialAsset;
    static TFunction<bool(UWorld*, const FString& SoundName, const FVector& Location)> PlaySoundAsset;
    static TFunction<bool(UWorld*, const FString& SoundName, float Volume, float Pitch)> PlaySound2D;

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

    static int32 MaxTextureResolution(const UObject* Context) { return TextureLimit ? TextureLimit(Context) : 2048; }
    static FString TerrainMaterialPath(const UObject* Context) { return TerrainPath ? TerrainPath(Context) : FString(); }
    static FString ImpostorMaterialPath(const UObject* Context) { return ImpostorPath ? ImpostorPath(Context) : FString(); }
};
