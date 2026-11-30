// Copyright © 2026 BxKangKi. Licensed under the MIT License.

#include "System/V3DAINavigationSubsystem.h"

#include "Components/PrimitiveComponent.h"
#include "Engine/World.h"
#include "GameFramework/Character.h"
#include "GameFramework/CharacterMovementComponent.h"
#include "NavigationPath.h"
#include "NavigationSystem.h"

void UV3DAINavigationSubsystem::Deinitialize()
{
    ActiveAgents.Empty();
    Super::Deinitialize();
}

TStatId UV3DAINavigationSubsystem::GetStatId() const
{
    RETURN_QUICK_DECLARE_CYCLE_STAT(UV3DAINavigationSubsystem, STATGROUP_Tickables);
}

bool UV3DAINavigationSubsystem::IsTickable() const
{
    return !IsTemplate() && GetWorld() != nullptr && !ActiveAgents.IsEmpty();
}

void UV3DAINavigationSubsystem::RegisterNavMeshComponent(UPrimitiveComponent* Component, bool bWalkable)
{
    if (!IsValid(Component))
    {
        return;
    }
    Component->SetCanEverAffectNavigation(true);
    if (!bWalkable)
    {
        Component->bFillCollisionUnderneathForNavmesh = false;
    }
    if (UWorld* World = Component->GetWorld())
    {
        if (UNavigationSystemV1* NavSys = FNavigationSystem::GetCurrent<UNavigationSystemV1>(World))
        {
            NavSys->UpdateComponentInNavOctree(*Component);
        }
    }
}

bool UV3DAINavigationSubsystem::FindPath(const FVector& Start, const FVector& Goal, TArray<FVector>& OutPoints) const
{
    OutPoints.Reset();
    UWorld* World = GetWorld();
    if (!World)
    {
        return false;
    }

    if (UNavigationSystemV1* NavSys = FNavigationSystem::GetCurrent<UNavigationSystemV1>(World))
    {
        if (UNavigationPath* Path = NavSys->FindPathToLocationSynchronously(World, Start, Goal))
        {
            if (Path->IsValid() && Path->PathPoints.Num() > 0)
            {
                OutPoints = Path->PathPoints;
                return true;
            }
        }
    }

    // Fallback when NavMesh tile is not yet built.
    OutPoints.Add(Start);
    OutPoints.Add(Goal);
    return true;
}

bool UV3DAINavigationSubsystem::MoveModelTo(uint32 ModelHandle, AActor* TargetActor, const FVector& Destination,
                                            float SpeedCmPerSec, float AcceptanceRadiusCm)
{
    if (ModelHandle == 0 || !IsValid(TargetActor))
    {
        return false;
    }

    TArray<FVector> Path;
    if (!FindPath(TargetActor->GetActorLocation(), Destination, Path) || Path.IsEmpty())
    {
        return false;
    }

    const FActiveNavAgent* Existing = ActiveAgents.Find(ModelHandle);
    float GroundOffsetZ = (Existing && Existing->Actor.Get() == TargetActor) ? Existing->GroundOffsetZ : 0.0f;

    if (!TargetActor->IsA<ACharacter>())
    {
        if (UPrimitiveComponent* RootPrim = Cast<UPrimitiveComponent>(TargetActor->GetRootComponent()))
        {
            if (RootPrim->IsSimulatingPhysics())
            {
                RootPrim->SetPhysicsLinearVelocity(FVector::ZeroVector);
                RootPrim->SetPhysicsAngularVelocityInDegrees(FVector::ZeroVector);
                RootPrim->SetSimulatePhysics(false);
            }
        }
        if (!Existing || Existing->Actor.Get() != TargetActor)
        {
            const FBox Bounds = TargetActor->GetComponentsBoundingBox(false);
            if (Bounds.IsValid)
            {
                GroundOffsetZ = FMath::Clamp(static_cast<float>(TargetActor->GetActorLocation().Z - Bounds.Min.Z), 0.0f, 150.0f);
            }
        }
    }

    FActiveNavAgent Agent;
    Agent.ModelHandle = ModelHandle;
    Agent.Actor = TargetActor;
    Agent.PathPoints = MoveTemp(Path);
    Agent.CurrentWaypoint = (Agent.PathPoints.Num() > 1) ? 1 : 0;
    Agent.SpeedCmPerSec = FMath::Clamp(SpeedCmPerSec, 10.0f, 10000.0f);
    Agent.AcceptanceRadiusCm = FMath::Max(15.0f, AcceptanceRadiusCm);
    Agent.GroundOffsetZ = GroundOffsetZ;

    ActiveAgents.Add(ModelHandle, MoveTemp(Agent));
    return true;
}

bool UV3DAINavigationSubsystem::StopModel(uint32 ModelHandle)
{
    return ActiveAgents.Remove(ModelHandle) > 0;
}

bool UV3DAINavigationSubsystem::IsModelMoving(uint32 ModelHandle) const
{
    return ActiveAgents.Contains(ModelHandle);
}

bool UV3DAINavigationSubsystem::IsActorNavigating(const AActor* Actor) const
{
    if (!Actor || ActiveAgents.IsEmpty())
    {
        return false;
    }
    for (const TPair<uint32, FActiveNavAgent>& Pair : ActiveAgents)
    {
        if (Pair.Value.Actor.Get() == Actor)
        {
            return true;
        }
    }
    return false;
}

void UV3DAINavigationSubsystem::Tick(float DeltaTime)
{
    if (ActiveAgents.IsEmpty() || DeltaTime <= 0.0f)
    {
        return;
    }

    const float ClampedDt = FMath::Min(DeltaTime, 0.1f);
    UWorld* World = GetWorld();
    TArray<uint32> CompletedOrInvalid;

    for (auto& Pair : ActiveAgents)
    {
        FActiveNavAgent& Agent = Pair.Value;
        AActor* Actor = Agent.Actor.Get();
        if (!IsValid(Actor) || Agent.CurrentWaypoint >= Agent.PathPoints.Num())
        {
            CompletedOrInvalid.Add(Pair.Key);
            continue;
        }

        const FVector CurPos = Actor->GetActorLocation();
        const FVector Target = Agent.PathPoints[Agent.CurrentWaypoint];
        const FVector ToTarget = Target - CurPos;
        const FVector PlanarDelta(ToTarget.X, ToTarget.Y, 0.0);
        const double PlanarDist = PlanarDelta.Size();

        if (PlanarDist <= static_cast<double>(Agent.AcceptanceRadiusCm))
        {
            ++Agent.CurrentWaypoint;
            if (Agent.CurrentWaypoint >= Agent.PathPoints.Num())
            {
                CompletedOrInvalid.Add(Pair.Key);
            }
            continue;
        }

        const FVector MoveDir = PlanarDelta / PlanarDist;
        const float StepDist = FMath::Min(static_cast<float>(PlanarDist), Agent.SpeedCmPerSec * ClampedDt);

        if (ACharacter* Character = Cast<ACharacter>(Actor))
        {
            if (UCharacterMovementComponent* MoveComp = Character->GetCharacterMovement())
            {
                MoveComp->bRunPhysicsWithNoController = true;
                MoveComp->MaxWalkSpeed = Agent.SpeedCmPerSec;
                Character->AddMovementInput(MoveDir, 1.0f);
            }
            const FRotator DesiredRot = MoveDir.Rotation();
            const FRotator SmoothRot = FMath::RInterpTo(Actor->GetActorRotation(), FRotator(0.0, DesiredRot.Yaw, 0.0), ClampedDt, 8.0f);
            Actor->SetActorRotation(SmoothRot);
        }
        else
        {
            FVector NextPos = CurPos + MoveDir * StepDist;
            FRotator TargetRot = MoveDir.Rotation();

            if (World)
            {
                FHitResult GroundHit;
                FCollisionQueryParams Params(SCENE_QUERY_STAT(V3DAINavGround), false, Actor);
                const FVector TraceTop(NextPos.X, NextPos.Y, CurPos.Z + 240.0f);
                const FVector TraceBottom(NextPos.X, NextPos.Y, CurPos.Z - 420.0f);
                if (World->LineTraceSingleByChannel(GroundHit, TraceTop, TraceBottom, ECC_Visibility, Params))
                {
                    const double TargetZ = GroundHit.ImpactPoint.Z + static_cast<double>(Agent.GroundOffsetZ);
                    NextPos.Z = FMath::FInterpTo(CurPos.Z, TargetZ, ClampedDt, 12.0);
                    if (GroundHit.ImpactNormal.Z > 0.65f)
                    {
                        const FVector SurfaceRight = FVector::CrossProduct(GroundHit.ImpactNormal, MoveDir).GetSafeNormal();
                        const FVector SurfaceForward = FVector::CrossProduct(SurfaceRight, GroundHit.ImpactNormal).GetSafeNormal();
                        FRotator SlopeRot = FRotationMatrix::MakeFromXZ(SurfaceForward, GroundHit.ImpactNormal).Rotator();
                        SlopeRot.Pitch = FMath::Clamp(SlopeRot.Pitch, -25.0, 25.0);
                        SlopeRot.Roll  = FMath::Clamp(SlopeRot.Roll, -25.0, 25.0);
                        TargetRot = SlopeRot;
                    }
                }
            }

            const FRotator SmoothRot = FMath::RInterpTo(Actor->GetActorRotation(), TargetRot, ClampedDt, 6.0f);
            Actor->SetActorLocationAndRotation(NextPos, SmoothRot, false, nullptr, ETeleportType::TeleportPhysics);
        }
    }

    for (uint32 Key : CompletedOrInvalid)
    {
        ActiveAgents.Remove(Key);
    }
}
