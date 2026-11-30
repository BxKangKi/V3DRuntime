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
    inline constexpr TCHAR AutoDetectLinkedInstances[] = TEXT("bAutoDetectLinkedInstances");
    inline constexpr TCHAR WorldName[] = TEXT("WorldName");
    inline constexpr TCHAR Notes[] = TEXT("Notes");
    inline constexpr TCHAR LockWorldEdit[] = TEXT("bLockWorldEdit");
    inline constexpr TCHAR EncryptWorld[] = TEXT("bEncryptWorld");
    inline constexpr TCHAR WorldPassword[] = TEXT("WorldPassword");
    inline constexpr TCHAR WorldPasswordHash[] = TEXT("WorldPasswordHash");
    inline constexpr int32 SchemaVersion = V3DProjectSpec::SchemaVersion;

    /** Reads Version as a strictly positive integer. */
    inline bool TryReadVersion(const TSharedPtr<FJsonObject>& Json, int32& OutVersion)
    {
        if (!Json.IsValid() || !Json->HasTypedField<EJson::Number>(Version))
        {
            return false;
        }
        double NumericVersion = 0.0;
        if (Json->TryGetNumberField(Version, NumericVersion) && FMath::IsFinite(NumericVersion))
        {
            const int32 Rounded = FMath::RoundToInt(NumericVersion);
            if (FMath::IsNearlyEqual(NumericVersion, static_cast<double>(Rounded), 1e-4) && Rounded > 0)
            {
                OutVersion = Rounded;
                return true;
            }
        }
        return false;
    }

    inline bool IsSupportedVersion(const TSharedPtr<FJsonObject>& Json)
    {
        int32 ParsedVersion = 0;
        return TryReadVersion(Json, ParsedVersion) && ParsedVersion == SchemaVersion;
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
