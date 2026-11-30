// Copyright © 2026 BxKangKi. Licensed under the MIT License.

#include "Script/V3DScriptComponent.h"
#include "Script/V3DScriptSubsystem.h"
#include "System/StringHelper.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"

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
            UE_LOG(LogV3DScriptComponent, Warning, TEXT("V3S compile failed on '%s': %s"),
                *GetNameSafe(GetOwner()), *Error);
            return;
        }
    }

    if (bAutoStart && VM.is_loaded() && !bStarted)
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
    VM.reset();
    bStarted = false;
    SetComponentTickEnabled(false);
    Super::EndPlay(EndPlayReason);
}

void UV3DScriptComponent::TickComponent(float DeltaTime, ELevelTick TickType, FActorComponentTickFunction* ThisTickFunction)
{
    Super::TickComponent(DeltaTime, TickType, ThisTickFunction);
    if (!VM.is_loaded() || !IsValid(GetOwner())) return;

    UWorld* World = GetWorld();
    UV3DScriptSubsystem* Sub = World ? World->GetSubsystem<UV3DScriptSubsystem>() : nullptr;
    if (!IsValid(Sub)) return;

    UV3DScriptSubsystem::FUnrealScriptHost Host(Sub, GetOwner());
    const uint32 StepBudget = static_cast<uint32>(FMath::Clamp(MaxInstructionsPerInvocation, 256, 1000000));
    std::string Error;

    if (VM.has_active_timers())
    {
        if (!VM.tick_timers(static_cast<double>(DeltaTime), Host, StepBudget, &Error))
        {
            UE_LOG(LogV3DScriptComponent, Warning, TEXT("V3S timer error on '%s': %s"),
                *GetNameSafe(GetOwner()), *FStringHelper::FromUtf8(Error));
        }
    }

    const v3d::v3s::value DtArg = v3d::v3s::value::make_number(static_cast<double>(DeltaTime));
    if (!VM.invoke_event(v3d::v3s::event_kind::on_tick, Host, &DtArg, 1, {}, StepBudget, &Error))
    {
        UE_LOG(LogV3DScriptComponent, Warning, TEXT("V3S tick error on '%s': %s"),
            *GetNameSafe(GetOwner()), *FStringHelper::FromUtf8(Error));
    }

    UpdateTickState();
}

bool UV3DScriptComponent::CompileAndLoadSource(const FString& Source, FString& OutError)
{
    OutError.Reset();
    auto Program = std::make_shared<v3d::v3s::program>();
    std::string Error;
    if (!v3d::v3s::compile(FStringHelper::ToUtf8(Source), *Program, Error, false))
    {
        OutError = FStringHelper::FromUtf8(Error);
        return false;
    }
    if (!VM.load(Program, &Error))
    {
        OutError = FStringHelper::FromUtf8(Error);
        return false;
    }
    bStarted = false;
    UpdateTickState();
    return true;
}

bool UV3DScriptComponent::LoadBinary(const TArray<uint8>& BinaryBytes, FString& OutError)
{
    OutError.Reset();
    if (BinaryBytes.Num() == 0)
    {
        OutError = TEXT("Empty V3S binary payload");
        return false;
    }

    auto Program = std::make_shared<v3d::v3s::program>();
    std::string Error;
    if (!v3d::decode(BinaryBytes.GetData(), static_cast<std::size_t>(BinaryBytes.Num()), *Program, Error))
    {
        OutError = FStringHelper::FromUtf8(Error);
        return false;
    }
    if (!VM.load(Program, &Error))
    {
        OutError = FStringHelper::FromUtf8(Error);
        return false;
    }
    bStarted = false;
    UpdateTickState();
    return true;
}

bool UV3DScriptComponent::CompileSourceToBinary(const FString& Source, TArray<uint8>& OutBinaryBytes, FString& OutError, bool bKeepSource)
{
    OutBinaryBytes.Reset();
    OutError.Reset();
    v3d::v3s::program Program;
    std::string Error;
    if (!v3d::v3s::compile(FStringHelper::ToUtf8(Source), Program, Error, bKeepSource))
    {
        OutError = FStringHelper::FromUtf8(Error);
        return false;
    }
    v3d::bytes Encoded;
    if (!v3d::encode(Program, Encoded, Error))
    {
        OutError = FStringHelper::FromUtf8(Error);
        return false;
    }
    OutBinaryBytes.Append(Encoded.data(), static_cast<int32>(Encoded.size()));
    return true;
}

bool UV3DScriptComponent::TriggerStart()
{
    if (!VM.is_loaded() || !IsValid(GetOwner())) return false;
    UWorld* World = GetWorld();
    UV3DScriptSubsystem* Sub = World ? World->GetSubsystem<UV3DScriptSubsystem>() : nullptr;
    if (!IsValid(Sub)) return false;

    UV3DScriptSubsystem::FUnrealScriptHost Host(Sub, GetOwner());
    std::string Error;
    const uint32 StepBudget = static_cast<uint32>(FMath::Clamp(MaxInstructionsPerInvocation, 256, 1000000));
    bStarted = true;
    if (!VM.initialize(Host, StepBudget, &Error))
    {
        UE_LOG(LogV3DScriptComponent, Warning, TEXT("V3S init error on '%s': %s"),
            *GetNameSafe(GetOwner()), *FStringHelper::FromUtf8(Error));
        return false;
    }
    UpdateTickState();
    return true;
}

bool UV3DScriptComponent::TriggerInteract(AActor* /*InstigatorActor*/)
{
    const bool bOk = InvokeEventInternal(v3d::v3s::event_kind::on_interact, nullptr, 0);
    UpdateTickState();
    return bOk;
}

bool UV3DScriptComponent::TriggerEnter(AActor* /*OtherActor*/)
{
    const bool bOk = InvokeEventInternal(v3d::v3s::event_kind::on_enter, nullptr, 0);
    UpdateTickState();
    return bOk;
}

bool UV3DScriptComponent::TriggerExit(AActor* /*OtherActor*/)
{
    const bool bOk = InvokeEventInternal(v3d::v3s::event_kind::on_exit, nullptr, 0);
    UpdateTickState();
    return bOk;
}

bool UV3DScriptComponent::TriggerCustomEvent(FName EventName)
{
    if (EventName.IsNone()) return false;
    const bool bOk = InvokeEventInternal(v3d::v3s::event_kind::on_event, nullptr, 0, EventName.ToString());
    UpdateTickState();
    return bOk;
}

bool UV3DScriptComponent::GetNumberVariable(const FString& Name, double& OutValue) const
{
    v3d::v3s::value Val;
    if (!VM.get_global(FStringHelper::ToUtf8(Name), Val)) return false;
    OutValue = Val.as_number();
    return true;
}

bool UV3DScriptComponent::SetNumberVariable(const FString& Name, double Value)
{
    if (!FMath::IsFinite(Value)) return false;
    return VM.set_global(FStringHelper::ToUtf8(Name), v3d::v3s::value::make_number(Value));
}

bool UV3DScriptComponent::GetVectorVariable(const FString& Name, FVector& OutValue) const
{
    v3d::v3s::value Val;
    if (!VM.get_global(FStringHelper::ToUtf8(Name), Val)) return false;
    const v3d::dvec3 V = Val.as_vec3();
    OutValue = FVector(static_cast<FVector::FReal>(V.x), static_cast<FVector::FReal>(V.y), static_cast<FVector::FReal>(V.z));
    return true;
}

bool UV3DScriptComponent::SetVectorVariable(const FString& Name, const FVector& Value)
{
    if (!FMath::IsFinite(Value.X) || !FMath::IsFinite(Value.Y) || !FMath::IsFinite(Value.Z)) return false;
    return VM.set_global(FStringHelper::ToUtf8(Name), v3d::v3s::value::make_vec3(static_cast<double>(Value.X), static_cast<double>(Value.Y), static_cast<double>(Value.Z)));
}

bool UV3DScriptComponent::GetBoolVariable(const FString& Name, bool& OutValue) const
{
    v3d::v3s::value Val;
    if (!VM.get_global(FStringHelper::ToUtf8(Name), Val)) return false;
    OutValue = Val.is_truthy();
    return true;
}

bool UV3DScriptComponent::SetBoolVariable(const FString& Name, bool Value)
{
    return VM.set_global(FStringHelper::ToUtf8(Name), v3d::v3s::value::make_bool(Value));
}

bool UV3DScriptComponent::InvokeEventInternal(v3d::v3s::event_kind Kind, const v3d::v3s::value* Args, std::size_t ArgCount, const FString& EventName)
{
    if (!VM.is_loaded() || !IsValid(GetOwner())) return false;
    UWorld* World = GetWorld();
    UV3DScriptSubsystem* Sub = World ? World->GetSubsystem<UV3DScriptSubsystem>() : nullptr;
    if (!IsValid(Sub)) return false;

    UV3DScriptSubsystem::FUnrealScriptHost Host(Sub, GetOwner());
    std::string Error;
    const std::string EventUtf8 = EventName.IsEmpty() ? std::string() : FStringHelper::ToUtf8(EventName);
    const uint32 StepBudget = static_cast<uint32>(FMath::Clamp(MaxInstructionsPerInvocation, 256, 1000000));
    if (!VM.invoke_event(Kind, Host, Args, ArgCount, EventUtf8, StepBudget, &Error))
    {
        UE_LOG(LogV3DScriptComponent, Warning, TEXT("V3S runtime error on '%s': %s"),
            *GetNameSafe(GetOwner()), *FStringHelper::FromUtf8(Error));
        return false;
    }
    return true;
}

void UV3DScriptComponent::UpdateTickState()
{
    SetComponentTickEnabled(VM.is_loaded() && VM.has_tick_work());
}
