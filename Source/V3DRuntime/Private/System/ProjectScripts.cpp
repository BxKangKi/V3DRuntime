// Copyright © 2026 BxKangKi. Licensed under the MIT License.
#include "System/ProjectScripts.h"
#include "System/JsonMetadata.h"
#include "HAL/FileManager.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Script/V3DLuaVM.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"
#include "System/SafeFileIO.h"
#include "System/StringHelper.h"

namespace
{
    FSafeJsonLimits ScriptLimits()
    {
        FSafeJsonLimits Limits;
        Limits.MaxFileBytes = FV3DProjectScripts::MaxScriptBytes;
        Limits.MaxDepth = 16; Limits.MaxValues = 100000;
        Limits.bAllowBackupRecovery = false;
        return Limits;
    }

    bool SerializeScript(const TSharedRef<FJsonObject>& Json, FString& Text)
    {
        Text.Reset();
        const auto Writer = TJsonWriterFactory<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>::Create(&Text);
        return FJsonSerializer::Serialize(Json, Writer);
    }

}

const TCHAR* FV3DProjectScripts::MemberName(int32 Index)
{
    static_assert(V3DProjectSpec::ConfigMemberCount == 2, "Expected two canonical project config members");
    check(Index >= 0 && Index < ConfigCount);
    return V3DProjectSpec::ConfigMemberName(Index);
}

FString& FV3DProjectScripts::Text(int32 Index)
{
    check(Index >= 0 && Index < ConfigCount);
    return Index == 0 ? MaterialsJson : SoundsJson;
}

const FString& FV3DProjectScripts::Text(int32 Index) const
{
    check(Index >= 0 && Index < ConfigCount);
    return Index == 0 ? MaterialsJson : SoundsJson;
}

bool FV3DProjectScripts::Load(const FString& ProjectRoot, FV3DProjectScripts& Out, FString& Error)
{
    Error.Reset();
    FV3DProjectScripts Parsed;
    for (int32 Index = 0; Index < ConfigCount; ++Index)
    {
        FString Path = FPaths::Combine(ProjectRoot, MemberName(Index));
        auto Loaded = FSafeFileIO::LoadJsonBlocking(Path, ScriptLimits());
        if (Loaded.Status == ESafeFileIOStatus::Missing)
        {
            continue;
        }
        if (!Loaded.IsSuccess() || !Loaded.JsonObject.IsValid())
        {
            Error = Path + TEXT(": ") + Loaded.Error;
            return false;
        }
        if (!SerializeScript(Loaded.JsonObject.ToSharedRef(), Parsed.Text(Index)))
        {
            Error = Path + TEXT(": JSON serialization failed");
            return false;
        }
    }

    // Collect per-model MaterialPhysicalMappings from model JSON files inside ProjectRoot
    // and merge them into MaterialsJson so runtime WorldSurfaceSubsystem applies them seamlessly.
    {
        TArray<FString> FoundJsonFiles;
        IFileManager::Get().FindFilesRecursive(FoundJsonFiles, *ProjectRoot, TEXT("*.json"), true, false);
        TArray<TSharedPtr<FJsonValue>> CollectedMappings;
        TSet<FString> SeenMaterials;

        const auto AppendMappings = [&](const TSharedPtr<FJsonObject>& Object)
        {
            if (!Object.IsValid()) return;
            const TArray<TSharedPtr<FJsonValue>>* Entries = nullptr;
            if (Object->TryGetArrayField(TEXT("MaterialPhysicalMappings"), Entries) && Entries)
            {
                for (const auto& Value : *Entries)
                {
                    const TSharedPtr<FJsonObject>* Entry = nullptr;
                    FString Material;
                    if (!Value || !Value->TryGetObject(Entry) || !Entry || !Entry->IsValid()
                        || !(*Entry)->TryGetStringField(TEXT("Material"), Material)) continue;
                    const FString Key = Material.TrimStartAndEnd().ToLower();
                    if (Key.IsEmpty()) continue;
                    bool bAlreadySeen = false;
                    SeenMaterials.Add(Key, &bAlreadySeen);
                    if (!bAlreadySeen) CollectedMappings.Add(Value);
                }
            }

            // Also collect per-material PhysicalMaterial overrides declared inside model "Materials" maps.
            const TSharedPtr<FJsonObject>* MaterialsMap = nullptr;
            if (Object->TryGetObjectField(TEXT("Materials"), MaterialsMap) && MaterialsMap && MaterialsMap->IsValid())
            {
                for (const auto& Pair : (*MaterialsMap)->Values)
                {
                    const TSharedPtr<FJsonObject>* MatEntry = nullptr;
                    FString PhysicalMaterial;
                    if (!Pair.Value.IsValid() || !Pair.Value->TryGetObject(MatEntry) || !MatEntry || !MatEntry->IsValid()
                        || !(*MatEntry)->TryGetStringField(TEXT("PhysicalMaterial"), PhysicalMaterial))
                    {
                        continue;
                    }
                    const FString TrimmedMat = FString(Pair.Key).TrimStartAndEnd();
                    const FString TrimmedPhys = PhysicalMaterial.TrimStartAndEnd();
                    if (TrimmedMat.IsEmpty() || TrimmedPhys.IsEmpty()) continue;

                    bool bAlreadySeen = false;
                    SeenMaterials.Add(TrimmedMat.ToLower(), &bAlreadySeen);
                    if (!bAlreadySeen)
                    {
                        TSharedRef<FJsonObject> RuleObj = MakeShared<FJsonObject>();
                        RuleObj->SetStringField(TEXT("Material"), TrimmedMat);
                        RuleObj->SetStringField(TEXT("PhysicalMaterial"), TrimmedPhys);
                        CollectedMappings.Add(MakeShared<FJsonValueObject>(RuleObj));
                    }
                }
            }
        };

        const auto ParsedMaterials = FSafeFileIO::ParseJsonText(Parsed.MaterialsJson, MemberName(0), ScriptLimits());
        if (!ParsedMaterials.IsSuccess() || !ParsedMaterials.JsonObject.IsValid())
        {
            Error = ParsedMaterials.Error;
            return false;
        }
        TSharedPtr<FJsonObject> MaterialsObj = ParsedMaterials.JsonObject;
        AppendMappings(MaterialsObj);
        const int32 ScriptMappingCount = CollectedMappings.Num();

        const FString ConfigDir = FSafeFileIO::NormalizeFilePath(FPaths::Combine(ProjectRoot, TEXT("configs")));
        const FString ScriptsDir = FSafeFileIO::NormalizeFilePath(FPaths::Combine(ProjectRoot, TEXT("scripts")));
        const FString ProjectFile = FSafeFileIO::NormalizeFilePath(FPaths::Combine(ProjectRoot, TEXT("project.json")));
        FoundJsonFiles.Sort();
        for (const FString& RawJsonPath : FoundJsonFiles)
        {
            const FString NormPath = FSafeFileIO::NormalizeFilePath(RawJsonPath);
            if (NormPath.Equals(ProjectFile, ESearchCase::IgnoreCase)
                || NormPath.StartsWith(ConfigDir + TEXT("/"), ESearchCase::IgnoreCase)
                || NormPath.StartsWith(ScriptsDir + TEXT("/"), ESearchCase::IgnoreCase))
            {
                continue;
            }
            const auto ModelLoaded = FSafeFileIO::LoadJsonBlocking(NormPath, ScriptLimits());
            if (ModelLoaded.IsSuccess() && ModelLoaded.JsonObject.IsValid()
                && (ModelLoaded.JsonObject->HasField(TEXT("MaterialPhysicalMappings"))
                    || ModelLoaded.JsonObject->HasField(TEXT("Materials"))))
            {
                if (!V3DSimulatorJsonMetadata::IsSupportedVersion(ModelLoaded.JsonObject))
                {
                    Error = FString::Printf(TEXT("Expected Version 1 in '%s'."), *NormPath);
                    return false;
                }
                AppendMappings(ModelLoaded.JsonObject);
            }
        }

        if (CollectedMappings.Num() > ScriptMappingCount)
        {
            MaterialsObj->SetArrayField(TEXT("MaterialPhysicalMappings"), MoveTemp(CollectedMappings));
            if (!SerializeScript(MaterialsObj.ToSharedRef(), Parsed.MaterialsJson))
            {
                Error = TEXT("Could not serialize the material mappings");
                return false;
            }
        }
    }

    // Compile world-level Lua 5.5 scripts strictly under `scripts/*.lua` into V3D-framed bytecode (`scripts/*.luac`).
    {
        const FString ScriptsDir = FSafeFileIO::NormalizeFilePath(FPaths::Combine(ProjectRoot, TEXT("scripts")));
        if (IFileManager::Get().DirectoryExists(*ScriptsDir))
        {
            TArray<FString> LuaFiles;
            IFileManager::Get().FindFilesRecursive(LuaFiles, *ScriptsDir, TEXT("*.lua"), true, false);
            LuaFiles.Sort();

            const FString ScriptsPrefix = ScriptsDir + TEXT("/");
            for (const FString& RawPath : LuaFiles)
            {
                const FString NormPath = FSafeFileIO::NormalizeFilePath(RawPath);
                if (!NormPath.StartsWith(ScriptsPrefix, ESearchCase::IgnoreCase)) continue;
                const FString RelPath = NormPath.Mid(ScriptsPrefix.Len());

                FString SourceText;
                if (!FFileHelper::LoadFileToString(SourceText, *NormPath))
                {
                    Error = FString::Printf(TEXT("Could not read Lua script: %s"), *NormPath);
                    return false;
                }
                if (SourceText.TrimStartAndEnd().IsEmpty()) continue;

                TArray<uint8> CompiledBytes;
                FString CompileErr;
                if (!FV3DLuaCompiler::CompileSourceToV3DBinary(SourceText, RelPath, CompiledBytes, CompileErr, false))
                {
                    Error = FString::Printf(TEXT("Lua compile error in %s: %s"), *RelPath, *CompileErr);
                    return false;
                }
                if (CompiledBytes.Num() > static_cast<int32>(v3d::limits::max_script_bytes))
                {
                    Error = FString::Printf(TEXT("Compiled Lua script exceeds 2 MiB: %s"), *RelPath);
                    return false;
                }

                const FString Member = V3DProjectSpec::MakeLuaScriptMemberName(RelPath);
                if (Member.IsEmpty() || Parsed.CompiledLuaScripts.Contains(Member))
                {
                    Error = FString::Printf(TEXT("Invalid or duplicate Lua script member for %s"), *RelPath);
                    return false;
                }
                Parsed.CompiledLuaScripts.Add(Member, MoveTemp(CompiledBytes));
            }
        }
    }

    Out = MoveTemp(Parsed);
    return true;
}

bool FV3DProjectScripts::CreateDefaults(const FString& ProjectRoot, FString& Error)
{
    Error.Reset();
    IFileManager& Files = IFileManager::Get();
    if (!Files.MakeDirectory(*FPaths::Combine(ProjectRoot, TEXT("configs")), true))
    {
        Error = TEXT("Could not create the project configs directory.");
        return false;
    }
    if (!Files.MakeDirectory(*FPaths::Combine(ProjectRoot, TEXT("scripts")), true))
    {
        Error = TEXT("Could not create the project scripts directory.");
        return false;
    }
    const FV3DProjectScripts Defaults;
    for (int32 Index = 0; Index < ConfigCount; ++Index)
    {
        const FString Path = FPaths::Combine(ProjectRoot, MemberName(Index));
        if (Files.FileExists(*Path)) continue;
        const auto Json = FSafeFileIO::ParseJsonText(Defaults.Text(Index), Path, ScriptLimits());
        if (!Json.IsSuccess()) { Error = Json.Error; return false; }
        const auto Saved = FSafeFileIO::SaveJsonBlocking(Json.JsonObject.ToSharedRef(), Path);
        if (!Saved.IsSuccess()) { Error = Saved.Error; return false; }
    }
    return true;
}

bool FV3DProjectScripts::Parse(FV3DWorldSurfaceConfig& Surfaces, FString& Error, const TSet<FName>* BuiltinPhysicalMaterials) const
{
    const auto Materials = FSafeFileIO::ParseJsonText(MaterialsJson, MemberName(0), ScriptLimits());
    const auto Sounds = FSafeFileIO::ParseJsonText(SoundsJson, MemberName(1), ScriptLimits());
    if (!Materials.IsSuccess()) { Error = Materials.Error; return false; }
    if (!Sounds.IsSuccess()) { Error = Sounds.Error; return false; }
    for (const auto& Field : Materials.JsonObject->Values)
    {
        if (Field.Key != TEXT("Version")
            && Field.Key != TEXT("PhysicalMaterials")
            && Field.Key != TEXT("DefaultPhysicalMaterial")
            && Field.Key != TEXT("MaterialPhysicalMappings"))
        {
            Error = FString::Printf(TEXT("Unknown configs/physmats.json field: %s"), *Field.Key);
            return false;
        }
    }
    if (!V3DSimulatorJsonMetadata::IsSupportedVersion(Materials.JsonObject))
    {
        Error = TEXT("configs/physmats.json Version must be numeric 1");
        return false;
    }
    for (const auto& Field : Sounds.JsonObject->Values)
    {
        if (Field.Key != TEXT("Version")
            && Field.Key != TEXT("FootstepMappings")
            && Field.Key != TEXT("SoundLists")
            && Field.Key != TEXT("Events"))
        {
            Error = FString::Printf(TEXT("Unknown configs/sounds.json field: %s"), *Field.Key);
            return false;
        }
    }
    if (!V3DSimulatorJsonMetadata::IsSupportedVersion(Sounds.JsonObject))
    {
        Error = TEXT("configs/sounds.json Version must be numeric 1");
        return false;
    }
    TSharedRef<FJsonObject> MergedSurfaceJson = MakeShared<FJsonObject>();
    const TSharedPtr<FJsonObject>* AuthPhys = nullptr;
    if (Materials.JsonObject->TryGetObjectField(TEXT("PhysicalMaterials"), AuthPhys) && AuthPhys && AuthPhys->IsValid())
    {
        MergedSurfaceJson->SetObjectField(TEXT("PhysicalMaterials"), *AuthPhys);
    }

    FString DefaultPhys;
    if (Materials.JsonObject->TryGetStringField(TEXT("DefaultPhysicalMaterial"), DefaultPhys) && !DefaultPhys.TrimStartAndEnd().IsEmpty())
    {
        MergedSurfaceJson->SetStringField(TEXT("DefaultPhysicalMaterial"), DefaultPhys);
    }

    const TArray<TSharedPtr<FJsonValue>>* MaterialMappings = nullptr;
    if (Materials.JsonObject->TryGetArrayField(TEXT("MaterialPhysicalMappings"), MaterialMappings) && MaterialMappings && !MaterialMappings->IsEmpty())
    {
        MergedSurfaceJson->SetArrayField(TEXT("MaterialPhysicalMappings"), *MaterialMappings);
    }

    for (const TCHAR* SoundKey : { TEXT("SoundLists"), TEXT("Events"), TEXT("FootstepMappings") })
    {
        if (const TSharedPtr<FJsonValue>* Found = Sounds.JsonObject->Values.Find(SoundKey))
        {
            if (Found->IsValid()) MergedSurfaceJson->SetField(SoundKey, *Found);
        }
    }

    return FV3DWorldSurfaceConfig::Parse(MergedSurfaceJson, Surfaces, Error, BuiltinPhysicalMaterials);
}
