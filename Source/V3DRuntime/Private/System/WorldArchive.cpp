// Copyright © 2026 BxKangKi. Licensed under the MIT License.

/**
 * @file WorldArchive.cpp
 * Role: Defines this source unit's responsibility within V3DSimulator.
 * Key responsibilities: Implements the behavior exposed by this source unit's public API.
 * UObject and Actor access stays on the game thread; worker tasks receive detached native data only.
 */

#include "System/WorldArchive.h"
#include "System/V3DRuntimeCustomNodes.h"
#include "Format/v3d.h"
#include "System/V3DProjectSpec.h"
#include "System/V3DRuntimePolicy.h"
#include "WorldArchiveText.h"

#include "Async/ParallelFor.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformFileManager.h"
#include "HAL/PlatformMisc.h"
#include "Misc/Crc.h"
#include "System/V3DRuntimeSafety.h"
THIRD_PARTY_INCLUDES_START
#include "zlib.h"
THIRD_PARTY_INCLUDES_END
#include "Misc/Guid.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "Misc/ScopeLock.h"
#include "System/SafeFileIO.h"
#include "System/WorldArchiveCodec.h"

namespace GWorldArchivePrivate
{
    // v3d.h owns the current archive revision; other revisions are rejected.
    constexpr int32 HeaderBytes = v3d::archive_header_bytes;
    constexpr int64 PayloadAlignment = v3d::archive_alignment;
    constexpr int32 MaxNodesPerModel = v3d::limits::max_scene_nodes;
    constexpr int32 MaxMeshesPerModel = v3d::limits::max_scene_meshes;
    constexpr int32 MaxBonesPerModel = v3d::limits::max_bones;
    constexpr int32 MaxCollidersPerMesh = v3d::limits::max_colliders;
    constexpr int32 MaxLightsPerMesh = v3d::limits::max_lights;
    constexpr int64 MaxArchiveBytes = static_cast<int64>(v3d::archive_max_bytes);
    constexpr double FineChunkCm = 512.0 * 100.0;
    constexpr double CoarseChunkCm = 8192.0 * 100.0;
    constexpr int64 FinePerCoarse = 16;

    bool TryComputeSpatialChunk(const FVector& Location, FIntVector& OutCoarse, FIntVector& OutFine)
    {
        const auto Floor32 = [](const double Value, const double Cell, int64& Out)
        {
            if (!FMath::IsFinite(Value)) return false;
            const double Floored = FMath::FloorToDouble(Value / Cell);
            if (!FMath::IsFinite(Floored)
                || Floored < static_cast<double>(MIN_int32)
                || Floored > static_cast<double>(MAX_int32)) return false;
            Out = static_cast<int64>(Floored);
            return true;
        };

        int64 CoarseX = 0, CoarseY = 0, CoarseZ = 0;
        int64 FineXGlobal = 0, FineYGlobal = 0, FineZGlobal = 0;
        if (!Floor32(Location.X, CoarseChunkCm, CoarseX)
            || !Floor32(Location.Y, CoarseChunkCm, CoarseY)
            || !Floor32(Location.Z, CoarseChunkCm, CoarseZ)
            || !Floor32(Location.X, FineChunkCm, FineXGlobal)
            || !Floor32(Location.Y, FineChunkCm, FineYGlobal)
            || !Floor32(Location.Z, FineChunkCm, FineZGlobal)) return false;

        const int64 FineX = FineXGlobal - CoarseX * FinePerCoarse;
        const int64 FineY = FineYGlobal - CoarseY * FinePerCoarse;
        const int64 FineZ = FineZGlobal - CoarseZ * FinePerCoarse;
        if (FineX < 0 || FineX >= FinePerCoarse
            || FineY < 0 || FineY >= FinePerCoarse
            || FineZ < 0 || FineZ >= FinePerCoarse) return false;

        OutCoarse = FIntVector(static_cast<int32>(CoarseX), static_cast<int32>(CoarseY), static_cast<int32>(CoarseZ));
        OutFine = FIntVector(static_cast<int32>(FineX), static_cast<int32>(FineY), static_cast<int32>(FineZ));
        return true;
    }

    /** Matches fixed-width GUID digit ordering without allocation inside O(N log N) sorts. */
    bool IsGuidLess(const FGuid& Left, const FGuid& Right)
    {
        if (Left.A != Right.A) return Left.A < Right.A;
        if (Left.B != Right.B) return Left.B < Right.B;
        if (Left.C != Right.C) return Left.C < Right.C;
        return Left.D < Right.D;
    }



    bool IsSaneMeshSettings(const FMeshData& Data)
    {
        if (Data.Colliders.Num() > MaxCollidersPerMesh
            || Data.Lights.Num() > MaxLightsPerMesh)
        {
            return false;
        }
        for (const FModelCollider& Collider : Data.Colliders)
        {
            if (static_cast<uint8>(Collider.Collider) > static_cast<uint8>(EColliderType::Box)
                || !FV3DRuntimeSafety::IsFiniteVector(Collider.Center) || !FV3DRuntimeSafety::IsFiniteVector(Collider.Size)
                || Collider.Size.GetMin() < 0.0)
            {
                return false;
            }
        }
        for (const FLightData& Light : Data.Lights)
        {
            if (!FV3DRuntimeSafety::IsFiniteVector(Light.Location) || !FMath::IsFinite(Light.Intensity)
                || !FMath::IsFinite(Light.SourceRadius)
                || !FMath::IsFinite(Light.SoftSourceRadius)
                || !FMath::IsFinite(Light.AttenuationRadius)
                || !FMath::IsFinite(Light.Length)
                || static_cast<uint8>(Light.Unit) > static_cast<uint8>(ELightUnits::Nits)
                || Light.SourceRadius < 0.0f || Light.SoftSourceRadius < 0.0f
                || Light.AttenuationRadius < 0.0f || Light.Length < 0.0f)
            {
                return false;
            }
        }
        return true;
    }

    // The byte layout is owned by v3d.h. This layer only translates Unreal values.
    using WorldArchiveText::ToPortable;
    using WorldArchiveText::ToUnreal;
    v3d::guid ToPortable(const FGuid& V) { return {{V.A, V.B, V.C, V.D}}; }
    FGuid ToUnreal(const v3d::guid& V) { return FGuid(V[0], V[1], V[2], V[3]); }
    v3d_guid ToCGuid(const FGuid& V)
    {
        return v3d_guid{{ static_cast<uint32_t>(V.A), static_cast<uint32_t>(V.B), static_cast<uint32_t>(V.C), static_cast<uint32_t>(V.D) }};
    }
    FGuid FromCGuid(const v3d_guid& V)
    {
        return FGuid(static_cast<int32>(V.v[0]), static_cast<int32>(V.v[1]), static_cast<int32>(V.v[2]), static_cast<int32>(V.v[3]));
    }
    v3d::dvec3 ToPortable(const FVector& V) { return {V.X, V.Y, V.Z}; }
    FVector ToUnreal(const v3d::dvec3& V) { return FVector(V.x, V.y, V.z); }

    v3d::transform ToPortable(const FTransform& V)
    {
        v3d::transform Result;
        const FQuat Q = V.GetRotation();
        Result.rotation = {Q.X, Q.Y, Q.Z, Q.W};
        Result.translation = ToPortable(V.GetLocation());
        Result.scale = ToPortable(V.GetScale3D());
        return Result;
    }

    FTransform ToUnreal(const v3d::transform& V)
    {
        return FTransform(FQuat(V.rotation.x, V.rotation.y, V.rotation.z, V.rotation.w),
            ToUnreal(V.translation), ToUnreal(V.scale));
    }

    v3d::range ToPortable(const FGWorldArchiveRange& V)
    {
        v3d::range R;
        R.name = ToPortable(V.Name); R.offset = V.Offset; R.stored_size = V.StoredSize;
        R.uncompressed_size = V.UncompressedSize; R.crc = V.Crc; R.codec = V.Codec;
        return R;
    }

    FGWorldArchiveRange ToUnreal(const v3d::range& V)
    {
        FGWorldArchiveRange R;
        R.Name = ToUnreal(V.name); R.Offset = V.offset; R.StoredSize = V.stored_size;
        R.UncompressedSize = V.uncompressed_size; R.Crc = V.crc; R.Codec = V.codec;
        return R;
    }

    v3d::model_summary ToPortable(const FGWorldModelSummary& V)
    {
        v3d::model_summary R;
        R.source_node_count = V.SourceNodeCount; R.source_mesh_count = V.SourceMeshCount;
        R.source_material_count = V.SourceMaterialCount; R.source_texture_count = V.SourceTextureCount;
        R.center = ToPortable(V.Center); R.size = ToPortable(V.Size);
        return R;
    }

    FGWorldModelSummary ToUnreal(const v3d::model_summary& V)
    {
        FGWorldModelSummary R;
        R.SourceNodeCount = V.source_node_count; R.SourceMeshCount = V.source_mesh_count;
        R.SourceMaterialCount = V.source_material_count; R.SourceTextureCount = V.source_texture_count;
        R.Center = ToUnreal(V.center); R.Size = ToUnreal(V.size);
        return R;
    }

    v3d::mesh_settings ToPortable(const FMeshData& V)
    {
        v3d::mesh_settings R;
        R.complex_collision = V.bComplexCollision; R.simple_collision = V.bSimpleCollision;
        R.is_entity = V.bIsEntity;
        R.colliders.reserve(V.Colliders.Num()); R.lights.reserve(V.Lights.Num());
        for (const FModelCollider& C : V.Colliders)
        {
            v3d::collider P;
            P.type = static_cast<uint8>(C.Collider); P.center = ToPortable(C.Center); P.size = ToPortable(C.Size);
            R.colliders.push_back(std::move(P));
        }
        for (const FLightData& L : V.Lights)
        {
            v3d::light P;
            P.type = static_cast<uint8>(L.Type);
            P.location = ToPortable(L.Location);
            P.rotation = ToPortable(FVector(L.Rotation.Pitch, L.Rotation.Yaw, L.Rotation.Roll));
            P.color_r = L.Color.R; P.color_g = L.Color.G; P.color_b = L.Color.B;
            P.intensity = L.Intensity;
            P.source_radius = L.SourceRadius; P.soft_source_radius = L.SoftSourceRadius;
            P.attenuation_radius = L.AttenuationRadius; P.length = L.Length; P.unit = static_cast<uint8>(L.Unit);
            P.inner_cone_angle = L.InnerConeAngle; P.outer_cone_angle = L.OuterConeAngle;
            P.source_width = L.SourceWidth; P.source_height = L.SourceHeight;
            P.barn_door_angle = L.BarnDoorAngle; P.barn_door_length = L.BarnDoorLength;
            R.lights.push_back(std::move(P));
        }
        return R;
    }

    FMeshData ToUnreal(const v3d::mesh_settings& V)
    {
        FMeshData R;
        R.bComplexCollision = V.complex_collision; R.bSimpleCollision = V.simple_collision;
        R.bIsEntity = V.is_entity;
        R.Colliders.Reserve(static_cast<int32>(V.colliders.size())); R.Lights.Reserve(static_cast<int32>(V.lights.size()));
        for (const v3d::collider& C : V.colliders)
        {
            FModelCollider& P = R.Colliders.AddDefaulted_GetRef();
            P.Collider = static_cast<EColliderType>(C.type); P.Center = ToUnreal(C.center); P.Size = ToUnreal(C.size);
        }
        for (const v3d::light& L : V.lights)
        {
            FLightData& P = R.Lights.AddDefaulted_GetRef();
            P.Type = static_cast<ELightType>(FMath::Clamp<uint8>(L.type, 0, 2));
            P.Location = ToUnreal(L.location);
            const FVector Rot = ToUnreal(L.rotation);
            P.Rotation = FRotator(Rot.X, Rot.Y, Rot.Z);
            P.Color = FLinearColor(L.color_r, L.color_g, L.color_b, 1.0f);
            P.Intensity = L.intensity;
            P.SourceRadius = L.source_radius; P.SoftSourceRadius = L.soft_source_radius;
            P.AttenuationRadius = L.attenuation_radius; P.Length = L.length; P.Unit = static_cast<ELightUnits>(L.unit);
            P.InnerConeAngle = L.inner_cone_angle; P.OuterConeAngle = L.outer_cone_angle;
            P.SourceWidth = L.source_width; P.SourceHeight = L.source_height;
            P.BarnDoorAngle = L.barn_door_angle; P.BarnDoorLength = L.barn_door_length;
        }
        return R;
    }

    bool ToPortable(const FGWorldModelMetadata& V, const FGWorldModelSummary& Summary,
        v3d::model_metadata& R, FString& OutError)
    {
        R.summary = ToPortable(Summary);
        R.nodes.reserve(V.NodeTransforms.Num());
        for (const FGWorldNodeTransform& N : V.NodeTransforms)
        {
            v3d::node_transform P;
            P.node_index = N.NodeIndex; P.parent_index = N.ParentIndex; P.mesh_index = N.MeshIndex;
            P.skin_index = N.SkinIndex; P.name = ToPortable(N.Name); P.local_transform = ToPortable(N.LocalTransform);
            R.nodes.push_back(std::move(P));
        }
        for (const auto& Pair : V.SceneData.NodeMap)
        {
            v3d::scene_instance P;
            const auto& N = Pair.Value;
            P.mesh_name = ToPortable(N.MeshName.ToString()); P.world_transform = ToPortable(N.Transform);
            P.coarse_chunk = {{N.CoarseChunk.X, N.CoarseChunk.Y, N.CoarseChunk.Z}};
            P.fine_chunk = {{N.FineChunk.X, N.FineChunk.Y, N.FineChunk.Z}};
            P.always_loaded = N.bAlwaysLoaded;
            R.instances.emplace(ToPortable(Pair.Key.ToString()), std::move(P));
        }
        for (const auto& Pair : V.SceneData.WaterNodeMap)
        {
            v3d::water_instance P;
            P.world_transform = ToPortable(Pair.Value.Transform); P.stream_radius = Pair.Value.StreamRadius;
            R.waters.emplace(ToPortable(Pair.Key.ToString()), std::move(P));
        }
        for (const auto& Pair : V.SceneData.MeshMap)
        {
            v3d::scene_mesh P;
            const auto& M = Pair.Value;
            P.lods = {{M.LOD0, M.LOD1, M.LOD2, M.LOD3}}; P.extent = ToPortable(M.Extent);
            P.size = ToPortable(M.Size); P.settings = ToPortable(M.Data);
            R.meshes.emplace(ToPortable(Pair.Key.ToString()), std::move(P));
        }
        for (const auto& Pair : V.SceneData.ModelData.MeshData)
            R.settings.emplace(ToPortable(Pair.Key.ToString()), ToPortable(Pair.Value));
        if (!V.CustomNodes.IsEmpty())
        {
            std::vector<v3dx::custom_node_entry> CustomEntries;
            CustomEntries.reserve(static_cast<size_t>(V.CustomNodes.Num()));
            for (const auto& Pair : V.CustomNodes)
            {
                v3dx::custom_node_entry Entry;
                Entry.key = ToPortable(Pair.Key);
                Entry.flags = 0u;
                if (Pair.Value.Num() > 0)
                {
                    Entry.data.assign(Pair.Value.GetData(), Pair.Value.GetData() + Pair.Value.Num());
                }
                CustomEntries.push_back(std::move(Entry));
            }
            std::string CustomErr;
            if (!v3dx::set_metadata_custom_nodes(R, CustomEntries, CustomErr))
            {
                OutError = ToUnreal(CustomErr);
                return false;
            }
        }
        return true;
    }

    bool ToUnreal(const v3d::model_metadata& V, FGWorldModelMetadata& Out, FString& Error)
    {
        FGWorldModelMetadata R;
        R.SourceNodeCount = V.summary.source_node_count; R.SourceMeshCount = V.summary.source_mesh_count;
        R.SourceMaterialCount = V.summary.source_material_count; R.SourceTextureCount = V.summary.source_texture_count;
        R.SceneData.ModelData.Center = ToUnreal(V.summary.center); R.SceneData.ModelData.Size = ToUnreal(V.summary.size);
        R.NodeTransforms.Reserve(static_cast<int32>(V.nodes.size()));
        for (const auto& N : V.nodes)
        {
            auto& P = R.NodeTransforms.AddDefaulted_GetRef();
            P.NodeIndex = N.node_index; P.ParentIndex = N.parent_index; P.MeshIndex = N.mesh_index;
            P.SkinIndex = N.skin_index; P.Name = ToUnreal(N.name); P.LocalTransform = ToUnreal(N.local_transform);
        }
        const auto CheckName = [&Error](const std::string& Text)
        {
            if (WorldArchiveText::FitsName(Text)) return true;
            Error = TEXT("V3D scene name exceeds Unreal's name limit or contains a NUL");
            return false;
        };
        const auto DuplicateName = [&Error]()
        {
            Error = TEXT("V3D metadata has names that collide under Unreal's FName comparison");
            return false;
        };
        for (const auto& Pair : V.instances)
        {
            if (!CheckName(Pair.first)) return false;
            const FName Name(*ToUnreal(Pair.first));
            if (R.SceneData.NodeMap.Contains(Name)) return DuplicateName();
            const auto& N = Pair.second;
            FModelNodeData P;
            if (!CheckName(N.mesh_name)) return false;
            P.MeshName = FName(*ToUnreal(N.mesh_name)); P.Transform = ToUnreal(N.world_transform);
            P.CoarseChunk = FIntVector(N.coarse_chunk[0], N.coarse_chunk[1], N.coarse_chunk[2]);
            P.FineChunk = FIntVector(N.fine_chunk[0], N.fine_chunk[1], N.fine_chunk[2]);
            P.bAlwaysLoaded = N.always_loaded; R.SceneData.NodeMap.Add(Name, MoveTemp(P));
        }
        for (const auto& Pair : V.waters)
        {
            if (!CheckName(Pair.first)) return false;
            const FName Name(*ToUnreal(Pair.first));
            if (R.SceneData.WaterNodeMap.Contains(Name)) return DuplicateName();
            FWaterStreamNodeData P;
            P.Transform = ToUnreal(Pair.second.world_transform); P.StreamRadius = Pair.second.stream_radius;
            R.SceneData.WaterNodeMap.Add(Name, MoveTemp(P));
        }
        for (const auto& Pair : V.meshes)
        {
            if (!CheckName(Pair.first)) return false;
            const FName Name(*ToUnreal(Pair.first));
            if (R.SceneData.MeshMap.Contains(Name)) return DuplicateName();
            const auto& M = Pair.second;
            FModelMeshData P;
            P.LOD0 = M.lods[0]; P.LOD1 = M.lods[1]; P.LOD2 = M.lods[2]; P.LOD3 = M.lods[3];
            P.Extent = ToUnreal(M.extent); P.Size = ToUnreal(M.size); P.Data = ToUnreal(M.settings);
            R.SceneData.MeshMap.Add(Name, MoveTemp(P));
        }
        for (const auto& Pair : V.settings)
        {
            if (!CheckName(Pair.first)) return false;
            const FName Name(*ToUnreal(Pair.first));
            if (R.SceneData.ModelData.MeshData.Contains(Name)) return DuplicateName();
            R.SceneData.ModelData.MeshData.Add(Name, ToUnreal(Pair.second));
        }
        if (const auto CnodIt = V.extensions.find(V3DX_EXT_TAG_CUSTOM_NODES);
            CnodIt != V.extensions.end())
        {
            bool bDuplicateKey = false;
            std::string CustomErr;
            if (!v3dx::for_each_custom_node(
                    CnodIt->second.data(),
                    CnodIt->second.size(),
                    [&R, &bDuplicateKey](const v3dx::custom_node_view& View) -> bool
                    {
                        // Unsupported custom nodes are skipped in O(1) by data_length without allocating.
                        if (!V3DRuntimeCustomNodes::IsSupportedCustomNodeKey(View.key))
                        {
                            return true;
                        }
                        const FString Key = ToUnreal(View.key);
                        if (R.CustomNodes.Contains(Key))
                        {
                            bDuplicateKey = true;
                            return false;
                        }
                        TArray<uint8> Payload;
                        if (View.data && View.data_length > 0u)
                        {
                            Payload.Append(View.data, static_cast<int32>(View.data_length));
                        }
                        R.CustomNodes.Add(Key, MoveTemp(Payload));
                        return true;
                    },
                    CustomErr))
            {
                Error = ToUnreal(CustomErr);
                return false;
            }
            if (bDuplicateKey)
            {
                Error = TEXT("Duplicate model custom node key.");
                return false;
            }
        }
        const auto Lua = V.extensions.find(v3dlua::ext_tag_script);
        if (Lua != V.extensions.end())
        {
            const auto& Payload = Lua->second;
            v3dlua_script_view View{};
            if (!v3dlua_view_script_asset(Payload.data(), Payload.size(), &View, nullptr, 0))
            {
                Error = TEXT("Invalid model LUAC v1 frame.");
                return false;
            }
            R.LuaScriptBytes.Append(Payload.data(), static_cast<int32>(Payload.size()));
        }
        if (!R.IsSane(&Error)) return false;
        R.SceneData.bSuccess = true;
        Out = MoveTemp(R);
        return true;
    }

    bool CopyPortableBytes(const v3d::bytes& Bytes, TArray<uint8>& Out, FString& Error)
    {
        if (Bytes.empty() || Bytes.size() > static_cast<size_t>(FGWorldArchive::MaxDirectoryBytes))
        {
            Error = TEXT("V3D directory member exceeds the simulator allocation limit");
            return false;
        }
        Out.Reset(static_cast<int32>(Bytes.size()));
        Out.Append(Bytes.data(), static_cast<int32>(Bytes.size()));
        Error.Reset();
        return true;
    }

    template <typename T>
    bool EncodePortable(const T& Value, TArray<uint8>& Out, FString& Error)
    {
        v3d::bytes Bytes; std::string Failure;
        if (!v3d::encode(Value, Bytes, Failure)) { Error = ToUnreal(Failure); return false; }
        return CopyPortableBytes(Bytes, Out, Error);
    }

    bool SerializeDefinitionData(const FModelDefinition& Definition, const FString& DefinitionJson,
        TArray<uint8>& OutBytes, FString& OutError)
    {
        v3dx::model_definition Value;
        Value.json = ToPortable(DefinitionJson);
        for (const auto& Pair : Definition.Bones)
            Value.bones.emplace(ToPortable(Pair.Key), ToPortable(Pair.Value));
        v3d::bytes Bytes; std::string Error;
        if (!v3dx::encode_model_definition(Value, Bytes, Error)) { OutError = ToUnreal(Error); return false; }
        return CopyPortableBytes(Bytes, OutBytes, OutError);
    }

    bool DeserializeDefinitionData(const TArray<uint8>& Bytes, TMap<FString, FString>& OutBones,
        FString& OutDefinitionJson, FString& OutError)
    {
        v3dx::model_definition Value; std::string Error;
        if (!v3dx::decode_model_definition(Bytes.GetData(), Bytes.Num(), Value, Error)) { OutError = ToUnreal(Error); return false; }
        TMap<FString, FString> Bones;
        for (const auto& Pair : Value.bones) Bones.Add(ToUnreal(Pair.first), ToUnreal(Pair.second));
        OutBones = MoveTemp(Bones); OutDefinitionJson = ToUnreal(Value.json); OutError.Reset();
        return true;
    }

    bool SerializeMetadataData(const FGWorldModelMetadata& Metadata, const FGWorldModelSummary& Summary,
        TArray<uint8>& OutBytes, FString& OutError)
    {
        OutBytes.Reset();
        v3d::model_metadata Portable;
        if (!ToPortable(Metadata, Summary, Portable, OutError)) return false;
        if (!Metadata.LuaScriptBytes.IsEmpty())
        {
            const auto& Bytes = Metadata.LuaScriptBytes;
            if (static_cast<size_t>(Bytes.Num()) > v3d::limits::max_script_bytes
                || !v3dlua::metadata_set_script(Portable, v3d::bytes(Bytes.GetData(), Bytes.GetData() + Bytes.Num())))
            {
                OutError = TEXT("Invalid model LUAC v1 frame.");
                return false;
            }
        }
        return EncodePortable(Portable, OutBytes, OutError);
    }

    bool DeserializeMetadataData(const TArray<uint8>& Bytes, FGWorldModelMetadata& OutMetadata, FString& OutError)
    {
        v3d::model_metadata Value; std::string Error;
        if (!v3d::decode(Bytes.GetData(), Bytes.Num(), Value, Error)) { OutError = ToUnreal(Error); return false; }
        return ToUnreal(Value, OutMetadata, OutError);
    }

    bool SerializeJsonMember(const FString& Json, TArray<uint8>& OutBytes, FString& OutError)
    {
        v3d::bytes Bytes; std::string Error;
        if (!v3dx::encode_json(ToPortable(Json), Bytes, Error)) { OutError = ToUnreal(Error); return false; }
        return CopyPortableBytes(Bytes, OutBytes, OutError);
    }

    bool DeserializeJsonMember(const TArray<uint8>& Bytes, FString& OutJson, FString& OutError)
    {
        std::string Json, Error;
        if (!v3dx::decode_json(Bytes.GetData(), Bytes.Num(), Json, Error)) { OutError = ToUnreal(Error); return false; }
        OutJson = ToUnreal(Json);
        OutError.Reset(); return true;
    }

    v3d::model_record ToPortable(const FGWorldModelRecord& V)
    {
        v3d::model_record R;
        const auto& D = V.Definition;
        R.uuid = ToPortable(D.UUID); R.asset_type = static_cast<uint8>(D.AssetType);
        R.model_type = static_cast<uint8>(D.ModelType); R.dynamic_type = static_cast<uint8>(D.DynamicType);
        R.item_type = static_cast<uint8>(D.ItemType); R.vehicle_type = static_cast<uint8>(D.VehicleType);
        R.name = ToPortable(D.Name); R.display_name = ToPortable(D.DisplayName);
        R.gravity.enabled = D.GravityField.bEnabled; R.gravity.falloff = static_cast<uint8>(D.GravityField.Falloff);
        R.gravity.priority = D.GravityField.Priority; R.gravity.radius_cm = D.GravityField.RadiusCm;
        R.gravity.strength_cm_per_second_squared = D.GravityField.StrengthCmPerSecondSquared;
        R.gravity.local_center = ToPortable(D.GravityField.LocalCenter);
        R.summary = ToPortable(V.Summary); R.definition_range = ToPortable(V.DefinitionRange);
        R.metadata_range = ToPortable(V.MetadataRange); R.manifest_range = ToPortable(V.ManifestRange);
        return R;
    }

    bool ToUnreal(const v3d::model_record& V, FGWorldModelRecord& R)
    {
        auto& D = R.Definition;
        D.UUID = ToUnreal(V.uuid); D.AssetType = static_cast<EAssetDefinitionType>(V.asset_type);
        D.ModelType = static_cast<EModelDefinitionType>(V.model_type);
        D.DynamicType = static_cast<EModelDynamicType>(V.dynamic_type);
        D.ItemType = static_cast<EModelItemType>(V.item_type);
        D.VehicleType = static_cast<EModelVehicleType>(V.vehicle_type);
        D.Name = ToUnreal(V.name); D.DisplayName = ToUnreal(V.display_name);
        D.bIsPlayer = D.IsHumanoid();
        D.GravityField.bEnabled = V.gravity.enabled; D.GravityField.Falloff = static_cast<EGravityFieldFalloff>(V.gravity.falloff);
        D.GravityField.Priority = V.gravity.priority; D.GravityField.RadiusCm = V.gravity.radius_cm;
        D.GravityField.StrengthCmPerSecondSquared = V.gravity.strength_cm_per_second_squared;
        D.GravityField.LocalCenter = ToUnreal(V.gravity.local_center);
        R.Summary = ToUnreal(V.summary); R.DefinitionRange = ToUnreal(V.definition_range);
        R.MetadataRange = ToUnreal(V.metadata_range); R.ManifestRange = ToUnreal(V.manifest_range);
        D.GlbPath = FGWorldArchive::MakeModelReference(D.UUID); D.JsonPath = D.GlbPath + TEXT("#definition");
        return D.UUID.IsValid() && D.GravityField.IsValid() && R.Summary.IsSane();
    }

    v3dx::sound_record ToPortable(const FGWorldSoundRecord& V)
    {
        v3dx::sound_record R;
        R.uuid = ToPortable(V.Definition.UUID); R.name = ToPortable(V.Definition.Name);
        R.display_name = ToPortable(V.Definition.DisplayName); R.definition_range = ToPortable(V.DefinitionRange);
        R.wave_range = ToPortable(V.WaveRange);
        return R;
    }

    FGWorldSoundRecord ToUnreal(const v3dx::sound_record& V)
    {
        FGWorldSoundRecord R;
        R.Definition.AssetType = EAssetDefinitionType::Sound; R.Definition.UUID = ToUnreal(V.uuid);
        R.Definition.Name = ToUnreal(V.name); R.Definition.DisplayName = ToUnreal(V.display_name);
        R.Definition.WavPath = FGWorldArchive::MakeSoundReference(R.Definition.UUID);
        R.Definition.JsonPath = R.Definition.WavPath + TEXT("#definition");
        R.DefinitionRange = ToUnreal(V.definition_range); R.WaveRange = ToUnreal(V.wave_range);
        return R;
    }

    bool IsValidMemberRange(const FGWorldArchiveRange& Range, uint64 DirectoryOffset, uint64 MaximumSize)
    {
        return v3d::archive_detail::valid_range(ToPortable(Range), DirectoryOffset, MaximumSize);
    }

    bool SerializeDirectory(const FGWorldArchiveRange& ConfigRange, const TArray<FGWorldArchiveRange>& ScriptRanges,
        const TArray<FGWorldArchiveRange>& LuaScriptRanges,
        const TArray<FGWorldModelRecord>& Records, const TArray<FGWorldSoundRecord>& SoundRecords,
        V3dType ArchiveType, TArray<uint8>& OutBytes, FString& OutError)
    {
        v3dx::archive_directory D;
        D.v3d_type = ArchiveType;
        D.config_range = ToPortable(ConfigRange);
        for (const auto& Range : ScriptRanges) D.config_ranges.push_back(ToPortable(Range));
        for (const auto& Range : LuaScriptRanges) D.script_ranges.push_back(ToPortable(Range));
        for (const auto& Record : Records) D.models.push_back(ToPortable(Record));
        for (const auto& Record : SoundRecords) D.sounds.push_back(ToPortable(Record));
        v3d::archive_header ProjectHeader;
        ProjectHeader.directory_offset = v3d::archive_max_bytes;
        ProjectHeader.revision = v3d::archive_revision;
        ProjectHeader.flags = V3D_ARCHIVE_FLAG_EXTENDED
            | (ArchiveType == V3D_TYPE_MODULE ? V3DX_ARCHIVE_FLAG_TYPE_MASK : 0u);
        ProjectHeader.model_count = static_cast<std::uint32_t>(D.models.size());
        ProjectHeader.sound_count = static_cast<std::uint32_t>(D.sounds.size());
        if (!V3DProjectSpec::ValidateProjectDirectory(D, ProjectHeader, OutError))
        { return false; }
        v3d::bytes Bytes; std::string Error;
        if (!v3dx::encode_directory(D, v3d::archive_revision, Bytes, Error, true))
        { OutError = ToUnreal(Error); return false; }
        return CopyPortableBytes(Bytes, OutBytes, OutError);
    }

    bool DeserializeDirectory(const TArray<uint8>& Bytes, uint64 DirectoryOffset,
        uint32 ExpectedModels, uint32 ExpectedSounds, uint64 Revision, uint32 DirectoryCrc, uint32 HeaderFlags,
        FGWorldArchiveRange& OutConfigRange,
        TArray<FGWorldArchiveRange>& OutScriptRanges, TArray<FGWorldArchiveRange>& OutLuaScriptRanges,
        TMap<FGuid, FGWorldModelRecord>& OutRecords,
        TMap<FGuid, FGWorldSoundRecord>& OutSoundRecords, FString& OutError)
    {
        v3d::archive_header H;
        H.directory_offset = DirectoryOffset; H.directory_size = Bytes.Num(); H.revision = Revision;
        H.flags = HeaderFlags;
        H.model_count = ExpectedModels; H.sound_count = ExpectedSounds; H.directory_crc = DirectoryCrc;
        v3dx::archive_directory D; std::string Error;
        if (!v3dx::decode_directory(Bytes.GetData(), Bytes.Num(), H, D, Error))
        { OutError = ToUnreal(Error); return false; }
        if ((HeaderFlags & V3D_ARCHIVE_FLAG_EXTENDED) != 0u)
        {
            if (!V3DProjectSpec::ValidateProjectDirectory(D, H, OutError))
            { return false; }
        }
        OutConfigRange = ToUnreal(D.config_range); OutScriptRanges.Reset(); OutLuaScriptRanges.Reset(); OutRecords.Reset(); OutSoundRecords.Reset();
        for (const auto& Range : D.config_ranges) OutScriptRanges.Add(ToUnreal(Range));
        for (const auto& Range : D.script_ranges) OutLuaScriptRanges.Add(ToUnreal(Range));
        for (const auto& Record : D.models)
        {
            FGWorldModelRecord R;
            if (!ToUnreal(Record, R) || OutRecords.Contains(R.Definition.UUID))
            { OutError = TEXT("V3D directory model cannot be represented by the Unreal adapter"); return false; }
            const FGuid Id = R.Definition.UUID;
            OutRecords.Add(Id, MoveTemp(R));
        }
        for (const auto& Record : D.sounds)
        {
            FGWorldSoundRecord R = ToUnreal(Record);
            if (OutRecords.Contains(R.Definition.UUID) || OutSoundRecords.Contains(R.Definition.UUID))
            { OutError = TEXT("V3D directory contains a duplicate asset UUID"); return false; }
            const FGuid Id = R.Definition.UUID;
            OutSoundRecords.Add(Id, MoveTemp(R));
        }
        OutError.Reset(); return true;
    }

    bool ReadExact(IFileHandle& Handle, uint8* Destination, int64 Count)
    {
        return Count >= 0 && (Count == 0 || (Destination && Handle.Read(Destination, Count)));
    }

    bool WriteExact(IFileHandle& Handle, const uint8* Source, int64 Count)
    {
        return Count >= 0 && (Count == 0 || (Source && Handle.Write(Source, Count)));
    }

    // Assembly and verification run independently. Hold this lock only while opening
    // a snapshot or swapping its pathname, so readers cannot observe the journal gap.
    FCriticalSection PublicationLock;
    FCriticalSection SessionKeyVaultLock;
    struct FSessionKeyEntry
    {
        uint8 Bytes[V3D_CRYPTO_KEY_BYTES] = {};
        ~FSessionKeyEntry() { v3d_secure_zero(Bytes, sizeof(Bytes)); }
    };
    TMap<FString, FSessionKeyEntry> SessionKeyVault;

    FString CanonicalVaultKey(const FString& ArchivePath)
    {
        return FSafeFileIO::NormalizeFilePath(ArchivePath).ToLower();
    }
    constexpr TCHAR PublicationJournalSuffix[] = TEXT(".publish.bak");

    TUniquePtr<IFileHandle> OpenPublishedFile(const FString& Path)
    {
        FScopeLock Guard(&PublicationLock);
        IPlatformFile& Files = FPlatformFileManager::Get().GetPlatformFile();
        TUniquePtr<IFileHandle> Handle(Files.OpenRead(*Path));
        if (!Handle && !Files.FileExists(*Path))
        {
            const FString Journal = Path + PublicationJournalSuffix;
            if (Files.FileExists(*Journal) && Files.MoveFile(*Path, *Journal))
                Handle.Reset(Files.OpenRead(*Path));
        }
        return Handle;
    }

    bool ReadHeader(IFileHandle& Handle, v3d::archive_header& Header, FString& Error)
    {
        uint8 Bytes[HeaderBytes];
        std::string Detail;
        if (!Handle.Seek(0) || !ReadExact(Handle, Bytes, HeaderBytes))
        {
            Error = TEXT("The archive header could not be read");
            return false;
        }
        if (!v3dx::decode_header(Bytes, HeaderBytes, static_cast<uint64>(Handle.Size()), Header, Detail))
        {
            Error = ToUnreal(Detail);
            return false;
        }
        return true;
    }

    TUniquePtr<IFileHandle> OpenGeneration(const FString& Path, int64 FileSize,
        const FGuid& BuildId, FString& Error)
    {
        TUniquePtr<IFileHandle> Handle = OpenPublishedFile(Path);
        v3d::archive_header Header;
        if (!Handle || Handle->Size() != FileSize || !ReadHeader(*Handle, Header, Error)
            || ToUnreal(Header.build_id) != BuildId)
        {
            Error = TEXT("The .v3d file is unavailable or belongs to another build");
            return nullptr;
        }
        return Handle;
    }

    bool ReadChecksummedRange(
        IFileHandle& Handle,
        int64 ExpectedFileSize,
        uint64 DataEndOffset,
        const FGWorldArchiveRange& Range,
        int64 MaximumBytes,
        TArray<uint8>& OutBytes,
        FString& OutError,
        const uint8* DecryptionKey = nullptr,
        const FGuid* ArchiveBuildId = nullptr)
    {
        OutBytes.Reset();
        if (ExpectedFileSize < HeaderBytes || MaximumBytes <= 0
            || DataEndOffset > static_cast<uint64>(ExpectedFileSize)
            || !IsValidMemberRange(Range, DataEndOffset,
                static_cast<uint64>(FMath::Min<int64>(MaximumBytes, MAX_int32))))
        {
            OutError = TEXT("The requested archive member range is invalid or exceeds its memory limit");
            return false;
        }

        if (Handle.Size() != ExpectedFileSize
            || !Handle.Seek(static_cast<int64>(Range.Offset)))
        {
            OutError = TEXT("The archive file changed or could not be opened for a member range read");
            return false;
        }

        // Stored members read directly into OutBytes; zlib or AEAD-encrypted members read into Temp.
        TArray<uint8> Temp;
        TArray<uint8>& Input = (Range.Codec == V3D_CODEC_STORED) ? OutBytes : Temp;
        Input.SetNumUninitialized(static_cast<int32>(Range.StoredSize));
        if (!ReadExact(Handle, Input.GetData(), Input.Num()))
        {
            OutBytes.Empty();
            OutError = TEXT("The requested archive member could not be read completely");
            return false;
        }
        if (Range.Codec == V3D_CODEC_ZLIB)
        {
            OutBytes.SetNumUninitialized(static_cast<int32>(Range.UncompressedSize));
            uLongf RawSize = static_cast<uLongf>(OutBytes.Num());
            uLong SourceSize = static_cast<uLong>(Temp.Num());
            if (uncompress2(OutBytes.GetData(), &RawSize, Temp.GetData(), &SourceSize) != Z_OK
                || RawSize != Range.UncompressedSize || SourceSize != Range.StoredSize)
            {
                OutBytes.Empty();
                OutError = TEXT("The zlib member is truncated or disagrees with its declared sizes");
                return false;
            }
            Temp.Empty();
        }
        else if (Range.Codec == V3D_CODEC_ENCRYPTED_STORED)
        {
            if (!DecryptionKey)
            {
                OutBytes.Empty();
                OutError = TEXT("Encrypted archive member requires a valid decryption key");
                return false;
            }
            const v3d_guid PortableBuildId = ArchiveBuildId ? ToCGuid(*ArchiveBuildId) : v3d_guid{{0u, 0u, 0u, 0u}};
            v3d_bytes PlainBuf{};
            char ErrBuf[256] = {};
            if (!v3d_crypto_decrypt_member(
                    DecryptionKey,
                    PortableBuildId,
                    Range.Offset,
                    Range.Crc,
                    Temp.GetData(),
                    static_cast<size_t>(Temp.Num()),
                    &PlainBuf,
                    ErrBuf,
                    sizeof(ErrBuf))
                || PlainBuf.size != Range.UncompressedSize)
            {
                v3d_free_bytes(&PlainBuf);
                OutBytes.Empty();
                OutError = ErrBuf[0] ? UTF8_TO_TCHAR(ErrBuf) : TEXT("Encrypted archive member failed ChaCha20-Poly1305 authentication");
                return false;
            }
            OutBytes.SetNumUninitialized(static_cast<int32>(PlainBuf.size));
            if (PlainBuf.size > 0) FMemory::Memcpy(OutBytes.GetData(), PlainBuf.data, PlainBuf.size);
            v3d_free_bytes(&PlainBuf);
            Temp.Empty();
        }
        if (FCrc::MemCrc32(OutBytes.GetData(), OutBytes.Num()) != Range.Crc)
        {
            OutBytes.Empty();
            OutError = TEXT("The requested archive member failed its uncompressed CRC check");
            return false;
        }
        return true;
    }

    bool ReadChecksummedRange(
        const FString& Path,
        const FGuid& BuildId,
        const int64 ExpectedFileSize,
        const uint64 DataEndOffset,
        const FGWorldArchiveRange& Range,
        const int64 MaximumBytes,
        TArray<uint8>& OutBytes,
        FString& OutError,
        const uint8* DecryptionKey = nullptr)
    {
        TUniquePtr<IFileHandle> Handle = OpenGeneration(Path, ExpectedFileSize, BuildId, OutError);
        if (!Handle)
        {
            OutBytes.Reset();
            return false;
        }
        return ReadChecksummedRange(
            *Handle, ExpectedFileSize, DataEndOffset, Range, MaximumBytes,
            OutBytes, OutError, DecryptionKey, &BuildId);
    }

    bool WritePadding(IFileHandle& Handle, int64& InOutOffset)
    {
        const int64 AlignedOffset = Align(InOutOffset, PayloadAlignment);
        const int64 Padding = AlignedOffset - InOutOffset;
        if (Padding <= 0) return true;
        static constexpr uint8 Zeros[PayloadAlignment] = {};
        if (!WriteExact(Handle, Zeros, Padding)) return false;
        InOutOffset = AlignedOffset;
        return true;
    }

    bool WriteDatMember(
        IFileHandle& Handle,
        int64& InOutOffset,
        const FString& MemberName,
        const TArray<uint8>& RawBytes,
        FGWorldArchiveRange& OutRange,
        FString& OutError,
        const uint8* EncryptionKey = nullptr,
        const FGuid* ArchiveBuildId = nullptr)
    {
        // Mesh, material, texture and metadata buffers share the same portable member layout.
        // WAV payloads use WriteStoredFileMember() to stream bounded chunks without another
        // full-file TArray during the commit tail.
        const bool bValidName = MemberName.EndsWith(TEXT(".dat"), ESearchCase::CaseSensitive)
            || MemberName.EndsWith(TEXT(".json"), ESearchCase::CaseSensitive)
            || MemberName.EndsWith(TEXT(".luac"), ESearchCase::CaseSensitive);
        const bool bSafeName = !MemberName.IsEmpty()
            && !MemberName.Contains(TEXT("\\"))
            && !MemberName.Contains(TEXT("../"))
            && !MemberName.StartsWith(TEXT("/"), ESearchCase::CaseSensitive)
            && !MemberName.Contains(TEXT(":"));
        if (!bSafeName || !bValidName
            || RawBytes.IsEmpty() || RawBytes.Num() > FGWorldArchive::MaxDatMemberBytes
            || !WritePadding(Handle, InOutOffset))
        {
            OutError = FString::Printf(TEXT("Invalid or unalignable archive member: %s"), *MemberName);
            return false;
        }

        const uint32 RawCrc = FCrc::MemCrc32(RawBytes.GetData(), RawBytes.Num());
        TArray<uint8> Encrypted;
        const uint8* StoredData = RawBytes.GetData();
        int64 StoredSize = RawBytes.Num();
        uint8 MemberCodec = v3d_runtime::build_member_codec;
        if (EncryptionKey)
        {
            const v3d_guid PortableBuildId = ArchiveBuildId ? ToCGuid(*ArchiveBuildId) : v3d_guid{{0u, 0u, 0u, 0u}};
            v3d_bytes CipherBuf{};
            char ErrBuf[256] = {};
            if (!v3d_crypto_encrypt_member(
                    EncryptionKey,
                    PortableBuildId,
                    static_cast<uint64>(InOutOffset),
                    RawCrc,
                    RawBytes.GetData(),
                    static_cast<size_t>(RawBytes.Num()),
                    &CipherBuf,
                    ErrBuf,
                    sizeof(ErrBuf)))
            {
                v3d_free_bytes(&CipherBuf);
                OutError = FString::Printf(TEXT("Could not encrypt archive member %s: %s"), *MemberName, UTF8_TO_TCHAR(ErrBuf));
                return false;
            }
            Encrypted.SetNumUninitialized(static_cast<int32>(CipherBuf.size));
            if (CipherBuf.size > 0) FMemory::Memcpy(Encrypted.GetData(), CipherBuf.data, CipherBuf.size);
            v3d_free_bytes(&CipherBuf);
            StoredData = Encrypted.GetData();
            StoredSize = Encrypted.Num();
            MemberCodec = V3D_CODEC_ENCRYPTED_STORED;
        }

        if (InOutOffset > MaxArchiveBytes || StoredSize > MaxArchiveBytes - InOutOffset
            || !WriteExact(Handle, StoredData, StoredSize))
        {
            OutError = FString::Printf(TEXT("Could not write archive member: %s"), *MemberName);
            return false;
        }

        OutRange.Name = MemberName;
        OutRange.Offset = static_cast<uint64>(InOutOffset);
        OutRange.StoredSize = static_cast<uint64>(StoredSize);
        OutRange.UncompressedSize = static_cast<uint64>(RawBytes.Num());
        OutRange.Crc = FCrc::MemCrc32(RawBytes.GetData(), RawBytes.Num());
        OutRange.Codec = MemberCodec;
        InOutOffset += StoredSize;
        return true;
    }


    bool WriteStoredFileMember(
        IFileHandle& Output,
        int64& InOutOffset,
        const FString& MemberName,
        const FString& SourcePath,
        const int64 ExpectedSize,
        FGWorldArchiveRange& OutRange,
        FString& OutError,
        const uint8* EncryptionKey = nullptr,
        const FGuid* ArchiveBuildId = nullptr)
    {
        const bool bValidName = MemberName.EndsWith(TEXT(".wav"), ESearchCase::CaseSensitive);
        const bool bSafeName = !MemberName.IsEmpty()
            && !MemberName.Contains(TEXT("\\"))
            && !MemberName.Contains(TEXT("../"))
            && !MemberName.StartsWith(TEXT("/"), ESearchCase::CaseSensitive)
            && !MemberName.Contains(TEXT(":"));
        if (!bSafeName || !bValidName || ExpectedSize < 12
            || ExpectedSize > FGWorldArchive::MaxSoundBytes
            || !WritePadding(Output, InOutOffset))
        {
            OutError = FString::Printf(TEXT("Invalid or unalignable streamed Sound member: %s"), *MemberName);
            return false;
        }

        IPlatformFile& PlatformFile = FPlatformFileManager::Get().GetPlatformFile();
        TUniquePtr<IFileHandle> Input(PlatformFile.OpenRead(*SourcePath));
        if (!Input.IsValid() || Input->Size() != ExpectedSize)
        {
            OutError = FString::Printf(TEXT("Sound WAV changed or cannot be opened: %s"), *SourcePath);
            return false;
        }

        uint8 WaveHeader[12];
        if (!Input->Read(WaveHeader, UE_ARRAY_COUNT(WaveHeader))
            || FMemory::Memcmp(WaveHeader, "RIFF", 4) != 0
            || FMemory::Memcmp(WaveHeader + 8, "WAVE", 4) != 0
            || !Input->Seek(0))
        {
            OutError = FString::Printf(TEXT("Sound member is not a RIFF/WAVE file: %s"), *SourcePath);
            return false;
        }

        const int64 StoredExpected = EncryptionKey ? (ExpectedSize + static_cast<int64>(V3D_CRYPTO_TAG_BYTES)) : ExpectedSize;
        if (InOutOffset > MaxArchiveBytes || StoredExpected > MaxArchiveBytes - InOutOffset)
        {
            OutError = FString::Printf(TEXT("Sound member exceeds the archive size limit: %s"), *SourcePath);
            return false;
        }

        uint32 Crc = 0;
        if (EncryptionKey)
        {
            TArray<uint8> PlainWave;
            PlainWave.SetNumUninitialized(static_cast<int32>(ExpectedSize));
            if (!ReadExact(*Input, PlainWave.GetData(), PlainWave.Num()))
            {
                OutError = FString::Printf(TEXT("Could not read Sound member for encryption: %s"), *SourcePath);
                return false;
            }
            Crc = FCrc::MemCrc32(PlainWave.GetData(), PlainWave.Num());
            const v3d_guid PortableBuildId = ArchiveBuildId ? ToCGuid(*ArchiveBuildId) : v3d_guid{{0u, 0u, 0u, 0u}};
            v3d_bytes CipherWave{};
            char ErrBuf[256] = {};
            if (!v3d_crypto_encrypt_member(
                    EncryptionKey,
                    PortableBuildId,
                    static_cast<uint64>(InOutOffset),
                    Crc,
                    PlainWave.GetData(),
                    static_cast<size_t>(PlainWave.Num()),
                    &CipherWave,
                    ErrBuf,
                    sizeof(ErrBuf))
                || !WriteExact(Output, CipherWave.data, static_cast<int64>(CipherWave.size)))
            {
                v3d_free_bytes(&CipherWave);
                OutError = FString::Printf(TEXT("Could not write encrypted Sound member %s: %s"), *SourcePath, UTF8_TO_TCHAR(ErrBuf));
                return false;
            }
            const uint64 CipherLen = static_cast<uint64>(CipherWave.size);
            v3d_free_bytes(&CipherWave);
            OutRange.Name = MemberName;
            OutRange.Offset = static_cast<uint64>(InOutOffset);
            OutRange.StoredSize = CipherLen;
            OutRange.UncompressedSize = static_cast<uint64>(ExpectedSize);
            OutRange.Crc = Crc;
            OutRange.Codec = V3D_CODEC_ENCRYPTED_STORED;
            InOutOffset += static_cast<int64>(CipherLen);
            return true;
        }

        constexpr int64 ChunkBytes = 4ll * 1024ll * 1024ll;
        TArray<uint8> Buffer;
        Buffer.SetNumUninitialized(static_cast<int32>(FMath::Min(ChunkBytes, ExpectedSize)));
        int64 Remaining = ExpectedSize;
        while (Remaining > 0)
        {
            const int32 ThisRead = static_cast<int32>(FMath::Min<int64>(Remaining, ChunkBytes));
            if (!Input->Read(Buffer.GetData(), ThisRead)
                || !WriteExact(Output, Buffer.GetData(), ThisRead))
            {
                OutError = FString::Printf(TEXT("Could not stream Sound member into archive: %s"), *SourcePath);
                return false;
            }
            Crc = FCrc::MemCrc32(Buffer.GetData(), ThisRead, Crc);
            Remaining -= ThisRead;
        }

        OutRange.Name = MemberName;
        OutRange.Offset = static_cast<uint64>(InOutOffset);
        OutRange.StoredSize = static_cast<uint64>(ExpectedSize);
        OutRange.UncompressedSize = static_cast<uint64>(ExpectedSize);
        OutRange.Crc = Crc;
        OutRange.Codec = V3D_CODEC_STORED;
        InOutOffset += ExpectedSize;
        return true;
    }

    bool VerifyStoredWaveRangeStreaming(
        IFileHandle& Handle,
        const int64 ExpectedFileSize,
        const uint64 DataEndOffset,
        const FGWorldArchiveRange& Range,
        FString& OutError)
    {
        if (Range.Codec != 0 || Range.StoredSize != Range.UncompressedSize
            || Range.StoredSize < 12 || Range.StoredSize > static_cast<uint64>(FGWorldArchive::MaxSoundBytes)
            || Range.Offset > DataEndOffset || Range.StoredSize > DataEndOffset - Range.Offset
            || Range.Offset > static_cast<uint64>(ExpectedFileSize)
            || Range.StoredSize > static_cast<uint64>(ExpectedFileSize) - Range.Offset)
        {
            OutError = TEXT("Sound verification range is invalid.");
            return false;
        }
        if (!Handle.Seek(static_cast<int64>(Range.Offset)))
        {
            OutError = TEXT("Sound verification could not seek to the WAV member.");
            return false;
        }

        constexpr int64 ChunkBytes = 4ll * 1024ll * 1024ll;
        TArray<uint8> Buffer;
        Buffer.SetNumUninitialized(static_cast<int32>(FMath::Min<uint64>(ChunkBytes, Range.StoredSize)));
        uint64 Remaining = Range.StoredSize;
        uint32 Crc = 0;
        bool bCheckedHeader = false;
        while (Remaining > 0)
        {
            const int32 ThisRead = static_cast<int32>(FMath::Min<uint64>(Remaining, static_cast<uint64>(ChunkBytes)));
            if (!Handle.Read(Buffer.GetData(), ThisRead))
            {
                OutError = TEXT("Sound verification could not read the complete WAV member.");
                return false;
            }
            if (!bCheckedHeader)
            {
                if (ThisRead < 12 || FMemory::Memcmp(Buffer.GetData(), "RIFF", 4) != 0
                    || FMemory::Memcmp(Buffer.GetData() + 8, "WAVE", 4) != 0)
                {
                    OutError = TEXT("Sound verification found a non-RIFF/WAVE member.");
                    return false;
                }
                bCheckedHeader = true;
            }
            Crc = FCrc::MemCrc32(Buffer.GetData(), ThisRead, Crc);
            Remaining -= static_cast<uint64>(ThisRead);
        }
        if (!bCheckedHeader || Crc != Range.Crc)
        {
            OutError = TEXT("Sound verification CRC mismatch.");
            return false;
        }
        return true;
    }

    TArray<uint8> BuildHeader(
        uint64 DirectoryOffset,
        uint64 DirectorySize,
        uint32 DirectoryCrc,
        uint32 ModelCount,
        uint32 SoundCount,
        const FGuid& BuildId,
        uint32 Flags = 0u,
        uint32 CryptoBlockSize = 0u)
    {
        v3d::archive_header H;
        H.flags = Flags | V3D_ARCHIVE_FLAG_EXTENDED;
        H.crypto_block_size = CryptoBlockSize;
        H.directory_offset = DirectoryOffset; H.directory_size = DirectorySize;
        H.directory_crc = DirectoryCrc; H.model_count = ModelCount; H.sound_count = SoundCount;
        H.build_id = ToPortable(BuildId);
        v3d::bytes Encoded; std::string Error;
        TArray<uint8> Bytes;
        if (v3dx::encode_header(H, Encoded, Error))
            Bytes.Append(Encoded.data(), static_cast<int32>(Encoded.size()));
        return Bytes;
    }

    bool BuildBlocking(
        const FString& ArchivePathInput,
        const TArray<FGWorldBuildModel>& Models,
        const TArray<FGWorldBuildSound>& Sounds,
        FString& OutArchivePath,
        FString& OutError,
        const TFunction<bool()>& ShouldCancel,
        const FString& WorldConfigJson,
        const FV3DProjectScripts& Scripts,
        const FGWorldArchiveCryptoOptions* CryptoOptions = nullptr,
        V3dType ArchiveType = V3D_TYPE_WORLD,
        const FGWorldArchiveBuildOptions& BuildOptions = FGWorldArchiveBuildOptions())
    {
        OutArchivePath.Reset();
        OutError.Reset();
        const FString ArchivePath = FSafeFileIO::NormalizeFilePath(ArchivePathInput);
        const auto Cancelled = [&ShouldCancel]() { return ShouldCancel && ShouldCancel(); };
        const bool bHasModuleScripts = (ArchiveType == V3D_TYPE_MODULE) && !Scripts.CompiledLuaScripts.IsEmpty();
        if (ArchivePath.IsEmpty() || (Models.IsEmpty() && Sounds.IsEmpty() && !bHasModuleScripts)
            || Models.Num() > FGWorldArchive::MaxModels
            || Sounds.Num() > FGWorldArchive::MaxSounds || Cancelled())
        {
            OutError = TEXT("Archive path, model count, or cancellation state is invalid");
            return false;
        }

        TArray<const FGWorldBuildModel*> Sorted;
        Sorted.Reserve(Models.Num());
        for (const FGWorldBuildModel& Model : Models) Sorted.Add(&Model);
        Sorted.Sort([](const FGWorldBuildModel& A, const FGWorldBuildModel& B)
        {
            return IsGuidLess(A.Definition.UUID, B.Definition.UUID);
        });
        TArray<const FGWorldBuildSound*> SortedSounds;
        SortedSounds.Reserve(Sounds.Num());
        for (const FGWorldBuildSound& Sound : Sounds) SortedSounds.Add(&Sound);
        SortedSounds.Sort([](const FGWorldBuildSound& A, const FGWorldBuildSound& B)
        {
            return IsGuidLess(A.Definition.UUID, B.Definition.UUID);
        });

        IFileManager& FileManager = IFileManager::Get();
        TSet<FGuid> UUIDs;
        for (const FGWorldBuildModel* Model : Sorted)
        {
            FString Reason;
            if (!Model || Model->Definition.AssetType != EAssetDefinitionType::Model
                || !Model->Definition.UUID.IsValid() || UUIDs.Contains(Model->Definition.UUID)
                || Model->Definition.Name.IsEmpty() || Model->Definition.DisplayName.IsEmpty()
                || !Model->Definition.GravityField.IsValid()
                || Model->Definition.GlbPath.IsEmpty() || Model->DefinitionJson.IsEmpty()
                || Model->SourceFileSize <= 0 || !Model->Metadata.IsSane(&Reason)
                || !Model->BakedData.IsSane(&Reason)
                || Model->Metadata.SourceMeshCount != Model->BakedData.Meshes.Num()
                || Model->Metadata.SourceMaterialCount != Model->BakedData.Materials.Num()
                || Model->Metadata.SourceTextureCount != Model->BakedData.Textures.Num())
            {
                OutError = FString::Printf(TEXT("Invalid decoded world-build input. UUID=%s Reason=%s"),
                    Model ? *Model->Definition.UUID.ToString() : TEXT("<null>"),
                    Reason.IsEmpty() ? TEXT("identity/count validation failed") : *Reason);
                return false;
            }

            TSet<int32> CapturedSkinIds;
            for (const FGWorldBakedSkin& Skin : Model->BakedData.Skins)
            {
                CapturedSkinIds.Add(Skin.SkinIndex);
            }
            for (const FGWorldNodeTransform& Node : Model->Metadata.NodeTransforms)
            {
                if (Node.MeshIndex != INDEX_NONE && Node.SkinIndex != INDEX_NONE
                    && !CapturedSkinIds.Contains(Node.SkinIndex))
                {
                    OutError = FString::Printf(
                        TEXT("A skinned node has no decoded skin.dat. UUID=%s Node=%d Skin=%d"),
                        *Model->Definition.UUID.ToString(), Node.NodeIndex, Node.SkinIndex);
                    return false;
                }
            }
            UUIDs.Add(Model->Definition.UUID);
        }
        for (const FGWorldBuildSound* Sound : SortedSounds)
        {
            if (!Sound || Sound->Definition.AssetType != EAssetDefinitionType::Sound
                || !Sound->Definition.UUID.IsValid() || UUIDs.Contains(Sound->Definition.UUID)
                || Sound->Definition.Name.IsEmpty() || Sound->Definition.DisplayName.IsEmpty()
                || Sound->DefinitionJson.IsEmpty() || Sound->Definition.WavPath.IsEmpty()
                || Sound->SourceFileSize <= 0 || Sound->SourceFileSize > FGWorldArchive::MaxSoundBytes
                || FileManager.FileSize(*Sound->Definition.WavPath) != Sound->SourceFileSize)
            {
                OutError = TEXT("A Sound build input is incomplete, duplicated, missing, or exceeds its safety limit");
                return false;
            }
            UUIDs.Add(Sound->Definition.UUID);
        }

        if (!FileManager.MakeDirectory(*FPaths::GetPath(ArchivePath), true))
        {
            OutError = TEXT("Could not create the world output directory");
            return false;
        }

        const FString TemporaryPath = ArchivePath + TEXT(".tmp.")
            + FGuid::NewGuid().ToString(EGuidFormats::Digits);
        bool bPublished = false;
        ON_SCOPE_EXIT { if (!bPublished) FileManager.Delete(*TemporaryPath, false, true, true); };
        IPlatformFile& PlatformFile = FPlatformFileManager::Get().GetPlatformFile();
        TUniquePtr<IFileHandle> Output(PlatformFile.OpenWrite(*TemporaryPath, false, false));
        if (!Output.IsValid())
        {
            OutError = TEXT("Could not create the temporary .v3d file");
            return false;
        }
        // Generate archive BuildId upfront so the crypto verifier and all AEAD members bind to it.
        const FGuid BuildId = FGuid::NewGuid();
        const v3d_guid PortableBuildId = ToCGuid(BuildId);

        // Resolve archive permission mode, auth method, and optional ChaCha20-Poly1305 master key.
        const v3d_permission_mode PermMode = CryptoOptions ? CryptoOptions->PermissionMode : V3D_PERM_OPEN;
        const v3d_auth_method AuthMethod = (PermMode == V3D_PERM_OPEN)
            ? V3D_AUTH_NONE
            : (CryptoOptions ? CryptoOptions->AuthMethod : V3D_AUTH_NONE);
        const bool bHasCryptoBlock = (PermMode != V3D_PERM_OPEN);
        const bool bEncryptPayload = (PermMode == V3D_PERM_PROTECTED);
        uint32 HeaderFlags = v3dx_pack_archive_flags(V3D_PERM_OPEN, V3D_AUTH_NONE, false, true, ArchiveType);
        uint32 CryptoBlockSize = 0u;
        v3d_crypto_block CryptoBlock{};
        uint8 MasterKey[V3D_CRYPTO_KEY_BYTES] = {};
        bool bHasMasterKey = false;
        bool bWriteSiblingKeyFile = false;
        ON_SCOPE_EXIT { v3d_secure_zero(MasterKey, sizeof(MasterKey)); };

        if (bHasCryptoBlock)
        {
            if (AuthMethod == V3D_AUTH_NONE)
            {
                OutError = TEXT("Protected or Read-Only .v3d archives require an authentication method (Password, KeyFile, or Online).");
                return false;
            }
            CryptoBlock.version = V3D_CRYPTO_BLOCK_VERSION;
            CryptoBlock.permission_mode = static_cast<uint8>(PermMode);
            CryptoBlock.auth_method = static_cast<uint8>(AuthMethod);
            CryptoBlock.kdf_iterations = V3D_CRYPTO_DEFAULT_KDF_ITERATIONS;
            if (!v3d_random_bytes(CryptoBlock.salt, sizeof(CryptoBlock.salt)))
            {
                const FGuid G1 = FGuid::NewGuid();
                FMemory::Memcpy(CryptoBlock.salt, &G1, sizeof(CryptoBlock.salt));
            }

            if (AuthMethod == V3D_AUTH_PASSWORD)
            {
                const FString Password = CryptoOptions ? CryptoOptions->Password : FString();
                if (Password.IsEmpty())
                {
                    OutError = TEXT("Password authentication requires a non-empty password.");
                    return false;
                }
                const FTCHARToUTF8 PasswordUtf8(*Password);
                if (!v3d_pbkdf2_hmac_sha256(
                        reinterpret_cast<const uint8*>(PasswordUtf8.Get()),
                        static_cast<size_t>(PasswordUtf8.Length()),
                        CryptoBlock.salt,
                        sizeof(CryptoBlock.salt),
                        CryptoBlock.kdf_iterations,
                        MasterKey,
                        sizeof(MasterKey)))
                {
                    OutError = TEXT("Failed to derive PBKDF2-HMAC-SHA256 key.");
                    return false;
                }
                bHasMasterKey = true;
            }
            else if (AuthMethod == V3D_AUTH_KEYFILE || AuthMethod == V3D_AUTH_ONLINE)
            {
                if (CryptoOptions && CryptoOptions->ExplicitMasterKey.Num() == V3D_CRYPTO_KEY_BYTES)
                {
                    FMemory::Memcpy(MasterKey, CryptoOptions->ExplicitMasterKey.GetData(), V3D_CRYPTO_KEY_BYTES);
                    bHasMasterKey = true;
                }
                else if (AuthMethod == V3D_AUTH_ONLINE && CryptoOptions && !CryptoOptions->Password.IsEmpty())
                {
                    const FTCHARToUTF8 PasswordUtf8(*CryptoOptions->Password);
                    if (!v3d_pbkdf2_hmac_sha256(
                            reinterpret_cast<const uint8*>(PasswordUtf8.Get()),
                            static_cast<size_t>(PasswordUtf8.Length()),
                            CryptoBlock.salt,
                            sizeof(CryptoBlock.salt),
                            CryptoBlock.kdf_iterations,
                            MasterKey,
                            sizeof(MasterKey)))
                    {
                        OutError = TEXT("Failed to derive online archive key.");
                        return false;
                    }
                    bHasMasterKey = true;
                }
                else
                {
                    if (!v3d_random_bytes(MasterKey, sizeof(MasterKey)))
                    {
                        const FGuid G1 = FGuid::NewGuid();
                        const FGuid G2 = FGuid::NewGuid();
                        FMemory::Memcpy(MasterKey, &G1, 16);
                        FMemory::Memcpy(MasterKey + 16, &G2, 16);
                    }
                    bHasMasterKey = true;
                }
                bWriteSiblingKeyFile = (AuthMethod == V3D_AUTH_KEYFILE);
                if (AuthMethod == V3D_AUTH_ONLINE && CryptoOptions)
                {
                    const FTCHARToUTF8 UrlUtf8(*CryptoOptions->AuthServerUrl.TrimStartAndEnd());
                    const size_t CopyUrl = FMath::Min<size_t>(static_cast<size_t>(UrlUtf8.Length()), sizeof(CryptoBlock.auth_server_url) - 1);
                    if (CopyUrl > 0) FMemory::Memcpy(CryptoBlock.auth_server_url, UrlUtf8.Get(), CopyUrl);
                    const FTCHARToUTF8 KeyIdUtf8(*CryptoOptions->AuthKeyId.TrimStartAndEnd());
                    const size_t CopyId = FMath::Min<size_t>(static_cast<size_t>(KeyIdUtf8.Length()), sizeof(CryptoBlock.key_id) - 1);
                    if (CopyId > 0) FMemory::Memcpy(CryptoBlock.key_id, KeyIdUtf8.Get(), CopyId);
                }
            }

            if (!bHasMasterKey || !v3d_crypto_compute_verifier(MasterKey, PortableBuildId, &CryptoBlock, CryptoBlock.key_verifier))
            {
                OutError = TEXT("Failed to initialize .v3d archive crypto verifier.");
                return false;
            }
            HeaderFlags = v3dx_pack_archive_flags(PermMode, AuthMethod, true, true, ArchiveType);
            CryptoBlockSize = V3D_CRYPTO_BLOCK_BYTES;
        }
        const uint8* PayloadEncKey = (bEncryptPayload && bHasMasterKey) ? MasterKey : nullptr;

        TArray<uint8> HeaderPlaceholder; HeaderPlaceholder.SetNumZeroed(HeaderBytes);
        if (!WriteExact(*Output, HeaderPlaceholder.GetData(), HeaderPlaceholder.Num()))
        {
            OutError = TEXT("Could not reserve the .v3d header");
            return false;
        }

        int64 Offset = HeaderBytes;
        if (bHasCryptoBlock)
        {
            v3d_bytes EncodedCrypto{};
            char ErrBuf[256] = {};
            if (!v3d_encode_crypto_block(&CryptoBlock, &EncodedCrypto, ErrBuf, sizeof(ErrBuf))
                || EncodedCrypto.size != V3D_CRYPTO_BLOCK_BYTES
                || !WriteExact(*Output, EncodedCrypto.data, static_cast<int64>(EncodedCrypto.size)))
            {
                v3d_free_bytes(&EncodedCrypto);
                OutError = ErrBuf[0] ? UTF8_TO_TCHAR(ErrBuf) : TEXT("Could not write the .v3d crypto metadata block");
                return false;
            }
            v3d_free_bytes(&EncodedCrypto);
            Offset += V3D_CRYPTO_BLOCK_BYTES;
        }
        const FString ConfigJson = WorldConfigJson.TrimStartAndEnd().IsEmpty()
            ? FString::Printf(TEXT("{\"WorldName\":\"%s\"}"), *FPaths::GetBaseFilename(ArchivePath))
            : WorldConfigJson;
        FGWorldArchiveRange ConfigRange;
        TArray<uint8> ConfigBytes;
        if (!SerializeJsonMember(ConfigJson, ConfigBytes, OutError)
            || !WriteDatMember(*Output, Offset, TEXT("project.json"), ConfigBytes, ConfigRange, OutError, PayloadEncKey, &BuildId))
        {
            return false;
        }

        TArray<FGWorldArchiveRange> ScriptRanges;
        for (int32 Index = 0; Index < FV3DProjectScripts::ConfigCount; ++Index)
        {
            TArray<uint8> Bytes;
            FGWorldArchiveRange Range;
            if (!SerializeJsonMember(Scripts.Text(Index), Bytes, OutError)
                || Bytes.Num() > v3d::limits::max_script_bytes)
            { if (OutError.IsEmpty()) OutError = TEXT("Script member exceeds 2 MiB"); return false; }
            if (!WriteDatMember(*Output, Offset, FV3DProjectScripts::MemberName(Index), Bytes, Range, OutError, PayloadEncKey, &BuildId)) return false;
            ScriptRanges.Add(MoveTemp(Range));
        }

        TArray<FGWorldArchiveRange> LuaScriptRanges;
        if (Scripts.CompiledLuaScripts.Num() > 0)
        {
            TArray<FString> LuaKeys;
            Scripts.CompiledLuaScripts.GetKeys(LuaKeys);
            LuaKeys.Sort();
            LuaScriptRanges.Reserve(LuaKeys.Num());
            for (const FString& MemberName : LuaKeys)
            {
                const TArray<uint8>* ScriptBytes = Scripts.CompiledLuaScripts.Find(MemberName);
                v3dlua_script_view View{};
                if (!ScriptBytes || !v3dlua_view_script_asset(ScriptBytes->GetData(), ScriptBytes->Num(), &View, nullptr, 0))
                {
                    OutError = FString::Printf(TEXT("Invalid LUAC v1 frame in '%s'."), *MemberName);
                    return false;
                }
                FGWorldArchiveRange Range;
                if (!WriteDatMember(*Output, Offset, MemberName, *ScriptBytes, Range, OutError, PayloadEncKey, &BuildId)) return false;
                LuaScriptRanges.Add(MoveTemp(Range));
            }
        }

        TArray<FGWorldModelRecord> Records;
        Records.Reserve(Sorted.Num());
        for (const FGWorldBuildModel* Model : Sorted)
        {
            if (Cancelled()) { OutError = TEXT("The .v3d build was cancelled"); return false; }
            const int64 CurrentSourceSize = FileManager.FileSize(*Model->Definition.GlbPath);
            const FDateTime CurrentSourceTime = FileManager.GetTimeStamp(*Model->Definition.GlbPath);
            if (CurrentSourceSize != Model->SourceFileSize
                || (Model->SourceTimestamp != FDateTime() && CurrentSourceTime != Model->SourceTimestamp))
            {
                OutError = FString::Printf(TEXT("Source GLB changed after decoding: %s"), *Model->Definition.GlbPath);
                return false;
            }

            FGWorldModelRecord& Record = Records.AddDefaulted_GetRef();
            Record.Definition.AssetType = EAssetDefinitionType::Model;
            Record.Definition.UUID = Model->Definition.UUID;
            Record.Definition.Name = Model->Definition.Name;
            Record.Definition.DisplayName = Model->Definition.DisplayName;
            Record.Definition.ModelType = Model->Definition.ModelType;
            Record.Definition.DynamicType = Model->Definition.DynamicType;
            Record.Definition.ItemType = Model->Definition.ItemType;
            Record.Definition.VehicleType = Model->Definition.VehicleType;
            Record.Definition.GravityField = Model->Definition.GravityField;
            Record.Summary.SourceNodeCount = Model->Metadata.SourceNodeCount;
            Record.Summary.SourceMeshCount = Model->Metadata.SourceMeshCount;
            Record.Summary.SourceMaterialCount = Model->Metadata.SourceMaterialCount;
            Record.Summary.SourceTextureCount = Model->Metadata.SourceTextureCount;
            Record.Summary.Center = Model->Metadata.SceneData.ModelData.Center;
            Record.Summary.Size = Model->Metadata.SceneData.ModelData.Size;

            // Enrich metadata with CSTM custom nodes: v3d.navmesh, v3d.lumencard, v3d.tags
            FGWorldModelMetadata EnrichedMetadata = Model->Metadata;
            {
                const FVector Center = EnrichedMetadata.SceneData.ModelData.Center;
                const FVector HalfExt = EnrichedMetadata.SceneData.ModelData.Size * 0.5;
                const FVector MinPt = Center - HalfExt;
                const FVector MaxPt = Center + HalfExt;

                // 1. V3DRuntime custom node: v3d.navmesh (toggled via BuildOptions.bBuildNavMesh)
                if (!BuildOptions.bBuildNavMesh)
                {
                    EnrichedMetadata.CustomNodes.Remove(FGWorldModelMetadata::CustomNodeKey_NavMesh);
                }
                else if (!EnrichedMetadata.CustomNodes.Contains(FGWorldModelMetadata::CustomNodeKey_NavMesh))
                {
                    V3DRuntimeCustomNodes::FNavMeshInfo Nav;
                    Nav.bWalkable = (Model->Definition.ModelType == EModelDefinitionType::Static);
                    Nav.AreaType = Nav.bWalkable
                        ? V3DRuntimeCustomNodes::ENavMeshAreaType::Default
                        : V3DRuntimeCustomNodes::ENavMeshAreaType::Obstacle;
                    Nav.BoundsMin = v3d::vec3{static_cast<float>(MinPt.X), static_cast<float>(MinPt.Y), static_cast<float>(MinPt.Z)};
                    Nav.BoundsMax = v3d::vec3{static_cast<float>(MaxPt.X), static_cast<float>(MaxPt.Y), static_cast<float>(MaxPt.Z)};
                    TArray<uint8> NavBytes;
                    FString NavErr;
                    if (V3DRuntimeCustomNodes::EncodeNavMeshInfo(Nav, NavBytes, NavErr) && !NavBytes.IsEmpty())
                    {
                        EnrichedMetadata.CustomNodes.Add(FGWorldModelMetadata::CustomNodeKey_NavMesh, MoveTemp(NavBytes));
                    }
                }

                // 2. V3DRuntime custom node: v3d.lumencard (toggled via BuildOptions.bBuildLumenCards)
                if (!BuildOptions.bBuildLumenCards)
                {
                    EnrichedMetadata.CustomNodes.Remove(FGWorldModelMetadata::CustomNodeKey_LumenCard);
                }
                else if (!EnrichedMetadata.CustomNodes.Contains(FGWorldModelMetadata::CustomNodeKey_LumenCard))
                {
                    V3DRuntimeCustomNodes::FLumenCardInfo Lumen;
                    Lumen.MaxCards = 12u;
                    Lumen.BoundsMin = v3d::vec3{static_cast<float>(MinPt.X), static_cast<float>(MinPt.Y), static_cast<float>(MinPt.Z)};
                    Lumen.BoundsMax = v3d::vec3{static_cast<float>(MaxPt.X), static_cast<float>(MaxPt.Y), static_cast<float>(MaxPt.Z)};
                    const v3d::vec3 C{static_cast<float>(Center.X), static_cast<float>(Center.Y), static_cast<float>(Center.Z)};
                    const v3d::vec3 E{
                        FMath::Max(1.0f, static_cast<float>(HalfExt.X)),
                        FMath::Max(1.0f, static_cast<float>(HalfExt.Y)),
                        FMath::Max(1.0f, static_cast<float>(HalfExt.Z))
                    };
                    Lumen.Cards.reserve(6);
                    const v3d::vec3 Normals[6] = {
                        { 1, 0, 0}, {-1, 0, 0},
                        { 0, 1, 0}, { 0,-1, 0},
                        { 0, 0, 1}, { 0, 0,-1}
                    };
                    const v3d::vec3 AxisXs[6] = {
                        { 0, 1, 0}, { 0,-1, 0},
                        {-1, 0, 0}, { 1, 0, 0},
                        { 1, 0, 0}, { 1, 0, 0}
                    };
                    const v3d::vec3 AxisYs[6] = {
                        { 0, 0, 1}, { 0, 0, 1},
                        { 0, 0, 1}, { 0, 0, 1},
                        { 0, 1, 0}, { 0,-1, 0}
                    };
                    for (int32 Face = 0; Face < 6; ++Face)
                    {
                        V3DRuntimeCustomNodes::FLumenCard Card;
                        Card.Center = C;
                        Card.AxisX = AxisXs[Face];
                        Card.AxisY = AxisYs[Face];
                        Card.AxisZ = Normals[Face];
                        Card.Extent = E;
                        Card.DirectionAxis = static_cast<uint8>(Face);
                        Card.Flags = 1u;
                        Lumen.Cards.push_back(Card);
                    }
                    TArray<uint8> LumenBytes;
                    FString LumenErr;
                    if (V3DRuntimeCustomNodes::EncodeLumenCardInfo(Lumen, LumenBytes, LumenErr) && !LumenBytes.IsEmpty())
                    {
                        EnrichedMetadata.CustomNodes.Add(FGWorldModelMetadata::CustomNodeKey_LumenCard, MoveTemp(LumenBytes));
                    }
                }

                // 3. V3DRuntime custom node: v3d.tags (Global Tags: model, mesh, material)
                if (!EnrichedMetadata.CustomNodes.Contains(FGWorldModelMetadata::CustomNodeKey_Tags))
                {
                    std::vector<V3DRuntimeCustomNodes::FTagEntry> TagEntries;
                    for (const FString& T : Model->Definition.GlobalTags)
                    {
                        V3DRuntimeCustomNodes::FTagEntry E;
                        E.TargetKind = V3DRuntimeCustomNodes::ETagTargetKind::Model;
                        E.TargetName = ToPortable(Model->Definition.Name);
                        E.Tag = ToPortable(T);
                        TagEntries.push_back(std::move(E));
                    }
                    for (const auto& Pair : Model->Definition.MeshDataTags)
                    {
                        for (const FString& T : Pair.Value)
                        {
                            V3DRuntimeCustomNodes::FTagEntry E;
                            E.TargetKind = V3DRuntimeCustomNodes::ETagTargetKind::Mesh;
                            E.TargetName = ToPortable(Pair.Key);
                            E.Tag = ToPortable(T);
                            TagEntries.push_back(std::move(E));
                        }
                    }
                    for (const auto& Pair : Model->Definition.Materials)
                    {
                        for (const FString& T : Pair.Value.Tags)
                        {
                            V3DRuntimeCustomNodes::FTagEntry E;
                            E.TargetKind = V3DRuntimeCustomNodes::ETagTargetKind::Material;
                            E.TargetName = ToPortable(Pair.Key);
                            E.Tag = ToPortable(T);
                            TagEntries.push_back(std::move(E));
                        }
                    }
                    if (!TagEntries.empty())
                    {
                        TArray<uint8> TagBytes;
                        FString TagErr;
                        if (V3DRuntimeCustomNodes::EncodeTagTable(TagEntries, TagBytes, TagErr) && !TagBytes.IsEmpty())
                        {
                            EnrichedMetadata.CustomNodes.Add(FGWorldModelMetadata::CustomNodeKey_Tags, MoveTemp(TagBytes));
                        }
                    }
                }

                // Pre-bake 1024-unit grid quadtree spatial index into .v3dx metadata custom nodes.
                if (!EnrichedMetadata.SceneData.NodeMap.IsEmpty()
                    && !EnrichedMetadata.CustomNodes.Contains(FGWorldModelMetadata::CustomNodeKey_QuadtreeGrid))
                {
                    TArray<v3d_str_instance_entry> TempInsts;
                    TempInsts.SetNumZeroed(EnrichedMetadata.SceneData.NodeMap.Num());
                    int32 InstIdx = 0;
                    for (const TPair<FName, FModelNodeData>& InstPair : EnrichedMetadata.SceneData.NodeMap)
                    {
                        const FVector Loc = InstPair.Value.Transform.GetLocation();
                        TempInsts[InstIdx].value.world_transform.translation.x = static_cast<float>(Loc.X);
                        TempInsts[InstIdx].value.world_transform.translation.y = static_cast<float>(Loc.Y);
                        TempInsts[InstIdx].value.world_transform.translation.z = static_cast<float>(Loc.Z);
                        TempInsts[InstIdx].value.always_loaded = InstPair.Value.bAlwaysLoaded;
                        ++InstIdx;
                    }
                    v3d_model_metadata TempMeta{};
                    TempMeta.instances = TempInsts.GetData();
                    TempMeta.instance_count = static_cast<size_t>(TempInsts.Num());

                    v3dx_quadtree_grid Grid{};
                    char QtErr[256] = {};
                    if (v3dx_build_quadtree_grid_from_metadata(
                            &TempMeta, 1024.0f * 100.0f, 8u, &Grid, QtErr, sizeof(QtErr)))
                    {
                        v3d_bytes QtBytes{};
                        if (v3dx_encode_quadtree_grid(&Grid, &QtBytes, QtErr, sizeof(QtErr)) && QtBytes.data && QtBytes.size > 0)
                        {
                            TArray<uint8> Payload;
                            Payload.Append(QtBytes.data, static_cast<int32>(QtBytes.size));
                            EnrichedMetadata.CustomNodes.Add(FGWorldModelMetadata::CustomNodeKey_QuadtreeGrid, MoveTemp(Payload));
                        }
                        v3d_free_bytes(&QtBytes);
                        v3dx_free_quadtree_grid(&Grid);
                    }
                }
            }

            const FString Prefix = FString::Printf(TEXT("models/%s/"),
                *Model->Definition.UUID.ToString(EGuidFormats::Digits));
            TArray<uint8> Bytes;
            if (!SerializeDefinitionData(Model->Definition, Model->DefinitionJson, Bytes, OutError)
                || !WriteDatMember(*Output, Offset, Prefix + TEXT("definition.dat"), Bytes,
                    Record.DefinitionRange, OutError, PayloadEncKey, &BuildId)
                || !SerializeMetadataData(EnrichedMetadata, Record.Summary, Bytes, OutError)
                || !WriteDatMember(*Output, Offset, Prefix + TEXT("metadata.dat"), Bytes,
                    Record.MetadataRange, OutError, PayloadEncKey, &BuildId))
            {
                return false;
            }

            FGWorldModelManifest Manifest;
            for (const FGWorldBakedMesh& Mesh : Model->BakedData.Meshes)
            {
                FGWorldArchiveRange Range;
                const FString Name = Prefix + FString::Printf(TEXT("meshes/%d.dat"), Mesh.MeshIndex);
                if (!WorldArchiveCodec::SerializeMesh(Mesh, Bytes, OutError)
                    || !WriteDatMember(*Output, Offset, Name, Bytes, Range, OutError, PayloadEncKey, &BuildId)) return false;
                Manifest.MeshRanges.Add(Mesh.MeshIndex, MoveTemp(Range));
                Manifest.MeshNames.Add(Mesh.MeshIndex, Mesh.Name);
            }
            for (const FGWorldBakedSkin& Skin : Model->BakedData.Skins)
            {
                FGWorldArchiveRange Range;
                const FString Name = Prefix + FString::Printf(TEXT("skins/%d.dat"), Skin.SkinIndex);
                if (!WorldArchiveCodec::SerializeSkin(Skin, Bytes, OutError)
                    || !WriteDatMember(*Output, Offset, Name, Bytes, Range, OutError, PayloadEncKey, &BuildId)) return false;
                Manifest.SkinRanges.Add(Skin.SkinIndex, MoveTemp(Range));
            }
            for (const FGWorldBakedMaterial& Material : Model->BakedData.Materials)
            {
                FGWorldArchiveRange Range;
                const FString Name = Prefix + FString::Printf(TEXT("materials/%d.dat"), Material.MaterialId);
                if (!WorldArchiveCodec::SerializeMaterial(Material, Bytes, OutError)
                    || !WriteDatMember(*Output, Offset, Name, Bytes, Range, OutError, PayloadEncKey, &BuildId)) return false;
                Manifest.MaterialRanges.Add(Material.MaterialId, MoveTemp(Range));
            }
            for (const FGWorldBakedTexture& Texture : Model->BakedData.Textures)
            {
                // Each TEXR stores its slot ID, name, sampler and alternate mip chain.
                const FString Name = Prefix + FString::Printf(TEXT("textures/%d.dat"), Texture.TextureId);
                FGWorldArchiveRange Range;
                if (!WorldArchiveCodec::SerializeTexture(Texture, Bytes, OutError)
                    || !WriteDatMember(*Output, Offset, Name, Bytes, Range, OutError, PayloadEncKey, &BuildId)) return false;
                Manifest.TextureRanges.Add(Texture.TextureId, MoveTemp(Range));
            }
            for (const v3d::animation& Clip : Model->BakedData.Animations)
            {
                if (Cancelled()) { OutError = TEXT("The .v3d build was cancelled"); return false; }
                v3d::bytes Encoded; std::string Detail;
                if (!v3d::encode(Clip, Encoded, Detail)) { OutError = UTF8_TO_TCHAR(Detail.c_str()); return false; }
                Bytes.Reset(); Bytes.Append(Encoded.data(), static_cast<int32>(Encoded.size()));
                FGWorldArchiveRange Range;
                const FString Name = Prefix + FString::Printf(TEXT("animations/%d.dat"), Clip.animation_id);
                if (!WriteDatMember(*Output, Offset, Name, Bytes, Range, OutError, PayloadEncKey, &BuildId)) return false;
                Manifest.AnimationRanges.Add(Clip.animation_id, MoveTemp(Range));
            }
            if (!Manifest.IsSane(Record.Summary, &OutError)
                || !WorldArchiveCodec::SerializeManifest(Manifest, Bytes, OutError)
                || !WriteDatMember(*Output, Offset, Prefix + TEXT("manifest.dat"), Bytes,
                    Record.ManifestRange, OutError, PayloadEncKey, &BuildId)) return false;

            uint64 MeshBytes = 0, TextureBytes = 0, TextureMipCount = 0;
            for (const auto& Pair : Manifest.MeshRanges) MeshBytes += Pair.Value.StoredSize;
            for (const auto& Pair : Manifest.TextureRanges) TextureBytes += Pair.Value.StoredSize;
            for (const auto& Texture : Model->BakedData.Textures) TextureMipCount += Texture.Mips.Num();
            UE_LOG(LogTemp, Display, TEXT("[V3DBuild.Layout] Model=%s Meshes=%d Textures=%d Mips=%llu MeshBytes=%llu TextureBytes=%llu Codec=Stored"),
                *Model->Definition.Name, Manifest.MeshRanges.Num(), Manifest.TextureRanges.Num(),
                static_cast<unsigned long long>(TextureMipCount), static_cast<unsigned long long>(MeshBytes),
                static_cast<unsigned long long>(TextureBytes));

            // Catch an editor save that happened while this model's members were being written.
            if (FileManager.FileSize(*Model->Definition.GlbPath) != Model->SourceFileSize
                || (Model->SourceTimestamp != FDateTime()
                    && FileManager.GetTimeStamp(*Model->Definition.GlbPath) != Model->SourceTimestamp))
            {
                OutError = FString::Printf(TEXT("Source GLB changed during archive construction: %s"),
                    *Model->Definition.GlbPath);
                return false;
            }
        }

        TArray<FGWorldSoundRecord> SoundRecords;
        SoundRecords.Reserve(SortedSounds.Num());
        for (const FGWorldBuildSound* Sound : SortedSounds)
        {
            if (Cancelled()) { OutError = TEXT("The .v3d build was cancelled"); return false; }
            const int64 CurrentSourceSize = FileManager.FileSize(*Sound->Definition.WavPath);
            const FDateTime CurrentSourceTime = FileManager.GetTimeStamp(*Sound->Definition.WavPath);
            if (CurrentSourceSize != Sound->SourceFileSize
                || (Sound->SourceTimestamp != FDateTime() && CurrentSourceTime != Sound->SourceTimestamp))
            {
                OutError = FString::Printf(TEXT("Source WAV changed after build descriptor capture: %s"), *Sound->Definition.WavPath);
                return false;
            }

            FGWorldSoundRecord& Record = SoundRecords.AddDefaulted_GetRef();
            Record.Definition.AssetType = EAssetDefinitionType::Sound;
            Record.Definition.UUID = Sound->Definition.UUID;
            Record.Definition.Name = Sound->Definition.Name;
            Record.Definition.DisplayName = Sound->Definition.DisplayName;
            const FString Prefix = FString::Printf(TEXT("sounds/%s/"),
                *Sound->Definition.UUID.ToString(EGuidFormats::Digits));
            TArray<uint8> DefinitionBytes;

            // Stream the WAV directly into the archive. Peak build memory is now bounded by the
            // 4 MiB transfer buffer instead of the largest Sound file (up to MaxSoundBytes).
            if (!SerializeJsonMember(Sound->DefinitionJson, DefinitionBytes, OutError)
                || !WriteDatMember(*Output, Offset, Prefix + TEXT("definition.json"), DefinitionBytes,
                    Record.DefinitionRange, OutError, PayloadEncKey, &BuildId)
                || !WriteStoredFileMember(*Output, Offset, Prefix + TEXT("audio.wav"),
                    Sound->Definition.WavPath, Sound->SourceFileSize, Record.WaveRange, OutError, PayloadEncKey, &BuildId))
            {
                return false;
            }
            if (FileManager.FileSize(*Sound->Definition.WavPath) != Sound->SourceFileSize
                || (Sound->SourceTimestamp != FDateTime()
                    && FileManager.GetTimeStamp(*Sound->Definition.WavPath) != Sound->SourceTimestamp))
            {
                OutError = FString::Printf(TEXT("Source WAV changed during archive construction: %s"),
                    *Sound->Definition.WavPath);
                return false;
            }
        }

        if (!WritePadding(*Output, Offset))
        { OutError = TEXT("Could not align the .v3d directory"); return false; }
        const uint64 DirectoryOffset = static_cast<uint64>(Offset);
        TArray<uint8> Directory;
        if (!SerializeDirectory(ConfigRange, ScriptRanges, LuaScriptRanges, Records, SoundRecords, ArchiveType, Directory, OutError))
        { if (OutError.IsEmpty()) OutError = TEXT("Could not serialize the .v3d directory"); return false; }
        const uint32 PlainDirectoryCrc = FCrc::MemCrc32(Directory.GetData(), Directory.Num());
        TArray<uint8> StoredDirectory;
        if (PayloadEncKey)
        {
            v3d_bytes EncDir{};
            char ErrBuf[256] = {};
            if (!v3d_crypto_encrypt_member(
                    PayloadEncKey,
                    PortableBuildId,
                    DirectoryOffset,
                    PlainDirectoryCrc,
                    Directory.GetData(),
                    static_cast<size_t>(Directory.Num()),
                    &EncDir,
                    ErrBuf,
                    sizeof(ErrBuf)))
            {
                v3d_free_bytes(&EncDir);
                OutError = ErrBuf[0] ? UTF8_TO_TCHAR(ErrBuf) : TEXT("Could not encrypt the .v3d directory");
                return false;
            }
            StoredDirectory.SetNumUninitialized(static_cast<int32>(EncDir.size));
            if (EncDir.size > 0) FMemory::Memcpy(StoredDirectory.GetData(), EncDir.data, EncDir.size);
            v3d_free_bytes(&EncDir);
        }
        else
        {
            StoredDirectory = MoveTemp(Directory);
        }
        if (Offset > MaxArchiveBytes - StoredDirectory.Num()
            || !WriteExact(*Output, StoredDirectory.GetData(), StoredDirectory.Num()))
        { if (OutError.IsEmpty()) OutError = TEXT("Could not write the .v3d directory"); return false; }

        const TArray<uint8> Header = BuildHeader(DirectoryOffset, StoredDirectory.Num(),
            PlainDirectoryCrc, Records.Num(), SoundRecords.Num(), BuildId, HeaderFlags, CryptoBlockSize);
        if (Header.Num() != HeaderBytes || !Output->Seek(0)
            || !WriteExact(*Output, Header.GetData(), Header.Num()) || !Output->Flush(true))
        { OutError = TEXT("Could not flush the .v3d transaction"); return false; }
        Output.Reset();

        TArray<uint8> VerifyKey;
        if (PayloadEncKey)
        {
            VerifyKey.Append(PayloadEncKey, V3D_CRYPTO_KEY_BYTES);
        }
        ON_SCOPE_EXIT
        {
            if (VerifyKey.Num() > 0) v3d_secure_zero(VerifyKey.GetData(), static_cast<size_t>(VerifyKey.Num()));
        };

        FString VerifyError;
        TSharedPtr<FGWorldArchiveReader, ESPMode::ThreadSafe> Verification =
            FGWorldArchiveReader::Open(TemporaryPath, VerifyError, PayloadEncKey ? &VerifyKey : nullptr);
        if (!Verification.IsValid())
        { OutError = FString::Printf(TEXT("Temporary .v3d verification failed: %s"), *VerifyError); return false; }
        const int64 TemporaryFileSize = FileManager.FileSize(*TemporaryPath);
        TUniquePtr<IFileHandle> VerificationHandle(PlatformFile.OpenRead(*TemporaryPath));
        if (!VerificationHandle.IsValid() || VerificationHandle->Size() != TemporaryFileSize)
        {
            OutError = TEXT("Temporary .v3d could not be reopened for payload verification");
            return false;
        }
        {
            FV3DProjectScripts VerifiedScripts;
            if (!Verification->ReadProjectScripts(VerifiedScripts, VerifyError))
            { OutError = TEXT("Temporary archive scripts failed verification: ") + VerifyError; return false; }
            for (int32 Index = 0; Index < FV3DProjectScripts::ConfigCount; ++Index)
                if (VerifiedScripts.Text(Index) != Scripts.Text(Index))
                { OutError = TEXT("Temporary archive script content mismatch"); return false; }
            FString VerifiedConfig;
            if (!Verification->ReadWorldConfig(VerifiedConfig, VerifyError) || VerifiedConfig != ConfigJson)
            {
                OutError = FString::Printf(TEXT("project.json verification failed: %s"), *VerifyError);
                return false;
            }
        }
        for (const FGWorldModelRecord& Record : Records)
        {
            if (Cancelled())
            {
                OutError = TEXT("The .v3d build was cancelled during verification");
                return false;
            }

            // Root members are payloads too. Open() deliberately validates only the fixed header
            // and compact directory, so publication must explicitly range-read their flushed bytes
            // before claiming that the temporary archive is complete.
            {
                TMap<FString, FString> VerifiedBones;
                FString VerifiedDefinitionJson;
                if (!Verification->ReadModelDefinition(
                        Record.Definition.UUID,
                        VerifiedBones,
                        VerifiedDefinitionJson,
                        VerifyError))
                {
                    OutError = FString::Printf(
                        TEXT("definition.dat verification failed: %s"), *VerifyError);
                    return false;
                }
            }
            {
                FGWorldModelMetadata VerifiedMetadata;
                if (!Verification->ReadModelMetadata(
                        Record.Definition.UUID,
                        VerifiedMetadata,
                        VerifyError))
                {
                    OutError = FString::Printf(
                        TEXT("metadata.dat verification failed: %s"), *VerifyError);
                    return false;
                }
            }

            FGWorldModelManifest Manifest;
            if (!Verification->ReadModelManifest(Record.Definition.UUID, Manifest, VerifyError))
            { OutError = FString::Printf(TEXT("Manifest verification failed: %s"), *VerifyError); return false; }

            // Verify every payload from the bytes actually flushed to disk. Only one member is
            // decompressed at a time, avoiding a second full-model copy during publication.
            TArray<uint8> VerifiedBytes;
            for (const TPair<int32, FGWorldArchiveRange>& Pair : Manifest.MeshRanges)
            {
                if (Cancelled()) { OutError = TEXT("The .v3d build was cancelled during verification"); return false; }
                FGWorldBakedMesh Mesh;
                if (!ReadChecksummedRange(*VerificationHandle, TemporaryFileSize, DirectoryOffset,
                        Pair.Value, FGWorldArchive::MaxDatMemberBytes, VerifiedBytes, VerifyError, PayloadEncKey, &BuildId)
                    || !WorldArchiveCodec::DeserializeMesh(VerifiedBytes, Mesh, VerifyError)
                    || Mesh.MeshIndex != Pair.Key)
                {
                    OutError = FString::Printf(TEXT("mesh.dat verification failed: %s"), *VerifyError);
                    return false;
                }
                VerifiedBytes.Empty();
                for (const FGWorldBakedPrimitive& Primitive : Mesh.Primitives)
                {
                    if (Primitive.MaterialId != INDEX_NONE
                        && !Manifest.MaterialRanges.Contains(Primitive.MaterialId))
                    {
                        OutError = TEXT("mesh.dat verification found a missing material reference");
                        return false;
                    }
                }
            }
            for (const TPair<int32, FGWorldArchiveRange>& Pair : Manifest.MaterialRanges)
            {
                FGWorldBakedMaterial Material;
                if (!ReadChecksummedRange(*VerificationHandle, TemporaryFileSize, DirectoryOffset,
                        Pair.Value, FGWorldArchive::MaxDatMemberBytes, VerifiedBytes, VerifyError, PayloadEncKey, &BuildId)
                    || !WorldArchiveCodec::DeserializeMaterial(VerifiedBytes, Material, VerifyError)
                    || Material.MaterialId != Pair.Key)
                {
                    OutError = FString::Printf(TEXT("material.dat verification failed: %s"), *VerifyError);
                    return false;
                }
                VerifiedBytes.Empty();
                for (const FGWorldBakedTextureParameter& Parameter : Material.Textures)
                {
                    if (Parameter.TextureId != INDEX_NONE
                        && !Manifest.TextureRanges.Contains(Parameter.TextureId))
                    {
                        OutError = TEXT("material.dat verification found a missing texture reference");
                        return false;
                    }
                }
            }
            for (const TPair<int32, FGWorldArchiveRange>& Pair : Manifest.TextureRanges)
            {
                FGWorldBakedTexture Texture;
                if (!ReadChecksummedRange(*VerificationHandle, TemporaryFileSize, DirectoryOffset,
                        Pair.Value, FGWorldArchive::MaxDatMemberBytes, VerifiedBytes, VerifyError, PayloadEncKey, &BuildId)
                    || !WorldArchiveCodec::DeserializeTexture(VerifiedBytes, Texture, VerifyError)
                    || Texture.TextureId != Pair.Key)
                {
                    OutError = FString::Printf(TEXT("texture.dat verification failed: %s"), *VerifyError);
                    return false;
                }
                VerifiedBytes.Empty();
            }
            for (const auto& Pair : Manifest.AnimationRanges)
            {
                v3d::animation Clip;
                if (!Verification->ReadAnimationRange(Pair.Value, Clip, VerifyError)
                    || Clip.animation_id != Pair.Key || !Manifest.SkinRanges.Contains(Clip.skin_index))
                { OutError = TEXT("animation.dat verification failed: ") + VerifyError; return false; }
            }
            for (const TPair<int32, FGWorldArchiveRange>& Pair : Manifest.SkinRanges)
            {
                FGWorldBakedSkin Skin;
                if (!ReadChecksummedRange(*VerificationHandle, TemporaryFileSize, DirectoryOffset,
                        Pair.Value, FGWorldArchive::MaxDatMemberBytes, VerifiedBytes, VerifyError, PayloadEncKey, &BuildId)
                    || !WorldArchiveCodec::DeserializeSkin(VerifiedBytes, Skin, VerifyError)
                    || Skin.SkinIndex != Pair.Key)
                {
                    OutError = FString::Printf(TEXT("skin.dat verification failed: %s"), *VerifyError);
                    return false;
                }
                VerifiedBytes.Empty();
            }
        }
        for (const FGWorldSoundRecord& Record : SoundRecords)
        {
            if (Cancelled()) { OutError = TEXT("The .v3d build was cancelled during sound verification"); return false; }
            FString VerifiedJson;
            bool bWaveVerified = false;
            if (PayloadEncKey)
            {
                TArray<uint8> DecryptedWave;
                bWaveVerified = Verification->ReadSoundWave(Record.Definition.UUID, DecryptedWave, VerifyError);
            }
            else
            {
                bWaveVerified = VerifyStoredWaveRangeStreaming(
                    *VerificationHandle, TemporaryFileSize, DirectoryOffset, Record.WaveRange, VerifyError);
            }
            if (!Verification->ReadSoundDefinition(Record.Definition.UUID, VerifiedJson, VerifyError)
                || VerifiedJson.IsEmpty()
                || !bWaveVerified)
            {
                OutError = FString::Printf(TEXT("Sound verification failed: %s"), *VerifyError);
                return false;
            }
        }
        VerificationHandle.Reset();
        Verification.Reset();

        // A model written early in a large world may be edited while later models are being
        // serialized and verified. Recheck the complete source snapshot at the publication
        // boundary so a successful build always describes one stable authoring generation.
        for (const FGWorldBuildModel* Model : Sorted)
        {
            if (Cancelled())
            {
                OutError = TEXT("The .v3d build was cancelled before publication");
                return false;
            }
            if (!Model
                || FileManager.FileSize(*Model->Definition.GlbPath) != Model->SourceFileSize
                || (Model->SourceTimestamp != FDateTime()
                    && FileManager.GetTimeStamp(*Model->Definition.GlbPath)
                        != Model->SourceTimestamp))
            {
                OutError = FString::Printf(
                    TEXT("Source GLB changed before archive publication: %s"),
                    Model ? *Model->Definition.GlbPath : TEXT("<null>"));
                return false;
            }
        }
        for (const FGWorldBuildSound* Sound : SortedSounds)
        {
            if (!Sound || FileManager.FileSize(*Sound->Definition.WavPath) != Sound->SourceFileSize
                || (Sound->SourceTimestamp != FDateTime()
                    && FileManager.GetTimeStamp(*Sound->Definition.WavPath) != Sound->SourceTimestamp))
            {
                OutError = FString::Printf(TEXT("Source WAV changed before archive publication: %s"),
                    Sound ? *Sound->Definition.WavPath : TEXT("<null>"));
                return false;
            }
        }

        if (Cancelled()) { OutError = TEXT("The .v3d build was cancelled before publication"); return false; }
        // The temporary archive was already flushed, closed and fully decoded above.
        // Use same-directory platform moves so a failed rename cannot silently turn
        // into a copy/delete. A deterministic journal also survives process termination.
        FScopeLock PublishGuard(&PublicationLock);
        const FString BackupPath = ArchivePath + PublicationJournalSuffix;
        const bool bHadPrevious = PlatformFile.FileExists(*ArchivePath);
        if (bHadPrevious)
        {
            if (PlatformFile.FileExists(*BackupPath) && !PlatformFile.DeleteFile(*BackupPath))
            {
                OutError = TEXT("Cannot clear the previous .v3d publication journal");
                return false;
            }
            if (!PlatformFile.MoveFile(*BackupPath, *ArchivePath))
            {
                OutError = TEXT("Could not preserve the previous .v3d before publication");
                return false;
            }
        }
        if (!PlatformFile.MoveFile(*ArchivePath, *TemporaryPath))
        {
            if (PlatformFile.FileExists(*BackupPath) && !PlatformFile.FileExists(*ArchivePath))
                PlatformFile.MoveFile(*ArchivePath, *BackupPath);
            OutError = TEXT("Could not publish the verified .v3d file");
            return false;
        }
        bPublished = true;
        if (PlatformFile.FileExists(*BackupPath)) PlatformFile.DeleteFile(*BackupPath);
        if (bWriteSiblingKeyFile && bHasMasterKey)
        {
            v3d_keyfile KeyFile{};
            KeyFile.version = V3D_KEYFILE_VERSION;
            KeyFile.build_id = PortableBuildId;
            KeyFile.permission_mode = static_cast<uint8>(PermMode);
            FMemory::Memcpy(KeyFile.master_key, MasterKey, V3D_CRYPTO_KEY_BYTES);
            const FString SiblingKeyPath = FGWorldArchive::MakeSiblingKeyFilePath(ArchivePath);
            const FTCHARToUTF8 KeyPathUtf8(*SiblingKeyPath);
            char KeyErr[256] = {};
            if (!v3d_keyfile_save_file(KeyPathUtf8.Get(), &KeyFile, KeyErr, sizeof(KeyErr)))
            {
                UE_LOG(LogTemp, Warning, TEXT("[V3DBuild] Published archive but failed to write sibling .v3k key file (%s): %s"), *SiblingKeyPath, UTF8_TO_TCHAR(KeyErr));
            }
            v3d_secure_zero(&KeyFile, sizeof(KeyFile));
        }
        OutArchivePath = ArchivePath;
        return true;
    }
}

bool FGWorldModelSummary::IsSane(FString* OutError) const
{
    using namespace GWorldArchivePrivate;
    const auto Fail = [OutError](const TCHAR* Message)
    {
        if (OutError) *OutError = Message;
        return false;
    };

    if (SourceNodeCount < 0 || SourceNodeCount > MaxNodesPerModel
        || SourceMeshCount < 0 || SourceMeshCount > MaxMeshesPerModel
        || SourceMaterialCount < 0 || SourceMaterialCount > MaxMeshesPerModel
        || SourceTextureCount < 0 || SourceTextureCount > MaxMeshesPerModel)
    {
        return Fail(TEXT("source object counts are outside their safety limits"));
    }
    if (!FV3DRuntimeSafety::IsFiniteVector(Center) || !FV3DRuntimeSafety::IsFiniteVector(Size) || Size.GetMin() < 0.0)
    {
        return Fail(TEXT("model bounds are invalid"));
    }
    return true;
}

bool FGWorldModelMetadata::IsSane(FString* OutError) const
{
    using namespace GWorldArchivePrivate;
    FGWorldModelSummary Summary;
    Summary.SourceNodeCount = SourceNodeCount;
    Summary.SourceMeshCount = SourceMeshCount;
    Summary.SourceMaterialCount = SourceMaterialCount;
    Summary.SourceTextureCount = SourceTextureCount;
    Summary.Center = SceneData.ModelData.Center;
    Summary.Size = SceneData.ModelData.Size;
    if (!Summary.IsSane(OutError)) return false;

    const auto Fail = [OutError](const TCHAR* Message)
    {
        if (OutError) *OutError = Message;
        return false;
    };
    if (NodeTransforms.Num() != SourceNodeCount
        || SceneData.NodeMap.Num() > MaxNodesPerModel || SceneData.WaterNodeMap.Num() > MaxNodesPerModel
        || SceneData.MeshMap.Num() > MaxMeshesPerModel || SceneData.ModelData.MeshData.Num() > MaxMeshesPerModel)
    {
        return Fail(TEXT("model metadata collection counts are invalid"));
    }

    // NodeIndex is the stable identity because glTF names may be empty or duplicated. Validate the
    // complete graph with a compact bit array and reject dangling parent/mesh references before it
    // can be consumed by gameplay code.
    TBitArray<> SeenNodeIndices(false, SourceNodeCount);
    TArray<int32> ParentByNode;
    ParentByNode.Init(INDEX_NONE, SourceNodeCount);
    for (const FGWorldNodeTransform& Node : NodeTransforms)
    {
        if (Node.NodeIndex < 0 || Node.NodeIndex >= SourceNodeCount
            || SeenNodeIndices[Node.NodeIndex]
            || (Node.ParentIndex != INDEX_NONE
                && (Node.ParentIndex < 0 || Node.ParentIndex >= SourceNodeCount
                    || Node.ParentIndex == Node.NodeIndex))
            || (Node.MeshIndex != INDEX_NONE
                && (Node.MeshIndex < 0 || Node.MeshIndex >= SourceMeshCount))
            || Node.SkinIndex < INDEX_NONE
            || !FV3DRuntimeSafety::IsFiniteTransform(Node.LocalTransform))
        {
            return Fail(TEXT("the complete glTF node-transform table is invalid"));
        }
        SeenNodeIndices[Node.NodeIndex] = true;
        ParentByNode[Node.NodeIndex] = Node.ParentIndex;
    }

    // Parent bounds alone do not rule out A->B->A. A three-state walk rejects every cycle in O(N)
    // without recursion, so a malicious hierarchy cannot overflow the stack of later consumers.
    TArray<uint8> VisitState;
    VisitState.Init(0, SourceNodeCount); // 0=unseen, 1=current chain, 2=finished.
    for (int32 StartNode = 0; StartNode < SourceNodeCount; ++StartNode)
    {
        int32 NodeIndex = StartNode;
        while (NodeIndex != INDEX_NONE && VisitState[NodeIndex] == 0)
        {
            VisitState[NodeIndex] = 1;
            NodeIndex = ParentByNode[NodeIndex];
        }
        if (NodeIndex != INDEX_NONE && VisitState[NodeIndex] == 1)
        {
            return Fail(TEXT("the complete glTF node-transform table contains a parent cycle"));
        }

        NodeIndex = StartNode;
        while (NodeIndex != INDEX_NONE && VisitState[NodeIndex] == 1)
        {
            VisitState[NodeIndex] = 2;
            NodeIndex = ParentByNode[NodeIndex];
        }
    }
    // Multiple differently-named glTF nodes (e.g. Wheel_FL/FR/RL/RR) can legitimately share one glTF mesh index,
    // so MeshMap (keyed by node family name) is bounded by Max(SourceMeshCount, SourceNodeCount).
    if (static_cast<int64>(SceneData.NodeMap.Num()) + SceneData.WaterNodeMap.Num() > SourceNodeCount
        || SceneData.MeshMap.Num() > FMath::Max(SourceMeshCount, SourceNodeCount))
    {
        return Fail(TEXT("baked metadata refers to more nodes or meshes than the source GLB"));
    }
    for (const TPair<FName, FModelNodeData>& Pair : SceneData.NodeMap)
    {
        const FModelMeshData* Mesh = SceneData.MeshMap.Find(Pair.Value.MeshName);
        if (Pair.Key.IsNone() || Pair.Value.MeshName.IsNone()
            || !FV3DRuntimeSafety::IsFiniteTransform(Pair.Value.Transform) || !Mesh)
        {
            return Fail(TEXT("a model node has an invalid name, mesh key or transform"));
        }

        if (Pair.Value.FineChunk.X < 0 || Pair.Value.FineChunk.X >= FinePerCoarse
            || Pair.Value.FineChunk.Y < 0 || Pair.Value.FineChunk.Y >= FinePerCoarse
            || Pair.Value.FineChunk.Z < 0 || Pair.Value.FineChunk.Z >= FinePerCoarse)
        {
            return Fail(TEXT("a model node has an invalid 512 m fine-chunk coordinate"));
        }

        const FBox TransformedMeshBounds =
            FBox(-Mesh->Extent.GetAbs(), Mesh->Extent.GetAbs()).TransformBy(Pair.Value.Transform);
        const FVector EffectiveSize = TransformedMeshBounds.IsValid
            ? TransformedMeshBounds.GetSize().GetAbs()
            : FVector::ZeroVector;
        if (!TransformedMeshBounds.IsValid || !FV3DRuntimeSafety::IsFiniteVector(EffectiveSize))
            return Fail(TEXT("a model node has a non-finite transformed mesh size"));

        if (!Pair.Value.bAlwaysLoaded)
        {
            FIntVector ExpectedCoarse = FIntVector::ZeroValue;
            FIntVector ExpectedFine = FIntVector::ZeroValue;
            if (EffectiveSize.GetMax() > CoarseChunkCm
                || !TryComputeSpatialChunk(
                    Pair.Value.Transform.GetLocation(), ExpectedCoarse, ExpectedFine)
                || Pair.Value.CoarseChunk != ExpectedCoarse
                || Pair.Value.FineChunk != ExpectedFine)
            {
                return Fail(TEXT("a streamed model node has inconsistent hierarchical chunk metadata"));
            }
        }
    }
    for (const TPair<FName, FWaterStreamNodeData>& Pair : SceneData.WaterNodeMap)
    {
        if (Pair.Key.IsNone() || !FV3DRuntimeSafety::IsFiniteTransform(Pair.Value.Transform)
            || !FMath::IsFinite(Pair.Value.StreamRadius) || Pair.Value.StreamRadius <= 0.0f)
            return Fail(TEXT("a water node has an invalid name, transform or radius"));
    }
    for (const TPair<FName, FModelMeshData>& Pair : SceneData.MeshMap)
    {
        const auto IsValidLod = [this](const int32 Index)
        {
            return Index == INDEX_NONE || (Index >= 0 && Index < SourceMeshCount);
        };
        const bool bHasLod = Pair.Value.LOD0 != INDEX_NONE || Pair.Value.LOD1 != INDEX_NONE
            || Pair.Value.LOD2 != INDEX_NONE || Pair.Value.LOD3 != INDEX_NONE;
        if (Pair.Key.IsNone() || !FV3DRuntimeSafety::IsFiniteVector(Pair.Value.Extent) || !FV3DRuntimeSafety::IsFiniteVector(Pair.Value.Size)
            || Pair.Value.Extent.GetMin() < 0.0 || Pair.Value.Size.GetMin() < 0.0
            || !bHasLod || !IsValidLod(Pair.Value.LOD0) || !IsValidLod(Pair.Value.LOD1)
            || !IsValidLod(Pair.Value.LOD2) || !IsValidLod(Pair.Value.LOD3)
            || !IsSaneMeshSettings(Pair.Value.Data))
            return Fail(TEXT("a mesh row has an invalid key or size"));
    }
    for (const TPair<FName, FMeshData>& Pair : SceneData.ModelData.MeshData)
    {
        if (Pair.Key.IsNone() || !IsSaneMeshSettings(Pair.Value))
            return Fail(TEXT("a model mesh setting row is invalid"));
    }
    return true;
}

bool FGWorldModelManifest::IsSane(
    const FGWorldModelSummary& Summary,
    FString* OutError) const
{
    const auto Fail = [OutError](const TCHAR* Message)
    {
        if (OutError) *OutError = Message;
        return false;
    };
    if (!Summary.IsSane(OutError)
        || MeshRanges.Num() != Summary.SourceMeshCount
        || MaterialRanges.Num() != Summary.SourceMaterialCount
        || TextureRanges.Num() != Summary.SourceTextureCount
        || MeshNames.Num() != MeshRanges.Num()
        || SkinRanges.Num() > GWorldArchivePrivate::MaxBonesPerModel
        || AnimationRanges.Num() > static_cast<int32>(v3d::limits::max_manifest_anims))
    {
        return Fail(TEXT("manifest collection counts do not match the model summary"));
    }

    TSet<FString> Names;
    for (const auto* Map : {&MeshRanges, &SkinRanges, &MaterialRanges, &TextureRanges, &AnimationRanges})
    {
        for (const auto& Pair : *Map)
        {
            const auto& Range = Pair.Value;
            if (Pair.Key < 0 || !Range.Name.StartsWith(TEXT("models/"), ESearchCase::CaseSensitive)
                || !Range.Name.EndsWith(TEXT(".dat"), ESearchCase::CaseSensitive)
                || !GWorldArchivePrivate::IsValidMemberRange(Range, v3d::archive_max_bytes, v3d::max_member_bytes)
                || Names.Contains(Range.Name))
                return Fail(TEXT("manifest contains an invalid or duplicate .dat member range"));
            Names.Add(Range.Name);
        }
    }
    for (int32 MeshIndex = 0; MeshIndex < Summary.SourceMeshCount; ++MeshIndex)
    {
        const FString* MeshName = MeshNames.Find(MeshIndex);
        if (!MeshRanges.Contains(MeshIndex) || !MeshName || MeshName->IsEmpty())
            return Fail(TEXT("manifest mesh indices are not contiguous"));
    }
    for (int32 MaterialIndex = 0; MaterialIndex < Summary.SourceMaterialCount; ++MaterialIndex)
    {
        if (!MaterialRanges.Contains(MaterialIndex))
            return Fail(TEXT("manifest material indices are not contiguous"));
    }
    for (int32 TextureIndex = 0; TextureIndex < Summary.SourceTextureCount; ++TextureIndex)
    {
        if (!TextureRanges.Contains(TextureIndex))
            return Fail(TEXT("manifest texture indices are not contiguous"));
    }
    for (int32 Index = 0; Index < AnimationRanges.Num(); ++Index)
    {
        if (!AnimationRanges.Contains(Index)) return Fail(TEXT("manifest animation indices are not contiguous"));
    }
    if (OutError) OutError->Reset();
    return true;
}

FString FGWorldArchive::MakeArchivePath(const FString& WorldRoot)
{
    const FString Normalized = FSafeFileIO::NormalizeFilePath(WorldRoot);
    if (Normalized.IsEmpty()) return FString();
    if (Normalized.EndsWith(TEXT(".v3dx"), ESearchCase::IgnoreCase)
        || Normalized.EndsWith(TEXT(".v3d"), ESearchCase::IgnoreCase)) return Normalized;
    const FString WorldName = FPaths::GetCleanFilename(Normalized);
    const FString Parent = FPaths::GetPath(Normalized);
    return WorldName.IsEmpty() ? FString() : FPaths::Combine(Parent, WorldName + TEXT(".v3dx"));
}

FString FGWorldArchive::ResolveWorldArchivePath(const FString& WorldRoot)
{
    const FString Normalized = FSafeFileIO::NormalizeFilePath(WorldRoot);
    if (Normalized.IsEmpty()) return FString();
    if (Normalized.EndsWith(TEXT(".v3dx"), ESearchCase::IgnoreCase)
        || Normalized.EndsWith(TEXT(".v3d"), ESearchCase::IgnoreCase))
    {
        return Normalized;
    }
    const FString WorldName = FPaths::GetCleanFilename(Normalized);
    const FString Parent = FPaths::GetPath(Normalized);
    if (WorldName.IsEmpty()) return FString();
    const FString ExtendedPath = FPaths::Combine(Parent, WorldName + TEXT(".v3dx"));
    if (HasPublishedArchive(ExtendedPath)) return ExtendedPath;
    const FString PurePath = FPaths::Combine(Parent, WorldName + TEXT(".v3d"));
    if (HasPublishedArchive(PurePath)) return PurePath;
    return ExtendedPath;
}

bool FGWorldArchive::HasPublishedArchive(const FString& ArchivePath)
{
    if (ArchivePath.IsEmpty()) return false;
    using namespace GWorldArchivePrivate;
    FScopeLock Guard(&PublicationLock);
    IPlatformFile& Files = FPlatformFileManager::Get().GetPlatformFile();
    return Files.FileExists(*ArchivePath) || Files.FileExists(*(ArchivePath + PublicationJournalSuffix));
}

void FGWorldArchive::FindPublishedArchives(const FString& Directory, const TCHAR* Extension, TArray<FString>& OutFiles)
{
    using namespace GWorldArchivePrivate;
    OutFiles.Reset();
    if (Directory.IsEmpty() || !Extension) return;
    FScopeLock Guard(&PublicationLock);
    IFileManager& Files = IFileManager::Get();
    const FString Pattern = FPaths::Combine(Directory, FString(TEXT("*")) + Extension);
    Files.FindFiles(OutFiles, *Pattern, true, false);
    TArray<FString> Journals;
    Files.FindFiles(Journals, *(Pattern + PublicationJournalSuffix), true, false);
    for (FString& Journal : Journals)
    {
        // Only a canonical journal is discoverable. Unverified .tmp.<guid> files stay private.
        if (!Journal.RemoveFromEnd(PublicationJournalSuffix, ESearchCase::CaseSensitive)) continue;
        if (!Files.FileExists(*FPaths::Combine(Directory, Journal))) OutFiles.Add(MoveTemp(Journal));
    }
}

void FGWorldArchive::FindPublishedWorldArchives(const FString& Directory, TArray<FString>& OutFiles)
{
    OutFiles.Reset();
    TArray<FString> ExtendedFiles;
    FindPublishedArchives(Directory, TEXT(".v3dx"), ExtendedFiles);
    TSet<FString> SeenStems;
    for (FString& File : ExtendedFiles)
    {
        SeenStems.Add(FPaths::GetBaseFilename(File).ToLower());
        OutFiles.Add(MoveTemp(File));
    }
    TArray<FString> PureFiles;
    FindPublishedArchives(Directory, TEXT(".v3d"), PureFiles);
    for (FString& File : PureFiles)
    {
        const FString Stem = FPaths::GetBaseFilename(File).ToLower();
        if (!SeenStems.Contains(Stem))
        {
            SeenStems.Add(Stem);
            OutFiles.Add(MoveTemp(File));
        }
    }
}

FString FGWorldArchive::MakeModelReference(const FGuid& UUID)
{
    return UUID.IsValid()
        ? FString::Printf(TEXT("v3d://model/%s"), *UUID.ToString(EGuidFormats::DigitsWithHyphensLower))
        : FString();
}

bool FGWorldArchive::ParseModelReference(const FString& Reference, FGuid& OutUUID)
{
    OutUUID.Invalidate();
    constexpr TCHAR Prefix[] = TEXT("v3d://model/");
    FString Clean = Reference.TrimStartAndEnd();
    if (!Clean.StartsWith(Prefix, ESearchCase::CaseSensitive)) return false;
    Clean.RightChopInline(UE_ARRAY_COUNT(Prefix) - 1, EAllowShrinking::No);
    if (!FGuid::Parse(Clean, OutUUID) || !OutUUID.IsValid()) return false;
    return Clean == OutUUID.ToString(EGuidFormats::DigitsWithHyphensLower);
}

FString FGWorldArchive::MakeSoundReference(const FGuid& UUID)
{
    return UUID.IsValid()
        ? FString::Printf(TEXT("v3d://sound/%s"), *UUID.ToString(EGuidFormats::DigitsWithHyphensLower))
        : FString();
}

bool FGWorldArchive::ParseSoundReference(const FString& Reference, FGuid& OutUUID)
{
    OutUUID.Invalidate();
    constexpr TCHAR Prefix[] = TEXT("v3d://sound/");
    FString Clean = Reference.TrimStartAndEnd();
    if (!Clean.StartsWith(Prefix, ESearchCase::CaseSensitive)) return false;
    Clean.RightChopInline(UE_ARRAY_COUNT(Prefix) - 1, EAllowShrinking::No);
    if (!FGuid::Parse(Clean, OutUUID) || !OutUUID.IsValid()) return false;
    return Clean == OutUUID.ToString(EGuidFormats::DigitsWithHyphensLower);
}

bool FGWorldArchive::BuildBlocking(
    const FString& WorldRoot,
    const TArray<FGWorldBuildModel>& Models,
    const TArray<FGWorldBuildSound>& Sounds,
    FString& OutArchivePath,
    FString& OutError,
    TFunction<bool()> ShouldCancel,
    const FString& WorldConfigJson,
    const FV3DProjectScripts& Scripts,
    const FGWorldArchiveCryptoOptions* CryptoOptions,
    const FGWorldArchiveBuildOptions& BuildOptions)
{
    using namespace GWorldArchivePrivate;
    return GWorldArchivePrivate::BuildBlocking(
        MakeArchivePath(WorldRoot), Models, Sounds, OutArchivePath, OutError, ShouldCancel, WorldConfigJson, Scripts, CryptoOptions, V3D_TYPE_WORLD, BuildOptions);
}

bool FGWorldArchive::ProbeArchiveType(const FString& ArchivePath, V3dType& OutType, FString& OutError)
{
    return V3DProjectSpec::ProbeArchiveType(ArchivePath, OutType, OutError);
}

bool FGWorldArchive::BuildBlockingToArchivePath(
    const FString& ArchivePath,
    const TArray<FGWorldBuildModel>& Models,
    const TArray<FGWorldBuildSound>& Sounds,
    FString& OutArchivePath,
    FString& OutError,
    TFunction<bool()> ShouldCancel,
    const FString& ArchiveConfigJson,
    const FV3DProjectScripts& Scripts,
    const FGWorldArchiveCryptoOptions* CryptoOptions,
    V3dType ArchiveType,
    const FGWorldArchiveBuildOptions& BuildOptions)
{
    using namespace GWorldArchivePrivate;
    return GWorldArchivePrivate::BuildBlocking(
        ArchivePath, Models, Sounds, OutArchivePath, OutError, ShouldCancel, ArchiveConfigJson, Scripts, CryptoOptions, ArchiveType, BuildOptions);
}

FString FGWorldArchive::MakeSiblingKeyFilePath(const FString& ArchivePath)
{
    const FString Normalized = FSafeFileIO::NormalizeFilePath(ArchivePath);
    const FTCHARToUTF8 Utf8(*Normalized);
    TArray<char> Buf;
    Buf.SetNumZeroed(Utf8.Length() + 16);
    if (v3d_make_sibling_keyfile_path(Utf8.Get(), Buf.GetData(), static_cast<size_t>(Buf.Num())))
    {
        return UTF8_TO_TCHAR(Buf.GetData());
    }
    return FPaths::ChangeExtension(Normalized, TEXT("v3k"));
}

bool FGWorldArchive::InspectCryptoInfo(
    const FString& ArchivePath,
    FGWorldArchiveCryptoInfo& OutInfo,
    FString& OutError)
{
    using namespace GWorldArchivePrivate;
    OutInfo = FGWorldArchiveCryptoInfo();
    OutError.Reset();
    const FString NormalizedPath = FSafeFileIO::NormalizeFilePath(ArchivePath);
    TUniquePtr<IFileHandle> Handle = OpenPublishedFile(NormalizedPath);
    if (!Handle.IsValid())
    {
        OutError = FString::Printf(TEXT("The archive file is missing or unreadable: %s"), *NormalizedPath);
        return false;
    }
    const int64 TotalSize = Handle->Size();
    if (TotalSize < HeaderBytes || TotalSize > MaxArchiveBytes)
    {
        OutError = TEXT("The archive file is outside its bounded size");
        return false;
    }
    v3d::archive_header Header;
    if (!ReadHeader(*Handle, Header, OutError)) return false;

    OutInfo.BuildId = ToUnreal(Header.build_id);
    OutInfo.PermissionMode = v3d_archive_flags_permission(Header.flags);
    OutInfo.AuthMethod = v3d_archive_flags_auth_method(Header.flags);

    if (Header.crypto_block_size > 0u)
    {
        if (Header.crypto_block_size != V3D_CRYPTO_BLOCK_BYTES
            || TotalSize < HeaderBytes + static_cast<int64>(V3D_CRYPTO_BLOCK_BYTES))
        {
            OutError = TEXT("The .v3d archive has a malformed crypto metadata block");
            return false;
        }
        uint8 RawBlock[V3D_CRYPTO_BLOCK_BYTES] = {};
        char BlockErr[256] = {};
        if (!Handle->Seek(HeaderBytes) || !ReadExact(*Handle, RawBlock, sizeof(RawBlock))
            || !v3d_decode_crypto_block(RawBlock, sizeof(RawBlock), &OutInfo.CryptoBlock, BlockErr, sizeof(BlockErr)))
        {
            OutError = TEXT("The .v3d crypto metadata block could not be decoded");
            return false;
        }
        OutInfo.bHasCryptoBlock = true;
        OutInfo.PermissionMode = static_cast<v3d_permission_mode>(OutInfo.CryptoBlock.permission_mode);
        OutInfo.AuthMethod = static_cast<v3d_auth_method>(OutInfo.CryptoBlock.auth_method);
        OutInfo.AuthServerUrl = UTF8_TO_TCHAR(OutInfo.CryptoBlock.auth_server_url);
        OutInfo.KeyId = UTF8_TO_TCHAR(OutInfo.CryptoBlock.key_id);
    }
    return true;
}

bool FGWorldArchive::TryLoadSiblingKeyFile(
    const FString& ArchivePath,
    const FGWorldArchiveCryptoInfo& Info,
    TArray<uint8>& OutKey,
    FString& OutError)
{
    using namespace GWorldArchivePrivate;
    OutKey.Reset();
    OutError.Reset();
    const FString KeyPath = MakeSiblingKeyFilePath(ArchivePath);
    if (!FPaths::FileExists(KeyPath))
    {
        OutError = FString::Printf(TEXT("Sibling decryption key file (.v3k) not found: %s"), *FPaths::GetCleanFilename(KeyPath));
        return false;
    }
    v3d_keyfile KeyFile{};
    ON_SCOPE_EXIT { v3d_secure_zero(&KeyFile, sizeof(KeyFile)); };
    const FTCHARToUTF8 KeyPathUtf8(*KeyPath);
    char KeyErr[256] = {};
    if (!v3d_keyfile_load_file(KeyPathUtf8.Get(), &KeyFile, KeyErr, sizeof(KeyErr)))
    {
        OutError = KeyErr[0] ? UTF8_TO_TCHAR(KeyErr) : TEXT("The sibling .v3k decryption key file is invalid or corrupted.");
        return false;
    }
    const FGuid KeyBuildId = FromCGuid(KeyFile.build_id);
    if (KeyBuildId.IsValid() && Info.BuildId.IsValid() && KeyBuildId != Info.BuildId)
    {
        OutError = TEXT("The sibling .v3k key file belongs to a different build of this archive.");
        return false;
    }
    if (Info.bHasCryptoBlock && !v3d_crypto_verify_key(KeyFile.master_key, ToCGuid(Info.BuildId), &Info.CryptoBlock))
    {
        OutError = TEXT("The sibling .v3k key file failed cryptographic verification.");
        return false;
    }
    OutKey.Append(KeyFile.master_key, V3D_CRYPTO_KEY_BYTES);
    return true;
}

bool FGWorldArchive::DeriveAndVerifyPasswordKey(
    const FString& Password,
    const FGWorldArchiveCryptoInfo& Info,
    TArray<uint8>& OutKey,
    FString& OutError)
{
    OutKey.Reset();
    OutError.Reset();
    if (!Info.bHasCryptoBlock)
    {
        OutError = TEXT("Archive does not have a crypto block.");
        return false;
    }
    uint8 Derived[V3D_CRYPTO_KEY_BYTES] = {};
    ON_SCOPE_EXIT { v3d_secure_zero(Derived, sizeof(Derived)); };
    const FTCHARToUTF8 PasswordUtf8(*Password);
    const uint32 Iterations = Info.CryptoBlock.kdf_iterations > 0u
        ? Info.CryptoBlock.kdf_iterations
        : V3D_CRYPTO_DEFAULT_KDF_ITERATIONS;
    if (!v3d_pbkdf2_hmac_sha256(
            reinterpret_cast<const uint8*>(PasswordUtf8.Get()),
            static_cast<size_t>(PasswordUtf8.Length()),
            Info.CryptoBlock.salt,
            sizeof(Info.CryptoBlock.salt),
            Iterations,
            Derived,
            sizeof(Derived)))
    {
        OutError = TEXT("Password key derivation failed.");
        return false;
    }
    if (!v3d_crypto_verify_key(Derived, GWorldArchivePrivate::ToCGuid(Info.BuildId), &Info.CryptoBlock))
    {
        OutError = TEXT("Incorrect password.");
        return false;
    }
    OutKey.Append(Derived, V3D_CRYPTO_KEY_BYTES);
    return true;
}

void FGWorldArchive::SetSessionDecryptionKey(const FString& ArchivePath, const TArray<uint8>& Key)
{
    if (Key.Num() != V3D_CRYPTO_KEY_BYTES) return;
    FScopeLock Guard(&GWorldArchivePrivate::SessionKeyVaultLock);
    GWorldArchivePrivate::FSessionKeyEntry& Entry =
        GWorldArchivePrivate::SessionKeyVault.FindOrAdd(GWorldArchivePrivate::CanonicalVaultKey(ArchivePath));
    FMemory::Memcpy(Entry.Bytes, Key.GetData(), V3D_CRYPTO_KEY_BYTES);
}

bool FGWorldArchive::GetSessionDecryptionKey(const FString& ArchivePath, TArray<uint8>& OutKey)
{
    OutKey.Reset();
    FScopeLock Guard(&GWorldArchivePrivate::SessionKeyVaultLock);
    const GWorldArchivePrivate::FSessionKeyEntry* Found =
        GWorldArchivePrivate::SessionKeyVault.Find(GWorldArchivePrivate::CanonicalVaultKey(ArchivePath));
    if (!Found) return false;
    OutKey.Append(Found->Bytes, V3D_CRYPTO_KEY_BYTES);
    return true;
}

void FGWorldArchive::ClearSessionDecryptionKey(const FString& ArchivePath)
{
    FScopeLock Guard(&GWorldArchivePrivate::SessionKeyVaultLock);
    GWorldArchivePrivate::SessionKeyVault.Remove(GWorldArchivePrivate::CanonicalVaultKey(ArchivePath));
}

void FGWorldArchive::ClearAllSessionDecryptionKeys()
{
    FScopeLock Guard(&GWorldArchivePrivate::SessionKeyVaultLock);
    GWorldArchivePrivate::SessionKeyVault.Empty();
}

FGWorldArchiveReader::~FGWorldArchiveReader()
{
    v3d_secure_zero(MasterKey, sizeof(MasterKey));
}

TSharedPtr<FGWorldArchiveReader, ESPMode::ThreadSafe> FGWorldArchiveReader::Open(
    const FString& ArchivePath,
    FString& OutError,
    const TArray<uint8>* DecryptionKey)
{
    using namespace GWorldArchivePrivate;
    OutError.Reset();
    const FString NormalizedPath = FSafeFileIO::NormalizeFilePath(ArchivePath);
    TUniquePtr<IFileHandle> Handle = OpenPublishedFile(NormalizedPath);
    if (!Handle.IsValid())
    {
        OutError = FString::Printf(TEXT("The archive file is missing or unreadable: %s"), *NormalizedPath);
        return nullptr;
    }
    const int64 TotalSize = Handle->Size();
    if (TotalSize < HeaderBytes || TotalSize > MaxArchiveBytes)
    {
        OutError = TEXT("The archive file is outside its bounded size");
        return nullptr;
    }

    v3d::archive_header Header;
    if (!ReadHeader(*Handle, Header, OutError)) return nullptr;

    v3d_permission_mode PermMode = v3d_archive_flags_permission(Header.flags);
    v3d_auth_method AuthMethod = v3d_archive_flags_auth_method(Header.flags);
    v3d_crypto_block CryptoBlock{};
    bool bHasCryptoBlock = false;
    if (Header.crypto_block_size > 0u)
    {
        if (Header.crypto_block_size != V3D_CRYPTO_BLOCK_BYTES
            || TotalSize < HeaderBytes + static_cast<int64>(V3D_CRYPTO_BLOCK_BYTES))
        {
            OutError = TEXT("The .v3d archive has a malformed crypto metadata block");
            return nullptr;
        }
        uint8 RawBlock[V3D_CRYPTO_BLOCK_BYTES] = {};
        char BlockErr[256] = {};
        if (!Handle->Seek(HeaderBytes) || !ReadExact(*Handle, RawBlock, sizeof(RawBlock))
            || !v3d_decode_crypto_block(RawBlock, sizeof(RawBlock), &CryptoBlock, BlockErr, sizeof(BlockErr)))
        {
            OutError = TEXT("The .v3d crypto metadata block could not be decoded");
            return nullptr;
        }
        bHasCryptoBlock = true;
        PermMode = static_cast<v3d_permission_mode>(CryptoBlock.permission_mode);
        AuthMethod = static_cast<v3d_auth_method>(CryptoBlock.auth_method);
    }

    const uint32 SoundCount = Header.sound_count;
    const uint64 DirectoryOffset = Header.directory_offset;
    const uint64 DirectorySize = Header.directory_size;
    const uint32 DirectoryCrc = Header.directory_crc;
    const uint32 ModelCount = Header.model_count;
    const FGuid BuildId = ToUnreal(Header.build_id);
    const uint64 ReadFormatRevision = Header.revision;
    const uint64 MaxDirBytesWithTag = static_cast<uint64>(FGWorldArchive::MaxDirectoryBytes) + V3D_CRYPTO_TAG_BYTES;
    const bool bIsModuleHeader = (Header.flags & V3DX_ARCHIVE_FLAG_TYPE_MASK) != 0u;
    if (ModelCount > FGWorldArchive::MaxModels || SoundCount > FGWorldArchive::MaxSounds
        || (!bIsModuleHeader && ModelCount == 0 && SoundCount == 0)
        || DirectorySize > MaxDirBytesWithTag
        || DirectorySize > static_cast<uint64>(MAX_int32))
    {
        OutError = TEXT("The V3D archive exceeds the simulator's model/sound/directory limits");
        return nullptr;
    }

    uint8 ResolvedKey[V3D_CRYPTO_KEY_BYTES] = {};
    bool bEncrypted = (PermMode == V3D_PERM_PROTECTED);
    ON_SCOPE_EXIT { v3d_secure_zero(ResolvedKey, sizeof(ResolvedKey)); };

    if (bEncrypted)
    {
        if (!bHasCryptoBlock)
        {
            OutError = TEXT("Protected .v3d archive is missing its crypto metadata block");
            return nullptr;
        }
        bool bKeyReady = false;
        if (DecryptionKey && DecryptionKey->Num() == V3D_CRYPTO_KEY_BYTES)
        {
            FMemory::Memcpy(ResolvedKey, DecryptionKey->GetData(), V3D_CRYPTO_KEY_BYTES);
            bKeyReady = true;
        }
        else
        {
            TArray<uint8> SessionKey;
            if (FGWorldArchive::GetSessionDecryptionKey(NormalizedPath, SessionKey)
                && SessionKey.Num() == V3D_CRYPTO_KEY_BYTES)
            {
                FMemory::Memcpy(ResolvedKey, SessionKey.GetData(), V3D_CRYPTO_KEY_BYTES);
                v3d_secure_zero(SessionKey.GetData(), static_cast<size_t>(SessionKey.Num()));
                bKeyReady = true;
            }
        }
        if (!bKeyReady)
        {
            // Automatically check for a sibling .v3k key file placed beside the .v3d archive.
            FGWorldArchiveCryptoInfo CryptoInfo;
            CryptoInfo.bHasCryptoBlock = true;
            CryptoInfo.PermissionMode = PermMode;
            CryptoInfo.AuthMethod = AuthMethod;
            CryptoInfo.BuildId = BuildId;
            CryptoInfo.CryptoBlock = CryptoBlock;
            TArray<uint8> SiblingKey;
            FString SiblingError;
            if (FGWorldArchive::TryLoadSiblingKeyFile(NormalizedPath, CryptoInfo, SiblingKey, SiblingError)
                && SiblingKey.Num() == V3D_CRYPTO_KEY_BYTES)
            {
                FMemory::Memcpy(ResolvedKey, SiblingKey.GetData(), V3D_CRYPTO_KEY_BYTES);
                v3d_secure_zero(SiblingKey.GetData(), static_cast<size_t>(SiblingKey.Num()));
                bKeyReady = true;
            }
        }
        if (!bKeyReady)
        {
            OutError = TEXT("This .v3d archive is Protected and requires authentication to open.");
            return nullptr;
        }
        if (!v3d_crypto_verify_key(ResolvedKey, ToCGuid(BuildId), &CryptoBlock))
        {
            OutError = TEXT("Invalid decryption key for Protected .v3d archive.");
            return nullptr;
        }
    }

    TArray<uint8> RawDirectory;
    RawDirectory.SetNumUninitialized(static_cast<int32>(DirectorySize));
    if (!Handle->Seek(static_cast<int64>(DirectoryOffset))
        || !ReadExact(*Handle, RawDirectory.GetData(), RawDirectory.Num()))
    {
        OutError = TEXT("The .v3d directory range could not be read");
        return nullptr;
    }

    TArray<uint8> Directory;
    if (bEncrypted)
    {
        if (RawDirectory.Num() <= static_cast<int32>(V3D_CRYPTO_TAG_BYTES))
        {
            OutError = TEXT("Encrypted .v3d directory is truncated");
            return nullptr;
        }
        v3d_bytes PlainDir{};
        char DirErr[256] = {};
        if (!v3d_crypto_decrypt_member(
                ResolvedKey,
                ToCGuid(BuildId),
                DirectoryOffset,
                DirectoryCrc,
                RawDirectory.GetData(),
                static_cast<size_t>(RawDirectory.Num()),
                &PlainDir,
                DirErr,
                sizeof(DirErr)))
        {
            v3d_free_bytes(&PlainDir);
            OutError = DirErr[0] ? UTF8_TO_TCHAR(DirErr) : TEXT("Encrypted .v3d directory failed ChaCha20-Poly1305 verification");
            return nullptr;
        }
        Directory.SetNumUninitialized(static_cast<int32>(PlainDir.size));
        if (PlainDir.size > 0) FMemory::Memcpy(Directory.GetData(), PlainDir.data, PlainDir.size);
        v3d_free_bytes(&PlainDir);
    }
    else
    {
        Directory = MoveTemp(RawDirectory);
    }

    TSharedPtr<FGWorldArchiveReader, ESPMode::ThreadSafe> Result =
        MakeShared<FGWorldArchiveReader, ESPMode::ThreadSafe>();
    if (!DeserializeDirectory(Directory, DirectoryOffset, ModelCount, SoundCount, ReadFormatRevision, DirectoryCrc, Header.flags,
            Result->WorldConfigRange, Result->ScriptRanges, Result->LuaScriptRanges, Result->Records, Result->SoundRecords, OutError))
    {
        return nullptr;
    }
    Result->Path = NormalizedPath;
    Result->BuildId = BuildId;
    Result->FileSize = TotalSize;
    Result->DataEndOffset = DirectoryOffset;
    Result->ArchiveType = ((Header.flags & V3DX_ARCHIVE_FLAG_TYPE_MASK) != 0u) ? V3D_TYPE_MODULE : V3D_TYPE_WORLD;
    Result->PermissionMode = PermMode;
    Result->AuthMethod = AuthMethod;
    Result->bEncryptedPayload = bEncrypted;
    if (bEncrypted)
    {
        FMemory::Memcpy(Result->MasterKey, ResolvedKey, V3D_CRYPTO_KEY_BYTES);
    }
    Result->RootMemberRanges.Reserve(Result->Records.Num() * 3 + Result->SoundRecords.Num() * 2 + 1 + Result->ScriptRanges.Num() + Result->LuaScriptRanges.Num());
    if (Result->WorldConfigRange.StoredSize > 0)
    {
        Result->RootMemberRanges.Emplace(Result->WorldConfigRange.Offset, Result->WorldConfigRange.StoredSize);
    }
    for (const auto& Range : Result->ScriptRanges) Result->RootMemberRanges.Emplace(Range.Offset, Range.StoredSize);
    for (const auto& Range : Result->LuaScriptRanges) Result->RootMemberRanges.Emplace(Range.Offset, Range.StoredSize);
    for (const TPair<FGuid, FGWorldModelRecord>& Pair : Result->Records)
    {
        const FGWorldModelRecord& Record = Pair.Value;
        Result->RootMemberRanges.Emplace(
            Record.DefinitionRange.Offset, Record.DefinitionRange.StoredSize);
        Result->RootMemberRanges.Emplace(
            Record.MetadataRange.Offset, Record.MetadataRange.StoredSize);
        Result->RootMemberRanges.Emplace(
            Record.ManifestRange.Offset, Record.ManifestRange.StoredSize);
    }
    for (const TPair<FGuid, FGWorldSoundRecord>& Pair : Result->SoundRecords)
    {
        const FGWorldSoundRecord& Record = Pair.Value;
        Result->RootMemberRanges.Emplace(Record.DefinitionRange.Offset, Record.DefinitionRange.StoredSize);
        Result->RootMemberRanges.Emplace(Record.WaveRange.Offset, Record.WaveRange.StoredSize);
    }
    Result->RootMemberRanges.Sort(
        [](const TPair<uint64, uint64>& A, const TPair<uint64, uint64>& B)
        {
            return A.Key < B.Key;
        });
    return Result;
}

void FGWorldArchiveReader::GetRecords(TArray<FGWorldModelRecord>& OutRecords) const
{
    Records.GenerateValueArray(OutRecords);
    OutRecords.Sort([](const FGWorldModelRecord& A, const FGWorldModelRecord& B)
    {
        return GWorldArchivePrivate::IsGuidLess(A.Definition.UUID, B.Definition.UUID);
    });
}

void FGWorldArchiveReader::GetSoundRecords(TArray<FGWorldSoundRecord>& OutRecords) const
{
    SoundRecords.GenerateValueArray(OutRecords);
    OutRecords.Sort([](const FGWorldSoundRecord& A, const FGWorldSoundRecord& B)
    {
        return GWorldArchivePrivate::IsGuidLess(A.Definition.UUID, B.Definition.UUID);
    });
}

bool FGWorldArchiveReader::FindSoundRecord(const FGuid& UUID, FGWorldSoundRecord& OutRecord) const
{
    const FGWorldSoundRecord* Record = SoundRecords.Find(UUID);
    if (!Record) return false;
    OutRecord = *Record;
    return true;
}

bool FGWorldArchiveReader::FindRecord(const FGuid& UUID, FGWorldModelRecord& OutRecord) const
{
    const FGWorldModelRecord* Record = Records.Find(UUID);
    if (!Record) return false;
    OutRecord = *Record;
    return true;
}

bool FGWorldArchiveReader::FindRecordByReference(
    const FString& Reference,
    FGWorldModelRecord& OutRecord) const
{
    FGuid UUID;
    return FGWorldArchive::ParseModelReference(Reference, UUID) && FindRecord(UUID, OutRecord);
}

bool FGWorldArchiveReader::GetSummary(
    const FGuid& UUID,
    FGWorldModelSummary& OutSummary) const
{
    const FGWorldModelRecord* Record = Records.Find(UUID);
    if (!Record) return false;
    OutSummary = Record->Summary;
    return true;
}

bool FGWorldArchiveReader::ReadProjectScripts(FV3DProjectScripts& OutScripts, FString& OutError) const
{
    using namespace GWorldArchivePrivate;
    OutError.Reset(); OutScripts = FV3DProjectScripts();
    if (ScriptRanges.Num() != FV3DProjectScripts::ConfigCount) { OutError = TEXT("Invalid config directory"); return false; }
    TUniquePtr<IFileHandle> Handle = OpenGeneration(Path, FileSize, BuildId, OutError);
    if (!Handle) return false;
    FV3DProjectScripts Parsed;
    for (int32 Index = 0; Index < ScriptRanges.Num(); ++Index)
    {
        TArray<uint8> Bytes;
        if (!ReadChecksummedRange(*Handle, FileSize, DataEndOffset, ScriptRanges[Index],
                v3d::limits::max_script_bytes, Bytes, OutError, bEncryptedPayload ? MasterKey : nullptr, &BuildId)
            || !DeserializeJsonMember(Bytes, Parsed.Text(Index), OutError)) return false;
    }
    for (const FGWorldArchiveRange& Range : LuaScriptRanges)
    {
        TArray<uint8> Bytes;
        if (!ReadChecksummedRange(*Handle, FileSize, DataEndOffset, Range,
                v3d::limits::max_script_bytes, Bytes, OutError, bEncryptedPayload ? MasterKey : nullptr, &BuildId)) return false;
        v3dlua_script_view View{};
        if (!v3dlua_view_script_asset(Bytes.GetData(), Bytes.Num(), &View, nullptr, 0)
            || Parsed.CompiledLuaScripts.Contains(Range.Name))
        {
            OutError = FString::Printf(TEXT("Invalid or duplicate script '%s'."), *Range.Name);
            return false;
        }
        Parsed.CompiledLuaScripts.Add(Range.Name, MoveTemp(Bytes));
    }
    OutScripts = MoveTemp(Parsed); return true;
}

bool FGWorldArchiveReader::ReadWorldConfig(FString& OutConfigJson, FString& OutError) const
{
    using namespace GWorldArchivePrivate;
    OutConfigJson.Reset();
    TArray<uint8> Bytes;
    return ReadChecksummedRange(Path, BuildId, FileSize, DataEndOffset, WorldConfigRange,
            FGWorldArchive::MaxDirectoryBytes, Bytes, OutError, bEncryptedPayload ? MasterKey : nullptr)
        && DeserializeJsonMember(Bytes, OutConfigJson, OutError);
}

bool FGWorldArchiveReader::ReadSoundDefinition(
    const FGuid& UUID,
    FString& OutDefinitionJson,
    FString& OutError) const
{
    using namespace GWorldArchivePrivate;
    OutDefinitionJson.Reset();
    const FGWorldSoundRecord* Record = SoundRecords.Find(UUID);
    if (!Record)
    {
        OutError = TEXT("Sound UUID is not present in this .v3d archive");
        return false;
    }
    TArray<uint8> Bytes;
    return ReadChecksummedRange(Path, BuildId, FileSize, DataEndOffset, Record->DefinitionRange,
            FGWorldArchive::MaxDirectoryBytes, Bytes, OutError, bEncryptedPayload ? MasterKey : nullptr)
        && DeserializeJsonMember(Bytes, OutDefinitionJson, OutError);
}

bool FGWorldArchiveReader::ReadSoundWave(
    const FGuid& UUID,
    TArray<uint8>& OutWaveBytes,
    FString& OutError) const
{
    using namespace GWorldArchivePrivate;
    OutWaveBytes.Reset();
    const FGWorldSoundRecord* Record = SoundRecords.Find(UUID);
    if (!Record)
    {
        OutError = TEXT("Sound UUID is not present in this .v3d archive");
        return false;
    }
    if (!ReadChecksummedRange(Path, BuildId, FileSize, DataEndOffset, Record->WaveRange,
            FGWorldArchive::MaxSoundBytes, OutWaveBytes, OutError, bEncryptedPayload ? MasterKey : nullptr)) return false;
    if (OutWaveBytes.Num() < 12
        || FMemory::Memcmp(OutWaveBytes.GetData(), "RIFF", 4) != 0
        || FMemory::Memcmp(OutWaveBytes.GetData() + 8, "WAVE", 4) != 0)
    {
        OutWaveBytes.Reset();
        OutError = TEXT("Sound member is not a RIFF/WAVE file");
        return false;
    }
    return true;
}

bool FGWorldArchiveReader::ReadModelDefinition(
    const FGuid& UUID,
    TMap<FString, FString>& OutBones,
    FString& OutDefinitionJson,
    FString& OutError) const
{
    using namespace GWorldArchivePrivate;
    OutBones.Reset();
    OutDefinitionJson.Reset();
    OutError.Reset();
    const FGWorldModelRecord* Record = Records.Find(UUID);
    if (!Record)
    {
        OutError = FString::Printf(
            TEXT("Model UUID is absent from the .v3d directory: %s"), *UUID.ToString());
        return false;
    }

    TArray<uint8> Bytes;
    return ReadChecksummedRange(
            Path, BuildId, FileSize, DataEndOffset, Record->DefinitionRange, FGWorldArchive::MaxDirectoryBytes,
            Bytes, OutError, bEncryptedPayload ? MasterKey : nullptr)
        && DeserializeDefinitionData(Bytes, OutBones, OutDefinitionJson, OutError);
}

bool FGWorldArchiveReader::ReadModelMetadata(
    const FGuid& UUID,
    FGWorldModelMetadata& OutMetadata,
    FString& OutError) const
{
    using namespace GWorldArchivePrivate;
    OutMetadata = FGWorldModelMetadata();
    OutError.Reset();
    const FGWorldModelRecord* Record = Records.Find(UUID);
    if (!Record)
    {
        OutError = FString::Printf(
            TEXT("Model UUID is absent from the .v3d directory: %s"), *UUID.ToString());
        return false;
    }

    TArray<uint8> Bytes;
    if (!ReadChecksummedRange(
            Path, BuildId, FileSize, DataEndOffset, Record->MetadataRange, FGWorldArchive::MaxDirectoryBytes,
            Bytes, OutError, bEncryptedPayload ? MasterKey : nullptr)
        || !DeserializeMetadataData(Bytes, OutMetadata, OutError))
    {
        return false;
    }
    if (OutMetadata.SourceNodeCount != Record->Summary.SourceNodeCount
        || OutMetadata.SourceMeshCount != Record->Summary.SourceMeshCount
        || OutMetadata.SourceMaterialCount != Record->Summary.SourceMaterialCount
        || OutMetadata.SourceTextureCount != Record->Summary.SourceTextureCount
        || OutMetadata.SceneData.ModelData.Center != Record->Summary.Center
        || OutMetadata.SceneData.ModelData.Size != Record->Summary.Size)
    {
        OutMetadata = FGWorldModelMetadata();
        OutError = TEXT("The streamed metadata does not match its .v3d directory summary");
        return false;
    }
    return true;
}

bool FGWorldArchiveReader::ReadModelManifest(
    const FGuid& UUID,
    FGWorldModelManifest& OutManifest,
    FString& OutError) const
{
    using namespace GWorldArchivePrivate;
    OutManifest = FGWorldModelManifest();
    OutError.Reset();
    const FGWorldModelRecord* Record = Records.Find(UUID);
    if (!Record)
    {
        OutError = FString::Printf(TEXT("Model UUID is absent from .v3d: %s"), *UUID.ToString());
        return false;
    }
    TArray<uint8> Bytes;
    if (!ReadChecksummedRange(Path, BuildId, FileSize, DataEndOffset, Record->ManifestRange,
            FGWorldArchive::MaxDirectoryBytes, Bytes, OutError, bEncryptedPayload ? MasterKey : nullptr)
        || !WorldArchiveCodec::DeserializeManifest(Bytes, OutManifest, OutError)
        || !OutManifest.IsSane(Record->Summary, &OutError))
    {
        OutManifest = FGWorldModelManifest();
        return false;
    }

    const FString ExpectedPrefix = FString::Printf(TEXT("models/%s/"),
        *UUID.ToString(EGuidFormats::Digits));
    TArray<TPair<uint64, uint64>> Ranges;
    // The manifest maps identify each payload's type and slot. Portable producers
    // can choose any safe .dat name inside the model's namespace.
    for (const auto* Map : {&OutManifest.MeshRanges, &OutManifest.SkinRanges,
            &OutManifest.MaterialRanges, &OutManifest.TextureRanges, &OutManifest.AnimationRanges})
    {
        for (const auto& Pair : *Map)
        {
            const auto& Range = Pair.Value;
            if (!Range.Name.StartsWith(ExpectedPrefix, ESearchCase::CaseSensitive)
                || Range.Offset > DataEndOffset || Range.StoredSize > DataEndOffset - Range.Offset)
            {
                OutManifest = {};
                OutError = TEXT("A manifest member escapes its model namespace or archive data area");
                return false;
            }
            Ranges.Emplace(Range.Offset, Range.StoredSize);
        }
    }
    Ranges.Sort([](const TPair<uint64,uint64>& A,const TPair<uint64,uint64>& B){return A.Key<B.Key;});
    for (int32 Index = 1; Index < Ranges.Num(); ++Index)
    {
        if (Ranges[Index - 1].Key + Ranges[Index - 1].Value > Ranges[Index].Key)
        {
            OutManifest = FGWorldModelManifest();
            OutError = TEXT("Manifest .dat ranges overlap");
            return false;
        }
    }

    // Child members must also stay disjoint from every model's definition/metadata/manifest rows.
    // Both interval lists are sorted, so one cursor replaces the previous model-count × child-count
    // search and keeps large-world manifest initialization predictable.
    const auto Overlaps = [](const uint64 AOffset, const uint64 ASize,
        const uint64 BOffset, const uint64 BSize)
    {
        return AOffset < BOffset + BSize && BOffset < AOffset + ASize;
    };
    int32 RootIndex = 0;
    for (const TPair<uint64, uint64>& Child : Ranges)
    {
        while (RootMemberRanges.IsValidIndex(RootIndex)
            && RootMemberRanges[RootIndex].Key + RootMemberRanges[RootIndex].Value
                <= Child.Key)
        {
            ++RootIndex;
        }
        if (RootMemberRanges.IsValidIndex(RootIndex)
            && Overlaps(Child.Key, Child.Value,
                RootMemberRanges[RootIndex].Key, RootMemberRanges[RootIndex].Value))
        {
            OutManifest = FGWorldModelManifest();
            OutError = TEXT("A manifest .dat member overlaps an archive root member");
            return false;
        }
    }
    return true;
}

bool FGWorldArchiveReader::ReadAnimationRange(
    const FGWorldArchiveRange& Range, v3d::animation& OutAnimation, FString& OutError) const
{
    OutAnimation = {};
    TArray<uint8> Bytes; std::string Detail;
    if (!GWorldArchivePrivate::ReadChecksummedRange(Path, BuildId, FileSize, DataEndOffset, Range,
        FGWorldArchive::MaxDatMemberBytes, Bytes, OutError, bEncryptedPayload ? MasterKey : nullptr)) return false;
    if (!v3d::decode(Bytes.GetData(), Bytes.Num(), OutAnimation, Detail))
    { OutError = UTF8_TO_TCHAR(Detail.c_str()); return false; }
    for (const auto& Track : OutAnimation.tracks)
    {
        if (!WorldArchiveText::FitsName(Track.bone_name))
        { OutAnimation = {}; OutError = TEXT("Animation bone name exceeds Unreal's name limit"); return false; }
    }
    for (const auto& Curve : OutAnimation.morph_curves)
    {
        if (!WorldArchiveText::FitsName(Curve.name))
        { OutAnimation = {}; OutError = TEXT("Morph curve name exceeds Unreal's name limit"); return false; }
    }
    return true;
}

bool FGWorldArchiveReader::ReadMaterialRange(
    const FGWorldArchiveRange& Range, FGWorldBakedMaterial& OutMaterial, FString& OutError) const
{
    OutMaterial = {};
    TArray<uint8> Bytes;
    return GWorldArchivePrivate::ReadChecksummedRange(Path, BuildId, FileSize, DataEndOffset, Range,
        FGWorldArchive::MaxDatMemberBytes, Bytes, OutError, bEncryptedPayload ? MasterKey : nullptr)
        && WorldArchiveCodec::DeserializeMaterial(Bytes, OutMaterial, OutError);
}

bool FGWorldArchiveReader::ReadTextureRange(
    const FGWorldArchiveRange& Range, FGWorldBakedTexture& OutTexture,
    FString& OutError, const int32 MaxResolution) const
{
    OutTexture = FGWorldBakedTexture();
    TArray<uint8> Bytes;
    return GWorldArchivePrivate::ReadChecksummedRange(Path, BuildId, FileSize, DataEndOffset, Range,
        FGWorldArchive::MaxDatMemberBytes, Bytes, OutError, bEncryptedPayload ? MasterKey : nullptr)
        && WorldArchiveCodec::DeserializeTexture(Bytes, OutTexture, OutError, MaxResolution);
}

bool FGWorldArchiveReader::ReadMeshBundle(
    const FGuid& UUID,
    const FGWorldModelManifest& Manifest,
    const TArray<int32>& MeshIndices,
    const int32 SkinIndex,
    const bool bLoadMaterialDependencies,
    FGWorldBakedAssetBundle& OutBundle,
    FString& OutError,
    const TSet<int32>* SkipTextureIds,
    const TSet<int32>* SkipMaterialIds,
    const int32 MaxTextureResolution,
    const bool bDependenciesOnly,
    TFunction<bool()> ShouldCancel) const
{
    using namespace GWorldArchivePrivate;
    OutBundle.Reset();
    OutBundle.MaxTextureResolution = MaxTextureResolution;
    OutError.Reset();
    const auto IsCancelled = [&ShouldCancel]() { return ShouldCancel && ShouldCancel(); };
    const auto DiscardIfCancelled = [&]()
    {
        if (!IsCancelled()) return false;
        OutBundle.Reset();
        OutError = TEXT("Archive bundle read cancelled");
        return true;
    };
    if (DiscardIfCancelled()) return false;
    const FGWorldModelRecord* Record = Records.Find(UUID);
    const bool bManifestCountsMatch = Record
        && Manifest.MeshRanges.Num() == Record->Summary.SourceMeshCount
        && Manifest.MaterialRanges.Num() == Record->Summary.SourceMaterialCount
        && Manifest.TextureRanges.Num() == Record->Summary.SourceTextureCount;
    if (!Record || MeshIndices.IsEmpty() || !bManifestCountsMatch)
    {
        OutError = TEXT("Invalid model, manifest counts, or empty mesh request");
        return false;
    }

    // Runtime bundle reads are pure file/CPU work and are frequently dominated by texture members.
    // Do NOT open one OS file handle per .dat member: large materials can fan out to hundreds of
    // texture ranges and handle churn becomes measurable even on NVMe. Instead partition each stage
    // into a few independent shards. Every shard owns exactly one seek cursor and consumes several
    // members serially, while CRC + binary deserialization still run across shards in parallel.
    // Keeping the shard count modest is important because several baked-model requests may already
    // be running on the engine thread pool at the same time.
    auto ParallelReadShards = [this, &IsCancelled](const int32 ItemCount, auto&& ReadOne)
    {
        if (ItemCount <= 0)
        {
            return;
        }
        const int32 HardwareWorkers = FMath::Max(1, FPlatformMisc::NumberOfCores() - 1);
        const int32 ShardCount = FMath::Clamp(FMath::Min(ItemCount, HardwareWorkers), 1, 8);
        ParallelFor(ShardCount, [this, ItemCount, ShardCount, &ReadOne, &IsCancelled](const int32 ShardIndex)
        {
            if (IsCancelled()) return;
            FString OpenError;
            TUniquePtr<IFileHandle> Handle = OpenGeneration(Path, FileSize, BuildId, OpenError);

            for (int32 Index = ShardIndex; Index < ItemCount; Index += ShardCount)
            {
                if (IsCancelled()) break;
                ReadOne(Index, Handle.Get(), OpenError);
            }
        });
    };

    auto ReadMemberBytes = [this, &IsCancelled](IFileHandle* Handle, const FGWorldArchiveRange& Range,
        TArray<uint8>& Bytes, FString& Error) -> bool
    {
        if (IsCancelled()) { Error = TEXT("Archive bundle read cancelled"); return false; }
        if (!Handle)
        {
            if (Error.IsEmpty())
            {
                Error = TEXT("The .v3d shard file handle is unavailable");
            }
            return false;
        }
        if (!ReadChecksummedRange(*Handle, FileSize, DataEndOffset, Range,
            FGWorldArchive::MaxDatMemberBytes, Bytes, Error, bEncryptedPayload ? MasterKey : nullptr, &BuildId)) return false;
        // The individual file/CRC operation is not interruptible. Do not decode its expanded
        // payload if the caller abandoned this request while that operation was running.
        if (IsCancelled()) { Bytes.Empty(); Error = TEXT("Archive bundle read cancelled"); return false; }
        return true;
    };

    // Bundle order becomes RuntimeLOD order. Archive ids are not LOD ranks: sorting them
    // can turn LOD2 into LOD0 (including the collision source). Deduplicate stably instead.
    TArray<int32> UniqueMeshes;
    UniqueMeshes.Reserve(MeshIndices.Num());
    TSet<int32> SeenMeshes;
    for (const int32 MeshIndex : MeshIndices)
    {
        if (SeenMeshes.Contains(MeshIndex)) continue;
        SeenMeshes.Add(MeshIndex);
        UniqueMeshes.Add(MeshIndex);
    }

    TArray<FGWorldBakedMesh> MeshResults;
    MeshResults.SetNum(UniqueMeshes.Num());
    TArray<FString> MeshErrors;
    MeshErrors.SetNum(UniqueMeshes.Num());
    TArray<uint8> MeshSuccess;
    MeshSuccess.Init(0, UniqueMeshes.Num());

    ParallelReadShards(UniqueMeshes.Num(),
        [this, &Manifest, &UniqueMeshes, &MeshResults, &MeshErrors, &MeshSuccess, &ReadMemberBytes, bDependenciesOnly](
            const int32 Index, IFileHandle* Handle, const FString& OpenError)
    {
        const int32 MeshIndex = UniqueMeshes[Index];
        const FGWorldArchiveRange* Range = Manifest.MeshRanges.Find(MeshIndex);
        if (!Range)
        {
            MeshErrors[Index] = TEXT("Requested mesh.dat is missing");
            return;
        }
        TArray<uint8> Bytes;
        FGWorldBakedMesh Mesh;
        FString Error = OpenError;
        if (!ReadMemberBytes(Handle, *Range, Bytes, Error)
            || !WorldArchiveCodec::DeserializeMesh(Bytes, Mesh, Error, bDependenciesOnly)
            || Mesh.MeshIndex != MeshIndex)
        {
            MeshErrors[Index] = Error.IsEmpty()
                ? TEXT("Requested mesh.dat has a mismatched id") : MoveTemp(Error);
            return;
        }
        MeshResults[Index] = MoveTemp(Mesh);
        MeshSuccess[Index] = 1;
    });

    if (DiscardIfCancelled()) return false;
    TSet<int32> MaterialIds;
    for (int32 Index = 0; Index < MeshResults.Num(); ++Index)
    {
        if (MeshSuccess[Index] == 0)
        {
            OutError = MeshErrors[Index].IsEmpty()
                ? TEXT("Requested mesh.dat could not be read") : MeshErrors[Index];
            OutBundle.Reset();
            return false;
        }
        TSet<int32> MeshDependencies;
        for (const FGWorldBakedPrimitive& Primitive : MeshResults[Index].Primitives)
        {
            if (Primitive.MaterialId == INDEX_NONE)
            {
                continue;
            }
            if (!Manifest.MaterialRanges.Contains(Primitive.MaterialId))
            {
                OutBundle.Reset();
                OutError = TEXT("Requested mesh.dat refers to a missing material member");
                return false;
            }
            MeshDependencies.Add(Primitive.MaterialId);
            if (bLoadMaterialDependencies
                && (!SkipMaterialIds || !SkipMaterialIds->Contains(Primitive.MaterialId)))
            {
                MaterialIds.Add(Primitive.MaterialId);
            }
        }
        OutBundle.MeshMaterialDependencies.Add(MeshResults[Index].MeshIndex, MeshDependencies.Array());
    }
    if (!bDependenciesOnly) OutBundle.Meshes = MoveTemp(MeshResults);
    else MeshResults.Empty();

    TArray<int32> SortedMaterials = MaterialIds.Array();
    SortedMaterials.Sort();
    TArray<FGWorldBakedMaterial> MaterialResults;
    MaterialResults.SetNum(SortedMaterials.Num());
    TArray<FString> MaterialErrors;
    MaterialErrors.SetNum(SortedMaterials.Num());
    TArray<uint8> MaterialSuccess;
    MaterialSuccess.Init(0, SortedMaterials.Num());

    ParallelReadShards(SortedMaterials.Num(),
        [this, &Manifest, &SortedMaterials, &MaterialResults, &MaterialErrors, &MaterialSuccess, &ReadMemberBytes](
            const int32 Index, IFileHandle* Handle, const FString& OpenError)
    {
        const int32 MaterialId = SortedMaterials[Index];
        const FGWorldArchiveRange* Range = Manifest.MaterialRanges.Find(MaterialId);
        if (!Range)
        {
            MaterialErrors[Index] = TEXT("Referenced material.dat is missing");
            return;
        }
        TArray<uint8> Bytes;
        FGWorldBakedMaterial Material;
        FString Error = OpenError;
        if (!ReadMemberBytes(Handle, *Range, Bytes, Error)
            || !WorldArchiveCodec::DeserializeMaterial(Bytes, Material, Error)
            || Material.MaterialId != MaterialId)
        {
            MaterialErrors[Index] = Error.IsEmpty()
                ? TEXT("Referenced material.dat has a mismatched id") : MoveTemp(Error);
            return;
        }
        MaterialResults[Index] = MoveTemp(Material);
        MaterialSuccess[Index] = 1;
    });

    if (DiscardIfCancelled()) return false;
    TSet<int32> TextureIds;
    for (int32 Index = 0; Index < MaterialResults.Num(); ++Index)
    {
        if (MaterialSuccess[Index] == 0)
        {
            OutError = MaterialErrors[Index].IsEmpty()
                ? TEXT("Referenced material.dat could not be read") : MaterialErrors[Index];
            OutBundle.Reset();
            return false;
        }
        for (const FGWorldBakedTextureParameter& Parameter : MaterialResults[Index].Textures)
        {
            if (Parameter.TextureId != INDEX_NONE)
            {
                if (!Manifest.TextureRanges.Contains(Parameter.TextureId))
                {
                    OutBundle.Reset();
                    OutError = TEXT("Referenced material.dat refers to a missing texture member");
                    return false;
                }
                TextureIds.Add(Parameter.TextureId);
            }
        }
    }
    OutBundle.Materials = MoveTemp(MaterialResults);

    // A facade-level runtime cache can guarantee that selected materials/textures remain alive.
    // Cached materials were removed before material.dat I/O above, which also removes all of their
    // texture dependencies from this request. For uncached materials, skip any texture.dat member
    // already retained by the texture cache.
    // Dependency ids were still validated against the manifest above before any id is skipped.
    if (SkipTextureIds)
    {
        for (const int32 TextureId : *SkipTextureIds)
        {
            TextureIds.Remove(TextureId);
        }
    }

    // Dependency discovery validates IDs/material members without allocating or reading pixels.
    // The later admitted payload read still performs the full texture CRC/layout validation.
    if (bDependenciesOnly) TextureIds.Reset();
    TArray<int32> SortedTextures = TextureIds.Array();
    SortedTextures.Sort();
    TArray<FGWorldBakedTexture> TextureResults;
    TextureResults.SetNum(SortedTextures.Num());
    TArray<FString> TextureErrors;
    TextureErrors.SetNum(SortedTextures.Num());
    TArray<uint8> TextureSuccess;
    TextureSuccess.Init(0, SortedTextures.Num());

    ParallelReadShards(SortedTextures.Num(),
        [this, &Manifest, &SortedTextures, &TextureResults, &TextureErrors, &TextureSuccess, &ReadMemberBytes, MaxTextureResolution](
            const int32 Index, IFileHandle* Handle, const FString& OpenError)
    {
        const int32 TextureId = SortedTextures[Index];
        const FGWorldArchiveRange* Range = Manifest.TextureRanges.Find(TextureId);
        if (!Range)
        {
            TextureErrors[Index] = TEXT("Referenced texture.dat is missing");
            return;
        }
        TArray<uint8> Bytes;
        FGWorldBakedTexture Texture;
        FString Error = OpenError;
        if (!ReadMemberBytes(Handle, *Range, Bytes, Error)
            || !WorldArchiveCodec::DeserializeTexture(Bytes, Texture, Error, MaxTextureResolution)
            || Texture.TextureId != TextureId)
        {
            TextureErrors[Index] = Error.IsEmpty()
                ? TEXT("Referenced texture.dat could not be decoded") : MoveTemp(Error);
            return;
        }
        TextureResults[Index] = MoveTemp(Texture);
        TextureSuccess[Index] = 1;
    });

    if (DiscardIfCancelled()) return false;
    for (int32 Index = 0; Index < TextureResults.Num(); ++Index)
    {
        if (TextureSuccess[Index] == 0)
        {
            OutError = TextureErrors[Index].IsEmpty()
                ? TEXT("Referenced texture.dat could not be read") : TextureErrors[Index];
            OutBundle.Reset();
            return false;
        }
    }
    OutBundle.Textures = MoveTemp(TextureResults);

    if (!bDependenciesOnly && SkinIndex != INDEX_NONE)
    {
        const FGWorldArchiveRange* Range = Manifest.SkinRanges.Find(SkinIndex);
        if (!Range)
        {
            OutBundle.Reset();
            OutError = TEXT("Requested skin.dat is missing");
            return false;
        }
        TUniquePtr<IFileHandle> Handle = OpenGeneration(Path, FileSize, BuildId, OutError);
        if (!Handle)
        {
            OutBundle.Reset();
            return false;
        }
        TArray<uint8> Bytes;
        FGWorldBakedSkin Skin;
        if (!ReadMemberBytes(Handle.Get(), *Range, Bytes, OutError)
            || !WorldArchiveCodec::DeserializeSkin(Bytes, Skin, OutError)
            || Skin.SkinIndex != SkinIndex)
        {
            OutBundle.Reset();
            if (OutError.IsEmpty())
            {
                OutError = TEXT("Requested skin.dat has a mismatched id");
            }
            return false;
        }
        OutBundle.Skins.Add(MoveTemp(Skin));
    }
    if (DiscardIfCancelled()) return false;
    return true;
}
