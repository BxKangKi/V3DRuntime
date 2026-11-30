// Copyright © 2026 BxKangKi. Licensed under the MIT License.
#include "System/V3DMaterialTextureArray.h"
#include "WorldArchivePixelFormat.h"
#include "System/V3DImpostor.h"
#include "System/V3DTerrain.h"
#include "Async/ParallelFor.h"
#include "Engine/Texture.h"
#include "PixelFormat.h"
#include <array>

namespace V3DMaterialArrayPrivate
{
    inline float SRGBToLinear(const uint8 Byte)
    {
        const float C = static_cast<float>(Byte) / 255.0f;
        return C <= 0.04045f ? C / 12.92f : FMath::Pow((C + 0.055f) / 1.055f, 2.4f);
    }

    inline uint8 FloatToByte(const float V)
    {
        return static_cast<uint8>(FMath::Clamp(FMath::RoundToInt(FMath::Clamp(V, 0.0f, 1.0f) * 255.0f), 0, 255));
    }

    // Initialized when the module loads, before any parallel material builds start.
    const std::array<uint8, 256> LinearByteTable = []
    {
        std::array<uint8, 256> Values{};
        for (int32 Index = 0; Index < 256; ++Index)
            Values[Index] = FloatToByte(SRGBToLinear(static_cast<uint8>(Index)));
        return Values;
    }();

    inline int32 RoundDownPowerOfTwo(const int32 Value, const int32 MinVal, const int32 MaxVal)
    {
        const int32 Clamped = FMath::Clamp(Value, MinVal, MaxVal);
        int32 P = MinVal;
        while ((P << 1) <= Clamped) P <<= 1;
        return P;
    }

    inline bool IsReplacedPBRTextureParam(const FString& Name)
    {
        return Name.Equals(TEXT("baseColorTexture"), ESearchCase::IgnoreCase)
            || Name.Equals(TEXT("normalTexture"), ESearchCase::IgnoreCase)
            || Name.Equals(TEXT("metallicRoughnessTexture"), ESearchCase::IgnoreCase)
            || Name.Equals(TEXT("occlusionTexture"), ESearchCase::IgnoreCase)
            || Name.Equals(TEXT("emissiveTexture"), ESearchCase::IgnoreCase);
    }

    void FillSliceDefault(const int32 DstSize, const FLinearColor& DefaultFill, uint8* OutSliceBGRA)
    {
        const uint8 Pixel[4] = {FloatToByte(DefaultFill.B), FloatToByte(DefaultFill.G),
            FloatToByte(DefaultFill.R), FloatToByte(DefaultFill.A)};
        uint32 PackedPixel = 0;
        FMemory::Memcpy(&PackedPixel, Pixel, sizeof(PackedPixel));
        const int64 PixelCount = static_cast<int64>(DstSize) * DstSize;
        if ((reinterpret_cast<UPTRINT>(OutSliceBGRA) & 3u) == 0u)
        {
            uint32* Dst32 = reinterpret_cast<uint32*>(OutSliceBGRA);
            for (int64 I = 0; I < PixelCount; ++I)
            {
                Dst32[I] = PackedPixel;
            }
        }
        else
        {
            for (int64 I = 0; I < PixelCount; ++I)
            {
                FMemory::Memcpy(OutSliceBGRA + I * sizeof(Pixel), Pixel, sizeof(Pixel));
            }
        }
    }

    float ResolveMaterialNormalScale(const FGWorldBakedMaterial& Mat)
    {
        for (const FGWorldBakedScalarParameter& Param : Mat.Scalars)
        {
            if (Param.Name.Equals(TEXT("normalScale"), ESearchCase::IgnoreCase)
                && FMath::IsFinite(Param.Value) && Param.Value >= 0.0f)
            {
                return FMath::Clamp(Param.Value, 0.0f, 8.0f);
            }
        }
        return 1.0f;
    }

    FORCEINLINE void EncodeNormalBGRA(
        float NX, float NY, float NZ,
        const float NormalScale,
        const bool bFlipGreen,
        const bool bReconstructZ,
        uint8* DstBGRA)
    {
        if (bReconstructZ)
        {
            const float ZSq = 1.0f - NX * NX - NY * NY;
            NZ = ZSq > 0.0f ? FMath::Sqrt(ZSq) : 0.0f;
        }
        NX *= NormalScale;
        NY *= (bFlipGreen ? -NormalScale : NormalScale);
        NZ = FMath::Max(NZ, 1.0e-4f);
        const float LenSq = NX * NX + NY * NY + NZ * NZ;
        if (LenSq > 1.0e-8f)
        {
            const float InvLen = FMath::InvSqrt(LenSq);
            NX *= InvLen;
            NY *= InvLen;
            NZ *= InvLen;
        }
        else
        {
            NX = 0.0f;
            NY = 0.0f;
            NZ = 1.0f;
        }
        DstBGRA[0] = FloatToByte(NZ * 0.5f + 0.5f);
        DstBGRA[1] = FloatToByte(NY * 0.5f + 0.5f);
        DstBGRA[2] = FloatToByte(NX * 0.5f + 0.5f);
        DstBGRA[3] = 255;
    }

    void SampleSourceSlice(
        const FGWorldBakedTexture* Tex,
        const int32 DstSize,
        const bool bConvertSRGBToLinear,
        const FLinearColor& DefaultFill,
        uint8* OutSliceBGRA,
        const bool bIsNormalSlice = false,
        const float NormalScale = 1.0f,
        const bool bForceOpaqueAlpha = false)
    {
        if (!Tex || Tex->bTextureArray)
        {
            FillSliceDefault(DstSize, DefaultFill, OutSliceBGRA);
            return;
        }

        const TArray<FGWorldBakedTextureMip>* SourceMips = nullptr;
        EPixelFormat SourceFmt = PF_Unknown;
        v3d::texture_format PortableFmt = v3d::texture_format::unknown;

        if (!Tex->Mips.IsEmpty())
        {
            const EPixelFormat PrimaryFmt = static_cast<EPixelFormat>(Tex->PixelFormat);
            const v3d::texture_format PrimaryPortable = WorldArchivePixelFormat::ToPortable(PrimaryFmt);
            if (v3d::get_texture_format_desc(PrimaryPortable).sw_rgba8_decodable)
            {
                SourceMips = &Tex->Mips;
                SourceFmt = PrimaryFmt;
                PortableFmt = PrimaryPortable;
            }
        }
        if (!SourceMips && !Tex->AltMips.IsEmpty())
        {
            const EPixelFormat AltFmt = static_cast<EPixelFormat>(Tex->AltPixelFormat);
            const v3d::texture_format AltPortable = WorldArchivePixelFormat::ToPortable(AltFmt);
            if (v3d::get_texture_format_desc(AltPortable).sw_rgba8_decodable)
            {
                SourceMips = &Tex->AltMips;
                SourceFmt = AltFmt;
                PortableFmt = AltPortable;
            }
        }

        if (!SourceMips || SourceMips->IsEmpty())
        {
            FillSliceDefault(DstSize, DefaultFill, OutSliceBGRA);
            return;
        }

        // Select the deepest stored mip that still meets DstSize to avoid unnecessary high-res decoding & aliasing.
        int32 SelectedMipIdx = 0;
        for (int32 MipIdx = 0; MipIdx < SourceMips->Num(); ++MipIdx)
        {
            const FGWorldBakedTextureMip& Candidate = (*SourceMips)[MipIdx];
            if (Candidate.SizeX >= DstSize && Candidate.SizeY >= DstSize && !Candidate.Bytes.IsEmpty())
            {
                SelectedMipIdx = MipIdx;
            }
            else
            {
                break;
            }
        }

        const FGWorldBakedTextureMip& Src = (*SourceMips)[SelectedMipIdx];
        if (Src.SizeX <= 0 || Src.SizeY <= 0 || Src.Bytes.IsEmpty())
        {
            FillSliceDefault(DstSize, DefaultFill, OutSliceBGRA);
            return;
        }

        const uint8* SrcPixels = nullptr;
        bool bBGRA = false;
        std::vector<std::uint8_t> DecodedRGBA8;

        if (SourceFmt == PF_B8G8R8A8 || SourceFmt == PF_R8G8B8A8)
        {
            const int64 RequiredBytes = static_cast<int64>(Src.SizeX) * Src.SizeY * 4;
            if (Src.Bytes.Num() < RequiredBytes)
            {
                FillSliceDefault(DstSize, DefaultFill, OutSliceBGRA);
                return;
            }
            SrcPixels = Src.Bytes.GetData();
            bBGRA = (SourceFmt == PF_B8G8R8A8);
        }
        else
        {
            // Decode compressed (BC1/BC3/ETC2) or 1/2-channel portable mip into RGBA8 for array packing.
            std::string DecodeError;
            if (!v3d::decode_mip_to_rgba8(
                    PortableFmt,
                    static_cast<std::uint32_t>(Src.SizeX),
                    static_cast<std::uint32_t>(Src.SizeY),
                    1u,
                    Src.Bytes.GetData(),
                    static_cast<std::size_t>(Src.Bytes.Num()),
                    DecodedRGBA8,
                    DecodeError)
                || DecodedRGBA8.size() < static_cast<std::size_t>(Src.SizeX) * static_cast<std::size_t>(Src.SizeY) * 4u)
            {
                FillSliceDefault(DstSize, DefaultFill, OutSliceBGRA);
                return;
            }
            SrcPixels = DecodedRGBA8.data();
            bBGRA = false;
        }

        const uint8* LinearBytes = (!bIsNormalSlice && bConvertSRGBToLinear && Tex->bSRGB)
            ? LinearByteTable.data() : nullptr;
        const bool bTwoChannelNormal = bIsNormalSlice && (SourceFmt == PF_R8G8 || SourceFmt == PF_BC5);

        if (!bIsNormalSlice && !LinearBytes && !bForceOpaqueAlpha && bBGRA && Src.SizeX == DstSize && Src.SizeY == DstSize)
        {
            FMemory::Memcpy(OutSliceBGRA, SrcPixels, static_cast<SIZE_T>(DstSize) * DstSize * 4);
            return;
        }

        const int32 RIdx = bBGRA ? 2 : 0;
        const int32 BIdx = bBGRA ? 0 : 2;
        constexpr float Inv255x2 = 2.0f / 255.0f;

        if (Src.SizeX == DstSize && Src.SizeY == DstSize)
        {
            const int64 PixelCount = static_cast<int64>(DstSize) * DstSize;
            for (int64 I = 0; I < PixelCount; ++I)
            {
                const uint8* P = SrcPixels + I * 4;
                uint8* Dst = OutSliceBGRA + I * 4;
                const uint8 RByte = P[RIdx];
                const uint8 GByte = P[1];
                const uint8 BByte = P[BIdx];
                if (bIsNormalSlice)
                {
                    const float NX = static_cast<float>(RByte) * Inv255x2 - 1.0f;
                    const float NY = static_cast<float>(GByte) * Inv255x2 - 1.0f;
                    const float NZ = static_cast<float>(BByte) * Inv255x2 - 1.0f;
                    const bool bNeedZ = bTwoChannelNormal || (BByte == 0);
                    EncodeNormalBGRA(NX, NY, NZ, NormalScale, true, bNeedZ, Dst);
                }
                else
                {
                    Dst[0] = LinearBytes ? LinearBytes[BByte] : BByte;
                    Dst[1] = LinearBytes ? LinearBytes[GByte] : GByte;
                    Dst[2] = LinearBytes ? LinearBytes[RByte] : RByte;
                    Dst[3] = bForceOpaqueAlpha ? 255 : P[3];
                }
            }
            return;
        }

        const float ScaleX = static_cast<float>(Src.SizeX) / static_cast<float>(DstSize);
        const float ScaleY = static_cast<float>(Src.SizeY) / static_cast<float>(DstSize);
        const int32 MaxSrcX = Src.SizeX - 1;
        const int32 MaxSrcY = Src.SizeY - 1;
        const int64 SrcStride = static_cast<int64>(Src.SizeX) * 4;

        // Precompute 1D X-axis bilinear sample offsets and weights once (O(DstSize) instead of O(DstSize^2)).
        TArray<int64, TInlineAllocator<1024>> X0ByteOffsets;
        TArray<int64, TInlineAllocator<1024>> X1ByteOffsets;
        TArray<float, TInlineAllocator<1024>> FXWeights;
        X0ByteOffsets.SetNumUninitialized(DstSize);
        X1ByteOffsets.SetNumUninitialized(DstSize);
        FXWeights.SetNumUninitialized(DstSize);
        for (int32 X = 0; X < DstSize; ++X)
        {
            const float SrcXF = (static_cast<float>(X) + 0.5f) * ScaleX - 0.5f;
            const int32 X0 = FMath::Clamp(FMath::FloorToInt(SrcXF), 0, MaxSrcX);
            const int32 X1 = FMath::Min(X0 + 1, MaxSrcX);
            X0ByteOffsets[X] = static_cast<int64>(X0) * 4;
            X1ByteOffsets[X] = static_cast<int64>(X1) * 4;
            FXWeights[X] = FMath::Clamp(SrcXF - static_cast<float>(X0), 0.0f, 1.0f);
        }

        for (int32 Y = 0; Y < DstSize; ++Y)
        {
            const float SrcYF = (static_cast<float>(Y) + 0.5f) * ScaleY - 0.5f;
            const int32 Y0 = FMath::Clamp(FMath::FloorToInt(SrcYF), 0, MaxSrcY);
            const int32 Y1 = FMath::Min(Y0 + 1, MaxSrcY);
            const float FY = FMath::Clamp(SrcYF - static_cast<float>(Y0), 0.0f, 1.0f);
            const float InvFY = 1.0f - FY;
            const uint8* Row0 = SrcPixels + static_cast<int64>(Y0) * SrcStride;
            const uint8* Row1 = SrcPixels + static_cast<int64>(Y1) * SrcStride;
            uint8* DstRow = OutSliceBGRA + static_cast<int64>(Y) * DstSize * 4;

            for (int32 X = 0; X < DstSize; ++X)
            {
                const int64 X0Off = X0ByteOffsets[X];
                const int64 X1Off = X1ByteOffsets[X];
                const float FX = FXWeights[X];
                const float InvFX = 1.0f - FX;

                const uint8* P00 = Row0 + X0Off;
                const uint8* P10 = Row0 + X1Off;
                const uint8* P01 = Row1 + X0Off;
                const uint8* P11 = Row1 + X1Off;

                const float W00 = InvFX * InvFY;
                const float W10 = FX * InvFY;
                const float W01 = InvFX * FY;
                const float W11 = FX * FY;

                const uint8 RByte = static_cast<uint8>(FMath::Clamp(FMath::RoundToInt(P00[RIdx] * W00 + P10[RIdx] * W10 + P01[RIdx] * W01 + P11[RIdx] * W11), 0, 255));
                const uint8 GByte = static_cast<uint8>(FMath::Clamp(FMath::RoundToInt(P00[1] * W00 + P10[1] * W10 + P01[1] * W01 + P11[1] * W11), 0, 255));
                const uint8 BByte = static_cast<uint8>(FMath::Clamp(FMath::RoundToInt(P00[BIdx] * W00 + P10[BIdx] * W10 + P01[BIdx] * W01 + P11[BIdx] * W11), 0, 255));

                uint8* Dst = DstRow + static_cast<int64>(X) * 4;
                if (bIsNormalSlice)
                {
                    const float NX = static_cast<float>(RByte) * Inv255x2 - 1.0f;
                    const float NY = static_cast<float>(GByte) * Inv255x2 - 1.0f;
                    const float NZ = static_cast<float>(BByte) * Inv255x2 - 1.0f;
                    const bool bNeedZ = bTwoChannelNormal || (BByte == 0);
                    EncodeNormalBGRA(NX, NY, NZ, NormalScale, true, bNeedZ, Dst);
                }
                else
                {
                    Dst[0] = LinearBytes ? LinearBytes[BByte] : BByte;
                    Dst[1] = LinearBytes ? LinearBytes[GByte] : GByte;
                    Dst[2] = LinearBytes ? LinearBytes[RByte] : RByte;
                    Dst[3] = bForceOpaqueAlpha ? 255
                        : static_cast<uint8>(FMath::Clamp(FMath::RoundToInt(P00[3] * W00 + P10[3] * W10 + P01[3] * W01 + P11[3] * W11), 0, 255));
                }
            }
        }
    }

    void BuildLinearArrayMips(const int32 BaseSize, const int32 NumLayers, TArray<uint8>&& TopBytes,
        TArray<FGWorldBakedTextureMip>& OutMips, const bool bAllowParallel = true)
    {
        OutMips.Reset();
        OutMips.Reserve(12);
        FGWorldBakedTextureMip Top;
        Top.SizeX = BaseSize;
        Top.SizeY = BaseSize;
        Top.SizeZ = NumLayers;
        Top.Bytes = MoveTemp(TopBytes);
        OutMips.Add(MoveTemp(Top));

        int32 Cur = BaseSize;
        while (Cur > 1)
        {
            const FGWorldBakedTextureMip& Prev = OutMips.Last();
            const int32 NextSize = FMath::Max(1, Cur >> 1);
            FGWorldBakedTextureMip Next;
            Next.SizeX = NextSize;
            Next.SizeY = NextSize;
            Next.SizeZ = NumLayers;
            Next.Bytes.SetNumUninitialized(static_cast<int64>(NextSize) * NextSize * NumLayers * 4);

            const int64 PrevStride = static_cast<int64>(Prev.SizeX) * Prev.SizeY * 4;
            const int64 NextStride = static_cast<int64>(NextSize) * NextSize * 4;

            const auto ProcessLayer = [&](const int32 Layer)
            {
                const uint8* SrcL = Prev.Bytes.GetData() + Layer * PrevStride;
                uint8* DstL = Next.Bytes.GetData() + Layer * NextStride;
                const bool bNormalLayer = (Layer == V3DMaterialTextureArray::SliceNormal);
                for (int32 Y = 0; Y < NextSize; ++Y)
                {
                    for (int32 X = 0; X < NextSize; ++X)
                    {
                        uint8* OutP = DstL + (static_cast<int64>(Y) * NextSize + X) * 4;
                        if (bNormalLayer)
                        {
                            float SumX = 0.0f, SumY = 0.0f, SumZ = 0.0f;
                            for (int32 DY = 0; DY < 2; ++DY)
                            {
                                const int32 SY = FMath::Min(Y * 2 + DY, Prev.SizeY - 1);
                                for (int32 DX = 0; DX < 2; ++DX)
                                {
                                    const int32 SX = FMath::Min(X * 2 + DX, Prev.SizeX - 1);
                                    const uint8* P = SrcL + (static_cast<int64>(SY) * Prev.SizeX + SX) * 4;
                                    SumZ += (static_cast<float>(P[0]) / 255.0f) * 2.0f - 1.0f;
                                    SumY += (static_cast<float>(P[1]) / 255.0f) * 2.0f - 1.0f;
                                    SumX += (static_cast<float>(P[2]) / 255.0f) * 2.0f - 1.0f;
                                }
                            }
                            EncodeNormalBGRA(SumX * 0.25f, SumY * 0.25f, SumZ * 0.25f, 1.0f, false, false, OutP);
                        }
                        else
                        {
                            uint32 Sum[4] = {0, 0, 0, 0};
                            for (int32 DY = 0; DY < 2; ++DY)
                            {
                                const int32 SY = FMath::Min(Y * 2 + DY, Prev.SizeY - 1);
                                for (int32 DX = 0; DX < 2; ++DX)
                                {
                                    const int32 SX = FMath::Min(X * 2 + DX, Prev.SizeX - 1);
                                    const uint8* P = SrcL + (static_cast<int64>(SY) * Prev.SizeX + SX) * 4;
                                    for (int32 C = 0; C < 4; ++C) Sum[C] += P[C];
                                }
                            }
                            for (int32 C = 0; C < 4; ++C) OutP[C] = static_cast<uint8>((Sum[C] + 2) >> 2);
                        }
                    }
                }
            };
            if (bAllowParallel && NextSize >= 128)
            {
                ParallelFor(NumLayers, ProcessLayer);
            }
            else
            {
                for (int32 Layer = 0; Layer < NumLayers; ++Layer) ProcessLayer(Layer);
            }
            OutMips.Add(MoveTemp(Next));
            Cur = NextSize;
        }
    }
}

bool V3DMaterialTextureArray::PackMaterials(
    FGWorldBakedModel& Model,
    FString& OutError,
    const int32 MaxResolution)
{
    OutError.Reset();
    if (Model.Materials.IsEmpty())
    {
        return true;
    }

    TMap<int32, const FGWorldBakedTexture*> TextureById;
    int32 NextTextureId = 0;
    for (const FGWorldBakedTexture& Tex : Model.Textures)
    {
        TextureById.Add(Tex.TextureId, &Tex);
        NextTextureId = FMath::Max(NextTextureId, Tex.TextureId + 1);
    }

    const int32 CapRes = V3DMaterialArrayPrivate::RoundDownPowerOfTwo(MaxResolution, 64, 2048);
    TArray<FGWorldBakedTexture> PackedTextures;

    for (FGWorldBakedMaterial& Mat : Model.Materials)
    {
        if (V3DTerrain::IsPaletteMaterial(Mat) || V3DImpostor::IsImpostorMaterial(Mat))
        {
            continue;
        }

        const bool bAlreadyPacked = Mat.Textures.ContainsByPredicate([](const FGWorldBakedTextureParameter& P)
        {
            return P.Name.Equals(ArrayTextureParamName, ESearchCase::IgnoreCase);
        });
        if (bAlreadyPacked) continue;

        const FGWorldBakedTexture* BaseColorTex = nullptr;
        const FGWorldBakedTexture* NormalTex = nullptr;
        const FGWorldBakedTexture* ORMTex = nullptr;
        const FGWorldBakedTexture* EmissiveTex = nullptr;

        for (const FGWorldBakedTextureParameter& Param : Mat.Textures)
        {
            const FGWorldBakedTexture* const* Found = TextureById.Find(Param.TextureId);
            if (!Found || !(*Found) || (*Found)->bTextureArray) continue;

            if (Param.Name.Equals(TEXT("baseColorTexture"), ESearchCase::IgnoreCase))
                BaseColorTex = *Found;
            else if (Param.Name.Equals(TEXT("normalTexture"), ESearchCase::IgnoreCase))
                NormalTex = *Found;
            else if (Param.Name.Equals(TEXT("metallicRoughnessTexture"), ESearchCase::IgnoreCase)
                || Param.Name.Equals(TEXT("occlusionTexture"), ESearchCase::IgnoreCase))
                ORMTex = *Found;
            else if (Param.Name.Equals(TEXT("emissiveTexture"), ESearchCase::IgnoreCase))
                EmissiveTex = *Found;
        }

        int32 MaxDim = 0;
        for (const FGWorldBakedTexture* Candidate : { BaseColorTex, NormalTex, ORMTex, EmissiveTex })
        {
            if (Candidate)
            {
                MaxDim = FMath::Max(MaxDim, FMath::Max(Candidate->SizeX, Candidate->SizeY));
            }
        }
        // Solid-color materials with zero source textures still receive a compact 1x1x4 neutral array.
        const int32 TargetSize = MaxDim > 0
            ? V3DMaterialArrayPrivate::RoundDownPowerOfTwo(MaxDim, 1, CapRes)
            : 1;
        const int64 SliceBytes = static_cast<int64>(TargetSize) * TargetSize * 4;

        TArray<uint8> Combined;
        Combined.SetNumUninitialized(SliceBytes * SliceCount);

        // Fixed constant slices:
        //   0: BaseColor (RGB) + Opacity (A)
        //   1: Tangent-space Normal (RGB, UNORM [0,1])
        //   2: ORM (Occlusion, Roughness, Metallic)
        //   3: Emissive (RGB)
        const FGWorldBakedTexture* SliceSources[SliceCount] = { BaseColorTex, NormalTex, ORMTex, EmissiveTex };
        const bool SliceSRGB[SliceCount] = { true, false, false, true };
        const FLinearColor SliceDefaults[SliceCount] = {
            FLinearColor::White,
            FLinearColor(0.5f, 0.5f, 1.0f, 1.0f),
            FLinearColor::White,
            FLinearColor::Black
        };
        const float MatNormalScale = V3DMaterialArrayPrivate::ResolveMaterialNormalScale(Mat);
        ParallelFor(SliceCount, [&](const int32 SliceIdx)
        {
            V3DMaterialArrayPrivate::SampleSourceSlice(
                SliceSources[SliceIdx],
                TargetSize,
                SliceSRGB[SliceIdx],
                SliceDefaults[SliceIdx],
                Combined.GetData() + SliceBytes * SliceIdx,
                SliceIdx == SliceNormal,
                MatNormalScale,
                SliceIdx != SliceBaseColor);
        });

        const int32 ArrayTexId = NextTextureId++;
        FGWorldBakedTexture ArrayTex;
        ArrayTex.TextureId = ArrayTexId;
        ArrayTex.Name = Mat.Name + TEXT("_MaterialArray");
        ArrayTex.SizeX = TargetSize;
        ArrayTex.SizeY = TargetSize;
        ArrayTex.NumLayers = SliceCount;
        ArrayTex.bTextureArray = true;
        ArrayTex.PixelFormat = static_cast<int32>(PF_B8G8R8A8);
        ArrayTex.AddressX = static_cast<uint8>(TA_Wrap);
        ArrayTex.AddressY = static_cast<uint8>(TA_Wrap);
        ArrayTex.Filter = static_cast<uint8>(TF_Trilinear);
        ArrayTex.LODGroup = static_cast<uint8>(TEXTUREGROUP_World);
        ArrayTex.bSRGB = false;
        V3DMaterialArrayPrivate::BuildLinearArrayMips(TargetSize, SliceCount, MoveTemp(Combined), ArrayTex.Mips);

        PackedTextures.Add(MoveTemp(ArrayTex));

        // Replace separate Texture2D PBR slots with the single Texture2DArray parameter.
        Mat.Textures.RemoveAll([](const FGWorldBakedTextureParameter& P)
        {
            return V3DMaterialArrayPrivate::IsReplacedPBRTextureParam(P.Name);
        });
        Mat.Textures.Add({ ArrayTextureParamName, ArrayTexId });
    }

    if (!PackedTextures.IsEmpty())
    {
        Model.Textures.Append(MoveTemp(PackedTextures));
    }

    // Prune unreferenced separate Texture2D entries and compact TextureIds cleanly.
    TSet<int32> ReferencedIds;
    for (const FGWorldBakedMaterial& Mat : Model.Materials)
    {
        for (const FGWorldBakedTextureParameter& Param : Mat.Textures)
        {
            if (Param.TextureId != INDEX_NONE)
            {
                ReferencedIds.Add(Param.TextureId);
            }
        }
    }

    TArray<FGWorldBakedTexture> CompactTextures;
    CompactTextures.Reserve(ReferencedIds.Num());
    TMap<int32, int32> OldToNewId;
    for (FGWorldBakedTexture& Tex : Model.Textures)
    {
        if (!ReferencedIds.Contains(Tex.TextureId)) continue;
        const int32 NewId = CompactTextures.Num();
        OldToNewId.Add(Tex.TextureId, NewId);
        Tex.TextureId = NewId;
        CompactTextures.Add(MoveTemp(Tex));
    }
    Model.Textures = MoveTemp(CompactTextures);

    for (FGWorldBakedMaterial& Mat : Model.Materials)
    {
        for (FGWorldBakedTextureParameter& Param : Mat.Textures)
        {
            if (const int32* Mapped = OldToNewId.Find(Param.TextureId))
            {
                Param.TextureId = *Mapped;
            }
        }
    }

    return true;
}

bool V3DMaterialTextureArray::PackBundle(FGWorldBakedAssetBundle& Bundle, TFunctionRef<bool()> ShouldCancel)
{
    if (Bundle.Materials.IsEmpty())
    {
        return !ShouldCancel();
    }

    TMap<int32, const FGWorldBakedTexture*> TextureById;
    TextureById.Reserve(Bundle.Textures.Num());
    for (const FGWorldBakedTexture& Tex : Bundle.Textures)
    {
        TextureById.Add(Tex.TextureId, &Tex);
    }

    const int32 CapRes = Bundle.MaxTextureResolution > 0
        ? V3DMaterialArrayPrivate::RoundDownPowerOfTwo(Bundle.MaxTextureResolution, 64, 2048)
        : 1024;

    TArray<FGWorldBakedTexture> PackedArrays;
    PackedArrays.Reserve(Bundle.Materials.Num());
    TSet<int32> ReplacedTextureIds;

    for (FGWorldBakedMaterial& Mat : Bundle.Materials)
    {
        if (ShouldCancel()) return false;
        if (V3DTerrain::IsPaletteMaterial(Mat) || V3DImpostor::IsImpostorMaterial(Mat))
        {
            continue;
        }
        const bool bAlreadyHasArray = Mat.Textures.ContainsByPredicate([](const FGWorldBakedTextureParameter& P)
        {
            return P.Name.Equals(ArrayTextureParamName, ESearchCase::IgnoreCase);
        });
        if (bAlreadyHasArray) continue;

        const FGWorldBakedTexture* BaseColorTex = nullptr;
        const FGWorldBakedTexture* NormalTex = nullptr;
        const FGWorldBakedTexture* ORMTex = nullptr;
        const FGWorldBakedTexture* EmissiveTex = nullptr;

        for (const FGWorldBakedTextureParameter& Param : Mat.Textures)
        {
            const FGWorldBakedTexture* const* Found = TextureById.Find(Param.TextureId);
            if (!Found || !(*Found) || (*Found)->bTextureArray) continue;

            if (Param.Name.Equals(TEXT("baseColorTexture"), ESearchCase::IgnoreCase))
                BaseColorTex = *Found;
            else if (Param.Name.Equals(TEXT("normalTexture"), ESearchCase::IgnoreCase))
                NormalTex = *Found;
            else if (Param.Name.Equals(TEXT("metallicRoughnessTexture"), ESearchCase::IgnoreCase)
                || Param.Name.Equals(TEXT("occlusionTexture"), ESearchCase::IgnoreCase))
                ORMTex = *Found;
            else if (Param.Name.Equals(TEXT("emissiveTexture"), ESearchCase::IgnoreCase))
                EmissiveTex = *Found;
        }

        int32 MaxDim = 0;
        for (const FGWorldBakedTexture* Candidate : { BaseColorTex, NormalTex, ORMTex, EmissiveTex })
        {
            if (Candidate && Candidate->SizeX > 0 && Candidate->SizeY > 0)
            {
                MaxDim = FMath::Max(MaxDim, FMath::Max(Candidate->SizeX, Candidate->SizeY));
            }
        }
        const int32 TargetSize = MaxDim > 0
            ? V3DMaterialArrayPrivate::RoundDownPowerOfTwo(MaxDim, 1, CapRes)
            : 1;
        const int64 SliceBytes = static_cast<int64>(TargetSize) * TargetSize * 4;
        if (SliceBytes <= 0 || SliceBytes * SliceCount > 128ll * 1024ll * 1024ll)
        {
            continue;
        }

        TArray<uint8> Combined;
        Combined.SetNumUninitialized(SliceBytes * SliceCount);

        const FGWorldBakedTexture* SliceSources[SliceCount] = { BaseColorTex, NormalTex, ORMTex, EmissiveTex };
        const bool SliceSRGB[SliceCount] = { true, false, false, true };
        const FLinearColor SliceDefaults[SliceCount] = {
            FLinearColor::White,
            FLinearColor(0.5f, 0.5f, 1.0f, 1.0f),
            FLinearColor::White,
            FLinearColor::Black
        };
        const float MatNormalScale = V3DMaterialArrayPrivate::ResolveMaterialNormalScale(Mat);
        // Avoid nested ParallelFor oversubscription on background streaming workers so GT/RT stay smooth.
        for (int32 SliceIdx = 0; SliceIdx < SliceCount; ++SliceIdx)
        {
            if (ShouldCancel()) return false;
            V3DMaterialArrayPrivate::SampleSourceSlice(
                SliceSources[SliceIdx],
                TargetSize,
                SliceSRGB[SliceIdx],
                SliceDefaults[SliceIdx],
                Combined.GetData() + SliceBytes * SliceIdx,
                SliceIdx == SliceNormal,
                MatNormalScale,
                SliceIdx != SliceBaseColor);
        }

        if (ShouldCancel()) return false;

        // Deterministic runtime-only TextureId in upper positive range so it never collides with archive TextureIds.
        const int32 RuntimeArrayTexId = static_cast<int32>(0x40000000u | (static_cast<uint32>(Mat.MaterialId) & 0x3FFFFFFFu));
        FGWorldBakedTexture ArrayTex;
        ArrayTex.TextureId = RuntimeArrayTexId;
        ArrayTex.Name = Mat.Name + TEXT("_RuntimeMaterialArray");
        ArrayTex.SizeX = TargetSize;
        ArrayTex.SizeY = TargetSize;
        ArrayTex.NumLayers = SliceCount;
        ArrayTex.bTextureArray = true;
        ArrayTex.PixelFormat = static_cast<int32>(PF_B8G8R8A8);
        ArrayTex.AddressX = static_cast<uint8>(TA_Wrap);
        ArrayTex.AddressY = static_cast<uint8>(TA_Wrap);
        ArrayTex.Filter = static_cast<uint8>(TF_Trilinear);
        ArrayTex.LODGroup = static_cast<uint8>(TEXTUREGROUP_World);
        ArrayTex.bSRGB = false;
        V3DMaterialArrayPrivate::BuildLinearArrayMips(TargetSize, SliceCount, MoveTemp(Combined), ArrayTex.Mips, false);

        PackedArrays.Add(MoveTemp(ArrayTex));

        for (const FGWorldBakedTextureParameter& P : Mat.Textures)
        {
            if (V3DMaterialArrayPrivate::IsReplacedPBRTextureParam(P.Name) && P.TextureId != INDEX_NONE)
            {
                ReplacedTextureIds.Add(P.TextureId);
            }
        }
        Mat.Textures.RemoveAll([](const FGWorldBakedTextureParameter& P)
        {
            return V3DMaterialArrayPrivate::IsReplacedPBRTextureParam(P.Name);
        });
        Mat.Textures.Add({ ArrayTextureParamName, RuntimeArrayTexId });
    }

    if (PackedArrays.IsEmpty())
    {
        return !ShouldCancel();
    }

    TSet<int32> StillReferenced;
    for (const FGWorldBakedMaterial& Mat : Bundle.Materials)
    {
        for (const FGWorldBakedTextureParameter& P : Mat.Textures)
        {
            if (P.TextureId != INDEX_NONE) StillReferenced.Add(P.TextureId);
        }
    }
    Bundle.Textures.RemoveAll([&StillReferenced, &ReplacedTextureIds](const FGWorldBakedTexture& Tex)
    {
        return ReplacedTextureIds.Contains(Tex.TextureId) && !StillReferenced.Contains(Tex.TextureId);
    });
    Bundle.Textures.Append(MoveTemp(PackedArrays));
    Bundle.Textures.Shrink();
    return !ShouldCancel();
}
