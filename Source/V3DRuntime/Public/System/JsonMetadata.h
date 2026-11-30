// Copyright © 2026 BxKangKi. Licensed under the MIT License.
#pragma once

#include "CoreMinimal.h"
#include "Simulator/AssetDefinitionTypes.h"
#include "Simulator/ModelDefinitionTypes.h"

/** Shared canonical metadata keys used by config.json and authored asset JSON. */
namespace V3DSimulatorJsonMetadata
{
    inline constexpr TCHAR UUID[] = TEXT("UUID");
    inline constexpr TCHAR Name[] = TEXT("Name");
    inline constexpr TCHAR DisplayName[] = TEXT("DisplayName");
    inline constexpr TCHAR Version[] = TEXT("Version");
    inline constexpr TCHAR ProjectType[] = TEXT("ProjectType");
    inline constexpr TCHAR AssetType[] = TEXT("AssetType");
    inline constexpr TCHAR ModelType[] = TEXT("ModelType");
    inline constexpr TCHAR AllowProjectAssets[] = TEXT("bAllowProjectAssets");
    inline constexpr TCHAR AutoDetectLinkedInstances[] = TEXT("bAutoDetectLinkedInstances");
    inline constexpr TCHAR WorldName[] = TEXT("WorldName");
    inline constexpr TCHAR Notes[] = TEXT("Notes");
    inline constexpr TCHAR LockWorldEdit[] = TEXT("bLockWorldEdit");
    inline constexpr TCHAR EncryptWorld[] = TEXT("bEncryptWorld");
    inline constexpr TCHAR WorldPassword[] = TEXT("WorldPassword");
    inline constexpr TCHAR WorldPasswordHash[] = TEXT("WorldPasswordHash");
    inline constexpr TCHAR SchemaVersion[] = TEXT("1.0.0");
}

/** Creates a missing sibling JSON. Existing documents are validated without migration or mutation. */
namespace V3DSimulatorJsonMetadataNormalizer
{
    V3DRUNTIME_API bool EnsureAssetJson(
        const FString& JsonPath,
        const FString& BaseName,
        EAssetDefinitionType ExpectedAssetType,
        EModelDefinitionType DefaultModelType,
        bool& bOutChanged,
        FString& OutError);
}
