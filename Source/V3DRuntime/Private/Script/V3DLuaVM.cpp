// Copyright © 2026 BxKangKi. Licensed under the MIT License.

#include "Script/V3DLuaVM.h"
#include "System/V3DRuntimeCustomNodes.h"
#include "Async/ParallelFor.h"

#include "Format/v3dlua.h"
#include "GameFramework/Actor.h"
#include "HAL/UnrealMemory.h"
#include "Script/V3DScriptSubsystem.h"
#include "System/StringHelper.h"
#include "System/V3DTagSubsystem.h"
#include "System/V3DAINavigationSubsystem.h"
#include "System/V3DAISubsystem.h"
#include "Engine/World.h"

DEFINE_LOG_CATEGORY_STATIC(LogV3DLua, Log, All);

namespace
{
    inline FVector ToFVector(const v3d::dvec3& V)
    {
        return FVector(V.x, V.y, V.z);
    }

    inline v3d::dvec3 FromFVector(const FVector& V)
    {
        return v3d::dvec3{static_cast<double>(V.X), static_cast<double>(V.Y), static_cast<double>(V.Z)};
    }

    inline FString FromView(std::string_view Text)
    {
        return Text.empty() ? FString() : FStringHelper::FromUtf8(Text);
    }

#if WITH_V3D_LUA
    constexpr const char* kVMRegistryKey = "V3D_LuaVM_Ptr";

    FV3DLuaVM* GetVMFromState(lua_State* L)
    {
        if (!L) return nullptr;
        lua_getfield(L, LUA_REGISTRYINDEX, kVMRegistryKey);
        FV3DLuaVM* VM = static_cast<FV3DLuaVM*>(lua_touserdata(L, -1));
        lua_pop(L, 1);
        return VM;
    }

    v3d::lua_api::host_interface* GetHostFromState(lua_State* L)
    {
        FV3DLuaVM* VM = GetVMFromState(L);
        return VM ? VM->GetHost() : nullptr;
    }

    void LuaInstructionBudgetHook(lua_State* L, lua_Debug* /*ar*/)
    {
        luaL_error(L, "Lua script exceeded per-invocation instruction budget");
    }

    int LuaDumpWriter(lua_State* /*L*/, const void* Data, size_t Size, void* UserData)
    {
        auto* OutBytes = static_cast<TArray<uint8>*>(UserData);
        if (!OutBytes || (!Data && Size > 0)) return 1;
        if (Size > v3d::limits::max_script_bytes
            || static_cast<size_t>(OutBytes->Num()) > v3d::limits::max_script_bytes - Size)
        {
            return 1;
        }
        if (Size > 0)
        {
            const int32 OldLen = OutBytes->Num();
            OutBytes->AddUninitialized(static_cast<int32>(Size));
            FMemory::Memcpy(OutBytes->GetData() + OldLen, Data, Size);
        }
        return 0;
    }

    // Allows both dot syntax `m.transform.translate(x, y, z)` and colon syntax `m.transform:translate(x, y, z)`.
    int FirstArgIndex(lua_State* L)
    {
        return (lua_gettop(L) >= 1 && lua_istable(L, 1)) ? 2 : 1;
    }

    std::string_view ReadLuaStringView(lua_State* L, int Index, std::string_view DefaultVal = {})
    {
        if (Index > lua_gettop(L) || lua_isnoneornil(L, Index))
        {
            return DefaultVal;
        }
        size_t Len = 0;
        const char* Str = lua_tolstring(L, Index, &Len);
        if (!Str) return DefaultVal;
        return std::string_view(Str, Len);
    }

    FString ReadLuaString(lua_State* L, int Index, const TCHAR* DefaultVal = TEXT(""))
    {
        const std::string_view View = ReadLuaStringView(L, Index);
        return View.empty() ? FString(DefaultVal) : FStringHelper::FromUtf8(View);
    }

    double ReadLuaNumber(lua_State* L, int Index, double DefaultVal = 0.0)
    {
        if (Index > lua_gettop(L) || lua_isnoneornil(L, Index)) return DefaultVal;
        int IsNum = 0;
        const double Val = lua_tonumberx(L, Index, &IsNum);
        return (IsNum && FMath::IsFinite(Val)) ? Val : DefaultVal;
    }

    bool ReadLuaBool(lua_State* L, int Index, bool DefaultVal = false)
    {
        if (Index > lua_gettop(L) || lua_isnoneornil(L, Index)) return DefaultVal;
        return lua_toboolean(L, Index) != 0;
    }

    // Reads either (x, y, z) numbers OR a single vec3 table {x, y, z} starting at StartIndex.
    v3d::dvec3 ReadLuaDVec3(lua_State* L, int StartIndex, const v3d::dvec3& DefaultVal = v3d::dvec3{})
    {
        using namespace v3d::lua_api;
        if (StartIndex <= lua_gettop(L) && lua_istable(L, StartIndex))
        {
            lua_getfield(L, StartIndex, vec3_fields::x);
            const double X = ReadLuaNumber(L, -1, DefaultVal.x);
            lua_pop(L, 1);
            lua_getfield(L, StartIndex, vec3_fields::y);
            const double Y = ReadLuaNumber(L, -1, DefaultVal.y);
            lua_pop(L, 1);
            lua_getfield(L, StartIndex, vec3_fields::z);
            const double Z = ReadLuaNumber(L, -1, DefaultVal.z);
            lua_pop(L, 1);
            return v3d::dvec3{X, Y, Z};
        }
        return v3d::dvec3{
            ReadLuaNumber(L, StartIndex, DefaultVal.x),
            ReadLuaNumber(L, StartIndex + 1, DefaultVal.y),
            ReadLuaNumber(L, StartIndex + 2, DefaultVal.z)};
    }

    int PushLuaDVec3(lua_State* L, const v3d::dvec3& V)
    {
        lua_pushnumber(L, V.x);
        lua_pushnumber(L, V.y);
        lua_pushnumber(L, V.z);
        return 3;
    }

    void PushVec3Table(lua_State* L, const v3d::dvec3& V)
    {
        using namespace v3d::lua_api;
        lua_createtable(L, 0, 3);
        lua_pushnumber(L, V.x); lua_setfield(L, -2, vec3_fields::x);
        lua_pushnumber(L, V.y); lua_setfield(L, -2, vec3_fields::y);
        lua_pushnumber(L, V.z); lua_setfield(L, -2, vec3_fields::z);
        luaL_setmetatable(L, vec3_fields::metatable);
    }

    v3d::lua_api::model_handle GetUpvalueHandle(lua_State* L)
    {
        return static_cast<v3d::lua_api::model_handle>(lua_tointeger(L, lua_upvalueindex(1)));
    }

    void PushModelObject(lua_State* L, v3d::lua_api::model_handle Handle);

    // ---- vec3 metamethods (pure v3d::lua_api math) ----
    int Lua_Vec3New(lua_State* L)
    {
        const double X = ReadLuaNumber(L, 1, 0.0);
        const double Y = ReadLuaNumber(L, 2, 0.0);
        const double Z = ReadLuaNumber(L, 3, 0.0);
        PushVec3Table(L, v3d::dvec3{X, Y, Z});
        return 1;
    }

    int Lua_Vec3Add(lua_State* L)
    {
        const v3d::dvec3 A = ReadLuaDVec3(L, 1);
        const v3d::dvec3 B = ReadLuaDVec3(L, 2);
        PushVec3Table(L, v3d::dvec3{A.x + B.x, A.y + B.y, A.z + B.z});
        return 1;
    }

    int Lua_Vec3Sub(lua_State* L)
    {
        const v3d::dvec3 A = ReadLuaDVec3(L, 1);
        const v3d::dvec3 B = ReadLuaDVec3(L, 2);
        PushVec3Table(L, v3d::dvec3{A.x - B.x, A.y - B.y, A.z - B.z});
        return 1;
    }

    int Lua_Vec3Mul(lua_State* L)
    {
        if (lua_isnumber(L, 1))
        {
            const double S = ReadLuaNumber(L, 1, 1.0);
            const v3d::dvec3 V = ReadLuaDVec3(L, 2);
            PushVec3Table(L, v3d::dvec3{V.x * S, V.y * S, V.z * S});
        }
        else if (lua_isnumber(L, 2))
        {
            const v3d::dvec3 V = ReadLuaDVec3(L, 1);
            const double S = ReadLuaNumber(L, 2, 1.0);
            PushVec3Table(L, v3d::dvec3{V.x * S, V.y * S, V.z * S});
        }
        else
        {
            const v3d::dvec3 A = ReadLuaDVec3(L, 1);
            const v3d::dvec3 B = ReadLuaDVec3(L, 2);
            PushVec3Table(L, v3d::dvec3{A.x * B.x, A.y * B.y, A.z * B.z});
        }
        return 1;
    }

    int Lua_Vec3Length(lua_State* L)
    {
        lua_pushnumber(L, v3d::lua_api::vec3_length(ReadLuaDVec3(L, 1)));
        return 1;
    }

    int Lua_Vec3Normalize(lua_State* L)
    {
        PushVec3Table(L, v3d::lua_api::vec3_normalize(ReadLuaDVec3(L, 1)));
        return 1;
    }

    int Lua_Vec3Dot(lua_State* L)
    {
        lua_pushnumber(L, v3d::lua_api::vec3_dot(ReadLuaDVec3(L, 1), ReadLuaDVec3(L, 2)));
        return 1;
    }

    int Lua_Vec3Cross(lua_State* L)
    {
        PushVec3Table(L, v3d::lua_api::vec3_cross(ReadLuaDVec3(L, 1), ReadLuaDVec3(L, 2)));
        return 1;
    }

    int Lua_Vec3Distance(lua_State* L)
    {
        lua_pushnumber(L, v3d::lua_api::vec3_distance(ReadLuaDVec3(L, 1), ReadLuaDVec3(L, 2)));
        return 1;
    }

    // ---- Model.transform methods (bound to v3d::lua_api::host_interface) ----
    int Lua_ModelTranslate(lua_State* L)
    {
        auto* Host = GetHostFromState(L);
        const auto Handle = GetUpvalueHandle(L);
        const v3d::dvec3 Pos = ReadLuaDVec3(L, FirstArgIndex(L));
        lua_pushboolean(L, (Host && Host->set_model_position(Handle, Pos)) ? 1 : 0);
        return 1;
    }

    int Lua_ModelMove(lua_State* L)
    {
        auto* Host = GetHostFromState(L);
        const auto Handle = GetUpvalueHandle(L);
        const v3d::dvec3 Delta = ReadLuaDVec3(L, FirstArgIndex(L));
        lua_pushboolean(L, (Host && Host->move_model(Handle, Delta)) ? 1 : 0);
        return 1;
    }

    int Lua_ModelGetPosition(lua_State* L)
    {
        auto* Host = GetHostFromState(L);
        return PushLuaDVec3(L, Host ? Host->get_model_position(GetUpvalueHandle(L)) : v3d::dvec3{});
    }

    int Lua_ModelSetRotation(lua_State* L)
    {
        auto* Host = GetHostFromState(L);
        const v3d::dvec3 Rot = ReadLuaDVec3(L, FirstArgIndex(L));
        lua_pushboolean(L, (Host && Host->set_model_rotation_deg(GetUpvalueHandle(L), Rot)) ? 1 : 0);
        return 1;
    }

    int Lua_ModelRotate(lua_State* L)
    {
        auto* Host = GetHostFromState(L);
        const v3d::dvec3 Delta = ReadLuaDVec3(L, FirstArgIndex(L));
        lua_pushboolean(L, (Host && Host->rotate_model_deg(GetUpvalueHandle(L), Delta)) ? 1 : 0);
        return 1;
    }

    int Lua_ModelGetRotation(lua_State* L)
    {
        auto* Host = GetHostFromState(L);
        return PushLuaDVec3(L, Host ? Host->get_model_rotation_deg(GetUpvalueHandle(L)) : v3d::dvec3{});
    }

    int Lua_ModelSetScale(lua_State* L)
    {
        auto* Host = GetHostFromState(L);
        const int Start = FirstArgIndex(L);
        v3d::dvec3 Scale{1.0, 1.0, 1.0};
        if (lua_gettop(L) == Start && lua_isnumber(L, Start))
        {
            const double Uniform = ReadLuaNumber(L, Start, 1.0);
            Scale = v3d::dvec3{Uniform, Uniform, Uniform};
        }
        else
        {
            Scale = ReadLuaDVec3(L, Start, v3d::dvec3{1.0, 1.0, 1.0});
        }
        lua_pushboolean(L, (Host && Host->set_model_scale(GetUpvalueHandle(L), Scale)) ? 1 : 0);
        return 1;
    }

    int Lua_ModelGetScale(lua_State* L)
    {
        auto* Host = GetHostFromState(L);
        return PushLuaDVec3(L, Host ? Host->get_model_scale(GetUpvalueHandle(L)) : v3d::dvec3{1.0, 1.0, 1.0});
    }

    int Lua_ModelGetForward(lua_State* L)
    {
        auto* Host = GetHostFromState(L);
        return PushLuaDVec3(L, Host ? Host->get_model_forward(GetUpvalueHandle(L)) : v3d::dvec3{1.0, 0.0, 0.0});
    }

    int Lua_ModelLookAt(lua_State* L)
    {
        auto* Host = GetHostFromState(L);
        const v3d::dvec3 Target = ReadLuaDVec3(L, FirstArgIndex(L));
        lua_pushboolean(L, (Host && Host->look_at_model(GetUpvalueHandle(L), Target)) ? 1 : 0);
        return 1;
    }

    // ---- Model.physics methods ----
    int Lua_ModelSetPhysics(lua_State* L)
    {
        auto* Host = GetHostFromState(L);
        lua_pushboolean(L, (Host && Host->set_model_physics(GetUpvalueHandle(L), ReadLuaBool(L, FirstArgIndex(L), true))) ? 1 : 0);
        return 1;
    }

    int Lua_ModelAddImpulse(lua_State* L)
    {
        auto* Host = GetHostFromState(L);
        lua_pushboolean(L, (Host && Host->add_model_impulse(GetUpvalueHandle(L), ReadLuaDVec3(L, FirstArgIndex(L)))) ? 1 : 0);
        return 1;
    }

    int Lua_ModelSetVelocity(lua_State* L)
    {
        auto* Host = GetHostFromState(L);
        lua_pushboolean(L, (Host && Host->set_model_velocity(GetUpvalueHandle(L), ReadLuaDVec3(L, FirstArgIndex(L)))) ? 1 : 0);
        return 1;
    }

    int Lua_ModelGetVelocity(lua_State* L)
    {
        auto* Host = GetHostFromState(L);
        return PushLuaDVec3(L, Host ? Host->get_model_velocity(GetUpvalueHandle(L)) : v3d::dvec3{});
    }

    int Lua_ModelSetCollision(lua_State* L)
    {
        auto* Host = GetHostFromState(L);
        lua_pushboolean(L, (Host && Host->set_model_collision(GetUpvalueHandle(L), ReadLuaBool(L, FirstArgIndex(L), true))) ? 1 : 0);
        return 1;
    }

    int Lua_ModelGetCollision(lua_State* L)
    {
        auto* Host = GetHostFromState(L);
        lua_pushboolean(L, (Host && Host->get_model_collision(GetUpvalueHandle(L))) ? 1 : 0);
        return 1;
    }

    // ---- Model.material methods ----
    int Lua_ModelSetMaterial(lua_State* L)
    {
        auto* Host = GetHostFromState(L);
        const int Start = FirstArgIndex(L);
        const std::int32_t Slot = static_cast<std::int32_t>(ReadLuaNumber(L, Start, 0));
        const std::string_view Ref = ReadLuaStringView(L, Start + 1);
        lua_pushboolean(L, (Host && Host->set_model_material(GetUpvalueHandle(L), Slot, Ref)) ? 1 : 0);
        return 1;
    }

    int Lua_ModelSetMaterialScalar(lua_State* L)
    {
        auto* Host = GetHostFromState(L);
        const int Start = FirstArgIndex(L);
        const std::int32_t Slot = static_cast<std::int32_t>(ReadLuaNumber(L, Start, 0));
        const std::string_view Param = ReadLuaStringView(L, Start + 1);
        const float Value = static_cast<float>(ReadLuaNumber(L, Start + 2, 0.0));
        lua_pushboolean(L, (Host && Host->set_model_material_scalar(GetUpvalueHandle(L), Slot, Param, Value)) ? 1 : 0);
        return 1;
    }

    int Lua_ModelSetMaterialColor(lua_State* L)
    {
        auto* Host = GetHostFromState(L);
        const int Start = FirstArgIndex(L);
        const std::int32_t Slot = static_cast<std::int32_t>(ReadLuaNumber(L, Start, 0));
        const std::string_view Param = ReadLuaStringView(L, Start + 1);
        const v3d::lua_api::color_rgba Color{
            static_cast<float>(ReadLuaNumber(L, Start + 2, 1.0)),
            static_cast<float>(ReadLuaNumber(L, Start + 3, 1.0)),
            static_cast<float>(ReadLuaNumber(L, Start + 4, 1.0)),
            static_cast<float>(ReadLuaNumber(L, Start + 5, 1.0))};
        lua_pushboolean(L, (Host && Host->set_model_material_color(GetUpvalueHandle(L), Slot, Param, Color)) ? 1 : 0);
        return 1;
    }

    // ---- Model.anim methods ----
    int Lua_ModelAnimPlay(lua_State* L)
    {
        auto* Host = GetHostFromState(L);
        const int Start = FirstArgIndex(L);
        const std::string_view AnimName = ReadLuaStringView(L, Start);
        const bool bLoop = ReadLuaBool(L, Start + 1, true);
        const float Rate = static_cast<float>(ReadLuaNumber(L, Start + 2, 1.0));
        lua_pushboolean(L, (Host && Host->play_model_animation(GetUpvalueHandle(L), AnimName, bLoop, Rate)) ? 1 : 0);
        return 1;
    }

    int Lua_ModelAnimStop(lua_State* L)
    {
        auto* Host = GetHostFromState(L);
        lua_pushboolean(L, (Host && Host->stop_model_animation(GetUpvalueHandle(L))) ? 1 : 0);
        return 1;
    }

    int Lua_ModelAnimSetRate(lua_State* L)
    {
        auto* Host = GetHostFromState(L);
        const float Rate = static_cast<float>(ReadLuaNumber(L, FirstArgIndex(L), 1.0));
        lua_pushboolean(L, (Host && Host->set_model_animation_rate(GetUpvalueHandle(L), Rate)) ? 1 : 0);
        return 1;
    }

    // ---- Model top-level methods ----
    int Lua_ModelExists(lua_State* L)
    {
        auto* Host = GetHostFromState(L);
        lua_pushboolean(L, (Host && Host->model_exists(GetUpvalueHandle(L))) ? 1 : 0);
        return 1;
    }

    int Lua_ModelSetVisible(lua_State* L)
    {
        auto* Host = GetHostFromState(L);
        lua_pushboolean(L, (Host && Host->set_model_visible(GetUpvalueHandle(L), ReadLuaBool(L, FirstArgIndex(L), true))) ? 1 : 0);
        return 1;
    }

    int Lua_ModelIsVisible(lua_State* L)
    {
        auto* Host = GetHostFromState(L);
        lua_pushboolean(L, (Host && Host->is_model_visible(GetUpvalueHandle(L))) ? 1 : 0);
        return 1;
    }

    int Lua_ModelDestroy(lua_State* L)
    {
        auto* Host = GetHostFromState(L);
        lua_pushboolean(L, (Host && Host->destroy_model(GetUpvalueHandle(L))) ? 1 : 0);
        return 1;
    }

    int Lua_ModelSpawn(lua_State* L)
    {
        auto* Host = GetHostFromState(L);
        const int Start = FirstArgIndex(L);
        const v3d::dvec3 Pos = ReadLuaDVec3(L, Start, v3d::dvec3{});
        const int RotStart = lua_istable(L, Start) ? (Start + 1) : (Start + 3);
        const v3d::dvec3 Rot = ReadLuaDVec3(L, RotStart, v3d::dvec3{});
        const int ScaleStart = lua_istable(L, RotStart) ? (RotStart + 1) : (RotStart + 3);
        const v3d::dvec3 Scale = ReadLuaDVec3(L, ScaleStart, v3d::dvec3{1.0, 1.0, 1.0});
        const auto NewHandle = Host
            ? Host->spawn_model_instance(GetUpvalueHandle(L), Pos, Rot, Scale)
            : v3d::lua_api::invalid_model_handle;
        if (NewHandle == v3d::lua_api::invalid_model_handle)
        {
            lua_pushnil(L);
            return 1;
        }
        PushModelObject(L, NewHandle);
        return 1;
    }

    template<v3d::lua_api::model_callback_kind CallbackKind>
    int Lua_ModelRegisterCallback(lua_State* L)
    {
        FV3DLuaVM* VM = GetVMFromState(L);
        const int FnIdx = FirstArgIndex(L);
        if (!VM || !lua_isfunction(L, FnIdx))
        {
            return luaL_error(L, "Expected callback function");
        }
        lua_pushvalue(L, FnIdx);
        const int Ref = luaL_ref(L, LUA_REGISTRYINDEX);
        VM->RegisterModelCallback(GetUpvalueHandle(L), CallbackKind, Ref);
        return 0;
    }

    void PushHandleClosure(lua_State* L, v3d::lua_api::model_handle Handle, lua_CFunction Fn, const char* FieldName)
    {
        lua_pushinteger(L, static_cast<lua_Integer>(Handle));
        lua_pushcclosure(L, Fn, 1);
        lua_setfield(L, -2, FieldName);
    }

    void PushModelObject(lua_State* L, v3d::lua_api::model_handle Handle)
    {
        using namespace v3d::lua_api;
        lua_createtable(L, 0, 15);
        lua_pushinteger(L, static_cast<lua_Integer>(Handle));
        lua_setfield(L, -2, model_fields::handle);

        // m.transform subtable
        lua_createtable(L, 0, 12);
        PushHandleClosure(L, Handle, Lua_ModelTranslate, transform_methods::translate);
        PushHandleClosure(L, Handle, Lua_ModelTranslate, transform_methods::set_position);
        PushHandleClosure(L, Handle, Lua_ModelGetPosition, transform_methods::get_position);
        PushHandleClosure(L, Handle, Lua_ModelMove, transform_methods::move);
        PushHandleClosure(L, Handle, Lua_ModelRotate, transform_methods::rotate);
        PushHandleClosure(L, Handle, Lua_ModelSetRotation, transform_methods::set_rotation);
        PushHandleClosure(L, Handle, Lua_ModelGetRotation, transform_methods::get_rotation);
        PushHandleClosure(L, Handle, Lua_ModelSetScale, transform_methods::scale);
        PushHandleClosure(L, Handle, Lua_ModelSetScale, transform_methods::set_scale);
        PushHandleClosure(L, Handle, Lua_ModelGetScale, transform_methods::get_scale);
        PushHandleClosure(L, Handle, Lua_ModelGetForward, transform_methods::get_forward);
        PushHandleClosure(L, Handle, Lua_ModelLookAt, transform_methods::look_at);
        lua_setfield(L, -2, model_fields::transform);

        // m.physics subtable
        lua_createtable(L, 0, 7);
        PushHandleClosure(L, Handle, Lua_ModelSetPhysics, physics_methods::set_enabled);
        PushHandleClosure(L, Handle, Lua_ModelSetPhysics, physics_methods::set_simulate);
        PushHandleClosure(L, Handle, Lua_ModelAddImpulse, physics_methods::add_impulse);
        PushHandleClosure(L, Handle, Lua_ModelSetVelocity, physics_methods::set_velocity);
        PushHandleClosure(L, Handle, Lua_ModelGetVelocity, physics_methods::get_velocity);
        PushHandleClosure(L, Handle, Lua_ModelSetCollision, physics_methods::set_collision);
        PushHandleClosure(L, Handle, Lua_ModelGetCollision, physics_methods::get_collision);
        lua_setfield(L, -2, model_fields::physics);

        // m.material subtable
        lua_createtable(L, 0, 3);
        PushHandleClosure(L, Handle, Lua_ModelSetMaterial, material_methods::set);
        PushHandleClosure(L, Handle, Lua_ModelSetMaterialScalar, material_methods::set_scalar);
        PushHandleClosure(L, Handle, Lua_ModelSetMaterialColor, material_methods::set_color);
        lua_setfield(L, -2, model_fields::material);

        // m.anim subtable
        lua_createtable(L, 0, 3);
        PushHandleClosure(L, Handle, Lua_ModelAnimPlay, anim_methods::play);
        PushHandleClosure(L, Handle, Lua_ModelAnimStop, anim_methods::stop);
        PushHandleClosure(L, Handle, Lua_ModelAnimSetRate, anim_methods::set_rate);
        lua_setfield(L, -2, model_fields::anim);

        // Direct model methods
        PushHandleClosure(L, Handle, Lua_ModelExists, model_fields::exists);
        PushHandleClosure(L, Handle, Lua_ModelSetVisible, model_fields::set_visible);
        PushHandleClosure(L, Handle, Lua_ModelIsVisible, model_fields::is_visible);
        PushHandleClosure(L, Handle, Lua_ModelSpawn, model_fields::spawn);
        PushHandleClosure(L, Handle, Lua_ModelDestroy, model_fields::destroy);
        PushHandleClosure(L, Handle, Lua_ModelDestroy, model_fields::kill);
        PushHandleClosure(L, Handle, Lua_ModelRegisterCallback<model_callback_kind::tick>, model_fields::on_tick);
        PushHandleClosure(L, Handle, Lua_ModelRegisterCallback<model_callback_kind::interact>, model_fields::on_interact);
        PushHandleClosure(L, Handle, Lua_ModelRegisterCallback<model_callback_kind::enter>, model_fields::on_enter);
        PushHandleClosure(L, Handle, Lua_ModelRegisterCallback<model_callback_kind::exit>, model_fields::on_exit);

        // m.tags subtable (Global + Instance tags)
        lua_createtable(L, 0, 6);
        PushHandleClosure(L, Handle, [](lua_State* LS) -> int {
            auto* H = GetHostFromState(LS);
            const auto MH = GetUpvalueHandle(LS);
            const int Arg = FirstArgIndex(LS);
            lua_pushboolean(LS, (H && H->add_instance_tag(MH, ReadLuaStringView(LS, Arg))) ? 1 : 0);
            return 1;
        }, "add");
        PushHandleClosure(L, Handle, [](lua_State* LS) -> int {
            auto* H = GetHostFromState(LS);
            const auto MH = GetUpvalueHandle(LS);
            const int Arg = FirstArgIndex(LS);
            lua_pushboolean(LS, (H && H->remove_instance_tag(MH, ReadLuaStringView(LS, Arg))) ? 1 : 0);
            return 1;
        }, "remove");
        PushHandleClosure(L, Handle, [](lua_State* LS) -> int {
            auto* H = GetHostFromState(LS);
            const auto MH = GetUpvalueHandle(LS);
            const int Arg = FirstArgIndex(LS);
            const std::string_view Tag = ReadLuaStringView(LS, Arg);
            lua_pushboolean(LS, (H && (H->has_instance_tag(MH, Tag) || H->has_global_tag(MH, Tag))) ? 1 : 0);
            return 1;
        }, "has");
        PushHandleClosure(L, Handle, [](lua_State* LS) -> int {
            auto* H = GetHostFromState(LS);
            const auto MH = GetUpvalueHandle(LS);
            const int Arg = FirstArgIndex(LS);
            lua_pushboolean(LS, (H && H->has_global_tag(MH, ReadLuaStringView(LS, Arg))) ? 1 : 0);
            return 1;
        }, "hasGlobal");
        PushHandleClosure(L, Handle, [](lua_State* LS) -> int {
            auto* H = GetHostFromState(LS);
            const auto MH = GetUpvalueHandle(LS);
            const std::vector<std::string> Tags = H ? H->get_instance_tags(MH) : std::vector<std::string>{};
            lua_createtable(LS, static_cast<int>(Tags.size()), 0);
            for (size_t i = 0; i < Tags.size(); ++i)
            {
                lua_pushlstring(LS, Tags[i].data(), Tags[i].size());
                lua_rawseti(LS, -2, static_cast<lua_Integer>(i + 1));
            }
            return 1;
        }, "list");
        PushHandleClosure(L, Handle, [](lua_State* LS) -> int {
            auto* H = GetHostFromState(LS);
            const auto MH = GetUpvalueHandle(LS);
            const std::vector<std::string> Tags = H ? H->get_global_tags(MH) : std::vector<std::string>{};
            lua_createtable(LS, static_cast<int>(Tags.size()), 0);
            for (size_t i = 0; i < Tags.size(); ++i)
            {
                lua_pushlstring(LS, Tags[i].data(), Tags[i].size());
                lua_rawseti(LS, -2, static_cast<lua_Integer>(i + 1));
            }
            return 1;
        }, "listGlobal");
        lua_setfield(L, -2, "tags");

        // m.nav subtable (AI NavMesh & #road movement)
        lua_createtable(L, 0, 5);
        auto MoveToFn = [](lua_State* LS) -> int {
            auto* H = GetHostFromState(LS);
            const auto MH = GetUpvalueHandle(LS);
            const int Arg = FirstArgIndex(LS);
            const v3d::dvec3 Target = ReadLuaDVec3(LS, Arg);
            const int NextIdx = lua_istable(LS, Arg) ? (Arg + 1) : (Arg + 3);
            const float Speed = static_cast<float>(ReadLuaNumber(LS, NextIdx, 350.0));
            const bool bRoadOnly = lua_isboolean(LS, NextIdx + 1) ? (lua_toboolean(LS, NextIdx + 1) != 0)
                                                                  : (H && H->has_global_tag(MH, "#vehicle"));
            const float AcceptRadius = static_cast<float>(ReadLuaNumber(LS, NextIdx + 2, 75.0));
            lua_pushboolean(LS, (H && H->nav_move_to(MH, Target, Speed, bRoadOnly, AcceptRadius)) ? 1 : 0);
            return 1;
        };
        PushHandleClosure(L, Handle, MoveToFn, "moveTo");
        PushHandleClosure(L, Handle, MoveToFn, "move_to");
        PushHandleClosure(L, Handle, [](lua_State* LS) -> int {
            auto* H = GetHostFromState(LS);
            lua_pushboolean(LS, (H && H->nav_stop(GetUpvalueHandle(LS))) ? 1 : 0);
            return 1;
        }, "stop");
        auto IsMovingFn = [](lua_State* LS) -> int {
            auto* H = GetHostFromState(LS);
            lua_pushboolean(LS, (H && H->nav_is_moving(GetUpvalueHandle(LS))) ? 1 : 0);
            return 1;
        };
        PushHandleClosure(L, Handle, IsMovingFn, "isMoving");
        PushHandleClosure(L, Handle, IsMovingFn, "is_moving");
        lua_setfield(L, -2, "nav");

        // Metatable for dynamic `m.dt` (per-model delta time)
        lua_createtable(L, 0, 1);
        lua_pushinteger(L, static_cast<lua_Integer>(Handle));
        lua_pushcclosure(L, [](lua_State* LS) -> int {
            const std::string_view Key = ReadLuaStringView(LS, 2);
            if (Key == "dt")
            {
                auto* H = GetHostFromState(LS);
                const auto MH = static_cast<v3d::lua_api::model_handle>(lua_tointeger(LS, lua_upvalueindex(1)));
                lua_pushnumber(LS, H ? H->get_model_delta_time(MH) : 0.0);
                return 1;
            }
            lua_pushnil(LS);
            return 1;
        }, 1);
        lua_setfield(L, -2, "__index");
        lua_setmetatable(L, -2);
    }

    // Helper: fetch or create cached persistent model table per handle inside this VM.
    void PushCachedModelObject(lua_State* L, v3d::lua_api::model_handle Handle)
    {
        static const char* kModelCacheKey = "V3D.ModelTables";
        lua_getfield(L, LUA_REGISTRYINDEX, kModelCacheKey);
        if (!lua_istable(L, -1))
        {
            lua_pop(L, 1);
            lua_newtable(L);
            lua_pushvalue(L, -1);
            lua_setfield(L, LUA_REGISTRYINDEX, kModelCacheKey);
        }
        lua_rawgeti(L, -1, static_cast<lua_Integer>(Handle));
        if (lua_istable(L, -1))
        {
            lua_remove(L, -2); // remove cache table
            return;
        }
        lua_pop(L, 1); // pop nil
        PushModelObject(L, Handle);
        lua_pushvalue(L, -1);
        lua_rawseti(L, -3, static_cast<lua_Integer>(Handle));
        lua_remove(L, -2); // remove cache table
    }

    // ---- Global `model(glbName, meshName)` (also callable via metatable __call) ----
    int Lua_FindModel(lua_State* L)
    {
        auto* Host = GetHostFromState(L);
        if (!Host)
        {
            lua_pushnil(L);
            return 1;
        }
        // When invoked via `model("Glb", "Mesh")` on callable table, arg 1 is the table itself.
        const int ArgOffset = lua_istable(L, 1) ? 1 : 0;
        const auto Handle = Host->find_or_create_model(ReadLuaStringView(L, 1 + ArgOffset), ReadLuaStringView(L, 2 + ArgOffset));
        if (Handle == v3d::lua_api::invalid_model_handle)
        {
            lua_pushnil(L);
            return 1;
        }
        PushCachedModelObject(L, Handle);
        return 1;
    }

    // ---- Global `system.main()` lifecycle object & standalone game modules ----
    template <v3d::lua_api::system_callback_kind Kind>
    int Lua_SystemRegisterLifecycle(lua_State* L)
    {
        FV3DLuaVM* VM = GetVMFromState(L);
        if (!VM) return 0;
        const int FnIdx = lua_isfunction(L, 1) ? 1 : (lua_isfunction(L, 2) ? 2 : 0);
        if (FnIdx == 0)
        {
            return luaL_argerror(L, 1, "function expected");
        }
        lua_pushvalue(L, FnIdx);
        const int32 Ref = luaL_ref(L, LUA_REGISTRYINDEX);
        VM->RegisterSystemCallback(Kind, Ref);
        lua_pushboolean(L, 1);
        return 1;
    }

    int Lua_SystemMain(lua_State* L)
    {
        static const char* kSystemMainKey = "V3D.SystemMain";
        lua_getfield(L, LUA_REGISTRYINDEX, kSystemMainKey);
        if (lua_istable(L, -1))
        {
            return 1;
        }
        lua_pop(L, 1);

        lua_createtable(L, 0, 5);
        lua_pushcfunction(L, Lua_SystemRegisterLifecycle<v3d::lua_api::system_callback_kind::awake>);
        lua_setfield(L, -2, "awake");
        lua_pushcfunction(L, Lua_SystemRegisterLifecycle<v3d::lua_api::system_callback_kind::start>);
        lua_setfield(L, -2, "start");
        lua_pushcfunction(L, Lua_SystemRegisterLifecycle<v3d::lua_api::system_callback_kind::tick>);
        lua_setfield(L, -2, "tick");
        lua_pushcfunction(L, Lua_SystemRegisterLifecycle<v3d::lua_api::system_callback_kind::destroy>);
        lua_setfield(L, -2, "destroy");
        lua_pushcfunction(L, Lua_SystemRegisterLifecycle<v3d::lua_api::system_callback_kind::exit>);
        lua_setfield(L, -2, "exit");

        // Make the table itself callable so both `system.main().start(fn)` and `system.main.start(fn)` work.
        lua_createtable(L, 0, 1);
        lua_pushcfunction(L, Lua_SystemMain);
        lua_setfield(L, -2, "__call");
        lua_setmetatable(L, -2);

        lua_pushvalue(L, -1);
        lua_setfield(L, LUA_REGISTRYINDEX, kSystemMainKey);
        return 1;
    }

    int Lua_SystemIndex(lua_State* L)
    {
        const std::string_view Key = ReadLuaStringView(L, 2);
        auto* H = GetHostFromState(L);
        if (Key == "dt")
        {
            lua_pushnumber(L, H ? H->get_delta_time() : 0.0);
            return 1;
        }
        if (Key == "time")
        {
            lua_pushnumber(L, H ? H->get_world_time() : 0.0);
            return 1;
        }
        if (Key == "fps")
        {
            lua_pushnumber(L, H ? H->get_fps() : 0.0);
            return 1;
        }
        lua_pushnil(L);
        return 1;
    }

    int Lua_SystemQuit(lua_State* L)
    {
        auto* H = GetHostFromState(L);
        lua_pushboolean(L, (H && H->system_quit_world()) ? 1 : 0);
        return 1;
    }

    int Lua_SystemLoadWorld(lua_State* L)
    {
        auto* H = GetHostFromState(L);
        lua_pushboolean(L, (H && H->system_load_world(ReadLuaStringView(L, 1))) ? 1 : 0);
        return 1;
    }

    // Helper to extract model_handle from either a model table or integer handle
    v3d::lua_api::model_handle ReadModelHandleArg(lua_State* L, int Idx)
    {
        if (lua_istable(L, Idx))
        {
            lua_getfield(L, Idx, v3d::lua_api::model_fields::handle);
            const auto H = static_cast<v3d::lua_api::model_handle>(lua_tointeger(L, -1));
            lua_pop(L, 1);
            return H;
        }
        if (lua_isinteger(L, Idx))
        {
            return static_cast<v3d::lua_api::model_handle>(lua_tointeger(L, Idx));
        }
        return v3d::lua_api::invalid_model_handle;
    }

    void PushModelHandleList(lua_State* L, const std::vector<v3d::lua_api::model_handle>& Handles)
    {
        lua_createtable(L, static_cast<int>(Handles.size()), 0);
        for (size_t i = 0; i < Handles.size(); ++i)
        {
            PushCachedModelObject(L, Handles[i]);
            lua_rawseti(L, -2, static_cast<lua_Integer>(i + 1));
        }
    }

    void PushStringList(lua_State* L, const std::vector<std::string>& Items)
    {
        lua_createtable(L, static_cast<int>(Items.size()), 0);
        for (size_t i = 0; i < Items.size(); ++i)
        {
            lua_pushlstring(L, Items[i].data(), Items[i].size());
            lua_rawseti(L, -2, static_cast<lua_Integer>(i + 1));
        }
    }

    // ---- Global `tag` module ----
    int Lua_TagAdd(lua_State* L) { auto* H = GetHostFromState(L); lua_pushboolean(L, (H && H->add_instance_tag(ReadModelHandleArg(L, 1), ReadLuaStringView(L, 2))) ? 1 : 0); return 1; }
    int Lua_TagRemove(lua_State* L) { auto* H = GetHostFromState(L); lua_pushboolean(L, (H && H->remove_instance_tag(ReadModelHandleArg(L, 1), ReadLuaStringView(L, 2))) ? 1 : 0); return 1; }
    int Lua_TagHas(lua_State* L) {
        auto* H = GetHostFromState(L);
        const auto MH = ReadModelHandleArg(L, 1);
        const auto Tag = ReadLuaStringView(L, 2);
        lua_pushboolean(L, (H && (H->has_instance_tag(MH, Tag) || H->has_global_tag(MH, Tag))) ? 1 : 0);
        return 1;
    }
    int Lua_TagHasGlobal(lua_State* L) { auto* H = GetHostFromState(L); lua_pushboolean(L, (H && H->has_global_tag(ReadModelHandleArg(L, 1), ReadLuaStringView(L, 2))) ? 1 : 0); return 1; }
    int Lua_TagGet(lua_State* L) { auto* H = GetHostFromState(L); PushStringList(L, H ? H->get_instance_tags(ReadModelHandleArg(L, 1)) : std::vector<std::string>{}); return 1; }
    int Lua_TagGetGlobal(lua_State* L) { auto* H = GetHostFromState(L); PushStringList(L, H ? H->get_global_tags(ReadModelHandleArg(L, 1)) : std::vector<std::string>{}); return 1; }
    int Lua_TagFind(lua_State* L) { auto* H = GetHostFromState(L); PushModelHandleList(L, H ? H->find_models_by_tag(ReadLuaStringView(L, 1)) : std::vector<v3d::lua_api::model_handle>{}); return 1; }
    int Lua_TagFindInstance(lua_State* L) { auto* H = GetHostFromState(L); PushModelHandleList(L, H ? H->find_models_by_instance_tag(ReadLuaStringView(L, 1)) : std::vector<v3d::lua_api::model_handle>{}); return 1; }
    int Lua_TagFindGlobal(lua_State* L) { auto* H = GetHostFromState(L); PushModelHandleList(L, H ? H->find_models_by_global_tag(ReadLuaStringView(L, 1)) : std::vector<v3d::lua_api::model_handle>{}); return 1; }
    int Lua_TagIsReserved(lua_State* L) { const std::string S(ReadLuaStringView(L, 1)); lua_pushboolean(L, V3DRuntimeCustomNodes::IsReservedTag(S.data(), S.size()) ? 1 : 0); return 1; }
    int Lua_TagReservedList(lua_State* L) {
        const size_t Count = V3DRuntimeCustomNodes::ReservedTagCount();
        lua_createtable(L, static_cast<int>(Count), 0);
        for (size_t i = 0; i < Count; ++i)
        {
            const char* T = V3DRuntimeCustomNodes::ReservedTagAt(i);
            lua_pushstring(L, T ? T : "");
            lua_rawseti(L, -2, static_cast<lua_Integer>(i + 1));
        }
        return 1;
    }

    // ---- Global `nav` module ----
    int Lua_NavMoveTo(lua_State* L)
    {
        auto* H = GetHostFromState(L);
        const auto MH = ReadModelHandleArg(L, 1);
        const v3d::dvec3 Target = ReadLuaDVec3(L, 2);
        const int NextIdx = lua_istable(L, 2) ? 3 : 5;
        const float Speed = static_cast<float>(ReadLuaNumber(L, NextIdx, 350.0));
        const bool bRoadOnly = lua_isboolean(L, NextIdx + 1) ? (lua_toboolean(L, NextIdx + 1) != 0)
                                                             : (H && H->has_global_tag(MH, "#vehicle"));
        const float AcceptRadius = static_cast<float>(ReadLuaNumber(L, NextIdx + 2, 75.0));
        lua_pushboolean(L, (H && H->nav_move_to(MH, Target, Speed, bRoadOnly, AcceptRadius)) ? 1 : 0);
        return 1;
    }
    int Lua_NavStop(lua_State* L) { auto* H = GetHostFromState(L); lua_pushboolean(L, (H && H->nav_stop(ReadModelHandleArg(L, 1))) ? 1 : 0); return 1; }
    int Lua_NavIsMoving(lua_State* L) { auto* H = GetHostFromState(L); lua_pushboolean(L, (H && H->nav_is_moving(ReadModelHandleArg(L, 1))) ? 1 : 0); return 1; }
    int Lua_NavFindPath(lua_State* L)
    {
        auto* H = GetHostFromState(L);
        const v3d::dvec3 From = ReadLuaDVec3(L, 1);
        const int ToIdx = lua_istable(L, 1) ? 2 : 4;
        const v3d::dvec3 To = ReadLuaDVec3(L, ToIdx);
        const int RoadIdx = lua_istable(L, ToIdx) ? (ToIdx + 1) : (ToIdx + 3);
        const bool bRoadOnly = lua_toboolean(L, RoadIdx) != 0;
        std::vector<v3d::dvec3> Points;
        if (!H || !H->nav_find_path(From, To, bRoadOnly, Points))
        {
            lua_pushnil(L);
            return 1;
        }
        lua_createtable(L, static_cast<int>(Points.size()), 0);
        for (size_t i = 0; i < Points.size(); ++i)
        {
            PushVec3Table(L, Points[i]);
            lua_rawseti(L, -2, static_cast<lua_Integer>(i + 1));
        }
        return 1;
    }

    // ---- Global `ai` module ----
    bool ReadFloatArray(lua_State* L, int Idx, std::vector<float>& Out)
    {
        Out.clear();
        if (!lua_istable(L, Idx)) return false;
        const lua_Integer Len = luaL_len(L, Idx);
        if (Len <= 0 || Len > 65536) return false;
        Out.reserve(static_cast<size_t>(Len));
        for (lua_Integer i = 1; i <= Len; ++i)
        {
            lua_rawgeti(L, Idx, i);
            Out.push_back(static_cast<float>(lua_tonumber(L, -1)));
            lua_pop(L, 1);
        }
        return true;
    }
    void PushFloatArray(lua_State* L, const std::vector<float>& Data)
    {
        lua_createtable(L, static_cast<int>(Data.size()), 0);
        for (size_t i = 0; i < Data.size(); ++i)
        {
            lua_pushnumber(L, static_cast<double>(Data[i]));
            lua_rawseti(L, -2, static_cast<lua_Integer>(i + 1));
        }
    }
    int Lua_AIList(lua_State* L) { auto* H = GetHostFromState(L); PushStringList(L, H ? H->ai_list_models() : std::vector<std::string>{}); return 1; }
    int Lua_AIBackend(lua_State* L) { auto* H = GetHostFromState(L); const std::string Info = H ? H->ai_backend_info() : "CPU_SIMD"; lua_pushlstring(L, Info.data(), Info.size()); return 1; }
    int Lua_AILoad(lua_State* L) {
        auto* H = GetHostFromState(L);
        const auto Handle = H ? H->ai_load_model(ReadLuaStringView(L, 1), ReadLuaStringView(L, 2, "auto")) : v3d::lua_api::invalid_ai_model_handle;
        if (Handle == v3d::lua_api::invalid_ai_model_handle) { lua_pushnil(L); return 1; }
        lua_pushinteger(L, static_cast<lua_Integer>(Handle));
        return 1;
    }
    int Lua_AIUnload(lua_State* L) { auto* H = GetHostFromState(L); lua_pushboolean(L, (H && H->ai_unload_model(static_cast<v3d::lua_api::ai_model_handle>(luaL_checkinteger(L, 1)))) ? 1 : 0); return 1; }
    int Lua_AIInfer(lua_State* L) {
        auto* H = GetHostFromState(L);
        std::vector<float> Input, Output;
        if (!H || !ReadFloatArray(L, 2, Input) || !H->ai_infer(static_cast<v3d::lua_api::ai_model_handle>(luaL_checkinteger(L, 1)), Input, Output))
        {
            lua_pushnil(L);
            return 1;
        }
        PushFloatArray(L, Output);
        return 1;
    }
    int Lua_AIEncode(lua_State* L) {
        auto* H = GetHostFromState(L);
        std::vector<float> Input, Latent;
        if (!H || !ReadFloatArray(L, 2, Input) || !H->ai_encode(static_cast<v3d::lua_api::ai_model_handle>(luaL_checkinteger(L, 1)), Input, Latent))
        {
            lua_pushnil(L);
            return 1;
        }
        PushFloatArray(L, Latent);
        return 1;
    }
    int Lua_AIDecode(lua_State* L) {
        auto* H = GetHostFromState(L);
        std::vector<float> Latent, Output;
        if (!H || !ReadFloatArray(L, 2, Latent) || !H->ai_decode(static_cast<v3d::lua_api::ai_model_handle>(luaL_checkinteger(L, 1)), Latent, Output))
        {
            lua_pushnil(L);
            return 1;
        }
        PushFloatArray(L, Output);
        return 1;
    }

    // ---- Global `camera` module ----
    int Lua_CameraGetPos(lua_State* L) { auto* H = GetHostFromState(L); PushVec3Table(L, H ? H->camera_get_position() : v3d::dvec3{}); return 1; }
    int Lua_CameraGetRot(lua_State* L) { auto* H = GetHostFromState(L); PushVec3Table(L, H ? H->camera_get_rotation_deg() : v3d::dvec3{}); return 1; }
    int Lua_CameraGetFOV(lua_State* L) { auto* H = GetHostFromState(L); lua_pushnumber(L, H ? H->camera_get_fov() : 90.0); return 1; }
    int Lua_CameraSetFOV(lua_State* L) { auto* H = GetHostFromState(L); lua_pushboolean(L, (H && H->camera_set_fov(static_cast<float>(luaL_checknumber(L, 1)))) ? 1 : 0); return 1; }
    int Lua_CameraShake(lua_State* L) { auto* H = GetHostFromState(L); lua_pushboolean(L, (H && H->camera_shake(static_cast<float>(ReadLuaNumber(L, 1, 1.0)), static_cast<float>(ReadLuaNumber(L, 2, 0.25)))) ? 1 : 0); return 1; }

    // ---- Global `storage` module ----
    int Lua_StorageSetString(lua_State* L) { auto* H = GetHostFromState(L); lua_pushboolean(L, (H && H->storage_set_string(ReadLuaStringView(L, 1), ReadLuaStringView(L, 2))) ? 1 : 0); return 1; }
    int Lua_StorageGetString(lua_State* L) { auto* H = GetHostFromState(L); const std::string Val = H ? H->storage_get_string(ReadLuaStringView(L, 1), ReadLuaStringView(L, 2, "")) : ""; lua_pushlstring(L, Val.data(), Val.size()); return 1; }
    int Lua_StorageSetNumber(lua_State* L) { auto* H = GetHostFromState(L); const std::string Val = std::to_string(luaL_checknumber(L, 2)); lua_pushboolean(L, (H && H->storage_set_string(ReadLuaStringView(L, 1), Val)) ? 1 : 0); return 1; }
    int Lua_StorageGetNumber(lua_State* L) { auto* H = GetHostFromState(L); const std::string Val = H ? H->storage_get_string(ReadLuaStringView(L, 1), "") : ""; lua_pushnumber(L, Val.empty() ? ReadLuaNumber(L, 2, 0.0) : std::strtod(Val.c_str(), nullptr)); return 1; }
    int Lua_StorageSetBool(lua_State* L) { auto* H = GetHostFromState(L); lua_pushboolean(L, (H && H->storage_set_string(ReadLuaStringView(L, 1), lua_toboolean(L, 2) ? "true" : "false")) ? 1 : 0); return 1; }
    int Lua_StorageGetBool(lua_State* L) { auto* H = GetHostFromState(L); const std::string Val = H ? H->storage_get_string(ReadLuaStringView(L, 1), "") : ""; if (Val.empty()) { lua_pushboolean(L, lua_toboolean(L, 2)); return 1; } lua_pushboolean(L, (Val == "true" || Val == "1") ? 1 : 0); return 1; }
    int Lua_StorageHas(lua_State* L) { auto* H = GetHostFromState(L); lua_pushboolean(L, (H && H->storage_has_key(ReadLuaStringView(L, 1))) ? 1 : 0); return 1; }
    int Lua_StorageDelete(lua_State* L) { auto* H = GetHostFromState(L); lua_pushboolean(L, (H && H->storage_delete_key(ReadLuaStringView(L, 1))) ? 1 : 0); return 1; }

    // ---- Global `physics` module ----
    int Lua_PhysicsOverlapSphere(lua_State* L)
    {
        auto* H = GetHostFromState(L);
        const v3d::dvec3 Center = ReadLuaDVec3(L, 1);
        const int RadIdx = lua_istable(L, 1) ? 2 : 4;
        const double Radius = ReadLuaNumber(L, RadIdx, 100.0);
        PushModelHandleList(L, H ? H->physics_overlap_sphere(Center, Radius) : std::vector<v3d::lua_api::model_handle>{});
        return 1;
    }

    // ---- Custom package.searchers entry for safe project require() ----
    int LoadV3DModule(lua_State* L)
    {
        auto* Host = GetHostFromState(L);
        const std::string_view ModName = ReadLuaStringView(L, 1);
        if (!Host || ModName.empty())
        {
            lua_pushfstring(L, "\n\tno V3D script module '%s'", std::string(ModName).c_str());
            return 1;
        }
        std::string Bytes;
        bool bIsBytecode = false;
        std::string ChunkName;
        if (!Host->load_module_source(ModName, Bytes, bIsBytecode, ChunkName))
        {
            lua_pushfstring(L, "\n\tno V3D script module '%s'", std::string(ModName).c_str());
            return 1;
        }
        const char* Data = Bytes.data();
        size_t Length = Bytes.size();
        if (bIsBytecode)
        {
            v3dlua_script_view View{};
            char Error[256]{};
            if (!v3dlua_view_script_asset(reinterpret_cast<const uint8*>(Data), Length, &View, Error, sizeof(Error)))
            {
                lua_pushfstring(L, "\n\tinvalid V3D module: %s", Error);
                return 1;
            }
            Data = reinterpret_cast<const char*>(View.bytecode);
            Length = View.bytecode_size;
        }
        // Bytes owns the borrowed span until the synchronous loader returns.
        return luaL_loadbufferx(L, Data, Length, ChunkName.c_str(), bIsBytecode ? "b" : "t") == LUA_OK ? 1 : -1;
    }

    int Lua_V3DModuleSearcher(lua_State* L)
    {
        // Destroy C++ buffers before Lua can longjmp out of this C callback.
        const int Result = LoadV3DModule(L);
        return Result < 0 ? lua_error(L) : Result;
    }

    // ---- Extended Player Lua bindings ----
    int Lua_PlayerIsPaused(lua_State* L) { auto* H = GetHostFromState(L); lua_pushboolean(L, (H && H->is_player_paused()) ? 1 : 0); return 1; }
    int Lua_PlayerSetPaused(lua_State* L) { auto* H = GetHostFromState(L); lua_pushboolean(L, (H && H->set_player_paused(lua_toboolean(L, 1) != 0)) ? 1 : 0); return 1; }
    int Lua_PlayerGetHealth(lua_State* L) { auto* H = GetHostFromState(L); lua_pushnumber(L, H ? H->get_player_health() : 0.0); return 1; }
    int Lua_PlayerSetHealth(lua_State* L) { auto* H = GetHostFromState(L); lua_pushboolean(L, (H && H->set_player_health(static_cast<float>(luaL_checknumber(L, 1)))) ? 1 : 0); return 1; }
    int Lua_PlayerGetMaxHealth(lua_State* L) { auto* H = GetHostFromState(L); lua_pushnumber(L, H ? H->get_player_max_health() : 100.0); return 1; }
    int Lua_PlayerSetMaxHealth(lua_State* L) { auto* H = GetHostFromState(L); lua_pushboolean(L, (H && H->set_player_max_health(static_cast<float>(luaL_checknumber(L, 1)))) ? 1 : 0); return 1; }
    int Lua_PlayerHeal(lua_State* L) { auto* H = GetHostFromState(L); lua_pushboolean(L, (H && H->heal_player(static_cast<float>(luaL_checknumber(L, 1)))) ? 1 : 0); return 1; }
    int Lua_PlayerDamage(lua_State* L) { auto* H = GetHostFromState(L); lua_pushboolean(L, (H && H->damage_player(static_cast<float>(luaL_checknumber(L, 1)))) ? 1 : 0); return 1; }
    int Lua_PlayerKill(lua_State* L) { auto* H = GetHostFromState(L); lua_pushboolean(L, (H && H->kill_player()) ? 1 : 0); return 1; }
    int Lua_PlayerRespawn(lua_State* L) { auto* H = GetHostFromState(L); lua_pushboolean(L, (H && H->respawn_player()) ? 1 : 0); return 1; }
    int Lua_PlayerGetMass(lua_State* L) { auto* H = GetHostFromState(L); lua_pushnumber(L, H ? H->get_player_mass() : 80.0); return 1; }
    int Lua_PlayerSetMass(lua_State* L) { auto* H = GetHostFromState(L); lua_pushboolean(L, (H && H->set_player_mass(static_cast<float>(luaL_checknumber(L, 1)))) ? 1 : 0); return 1; }
    int Lua_PlayerGetSpeed(lua_State* L) { auto* H = GetHostFromState(L); lua_pushnumber(L, H ? H->get_player_speed() : 0.0); return 1; }
    int Lua_PlayerIsCrouching(lua_State* L) { auto* H = GetHostFromState(L); lua_pushboolean(L, (H && H->is_player_crouching()) ? 1 : 0); return 1; }
    int Lua_PlayerIsSprinting(lua_State* L) { auto* H = GetHostFromState(L); lua_pushboolean(L, (H && H->is_player_sprinting()) ? 1 : 0); return 1; }
    int Lua_PlayerIsSwimming(lua_State* L) { auto* H = GetHostFromState(L); lua_pushboolean(L, (H && H->is_player_swimming()) ? 1 : 0); return 1; }
    int Lua_PlayerIsGrounded(lua_State* L) { auto* H = GetHostFromState(L); lua_pushboolean(L, (H && H->is_player_grounded()) ? 1 : 0); return 1; }
    int Lua_PlayerIsInVehicle(lua_State* L) { auto* H = GetHostFromState(L); lua_pushboolean(L, (H && H->is_player_in_vehicle()) ? 1 : 0); return 1; }
    int Lua_PlayerIsRagdoll(lua_State* L) { auto* H = GetHostFromState(L); lua_pushboolean(L, (H && H->is_player_ragdoll()) ? 1 : 0); return 1; }
    int Lua_PlayerIsFlying(lua_State* L) { auto* H = GetHostFromState(L); lua_pushboolean(L, (H && H->is_player_flying()) ? 1 : 0); return 1; }
    int Lua_PlayerGetGameMode(lua_State* L) { auto* H = GetHostFromState(L); const std::string M = H ? H->get_player_game_mode() : "Default"; lua_pushlstring(L, M.data(), M.size()); return 1; }
    int Lua_PlayerSetGameMode(lua_State* L) { auto* H = GetHostFromState(L); lua_pushboolean(L, (H && H->set_player_game_mode(ReadLuaStringView(L, 1))) ? 1 : 0); return 1; }
    int Lua_PlayerGetStatus(lua_State* L) { auto* H = GetHostFromState(L); lua_pushnumber(L, H ? H->get_player_status(ReadLuaStringView(L, 1), luaL_optnumber(L, 2, 0.0)) : 0.0); return 1; }
    int Lua_PlayerSetStatus(lua_State* L) { auto* H = GetHostFromState(L); lua_pushboolean(L, (H && H->set_player_status(ReadLuaStringView(L, 1), luaL_checknumber(L, 2))) ? 1 : 0); return 1; }
    int Lua_PlayerHasStatus(lua_State* L) { auto* H = GetHostFromState(L); lua_pushboolean(L, (H && H->has_player_status(ReadLuaStringView(L, 1))) ? 1 : 0); return 1; }
    int Lua_PlayerRemoveStatus(lua_State* L) { auto* H = GetHostFromState(L); lua_pushboolean(L, (H && H->remove_player_status(ReadLuaStringView(L, 1))) ? 1 : 0); return 1; }

    // ---- Extended World Lua bindings ----
    int Lua_WorldIsPaused(lua_State* L) { auto* H = GetHostFromState(L); lua_pushboolean(L, (H && H->is_world_paused()) ? 1 : 0); return 1; }
    int Lua_WorldSetPaused(lua_State* L) { auto* H = GetHostFromState(L); lua_pushboolean(L, (H && H->set_world_paused(lua_toboolean(L, 1) != 0)) ? 1 : 0); return 1; }
    int Lua_WorldGetName(lua_State* L) { auto* H = GetHostFromState(L); const std::string N = H ? H->get_world_name() : ""; lua_pushlstring(L, N.data(), N.size()); return 1; }
    int Lua_WorldGetGravity(lua_State* L) { auto* H = GetHostFromState(L); lua_pushnumber(L, H ? H->get_world_gravity() : -980.0); return 1; }
    int Lua_WorldIsOceanEnabled(lua_State* L) { auto* H = GetHostFromState(L); lua_pushboolean(L, (H && H->is_ocean_enabled()) ? 1 : 0); return 1; }
    int Lua_WorldGetOceanHeight(lua_State* L) { auto* H = GetHostFromState(L); lua_pushnumber(L, H ? H->get_ocean_height() : 0.0); return 1; }
    int Lua_WorldGetWeatherName(lua_State* L) { auto* H = GetHostFromState(L); const std::string W = H ? H->get_weather_name() : "Clear"; lua_pushlstring(L, W.data(), W.size()); return 1; }
    int Lua_WorldGetWeatherIntensity(lua_State* L) { auto* H = GetHostFromState(L); lua_pushnumber(L, H ? H->get_weather_intensity() : 0.0); return 1; }
    int Lua_WorldGetTimeScale(lua_State* L) { auto* H = GetHostFromState(L); lua_pushnumber(L, H ? H->get_time_scale() : 1.0); return 1; }
    int Lua_WorldGetDeltaTime(lua_State* L) { auto* H = GetHostFromState(L); lua_pushnumber(L, H ? H->get_delta_time() : 0.0); return 1; }
    int Lua_WorldGetFPS(lua_State* L) { auto* H = GetHostFromState(L); lua_pushnumber(L, H ? H->get_fps() : 0.0); return 1; }
    int Lua_WorldIsMultiplayer(lua_State* L) { auto* H = GetHostFromState(L); lua_pushboolean(L, (H && H->is_multiplayer()) ? 1 : 0); return 1; }
    int Lua_WorldGetPlayerCount(lua_State* L) { auto* H = GetHostFromState(L); lua_pushinteger(L, H ? H->get_player_count() : 0); return 1; }
    int Lua_WorldGetPrintToChat(lua_State* L) { auto* H = GetHostFromState(L); lua_pushboolean(L, (!H || H->is_print_to_chat_enabled()) ? 1 : 0); return 1; }
    int Lua_WorldSetPrintToChat(lua_State* L) { auto* H = GetHostFromState(L); lua_pushboolean(L, (H && H->set_print_to_chat_enabled(lua_toboolean(L, 1) != 0)) ? 1 : 0); return 1; }

    // ---- Parallel C++ APIs for Lua ----
    int Lua_ParallelThreadCount(lua_State* L)
    {
        auto* H = GetHostFromState(L);
        lua_pushinteger(L, H ? H->get_parallel_thread_count() : 1);
        return 1;
    }

    int Lua_ParallelDistanceBatch(lua_State* L)
    {
        auto* H = GetHostFromState(L);
        luaL_checktype(L, 1, LUA_TTABLE);
        const v3d::dvec3 Origin = ReadLuaDVec3(L, 2);
        const lua_Integer Len = luaL_len(L, 1);
        std::vector<v3d::dvec3> Positions;
        Positions.reserve(static_cast<size_t>(FMath::Max<lua_Integer>(0, Len)));
        for (lua_Integer i = 1; i <= Len; ++i)
        {
            lua_rawgeti(L, 1, i);
            Positions.push_back(ReadLuaDVec3(L, -1));
            lua_pop(L, 1);
        }
        std::vector<double> Distances;
        if (H) H->distance_batch(Positions, Origin, Distances);
        lua_createtable(L, static_cast<int>(Distances.size()), 0);
        for (size_t i = 0; i < Distances.size(); ++i)
        {
            lua_pushnumber(L, Distances[i]);
            lua_rawseti(L, -2, static_cast<lua_Integer>(i + 1));
        }
        return 1;
    }

    int Lua_ParallelRaycastBatch(lua_State* L)
    {
        auto* H = GetHostFromState(L);
        luaL_checktype(L, 1, LUA_TTABLE);
        luaL_checktype(L, 2, LUA_TTABLE);
        const double MaxDist = luaL_optnumber(L, 3, 10000.0);
        const lua_Integer Count = FMath::Min(luaL_len(L, 1), luaL_len(L, 2));
        std::vector<v3d::dvec3> Origins, Dirs;
        Origins.reserve(static_cast<size_t>(FMath::Max<lua_Integer>(0, Count)));
        Dirs.reserve(static_cast<size_t>(FMath::Max<lua_Integer>(0, Count)));
        for (lua_Integer i = 1; i <= Count; ++i)
        {
            lua_rawgeti(L, 1, i); Origins.push_back(ReadLuaDVec3(L, -1)); lua_pop(L, 1);
            lua_rawgeti(L, 2, i); Dirs.push_back(ReadLuaDVec3(L, -1)); lua_pop(L, 1);
        }
        std::vector<v3d::lua_api::raycast_hit> Hits;
        if (H) H->raycast_batch(Origins, Dirs, MaxDist, Hits);
        lua_createtable(L, static_cast<int>(Hits.size()), 0);
        for (size_t i = 0; i < Hits.size(); ++i)
        {
            const auto& Hit = Hits[i];
            lua_createtable(L, 0, 9);
            lua_pushboolean(L, Hit.hit ? 1 : 0); lua_setfield(L, -2, "hit");
            lua_pushnumber(L, Hit.position.x); lua_setfield(L, -2, "x");
            lua_pushnumber(L, Hit.position.y); lua_setfield(L, -2, "y");
            lua_pushnumber(L, Hit.position.z); lua_setfield(L, -2, "z");
            lua_pushnumber(L, Hit.normal.x); lua_setfield(L, -2, "nx");
            lua_pushnumber(L, Hit.normal.y); lua_setfield(L, -2, "ny");
            lua_pushnumber(L, Hit.normal.z); lua_setfield(L, -2, "nz");
            lua_pushnumber(L, Hit.distance); lua_setfield(L, -2, "distance");
            lua_pushinteger(L, static_cast<lua_Integer>(Hit.model)); lua_setfield(L, -2, "model");
            lua_rawseti(L, -2, static_cast<lua_Integer>(i + 1));
        }
        return 1;
    }

    // Runs `count` isolated sandboxed Lua worker VMs in parallel on Unreal's thread pool.
    // Zero shared mutable state -> 100% thread-safe and memory-reference error free.
    int Lua_ParallelForChunks(lua_State* L)
    {
        size_t SrcLen = 0;
        const char* Src = luaL_checklstring(L, 1, &SrcLen);
        const int32 Count = FMath::Clamp(static_cast<int32>(luaL_checkinteger(L, 2)), 0, 4096);
        const double SharedArg = luaL_optnumber(L, 3, 0.0);

        TArray<double> Results;
        Results.Init(0.0, Count);
        if (Count > 0 && Src && SrcLen > 0)
        {
            const std::string SourceCopy(Src, SrcLen);
            const int32 NumWorkers = FMath::Clamp(FPlatformMisc::NumberOfWorkerThreadsToSpawn(), 1, Count);
            const int32 ItemsPerWorker = (Count + NumWorkers - 1) / NumWorkers;
            ParallelFor(NumWorkers, [&](int32 ThreadIdx)
            {
                const int32 StartIdx = ThreadIdx * ItemsPerWorker;
                const int32 EndIdx = FMath::Min(StartIdx + ItemsPerWorker, Count);
                if (StartIdx >= EndIdx) return;

                lua_State* WL = luaL_newstate();
                if (!WL) return;
                v3dlua::open_safe_libs(WL);
                if (luaL_loadbufferx(WL, SourceCopy.data(), SourceCopy.size(), "=parallel_worker", "t") == LUA_OK)
                {
                    for (int32 WorkerIdx = StartIdx; WorkerIdx < EndIdx; ++WorkerIdx)
                    {
                        lua_pushvalue(WL, 1);
                        lua_pushinteger(WL, static_cast<lua_Integer>(WorkerIdx + 1));
                        lua_pushnumber(WL, SharedArg);
                        lua_sethook(WL, &LuaInstructionBudgetHook, LUA_MASKCOUNT, 65536);
                        if (lua_pcall(WL, 2, 1, 0) == LUA_OK && lua_isnumber(WL, -1))
                        {
                            Results[WorkerIdx] = lua_tonumber(WL, -1);
                        }
                        lua_sethook(WL, nullptr, 0, 0);
                        lua_settop(WL, 1);
                    }
                }
                lua_close(WL);
            });
        }
        lua_createtable(L, Count, 0);
        for (int32 i = 0; i < Count; ++i)
        {
            lua_pushnumber(L, Results[i]);
            lua_rawseti(L, -2, static_cast<lua_Integer>(i + 1));
        }
        return 1;
    }

    // ---- Player API ----
    int Lua_PlayerGetPos(lua_State* L) { auto* H = GetHostFromState(L); return PushLuaDVec3(L, H ? H->get_player_position() : v3d::dvec3{}); }
    int Lua_PlayerSetPos(lua_State* L) { auto* H = GetHostFromState(L); lua_pushboolean(L, (H && H->set_player_position(ReadLuaDVec3(L, 1))) ? 1 : 0); return 1; }
    int Lua_PlayerGetRot(lua_State* L) { auto* H = GetHostFromState(L); return PushLuaDVec3(L, H ? H->get_player_rotation_deg() : v3d::dvec3{}); }
    int Lua_PlayerSetRot(lua_State* L) { auto* H = GetHostFromState(L); lua_pushboolean(L, (H && H->set_player_rotation_deg(ReadLuaDVec3(L, 1))) ? 1 : 0); return 1; }
    int Lua_PlayerGetForward(lua_State* L) { auto* H = GetHostFromState(L); return PushLuaDVec3(L, H ? H->get_player_forward() : v3d::dvec3{1.0, 0.0, 0.0}); }
    int Lua_PlayerGetVelocity(lua_State* L) { auto* H = GetHostFromState(L); return PushLuaDVec3(L, H ? H->get_player_velocity() : v3d::dvec3{}); }
    int Lua_PlayerAddImpulse(lua_State* L) { auto* H = GetHostFromState(L); lua_pushboolean(L, (H && H->add_player_impulse(ReadLuaDVec3(L, 1))) ? 1 : 0); return 1; }

    // ---- World API ----
    int Lua_WorldGetTime(lua_State* L) { auto* H = GetHostFromState(L); lua_pushnumber(L, H ? H->get_world_time() : 0.0); return 1; }
    int Lua_WorldGetTimeOfDay(lua_State* L) { auto* H = GetHostFromState(L); lua_pushnumber(L, H ? H->get_time_of_day() : 12.0); return 1; }
    int Lua_WorldSetTimeOfDay(lua_State* L) { auto* H = GetHostFromState(L); lua_pushboolean(L, (H && H->set_time_of_day(static_cast<float>(ReadLuaNumber(L, 1, 12.0)))) ? 1 : 0); return 1; }
    int Lua_WorldSetWeather(lua_State* L) { auto* H = GetHostFromState(L); lua_pushboolean(L, (H && H->set_weather(ReadLuaStringView(L, 1), static_cast<float>(ReadLuaNumber(L, 2, 1.0)))) ? 1 : 0); return 1; }
    int Lua_WorldSetTimeScale(lua_State* L) { auto* H = GetHostFromState(L); lua_pushboolean(L, (H && H->set_time_scale(static_cast<float>(ReadLuaNumber(L, 1, 1.0)))) ? 1 : 0); return 1; }
    int Lua_WorldEmit(lua_State* L)
    {
        if (auto* H = GetHostFromState(L)) H->emit_event(ReadLuaStringView(L, 1));
        return 0;
    }
    int Lua_WorldRaycast(lua_State* L)
    {
        using namespace v3d::lua_api;
        auto* H = GetHostFromState(L);
        if (!H) { lua_pushnil(L); return 1; }
        const v3d::dvec3 Origin = ReadLuaDVec3(L, 1);
        const int DirIdx = lua_istable(L, 1) ? 2 : 4;
        const v3d::dvec3 Dir = ReadLuaDVec3(L, DirIdx);
        const int DistIdx = lua_istable(L, DirIdx) ? (DirIdx + 1) : (DirIdx + 3);
        const double MaxDist = ReadLuaNumber(L, DistIdx, 10000.0);
        raycast_hit Hit;
        if (!H->raycast(Origin, Dir, MaxDist, Hit) || !Hit.hit)
        {
            lua_pushnil(L);
            return 1;
        }
        lua_createtable(L, 0, 9);
        lua_pushboolean(L, 1); lua_setfield(L, -2, raycast_fields::hit);
        lua_pushnumber(L, Hit.position.x); lua_setfield(L, -2, raycast_fields::x);
        lua_pushnumber(L, Hit.position.y); lua_setfield(L, -2, raycast_fields::y);
        lua_pushnumber(L, Hit.position.z); lua_setfield(L, -2, raycast_fields::z);
        lua_pushnumber(L, Hit.normal.x); lua_setfield(L, -2, raycast_fields::nx);
        lua_pushnumber(L, Hit.normal.y); lua_setfield(L, -2, raycast_fields::ny);
        lua_pushnumber(L, Hit.normal.z); lua_setfield(L, -2, raycast_fields::nz);
        lua_pushnumber(L, Hit.distance); lua_setfield(L, -2, raycast_fields::distance);
        if (Hit.model != invalid_model_handle)
        {
            PushModelObject(L, Hit.model);
            lua_setfield(L, -2, raycast_fields::model);
        }
        return 1;
    }
    int Lua_WorldSpawn(lua_State* L)
    {
        auto* H = GetHostFromState(L);
        const std::string_view Name = ReadLuaStringView(L, 1);
        const std::string_view AssetRef = ReadLuaStringView(L, 2);
        const v3d::dvec3 Pos = ReadLuaDVec3(L, 3, v3d::dvec3{});
        const int RotStart = lua_istable(L, 3) ? 4 : 6;
        const v3d::dvec3 Rot = ReadLuaDVec3(L, RotStart, v3d::dvec3{});
        const int ScaleStart = lua_istable(L, RotStart) ? (RotStart + 1) : (RotStart + 3);
        const v3d::dvec3 Scale = ReadLuaDVec3(L, ScaleStart, v3d::dvec3{1.0, 1.0, 1.0});
        lua_pushboolean(L, (H && H->spawn_object(Name, AssetRef, Pos, Rot, Scale)) ? 1 : 0);
        return 1;
    }
    int Lua_WorldDestroy(lua_State* L)
    {
        auto* H = GetHostFromState(L);
        lua_pushboolean(L, (H && H->destroy_object(ReadLuaStringView(L, 1))) ? 1 : 0);
        return 1;
    }

    // ---- Sound API ----
    int Lua_SoundPlay(lua_State* L)
    {
        auto* H = GetHostFromState(L);
        lua_pushboolean(L, (H && H->play_sound_at(ReadLuaStringView(L, 1), ReadLuaDVec3(L, 2))) ? 1 : 0);
        return 1;
    }
    int Lua_SoundPlay2D(lua_State* L)
    {
        auto* H = GetHostFromState(L);
        lua_pushboolean(L, (H && H->play_sound_2d(ReadLuaStringView(L, 1), static_cast<float>(ReadLuaNumber(L, 2, 1.0)), static_cast<float>(ReadLuaNumber(L, 3, 1.0)))) ? 1 : 0);
        return 1;
    }

    // ---- Input API ----
    int Lua_InputIsKeyDown(lua_State* L) { auto* H = GetHostFromState(L); lua_pushboolean(L, (H && H->is_key_down(ReadLuaStringView(L, 1))) ? 1 : 0); return 1; }
    int Lua_InputIsKeyPressed(lua_State* L) { auto* H = GetHostFromState(L); lua_pushboolean(L, (H && H->is_key_pressed(ReadLuaStringView(L, 1))) ? 1 : 0); return 1; }

    // ---- HUD & Chat API ----
    int Lua_HudShowMessage(lua_State* L) { auto* H = GetHostFromState(L); lua_pushboolean(L, (H && H->show_hud_message(ReadLuaStringView(L, 1), static_cast<float>(ReadLuaNumber(L, 2, 3.0)))) ? 1 : 0); return 1; }
    int Lua_HudSetText(lua_State* L) { auto* H = GetHostFromState(L); lua_pushboolean(L, (H && H->set_hud_text(ReadLuaStringView(L, 1), ReadLuaStringView(L, 2))) ? 1 : 0); return 1; }
    int Lua_HudClearText(lua_State* L) { auto* H = GetHostFromState(L); lua_pushboolean(L, (H && H->clear_hud_text(ReadLuaStringView(L, 1))) ? 1 : 0); return 1; }
    int Lua_HudSetBar(lua_State* L) { auto* H = GetHostFromState(L); lua_pushboolean(L, (H && H->set_hud_bar(ReadLuaStringView(L, 1), static_cast<float>(ReadLuaNumber(L, 2, 0.0)), static_cast<float>(ReadLuaNumber(L, 3, 100.0)), ReadLuaStringView(L, 4))) ? 1 : 0); return 1; }
    int Lua_ChatSend(lua_State* L) { auto* H = GetHostFromState(L); lua_pushboolean(L, (H && H->send_chat_message(ReadLuaStringView(L, 1))) ? 1 : 0); return 1; }

    // ---- Shared Game State API ----
    int Lua_StateSetNumber(lua_State* L) { auto* H = GetHostFromState(L); lua_pushboolean(L, (H && H->set_state_number(ReadLuaStringView(L, 1), ReadLuaNumber(L, 2, 0.0))) ? 1 : 0); return 1; }
    int Lua_StateGetNumber(lua_State* L) { auto* H = GetHostFromState(L); lua_pushnumber(L, H ? H->get_state_number(ReadLuaStringView(L, 1), ReadLuaNumber(L, 2, 0.0)) : ReadLuaNumber(L, 2, 0.0)); return 1; }
    int Lua_StateSetString(lua_State* L) { auto* H = GetHostFromState(L); lua_pushboolean(L, (H && H->set_state_string(ReadLuaStringView(L, 1), ReadLuaStringView(L, 2))) ? 1 : 0); return 1; }
    int Lua_StateGetString(lua_State* L)
    {
        auto* H = GetHostFromState(L);
        const std::string Val = H ? H->get_state_string(ReadLuaStringView(L, 1), ReadLuaStringView(L, 2)) : std::string(ReadLuaStringView(L, 2));
        lua_pushlstring(L, Val.data(), Val.size());
        return 1;
    }
    int Lua_StateSetBool(lua_State* L) { auto* H = GetHostFromState(L); lua_pushboolean(L, (H && H->set_state_bool(ReadLuaStringView(L, 1), ReadLuaBool(L, 2, false))) ? 1 : 0); return 1; }
    int Lua_StateGetBool(lua_State* L) { auto* H = GetHostFromState(L); lua_pushboolean(L, (H ? H->get_state_bool(ReadLuaStringView(L, 1), ReadLuaBool(L, 2, false)) : ReadLuaBool(L, 2, false)) ? 1 : 0); return 1; }
    int Lua_StateHas(lua_State* L) { auto* H = GetHostFromState(L); lua_pushboolean(L, (H && H->has_state_key(ReadLuaStringView(L, 1))) ? 1 : 0); return 1; }
    int Lua_StateClear(lua_State* L) { auto* H = GetHostFromState(L); lua_pushboolean(L, (H && H->clear_state_key(ReadLuaStringView(L, 1))) ? 1 : 0); return 1; }
    int Lua_StateClearAll(lua_State* L) { if (auto* H = GetHostFromState(L)) H->clear_all_state(); return 0; }

    // ---- Timer API ----
    int Lua_TimerAfter(lua_State* L)
    {
        auto* VM = GetVMFromState(L);
        const double Seconds = ReadLuaNumber(L, 1, 0.0);
        if (!VM || !lua_isfunction(L, 2)) return luaL_error(L, "timer.after(seconds, fn) requires a function");
        lua_pushvalue(L, 2);
        const int Ref = luaL_ref(L, LUA_REGISTRYINDEX);
        lua_pushinteger(L, VM->RegisterTimer(Seconds, false, Ref));
        return 1;
    }
    int Lua_TimerEvery(lua_State* L)
    {
        auto* VM = GetVMFromState(L);
        const double Seconds = ReadLuaNumber(L, 1, 0.0);
        if (!VM || !lua_isfunction(L, 2)) return luaL_error(L, "timer.every(seconds, fn) requires a function");
        lua_pushvalue(L, 2);
        const int Ref = luaL_ref(L, LUA_REGISTRYINDEX);
        lua_pushinteger(L, VM->RegisterTimer(Seconds, true, Ref));
        return 1;
    }
    int Lua_TimerCancel(lua_State* L)
    {
        auto* VM = GetVMFromState(L);
        const lua_Integer Id = lua_tointeger(L, 1);
        lua_pushboolean(L, VM && Id > 0 && Id <= MAX_int32 && VM->CancelTimer(static_cast<int32>(Id)));
        return 1;
    }

    // ---- Lifecycle & Exposed Function Registration ----
    int Lua_Expose(lua_State* L)
    {
        auto* VM = GetVMFromState(L);
        const FString Name = ReadLuaString(L, 1).TrimStartAndEnd();
        if (!VM || Name.IsEmpty() || !lua_isfunction(L, 2))
        {
            return luaL_error(L, "expose(name, fn) requires a non-empty name and function");
        }
        lua_pushvalue(L, 2);
        const int Ref = luaL_ref(L, LUA_REGISTRYINDEX);
        VM->RegisterExposedFunction(Name, Ref);
        return 0;
    }



    int Lua_OnEvent(lua_State* L)
    {
        auto* VM = GetVMFromState(L);
        const FString EventName = ReadLuaString(L, 1).TrimStartAndEnd();
        if (!VM || EventName.IsEmpty() || !lua_isfunction(L, 2))
        {
            return luaL_error(L, "on_event(name, fn) requires event name and function");
        }
        lua_pushvalue(L, 2);
        VM->RegisterCustomEventCallback(EventName, luaL_ref(L, LUA_REGISTRYINDEX));
        return 0;
    }

    int Lua_PrintLog(lua_State* L)
    {
        const int NumArgs = lua_gettop(L);
        std::string Line;
        for (int i = 1; i <= NumArgs; ++i)
        {
            if (i > 1) Line.push_back('\t');
            size_t Len = 0;
            const char* S = luaL_tolstring(L, i, &Len);
            if (S) Line.append(S, Len);
            lua_pop(L, 1);
        }
        if (auto* H = GetHostFromState(L))
        {
            H->log_message(Line);
        }
        return 0;
    }

    void RegisterGlobalTable(lua_State* L, const char* Name, const luaL_Reg* Funcs)
    {
        lua_newtable(L);
        luaL_setfuncs(L, Funcs, 0);
        lua_setglobal(L, Name);
    }
#endif
}

// ============================================================================
// FV3DUnrealLuaHost: Unreal Engine bridge for v3d::lua_api::host_interface
// ============================================================================

FV3DUnrealLuaHost::FV3DUnrealLuaHost(UV3DScriptSubsystem* InSubsystem, AActor* InSelfActor)
    : Subsystem(InSubsystem)
    , SelfActor(InSelfActor)
{
}

void FV3DUnrealLuaHost::Bind(UV3DScriptSubsystem* InSubsystem, AActor* InSelfActor)
{
    Subsystem = InSubsystem;
    SelfActor = InSelfActor;
}

void FV3DUnrealLuaHost::Reset()
{
    Subsystem.Reset();
    SelfActor.Reset();
}

v3d::lua_api::model_handle FV3DUnrealLuaHost::find_or_create_model(std::string_view glb_name, std::string_view mesh_name)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub ? Sub->FindOrCreateModelHandle(FromView(glb_name), FromView(mesh_name)) : v3d::lua_api::invalid_model_handle;
}

bool FV3DUnrealLuaHost::model_exists(v3d::lua_api::model_handle handle) const
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->DoesModelHandleExist(handle);
}

bool FV3DUnrealLuaHost::set_model_visible(v3d::lua_api::model_handle handle, bool visible)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->SetModelGroupVisible(handle, visible);
}

bool FV3DUnrealLuaHost::is_model_visible(v3d::lua_api::model_handle handle) const
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->GetModelGroupVisible(handle);
}

v3d::lua_api::model_handle FV3DUnrealLuaHost::spawn_model_instance(
    v3d::lua_api::model_handle template_handle,
    const v3d::dvec3& position,
    const v3d::dvec3& rotation_deg,
    const v3d::dvec3& scale)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub
        ? Sub->SpawnModelInstance(template_handle, ToFVector(position), ToFVector(rotation_deg), ToFVector(scale))
        : v3d::lua_api::invalid_model_handle;
}

bool FV3DUnrealLuaHost::destroy_model(v3d::lua_api::model_handle handle)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->DestroyModelHandle(handle);
}

bool FV3DUnrealLuaHost::set_model_position(v3d::lua_api::model_handle handle, const v3d::dvec3& position)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    AActor* Actor = Sub ? Sub->ResolveModelHandle(handle) : nullptr;
    return Sub && IsValid(Actor) && Sub->SetActorPosition(Actor, ToFVector(position));
}

bool FV3DUnrealLuaHost::move_model(v3d::lua_api::model_handle handle, const v3d::dvec3& delta)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    AActor* Actor = Sub ? Sub->ResolveModelHandle(handle) : nullptr;
    return Sub && IsValid(Actor) && Sub->MoveActor(Actor, ToFVector(delta));
}

v3d::dvec3 FV3DUnrealLuaHost::get_model_position(v3d::lua_api::model_handle handle) const
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    AActor* Actor = Sub ? Sub->ResolveModelHandle(handle) : nullptr;
    return IsValid(Actor) ? FromFVector(Actor->GetActorLocation()) : v3d::dvec3{};
}

bool FV3DUnrealLuaHost::set_model_rotation_deg(v3d::lua_api::model_handle handle, const v3d::dvec3& pitch_yaw_roll)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    AActor* Actor = Sub ? Sub->ResolveModelHandle(handle) : nullptr;
    return Sub && IsValid(Actor) && Sub->SetActorRotationDeg(Actor, ToFVector(pitch_yaw_roll));
}

bool FV3DUnrealLuaHost::rotate_model_deg(v3d::lua_api::model_handle handle, const v3d::dvec3& delta_deg)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    AActor* Actor = Sub ? Sub->ResolveModelHandle(handle) : nullptr;
    return Sub && IsValid(Actor) && Sub->RotateActorDeg(Actor, ToFVector(delta_deg));
}

v3d::dvec3 FV3DUnrealLuaHost::get_model_rotation_deg(v3d::lua_api::model_handle handle) const
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    AActor* Actor = Sub ? Sub->ResolveModelHandle(handle) : nullptr;
    const FRotator R = IsValid(Actor) ? Actor->GetActorRotation() : FRotator::ZeroRotator;
    return v3d::dvec3{static_cast<double>(R.Pitch), static_cast<double>(R.Yaw), static_cast<double>(R.Roll)};
}

bool FV3DUnrealLuaHost::set_model_scale(v3d::lua_api::model_handle handle, const v3d::dvec3& scale)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    AActor* Actor = Sub ? Sub->ResolveModelHandle(handle) : nullptr;
    return Sub && IsValid(Actor) && Sub->SetActorScale(Actor, ToFVector(scale));
}

v3d::dvec3 FV3DUnrealLuaHost::get_model_scale(v3d::lua_api::model_handle handle) const
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    AActor* Actor = Sub ? Sub->ResolveModelHandle(handle) : nullptr;
    return IsValid(Actor) ? FromFVector(Actor->GetActorScale3D()) : v3d::dvec3{1.0, 1.0, 1.0};
}

v3d::dvec3 FV3DUnrealLuaHost::get_model_forward(v3d::lua_api::model_handle handle) const
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    AActor* Actor = Sub ? Sub->ResolveModelHandle(handle) : nullptr;
    return IsValid(Actor) ? FromFVector(Actor->GetActorForwardVector()) : v3d::dvec3{1.0, 0.0, 0.0};
}

bool FV3DUnrealLuaHost::look_at_model(v3d::lua_api::model_handle handle, const v3d::dvec3& target_position)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    AActor* Actor = Sub ? Sub->ResolveModelHandle(handle) : nullptr;
    if (!Sub || !IsValid(Actor)) return false;
    const FVector Dir = (ToFVector(target_position) - Actor->GetActorLocation()).GetSafeNormal();
    if (Dir.IsNearlyZero()) return false;
    const FRotator LookRot = Dir.Rotation();
    return Sub->SetActorRotationDeg(Actor, FVector(LookRot.Pitch, LookRot.Yaw, LookRot.Roll));
}

bool FV3DUnrealLuaHost::set_model_physics(v3d::lua_api::model_handle handle, bool enabled)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    AActor* Actor = Sub ? Sub->ResolveModelHandle(handle) : nullptr;
    return Sub && IsValid(Actor) && Sub->SetActorPhysics(Actor, enabled);
}

bool FV3DUnrealLuaHost::add_model_impulse(v3d::lua_api::model_handle handle, const v3d::dvec3& impulse)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    AActor* Actor = Sub ? Sub->ResolveModelHandle(handle) : nullptr;
    return Sub && IsValid(Actor) && Sub->AddActorImpulse(Actor, ToFVector(impulse));
}

bool FV3DUnrealLuaHost::set_model_velocity(v3d::lua_api::model_handle handle, const v3d::dvec3& velocity)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    AActor* Actor = Sub ? Sub->ResolveModelHandle(handle) : nullptr;
    return Sub && IsValid(Actor) && Sub->SetActorVelocity(Actor, ToFVector(velocity));
}

v3d::dvec3 FV3DUnrealLuaHost::get_model_velocity(v3d::lua_api::model_handle handle) const
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    AActor* Actor = Sub ? Sub->ResolveModelHandle(handle) : nullptr;
    return (Sub && IsValid(Actor)) ? FromFVector(Sub->GetActorVelocity(Actor)) : v3d::dvec3{};
}

bool FV3DUnrealLuaHost::set_model_collision(v3d::lua_api::model_handle handle, bool enabled)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->SetModelGroupCollision(handle, enabled);
}

bool FV3DUnrealLuaHost::get_model_collision(v3d::lua_api::model_handle handle) const
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->GetModelGroupCollision(handle);
}

bool FV3DUnrealLuaHost::set_model_material(v3d::lua_api::model_handle handle, std::int32_t slot, std::string_view material_ref)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->SetModelGroupMaterial(handle, slot, FromView(material_ref));
}

bool FV3DUnrealLuaHost::set_model_material_scalar(
    v3d::lua_api::model_handle handle,
    std::int32_t slot,
    std::string_view param_name,
    float value)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->SetModelGroupMaterialScalar(handle, slot, FromView(param_name), value);
}

bool FV3DUnrealLuaHost::set_model_material_color(
    v3d::lua_api::model_handle handle,
    std::int32_t slot,
    std::string_view param_name,
    const v3d::lua_api::color_rgba& color)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->SetModelGroupMaterialColor(handle, slot, FromView(param_name), FLinearColor(color.r, color.g, color.b, color.a));
}

bool FV3DUnrealLuaHost::play_model_animation(
    v3d::lua_api::model_handle handle,
    std::string_view anim_name,
    bool loop,
    float rate)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->PlayModelGroupAnimation(handle, FromView(anim_name), loop, rate);
}

bool FV3DUnrealLuaHost::stop_model_animation(v3d::lua_api::model_handle handle)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->StopModelGroupAnimation(handle);
}

bool FV3DUnrealLuaHost::set_model_animation_rate(v3d::lua_api::model_handle handle, float rate)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->SetModelGroupAnimationRate(handle, rate);
}

v3d::dvec3 FV3DUnrealLuaHost::get_player_position() const
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub ? FromFVector(Sub->GetPlayerPosition()) : v3d::dvec3{};
}

bool FV3DUnrealLuaHost::set_player_position(const v3d::dvec3& position)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->SetPlayerPosition(ToFVector(position));
}

v3d::dvec3 FV3DUnrealLuaHost::get_player_rotation_deg() const
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub ? FromFVector(Sub->GetPlayerRotationDeg()) : v3d::dvec3{};
}

bool FV3DUnrealLuaHost::set_player_rotation_deg(const v3d::dvec3& pitch_yaw_roll)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->SetPlayerRotationDeg(ToFVector(pitch_yaw_roll));
}

v3d::dvec3 FV3DUnrealLuaHost::get_player_forward() const
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub ? FromFVector(Sub->GetPlayerForward()) : v3d::dvec3{1.0, 0.0, 0.0};
}

v3d::dvec3 FV3DUnrealLuaHost::get_player_velocity() const
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub ? FromFVector(Sub->GetPlayerVelocity()) : v3d::dvec3{};
}

bool FV3DUnrealLuaHost::add_player_impulse(const v3d::dvec3& impulse)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->AddPlayerImpulse(ToFVector(impulse));
}

double FV3DUnrealLuaHost::get_world_time() const
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return (Sub && Sub->GetWorld()) ? Sub->GetWorld()->GetTimeSeconds() : 0.0;
}

double FV3DUnrealLuaHost::get_time_of_day() const
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub ? Sub->GetTimeOfDay() : 12.0;
}

bool FV3DUnrealLuaHost::set_time_of_day(float hours)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->SetTimeOfDay(hours);
}

bool FV3DUnrealLuaHost::set_weather(std::string_view weather_name, float intensity)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->SetWeather(FromView(weather_name), intensity);
}

bool FV3DUnrealLuaHost::set_time_scale(float scale)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->SetTimeScale(scale);
}

void FV3DUnrealLuaHost::emit_event(std::string_view event_name)
{
    if (UV3DScriptSubsystem* Sub = Subsystem.Get())
    {
        Sub->DispatchEvent(FName(*FromView(event_name)));
    }
}

bool FV3DUnrealLuaHost::raycast(
    const v3d::dvec3& origin,
    const v3d::dvec3& direction,
    double max_distance,
    v3d::lua_api::raycast_hit& out_hit) const
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    if (!Sub) return false;
    FV3DScriptRaycastHit UeHit;
    if (!Sub->PerformRaycast(ToFVector(origin), ToFVector(direction), max_distance, UeHit) || !UeHit.bHit)
    {
        out_hit = v3d::lua_api::raycast_hit{};
        return false;
    }
    out_hit.hit = true;
    out_hit.position = FromFVector(UeHit.Position);
    out_hit.normal = FromFVector(UeHit.Normal);
    out_hit.distance = UeHit.Distance;
    out_hit.model = UeHit.ModelHandle;
    return true;
}

bool FV3DUnrealLuaHost::spawn_object(
    std::string_view name,
    std::string_view asset_ref,
    const v3d::dvec3& position,
    const v3d::dvec3& rotation_deg,
    const v3d::dvec3& scale)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->SpawnScriptedObject(FromView(name), FromView(asset_ref), ToFVector(position), ToFVector(rotation_deg), ToFVector(scale));
}

bool FV3DUnrealLuaHost::destroy_object(std::string_view name)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->DestroyScriptedObject(FromView(name), SelfActor.Get());
}

bool FV3DUnrealLuaHost::play_sound_at(std::string_view sound_name, const v3d::dvec3& position)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->PlaySoundAt(FromView(sound_name), ToFVector(position));
}

bool FV3DUnrealLuaHost::play_sound_2d(std::string_view sound_name, float volume, float pitch)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->PlaySound2D(FromView(sound_name), volume, pitch);
}

bool FV3DUnrealLuaHost::is_key_down(std::string_view key_name) const
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->IsKeyDown(FromView(key_name));
}

bool FV3DUnrealLuaHost::is_key_pressed(std::string_view key_name) const
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->IsKeyPressed(FromView(key_name));
}

bool FV3DUnrealLuaHost::show_hud_message(std::string_view text, float duration_seconds)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->ShowHudMessage(FromView(text), duration_seconds);
}

bool FV3DUnrealLuaHost::set_hud_text(std::string_view key, std::string_view text)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->SetHudText(FromView(key), FromView(text));
}

bool FV3DUnrealLuaHost::clear_hud_text(std::string_view key)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->ClearHudText(FromView(key));
}

bool FV3DUnrealLuaHost::set_hud_bar(std::string_view key, float value, float max_value, std::string_view label)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->SetHudBar(FromView(key), value, max_value, FromView(label));
}

bool FV3DUnrealLuaHost::send_chat_message(std::string_view text)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->BroadcastChatMessage(FromView(text));
}

bool FV3DUnrealLuaHost::set_state_number(std::string_view key, double value)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->SetStateNumber(FromView(key), value);
}

double FV3DUnrealLuaHost::get_state_number(std::string_view key, double default_value) const
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub ? Sub->GetStateNumber(FromView(key), default_value) : default_value;
}

bool FV3DUnrealLuaHost::set_state_string(std::string_view key, std::string_view value)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->SetStateString(FromView(key), FromView(value));
}

std::string FV3DUnrealLuaHost::get_state_string(std::string_view key, std::string_view default_value) const
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    if (!Sub) return std::string(default_value);
    return FStringHelper::ToUtf8(Sub->GetStateString(FromView(key), FromView(default_value)));
}

bool FV3DUnrealLuaHost::set_state_bool(std::string_view key, bool value)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->SetStateBool(FromView(key), value);
}

bool FV3DUnrealLuaHost::get_state_bool(std::string_view key, bool default_value) const
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub ? Sub->GetStateBool(FromView(key), default_value) : default_value;
}

bool FV3DUnrealLuaHost::has_state_key(std::string_view key) const
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->HasStateKey(FromView(key));
}

bool FV3DUnrealLuaHost::clear_state_key(std::string_view key)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->ClearStateKey(FromView(key));
}

void FV3DUnrealLuaHost::clear_all_state()
{
    if (UV3DScriptSubsystem* Sub = Subsystem.Get())
    {
        Sub->ClearAllGameState();
    }
}

void FV3DUnrealLuaHost::log_message(std::string_view message)
{
    const FString Text = FromView(message);
    UE_LOG(LogV3DLua, Log, TEXT("[Lua] %s"), *Text);
    if (UV3DScriptSubsystem* Sub = Subsystem.Get())
    {
        if (Sub->IsPrintToChatEnabled())
        {
            Sub->BroadcastChatMessage(Text);
        }
    }
}

bool FV3DUnrealLuaHost::is_print_to_chat_enabled() const { const auto* S = Subsystem.Get(); return !S || S->IsPrintToChatEnabled(); }
bool FV3DUnrealLuaHost::set_print_to_chat_enabled(bool enabled) { if (auto* S = Subsystem.Get()) { S->SetPrintToChatEnabled(enabled); return true; } return false; }


bool FV3DUnrealLuaHost::load_module_source(std::string_view module_name, std::string& out_bytes, bool& out_is_bytecode, std::string& out_chunk_name) const
{
    const auto* S = Subsystem.Get();
    if (!S) return false;
    TArray<uint8> Bytes;
    FString ChunkName;
    if (!S->TryLoadScriptModule(FromView(module_name), Bytes, out_is_bytecode, ChunkName))
    {
        return false;
    }
    out_bytes.assign(reinterpret_cast<const char*>(Bytes.GetData()), static_cast<size_t>(Bytes.Num()));
    out_chunk_name = FStringHelper::ToUtf8(ChunkName);
    return true;
}

bool FV3DUnrealLuaHost::is_player_paused() const { const auto* S = Subsystem.Get(); return S && S->IsPlayerPaused(); }
bool FV3DUnrealLuaHost::set_player_paused(bool paused) { auto* S = Subsystem.Get(); return S && S->SetPlayerPaused(paused); }
float FV3DUnrealLuaHost::get_player_health() const { const auto* S = Subsystem.Get(); return S ? S->GetPlayerHealth() : 100.0f; }
bool FV3DUnrealLuaHost::set_player_health(float health) { auto* S = Subsystem.Get(); return S && S->SetPlayerHealth(health); }
float FV3DUnrealLuaHost::get_player_max_health() const { const auto* S = Subsystem.Get(); return S ? S->GetPlayerMaxHealth() : 100.0f; }
bool FV3DUnrealLuaHost::set_player_max_health(float max_health) { auto* S = Subsystem.Get(); return S && S->SetPlayerMaxHealth(max_health); }
bool FV3DUnrealLuaHost::heal_player(float amount) { auto* S = Subsystem.Get(); return S && S->HealPlayer(amount); }
bool FV3DUnrealLuaHost::damage_player(float amount) { auto* S = Subsystem.Get(); return S && S->DamagePlayer(amount); }
bool FV3DUnrealLuaHost::kill_player() { auto* S = Subsystem.Get(); return S && S->KillPlayer(); }
bool FV3DUnrealLuaHost::respawn_player() { auto* S = Subsystem.Get(); return S && S->RespawnPlayer(); }
float FV3DUnrealLuaHost::get_player_mass() const { const auto* S = Subsystem.Get(); return S ? S->GetPlayerMass() : 80.0f; }
bool FV3DUnrealLuaHost::set_player_mass(float mass_kg) { auto* S = Subsystem.Get(); return S && S->SetPlayerMass(mass_kg); }
float FV3DUnrealLuaHost::get_player_speed() const { const auto* S = Subsystem.Get(); return S ? S->GetPlayerSpeed() : 0.0f; }
bool FV3DUnrealLuaHost::is_player_crouching() const { const auto* S = Subsystem.Get(); return S && S->IsPlayerCrouching(); }
bool FV3DUnrealLuaHost::is_player_sprinting() const { const auto* S = Subsystem.Get(); return S && S->IsPlayerSprinting(); }
bool FV3DUnrealLuaHost::is_player_swimming() const { const auto* S = Subsystem.Get(); return S && S->IsPlayerSwimming(); }
bool FV3DUnrealLuaHost::is_player_grounded() const { const auto* S = Subsystem.Get(); return !S || S->IsPlayerGrounded(); }
bool FV3DUnrealLuaHost::is_player_in_vehicle() const { const auto* S = Subsystem.Get(); return S && S->IsPlayerInVehicle(); }
bool FV3DUnrealLuaHost::is_player_ragdoll() const { const auto* S = Subsystem.Get(); return S && S->IsPlayerRagdoll(); }
bool FV3DUnrealLuaHost::is_player_flying() const { const auto* S = Subsystem.Get(); return S && S->IsPlayerFlying(); }
std::string FV3DUnrealLuaHost::get_player_game_mode() const { const auto* S = Subsystem.Get(); return S ? FStringHelper::ToUtf8(S->GetPlayerGameMode()) : std::string("Default"); }
bool FV3DUnrealLuaHost::set_player_game_mode(std::string_view mode) { auto* S = Subsystem.Get(); return S && S->SetPlayerGameMode(FromView(mode)); }
double FV3DUnrealLuaHost::get_player_status(std::string_view key, double default_value) const { const auto* S = Subsystem.Get(); return S ? S->GetPlayerStatus(FromView(key), default_value) : default_value; }
bool FV3DUnrealLuaHost::set_player_status(std::string_view key, double value) { auto* S = Subsystem.Get(); return S && S->SetPlayerStatus(FromView(key), value); }
bool FV3DUnrealLuaHost::has_player_status(std::string_view key) const { const auto* S = Subsystem.Get(); return S && S->HasPlayerStatus(FromView(key)); }
bool FV3DUnrealLuaHost::remove_player_status(std::string_view key) { auto* S = Subsystem.Get(); return S && S->RemovePlayerStatus(FromView(key)); }

bool FV3DUnrealLuaHost::is_world_paused() const { const auto* S = Subsystem.Get(); return S && S->IsWorldPaused(); }
bool FV3DUnrealLuaHost::set_world_paused(bool paused) { auto* S = Subsystem.Get(); return S && S->SetWorldPaused(paused); }
std::string FV3DUnrealLuaHost::get_world_name() const { const auto* S = Subsystem.Get(); return S ? FStringHelper::ToUtf8(S->GetWorldName()) : std::string(); }
double FV3DUnrealLuaHost::get_world_gravity() const { const auto* S = Subsystem.Get(); return S ? S->GetWorldGravity() : -980.0; }
bool FV3DUnrealLuaHost::is_ocean_enabled() const { const auto* S = Subsystem.Get(); return S && S->IsOceanEnabled(); }
double FV3DUnrealLuaHost::get_ocean_height() const { const auto* S = Subsystem.Get(); return S ? S->GetOceanHeight() : 0.0; }
std::string FV3DUnrealLuaHost::get_weather_name() const { const auto* S = Subsystem.Get(); return S ? FStringHelper::ToUtf8(S->GetWeatherName()) : std::string("Clear"); }
float FV3DUnrealLuaHost::get_weather_intensity() const { const auto* S = Subsystem.Get(); return S ? S->GetWeatherIntensity() : 0.0f; }
float FV3DUnrealLuaHost::get_time_scale() const { const auto* S = Subsystem.Get(); return S ? S->GetTimeScale() : 1.0f; }
double FV3DUnrealLuaHost::get_delta_time() const { const auto* S = Subsystem.Get(); return S ? S->GetLastDeltaTime() : 0.0; }
double FV3DUnrealLuaHost::get_fps() const { const auto* S = Subsystem.Get(); return S ? S->GetFPS() : 0.0; }
bool FV3DUnrealLuaHost::is_multiplayer() const { const auto* S = Subsystem.Get(); return S && S->IsMultiplayer(); }
std::int32_t FV3DUnrealLuaHost::get_player_count() const { const auto* S = Subsystem.Get(); return S ? S->GetPlayerCount() : 0; }
std::vector<v3d::lua_api::model_handle> FV3DUnrealLuaHost::get_all_model_handles() const
{
    std::vector<v3d::lua_api::model_handle> Out;
    if (const auto* S = Subsystem.Get())
    {
        TArray<uint32> Handles;
        S->GetAllModelHandles(Handles);
        Out.reserve(Handles.Num());
        for (uint32 H : Handles) Out.push_back(H);
    }
    return Out;
}

std::int32_t FV3DUnrealLuaHost::get_parallel_thread_count() const
{
    const auto* S = Subsystem.Get();
    return S ? S->GetParallelThreadCount() : 1;
}

void FV3DUnrealLuaHost::raycast_batch(
    const std::vector<v3d::dvec3>& origins,
    const std::vector<v3d::dvec3>& directions,
    double max_distance,
    std::vector<v3d::lua_api::raycast_hit>& out_hits) const
{
    out_hits.clear();
    const auto* S = Subsystem.Get();
    if (!S) return;
    const size_t Count = std::min(origins.size(), directions.size());
    TArray<FVector> FOrigins, FDirs;
    FOrigins.Reserve(static_cast<int32>(Count));
    FDirs.Reserve(static_cast<int32>(Count));
    for (size_t i = 0; i < Count; ++i)
    {
        FOrigins.Emplace(origins[i].x, origins[i].y, origins[i].z);
        FDirs.Emplace(directions[i].x, directions[i].y, directions[i].z);
    }
    TArray<FV3DScriptRaycastHit> Hits;
    S->PerformRaycastBatch(FOrigins, FDirs, max_distance, Hits);
    out_hits.reserve(Hits.Num());
    for (const auto& H : Hits)
    {
        v3d::lua_api::raycast_hit Out;
        Out.hit = H.bHit;
        Out.position = v3d::dvec3{H.Position.X, H.Position.Y, H.Position.Z};
        Out.normal = v3d::dvec3{H.Normal.X, H.Normal.Y, H.Normal.Z};
        Out.distance = H.Distance;
        Out.model = H.ModelHandle;
        out_hits.push_back(Out);
    }
}

void FV3DUnrealLuaHost::distance_batch(
    const std::vector<v3d::dvec3>& positions,
    const v3d::dvec3& origin,
    std::vector<double>& out_distances) const
{
    out_distances.clear();
    const auto* S = Subsystem.Get();
    if (!S) return;
    TArray<FVector> FPos;
    FPos.Reserve(static_cast<int32>(positions.size()));
    for (const auto& Pos : positions) FPos.Emplace(Pos.x, Pos.y, Pos.z);
    TArray<double> Dists;
    S->ComputeDistancesBatch(FPos, FVector(origin.x, origin.y, origin.z), Dists);
    out_distances.assign(Dists.GetData(), Dists.GetData() + Dists.Num());
}

double FV3DUnrealLuaHost::get_model_delta_time(v3d::lua_api::model_handle handle) const
{
    const auto* S = Subsystem.Get();
    return S ? S->GetModelDeltaTime(handle) : 0.0;
}

bool FV3DUnrealLuaHost::add_instance_tag(v3d::lua_api::model_handle handle, std::string_view tag)
{
    auto* S = Subsystem.Get();
    UWorld* World = S ? S->GetWorld() : nullptr;
    if (auto* TagSys = World ? World->GetSubsystem<UV3DTagSubsystem>() : nullptr)
    {
        return TagSys->AddInstanceTag(handle, FromView(tag));
    }
    return false;
}

bool FV3DUnrealLuaHost::remove_instance_tag(v3d::lua_api::model_handle handle, std::string_view tag)
{
    auto* S = Subsystem.Get();
    UWorld* World = S ? S->GetWorld() : nullptr;
    if (auto* TagSys = World ? World->GetSubsystem<UV3DTagSubsystem>() : nullptr)
    {
        return TagSys->RemoveInstanceTag(handle, FromView(tag));
    }
    return false;
}

bool FV3DUnrealLuaHost::has_instance_tag(v3d::lua_api::model_handle handle, std::string_view tag) const
{
    const auto* S = Subsystem.Get();
    UWorld* World = S ? S->GetWorld() : nullptr;
    if (const auto* TagSys = World ? World->GetSubsystem<UV3DTagSubsystem>() : nullptr)
    {
        return TagSys->HasInstanceTag(handle, FromView(tag));
    }
    return false;
}

std::vector<std::string> FV3DUnrealLuaHost::get_instance_tags(v3d::lua_api::model_handle handle) const
{
    std::vector<std::string> Out;
    const auto* S = Subsystem.Get();
    UWorld* World = S ? S->GetWorld() : nullptr;
    if (const auto* TagSys = World ? World->GetSubsystem<UV3DTagSubsystem>() : nullptr)
    {
        const TArray<FString> Tags = TagSys->GetInstanceTags(handle);
        Out.reserve(Tags.Num());
        for (const FString& T : Tags) Out.push_back(FStringHelper::ToUtf8(T));
    }
    return Out;
}

std::vector<v3d::lua_api::model_handle> FV3DUnrealLuaHost::find_models_by_instance_tag(std::string_view tag) const
{
    std::vector<v3d::lua_api::model_handle> Out;
    const auto* S = Subsystem.Get();
    UWorld* World = S ? S->GetWorld() : nullptr;
    if (const auto* TagSys = World ? World->GetSubsystem<UV3DTagSubsystem>() : nullptr)
    {
        const TArray<uint32> Handles = TagSys->FindModelsByInstanceTag(FromView(tag));
        Out.assign(Handles.GetData(), Handles.GetData() + Handles.Num());
    }
    return Out;
}

bool FV3DUnrealLuaHost::has_global_tag(v3d::lua_api::model_handle handle, std::string_view tag) const
{
    const auto* S = Subsystem.Get();
    UWorld* World = S ? S->GetWorld() : nullptr;
    if (const auto* TagSys = World ? World->GetSubsystem<UV3DTagSubsystem>() : nullptr)
    {
        return TagSys->HasGlobalTag(handle, FromView(tag));
    }
    return false;
}

std::vector<std::string> FV3DUnrealLuaHost::get_global_tags(v3d::lua_api::model_handle handle) const
{
    std::vector<std::string> Out;
    const auto* S = Subsystem.Get();
    UWorld* World = S ? S->GetWorld() : nullptr;
    if (const auto* TagSys = World ? World->GetSubsystem<UV3DTagSubsystem>() : nullptr)
    {
        const TArray<FString> Tags = TagSys->GetGlobalTags(handle);
        Out.reserve(Tags.Num());
        for (const FString& T : Tags) Out.push_back(FStringHelper::ToUtf8(T));
    }
    return Out;
}

std::vector<v3d::lua_api::model_handle> FV3DUnrealLuaHost::find_models_by_global_tag(std::string_view tag) const
{
    std::vector<v3d::lua_api::model_handle> Out;
    const auto* S = Subsystem.Get();
    UWorld* World = S ? S->GetWorld() : nullptr;
    if (const auto* TagSys = World ? World->GetSubsystem<UV3DTagSubsystem>() : nullptr)
    {
        const TArray<uint32> Handles = TagSys->FindModelsByGlobalTag(FromView(tag));
        Out.assign(Handles.GetData(), Handles.GetData() + Handles.Num());
    }
    return Out;
}

std::vector<v3d::lua_api::model_handle> FV3DUnrealLuaHost::find_models_by_tag(std::string_view tag) const
{
    std::vector<v3d::lua_api::model_handle> Out;
    const auto* S = Subsystem.Get();
    UWorld* World = S ? S->GetWorld() : nullptr;
    if (const auto* TagSys = World ? World->GetSubsystem<UV3DTagSubsystem>() : nullptr)
    {
        const TArray<uint32> Handles = TagSys->FindModelsByTag(FromView(tag));
        Out.assign(Handles.GetData(), Handles.GetData() + Handles.Num());
    }
    return Out;
}

bool FV3DUnrealLuaHost::nav_move_to(v3d::lua_api::model_handle handle, const v3d::dvec3& target, float speed_cm_s,
                                    bool road_only, float acceptance_radius_cm)
{
    auto* S = Subsystem.Get();
    UWorld* World = S ? S->GetWorld() : nullptr;
    AActor* Actor = S ? S->ResolveModelHandle(handle) : nullptr;
    if (auto* NavSys = World ? World->GetSubsystem<UV3DAINavigationSubsystem>() : nullptr; NavSys && IsValid(Actor))
    {
        return NavSys->MoveModelTo(handle, Actor, ToFVector(target), speed_cm_s, road_only, acceptance_radius_cm);
    }
    return false;
}

bool FV3DUnrealLuaHost::nav_stop(v3d::lua_api::model_handle handle)
{
    auto* S = Subsystem.Get();
    UWorld* World = S ? S->GetWorld() : nullptr;
    if (auto* NavSys = World ? World->GetSubsystem<UV3DAINavigationSubsystem>() : nullptr)
    {
        return NavSys->StopModel(handle);
    }
    return false;
}

bool FV3DUnrealLuaHost::nav_is_moving(v3d::lua_api::model_handle handle) const
{
    const auto* S = Subsystem.Get();
    UWorld* World = S ? S->GetWorld() : nullptr;
    if (const auto* NavSys = World ? World->GetSubsystem<UV3DAINavigationSubsystem>() : nullptr)
    {
        return NavSys->IsModelMoving(handle);
    }
    return false;
}

bool FV3DUnrealLuaHost::nav_find_path(const v3d::dvec3& from, const v3d::dvec3& to, bool road_only,
                                      std::vector<v3d::dvec3>& out_points) const
{
    out_points.clear();
    const auto* S = Subsystem.Get();
    UWorld* World = S ? S->GetWorld() : nullptr;
    if (const auto* NavSys = World ? World->GetSubsystem<UV3DAINavigationSubsystem>() : nullptr)
    {
        TArray<FVector> Pts;
        if (NavSys->FindPath(ToFVector(from), ToFVector(to), road_only, Pts))
        {
            out_points.reserve(Pts.Num());
            for (const FVector& P : Pts) out_points.push_back(FromFVector(P));
            return true;
        }
    }
    return false;
}

std::vector<std::string> FV3DUnrealLuaHost::ai_list_models() const
{
    std::vector<std::string> Out;
    const auto* S = Subsystem.Get();
    UWorld* World = S ? S->GetWorld() : nullptr;
    if (const auto* AISys = World ? World->GetSubsystem<UV3DAISubsystem>() : nullptr)
    {
        const TArray<FString> Models = AISys->ListAvailableModels();
        Out.reserve(Models.Num());
        for (const FString& M : Models) Out.push_back(FStringHelper::ToUtf8(M));
    }
    return Out;
}

std::string FV3DUnrealLuaHost::ai_backend_info() const
{
    const auto* S = Subsystem.Get();
    UWorld* World = S ? S->GetWorld() : nullptr;
    if (const auto* AISys = World ? World->GetSubsystem<UV3DAISubsystem>() : nullptr)
    {
        return FStringHelper::ToUtf8(AISys->GetHardwareBackendInfo());
    }
    return "CPU_SIMD";
}

v3d::lua_api::ai_model_handle FV3DUnrealLuaHost::ai_load_model(std::string_view model_name, std::string_view accel_hint)
{
    auto* S = Subsystem.Get();
    UWorld* World = S ? S->GetWorld() : nullptr;
    if (auto* AISys = World ? World->GetSubsystem<UV3DAISubsystem>() : nullptr)
    {
        FString Err;
        const uint32 Handle = AISys->LoadModel(FromView(model_name), FromView(accel_hint), Err);
        if (Handle == 0 && !Err.IsEmpty())
        {
            UE_LOG(LogV3DLua, Warning, TEXT("ai.load('%s') failed: %s"), *FromView(model_name), *Err);
        }
        return Handle;
    }
    return v3d::lua_api::invalid_ai_model_handle;
}

bool FV3DUnrealLuaHost::ai_unload_model(v3d::lua_api::ai_model_handle handle)
{
    auto* S = Subsystem.Get();
    UWorld* World = S ? S->GetWorld() : nullptr;
    if (auto* AISys = World ? World->GetSubsystem<UV3DAISubsystem>() : nullptr)
    {
        return AISys->UnloadModel(handle);
    }
    return false;
}

bool FV3DUnrealLuaHost::ai_infer(v3d::lua_api::ai_model_handle handle, const std::vector<float>& input,
                                 std::vector<float>& out_output)
{
    out_output.clear();
    auto* S = Subsystem.Get();
    UWorld* World = S ? S->GetWorld() : nullptr;
    if (auto* AISys = World ? World->GetSubsystem<UV3DAISubsystem>() : nullptr)
    {
        TArray<float> InArr;
        InArr.Append(input.data(), static_cast<int32>(input.size()));
        TArray<float> OutArr;
        FString Err;
        if (AISys->Infer(handle, InArr, OutArr, Err))
        {
            out_output.assign(OutArr.GetData(), OutArr.GetData() + OutArr.Num());
            return true;
        }
    }
    return false;
}

bool FV3DUnrealLuaHost::ai_encode(v3d::lua_api::ai_model_handle handle, const std::vector<float>& input,
                                  std::vector<float>& out_latent)
{
    out_latent.clear();
    auto* S = Subsystem.Get();
    UWorld* World = S ? S->GetWorld() : nullptr;
    if (auto* AISys = World ? World->GetSubsystem<UV3DAISubsystem>() : nullptr)
    {
        TArray<float> InArr;
        InArr.Append(input.data(), static_cast<int32>(input.size()));
        TArray<float> OutArr;
        FString Err;
        if (AISys->Encode(handle, InArr, OutArr, Err))
        {
            out_latent.assign(OutArr.GetData(), OutArr.GetData() + OutArr.Num());
            return true;
        }
    }
    return false;
}

bool FV3DUnrealLuaHost::ai_decode(v3d::lua_api::ai_model_handle handle, const std::vector<float>& latent,
                                  std::vector<float>& out_output)
{
    out_output.clear();
    auto* S = Subsystem.Get();
    UWorld* World = S ? S->GetWorld() : nullptr;
    if (auto* AISys = World ? World->GetSubsystem<UV3DAISubsystem>() : nullptr)
    {
        TArray<float> InArr;
        InArr.Append(latent.data(), static_cast<int32>(latent.size()));
        TArray<float> OutArr;
        FString Err;
        if (AISys->Decode(handle, InArr, OutArr, Err))
        {
            out_output.assign(OutArr.GetData(), OutArr.GetData() + OutArr.Num());
            return true;
        }
    }
    return false;
}

v3d::dvec3 FV3DUnrealLuaHost::camera_get_position() const { const auto* S = Subsystem.Get(); return S ? FromFVector(S->GetCameraPosition()) : v3d::dvec3{}; }
v3d::dvec3 FV3DUnrealLuaHost::camera_get_rotation_deg() const { const auto* S = Subsystem.Get(); return S ? FromFVector(S->GetCameraRotationDeg()) : v3d::dvec3{}; }
float FV3DUnrealLuaHost::camera_get_fov() const { const auto* S = Subsystem.Get(); return S ? S->GetCameraFOV() : 90.0f; }
bool FV3DUnrealLuaHost::camera_set_fov(float fov_deg) { auto* S = Subsystem.Get(); return S && S->SetCameraFOV(fov_deg); }
bool FV3DUnrealLuaHost::camera_shake(float intensity, float duration_sec) { auto* S = Subsystem.Get(); return S && S->TriggerCameraShake(intensity, duration_sec); }

bool FV3DUnrealLuaHost::storage_set_string(std::string_view key, std::string_view value) { auto* S = Subsystem.Get(); return S && S->SetStorageString(FromView(key), FromView(value)); }
std::string FV3DUnrealLuaHost::storage_get_string(std::string_view key, std::string_view default_value) const { const auto* S = Subsystem.Get(); return S ? FStringHelper::ToUtf8(S->GetStorageString(FromView(key), FromView(default_value))) : std::string(default_value); }
bool FV3DUnrealLuaHost::storage_has_key(std::string_view key) const { const auto* S = Subsystem.Get(); return S && S->HasStorageKey(FromView(key)); }
bool FV3DUnrealLuaHost::storage_delete_key(std::string_view key) { auto* S = Subsystem.Get(); return S && S->DeleteStorageKey(FromView(key)); }

std::vector<v3d::lua_api::model_handle> FV3DUnrealLuaHost::physics_overlap_sphere(const v3d::dvec3& center, double radius_cm) const
{
    std::vector<v3d::lua_api::model_handle> Out;
    if (const auto* S = Subsystem.Get())
    {
        TArray<uint32> Handles;
        S->OverlapSphereModels(ToFVector(center), radius_cm, Handles);
        Out.assign(Handles.GetData(), Handles.GetData() + Handles.Num());
    }
    return Out;
}

bool FV3DUnrealLuaHost::system_quit_world() { auto* S = Subsystem.Get(); return S && S->RequestQuitWorld(); }
bool FV3DUnrealLuaHost::system_load_world(std::string_view world_name) { auto* S = Subsystem.Get(); return S && S->RequestLoadWorld(FromView(world_name)); }

// ============================================================================
// FV3DLuaCompiler
// ============================================================================

bool FV3DLuaCompiler::IsLuaAvailable()
{
#if WITH_V3D_LUA
    return true;
#else
    return false;
#endif
}

bool FV3DLuaCompiler::CompileSourceToV3DBinary(
    const FString& Source,
    const FString& ChunkName,
    TArray<uint8>& OutBinaryBytes,
    FString& OutError,
    bool bStripDebug)
{
    OutBinaryBytes.Reset();
    OutError.Reset();

#if WITH_V3D_LUA
    lua_State* L = luaL_newstate();
    if (!L)
    {
        OutError = TEXT("Failed to allocate Lua 5.5 compiler state.");
        return false;
    }

    const std::string SourceUtf8 = FStringHelper::ToUtf8(Source);
    const std::string ChunkUtf8 = FStringHelper::ToUtf8(ChunkName.IsEmpty() ? TEXT("=script.lua") : (TEXT("@") + ChunkName));

    const int LoadStatus = luaL_loadbufferx(L, SourceUtf8.data(), SourceUtf8.size(), ChunkUtf8.c_str(), "t");
    if (LoadStatus != LUA_OK)
    {
        OutError = ReadLuaString(L, -1, TEXT("Lua syntax error"));
        lua_close(L);
        return false;
    }

    TArray<uint8> RawBytecode;
    const size_t ReserveBytes = FMath::Min<size_t>(SourceUtf8.size(), v3d::limits::max_script_bytes);
    RawBytecode.Reserve(FMath::Max(256, static_cast<int32>(ReserveBytes)));
    const int DumpStatus = lua_dump(L, &LuaDumpWriter, &RawBytecode, bStripDebug ? 1 : 0);
    lua_close(L);

    if (DumpStatus != 0 || RawBytecode.IsEmpty())
    {
        OutError = TEXT("Lua 5.5 bytecode dump failed or exceeded 2 MiB limit.");
        return false;
    }

    std::string Name = FStringHelper::ToUtf8(ChunkName);
    v3dlua_script_asset Asset{};
    Asset.name = {Name.data(), Name.size()};
    Asset.lua_version_num = V3DLUA_TARGET_LUA_VERSION_NUM;
    Asset.kind = V3DLUA_PAYLOAD_BYTECODE;
    Asset.flags = bStripDebug ? V3DLUA_FLAG_DEBUG_STRIPPED : 0u;
    Asset.bytecode = {RawBytecode.GetData(), static_cast<size_t>(RawBytecode.Num()), static_cast<size_t>(RawBytecode.Num())};

    v3d_bytes Framed{};
    char Error[256]{};
    if (!v3dlua_encode_script_asset(&Asset, &Framed, Error, sizeof(Error)))
    {
        OutError = FStringHelper::FromUtf8(Error);
        return false;
    }
    OutBinaryBytes.Append(Framed.data, static_cast<int32>(Framed.size));
    v3d_free_bytes(&Framed);
    return true;
#else
    OutError = TEXT("Lua 5.5 compiler is not available (WITH_V3D_LUA=0).");
    return false;
#endif
}

bool FV3DLuaCompiler::DecodeV3DBinary(
    const TArray<uint8>& BinaryBytes,
    TArray<uint8>& OutRawPayload,
    FString& OutError)
{
    OutError.Reset();
    v3dlua_script_view View{};
    char Error[256]{};
    if (!v3dlua_view_script_asset(BinaryBytes.GetData(), BinaryBytes.Num(), &View, Error, sizeof(Error)))
    {
        OutRawPayload.Reset();
        OutError = FStringHelper::FromUtf8(Error);
        return false;
    }
    // Allow callers to extract into the input array itself.
    if (&OutRawPayload == &BinaryBytes)
    {
        FMemory::Memmove(OutRawPayload.GetData(), View.bytecode, View.bytecode_size);
        OutRawPayload.SetNum(static_cast<int32>(View.bytecode_size), EAllowShrinking::No);
    }
    else
    {
        OutRawPayload.Reset(static_cast<int32>(View.bytecode_size));
        OutRawPayload.Append(View.bytecode, static_cast<int32>(View.bytecode_size));
    }
    return true;
}

// ============================================================================
// FV3DLuaVM
// ============================================================================

FV3DLuaVM::~FV3DLuaVM()
{
    Reset();
}

FV3DLuaVM::FV3DLuaVM(FV3DLuaVM&& Other) noexcept
{
    *this = MoveTemp(Other);
}

FV3DLuaVM& FV3DLuaVM::operator=(FV3DLuaVM&& Other) noexcept
{
    if (this != &Other)
    {
        Reset();
        const bool bOtherUsedOwnedHost = (Other.Host == Other.OwnedHost.Get());
        L = Other.L;
        OwnedHost = MoveTemp(Other.OwnedHost);
        Host = bOtherUsedOwnedHost ? OwnedHost.Get() : Other.Host;
        bLoaded = Other.bLoaded;
        bHasModelTick = Other.bHasModelTick;
        bSystemAwakeInvoked = Other.bSystemAwakeInvoked;
        bSystemStartInvoked = Other.bSystemStartInvoked;
        bModelStartInvoked = Other.bModelStartInvoked;
        BoundModels = MoveTemp(Other.BoundModels);
        SystemAwakeRefs = MoveTemp(Other.SystemAwakeRefs);
        SystemStartRefs = MoveTemp(Other.SystemStartRefs);
        SystemTickRefs = MoveTemp(Other.SystemTickRefs);
        SystemDestroyRefs = MoveTemp(Other.SystemDestroyRefs);
        SystemExitRefs = MoveTemp(Other.SystemExitRefs);
        ModelTickRefs = MoveTemp(Other.ModelTickRefs);
        ModelInteractRefs = MoveTemp(Other.ModelInteractRefs);
        ModelEnterRefs = MoveTemp(Other.ModelEnterRefs);
        ModelExitRefs = MoveTemp(Other.ModelExitRefs);
        CustomEventRefs = MoveTemp(Other.CustomEventRefs);
        ExposedFunctions = MoveTemp(Other.ExposedFunctions);
        Timers = MoveTemp(Other.Timers);
        bDispatchingTimers = Other.bDispatchingTimers;
        bTimersCancelled = Other.bTimersCancelled;
        NextTimerId = Other.NextTimerId;

        Other.L = nullptr;
        Other.Host = nullptr;
        Other.bLoaded = false;
        Other.bHasModelTick = false;
        Other.bSystemAwakeInvoked = false;
        Other.bSystemStartInvoked = false;
        Other.bModelStartInvoked = false;
        Other.bDispatchingTimers = false;
        Other.bTimersCancelled = false;
        Other.NextTimerId = 1;

#if WITH_V3D_LUA
        if (L)
        {
            lua_pushlightuserdata(L, this);
            lua_setfield(L, LUA_REGISTRYINDEX, kVMRegistryKey);
        }
#endif
    }
    return *this;
}

void FV3DLuaVM::UnrefAllCallbacks()
{
#if WITH_V3D_LUA
    if (L)
    {
        auto UnrefArray = [this](TArray<int32>& Refs)
        {
            for (int32 Ref : Refs)
            {
                if (Ref != LUA_NOREF && Ref != LUA_REFNIL) luaL_unref(L, LUA_REGISTRYINDEX, Ref);
            }
            Refs.Reset();
        };
        UnrefArray(SystemAwakeRefs);
        UnrefArray(SystemStartRefs);
        UnrefArray(SystemTickRefs);
        UnrefArray(SystemDestroyRefs);
        UnrefArray(SystemExitRefs);
        for (auto& Pair : ModelTickRefs) UnrefArray(Pair.Value);
        for (auto& Pair : ModelInteractRefs) UnrefArray(Pair.Value);
        for (auto& Pair : ModelEnterRefs) UnrefArray(Pair.Value);
        for (auto& Pair : ModelExitRefs) UnrefArray(Pair.Value);
        for (auto& Pair : CustomEventRefs) UnrefArray(Pair.Value);
        for (auto& Pair : ExposedFunctions)
        {
            if (Pair.Value != LUA_NOREF && Pair.Value != LUA_REFNIL) luaL_unref(L, LUA_REGISTRYINDEX, Pair.Value);
        }
        for (auto& T : Timers)
        {
            if (T.FuncRef != LUA_NOREF && T.FuncRef != LUA_REFNIL) luaL_unref(L, LUA_REGISTRYINDEX, T.FuncRef);
        }
    }
#endif
#if WITH_V3D_LUA
    if (L)
    {
        for (auto& M : BoundModels)
        {
            if (M.TableRef != LUA_NOREF && M.TableRef != LUA_REFNIL) luaL_unref(L, LUA_REGISTRYINDEX, M.TableRef);
            if (M.StartRef != LUA_NOREF && M.StartRef != LUA_REFNIL) luaL_unref(L, LUA_REGISTRYINDEX, M.StartRef);
            if (M.TickRef != LUA_NOREF && M.TickRef != LUA_REFNIL) luaL_unref(L, LUA_REGISTRYINDEX, M.TickRef);
            if (M.DestroyRef != LUA_NOREF && M.DestroyRef != LUA_REFNIL) luaL_unref(L, LUA_REGISTRYINDEX, M.DestroyRef);
            if (M.InteractRef != LUA_NOREF && M.InteractRef != LUA_REFNIL) luaL_unref(L, LUA_REGISTRYINDEX, M.InteractRef);
            if (M.EnterRef != LUA_NOREF && M.EnterRef != LUA_REFNIL) luaL_unref(L, LUA_REGISTRYINDEX, M.EnterRef);
            if (M.ExitRef != LUA_NOREF && M.ExitRef != LUA_REFNIL) luaL_unref(L, LUA_REGISTRYINDEX, M.ExitRef);
            if (M.EventRef != LUA_NOREF && M.EventRef != LUA_REFNIL) luaL_unref(L, LUA_REGISTRYINDEX, M.EventRef);
        }
    }
#endif
    BoundModels.Reset();
    SystemAwakeRefs.Reset();
    SystemStartRefs.Reset();
    SystemTickRefs.Reset();
    SystemDestroyRefs.Reset();
    SystemExitRefs.Reset();
    ModelTickRefs.Reset();
    ModelInteractRefs.Reset();
    ModelEnterRefs.Reset();
    ModelExitRefs.Reset();
    CustomEventRefs.Reset();
    ExposedFunctions.Reset();
    Timers.Reset();
    NextTimerId = 1;
}

void FV3DLuaVM::Reset()
{
    UnrefAllCallbacks();
#if WITH_V3D_LUA
    if (L)
    {
        lua_close(L);
        L = nullptr;
    }
#endif
    if (OwnedHost.IsValid())
    {
        OwnedHost->Reset();
    }
    Host = nullptr;
    bLoaded = false;
    bHasModelTick = false;
    bSystemAwakeInvoked = false;
    bSystemStartInvoked = false;
    bModelStartInvoked = false;
}

bool FV3DLuaVM::InitializeState(UV3DScriptSubsystem* InSubsystem, AActor* InSelfActor, FString& OutError)
{
    Reset();
    if (!OwnedHost.IsValid())
    {
        OwnedHost = MakeUnique<FV3DUnrealLuaHost>(InSubsystem, InSelfActor);
    }
    else
    {
        OwnedHost->Bind(InSubsystem, InSelfActor);
    }
    Host = OwnedHost.Get();

#if WITH_V3D_LUA
    L = luaL_newstate();
    if (!L)
    {
        OutError = TEXT("Failed to create Lua 5.5 state.");
        return false;
    }

    // Register the shared Lua standard library allowlist.
    v3dlua::open_safe_libs(L);
    // Enable Lua 5.5 generational GC for low-latency Tick(dt) frames and tighter memory usage.
    lua_gc(L, LUA_GCGEN, 20, 100);

    lua_pushlightuserdata(L, this);
    lua_setfield(L, LUA_REGISTRYINDEX, kVMRegistryKey);

    RegisterBuiltins();
    return true;
#else
    OutError = TEXT("Lua 5.5 runtime is not compiled in (place Lua 5.5 public headers in V3DRuntime/Public/Format/lua/ and C sources in V3DRuntime/Private/Format/lua/).");
    return false;
#endif
}

void FV3DLuaVM::RegisterBuiltins()
{
#if WITH_V3D_LUA
    if (!L) return;
    using namespace v3d::lua_api;

    // vec3 metatable
    if (luaL_newmetatable(L, vec3_fields::metatable))
    {
        lua_pushcfunction(L, Lua_Vec3Add); lua_setfield(L, -2, "__add");
        lua_pushcfunction(L, Lua_Vec3Sub); lua_setfield(L, -2, "__sub");
        lua_pushcfunction(L, Lua_Vec3Mul); lua_setfield(L, -2, "__mul");
        lua_newtable(L);
        lua_pushcfunction(L, Lua_Vec3Length); lua_setfield(L, -2, vec3_fields::length);
        lua_pushcfunction(L, Lua_Vec3Normalize); lua_setfield(L, -2, vec3_fields::normalize);
        lua_pushcfunction(L, Lua_Vec3Dot); lua_setfield(L, -2, vec3_fields::dot);
        lua_pushcfunction(L, Lua_Vec3Cross); lua_setfield(L, -2, vec3_fields::cross);
        lua_pushcfunction(L, Lua_Vec3Distance); lua_setfield(L, -2, vec3_fields::distance);
        lua_setfield(L, -2, "__index");
    }
    lua_pop(L, 1);

    // Install custom V3D module searcher for safe project-wide require().
    RegisterRequireSearcher();

    // Callable `model` table supporting `model("Glb", "Mesh")` and `model.dt`.
    lua_createtable(L, 0, 1);
    lua_createtable(L, 0, 2);
    lua_pushcfunction(L, Lua_FindModel);
    lua_setfield(L, -2, "__call");
    lua_pushcfunction(L, [](lua_State* LS) -> int {
        const std::string_view Key = ReadLuaStringView(LS, 2);
        if (Key == "dt")
        {
            auto* H = GetHostFromState(LS);
            lua_pushnumber(LS, H ? H->get_delta_time() : 0.0);
            return 1;
        }
        lua_pushnil(LS);
        return 1;
    });
    lua_setfield(L, -2, "__index");
    lua_setmetatable(L, -2);
    lua_setglobal(L, globals::model);

    // Global `system` module (`system.main()` / `system.main`, `system.dt`, `system.quit()`, `system.loadWorld()`)
    lua_createtable(L, 0, 4);
    Lua_SystemMain(L); lua_setfield(L, -2, "main");
    lua_pushcfunction(L, Lua_SystemQuit); lua_setfield(L, -2, "quit");
    lua_pushcfunction(L, Lua_SystemLoadWorld); lua_setfield(L, -2, "loadWorld");
    lua_createtable(L, 0, 1);
    lua_pushcfunction(L, Lua_SystemIndex); lua_setfield(L, -2, "__index");
    lua_setmetatable(L, -2);
    lua_setglobal(L, "system");

    lua_register(L, globals::find_model, Lua_FindModel);
    lua_register(L, globals::vec3, Lua_Vec3New);
    lua_register(L, globals::expose, Lua_Expose);
    lua_register(L, globals::register_function, Lua_Expose);
    lua_register(L, globals::on_event, Lua_OnEvent);
    lua_register(L, globals::print, Lua_PrintLog);
    lua_register(L, globals::log, Lua_PrintLog);

    static const luaL_Reg PlayerLib[] = {
        { player_methods::get_position, Lua_PlayerGetPos },
        { player_methods::set_position, Lua_PlayerSetPos },
        { player_methods::teleport, Lua_PlayerSetPos },
        { player_methods::get_rotation, Lua_PlayerGetRot },
        { player_methods::set_rotation, Lua_PlayerSetRot },
        { player_methods::get_forward, Lua_PlayerGetForward },
        { player_methods::get_velocity, Lua_PlayerGetVelocity },
        { player_methods::add_impulse, Lua_PlayerAddImpulse },
        { "isPaused", Lua_PlayerIsPaused },
        { "setPaused", Lua_PlayerSetPaused },
        { "getHealth", Lua_PlayerGetHealth },
        { "setHealth", Lua_PlayerSetHealth },
        { "getMaxHealth", Lua_PlayerGetMaxHealth },
        { "setMaxHealth", Lua_PlayerSetMaxHealth },
        { "heal", Lua_PlayerHeal },
        { "damage", Lua_PlayerDamage },
        { "kill", Lua_PlayerKill },
        { "respawn", Lua_PlayerRespawn },
        { "getMass", Lua_PlayerGetMass },
        { "setMass", Lua_PlayerSetMass },
        { "getSpeed", Lua_PlayerGetSpeed },
        { "isCrouching", Lua_PlayerIsCrouching },
        { "isSprinting", Lua_PlayerIsSprinting },
        { "isSwimming", Lua_PlayerIsSwimming },
        { "isGrounded", Lua_PlayerIsGrounded },
        { "isInVehicle", Lua_PlayerIsInVehicle },
        { "isRagdoll", Lua_PlayerIsRagdoll },
        { "isFlying", Lua_PlayerIsFlying },
        { "getGameMode", Lua_PlayerGetGameMode },
        { "setGameMode", Lua_PlayerSetGameMode },
        { "getStatus", Lua_PlayerGetStatus },
        { "setStatus", Lua_PlayerSetStatus },
        { "hasStatus", Lua_PlayerHasStatus },
        { "removeStatus", Lua_PlayerRemoveStatus },
        { nullptr, nullptr }
    };
    RegisterGlobalTable(L, modules::player, PlayerLib);

    static const luaL_Reg WorldLib[] = {
        { world_methods::get_time, Lua_WorldGetTime },
        { world_methods::get_time_of_day, Lua_WorldGetTimeOfDay },
        { world_methods::set_time_of_day, Lua_WorldSetTimeOfDay },
        { world_methods::set_weather, Lua_WorldSetWeather },
        { world_methods::set_time_scale, Lua_WorldSetTimeScale },
        { world_methods::emit, Lua_WorldEmit },
        { world_methods::raycast, Lua_WorldRaycast },
        { world_methods::spawn, Lua_WorldSpawn },
        { world_methods::destroy, Lua_WorldDestroy },
        { "isPaused", Lua_WorldIsPaused },
        { "setPaused", Lua_WorldSetPaused },
        { "getName", Lua_WorldGetName },
        { "getGravity", Lua_WorldGetGravity },
        { "isOceanEnabled", Lua_WorldIsOceanEnabled },
        { "getOceanHeight", Lua_WorldGetOceanHeight },
        { "getWeather", Lua_WorldGetWeatherName },
        { "getWeatherIntensity", Lua_WorldGetWeatherIntensity },
        { "getTimeScale", Lua_WorldGetTimeScale },
        { "getDeltaTime", Lua_WorldGetDeltaTime },
        { "getFPS", Lua_WorldGetFPS },
        { "isMultiplayer", Lua_WorldIsMultiplayer },
        { "getPlayerCount", Lua_WorldGetPlayerCount },
        { "getPrintToChat", Lua_WorldGetPrintToChat },
        { "setPrintToChat", Lua_WorldSetPrintToChat },
        { nullptr, nullptr }
    };
    RegisterGlobalTable(L, modules::world, WorldLib);

    static const luaL_Reg SoundLib[] = {
        { sound_methods::play, Lua_SoundPlay },
        { sound_methods::play_2d, Lua_SoundPlay2D },
        { nullptr, nullptr }
    };
    RegisterGlobalTable(L, modules::sound, SoundLib);

    static const luaL_Reg InputLib[] = {
        { input_methods::is_key_down, Lua_InputIsKeyDown },
        { input_methods::is_key_pressed, Lua_InputIsKeyPressed },
        { nullptr, nullptr }
    };
    RegisterGlobalTable(L, modules::input, InputLib);

    static const luaL_Reg HudLib[] = {
        { hud_methods::show_message, Lua_HudShowMessage },
        { hud_methods::set_text, Lua_HudSetText },
        { hud_methods::clear_text, Lua_HudClearText },
        { hud_methods::set_bar, Lua_HudSetBar },
        { nullptr, nullptr }
    };
    RegisterGlobalTable(L, modules::hud, HudLib);

    static const luaL_Reg ChatLib[] = {
        { chat_methods::send, Lua_ChatSend },
        { chat_methods::broadcast, Lua_ChatSend },
        { nullptr, nullptr }
    };
    RegisterGlobalTable(L, modules::chat, ChatLib);

    static const luaL_Reg StateLib[] = {
        { state_methods::set_number, Lua_StateSetNumber },
        { state_methods::get_number, Lua_StateGetNumber },
        { state_methods::set_string, Lua_StateSetString },
        { state_methods::get_string, Lua_StateGetString },
        { state_methods::set_bool, Lua_StateSetBool },
        { state_methods::get_bool, Lua_StateGetBool },
        { state_methods::has, Lua_StateHas },
        { state_methods::clear, Lua_StateClear },
        { state_methods::clear_all, Lua_StateClearAll },
        { nullptr, nullptr }
    };
    RegisterGlobalTable(L, modules::state, StateLib);

    static const luaL_Reg TimerLib[] = {
        { timer_methods::after, Lua_TimerAfter },
        { timer_methods::every, Lua_TimerEvery },
        { timer_methods::cancel, Lua_TimerCancel },
        { nullptr, nullptr }
    };
    RegisterGlobalTable(L, modules::timer, TimerLib);

    static const luaL_Reg ParallelLib[] = {
        { "threadCount", Lua_ParallelThreadCount },
        { "distanceBatch", Lua_ParallelDistanceBatch },
        { "raycastBatch", Lua_ParallelRaycastBatch },
        { "forChunks", Lua_ParallelForChunks },
        { nullptr, nullptr }
    };
    RegisterGlobalTable(L, modules::parallel, ParallelLib);

    static const luaL_Reg TagLib[] = {
        { "add", Lua_TagAdd },
        { "remove", Lua_TagRemove },
        { "has", Lua_TagHas },
        { "hasGlobal", Lua_TagHasGlobal },
        { "get", Lua_TagGet },
        { "getGlobal", Lua_TagGetGlobal },
        { "find", Lua_TagFind },
        { "findInstance", Lua_TagFindInstance },
        { "findGlobal", Lua_TagFindGlobal },
        { "isReserved", Lua_TagIsReserved },
        { "reservedList", Lua_TagReservedList },
        { nullptr, nullptr }
    };
    RegisterGlobalTable(L, "tag", TagLib);

    static const luaL_Reg NavLib[] = {
        { "moveTo", Lua_NavMoveTo },
        { "move_to", Lua_NavMoveTo },
        { "stop", Lua_NavStop },
        { "isMoving", Lua_NavIsMoving },
        { "is_moving", Lua_NavIsMoving },
        { "findPath", Lua_NavFindPath },
        { "find_path", Lua_NavFindPath },
        { nullptr, nullptr }
    };
    RegisterGlobalTable(L, "nav", NavLib);

    static const luaL_Reg AILib[] = {
        { "list", Lua_AIList },
        { "backend", Lua_AIBackend },
        { "load", Lua_AILoad },
        { "unload", Lua_AIUnload },
        { "infer", Lua_AIInfer },
        { "encode", Lua_AIEncode },
        { "decode", Lua_AIDecode },
        { nullptr, nullptr }
    };
    RegisterGlobalTable(L, "ai", AILib);

    static const luaL_Reg CameraLib[] = {
        { "getPosition", Lua_CameraGetPos },
        { "getRotation", Lua_CameraGetRot },
        { "getFOV", Lua_CameraGetFOV },
        { "setFOV", Lua_CameraSetFOV },
        { "shake", Lua_CameraShake },
        { nullptr, nullptr }
    };
    RegisterGlobalTable(L, "camera", CameraLib);

    static const luaL_Reg StorageLib[] = {
        { "setString", Lua_StorageSetString },
        { "getString", Lua_StorageGetString },
        { "setNumber", Lua_StorageSetNumber },
        { "getNumber", Lua_StorageGetNumber },
        { "setBool", Lua_StorageSetBool },
        { "getBool", Lua_StorageGetBool },
        { "has", Lua_StorageHas },
        { "delete", Lua_StorageDelete },
        { nullptr, nullptr }
    };
    RegisterGlobalTable(L, "storage", StorageLib);

    static const luaL_Reg PhysicsLib[] = {
        { "raycast", Lua_WorldRaycast },
        { "overlapSphere", Lua_PhysicsOverlapSphere },
        { nullptr, nullptr }
    };
    RegisterGlobalTable(L, "physics", PhysicsLib);
#endif
}

bool FV3DLuaVM::ProtectedCall(int32 NumArgs, int32 NumResults, uint32 MaxInstructions, FString& OutError)
{
#if WITH_V3D_LUA
    if (!L)
    {
        OutError = TEXT("Lua VM is not initialized.");
        return false;
    }
    const int CountBudget = static_cast<int>(FMath::Clamp<uint32>(MaxInstructions, 256u, 5000000u));
    lua_sethook(L, &LuaInstructionBudgetHook, LUA_MASKCOUNT, CountBudget);
    const int Status = lua_pcall(L, NumArgs, NumResults, 0);
    lua_sethook(L, nullptr, 0, 0);
    if (Status != LUA_OK)
    {
        OutError = ReadLuaString(L, -1, TEXT("Lua runtime error"));
        lua_pop(L, 1);
        return false;
    }
    return true;
#else
    OutError = TEXT("Lua 5.5 runtime is not compiled in.");
    return false;
#endif
}

void FV3DLuaVM::RegisterRequireSearcher()
{
#if WITH_V3D_LUA
    if (!L) return;
    lua_getglobal(L, "package");
    if (!lua_istable(L, -1))
    {
        lua_pop(L, 1);
        return;
    }
    lua_getfield(L, -1, "searchers");
    if (lua_istable(L, -1))
    {
        const lua_Integer Len = luaL_len(L, -1);
        lua_pushcfunction(L, Lua_V3DModuleSearcher);
        lua_rawseti(L, -2, Len + 1);
    }
    lua_pop(L, 2);
#endif
}

void FV3DLuaVM::BindReturnedModelTable(int32 StackIdx)
{
#if WITH_V3D_LUA
    if (!L || !lua_istable(L, StackIdx)) return;
    const int AbsIdx = lua_absindex(L, StackIdx);

    auto RefMethod = [&](const char* Name) -> int32
    {
        lua_getfield(L, AbsIdx, Name);
        if (lua_isfunction(L, -1))
        {
            return luaL_ref(L, LUA_REGISTRYINDEX);
        }
        lua_pop(L, 1);
        return LUA_NOREF;
    };

    FBoundModelEntry Entry;
    lua_getfield(L, AbsIdx, "handle");
    if (lua_isinteger(L, -1))
    {
        Entry.Handle = static_cast<uint32>(lua_tointeger(L, -1));
    }
    lua_pop(L, 1);

    lua_pushvalue(L, AbsIdx);
    Entry.TableRef = luaL_ref(L, LUA_REGISTRYINDEX);
    Entry.StartRef = RefMethod("Start");
    Entry.TickRef = RefMethod("Tick");
    Entry.DestroyRef = RefMethod("Destroy");
    Entry.InteractRef = RefMethod("Interact");
    Entry.EnterRef = RefMethod("Enter");
    Entry.ExitRef = RefMethod("Exit");
    Entry.EventRef = RefMethod("OnEvent");

    if (Entry.TickRef != LUA_NOREF)
    {
        bHasModelTick = true;
    }
    BoundModels.Add(Entry);
#endif
}

bool FV3DLuaVM::ExecuteLoadedChunk(uint32 MaxInstructions, FString& OutError)
{
#if WITH_V3D_LUA
    if (!ProtectedCall(0, 1, MaxInstructions, OutError))
    {
        Reset();
        return false;
    }

    if (lua_istable(L, -1))
    {
        BindReturnedModelTable(-1);
    }
    lua_pop(L, 1);

    bLoaded = true;
    FString AwakeErr;
    if (!InvokeSystemAwake(MaxInstructions, AwakeErr) && !AwakeErr.IsEmpty())
    {
        UE_LOG(LogV3DLua, Warning, TEXT("system.main().awake error: %s"), *AwakeErr);
    }
    return true;
#else
    return false;
#endif
}

bool FV3DLuaVM::LoadSource(
    UV3DScriptSubsystem* InSubsystem,
    AActor* InSelfActor,
    const FString& ChunkName,
    const FString& Source,
    uint32 MaxInstructions,
    FString& OutError)
{
    if (!InitializeState(InSubsystem, InSelfActor, OutError))
    {
        return false;
    }
#if WITH_V3D_LUA
    const std::string SourceUtf8 = FStringHelper::ToUtf8(Source);
    const std::string ChunkUtf8 = FStringHelper::ToUtf8(ChunkName.IsEmpty() ? TEXT("=script.lua") : (TEXT("@") + ChunkName));
    if (luaL_loadbufferx(L, SourceUtf8.data(), SourceUtf8.size(), ChunkUtf8.c_str(), "t") != LUA_OK)
    {
        OutError = ReadLuaString(L, -1, TEXT("Lua compile error"));
        Reset();
        return false;
    }
    return ExecuteLoadedChunk(MaxInstructions, OutError);
#else
    return false;
#endif
}

bool FV3DLuaVM::LoadBinary(
    UV3DScriptSubsystem* InSubsystem,
    AActor* InSelfActor,
    const FString& ChunkName,
    const TArray<uint8>& BinaryBytes,
    uint32 MaxInstructions,
    FString& OutError)
{
    v3dlua_script_view View{};
    char FrameError[256]{};
    if (!v3dlua_view_script_asset(BinaryBytes.GetData(), BinaryBytes.Num(), &View, FrameError, sizeof(FrameError)))
    {
        OutError = FStringHelper::FromUtf8(FrameError);
        return false;
    }
    if (!InitializeState(InSubsystem, InSelfActor, OutError))
    {
        return false;
    }
#if WITH_V3D_LUA
    const std::string ChunkUtf8 = FStringHelper::ToUtf8(ChunkName.IsEmpty() ? TEXT("=script.luac") : (TEXT("@") + ChunkName));
    // "b" enforces compiled Lua 5.5 bytecode chunks only (LUAC).
    if (luaL_loadbufferx(
        L,
        reinterpret_cast<const char*>(View.bytecode),
        View.bytecode_size,
        ChunkUtf8.c_str(),
        "b") != LUA_OK)
    {
        OutError = ReadLuaString(L, -1, TEXT("Lua binary load error"));
        Reset();
        return false;
    }
    return ExecuteLoadedChunk(MaxInstructions, OutError);
#else
    return false;
#endif
}

bool FV3DLuaVM::InvokeStart(uint32 MaxInstructions, FString& OutError)
{
#if WITH_V3D_LUA
    if (!IsLoaded() || bModelStartInvoked) return true;
    bModelStartInvoked = true;
    bool bOk = true;
    TArray<TPair<int32, int32>, TInlineAllocator<8>> StartRefs;
    StartRefs.Reserve(BoundModels.Num());
    for (const auto& M : BoundModels)
    {
        if (M.StartRef != LUA_NOREF && M.TableRef != LUA_NOREF)
        {
            StartRefs.Emplace(M.StartRef, M.TableRef);
        }
    }
    for (const auto& Pair : StartRefs)
    {
        if (!IsLoaded()) break;
        lua_rawgeti(L, LUA_REGISTRYINDEX, Pair.Key);
        lua_rawgeti(L, LUA_REGISTRYINDEX, Pair.Value);
        FString Err;
        if (!ProtectedCall(1, 0, MaxInstructions, Err))
        {
            OutError = MoveTemp(Err);
            bOk = false;
        }
    }
    return bOk;
#else
    return true;
#endif
}

bool FV3DLuaVM::InvokeDestroy(uint32 MaxInstructions, FString& OutError)
{
#if WITH_V3D_LUA
    if (!IsLoaded()) return true;
    bool bOk = true;
    for (const auto& M : BoundModels)
    {
        if (M.DestroyRef != LUA_NOREF && M.TableRef != LUA_NOREF)
        {
            lua_rawgeti(L, LUA_REGISTRYINDEX, M.DestroyRef);
            lua_rawgeti(L, LUA_REGISTRYINDEX, M.TableRef);
            FString Err;
            if (!ProtectedCall(1, 0, MaxInstructions, Err))
            {
                OutError = Err;
                bOk = false;
            }
        }
    }
    return bOk;
#else
    return true;
#endif
}

bool FV3DLuaVM::InvokeTick(float DeltaTime, uint32 MaxInstructions, FString& OutError)
{
#if WITH_V3D_LUA
    if (!IsLoaded()) return true;
    bool bOk = true;

    if (bDispatchingTimers || !FMath::IsFinite(DeltaTime) || DeltaTime < 0.f) return true;
    if (!Timers.IsEmpty())
    {
        // Appends are deferred to the next tick. Cancellation invalidates the slot
        // immediately, before Lua can reuse its registry reference for a new timer.
        TGuardValue<bool> Guard(bDispatchingTimers, true);
        bool bCompact = false;
        for (int32 i = Timers.Num() - 1; i >= 0 && L && Timers.IsValidIndex(i); --i)
        {
            if (Timers[i].Id == 0) continue;
            Timers[i].Remaining -= static_cast<double>(DeltaTime);
            if (Timers[i].Remaining > 0.0) continue;

            // Keep the callable on the Lua stack. No array reference survives a callback.
            lua_rawgeti(L, LUA_REGISTRYINDEX, Timers[i].FuncRef);
            if (Timers[i].bRepeat && Timers[i].Interval > 0.0)
            {
                const double Interval = Timers[i].Interval;
                Timers[i].Remaining = Interval - FMath::Fmod(-Timers[i].Remaining, Interval);
            }
            else
            {
                luaL_unref(L, LUA_REGISTRYINDEX, Timers[i].FuncRef);
                Timers[i].FuncRef = LUA_NOREF;
                Timers[i].Id = 0;
                bCompact = true;
            }
            if (!lua_isfunction(L, -1))
            {
                lua_pop(L, 1);
                continue;
            }
            FString Err;
            if (!ProtectedCall(0, 0, MaxInstructions, Err))
            {
                OutError = MoveTemp(Err);
                bOk = false;
            }
        }
        if (bCompact || bTimersCancelled)
        {
            Timers.RemoveAllSwap([](const FLuaTimerEntry& Timer) { return Timer.Id == 0; }, EAllowShrinking::No);
            bTimersCancelled = false;
        }
        if (!IsLoaded()) return bOk;
    }

    // 2. Bound model table lifecycle: Model:Tick(dt)
    if (!BoundModels.IsEmpty())
    {
        TArray<TPair<int32, int32>, TInlineAllocator<8>> ModelTableTicks;
        ModelTableTicks.Reserve(BoundModels.Num());
        for (const auto& M : BoundModels)
        {
            if (M.TickRef != LUA_NOREF && M.TableRef != LUA_NOREF)
            {
                ModelTableTicks.Emplace(M.TickRef, M.TableRef);
            }
        }
        for (const auto& Pair : ModelTableTicks)
        {
            if (!IsLoaded()) break;
            lua_rawgeti(L, LUA_REGISTRYINDEX, Pair.Key);
            lua_rawgeti(L, LUA_REGISTRYINDEX, Pair.Value);
            lua_pushnumber(L, static_cast<double>(DeltaTime));
            FString Err;
            if (!ProtectedCall(2, 0, MaxInstructions, Err))
            {
                OutError = MoveTemp(Err);
                bOk = false;
            }
        }
        if (!IsLoaded()) return bOk;
    }

    // 3. system.main().tick(dt) lifecycle callbacks
    if (SystemTickRefs.Num() > 0)
    {
        TArray<int32, TInlineAllocator<8>> SysTicks(SystemTickRefs);
        for (int32 Ref : SysTicks)
        {
            if (!L) break;
            lua_rawgeti(L, LUA_REGISTRYINDEX, Ref);
            if (lua_isfunction(L, -1))
            {
                lua_pushnumber(L, static_cast<double>(DeltaTime));
                FString Err;
                if (!ProtectedCall(1, 0, MaxInstructions, Err))
                {
                    OutError = Err;
                    bOk = false;
                }
            }
            else
            {
                lua_pop(L, 1);
            }
        }
    }

    // 4. Per-model tick callbacks
    if (ModelTickRefs.Num() > 0)
    {
        TArray<TPair<uint32, int32>, TInlineAllocator<16>> Snapshot;
        Snapshot.Reserve(ModelTickRefs.Num());
        for (const auto& Pair : ModelTickRefs)
        {
            for (int32 Ref : Pair.Value) Snapshot.Emplace(Pair.Key, Ref);
        }
        for (const auto& Item : Snapshot)
        {
            if (!IsLoaded()) break;
            lua_rawgeti(L, LUA_REGISTRYINDEX, Item.Value);
            if (lua_isfunction(L, -1))
            {
                lua_pushnumber(L, static_cast<double>(DeltaTime));
                FString Err;
                if (!ProtectedCall(1, 0, MaxInstructions, Err))
                {
                    OutError = Err;
                    bOk = false;
                }
            }
            else
            {
                lua_pop(L, 1);
            }
        }
    }

    return bOk;
#else
    return true;
#endif
}

bool FV3DLuaVM::InvokeEvent(const FString& EventName, uint32 MaxInstructions, FString& OutError)
{
#if WITH_V3D_LUA
    if (!IsLoaded() || EventName.IsEmpty()) return true;
    bool bOk = true;
    if (const TArray<int32>* Found = CustomEventRefs.Find(EventName.ToLower()))
    {
        TArray<int32> Copy = *Found;
        for (int32 Ref : Copy)
        {
            lua_rawgeti(L, LUA_REGISTRYINDEX, Ref);
            if (lua_isfunction(L, -1))
            {
                FString Err;
                if (!ProtectedCall(0, 0, MaxInstructions, Err))
                {
                    OutError = Err;
                    bOk = false;
                }
            }
            else
            {
                lua_pop(L, 1);
            }
        }
    }
    return bOk;
#else
    return true;
#endif
}

bool FV3DLuaVM::InvokeInteract(uint32 ModelHandle, uint32 MaxInstructions, FString& OutError)
{
#if WITH_V3D_LUA
    if (!IsLoaded()) return false;
    bool bHandled = false;
    if (ModelHandle != v3d::lua_api::invalid_model_handle)
    {
        if (const TArray<int32>* Found = ModelInteractRefs.Find(ModelHandle))
        {
            TArray<int32> Copy = *Found;
            for (int32 Ref : Copy)
            {
                lua_rawgeti(L, LUA_REGISTRYINDEX, Ref);
                if (lua_isfunction(L, -1))
                {
                    bHandled = true;
                    FString Err;
                    if (!ProtectedCall(0, 0, MaxInstructions, Err)) OutError = Err;
                }
                else
                {
                    lua_pop(L, 1);
                }
            }
        }
    }
    if (!bHandled && GetSelfActor() != nullptr)
    {
        lua_getglobal(L, v3d::lua_api::globals::on_interact);
        if (lua_isfunction(L, -1) && !lua_iscfunction(L, -1))
        {
            bHandled = true;
            FString Err;
            if (!ProtectedCall(0, 0, MaxInstructions, Err)) OutError = Err;
        }
        else
        {
            lua_pop(L, 1);
        }
    }
    return bHandled;
#else
    return false;
#endif
}

bool FV3DLuaVM::InvokeOverlap(uint32 ModelHandle, bool bEnter, uint32 MaxInstructions, FString& OutError)
{
#if WITH_V3D_LUA
    if (!IsLoaded()) return false;
    bool bHandled = false;
    const auto& Map = bEnter ? ModelEnterRefs : ModelExitRefs;
    if (ModelHandle != v3d::lua_api::invalid_model_handle)
    {
        if (const TArray<int32>* Found = Map.Find(ModelHandle))
        {
            TArray<int32> Copy = *Found;
            for (int32 Ref : Copy)
            {
                lua_rawgeti(L, LUA_REGISTRYINDEX, Ref);
                if (lua_isfunction(L, -1))
                {
                    bHandled = true;
                    FString Err;
                    if (!ProtectedCall(0, 0, MaxInstructions, Err)) OutError = Err;
                }
                else
                {
                    lua_pop(L, 1);
                }
            }
        }
    }
    if (!bHandled && GetSelfActor() != nullptr)
    {
        lua_getglobal(L, bEnter ? v3d::lua_api::globals::on_enter : v3d::lua_api::globals::on_exit);
        if (lua_isfunction(L, -1) && !lua_iscfunction(L, -1))
        {
            bHandled = true;
            FString Err;
            if (!ProtectedCall(0, 0, MaxInstructions, Err)) OutError = Err;
        }
        else
        {
            lua_pop(L, 1);
        }
    }
    return bHandled;
#else
    return false;
#endif
}

bool FV3DLuaVM::InvokeExposedFunction(
    const FString& FunctionName,
    const TArray<FString>& Args,
    uint32 MaxInstructions,
    FString& OutResult,
    FString& OutError)
{
    OutResult.Reset();
    OutError.Reset();
#if WITH_V3D_LUA
    if (!IsLoaded() || FunctionName.IsEmpty())
    {
        OutError = TEXT("Lua script is not loaded.");
        return false;
    }

    const int32* FoundRef = ExposedFunctions.Find(FunctionName.ToLower());
    if (!FoundRef)
    {
        OutError = FString::Printf(TEXT("Exposed Lua function '%s' not found."), *FunctionName);
        return false;
    }

    lua_rawgeti(L, LUA_REGISTRYINDEX, *FoundRef);
    if (!lua_isfunction(L, -1))
    {
        lua_pop(L, 1);
        OutError = FString::Printf(TEXT("Exposed entry '%s' is not callable."), *FunctionName);
        return false;
    }

    for (const FString& Arg : Args)
    {
        if (Arg.Equals(TEXT("true"), ESearchCase::IgnoreCase))
        {
            lua_pushboolean(L, 1);
        }
        else if (Arg.Equals(TEXT("false"), ESearchCase::IgnoreCase))
        {
            lua_pushboolean(L, 0);
        }
        else if (Arg.IsNumeric())
        {
            lua_pushnumber(L, FCString::Atod(*Arg));
        }
        else
        {
            const std::string Utf8 = FStringHelper::ToUtf8(Arg);
            lua_pushlstring(L, Utf8.data(), Utf8.size());
        }
    }

    if (!ProtectedCall(Args.Num(), 1, MaxInstructions, OutError))
    {
        return false;
    }

    if (!lua_isnil(L, -1))
    {
        size_t Len = 0;
        const char* Res = luaL_tolstring(L, -1, &Len);
        if (Res) OutResult = FStringHelper::FromUtf8(std::string_view(Res, Len));
        lua_pop(L, 1); // pop tolstring copy
    }
    lua_pop(L, 1); // pop return value
    return true;
#else
    OutError = TEXT("Lua 5.5 runtime is not compiled in.");
    return false;
#endif
}

void FV3DLuaVM::CollectExposedFunctionNames(TArray<FString>& OutNames) const
{
    for (const auto& Pair : ExposedFunctions)
    {
        OutNames.AddUnique(Pair.Key);
    }
}

bool FV3DLuaVM::HasExposedFunction(const FString& FunctionName) const
{
    return ExposedFunctions.Contains(FunctionName.ToLower());
}

bool FV3DLuaVM::GetNumberGlobal(const FString& Name, double& OutValue) const
{
#if WITH_V3D_LUA
    if (!IsLoaded()) return false;
    lua_getglobal(L, FStringHelper::ToUtf8(Name).c_str());
    int IsNum = 0;
    const double Val = lua_tonumberx(L, -1, &IsNum);
    lua_pop(L, 1);
    if (!IsNum) return false;
    OutValue = Val;
    return true;
#else
    return false;
#endif
}

bool FV3DLuaVM::SetNumberGlobal(const FString& Name, double Value)
{
#if WITH_V3D_LUA
    if (!IsLoaded()) return false;
    lua_pushnumber(L, Value);
    lua_setglobal(L, FStringHelper::ToUtf8(Name).c_str());
    return true;
#else
    return false;
#endif
}

bool FV3DLuaVM::GetVectorGlobal(const FString& Name, FVector& OutValue) const
{
#if WITH_V3D_LUA
    if (!IsLoaded()) return false;
    lua_getglobal(L, FStringHelper::ToUtf8(Name).c_str());
    if (!lua_istable(L, -1))
    {
        lua_pop(L, 1);
        return false;
    }
    OutValue = ToFVector(ReadLuaDVec3(L, -1));
    lua_pop(L, 1);
    return true;
#else
    return false;
#endif
}

bool FV3DLuaVM::SetVectorGlobal(const FString& Name, const FVector& Value)
{
#if WITH_V3D_LUA
    if (!IsLoaded()) return false;
    PushVec3Table(L, FromFVector(Value));
    lua_setglobal(L, FStringHelper::ToUtf8(Name).c_str());
    return true;
#else
    return false;
#endif
}

bool FV3DLuaVM::GetBoolGlobal(const FString& Name, bool& OutValue) const
{
#if WITH_V3D_LUA
    if (!IsLoaded()) return false;
    lua_getglobal(L, FStringHelper::ToUtf8(Name).c_str());
    if (!lua_isboolean(L, -1))
    {
        lua_pop(L, 1);
        return false;
    }
    OutValue = lua_toboolean(L, -1) != 0;
    lua_pop(L, 1);
    return true;
#else
    return false;
#endif
}

bool FV3DLuaVM::SetBoolGlobal(const FString& Name, bool Value)
{
#if WITH_V3D_LUA
    if (!IsLoaded()) return false;
    lua_pushboolean(L, Value ? 1 : 0);
    lua_setglobal(L, FStringHelper::ToUtf8(Name).c_str());
    return true;
#else
    return false;
#endif
}

int32 FV3DLuaVM::RegisterTimer(double DelaySeconds, bool bRepeat, int32 LuaFuncRef)
{
    if (!FMath::IsFinite(DelaySeconds) || NextTimerId <= 0)
    {
#if WITH_V3D_LUA
        if (L && LuaFuncRef >= 0) luaL_unref(L, LUA_REGISTRYINDEX, LuaFuncRef);
#endif
        return 0;
    }
    FLuaTimerEntry Entry;
    Entry.Id = NextTimerId;
    NextTimerId = Entry.Id == MAX_int32 ? 0 : Entry.Id + 1;
    Entry.Interval = FMath::Max(0.001, DelaySeconds);
    Entry.Remaining = Entry.Interval;
    Entry.bRepeat = bRepeat;
    Entry.FuncRef = LuaFuncRef;
    Timers.Add(Entry);
    return Entry.Id;
}

bool FV3DLuaVM::CancelTimer(int32 TimerId)
{
    if (TimerId <= 0) return false;
    for (int32 i = 0; i < Timers.Num(); ++i)
    {
        if (Timers[i].Id == TimerId)
        {
#if WITH_V3D_LUA
            if (L && Timers[i].FuncRef != LUA_NOREF && Timers[i].FuncRef != LUA_REFNIL)
            {
                luaL_unref(L, LUA_REGISTRYINDEX, Timers[i].FuncRef);
            }
#endif
            if (bDispatchingTimers)
            {
                Timers[i].Id = 0;
                Timers[i].FuncRef = INDEX_NONE;
                bTimersCancelled = true;
            }
            else
            {
                Timers.RemoveAtSwap(i, 1, EAllowShrinking::No);
            }
            return true;
        }
    }
    return false;
}

void FV3DLuaVM::RegisterModelCallback(v3d::lua_api::model_handle ModelHandle, v3d::lua_api::model_callback_kind Kind, int32 LuaFuncRef)
{
    using v3d::lua_api::model_callback_kind;
    switch (Kind)
    {
    case model_callback_kind::tick:     ModelTickRefs.FindOrAdd(ModelHandle).Add(LuaFuncRef); break;
    case model_callback_kind::interact: ModelInteractRefs.FindOrAdd(ModelHandle).Add(LuaFuncRef); break;
    case model_callback_kind::enter:    ModelEnterRefs.FindOrAdd(ModelHandle).Add(LuaFuncRef); break;
    case model_callback_kind::exit:     ModelExitRefs.FindOrAdd(ModelHandle).Add(LuaFuncRef); break;
    default: break;
    }
}

void FV3DLuaVM::RegisterCustomEventCallback(const FString& EventName, int32 LuaFuncRef)
{
    CustomEventRefs.FindOrAdd(EventName.ToLower()).Add(LuaFuncRef);
}

void FV3DLuaVM::RegisterExposedFunction(const FString& FunctionName, int32 LuaFuncRef)
{
    const FString Key = FunctionName.ToLower();
#if WITH_V3D_LUA
    if (int32* Existing = ExposedFunctions.Find(Key))
    {
        if (L && *Existing != LUA_NOREF && *Existing != LUA_REFNIL)
        {
            luaL_unref(L, LUA_REGISTRYINDEX, *Existing);
        }
    }
#endif
    ExposedFunctions.Add(Key, LuaFuncRef);
}



void FV3DLuaVM::RegisterSystemCallback(v3d::lua_api::system_callback_kind Kind, int32 LuaFuncRef)
{
    using v3d::lua_api::system_callback_kind;
    switch (Kind)
    {
    case system_callback_kind::awake:   SystemAwakeRefs.Add(LuaFuncRef); break;
    case system_callback_kind::start:   SystemStartRefs.Add(LuaFuncRef); break;
    case system_callback_kind::tick:    SystemTickRefs.Add(LuaFuncRef); break;
    case system_callback_kind::destroy: SystemDestroyRefs.Add(LuaFuncRef); break;
    case system_callback_kind::exit:    SystemExitRefs.Add(LuaFuncRef); break;
    default: break;
    }
}

bool FV3DLuaVM::InvokeSystemAwake(uint32 MaxInstructions, FString& OutError)
{
#if WITH_V3D_LUA
    if (!IsLoaded() || bSystemAwakeInvoked) return true;
    bSystemAwakeInvoked = true;
    if (SystemAwakeRefs.IsEmpty()) return true;
    bool bOk = true;
    TArray<int32, TInlineAllocator<8>> Copy(SystemAwakeRefs);
    for (int32 Ref : Copy)
    {
        if (!L) break;
        lua_rawgeti(L, LUA_REGISTRYINDEX, Ref);
        if (lua_isfunction(L, -1))
        {
            FString Err;
            if (!ProtectedCall(0, 0, MaxInstructions, Err)) { OutError = Err; bOk = false; }
        }
        else { lua_pop(L, 1); }
    }
    return bOk;
#else
    return true;
#endif
}

bool FV3DLuaVM::InvokeSystemStart(uint32 MaxInstructions, FString& OutError)
{
#if WITH_V3D_LUA
    if (!IsLoaded() || bSystemStartInvoked) return true;
    bSystemStartInvoked = true;
    if (SystemStartRefs.IsEmpty()) return true;
    bool bOk = true;
    TArray<int32, TInlineAllocator<8>> Copy(SystemStartRefs);
    for (int32 Ref : Copy)
    {
        if (!L) break;
        lua_rawgeti(L, LUA_REGISTRYINDEX, Ref);
        if (lua_isfunction(L, -1))
        {
            FString Err;
            if (!ProtectedCall(0, 0, MaxInstructions, Err)) { OutError = Err; bOk = false; }
        }
        else { lua_pop(L, 1); }
    }
    return bOk;
#else
    return true;
#endif
}

bool FV3DLuaVM::InvokeSystemDestroy(uint32 MaxInstructions, FString& OutError)
{
#if WITH_V3D_LUA
    if (!IsLoaded() || SystemDestroyRefs.IsEmpty()) return true;
    bool bOk = true;
    TArray<int32, TInlineAllocator<8>> Copy(SystemDestroyRefs);
    for (int32 Ref : Copy)
    {
        if (!L) break;
        lua_rawgeti(L, LUA_REGISTRYINDEX, Ref);
        if (lua_isfunction(L, -1))
        {
            FString Err;
            if (!ProtectedCall(0, 0, MaxInstructions, Err)) { OutError = Err; bOk = false; }
        }
        else { lua_pop(L, 1); }
    }
    return bOk;
#else
    return true;
#endif
}

bool FV3DLuaVM::InvokeSystemExit(uint32 MaxInstructions, FString& OutError)
{
#if WITH_V3D_LUA
    if (!IsLoaded() || SystemExitRefs.IsEmpty()) return true;
    bool bOk = true;
    TArray<int32, TInlineAllocator<8>> Copy(SystemExitRefs);
    for (int32 Ref : Copy)
    {
        if (!L) break;
        lua_rawgeti(L, LUA_REGISTRYINDEX, Ref);
        if (lua_isfunction(L, -1))
        {
            FString Err;
            if (!ProtectedCall(0, 0, MaxInstructions, Err)) { OutError = Err; bOk = false; }
        }
        else { lua_pop(L, 1); }
    }
    return bOk;
#else
    return true;
#endif
}
