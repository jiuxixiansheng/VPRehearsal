#include "ShotFiles.h"

#include "HAL/FileManager.h"
#include "ImageCore.h"
#include "ImageUtils.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"

namespace VPShots
{
namespace
{
constexpr int32 MaxTake = 999999;

bool IsShotLabel(const FString& Label)
{
    if (Label.IsEmpty() || Label.Len() > 64 || Label == TEXT(".") || Label == TEXT("..")) return false;
    for (TCHAR C : Label)
    {
        if (C < 32 || FCString::Strchr(TEXT("<>:\"/\\|?*"), C)) return false;
    }
    return true;
}

bool IsValidDestination(const FOptions& Options)
{
    return !Options.OutputDir.IsEmpty() && !FPaths::IsRelative(Options.OutputDir)
        && IsShotLabel(Options.Scene) && IsShotLabel(Options.Shot)
        && Options.FirstTake >= 1 && Options.FirstTake <= MaxTake;
}

bool WritePNG(const FString& Path, FIntPoint Size, const TArray<FColor>& Pixels)
{
    TArray64<uint8> Data;
    const FImageView Image(Pixels.GetData(), Size.X, Size.Y, EGammaSpace::sRGB);
    return FImageUtils::CompressImage(Data, TEXT("png"), Image) && !Data.IsEmpty()
        && FFileHelper::SaveArrayToFile(Data, *Path)
        && IFileManager::Get().FileSize(*Path) == Data.Num();
}
}

bool ReadOptions(FOptions& Out, FString& Error)
{
    Error.Reset();
    Out = FOptions{};
    Out.Scene = TEXT("01");
    Out.Shot = TEXT("001");
    const FString Saved = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir());
    const FString Path = Saved / TEXT("Config/VPShotCapture.ini");
    if (IFileManager::Get().FileExists(*Path))
    {
        // The editor panel replaces the file atomically, including during VR Preview.
        // Read a fresh snapshot per shutter press instead of using the cached GConfig.
        FConfigFile Ini;
        Ini.Read(Path);
        constexpr const TCHAR* Section = TEXT("VPShotCapture");
        if (!Ini.Contains(Section))
        {
            Error = FString::Printf(TEXT("无法读取导出设置，请重新保存。%s"), *Path);
            return false;
        }
        Ini.GetString(Section, TEXT("OutputDir"), Out.OutputDir);
        Ini.GetString(Section, TEXT("Scene"), Out.Scene);
        Ini.GetString(Section, TEXT("Shot"), Out.Shot);
        Ini.GetInt(Section, TEXT("FirstTake"), Out.FirstTake);
        Ini.GetBool(Section, TEXT("ShowFocalLength"), Out.bShowFocalLength);
    }
    Out.Scene.TrimStartAndEndInline();
    Out.Shot.TrimStartAndEndInline();
    Out.OutputDir.TrimStartAndEndInline();
    if (Out.OutputDir.IsEmpty()) Out.OutputDir = Saved / TEXT("VPShots");
    FPaths::NormalizeFilename(Out.OutputDir);
    if (!IsValidDestination(Out))
    {
        Error = TEXT("请检查机位导出目录、场镜号和起始机位编号。");
        return false;
    }
    return true;
}

FResult WritePair(const FOptions& Options, FIntPoint Size, const TArray<FColor>& Camera, const TArray<FColor>& Plan)
{
    FResult Result;
    if (!IsValidDestination(Options))
    {
        Result.Error = TEXT("机位导出目录或场镜号无效。");
        return Result;
    }
    if (Size.X <= 0 || Size.Y <= 0 || int64(Size.X) * Size.Y != Camera.Num() || Camera.Num() != Plan.Num())
    {
        Result.Error = TEXT("摄影机画面或俯视图尺寸异常。");
        return Result;
    }

    IFileManager& Files = IFileManager::Get();
    const FString Parent = Options.OutputDir / FString::Printf(TEXT("%s场_%s镜"), *Options.Scene, *Options.Shot);
    // Publish the entire directory in one same-volume rename. A failed encode,
    // short write or concurrent capture cannot overwrite or split a pair.
    const FString Pending = Parent / (TEXT(".vp-") + FGuid::NewGuid().ToString(EGuidFormats::Digits));
    if (!Files.MakeDirectory(*Pending, true))
    {
        Result.Error = FString::Printf(TEXT("无法创建机位目录。%s"), *Parent);
        return Result;
    }
    const FString CameraPath = Pending / TEXT("Camera.png");
    const FString PlanPath = Pending / TEXT("TopView.png");
    ON_SCOPE_EXIT
    {
        if (!Result.Take)
        {
            Files.Delete(*CameraPath);
            Files.Delete(*PlanPath);
            Files.DeleteDirectory(*Pending);
        }
    };
    if (!WritePNG(CameraPath, Size, Camera) || !WritePNG(PlanPath, Size, Plan))
    {
        Result.Error = FString::Printf(TEXT("PNG 写入失败，请检查空间和写入权限。%s"), *Parent);
        return Result;
    }
    for (int32 Take = Options.FirstTake; Take <= MaxTake; ++Take)
    {
        const FString Target = Parent / FString::Printf(TEXT("机位_%03d"), Take);
        if (Files.DirectoryExists(*Target) || Files.FileExists(*Target)) continue;
        if (Files.Move(*Target, *Pending, false, false, false, true))
        {
            Result.Take = Take;
            Result.Directory = Target;
            return Result;
        }
        // Another writer can have claimed the same number between check and rename.
        if (!Files.DirectoryExists(*Target) && !Files.FileExists(*Target))
        {
            Result.Error = FString::Printf(TEXT("无法完成机位保存。%s"), *Target);
            return Result;
        }
    }
    Result.Error = TEXT("机位编号已用完，请更换场镜号或导出目录。");
    return Result;
}
}
