// Copyright © 2026 BxKangKi. Licensed under the MIT License.
#include "System/V3DOnlineAuth.h"

#include "Async/Async.h"
#include "Dom/JsonObject.h"
#include "HttpModule.h"
#include "Interfaces/IHttpRequest.h"
#include "Interfaces/IHttpResponse.h"
#include "Misc/DateTime.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"

namespace V3DOnlineAuthPrivate
{
    bool DecodeKeyString(const FString& KeyText, TArray<uint8>& OutKey)
    {
        OutKey.Reset();
        const FTCHARToUTF8 Utf8(*KeyText);
        uint8 KeyBuf[V3D_CRYPTO_KEY_BYTES] = {};
        if (!v3d_crypto_decode_key_text(Utf8.Get(), static_cast<size_t>(Utf8.Length()), KeyBuf))
        {
            v3d_secure_zero(KeyBuf, sizeof(KeyBuf));
            return false;
        }
        OutKey.Append(KeyBuf, V3D_CRYPTO_KEY_BYTES);
        v3d_secure_zero(KeyBuf, sizeof(KeyBuf));
        return true;
    }

    FString GenerateClientNonceHex()
    {
        uint8 Nonce[16] = {};
        if (!v3d_random_bytes(Nonce, sizeof(Nonce)))
        {
            const FGuid Fallback = FGuid::NewGuid();
            FMemory::Memcpy(Nonce, &Fallback, sizeof(Nonce));
        }
        char HexBuf[33] = {};
        v3d_bytes_to_hex(Nonce, sizeof(Nonce), HexBuf, sizeof(HexBuf));
        v3d_secure_zero(Nonce, sizeof(Nonce));
        return UTF8_TO_TCHAR(HexBuf);
    }
} // namespace V3DOnlineAuthPrivate

FV3DOnlineAuthResult::~FV3DOnlineAuthResult()
{
    if (DecryptionKey.Num() > 0)
    {
        v3d_secure_zero(DecryptionKey.GetData(), static_cast<size_t>(DecryptionKey.Num()));
    }
}

bool V3DOnlineAuth::IsAllowedAuthServerUrl(const FString& Url, FString& OutError)
{
    OutError.Reset();
    const FTCHARToUTF8 Utf8(*Url);
    char ErrBuf[256] = {};
    if (v3d_crypto_is_allowed_auth_url(Utf8.Get(), static_cast<size_t>(Utf8.Length()), ErrBuf, sizeof(ErrBuf)))
    {
        return true;
    }
    OutError = ErrBuf[0]
        ? UTF8_TO_TCHAR(ErrBuf)
        : TEXT("Online authentication requires an HTTPS server URL (or localhost for development).");
    return false;
}

void V3DOnlineAuth::AuthenticateAsync(
    const FV3DOnlineAuthRequest& Request,
    TFunction<void(FV3DOnlineAuthResult&&)> OnCallback)
{
    auto DispatchResult = [Callback = MoveTemp(OnCallback)](FV3DOnlineAuthResult&& Result) mutable
    {
        if (!Callback)
        {
            return;
        }
        if (IsInGameThread())
        {
            Callback(MoveTemp(Result));
        }
        else
        {
            AsyncTask(ENamedThreads::GameThread,
                [MovedCb = MoveTemp(Callback), MovedRes = MoveTemp(Result)]() mutable
                {
                    MovedCb(MoveTemp(MovedRes));
                });
        }
    };

    FString UrlError;
    if (!IsAllowedAuthServerUrl(Request.ServerUrl, UrlError))
    {
        FV3DOnlineAuthResult Fail;
        Fail.Error = UrlError;
        DispatchResult(MoveTemp(Fail));
        return;
    }

    const FString CleanUser = Request.Username.TrimStartAndEnd();
    if (CleanUser.IsEmpty() || Request.Password.IsEmpty())
    {
        FV3DOnlineAuthResult Fail;
        Fail.Error = TEXT("Please enter both user ID and password.");
        DispatchResult(MoveTemp(Fail));
        return;
    }

    const FString ClientNonce = V3DOnlineAuthPrivate::GenerateClientNonceHex();
    const int64 UnixTimestamp = FDateTime::UtcNow().ToUnixTimestamp();

    TSharedRef<FJsonObject> Payload = MakeShared<FJsonObject>();
    Payload->SetStringField(TEXT("username"), CleanUser);
    Payload->SetStringField(TEXT("password"), Request.Password);
    Payload->SetStringField(TEXT("archiveBuildId"), Request.ArchiveBuildId.ToString(EGuidFormats::DigitsWithHyphensLower));
    Payload->SetStringField(TEXT("keyId"), Request.KeyId);
    Payload->SetStringField(TEXT("permissionMode"),
        Request.PermissionMode == V3D_PERM_PROTECTED ? TEXT("Protected")
        : (Request.PermissionMode == V3D_PERM_READ_ONLY ? TEXT("ReadOnly") : TEXT("Open")));
    Payload->SetStringField(TEXT("clientNonce"), ClientNonce);
    Payload->SetNumberField(TEXT("timestamp"), static_cast<double>(UnixTimestamp));

    FString Body;
    TSharedRef<TJsonWriter<>> Writer = TJsonWriterFactory<>::Create(&Body);
    FJsonSerializer::Serialize(Payload, Writer);

    TSharedRef<IHttpRequest, ESPMode::ThreadSafe> HttpRequest = FHttpModule::Get().CreateRequest();
    HttpRequest->SetURL(Request.ServerUrl.TrimStartAndEnd());
    HttpRequest->SetVerb(TEXT("POST"));
    HttpRequest->SetHeader(TEXT("Content-Type"), TEXT("application/json; charset=utf-8"));
    HttpRequest->SetHeader(TEXT("Accept"), TEXT("application/json"));
    HttpRequest->SetHeader(TEXT("Cache-Control"), TEXT("no-store"));
    HttpRequest->SetHeader(TEXT("X-V3D-Client-Nonce"), ClientNonce);
    HttpRequest->SetHeader(TEXT("X-V3D-Timestamp"), FString::Printf(TEXT("%lld"), static_cast<long long>(UnixTimestamp)));
    HttpRequest->SetTimeout(15.0f);
    HttpRequest->SetContentAsString(Body);

    const v3d_crypto_block ExpectedBlock = Request.CryptoBlock;
    const v3d_guid ExpectedBuildId = {{ static_cast<uint32>(Request.ArchiveBuildId.A), static_cast<uint32>(Request.ArchiveBuildId.B), static_cast<uint32>(Request.ArchiveBuildId.C), static_cast<uint32>(Request.ArchiveBuildId.D) }};
    const bool bVerifyLocally = Request.bHasCryptoBlock;

    HttpRequest->OnProcessRequestComplete().BindLambda(
        [Dispatch = MoveTemp(DispatchResult), ExpectedBlock, ExpectedBuildId, bVerifyLocally](
            FHttpRequestPtr /*Req*/, FHttpResponsePtr Response, bool bConnectedSuccessfully) mutable
        {
            FV3DOnlineAuthResult Result;
            if (!bConnectedSuccessfully || !Response.IsValid())
            {
                Result.Error = TEXT("Could not connect to the online authentication server.");
                Dispatch(MoveTemp(Result));
                return;
            }

            const int32 StatusCode = Response->GetResponseCode();
            const FString ResponseBody = Response->GetContentAsString();
            TSharedPtr<FJsonObject> Json;
            TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(ResponseBody);
            const bool bParsedJson = FJsonSerializer::Deserialize(Reader, Json) && Json.IsValid();

            if (StatusCode < 200 || StatusCode >= 300)
            {
                FString ServerMessage;
                if (bParsedJson)
                {
                    if (!Json->TryGetStringField(TEXT("error"), ServerMessage))
                    {
                        Json->TryGetStringField(TEXT("message"), ServerMessage);
                    }
                }
                Result.Error = ServerMessage.IsEmpty()
                    ? FString::Printf(TEXT("Online authentication failed (HTTP %d)."), StatusCode)
                    : ServerMessage;
                Dispatch(MoveTemp(Result));
                return;
            }

            if (!bParsedJson)
            {
                Result.Error = TEXT("Authentication server returned an invalid JSON response.");
                Dispatch(MoveTemp(Result));
                return;
            }

            FString KeyString;
            if (!Json->TryGetStringField(TEXT("key"), KeyString)
                && !Json->TryGetStringField(TEXT("decryptionKey"), KeyString)
                && !Json->TryGetStringField(TEXT("masterKey"), KeyString))
            {
                Result.Error = TEXT("Authentication server response did not contain a decryption key.");
                Dispatch(MoveTemp(Result));
                return;
            }

            TArray<uint8> DecodedKey;
            if (!V3DOnlineAuthPrivate::DecodeKeyString(KeyString, DecodedKey)
                || DecodedKey.Num() != V3D_CRYPTO_KEY_BYTES)
            {
                Result.Error = TEXT("Authentication server returned a malformed 256-bit key.");
                Dispatch(MoveTemp(Result));
                return;
            }

            if (bVerifyLocally && !v3d_crypto_verify_key(DecodedKey.GetData(), ExpectedBuildId, &ExpectedBlock))
            {
                v3d_secure_zero(DecodedKey.GetData(), static_cast<size_t>(DecodedKey.Num()));
                Result.Error = TEXT("The decryption key returned by the server does not match this archive.");
                Dispatch(MoveTemp(Result));
                return;
            }

            Result.bSuccess = true;
            Result.DecryptionKey = MoveTemp(DecodedKey);
            Dispatch(MoveTemp(Result));
        });

    if (!HttpRequest->ProcessRequest())
    {
        FV3DOnlineAuthResult Fail;
        Fail.Error = TEXT("Failed to dispatch online authentication HTTP request.");
        DispatchResult(MoveTemp(Fail));
    }
}
