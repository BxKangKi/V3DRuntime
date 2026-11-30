// Copyright © 2026 BxKangKi. Licensed under the MIT License.

#pragma once

#include "CoreMinimal.h"
#include "Script/V3DLuaVM.h"
#include "Subsystems/WorldSubsystem.h"
#include "V3DRuntimeServices.h"
#include "UObject/ObjectKey.h"
#include "V3DScriptSubsystem.generated.h"

class AActor;
class UMaterialInstanceDynamic;
class UMeshComponent;
class UV3DScriptComponent;
class FJsonObject;
class FJsonValue;

DECLARE_MULTICAST_DELEGATE_OneParam(FV3DScriptChatMessageDelegate, const FString& /*Message*/);

/**
 * World-scoped Lua 5.5 scripting runtime subsystem.
 * Manages model-centric handles (`local m = model("Glb", "Mesh")`), shared game state,
 * native timers, spatial raycasts, HUD/chat/environment hooks, and exposed Lua functions
 * callable via `/function <name> [args...]`.
 */
UCLASS()
class V3DRUNTIME_API UV3DScriptSubsystem final : public UTickableWorldSubsystem
{
    GENERATED_BODY()

public:
    virtual void Deinitialize() override;
    virtual void Tick(float DeltaTime) override;
    virtual TStatId GetStatId() const override;
    virtual bool IsTickable() const override;

    // Model-centric registration & lookup (`local m = model("GlbName", "MeshName")`)
    UFUNCTION(BlueprintCallable, Category="V3D|Script")
    void RegisterModelActor(const FString& GlbName, const FString& MeshName, AActor* Actor);

    UFUNCTION(BlueprintCallable, Category="V3D|Script")
    void UnregisterModelActor(const FString& GlbName, const FString& MeshName);

    UFUNCTION(BlueprintCallable, Category="V3D|Script")
    void UnregisterActor(AActor* Actor);

    // Target registration & lookup
    UFUNCTION(BlueprintCallable, Category="V3D|Script")
    void RegisterTarget(FName TargetName, AActor* Actor);

    UFUNCTION(BlueprintCallable, Category="V3D|Script")
    void UnregisterTarget(FName TargetName);

    UFUNCTION(BlueprintPure, Category="V3D|Script")
    AActor* ResolveTarget(const FString& TargetName, AActor* SelfActor = nullptr) const;

    // World-level Lua 5.5 scripts
    UFUNCTION(BlueprintCallable, Category="V3D|Script")
    bool LoadWorldScriptSource(FName ScriptId, const FString& Source, FString& OutError);

    UFUNCTION(BlueprintCallable, Category="V3D|Script")
    bool LoadWorldScriptBinary(FName ScriptId, const TArray<uint8>& BinaryBytes, FString& OutError);

    UFUNCTION(BlueprintCallable, Category="V3D|Script")
    void UnloadWorldScript(FName ScriptId);

    UFUNCTION(BlueprintCallable, Category="V3D|Script")
    void UnloadAllWorldScripts();

    // Exposed Lua function invocation (for `/function <name> [args...]`)
    UFUNCTION(BlueprintCallable, Category="V3D|Script")
    bool ExecuteExposedLuaFunction(const FString& FunctionName, const TArray<FString>& Args, FString& OutResult, FString& OutError);

    UFUNCTION(BlueprintPure, Category="V3D|Script")
    TArray<FString> GetExposedLuaFunctionNames() const;

    // Chat bridge delegate (bound by V3DSimulator HUD/chat system)
    FV3DScriptChatMessageDelegate OnChatMessage;
    bool BroadcastChatMessage(const FString& Message);

    // World setting: controls whether Lua print()/log() outputs to chat
    UFUNCTION(BlueprintCallable, Category="V3D|Script")
    void SetPrintToChatEnabled(bool bEnabled) { bLuaPrintToChat = bEnabled; }

    UFUNCTION(BlueprintPure, Category="V3D|Script")
    bool IsPrintToChatEnabled() const { return bLuaPrintToChat; }

    // Safe module registry for Lua require()
    UFUNCTION(BlueprintCallable, Category="V3D|Script")
    void RegisterScriptModuleSource(const FString& ModuleName, const FString& Source);
    void RegisterScriptModuleBinary(const FString& ModuleName, const TArray<uint8>& BinaryBytes);
    bool TryLoadScriptModule(const FString& ModuleName, TArray<uint8>& OutBytes, bool& bOutIsBinary, FString& OutChunkName) const;
    void ClearScriptModules();

    // World lifecycle notifications for `system.main()` (`awake`, `start`, `destroy`, `exit`)
    UFUNCTION(BlueprintCallable, Category="V3D|Script")
    void NotifyWorldLoadBegin();

    UFUNCTION(BlueprintCallable, Category="V3D|Script")
    void NotifyWorldLoadComplete();

    UFUNCTION(BlueprintCallable, Category="V3D|Script")
    void NotifyWorldShutdownBegin();

    UFUNCTION(BlueprintPure, Category="V3D|Script")
    bool IsWorldLoadComplete() const { return bWorldLoadComplete; }

    // Per-model delta time (`model.dt`)
    double GetModelDeltaTime(uint32 ModelHandle) const;

    // Standalone game Camera APIs
    FVector GetCameraPosition() const;
    FVector GetCameraRotationDeg() const;
    float GetCameraFOV() const;
    bool SetCameraFOV(float FovDeg);
    bool TriggerCameraShake(float Intensity, float DurationSec);

    // Standalone game Persistent Storage APIs
    bool SetStorageString(const FString& Key, const FString& Value);
    FString GetStorageString(const FString& Key, const FString& DefaultValue = FString()) const;
    bool HasStorageKey(const FString& Key) const;
    bool DeleteStorageKey(const FString& Key);

    // Standalone game Physics Overlap query
    void OverlapSphereModels(const FVector& Center, double RadiusCm, TArray<uint32>& OutHandles) const;

    // System world control
    bool RequestQuitWorld();
    bool RequestLoadWorld(const FString& WorldName);

    // Blend shape / morph target (expression) controls for models and active player
    bool SetModelBlendShape(uint32 Handle, const FString& MorphName, float Weight, float DurationSec);
    float GetModelBlendShape(uint32 Handle, const FString& MorphName) const;
    TArray<FString> ListModelBlendShapes(uint32 Handle) const;
    bool ClearModelBlendShapes(uint32 Handle, float DurationSec);
    bool TriggerModelBlendShapeEvent(uint32 Handle, const FString& EventName, float DurationSec);
    bool SetPlayerBlendShape(const FString& MorphName, float Weight, float DurationSec);
    float GetPlayerBlendShape(const FString& MorphName) const;
    TArray<FString> ListPlayerBlendShapes() const;
    bool ClearPlayerBlendShapes(float DurationSec);
    bool TriggerPlayerBlendShapeEvent(const FString& EventName, float DurationSec);

    // Cross-script event & actor interaction dispatch
    UFUNCTION(BlueprintCallable, Category="V3D|Script")
    void DispatchEvent(FName EventName);

    UFUNCTION(BlueprintCallable, Category="V3D|Script")
    bool TriggerInteractOnActor(AActor* TargetActor, AActor* InstigatorActor = nullptr);

    UFUNCTION(BlueprintCallable, Category="V3D|Script")
    bool TriggerOverlapOnActor(AActor* TargetActor, AActor* OtherActor, bool bEnter);

    // Component lifecycle hooks (called by UV3DScriptComponent)
    void RegisterScriptComponent(UV3DScriptComponent* Component);
    void UnregisterScriptComponent(UV3DScriptComponent* Component);

    // Model-centric handle operations
    uint32 FindOrCreateModelHandle(const FString& GlbName, const FString& MeshName);
    uint32 FindModelHandleForActor(const AActor* Actor) const;
    uint32 SpawnModelInstance(uint32 PrototypeHandle, const FVector& Position, const FVector& PitchYawRollDeg, const FVector& Scale);
    AActor* ResolveModelHandle(uint32 ModelHandle) const;
    bool DestroyModelHandle(uint32 ModelHandle);
    bool DoesModelHandleExist(uint32 ModelHandle) const;

    // Direct actor & player primitives
    FVector GetPlayerPosition() const;
    FVector GetPlayerRotationDeg() const;
    FVector GetPlayerForward() const;
    FVector GetPlayerVelocity() const;
    bool SetPlayerPosition(const FVector& Position);
    bool SetPlayerRotationDeg(const FVector& PitchYawRollDeg);
    bool AddPlayerImpulse(const FVector& Impulse);

    // Extended player state & status APIs
    bool IsPlayerPaused() const;
    bool SetPlayerPaused(bool bPaused);
    float GetPlayerHealth() const;
    bool SetPlayerHealth(float Health);
    float GetPlayerMaxHealth() const;
    bool SetPlayerMaxHealth(float MaxHealth);
    bool HealPlayer(float Amount);
    bool DamagePlayer(float Amount);
    bool KillPlayer();
    bool RespawnPlayer();
    float GetPlayerMass() const;
    bool SetPlayerMass(float MassKg);
    float GetPlayerStrength() const;
    bool SetPlayerStrength(float Strength);
    float GetPlayerSpeed() const;
    bool IsPlayerCrouching() const;
    bool IsPlayerSprinting() const;
    bool IsPlayerSwimming() const;
    bool IsPlayerGrounded() const;
    bool IsPlayerInVehicle() const;
    bool IsPlayerRagdoll() const;
    bool IsPlayerFlying() const;
    FString GetPlayerGameMode() const;
    bool SetPlayerGameMode(const FString& Mode);
    double GetPlayerStatus(const FString& Key, double DefaultValue = 0.0) const;
    bool SetPlayerStatus(const FString& Key, double Value);
    bool HasPlayerStatus(const FString& Key) const;
    bool RemovePlayerStatus(const FString& Key);

    // Extended world APIs
    bool IsWorldPaused() const;
    bool SetWorldPaused(bool bPaused);
    FString GetWorldName() const;
    double GetWorldGravity() const;
    bool IsOceanEnabled() const;
    double GetOceanHeight() const;
    FString GetWeatherName() const;
    float GetWeatherIntensity() const;
    float GetTimeScale() const;
    double GetLastDeltaTime() const { return LastDeltaTime; }
    double GetFPS() const { return LastDeltaTime > 1.0e-5 ? (1.0 / LastDeltaTime) : 0.0; }
    bool IsMultiplayer() const;
    int32 GetPlayerCount() const;
    void GetAllModelHandles(TArray<uint32>& OutHandles) const;

    // Parallel batch helpers
    int32 GetParallelThreadCount() const;
    void PerformRaycastBatch(const TArray<FVector>& Origins,
                             const TArray<FVector>& Directions,
                             double MaxDistance,
                             TArray<FV3DScriptRaycastHit>& OutHits) const;
    void ComputeDistancesBatch(const TArray<FVector>& Positions,
                               const FVector& Origin,
                               TArray<double>& OutDistances) const;

    bool SetActorPosition(AActor* Actor, const FVector& Position);
    bool MoveActor(AActor* Actor, const FVector& Delta);
    bool SetActorRotationDeg(AActor* Actor, const FVector& PitchYawRollDeg);
    bool RotateActorDeg(AActor* Actor, const FVector& DeltaPitchYawRollDeg);
    bool SetActorScale(AActor* Actor, const FVector& Scale);
    bool AddActorImpulse(AActor* Actor, const FVector& Impulse);
    bool SetActorPhysics(AActor* Actor, bool bEnabled);
    bool SetActorVelocity(AActor* Actor, const FVector& Velocity);
    FVector GetActorVelocity(const AActor* Actor) const;

    // Spatial raycast
    bool PerformRaycast(const FVector& Origin, const FVector& Direction, double MaxDistance,
                        FV3DScriptRaycastHit& OutHit) const;

    // Input queries
    bool IsKeyDown(const FString& KeyName) const;
    bool IsKeyPressed(const FString& KeyName) const;

    // Shared cross-script game state
    UFUNCTION(BlueprintCallable, Category="V3D|Script|State")
    void ClearAllGameState();
    bool SetStateNumber(const FString& Key, double Value);
    bool SetStateString(const FString& Key, const FString& Value);
    bool SetStateBool(const FString& Key, bool Value);
    double GetStateNumber(const FString& Key, double DefaultValue = 0.0) const;
    FString GetStateString(const FString& Key, const FString& DefaultValue = FString()) const;
    bool GetStateBool(const FString& Key, bool DefaultValue = false) const;
    bool HasStateKey(const FString& Key) const;
    bool ClearStateKey(const FString& Key);

    // Prototype-shared model property operations (updates prototype + all live instances)
    bool SetModelGroupVisible(uint32 ModelHandle, bool bVisible);
    bool GetModelGroupVisible(uint32 ModelHandle) const;
    bool SetModelGroupCollision(uint32 ModelHandle, bool bEnabled);
    bool GetModelGroupCollision(uint32 ModelHandle) const;
    bool SetModelGroupMaterial(uint32 ModelHandle, int32 SlotIndex, const FString& MaterialRef);
    bool SetModelGroupMaterialScalar(uint32 ModelHandle, int32 SlotIndex, const FString& ParamName, float Value);
    bool SetModelGroupMaterialColor(uint32 ModelHandle, int32 SlotIndex, const FString& ParamName, const FLinearColor& Color);
    bool PlayModelGroupAnimation(uint32 ModelHandle, const FString& AnimName, bool bLoop, float PlayRate,
        float BlendTime = 0.25f, float Weight = 1.0f, int32 Layer = 0);
    bool BlendModelGroupAnimation(uint32 ModelHandle, const FString& AnimName, float Weight, float BlendTime,
        bool bLoop, float PlayRate, int32 Layer);
    bool StopModelGroupAnimation(uint32 ModelHandle, float BlendOutTime = 0.25f, int32 Layer = -1);
    bool SetModelGroupAnimationRate(uint32 ModelHandle, float PlayRate, int32 Layer = 0);
    bool SetModelGroupAnimationWeight(uint32 ModelHandle, float Weight, float BlendTime, int32 Layer);
    bool AddModelGroupAnimationNotify(uint32 ModelHandle, const FString& AnimName, float TriggerTime,
        const FString& NotifyType, const FString& Payload = FString(), bool bNormalized = false,
        float Volume = 1.0f, float Pitch = 1.0f);
    bool ClearModelGroupAnimationNotifies(uint32 ModelHandle, const FString& AnimName = FString());
    int32 GetModelGroupAnimationNotifyCount(uint32 ModelHandle, const FString& AnimName = FString()) const;

    // Runtime project.json configuration access & live mutation (V3DRuntime-native + host hook)
    void SetProjectConfigJson(const TSharedPtr<FJsonObject>& InConfig);
    TSharedPtr<FJsonObject> GetProjectConfigJson() const;
    FString GetProjectConfigJsonString() const;
    TSharedPtr<FJsonValue> GetProjectConfigValue(const FString& DotPath) const;
    bool SetProjectConfigValue(const FString& DotPath, const TSharedPtr<FJsonValue>& NewValue,
        bool bAutoApply = true, FString* OutError = nullptr);
    bool ApplyProjectConfigJson(FString& OutError);

    // V3DRuntime-native module/asset/data registries (used directly or combined with host hooks)
    void RegisterMountedModule(const FV3DRuntimeModuleSummary& Summary, const FString& ConfigJson = FString());
    void RegisterMountedModuleAsset(const FV3DRuntimeAssetSummary& Asset, const FString& AssetJson = FString());
    void ClearMountedModules();
    TArray<FV3DRuntimeModuleSummary> GetMountedModules() const;
    TArray<FV3DRuntimeAssetSummary> GetMountedModuleAssets(const FString& ModuleUuidFilter, const FString& CategoryFilter) const;
    FString GetMountedModuleJson(const FString& TargetUuid) const;

    void RegisterExposedDataObject(const FString& Name, UObject* Object);
    void UnregisterExposedDataObject(const FString& Name);
    TMap<FString, UObject*> GetExposedDataObjects() const;
    void NotifyDataObjectModified(const FString& ObjectName, UObject* Object, const FString& PropertyPath);

    // String-target primitives

    bool SpawnScriptedObject(const FString& Name, const FString& AssetRef,
                             const FVector& Position, const FVector& PitchYawRollDeg, const FVector& Scale);
    bool DestroyScriptedObject(const FString& TargetName, AActor* SelfActor);
    bool SetTargetVisible(const FString& TargetName, AActor* SelfActor, bool bVisible);
    bool SetTargetCollision(const FString& TargetName, AActor* SelfActor, bool bEnabled);

    bool SetTargetMaterial(const FString& TargetName, AActor* SelfActor, int32 SlotIndex, const FString& MaterialRef);
    bool SetTargetMaterialScalar(const FString& TargetName, AActor* SelfActor, int32 SlotIndex, const FString& ParamName, float Value);
    bool SetTargetMaterialColor(const FString& TargetName, AActor* SelfActor, int32 SlotIndex, const FString& ParamName, const FLinearColor& Color);

    bool PlayTargetAnimation(const FString& TargetName, AActor* SelfActor, const FString& AnimName, bool bLoop, float PlayRate);
    bool StopTargetAnimation(const FString& TargetName, AActor* SelfActor);
    bool SetTargetAnimationRate(const FString& TargetName, AActor* SelfActor, float PlayRate);

    bool PlaySoundAt(const FString& SoundName, const FVector& Position);
    bool PlaySound2D(const FString& SoundName, float Volume, float Pitch);
    bool AddTargetImpulse(const FString& TargetName, AActor* SelfActor, const FVector& Impulse);

    // HUD & Environment
    bool ShowHudMessage(const FString& Message, float Duration);
    bool SetHudText(const FString& Slot, const FString& Text);
    bool ClearHudText(const FString& Slot);
    bool SetHudBar(const FString& Slot, float Value, float MaxValue, const FString& Label);
    bool SetTimeOfDay(float Hour);
    double GetTimeOfDay() const;
    bool SetWeather(const FString& WeatherType, float Intensity);
    bool SetTimeScale(float Scale);

private:
    struct FModelHandleEntry
    {
        TWeakObjectPtr<AActor> Actor;
        uint32 PrototypeHandle = 0;
        FString GlbName;
        FString MeshName;
        bool bIsPrototype = false;
        bool bOwnedSpawn = false;
    };

    struct FWorldScriptEntry
    {
        FV3DLuaVM VM;
        bool bHasTick = false;
        uint32 MaxStepsPerTick = 65536;
    };

    friend class UV3DScriptComponent;

    static FString MakeModelLookupKey(const FString& GlbName, const FString& MeshName);
    void RefreshTickState();
    void FinalizeLoadedWorldScript(FName ScriptId, TSharedPtr<FWorldScriptEntry> Entry);
    void CollectGroupActors(uint32 ModelHandle, TArray<AActor*>& OutActors) const;
    template <typename FnType>
    bool ForEachGroupActor(uint32 ModelHandle, FnType&& Fn) const;
    bool ApplyActorMaterial(AActor* Actor, int32 SlotIndex, const FString& MaterialRef);
    bool ApplyActorMaterialScalar(AActor* Actor, int32 SlotIndex, const FString& ParamName, float Value);
    bool ApplyActorMaterialColor(AActor* Actor, int32 SlotIndex, const FString& ParamName, const FLinearColor& Color);
    bool ApplyActorPlayAnimation(AActor* Actor, const FString& AnimName, bool bLoop, float PlayRate,
        float BlendTime = 0.25f, float Weight = 1.0f, int32 Layer = 0);
    bool ApplyActorBlendAnimation(AActor* Actor, const FString& AnimName, float Weight, float BlendTime,
        bool bLoop, float PlayRate, int32 Layer);
    bool ApplyActorStopAnimation(AActor* Actor, float BlendOutTime = 0.25f, int32 Layer = -1);
    bool ApplyActorAnimationRate(AActor* Actor, float PlayRate, int32 Layer = 0);
    bool ApplyActorAnimationWeight(AActor* Actor, float Weight, float BlendTime, int32 Layer);
    bool ApplyActorAddAnimationNotify(AActor* Actor, const FString& AnimName, float TriggerTime,
        const FString& NotifyType, const FString& Payload, bool bNormalized, float Volume, float Pitch);
    bool ApplyActorClearAnimationNotifies(AActor* Actor, const FString& AnimName);
    int32 GetActorAnimationNotifyCount(AActor* Actor, const FString& AnimName) const;
    void TickNativeAnimationNotifies(float DeltaTime);
    void EnsureProjectConfigLoaded() const;
    UMaterialInstanceDynamic* GetOrCreateMID(UMeshComponent* MeshComp, int32 SlotIndex);
    void PruneStaleEntries();

    TMap<FName, TWeakObjectPtr<AActor>> RegisteredTargets;
    TMap<FName, TWeakObjectPtr<AActor>> SpawnedActors;
    TMap<FString, TWeakObjectPtr<AActor>> RegisteredModels;
    TMap<FString, uint32> ModelLookupCache;
    TMap<uint32, FModelHandleEntry> ModelHandles;
    TMap<uint32, TArray<uint32>> PrototypeInstances;
    uint32 NextModelHandle = 1;

    TMap<FObjectKey, TMap<int32, TWeakObjectPtr<UMaterialInstanceDynamic>>> CachedMIDs;
    TArray<TWeakObjectPtr<UV3DScriptComponent>> RegisteredComponents;
    TMap<FName, TSharedPtr<FWorldScriptEntry>> WorldScripts;
    TSharedPtr<const TArray<FName>> CachedTickKeys;
    bool bTickKeysDirty = true;
    bool bAnyWorldScriptTicks = false;

    // Shared cross-script game state
    TMap<FString, double> StateNumbers;
    TMap<FString, FString> StateStrings;
    TMap<FString, bool> StateBools;
    TMap<FString, double> PlayerStatusValues;

    // Registered script modules for require()
    struct FScriptModuleEntry
    {
        TArray<uint8> Bytes;
        bool bIsBinary = false;
        FString ChunkName;
    };
    TMap<FString, FScriptModuleEntry> ScriptModules;

    FString GetStorageFilePath() const;
    void LoadPersistentStorageIfNeeded() const;
    void SavePersistentStorage() const;

    mutable TMap<FString, FString> PersistentStorage;
    mutable bool bStorageLoaded = false;

    // V3DRuntime-native project.json configuration cache
    mutable TSharedPtr<FJsonObject> ProjectConfigJson;
    mutable bool bProjectConfigInitialized = false;

    // V3DRuntime-native mounted module / asset / exposed data registries
    TArray<FV3DRuntimeModuleSummary> NativeMountedModules;
    TArray<FV3DRuntimeAssetSummary> NativeMountedAssets;
    TMap<FString, FString> NativeMountedJsonByUuid;
    TMap<FString, TWeakObjectPtr<UObject>> NativeExposedDataObjects;

    // V3DRuntime-native fallback environment state (used when no host hook is bound)
    double RuntimeTimeOfDayHours = 12.0;
    FString RuntimeWeatherType = TEXT("Clear");
    float RuntimeWeatherIntensity = 0.0f;

    // V3DRuntime-native fallback custom animation notifies for standalone skeletal meshes
    struct FNativeAnimNotify
    {
        FString AnimName;
        FString NotifyType;
        FString Payload;
        float TriggerTime = 0.0f;
        bool bNormalized = false;
        float Volume = 1.0f;
        float Pitch = 1.0f;
    };
    struct FNativeAnimNotifyTrack
    {
        TWeakObjectPtr<AActor> Actor;
        float LastPlayPos = -1.0f;
        TArray<FNativeAnimNotify> Notifies;
    };
    TMap<FObjectKey, FNativeAnimNotifyTrack> NativeAnimNotifies;

    TArray<FString> PendingWorldLoadChatMessages;
    bool bWorldLoadComplete = false;
    bool bWorldShutdownNotified = false;
    bool bLuaPrintToChat = true;
    double LastDeltaTime = 0.0;
    int32 PruneFrameCounter = 0;
    int32 EventDispatchDepth = 0;
    static constexpr int32 MaxEventDispatchDepth = 8;
};
