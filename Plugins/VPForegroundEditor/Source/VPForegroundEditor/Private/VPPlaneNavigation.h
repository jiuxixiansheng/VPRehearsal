#pragma once

#include "CoreMinimal.h"
#include "UObject/WeakObjectPtr.h"

class UNavigationSystemV1;
class UStaticMeshComponent;
class UWorld;

namespace VPForeground
{
// Editor-world registrations only. Never persist CanEverAffectNavigation or
// collision changes on a streamed art asset, even if the user saves that level.
class FPlaneNavigation
{
public:
    void Update(UWorld* World);
    void Reset();
    void Report(UWorld* World) const;

private:
    TWeakObjectPtr<UNavigationSystemV1> System;
    TWeakObjectPtr<UStaticMeshComponent> Floor;
    TMap<TWeakObjectPtr<UObject>, FBox> Excluded;
    FTransform LastTransform = FTransform::Identity;
    FBox LastBounds = FBox(ForceInit);
    FBox Query = FBox(ForceInit);
    int32 LastLevelCount = 0;

    void RestoreOutside(const FBox& Region);
};
}
