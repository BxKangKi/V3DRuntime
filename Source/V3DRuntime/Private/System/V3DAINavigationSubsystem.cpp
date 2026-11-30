// Copyright © 2026 BxKangKi. Licensed under the MIT License.

#include "System/V3DAINavigationSubsystem.h"
#include "System/V3DTagSubsystem.h"
#include "Components/PrimitiveComponent.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "GameFramework/Character.h"
#include "GameFramework/CharacterMovementComponent.h"
#include "Algo/Reverse.h"
#include "NavigationPath.h"
#include "NavigationSystem.h"

void UV3DAINavigationSubsystem::Deinitialize()
{
    ActiveAgents.Empty();
    RoadNodes.Empty();
    CachedRoadVersion = 0;
    Super::Deinitialize();
}

TStatId UV3DAINavigationSubsystem::GetStatId() const
{
    RETURN_QUICK_DECLARE_CYCLE_STAT(UV3DAINavigationSubsystem, STATGROUP_Tickables);
}

bool UV3DAINavigationSubsystem::IsTickable() const
{
    return !ActiveAgents.IsEmpty() && GetWorld() != nullptr && !GetWorld()->bIsTearingDown;
}

void UV3DAINavigationSubsystem::RegisterNavMeshComponent(UPrimitiveComponent* Component, bool bWalkable)
{
    if (!IsValid(Component))
    {
        return;
    }
    Component->SetCanEverAffectNavigation(bWalkable);
    if (bWalkable)
    {
        FNavigationSystem::UpdateComponentData(*Component);
    }
}

void UV3DAINavigationSubsystem::EnsureRoadGraphUpToDate() const
{
    UWorld* World = GetWorld();
    if (!World)
    {
        return;
    }
    const UV3DTagSubsystem* TagSys = World->GetSubsystem<UV3DTagSubsystem>();
    if (!TagSys)
    {
        return;
    }
    const uint32 Version = TagSys->GetRoadGeometryVersion();
    if (Version == CachedRoadVersion)
    {
        return;
    }

    CachedRoadVersion = Version;
    RoadNodes.Reset();

    TArray<UPrimitiveComponent*> RoadComps;
    TagSys->GetComponentsWithTag(TEXT("#road"), RoadComps);
    if (RoadComps.IsEmpty())
    {
        return;
    }

    // Sample #road surfaces onto a compact grid (300cm spacing, capped to protect memory).
    constexpr float GridStepCm = 300.0f;
    constexpr int32 MaxRoadNodes = 2048;
    FCollisionQueryParams QueryParams(SCENE_QUERY_STAT(V3DRoadGraph), false);

    for (UPrimitiveComponent* Comp : RoadComps)
    {
        if (!IsValid(Comp) || RoadNodes.Num() >= MaxRoadNodes)
        {
            break;
        }
        const FBox Bounds = Comp->Bounds.GetBox();
        if (!Bounds.IsValid)
        {
            continue;
        }
        const float SizeX = FMath::Max(1.0f, Bounds.Max.X - Bounds.Min.X);
        const float SizeY = FMath::Max(1.0f, Bounds.Max.Y - Bounds.Min.Y);
        const int32 StepsX = FMath::Clamp(FMath::CeilToInt(SizeX / GridStepCm), 1, 32);
        const int32 StepsY = FMath::Clamp(FMath::CeilToInt(SizeY / GridStepCm), 1, 32);
        const float Dx = SizeX / static_cast<float>(StepsX);
        const float Dy = SizeY / static_cast<float>(StepsY);

        for (int32 ix = 0; ix < StepsX && RoadNodes.Num() < MaxRoadNodes; ++ix)
        {
            for (int32 iy = 0; iy < StepsY && RoadNodes.Num() < MaxRoadNodes; ++iy)
            {
                const float X = Bounds.Min.X + (static_cast<float>(ix) + 0.5f) * Dx;
                const float Y = Bounds.Min.Y + (static_cast<float>(iy) + 0.5f) * Dy;
                const FVector TraceStart(X, Y, Bounds.Max.Z + 120.0f);
                const FVector TraceEnd(X, Y, Bounds.Min.Z - 120.0f);
                FHitResult Hit;
                if (Comp->LineTraceComponent(Hit, TraceStart, TraceEnd, QueryParams) && Hit.ImpactNormal.Z > 0.55f)
                {
                    FRoadNode Node;
                    Node.Position = Hit.ImpactPoint;
                    Node.UpNormal = Hit.ImpactNormal.GetSafeNormal();
                    RoadNodes.Add(MoveTemp(Node));
                }
            }
        }
    }

    // Connect nearby #road nodes in O(N) via a 2D spatial hash grid (within 1.85 * GridStepCm).
    const double MaxLinkDist = static_cast<double>(GridStepCm) * 1.85;
    const double MaxLinkDistSq = MaxLinkDist * MaxLinkDist;
    const double InvCellSize = 1.0 / MaxLinkDist;
    TMap<FIntPoint, TArray<int32, TInlineAllocator<8>>> SpatialCells;
    SpatialCells.Reserve(RoadNodes.Num());
    for (int32 i = 0; i < RoadNodes.Num(); ++i)
    {
        const FVector& Pos = RoadNodes[i].Position;
        const FIntPoint Cell(
            FMath::FloorToInt(Pos.X * InvCellSize),
            FMath::FloorToInt(Pos.Y * InvCellSize));
        SpatialCells.FindOrAdd(Cell).Add(i);
    }
    for (int32 i = 0; i < RoadNodes.Num(); ++i)
    {
        const FVector& PosI = RoadNodes[i].Position;
        const FIntPoint BaseCell(
            FMath::FloorToInt(PosI.X * InvCellSize),
            FMath::FloorToInt(PosI.Y * InvCellSize));
        for (int32 dx = -1; dx <= 1; ++dx)
        {
            for (int32 dy = -1; dy <= 1; ++dy)
            {
                const auto* Bucket = SpatialCells.Find(FIntPoint(BaseCell.X + dx, BaseCell.Y + dy));
                if (!Bucket) continue;
                for (const int32 j : *Bucket)
                {
                    if (j <= i) continue;
                    const FVector Delta = RoadNodes[j].Position - PosI;
                    if (FMath::Abs(Delta.Z) <= 150.0 && Delta.SizeSquared() <= MaxLinkDistSq)
                    {
                        RoadNodes[i].Neighbors.Add(j);
                        RoadNodes[j].Neighbors.Add(i);
                    }
                }
            }
        }
    }
}

bool UV3DAINavigationSubsystem::FindRoadPath(const FVector& Start, const FVector& Goal, TArray<FVector>& OutPoints) const
{
    OutPoints.Reset();
    EnsureRoadGraphUpToDate();
    if (RoadNodes.IsEmpty())
    {
        return false;
    }

    auto FindNearestNode = [this](const FVector& Pt) -> int32
    {
        int32 BestIdx = INDEX_NONE;
        double BestDistSq = TNumericLimits<double>::Max();
        for (int32 i = 0; i < RoadNodes.Num(); ++i)
        {
            const double DistSq = FVector::DistSquared(Pt, RoadNodes[i].Position);
            if (DistSq < BestDistSq)
            {
                BestDistSq = DistSq;
                BestIdx = i;
            }
        }
        return BestIdx;
    };

    const int32 StartIdx = FindNearestNode(Start);
    const int32 GoalIdx = FindNearestNode(Goal);
    if (StartIdx == INDEX_NONE || GoalIdx == INDEX_NONE)
    {
        return false;
    }

    if (StartIdx == GoalIdx)
    {
        OutPoints.Add(RoadNodes[GoalIdx].Position);
        return true;
    }

    // O(E log N) binary-heap A* search over RoadNodes
    const int32 N = RoadNodes.Num();
    TArray<double> GScore;
    TArray<int32> CameFrom;
    TArray<uint8> Closed;
    GScore.Init(TNumericLimits<double>::Max(), N);
    CameFrom.Init(INDEX_NONE, N);
    Closed.Init(0, N);

    struct FOpenNode
    {
        int32 Index;
        double F;
    };
    const auto HeapLess = [](const FOpenNode& A, const FOpenNode& B) { return A.F < B.F; };

    TArray<FOpenNode> OpenHeap;
    OpenHeap.Reserve(N);
    GScore[StartIdx] = 0.0;
    OpenHeap.HeapPush(FOpenNode{ StartIdx, FVector::Dist(RoadNodes[StartIdx].Position, RoadNodes[GoalIdx].Position) }, HeapLess);

    bool bFound = false;
    while (!OpenHeap.IsEmpty())
    {
        FOpenNode Top;
        OpenHeap.HeapPop(Top, HeapLess, EAllowShrinking::No);
        const int32 Current = Top.Index;
        if (Closed[Current])
        {
            continue;
        }
        if (Current == GoalIdx)
        {
            bFound = true;
            break;
        }
        Closed[Current] = 1;
        for (const int32 Neighbor : RoadNodes[Current].Neighbors)
        {
            if (Closed[Neighbor])
            {
                continue;
            }
            const double TentativeG = GScore[Current] + FVector::Dist(RoadNodes[Current].Position, RoadNodes[Neighbor].Position);
            if (TentativeG < GScore[Neighbor])
            {
                CameFrom[Neighbor] = Current;
                GScore[Neighbor] = TentativeG;
                const double NewF = TentativeG + FVector::Dist(RoadNodes[Neighbor].Position, RoadNodes[GoalIdx].Position);
                OpenHeap.HeapPush(FOpenNode{ Neighbor, NewF }, HeapLess);
            }
        }
    }

    if (!bFound)
    {
        return false;
    }

    for (int32 Cur = GoalIdx; Cur != INDEX_NONE; Cur = CameFrom[Cur])
    {
        OutPoints.Add(RoadNodes[Cur].Position);
    }
    Algo::Reverse(OutPoints);
    return !OutPoints.IsEmpty();
}

bool UV3DAINavigationSubsystem::FindNavMeshPath(const FVector& Start, const FVector& Goal, TArray<FVector>& OutPoints) const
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

    // Fallback: direct ground-projected waypoint when NavMesh is still building.
    OutPoints.Add(Start);
    OutPoints.Add(Goal);
    return true;
}

bool UV3DAINavigationSubsystem::FindPath(const FVector& Start, const FVector& Goal, bool bRoadOnly, TArray<FVector>& OutPoints) const
{
    if (bRoadOnly)
    {
        return FindRoadPath(Start, Goal, OutPoints);
    }
    return FindNavMeshPath(Start, Goal, OutPoints);
}

bool UV3DAINavigationSubsystem::MoveModelTo(uint32 ModelHandle, AActor* TargetActor, const FVector& Destination,
                                            float SpeedCmPerSec, bool bRoadOnly, float AcceptanceRadiusCm)
{
    if (ModelHandle == 0 || !IsValid(TargetActor))
    {
        return false;
    }

    // Auto-enforce #road mode when the model carries the reserved #vehicle tag.
    if (!bRoadOnly)
    {
        if (const UV3DTagSubsystem* TagSys = GetWorld() ? GetWorld()->GetSubsystem<UV3DTagSubsystem>() : nullptr)
        {
            if (TagSys->HasAnyTag(ModelHandle, TEXT("#vehicle")))
            {
                bRoadOnly = true;
            }
        }
    }

    TArray<FVector> Path;
    if (!FindPath(TargetActor->GetActorLocation(), Destination, bRoadOnly, Path) || Path.IsEmpty())
    {
        return false;
    }

    FActiveNavAgent Agent;
    Agent.ModelHandle = ModelHandle;
    Agent.Actor = TargetActor;
    Agent.PathPoints = MoveTemp(Path);
    Agent.CurrentWaypoint = (Agent.PathPoints.Num() > 1) ? 1 : 0;
    Agent.SpeedCmPerSec = FMath::Clamp(SpeedCmPerSec, 10.0f, 10000.0f);
    Agent.AcceptanceRadiusCm = FMath::Max(15.0f, AcceptanceRadiusCm);
    Agent.bRoadOnly = bRoadOnly;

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
        FVector ToTarget = Target - CurPos;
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

            // Ground-snap along NavMesh / #road surface for smooth slope following.
            if (World)
            {
                FHitResult GroundHit;
                FCollisionQueryParams Params(SCENE_QUERY_STAT(V3DAINavGround), false, Actor);
                const FVector TraceTop(NextPos.X, NextPos.Y, CurPos.Z + 180.0f);
                const FVector TraceBottom(NextPos.X, NextPos.Y, CurPos.Z - 260.0f);
                if (World->LineTraceSingleByChannel(GroundHit, TraceTop, TraceBottom, ECC_Visibility, Params))
                {
                    NextPos.Z = GroundHit.ImpactPoint.Z;
                    if (Agent.bRoadOnly && GroundHit.ImpactNormal.Z > 0.55f)
                    {
                        const FVector SurfaceRight = FVector::CrossProduct(GroundHit.ImpactNormal, MoveDir).GetSafeNormal();
                        const FVector SurfaceForward = FVector::CrossProduct(SurfaceRight, GroundHit.ImpactNormal).GetSafeNormal();
                        TargetRot = FRotationMatrix::MakeFromXZ(SurfaceForward, GroundHit.ImpactNormal).Rotator();
                    }
                }
            }

            const float TurnRate = Agent.bRoadOnly ? 5.5f : 9.0f;
            const FRotator SmoothRot = FMath::RInterpTo(Actor->GetActorRotation(), TargetRot, ClampedDt, TurnRate);
            Actor->SetActorLocationAndRotation(NextPos, SmoothRot, false, nullptr, ETeleportType::TeleportPhysics);
        }
    }

    for (uint32 Key : CompletedOrInvalid)
    {
        ActiveAgents.Remove(Key);
    }
}
