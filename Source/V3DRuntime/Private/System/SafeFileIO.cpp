// Copyright © 2026 BxKangKi. Licensed under the MIT License.
// Copyright © 2026 Epic Games, Inc. All rights reserved.

/**
 * File role: SafeFileIO.cpp
 * Role: Defines this source unit's responsibility within V3DSimulator.
 * Key responsibilities: Implements the behavior exposed by this source unit's public API.
 * UObject and Actor access stays on the game thread; worker tasks receive detached native data only.
 */

/**
 * @file SafeFileIO.cpp
 * @brief Implements bounded JSON parsing, asynchronous file jobs, and recoverable atomic commits.
 */
#include "System/SafeFileIO.h"
#include "HAL/CriticalSection.h"

#include "Algo/Unique.h"
#include "Async/Async.h"
#include "Async/TaskGraphInterfaces.h"
#include "Containers/StringConv.h"
#include "Containers/ArrayView.h"
#include "Containers/Queue.h"
#include "Containers/Ticker.h"
#include "Dom/JsonValue.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformFileManager.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "HAL/ThreadSafeCounter.h"
#include "Misc/DateTime.h"
#include "Misc/FileHelper.h"
#include "Misc/Guid.h"
#include "Misc/Paths.h"
#include "Misc/ScopeLock.h"
#include "Serialization/Archive.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"

namespace SafeFileIOPrivate
{
    /** One diagnostic append waiting to be coalesced with adjacent writes to the same file. */
    struct FQueuedAppendRequest
    {
        FString Text;
        FSafeFileIO::FWriteCallback Callback;
    };

    struct FPathWriteState
    {
        uint64 LastCommitted = 0;
        int32 InFlight = 0;
    };

    /** Shared process-local state. It contains no UObjects and is safe to use on worker threads. */
    struct FState
    {
        FCriticalSection StateLock;
        TMap<FString, TWeakPtr<FCriticalSection, ESPMode::ThreadSafe>> PathLocks;
        uint32 PathLockRequests = 0;
        TMap<FString, TArray<FQueuedAppendRequest>> PendingAppends;
        TSet<FString> ActiveAppendWorkers;
        int64 PendingAppendCharacters = 0;
        FThreadSafeCounter PendingOperations;
        FThreadSafeCounter TemporarySequence;
        FThreadSafeCounter ShutdownFlag;
        uint64 NextWriteSequence = 1;
        TMap<FString, FPathWriteState> WritesByPath;

        // Worker completions are queued here and executed by the core ticker on a normal engine
        // frame. Dispatching UObject/render work directly with AsyncTask(GameThread) from a raw
        // worker can inherit an empty FAppTime context on UE 5.8.
        TQueue<FSafeFileIO::FTrackedTask, EQueueMode::Mpsc> GameThreadContinuations;
        bool bGameThreadPumpScheduled = false;
        FTSTicker::FDelegateHandle GameThreadPumpHandle; // game-thread-owned
    };

    FState& GetState()
    {
        static FState State;
        return State;
    }

    /**
     * Tracks a scheduled job from queue submission until the worker has completely returned.
     *
     * Incrementing before Async() is essential: otherwise module shutdown could observe zero work
     * while a lambda that still contains module code is waiting in the thread-pool queue.
     */
    class FTrackedOperation
    {
    public:
        FTrackedOperation()
        {
            GetState().PendingOperations.Increment();
        }

        ~FTrackedOperation()
        {
            GetState().PendingOperations.Decrement();
        }
    };

    bool IsShuttingDown()
    {
        return GetState().ShutdownFlag.GetValue() != 0;
    }

    // Admission and shutdown share one lock. Shutdown cannot observe an empty drain
    // between a worker checking the latch and registering its lifetime.
    TSharedPtr<FTrackedOperation, ESPMode::ThreadSafe> AcquireOperation(const bool bTerminal = false)
    {
        FState& State = GetState();
        FScopeLock Lock(&State.StateLock);
        if (!bTerminal && IsShuttingDown()) return nullptr;
        return MakeShared<FTrackedOperation, ESPMode::ThreadSafe>();
    }

    TSharedRef<FCriticalSection, ESPMode::ThreadSafe> GetPathLock(const FString& NormalizedPath)
    {
        FState& State = GetState();
        FScopeLock StateScope(&State.StateLock);

        // Operations own their locks. The registry must not keep a mutex and path alive forever
        // for each asset opened across projects; retain only weak entries and prune in batches.
        if ((++State.PathLockRequests % 128u) == 0u)
        {
            for (auto It = State.PathLocks.CreateIterator(); It; ++It)
                if (!It.Value().IsValid()) It.RemoveCurrent();
        }
        TSharedPtr<FCriticalSection, ESPMode::ThreadSafe> ExistingLock =
            State.PathLocks.FindRef(NormalizedPath).Pin();
        if (!ExistingLock.IsValid())
        {
            ExistingLock = MakeShared<FCriticalSection, ESPMode::ThreadSafe>();
            State.PathLocks.Add(NormalizedPath, ExistingLock);
        }
        return ExistingLock.ToSharedRef();
    }

    /** Assigns a monotonic sequence so an older async save can never overwrite a newer snapshot. */
    uint64 ReserveWriteSequence(const FString& NormalizedPath)
    {
        FState& State = GetState();
        FScopeLock StateScope(&State.StateLock);
        const uint64 Sequence = State.NextWriteSequence++;
        ++State.WritesByPath.FindOrAdd(NormalizedPath).InFlight;
        return Sequence;
    }

    bool IsLatestWriteSequence(const FString& NormalizedPath, const uint64 Sequence)
    {
        if (Sequence == 0)
        {
            return true;
        }

        FState& State = GetState();
        FScopeLock StateScope(&State.StateLock);
        const FPathWriteState* Writes = State.WritesByPath.Find(NormalizedPath);
        return Writes && Sequence >= Writes->LastCommitted;
    }

    // Called under the target's publication lock. A malformed or failed newer request
    // must not suppress the last valid snapshot waiting to be written.
    void RecordCommittedSequence(const FString& Path, const uint64 Sequence)
    {
        if (!Sequence) return;
        FState& State = GetState();
        FScopeLock Lock(&State.StateLock);
        State.WritesByPath.FindChecked(Path).LastCommitted = Sequence;
    }

    void ReleaseWriteSequence(const FString& NormalizedPath, const uint64 Sequence)
    {
        if (!Sequence) return;
        FState& State = GetState();
        FScopeLock StateScope(&State.StateLock);
        FPathWriteState& Writes = State.WritesByPath.FindChecked(NormalizedPath);
        if (--Writes.InFlight == 0) State.WritesByPath.Remove(NormalizedPath);
    }

    struct FScopedWriteSequenceRelease
    {
        const FString& Path;
        const uint64 Sequence;
        FScopedWriteSequenceRelease(const FString& InPath, const uint64 InSequence)
            : Path(InPath), Sequence(InSequence) {}
        ~FScopedWriteSequenceRelease() { ReleaseWriteSequence(Path, Sequence); }
    };

    FString GetBackupPath(const FString& Path)
    {
        return Path + TEXT(".bak");
    }

    FString GetTemporaryPath(const FString& Path)
    {
        const int32 Sequence = GetState().TemporarySequence.Increment();
        return FString::Printf(
            TEXT("%s.tmp.%u.%d"),
            *Path,
            FPlatformProcess::GetCurrentProcessId(),
            Sequence);
    }

    bool IsPathUsable(const FString& Path)
    {
        return !Path.IsEmpty() && !FPaths::GetCleanFilename(Path).IsEmpty();
    }

    /** Reads exactly one file into memory after checking both the configured and int32 array limits. */
    FSafeBinaryLoadResult ReadBytesUnlocked(const FString& Path, const int64 MaxBytes)
    {
        FSafeBinaryLoadResult Result;
        Result.Path = Path;

        if (!IsPathUsable(Path) || MaxBytes < 0)
        {
            Result.Status = ESafeFileIOStatus::InvalidPath;
            Result.Error = TEXT("The path or maximum byte count is invalid");
            return Result;
        }

        IPlatformFile& PlatformFile = FPlatformFileManager::Get().GetPlatformFile();
        // The opened handle supplies both size and bytes. Probe the directory only
        // after an open failure to distinguish missing documents from unreadable ones.
        TUniquePtr<IFileHandle> Handle(PlatformFile.OpenRead(*Path, false));
        if (!Handle.IsValid())
        {
            const bool bExists = PlatformFile.FileExists(*Path);
            Result.Status = bExists ? ESafeFileIOStatus::ReadFailed : ESafeFileIOStatus::Missing;
            Result.Error = bExists ? TEXT("OpenRead failed") : TEXT("The file does not exist");
            return Result;
        }

        const int64 FileSize = Handle->Size();
        if (FileSize < 0)
        {
            Result.Status = ESafeFileIOStatus::ReadFailed;
            Result.Error = TEXT("The file reported a negative size");
            return Result;
        }
        if (FileSize > MaxBytes || FileSize > static_cast<int64>(MAX_int32))
        {
            Result.Status = ESafeFileIOStatus::TooLarge;
            Result.Error = FString::Printf(
                TEXT("The file is %lld bytes, above the %lld-byte limit"),
                FileSize,
                MaxBytes);
            return Result;
        }

        Result.Data.SetNumUninitialized(static_cast<int32>(FileSize));
        if (FileSize > 0 && !Handle->Read(Result.Data.GetData(), FileSize))
        {
            Result.Data.Empty();
            Result.Status = ESafeFileIOStatus::ReadFailed;
            Result.Error = TEXT("The file could not be read completely");
            return Result;
        }

        Result.Status = ESafeFileIOStatus::Success;
        return Result;
    }

    /** Rejects pathological depth, container size, strings, primitives, and controls before DOM allocation. */
    bool PreScanJsonText(const FString& Text, const FSafeJsonLimits& Limits, FString& OutError)
    {
        OutError.Reset();
        if (Text.IsEmpty())
        {
            OutError = TEXT("JSON text is empty");
            return false;
        }
        if (Limits.MaxFileBytes < 0 || Limits.MaxDepth <= 0 || Limits.MaxValues <= 0 ||
            Limits.MaxContainerEntries <= 0 || Limits.MaxStringCharacters <= 0 ||
            Limits.MaxPrimitiveCharacters <= 0)
        {
            OutError = TEXT("JSON safety limits are invalid");
            return false;
        }

        struct FContainerScanState
        {
            TCHAR OpeningCharacter = 0;
            int32 CommaCount = 0;
            bool bHasContent = false;
        };

        TArray<FContainerScanState> ContainerStack;
        ContainerStack.Reserve(FMath::Min(Limits.MaxDepth, 256));

        bool bInString = false;
        bool bEscaped = false;
        bool bInPrimitive = false;
        bool bSawRoot = false;
        bool bRootClosed = false;
        int32 CurrentStringCharacters = 0;
        int32 CurrentPrimitiveCharacters = 0;
        int64 ApproximateTokenCount = 0;
        const int64 MaximumApproximateTokenCount = static_cast<int64>(Limits.MaxValues) * 2ll;

        auto MarkContainerContent = [&ContainerStack]()
        {
            if (!ContainerStack.IsEmpty())
            {
                ContainerStack.Last().bHasContent = true;
            }
        };

        auto ValidateContainerEntryCount = [&Limits, &OutError](const FContainerScanState& State)
        {
            const int64 EntryCount = State.bHasContent
                ? static_cast<int64>(State.CommaCount) + 1ll
                : 0ll;
            if (EntryCount > Limits.MaxContainerEntries)
            {
                OutError = TEXT("A JSON container exceeds the configured entry limit before deserialization");
                return false;
            }
            return true;
        };

        for (int32 Index = 0; Index < Text.Len(); ++Index)
        {
            const TCHAR Character = Text[Index];

            if (bInString)
            {
                if (bEscaped)
                {
                    bEscaped = false;
                    if (++CurrentStringCharacters > Limits.MaxStringCharacters)
                    {
                        OutError = TEXT("A JSON string exceeds the configured character limit");
                        return false;
                    }
                    continue;
                }
                if (Character == TEXT('\\'))
                {
                    bEscaped = true;
                    continue;
                }
                if (Character == TEXT('"'))
                {
                    bInString = false;
                    continue;
                }
                if (Character < 0x20)
                {
                    OutError = TEXT("A JSON string contains an unescaped control character");
                    return false;
                }
                if (++CurrentStringCharacters > Limits.MaxStringCharacters)
                {
                    OutError = TEXT("A JSON string exceeds the configured character limit");
                    return false;
                }
                continue;
            }

            if (FChar::IsWhitespace(Character))
            {
                bInPrimitive = false;
                CurrentPrimitiveCharacters = 0;
                continue;
            }

            if (bRootClosed)
            {
                OutError = TEXT("JSON contains non-whitespace data after the root object");
                return false;
            }

            if (!bSawRoot)
            {
                bSawRoot = true;
                if (Character != TEXT('{'))
                {
                    OutError = TEXT("The JSON root must be an object");
                    return false;
                }
            }

            if (Character == TEXT('"'))
            {
                MarkContainerContent();
                bInString = true;
                bEscaped = false;
                bInPrimitive = false;
                CurrentStringCharacters = 0;
                CurrentPrimitiveCharacters = 0;
                if (++ApproximateTokenCount > MaximumApproximateTokenCount)
                {
                    OutError = TEXT("JSON token count exceeds the configured limit");
                    return false;
                }
                continue;
            }

            if (Character == TEXT('{') || Character == TEXT('['))
            {
                MarkContainerContent();
                FContainerScanState State;
                State.OpeningCharacter = Character;
                ContainerStack.Add(State);
                bInPrimitive = false;
                CurrentPrimitiveCharacters = 0;
                if (ContainerStack.Num() > Limits.MaxDepth)
                {
                    OutError = TEXT("JSON nesting depth exceeds the configured limit");
                    return false;
                }
                if (++ApproximateTokenCount > MaximumApproximateTokenCount)
                {
                    OutError = TEXT("JSON token count exceeds the configured limit");
                    return false;
                }
                continue;
            }

            if (Character == TEXT('}') || Character == TEXT(']'))
            {
                if (ContainerStack.IsEmpty())
                {
                    OutError = TEXT("JSON closes a container that was never opened");
                    return false;
                }

                const FContainerScanState ClosingState = ContainerStack.Pop(EAllowShrinking::No);
                const bool bMatchingPair =
                    (ClosingState.OpeningCharacter == TEXT('{') && Character == TEXT('}')) ||
                    (ClosingState.OpeningCharacter == TEXT('[') && Character == TEXT(']'));
                if (!bMatchingPair)
                {
                    OutError = TEXT("JSON object and array delimiters are mismatched");
                    return false;
                }
                if (!ValidateContainerEntryCount(ClosingState))
                {
                    return false;
                }

                bInPrimitive = false;
                CurrentPrimitiveCharacters = 0;
                if (ContainerStack.IsEmpty())
                {
                    bRootClosed = true;
                }
                continue;
            }

            if (Character == TEXT(','))
            {
                if (ContainerStack.IsEmpty())
                {
                    OutError = TEXT("JSON contains a comma outside a container");
                    return false;
                }
                FContainerScanState& State = ContainerStack.Last();
                ++State.CommaCount;
                if (static_cast<int64>(State.CommaCount) + 1ll > Limits.MaxContainerEntries)
                {
                    OutError = TEXT("A JSON container exceeds the configured entry limit before deserialization");
                    return false;
                }
                bInPrimitive = false;
                CurrentPrimitiveCharacters = 0;
                continue;
            }

            if (Character == TEXT(':'))
            {
                bInPrimitive = false;
                CurrentPrimitiveCharacters = 0;
                continue;
            }

            MarkContainerContent();
            if (!bInPrimitive)
            {
                bInPrimitive = true;
                CurrentPrimitiveCharacters = 0;
                if (++ApproximateTokenCount > MaximumApproximateTokenCount)
                {
                    OutError = TEXT("JSON token count exceeds the configured limit");
                    return false;
                }
            }
            if (++CurrentPrimitiveCharacters > Limits.MaxPrimitiveCharacters)
            {
                OutError = TEXT("A JSON primitive token exceeds the configured character limit");
                return false;
            }
        }

        if (bInString || bEscaped)
        {
            OutError = TEXT("JSON ends inside a quoted string");
            return false;
        }
        if (!ContainerStack.IsEmpty())
        {
            OutError = TEXT("JSON ends before all objects and arrays are closed");
            return false;
        }
        if (!bSawRoot || !bRootClosed)
        {
            OutError = TEXT("JSON does not contain one complete root object");
            return false;
        }
        return true;
    }

    /** Recursively validates the parsed DOM with a strictly bounded visit budget. */
    bool ValidateJsonValue(
        const TSharedPtr<FJsonValue>& Value,
        const FSafeJsonLimits& Limits,
        const int32 Depth,
        int32& RemainingValues,
        FString& OutError)
    {
        if (!Value.IsValid())
        {
            OutError = TEXT("JSON contains an invalid value pointer");
            return false;
        }
        if (Depth > Limits.MaxDepth)
        {
            OutError = TEXT("JSON DOM nesting depth exceeds the configured limit");
            return false;
        }
        if (--RemainingValues < 0)
        {
            OutError = TEXT("JSON DOM contains too many values");
            return false;
        }

        switch (Value->Type)
        {
        case EJson::Null:
        case EJson::Boolean:
            return true;

        case EJson::String:
            if (Value->AsString().Len() > Limits.MaxStringCharacters)
            {
                OutError = TEXT("A JSON string value exceeds the configured character limit");
                return false;
            }
            return true;

        case EJson::Number:
            if (!FMath::IsFinite(Value->AsNumber()))
            {
                OutError = TEXT("JSON contains NaN or an infinite numeric value");
                return false;
            }
            return true;

        case EJson::Array:
        {
            const TArray<TSharedPtr<FJsonValue>>& Array = Value->AsArray();
            if (Array.Num() > Limits.MaxContainerEntries)
            {
                OutError = TEXT("A JSON array exceeds the configured entry limit");
                return false;
            }
            for (const TSharedPtr<FJsonValue>& Child : Array)
            {
                if (!ValidateJsonValue(Child, Limits, Depth + 1, RemainingValues, OutError))
                {
                    return false;
                }
            }
            return true;
        }

        case EJson::Object:
        {
            const TSharedPtr<FJsonObject> Object = Value->AsObject();
            if (!Object.IsValid())
            {
                OutError = TEXT("JSON contains an invalid object");
                return false;
            }
            if (Object->Values.Num() > Limits.MaxContainerEntries)
            {
                OutError = TEXT("A JSON object exceeds the configured entry limit");
                return false;
            }
            for (const auto& Pair : Object->Values)
            {
                const FString JsonKey(Pair.Key);
                if (JsonKey.IsEmpty() || JsonKey.Len() > Limits.MaxStringCharacters)
                {
                    OutError = TEXT("A JSON object key is empty or exceeds the configured character limit");
                    return false;
                }
                if (!ValidateJsonValue(Pair.Value, Limits, Depth + 1, RemainingValues, OutError))
                {
                    return false;
                }
            }
            return true;
        }

        default:
            OutError = TEXT("JSON contains an unsupported value type");
            return false;
        }
    }

    FSafeJsonLoadResult ParseJsonTextInternal(
        const FString& JsonText,
        const FString& SourceLabel,
        const FSafeJsonLimits& Limits,
        const bool bUtf8SizeVerified = false)
    {
        FSafeJsonLoadResult Result;
        Result.Path = SourceLabel;

        if (Limits.MaxFileBytes < 0 || JsonText.Len() > Limits.MaxFileBytes)
        {
            Result.Status = ESafeFileIOStatus::TooLarge;
            Result.Error = TEXT("JSON text exceeds the configured byte limit");
            return Result;
        }
        if (!bUtf8SizeVerified && FTCHARToUTF8(*JsonText).Length() > Limits.MaxFileBytes)
        {
            Result.Status = ESafeFileIOStatus::TooLarge;
            Result.Error = TEXT("UTF-8 JSON payload exceeds the configured byte limit");
            return Result;
        }

        FString PreScanError;
        if (!PreScanJsonText(JsonText, Limits, PreScanError))
        {
            Result.Status = ESafeFileIOStatus::InvalidJson;
            Result.Error = MoveTemp(PreScanError);
            return Result;
        }

        TSharedRef<TJsonReader<TCHAR>> Reader = TJsonReaderFactory<TCHAR>::Create(JsonText);
        TSharedPtr<FJsonObject> JsonObject;
        if (!FJsonSerializer::Deserialize(Reader, JsonObject) || !JsonObject.IsValid())
        {
            Result.Status = ESafeFileIOStatus::InvalidJson;
            Result.Error = FString::Printf(TEXT("JSON deserialization failed: %s"), *Reader->GetErrorMessage());
            return Result;
        }

        int32 RemainingValues = Limits.MaxValues;
        const TSharedPtr<FJsonValue> RootValue = MakeShared<FJsonValueObject>(JsonObject);
        FString ValidationError;
        if (!ValidateJsonValue(RootValue, Limits, 0, RemainingValues, ValidationError))
        {
            Result.Status = ESafeFileIOStatus::ValidationFailed;
            Result.Error = MoveTemp(ValidationError);
            return Result;
        }

        Result.Status = ESafeFileIOStatus::Success;
        Result.JsonObject = MoveTemp(JsonObject);
        return Result;
    }

    /** Validates strict UTF-8 so malformed external bytes never reach TCHAR/JSON code. */
    bool DecodeUtf8Strict(const TArray<uint8>& Bytes, FString& OutText, FString& OutError)
    {
        OutText.Reset();
        OutError.Reset();

        int32 Offset = 0;
        if (Bytes.Num() >= 3 && Bytes[0] == 0xEF && Bytes[1] == 0xBB && Bytes[2] == 0xBF)
        {
            Offset = 3;
        }

        for (int32 Index = Offset; Index < Bytes.Num();)
        {
            const uint8 First = Bytes[Index];
            int32 Length = 0;
            uint32 CodePoint = 0;
            uint32 MinimumCodePoint = 0;

            if (First <= 0x7F)
            {
                Length = 1;
                CodePoint = First;
            }
            else if ((First & 0xE0) == 0xC0)
            {
                Length = 2;
                CodePoint = First & 0x1F;
                MinimumCodePoint = 0x80;
            }
            else if ((First & 0xF0) == 0xE0)
            {
                Length = 3;
                CodePoint = First & 0x0F;
                MinimumCodePoint = 0x800;
            }
            else if ((First & 0xF8) == 0xF0)
            {
                Length = 4;
                CodePoint = First & 0x07;
                MinimumCodePoint = 0x10000;
            }
            else
            {
                OutError = FString::Printf(TEXT("Invalid UTF-8 lead byte at byte %d"), Index);
                return false;
            }

            if (Length > Bytes.Num() - Index)
            {
                OutError = TEXT("UTF-8 text ends inside a multi-byte sequence");
                return false;
            }

            for (int32 ContinuationIndex = 1; ContinuationIndex < Length; ++ContinuationIndex)
            {
                const uint8 Continuation = Bytes[Index + ContinuationIndex];
                if ((Continuation & 0xC0) != 0x80)
                {
                    OutError = FString::Printf(
                        TEXT("Invalid UTF-8 continuation byte at byte %d"),
                        Index + ContinuationIndex);
                    return false;
                }
                CodePoint = (CodePoint << 6) | (Continuation & 0x3F);
            }

            if ((Length > 1 && CodePoint < MinimumCodePoint) ||
                CodePoint > 0x10FFFF ||
                (CodePoint >= 0xD800 && CodePoint <= 0xDFFF) ||
                CodePoint == 0)
            {
                OutError = FString::Printf(TEXT("Invalid UTF-8 code point at byte %d"), Index);
                return false;
            }
            Index += Length;
        }

        if (Bytes.Num() == Offset)
        {
            return true;
        }

        const ANSICHAR* Utf8Data = reinterpret_cast<const ANSICHAR*>(Bytes.GetData() + Offset);
        const int32 Utf8Length = Bytes.Num() - Offset;
        FUTF8ToTCHAR Converter(Utf8Data, Utf8Length);
        OutText.AppendChars(Converter.Get(), Converter.Length());
        return true;
    }

    /** Validates a JSON DOM before serialization, including finite-number checks. */
    bool ValidateJsonObjectForSave(
        const TSharedRef<FJsonObject>& JsonObject,
        const int64 MaxOutputBytes,
        FString& OutError)
    {
        FSafeJsonLimits Limits;
        Limits.MaxFileBytes = MaxOutputBytes;

        int32 RemainingValues = Limits.MaxValues;
        const TSharedPtr<FJsonValue> RootValue = MakeShared<FJsonValueObject>(JsonObject);
        return ValidateJsonValue(RootValue, Limits, 0, RemainingValues, OutError);
    }

    // Only files produced by GetTemporaryPath are transactions. In particular, do not
    // interpret an author's settings.json.tmp.notes as a recoverable save.
    struct FRecoveryCandidate
    {
        FString Path;
        FDateTime Modified;
        bool bJournal;
    };

    TArray<FRecoveryCandidate> FindRecoveryCandidates(const FString& TargetPath)
    {
        IFileManager& Files = IFileManager::Get();
        const FString Directory = FPaths::GetPath(TargetPath);
        const FString Prefix = FPaths::GetCleanFilename(TargetPath) + TEXT(".tmp.");
        TArray<FString> Names;
        Files.FindFiles(Names, *FPaths::Combine(Directory, Prefix + TEXT("*")), true, false);

        TArray<FRecoveryCandidate> Candidates;
        for (const FString& Name : Names)
        {
            if (!Name.StartsWith(Prefix)) continue;
            FString Suffix = Name.Mid(Prefix.Len());
            const bool bJournal = Suffix.RemoveFromEnd(TEXT(".bak"));
            FString Process, Sequence;
            if (!Suffix.Split(TEXT("."), &Process, &Sequence) || Process.IsEmpty() || Sequence.IsEmpty())
                continue;
            const auto IsDecimal = [](const FString& Value)
            {
                for (TCHAR C : Value)
                    if (C < TEXT('0') || C > TEXT('9')) return false;
                return true;
            };
            if (!IsDecimal(Process) || !IsDecimal(Sequence)) continue;

            FString Path = FPaths::Combine(Directory, Name);
            const FDateTime Modified = Files.GetTimeStamp(*Path);
            Candidates.Add(FRecoveryCandidate{MoveTemp(Path), Modified, bJournal});
        }
        // A journal is the last committed primary. A complete JSON temporary file is
        // useful for an interrupted first save when no committed generation survives.
        Candidates.Sort([](const FRecoveryCandidate& A, const FRecoveryCandidate& B)
        {
            if (A.bJournal != B.bJournal) return A.bJournal;
            if (A.Modified != B.Modified) return A.Modified > B.Modified;
            return A.Path.Compare(B.Path) > 0;
        });
        return Candidates;
    }

    FSafeJsonLoadResult ReadJsonCandidateUnlocked(
        const FString& CandidatePath,
        const FString& ReportedPath,
        const FSafeJsonLimits& Limits)
    {
        FSafeJsonLoadResult Result;
        Result.Path = ReportedPath;

        FSafeBinaryLoadResult BinaryResult = ReadBytesUnlocked(CandidatePath, Limits.MaxFileBytes);
        if (!BinaryResult.IsSuccess())
        {
            Result.Status = BinaryResult.Status;
            Result.Error = BinaryResult.Error;
            return Result;
        }

        FString JsonText;
        FString DecodeError;
        if (!DecodeUtf8Strict(BinaryResult.Data, JsonText, DecodeError))
        {
            Result.Status = ESafeFileIOStatus::DecodeFailed;
            Result.Error = MoveTemp(DecodeError);
            return Result;
        }

        BinaryResult.Data.Empty();
        return ParseJsonTextInternal(JsonText, ReportedPath, Limits, true);
    }

    bool VerifyTemporaryFile(IPlatformFile& PlatformFile, const FString& Path, TArrayView<const uint8> Expected)
    {
        TUniquePtr<IFileHandle> Handle(PlatformFile.OpenRead(*Path, false));
        if (!Handle.IsValid() || Handle->Size() != Expected.Num()) return false;

        constexpr int32 ChunkSize = 64 * 1024;
        TArray<uint8> Chunk;
        Chunk.SetNumUninitialized(FMath::Min(ChunkSize, Expected.Num()));
        for (int32 Offset = 0; Offset < Expected.Num(); )
        {
            const int32 Count = FMath::Min(ChunkSize, Expected.Num() - Offset);
            if (!Handle->Read(Chunk.GetData(), Count)
                || FMemory::Memcmp(Chunk.GetData(), Expected.GetData() + Offset, Count) != 0)
                return false;
            Offset += Count;
        }
        return true;
    }

    /** Writes bytes, fully flushes them, verifies the temporary file, and commits transactionally. */
    FSafeFileWriteResult CommitBytesUnlocked(
        TArrayView<const uint8> Data,
        const FString& Path,
        const int64 MaxOutputBytes,
        const uint64 WriteSequence = 0)
    {
        FSafeFileWriteResult Result;
        Result.Path = Path;

        // The path lock serializes publication. A request running late cannot roll back
        // a newer successful commit, even after its worker has returned.
        if (!IsLatestWriteSequence(Path, WriteSequence))
        {
            Result.Status = ESafeFileIOStatus::Superseded;
            Result.Error = TEXT("A newer save request superseded this snapshot");
            return Result;
        }

        if (!IsPathUsable(Path) || MaxOutputBytes < 0)
        {
            Result.Status = ESafeFileIOStatus::InvalidPath;
            Result.Error = TEXT("The path or maximum output size is invalid");
            return Result;
        }
        if (Data.Num() > MaxOutputBytes)
        {
            Result.Status = ESafeFileIOStatus::TooLarge;
            Result.Error = FString::Printf(
                TEXT("The serialized payload is %d bytes, above the %lld-byte limit"),
                Data.Num(),
                MaxOutputBytes);
            return Result;
        }

        IPlatformFile& PlatformFile = FPlatformFileManager::Get().GetPlatformFile();
        const FString Directory = FPaths::GetPath(Path);
        if (!Directory.IsEmpty() && !PlatformFile.CreateDirectoryTree(*Directory))
        {
            Result.Status = ESafeFileIOStatus::WriteFailed;
            Result.Error = TEXT("The parent directory could not be created");
            return Result;
        }

        FString TemporaryPath;
        FString PreviousTargetPath;
        do
        {
            TemporaryPath = GetTemporaryPath(Path);
            PreviousTargetPath = TemporaryPath + TEXT(".bak");
        } while (PlatformFile.FileExists(*TemporaryPath) || PlatformFile.FileExists(*PreviousTargetPath));

        {
            TUniquePtr<IFileHandle> Handle(PlatformFile.OpenWrite(*TemporaryPath, false, false));
            if (!Handle.IsValid())
            {
                Result.Status = ESafeFileIOStatus::WriteFailed;
                Result.Error = TEXT("The temporary file could not be opened for writing");
                return Result;
            }

            if (Data.Num() > 0 && !Handle->Write(Data.GetData(), Data.Num()))
            {
                Handle.Reset();
                PlatformFile.DeleteFile(*TemporaryPath);
                Result.Status = ESafeFileIOStatus::WriteFailed;
                Result.Error = TEXT("The temporary file could not be written completely");
                return Result;
            }

            // A full flush asks the platform to push the temporary transaction to durable storage.
            if (!Handle->Flush(true))
            {
                Handle.Reset();
                PlatformFile.DeleteFile(*TemporaryPath);
                Result.Status = ESafeFileIOStatus::WriteFailed;
                Result.Error = TEXT("The temporary file could not be flushed to storage");
                return Result;
            }
        }

        if (!VerifyTemporaryFile(PlatformFile, TemporaryPath, Data))
        {
            PlatformFile.DeleteFile(*TemporaryPath);
            Result.Status = ESafeFileIOStatus::WriteFailed;
            Result.Error = TEXT("The temporary file failed post-flush verification");
            return Result;
        }

        const bool bTargetExisted = PlatformFile.FileExists(*Path);
        if (bTargetExisted && !PlatformFile.MoveFile(*PreviousTargetPath, *Path))
        {
            PlatformFile.DeleteFile(*TemporaryPath);
            Result.Status = ESafeFileIOStatus::CommitFailed;
            Result.Error = TEXT("The previous target could not be moved into the transaction journal");
            return Result;
        }

        if (!PlatformFile.MoveFile(*Path, *TemporaryPath))
        {
            // Restore the previous primary from the short-lived journal if final promotion fails.
            if (bTargetExisted && PlatformFile.FileExists(*PreviousTargetPath) && !PlatformFile.FileExists(*Path))
            {
                if (PlatformFile.MoveFile(*Path, *PreviousTargetPath))
                    PlatformFile.DeleteFile(*TemporaryPath);
            }
            // If restoration also failed, the verified file and journal remain recoverable.
            Result.Status = ESafeFileIOStatus::CommitFailed;
            Result.Error = TEXT("The verified temporary file could not be committed as the target");
            return Result;
        }

        if (bTargetExisted && PlatformFile.FileExists(*PreviousTargetPath))
        {
            // JSON and binary state retain only the verified primary after a successful commit.
            PlatformFile.DeleteFile(*PreviousTargetPath);
        }
        Result.Status = ESafeFileIOStatus::Success;
        Result.BytesWritten = Data.Num();
        RecordCommittedSequence(Path, WriteSequence);
        return Result;
    }

    // Write directly into bounded UTF-8 storage. A large DOM should never allocate a
    // second full-size TCHAR string, or grow past the caller's on-disk byte budget.
    class FBoundedJsonOutput final : public FArchive
    {
    public:
        explicit FBoundedJsonOutput(int64 MaxBytes) : Limit(FMath::Min<int64>(MaxBytes, MAX_int32))
        {
            SetIsSaving(true);
        }

        void Serialize(void* Data, int64 Count) override
        {
            if (IsError() || Count == 0) return;
            if (Count < 0 || Count > Limit - Bytes.Num())
            {
                SetError();
                return;
            }
            Bytes.Append(static_cast<const uint8*>(Data), static_cast<int32>(Count));
        }

        int64 Tell() override { return Bytes.Num(); }
        TArray<uint8> Bytes;

    private:
        const int64 Limit;
    };

    FSafeFileWriteResult WriteJsonSnapshot(const TSharedRef<FJsonObject>& Json, const FString& Path,
        const int64 MaxBytes, const uint64 Sequence, const bool bCreateOnly)
    {
        FSafeFileWriteResult Result;
        Result.Path = Path;
        if (!IsPathUsable(Path) || MaxBytes < 0)
        {
            Result.Status = ESafeFileIOStatus::InvalidPath;
            Result.Error = TEXT("The JSON path or maximum output size is invalid");
            return Result;
        }
        if (!IsLatestWriteSequence(Path, Sequence))
        {
            Result.Status = ESafeFileIOStatus::Superseded;
            return Result;
        }
        if (!ValidateJsonObjectForSave(Json, MaxBytes, Result.Error))
        {
            Result.Status = ESafeFileIOStatus::ValidationFailed;
            return Result;
        }
        FBoundedJsonOutput Output(MaxBytes);
        const auto Writer = TJsonWriterFactory<UTF8CHAR>::Create(&Output);
        const bool bSerialized = FJsonSerializer::Serialize(Json, Writer);
        if (Output.IsError())
        {
            Result.Status = ESafeFileIOStatus::TooLarge;
            Result.Error = TEXT("Serialized JSON exceeds the configured size limit");
            return Result;
        }
        if (!bSerialized)
        {
            Result.Status = ESafeFileIOStatus::SerializeFailed;
            Result.Error = TEXT("The JSON DOM could not be serialized");
            return Result;
        }

        const auto PathLock = GetPathLock(Path);
        FScopeLock Lock(&PathLock.Get());
        if (bCreateOnly && IFileManager::Get().FileExists(*Path))
        {
            Result.Status = ESafeFileIOStatus::Success;
            return Result;
        }
        return CommitBytesUnlocked(Output.Bytes, Path, MaxBytes, Sequence);
    }

    /**
     * Runs queued worker completions from the normal core-ticker frame context. UE 5.8 propagates
     * FAppTime through TaskGraph ancestry; a GameThread task spawned directly by a raw worker has
     * no inherited time context even though IsInGameThread() is true. Deferring the real callback
     * to FTSTicker keeps UObject/RHI work on the engine's regular frame context.
     */
    bool TickGameThreadContinuations(float)
    {
        check(IsInGameThread());
        FState& State = GetState();

        FSafeFileIO::FTrackedTask Task;
        int32 Processed = 0;
        constexpr int32 MaxCallbacksPerFrame = 256;
        constexpr double CallbackBudgetSeconds = 0.002;
        const double FrameStartSeconds = FPlatformTime::Seconds();
        while (Processed < MaxCallbacksPerFrame && State.GameThreadContinuations.Dequeue(Task))
        {
            if (Task)
            {
                Task();
            }
            Task = FSafeFileIO::FTrackedTask();
            ++Processed;
            // A burst of mesh/file completions must yield between callbacks.
            if (FPlatformTime::Seconds() - FrameStartSeconds >= CallbackBudgetSeconds) break;
        }

        bool bKeepTicker = false;
        {
            FScopeLock StateScope(&State.StateLock);
            bKeepTicker = !State.GameThreadContinuations.IsEmpty();
            if (!bKeepTicker)
            {
                State.bGameThreadPumpScheduled = false;
                State.GameThreadPumpHandle.Reset();
            }
        }
        return bKeepTicker;
    }

    void QueueGameThreadContinuation(FSafeFileIO::FTrackedTask Task)
    {
        if (!Task)
        {
            return;
        }

        FState& State = GetState();
        TSharedPtr<FTrackedOperation, ESPMode::ThreadSafe> InstallerLifetime;
        {
            FScopeLock StateScope(&State.StateLock);
            State.GameThreadContinuations.Enqueue(MoveTemp(Task));
            if (!State.bGameThreadPumpScheduled)
            {
                State.bGameThreadPumpScheduled = true;
                InstallerLifetime = MakeShared<FTrackedOperation, ESPMode::ThreadSafe>();
            }
        }

        if (!InstallerLifetime)
        {
            return;
        }

        // This task only installs the ticker. It deliberately performs no UObject/render work.
        // The queued continuation itself executes from the next normal core-ticker frame.
        // The installer itself contains module code and must outlive shutdown draining.
        AsyncTask(ENamedThreads::GameThread, [InstallerLifetime]()
        {
            FState& GameState = GetState();
            if (IsShuttingDown())
            {
                FSafeFileIO::FTrackedTask Dropped;
                while (GameState.GameThreadContinuations.Dequeue(Dropped))
                {
                    if (Dropped) Dropped(); // Wrappers suppress ordinary work; cleanup can drain.
                    Dropped = FSafeFileIO::FTrackedTask();
                }
                FScopeLock StateScope(&GameState.StateLock);
                GameState.bGameThreadPumpScheduled = false;
                return;
            }

            GameState.GameThreadPumpHandle = FTSTicker::GetCoreTicker().AddTicker(
                FTickerDelegate::CreateStatic(&TickGameThreadContinuations), 0.0f);
        });
    }

    template<typename CallbackType, typename ResultType>
    void DispatchFileCallback(CallbackType Callback, ResultType Result,
        TSharedPtr<FTrackedOperation, ESPMode::ThreadSafe> OperationLifetime)
    {
        if (!Callback || IsShuttingDown()) return;
        QueueGameThreadContinuation(
            [Callback = MoveTemp(Callback), Result = MoveTemp(Result),
             OperationLifetime = MoveTemp(OperationLifetime)]() mutable
            {
                if (!IsShuttingDown()) Callback(MoveTemp(Result));
            });
    }
}

bool FSafeFileIO::RunTrackedWorker(FTrackedTask Task, const bool bCompleteDuringShutdown)
{
    if (!Task) return false;
    const auto TrackedOperation = SafeFileIOPrivate::AcquireOperation();
    if (!TrackedOperation) return false;
    Async(EAsyncExecution::ThreadPool,
        [Task = MoveTemp(Task), TrackedOperation, bCompleteDuringShutdown]() mutable
        {
            if (bCompleteDuringShutdown || !SafeFileIOPrivate::IsShuttingDown())
            {
                Task();
            }
        });
    return true;
}

bool FSafeFileIO::DispatchTrackedGameThread(FTrackedTask Task, const bool bCompleteDuringShutdown)
{
    if (!Task) return false;
    const auto TrackedOperation = SafeFileIOPrivate::AcquireOperation(bCompleteDuringShutdown);
    if (!TrackedOperation) return false;
    if (IsInGameThread())
    {
        Task();
        return true;
    }

    SafeFileIOPrivate::QueueGameThreadContinuation(
        [Task = MoveTemp(Task), TrackedOperation, bCompleteDuringShutdown]() mutable
        {
            if (bCompleteDuringShutdown || !SafeFileIOPrivate::IsShuttingDown())
            {
                Task();
            }
        });
    return true;
}

bool FSafeFileIO::DispatchTrackedGameThreadDeferred(FTrackedTask Task, const bool bCompleteDuringShutdown)
{
    if (!Task) return false;
    const auto TrackedOperation = SafeFileIOPrivate::AcquireOperation(bCompleteDuringShutdown);
    if (!TrackedOperation) return false;
    SafeFileIOPrivate::QueueGameThreadContinuation(
        [Task = MoveTemp(Task), TrackedOperation, bCompleteDuringShutdown]() mutable
        {
            if (bCompleteDuringShutdown || !SafeFileIOPrivate::IsShuttingDown()) Task();
        });
    return true;
}

bool FSafeFileIO::IsShuttingDown()
{
    return SafeFileIOPrivate::IsShuttingDown();
}

FString FSafeFileIO::NormalizeFilePath(const FString& Path)
{
    FString NormalizedPath = Path.TrimStartAndEnd();
    if (NormalizedPath.IsEmpty())
    {
        return FString();
    }

    NormalizedPath = FPaths::ConvertRelativePathToFull(NormalizedPath);
    FPaths::NormalizeFilename(NormalizedPath);
    FPaths::CollapseRelativeDirectories(NormalizedPath);
    return NormalizedPath;
}

FSafeJsonLoadResult FSafeFileIO::ParseJsonText(
    const FString& JsonText,
    const FString& SourceLabel,
    const FSafeJsonLimits& Limits)
{
    return SafeFileIOPrivate::ParseJsonTextInternal(JsonText, SourceLabel, Limits);
}

FSafeJsonLoadResult FSafeFileIO::ParseJsonUtf8Bytes(
    const TArray<uint8>& Utf8Bytes,
    const FString& SourceLabel,
    const FSafeJsonLimits& Limits)
{
    FSafeJsonLoadResult Result;
    Result.Path = SourceLabel;
    if (Limits.MaxFileBytes < 0 || Utf8Bytes.Num() > Limits.MaxFileBytes)
    {
        Result.Status = ESafeFileIOStatus::TooLarge;
        Result.Error = TEXT("UTF-8 JSON payload exceeds the configured byte limit");
        return Result;
    }

    FString JsonText;
    FString DecodeError;
    if (!SafeFileIOPrivate::DecodeUtf8Strict(Utf8Bytes, JsonText, DecodeError))
    {
        Result.Status = ESafeFileIOStatus::DecodeFailed;
        Result.Error = MoveTemp(DecodeError);
        return Result;
    }
    return SafeFileIOPrivate::ParseJsonTextInternal(JsonText, SourceLabel, Limits, true);
}

FSafeJsonLoadResult FSafeFileIO::LoadJsonBlocking(const FString& Path, const FSafeJsonLimits& Limits)
{
    const FString NormalizedPath = NormalizeFilePath(Path);
    FSafeJsonLoadResult Result;
    Result.Path = NormalizedPath;

    if (!SafeFileIOPrivate::IsPathUsable(NormalizedPath))
    {
        Result.Status = ESafeFileIOStatus::InvalidPath;
        Result.Error = TEXT("The JSON path is empty or invalid");
        return Result;
    }

    const TSharedRef<FCriticalSection, ESPMode::ThreadSafe> PathLock =
        SafeFileIOPrivate::GetPathLock(NormalizedPath);
    FScopeLock ScopeLock(&PathLock.Get());

    Result = SafeFileIOPrivate::ReadJsonCandidateUnlocked(NormalizedPath, NormalizedPath, Limits);
    if (Result.IsSuccess() || !Limits.bAllowBackupRecovery)
        return Result;

    // Recovery is read-only. A second process can still own a temporary file, and
    // a read must never delete the primary or a user's unrelated backup.
    const auto TryCandidate = [&](const FString& CandidatePath)
    {
        FSafeJsonLoadResult Candidate =
            SafeFileIOPrivate::ReadJsonCandidateUnlocked(CandidatePath, NormalizedPath, Limits);
        if (!Candidate.IsSuccess()) return false;
        Result = MoveTemp(Candidate);
        Result.Status = ESafeFileIOStatus::RecoveredFromBackup;
        Result.bRecoveredFromBackup = true;
        Result.Error = FString::Printf(TEXT("Recovered JSON from %s"), *CandidatePath);
        return true;
    };

    const auto Candidates = SafeFileIOPrivate::FindRecoveryCandidates(NormalizedPath);
    for (const auto& Candidate : Candidates)
        if (Candidate.bJournal && TryCandidate(Candidate.Path)) return Result;
    if (TryCandidate(SafeFileIOPrivate::GetBackupPath(NormalizedPath))) return Result;
    for (const auto& Candidate : Candidates)
        if (!Candidate.bJournal && TryCandidate(Candidate.Path)) return Result;
    return Result;
}

void FSafeFileIO::LoadJsonAsync(
    const FString& Path,
    FJsonLoadCallback Callback,
    const FSafeJsonLimits& Limits)
{
    const auto TrackedOperation = SafeFileIOPrivate::AcquireOperation();
    if (!TrackedOperation) return;

    Async(EAsyncExecution::ThreadPool,
        [Path, Limits, TrackedOperation, Callback = MoveTemp(Callback)]() mutable
        {
            FSafeJsonLoadResult Result = FSafeFileIO::LoadJsonBlocking(Path, Limits);
            SafeFileIOPrivate::DispatchFileCallback(
                MoveTemp(Callback), MoveTemp(Result), TrackedOperation);
        });
}

FSafeFileWriteResult FSafeFileIO::SaveJsonBlocking(
    const TSharedRef<FJsonObject>& JsonObject, const FString& Path, const int64 MaxOutputBytes)
{
    const FString NormalizedPath = NormalizeFilePath(Path);
    const uint64 Sequence = SafeFileIOPrivate::ReserveWriteSequence(NormalizedPath);
    const SafeFileIOPrivate::FScopedWriteSequenceRelease Release(NormalizedPath, Sequence);
    return SafeFileIOPrivate::WriteJsonSnapshot(JsonObject, NormalizedPath, MaxOutputBytes, Sequence, false);
}

FSafeFileWriteResult FSafeFileIO::CreateJsonIfMissingBlocking(
    const TSharedRef<FJsonObject>& JsonObject, const FString& Path, const int64 MaxOutputBytes)
{
    // A no-op template request must never cancel a queued save of the author's real data.
    return SafeFileIOPrivate::WriteJsonSnapshot(JsonObject, NormalizeFilePath(Path), MaxOutputBytes, 0, true);
}

void FSafeFileIO::SaveJsonAsync(
    const TSharedRef<FJsonObject>& JsonObject,
    const FString& Path,
    FWriteCallback Callback,
    const int64 MaxOutputBytes)
{
    const auto TrackedOperation = SafeFileIOPrivate::AcquireOperation();
    if (!TrackedOperation) return;

    const FString NormalizedPath = NormalizeFilePath(Path);
    if (!SafeFileIOPrivate::IsPathUsable(NormalizedPath) || MaxOutputBytes < 0)
    {
        FSafeFileWriteResult Result;
        Result.Status = ESafeFileIOStatus::InvalidPath;
        Result.Path = NormalizedPath;
        Result.Error = TEXT("The JSON path or maximum output size is invalid");
        SafeFileIOPrivate::DispatchFileCallback(MoveTemp(Callback), MoveTemp(Result), TrackedOperation);
        return;
    }
    const uint64 WriteSequence = SafeFileIOPrivate::ReserveWriteSequence(NormalizedPath);

    // Call sites pass a newly created immutable JSON snapshot. Keeping the shared reference alive
    // lets serialization happen off the game thread without copying a potentially large DOM.
    Async(EAsyncExecution::ThreadPool,
        [JsonObject, NormalizedPath, MaxOutputBytes, WriteSequence, TrackedOperation,
            Callback = MoveTemp(Callback)]() mutable
        {
            const SafeFileIOPrivate::FScopedWriteSequenceRelease SequenceCleanup(NormalizedPath, WriteSequence);
            FSafeFileWriteResult Result = SafeFileIOPrivate::WriteJsonSnapshot(
                JsonObject, NormalizedPath, MaxOutputBytes, WriteSequence, false);
            SafeFileIOPrivate::DispatchFileCallback(
                MoveTemp(Callback), MoveTemp(Result), TrackedOperation);
        });
}

FSafeBinaryLoadResult FSafeFileIO::LoadBinaryBlocking(const FString& Path, const int64 MaxBytes)
{
    const FString NormalizedPath = NormalizeFilePath(Path);
    if (!SafeFileIOPrivate::IsPathUsable(NormalizedPath) || MaxBytes < 0)
    {
        FSafeBinaryLoadResult Result;
        Result.Status = ESafeFileIOStatus::InvalidPath;
        Result.Path = NormalizedPath;
        Result.Error = TEXT("The binary path or maximum byte count is invalid");
        return Result;
    }
    const TSharedRef<FCriticalSection, ESPMode::ThreadSafe> PathLock =
        SafeFileIOPrivate::GetPathLock(NormalizedPath);
    FScopeLock ScopeLock(&PathLock.Get());

    FSafeBinaryLoadResult Result = SafeFileIOPrivate::ReadBytesUnlocked(NormalizedPath, MaxBytes);
    if (Result.Status == ESafeFileIOStatus::Missing)
    {
        for (const auto& Candidate : SafeFileIOPrivate::FindRecoveryCandidates(NormalizedPath))
        {
            if (!Candidate.bJournal) continue;
            FSafeBinaryLoadResult Previous = SafeFileIOPrivate::ReadBytesUnlocked(Candidate.Path, MaxBytes);
            if (Previous.IsSuccess())
            {
                Previous.Path = NormalizedPath;
                return Previous;
            }
        }
    }
    return Result;
}

void FSafeFileIO::LoadBinaryAsync(
    const FString& Path,
    const int64 MaxBytes,
    FBinaryLoadCallback Callback)
{
    const auto TrackedOperation = SafeFileIOPrivate::AcquireOperation();
    if (!TrackedOperation) return;

    Async(EAsyncExecution::ThreadPool,
        [Path, MaxBytes, TrackedOperation, Callback = MoveTemp(Callback)]() mutable
        {
            FSafeBinaryLoadResult Result = FSafeFileIO::LoadBinaryBlocking(Path, MaxBytes);
            SafeFileIOPrivate::DispatchFileCallback(
                MoveTemp(Callback), MoveTemp(Result), TrackedOperation);
        });
}

FSafeFileWriteResult FSafeFileIO::SaveBinaryBlocking(
    const TArray<uint8>& Data,
    const FString& Path,
    const int64 MaxOutputBytes)
{
    const FString NormalizedPath = NormalizeFilePath(Path);
    if (!SafeFileIOPrivate::IsPathUsable(NormalizedPath) || MaxOutputBytes < 0)
    {
        FSafeFileWriteResult Result;
        Result.Status = ESafeFileIOStatus::InvalidPath;
        Result.Path = NormalizedPath;
        Result.Error = TEXT("The binary path or maximum output size is invalid");
        return Result;
    }
    const uint64 WriteSequence = SafeFileIOPrivate::ReserveWriteSequence(NormalizedPath);
    const SafeFileIOPrivate::FScopedWriteSequenceRelease SequenceCleanup(NormalizedPath, WriteSequence);
    const TSharedRef<FCriticalSection, ESPMode::ThreadSafe> PathLock =
        SafeFileIOPrivate::GetPathLock(NormalizedPath);
    FScopeLock ScopeLock(&PathLock.Get());
    return SafeFileIOPrivate::CommitBytesUnlocked(
        Data, NormalizedPath, MaxOutputBytes, WriteSequence);
}

void FSafeFileIO::SaveBinaryAsync(
    TArray<uint8> Data,
    const FString& Path,
    const int64 MaxOutputBytes,
    FWriteCallback Callback)
{
    const auto TrackedOperation = SafeFileIOPrivate::AcquireOperation();
    if (!TrackedOperation) return;

    const FString NormalizedPath = NormalizeFilePath(Path);
    if (!SafeFileIOPrivate::IsPathUsable(NormalizedPath) || MaxOutputBytes < 0)
    {
        FSafeFileWriteResult Result;
        Result.Status = ESafeFileIOStatus::InvalidPath;
        Result.Path = NormalizedPath;
        Result.Error = TEXT("The binary path or maximum output size is invalid");
        SafeFileIOPrivate::DispatchFileCallback(MoveTemp(Callback), MoveTemp(Result), TrackedOperation);
        return;
    }
    if (Data.Num() > MaxOutputBytes)
    {
        FSafeFileWriteResult Result;
        Result.Status = ESafeFileIOStatus::TooLarge;
        Result.Path = NormalizedPath;
        Result.Error = TEXT("The binary payload exceeds the output limit");
        SafeFileIOPrivate::DispatchFileCallback(MoveTemp(Callback), MoveTemp(Result), TrackedOperation);
        return;
    }
    const uint64 WriteSequence = SafeFileIOPrivate::ReserveWriteSequence(NormalizedPath);
    Async(EAsyncExecution::ThreadPool,
        [Data = MoveTemp(Data), NormalizedPath, MaxOutputBytes, WriteSequence, TrackedOperation,
            Callback = MoveTemp(Callback)]() mutable
        {
            const SafeFileIOPrivate::FScopedWriteSequenceRelease SequenceCleanup(NormalizedPath, WriteSequence);
            const TSharedRef<FCriticalSection, ESPMode::ThreadSafe> PathLock =
                SafeFileIOPrivate::GetPathLock(NormalizedPath);
            FScopeLock ScopeLock(&PathLock.Get());
            FSafeFileWriteResult Result = SafeFileIOPrivate::CommitBytesUnlocked(
                Data, NormalizedPath, MaxOutputBytes, WriteSequence);
            SafeFileIOPrivate::DispatchFileCallback(
                MoveTemp(Callback), MoveTemp(Result), TrackedOperation);
        });
}

void FSafeFileIO::AppendTextAsync(
    const FString& Text,
    const FString& Path,
    FWriteCallback Callback)
{
    const auto TrackedOperation = SafeFileIOPrivate::AcquireOperation();
    if (!TrackedOperation) return;

    constexpr int32 MaxSingleAppendCharacters = 1024 * 1024;
    constexpr int64 MaxQueuedAppendCharacters = 16ll * 1024ll * 1024ll;
    const FString NormalizedPath = NormalizeFilePath(Path);
    if (!SafeFileIOPrivate::IsPathUsable(NormalizedPath))
    {
        FSafeFileWriteResult Result;
        Result.Status = ESafeFileIOStatus::InvalidPath;
        Result.Path = NormalizedPath;
        Result.Error = TEXT("The append path is invalid");
        SafeFileIOPrivate::DispatchFileCallback(MoveTemp(Callback), MoveTemp(Result), TrackedOperation);
        return;
    }
    if (Text.Len() > MaxSingleAppendCharacters)
    {
        FSafeFileWriteResult Result;
        Result.Status = ESafeFileIOStatus::TooLarge;
        Result.Path = NormalizedPath;
        Result.Error = TEXT("One append exceeds the one-megacharacter safety limit");
        SafeFileIOPrivate::DispatchFileCallback(MoveTemp(Callback), MoveTemp(Result), TrackedOperation);
        return;
    }

    bool bStartWorker = false;
    bool bQueueFull = false;
    {
        SafeFileIOPrivate::FState& State = SafeFileIOPrivate::GetState();
        FScopeLock StateScope(&State.StateLock);
        if (State.PendingAppendCharacters + Text.Len() > MaxQueuedAppendCharacters)
        {
            bQueueFull = true;
        }
        else
        {
            SafeFileIOPrivate::FQueuedAppendRequest Request;
            Request.Text = Text;
            Request.Callback = MoveTemp(Callback);
            State.PendingAppends.FindOrAdd(NormalizedPath).Add(MoveTemp(Request));
            State.PendingAppendCharacters += Text.Len();
            bStartWorker = !State.ActiveAppendWorkers.Contains(NormalizedPath);
            if (bStartWorker)
            {
                State.ActiveAppendWorkers.Add(NormalizedPath);
            }
        }
    }

    if (bQueueFull)
    {
        FSafeFileWriteResult Result;
        Result.Status = ESafeFileIOStatus::TooLarge;
        Result.Path = NormalizedPath;
        Result.Error = TEXT("The diagnostic append queue reached its bounded memory limit");
        SafeFileIOPrivate::DispatchFileCallback(MoveTemp(Callback), MoveTemp(Result), TrackedOperation);
        return;
    }
    if (!bStartWorker)
    {
        return;
    }

    Async(EAsyncExecution::ThreadPool,
        [NormalizedPath, TrackedOperation]() mutable
        {
            for (;;)
            {
                TArray<SafeFileIOPrivate::FQueuedAppendRequest> Requests;
                {
                    SafeFileIOPrivate::FState& State = SafeFileIOPrivate::GetState();
                    FScopeLock StateScope(&State.StateLock);
                    TArray<SafeFileIOPrivate::FQueuedAppendRequest>* Queued =
                        State.PendingAppends.Find(NormalizedPath);
                    if (!Queued || Queued->IsEmpty())
                    {
                        State.PendingAppends.Remove(NormalizedPath);
                        State.ActiveAppendWorkers.Remove(NormalizedPath);
                        break;
                    }

                    Requests = MoveTemp(*Queued);
                    State.PendingAppends.Remove(NormalizedPath);
                    for (const SafeFileIOPrivate::FQueuedAppendRequest& Request : Requests)
                    {
                        State.PendingAppendCharacters =
                            FMath::Max<int64>(0, State.PendingAppendCharacters - Request.Text.Len());
                    }
                }

                int64 BatchCharacters = 0;
                for (const SafeFileIOPrivate::FQueuedAppendRequest& Request : Requests)
                {
                    BatchCharacters += Request.Text.Len();
                }
                FString Batch;
                Batch.Reserve(static_cast<int32>(FMath::Min<int64>(BatchCharacters, MAX_int32)));
                for (const SafeFileIOPrivate::FQueuedAppendRequest& Request : Requests)
                {
                    Batch.Append(Request.Text);
                }

                FSafeFileWriteResult Result;
                Result.Path = NormalizedPath;
                const TSharedRef<FCriticalSection, ESPMode::ThreadSafe> PathLock =
                    SafeFileIOPrivate::GetPathLock(Result.Path);
                {
                    FScopeLock ScopeLock(&PathLock.Get());

                    IPlatformFile& PlatformFile = FPlatformFileManager::Get().GetPlatformFile();
                    const FString Directory = FPaths::GetPath(Result.Path);
                    if (!Directory.IsEmpty())
                    {
                        PlatformFile.CreateDirectoryTree(*Directory);
                    }

                    FTCHARToUTF8 Utf8(*Batch);
                    TUniquePtr<IFileHandle> Handle(PlatformFile.OpenWrite(*Result.Path, true, false));
                    if (Handle.IsValid() &&
                        (Utf8.Length() == 0 || Handle->Write(
                            reinterpret_cast<const uint8*>(Utf8.Get()), Utf8.Length())) &&
                        Handle->Flush(false))
                    {
                        Result.Status = ESafeFileIOStatus::Success;
                        Result.BytesWritten = Utf8.Length();
                    }
                    else
                    {
                        Result.Status = ESafeFileIOStatus::WriteFailed;
                        Result.Error = TEXT("The batched append operation failed");
                    }
                }

                for (SafeFileIOPrivate::FQueuedAppendRequest& Request : Requests)
                {
                    SafeFileIOPrivate::DispatchFileCallback(
                        MoveTemp(Request.Callback), Result, TrackedOperation);
                }
            }
        });
}

void FSafeFileIO::DeleteFilesAsync(
    const TArray<FString>& Paths,
    FWriteCallback Callback)
{
    const auto TrackedOperation = SafeFileIOPrivate::AcquireOperation();
    if (!TrackedOperation) return;

    TArray<FString> NormalizedPaths;
    if (Paths.Num() > 4096)
    {
        FSafeFileWriteResult Result;
        Result.Status = ESafeFileIOStatus::TooLarge;
        Result.Error = TEXT("A deletion batch exceeds the 4096-path limit");
        SafeFileIOPrivate::DispatchFileCallback(MoveTemp(Callback), MoveTemp(Result), TrackedOperation);
        return;
    }
    NormalizedPaths.Reserve(Paths.Num());
    for (const FString& Path : Paths)
    {
        FString NormalizedPath = NormalizeFilePath(Path);
        if (SafeFileIOPrivate::IsPathUsable(NormalizedPath))
            NormalizedPaths.Add(MoveTemp(NormalizedPath));
    }
    NormalizedPaths.Sort();
    NormalizedPaths.SetNum(Algo::Unique(NormalizedPaths), EAllowShrinking::No);

    Async(EAsyncExecution::ThreadPool,
        [NormalizedPaths = MoveTemp(NormalizedPaths), TrackedOperation,
            Callback = MoveTemp(Callback)]() mutable
        {
            FSafeFileWriteResult Result;
            Result.Status = ESafeFileIOStatus::Success;
            Result.Path = NormalizedPaths.IsEmpty() ? FString() : NormalizedPaths[0];
            IPlatformFile& PlatformFile = FPlatformFileManager::Get().GetPlatformFile();

            for (const FString& Path : NormalizedPaths)
            {
                const TSharedRef<FCriticalSection, ESPMode::ThreadSafe> PathLock =
                    SafeFileIOPrivate::GetPathLock(Path);
                FScopeLock ScopeLock(&PathLock.Get());
                if (PlatformFile.FileExists(*Path) && !PlatformFile.DeleteFile(*Path))
                {
                    Result.Status = ESafeFileIOStatus::WriteFailed;
                    Result.Error = FString::Printf(TEXT("Could not delete file: %s"), *Path);
                    break;
                }
            }

            SafeFileIOPrivate::DispatchFileCallback(
                MoveTemp(Callback), MoveTemp(Result), TrackedOperation);
        });
}

void FSafeFileIO::ResetForStartup()
{
    SafeFileIOPrivate::FState& State = SafeFileIOPrivate::GetState();
    FScopeLock Lock(&State.StateLock);
    State.ShutdownFlag.Reset();
}

void FSafeFileIO::BeginShutdown()
{
    SafeFileIOPrivate::FState& State = SafeFileIOPrivate::GetState();
    {
        FScopeLock Lock(&State.StateLock);
        if (State.ShutdownFlag.GetValue() == 0) State.ShutdownFlag.Increment();
    }
    if (IsInGameThread() && State.GameThreadPumpHandle.IsValid())
    {
        FTSTicker::GetCoreTicker().RemoveTicker(State.GameThreadPumpHandle);
        State.GameThreadPumpHandle.Reset();
    }
}

bool FSafeFileIO::FlushPendingOperations(const double TimeoutSeconds)
{
    if (!ensureMsgf(IsInGameThread(), TEXT("File I/O continuations must drain on the game thread"))) return false;
    if (SafeFileIOPrivate::IsShuttingDown()) BeginShutdown();
    const double StartSeconds = FPlatformTime::Seconds();
    while (GetPendingOperationCount() > 0)
    {
        if (TimeoutSeconds >= 0.0 && FPlatformTime::Seconds() - StartSeconds >= TimeoutSeconds)
        {
            return false;
        }

        // Module shutdown normally runs on the game thread. Pump queued completions so their
        // lifetime trackers can release before DLL code is unloaded.
        if (IsInGameThread())
        {
            FTaskGraphInterface::Get().ProcessThreadUntilIdle(ENamedThreads::GameThread);
            // Shutdown may occur before another engine frame ticks. Drain queued continuations here
            // so their lifetime trackers can release. Wrappers suppress ordinary user callbacks;
            // explicitly opted-in terminal cleanup still runs on this thread.
            SafeFileIOPrivate::FState& State = SafeFileIOPrivate::GetState();
            FSafeFileIO::FTrackedTask Dropped;
            while (State.GameThreadContinuations.Dequeue(Dropped))
            {
                if (Dropped) Dropped(); // Ordinary callbacks self-suppress; terminal cleanup still runs.
                Dropped = FSafeFileIO::FTrackedTask();
            }
            FScopeLock StateScope(&State.StateLock);
            // A producer may have enqueued between the last Dequeue and this lock.
            // Keep its ticker scheduled, especially if this flush later times out.
            if (State.GameThreadContinuations.IsEmpty())
            {
                State.bGameThreadPumpScheduled = false;
                if (State.GameThreadPumpHandle.IsValid())
                {
                    FTSTicker::GetCoreTicker().RemoveTicker(State.GameThreadPumpHandle);
                    State.GameThreadPumpHandle.Reset();
                }
            }
        }
        FPlatformProcess::SleepNoStats(0.005f);
    }
    return true;
}

int32 FSafeFileIO::GetPendingOperationCount()
{
    return SafeFileIOPrivate::GetState().PendingOperations.GetValue();
}

#if WITH_DEV_AUTOMATION_TESTS
#include "Misc/AutomationTest.h"
#include "Misc/ScopeExit.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FV3DInterruptedJsonReadTest,
    "V3DSimulator.System.FileIO.InterruptedJsonRead",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FV3DInterruptedJsonReadTest::RunTest(const FString&)
{
    const FString Root = FPaths::Combine(FPaths::ProjectSavedDir(), TEXT("Automation"),
        FGuid::NewGuid().ToString(EGuidFormats::Digits));
    IFileManager& Files = IFileManager::Get();
    if (!TestTrue(TEXT("Create fixture directory"), Files.MakeDirectory(*Root, true))) return false;
    ON_SCOPE_EXIT { Files.DeleteDirectory(*Root, false, true); };
    const FString Primary = FSafeFileIO::NormalizeFilePath(FPaths::Combine(Root, TEXT("settings.json")));
    const FString Temp = Primary + TEXT(".tmp.42.1");
    const FString Journal = Temp + TEXT(".bak");
    const FString Note = Primary + TEXT(".tmp.notes");
    const auto Write = [](const FString& Path, const TCHAR* Text)
    {
        return FFileHelper::SaveStringToFile(FString(Text), *Path,
            FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM);
    };
    FSafeJsonLimits Limits;
    Limits.bAllowBackupRecovery = true;
    if (!TestTrue(TEXT("Create unrelated sibling"), Write(Note, TEXT("{}")))) return false;
    TestFalse(TEXT("Unrelated temp names are ignored"), FSafeFileIO::LoadJsonBlocking(Primary, Limits).IsSuccess());
    if (!TestTrue(TEXT("Create complete temporary document"), Write(Temp, TEXT("{\"revision\":2}")))) return false;
    auto Loaded = FSafeFileIO::LoadJsonBlocking(Primary, Limits);
    TestTrue(TEXT("Interrupted first save can be read"), Loaded.IsSuccess() && Loaded.bRecoveredFromBackup);
    TestFalse(TEXT("Strict authoring read requires its primary"), FSafeFileIO::LoadJsonBlocking(Primary).IsSuccess());
    const FString Backup = Primary + TEXT(".bak");
    if (!TestTrue(TEXT("Create stable backup"), Write(Backup, TEXT("{\"revision\":0}")))) return false;
    Loaded = FSafeFileIO::LoadJsonBlocking(Primary, Limits);
    if (!TestTrue(TEXT("Stable backup is recoverable"), Loaded.IsSuccess())) return false;
    TestEqual(TEXT("Stable backup precedes uncommitted data"), Loaded.JsonObject->GetNumberField(TEXT("revision")), 0.0);
    if (!TestTrue(TEXT("Create rollback journal"), Write(Journal, TEXT("{\"revision\":1}")))) return false;
    Loaded = FSafeFileIO::LoadJsonBlocking(Primary, Limits);
    if (!TestTrue(TEXT("Recover committed generation"), Loaded.IsSuccess())) return false;
    TestEqual(TEXT("Journal precedes uncommitted data"), Loaded.JsonObject->GetNumberField(TEXT("revision")), 1.0);
    TestTrue(TEXT("A missing binary primary recovers only a committed journal"),
        FSafeFileIO::LoadBinaryBlocking(Primary, 64).IsSuccess());
    if (!TestTrue(TEXT("Install primary fixture"), Write(Primary, TEXT("{\"revision\":3}")))) return false;
    Loaded = FSafeFileIO::LoadJsonBlocking(Primary, Limits);
    if (!TestTrue(TEXT("Healthy primary wins"), Loaded.IsSuccess() && !Loaded.bRecoveredFromBackup)) return false;
    TestEqual(TEXT("Primary revision"), Loaded.JsonObject->GetNumberField(TEXT("revision")), 3.0);
    TestTrue(TEXT("Read leaves unrelated and recovery files untouched"),
        Files.FileExists(*Note) && Files.FileExists(*Temp) && Files.FileExists(*Journal) && Files.FileExists(*Backup));
    const auto Unicode = MakeShared<FJsonObject>();
    Unicode->SetStringField(TEXT("label"), TEXT("저장"));
    TestTrue(TEXT("UTF-8 output limit is checked before committing"),
        FSafeFileIO::SaveJsonBlocking(Unicode, Primary, 2).Status == ESafeFileIOStatus::TooLarge);
    const auto AfterFailure = FSafeFileIO::LoadJsonBlocking(Primary);
    if (!TestTrue(TEXT("Oversize save preserves the readable primary"), AfterFailure.IsSuccess())) return false;
    TestEqual(TEXT("Oversize save preserves its contents"), AfterFailure.JsonObject->GetNumberField(TEXT("revision")), 3.0);
    if (!TestTrue(TEXT("Write non-ASCII JSON"), FSafeFileIO::SaveJsonBlocking(Unicode, Primary).IsSuccess())) return false;
    const auto RoundTrip = FSafeFileIO::LoadJsonBlocking(Primary);
    if (!TestTrue(TEXT("Read non-ASCII JSON"), RoundTrip.IsSuccess())) return false;
    TestEqual(TEXT("UTF-8 label round trips"), RoundTrip.JsonObject->GetStringField(TEXT("label")), FString(TEXT("저장")));
    const uint64 Pending = SafeFileIOPrivate::ReserveWriteSequence(Primary);
    const SafeFileIOPrivate::FScopedWriteSequenceRelease Release(Primary, Pending);
    TestFalse(TEXT("Invalid newer save is rejected"),
        FSafeFileIO::SaveJsonBlocking(Unicode, Primary, -1).IsSuccess());
    TestTrue(TEXT("A failed newer save cannot suppress a pending valid revision"),
        SafeFileIOPrivate::IsLatestWriteSequence(Primary, Pending));
    TestTrue(TEXT("Existing author file satisfies template creation"),
        FSafeFileIO::CreateJsonIfMissingBlocking(Loaded.JsonObject.ToSharedRef(), Primary).IsSuccess());
    TestTrue(TEXT("Template read does not supersede a pending save"),
        SafeFileIOPrivate::IsLatestWriteSequence(Primary, Pending));
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FV3DFileMetadataLifetimeTest,
    "V3DSimulator.System.FileIO.MetadataLifetime",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FV3DFileMetadataLifetimeTest::RunTest(const FString&)
{
    if (FSafeFileIO::GetPendingOperationCount() != 0)
    {
        AddError(TEXT("Run this test with no active file work."));
        return false;
    }
    using namespace SafeFileIOPrivate;
    const FString Path = TEXT("FileMetadataLifetime/shared-path");
    {
        const auto First = GetPathLock(Path);
        const auto Second = GetPathLock(Path);
        TestTrue(TEXT("Concurrent operations on one path share a lock"), &First.Get() == &Second.Get());
        for (int32 Index = 0; Index < 512; ++Index)
        {
            const auto Temporary = GetPathLock(FString::Printf(TEXT("FileMetadataLifetime/%d"), Index));
        }
        const auto StillActive = GetPathLock(Path);
        TestTrue(TEXT("Pruning cannot replace an active lock"), &First.Get() == &StillActive.Get());
    }
    int32 ExpiredLocks = 0;
    {
        FState& State = GetState();
        FScopeLock Scope(&State.StateLock);
        for (const auto& Pair : State.PathLocks)
            if (Pair.Key.StartsWith(TEXT("FileMetadataLifetime/")) && !Pair.Value.IsValid()) ++ExpiredLocks;
    }
    TestTrue(TEXT("Expired path entries are bounded by the pruning batch"), ExpiredLocks <= 128);

    const uint64 Older = ReserveWriteSequence(Path);
    const uint64 Newer = ReserveWriteSequence(Path);
    TestTrue(TEXT("A pending revision leaves its predecessor eligible"), IsLatestWriteSequence(Path, Older));
    RecordCommittedSequence(Path, Newer);
    ReleaseWriteSequence(Path, Newer);
    TestFalse(TEXT("An older queued save stays superseded after newest completes"), IsLatestWriteSequence(Path, Older));
    ReleaseWriteSequence(Path, Older);
    TestFalse(TEXT("A drained path releases ordering metadata"), IsLatestWriteSequence(Path, Newer));
    const uint64 Final = ReserveWriteSequence(Path);
    {
        const FScopedWriteSequenceRelease Release(Path, Final);
        TestTrue(TEXT("A new save can reserve the path again"), IsLatestWriteSequence(Path, Final));
    }
    TestFalse(TEXT("Scope cleanup also releases failed or early-returned saves"), IsLatestWriteSequence(Path, Final));
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FV3DFileShutdownCleanupTest,
    "V3DSimulator.System.FileIO.ShutdownCleanup",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FV3DFileShutdownCleanupTest::RunTest(const FString&)
{
    if (FSafeFileIO::IsShuttingDown() || FSafeFileIO::GetPendingOperationCount() != 0)
    {
        AddError(TEXT("Run this test with no active file work."));
        return false;
    }
    auto Cleanup = MakeShared<FThreadSafeCounter, ESPMode::ThreadSafe>();
    auto Ordinary = MakeShared<FThreadSafeCounter, ESPMode::ThreadSafe>();
    TestTrue(TEXT("Deferred ordinary work is accepted before shutdown"),
        FSafeFileIO::DispatchTrackedGameThreadDeferred([Ordinary]() { Ordinary->Increment(); }));
    TestTrue(TEXT("Deferred terminal cleanup is accepted before shutdown"),
        FSafeFileIO::DispatchTrackedGameThreadDeferred([Cleanup]() { Cleanup->Increment(); }, true));
    TestEqual(TEXT("Game-thread deferred cleanup does not execute inline"), Cleanup->GetValue(), 0);
    TestTrue(TEXT("Worker owns a guaranteed terminal continuation"), FSafeFileIO::RunTrackedWorker(
        [Cleanup, Ordinary]()
        {
            FSafeFileIO::DispatchTrackedGameThread([Ordinary]() { Ordinary->Increment(); });
            FSafeFileIO::DispatchTrackedGameThread([Cleanup]() { Cleanup->Increment(); }, true);
        }, true));
    FSafeFileIO::BeginShutdown();
    // Only this idle-state test temporarily changes the shutdown flag; production never restarts it.
    ON_SCOPE_EXIT { SafeFileIOPrivate::GetState().ShutdownFlag.Reset(); };
    TestTrue(TEXT("Accepted worker and terminal cleanup drain during shutdown"),
        FSafeFileIO::FlushPendingOperations(5.0));
    TestEqual(TEXT("Both terminal ownership cleanups run exactly once"), Cleanup->GetValue(), 2);
    TestEqual(TEXT("Ordinary work is suppressed"), Ordinary->GetValue(), 0);
    TestEqual(TEXT("All lifetimes released before module unload"), FSafeFileIO::GetPendingOperationCount(), 0);
    return true;
}

namespace SafeFileIOPrivate
{
    struct FDeferredContinuationProbe : TSharedFromThis<FDeferredContinuationProbe, ESPMode::ThreadSafe>
    {
        int32 Completed = 0;
        int32 Depth = 0;
        int32 MaximumDepth = 0;
        static constexpr int32 Total = 1024;

        void Run()
        {
            ++Depth;
            MaximumDepth = FMath::Max(MaximumDepth, Depth);
            ++Completed;
            if (Completed < Total)
            {
                const auto Self = AsShared();
                FSafeFileIO::DispatchTrackedGameThreadDeferred([Self]() { Self->Run(); });
            }
            --Depth;
        }
    };
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FV3DFileDeferredContinuationTest,
    "V3DSimulator.System.FileIO.DeferredContinuation",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FV3DFileDeferredContinuationTest::RunTest(const FString&)
{
    if (FSafeFileIO::IsShuttingDown() || FSafeFileIO::GetPendingOperationCount() != 0)
    {
        AddError(TEXT("Run this test with no active file work."));
        return false;
    }
    const auto Probe = MakeShared<SafeFileIOPrivate::FDeferredContinuationProbe, ESPMode::ThreadSafe>();
    TestTrue(TEXT("Deferred callback is accepted from the game thread"),
        FSafeFileIO::DispatchTrackedGameThreadDeferred([Probe]() { Probe->Run(); }));
    TestEqual(TEXT("Game-thread dispatch returns before invoking the callback"), Probe->Completed, 0);
    FTaskGraphInterface::Get().ProcessThreadUntilIdle(ENamedThreads::GameThread);
    TestTrue(TEXT("One pump slice leaves a long chain queued"),
        SafeFileIOPrivate::TickGameThreadContinuations(0.0f));
    TestTrue(TEXT("The pump callback cap bounds one slice"), Probe->Completed > 0 && Probe->Completed <= 256);
    TestTrue(TEXT("The remaining chain drains without another engine frame"),
        FSafeFileIO::FlushPendingOperations(5.0));
    TestEqual(TEXT("Every deferred callback executes once"), Probe->Completed, Probe->Total);
    TestEqual(TEXT("Requeue never recurses inline"), Probe->MaximumDepth, 1);
    TestEqual(TEXT("No deferred operation lifetime leaks"), FSafeFileIO::GetPendingOperationCount(), 0);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FV3DFileContinuationDrainTest,
    "V3DSimulator.System.FileIO.ContinuationDrain",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FV3DFileContinuationDrainTest::RunTest(const FString& Parameters)
{
    if (FSafeFileIO::IsShuttingDown() || FSafeFileIO::GetPendingOperationCount() != 0)
    {
        AddError(TEXT("Run this test with no active file work."));
        return false;
    }
    const TSharedRef<FThreadSafeCounter, ESPMode::ThreadSafe> Completed = MakeShared<FThreadSafeCounter, ESPMode::ThreadSafe>();
    TestTrue(TEXT("Worker accepted"), FSafeFileIO::RunTrackedWorker([Completed]()
    {
        FSafeFileIO::DispatchTrackedGameThread([Completed]() { Completed->Increment(); });
    }));
    TestTrue(TEXT("Worker and installer drain without another frame"), FSafeFileIO::FlushPendingOperations(5.0));
    TestEqual(TEXT("A normal flush preserves the completion"), Completed->GetValue(), 1);
    TestEqual(TEXT("No tracked work remains"), FSafeFileIO::GetPendingOperationCount(), 0);
    TestFalse(TEXT("The continuation ticker was removed"), SafeFileIOPrivate::GetState().GameThreadPumpHandle.IsValid());
    return true;
}
#endif
