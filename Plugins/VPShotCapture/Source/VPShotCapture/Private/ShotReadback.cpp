#include "ShotReadback.h"

#include "Async/Async.h"
#include "Containers/Ticker.h"
#include "Engine/TextureRenderTarget2D.h"
#include "Modules/ModuleManager.h"
#include "RHICommandList.h"
#include "RHIGPUReadback.h"
#include "TextureResource.h"

namespace VPShots
{
namespace
{
// The job owns the staging textures until the GPU is done, including if PIE
// stops between the shutter press and the completion of the disk write.
struct FReadback
{
    FRHIGPUTextureReadback Camera{TEXT("VPShotCamera")};
    FRHIGPUTextureReadback Plan{TEXT("VPShotPlan")};
    TAtomic<bool> bSubmitted{false};
    bool bValid = false;
    FIntPoint Size;
    FOptions Options;
    TFunction<void(FResult)> OnComplete;

    bool Copy(FRHICommandListImmediate& Cmd, FRHIGPUTextureReadback& Readback, FTextureRenderTargetResource* Target)
    {
        FRHITexture* Texture = Target->GetRenderTargetTexture();
        if (!Texture || Texture->GetFormat() != PF_B8G8R8A8 || Texture->GetSizeXY() != Size) return false;
        Cmd.Transition(FRHITransitionInfo(Texture, ERHIAccess::Unknown, ERHIAccess::CopySrc));
        Readback.EnqueueCopy(Cmd, Texture);
        Cmd.Transition(FRHITransitionInfo(Texture, ERHIAccess::CopySrc, ERHIAccess::SRVMask));
        return true;
    }

    bool Read(FRHIGPUTextureReadback& Readback, TArray<FColor>& Out)
    {
        int32 Pitch = 0, Height = 0;
        const FColor* Source = static_cast<const FColor*>(Readback.Lock(Pitch, &Height));
        if (!Source) return false;
        const bool bComplete = Pitch >= Size.X && Height >= Size.Y;
        if (bComplete)
        {
            Out.SetNumUninitialized(Size.X * Size.Y);
            for (int32 Y = 0; Y < Size.Y; ++Y)
                FMemory::Memcpy(Out.GetData() + Y * Size.X, Source + Y * Pitch, Size.X * sizeof(FColor));
        }
        Readback.Unlock();
        return bComplete;
    }
};
}

void ReadAndWrite(UTextureRenderTarget2D& Camera, UTextureRenderTarget2D& Plan,
    const FOptions& Options, TFunction<void(FResult)> OnComplete)
{
    FModuleManager::Get().LoadModuleChecked(TEXT("ImageWrapper"));
    auto Job = MakeShared<FReadback, ESPMode::ThreadSafe>();
    Job->Size = FIntPoint(Camera.SizeX, Camera.SizeY);
    Job->Options = Options;
    Job->OnComplete = MoveTemp(OnComplete);
    auto* CameraResource = Camera.GameThread_GetRenderTargetResource();
    auto* PlanResource = Plan.GameThread_GetRenderTargetResource();
    ENQUEUE_RENDER_COMMAND(VPQueueShot)(
        [Job, CameraResource, PlanResource](FRHICommandListImmediate& Cmd)
        {
            Job->bValid = Job->Copy(Cmd, Job->Camera, CameraResource) && Job->Copy(Cmd, Job->Plan, PlanResource);
            Job->bSubmitted.Store(true);
        });
    const double Deadline = FPlatformTime::Seconds() + 15.0;
    FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateLambda([Job, Deadline](float)
    {
        if (FPlatformTime::Seconds() > Deadline)
        {
            Job->OnComplete({0, {}, TEXT("等待读取画面超时。")});
            return false;
        }
        if (!Job->bSubmitted.Load()) return true;
        if (!Job->bValid)
        {
            Job->OnComplete({0, {}, TEXT("导出纹理的尺寸或格式不匹配。")});
            return false;
        }
        if (!Job->Camera.IsReady() || !Job->Plan.IsReady()) return true;
        ENQUEUE_RENDER_COMMAND(VPReadShot)([Job](FRHICommandListImmediate&)
        {
            TArray<FColor> A, B;
            const bool bRead = Job->Read(Job->Camera, A) && Job->Read(Job->Plan, B);
            AsyncTask(ENamedThreads::AnyBackgroundThreadNormalTask,
                [Job, bRead, A = MoveTemp(A), B = MoveTemp(B)]() mutable
            {
                FResult Result;
                if (bRead)
                {
                    for (FColor& Pixel : A) Pixel.A = 255;
                    for (FColor& Pixel : B) Pixel.A = 255;
                    Result = WritePair(Job->Options, Job->Size, A, B);
                }
                else Result.Error = TEXT("无法读取摄影机或俯视图画面。");
                AsyncTask(ENamedThreads::GameThread, [Job, Result]() { Job->OnComplete(Result); });
            });
        });
        return false;
    }));
}
}
