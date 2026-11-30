// Copyright © 2026 BxKangKi. Licensed under the MIT License.
#pragma once

#include "PixelFormat.h"
#include "Format/v3d.h"

namespace WorldArchivePixelFormat
{
    struct FMapping { EPixelFormat Unreal; v3d::texture_format Portable; };

    // Stable IDs on disk are independent of UE's pixel-format enum.
    inline constexpr FMapping Formats[] = {
        {PF_R8G8B8A8, v3d::texture_format::rgba8_unorm},
        {PF_B8G8R8A8, v3d::texture_format::bgra8_unorm},
        {PF_G8, v3d::texture_format::r8_unorm},
        {PF_R8G8, v3d::texture_format::rg8_unorm},
        {PF_G16, v3d::texture_format::r16_unorm},
        {PF_FloatRGBA, v3d::texture_format::rgba16_float},
        {PF_R16F, v3d::texture_format::r16_float},
        {PF_R32_FLOAT, v3d::texture_format::r32_float},
        {PF_A32B32G32R32F, v3d::texture_format::rgba32_float},
        {PF_DXT1, v3d::texture_format::bc1_unorm},
        {PF_DXT3, v3d::texture_format::bc2_unorm},
        {PF_DXT5, v3d::texture_format::bc3_unorm},
        {PF_BC4, v3d::texture_format::bc4_unorm},
        {PF_BC5, v3d::texture_format::bc5_unorm},
        {PF_BC6H, v3d::texture_format::bc6h_ufloat},
        {PF_BC7, v3d::texture_format::bc7_unorm},
        {PF_ASTC_4x4, v3d::texture_format::astc_4x4_unorm},
        {PF_ASTC_6x6, v3d::texture_format::astc_6x6_unorm},
        {PF_ASTC_8x8, v3d::texture_format::astc_8x8_unorm},
        {PF_ASTC_10x10, v3d::texture_format::astc_10x10_unorm},
        {PF_ASTC_12x12, v3d::texture_format::astc_12x12_unorm},
        {PF_ETC2_RGB, v3d::texture_format::etc2_rgb8_unorm},
        {PF_ETC2_RGBA, v3d::texture_format::etc2_rgba8_unorm},
    };

    inline v3d::texture_format ToPortable(int32 Format)
    {
        for (const auto& Row : Formats)
            if (Row.Unreal == Format) return Row.Portable;
        return v3d::texture_format::unknown;
    }

    inline EPixelFormat ToUnreal(v3d::texture_format Format)
    {
        for (const auto& Row : Formats)
            if (Row.Portable == Format) return Row.Unreal;
        return PF_Unknown;
    }
}
