// Copyright © 2026 BxKangKi. Licensed under the MIT License.

#include "System/SourceModelImport.h"

#include "Animation/Skeleton.h"
#include "Character/CharacterBoneSchema.h"
#include "HAL/FileManager.h"
#include "Misc/Paths.h"
#include "System/GlbValidation.h"
#include "System/WorldBakedData.h"
#include "UObject/StructOnScope.h"
#include "UObject/UnrealType.h"
#include "glTFRuntimeAsset.h"

namespace V3DSourceModelImport
{
    EFormat GetFormat(const FString& Path)
    {
        const FString Extension = FPaths::GetExtension(Path).ToLower();
        if (Extension == TEXT("glb")) return EFormat::Glb;
        if (Extension == TEXT("gltf")) return EFormat::Gltf;
        return EFormat::Unsupported;
    }

    bool IsModelSource(const FString& Path) { return GetFormat(Path) != EFormat::Unsupported; }
    bool UsesBlob(EFormat) { return false; }
    const TCHAR* RequiredPlugin(EFormat) { return nullptr; }

    bool ValidateSourceFile(const FString& Path, FString& OutError)
    {
        OutError.Reset();
        const EFormat Format = GetFormat(Path);
        if (Format == EFormat::Glb || Format == EFormat::Gltf)
        {
            return GlbValidation::ValidateSourceFile(Path, OutError);
        }
        OutError = TEXT("unsupported source extension; expected GLB or glTF");
        return false;
    }

    bool CheckAvailability(const FString& Path, FString& OutError)
    {
        check(IsInGameThread());
        OutError.Reset();
        const EFormat Format = GetFormat(Path);
        if (Format == EFormat::Unsupported)
        {
            OutError = TEXT("unsupported source model extension; only .glb and .gltf are supported");
            return false;
        }
        return true;
    }

    bool ValidateHierarchy(const TArray<FglTFRuntimeNode>& Nodes, FString& OutError)
    {
        OutError.Reset();
        if (Nodes.Num() > 100000) { OutError = TEXT("source hierarchy exceeds the node safety limit"); return false; }
        TMap<int32, int32> IndexToRow;
        IndexToRow.Reserve(Nodes.Num());
        for (int32 Row = 0; Row < Nodes.Num(); ++Row)
        {
            const FglTFRuntimeNode& Node = Nodes[Row];
            if (Node.Index < 0 || IndexToRow.Contains(Node.Index) || Node.ParentIndex < INDEX_NONE
                || Node.Transform.ContainsNaN() || !Node.Transform.GetRotation().IsNormalized())
            { OutError = TEXT("source hierarchy contains an invalid/duplicate index or transform"); return false; }
            IndexToRow.Add(Node.Index, Row);
        }
        TArray<uint8> State;
        State.Init(0, Nodes.Num());
        for (int32 Start = 0; Start < Nodes.Num(); ++Start)
        {
            if (State[Start] == 2) continue;
            TArray<int32> Chain;
            int32 Row = Start;
            while (Row != INDEX_NONE && State[Row] == 0)
            {
                State[Row] = 1;
                Chain.Add(Row);
                const int32 Parent = Nodes[Row].ParentIndex;
                if (Parent == INDEX_NONE) { Row = INDEX_NONE; break; }
                const int32* ParentRow = IndexToRow.Find(Parent);
                if (!ParentRow) { OutError = TEXT("source hierarchy references a missing parent"); return false; }
                Row = *ParentRow;
            }
            if (Row != INDEX_NONE && State[Row] == 1)
            { OutError = TEXT("cycle detected in source node hierarchy"); return false; }
            for (const int32 Visited : Chain) State[Visited] = 2;
        }
        return true;
    }

    FSession::~FSession() = default;

    bool FSession::Initialize(UglTFRuntimeAsset* Asset, const FString&, FString& OutError)
    {
        check(IsInGameThread());
        Nodes.Reset(); MeshNames.Reset(); MeshNodes.Reset();
        if (!IsValid(Asset)) { OutError = TEXT("source asset is invalid"); return false; }
        if (Format != EFormat::Glb && Format != EFormat::Gltf)
        {
            OutError = TEXT("unsupported source model extension; only .glb and .gltf are supported");
            return false;
        }
        Nodes = Asset->GetNodes();
        const int32 Count = Asset->GetNumMeshes();
        if (Count < 0 || Count > 65536) { OutError = TEXT("source mesh count exceeds the safety limit"); return false; }
        const TArray<TSharedRef<FJsonObject>> Meshes = Asset->GetParser()->GetMeshes();
        MeshNames.SetNum(Count);
        for (int32 Index = 0; Index < Count; ++Index)
        {
            if (!Meshes.IsValidIndex(Index) || !Meshes[Index]->TryGetStringField(TEXT("name"), MeshNames[Index])
                || MeshNames[Index].TrimStartAndEnd().IsEmpty())
                MeshNames[Index] = FString::Printf(TEXT("Mesh_%d"), Index);
        }
        return ValidateHierarchy(Nodes, OutError);
    }

    bool FSession::DecodeMesh(UglTFRuntimeAsset* Asset, int32 MeshIndex,
        const FglTFRuntimeMaterialsConfig& Materials, FglTFRuntimeMeshLOD& OutLOD,
        bool& bOutSkeletal, FString& OutError)
    {
        check(IsInGameThread());
        bOutSkeletal = false;
        if (!IsValid(Asset)) { OutError = TEXT("source asset is invalid"); return false; }
        if (Format != EFormat::Glb && Format != EFormat::Gltf)
        {
            OutError = TEXT("unsupported source model extension; only .glb and .gltf are supported");
            return false;
        }
        return Asset->LoadMeshAsRuntimeLOD(MeshIndex, OutLOD, Materials);
    }

    bool FSession::CaptureSkin(FglTFRuntimeMeshLOD&, int32,
        const TMap<FString, FString>&, USkeleton*,
        FGWorldBakedSkin&, FString& OutError)
    {
        OutError = TEXT("only native glTF/GLB skins are supported");
        return false;
    }

#if WITH_DEV_AUTOMATION_TESTS
    namespace
    {
        struct FCall
        {
            UFunction* Function = nullptr;
            TSharedPtr<FStructOnScope> Arguments;
            UObject* Target = nullptr;

            bool Prepare(UClass* Class, const TCHAR* Name, UglTFRuntimeAsset* Asset,
                const FStructOnScope* Node, const FglTFRuntimeMaterialsConfig* Materials, FString& Error)
            {
                Error.Reset();
                Function = Class ? Class->FindFunctionByName(FName(Name)) : nullptr;
                if (!Function || !Function->HasAnyFunctionFlags(FUNC_Static))
                {
                    Error = FString::Printf(TEXT("optional importer API %s is unavailable; use a compatible glTFRuntime extension version"), Name);
                    return false;
                }
                Target = Class->GetDefaultObject();
                Arguments = MakeShared<FStructOnScope>(Function);
                for (TFieldIterator<FProperty> It(Function); It && It->HasAnyPropertyFlags(CPF_Parm); ++It)
                {
                    FProperty* Property = *It;
                    if (Property->HasAnyPropertyFlags(CPF_ReturnParm)) continue;
                    void* Address = Property->ContainerPtrToValuePtr<void>(Arguments->GetStructMemory());
                    if (FObjectPropertyBase* Object = CastField<FObjectPropertyBase>(Property);
                        Object && Object->PropertyClass == UglTFRuntimeAsset::StaticClass())
                    {
                        Object->SetObjectPropertyValue(Address, Asset);
                        continue;
                    }
                    if (FStructProperty* Struct = CastField<FStructProperty>(Property))
                    {
                        if (Node && Struct->Struct == Node->GetStruct())
                            Struct->Struct->CopyScriptStruct(Address, Node->GetStructMemory());
                        else if (Materials && Struct->Struct == FglTFRuntimeMaterialsConfig::StaticStruct())
                            *static_cast<FglTFRuntimeMaterialsConfig*>(Address) = *Materials;
                        else if (!(Struct->Struct == FglTFRuntimeMeshLOD::StaticStruct()
                                && Property->HasAnyPropertyFlags(CPF_OutParm)
                                && !Property->HasAnyPropertyFlags(CPF_ConstParm))
                            && !Struct->Struct->GetName().EndsWith(TEXT("Config")))
                        {
                            Error = FString::Printf(TEXT("%s has an unsupported required struct parameter %s"), Name, *Property->GetName());
                            return false;
                        }
                        continue;
                    }
                    if (Property->HasAnyPropertyFlags(CPF_OutParm)
                        && !Property->HasAnyPropertyFlags(CPF_ConstParm)
                        && CastField<FBoolProperty>(Property)) continue;
                    FString Default;
#if WITH_METADATA
                    Default = Function->GetMetaData(FName(*FString::Printf(TEXT("CPP_Default_%s"), *Property->GetName())));
#endif
                    if (!Default.IsEmpty())
                    {
                        if (!Property->ImportText_Direct(*Default, Address, Target, PPF_None, nullptr))
                        {
                            Error = FString::Printf(TEXT("%s has an invalid default for %s"), Name, *Property->GetName());
                            return false;
                        }
                    }
                    else
                    {
                        Error = FString::Printf(TEXT("%s has an unsupported required parameter %s"), Name, *Property->GetName());
                        return false;
                    }
                }
                return true;
            }

            void Invoke() const { Target->ProcessEvent(Function, Arguments->GetStructMemory()); }

            bool Succeeded() const
            {
                if (FBoolProperty* Return = CastField<FBoolProperty>(Function->GetReturnProperty()))
                    return Return->GetPropertyValue_InContainer(Arguments->GetStructMemory());
                return true;
            }
        };

        bool PrepareDecoder(UClass* Class, const TCHAR* PreferredName, UglTFRuntimeAsset* Asset,
            const FStructOnScope* Node, const FglTFRuntimeMaterialsConfig& Materials,
            FCall& OutCall, FString& Error)
        {
            if (OutCall.Prepare(Class, PreferredName, Asset, Node, &Materials, Error)) return true;
            const FString OriginalError = Error;
            auto IsCandidate = [&](UFunction* Function) -> bool
            {
                if (!Function || !Function->HasAnyFunctionFlags(FUNC_Static)) return false;
                const FProperty* Return = Function->GetReturnProperty();
                const FStructProperty* StructResult = CastField<FStructProperty>(Return);
                if (Return && !CastField<FBoolProperty>(Return)
                    && (!StructResult || StructResult->Struct != FglTFRuntimeMeshLOD::StaticStruct())) return false;
                bool bHasAsset = false, bHasLODOutput = StructResult != nullptr, bHasNode = Node == nullptr;
                for (TFieldIterator<FProperty> It(Function); It && It->HasAnyPropertyFlags(CPF_Parm); ++It)
                {
                    if (FObjectPropertyBase* Object = CastField<FObjectPropertyBase>(*It);
                        Object && Object->PropertyClass == UglTFRuntimeAsset::StaticClass())
                        bHasAsset = true;
                    else if (FStructProperty* Struct = CastField<FStructProperty>(*It))
                    {
                        bHasLODOutput |= Struct->Struct == FglTFRuntimeMeshLOD::StaticStruct()
                            && It->HasAnyPropertyFlags(CPF_OutParm) && !It->HasAnyPropertyFlags(CPF_ConstParm);
                        bHasNode |= Node && Struct->Struct == Node->GetStruct();
                    }
                }
                return bHasAsset && bHasLODOutput && bHasNode;
            };
            FName CandidateName;
            for (TFieldIterator<UFunction> It(Class, EFieldIteratorFlags::ExcludeSuper); It; ++It)
            {
                FCall Probe; FString ProbeError;
                if (!IsCandidate(*It) || !Probe.Prepare(Class, *It->GetName(), Asset, Node, &Materials, ProbeError)) continue;
                if (!CandidateName.IsNone())
                {
                    Error = FString::Printf(TEXT("glTFRuntime importer exposes multiple compatible LOD decoders; refusing to guess between %s and %s"),
                        *CandidateName.ToString(), *It->GetName());
                    return false;
                }
                CandidateName = It->GetFName();
            }
            if (CandidateName.IsNone()) { Error = OriginalError; return false; }
            return OutCall.Prepare(Class, *CandidateName.ToString(), Asset, Node, &Materials, Error);
        }
    }

    bool DecodeWithLibraryForTesting(UClass* Library, UglTFRuntimeAsset* Asset,
        const FglTFRuntimeMaterialsConfig& Materials, FglTFRuntimeMeshLOD& OutLOD, FString& OutError)
    {
        FCall Call;
        if (!PrepareDecoder(Library, TEXT("LoadMissingPreferredLOD"), Asset, nullptr, Materials, Call, OutError)) return false;
        FStructProperty* LOD = nullptr;
        for (TFieldIterator<FProperty> It(Call.Function); It && It->HasAnyPropertyFlags(CPF_Parm); ++It)
            if (FStructProperty* Struct = CastField<FStructProperty>(*It);
                Struct && Struct->Struct == FglTFRuntimeMeshLOD::StaticStruct()
                && Struct->HasAnyPropertyFlags(CPF_OutParm | CPF_ReturnParm)
                && !Struct->HasAnyPropertyFlags(CPF_ConstParm)) LOD = Struct;
        if (!LOD) { OutError = TEXT("test decoder has no RuntimeLOD output"); return false; }
        Call.Invoke();
        if (!Call.Succeeded()) { OutError = TEXT("test decoder returned false"); return false; }
        OutLOD = MoveTemp(*LOD->ContainerPtrToValuePtr<FglTFRuntimeMeshLOD>(Call.Arguments->GetStructMemory()));
        return !OutLOD.Primitives.IsEmpty();
    }
#endif
}
