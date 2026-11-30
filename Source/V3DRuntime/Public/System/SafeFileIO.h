// Copyright © 2026 BxKangKi. Licensed under the MIT License.
// Copyright © 2026 Epic Games, Inc. All rights reserved.

/**
 * File role: SafeFileIO.h
 * Role: Defines this source unit's responsibility within V3DSimulator.
 * Key responsibilities: Implements the behavior exposed by this source unit's public API.
 * Declares interface, lifetime, and data-ownership contracts; see the matching implementation for behavior.
 */

/**
 * @file SafeFileIO.h
 * @brief Bounded, asynchronous, crash-resilient file and JSON I/O used by runtime data systems.
 *
 * This utility deliberately keeps raw disk access and JSON parsing away from the game thread.
 * JSON saves use a same-directory temporary file plus a transient rollback journal so a process exit
 * cannot leave the only valid copy half-written.
 */
#pragma once

#include "CoreMinimal.h"
#include "Dom/JsonObject.h"
#include "Templates/Function.h"

/** Result code shared by safe file and JSON operations. */
enum class ESafeFileIOStatus : uint8
{
    Success,
    RecoveredFromBackup,
    Cancelled,
    Superseded,
    ShuttingDown,
    InvalidPath,
    Missing,
    TooLarge,
    ReadFailed,
    DecodeFailed,
    InvalidJson,
    ValidationFailed,
    SerializeFailed,
    WriteFailed,
    CommitFailed
};

/** Bounds applied before and after Unreal's JSON deserializer is invoked. */
struct V3DRUNTIME_API FSafeJsonLimits
{
    /** Maximum encoded JSON file size. */
    int64 MaxFileBytes = 64ll * 1024ll * 1024ll;

    /** Maximum object/array nesting depth accepted by the pre-scan and DOM validation. */
    int32 MaxDepth = 64;

    /** Maximum total JSON values visited after deserialization. */
    int32 MaxValues = 1000000;

    /** Maximum entries accepted in any single object or array. */
    int32 MaxContainerEntries = 250000;

    /** Maximum number of TCHAR units accepted in one key or string value. */
    int32 MaxStringCharacters = 4 * 1024 * 1024;

    /** Maximum characters accepted in one unquoted primitive token such as a number. */
    int32 MaxPrimitiveCharacters = 1024;

    /** When true, a valid .bak copy is used if the primary file is missing or corrupt. */
    bool bAllowBackupRecovery = false;
};

/** Immutable result returned by a bounded JSON load. */
struct V3DRUNTIME_API FSafeJsonLoadResult
{
    ESafeFileIOStatus Status = ESafeFileIOStatus::ReadFailed;
    FString Path;
    FString Error;
    TSharedPtr<FJsonObject> JsonObject;
    bool bRecoveredFromBackup = false;

    bool IsSuccess() const
    {
        return JsonObject.IsValid() &&
            (Status == ESafeFileIOStatus::Success || Status == ESafeFileIOStatus::RecoveredFromBackup);
    }
};

/** Immutable result returned by an atomic write. */
struct V3DRUNTIME_API FSafeFileWriteResult
{
    ESafeFileIOStatus Status = ESafeFileIOStatus::WriteFailed;
    FString Path;
    FString Error;
    int64 BytesWritten = 0;

    bool IsSuccess() const
    {
        return Status == ESafeFileIOStatus::Success;
    }
};

/** Immutable result returned by a bounded binary read. */
struct V3DRUNTIME_API FSafeBinaryLoadResult
{
    ESafeFileIOStatus Status = ESafeFileIOStatus::ReadFailed;
    FString Path;
    FString Error;
    TArray<uint8> Data;

    bool IsSuccess() const
    {
        return Status == ESafeFileIOStatus::Success;
    }
};

/**
 * Non-UObject service for safe file operations.
 *
 * Blocking functions are intended for worker threads. Async functions perform disk/JSON work on
 * workers and marshal completions through the normal game-thread ticker frame context.
 */
class V3DRUNTIME_API FSafeFileIO
{
public:
    using FJsonLoadCallback = TFunction<void(FSafeJsonLoadResult)>;
    using FWriteCallback = TFunction<void(FSafeFileWriteResult)>;
    using FBinaryLoadCallback = TFunction<void(FSafeBinaryLoadResult)>;
    using FTrackedTask = TFunction<void()>;

    /** Normalizes a path to a full standard filename without resolving asset package names. */
    static FString NormalizeFilePath(const FString& Path);

    /**
     * Runs a pure-data task on the shared worker pool while keeping the game module alive.
     * Worker code must not access UObjects and should marshal results with DispatchTrackedGameThread.
     * bCompleteDuringShutdown guarantees an already accepted pure-data task reaches its completion;
     * use it only with a continuation that rejects resource creation and releases ownership on shutdown.
     */
    static bool RunTrackedWorker(FTrackedTask Task, bool bCompleteDuringShutdown = false);

    /**
     * Queues a continuation for the normal game-thread ticker frame so UE 5.8 inherited time
     * context remains valid for UObject/render work. Its lifetime is included in shutdown draining.
     * Returns false when shutdown has already started and the continuation was suppressed.
     * bCompleteDuringShutdown is reserved for terminal ownership cleanup; its callback MUST branch
     * on IsShuttingDown() and avoid starting UObject/render resource creation during the drain.
     */
    static bool DispatchTrackedGameThread(FTrackedTask Task, bool bCompleteDuringShutdown = false);

    /**
     * Always queues through the bounded normal-frame pump, including game-thread callers.
     * Requeued work may run later in the same pump slice, but never recursively inline.
     * Shutdown suppression and terminal-cleanup rules match DispatchTrackedGameThread.
     */
    static bool DispatchTrackedGameThreadDeferred(FTrackedTask Task, bool bCompleteDuringShutdown = false);

    /** Returns true after BeginShutdown has stopped new asynchronous work. */
    static bool IsShuttingDown();

    /** Parses and validates an in-memory JSON string without touching the filesystem. */
    static FSafeJsonLoadResult ParseJsonText(
        const FString& JsonText,
        const FString& SourceLabel,
        const FSafeJsonLimits& Limits = FSafeJsonLimits());

    /** Strictly decodes UTF-8 bytes, then parses them under the same JSON limits. */
    static FSafeJsonLoadResult ParseJsonUtf8Bytes(
        const TArray<uint8>& Utf8Bytes,
        const FString& SourceLabel,
        const FSafeJsonLimits& Limits = FSafeJsonLimits());

    /** Loads a JSON object with size/depth/value bounds and optional .bak recovery. */
    static FSafeJsonLoadResult LoadJsonBlocking(
        const FString& Path,
        const FSafeJsonLimits& Limits = FSafeJsonLimits());

    /** Runs LoadJsonBlocking on a worker and invokes Callback on the game thread. */
    static void LoadJsonAsync(
        const FString& Path,
        FJsonLoadCallback Callback,
        const FSafeJsonLimits& Limits = FSafeJsonLimits());

    /** Atomically commits JSON through a verified temp file; no persistent .bak is created. */
    static FSafeFileWriteResult SaveJsonBlocking(
        const TSharedRef<FJsonObject>& JsonObject,
        const FString& Path,
        int64 MaxOutputBytes = 64ll * 1024ll * 1024ll);

    /**
     * Creates a missing user-authored JSON template through a verified temporary file. Existing
     * JSON is never overwritten and no .bak is produced because JSON is application read-only.
     */
    static FSafeFileWriteResult CreateJsonIfMissingBlocking(
        const TSharedRef<FJsonObject>& JsonObject,
        const FString& Path,
        int64 MaxOutputBytes = 64ll * 1024ll * 1024ll);

    /** Keeps an immutable JSON snapshot alive, then serializes and atomically commits it on a worker. */
    static void SaveJsonAsync(
        const TSharedRef<FJsonObject>& JsonObject,
        const FString& Path,
        FWriteCallback Callback = FWriteCallback(),
        int64 MaxOutputBytes = 64ll * 1024ll * 1024ll);

    /** Reads a bounded binary file. This blocking form is intended for worker threads. */
    static FSafeBinaryLoadResult LoadBinaryBlocking(const FString& Path, int64 MaxBytes);

    /** Reads a bounded binary file on a worker and returns on the game thread. */
    static void LoadBinaryAsync(const FString& Path, int64 MaxBytes, FBinaryLoadCallback Callback);

    /** Commits arbitrary bytes through a flushed, verified temporary file without creating .bak. */
    static FSafeFileWriteResult SaveBinaryBlocking(
        const TArray<uint8>& Data,
        const FString& Path,
        int64 MaxOutputBytes);

    /** Owns bytes and atomically commits them on a worker; pass MoveTemp(Data) to avoid copying. */
    static void SaveBinaryAsync(
        TArray<uint8> Data,
        const FString& Path,
        int64 MaxOutputBytes,
        FWriteCallback Callback = FWriteCallback());

    /** Appends text on a worker using a per-file lock; intended for diagnostic logs only. */
    static void AppendTextAsync(
        const FString& Text,
        const FString& Path,
        FWriteCallback Callback = FWriteCallback());

    /** Deletes filesystem paths on a tracked worker; missing files are treated as success. */
    static void DeleteFilesAsync(
        const TArray<FString>& Paths,
        FWriteCallback Callback = FWriteCallback());

    /** Stops accepting new jobs and suppresses callbacks queued after module shutdown begins. */
    static void BeginShutdown();
    /** Clears the shutdown latch on module (re)startup (e.g. Live Coding / Hot Reload). */
    static void ResetForStartup();

    /** Waits for active disk jobs to drain. Returns false if TimeoutSeconds elapsed. */
    static bool FlushPendingOperations(double TimeoutSeconds);

    /** Returns the number of worker operations currently tracked by this service. */
    static int32 GetPendingOperationCount();
};
