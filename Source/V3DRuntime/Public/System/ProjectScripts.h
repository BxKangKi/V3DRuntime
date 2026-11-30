// Copyright © 2026 BxKangKi. Licensed under the MIT License.
#pragma once
#include "CoreMinimal.h"
#include "System/V3DProjectSpec.h"
#include "System/WorldSurfaceConfig.h"
#include "System/SimulationCommandConfig.h"

/** Two independent immutable JSON config members (`configs/physmats.json`, `configs/sounds.json`) plus compiled Lua 5.5 scripts (`scripts/<name>.luac`). */
struct V3DRUNTIME_API FV3DProjectScripts
{
    static constexpr int32 ConfigCount = V3DProjectSpec::ConfigMemberCount;
    static constexpr int64 MaxScriptBytes = v3d::limits::max_script_bytes;
    FString MaterialsJson = V3DProjectSpec::DefaultPhysMatsJson;
    FString SoundsJson = V3DProjectSpec::DefaultSoundsJson;
    FString CommandsJson = V3DProjectSpec::DefaultCommandsJson;

    /** Compiled world-level Lua 5.5 scripts keyed by archive member path (`scripts/<name>.luac`). */
    TMap<FString, TArray<uint8>> CompiledLuaScripts;

    static const TCHAR* MemberName(int32 Index);
    FString& Text(int32 Index);
    const FString& Text(int32 Index) const;
    /** Read `configs/<name>.json` and compile project `.lua` files strictly under `scripts/`. Missing files use empty defaults. */
    static bool Load(const FString& ProjectRoot,
        FV3DProjectScripts& Out, FString& Error);
    static bool CreateDefaults(const FString& ProjectRoot, FString& Error);
    bool Parse(FV3DWorldSurfaceConfig& Surfaces, FV3DSimulationCommandConfig& Commands, FString& Error, const TSet<FName>* BuiltinPhysicalMaterials = nullptr) const;
};
