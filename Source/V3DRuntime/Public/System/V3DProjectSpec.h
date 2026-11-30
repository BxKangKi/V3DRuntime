// Copyright © 2026 BxKangKi. Licensed under the MIT License.
//
// Unreal Engine / V3DRuntime project layout, member paths & archive directory validation.
// Kept under System/ (separate from Format/v3d.h) so Format/ strictly mirrors the
// engine-agnostic v3d-format specification.

#pragma once

#include "CoreMinimal.h"
#include "Format/v3d.h"

namespace V3DProjectSpec
{
    inline constexpr uint32 SpecVersion = 1u;
    inline constexpr int32 SchemaVersion = 1;
    inline constexpr int32 ConfigMemberCount = static_cast<int32>(V3D_ARCHIVE_AUX_CONFIG_COUNT);

    // Canonical project directory, archive & config member layout.
    inline constexpr TCHAR ProjectsDir[] = TEXT("Projects");
    inline constexpr TCHAR WorldsDir[] = TEXT("V3Ds");
    inline constexpr TCHAR ResourcesDir[] = TEXT("resources");
    inline constexpr TCHAR ConfigsDir[] = TEXT("configs");
    inline constexpr TCHAR ScriptsDir[] = TEXT("scripts");

    inline constexpr TCHAR ProjectConfigMember[] = TEXT("project.json");
    inline constexpr TCHAR PhysMatsConfigMember[] = TEXT("configs/physmats.json");
    inline constexpr TCHAR SoundsConfigMember[] = TEXT("configs/sounds.json");
    inline constexpr TCHAR EnvironmentsConfigMember[] = TEXT("configs/environments.json");

    inline constexpr TCHAR WorldArchiveExt[] = TEXT(".v3d");
    inline constexpr TCHAR ModuleArchiveExt[] = TEXT(".v3dm");
    inline constexpr TCHAR LuaSourceExt[] = TEXT(".lua");
    inline constexpr TCHAR LuaBytecodeExt[] = TEXT(".luac");

    // Default empty JSON payloads for project configuration members.
    inline constexpr TCHAR DefaultPhysMatsJson[] = TEXT("{\"Version\":1,\"PhysicalMaterials\":{}}");
    inline constexpr TCHAR DefaultSoundsJson[] = TEXT("{\"Version\":1,\"SoundLists\":{},\"Events\":{},\"FootstepMappings\":{}}");
    inline constexpr TCHAR DefaultCommandsJson[] = TEXT("{\"Version\":1,\"Commands\":[],\"Triggers\":[]}");

    /** Returns the canonical auxiliary config member path for Index in [0, ConfigMemberCount). */
    V3DRUNTIME_API const TCHAR* ConfigMemberName(int32 Index);

    /** Returns true if Path matches project.json or one of the canonical configs/<name>.json members. */
    V3DRUNTIME_API bool IsProjectConfigMember(const FString& Path);

    /** Validates a V3D project directory name across Windows/macOS/Linux filesystem constraints. */
    V3DRUNTIME_API bool IsValidProjectName(const FString& Name);

    /** Maps a project-relative Lua path (e.g. "main.lua" or "ai/npc.lua") to "scripts/<rel>.luac". */
    V3DRUNTIME_API FString MakeLuaScriptMemberName(const FString& RelativePath);

    /** Validates both pure v3d wire-format directory invariants and V3DRuntime project member path rules. */
    V3DRUNTIME_API bool ValidateProjectDirectory(
        const v3d::archive_directory& Directory,
        const v3d::archive_header& Header,
        FString& OutError);
}
