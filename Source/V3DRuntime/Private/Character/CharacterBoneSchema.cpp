// Copyright © 2026 BxKangKi. Licensed under the MIT License.

#include "Character/CharacterBoneSchema.h"

#include "ReferenceSkeleton.h"
#include "Animation/Skeleton.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"

namespace CharacterBoneSchema
{
    const TArray<FName>& GetRequiredKeys()
    {
        static const TArray<FName> Keys = {
            TEXT("Root"),
            TEXT("hips"),
            TEXT("spine"),
            TEXT("head"),
            TEXT("leftUpperLeg"),
            TEXT("leftLowerLeg"),
            TEXT("leftFoot"),
            TEXT("rightUpperLeg"),
            TEXT("rightLowerLeg"),
            TEXT("rightFoot"),
            TEXT("leftUpperArm"),
            TEXT("leftLowerArm"),
            TEXT("leftHand"),
            TEXT("rightUpperArm"),
            TEXT("rightLowerArm"),
            TEXT("rightHand")
        };
        return Keys;
    }

    const TArray<FName>& GetOptionalKeys()
    {
        static const TArray<FName> Keys = {
            TEXT("chest"),
            TEXT("upperChest"),
            TEXT("neck"),
            TEXT("leftEye"),
            TEXT("rightEye"),
            TEXT("jaw"),
            TEXT("leftShoulder"),
            TEXT("rightShoulder"),
            TEXT("leftToes"),
            TEXT("rightToes"),
            TEXT("leftThumbProximal"),
            TEXT("leftThumbIntermediate"),
            TEXT("leftThumbDistal"),
            TEXT("leftIndexProximal"),
            TEXT("leftIndexIntermediate"),
            TEXT("leftIndexDistal"),
            TEXT("leftMiddleProximal"),
            TEXT("leftMiddleIntermediate"),
            TEXT("leftMiddleDistal"),
            TEXT("leftRingProximal"),
            TEXT("leftRingIntermediate"),
            TEXT("leftRingDistal"),
            TEXT("leftLittleProximal"),
            TEXT("leftLittleIntermediate"),
            TEXT("leftLittleDistal"),
            TEXT("rightThumbProximal"),
            TEXT("rightThumbIntermediate"),
            TEXT("rightThumbDistal"),
            TEXT("rightIndexProximal"),
            TEXT("rightIndexIntermediate"),
            TEXT("rightIndexDistal"),
            TEXT("rightMiddleProximal"),
            TEXT("rightMiddleIntermediate"),
            TEXT("rightMiddleDistal"),
            TEXT("rightRingProximal"),
            TEXT("rightRingIntermediate"),
            TEXT("rightRingDistal"),
            TEXT("rightLittleProximal"),
            TEXT("rightLittleIntermediate"),
            TEXT("rightLittleDistal")
        };
        return Keys;
    }

    const TArray<FName>& GetAllCanonicalKeys()
    {
        static const TArray<FName> AllKeys = []()
        {
            TArray<FName> Combined;
            const TArray<FName>& Req = GetRequiredKeys();
            const TArray<FName>& Opt = GetOptionalKeys();
            Combined.Reserve(Req.Num() + Opt.Num());
            Combined.Append(Req);
            Combined.Append(Opt);
            return Combined;
        }();
        return AllKeys;
    }

    bool IsOptionalKey(const FName Key)
    {
        static const TSet<FName> OptionalSet = []()
        {
            TSet<FName> Set;
            for (const FName K : GetOptionalKeys()) Set.Add(K);
            return Set;
        }();
        return OptionalSet.Contains(Key);
    }

    bool BuildSourceToCanonicalMap(
        const TSharedPtr<FJsonObject>& BonesObject,
        TMap<FString, FString>& OutAliases,
        FString& OutError)
    {
        OutAliases.Reset();
        OutError.Reset();
        if (!BonesObject.IsValid())
        {
            OutError = TEXT("Character requires a Bones object.");
            return false;
        }

        const TArray<FName>& Required = GetRequiredKeys();
        const TArray<FName>& AllCanonical = GetAllCanonicalKeys();

        TSet<FString> AllowedStrings;
        AllowedStrings.Reserve(AllCanonical.Num());
        for (const FName Key : AllCanonical)
        {
            AllowedStrings.Add(Key.ToString());
        }

        for (const auto& Pair : BonesObject->Values)
        {
            const FString KeyStr(*Pair.Key);
            if (!AllowedStrings.Contains(KeyStr))
            {
                OutError = FString::Printf(
                    TEXT("Character Bones contains unsupported key '%s'. Canonical key names and case are fixed."),
                    *KeyStr);
                return false;
            }
        }

        TSet<FString> UsedSourceBones;
        UsedSourceBones.Reserve(AllCanonical.Num());

        // 1. Validate required keys (must be present and non-empty).
        for (const FName CanonicalKey : Required)
        {
            const FString Canonical = CanonicalKey.ToString();
            FString SourceBone;
            if (!BonesObject->TryGetStringField(Canonical, SourceBone))
            {
                OutError = FString::Printf(TEXT("Character Bones is missing required key '%s'."), *Canonical);
                return false;
            }
            SourceBone.TrimStartAndEndInline();
            if (SourceBone.IsEmpty())
            {
                OutError = FString::Printf(TEXT("Required character bone mapping '%s' cannot be empty."), *Canonical);
                return false;
            }
            if (UsedSourceBones.Contains(SourceBone))
            {
                OutError = FString::Printf(
                    TEXT("Character source bone '%s' is assigned to more than one canonical key."),
                    *SourceBone);
                return false;
            }
            UsedSourceBones.Add(SourceBone);
            OutAliases.Add(SourceBone, Canonical);
        }

        // 2. Map optional keys only when present and non-empty (omitted or "" is valid).
        for (const FName CanonicalKey : GetOptionalKeys())
        {
            const FString Canonical = CanonicalKey.ToString();
            if (!BonesObject->HasField(Canonical)) continue;

            FString SourceBone;
            if (!BonesObject->TryGetStringField(Canonical, SourceBone))
            {
                // Allow null for unmapped optional bones; reject other invalid JSON types.
                const TSharedPtr<FJsonValue>* RawVal = BonesObject->Values.Find(*Canonical);
                if (RawVal && RawVal->IsValid() && (*RawVal)->Type == EJson::Null) continue;
                OutError = FString::Printf(TEXT("Optional character bone mapping '%s' must be a string."), *Canonical);
                return false;
            }
            SourceBone.TrimStartAndEndInline();
            if (SourceBone.IsEmpty()) continue;

            if (UsedSourceBones.Contains(SourceBone))
            {
                OutError = FString::Printf(
                    TEXT("Character source bone '%s' is assigned to more than one canonical key."),
                    *SourceBone);
                return false;
            }
            UsedSourceBones.Add(SourceBone);
            OutAliases.Add(SourceBone, Canonical);
        }
        return true;
    }

    bool ValidateSourceToCanonicalMap(
        const TMap<FString, FString>& Aliases,
        FString& OutError)
    {
        OutError.Reset();
        const TArray<FName>& Required = GetRequiredKeys();
        const TArray<FName>& AllCanonical = GetAllCanonicalKeys();

        TSet<FString> AllowedCanonical;
        AllowedCanonical.Reserve(AllCanonical.Num());
        for (const FName Key : AllCanonical) AllowedCanonical.Add(Key.ToString());

        TSet<FString> SeenCanonical;
        SeenCanonical.Reserve(Aliases.Num());
        for (const TPair<FString, FString>& Pair : Aliases)
        {
            FString Source = Pair.Key.TrimStartAndEnd();
            FString Canonical = Pair.Value.TrimStartAndEnd();
            if (Source.IsEmpty() || Canonical.IsEmpty())
            {
                OutError = TEXT("Character bone aliases cannot contain empty source or canonical names.");
                return false;
            }
            if (!AllowedCanonical.Contains(Canonical))
            {
                OutError = FString::Printf(
                    TEXT("Character bone alias targets unsupported canonical key '%s'."), *Canonical);
                return false;
            }
            if (SeenCanonical.Contains(Canonical))
            {
                OutError = FString::Printf(
                    TEXT("Character canonical bone '%s' is mapped more than once."), *Canonical);
                return false;
            }
            SeenCanonical.Add(Canonical);
        }

        for (const FName RequiredKey : Required)
        {
            const FString RequiredCanonical = RequiredKey.ToString();
            if (!SeenCanonical.Contains(RequiredCanonical))
            {
                OutError = FString::Printf(
                    TEXT("Character bone alias map is missing required canonical key '%s'."), *RequiredCanonical);
                return false;
            }
        }
        return true;
    }

    bool ValidateCanonicalReferenceSkeleton(
        const FReferenceSkeleton& ReferenceSkeleton,
        FString& OutError)
    {
        OutError.Reset();
        if (ReferenceSkeleton.GetNum() <= 0)
        {
            OutError = TEXT("Character reference skeleton is empty.");
            return false;
        }

        const TArray<FName>& Required = GetRequiredKeys();
        for (const FName RequiredBone : Required)
        {
            const int32 BoneIndex = ReferenceSkeleton.FindBoneIndex(RequiredBone);
            if (BoneIndex == INDEX_NONE)
            {
                OutError = FString::Printf(
                    TEXT("Character skeleton is missing required canonical bone '%s'."),
                    *RequiredBone.ToString());
                return false;
            }
        }

        const int32 RootIndex = ReferenceSkeleton.FindBoneIndex(TEXT("Root"));
        if (RootIndex == INDEX_NONE || ReferenceSkeleton.GetParentIndex(RootIndex) != INDEX_NONE)
        {
            OutError = TEXT("Canonical character bone 'Root' must be the single root of the reference skeleton.");
            return false;
        }
        return true;
    }

    bool ValidateCanonicalSkeleton(const USkeleton* Skeleton, FString& OutError)
    {
        if (!IsValid(Skeleton))
        {
            OutError = TEXT("Character skeleton is invalid.");
            return false;
        }
        return ValidateCanonicalReferenceSkeleton(Skeleton->GetReferenceSkeleton(), OutError);
    }

    bool ValidateCanonicalHierarchyMatches(
        const FReferenceSkeleton& Candidate,
        const FReferenceSkeleton& Target,
        FString& OutError)
    {
        OutError.Reset();
        if (!ValidateCanonicalReferenceSkeleton(Candidate, OutError)) return false;
        if (!ValidateCanonicalReferenceSkeleton(Target, OutError)) return false;

        // Enforce strict ancestor matching on required core skeleton bones only.
        // Optional bones (e.g., upperChest, shoulders, eyes, jaw, fingers, toes) legitimately
        // vary in parenting across VRM/MMD/Mixamo/Blender rigs without breaking locomotion retargeting.
        TSet<FName> SharedCanonicalBones;
        const TArray<FName>& RequiredCanonical = GetRequiredKeys();
        SharedCanonicalBones.Reserve(RequiredCanonical.Num());
        for (const FName BoneName : RequiredCanonical)
        {
            if (Candidate.FindBoneIndex(BoneName) != INDEX_NONE
                && Target.FindBoneIndex(BoneName) != INDEX_NONE)
            {
                SharedCanonicalBones.Add(BoneName);
            }
        }

        auto FindNearestSharedCanonicalAncestor = [&SharedCanonicalBones](
            const FReferenceSkeleton& Skeleton, const int32 StartBoneIndex) -> FName
        {
            int32 ParentIdx = Skeleton.GetParentIndex(StartBoneIndex);
            int32 Guard = 0;
            while (ParentIdx != INDEX_NONE && ++Guard <= 256)
            {
                const FName ParentName = Skeleton.GetBoneName(ParentIdx);
                if (SharedCanonicalBones.Contains(ParentName))
                {
                    return ParentName;
                }
                ParentIdx = Skeleton.GetParentIndex(ParentIdx);
            }
            return NAME_None;
        };

        for (const FName BoneName : SharedCanonicalBones)
        {
            const int32 CandidateIndex = Candidate.FindBoneIndex(BoneName);
            const int32 TargetIndex = Target.FindBoneIndex(BoneName);
            const FName CandidateAncestor = FindNearestSharedCanonicalAncestor(Candidate, CandidateIndex);
            const FName TargetAncestor = FindNearestSharedCanonicalAncestor(Target, TargetIndex);
            if (CandidateAncestor != TargetAncestor)
            {
                OutError = FString::Printf(
                    TEXT("Canonical bone '%s' has canonical ancestor '%s' but the target skeleton requires '%s'."),
                    *BoneName.ToString(), *CandidateAncestor.ToString(), *TargetAncestor.ToString());
                return false;
            }
        }
        return true;
    }

    bool ValidateCanonicalReferenceRotationsMatch(
        const FReferenceSkeleton& Candidate,
        const FReferenceSkeleton& Target,
        const float ToleranceDegrees,
        FString& OutError)
    {
        OutError.Reset();
        if (!ValidateCanonicalReferenceSkeleton(Candidate, OutError)) return false;
        if (!ValidateCanonicalReferenceSkeleton(Target, OutError)) return false;

        const float SafeTolerance = FMath::Max(0.0f, ToleranceDegrees);
        const TArray<FTransform>& CandidatePose = Candidate.GetRefBonePose();
        const TArray<FTransform>& TargetPose = Target.GetRefBonePose();
        for (const FName BoneName : GetAllCanonicalKeys())
        {
            const int32 CandidateIndex = Candidate.FindBoneIndex(BoneName);
            const int32 TargetIndex = Target.FindBoneIndex(BoneName);
            if (CandidateIndex == INDEX_NONE || TargetIndex == INDEX_NONE) continue;

            const FQuat CandidateRotation = CandidatePose[CandidateIndex].GetRotation().GetNormalized();
            const FQuat TargetRotation = TargetPose[TargetIndex].GetRotation().GetNormalized();
            const double Dot = FMath::Clamp(
                static_cast<double>(FMath::Abs(CandidateRotation | TargetRotation)), 0.0, 1.0);
            const double AngularErrorDegrees = FMath::RadiansToDegrees(2.0 * FMath::Acos(Dot));
            if (!FMath::IsFinite(AngularErrorDegrees) || AngularErrorDegrees > SafeTolerance)
            {
                OutError = FString::Printf(
                    TEXT("Canonical bone '%s' reference rotation differs from the target by %.3f degrees."),
                    *BoneName.ToString(), AngularErrorDegrees);
                return false;
            }
        }
        return true;
    }

}
