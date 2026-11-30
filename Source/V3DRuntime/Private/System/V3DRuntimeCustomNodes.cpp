// Copyright © 2026 BxKangKi. Licensed under the MIT License.

#include "System/V3DRuntimeCustomNodes.h"

#include <cstring>

namespace V3DRuntimeCustomNodes
{
    namespace
    {
        constexpr const char* KReservedTags[] = {
            "#vehicle",
            "#road",
            "#character",
            "#building",
            "#water",
            "#vegetation",
            "#terrain",
            "#npc",
            "#player",
            "#light",
            "#audio",
            "#interactable",
            "#obstacle",
            "#trigger",
            "#prop",
            "#dynamic",
            "#static",
            "#ai"
        };

        constexpr size_t KReservedTagCount = sizeof(KReservedTags) / sizeof(KReservedTags[0]);
        constexpr uint32 KMaxNavVerts = 1000000u;
        constexpr uint32 KMaxNavIndices = 3000000u;
        constexpr uint32 KMaxLumenCards = 256u;
        constexpr uint32 KMaxTagEntries = 65536u;
        constexpr uint32 KMaxTagStringBytes = 256u;

        struct FByteWriter
        {
            TArray<uint8>& Buf;

            void WriteU8(uint8 V) { Buf.Add(V); }
            void WriteU32(uint32 V)
            {
                const int32 Pos = Buf.AddUninitialized(4);
                Buf[Pos + 0] = static_cast<uint8>(V & 0xFFu);
                Buf[Pos + 1] = static_cast<uint8>((V >> 8) & 0xFFu);
                Buf[Pos + 2] = static_cast<uint8>((V >> 16) & 0xFFu);
                Buf[Pos + 3] = static_cast<uint8>((V >> 24) & 0xFFu);
            }
            void WriteF32(float V)
            {
                uint32 Bits = 0u;
                std::memcpy(&Bits, &V, sizeof(Bits));
                WriteU32(Bits);
            }
            void WriteVec3(const v3d::vec3& V)
            {
                WriteF32(V.x);
                WriteF32(V.y);
                WriteF32(V.z);
            }
            void WriteStr(const std::string& S)
            {
                WriteU32(static_cast<uint32>(S.size()));
                if (!S.empty())
                {
                    const int32 Pos = Buf.AddUninitialized(static_cast<int32>(S.size()));
                    FMemory::Memcpy(Buf.GetData() + Pos, S.data(), S.size());
                }
            }
        };

        struct FByteReader
        {
            const uint8* Data = nullptr;
            size_t Size = 0;
            size_t Pos = 0;
            bool bOk = true;

            size_t Remaining() const { return bOk && Pos <= Size ? (Size - Pos) : 0; }

            uint8 ReadU8()
            {
                if (!bOk || Remaining() < 1u) { bOk = false; return 0u; }
                return Data[Pos++];
            }
            uint32 ReadU32()
            {
                if (!bOk || Remaining() < 4u) { bOk = false; return 0u; }
                const uint32 V = static_cast<uint32>(Data[Pos + 0])
                               | (static_cast<uint32>(Data[Pos + 1]) << 8)
                               | (static_cast<uint32>(Data[Pos + 2]) << 16)
                               | (static_cast<uint32>(Data[Pos + 3]) << 24);
                Pos += 4u;
                return V;
            }
            float ReadF32()
            {
                const uint32 Bits = ReadU32();
                float V = 0.0f;
                std::memcpy(&V, &Bits, sizeof(V));
                return V;
            }
            v3d::vec3 ReadVec3()
            {
                v3d::vec3 V;
                V.x = ReadF32();
                V.y = ReadF32();
                V.z = ReadF32();
                return V;
            }
            std::string ReadStr(uint32 MaxLen)
            {
                const uint32 Len = ReadU32();
                if (!bOk || Len > MaxLen || Remaining() < static_cast<size_t>(Len))
                {
                    bOk = false;
                    return {};
                }
                std::string Out(reinterpret_cast<const char*>(Data + Pos), static_cast<size_t>(Len));
                Pos += static_cast<size_t>(Len);
                return Out;
            }
        };

        bool AsciiEqualsIgnoreCase(const char* A, size_t ALen, const char* B)
        {
            const size_t BLen = std::strlen(B);
            if (ALen != BLen) return false;
            for (size_t i = 0; i < ALen; ++i)
            {
                unsigned char ca = static_cast<unsigned char>(A[i]);
                unsigned char cb = static_cast<unsigned char>(B[i]);
                if (ca >= 'A' && ca <= 'Z') ca = static_cast<unsigned char>(ca - 'A' + 'a');
                if (cb >= 'A' && cb <= 'Z') cb = static_cast<unsigned char>(cb - 'A' + 'a');
                if (ca != cb) return false;
            }
            return true;
        }
    }

    bool IsSupportedCustomNodeKey(const char* Key, size_t KeyLen)
    {
        if (!Key || KeyLen == 0u) return false;
        auto Matches = [&](const char* Expected) -> bool
        {
            const size_t Len = std::strlen(Expected);
            return KeyLen == Len && std::memcmp(Key, Expected, Len) == 0;
        };
        const size_t AiLen = std::strlen(V3DX_CUSTOM_NODE_AI_MODEL);
        const bool bIsAiModel = (KeyLen == AiLen && std::memcmp(Key, V3DX_CUSTOM_NODE_AI_MODEL, AiLen) == 0)
            || (KeyLen > AiLen && std::memcmp(Key, V3DX_CUSTOM_NODE_AI_MODEL, AiLen) == 0 && Key[AiLen] == '.');
        return Matches(Key_NavMesh)
            || Matches(Key_LumenCard)
            || Matches(Key_Tags)
            || Matches(Key_ItemIconPng)
            || bIsAiModel;
    }

    bool IsSupportedCustomNodeKey(const std::string& Key)
    {
        return IsSupportedCustomNodeKey(Key.data(), Key.size());
    }

    bool IsReservedTag(const char* Tag, size_t Len)
    {
        if (!Tag || Len < 2u || Tag[0] != '#') return false;
        for (size_t i = 0; i < KReservedTagCount; ++i)
        {
            if (AsciiEqualsIgnoreCase(Tag, Len, KReservedTags[i]))
            {
                return true;
            }
        }
        return false;
    }

    bool IsValidTag(const char* Tag, size_t Len)
    {
        if (!Tag || Len == 0u || Len > 64u) return false;
        if (Tag[0] == '#')
        {
            if (Len < 2u) return false;
            for (size_t i = 1; i < Len; ++i)
            {
                const unsigned char ch = static_cast<unsigned char>(Tag[i]);
                const bool bAlnum = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z')
                                 || (ch >= '0' && ch <= '9') || ch == '_' || ch == '-' || ch == '.';
                if (!bAlnum) return false;
            }
            return true;
        }
        for (size_t i = 0; i < Len; ++i)
        {
            const unsigned char ch = static_cast<unsigned char>(Tag[i]);
            if (ch < 0x20u || ch == 0x7Fu) return false;
        }
        return true;
    }

    size_t ReservedTagCount()
    {
        return KReservedTagCount;
    }

    const char* ReservedTagAt(size_t Index)
    {
        return Index < KReservedTagCount ? KReservedTags[Index] : nullptr;
    }

    bool EncodeNavMeshInfo(const FNavMeshInfo& Info, TArray<uint8>& OutBytes, FString& OutError)
    {
        OutBytes.Reset();
        OutError.Reset();
        if (Info.Vertices.size() > KMaxNavVerts || Info.Indices.size() > KMaxNavIndices)
        {
            OutError = TEXT("NavMesh custom node geometry exceeds limits");
            return false;
        }
        const size_t ReserveBytes = 64u + Info.Vertices.size() * 12u + Info.Indices.size() * 4u;
        OutBytes.Reserve(static_cast<int32>(ReserveBytes));
        FByteWriter W{OutBytes};
        W.WriteU32(Magic_NavMesh);
        W.WriteU32(PayloadVersion);
        W.WriteU8(Info.bWalkable ? 1u : 0u);
        W.WriteU8(static_cast<uint8>(Info.AreaType));
        W.WriteU8(0u);
        W.WriteU8(0u);
        W.WriteF32(Info.AgentRadius);
        W.WriteF32(Info.AgentHeight);
        W.WriteF32(Info.MaxSlopeDeg);
        W.WriteVec3(Info.BoundsMin);
        W.WriteVec3(Info.BoundsMax);
        W.WriteU32(static_cast<uint32>(Info.Vertices.size()));
        for (const v3d::vec3& V : Info.Vertices) W.WriteVec3(V);
        W.WriteU32(static_cast<uint32>(Info.Indices.size()));
        for (uint32 Idx : Info.Indices) W.WriteU32(Idx);
        return true;
    }

    bool DecodeNavMeshInfo(const uint8* Data, size_t Size, FNavMeshInfo& OutInfo, FString& OutError)
    {
        OutInfo = FNavMeshInfo{};
        OutError.Reset();
        if (!Data || Size < 56u)
        {
            OutError = TEXT("Truncated NavMesh custom node payload");
            return false;
        }
        FByteReader R{Data, Size, 0u, true};
        const uint32 Magic = R.ReadU32();
        const uint32 Ver = R.ReadU32();
        if (!R.bOk || Magic != Magic_NavMesh || Ver != PayloadVersion)
        {
            OutError = TEXT("Invalid NavMesh custom node header or version");
            return false;
        }
        FNavMeshInfo Info;
        Info.bWalkable = (R.ReadU8() != 0u);
        Info.AreaType = static_cast<ENavMeshAreaType>(R.ReadU8());
        (void)R.ReadU8();
        (void)R.ReadU8();
        Info.AgentRadius = R.ReadF32();
        Info.AgentHeight = R.ReadF32();
        Info.MaxSlopeDeg = R.ReadF32();
        Info.BoundsMin = R.ReadVec3();
        Info.BoundsMax = R.ReadVec3();
        const uint32 VertCount = R.ReadU32();
        if (!R.bOk || VertCount > KMaxNavVerts || R.Remaining() < static_cast<size_t>(VertCount) * 12u)
        {
            OutError = TEXT("Corrupt NavMesh vertex count");
            return false;
        }
        Info.Vertices.resize(VertCount);
        for (uint32 i = 0; i < VertCount; ++i) Info.Vertices[i] = R.ReadVec3();
        const uint32 IdxCount = R.ReadU32();
        if (!R.bOk || IdxCount > KMaxNavIndices || R.Remaining() < static_cast<size_t>(IdxCount) * 4u)
        {
            OutError = TEXT("Corrupt NavMesh index count");
            return false;
        }
        Info.Indices.resize(IdxCount);
        for (uint32 i = 0; i < IdxCount; ++i) Info.Indices[i] = R.ReadU32();
        if (!R.bOk || R.Remaining() != 0u)
        {
            OutError = TEXT("Trailing or corrupt bytes in NavMesh custom node");
            return false;
        }
        OutInfo = std::move(Info);
        return true;
    }

    bool EncodeLumenCardInfo(const FLumenCardInfo& Info, TArray<uint8>& OutBytes, FString& OutError)
    {
        OutBytes.Reset();
        OutError.Reset();
        if (Info.Cards.size() > KMaxLumenCards)
        {
            OutError = TEXT("LumenCard custom node exceeds maximum card count");
            return false;
        }
        OutBytes.Reserve(static_cast<int32>(48u + Info.Cards.size() * 64u));
        FByteWriter W{OutBytes};
        W.WriteU32(Magic_LumenCard);
        W.WriteU32(PayloadVersion);
        W.WriteU32(Info.MaxCards);
        W.WriteVec3(Info.BoundsMin);
        W.WriteVec3(Info.BoundsMax);
        W.WriteU32(static_cast<uint32>(Info.Cards.size()));
        for (const FLumenCard& C : Info.Cards)
        {
            W.WriteVec3(C.Center);
            W.WriteVec3(C.AxisX);
            W.WriteVec3(C.AxisY);
            W.WriteVec3(C.AxisZ);
            W.WriteVec3(C.Extent);
            W.WriteU8(C.DirectionAxis);
            W.WriteU8(C.Flags);
            W.WriteU8(0u);
            W.WriteU8(0u);
        }
        return true;
    }

    bool DecodeLumenCardInfo(const uint8* Data, size_t Size, FLumenCardInfo& OutInfo, FString& OutError)
    {
        OutInfo = FLumenCardInfo{};
        OutError.Reset();
        if (!Data || Size < 40u)
        {
            OutError = TEXT("Truncated LumenCard custom node payload");
            return false;
        }
        FByteReader R{Data, Size, 0u, true};
        const uint32 Magic = R.ReadU32();
        const uint32 Ver = R.ReadU32();
        if (!R.bOk || Magic != Magic_LumenCard || Ver != PayloadVersion)
        {
            OutError = TEXT("Invalid LumenCard custom node header or version");
            return false;
        }
        FLumenCardInfo Info;
        Info.MaxCards = R.ReadU32();
        Info.BoundsMin = R.ReadVec3();
        Info.BoundsMax = R.ReadVec3();
        const uint32 Count = R.ReadU32();
        if (!R.bOk || Count > KMaxLumenCards || R.Remaining() < static_cast<size_t>(Count) * 64u)
        {
            OutError = TEXT("Corrupt LumenCard count");
            return false;
        }
        Info.Cards.resize(Count);
        for (uint32 i = 0; i < Count; ++i)
        {
            FLumenCard& C = Info.Cards[i];
            C.Center = R.ReadVec3();
            C.AxisX = R.ReadVec3();
            C.AxisY = R.ReadVec3();
            C.AxisZ = R.ReadVec3();
            C.Extent = R.ReadVec3();
            C.DirectionAxis = R.ReadU8();
            C.Flags = R.ReadU8();
            (void)R.ReadU8();
            (void)R.ReadU8();
        }
        if (!R.bOk || R.Remaining() != 0u)
        {
            OutError = TEXT("Trailing or corrupt bytes in LumenCard custom node");
            return false;
        }
        OutInfo = std::move(Info);
        return true;
    }

    bool EncodeTagTable(const std::vector<FTagEntry>& Entries, TArray<uint8>& OutBytes, FString& OutError)
    {
        OutBytes.Reset();
        OutError.Reset();
        if (Entries.size() > KMaxTagEntries)
        {
            OutError = TEXT("Tag table custom node exceeds entry limit");
            return false;
        }
        size_t Est = 16u;
        for (const FTagEntry& E : Entries)
        {
            if (E.TargetName.size() > KMaxTagStringBytes || !IsValidTag(E.Tag.data(), E.Tag.size()))
            {
                OutError = TEXT("Invalid tag entry in tag table custom node");
                return false;
            }
            Est += 12u + E.TargetName.size() + E.Tag.size();
        }
        OutBytes.Reserve(static_cast<int32>(Est));
        FByteWriter W{OutBytes};
        W.WriteU32(Magic_Tags);
        W.WriteU32(PayloadVersion);
        W.WriteU32(static_cast<uint32>(Entries.size()));
        for (const FTagEntry& E : Entries)
        {
            W.WriteU8(static_cast<uint8>(E.TargetKind));
            W.WriteU8(0u);
            W.WriteU8(0u);
            W.WriteU8(0u);
            W.WriteStr(E.TargetName);
            W.WriteStr(E.Tag);
        }
        return true;
    }

    bool DecodeTagTable(const uint8* Data, size_t Size, std::vector<FTagEntry>& OutEntries, FString& OutError)
    {
        OutEntries.clear();
        OutError.Reset();
        if (!Data || Size < 12u)
        {
            OutError = TEXT("Truncated tag table custom node payload");
            return false;
        }
        FByteReader R{Data, Size, 0u, true};
        const uint32 Magic = R.ReadU32();
        const uint32 Ver = R.ReadU32();
        if (!R.bOk || Magic != Magic_Tags || Ver != PayloadVersion)
        {
            OutError = TEXT("Invalid tag table custom node header or version");
            return false;
        }
        const uint32 Count = R.ReadU32();
        if (!R.bOk || Count > KMaxTagEntries || R.Remaining() < static_cast<size_t>(Count) * 12u)
        {
            OutError = TEXT("Corrupt tag table entry count");
            return false;
        }
        std::vector<FTagEntry> Result;
        Result.reserve(Count);
        for (uint32 i = 0; i < Count; ++i)
        {
            FTagEntry E;
            E.TargetKind = static_cast<ETagTargetKind>(R.ReadU8());
            (void)R.ReadU8();
            (void)R.ReadU8();
            (void)R.ReadU8();
            E.TargetName = R.ReadStr(KMaxTagStringBytes);
            E.Tag = R.ReadStr(KMaxTagStringBytes);
            if (!R.bOk || !IsValidTag(E.Tag.data(), E.Tag.size()))
            {
                OutError = TEXT("Corrupt tag entry in tag table custom node");
                return false;
            }
            Result.push_back(std::move(E));
        }
        if (!R.bOk || R.Remaining() != 0u)
        {
            OutError = TEXT("Trailing or corrupt bytes in tag table custom node");
            return false;
        }
        OutEntries = std::move(Result);
        return true;
    }
}
