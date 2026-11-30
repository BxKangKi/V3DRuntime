// Copyright © 2026 BxKangKi. Licensed under the MIT License.
// Copyright © 2026 Epic Games, Inc. All rights reserved.

/**
 * File role: V3DRuntimeSafety.cpp
 * Role: Defines this source unit's responsibility within V3DSimulator.
 * Key responsibilities: Implements the behavior exposed by this source unit's public API.
 * UObject and Actor access stays on the game thread; worker tasks receive detached native data only.
 */

/**
 * @file V3DRuntimeSafety.cpp
 * @brief Bounded-parallel mesh scheduling, exclusive parser/cache barriers, and session quarantine.
 */
#include "System/V3DRuntimeSafety.h"
#include "HAL/CriticalSection.h"
#include "HAL/FileManager.h"
#include "HAL/IConsoleManager.h"

#include "Async/Async.h"
#include "Async/TaskGraphInterfaces.h"
#include "Containers/Ticker.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformMisc.h"
#include "HAL/PlatformTime.h"
#include "HAL/ThreadSafeCounter.h"
#include "Misc/ScopeExit.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Misc/ScopeLock.h"
#include "System/GlbValidation.h"
#include "System/SafeFileIO.h"
#include "System/SimulatorFileServices.h"
#include "UObject/StrongObjectPtr.h"
#include "glTFRuntimeAsset.h"
#include "glTFRuntimeParser.h"

namespace V3DRuntimeSafetyPrivate
{
    /** One native operation waiting for a slot. Queue state is game-thread-only. */
    struct FQueuedOperation
    {
        uint64 Ticket = 0;
        TWeakObjectPtr<UObject> Owner;
        TWeakObjectPtr<UglTFRuntimeAsset> Asset;
        FString Label;
        FV3DRuntimeSafety::FQueuedStart Start;
        FV3DRuntimeSafety::FRejected Rejected;
        bool bExclusive = false;
    };

    /** Metadata retained while one native operation owns a slot. */
    struct FActiveOperation
    {
        FActiveOperation(
            const uint64 InTicket,
            UObject* InOwner,
            UglTFRuntimeAsset* InAsset,
            FString InLabel,
            const double InStartedAtSeconds,
            const bool bInExclusive)
            : Ticket(InTicket)
            , Owner(InOwner)
            , Asset(InAsset)
            , Label(MoveTemp(InLabel))
            , StartedAtSeconds(InStartedAtSeconds)
            , bExclusive(bInExclusive)
        {
        }

        uint64 Ticket = 0;
        // Once native work starts, both UObjects must outlive every plugin callback. Queued jobs
        // remain weak so cancellation can discard them, but active jobs deliberately become strong.
        TStrongObjectPtr<UObject> Owner;
        TStrongObjectPtr<UglTFRuntimeAsset> Asset;
        FString Label;
        double StartedAtSeconds = 0.0;
        bool bExclusive = false;
    };

    /**
     * A strong reference is required while the original actor/action is dropping its UPROPERTY.
     * The reference is released only after ClearCache has run on the game thread.
     */
    struct FPendingAssetRelease
    {
        explicit FPendingAssetRelease(UglTFRuntimeAsset* InAsset)
            : Asset(InAsset)
        {
        }

        TStrongObjectPtr<UglTFRuntimeAsset> Asset;
    };

    struct FFailureRecord
    {
        int32 Count = 0;
        FString LastReason;
        int64 FileSize = INDEX_NONE;
        FDateTime Timestamp;
    };

    void CaptureSourceFingerprint(const FString& NormalizedPath, int64& OutFileSize, FDateTime& OutTimestamp)
    {
        OutFileSize = IFileManager::Get().FileSize(*NormalizedPath);
        OutTimestamp = OutFileSize == INDEX_NONE
            ? FDateTime()
            : IFileManager::Get().GetTimeStamp(*NormalizedPath);
    }

    bool HasSourceFingerprintChanged(const FString& NormalizedPath, const FFailureRecord& Record)
    {
        // URI-style runtime references do not have a disk fingerprint. Their records are cleared on
        // success or by an explicit retry, while real source GLBs are invalidated automatically
        // after the author edits/replaces the file.
        if (NormalizedPath.StartsWith(TEXT("v3d://"), ESearchCase::CaseSensitive))
        {
            return false;
        }

        int64 CurrentSize = INDEX_NONE;
        FDateTime CurrentTimestamp;
        CaptureSourceFingerprint(NormalizedPath, CurrentSize, CurrentTimestamp);
        return CurrentSize != Record.FileSize || CurrentTimestamp != Record.Timestamp;
    }

    struct FState
    {
        // Parser construction, synchronous loads and cache teardown remain globally exclusive.
        // Independent RuntimeLOD mesh finalizers are counted separately and may run in parallel.
        // The mutex protects only coordinator state; it is never held while third-party code executes.
        FCriticalSection NativeGateLock;
        enum class ENativePhase : uint8 { Idle, ParserCreation, MeshOperation, QueuedExclusive, SynchronousOperation, CacheClear };
        ENativePhase NativePhase = ENativePhase::Idle;
        // RuntimeLOD finalizers use independent parser/build contexts and may execute concurrently.
        // Parser creation, synchronous plugin calls, and cache teardown remain exclusive against all
        // mesh finalizers to preserve the original safety boundary around shared plugin state.
        int32 ActiveMeshOperations = 0;

        // Failure records are queried by both game and worker threads.
        FCriticalSection FailureLock;
        TMap<FString, FFailureRecord> Failures;

        // Control flags are read by both game-thread and worker-thread entry points.
        FThreadSafeCounter CircuitOpenFlag;
        FThreadSafeCounter ShuttingDownFlag;
        FCriticalSection ControlLock;
        FString CircuitReason;

        // Everything below is game-thread-only. Keeping a single owning thread avoids a second
        // synchronization layer around UObject weak/strong pointer transitions and callbacks.
        TArray<FQueuedOperation> Queue;
        TMap<uint64, FActiveOperation> ActiveOperations;
        TArray<FPendingAssetRelease> PendingAssetReleases;
        uint64 NextTicket = 1;
        bool bPumpingQueue = false;
        bool bProcessingAssetReleases = false;
        bool bPumpBudgetActive = false;
        int32 PumpActionsRemaining = 0;
        double PumpDeadlineSeconds = 0.0;
        FTSTicker::FDelegateHandle DeferredPumpHandle;
        FTSTicker::FDelegateHandle WatchdogHandle;
        TMap<uint64, FTSTicker::FDelegateHandle> DeferredCompletions;
    };

    FState& GetState()
    {
        static FState State;
        return State;
    }

    FString NormalizeFailureKey(const FString& SourceOrReference)
    {
        FString Clean = SourceOrReference.TrimStartAndEnd();
        if (Clean.StartsWith(TEXT("v3d://"), ESearchCase::CaseSensitive))
        {
            Clean.ToLowerInline();
            return Clean;
        }
        return GlbValidation::NormalizePath(Clean);
    }

    constexpr int32 MaximumQueuedOperations = 4096;

    TAutoConsoleVariable<int32> CVarMaximumConcurrentNativeOperations(
        TEXT("gltfsim.Streaming.MaxConcurrentMeshBuilds"),
        0,
        TEXT("Maximum number of independent baked RuntimeLOD glTFRuntime mesh finalizers. ")
        TEXT("0 = auto (physical cores - 1, clamped to 1..8); explicit values clamp to 1..16."),
        ECVF_Default);

    int32 GetMaximumConcurrentNativeOperations()
    {
        const int32 Configured = CVarMaximumConcurrentNativeOperations.GetValueOnGameThread();
        if (Configured > 0)
        {
            return FMath::Clamp(Configured, 1, 16);
        }
        return FMath::Clamp(FPlatformMisc::NumberOfCores() - 1, 2, 12);
    }

    bool IsShuttingDown()
    {
        return GetState().ShuttingDownFlag.GetValue() != 0;
    }

    constexpr int32 MaximumCoordinatorActionsPerPump = 24;
    constexpr double CoordinatorPumpBudgetSeconds = 0.0025;

    /** Nested completion/release callbacks share the current game-thread drain budget. */
    class FScopedPumpBudget
    {
    public:
        FScopedPumpBudget()
        {
            FState& State = GetState();
            bOwnsBudget = !State.bPumpBudgetActive;
            if (bOwnsBudget)
            {
                State.bPumpBudgetActive = true;
                State.PumpActionsRemaining = MaximumCoordinatorActionsPerPump;
                State.PumpDeadlineSeconds = FPlatformTime::Seconds() + CoordinatorPumpBudgetSeconds;
            }
        }
        ~FScopedPumpBudget()
        {
            if (bOwnsBudget) GetState().bPumpBudgetActive = false;
        }
    private:
        bool bOwnsBudget = false;
    };

    bool HasPumpBudget()
    {
        const FState& State = GetState();
        // Module shutdown must finish without requiring another engine/ticker frame.
        return IsShuttingDown() || !State.bPumpBudgetActive
            || (State.PumpActionsRemaining > 0 && FPlatformTime::Seconds() < State.PumpDeadlineSeconds);
    }

    void ChargePumpAction()
    {
        if (!IsShuttingDown()) --GetState().PumpActionsRemaining;
    }

    void ScheduleDeferredPump_GameThread(void (*Pump)())
    {
        check(IsInGameThread());
        FState& State = GetState();
        if (IsShuttingDown() || State.DeferredPumpHandle.IsValid()) return;
        State.DeferredPumpHandle = FTSTicker::GetCoreTicker().AddTicker(
            FTickerDelegate::CreateLambda([Pump](float)
            {
                GetState().DeferredPumpHandle.Reset();
                if (!IsShuttingDown()) Pump();
                return false;
            }), 0.0f);
    }

    void QueueCompletion_GameThread(const uint64 Ticket)
    {
        check(IsInGameThread());
        FState& State = GetState();
        if (Ticket == 0 || !State.ActiveOperations.Contains(Ticket)) return;
        // Recheck here, not on the worker: shutdown can start before its GT task runs.
        if (IsShuttingDown())
        {
            FV3DRuntimeSafety::CompleteOperation(Ticket);
            return;
        }
        if (State.DeferredCompletions.Contains(Ticket)) return;
        const FTSTicker::FDelegateHandle Handle = FTSTicker::GetCoreTicker().AddTicker(
            FTickerDelegate::CreateLambda([Ticket](float)
            {
                GetState().DeferredCompletions.Remove(Ticket);
                FV3DRuntimeSafety::CompleteOperation(Ticket);
                return false;
            }), 0.0f);
        State.DeferredCompletions.Add(Ticket, Handle);
    }

    void DrainDeferredCompletions_GameThread()
    {
        check(IsInGameThread());
        // Shutdown pumps TaskGraph but there may never be another ticker frame.
        // Detach first, so completion/cancellation cannot mutate this iteration.
        TMap<uint64, FTSTicker::FDelegateHandle> Pending = MoveTemp(GetState().DeferredCompletions);
        GetState().DeferredCompletions.Reset();
        for (const TPair<uint64, FTSTicker::FDelegateHandle>& Pair : Pending)
        {
            FTSTicker::GetCoreTicker().RemoveTicker(Pair.Value);
            FV3DRuntimeSafety::CompleteOperation(Pair.Key);
        }
    }

    bool IsCircuitOpen(FString* OutReason = nullptr)
    {
        FState& State = GetState();
        const bool bOpen = State.CircuitOpenFlag.GetValue() != 0;
        if (bOpen && OutReason)
        {
            FScopeLock ControlScope(&State.ControlLock);
            *OutReason = State.CircuitReason;
        }
        return bOpen;
    }

    void OpenCircuit(const FString& Reason)
    {
        FState& State = GetState();
        {
            FScopeLock ControlScope(&State.ControlLock);
            State.CircuitReason = Reason.Left(2048);
        }
        if (State.CircuitOpenFlag.GetValue() == 0)
        {
            State.CircuitOpenFlag.Increment();
        }
    }

    void RejectOperation(FQueuedOperation& Operation, const FString& Reason)
    {
        if (Operation.Rejected)
        {
            Operation.Rejected(Reason);
        }
    }

    bool IsAssetActive(const FState& State, const UglTFRuntimeAsset* Asset)
    {
        if (!Asset)
        {
            return false;
        }

        for (const TPair<uint64, FActiveOperation>& Pair : State.ActiveOperations)
        {
            if (Pair.Value.Asset.Get() == Asset)
            {
                return true;
            }
        }
        return false;
    }

    bool IsAssetPendingRelease(const FState& State, const UglTFRuntimeAsset* Asset)
    {
        if (!Asset)
        {
            return false;
        }

        for (const FPendingAssetRelease& Pending : State.PendingAssetReleases)
        {
            if (Pending.Asset.Get() == Asset)
            {
                return true;
            }
        }
        return false;
    }

    /** Moves matching queue entries out before invoking rejection callbacks, avoiding re-entrant mutation. */
    TArray<FQueuedOperation> RemoveQueuedOperationsForOwner(FState& State, const UObject* Owner)
    {
        TArray<FQueuedOperation> Removed;
        if (!Owner)
        {
            return Removed;
        }

        for (int32 Index = State.Queue.Num() - 1; Index >= 0; --Index)
        {
            if (State.Queue[Index].Owner.Get() == Owner)
            {
                Removed.Add(MoveTemp(State.Queue[Index]));
                State.Queue.RemoveAtSwap(Index, 1, EAllowShrinking::No);
            }
        }
        return Removed;
    }

    /** Moves every queued operation for one asset out before callbacks are invoked. */
    TArray<FQueuedOperation> RemoveQueuedOperationsForAsset(FState& State, const UglTFRuntimeAsset* Asset)
    {
        TArray<FQueuedOperation> Removed;
        if (!Asset)
        {
            return Removed;
        }

        for (int32 Index = State.Queue.Num() - 1; Index >= 0; --Index)
        {
            if (State.Queue[Index].Asset.Get() == Asset)
            {
                Removed.Add(MoveTemp(State.Queue[Index]));
                State.Queue.RemoveAtSwap(Index, 1, EAllowShrinking::No);
            }
        }
        return Removed;
    }

    bool TryEnterNativePhase(const FState::ENativePhase Phase)
    {
        FState& State = GetState();
        FScopeLock Lock(&State.NativeGateLock);

        if (Phase == FState::ENativePhase::MeshOperation)
        {
            // Every baked finalizer owns a distinct UglTFRuntimeAsset/parser. Allow several of those
            // independent contexts to build at once, but never overlap an exclusive parser/cache
            // phase. Global concurrency is bounded again by PumpQueue_GameThread().
            if (State.NativePhase != FState::ENativePhase::Idle)
            {
                return false;
            }
            ++State.ActiveMeshOperations;
            return true;
        }

        if (State.NativePhase != FState::ENativePhase::Idle || State.ActiveMeshOperations > 0)
        {
            return false;
        }
        State.NativePhase = Phase;
        return true;
    }

    void LeaveNativePhase(const FState::ENativePhase Phase)
    {
        FState& State = GetState();
        FScopeLock Lock(&State.NativeGateLock);
        if (Phase == FState::ENativePhase::MeshOperation)
        {
            ensureMsgf(State.ActiveMeshOperations > 0, TEXT("glTFRuntime mesh-operation gate underflow"));
            State.ActiveMeshOperations = FMath::Max(0, State.ActiveMeshOperations - 1);
            return;
        }

        ensureMsgf(State.NativePhase == Phase, TEXT("glTFRuntime native gate phase mismatch"));
        if (State.NativePhase == Phase)
        {
            State.NativePhase = FState::ENativePhase::Idle;
        }
    }

    bool IsNativeGateIdle()
    {
        FState& State = GetState();
        FScopeLock Lock(&State.NativeGateLock);
        return State.NativePhase == FState::ENativePhase::Idle;
    }

    /** Worker-thread RAII token for the single process-wide native gate. */
    class FParserCreationSlot
    {
    public:
        bool Acquire()
        {
            while (!IsShuttingDown() && !IsCircuitOpen())
            {
                if (TryEnterNativePhase(FState::ENativePhase::ParserCreation))
                {
                    bHeld = true;
                    return true;
                }

                // Parser creation is already performed on the shared worker pool. A short sleep
                // avoids a hot spin while preserving cancellation/shutdown responsiveness.
                FPlatformProcess::SleepNoStats(0.001f);
            }
            return false;
        }

        ~FParserCreationSlot()
        {
            Release();
        }

        void Release()
        {
            if (!bHeld) return;
            LeaveNativePhase(FState::ENativePhase::ParserCreation);
            bHeld = false;
        }

    private:
        bool bHeld = false;
    };
}

TSharedPtr<FglTFRuntimeParser> FV3DRuntimeSafety::CreateParserSafely(
    const FString& FilePath,
    const FglTFRuntimeConfig& Config,
    FString* OutError)
{
    if (OutError)
    {
        OutError->Reset();
    }

    auto Fail = [OutError](const FString& Reason) -> TSharedPtr<FglTFRuntimeParser>
    {
        if (OutError)
        {
            *OutError = Reason;
        }
        return nullptr;
    };

    if (IsInGameThread())
    {
        const FString Reason = TEXT("glTFRuntime parser construction was requested on the game thread");
        UE_LOG(LogTemp, Error, TEXT("%s: %s"), *Reason, *FilePath);
        return Fail(Reason);
    }

    FString CoordinatorReason;
    if (V3DRuntimeSafetyPrivate::IsShuttingDown())
    {
        const FString Reason = TEXT("glTFRuntime coordinator is shutting down");
        UE_LOG(LogTemp, Warning, TEXT("Refused glTFRuntime parser construction during shutdown: %s"), *FilePath);
        return Fail(Reason);
    }
    if (V3DRuntimeSafetyPrivate::IsCircuitOpen(&CoordinatorReason))
    {
        const FString Reason = FString::Printf(TEXT("glTFRuntime safety circuit is open: %s"), *CoordinatorReason);
        UE_LOG(LogTemp, Error,
            TEXT("Refused glTFRuntime parser because the safety circuit is open. Path=%s Reason=%s"),
            *FilePath,
            *CoordinatorReason);
        return Fail(Reason);
    }

    FString QuarantineReason;
    if (IsPathQuarantined(FilePath, &QuarantineReason))
    {
        const FString Reason = FString::Printf(TEXT("source is quarantined from an earlier failure: %s"), *QuarantineReason);
        UE_LOG(LogTemp, Error, TEXT("Refused quarantined glTF file. Path=%s Reason=%s"),
            *FilePath,
            *QuarantineReason);
        return Fail(Reason);
    }

    V3DRuntimeSafetyPrivate::FParserCreationSlot ParserSlot;
    if (!ParserSlot.Acquire())
    {
        return Fail(TEXT("glTFRuntime parser gate could not be acquired"));
    }

    // Each request creates a distinct parser and mutable cache. The single construction slot avoids
    // overlapping large native allocations while map startup discovers several independent GLBs.
    if (V3DRuntimeSafetyPrivate::IsShuttingDown() ||
        V3DRuntimeSafetyPrivate::IsCircuitOpen(&CoordinatorReason))
    {
        return Fail(CoordinatorReason.IsEmpty()
            ? TEXT("glTFRuntime parser creation was cancelled")
            : CoordinatorReason);
    }

    TSharedPtr<FglTFRuntimeParser> Parser = FglTFRuntimeParser::FromFilename(FilePath, Config);

    // FromFilename is glTFRuntime's normal path and is also what its official async loader uses.
    // If it fails after our own GLB preflight successfully opened the same file, retry once from
    // bytes. This avoids platform/path-layer false negatives while preserving the source directory
    // for any explicitly external URI referenced by an otherwise valid GLB.
    if (!Parser.IsValid() && FPaths::FileExists(FilePath))
    {
        TArray64<uint8> FileBytes;
        if (FFileHelper::LoadFileToArray(FileBytes, *FilePath))
        {
            FglTFRuntimeConfig FallbackConfig = Config;
            FallbackConfig.bSearchContentDir = false;
            if (FallbackConfig.bAllowExternalFiles && FallbackConfig.OverrideBaseDirectory.IsEmpty())
            {
                FallbackConfig.OverrideBaseDirectory = FPaths::GetPath(FilePath);
            }
            Parser = FglTFRuntimeParser::FromData(
                FileBytes.GetData(), FileBytes.Num(), FallbackConfig);
            if (Parser.IsValid())
            {
                UE_LOG(LogTemp, Warning,
                    TEXT("glTFRuntime FromFilename failed but direct-data fallback succeeded. Path=%s"),
                    *FilePath);
            }
        }
    }

    ParserSlot.Release();
    // This continuation participates in the same shutdown drain as the worker that constructed
    // the parser, preventing a raw module callback from surviving DLL unload.
    FSafeFileIO::DispatchTrackedGameThread([]()
    {
        FV3DRuntimeSafety::NotifyGateAvailable_GameThread();
    });

    if (!Parser.IsValid())
    {
        return Fail(FString::Printf(
            TEXT("glTFRuntime rejected the GLB after validated filename and direct-data load attempts (size=%lld)"),
            IFileManager::Get().FileSize(*FilePath)));
    }

    ClearRecoverableFailure(FilePath);
    return Parser;
}

bool FV3DRuntimeSafety::ExecuteSynchronousOperation(
    const FString& Label,
    TFunctionRef<void()> Operation)
{
    if (!ensureMsgf(IsInGameThread(), TEXT("Synchronous glTFRuntime work must run on the game thread")))
    {
        return false;
    }
    FString Reason;
    if (V3DRuntimeSafetyPrivate::IsShuttingDown() ||
        V3DRuntimeSafetyPrivate::IsCircuitOpen(&Reason) ||
        !V3DRuntimeSafetyPrivate::TryEnterNativePhase(
            V3DRuntimeSafetyPrivate::FState::ENativePhase::SynchronousOperation))
    {
        UE_LOG(LogTemp, Error,
            TEXT("Rejected synchronous glTFRuntime operation because the global native gate is busy. Label=%s Reason=%s"),
            *Label, Reason.IsEmpty() ? TEXT("another native operation is active") : *Reason);
        return false;
    }

    {
        ON_SCOPE_EXIT
        {
            V3DRuntimeSafetyPrivate::LeaveNativePhase(
                V3DRuntimeSafetyPrivate::FState::ENativePhase::SynchronousOperation);
        };
        Operation();
    }

    // Operation() and its plugin stack have fully returned and the scope guard has released the
    // gate. Pump synchronously to remove watchdog latency without leaving an untracked module
    // callback queued across shutdown/DLL unload.
    NotifyGateAvailable_GameThread();
    return true;
}

uint64 FV3DRuntimeSafety::EnqueueOperation(
    UObject* Owner,
    UglTFRuntimeAsset* Asset,
    const FString& Label,
    FQueuedStart Start,
    FRejected Rejected)
{
    return EnqueueOperationInternal(
        Owner, Asset, Label, MoveTemp(Start), MoveTemp(Rejected), false);
}

uint64 FV3DRuntimeSafety::EnqueueExclusiveOperation(
    UObject* Owner,
    UglTFRuntimeAsset* Asset,
    const FString& Label,
    FQueuedStart Start,
    FRejected Rejected)
{
    return EnqueueOperationInternal(
        Owner, Asset, Label, MoveTemp(Start), MoveTemp(Rejected), true);
}

uint64 FV3DRuntimeSafety::EnqueueOperationInternal(
    UObject* Owner,
    UglTFRuntimeAsset* Asset,
    const FString& Label,
    FQueuedStart Start,
    FRejected Rejected,
    const bool bExclusive)
{
    // Queue entry points return a ticket synchronously. Silently redispatching from a worker would
    // return 0 to the caller while a real request starts later, leaving its in-flight/ticket state
    // unsynchronized. All project call sites are GT-guarded, so reject misuse instead.
    if (!ensureMsgf(IsInGameThread(), TEXT("FV3DRuntimeSafety queue operations must run on the game thread")))
    {
        return 0;
    }

    V3DRuntimeSafetyPrivate::FState& State = V3DRuntimeSafetyPrivate::GetState();
    if (!State.WatchdogHandle.IsValid())
    {
        State.WatchdogHandle = FTSTicker::GetCoreTicker().AddTicker(
            FTickerDelegate::CreateStatic(&FV3DRuntimeSafety::TickWatchdog),
            1.0f);
    }

    FString CoordinatorReason;
    const bool bPendingRelease = V3DRuntimeSafetyPrivate::IsAssetPendingRelease(State, Asset);
    if (V3DRuntimeSafetyPrivate::IsShuttingDown() ||
        V3DRuntimeSafetyPrivate::IsCircuitOpen(&CoordinatorReason) ||
        !IsValid(Owner) || !IsValid(Asset) || !Start || bPendingRelease ||
        State.Queue.Num() >= V3DRuntimeSafetyPrivate::MaximumQueuedOperations)
    {
        if (Rejected)
        {
            if (V3DRuntimeSafetyPrivate::IsShuttingDown())
            {
                Rejected(TEXT("glTFRuntime coordinator is shutting down"));
            }
            else if (!CoordinatorReason.IsEmpty())
            {
                Rejected(CoordinatorReason);
            }
            else if (bPendingRelease)
            {
                Rejected(TEXT("The glTFRuntime asset is already pending safe release"));
            }
            else if (!IsValid(Owner) || !IsValid(Asset) || !Start)
            {
                Rejected(TEXT("Operation owner, runtime asset, or start callback is invalid"));
            }
            else
            {
                Rejected(TEXT("The glTFRuntime queue reached its safety limit"));
            }
        }
        return 0;
    }

    V3DRuntimeSafetyPrivate::FQueuedOperation Operation;
    Operation.Ticket = State.NextTicket++;
    Operation.Owner = Owner;
    Operation.Asset = Asset;
    Operation.Label = Label.Left(512);
    Operation.Start = MoveTemp(Start);
    Operation.Rejected = MoveTemp(Rejected);
    Operation.bExclusive = bExclusive;
    const uint64 Ticket = Operation.Ticket;
    State.Queue.Add(MoveTemp(Operation));
    PumpQueue_GameThread();
    return Ticket;
}

void FV3DRuntimeSafety::CompleteOperation(const uint64 Ticket)
{
    if (Ticket == 0) return;
    if (!IsInGameThread())
    {
        // The active operation retains its lifetime until this GT handoff completes.
        AsyncTask(ENamedThreads::GameThread, [Ticket]()
        {
            V3DRuntimeSafetyPrivate::QueueCompletion_GameThread(Ticket);
        });
        return;
    }

    V3DRuntimeSafetyPrivate::FState& State = V3DRuntimeSafetyPrivate::GetState();
    if (Ticket == 0 || !State.ActiveOperations.Contains(Ticket))
    {
        return;
    }
    V3DRuntimeSafetyPrivate::FScopedPumpBudget PumpBudget;

    FTSTicker::FDelegateHandle DeferredHandle;
    if (State.DeferredCompletions.RemoveAndCopyValue(Ticket, DeferredHandle))
    {
        FTSTicker::GetCoreTicker().RemoveTicker(DeferredHandle);
    }

    const V3DRuntimeSafetyPrivate::FActiveOperation* Active = State.ActiveOperations.Find(Ticket);
    const bool bExclusive = Active && Active->bExclusive;
    State.ActiveOperations.Remove(Ticket);
    V3DRuntimeSafetyPrivate::LeaveNativePhase(
        bExclusive
            ? V3DRuntimeSafetyPrivate::FState::ENativePhase::QueuedExclusive
            : V3DRuntimeSafetyPrivate::FState::ENativePhase::MeshOperation);

    // A release requested during the callback is finalized before another job can reuse that parser.
    ProcessPendingAssetReleases_GameThread();
    PumpQueue_GameThread();
}

void FV3DRuntimeSafety::CompleteOperationAfterCallback(const uint64 Ticket)
{
    if (Ticket == 0) return;
    // Let the plugin callback unwind before releasing parser/GC ownership.
    // On shutdown, TaskGraph is pumped after that callback has returned.
    if (IsInGameThread() && !V3DRuntimeSafetyPrivate::IsShuttingDown())
    {
        V3DRuntimeSafetyPrivate::QueueCompletion_GameThread(Ticket);
    }
    else
    {
        AsyncTask(ENamedThreads::GameThread, [Ticket]()
        {
            V3DRuntimeSafetyPrivate::QueueCompletion_GameThread(Ticket);
        });
    }
}

void FV3DRuntimeSafety::CancelQueuedOperations(UObject* Owner)
{
    // Constructing/reading weak UObject pointers and mutating the queue are deliberately kept on
    // one owning thread. Every project caller is a UObject lifecycle or callback path on the GT.
    if (!ensureMsgf(IsInGameThread(), TEXT("FV3DRuntimeSafety::CancelQueuedOperations must run on the game thread")))
    {
        return;
    }

    if (!Owner)
    {
        return;
    }

    V3DRuntimeSafetyPrivate::FState& State = V3DRuntimeSafetyPrivate::GetState();
    V3DRuntimeSafetyPrivate::FScopedPumpBudget PumpBudget;
    TArray<V3DRuntimeSafetyPrivate::FQueuedOperation> Removed =
        V3DRuntimeSafetyPrivate::RemoveQueuedOperationsForOwner(State, Owner);
    for (V3DRuntimeSafetyPrivate::FQueuedOperation& Operation : Removed)
    {
        V3DRuntimeSafetyPrivate::RejectOperation(Operation, TEXT("Operation was cancelled before it started"));
    }

    ProcessPendingAssetReleases_GameThread();
    PumpQueue_GameThread();
}

void FV3DRuntimeSafety::RequestAssetRelease(UglTFRuntimeAsset* Asset)
{
    // The caller must transfer the last strong reference on the game thread. Silently posting a
    // weak pointer from a worker would leave a GC window before the deferred release can own it.
    if (!ensureMsgf(IsInGameThread(), TEXT("FV3DRuntimeSafety::RequestAssetRelease must run on the game thread")))
    {
        return;
    }

    if (!IsValid(Asset))
    {
        return;
    }

    V3DRuntimeSafetyPrivate::FState& State = V3DRuntimeSafetyPrivate::GetState();
    V3DRuntimeSafetyPrivate::FScopedPumpBudget PumpBudget;
    if (V3DRuntimeSafetyPrivate::IsAssetPendingRelease(State, Asset))
    {
        return;
    }

    // Acquire the strong reference before callers null their UPROPERTY. This closes the GC window
    // between actor teardown and a terminal native callback.
    State.PendingAssetReleases.Emplace(Asset);

    TArray<V3DRuntimeSafetyPrivate::FQueuedOperation> Removed =
        V3DRuntimeSafetyPrivate::RemoveQueuedOperationsForAsset(State, Asset);
    for (V3DRuntimeSafetyPrivate::FQueuedOperation& Operation : Removed)
    {
        V3DRuntimeSafetyPrivate::RejectOperation(
            Operation,
            TEXT("Operation was cancelled because its glTFRuntime asset is being released"));
    }

    ProcessPendingAssetReleases_GameThread();
    PumpQueue_GameThread();
}

void FV3DRuntimeSafety::ProcessPendingAssetReleases_GameThread()
{
    check(IsInGameThread());
    V3DRuntimeSafetyPrivate::FState& State = V3DRuntimeSafetyPrivate::GetState();
    if (State.bProcessingAssetReleases) return;
    V3DRuntimeSafetyPrivate::FScopedPumpBudget PumpBudget;
    State.bProcessingAssetReleases = true;
    ON_SCOPE_EXIT { State.bProcessingAssetReleases = false; };

    for (int32 Index = State.PendingAssetReleases.Num() - 1; Index >= 0; --Index)
    {
        if (!V3DRuntimeSafetyPrivate::HasPumpBudget())
        {
            V3DRuntimeSafetyPrivate::ScheduleDeferredPump_GameThread(&FV3DRuntimeSafety::NotifyGateAvailable_GameThread);
            return;
        }
        UglTFRuntimeAsset* Asset = State.PendingAssetReleases[Index].Asset.Get();
        if (!IsValid(Asset))
        {
            V3DRuntimeSafetyPrivate::ChargePumpAction();
            State.PendingAssetReleases.RemoveAtSwap(Index, 1, EAllowShrinking::No);
            continue;
        }

        if (V3DRuntimeSafetyPrivate::IsAssetActive(State, Asset))
        {
            continue;
        }

        if (!V3DRuntimeSafetyPrivate::TryEnterNativePhase(
            V3DRuntimeSafetyPrivate::FState::ENativePhase::CacheClear))
        {
            return;
        }

        // ClearCache touches the parser's mutable cache and shares the process-wide native gate
        // with every parser constructor and mesh operation.
        V3DRuntimeSafetyPrivate::ChargePumpAction();
        Asset->ClearCache();
        if (Asset->IsRooted())
        {
            Asset->RemoveFromRoot();
        }
        Asset->ClearFlags(RF_Public | RF_Standalone);
        State.PendingAssetReleases.RemoveAtSwap(Index, 1, EAllowShrinking::No);
        V3DRuntimeSafetyPrivate::LeaveNativePhase(
            V3DRuntimeSafetyPrivate::FState::ENativePhase::CacheClear);
    }
}

void FV3DRuntimeSafety::NotifyGateAvailable_GameThread()
{
    check(IsInGameThread());
    V3DRuntimeSafetyPrivate::FScopedPumpBudget PumpBudget;
    ProcessPendingAssetReleases_GameThread();
    PumpQueue_GameThread();
}

void FV3DRuntimeSafety::ReportRecoverableFailure(
    const FString& FilePath,
    const FString& Reason)
{
    const FString NormalizedPath = V3DRuntimeSafetyPrivate::NormalizeFailureKey(FilePath);
    if (NormalizedPath.IsEmpty())
    {
        return;
    }

    // Preserve the actual cause in the same file log as StaticActor, including Shipping builds.
    // UE_LOG previously emitted only the second failure, while the file contained retry symptoms.
    const FString Detail = Reason.Left(2048).Replace(TEXT("\r"), TEXT(" ")).Replace(TEXT("\n"), TEXT(" "));
    FSimulatorFileServices::WriteLogAsync(TEXT("V3DStreaming"), FString::Printf(
        TEXT("Source=%s Reason=%s"), *NormalizedPath, *Detail));

    V3DRuntimeSafetyPrivate::FState& State = V3DRuntimeSafetyPrivate::GetState();
    FScopeLock FailureScope(&State.FailureLock);
    V3DRuntimeSafetyPrivate::FFailureRecord& Record = State.Failures.FindOrAdd(NormalizedPath);

    // Editing/replacing a source GLB is a new input and must not inherit a previous file's failure
    // count merely because it kept the same path. This also makes Live Coding authoring retries sane.
    if (Record.Count > 0
        && V3DRuntimeSafetyPrivate::HasSourceFingerprintChanged(NormalizedPath, Record))
    {
        Record = V3DRuntimeSafetyPrivate::FFailureRecord();
    }

    if (Record.Count == 0)
    {
        V3DRuntimeSafetyPrivate::CaptureSourceFingerprint(
            NormalizedPath, Record.FileSize, Record.Timestamp);
    }
    ++Record.Count;
    Record.LastReason = Reason.Left(2048);

    if (Record.Count == 2)
    {
        UE_LOG(LogTemp, Error,
            TEXT("Quarantined model source/reference after %d recoverable failures. Key=%s Reason=%s"),
            Record.Count,
            *NormalizedPath,
            *Record.LastReason);
    }
}

void FV3DRuntimeSafety::ClearRecoverableFailure(const FString& FilePath)
{
    const FString NormalizedPath = V3DRuntimeSafetyPrivate::NormalizeFailureKey(FilePath);
    if (NormalizedPath.IsEmpty())
    {
        return;
    }

    V3DRuntimeSafetyPrivate::FState& State = V3DRuntimeSafetyPrivate::GetState();
    FScopeLock FailureScope(&State.FailureLock);
    State.Failures.Remove(NormalizedPath);
}

void FV3DRuntimeSafety::ResetRecoverableFailures()
{
    V3DRuntimeSafetyPrivate::FState& State = V3DRuntimeSafetyPrivate::GetState();
    FScopeLock FailureScope(&State.FailureLock);
    State.Failures.Reset();
}

bool FV3DRuntimeSafety::IsPathQuarantined(
    const FString& FilePath,
    FString* OutReason)
{
    const FString NormalizedPath = V3DRuntimeSafetyPrivate::NormalizeFailureKey(FilePath);
    if (NormalizedPath.IsEmpty())
    {
        return false;
    }

    V3DRuntimeSafetyPrivate::FState& State = V3DRuntimeSafetyPrivate::GetState();
    FScopeLock FailureScope(&State.FailureLock);

    V3DRuntimeSafetyPrivate::FFailureRecord* Record = State.Failures.Find(NormalizedPath);
    if (Record && Record->Count > 0
        && V3DRuntimeSafetyPrivate::HasSourceFingerprintChanged(NormalizedPath, *Record))
    {
        State.Failures.Remove(NormalizedPath);
        Record = nullptr;
        UE_LOG(LogTemp, Display,
            TEXT("Cleared stale glTF quarantine because the source changed. Path=%s"),
            *NormalizedPath);
    }

    const bool bQuarantined = Record && Record->Count >= 2;
    if (bQuarantined && OutReason)
    {
        *OutReason = Record->LastReason;
    }
    return bQuarantined;
}

bool FV3DRuntimeSafety::IsCircuitOpen(FString* OutReason)
{
    return V3DRuntimeSafetyPrivate::IsCircuitOpen(OutReason);
}

void FV3DRuntimeSafety::ResetForStartup()
{
    V3DRuntimeSafetyPrivate::FState& State = V3DRuntimeSafetyPrivate::GetState();
    State.ShuttingDownFlag.Reset();
}

void FV3DRuntimeSafety::BeginShutdown()
{
    V3DRuntimeSafetyPrivate::FState& State = V3DRuntimeSafetyPrivate::GetState();

    // Raise the atomic flag immediately so worker-thread parser requests stop before queue cleanup.
    if (State.ShuttingDownFlag.GetValue() == 0)
    {
        State.ShuttingDownFlag.Increment();
    }

    if (!IsInGameThread())
    {
        FSafeFileIO::DispatchTrackedGameThread([]()
        {
            FV3DRuntimeSafety::BeginShutdown();
        });
        return;
    }

    TArray<V3DRuntimeSafetyPrivate::FQueuedOperation> Removed = MoveTemp(State.Queue);
    State.Queue.Reset();
    for (V3DRuntimeSafetyPrivate::FQueuedOperation& Operation : Removed)
    {
        V3DRuntimeSafetyPrivate::RejectOperation(Operation, TEXT("glTFRuntime coordinator is shutting down"));
    }

    V3DRuntimeSafetyPrivate::DrainDeferredCompletions_GameThread();
    ProcessPendingAssetReleases_GameThread();
    if (State.DeferredPumpHandle.IsValid())
    {
        FTSTicker::GetCoreTicker().RemoveTicker(State.DeferredPumpHandle);
        State.DeferredPumpHandle.Reset();
    }
    if (State.WatchdogHandle.IsValid())
    {
        FTSTicker::GetCoreTicker().RemoveTicker(State.WatchdogHandle);
        State.WatchdogHandle.Reset();
    }
}

bool FV3DRuntimeSafety::FlushPendingOperations(const double TimeoutSeconds)
{
    if (!ensureMsgf(IsInGameThread(), TEXT("FV3DRuntimeSafety::FlushPendingOperations must run on the game thread")))
    {
        return false;
    }

    const double StartSeconds = FPlatformTime::Seconds();
    while (GetPendingOperationCount() > 0)
    {
        if (TimeoutSeconds >= 0.0 && FPlatformTime::Seconds() - StartSeconds >= TimeoutSeconds)
        {
            return false;
        }

        // Plugin callbacks are marshalled to the game thread. Pump them so terminal callbacks can
        // return their tickets and finalize deferred cache releases before this module unloads.
        FTaskGraphInterface::Get().ProcessThreadUntilIdle(ENamedThreads::GameThread);
        if (V3DRuntimeSafetyPrivate::IsShuttingDown())
        {
            V3DRuntimeSafetyPrivate::DrainDeferredCompletions_GameThread();
        }
        ProcessPendingAssetReleases_GameThread();
        FPlatformProcess::SleepNoStats(0.005f);
    }
    return true;
}

int32 FV3DRuntimeSafety::GetPendingOperationCount()
{
    if (!ensureMsgf(IsInGameThread(), TEXT("glTFRuntime queue state must be read on the game thread")))
    {
        return 0;
    }

    const V3DRuntimeSafetyPrivate::FState& State = V3DRuntimeSafetyPrivate::GetState();
    return State.Queue.Num() + State.ActiveOperations.Num() + State.PendingAssetReleases.Num();
}

int32 FV3DRuntimeSafety::GetMeshBuildConcurrencyLimit()
{
    if (!ensureMsgf(IsInGameThread(), TEXT("glTFRuntime mesh concurrency must be read on the game thread")))
    {
        return 1;
    }
    return V3DRuntimeSafetyPrivate::GetMaximumConcurrentNativeOperations();
}

bool FV3DRuntimeSafety::TickWatchdog(const float DeltaSeconds)
{
    (void)DeltaSeconds;
    check(IsInGameThread());

    constexpr double NativeOperationTimeoutSeconds = 180.0;
    V3DRuntimeSafetyPrivate::FState& State = V3DRuntimeSafetyPrivate::GetState();
    if (V3DRuntimeSafetyPrivate::IsShuttingDown())
    {
        return false;
    }
    NotifyGateAvailable_GameThread();
    if (V3DRuntimeSafetyPrivate::IsCircuitOpen() || State.ActiveOperations.IsEmpty())
    {
        return true;
    }

    const double NowSeconds = FPlatformTime::Seconds();
    const V3DRuntimeSafetyPrivate::FActiveOperation* TimedOut = nullptr;
    for (const TPair<uint64, V3DRuntimeSafetyPrivate::FActiveOperation>& Pair : State.ActiveOperations)
    {
        if (Pair.Value.StartedAtSeconds > 0.0 &&
            NowSeconds - Pair.Value.StartedAtSeconds >= NativeOperationTimeoutSeconds)
        {
            TimedOut = &Pair.Value;
            break;
        }
    }

    if (!TimedOut)
    {
        return true;
    }

    const FString CircuitReason = FString::Printf(
        TEXT("glTFRuntime circuit breaker opened after operation [%llu] '%s' exceeded %.0f seconds"),
        TimedOut->Ticket,
        *TimedOut->Label,
        NativeOperationTimeoutSeconds);
    V3DRuntimeSafetyPrivate::OpenCircuit(CircuitReason);
    UE_LOG(LogTemp, Error, TEXT("%s. No additional glTFRuntime jobs will start this session."), *CircuitReason);

    TArray<V3DRuntimeSafetyPrivate::FQueuedOperation> Removed = MoveTemp(State.Queue);
    State.Queue.Reset();
    for (V3DRuntimeSafetyPrivate::FQueuedOperation& Operation : Removed)
    {
        V3DRuntimeSafetyPrivate::RejectOperation(Operation, CircuitReason);
    }
    return true;
}

void FV3DRuntimeSafety::PumpQueue_GameThread()
{
    check(IsInGameThread());
    V3DRuntimeSafetyPrivate::FState& State = V3DRuntimeSafetyPrivate::GetState();
    if (State.bPumpingQueue || V3DRuntimeSafetyPrivate::IsShuttingDown() ||
        V3DRuntimeSafetyPrivate::IsCircuitOpen())
    {
        return;
    }

    State.bPumpingQueue = true;
    V3DRuntimeSafetyPrivate::FScopedPumpBudget PumpBudget;
    ON_SCOPE_EXIT
    {
        State.bPumpingQueue = false;
    };

    const int32 MaximumConcurrentNativeOperations =
        V3DRuntimeSafetyPrivate::GetMaximumConcurrentNativeOperations();
    while (State.ActiveOperations.Num() < MaximumConcurrentNativeOperations &&
        V3DRuntimeSafetyPrivate::IsNativeGateIdle())
    {
        if (!V3DRuntimeSafetyPrivate::HasPumpBudget())
        {
            if (!State.Queue.IsEmpty() || !State.PendingAssetReleases.IsEmpty())
                V3DRuntimeSafetyPrivate::ScheduleDeferredPump_GameThread(&FV3DRuntimeSafety::NotifyGateAvailable_GameThread);
            return;
        }
        // ClearCache is exclusive against all finalizers. Continuously refilling free slots can
        // otherwise retain completed builders and their parser/mesh caches for an entire long
        // streaming session, after their memory permits have already been released. Periodically
        // drain the bounded active wave so teardown gets a gate before admitting another wave.
        if (State.PendingAssetReleases.Num() >= MaximumConcurrentNativeOperations)
        {
            ProcessPendingAssetReleases_GameThread();
            if (!State.PendingAssetReleases.IsEmpty()) return;
        }
        int32 SelectedIndex = INDEX_NONE;
        TArray<V3DRuntimeSafetyPrivate::FQueuedOperation> RejectedBeforeStart;
        V3DRuntimeSafetyPrivate::FQueuedOperation Operation;
        bool bHasSelectedOperation = false;

        // Preserve queue order and reject stale entries before selecting the next bounded-parallel
        // native operation. The per-builder test remains as a defensive invariant.
        for (int32 Index = 0; Index < State.Queue.Num(); ++Index)
        {
            if (!V3DRuntimeSafetyPrivate::HasPumpBudget())
            {
                V3DRuntimeSafetyPrivate::ScheduleDeferredPump_GameThread(&FV3DRuntimeSafety::NotifyGateAvailable_GameThread);
                break;
            }
            V3DRuntimeSafetyPrivate::FQueuedOperation& Candidate = State.Queue[Index];
            UObject* Owner = Candidate.Owner.Get();
            UglTFRuntimeAsset* Asset = Candidate.Asset.Get();

            if (!IsValid(Owner) || !IsValid(Asset) || !Candidate.Start ||
                V3DRuntimeSafetyPrivate::IsAssetPendingRelease(State, Asset))
            {
                V3DRuntimeSafetyPrivate::ChargePumpAction();
                RejectedBeforeStart.Add(MoveTemp(Candidate));
                State.Queue.RemoveAt(Index, 1, EAllowShrinking::No);
                --Index;
                continue;
            }

            if (Candidate.bExclusive)
            {
                // Exclusive source-parser/capture work is a queue barrier. Once it reaches the
                // head of the runnable region, let already-active mesh finalizers drain instead of
                // admitting later mesh work indefinitely and starving the authoring operation.
                if (State.ActiveOperations.Num() == 0)
                {
                    SelectedIndex = Index;
                }
                break;
            }

            if (!V3DRuntimeSafetyPrivate::IsAssetActive(State, Asset))
            {
                SelectedIndex = Index;
                break;
            }
        }

        if (SelectedIndex != INDEX_NONE)
        {
            // Remove and register the selected entry before invoking any rejection callback.
            // Callbacks are user code and may otherwise mutate Queue and invalidate SelectedIndex.
            Operation = MoveTemp(State.Queue[SelectedIndex]);
            State.Queue.RemoveAt(SelectedIndex, 1, EAllowShrinking::No);

            const V3DRuntimeSafetyPrivate::FState::ENativePhase RequestedPhase =
                Operation.bExclusive
                    ? V3DRuntimeSafetyPrivate::FState::ENativePhase::QueuedExclusive
                    : V3DRuntimeSafetyPrivate::FState::ENativePhase::MeshOperation;
            if (!V3DRuntimeSafetyPrivate::TryEnterNativePhase(RequestedPhase))
            {
                // A worker parser acquired the gate between the idle probe and this claim.
                // Restore queue order; parser completion will pump the queue on the game thread.
                State.Queue.Insert(MoveTemp(Operation), 0);
                for (V3DRuntimeSafetyPrivate::FQueuedOperation& Rejected : RejectedBeforeStart)
                {
                    V3DRuntimeSafetyPrivate::RejectOperation(
                        Rejected,
                        TEXT("Operation owner/asset expired or the asset entered safe release before execution"));
                }
                return;
            }

            V3DRuntimeSafetyPrivate::FActiveOperation Active(
                Operation.Ticket,
                Operation.Owner.Get(),
                Operation.Asset.Get(),
                Operation.Label,
                FPlatformTime::Seconds(),
                Operation.bExclusive);
            State.ActiveOperations.Add(Active.Ticket, MoveTemp(Active));
            V3DRuntimeSafetyPrivate::ChargePumpAction();
            bHasSelectedOperation = true;
        }

        if (!bHasSelectedOperation)
        {
            // Rejection callbacks are user code and may enqueue/cancel more work. Invoke them only
            // after the queue scan has finished so callback re-entry cannot invalidate Queue indices.
            for (V3DRuntimeSafetyPrivate::FQueuedOperation& Rejected : RejectedBeforeStart)
            {
                V3DRuntimeSafetyPrivate::RejectOperation(
                    Rejected,
                    TEXT("Operation owner/asset expired or the asset entered safe release before execution"));
            }

            // A rejection callback may have appended a newly runnable operation. Re-scan once the
            // callbacks are complete; otherwise there is no runnable asset until an active job ends.
            if (!RejectedBeforeStart.IsEmpty())
            {
                continue;
            }
            return;
        }

        UE_LOG(LogTemp, Verbose,
            TEXT("Starting %s glTFRuntime operation [%llu] %s (active=%d/%d)"),
            Operation.bExclusive ? TEXT("exclusive") : TEXT("bounded-parallel"),
            Operation.Ticket,
            *Operation.Label,
            State.ActiveOperations.Num(),
            MaximumConcurrentNativeOperations);

        // Start may synchronously fail and call CompleteOperation. The bPumpingQueue guard prevents
        // recursive pumping while this outer loop safely observes the updated active map.
        Operation.Start(Operation.Ticket);

        // Start the selected operation before invoking unrelated rejection callbacks. Otherwise a
        // rejection callback could request release of the just-selected asset after it was marked
        // active but before native work actually began.
        for (V3DRuntimeSafetyPrivate::FQueuedOperation& Rejected : RejectedBeforeStart)
        {
            V3DRuntimeSafetyPrivate::RejectOperation(
                Rejected,
                TEXT("Operation owner/asset expired or the asset entered safe release before execution"));
        }
    }
}

#if WITH_DEV_AUTOMATION_TESTS
#include "Misc/AutomationTest.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FV3DDeferredCompletionDrainTest,
    "V3DSimulator.System.NativeCompletion.DrainWithoutTickerFrame",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FV3DDeferredCompletionDrainTest::RunTest(const FString& Parameters)
{
    if (FV3DRuntimeSafety::GetPendingOperationCount() != 0 || FV3DRuntimeSafety::IsCircuitOpen()
        || V3DRuntimeSafetyPrivate::IsShuttingDown())
    {
        AddError(TEXT("Run this test in an idle editor before shutdown."));
        return false;
    }
    TStrongObjectPtr<UObject> Owner(NewObject<UObject>());
    TStrongObjectPtr<UglTFRuntimeAsset> Asset(NewObject<UglTFRuntimeAsset>());
    const uint64 Ticket = FV3DRuntimeSafety::EnqueueOperation(Owner.Get(), Asset.Get(), TEXT("completion drain test"), [](uint64) {});
    TestTrue(TEXT("Native ticket acquired"), Ticket != 0);
    FV3DRuntimeSafety::CompleteOperationAfterCallback(Ticket);
    FV3DRuntimeSafety::CompleteOperationAfterCallback(Ticket);
    TestEqual(TEXT("Repeated notification owns only one ticker"), V3DRuntimeSafetyPrivate::GetState().DeferredCompletions.Num(), 1);
    TestEqual(TEXT("Ticket stays alive until the callback has unwound"), FV3DRuntimeSafety::GetPendingOperationCount(), 1);
    // Exercise the exact shutdown drain without setting the process-wide shutdown flag.
    V3DRuntimeSafetyPrivate::DrainDeferredCompletions_GameThread();
    TestEqual(TEXT("No engine frame is required to release the ticket"), FV3DRuntimeSafety::GetPendingOperationCount(), 0);
    TestTrue(TEXT("No completion delegate remains after the drain"), V3DRuntimeSafetyPrivate::GetState().DeferredCompletions.IsEmpty());
    return true;
}
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FV3DNativeReleaseFairnessTest,
    "V3DSimulator.Streaming.Memory.NativeReleaseFairness",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FV3DNativeReleaseFairnessTest::RunTest(const FString&)
{
    if (FV3DRuntimeSafety::GetPendingOperationCount() != 0 || FV3DRuntimeSafety::IsCircuitOpen()
        || V3DRuntimeSafetyPrivate::IsShuttingDown())
    {
        AddError(TEXT("Run this test in an idle editor before shutdown."));
        return false;
    }
    auto& Concurrency = V3DRuntimeSafetyPrivate::CVarMaximumConcurrentNativeOperations;
    const int32 PreviousLimit = Concurrency.GetValueOnGameThread();
    Concurrency.AsVariable()->Set(2, ECVF_SetByCode);
    ON_SCOPE_EXIT { Concurrency.AsVariable()->Set(PreviousLimit, ECVF_SetByCode); };
    TStrongObjectPtr<UObject> Owner(NewObject<UObject>());
    TStrongObjectPtr<UglTFRuntimeAsset> First(NewObject<UglTFRuntimeAsset>());
    TStrongObjectPtr<UglTFRuntimeAsset> Second(NewObject<UglTFRuntimeAsset>());
    TStrongObjectPtr<UglTFRuntimeAsset> Third(NewObject<UglTFRuntimeAsset>());
    TStrongObjectPtr<UglTFRuntimeAsset> Fourth(NewObject<UglTFRuntimeAsset>());
    int32 Started = 0;
    const auto Start = [&Started](uint64) { ++Started; };
    const uint64 A = FV3DRuntimeSafety::EnqueueOperation(Owner.Get(), First.Get(), TEXT("release A"), Start);
    const uint64 B = FV3DRuntimeSafety::EnqueueOperation(Owner.Get(), Second.Get(), TEXT("release B"), Start);
    const uint64 C = FV3DRuntimeSafety::EnqueueOperation(Owner.Get(), Third.Get(), TEXT("release C"), Start);
    const uint64 D = FV3DRuntimeSafety::EnqueueOperation(Owner.Get(), Fourth.Get(), TEXT("release D"), Start);
    TestEqual(TEXT("Native work begins at bounded concurrency"), Started, 2);
    FV3DRuntimeSafety::RequestAssetRelease(First.Get());
    FV3DRuntimeSafety::CompleteOperation(A);
    TestEqual(TEXT("A small teardown backlog preserves parallel throughput"), Started, 3);
    FV3DRuntimeSafety::RequestAssetRelease(Second.Get());
    FV3DRuntimeSafety::CompleteOperation(B);
    TestEqual(TEXT("A full teardown wave drains before refilling the native gate"), Started, 3);
    TestEqual(TEXT("Deferred parser ownership stays bounded"),
        V3DRuntimeSafetyPrivate::GetState().PendingAssetReleases.Num(), 2);
    FV3DRuntimeSafety::CompleteOperation(C);
    TestEqual(TEXT("Clearing deferred caches resumes queued work"), Started, 4);
    TestEqual(TEXT("The cache-release barrier clears every completed builder"),
        V3DRuntimeSafetyPrivate::GetState().PendingAssetReleases.Num(), 0);
    FV3DRuntimeSafety::CompleteOperation(D);
    TestEqual(TEXT("The native coordinator finishes empty"), FV3DRuntimeSafety::GetPendingOperationCount(), 0);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FV3DNativePumpBurstTest,
    "V3DSimulator.Streaming.NativeQueue.BoundedSynchronousBurst",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FV3DNativePumpBurstTest::RunTest(const FString&)
{
    using namespace V3DRuntimeSafetyPrivate;
    FState& State = GetState();
    if (FV3DRuntimeSafety::GetPendingOperationCount() != 0 || FV3DRuntimeSafety::IsCircuitOpen()
        || IsShuttingDown() || State.bPumpingQueue)
    {
        AddError(TEXT("Run this test in an idle editor before shutdown."));
        return false;
    }
    TStrongObjectPtr<UObject> Owner(NewObject<UObject>());
    TStrongObjectPtr<UglTFRuntimeAsset> Asset(NewObject<UglTFRuntimeAsset>());
    ON_SCOPE_EXIT
    {
        State.bPumpingQueue = false;
        State.Queue.Reset(); // Every request in this idle-editor fixture belongs to this test.
        if (State.DeferredPumpHandle.IsValid())
        {
            FTSTicker::GetCoreTicker().RemoveTicker(State.DeferredPumpHandle);
            State.DeferredPumpHandle.Reset();
        }
    };
    constexpr int32 Count = MaximumCoordinatorActionsPerPump * 8;
    int32 Started = 0, Rejected = 0;
    const auto Pulse = []()
    {
        // Exercise the public gate-notification path without requiring an engine frame.
        FV3DRuntimeSafety::ExecuteSynchronousOperation(TEXT("native pump burst test"), []() {});
    };
    const auto Drain = [&]()
    {
        for (int32 I = 0; I < Count && !State.Queue.IsEmpty(); ++I) Pulse();
        TestTrue(TEXT("Subsequent pumps finish every queued request"), State.Queue.IsEmpty());
    };
    State.bPumpingQueue = true;
    for (int32 I = 0; I < Count; ++I)
        FV3DRuntimeSafety::EnqueueOperation(Owner.Get(), Asset.Get(), TEXT("synchronous completion burst"),
            [&Started](const uint64 Ticket)
            {
                ++Started;
                FV3DRuntimeSafety::CompleteOperation(Ticket);
            });
    State.bPumpingQueue = false;
    Pulse();
    TestTrue(TEXT("Synchronous completion cannot drain the full burst in one pump"),
        Started <= MaximumCoordinatorActionsPerPump && !State.Queue.IsEmpty());
    TestTrue(TEXT("An unfinished burst owns a next-frame retry"), State.DeferredPumpHandle.IsValid());
    Drain();
    TestEqual(TEXT("Every synchronous request starts exactly once"), Started, Count);

    State.bPumpingQueue = true;
    for (int32 I = 0; I < Count; ++I)
        FV3DRuntimeSafety::EnqueueOperation(Owner.Get(), Asset.Get(), TEXT("expired owner burst"),
            [&Started](const uint64 Ticket) { ++Started; FV3DRuntimeSafety::CompleteOperation(Ticket); },
            [&Rejected](const FString&) { ++Rejected; });
    // Reproduce expired queued owners without collecting unrelated editor objects.
    for (FQueuedOperation& Operation : State.Queue) Operation.Owner.Reset();
    State.bPumpingQueue = false;
    Pulse();
    TestTrue(TEXT("Stale-owner rejection also yields before draining the burst"),
        Rejected <= MaximumCoordinatorActionsPerPump && !State.Queue.IsEmpty());
    Drain();
    TestEqual(TEXT("Every stale request rejects exactly once"), Rejected, Count);
    TestEqual(TEXT("Expired owners never start native work"), Started, Count);

    State.bPumpingQueue = true;
    for (int32 I = 0; I < 4; ++I)
        FV3DRuntimeSafety::EnqueueOperation(Owner.Get(), Asset.Get(), TEXT("cancel deferred burst"),
            [&Started](const uint64 Ticket) { ++Started; FV3DRuntimeSafety::CompleteOperation(Ticket); },
            [&Rejected](const FString&) { ++Rejected; });
    State.bPumpingQueue = false;
    FV3DRuntimeSafety::CancelQueuedOperations(Owner.Get());
    Pulse();
    TestEqual(TEXT("Cancellation rejects each deferred request exactly once"), Rejected, Count + 4);
    TestEqual(TEXT("Cancelled requests cannot start on a deferred retry"), Started, Count);
    TestEqual(TEXT("The coordinator drains without another engine frame"), FV3DRuntimeSafety::GetPendingOperationCount(), 0);

    const uint64 Held = FV3DRuntimeSafety::EnqueueOperation(Owner.Get(), Asset.Get(),
        TEXT("hold cache-release barrier"), [](uint64) {});
    if (TestTrue(TEXT("Cache-release fixture acquires a native ticket"), Held != 0))
    {
        for (int32 I = 0; I < Count; ++I)
            FV3DRuntimeSafety::RequestAssetRelease(NewObject<UglTFRuntimeAsset>());
        TestEqual(TEXT("Active native work retains all requested releases"), State.PendingAssetReleases.Num(), Count);
        FV3DRuntimeSafety::CompleteOperation(Held);
        TestTrue(TEXT("Cache clearing yields after one bounded wave"),
            State.PendingAssetReleases.Num() >= Count - MaximumCoordinatorActionsPerPump
                && !State.PendingAssetReleases.IsEmpty());
        for (int32 I = 0; I < Count && FV3DRuntimeSafety::GetPendingOperationCount() > 0; ++I) Pulse();
        TestEqual(TEXT("Later pumps release every retained asset without another frame"),
            FV3DRuntimeSafety::GetPendingOperationCount(), 0);
    }
    return true;
}

#endif
