// Copyright © 2026 BxKangKi. Licensed under the MIT License.

#include "Script/V3DScriptSubsystem.h"
#include "Async/ParallelFor.h"
#include "GameFramework/Character.h"
#include "GameFramework/CharacterMovementComponent.h"
#include "Kismet/GameplayStatics.h"
#include "Components/AudioComponent.h"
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
#include "PhysicalMaterials/PhysicalMaterial.h"
#include "EngineUtils.h"
#include "GameFramework/Actor.h"
#include "GameFramework/Pawn.h"
#include "GameFramework/PlayerController.h"
#include "InputCoreTypes.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Materials/MaterialInterface.h"
#include "Sound/SoundBase.h"
#include "Stats/Stats.h"
#include "System/V3DRuntimeSafety.h"
#include "System/V3DTagSubsystem.h"
#include "System/V3DAINavigationSubsystem.h"
#include "Camera/PlayerCameraManager.h"
#include "Engine/OverlapResult.h"
#include "Dom/JsonObject.h"
#include "HAL/FileManager.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"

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
        Out.RemoveFromEnd(TEXT(".v3dx"), ESearchCase::IgnoreCase);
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
    NotifyWorldShutdownBegin();
    {
        TArray<FName> Keys;
        WorldScripts.GetKeys(Keys);
        for (const FName Key : Keys)
        {
            if (const auto Entry = WorldScripts.FindRef(Key))
            {
                FString ExitErr;
                Entry->VM.InvokeSystemExit(Entry->MaxStepsPerTick, ExitErr);
            }
        }
    }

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
    CachedTickKeys.Reset();
    bTickKeysDirty = true;
    bAnyWorldScriptTicks = false;
    ClearAllGameState();
    ProjectConfigJson.Reset();
    bProjectConfigInitialized = false;
    NativeMountedModules.Empty();
    NativeMountedAssets.Empty();
    NativeMountedJsonByUuid.Empty();
    NativeExposedDataObjects.Empty();
    NativeAnimNotifies.Empty();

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
    for (const TPair<FName, TSharedPtr<FWorldScriptEntry>>& Pair : WorldScripts)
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
    if (NativeAnimNotifies.Num() > 0)
    {
        TickNativeAnimationNotifies(DeltaTime);
    }
    if (!bWorldLoadComplete || !bAnyWorldScriptTicks || WorldScripts.Num() == 0) return;

    if (bTickKeysDirty || !CachedTickKeys)
    {
        auto Keys = MakeShared<TArray<FName>>();
        WorldScripts.GetKeys(*Keys);
        CachedTickKeys = Keys;
        bTickKeysDirty = false;
    }

    // Both the key list and each running VM must survive nested unload/reload.
    const auto TickKeys = CachedTickKeys;
    bool bAnyStillActive = false;
    for (const FName Key : *TickKeys)
    {
        const auto Entry = WorldScripts.FindRef(Key);
        if (!Entry || !Entry->bHasTick) continue;

        FString Error;
        if (!Entry->VM.InvokeTick(DeltaTime, Entry->MaxStepsPerTick, Error))
        {
            UE_LOG(LogV3DScript, Warning, TEXT("Lua world script '%s' tick error: %s"),
                *Key.ToString(), *Error);
        }

        if (bTickKeysDirty && WorldScripts.FindRef(Key) != Entry) continue;
        Entry->bHasTick = Entry->VM.HasTickHandlers();
        if (Entry->bHasTick)
        {
            bAnyStillActive = true;
        }
    }
    if (bTickKeysDirty) RefreshTickState();
    else bAnyWorldScriptTicks = bAnyStillActive;
}

TStatId UV3DScriptSubsystem::GetStatId() const
{
    RETURN_QUICK_DECLARE_CYCLE_STAT(UV3DScriptSubsystem, STATGROUP_Tickables);
}

bool UV3DScriptSubsystem::IsTickable() const
{
    return !IsTemplate() && ((bWorldLoadComplete && bAnyWorldScriptTicks && WorldScripts.Num() > 0) || NativeAnimNotifies.Num() > 0);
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
        FoundActor = ResolveTarget(MeshName.IsEmpty() ? GlbName : MeshName, nullptr);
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
    if (ModelHandle == 0) return false;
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
    return ResolveModelHandle(ModelHandle) != nullptr;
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

    auto Entry = MakeShared<FWorldScriptEntry>();
    if (!Entry->VM.LoadSource(this, nullptr, ScriptId.ToString(), Source, Entry->MaxStepsPerTick, OutError))
    {
        return false;
    }

    RegisterScriptModuleSource(ScriptId.ToString(), Source);
    FinalizeLoadedWorldScript(ScriptId, MoveTemp(Entry));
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

    auto Entry = MakeShared<FWorldScriptEntry>();
    if (!Entry->VM.LoadBinary(this, nullptr, ScriptId.ToString(), BinaryBytes, Entry->MaxStepsPerTick, OutError))
    {
        return false;
    }

    RegisterScriptModuleBinary(ScriptId.ToString(), BinaryBytes);
    FinalizeLoadedWorldScript(ScriptId, MoveTemp(Entry));
    return true;
}

void UV3DScriptSubsystem::FinalizeLoadedWorldScript(FName ScriptId, TSharedPtr<FWorldScriptEntry> Entry)
{
    if (WorldScripts.Contains(ScriptId)) UnloadWorldScript(ScriptId);
    WorldScripts.Add(ScriptId, Entry);
    bTickKeysDirty = true;

    // `system.main().awake()` already ran immediately inside ExecuteLoadedChunk().
    // Defer both model `start()` and `system.main().start()` until world loading finishes
    // (`NotifyWorldLoadComplete()`); only invoke immediately when hot-loaded into a live world.
    if (bWorldLoadComplete && WorldScripts.FindRef(ScriptId) == Entry)
    {
        FString StartError;
        if (!Entry->VM.InvokeStart(Entry->MaxStepsPerTick, StartError))
        {
            UE_LOG(LogV3DScript, Warning, TEXT("Lua world script '%s' start error: %s"),
                *ScriptId.ToString(), *StartError);
        }
        if (WorldScripts.FindRef(ScriptId) == Entry)
        {
            FString SysStartErr;
            if (!Entry->VM.InvokeSystemStart(Entry->MaxStepsPerTick, SysStartErr))
            {
                UE_LOG(LogV3DScript, Warning, TEXT("Lua world script '%s' system.start error: %s"),
                    *ScriptId.ToString(), *SysStartErr);
            }
        }
    }

    RefreshTickState();
}

void UV3DScriptSubsystem::UnloadWorldScript(FName ScriptId)
{
    TSharedPtr<FWorldScriptEntry> Entry;
    if (WorldScripts.RemoveAndCopyValue(ScriptId, Entry) && Entry)
    {
        FString DestroyErr;
        Entry->VM.InvokeSystemDestroy(Entry->MaxStepsPerTick, DestroyErr);
        Entry->VM.InvokeDestroy(Entry->MaxStepsPerTick, DestroyErr);
        Entry->VM.InvokeSystemExit(Entry->MaxStepsPerTick, DestroyErr);
    }
    bTickKeysDirty = true;
    RefreshTickState();
}

void UV3DScriptSubsystem::UnloadAllWorldScripts()
{
    NotifyWorldShutdownBegin();
    TArray<FName> Keys;
    WorldScripts.GetKeys(Keys);
    for (const FName Key : Keys)
    {
        if (const auto Entry = WorldScripts.FindRef(Key))
        {
            FString Err;
            Entry->VM.InvokeDestroy(Entry->MaxStepsPerTick, Err);
            Entry->VM.InvokeSystemExit(Entry->MaxStepsPerTick, Err);
        }
    }
    WorldScripts.Reset();
    CachedTickKeys.Reset();
    bTickKeysDirty = true;
    bAnyWorldScriptTicks = false;
    bWorldLoadComplete = false;
    bWorldShutdownNotified = false;
    PendingWorldLoadChatMessages.Reset();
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
        const auto Found = WorldScripts.FindRef(Key);
        if (!Found) continue;
        if (Found->VM.HasExposedFunction(CleanName))
        {
            const bool bOk = Found->VM.InvokeExposedFunction(CleanName, Args, Found->MaxStepsPerTick, OutResult, OutError);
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
    if (!bWorldLoadComplete)
    {
        if (PendingWorldLoadChatMessages.Num() >= 64)
        {
            PendingWorldLoadChatMessages.RemoveAt(0, 1, EAllowShrinking::No);
        }
        PendingWorldLoadChatMessages.Add(Message);
        return true;
    }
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
        const auto Found = WorldScripts.FindRef(Key);
        if (!Found) continue;
        FString Error;
        Found->VM.InvokeEvent(EventStr, Found->MaxStepsPerTick, Error);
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
            const auto Found = WorldScripts.FindRef(Key);
            if (!Found) continue;
            FString Error;
            if (Found->VM.InvokeInteract(Handle, Found->MaxStepsPerTick, Error))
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
            const auto Found = WorldScripts.FindRef(Key);
            if (!Found) continue;
            FString Error;
            if (Found->VM.InvokeOverlap(Handle, bEnter, Found->MaxStepsPerTick, Error))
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
    Params.bReturnPhysicalMaterial = true;
    Params.bReturnFaceIndex = true;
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

    // Resolve hit material name and user-defined material/component tags generically.
    if (UPrimitiveComponent* HitComp = Hit.GetComponent(); IsValid(HitComp))
    {
        int32 SectionIndex = INDEX_NONE;
        UMaterialInterface* HitMat = nullptr;
        if (Hit.FaceIndex != INDEX_NONE)
        {
            HitMat = HitComp->GetMaterialFromCollisionFaceIndex(Hit.FaceIndex, SectionIndex);
        }
        if (const UMeshComponent* MeshComp = Cast<UMeshComponent>(HitComp))
        {
            const TArray<FName> SlotNames = MeshComp->GetMaterialSlotNames();
            if (SlotNames.IsValidIndex(SectionIndex) && !SlotNames[SectionIndex].IsNone())
            {
                OutHit.Material = SlotNames[SectionIndex].ToString();
            }
            else if (SlotNames.Num() == 1 && !SlotNames[0].IsNone())
            {
                OutHit.Material = SlotNames[0].ToString();
            }
        }
        if (OutHit.Material.IsEmpty())
        {
            if (!IsValid(HitMat))
            {
                HitMat = HitComp->GetMaterial(SectionIndex != INDEX_NONE ? SectionIndex : 0);
            }
            if (IsValid(HitMat))
            {
                OutHit.Material = HitMat->GetName();
            }
        }
        if (const UV3DTagSubsystem* TagSys = World->GetSubsystem<UV3DTagSubsystem>())
        {
            if (!OutHit.Material.IsEmpty())
            {
                TagSys->GetGlobalMaterialTags(OutHit.Material, OutHit.Tags);
            }
            TagSys->GetComponentTags(HitComp, OutHit.Tags);
        }
    }

    if (FV3DRuntimeServices::ResolveHitPhysicalMaterial)
    {
        FV3DRuntimeServices::ResolveHitPhysicalMaterial(World, Hit, OutHit.PhysicalMaterial, OutHit.PhysicalMaterialTags);
    }
    else if (Hit.PhysMaterial.IsValid())
    {
        OutHit.PhysicalMaterial = Hit.PhysMaterial->GetName();
    }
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

template <typename FnType>
bool UV3DScriptSubsystem::ForEachGroupActor(uint32 ModelHandle, FnType&& Fn) const
{
    const FModelHandleEntry* Entry = ModelHandles.Find(ModelHandle);
    if (!Entry) return false;
    TArray<AActor*, TInlineAllocator<16>> Actors;
    if (const TArray<uint32>* Group = PrototypeInstances.Find(Entry->PrototypeHandle))
    {
        Actors.Reserve(Group->Num());
        for (const uint32 H : *Group)
        {
            if (AActor* Actor = ResolveModelHandle(H); IsValid(Actor))
            {
                Actors.Add(Actor);
            }
        }
    }
    else if (AActor* Actor = Entry->Actor.Get(); IsValid(Actor))
    {
        Actors.Add(Actor);
    }
    bool bAny = false;
    for (AActor* Actor : Actors)
    {
        if (IsValid(Actor))
        {
            bAny |= Fn(Actor);
        }
    }
    return bAny;
}

bool UV3DScriptSubsystem::SetModelGroupVisible(uint32 ModelHandle, bool bVisible)
{
    return ForEachGroupActor(ModelHandle, [bVisible](AActor* Actor)
    {
        Actor->SetActorHiddenInGame(!bVisible);
        return true;
    });
}

bool UV3DScriptSubsystem::GetModelGroupVisible(uint32 ModelHandle) const
{
    AActor* Actor = ResolveModelHandle(ModelHandle);
    return IsValid(Actor) ? !Actor->IsHidden() : false;
}

bool UV3DScriptSubsystem::SetModelGroupCollision(uint32 ModelHandle, bool bEnabled)
{
    return ForEachGroupActor(ModelHandle, [bEnabled](AActor* Actor)
    {
        Actor->SetActorEnableCollision(bEnabled);
        return true;
    });
}

bool UV3DScriptSubsystem::GetModelGroupCollision(uint32 ModelHandle) const
{
    AActor* Actor = ResolveModelHandle(ModelHandle);
    return IsValid(Actor) ? Actor->GetActorEnableCollision() : false;
}

bool UV3DScriptSubsystem::SetModelGroupMaterial(uint32 ModelHandle, int32 SlotIndex, const FString& MaterialRef)
{
    return ForEachGroupActor(ModelHandle, [this, SlotIndex, &MaterialRef](AActor* Actor)
    {
        return ApplyActorMaterial(Actor, SlotIndex, MaterialRef);
    });
}

bool UV3DScriptSubsystem::SetModelGroupMaterialScalar(uint32 ModelHandle, int32 SlotIndex, const FString& ParamName, float Value)
{
    return ForEachGroupActor(ModelHandle, [this, SlotIndex, &ParamName, Value](AActor* Actor)
    {
        return ApplyActorMaterialScalar(Actor, SlotIndex, ParamName, Value);
    });
}

bool UV3DScriptSubsystem::SetModelGroupMaterialColor(uint32 ModelHandle, int32 SlotIndex, const FString& ParamName, const FLinearColor& Color)
{
    return ForEachGroupActor(ModelHandle, [this, SlotIndex, &ParamName, &Color](AActor* Actor)
    {
        return ApplyActorMaterialColor(Actor, SlotIndex, ParamName, Color);
    });
}

bool UV3DScriptSubsystem::PlayModelGroupAnimation(uint32 ModelHandle, const FString& AnimName, bool bLoop, float PlayRate,
    float BlendTime, float Weight, int32 Layer)
{
    return ForEachGroupActor(ModelHandle, [this, &AnimName, bLoop, PlayRate, BlendTime, Weight, Layer](AActor* Actor)
    {
        return ApplyActorPlayAnimation(Actor, AnimName, bLoop, PlayRate, BlendTime, Weight, Layer);
    });
}

bool UV3DScriptSubsystem::BlendModelGroupAnimation(uint32 ModelHandle, const FString& AnimName, float Weight, float BlendTime,
    bool bLoop, float PlayRate, int32 Layer)
{
    return ForEachGroupActor(ModelHandle, [this, &AnimName, Weight, BlendTime, bLoop, PlayRate, Layer](AActor* Actor)
    {
        return ApplyActorBlendAnimation(Actor, AnimName, Weight, BlendTime, bLoop, PlayRate, Layer);
    });
}

bool UV3DScriptSubsystem::StopModelGroupAnimation(uint32 ModelHandle, float BlendOutTime, int32 Layer)
{
    return ForEachGroupActor(ModelHandle, [this, BlendOutTime, Layer](AActor* Actor)
    {
        return ApplyActorStopAnimation(Actor, BlendOutTime, Layer);
    });
}

bool UV3DScriptSubsystem::SetModelGroupAnimationRate(uint32 ModelHandle, float PlayRate, int32 Layer)
{
    return ForEachGroupActor(ModelHandle, [this, PlayRate, Layer](AActor* Actor)
    {
        return ApplyActorAnimationRate(Actor, PlayRate, Layer);
    });
}

bool UV3DScriptSubsystem::SetModelGroupAnimationWeight(uint32 ModelHandle, float Weight, float BlendTime, int32 Layer)
{
    return ForEachGroupActor(ModelHandle, [this, Weight, BlendTime, Layer](AActor* Actor)
    {
        return ApplyActorAnimationWeight(Actor, Weight, BlendTime, Layer);
    });
}

bool UV3DScriptSubsystem::AddModelGroupAnimationNotify(uint32 ModelHandle, const FString& AnimName, float TriggerTime,
    const FString& NotifyType, const FString& Payload, bool bNormalized, float Volume, float Pitch)
{
    return ForEachGroupActor(ModelHandle, [this, &AnimName, TriggerTime, &NotifyType, &Payload, bNormalized, Volume, Pitch](AActor* Actor)
    {
        return ApplyActorAddAnimationNotify(Actor, AnimName, TriggerTime, NotifyType, Payload, bNormalized, Volume, Pitch);
    });
}

bool UV3DScriptSubsystem::ClearModelGroupAnimationNotifies(uint32 ModelHandle, const FString& AnimName)
{
    return ForEachGroupActor(ModelHandle, [this, &AnimName](AActor* Actor)
    {
        return ApplyActorClearAnimationNotifies(Actor, AnimName);
    });
}

int32 UV3DScriptSubsystem::GetModelGroupAnimationNotifyCount(uint32 ModelHandle, const FString& AnimName) const
{
    AActor* Actor = ResolveModelHandle(ModelHandle);
    return GetActorAnimationNotifyCount(Actor, AnimName);
}

void UV3DScriptSubsystem::SetProjectConfigJson(const TSharedPtr<FJsonObject>& InConfig)
{
    ProjectConfigJson = InConfig;
    bProjectConfigInitialized = InConfig.IsValid();
}

void UV3DScriptSubsystem::EnsureProjectConfigLoaded() const
{
    if (bProjectConfigInitialized && ProjectConfigJson.IsValid())
    {
        return;
    }
    UWorld* World = GetWorld();
    if (IsValid(World) && FV3DRuntimeServices::GetProjectJsonString)
    {
        const FString JsonText = FV3DRuntimeServices::GetProjectJsonString(World);
        if (!JsonText.IsEmpty())
        {
            TSharedPtr<FJsonObject> Parsed;
            const TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(JsonText);
            if (FJsonSerializer::Deserialize(Reader, Parsed) && Parsed.IsValid())
            {
                ProjectConfigJson = Parsed;
                bProjectConfigInitialized = true;
                return;
            }
        }
    }
    if (!ProjectConfigJson.IsValid())
    {
        ProjectConfigJson = MakeShared<FJsonObject>();
    }
    bProjectConfigInitialized = true;
}

TSharedPtr<FJsonObject> UV3DScriptSubsystem::GetProjectConfigJson() const
{
    EnsureProjectConfigLoaded();
    return ProjectConfigJson;
}

FString UV3DScriptSubsystem::GetProjectConfigJsonString() const
{
    EnsureProjectConfigLoaded();
    if (!ProjectConfigJson.IsValid()) return FString();
    FString Out;
    const TSharedRef<TJsonWriter<>> Writer = TJsonWriterFactory<>::Create(&Out);
    FJsonSerializer::Serialize(ProjectConfigJson.ToSharedRef(), Writer);
    return Out;
}

TSharedPtr<FJsonValue> UV3DScriptSubsystem::GetProjectConfigValue(const FString& DotPath) const
{
    EnsureProjectConfigLoaded();
    if (!ProjectConfigJson.IsValid()) return nullptr;
    const FString Trimmed = DotPath.TrimStartAndEnd();
    if (Trimmed.IsEmpty())
    {
        return MakeShared<FJsonValueObject>(ProjectConfigJson);
    }

    TArray<FString> Segments;
    Trimmed.ParseIntoArray(Segments, TEXT("."), true);
    if (Segments.IsEmpty()) return nullptr;

    TSharedPtr<FJsonObject> CurrentObj = ProjectConfigJson;
    for (int32 i = 0; i < Segments.Num(); ++i)
    {
        if (!CurrentObj.IsValid()) return nullptr;
        const FString& Seg = Segments[i];
        TSharedPtr<FJsonValue> Found = CurrentObj->TryGetField(Seg);
        if (!Found.IsValid())
        {
            for (const auto& Pair : CurrentObj->Values)
            {
                if (FCString::Stricmp(*Pair.Key, *Seg) == 0)
                {
                    Found = Pair.Value;
                    break;
                }
            }
        }
        if (!Found.IsValid()) return nullptr;
        if (i + 1 == Segments.Num()) return Found;
        if (Found->Type != EJson::Object) return nullptr;
        CurrentObj = Found->AsObject();
    }
    return nullptr;
}

bool UV3DScriptSubsystem::SetProjectConfigValue(const FString& DotPath, const TSharedPtr<FJsonValue>& NewValue,
    bool bAutoApply, FString* OutError)
{
    EnsureProjectConfigLoaded();
    if (!ProjectConfigJson.IsValid())
    {
        ProjectConfigJson = MakeShared<FJsonObject>();
    }
    const FString Trimmed = DotPath.TrimStartAndEnd();
    if (Trimmed.IsEmpty())
    {
        if (OutError) *OutError = TEXT("Project config path cannot be empty.");
        return false;
    }

    TArray<FString> Segments;
    Trimmed.ParseIntoArray(Segments, TEXT("."), true);
    if (Segments.IsEmpty())
    {
        if (OutError) *OutError = TEXT("Invalid project config path.");
        return false;
    }

    TSharedPtr<FJsonObject> CurrentObj = ProjectConfigJson;
    for (int32 i = 0; i < Segments.Num() - 1; ++i)
    {
        const FString& Seg = Segments[i];
        FString MatchedKey = Seg;
        TSharedPtr<FJsonValue> Existing;
        for (const auto& Pair : CurrentObj->Values)
        {
            if (FCString::Stricmp(*Pair.Key, *Seg) == 0)
            {
                MatchedKey = FString(*Pair.Key);
                Existing = Pair.Value;
                break;
            }
        }
        if (Existing.IsValid() && Existing->Type == EJson::Object)
        {
            CurrentObj = Existing->AsObject();
        }
        else
        {
            TSharedPtr<FJsonObject> ChildObj = MakeShared<FJsonObject>();
            CurrentObj->SetObjectField(MatchedKey, ChildObj);
            CurrentObj = ChildObj;
        }
    }

    const FString& LeafSeg = Segments.Last();
    FString LeafKey = LeafSeg;
    for (const auto& Pair : CurrentObj->Values)
    {
        if (FCString::Stricmp(*Pair.Key, *LeafSeg) == 0)
        {
            LeafKey = FString(*Pair.Key);
            break;
        }
    }

    if (!NewValue.IsValid() || NewValue->Type == EJson::Null)
    {
        CurrentObj->RemoveField(LeafKey);
    }
    else
    {
        CurrentObj->SetField(LeafKey, NewValue);
    }

    if (bAutoApply)
    {
        FString ApplyErr;
        if (!ApplyProjectConfigJson(ApplyErr))
        {
            if (OutError) *OutError = ApplyErr;
            return false;
        }
    }
    return true;
}

bool UV3DScriptSubsystem::ApplyProjectConfigJson(FString& OutError)
{
    EnsureProjectConfigLoaded();
    if (!ProjectConfigJson.IsValid())
    {
        OutError = TEXT("No project configuration loaded.");
        return false;
    }
    UWorld* World = GetWorld();
    if (IsValid(World) && FV3DRuntimeServices::ApplyProjectJsonConfig)
    {
        return FV3DRuntimeServices::ApplyProjectJsonConfig(World, ProjectConfigJson, OutError);
    }
    return true;
}

void UV3DScriptSubsystem::RegisterMountedModule(const FV3DRuntimeModuleSummary& Summary, const FString& ConfigJson)
{
    for (FV3DRuntimeModuleSummary& Existing : NativeMountedModules)
    {
        if (Existing.UUID.Equals(Summary.UUID, ESearchCase::IgnoreCase))
        {
            Existing = Summary;
            if (!ConfigJson.IsEmpty())
            {
                NativeMountedJsonByUuid.Add(Summary.UUID.ToLower(), ConfigJson);
            }
            return;
        }
    }
    NativeMountedModules.Add(Summary);
    if (!ConfigJson.IsEmpty())
    {
        NativeMountedJsonByUuid.Add(Summary.UUID.ToLower(), ConfigJson);
    }
}

void UV3DScriptSubsystem::RegisterMountedModuleAsset(const FV3DRuntimeAssetSummary& Asset, const FString& AssetJson)
{
    for (FV3DRuntimeAssetSummary& Existing : NativeMountedAssets)
    {
        if (Existing.UUID.Equals(Asset.UUID, ESearchCase::IgnoreCase))
        {
            Existing = Asset;
            if (!AssetJson.IsEmpty())
            {
                NativeMountedJsonByUuid.Add(Asset.UUID.ToLower(), AssetJson);
            }
            return;
        }
    }
    NativeMountedAssets.Add(Asset);
    if (!AssetJson.IsEmpty())
    {
        NativeMountedJsonByUuid.Add(Asset.UUID.ToLower(), AssetJson);
    }
}

void UV3DScriptSubsystem::ClearMountedModules()
{
    NativeMountedModules.Empty();
    NativeMountedAssets.Empty();
    NativeMountedJsonByUuid.Empty();
}

TArray<FV3DRuntimeModuleSummary> UV3DScriptSubsystem::GetMountedModules() const
{
    UWorld* World = GetWorld();
    if (IsValid(World) && FV3DRuntimeServices::GetMountedModules)
    {
        TArray<FV3DRuntimeModuleSummary> HostMods = FV3DRuntimeServices::GetMountedModules(World);
        if (HostMods.Num() > 0 || NativeMountedModules.IsEmpty())
        {
            return HostMods;
        }
    }
    return NativeMountedModules;
}

TArray<FV3DRuntimeAssetSummary> UV3DScriptSubsystem::GetMountedModuleAssets(const FString& ModuleUuidFilter, const FString& CategoryFilter) const
{
    UWorld* World = GetWorld();
    if (IsValid(World) && FV3DRuntimeServices::GetMountedModuleAssets)
    {
        TArray<FV3DRuntimeAssetSummary> HostAssets = FV3DRuntimeServices::GetMountedModuleAssets(World, ModuleUuidFilter, CategoryFilter);
        if (HostAssets.Num() > 0 || NativeMountedAssets.IsEmpty())
        {
            return HostAssets;
        }
    }

    TArray<FV3DRuntimeAssetSummary> Out;
    const FString ModFilter = ModuleUuidFilter.TrimStartAndEnd();
    const FString CatLower = CategoryFilter.TrimStartAndEnd().ToLower();
    for (const FV3DRuntimeAssetSummary& Row : NativeMountedAssets)
    {
        if (!ModFilter.IsEmpty() && !Row.ModuleUUID.Equals(ModFilter, ESearchCase::IgnoreCase))
        {
            continue;
        }
        if (!CatLower.IsEmpty() && CatLower != TEXT("all"))
        {
            if (CatLower == TEXT("sound") && !Row.AssetType.Equals(TEXT("Sound"), ESearchCase::IgnoreCase)) continue;
            if (CatLower == TEXT("model") && !Row.AssetType.Equals(TEXT("Model"), ESearchCase::IgnoreCase)) continue;
            if (CatLower == TEXT("vehicle") && Row.VehicleType.IsEmpty()) continue;
            if ((CatLower == TEXT("character") || CatLower == TEXT("humanoid"))
                && !Row.DynamicType.Equals(TEXT("Humanoid"), ESearchCase::IgnoreCase)) continue;
        }
        Out.Add(Row);
    }
    return Out;
}

FString UV3DScriptSubsystem::GetMountedModuleJson(const FString& TargetUuid) const
{
    UWorld* World = GetWorld();
    if (IsValid(World) && FV3DRuntimeServices::GetMountedModuleJson)
    {
        const FString HostJson = FV3DRuntimeServices::GetMountedModuleJson(World, TargetUuid);
        if (!HostJson.IsEmpty())
        {
            return HostJson;
        }
    }
    if (const FString* Found = NativeMountedJsonByUuid.Find(TargetUuid.TrimStartAndEnd().ToLower()))
    {
        return *Found;
    }
    return FString();
}

void UV3DScriptSubsystem::RegisterExposedDataObject(const FString& Name, UObject* Object)
{
    const FString Trimmed = Name.TrimStartAndEnd();
    if (Trimmed.IsEmpty() || !IsValid(Object)) return;
    NativeExposedDataObjects.Add(Trimmed, Object);
}

void UV3DScriptSubsystem::UnregisterExposedDataObject(const FString& Name)
{
    NativeExposedDataObjects.Remove(Name.TrimStartAndEnd());
}

TMap<FString, UObject*> UV3DScriptSubsystem::GetExposedDataObjects() const
{
    TMap<FString, UObject*> Out;
    UWorld* World = GetWorld();
    if (IsValid(World) && FV3DRuntimeServices::GetExposedDataObjects)
    {
        Out = FV3DRuntimeServices::GetExposedDataObjects(World);
    }
    for (const TPair<FString, TWeakObjectPtr<UObject>>& Pair : NativeExposedDataObjects)
    {
        if (UObject* Obj = Pair.Value.Get(); IsValid(Obj) && !Out.Contains(Pair.Key))
        {
            Out.Add(Pair.Key, Obj);
        }
    }
    return Out;
}

void UV3DScriptSubsystem::NotifyDataObjectModified(const FString& ObjectName, UObject* Object, const FString& PropertyPath)
{
    UWorld* World = GetWorld();
    if (IsValid(World) && FV3DRuntimeServices::NotifyDataObjectModified)
    {
        FV3DRuntimeServices::NotifyDataObjectModified(World, ObjectName, Object, PropertyPath);
    }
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

bool UV3DScriptSubsystem::ApplyActorPlayAnimation(AActor* Actor, const FString& AnimName, bool bLoop, float PlayRate,
    float BlendTime, float Weight, int32 Layer)
{
    if (!IsValid(Actor)) return false;
    const float SafeRate = FMath::IsFinite(PlayRate) ? FMath::Clamp(PlayRate, -10.0f, 10.0f) : 1.0f;
    const float SafeBlend = FMath::IsFinite(BlendTime) ? FMath::Clamp(BlendTime, 0.0f, 5.0f) : 0.25f;
    const float SafeWeight = FMath::IsFinite(Weight) ? FMath::Clamp(Weight, 0.0f, 1.0f) : 1.0f;
    if (FV3DRuntimeServices::PlayActorAnimation
        && FV3DRuntimeServices::PlayActorAnimation(Actor, AnimName, bLoop, SafeRate, SafeBlend, SafeWeight, Layer))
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

bool UV3DScriptSubsystem::ApplyActorBlendAnimation(AActor* Actor, const FString& AnimName, float Weight, float BlendTime,
    bool bLoop, float PlayRate, int32 Layer)
{
    if (!IsValid(Actor)) return false;
    const float SafeWeight = FMath::IsFinite(Weight) ? FMath::Clamp(Weight, 0.0f, 1.0f) : 1.0f;
    const float SafeBlend = FMath::IsFinite(BlendTime) ? FMath::Clamp(BlendTime, 0.0f, 5.0f) : 0.25f;
    const float SafeRate = FMath::IsFinite(PlayRate) ? FMath::Clamp(PlayRate, -10.0f, 10.0f) : 1.0f;
    if (FV3DRuntimeServices::BlendActorAnimation
        && FV3DRuntimeServices::BlendActorAnimation(Actor, AnimName, SafeWeight, SafeBlend, bLoop, SafeRate, Layer))
    {
        return true;
    }
    return ApplyActorPlayAnimation(Actor, AnimName, bLoop, SafeRate, SafeBlend, SafeWeight, Layer);
}

bool UV3DScriptSubsystem::ApplyActorStopAnimation(AActor* Actor, float BlendOutTime, int32 Layer)
{
    if (!IsValid(Actor)) return false;
    const float SafeBlend = FMath::IsFinite(BlendOutTime) ? FMath::Clamp(BlendOutTime, 0.0f, 5.0f) : 0.25f;
    if (FV3DRuntimeServices::StopActorAnimation && FV3DRuntimeServices::StopActorAnimation(Actor, SafeBlend, Layer))
    {
        return true;
    }
    USkeletalMeshComponent* SkelComp = Actor->FindComponentByClass<USkeletalMeshComponent>();
    if (!IsValid(SkelComp)) return false;
    SkelComp->Stop();
    return true;
}

bool UV3DScriptSubsystem::ApplyActorAnimationRate(AActor* Actor, float PlayRate, int32 Layer)
{
    if (!IsValid(Actor) || !FMath::IsFinite(PlayRate)) return false;
    const float SafeRate = FMath::Clamp(PlayRate, -10.0f, 10.0f);
    if (FV3DRuntimeServices::SetActorAnimationRate && FV3DRuntimeServices::SetActorAnimationRate(Actor, SafeRate, Layer))
    {
        return true;
    }
    USkeletalMeshComponent* SkelComp = Actor->FindComponentByClass<USkeletalMeshComponent>();
    if (!IsValid(SkelComp)) return false;
    SkelComp->SetPlayRate(SafeRate);
    return true;
}

bool UV3DScriptSubsystem::ApplyActorAnimationWeight(AActor* Actor, float Weight, float BlendTime, int32 Layer)
{
    if (!IsValid(Actor) || !FMath::IsFinite(Weight)) return false;
    const float SafeWeight = FMath::Clamp(Weight, 0.0f, 1.0f);
    const float SafeBlend = FMath::IsFinite(BlendTime) ? FMath::Clamp(BlendTime, 0.0f, 5.0f) : 0.20f;
    return FV3DRuntimeServices::SetActorAnimationWeight
        && FV3DRuntimeServices::SetActorAnimationWeight(Actor, SafeWeight, SafeBlend, Layer);
}

bool UV3DScriptSubsystem::ApplyActorAddAnimationNotify(AActor* Actor, const FString& AnimName, float TriggerTime,
    const FString& NotifyType, const FString& Payload, bool bNormalized, float Volume, float Pitch)
{
    if (!IsValid(Actor) || AnimName.TrimStartAndEnd().IsEmpty() || !FMath::IsFinite(TriggerTime))
    {
        return false;
    }
    const float SafeVol = FMath::IsFinite(Volume) ? FMath::Clamp(Volume, 0.0f, 4.0f) : 1.0f;
    const float SafePitch = FMath::IsFinite(Pitch) ? FMath::Clamp(Pitch, 0.1f, 4.0f) : 1.0f;
    const FString SafeType = NotifyType.TrimStartAndEnd().IsEmpty() ? TEXT("footstep") : NotifyType.TrimStartAndEnd();
    if (FV3DRuntimeServices::AddActorAnimationNotify
        && FV3DRuntimeServices::AddActorAnimationNotify(Actor, AnimName, TriggerTime, SafeType, Payload, bNormalized, SafeVol, SafePitch))
    {
        return true;
    }

    // V3DRuntime-native fallback for standalone skeletal meshes without V3DSimulator's UEntityAnimInstance.
    FNativeAnimNotifyTrack& Track = NativeAnimNotifies.FindOrAdd(FObjectKey(Actor));
    Track.Actor = Actor;
    FNativeAnimNotify Entry;
    Entry.AnimName = AnimName.TrimStartAndEnd();
    Entry.NotifyType = SafeType.ToLower();
    Entry.Payload = Payload.TrimStartAndEnd();
    Entry.TriggerTime = bNormalized ? FMath::Clamp(TriggerTime, 0.0f, 1.0f) : FMath::Max(0.0f, TriggerTime);
    Entry.bNormalized = bNormalized;
    Entry.Volume = SafeVol;
    Entry.Pitch = SafePitch;
    Track.Notifies.Add(MoveTemp(Entry));
    return true;
}

bool UV3DScriptSubsystem::ApplyActorClearAnimationNotifies(AActor* Actor, const FString& AnimName)
{
    if (!IsValid(Actor)) return false;
    bool bCleared = false;
    if (FV3DRuntimeServices::ClearActorAnimationNotifies)
    {
        bCleared = FV3DRuntimeServices::ClearActorAnimationNotifies(Actor, AnimName);
    }
    const FObjectKey Key(Actor);
    if (FNativeAnimNotifyTrack* Track = NativeAnimNotifies.Find(Key))
    {
        const FString Trimmed = AnimName.TrimStartAndEnd();
        if (Trimmed.IsEmpty())
        {
            NativeAnimNotifies.Remove(Key);
        }
        else
        {
            Track->Notifies.RemoveAll([&Trimmed](const FNativeAnimNotify& N)
            {
                return N.AnimName.Equals(Trimmed, ESearchCase::IgnoreCase);
            });
            if (Track->Notifies.IsEmpty())
            {
                NativeAnimNotifies.Remove(Key);
            }
        }
        bCleared = true;
    }
    return bCleared;
}

int32 UV3DScriptSubsystem::GetActorAnimationNotifyCount(AActor* Actor, const FString& AnimName) const
{
    if (!IsValid(Actor)) return 0;
    if (FV3DRuntimeServices::GetActorAnimationNotifyCount)
    {
        const int32 HostCount = FV3DRuntimeServices::GetActorAnimationNotifyCount(Actor, AnimName);
        if (HostCount > 0) return HostCount;
    }
    if (const FNativeAnimNotifyTrack* Track = NativeAnimNotifies.Find(FObjectKey(Actor)))
    {
        const FString Trimmed = AnimName.TrimStartAndEnd();
        if (Trimmed.IsEmpty()) return Track->Notifies.Num();
        int32 Count = 0;
        for (const FNativeAnimNotify& N : Track->Notifies)
        {
            if (N.AnimName.Equals(Trimmed, ESearchCase::IgnoreCase)) ++Count;
        }
        return Count;
    }
    return 0;
}

void UV3DScriptSubsystem::TickNativeAnimationNotifies(float DeltaTime)
{
    (void)DeltaTime;
    for (auto It = NativeAnimNotifies.CreateIterator(); It; ++It)
    {
        AActor* Actor = It.Value().Actor.Get();
        if (!IsValid(Actor) || Actor->IsActorBeingDestroyed())
        {
            It.RemoveCurrent();
            continue;
        }
        USkeletalMeshComponent* SkelComp = Actor->FindComponentByClass<USkeletalMeshComponent>();
        if (!IsValid(SkelComp) || !SkelComp->IsPlaying())
        {
            It.Value().LastPlayPos = -1.0f;
            continue;
        }
        const float CurPos = SkelComp->GetPosition();
        const float PrevPos = It.Value().LastPlayPos;
        It.Value().LastPlayPos = CurPos;
        if (PrevPos < 0.0f) continue;

        const float PlayLen = (SkelComp->AnimationData.AnimToPlay != nullptr)
            ? SkelComp->AnimationData.AnimToPlay->GetPlayLength() : 0.0f;
        if (PlayLen <= KINDA_SMALL_NUMBER) continue;

        const bool bWrapped = CurPos < PrevPos;
        for (const FNativeAnimNotify& N : It.Value().Notifies)
        {
            const float TriggerSec = N.bNormalized ? (N.TriggerTime * PlayLen) : FMath::Clamp(N.TriggerTime, 0.0f, PlayLen);
            const bool bCrossed = bWrapped
                ? ((TriggerSec > PrevPos && TriggerSec <= PlayLen) || (TriggerSec >= 0.0f && TriggerSec <= CurPos))
                : (TriggerSec > PrevPos && TriggerSec <= CurPos);
            if (!bCrossed) continue;

            if (N.NotifyType == TEXT("sound") && !N.Payload.IsEmpty())
            {
                PlaySoundAt(N.Payload, Actor->GetActorLocation());
            }
            else if (N.NotifyType == TEXT("event") && !N.Payload.IsEmpty())
            {
                DispatchEvent(FName(*N.Payload));
            }
        }
    }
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
    for (auto It = ModelHandles.CreateIterator(); It; ++It)
    {
        if (It.Value().Actor.Get() == Actor)
        {
            PrototypeInstances.Remove(It.Key());
            It.RemoveCurrent();
        }
    }
    const bool bDestroyed = Actor->Destroy();
    PruneStaleEntries();
    return bDestroyed;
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
    if (!World->IsPaused())
    {
        if (USoundBase* Sound = LoadObject<USoundBase>(nullptr, *SoundName); IsValid(Sound))
        {
            if (UAudioComponent* Comp = UGameplayStatics::CreateSound2D(World, Sound, SafeVol, SafePitch, 0.0f, nullptr, false, true))
            {
                Comp->bIsUISound = false;
                Comp->Play();
            }
            return true;
        }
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
    RuntimeTimeOfDayHours = Normalized;
    if (FV3DRuntimeServices::SetTimeOfDay)
    {
        return FV3DRuntimeServices::SetTimeOfDay(World, Normalized);
    }
    return true;
}

double UV3DScriptSubsystem::GetTimeOfDay() const
{
    UWorld* World = GetWorld();
    if (World && FV3DRuntimeServices::GetTimeOfDay)
    {
        return FV3DRuntimeServices::GetTimeOfDay(World);
    }
    return RuntimeTimeOfDayHours;
}

bool UV3DScriptSubsystem::SetWeather(const FString& WeatherType, float Intensity)
{
    UWorld* World = GetWorld();
    if (!World || WeatherType.IsEmpty()) return false;
    const float SafeIntensity = FMath::IsFinite(Intensity) ? FMath::Clamp(Intensity, 0.0f, 1.0f) : 0.5f;
    RuntimeWeatherType = WeatherType;
    RuntimeWeatherIntensity = SafeIntensity;
    if (FV3DRuntimeServices::SetWeather)
    {
        return FV3DRuntimeServices::SetWeather(World, WeatherType, SafeIntensity);
    }
    return true;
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
    for (auto It = ModelHandles.CreateIterator(); It; ++It)
    {
        if (!It.Value().Actor.IsValid())
        {
            PrototypeInstances.Remove(It.Key());
            It.RemoveCurrent();
        }
    }
    for (auto It = ModelLookupCache.CreateIterator(); It; ++It)
    {
        if (!ModelHandles.Contains(It.Value()))
        {
            It.RemoveCurrent();
        }
    }
    for (auto It = SpawnedActors.CreateIterator(); It; ++It)
    {
        if (!It.Value().IsValid())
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

float UV3DScriptSubsystem::GetPlayerStrength() const
{
    if (UWorld* W = GetWorld(); W && FV3DRuntimeServices::GetPlayerStrength)
    {
        return FV3DRuntimeServices::GetPlayerStrength(W);
    }
    return static_cast<float>(GetPlayerStatus(TEXT("strength"), 1.0));
}

bool UV3DScriptSubsystem::SetPlayerStrength(float Strength)
{
    if (!FMath::IsFinite(Strength) || Strength < 0.0f) return false;
    const float Clamped = FMath::Clamp(Strength, 0.0f, 100.0f);
    SetPlayerStatus(TEXT("strength"), Clamped);
    if (UWorld* W = GetWorld(); W && FV3DRuntimeServices::SetPlayerStrength)
    {
        return FV3DRuntimeServices::SetPlayerStrength(W, Clamped);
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

// ============================================================================
// World Lifecycle (`system.main()`), Model DeltaTime, Camera, Storage, Physics
// ============================================================================

void UV3DScriptSubsystem::NotifyWorldLoadBegin()
{
    bWorldLoadComplete = false;
    bWorldShutdownNotified = false;
    PendingWorldLoadChatMessages.Reset();
    for (const TWeakObjectPtr<UV3DScriptComponent>& WeakComp : RegisteredComponents)
    {
        if (UV3DScriptComponent* Comp = WeakComp.Get(); IsValid(Comp))
        {
            Comp->SetComponentTickEnabled(false);
        }
    }
    RefreshTickState();
}

void UV3DScriptSubsystem::NotifyWorldLoadComplete()
{
    if (bWorldLoadComplete) return;
    bWorldLoadComplete = true;
    bWorldShutdownNotified = false;
    if (!WorldScripts.IsEmpty() || !RegisteredComponents.IsEmpty())
    {
        UE_LOG(LogV3DScript, Display,
            TEXT("[V3DScript] World load complete: invoking start() on %d world script(s) and %d component(s)."),
            WorldScripts.Num(), RegisteredComponents.Num());
    }

    if (!PendingWorldLoadChatMessages.IsEmpty())
    {
        TArray<FString> QueuedMessages = MoveTemp(PendingWorldLoadChatMessages);
        PendingWorldLoadChatMessages.Reset();
        for (const FString& Queued : QueuedMessages)
        {
            if (OnChatMessage.IsBound())
            {
                OnChatMessage.Broadcast(Queued);
            }
            else
            {
                UE_LOG(LogV3DScript, Log, TEXT("[Chat] %s"), *Queued);
            }
        }
    }

    TArray<FName> Keys;
    WorldScripts.GetKeys(Keys);
    Keys.Sort(FNameLexicalLess());
    for (const FName Key : Keys)
    {
        const auto Entry = WorldScripts.FindRef(Key);
        if (Entry)
        {
            FString StartErr;
            if (!Entry->VM.InvokeStart(Entry->MaxStepsPerTick, StartErr))
            {
                UE_LOG(LogV3DScript, Warning, TEXT("Lua world script '%s' start error: %s"),
                    *Key.ToString(), *StartErr);
            }
        }
        // A replacement runs its own start sequence.
        if (Entry && WorldScripts.FindRef(Key) == Entry)
        {
            FString Err;
            if (!Entry->VM.InvokeSystemStart(Entry->MaxStepsPerTick, Err))
            {
                UE_LOG(LogV3DScript, Warning, TEXT("Lua world script '%s' system.start error: %s"),
                    *Key.ToString(), *Err);
            }
        }
    }

    // Dispatch deferred start() / system.main().start() and enable ticking on actor script components.
    TArray<TWeakObjectPtr<UV3DScriptComponent>> CompSnapshot = RegisteredComponents;
    for (const TWeakObjectPtr<UV3DScriptComponent>& WeakComp : CompSnapshot)
    {
        if (UV3DScriptComponent* Comp = WeakComp.Get(); IsValid(Comp))
        {
            Comp->HandleWorldLoadComplete();
        }
    }
    RefreshTickState();
}

void UV3DScriptSubsystem::NotifyWorldShutdownBegin()
{
    if (bWorldShutdownNotified) return;
    bWorldShutdownNotified = true;

    TArray<FName> Keys;
    WorldScripts.GetKeys(Keys);
    for (const FName Key : Keys)
    {
        if (const auto Entry = WorldScripts.FindRef(Key))
        {
            FString Err;
            if (!Entry->VM.InvokeSystemDestroy(Entry->MaxStepsPerTick, Err))
            {
                UE_LOG(LogV3DScript, Warning, TEXT("Lua world script '%s' system.destroy error: %s"),
                    *Key.ToString(), *Err);
            }
        }
    }
}

double UV3DScriptSubsystem::GetModelDeltaTime(uint32 ModelHandle) const
{
    if (const AActor* Actor = ResolveModelHandle(ModelHandle))
    {
        return LastDeltaTime * static_cast<double>(Actor->CustomTimeDilation);
    }
    return LastDeltaTime;
}

FVector UV3DScriptSubsystem::GetCameraPosition() const
{
    UWorld* World = GetWorld();
    if (!World) return FVector::ZeroVector;
    if (APlayerController* PC = UGameplayStatics::GetPlayerController(World, 0))
    {
        if (APlayerCameraManager* CamMgr = PC->PlayerCameraManager)
        {
            return CamMgr->GetCameraLocation();
        }
    }
    return FVector::ZeroVector;
}

FVector UV3DScriptSubsystem::GetCameraRotationDeg() const
{
    UWorld* World = GetWorld();
    if (!World) return FVector::ZeroVector;
    if (APlayerController* PC = UGameplayStatics::GetPlayerController(World, 0))
    {
        if (APlayerCameraManager* CamMgr = PC->PlayerCameraManager)
        {
            const FRotator R = CamMgr->GetCameraRotation();
            return FVector(R.Pitch, R.Yaw, R.Roll);
        }
    }
    return FVector::ZeroVector;
}

float UV3DScriptSubsystem::GetCameraFOV() const
{
    UWorld* World = GetWorld();
    if (!World) return 90.0f;
    if (APlayerController* PC = UGameplayStatics::GetPlayerController(World, 0))
    {
        if (APlayerCameraManager* CamMgr = PC->PlayerCameraManager)
        {
            return CamMgr->GetFOVAngle();
        }
    }
    return 90.0f;
}

bool UV3DScriptSubsystem::SetCameraFOV(float FovDeg)
{
    if (!FMath::IsFinite(FovDeg)) return false;
    UWorld* World = GetWorld();
    if (!World) return false;
    if (APlayerController* PC = UGameplayStatics::GetPlayerController(World, 0))
    {
        if (APlayerCameraManager* CamMgr = PC->PlayerCameraManager)
        {
            CamMgr->SetFOV(FMath::Clamp(FovDeg, 20.0f, 140.0f));
            return true;
        }
    }
    return false;
}

bool UV3DScriptSubsystem::TriggerCameraShake(float Intensity, float DurationSec)
{
    if (!FMath::IsFinite(Intensity) || !FMath::IsFinite(DurationSec) || Intensity <= 0.0f) return false;
    UWorld* World = GetWorld();
    if (!World) return false;
    if (APlayerController* PC = UGameplayStatics::GetPlayerController(World, 0))
    {
        const float Clamped = FMath::Clamp(Intensity, 0.0f, 10.0f);
        PC->AddPitchInput(FMath::FRandRange(-0.15f, 0.15f) * Clamped);
        PC->AddYawInput(FMath::FRandRange(-0.15f, 0.15f) * Clamped);
        return true;
    }
    return false;
}

FString UV3DScriptSubsystem::GetStorageFilePath() const
{
    FString SafeWorld = GetWorldName();
    if (SafeWorld.IsEmpty()) SafeWorld = TEXT("default");
    for (TCHAR& Ch : SafeWorld)
    {
        if (!FChar::IsAlnum(Ch) && Ch != TEXT('_') && Ch != TEXT('-'))
        {
            Ch = TEXT('_');
        }
    }
    return FPaths::Combine(FPaths::ProjectSavedDir(), TEXT("V3DScriptStorage"), SafeWorld + TEXT(".json"));
}

void UV3DScriptSubsystem::LoadPersistentStorageIfNeeded() const
{
    if (bStorageLoaded) return;
    bStorageLoaded = true;
    const FString FilePath = GetStorageFilePath();
    FString JsonStr;
    if (!FFileHelper::LoadFileToString(JsonStr, *FilePath)) return;

    TSharedPtr<FJsonObject> Root;
    const TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(JsonStr);
    if (FJsonSerializer::Deserialize(Reader, Root) && Root.IsValid())
    {
        for (const auto& Pair : Root->Values)
        {
            FString Val;
            if (Pair.Value.IsValid() && Pair.Value->TryGetString(Val))
            {
                PersistentStorage.Add(FString(Pair.Key), Val);
            }
        }
    }
}

void UV3DScriptSubsystem::SavePersistentStorage() const
{
    TSharedRef<FJsonObject> Root = MakeShared<FJsonObject>();
    for (const auto& Pair : PersistentStorage)
    {
        Root->SetStringField(Pair.Key, Pair.Value);
    }
    FString JsonStr;
    const TSharedRef<TJsonWriter<>> Writer = TJsonWriterFactory<>::Create(&JsonStr);
    if (FJsonSerializer::Serialize(Root, Writer))
    {
        const FString FilePath = GetStorageFilePath();
        IFileManager::Get().MakeDirectory(*FPaths::GetPath(FilePath), true);
        FFileHelper::SaveStringToFile(JsonStr, *FilePath, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM);
    }
}

bool UV3DScriptSubsystem::SetStorageString(const FString& Key, const FString& Value)
{
    if (Key.IsEmpty()) return false;
    LoadPersistentStorageIfNeeded();
    PersistentStorage.Add(Key, Value);
    SavePersistentStorage();
    return true;
}

FString UV3DScriptSubsystem::GetStorageString(const FString& Key, const FString& DefaultValue) const
{
    if (Key.IsEmpty()) return DefaultValue;
    LoadPersistentStorageIfNeeded();
    if (const FString* Found = PersistentStorage.Find(Key))
    {
        return *Found;
    }
    return DefaultValue;
}

bool UV3DScriptSubsystem::HasStorageKey(const FString& Key) const
{
    if (Key.IsEmpty()) return false;
    LoadPersistentStorageIfNeeded();
    return PersistentStorage.Contains(Key);
}

bool UV3DScriptSubsystem::DeleteStorageKey(const FString& Key)
{
    if (Key.IsEmpty()) return false;
    LoadPersistentStorageIfNeeded();
    if (PersistentStorage.Remove(Key) > 0)
    {
        SavePersistentStorage();
        return true;
    }
    return false;
}

void UV3DScriptSubsystem::OverlapSphereModels(const FVector& Center, double RadiusCm, TArray<uint32>& OutHandles) const
{
    OutHandles.Reset();
    UWorld* World = GetWorld();
    if (!World || !FV3DRuntimeSafety::IsFiniteVector(Center) || RadiusCm <= 0.0) return;

    TArray<FOverlapResult> Overlaps;
    FCollisionQueryParams Params(SCENE_QUERY_STAT(V3DLuaOverlapSphere), false);
    const FCollisionShape Sphere = FCollisionShape::MakeSphere(static_cast<float>(FMath::Clamp(RadiusCm, 1.0, 500000.0)));
    if (World->OverlapMultiByChannel(Overlaps, Center, FQuat::Identity, ECC_WorldDynamic, Sphere, Params))
    {
        for (const FOverlapResult& Res : Overlaps)
        {
            if (const AActor* Actor = Res.GetActor(); IsValid(Actor))
            {
                const uint32 Handle = FindModelHandleForActor(Actor);
                if (Handle != 0)
                {
                    OutHandles.AddUnique(Handle);
                }
            }
        }
    }
}

bool UV3DScriptSubsystem::RequestQuitWorld()
{
    UWorld* World = GetWorld();
    if (!World) return false;
    NotifyWorldShutdownBegin();
    if (APlayerController* PC = UGameplayStatics::GetPlayerController(World, 0))
    {
        PC->ConsoleCommand(TEXT("quit"));
        return true;
    }
    return false;
}

bool UV3DScriptSubsystem::RequestLoadWorld(const FString& WorldName)
{
    if (WorldName.IsEmpty()) return false;
    UWorld* World = GetWorld();
    if (!World) return false;
    NotifyWorldShutdownBegin();
    UGameplayStatics::OpenLevel(World, FName(*WorldName));
    return true;
}

bool UV3DScriptSubsystem::SetModelBlendShape(const uint32 Handle, const FString& MorphName, const float Weight, const float DurationSec)
{
    AActor* Actor = ResolveModelHandle(Handle);
    if (!IsValid(Actor) || !FV3DRuntimeServices::SetActorBlendShape) return false;
    return FV3DRuntimeServices::SetActorBlendShape(Actor, MorphName, FMath::Clamp(Weight, 0.0f, 1.0f), FMath::Max(0.0f, DurationSec));
}

float UV3DScriptSubsystem::GetModelBlendShape(const uint32 Handle, const FString& MorphName) const
{
    AActor* Actor = ResolveModelHandle(Handle);
    if (!IsValid(Actor) || !FV3DRuntimeServices::GetActorBlendShape) return 0.0f;
    return FV3DRuntimeServices::GetActorBlendShape(Actor, MorphName);
}

TArray<FString> UV3DScriptSubsystem::ListModelBlendShapes(const uint32 Handle) const
{
    AActor* Actor = ResolveModelHandle(Handle);
    if (!IsValid(Actor) || !FV3DRuntimeServices::ListActorBlendShapes) return {};
    return FV3DRuntimeServices::ListActorBlendShapes(Actor);
}

bool UV3DScriptSubsystem::ClearModelBlendShapes(const uint32 Handle, const float DurationSec)
{
    AActor* Actor = ResolveModelHandle(Handle);
    if (!IsValid(Actor) || !FV3DRuntimeServices::ClearActorBlendShapes) return false;
    return FV3DRuntimeServices::ClearActorBlendShapes(Actor, FMath::Max(0.0f, DurationSec));
}

bool UV3DScriptSubsystem::TriggerModelBlendShapeEvent(const uint32 Handle, const FString& EventName, const float DurationSec)
{
    AActor* Actor = ResolveModelHandle(Handle);
    if (!IsValid(Actor) || !FV3DRuntimeServices::TriggerActorBlendShapeEvent) return false;
    return FV3DRuntimeServices::TriggerActorBlendShapeEvent(Actor, EventName, FMath::Max(0.0f, DurationSec));
}

bool UV3DScriptSubsystem::SetPlayerBlendShape(const FString& MorphName, const float Weight, const float DurationSec)
{
    UWorld* World = GetWorld();
    APawn* Pawn = IsValid(World) ? UGameplayStatics::GetPlayerPawn(World, 0) : nullptr;
    if (!IsValid(Pawn) || !FV3DRuntimeServices::SetActorBlendShape) return false;
    return FV3DRuntimeServices::SetActorBlendShape(Pawn, MorphName, FMath::Clamp(Weight, 0.0f, 1.0f), FMath::Max(0.0f, DurationSec));
}

float UV3DScriptSubsystem::GetPlayerBlendShape(const FString& MorphName) const
{
    UWorld* World = GetWorld();
    APawn* Pawn = IsValid(World) ? UGameplayStatics::GetPlayerPawn(World, 0) : nullptr;
    if (!IsValid(Pawn) || !FV3DRuntimeServices::GetActorBlendShape) return 0.0f;
    return FV3DRuntimeServices::GetActorBlendShape(Pawn, MorphName);
}

TArray<FString> UV3DScriptSubsystem::ListPlayerBlendShapes() const
{
    UWorld* World = GetWorld();
    APawn* Pawn = IsValid(World) ? UGameplayStatics::GetPlayerPawn(World, 0) : nullptr;
    if (!IsValid(Pawn) || !FV3DRuntimeServices::ListActorBlendShapes) return {};
    return FV3DRuntimeServices::ListActorBlendShapes(Pawn);
}

bool UV3DScriptSubsystem::ClearPlayerBlendShapes(const float DurationSec)
{
    UWorld* World = GetWorld();
    APawn* Pawn = IsValid(World) ? UGameplayStatics::GetPlayerPawn(World, 0) : nullptr;
    if (!IsValid(Pawn) || !FV3DRuntimeServices::ClearActorBlendShapes) return false;
    return FV3DRuntimeServices::ClearActorBlendShapes(Pawn, FMath::Max(0.0f, DurationSec));
}

bool UV3DScriptSubsystem::TriggerPlayerBlendShapeEvent(const FString& EventName, const float DurationSec)
{
    UWorld* World = GetWorld();
    APawn* Pawn = IsValid(World) ? UGameplayStatics::GetPlayerPawn(World, 0) : nullptr;
    if (!IsValid(Pawn) || !FV3DRuntimeServices::TriggerActorBlendShapeEvent) return false;
    return FV3DRuntimeServices::TriggerActorBlendShapeEvent(Pawn, EventName, FMath::Max(0.0f, DurationSec));
}
