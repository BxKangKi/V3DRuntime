// Copyright © 2026 BxKangKi. Licensed under the MIT License.
#pragma once

#include "CoreMinimal.h"

/**
 * Canonical singular user-data paths beneath V3DSimulator/:
 *   Project, V3D, V3D/Module, Data, Cache, Log, settings.json
 */
namespace V3DSimulatorPaths
{
    V3DRUNTIME_API FString UserRoot();
    /** Authoring project directory: V3DSimulator/Project. */
    V3DRUNTIME_API FString ProjectsRoot();
    /** Runtime module archive directory: V3DSimulator/V3D/Module. */
    V3DRUNTIME_API FString ModulesRoot();
    /** Runtime world archive directory: V3DSimulator/V3D. */
    V3DRUNTIME_API FString WorldsRoot();
    /** Persistent world & Lua storage directory: V3DSimulator/Data. */
    V3DRUNTIME_API FString DataRoot();
    /** Ephemeral per-play client optimization cache directory: V3DSimulator/Cache. */
    V3DRUNTIME_API FString CacheRoot();
    /** Diagnostic log directory: V3DSimulator/Log. */
    V3DRUNTIME_API FString LogsRoot();
    V3DRUNTIME_API FString SettingsPath();

    /**
     * Clears and recreates V3DSimulator/Cache so temporary disk-backed runtime optimization
     * files are refreshed cleanly on every play session. Never stores gameplay/server state.
     */
    V3DRUNTIME_API bool ResetRuntimeCache();
}
