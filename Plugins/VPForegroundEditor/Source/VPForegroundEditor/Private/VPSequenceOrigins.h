#pragma once

#include "CoreMinimal.h"

class ALevelSequenceActor;
class UDefaultLevelSequenceInstanceData;
class ULevel;
class UWorld;
struct FActorsInitializedParams;
class FObjectPreSaveContext;

namespace VPForeground
{
// Only the playback instance is adjusted. Never write the host transform to an art package.
class FSequenceOrigins
{
public:
    void Start();
    void Stop();
    void UpdateEditor(UWorld* World);

private:
    struct FOverride
    {
        TWeakObjectPtr<UDefaultLevelSequenceInstanceData> Data;
        FTransform Original;
        FTransform Applied;
    };
    TMap<TWeakObjectPtr<ALevelSequenceActor>, FOverride> Overrides;

    void BeforeSave(UWorld* World, FObjectPreSaveContext Context);
    void OnActorsInitialized(const FActorsInitializedParams& Params);
    void OnLevelAdded(ULevel* Level, UWorld* World);
    void ApplyToPlayWorld(UWorld* World, ULevel* OnlyLevel);
};
}
