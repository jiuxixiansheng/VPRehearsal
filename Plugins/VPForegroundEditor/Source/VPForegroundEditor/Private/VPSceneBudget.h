#pragma once

#include "CoreMinimal.h"

class ISceneViewExtension;
class UWorld;

namespace VPForeground
{
// The editor world and the PIE duplicate each get their own weakly scoped extension.
class FSceneBudget
{
public:
    void Update(UWorld* Host, UWorld* ViewWorld);
    void Reset();
    bool IsActive() const { return Extension.IsValid(); }

private:
    bool bOwnsSkyOverride = false;
    TWeakObjectPtr<UWorld> ActiveWorld;
    TSharedPtr<ISceneViewExtension, ESPMode::ThreadSafe> Extension;
};
}
