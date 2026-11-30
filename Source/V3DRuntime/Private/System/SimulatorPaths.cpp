// Copyright © 2026 BxKangKi. Licensed under the MIT License.
#include "System/SimulatorPaths.h"

#include "HAL/FileManager.h"
#include "HAL/PlatformProcess.h"
#include "Misc/Paths.h"
#include "System/SafeFileIO.h"

namespace
{
    constexpr TCHAR ProductDirectory[] = TEXT("V3DSimulator");
}

FString V3DSimulatorPaths::UserRoot()
{
#if PLATFORM_ANDROID || PLATFORM_IOS
    // Sandboxed mobile applications cannot write to a desktop Documents/UserDir path.
    return FSafeFileIO::NormalizeFilePath(FPaths::Combine(FPaths::ProjectSavedDir(), ProductDirectory));
#else
    return FSafeFileIO::NormalizeFilePath(FPaths::Combine(FPlatformProcess::UserDir(), ProductDirectory));
#endif
}

FString V3DSimulatorPaths::ProjectsRoot()
{
    return FSafeFileIO::NormalizeFilePath(FPaths::Combine(UserRoot(), TEXT("Project")));
}

FString V3DSimulatorPaths::ModulesRoot()
{
    return FSafeFileIO::NormalizeFilePath(FPaths::Combine(WorldsRoot(), TEXT("Module")));
}

FString V3DSimulatorPaths::WorldsRoot()
{
    return FSafeFileIO::NormalizeFilePath(FPaths::Combine(UserRoot(), TEXT("V3D")));
}

FString V3DSimulatorPaths::DataRoot()
{
    return FSafeFileIO::NormalizeFilePath(FPaths::Combine(UserRoot(), TEXT("Data")));
}

FString V3DSimulatorPaths::CacheRoot()
{
    return FSafeFileIO::NormalizeFilePath(FPaths::Combine(UserRoot(), TEXT("Cache")));
}

FString V3DSimulatorPaths::LogsRoot()
{
    return FSafeFileIO::NormalizeFilePath(FPaths::Combine(UserRoot(), TEXT("Log")));
}

FString V3DSimulatorPaths::SettingsPath()
{
    return FSafeFileIO::NormalizeFilePath(FPaths::Combine(UserRoot(), TEXT("settings.json")));
}

bool V3DSimulatorPaths::ResetRuntimeCache()
{
    const FString Root = UserRoot();
    const FString CacheDir = CacheRoot();
    if (Root.IsEmpty() || CacheDir.IsEmpty() || CacheDir == Root || !CacheDir.StartsWith(Root + TEXT("/")))
    {
        return false;
    }
    IFileManager& Files = IFileManager::Get();
    if (Files.DirectoryExists(*CacheDir))
    {
        Files.DeleteDirectory(*CacheDir, false, true);
    }
    return Files.MakeDirectory(*CacheDir, true);
}
