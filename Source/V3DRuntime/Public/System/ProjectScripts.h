// Copyright © 2026 BxKangKi. Licensed under the MIT License.
#pragma once
#include "CoreMinimal.h"
#include "Format/v3d.h"
#include "System/WorldSurfaceConfig.h"
#include "System/SimulationCommandConfig.h"

/** Three independent immutable JSON archive members plus optional compiled world V3S scripts (under `scripts/` with `.v3sc` extension). */
struct V3DRUNTIME_API FV3DProjectScripts
{
    static constexpr int64 MaxScriptBytes = v3d::limits::max_script_text_bytes;
    FString MaterialsJson = TEXT("{}");
    FString SoundsJson = TEXT("{\"PhysicalMaterials\":{},\"MaterialPhysicalMappings\":[],\"SoundLists\":{},\"Events\":{},\"FootstepMappings\":{}}");
    FString CommandsJson = TEXT("{\"Version\":1,\"Commands\":[],\"Triggers\":[]}");

    /** Compiled world-level V3S scripts keyed by archive member path (`scripts/<name>.v3sc`). */
    TMap<FString, TArray<uint8>> CompiledV3SScripts;

    static const TCHAR* MemberName(int32 Index);
    FString& Text(int32 Index);
    const FString& Text(int32 Index) const;
    /** Read JSON and compile project `.v3s` files under `scripts/` files. Missing files use empty defaults. */
    static bool Load(const FString& ProjectRoot,
        FV3DProjectScripts& Out, FString& Error);
    static bool CreateDefaults(const FString& ProjectRoot, FString& Error);
    bool Parse(FV3DWorldSurfaceConfig& Surfaces, FV3DSimulationCommandConfig& Commands, FString& Error) const;
};
