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
        const FTCHARToUTF8 Utf8(*Path);
        return v3dx_is_project_config_member(Utf8.Get(), static_cast<size_t>(Utf8.Length()));
    }

    bool IsSupportedArchivePath(const FString& Path)
    {
        if (Path.IsEmpty())
        {
            return false;
        }
        const FTCHARToUTF8 Utf8(*Path);
        return v3dx_is_archive_extension(Utf8.Get(), static_cast<size_t>(Utf8.Length()));
    }

    bool ProbeArchiveType(const FString& Path, V3dType& OutType, FString& OutError)
    {
        OutType = V3D_TYPE_WORLD;
        OutError.Reset();
        if (Path.IsEmpty())
        {
            OutError = TEXT("Archive path is empty");
            return false;
        }
        const FTCHARToUTF8 Utf8(*Path);
        std::string WireError;
        if (!v3dx::probe_archive_type_file(std::string(Utf8.Get(), static_cast<size_t>(Utf8.Length())), OutType, WireError))
        {
            OutError = UTF8_TO_TCHAR(WireError.c_str());
            return false;
        }
        return true;
    }

    FString StripArchiveExtension(const FString& PathOrName)
    {
        if (PathOrName.IsEmpty())
        {
            return PathOrName;
        }
        const FTCHARToUTF8 Utf8(*PathOrName);
        TArray<char> Buf;
        Buf.SetNumZeroed(Utf8.Length() + 1);
        if (v3dx_strip_archive_extension(Utf8.Get(), static_cast<size_t>(Utf8.Length()),
                                         Buf.GetData(), static_cast<size_t>(Buf.Num())))
        {
            return UTF8_TO_TCHAR(Buf.GetData());
        }
        return PathOrName;
    }

    bool IsValidProjectName(const FString& Name)
    {
        if (Name.IsEmpty())
        {
            return false;
        }
        const FTCHARToUTF8 Utf8(*Name);
        return v3dx_is_valid_project_name(Utf8.Get(), static_cast<size_t>(Utf8.Length()));
    }

    FString MakeLuaScriptMemberName(const FString& RelativePath)
    {
        const FTCHARToUTF8 Utf8(*RelativePath);
        char Buf[V3D_MAX_NAME_BYTES + 1u] = {};
        if (v3dlua_make_script_member_name(Utf8.Get(), Buf, sizeof(Buf)))
        {
            return UTF8_TO_TCHAR(Buf);
        }
        return FString();
    }

    bool ValidateProjectDirectory(
        const v3dx::archive_directory& Directory,
        const v3d::archive_header& Header,
        FString& OutError)
    {
        OutError.Reset();
        std::string WireError;
        if (!v3dx::validate_project_directory(Directory, Header, WireError))
        {
            OutError = UTF8_TO_TCHAR(WireError.c_str());
            return false;
        }
        return true;
    }
}
