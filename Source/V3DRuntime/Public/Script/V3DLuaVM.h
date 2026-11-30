// Copyright © 2026 BxKangKi. Licensed under the MIT License.

#pragma once

#include "CoreMinimal.h"
#include "Script/V3DLuaInclude.h"
#include "Format/v3dlua.h"

class AActor;
class UV3DScriptSubsystem;

/** Raycast result returned from UV3DScriptSubsystem::PerformRaycast to Lua scripts. */
struct V3DRUNTIME_API FV3DScriptRaycastHit
{
    bool bHit = false;
    FVector Position = FVector::ZeroVector;
    FVector Normal = FVector::ZeroVector;
    double Distance = 0.0;
    uint32 ModelHandle = 0;
    FString Material;
    TArray<FString> Tags;
    FString PhysicalMaterial;
    TArray<FString> PhysicalMaterialTags;
};

/**
 * Unreal Engine implementation of v3d::lua_api::host_interface.
 * Bridges the portable Lua standard API defined in v3dlua.h to Unreal actors,
 * physics, materials, animations, audio, input, HUD, chat, and shared state.
 */
class V3DRUNTIME_API FV3DUnrealLuaHost final : public v3d::lua_api::host_interface
{
public:
    FV3DUnrealLuaHost() = default;
    FV3DUnrealLuaHost(UV3DScriptSubsystem* InSubsystem, AActor* InSelfActor);

    void Bind(UV3DScriptSubsystem* InSubsystem, AActor* InSelfActor);
    void Reset();

    UV3DScriptSubsystem* GetSubsystem() const { return Subsystem.Get(); }
    AActor* GetSelfActor() const { return SelfActor.Get(); }

    // ---- Model lookup & lifecycle ----
    virtual v3d::lua_api::model_handle find_or_create_model(std::string_view glb_name, std::string_view mesh_name) override;
    virtual bool model_exists(v3d::lua_api::model_handle handle) const override;
    virtual bool set_model_visible(v3d::lua_api::model_handle handle, bool visible) override;
    virtual bool is_model_visible(v3d::lua_api::model_handle handle) const override;
    virtual v3d::lua_api::model_handle spawn_model_instance(
        v3d::lua_api::model_handle template_handle,
        const v3d::dvec3& position,
        const v3d::dvec3& rotation_deg,
        const v3d::dvec3& scale) override;
    virtual bool destroy_model(v3d::lua_api::model_handle handle) override;

    // ---- Model transform ----
    virtual bool set_model_position(v3d::lua_api::model_handle handle, const v3d::dvec3& position) override;
    virtual bool move_model(v3d::lua_api::model_handle handle, const v3d::dvec3& delta) override;
    virtual v3d::dvec3 get_model_position(v3d::lua_api::model_handle handle) const override;
    virtual bool set_model_rotation_deg(v3d::lua_api::model_handle handle, const v3d::dvec3& pitch_yaw_roll) override;
    virtual bool rotate_model_deg(v3d::lua_api::model_handle handle, const v3d::dvec3& delta_deg) override;
    virtual v3d::dvec3 get_model_rotation_deg(v3d::lua_api::model_handle handle) const override;
    virtual bool set_model_scale(v3d::lua_api::model_handle handle, const v3d::dvec3& scale) override;
    virtual v3d::dvec3 get_model_scale(v3d::lua_api::model_handle handle) const override;
    virtual v3d::dvec3 get_model_forward(v3d::lua_api::model_handle handle) const override;
    virtual bool look_at_model(v3d::lua_api::model_handle handle, const v3d::dvec3& target_position) override;

    // ---- Model physics ----
    virtual bool set_model_physics(v3d::lua_api::model_handle handle, bool enabled) override;
    virtual bool add_model_impulse(v3d::lua_api::model_handle handle, const v3d::dvec3& impulse) override;
    virtual bool set_model_velocity(v3d::lua_api::model_handle handle, const v3d::dvec3& velocity) override;
    virtual v3d::dvec3 get_model_velocity(v3d::lua_api::model_handle handle) const override;
    virtual bool set_model_collision(v3d::lua_api::model_handle handle, bool enabled) override;
    virtual bool get_model_collision(v3d::lua_api::model_handle handle) const override;

    // ---- Model material ----
    virtual bool set_model_material(v3d::lua_api::model_handle handle, std::int32_t slot, std::string_view material_ref) override;
    virtual bool set_model_material_scalar(
        v3d::lua_api::model_handle handle,
        std::int32_t slot,
        std::string_view param_name,
        float value) override;
    virtual bool set_model_material_color(
        v3d::lua_api::model_handle handle,
        std::int32_t slot,
        std::string_view param_name,
        const v3d::lua_api::color_rgba& color) override;

    // ---- Model animation ----
    virtual bool play_model_animation(
        v3d::lua_api::model_handle handle,
        std::string_view anim_name,
        bool loop,
        float rate,
        float blend_time = 0.25f,
        float weight = 1.0f,
        std::int32_t layer = 0) override;
    virtual bool blend_model_animation(
        v3d::lua_api::model_handle handle,
        std::string_view anim_name,
        float weight,
        float blend_time,
        bool loop,
        float rate,
        std::int32_t layer) override;
    virtual bool stop_model_animation(
        v3d::lua_api::model_handle handle,
        float blend_out_time = 0.25f,
        std::int32_t layer = -1) override;
    virtual bool set_model_animation_rate(
        v3d::lua_api::model_handle handle,
        float rate,
        std::int32_t layer = 0) override;
    virtual bool set_model_animation_weight(
        v3d::lua_api::model_handle handle,
        float weight,
        float blend_time,
        std::int32_t layer) override;

    // ---- Player ----
    virtual v3d::dvec3 get_player_position() const override;
    virtual bool set_player_position(const v3d::dvec3& position) override;
    virtual v3d::dvec3 get_player_rotation_deg() const override;
    virtual bool set_player_rotation_deg(const v3d::dvec3& pitch_yaw_roll) override;
    virtual v3d::dvec3 get_player_forward() const override;
    virtual v3d::dvec3 get_player_velocity() const override;
    virtual bool add_player_impulse(const v3d::dvec3& impulse) override;
    virtual std::vector<v3d::lua_api::player_character_info> get_player_characters() const override;
    virtual std::string get_current_player_character() const override;
    virtual bool switch_player_character(std::string_view selector) override;
    virtual bool switch_next_player_character() override;
    virtual bool is_player_switching_allowed() const override;

    // ---- World ----
    virtual double get_world_time() const override;
    virtual double get_time_of_day() const override;
    virtual bool set_time_of_day(float hours) override;
    virtual bool set_weather(std::string_view weather_name, float intensity) override;
    virtual bool set_time_scale(float scale) override;
    virtual void emit_event(std::string_view event_name) override;
    virtual bool raycast(
        const v3d::dvec3& origin,
        const v3d::dvec3& direction,
        double max_distance,
        v3d::lua_api::raycast_hit& out_hit) const override;
    virtual bool spawn_object(
        std::string_view name,
        std::string_view asset_ref,
        const v3d::dvec3& position,
        const v3d::dvec3& rotation_deg,
        const v3d::dvec3& scale) override;
    virtual bool destroy_object(std::string_view name) override;

    // ---- Sound ----
    virtual bool play_sound_at(std::string_view sound_name, const v3d::dvec3& position) override;
    virtual bool play_sound_2d(std::string_view sound_name, float volume, float pitch) override;

    // ---- Input ----
    virtual bool is_key_down(std::string_view key_name) const override;
    virtual bool is_key_pressed(std::string_view key_name) const override;

    // ---- HUD & Chat ----
    virtual bool show_hud_message(std::string_view text, float duration_seconds) override;
    virtual bool set_hud_text(std::string_view key, std::string_view text) override;
    virtual bool clear_hud_text(std::string_view key) override;
    virtual bool set_hud_bar(std::string_view key, float value, float max_value, std::string_view label) override;
    virtual bool send_chat_message(std::string_view text) override;

    // ---- Shared state ----
    virtual bool set_state_number(std::string_view key, double value) override;
    virtual double get_state_number(std::string_view key, double default_value) const override;
    virtual bool set_state_string(std::string_view key, std::string_view value) override;
    virtual std::string get_state_string(std::string_view key, std::string_view default_value) const override;
    virtual bool set_state_bool(std::string_view key, bool value) override;
    virtual bool get_state_bool(std::string_view key, bool default_value) const override;
    virtual bool has_state_key(std::string_view key) const override;
    virtual bool clear_state_key(std::string_view key) override;
    virtual void clear_all_state() override;

    // ---- Logging & Print Settings ----
    virtual void log_message(std::string_view message) override;
    virtual bool is_print_to_chat_enabled() const override;
    virtual bool set_print_to_chat_enabled(bool enabled) override;


    // ---- Module loader for require() ----
    virtual bool load_module_source(std::string_view module_name,
                                    std::string& out_bytes,
                                    bool& out_is_bytecode,
                                    std::string& out_chunk_name) const override;

    // ---- Extended Player APIs ----
    virtual bool is_player_paused() const override;
    virtual bool set_player_paused(bool paused) override;
    virtual float get_player_health() const override;
    virtual bool set_player_health(float health) override;
    virtual float get_player_max_health() const override;
    virtual bool set_player_max_health(float max_health) override;
    virtual bool heal_player(float amount) override;
    virtual bool damage_player(float amount) override;
    virtual bool kill_player() override;
    virtual bool respawn_player() override;
    virtual float get_player_mass() const override;
    virtual bool set_player_mass(float mass_kg) override;
    virtual float get_player_strength() const override;
    virtual bool set_player_strength(float strength) override;
    virtual float get_player_speed() const override;
    virtual bool is_player_crouching() const override;
    virtual bool is_player_sprinting() const override;
    virtual bool is_player_swimming() const override;
    virtual bool is_player_grounded() const override;
    virtual bool is_player_in_vehicle() const override;
    virtual bool is_player_ragdoll() const override;
    virtual bool is_player_flying() const override;
    virtual std::string get_player_game_mode() const override;
    virtual bool set_player_game_mode(std::string_view mode) override;
    virtual double get_player_status(std::string_view key, double default_value) const override;
    virtual bool set_player_status(std::string_view key, double value) override;
    virtual bool has_player_status(std::string_view key) const override;
    virtual bool remove_player_status(std::string_view key) override;

    // ---- Extended World APIs ----
    virtual bool is_world_paused() const override;
    virtual bool set_world_paused(bool paused) override;
    virtual std::string get_world_name() const override;
    virtual double get_world_gravity() const override;
    virtual bool is_ocean_enabled() const override;
    virtual double get_ocean_height() const override;
    virtual std::string get_weather_name() const override;
    virtual float get_weather_intensity() const override;
    virtual float get_time_scale() const override;
    virtual double get_delta_time() const override;
    virtual double get_fps() const override;
    virtual bool is_multiplayer() const override;
    virtual std::int32_t get_player_count() const override;
    virtual std::vector<v3d::lua_api::model_handle> get_all_model_handles() const override;

    // ---- Parallel batch APIs ----
    virtual std::int32_t get_parallel_thread_count() const override;
    virtual void raycast_batch(const std::vector<v3d::dvec3>& origins,
                               const std::vector<v3d::dvec3>& directions,
                               double max_distance,
                               std::vector<v3d::lua_api::raycast_hit>& out_hits) const override;
    virtual void distance_batch(const std::vector<v3d::dvec3>& positions,
                                const v3d::dvec3& origin,
                                std::vector<double>& out_distances) const override;

    // ---- Per-model delta time (`model.dt`) ----
    virtual double get_model_delta_time(v3d::lua_api::model_handle handle) const override;

    // ---- Global & Instance Tags ----
    virtual bool add_instance_tag(v3d::lua_api::model_handle handle, std::string_view tag) override;
    virtual bool remove_instance_tag(v3d::lua_api::model_handle handle, std::string_view tag) override;
    virtual bool has_instance_tag(v3d::lua_api::model_handle handle, std::string_view tag) const override;
    virtual std::vector<std::string> get_instance_tags(v3d::lua_api::model_handle handle) const override;
    virtual std::vector<v3d::lua_api::model_handle> find_models_by_instance_tag(std::string_view tag) const override;
    virtual bool has_global_tag(v3d::lua_api::model_handle handle, std::string_view tag) const override;
    virtual std::vector<std::string> get_global_tags(v3d::lua_api::model_handle handle) const override;
    virtual std::vector<v3d::lua_api::model_handle> find_models_by_global_tag(std::string_view tag) const override;
    virtual std::vector<v3d::lua_api::model_handle> find_models_by_tag(std::string_view tag) const override;

    virtual std::vector<v3d::lua_api::tagged_surface_info> tag_get_surfaces(
        std::string_view tag,
        const v3d::dvec3& near_pos,
        double max_radius_cm,
        std::size_t max_count) const override;

    // ---- AI Navigation (NavMesh) ----
    virtual bool nav_move_to(v3d::lua_api::model_handle handle, const v3d::dvec3& target, float speed_cm_s,
                             float acceptance_radius_cm) override;
    virtual bool nav_stop(v3d::lua_api::model_handle handle) override;
    virtual bool nav_is_moving(v3d::lua_api::model_handle handle) const override;
    virtual bool nav_find_path(const v3d::dvec3& from, const v3d::dvec3& to,
                               std::vector<v3d::dvec3>& out_points) const override;

    // ---- AI / Neural Inference ----
    virtual std::vector<std::string> ai_list_models() const override;
    virtual std::string ai_backend_info() const override;
    virtual v3d::lua_api::ai_model_handle ai_load_model(std::string_view model_name, std::string_view accel_hint) override;
    virtual bool ai_unload_model(v3d::lua_api::ai_model_handle handle) override;
    virtual bool ai_infer(v3d::lua_api::ai_model_handle handle, const std::vector<float>& input,
                          std::vector<float>& out_output) override;
    virtual bool ai_encode(v3d::lua_api::ai_model_handle handle, const std::vector<float>& input,
                           std::vector<float>& out_latent) override;
    virtual bool ai_decode(v3d::lua_api::ai_model_handle handle, const std::vector<float>& latent,
                           std::vector<float>& out_output) override;

    // ---- Standalone Game APIs (Camera, Storage, Physics Overlap, System Control) ----
    virtual v3d::dvec3 camera_get_position() const override;
    virtual v3d::dvec3 camera_get_rotation_deg() const override;
    virtual float camera_get_fov() const override;
    virtual bool camera_set_fov(float fov_deg) override;
    virtual bool camera_shake(float intensity, float duration_sec) override;
    virtual bool storage_set_string(std::string_view key, std::string_view value) override;
    virtual std::string storage_get_string(std::string_view key, std::string_view default_value) const override;
    virtual bool storage_has_key(std::string_view key) const override;
    virtual bool storage_delete_key(std::string_view key) override;
    virtual std::vector<v3d::lua_api::model_handle> physics_overlap_sphere(const v3d::dvec3& center, double radius_cm) const override;
    virtual bool system_quit_world() override;
    virtual bool system_load_world(std::string_view world_name) override;

    // ---- Blend shape / morph target (expression) controls ----
    virtual bool set_model_blend_shape(v3d::lua_api::model_handle handle, std::string_view morph_name, float weight, float duration_sec) override;
    virtual float get_model_blend_shape(v3d::lua_api::model_handle handle, std::string_view morph_name) const override;
    virtual std::vector<std::string> list_model_blend_shapes(v3d::lua_api::model_handle handle) const override;
    virtual bool clear_model_blend_shapes(v3d::lua_api::model_handle handle, float duration_sec) override;
    virtual bool trigger_model_blend_shape_event(v3d::lua_api::model_handle handle, std::string_view event_name, float duration_sec) override;
    virtual bool set_player_blend_shape(std::string_view morph_name, float weight, float duration_sec) override;
    virtual float get_player_blend_shape(std::string_view morph_name) const override;
    virtual std::vector<std::string> list_player_blend_shapes() const override;
    virtual bool clear_player_blend_shapes(float duration_sec) override;
    virtual bool trigger_player_blend_shape_event(std::string_view event_name, float duration_sec) override;

private:
    TWeakObjectPtr<UV3DScriptSubsystem> Subsystem;
    TWeakObjectPtr<AActor> SelfActor;
};

/** Portable Lua 5.5 bytecode compiler & V3D container ('LUAC') codec. */
class V3DRUNTIME_API FV3DLuaCompiler
{
public:
    static bool IsLuaAvailable();

    /** Compiles UTF-8 Lua 5.5 source text into a V3D-framed ('LUAC') binary chunk. */
    static bool CompileSourceToV3DBinary(
        const FString& Source,
        const FString& ChunkName,
        TArray<uint8>& OutBinaryBytes,
        FString& OutError,
        bool bStripDebug = false);

    /** Extracts raw Lua 5.5 bytecode from a version 1 LUAC frame. */
    static bool DecodeV3DBinary(
        const TArray<uint8>& BinaryBytes,
        TArray<uint8>& OutRawPayload,
        FString& OutError);
};

/**
 * Sandboxed Lua 5.5 virtual machine instance bound to v3d::lua_api::host_interface
 * (backed by FV3DUnrealLuaHost in Unreal Engine).
 * Binds all standard APIs defined in v3d::lua_api (`model()`, `m.transform.translate()`,
 * `player`, `world`, `sound`, `input`, `hud`, `chat`, `state`, `timer`, `vec3`, `expose`)
 * with per-invocation instruction-budget guards.
 */
class V3DRUNTIME_API FV3DLuaVM
{
public:
    FV3DLuaVM() = default;
    ~FV3DLuaVM();

    FV3DLuaVM(const FV3DLuaVM&) = delete;
    FV3DLuaVM& operator=(const FV3DLuaVM&) = delete;
    FV3DLuaVM(FV3DLuaVM&& Other) noexcept;
    FV3DLuaVM& operator=(FV3DLuaVM&& Other) noexcept;

    bool IsLoaded() const { return bLoaded && L != nullptr; }
    bool HasTickHandlers() const { return bHasModelTick || ModelTickRefs.Num() > 0 || SystemTickRefs.Num() > 0 || Timers.Num() > 0; }

    void Reset();

    bool LoadSource(
        UV3DScriptSubsystem* InSubsystem,
        AActor* InSelfActor,
        const FString& ChunkName,
        const FString& Source,
        uint32 MaxInstructions,
        FString& OutError);

    bool LoadBinary(
        UV3DScriptSubsystem* InSubsystem,
        AActor* InSelfActor,
        const FString& ChunkName,
        const TArray<uint8>& BinaryBytes,
        uint32 MaxInstructions,
        FString& OutError);

    bool InvokeStart(uint32 MaxInstructions, FString& OutError);
    bool InvokeTick(float DeltaTime, uint32 MaxInstructions, FString& OutError);
    bool InvokeDestroy(uint32 MaxInstructions, FString& OutError);
    bool InvokeSystemAwake(uint32 MaxInstructions, FString& OutError);
    bool InvokeSystemStart(uint32 MaxInstructions, FString& OutError);
    bool InvokeSystemDestroy(uint32 MaxInstructions, FString& OutError);
    bool InvokeSystemExit(uint32 MaxInstructions, FString& OutError);
    bool InvokeEvent(const FString& EventName, uint32 MaxInstructions, FString& OutError);
    bool InvokeInteract(uint32 ModelHandle, uint32 MaxInstructions, FString& OutError);
    bool InvokeOverlap(uint32 ModelHandle, bool bEnter, uint32 MaxInstructions, FString& OutError);

    /** Invokes a Lua function registered via `expose("name", fn)`. */
    bool InvokeExposedFunction(
        const FString& FunctionName,
        const TArray<FString>& Args,
        uint32 MaxInstructions,
        FString& OutResult,
        FString& OutError);

    void CollectExposedFunctionNames(TArray<FString>& OutNames) const;
    bool HasExposedFunction(const FString& FunctionName) const;

    bool GetNumberGlobal(const FString& Name, double& OutValue) const;
    bool SetNumberGlobal(const FString& Name, double Value);
    bool GetVectorGlobal(const FString& Name, FVector& OutValue) const;
    bool SetVectorGlobal(const FString& Name, const FVector& Value);
    bool GetBoolGlobal(const FString& Name, bool& OutValue) const;
    bool SetBoolGlobal(const FString& Name, bool Value);

    v3d::lua_api::host_interface* GetHost() const { return Host; }
    UV3DScriptSubsystem* GetSubsystem() const { return OwnedHost.IsValid() ? OwnedHost->GetSubsystem() : nullptr; }
    AActor* GetSelfActor() const { return OwnedHost.IsValid() ? OwnedHost->GetSelfActor() : nullptr; }

    // Internal callback registration helpers used by C closures
    int32 RegisterTimer(double DelaySeconds, bool bRepeat, int32 LuaFuncRef);
    bool CancelTimer(int32 TimerId);
    void RegisterModelCallback(v3d::lua_api::model_handle ModelHandle, v3d::lua_api::model_callback_kind Kind, int32 LuaFuncRef);
    void RegisterSystemCallback(v3d::lua_api::system_callback_kind Kind, int32 LuaFuncRef);
    void RegisterCustomEventCallback(const FString& EventName, int32 LuaFuncRef);
    void RegisterExposedFunction(const FString& FunctionName, int32 LuaFuncRef);
    // Bound model table lifecycle (returned via `return ModelTable`).

private:
    struct FLuaTimerEntry
    {
        int32 Id = 0;
        double Interval = 0.0;
        double Remaining = 0.0;
        bool bRepeat = false;
        int32 FuncRef = -1; // LUA_NOREF
    };

    bool InitializeState(UV3DScriptSubsystem* InSubsystem, AActor* InSelfActor, FString& OutError);
    void RegisterBuiltins();
    bool ExecuteLoadedChunk(uint32 MaxInstructions, FString& OutError);
    bool ProtectedCall(int32 NumArgs, int32 NumResults, uint32 MaxInstructions, FString& OutError);
    void UnrefAllCallbacks();

    lua_State* L = nullptr;
    TUniquePtr<FV3DUnrealLuaHost> OwnedHost;
    v3d::lua_api::host_interface* Host = nullptr;
    struct FBoundModelEntry
    {
        uint32 Handle = 0;
        int32 TableRef = -1;     // LUA_NOREF
        int32 StartRef = -1;
        int32 TickRef = -1;
        int32 DestroyRef = -1;
        int32 InteractRef = -1;
        int32 EnterRef = -1;
        int32 ExitRef = -1;
        int32 EventRef = -1;
    };

    void BindReturnedModelTable(int32 StackIdx);
    void RegisterRequireSearcher();

    bool bLoaded = false;
    bool bHasModelTick = false;
    bool bSystemAwakeInvoked = false;
    bool bSystemStartInvoked = false;
    bool bModelStartInvoked = false;

    TArray<FBoundModelEntry> BoundModels;
    TArray<int32> SystemAwakeRefs;
    TArray<int32> SystemStartRefs;
    TArray<int32> SystemTickRefs;
    TArray<int32> SystemDestroyRefs;
    TArray<int32> SystemExitRefs;
    TMap<uint32, TArray<int32>> ModelTickRefs;
    TMap<uint32, TArray<int32>> ModelInteractRefs;
    TMap<uint32, TArray<int32>> ModelEnterRefs;
    TMap<uint32, TArray<int32>> ModelExitRefs;
    TMap<FString, TArray<int32>> CustomEventRefs;
    TMap<FString, int32> ExposedFunctions;
    TArray<FLuaTimerEntry> Timers;
    bool bDispatchingTimers = false;
    bool bTimersCancelled = false;
    int32 NextTimerId = 1;
};
