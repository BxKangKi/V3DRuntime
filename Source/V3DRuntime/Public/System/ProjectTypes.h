// Copyright © 2026 BxKangKi. Licensed under the MIT License.
#pragma once

#include "CoreMinimal.h"
#include "Simulator/ModelDefinitionTypes.h"
#include "ProjectTypes.generated.h"

/** Domain-level project category: World (.v3dx/.v3d, V3D_TYPE_WORLD=0) or Module (.v3dx, V3D_TYPE_MODULE=1). */
UENUM(BlueprintType)
enum class EV3DSimulatorProjectType : uint8
{
    World UMETA(DisplayName="World"),
    Module UMETA(DisplayName="Module")
};

namespace V3DSimulatorProjectTypes
{
    V3DRUNTIME_API FString ToString(EV3DSimulatorProjectType ProjectType);
    V3DRUNTIME_API bool TryParse(const FString& Value, EV3DSimulatorProjectType& OutType);
}

namespace V3DSimulatorProjectBuildPolicy
{
    V3DRUNTIME_API bool IsAssetProject(EV3DSimulatorProjectType Type);
    V3DRUNTIME_API EModelDefinitionType DefaultModelType(EV3DSimulatorProjectType Type);
    V3DRUNTIME_API bool AllowsModelType(EV3DSimulatorProjectType Type, EModelDefinitionType ModelType);
}
