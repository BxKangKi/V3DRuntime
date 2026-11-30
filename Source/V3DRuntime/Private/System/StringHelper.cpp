// Copyright © 2026 BxKangKi. Licensed under the MIT License.
// Copyright © 2026 Epic Games, Inc. All rights reserved.

/**
 * @file StringHelper.cpp
 * Role: Implements FStringHelper utility functions.
 */

#include "System/StringHelper.h"

FString FStringHelper::GetTextBeforeChar(const FString &Input, char Delim)
{
    int32 Index = 0;
    if (Input.FindChar(Delim, Index))
    {
        return Input.Left(Index);
    }
    return Input;
}

FString FStringHelper::GetTextAfterChar(const FString &Input, char Delim)
{
    int32 Index = 0;
    if (Input.FindChar(Delim, Index))
    {
        return Input.Mid(Index + 1);
    }
    return FString();
}

FString FStringHelper::FindFirstStringWithPrefix(const TArray<FString> &KeyArray, const FString &Prefix)
{
    for (const FString &Key : KeyArray)
    {
        if (Key.StartsWith(Prefix))
        {
            return Key;
        }
    }
    return FString();
}

FString FStringHelper::ToString(bool InValue)
{
    return InValue ? TEXT("true") : TEXT("false");
}

FString FStringHelper::Append(const TArray<FString> &Strings)
{
    int32 TotalLen = 0;
    for (const FString &Str : Strings)
    {
        TotalLen += Str.Len();
    }
    FString Result;
    Result.Reserve(TotalLen);
    for (const FString &Str : Strings)
    {
        Result.Append(Str);
    }
    return Result;
}