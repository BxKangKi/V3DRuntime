// Copyright © 2026 BxKangKi. Licensed under the MIT License.
#pragma once

#include <cstdint>
#include "Format/v3d.h"

namespace V3DTextureByteLayout
{
    /** Checked BC/RGBA mip extents. Delegates overflow-safe math to v3d-format C11 API. */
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

    inline bool TryMake(const std::int32_t Width, const std::int32_t Height,
        const std::int32_t Layers, const std::int32_t BytesPerBlock, FLayout& Out)
    {
        Out = {};
        v3d_texture_byte_layout Layout{};
        if (!v3d_compute_texture_byte_layout(Width, Height, Layers, BytesPerBlock, &Layout))
        {
            return false;
        }
        Out.BlocksX = Layout.blocks_x;
        Out.BlocksY = Layout.blocks_y;
        Out.BlockRows = Layout.block_rows;
        Out.LayerRGBABytes = Layout.layer_rgba_bytes;
        Out.LayerBlockBytes = Layout.layer_block_bytes;
        Out.RGBABytes = Layout.rgba_bytes;
        Out.BlockBytes = Layout.block_bytes;
        return true;
    }
}
