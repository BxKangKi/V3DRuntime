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
    Super::Deinitialize();
}

FName UV3DTagSubsystem::NormalizeTag(const FString& Tag)
{
    const FStringView Trimmed = FStringView(Tag).TrimStartAndEnd();
    return Trimmed.IsEmpty() ? NAME_None : FName(Trimmed);
}

void UV3DTagSubsystem::PruneStaleComponents()
{
    static const FName RoadTagName(TEXT("#road"));
    bool bRoadChanged = false;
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
                if (TagName == RoadTagName)
                {
                    bRoadChanged = true;
                }
            }
            It.RemoveCurrent();
        }
    }
    if (bRoadChanged)
    {
        ++RoadGeometryVersion;
    }
}

bool UV3DTagSubsystem::IsReservedTag(const FString& Tag)
{
    const FString Trimmed = Tag.TrimStartAndEnd();
    const FTCHARToUTF8 Utf8(*Trimmed);
    return V3DRuntimeCustomNodes::IsReservedTag(Utf8.Get(), static_cast<size_t>(Utf8.Length()));
}

bool UV3DTagSubsystem::IsValidTag(const FString& Tag)
{
    const FString Trimmed = Tag.TrimStartAndEnd();
    const FTCHARToUTF8 Utf8(*Trimmed);
    return V3DRuntimeCustomNodes::IsValidTag(Utf8.Get(), static_cast<size_t>(Utf8.Length()));
}

TArray<FString> UV3DTagSubsystem::GetReservedTags()
{
    TArray<FString> Result;
    const size_t Count = V3DRuntimeCustomNodes::ReservedTagCount();
    Result.Reserve(static_cast<int32>(Count));
    for (size_t i = 0; i < Count; ++i)
    {
        if (const char* Tag = V3DRuntimeCustomNodes::ReservedTagAt(i))
        {
            Result.Add(UTF8_TO_TCHAR(Tag));
        }
    }
    return Result;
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
    static const FName RoadTagName(TEXT("#road"));
    const FName Name = NormalizeTag(Tag);
    const TWeakObjectPtr<UPrimitiveComponent> WeakComp(Component);
    TagsByComponent.FindOrAdd(WeakComp).Add(Name);
    ComponentsByTag.FindOrAdd(Name).Add(WeakComp);
    if (Name == RoadTagName)
    {
        ++RoadGeometryVersion;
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
            static const FName RoadTagName(TEXT("#road"));
            if (TagName == RoadTagName)
            {
                ++RoadGeometryVersion;
            }
        }
        TagsByComponent.Remove(WeakComp);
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
