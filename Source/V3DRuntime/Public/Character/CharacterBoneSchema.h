// Copyright © 2026 BxKangKi. Licensed under the MIT License.

/**
 * @file CharacterBoneSchema.h
 * Canonical character-bone schema shared by JSON validation, world baking, and runtime loading.
 */

#pragma once

#include "CoreMinimal.h"

class FJsonObject;
class USkeleton;
struct FReferenceSkeleton;

namespace CharacterBoneSchema
{
    /** Required core canonical humanoid bone keys that every character rig must map. */
    V3DRUNTIME_API const TArray<FName>& GetRequiredKeys();

    /** Optional canonical humanoid bone keys (eyes, jaw, chest/upperChest, neck, shoulders, toes, fingers). */
    V3DRUNTIME_API const TArray<FName>& GetOptionalKeys();

    /** All supported canonical humanoid bone keys (required + optional). */
    V3DRUNTIME_API const TArray<FName>& GetAllCanonicalKeys();

    /** Returns true when Key is a supported optional canonical bone key. */
    V3DRUNTIME_API bool IsOptionalKey(FName Key);

    /**
     * Validates a canonical-key -> source-bone JSON object and converts it to the source -> canonical
     * alias map required by glTFRuntime. Required keys must be non-empty; optional keys may be omitted
     * or left empty. Unknown keys or duplicate source mappings fail.
     */
    V3DRUNTIME_API bool BuildSourceToCanonicalMap(
        const TSharedPtr<FJsonObject>& BonesObject,
        TMap<FString, FString>& OutAliases,
        FString& OutError);

    /** Validates the internal source-bone -> canonical-key representation stored in built archives. */
    V3DRUNTIME_API bool ValidateSourceToCanonicalMap(
        const TMap<FString, FString>& Aliases,
        FString& OutError);

    /** Every required canonical bone must exist in the reference skeleton with Root as single root. */
    V3DRUNTIME_API bool ValidateCanonicalReferenceSkeleton(
        const FReferenceSkeleton& ReferenceSkeleton,
        FString& OutError);

    V3DRUNTIME_API bool ValidateCanonicalSkeleton(
        const USkeleton* Skeleton,
        FString& OutError);

    /**
     * Ensures the final runtime mesh preserves the canonical target skeleton hierarchy across all
     * mapped canonical bones, allowing intermediate optional bones (e.g. chest, upperChest, neck,
     * shoulders) to be omitted cleanly.
     */
    V3DRUNTIME_API bool ValidateCanonicalHierarchyMatches(
        const FReferenceSkeleton& Candidate,
        const FReferenceSkeleton& Target,
        FString& OutError);

    /**
     * The character bake copies canonical target rotations into the archived reference pose while
     * preserving the source rig's proportions. Reject stale archives whose mapped canonical rotations
     * no longer match the configured target skeleton instead of committing a visibly twisted mesh.
     */
    V3DRUNTIME_API bool ValidateCanonicalReferenceRotationsMatch(
        const FReferenceSkeleton& Candidate,
        const FReferenceSkeleton& Target,
        float ToleranceDegrees,
        FString& OutError);
}
