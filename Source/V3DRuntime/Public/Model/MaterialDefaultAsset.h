// Copyright © 2026 BxKangKi. Licensed under the MIT License.
#pragma once
#include "CoreMinimal.h"
#include "Model/V3DMaterialAssetReferences.h"
#include "MaterialDefaultAsset.generated.h"
class UMaterialInterface;

/** Material blend mode policy; numeric values are part of the wire contract. */
UENUM(BlueprintType)
enum class EV3DMaterialMode : uint8
{
    Auto = 0 UMETA(DisplayName="Auto"),
    Opaque = 1 UMETA(DisplayName="Opaque"),
    Masked = 2 UMETA(DisplayName="Masked"),
    Translucent = 3 UMETA(DisplayName="Translucent")
};

/** Separate two-sided override policy (Auto uses source glTF doubleSided flag). */
UENUM(BlueprintType)
enum class EV3DTwoSidedMode : uint8
{
    Auto = 0 UMETA(DisplayName="Auto"),
    On = 1 UMETA(DisplayName="On"),
    Off = 2 UMETA(DisplayName="Off")
};

/** Async mesh requests retain this object while their request-local config holds raw pointers. */
UCLASS(Transient)
class V3DRUNTIME_API UMaterialDefaultRuntimeCache : public UObject
{
    GENERATED_BODY()
public:
    UPROPERTY(Transient) FV3DMaterialAssetReferences References;
};

/** Assign existing, cooked parent materials (Opaque, Masked, Translucent, Toon and their TwoSided variants). */
USTRUCT(BlueprintType)
struct V3DRUNTIME_API FV3DMaterialSoftAssetReferences
{
    GENERATED_BODY()
    FV3DMaterialSoftAssetReferences();

    UPROPERTY(EditAnywhere, BlueprintReadOnly, Category="Materials", meta=(DisplayName="MI_Opaque", ToolTip="Single-sided Opaque parent material."))
    TSoftObjectPtr<UMaterialInterface> MI_Opaque;
    UPROPERTY(EditAnywhere, BlueprintReadOnly, Category="Materials", meta=(DisplayName="MI_Masked", ToolTip="Single-sided Masked (alpha cutout) parent material."))
    TSoftObjectPtr<UMaterialInterface> MI_Masked;
    UPROPERTY(EditAnywhere, BlueprintReadOnly, Category="Materials", meta=(DisplayName="MI_Translucent", ToolTip="Single-sided Translucent parent material."))
    TSoftObjectPtr<UMaterialInterface> MI_Translucent;
    UPROPERTY(EditAnywhere, BlueprintReadOnly, Category="Materials", meta=(DisplayName="MI_Toon", ToolTip="Single-sided Toon parent material."))
    TSoftObjectPtr<UMaterialInterface> MI_Toon;

    UPROPERTY(EditAnywhere, BlueprintReadOnly, Category="Materials", meta=(DisplayName="MI_OpaqueTwoSided", ToolTip="Two-sided Opaque parent material."))
    TSoftObjectPtr<UMaterialInterface> MI_OpaqueTwoSided;
    UPROPERTY(EditAnywhere, BlueprintReadOnly, Category="Materials", meta=(DisplayName="MI_MaskedTwoSided", ToolTip="Two-sided Masked parent material."))
    TSoftObjectPtr<UMaterialInterface> MI_MaskedTwoSided;
    UPROPERTY(EditAnywhere, BlueprintReadOnly, Category="Materials", meta=(DisplayName="MI_TranslucentTwoSided"))
    TSoftObjectPtr<UMaterialInterface> MI_TranslucentTwoSided;
    UPROPERTY(EditAnywhere, BlueprintReadOnly, Category="Materials", meta=(DisplayName="MI_ToonTwoSided"))
    TSoftObjectPtr<UMaterialInterface> MI_ToonTwoSided;

    /** Reserved material-name to material-asset pairs (e.g., glass, tinted_glass, foliage). Case-insensitive. */
    UPROPERTY(EditAnywhere, BlueprintReadOnly, Category="Reserved Materials", meta=(ToolTip="Exact reserved material-name overrides (e.g. glass, tinted_glass, foliage). Suffix .foliage also resolves to foliage."))
    TMap<FString, TSoftObjectPtr<UMaterialInterface>> ReservedMaterials;

    UPROPERTY(EditAnywhere, BlueprintReadOnly, Category="Materials", meta=(ToolTip="Default blend policy: Auto, Opaque, Masked, or Translucent."))
    EV3DMaterialMode MaterialMode = EV3DMaterialMode::Auto;

    UPROPERTY(EditAnywhere, BlueprintReadOnly, Category="Materials", meta=(ToolTip="Default two-sided policy: Auto, On, or Off."))
    EV3DTwoSidedMode TwoSided = EV3DTwoSidedMode::Auto;

    const TSoftObjectPtr<UMaterialInterface>& Get(int32 Slot) const;
    void GetPreloadPaths(TArray<FSoftObjectPath>& Paths) const;
    bool Resolve(FV3DMaterialAssetReferences& OutReferences, TArray<FString>& OutFailures,
        bool bAllowSynchronousLoading = true) const;
    int32 NumConfiguredReferences() const;
};
