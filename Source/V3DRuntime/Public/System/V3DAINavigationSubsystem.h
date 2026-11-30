// Copyright © 2026 BxKangKi. Licensed under the MIT License.

#pragma once

#include "CoreMinimal.h"
#include "Subsystems/WorldSubsystem.h"
#include "V3DAINavigationSubsystem.generated.h"

class AActor;
class UPrimitiveComponent;

/**
 * World-scoped AI navigation subsystem supporting:
 * 1. NavMesh-guided character/model movement (`UNavigationSystemV1` + ground-snap fallback).
 * 2. `#road`-constrained vehicle movement along meshes/materials tagged with `#road`.
 * Exposed directly to Lua (`nav.move_to`, `m.nav.move_to`, `nav.find_path`, etc.).
 */
UCLASS()
class V3DRUNTIME_API UV3DAINavigationSubsystem final : public UTickableWorldSubsystem
{
    GENERATED_BODY()

public:
    virtual void Deinitialize() override;
    virtual void Tick(float DeltaTime) override;
    virtual TStatId GetStatId() const override;
    virtual bool IsTickable() const override;

    /** Starts moving a model/actor along NavMesh (or strictly along `#road` surfaces when bRoadOnly is true). */
    bool MoveModelTo(uint32 ModelHandle, AActor* TargetActor, const FVector& Destination,
                     float SpeedCmPerSec = 350.0f, bool bRoadOnly = false, float AcceptanceRadiusCm = 75.0f);

    /** Stops active AI navigation for a model handle. */
    bool StopModel(uint32 ModelHandle);

    /** Returns true if the given model handle is currently following a navigation path. */
    bool IsModelMoving(uint32 ModelHandle) const;

    /** Computes a path from Start to Goal using UE5 NavMesh or the cached `#road` surface graph. */
    bool FindPath(const FVector& Start, const FVector& Goal, bool bRoadOnly, TArray<FVector>& OutPoints) const;

    /** Marks a component as contributing to NavMesh and refreshes NavigationSystem bounds. */
    static void RegisterNavMeshComponent(UPrimitiveComponent* Component, bool bWalkable);

private:
    struct FActiveNavAgent
    {
        uint32 ModelHandle = 0;
        TWeakObjectPtr<AActor> Actor;
        TArray<FVector> PathPoints;
        int32 CurrentWaypoint = 0;
        float SpeedCmPerSec = 350.0f;
        float AcceptanceRadiusCm = 75.0f;
        bool bRoadOnly = false;
    };

    struct FRoadNode
    {
        FVector Position = FVector::ZeroVector;
        FVector UpNormal = FVector::UpVector;
        TArray<int32> Neighbors;
    };

    void EnsureRoadGraphUpToDate() const;
    bool FindRoadPath(const FVector& Start, const FVector& Goal, TArray<FVector>& OutPoints) const;
    bool FindNavMeshPath(const FVector& Start, const FVector& Goal, TArray<FVector>& OutPoints) const;

    TMap<uint32, FActiveNavAgent> ActiveAgents;

    // Cached #road waypoint graph rebuilt lazily only when #road geometry changes.
    mutable uint32 CachedRoadVersion = 0;
    mutable TArray<FRoadNode> RoadNodes;
};
