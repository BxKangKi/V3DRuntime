// Copyright © 2026 BxKangKi. Licensed under the MIT License.
#pragma once

#include "CoreMinimal.h"
#include "Engine/TextureAllMipDataProviderFactory.h"
#include "Streaming/StreamableRenderResourceState.h"
#include "System/WorldArchive.h"
#include "WorldBakedTexture.generated.h"

/**
 * Archive-backed mip streaming source attached to an ordinary UTexture2D as asset user data.
 * Keeps low-resolution tail mips (<= 64px) resident immediately and streams higher-resolution
 * mips on demand directly from the immutable .v3d archive on UE's async texture streaming thread.
 */
UCLASS(Transient)
class V3DRUNTIME_API UWorldBakedTextureMipProvider final : public UTextureAllMipDataProviderFactory
{
    GENERATED_BODY()
public:
    struct FMipLayout
    {
        int32 SizeX = 0;
        int32 SizeY = 0;
        int64 Bytes = 0;
    };

    // Baked has passed the facade's pixel-format/byte-count validation. Consumes mips.
    bool InitializeArchiveSource(const TSharedPtr<FGWorldArchiveReader, ESPMode::ThreadSafe>& InReader,
        const FGWorldArchiveRange& InRange, FGWorldBakedTexture& Baked,
        int32 FirstMip, int32 InResolution);

    virtual bool GetInitialMipData(int32 FirstMipToLoad, TArrayView<void*> OutMipData,
        TArrayView<int64> OutMipSize, FStringView DebugContext) override;
    virtual FStreamableRenderResourceState GetResourcePostInitState(
        const UTexture* Owner, bool bAllowStreaming) override;

    virtual FTextureMipDataProvider* AllocateMipDataProvider(UTexture* Asset) override;
    virtual bool WillProvideMipDataWithoutDisk() const override { return false; }
    virtual bool ShouldAllowPlatformTiling(const UTexture* Owner) const override { return false; }

    /** True when this texture has high-resolution mips eligible for dynamic UE5 mip streaming. */
    bool SupportsMipStreaming() const;

    /** Number of tail mips (<= 64px, minimum 1) kept permanently resident. */
    int32 ComputeNonStreamingMipCount() const;

    int64 GetRetainedMipBytes() const;

private:
    TSharedPtr<FGWorldArchiveReader, ESPMode::ThreadSafe> Reader;
    FGWorldArchiveRange Range;
    int32 TextureId = INDEX_NONE;
    int32 Resolution = 0;
    int32 PixelFormat = 0;
    TArray<FMipLayout> MipLayout;
    // Only survives until the first GetInitialMipData. PlatformData bulk stores no pixels.
    TArray<FGWorldBakedTextureMip> PreparedMips;
};
