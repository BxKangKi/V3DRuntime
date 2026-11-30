// Copyright © 2026 BxKangKi. Licensed under the MIT License.
#pragma once

#include "CoreMinimal.h"
#include "Dom/JsonObject.h"
#include "Simulator/AssetDefinitionTypes.h"
#include "Simulator/ModelDefinitionTypes.h"
#include "System/V3DProjectSpec.h"

/** Shared canonical metadata keys used by project.json and authored asset JSON. */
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
    inline constexpr TCHAR RequiredModules[] = TEXT("RequiredModules");
    inline constexpr TCHAR AllowedModules[] = TEXT("AllowedModules");
    inline constexpr TCHAR AllowPlayerSwitching[] = TEXT("bAllowPlayerSwitching");
    inline constexpr TCHAR DefaultPlayerCharacter[] = TEXT("DefaultPlayerCharacter");
    inline constexpr TCHAR WorldIcon[] = TEXT("WorldIcon");
    inline constexpr TCHAR WorldIconData[] = TEXT("WorldIconData");
    inline constexpr TCHAR AutoDetectLinkedInstances[] = TEXT("bAutoDetectLinkedInstances");
    inline constexpr TCHAR BuildLumenCards[] = TEXT("bBuildLumenCards");
    inline constexpr TCHAR BuildNavMesh[] = TEXT("bBuildNavMesh");
    inline constexpr TCHAR WorldName[] = TEXT("WorldName");
    inline constexpr TCHAR Notes[] = TEXT("Notes");
    inline constexpr TCHAR WorldPermissionMode[] = TEXT("WorldPermissionMode");
    inline constexpr TCHAR WorldAuthMethod[] = TEXT("WorldAuthMethod");
    inline constexpr TCHAR WorldPassword[] = TEXT("WorldPassword");
    inline constexpr TCHAR WorldPasswordHash[] = TEXT("WorldPasswordHash");
    inline constexpr TCHAR WorldAuthServerUrl[] = TEXT("WorldAuthServerUrl");
    inline constexpr TCHAR WorldAuthKeyId[] = TEXT("WorldAuthKeyId");
    inline constexpr int32 SchemaVersion = V3DProjectSpec::SchemaVersion;

    /** Check the number before any conversion to int32 can round or truncate it. */
    inline bool IsSupportedVersion(const TSharedPtr<FJsonObject>& Json, const TCHAR* Key = Version)
    {
        double Value = 0.0;
        return Json.IsValid() && Json->HasTypedField<EJson::Number>(Key)
            && Json->TryGetNumberField(Key, Value) && Value == static_cast<double>(SchemaVersion);
    }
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
