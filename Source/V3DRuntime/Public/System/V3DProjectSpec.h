// Copyright © 2026 BxKangKi. Licensed under the MIT License.
//
// Unreal Engine / V3DRuntime project layout, member paths & archive directory validation.
// Layers V3DRuntime's v3dx.h / v3dlua.h on top of the pure .v3d core specification (v3d.h).

#pragma once

#include "CoreMinimal.h"
#include "Format/v3dx.h"
#include "Format/v3dlua.h"

namespace V3DProjectSpec
{
    inline constexpr uint32 SpecVersion = 1u;
    inline constexpr int32 SchemaVersion = static_cast<int32>(SpecVersion);
    static_assert(SpecVersion == 1u && SpecVersion == V3D_ARCHIVE_REVISION
        && SpecVersion == V3DLUA_SPEC_VERSION && SpecVersion == V3DX_FORMAT_VERSION_MAJOR);
    inline constexpr int32 ConfigMemberCount = static_cast<int32>(V3DX_ARCHIVE_AUX_CONFIG_COUNT);

    // Canonical singular runtime directory, archive & project member layout.
    inline constexpr TCHAR ProjectsDir[] = TEXT("Project");
    inline constexpr TCHAR WorldsDir[] = TEXT("V3D");
    inline constexpr TCHAR ModulesDir[] = TEXT("Module");
    inline constexpr TCHAR CacheDir[] = TEXT("Cache");
    inline constexpr TCHAR LogDir[] = TEXT("Log");
    inline constexpr TCHAR ResourcesDir[] = TEXT("resources");
    inline constexpr TCHAR ConfigsDir[] = TEXT("configs");
    inline constexpr TCHAR ScriptsDir[] = TEXT("scripts");

    inline constexpr TCHAR ProjectConfigMember[] = TEXT("project.json");
    inline constexpr TCHAR PhysMatsConfigMember[] = TEXT("configs/physmats.json");
    inline constexpr TCHAR SoundsConfigMember[] = TEXT("configs/sounds.json");
    inline constexpr TCHAR EnvironmentsConfigMember[] = TEXT("configs/environments.json");

    inline constexpr TCHAR PureArchiveExt[] = TEXT(".v3d");
    inline constexpr TCHAR ExtendedArchiveExt[] = TEXT(".v3dx");
    inline constexpr TCHAR LuaSourceExt[] = TEXT(".lua");
    inline constexpr TCHAR LuaBytecodeExt[] = TEXT(".luac");

    // Default empty JSON payloads for project configuration members.
    inline constexpr TCHAR DefaultPhysMatsJson[] = TEXT("{\"Version\":1,\"PhysicalMaterials\":{}}");
    inline constexpr TCHAR DefaultSoundsJson[] = TEXT("{\"Version\":1,\"SoundLists\":{},\"Events\":{},\"FootstepMappings\":{}}");

    /** Returns the canonical auxiliary config member path for Index in [0, ConfigMemberCount). */
    V3DRUNTIME_API const TCHAR* ConfigMemberName(int32 Index);

    /** Returns true if Path matches project.json or one of the canonical configs/<name>.json members. */
    V3DRUNTIME_API bool IsProjectConfigMember(const FString& Path);

    /** Returns true if Path ends with .v3d or .v3dx. */
    V3DRUNTIME_API bool IsSupportedArchivePath(const FString& Path);

    /** Probes the 80-byte archive header to determine V3dType (0=World, 1=Module). */
    V3DRUNTIME_API bool ProbeArchiveType(const FString& Path, V3dType& OutType, FString& OutError);

    /** Strips .v3d or .v3dx extension if present. */
    V3DRUNTIME_API FString StripArchiveExtension(const FString& PathOrName);

    /** Validates a V3D project directory name across Windows/macOS/Linux filesystem constraints. */
    V3DRUNTIME_API bool IsValidProjectName(const FString& Name);

    /** Maps a project-relative Lua path (e.g. "main.lua" or "ai/npc.lua") to "scripts/<rel>.luac". */
    V3DRUNTIME_API FString MakeLuaScriptMemberName(const FString& RelativePath);

    /** Validates both v3dx wire-format directory invariants and V3DRuntime project member path rules. */
    V3DRUNTIME_API bool ValidateProjectDirectory(
        const v3dx::archive_directory& Directory,
        const v3d::archive_header& Header,
        FString& OutError);
}
