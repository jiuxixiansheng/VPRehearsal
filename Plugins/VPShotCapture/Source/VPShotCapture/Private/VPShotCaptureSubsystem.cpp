#include "VPShotCaptureSubsystem.h"

#include "CineCameraActor.h"
#include "CineCameraComponent.h"
#include "CanvasItem.h"
#include "Components/SceneCaptureComponent2D.h"
#include "Components/TextRenderComponent.h"
#include "Engine/Canvas.h"
#include "Engine/Engine.h"
#include "Engine/Font.h"
#include "Engine/GameViewportClient.h"
#include "Engine/TextureRenderTarget2D.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "EnhancedPlayerInput.h"
#include "GameFramework/PlayerController.h"
#include "HAL/IConsoleManager.h"
#include "InputAction.h"
#include "Kismet/KismetRenderingLibrary.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Modules/ModuleManager.h"
#include "ShotReadback.h"
#include "UObject/UnrealType.h"

IMPLEMENT_MODULE(FDefaultModuleImpl, VPShotCapture)
DEFINE_LOG_CATEGORY_STATIC(LogVPShot, Log, All);

namespace
{
// The rehearsal rig owns both the studio camera and the ordered actor pairs.
// Use its references rather than editor labels, which are absent in games.
UObject* ReferencedObject(AActor* Owner, FName Name)
{
    const auto* Property = FindFProperty<FObjectPropertyBase>(Owner->GetClass(), Name);
    return Property ? Property->GetObjectPropertyValue_InContainer(Owner) : nullptr;
}

AActor* CastMember(AActor* Owner, FName Name, int32 Index)
{
    const auto* Property = FindFProperty<FArrayProperty>(Owner->GetClass(), Name);
    const auto* Inner = Property ? CastField<FObjectPropertyBase>(Property->Inner) : nullptr;
    if (!Inner) return nullptr;
    FScriptArrayHelper Items(Property, Property->ContainerPtrToValuePtr<void>(Owner));
    return Items.IsValidIndex(Index) ? Cast<AActor>(Inner->GetObjectPropertyValue(Items.GetRawPtr(Index))) : nullptr;
}

FLinearColor Coordinates(const FVector& V)
{
    return FLinearColor(V.X, V.Y, V.Z, 1);
}

void UpdatePlan(UMaterialInstanceDynamic* Material, AActor* Rig, ACineCameraActor* Camera, float Focal)
{
    const FRotator R = Camera->GetActorRotation();
    Material->SetVectorParameterValue(TEXT("StageCamPos"), Coordinates(Camera->GetActorLocation()));
    Material->SetVectorParameterValue(TEXT("StageCamForward"), Coordinates(Camera->GetActorForwardVector()));
    Material->SetVectorParameterValue(TEXT("StageCamRotation"), FLinearColor(R.Roll, R.Pitch, R.Yaw, 1));
    Material->SetScalarParameterValue(TEXT("FocalMM"), Focal);
    for (int32 Index = 0; Index < 8; ++Index)
    {
        AActor* Studio = CastMember(Rig, TEXT("CastStudio"), Index);
        AActor* Source = CastMember(Rig, TEXT("CastLab"), Index);
        const FVector Point = IsValid(Studio) && IsValid(Source)
            ? Studio->GetActorLocation() : FVector(0, 0, -1000000);
        Material->SetVectorParameterValue(*FString::Printf(TEXT("StageActorPos%d"), Index + 1), Coordinates(Point));
    }
}

// Render into private textures so the caption never burns into the headset's
// live feed. The plan material reserves its top-right corner for this label.
bool DrawImage(UWorld* World, UTextureRenderTarget2D* Output, UTexture* Feed,
    UMaterialInterface* Plan, const FString& Lens)
{
    UCanvas* Canvas = nullptr;
    FVector2D Size;
    FDrawToRenderTargetContext Context;
    UKismetRenderingLibrary::BeginDrawCanvasToRenderTarget(World, Output, Canvas, Size, Context);
    if (!Canvas) return false;
    if (Plan)
        Canvas->K2_DrawMaterial(Plan, FVector2D::ZeroVector, Size, FVector2D::ZeroVector);
    else
        Canvas->K2_DrawTexture(Feed, FVector2D::ZeroVector, Size, FVector2D::ZeroVector,
            FVector2D::UnitVector, FLinearColor::White, BLEND_Opaque);

    if (!Lens.IsEmpty())
    {
        // Same offline distance-field font as LensReadout. A runtime Slate
        // atlas may still be empty on the first frame in VR or offscreen.
        UFont* Font = LoadObject<UFont>(nullptr, TEXT("/Engine/EngineFonts/RobotoDistanceField.RobotoDistanceField"));
        if (!Font) Font = GEngine->GetLargeFont();
        const double Scale = Size.Y * 0.095 / FMath::Max(1.0, Canvas->K2_TextSize(Font, Lens).Y);
        const double Width = Canvas->K2_TextSize(Font, Lens, FVector2D(Scale, Scale)).X;
        const FVector2D Origin(FMath::RoundToInt(Size.X * 0.98 - Width), FMath::RoundToInt(Size.Y * 0.026));
        FCanvasTextItem Text(Origin, FText::FromString(Lens), Font, FLinearColor(1, 0.85f, 0));
        Text.Scale = FVector2D(Scale, Scale);
        Text.bDontCorrectStereoscopic = true;
        Text.bOutlined = true;
        Text.OutlineColor = FLinearColor::Black;
        Text.EnableShadow(FLinearColor::Black, FVector2D(2, 2));
        Canvas->DrawItem(Text);
    }
    UKismetRenderingLibrary::EndDrawCanvasToRenderTarget(World, Context);
    return true;
}

FAutoConsoleCommandWithWorld SaveFromConsole(TEXT("VP.Shot"),
    TEXT("Save the camera and plan on the next rehearsal frame."),
    FConsoleCommandWithWorldDelegate::CreateLambda([](UWorld* World)
    {
        if (auto* Shots = World ? World->GetSubsystem<UVPShotCaptureSubsystem>() : nullptr)
            Shots->RequestShot();
        else UE_LOG(LogVPShot, Warning, TEXT("请在预演运行时执行 VP.Shot。"));
    }));
}

bool UVPShotCaptureSubsystem::DoesSupportWorldType(EWorldType::Type Type) const
{
    return Type == EWorldType::PIE || Type == EWorldType::Game;
}

void UVPShotCaptureSubsystem::OnWorldBeginPlay(UWorld& World)
{
    Super::OnWorldBeginPlay(World);
    Viewport = World.GetGameViewport();
    if (Viewport.IsValid())
        Viewport->OnEndDraw().AddUObject(this, &UVPShotCaptureSubsystem::AfterDraw);
}

void UVPShotCaptureSubsystem::Deinitialize()
{
    if (Viewport.IsValid()) Viewport->OnEndDraw().RemoveAll(this);
    if (Feedback.IsValid()) Feedback->DestroyComponent();
    Super::Deinitialize();
}

void UVPShotCaptureSubsystem::AfterDraw()
{
    // This runs after the deferred CineCapture was queued for this viewport.
    // There is no second scene render and no need to toggle the B-button mode.
    UWorld* World = GetWorld();
    if (!World || !Viewport.IsValid() || Viewport->GetWorld() != World || !World->HasBegunPlay()) return;
    const double Now = FPlatformTime::Seconds();
    if (HideAt > 0 && Now >= HideAt)
    {
        if (Feedback.IsValid()) Feedback->SetVisibility(false);
        HideAt = 0;
    }
    if (!Rig.IsValid())
    {
        if (Now < RetryAt && !bRequested) return;
        RetryAt = Now + 2;
        for (TActorIterator<AActor> It(World); It; ++It)
        {
            if (It->GetClass()->GetFName() == TEXT("BP_YY_LeftControllerCamera_C"))
            {
                Rig = *It;
                break;
            }
        }
        if (!Rig.IsValid())
        {
            if (bRequested) Fail(TEXT("未找到左手监视器控制器，请加载预演设备层。"));
            bRequested = false;
            return;
        }
        // IMC_Hands maps the analog trigger separately from the touch sensor.
        Trigger = LoadObject<UInputAction>(nullptr,
            TEXT("/Game/XRFramework/Input/Actions/Hands/IA_Hand_IndexCurl_Left.IA_Hand_IndexCurl_Left"));
        bArmed = false;
    }

    APlayerController* PC = World->GetFirstPlayerController();
    if (PC && !World->IsPaused())
    {
        const auto* Player = Cast<UEnhancedPlayerInput>(PC->PlayerInput);
        float Pressure = Player && Trigger ? Player->GetActionValue(Trigger).Get<float>() : 0.f;
        static const FKey Keys[] = { FKey(TEXT("PICO_Left_Trigger_Axis")), FKey(TEXT("OculusTouch_Left_Trigger_Axis")) };
        for (const FKey& Key : Keys)
            if (Key.IsValid()) Pressure = FMath::Max(Pressure, PC->GetInputAnalogKeyState(Key));
        if (Pressure < 0.25f) bArmed = true;
        if (bArmed && Pressure >= 0.8f)
        {
            bArmed = false;
            bRequested = true;
        }
    }
    if (!bRequested) return;
    bRequested = false;
    if (!bSaving) Capture();
}

void UVPShotCaptureSubsystem::Capture()
{
    using namespace VPShots;
    FOptions Options;
    FString Error;
    if (!ReadOptions(Options, Error)) return Fail(Error);

    auto* Camera = Cast<ACineCameraActor>(ReferencedObject(Rig.Get(), TEXT("TargetCamera")));
    auto* CaptureComponent = IsValid(Camera) ? Camera->FindComponentByClass<USceneCaptureComponent2D>() : nullptr;
    auto* Feed = CaptureComponent ? CaptureComponent->TextureTarget.Get() : nullptr;
    if (!Feed || !Feed->GetResource() || !CaptureComponent->bCaptureEveryFrame || !CaptureComponent->IsVisible())
        return Fail(TEXT("棚内摄影机画面尚未就绪。"));

    UWorld* World = GetWorld();
    if (!Plan)
    {
        auto* Base = LoadObject<UMaterialInterface>(nullptr,
            TEXT("/Game/Developers/SZA/VPStage/LED/Monitor/M_YY_StudioPlan.M_YY_StudioPlan"));
        if (!Base) return Fail(TEXT("缺少棚内俯视图材质。"));
        Base->EnsureIsComplete();
        Plan = UMaterialInstanceDynamic::Create(Base, this);
    }
    const float Focal = Camera->GetCineCameraComponent()->CurrentFocalLength;
    UpdatePlan(Plan, Rig.Get(), Camera, Focal);

    auto EnsureSize = [World, Feed](TObjectPtr<UTextureRenderTarget2D>& Image)
    {
        if (!Image || Image->SizeX != Feed->SizeX || Image->SizeY != Feed->SizeY)
            Image = UKismetRenderingLibrary::CreateRenderTarget2D(World, Feed->SizeX, Feed->SizeY, RTF_RGBA8_SRGB);
        return Image && Image->GetResource();
    };
    if (!EnsureSize(FrameImage) || !EnsureSize(PlanImage)) return Fail(TEXT("无法创建导出纹理。"));
    const FString Lens = Options.bShowFocalLength
        ? FString::SanitizeFloat(FMath::RoundToInt(Focal * 10) / 10.0, 0) + TEXT(" mm") : FString();
    if (!DrawImage(World, FrameImage, Feed, nullptr, Lens) || !DrawImage(World, PlanImage, nullptr, Plan, Lens))
        return Fail(TEXT("无法绘制导出画面。"));

    bSaving = true;
    Notify(TEXT("SAVING"), FColor::Yellow);
    ReadAndWrite(*FrameImage, *PlanImage, Options, [Weak = TWeakObjectPtr<UVPShotCaptureSubsystem>(this)](FResult Result)
    {
        if (Result.Error.IsEmpty())
            UE_LOG(LogVPShot, Display, TEXT("已保存摄影机画面和俯视图 %s"), *Result.Directory);
        if (auto* Self = Weak.Get())
        {
            Self->bSaving = false;
            if (!Result.Error.IsEmpty()) Self->Fail(Result.Error);
            else Self->Notify(FString::Printf(TEXT("SAVED  %03d"), Result.Take), FColor(60, 255, 110));
        }
    });
}

void UVPShotCaptureSubsystem::Notify(const FString& Message, FColor Color)
{
    if (!Rig.IsValid()) return;
    if (!Feedback.IsValid())
    {
        auto* Lens = Cast<UTextRenderComponent>(ReferencedObject(Rig.Get(), TEXT("LensReadout")));
        if (!Lens) return;
        auto* Label = NewObject<UTextRenderComponent>(Rig.Get(), NAME_None, RF_Transient);
        Label->SetupAttachment(Lens);
        Label->SetRelativeLocation(FVector(0.05, 35.9, 0));
        Label->SetTextMaterial(Lens->TextMaterial);
        Label->SetFont(Lens->Font);
        Label->SetWorldSize(Lens->WorldSize * 0.85f);
        Label->SetHorizontalAlignment(EHTA_Left);
        Label->SetVerticalAlignment(EVRTA_TextTop);
        Label->SetCastShadow(false);
        Label->SetHiddenInSceneCapture(true);
        Label->SetVisibleInRayTracing(false);
        Label->SetCollisionEnabled(ECollisionEnabled::NoCollision);
        Label->RegisterComponent();
        Feedback = Label;
    }
    Feedback->SetTextRenderColor(Color);
    Feedback->SetText(FText::FromString(Message));
    Feedback->SetVisibility(true);
    HideAt = FPlatformTime::Seconds() + 2;
}

void UVPShotCaptureSubsystem::Fail(const FString& Reason)
{
    UE_LOG(LogVPShot, Error, TEXT("%s"), *Reason);
    Notify(TEXT("SAVE FAILED"), FColor(255, 70, 65));
}
