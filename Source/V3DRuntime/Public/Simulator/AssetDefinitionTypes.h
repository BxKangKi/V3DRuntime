// Copyright © 2026 BxKangKi. Licensed under the MIT License.
#pragma once

#include "CoreMinimal.h"
#include "Misc/Paths.h"

/** Top-level authored asset category stored in every non-config JSON document. */
enum class EAssetDefinitionType : uint8
{
    Model,
    Sound,
    Image
};

namespace V3DSimulatorAssetTypes
{
    inline FString ToString(const EAssetDefinitionType Type)
    {
        switch (Type)
        {
        case EAssetDefinitionType::Sound: return TEXT("Sound");
        case EAssetDefinitionType::Image: return TEXT("Image");
        default: return TEXT("Model");
        }
    }

    inline bool TryParse(const FString& Value, EAssetDefinitionType& OutType)
    {
        if (Value.Equals(TEXT("Model"), ESearchCase::IgnoreCase))
        {
            OutType = EAssetDefinitionType::Model;
            return true;
        }
        if (Value.Equals(TEXT("Sound"), ESearchCase::IgnoreCase))
        {
            OutType = EAssetDefinitionType::Sound;
            return true;
        }
        if (Value.Equals(TEXT("Image"), ESearchCase::IgnoreCase))
        {
            OutType = EAssetDefinitionType::Image;
            return true;
        }
        return false;
    }

    inline bool IsImageExtension(const FString& PathOrExt)
    {
        const FString Ext = PathOrExt.Contains(TEXT("."))
            ? FPaths::GetExtension(PathOrExt).ToLower()
            : PathOrExt.ToLower();
        return Ext == TEXT("png") || Ext == TEXT("jpg") || Ext == TEXT("jpeg")
            || Ext == TEXT("bmp") || Ext == TEXT("tga") || Ext == TEXT("webp");
    }
}
