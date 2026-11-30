// Copyright © 2026 BxKangKi. Licensed under the MIT License.
#include "System/V3DStreamingBudget.h"

#include "Containers/Ticker.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformTime.h"
#include "HAL/PlatformMemory.h"
#include "HAL/PlatformMisc.h"
#include "CoreGlobals.h"
#include "Engine/Engine.h"
#include "UObject/UObjectGlobals.h"
#include <atomic>

namespace V3DStreamingBudgetPrivate
{
    constexpr int64 MiB = 1024ll * 1024ll;
#if PLATFORM_ANDROID || PLATFORM_IOS
    constexpr int32 DefaultRequests = 2, DefaultBudget = 48;
    constexpr float DefaultSceneMs = 1.f;
#else
    constexpr int32 DefaultRequests = 0, DefaultBudget = 160;
    constexpr float DefaultSceneMs = 3.f;
#endif
    TAutoConsoleVariable<int32> MaxRequests(TEXT("gltfsim.Streaming.MaxResidentBuilds"), DefaultRequests,
        TEXT("End-to-end baked/entity load concurrency: 0 = cores - 1 (2..16), explicit 1..16. Memory budget still applies."), ECVF_Default);
    TAutoConsoleVariable<int32> BudgetMiB(TEXT("gltfsim.Streaming.BuildBudgetMiB"), DefaultBudget,
        TEXT("Estimated transient CPU admission budget. A single oversized request runs alone."), ECVF_Default);
    TAutoConsoleVariable<float> SceneMs(TEXT("gltfsim.Streaming.SceneFrameBudgetMs"), DefaultSceneMs,
        TEXT("Aggregate scene instance work per frame, across all actors (0.25..8 ms)."), ECVF_Default);
    TAutoConsoleVariable<int32> ForceGCOnUnload(TEXT("v3d.Streaming.ForceGCOnUnload"), 0,
        TEXT("If non-zero, force a throttled GC after streaming unloads even when physical memory is plentiful (0 = let UE incremental GC run)."), ECVF_Default);
    TAutoConsoleVariable<float> ReclaimCooldownSeconds(TEXT("v3d.Streaming.ReclaimCooldownSeconds"), 45.0f,
        TEXT("Minimum seconds between streaming-triggered GC passes (5..300 s)."), ECVF_Default);
#if PLATFORM_ANDROID || PLATFORM_IOS
    constexpr int32 DefaultLowMemGCThresholdMiB = 384;
#else
    constexpr int32 DefaultLowMemGCThresholdMiB = 1024;
#endif
    TAutoConsoleVariable<int32> LowMemoryGCThresholdMiB(TEXT("v3d.Streaming.LowMemoryGCThresholdMiB"), DefaultLowMemGCThresholdMiB,
        TEXT("Trigger a throttled GC on streaming unload only when available physical RAM drops below this MiB floor."), ECVF_Default);

    struct FPending
    {
        TWeakObjectPtr<UObject> Owner;
        TFunction<int64()> Estimate;
        TFunction<void(FV3DStreamingBudget::FPermit)> Start;
        TFunction<void()> Reject;
        TFunction<bool()> IsStillNeeded;
        int32 Bypasses = 0;
    };
    struct FState
    {
        TArray<FPending> Queue;
        int32 CancellationCursor = 0;
        std::atomic<int32> Active{0};
        std::atomic<int64> Bytes{0};
        FTSTicker::FDelegateHandle Ticker;
        FTSTicker::FDelegateHandle ReclaimTicker;
        FV3DStreamingReclaimSchedule ReclaimSchedule;
        double LastForcedGCSeconds = 0.0;
        bool bShutdown = false;
        uint64 Frame = MAX_uint64;
        double SceneSeconds = 0.0;
    };
    FState& State() { static FState Value; return Value; }

    bool TickReclaim(float)
    {
        check(IsInGameThread());
        FState& S = State();
        const double Now = FPlatformTime::Seconds();
        if (!S.bShutdown && GEngine && S.ReclaimSchedule.ConsumeIfDue(Now))
        {
            const double Cooldown = FMath::Clamp(static_cast<double>(ReclaimCooldownSeconds.GetValueOnGameThread()), 5.0, 300.0);
            if (!IsGarbageCollecting() && (S.LastForcedGCSeconds <= 0.0 || (Now - S.LastForcedGCSeconds) >= Cooldown))
            {
                bool bShouldForceGC = (ForceGCOnUnload.GetValueOnGameThread() != 0);
                if (!bShouldForceGC)
                {
                    const FPlatformMemoryStats MemStats = FPlatformMemory::GetStats();
                    const uint64 LowMemBytes = static_cast<uint64>(FMath::Clamp(LowMemoryGCThresholdMiB.GetValueOnGameThread(), 128, 8192)) * static_cast<uint64>(MiB);
                    if (MemStats.AvailablePhysical > 0 && MemStats.AvailablePhysical < LowMemBytes)
                    {
                        bShouldForceGC = true;
                    }
                }
                if (bShouldForceGC)
                {
                    S.LastForcedGCSeconds = Now;
                    GEngine->ForceGarbageCollection(false);
                }
            }
        }
        if (S.bShutdown || !S.ReclaimSchedule.IsPending())
        {
            S.ReclaimTicker.Reset();
            return false;
        }
        return true;
    }

    // Advance through the backlog even when every permit is held. Compact only this window and
    // remove dead entries before invoking callbacks, which can enqueue or shut down the pump.
    void RejectCancelledBatch(FState& S)
    {
        constexpr int32 MaxChecks = 64;
        const int32 First = S.Queue.IsValidIndex(S.CancellationCursor) ? S.CancellationCursor : 0;
        const int32 End = FMath::Min(S.Queue.Num(), First + MaxChecks);
        int32 Kept = First;
        TArray<FPending> Rejected;
        for (int32 Index = First; Index < End; ++Index)
        {
            auto& Entry = S.Queue[Index];
            if (!Entry.Owner.IsValid() || (Entry.IsStillNeeded && !Entry.IsStillNeeded()))
                Rejected.Add(MoveTemp(Entry));
            else
            {
                if (Kept != Index) S.Queue[Kept] = MoveTemp(Entry);
                ++Kept;
            }
        }
        if (Kept < End) S.Queue.RemoveAt(Kept, End - Kept, EAllowShrinking::No);
        S.CancellationCursor = Kept < S.Queue.Num() ? Kept : 0;
        for (auto& Entry : Rejected) if (Entry.Reject) Entry.Reject();
    }

    bool Tick(float)
    {
        check(IsInGameThread());
        FState& S = State();
        if (S.bShutdown) return false;
        const int32 Configured = MaxRequests.GetValueOnGameThread();
        const int32 Limit = Configured > 0 ? FMath::Clamp(Configured, 1, 16)
            : FMath::Clamp(FPlatformMisc::NumberOfCores() - 1, 2, 16);
        const int64 Budget = int64(FMath::Clamp(BudgetMiB.GetValueOnGameThread(), 32, 4096)) * MiB;
        const double Deadline = FPlatformTime::Seconds() + 0.001;
        int32 Examined = 0;
        // Fit ready work into spare memory, then drain for the oldest request after 8 bypasses.
        while (!S.bShutdown && !S.Queue.IsEmpty() && Examined++ < 64 && FPlatformTime::Seconds() < Deadline)
        {
            const int32 Active = S.Active.load();
            if (Active >= Limit) break;
            if (!S.Queue[0].Owner.IsValid()
                || (S.Queue[0].IsStillNeeded && !S.Queue[0].IsStillNeeded()))
            {
                FPending Dead = MoveTemp(S.Queue[0]);
                S.Queue.RemoveAt(0, 1, EAllowShrinking::No);
                if (Dead.Reject) Dead.Reject();
                continue;
            }
            const int64 Used = S.Bytes.load();
            int64 Estimate = 0;
            const int32 Index = V3DStreamingAdmissionPolicy::FindRequest(
                S.Queue.Num(), Active, Limit, Used, Budget, S.Queue[0].Bypasses,
                [&S, Deadline, &Estimate](const int32 I) -> int64
                {
                    if (FPlatformTime::Seconds() >= Deadline) return MAX_int64;
                    Estimate = S.Queue[I].Owner.IsValid() ? FMath::Max<int64>(MiB, S.Queue[I].Estimate()) : MiB;
                    return Estimate;
                });
            if (Index == INDEX_NONE) break;
            FPending Next = MoveTemp(S.Queue[Index]);
            S.Queue.RemoveAt(Index, 1, EAllowShrinking::No);
            if (!Next.Owner.IsValid() || (Next.IsStillNeeded && !Next.IsStillNeeded()))
            { if (Next.Reject) Next.Reject(); continue; }
            if (Index > 0) ++S.Queue[0].Bypasses;
            // With no active load, the policy admits the head without asking for its size.
            if (Active == 0) Estimate = FMath::Max<int64>(MiB, Next.Estimate());
            Next.Start(MakeShared<FV3DStreamingBudget::FLease, ESPMode::ThreadSafe>(Estimate));
        }
        if (S.bShutdown) return false;
        if (!S.Queue.IsEmpty()) RejectCancelledBatch(S);
        if (S.bShutdown) return false;
        if (S.Queue.IsEmpty())
        {
            S.CancellationCursor = 0;
            S.Queue.Empty();
            S.Ticker.Reset();
            return false;
        }
        return true;
    }
    FAutoConsoleCommand Dump(TEXT("gltfsim.Streaming.DumpBudget"),
        TEXT("Print queued/active baked/entity loads and their estimated transient CPU reservation."),
        FConsoleCommandDelegate::CreateLambda([]()
        {
            check(IsInGameThread());
            UE_LOG(LogTemp, Display, TEXT("V3D streaming: queued=%d active=%d reserved=%.1f MiB"),
                State().Queue.Num(), State().Active.load(), double(State().Bytes.load()) / MiB);
        }));
}

FV3DStreamingBudget::FLease::FLease(const int64 InBytes) : Bytes(InBytes)
{
    V3DStreamingBudgetPrivate::State().Active.fetch_add(1);
    V3DStreamingBudgetPrivate::State().Bytes.fetch_add(Bytes);
}
FV3DStreamingBudget::FLease::~FLease()
{
    // Last callback capture may be destroyed on a worker. Never touch UObjects/ticker here.
    V3DStreamingBudgetPrivate::State().Bytes.fetch_sub(Bytes);
    V3DStreamingBudgetPrivate::State().Active.fetch_sub(1);
}

void FV3DStreamingBudget::Enqueue(UObject* Owner, TFunction<int64()> EstimateBytes,
    TFunction<void(FPermit)> Start, TFunction<void()> Reject, TFunction<bool()> IsStillNeeded)
{
    check(IsInGameThread());
    using namespace V3DStreamingBudgetPrivate;
    FState& S = State();
    if (S.bShutdown || !IsValid(Owner) || !EstimateBytes || !Start || S.Queue.Num() >= 4096
        || (IsStillNeeded && !IsStillNeeded()))
    {
        if (Reject) Reject();
        return;
    }
    FPending Entry;
    Entry.Owner = Owner;
    Entry.Estimate = MoveTemp(EstimateBytes);
    Entry.Start = MoveTemp(Start);
    Entry.Reject = MoveTemp(Reject);
    Entry.IsStillNeeded = MoveTemp(IsStillNeeded);
    S.Queue.Add(MoveTemp(Entry));
    // A ticker, rather than an inline recursive pump, lets native callbacks fully unwind first.
    if (!S.Ticker.IsValid())
        S.Ticker = FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateStatic(&Tick));
}

void FV3DStreamingBudget::ResetForStartup()
{
    V3DStreamingBudgetPrivate::State().bShutdown = false;
}

void FV3DStreamingBudget::Shutdown()
{
    check(IsInGameThread());
    auto& S = V3DStreamingBudgetPrivate::State();
    S.bShutdown = true;
    S.CancellationCursor = 0;
    if (S.ReclaimTicker.IsValid()) FTSTicker::GetCoreTicker().RemoveTicker(S.ReclaimTicker);
    S.ReclaimTicker.Reset();
    S.ReclaimSchedule.Reset();
    S.LastForcedGCSeconds = 0.0;
    if (S.Ticker.IsValid()) FTSTicker::GetCoreTicker().RemoveTicker(S.Ticker);
    S.Ticker.Reset();
    auto Rejected = MoveTemp(S.Queue);
    S.Queue.Empty();
    for (auto& Entry : Rejected) if (Entry.Reject) Entry.Reject();
}

double FV3DStreamingBudget::RemainingSceneSeconds()
{
    check(IsInGameThread());
    auto& S = V3DStreamingBudgetPrivate::State();
    if (S.Frame != GFrameCounter) { S.Frame = GFrameCounter; S.SceneSeconds = 0.0; }
    return FMath::Max(0.0, double(FMath::Clamp(
        V3DStreamingBudgetPrivate::SceneMs.GetValueOnGameThread(), 0.25f, 8.0f)) * 0.001 - S.SceneSeconds);
}
void FV3DStreamingBudget::ChargeSceneSeconds(const double Seconds)
{
    RemainingSceneSeconds();
    V3DStreamingBudgetPrivate::State().SceneSeconds += FMath::Max(0.0, Seconds);
}

void FV3DStreamingBudget::NotifyUnloaded()
{
    check(IsInGameThread());
    using namespace V3DStreamingBudgetPrivate;
    auto& S = State();
    if (S.bShutdown) return;
    S.ReclaimSchedule.Request(FPlatformTime::Seconds());
    // Keep a trailing request even if unloading stops inside the cooldown. Run outside
    // component/native callbacks, without a full purge or a render/physics-thread flush.
    if (!S.ReclaimTicker.IsValid())
        S.ReclaimTicker = FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateStatic(&TickReclaim));
}

#if WITH_DEV_AUTOMATION_TESTS
#include "Misc/AutomationTest.h"
#include "Misc/ScopeExit.h"
#include "UObject/StrongObjectPtr.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FV3DBakedAdmissionTest,
    "V3DSimulator.Streaming.Memory.AdmissionLifetime",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FV3DBakedAdmissionTest::RunTest(const FString&)
{
    using namespace V3DStreamingBudgetPrivate;
    auto& S = State();
    if (S.bShutdown || S.Active.load() != 0 || !S.Queue.IsEmpty())
    {
        AddError(TEXT("Run admission test in an idle editor before world streaming."));
        return false;
    }
    const int32 OldMax = MaxRequests.GetValueOnGameThread();
    const int32 OldBudget = BudgetMiB.GetValueOnGameThread();
    MaxRequests.AsVariable()->Set(2, ECVF_SetByCode);
    BudgetMiB.AsVariable()->Set(32, ECVF_SetByCode);
    TStrongObjectPtr<UObject> Owner(NewObject<UObject>());
    TArray<FV3DStreamingBudget::FPermit> Held;
    ON_SCOPE_EXIT
    {
        Held.Empty();
        S.Queue.Empty();
        if (S.Ticker.IsValid()) FTSTicker::GetCoreTicker().RemoveTicker(S.Ticker);
        S.Ticker.Reset();
        MaxRequests.AsVariable()->Set(OldMax, ECVF_SetByCode);
        BudgetMiB.AsVariable()->Set(OldBudget, ECVF_SetByCode);
    };
    const auto Submit = [&](const int64 Bytes)
    {
        FV3DStreamingBudget::Enqueue(Owner.Get(), [Bytes]() { return Bytes; },
            [&Held](FV3DStreamingBudget::FPermit Permit) { Held.Add(MoveTemp(Permit)); },
            [this]() { AddError(TEXT("Unexpected admission rejection")); });
    };
    Submit(16 * MiB); Submit(16 * MiB); Submit(64 * MiB);
    // Detach the registered ticker before manually stepping the same production pump.
    FTSTicker::GetCoreTicker().RemoveTicker(S.Ticker);
    S.Ticker.Reset();
    Tick(0);
    TestEqual(TEXT("Two independent loads overlap"), Held.Num(), 2);
    TestEqual(TEXT("Large load waits before allocating any payload"), S.Queue.Num(), 1);
    FV3DStreamingBudget::FPermit NativeCopy = Held[0];
    Held.RemoveAt(0);
    TestEqual(TEXT("Native callback capture keeps its end-to-end reservation"), S.Active.load(), 2);
    NativeCopy.Reset();
    Tick(0);
    TestEqual(TEXT("Oversized load cannot overlap one remaining load"), S.Queue.Num(), 1);
    Held.Empty();
    Tick(0);
    TestEqual(TEXT("Oversized request runs alone without deadlock"), Held.Num(), 1);
    TestEqual(TEXT("Oversized request is fully charged"), S.Bytes.load(), int64(64 * MiB));
    Held.Empty();
    TestEqual(TEXT("Every reservation is released"), S.Bytes.load(), int64(0));

    Submit(16 * MiB); Submit(16 * MiB);
    if (S.Ticker.IsValid()) FTSTicker::GetCoreTicker().RemoveTicker(S.Ticker);
    S.Ticker.Reset();
    Tick(0);
    bool bNeeded = true;
    int32 Cancelled = 0;
    int32 Started = 0;
    FV3DStreamingBudget::Enqueue(Owner.Get(), []() { return MiB; },
        [&Started](FV3DStreamingBudget::FPermit) { ++Started; },
        [&Cancelled]() { ++Cancelled; }, [&bNeeded]() { return bNeeded; });
    if (S.Ticker.IsValid()) FTSTicker::GetCoreTicker().RemoveTicker(S.Ticker);
    S.Ticker.Reset();
    bNeeded = false;
    Tick(0);
    TestEqual(TEXT("Cancelled request rejects while every worker is occupied"), Cancelled, 1);
    TestEqual(TEXT("Cancelled payload never allocates"), Started, 0);
    TestTrue(TEXT("Cancellation releases queue captures before unrelated loads finish"), S.Queue.IsEmpty());
    Tick(0);
    TestEqual(TEXT("Cancellation completion is delivered exactly once"), Cancelled, 1);
    return true;
}
#endif
