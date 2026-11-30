// Copyright © 2026 BxKangKi. Licensed under the MIT License.
#include "System/ProjectScripts.h"
#include "HAL/FileManager.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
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

    FString SanitizeV3SScriptMemberName(const FString& RelativePath)
    {
        FString Rel = RelativePath;
        Rel.ReplaceInline(TEXT("\\"), TEXT("/"));
        Rel.RemoveFromStart(TEXT("/"));
        if (Rel.EndsWith(TEXT(".v3s"), ESearchCase::IgnoreCase))
        {
            Rel.LeftChopInline(4);
        }
        return TEXT("scripts/") + Rel + TEXT(".v3sc");
    }
}

const TCHAR* FV3DProjectScripts::MemberName(int32 Index)
{
    check(Index >= 0 && Index < 3);
    const TCHAR* Names[] = {TEXT("scripts/physmaterials.json"), TEXT("scripts/sounds.json"), TEXT("scripts/commands.json")};
    return Names[Index];
}
FString& FV3DProjectScripts::Text(int32 Index)
{
    check(Index >= 0 && Index < 3);
    return Index == 0 ? MaterialsJson : (Index == 1 ? SoundsJson : CommandsJson);
}
const FString& FV3DProjectScripts::Text(int32 Index) const
{
    check(Index >= 0 && Index < 3);
    return Index == 0 ? MaterialsJson : (Index == 1 ? SoundsJson : CommandsJson);
}

bool FV3DProjectScripts::Load(const FString& ProjectRoot, FV3DProjectScripts& Out, FString& Error)
{
    Error.Reset(); FV3DProjectScripts Parsed;
    for (int32 Index = 0; Index < 3; ++Index)
    {
        const FString Path = FPaths::Combine(ProjectRoot, MemberName(Index));
        const auto Loaded = FSafeFileIO::LoadJsonBlocking(Path, ScriptLimits());
        if (Loaded.Status == ESafeFileIOStatus::Missing) continue;
        if (!Loaded.IsSuccess() || !Loaded.JsonObject.IsValid())
        { Error = Path + TEXT(": ") + Loaded.Error; return false; }
        if (!SerializeScript(Loaded.JsonObject.ToSharedRef(), Parsed.Text(Index)))
        { Error = Path + TEXT(": JSON serialization failed"); return false; }
    }
    // Collect per-model MaterialPhysicalMappings from model JSON files inside ProjectRoot
    // and merge them into MaterialsJson so runtime WorldSurfaceSubsystem applies them seamlessly.
    {
        TArray<FString> FoundJsonFiles;
        IFileManager::Get().FindFilesRecursive(FoundJsonFiles, *ProjectRoot, TEXT("*.json"), true, false);
        TArray<TSharedPtr<FJsonValue>> CollectedMappings;
        TSet<FString> SeenMaterials;

        // Script entries take precedence; sorted model paths resolve later duplicates.
        const auto AppendMappings = [&](const TSharedPtr<FJsonObject>& Object)
        {
            const TArray<TSharedPtr<FJsonValue>>* Entries = nullptr;
            if (!Object || !Object->TryGetArrayField(TEXT("MaterialPhysicalMappings"), Entries) || !Entries)
                return;
            for (const auto& Value : *Entries)
            {
                const TSharedPtr<FJsonObject>* Entry = nullptr;
                FString Material;
                if (!Value || !Value->TryGetObject(Entry) || !Entry || !Entry->IsValid()
                    || !(*Entry)->TryGetStringField(TEXT("Material"), Material)) continue;
                bool bAlreadySeen = false;
                SeenMaterials.Add(Material.ToLower(), &bAlreadySeen);
                if (!bAlreadySeen) CollectedMappings.Add(Value);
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

        const FString ScriptsDir = FSafeFileIO::NormalizeFilePath(FPaths::Combine(ProjectRoot, TEXT("scripts")));
        const FString ConfigFile = FSafeFileIO::NormalizeFilePath(FPaths::Combine(ProjectRoot, TEXT("config.json")));
        FoundJsonFiles.Sort();
        for (const FString& RawJsonPath : FoundJsonFiles)
        {
            const FString NormPath = FSafeFileIO::NormalizeFilePath(RawJsonPath);
            if (NormPath.Equals(ConfigFile, ESearchCase::IgnoreCase)
                || NormPath.StartsWith(ScriptsDir + TEXT("/"), ESearchCase::IgnoreCase))
            {
                continue;
            }
            const auto ModelLoaded = FSafeFileIO::LoadJsonBlocking(NormPath, ScriptLimits());
            if (ModelLoaded.IsSuccess()) AppendMappings(ModelLoaded.JsonObject);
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

    // Compile world-level project scripts (`scripts/*.v3s`) into portable V3S bytecode for archive packaging.
    {
        const FString ScriptsDir = FSafeFileIO::NormalizeFilePath(FPaths::Combine(ProjectRoot, TEXT("scripts")));
        if (IFileManager::Get().DirectoryExists(*ScriptsDir))
        {
            TArray<FString> V3SFiles;
            IFileManager::Get().FindFilesRecursive(V3SFiles, *ScriptsDir, TEXT("*.v3s"), true, false);
            V3SFiles.Sort();

            const FString ScriptsPrefix = ScriptsDir + TEXT("/");
            const v3d::v3s::import_resolver_fn Resolver =
                [ScriptsDir, ScriptsPrefix](std::string_view ImportPath, std::string& OutSource) -> bool
            {
                FString Rel = FStringHelper::FromUtf8(ImportPath).TrimStartAndEnd();
                Rel.ReplaceInline(TEXT("\\"), TEXT("/"));
                if (Rel.IsEmpty() || Rel.Contains(TEXT("..")) || FPaths::IsRelative(Rel) == false)
                {
                    return false;
                }
                if (!Rel.EndsWith(TEXT(".v3s"), ESearchCase::IgnoreCase))
                {
                    Rel += TEXT(".v3s");
                }
                const FString Candidate = FSafeFileIO::NormalizeFilePath(FPaths::Combine(ScriptsDir, Rel));
                if (!Candidate.StartsWith(ScriptsPrefix, ESearchCase::IgnoreCase))
                {
                    return false;
                }
                FString LoadedText;
                if (!FFileHelper::LoadFileToString(LoadedText, *Candidate))
                {
                    return false;
                }
                OutSource = FStringHelper::ToUtf8(LoadedText);
                return true;
            };

            for (const FString& RawPath : V3SFiles)
            {
                const FString NormPath = FSafeFileIO::NormalizeFilePath(RawPath);
                if (!NormPath.StartsWith(ScriptsPrefix, ESearchCase::IgnoreCase)) continue;
                const FString RelPath = NormPath.Mid(ScriptsPrefix.Len());

                FString SourceText;
                if (!FFileHelper::LoadFileToString(SourceText, *NormPath))
                {
                    Error = FString::Printf(TEXT("Could not read V3S script: %s"), *NormPath);
                    return false;
                }
                if (SourceText.TrimStartAndEnd().IsEmpty()) continue;

                v3d::v3s::program Program;
                std::string CompileErr;
                if (!v3d::v3s::compile(FStringHelper::ToUtf8(SourceText), Program, CompileErr, false, Resolver))
                {
                    Error = FString::Printf(TEXT("V3S compile error in %s: %s"), *RelPath, *FStringHelper::FromUtf8(CompileErr));
                    return false;
                }

                v3d::bytes Encoded;
                if (!v3d::encode(Program, Encoded, CompileErr))
                {
                    Error = FString::Printf(TEXT("V3S encode error in %s: %s"), *RelPath, *FStringHelper::FromUtf8(CompileErr));
                    return false;
                }
                if (Encoded.size() > static_cast<std::size_t>(v3d::limits::max_script_bytes))
                {
                    Error = FString::Printf(TEXT("Compiled V3S script exceeds 2 MiB: %s"), *RelPath);
                    return false;
                }

                TArray<uint8> ByteArray;
                ByteArray.SetNumUninitialized(static_cast<int32>(Encoded.size()));
                if (!Encoded.empty())
                {
                    FMemory::Memcpy(ByteArray.GetData(), Encoded.data(), Encoded.size());
                }
                Parsed.CompiledV3SScripts.Add(SanitizeV3SScriptMemberName(RelPath), MoveTemp(ByteArray));
            }
        }
    }

    // The caller parses once into its native surface/command configuration before publishing.
    Out = MoveTemp(Parsed); return true;
}

bool FV3DProjectScripts::CreateDefaults(const FString& ProjectRoot, FString& Error)
{
    Error.Reset();
    if (!IFileManager::Get().MakeDirectory(*FPaths::Combine(ProjectRoot, TEXT("scripts")), true))
    { Error = TEXT("Could not create the project scripts directory."); return false; }
    const FV3DProjectScripts Defaults;
    for (int32 Index = 0; Index < 3; ++Index)
    {
        const FString Path = FPaths::Combine(ProjectRoot, MemberName(Index));
        // Creation only: do not rewrite an author's script or produce a backup.
        if (IFileManager::Get().FileExists(*Path)) continue;
        const auto Json = FSafeFileIO::ParseJsonText(Defaults.Text(Index), Path, ScriptLimits());
        if (!Json.IsSuccess()) { Error = Json.Error; return false; }
        const auto Saved = FSafeFileIO::SaveJsonBlocking(Json.JsonObject.ToSharedRef(), Path);
        if (!Saved.IsSuccess()) { Error = Saved.Error; return false; }
    }
    return true;
}

bool FV3DProjectScripts::Parse(FV3DWorldSurfaceConfig& Surfaces, FV3DSimulationCommandConfig& Commands, FString& Error) const
{
    const auto Materials = FSafeFileIO::ParseJsonText(MaterialsJson, MemberName(0), ScriptLimits());
    const auto Sounds = FSafeFileIO::ParseJsonText(SoundsJson, MemberName(1), ScriptLimits());
    const auto CommandJson = FSafeFileIO::ParseJsonText(CommandsJson, MemberName(2), ScriptLimits());
    if (!Materials.IsSuccess()) { Error = Materials.Error; return false; }
    if (!Sounds.IsSuccess()) { Error = Sounds.Error; return false; }
    if (!CommandJson.IsSuccess()) { Error = CommandJson.Error; return false; }
    for (const auto& Field : Materials.JsonObject->Values)
    {
        if (Field.Key != TEXT("PhysicalMaterials")
            && Field.Key != TEXT("DefaultPhysicalMaterial")
            && Field.Key != TEXT("MaterialPhysicalMappings"))
        {
            Error = FString::Printf(TEXT("Unknown scripts/physmaterials.json field: %s"), *Field.Key);
            return false;
        }
    }
    for (const auto& Field : Sounds.JsonObject->Values)
    {
        if (Field.Key != TEXT("FootstepMappings") && Field.Key != TEXT("SoundLists") && Field.Key != TEXT("Events"))
        {
            Error = FString::Printf(TEXT("Unknown scripts/sounds.json field: %s"), *Field.Key);
            return false;
        }
    }

    // Merge authoritative scripts/physmaterials.json (PhysicalMaterials, DefaultPhysicalMaterial)
    // with scripts/sounds.json (SoundLists, Events, FootstepMappings).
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

    if (!FV3DWorldSurfaceConfig::Parse(MergedSurfaceJson, Surfaces, Error)) return false;
    return FV3DSimulationCommandConfig::Parse(CommandJson.JsonObject, Commands, Error);
}
