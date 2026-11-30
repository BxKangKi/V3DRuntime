// Copyright © 2026 BxKangKi. Licensed under the MIT License.

#include "System/V3DTagSubsystem.h"
#include "Components/PrimitiveComponent.h"
#include "System/V3DRuntimeCustomNodes.h"

void UV3DTagSubsystem::Deinitialize()
{
    GlobalTagsByModel.Empty();
    ModelsByGlobalTag.Empty();
    InstanceTagsByModel.Empty();
    ModelsByInstanceTag.Empty();
    TagsByComponent.Empty();
    ComponentsByTag.Empty();
    GlobalTagsByMaterial.Empty();
    Super::Deinitialize();
}

FName UV3DTagSubsystem::NormalizeTag(const FString& Tag)
{
    const FStringView Trimmed = FStringView(Tag).TrimStartAndEnd();
    return Trimmed.IsEmpty() ? NAME_None : FName(Trimmed);
}

FString UV3DTagSubsystem::NormalizeMaterialKey(const FString& MaterialName)
{
    FString Key = MaterialName.TrimStartAndEnd();
    if (Key.IsEmpty())
    {
        return FString();
    }
    int32 ColonIdx = INDEX_NONE;
    if (Key.FindChar(TEXT(':'), ColonIdx) && ColonIdx + 1 < Key.Len())
    {
        Key = Key.Mid(ColonIdx + 1).TrimStartAndEnd();
    }
    Key.ToLowerInline();
    return Key;
}

void UV3DTagSubsystem::RegisterGlobalMaterialTag(const FString& MaterialName, const FString& Tag)
{
    const FString CleanKey = NormalizeMaterialKey(MaterialName);
    if (CleanKey.IsEmpty() || !IsValidTag(Tag))
    {
        return;
    }
    const FName TagName = NormalizeTag(Tag);
    const FName MatKey(*CleanKey);
    bool bAlreadyPresent = false;
    GlobalTagsByMaterial.FindOrAdd(MatKey).Add(TagName, &bAlreadyPresent);
    if (!bAlreadyPresent)
    {
        ++TaggedGeometryVersion;
    }
}

bool UV3DTagSubsystem::HasGlobalMaterialTag(const FString& MaterialName, const FString& Tag) const
{
    if (GlobalTagsByMaterial.IsEmpty())
    {
        return false;
    }
    const FString CleanKey = NormalizeMaterialKey(MaterialName);
    const FName TagName = NormalizeTag(Tag);
    if (CleanKey.IsEmpty() || TagName.IsNone())
    {
        return false;
    }
    auto CheckKey = [&](const FString& Candidate) -> bool
    {
        if (Candidate.IsEmpty()) return false;
        const TSet<FName>* Found = GlobalTagsByMaterial.Find(FName(*Candidate));
        return Found != nullptr && Found->Contains(TagName);
    };
    if (CheckKey(CleanKey))
    {
        return true;
    }
    // Strip trailing _<digits> slot disambiguation suffix (e.g. "road_01_0" -> "road_01").
    int32 LastUnderscore = INDEX_NONE;
    if (CleanKey.FindLastChar(TEXT('_'), LastUnderscore) && LastUnderscore > 0 && LastUnderscore + 1 < CleanKey.Len())
    {
        bool bAllDigits = true;
        for (int32 i = LastUnderscore + 1; i < CleanKey.Len(); ++i)
        {
            if (!FChar::IsDigit(CleanKey[i])) { bAllDigits = false; break; }
        }
        if (bAllDigits && CheckKey(CleanKey.Left(LastUnderscore)))
        {
            return true;
        }
    }
    return false;
}

void UV3DTagSubsystem::GetGlobalMaterialTags(const FString& MaterialName, TArray<FString>& OutTags) const
{
    const FString CleanKey = NormalizeMaterialKey(MaterialName);
    if (CleanKey.IsEmpty())
    {
        return;
    }
    auto AppendFromKey = [&](const FString& Candidate) -> bool
    {
        if (const TSet<FName>* Found = GlobalTagsByMaterial.Find(FName(*Candidate)))
        {
            for (const FName& TagName : *Found)
            {
                OutTags.AddUnique(TagName.ToString());
            }
            return true;
        }
        return false;
    };
    if (AppendFromKey(CleanKey))
    {
        return;
    }
    int32 LastUnderscore = INDEX_NONE;
    if (CleanKey.FindLastChar(TEXT('_'), LastUnderscore) && LastUnderscore > 0 && LastUnderscore + 1 < CleanKey.Len())
    {
        bool bAllDigits = true;
        for (int32 i = LastUnderscore + 1; i < CleanKey.Len(); ++i)
        {
            if (!FChar::IsDigit(CleanKey[i])) { bAllDigits = false; break; }
        }
        if (bAllDigits)
        {
            AppendFromKey(CleanKey.Left(LastUnderscore));
        }
    }
}

void UV3DTagSubsystem::PruneStaleComponents()
{
    bool bChanged = false;
    for (auto It = TagsByComponent.CreateIterator(); It; ++It)
    {
        if (!It.Key().IsValid())
        {
            for (const FName& TagName : It.Value())
            {
                if (TSet<TWeakObjectPtr<UPrimitiveComponent>>* Set = ComponentsByTag.Find(TagName))
                {
                    Set->Remove(It.Key());
                    if (Set->IsEmpty())
                    {
                        ComponentsByTag.Remove(TagName);
                    }
                }
                bChanged = true;
            }
            It.RemoveCurrent();
        }
    }
    if (bChanged)
    {
        ++TaggedGeometryVersion;
    }
}

bool UV3DTagSubsystem::IsValidTag(const FString& Tag)
{
    const FString Trimmed = Tag.TrimStartAndEnd();
    const FTCHARToUTF8 Utf8(*Trimmed);
    return V3DRuntimeCustomNodes::IsValidTag(Utf8.Get(), static_cast<size_t>(Utf8.Length()));
}

void UV3DTagSubsystem::RegisterGlobalModelTag(uint32 ModelHandle, const FString& Tag)
{
    if (ModelHandle == 0 || !IsValidTag(Tag))
    {
        return;
    }
    const FName Name = NormalizeTag(Tag);
    GlobalTagsByModel.FindOrAdd(ModelHandle).Add(Name);
    ModelsByGlobalTag.FindOrAdd(Name).Add(ModelHandle);
}

void UV3DTagSubsystem::RegisterGlobalComponentTag(UPrimitiveComponent* Component, const FString& Tag)
{
    if (!IsValid(Component) || !IsValidTag(Tag))
    {
        return;
    }
    if (TagsByComponent.Num() >= 256 && (TagsByComponent.Num() & 63) == 0)
    {
        PruneStaleComponents();
    }
    const FName Name = NormalizeTag(Tag);
    const TWeakObjectPtr<UPrimitiveComponent> WeakComp(Component);
    bool bAlreadyPresent = false;
    TagsByComponent.FindOrAdd(WeakComp).Add(Name, &bAlreadyPresent);
    ComponentsByTag.FindOrAdd(Name).Add(WeakComp);
    if (!bAlreadyPresent)
    {
        ++TaggedGeometryVersion;
    }
}

void UV3DTagSubsystem::UnregisterComponent(UPrimitiveComponent* Component)
{
    if (!Component)
    {
        return;
    }
    const TWeakObjectPtr<UPrimitiveComponent> WeakComp(Component);
    if (TSet<FName>* CompTags = TagsByComponent.Find(WeakComp))
    {
        for (const FName& TagName : *CompTags)
        {
            if (TSet<TWeakObjectPtr<UPrimitiveComponent>>* Set = ComponentsByTag.Find(TagName))
            {
                Set->Remove(WeakComp);
                if (Set->IsEmpty())
                {
                    ComponentsByTag.Remove(TagName);
                }
            }
        }
        TagsByComponent.Remove(WeakComp);
        ++TaggedGeometryVersion;
    }
}

bool UV3DTagSubsystem::HasGlobalTag(uint32 ModelHandle, const FString& Tag) const
{
    const FName Name = NormalizeTag(Tag);
    if (ModelHandle == 0 || Name.IsNone())
    {
        return false;
    }
    const TSet<FName>* Tags = GlobalTagsByModel.Find(ModelHandle);
    return Tags != nullptr && Tags->Contains(Name);
}

TArray<FString> UV3DTagSubsystem::GetGlobalTags(uint32 ModelHandle) const
{
    TArray<FString> Result;
    if (const TSet<FName>* Tags = GlobalTagsByModel.Find(ModelHandle))
    {
        Result.Reserve(Tags->Num());
        for (const FName& Name : *Tags)
        {
            Result.Add(Name.ToString());
        }
        Result.Sort();
    }
    return Result;
}

TArray<uint32> UV3DTagSubsystem::FindModelsByGlobalTag(const FString& Tag) const
{
    TArray<uint32> Result;
    const FName Name = NormalizeTag(Tag);
    if (const TSet<uint32>* Handles = ModelsByGlobalTag.Find(Name))
    {
        Result.Reserve(Handles->Num());
        for (uint32 Handle : *Handles)
        {
            Result.Add(Handle);
        }
        Result.Sort();
    }
    return Result;
}

bool UV3DTagSubsystem::AddInstanceTag(uint32 ModelHandle, const FString& Tag)
{
    if (ModelHandle == 0 || !IsValidTag(Tag))
    {
        return false;
    }
    const FName Name = NormalizeTag(Tag);
    InstanceTagsByModel.FindOrAdd(ModelHandle).Add(Name);
    ModelsByInstanceTag.FindOrAdd(Name).Add(ModelHandle);
    return true;
}

bool UV3DTagSubsystem::RemoveInstanceTag(uint32 ModelHandle, const FString& Tag)
{
    const FName Name = NormalizeTag(Tag);
    if (ModelHandle == 0 || Name.IsNone())
    {
        return false;
    }
    bool bRemoved = false;
    if (TSet<FName>* Tags = InstanceTagsByModel.Find(ModelHandle))
    {
        bRemoved = Tags->Remove(Name) > 0;
        if (Tags->IsEmpty())
        {
            InstanceTagsByModel.Remove(ModelHandle);
        }
    }
    if (TSet<uint32>* Handles = ModelsByInstanceTag.Find(Name))
    {
        Handles->Remove(ModelHandle);
        if (Handles->IsEmpty())
        {
            ModelsByInstanceTag.Remove(Name);
        }
    }
    return bRemoved;
}

bool UV3DTagSubsystem::HasInstanceTag(uint32 ModelHandle, const FString& Tag) const
{
    const FName Name = NormalizeTag(Tag);
    if (ModelHandle == 0 || Name.IsNone())
    {
        return false;
    }
    const TSet<FName>* Tags = InstanceTagsByModel.Find(ModelHandle);
    return Tags != nullptr && Tags->Contains(Name);
}

TArray<FString> UV3DTagSubsystem::GetInstanceTags(uint32 ModelHandle) const
{
    TArray<FString> Result;
    if (const TSet<FName>* Tags = InstanceTagsByModel.Find(ModelHandle))
    {
        Result.Reserve(Tags->Num());
        for (const FName& Name : *Tags)
        {
            Result.Add(Name.ToString());
        }
        Result.Sort();
    }
    return Result;
}

TArray<uint32> UV3DTagSubsystem::FindModelsByInstanceTag(const FString& Tag) const
{
    TArray<uint32> Result;
    const FName Name = NormalizeTag(Tag);
    if (const TSet<uint32>* Handles = ModelsByInstanceTag.Find(Name))
    {
        Result.Reserve(Handles->Num());
        for (uint32 Handle : *Handles)
        {
            Result.Add(Handle);
        }
        Result.Sort();
    }
    return Result;
}

bool UV3DTagSubsystem::HasAnyTag(uint32 ModelHandle, const FString& Tag) const
{
    return HasGlobalTag(ModelHandle, Tag) || HasInstanceTag(ModelHandle, Tag);
}

TArray<uint32> UV3DTagSubsystem::FindModelsByTag(const FString& Tag) const
{
    TSet<uint32> Merged;
    const FName Name = NormalizeTag(Tag);
    if (const TSet<uint32>* GlobalHandles = ModelsByGlobalTag.Find(Name))
    {
        Merged.Append(*GlobalHandles);
    }
    if (const TSet<uint32>* InstHandles = ModelsByInstanceTag.Find(Name))
    {
        Merged.Append(*InstHandles);
    }
    TArray<uint32> Result = Merged.Array();
    Result.Sort();
    return Result;
}

void UV3DTagSubsystem::UnregisterModelHandle(uint32 ModelHandle)
{
    if (ModelHandle == 0)
    {
        return;
    }
    if (TSet<FName>* Tags = GlobalTagsByModel.Find(ModelHandle))
    {
        for (const FName& Name : *Tags)
        {
            if (TSet<uint32>* Handles = ModelsByGlobalTag.Find(Name))
            {
                Handles->Remove(ModelHandle);
                if (Handles->IsEmpty())
                {
                    ModelsByGlobalTag.Remove(Name);
                }
            }
        }
        GlobalTagsByModel.Remove(ModelHandle);
    }
    if (TSet<FName>* Tags = InstanceTagsByModel.Find(ModelHandle))
    {
        for (const FName& Name : *Tags)
        {
            if (TSet<uint32>* Handles = ModelsByInstanceTag.Find(Name))
            {
                Handles->Remove(ModelHandle);
                if (Handles->IsEmpty())
                {
                    ModelsByInstanceTag.Remove(Name);
                }
            }
        }
        InstanceTagsByModel.Remove(ModelHandle);
    }
}

void UV3DTagSubsystem::GetComponentsWithTag(const FString& Tag, TArray<UPrimitiveComponent*>& OutComponents) const
{
    OutComponents.Reset();
    const FName Name = NormalizeTag(Tag);
    const TSet<TWeakObjectPtr<UPrimitiveComponent>>* Set = ComponentsByTag.Find(Name);
    if (!Set)
    {
        return;
    }
    OutComponents.Reserve(Set->Num());
    for (const TWeakObjectPtr<UPrimitiveComponent>& WeakComp : *Set)
    {
        if (UPrimitiveComponent* Comp = WeakComp.Get())
        {
            if (IsValid(Comp))
            {
                OutComponents.Add(Comp);
            }
        }
    }
}

bool UV3DTagSubsystem::IsComponentTagged(const UPrimitiveComponent* Component, const FString& Tag) const
{
    if (!Component)
    {
        return false;
    }
    const FName Name = NormalizeTag(Tag);
    const TWeakObjectPtr<UPrimitiveComponent> WeakComp(const_cast<UPrimitiveComponent*>(Component));
    const TSet<FName>* Tags = TagsByComponent.Find(WeakComp);
    return Tags != nullptr && Tags->Contains(Name);
}

void UV3DTagSubsystem::GetComponentTags(const UPrimitiveComponent* Component, TArray<FString>& OutTags) const
{
    if (!Component)
    {
        return;
    }
    const TWeakObjectPtr<UPrimitiveComponent> WeakComp(const_cast<UPrimitiveComponent*>(Component));
    if (const TSet<FName>* Tags = TagsByComponent.Find(WeakComp))
    {
        for (const FName& TagName : *Tags)
        {
            OutTags.AddUnique(TagName.ToString());
        }
    }
}
