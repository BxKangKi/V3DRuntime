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
TFunction<bool(AActor*, const FString&, bool, float)> FV3DRuntimeServices::PlayActorAnimation;
TFunction<UMaterialInterface*(const UObject*, const FString&)> FV3DRuntimeServices::ResolveMaterialAsset;
TFunction<bool(UWorld*, const FString&, const FVector&)> FV3DRuntimeServices::PlaySoundAsset;
TFunction<bool(UWorld*, const FString&, float, float)> FV3DRuntimeServices::PlaySound2D;
TFunction<bool(UWorld*, const FString&, float)> FV3DRuntimeServices::ShowHudMessage;
TFunction<bool(UWorld*, const FString&, const FString&)> FV3DRuntimeServices::SetHudText;
TFunction<bool(UWorld*, const FString&)> FV3DRuntimeServices::ClearHudText;
TFunction<bool(UWorld*, const FString&, float, float, const FString&)> FV3DRuntimeServices::SetHudBar;
TFunction<bool(UWorld*, float)> FV3DRuntimeServices::SetTimeOfDay;
TFunction<double(UWorld*)> FV3DRuntimeServices::GetTimeOfDay;
TFunction<bool(UWorld*, const FString&, float)> FV3DRuntimeServices::SetWeather;
TFunction<bool(UWorld*, const FString&)> FV3DRuntimeServices::IsKeyDown;
TFunction<bool(UWorld*, const FString&)> FV3DRuntimeServices::IsKeyPressed;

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
    ResolveMaterialAsset = nullptr;
    PlaySoundAsset = nullptr;
    PlaySound2D = nullptr;
    ShowHudMessage = nullptr;
    SetHudText = nullptr;
    ClearHudText = nullptr;
    SetHudBar = nullptr;
    SetTimeOfDay = nullptr;
    GetTimeOfDay = nullptr;
    SetWeather = nullptr;
    IsKeyDown = nullptr;
    IsKeyPressed = nullptr;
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
