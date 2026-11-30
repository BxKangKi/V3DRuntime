// Copyright © 2026 BxKangKi. Licensed under the MIT License.

#pragma once

#include "CoreMinimal.h"
#include "Format/v3d.h"
#include "Subsystems/WorldSubsystem.h"
#include "UObject/ObjectKey.h"
#include "V3DScriptSubsystem.generated.h"

class AActor;
class UMaterialInstanceDynamic;
class UMeshComponent;
class UV3DScriptComponent;

/**
 * World-scoped V3S (Virtual 3D Script) runtime subsystem.
 * Manages model-centric handles (`model cube = find("Glb", "Mesh")`), shared game state,
 * native timers, spatial raycasts, HUD/environment hooks, and explicit callback execution
 * (`cube.tick(fn)`, `cube.interact(fn)`, etc.) with zero dangling pointers.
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

    // Model-centric registration & lookup (`model m = find("GlbName", "MeshName")`)
    UFUNCTION(BlueprintCallable, Category="V3D|Script")
    void RegisterModelActor(const FString& GlbName, const FString& MeshName, AActor* Actor);

    UFUNCTION(BlueprintCallable, Category="V3D|Script")
    void UnregisterModelActor(const FString& GlbName, const FString& MeshName);

    UFUNCTION(BlueprintCallable, Category="V3D|Script")
    void UnregisterActor(AActor* Actor);

    // Legacy target registration & lookup
    UFUNCTION(BlueprintCallable, Category="V3D|Script")
    void RegisterTarget(FName TargetName, AActor* Actor);

    UFUNCTION(BlueprintCallable, Category="V3D|Script")
    void UnregisterTarget(FName TargetName);

    UFUNCTION(BlueprintPure, Category="V3D|Script")
    AActor* ResolveTarget(const FString& TargetName, AActor* SelfActor = nullptr) const;

    // World-level V3S scripts
    UFUNCTION(BlueprintCallable, Category="V3D|Script")
    bool LoadWorldScriptSource(FName ScriptId, const FString& Source, FString& OutError);

    bool LoadWorldScriptSourceWithResolver(FName ScriptId, const FString& Source,
                                           const v3d::v3s::import_resolver_fn& Resolver, FString& OutError);

    UFUNCTION(BlueprintCallable, Category="V3D|Script")
    bool LoadWorldScriptBinary(FName ScriptId, const TArray<uint8>& BinaryBytes, FString& OutError);

    UFUNCTION(BlueprintCallable, Category="V3D|Script")
    void UnloadWorldScript(FName ScriptId);

    UFUNCTION(BlueprintCallable, Category="V3D|Script")
    void UnloadAllWorldScripts();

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
                        v3d::v3s::host_interface::raycast_hit& OutHit) const;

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
    bool PlayModelGroupAnimation(uint32 ModelHandle, const FString& AnimName, bool bLoop, float PlayRate);
    bool StopModelGroupAnimation(uint32 ModelHandle);
    bool SetModelGroupAnimationRate(uint32 ModelHandle, float PlayRate);

    // Legacy string-target primitives
    bool SetTargetPosition(const FString& TargetName, AActor* SelfActor, const FVector& Position);
    bool MoveTarget(const FString& TargetName, AActor* SelfActor, const FVector& Delta);
    bool SetTargetRotation(const FString& TargetName, AActor* SelfActor, const FVector& PitchYawRollDeg);
    bool RotateTarget(const FString& TargetName, AActor* SelfActor, const FVector& DeltaPitchYawRollDeg);
    bool SetTargetScale(const FString& TargetName, AActor* SelfActor, const FVector& Scale);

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
        v3d::v3s::vm VM;
        bool bHasTick = false;
        uint32 MaxStepsPerTick = 16384;
    };

    class FUnrealScriptHost final : public v3d::v3s::host_interface
    {
    public:
        FUnrealScriptHost(UV3DScriptSubsystem* InSubsystem, AActor* InSelfActor)
            : Subsystem(InSubsystem), SelfActor(InSelfActor) {}

        // Global queries
        virtual v3d::dvec3 get_player_pos() const override;
        virtual double get_time() const override;

        // Model-centric handle API
        virtual std::uint32_t find_model(std::string_view glb_name, std::string_view mesh_name) override;
        virtual std::uint32_t spawn_model_instance(std::uint32_t proto_handle,
                                                   const v3d::dvec3& pos, const v3d::dvec3& rot_deg, const v3d::dvec3& scale) override;
        virtual v3d::dvec3 get_model_pos(std::uint32_t handle) const override;
        virtual bool set_model_pos(std::uint32_t handle, const v3d::dvec3& pos) override;
        virtual bool move_model(std::uint32_t handle, const v3d::dvec3& delta) override;
        virtual v3d::dvec3 get_model_rot(std::uint32_t handle) const override;
        virtual bool set_model_rot(std::uint32_t handle, const v3d::dvec3& pyr_deg) override;
        virtual bool rotate_model(std::uint32_t handle, const v3d::dvec3& delta_pyr_deg) override;
        virtual v3d::dvec3 get_model_scale(std::uint32_t handle) const override;
        virtual bool set_model_scale(std::uint32_t handle, const v3d::dvec3& scale) override;
        virtual v3d::dvec3 get_model_forward(std::uint32_t handle) const override;
        virtual bool get_model_visible(std::uint32_t handle) const override;
        virtual bool set_model_visible(std::uint32_t handle, bool visible) override;
        virtual bool get_model_collision(std::uint32_t handle) const override;
        virtual bool set_model_collision(std::uint32_t handle, bool enabled) override;
        virtual bool set_model_material(std::uint32_t handle, std::int32_t slot, std::string_view material_ref) override;
        virtual bool set_model_material_scalar(std::uint32_t handle, std::int32_t slot, std::string_view param, float val) override;
        virtual bool set_model_material_color(std::uint32_t handle, std::int32_t slot, std::string_view param, const v3d::vec4& rgba) override;
        virtual bool play_model_anim(std::uint32_t handle, std::string_view anim_name, bool loop, float play_rate) override;
        virtual bool stop_model_anim(std::uint32_t handle) override;
        virtual bool set_model_anim_rate(std::uint32_t handle, float play_rate) override;
        virtual bool add_model_impulse(std::uint32_t handle, const v3d::dvec3& impulse) override;
        virtual bool set_model_physics(std::uint32_t handle, bool enabled) override;
        virtual bool set_model_velocity(std::uint32_t handle, const v3d::dvec3& vel) override;
        virtual v3d::dvec3 get_model_velocity(std::uint32_t handle) const override;
        virtual bool destroy_model(std::uint32_t handle) override;
        virtual bool model_exists(std::uint32_t handle) const override;

        // Legacy string-target queries & commands
        virtual v3d::dvec3 get_pos(std::string_view target) const override;
        virtual v3d::dvec3 get_rot(std::string_view target) const override;
        virtual v3d::dvec3 get_scale(std::string_view target) const override;
        virtual v3d::dvec3 get_forward(std::string_view target) const override;
        virtual bool exists(std::string_view target) const override;
        virtual bool set_pos(std::string_view target, const v3d::dvec3& pos) override;
        virtual bool move(std::string_view target, const v3d::dvec3& delta) override;
        virtual bool set_rot(std::string_view target, const v3d::dvec3& pyr_deg) override;
        virtual bool rotate(std::string_view target, const v3d::dvec3& delta_pyr_deg) override;
        virtual bool set_scale(std::string_view target, const v3d::dvec3& scale) override;
        virtual bool spawn(std::string_view name, std::string_view asset_ref,
                           const v3d::dvec3& pos, const v3d::dvec3& rot_deg, const v3d::dvec3& scale) override;
        virtual bool destroy(std::string_view target) override;
        virtual bool set_visible(std::string_view target, bool visible) override;
        virtual bool set_collision(std::string_view target, bool enabled) override;
        virtual bool set_material(std::string_view target, std::int32_t slot, std::string_view material_ref) override;
        virtual bool set_material_scalar(std::string_view target, std::int32_t slot, std::string_view param, float val) override;
        virtual bool set_material_color(std::string_view target, std::int32_t slot, std::string_view param, const v3d::vec4& rgba) override;
        virtual bool play_anim(std::string_view target, std::string_view anim_name, bool loop, float play_rate) override;
        virtual bool stop_anim(std::string_view target) override;
        virtual bool set_anim_rate(std::string_view target, float play_rate) override;

        // Audio, Physics, Events & Logging
        virtual bool play_sound(std::string_view sound_name, const v3d::dvec3& pos) override;
        virtual bool play_sound_2d(std::string_view sound_name, float volume, float pitch) override;
        virtual bool add_impulse(std::string_view target, const v3d::dvec3& impulse) override;
        virtual bool emit_event(std::string_view event_name) override;
        virtual void log(std::string_view message) override;

        // Input & Player Control
        virtual bool is_key_down(std::string_view key_name) const override;
        virtual bool is_key_pressed(std::string_view key_name) const override;
        virtual v3d::dvec3 get_player_rot() const override;
        virtual v3d::dvec3 get_player_forward() const override;
        virtual v3d::dvec3 get_player_velocity() const override;
        virtual bool set_player_pos(const v3d::dvec3& pos) override;
        virtual bool set_player_rot(const v3d::dvec3& pyr_deg) override;
        virtual bool add_player_impulse(const v3d::dvec3& impulse) override;

        // Spatial Raycast
        virtual bool raycast(const v3d::dvec3& origin, const v3d::dvec3& dir, double max_dist, raycast_hit& out_hit) override;

        // Shared Game State
        virtual bool set_state_num(std::string_view key, double val) override;
        virtual bool set_state_str(std::string_view key, std::string_view val) override;
        virtual bool set_state_bool(std::string_view key, bool val) override;
        virtual double get_state_num(std::string_view key, double def_val) const override;
        virtual std::string get_state_str(std::string_view key, std::string_view def_val) const override;
        virtual bool get_state_bool(std::string_view key, bool def_val) const override;
        virtual bool has_state(std::string_view key) const override;
        virtual bool clear_state(std::string_view key) override;

        // HUD / UI & World / Environment
        virtual bool show_message(std::string_view text, float duration) override;
        virtual bool set_hud_text(std::string_view slot, std::string_view text) override;
        virtual bool clear_hud_text(std::string_view slot) override;
        virtual bool set_hud_bar(std::string_view slot, float value, float max_value, std::string_view label) override;
        virtual bool set_time_of_day(float hour) override;
        virtual double get_time_of_day() const override;
        virtual bool set_weather(std::string_view type, float intensity) override;
        virtual bool set_time_scale(float scale) override;

    private:
        TWeakObjectPtr<UV3DScriptSubsystem> Subsystem;
        TWeakObjectPtr<AActor> SelfActor;
    };

    friend class UV3DScriptComponent;

    static FString MakeModelLookupKey(const FString& GlbName, const FString& MeshName);
    bool LoadWorldScriptProgram(FName ScriptId, std::shared_ptr<v3d::v3s::program> Program, FString& OutError);
    void RefreshTickState();
    void CollectGroupActors(uint32 ModelHandle, TArray<AActor*>& OutActors) const;
    bool ApplyActorMaterial(AActor* Actor, int32 SlotIndex, const FString& MaterialRef);
    bool ApplyActorMaterialScalar(AActor* Actor, int32 SlotIndex, const FString& ParamName, float Value);
    bool ApplyActorMaterialColor(AActor* Actor, int32 SlotIndex, const FString& ParamName, const FLinearColor& Color);
    bool ApplyActorPlayAnimation(AActor* Actor, const FString& AnimName, bool bLoop, float PlayRate);
    bool ApplyActorStopAnimation(AActor* Actor);
    bool ApplyActorAnimationRate(AActor* Actor, float PlayRate);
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
    TMap<FName, TUniquePtr<FWorldScriptEntry>> WorldScripts;
    TArray<FName> CachedTickKeys;
    bool bTickKeysDirty = true;
    bool bAnyWorldScriptTicks = false;

    // Shared cross-script game state
    TMap<FString, double> StateNumbers;
    TMap<FString, FString> StateStrings;
    TMap<FString, bool> StateBools;

    int32 EventDispatchDepth = 0;
    static constexpr int32 MaxEventDispatchDepth = 8;
};
