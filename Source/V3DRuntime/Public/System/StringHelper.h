// Copyright © 2026 BxKangKi. Licensed under the MIT License.
// Copyright © 2026 Epic Games, Inc. All rights reserved.

/**
 * @file StringHelper.h
 * Role: Canonical string and UTF-8 conversion helpers shared across V3DRuntime and V3DSimulator.
 */

#pragma once

#include "CoreMinimal.h"
#include <string>
#include <string_view>

struct V3DRUNTIME_API FStringHelper
{
    static FString GetTextBeforeChar(const FString &Input, char Delim);
    static FString GetTextAfterChar(const FString &Input, char Delim);
    static FString FindFirstStringWithPrefix(const TArray<FString> &KeyArray, const FString &Prefix);
    static FString ToString(bool Value);
    static FString Append(const TArray<FString> &Strings);

    static FORCEINLINE std::string ToUtf8(const FString& Value)
    {
        if (Value.IsEmpty()) return {};
        const FTCHARToUTF8 Conv(*Value, Value.Len());
        return std::string(Conv.Get(), static_cast<std::size_t>(Conv.Length()));
    }

    static FORCEINLINE FString FromUtf8(std::string_view Sv)
    {
        if (Sv.empty()) return FString();
        const FUTF8ToTCHAR Conv(Sv.data(), static_cast<int32>(Sv.size()));
        return FString(Conv.Length(), Conv.Get());
    }
};