#pragma once

#include "CoreMinimal.h"

namespace VPShots
{
struct FOptions
{
    FString OutputDir;
    FString Scene;
    FString Shot;
    int32 FirstTake = 1;
    bool bShowFocalLength = true;
};

bool ReadOptions(FOptions& Out, FString& Error);

struct FResult
{
    int32 Take = 0;
    FString Directory;
    FString Error;
};

FResult WritePair(const FOptions& Options, FIntPoint Size, const TArray<FColor>& Camera, const TArray<FColor>& Plan);
}
