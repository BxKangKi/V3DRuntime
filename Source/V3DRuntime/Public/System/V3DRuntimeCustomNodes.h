// Copyright © 2026 BxKangKi. Licensed under the MIT License.
//
// Unreal Engine / V3DRuntime-specific custom node codecs layered on v3dx.h ('CSTM'/'CNOD').
// Engine-dependent definitions (v3d.navmesh, v3d.lumencard, v3d.tags) live strictly in
// V3DRuntime, keeping v3d-format completely engine-agnostic.

#pragma once

#include "CoreMinimal.h"
#include "Format/v3dx.h"

#include <cstdint>
#include <string>
#include <vector>

namespace V3DRuntimeCustomNodes
{
    inline constexpr char Key_NavMesh[]   = "v3d.navmesh";
    inline constexpr char Key_LumenCard[] = "v3d.lumencard";
    inline constexpr char Key_Tags[]        = "v3d.tags";
    inline constexpr char Key_ItemIconPng[] = "item_icon_png";

    inline constexpr uint32 PayloadVersion = 1u;

    inline constexpr uint32 Magic_NavMesh   = V3D_MAKE_FOURCC('N', 'A', 'V', 'M');
    inline constexpr uint32 Magic_LumenCard = V3D_MAKE_FOURCC('L', 'M', 'N', 'C');
    inline constexpr uint32 Magic_Tags      = V3D_MAKE_FOURCC('T', 'A', 'G', 'S');

    enum class ENavMeshAreaType : uint8
    {
        Default   = 0,
        Obstacle  = 1,
        Road      = 2,
        Water     = 3,
        LowCost   = 4,
        HighCost  = 5
    };

    enum class ETagTargetKind : uint8
    {
        Model    = 0,
        Mesh     = 1,
        Material = 2,
        Node     = 3
    };

    struct FNavMeshInfo
    {
        bool bWalkable = true;
        ENavMeshAreaType AreaType = ENavMeshAreaType::Default;
        float AgentRadius = 35.0f;
        float AgentHeight = 144.0f;
        float MaxSlopeDeg = 45.0f;
        v3d::vec3 BoundsMin{0.0f, 0.0f, 0.0f};
        v3d::vec3 BoundsMax{0.0f, 0.0f, 0.0f};
        std::vector<v3d::vec3> Vertices;
        std::vector<uint32> Indices;
    };

    struct FLumenCard
    {
        v3d::vec3 Center{0.0f, 0.0f, 0.0f};
        v3d::vec3 AxisX{1.0f, 0.0f, 0.0f};
        v3d::vec3 AxisY{0.0f, 1.0f, 0.0f};
        v3d::vec3 AxisZ{0.0f, 0.0f, 1.0f};
        v3d::vec3 Extent{50.0f, 50.0f, 50.0f};
        uint8 DirectionAxis = 0;
        uint8 Flags = 0;
    };

    struct FLumenCardInfo
    {
        uint32 MaxCards = 12u;
        v3d::vec3 BoundsMin{0.0f, 0.0f, 0.0f};
        v3d::vec3 BoundsMax{0.0f, 0.0f, 0.0f};
        std::vector<FLumenCard> Cards;
    };

    struct FTagEntry
    {
        ETagTargetKind TargetKind = ETagTargetKind::Model;
        std::string TargetName;
        std::string Tag;
    };

    /** Returns true if Key is recognized by V3DRuntime (unknown keys are skipped in O(1) by data_length). */
    V3DRUNTIME_API bool IsSupportedCustomNodeKey(const char* Key, size_t KeyLen);
    V3DRUNTIME_API bool IsSupportedCustomNodeKey(const std::string& Key);

    /** Reserved '#' tags and validation helpers for V3DRuntime / Lua scripting. */
    V3DRUNTIME_API bool IsReservedTag(const char* Tag, size_t Len);
    V3DRUNTIME_API bool IsValidTag(const char* Tag, size_t Len);
    V3DRUNTIME_API size_t ReservedTagCount();
    V3DRUNTIME_API const char* ReservedTagAt(size_t Index);

    /** Binary codecs for V3DRuntime custom node payloads (stored inside v3dx 'CSTM'/'CNOD' entries). */
    V3DRUNTIME_API bool EncodeNavMeshInfo(const FNavMeshInfo& Info, TArray<uint8>& OutBytes, FString& OutError);
    V3DRUNTIME_API bool DecodeNavMeshInfo(const uint8* Data, size_t Size, FNavMeshInfo& OutInfo, FString& OutError);

    V3DRUNTIME_API bool EncodeLumenCardInfo(const FLumenCardInfo& Info, TArray<uint8>& OutBytes, FString& OutError);
    V3DRUNTIME_API bool DecodeLumenCardInfo(const uint8* Data, size_t Size, FLumenCardInfo& OutInfo, FString& OutError);

    V3DRUNTIME_API bool EncodeTagTable(const std::vector<FTagEntry>& Entries, TArray<uint8>& OutBytes, FString& OutError);
    V3DRUNTIME_API bool DecodeTagTable(const uint8* Data, size_t Size, std::vector<FTagEntry>& OutEntries, FString& OutError);
}
