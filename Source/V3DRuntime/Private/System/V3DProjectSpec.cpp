// Copyright © 2026 BxKangKi. Licensed under the MIT License.

#include "System/V3DProjectSpec.h"

namespace V3DProjectSpec
{
    const TCHAR* ConfigMemberName(const int32 Index)
    {
        static_assert(ConfigMemberCount == 2, "Expected two canonical auxiliary config members");
        static constexpr const TCHAR* Names[ConfigMemberCount] = {
            PhysMatsConfigMember,
            SoundsConfigMember
        };
        return (Index >= 0 && Index < ConfigMemberCount) ? Names[Index] : TEXT("");
    }

    bool IsProjectConfigMember(const FString& Path)
    {
        if (Path.IsEmpty())
        {
            return false;
        }
        if (Path.Equals(ProjectConfigMember, ESearchCase::IgnoreCase))
        {
            return true;
        }
        for (int32 Index = 0; Index < ConfigMemberCount; ++Index)
        {
            if (Path.Equals(ConfigMemberName(Index), ESearchCase::IgnoreCase))
            {
                return true;
            }
        }
        return false;
    }

    bool IsValidProjectName(const FString& Name)
    {
        if (Name.IsEmpty() || Name.Len() > 128)
        {
            return false;
        }
        if (Name == TEXT(".") || Name == TEXT(".."))
        {
            return false;
        }
        if (FChar::IsWhitespace(Name[0])
            || FChar::IsWhitespace(Name[Name.Len() - 1])
            || Name[Name.Len() - 1] == TEXT('.'))
        {
            return false;
        }
        for (const TCHAR Ch : Name)
        {
            if (static_cast<uint32>(Ch) < 0x20u
                || Ch == TEXT('/') || Ch == TEXT('\\') || Ch == TEXT(':') || Ch == TEXT('*')
                || Ch == TEXT('?') || Ch == TEXT('"') || Ch == TEXT('<') || Ch == TEXT('>') || Ch == TEXT('|'))
            {
                return false;
            }
        }
        return true;
    }

    FString MakeLuaScriptMemberName(const FString& RelativePath)
    {
        FString Norm = RelativePath;
        Norm.ReplaceCharInline(TEXT('\\'), TEXT('/'));
        while (Norm.StartsWith(TEXT("/")))
        {
            Norm.RightChopInline(1, EAllowShrinking::No);
        }
        if (Norm.StartsWith(TEXT("scripts/"), ESearchCase::CaseSensitive))
        {
            Norm.RightChopInline(8, EAllowShrinking::No);
        }
        if (Norm.EndsWith(LuaSourceExt, ESearchCase::IgnoreCase))
        {
            Norm.LeftChopInline(4, EAllowShrinking::No);
        }
        else if (Norm.EndsWith(LuaBytecodeExt, ESearchCase::IgnoreCase))
        {
            Norm.LeftChopInline(5, EAllowShrinking::No);
        }
        return FString(ScriptsDir) + TEXT("/") + Norm + LuaBytecodeExt;
    }

    bool ValidateProjectDirectory(
        const v3d::archive_directory& Directory,
        const v3d::archive_header& Header,
        FString& OutError)
    {
        OutError.Reset();

        std::string WireError;
        if (!v3d::validate_directory(Directory, Header, WireError))
        {
            OutError = UTF8_TO_TCHAR(WireError.c_str());
            return false;
        }

        if (Directory.config_range.name != "project.json")
        {
            OutError = TEXT("Project archive primary config member must be project.json");
            return false;
        }

        if (static_cast<int32>(Directory.config_ranges.size()) != ConfigMemberCount)
        {
            OutError = TEXT("Project archive must contain exact canonical config member count");
            return false;
        }

        for (int32 Index = 0; Index < ConfigMemberCount; ++Index)
        {
            const TCHAR* ExpectedTChar = ConfigMemberName(Index);
            const FTCHARToUTF8 ExpectedUtf8(ExpectedTChar);
            const std::string_view ExpectedView(ExpectedUtf8.Get(), static_cast<std::size_t>(ExpectedUtf8.Length()));
            if (Directory.config_ranges[static_cast<std::size_t>(Index)].name != ExpectedView)
            {
                OutError = FString::Printf(TEXT("Project archive config member mismatch: expected %s"), ExpectedTChar);
                return false;
            }
        }

        for (const v3d::range& Range : Directory.lua_script_ranges)
        {
            const std::string& Name = Range.name;
            const bool bUnderScripts = Name.size() >= 8u && Name.compare(0, 8u, "scripts/") == 0;
            const bool bHasLuac = Name.size() >= 5u && Name.compare(Name.size() - 5u, 5u, ".luac") == 0;
            if (!bUnderScripts || !bHasLuac)
            {
                OutError = TEXT("Project archive Lua script member must reside under scripts/*.luac");
                return false;
            }
        }

        return true;
    }
}
