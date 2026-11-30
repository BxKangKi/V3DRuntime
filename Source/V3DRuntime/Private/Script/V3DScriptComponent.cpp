// Copyright © 2026 BxKangKi. Licensed under the MIT License.

#include "Script/V3DScriptComponent.h"

#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "Script/V3DScriptSubsystem.h"

DEFINE_LOG_CATEGORY_STATIC(LogV3DScriptComponent, Log, All);

UV3DScriptComponent::UV3DScriptComponent()
{
    PrimaryComponentTick.bCanEverTick = true;
    PrimaryComponentTick.bStartWithTickEnabled = false;
}

void UV3DScriptComponent::BeginPlay()
{
    Super::BeginPlay();

    if (UWorld* World = GetWorld())
    {
        if (UV3DScriptSubsystem* Sub = World->GetSubsystem<UV3DScriptSubsystem>())
        {
            Sub->RegisterScriptComponent(this);
        }
    }

    if (!InlineScriptSource.TrimStartAndEnd().IsEmpty())
    {
        FString Error;
        if (!CompileAndLoadSource(InlineScriptSource, Error))
        {
            UE_LOG(LogV3DScriptComponent, Warning, TEXT("Lua script load failed on '%s': %s"),
                *GetNameSafe(GetOwner()), *Error);
        }
        else if (bAutoStart)
        {
            TriggerStart();
        }
    }
    else if (VM.IsLoaded() && bAutoStart && !bStarted)
    {
        TriggerStart();
    }
}

void UV3DScriptComponent::EndPlay(const EEndPlayReason::Type EndPlayReason)
{
    if (UWorld* World = GetWorld())
    {
        if (UV3DScriptSubsystem* Sub = World->GetSubsystem<UV3DScriptSubsystem>())
        {
            Sub->UnregisterScriptComponent(this);
        }
    }

    if (VM.IsLoaded())
    {
        const uint32 Budget = static_cast<uint32>(FMath::Clamp(MaxInstructionsPerInvocation, 256, 5000000));
        FString DestroyError;
        VM.InvokeSystemDestroy(Budget, DestroyError);
        VM.InvokeDestroy(Budget, DestroyError);
        VM.InvokeSystemExit(Budget, DestroyError);
    }
    VM.Reset();
    bStarted = false;
    bPendingStartAfterWorldLoad = false;
    SetComponentTickEnabled(false);

    Super::EndPlay(EndPlayReason);
}

void UV3DScriptComponent::TickComponent(float DeltaTime, ELevelTick TickType, FActorComponentTickFunction* ThisTickFunction)
{
    Super::TickComponent(DeltaTime, TickType, ThisTickFunction);

    if (!VM.IsLoaded() || !IsValid(GetOwner()))
    {
        SetComponentTickEnabled(false);
        return;
    }
    if (UWorld* World = GetWorld())
    {
        if (const UV3DScriptSubsystem* Sub = World->GetSubsystem<UV3DScriptSubsystem>(); Sub && !Sub->IsWorldLoadComplete())
        {
            SetComponentTickEnabled(false);
            return;
        }
    }

    const uint32 Budget = static_cast<uint32>(FMath::Clamp(MaxInstructionsPerInvocation, 256, 5000000));
    FString Error;
    if (!VM.InvokeTick(DeltaTime, Budget, Error))
    {
        UE_LOG(LogV3DScriptComponent, Warning, TEXT("Lua tick error on '%s': %s"),
            *GetNameSafe(GetOwner()), *Error);
    }

    UpdateTickState();
}

bool UV3DScriptComponent::CompileAndLoadSource(const FString& Source, FString& OutError)
{
    OutError.Reset();
    UWorld* World = GetWorld();
    UV3DScriptSubsystem* Sub = World ? World->GetSubsystem<UV3DScriptSubsystem>() : nullptr;
    const uint32 Budget = static_cast<uint32>(FMath::Clamp(MaxInstructionsPerInvocation, 256, 5000000));

    if (!VM.LoadSource(Sub, GetOwner(), GetNameSafe(GetOwner()) + TEXT(".lua"), Source, Budget, OutError))
    {
        bStarted = false;
        UpdateTickState();
        return false;
    }

    bStarted = false;
    bPendingStartAfterWorldLoad = false;
    UpdateTickState();
    return true;
}

bool UV3DScriptComponent::LoadBinary(const TArray<uint8>& BinaryBytes, FString& OutError)
{
    OutError.Reset();
    if (BinaryBytes.IsEmpty())
    {
        OutError = TEXT("Empty Lua binary payload.");
        return false;
    }

    UWorld* World = GetWorld();
    UV3DScriptSubsystem* Sub = World ? World->GetSubsystem<UV3DScriptSubsystem>() : nullptr;
    const uint32 Budget = static_cast<uint32>(FMath::Clamp(MaxInstructionsPerInvocation, 256, 5000000));

    if (!VM.LoadBinary(Sub, GetOwner(), GetNameSafe(GetOwner()) + TEXT(".luac"), BinaryBytes, Budget, OutError))
    {
        bStarted = false;
        UpdateTickState();
        return false;
    }

    bStarted = false;
    bPendingStartAfterWorldLoad = false;
    UpdateTickState();
    return true;
}

bool UV3DScriptComponent::CompileSourceToBinary(const FString& Source, TArray<uint8>& OutBinaryBytes, FString& OutError, bool bStripDebug)
{
    return FV3DLuaCompiler::CompileSourceToV3DBinary(Source, TEXT("component.lua"), OutBinaryBytes, OutError, bStripDebug);
}

bool UV3DScriptComponent::TriggerStart()
{
    if (!VM.IsLoaded()) return false;
    UWorld* World = GetWorld();
    UV3DScriptSubsystem* Sub = World ? World->GetSubsystem<UV3DScriptSubsystem>() : nullptr;
    if (!Sub || !Sub->IsWorldLoadComplete())
    {
        // Defer model start() and system.main().start() until world loading finishes completely.
        if (Sub)
        {
            Sub->RegisterScriptComponent(this);
        }
        bPendingStartAfterWorldLoad = true;
        UpdateTickState();
        return true;
    }
    bPendingStartAfterWorldLoad = false;
    bStarted = true;
    const uint32 Budget = static_cast<uint32>(FMath::Clamp(MaxInstructionsPerInvocation, 256, 5000000));
    FString Error;
    const bool bModelOk = VM.InvokeStart(Budget, Error);
    if (!bModelOk)
    {
        UE_LOG(LogV3DScriptComponent, Warning, TEXT("Lua start error on '%s': %s"), *GetNameSafe(GetOwner()), *Error);
    }
    FString SysStartError;
    const bool bSysOk = VM.InvokeSystemStart(Budget, SysStartError);
    if (!bSysOk)
    {
        UE_LOG(LogV3DScriptComponent, Warning, TEXT("Lua system.start error on '%s': %s"), *GetNameSafe(GetOwner()), *SysStartError);
    }
    UpdateTickState();
    return bModelOk && bSysOk;
}

void UV3DScriptComponent::HandleWorldLoadComplete()
{
    if (!VM.IsLoaded())
    {
        bPendingStartAfterWorldLoad = false;
        SetComponentTickEnabled(false);
        return;
    }
    if (bPendingStartAfterWorldLoad || (bAutoStart && !bStarted))
    {
        TriggerStart();
    }
    else
    {
        UpdateTickState();
    }
}

bool UV3DScriptComponent::TriggerInteract(AActor* /*InstigatorActor*/)
{
    if (!VM.IsLoaded()) return false;
    const uint32 Budget = static_cast<uint32>(FMath::Clamp(MaxInstructionsPerInvocation, 256, 5000000));
    FString Error;
    const bool bHandled = VM.InvokeInteract(0, Budget, Error);
    if (!Error.IsEmpty())
    {
        UE_LOG(LogV3DScriptComponent, Warning, TEXT("Lua interact error on '%s': %s"), *GetNameSafe(GetOwner()), *Error);
    }
    UpdateTickState();
    return bHandled;
}

bool UV3DScriptComponent::TriggerEnter(AActor* /*OtherActor*/)
{
    if (!VM.IsLoaded()) return false;
    const uint32 Budget = static_cast<uint32>(FMath::Clamp(MaxInstructionsPerInvocation, 256, 5000000));
    FString Error;
    const bool bHandled = VM.InvokeOverlap(0, true, Budget, Error);
    if (!Error.IsEmpty())
    {
        UE_LOG(LogV3DScriptComponent, Warning, TEXT("Lua enter error on '%s': %s"), *GetNameSafe(GetOwner()), *Error);
    }
    UpdateTickState();
    return bHandled;
}

bool UV3DScriptComponent::TriggerExit(AActor* /*OtherActor*/)
{
    if (!VM.IsLoaded()) return false;
    const uint32 Budget = static_cast<uint32>(FMath::Clamp(MaxInstructionsPerInvocation, 256, 5000000));
    FString Error;
    const bool bHandled = VM.InvokeOverlap(0, false, Budget, Error);
    if (!Error.IsEmpty())
    {
        UE_LOG(LogV3DScriptComponent, Warning, TEXT("Lua exit error on '%s': %s"), *GetNameSafe(GetOwner()), *Error);
    }
    UpdateTickState();
    return bHandled;
}

bool UV3DScriptComponent::TriggerCustomEvent(FName EventName)
{
    if (!VM.IsLoaded() || EventName.IsNone()) return false;
    const uint32 Budget = static_cast<uint32>(FMath::Clamp(MaxInstructionsPerInvocation, 256, 5000000));
    FString Error;
    const bool bOk = VM.InvokeEvent(EventName.ToString(), Budget, Error);
    if (!bOk)
    {
        UE_LOG(LogV3DScriptComponent, Warning, TEXT("Lua event '%s' error on '%s': %s"),
            *EventName.ToString(), *GetNameSafe(GetOwner()), *Error);
    }
    UpdateTickState();
    return bOk;
}

bool UV3DScriptComponent::GetNumberVariable(const FString& Name, double& OutValue) const { return VM.GetNumberGlobal(Name, OutValue); }
bool UV3DScriptComponent::SetNumberVariable(const FString& Name, double Value) { return VM.SetNumberGlobal(Name, Value); }
bool UV3DScriptComponent::GetVectorVariable(const FString& Name, FVector& OutValue) const { return VM.GetVectorGlobal(Name, OutValue); }
bool UV3DScriptComponent::SetVectorVariable(const FString& Name, const FVector& Value) { return VM.SetVectorGlobal(Name, Value); }
bool UV3DScriptComponent::GetBoolVariable(const FString& Name, bool& OutValue) const { return VM.GetBoolGlobal(Name, OutValue); }
bool UV3DScriptComponent::SetBoolVariable(const FString& Name, bool Value) { return VM.SetBoolGlobal(Name, Value); }

bool UV3DScriptComponent::InvokeExposedFunction(const FString& FunctionName, const TArray<FString>& Args, FString& OutResult, FString& OutError)
{
    const uint32 Budget = static_cast<uint32>(FMath::Clamp(MaxInstructionsPerInvocation, 256, 5000000));
    const bool bOk = VM.InvokeExposedFunction(FunctionName, Args, Budget, OutResult, OutError);
    UpdateTickState();
    return bOk;
}

void UV3DScriptComponent::CollectExposedFunctionNames(TArray<FString>& OutNames) const
{
    VM.CollectExposedFunctionNames(OutNames);
}

bool UV3DScriptComponent::HasExposedFunction(const FString& FunctionName) const
{
    return VM.HasExposedFunction(FunctionName);
}

void UV3DScriptComponent::UpdateTickState()
{
    bool bWorldReady = false;
    if (UWorld* World = GetWorld())
    {
        if (const UV3DScriptSubsystem* Sub = World->GetSubsystem<UV3DScriptSubsystem>())
        {
            bWorldReady = Sub->IsWorldLoadComplete();
        }
    }
    SetComponentTickEnabled(bWorldReady && VM.IsLoaded() && VM.HasTickHandlers());
}
