#pragma once

#include "CoreMinimal.h"

class SWidget;
class UWorld;

namespace VPForeground
{
// The original four IDs also support legacy level instances. Additional IDs
// are persisted on the host map, not inferred from currently loaded levels.
TArray<int32> SceneSlots(UWorld* World, TMap<int32, FName>* Removed = nullptr);
FString LevelPrefix(int32 Slot);
FName BoundPackage(UWorld* World, int32 Slot);
FString SceneLabel(UWorld* World, int32 Slot);
FString CatalogEditIssue(UWorld* World);
void RemoveSceneEntryTags(UWorld* World, int32 Slot);

struct FSceneChoice
{
    int32 Slot = 0;
    bool bSwitch = false;
};

// Slot zero appends an entry. Renaming never changes the package or slot.
FString SaveSceneEntry(UWorld* World, int32 Slot, FName Package, FString Label, int32& SavedSlot);
FSceneChoice ShowSceneDialog(UWorld* World, int32 Slot, const TSharedPtr<SWidget>& Parent);
}
