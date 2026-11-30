// Copyright © 2026 BxKangKi. Licensed under the MIT License.

#include "System/V3DAISubsystem.h"
#include "Async/ParallelFor.h"
#include "HAL/PlatformMisc.h"
#include "Modules/ModuleManager.h"
#include "RHI.h"
#include <cmath>

namespace V3DAIPrivate
{
    FORCEINLINE float Activate(float Value, uint8 Act)
    {
        switch (Act)
        {
        case V3DX_AI_ACT_RELU:    return Value > 0.0f ? Value : 0.0f;
        case V3DX_AI_ACT_TANH:    return FMath::Tanh(Value);
        case V3DX_AI_ACT_SIGMOID: return 1.0f / (1.0f + FMath::Exp(-Value));
        case V3DX_AI_ACT_GELU:
        {
            const float C = 0.7978845608f * (Value + 0.044715f * Value * Value * Value);
            return 0.5f * Value * (1.0f + FMath::Tanh(C));
        }
        case V3DX_AI_ACT_SILU:    return Value / (1.0f + FMath::Exp(-Value));
        default:                  return Value;
        }
    }

    const v3dx_ai_tensor* FindTensor(const v3dx_ai_model_asset& Asset, const char* Name)
    {
        const size_t Len = FCStringAnsi::Strlen(Name);
        for (size_t i = 0; i < Asset.tensor_count; ++i)
        {
            if (Asset.tensors[i].name.size == Len &&
                FMemory::Memcmp(Asset.tensors[i].name.data, Name, Len) == 0)
            {
                return &Asset.tensors[i];
            }
        }
        return nullptr;
    }
}

void UV3DAISubsystem::Initialize(FSubsystemCollectionBase& Collection)
{
    Super::Initialize(Collection);
    DetectHardwareBackend();
}

void UV3DAISubsystem::Deinitialize()
{
    LoadedModels.Empty();
    RegisteredModelBlobs.Empty();
    Super::Deinitialize();
}

void UV3DAISubsystem::DetectHardwareBackend()
{
    const int32 Threads = FMath::Max(1, FPlatformMisc::NumberOfCoresIncludingHyperthreads());
    const bool bHasNNE = FModuleManager::Get().IsModuleLoaded(TEXT("NNE")) ||
                         FModuleManager::Get().IsModuleLoaded(TEXT("NNERuntimeORT"));
    FString RhiName = GDynamicRHI ? FString(GDynamicRHI->GetName()) : TEXT("None");

    if (RhiName.Contains(TEXT("D3D12"), ESearchCase::IgnoreCase))
    {
        DefaultResolvedAccel = V3DX_AI_ACCEL_GPU_DIRECTML;
    }
    else if (RhiName.Contains(TEXT("Vulkan"), ESearchCase::IgnoreCase))
    {
        DefaultResolvedAccel = V3DX_AI_ACCEL_GPU_VULKAN;
    }
    else if (RhiName.Contains(TEXT("Metal"), ESearchCase::IgnoreCase))
    {
        DefaultResolvedAccel = V3DX_AI_ACCEL_GPU_METAL;
    }
    else
    {
        DefaultResolvedAccel = V3DX_AI_ACCEL_CPU_SIMD;
    }

    CachedBackendInfo = FString::Printf(
        TEXT("RHI=%s | NNE=%s | ParallelCPU=%d threads | FP32/FP16/INT8/INT4"),
        *RhiName,
        bHasNNE ? TEXT("Available") : TEXT("BuiltInTensorEngine"),
        Threads);
}

bool UV3DAISubsystem::RegisterModelBlob(const FString& ModelName, const TArray<uint8>& CustomNodeBytes, FString& OutError)
{
    OutError.Reset();
    if (ModelName.IsEmpty() || CustomNodeBytes.IsEmpty())
    {
        OutError = TEXT("AI model name or payload is empty");
        return false;
    }
    v3dx_ai_model_asset Decoded{};
    char ErrBuf[256] = {};
    if (!v3dx_decode_ai_model(CustomNodeBytes.GetData(), static_cast<size_t>(CustomNodeBytes.Num()),
                              &Decoded, ErrBuf, sizeof(ErrBuf)))
    {
        OutError = UTF8_TO_TCHAR(ErrBuf);
        return false;
    }
    v3dx_free_ai_model(&Decoded);
    RegisteredModelBlobs.Add(ModelName, CustomNodeBytes);
    return true;
}

void UV3DAISubsystem::ClearRegisteredModels()
{
    LoadedModels.Empty();
    RegisteredModelBlobs.Empty();
}

TArray<FString> UV3DAISubsystem::ListAvailableModels() const
{
    TArray<FString> Names;
    RegisteredModelBlobs.GetKeys(Names);
    Names.Sort();
    return Names;
}

FString UV3DAISubsystem::GetHardwareBackendInfo() const
{
    return CachedBackendInfo;
}

bool UV3DAISubsystem::PrepareLayerChain(const v3dx_ai_model_asset& Asset, const char* Prefix,
                                        TArray<FPreparedLayer>& OutLayers)
{
    OutLayers.Reset();
    char WName[64];
    char BName[64];
    for (int32 LayerIdx = 0; LayerIdx < 64; ++LayerIdx)
    {
        FCStringAnsi::Snprintf(WName, sizeof(WName), "%s.%d.w", Prefix, LayerIdx);
        const v3dx_ai_tensor* Wt = V3DAIPrivate::FindTensor(Asset, WName);
        if (!Wt)
        {
            break;
        }
        if (Wt->rank != 2 || Wt->shape[0] == 0 || Wt->shape[1] == 0)
        {
            OutLayers.Reset();
            return false;
        }
        FPreparedLayer Layer;
        Layer.OutDim = Wt->shape[0];
        Layer.InDim = Wt->shape[1];
        const uint64 Count = static_cast<uint64>(Layer.OutDim) * Layer.InDim;
        if (Count > 32u * 1024u * 1024u || (!OutLayers.IsEmpty() && OutLayers.Last().OutDim != Layer.InDim))
        {
            OutLayers.Reset();
            return false;
        }
        Layer.WeightsF32.SetNumUninitialized(static_cast<int32>(Count));
        if (!v3dx_ai_dequantize_to_f32(Wt, Layer.WeightsF32.GetData(), Count))
        {
            OutLayers.Reset();
            return false;
        }
        FCStringAnsi::Snprintf(BName, sizeof(BName), "%s.%d.b", Prefix, LayerIdx);
        if (const v3dx_ai_tensor* Bt = V3DAIPrivate::FindTensor(Asset, BName))
        {
            if (v3dx_ai_tensor_element_count(Bt) != Layer.OutDim)
            {
                OutLayers.Reset();
                return false;
            }
            Layer.BiasF32.SetNumUninitialized(static_cast<int32>(Layer.OutDim));
            if (!v3dx_ai_dequantize_to_f32(Bt, Layer.BiasF32.GetData(), Layer.OutDim))
            {
                OutLayers.Reset();
                return false;
            }
        }
        OutLayers.Add(MoveTemp(Layer));
    }
    // An absent optional chain is valid. Reject a chain that would be truncated.
    FCStringAnsi::Snprintf(WName, sizeof(WName), "%s.64.w", Prefix);
    return !V3DAIPrivate::FindTensor(Asset, WName);
}

uint32 UV3DAISubsystem::LoadModel(const FString& ModelName, const FString& AccelHint, FString& OutError)
{
    OutError.Reset();
    const TArray<uint8>* Blob = RegisteredModelBlobs.Find(ModelName);
    if (!Blob)
    {
        OutError = FString::Printf(TEXT("AI model '%s' is not registered in this world"), *ModelName);
        return 0;
    }

    v3dx_ai_model_asset Asset{};
    char ErrBuf[256] = {};
    if (!v3dx_decode_ai_model(Blob->GetData(), static_cast<size_t>(Blob->Num()), &Asset, ErrBuf, sizeof(ErrBuf)))
    {
        OutError = UTF8_TO_TCHAR(ErrBuf);
        return 0;
    }

    FLoadedModelInstance Inst;
    Inst.Name = ModelName;
    Inst.Arch = Asset.arch;
    Inst.Activation = Asset.activation;
    Inst.InputDim = Asset.input_dim;
    Inst.LatentDim = Asset.latent_dim;
    Inst.OutputDim = Asset.output_dim;
    Inst.ResolvedAccel = AccelHint.Equals(TEXT("cpu"), ESearchCase::IgnoreCase)
        ? static_cast<uint8>(V3DX_AI_ACCEL_CPU_SIMD)
        : DefaultResolvedAccel;

    const bool bValid = PrepareLayerChain(Asset, "enc", Inst.EncoderLayers)
        && PrepareLayerChain(Asset, "dec", Inst.DecoderLayers)
        && PrepareLayerChain(Asset, "layer", Inst.MainLayers);
    v3dx_free_ai_model(&Asset);
    if (!bValid || (!Inst.EncoderLayers.IsEmpty() && !Inst.DecoderLayers.IsEmpty()
        && Inst.EncoderLayers.Last().OutDim != Inst.DecoderLayers[0].InDim))
    {
        OutError = FString::Printf(TEXT("AI model '%s' has incompatible layers"), *ModelName);
        return 0;
    }

    if (Inst.EncoderLayers.IsEmpty() && Inst.DecoderLayers.IsEmpty() && Inst.MainLayers.IsEmpty())
    {
        OutError = FString::Printf(TEXT("AI model '%s' has no executable weight layers"), *ModelName);
        return 0;
    }

    while (NextHandle == 0 || LoadedModels.Contains(NextHandle)) ++NextHandle;
    const uint32 Handle = NextHandle++;
    LoadedModels.Add(Handle, MoveTemp(Inst));
    return Handle;
}

bool UV3DAISubsystem::UnloadModel(uint32 Handle)
{
    return LoadedModels.Remove(Handle) > 0;
}

bool UV3DAISubsystem::RunLayerChain(const TArray<FPreparedLayer>& Layers, uint8 HiddenActivation,
                                    const TArray<float>& Input, TArray<float>& OutOutput, FString& OutError)
{
    if (&Input != &OutOutput) OutOutput.Reset();
    if (Layers.IsEmpty() || Input.IsEmpty())
    {
        OutError = TEXT("AI layer chain or input tensor is empty");
        return false;
    }

    TArray<float> Buffers[2];
    const TArray<float>* Cur = &Input;
    for (int32 LayerIdx = 0; LayerIdx < Layers.Num(); ++LayerIdx)
    {
        const FPreparedLayer& Layer = Layers[LayerIdx];
        if (static_cast<uint32>(Cur->Num()) != Layer.InDim)
        {
            OutError = FString::Printf(TEXT("AI input dim mismatch at layer %d: got %d, expected %u"),
                                       LayerIdx, Cur->Num(), Layer.InDim);
            return false;
        }
        TArray<float>& Next = Buffers[LayerIdx & 1];
        Next.SetNumUninitialized(static_cast<int32>(Layer.OutDim), EAllowShrinking::No);
        const uint8 Act = (LayerIdx + 1 < Layers.Num()) ? HiddenActivation : static_cast<uint8>(V3DX_AI_ACT_NONE);
        const float* CurData = Cur->GetData();
        const float* WData = Layer.WeightsF32.GetData();
        const float* BData = Layer.BiasF32.Num() == static_cast<int32>(Layer.OutDim) ? Layer.BiasF32.GetData() : nullptr;
        float* OutData = Next.GetData();
        const uint32 InDim = Layer.InDim;
        const uint32 OutDim = Layer.OutDim;

        // Multi-threaded parallel matvec when layer work is large enough to amortize dispatch.
        const bool bUseParallel = (static_cast<uint64>(InDim) * static_cast<uint64>(OutDim)) >= 16384u;
        const auto EvaluateRow = [&](int32 RowIdx)
        {
            const float* Row = WData + static_cast<size_t>(RowIdx) * static_cast<size_t>(InDim);
            float Acc = BData ? BData[RowIdx] : 0.0f;
            for (uint32 i = 0; i < InDim; ++i)
            {
                Acc += Row[i] * CurData[i];
            }
            OutData[RowIdx] = V3DAIPrivate::Activate(Acc, Act);
        };
        if (bUseParallel) ParallelFor(static_cast<int32>(OutDim), EvaluateRow);
        else for (int32 Row = 0; Row < static_cast<int32>(OutDim); ++Row) EvaluateRow(Row);
        Cur = &Next;
    }
    OutOutput = MoveTemp(Buffers[(Layers.Num() - 1) & 1]);
    return true;
}

bool UV3DAISubsystem::Encode(uint32 Handle, const TArray<float>& Input, TArray<float>& OutLatent, FString& OutError)
{
    OutError.Reset();
    const FLoadedModelInstance* Inst = LoadedModels.Find(Handle);
    if (!Inst)
    {
        OutError = TEXT("Invalid AI model handle");
        return false;
    }
    if (Inst->EncoderLayers.IsEmpty())
    {
        OutError = TEXT("AI model has no encoder layers");
        return false;
    }
    return RunLayerChain(Inst->EncoderLayers, Inst->Activation, Input, OutLatent, OutError);
}

bool UV3DAISubsystem::Decode(uint32 Handle, const TArray<float>& Latent, TArray<float>& OutOutput, FString& OutError)
{
    OutError.Reset();
    const FLoadedModelInstance* Inst = LoadedModels.Find(Handle);
    if (!Inst)
    {
        OutError = TEXT("Invalid AI model handle");
        return false;
    }
    if (Inst->DecoderLayers.IsEmpty())
    {
        OutError = TEXT("AI model has no decoder layers");
        return false;
    }
    return RunLayerChain(Inst->DecoderLayers, Inst->Activation, Latent, OutOutput, OutError);
}

bool UV3DAISubsystem::Infer(uint32 Handle, const TArray<float>& Input, TArray<float>& OutOutput, FString& OutError)
{
    OutError.Reset();
    const FLoadedModelInstance* Inst = LoadedModels.Find(Handle);
    if (!Inst)
    {
        OutError = TEXT("Invalid AI model handle");
        return false;
    }
    if (!Inst->EncoderLayers.IsEmpty() && !Inst->DecoderLayers.IsEmpty())
    {
        TArray<float> Latent;
        if (!RunLayerChain(Inst->EncoderLayers, Inst->Activation, Input, Latent, OutError))
        {
            return false;
        }
        return RunLayerChain(Inst->DecoderLayers, Inst->Activation, Latent, OutOutput, OutError);
    }
    return RunLayerChain(Inst->MainLayers, Inst->Activation, Input, OutOutput, OutError);
}
