// Copyright © 2026 BxKangKi. Licensed under the MIT License.
#pragma once

#include <cstdint>
#include <limits>

namespace V3DTextureByteLayout
{
    /** Checked BC/RGBA mip extents. No engine objects or allocations are involved. */
    struct FLayout
    {
        std::int32_t BlocksX = 0;
        std::int32_t BlocksY = 0;
        std::int32_t BlockRows = 0;
        std::int32_t LayerRGBABytes = 0;
        std::int32_t LayerBlockBytes = 0;
        std::int32_t RGBABytes = 0;
        std::int32_t BlockBytes = 0;
    };

    /**
     * Validate every multiplication BEFORE doing it. Checking an already-overflowed signed
     * product is too late, and a valid BC payload can still expand past TArray's int32 limit.
     * Both representations must fit because these codecs convert between them in place.
     */
    inline bool TryMake(const std::int32_t Width, const std::int32_t Height,
        const std::int32_t Layers, const std::int32_t BytesPerBlock, FLayout& Out)
    {
        Out = {};
        if (Width <= 0 || Height <= 0 || Layers <= 0
            || (BytesPerBlock != 8 && BytesPerBlock != 16)) return false;

        constexpr std::int64_t Limit = std::numeric_limits<std::int32_t>::max();
        // Each intermediate is bounded by Limit, so even hostile maximum int32 extents cannot
        // overflow int64. Division also avoids a large transient allocation just to reject it.
        if (Width > Limit / 4 / Height) return false;
        const std::int64_t LayerRGBA = std::int64_t(Width) * Height * 4;
        if (Layers > Limit / LayerRGBA) return false;

        // Quotient/remainder rounding avoids the usual (Width + 3) signed overflow.
        const std::int64_t BlocksX = Width / 4 + (Width % 4 != 0);
        const std::int64_t BlocksY = Height / 4 + (Height % 4 != 0);
        if (BlocksX > Limit / BytesPerBlock / BlocksY) return false;
        const std::int64_t LayerBlock = BlocksX * BlocksY * BytesPerBlock;
        if (Layers > Limit / LayerBlock) return false;

        Out.BlocksX = static_cast<std::int32_t>(BlocksX);
        Out.BlocksY = static_cast<std::int32_t>(BlocksY);
        Out.BlockRows = static_cast<std::int32_t>(BlocksY * Layers);
        Out.LayerRGBABytes = static_cast<std::int32_t>(LayerRGBA);
        Out.LayerBlockBytes = static_cast<std::int32_t>(LayerBlock);
        Out.RGBABytes = static_cast<std::int32_t>(LayerRGBA * Layers);
        Out.BlockBytes = static_cast<std::int32_t>(LayerBlock * Layers);
        return true;
    }
}
