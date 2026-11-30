// Copyright © 2026 BxKangKi. Licensed under the MIT License.

#include "Script/V3DScriptSubsystem.h"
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

DEFINE_LOG_CATEGORY_STATIC(LogV3DScript, Log, All);

namespace V3DScriptDetail
{
    FORCEINLINE v3d::dvec3 ToPortableVec(const FVector& V)
    {
        return v3d::dvec3{static_cast<double>(V.X), static_cast<double>(V.Y), static_cast<double>(V.Z)};
    }

    FORCEINLINE FVector ToUnrealVec(const v3d::dvec3& V)
    {
        return FVector(static_cast<FVector::FReal>(V.x), static_cast<FVector::FReal>(V.y), static_cast<FVector::FReal>(V.z));
    }

    FORCEINLINE bool IsFiniteVec(const FVector& V)
    {
        return FMath::IsFinite(V.X) && FMath::IsFinite(V.Y) && FMath::IsFinite(V.Z);
    }

    FORCEINLINE FVector ClampSafeScale(const FVector& Scale)
    {
        return FVector(
            FMath::Clamp<FVector::FReal>(Scale.X, static_cast<FVector::FReal>(0.001), static_cast<FVector::FReal>(10000.0)),
            FMath::Clamp<FVector::FReal>(Scale.Y, static_cast<FVector::FReal>(0.001), static_cast<FVector::FReal>(10000.0)),
            FMath::Clamp<FVector::FReal>(Scale.Z, static_cast<FVector::FReal>(0.001), static_cast<FVector::FReal>(10000.0)));
    }

    UStaticMesh* ResolveStaticMeshAsset(const FString& AssetRef)
    {
        FString Path = AssetRef.TrimStartAndEnd();
        if (Path.IsEmpty() || Path.Equals(TEXT("cube"), ESearchCase::IgnoreCase))
        {
            Path = TEXT("/Engine/BasicShapes/Cube.Cube");
        }
        else if (Path.Equals(TEXT("sphere"), ESearchCase::IgnoreCase))
        {
            Path = TEXT("/Engine/BasicShapes/Sphere.Sphere");
        }
        else if (Path.Equals(TEXT("cylinder"), ESearchCase::IgnoreCase))
        {
            Path = TEXT("/Engine/BasicShapes/Cylinder.Cylinder");
        }
        else if (Path.Equals(TEXT("plane"), ESearchCase::IgnoreCase))
        {
            Path = TEXT("/Engine/BasicShapes/Plane.Plane");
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

    SpawnedActors.Reset();
    RegisteredTargets.Reset();
    RegisteredModels.Reset();
    ModelLookupCache.Reset();
    ModelHandles.Reset();
    PrototypeInstances.Reset();
    NextModelHandle = 1;
    CachedMIDs.Reset();
    RegisteredComponents.Reset();
    WorldScripts.Reset();
    CachedTickKeys.Reset();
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
            Pair.Value->bHasTick = Pair.Value->VM.has_tick_work();
            if (Pair.Value->bHasTick)
            {
                bAnyWorldScriptTicks = true;
            }
        }
    }
}

void UV3DScriptSubsystem::Tick(float DeltaTime)
{
    if (!bAnyWorldScriptTicks || WorldScripts.Num() == 0) return;

    const v3d::v3s::value DtArg = v3d::v3s::value::make_number(static_cast<double>(DeltaTime));
    FUnrealScriptHost Host(this, nullptr);

    if (bTickKeysDirty)
    {
        CachedTickKeys.Reset();
        WorldScripts.GetKeys(CachedTickKeys);
        bTickKeysDirty = false;
    }

    const TArray<FName> KeysSnapshot = CachedTickKeys;
    bool bAnyStillActive = false;
    for (const FName Key : KeysSnapshot)
    {
        TUniquePtr<FWorldScriptEntry>* Found = WorldScripts.Find(Key);
        if (!Found || !Found->IsValid()) continue;
        FWorldScriptEntry* Entry = Found->Get();
        if (!Entry->bHasTick) continue;

        std::string Error;
        if (!Entry->VM.invoke_event(v3d::v3s::event_kind::on_tick, Host, &DtArg, 1, {}, Entry->MaxStepsPerTick, &Error))
        {
            UE_LOG(LogV3DScript, Warning, TEXT("V3S world script '%s' tick error: %s"),
                *Key.ToString(), *FStringHelper::FromUtf8(Error));
        }

        // Re-fetch in case script unloaded itself during tick.
        Found = WorldScripts.Find(Key);
        if (!Found || !Found->IsValid()) continue;
        Entry = Found->Get();

        if (Entry->VM.has_active_timers())
        {
            Error.clear();
            if (!Entry->VM.tick_timers(static_cast<double>(DeltaTime), Host, Entry->MaxStepsPerTick, &Error))
            {
                UE_LOG(LogV3DScript, Warning, TEXT("V3S world script '%s' timer error: %s"),
                    *Key.ToString(), *FStringHelper::FromUtf8(Error));
            }
            Found = WorldScripts.Find(Key);
            if (!Found || !Found->IsValid()) continue;
            Entry = Found->Get();
        }

        Entry->bHasTick = Entry->VM.has_tick_work();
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

    TArray<uint32> StaleHandles;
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
    if (!World || !V3DScriptDetail::IsFiniteVec(Position)
        || !V3DScriptDetail::IsFiniteVec(PitchYawRollDeg) || !V3DScriptDetail::IsFiniteVec(Scale))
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

bool UV3DScriptSubsystem::LoadWorldScriptProgram(FName ScriptId, std::shared_ptr<v3d::v3s::program> Program, FString& OutError)
{
    auto Entry = MakeUnique<FWorldScriptEntry>();
    std::string Error;
    if (!Entry->VM.load(MoveTemp(Program), &Error))
    {
        OutError = FStringHelper::FromUtf8(Error);
        return false;
    }

    FWorldScriptEntry* RawEntry = Entry.Get();
    WorldScripts.Add(ScriptId, MoveTemp(Entry));
    bTickKeysDirty = true;

    FUnrealScriptHost Host(this, nullptr);
    if (!RawEntry->VM.initialize(Host, RawEntry->MaxStepsPerTick, &Error))
    {
        UE_LOG(LogV3DScript, Warning, TEXT("V3S world script '%s' init error: %s"),
            *ScriptId.ToString(), *FStringHelper::FromUtf8(Error));
    }

    RefreshTickState();
    return true;
}

bool UV3DScriptSubsystem::LoadWorldScriptSource(FName ScriptId, const FString& Source, FString& OutError)
{
    return LoadWorldScriptSourceWithResolver(ScriptId, Source, {}, OutError);
}

bool UV3DScriptSubsystem::LoadWorldScriptSourceWithResolver(FName ScriptId, const FString& Source,
                                                            const v3d::v3s::import_resolver_fn& Resolver, FString& OutError)
{
    OutError.Reset();
    if (ScriptId.IsNone())
    {
        OutError = TEXT("ScriptId cannot be empty");
        return false;
    }

    auto Program = std::make_shared<v3d::v3s::program>();
    std::string Error;
    const bool bOk = Resolver
        ? v3d::v3s::compile(FStringHelper::ToUtf8(Source), *Program, Error, false, Resolver)
        : v3d::v3s::compile(FStringHelper::ToUtf8(Source), *Program, Error, false);
    if (!bOk)
    {
        OutError = FStringHelper::FromUtf8(Error);
        return false;
    }

    return LoadWorldScriptProgram(ScriptId, MoveTemp(Program), OutError);
}

bool UV3DScriptSubsystem::LoadWorldScriptBinary(FName ScriptId, const TArray<uint8>& BinaryBytes, FString& OutError)
{
    OutError.Reset();
    if (ScriptId.IsNone() || BinaryBytes.Num() == 0)
    {
        OutError = TEXT("Invalid ScriptId or empty V3S binary");
        return false;
    }

    auto Program = std::make_shared<v3d::v3s::program>();
    std::string Error;
    if (!v3d::decode(BinaryBytes.GetData(), static_cast<std::size_t>(BinaryBytes.Num()), *Program, Error))
    {
        OutError = FStringHelper::FromUtf8(Error);
        return false;
    }

    return LoadWorldScriptProgram(ScriptId, MoveTemp(Program), OutError);
}

void UV3DScriptSubsystem::UnloadWorldScript(FName ScriptId)
{
    WorldScripts.Remove(ScriptId);
    bTickKeysDirty = true;
    RefreshTickState();
}

void UV3DScriptSubsystem::UnloadAllWorldScripts()
{
    WorldScripts.Reset();
    CachedTickKeys.Reset();
    bTickKeysDirty = true;
    bAnyWorldScriptTicks = false;
    ClearAllGameState();
}

void UV3DScriptSubsystem::DispatchEvent(FName EventName)
{
    if (EventName.IsNone() || EventDispatchDepth >= MaxEventDispatchDepth) return;

    ++EventDispatchDepth;
    const std::string EventStr = FStringHelper::ToUtf8(EventName.ToString());

    FUnrealScriptHost WorldHost(this, nullptr);
    TArray<FName> Keys;
    WorldScripts.GetKeys(Keys);
    for (const FName Key : Keys)
    {
        TUniquePtr<FWorldScriptEntry>* Found = WorldScripts.Find(Key);
        if (!Found || !Found->IsValid()) continue;
        std::string Error;
        (*Found)->VM.invoke_event(v3d::v3s::event_kind::on_event, WorldHost, nullptr, 0, EventStr, (*Found)->MaxStepsPerTick, &Error);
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

bool UV3DScriptSubsystem::TriggerInteractOnActor(AActor* TargetActor, AActor* InstigatorActor)
{
    if (!IsValid(TargetActor)) return false;

    bool bHandled = false;
    if (UV3DScriptComponent* Comp = TargetActor->FindComponentByClass<UV3DScriptComponent>(); IsValid(Comp))
    {
        Comp->TriggerInteract();
        bHandled = true;
    }

    const uint32 Handle = FindModelHandleForActor(TargetActor);
    if (Handle != 0 && WorldScripts.Num() > 0)
    {
        FUnrealScriptHost WorldHost(this, InstigatorActor);
        TArray<FName> Keys;
        WorldScripts.GetKeys(Keys);
        for (const FName Key : Keys)
        {
            TUniquePtr<FWorldScriptEntry>* Found = WorldScripts.Find(Key);
            if (!Found || !Found->IsValid()) continue;
            std::string Error;
            if ((*Found)->VM.invoke_model_event(Handle, v3d::v3s::event_kind::on_interact, WorldHost, nullptr, 0, {}, (*Found)->MaxStepsPerTick, &Error))
            {
                bHandled = true;
            }
            else if (!Error.empty())
            {
                UE_LOG(LogV3DScript, Warning, TEXT("V3S world script '%s' interact error: %s"),
                    *Key.ToString(), *FStringHelper::FromUtf8(Error));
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
        if (bEnter) Comp->TriggerEnter(OtherActor);
        else Comp->TriggerExit(OtherActor);
        bHandled = true;
    }

    const uint32 Handle = FindModelHandleForActor(TargetActor);
    if (Handle != 0 && WorldScripts.Num() > 0)
    {
        const v3d::v3s::event_kind Kind = bEnter ? v3d::v3s::event_kind::on_enter : v3d::v3s::event_kind::on_exit;
        FUnrealScriptHost WorldHost(this, OtherActor);
        TArray<FName> Keys;
        WorldScripts.GetKeys(Keys);
        for (const FName Key : Keys)
        {
            TUniquePtr<FWorldScriptEntry>* Found = WorldScripts.Find(Key);
            if (!Found || !Found->IsValid()) continue;
            std::string Error;
            if ((*Found)->VM.invoke_model_event(Handle, Kind, WorldHost, nullptr, 0, {}, (*Found)->MaxStepsPerTick, &Error))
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
    if (!World || !V3DScriptDetail::IsFiniteVec(Position)) return false;
    if (APawn* Pawn = UGameplayStatics::GetPlayerPawn(World, 0); IsValid(Pawn))
    {
        return Pawn->SetActorLocation(Position, false, nullptr, ETeleportType::TeleportPhysics);
    }
    return false;
}

bool UV3DScriptSubsystem::SetPlayerRotationDeg(const FVector& PitchYawRollDeg)
{
    UWorld* World = GetWorld();
    if (!World || !V3DScriptDetail::IsFiniteVec(PitchYawRollDeg)) return false;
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
    if (!World || !V3DScriptDetail::IsFiniteVec(Impulse)) return false;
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
    if (!IsValid(Actor) || !V3DScriptDetail::IsFiniteVec(Position)) return false;
    return Actor->SetActorLocation(Position, false, nullptr, ETeleportType::TeleportPhysics);
}

bool UV3DScriptSubsystem::MoveActor(AActor* Actor, const FVector& Delta)
{
    if (!IsValid(Actor) || !V3DScriptDetail::IsFiniteVec(Delta)) return false;
    Actor->AddActorWorldOffset(Delta, false, nullptr, ETeleportType::TeleportPhysics);
    return true;
}

bool UV3DScriptSubsystem::SetActorRotationDeg(AActor* Actor, const FVector& PitchYawRollDeg)
{
    if (!IsValid(Actor) || !V3DScriptDetail::IsFiniteVec(PitchYawRollDeg)) return false;
    const FRotator Rot(PitchYawRollDeg.X, PitchYawRollDeg.Y, PitchYawRollDeg.Z);
    return Actor->SetActorRotation(Rot, ETeleportType::TeleportPhysics);
}

bool UV3DScriptSubsystem::RotateActorDeg(AActor* Actor, const FVector& DeltaPitchYawRollDeg)
{
    if (!IsValid(Actor) || !V3DScriptDetail::IsFiniteVec(DeltaPitchYawRollDeg)) return false;
    const FRotator DeltaRot(DeltaPitchYawRollDeg.X, DeltaPitchYawRollDeg.Y, DeltaPitchYawRollDeg.Z);
    Actor->AddActorWorldRotation(DeltaRot, false, nullptr, ETeleportType::TeleportPhysics);
    return true;
}

bool UV3DScriptSubsystem::SetActorScale(AActor* Actor, const FVector& Scale)
{
    if (!IsValid(Actor) || !V3DScriptDetail::IsFiniteVec(Scale)) return false;
    Actor->SetActorScale3D(V3DScriptDetail::ClampSafeScale(Scale));
    return true;
}

bool UV3DScriptSubsystem::AddActorImpulse(AActor* Actor, const FVector& Impulse)
{
    if (!IsValid(Actor) || !V3DScriptDetail::IsFiniteVec(Impulse)) return false;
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
    if (!IsValid(Actor) || !V3DScriptDetail::IsFiniteVec(Velocity)) return false;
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
                                         v3d::v3s::host_interface::raycast_hit& OutHit) const
{
    OutHit = {};
    UWorld* World = GetWorld();
    if (!World || !V3DScriptDetail::IsFiniteVec(Origin) || !V3DScriptDetail::IsFiniteVec(Direction)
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

    OutHit.hit = true;
    OutHit.point = V3DScriptDetail::ToPortableVec(Hit.ImpactPoint);
    OutHit.normal = V3DScriptDetail::ToPortableVec(Hit.ImpactNormal);
    OutHit.dist = static_cast<double>(Hit.Distance);
    OutHit.model = FindModelHandleForActor(Hit.GetActor());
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

bool UV3DScriptSubsystem::ApplyActorMaterial(AActor* Actor, int32 SlotIndex, const FString& MaterialRef)
{
    if (!IsValid(Actor) || SlotIndex < 0) return false;
    UMeshComponent* MeshComp = Actor->FindComponentByClass<UMeshComponent>();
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
    if (TMap<int32, TWeakObjectPtr<UMaterialInstanceDynamic>>* SlotMap = CachedMIDs.Find(FObjectKey(MeshComp)))
    {
        SlotMap->Remove(SlotIndex);
    }
    return true;
}

bool UV3DScriptSubsystem::ApplyActorMaterialScalar(AActor* Actor, int32 SlotIndex, const FString& ParamName, float Value)
{
    if (!IsValid(Actor) || !FMath::IsFinite(Value) || ParamName.IsEmpty()) return false;
    UMeshComponent* MeshComp = Actor->FindComponentByClass<UMeshComponent>();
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
    UMeshComponent* MeshComp = Actor->FindComponentByClass<UMeshComponent>();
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

// ============================================================================
// Legacy String-Target Operations
// ============================================================================

bool UV3DScriptSubsystem::SetTargetPosition(const FString& TargetName, AActor* SelfActor, const FVector& Position)
{
    return SetActorPosition(ResolveTarget(TargetName, SelfActor), Position);
}

bool UV3DScriptSubsystem::MoveTarget(const FString& TargetName, AActor* SelfActor, const FVector& Delta)
{
    return MoveActor(ResolveTarget(TargetName, SelfActor), Delta);
}

bool UV3DScriptSubsystem::SetTargetRotation(const FString& TargetName, AActor* SelfActor, const FVector& PitchYawRollDeg)
{
    return SetActorRotationDeg(ResolveTarget(TargetName, SelfActor), PitchYawRollDeg);
}

bool UV3DScriptSubsystem::RotateTarget(const FString& TargetName, AActor* SelfActor, const FVector& DeltaPitchYawRollDeg)
{
    return RotateActorDeg(ResolveTarget(TargetName, SelfActor), DeltaPitchYawRollDeg);
}

bool UV3DScriptSubsystem::SetTargetScale(const FString& TargetName, AActor* SelfActor, const FVector& Scale)
{
    return SetActorScale(ResolveTarget(TargetName, SelfActor), Scale);
}

bool UV3DScriptSubsystem::SpawnScriptedObject(const FString& Name, const FString& AssetRef,
                                              const FVector& Position, const FVector& PitchYawRollDeg, const FVector& Scale)
{
    UWorld* World = GetWorld();
    if (!World || Name.IsEmpty() || !V3DScriptDetail::IsFiniteVec(Position)
        || !V3DScriptDetail::IsFiniteVec(PitchYawRollDeg) || !V3DScriptDetail::IsFiniteVec(Scale))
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
    if (!World || SoundName.IsEmpty() || !V3DScriptDetail::IsFiniteVec(Position)) return false;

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
        if (!It.Key().ResolveObjectPtr()) It.RemoveCurrent();
    }
}

// ============================================================================
// FUnrealScriptHost Implementation
// ============================================================================

v3d::dvec3 UV3DScriptSubsystem::FUnrealScriptHost::get_player_pos() const
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub ? V3DScriptDetail::ToPortableVec(Sub->GetPlayerPosition()) : v3d::dvec3{};
}

double UV3DScriptSubsystem::FUnrealScriptHost::get_time() const
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    UWorld* World = Sub ? Sub->GetWorld() : nullptr;
    return World ? static_cast<double>(World->GetTimeSeconds()) : 0.0;
}

// Model-centric handle API
std::uint32_t UV3DScriptSubsystem::FUnrealScriptHost::find_model(std::string_view glb_name, std::string_view mesh_name)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub ? Sub->FindOrCreateModelHandle(FStringHelper::FromUtf8(glb_name), FStringHelper::FromUtf8(mesh_name)) : 0u;
}

std::uint32_t UV3DScriptSubsystem::FUnrealScriptHost::spawn_model_instance(std::uint32_t proto_handle,
                                                                           const v3d::dvec3& pos, const v3d::dvec3& rot_deg, const v3d::dvec3& scale)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub ? Sub->SpawnModelInstance(proto_handle, V3DScriptDetail::ToUnrealVec(pos),
                                         V3DScriptDetail::ToUnrealVec(rot_deg), V3DScriptDetail::ToUnrealVec(scale)) : 0u;
}

v3d::dvec3 UV3DScriptSubsystem::FUnrealScriptHost::get_model_pos(std::uint32_t handle) const
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    AActor* Actor = Sub ? Sub->ResolveModelHandle(handle) : nullptr;
    return IsValid(Actor) ? V3DScriptDetail::ToPortableVec(Actor->GetActorLocation()) : v3d::dvec3{};
}

bool UV3DScriptSubsystem::FUnrealScriptHost::set_model_pos(std::uint32_t handle, const v3d::dvec3& pos)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->SetActorPosition(Sub->ResolveModelHandle(handle), V3DScriptDetail::ToUnrealVec(pos));
}

bool UV3DScriptSubsystem::FUnrealScriptHost::move_model(std::uint32_t handle, const v3d::dvec3& delta)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->MoveActor(Sub->ResolveModelHandle(handle), V3DScriptDetail::ToUnrealVec(delta));
}

v3d::dvec3 UV3DScriptSubsystem::FUnrealScriptHost::get_model_rot(std::uint32_t handle) const
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    AActor* Actor = Sub ? Sub->ResolveModelHandle(handle) : nullptr;
    if (!IsValid(Actor)) return v3d::dvec3{};
    const FRotator R = Actor->GetActorRotation();
    return v3d::dvec3{static_cast<double>(R.Pitch), static_cast<double>(R.Yaw), static_cast<double>(R.Roll)};
}

bool UV3DScriptSubsystem::FUnrealScriptHost::set_model_rot(std::uint32_t handle, const v3d::dvec3& pyr_deg)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->SetActorRotationDeg(Sub->ResolveModelHandle(handle), V3DScriptDetail::ToUnrealVec(pyr_deg));
}

bool UV3DScriptSubsystem::FUnrealScriptHost::rotate_model(std::uint32_t handle, const v3d::dvec3& delta_pyr_deg)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->RotateActorDeg(Sub->ResolveModelHandle(handle), V3DScriptDetail::ToUnrealVec(delta_pyr_deg));
}

v3d::dvec3 UV3DScriptSubsystem::FUnrealScriptHost::get_model_scale(std::uint32_t handle) const
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    AActor* Actor = Sub ? Sub->ResolveModelHandle(handle) : nullptr;
    return IsValid(Actor) ? V3DScriptDetail::ToPortableVec(Actor->GetActorScale3D()) : v3d::dvec3{1, 1, 1};
}

bool UV3DScriptSubsystem::FUnrealScriptHost::set_model_scale(std::uint32_t handle, const v3d::dvec3& scale)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->SetActorScale(Sub->ResolveModelHandle(handle), V3DScriptDetail::ToUnrealVec(scale));
}

v3d::dvec3 UV3DScriptSubsystem::FUnrealScriptHost::get_model_forward(std::uint32_t handle) const
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    AActor* Actor = Sub ? Sub->ResolveModelHandle(handle) : nullptr;
    return IsValid(Actor) ? V3DScriptDetail::ToPortableVec(Actor->GetActorForwardVector()) : v3d::dvec3{1, 0, 0};
}

bool UV3DScriptSubsystem::FUnrealScriptHost::get_model_visible(std::uint32_t handle) const
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->GetModelGroupVisible(handle);
}

bool UV3DScriptSubsystem::FUnrealScriptHost::set_model_visible(std::uint32_t handle, bool visible)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->SetModelGroupVisible(handle, visible);
}

bool UV3DScriptSubsystem::FUnrealScriptHost::get_model_collision(std::uint32_t handle) const
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->GetModelGroupCollision(handle);
}

bool UV3DScriptSubsystem::FUnrealScriptHost::set_model_collision(std::uint32_t handle, bool enabled)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->SetModelGroupCollision(handle, enabled);
}

bool UV3DScriptSubsystem::FUnrealScriptHost::set_model_material(std::uint32_t handle, std::int32_t slot, std::string_view material_ref)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->SetModelGroupMaterial(handle, slot, FStringHelper::FromUtf8(material_ref));
}

bool UV3DScriptSubsystem::FUnrealScriptHost::set_model_material_scalar(std::uint32_t handle, std::int32_t slot, std::string_view param, float val)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->SetModelGroupMaterialScalar(handle, slot, FStringHelper::FromUtf8(param), val);
}

bool UV3DScriptSubsystem::FUnrealScriptHost::set_model_material_color(std::uint32_t handle, std::int32_t slot, std::string_view param, const v3d::vec4& rgba)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->SetModelGroupMaterialColor(handle, slot, FStringHelper::FromUtf8(param), FLinearColor(rgba.x, rgba.y, rgba.z, rgba.w));
}

bool UV3DScriptSubsystem::FUnrealScriptHost::play_model_anim(std::uint32_t handle, std::string_view anim_name, bool loop, float play_rate)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->PlayModelGroupAnimation(handle, FStringHelper::FromUtf8(anim_name), loop, play_rate);
}

bool UV3DScriptSubsystem::FUnrealScriptHost::stop_model_anim(std::uint32_t handle)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->StopModelGroupAnimation(handle);
}

bool UV3DScriptSubsystem::FUnrealScriptHost::set_model_anim_rate(std::uint32_t handle, float play_rate)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->SetModelGroupAnimationRate(handle, play_rate);
}

bool UV3DScriptSubsystem::FUnrealScriptHost::add_model_impulse(std::uint32_t handle, const v3d::dvec3& impulse)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->AddActorImpulse(Sub->ResolveModelHandle(handle), V3DScriptDetail::ToUnrealVec(impulse));
}

bool UV3DScriptSubsystem::FUnrealScriptHost::set_model_physics(std::uint32_t handle, bool enabled)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->SetActorPhysics(Sub->ResolveModelHandle(handle), enabled);
}

bool UV3DScriptSubsystem::FUnrealScriptHost::set_model_velocity(std::uint32_t handle, const v3d::dvec3& vel)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->SetActorVelocity(Sub->ResolveModelHandle(handle), V3DScriptDetail::ToUnrealVec(vel));
}

v3d::dvec3 UV3DScriptSubsystem::FUnrealScriptHost::get_model_velocity(std::uint32_t handle) const
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub ? V3DScriptDetail::ToPortableVec(Sub->GetActorVelocity(Sub->ResolveModelHandle(handle))) : v3d::dvec3{};
}

bool UV3DScriptSubsystem::FUnrealScriptHost::destroy_model(std::uint32_t handle)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->DestroyModelHandle(handle);
}

bool UV3DScriptSubsystem::FUnrealScriptHost::model_exists(std::uint32_t handle) const
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->DoesModelHandleExist(handle);
}

// Legacy string-target API
v3d::dvec3 UV3DScriptSubsystem::FUnrealScriptHost::get_pos(std::string_view target) const
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    AActor* Actor = Sub ? Sub->ResolveTarget(FStringHelper::FromUtf8(target), SelfActor.Get()) : nullptr;
    return IsValid(Actor) ? V3DScriptDetail::ToPortableVec(Actor->GetActorLocation()) : v3d::dvec3{};
}

v3d::dvec3 UV3DScriptSubsystem::FUnrealScriptHost::get_rot(std::string_view target) const
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    AActor* Actor = Sub ? Sub->ResolveTarget(FStringHelper::FromUtf8(target), SelfActor.Get()) : nullptr;
    if (!IsValid(Actor)) return v3d::dvec3{};
    const FRotator R = Actor->GetActorRotation();
    return v3d::dvec3{static_cast<double>(R.Pitch), static_cast<double>(R.Yaw), static_cast<double>(R.Roll)};
}

v3d::dvec3 UV3DScriptSubsystem::FUnrealScriptHost::get_scale(std::string_view target) const
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    AActor* Actor = Sub ? Sub->ResolveTarget(FStringHelper::FromUtf8(target), SelfActor.Get()) : nullptr;
    return IsValid(Actor) ? V3DScriptDetail::ToPortableVec(Actor->GetActorScale3D()) : v3d::dvec3{1, 1, 1};
}

v3d::dvec3 UV3DScriptSubsystem::FUnrealScriptHost::get_forward(std::string_view target) const
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    AActor* Actor = Sub ? Sub->ResolveTarget(FStringHelper::FromUtf8(target), SelfActor.Get()) : nullptr;
    return IsValid(Actor) ? V3DScriptDetail::ToPortableVec(Actor->GetActorForwardVector()) : v3d::dvec3{1, 0, 0};
}

bool UV3DScriptSubsystem::FUnrealScriptHost::exists(std::string_view target) const
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && IsValid(Sub->ResolveTarget(FStringHelper::FromUtf8(target), SelfActor.Get()));
}

bool UV3DScriptSubsystem::FUnrealScriptHost::set_pos(std::string_view target, const v3d::dvec3& pos)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->SetTargetPosition(FStringHelper::FromUtf8(target), SelfActor.Get(), V3DScriptDetail::ToUnrealVec(pos));
}

bool UV3DScriptSubsystem::FUnrealScriptHost::move(std::string_view target, const v3d::dvec3& delta)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->MoveTarget(FStringHelper::FromUtf8(target), SelfActor.Get(), V3DScriptDetail::ToUnrealVec(delta));
}

bool UV3DScriptSubsystem::FUnrealScriptHost::set_rot(std::string_view target, const v3d::dvec3& pyr_deg)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->SetTargetRotation(FStringHelper::FromUtf8(target), SelfActor.Get(), V3DScriptDetail::ToUnrealVec(pyr_deg));
}

bool UV3DScriptSubsystem::FUnrealScriptHost::rotate(std::string_view target, const v3d::dvec3& delta_pyr_deg)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->RotateTarget(FStringHelper::FromUtf8(target), SelfActor.Get(), V3DScriptDetail::ToUnrealVec(delta_pyr_deg));
}

bool UV3DScriptSubsystem::FUnrealScriptHost::set_scale(std::string_view target, const v3d::dvec3& scale)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->SetTargetScale(FStringHelper::FromUtf8(target), SelfActor.Get(), V3DScriptDetail::ToUnrealVec(scale));
}

bool UV3DScriptSubsystem::FUnrealScriptHost::spawn(std::string_view name, std::string_view asset_ref,
                                                   const v3d::dvec3& pos, const v3d::dvec3& rot_deg, const v3d::dvec3& scale)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->SpawnScriptedObject(FStringHelper::FromUtf8(name), FStringHelper::FromUtf8(asset_ref),
                                           V3DScriptDetail::ToUnrealVec(pos), V3DScriptDetail::ToUnrealVec(rot_deg),
                                           V3DScriptDetail::ToUnrealVec(scale));
}

bool UV3DScriptSubsystem::FUnrealScriptHost::destroy(std::string_view target)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->DestroyScriptedObject(FStringHelper::FromUtf8(target), SelfActor.Get());
}

bool UV3DScriptSubsystem::FUnrealScriptHost::set_visible(std::string_view target, bool visible)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->SetTargetVisible(FStringHelper::FromUtf8(target), SelfActor.Get(), visible);
}

bool UV3DScriptSubsystem::FUnrealScriptHost::set_collision(std::string_view target, bool enabled)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->SetTargetCollision(FStringHelper::FromUtf8(target), SelfActor.Get(), enabled);
}

bool UV3DScriptSubsystem::FUnrealScriptHost::set_material(std::string_view target, std::int32_t slot, std::string_view material_ref)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->SetTargetMaterial(FStringHelper::FromUtf8(target), SelfActor.Get(), slot, FStringHelper::FromUtf8(material_ref));
}

bool UV3DScriptSubsystem::FUnrealScriptHost::set_material_scalar(std::string_view target, std::int32_t slot, std::string_view param, float val)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->SetTargetMaterialScalar(FStringHelper::FromUtf8(target), SelfActor.Get(), slot, FStringHelper::FromUtf8(param), val);
}

bool UV3DScriptSubsystem::FUnrealScriptHost::set_material_color(std::string_view target, std::int32_t slot, std::string_view param, const v3d::vec4& rgba)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->SetTargetMaterialColor(FStringHelper::FromUtf8(target), SelfActor.Get(), slot,
                                              FStringHelper::FromUtf8(param), FLinearColor(rgba.x, rgba.y, rgba.z, rgba.w));
}

bool UV3DScriptSubsystem::FUnrealScriptHost::play_anim(std::string_view target, std::string_view anim_name, bool loop, float play_rate)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->PlayTargetAnimation(FStringHelper::FromUtf8(target), SelfActor.Get(),
                                           FStringHelper::FromUtf8(anim_name), loop, play_rate);
}

bool UV3DScriptSubsystem::FUnrealScriptHost::stop_anim(std::string_view target)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->StopTargetAnimation(FStringHelper::FromUtf8(target), SelfActor.Get());
}

bool UV3DScriptSubsystem::FUnrealScriptHost::set_anim_rate(std::string_view target, float play_rate)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->SetTargetAnimationRate(FStringHelper::FromUtf8(target), SelfActor.Get(), play_rate);
}

bool UV3DScriptSubsystem::FUnrealScriptHost::play_sound(std::string_view sound_name, const v3d::dvec3& pos)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->PlaySoundAt(FStringHelper::FromUtf8(sound_name), V3DScriptDetail::ToUnrealVec(pos));
}

bool UV3DScriptSubsystem::FUnrealScriptHost::play_sound_2d(std::string_view sound_name, float volume, float pitch)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->PlaySound2D(FStringHelper::FromUtf8(sound_name), volume, pitch);
}

bool UV3DScriptSubsystem::FUnrealScriptHost::add_impulse(std::string_view target, const v3d::dvec3& impulse)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->AddTargetImpulse(FStringHelper::FromUtf8(target), SelfActor.Get(), V3DScriptDetail::ToUnrealVec(impulse));
}

bool UV3DScriptSubsystem::FUnrealScriptHost::emit_event(std::string_view event_name)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    if (!Sub) return false;
    Sub->DispatchEvent(FName(*FStringHelper::FromUtf8(event_name)));
    return true;
}

void UV3DScriptSubsystem::FUnrealScriptHost::log(std::string_view message)
{
    UE_LOG(LogV3DScript, Log, TEXT("[V3S] %s"), *FStringHelper::FromUtf8(message));
}

// Input & Player Control
bool UV3DScriptSubsystem::FUnrealScriptHost::is_key_down(std::string_view key_name) const
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->IsKeyDown(FStringHelper::FromUtf8(key_name));
}

bool UV3DScriptSubsystem::FUnrealScriptHost::is_key_pressed(std::string_view key_name) const
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->IsKeyPressed(FStringHelper::FromUtf8(key_name));
}

v3d::dvec3 UV3DScriptSubsystem::FUnrealScriptHost::get_player_rot() const
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub ? V3DScriptDetail::ToPortableVec(Sub->GetPlayerRotationDeg()) : v3d::dvec3{};
}

v3d::dvec3 UV3DScriptSubsystem::FUnrealScriptHost::get_player_forward() const
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub ? V3DScriptDetail::ToPortableVec(Sub->GetPlayerForward()) : v3d::dvec3{1, 0, 0};
}

v3d::dvec3 UV3DScriptSubsystem::FUnrealScriptHost::get_player_velocity() const
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub ? V3DScriptDetail::ToPortableVec(Sub->GetPlayerVelocity()) : v3d::dvec3{};
}

bool UV3DScriptSubsystem::FUnrealScriptHost::set_player_pos(const v3d::dvec3& pos)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->SetPlayerPosition(V3DScriptDetail::ToUnrealVec(pos));
}

bool UV3DScriptSubsystem::FUnrealScriptHost::set_player_rot(const v3d::dvec3& pyr_deg)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->SetPlayerRotationDeg(V3DScriptDetail::ToUnrealVec(pyr_deg));
}

bool UV3DScriptSubsystem::FUnrealScriptHost::add_player_impulse(const v3d::dvec3& impulse)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->AddPlayerImpulse(V3DScriptDetail::ToUnrealVec(impulse));
}

// Spatial Raycast
bool UV3DScriptSubsystem::FUnrealScriptHost::raycast(const v3d::dvec3& origin, const v3d::dvec3& dir, double max_dist, raycast_hit& out_hit)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->PerformRaycast(V3DScriptDetail::ToUnrealVec(origin), V3DScriptDetail::ToUnrealVec(dir), max_dist, out_hit);
}

// Shared Game State
bool UV3DScriptSubsystem::FUnrealScriptHost::set_state_num(std::string_view key, double val)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->SetStateNumber(FStringHelper::FromUtf8(key), val);
}

bool UV3DScriptSubsystem::FUnrealScriptHost::set_state_str(std::string_view key, std::string_view val)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->SetStateString(FStringHelper::FromUtf8(key), FStringHelper::FromUtf8(val));
}

bool UV3DScriptSubsystem::FUnrealScriptHost::set_state_bool(std::string_view key, bool val)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->SetStateBool(FStringHelper::FromUtf8(key), val);
}

double UV3DScriptSubsystem::FUnrealScriptHost::get_state_num(std::string_view key, double def_val) const
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub ? Sub->GetStateNumber(FStringHelper::FromUtf8(key), def_val) : def_val;
}

std::string UV3DScriptSubsystem::FUnrealScriptHost::get_state_str(std::string_view key, std::string_view def_val) const
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    if (!Sub) return std::string(def_val);
    return FStringHelper::ToUtf8(Sub->GetStateString(FStringHelper::FromUtf8(key), FStringHelper::FromUtf8(def_val)));
}

bool UV3DScriptSubsystem::FUnrealScriptHost::get_state_bool(std::string_view key, bool def_val) const
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub ? Sub->GetStateBool(FStringHelper::FromUtf8(key), def_val) : def_val;
}

bool UV3DScriptSubsystem::FUnrealScriptHost::has_state(std::string_view key) const
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->HasStateKey(FStringHelper::FromUtf8(key));
}

bool UV3DScriptSubsystem::FUnrealScriptHost::clear_state(std::string_view key)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->ClearStateKey(FStringHelper::FromUtf8(key));
}

// HUD / UI & World / Environment
bool UV3DScriptSubsystem::FUnrealScriptHost::show_message(std::string_view text, float duration)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->ShowHudMessage(FStringHelper::FromUtf8(text), duration);
}

bool UV3DScriptSubsystem::FUnrealScriptHost::set_hud_text(std::string_view slot, std::string_view text)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->SetHudText(FStringHelper::FromUtf8(slot), FStringHelper::FromUtf8(text));
}

bool UV3DScriptSubsystem::FUnrealScriptHost::clear_hud_text(std::string_view slot)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->ClearHudText(FStringHelper::FromUtf8(slot));
}

bool UV3DScriptSubsystem::FUnrealScriptHost::set_hud_bar(std::string_view slot, float value, float max_value, std::string_view label)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->SetHudBar(FStringHelper::FromUtf8(slot), value, max_value, FStringHelper::FromUtf8(label));
}

bool UV3DScriptSubsystem::FUnrealScriptHost::set_time_of_day(float hour)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->SetTimeOfDay(hour);
}

double UV3DScriptSubsystem::FUnrealScriptHost::get_time_of_day() const
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub ? Sub->GetTimeOfDay() : 12.0;
}

bool UV3DScriptSubsystem::FUnrealScriptHost::set_weather(std::string_view type, float intensity)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->SetWeather(FStringHelper::FromUtf8(type), intensity);
}

bool UV3DScriptSubsystem::FUnrealScriptHost::set_time_scale(float scale)
{
    UV3DScriptSubsystem* Sub = Subsystem.Get();
    return Sub && Sub->SetTimeScale(scale);
}
