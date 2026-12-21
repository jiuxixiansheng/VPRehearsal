#pragma once

#include "ShotFiles.h"

class UTextureRenderTarget2D;

namespace VPShots
{
// Called on the game thread, after both canvases have been submitted.
void ReadAndWrite(UTextureRenderTarget2D& Camera, UTextureRenderTarget2D& Plan,
    const FOptions& Options, TFunction<void(FResult)> OnComplete);
}
