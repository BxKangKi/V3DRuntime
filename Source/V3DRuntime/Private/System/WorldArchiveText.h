// Copyright © 2026 BxKangKi. Licensed under the MIT License.
#pragma once

#include "CoreMinimal.h"
#include "System/StringHelper.h"
#include <string>

namespace WorldArchiveText
{
    inline std::string ToPortable(const FString& Value) { return FStringHelper::ToUtf8(Value); }
    inline FString ToUnreal(const std::string& Value) { return FStringHelper::FromUtf8(Value); }

    // V3D allows longer UTF-8 names than the engine name pool. Check the
    // converted character count before interning, including on non-ASCII input.
    inline bool FitsName(const std::string& Value)
    {
        if (Value.find('\0') != std::string::npos) return false;
        if (Value.size() < NAME_SIZE) return true;
        return ToUnreal(Value).Len() < NAME_SIZE;
    }
}
