// Copyright © 2026 BxKangKi. Licensed under the MIT License.

#pragma once

#include "CoreMinimal.h"
#include "Components/ActorComponent.h"
#include "Script/V3DLuaVM.h"
#include "V3DScriptComponent.generated.h"

class AActor;

/**
 * Actor component that executes a Lua 5.5 script bound to its owning AActor.
 * Supports loading from Lua source text or compiled Lua 5.5 bytecode ('LUAC') embedded in a .v3d model.
 * Ticking is automatically disabled when the loaded script has no tick handlers or timers.
 */
UCLASS(ClassGroup=(V3D), meta=(BlueprintSpawnableComponent))
class V3DRUNTIME_API UV3DScriptComponent final : public UActorComponent
{
    GENERATED_BODY()

public:
    UV3DScriptComponent();

    /** Optional inline Lua 5.5 source compiled automatically on BeginPlay when non-empty. */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="V3D|Script", meta=(MultiLine="true"))
    FString InlineScriptSource;

    /** Automatically run `on_start` after loading the script on BeginPlay. */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="V3D|Script")
    bool bAutoStart = true;

    /** Per-invocation Lua instruction budget preventing infinite loops from stalling the Game Thread. */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="V3D|Script", meta=(ClampMin="256", ClampMax="5000000"))
    int32 MaxInstructionsPerInvocation = 65536;

    virtual void BeginPlay() override;
    virtual void EndPlay(const EEndPlayReason::Type EndPlayReason) override;
    virtual void TickComponent(float DeltaTime, ELevelTick TickType, FActorComponentTickFunction* ThisTickFunction) override;

    UFUNCTION(BlueprintCallable, Category="V3D|Script")
    bool CompileAndLoadSource(const FString& Source, FString& OutError);

    UFUNCTION(BlueprintCallable, Category="V3D|Script")
    bool LoadBinary(const TArray<uint8>& BinaryBytes, FString& OutError);

    UFUNCTION(BlueprintCallable, Category="V3D|Script")
    static bool CompileSourceToBinary(const FString& Source, TArray<uint8>& OutBinaryBytes, FString& OutError, bool bStripDebug = false);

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
    bool IsScriptLoaded() const { return VM.IsLoaded(); }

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

    bool InvokeExposedFunction(const FString& FunctionName, const TArray<FString>& Args, FString& OutResult, FString& OutError);
    void CollectExposedFunctionNames(TArray<FString>& OutNames) const;
    bool HasExposedFunction(const FString& FunctionName) const;

    /** Called by UV3DScriptSubsystem when world loading finishes so deferred start()/tick() can run. */
    void HandleWorldLoadComplete();

private:
    void UpdateTickState();

    FV3DLuaVM VM;
    bool bStarted = false;
    bool bPendingStartAfterWorldLoad = false;
};
