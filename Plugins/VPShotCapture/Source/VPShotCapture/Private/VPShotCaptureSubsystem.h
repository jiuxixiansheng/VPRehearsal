#pragma once

#include "CoreMinimal.h"
#include "Subsystems/WorldSubsystem.h"
#include "VPShotCaptureSubsystem.generated.h"

class UGameViewportClient;
class UInputAction;
class UMaterialInstanceDynamic;
class UTextRenderComponent;
class UTextureRenderTarget2D;

UCLASS()
class UVPShotCaptureSubsystem final : public UWorldSubsystem
{
    GENERATED_BODY()

public:
    virtual bool DoesSupportWorldType(EWorldType::Type Type) const override;
    virtual void OnWorldBeginPlay(UWorld& World) override;
    virtual void Deinitialize() override;
    void RequestShot() { bRequested = true; }

private:
    void AfterDraw();
    void Capture();
    void Notify(const FString& Message, FColor Color);
    void Fail(const FString& Reason);

    TWeakObjectPtr<UGameViewportClient> Viewport;
    TWeakObjectPtr<AActor> Rig;
    TWeakObjectPtr<UTextRenderComponent> Feedback;
    UPROPERTY(Transient) TObjectPtr<UInputAction> Trigger;
    UPROPERTY(Transient) TObjectPtr<UMaterialInstanceDynamic> Plan;
    UPROPERTY(Transient) TObjectPtr<UTextureRenderTarget2D> FrameImage;
    UPROPERTY(Transient) TObjectPtr<UTextureRenderTarget2D> PlanImage;
    double RetryAt = 0;
    double HideAt = 0;
    bool bArmed = false;
    bool bRequested = false;
    bool bSaving = false;
};
