// Copyright © 2026 BxKangKi. Licensed under the MIT License.

/**
 * @file WorldArchive.h
 * Role: Defines this source unit's responsibility within V3DSimulator.
 * Key responsibilities: Implements the behavior exposed by this source unit's public API.
 * Declares interface, lifetime, and data-ownership contracts; see the matching implementation for behavior.
 */

#pragma once

#include "CoreMinimal.h"
#include "Format/v3dx.h"
#include "Format/v3dlua.h"
#include "System/ProjectScripts.h"
#include "Model/ModelData.h"
#include "Simulator/ModelDefinitionJson.h"
#include "Simulator/SoundDefinitionJson.h"
#include "System/WorldBakedData.h"

/** One complete glTF node row retained independently from the render-oriented scene maps. */
struct V3DRUNTIME_API FGWorldNodeTransform
{
    int32 NodeIndex = INDEX_NONE;
    int32 ParentIndex = INDEX_NONE;
    int32 MeshIndex = INDEX_NONE;
    int32 SkinIndex = INDEX_NONE;
    FString Name;
    FTransform LocalTransform = FTransform::Identity;
};

/**
 * Immutable metadata stored beside one model's decoded .dat members in a .v3d archive.
 *
 * Render buffers are not stored here. They live in independently compressed .dat members and are
 * range-read only after this metadata says that a particular mesh is required.
 */
struct V3DRUNTIME_API FGWorldModelMetadata
{
    /** Every source node, including empty hierarchy/bone nodes that do not own a render mesh. */
    TArray<FGWorldNodeTransform> NodeTransforms;
    FGWorldSceneRenderData SceneData;
    int32 SourceNodeCount = 0;
    int32 SourceMeshCount = 0;
    int32 SourceMaterialCount = 0;
    int32 SourceTextureCount = 0;
    /** Optional custom node payloads stored in V3D metadata TLV extension ('CNOD'), e.g. "item_icon_png". */
    TMap<FString, TArray<uint8>> CustomNodes;
    /** Optional compiled Lua 5.5 script binary stored in V3D metadata TLV extension ('LUAC'). */
    TArray<uint8> LuaScriptBytes;

    static constexpr const TCHAR* CustomNodeKey_ItemIconPng = TEXT("item_icon_png");
    static constexpr const TCHAR* CustomNodeKey_NavMesh     = TEXT("v3d.navmesh");
    static constexpr const TCHAR* CustomNodeKey_LumenCard   = TEXT("v3d.lumencard");
    static constexpr const TCHAR* CustomNodeKey_Tags        = TEXT("v3d.tags");
    static constexpr const TCHAR* CustomNodeKey_AIModel     = TEXT("v3dx.ai.model");
    static constexpr const TCHAR* CustomNodeKey_QuadtreeGrid = TEXT("v3dx.spatial.quadtree");

    bool IsSane(FString* OutError = nullptr) const;
};

/** Input captured by the source-model bake pass before the immutable archive is committed. */
struct V3DRUNTIME_API FGWorldBuildModel
{
    FModelDefinition Definition;
    FString DefinitionJson;
    FGWorldModelMetadata Metadata;
    /** Decoded Unreal-ready data captured from glTFRuntime; the source GLB is never copied. */
    FGWorldBakedModel BakedData;
    /** Source snapshot captured with the metadata pass; never serialized into the runtime file. */
    int64 SourceFileSize = -1;
    FDateTime SourceTimestamp;
};

/** Build-time descriptor of one Sound JSON + WAV pair. WAV bytes are streamed one file at a time. */
struct V3DRUNTIME_API FGWorldBuildSound
{
    FSoundDefinition Definition;
    FString DefinitionJson;
    int64 SourceFileSize = -1;
    FDateTime SourceTimestamp;
};

/** Small, always-resident row used for model selection and distance culling. */
struct V3DRUNTIME_API FGWorldModelSummary
{
    int32 SourceNodeCount = 0;
    int32 SourceMeshCount = 0;
    int32 SourceMaterialCount = 0;
    int32 SourceTextureCount = 0;
    FVector Center = FVector::ZeroVector;
    FVector Size = FVector::ZeroVector;

    bool IsSane(FString* OutError = nullptr) const;
};

/** Checksummed random-access member described by the root .v3d directory. */
struct V3DRUNTIME_API FGWorldArchiveRange
{
    FString Name;
    uint64 Offset = 0;
    uint64 StoredSize = 0;
    uint64 UncompressedSize = 0;
    uint32 Crc = 0;
    /** 0 = stored, 1 = zlib. Unknown codecs are rejected rather than guessed. */
    uint8 Codec = 0;
};

/** On-demand table mapping decoded assets to their independently compressed .dat members. */
struct V3DRUNTIME_API FGWorldModelManifest
{
    TMap<int32, FGWorldArchiveRange> MeshRanges;
    TMap<int32, FGWorldArchiveRange> SkinRanges;
    TMap<int32, FGWorldArchiveRange> AnimationRanges;
    TMap<int32, FGWorldArchiveRange> MaterialRanges;
    TMap<int32, FGWorldArchiveRange> TextureRanges;
    TMap<int32, FString> MeshNames;

    bool IsSane(const FGWorldModelSummary& Summary, FString* OutError = nullptr) const;
};

/**
 * Compact directory row retained after Open(). Large maps and JSON are represented by ranges and
 * therefore do not become resident merely because a world has been selected.
 */
struct V3DRUNTIME_API FGWorldModelRecord
{
    FModelDefinition Definition;
    FGWorldModelSummary Summary;
    FGWorldArchiveRange DefinitionRange;
    FGWorldArchiveRange MetadataRange;
    FGWorldArchiveRange ManifestRange;
};

/** Compact directory row for one Sound asset. */
struct V3DRUNTIME_API FGWorldSoundRecord
{
    FSoundDefinition Definition;
    FGWorldArchiveRange DefinitionRange;
    FGWorldArchiveRange WaveRange;
};

/**
 * Unreal adapter for the portable V3D format declared in Format/v3d.h.
 * Format/v3d.h defines the accepted signature, revision and size limits.
 *
 * Thread-safe immutable .v3d reader.
 *
 * Open() reads the fixed header and bounded directory only. Every subsequent call opens a private
 * file handle and reads one checksummed compressed range, so callers never share a seek cursor and
 * neither the complete world nor a complete model is mirrored in RAM.
 */
/** Encryption & permission configuration applied when building a .v3d archive. */
struct V3DRUNTIME_API FGWorldArchiveCryptoOptions
{
    v3d_permission_mode PermissionMode = V3D_PERM_OPEN;
    v3d_auth_method AuthMethod = V3D_AUTH_NONE;
    /** Plaintext password used when AuthMethod == V3D_AUTH_PASSWORD (PBKDF2-HMAC-SHA256). */
    FString Password;
    /** HTTPS auth server URL stored in the crypto block when AuthMethod == V3D_AUTH_ONLINE. */
    FString AuthServerUrl;
    /** Optional key identifier sent to the online auth server. */
    FString AuthKeyId;
    /** Optional explicit 32-byte master key (used for Online or KeyFile when pre-provisioned). */
    TArray<uint8> ExplicitMasterKey;
};

/** Optional pre-build toggles controlling Unreal-specific custom node generation during archive build. */
struct V3DRUNTIME_API FGWorldArchiveBuildOptions
{
    bool bBuildLumenCards = true;
    bool bBuildNavMesh = true;
};

/** Public header + crypto block metadata read without decrypting the archive payload. */
struct V3DRUNTIME_API FGWorldArchiveCryptoInfo
{
    bool bHasCryptoBlock = false;
    v3d_permission_mode PermissionMode = V3D_PERM_OPEN;
    v3d_auth_method AuthMethod = V3D_AUTH_NONE;
    FGuid BuildId;
    FString AuthServerUrl;
    FString KeyId;
    v3d_crypto_block CryptoBlock{};

    bool RequiresReadAuth() const { return PermissionMode == V3D_PERM_PROTECTED; }
    bool RequiresModifyAuth() const { return PermissionMode == V3D_PERM_READ_ONLY || PermissionMode == V3D_PERM_PROTECTED; }
};

class V3DRUNTIME_API FGWorldArchiveReader final
    : public TSharedFromThis<FGWorldArchiveReader, ESPMode::ThreadSafe>
{
public:
    ~FGWorldArchiveReader();

    static TSharedPtr<FGWorldArchiveReader, ESPMode::ThreadSafe> Open(
        const FString& ArchivePath,
        FString& OutError,
        const TArray<uint8>* DecryptionKey = nullptr);

    const FString& GetArchivePath() const { return Path; }
    const FGuid& GetBuildId() const { return BuildId; }
    V3dType GetArchiveType() const { return ArchiveType; }
    bool IsModuleArchive() const { return ArchiveType == V3D_TYPE_MODULE; }
    v3d_permission_mode GetPermissionMode() const { return PermissionMode; }
    v3d_auth_method GetAuthMethod() const { return AuthMethod; }
    bool IsEncryptedPayload() const { return bEncryptedPayload; }
    int32 Num() const { return Records.Num(); }

    void GetRecords(TArray<FGWorldModelRecord>& OutRecords) const;
    void GetSoundRecords(TArray<FGWorldSoundRecord>& OutRecords) const;
    bool FindRecord(const FGuid& UUID, FGWorldModelRecord& OutRecord) const;
    bool FindSoundRecord(const FGuid& UUID, FGWorldSoundRecord& OutRecord) const;
    bool FindRecordByReference(const FString& Reference, FGWorldModelRecord& OutRecord) const;
    bool GetSummary(const FGuid& UUID, FGWorldModelSummary& OutSummary) const;

    /** Reads the project project.json embedded in the immutable world archive. */
    bool ReadWorldConfig(FString& OutConfigJson, FString& OutError) const;
    bool ReadProjectScripts(FV3DProjectScripts& OutScripts, FString& OutError) const;

    /** Reads a Sound definition JSON and the exact WAV bytes stored beside it. */
    bool ReadSoundDefinition(const FGuid& UUID, FString& OutDefinitionJson, FString& OutError) const;
    bool ReadSoundWave(const FGuid& UUID, TArray<uint8>& OutWaveBytes, FString& OutError) const;

    /** Reads only the definition JSON and bone aliases for one model. */
    bool ReadModelDefinition(
        const FGuid& UUID,
        TMap<FString, FString>& OutBones,
        FString& OutDefinitionJson,
        FString& OutError) const;

    /** Reads only the baked node transforms, mesh sizes, LOD rows and scene settings. */
    bool ReadModelMetadata(
        const FGuid& UUID,
        FGWorldModelMetadata& OutMetadata,
        FString& OutError) const;

    /** Reads only the small table of mesh/material/texture/skin .dat ranges for one model. */
    bool ReadModelManifest(
        const FGuid& UUID,
        FGWorldModelManifest& OutManifest,
        FString& OutError) const;

    /** Reads requested LODs and their dependencies. Dependency-only queries return IDs/materials,
     * without vertex arrays, skin data or pixels; normal payload reads perform full validation.
     * ShouldCancel may run on multiple archive shards: capture only thread-safe native state.
     * Cancellation returns false and discards all partially decoded output. */
    bool ReadMeshBundle(
        const FGuid& UUID,
        const FGWorldModelManifest& Manifest,
        const TArray<int32>& MeshIndices,
        int32 SkinIndex,
        bool bLoadMaterialDependencies,
        FGWorldBakedAssetBundle& OutBundle,
        FString& OutError,
        const TSet<int32>* SkipTextureIds = nullptr,
        const TSet<int32>* SkipMaterialIds = nullptr,
        int32 MaxTextureResolution = 0,
        bool bDependenciesOnly = false,
        TFunction<bool()> ShouldCancel = TFunction<bool()>()) const;

    bool ReadAnimationRange(const FGWorldArchiveRange& Range, v3d::animation& OutAnimation, FString& OutError) const;

    /** Validate the member range and checksum before decoding its material parameters. */
    bool ReadMaterialRange(const FGWorldArchiveRange& Range, FGWorldBakedMaterial& OutMaterial, FString& OutError) const;

    /** Re-read one validated immutable texture member for resource recreation. */
    bool ReadTextureRange(const FGWorldArchiveRange& Range, FGWorldBakedTexture& OutTexture,
        FString& OutError, int32 MaxResolution = 0) const;

private:
    FString Path;
    FGuid BuildId;
    int64 FileSize = 0;
    uint64 DataEndOffset = 0;
    V3dType ArchiveType = V3D_TYPE_WORLD;
    v3d_permission_mode PermissionMode = V3D_PERM_OPEN;
    v3d_auth_method AuthMethod = V3D_AUTH_NONE;
    bool bEncryptedPayload = false;
    uint8 MasterKey[V3D_CRYPTO_KEY_BYTES] = {};
    FGWorldArchiveRange WorldConfigRange;
    TArray<FGWorldArchiveRange> ScriptRanges;
    TArray<FGWorldArchiveRange> LuaScriptRanges;
    TMap<FGuid, FGWorldModelRecord> Records;
    TMap<FGuid, FGWorldSoundRecord> SoundRecords;
    /** Sorted root-member intervals used for O(children + roots) manifest overlap checks. */
    TArray<TPair<uint64, uint64>> RootMemberRanges;

    // Deliberately no metadata/manifest resident cache. The reader retains only the compact root
    // directory; model tables are range-read from disk when a live Unreal facade needs them.
};

/** Static helpers for the immutable world-build file and its opaque runtime model references. */
class V3DRUNTIME_API FGWorldArchive
{
public:
    static constexpr int64 MaxDirectoryBytes = v3d::archive_max_directory_bytes;
    // A single member is materialized into TArray<uint8>; enforce its signed 32-bit index limit.
    static constexpr int64 MaxDatMemberBytes = v3d::max_member_bytes;
    static constexpr int32 MaxModels = v3d::limits::max_archive_models;
    static constexpr int32 MaxSounds = v3dx::limits::max_archive_sounds;
    static constexpr int64 MaxSoundBytes = v3dx::limits::max_wave_bytes;

    /** Returns V3Ds/WorldName.v3dx for a normalized virtual WorldName root path (preserving explicit .v3d/.v3dx). */
    static FString MakeArchivePath(const FString& WorldRoot);

    /** Resolves an existing world archive path (.v3dx preferred, falling back to .v3d; defaults to .v3dx if neither exists). */
    static FString ResolveWorldArchivePath(const FString& WorldRoot);

    /** A primary or interrupted publication exists. Opening the reader still validates its bytes. */
    static bool HasPublishedArchive(const FString& ArchivePath);

    /** Lists primary filenames, including recoverable journals, for the requested extension. */
    static void FindPublishedArchives(const FString& Directory, const TCHAR* Extension, TArray<FString>& OutFiles);

    /** Lists published world archives (.v3dx and .v3d) in Directory. */
    static void FindPublishedWorldArchives(const FString& Directory, TArray<FString>& OutFiles);

    /** Fast O(1) 80-byte header probe returning V3dType (0=World, 1=Module). */
    static bool ProbeArchiveType(const FString& ArchivePath, V3dType& OutType, FString& OutError);

    /** Runtime keys never contain an authoring path and are safe to replicate between peers. */
    static FString MakeModelReference(const FGuid& UUID);
    static bool ParseModelReference(const FString& Reference, FGuid& OutUUID);
    static FString MakeSoundReference(const FGuid& UUID);
    static bool ParseSoundReference(const FString& Reference, FGuid& OutUUID);

    /**
     * Serializes the already decoded build snapshots into a temporary archive and atomically
     * publishes it. Source GLBs are checked only for size/timestamp consistency and are never copied.
     * Existing valid builds remain untouched when any source, serialization or verification step
     * fails. This function performs file/native-data work only and is worker-thread safe.
     */
    static bool BuildBlocking(
        const FString& WorldRoot,
        const TArray<FGWorldBuildModel>& Models,
        const TArray<FGWorldBuildSound>& Sounds,
        FString& OutArchivePath,
        FString& OutError,
        TFunction<bool()> ShouldCancel = TFunction<bool()>(),
        const FString& WorldConfigJson = FString(),
        const FV3DProjectScripts& Scripts = FV3DProjectScripts(),
        const FGWorldArchiveCryptoOptions* CryptoOptions = nullptr,
        const FGWorldArchiveBuildOptions& BuildOptions = FGWorldArchiveBuildOptions());

    /** Same immutable archive format, published to an explicit path with V3dType (0=World, 1=Module). */
    static bool BuildBlockingToArchivePath(
        const FString& ArchivePath,
        const TArray<FGWorldBuildModel>& Models,
        const TArray<FGWorldBuildSound>& Sounds,
        FString& OutArchivePath,
        FString& OutError,
        TFunction<bool()> ShouldCancel = TFunction<bool()>(),
        const FString& ArchiveConfigJson = FString(),
        const FV3DProjectScripts& Scripts = FV3DProjectScripts(),
        const FGWorldArchiveCryptoOptions* CryptoOptions = nullptr,
        V3dType ArchiveType = V3D_TYPE_WORLD,
        const FGWorldArchiveBuildOptions& BuildOptions = FGWorldArchiveBuildOptions());

    /** Inspects header and optional crypto block without decrypting payloads. */
    static bool InspectCryptoInfo(
        const FString& ArchivePath,
        FGWorldArchiveCryptoInfo& OutInfo,
        FString& OutError);

    /** Returns the sibling .v3k keyfile path for a given .v3d path. */
    static FString MakeSiblingKeyFilePath(const FString& ArchivePath);

    /** Attempts to load and verify a sibling .v3k keyfile placed beside ArchivePath. */
    static bool TryLoadSiblingKeyFile(
        const FString& ArchivePath,
        const FGWorldArchiveCryptoInfo& Info,
        TArray<uint8>& OutKey,
        FString& OutError);

    /** Derives a 256-bit key from a password using the archive's PBKDF2-HMAC-SHA256 parameters and verifies it. */
    static bool DeriveAndVerifyPasswordKey(
        const FString& Password,
        const FGWorldArchiveCryptoInfo& Info,
        TArray<uint8>& OutKey,
        FString& OutError);

    /** Caches a verified 256-bit session decryption key in memory for ArchivePath (thread-safe). */
    static void SetSessionDecryptionKey(const FString& ArchivePath, const TArray<uint8>& Key);
    static bool GetSessionDecryptionKey(const FString& ArchivePath, TArray<uint8>& OutKey);
    static void ClearSessionDecryptionKey(const FString& ArchivePath);
    static void ClearAllSessionDecryptionKeys();
};
