// Copyright © 2026 BxKangKi. Licensed under the MIT License.
#include "V3DRuntimeServices.h"
#include "System/SafeFileIO.h"
#include "System/V3DRuntimeSafety.h"
#include "System/V3DStreamingBudget.h"
#include "Modules/ModuleManager.h"
#include "Interfaces/IPluginManager.h"
#include "Misc/Paths.h"
#include "ShaderCore.h"

TFunction<int32(const UObject*)> FV3DRuntimeServices::TextureLimit;
TFunction<FString(const UObject*)> FV3DRuntimeServices::TerrainPath;
TFunction<FString(const UObject*)> FV3DRuntimeServices::ImpostorPath;
TFunction<AActor*(UWorld*, const FString&, const FString&)> FV3DRuntimeServices::FindModelActor;
TFunction<AActor*(UWorld*, const FString&, const FTransform&)> FV3DRuntimeServices::SpawnAssetActor;
TFunction<bool(AActor*, const FString&, bool, float, float, float, int32)> FV3DRuntimeServices::PlayActorAnimation;
TFunction<bool(AActor*, const FString&, float, float, bool, float, int32)> FV3DRuntimeServices::BlendActorAnimation;
TFunction<bool(AActor*, float, int32)> FV3DRuntimeServices::StopActorAnimation;
TFunction<bool(AActor*, float, int32)> FV3DRuntimeServices::SetActorAnimationRate;
TFunction<bool(AActor*, float, float, int32)> FV3DRuntimeServices::SetActorAnimationWeight;
TFunction<bool(AActor*, const FString&, float, const FString&, const FString&, bool, float, float)> FV3DRuntimeServices::AddActorAnimationNotify;
TFunction<bool(AActor*, const FString&)> FV3DRuntimeServices::ClearActorAnimationNotifies;
TFunction<int32(AActor*, const FString&)> FV3DRuntimeServices::GetActorAnimationNotifyCount;
TFunction<UMaterialInterface*(const UObject*, const FString&)> FV3DRuntimeServices::ResolveMaterialAsset;
TFunction<bool(UWorld*, const FString&, const FVector&)> FV3DRuntimeServices::PlaySoundAsset;
TFunction<bool(UWorld*, const FString&, float, float)> FV3DRuntimeServices::PlaySound2D;
TFunction<float(UWorld*)> FV3DRuntimeServices::GetSunElevation;
TFunction<FVector(UWorld*)> FV3DRuntimeServices::GetSunDirection;
TFunction<FV3DAudioAcousticsSnapshot(UWorld*)> FV3DRuntimeServices::GetAudioAcoustics;
TFunction<bool(UWorld*, const FString&, const FString&, float, float, bool, bool, bool, float)> FV3DRuntimeServices::SetAmbientChannel;
TFunction<bool(UWorld*, const FString&, float)> FV3DRuntimeServices::StopAmbientChannel;
TFunction<bool(UWorld*, int32, float, float)> FV3DRuntimeServices::SetReverbOverride;
TFunction<bool(UWorld*, const FString&, float)> FV3DRuntimeServices::ShowHudMessage;
TFunction<bool(UWorld*, const FString&, const FString&)> FV3DRuntimeServices::SetHudText;
TFunction<bool(UWorld*, const FString&)> FV3DRuntimeServices::ClearHudText;
TFunction<bool(UWorld*, const FString&, float, float, const FString&)> FV3DRuntimeServices::SetHudBar;
TFunction<bool(UWorld*, float)> FV3DRuntimeServices::SetTimeOfDay;
TFunction<double(UWorld*)> FV3DRuntimeServices::GetTimeOfDay;
TFunction<bool(UWorld*, const FString&, float)> FV3DRuntimeServices::SetWeather;
TFunction<bool(UWorld*, const FString&)> FV3DRuntimeServices::IsKeyDown;
TFunction<bool(UWorld*, const FString&)> FV3DRuntimeServices::IsKeyPressed;
TFunction<TArray<FV3DPlayerCharacterInfo>(UWorld*)> FV3DRuntimeServices::GetPlayerCharacters;
TFunction<FString(UWorld*)> FV3DRuntimeServices::GetCurrentPlayerCharacter;
TFunction<bool(UWorld*, const FString&)> FV3DRuntimeServices::SwitchPlayerCharacter;
TFunction<bool(UWorld*)> FV3DRuntimeServices::SwitchNextPlayerCharacter;
TFunction<bool(UWorld*)> FV3DRuntimeServices::IsPlayerSwitchingAllowed;
TFunction<float(UWorld*)> FV3DRuntimeServices::GetPlayerStrength;
TFunction<bool(UWorld*, float)> FV3DRuntimeServices::SetPlayerStrength;
TFunction<TMap<FString, UObject*>(UWorld*)> FV3DRuntimeServices::GetExposedDataObjects;
TFunction<void(UWorld*, const FString&, UObject*, const FString&)> FV3DRuntimeServices::NotifyDataObjectModified;
TFunction<TArray<FV3DRuntimeModuleSummary>(UWorld*)> FV3DRuntimeServices::GetMountedModules;
TFunction<TArray<FV3DRuntimeAssetSummary>(UWorld*, const FString&, const FString&)> FV3DRuntimeServices::GetMountedModuleAssets;
TFunction<FString(UWorld*, const FString&)> FV3DRuntimeServices::GetMountedModuleJson;
TFunction<FString(UWorld*)> FV3DRuntimeServices::GetProjectJsonString;
TFunction<bool(UWorld*, const TSharedPtr<FJsonObject>&, FString&)> FV3DRuntimeServices::ApplyProjectJsonConfig;
TFunction<bool(AActor*, const FString&, float, float)> FV3DRuntimeServices::SetActorBlendShape;
TFunction<float(AActor*, const FString&)> FV3DRuntimeServices::GetActorBlendShape;
TFunction<TArray<FString>(AActor*)> FV3DRuntimeServices::ListActorBlendShapes;
TFunction<bool(AActor*, float)> FV3DRuntimeServices::ClearActorBlendShapes;
TFunction<bool(AActor*, const FString&, float)> FV3DRuntimeServices::TriggerActorBlendShapeEvent;
TFunction<int32(UWorld*, const FV3DEffectSpawnRequest&)> FV3DRuntimeServices::SpawnEffect;
TFunction<bool(UWorld*, int32, const FV3DEffectSpawnRequest&, bool, bool)> FV3DRuntimeServices::UpdateEffect;
TFunction<bool(UWorld*, int32, bool)> FV3DRuntimeServices::StopEffect;
TFunction<bool(UWorld*, int32)> FV3DRuntimeServices::IsEffectActive;
TFunction<void(UWorld*)> FV3DRuntimeServices::StopAllEffects;
TFunction<void(UWorld*, const FHitResult&, FString&, TArray<FString>&)> FV3DRuntimeServices::ResolveHitPhysicalMaterial;

void FV3DRuntimeServices::StartSession()
{
    check(IsInGameThread());
    FSafeFileIO::ResetForStartup();
    FV3DRuntimeSafety::ResetForStartup();
    FV3DStreamingBudget::ResetForStartup();
}

void FV3DRuntimeServices::EndSession()
{
    check(IsInGameThread());
    FV3DStreamingBudget::Shutdown();
    FV3DRuntimeSafety::BeginShutdown();
    FSafeFileIO::BeginShutdown();
    // A mesh completion can release a file job, and a queued file continuation can
    // release a mesh ticket. Pump both queues until neither owns pending callbacks.
    constexpr double DrainSliceSeconds = 0.01;
    while (FV3DRuntimeSafety::GetPendingOperationCount() || FSafeFileIO::GetPendingOperationCount())
    {
        FV3DRuntimeSafety::FlushPendingOperations(DrainSliceSeconds);
        FSafeFileIO::FlushPendingOperations(DrainSliceSeconds);
    }
    TextureLimit = nullptr;
    TerrainPath = nullptr;
    ImpostorPath = nullptr;
    FindModelActor = nullptr;
    SpawnAssetActor = nullptr;
    PlayActorAnimation = nullptr;
    BlendActorAnimation = nullptr;
    StopActorAnimation = nullptr;
    SetActorAnimationRate = nullptr;
    SetActorAnimationWeight = nullptr;
    AddActorAnimationNotify = nullptr;
    ClearActorAnimationNotifies = nullptr;
    GetActorAnimationNotifyCount = nullptr;
    ResolveMaterialAsset = nullptr;
    PlaySoundAsset = nullptr;
    PlaySound2D = nullptr;
    GetSunElevation = nullptr;
    GetSunDirection = nullptr;
    GetAudioAcoustics = nullptr;
    SetAmbientChannel = nullptr;
    StopAmbientChannel = nullptr;
    SetReverbOverride = nullptr;
    ShowHudMessage = nullptr;
    SetHudText = nullptr;
    ClearHudText = nullptr;
    SetHudBar = nullptr;
    SetTimeOfDay = nullptr;
    GetTimeOfDay = nullptr;
    SetWeather = nullptr;
    IsKeyDown = nullptr;
    IsKeyPressed = nullptr;
    GetPlayerCharacters = nullptr;
    GetCurrentPlayerCharacter = nullptr;
    SwitchPlayerCharacter = nullptr;
    SwitchNextPlayerCharacter = nullptr;
    IsPlayerSwitchingAllowed = nullptr;
    GetPlayerStrength = nullptr;
    SetPlayerStrength = nullptr;
    GetExposedDataObjects = nullptr;
    NotifyDataObjectModified = nullptr;
    GetMountedModules = nullptr;
    GetMountedModuleAssets = nullptr;
    GetMountedModuleJson = nullptr;
    GetProjectJsonString = nullptr;
    ApplyProjectJsonConfig = nullptr;
    SetActorBlendShape = nullptr;
    GetActorBlendShape = nullptr;
    ListActorBlendShapes = nullptr;
    ClearActorBlendShapes = nullptr;
    TriggerActorBlendShapeEvent = nullptr;
    SpawnEffect = nullptr;
    UpdateEffect = nullptr;
    StopEffect = nullptr;
    IsEffectActive = nullptr;
    StopAllEffects = nullptr;
    ResolveHitPhysicalMaterial = nullptr;
}

class FV3DRuntimeModule final : public IModuleInterface
{
    void ShutdownModule() override
    {
        FV3DRuntimeServices::EndSession();
    }
    void StartupModule() override
    {
        FV3DRuntimeServices::StartSession();
        const auto Plugin = IPluginManager::Get().FindPlugin(TEXT("V3DRuntime"));
        if (!Plugin) return;
        const FString Directory = FPaths::Combine(Plugin->GetBaseDir(), TEXT("Shaders"));
        AddShaderSourceDirectoryMapping(TEXT("/V3D"), Directory);
    }
};
IMPLEMENT_MODULE(FV3DRuntimeModule, V3DRuntime)
