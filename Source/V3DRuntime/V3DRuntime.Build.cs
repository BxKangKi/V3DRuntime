using System;
using System.IO;
using UnrealBuildTool;

public class V3DRuntime : ModuleRules
{
    public V3DRuntime(ReadOnlyTargetRules Target) : base(Target)
    {
        PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;
        bUseUnity = true;
        AddEngineThirdPartyPrivateStaticDependencies(Target, "zlib");
        PublicDependencyModuleNames.AddRange(new[] { "Core", "CoreUObject", "Engine", "Json", "glTFRuntime" });
        PrivateDependencyModuleNames.AddRange(new[] { "Projects", "RenderCore", "RHI", "PhysicsCore", "HTTP", "JsonUtilities", "InputCore", "NavigationSystem" });

        // Expose Public/Format so pure C11 format sources (v3d.c, v3dlua.c) can #include "v3d.h" identically in standalone and UBT builds.
        PublicIncludePaths.Add(Path.Combine(ModuleDirectory, "Public", "Format"));

        // Export pure C11 V3D core symbols across DLL/dylib boundaries in modular Unreal builds.
        if (Target.LinkType == TargetLinkType.Modular)
        {
            PublicDefinitions.Add("V3D_SHARED=1");
            PrivateDefinitions.Add("V3D_BUILDING_CORE=1");
        }

        // Auto-detect embedded Lua 5.5 public headers (Public/Format/lua/) and C sources (Private/Format/lua/) and compile via UBT.
        string LuaPublicDir = Path.Combine(ModuleDirectory, "Public", "Format", "lua");
        string LuaPrivateDir = Path.Combine(ModuleDirectory, "Private", "Format", "lua");
        bool bHasLuaHeaders = Directory.Exists(LuaPublicDir) && File.Exists(Path.Combine(LuaPublicDir, "lua.h"));
        bool bHasLuaSources = Directory.Exists(LuaPrivateDir) && File.Exists(Path.Combine(LuaPrivateDir, "lapi.c"));
        if (bHasLuaHeaders && bHasLuaSources)
        {
            // Guard against accidental standalone CLI/amalgamation files that define main() or duplicate symbols.
            string[] ExcludedEntryFiles = { "lua.c", "luac.c", "onelua.c" };
            foreach (string CheckDir in new[] { LuaPublicDir, LuaPrivateDir })
            {
                foreach (string EntryFile in ExcludedEntryFiles)
                {
                    string FullEntryPath = Path.Combine(CheckDir, EntryFile);
                    if (File.Exists(FullEntryPath))
                    {
                        Console.WriteLine(
                            $"[V3DRuntime] Warning: '{FullEntryPath}' defines standalone entrypoints/amalgamation. " +
                            "Remove lua.c, luac.c, and onelua.c before compiling with UBT.");
                    }
                }
            }

            PublicIncludePaths.Add(LuaPublicDir);
            PrivateIncludePaths.Add(LuaPrivateDir);
            PublicDefinitions.Add("WITH_V3D_LUA=1");
            // Third-party C sources (Lua 5.5) can trigger shadow-variable or undefined-macro warnings under strict UE 5.8/5.9 rules.
            CppCompileWarningSettings.ShadowVariableWarningLevel = WarningLevel.Off;
            UndefinedIdentifierWarningLevel = WarningLevel.Off;
        }
        else
        {
            PublicDefinitions.Add("WITH_V3D_LUA=0");
        }
    }
}
