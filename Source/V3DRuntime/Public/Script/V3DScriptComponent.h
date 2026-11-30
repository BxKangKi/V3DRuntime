// Copyright © 2026 BxKangKi. Licensed under the MIT License.

#pragma once

#include "CoreMinimal.h"
#include "Components/ActorComponent.h"
#include "Format/v3d.h"
#include "V3DScriptComponent.generated.h"

class AActor;

/**
 * Actor component that executes a V3S (Virtual 3D Script) program bound to its owning AActor ("self").
 * Supports loading from V3S source text or compiled V3S binary embedded in a .v3d model's metadata.
 * Ticking is automatically disabled when the loaded program has no `on tick` handler.
 */
UCLASS(ClassGroup=(V3D), meta=(BlueprintSpawnableComponent))
class V3DRUNTIME_API UV3DScriptComponent final : public UActorComponent
{
    GENERATED_BODY()

public:
    UV3DScriptComponent();

    /** Optional inline V3S source compiled automatically on BeginPlay when non-empty. */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="V3D|Script", meta=(MultiLine="true"))
    FString InlineScriptSource;

    /** Automatically run `on start` after loading the script on BeginPlay. */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="V3D|Script")
    bool bAutoStart = true;

    /** Per-invocation bytecode instruction budget preventing infinite loops from stalling the Game Thread. */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="V3D|Script", meta=(ClampMin="256", ClampMax="1000000"))
    int32 MaxInstructionsPerInvocation = 16384;

    virtual void BeginPlay() override;
    virtual void EndPlay(const EEndPlayReason::Type EndPlayReason) override;
    virtual void TickComponent(float DeltaTime, ELevelTick TickType, FActorComponentTickFunction* ThisTickFunction) override;

    UFUNCTION(BlueprintCallable, Category="V3D|Script")
    bool CompileAndLoadSource(const FString& Source, FString& OutError);

    UFUNCTION(BlueprintCallable, Category="V3D|Script")
    bool LoadBinary(const TArray<uint8>& BinaryBytes, FString& OutError);

    UFUNCTION(BlueprintCallable, Category="V3D|Script")
    static bool CompileSourceToBinary(const FString& Source, TArray<uint8>& OutBinaryBytes, FString& OutError, bool bKeepSource = false);

    UFUNCTION(BlueprintCallable, Category="V3D|Script")
    bool TriggerStart();

    UFUNCTION(BlueprintCallable, Category="V3D|Script")
    bool TriggerInteract(AActor* InstigatorActor = nullptr);

    UFUNCTION(BlueprintCallable, Category="V3D|Script")
    bool TriggerEnter(AActor* OtherActor = nullptr);

    UFUNCTION(BlueprintCallable, Category="V3D|Script")
    bool TriggerExit(AActor* OtherActor = nullptr);

    UFUNCTION(BlueprintCallable, Category="V3D|Script")
    bool TriggerCustomEvent(FName EventName);

    UFUNCTION(BlueprintPure, Category="V3D|Script")
    bool IsScriptLoaded() const { return VM.is_loaded(); }

    UFUNCTION(BlueprintPure, Category="V3D|Script")
    bool GetNumberVariable(const FString& Name, double& OutValue) const;

    UFUNCTION(BlueprintCallable, Category="V3D|Script")
    bool SetNumberVariable(const FString& Name, double Value);

    UFUNCTION(BlueprintPure, Category="V3D|Script")
    bool GetVectorVariable(const FString& Name, FVector& OutValue) const;

    UFUNCTION(BlueprintCallable, Category="V3D|Script")
    bool SetVectorVariable(const FString& Name, const FVector& Value);

    UFUNCTION(BlueprintPure, Category="V3D|Script")
    bool GetBoolVariable(const FString& Name, bool& OutValue) const;

    UFUNCTION(BlueprintCallable, Category="V3D|Script")
    bool SetBoolVariable(const FString& Name, bool Value);

private:
    bool InvokeEventInternal(v3d::v3s::event_kind Kind, const v3d::v3s::value* Args, std::size_t ArgCount, const FString& EventName = FString());
    void UpdateTickState();

    v3d::v3s::vm VM;
    bool bStarted = false;
};
