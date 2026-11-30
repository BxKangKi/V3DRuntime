// Copyright © 2026 BxKangKi. Licensed under the MIT License.
#include "System/WorldBakedTexture.h"
#include "Engine/Texture.h"
#include "Misc/ScopeExit.h"
#include "Streaming/TextureMipDataProvider.h"
#include "System/V3DTextureCompression.h"

namespace
{
    constexpr int32 V3DNonStreamingTailMaxDim = 64;

    bool ReadAndNormalizeArchiveMips(
        const TSharedPtr<FGWorldArchiveReader, ESPMode::ThreadSafe>& Reader,
        const FGWorldArchiveRange& Range,
        const int32 TextureId,
        const int32 Resolution,
        const int32 PixelFormat,
        const TArray<UWorldBakedTextureMipProvider::FMipLayout>& MipLayout,
        TArray<FGWorldBakedTextureMip>& OutMips)
    {
        if (!Reader.IsValid() || MipLayout.IsEmpty())
        {
            return false;
        }

        FGWorldBakedTexture Baked;
        FString Error;
        if (!Reader->ReadTextureRange(Range, Baked, Error, Resolution)
            || Baked.TextureId != TextureId)
        {
            UE_LOG(LogTemp, Warning, TEXT("V3D texture mip stream read failed for texture %d: %s"), TextureId, *Error);
            return false;
        }

        if (Baked.PixelFormat != PixelFormat)
        {
            if (Baked.AltPixelFormat == PixelFormat && !Baked.AltMips.IsEmpty())
            {
                Baked.PixelFormat = Baked.AltPixelFormat;
                Baked.Mips = MoveTemp(Baked.AltMips);
                Baked.AltPixelFormat = PF_Unknown;
                Baked.AltMips.Empty();
            }
            else if (PixelFormat == PF_B8G8R8A8
                && (Baked.PixelFormat == PF_DXT1 || Baked.PixelFormat == PF_DXT5))
            {
                V3DTextureCompression::DecompressToBGRA(Baked);
            }
        }

        if (Baked.PixelFormat != PixelFormat
            || Baked.Mips.Num() != MipLayout.Num()
            || Baked.SizeX != MipLayout[0].SizeX
            || Baked.SizeY != MipLayout[0].SizeY)
        {
            return false;
        }

        for (int32 Index = 0; Index < MipLayout.Num(); ++Index)
        {
            const auto& Source = Baked.Mips[Index];
            const auto& Expected = MipLayout[Index];
            if (Source.SizeX != Expected.SizeX || Source.SizeY != Expected.SizeY
                || Source.SizeZ != 1 || Source.Bytes.Num() != Expected.Bytes)
            {
                return false;
            }
        }

        OutMips = MoveTemp(Baked.Mips);
        return true;
    }

    /**
     * Native UE5 async mip data provider that streams requested high-resolution mips directly
     * from the checksummed .v3d archive on the texture streaming worker thread.
     */
    class FWorldBakedTextureMipDataProvider final : public FTextureMipDataProvider
    {
    public:
        FWorldBakedTextureMipDataProvider(
            const UTexture* InTexture,
            TSharedPtr<FGWorldArchiveReader, ESPMode::ThreadSafe> InReader,
            const FGWorldArchiveRange& InRange,
            const int32 InTextureId,
            const int32 InResolution,
            const int32 InPixelFormat,
            TArray<UWorldBakedTextureMipProvider::FMipLayout> InMipLayout)
            : FTextureMipDataProvider(InTexture, ETickState::Init, ETickThread::Async)
            , Reader(MoveTemp(InReader))
            , Range(InRange)
            , TextureId(InTextureId)
            , Resolution(InResolution)
            , PixelFormat(InPixelFormat)
            , MipLayout(MoveTemp(InMipLayout))
        {
        }

        virtual void Init(const FTextureUpdateContext& /*Context*/, const FTextureUpdateSyncOptions& /*SyncOptions*/) override
        {
            AdvanceTo(ETickState::GetMips, ETickThread::Async);
        }

        virtual int32 GetMips(
            const FTextureUpdateContext& /*Context*/,
            const int32 StartingMipIndex,
            const FTextureMipInfoArray& MipInfos,
            const FTextureUpdateSyncOptions& /*SyncOptions*/) override
        {
            int32 NextMipIndex = StartingMipIndex;
            if (StartingMipIndex < 0 || StartingMipIndex >= CurrentFirstLODIdx || !Reader.IsValid())
            {
                AdvanceTo(ETickState::CleanUp, ETickThread::None);
                return NextMipIndex;
            }

            TArray<FGWorldBakedTextureMip> SourceMips;
            if (!ReadAndNormalizeArchiveMips(Reader, Range, TextureId, Resolution, PixelFormat, MipLayout, SourceMips))
            {
                AdvanceTo(ETickState::CleanUp, ETickThread::None);
                return NextMipIndex;
            }

            for (int32 MipIndex = StartingMipIndex; MipIndex < CurrentFirstLODIdx; ++MipIndex)
            {
                if (!MipInfos.IsValidIndex(MipIndex) || !SourceMips.IsValidIndex(MipIndex))
                {
                    break;
                }
                const FTextureMipInfo& DestInfo = MipInfos[MipIndex];
                const FGWorldBakedTextureMip& SrcMip = SourceMips[MipIndex];
                const uint64 RequiredBytes = static_cast<uint64>(SrcMip.Bytes.Num());
                if (!DestInfo.DestData || RequiredBytes == 0 || DestInfo.DataSize < RequiredBytes)
                {
                    break;
                }
                FMemory::Memcpy(DestInfo.DestData, SrcMip.Bytes.GetData(), static_cast<SIZE_T>(RequiredBytes));
                NextMipIndex = MipIndex + 1;
            }

            AdvanceTo(ETickState::PollMips, ETickThread::None);
            return NextMipIndex;
        }

        virtual bool PollMips(const FTextureUpdateSyncOptions& /*SyncOptions*/) override
        {
            AdvanceTo(ETickState::CleanUp, ETickThread::None);
            return true;
        }

        virtual void CleanUp(const FTextureUpdateSyncOptions& /*SyncOptions*/) override
        {
            AdvanceTo(ETickState::Done, ETickThread::None);
        }

        virtual void Cancel(const FTextureUpdateSyncOptions& /*SyncOptions*/) override
        {
            AdvanceTo(ETickState::Done, ETickThread::None);
        }

        virtual ETickThread GetCancelThread() const override
        {
            return ETickThread::None;
        }

    private:
        TSharedPtr<FGWorldArchiveReader, ESPMode::ThreadSafe> Reader;
        FGWorldArchiveRange Range;
        int32 TextureId = INDEX_NONE;
        int32 Resolution = 0;
        int32 PixelFormat = 0;
        TArray<UWorldBakedTextureMipProvider::FMipLayout> MipLayout;
    };
}

bool UWorldBakedTextureMipProvider::InitializeArchiveSource(
    const TSharedPtr<FGWorldArchiveReader, ESPMode::ThreadSafe>& InReader,
    const FGWorldArchiveRange& InRange, FGWorldBakedTexture& Baked,
    const int32 FirstMip, const int32 InResolution)
{
    check(IsInGameThread());
    if (InResolution < 0 || Reader.IsValid() || !InReader.IsValid() || FirstMip < 0 || FirstMip >= Baked.Mips.Num()) return false;
    const int32 Count = Baked.Mips.Num() - FirstMip;
    if (Count > int32(FStreamableRenderResourceState::MAX_LOD_COUNT)) return false;
    for (int32 Index = FirstMip; Index < Baked.Mips.Num(); ++Index)
    {
        const auto& Mip = Baked.Mips[Index];
        if (Mip.SizeX <= 0 || Mip.SizeY <= 0 || Mip.SizeZ != 1 || Mip.Bytes.IsEmpty()) return false;
    }

    Reader = InReader;
    Range = InRange;
    TextureId = Baked.TextureId;
    // Reload the exact selected top level. Block-compressed mips can require a
    // larger aligned top level than the original user cap.
    Resolution = FMath::Max(Baked.Mips[FirstMip].SizeX, Baked.Mips[FirstMip].SizeY);
    PixelFormat = Baked.PixelFormat;
    MipLayout.Reserve(Count);
    for (int32 Index = FirstMip; Index < Baked.Mips.Num(); ++Index)
    {
        const auto& Mip = Baked.Mips[Index];
        MipLayout.Add({Mip.SizeX, Mip.SizeY, Mip.Bytes.Num()});
    }
    PreparedMips = MoveTemp(Baked.Mips);
    if (FirstMip > 0) PreparedMips.RemoveAt(0, FirstMip, EAllowShrinking::No);
    return true;
}

int32 UWorldBakedTextureMipProvider::ComputeNonStreamingMipCount() const
{
    if (MipLayout.IsEmpty())
    {
        return 0;
    }
    int32 TailCount = 0;
    for (int32 Index = MipLayout.Num() - 1; Index >= 0; --Index)
    {
        if (FMath::Max(MipLayout[Index].SizeX, MipLayout[Index].SizeY) <= V3DNonStreamingTailMaxDim)
        {
            ++TailCount;
        }
        else
        {
            break;
        }
    }
    return FMath::Clamp(FMath::Max(1, TailCount), 1, MipLayout.Num());
}

bool UWorldBakedTextureMipProvider::SupportsMipStreaming() const
{
    return Reader.IsValid() && MipLayout.Num() > ComputeNonStreamingMipCount();
}

FTextureMipDataProvider* UWorldBakedTextureMipProvider::AllocateMipDataProvider(UTexture* Asset)
{
    if (!IsValid(Asset) || Asset->NeverStream || !SupportsMipStreaming())
    {
        return nullptr;
    }
    return new FWorldBakedTextureMipDataProvider(
        Asset, Reader, Range, TextureId, Resolution, PixelFormat, MipLayout);
}

FStreamableRenderResourceState UWorldBakedTextureMipProvider::GetResourcePostInitState(
    const UTexture* Owner, const bool bAllowStreaming)
{
    FStreamableRenderResourceState State;
    State.Data = 0;
    if (MipLayout.IsEmpty()) return State;

    const uint8 Count = static_cast<uint8>(MipLayout.Num());
    const uint8 NonStreamingCount = static_cast<uint8>(ComputeNonStreamingMipCount());
    const bool bEnableStreaming = bAllowStreaming
        && IsValid(Owner)
        && !Owner->NeverStream
        && SupportsMipStreaming()
        && NonStreamingCount < Count;

    State.MaxNumLODs = Count;
    State.NumNonOptionalLODs = Count;
    State.bHasPendingInitHint = true;

    if (bEnableStreaming)
    {
        State.NumNonStreamingLODs = NonStreamingCount;
        State.NumResidentLODs = NonStreamingCount;
        State.NumRequestedLODs = NonStreamingCount;
        State.bSupportsStreaming = true;
    }
    else
    {
        State.NumNonStreamingLODs = Count;
        State.NumResidentLODs = Count;
        State.NumRequestedLODs = Count;
        State.bSupportsStreaming = false;
    }
    return State;
}

bool UWorldBakedTextureMipProvider::GetInitialMipData(
    const int32 FirstMipToLoad, TArrayView<void*> OutMipData,
    TArrayView<int64> OutMipSize, FStringView /*DebugContext*/)
{
    check(IsInGameThread());
    // Successful output allocations belong to the engine, never to this UObject or archive.
    for (void*& Data : OutMipData) Data = nullptr;
    for (int64& Size : OutMipSize) Size = 0;
    if (FirstMipToLoad < 0 || FirstMipToLoad >= MipLayout.Num()) return false;
    const int32 Count = MipLayout.Num() - FirstMipToLoad;
    if (OutMipData.Num() < Count || (!OutMipSize.IsEmpty() && OutMipSize.Num() < Count)) return false;

    TArray<FGWorldBakedTextureMip> SourceMips;
    if (!PreparedMips.IsEmpty())
    {
        SourceMips = MoveTemp(PreparedMips); // Initial async decode; no extra BulkData copy.
    }
    else if (!ReadAndNormalizeArchiveMips(Reader, Range, TextureId, Resolution, PixelFormat, MipLayout, SourceMips))
    {
        return false;
    }

    if (SourceMips.Num() != MipLayout.Num()) return false;
    // Validate every source mip before allocating/publishing any engine-owned pointer.
    for (int32 Index = 0; Index < MipLayout.Num(); ++Index)
    {
        const auto& Source = SourceMips[Index];
        const auto& Expected = MipLayout[Index];
        if (Source.SizeX != Expected.SizeX || Source.SizeY != Expected.SizeY || Source.SizeZ != 1
            || Source.Bytes.Num() != Expected.Bytes) return false;
    }

    bool bTransferred = false;
    ON_SCOPE_EXIT
    {
        if (!bTransferred)
        {
            for (void*& Data : OutMipData) { FMemory::Free(Data); Data = nullptr; }
            for (int64& Size : OutMipSize) Size = 0;
        }
    };
    for (int32 Index = 0; Index < FirstMipToLoad; ++Index) SourceMips[Index].Bytes.Empty();
    for (int32 Offset = 0; Offset < Count; ++Offset)
    {
        auto& Source = SourceMips[FirstMipToLoad + Offset];
        const int64 Bytes = Source.Bytes.Num();
        void* Data = FMemory::Malloc(SIZE_T(Bytes));
        if (!Data) return false;
        FMemory::Memcpy(Data, Source.Bytes.GetData(), SIZE_T(Bytes));
        OutMipData[Offset] = Data;
        if (!OutMipSize.IsEmpty()) OutMipSize[Offset] = Bytes;
        Source.Bytes.Empty(); // Only the engine's upload allocation remains.
    }
    bTransferred = true;
    return true;
}

int64 UWorldBakedTextureMipProvider::GetRetainedMipBytes() const
{
    int64 Bytes = 0;
    for (const auto& Mip : PreparedMips) Bytes += Mip.Bytes.Num();
    return Bytes;
}
