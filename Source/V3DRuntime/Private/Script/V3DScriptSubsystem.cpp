// Copyright © 2026 BxKangKi. Licensed under the MIT License.

#include "Script/V3DScriptSubsystem.h"
#include "Async/ParallelFor.h"
#include "GameFramework/Character.h"
#include "GameFramework/CharacterMovementComponent.h"
#include "Kismet/GameplayStatics.h"
#include "System/StringHelper.h"
#include "Script/V3DScriptComponent.h"
#include "System/StringHelper.h"
#include "V3DRuntimeServices.h"

#include "Animation/AnimSequenceBase.h"
#include "CollisionQueryParams.h"
#include "Components/MeshComponent.h"
#include "Components/PrimitiveComponent.h"
#include "Components/SkeletalMeshComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/Engine.h"
#include "Engine/HitResult.h"
#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshActor.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "GameFramework/Actor.h"
#include "GameFramework/Character.h"
#include "GameFramework/CharacterMovementComponent.h"
#include "GameFramework/Pawn.h"
#include "GameFramework/PlayerController.h"
#include "InputCoreTypes.h"
#include "Kismet/GameplayStatics.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Materials/MaterialInterface.h"
#include "Sound/SoundBase.h"
#include "Stats/Stats.h"
#include "System/V3DRuntimeSafety.h"

DEFINE_LOG_CATEGORY_STATIC(LogV3DScript, Log, All);

namespace V3DScriptDetail
{


    FORCEINLINE FVector ClampSafeScale(const FVector& Scale)
    {
        return FVector(
            FMath::Clamp<FVector::FReal>(Scale.X, static_cast<FVector::FReal>(0.001), static_cast<FVector::FReal>(10000.0)),
            FMath::Clamp<FVector::FReal>(Scale.Y, static_cast<FVector::FReal>(0.001), static_cast<FVector::FReal>(10000.0)),
            FMath::Clamp<FVector::FReal>(Scale.Z, static_cast<FVector::FReal>(0.001), static_cast<FVector::FReal>(10000.0)));
    }

    UStaticMesh* ResolveStaticMeshAsset(const FString& AssetRef)
    {
        const FString Path = AssetRef.TrimStartAndEnd();
        if (Path.IsEmpty())
        {
            return nullptr;
        }
        return LoadObject<UStaticMesh>(nullptr, *Path);
    }

    FString NormalizeName(const FString& In)
    {
        FString Out = In.TrimStartAndEnd();
        Out.RemoveFromEnd(TEXT(".glb"), ESearchCase::IgnoreCase);
        Out.RemoveFromEnd(TEXT(".gltf"), ESearchCase::IgnoreCase);
        Out.RemoveFromEnd(TEXT(".v3d"), ESearchCase::IgnoreCase);
        return Out.ToLower();
    }

    UPrimitiveComponent* FindPhysicsPrimitive(AActor* Actor)
    {
        if (!IsValid(Actor)) return nullptr;
        if (UPrimitiveComponent* RootPrim = Cast<UPrimitiveComponent>(Actor->GetRootComponent()); IsValid(RootPrim))
        {
            return RootPrim;
        }
        return Actor->FindComponentByClass<UPrimitiveComponent>();
    }
}

FString UV3DScriptSubsystem::MakeModelLookupKey(const FString& GlbName, const FString& MeshName)
{
    return V3DScriptDetail::NormalizeName(GlbName) + TEXT("|") + MeshName.TrimStartAndEnd().ToLower();
}

void UV3DScriptSubsystem::Deinitialize()
{
    TArray<TWeakObjectPtr<AActor>> ToDestroy;
    SpawnedActors.GenerateValueArray(ToDestroy);
    for (const TPair<uint32, FModelHandleEntry>& Pair : ModelHandles)
    {
        if (Pair.Value.bOwnedSpawn && Pair.Value.Actor.IsValid())
        {
            ToDestroy.AddUnique(Pair.Value.Actor);
        }
    }

    SpawnedActors.Empty();
    RegisteredTargets.Empty();
    RegisteredModels.Empty();
    ModelLookupCache.Empty();
    ModelHandles.Empty();
    PrototypeInstances.Empty();
    NextModelHandle = 1;
    CachedMIDs.Empty();
    RegisteredComponents.Empty();
    WorldScripts.Empty();
    CachedTickKeys.Empty();
    TickKeysScratch.Empty();
    bTickKeysDirty = true;
    bAnyWorldScriptTicks = false;
    ClearAllGameState();

    for (const TWeakObjectPtr<AActor>& WeakActor : ToDestroy)
    {
        if (AActor* Actor = WeakActor.Get())
        {
            if (IsValid(Actor) && !Actor->IsActorBeingDestroyed())
            {
                Actor->Destroy();
            }
        }
    }
    Super::Deinitialize();
}

void UV3DScriptSubsystem::RefreshTickState()
{
    bAnyWorldScriptTicks = false;
    for (const TPair<FName, TUniquePtr<FWorldScriptEntry>>& Pair : WorldScripts)
    {
        if (Pair.Value.IsValid())
        {
            Pair.Value->bHasTick = Pair.Value->VM.HasTickHandlers();
            if (Pair.Value->bHasTick)
            {
                bAnyWorldScriptTicks = true;
            }
        }
    }
}

void UV3DScriptSubsystem::Tick(float DeltaTime)
{
    LastDeltaTime = static_cast<double>(DeltaTime);
    if (++PruneFrameCounter >= 120)
    {
        PruneFrameCounter = 0;
        PruneStaleEntries();
    }
    if (!bAnyWorldScriptTicks || WorldScripts.Num() == 0) return;

    if (bTickKeysDirty)
    {
        CachedTickKeys.Reset();
        WorldScripts.GetKeys(CachedTickKeys);
        bTickKeysDirty = false;
    }

    TickKeysScratch = CachedTickKeys;
    bool bAnyStillActive = false;
    for (const FName Key : TickKeysScratch)
    {
        TUniquePtr<FWorldScriptEntry>* Found = WorldScripts.Find(Key);
        if (!Found || !Found->IsValid()) continue;
        FWorldScriptEntry* Entry = Found->Get();
        if (!Entry->bHasTick) continue;

        FString Error;
        if (!Entry->VM.InvokeTick(DeltaTime, Entry->MaxStepsPerTick, Error))
        {
            UE_LOG(LogV3DScript, Warning, TEXT("Lua world script '%s' tick error: %s"),
                *Key.ToString(), *Error);
        }

        // Re-fetch in case script unloaded itself during tick.
        Found = WorldScripts.Find(Key);
        if (!Found || !Found->IsValid()) continue;
        Entry = Found->Get();

        Entry->bHasTick = Entry->VM.HasTickHandlers();
        if (Entry->bHasTick)
        {
            bAnyStillActive = true;
        }
    }
    bAnyWorldScriptTicks = bAnyStillActive;
}

TStatId UV3DScriptSubsystem::GetStatId() const
{
    RETURN_QUICK_DECLARE_CYCLE_STAT(UV3DScriptSubsystem, STATGROUP_Tickables);
}

bool UV3DScriptSubsystem::IsTickable() const
{
    return !IsTemplate() && bAnyWorldScriptTicks && WorldScripts.Num() > 0;
}

void UV3DScriptSubsystem::RegisterModelActor(const FString& GlbName, const FString& MeshName, AActor* Actor)
{
    if (GlbName.IsEmpty() || !IsValid(Actor)) return;
    const FString Key = MakeModelLookupKey(GlbName, MeshName);
    RegisteredModels.Add(Key, Actor);
    ModelLookupCache.Remove(Key);
}

void UV3DScriptSubsystem::UnregisterModelActor(const FString& GlbName, const FString& MeshName)
{
    const FString Key = MakeModelLookupKey(GlbName, MeshName);
    RegisteredModels.Remove(Key);
    ModelLookupCache.Remove(Key);
}

void UV3DScriptSubsystem::UnregisterActor(AActor* Actor)
{
    if (!Actor) return;

    for (auto It = RegisteredModels.CreateIterator(); It; ++It)
    {
        if (!It.Value().IsValid() || It.Value().Get() == Actor)
        {
            ModelLookupCache.Remove(It.Key());
            It.RemoveCurrent();
        }
    }
    for (auto It = RegisteredTargets.CreateIterator(); It; ++It)
    {
        if (!It.Value().IsValid() || It.Value().Get() == Actor)
        {
            It.RemoveCurrent();
        }
    }
    for (auto It = SpawnedActors.CreateIterator(); It; ++It)
    {
        if (!It.Value().IsValid() || It.Value().Get() == Actor)
        {
            It.RemoveCurrent();
        }
    }

    TArray<uint32, TInlineAllocator<16>> StaleHandles;
    for (const TPair<uint32, FModelHandleEntry>& Pair : ModelHandles)
    {
        if (!Pair.Value.Actor.IsValid() || Pair.Value.Actor.Get() == Actor)
        {
            StaleHandles.Add(Pair.Key);
        }
    }
    for (const uint32 Handle : StaleHandles)
    {
        if (const FModelHandleEntry* Entry = ModelHandles.Find(Handle))
        {
            if (TArray<uint32>* Group = PrototypeInstances.Find(Entry->PrototypeHandle))
            {
                Group->RemoveSwap(Handle);
                if (Group->IsEmpty())
                {
                    PrototypeInstances.Remove(Entry->PrototypeHandle);
                }
            }
            if (Entry->bIsPrototype)
            {
                ModelLookupCache.Remove(MakeModelLookupKey(Entry->GlbName, Entry->MeshName));
            }
        }
        ModelHandles.Remove(Handle);
    }
    PruneStaleEntries();
}

void UV3DScriptSubsystem::RegisterTarget(FName TargetName, AActor* Actor)
{
    if (TargetName.IsNone() || !IsValid(Actor)) return;
    RegisteredTargets.Add(TargetName, Actor);
}

void UV3DScriptSubsystem::UnregisterTarget(FName TargetName)
{
    RegisteredTargets.Remove(TargetName);
}

AActor* UV3DScriptSubsystem::ResolveTarget(const FString& TargetName, AActor* SelfActor) const
{
    if (TargetName.IsEmpty() || TargetName.Equals(TEXT("self"), ESearchCase::IgnoreCase))
    {
        return IsValid(SelfActor) ? SelfActor : nullptr;
    }
    if (TargetName.Equals(TEXT("player"), ESearchCase::IgnoreCase))
    {
        UWorld* World = GetWorld();
        return World ? UGameplayStatics::GetPlayerPawn(World, 0) : nullptr;
    }

    const FName Key(*TargetName);
    if (const TWeakObjectPtr<AActor>* Found = SpawnedActors.Find(Key))
    {
        if (AActor* Actor = Found->Get(); IsValid(Actor)) return Actor;
    }
    if (const TWeakObjectPtr<AActor>* Found = RegisteredTargets.Find(Key))
    {
        if (AActor* Actor = Found->Get(); IsValid(Actor)) return Actor;
    }
    return nullptr;
}

uint32 UV3DScriptSubsystem::FindOrCreateModelHandle(const FString& GlbName, const FString& MeshName)
{
    const FString Key = MakeModelLookupKey(GlbName, MeshName);
    if (const uint32* CachedHandle = ModelLookupCache.Find(Key))
    {
        if (DoesModelHandleExist(*CachedHandle))
        {
            return *CachedHandle;
        }
        ModelLookupCache.Remove(Key);
    }

    AActor* FoundActor = nullptr;
    if (const TWeakObjectPtr<AActor>* Reg = RegisteredModels.Find(Key))
    {
        FoundActor = Reg->Get();
    }

    UWorld* World = GetWorld();
    if (!IsValid(FoundActor) && World && FV3DRuntimeServices::FindModelActor)
    {
        FoundActor = FV3DRuntimeServices::FindModelActor(World, GlbName, MeshName);
    }

    if (!IsValid(FoundActor))
    {
        FoundActor = ResolveTarget(MeshName, nullptr);
    }

    if (!IsValid(FoundActor) && World)
    {
        const FString GlbNorm = V3DScriptDetail::NormalizeName(GlbName);
        const FString MeshNorm = MeshName.TrimStartAndEnd().ToLower();
        for (TActorIterator<AActor> It(World); It; ++It)
        {
            AActor* Candidate = *It;
            if (!IsValid(Candidate)) continue;
            const FString ActorName = Candidate->GetName().ToLower();
            const bool bMeshMatch = MeshNorm.IsEmpty() || ActorName.Contains(MeshNorm)
                || Candidate->ActorHasTag(FName(*MeshName));
            const bool bGlbMatch = GlbNorm.IsEmpty() || ActorName.Contains(GlbNorm)
                || Candidate->ActorHasTag(FName(*GlbName));
            if (bMeshMatch && bGlbMatch)
            {
                FoundActor = Candidate;
                break;
            }
        }
    }

    if (!IsValid(FoundActor)) return 0;

    if (NextModelHandle == 0) NextModelHandle = 1;
    while (ModelHandles.Contains(NextModelHandle))
    {
        if (++NextModelHandle == 0) NextModelHandle = 1;
    }
    const uint32 Handle = NextModelHandle++;

    FModelHandleEntry Entry;
    Entry.Actor = FoundActor;
    Entry.PrototypeHandle = Handle;
    Entry.GlbName = GlbName;
    Entry.MeshName = MeshName;
    Entry.bIsPrototype = true;
    Entry.bOwnedSpawn = false;

    ModelHandles.Add(Handle, MoveTemp(Entry));
    PrototypeInstances.FindOrAdd(Handle).AddUnique(Handle);
    ModelLookupCache.Add(Key, Handle);
    return Handle;
}

uint32 UV3DScriptSubsystem::FindModelHandleForActor(const AActor* Actor) const
{
    if (!IsValid(Actor)) return 0;
    for (const TPair<uint32, FModelHandleEntry>& Pair : ModelHandles)
    {
        if (Pair.Value.Actor.Get() == Actor)
        {
            return Pair.Key;
        }
    }
    return 0;
}

uint32 UV3DScriptSubsystem::SpawnModelInstance(uint32 PrototypeHandle, const FVector& Position,
                                               const FVector& PitchYawRollDeg, const FVector& Scale)
{
    UWorld* World = GetWorld();
    if (!World || !FV3DRuntimeSafety::IsFiniteVector(Position)
        || !FV3DRuntimeSafety::IsFiniteVector(PitchYawRollDeg) || !FV3DRuntimeSafety::IsFiniteVector(Scale))
    {
        return 0;
    }

    const FModelHandleEntry* ProtoEntry = ModelHandles.Find(PrototypeHandle);
    if (!ProtoEntry) return 0;
    const uint32 RootProtoHandle = ProtoEntry->PrototypeHandle;
    const FModelHandleEntry* RootEntry = ModelHandles.Find(RootProtoHandle);
    if (!RootEntry) return 0;
    AActor* ProtoActor = RootEntry->Actor.Get();
    if (!IsValid(ProtoActor)) return 0;

    const FString ProtoGlbName = RootEntry->GlbName;
    const FString ProtoMeshName = RootEntry->MeshName;
    const FTransform SpawnXform(FRotator(PitchYawRollDeg.X, PitchYawRollDeg.Y, PitchYawRollDeg.Z),
                                Position, V3DScriptDetail::ClampSafeScale(Scale));

    AActor* InstanceActor = nullptr;
    if (FV3DRuntimeServices::SpawnAssetActor)
    {
        const FString AssetKey = ProtoMeshName.IsEmpty()
            ? ProtoGlbName
            : FString::Printf(TEXT("%s:%s"), *ProtoGlbName, *ProtoMeshName);
        InstanceActor = FV3DRuntimeServices::SpawnAssetActor(World, AssetKey, SpawnXform);
    }

    if (!IsValid(InstanceActor))
    {
        FActorSpawnParameters Params;
        Params.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
        AStaticMeshActor* MeshActor = World->SpawnActor<AStaticMeshActor>(AStaticMeshActor::StaticClass(), SpawnXform, Params);
        if (!IsValid(MeshActor)) return 0;

        if (UStaticMeshComponent* DstMeshComp = MeshActor->GetStaticMeshComponent())
        {
            DstMeshComp->SetMobility(EComponentMobility::Movable);
            if (const UStaticMeshComponent* SrcStatic = ProtoActor->FindComponentByClass<UStaticMeshComponent>())
            {
                if (UStaticMesh* SrcMesh = SrcStatic->GetStaticMesh())
                {
                    DstMeshComp->SetStaticMesh(SrcMesh);
                }
                for (int32 Slot = 0; Slot < SrcStatic->GetNumMaterials(); ++Slot)
                {
                    if (UMaterialInterface* Mat = SrcStatic->GetMaterial(Slot))
                    {
                        DstMeshComp->SetMaterial(Slot, Mat);
                    }
                }
            }
            else if (UStaticMesh* FallbackMesh = V3DScriptDetail::ResolveStaticMeshAsset(ProtoMeshName))
            {
                DstMeshComp->SetStaticMesh(FallbackMesh);
            }
        }
        InstanceActor = MeshActor;
    }

    if (IsValid(ProtoActor))
    {
        InstanceActor->SetActorHiddenInGame(ProtoActor->IsHidden());
        InstanceActor->SetActorEnableCollision(ProtoActor->GetActorEnableCollision());
    }

    if (NextModelHandle == 0) NextModelHandle = 1;
    while (ModelHandles.Contains(NextModelHandle))
    {
        if (++NextModelHandle == 0) NextModelHandle = 1;
    }
    const uint32 NewHandle = NextModelHandle++;

    FModelHandleEntry NewEntry;
    NewEntry.Actor = InstanceActor;
    NewEntry.PrototypeHandle = RootProtoHandle;
    NewEntry.GlbName = ProtoGlbName;
    NewEntry.MeshName = ProtoMeshName;
    NewEntry.bIsPrototype = false;
    NewEntry.bOwnedSpawn = true;

    ModelHandles.Add(NewHandle, MoveTemp(NewEntry));
    PrototypeInstances.FindOrAdd(RootProtoHandle).AddUnique(NewHandle);
    return NewHandle;
}

AActor* UV3DScriptSubsystem::ResolveModelHandle(uint32 ModelHandle) const
{
    if (ModelHandle == 0) return nullptr;
    const FModelHandleEntry* Entry = ModelHandles.Find(ModelHandle);
    if (!Entry) return nullptr;
    AActor* Actor = Entry->Actor.Get();
    return (IsValid(Actor) && !Actor->IsActorBeingDestroyed()) ? Actor : nullptr;
}

bool UV3DScriptSubsystem::DestroyModelHandle(uint32 ModelHandle)
{
    if (IsSystemModelHandle(ModelHandle)) return false;
    FModelHandleEntry* Entry = ModelHandles.Find(ModelHandle);
    if (!Entry) return false;
    AActor* Actor = Entry->Actor.Get();
    const uint32 RootProto = Entry->PrototypeHandle;

    if (TArray<uint32>* Group = PrototypeInstances.Find(RootProto))
    {
        Group->RemoveSwap(ModelHandle);
    }
    if (Entry->bIsPrototype)
    {
        ModelLookupCache.Remove(MakeModelLookupKey(Entry->GlbName, Entry->MeshName));
    }
    ModelHandles.Remove(ModelHandle);
    PruneStaleEntries();

    if (IsValid(Actor) && !Actor->IsActorBeingDestroyed())
    {
        return Actor->Destroy();
    }
    return true;
}

bool UV3DScriptSubsystem::DoesModelHandleExist(uint32 ModelHandle) const
{
    return IsSystemModelHandle(ModelHandle) || ResolveModelHandle(ModelHandle) != nullptr;
}

void UV3DScriptSubsystem::CollectGroupActors(uint32 ModelHandle, TArray<AActor*>& OutActors) const
{
    OutActors.Reset();
    const FModelHandleEntry* Entry = ModelHandles.Find(ModelHandle);
    if (!Entry) return;
    if (const TArray<uint32>* Group = PrototypeInstances.Find(Entry->PrototypeHandle))
    {
        OutActors.Reserve(Group->Num());
        for (const uint32 H : *Group)
        {
            if (AActor* Actor = ResolveModelHandle(H))
            {
                OutActors.AddUnique(Actor);
            }
        }
    }
    else if (AActor* Actor = ResolveModelHandle(ModelHandle))
    {
        OutActors.Add(Actor);
    }
}

bool UV3DScriptSubsystem::LoadWorldScriptSource(FName ScriptId, const FString& Source, FString& OutError)
{
    OutError.Reset();
    if (ScriptId.IsNone())
    {
        OutError = TEXT("ScriptId cannot be empty.");
        return false;
    }

    RegisterScriptModuleSource(ScriptId.ToString(), Source);

    auto Entry = MakeUnique<FWorldScriptEntry>();
    if (!Entry->VM.LoadSource(this, nullptr, ScriptId.ToString(), Source, Entry->MaxStepsPerTick, OutError))
    {
        return false;
    }

    // Safely invoke Destroy on any previously loaded script with the same ID.
    if (TUniquePtr<FWorldScriptEntry>* Prev = WorldScripts.Find(ScriptId); Prev && Prev->IsValid())
    {
        FString DestroyErr;
        (*Prev)->VM.InvokeDestroy((*Prev)->MaxStepsPerTick, DestroyErr);
    }

    WorldScripts.Add(ScriptId, MoveTemp(Entry));
    bTickKeysDirty = true;

    FString StartError;
    if (TUniquePtr<FWorldScriptEntry>* Active = WorldScripts.Find(ScriptId); Active && Active->IsValid())
    {
        if (!(*Active)->VM.InvokeStart((*Active)->MaxStepsPerTick, StartError))
        {
            UE_LOG(LogV3DScript, Warning, TEXT("Lua world script '%s' start error: %s"),
                *ScriptId.ToString(), *StartError);
        }
    }

    RefreshTickState();
    return true;
}

bool UV3DScriptSubsystem::LoadWorldScriptBinary(FName ScriptId, const TArray<uint8>& BinaryBytes, FString& OutError)
{
    OutError.Reset();
    if (ScriptId.IsNone() || BinaryBytes.IsEmpty())
    {
        OutError = TEXT("Invalid ScriptId or empty Lua binary.");
        return false;
    }

    RegisterScriptModuleBinary(ScriptId.ToString(), BinaryBytes);

    auto Entry = MakeUnique<FWorldScriptEntry>();
    if (!Entry->VM.LoadBinary(this, nullptr, ScriptId.ToString(), BinaryBytes, Entry->MaxStepsPerTick, OutError))
    {
        return false;
    }

    if (TUniquePtr<FWorldScriptEntry>* Prev = WorldScripts.Find(ScriptId); Prev && Prev->IsValid())
    {
        FString DestroyErr;
        (*Prev)->VM.InvokeDestroy((*Prev)->MaxStepsPerTick, DestroyErr);
    }

    WorldScripts.Add(ScriptId, MoveTemp(Entry));
    bTickKeysDirty = true;

    FString StartError;
    if (TUniquePtr<FWorldScriptEntry>* Active = WorldScripts.Find(ScriptId); Active && Active->IsValid())
    {
        if (!(*Active)->VM.InvokeStart((*Active)->MaxStepsPerTick, StartError))
        {
            UE_LOG(LogV3DScript, Warning, TEXT("Lua world script '%s' start error: %s"),
                *ScriptId.ToString(), *StartError);
        }
    }

    RefreshTickState();
    return true;
}

void UV3DScriptSubsystem::UnloadWorldScript(FName ScriptId)
{
    if (TUniquePtr<FWorldScriptEntry>* Entry = WorldScripts.Find(ScriptId); Entry && Entry->IsValid())
    {
        FString DestroyErr;
        (*Entry)->VM.InvokeDestroy((*Entry)->MaxStepsPerTick, DestroyErr);
    }
    WorldScripts.Remove(ScriptId);
    bTickKeysDirty = true;
    RefreshTickState();
}

void UV3DScriptSubsystem::UnloadAllWorldScripts()
{
    TArray<FName> Keys;
    WorldScripts.GetKeys(Keys);
    for (const FName Key : Keys)
    {
        if (TUniquePtr<FWorldScriptEntry>* Entry = WorldScripts.Find(Key); Entry && Entry->IsValid())
        {
            FString DestroyErr;
            (*Entry)->VM.InvokeDestroy((*Entry)->MaxStepsPerTick, DestroyErr);
        }
    }
    WorldScripts.Reset();
    CachedTickKeys.Reset();
    bTickKeysDirty = true;
    bAnyWorldScriptTicks = false;
    ClearAllGameState();
    PlayerStatusValues.Reset();
}

bool UV3DScriptSubsystem::ExecuteExposedLuaFunction(
    const FString& FunctionName,
    const TArray<FString>& Args,
    FString& OutResult,
    FString& OutError)
{
    OutResult.Reset();
    OutError.Reset();
    const FString CleanName = FunctionName.TrimStartAndEnd();
    if (CleanName.IsEmpty())
    {
        OutError = TEXT("Function name cannot be empty.");
        return false;
    }

    // 1. Search world scripts first
    TArray<FName> Keys;
    WorldScripts.GetKeys(Keys);
    Keys.Sort(FNameLexicalLess());
    for (const FName Key : Keys)
    {
        TUniquePtr<FWorldScriptEntry>* Found = WorldScripts.Find(Key);
        if (!Found || !Found->IsValid()) continue;
        if ((*Found)->VM.HasExposedFunction(CleanName))
        {
            const bool bOk = (*Found)->VM.InvokeExposedFunction(CleanName, Args, (*Found)->MaxStepsPerTick, OutResult, OutError);
            RefreshTickState();
            return bOk;
        }
    }

    // 2. Search registered actor script components
    TArray<TWeakObjectPtr<UV3DScriptComponent>> Snapshot = RegisteredComponents;
    for (const TWeakObjectPtr<UV3DScriptComponent>& WeakComp : Snapshot)
    {
        if (UV3DScriptComponent* Comp = WeakComp.Get(); IsValid(Comp) && Comp->HasExposedFunction(CleanName))
        {
            return Comp->InvokeExposedFunction(CleanName, Args, OutResult, OutError);
        }
    }

    OutError = FString::Printf(TEXT("Exposed Lua function '%s' was not found in loaded scripts."), *CleanName);
    return false;
}

TArray<FString> UV3DScriptSubsystem::GetExposedLuaFunctionNames() const
{
    TArray<FString> Names;
    for (const auto& Pair : WorldScripts)
    {
        if (Pair.Value.IsValid())
        {
            Pair.Value->VM.CollectExposedFunctionNames(Names);
        }
    }
    for (const TWeakObjectPtr<UV3DScriptComponent>& WeakComp : RegisteredComponents)
    {
        if (const UV3DScriptComponent* Comp = WeakComp.Get(); IsValid(Comp))
        {
            Comp->CollectExposedFunctionNames(Names);
        }
    }
    Names.Sort();
    return Names;
}

bool UV3DScriptSubsystem::BroadcastChatMessage(const FString& Message)
{
    if (Message.IsEmpty()) return false;
    if (OnChatMessage.IsBound())
    {
        OnChatMessage.Broadcast(Message);
        return true;
    }
    UE_LOG(LogV3DScript, Log, TEXT("[Chat] %s"), *Message);
    return ShowHudMessage(Message, 4.0f);
}

void UV3DScriptSubsystem::DispatchEvent(FName EventName)
{
    if (EventName.IsNone() || EventDispatchDepth >= MaxEventDispatchDepth) return;

    ++EventDispatchDepth;
    const FString EventStr = EventName.ToString();

    TArray<FName> Keys;
    WorldScripts.GetKeys(Keys);
    for (const FName Key : Keys)
    {
        TUniquePtr<FWorldScriptEntry>* Found = WorldScripts.Find(Key);
        if (!Found || !Found->IsValid()) continue;
        FString Error;
        (*Found)->VM.InvokeEvent(EventStr, (*Found)->MaxStepsPerTick, Error);
    }

    TArray<TWeakObjectPtr<UV3DScriptComponent>> Snapshot = RegisteredComponents;
    for (const TWeakObjectPtr<UV3DScriptComponent>& WeakComp : Snapshot)
    {
        if (UV3DScriptComponent* Comp = WeakComp.Get(); IsValid(Comp))
        {
            Comp->TriggerCustomEvent(EventName);
        }
    }

    RefreshTickState();
    --EventDispatchDepth;
}

bool UV3DScriptSubsystem::TriggerInteractOnActor(AActor* TargetActor, AActor* /*InstigatorActor*/)
{
    if (!IsValid(TargetActor)) return false;

    bool bHandled = false;
    if (UV3DScriptComponent* Comp = TargetActor->FindComponentByClass<UV3DScriptComponent>(); IsValid(Comp))
    {
        if (Comp->TriggerInteract()) bHandled = true;
    }

    const uint32 Handle = FindModelHandleForActor(TargetActor);
    if (Handle != 0 && WorldScripts.Num() > 0)
    {
        TArray<FName> Keys;
        WorldScripts.GetKeys(Keys);
        for (const FName Key : Keys)
        {
            TUniquePtr<FWorldScriptEntry>* Found = WorldScripts.Find(Key);
            if (!Found || !Found->IsValid()) continue;
            FString Error;
            if ((*Found)->VM.InvokeInteract(Handle, (*Found)->MaxStepsPerTick, Error))
            {
                bHandled = true;
            }
            if (!Error.IsEmpty())
            {
                UE_LOG(LogV3DScript, Warning, TEXT("Lua world script '%s' interact error: %s"),
                    *Key.ToString(), *Error);
            }
        }
        RefreshTickState();
    }
    return bHandled;
}

bool UV3DScriptSubsystem::TriggerOverlapOnActor(AActor* TargetActor, AActor* OtherActor, bool bEnter)
{
    if (!IsValid(TargetActor)) return false;

    bool bHandled = false;
    if (UV3DScriptComponent* Comp = TargetActor->FindComponentByClass<UV3DScriptComponent>(); IsValid(Comp))
    {
        if (bEnter) bHandled |= Comp->TriggerEnter(OtherActor);
        else bHandled |= Comp->TriggerExit(OtherActor);
    }

    const uint32 Handle = FindModelHandleForActor(TargetActor);
    if (Handle != 0 && WorldScripts.Num() > 0)
    {
        TArray<FName> Keys;
        WorldScripts.GetKeys(Keys);
        for (const FName Key : Keys)
        {
            TUniquePtr<FWorldScriptEntry>* Found = WorldScripts.Find(Key);
            if (!Found || !Found->IsValid()) continue;
            FString Error;
            if ((*Found)->VM.InvokeOverlap(Handle, bEnter, (*Found)->MaxStepsPerTick, Error))
            {
                bHandled = true;
            }
        }
        RefreshTickState();
    }
    return bHandled;
}

void UV3DScriptSubsystem::RegisterScriptComponent(UV3DScriptComponent* Component)
{
    if (!IsValid(Component)) return;
    RegisteredComponents.AddUnique(Component);
}

void UV3DScriptSubsystem::UnregisterScriptComponent(UV3DScriptComponent* Component)
{
    RegisteredComponents.RemoveAllSwap([Component](const TWeakObjectPtr<UV3DScriptComponent>& Item)
    {
        return !Item.IsValid() || Item.Get() == Component;
    });
}

// ============================================================================
// Player & Actor Primitives
// ============================================================================

FVector UV3DScriptSubsystem::GetPlayerPosition() const
{
    UWorld* World = GetWorld();
    if (!World) return FVector::ZeroVector;
    if (APawn* Pawn = UGameplayStatics::GetPlayerPawn(World, 0); IsValid(Pawn))
    {
        return Pawn->GetActorLocation();
    }
    if (APlayerController* PC = UGameplayStatics::GetPlayerController(World, 0); IsValid(PC))
    {
        return PC->GetFocalLocation();
    }
    return FVector::ZeroVector;
}

FVector UV3DScriptSubsystem::GetPlayerRotationDeg() const
{
    UWorld* World = GetWorld();
    if (!World) return FVector::ZeroVector;
    if (APlayerController* PC = UGameplayStatics::GetPlayerController(World, 0); IsValid(PC))
    {
        const FRotator R = PC->GetControlRotation();
        return FVector(R.Pitch, R.Yaw, R.Roll);
    }
    if (APawn* Pawn = UGameplayStatics::GetPlayerPawn(World, 0); IsValid(Pawn))
    {
        const FRotator R = Pawn->GetActorRotation();
        return FVector(R.Pitch, R.Yaw, R.Roll);
    }
    return FVector::ZeroVector;
}

FVector UV3DScriptSubsystem::GetPlayerForward() const
{
    UWorld* World = GetWorld();
    if (!World) return FVector::ForwardVector;
    if (APlayerController* PC = UGameplayStatics::GetPlayerController(World, 0); IsValid(PC))
    {
        return PC->GetControlRotation().Vector();
    }
    if (APawn* Pawn = UGameplayStatics::GetPlayerPawn(World, 0); IsValid(Pawn))
    {
        return Pawn->GetActorForwardVector();
    }
    return FVector::ForwardVector;
}

FVector UV3DScriptSubsystem::GetPlayerVelocity() const
{
    UWorld* World = GetWorld();
    if (!World) return FVector::ZeroVector;
    if (APawn* Pawn = UGameplayStatics::GetPlayerPawn(World, 0); IsValid(Pawn))
    {
        return Pawn->GetVelocity();
    }
    return FVector::ZeroVector;
}

bool UV3DScriptSubsystem::SetPlayerPosition(const FVector& Position)
{
    UWorld* World = GetWorld();
    if (!World || !FV3DRuntimeSafety::IsFiniteVector(Position)) return false;
    if (APawn* Pawn = UGameplayStatics::GetPlayerPawn(World, 0); IsValid(Pawn))
    {
        return Pawn->SetActorLocation(Position, false, nullptr, ETeleportType::TeleportPhysics);
    }
    return false;
}

bool UV3DScriptSubsystem::SetPlayerRotationDeg(const FVector& PitchYawRollDeg)
{
    UWorld* World = GetWorld();
    if (!World || !FV3DRuntimeSafety::IsFiniteVector(PitchYawRollDeg)) return false;
    const FRotator Rot(PitchYawRollDeg.X, PitchYawRollDeg.Y, PitchYawRollDeg.Z);
    if (APlayerController* PC = UGameplayStatics::GetPlayerController(World, 0); IsValid(PC))
    {
        PC->SetControlRotation(Rot);
        if (APawn* Pawn = PC->GetPawn(); IsValid(Pawn))
        {
            Pawn->SetActorRotation(FRotator(0.0, Rot.Yaw, 0.0), ETeleportType::TeleportPhysics);
        }
        return true;
    }
    return false;
}

bool UV3DScriptSubsystem::AddPlayerImpulse(const FVector& Impulse)
{
    UWorld* World = GetWorld();
    if (!World || !FV3DRuntimeSafety::IsFiniteVector(Impulse)) return false;
    APawn* Pawn = UGameplayStatics::GetPlayerPawn(World, 0);
    if (!IsValid(Pawn)) return false;

    if (ACharacter* Char = Cast<ACharacter>(Pawn))
    {
        if (UCharacterMovementComponent* MoveComp = Char->GetCharacterMovement(); IsValid(MoveComp))
        {
            MoveComp->AddImpulse(Impulse, true);
            return true;
        }
    }
    return AddActorImpulse(Pawn, Impulse);
}

bool UV3DScriptSubsystem::SetActorPosition(AActor* Actor, const FVector& Position)
{
    if (!IsValid(Actor) || !FV3DRuntimeSafety::IsFiniteVector(Position)) return false;
    return Actor->SetActorLocation(Position, false, nullptr, ETeleportType::TeleportPhysics);
}

bool UV3DScriptSubsystem::MoveActor(AActor* Actor, const FVector& Delta)
{
    if (!IsValid(Actor) || !FV3DRuntimeSafety::IsFiniteVector(Delta)) return false;
    Actor->AddActorWorldOffset(Delta, false, nullptr, ETeleportType::TeleportPhysics);
    return true;
}

bool UV3DScriptSubsystem::SetActorRotationDeg(AActor* Actor, const FVector& PitchYawRollDeg)
{
    if (!IsValid(Actor) || !FV3DRuntimeSafety::IsFiniteVector(PitchYawRollDeg)) return false;
    const FRotator Rot(PitchYawRollDeg.X, PitchYawRollDeg.Y, PitchYawRollDeg.Z);
    return Actor->SetActorRotation(Rot, ETeleportType::TeleportPhysics);
}

bool UV3DScriptSubsystem::RotateActorDeg(AActor* Actor, const FVector& DeltaPitchYawRollDeg)
{
    if (!IsValid(Actor) || !FV3DRuntimeSafety::IsFiniteVector(DeltaPitchYawRollDeg)) return false;
    const FRotator DeltaRot(DeltaPitchYawRollDeg.X, DeltaPitchYawRollDeg.Y, DeltaPitchYawRollDeg.Z);
    Actor->AddActorWorldRotation(DeltaRot, false, nullptr, ETeleportType::TeleportPhysics);
    return true;
}

bool UV3DScriptSubsystem::SetActorScale(AActor* Actor, const FVector& Scale)
{
    if (!IsValid(Actor) || !FV3DRuntimeSafety::IsFiniteVector(Scale)) return false;
    Actor->SetActorScale3D(V3DScriptDetail::ClampSafeScale(Scale));
    return true;
}

bool UV3DScriptSubsystem::AddActorImpulse(AActor* Actor, const FVector& Impulse)
{
    if (!IsValid(Actor) || !FV3DRuntimeSafety::IsFiniteVector(Impulse)) return false;
    UPrimitiveComponent* Prim = V3DScriptDetail::FindPhysicsPrimitive(Actor);
    if (!IsValid(Prim) || !Prim->IsSimulatingPhysics()) return false;
    Prim->AddImpulse(Impulse, NAME_None, true);
    return true;
}

bool UV3DScriptSubsystem::SetActorPhysics(AActor* Actor, bool bEnabled)
{
    if (!IsValid(Actor)) return false;
    UPrimitiveComponent* Prim = V3DScriptDetail::FindPhysicsPrimitive(Actor);
    if (!IsValid(Prim)) return false;
    if (bEnabled && Prim->Mobility != EComponentMobility::Movable)
    {
        Prim->SetMobility(EComponentMobility::Movable);
    }
    Prim->SetSimulatePhysics(bEnabled);
    return true;
}

bool UV3DScriptSubsystem::SetActorVelocity(AActor* Actor, const FVector& Velocity)
{
    if (!IsValid(Actor) || !FV3DRuntimeSafety::IsFiniteVector(Velocity)) return false;
    UPrimitiveComponent* Prim = V3DScriptDetail::FindPhysicsPrimitive(Actor);
    if (!IsValid(Prim)) return false;
    Prim->SetPhysicsLinearVelocity(Velocity, false);
    return true;
}

FVector UV3DScriptSubsystem::GetActorVelocity(const AActor* Actor) const
{
    return IsValid(Actor) ? Actor->GetVelocity() : FVector::ZeroVector;
}

// ============================================================================
// Spatial Raycast, Input & Shared Game State
// ============================================================================

bool UV3DScriptSubsystem::PerformRaycast(const FVector& Origin, const FVector& Direction, double MaxDistance,
                                         FV3DScriptRaycastHit& OutHit) const
{
    OutHit = {};
    UWorld* World = GetWorld();
    if (!World || !FV3DRuntimeSafety::IsFiniteVector(Origin) || !FV3DRuntimeSafety::IsFiniteVector(Direction)
        || !FMath::IsFinite(MaxDistance) || MaxDistance <= 0.0)
    {
        return false;
    }

    const FVector SafeDir = Direction.GetSafeNormal();
    if (SafeDir.IsNearlyZero()) return false;

    const FVector End = Origin + SafeDir * static_cast<FVector::FReal>(FMath::Min(MaxDistance, 1000000.0));
    FCollisionQueryParams Params(SCENE_QUERY_STAT(V3DScriptRaycast), true);
    if (APawn* Pawn = UGameplayStatics::GetPlayerPawn(World, 0); IsValid(Pawn))
    {
        Params.AddIgnoredActor(Pawn);
    }

    FHitResult Hit;
    if (!World->LineTraceSingleByChannel(Hit, Origin, End, ECC_Visibility, Params))
    {
        return false;
    }

    OutHit.bHit = true;
    OutHit.Position = Hit.ImpactPoint;
    OutHit.Normal = Hit.ImpactNormal;
    OutHit.Distance = static_cast<double>(Hit.Distance);
    OutHit.ModelHandle = FindModelHandleForActor(Hit.GetActor());
    return true;
}

bool UV3DScriptSubsystem::IsKeyDown(const FString& KeyName) const
{
    UWorld* World = GetWorld();
    if (!World || KeyName.IsEmpty()) return false;
    if (FV3DRuntimeServices::IsKeyDown)
    {
        return FV3DRuntimeServices::IsKeyDown(World, KeyName);
    }
    if (const APlayerController* PC = UGameplayStatics::GetPlayerController(World, 0); IsValid(PC))
    {
        const FKey Key(*KeyName);
        return Key.IsValid() && PC->IsInputKeyDown(Key);
    }
    return false;
}

bool UV3DScriptSubsystem::IsKeyPressed(const FString& KeyName) const
{
    UWorld* World = GetWorld();
    if (!World || KeyName.IsEmpty()) return false;
    if (FV3DRuntimeServices::IsKeyPressed)
    {
        return FV3DRuntimeServices::IsKeyPressed(World, KeyName);
    }
    if (const APlayerController* PC = UGameplayStatics::GetPlayerController(World, 0); IsValid(PC))
    {
        const FKey Key(*KeyName);
        return Key.IsValid() && PC->WasInputKeyJustPressed(Key);
    }
    return false;
}

void UV3DScriptSubsystem::ClearAllGameState()
{
    StateNumbers.Reset();
    StateStrings.Reset();
    StateBools.Reset();
}

bool UV3DScriptSubsystem::SetStateNumber(const FString& Key, double Value)
{
    if (Key.IsEmpty() || !FMath::IsFinite(Value)) return false;
    StateNumbers.Add(Key, Value);
    return true;
}

bool UV3DScriptSubsystem::SetStateString(const FString& Key, const FString& Value)
{
    if (Key.IsEmpty()) return false;
    StateStrings.Add(Key, Value);
    return true;
}

bool UV3DScriptSubsystem::SetStateBool(const FString& Key, bool Value)
{
    if (Key.IsEmpty()) return false;
    StateBools.Add(Key, Value);
    return true;
}

double UV3DScriptSubsystem::GetStateNumber(const FString& Key, double DefaultValue) const
{
    if (const double* Found = StateNumbers.Find(Key)) return *Found;
    return DefaultValue;
}

FString UV3DScriptSubsystem::GetStateString(const FString& Key, const FString& DefaultValue) const
{
    if (const FString* Found = StateStrings.Find(Key)) return *Found;
    return DefaultValue;
}

bool UV3DScriptSubsystem::GetStateBool(const FString& Key, bool DefaultValue) const
{
    if (const bool* Found = StateBools.Find(Key)) return *Found;
    return DefaultValue;
}

bool UV3DScriptSubsystem::HasStateKey(const FString& Key) const
{
    return StateNumbers.Contains(Key) || StateStrings.Contains(Key) || StateBools.Contains(Key);
}

bool UV3DScriptSubsystem::ClearStateKey(const FString& Key)
{
    const bool bRemoved = (StateNumbers.Remove(Key) > 0)
        | (StateStrings.Remove(Key) > 0)
        | (StateBools.Remove(Key) > 0);
    return bRemoved;
}

// ============================================================================
// Prototype-shared Model Property Operations
// ============================================================================

bool UV3DScriptSubsystem::SetModelGroupVisible(uint32 ModelHandle, bool bVisible)
{
    TArray<AActor*> Actors;
    CollectGroupActors(ModelHandle, Actors);
    if (Actors.Num() == 0) return false;
    for (AActor* Actor : Actors)
    {
        Actor->SetActorHiddenInGame(!bVisible);
    }
    return true;
}

bool UV3DScriptSubsystem::GetModelGroupVisible(uint32 ModelHandle) const
{
    AActor* Actor = ResolveModelHandle(ModelHandle);
    return IsValid(Actor) ? !Actor->IsHidden() : false;
}

bool UV3DScriptSubsystem::SetModelGroupCollision(uint32 ModelHandle, bool bEnabled)
{
    TArray<AActor*> Actors;
    CollectGroupActors(ModelHandle, Actors);
    if (Actors.Num() == 0) return false;
    for (AActor* Actor : Actors)
    {
        Actor->SetActorEnableCollision(bEnabled);
    }
    return true;
}

bool UV3DScriptSubsystem::GetModelGroupCollision(uint32 ModelHandle) const
{
    AActor* Actor = ResolveModelHandle(ModelHandle);
    return IsValid(Actor) ? Actor->GetActorEnableCollision() : false;
}

bool UV3DScriptSubsystem::SetModelGroupMaterial(uint32 ModelHandle, int32 SlotIndex, const FString& MaterialRef)
{
    TArray<AActor*> Actors;
    CollectGroupActors(ModelHandle, Actors);
    bool bAny = false;
    for (AActor* Actor : Actors)
    {
        bAny |= ApplyActorMaterial(Actor, SlotIndex, MaterialRef);
    }
    return bAny;
}

bool UV3DScriptSubsystem::SetModelGroupMaterialScalar(uint32 ModelHandle, int32 SlotIndex, const FString& ParamName, float Value)
{
    TArray<AActor*> Actors;
    CollectGroupActors(ModelHandle, Actors);
    bool bAny = false;
    for (AActor* Actor : Actors)
    {
        bAny |= ApplyActorMaterialScalar(Actor, SlotIndex, ParamName, Value);
    }
    return bAny;
}

bool UV3DScriptSubsystem::SetModelGroupMaterialColor(uint32 ModelHandle, int32 SlotIndex, const FString& ParamName, const FLinearColor& Color)
{
    TArray<AActor*> Actors;
    CollectGroupActors(ModelHandle, Actors);
    bool bAny = false;
    for (AActor* Actor : Actors)
    {
        bAny |= ApplyActorMaterialColor(Actor, SlotIndex, ParamName, Color);
    }
    return bAny;
}

bool UV3DScriptSubsystem::PlayModelGroupAnimation(uint32 ModelHandle, const FString& AnimName, bool bLoop, float PlayRate)
{
    TArray<AActor*> Actors;
    CollectGroupActors(ModelHandle, Actors);
    bool bAny = false;
    for (AActor* Actor : Actors)
    {
        bAny |= ApplyActorPlayAnimation(Actor, AnimName, bLoop, PlayRate);
    }
    return bAny;
}

bool UV3DScriptSubsystem::StopModelGroupAnimation(uint32 ModelHandle)
{
    TArray<AActor*> Actors;
    CollectGroupActors(ModelHandle, Actors);
    bool bAny = false;
    for (AActor* Actor : Actors)
    {
        bAny |= ApplyActorStopAnimation(Actor);
    }
    return bAny;
}

bool UV3DScriptSubsystem::SetModelGroupAnimationRate(uint32 ModelHandle, float PlayRate)
{
    TArray<AActor*> Actors;
    CollectGroupActors(ModelHandle, Actors);
    bool bAny = false;
    for (AActor* Actor : Actors)
    {
        bAny |= ApplyActorAnimationRate(Actor, PlayRate);
    }
    return bAny;
}

// ============================================================================
// Actor Material & Animation Helpers
// ============================================================================

UMaterialInstanceDynamic* UV3DScriptSubsystem::GetOrCreateMID(UMeshComponent* MeshComp, int32 SlotIndex)
{
    if (!IsValid(MeshComp) || SlotIndex < 0 || SlotIndex >= MeshComp->GetNumMaterials()) return nullptr;

    const FObjectKey CompKey(MeshComp);
    TMap<int32, TWeakObjectPtr<UMaterialInstanceDynamic>>& SlotMap = CachedMIDs.FindOrAdd(CompKey);
    if (TWeakObjectPtr<UMaterialInstanceDynamic>* Existing = SlotMap.Find(SlotIndex))
    {
        if (UMaterialInstanceDynamic* MID = Existing->Get(); IsValid(MID))
        {
            return MID;
        }
    }

    UMaterialInterface* BaseMat = MeshComp->GetMaterial(SlotIndex);
    if (!IsValid(BaseMat)) return nullptr;

    UMaterialInstanceDynamic* NewMID = MeshComp->CreateDynamicMaterialInstance(SlotIndex, BaseMat);
    if (IsValid(NewMID))
    {
        SlotMap.Add(SlotIndex, NewMID);
    }
    return NewMID;
}

static UMeshComponent* FindActorMeshComponentFast(AActor* Actor)
{
    if (UMeshComponent* RootMesh = Cast<UMeshComponent>(Actor->GetRootComponent())) return RootMesh;
    return Actor->FindComponentByClass<UMeshComponent>();
}

bool UV3DScriptSubsystem::ApplyActorMaterial(AActor* Actor, int32 SlotIndex, const FString& MaterialRef)
{
    if (!IsValid(Actor) || SlotIndex < 0) return false;
    UMeshComponent* MeshComp = FindActorMeshComponentFast(Actor);
    if (!IsValid(MeshComp) || SlotIndex >= MeshComp->GetNumMaterials()) return false;

    UMaterialInterface* Mat = nullptr;
    if (FV3DRuntimeServices::ResolveMaterialAsset)
    {
        Mat = FV3DRuntimeServices::ResolveMaterialAsset(this, MaterialRef);
    }
    if (!IsValid(Mat) && !MaterialRef.IsEmpty())
    {
        Mat = LoadObject<UMaterialInterface>(nullptr, *MaterialRef);
    }
    if (!IsValid(Mat)) return false;

    MeshComp->SetMaterial(SlotIndex, Mat);
    const FObjectKey CompKey(MeshComp);
    if (TMap<int32, TWeakObjectPtr<UMaterialInstanceDynamic>>* SlotMap = CachedMIDs.Find(CompKey))
    {
        SlotMap->Remove(SlotIndex);
        if (SlotMap->IsEmpty())
        {
            CachedMIDs.Remove(CompKey);
        }
    }
    return true;
}

bool UV3DScriptSubsystem::ApplyActorMaterialScalar(AActor* Actor, int32 SlotIndex, const FString& ParamName, float Value)
{
    if (!IsValid(Actor) || !FMath::IsFinite(Value) || ParamName.IsEmpty()) return false;
    UMeshComponent* MeshComp = FindActorMeshComponentFast(Actor);
    UMaterialInstanceDynamic* MID = GetOrCreateMID(MeshComp, SlotIndex);
    if (!IsValid(MID)) return false;
    MID->SetScalarParameterValue(FName(*ParamName), Value);
    return true;
}

bool UV3DScriptSubsystem::ApplyActorMaterialColor(AActor* Actor, int32 SlotIndex, const FString& ParamName, const FLinearColor& Color)
{
    if (!IsValid(Actor) || ParamName.IsEmpty() || !FMath::IsFinite(Color.R) || !FMath::IsFinite(Color.G)
        || !FMath::IsFinite(Color.B) || !FMath::IsFinite(Color.A))
    {
        return false;
    }
    UMeshComponent* MeshComp = FindActorMeshComponentFast(Actor);
    UMaterialInstanceDynamic* MID = GetOrCreateMID(MeshComp, SlotIndex);
    if (!IsValid(MID)) return false;
    MID->SetVectorParameterValue(FName(*ParamName), Color);
    return true;
}

bool UV3DScriptSubsystem::ApplyActorPlayAnimation(AActor* Actor, const FString& AnimName, bool bLoop, float PlayRate)
{
    if (!IsValid(Actor)) return false;
    const float SafeRate = FMath::IsFinite(PlayRate) ? FMath::Clamp(PlayRate, -10.0f, 10.0f) : 1.0f;
    if (FV3DRuntimeServices::PlayActorAnimation && FV3DRuntimeServices::PlayActorAnimation(Actor, AnimName, bLoop, SafeRate))
    {
        return true;
    }
    USkeletalMeshComponent* SkelComp = Actor->FindComponentByClass<USkeletalMeshComponent>();
    if (!IsValid(SkelComp)) return false;
    UAnimSequenceBase* AnimAsset = !AnimName.IsEmpty() ? LoadObject<UAnimSequenceBase>(nullptr, *AnimName) : nullptr;
    if (!IsValid(AnimAsset)) return false;
    SkelComp->PlayAnimation(AnimAsset, bLoop);
    SkelComp->SetPlayRate(SafeRate);
    return true;
}

bool UV3DScriptSubsystem::ApplyActorStopAnimation(AActor* Actor)
{
    if (!IsValid(Actor)) return false;
    USkeletalMeshComponent* SkelComp = Actor->FindComponentByClass<USkeletalMeshComponent>();
    if (!IsValid(SkelComp)) return false;
    SkelComp->Stop();
    return true;
}

bool UV3DScriptSubsystem::ApplyActorAnimationRate(AActor* Actor, float PlayRate)
{
    if (!IsValid(Actor) || !FMath::IsFinite(PlayRate)) return false;
    USkeletalMeshComponent* SkelComp = Actor->FindComponentByClass<USkeletalMeshComponent>();
    if (!IsValid(SkelComp)) return false;
    SkelComp->SetPlayRate(FMath::Clamp(PlayRate, -10.0f, 10.0f));
    return true;
}

bool UV3DScriptSubsystem::SpawnScriptedObject(const FString& Name, const FString& AssetRef,
                                              const FVector& Position, const FVector& PitchYawRollDeg, const FVector& Scale)
{
    UWorld* World = GetWorld();
    if (!World || Name.IsEmpty() || !FV3DRuntimeSafety::IsFiniteVector(Position)
        || !FV3DRuntimeSafety::IsFiniteVector(PitchYawRollDeg) || !FV3DRuntimeSafety::IsFiniteVector(Scale))
    {
        return false;
    }

    const FName Key(*Name);
    if (TWeakObjectPtr<AActor>* Existing = SpawnedActors.Find(Key))
    {
        AActor* OldActor = Existing->Get();
        SpawnedActors.Remove(Key);
        if (IsValid(OldActor) && !OldActor->IsActorBeingDestroyed())
        {
            OldActor->Destroy();
        }
    }

    const FTransform SpawnXform(FRotator(PitchYawRollDeg.X, PitchYawRollDeg.Y, PitchYawRollDeg.Z),
                                Position, V3DScriptDetail::ClampSafeScale(Scale));

    AActor* Spawned = nullptr;
    if (FV3DRuntimeServices::SpawnAssetActor)
    {
        Spawned = FV3DRuntimeServices::SpawnAssetActor(World, AssetRef, SpawnXform);
    }

    if (!IsValid(Spawned))
    {
        FActorSpawnParameters Params;
        Params.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
        AStaticMeshActor* MeshActor = World->SpawnActor<AStaticMeshActor>(AStaticMeshActor::StaticClass(), SpawnXform, Params);
        if (!IsValid(MeshActor)) return false;

        if (UStaticMeshComponent* MeshComp = MeshActor->GetStaticMeshComponent())
        {
            MeshComp->SetMobility(EComponentMobility::Movable);
            if (UStaticMesh* Mesh = V3DScriptDetail::ResolveStaticMeshAsset(AssetRef))
            {
                MeshComp->SetStaticMesh(Mesh);
            }
        }
        Spawned = MeshActor;
    }

    SpawnedActors.Add(Key, Spawned);
    return true;
}

bool UV3DScriptSubsystem::DestroyScriptedObject(const FString& TargetName, AActor* SelfActor)
{
    AActor* Actor = ResolveTarget(TargetName, SelfActor);
    if (!IsValid(Actor) || Actor->IsActorBeingDestroyed()) return false;

    const FName Key(*TargetName);
    SpawnedActors.Remove(Key);
    RegisteredTargets.Remove(Key);
    PruneStaleEntries();
    return Actor->Destroy();
}

bool UV3DScriptSubsystem::SetTargetVisible(const FString& TargetName, AActor* SelfActor, bool bVisible)
{
    AActor* Actor = ResolveTarget(TargetName, SelfActor);
    if (!IsValid(Actor)) return false;
    Actor->SetActorHiddenInGame(!bVisible);
    return true;
}

bool UV3DScriptSubsystem::SetTargetCollision(const FString& TargetName, AActor* SelfActor, bool bEnabled)
{
    AActor* Actor = ResolveTarget(TargetName, SelfActor);
    if (!IsValid(Actor)) return false;
    Actor->SetActorEnableCollision(bEnabled);
    return true;
}

bool UV3DScriptSubsystem::SetTargetMaterial(const FString& TargetName, AActor* SelfActor, int32 SlotIndex, const FString& MaterialRef)
{
    return ApplyActorMaterial(ResolveTarget(TargetName, SelfActor), SlotIndex, MaterialRef);
}

bool UV3DScriptSubsystem::SetTargetMaterialScalar(const FString& TargetName, AActor* SelfActor, int32 SlotIndex, const FString& ParamName, float Value)
{
    return ApplyActorMaterialScalar(ResolveTarget(TargetName, SelfActor), SlotIndex, ParamName, Value);
}

bool UV3DScriptSubsystem::SetTargetMaterialColor(const FString& TargetName, AActor* SelfActor, int32 SlotIndex, const FString& ParamName, const FLinearColor& Color)
{
    return ApplyActorMaterialColor(ResolveTarget(TargetName, SelfActor), SlotIndex, ParamName, Color);
}

bool UV3DScriptSubsystem::PlayTargetAnimation(const FString& TargetName, AActor* SelfActor, const FString& AnimName, bool bLoop, float PlayRate)
{
    return ApplyActorPlayAnimation(ResolveTarget(TargetName, SelfActor), AnimName, bLoop, PlayRate);
}

bool UV3DScriptSubsystem::StopTargetAnimation(const FString& TargetName, AActor* SelfActor)
{
    return ApplyActorStopAnimation(ResolveTarget(TargetName, SelfActor));
}

bool UV3DScriptSubsystem::SetTargetAnimationRate(const FString& TargetName, AActor* SelfActor, float PlayRate)
{
    return ApplyActorAnimationRate(ResolveTarget(TargetName, SelfActor), PlayRate);
}

bool UV3DScriptSubsystem::PlaySoundAt(const FString& SoundName, const FVector& Position)
{
    UWorld* World = GetWorld();
    if (!World || SoundName.IsEmpty() || !FV3DRuntimeSafety::IsFiniteVector(Position)) return false;

    if (FV3DRuntimeServices::PlaySoundAsset && FV3DRuntimeServices::PlaySoundAsset(World, SoundName, Position))
    {
        return true;
    }

    if (USoundBase* Sound = LoadObject<USoundBase>(nullptr, *SoundName); IsValid(Sound))
    {
        UGameplayStatics::PlaySoundAtLocation(World, Sound, Position);
        return true;
    }
    return false;
}

bool UV3DScriptSubsystem::PlaySound2D(const FString& SoundName, float Volume, float Pitch)
{
    UWorld* World = GetWorld();
    if (!World || SoundName.IsEmpty()) return false;
    const float SafeVol = FMath::IsFinite(Volume) ? FMath::Clamp(Volume, 0.0f, 4.0f) : 1.0f;
    const float SafePitch = FMath::IsFinite(Pitch) ? FMath::Clamp(Pitch, 0.1f, 4.0f) : 1.0f;

    if (FV3DRuntimeServices::PlaySound2D && FV3DRuntimeServices::PlaySound2D(World, SoundName, SafeVol, SafePitch))
    {
        return true;
    }
    if (USoundBase* Sound = LoadObject<USoundBase>(nullptr, *SoundName); IsValid(Sound))
    {
        UGameplayStatics::PlaySound2D(World, Sound, SafeVol, SafePitch);
        return true;
    }
    return false;
}

bool UV3DScriptSubsystem::AddTargetImpulse(const FString& TargetName, AActor* SelfActor, const FVector& Impulse)
{
    return AddActorImpulse(ResolveTarget(TargetName, SelfActor), Impulse);
}

// ============================================================================
// HUD & World Environment
// ============================================================================

bool UV3DScriptSubsystem::ShowHudMessage(const FString& Message, float Duration)
{
    UWorld* World = GetWorld();
    const float SafeDuration = FMath::IsFinite(Duration) ? FMath::Clamp(Duration, 0.1f, 60.0f) : 3.0f;
    if (World && FV3DRuntimeServices::ShowHudMessage && FV3DRuntimeServices::ShowHudMessage(World, Message, SafeDuration))
    {
        return true;
    }
    if (GEngine)
    {
        GEngine->AddOnScreenDebugMessage(INDEX_NONE, SafeDuration, FColor::Cyan, Message);
        return true;
    }
    return false;
}

bool UV3DScriptSubsystem::SetHudText(const FString& Slot, const FString& Text)
{
    UWorld* World = GetWorld();
    if (!World || Slot.IsEmpty()) return false;
    if (FV3DRuntimeServices::SetHudText && FV3DRuntimeServices::SetHudText(World, Slot, Text))
    {
        return true;
    }
    if (GEngine)
    {
        const uint64 Key = static_cast<uint64>(GetTypeHash(Slot)) | 0x5633530000000000ULL;
        GEngine->AddOnScreenDebugMessage(Key, 3600.0f, FColor::White, FString::Printf(TEXT("%s: %s"), *Slot, *Text));
        return true;
    }
    return false;
}

bool UV3DScriptSubsystem::ClearHudText(const FString& Slot)
{
    UWorld* World = GetWorld();
    if (!World || Slot.IsEmpty()) return false;
    if (FV3DRuntimeServices::ClearHudText && FV3DRuntimeServices::ClearHudText(World, Slot))
    {
        return true;
    }
    if (GEngine)
    {
        const uint64 Key = static_cast<uint64>(GetTypeHash(Slot)) | 0x5633530000000000ULL;
        GEngine->RemoveOnScreenDebugMessage(Key);
        return true;
    }
    return false;
}

bool UV3DScriptSubsystem::SetHudBar(const FString& Slot, float Value, float MaxValue, const FString& Label)
{
    UWorld* World = GetWorld();
    if (!World || Slot.IsEmpty() || !FMath::IsFinite(Value) || !FMath::IsFinite(MaxValue)) return false;
    if (FV3DRuntimeServices::SetHudBar && FV3DRuntimeServices::SetHudBar(World, Slot, Value, MaxValue, Label))
    {
        return true;
    }
    const float SafeMax = MaxValue > 0.0f ? MaxValue : 1.0f;
    const int32 Pct = FMath::Clamp(FMath::RoundToInt((Value / SafeMax) * 100.0f), 0, 100);
    const FString Display = Label.IsEmpty()
        ? FString::Printf(TEXT("%s: %d%% (%.1f / %.1f)"), *Slot, Pct, Value, SafeMax)
        : FString::Printf(TEXT("%s: %d%% (%.1f / %.1f)"), *Label, Pct, Value, SafeMax);
    return SetHudText(Slot, Display);
}

bool UV3DScriptSubsystem::SetTimeOfDay(float Hour)
{
    UWorld* World = GetWorld();
    if (!World || !FMath::IsFinite(Hour)) return false;
    float Normalized = FMath::Fmod(Hour, 24.0f);
    if (Normalized < 0.0f) Normalized += 24.0f;
    return FV3DRuntimeServices::SetTimeOfDay && FV3DRuntimeServices::SetTimeOfDay(World, Normalized);
}

double UV3DScriptSubsystem::GetTimeOfDay() const
{
    UWorld* World = GetWorld();
    if (!World || !FV3DRuntimeServices::GetTimeOfDay) return 12.0;
    return FV3DRuntimeServices::GetTimeOfDay(World);
}

bool UV3DScriptSubsystem::SetWeather(const FString& WeatherType, float Intensity)
{
    UWorld* World = GetWorld();
    if (!World || WeatherType.IsEmpty()) return false;
    const float SafeIntensity = FMath::IsFinite(Intensity) ? FMath::Clamp(Intensity, 0.0f, 1.0f) : 0.5f;
    return FV3DRuntimeServices::SetWeather && FV3DRuntimeServices::SetWeather(World, WeatherType, SafeIntensity);
}

bool UV3DScriptSubsystem::SetTimeScale(float Scale)
{
    UWorld* World = GetWorld();
    if (!World || !FMath::IsFinite(Scale)) return false;
    const float SafeScale = FMath::Clamp(Scale, 0.01f, 10.0f);
    UGameplayStatics::SetGlobalTimeDilation(World, SafeScale);
    return true;
}

void UV3DScriptSubsystem::PruneStaleEntries()
{
    for (auto It = CachedMIDs.CreateIterator(); It; ++It)
    {
        if (!It.Key().ResolveObjectPtr())
        {
            It.RemoveCurrent();
            continue;
        }
        TMap<int32, TWeakObjectPtr<UMaterialInstanceDynamic>>& SlotMap = It.Value();
        for (auto SlotIt = SlotMap.CreateIterator(); SlotIt; ++SlotIt)
        {
            if (!SlotIt.Value().IsValid())
            {
                SlotIt.RemoveCurrent();
            }
        }
        if (SlotMap.IsEmpty())
        {
            It.RemoveCurrent();
        }
    }
}

namespace
{
    FString NormalizeLuaModuleKey(const FString& RawName)
    {
        FString Key = RawName;
        Key.TrimStartAndEndInline();
        Key.ReplaceInline(TEXT("\\"), TEXT("/"));
        Key.RemoveFromStart(TEXT("/"));
        Key.RemoveFromStart(TEXT("./"));
        Key.RemoveFromStart(TEXT("scripts/"), ESearchCase::IgnoreCase);
        Key.RemoveFromEnd(TEXT(".luac"), ESearchCase::IgnoreCase);
        Key.RemoveFromEnd(TEXT(".lua"), ESearchCase::IgnoreCase);
        Key.ReplaceInline(TEXT("."), TEXT("/"));
        return Key.ToLower();
    }
}

void UV3DScriptSubsystem::RegisterScriptModuleSource(const FString& ModuleName, const FString& Source)
{
    const FString Key = NormalizeLuaModuleKey(ModuleName);
    if (Key.IsEmpty()) return;
    FScriptModuleEntry Entry;
    const std::string Utf8 = FStringHelper::ToUtf8(Source);
    Entry.Bytes.SetNumUninitialized(static_cast<int32>(Utf8.size()));
    if (!Utf8.empty())
    {
        FMemory::Memcpy(Entry.Bytes.GetData(), Utf8.data(), Utf8.size());
    }
    Entry.bIsBinary = false;
    Entry.ChunkName = TEXT("@") + Key + TEXT(".lua");
    ScriptModules.Add(Key, MoveTemp(Entry));
}

void UV3DScriptSubsystem::RegisterScriptModuleBinary(const FString& ModuleName, const TArray<uint8>& BinaryBytes)
{
    const FString Key = NormalizeLuaModuleKey(ModuleName);
    if (Key.IsEmpty() || BinaryBytes.IsEmpty()) return;
    FScriptModuleEntry Entry;
    Entry.Bytes = BinaryBytes;
    Entry.bIsBinary = true;
    Entry.ChunkName = TEXT("@") + Key + TEXT(".luac");
    ScriptModules.Add(Key, MoveTemp(Entry));
}

bool UV3DScriptSubsystem::TryLoadScriptModule(
    const FString& ModuleName,
    TArray<uint8>& OutBytes,
    bool& bOutIsBinary,
    FString& OutChunkName) const
{
    OutBytes.Reset();
    bOutIsBinary = false;
    OutChunkName.Reset();

    const FString Key = NormalizeLuaModuleKey(ModuleName);
    if (Key.IsEmpty()) return false;

    if (const FScriptModuleEntry* Found = ScriptModules.Find(Key))
    {
        OutBytes = Found->Bytes;
        bOutIsBinary = Found->bIsBinary;
        OutChunkName = Found->ChunkName;
        return true;
    }

    // Fallback: try basename match for nested modules (e.g. require("utils") matching "lib/utils.lua")
    const FString Suffix = TEXT("/") + Key;
    for (const auto& Pair : ScriptModules)
    {
        if (Pair.Key.EndsWith(Suffix, ESearchCase::IgnoreCase))
        {
            OutBytes = Pair.Value.Bytes;
            bOutIsBinary = Pair.Value.bIsBinary;
            OutChunkName = Pair.Value.ChunkName;
            return true;
        }
    }
    return false;
}

void UV3DScriptSubsystem::ClearScriptModules()
{
    ScriptModules.Reset();
}

// ---- Extended Player APIs ----
bool UV3DScriptSubsystem::IsPlayerPaused() const
{
    return IsWorldPaused();
}

bool UV3DScriptSubsystem::SetPlayerPaused(bool bPaused)
{
    return SetWorldPaused(bPaused);
}

float UV3DScriptSubsystem::GetPlayerHealth() const
{
    return static_cast<float>(GetPlayerStatus(TEXT("health"), GetPlayerMaxHealth()));
}

bool UV3DScriptSubsystem::SetPlayerHealth(float Health)
{
    const float MaxHP = FMath::Max(1.0f, GetPlayerMaxHealth());
    return SetPlayerStatus(TEXT("health"), FMath::Clamp(Health, 0.0f, MaxHP));
}

float UV3DScriptSubsystem::GetPlayerMaxHealth() const
{
    return static_cast<float>(FMath::Max(1.0, GetPlayerStatus(TEXT("maxHealth"), 100.0)));
}

bool UV3DScriptSubsystem::SetPlayerMaxHealth(float MaxHealth)
{
    if (!FMath::IsFinite(MaxHealth) || MaxHealth < 1.0f) return false;
    return SetPlayerStatus(TEXT("maxHealth"), static_cast<double>(MaxHealth));
}

bool UV3DScriptSubsystem::HealPlayer(float Amount)
{
    if (!FMath::IsFinite(Amount) || Amount <= 0.0f) return false;
    return SetPlayerHealth(GetPlayerHealth() + Amount);
}

bool UV3DScriptSubsystem::DamagePlayer(float Amount)
{
    if (!FMath::IsFinite(Amount) || Amount <= 0.0f) return false;
    return SetPlayerHealth(GetPlayerHealth() - Amount);
}

bool UV3DScriptSubsystem::KillPlayer()
{
    return SetPlayerHealth(0.0f);
}

bool UV3DScriptSubsystem::RespawnPlayer()
{
    SetPlayerHealth(GetPlayerMaxHealth());
    return SetPlayerPosition(FVector::ZeroVector);
}

float UV3DScriptSubsystem::GetPlayerMass() const
{
    if (const UWorld* W = GetWorld())
    {
        if (const APlayerController* PC = W->GetFirstPlayerController())
        {
            if (const ACharacter* Char = Cast<ACharacter>(PC->GetPawn()); IsValid(Char))
            {
                if (const UCharacterMovementComponent* CMC = Char->GetCharacterMovement())
                {
                    return CMC->Mass;
                }
            }
        }
    }
    return static_cast<float>(GetPlayerStatus(TEXT("mass"), 80.0));
}

bool UV3DScriptSubsystem::SetPlayerMass(float MassKg)
{
    if (!FMath::IsFinite(MassKg) || MassKg < 1.0f) return false;
    const float Clamped = FMath::Clamp(MassKg, 1.0f, 10000.0f);
    SetPlayerStatus(TEXT("mass"), Clamped);
    if (UWorld* W = GetWorld())
    {
        if (APlayerController* PC = W->GetFirstPlayerController())
        {
            if (ACharacter* Char = Cast<ACharacter>(PC->GetPawn()); IsValid(Char))
            {
                if (UCharacterMovementComponent* CMC = Char->GetCharacterMovement())
                {
                    CMC->Mass = Clamped;
                    return true;
                }
            }
        }
    }
    return true;
}

float UV3DScriptSubsystem::GetPlayerSpeed() const
{
    return static_cast<float>(GetPlayerVelocity().Size());
}

bool UV3DScriptSubsystem::IsPlayerCrouching() const
{
    if (const UWorld* W = GetWorld())
    {
        if (const APlayerController* PC = W->GetFirstPlayerController())
        {
            if (const ACharacter* Char = Cast<ACharacter>(PC->GetPawn()); IsValid(Char))
            {
                return Char->bIsCrouched;
            }
        }
    }
    return false;
}

bool UV3DScriptSubsystem::IsPlayerSprinting() const
{
    return GetPlayerStatus(TEXT("sprinting"), 0.0) > 0.5;
}

bool UV3DScriptSubsystem::IsPlayerSwimming() const
{
    if (const UWorld* W = GetWorld())
    {
        if (const APlayerController* PC = W->GetFirstPlayerController())
        {
            if (const ACharacter* Char = Cast<ACharacter>(PC->GetPawn()); IsValid(Char))
            {
                if (const UCharacterMovementComponent* CMC = Char->GetCharacterMovement())
                {
                    return CMC->IsSwimming();
                }
            }
        }
    }
    return false;
}

bool UV3DScriptSubsystem::IsPlayerGrounded() const
{
    if (const UWorld* W = GetWorld())
    {
        if (const APlayerController* PC = W->GetFirstPlayerController())
        {
            if (const ACharacter* Char = Cast<ACharacter>(PC->GetPawn()); IsValid(Char))
            {
                if (const UCharacterMovementComponent* CMC = Char->GetCharacterMovement())
                {
                    return CMC->IsMovingOnGround();
                }
            }
        }
    }
    return true;
}

bool UV3DScriptSubsystem::IsPlayerInVehicle() const
{
    return GetPlayerStatus(TEXT("inVehicle"), 0.0) > 0.5;
}

bool UV3DScriptSubsystem::IsPlayerRagdoll() const
{
    if (const UWorld* W = GetWorld())
    {
        if (const APlayerController* PC = W->GetFirstPlayerController())
        {
            if (const ACharacter* Char = Cast<ACharacter>(PC->GetPawn()); IsValid(Char))
            {
                if (const USkeletalMeshComponent* Mesh = Char->GetMesh())
                {
                    return Mesh->IsSimulatingPhysics();
                }
            }
        }
    }
    return false;
}

bool UV3DScriptSubsystem::IsPlayerFlying() const
{
    if (const UWorld* W = GetWorld())
    {
        if (const APlayerController* PC = W->GetFirstPlayerController())
        {
            if (const ACharacter* Char = Cast<ACharacter>(PC->GetPawn()); IsValid(Char))
            {
                if (const UCharacterMovementComponent* CMC = Char->GetCharacterMovement())
                {
                    return CMC->IsFlying();
                }
            }
        }
    }
    return false;
}

FString UV3DScriptSubsystem::GetPlayerGameMode() const
{
    return GetStateString(TEXT("__v3d_player_gamemode"), TEXT("Default"));
}

bool UV3DScriptSubsystem::SetPlayerGameMode(const FString& Mode)
{
    if (Mode.IsEmpty()) return false;
    return SetStateString(TEXT("__v3d_player_gamemode"), Mode);
}

double UV3DScriptSubsystem::GetPlayerStatus(const FString& Key, double DefaultValue) const
{
    if (const double* Found = PlayerStatusValues.Find(Key.ToLower()))
    {
        return *Found;
    }
    return DefaultValue;
}

bool UV3DScriptSubsystem::SetPlayerStatus(const FString& Key, double Value)
{
    if (Key.IsEmpty() || !FMath::IsFinite(Value)) return false;
    PlayerStatusValues.Add(Key.ToLower(), Value);
    return true;
}

bool UV3DScriptSubsystem::HasPlayerStatus(const FString& Key) const
{
    return PlayerStatusValues.Contains(Key.ToLower());
}

bool UV3DScriptSubsystem::RemovePlayerStatus(const FString& Key)
{
    return PlayerStatusValues.Remove(Key.ToLower()) > 0;
}

// ---- Extended World APIs ----
bool UV3DScriptSubsystem::IsWorldPaused() const
{
    const UWorld* W = GetWorld();
    return W ? UGameplayStatics::IsGamePaused(W) : false;
}

bool UV3DScriptSubsystem::SetWorldPaused(bool bPaused)
{
    UWorld* W = GetWorld();
    if (!W) return false;
    return UGameplayStatics::SetGamePaused(W, bPaused);
}

FString UV3DScriptSubsystem::GetWorldName() const
{
    const UWorld* W = GetWorld();
    return W ? W->GetMapName() : FString();
}

double UV3DScriptSubsystem::GetWorldGravity() const
{
    const UWorld* W = GetWorld();
    return W ? static_cast<double>(W->GetGravityZ()) : -980.0;
}

bool UV3DScriptSubsystem::IsOceanEnabled() const
{
    return GetStateBool(TEXT("__v3d_ocean_enabled"), false);
}

double UV3DScriptSubsystem::GetOceanHeight() const
{
    return GetStateNumber(TEXT("__v3d_ocean_height"), 0.0);
}

FString UV3DScriptSubsystem::GetWeatherName() const
{
    return GetStateString(TEXT("__v3d_weather_name"), TEXT("Clear"));
}

float UV3DScriptSubsystem::GetWeatherIntensity() const
{
    return static_cast<float>(GetStateNumber(TEXT("__v3d_weather_intensity"), 0.0));
}

float UV3DScriptSubsystem::GetTimeScale() const
{
    const UWorld* W = GetWorld();
    return W ? UGameplayStatics::GetGlobalTimeDilation(W) : 1.0f;
}

bool UV3DScriptSubsystem::IsMultiplayer() const
{
    const UWorld* W = GetWorld();
    return W ? (W->GetNetMode() != NM_Standalone) : false;
}

int32 UV3DScriptSubsystem::GetPlayerCount() const
{
    const UWorld* W = GetWorld();
    if (!W) return 0;
    int32 Count = 0;
    for (FConstPlayerControllerIterator It = W->GetPlayerControllerIterator(); It; ++It)
    {
        if (It->IsValid()) ++Count;
    }
    return Count;
}

void UV3DScriptSubsystem::GetAllModelHandles(TArray<uint32>& OutHandles) const
{
    OutHandles.Reset();
    OutHandles.Reserve(ModelHandles.Num() + 1);
    OutHandles.Add(GetSystemModelHandle());
    for (const auto& Pair : ModelHandles)
    {
        if (Pair.Value.Actor.IsValid())
        {
            OutHandles.Add(Pair.Key);
        }
    }
}

// ---- Parallel batch helpers ----
int32 UV3DScriptSubsystem::GetParallelThreadCount() const
{
    return FMath::Max(1, FPlatformMisc::NumberOfCoresIncludingHyperthreads());
}

void UV3DScriptSubsystem::PerformRaycastBatch(
    const TArray<FVector>& Origins,
    const TArray<FVector>& Directions,
    double MaxDistance,
    TArray<FV3DScriptRaycastHit>& OutHits) const
{
    const int32 Count = FMath::Min(Origins.Num(), Directions.Num());
    OutHits.SetNum(Count);
    // UE line traces run safely on Game Thread; compute normalization / fallback in parallel when large.
    if (Count >= 64)
    {
        TArray<FVector> NormDirs;
        NormDirs.SetNumUninitialized(Count);
        ParallelFor(Count, [&](int32 Idx)
        {
            NormDirs[Idx] = Directions[Idx].GetSafeNormal();
        });
        for (int32 i = 0; i < Count; ++i)
        {
            PerformRaycast(Origins[i], NormDirs[i], MaxDistance, OutHits[i]);
        }
    }
    else
    {
        for (int32 i = 0; i < Count; ++i)
        {
            PerformRaycast(Origins[i], Directions[i], MaxDistance, OutHits[i]);
        }
    }
}

void UV3DScriptSubsystem::ComputeDistancesBatch(
    const TArray<FVector>& Positions,
    const FVector& Origin,
    TArray<double>& OutDistances) const
{
    const int32 Count = Positions.Num();
    OutDistances.SetNumUninitialized(Count);
    if (Count >= 32)
    {
        ParallelFor(Count, [&](int32 Idx)
        {
            OutDistances[Idx] = FVector::Dist(Positions[Idx], Origin);
        });
    }
    else
    {
        for (int32 i = 0; i < Count; ++i)
        {
            OutDistances[i] = FVector::Dist(Positions[i], Origin);
        }
    }
}
