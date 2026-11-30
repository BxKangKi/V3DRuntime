// Copyright © 2026 BxKangKi. Licensed under the MIT License.

#pragma once

#include "CoreMinimal.h"
#include "Subsystems/WorldSubsystem.h"
#include "V3DAINavigationSubsystem.generated.h"

class AActor;
class UPrimitiveComponent;

/**
 * World-scoped NavMesh AI navigation subsystem (`UNavigationSystemV1` with ground-snap fallback).
 * Exposed to Lua via `nav.moveTo`, `nav.stop`, `nav.isMoving`, and `nav.findPath`.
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

    /** Starts or updates NavMesh-guided movement for a model/actor toward Destination. */
    bool MoveModelTo(uint32 ModelHandle, AActor* TargetActor, const FVector& Destination,
                     float SpeedCmPerSec = 350.0f, float AcceptanceRadiusCm = 75.0f);

    /** Stops active AI navigation for a model handle. */
    bool StopModel(uint32 ModelHandle);

    /** Returns true if the given model handle is currently following a navigation path. */
    bool IsModelMoving(uint32 ModelHandle) const;

    /** Returns true if the given actor is currently being driven by this navigation subsystem. */
    bool IsActorNavigating(const AActor* Actor) const;

    /** Computes a path from Start to Goal using UE5 NavMesh (with direct fallback if NavMesh is not yet built). */
    bool FindPath(const FVector& Start, const FVector& Goal, TArray<FVector>& OutPoints) const;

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
        float GroundOffsetZ = 0.0f;
    };

    TMap<uint32, FActiveNavAgent> ActiveAgents;
};
