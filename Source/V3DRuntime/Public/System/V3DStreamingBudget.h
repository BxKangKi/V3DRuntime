// Copyright © 2026 BxKangKi. Licensed under the MIT License.
#pragma once

#include "CoreMinimal.h"

/** Admission covers disk reads, decoded payloads AND native finalization, not just workers. */
class V3DRUNTIME_API FV3DStreamingBudget
{
public:
    struct FLease
    {
        explicit FLease(int64 InBytes);
        ~FLease();
        FLease(const FLease&) = delete;
        FLease& operator=(const FLease&) = delete;
        const int64 Bytes;
    };
    using FPermit = TSharedPtr<FLease, ESPMode::ThreadSafe>;

    /** GT only. Queued entries contain metadata/callbacks only; no decoded assets or strong owner.
     * IsStillNeeded is an optional side-effect-free GT predicate for per-request cancellation.
     * Rejected requests are removed before callbacks run, including when every worker is busy. */
    static void Enqueue(UObject* Owner, TFunction<int64()> EstimateBytes,
        TFunction<void(FPermit)> Start, TFunction<void()> Reject,
        TFunction<bool()> IsStillNeeded = TFunction<bool()>());
    static void Shutdown();
    /** Clears the shutdown latch on module (re)startup (e.g. Live Coding / Hot Reload). */
    static void ResetForStartup();
    /** Ask the engine for a throttled, deferred GC after streaming releases strong references. */
    static void NotifyUnloaded();

    /** Aggregate time used by all scene actions in this frame. GT only. */
    static double RemainingSceneSeconds();
    static void ChargeSceneSeconds(double Seconds);
};

namespace V3DStreamingAdmissionPolicy
{
    // Bounded backfill keeps small loads moving without starving the oldest large request.
    template<typename EstimateAt>
    int32 FindRequest(const int32 Count, const int32 Active, const int32 Limit,
        const int64 Used, const int64 Budget, const int32 HeadBypasses, EstimateAt&& Estimate)
    {
        if (Count <= 0 || Active >= Limit) return INDEX_NONE;
        if (Active == 0) return 0; // An oversized request is permitted only in isolation.
        const int32 ScanCount = HeadBypasses >= 8 ? 1 : FMath::Min(Count, 64);
        for (int32 I = 0; I < ScanCount; ++I)
        {
            const int64 Bytes = Estimate(I);
            if (Bytes <= Budget && Used <= Budget - Bytes) return I;
        }
        return INDEX_NONE;
    }
}

/** Native-only coalescing clock. A cooldown must defer the last unload, never discard it. */
class FV3DStreamingReclaimSchedule
{
public:
    void Request(double Now)
    {
        if (bPending) return; // Continuous streaming cannot keep pushing the deadline back.
        bPending = true;
        DueSeconds = Now > NextAllowedSeconds ? Now : NextAllowedSeconds;
    }
    bool ConsumeIfDue(double Now)
    {
        if (!bPending || Now < DueSeconds) return false;
        bPending = false;
        NextAllowedSeconds = Now + 1.0;
        return true;
    }
    bool IsPending() const { return bPending; }
    void Reset() { bPending = false; DueSeconds = NextAllowedSeconds = 0.0; }
private:
    bool bPending = false;
    double DueSeconds = 0.0;
    double NextAllowedSeconds = 0.0;
};
