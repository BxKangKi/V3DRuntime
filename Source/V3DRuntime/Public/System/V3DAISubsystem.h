// Copyright © 2026 BxKangKi. Licensed under the MIT License.

#pragma once

#include "CoreMinimal.h"
#include "Subsystems/WorldSubsystem.h"
#include "Format/v3dx.h"
#include "V3DAISubsystem.generated.h"

/**
 * World-scoped AI / Neural Inference subsystem for .v3dx games.
 * Loads embedded weight/encoder-decoder models (`v3dx.ai.model` CSTM nodes),
 * detects hardware acceleration backends (GPU/DirectML/Vulkan/Metal/NNE/CPU SIMD),
 * and runs memory-safe, multi-threaded inference callable from C++ and Lua.
 */
UCLASS()
class V3DRUNTIME_API UV3DAISubsystem final : public UWorldSubsystem
{
    GENERATED_BODY()

public:
    virtual void Initialize(FSubsystemCollectionBase& Collection) override;
    virtual void Deinitialize() override;

    /** Registers a raw CSTM `v3dx.ai.model` payload extracted from a .v3dx archive. */
    bool RegisterModelBlob(const FString& ModelName, const TArray<uint8>& CustomNodeBytes, FString& OutError);

    /** Unregisters all embedded AI model blobs (called on world unload). */
    void ClearRegisteredModels();

    /** Lists all available AI model names registered in the current world. */
    UFUNCTION(BlueprintPure, Category="V3D|AI")
    TArray<FString> ListAvailableModels() const;

    /** Returns a human-readable summary of active hardware inference acceleration. */
    UFUNCTION(BlueprintPure, Category="V3D|AI")
    FString GetHardwareBackendInfo() const;

    /** Loads a registered AI model into an active inference session handle. */
    uint32 LoadModel(const FString& ModelName, const FString& AccelHint, FString& OutError);

    /** Unloads an active inference session handle and releases its dequantized weights. */
    bool UnloadModel(uint32 Handle);

    /** Runs full forward inference (or encoder->decoder chain) on a loaded model. */
    bool Infer(uint32 Handle, const TArray<float>& Input, TArray<float>& OutOutput, FString& OutError);

    /** Runs only the encoder stage of an encoder-decoder model. */
    bool Encode(uint32 Handle, const TArray<float>& Input, TArray<float>& OutLatent, FString& OutError);

    /** Runs only the decoder stage of an encoder-decoder model. */
    bool Decode(uint32 Handle, const TArray<float>& Latent, TArray<float>& OutOutput, FString& OutError);

private:
    struct FPreparedLayer
    {
        uint32 InDim = 0;
        uint32 OutDim = 0;
        TArray<float> WeightsF32; // Pre-dequantized row-major [OutDim x InDim] for zero-alloc hot inference
        TArray<float> BiasF32;
    };

    struct FLoadedModelInstance
    {
        FString Name;
        uint8 Arch = V3DX_AI_ARCH_MLP;
        uint8 Activation = V3DX_AI_ACT_RELU;
        uint8 ResolvedAccel = V3DX_AI_ACCEL_CPU_SIMD;
        uint32 InputDim = 0;
        uint32 LatentDim = 0;
        uint32 OutputDim = 0;
        TArray<FPreparedLayer> EncoderLayers;
        TArray<FPreparedLayer> DecoderLayers;
        TArray<FPreparedLayer> MainLayers;
    };

    static bool PrepareLayerChain(const v3dx_ai_model_asset& Asset, const char* Prefix, TArray<FPreparedLayer>& OutLayers);
    static bool RunLayerChain(const TArray<FPreparedLayer>& Layers, uint8 HiddenActivation,
                              const TArray<float>& Input, TArray<float>& OutOutput, FString& OutError);
    void DetectHardwareBackend();

    FString CachedBackendInfo;
    uint8 DefaultResolvedAccel = V3DX_AI_ACCEL_CPU_SIMD;
    uint32 NextHandle = 1;
    TMap<FString, TArray<uint8>> RegisteredModelBlobs;
    TMap<uint32, FLoadedModelInstance> LoadedModels;
};
