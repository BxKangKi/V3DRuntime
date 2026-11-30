/**
 * @file ModelDefinitionJson.cpp
 * Role: Defines this source unit's responsibility within V3DSimulator.
 * Key responsibilities: Implements the behavior exposed by this source unit's public API.
 * UObject and Actor access stays on the game thread; worker tasks receive detached native data only.
 */

#include "Simulator/ModelDefinitionJson.h"

#include "Character/CharacterBoneSchema.h"

#include "Dom/JsonObject.h"
#include "HAL/FileManager.h"
#include "Misc/Paths.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"
#include "System/SafeFileIO.h"
#include "System/JsonMetadata.h"
#include "System/ProjectTypes.h"
#include "System/SourceModelImport.h"


bool ModelDefinitionJson::EnsureDefinitions(
    const FString& ModelRootDirectory,
    const EV3DSimulatorProjectType ProjectType,
    TArray<FString>* OutUpdatedJsonFiles,
    TArray<FString>* OutDiscoveredModelFiles)
{
    if (OutUpdatedJsonFiles != nullptr)
    {
        OutUpdatedJsonFiles->Reset();
    }
    if (OutDiscoveredModelFiles != nullptr)
    {
        OutDiscoveredModelFiles->Reset();
    }

    if (ModelRootDirectory.IsEmpty()
        || !IFileManager::Get().DirectoryExists(*ModelRootDirectory))
    {
        return false;
    }

    TArray<FString> SourceFiles;
    IFileManager::Get().FindFilesRecursive(
        SourceFiles,
        *ModelRootDirectory,
        // *.* is used instead of an extension wildcard so mixed-case format extensions are
        // returned consistently by platform file implementations. The extension is filtered below.
        TEXT("*.*"),
        true,
        false,
        false);

    // Wildcard extension matching is case-sensitive on some packaged platforms. Enumerate the
    // authoring root once, then apply the extension contract explicitly and consistently.
    SourceFiles.RemoveAllSwap(
        [](const FString& Path)
        {
            return !V3DSourceModelImport::IsModelSource(Path);
        },
        EAllowShrinking::No);

    // Normalize and de-duplicate before JSON generation. This exact ordered list is handed back to
    // ModelDatabaseSubsystem, so discovery and build cannot accidentally operate on different
    // recursive scans while an authoring tool is saving the project authoring tree.
    TSet<FString> SeenPaths;
    TArray<FString> NormalizedModelFiles;
    NormalizedModelFiles.Reserve(SourceFiles.Num());
    for (const FString& CandidatePath : SourceFiles)
    {
        FString Path = FSafeFileIO::NormalizeFilePath(CandidatePath);
        if (!Path.IsEmpty() && IFileManager::Get().FileExists(*Path)
            && !SeenPaths.Contains(Path))
        {
            SeenPaths.Add(Path);
            NormalizedModelFiles.Add(MoveTemp(Path));
        }
    }
    SourceFiles = MoveTemp(NormalizedModelFiles);
    // A sidecar has one source owner. Exporting Chair.glb and Chair.gltf together must not
    // silently assign one UUID/definition to two different source models.
    TMap<FString, FString> JsonOwners;
    for (const FString& SourcePath : SourceFiles)
    {
        const FString JsonKey = FPaths::ChangeExtension(SourcePath, TEXT("json")).ToLower();
        if (const FString* Previous = JsonOwners.Find(JsonKey))
        {
            UE_LOG(LogTemp, Error, TEXT("Model sidecar collision: %s and %s share %s"),
                **Previous, *SourcePath, *JsonKey);
            return false;
        }
        JsonOwners.Add(JsonKey, SourcePath);
    }
    constexpr int32 MaxGeneratedDefinitions = 100000; // Must not exceed the .v3d model cap.
    if (SourceFiles.Num() > MaxGeneratedDefinitions)
    {
        UE_LOG(LogTemp, Error,
            TEXT("Model definition generation rejected more than %d source model files under %s"),
            MaxGeneratedDefinitions, *ModelRootDirectory);
        return false;
    }

    SourceFiles.Sort();
    if (OutDiscoveredModelFiles != nullptr)
    {
        *OutDiscoveredModelFiles = SourceFiles;
    }
    bool bAllWritesSucceeded = true;
    const EModelDefinitionType DefaultType = V3DSimulatorProjectBuildPolicy::DefaultModelType(ProjectType);
    for (const FString& SourcePath : SourceFiles)
    {
        const FString JsonPath = FPaths::ChangeExtension(SourcePath, TEXT("json"));
        bool bChanged = false;
        FString Error;
        if (!V3DSimulatorJsonMetadataNormalizer::EnsureAssetJson(
                JsonPath, FPaths::GetBaseFilename(SourcePath), EAssetDefinitionType::Model,
                DefaultType, bChanged, Error))
        {
            UE_LOG(LogTemp, Error, TEXT("Model JSON normalization failed: %s (%s)"), *JsonPath, *Error);
            bAllWritesSucceeded = false;
            continue;
        }
        if (bChanged && OutUpdatedJsonFiles) OutUpdatedJsonFiles->Add(JsonPath);
    }

    return bAllWritesSucceeded;
}

bool ModelDefinitionJson::LoadDefinition(
    const FString& JsonPath,
    const FString& ExpectedSourcePath,
    FModelDefinition& OutDefinition,
    FString& OutError,
    FString* OutCanonicalJson)
{
    OutDefinition = FModelDefinition();
    OutError.Reset();
    if (OutCanonicalJson) OutCanonicalJson->Reset();

    FSafeJsonLimits Limits;
    Limits.MaxFileBytes = 16ll * 1024ll * 1024ll;
    Limits.MaxDepth = 32;
    Limits.MaxValues = 131072;
    Limits.MaxContainerEntries = 65536;
    Limits.MaxStringCharacters = 32768;
    Limits.bAllowBackupRecovery = false;
    const FSafeJsonLoadResult Loaded = FSafeFileIO::LoadJsonBlocking(JsonPath, Limits);
    if (!Loaded.IsSuccess() || !Loaded.JsonObject.IsValid())
    {
        OutError = Loaded.Error.IsEmpty() ? TEXT("JSON document is invalid") : Loaded.Error;
        return false;
    }

    return ValidateDefinition(Loaded.JsonObject, JsonPath, ExpectedSourcePath, OutDefinition, OutError, OutCanonicalJson);
}

bool ModelDefinitionJson::ValidateDefinition(const TSharedPtr<FJsonObject>& Root,
    const FString& JsonPath, const FString& ExpectedSourcePath, FModelDefinition& OutDefinition,
    FString& OutError, FString* OutCanonicalJson)
{
    OutDefinition = FModelDefinition(); OutError.Reset();
    if (!Root.IsValid()) { OutError = TEXT("Expected a JSON object."); return false; }

    FString UUIDText;
    FString AssetTypeText;
    FString TypeText;
    if (!Root->TryGetStringField(V3DSimulatorJsonMetadata::AssetType, AssetTypeText))
    {
        OutError = TEXT("required AssetType field is missing");
        return false;
    }
    AssetTypeText.TrimStartAndEndInline();
    EAssetDefinitionType ParsedAssetType = EAssetDefinitionType::Sound;
    if (!V3DSimulatorAssetTypes::TryParse(AssetTypeText, ParsedAssetType)
        || ParsedAssetType != EAssetDefinitionType::Model)
    {
        OutError = FString::Printf(TEXT("AssetType '%s' cannot be paired with a source model; expected Model"), *AssetTypeText);
        return false;
    }
    OutDefinition.AssetType = EAssetDefinitionType::Model;
    if (!Root->TryGetStringField(V3DSimulatorJsonMetadata::UUID, UUIDText) || !FGuid::Parse(UUIDText, OutDefinition.UUID))
    {
        OutError = TEXT("required UUID is missing or is not a valid UUID");
        return false;
    }
    if (!Root->TryGetStringField(V3DSimulatorJsonMetadata::Name, OutDefinition.Name) || OutDefinition.Name.TrimStartAndEnd().IsEmpty()
        || !Root->TryGetStringField(V3DSimulatorJsonMetadata::DisplayName, OutDefinition.DisplayName) || OutDefinition.DisplayName.TrimStartAndEnd().IsEmpty())
    {
        OutError = TEXT("required Name or DisplayName field is missing/empty");
        return false;
    }
    OutDefinition.Name.TrimStartAndEndInline();
    OutDefinition.DisplayName.TrimStartAndEndInline();
    if (FPaths::GetCleanFilename(OutDefinition.Name) != OutDefinition.Name
        || OutDefinition.Name == TEXT(".") || OutDefinition.Name == TEXT("..")
        || OutDefinition.Name.Contains(TEXT("/")) || OutDefinition.Name.Contains(TEXT("\\")))
    {
        OutError = TEXT("Name must be a single safe identifier, without path separators");
        return false;
    }

    if (!V3DSimulatorJsonMetadata::IsSupportedVersion(Root))
    {
        OutError = TEXT("required integer Version field is missing or unsupported");
        return false;
    }

    if (!Root->TryGetStringField(V3DSimulatorJsonMetadata::ModelType, TypeText))
    {
        OutError = TEXT("required ModelType field is missing");
        return false;
    }
    TypeText.TrimStartAndEndInline();
    if (!V3DSimulatorModelTypes::TryParse(TypeText, OutDefinition.ModelType)
        || OutDefinition.ModelType == EModelDefinitionType::Invalid)
    {
        OutError = FString::Printf(
            TEXT("unsupported or case-mismatched ModelType '%s'; expected Static or Dynamic"),
            *TypeText);
        return false;
    }

    if (OutDefinition.ModelType == EModelDefinitionType::Dynamic)
    {
        FString DynamicSubtype;
        FString ItemSubtype;
        FString VehicleSubtype;
        const bool bHasDynamicType = Root->TryGetStringField(TEXT("DynamicType"), DynamicSubtype);
        const bool bHasItemType = Root->TryGetStringField(TEXT("ItemType"), ItemSubtype);
        const bool bHasVehicleType = Root->TryGetStringField(TEXT("VehicleType"), VehicleSubtype);

        if (bHasDynamicType)
        {
            DynamicSubtype.TrimStartAndEndInline();
            if (!V3DSimulatorModelTypes::TryParseDynamicType(DynamicSubtype, OutDefinition.DynamicType))
            {
                OutError = FString::Printf(
                    TEXT("unsupported DynamicType '%s'; expected Humanoid, Vehicle, Prop, Creature, or Item"),
                    *DynamicSubtype);
                return false;
            }
        }

        if (OutDefinition.DynamicType == EModelDynamicType::Item)
        {
            if (bHasItemType)
            {
                ItemSubtype.TrimStartAndEndInline();
                if (!V3DSimulatorModelTypes::TryParseItemType(ItemSubtype, OutDefinition.ItemType))
                {
                    OutError = FString::Printf(
                        TEXT("unsupported ItemType '%s'; expected Weapon, Tool, or Misc"),
                        *ItemSubtype);
                    return false;
                }
            }
            else
            {
                OutDefinition.ItemType = EModelItemType::Misc;
            }
        }
        else if (bHasItemType)
        {
            OutError = TEXT("ItemType is only valid when DynamicType is Item");
            return false;
        }

        if (OutDefinition.DynamicType == EModelDynamicType::Train)
        {
            OutDefinition.VehicleType = EModelVehicleType::Train;
        }
        else if (OutDefinition.DynamicType == EModelDynamicType::Vehicle)
        {
            if (bHasVehicleType)
            {
                VehicleSubtype.TrimStartAndEndInline();
                if (!V3DSimulatorModelTypes::TryParseVehicleType(VehicleSubtype, OutDefinition.VehicleType))
                {
                    OutError = FString::Printf(
                        TEXT("unsupported VehicleType '%s'; expected Car or Train"),
                        *VehicleSubtype);
                    return false;
                }
            }
            else
            {
                OutDefinition.VehicleType = EModelVehicleType::Car;
            }
        }
        else if (bHasVehicleType)
        {
            OutError = TEXT("VehicleType is only valid when DynamicType is Vehicle");
            return false;
        }
    }
    else if (Root->HasField(TEXT("DynamicType")) || Root->HasField(TEXT("ItemType")) || Root->HasField(TEXT("VehicleType")))
    {
        OutError = TEXT("DynamicType, ItemType, and VehicleType are only valid when ModelType is Dynamic");
        return false;
    }

    const bool bSupportsItemList = OutDefinition.IsVehicle() || OutDefinition.IsItem() || OutDefinition.IsProp();
    const bool bSupportsTerrainBuild = OutDefinition.ModelType == EModelDefinitionType::Static;

    const auto ReadBuildResolution = [&Root, &OutError](const TCHAR* Key, int32& Value, const int32 Maximum)
    {
        if (!Root->HasField(Key)) return true;
        double Number = 0.0;
        if (!Root->TryGetNumberField(Key, Number) || !FMath::IsFinite(Number)
            || Number < 64.0 || Number > Maximum || Number != static_cast<double>(static_cast<int32>(Number)))
        {
            OutError = FString::Printf(TEXT("%s must be an integer from 64 to %d"), Key, Maximum);
            return false;
        }
        Value = static_cast<int32>(Number);
        return true;
    };
    if (!ReadBuildResolution(TEXT("BuildTextureResolution"), OutDefinition.BuildTextureResolution, 8192)) return false;
    if (bSupportsTerrainBuild)
    {
        if (!ReadBuildResolution(TEXT("BuildTerrainTextureResolution"), OutDefinition.BuildTerrainTextureResolution, 2048)) return false;
        if (Root->HasField(TEXT("BuildTerrainFlipNormalGreen"))
            && !Root->TryGetBoolField(TEXT("BuildTerrainFlipNormalGreen"), OutDefinition.bBuildTerrainFlipNormalGreen))
        { OutError = TEXT("BuildTerrainFlipNormalGreen must be a boolean"); return false; }
    }
    OutDefinition.bShowInItemList = bSupportsItemList;
    if (bSupportsItemList && Root->HasField(TEXT("ShowInItemList"))
        && !Root->TryGetBoolField(TEXT("ShowInItemList"), OutDefinition.bShowInItemList))
    { OutError = TEXT("ShowInItemList must be a boolean"); return false; }

    FString Shader = TEXT("Default"), Mode = TEXT("Auto");
    if ((Root->HasField(TEXT("Shader")) && !Root->TryGetStringField(TEXT("Shader"), Shader))
        || (Shader != TEXT("Default") && Shader != TEXT("Toon")))
    { OutError = TEXT("Shader must be Default or Toon"); return false; }
    OutDefinition.bToon = Shader == TEXT("Toon");
    auto ParseMaterialModeString = [](const FString& TextVal, uint8& OutMode) -> bool
    {
        if (TextVal.IsEmpty() || TextVal.Equals(TEXT("Auto"), ESearchCase::IgnoreCase)) { OutMode = 0; return true; }
        if (TextVal.Equals(TEXT("Opaque"), ESearchCase::IgnoreCase)) { OutMode = 1; return true; }
        if (TextVal.Equals(TEXT("Masked"), ESearchCase::IgnoreCase)) { OutMode = 2; return true; }
        if (TextVal.Equals(TEXT("Translucent"), ESearchCase::IgnoreCase)) { OutMode = 3; return true; }
        return false;
    };
    auto ParseTwoSidedString = [](const FString& TextVal, uint8& OutTwoSided) -> bool
    {
        if (TextVal.IsEmpty() || TextVal.Equals(TEXT("Auto"), ESearchCase::IgnoreCase)) { OutTwoSided = 0; return true; }
        if (TextVal.Equals(TEXT("On"), ESearchCase::IgnoreCase)) { OutTwoSided = 1; return true; }
        if (TextVal.Equals(TEXT("Off"), ESearchCase::IgnoreCase)) { OutTwoSided = 2; return true; }
        return false;
    };

    if (Root->HasField(TEXT("MaterialMode")) && !Root->TryGetStringField(TEXT("MaterialMode"), Mode))
    { OutError = TEXT("MaterialMode must be Auto, Opaque, Masked, or Translucent"); return false; }
    if (!ParseMaterialModeString(Mode, OutDefinition.MaterialMode))
    { OutError = TEXT("MaterialMode must be Auto, Opaque, Masked, or Translucent"); return false; }
    OutDefinition.TwoSided = 0;

    if (Root->HasField(TEXT("TwoSided")))
    {
        FString TwoSidedText;
        if (!Root->TryGetStringField(TEXT("TwoSided"), TwoSidedText)
            || !ParseTwoSidedString(TwoSidedText, OutDefinition.TwoSided))
        { OutError = TEXT("TwoSided must be Auto, On, or Off"); return false; }
    }

    if (bSupportsItemList)
    {
        Root->TryGetStringField(TEXT("IconPath"), OutDefinition.IconPath);
    }

    // Parse optional per-material overrides ("Materials": { "<MatName>": { MaterialMode, TwoSided, PhysicalMaterial } }).
    // Per-material Auto (0) inherits the model's Global MaterialMode / Global TwoSided policy.
    if (const TSharedPtr<FJsonObject>* MaterialsObj = nullptr;
        Root->TryGetObjectField(TEXT("Materials"), MaterialsObj) && MaterialsObj && MaterialsObj->IsValid())
    {
        for (const TPair<FString, TSharedPtr<FJsonValue>>& Pair : (*MaterialsObj)->Values)
        {
            const TSharedPtr<FJsonObject>* EntryObj = nullptr;
            if (!Pair.Value.IsValid() || !Pair.Value->TryGetObject(EntryObj) || !EntryObj || !EntryObj->IsValid()) continue;
            FModelDefinition::FMaterialOverride Entry;
            FString EntryMode, EntryTwoSided;
            if ((*EntryObj)->TryGetStringField(TEXT("MaterialMode"), EntryMode))
                ParseMaterialModeString(EntryMode, Entry.MaterialMode);
            if ((*EntryObj)->TryGetStringField(TEXT("TwoSided"), EntryTwoSided))
                ParseTwoSidedString(EntryTwoSided, Entry.TwoSided);
            (*EntryObj)->TryGetStringField(TEXT("PhysicalMaterial"), Entry.PhysicalMaterial);
            if (const TArray<TSharedPtr<FJsonValue>>* MatTagArr = nullptr;
                (*EntryObj)->TryGetArrayField(TEXT("Tags"), MatTagArr) && MatTagArr)
            {
                for (const TSharedPtr<FJsonValue>& Val : *MatTagArr)
                {
                    FString TagStr;
                    if (Val.IsValid() && Val->TryGetString(TagStr))
                    {
                        TagStr.TrimStartAndEndInline();
                        if (!TagStr.IsEmpty())
                        {
                            Entry.Tags.AddUnique(TagStr);
                        }
                    }
                }
            }
            OutDefinition.Materials.Add(Pair.Key, MoveTemp(Entry));
        }
    }

    // Parse Global Tags ("Tags"); material tags live on Materials[MatName].Tags and mesh tags live on MeshData[MeshName].Tags
    if (const TArray<TSharedPtr<FJsonValue>>* TagArr = nullptr;
        Root->TryGetArrayField(TEXT("Tags"), TagArr) && TagArr)
    {
        for (const TSharedPtr<FJsonValue>& Val : *TagArr)
        {
            FString TagStr;
            if (Val.IsValid() && Val->TryGetString(TagStr))
            {
                TagStr.TrimStartAndEndInline();
                if (!TagStr.IsEmpty()) OutDefinition.GlobalTags.AddUnique(TagStr);
            }
        }
    }
    if (const TSharedPtr<FJsonObject>* MeshDataObj = nullptr;
        Root->TryGetObjectField(TEXT("MeshData"), MeshDataObj) && MeshDataObj && MeshDataObj->IsValid())
    {
        for (const TPair<FString, TSharedPtr<FJsonValue>>& Pair : (*MeshDataObj)->Values)
        {
            const TSharedPtr<FJsonObject>* EntryObj = nullptr;
            if (!Pair.Value.IsValid() || !Pair.Value->TryGetObject(EntryObj) || !EntryObj || !EntryObj->IsValid()) continue;
            const TArray<TSharedPtr<FJsonValue>>* Arr = nullptr;
            if ((*EntryObj)->TryGetArrayField(TEXT("Tags"), Arr) && Arr)
            {
                TArray<FString>& Dst = OutDefinition.MeshDataTags.FindOrAdd(Pair.Key);
                for (const TSharedPtr<FJsonValue>& V : *Arr)
                {
                    FString T;
                    if (V.IsValid() && V->TryGetString(T))
                    {
                        T.TrimStartAndEndInline();
                        if (!T.IsEmpty()) Dst.AddUnique(T);
                    }
                }
            }
        }
    }
    // Parse default BlendShapes ("BlendShapes": { "<MorphName>": weight })
    if (const TSharedPtr<FJsonObject>* BlendShapesObj = nullptr;
        Root->TryGetObjectField(TEXT("BlendShapes"), BlendShapesObj) && BlendShapesObj && BlendShapesObj->IsValid())
    {
        for (const TPair<FString, TSharedPtr<FJsonValue>>& Pair : (*BlendShapesObj)->Values)
        {
            double WeightVal = 0.0;
            if (Pair.Value.IsValid() && Pair.Value->TryGetNumber(WeightVal) && FMath::IsFinite(WeightVal))
            {
                OutDefinition.BlendShapes.Add(Pair.Key, FMath::Clamp(static_cast<float>(WeightVal), 0.0f, 1.0f));
            }
        }
    }
    // Parse event-triggered BlendShapeEvents ("BlendShapeEvents": { "<EventName>": { "<MorphName>": weight } })
    if (const TSharedPtr<FJsonObject>* EventsObj = nullptr;
        Root->TryGetObjectField(TEXT("BlendShapeEvents"), EventsObj) && EventsObj && EventsObj->IsValid())
    {
        for (const TPair<FString, TSharedPtr<FJsonValue>>& EventPair : (*EventsObj)->Values)
        {
            const TSharedPtr<FJsonObject>* MorphMapObj = nullptr;
            if (!EventPair.Value.IsValid() || !EventPair.Value->TryGetObject(MorphMapObj) || !MorphMapObj || !MorphMapObj->IsValid()) continue;
            TMap<FString, float> Weights;
            for (const TPair<FString, TSharedPtr<FJsonValue>>& MorphPair : (*MorphMapObj)->Values)
            {
                double WeightVal = 0.0;
                if (MorphPair.Value.IsValid() && MorphPair.Value->TryGetNumber(WeightVal) && FMath::IsFinite(WeightVal))
                {
                    Weights.Add(MorphPair.Key, FMath::Clamp(static_cast<float>(WeightVal), 0.0f, 1.0f));
                }
            }
            if (!Weights.IsEmpty())
            {
                OutDefinition.BlendShapeEvents.Add(EventPair.Key, MoveTemp(Weights));
            }
        }
    }


    OutDefinition.bIsPlayer = false;
    if (OutDefinition.IsHumanoid())
    {
        OutDefinition.bIsPlayer = true;
        if (Root->HasField(TEXT("IsPlayer")))
        {
            if (!Root->TryGetBoolField(TEXT("IsPlayer"), OutDefinition.bIsPlayer))
            {
                OutError = TEXT("IsPlayer must be a boolean");
                return false;
            }
        }
        else
        {
            Root->SetBoolField(TEXT("IsPlayer"), true);
        }

        const TSharedPtr<FJsonObject>* BonesObject = nullptr;
        if (!Root->TryGetObjectField(TEXT("Bones"), BonesObject)
            || BonesObject == nullptr
            || !BonesObject->IsValid())
        {
            OutError = TEXT("Humanoid Dynamic model requires a Bones object.");
            return false;
        }

        // The disk schema is canonical-key -> source-bone-name. Canonical keys are fixed and
        // source values are the only author-controlled part. glTFRuntime expects the inverse
        // source -> canonical alias map, so conversion happens only after strict validation.
        if (!CharacterBoneSchema::BuildSourceToCanonicalMap(
                *BonesObject, OutDefinition.Bones, OutError))
        {
            return false;
        }
    }

    if (!OutDefinition.IsHumanoid())
    {
        if (!FGravityFieldSettings::ReadJson(Root, OutDefinition.GravityField, OutError)) return false;
    }

    OutDefinition.GlbPath = FSafeFileIO::NormalizeFilePath(ExpectedSourcePath);
    OutDefinition.JsonPath = FSafeFileIO::NormalizeFilePath(JsonPath);

    if (OutCanonicalJson)
    {
        const TSharedRef<TJsonWriter<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>> Writer =
            TJsonWriterFactory<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>::Create(
                OutCanonicalJson);
        if (!FJsonSerializer::Serialize(Root.ToSharedRef(), Writer))
        {
            OutCanonicalJson->Reset();
            OutError = TEXT("validated model definition could not be serialized for the archive");
            OutDefinition = FModelDefinition();
            return false;
        }
    }
    return true;
}
