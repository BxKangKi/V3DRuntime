// Copyright © 2026 BxKangKi. Licensed under the MIT License.
/**
 * @file V3DOnlineAuth.h
 * Role: Modern secure HTTPS online authentication client for .v3d archives.
 * Key responsibilities: Exchanges user ID/password + archive identity over HTTPS
 * with nonce/timestamp replay protection to retrieve a 256-bit ChaCha20-Poly1305
 * decryption key, and verifies the returned key locally against the archive's
 * v3d_crypto_block verifier before returning it.
 */
#pragma once

#include "CoreMinimal.h"
#include "Format/v3d.h"

struct V3DRUNTIME_API FV3DOnlineAuthRequest
{
    FString ServerUrl;
    FString Username;
    FString Password;
    FGuid ArchiveBuildId;
    FString KeyId;
    v3d_permission_mode PermissionMode = V3D_PERM_PROTECTED;
    v3d_crypto_block CryptoBlock{};
    bool bHasCryptoBlock = false;
};

struct V3DRUNTIME_API FV3DOnlineAuthResult
{
    bool bSuccess = false;
    /** Verified 32-byte ChaCha20-Poly1305 master key (empty on failure). */
    TArray<uint8> DecryptionKey;
    FString Error;

    ~FV3DOnlineAuthResult();
};

namespace V3DOnlineAuth
{
    /** Validates that Url uses HTTPS (or http://localhost / http://127.0.0.1 for local dev servers). */
    V3DRUNTIME_API bool IsAllowedAuthServerUrl(const FString& Url, FString& OutError);

    /**
     * Authenticates asynchronously against the archive's online auth server.
     * OnCallback is always invoked on the Game Thread.
     */
    V3DRUNTIME_API void AuthenticateAsync(
        const FV3DOnlineAuthRequest& Request,
        TFunction<void(FV3DOnlineAuthResult&&)> OnCallback);
}
